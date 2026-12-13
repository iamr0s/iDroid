// SPDX-License-Identifier: GPL-3.0-or-later

#include "log.h"
#include "shm.h"

#include <sys/stat.h>

#include <cstring>
#include <ctime>

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

namespace idroid {

// Silent by default (pass --log missing,trap,... to enable): unbuffered kMissing writes
// otherwise emit hundreds of thousands of lines per boot. Fatal/crash/dump logf() lines
// are unconditional.
uint32_t g_log_mask = 0;
char g_log_only[256];
namespace {
uint32_t g_full = 0;
char g_trace_flag_path[512] = {};
char g_trace_log_path[512] = {};
}
uint32_t g_log_full_mask() { return g_full; }

void log_program(const char* base) {
  if (!g_log_only[0]) return;
  if (!g_full) g_full = g_log_mask;
  constexpr uint32_t kDetail = static_cast<uint32_t>(Log::kTrap) | static_cast<uint32_t>(Log::kEnter) |
                               static_cast<uint32_t>(Log::kVm) | static_cast<uint32_t>(Log::kPath) |
                               static_cast<uint32_t>(Log::kCaller);
  bool match = false;
  size_t n = strlen(base);
  for (const char* p = g_log_only; *p;) {
    const char* e = strchr(p, ',');
    size_t len = e ? static_cast<size_t>(e - p) : strlen(p);
    if (len == n && strncmp(p, base, n) == 0) match = true;
    p += len + (e ? 1 : 0);
  }
  g_log_mask = match ? g_full : (g_full & ~kDetail);
}

void log_init() {
  // Its own open file description in append mode when stderr is a file: guests share
  // stdout/stderr's offset and may seek it (or write over the kernel's lines).
  char link[64], path[512];
  snprintf(link, sizeof link, "/proc/self/fd/2");
  ssize_t n = readlink(link, path, sizeof path - 1);
  struct stat st;
  if (n > 0 && fstat(2, &st) == 0 && S_ISREG(st.st_mode)) {
    path[n] = 0;
    const char* slash = strrchr(path, '/');
    if (slash && slash > path) {
      size_t dir_len = static_cast<size_t>(slash - path);
      if (dir_len + 32 < sizeof(g_trace_flag_path)) {
        memcpy(g_trace_flag_path, path, dir_len);
        snprintf(g_trace_flag_path + dir_len, sizeof(g_trace_flag_path) - dir_len, "/carplay-trace.enabled");
        memcpy(g_trace_log_path, path, dir_len);
        snprintf(g_trace_log_path + dir_len, sizeof(g_trace_log_path) - dir_len, "/carplay-trace-kernel.jsonl");
      }
    }
    int fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd >= 0) {
      dup3(fd, kLogFd, O_CLOEXEC);
      close(fd);
      return;
    }
  }
  dup3(2, kLogFd, O_CLOEXEC);
}

bool is_log_file(int fd, const char* path) {
  struct stat a, b;
  if (fstat(kLogFd, &a) != 0 || !S_ISREG(a.st_mode)) return false;
  int r = path ? stat(path, &b) : fstat(fd, &b);
  return r == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

void vlogf(const char* fmt, va_list ap) {
  char buf[4608];
  int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
  if (n < 0) return;
  if (n > static_cast<int>(sizeof buf) - 2) n = sizeof buf - 2;
  if (n == 0 || buf[n - 1] != '\n') buf[n++] = '\n';
  ssize_t ignored = write(kLogFd, buf, n);
  (void)ignored;
}

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(fmt, ap);
  va_end(ap);
}

void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  logf("ikernel: fatal:");
  vlogf(fmt, ap);
  va_end(ap);
  _exit(134);
}

bool carplay_trace_enabled() {
  if (!g_trace_flag_path[0]) return false;
  static thread_local int64_t last_check_ns = 0;
  static thread_local bool cached = false;
  struct timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  int64_t now_ns = static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
  if (last_check_ns == 0 || (now_ns - last_check_ns) >= 1000000000LL) {
    last_check_ns = now_ns;
    cached = (access(g_trace_flag_path, F_OK) == 0);
  }
  return cached;
}

