// SPDX-License-Identifier: GPL-3.0-or-later

// iOS's name lookups and WAN network service registration through Android's active resolver
// (net.idroid.resolve4):
// - Serves RFC 1035 UDP DNS at 127.0.0.1:53 for native /usr/sbin/mDNSResponder (issue #210).
// - Event-driven via NECP route fd + SCDynamicStore notifications (zero periodic polling),
//   publishes the built-in virtual Ethernet WAN service (dev.idroid.en1 on en1 in dual-NIC
//   mode, or dev.idroid.en0 on en0 in single-NIC CLI mode) so configd IPMonitor maintains
//   State:/Network/Global/{IPv4,DNS} and /private/var/run/resolv.conf independently of Wi-Fi
//   (en0 / wifid) link transitions.
// - When invoked without --no-dnssd (standalone CLI / macOS builds where idroid-dns owns
//   com.apple.dnssd.service), also answers DNS-SD getaddrinfo XPC requests directly.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if __has_include(<xpc/xpc.h>)
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include <xpc/xpc.h>

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");
#else
typedef long ssize_t;
typedef uint32_t socklen_t;

struct in_addr { uint32_t s_addr; };
struct sockaddr { uint8_t sa_len; uint8_t sa_family; char sa_data[14]; };
struct sockaddr_in {
  uint8_t sin_len;
  uint8_t sin_family;
  uint16_t sin_port;
  struct in_addr sin_addr;
  char sin_zero[8];
};
struct sockaddr_storage {
  uint8_t ss_len;
  uint8_t ss_family;
  char __ss_pad1[6];
  int64_t __ss_align;
  char __ss_pad2[112];
};

#define AF_INET 2
#define SOCK_DGRAM 2
#define F_GETFL 3
#define F_SETFL 4
#define O_NONBLOCK 0x0004
#define EINTR 4
#define QOS_CLASS_USER_INITIATED 0x19
#define RTLD_LAZY 0x1

int* __error(void);
#define errno (*__error())

int snprintf(char*, size_t, const char*, ...);
int strcmp(const char*, const char*);
size_t strlen(const char*);
void* memcpy(void*, const void*, size_t);
void* memset(void*, int, size_t);
int memcmp(const void*, const void*, size_t);
void* malloc(size_t);
void free(void*);

int fcntl(int, int, ...);
int ioctl(int, unsigned long, ...);
int close(int);
int socket(int, int, int);
int bind(int, const struct sockaddr*, socklen_t);
ssize_t sendto(int, const void*, size_t, int, const struct sockaddr*, socklen_t);
ssize_t recvfrom(int, void*, size_t, int, struct sockaddr*, socklen_t*);
int sysctlbyname(const char*, void*, size_t*, void*, size_t);
void* dlopen(const char*, int);
void* dlsym(void*, const char*);

typedef void* dispatch_queue_t;
typedef void* dispatch_source_t;
typedef const struct _dispatch_source_type_s* dispatch_source_type_t;
extern const struct _dispatch_source_type_s { char _opaque[64]; } _dispatch_source_type_read;
#define DISPATCH_SOURCE_TYPE_READ (&_dispatch_source_type_read)
dispatch_queue_t dispatch_queue_create(const char*, void*);
dispatch_queue_t dispatch_get_global_queue(long, unsigned long);
dispatch_source_t dispatch_source_create(dispatch_source_type_t, uintptr_t, unsigned long, dispatch_queue_t);
void dispatch_source_set_event_handler(dispatch_source_t, void (^)(void));
void dispatch_resume(void*);
void dispatch_async(dispatch_queue_t, void (^)(void));
void dispatch_main(void);

typedef void* xpc_object_t;
typedef void* xpc_connection_t;
typedef const struct _xpc_type_s* xpc_type_t;
extern const struct _xpc_type_s { char _o[16]; } _xpc_type_connection;
extern const struct _xpc_type_s _xpc_type_dictionary;
extern const struct _xpc_type_s _xpc_type_error;

#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_TYPE_ERROR (&_xpc_type_error)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1ULL << 0)

xpc_type_t xpc_get_type(xpc_object_t);
xpc_object_t xpc_retain(xpc_object_t);
void xpc_release(xpc_object_t);
xpc_connection_t xpc_connection_create_mach_service(const char*, dispatch_queue_t, uint64_t);
#define mach_listener xpc_connection_create_mach_service
void xpc_connection_set_event_handler(xpc_connection_t, void (^)(xpc_object_t));
void xpc_connection_resume(xpc_connection_t);
void xpc_connection_cancel(xpc_connection_t);
void xpc_connection_send_message(xpc_connection_t, xpc_object_t);

