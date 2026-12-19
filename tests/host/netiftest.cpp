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

  // Dual-NIC: split-default VPN in network-v4 (gw=0.0.0.0, no DEFAULT bit) must
  // still synthesize an on-subnet Ethernet Router so iOS configd elects en1.
  const char* tmp_base = getenv("TMPDIR");
  if (!tmp_base || !*tmp_base) {
#ifdef __ANDROID__
    tmp_base = "/data/local/tmp";
#else
    tmp_base = "/tmp";
#endif
  }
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
  unlink(v4_path);
  rmdir(root_dir);
  rmdir(dir);
  int32_t rtm_flags = 0;
  uint32_t gw_be = 0;
  if (dual_len == 140) {
    memcpy(&rtm_flags, bytes + 8, 4);
    // RTA_DST (16B at 92) + RTA_GATEWAY (16B at 108, sin_addr at +4 = 112)
    memcpy(&gw_be, bytes + 112, 4);
  }
  uint16_t rtm_index = 0;
  memcpy(&rtm_index, bytes + 4, 2);
  if (dual_len != 140 || rtm_index != 5 || (rtm_flags & 0x2) == 0 ||
      gw_be != htonl(0xc6120002u)) {
    fprintf(stderr, "dual-nic en1 synthetic gateway FAILED: len=%llu idx=%u flags=0x%x gw=0x%x\n",
            static_cast<unsigned long long>(dual_len), rtm_index, rtm_flags, ntohl(gw_be));
    return 8;
  }
  puts("route interface replay: 4 cases ok");
}
