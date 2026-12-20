// SPDX-License-Identifier: GPL-3.0-or-later

// iOS's name lookups through Android's resolver, which uses the active network's DNS
// settings, including Private DNS (net.idroid.resolve4). Two ways in:
// - DNS-SD getaddrinfo requests from Network.framework, on com.apple.dnssd.service;
// - DNS queries from mDNSResponder, which answers libc's getaddrinfo (CFHost, C and C++
//   HTTP clients; issue #210). It asks the servers of iOS's DNS configuration, which configd
//   makes from the network services in its store: this daemon publishes en0's (its address
//   and router as the kernel reports them, as IPConfiguration would after DHCP) with this
//   daemon's own server at 127.0.0.1:53 as its DNS server.
#include <CoreFoundation/CoreFoundation.h>
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <notify.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <xpc/xpc.h>
#include <TargetConditionals.h>

#if defined(TARGET_OS_OSX) && TARGET_OS_OSX
#define IDROID_DNS_MAC 1
#endif

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

static void answer(xpc_connection_t peer, xpc_object_t request);
static int serve_queries(void);
static void publish_service(void);

enum { kRecheckSeconds = 10 };

static void start_udp(void* unused) {
  (void)unused;
  // en0's service names this daemon's server, so only once the server is there.
  if (serve_queries()) {
    publish_service();
    return;
  }
  // XPC keeps us alive after a transient bind failure. Retry the UDP side alone.
  dispatch_after_f(dispatch_time(DISPATCH_TIME_NOW, kRecheckSeconds * NSEC_PER_SEC),
                   dispatch_get_main_queue(), NULL, start_udp);
}

int main(void) {
  start_udp(NULL);
  xpc_connection_t listener = mach_listener("com.apple.dnssd.service", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
  xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_connection_set_event_handler(peer, ^(xpc_object_t request) {
      xpc_type_t type = xpc_get_type(request);
      if (type == XPC_TYPE_DICTIONARY) answer(peer, request);
      else if (type == XPC_TYPE_ERROR) xpc_connection_cancel(peer);
    });
    xpc_connection_resume(peer);
  });
  xpc_connection_resume(listener);
  dispatch_main();
}

static void add_record(xpc_object_t results, const char* name, int type, const void* addr) {
  xpc_object_t rr = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_uint64(rr, "flags", 2);
  xpc_dictionary_set_uint64(rr, "rclass", 1);
  xpc_dictionary_set_uint64(rr, "interface_index", 0);
  xpc_dictionary_set_int64(rr, "error", addr ? 0 : -65554);
  xpc_dictionary_set_data(rr, "rdata", addr ? addr : "", addr ? 4 : 0);
  xpc_dictionary_set_uint64(rr, "rtype", type);
  xpc_dictionary_set_string(rr, "rname", name);
  xpc_dictionary_set_uint64(rr, "rprotocol", 1);
  xpc_array_append_value(results, rr);
  xpc_release(rr);
}

struct LookupQuery {
  char host[256];
  char name[256];
  size_t host_len;
  uint64_t req_id;
  int want_svcb;
};

static void answer(xpc_connection_t peer, xpc_object_t request) {
  const char* command = xpc_dictionary_get_string(request, "command");
  xpc_object_t params = xpc_dictionary_get_value(request, "params");
  const char* host = params && xpc_get_type(params) == XPC_TYPE_DICTIONARY ?
      xpc_dictionary_get_string(params, "hostname") : NULL;
  size_t host_len = host ? strlen(host) : 0;
  int lookup = command && !strcmp(command, "getaddrinfo") && host_len && host_len <= 254;
  xpc_object_t reply = xpc_dictionary_create_reply(request);
  if (reply) {
    xpc_dictionary_set_int64(reply, "error", lookup || (command && !strcmp(command, "stop")) ? 0 : -65544);
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
  }
  if (!lookup) return;
  // Run the blocking Android resolver query concurrently so one slow lookup does not
  // head-of-line block other DNS requests on the same XPC connection.
  struct LookupQuery q;
  memcpy(q.host, host, host_len + 1);
  snprintf(q.name, sizeof q.name, "%s%s", q.host, q.host[host_len - 1] == '.' ? "" : ".");
  q.host_len = host_len;
  q.req_id = xpc_dictionary_get_uint64(request, "id");
  q.want_svcb = xpc_dictionary_get_value(params, "service_scheme") != NULL;
  xpc_retain(peer);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    uint32_t addresses[16] = {0};
    size_t len = sizeof addresses;
    if (sysctlbyname("net.idroid.resolve4", addresses, &len, (void*)q.host, q.host_len) || len < 4)
      len = 0;
    xpc_object_t results = xpc_array_create(NULL, 0);
    if (q.want_svcb) add_record(results, q.name, 65, NULL);
    add_record(results, q.name, 28, NULL);
    if (!len) add_record(results, q.name, 1, NULL);
    for (size_t i = 0; i < len / 4; ++i) add_record(results, q.name, 1, &addresses[i]);
    xpc_object_t event = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(event, "id", q.req_id);
    xpc_dictionary_set_value(event, "results", results);
    xpc_connection_send_message(peer, event);
    xpc_release(results);
    xpc_release(event);
    xpc_release(peer);
  });
}

// DNS queries (RFC 1035) on 127.0.0.1:53, for mDNSResponder: an A question is answered from
// Android's resolver, any other with no records (IPv4 only, as Network.framework's answers).
// The kernel keeps the port to iDroid (a local socket in the app's own directory).
enum { kDnsHeader = 12, kDnsMax = 512, kDnsTtl = 60 };

struct Query {
  int fd;
  struct sockaddr_storage from;
  socklen_t from_len;
  size_t len;
  uint8_t packet[kDnsMax + 1];  // distinguish an oversized datagram from an exact fit
};

static void reply(struct Query* q) {
  const uint8_t* p = q->packet;
  uint8_t out[kDnsMax];
  // The question: one, its name in labels (never compressed in a question).
  int rcode = 0, qend = 0, count = 0;
  char name[256];  // as Android's resolver takes it: absolute, with its last dot
  size_t at = kDnsHeader, name_len = 0;
  if (q->len < kDnsHeader || (p[2] & 0x80)) return;  // not a query
  if ((p[2] & 0x78) || p[4] || p[5] != 1) rcode = (p[2] & 0x78) ? 4 : 1;  // NOTIMP / FORMERR
  while (!rcode && at < q->len && p[at]) {
    size_t label = p[at++];
    if (label > 63 || at + label > q->len || at + label - kDnsHeader > 254) {
      rcode = 1;
      break;
    }
    // Preserve label boundaries in the dotted C string and pass only bytes
    // that Android's dnsproxyd command parser will leave alone.
    for (size_t i = 0; i < label; ++i) {
      uint8_t c = p[at + i];
      if (c <= ' ' || c == '.' || c == '"' || c == '\\') { rcode = 1; break; }
    }
    if (rcode) break;
    if (name_len) name[name_len++] = '.';
    memcpy(name + name_len, p + at, label);
    name_len += label;
    at += label;
  }
  if (!rcode && at + 5 > q->len) rcode = 1;
  if (!rcode && name_len) name[name_len++] = '.';  // the root label: no search domains
  if (!rcode) qend = (int)(at + 5);
  memcpy(out, p, rcode ? kDnsHeader : (size_t)qend);
  out[2] = 0x80 | (p[2] & 0x79);  // a response, the query's opcode and RD
  out[3] = 0x80 | rcode;          // RA
  out[4] = 0;
  out[5] = rcode ? 0 : 1;
  memset(out + 6, 0, 6);
  size_t len = rcode ? kDnsHeader : (size_t)qend;
  uint16_t type = rcode ? 0 : (uint16_t)(p[at + 1] << 8 | p[at + 2]);
  uint16_t qclass = rcode ? 0 : (uint16_t)(p[at + 3] << 8 | p[at + 4]);
  if (!rcode && type == 1 && qclass == 1 && name_len) {
    uint32_t addresses[16];
    size_t size = sizeof addresses;
    name[name_len] = 0;
    if (sysctlbyname("net.idroid.resolve4", addresses, &size, name, name_len)) size = 0;
    for (size_t i = 0; i < size / 4 && len + 16 <= sizeof out; ++i, ++count) {
      // The name is the question's (a pointer to offset 12), class IN, a minute.
      const uint8_t rr[12] = {0xc0, kDnsHeader, 0, 1, 0, 1, 0, 0, 0, kDnsTtl, 0, 4};
      memcpy(out + len, rr, sizeof rr);
      memcpy(out + len + sizeof rr, &addresses[i], 4);
      len += 16;
    }
  }
  out[7] = (uint8_t)count;
  sendto(q->fd, out, len, 0, (struct sockaddr*)&q->from, q->from_len);
}

