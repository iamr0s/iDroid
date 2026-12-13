// SPDX-License-Identifier: GPL-3.0-or-later

// Guest CarPlay state-machine & control-plane tracer (/usr/libexec/idroid-cptrace.dylib, arm64e).
// Injected strictly into CarPlay-related daemons (airplayd, AirPlayXPCHelper, carkitd, iap2d,
// IAPTransportd, CarPlay) when CarPlay Protocol Trace is enabled.
//
// Installs 4-byte inline prologue trampolines (via ikernel __mac_syscall("iDroidVT", 1)) onto
// fixed-argument C control-plane APIs inside dyld_shared_cache_arm64e:
//   - notify_post
//   - xpc_connection_send_message / xpc_connection_send_message_with_reply_sync
//   - _os_log_impl / _os_log_error_impl
// Emits structured events to ikernel via __mac_syscall("iDroidCPTrace", 1, &ev), which appends
// them directly into <home>/carplay-trace-kernel.jsonl with the shared FSM stage tag.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RTLD_DEFAULT ((void*)-2)

int snprintf(char*, size_t, const char*, ...);
size_t strlen(const char*);
void* memcpy(void*, const void*, size_t);
void* memset(void*, int, size_t);
void free(void*);
void* dlsym(void*, const char*);

typedef struct {
  uint64_t target_va;
  uint64_t replace_va;
  uint64_t orig_va;
} VtHookEntry;

typedef struct {
  uint64_t count;
  uint64_t entries_addr;
} VtHookBatch;

typedef struct {
  char layer[16];
  char fn[48];
  char detail[1024];
} CpTraceEvent;

typedef uint32_t (*fn_notify_post_t)(const char* name);
typedef void (*fn_xpc_send_t)(void* conn, void* msg);
typedef void* (*fn_xpc_send_sync_t)(void* conn, void* msg);
typedef void (*fn_os_log_impl_t)(void* dso, void* log, uint8_t type, const char* format,
                                 uint8_t* buf, uint32_t size);
typedef const char* (*fn_xpc_conn_name_t)(void* conn);
typedef char* (*fn_xpc_copy_desc_t)(void* obj);
typedef void* (*fn_pthread_self_t)(void);

static fn_notify_post_t orig_notify_post = NULL;
static fn_xpc_send_t orig_xpc_send = NULL;
static fn_xpc_send_sync_t orig_xpc_send_sync = NULL;
static fn_os_log_impl_t orig_os_log_impl = NULL;
static fn_os_log_impl_t orig_os_log_error_impl = NULL;

static fn_xpc_conn_name_t fn_xpc_conn_name = NULL;
static fn_xpc_copy_desc_t fn_xpc_copy_desc = NULL;
static fn_pthread_self_t fn_pthread_self = NULL;

// Reentrancy guard without Darwin TLV (__tlv_bootstrap): lock-free per-thread active set.
#define HOOK_SLOTS 64
static uintptr_t g_active_threads[HOOK_SLOTS];

