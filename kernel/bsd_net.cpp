// Darwin Internet sockets and Network.framework's network path queries.
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <sys/eventfd.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "darwin.h"
#include "shm.h"
#include "gen/trap_names.inc"
#include "kevent.h"
#include "log.h"
#include "memobj.h"
#include "trap.h"
#include "vm.h"

namespace idroid { extern char g_exe_path[1024]; }

namespace idroid::trap {
namespace {
using namespace idroid::gen;
namespace d = idroid::darwin;

template <typename T>
T* gp(uint64_t addr) { return reinterpret_cast<T*>(addr); }
Sys host(long r) { return r < 0 ? Sys::fail(d::err(errno)) : Sys::ok(static_cast<uint64_t>(r)); }

constexpr uint32_t kInterfaceIndex = 4;
constexpr int kIpOutIf = 0x25e0;

// Live host network state pushed from Android ConnectivityManager over PanelLink.
std::atomic<bool> g_host_net_seen{false};
std::atomic<bool> g_host_net_online{true};
std::atomic<uint32_t> g_host_net_transport{1};  // 1=Wi-Fi, 2=Cellular, 3=Ethernet
std::atomic<uint32_t> g_host_net_flags{0};      // bit0=metered/expensive

// IPv4 and IPv6 have the same layout after Darwin's length and family bytes.
struct Address {
  sockaddr_storage storage{};
  socklen_t len = sizeof storage;

  sockaddr* ptr() { return reinterpret_cast<sockaddr*>(&storage); }

  int read(uint64_t addr, uint32_t size) {
    if (size < 2) return d::EINVAL_;
    if (!vm::range_in_guest(addr, size)) return d::EFAULT_;
    auto* src = gp<uint8_t>(addr);
    int family = src[1] == 2 ? AF_INET : src[1] == 30 ? AF_INET6 : AF_UNSPEC;
    if (!family) return d::EAFNOSUPPORT_;
    len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (size < len) return d::EINVAL_;
    memcpy(&storage, src, len);
    storage.ss_family = family;
    return 0;
  }