// 1 where the server is listening.
static int serve_queries(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in addr = {.sin_len = sizeof addr, .sin_family = AF_INET, .sin_port = htons(53),
                             .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
  if (fd < 0 || bind(fd, (struct sockaddr*)&addr, sizeof addr) != 0) {
    fprintf(stderr, "idroid-dns: no server at 127.0.0.1:53: %s\n", strerror(errno));
    if (fd >= 0) close(fd);
    return 0;
  }
  int flags = fcntl(fd, F_GETFL);
  if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    fprintf(stderr, "idroid-dns: cannot make UDP socket nonblocking: %s\n", strerror(errno));
    close(fd);
    return 0;
  }
  dispatch_source_t source =
      dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0, dispatch_queue_create("dev.idroid.dns.udp", NULL));
  dispatch_source_set_event_handler(source, ^{
    for (;;) {
      struct Query* q = malloc(sizeof *q);
      if (!q) return;
      q->fd = fd;
      q->from_len = sizeof q->from;
      ssize_t n = recvfrom(fd, q->packet, sizeof q->packet, 0, (struct sockaddr*)&q->from, &q->from_len);
      if (n <= 0 || n > kDnsMax) {
        int error = errno;
        free(q);
        if (n >= 0 || error == EINTR) continue;
        return;
      }
      q->len = (size_t)n;
      // Android's resolver blocks: each query on its own, as the DNS-SD requests are.
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        reply(q);
        free(q);
      });
    }
  });
  dispatch_resume(source);
  return 1;
}

// ============================================================================
// Event-driven SCDynamicStore WAN Service Publisher (en1 dual-NIC / en0 CLI)
//
// The iOS SDK marks configd's store unavailable (it is the system's own interface
// there) and has no <net/route.h>, so the store's functions, its key and property
// names, and the routing messages' layout are declared here: the names as
// SystemConfiguration exports them and its schema spells them, the layout as
// Darwin's routing sysctl writes it (struct rt_msghdr in XNU's bsd/net/route.h),
// and the direct syscall numbers (202 = sysctl, 501 = necp_open,
// 502 = necp_client_action) from XNU's bsd/kern/syscalls.master.
// ============================================================================
typedef void* (*fn_cfstr_create_t)(void*, const char*, uint32_t);
typedef void* (*fn_cfarr_create_t)(void*, const void**, long, const void*);
typedef long (*fn_cfarr_count_t)(void*);
typedef const void* (*fn_cfarr_val_t)(void*, long);
typedef void* (*fn_cfdict_create_t)(void*, const void**, const void**, long, const void*, const void*);
typedef const void* (*fn_cfdict_get_t)(void*, const void*);
typedef uint8_t (*fn_cfequal_t)(const void*, const void*);
typedef void (*fn_cfrel_t)(void*);
typedef void* (*fn_sc_create_t)(void*, void*, void (*)(void*, void*, void*), void*);
typedef void* (*fn_sc_copy_t)(void*, void*);
typedef uint8_t (*fn_sc_set_mult_t)(void*, void*, void*, void*);
typedef uint8_t (*fn_sc_notify_keys_t)(void*, void*, void*);
typedef uint8_t (*fn_sc_set_queue_t)(void*, dispatch_queue_t);
struct RouteMessage {
  uint16_t msglen;
  uint8_t version, type;
  uint16_t index;
  int32_t flags, addrs, pid, seq, error, use;
  uint32_t inits;
  uint32_t metrics[14];
};

struct Lease {
  uint32_t addr_be;
  uint32_t mask_be;
  uint32_t router_be;
};

struct DnsServers {
  size_t count;
  uint32_t addrs[2];  // up to 2 host IPv4 resolvers + 127.0.0.1 fallback (BSD MAXNS = 3)
};

static struct {
  int libs_ready;
  int store_ready;
  int has_en1;
  int active_is_en1;
  int have_state;
  struct Lease last;
  struct DnsServers last_dns;
  int last_has_en0;
  uint32_t last_en0_addr;
  uint32_t last_en0_mask;
  int last_ext_ok;
  dispatch_queue_t queue;
  void* store;
  void* store_name;
  void* en1_setup_if_key;
  void* en1_if_link_key;
  void* en0_if_ipv4_key;
  void* en0_svc_ipv4_key;
  void* en0_svc_dns_key;
  void* en1_if_ipv4_key;
  void* en1_svc_ipv4_key;
  void* en1_svc_dns_key;
  void* proxy_key;
  void* servers_key;
  void* pif_key;
  void* loopback_str;
  void* en0_name_str;
  void* en1_name_str;
  void* en0_svc_str;
  void* en1_svc_str;
  const void* cf_true;
  const void* arr_cbs;
  const void* dict_kcbs;
  const void* dict_vcbs;
  fn_cfstr_create_t cfstr;
  fn_cfarr_create_t cfarr;
  fn_cfarr_count_t cfarr_count;
  fn_cfarr_val_t cfarr_val;
  fn_cfdict_create_t cfdict;
  fn_cfdict_get_t cfdict_get;
  fn_cfequal_t cfequal;
  fn_cfrel_t cfrel;
  fn_sc_create_t sc_create;
  fn_sc_copy_t sc_copy;
  fn_sc_set_mult_t sc_set_mult;
  fn_sc_notify_keys_t sc_notify;
  fn_sc_set_queue_t sc_queue;
} g_sc;

static int detect_en1_present(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return 0;
  uint8_t ifr[32];
  memset(ifr, 0, sizeof ifr);
  memcpy(ifr, "en1", 3);
  int ok = ioctl(fd, 0xc0206911UL /* SIOCGIFFLAGS */, ifr) == 0;
  close(fd);
  return ok;
}

static int read_if_ipv4(int fd, const char* ifname, uint32_t* addr_be, uint32_t* mask_be) {
  *addr_be = 0;
  *mask_be = 0;
  uint8_t ifr[32];
  memset(ifr, 0, sizeof ifr);
  memcpy(ifr, ifname, 3);
  if (ioctl(fd, 0xc0206921UL /* SIOCGIFADDR */, ifr) == 0) {
    memcpy(addr_be, ifr + 20, 4);
  }
  if (*addr_be == 0) return 0;
  memset(ifr, 0, sizeof ifr);
  memcpy(ifr, ifname, 3);
  if (ioctl(fd, 0xc0206925UL /* SIOCGIFNETMASK */, ifr) == 0) {
    memcpy(mask_be, ifr + 20, 4);
  }
  if (*mask_be == 0) *mask_be = htonl(0xffffff00u);
  return 1;
}

