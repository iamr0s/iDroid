// Darwin Internet sockets and Network.framework's network path queries.
#include <arpa/inet.h>
#include <fcntl.h>
#include <net/if.h>
#include <netinet/tcp.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "commpage.h"
#include "darwin.h"
#include "shm.h"
#include "signals.h"
#include "gen/trap_names.inc"
#include "kevent.h"
#include "log.h"
#include "memobj.h"
#include "path.h"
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

uint32_t host_wifi_ifindex() {
  if (auto* hs = shm::host_state()) {
    shm::Hold h(hs->wifi_lock);
    if (hs->wifi_host_ifindex != 0) return hs->wifi_host_ifindex;
    if (hs->wifi_ifname[0] != '\0') {
      uint32_t idx = if_nametoindex(hs->wifi_ifname);
      if (idx != 0) {
        hs->wifi_host_ifindex = idx;
        return idx;
      }
    }
  }
  static std::atomic<uint32_t> s_wlan0{0};
  uint32_t cached = s_wlan0.load(std::memory_order_relaxed);
  if (cached != 0) return cached;
  uint32_t idx = if_nametoindex("wlan0");
  if (idx != 0) s_wlan0.store(idx, std::memory_order_relaxed);
  return idx;
}

uint32_t host_wifi_ipv4_be() {
  if (auto* hs = shm::host_state()) {
    if (hs->wifi_state_valid.load(std::memory_order_acquire) != 0) {
      shm::Hold h(hs->wifi_lock);
      if (hs->wifi_enabled && hs->wifi_ip_be != 0) return hs->wifi_ip_be;
    }
  }
  return 0;
}

uint32_t host_wifi_net_id() {
  if (auto* hs = shm::host_state()) {
    if (hs->wifi_state_valid.load(std::memory_order_acquire) != 0) {
      shm::Hold h(hs->wifi_lock);
      if (hs->wifi_enabled && hs->wifi_net_id != 0) return hs->wifi_net_id;
    }
  }
  return 0;
}

uint32_t host_wifi_netmask_be() {
  char ifn[IFNAMSIZ] = "wlan0";
  if (auto* hs = shm::host_state()) {
    shm::Hold h(hs->wifi_lock);
    if (hs->wifi_ifname[0] != '\0') {
      snprintf(ifn, sizeof ifn, "%s", hs->wifi_ifname);
    }
  }
  int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (s >= 0) {
    ifreq ifr{};
    snprintf(ifr.ifr_name, sizeof ifr.ifr_name, "%s", ifn);
    uint32_t mask = 0;
    if (ioctl(s, SIOCGIFNETMASK, &ifr) == 0) {
      mask = reinterpret_cast<sockaddr_in*>(&ifr.ifr_addr)->sin_addr.s_addr;
    }
    close(s);
    if (mask != 0) return mask;
  }
  return htonl(0xffffff00u);
}

bool is_carplay_or_lan_daemon() {
  std::string_view exe(idroid::g_exe_path);
  return exe.ends_with("/airplayd") || exe.ends_with("/mDNSResponder") ||
         exe.ends_with("/rapportd") || exe.ends_with("/sharingd") ||
         exe.ends_with("/carkitd") || exe.ends_with("/caraccessoryd") ||
         exe.ends_with("/avconferenced") || exe.ends_with("/wifid") ||
         exe.ends_with("/lockdownd");
}

void format_peer_addr(const sockaddr* sa, char* out, size_t cap) {
  if (!sa || cap == 0) { if (cap) out[0] = 0; return; }
  char ip[INET6_ADDRSTRLEN] = {};
  if (sa->sa_family == AF_INET) {
    const auto* sin = reinterpret_cast<const sockaddr_in*>(sa);
    inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof(ip));
    snprintf(out, cap, "%s:%u", ip, static_cast<unsigned>(ntohs(sin->sin_port)));
  } else if (sa->sa_family == AF_INET6) {
    const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(sa);
    inet_ntop(AF_INET6, &sin6->sin6_addr, ip, sizeof(ip));
    snprintf(out, cap, "[%s]:%u", ip, static_cast<unsigned>(ntohs(sin6->sin6_port)));
  } else {
    snprintf(out, cap, "af=%u", static_cast<unsigned>(sa->sa_family));
  }
}

// Stamps Android's explicit network fwmark (0x10000 | netId, rule 16000: lookup wlan0) onto `fd`
// via /dev/socket/fwmarkd (SELECT_NETWORK = 2) so Wireless CarPlay / Bonjour / AirPlay sockets
// bypass VPN (tun0, rule 24000) and Dual-Wi-Fi secondary interfaces (wlan2, rule 20000).
bool bind_fd_to_wifi_network(int fd) {
  if (fd < 0) return false;
  uint32_t net_id = host_wifi_net_id();
  if (net_id == 0) return false;
  int fw = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fw < 0) return false;
  timeval tv{0, 100000};  // 100ms cap
  (void)setsockopt(fw, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  (void)setsockopt(fw, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  sockaddr_un sun{};
  sun.sun_family = AF_UNIX;
  constexpr char kFwmarkPath[] = "/dev/socket/fwmarkd";
  memcpy(sun.sun_path, kFwmarkPath, sizeof kFwmarkPath);
  if (connect(fw, reinterpret_cast<sockaddr*>(&sun),
              static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sizeof(kFwmarkPath))) != 0) {
    close(fw);
    return false;
  }
  struct FwmarkCommand {
    uint32_t cmd_id;            // SELECT_NETWORK = 2
    uint32_t net_id;            // ConnectivityManager Network netId
    uint32_t uid;               // 0
    uint32_t traffic_ctrl_info; // 0
  } cmd{2u, net_id, 0u, 0u};
  iovec iov{&cmd, sizeof cmd};
  alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int))]{};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof cbuf;
  cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
  cmsg->cmsg_level = SOL_SOCKET;
  cmsg->cmsg_type = SCM_RIGHTS;
  cmsg->cmsg_len = CMSG_LEN(sizeof(int));
  memcpy(CMSG_DATA(cmsg), &fd, sizeof(int));
  bool ok = false;
  if (sendmsg(fw, &msg, MSG_NOSIGNAL) == static_cast<ssize_t>(sizeof cmd)) {
    int32_t reply = -1;
    if (recv(fw, &reply, sizeof reply, 0) == static_cast<ssize_t>(sizeof reply) && reply == 0) {
      ok = true;
    }
  }
  close(fw);
  return ok;
}

// Routes Wireless CarPlay / Bonjour / LAN traffic directly out of Android's primary Wi-Fi
// interface (e.g. wlan0 -> ip rule 16000 lookup wlan0 via fwmarkd SELECT_NETWORK) even when
// wlan0 is an unvalidated CarPlay SoftAP and Android's default route points to Dual-Wi-Fi wlan2,
// cellular, or VPN (tun0), while leaving WAN internet sockets un-pinned.
void maybe_bind_wifi_if(int fd, const sockaddr* sa) {
  if (fd < 0 || !sa) return;
  if (sa->sa_family == AF_INET6) {
    const auto* s6 = reinterpret_cast<const sockaddr_in6*>(sa);
    const bool is_ll = s6->sin6_addr.s6_addr[0] == 0xfe && (s6->sin6_addr.s6_addr[1] & 0xc0) == 0x80;
    const bool is_mc = s6->sin6_addr.s6_addr[0] == 0xff;
    const uint16_t port6 = ntohs(s6->sin6_port);
    const bool is_mdns = std::string_view(idroid::g_exe_path).ends_with("/mDNSResponder");
    const bool is_any_daemon = IN6_IS_ADDR_UNSPECIFIED(&s6->sin6_addr) && port6 != 0 &&
                               is_carplay_or_lan_daemon() && (!is_mdns || port6 == 5353);
    if (!is_ll && !is_mc && !is_any_daemon) return;
    (void)bind_fd_to_wifi_network(fd);
    uint32_t hif = host_wifi_ifindex();
    if (hif == 0) return;
    if (is_mc) {
      int if_host = static_cast<int>(hif);
      (void)setsockopt(fd, IPPROTO_IPV6, 17 /*IPV6_MULTICAST_IF*/, &if_host, sizeof if_host);
    } else if (is_ll) {
      uint32_t if_be = htonl(hif);
      (void)setsockopt(fd, IPPROTO_IPV6, 76 /*IPV6_UNICAST_IF*/, &if_be, sizeof if_be);
    }
  } else if (sa->sa_family == AF_INET) {
    const auto* s4 = reinterpret_cast<const sockaddr_in*>(sa);
    const uint32_t dst_be = s4->sin_addr.s_addr;
    const uint32_t dst_h = ntohl(dst_be);
    if ((dst_h >> 24) == 127) return;
    if (dst_h == 0) {
      const uint16_t port4 = ntohs(s4->sin_port);
      const bool is_mdns = std::string_view(idroid::g_exe_path).ends_with("/mDNSResponder");
      if (port4 != 0 && is_carplay_or_lan_daemon() && (!is_mdns || port4 == 5353)) {
        (void)bind_fd_to_wifi_network(fd);
      }
      return;
    }
    const bool is_mc = (dst_h & 0xf0000000u) == 0xe0000000u;
    const bool is_ll_or_bcast = (dst_h == 0xffffffffu) || ((dst_h & 0xffff0000u) == 0xa9fe0000u);
    const uint32_t wifi_ip = host_wifi_ipv4_be();
    const uint32_t wifi_ip_h = ntohl(wifi_ip);
    const uint32_t wifi_mask = (wifi_ip != 0) ? host_wifi_netmask_be() : 0;
    const bool same_wifi_subnet =
        (wifi_ip != 0) && ((wifi_ip_h >> 24) != 127) &&
        (((dst_be ^ wifi_ip) & wifi_mask) == 0);
    if (!is_mc && !is_ll_or_bcast && !same_wifi_subnet) return;
    (void)bind_fd_to_wifi_network(fd);
    uint32_t hif = host_wifi_ifindex();
    if (hif == 0) return;
    if (is_mc) {
      ip_mreqn mr{};
      mr.imr_ifindex = static_cast<int>(hif);
      (void)setsockopt(fd, IPPROTO_IP, 32 /*IP_MULTICAST_IF*/, &mr, sizeof mr);
    } else {
      uint32_t if_be = htonl(hif);
      (void)setsockopt(fd, IPPROTO_IP, 50 /*IP_UNICAST_IF*/, &if_be, sizeof if_be);
    }
  }
}

bool local_dgram(int fd) {
  int v = 0;
  socklen_t n = sizeof v;
  if (getsockopt(fd, SOL_SOCKET, SO_DOMAIN, &v, &n) != 0 || v != AF_UNIX) return false;
  n = sizeof v;
  return getsockopt(fd, SOL_SOCKET, SO_TYPE, &v, &n) == 0 && v == SOCK_DGRAM;
}

Sys sent(bool dgram, long r) {
  if (r < 0 && errno == EAGAIN && dgram) return Sys::fail(d::err(ENOBUFS));
  return host(r);
}

constexpr uint32_t kDarwinUnixPath = 104;
constexpr uint32_t kDarwinUnixSize = 2 + kDarwinUnixPath;
constexpr uint32_t kAddressMax = kDarwinUnixSize;

// IPv4 and IPv6 have the same layout after Darwin's length and family bytes. A local
// (AF_UNIX) address names a guest path resolved inside the guest rootfs.
struct Address {
  sockaddr_storage storage{};
  socklen_t len = sizeof storage;
  int dir = -1;

  Address() = default;
  Address(const Address&) = delete;
  Address& operator=(const Address&) = delete;
  ~Address() {
    if (dir >= 0) close(dir);
  }

  sockaddr* ptr() { return reinterpret_cast<sockaddr*>(&storage); }

  int read(uint64_t addr, uint32_t size, bool for_bind = false) {
    if (size < 2) return d::EINVAL_;
    if (!vm::range_in_guest(addr, size)) return d::EFAULT_;
    auto* src = gp<uint8_t>(addr);
    if (src[1] == 1) return read_local(reinterpret_cast<const char*>(src + 2), size - 2, for_bind);
    int family = src[1] == 2 ? AF_INET : src[1] == 30 ? AF_INET6 : AF_UNSPEC;
    if (!family) return d::EAFNOSUPPORT_;
    len = family == AF_INET ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
    if (size < len) return d::EINVAL_;
    memcpy(&storage, src, len);
    storage.ss_family = family;
    if (family == AF_INET6) {
      auto* sin6 = reinterpret_cast<sockaddr_in6*>(&storage);
      if (sin6->sin6_addr.s6_addr[0] == 0xfe && (sin6->sin6_addr.s6_addr[1] & 0xc0) == 0x80) {
        uint16_t kame_scope = (static_cast<uint16_t>(sin6->sin6_addr.s6_addr[2]) << 8) |
                              sin6->sin6_addr.s6_addr[3];
        if (kame_scope != 0) {
          if (sin6->sin6_scope_id == 0) sin6->sin6_scope_id = kame_scope;
          sin6->sin6_addr.s6_addr[2] = 0;
          sin6->sin6_addr.s6_addr[3] = 0;
        }
        if (sin6->sin6_scope_id == 0 || sin6->sin6_scope_id == kInterfaceIndex) {
          uint32_t hif = host_wifi_ifindex();
          if (hif != 0) sin6->sin6_scope_id = hif;
        }
      }
    }
    return 0;
  }

  int read_local(const char* guest, uint32_t room, bool for_bind) {
    auto& un = reinterpret_cast<sockaddr_un&>(storage);
    un.sun_family = AF_UNIX;
    room = std::min(room, kDarwinUnixPath);
    size_t n = strnlen(guest, room);
    if (n == 0) {
      len = offsetof(sockaddr_un, sun_path);
      return 0;
    }
    char name[kDarwinUnixPath + 1];
    memcpy(name, guest, n);
    name[n] = 0;
    char ignored[path::kMax], resolved[path::kMax];
    if (int e = path::resolve(name, !for_bind, ignored, resolved)) return e;
    std::string host_path(path::root(), path::root_len());
    host_path += resolved;
    if (host_path.size() < sizeof un.sun_path) {
      memcpy(un.sun_path, host_path.c_str(), host_path.size() + 1);
      len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + host_path.size() + 1);
      return 0;
    }
    size_t slash = host_path.rfind('/');
    std::string parent = host_path.substr(0, slash ? slash : 1);
    dir = open(parent.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return d::err(errno);
    int m = snprintf(un.sun_path, sizeof un.sun_path, "/proc/self/fd/%d/%s", dir,
                     host_path.c_str() + slash + 1);
    if (m < 0 || static_cast<size_t>(m) >= sizeof un.sun_path) return d::ENAMETOOLONG_;
    len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + m + 1);
    return 0;
  }

  void write(void* dst, uint32_t* size) {
    if (storage.ss_family == AF_UNIX) {
      write_local(dst, size);
      return;
    }
    if (storage.ss_family != AF_INET && storage.ss_family != AF_INET6) {
      *size = 0;
      return;
    }
    uint8_t family = storage.ss_family == AF_INET ? 2 : 30;
    uint8_t tmp[sizeof(sockaddr_storage)]{};
    socklen_t copy_len = std::min<socklen_t>(len, sizeof tmp);
    memcpy(tmp, &storage, copy_len);
    tmp[0] = static_cast<uint8_t>(copy_len);
    tmp[1] = family;
    if (storage.ss_family == AF_INET6 && copy_len >= sizeof(sockaddr_in6)) {
      auto* sin6 = reinterpret_cast<sockaddr_in6*>(tmp);
      if (sin6->sin6_addr.s6_addr[0] == 0xfe && (sin6->sin6_addr.s6_addr[1] & 0xc0) == 0x80) {
        if (sin6->sin6_scope_id != 0) sin6->sin6_scope_id = kInterfaceIndex;
      }
    }
    memcpy(dst, tmp, std::min(*size, static_cast<uint32_t>(copy_len)));
    *size = copy_len;
  }

  void write_local(void* dst, uint32_t* size) {
    const auto& un = reinterpret_cast<const sockaddr_un&>(storage);
    uint8_t out[kDarwinUnixSize] = {};
    uint32_t n = 2;
    size_t have = len > offsetof(sockaddr_un, sun_path) ? len - offsetof(sockaddr_un, sun_path) : 0;
    std::string_view host_path(un.sun_path, strnlen(un.sun_path, have));
    std::string_view root(path::root(), path::root_len());
    if (!host_path.empty() && host_path.starts_with(root) &&
        (host_path.size() == root.size() || host_path[root.size()] == '/')) {
      std::string_view guest = host_path.substr(root.size());
      if (guest.empty()) guest = "/";
      if (guest.size() < kDarwinUnixPath) {
        memcpy(out + 2, guest.data(), guest.size());
        n = static_cast<uint32_t>(2 + guest.size() + 1);
      }
    }
    out[0] = static_cast<uint8_t>(n);
    out[1] = 1;
    memcpy(dst, out, std::min(*size, n));
    *size = n;
  }
};

int message_flags(uint32_t flags) {
  return ((flags & 2) ? MSG_PEEK : 0) | ((flags & 0x40) ? MSG_WAITALL : 0) |
         ((flags & 0x80) ? MSG_DONTWAIT : 0);
}

constexpr int kDarwinSolSocket = 0xffff;
constexpr int kDarwinIpPktInfo = 26;
constexpr int kDarwinIpv62292PktInfo = 19;
constexpr int kDarwinIpv6PktInfo = 46;
constexpr int kDarwinIpv6RecvPktInfo = 61;
constexpr int kLinuxIpPktInfo = 8;
constexpr int kLinuxIpv6RecvPktInfo = 49;
constexpr int kLinuxIpv6PktInfo = 50;
constexpr uint32_t kDarwinCmsgHeader = 12;
constexpr uint32_t kMaxPassedFds = 253;
constexpr uint32_t darwin_cmsg_align(uint32_t n) { return (n + 3) & ~3u; }

int control_to_host(uint64_t addr, uint32_t len, std::vector<uint8_t>& out) {
  if (!vm::range_in_guest(addr, len)) return d::EFAULT_;
  const uint8_t* p = gp<uint8_t>(addr);
  std::vector<int> fds;
  fds.reserve(kMaxPassedFds);
  bool have_v4_pkt = false;
  uint8_t v4_pkt[12]{};
  bool have_v6_pkt = false;
  uint8_t v6_pkt[20]{};

  for (uint32_t at = 0; at + kDarwinCmsgHeader <= len;) {
    uint32_t clen;
    int32_t level, type;
    memcpy(&clen, p + at, 4);
    memcpy(&level, p + at + 4, 4);
    memcpy(&type, p + at + 8, 4);
    if (clen < kDarwinCmsgHeader || clen > len - at) return d::EINVAL_;
    const uint8_t* cdata = p + at + kDarwinCmsgHeader;
    const uint32_t dlen = clen - kDarwinCmsgHeader;
    if (level == kDarwinSolSocket && type == SCM_RIGHTS) {
      uint32_t count = dlen / 4;
      if (count > kMaxPassedFds - fds.size()) return d::EINVAL_;
      for (uint32_t i = 0; i < count; ++i) {
        int fd;
        memcpy(&fd, cdata + 4 * i, 4);
        fds.push_back(fd);
      }
    } else if (level == IPPROTO_IP && type == kDarwinIpPktInfo && dlen >= 12) {
      memcpy(v4_pkt, cdata, 12);
      uint32_t ifidx = 0;
      memcpy(&ifidx, v4_pkt, 4);
      if (ifidx == kInterfaceIndex) {
        uint32_t hif = host_wifi_ifindex();
        memcpy(v4_pkt, &hif, 4);
      }
      have_v4_pkt = true;
    } else if (level == IPPROTO_IPV6 &&
               (type == kDarwinIpv6PktInfo || type == kDarwinIpv62292PktInfo) && dlen >= 20) {
      memcpy(v6_pkt, cdata, 20);
      if (v6_pkt[0] == 0xfe && (v6_pkt[1] & 0xc0) == 0x80) {
        v6_pkt[2] = 0;
        v6_pkt[3] = 0;
      }
      uint32_t ifidx = 0;
      memcpy(&ifidx, v6_pkt + 16, 4);
      if (ifidx == kInterfaceIndex ||
          (ifidx == 0 && v6_pkt[0] == 0xfe && (v6_pkt[1] & 0xc0) == 0x80)) {
        uint32_t hif = host_wifi_ifindex();
        memcpy(v6_pkt + 16, &hif, 4);
      }
      have_v6_pkt = true;
    }
    // Ignore other Darwin advisory cmsgs (e.g. SO_TRAFFIC_CLASS, IPV6_TCLASS) instead of failing sendmsg.
    at += darwin_cmsg_align(clen);
  }

  size_t total_space = 0;
  if (!fds.empty()) total_space += CMSG_SPACE(fds.size() * sizeof(int));
  if (have_v4_pkt) total_space += CMSG_SPACE(sizeof v4_pkt);
  if (have_v6_pkt) total_space += CMSG_SPACE(sizeof v6_pkt);
  if (total_space == 0) return 0;

  out.assign(total_space, 0);
  uint8_t* cur = out.data();
  if (!fds.empty()) {
    size_t pay = fds.size() * sizeof(int);
    auto* c = reinterpret_cast<cmsghdr*>(cur);
    c->cmsg_len = CMSG_LEN(pay);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    memcpy(CMSG_DATA(c), fds.data(), pay);
    cur += CMSG_SPACE(pay);
  }
  if (have_v4_pkt) {
    auto* c = reinterpret_cast<cmsghdr*>(cur);
    c->cmsg_len = CMSG_LEN(sizeof v4_pkt);
    c->cmsg_level = IPPROTO_IP;
    c->cmsg_type = kLinuxIpPktInfo;
    memcpy(CMSG_DATA(c), v4_pkt, sizeof v4_pkt);
    cur += CMSG_SPACE(sizeof v4_pkt);
  }
  if (have_v6_pkt) {
    auto* c = reinterpret_cast<cmsghdr*>(cur);
    c->cmsg_len = CMSG_LEN(sizeof v6_pkt);
    c->cmsg_level = IPPROTO_IPV6;
    c->cmsg_type = kLinuxIpv6PktInfo;
    memcpy(CMSG_DATA(c), v6_pkt, sizeof v6_pkt);
    cur += CMSG_SPACE(sizeof v6_pkt);
  }
  return 0;
}

