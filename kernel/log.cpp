// SPDX-License-Identifier: GPL-3.0-or-later

#include "log.h"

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
  return strcmp(base, "airplayd") == 0 || strcmp(base, "carkitd") == 0 ||
         strcmp(base, "CarPlay") == 0 || strcmp(base, "iap2d") == 0 ||
         strcmp(base, "wifid") == 0 || strcmp(base, "BTServer") == 0 ||
         strcmp(base, "bluetoothd") == 0 || strcmp(base, "mDNSResponder") == 0 ||
         strcmp(base, "idroid-bt") == 0 || strcmp(base, "WirelessProximity") == 0 ||
         strstr(base, "CarPlay") != nullptr || strstr(base, "CarKit") != nullptr ||
         strstr(base, "Accessory") != nullptr;
}

namespace {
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
  struct timespec rt{};
  clock_gettime(CLOCK_REALTIME, &rt);
  int64_t ts_ms = static_cast<int64_t>(rt.tv_sec) * 1000LL + rt.tv_nsec / 1000000LL;
  char esc_detail[2600];
  json_escape(esc_detail, sizeof(esc_detail), detail);
  char line[3200];
  int n = snprintf(line, sizeof(line),
                   "{\"ts_ms\":%lld,\"pid\":%d,\"proc\":\"%s\",\"layer\":\"%s\",\"fn\":\"%s\",\"detail\":\"%s\"}\n",
                   static_cast<long long>(ts_ms), static_cast<int>(getpid()), pname,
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
    size_t cap = len < 384 ? len : 384;
    char preview[385];
    for (size_t i = 0; i < cap; ++i) {
      preview[i] = (p[i] >= 0x20 && p[i] < 0x7f) || p[i] == '\r' || p[i] == '\n' ? static_cast<char>(p[i]) : '.';
    }
    preview[cap] = 0;
    snprintf(detail, sizeof(detail), "peer=%s len=%zu ascii=%s", peer ? peer : "", len, preview);
  } else {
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

}  // namespace idroid