xpc_object_t xpc_dictionary_create(const char* const*, const xpc_object_t*, size_t);
xpc_object_t xpc_dictionary_create_reply(xpc_object_t);
const char* xpc_dictionary_get_string(xpc_object_t, const char*);
uint64_t xpc_dictionary_get_uint64(xpc_object_t, const char*);
xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char*);
void xpc_dictionary_set_string(xpc_object_t, const char*, const char*);
void xpc_dictionary_set_uint64(xpc_object_t, const char*, uint64_t);
void xpc_dictionary_set_int64(xpc_object_t, const char*, int64_t);
void xpc_dictionary_set_data(xpc_object_t, const char*, const void*, size_t);
void xpc_dictionary_set_value(xpc_object_t, const char*, xpc_object_t);
xpc_object_t xpc_array_create(const xpc_object_t*, size_t);
void xpc_array_append_value(xpc_object_t, xpc_object_t);
#endif

static uint16_t bswap16_u(uint16_t x) { return (uint16_t)((x >> 8) | (x << 8)); }
static uint32_t bswap32_u(uint32_t x) {
  return ((x >> 24) & 0xff) | ((x >> 8) & 0xff00) | ((x << 8) & 0xff0000) | ((x << 24) & 0xff000000u);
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

static void answer_dnssd(xpc_connection_t peer, xpc_object_t request);
static int serve_queries(void);
static void start_service_publisher(void);

int main(int argc, char** argv) {
  int enable_dnssd = 1;
  for (int i = 1; i < argc; ++i) {
    if (argv[i] && strcmp(argv[i], "--no-dnssd") == 0) enable_dnssd = 0;
  }
  if (serve_queries()) start_service_publisher();
  if (enable_dnssd) {
    xpc_connection_t listener = mach_listener("com.apple.dnssd.service", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
      if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
      xpc_connection_set_event_handler(peer, ^(xpc_object_t request) {
        xpc_type_t type = xpc_get_type(request);
        if (type == XPC_TYPE_DICTIONARY) answer_dnssd(peer, request);
        else if (type == XPC_TYPE_ERROR) xpc_connection_cancel(peer);
      });
      xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
  }
  dispatch_main();
  return 0;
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

static void answer_dnssd(xpc_connection_t peer, xpc_object_t request) {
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

// DNS queries (RFC 1035) on 127.0.0.1:53 for mDNSResponder.
enum { kDnsHeader = 12, kDnsMax = 512, kDnsTtl = 60 };

struct Query {
  int fd;
  struct sockaddr_storage from;
  socklen_t from_len;
  size_t len;
  uint8_t packet[kDnsMax + 1];
};

static void reply_dns(struct Query* q) {
  const uint8_t* p = q->packet;
  uint8_t out[kDnsMax];
  int rcode = 0, qend = 0, count = 0;
  char name[256];
  size_t at = kDnsHeader, name_len = 0;
  if (q->len < kDnsHeader || (p[2] & 0x80)) return;
  if ((p[2] & 0x78) || p[4] || p[5] != 1) rcode = (p[2] & 0x78) ? 4 : 1;
  while (!rcode && at < q->len && p[at]) {
    size_t label = p[at++];
    if (label > 63 || at + label > q->len || at + label - kDnsHeader > 254) {
      rcode = 1;
      break;
    }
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
  if (!rcode && name_len) name[name_len++] = '.';
  if (!rcode) qend = (int)(at + 5);
  memcpy(out, p, rcode ? kDnsHeader : (size_t)qend);
  out[2] = 0x80 | (p[2] & 0x79);
  out[3] = 0x80 | rcode;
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
      const uint8_t rr[12] = {0xc0, kDnsHeader, 0, 1, 0, 1, 0, 0, 0, kDnsTtl, 0, 4};
      memcpy(out + len, rr, sizeof rr);
      memcpy(out + len + sizeof rr, &addresses[i], 4);
      len += 16;
    }
  }
  out[7] = (uint8_t)count;
  (void)sendto(q->fd, out, len, 0, (struct sockaddr*)&q->from, q->from_len);
}

static int serve_queries(void) {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_len = sizeof addr;
  addr.sin_family = AF_INET;
  addr.sin_port = bswap16_u(53);
  addr.sin_addr.s_addr = bswap32_u(0x7f000001u);
  if (fd < 0 || bind(fd, (struct sockaddr*)&addr, sizeof addr) != 0) {
    if (fd >= 0) close(fd);
    return 0;
  }
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
    close(fd);
    return 0;
  }
  dispatch_source_t source = dispatch_source_create(
      DISPATCH_SOURCE_TYPE_READ, (uintptr_t)fd, 0,
      dispatch_queue_create("dev.idroid.dns.udp", NULL));
  if (!source) {
    close(fd);
    return 0;
  }
  dispatch_source_set_event_handler(source, ^{
    for (;;) {
      struct Query* q = (struct Query*)malloc(sizeof *q);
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
      dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        reply_dns(q);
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
typedef uint32_t (*fn_notify_reg_t)(const char*, int*, dispatch_queue_t, void (^)(int));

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

static struct {
  int libs_ready;
  int store_ready;
  int has_en1;
  int active_is_en1;
  int have_state;
  struct Lease last;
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
}

static int ensure_store(void) {
  if (!g_sc.libs_ready) return 0;
  if (g_sc.store && g_sc.store_ready) return 1;
  if (!g_sc.store) {
    g_sc.store = g_sc.sc_create(NULL, g_sc.store_name, sc_changed_cb, NULL);
    if (!g_sc.store) return 0;
  }
  const void* watch[6];
  long n = 0;
  watch[n++] = g_sc.en0_svc_ipv4_key;
  watch[n++] = g_sc.en0_svc_dns_key;
  watch[n++] = g_sc.global_ipv4_key;
  watch[n++] = g_sc.global_dns_key;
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

static int dns_dict_points_to_loopback(void* dict) {
  if (!dict) return 0;
  const void* arr = g_sc.cfdict_get(dict, g_sc.servers_key);
  if (!arr || g_sc.cfarr_count((void*)arr) <= 0) return 0;
  if (!g_sc.cfarr_val || !g_sc.cfequal || !g_sc.loopback_str) return 1;
  const void* first = g_sc.cfarr_val((void*)arr, 0);
  return (first && g_sc.cfequal(first, g_sc.loopback_str)) ? 1 : 0;
}

static int service_still_published(int is_en1) {
  void* svc_dns_key = is_en1 ? g_sc.en1_svc_dns_key : g_sc.en0_svc_dns_key;
  void* svc_ipv4_key = is_en1 ? g_sc.en1_svc_ipv4_key : g_sc.en0_svc_ipv4_key;
  void* if_name_str = is_en1 ? g_sc.en1_name_str : g_sc.en0_name_str;

  void* dns = g_sc.sc_copy(g_sc.store, svc_dns_key);
  if (!dns) return 0;
  int ok = dns_dict_points_to_loopback(dns);
  g_sc.cfrel(dns);
  if (!ok) return 0;

  void* ipv4 = g_sc.sc_copy(g_sc.store, svc_ipv4_key);
  if (!ipv4) return 0;
  g_sc.cfrel(ipv4);

  void* gdns = g_sc.sc_copy(g_sc.store, g_sc.global_dns_key);
  if (!gdns) return 0;
  int g_dns_ok = dns_dict_points_to_loopback(gdns);
  g_sc.cfrel(gdns);
  if (!g_dns_ok) return 0;

  void* gipv4 = g_sc.sc_copy(g_sc.store, g_sc.global_ipv4_key);
  if (!gipv4) return 0;
  int g_ipv4_ok = 1;
  if (g_sc.pif_key && if_name_str && g_sc.cfequal) {
    const void* pif = g_sc.cfdict_get(gipv4, g_sc.pif_key);
    g_ipv4_ok = (pif && g_sc.cfequal(pif, if_name_str)) ? 1 : 0;
  }
  g_sc.cfrel(gipv4);
  return g_ipv4_ok;
}

static void ensure_resolv_files(void) {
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
  static const char kContent[] = "nameserver 127.0.0.1\n";
  const size_t kLen = sizeof(kContent) - 1;
  if (s_mkdir) {
    (void)s_mkdir("/private/var/run", 0755);
    (void)s_mkdir("/private/etc", 0755);
  }
  int need_write = 1;
  int rfd = s_open("/private/var/run/resolv.conf", 0 /* O_RDONLY */);
  if (rfd >= 0) {
    char buf[64];
    ssize_t got = s_read(rfd, buf, sizeof buf);
    close(rfd);
    if (got == (ssize_t)kLen && memcmp(buf, kContent, kLen) == 0) need_write = 0;
  }
  if (need_write) {
    int wfd = s_open("/private/var/run/resolv.conf.new", 0x0601 /* O_WRONLY|O_CREAT|O_TRUNC */, 0644);
    if (wfd >= 0) {
      (void)s_write(wfd, kContent, kLen);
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
    if (g_sc.have_state == 0) return;
    const void* gone_keys[9];
    long gn = 0;
    gone_keys[gn++] = g_sc.en0_svc_ipv4_key;
    gone_keys[gn++] = g_sc.en0_svc_dns_key;
    gone_keys[gn++] = g_sc.global_ipv4_key;
    gone_keys[gn++] = g_sc.global_dns_key;
    if (g_sc.en0_if_ipv4_key) gone_keys[gn++] = g_sc.en0_if_ipv4_key;
    if (g_sc.has_en1) {
      if (g_sc.en1_svc_ipv4_key) gone_keys[gn++] = g_sc.en1_svc_ipv4_key;
      if (g_sc.en1_svc_dns_key) gone_keys[gn++] = g_sc.en1_svc_dns_key;
      if (g_sc.en1_if_ipv4_key) gone_keys[gn++] = g_sc.en1_if_ipv4_key;
      if (g_sc.en1_if_link_key) gone_keys[gn++] = g_sc.en1_if_link_key;
    }
    void* gone = g_sc.cfarr(NULL, gone_keys, gn, g_sc.arr_cbs);
    if (gone) {
      int ok = g_sc.sc_set_mult(g_sc.store, NULL, gone, NULL) ? 1 : 0;
      g_sc.cfrel(gone);
      if (ok) {
        g_sc.have_state = 0;
        g_sc.active_is_en1 = -1;
        memset(&g_sc.last, 0, sizeof g_sc.last);
      } else {
        reset_store();
      }
    }
    return;
  }

  ensure_resolv_files();
  if (is_en1) ensure_en1_setup_and_link();

  if (g_sc.have_state == 1 &&
      g_sc.active_is_en1 == is_en1 &&
      memcmp(&now, &g_sc.last, sizeof now) == 0 &&
      service_still_published(is_en1)) {
    return;
  }

  char ip_str[16], mask_str[16], gw_str[16];
  format_ipv4(now.addr_be, ip_str);
  format_ipv4(now.mask_be, mask_str);
  format_ipv4(now.router_be, gw_str);

  void* s_lo = g_sc.cfstr(NULL, "127.0.0.1", kUtf8);
  const void* srv_el[1] = {s_lo};
  void* srv_arr = s_lo ? g_sc.cfarr(NULL, srv_el, 1, g_sc.arr_cbs) : NULL;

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
  void* svc_name_val = is_en1 ? g_sc.en1_svc_str : g_sc.en0_svc_str;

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

  void* global_ipv4_dict = NULL;
  void* k_pif = g_sc.cfstr(NULL, "PrimaryInterface", kUtf8);
  void* k_psvc = g_sc.cfstr(NULL, "PrimaryService", kUtf8);
  void* k_ggw = g_sc.cfstr(NULL, "Router", kUtf8);
  void* v_ggw = g_sc.cfstr(NULL, gw_str, kUtf8);
  if (k_pif && k_psvc && k_ggw && if_name_val && svc_name_val && v_ggw) {
    const void* gk[3] = {k_pif, k_psvc, k_ggw};
    const void* gv[3] = {if_name_val, svc_name_val, v_ggw};
    global_ipv4_dict = g_sc.cfdict(NULL, gk, gv, now.router_be != 0 ? 3 : 2,
                                   g_sc.dict_kcbs, g_sc.dict_vcbs);
  }
  if (k_pif) g_sc.cfrel(k_pif);
  if (k_psvc) g_sc.cfrel(k_psvc);
  if (k_ggw) g_sc.cfrel(k_ggw);
  if (v_ggw) g_sc.cfrel(v_ggw);

  if (ipv4_dict && dns_dict) {
    void* active_svc_ipv4 = is_en1 ? g_sc.en1_svc_ipv4_key : g_sc.en0_svc_ipv4_key;
    void* active_svc_dns = is_en1 ? g_sc.en1_svc_dns_key : g_sc.en0_svc_dns_key;
    void* active_if_ipv4 = is_en1 ? g_sc.en1_if_ipv4_key : g_sc.en0_if_ipv4_key;

    const void* m_keys[5];
    const void* m_vals[5];
    long n = 0;
    m_keys[n] = active_svc_ipv4; m_vals[n] = ipv4_dict; n++;
    m_keys[n] = active_svc_dns;  m_vals[n] = dns_dict;  n++;
    if (active_if_ipv4) {
      m_keys[n] = active_if_ipv4; m_vals[n] = ipv4_dict; n++;
    }
    if (global_ipv4_dict) {
      m_keys[n] = g_sc.global_ipv4_key; m_vals[n] = global_ipv4_dict; n++;
      m_keys[n] = g_sc.global_dns_key;  m_vals[n] = dns_dict;         n++;
    }

    // Atomically remove the inactive interface's stale service keys.
    void* remove_arr = NULL;
    if (g_sc.has_en1) {
      const void* rm_keys[4];
      long rn = 0;
      if (is_en1) {
        rm_keys[rn++] = g_sc.en0_svc_ipv4_key;
        rm_keys[rn++] = g_sc.en0_svc_dns_key;
      } else {
        if (g_sc.en1_svc_ipv4_key) rm_keys[rn++] = g_sc.en1_svc_ipv4_key;
        if (g_sc.en1_svc_dns_key) rm_keys[rn++] = g_sc.en1_svc_dns_key;
        if (g_sc.en1_if_ipv4_key) rm_keys[rn++] = g_sc.en1_if_ipv4_key;
        if (g_sc.en1_if_link_key) rm_keys[rn++] = g_sc.en1_if_link_key;
      }
      if (rn > 0) remove_arr = g_sc.cfarr(NULL, rm_keys, rn, g_sc.arr_cbs);
    }

    void* both = g_sc.cfdict(NULL, m_keys, m_vals, n,
                             g_sc.dict_kcbs, g_sc.dict_vcbs);
    if (both) {
      int ok = g_sc.sc_set_mult(g_sc.store, both, remove_arr, NULL) ? 1 : 0;
      g_sc.cfrel(both);
      if (ok) {
        g_sc.have_state = 1;
        g_sc.active_is_en1 = is_en1;
        g_sc.last = now;
      } else {
        reset_store();
      }
    }
    if (remove_arr) g_sc.cfrel(remove_arr);
  }

  if (global_ipv4_dict) g_sc.cfrel(global_ipv4_dict);

  if (ipv4_dict) g_sc.cfrel(ipv4_dict);
  if (dns_dict) g_sc.cfrel(dns_dict);
  if (dom_arr) g_sc.cfrel(dom_arr);
  if (supp_key) g_sc.cfrel(supp_key);
  if (root_dom) g_sc.cfrel(root_dom);
  if (srv_arr) g_sc.cfrel(srv_arr);
  if (s_lo) g_sc.cfrel(s_lo);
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
        !g_sc.global_ipv4_key || !g_sc.global_dns_key || !g_sc.servers_key ||
        !g_sc.en0_name_str || !g_sc.en0_svc_str ||
        (g_sc.has_en1 && (!g_sc.en1_svc_ipv4_key || !g_sc.en1_svc_dns_key ||
                          !g_sc.en1_name_str || !g_sc.en1_svc_str))) {
      return;
    }

    g_sc.have_state = -1;
    g_sc.active_is_en1 = -1;
    g_sc.libs_ready = 1;
    sync_wan_service();
    start_necp_watcher();

    void* h_sys = dlopen("/usr/lib/libSystem.B.dylib", RTLD_LAZY);
    if (h_sys) {
      fn_notify_reg_t notify_reg = (fn_notify_reg_t)dlsym(h_sys, "notify_register_dispatch");
      if (notify_reg) {
        static int s_net_tok = 0;
        static int s_ipm_tok = 0;
        (void)notify_reg("com.apple.system.config.network_change", &s_net_tok, g_sc.queue, ^(int t) {
          (void)t;
          sync_wan_service();
        });
        (void)notify_reg("com.apple.SystemConfiguration.Plugin:IPMonitor", &s_ipm_tok, g_sc.queue, ^(int t) {
          (void)t;
          sync_wan_service();
        });
      }
    }
  });
}