uint32_t control_to_guest(msghdr& msg, uint8_t* dst, uint32_t room, bool* truncated) {
  uint32_t at = 0;
  for (cmsghdr* c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
    if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
      size_t n = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
      const int* fds = reinterpret_cast<const int*>(CMSG_DATA(c));
      size_t fit = room >= at + kDarwinCmsgHeader ? (room - at - kDarwinCmsgHeader) / 4 : 0;
      fit = std::min(fit, n);
      for (size_t i = fit; i < n; ++i) close(fds[i]);
      if (fit < n) *truncated = true;
      if (!fit) continue;
      uint32_t clen = static_cast<uint32_t>(kDarwinCmsgHeader + fit * 4);
      int32_t level = kDarwinSolSocket, type = SCM_RIGHTS;
      memcpy(dst + at, &clen, 4);
      memcpy(dst + at + 4, &level, 4);
      memcpy(dst + at + 8, &type, 4);
      memcpy(dst + at + kDarwinCmsgHeader, fds, fit * 4);
      at = std::min(room, darwin_cmsg_align(clen) + at);
    } else if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == kLinuxIpPktInfo &&
               c->cmsg_len >= CMSG_LEN(12)) {
      uint32_t clen = kDarwinCmsgHeader + 12;
      if (room < at + clen) {
        *truncated = true;
        continue;
      }
      uint8_t pkt[12];
      memcpy(pkt, CMSG_DATA(c), 12);
      uint32_t ifidx = 0;
      memcpy(&ifidx, pkt, 4);
      if (ifidx != 0) {
        uint32_t gif = kInterfaceIndex;
        memcpy(pkt, &gif, 4);
      }
      int32_t level = IPPROTO_IP, type = kDarwinIpPktInfo;
      memcpy(dst + at, &clen, 4);
      memcpy(dst + at + 4, &level, 4);
      memcpy(dst + at + 8, &type, 4);
      memcpy(dst + at + kDarwinCmsgHeader, pkt, 12);
      at = std::min(room, darwin_cmsg_align(clen) + at);
      // Also emit IP_RECVDSTADDR (7) and IP_RECVIF (20) when space permits for callers
      // (mDNSResponder / airplayd APSNetworkClock) that requested them alongside IP_PKTINFO.
      uint32_t dst_clen = kDarwinCmsgHeader + 4;
      if (room >= at + dst_clen) {
        int32_t dst_type = 7;  // Darwin IP_RECVDSTADDR
        memcpy(dst + at, &dst_clen, 4);
        memcpy(dst + at + 4, &level, 4);
        memcpy(dst + at + 8, &dst_type, 4);
        memcpy(dst + at + kDarwinCmsgHeader, pkt + 8, 4);
        at = std::min(room, darwin_cmsg_align(dst_clen) + at);
      }
      uint32_t sdl_clen = kDarwinCmsgHeader + 20;
      if (room >= at + sdl_clen) {
        int32_t if_type = 20;  // Darwin IP_RECVIF (struct sockaddr_dl)
        uint8_t sdl[20]{};
        sdl[0] = 20;  // sdl_len
        sdl[1] = 18;  // AF_LINK
        uint16_t sdl_idx = static_cast<uint16_t>(kInterfaceIndex);
        memcpy(sdl + 2, &sdl_idx, 2);
        sdl[4] = 6;   // IFT_ETHER
        sdl[5] = 3;   // sdl_nlen ("en0")
        sdl[6] = 6;   // sdl_alen
        memcpy(sdl + 8, "en0", 3);
        memcpy(dst + at, &sdl_clen, 4);
        memcpy(dst + at + 4, &level, 4);
        memcpy(dst + at + 8, &if_type, 4);
        memcpy(dst + at + kDarwinCmsgHeader, sdl, 20);
        at = std::min(room, darwin_cmsg_align(sdl_clen) + at);
      }
    } else if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SO_TIMESTAMP &&
               c->cmsg_len >= CMSG_LEN(sizeof(timeval))) {
      timeval tv{};
      memcpy(&tv, CMSG_DATA(c), sizeof tv);
      uint64_t mono_ticks = 0;
      asm volatile("mrs %0, cntvct_el0" : "=r"(mono_ticks));
      uint32_t m_clen = kDarwinCmsgHeader + 8;
      if (room >= at + m_clen) {
        int32_t level = kDarwinSolSocket, type = 4;  // Darwin SCM_TIMESTAMP_MONOTONIC
        memcpy(dst + at, &m_clen, 4);
        memcpy(dst + at + 4, &level, 4);
        memcpy(dst + at + 8, &type, 4);
        memcpy(dst + at + kDarwinCmsgHeader, &mono_ticks, 8);
        at = std::min(room, darwin_cmsg_align(m_clen) + at);
      }
      uint32_t t_clen = kDarwinCmsgHeader + 16;
      if (room >= at + t_clen) {
        int32_t level = kDarwinSolSocket, type = 2;  // Darwin SCM_TIMESTAMP
        struct { int64_t sec; int32_t usec; int32_t pad; } dtv{
            static_cast<int64_t>(tv.tv_sec), static_cast<int32_t>(tv.tv_usec), 0};
        memcpy(dst + at, &t_clen, 4);
        memcpy(dst + at + 4, &level, 4);
        memcpy(dst + at + 8, &type, 4);
        memcpy(dst + at + kDarwinCmsgHeader, &dtv, 16);
        at = std::min(room, darwin_cmsg_align(t_clen) + at);
      }
    } else if (c->cmsg_level == IPPROTO_IPV6 && c->cmsg_type == kLinuxIpv6PktInfo &&
               c->cmsg_len >= CMSG_LEN(20)) {
      uint32_t clen = kDarwinCmsgHeader + 20;
      if (room < at + clen) {
        *truncated = true;
        continue;
      }
      uint8_t pkt6[20];
      memcpy(pkt6, CMSG_DATA(c), 20);
      uint32_t ifidx = 0;
      memcpy(&ifidx, pkt6 + 16, 4);
      if (ifidx != 0) {
        uint32_t gif = kInterfaceIndex;
        memcpy(pkt6 + 16, &gif, 4);
      }
      int32_t level = IPPROTO_IPV6, type = kDarwinIpv6PktInfo;
      memcpy(dst + at, &clen, 4);
      memcpy(dst + at + 4, &level, 4);
      memcpy(dst + at + 8, &type, 4);
      memcpy(dst + at + kDarwinCmsgHeader, pkt6, 20);
      at = std::min(room, darwin_cmsg_align(clen) + at);
    }
  }
  if (msg.msg_flags & MSG_CTRUNC) *truncated = true;
  return at;
}

// Darwin's msghdr has 32-bit vector and control lengths. The iovec array
// itself has the native arm64 layout.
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
  if (h.count && !vm::range_in_guest(reinterpret_cast<uint64_t>(h.iov), static_cast<size_t>(h.count) * sizeof(iovec)))
    return Sys::fail(d::EFAULT_);
  msghdr msg{};
  msg.msg_iov = h.iov;
  msg.msg_iovlen = h.count;
  Address peer;
  if (h.name) {
    if (receive) {
      if (!vm::range_in_guest(h.name, std::min(h.name_len, kAddressMax))) return Sys::fail(d::EFAULT_);
    } else if (int e = peer.read(h.name, h.name_len)) {
      return Sys::fail(e);
    }
    msg.msg_name = peer.ptr();
    msg.msg_namelen = peer.len;
  }
  std::vector<uint8_t> control;
  if (!receive) {
    if (h.control && h.control_len) {
      if (int e = control_to_host(h.control, h.control_len, control)) return Sys::fail(e);
      msg.msg_control = control.empty() ? nullptr : control.data();
      msg.msg_controllen = control.size();
    }
    if (h.name) maybe_bind_wifi_if(fd, peer.ptr());
    bool dgram = local_dgram(fd);
    int sflags = flags | MSG_NOSIGNAL | (dgram ? MSG_DONTWAIT : 0);
    return sent(dgram, sendmsg(fd, &msg, sflags));
  }
  uint32_t control_room = h.control ? h.control_len : 0;
  if (control_room) {
    if (!vm::range_in_guest(h.control, control_room)) return Sys::fail(d::EFAULT_);
    uint32_t fds = std::min(kMaxPassedFds, control_room / 4);
    control.assign(std::max<size_t>(256u, CMSG_SPACE(fds * sizeof(int))), 0);
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
  }
  ssize_t r = recvmsg(fd, &msg, flags);
  if (r < 0 && errno == EFAULT) {
    bool prepared = false;
    for (int32_t i = 0; i < h.count; ++i) {
      if (h.iov[i].iov_len &&
          memobj::prepare_write(reinterpret_cast<uint64_t>(h.iov[i].iov_base), h.iov[i].iov_len)) {
        prepared = true;
      }
    }
    if (prepared) r = recvmsg(fd, &msg, flags);
  }
  if (r < 0) return Sys::fail(d::err(errno));
  if (h.name) {
    peer.len = msg.msg_namelen;
    peer.write(gp<void>(h.name), &h.name_len);
  }
  bool truncated = false;
  h.control_len = control_room ? control_to_guest(msg, gp<uint8_t>(h.control), control_room, &truncated) : 0;
  h.flags = ((msg.msg_flags & MSG_OOB) ? 0x1u : 0u) |
            ((msg.msg_flags & MSG_EOR) ? 0x8u : 0u) |
            ((msg.msg_flags & MSG_TRUNC) ? 0x10u : 0u) |
            (truncated ? 0x20u : 0u);
  return Sys::ok(r);
}

struct KevPeer {
  int guest_fd = -1;
  int peer_fd = -1;
  bool ieee80211 = false;
  bool net_kev = false;
};
struct InertPeer {
  int guest_fd = -1;
  int peer_fd = -1;
};
struct PthreadMutexGuard {
  pthread_mutex_t* m;
  explicit PthreadMutexGuard(pthread_mutex_t& mu) : m(&mu) { pthread_mutex_lock(m); }
  ~PthreadMutexGuard() { pthread_mutex_unlock(m); }
  PthreadMutexGuard(const PthreadMutexGuard&) = delete;
  PthreadMutexGuard& operator=(const PthreadMutexGuard&) = delete;
};
pthread_mutex_t g_kev_mu = PTHREAD_MUTEX_INITIALIZER;
std::vector<KevPeer> g_kev_peers;
std::vector<InertPeer> g_inert_peers;
std::atomic<uint32_t> g_kev_seq{1};

bool is_wifi_daemon_process() {
  std::string_view exe(idroid::g_exe_path);
  return exe.ends_with("/wifid") || exe.ends_with("/configd") ||
         exe.ends_with("/symptomsd") || exe.ends_with("/networkd");
}

Sys open_socket(int domain, int type, int protocol) {
  if (domain == 2 || domain == 30) {
    if ((type != SOCK_STREAM && type != SOCK_DGRAM) ||
        (protocol && protocol != IPPROTO_TCP && protocol != IPPROTO_UDP))
      return Sys::fail(d::EPROTONOSUPPORT_);
    int sfd = socket(domain == 2 ? AF_INET : AF_INET6, type, protocol);
    if (sfd >= 0 && type == SOCK_STREAM) kevent::socket_waiting(sfd);
    return host(sfd);
  }
  if (domain == 1) {
    if (type != SOCK_STREAM && type != SOCK_DGRAM && type != SOCK_SEQPACKET)
      return Sys::fail(d::err(EPROTOTYPE));
    if (protocol) return Sys::fail(d::EPROTONOSUPPORT_);
    int sfd = socket(AF_UNIX, type, 0);
    if (sfd >= 0 && type != SOCK_DGRAM) kevent::socket_waiting(sfd);
    return host(sfd);
  }
  // PF_SYSTEM / SYSPROTO_EVENT: real non-blocking datagram pair so IO80211 and configd receive
  // kern_event_msg datagrams (KEV_IEEE80211_CLASS & KEV_NETWORK_CLASS) via read/recv/kevent.
  if (domain == 32 && protocol == 1) {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair))
      return Sys::fail(d::err(errno));
    int keep = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
    close(pair[1]);
    if (keep < 0) { close(pair[0]); return Sys::fail(d::EMFILE_); }
    PthreadMutexGuard lk(g_kev_mu);
    for (auto& p : g_kev_peers) {
      if (p.guest_fd == pair[0]) {
        if (p.peer_fd >= 0) close(p.peer_fd);
        p.peer_fd = keep;
        p.ieee80211 = false;
        p.net_kev = false;
        return Sys::ok(pair[0]);
      }
    }
    g_kev_peers.push_back({pair[0], keep, false, false});
    return Sys::ok(pair[0]);
  }
  if (domain == 32 && protocol == 2) {
    // Keep the other end of the inert kernel control socket outside the guest's fd range.
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair)) return Sys::fail(d::err(errno));
    int keep = fcntl(pair[1], F_DUPFD_CLOEXEC, 900);
    close(pair[1]);
    if (keep < 0) { close(pair[0]); return Sys::fail(d::EMFILE_); }
    PthreadMutexGuard lk(g_kev_mu);
    for (auto& p : g_inert_peers) {
      if (p.guest_fd == pair[0]) {
        if (p.peer_fd >= 0) close(p.peer_fd);
        p.peer_fd = keep;
        return Sys::ok(pair[0]);
      }
    }
    g_inert_peers.push_back({pair[0], keep});
    return Sys::ok(pair[0]);
  }
  ILOG(kMissing, "socket domain %d type %d protocol %d (%s)", domain, type, protocol, g_exe_path);
  return Sys::fail(d::EAFNOSUPPORT_);
}