  void write(void* dst, uint32_t* size) {
    if (storage.ss_family != AF_INET && storage.ss_family != AF_INET6) {
      *size = 0;
      return;
    }
    uint8_t family = storage.ss_family == AF_INET ? 2 : 30;
    auto* bytes = reinterpret_cast<uint8_t*>(&storage);
    bytes[0] = len;
    bytes[1] = family;
    memcpy(dst, bytes, std::min(*size, len));
    *size = len;
  }
};

int message_flags(uint32_t flags) {
  return ((flags & 2) ? MSG_PEEK : 0) | ((flags & 0x40) ? MSG_WAITALL : 0) |
         ((flags & 0x80) ? MSG_DONTWAIT : 0);
}

// Darwin's msghdr has 32-bit vector and control lengths. The iovec array
// itself has the native arm64 layout. No Darwin control messages pass to Linux.
Sys socket_message(int fd, uint64_t addr, int flags, bool receive) {
  struct Header {
    uint64_t name;
    uint32_t name_len;
    iovec* iov;
    int32_t count;
    uint64_t control;
    uint32_t control_len, flags;
  };
  if (!vm::range_in_guest(addr, sizeof(Header))) return Sys::fail(d::EFAULT_);
  auto& h = *gp<Header>(addr);
  if (h.count < 0 || h.count > 1024) return Sys::fail(d::EINVAL_);
  msghdr msg{};
  msg.msg_iov = h.iov;
  msg.msg_iovlen = h.count;
  Address peer;
  if (h.name) {
    if (receive) {
      if (!vm::range_in_guest(h.name, std::min(h.name_len, 28u))) return Sys::fail(d::EFAULT_);
    } else if (int e = peer.read(h.name, h.name_len)) {
      return Sys::fail(e);
    }
    msg.msg_name = peer.ptr();
    msg.msg_namelen = peer.len;
  }
  if (!receive) {
    if (h.control_len) return Sys::fail(d::ENOTSUP_);
    return host(sendmsg(fd, &msg, flags | MSG_NOSIGNAL));
  }
  ssize_t r = recvmsg(fd, &msg, flags);
  if (r < 0) return Sys::fail(d::err(errno));
  if (h.name) {
    peer.len = msg.msg_namelen;
    peer.write(gp<void>(h.name), &h.name_len);
  }
  h.control_len = 0;
  h.flags = (msg.msg_flags & MSG_TRUNC) ? 0x10 : 0;
  return Sys::ok(r);
}

Sys open_socket(int domain, int type, int protocol) {
  if (domain == 2 || domain == 30) {
    if ((type != SOCK_STREAM && type != SOCK_DGRAM) ||
        (protocol && protocol != IPPROTO_TCP && protocol != IPPROTO_UDP))
      return Sys::fail(d::EPROTONOSUPPORT_);
    return host(socket(domain == 2 ? AF_INET : AF_INET6, type, protocol));
  }
  // PF_SYSTEM: configd needs an event socket even when no events arrive.
  if (domain == 32 && protocol == 1) return host(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  if (domain == 32 && protocol == 2) {
    // Keep the other end of the inert kernel control socket outside the guest's fd range.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC, 0, pair)) return Sys::fail(d::err(errno));
    int keep = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
    close(pair[1]);
    if (keep < 0) { close(pair[0]); return Sys::fail(d::EMFILE_); }
    return Sys::ok(pair[0]);
  }
  ILOG(kMissing, "socket domain %d type %d protocol %d", domain, type, protocol);
  return Sys::fail(d::EAFNOSUPPORT_);
}

Sys connect_socket(int fd, Address& dst) {
  Sys result = host(connect(fd, dst.ptr(), dst.len));
  if (!result.err || result.err == d::EINPROGRESS_) kevent::socket_connecting(fd);
  return result;
}

Sys socket_option(int fd, const uint64_t* a, bool get) {
  int level = a[1], opt = a[2];
  int domain;
  socklen_t domain_len = sizeof domain;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &domain, &domain_len) ||
      (domain != AF_INET && domain != AF_INET6)) {
    // The event descriptor and local socket pairs have advisory options.
    if (get && a[3] && a[4]) memset(gp<void>(a[3]), 0, std::min(*gp<uint32_t>(a[4]), 4096u));
    return Sys::ok();
  }
  const bool out_if = get && level == IPPROTO_IP && opt == kIpOutIf;
  if (level == 0xffff) {
    level = SOL_SOCKET;
    switch (opt) {
      case 4: opt = SO_REUSEADDR; break;
      case 8: opt = SO_KEEPALIVE; break;
      case 0x20: opt = SO_BROADCAST; break;
      case 0x200: opt = SO_REUSEPORT; break;
      case 0x1001: opt = SO_SNDBUF; break;
      case 0x1002: opt = SO_RCVBUF; break;
      case 0x1005: opt = SO_SNDTIMEO; break;
      case 0x1006: opt = SO_RCVTIMEO; break;
      case 0x1007: opt = SO_ERROR; break;
      case 0x1008: opt = SO_TYPE; break;
      case 0x1022: if (!get) return Sys::ok(); [[fallthrough]];  // send uses MSG_NOSIGNAL
      default: return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IP && opt == 3) {
    opt = IP_TOS;
  } else if (level == IPPROTO_TCP && opt == 1) {
    opt = TCP_NODELAY;
  } else if (level == IPPROTO_IPV6 && opt == 27) {
    opt = IPV6_V6ONLY;
  } else if (!out_if) {
    return Sys::fail(d::ENOPROTOOPT_);
  }
  if (!get) return host(setsockopt(fd, level, opt, gp<void>(a[3]), a[4]));
  auto* len = gp<socklen_t>(a[4]);
  if (out_if || (level == SOL_SOCKET && opt == SO_ERROR)) {
    if (!vm::range_in_guest(a[4], sizeof *len) || !vm::range_in_guest(a[3], sizeof(int)))
      return Sys::fail(d::EFAULT_);
    if (*len < sizeof(int)) return Sys::fail(d::EINVAL_);
    int value = 0;
    *len = sizeof value;
    if (out_if) {
      // Network.framework associates a connected socket with its NECP path.
      sockaddr_storage peer{};
      socklen_t size = sizeof peer;
      if (!getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size)) value = kInterfaceIndex;
      else if (errno != ENOTCONN) return Sys::fail(d::err(errno));
    } else {
      if (getsockopt(fd, level, opt, &value, len) < 0) return Sys::fail(d::err(errno));
      if (value) value = d::err(value);
    }
    *gp<int>(a[3]) = value;
    return Sys::ok();
  }
  return host(getsockopt(fd, level, opt, gp<void>(a[3]), len));
}

// A UDP connect selects a route without sending any packets.
bool ipv4_route() {
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(80);
  dst.sin_addr.s_addr = htonl(0xc0000201);
  bool ok = connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof dst) == 0;
  close(fd);
  return ok;
}

