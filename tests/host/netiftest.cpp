// SPDX-License-Identifier: GPL-3.0-or-later

// Synthetic route records; exercise the real production NET_RT_DUMP serializer.
#include <arpa/inet.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "../../kernel/network_route.h"
#include "../../kernel/proc.h"
#include "../../kernel/trap.h"
#include "../../kernel/wifi.h"
static bool g_wifi_enabled = false;
static uint32_t g_wan_src = 0;
static bool g_dns_alive = false;
static char g_root[256] = "/";
namespace idroid::wifi {
bool enabled() { return g_wifi_enabled; }
bool powered() { return g_wifi_enabled; }
bool associated() { return false; }
void current(Report* out) { if (out) *out = {}; }
}
namespace idroid::proc { int32_t self_pid() { return 1; } Transfers& transfers() { static Transfers value{}; return value; } }
namespace idroid::path { const char* root() { return g_root; } size_t root_len() { return strlen(g_root); } }
namespace idroid::trap {
static NetworkRoute fixture;
NetworkRoute network_route() { return fixture; }
NetworkRoute net_route_for_ipv4(uint32_t) { return fixture; }
uint32_t net_wan_ipv4_source() { return g_wan_src; }
bool net_dns_publisher_alive() { return g_dns_alive; }
bool net_addr_expensive(uint32_t) { return false; }
bool net_peer_on_wifi_lan(const sockaddr_storage&) { return false; }
uint32_t net_guest_ifindex_to_host(uint32_t) { return 0; }
uint32_t net_host_ifindex_to_guest(uint32_t) { return 0; }
bool net_loopback(const sockaddr_storage&) { return false; }
bool copy_in(void* dst, uint64_t src, size_t n) { memcpy(dst, reinterpret_cast<void*>(src), n); return true; }
bool copy_out(uint64_t dst, const void* src, size_t n) { memcpy(reinterpret_cast<void*>(dst), src, n); return true; }
Sys net_mib(const int*, unsigned, uint64_t, uint64_t);
}
int main() {
  using namespace idroid::trap;
  fixture.addr = 1; fixture.mask = 0xffffff; fixture.published = true; fixture.flags = 0x0864;
  const int name[] = {4,17,0,2,1,0};
  unsigned char bytes[256] = {};
  auto dump = [&] {
    uint64_t size = sizeof bytes;
    auto result = net_mib(name, 6, reinterpret_cast<uint64_t>(bytes), reinterpret_cast<uint64_t>(&size));
    return result.err ? UINT64_MAX : size;
  };
  if (!fixture.routed() || dump() != 0) {
    fprintf(stderr, "NET_RT_DUMP published nondefault omitted: FAILED\n"); return 1;
  }
  fixture.flags |= 1;
  if (!fixture.routed() || dump() != 144 || bytes[2] != 5 || bytes[3] != 4) return 2;
  fixture.addr = 0;
  if (fixture.routed() || dump() != 0) return 3;

  // Dual-NIC: split-default VPN in network-v4 (gw=0.0.0.0, no DEFAULT bit) must NOT
  // fabricate a default gateway in the kernel's NET_RT_DUMP; synthetic router publication
  // for configd election belongs to idroid-dns.
  const char* tmp_base = getenv("TMPDIR");
  if (!tmp_base || !*tmp_base)
    tmp_base = access("/data/local/tmp", W_OK) == 0 ? "/data/local/tmp" : "/tmp";
  char dir[256];
  snprintf(dir, sizeof dir, "%s/idroid-netif-XXXXXX", tmp_base);
  if (!mkdtemp(dir)) return 4;
  char root_dir[300], v4_path[320];
  snprintf(root_dir, sizeof root_dir, "%s/root", dir);
  snprintf(v4_path, sizeof v4_path, "%s/network-v4", dir);
  if (mkdir(root_dir, 0700) != 0) { rmdir(dir); return 5; }
  FILE* f = fopen(v4_path, "wb");
  if (!f) { rmdir(root_dir); rmdir(dir); return 6; }
  uint32_t rec[4] = {
      htonl(0xc6120001u),  // 198.18.0.1
      htonl(0xfffffffcu),  // /30
      0u,                  // gw=0.0.0.0
      htonl(0x00002824u),  // TKNOWN|CKNOWN, no DEFAULT bit
  };
  bool wrote = fwrite(rec, sizeof rec, 1, f) == 1;
  fclose(f);
  if (!wrote) { unlink(v4_path); rmdir(root_dir); rmdir(dir); return 7; }
  snprintf(g_root, sizeof g_root, "%s", root_dir);
  g_wifi_enabled = true;
  g_dns_alive = true;
  g_wan_src = htonl(0xc6120001u);
  memset(bytes, 0, sizeof bytes);
  uint64_t dual_len = dump();
  g_wifi_enabled = false;
  g_dns_alive = false;
  g_wan_src = 0;
  if (dual_len != 0) {
    fprintf(stderr, "dual-nic non-default route unexpectedly emitted: len=%llu\n",
            static_cast<unsigned long long>(dual_len));
    return 8;
  }

  // Dual-NIC direct /32 default route (gw=0.0.0.0, DEFAULT bit set) must keep the honest
  // /32 mask and AF_LINK direct representation without fabricating a gateway or RTF_GATEWAY.
  f = fopen(v4_path, "wb");
  if (!f) { rmdir(root_dir); rmdir(dir); return 10; }
  uint32_t direct_rec[4] = {
      htonl(0xc6120001u),  // 198.18.0.1
      htonl(0xffffffffu),  // /32
      0u,                  // gw=0.0.0.0 (direct)
      htonl(0x00002825u),  // DEFAULT | TKNOWN | CKNOWN
  };
  wrote = fwrite(direct_rec, sizeof direct_rec, 1, f) == 1;
  fclose(f);
  if (!wrote) { unlink(v4_path); rmdir(root_dir); return 11; }
  g_wifi_enabled = true;
  g_dns_alive = true;
  g_wan_src = htonl(0xc6120001u);
  memset(bytes, 0, sizeof bytes);
  uint64_t direct_len = dump();
  g_wifi_enabled = false;
  g_dns_alive = false;
  g_wan_src = 0;
  unlink(v4_path);
  rmdir(root_dir);
  rmdir(dir);
  if (direct_len != 144) {
    fprintf(stderr, "dual-nic direct /32 default route length=%llu (expected 144)\n",
            static_cast<unsigned long long>(direct_len));
    return 12;
  }
  int32_t rt_flags = 0;
  memcpy(&rt_flags, bytes + 8, sizeof rt_flags);
  int32_t rt_addrs = 0;
  memcpy(&rt_addrs, bytes + 12, sizeof rt_addrs);
  uint8_t gw_family = bytes[92 + 16 + 1];
  // Expect RTF_GATEWAY (0x2) clear, RTA_DST|RTA_GATEWAY|RTA_NETMASK (0x7), and AF_LINK (18) gateway.
  if ((rt_flags & 0x2) != 0 || rt_addrs != 0x7 || gw_family != 18) {
    fprintf(stderr, "dual-nic direct /32 route fabricated gateway: flags=0x%x addrs=0x%x gw_family=%u\n",
            rt_flags, rt_addrs, gw_family);
    return 13;
  }
  puts("route interface replay: 5 cases ok");
}