Sys connect_socket(int fd, Address& dst) {
  maybe_bind_wifi_if(fd, dst.ptr());
  Sys result = host(connect(fd, dst.ptr(), dst.len));
  if (!result.err || result.err == d::EINPROGRESS_) kevent::socket_connecting(fd);
  else kevent::socket_ready(fd);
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
  auto advisory_ok = [&](uint32_t default_val = 0, uint32_t max_report = 4) -> Sys {
    if (!get || !a[4]) return Sys::ok();
    if (!vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
    auto* len = gp<socklen_t>(a[4]);
    if (*len == 0 || !a[3]) return Sys::ok();
    uint32_t n = std::min<uint32_t>(*len, 4096u);
    if (!vm::range_in_guest(a[3], n)) return Sys::fail(d::EFAULT_);
    memset(gp<void>(a[3]), 0, n);
    if (default_val != 0 && n >= sizeof(uint32_t)) {
      memcpy(gp<void>(a[3]), &default_val, sizeof(uint32_t));
    }
    *len = std::min<uint32_t>(n, max_report);
    return Sys::ok();
  };
  const bool out_if = get && level == IPPROTO_IP && opt == kIpOutIf;
  bool advisory_passthrough = false;
  if (level == 0xffff) {
    level = SOL_SOCKET;
    switch (opt) {
      case 2: if (!get) return Sys::fail(d::ENOPROTOOPT_); opt = SO_ACCEPTCONN; break;
      case 4: opt = SO_REUSEADDR; break;
      case 8: opt = SO_KEEPALIVE; break;
      case 0x10: opt = SO_DONTROUTE; break;
      case 0x20: opt = SO_BROADCAST; break;
      case 0x80: case 0x1080: opt = SO_LINGER; break;
      case 0x100: opt = SO_OOBINLINE; break;
      case 0x200: opt = SO_REUSEPORT; break;
      case 0x400:   // Darwin SO_TIMESTAMP
      case 0x800:   // Darwin SO_TIMESTAMP_MONOTONIC (APSNetworkClock _SocketSetPacketTimestamps)
      case 0x1014:  // Darwin SO_TIMESTAMP_CONTINUOUS
        opt = SO_TIMESTAMP;
        advisory_passthrough = true;
        break;
      case 0x1001: opt = SO_SNDBUF; break;
      case 0x1002: opt = SO_RCVBUF; break;
      case 0x1003: opt = SO_SNDLOWAT; break;
      case 0x1004: opt = SO_RCVLOWAT; break;
      case 0x1005: opt = SO_SNDTIMEO; break;
      case 0x1006: opt = SO_RCVTIMEO; break;
      case 0x1007: opt = SO_ERROR; break;
      case 0x1008: opt = SO_TYPE; break;
      case 0x1020: {  // SO_NREAD
        if (!get) return Sys::fail(d::ENOPROTOOPT_);
        int avail = 0;
        (void)ioctl(fd, FIONREAD, &avail);
        return advisory_ok(avail > 0 ? static_cast<uint32_t>(avail) : 0u, 4u);
      }
      case 0x1022: return advisory_ok(1u, 4u);  // SO_NOSIGPIPE (send uses MSG_NOSIGNAL)
      case 0x1081:                              // SO_RESTRICTIONS (lockdownd)
      case 0x1102:                              // SO_OPPORTUNISTIC (lockdownd)
        return advisory_ok(0u, 4u);
      case 0x1106:
      case 0x1111:  // SO_NECP_CLIENTUUID
      case 0x1120:  // SO_NECP_LISTENUUID
        return advisory_ok(0u, 16u);
      case 0x1119:  // SO_NECP_ATTRIBUTES
        return advisory_ok(0u, 64u);
      default:
        // Darwin-specific SOL_SOCKET advisory extensions (SO_TRAFFIC_CLASS, SO_NET_SERVICE_TYPE,
        // SO_NOWAKEFROMSLEEP=0x10000, SO_NOAPNFALLBACK, SO_DELEGATED, SO_RANDOMPORT, etc.)
        if (opt >= 0x1020) return advisory_ok(0u, 4u);
        return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IP) {
    switch (opt) {
      case 3: opt = IP_TOS; break;
      case 4: opt = IP_TTL; break;
      case 9: {  // Darwin IP_MULTICAST_IF -> Linux IP_MULTICAST_IF (32) on wlan0
        if (get) return advisory_ok(0u, 4u);
        (void)bind_fd_to_wifi_network(fd);
        uint32_t hif = host_wifi_ifindex();
        if (hif != 0) {
          ip_mreqn mr{};
          mr.imr_ifindex = static_cast<int>(hif);
          (void)setsockopt(fd, IPPROTO_IP, 32 /*IP_MULTICAST_IF*/, &mr, sizeof mr);
        }
        return Sys::ok();
      }
      case 10:  // Darwin IP_MULTICAST_TTL -> Linux IP_MULTICAST_TTL (33)
      case 11: {  // Darwin IP_MULTICAST_LOOP -> Linux IP_MULTICAST_LOOP (34)
        int lopt = (opt == 10) ? 33 : 34;
        if (!get && a[3] && (a[4] == 1 || a[4] == 4) && vm::range_in_guest(a[3], a[4])) {
          int val = (a[4] == 1) ? static_cast<int>(*gp<uint8_t>(a[3])) : *gp<int>(a[3]);
          (void)setsockopt(fd, IPPROTO_IP, lopt, &val, sizeof val);
          return Sys::ok();
        }
        return advisory_ok(1u, 4u);
      }
      case 12:  // Darwin IP_ADD_MEMBERSHIP -> Linux IP_ADD_MEMBERSHIP (35) on wlan0
      case 13: {  // Darwin IP_DROP_MEMBERSHIP -> Linux IP_DROP_MEMBERSHIP (36) on wlan0
        if (!get && a[3] && a[4] >= 8 && vm::range_in_guest(a[3], 8)) {
          if (opt == 12) (void)bind_fd_to_wifi_network(fd);
          ip_mreqn mr{};
          memcpy(&mr.imr_multiaddr, gp<uint8_t>(a[3]), 4);
          memcpy(&mr.imr_address, gp<uint8_t>(a[3]) + 4, 4);
          uint32_t hif = host_wifi_ifindex();
          if (hif != 0) mr.imr_ifindex = static_cast<int>(hif);
          (void)setsockopt(fd, IPPROTO_IP, (opt == 12) ? 35 : 36, &mr, sizeof mr);
        }
        return Sys::ok();
      }
      case 25: {  // IP_BOUND_IF: leave WAN/VPN sockets un-pinned until destination check
        if (!get) return Sys::ok();
        return advisory_ok(kInterfaceIndex, 4u);
      }
      case 7:   // Darwin IP_RECVDSTADDR -> Linux IP_PKTINFO (8)
      case 20:  // Darwin IP_RECVIF -> Linux IP_PKTINFO (8)
      case kDarwinIpPktInfo:
        opt = kLinuxIpPktInfo;
        advisory_passthrough = true;
        break;
      case kIpOutIf:
        if (!get) return Sys::ok();
        break;
      case 1: case 2:
      case 19: case 23: case 24: case 27: case 28: case 69:
        return advisory_ok(0u, 4u);
      default:
        return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_TCP) {
    switch (opt) {
      case 1: opt = TCP_NODELAY; break;
      case 2: opt = TCP_MAXSEG; break;
      case 0x10: opt = TCP_KEEPIDLE; break;    // Darwin TCP_KEEPALIVE
      case 0x101: opt = TCP_KEEPINTVL; break;
      case 0x102: opt = TCP_KEEPCNT; break;
      case 0x201:                              // Darwin TCP_NOTSENT_LOWAT
        opt = 25;                              // Linux TCP_NOTSENT_LOWAT
        advisory_passthrough = true;
        break;
      case 0x106:                              // Darwin TCP_CONNECTION_INFO (0x70 bytes)
      case 0x200: {                            // Darwin TCP_INFO (0x1a8 bytes on iOS 27)
        if (!get) return Sys::ok();
        if (!a[4] || !vm::range_in_guest(a[4], sizeof(socklen_t))) return Sys::fail(d::EFAULT_);
        auto* len = gp<socklen_t>(a[4]);
        const uint32_t struct_cap = (opt == 0x200) ? 0x1a8u : 0x70u;
        uint32_t out_n = std::min<uint32_t>(*len, struct_cap);
        if (out_n > 0) {
          if (!a[3] || !vm::range_in_guest(a[3], out_n)) return Sys::fail(d::EFAULT_);
          uint8_t info[0x1a8]{};
          sockaddr_storage peer{};
          socklen_t peer_sz = sizeof peer;
          const bool connected = (getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &peer_sz) == 0);
          info[0] = connected ? 4 : 2;  // TCPS_ESTABLISHED : TCPS_SYN_SENT
          info[1] = 7;                  // snd_wscale
          info[2] = 7;                  // rcv_wscale
          uint32_t mss = 1400;
          memcpy(info + 16, &mss, sizeof mss);
          if (opt == 0x200) memcpy(info + 20, &mss, sizeof mss);
          memcpy(gp<void>(a[3]), info, out_n);
        }
        *len = out_n;
        return Sys::ok();
      }
      case 0x04: case 0x08: case 0x20: case 0x80: case 0x81:
      case 0x103: case 0x104: case 0x105: case 0x108:
        return advisory_ok(0u, 4u);
      default:
        if (opt >= 0x202 && opt <= 0x240) return advisory_ok(0u, 4u);
        return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (level == IPPROTO_IPV6) {
    switch (opt) {
      case 4: opt = IPV6_UNICAST_HOPS; break;
      case 9: {  // Darwin IPV6_MULTICAST_IF -> Linux IPV6_MULTICAST_IF (17)
        if (get) return advisory_ok(kInterfaceIndex, 4u);
        (void)bind_fd_to_wifi_network(fd);
        uint32_t hif = host_wifi_ifindex();
        if (hif != 0) {
          int if_host = static_cast<int>(hif);
          (void)setsockopt(fd, IPPROTO_IPV6, 17 /*IPV6_MULTICAST_IF*/, &if_host, sizeof if_host);
        }
        return Sys::ok();
      }
      case 10:  // Darwin IPV6_MULTICAST_HOPS -> Linux IPV6_MULTICAST_HOPS (18)
      case 11: {  // Darwin IPV6_MULTICAST_LOOP -> Linux IPV6_MULTICAST_LOOP (19)
        int lopt = (opt == 10) ? 18 : 19;
        if (!get && a[3] && a[4] >= 4 && vm::range_in_guest(a[3], 4)) {
          int val = *gp<int>(a[3]);
          (void)setsockopt(fd, IPPROTO_IPV6, lopt, &val, sizeof val);
          return Sys::ok();
        }
        return advisory_ok(1u, 4u);
      }
      case 12:  // Darwin IPV6_JOIN_GROUP -> Linux IPV6_ADD_MEMBERSHIP (20) on wlan0
      case 13: {  // Darwin IPV6_LEAVE_GROUP -> Linux IPV6_DROP_MEMBERSHIP (21) on wlan0
        if (!get && a[3] && a[4] >= 20 && vm::range_in_guest(a[3], 20)) {
          if (opt == 12) (void)bind_fd_to_wifi_network(fd);
          ipv6_mreq mr6{};
          memcpy(&mr6.ipv6mr_multiaddr, gp<uint8_t>(a[3]), 16);
          uint32_t gif = 0;
          memcpy(&gif, gp<uint8_t>(a[3]) + 16, 4);
          uint32_t hif = (gif == 0 || gif == kInterfaceIndex) ? host_wifi_ifindex() : gif;
          mr6.ipv6mr_interface = static_cast<int>(hif);
          (void)setsockopt(fd, IPPROTO_IPV6, (opt == 12) ? 20 : 21, &mr6, sizeof mr6);
        }
        return Sys::ok();
      }
      case 27: opt = IPV6_V6ONLY; break;
      case 36: opt = IPV6_TCLASS; break;
      case kDarwinIpv62292PktInfo:
      case kDarwinIpv6RecvPktInfo:
        opt = kLinuxIpv6RecvPktInfo;
        advisory_passthrough = true;
        break;
      case kDarwinIpv6PktInfo: {
        if (!get && a[3] && a[4] >= 20 && vm::range_in_guest(a[3], 20)) {
          uint8_t pkt6[20];
          memcpy(pkt6, gp<uint8_t>(a[3]), 20);
          if (pkt6[0] == 0xfe && (pkt6[1] & 0xc0) == 0x80) {
            pkt6[2] = 0;
            pkt6[3] = 0;
          }
          uint32_t ifidx = 0;
          memcpy(&ifidx, pkt6 + 16, 4);
          if (ifidx == kInterfaceIndex) {
            uint32_t hif = host_wifi_ifindex();
            memcpy(pkt6 + 16, &hif, 4);
          }
          (void)setsockopt(fd, IPPROTO_IPV6, kLinuxIpv6PktInfo, pkt6, sizeof pkt6);
          return Sys::ok();
        }
        opt = kLinuxIpv6RecvPktInfo;
        advisory_passthrough = true;
        break;
      }
      case 125: {  // IPV6_BOUND_IF: leave WAN/VPN sockets un-pinned until destination check
        if (!get) return Sys::ok();
        return advisory_ok(kInterfaceIndex, 4u);
      }
      case 35: case 37: case 42: case 62:
        return advisory_ok(0u, 4u);
      default:
        return Sys::fail(d::ENOPROTOOPT_);
    }
  } else if (!out_if) {
    return Sys::fail(d::ENOPROTOOPT_);
  }
  if (level == SOL_SOCKET && (opt == SO_SNDTIMEO || opt == SO_RCVTIMEO)) {
    struct DarwinTimeval { int64_t sec; int32_t usec, pad; };
    if (!get) {
      if (a[4] != sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
      if (!vm::range_in_guest(a[3], sizeof(DarwinTimeval))) return Sys::fail(d::EFAULT_);
      DarwinTimeval dtv{};
      memcpy(&dtv, gp<void>(a[3]), sizeof dtv);
      if (dtv.usec < 0 || dtv.usec >= 1000000) return Sys::fail(33 /*EDOM*/);
      timeval tv{};
      tv.tv_sec = dtv.sec;
      tv.tv_usec = dtv.usec;
      return host(setsockopt(fd, level, opt, &tv, sizeof tv));
    }
    auto* len = gp<socklen_t>(a[4]);
    if (!vm::range_in_guest(a[4], sizeof *len) || !vm::range_in_guest(a[3], sizeof(DarwinTimeval)))
      return Sys::fail(d::EFAULT_);
    if (*len < sizeof(DarwinTimeval)) return Sys::fail(d::EINVAL_);
    timeval tv{};
    socklen_t tv_len = sizeof tv;
    if (getsockopt(fd, level, opt, &tv, &tv_len) < 0) return Sys::fail(d::err(errno));
    DarwinTimeval dtv{static_cast<int64_t>(tv.tv_sec), static_cast<int32_t>(tv.tv_usec), 0};
    memcpy(gp<void>(a[3]), &dtv, sizeof dtv);
    *len = sizeof dtv;
    return Sys::ok();
  }
  if (!get) {
    int rc = setsockopt(fd, level, opt, gp<void>(a[3]), a[4]);
    if (rc < 0 && advisory_passthrough) return Sys::ok();
    return host(rc);
  }
  auto* len = gp<socklen_t>(a[4]);
  if (out_if || (level == SOL_SOCKET && opt == SO_ERROR)) {
    if (!vm::range_in_guest(a[4], sizeof *len) || !vm::range_in_guest(a[3], sizeof(int)))
      return Sys::fail(d::EFAULT_);
    if (*len < sizeof(int)) return Sys::fail(d::EINVAL_);
    int value = 0;
    *len = sizeof value;
    if (out_if) {
      // Network.framework associates both connected and non-blocking connecting sockets with en0.
      sockaddr_storage peer{};
      socklen_t size = sizeof peer;
      if (!getpeername(fd, reinterpret_cast<sockaddr*>(&peer), &size) || errno == ENOTCONN)
        value = kInterfaceIndex;
      else
        return Sys::fail(d::err(errno));
    } else {
      if (getsockopt(fd, level, opt, &value, len) < 0) return Sys::fail(d::err(errno));
      if (value) value = d::err(value);
    }
    *gp<int>(a[3]) = value;
    return Sys::ok();
  }
  int rc = getsockopt(fd, level, opt, gp<void>(a[3]), len);
  if (rc < 0 && advisory_passthrough) return advisory_ok(0u, 4u);
  return host(rc);
}

// A UDP connect selects a route without sending any packets.
bool has_route(int family) {
  int fd = socket(family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return false;
  bool ok = false;
  if (family == AF_INET) {
    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(80);
    dst.sin_addr.s_addr = htonl(0xc0000201);
    ok = connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof dst) == 0;
    if (!ok) {
      dst.sin_addr.s_addr = htonl(0xdf050505);  // 223.5.5.5 fallback if TEST-NET-1 is unreachable
      ok = connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof dst) == 0;
    }
  } else if (family == AF_INET6) {
    sockaddr_in6 dst{};
    dst.sin6_family = AF_INET6;
    dst.sin6_port = htons(80);
    inet_pton(AF_INET6, "2001:db8::1", &dst.sin6_addr);
    ok = connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof dst) == 0;
  }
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
    // struct necp_interface_details (XNU bsd/net/necp.h): name is IFXNAMSIZ (24) bytes;
    // type is IFRTYPE_FUNCTIONAL_* (1=loopback, 2=wired, 3=wifi_infra, 5=cellular).
    struct Interface {
      char name[24];
      uint32_t index, generation, type, delegate, flags, mtu;
    };
    static_assert(sizeof(Interface) == 48);
    if (a[3] != 4 || size < sizeof(Interface)) return Sys::fail(d::EINVAL_);
    uint32_t req_index = 0;
    memcpy(&req_index, id, 4);
    if (req_index != kInterfaceIndex) return Sys::fail(d::ENOENT_);
    auto* hs = shm::host_state();
    uint32_t tr = hs ? hs->net_transport.load(std::memory_order_relaxed) : g_host_net_transport.load(std::memory_order_relaxed);
    uint32_t nflags = hs ? hs->net_flags.load(std::memory_order_relaxed) : g_host_net_flags.load(std::memory_order_relaxed);
    uint32_t necp_type = (tr == 2) ? 5u : (tr == 3) ? 2u : 3u;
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
      bool host_up = seen && (hs ? (hs->net_online.load(std::memory_order_relaxed) != 0)
                                 : g_host_net_online.load(std::memory_order_relaxed));
      bool up = host_up || has_route(AF_INET) || has_route(AF_INET6);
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
void ensure_wifi_subscriber();
void stop_wifi_subscriber_if_unused();
}  // namespace

void net_fd_closed(int fd) {
  if (fd < 0) return;
  bool any_kev_left = false;
  bool removed_kev = false;
  {
    PthreadMutexGuard lk(g_kev_mu);
    for (auto it = g_kev_peers.begin(); it != g_kev_peers.end();) {
      if (it->guest_fd == fd) {
        if (it->ieee80211 || it->net_kev) removed_kev = true;
        if (it->peer_fd >= 0) close(it->peer_fd);
        it = g_kev_peers.erase(it);
      } else {
        if (it->ieee80211 || it->net_kev) any_kev_left = true;
        ++it;
      }
    }
    for (auto it = g_inert_peers.begin(); it != g_inert_peers.end();) {
      if (it->guest_fd == fd) {
        if (it->peer_fd >= 0) close(it->peer_fd);
        it = g_inert_peers.erase(it);
      } else {
        ++it;
      }
    }
  }
  if (removed_kev && !any_kev_left) {
    stop_wifi_subscriber_if_unused();
  }
}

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

int64_t mono_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

struct HostWifiNet {
  std::string ssid;
  uint8_t bssid[6]{};
  int32_t rssi = -70;
  int32_t freq = 2412;
  int32_t channel = 1;
  std::string security;
};

struct HostWifiState {
  bool enabled = false;
  bool connected = false;
  bool has_ipv6_ll = false;
  bool assoc_pending = false;
  int32_t assoc_result = 1;
  uint32_t assoc_seq = 0;
  std::string ssid;
  std::string security = "WPA2";
  std::string ifname = "wlan0";
  uint8_t bssid[6]{};
  uint8_t ipv6_ll[16]{};
  int32_t rssi = -100;
  int32_t freq = 0;
  int32_t channel = 0;
  int32_t link_speed = 0;
  uint32_t ip_be = 0;
  uint32_t host_ifindex = 0;
  uint32_t net_id = 0;
};

pthread_mutex_t g_wifi_mu = PTHREAD_MUTEX_INITIALIZER;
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

pthread_mutex_t g_wifi_state_mu = PTHREAD_MUTEX_INITIALIZER;
HostWifiState g_wifi_state_cached;
bool g_wifi_state_valid = false;
bool g_wifi_sub_live = false;
std::chrono::steady_clock::time_point g_wifi_state_ts{};

void store_shm_wifi_state(const HostWifiState& st_in, bool from_subscriber, HostWifiState* effective_out = nullptr) {
  HostWifiState st = st_in;
  auto* hs = shm::host_state();
  if (!hs) {
    if (effective_out) *effective_out = st;
    return;
  }
  const int64_t now = mono_ms();
  const bool raw_host_connected = st_in.connected;
  {
    shm::Hold h(hs->wifi_lock);
    hs->wifi_host_connected = raw_host_connected;
    if (hs->wifi_guest_disassoc) {
      // Clear logical guest disassociation only on genuine state transitions: host Wi-Fi powered
      // off/disconnected, host switched to a different SSID, or a new association sequence completed.
      // Never auto-reassociate on a magic timer while wifid is scanning to join a CarPlay SoftAP.
      if (!st.enabled || !st.connected ||
          st.assoc_seq != hs->wifi_assoc_seq ||
          (!st.ssid.empty() && strncmp(st.ssid.c_str(), hs->wifi_disassoc_ssid, sizeof(hs->wifi_disassoc_ssid) - 1) != 0)) {
        hs->wifi_guest_disassoc = false;
        memset(hs->wifi_disassoc_ssid, 0, sizeof hs->wifi_disassoc_ssid);
      } else {
        st.connected = false;
      }
    }
    hs->wifi_enabled = st.enabled;
    hs->wifi_connected = st.connected;
    hs->wifi_has_ipv6_ll = st.has_ipv6_ll;
    hs->wifi_assoc_pending = st.assoc_pending;
    hs->wifi_assoc_result = st.assoc_result;
    hs->wifi_assoc_seq = st.assoc_seq;
    hs->wifi_rssi = st.rssi;
    hs->wifi_freq = st.freq;
    hs->wifi_channel = st.channel;
    hs->wifi_link_speed = st.link_speed;
    hs->wifi_ip_be = st.ip_be;
    if (st.host_ifindex != 0) hs->wifi_host_ifindex = st.host_ifindex;
    hs->wifi_net_id = st.net_id;
    memcpy(hs->wifi_ipv6_ll, st.ipv6_ll, 16);
    memcpy(hs->wifi_bssid, st.bssid, 6);
    memset(hs->wifi_ssid, 0, sizeof hs->wifi_ssid);
    if (!st.ssid.empty()) {
      memcpy(hs->wifi_ssid, st.ssid.data(), std::min(st.ssid.size(), sizeof(hs->wifi_ssid) - 1));
    }
    memset(hs->wifi_security, 0, sizeof hs->wifi_security);
    if (!st.security.empty()) {
      memcpy(hs->wifi_security, st.security.data(), std::min(st.security.size(), sizeof(hs->wifi_security) - 1));
    }
    memset(hs->wifi_ifname, 0, sizeof hs->wifi_ifname);
    if (!st.ifname.empty()) {
      memcpy(hs->wifi_ifname, st.ifname.data(), std::min(st.ifname.size(), sizeof(hs->wifi_ifname) - 1));
    }
  }
  hs->wifi_state_updated_ms.store(now, std::memory_order_relaxed);
  if (from_subscriber) {
    hs->wifi_sub_heartbeat_ms.store(now, std::memory_order_relaxed);
  }
  hs->wifi_state_valid.store(1u, std::memory_order_release);
  if (effective_out) *effective_out = st;
}

bool load_shm_wifi_state(HostWifiState* out) {
  auto* hs = shm::host_state();
  if (!hs || hs->wifi_state_valid.load(std::memory_order_acquire) == 0) return false;
  shm::Hold h(hs->wifi_lock);
  out->enabled = hs->wifi_enabled;
  out->connected = hs->wifi_connected && !hs->wifi_guest_disassoc;
  out->has_ipv6_ll = hs->wifi_has_ipv6_ll;
  out->assoc_pending = hs->wifi_assoc_pending;
  out->assoc_result = hs->wifi_assoc_result;
  out->assoc_seq = hs->wifi_assoc_seq;
  out->rssi = hs->wifi_rssi;
  out->freq = hs->wifi_freq;
  out->channel = hs->wifi_channel;
  out->link_speed = hs->wifi_link_speed;
  out->ip_be = hs->wifi_ip_be;
  out->host_ifindex = hs->wifi_host_ifindex;
  out->net_id = hs->wifi_net_id;
  memcpy(out->ipv6_ll, hs->wifi_ipv6_ll, 16);
  memcpy(out->bssid, hs->wifi_bssid, 6);
  out->ssid = hs->wifi_ssid;
  out->security = hs->wifi_security[0] ? hs->wifi_security : "WPA2";
  out->ifname = hs->wifi_ifname[0] ? hs->wifi_ifname : "wlan0";
  return true;
}

void store_shm_wifi_scan(const std::vector<HostWifiNet>& nets) {
  auto* hs = shm::host_state();
  if (!hs) return;
  {
    shm::Hold h(hs->wifi_lock);
    uint32_t cnt = static_cast<uint32_t>(std::min<size_t>(nets.size(), shm::HostState::kMaxWifiScanNets));
    hs->wifi_scan_count = cnt;
    for (uint32_t i = 0; i < cnt; ++i) {
      auto& dst = hs->wifi_scan_nets[i];
      const auto& src = nets[i];
      memset(&dst, 0, sizeof dst);
      if (!src.ssid.empty()) {
        memcpy(dst.ssid, src.ssid.data(), std::min(src.ssid.size(), sizeof(dst.ssid) - 1));
      }
      memcpy(dst.bssid, src.bssid, 6);
      dst.rssi = src.rssi;
      dst.freq = src.freq;
      dst.channel = src.channel;
      if (!src.security.empty()) {
        memcpy(dst.security, src.security.data(), std::min(src.security.size(), sizeof(dst.security) - 1));
      }
    }
  }
  hs->wifi_scan_updated_ms.store(mono_ms(), std::memory_order_relaxed);
  hs->wifi_scan_valid.store(1u, std::memory_order_release);
}

bool load_shm_wifi_scan(std::vector<HostWifiNet>* out) {
  auto* hs = shm::host_state();
  if (!hs || hs->wifi_scan_valid.load(std::memory_order_acquire) == 0) return false;
  shm::Hold h(hs->wifi_lock);
  uint32_t cnt = std::min<uint32_t>(hs->wifi_scan_count, shm::HostState::kMaxWifiScanNets);
  out->clear();
  out->reserve(cnt);
  for (uint32_t i = 0; i < cnt; ++i) {
    const auto& src = hs->wifi_scan_nets[i];
    if (src.ssid[0] == '\0') continue;
    HostWifiNet net;
    net.ssid = src.ssid;
    memcpy(net.bssid, src.bssid, 6);
    net.rssi = src.rssi;
    net.freq = src.freq;
    net.channel = src.channel;
    net.security = src.security[0] ? src.security : "WPA2";
    out->push_back(std::move(net));
  }
  return !out->empty();
}

HostWifiState parse_wifi_state_json(const std::string& resp) {
  HostWifiState st;
  st.enabled = json_bool(resp, "enabled", false);
  st.connected = st.enabled && json_bool(resp, "connected", false);
  st.ssid = json_str(resp, "ssid");
  std::string sec = json_str(resp, "security");
  st.security = sec.empty() ? "WPA2" : sec;
  std::string ifn = json_str(resp, "ifname");
  st.ifname = ifn.empty() ? "wlan0" : ifn;
  st.host_ifindex = if_nametoindex(st.ifname.c_str());
  if (st.host_ifindex == 0) st.host_ifindex = if_nametoindex("wlan0");
  st.net_id = static_cast<uint32_t>(std::max<int32_t>(0, json_int(resp, "net_id", 0)));
  parse_mac(json_str(resp, "bssid"), st.bssid);
  std::string bt_mac_str = json_str(resp, "bt_mac");
  if (!bt_mac_str.empty()) {
    uint8_t hw_m[6]{};
    parse_mac(bt_mac_str, hw_m);
    shm::set_hw_bt_mac(hw_m);
  }
  st.rssi = json_int(resp, "rssi", -100);
  st.freq = json_int(resp, "freq", 0);
  st.channel = json_int(resp, "channel", 0);
  st.link_speed = json_int(resp, "link_speed", 0);
  st.assoc_pending = json_bool(resp, "assoc_pending", false);
  st.assoc_result = json_int(resp, "assoc_result", 1);
  st.assoc_seq = static_cast<uint32_t>(json_int(resp, "assoc_seq", 0));
  std::string ip = json_str(resp, "ip");
  in_addr ia{};
  if (!ip.empty() && inet_pton(AF_INET, ip.c_str(), &ia) == 1) st.ip_be = ia.s_addr;
  std::string ipv6 = json_str(resp, "ipv6");
  in6_addr ia6{};
  if (!ipv6.empty() && inet_pton(AF_INET6, ipv6.c_str(), &ia6) == 1 &&
      ia6.s6_addr[0] == 0xfe && (ia6.s6_addr[1] & 0xc0) == 0x80) {
    memcpy(st.ipv6_ll, ia6.s6_addr, 16);
    st.ipv6_ll[2] = 0;
    st.ipv6_ll[3] = 0;
    st.has_ipv6_ll = true;
  }
  if (st.connected && st.ssid.empty()) {
    const uint8_t kZeroMac[6]{};
    const uint8_t kFakeMac[6]{0x02, 0x00, 0x00, 0x00, 0x00, 0x00};
    bool has_bssid = memcmp(st.bssid, kZeroMac, 6) != 0 && memcmp(st.bssid, kFakeMac, 6) != 0;
    {
      PthreadMutexGuard lk(g_wifi_mu);
      if (has_bssid) {
        for (const auto& net : g_wifi_scan_cache) {
          if (memcmp(net.bssid, st.bssid, 6) == 0 && !net.ssid.empty()) {
            st.ssid = net.ssid;
            st.security = net.security.empty() ? st.security : net.security;
            break;
          }
        }
      }
      if (st.ssid.empty() && !g_wifi_scan_cache.empty() && st.freq > 0) {
        for (const auto& net : g_wifi_scan_cache) {
          if (net.freq == st.freq && !net.ssid.empty()) {
            st.ssid = net.ssid;
            st.security = net.security.empty() ? st.security : net.security;
            if (!has_bssid) memcpy(st.bssid, net.bssid, 6);
            break;
          }
        }
      }
    }
    if (st.ssid.empty()) st.ssid = "Wi-Fi";
  }
  return st;
}

HostWifiState update_wifi_state_from_json(const std::string& resp, bool from_subscriber = false) {
  HostWifiState parsed = parse_wifi_state_json(resp);
  HostWifiState st = parsed;
  store_shm_wifi_state(parsed, from_subscriber, &st);
  pthread_mutex_lock(&g_wifi_state_mu);
  g_wifi_state_cached = st;
  g_wifi_state_valid = true;
  g_wifi_state_ts = std::chrono::steady_clock::now();
  pthread_mutex_unlock(&g_wifi_state_mu);
  return st;
}

HostWifiState query_host_wifi_state() {
  if (auto* hs = shm::host_state()) {
    if (hs->wifi_state_valid.load(std::memory_order_acquire) != 0) {
      const int64_t now_ms = mono_ms();
      const bool sub_alive =
          (now_ms - hs->wifi_sub_heartbeat_ms.load(std::memory_order_relaxed)) < 5000;
      const int64_t age_ms =
          now_ms - hs->wifi_state_updated_ms.load(std::memory_order_relaxed);
      if (sub_alive || age_ms < 1500) {
        HostWifiState snap;
        if (load_shm_wifi_state(&snap)) return snap;
      }
    }
  }
  const auto now = std::chrono::steady_clock::now();
  {
    pthread_mutex_lock(&g_wifi_state_mu);
    const int64_t ttl_ms = g_wifi_sub_live ? 5000 : 1500;
    if (g_wifi_state_valid &&
        std::chrono::duration_cast<std::chrono::milliseconds>(now - g_wifi_state_ts).count() < ttl_ms) {
      HostWifiState snap = g_wifi_state_cached;
      pthread_mutex_unlock(&g_wifi_state_mu);
      return snap;
    }
    pthread_mutex_unlock(&g_wifi_state_mu);
  }
  std::string resp = host_wifi_rpc("{\"op\":\"state\"}");
  if (resp.empty()) {
    HostWifiState fallback;
    if (!load_shm_wifi_state(&fallback)) {
      pthread_mutex_lock(&g_wifi_state_mu);
      if (g_wifi_state_valid) fallback = g_wifi_state_cached;
      pthread_mutex_unlock(&g_wifi_state_mu);
    }
    store_shm_wifi_state(fallback, false);
    pthread_mutex_lock(&g_wifi_state_mu);
    g_wifi_state_cached = fallback;
    g_wifi_state_valid = true;
    g_wifi_state_ts = now;
    pthread_mutex_unlock(&g_wifi_state_mu);
    return fallback;
  }
  return update_wifi_state_from_json(resp, false);
}

void refresh_host_wifi_scan(bool passive = false) {
  std::string resp = host_wifi_rpc(passive ? "{\"op\":\"scan\",\"passive\":true}" : "{\"op\":\"scan\"}");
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
  // Ensure the active host Wi-Fi network is always present in scan results even if
  // Android throttles WifiManager.startScan() or ages out the associated BSS.
  HostWifiState st = query_host_wifi_state();
  if (st.connected && !st.ssid.empty()) {
    const uint8_t kZeroMac[6]{};
    const bool st_has_bssid = memcmp(st.bssid, kZeroMac, 6) != 0;
    bool found = false;
    for (const auto& n : nets) {
      if (n.ssid == st.ssid && (!st_has_bssid || memcmp(n.bssid, st.bssid, 6) == 0)) {
        found = true;
        break;
      }
    }
    if (!found) {
      HostWifiNet cur{};
      cur.ssid = st.ssid;
      if (st_has_bssid) {
        memcpy(cur.bssid, st.bssid, 6);
      } else {
        const uint8_t kFallbackBssid[6]{0x02, 0x00, 0x00, 0x00, 0x00, 0x02};
        memcpy(cur.bssid, kFallbackBssid, 6);
      }
      cur.rssi = (st.rssi < 0 && st.rssi >= -100) ? st.rssi : -50;
      cur.freq = st.freq > 0 ? st.freq : 2412;
      cur.channel = st.channel > 0 ? st.channel : 1;
      cur.security = st.security.empty() ? "WPA2" : st.security;
      nets.insert(nets.begin(), std::move(cur));
    }
  }
  store_shm_wifi_scan(nets);
  PthreadMutexGuard lk(g_wifi_mu);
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

// Exact iOS 27.2.1 apple80211_scan_result layout (0x8e8 = 2280 bytes),
// verified from IO80211.framework scanResultToDict (+0x7a4c..+0x8d80) and CoreWiFi CWFScanResult.
struct Apple80211ScanResult27 {
  uint32_t version;           // +0x000
  Apple80211Channel channel;  // +0x004..0x00f
  uint16_t noise_valid;       // +0x010 (non-zero emits NOISE + SNR keys)
  int16_t noise;              // +0x012
  int16_t snr;                // +0x014
  int16_t rssi;               // +0x016
  uint16_t beacon_interval;   // +0x018 (BEACON_INT, TU = 100)
  uint16_t cap;               // +0x01a (0x0001=ESS, 0x0010=PRIVACY)
  uint8_t bssid[6];           // +0x01c..0x021
  uint8_t nr_rates;           // +0x022
  uint8_t pad_23;             // +0x023
  uint32_t rates[15];         // +0x024..0x05f
  uint8_t ssid_len;           // +0x060
  uint8_t ssid[35];           // +0x061..0x083 (32-byte SSID + 3-byte pad)
  uint32_t age;               // +0x084
  uint8_t flags;              // +0x088 (bit 0 = probe response)
  uint8_t pad_89;             // +0x089
  uint16_t ie_len;            // +0x08a
  uint8_t ie_data[2048];      // +0x08c..0x88b (inline 802.11 IEs)
  uint8_t if_name[68];        // +0x88c..0x8cf
  uint64_t timestamp;         // +0x8d0 (CLOCK_MONOTONIC_RAW ns for -[CWFScanResult age])
  uint8_t band_extra;         // +0x8d8
  uint8_t pad_8d9[3];         // +0x8d9..0x8db
  uint32_t extra_flags;       // +0x8dc
  uint32_t phy_mode;          // +0x8e0 (APPLE80211_MODE_* bitmask for supportedPHYModes)
  uint8_t tail_flags[4];      // +0x8e4..0x8e7
};
static_assert(sizeof(Apple80211ScanResult27) == 2280);

uint32_t channel_flags(int32_t ch) {
  // 0x2=20MHz, 0x8=2GHz, 0x10=5GHz
  return ch > 14 ? (0x2u | 0x10u) : (0x2u | 0x8u);
}

void ensure_nonzero_bssid(const std::string& ssid, const uint8_t in[6], uint8_t out[6]) {
  bool any = false;
  for (int i = 0; i < 6; ++i) {
    out[i] = in[i];
    if (in[i] != 0) any = true;
  }
  if (!any) {
    uint32_t h = 2166136261u;
    for (unsigned char c : ssid) h = (h ^ c) * 16777619u;
    out[0] = 0x02;
    out[1] = 0x11;
    out[2] = static_cast<uint8_t>((h >> 24) & 0xff);
    out[3] = static_cast<uint8_t>((h >> 16) & 0xff);
    out[4] = static_cast<uint8_t>((h >> 8) & 0xff);
    out[5] = static_cast<uint8_t>((h & 0xfe) | 1u);
  }
}

void fill_scan_result_27(Apple80211ScanResult27& sr, const std::string& ssid, const uint8_t bssid[6],
                         int32_t rssi, int32_t ch_in, const std::string& security,
                         const uint8_t* caller_buf) {
  memset(&sr, 0, sizeof sr);
  if (caller_buf) {
    memcpy(sr.if_name, caller_buf + 0x88c, 64);
  }
  int32_t ch = ch_in > 0 ? ch_in : 1;
  sr.version = 1;
  sr.channel = {1, static_cast<uint32_t>(ch), channel_flags(ch)};
  sr.rssi = static_cast<int16_t>(std::clamp<int32_t>(rssi, -100, -10));
  sr.noise_valid = 1;
  sr.noise = -95;
  sr.snr = static_cast<int16_t>(std::max<int32_t>(5, static_cast<int32_t>(sr.rssi) - (-95)));
  sr.beacon_interval = 100;
  const bool is_open = security.empty() || strcasecmp(security.c_str(), "open") == 0 ||
                       strcasecmp(security.c_str(), "none") == 0;
  sr.cap = is_open ? 0x0401u : 0x0411u;  // ESS | SHORT_SLOTTIME | (PRIVACY)
  ensure_nonzero_bssid(ssid, bssid, sr.bssid);
  sr.nr_rates = 4;
  sr.rates[0] = 12;
  sr.rates[1] = 24;
  sr.rates[2] = 48;
  sr.rates[3] = 108;
  uint8_t slen = static_cast<uint8_t>(std::min<size_t>(ssid.size(), 32));
  sr.ssid_len = slen;
  if (slen > 0) memcpy(sr.ssid, ssid.data(), slen);
  sr.age = 0;
  sr.flags = 0x01;  // Probe Response
  // -[CWFScanResult age] computes (clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW) - timestamp) / 1e6;
  // clock_gettime_nsec_np(4) reads commpage::absolute_time() scaled by g_timebase_numer/denom.
  sr.timestamp = static_cast<uint64_t>(
      (static_cast<__uint128_t>(commpage::absolute_time()) * commpage::kTimebaseNumer) /
      commpage::kTimebaseDenom);
  // APPLE80211_MODE_* bitmask: 5GHz = 11a|11n|11ac (0x92), 2.4GHz = 11b|11g|11n (0x1c)
  sr.phy_mode = (ch > 14) ? (0x02u | 0x10u | 0x80u) : (0x04u | 0x08u | 0x10u);

  // Synthesize canonical 802.11 Information Elements (SSID + Rates + DS + HT + RSN)
  size_t p = 0;
  sr.ie_data[p++] = 0x00;  // Element ID: SSID
  sr.ie_data[p++] = slen;
  if (slen > 0) {
    memcpy(sr.ie_data + p, ssid.data(), slen);
    p += slen;
  }
  static constexpr uint8_t kRatesIe[] = {0x01, 0x08, 0x82, 0x84, 0x8b, 0x96, 0x0c, 0x12, 0x18, 0x24};
  memcpy(sr.ie_data + p, kRatesIe, sizeof kRatesIe);
  p += sizeof kRatesIe;
  if (ch <= 14) {
    sr.ie_data[p++] = 0x03;  // DS Parameter Set
    sr.ie_data[p++] = 0x01;
    sr.ie_data[p++] = static_cast<uint8_t>(ch);
  }
  // 802.11n HT Capabilities IE (Tag 45, len 26) + HT Operation IE (Tag 61, len 22)
  static constexpr uint8_t kHtCapsIe[28] = {
      0x2d, 0x1a, 0x2c, 0x01, 0x1b, 0xff, 0xff, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
      0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
  };
  memcpy(sr.ie_data + p, kHtCapsIe, sizeof kHtCapsIe);
  p += sizeof kHtCapsIe;
  uint8_t ht_op_ie[24] = {0x3d, 0x16, static_cast<uint8_t>(ch & 0xff), 0x00, 0x00, 0x00, 0x00, 0x00};
  memcpy(sr.ie_data + p, ht_op_ie, sizeof ht_op_ie);
  p += sizeof ht_op_ie;
  if (!is_open) {
    if (strcasecmp(security.c_str(), "wpa3_transition") == 0) {
      // WPA2/WPA3-Personal Transition Mode RSN IE (Tag 48, len 24):
      // Version 1, Group CCMP-128, Pairwise CCMP-128, 2 AKMs (PSK 02 + SAE 08), MFPC (0x0080)
      const uint8_t rsn_ie_tr[26] = {
        0x30, 0x18,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
        0x02, 0x00, 0x00, 0x0f, 0xac, 0x02, 0x00, 0x0f, 0xac, 0x08,
        0x80, 0x00
      };
      memcpy(sr.ie_data + p, rsn_ie_tr, sizeof rsn_ie_tr);
      p += sizeof rsn_ie_tr;
    } else {
      // Pure WPA3-SAE (AKM 08 + MFPC|MFPR 0x00c0) or WPA2-PSK (AKM 02 + caps 0x0000)
      const bool is_wpa3 = (strcasecmp(security.c_str(), "wpa3") == 0 ||
                            strcasecmp(security.c_str(), "sae") == 0);
      const uint8_t akm = is_wpa3 ? 0x08 : 0x02;
      const uint8_t rsn_cap_lo = is_wpa3 ? 0xc0 : 0x00;
      const uint8_t rsn_ie[22] = {
        0x30, 0x14,
        0x01, 0x00,
        0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
        0x01, 0x00, 0x00, 0x0f, 0xac, akm,
        rsn_cap_lo, 0x00
      };
      memcpy(sr.ie_data + p, rsn_ie, sizeof rsn_ie);
      p += sizeof rsn_ie;
    }
  }
  sr.ie_len = static_cast<uint16_t>(p);
}

void post_wifi_kev_payload(uint32_t event_code, const void* payload, size_t payload_len) {
  struct KernEventMsg80211 {
    uint32_t total_size;
    uint32_t vendor_code;
    uint32_t kev_class;
    uint32_t kev_subclass;
    uint32_t id;
    uint32_t event_code;
    char if_name[16];
  } hdr{};
  static_assert(sizeof(KernEventMsg80211) == 40);
  if (payload_len > 1024) payload_len = 1024;
  uint8_t pkt[40 + 1024]{};
  hdr.total_size = static_cast<uint32_t>(sizeof(hdr) + payload_len);
  hdr.vendor_code = 1;   // KEV_VENDOR_APPLE
  hdr.kev_class = 6;     // KEV_IEEE80211_CLASS (XNU <sys/kern_event.h>)
  hdr.kev_subclass = 1;  // KEV_APPLE80211_EVENT_SUBCLASS
  hdr.id = g_kev_seq.fetch_add(1, std::memory_order_relaxed);
  hdr.event_code = event_code;
  memcpy(hdr.if_name, "en0", 4);
  memcpy(pkt, &hdr, sizeof hdr);
  if (payload && payload_len > 0) {
    memcpy(pkt + sizeof(hdr), payload, payload_len);
  }

  PthreadMutexGuard lk(g_kev_mu);
  for (size_t i = 0; i < g_kev_peers.size();) {
    auto& kp = g_kev_peers[i];
    if (!kp.ieee80211) {
      ++i;
      continue;
    }
    ssize_t s = send(kp.peer_fd, pkt, hdr.total_size, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (s < 0 && (errno == EPIPE || errno == ECONNREFUSED || errno == EBADF || errno == ENOTCONN)) {
      close(kp.peer_fd);
      g_kev_peers.erase(g_kev_peers.begin() + static_cast<ptrdiff_t>(i));
      continue;
    }
    ++i;
  }
}

void post_wifi_kev(uint32_t event_code) {
  post_wifi_kev_payload(event_code, nullptr, 0);
}

void post_wifi_assoc_done_kev() {
  // IO80211 _dispatchAsyncAssocEvent (+0x32b9c) reads a 0x21c (540-byte) payload on
  // APPLE80211_M_ASSOC_DONE (event_code = 9). When uint32_t at +0x218 == 0, it queries
  // SIOCGA80211(APPLE80211_IOC_ASSOCIATE_RESULT = 21) and maps r->val via map_assoc_status().
  uint8_t assoc_done_payload[0x21c]{};
  post_wifi_kev_payload(9, assoc_done_payload, sizeof assoc_done_payload);
}

// Sends KEV_NETWORK_CLASS (1) events (KEV_DL_SUBCLASS=2, KEV_INET_SUBCLASS=1, KEV_INET6_SUBCLASS=6)
// matching configd's PF_SYSTEM dispatcher (0x100007a28..0x100008a58: net_event_data with
// if_family=2, if_unit=0, if_name="en" -> snprintf("%s%d") -> "en0") so SCDynamicStore
// State:/Network/Interface/en0/{Link,IPv4,IPv6} updates immediately for airplayd CarPlay!
void post_net_kev_raw(uint32_t kev_subclass, uint32_t event_code, const void* extra, size_t extra_len) {
  struct NetKernEventHdr {
    uint32_t total_size;
    uint32_t vendor_code;
    uint32_t kev_class;
    uint32_t kev_subclass;
    uint32_t id;
    uint32_t event_code;
    uint32_t if_family;
    uint32_t if_unit;
    char if_name[16];
  } hdr{};
  static_assert(sizeof(NetKernEventHdr) == 48);
  if (extra_len > 256) extra_len = 256;
  uint8_t pkt[48 + 256]{};
  hdr.total_size = static_cast<uint32_t>(sizeof(hdr) + extra_len);
  hdr.vendor_code = 1;   // KEV_VENDOR_APPLE
  hdr.kev_class = 1;     // KEV_NETWORK_CLASS
  hdr.kev_subclass = kev_subclass;
  hdr.id = g_kev_seq.fetch_add(1, std::memory_order_relaxed);
  hdr.event_code = event_code;
  hdr.if_family = 2;     // IFNET_FAMILY_ETHERNET
  hdr.if_unit = 0;       // unit 0 -> "en0"
  memcpy(hdr.if_name, "en", 3);
  memcpy(pkt, &hdr, sizeof hdr);
  if (extra && extra_len > 0) {
    memcpy(pkt + sizeof(hdr), extra, extra_len);
  }

  PthreadMutexGuard lk(g_kev_mu);
  for (size_t i = 0; i < g_kev_peers.size();) {
    auto& kp = g_kev_peers[i];
    if (!kp.net_kev) {
      ++i;
      continue;
    }
    ssize_t s = send(kp.peer_fd, pkt, hdr.total_size, MSG_DONTWAIT | MSG_NOSIGNAL);
    if (s < 0 && (errno == EPIPE || errno == ECONNREFUSED || errno == EBADF || errno == ENOTCONN)) {
      close(kp.peer_fd);
      g_kev_peers.erase(g_kev_peers.begin() + static_cast<ptrdiff_t>(i));
      continue;
    }
    ++i;
  }
}

void post_net_kev_link(bool up) {
  // KEV_DL_SUBCLASS (2): KEV_DL_LINK_ON (13) / KEV_DL_LINK_OFF (12), total_size = 48 (0x30)
  post_net_kev_raw(2, up ? 13u : 12u, nullptr, 0);
}

void post_net_kev_ipv4(uint32_t ip_be) {
  // KEV_INET_SUBCLASS (1): KEV_INET_CHANGED_ADDR (2), total_size = 76 (0x4c)
  uint32_t eff_ip = ip_be ? ip_be : htonl(0xc0a80164u);
  uint32_t mask = htonl(0xffffff00u);
  uint32_t net = eff_ip & mask;
  uint32_t brd = net | htonl(0x000000ffu);
  uint32_t body[7] = {eff_ip, net, mask, net, mask, brd, 0u};
  static_assert(sizeof(body) == 28);
  post_net_kev_raw(1, 2u, body, sizeof body);
}

void post_net_kev_ipv6(const uint8_t ipv6_ll[16], bool present) {
  // KEV_INET6_SUBCLASS (6): KEV_INET6_NEW_LL_ADDR (4) / KEV_INET6_ADDR_DELETED (3),
  // total_size = 192 (0xc0 = 48B hdr+net_event_data + 144B kev_in6_data).
  uint8_t body[144]{};
  // ia_addr (28B Darwin sockaddr_in6 at +0x00, packet offset +0x30)
  body[0] = 28;
  body[1] = 30;  // Darwin AF_INET6
  if (present && ipv6_ll) {
    memcpy(body + 8, ipv6_ll, 16);
    uint16_t scope_be = htons(static_cast<uint16_t>(kInterfaceIndex));
    memcpy(body + 8 + 2, &scope_be, 2);
    uint32_t scope_id = kInterfaceIndex;
    memcpy(body + 24, &scope_id, 4);
  }
  // ia_prefixmask (28B Darwin sockaddr_in6 at +0x54, packet offset +0x84)
  body[0x54 + 0] = 28;
  body[0x54 + 1] = 30;
  memset(body + 0x54 + 8, 0xff, 8);
  // ia_plen = 64 at +0x70 (packet offset +0xa0), ia6_flags = 0 at +0x74 (packet offset +0xa4)
  uint32_t plen = 64;
  memcpy(body + 0x70, &plen, 4);
  // ia_lifetime (24B at +0x78..0x8f, packet offset +0xa8..0xbf): vltime & pltime = infinity
  uint32_t inf = 0xffffffffu;
  memcpy(body + 0x88, &inf, 4);
  memcpy(body + 0x8c, &inf, 4);
  post_net_kev_raw(6, present ? 4u : 3u, body, sizeof body);
}

void post_net_kev_snapshot(const HostWifiState& st) {
  post_net_kev_link(st.enabled && st.connected);
  post_net_kev_ipv4(st.ip_be);
  if (st.enabled && st.connected && st.has_ipv6_ll) {
    post_net_kev_ipv6(st.ipv6_ll, true);
  }
}

std::atomic<bool> g_wifi_scan_inflight{false};
std::atomic<bool> g_wifi_scan_reschedule{false};
std::atomic<int64_t> g_last_assoc_ioctl_ms{0};
uint8_t g_en0_network_id[32]{};

pthread_mutex_t g_wifi_sub_mu = PTHREAD_MUTEX_INITIALIZER;
pid_t g_wifi_sub_pid = 0;
int g_wifi_sub_fd = -1;
bool g_wifi_sub_wanted = false;
bool g_wifi_sub_thread_active = false;

bool has_80211_kev_listeners() {
  PthreadMutexGuard lk(g_kev_mu);
  for (const auto& kp : g_kev_peers) {
    if ((kp.ieee80211 || kp.net_kev) && kp.peer_fd >= 0) return true;
  }
  return false;
}

void* wifi_subscribe_worker(void*) {
  const pid_t my_pid = getpid();
  std::string rx_buf;
  rx_buf.reserve(4096);

  for (;;) {
    pthread_mutex_lock(&g_wifi_sub_mu);
    if (!g_wifi_sub_wanted || g_wifi_sub_pid != my_pid) {
      g_wifi_sub_thread_active = false;
      g_wifi_sub_fd = -1;
      pthread_mutex_unlock(&g_wifi_sub_mu);
      pthread_mutex_lock(&g_wifi_state_mu);
      g_wifi_sub_live = false;
      pthread_mutex_unlock(&g_wifi_state_mu);
      return nullptr;
    }
    pthread_mutex_unlock(&g_wifi_sub_mu);

    int fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
      usleep(1000000);
      continue;
    }
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(kHostWifiPort);
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(fd, reinterpret_cast<sockaddr*>(&sa), sizeof sa) != 0) {
      close(fd);
      usleep(1000000);
      continue;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    timeval rtv{2, 0};  // 2s heartbeat wakeup so shm::wifi_sub_heartbeat_ms stays fresh
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rtv, sizeof rtv);

    pthread_mutex_lock(&g_wifi_sub_mu);
    if (!g_wifi_sub_wanted || g_wifi_sub_pid != my_pid) {
      pthread_mutex_unlock(&g_wifi_sub_mu);
      close(fd);
      continue;
    }
    g_wifi_sub_fd = fd;
    pthread_mutex_unlock(&g_wifi_sub_mu);

    const char kSubReq[] = "{\"op\":\"subscribe\"}\n";
    if (send(fd, kSubReq, sizeof(kSubReq) - 1, MSG_NOSIGNAL) != static_cast<ssize_t>(sizeof(kSubReq) - 1)) {
      pthread_mutex_lock(&g_wifi_sub_mu);
      if (g_wifi_sub_fd == fd) g_wifi_sub_fd = -1;
      pthread_mutex_unlock(&g_wifi_sub_mu);
      close(fd);
      usleep(1000000);
      continue;
    }

    rx_buf.clear();
    uint32_t last_assoc_seq = 0;
    bool have_assoc_seq = false;
    char chunk[2048];
    for (;;) {
      ssize_t n = recv(fd, chunk, sizeof chunk, 0);
      if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
          if (auto* hs = shm::host_state()) {
            hs->wifi_sub_heartbeat_ms.store(mono_ms(), std::memory_order_relaxed);
          }
          continue;
        }
        break;
      }
      if (n == 0) break;
      rx_buf.append(chunk, static_cast<size_t>(n));
      size_t nl;
      while ((nl = rx_buf.find('\n')) != std::string::npos) {
        std::string line = rx_buf.substr(0, nl);
        rx_buf.erase(0, nl + 1);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("EVENT_WIFI ", 0) == 0) {
          std::string payload = line.substr(11);
          bool initial = json_bool(payload, "initial", false);
          bool scan_upd = json_bool(payload, "scan_updated", false);

          pthread_mutex_lock(&g_wifi_state_mu);
          bool had_prev = g_wifi_state_valid;
          HostWifiState prev = g_wifi_state_cached;
          g_wifi_sub_live = true;
          pthread_mutex_unlock(&g_wifi_state_mu);

          HostWifiState cur = update_wifi_state_from_json(payload, true);
          if (!have_assoc_seq && initial &&
              (mono_ms() - g_last_assoc_ioctl_ms.load(std::memory_order_acquire)) > 2000) {
            last_assoc_seq = cur.assoc_seq;
            have_assoc_seq = true;
          }

          const bool assoc_completed = (!have_assoc_seq && !initial && cur.assoc_seq != 0) ||
                                       (have_assoc_seq && cur.assoc_seq != last_assoc_seq);
          if (initial) {
            post_net_kev_snapshot(cur);
          }
          if (assoc_completed) {
            last_assoc_seq = cur.assoc_seq;
            have_assoc_seq = true;
            // Ensure _performAssociation (+0x2a640) has returned from SIOCSA80211(20) and stored
            // ref->asyncAssocThread / asyncAssocRecord / asyncAssocInProgress before M_ASSOC_DONE.
            int64_t since_ioctl = mono_ms() - g_last_assoc_ioctl_ms.load(std::memory_order_acquire);
            if (since_ioctl >= 0 && since_ioctl < 55) {
              usleep(static_cast<useconds_t>((55 - since_ioctl) * 1000));
            }
            post_wifi_assoc_done_kev();  // APPLE80211_M_ASSOC_DONE (9)
            uint32_t ip_h = ntohl(cur.ip_be);
            logf("wifi-assoc-done: connected=%d ssid='%s' res=%d ip=%u.%u.%u.%u v6=%d",
                 cur.connected ? 1 : 0, cur.ssid.c_str(), cur.assoc_result,
                 (ip_h >> 24) & 0xff, (ip_h >> 16) & 0xff, (ip_h >> 8) & 0xff, ip_h & 0xff,
                 cur.has_ipv6_ll ? 1 : 0);
            if (cur.assoc_result == 1 && cur.connected) {
              post_wifi_kev(1);  // APPLE80211_M_LINK_CHANGED
              post_wifi_kev(2);  // APPLE80211_M_SSID_CHANGED
              post_wifi_kev(3);  // APPLE80211_M_BSSID_CHANGED
              post_net_kev_snapshot(cur);
            }
          } else if (!initial && had_prev) {
            if (cur.enabled != prev.enabled) {
              post_wifi_kev(7);  // APPLE80211_M_POWER_CHANGED
              post_wifi_kev(1);  // APPLE80211_M_LINK_CHANGED
              post_net_kev_link(cur.enabled && cur.connected);
            } else if (cur.connected != prev.connected ||
                       cur.ssid != prev.ssid ||
                       memcmp(cur.bssid, prev.bssid, 6) != 0) {
              post_wifi_kev(1);  // APPLE80211_M_LINK_CHANGED
              post_wifi_kev(2);  // APPLE80211_M_SSID_CHANGED
              post_wifi_kev(3);  // APPLE80211_M_BSSID_CHANGED
              post_net_kev_link(cur.enabled && cur.connected);
            }
            if (cur.ip_be != prev.ip_be || cur.connected != prev.connected) {
              post_net_kev_ipv4(cur.ip_be);
            }
            if (cur.has_ipv6_ll != prev.has_ipv6_ll ||
                cur.connected != prev.connected ||
                (cur.has_ipv6_ll && memcmp(cur.ipv6_ll, prev.ipv6_ll, 16) != 0)) {
              post_net_kev_ipv6(cur.ipv6_ll, cur.enabled && cur.connected && cur.has_ipv6_ll);
            }
          }
          if ((scan_upd || initial) && cur.enabled && !g_wifi_scan_inflight.load(std::memory_order_acquire)) {
            refresh_host_wifi_scan(true);
            if (initial) {
              // Warm wifid's BSS cache immediately at boot so hands-free carkitd CarPlay
              // AUTO-JOIN resolves the head unit's channel without waiting for Settings -> Wi-Fi.
              post_wifi_kev(11);  // APPLE80211_M_SCAN_CACHE_UPDATED
            }
            post_wifi_kev(10);  // APPLE80211_M_SCAN_DONE
          }
        }
      }
      if (rx_buf.size() > 65536) rx_buf.clear();
    }

    pthread_mutex_lock(&g_wifi_state_mu);
    g_wifi_sub_live = false;
    pthread_mutex_unlock(&g_wifi_state_mu);

    pthread_mutex_lock(&g_wifi_sub_mu);
    if (g_wifi_sub_fd == fd) g_wifi_sub_fd = -1;
    bool still_wanted = g_wifi_sub_wanted && (g_wifi_sub_pid == my_pid);
    pthread_mutex_unlock(&g_wifi_sub_mu);
    close(fd);

    if (!still_wanted) continue;
    usleep(1000000);
  }
}