Sys necp_action(const uint64_t* a) {
  auto* id = gp<uint8_t>(a[2]);
  auto* buf = gp<uint8_t>(a[4]);
  size_t size = a[5];
  if (a[3] && !vm::range_in_guest(a[2], a[3])) return Sys::fail(d::EFAULT_);
  if (size && !vm::range_in_guest(a[4], size)) return Sys::fail(d::EFAULT_);
  if (a[1] == 9) {  // COPY_INTERFACE
    struct Interface {
      char name[16];
      uint32_t index, generation, type, delegate, flags, mtu;
    };
    if (a[3] != 4 || size < sizeof(Interface)) return Sys::fail(d::EINVAL_);
    auto* hs = shm::host_state();
    uint32_t tr = hs ? hs->net_transport.load(std::memory_order_relaxed) : g_host_net_transport.load(std::memory_order_relaxed);
    uint32_t nflags = hs ? hs->net_flags.load(std::memory_order_relaxed) : g_host_net_flags.load(std::memory_order_relaxed);
    // NECP interface types: 1=Wifi, 2=Cellular, 3=Wired.
    uint32_t necp_type = (tr == 1) ? 1u : (tr == 2) ? 2u : 3u;
    uint32_t if_flags = 0x1400u | ((nflags & 1u) ? 0x0001u : 0u);
    Interface iface{"en0", kInterfaceIndex, 1, necp_type, 0, if_flags, 1500};
    memset(buf, 0, size);
    memcpy(buf, &iface, sizeof iface);
    return Sys::ok();
  }
  if (a[3] != 16) return Sys::fail(d::EINVAL_);
  switch (a[1]) {
    case 1:  // ADD
      if (getrandom(id, 16, 0) != 16) return Sys::fail(d::EIO_);
      id[9] &= ~1;
      return Sys::ok();
    case 2: case 18: return Sys::ok();
    case 4: case 16: case 26: {
      static constexpr uint8_t empty[16]{};
      if (!memcmp(id, empty, 16)) return Sys::fail(d::ENOENT_);
      // NECP results use packed TLVs with a one-byte type and a native 32-bit length.
      struct __attribute__((packed)) Field { uint8_t type; uint32_t length, value; };
      auto* hs = shm::host_state();
      bool seen = hs ? (hs->net_seen.load(std::memory_order_relaxed) != 0) : g_host_net_seen.load(std::memory_order_relaxed);
      bool up = seen ? (hs ? (hs->net_online.load(std::memory_order_relaxed) != 0) : g_host_net_online.load(std::memory_order_relaxed)) : ipv4_route();
      Field result[] = {{7, 4, up ? 0x24u : 0u}, {2, 4, 1}, {5, 4, kInterfaceIndex}, {10, 4, 1500}};
      if (size < sizeof result) return Sys::fail(d::ERANGE_);
      memcpy(buf, result, sizeof result);
      return Sys::ok(sizeof result);
    }
    case 17:  // ADD_FLOW
      if (size < 36) return Sys::fail(d::EINVAL_);
      if (getrandom(buf + 16, 16, 0) != 16) return Sys::fail(d::EIO_);
      buf[25] |= 1;
      return Sys::ok();
    default: return Sys::fail(d::ENOTSUP_);
  }
}
}  // namespace

void set_host_network(bool online, uint32_t transport, uint32_t flags) {
  if (auto* hs = shm::host_state()) {
    hs->net_online.store(online ? 1u : 0u, std::memory_order_relaxed);
    hs->net_transport.store(transport, std::memory_order_relaxed);
    hs->net_flags.store(flags, std::memory_order_relaxed);
    hs->net_seen.store(1u, std::memory_order_relaxed);
  }
  g_host_net_online.store(online, std::memory_order_relaxed);
  g_host_net_transport.store(transport, std::memory_order_relaxed);
  g_host_net_flags.store(flags, std::memory_order_relaxed);
  g_host_net_seen.store(true, std::memory_order_relaxed);
}