bool is_carplay_proc(const char* exe) {
  if (!exe || !exe[0]) return false;
  const char* base = strrchr(exe, '/');
  base = base ? base + 1 : exe;
  return strcmp(base, "airplayd") == 0 || strcmp(base, "AirPlayXPCHelper") == 0 ||
         strcmp(base, "carkitd") == 0 || strcmp(base, "CarPlay") == 0 ||
         strcmp(base, "iap2d") == 0 || strcmp(base, "IAPTransportd") == 0 ||
         strcmp(base, "accessoryd") == 0 || strcmp(base, "wifid") == 0 ||
         strcmp(base, "BTServer") == 0 || strcmp(base, "bluetoothd") == 0 ||
         strcmp(base, "mDNSResponder") == 0 || strcmp(base, "idroid-bt") == 0 ||
         strcmp(base, "WirelessProximity") == 0 ||
         strstr(base, "CarPlay") != nullptr || strstr(base, "CarKit") != nullptr ||
         strstr(base, "Accessory") != nullptr;
}

const char* carplay_stage_name(uint32_t stage) {
  switch (stage) {
    case kCpIdle: return "S0_IDLE";
    case kCpBtRfcomm: return "S1_BT_RFCOMM";
    case kCpIap2Sync: return "S2_IAP2_SYNC";
    case kCpIap2Ident: return "S3_IAP2_IDENT";
    case kCpIap2WifiCred: return "S4_IAP2_WIFI_CRED";
    case kCpWifiAssoc: return "S5_WIFI_ASSOC";
    case kCpMdnsDiscover: return "S6_MDNS_DISCOVER";
    case kCpAirPlayPair: return "S7_AIRPLAY_PAIR";
    case kCpRtspSetup: return "S8_RTSP_SETUP";
    case kCpStreaming: return "S9_STREAMING";
    case kCpTeardown: return "S10_TEARDOWN";
    default: return "S0_IDLE";
  }
}