void ensure_wifi_subscriber() {
  if (!is_wifi_daemon_process()) return;
  const pid_t my_pid = getpid();
  pthread_mutex_lock(&g_wifi_sub_mu);
  if (g_wifi_sub_pid != my_pid) {
    // New child process after fork(): background thread from parent does not exist here.
    g_wifi_sub_pid = my_pid;
    g_wifi_sub_fd = -1;
    g_wifi_sub_thread_active = false;
    pthread_mutex_lock(&g_wifi_state_mu);
    g_wifi_sub_live = false;
    g_wifi_state_valid = false;
    pthread_mutex_unlock(&g_wifi_state_mu);
  }
  g_wifi_sub_wanted = true;
  if (g_wifi_sub_thread_active) {
    pthread_mutex_unlock(&g_wifi_sub_mu);
    return;
  }
  g_wifi_sub_thread_active = true;
  pthread_mutex_unlock(&g_wifi_sub_mu);

  pthread_t th{};
  pthread_attr_t attr{};
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (idroid::create_host_thread(&th, &attr, wifi_subscribe_worker, nullptr) != 0) {
    pthread_mutex_lock(&g_wifi_sub_mu);
    g_wifi_sub_thread_active = false;
    pthread_mutex_unlock(&g_wifi_sub_mu);
  }
  pthread_attr_destroy(&attr);
}