static int sys_sysctl_read(const int* name, unsigned int namelen, void* oldp, size_t* oldlenp) {
  register uint64_t x0 __asm__("x0") = (uint64_t)name;
  register uint64_t x1 __asm__("x1") = (uint64_t)namelen;
  register uint64_t x2 __asm__("x2") = (uint64_t)oldp;
  register uint64_t x3 __asm__("x3") = (uint64_t)oldlenp;
  register uint64_t x4 __asm__("x4") = 0;
  register uint64_t x5 __asm__("x5") = 0;
  register uint64_t x16 __asm__("x16") = 202ULL;  // B_sysctl
  __asm__ volatile(
      "svc #0x80\n\t"
      "b.cs 1f\n\t"
      "mov x0, #0\n\t"
      "b 2f\n\t"
      "1:\n\t"
      "mov x0, #-1\n\t"
      "2:\n\t"
      : "+r"(x0), "+r"(x1)
      : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16)
      : "memory", "cc");
  return (int)(long)x0;
}

static int sys_necp_open(void) {
  register uint64_t x0 __asm__("x0") = 0;
  register uint64_t x16 __asm__("x16") = 501ULL;  // B_necp_open
  __asm__ volatile(
      "svc #0x80\n\t"
      "b.cc 1f\n\t"
      "mov x0, #-1\n\t"
      "1:\n\t"
      : "+r"(x0)
      : "r"(x16)
      : "memory", "cc");
  return (int)(long)x0;
}

static long sys_necp_client_action(int fd, uint32_t action, uint8_t* client_id, size_t id_len,
                                   uint8_t* buf, size_t buf_size) {
  register uint64_t x0 __asm__("x0") = (uint64_t)(uint32_t)fd;
  register uint64_t x1 __asm__("x1") = (uint64_t)action;
  register uint64_t x2 __asm__("x2") = (uint64_t)client_id;
  register uint64_t x3 __asm__("x3") = (uint64_t)id_len;
  register uint64_t x4 __asm__("x4") = (uint64_t)buf;
  register uint64_t x5 __asm__("x5") = (uint64_t)buf_size;
  register uint64_t x16 __asm__("x16") = 502ULL;  // B_necp_client_action
  __asm__ volatile(
      "svc #0x80\n\t"
      "b.cc 1f\n\t"
      "mov x0, #-1\n\t"
      "1:\n\t"
      : "+r"(x0), "+r"(x1)
      : "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x16)
      : "memory", "cc");
  return (long)x0;
}

static int read_wan_lease(struct Lease* out, int* out_is_en1) {
  memset(out, 0, sizeof *out);
  *out_is_en1 = 0;

  // Query CTL_NET (4), PF_ROUTE (17), 0, AF_INET (2), NET_RT_DUMP (1), 0 to
  // find which interface (en0=4 or en1=5) currently holds the default route.
  uint16_t route_idx = 0;
  uint32_t route_gw = 0;
  int mib[6] = {4, 17, 0, 2, 1, 0};
  uint8_t table[512];
  size_t size = sizeof table;
  if (sys_sysctl_read(mib, 6, table, &size) == 0 && size >= sizeof(struct RouteMessage)) {
    for (size_t off = 0; off + sizeof(struct RouteMessage) <= size;) {
      const struct RouteMessage* rtm = (const struct RouteMessage*)(table + off);
      if (rtm->msglen < sizeof(struct RouteMessage) || off + rtm->msglen > size) break;
      const uint8_t* end = table + off + rtm->msglen;
      const uint8_t* found[8] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
      const uint8_t* sa = table + off + sizeof(struct RouteMessage);
      for (int bit = 0; bit < 8 && sa + 2 <= end; ++bit) {
        if (!(rtm->addrs & (1 << bit))) continue;
        size_t sa_len = sa[0];
        size_t step = sa_len ? ((sa_len + 3u) & ~(size_t)3u) : 4u;
        if (sa + step > end) break;
        found[bit] = sa;
        sa += step;
      }
      const uint8_t* dst = found[0];
      const uint8_t* gw = found[1];
      if ((rtm->index == 4 || (g_sc.has_en1 && rtm->index == 5)) &&
          dst && dst[0] >= 8 && dst[1] == 2) {
        uint32_t dst_ip = 0;
        memcpy(&dst_ip, dst + 4, 4);
        if (dst_ip == 0) {
          route_idx = rtm->index;
          if (gw && gw[0] >= 8 && gw[1] == 2) memcpy(&route_gw, gw + 4, 4);
          break;
        }
      }
      off += rtm->msglen;
    }
  }

  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return -1;
  int got = 0;
  if (route_idx == 5 && g_sc.has_en1 && read_if_ipv4(fd, "en1", &out->addr_be, &out->mask_be)) {
    *out_is_en1 = 1;
    out->router_be = route_gw;
    got = 1;
  } else if (route_idx == 4 && read_if_ipv4(fd, "en0", &out->addr_be, &out->mask_be)) {
    *out_is_en1 = 0;
    out->router_be = route_gw;
    got = 1;
  } else if (g_sc.has_en1 && read_if_ipv4(fd, "en1", &out->addr_be, &out->mask_be)) {
    *out_is_en1 = 1;
    got = 1;
  } else if (read_if_ipv4(fd, "en0", &out->addr_be, &out->mask_be)) {
    *out_is_en1 = 0;
    got = 1;
  }
  close(fd);
  return got;
}

