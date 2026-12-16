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
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <xpc/xpc.h>

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

static void answer(xpc_connection_t peer, xpc_object_t request);
static int serve_queries(void);
static void publish_service(void);

int main(void) {
  // en0's service names this daemon's server, so only once the server is there.
  if (serve_queries()) publish_service();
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
  int global_published;
  struct Lease last;
  struct DnsServers last_dns;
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
  void* global_ipv4_key;
  void* global_dns_key;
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
  if (*mask_be == 0) *mask_be = bswap32_u(0xffffff00u);
  return 1;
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
  g_sc.global_published = 0;
  memset(&g_sc.last_dns, 0, sizeof g_sc.last_dns);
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

static int dns_dict_matches(void* dict, const struct DnsServers* dns) {
  if (!dict || !dns) return 0;
  const void* arr = g_sc.cfdict_get(dict, g_sc.servers_key);
  long want_n = (long)dns->count + 1;
  if (!arr || g_sc.cfarr_count((void*)arr) != want_n) return 0;
  if (!g_sc.cfarr_val || !g_sc.cfequal || !g_sc.loopback_str) return 1;
  const void* last = g_sc.cfarr_val((void*)arr, want_n - 1);
  if (!last || !g_sc.cfequal(last, g_sc.loopback_str)) return 0;
  if (dns->count > 0) {
    char ip_str[16];
    format_ipv4(dns->addrs[0], ip_str);
    void* want_first = g_sc.cfstr(NULL, ip_str, 0x08000100u);
    if (!want_first) return 0;
    const void* first = g_sc.cfarr_val((void*)arr, 0);
    int ok = (first && g_sc.cfequal(first, want_first)) ? 1 : 0;
    g_sc.cfrel(want_first);
    if (!ok) return 0;
  }
  return 1;
}

static int service_still_published(int is_en1, const struct DnsServers* dns) {
  void* svc_dns_key = is_en1 ? g_sc.en1_svc_dns_key : g_sc.en0_svc_dns_key;
  void* svc_ipv4_key = is_en1 ? g_sc.en1_svc_ipv4_key : g_sc.en0_svc_ipv4_key;

  void* sdns = g_sc.sc_copy(g_sc.store, svc_dns_key);
  if (!sdns) return 0;
  int ok = dns_dict_matches(sdns, dns);
  g_sc.cfrel(sdns);
  if (!ok) return 0;

  void* ipv4 = g_sc.sc_copy(g_sc.store, svc_ipv4_key);
  if (!ipv4) return 0;
  g_sc.cfrel(ipv4);

  if (g_sc.global_published) {
    if (g_sc.global_dns_key) {
      void* gdns = g_sc.sc_copy(g_sc.store, g_sc.global_dns_key);
      if (!gdns) return 0;
      int g_dns_ok = dns_dict_matches(gdns, dns);
      g_sc.cfrel(gdns);
      if (!g_dns_ok) return 0;
    }
    if (g_sc.global_ipv4_key) {
      void* gipv4 = g_sc.sc_copy(g_sc.store, g_sc.global_ipv4_key);
      if (!gipv4) return 0;
      g_sc.cfrel(gipv4);
    }
  }
  return 1;
}

static void ensure_resolv_files(const struct DnsServers* dns) {
  typedef int (*fn_open_t)(const char*, int, ...);
  typedef ssize_t (*fn_read_t)(int, void*, size_t);
  typedef ssize_t (*fn_write_t)(int, const void*, size_t);
  typedef int (*fn_rename_t)(const char*, const char*);
  typedef int (*fn_symlink_t)(const char*, const char*);
  typedef int (*fn_mkdir_t)(const char*, unsigned int);
  typedef int (*fn_chmod_t)(const char*, unsigned int);
  static int s_init = 0;
  static fn_open_t s_open;
  static fn_read_t s_read;
  static fn_write_t s_write;
  static fn_rename_t s_rename;
  static fn_symlink_t s_symlink;
  static fn_mkdir_t s_mkdir;
  static fn_chmod_t s_chmod;
  if (!s_init) {
    void* h = dlopen("/usr/lib/libSystem.B.dylib", RTLD_LAZY);
    if (h) {
      s_open = (fn_open_t)dlsym(h, "open");
      s_read = (fn_read_t)dlsym(h, "read");
      s_write = (fn_write_t)dlsym(h, "write");
      s_rename = (fn_rename_t)dlsym(h, "rename");
      s_symlink = (fn_symlink_t)dlsym(h, "symlink");
      s_mkdir = (fn_mkdir_t)dlsym(h, "mkdir");
      s_chmod = (fn_chmod_t)dlsym(h, "chmod");
    }
    s_init = 1;
  }
  if (!s_open || !s_read || !s_write) return;
  char content[160];
  size_t content_len = 0;
  if (dns) {
    for (size_t i = 0; i < dns->count && content_len + 32 < sizeof content; ++i) {
      char ip_str[16];
      format_ipv4(dns->addrs[i], ip_str);
      int n = snprintf(content + content_len, sizeof content - content_len, "nameserver %s\n", ip_str);
      if (n > 0) content_len += (size_t)n;
    }
  }
  int n_lo = snprintf(content + content_len, sizeof content - content_len, "nameserver 127.0.0.1\n");
  if (n_lo > 0) content_len += (size_t)n_lo;
  if (s_mkdir) {
    (void)s_mkdir("/private/var/run", 0755);
    (void)s_mkdir("/private/etc", 0755);
  }
  int need_write = 1;
  int rfd = s_open("/private/var/run/resolv.conf", 0 /* O_RDONLY */);
  if (rfd >= 0) {
    char buf[192];
    ssize_t got = s_read(rfd, buf, sizeof buf);
    close(rfd);
    if (got == (ssize_t)content_len && memcmp(buf, content, content_len) == 0) need_write = 0;
  }
  if (need_write) {
    int wfd = s_open("/private/var/run/resolv.conf.new", 0x0601 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
    if (wfd >= 0) {
      (void)s_write(wfd, content, content_len);
      close(wfd);
      if (s_chmod) (void)s_chmod("/private/var/run/resolv.conf.new", 0644);
      if (s_rename) (void)s_rename("/private/var/run/resolv.conf.new", "/private/var/run/resolv.conf");
    }
  }
  int efd = s_open("/private/etc/resolv.conf", 0 /* O_RDONLY */);
  if (efd >= 0) {
    close(efd);
  } else if (s_symlink) {
    (void)s_symlink("../var/run/resolv.conf", "/private/etc/resolv.conf");
  }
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

static void sync_wan_service(void) {
  if (!ensure_store() || !g_sc.sc_set_mult) return;
  const uint32_t kUtf8 = 0x08000100u;

  struct Lease now;
  int is_en1 = 0;
  int up = read_wan_lease(&now, &is_en1);
  if (up < 0) return;

  if (up == 0) {
    struct DnsServers empty_dns;
    memset(&empty_dns, 0, sizeof empty_dns);
    ensure_resolv_files(&empty_dns);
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
        g_sc.global_published = 0;
        memset(&g_sc.last, 0, sizeof g_sc.last);
        memset(&g_sc.last_dns, 0, sizeof g_sc.last_dns);
      } else {
        reset_store();
        return;
      }
    }
    const void* gone_ext[4];
    long en = 0;
    if (g_sc.en0_if_ipv4_key) gone_ext[en++] = g_sc.en0_if_ipv4_key;
    if (g_sc.has_en1 && g_sc.en1_if_ipv4_key) gone_ext[en++] = g_sc.en1_if_ipv4_key;
    if (g_sc.global_ipv4_key) gone_ext[en++] = g_sc.global_ipv4_key;
    if (g_sc.global_dns_key) gone_ext[en++] = g_sc.global_dns_key;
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
  ensure_resolv_files(&dns);
  if (is_en1) ensure_en1_setup_and_link();

  if (g_sc.have_state == 1 &&
      g_sc.active_is_en1 == is_en1 &&
      memcmp(&now, &g_sc.last, sizeof now) == 0 &&
      memcmp(&dns, &g_sc.last_dns, sizeof dns) == 0 &&
      service_still_published(is_en1, &dns)) {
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
      ipv4_dict = g_sc.cfdict(NULL, ik, iv, now.router_be != 0 ? 4 : 3,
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

  // Publish per-service and per-interface IPv4/DNS keys, and also populate
  // State:/Network/Global/{IPv4,DNS} when missing or pointing away from 127.0.0.1.
  // Because we do NOT watch Global/* or configd's network_change notify tokens,
  // writing Global/* on lease/service updates cannot trigger a feedback storm.
  void* svc_name_val = is_en1 ? g_sc.en1_svc_str : g_sc.en0_svc_str;
  void* global_ipv4_dict = NULL;
  if (g_sc.global_ipv4_key && if_name_val && svc_name_val) {
    void* k_pif = g_sc.cfstr(NULL, "PrimaryInterface", kUtf8);
    void* k_psvc = g_sc.cfstr(NULL, "PrimaryService", kUtf8);
    void* k_ggw = g_sc.cfstr(NULL, "Router", kUtf8);
    void* v_ggw = g_sc.cfstr(NULL, gw_str, kUtf8);
    if (k_pif && k_psvc && k_ggw && v_ggw) {
      const void* gk[3] = {k_pif, k_psvc, k_ggw};
      const void* gv[3] = {if_name_val, svc_name_val, v_ggw};
      global_ipv4_dict = g_sc.cfdict(NULL, gk, gv, now.router_be != 0 ? 3 : 2,
                                     g_sc.dict_kcbs, g_sc.dict_vcbs);
    }
    if (k_pif) g_sc.cfrel(k_pif);
    if (k_psvc) g_sc.cfrel(k_psvc);
    if (k_ggw) g_sc.cfrel(k_ggw);
    if (v_ggw) g_sc.cfrel(v_ggw);
  }

  if (ipv4_dict && dns_dict) {
    void* active_svc_ipv4 = is_en1 ? g_sc.en1_svc_ipv4_key : g_sc.en0_svc_ipv4_key;
    void* active_svc_dns = is_en1 ? g_sc.en1_svc_dns_key : g_sc.en0_svc_dns_key;
    void* active_if_ipv4 = is_en1 ? g_sc.en1_if_ipv4_key : g_sc.en0_if_ipv4_key;

    // Step 1: Atomically publish core per-service keys and remove inactive service keys
    // first so service registration never fails even under restricted store ACLs.
    const void* svc_keys[2] = {active_svc_ipv4, active_svc_dns};
    const void* svc_vals[2] = {ipv4_dict, dns_dict};
    void* remove_svc = NULL;
    if (g_sc.has_en1) {
      const void* rm_svc[3];
      long rn = 0;
      if (is_en1) {
        rm_svc[rn++] = g_sc.en0_svc_ipv4_key;
        rm_svc[rn++] = g_sc.en0_svc_dns_key;
      } else {
        if (g_sc.en1_svc_ipv4_key) rm_svc[rn++] = g_sc.en1_svc_ipv4_key;
        if (g_sc.en1_svc_dns_key) rm_svc[rn++] = g_sc.en1_svc_dns_key;
        if (g_sc.en1_if_link_key) rm_svc[rn++] = g_sc.en1_if_link_key;
      }
      if (rn > 0) remove_svc = g_sc.cfarr(NULL, rm_svc, rn, g_sc.arr_cbs);
    }

    int svc_ok = 0;
    void* svc_dict = g_sc.cfdict(NULL, svc_keys, svc_vals, 2,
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

      // Step 2: Publish Interface/<if>/IPv4 and Global/{IPv4,DNS} independently.
      const void* ext_keys[3];
      const void* ext_vals[3];
      long en = 0;
      if (active_if_ipv4) {
        ext_keys[en] = active_if_ipv4; ext_vals[en] = ipv4_dict; en++;
      }
      if (global_ipv4_dict && g_sc.global_ipv4_key && g_sc.global_dns_key) {
        ext_keys[en] = g_sc.global_ipv4_key; ext_vals[en] = global_ipv4_dict; en++;
        ext_keys[en] = g_sc.global_dns_key;  ext_vals[en] = dns_dict;         en++;
      }
      void* remove_ext = NULL;
      void* stale_if = is_en1 ? g_sc.en0_if_ipv4_key : (g_sc.has_en1 ? g_sc.en1_if_ipv4_key : NULL);
      if (stale_if) {
        const void* rm_if[1] = {stale_if};
        remove_ext = g_sc.cfarr(NULL, rm_if, 1, g_sc.arr_cbs);
      }
      if (en > 0) {
        void* ext_dict = g_sc.cfdict(NULL, ext_keys, ext_vals, en,
                                     g_sc.dict_kcbs, g_sc.dict_vcbs);
        if (ext_dict) {
          g_sc.global_published = g_sc.sc_set_mult(g_sc.store, ext_dict, remove_ext, NULL) ? 1 : 0;
          g_sc.cfrel(ext_dict);
        }
      }
      if (remove_ext) g_sc.cfrel(remove_ext);
    }
  }
  if (global_ipv4_dict) g_sc.cfrel(global_ipv4_dict);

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
    if (g_sc.has_en1) {
      g_sc.en1_setup_if_key = g_sc.cfstr(NULL, "Setup:/Network/Service/dev.idroid.en1/Interface", kUtf8);
      g_sc.en1_if_link_key = g_sc.cfstr(NULL, "State:/Network/Interface/en1/Link", kUtf8);
      g_sc.en1_if_ipv4_key = g_sc.cfstr(NULL, "State:/Network/Interface/en1/IPv4", kUtf8);
      g_sc.en1_svc_ipv4_key = g_sc.cfstr(NULL, "State:/Network/Service/dev.idroid.en1/IPv4", kUtf8);
      g_sc.en1_svc_dns_key = g_sc.cfstr(NULL, "State:/Network/Service/dev.idroid.en1/DNS", kUtf8);
    }
    g_sc.global_ipv4_key = g_sc.cfstr(NULL, "State:/Network/Global/IPv4", kUtf8);
    g_sc.global_dns_key = g_sc.cfstr(NULL, "State:/Network/Global/DNS", kUtf8);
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
    start_necp_watcher();
  });
}

static void publish_service(void) {
  start_service_publisher();
}