void stop_wifi_subscriber_if_unused() {
  if (has_80211_kev_listeners()) return;
  const pid_t my_pid = getpid();
  pthread_mutex_lock(&g_wifi_sub_mu);
  if (g_wifi_sub_pid == my_pid) {
    g_wifi_sub_wanted = false;
    if (g_wifi_sub_fd >= 0) {
      const char kUnsub[] = "{\"op\":\"unsubscribe\"}\n";
      (void)send(g_wifi_sub_fd, kUnsub, sizeof(kUnsub) - 1, MSG_DONTWAIT | MSG_NOSIGNAL);
      shutdown(g_wifi_sub_fd, SHUT_RDWR);
    }
  }
  pthread_mutex_unlock(&g_wifi_sub_mu);
}

void* async_wifi_scan_worker(void*) {
  for (;;) {
    g_wifi_scan_reschedule.store(false, std::memory_order_release);
    refresh_host_wifi_scan();
    // Apple80211ScanAsync (+0x15620..+0x156ac) invokes SIOCSA80211(SCAN_REQ) BEFORE locking
    // [ref+0xa0] and setting [ref+0xe8]=1 (asyncScanInProgress). Deferring M_SCAN_DONE briefly
    // guarantees _eventRead (+0x1504c) sees asyncScanInProgress==1 and reads IOC_SCAN_RESULT.
    usleep(35000);
    post_wifi_kev(10);  // APPLE80211_M_SCAN_DONE
    if (g_wifi_scan_reschedule.exchange(false, std::memory_order_acq_rel)) {
      continue;
    }
    g_wifi_scan_inflight.store(false, std::memory_order_release);
    if (!g_wifi_scan_reschedule.exchange(false, std::memory_order_acq_rel)) {
      break;
    }
    bool expected = false;
    if (!g_wifi_scan_inflight.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
      break;
    }
  }
  return nullptr;
}

void schedule_async_wifi_scan() {
  {
    PthreadMutexGuard lk(g_wifi_mu);
    g_wifi_scan_cursor = 0;
  }
  bool expected = false;
  if (!g_wifi_scan_inflight.compare_exchange_strong(expected, true, std::memory_order_acq_rel)) {
    g_wifi_scan_reschedule.store(true, std::memory_order_release);
    return;
  }
  pthread_t th{};
  pthread_attr_t attr{};
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (idroid::create_host_thread(&th, &attr, async_wifi_scan_worker, nullptr) != 0) {
    g_wifi_scan_inflight.store(false, std::memory_order_release);
    refresh_host_wifi_scan();
    post_wifi_kev(10);
  }
  pthread_attr_destroy(&attr);
}

std::string json_escape(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (char c : in) {
    if (c == '\\' || c == '"') out.push_back('\\');
    if (static_cast<unsigned char>(c) >= 0x20) out.push_back(c);
  }
  return out;
}

void* async_wifi_rpc_worker(void* arg) {
  std::unique_ptr<std::string> req(static_cast<std::string*>(arg));
  std::string resp = host_wifi_rpc(*req);
  if (!resp.empty() && resp.find("\"enabled\":") != std::string::npos) {
    update_wifi_state_from_json(resp, false);
  }
  return nullptr;
}

void dispatch_async_wifi_rpc(std::string req_json) {
  auto* heap_req = new std::string(std::move(req_json));
  pthread_t th{};
  pthread_attr_t attr{};
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (idroid::create_host_thread(&th, &attr, async_wifi_rpc_worker, heap_req) != 0) {
    async_wifi_rpc_worker(heap_req);
  }
  pthread_attr_destroy(&attr);
}
}  // namespace

void net_reset_after_fork() {
  g_kev_mu = PTHREAD_MUTEX_INITIALIZER;
  g_wifi_mu = PTHREAD_MUTEX_INITIALIZER;
  g_wifi_state_mu = PTHREAD_MUTEX_INITIALIZER;
  g_wifi_sub_mu = PTHREAD_MUTEX_INITIALIZER;
  for (const auto& kp : g_kev_peers) {
    if (kp.peer_fd >= 0) close(kp.peer_fd);
  }
  g_kev_peers.clear();
  for (const auto& ip : g_inert_peers) {
    if (ip.peer_fd >= 0) close(ip.peer_fd);
  }
  g_inert_peers.clear();
  g_wifi_scan_cache.clear();
  g_wifi_scan_cursor = 0;
  g_wifi_scan_inflight.store(false, std::memory_order_relaxed);
  g_wifi_scan_reschedule.store(false, std::memory_order_relaxed);
  g_wifi_state_valid = false;
  g_wifi_sub_live = false;
  g_wifi_sub_pid = 0;
  if (g_wifi_sub_fd >= 0) {
    close(g_wifi_sub_fd);
    g_wifi_sub_fd = -1;
  }
  g_wifi_sub_wanted = false;
  g_wifi_sub_thread_active = false;
}