static void format_ipv4(uint32_t ip_be, char out[16]) {
  const uint8_t* b = (const uint8_t*)&ip_be;
  snprintf(out, 16, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

static void read_host_dns4(struct DnsServers* out) {
  memset(out, 0, sizeof *out);
  uint32_t raw[4] = {0, 0, 0, 0};
  size_t len = sizeof raw;
  if (sysctlbyname("net.idroid.dns4", raw, &len, NULL, 0) != 0) return;
  size_t total = len / sizeof(uint32_t);
  for (size_t i = 0; i < total && out->count < 2; ++i) {
    const uint8_t* b = (const uint8_t*)&raw[i];
    if (raw[i] == 0 || b[0] == 127) continue;
    out->addrs[out->count++] = raw[i];
  }
}

static void sync_wan_service(void);

static void sc_changed_cb(void* store, void* changed_keys, void* info) {
  (void)store;
  (void)changed_keys;
  (void)info;
  sync_wan_service();
}

static void reset_store(void) {
  if (g_sc.store) {
    g_sc.cfrel(g_sc.store);
    g_sc.store = NULL;
  }
  g_sc.store_ready = 0;
  g_sc.have_state = -1;
  g_sc.active_is_en1 = -1;
  memset(&g_sc.last_dns, 0, sizeof g_sc.last_dns);
  g_sc.last_ext_ok = 0;
}

static int ensure_store(void) {
  if (!g_sc.libs_ready) return 0;
  if (g_sc.store && g_sc.store_ready) return 1;
  if (!g_sc.store) {
    g_sc.store = g_sc.sc_create(NULL, g_sc.store_name, sc_changed_cb, NULL);
    if (!g_sc.store) return 0;
  }
  const void* watch[4];
  long n = 0;
  watch[n++] = g_sc.en0_svc_ipv4_key;
  watch[n++] = g_sc.en0_svc_dns_key;
  if (g_sc.has_en1 && g_sc.en1_svc_ipv4_key && g_sc.en1_svc_dns_key) {
    watch[n++] = g_sc.en1_svc_ipv4_key;
    watch[n++] = g_sc.en1_svc_dns_key;
  }
  void* watch_arr = g_sc.cfarr(NULL, watch, n, g_sc.arr_cbs);
  if (watch_arr) {
    (void)g_sc.sc_notify(g_sc.store, watch_arr, NULL);
    g_sc.cfrel(watch_arr);
  }
  (void)g_sc.sc_queue(g_sc.store, g_sc.queue);
  g_sc.store_ready = 1;
  return 1;
}

static int store_has_dict(void* key) {
  if (!key) return 1;
  void* val = g_sc.sc_copy(g_sc.store, key);
  if (!val) return 0;
  int ok = (CFGetTypeID((CFTypeRef)val) == CFDictionaryGetTypeID()) ? 1 : 0;
  g_sc.cfrel(val);
  return ok;
}

static int dns_dict_matches(void* dict, const struct DnsServers* dns) {
  if (!dict || !dns) return 0;
  if (CFGetTypeID((CFTypeRef)dict) != CFDictionaryGetTypeID()) return 0;
  const void* arr = g_sc.cfdict_get(dict, g_sc.servers_key);
  long want_n = (long)dns->count + 1;
  if (!arr || CFGetTypeID((CFTypeRef)arr) != CFArrayGetTypeID() ||
      g_sc.cfarr_count((void*)arr) != want_n) return 0;
  if (!g_sc.cfarr_val || !g_sc.cfequal || !g_sc.loopback_str) return 0;
  for (size_t i = 0; i < dns->count; ++i) {
    const void* entry = g_sc.cfarr_val((void*)arr, (long)i);
    if (!entry || CFGetTypeID((CFTypeRef)entry) != CFStringGetTypeID()) return 0;
    char ip_str[16];
    format_ipv4(dns->addrs[i], ip_str);
    void* want = g_sc.cfstr(NULL, ip_str, 0x08000100u);
    if (!want) return 0;
    int ok = g_sc.cfequal(entry, want) ? 1 : 0;
    g_sc.cfrel(want);
    if (!ok) return 0;
  }
  const void* last = g_sc.cfarr_val((void*)arr, want_n - 1);
  if (!last || CFGetTypeID((CFTypeRef)last) != CFStringGetTypeID()) return 0;
  return g_sc.cfequal(last, g_sc.loopback_str) ? 1 : 0;
}

static int service_still_published(int is_en1, const struct DnsServers* dns, int has_en0) {
  void* svc_dns_key = is_en1 ? g_sc.en1_svc_dns_key : g_sc.en0_svc_dns_key;
  void* svc_ipv4_key = is_en1 ? g_sc.en1_svc_ipv4_key : g_sc.en0_svc_ipv4_key;
  void* if_ipv4_key = is_en1 ? g_sc.en1_if_ipv4_key : g_sc.en0_if_ipv4_key;

  void* sdns = g_sc.sc_copy(g_sc.store, svc_dns_key);
  if (!sdns) return 0;
  int ok = dns_dict_matches(sdns, dns);
  g_sc.cfrel(sdns);
  if (!ok) return 0;

  if (!store_has_dict(svc_ipv4_key)) return 0;
  if (!store_has_dict(if_ipv4_key)) return 0;
  if (is_en1 && g_sc.has_en1 && has_en0) {
    if (!store_has_dict(g_sc.en0_svc_ipv4_key)) return 0;
    if (!store_has_dict(g_sc.en0_if_ipv4_key)) return 0;
  }

  return 1;
}

static void ensure_en1_setup_and_link(void) {
  if (!g_sc.has_en1 || !g_sc.en1_setup_if_key) return;
  const uint32_t kUtf8 = 0x08000100u;
  void* existing = g_sc.sc_copy(g_sc.store, g_sc.en1_setup_if_key);
  if (existing) {
    g_sc.cfrel(existing);
  } else {
    void* k_dev = g_sc.cfstr(NULL, "DeviceName", kUtf8);
    void* k_hw = g_sc.cfstr(NULL, "Hardware", kUtf8);
    void* k_tp = g_sc.cfstr(NULL, "Type", kUtf8);
    void* k_un = g_sc.cfstr(NULL, "UserDefinedName", kUtf8);
    void* v_dev = g_sc.cfstr(NULL, "en1", kUtf8);
    void* v_eth = g_sc.cfstr(NULL, "Ethernet", kUtf8);
    if (k_dev && k_hw && k_tp && k_un && v_dev && v_eth) {
      const void* ik[4] = {k_dev, k_hw, k_tp, k_un};
      const void* iv[4] = {v_dev, v_eth, v_eth, v_eth};
      void* if_dict = g_sc.cfdict(NULL, ik, iv, 4, g_sc.dict_kcbs, g_sc.dict_vcbs);
      if (if_dict) {
        const void* sk[1] = {g_sc.en1_setup_if_key};
        const void* sv[1] = {if_dict};
        void* wrap = g_sc.cfdict(NULL, sk, sv, 1, g_sc.dict_kcbs, g_sc.dict_vcbs);
        if (wrap) {
          (void)g_sc.sc_set_mult(g_sc.store, wrap, NULL, NULL);
          g_sc.cfrel(wrap);
        }
        g_sc.cfrel(if_dict);
      }
    }
    if (k_dev) g_sc.cfrel(k_dev);
    if (k_hw) g_sc.cfrel(k_hw);
    if (k_tp) g_sc.cfrel(k_tp);
    if (k_un) g_sc.cfrel(k_un);
    if (v_dev) g_sc.cfrel(v_dev);
    if (v_eth) g_sc.cfrel(v_eth);
  }

  if (g_sc.en1_if_link_key && g_sc.cf_true) {
    void* cur_lk = g_sc.sc_copy(g_sc.store, g_sc.en1_if_link_key);
    if (cur_lk) {
      g_sc.cfrel(cur_lk);
    } else {
      void* k_act = g_sc.cfstr(NULL, "Active", kUtf8);
      if (k_act) {
        const void* lk[1] = {k_act};
        const void* lv[1] = {g_sc.cf_true};
        void* ldict = g_sc.cfdict(NULL, lk, lv, 1, g_sc.dict_kcbs, g_sc.dict_vcbs);
        if (ldict) {
          const void* mk[1] = {g_sc.en1_if_link_key};
          const void* mv[1] = {ldict};
          void* wrap = g_sc.cfdict(NULL, mk, mv, 1, g_sc.dict_kcbs, g_sc.dict_vcbs);
          if (wrap) {
            (void)g_sc.sc_set_mult(g_sc.store, wrap, NULL, NULL);
            g_sc.cfrel(wrap);
          }
          g_sc.cfrel(ldict);
        }
        g_sc.cfrel(k_act);
      }
    }
  }
}

#if !defined(IDROID_DNS_MAC)

#define PROXY_KEY "State:/Network/Global/Proxies"

enum ProxyReadStatus {
  kProxyReadError = -1,
  kProxyReadDisabled = 0,
  kProxyReadEnabled = 1,
};

static bool cf_truthy(CFDictionaryRef dict, CFStringRef key) {
  CFTypeRef value = CFDictionaryGetValue(dict, key);
  if (!value) return false;
  if (CFGetTypeID(value) == CFBooleanGetTypeID()) return CFBooleanGetValue((CFBooleanRef)value);
  if (CFGetTypeID(value) == CFNumberGetTypeID()) {
    int n = 0;
    return CFNumberGetValue((CFNumberRef)value, kCFNumberIntType, &n) && n != 0;
  }
  return false;
}

static bool proxy_enabled(CFDictionaryRef proxies) {
  if (!proxies || CFGetTypeID(proxies) != CFDictionaryGetTypeID()) return false;
  return cf_truthy(proxies, CFSTR("HTTPEnable")) || cf_truthy(proxies, CFSTR("HTTPSEnable")) ||
         cf_truthy(proxies, CFSTR("SOCKSEnable")) || cf_truthy(proxies, CFSTR("ProxyAutoConfigEnable")) ||
         cf_truthy(proxies, CFSTR("ProxyAutoDiscoveryEnable"));
}

// The real en0 service in ServiceOrder. Settings writes proxy changes there;
// dev.idroid.en0 is only the synthetic service idroid-dns publishes. Skip missing
// or non-en0 services so a cellular/other service ahead of Wi-Fi cannot be chosen.
// An invalid service order is a read error. Only a valid search can disable the proxy.
static enum ProxyReadStatus preferences_proxies(CFDictionaryRef doc, CFDictionaryRef* out) {
  CFDictionaryRef services = CFDictionaryGetValue(doc, CFSTR("NetworkServices"));
  if (!services || CFGetTypeID(services) != CFDictionaryGetTypeID()) return kProxyReadError;
  CFStringRef cur_set = CFDictionaryGetValue(doc, CFSTR("CurrentSet"));
  if (!cur_set || CFGetTypeID(cur_set) != CFStringGetTypeID()) return kProxyReadError;
  CFStringRef prefix = CFSTR("/Sets/");
  CFIndex start = CFStringGetLength(prefix), length = CFStringGetLength(cur_set);
  if (!CFStringHasPrefix(cur_set, prefix) || start == length) return kProxyReadError;
  CFStringRef set_id = CFStringCreateWithSubstring(NULL, cur_set, CFRangeMake(start, length - start));
  if (!set_id) return kProxyReadError;
  CFDictionaryRef sets = CFDictionaryGetValue(doc, CFSTR("Sets"));
  CFDictionaryRef set = sets && CFGetTypeID(sets) == CFDictionaryGetTypeID()
                            ? CFDictionaryGetValue(sets, set_id) : NULL;
  CFRelease(set_id);
  if (!set || CFGetTypeID(set) != CFDictionaryGetTypeID()) return kProxyReadError;
  CFDictionaryRef network = CFDictionaryGetValue(set, CFSTR("Network"));
  CFDictionaryRef global = network && CFGetTypeID(network) == CFDictionaryGetTypeID()
                               ? CFDictionaryGetValue(network, CFSTR("Global")) : NULL;
  CFDictionaryRef ipv4 = global && CFGetTypeID(global) == CFDictionaryGetTypeID()
                             ? CFDictionaryGetValue(global, CFSTR("IPv4")) : NULL;
  CFArrayRef order = ipv4 && CFGetTypeID(ipv4) == CFDictionaryGetTypeID()
                         ? CFDictionaryGetValue(ipv4, CFSTR("ServiceOrder")) : NULL;
  if (!order || CFGetTypeID(order) != CFArrayGetTypeID()) return kProxyReadError;
  for (CFIndex i = 0; i < CFArrayGetCount(order); ++i) {
    CFStringRef id = CFArrayGetValueAtIndex(order, i);
    if (!id || CFGetTypeID(id) != CFStringGetTypeID()) return kProxyReadError;
    if (CFEqual(id, CFSTR("dev.idroid.en0")) || CFEqual(id, CFSTR("dev.idroid.en1"))) continue;
    CFDictionaryRef service = CFDictionaryGetValue(services, id);
    if (!service) continue;
    if (CFGetTypeID(service) != CFDictionaryGetTypeID()) return kProxyReadError;
    CFDictionaryRef iface = CFDictionaryGetValue(service, CFSTR("Interface"));
    if (!iface) continue;
    if (CFGetTypeID(iface) != CFDictionaryGetTypeID()) return kProxyReadError;
    CFStringRef device = CFDictionaryGetValue(iface, CFSTR("DeviceName"));
    if (!device) continue;
    if (CFGetTypeID(device) != CFStringGetTypeID()) return kProxyReadError;
    if (!CFEqual(device, CFSTR("en0"))) continue;
    CFDictionaryRef proxies = CFDictionaryGetValue(service, CFSTR("Proxies"));
    if (proxies && CFGetTypeID(proxies) != CFDictionaryGetTypeID()) return kProxyReadError;
    if (!proxy_enabled(proxies)) return kProxyReadDisabled;
    *out = (CFDictionaryRef)CFRetain(proxies);
    return kProxyReadEnabled;
  }
  return kProxyReadDisabled;
}

// Reads the real en0 service's Proxies from preferences.plist. A disabled proxy
// dictionary (Settings leaves one with no HTTPEnable/HTTPSEnable) is kProxyReadDisabled.
// A failed open, parse or malformed preferences is kProxyReadError: the caller keeps the
// existing store value until a later refresh succeeds.
static enum ProxyReadStatus read_preferences_proxies(CFDictionaryRef* out) {
  *out = NULL;
  CFURLRef url = CFURLCreateWithFileSystemPath(
      NULL, CFSTR("/private/var/preferences/SystemConfiguration/preferences.plist"),
      kCFURLPOSIXPathStyle, false);
  if (!url) return kProxyReadError;
  CFReadStreamRef stream = CFReadStreamCreateWithFile(NULL, url);
  CFRelease(url);
  if (!stream) return kProxyReadError;
  if (!CFReadStreamOpen(stream)) {
    CFRelease(stream);
    return kProxyReadError;
  }
  CFPropertyListRef plist = CFPropertyListCreateWithStream(NULL, stream, 0, kCFPropertyListImmutable, NULL, NULL);
  CFReadStreamClose(stream);
  CFRelease(stream);
  if (!plist) return kProxyReadError;
  enum ProxyReadStatus status = CFGetTypeID(plist) == CFDictionaryGetTypeID()
                                    ? preferences_proxies((CFDictionaryRef)plist, out)
                                    : kProxyReadError;
  CFRelease(plist);
  return status;
}

// Builds State:/Network/Global/Proxies as CFNetwork expects it: the flat proxy dictionary
// plus __SCOPED__/en0 for the only network interface iDroid exposes.
static CFDictionaryRef global_proxy_dictionary(CFDictionaryRef proxies) {
  if (!proxies) return NULL;
  CFMutableDictionaryRef flat = CFDictionaryCreateMutableCopy(NULL, 0, proxies);
  if (!flat) return NULL;
  CFDictionaryRemoveValue(flat, CFSTR("__SCOPED__"));
  CFMutableDictionaryRef scoped = CFDictionaryCreateMutable(
      NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
  if (!scoped) {
    CFRelease(flat);
    return NULL;
  }
  CFDictionarySetValue(scoped, CFSTR("en0"), flat);
  CFMutableDictionaryRef global = CFDictionaryCreateMutableCopy(NULL, 0, flat);
  if (global) CFDictionarySetValue(global, CFSTR("__SCOPED__"), scoped);
  CFRelease(scoped);
  CFRelease(flat);
  return global;
}

static int publish_proxy(void* store) {
  if (!store || !g_sc.sc_copy || !g_sc.sc_set_mult || !g_sc.proxy_key) return 0;
  CFDictionaryRef proxies = NULL;
  enum ProxyReadStatus status = read_preferences_proxies(&proxies);
  if (status == kProxyReadError) {
    fprintf(stderr, "idroid-dns: cannot read proxy preferences; keeping existing proxy\n");
    return 0;
  }
  if (status == kProxyReadDisabled) {
    void* existing = g_sc.sc_copy(store, g_sc.proxy_key);
    if (!existing) return 1;
    g_sc.cfrel(existing);
    const void* keys[] = {g_sc.proxy_key};
    void* gone = g_sc.cfarr(NULL, keys, 1, g_sc.arr_cbs);
    if (!gone) return 0;
    int done = g_sc.sc_set_mult(store, NULL, gone, NULL) ? 1 : 0;
    g_sc.cfrel(gone);
    if (done) notify_post("com.apple.system.config.proxy_change");
    if (!done) fprintf(stderr, "idroid-dns: cannot remove global proxies\n");
    return done;
  }
  CFDictionaryRef global = global_proxy_dictionary(proxies);
  CFRelease(proxies);
  if (!global) {
    fprintf(stderr, "idroid-dns: cannot build global proxy dictionary; keeping existing proxy\n");
    return 0;
  }
  void* existing = g_sc.sc_copy(store, g_sc.proxy_key);
  if (existing && g_sc.cfequal && g_sc.cfequal(existing, global)) {
    g_sc.cfrel(existing);
    CFRelease(global);
    return 1;
  }
  if (existing) g_sc.cfrel(existing);
  const void* keys[] = {g_sc.proxy_key};
  const void* values[] = {global};
  void* dict = g_sc.cfdict(NULL, keys, values, 1, g_sc.dict_kcbs, g_sc.dict_vcbs);
  int done = 0;
  if (dict) {
    done = g_sc.sc_set_mult(store, dict, NULL, NULL) ? 1 : 0;
    g_sc.cfrel(dict);
  }
  CFRelease(global);
  if (done) notify_post("com.apple.system.config.proxy_change");
  if (!done) fprintf(stderr, "idroid-dns: cannot publish global proxies\n");
  return done;
}

#endif

static void* build_ipv4_dict(uint32_t addr_be, uint32_t mask_be, uint32_t router_be, void* if_name_val) {
  const uint32_t kUtf8 = 0x08000100u;
  char ip_str[16], mask_str[16], gw_str[16];
  format_ipv4(addr_be, ip_str);
  format_ipv4(mask_be, mask_str);
  format_ipv4(router_be, gw_str);

  void* ipv4_dict = NULL;
  void* s_ip = g_sc.cfstr(NULL, ip_str, kUtf8);
  void* s_mask = g_sc.cfstr(NULL, mask_str, kUtf8);
  void* s_gw = g_sc.cfstr(NULL, gw_str, kUtf8);
  void* k_addr = g_sc.cfstr(NULL, "Addresses", kUtf8);
  void* k_mask = g_sc.cfstr(NULL, "SubnetMasks", kUtf8);
  void* k_if = g_sc.cfstr(NULL, "InterfaceName", kUtf8);
  void* k_gw = g_sc.cfstr(NULL, "Router", kUtf8);
  if (s_ip && s_mask && s_gw && if_name_val && k_addr && k_mask && k_if && k_gw) {
    const void* ip_el[1] = {s_ip};
    const void* mk_el[1] = {s_mask};
    void* a_ip = g_sc.cfarr(NULL, ip_el, 1, g_sc.arr_cbs);
    void* a_mk = g_sc.cfarr(NULL, mk_el, 1, g_sc.arr_cbs);
    if (a_ip && a_mk) {
      const void* ik[4] = {k_addr, k_mask, k_if, k_gw};
      const void* iv[4] = {a_ip, a_mk, if_name_val, s_gw};
      ipv4_dict = g_sc.cfdict(NULL, ik, iv, router_be != 0 ? 4 : 3,
                              g_sc.dict_kcbs, g_sc.dict_vcbs);
    }
    if (a_ip) g_sc.cfrel(a_ip);
    if (a_mk) g_sc.cfrel(a_mk);
  }
  if (s_ip) g_sc.cfrel(s_ip);
  if (s_mask) g_sc.cfrel(s_mask);
  if (s_gw) g_sc.cfrel(s_gw);
  if (k_addr) g_sc.cfrel(k_addr);
  if (k_mask) g_sc.cfrel(k_mask);
  if (k_if) g_sc.cfrel(k_if);
  if (k_gw) g_sc.cfrel(k_gw);
  return ipv4_dict;
}

static void sync_wan_service(void) {
  if (!ensure_store() || !g_sc.sc_set_mult) return;
#if !defined(IDROID_DNS_MAC)
  // Proxy publication is independent of IPv4/DNS publication and lease state.
  // A rejected proxy write must not prevent resolver registration; the next tick retries it.
  (void)publish_proxy(g_sc.store);
#endif
  const uint32_t kUtf8 = 0x08000100u;

  struct Lease now;
  int is_en1 = 0;
  int up = read_wan_lease(&now, &is_en1);
  if (up < 0) return;

  if (up == 0) {
    if (g_sc.have_state == 0) return;
    const void* gone_svc[5];
    long gn = 0;
    gone_svc[gn++] = g_sc.en0_svc_ipv4_key;
    gone_svc[gn++] = g_sc.en0_svc_dns_key;
    if (g_sc.has_en1) {
      if (g_sc.en1_svc_ipv4_key) gone_svc[gn++] = g_sc.en1_svc_ipv4_key;
      if (g_sc.en1_svc_dns_key) gone_svc[gn++] = g_sc.en1_svc_dns_key;
      if (g_sc.en1_if_link_key) gone_svc[gn++] = g_sc.en1_if_link_key;
    }
    void* gone = g_sc.cfarr(NULL, gone_svc, gn, g_sc.arr_cbs);
    if (gone) {
      int ok = g_sc.sc_set_mult(g_sc.store, NULL, gone, NULL) ? 1 : 0;
      g_sc.cfrel(gone);
      if (ok) {
        g_sc.have_state = 0;
        g_sc.active_is_en1 = -1;
        memset(&g_sc.last, 0, sizeof g_sc.last);
        memset(&g_sc.last_dns, 0, sizeof g_sc.last_dns);
        g_sc.last_has_en0 = 0;
        g_sc.last_en0_addr = 0;
        g_sc.last_en0_mask = 0;
      } else {
        reset_store();
        return;
      }
    }
    const void* gone_ext[4];
    long en = 0;
    if (g_sc.en0_if_ipv4_key) gone_ext[en++] = g_sc.en0_if_ipv4_key;
    if (g_sc.has_en1 && g_sc.en1_if_ipv4_key) gone_ext[en++] = g_sc.en1_if_ipv4_key;
    if (en > 0) {
      void* ext_arr = g_sc.cfarr(NULL, gone_ext, en, g_sc.arr_cbs);
      if (ext_arr) {
        (void)g_sc.sc_set_mult(g_sc.store, NULL, ext_arr, NULL);
        g_sc.cfrel(ext_arr);
      }
    }
    return;
  }

  struct DnsServers dns;
  read_host_dns4(&dns);
  if (is_en1) ensure_en1_setup_and_link();

  // Read secondary en0 lease before deciding whether to skip publication so
  // joining, renewing or leaving an offline AP updates en0 even when en1 is stable.
  int has_en0 = 0;
  uint32_t en0_addr = 0, en0_mask = 0;
  if (is_en1 && g_sc.has_en1) {
    int ifd = socket(AF_INET, SOCK_DGRAM, 0);
    if (ifd >= 0) {
      if (read_if_ipv4(ifd, "en0", &en0_addr, &en0_mask)) {
        has_en0 = 1;
      }
      close(ifd);
    }
  }

  if (g_sc.have_state == 1 &&
      g_sc.active_is_en1 == is_en1 &&
      memcmp(&now, &g_sc.last, sizeof now) == 0 &&
      memcmp(&dns, &g_sc.last_dns, sizeof dns) == 0 &&
      has_en0 == g_sc.last_has_en0 &&
      en0_addr == g_sc.last_en0_addr &&
      en0_mask == g_sc.last_en0_mask &&
      g_sc.last_ext_ok == 1 &&
      service_still_published(is_en1, &dns, has_en0)) {
    return;
  }

  char ip_str[16], mask_str[16], gw_str[16];
  format_ipv4(now.addr_be, ip_str);
  format_ipv4(now.mask_be, mask_str);
  format_ipv4(now.router_be, gw_str);

  void* s_dns[2] = {NULL, NULL};
  const void* srv_el[3];
  long srv_n = 0;
  for (size_t i = 0; i < dns.count && i < 2; ++i) {
    char dip[16];
    format_ipv4(dns.addrs[i], dip);
    s_dns[i] = g_sc.cfstr(NULL, dip, kUtf8);
    if (s_dns[i]) srv_el[srv_n++] = s_dns[i];
  }
  void* s_lo = g_sc.cfstr(NULL, "127.0.0.1", kUtf8);
  if (s_lo) srv_el[srv_n++] = s_lo;
  void* srv_arr = srv_n > 0 ? g_sc.cfarr(NULL, srv_el, srv_n, g_sc.arr_cbs) : NULL;

  void* dns_dict = NULL;
  void* supp_key = NULL;
  void* root_dom = NULL;
  void* dom_arr = NULL;
  if (srv_arr) {
    if (now.router_be != 0) {
      const void* dk[1] = {g_sc.servers_key};
      const void* dv[1] = {srv_arr};
      dns_dict = g_sc.cfdict(NULL, dk, dv, 1, g_sc.dict_kcbs, g_sc.dict_vcbs);
    } else {
      supp_key = g_sc.cfstr(NULL, "SupplementalMatchDomains", kUtf8);
      root_dom = g_sc.cfstr(NULL, "", kUtf8);
      if (supp_key && root_dom) {
        const void* dom_vals[1] = {root_dom};
        dom_arr = g_sc.cfarr(NULL, dom_vals, 1, g_sc.arr_cbs);
        if (dom_arr) {
          const void* dk[2] = {g_sc.servers_key, supp_key};
          const void* dv[2] = {srv_arr, dom_arr};
          dns_dict = g_sc.cfdict(NULL, dk, dv, 2, g_sc.dict_kcbs, g_sc.dict_vcbs);
        }
      }
    }
  }

  void* if_name_val = is_en1 ? g_sc.en1_name_str : g_sc.en0_name_str;
  // Synthesize an on-subnet router strictly in the guest service publisher if configd
  // requires one for en1 while keeping kernel routing tables honest.
  uint32_t pub_mask = now.mask_be;
  uint32_t pub_router = now.router_be;
  if (is_en1 && pub_router == 0 && now.addr_be != 0) {
    uint32_t a = ntohl(now.addr_be);
    uint32_t m = ntohl(pub_mask);
    if (m == 0 || m >= 0xfffffffeu) {
      pub_mask = htonl(0xfffffffcu);
      m = 0xfffffffcu;
    }
    uint32_t net = a & m;
    uint32_t cand = net + 1;
    if (cand == a) cand = net + 2;
    if ((cand & m) == net && cand != (net | ~m)) pub_router = htonl(cand);
  }
  void* ipv4_dict = build_ipv4_dict(now.addr_be, pub_mask, pub_router, if_name_val);

  // When en1 holds the default route, keep en0's own IPv4 service state published
  // (without a Router key) whenever en0 still has an IPv4 address so wifid/Settings
  // does not report en0 as missing its IPv4 configuration.
  void* en0_ipv4_dict = has_en0 ? build_ipv4_dict(en0_addr, en0_mask, 0, g_sc.en0_name_str) : NULL;

  // Publish only the service and interface keys owned by dev.idroid.{en0,en1}.
  (void)if_name_val;
  if (ipv4_dict && dns_dict) {
    void* active_svc_ipv4 = is_en1 ? g_sc.en1_svc_ipv4_key : g_sc.en0_svc_ipv4_key;
    void* active_svc_dns = is_en1 ? g_sc.en1_svc_dns_key : g_sc.en0_svc_dns_key;
    void* active_if_ipv4 = is_en1 ? g_sc.en1_if_ipv4_key : g_sc.en0_if_ipv4_key;

    // Step 1: Atomically publish core per-service keys and remove inactive service keys
    // first so service registration never fails even under restricted store ACLs.
    const void* svc_keys[3];
    const void* svc_vals[3];
    long sn = 0;
    svc_keys[sn] = active_svc_ipv4; svc_vals[sn] = ipv4_dict; sn++;
    svc_keys[sn] = active_svc_dns; svc_vals[sn] = dns_dict; sn++;
    if (is_en1 && en0_ipv4_dict && g_sc.en0_svc_ipv4_key) {
      svc_keys[sn] = g_sc.en0_svc_ipv4_key; svc_vals[sn] = en0_ipv4_dict; sn++;
    }
    void* remove_svc = NULL;
    if (g_sc.has_en1) {
      const void* rm_svc[3];
      long rn = 0;
      if (is_en1) {
        if (!en0_ipv4_dict && g_sc.en0_svc_ipv4_key) rm_svc[rn++] = g_sc.en0_svc_ipv4_key;
        rm_svc[rn++] = g_sc.en0_svc_dns_key;
      } else {
        if (g_sc.en1_svc_ipv4_key) rm_svc[rn++] = g_sc.en1_svc_ipv4_key;
        if (g_sc.en1_svc_dns_key) rm_svc[rn++] = g_sc.en1_svc_dns_key;
        if (g_sc.en1_if_link_key) rm_svc[rn++] = g_sc.en1_if_link_key;
      }
      if (rn > 0) remove_svc = g_sc.cfarr(NULL, rm_svc, rn, g_sc.arr_cbs);
    }

    int svc_ok = 0;
    void* svc_dict = g_sc.cfdict(NULL, svc_keys, svc_vals, sn,
                                 g_sc.dict_kcbs, g_sc.dict_vcbs);
    if (svc_dict) {
      svc_ok = g_sc.sc_set_mult(g_sc.store, svc_dict, remove_svc, NULL) ? 1 : 0;
      g_sc.cfrel(svc_dict);
    }
    if (remove_svc) g_sc.cfrel(remove_svc);

    if (!svc_ok) {
      reset_store();
    } else {
      g_sc.have_state = 1;
      g_sc.active_is_en1 = is_en1;
      g_sc.last = now;
      g_sc.last_dns = dns;
      g_sc.last_has_en0 = has_en0;
      g_sc.last_en0_addr = en0_addr;
      g_sc.last_en0_mask = en0_mask;

      // Step 2: Publish Interface/<if>/IPv4 independently. Keep en0's IPv4 key
      // in sync while en1 holds the default route, and remove it on address loss.
      const void* ext_keys[2];
      const void* ext_vals[2];
      long en = 0;
      if (active_if_ipv4) {
        ext_keys[en] = active_if_ipv4; ext_vals[en] = ipv4_dict; en++;
      }
      if (is_en1 && en0_ipv4_dict && g_sc.en0_if_ipv4_key) {
        ext_keys[en] = g_sc.en0_if_ipv4_key; ext_vals[en] = en0_ipv4_dict; en++;
      }
      void* remove_ext = NULL;
      void* stale_if = NULL;
      if (!is_en1 && g_sc.has_en1) {
        stale_if = g_sc.en1_if_ipv4_key;
      } else if (is_en1 && !has_en0 && g_sc.en0_if_ipv4_key) {
        stale_if = g_sc.en0_if_ipv4_key;
      }
      if (stale_if) {
        const void* rm_if[1] = {stale_if};
        remove_ext = g_sc.cfarr(NULL, rm_if, 1, g_sc.arr_cbs);
      }
      g_sc.last_ext_ok = 1;
      if (en > 0 || remove_ext) {
        void* ext_dict = en > 0 ? g_sc.cfdict(NULL, ext_keys, ext_vals, en,
                                              g_sc.dict_kcbs, g_sc.dict_vcbs) : NULL;
        if (ext_dict || remove_ext) {
          g_sc.last_ext_ok = g_sc.sc_set_mult(g_sc.store, ext_dict, remove_ext, NULL) ? 1 : 0;
        } else {
          g_sc.last_ext_ok = 0;
        }
        if (ext_dict) g_sc.cfrel(ext_dict);
      }
      if (remove_ext) g_sc.cfrel(remove_ext);
    }
  }

  if (en0_ipv4_dict) g_sc.cfrel(en0_ipv4_dict);
  if (ipv4_dict) g_sc.cfrel(ipv4_dict);
  if (dns_dict) g_sc.cfrel(dns_dict);
  if (dom_arr) g_sc.cfrel(dom_arr);
  if (supp_key) g_sc.cfrel(supp_key);
  if (root_dom) g_sc.cfrel(root_dom);
  if (srv_arr) g_sc.cfrel(srv_arr);
  if (s_lo) g_sc.cfrel(s_lo);
  for (int i = 0; i < 2; ++i) {
    if (s_dns[i]) g_sc.cfrel(s_dns[i]);
  }
}

static void start_necp_watcher(void) {
  int necp_fd = sys_necp_open();
  if (necp_fd < 0) return;
  static uint8_t s_client_id[16];
  uint8_t dummy_param = 0;
  if (sys_necp_client_action(necp_fd, 1 /* NECP_CLIENT_ACTION_ADD */, s_client_id, sizeof s_client_id,
                             &dummy_param, 1) < 0) {
    close(necp_fd);
    return;
  }
  dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_READ, (uintptr_t)necp_fd, 0, g_sc.queue);
  if (!src) {
    close(necp_fd);
    return;
  }
  dispatch_source_set_event_handler(src, ^{
    uint8_t res_buf[128];
    while (sys_necp_client_action(necp_fd, 16 /* COPY_UPDATED_RESULT */, s_client_id, sizeof s_client_id,
                                  res_buf, sizeof res_buf) > 0) {
    }
    sync_wan_service();
  });
  dispatch_resume(src);
}

static void start_service_publisher(void) {
  g_sc.queue = dispatch_queue_create("dev.idroid.dns.service", NULL);
  dispatch_async(g_sc.queue, ^{
    void* h_cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
    void* h_sc = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/SystemConfiguration", RTLD_LAZY);
    if (!h_cf || !h_sc) return;

    g_sc.cfstr = (fn_cfstr_create_t)dlsym(h_cf, "CFStringCreateWithCString");
    g_sc.cfarr = (fn_cfarr_create_t)dlsym(h_cf, "CFArrayCreate");
    g_sc.cfdict = (fn_cfdict_create_t)dlsym(h_cf, "CFDictionaryCreate");
    g_sc.arr_cbs = dlsym(h_cf, "kCFTypeArrayCallBacks");
    g_sc.dict_kcbs = dlsym(h_cf, "kCFTypeDictionaryKeyCallBacks");
    g_sc.dict_vcbs = dlsym(h_cf, "kCFTypeDictionaryValueCallBacks");
    g_sc.cfarr_count = (fn_cfarr_count_t)dlsym(h_cf, "CFArrayGetCount");
    g_sc.cfarr_val = (fn_cfarr_val_t)dlsym(h_cf, "CFArrayGetValueAtIndex");
    g_sc.cfdict_get = (fn_cfdict_get_t)dlsym(h_cf, "CFDictionaryGetValue");
    g_sc.cfequal = (fn_cfequal_t)dlsym(h_cf, "CFEqual");
    g_sc.cfrel = (fn_cfrel_t)dlsym(h_cf, "CFRelease");
    const void** cf_true_ptr = (const void**)dlsym(h_cf, "kCFBooleanTrue");
    g_sc.cf_true = cf_true_ptr ? *cf_true_ptr : NULL;

    g_sc.sc_create = (fn_sc_create_t)dlsym(h_sc, "SCDynamicStoreCreate");
    g_sc.sc_copy = (fn_sc_copy_t)dlsym(h_sc, "SCDynamicStoreCopyValue");
    g_sc.sc_set_mult = (fn_sc_set_mult_t)dlsym(h_sc, "SCDynamicStoreSetMultiple");
    g_sc.sc_notify = (fn_sc_notify_keys_t)dlsym(h_sc, "SCDynamicStoreSetNotificationKeys");
    g_sc.sc_queue = (fn_sc_set_queue_t)dlsym(h_sc, "SCDynamicStoreSetDispatchQueue");

    if (!g_sc.cfstr || !g_sc.cfarr || !g_sc.cfdict || !g_sc.cfarr_count ||
        !g_sc.cfdict_get || !g_sc.cfrel || !g_sc.sc_create || !g_sc.sc_copy ||
        !g_sc.sc_set_mult || !g_sc.sc_notify || !g_sc.sc_queue) {
      return;
    }

    g_sc.has_en1 = detect_en1_present();

    const uint32_t kUtf8 = 0x08000100u;
    g_sc.store_name = g_sc.cfstr(NULL, "dev.idroid.dns", kUtf8);
    g_sc.en0_if_ipv4_key = g_sc.cfstr(NULL, "State:/Network/Interface/en0/IPv4", kUtf8);
    g_sc.en0_svc_ipv4_key = g_sc.cfstr(NULL, "State:/Network/Service/dev.idroid.en0/IPv4", kUtf8);
    g_sc.en0_svc_dns_key = g_sc.cfstr(NULL, "State:/Network/Service/dev.idroid.en0/DNS", kUtf8);
#if !defined(IDROID_DNS_MAC)
    g_sc.proxy_key = g_sc.cfstr(NULL, PROXY_KEY, kUtf8);
#endif
    if (g_sc.has_en1) {
      g_sc.en1_setup_if_key = g_sc.cfstr(NULL, "Setup:/Network/Service/dev.idroid.en1/Interface", kUtf8);
      g_sc.en1_if_link_key = g_sc.cfstr(NULL, "State:/Network/Interface/en1/Link", kUtf8);
      g_sc.en1_if_ipv4_key = g_sc.cfstr(NULL, "State:/Network/Interface/en1/IPv4", kUtf8);
      g_sc.en1_svc_ipv4_key = g_sc.cfstr(NULL, "State:/Network/Service/dev.idroid.en1/IPv4", kUtf8);
      g_sc.en1_svc_dns_key = g_sc.cfstr(NULL, "State:/Network/Service/dev.idroid.en1/DNS", kUtf8);
    }
    g_sc.servers_key = g_sc.cfstr(NULL, "ServerAddresses", kUtf8);
    g_sc.pif_key = g_sc.cfstr(NULL, "PrimaryInterface", kUtf8);
    g_sc.loopback_str = g_sc.cfstr(NULL, "127.0.0.1", kUtf8);
    g_sc.en0_name_str = g_sc.cfstr(NULL, "en0", kUtf8);
    g_sc.en1_name_str = g_sc.cfstr(NULL, "en1", kUtf8);
    g_sc.en0_svc_str = g_sc.cfstr(NULL, "dev.idroid.en0", kUtf8);
    g_sc.en1_svc_str = g_sc.cfstr(NULL, "dev.idroid.en1", kUtf8);

    if (!g_sc.store_name || !g_sc.en0_svc_ipv4_key || !g_sc.en0_svc_dns_key ||
        !g_sc.servers_key || !g_sc.en0_name_str ||
        (g_sc.has_en1 && (!g_sc.en1_svc_ipv4_key || !g_sc.en1_svc_dns_key || !g_sc.en1_name_str))) {
      return;
    }

    g_sc.have_state = -1;
    g_sc.active_is_en1 = -1;
    g_sc.libs_ready = 1;
    sync_wan_service();
    dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, g_sc.queue);
    if (timer) {
      dispatch_source_set_event_handler(timer, ^{
        sync_wan_service();
      });
      dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 30ULL * NSEC_PER_SEC),
                                30ULL * NSEC_PER_SEC, NSEC_PER_SEC);
      dispatch_resume(timer);
    }
    start_necp_watcher();
  });
}

static void publish_service(void) {
  start_service_publisher();
}