static int hook_enter(void) {
  uintptr_t self = fn_pthread_self ? (uintptr_t)fn_pthread_self() : (uintptr_t)&self;
  if (!self) self = 1;
  for (int i = 0; i < HOOK_SLOTS; ++i) {
    if (__atomic_load_n(&g_active_threads[i], __ATOMIC_ACQUIRE) == self) return 0;
  }
  for (int i = 0; i < HOOK_SLOTS; ++i) {
    uintptr_t zero = 0;
    if (__atomic_compare_exchange_n(&g_active_threads[i], &zero, self, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
      return i + 1;
    }
  }
  return 0;
}

static void hook_leave(int token) {
  if (token >= 1 && token <= HOOK_SLOTS) {
    __atomic_store_n(&g_active_threads[token - 1], (uintptr_t)0, __ATOMIC_RELEASE);
  }
}

static long idroid_mac_syscall(const char* policy, int call, void* arg) {
  register uint64_t x0 __asm__("x0") = (uint64_t)policy;
  register uint64_t x1 __asm__("x1") = (uint64_t)(uint32_t)call;
  register uint64_t x2 __asm__("x2") = (uint64_t)arg;
  register uint64_t x16 __asm__("x16") = 381ULL;  // B___mac_syscall
  __asm__ volatile(
      "svc #0x80\n\t"
      "b.cc 1f\n\t"
      "mov x0, #-1\n\t"
      "1:\n\t"
      : "+r"(x0), "+r"(x1)
      : "r"(x2), "r"(x16)
      : "memory", "cc");
  return (long)x0;
}

static bool trace_active(void) {
  return idroid_mac_syscall("iDroidCPTrace", 2, NULL) == 1;
}

static void emit_event(const char* layer, const char* fn, const char* detail) {
  CpTraceEvent ev;
  memset(&ev, 0, sizeof(ev));
  if (layer) snprintf(ev.layer, sizeof(ev.layer), "%s", layer);
  if (fn) snprintf(ev.fn, sizeof(ev.fn), "%s", fn);
  if (detail) snprintf(ev.detail, sizeof(ev.detail), "%s", detail);
  (void)idroid_mac_syscall("iDroidCPTrace", 1, &ev);
}

static char to_lower_ascii(char c) {
  return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
}

static bool ci_contains(const char* hay, const char* needle) {
  if (!hay || !needle || !needle[0]) return false;
  size_t nl = strlen(needle);
  for (size_t i = 0; hay[i]; ++i) {
    size_t j = 0;
    while (j < nl && hay[i + j] && to_lower_ascii(hay[i + j]) == to_lower_ascii(needle[j])) ++j;
    if (j == nl) return true;
  }
  return false;
}

// Compact single-line copy of xpc_copy_description with basic sensitive-field redaction.
static void sanitize_xpc_desc(const char* src, char* dst, size_t cap) {
  if (!src || cap == 0) {
    if (cap) dst[0] = 0;
    return;
  }
  size_t o = 0;
  bool last_space = false;
  for (size_t i = 0; src[i] && o + 1 < cap; ++i) {
    char c = src[i];
    if (c == '\n' || c == '\r' || c == '\t') c = ' ';
    if (c == ' ') {
      if (last_space) continue;
      last_space = true;
    } else {
      last_space = false;
    }
    dst[o++] = c;
  }
  dst[o] = 0;
  if (ci_contains(dst, "psk") || ci_contains(dst, "password") ||
      ci_contains(dst, "passphrase") || ci_contains(dst, "privatekey")) {
    snprintf(dst, cap, "<redacted xpc dict containing credential field>");
  }
}

static uint32_t my_notify_post(const char* name) {
  int tok = (name && trace_active()) ? hook_enter() : 0;
  if (tok) {
    char detail[384];
    snprintf(detail, sizeof(detail), "name=%s", name);
    emit_event("NOTIFY", "notify_post", detail);
    hook_leave(tok);
  }
  return orig_notify_post ? orig_notify_post(name) : 0;
}

static void my_xpc_send(void* conn, void* msg) {
  int tok = (msg && trace_active()) ? hook_enter() : 0;
  if (tok) {
    const char* svc = (conn && fn_xpc_conn_name) ? fn_xpc_conn_name(conn) : NULL;
    char* desc = fn_xpc_copy_desc ? fn_xpc_copy_desc(msg) : NULL;
    char clean[768];
    sanitize_xpc_desc(desc ? desc : "", clean, sizeof(clean));
    if (desc) free(desc);
    char detail[960];
    snprintf(detail, sizeof(detail), "svc=%s msg=%s", svc ? svc : "(anon)", clean);
    emit_event("XPC", "xpc_connection_send_message", detail);
    hook_leave(tok);
  }
  if (orig_xpc_send) orig_xpc_send(conn, msg);
}

static void* my_xpc_send_sync(void* conn, void* msg) {
  char svc_buf[128];
  char req_clean[420];
  svc_buf[0] = 0;
  req_clean[0] = 0;
  bool should_log = false;

  int tok = (msg && trace_active()) ? hook_enter() : 0;
  if (tok) {
    should_log = true;
    const char* svc = (conn && fn_xpc_conn_name) ? fn_xpc_conn_name(conn) : NULL;
    snprintf(svc_buf, sizeof(svc_buf), "%s", svc ? svc : "(anon)");
    char* desc = fn_xpc_copy_desc ? fn_xpc_copy_desc(msg) : NULL;
    sanitize_xpc_desc(desc ? desc : "", req_clean, sizeof(req_clean));
    if (desc) free(desc);
    hook_leave(tok);
  }

  void* reply = orig_xpc_send_sync ? orig_xpc_send_sync(conn, msg) : NULL;

  if (should_log) {
    int tok2 = hook_enter();
    if (tok2) {
      char rep_clean[420];
      rep_clean[0] = 0;
      if (reply && fn_xpc_copy_desc) {
        char* rdesc = fn_xpc_copy_desc(reply);
        sanitize_xpc_desc(rdesc ? rdesc : "", rep_clean, sizeof(rep_clean));
        if (rdesc) free(rdesc);
      }
      char detail[980];
      snprintf(detail, sizeof(detail), "svc=%s req=%s -> reply=%s", svc_buf, req_clean, rep_clean);
      emit_event("XPC", "xpc_send_reply_sync", detail);
      hook_leave(tok2);
    }
  }
  return reply;
}

static bool os_log_interesting(const char* fmt, uint8_t type) {
  if (!fmt || !fmt[0]) return false;
  // Always keep Error (0x10) and Fault (0x11).
  if (type >= 0x10) return true;
  // Keep CarPlay / AirPlay / iAP2 / Wi-Fi / BT / Session / State / Mode / Stream / HID format lines.
  return ci_contains(fmt, "carplay") || ci_contains(fmt, "carkit") ||
         ci_contains(fmt, "airplay") || ci_contains(fmt, "iap2") ||
         ci_contains(fmt, "session") || ci_contains(fmt, "state") ||
         ci_contains(fmt, "transition") || ci_contains(fmt, "mode") ||
         ci_contains(fmt, "stream") || ci_contains(fmt, "screen") ||
         ci_contains(fmt, "wifi") || ci_contains(fmt, "bluetooth") ||
         ci_contains(fmt, "accessory") || ci_contains(fmt, "hid") ||
         ci_contains(fmt, "rtsp") || ci_contains(fmt, "bonjour") ||
         ci_contains(fmt, "pair") || ci_contains(fmt, "auth") ||
         ci_contains(fmt, "vehicle") || ci_contains(fmt, "endpoint") ||
         ci_contains(fmt, "connect") || ci_contains(fmt, "disconnect") ||
         ci_contains(fmt, "error") || ci_contains(fmt, "fail");
}

static void my_os_log_impl(void* dso, void* log, uint8_t type, const char* format,
                           uint8_t* buf, uint32_t size) {
  int tok = (format && os_log_interesting(format, type) && trace_active()) ? hook_enter() : 0;
  if (tok) {
    char detail[800];
    snprintf(detail, sizeof(detail), "type=0x%02x fmt=%s", (unsigned)type, format);
    emit_event("OS_LOG", "_os_log_impl", detail);
    hook_leave(tok);
  }
  if (orig_os_log_impl) orig_os_log_impl(dso, log, type, format, buf, size);
}

static void my_os_log_error_impl(void* dso, void* log, uint8_t type, const char* format,
                                 uint8_t* buf, uint32_t size) {
  int tok = (format && trace_active()) ? hook_enter() : 0;
  if (tok) {
    char detail[800];
    snprintf(detail, sizeof(detail), "type=0x%02x fmt=%s", (unsigned)type, format);
    emit_event("OS_LOG", "_os_log_error_impl", detail);
    hook_leave(tok);
  }
  if (orig_os_log_error_impl) orig_os_log_error_impl(dso, log, type, format, buf, size);
}

__attribute__((constructor))
static void idroid_cptrace_init(void) {
  fn_xpc_conn_name = (fn_xpc_conn_name_t)dlsym(RTLD_DEFAULT, "xpc_connection_get_name");
  fn_xpc_copy_desc = (fn_xpc_copy_desc_t)dlsym(RTLD_DEFAULT, "xpc_copy_description");
  fn_pthread_self = (fn_pthread_self_t)dlsym(RTLD_DEFAULT, "pthread_self");

  struct {
    const char* name;
    void* replace_fn;
    void** orig_slot;
  } specs[5] = {
      { "notify_post", (void*)my_notify_post, (void**)&orig_notify_post },
      { "xpc_connection_send_message", (void*)my_xpc_send, (void**)&orig_xpc_send },
      { "xpc_connection_send_message_with_reply_sync", (void*)my_xpc_send_sync, (void**)&orig_xpc_send_sync },
      { "_os_log_impl", (void*)my_os_log_impl, (void**)&orig_os_log_impl },
      { "_os_log_error_impl", (void*)my_os_log_error_impl, (void**)&orig_os_log_error_impl },
  };

  VtHookEntry entries[5];
  memset(entries, 0, sizeof(entries));
  for (int i = 0; i < 5; ++i) {
    void* sym = dlsym(RTLD_DEFAULT, specs[i].name);
    entries[i].target_va = (uint64_t)sym;
    entries[i].replace_va = (uint64_t)specs[i].replace_fn;
    entries[i].orig_va = 0;
  }

  VtHookBatch batch = { 5ULL, (uint64_t)entries };
  long rc = idroid_mac_syscall("iDroidVT", 1, &batch);
  for (int i = 0; i < 5; ++i) {
    if (entries[i].orig_va) {
      *specs[i].orig_slot = (void*)entries[i].orig_va;
    }
  }

  char detail[160];
  snprintf(detail, sizeof(detail), "idroid-cptrace.dylib hooks installed (%ld/5)", rc);
  emit_event("CPTRACE", "init", detail);
}