bool wifi_ioctl(int fd, uint32_t req, uint64_t arg, Sys* out) {
  if (!arg) return false;
  if (req == 0x800c6502u) {  // SIOCSKEVFILT
    if (vm::range_in_guest(arg, 12)) {
      uint32_t filt[3]{};
      memcpy(filt, gp<void>(arg), 12);
      // XNU kev_request: KEV_ANY_VENDOR/CLASS/SUBCLASS == 0, KEV_VENDOR_APPLE == 1,
      // KEV_NETWORK_CLASS == 1 (DL=2, INET=1, INET6=6), KEV_IEEE80211_CLASS == 6.
      const bool vendor_ok = (filt[0] == 0u || filt[0] == 1u || filt[0] == 0xffffffffu);
      const bool class_80211 =
          (filt[1] == 0u || filt[1] == 6u || filt[1] == 0xffffffffu) &&
          (filt[2] == 0u || filt[2] == 1u || filt[2] == 8u || filt[2] == 0xffu || filt[2] == 0xffffffffu);
      const bool legacy_80211 = (filt[1] == 1u && filt[2] == 8u);
      const bool want_80211 = vendor_ok && (class_80211 || legacy_80211);
      const bool want_net =
          vendor_ok && !legacy_80211 &&
          (filt[1] == 0u || filt[1] == 1u || filt[1] == 0xffffffffu) &&
          (filt[2] == 0u || filt[2] == 1u || filt[2] == 2u || filt[2] == 6u ||
           filt[2] == 0xffu || filt[2] == 0xffffffffu);
      bool any_kev = false;
      {
        PthreadMutexGuard lk(g_kev_mu);
        for (auto& kp : g_kev_peers) {
          if (kp.guest_fd == fd) {
            kp.ieee80211 = want_80211;
            kp.net_kev = want_net;
          }
          if (kp.ieee80211 || kp.net_kev) any_kev = true;
        }
      }
      if (any_kev) {
        ensure_wifi_subscriber();
        if (want_net) {
          HostWifiState snap;
          if (load_shm_wifi_state(&snap)) {
            post_net_kev_snapshot(snap);
          }
        }
      } else {
        stop_wifi_subscriber_if_unused();
      }
    }
    *out = Sys::ok();
    return true;
  }
  switch (req) {
    case 0xc0206911u:  // SIOCGIFFLAGS
    case 0x80206910u:  // SIOCSIFFLAGS
    case 0xc0206921u:  // SIOCGIFADDR
    case 0xc0206923u:  // SIOCGIFBRDADDR
    case 0xc0206925u:  // SIOCGIFNETMASK
    case 0x80206926u:  // SIOCAUTOADDR (_IOW)
    case 0xc0206926u:  // SIOCAUTOADDR (_IOWR)
    case 0xc0206928u:  // SIOCGIFMETRIC
    case 0xc0206933u:  // SIOCGIFMTU
    case 0xc0206950u:  // SIOCGIFGENERIC
    case 0xc020695bu:  // SIOCGIFCAP
    case 0x80206980u:  // SIOCPROTOATTACH (_IOW)
    case 0xc0206980u:  // SIOCPROTOATTACH (_IOWR)
    case 0x80206981u:  // SIOCPROTODETACH (_IOW)
    case 0xc0206981u:  // SIOCPROTODETACH (_IOWR)
    case 0x80206982u:  // SIOCLL_START (_IOW)
    case 0xc0206982u:  // SIOCLL_START (_IOWR)
    case 0x80206983u:  // SIOCLL_STOP (_IOW)
    case 0xc0206983u:  // SIOCLL_STOP (_IOWR)
    case 0x80206984u:  // SIOCAUTOCONF_START (_IOW)
    case 0xc0206984u:  // SIOCAUTOCONF_START (_IOWR)
    case 0x80206985u:  // SIOCAUTOCONF_STOP (_IOW)
    case 0xc0206985u:  // SIOCAUTOCONF_STOP (_IOWR)
    case 0xc020698au:  // SIOCGIFINTERFACESTATE
    case 0xc020699fu:  // SIOCGIFTYPE
    case 0xc02069a0u:  // SIOCGIFWAKEFLAGS
    case 0xc02069a5u:  // SIOCGIFEFLAGS
    case 0xc02069adu:  // SIOCGIFFUNCTIONALTYPE
    {
      if (!vm::range_in_guest(arg, 32)) { *out = Sys::fail(d::EFAULT_); return true; }
      auto* ifr = gp<char>(arg);
      if (strncmp(ifr, "lo0", 4) == 0) {
        if (req == 0xc0206911u) {
          int16_t fl = static_cast<int16_t>(0x8049);  // UP|LOOPBACK|RUNNING|MULTICAST
          memcpy(ifr + 16, &fl, sizeof fl);
        } else if (req == 0xc0206933u) {
          int32_t mtu = 16384;
          memcpy(ifr + 16, &mtu, sizeof mtu);
        } else if (req == 0xc0206928u || req == 0xc0206950u || req == 0xc020695bu ||
                   req == 0xc02069a0u || req == 0xc02069a5u) {
          memset(ifr + 16, 0, 16);
        } else if (req == 0xc020698au) {
          memset(ifr + 16, 0, 16);
          uint8_t ifs[4] = {0x6u, 0u, 100u, 0u};  // LQM_VALID|AVAIL_VALID, LQM_GOOD=100, AVAILABLE=0
          memcpy(ifr + 16, ifs, sizeof ifs);
        } else if (req == 0xc020699fu) {
          uint32_t ift[4] = {24u, 1u, 0u, 0u};  // IFT_LOOP, IFNET_FAMILY_LOOPBACK, IFNET_SUBFAMILY_ANY
          memcpy(ifr + 16, ift, sizeof ift);
        } else if (req == 0xc02069adu) {
          uint32_t ft = 1;  // IFRTYPE_FUNCTIONAL_LOOPBACK
          memcpy(ifr + 16, &ft, sizeof ft);
        } else if (req == 0xc0206921u || req == 0xc0206925u) {
          uint32_t ip = htonl(req == 0xc0206925u ? 0xff000000u : 0x7f000001u);
          uint8_t sin[16]{};
          sin[0] = 16;
          sin[1] = 2;
          memcpy(sin + 4, &ip, 4);
          memcpy(ifr + 16, sin, 16);
        } else if (req == 0xc0206923u) {
          *out = Sys::fail(d::EOPNOTSUPP_);
          return true;
        }
        *out = Sys::ok();
        return true;
      }
      if (strncmp(ifr, "en0", 4) != 0) {
        *out = Sys::fail(d::EOPNOTSUPP_);
        return true;
      }
      if (req == 0xc0206911u) {
        int16_t fl = static_cast<int16_t>(0x8863);  // UP|BROADCAST|RUNNING|SIMPLEX|MULTICAST
        memcpy(ifr + 16, &fl, sizeof fl);
      } else if (req == 0xc0206933u) {
        int32_t mtu = 1500;
        memcpy(ifr + 16, &mtu, sizeof mtu);
      } else if (req == 0xc0206928u || req == 0xc0206950u || req == 0xc020695bu ||
                 req == 0xc02069a0u || req == 0xc02069a5u) {
        memset(ifr + 16, 0, 16);
      } else if (req == 0xc020698au) {
        memset(ifr + 16, 0, 16);
        uint8_t ifs[4] = {0x6u, 0u, 100u, 0u};  // LQM_VALID|AVAIL_VALID, LQM_GOOD=100, AVAILABLE=0
        memcpy(ifr + 16, ifs, sizeof ifs);
      } else if (req == 0xc020699fu) {
        uint32_t ift[4] = {6u, 2u, 3u, 0u};  // IFT_ETHER, IFNET_FAMILY_ETHERNET, IFNET_SUBFAMILY_WIFI
        memcpy(ifr + 16, ift, sizeof ift);
      } else if (req == 0xc02069adu) {
        uint32_t ft = 3;  // IFRTYPE_FUNCTIONAL_WIFI_INFRA (XNU bsd/net/if.h)
        memcpy(ifr + 16, &ft, sizeof ft);
      } else if (req == 0xc0206921u || req == 0xc0206923u || req == 0xc0206925u) {
        HostWifiState st = query_host_wifi_state();
        uint32_t ip = st.ip_be ? st.ip_be : htonl(0xc0a80164u);
        if (req == 0xc0206925u) ip = htonl(0xffffff00u);
        else if (req == 0xc0206923u) ip = (ip & htonl(0xffffff00u)) | htonl(0x000000ffu);
        uint8_t sin[16]{};
        sin[0] = 16;
        sin[1] = 2;  // AF_INET
        memcpy(sin + 4, &ip, 4);
        memcpy(ifr + 16, sin, 16);
      }
      *out = Sys::ok();
      return true;
    }
    case 0x803169d1u:  // SIOCSIFNETWORKID (49 bytes)
    case 0xc03169d2u: {  // SIOCGIFNETWORKID (49 bytes)
      if (!vm::range_in_guest(arg, 49)) { *out = Sys::fail(d::EFAULT_); return true; }
      auto* ifr = gp<uint8_t>(arg);
      if (strncmp(reinterpret_cast<const char*>(ifr), "en0", 4) != 0) {
        *out = Sys::fail(d::EOPNOTSUPP_);
        return true;
      }
      PthreadMutexGuard lk(g_wifi_mu);
      if (req == 0x803169d1u) {
        memcpy(g_en0_network_id, ifr + 16, 32);
      } else {
        memset(ifr + 16, 0, 33);
        memcpy(ifr + 16, g_en0_network_id, 32);
      }
      *out = Sys::ok();
      return true;
    }
    case 0xc02c6948u:
    case 0xc048694cu:
    case 0xc048696cu:
    case 0xc1206949u: {  // SIOCGIFINFO_IN6 / SIOCGIFAFLAG_IN6
      size_t sz = (req >> 16) & 0x1fffu;
      if (sz < 32 || !vm::range_in_guest(arg, sz)) { *out = Sys::fail(d::EFAULT_); return true; }
      auto* ifr = gp<char>(arg);
      if (strncmp(ifr, "en0", 4) != 0 && strncmp(ifr, "lo0", 4) != 0) {
        *out = Sys::fail(d::EOPNOTSUPP_);
        return true;
      }
      memset(ifr + 16, 0, sz - 16);
      *out = Sys::ok();
      return true;
    }
    case 0xc0286938u:
    case 0xc02c6938u: {  // SIOCGIFMEDIA (LP64 pack(4): 44 bytes)
      size_t sz = (req == 0xc02c6938u) ? 44 : 40;
      if (!vm::range_in_guest(arg, sz)) { *out = Sys::fail(d::EFAULT_); return true; }
      auto* ifm = gp<char>(arg);
      if (strncmp(ifm, "en0", 4) != 0) {
        *out = Sys::fail(d::EOPNOTSUPP_);
        return true;
      }
      HostWifiState st = query_host_wifi_state();
      const bool eff_on = st.enabled;
      int32_t current = 0x80;  // IFM_IEEE80211
      int32_t mask = 0;
      int32_t status = eff_on ? (st.connected ? 0x3 : 0x1) : 0x0;  // IFM_AVALID | (IFM_ACTIVE)
      int32_t active = 0x80;
      int32_t avail_count = 1;
      int32_t caller_count = 0;
      memcpy(&caller_count, ifm + 32, 4);
      uint64_t ulist_ptr = 0;
      if (sz == 44) memcpy(&ulist_ptr, ifm + 36, 8);
      memcpy(ifm + 16, &current, 4);
      memcpy(ifm + 20, &mask, 4);
      memcpy(ifm + 24, &status, 4);
      memcpy(ifm + 28, &active, 4);
      memcpy(ifm + 32, &avail_count, 4);
      if (ulist_ptr && caller_count >= 1 && vm::range_in_guest(ulist_ptr, 4)) {
        memcpy(gp<void>(ulist_ptr), &current, 4);
      }
      *out = Sys::ok();
      return true;
    }
    case 0xc02869c9u:  // SIOCGA80211
    case 0x802869c8u:  // SIOCSA80211
    {
      if (!vm::range_in_guest(arg, sizeof(Apple80211Req))) { *out = Sys::fail(d::EFAULT_); return true; }
      auto* r = gp<Apple80211Req>(arg);
      if (strncmp(r->if_name, "en0", 4) != 0) {
        *out = Sys::fail(d::EOPNOTSUPP_);
        return true;
      }
      if (has_80211_kev_listeners()) {
        ensure_wifi_subscriber();
      }
      const bool is_set = (req == 0x802869c8u);
      auto write_data = [&](const void* src, size_t n) -> bool {
        if (!r->data || r->len == 0) return false;
        size_t copy_n = std::min<size_t>(n, r->len);
        if (!vm::range_in_guest(r->data, copy_n)) return false;
        if (r->len > copy_n && vm::range_in_guest(r->data, r->len)) {
          memset(gp<void>(r->data), 0, r->len);
        }
        memcpy(gp<void>(r->data), src, copy_n);
        r->len = static_cast<uint32_t>(copy_n);
        return true;
      };
      if (is_set) {
        if (carplay_trace_enabled() &&
            (r->type == 10 || r->type == 86 || r->type == 93 || r->type == 19 || r->type == 22 || r->type == 20)) {
          carplay_tracef("WIFI_80211", "SIOCSA80211", idroid::g_exe_path, "ioctl_type=%u val=%u len=%u",
                         r->type, r->val, r->len);
        }
        switch (r->type) {
          case 10:  // APPLE80211_IOC_SCAN_REQ
          case 86:  // APPLE80211_IOC_SCAN_REQ_MULTIPLE
          case 93:  // APPLE80211_IOC_P2P_SCAN
            if (!query_host_wifi_state().enabled) {
              PthreadMutexGuard lk(g_wifi_mu);
              g_wifi_scan_cache.clear();
              g_wifi_scan_cursor = 0;
              *out = Sys::fail(d::ENXIO_);
              return true;
            }
            schedule_async_wifi_scan();
            *out = Sys::ok();
            return true;
          case 19: {  // APPLE80211_IOC_POWER
            bool want_on = (r->val != 0);
            if (r->data && r->len >= 12 && vm::range_in_guest(r->data, 12)) {
              uint32_t ps0 = 1;
              memcpy(&ps0, gp<uint8_t>(r->data) + 8, 4);
              want_on = (ps0 != 0);
            }
            if (auto* hs = shm::host_state()) {
              shm::Hold h(hs->wifi_lock);
              hs->wifi_guest_disassoc = false;
              memset(hs->wifi_disassoc_ssid, 0, sizeof hs->wifi_disassoc_ssid);
            }
            HostWifiState st = query_host_wifi_state();
            st.enabled = want_on;
            if (!want_on) st.connected = false;
            store_shm_wifi_state(st, false);
            pthread_mutex_lock(&g_wifi_state_mu);
            g_wifi_state_cached = st;
            g_wifi_state_valid = true;
            g_wifi_state_ts = std::chrono::steady_clock::now();
            pthread_mutex_unlock(&g_wifi_state_mu);

            dispatch_async_wifi_rpc(want_on ? "{\"op\":\"set_power\",\"on\":true}"
                                            : "{\"op\":\"set_power\",\"on\":false}");
            post_wifi_kev(7);  // APPLE80211_M_POWER_CHANGED
            post_wifi_kev(1);  // APPLE80211_M_LINK_CHANGED
            post_net_kev_link(want_on && st.connected);
            if (want_on) schedule_async_wifi_scan();
            *out = Sys::ok();
            return true;
          }
          case 5:   // POWERSAVE
          case 6:   // PROTMODE
          case 51:  // COUNTRY_CODE
            *out = Sys::ok();
            return true;
          case 22: {  // APPLE80211_IOC_DISASSOCIATE
            // Keep en0 genuinely disassociated until wifid completes its scan and calls
            // APPLE80211_IOC_ASSOCIATE (or power/SSID changes), preventing JoinNotAllowedReason=11 (AlreadyAssoc).
            if (auto* hs = shm::host_state()) {
              shm::Hold h(hs->wifi_lock);
              hs->wifi_guest_disassoc = true;
              memcpy(hs->wifi_disassoc_ssid, hs->wifi_ssid, sizeof hs->wifi_disassoc_ssid);
              hs->wifi_connected = false;
            }
            pthread_mutex_lock(&g_wifi_state_mu);
            if (g_wifi_state_valid) g_wifi_state_cached.connected = false;
            pthread_mutex_unlock(&g_wifi_state_mu);
            dispatch_async_wifi_rpc("{\"op\":\"disconnect\"}");
            post_wifi_kev(1);  // APPLE80211_M_LINK_CHANGED
            post_wifi_kev(3);  // APPLE80211_M_BSSID_CHANGED
            post_net_kev_link(false);
            *out = Sys::ok();
            return true;
          }
          case 20: {  // APPLE80211_IOC_ASSOCIATE (0x290 = 656 bytes on iOS 27.2.1)
            if (r->data && r->len >= 96 && vm::range_in_guest(r->data, r->len)) {
              const auto* p = gp<uint8_t>(r->data);
              std::string ssid, psk;
              uint32_t ver = 0, auth_upper = 0, slen = 0;
              memcpy(&ver, p + 0x00, 4);
              memcpy(&auth_upper, p + 0x0c, 4);
              memcpy(&slen, p + 0x10, 4);
              // Exact iOS 27.2.1 apple80211_assoc_data layout (IO80211 _performAssociation +0x286c4..+0x2a2a0):
              // +0x0c: ad_auth_upper, +0x10: ad_ssid_len, +0x14: ad_ssid[32], +0x34: ad_bssid[6],
              // +0x3c: ad_key.version (=1), +0x40: ad_key.len, +0x44: ad_key.cipher_type (=0xa), +0x4c: ad_key.key[128].
              if (ver == 1 && slen > 0 && slen <= 32 && 0x14 + slen <= r->len) {
                ssid.assign(reinterpret_cast<const char*>(p + 0x14), slen);
                while (!ssid.empty() && ssid.back() == '\0') ssid.pop_back();
                if (carplay_trace_enabled()) {
                  carplay_fsm_advance(kCpWifiAssoc, idroid::g_exe_path, "IO80211:ASSOCIATE");
                  carplay_tracef("WIFI_80211", "APPLE80211_IOC_ASSOCIATE", idroid::g_exe_path,
                                 "ssid=%s auth_upper=0x%x slen=%u", ssid.c_str(), auth_upper, slen);
                }
                if (r->len >= 0xcc) {
                  uint32_t kver = 0, klen = 0;
                  memcpy(&kver, p + 0x3c, 4);
                  memcpy(&klen, p + 0x40, 4);
                  if (kver == 1 && klen > 0 && klen <= 128 && 0x4c + klen <= r->len) {
                    psk.assign(reinterpret_cast<const char*>(p + 0x4c), klen);
                    while (!psk.empty() && psk.back() == '\0') psk.pop_back();
                  }
                }
              } else {
                // Legacy iOS struct fallback
                uint32_t kver = 0, klen = 0;
                memcpy(&kver, p + 12, 4);
                memcpy(&klen, p + 16, 4);
                if (kver == 1 && klen > 0 && klen <= 64 && 20 + klen <= r->len) {
                  psk.assign(reinterpret_cast<const char*>(p + 20), klen);
                }
                uint32_t old_slen = 0;
                memcpy(&old_slen, p + 56, 4);
                if (old_slen > 0 && old_slen <= 32 && 60 + old_slen <= r->len && p[60] >= 0x20) {
                  ssid.assign(reinterpret_cast<const char*>(p + 60), old_slen);
                }
              }
              if (!ssid.empty()) {
                g_last_assoc_ioctl_ms.store(mono_ms(), std::memory_order_release);
                if (auto* hs = shm::host_state()) {
                  shm::Hold h(hs->wifi_lock);
                  hs->wifi_guest_disassoc = false;
                  memset(hs->wifi_disassoc_ssid, 0, sizeof hs->wifi_disassoc_ssid);
                  hs->wifi_assoc_pending = true;
                  hs->wifi_assoc_result = 0;  // 0 = association in progress
                }
                ensure_wifi_subscriber();
                logf("wifi-assoc-req: ssid='%s' auth=0x%x psk_len=%zu",
                     ssid.c_str(), auth_upper, psk.size());
                std::string json = "{\"op\":\"connect\",\"ssid\":\"" + json_escape(ssid) +
                                   "\",\"psk\":\"" + json_escape(psk) +
                                   "\",\"auth_upper\":" + std::to_string(auth_upper) + "}";
                dispatch_async_wifi_rpc(std::move(json));
              }
            }
            *out = Sys::ok();
            return true;
          }
          default:
            *out = Sys::ok();
            return true;
        }
      }
      // GET (SIOCGA80211)
      auto write_scalar_data = [&](uint32_t v) {
        if (!r->data || r->len == 0) return;
        if (r->len >= 8) {
          uint32_t d2[2] = {1u, v};
          write_data(d2, sizeof d2);
        } else if (r->len >= 4) {
          write_data(&v, sizeof v);
        }
      };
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
          HostWifiState st = query_host_wifi_state();
          uint32_t upper = 0x10u;  // WPA2_PSK
          if (strcasecmp(st.security.c_str(), "open") == 0 || strcasecmp(st.security.c_str(), "none") == 0) {
            upper = 0u;
          } else if (strcasecmp(st.security.c_str(), "wpa3") == 0 || strcasecmp(st.security.c_str(), "sae") == 0) {
            upper = 0x1000u;  // WPA3_SAE
          } else if (strcasecmp(st.security.c_str(), "wpa") == 0) {
            upper = 0x8u;     // WPA_PSK
          }
          uint32_t d4[4] = {1u, 1u, upper, 0u};
          write_data(d4, sizeof d4);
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
        case 5: r->val = 0; write_scalar_data(0u); *out = Sys::ok(); return true;   // POWERSAVE
        case 6: r->val = 0; write_scalar_data(0u); *out = Sys::ok(); return true;   // PROTMODE
        case 7: {  // TXPOWER (CWFApple80211 reads int32_t at r->data + 8)
          r->val = 20;
          uint32_t d3[3] = {1u, 0u, 20u};
          if (r->data && r->len >= 4) write_data(d3, sizeof d3);
          *out = Sys::ok();
          return true;
        }
        case 8: {  // RATE
          HostWifiState st = query_host_wifi_state();
          uint32_t rate = st.link_speed > 0 ? static_cast<uint32_t>(st.link_speed) : 54u;
          r->val = static_cast<int32_t>(rate);
          write_scalar_data(rate);
          *out = Sys::ok();
          return true;
        }
        case 9: {  // BSSID
          HostWifiState st = query_host_wifi_state();
          uint8_t mac[6]{};
          if (st.connected) ensure_nonzero_bssid(st.ssid, st.bssid, mac);
          write_data(mac, 6);
          *out = Sys::ok();
          return true;
        }
        case 11: {  // APPLE80211_IOC_SCAN_RESULT (2280 bytes on iOS 27.2.1; EIO=5 signals end of list)
          if (!query_host_wifi_state().enabled) {
            *out = Sys::fail(d::EIO_);
            return true;
          }
          HostWifiNet net;
          {
            PthreadMutexGuard lk(g_wifi_mu);
            if (g_wifi_scan_cache.empty() && g_wifi_scan_cursor == 0) {
              load_shm_wifi_scan(&g_wifi_scan_cache);
            }
            if (g_wifi_scan_cache.empty() && g_wifi_scan_cursor == 0) {
              // Drop lock to fetch once if shm scan cache is also cold
            } else if (g_wifi_scan_cursor >= g_wifi_scan_cache.size()) {
              g_wifi_scan_cursor = 0;
              *out = Sys::fail(d::EIO_);
              return true;
            } else {
              net = g_wifi_scan_cache[g_wifi_scan_cursor++];
            }
          }
          if (net.ssid.empty()) {
            refresh_host_wifi_scan(true);
            PthreadMutexGuard lk(g_wifi_mu);
            if (g_wifi_scan_cursor >= g_wifi_scan_cache.size()) {
              *out = Sys::fail(d::EIO_);
              return true;
            }
            net = g_wifi_scan_cache[g_wifi_scan_cursor++];
          }
          const uint8_t* caller_buf = (r->data && r->len >= sizeof(Apple80211ScanResult27) &&
                                       vm::range_in_guest(r->data, sizeof(Apple80211ScanResult27)))
                                          ? gp<uint8_t>(r->data) : nullptr;
          Apple80211ScanResult27 sr{};
          fill_scan_result_27(sr, net.ssid, net.bssid, net.rssi, net.channel, net.security, caller_buf);
          if (!write_data(&sr, sizeof sr)) { *out = Sys::fail(d::EFAULT_); return true; }
          *out = Sys::ok();
          return true;
        }
        case 12: {  // CARD_CAPABILITIES (23-byte raw capability bitmap on iOS 27 — no 4-byte version header!)
          uint8_t cd[24];
          memset(cd, 0xff, sizeof cd);
          write_data(cd, 23);
          *out = Sys::ok();
          return true;
        }
        case 13: {  // STATE
          HostWifiState st = query_host_wifi_state();
          uint32_t state = (st.enabled && st.connected) ? 4u : 0u;  // APPLE80211_S_RUN : APPLE80211_S_INIT
          r->val = static_cast<int32_t>(state);
          write_scalar_data(state);
          *out = Sys::ok();
          return true;
        }
        case 14: r->val = 0x30; write_scalar_data(0x30u); *out = Sys::ok(); return true;  // PHY_MODE (11n|11ac)
        case 15: r->val = 1; write_scalar_data(1u); *out = Sys::ok(); return true;        // OP_MODE (STA)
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
        case 18: r->val = 2346; write_scalar_data(2346u); *out = Sys::ok(); return true;  // FRAG_THRESHOLD
        case 19: {  // POWER
          HostWifiState st = query_host_wifi_state();
          const bool eff_on = st.enabled;
          struct { uint32_t version; uint32_t num_radios; uint32_t power_state[4]; } pd{};
          pd.version = 1;
          pd.num_radios = 1;
          pd.power_state[0] = eff_on ? 1u : 0u;
          r->val = eff_on ? 1 : 0;
          write_data(&pd, sizeof pd);
          *out = Sys::ok();
          return true;
        }
        case 21: {  // APPLE80211_IOC_ASSOCIATE_RESULT (0=pending, 1=APPLE80211_RESULT_SUCCESS, 2=failed)
          HostWifiState st = query_host_wifi_state();
          int32_t res = st.assoc_pending ? 0 : (st.assoc_result >= 0 ? st.assoc_result : 1);
          r->val = res;
          uint32_t v = static_cast<uint32_t>(res);
          if (r->data && r->len >= 4) write_data(&v, sizeof v);
          *out = Sys::ok();
          return true;
        }
        case 24: {  // POWER_DEBUG_INFO
          r->val = 0;
          if (r->data && r->len > 0 && r->len <= 65536 && vm::range_in_guest(r->data, r->len)) {
            memset(gp<void>(r->data), 0, r->len);
          }
          *out = Sys::ok();
          return true;
        }
        case 26: r->val = 7; write_scalar_data(7u); *out = Sys::ok(); return true;     // SHORT_RETRY_LIMIT
        case 31: r->val = 4; write_scalar_data(4u); *out = Sys::ok(); return true;     // LONG_RETRY_LIMIT
        case 27: {  // SUPPORTED_CHANNELS (full 2.4 GHz 1..13 + 5 GHz UNII-1/2A/2C/3 36..165)
          static constexpr int32_t kChs[] = {
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
            36, 40, 44, 48, 52, 56, 60, 64,
            100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
            149, 153, 157, 161, 165
          };
          constexpr size_t kNumChs = sizeof(kChs) / sizeof(kChs[0]);
          struct { uint32_t version; uint32_t count; Apple80211Channel ch[128]; } sc{};
          sc.version = 1;
          sc.count = static_cast<uint32_t>(kNumChs);
          for (size_t i = 0; i < kNumChs; ++i) {
            sc.ch[i] = {1, static_cast<uint32_t>(kChs[i]), channel_flags(kChs[i])};
          }
          write_data(&sc, 8 + kNumChs * sizeof(Apple80211Channel));
          *out = Sys::ok();
          return true;
        }
        case 23: write_data("en0", 4); *out = Sys::ok(); return true;        // STATUS_DEV_NAME
        case 28: r->val = 1; write_scalar_data(1u); *out = Sys::ok(); return true;     // LOCALE
        case 43: {  // APPLE80211_IOC_MAC_ADDRESS
          uint8_t m[6];
          shm::get_hw_bt_mac(m);
          write_data(m, 6);
          *out = Sys::ok();
          return true;
        }
        case 44: write_data("1.0", 4); *out = Sys::ok(); return true;        // DRIVER_VERSION
        case 45: {  // HARDWARE_VERSION
          r->val = 1;
          if (r->data && r->len > 0) write_data("Broadcom", 9);
          *out = Sys::ok();
          return true;
        }
        case 50: {  // ASSOCIATION_STATUS (Apple80211CopyValue reads r->val)
          HostWifiState st = query_host_wifi_state();
          r->val = st.connected ? 0 : 1;
          uint32_t d2[2] = {1, st.connected ? 0u : 1u};
          if (r->data && r->len >= sizeof d2) write_data(d2, sizeof d2);
          *out = Sys::ok();
          return true;
        }
        case 51: {  // COUNTRY_CODE: version(4), cc[3]
          struct { uint32_t version; uint8_t cc[4]; } ccd{1, {'C', 'N', 0, 0}};
          write_data(&ccd, sizeof ccd);
          *out = Sys::ok();
          return true;
        }
        case 57: {  // APPLE80211_IOC_MCS
          r->val = 7;
          write_scalar_data(7u);
          *out = Sys::ok();
          return true;
        }
        case 85: {  // APPLE80211_IOC_WPA_IE
          HostWifiState st = query_host_wifi_state();
          if (!st.connected || strcasecmp(st.security.c_str(), "wpa") != 0) {
            r->len = 0;
            *out = Sys::fail(d::ENOENT_);
            return true;
          }
          struct { uint32_t version; uint32_t len; uint8_t ie[257]; } wpa_ie_data{1u, 24u, {}};
          static constexpr uint8_t kWpa1Ie[24] = {
            0xdd, 0x16, 0x00, 0x50, 0xf2, 0x01, 0x01, 0x00,
            0x00, 0x50, 0xf2, 0x04, 0x01, 0x00, 0x00, 0x50, 0xf2, 0x04,
            0x01, 0x00, 0x00, 0x50, 0xf2, 0x02
          };
          memcpy(wpa_ie_data.ie, kWpa1Ie, sizeof kWpa1Ie);
          write_data(&wpa_ie_data, sizeof wpa_ie_data);
          *out = Sys::ok();
          return true;
        }
        case 86: {  // APPLE80211_IOC_RSN_IE
          HostWifiState st = query_host_wifi_state();
          const bool is_open = !st.connected ||
                               strcasecmp(st.security.c_str(), "open") == 0 ||
                               strcasecmp(st.security.c_str(), "none") == 0;
          if (is_open) {
            r->len = 0;
            *out = Sys::fail(d::ENOENT_);
            return true;
          }
          struct { uint32_t version; uint32_t len; uint8_t ie[257]; } rsn_ie_data{1u, 0u, {}};
          if (strcasecmp(st.security.c_str(), "wpa3_transition") == 0) {
            static constexpr uint8_t kRsnTr[26] = {
              0x30, 0x18, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
              0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
              0x02, 0x00, 0x00, 0x0f, 0xac, 0x02, 0x00, 0x0f, 0xac, 0x08,
              0x80, 0x00
            };
            rsn_ie_data.len = sizeof kRsnTr;
            memcpy(rsn_ie_data.ie, kRsnTr, sizeof kRsnTr);
          } else {
            const bool is_wpa3 = (strcasecmp(st.security.c_str(), "wpa3") == 0 ||
                                  strcasecmp(st.security.c_str(), "sae") == 0);
            const uint8_t akm = is_wpa3 ? 0x08 : 0x02;
            const uint8_t rsn_cap_lo = is_wpa3 ? 0xc0 : 0x00;
            const uint8_t kRsn[22] = {
              0x30, 0x14, 0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
              0x01, 0x00, 0x00, 0x0f, 0xac, 0x04,
              0x01, 0x00, 0x00, 0x0f, 0xac, akm, rsn_cap_lo, 0x00
            };
            rsn_ie_data.len = sizeof kRsn;
            memcpy(rsn_ie_data.ie, kRsn, sizeof kRsn);
          }
          write_data(&rsn_ie_data, sizeof rsn_ie_data);
          *out = Sys::ok();
          return true;
        }
        case 87: {  // APPLE80211_IOC_VIRTUAL_IF_ROLE (0 = physical infra interface)
          r->val = 0;
          uint32_t d2[2] = {1u, 0u};
          if (r->data && r->len >= 4) write_data(d2, sizeof d2);
          *out = Sys::ok();
          return true;
        }
        case 215: {  // APPLE80211_IOC_VIRTUAL_IF_LIST (0x1910 = 6416 bytes; uint32_t count at +0)
          r->val = 0;
          if (r->data && r->len > 0 && r->len <= 65536 && vm::range_in_guest(r->data, r->len)) {
            memset(gp<void>(r->data), 0, r->len);
          }
          *out = Sys::ok();
          return true;
        }
        case 103: {  // APPLE80211_IOC_CURRENT_NETWORK (2280-byte scan_result struct)
          HostWifiState st = query_host_wifi_state();
          if (!st.connected || st.ssid.empty()) {
            *out = Sys::fail(d::EIO_);
            return true;
          }
          const uint8_t* caller_buf = (r->data && r->len >= sizeof(Apple80211ScanResult27) &&
                                       vm::range_in_guest(r->data, sizeof(Apple80211ScanResult27)))
                                          ? gp<uint8_t>(r->data) : nullptr;
          Apple80211ScanResult27 sr{};
          fill_scan_result_27(sr, st.ssid, st.bssid, st.rssi, st.channel,
                              st.security.empty() ? "WPA2" : st.security, caller_buf);
          if (!write_data(&sr, sizeof sr)) { *out = Sys::fail(d::EFAULT_); return true; }
          *out = Sys::ok();
          return true;
        }
        case 106: {  // APPLE80211_IOC_RSSI_BOUNDS (16 bytes)
          struct { uint32_t version; int32_t min_rssi; int32_t max_rssi; int32_t threshold; } rb{1, -100, -10, -75};
          write_data(&rb, sizeof rb);
          *out = Sys::ok();
          return true;
        }
        case 29:
        case 33:
        case 34:
        case 35:
        case 36:
        case 41:
        case 42:
        case 52:
        case 55:
        case 58:
        case 59:
        case 60:
        case 63:
        case 64:
        case 67:
        case 68:
        case 70:
        case 71:
        case 72:
        case 82:
        case 91:
        case 96:
        case 97:
        case 102:
        case 104:
        case 114:
        case 166:
        case 256:
        case 258:
        case 259:
        case 261:
        case 265:
        case 352:
        case 353:
        case 384:
        case 393:  // APPLE80211_IOC_COLOCATED_NETWORK_SCOPE_ID
        case 396:  // APPLE80211_IOC_BEACON_SCAN_CACHE_REQ (0x18004 = 98308 bytes on iOS 27.2.1)
        case 397:
        case 552:
        case 563: {
          r->val = 0;
          if (r->data && r->len > 0 && r->len <= 0x40000u && vm::range_in_guest(r->data, r->len)) {
            memset(gp<void>(r->data), 0, r->len);
          }
          *out = Sys::ok();
          return true;
        }
        case 337: {  // APPLE80211_IOC_LQM_CONFIG (36 bytes, version = 1)
          r->val = 0;
          uint32_t lqm[9]{};
          lqm[0] = 1;
          write_data(lqm, sizeof lqm);
          *out = Sys::ok();
          return true;
        }
        case 390: {  // Batch/cached scan result cursor (2280 bytes) -> EIO signals end of list
          *out = Sys::fail(d::EIO_);
          return true;
        }
        case 423: {  // APPLE80211_IOC_COUNTRY_BAND_SUPPORT (0x1=2.4GHz | 0x2=5GHz)
          r->val = 3;
          write_scalar_data(3u);
          *out = Sys::ok();
          return true;
        }
        case 516: {  // APPLE80211_IOC_BLOCKED_BANDS (0 = no bands blocked)
          r->val = 0;
          write_scalar_data(0u);
          *out = Sys::ok();
          return true;
        }
        case 108: case 115: case 116: case 117: case 118: case 121: case 122: case 124:
        case 126: case 127: case 129: case 132: case 134: case 135: case 136:
        case 148: case 155: case 156: case 163: case 164: case 174: case 175:
        case 194: case 196: case 202: case 203: case 205: case 208: case 217: case 220:
        case 223: case 232: case 244: case 266: case 351: case 359: case 386:
        case 574: case 594: {
          r->val = 0;
          if (r->data && r->len > 0 && r->len <= 0x40000u && vm::range_in_guest(r->data, r->len)) {
            uint32_t caller_ver = 0;
            if (r->len >= 4) memcpy(&caller_ver, gp<void>(r->data), 4);
            memset(gp<void>(r->data), 0, r->len);
            if (r->len >= 4 && caller_ver == 1) memcpy(gp<void>(r->data), &caller_ver, 4);
          }
          *out = Sys::ok();
          return true;
        }
        case 207: {  // APPLE80211_IOC_CHANNELS_INFO (0x2720 = 10016 bytes on iOS 27.2.1)
          static constexpr uint8_t kChs[] = {
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
            36, 40, 44, 48, 52, 56, 60, 64,
            100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
            149, 153, 157, 161, 165
          };
          constexpr size_t kNumChs = sizeof(kChs) / sizeof(kChs[0]);
          std::vector<uint8_t> ci(0x2720, 0);
          uint32_t ver = 1;
          uint16_t cnt = static_cast<uint16_t>(kNumChs);
          memcpy(ci.data() + 0x000, &ver, 4);
          memcpy(ci.data() + 0x00c, &cnt, 2);
          for (size_t i = 0; i < kNumChs; ++i) {
            ci[0x32e + i] = kChs[i];
            uint32_t pwr = 20;
            memcpy(ci.data() + 0x12d0 + i * 4, &pwr, 4);
            // ci[0x1aa0 + i] is is_6ghz (0 -> IO80211 assigns band 0=2.4GHz for <15, 3=5GHz for >=15).
          }
          if (!write_data(ci.data(), ci.size())) { *out = Sys::fail(d::EFAULT_); return true; }
          *out = Sys::ok();
          return true;
        }
        case 254: {  // APPLE80211_IOC_HW_SUPPORTED_CHANNELS (0x12d8 = 4824 bytes on iOS 27.2.1)
          static constexpr int32_t kChs[] = {
            1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13,
            36, 40, 44, 48, 52, 56, 60, 64,
            100, 104, 108, 112, 116, 120, 124, 128, 132, 136, 140, 144,
            149, 153, 157, 161, 165
          };
          constexpr size_t kNumChs = sizeof(kChs) / sizeof(kChs[0]);
          struct HwSupCh {
            uint32_t version;
            uint32_t count;
            Apple80211Channel ch[401];
            uint32_t tail_pad;
          } hw{};
          static_assert(sizeof(HwSupCh) == 0x12d8);
          hw.version = 1;
          hw.count = static_cast<uint32_t>(kNumChs);
          for (size_t i = 0; i < kNumChs; ++i) {
            hw.ch[i] = {1, static_cast<uint32_t>(kChs[i]), channel_flags(kChs[i])};
          }
          if (!write_data(&hw, sizeof hw)) { *out = Sys::fail(d::EFAULT_); return true; }
          *out = Sys::ok();
          return true;
        }
        default:
          *out = Sys::fail(d::EOPNOTSUPP_);
          return true;
      }
    }
  }
  // Advisory write-only BSD interface setters on en0 (IOC_DIRMASK=0xe0000000 == IOC_IN=0x80000000;
  // NEVER match _IOWR/IOC_OUT getters or callers read uninitialized stack memory).
  if ((req & 0xe000ff00u) == 0x80006900u && vm::range_in_guest(arg, 16) &&
      strncmp(gp<char>(arg), "en0", 4) == 0) {
    *out = Sys::ok();
    return true;
  }
  return false;
}