namespace {
int64_t now_realtime_ms() {
  struct timespec rt{};
  clock_gettime(CLOCK_REALTIME, &rt);
  return static_cast<int64_t>(rt.tv_sec) * 1000LL + rt.tv_nsec / 1000000LL;
}

uint32_t current_fsm_stage() {
  if (shm::HostState* hs = shm::host_state()) {
    return hs->carplay_fsm_stage.load(std::memory_order_acquire);
  }
  return kCpIdle;
}

bool is_sensitive_key(const char* s, size_t n) {
  if (!s || n < 3) return false;
  auto contains_ci = [&](const char* needle) -> bool {
    size_t nl = strlen(needle);
    if (nl > n) return false;
    for (size_t i = 0; i + nl <= n; ++i) {
      bool ok = true;
      for (size_t j = 0; j < nl; ++j) {
        char a = s[i + j];
        char b = needle[j];
        if (a >= 'A' && a <= 'Z') a = static_cast<char>(a - 'A' + 'a');
        if (a != b) { ok = false; break; }
      }
      if (ok) return true;
    }
    return false;
  };
  return contains_ci("psk") || contains_ci("password") || contains_ci("passphrase") ||
         contains_ci("secret") || contains_ci("privatekey");
}

// Extracts readable ASCII tokens (e.g. bplist00 keys/strings or XPC dictionary keys) into out.
size_t extract_ascii_tokens(const uint8_t* data, size_t len, char* out, size_t cap, size_t max_tokens) {
  size_t o = 0;
  size_t toks = 0;
  size_t i = 0;
  bool redact_next = false;
  while (i < len && toks < max_tokens && o + 8 < cap) {
    while (i < len && !(data[i] >= 0x20 && data[i] < 0x7f)) ++i;
    size_t start = i;
    while (i < len && data[i] >= 0x20 && data[i] < 0x7f) ++i;
    size_t slen = i - start;
    if (slen < 3 || slen > 80) continue;
    // Skip pure punctuation/digits noise
    bool has_alpha = false;
    for (size_t k = 0; k < slen; ++k) {
      char ch = static_cast<char>(data[start + k]);
      if ((ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z')) { has_alpha = true; break; }
    }
    if (!has_alpha) continue;
    if (slen == 8 && memcmp(data + start, "bplist00", 8) == 0) continue;
    if (slen == 4 && memcmp(data + start, "CPX@", 4) == 0) continue;
    if (o > 0 && o + 2 < cap) {
      out[o++] = ',';
      out[o++] = ' ';
    }
    if (redact_next) {
      size_t rlen = strlen("<redacted>");
      if (o + rlen < cap) { memcpy(out + o, "<redacted>", rlen); o += rlen; }
      redact_next = false;
    } else {
      size_t copy = slen;
      if (o + copy + 1 >= cap) copy = cap - o - 1;
      memcpy(out + o, data + start, copy);
      o += copy;
      redact_next = is_sensitive_key(reinterpret_cast<const char*>(data + start), slen);
    }
    ++toks;
  }
  out[o] = 0;
  return toks;
}

size_t json_escape(char* dst, size_t cap, const char* src) {
  size_t o = 0;
  if (!src) return 0;
  for (size_t i = 0; src[i] && o + 6 < cap; ++i) {
    unsigned char c = static_cast<unsigned char>(src[i]);
    if (c == '\\' || c == '"') {
      dst[o++] = '\\';
      dst[o++] = static_cast<char>(c);
    } else if (c == '\n') {
      dst[o++] = '\\';
      dst[o++] = 'n';
    } else if (c == '\r') {
      dst[o++] = '\\';
      dst[o++] = 'r';
    } else if (c == '\t') {
      dst[o++] = '\\';
      dst[o++] = 't';
    } else if (c < 0x20 || c >= 0x7f) {
      o += static_cast<size_t>(snprintf(dst + o, cap - o, "\\u%04x", c));
    } else {
      dst[o++] = static_cast<char>(c);
    }
  }
  dst[o] = 0;
  return o;
}

void write_trace_line(const char* layer, const char* fn, const char* proc, const char* detail) {
  if (!g_trace_log_path[0]) return;
  const char* base = proc ? strrchr(proc, '/') : nullptr;
  const char* pname = base ? base + 1 : (proc ? proc : "unknown");
  int64_t ts_ms = now_realtime_ms();
  const char* stage = carplay_stage_name(current_fsm_stage());
  char esc_detail[2600];
  json_escape(esc_detail, sizeof(esc_detail), detail);
  char line[3300];
  int n = snprintf(line, sizeof(line),
                   "{\"ts_ms\":%lld,\"pid\":%d,\"proc\":\"%s\",\"stage\":\"%s\",\"layer\":\"%s\",\"fn\":\"%s\",\"detail\":\"%s\"}\n",
                   static_cast<long long>(ts_ms), static_cast<int>(getpid()), pname, stage,
                   layer ? layer : "", fn ? fn : "", esc_detail);
  if (n <= 0) return;
  if (n >= static_cast<int>(sizeof(line))) n = sizeof(line) - 1;
  int fd = open(g_trace_log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd >= 0) {
    ssize_t ignored = write(fd, line, static_cast<size_t>(n));
    (void)ignored;
    close(fd);
  }
}
}  // namespace

void carplay_fsm_advance(uint32_t new_stage, const char* proc, const char* trigger) {
  if (!carplay_trace_enabled()) return;
  shm::HostState* hs = shm::host_state();
  if (!hs) return;
  uint32_t prev = hs->carplay_fsm_stage.load(std::memory_order_acquire);
  if (prev == new_stage) return;
  // Allow forward progression or explicit teardown/reset transitions.
  if (new_stage != kCpTeardown && new_stage != kCpIdle && prev != kCpTeardown && new_stage < prev) {
    return;
  }
  if (!hs->carplay_fsm_stage.compare_exchange_strong(prev, new_stage, std::memory_order_acq_rel)) {
    return;
  }
  int64_t now_ms = now_realtime_ms();
  int64_t prev_ms = hs->carplay_fsm_ts_ms.exchange(now_ms, std::memory_order_acq_rel);
  long long delta_ms = (prev_ms > 0 && now_ms >= prev_ms) ? static_cast<long long>(now_ms - prev_ms) : 0LL;
  char detail[512];
  snprintf(detail, sizeof(detail), "%s -> %s (+%lldms) trigger=%s",
           carplay_stage_name(prev), carplay_stage_name(new_stage), delta_ms,
           trigger ? trigger : "");
  write_trace_line("FSM", "TRANSITION", proc, detail);
}

void carplay_tracef(const char* layer, const char* fn, const char* proc, const char* fmt, ...) {
  if (!carplay_trace_enabled()) return;
  char detail[1536];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(detail, sizeof(detail), fmt, ap);
  va_end(ap);
  write_trace_line(layer, fn, proc, detail);
}

void carplay_trace_payload(const char* layer, const char* fn, const char* proc, const char* peer,
                           const void* buf, size_t len) {
  if (!carplay_trace_enabled() || !buf || len == 0) return;
  const uint8_t* p = static_cast<const uint8_t*>(buf);
  // Check if payload starts with printable RTSP/HTTP/AirPlay control line.
  bool is_ascii_ctrl = false;
  if (len >= 4) {
    const char* s = reinterpret_cast<const char*>(p);
    is_ascii_ctrl = (strncmp(s, "GET ", 4) == 0 || strncmp(s, "POST ", 5) == 0 ||
                     strncmp(s, "PUT ", 4) == 0 || strncmp(s, "SETUP ", 6) == 0 ||
                     strncmp(s, "RECORD ", 7) == 0 || strncmp(s, "FLUSH ", 6) == 0 ||
                     strncmp(s, "OPTIONS ", 8) == 0 || strncmp(s, "TEARDOWN ", 9) == 0 ||
                     strncmp(s, "GET_PARAMETER ", 14) == 0 || strncmp(s, "SET_PARAMETER ", 14) == 0 ||
                     strncmp(s, "RTSP/", 5) == 0 || strncmp(s, "HTTP/", 5) == 0);
  }
  char detail[1600];
  if (is_ascii_ctrl) {
    const char* s = reinterpret_cast<const char*>(p);
    // Drive CarPlay FSM stage from AirPlay/RTSP control verbs.
    if (len >= 9 && strncmp(s, "TEARDOWN ", 9) == 0) {
      carplay_fsm_advance(kCpTeardown, proc, "RTSP:TEARDOWN");
    } else if (len >= 7 && strncmp(s, "RECORD ", 7) == 0) {
      carplay_fsm_advance(kCpStreaming, proc, "RTSP:RECORD");
    } else if (len >= 6 && strncmp(s, "SETUP ", 6) == 0) {
      carplay_fsm_advance(kCpRtspSetup, proc, "RTSP:SETUP");
    } else if ((len >= 10 && strncmp(s, "GET /info ", 10) == 0) ||
               (len >= 15 && strncmp(s, "POST /pair-set", 14) == 0) ||
               (len >= 15 && strncmp(s, "POST /pair-ver", 14) == 0) ||
               (len >= 15 && strncmp(s, "POST /auth-set", 14) == 0)) {
      carplay_fsm_advance(kCpAirPlayPair, proc, "AIRPLAY:PAIR_OR_INFO");
    } else if (len >= 13 && (strncmp(s, "POST /command", 13) == 0 || strncmp(s, "POST /feedback", 14) == 0)) {
      carplay_fsm_advance(kCpRtspSetup, proc, "AIRPLAY:CTRL_CMD");
    }

    // Separate headers from optional bplist00 body.
    size_t hdr_end = len;
    for (size_t i = 0; i + 3 < len; ++i) {
      if (p[i] == '\r' && p[i + 1] == '\n' && p[i + 2] == '\r' && p[i + 3] == '\n') {
        hdr_end = i;
        break;
      }
    }
    size_t hdr_cap = hdr_end < 360 ? hdr_end : 360;
    char preview[361];
    for (size_t i = 0; i < hdr_cap; ++i) {
      preview[i] = (p[i] >= 0x20 && p[i] < 0x7f) || p[i] == '\r' || p[i] == '\n' ? static_cast<char>(p[i]) : '.';
    }
    preview[hdr_cap] = 0;

    char body_note[700];
    body_note[0] = 0;
    if (hdr_end + 4 < len) {
      const uint8_t* bp = p + hdr_end + 4;
      size_t blen = len - (hdr_end + 4);
      if (blen >= 8 && memcmp(bp, "bplist00", 8) == 0) {
        char toks[640];
        if (extract_ascii_tokens(bp, blen, toks, sizeof(toks), 48) > 0) {
          snprintf(body_note, sizeof(body_note), " bplist=[%s]", toks);
        } else {
          snprintf(body_note, sizeof(body_note), " bplist_len=%zu", blen);
        }
      }
    }
    snprintf(detail, sizeof(detail), "peer=%s len=%zu ascii=%s%s", peer ? peer : "", len, preview, body_note);
  } else {
    // Detect mDNS CarPlay/AirPlay service discovery packets.
    bool is_mdns_cp = false;
    if (len >= 12 && len <= 1400) {
      for (size_t i = 0; i + 8 < len; ++i) {
        if (memcmp(p + i, "airplay", 7) == 0 || memcmp(p + i, "carplay", 7) == 0 ||
            memcmp(p + i, "_raop", 5) == 0) {
          is_mdns_cp = true;
          break;
        }
      }
    }
    if (is_mdns_cp) {
      carplay_fsm_advance(kCpMdnsDiscover, proc, "MDNS:CARPLAY_SERVICE");
      char toks[384];
      extract_ascii_tokens(p, len, toks, sizeof(toks), 24);
      snprintf(detail, sizeof(detail), "peer=%s len=%zu mdns=[%s]", peer ? peer : "", len, toks);
      write_trace_line(layer, fn, proc, detail);
      return;
    }
    // Skip high-frequency large RTP media packets (>1400B non-ASCII) to avoid flooding trace.
    if (len > 1400) return;
    size_t cap = len < 128 ? len : 128;
    static constexpr char kHex[] = "0123456789abcdef";
    char hex[257];
    for (size_t i = 0; i < cap; ++i) {
      hex[i * 2] = kHex[p[i] >> 4];
      hex[i * 2 + 1] = kHex[p[i] & 0xf];
    }
    hex[cap * 2] = 0;
    snprintf(detail, sizeof(detail), "peer=%s len=%zu hex=%s%s",
             peer ? peer : "", len, hex, len > cap ? "...(trunc)" : "");
  }
  write_trace_line(layer, fn, proc, detail);
}

void carplay_trace_xpc(const char* proc, uint32_t msg_id, int32_t dest_pid, const void* buf, size_t len) {
  if (!carplay_trace_enabled() || !buf || len < 16) return;
  const uint8_t* p = static_cast<const uint8_t*>(buf);
  size_t scan_len = len < 2048 ? len : 2048;
  bool is_xpc = false;
  for (size_t i = 0; i + 4 <= scan_len; i += 4) {
    uint32_t w;
    memcpy(&w, p + i, 4);
    if (w == 0x40585043u /* "CPX@" */ || w == 0x42133742u /* XPC serializer */) {
      is_xpc = true;
      break;
    }
  }
  char toks[512];
  size_t ntok = extract_ascii_tokens(p, scan_len, toks, sizeof(toks), 24);
  if (ntok == 0) return;
  // Filter to XPC messages or messages referencing CarPlay/AirPlay/iAP2/WiFi/BT/Notify/Session state.
  if (!is_xpc &&
      strstr(toks, "carplay") == nullptr && strstr(toks, "CarPlay") == nullptr &&
      strstr(toks, "carkit") == nullptr && strstr(toks, "CarKit") == nullptr &&
      strstr(toks, "airplay") == nullptr && strstr(toks, "AirPlay") == nullptr &&
      strstr(toks, "iap2") == nullptr && strstr(toks, "iAP2") == nullptr &&
      strstr(toks, "accessory") == nullptr && strstr(toks, "Accessory") == nullptr &&
      strstr(toks, "wifi") == nullptr && strstr(toks, "WiFi") == nullptr &&
      strstr(toks, "bluetooth") == nullptr && strstr(toks, "Bluetooth") == nullptr &&
      strstr(toks, "com.apple.") == nullptr) {
    return;
  }
  char detail[768];
  snprintf(detail, sizeof(detail), "msgh_id=0x%x dest_pid=%d len=%zu%s keys=[%s]",
           msg_id, dest_pid, len, is_xpc ? " xpc=1" : "", toks);
  write_trace_line("XPC_IPC", "mach_msg_send", proc, detail);
}

}  // namespace idroid