namespace {
constexpr uint16_t kHostWifiPort = 27045;

struct HostWifiNet {
  std::string ssid;
  uint8_t bssid[6]{};
  int32_t rssi = -70;
  int32_t freq = 2412;
  int32_t channel = 1;
  std::string security;
};

struct HostWifiState {
  bool enabled = true;
  bool connected = false;
  std::string ssid;
  uint8_t bssid[6]{};
  int32_t rssi = -100;
  int32_t freq = 0;
  int32_t channel = 0;
  int32_t link_speed = 0;
  uint32_t ip_be = 0;
};

std::mutex g_wifi_mu;
std::vector<HostWifiNet> g_wifi_scan_cache;
size_t g_wifi_scan_cursor = 0;

std::string host_wifi_rpc(const std::string& req_json) {
  int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return {};
  timeval tv{};
  tv.tv_sec = 0;
  tv.tv_usec = 500000;  // 500ms timeout so ioctl never hangs
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(kHostWifiPort);
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
    close(fd);
    return {};
  }
  std::string line = req_json + "\n";
  if (send(fd, line.data(), line.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(line.size())) {
    close(fd);
    return {};
  }
  std::string out;
  char buf[4096];
  ssize_t r;
  while ((r = recv(fd, buf, sizeof buf, 0)) > 0) {
    out.append(buf, static_cast<size_t>(r));
    if (out.find('\n') != std::string::npos || out.size() > 65536) break;
  }
  close(fd);
  return out;
}

std::string json_str(const std::string& s, const char* key, size_t start = 0, size_t end = std::string::npos) {
  std::string pat = std::string("\"") + key + "\":\"";
  size_t p = s.find(pat, start);
  if (p == std::string::npos || (end != std::string::npos && p >= end)) return {};
  p += pat.size();
  std::string out;
  while (p < s.size() && (end == std::string::npos || p < end)) {
    char c = s[p++];
    if (c == '\\' && p < s.size()) {
      out.push_back(s[p++]);
    } else if (c == '"') {
      break;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

int32_t json_int(const std::string& s, const char* key, int32_t def = 0, size_t start = 0, size_t end = std::string::npos) {
  std::string pat = std::string("\"") + key + "\":";
  size_t p = s.find(pat, start);
  if (p == std::string::npos || (end != std::string::npos && p >= end)) return def;
  p += pat.size();
  return static_cast<int32_t>(strtol(s.c_str() + p, nullptr, 10));
}

bool json_bool(const std::string& s, const char* key, bool def = false, size_t start = 0, size_t end = std::string::npos) {
  std::string pat = std::string("\"") + key + "\":";
  size_t p = s.find(pat, start);
  if (p == std::string::npos || (end != std::string::npos && p >= end)) return def;
  p += pat.size();
  if (s.compare(p, 4, "true") == 0) return true;
  if (s.compare(p, 5, "false") == 0) return false;
  return def;
}

void parse_mac(const std::string& mac, uint8_t out[6]) {
  memset(out, 0, 6);
  unsigned v[6]{};
  if (sscanf(mac.c_str(), "%x:%x:%x:%x:%x:%x", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) {
    for (int i = 0; i < 6; ++i) out[i] = static_cast<uint8_t>(v[i]);
  }
}

HostWifiState query_host_wifi_state() {
  HostWifiState st;
  std::string resp = host_wifi_rpc("{\"op\":\"state\"}");
  if (resp.empty()) return st;
  st.enabled = json_bool(resp, "enabled", true);
  st.connected = json_bool(resp, "connected", false);
  st.ssid = json_str(resp, "ssid");
  parse_mac(json_str(resp, "bssid"), st.bssid);
  st.rssi = json_int(resp, "rssi", -100);
  st.freq = json_int(resp, "freq", 0);
  st.channel = json_int(resp, "channel", 0);
  st.link_speed = json_int(resp, "link_speed", 0);
  std::string ip = json_str(resp, "ip");
  in_addr ia{};
  if (!ip.empty() && inet_pton(AF_INET, ip.c_str(), &ia) == 1) st.ip_be = ia.s_addr;
  return st;
}

void refresh_host_wifi_scan() {
  std::string resp = host_wifi_rpc("{\"op\":\"scan\"}");
  std::vector<HostWifiNet> nets;
  size_t arr = resp.find("\"networks\":[");
  if (arr != std::string::npos) {
    size_t pos = arr + 12;
    while (true) {
      size_t obj = resp.find('{', pos);
      if (obj == std::string::npos) break;
      size_t end = resp.find('}', obj);
      if (end == std::string::npos) break;
      HostWifiNet net;
      net.ssid = json_str(resp, "ssid", obj, end);
      parse_mac(json_str(resp, "bssid", obj, end), net.bssid);
      net.rssi = json_int(resp, "rssi", -70, obj, end);
      net.freq = json_int(resp, "freq", 2412, obj, end);
      net.channel = json_int(resp, "channel", 1, obj, end);
      net.security = json_str(resp, "security", obj, end);
      if (!net.ssid.empty()) nets.push_back(std::move(net));
      pos = end + 1;
    }
  }
  std::lock_guard<std::mutex> lk(g_wifi_mu);
  g_wifi_scan_cache = std::move(nets);
  g_wifi_scan_cursor = 0;
}

struct Apple80211Req {
  char if_name[16];
  uint32_t type;
  int32_t val;
  uint32_t len;
  uint32_t pad;
  uint64_t data;
};
static_assert(sizeof(Apple80211Req) == 40);

struct Apple80211Channel {
  uint32_t version;
  uint32_t channel;
  uint32_t flags;
};

struct Apple80211ScanResult {
  uint32_t version;
  Apple80211Channel channel;
  int32_t rssi;
  int32_t noise;
  uint16_t beacon_interval;
  uint16_t cap;
  uint8_t bssid[6];
  uint8_t nr_rates;
  uint8_t pad0;
  uint32_t rates[15];
  uint32_t ssid_len;
  uint8_t ssid[32];
  uint32_t age;
  uint32_t ie_len;
  uint64_t ie;
};

uint32_t channel_flags(int32_t ch) {
  // 0x2=20MHz, 0x8=2GHz, 0x10=5GHz
  return ch > 14 ? (0x2u | 0x10u) : (0x2u | 0x8u);
}
}  // namespace

bool wifi_ioctl(int /*fd*/, uint32_t req, uint64_t arg, Sys* out) {
  if (!arg) return false;
  switch (req) {
    case 0xc0206911u:  // SIOCGIFFLAGS
    case 0x80206910u:  // SIOCSIFFLAGS
    case 0xc0206921u:  // SIOCGIFADDR
    case 0xc0206933u:  // SIOCGIFMTU
    case 0xc020695bu:  // SIOCGIFCAP
    case 0xc02069adu:  // SIOCGIFFUNCTIONALTYPE
    {
      if (!vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      auto* ifr = gp<char>(arg);
      if (strncmp(ifr, "en0", 4) != 0) return false;
      if (req == 0xc0206911u) {
        int16_t fl = static_cast<int16_t>(0x8863);  // UP|BROADCAST|RUNNING|SIMPLEX|MULTICAST
        memcpy(ifr + 16, &fl, sizeof fl);
      } else if (req == 0xc0206933u) {
        int32_t mtu = 1500;
        memcpy(ifr + 16, &mtu, sizeof mtu);
      } else if (req == 0xc020695bu) {
        memset(ifr + 16, 0, 16);
      } else if (req == 0xc02069adu) {
        uint32_t ft = 2;  // IFRTYPE_FUNCTIONAL_WIFI_INFRA
        memcpy(ifr + 16, &ft, sizeof ft);
      } else if (req == 0xc0206921u) {
        HostWifiState st = query_host_wifi_state();
        uint8_t sin[16]{};
        sin[0] = 16;
        sin[1] = 2;  // AF_INET
        memcpy(sin + 4, &st.ip_be, 4);
        memcpy(ifr + 16, sin, 16);
      }
      *out = Sys::ok();
      return true;
    }
    case 0xc0286938u: {  // SIOCGIFMEDIA
      if (!vm::range_in_guest(arg, 40)) { *out = Sys::fail(d::EFAULT_); return true; }
      auto* ifm = gp<char>(arg);
      if (strncmp(ifm, "en0", 4) != 0) return false;
      HostWifiState st = query_host_wifi_state();
      int32_t current = 0x80;  // IFM_IEEE80211
      int32_t mask = 0;
      int32_t status = st.connected ? 0x3 : 0x1;  // IFM_AVALID | (IFM_ACTIVE)
      int32_t active = 0x80;
      int32_t count = 0;
      memcpy(ifm + 16, &current, 4);
      memcpy(ifm + 20, &mask, 4);
      memcpy(ifm + 24, &status, 4);
      memcpy(ifm + 28, &active, 4);
      memcpy(ifm + 32, &count, 4);
      *out = Sys::ok();
      return true;
    }
    case 0xc02869c9u:  // SIOCGA80211
    case 0x802869c8u:  // SIOCSA80211
    {
      if (!vm::range_in_guest(arg, sizeof(Apple80211Req))) { *out = Sys::fail(d::EFAULT_); return true; }
      auto* r = gp<Apple80211Req>(arg);
      if (strncmp(r->if_name, "en0", 4) != 0) return false;
      const bool is_set = (req == 0x802869c8u);
      auto write_data = [&](const void* src, size_t n) -> bool {
        if (!r->data || r->len < n) return false;
        if (!vm::range_in_guest(r->data, n)) return false;
        memcpy(gp<void>(r->data), src, n);
        r->len = static_cast<uint32_t>(n);
        return true;
      };
      if (is_set) {
        switch (r->type) {
          case 10:  // APPLE80211_IOC_SCAN_REQ
          case 86:  // APPLE80211_IOC_SCAN_REQ_MULTIPLE
            refresh_host_wifi_scan();
            *out = Sys::ok();
            return true;
          case 19:  // APPLE80211_IOC_POWER
          case 5:   // POWERSAVE
          case 6:   // PROTMODE
          case 51:  // COUNTRY_CODE
            *out = Sys::ok();
            return true;
          case 22:  // APPLE80211_IOC_DISASSOCIATE
            (void)host_wifi_rpc("{\"op\":\"disconnect\"}");
            *out = Sys::ok();
            return true;
          case 20: {  // APPLE80211_IOC_ASSOCIATE
            // apple80211_assoc_data: version(4), ad_mode(2), ad_auth_lower(2), ad_auth_upper(2),
            // ad_key(44), ad_ssid_len(4), ad_ssid[32] ...
            if (r->data && r->len >= 96 && vm::range_in_guest(r->data, 96)) {
              const auto* p = gp<uint8_t>(r->data);
              uint32_t slen = 0;
              memcpy(&slen, p + 56, 4);
              if (slen > 0 && slen <= 32) {
                std::string ssid(reinterpret_cast<const char*>(p + 60), slen);
                std::string json = "{\"op\":\"connect\",\"ssid\":\"" + ssid + "\"}";
                (void)host_wifi_rpc(json);
              }
            }
            *out = Sys::ok();
            return true;
          }
          default:
            ILOG(kMissing, "apple80211 SET ioc %u", r->type);
            *out = Sys::ok();
            return true;
        }
      }
      // GET (SIOCGA80211)
      switch (r->type) {
        case 1: {  // APPLE80211_IOC_SSID
          HostWifiState st = query_host_wifi_state();
          if (!st.connected || st.ssid.empty()) { r->len = 0; *out = Sys::ok(); return true; }
          size_t n = std::min<size_t>(st.ssid.size(), 32);
          if (!write_data(st.ssid.data(), n)) { *out = Sys::fail(d::EFAULT_); return true; }
          *out = Sys::ok();
          return true;
        }
        case 2: {  // APPLE80211_IOC_AUTH_TYPE
          uint32_t d3[3] = {1, 1, 8};  // version=1, lower=OPEN, upper=WPA2_PSK
          write_data(d3, sizeof d3);
          *out = Sys::ok();
          return true;
        }
        case 4: {  // APPLE80211_IOC_CHANNEL
          HostWifiState st = query_host_wifi_state();
          uint32_t ch = st.channel > 0 ? static_cast<uint32_t>(st.channel) : 1u;
          struct { uint32_t version; Apple80211Channel ch; } cd{1, {1, ch, channel_flags(static_cast<int32_t>(ch))}};
          write_data(&cd, sizeof cd);
          *out = Sys::ok();
          return true;
        }
        case 5: r->val = 0; *out = Sys::ok(); return true;   // POWERSAVE
        case 6: r->val = 0; *out = Sys::ok(); return true;   // PROTMODE
        case 7: r->val = 20; *out = Sys::ok(); return true;  // TXPOWER
        case 8: {  // RATE
          HostWifiState st = query_host_wifi_state();
          r->val = st.link_speed > 0 ? st.link_speed : 54;
          *out = Sys::ok();
          return true;
        }
        case 9: {  // BSSID
          HostWifiState st = query_host_wifi_state();
          write_data(st.bssid, 6);
          *out = Sys::ok();
          return true;
        }
        case 11: {  // APPLE80211_IOC_SCAN_RESULT
          std::lock_guard<std::mutex> lk(g_wifi_mu);
          if (g_wifi_scan_cursor >= g_wifi_scan_cache.size()) {
            *out = Sys::fail(d::EAGAIN_);
            return true;
          }
          const HostWifiNet& net = g_wifi_scan_cache[g_wifi_scan_cursor++];
          Apple80211ScanResult sr{};
          sr.version = 1;
          sr.channel = {1, static_cast<uint32_t>(net.channel > 0 ? net.channel : 1), channel_flags(net.channel)};
          sr.rssi = net.rssi;
          sr.noise = -95;
          sr.beacon_interval = 100;
          sr.cap = (net.security == "open") ? 0x0001u : 0x0011u;  // ESS | (PRIVACY)
          memcpy(sr.bssid, net.bssid, 6);
          sr.nr_rates = 2;
          sr.rates[0] = 54;
          sr.rates[1] = 130;
          sr.ssid_len = static_cast<uint32_t>(std::min<size_t>(net.ssid.size(), 32));
          memcpy(sr.ssid, net.ssid.data(), sr.ssid_len);
          if (!write_data(&sr, sizeof sr)) { *out = Sys::fail(d::EFAULT_); return true; }
          *out = Sys::ok();
          return true;
        }
        case 12: {  // CARD_CAPABILITIES
          struct { uint32_t version; uint8_t caps[11]; } cd{};
          cd.version = 1;
          cd.caps[0] = 0xFF;
          cd.caps[1] = 0xFF;
          cd.caps[2] = 0xFF;
          write_data(&cd, sizeof cd);
          *out = Sys::ok();
          return true;
        }
        case 13: {  // STATE
          HostWifiState st = query_host_wifi_state();
          r->val = st.connected ? 4 : 0;  // APPLE80211_S_RUN : APPLE80211_S_INIT
          *out = Sys::ok();
          return true;
        }
        case 14: r->val = 0x30; *out = Sys::ok(); return true;  // PHY_MODE (11n|11ac)
        case 15: r->val = 1; *out = Sys::ok(); return true;     // OP_MODE (STA)
        case 16: {  // RSSI
          HostWifiState st = query_host_wifi_state();
          struct { uint32_t version; uint32_t num_radios; uint32_t unit; int32_t rssi[4]; int32_t agg; int32_t ext[4]; int32_t agg_ext; } rd{};
          rd.version = 1;
          rd.num_radios = 1;
          rd.unit = 1;
          rd.rssi[0] = st.rssi;
          rd.agg = st.rssi;
          write_data(&rd, sizeof rd);
          *out = Sys::ok();
          return true;
        }
        case 17: {  // NOISE
          struct { uint32_t version; uint32_t num_radios; uint32_t unit; int32_t noise[4]; int32_t agg; int32_t ext[4]; int32_t agg_ext; } nd{};
          nd.version = 1;
          nd.num_radios = 1;
          nd.unit = 1;
          nd.noise[0] = -95;
          nd.agg = -95;
          write_data(&nd, sizeof nd);
          *out = Sys::ok();
          return true;
        }
        case 19: {  // POWER
          HostWifiState st = query_host_wifi_state();
          struct { uint32_t version; uint32_t num_radios; uint32_t power_state[4]; } pd{};
          pd.version = 1;
          pd.num_radios = 1;
          pd.power_state[0] = st.enabled ? 1u : 0u;
          write_data(&pd, sizeof pd);
          *out = Sys::ok();
          return true;
        }
        case 27: {  // SUPPORTED_CHANNELS
          struct { uint32_t version; uint32_t count; Apple80211Channel ch[20]; } sc{};
          static constexpr int32_t kChs[] = {1,2,3,4,5,6,7,8,9,10,11,36,40,44,48,149,153,157,161,165};
          sc.version = 1;
          sc.count = 20;
          for (int i = 0; i < 20; ++i) sc.ch[i] = {1, static_cast<uint32_t>(kChs[i]), channel_flags(kChs[i])};
          write_data(&sc, sizeof sc);
          *out = Sys::ok();
          return true;
        }
        case 28: r->val = 1; *out = Sys::ok(); return true;  // LOCALE
        case 44: write_data("1.0", 4); *out = Sys::ok(); return true;        // DRIVER_VERSION
        case 45: write_data("Broadcom", 9); *out = Sys::ok(); return true;   // HARDWARE_VERSION
        case 51: write_data("CN", 3); *out = Sys::ok(); return true;         // COUNTRY_CODE
        default:
          ILOG(kMissing, "apple80211 GET ioc %u", r->type);
          *out = Sys::fail(d::ENOTSUP_);
          return true;
      }
    }
  }
  return false;
}

// The static NDK resolver cannot query this phone's DNS. Use Android's resolver
// socket for AF_INET / SOCK_STREAM results, with the app's default network.
Sys resolve4(const uint64_t* a) {
  if (!a[5] || a[5] > 254) return Sys::fail(d::EINVAL_);
  if (!vm::range_in_guest(a[4], a[5]) || !vm::range_in_guest(a[3], sizeof(size_t)))
    return Sys::fail(d::EFAULT_);
  const char* name = gp<char>(a[4]);
  for (size_t i = 0; i < a[5]; ++i)
    if (static_cast<unsigned char>(name[i]) <= ' ') return Sys::fail(d::EINVAL_);
  auto* len = gp<size_t>(a[3]);
  size_t cap = *len;
  if (!vm::range_in_guest(a[2], cap)) return Sys::fail(d::EFAULT_);
  *len = 0;
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return Sys::fail(d::err(errno));
  sockaddr_un server{AF_UNIX, "/dev/socket/dnsproxyd"};
  char query[320];
  int n = snprintf(query, sizeof query, "getaddrinfo %.*s ^ 0 2 1 6 0", int(a[5]), name) + 1;
  char status[4];
  if (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof server) == 0 &&
      send(fd, query, n, MSG_NOSIGNAL) == n && recv(fd, status, 4, MSG_WAITALL) == 4 &&
      !memcmp(status, "222", 4)) {
    // Presence, flags, family, type, protocol and address length are big-endian.
    // The sockaddr itself is native. No canonical name was requested.
    uint32_t present;
    struct Result { uint32_t header[5]; sockaddr_in addr; uint32_t canon_len; } result;
    while (*len + 4 <= cap && recv(fd, &present, sizeof present, MSG_WAITALL) == sizeof present && present &&
           recv(fd, &result, sizeof result, MSG_WAITALL) == sizeof result &&
           ntohl(result.header[4]) == sizeof(sockaddr_in) &&
           result.addr.sin_family == AF_INET && !result.canon_len) {
      memcpy(gp<uint8_t>(a[2]) + *len, &result.addr.sin_addr, 4);
      *len += 4;
    }
  }
  close(fd);
  return Sys::ok();
}

bool net_call(int n, const uint64_t* a, Sys* out) {
  int fd = a[0];
  switch (n) {
    case B_socket: *out = open_socket(a[0], a[1], a[2]); return true;
    case B_socketpair: {
      int pair[2];
      int domain = a[0] == 1 ? AF_UNIX : int(a[0]);
      *out = host(socketpair(domain, a[1], a[2], pair));
      if (!out->err) memcpy(gp<void>(a[3]), pair, sizeof pair);
      return true;
    }
    case B_connectx: {
      struct Endpoints {
        uint32_t srcif;
        uint64_t src;
        uint32_t src_len;
        uint64_t dst;
        uint32_t dst_len;
      };
      if (!vm::range_in_guest(a[1], sizeof(Endpoints))) { *out = Sys::fail(d::EFAULT_); return true; }
      Endpoints ep;
      memcpy(&ep, gp<void>(a[1]), sizeof ep);
      if (ep.srcif || a[5]) { *out = Sys::fail(d::ENOTSUP_); return true; }
      Address dst, src;
      int e = dst.read(ep.dst, ep.dst_len);
      // WebKit retries QUIC path migration indefinitely without NECP flow
      // registrations. Let its TCP candidate win before it starts migrating.
      if (!e && dst.storage.ss_family == AF_INET &&
          reinterpret_cast<sockaddr_in*>(dst.ptr())->sin_port == htons(443) &&
          std::string_view(g_exe_path).ends_with("/com.apple.WebKit.Networking")) {
        int type;
        socklen_t length = sizeof type;
        if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_DGRAM)
          e = d::err(ENETUNREACH);
      }
      if (!e && ep.src) {
        e = src.read(ep.src, ep.src_len);
        if (!e && bind(fd, src.ptr(), src.len) < 0) e = d::err(errno);
      }
      *out = e ? Sys::fail(e) : connect_socket(fd, dst);
      return true;
    }
    case B_bind: case B_connect: case B_connect_nocancel: {
      Address addr;
      int e = addr.read(a[1], a[2]);
      if (e == d::EAFNOSUPPORT_ && n != B_bind && gp<uint8_t>(a[1])[1] == 32)
        *out = Sys::ok();  // PF_SYSTEM control socket
      else if (e) *out = Sys::fail(e);
      else *out = n == B_bind ? host(bind(fd, addr.ptr(), addr.len)) : connect_socket(fd, addr);
      return true;
    }
    case B_getsockname: case B_getpeername: case B_recvfrom: case B_recvfrom_nocancel: {
      bool recv = n == B_recvfrom || n == B_recvfrom_nocancel;
      uint64_t dst = a[recv ? 4 : 1], len = a[recv ? 5 : 2];
      if ((!recv || dst) && (!vm::range_in_guest(len, 4) ||
          !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), 28u)))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      Address addr;
      ssize_t r;
      if (recv) {
        auto receive = [&] {
          return recvfrom(fd, gp<void>(a[1]), a[2], message_flags(a[3]),
                          dst ? addr.ptr() : nullptr, dst ? &addr.len : nullptr);
        };
        r = receive();
        if (r < 0 && errno == EFAULT && memobj::prepare_write(a[1], a[2])) r = receive();
      } else {
        r = n == B_getpeername ? getpeername(fd, addr.ptr(), &addr.len)
                              : getsockname(fd, addr.ptr(), &addr.len);
      }
      if (r >= 0 && dst) addr.write(gp<void>(dst), gp<uint32_t>(len));
      *out = host(r);
      return true;
    }
    case B_sendto: case B_sendto_nocancel: {
      Address addr;
      int e = a[4] ? addr.read(a[4], a[5]) : 0;
      *out = e ? Sys::fail(e) : host(sendto(fd, gp<void>(a[1]), a[2], MSG_NOSIGNAL | message_flags(a[3]),
                                            a[4] ? addr.ptr() : nullptr, a[4] ? addr.len : 0));
      return true;
    }
    case B_sendmsg: case B_sendmsg_nocancel: case B_recvmsg: case B_recvmsg_nocancel:
      *out = socket_message(fd, a[1], message_flags(a[2]), n == B_recvmsg || n == B_recvmsg_nocancel);
      return true;
    case B_shutdown: *out = host(shutdown(fd, a[1])); return true;
    case B_getsockopt: case B_setsockopt:
      *out = socket_option(fd, a, n == B_getsockopt);
      return true;
    case B_necp_open: *out = host(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)); return true;
    case B_necp_client_action: *out = necp_action(a); return true;
    default: return false;
  }
}
}  // namespace idroid::trap