Sys net_iflist(int op, int af, uint64_t oldp, uint64_t oldlenp) {
  if (!oldlenp || !vm::range_in_guest(oldlenp, 8)) return Sys::fail(d::EFAULT_);
  HostWifiState st = query_host_wifi_state();
  uint32_t ip = st.ip_be ? st.ip_be : htonl(0xc0a80164u);  // 192.168.1.100 fallback
  uint32_t mask = htonl(0xffffff00u);
  uint32_t brd = (ip & mask) | htonl(0x000000ffu);

  struct SockaddrDl {
    uint8_t sdl_len, sdl_family;
    uint16_t sdl_index;
    uint8_t sdl_type, sdl_nlen, sdl_alen, sdl_slen;
    uint8_t sdl_data[12];
  };
  static_assert(sizeof(SockaddrDl) == 20);

  struct IfData32 {
    uint8_t type, typelen, physical, addrlen, hdrlen, recvquota, xmitquota, unused1;
    uint32_t mtu, metric, baudrate;
    uint32_t stats[13];
    int32_t tv_sec, tv_usec;
    uint32_t unused2, hwassist, res1, res2;
  };
  static_assert(sizeof(IfData32) == 96);

  struct IfMsghdr {
    uint16_t msglen;
    uint8_t version, type;
    int32_t addrs, flags;
    uint16_t index, pad;
    IfData32 data;
  };
  static_assert(sizeof(IfMsghdr) == 112);

  struct IfData64 {
    uint8_t type, typelen, physical, addrlen, hdrlen, recvquota, xmitquota, unused1;
    uint32_t mtu, metric;
    uint64_t baudrate;
    uint64_t stats[11];
    uint32_t recvtiming, xmittiming;
    int32_t tv_sec, tv_usec;
  };
  static_assert(sizeof(IfData64) == 128);

  struct IfMsghdr2 {
    uint16_t msglen;
    uint8_t version, type;
    int32_t addrs, flags;
    uint16_t index, pad;
    int32_t snd_len, snd_maxlen, snd_drops, timer;
    IfData64 data;
  };
  static_assert(sizeof(IfMsghdr2) == 160);

  struct IfaMsghdr {
    uint16_t msglen;
    uint8_t version, type;
    int32_t addrs, flags;
    uint16_t index, pad;
    int32_t metric;
  };
  static_assert(sizeof(IfaMsghdr) == 20);

  std::vector<uint8_t> buf;
  auto append = [&](const void* p, size_t n) {
    const auto* b = static_cast<const uint8_t*>(p);
    buf.insert(buf.end(), b, b + n);
  };

  SockaddrDl sdl{};
  sdl.sdl_len = sizeof sdl;
  sdl.sdl_family = 18;  // AF_LINK
  sdl.sdl_index = kInterfaceIndex;
  sdl.sdl_type = 6;     // IFT_ETHER
  sdl.sdl_nlen = 3;
  sdl.sdl_alen = 6;
  uint8_t en0_mac[6];
  shm::get_hw_bt_mac(en0_mac);
  memcpy(sdl.sdl_data, "en0", 3);
  memcpy(sdl.sdl_data + 3, en0_mac, 6);

  if (op == 6) {  // NET_RT_IFLIST2
    IfMsghdr2 m{};
    m.msglen = sizeof(IfMsghdr2) + sizeof(SockaddrDl);
    m.version = 5;
    m.type = 0x12;   // RTM_IFINFO2
    m.addrs = 0x10;  // RTA_IFP
    m.flags = 0x8863;
    m.index = kInterfaceIndex;
    m.data.type = 6;
    m.data.addrlen = 6;
    m.data.hdrlen = 14;
    m.data.mtu = 1500;
    m.data.baudrate = 100000000;
    append(&m, sizeof m);
    append(&sdl, sizeof sdl);
  } else {  // NET_RT_IFLIST
    IfMsghdr m{};
    m.msglen = sizeof(IfMsghdr) + sizeof(SockaddrDl);
    m.version = 5;
    m.type = 0x0e;   // RTM_IFINFO
    m.addrs = 0x10;  // RTA_IFP
    m.flags = 0x8863;
    m.index = kInterfaceIndex;
    m.data.type = 6;
    m.data.addrlen = 6;
    m.data.hdrlen = 14;
    m.data.mtu = 1500;
    m.data.baudrate = 100000000;
    append(&m, sizeof m);
    append(&sdl, sizeof sdl);
  }

  if (af == 0 || af == 2) {  // AF_INET
    IfaMsghdr ifa{};
    ifa.msglen = sizeof(IfaMsghdr) + 16 * 3;
    ifa.version = 5;
    ifa.type = 0x0c;  // RTM_NEWADDR
    ifa.addrs = 0x04 | 0x20 | 0x80;  // RTA_NETMASK | RTA_IFA | RTA_BRD
    ifa.index = kInterfaceIndex;
    append(&ifa, sizeof ifa);

    auto append_sin = [&](uint32_t addr_be) {
      uint8_t sin[16]{};
      sin[0] = 16;
      sin[1] = 2;  // AF_INET
      memcpy(sin + 4, &addr_be, 4);
      append(sin, 16);
    };
    append_sin(mask);
    append_sin(ip);
    append_sin(brd);
  }

  if ((af == 0 || af == 30) && st.connected && st.has_ipv6_ll) {  // AF_INET6 link-local on en0
    IfaMsghdr ifa6{};
    ifa6.msglen = sizeof(IfaMsghdr) + 28 * 2;
    ifa6.version = 5;
    ifa6.type = 0x0c;          // RTM_NEWADDR
    ifa6.addrs = 0x04 | 0x20;  // RTA_NETMASK | RTA_IFA
    ifa6.index = kInterfaceIndex;
    append(&ifa6, sizeof ifa6);

    uint8_t mask6[28]{};
    mask6[0] = 28;
    mask6[1] = 30;  // Darwin AF_INET6
    memset(mask6 + 8, 0xff, 8);  // /64 prefix mask
    append(mask6, sizeof mask6);

    uint8_t sin6[28]{};
    sin6[0] = 28;
    sin6[1] = 30;  // Darwin AF_INET6
    memcpy(sin6 + 8, st.ipv6_ll, 16);
    // KAME embedded scope in s6_addr[2..3] so Darwin getifaddrs() populates sin6_scope_id = 4 (en0).
    uint16_t scope_be = htons(static_cast<uint16_t>(kInterfaceIndex));
    memcpy(sin6 + 8 + 2, &scope_be, 2);
    uint32_t scope_id = kInterfaceIndex;
    memcpy(sin6 + 24, &scope_id, 4);
    append(sin6, sizeof sin6);
  }

  uint64_t cap = 0;
  memcpy(&cap, gp<void>(oldlenp), 8);
  uint64_t out_len = buf.size();
  if (oldp) {
    if (cap < out_len) return Sys::fail(d::ENOMEM_);
    if (!vm::range_in_guest(oldp, out_len)) return Sys::fail(d::EFAULT_);
    memcpy(gp<void>(oldp), buf.data(), out_len);
  } else {
    out_len += 128;  // headroom for two-pass getifaddrs()
  }
  memcpy(gp<void>(oldlenp), &out_len, 8);
  return Sys::ok();
}

// The static NDK resolver cannot query this phone's DNS. Use Android's resolver
// socket for dual-stack AF_UNSPEC (IPv4 + IPv6) SOCK_STREAM results on the default network.
size_t query_udp_dns_v4(const char* name, size_t name_len, uint32_t out_v4[8]) {
  struct Nameserver {
    sockaddr_storage addr{};
    socklen_t alen = 0;
    int family = 0;
  } servers[6];
  int nservers = 0;
  auto add_srv = [&](const char* ip_in) {
    if (nservers >= 6) return;
    char ip[96];
    snprintf(ip, sizeof ip, "%s", ip_in);
    in_addr v4{};
    if (inet_pton(AF_INET, ip, &v4) == 1) {
      for (int i = 0; i < nservers; ++i) {
        if (servers[i].family == AF_INET &&
            reinterpret_cast<sockaddr_in*>(&servers[i].addr)->sin_addr.s_addr == v4.s_addr)
          return;
      }
      auto* sa = reinterpret_cast<sockaddr_in*>(&servers[nservers].addr);
      sa->sin_family = AF_INET;
      sa->sin_port = htons(53);
      sa->sin_addr = v4;
      servers[nservers].alen = sizeof(sockaddr_in);
      servers[nservers].family = AF_INET;
      ++nservers;
    }
  };
  char pathbuf[path::kMax + 64];
  snprintf(pathbuf, sizeof pathbuf, "%s/../network-dns", path::root());
  if (FILE* f = fopen(pathbuf, "r")) {
    char line[128], ip[96];
    while (nservers < 6 && fgets(line, sizeof line, f)) {
      if (sscanf(line, " %95s", ip) == 1) add_srv(ip);
    }
    fclose(f);
  }
  snprintf(pathbuf, sizeof pathbuf, "%s/private/var/run/idroid-dns-servers", path::root());
  if (FILE* f = fopen(pathbuf, "r")) {
    char line[128], ip[96];
    while (nservers < 6 && fgets(line, sizeof line, f)) {
      if (sscanf(line, " %95s", ip) == 1) add_srv(ip);
    }
    fclose(f);
  }
  add_srv("223.5.5.5");
  add_srv("8.8.8.8");

  uint8_t pkt[512]{};
  uint16_t txid = 0x4944;
  (void)getrandom(&txid, sizeof txid, 0);
  pkt[0] = static_cast<uint8_t>(txid >> 8);
  pkt[1] = static_cast<uint8_t>(txid & 0xff);
  pkt[2] = 0x01;
  pkt[5] = 0x01;
  size_t off = 12;
  size_t i = 0;
  while (i < name_len) {
    if (name[i] == '.') { ++i; continue; }
    size_t j = i;
    while (j < name_len && name[j] != '.') ++j;
    size_t llen = j - i;
    if (llen == 0 || llen > 63 || off + 1 + llen + 5 > sizeof pkt) return 0;
    pkt[off++] = static_cast<uint8_t>(llen);
    memcpy(pkt + off, name + i, llen);
    off += llen;
    i = j;
  }
  if (off <= 12) return 0;
  pkt[off++] = 0;
  pkt[off++] = 0; pkt[off++] = 1;
  pkt[off++] = 0; pkt[off++] = 1;

  size_t got = 0;
  for (int s = 0; s < nservers && got == 0; ++s) {
    int ufd = socket(servers[s].family, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (ufd < 0) continue;
    timeval tv{1, 500000};
    (void)setsockopt(ufd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    (void)setsockopt(ufd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    uint8_t resp[512];
    ssize_t rn = -1;
    if (sendto(ufd, pkt, off, MSG_NOSIGNAL,
               reinterpret_cast<sockaddr*>(&servers[s].addr), servers[s].alen) == static_cast<ssize_t>(off)) {
      rn = recv(ufd, resp, sizeof resp, 0);
    }
    close(ufd);
    if (rn < 12 || resp[0] != pkt[0] || resp[1] != pkt[1] || (resp[3] & 0x0f) != 0) continue;
    uint16_t qdc = static_cast<uint16_t>((resp[4] << 8) | resp[5]);
    uint16_t anc = static_cast<uint16_t>((resp[6] << 8) | resp[7]);
    size_t p = 12;
    auto skip_name = [&](size_t& cur) -> bool {
      int jumps = 0;
      while (cur < static_cast<size_t>(rn) && jumps++ < 64) {
        uint8_t b = resp[cur];
        if (b == 0) { ++cur; return true; }
        if ((b & 0xc0) == 0xc0) { cur += 2; return cur <= static_cast<size_t>(rn); }
        cur += 1 + b;
      }
      return false;
    };
    for (uint16_t q = 0; q < qdc; ++q) {
      if (!skip_name(p) || p + 4 > static_cast<size_t>(rn)) { p = rn + 1; break; }
      p += 4;
    }
    for (uint16_t an = 0; an < anc && p < static_cast<size_t>(rn) && got < 8; ++an) {
      if (!skip_name(p) || p + 10 > static_cast<size_t>(rn)) break;
      uint16_t rtype = static_cast<uint16_t>((resp[p] << 8) | resp[p + 1]);
      uint16_t rclass = static_cast<uint16_t>((resp[p + 2] << 8) | resp[p + 3]);
      uint16_t rdlen = static_cast<uint16_t>((resp[p + 8] << 8) | resp[p + 9]);
      p += 10;
      if (p + rdlen > static_cast<size_t>(rn)) break;
      if (rtype == 1 && rclass == 1 && rdlen == 4) {
        memcpy(&out_v4[got++], resp + p, 4);
      }
      p += rdlen;
    }
  }
  return got;
}

Sys addresses(const uint64_t* a) {
  struct Record {
    uint32_t type;
    uint8_t data[16];
  };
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
  const bool allow_v6 = has_route(AF_INET6);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return Sys::fail(d::err(errno));
  sockaddr_un server{AF_UNIX, "/dev/socket/dnsproxyd"};
  char query[320];
  int n = snprintf(query, sizeof query, "getaddrinfo %.*s ^ 0 %d 1 6 0", int(a[5]), name,
                   allow_v6 ? 0 : 2) + 1;
  char status[4];
  bool used_android_dns = (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof server) == 0);
  if (used_android_dns &&
      send(fd, query, n, MSG_NOSIGNAL) == n && recv(fd, status, 4, MSG_WAITALL) == 4 &&
      !memcmp(status, "222", 4)) {
    uint32_t present = 0;
    while (*len + sizeof(Record) <= cap &&
           recv(fd, &present, sizeof present, MSG_WAITALL) == sizeof present && present) {
      uint32_t header[5];
      if (recv(fd, header, sizeof header, MSG_WAITALL) != sizeof header) break;
      uint32_t addr_len = ntohl(header[4]);
      if (addr_len == 0 || addr_len > sizeof(sockaddr_storage)) break;
      sockaddr_storage sa{};
      if (recv(fd, &sa, addr_len, MSG_WAITALL) != static_cast<ssize_t>(addr_len)) break;
      uint32_t canon_be = 0;
      if (recv(fd, &canon_be, sizeof canon_be, MSG_WAITALL) != sizeof canon_be) break;
      uint32_t canon_len = ntohl(canon_be);
      if (canon_len > 1024) break;
      bool drain_ok = true;
      while (canon_len > 0) {
        char discard[256];
        size_t chunk = std::min<size_t>(canon_len, sizeof discard);
        if (recv(fd, discard, chunk, MSG_WAITALL) != static_cast<ssize_t>(chunk)) {
          drain_ok = false;
          break;
        }
        canon_len -= static_cast<uint32_t>(chunk);
      }
      if (!drain_ok) break;
      if (sa.ss_family == AF_INET && addr_len >= sizeof(sockaddr_in)) {
        Record rec{1u, {}};
        memcpy(rec.data, &reinterpret_cast<sockaddr_in*>(&sa)->sin_addr, 4);
        memcpy(gp<uint8_t>(a[2]) + *len, &rec, sizeof rec);
        *len += sizeof rec;
      } else if (allow_v6 && sa.ss_family == AF_INET6 && addr_len >= sizeof(sockaddr_in6)) {
        Record rec{28u, {}};
        memcpy(rec.data, &reinterpret_cast<sockaddr_in6*>(&sa)->sin6_addr, 16);
        memcpy(gp<uint8_t>(a[2]) + *len, &rec, sizeof rec);
        *len += sizeof rec;
      }
    }
  }
  close(fd);
  if (!used_android_dns && *len + sizeof(Record) <= cap) {
    uint32_t v4s[8];
    size_t got = query_udp_dns_v4(name, a[5], v4s);
    for (size_t i = 0; i < got && *len + sizeof(Record) <= cap; ++i) {
      Record rec{1u, {}};
      memcpy(rec.data, &v4s[i], 4);
      memcpy(gp<uint8_t>(a[2]) + *len, &rec, sizeof rec);
      *len += sizeof rec;
    }
  }
  return Sys::ok();
}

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
  bool used_android_dns = (connect(fd, reinterpret_cast<sockaddr*>(&server), sizeof server) == 0);
  if (used_android_dns &&
      send(fd, query, n, MSG_NOSIGNAL) == n && recv(fd, status, 4, MSG_WAITALL) == 4 &&
      !memcmp(status, "222", 4)) {
    // Presence, flags, family, type, protocol and address length are big-endian.
    // The sockaddr itself is native. No canonical name was requested.
    uint32_t present;
    struct Result { uint32_t header[5]; sockaddr_in addr; uint32_t canon_len; } result;
    while (*len + 4 <= cap && recv(fd, &present, sizeof present, MSG_WAITALL) == sizeof present && present &&
           recv(fd, &result, sizeof result, MSG_WAITALL) == sizeof result &&
           ntohl(result.header[4]) == sizeof(sockaddr_in) &&
           result.addr.sin_family == AF_INET) {
      uint32_t canon_len = ntohl(result.canon_len);
      if (canon_len > 1024) break;
      bool drain_ok = true;
      while (canon_len > 0) {
        char discard[256];
        size_t chunk = std::min<size_t>(canon_len, sizeof discard);
        if (recv(fd, discard, chunk, MSG_WAITALL) != static_cast<ssize_t>(chunk)) {
          drain_ok = false;
          break;
        }
        canon_len -= static_cast<uint32_t>(chunk);
      }
      if (!drain_ok) break;
      memcpy(gp<uint8_t>(a[2]) + *len, &result.addr.sin_addr, 4);
      *len += 4;
    }
  }
  close(fd);
  if (!used_android_dns && *len + 4 <= cap) {
    uint32_t v4s[8];
    size_t got = query_udp_dns_v4(name, a[5], v4s);
    for (size_t i = 0; i < got && *len + 4 <= cap; ++i) {
      memcpy(gp<uint8_t>(a[2]) + *len, &v4s[i], 4);
      *len += 4;
    }
  }
  return Sys::ok();
}

void necp_route_tick() {}
void necp_route_event() {}

bool net_call(int n, const uint64_t* a, Sys* out) {
  int fd = a[0];
  switch (n) {
    case B_socket: *out = open_socket(a[0], a[1], a[2]); return true;
    case B_socketpair: {
      if (!vm::range_in_guest(a[3], sizeof(int[2]))) { *out = Sys::fail(d::EFAULT_); return true; }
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
      if (a[6] && !vm::range_in_guest(a[6], sizeof(uint64_t))) { *out = Sys::fail(d::EFAULT_); return true; }
      Endpoints ep;
      memcpy(&ep, gp<void>(a[1]), sizeof ep);
      if ((ep.srcif && ep.srcif != kInterfaceIndex) || a[5]) { *out = Sys::fail(d::ENOTSUP_); return true; }
      Address dst, src;
      int e = dst.read(ep.dst, ep.dst_len);
      // WebKit retries QUIC path migration indefinitely without NECP flow
      // registrations. Let its TCP candidate win before it starts migrating
      // across both IPv4 and IPv6 endpoints. Do NOT block general SOCK_DGRAM :443
      // connect/connectx in other processes because libnetwork probes routes via UDP connect().
      const bool is_https_port =
          (dst.storage.ss_family == AF_INET &&
           reinterpret_cast<sockaddr_in*>(dst.ptr())->sin_port == htons(443)) ||
          (dst.storage.ss_family == AF_INET6 &&
           reinterpret_cast<sockaddr_in6*>(dst.ptr())->sin6_port == htons(443));
      if (!e && is_https_port &&
          std::string_view(g_exe_path).ends_with("/com.apple.WebKit.Networking")) {
        int type = 0;
        socklen_t length = sizeof type;
        if (!getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &length) && type == SOCK_DGRAM)
          e = d::err(ENETUNREACH);
      }
      if (!e && ep.src) {
        e = src.read(ep.src, ep.src_len, true);
        if (!e) {
          // Skip source-IP bind when port == 0 (non-loopback) so Android netd /
          // FlClash tun0 / cellular routes select a valid local source address.
          bool do_bind = true;
          if (src.storage.ss_family == AF_INET) {
            const auto* sin = reinterpret_cast<const sockaddr_in*>(src.ptr());
            uint32_t haddr = ntohl(sin->sin_addr.s_addr);
            if (sin->sin_port == 0 && (haddr >> 24) != 127) do_bind = false;
          } else if (src.storage.ss_family == AF_INET6) {
            const auto* sin6 = reinterpret_cast<const sockaddr_in6*>(src.ptr());
            if (sin6->sin6_port == 0 && !IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr) &&
                !IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr)) do_bind = false;
          }
          if (do_bind && bind(fd, src.ptr(), src.len) < 0) {
            const bool port_zero =
                (src.storage.ss_family == AF_INET &&
                 reinterpret_cast<const sockaddr_in*>(src.ptr())->sin_port == 0) ||
                (src.storage.ss_family == AF_INET6 &&
                 reinterpret_cast<const sockaddr_in6*>(src.ptr())->sin6_port == 0);
            if (!port_zero) e = d::err(errno);
          }
        }
      }
      if (a[6]) *gp<uint64_t>(a[6]) = 0;
      *out = e ? Sys::fail(e) : connect_socket(fd, dst);
      if (carplay_trace_enabled() && is_carplay_proc(idroid::g_exe_path) && !e) {
        char peer[96];
        format_peer_addr(dst.ptr(), peer, sizeof(peer));
        carplay_tracef("WIFI_NET", "connectx", idroid::g_exe_path, "fd=%d peer=%s err=%d", fd, peer, out->err);
      }
      return true;
    }
    case B_listen:
      *out = host(listen(fd, static_cast<int>(a[1])));
      if (!out->err) kevent::socket_ready(fd);
      return true;
    case B_accept: case B_accept_nocancel: {
      uint64_t dst = a[1], len = a[2];
      if (dst && (!vm::range_in_guest(len, 4) ||
                  !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), kAddressMax)))) {
        *out = Sys::fail(d::EFAULT_);
        return true;
      }
      Address addr;
      int client = accept(fd, &addr.ptr()[0], &addr.len);
      if (client >= 0) {
        maybe_bind_wifi_if(client, addr.ptr());
        if (dst) addr.write(gp<void>(dst), gp<uint32_t>(len));
      }
      *out = host(client);
      return true;
    }
    case B_bind: case B_connect: case B_connect_nocancel: {
      Address addr;
      int e = addr.read(a[1], a[2], n == B_bind);
      if (e == d::EAFNOSUPPORT_ && n != B_bind && vm::range_in_guest(a[1], 2) && gp<uint8_t>(a[1])[1] == 32)
        *out = Sys::ok();  // PF_SYSTEM control socket
      else if (e) *out = Sys::fail(e);
      else if (n == B_bind) {
        bool ephemeral_unpinned = false;
        if (addr.storage.ss_family == AF_INET) {
          auto* sin = reinterpret_cast<sockaddr_in*>(addr.ptr());
          uint32_t haddr = ntohl(sin->sin_addr.s_addr);
          if (sin->sin_port == 0 && haddr != 0 && (haddr >> 24) != 127) {
            sin->sin_addr.s_addr = 0;
            ephemeral_unpinned = true;
          } else if (sin->sin_port == 0) {
            ephemeral_unpinned = true;
          }
        } else if (addr.storage.ss_family == AF_INET6) {
          auto* sin6 = reinterpret_cast<sockaddr_in6*>(addr.ptr());
          if (sin6->sin6_port == 0 && !IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr) &&
              !IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr)) {
            sin6->sin6_addr = in6addr_any;
            ephemeral_unpinned = true;
          } else if (sin6->sin6_port == 0) {
            ephemeral_unpinned = true;
          }
        }
        if (!ephemeral_unpinned) maybe_bind_wifi_if(fd, addr.ptr());
        *out = host(bind(fd, addr.ptr(), addr.len));
        if (carplay_trace_enabled() && is_carplay_proc(idroid::g_exe_path)) {
          char local[96];
          format_peer_addr(addr.ptr(), local, sizeof(local));
          carplay_tracef("WIFI_NET", "bind", idroid::g_exe_path, "fd=%d local=%s err=%d", fd, local, out->err);
        }
      } else {
        *out = connect_socket(fd, addr);
        if (carplay_trace_enabled() && is_carplay_proc(idroid::g_exe_path)) {
          char peer[96];
          format_peer_addr(addr.ptr(), peer, sizeof(peer));
          carplay_tracef("WIFI_NET", "connect", idroid::g_exe_path, "fd=%d peer=%s err=%d", fd, peer, out->err);
        }
      }
      return true;
    }
    case B_getsockname: case B_getpeername: case B_recvfrom: case B_recvfrom_nocancel: {
      bool recv = n == B_recvfrom || n == B_recvfrom_nocancel;
      uint64_t dst = a[recv ? 4 : 1], len = a[recv ? 5 : 2];
      if ((!recv || dst) && (!vm::range_in_guest(len, 4) ||
          !vm::range_in_guest(dst, std::min(*gp<uint32_t>(len), kAddressMax)))) {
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
        if (r >= 0 && n == B_getsockname && addr.storage.ss_family == AF_INET) {
          // Present outbound VPN/cellular/WLAN socket endpoints with en0's IPv4 so
          // libnetwork matches connected local endpoints against getifaddrs().
          auto* sin = reinterpret_cast<sockaddr_in*>(addr.ptr());
          uint32_t haddr = ntohl(sin->sin_addr.s_addr);
          if (haddr != 0 && (haddr >> 24) != 127) {
            HostWifiState st = query_host_wifi_state();
            sin->sin_addr.s_addr = st.ip_be ? st.ip_be : htonl(0xc0a80164u);
          }
        }
      }
      if (r >= 0 && dst) addr.write(gp<void>(dst), gp<uint32_t>(len));
      if (recv && r > 0 && carplay_trace_enabled() && is_carplay_proc(idroid::g_exe_path)) {
        char peer[96] = "connected";
        if (dst) {
          format_peer_addr(addr.ptr(), peer, sizeof(peer));
        } else {
          sockaddr_storage pss{};
          socklen_t plen = sizeof(pss);
          if (getpeername(fd, reinterpret_cast<sockaddr*>(&pss), &plen) == 0)
            format_peer_addr(reinterpret_cast<sockaddr*>(&pss), peer, sizeof(peer));
        }
        carplay_trace_payload("WIFI_NET", "recvfrom", idroid::g_exe_path, peer, gp<void>(a[1]), static_cast<size_t>(r));
      }
      *out = host(r);
      return true;
    }
    case B_sendto: case B_sendto_nocancel: {
      Address addr;
      int e = a[4] ? addr.read(a[4], a[5]) : 0;
      if (!e && a[4]) maybe_bind_wifi_if(fd, addr.ptr());
      bool dgram = !e && local_dgram(fd);
      int sflags = MSG_NOSIGNAL | message_flags(a[3]) | (dgram ? MSG_DONTWAIT : 0);
      *out = e ? Sys::fail(e) : sent(dgram, sendto(fd, gp<void>(a[1]), a[2], sflags,
                                                   a[4] ? addr.ptr() : nullptr, a[4] ? addr.len : 0));
      if (!e && !out->err && a[2] > 0 && carplay_trace_enabled() && is_carplay_proc(idroid::g_exe_path)) {
        char peer[96] = "connected";
        if (a[4]) {
          format_peer_addr(addr.ptr(), peer, sizeof(peer));
        } else {
          sockaddr_storage pss{};
          socklen_t plen = sizeof(pss);
          if (getpeername(fd, reinterpret_cast<sockaddr*>(&pss), &plen) == 0)
            format_peer_addr(reinterpret_cast<sockaddr*>(&pss), peer, sizeof(peer));
        }
        carplay_trace_payload("WIFI_NET", "sendto", idroid::g_exe_path, peer, gp<void>(a[1]), static_cast<size_t>(a[2]));
      }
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
