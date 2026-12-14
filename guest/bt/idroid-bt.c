// SPDX-License-Identifier: GPL-3.0-or-later

// Guest MobileBluetooth + CarPlay RFCOMM PTY XPC daemon (/usr/libexec/idroid-bt).
// Bridges Apple's com.apple.server.bluetooth.general.xpc (MobileBluetooth.framework /
// BluetoothManager.framework) and CarPlay iAP2 com-port PTYs (openpty <-> RFCOMM_RAW)
// to HostBluetooth.java over private Unix socket /private/var/run/idroid-bt.sock, and
// serves 127.0.0.1:53 UDP DNS via sysctlbyname("net.idroid.resolve4") for mDNSResponder.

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
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>
#include <xpc/xpc.h>

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");
#else
typedef long ssize_t;
typedef uint32_t socklen_t;
typedef void* pthread_t;
typedef struct { long __sig; char __opaque[56]; } pthread_mutex_t;

struct in_addr { uint32_t s_addr; };
struct sockaddr { uint8_t sa_len; uint8_t sa_family; char sa_data[14]; };
struct sockaddr_in {
  uint8_t sin_len;
  uint8_t sin_family;
  uint16_t sin_port;
  struct in_addr sin_addr;
  char sin_zero[8];
};
struct sockaddr_un {
  uint8_t sun_len;
  uint8_t sun_family;
  char sun_path[104];
};
struct sockaddr_storage {
  uint8_t ss_len;
  uint8_t ss_family;
  char __ss_pad1[6];
  int64_t __ss_align;
  char __ss_pad2[112];
};

#define AF_UNIX 1
#define AF_INET 2
#define SOCK_STREAM 1
#define SOCK_DGRAM 2
#define SHUT_RDWR 2
#define F_GETFL 3
#define F_SETFL 4
#define O_NONBLOCK 0x0004
#define EINTR 4
#define QOS_CLASS_USER_INITIATED 0x19

int* __error(void);
#define errno (*__error())

int printf(const char*, ...);
int snprintf(char*, size_t, const char*, ...);
int sscanf(const char*, const char*, ...);
int strcmp(const char*, const char*);
int strncmp(const char*, const char*, size_t);
int strcasecmp(const char*, const char*);
size_t strlen(const char*);
char* strncpy(char*, const char*, size_t);
char* strchr(const char*, int);
char* strstr(const char*, const char*);
unsigned long strtoul(const char*, char**, int);
void* memcpy(void*, const void*, size_t);
void* memmove(void*, const void*, size_t);
void* memset(void*, int, size_t);
void* memchr(const void*, int, size_t);
void* malloc(size_t);
void* calloc(size_t, size_t);
void free(void*);

int open(const char*, int, ...);
int fcntl(int, int, ...);
int close(int);
ssize_t read(int, void*, size_t);
ssize_t write(int, const void*, size_t);
int socket(int, int, int);
int bind(int, const struct sockaddr*, socklen_t);
int connect(int, const struct sockaddr*, uint32_t);
ssize_t send(int, const void*, size_t, int);
ssize_t recv(int, void*, size_t, int);
ssize_t sendto(int, const void*, size_t, int, const struct sockaddr*, socklen_t);
ssize_t recvfrom(int, void*, size_t, int, struct sockaddr*, socklen_t*);
int shutdown(int, int);
int sysctlbyname(const char*, void*, size_t*, void*, size_t);
int usleep(unsigned int);
unsigned int sleep(unsigned int);

int pthread_create(pthread_t*, const void*, void* (*)(void*), void*);
int pthread_detach(pthread_t);
int pthread_join(pthread_t, void**);
int pthread_mutex_init(pthread_mutex_t*, const void*);
int pthread_mutex_lock(pthread_mutex_t*);
int pthread_mutex_unlock(pthread_mutex_t*);
int openpty(int*, int*, char*, void*, void*);

#define RTLD_LAZY 0x1
void* dlopen(const char*, int);
void* dlsym(void*, const char*);

typedef void* dispatch_queue_t;
typedef void* dispatch_source_t;
typedef const struct _dispatch_source_type_s* dispatch_source_type_t;
extern struct dispatch_queue_s { char _opaque[64]; } _dispatch_main_q;
extern const struct _dispatch_source_type_s { char _opaque[64]; } _dispatch_source_type_read;
#define dispatch_get_main_queue() ((dispatch_queue_t)&_dispatch_main_q)
#define DISPATCH_SOURCE_TYPE_READ (&_dispatch_source_type_read)
dispatch_queue_t dispatch_queue_create(const char*, void*);
dispatch_queue_t dispatch_get_global_queue(long, unsigned long);
dispatch_source_t dispatch_source_create(dispatch_source_type_t, uintptr_t, unsigned long, dispatch_queue_t);
void dispatch_source_set_event_handler(dispatch_source_t, void (^)(void));
void dispatch_resume(void*);
void dispatch_async(dispatch_queue_t, void (^)(void));
typedef uint64_t dispatch_time_t;
dispatch_time_t dispatch_time(dispatch_time_t, int64_t);
void dispatch_after(dispatch_time_t, dispatch_queue_t, void (^)(void));
void dispatch_main(void);

typedef void* xpc_object_t;
typedef void* xpc_connection_t;
typedef const struct _xpc_type_s* xpc_type_t;
extern const struct _xpc_type_s { char _o[16]; } _xpc_type_connection;
extern const struct _xpc_type_s _xpc_type_dictionary;
extern const struct _xpc_type_s _xpc_type_uint64;
extern const struct _xpc_type_s _xpc_type_int64;
extern const struct _xpc_type_s _xpc_type_string;
extern const struct _xpc_type_s _xpc_type_error;

#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_TYPE_UINT64 (&_xpc_type_uint64)
#define XPC_TYPE_INT64 (&_xpc_type_int64)
#define XPC_TYPE_STRING (&_xpc_type_string)
#define XPC_TYPE_ERROR (&_xpc_type_error)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1ULL << 0)

xpc_type_t xpc_get_type(xpc_object_t);
xpc_object_t xpc_retain(xpc_object_t);
void xpc_release(xpc_object_t);
xpc_connection_t xpc_connection_create_mach_service(const char*, dispatch_queue_t, uint64_t);
#define mach_listener xpc_connection_create_mach_service
void xpc_connection_set_event_handler(xpc_connection_t, void (^)(xpc_object_t));
void xpc_connection_set_target_queue(xpc_connection_t, dispatch_queue_t);
void xpc_connection_resume(xpc_connection_t);
void xpc_connection_send_message(xpc_connection_t, xpc_object_t);

xpc_object_t xpc_dictionary_create(const char* const*, const xpc_object_t*, size_t);
xpc_object_t xpc_dictionary_create_reply(xpc_object_t);
const char* xpc_dictionary_get_string(xpc_object_t, const char*);
uint64_t xpc_dictionary_get_uint64(xpc_object_t, const char*);
int64_t xpc_dictionary_get_int64(xpc_object_t, const char*);
const void* xpc_dictionary_get_data(xpc_object_t, const char*, size_t*);
xpc_object_t xpc_dictionary_get_value(xpc_object_t, const char*);
xpc_object_t xpc_dictionary_get_dictionary(xpc_object_t, const char*);
void xpc_dictionary_set_string(xpc_object_t, const char*, const char*);
void xpc_dictionary_set_uint64(xpc_object_t, const char*, uint64_t);
void xpc_dictionary_set_int64(xpc_object_t, const char*, int64_t);
void xpc_dictionary_set_data(xpc_object_t, const char*, const void*, size_t);
void xpc_dictionary_set_value(xpc_object_t, const char*, xpc_object_t);

xpc_object_t xpc_array_create(const xpc_object_t*, size_t);
void xpc_array_append_value(xpc_object_t, xpc_object_t);
xpc_object_t xpc_uint64_create(uint64_t);
#endif

// MobileBluetooth BTBool / BTPowerMode convention: true/on checks `cmn w8, #1` (0xFFFFFFFF).
#define BT_TRUE 0xFFFFFFFFULL
#define BT_FALSE 0ULL
#define HOST_BT_SOCK_PATH "/private/var/run/idroid-bt.sock"
#define MAX_BT_DEVS 128
#define MAX_PEERS 64
#define MAX_CBS_PER_PEER 8

// MobileBluetooth (+0x3178: `and x9, handle, #0xffff0000; cmp session_id, x9`) encodes the
// owning session ID in bits [31:16] of EVERY handle (sessionID, localDeviceID,
// accessoryManagerID, discoveryAgentID, pairingAgentID, and BTDevice).
#define DEV_HANDLE_BASE 0x1001ULL

typedef struct {
  uint64_t mac_id;
  char mac[18];
  char name[128];
  uint32_t bt_class;
  int bonded;
  int connected;
  int carplay;
  int rssi;
} BtDev;

typedef struct {
  uint64_t agent_id;
  uint64_t cbid;
  int scanning;
} BtAgentSlot;

typedef struct {
  xpc_connection_t conn;
  uint64_t session_id;
  uint64_t local_dev_id;
  uint64_t accessory_mgr_id;
  uint64_t local_cbids[MAX_CBS_PER_PEER];
  int n_local_cbids;
  uint64_t service_cbids[MAX_CBS_PER_PEER];
  int n_service_cbids;
  uint64_t accessory_cbids[MAX_CBS_PER_PEER];
  int n_accessory_cbids;
  BtAgentSlot disc_agents[MAX_CBS_PER_PEER];
  int n_disc_agents;
  BtAgentSlot pair_agents[MAX_CBS_PER_PEER];
  int n_pair_agents;
  uint32_t next_agent_sub;
  int is_cb_le;
} BtPeer;

typedef struct {
  int fd_a;
  int fd_b;
  int close_on_exit;
} RelayPair;

static dispatch_queue_t g_bt_q;
static pthread_mutex_t g_cmd_lock;
static BtDev g_devs[MAX_BT_DEVS];
static int g_ndevs = 0;
static BtPeer g_peers[MAX_PEERS];
static int g_npeers = 0;
static int g_bt_enabled = 1;
static int g_discoverable = 0;
static int g_scanning = 0;
static volatile int g_local_dns_ready = 0;
static char g_adapter_name[128] = "iPhone";
static char g_local_mac[18] = "02:00:00:00:00:02";
static uint64_t g_next_session_seq = 1;
static volatile int g_sub_connected = 0;
static uint64_t g_last_state_sync_ms = 0;
static uint64_t g_last_devs_sync_ms = 0;
static uint64_t g_last_scan_rpc_ms = 0;

static void maybe_start_carplay_bridge(const BtDev* d);
static void maybe_start_carplay_bridge_ex(const BtDev* d, bool force);
static int prepare_inbound_carplay_bridge(const char* mac, uint64_t inb_seq);
static int should_preserve_carplay_bridge_on_connect(const char* mac, bool is_explicit_user_connect);
static void stop_carplay_bridge_for_mac(const char* mac);
static void stop_all_carplay_bridges(void);

static uint64_t now_mono_ms(void) {
  uint64_t cnt = 0, freq = 0;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
  if (!freq) return 0;
  return (cnt / freq) * 1000ULL + ((cnt % freq) * 1000ULL) / freq;
}

static uint16_t bswap16_u(uint16_t x) { return (uint16_t)((x >> 8) | (x << 8)); }
static uint32_t bswap32_u(uint32_t x) {
  return ((x >> 24) & 0xff) | ((x >> 8) & 0xff00) | ((x << 8) & 0xff0000) | ((x << 24) & 0xff000000u);
}

static uint64_t alloc_session_id(void) {
  uint64_t seq = g_next_session_seq++;
  if (seq > 0x7ffeULL) {
    g_next_session_seq = 2;
    seq = 1;
  }
  return seq << 16;
}

static uint64_t peer_dev_handle(const BtPeer* bp, int dev_idx) {
  uint64_t sid = bp ? bp->session_id : 0x00010000ULL;
  return sid | (DEV_HANDLE_BASE + (uint64_t)dev_idx);
}

static void add_cbid(uint64_t* arr, int* count, uint64_t cbid) {
  for (int i = 0; i < *count; ++i) {
    if (arr[i] == cbid) return;
  }
  if (*count < MAX_CBS_PER_PEER) {
    arr[(*count)++] = cbid;
  } else {
    arr[MAX_CBS_PER_PEER - 1] = cbid;
  }
}

static void remove_cbid(uint64_t* arr, int* count, uint64_t cbid) {
  for (int i = 0; i < *count; ++i) {
    if (arr[i] == cbid) {
      arr[i] = arr[*count - 1];
      (*count)--;
      return;
    }
  }
}

static int connect_host_bt(void) {
  int fd = socket(AF_UNIX, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  struct sockaddr_un sun;
  memset(&sun, 0, sizeof sun);
  size_t plen = strlen(HOST_BT_SOCK_PATH);
  sun.sun_len = (uint8_t)(2 + plen + 1);
  sun.sun_family = AF_UNIX;
  memcpy(sun.sun_path, HOST_BT_SOCK_PATH, plen + 1);
  if (connect(fd, (struct sockaddr*)&sun, (uint32_t)sizeof sun) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static int hex_val(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static uint64_t mac_str_to_id(const char* mac, uint8_t out_bytes[6]) {
  uint8_t b[6] = {0};
  if (mac) {
    int bi = 0;
    const char* p = mac;
    while (*p && bi < 6) {
      int hi = hex_val(p[0]);
      int lo = p[0] ? hex_val(p[1]) : -1;
      if (hi < 0 || lo < 0) break;
      b[bi++] = (uint8_t)((hi << 4) | lo);
      p += 2;
      if (*p == ':' || *p == '-') p++;
    }
  }
  if (out_bytes) memcpy(out_bytes, b, 6);
  uint64_t id = ((uint64_t)b[0] << 40) | ((uint64_t)b[1] << 32) | ((uint64_t)b[2] << 24) |
                ((uint64_t)b[3] << 16) | ((uint64_t)b[4] << 8) | (uint64_t)b[5];
  return id ? id : 1ULL;
}

static void id_to_mac_bytes(uint64_t id, uint8_t out[6]) {
  out[0] = (uint8_t)((id >> 40) & 0xFF);
  out[1] = (uint8_t)((id >> 32) & 0xFF);
  out[2] = (uint8_t)((id >> 24) & 0xFF);
  out[3] = (uint8_t)((id >> 16) & 0xFF);
  out[4] = (uint8_t)((id >> 8) & 0xFF);
  out[5] = (uint8_t)(id & 0xFF);
}

static void id_to_mac_str(uint64_t id, char out[18]) {
  uint8_t b[6];
  id_to_mac_bytes(id, b);
  snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", b[0], b[1], b[2], b[3], b[4], b[5]);
}

static BtPeer* get_or_add_peer(xpc_connection_t conn, bool create) {
  for (int i = 0; i < g_npeers; ++i) {
    if (g_peers[i].conn == conn) return &g_peers[i];
  }
  if (!create || g_npeers >= MAX_PEERS) return NULL;
  BtPeer* p = &g_peers[g_npeers++];
  memset(p, 0, sizeof *p);
  p->conn = (xpc_connection_t)xpc_retain(conn);
  p->session_id = alloc_session_id();
  p->local_dev_id = p->session_id | 0x0001ULL;
  p->accessory_mgr_id = p->session_id | 0x0002ULL;
  p->next_agent_sub = 1;
  return p;
}

static int host_cmd_one_line(const char* cmd, char* out, size_t cap);

static void stop_host_scan_if_idle(void) {
  int any_scanning = 0;
  for (int i = 0; i < g_npeers; ++i) {
    for (int a = 0; a < g_peers[i].n_disc_agents; ++a) {
      if (g_peers[i].disc_agents[a].scanning) any_scanning = 1;
    }
  }
  if (!any_scanning && g_scanning) {
    g_scanning = 0;
    g_last_scan_rpc_ms = 0;
    char resp[128];
    host_cmd_one_line("SCAN_STOP", resp, sizeof resp);
  }
}

static void remove_peer(xpc_connection_t conn) {
  for (int i = 0; i < g_npeers; ++i) {
    if (g_peers[i].conn == conn) {
      xpc_release(g_peers[i].conn);
      g_peers[i] = g_peers[g_npeers - 1];
      g_npeers--;
      stop_host_scan_if_idle();
      return;
    }
  }
}

static void send_xpc_event(xpc_connection_t conn, const char* msg_id, xpc_object_t args) {
  xpc_object_t ev = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_string(ev, "kCBMsgId", msg_id);
  xpc_dictionary_set_value(ev, "kCBMsgArgs", args);
  xpc_connection_send_message(conn, ev);
  xpc_release(ev);
}

// CoreBluetooth (com.apple.server.bluetooth.le.att.xpc) integer CBMsgId push helpers.
// BTSDevicesController gates the entire Bluetooth table on CBCentralManager.state == 5
// (CBManagerStatePoweredOn), delivered via CBMsgIdStateUpdated (6).
static void send_cb_int_event(xpc_connection_t conn, int64_t msg_id, xpc_object_t args) {
  xpc_object_t ev = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_int64(ev, "kCBMsgId", msg_id);
  if (args) xpc_dictionary_set_value(ev, "kCBMsgArgs", args);
  xpc_connection_send_message(conn, ev);
  xpc_release(ev);
}

static void push_cb_le_state_to_conn(xpc_connection_t conn, bool include_tcc) {
  if (include_tcc) {
    xpc_object_t tcc = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_int64(tcc, "kCBMsgArgAuthorization", 3);  // CBManagerAuthorizationAllowedAlways
    xpc_dictionary_set_int64(tcc, "kCBMsgArgTCCState", 1);
    send_cb_int_event(conn, 4, tcc);  // CBMsgIdTCCDone = 4
    xpc_release(tcc);
  }
  xpc_object_t st = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_int64(st, "kCBMsgArgState", g_bt_enabled ? 5 : 4);  // 5=PoweredOn, 4=PoweredOff
  xpc_dictionary_set_int64(st, "kCBMsgArgAuthorization", 3);
  send_cb_int_event(conn, 6, st);  // CBMsgIdStateUpdated = 6
  xpc_release(st);
}

static void broadcast_cb_le_state(void) {
  for (int i = 0; i < g_npeers; ++i) {
    if (g_peers[i].is_cb_le && g_peers[i].conn) {
      push_cb_le_state_to_conn(g_peers[i].conn, false);
    }
  }
}

static void broadcast_local_event(uint64_t event_code) {
  for (int i = 0; i < g_npeers; ++i) {
    BtPeer* bp = &g_peers[i];
    for (int c = 0; c < bp->n_local_cbids; ++c) {
      xpc_object_t args = xpc_dictionary_create(NULL, NULL, 0);
      xpc_dictionary_set_uint64(args, "kCBMsgArgLocalDeviceID", bp->local_dev_id);
      xpc_dictionary_set_uint64(args, "kCBMsgArgID", bp->local_cbids[c]);
      xpc_dictionary_set_uint64(args, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(args, "kCBMsgArgEvent", event_code);
      send_xpc_event(bp->conn, "kCBMsgIdLocalDeviceStatusEvent", args);
      xpc_release(args);
    }
  }
}

static void broadcast_discovery_event_idx(int dev_idx, uint64_t ev_code) {
  if (dev_idx < 0 || dev_idx >= g_ndevs) return;
  for (int i = 0; i < g_npeers; ++i) {
    BtPeer* bp = &g_peers[i];
    uint64_t dhandle = peer_dev_handle(bp, dev_idx);
    for (int a = 0; a < bp->n_disc_agents; ++a) {
      if (!bp->disc_agents[a].scanning) continue;
      xpc_object_t args = xpc_dictionary_create(NULL, NULL, 0);
      xpc_dictionary_set_uint64(args, "kCBMsgArgDiscoveryAgentID", bp->disc_agents[a].agent_id);
      xpc_dictionary_set_uint64(args, "kCBMsgArgID", bp->disc_agents[a].cbid);
      xpc_dictionary_set_uint64(args, "kCBMsgArgBTDevice", dhandle);
      xpc_dictionary_set_uint64(args, "kCBMsgArgEvent", ev_code);
      xpc_dictionary_set_uint64(args, "kCBMsgArgAttributes", 0xFFFFFFFFULL);
      send_xpc_event(bp->conn, "kCBMsgIdDiscoveryAgentDiscoveryEvent", args);
      xpc_release(args);
    }
  }
}

static void broadcast_service_event_idx(int dev_idx) {
  if (dev_idx < 0 || dev_idx >= g_ndevs) return;
  const BtDev* d = &g_devs[dev_idx];
  uint64_t mask = d->carplay ? 0xFFFFFFFFULL : 0x0001801BULL;
  for (int i = 0; i < g_npeers; ++i) {
    BtPeer* bp = &g_peers[i];
    uint64_t dhandle = peer_dev_handle(bp, dev_idx);
    for (int c = 0; c < bp->n_service_cbids; ++c) {
      xpc_object_t args = xpc_dictionary_create(NULL, NULL, 0);
      xpc_dictionary_set_uint64(args, "kCBMsgArgSessionID", bp->session_id);
      xpc_dictionary_set_uint64(args, "kCBMsgArgID", bp->service_cbids[c]);
      xpc_dictionary_set_uint64(args, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(args, "kCBMsgArgBTDevice", dhandle);
      xpc_dictionary_set_uint64(args, "kCBMsgArgServiceMask", mask);
      xpc_dictionary_set_uint64(args, "kCBMsgArgEventType", d->connected ? 0ULL : 1ULL);
      xpc_dictionary_set_uint64(args, "kCBMsgArgEvent", d->connected ? 11ULL : 12ULL);
      send_xpc_event(bp->conn, "kCBMsgIdServiceEvent", args);
      xpc_release(args);
    }
  }
}

static void broadcast_accessory_event_idx(int dev_idx) {
  if (dev_idx < 0 || dev_idx >= g_ndevs) return;
  const BtDev* d = &g_devs[dev_idx];
  for (int i = 0; i < g_npeers; ++i) {
    BtPeer* bp = &g_peers[i];
    uint64_t dhandle = peer_dev_handle(bp, dev_idx);
    for (int c = 0; c < bp->n_accessory_cbids; ++c) {
      xpc_object_t args = xpc_dictionary_create(NULL, NULL, 0);
      xpc_dictionary_set_uint64(args, "kCBMsgArgAccessoryManagerID", bp->accessory_mgr_id);
      xpc_dictionary_set_uint64(args, "kCBMsgArgID", bp->accessory_cbids[c]);
      xpc_dictionary_set_uint64(args, "kCBMsgArgBTDevice", dhandle);
      xpc_dictionary_set_uint64(args, "kCBMsgArgEvent", d->connected ? 1ULL : 2ULL);
      xpc_dictionary_set_uint64(args, "kCBMsgArgResult", 0);
      send_xpc_event(bp->conn, "kCBMsgIdAccessoryEvent", args);
      xpc_release(args);
    }
  }
}

static int find_dev_idx_by_mac_id(uint64_t mac_id) {
  for (int i = 0; i < g_ndevs; ++i) {
    if (g_devs[i].mac_id == mac_id) return i;
  }
  return -1;
}

static BtDev* resolve_dev_handle(uint64_t handle, int* out_idx, char out_mac[18]) {
  uint64_t low = handle & 0xFFFFULL;
  if ((handle & 0xFFFFFFFF00000000ULL) == 0 && low >= DEV_HANDLE_BASE) {
    int idx = (int)(low - DEV_HANDLE_BASE);
    if (idx >= 0 && idx < g_ndevs) {
      if (out_idx) *out_idx = idx;
      if (out_mac) strncpy(out_mac, g_devs[idx].mac, 18);
      return &g_devs[idx];
    }
  }
  int idx = find_dev_idx_by_mac_id(handle);
  if (idx >= 0) {
    if (out_idx) *out_idx = idx;
    if (out_mac) strncpy(out_mac, g_devs[idx].mac, 18);
    return &g_devs[idx];
  }
  if (out_idx) *out_idx = -1;
  if (out_mac) id_to_mac_str(handle, out_mac);
  return NULL;
}

static int upsert_dev_fields(const char* mac, int bonded, int connected, uint32_t bt_class,
                             int carplay, int rssi, const char* name, bool emit_events) {
  uint64_t mac_id = mac_str_to_id(mac, NULL);
  int idx = find_dev_idx_by_mac_id(mac_id);
  bool is_new = false;
  int prev_bonded = 0, prev_conn = 0, prev_carplay = 0;
  uint32_t prev_cls = 0;
  char prev_name[128] = {0};
  BtDev* d = NULL;
  if (idx < 0) {
    if (g_ndevs >= MAX_BT_DEVS) return -1;
    idx = g_ndevs++;
    d = &g_devs[idx];
    memset(d, 0, sizeof *d);
    d->mac_id = mac_id;
    id_to_mac_str(mac_id, d->mac);
    is_new = true;
  } else {
    d = &g_devs[idx];
    prev_bonded = d->bonded;
    prev_conn = d->connected;
    prev_carplay = d->carplay;
    prev_cls = d->bt_class;
    strncpy(prev_name, d->name, sizeof(prev_name) - 1);
  }
  uint32_t eff_cls = bt_class ? bt_class : 0x0408u;
  d->bonded = bonded;
  d->connected = connected;
  d->bt_class = eff_cls;
  d->carplay = carplay;
  d->rssi = rssi;
  if (name && name[0]) {
    strncpy(d->name, name, sizeof(d->name) - 1);
    d->name[sizeof(d->name) - 1] = '\0';
  } else if (!d->name[0]) {
    strncpy(d->name, d->mac, sizeof(d->name) - 1);
  }
  bool state_changed = is_new || (prev_bonded != bonded) || (prev_conn != connected) ||
                       (prev_carplay != carplay) || (prev_cls != eff_cls) ||
                       (strcmp(prev_name, d->name) != 0);
  if (emit_events) {
    // Emit DiscoveryEvent ONLY on new device or real metadata/state transition — never on pure RSSI jitter!
    if (state_changed && (is_new || g_scanning)) {
      broadcast_discovery_event_idx(idx, is_new ? 0ULL : 2ULL);
    }
    if (!is_new && prev_bonded != bonded) {
      broadcast_local_event(4ULL);  // BT_LOCAL_DEVICE_PAIRING_STATUS_CHANGED
    }
    if ((is_new && connected) || (!is_new && prev_conn != connected)) {
      broadcast_service_event_idx(idx);
      broadcast_accessory_event_idx(idx);
      broadcast_local_event(5ULL);  // BT_LOCAL_DEVICE_CONNECTION_STATUS_CHANGED
    }
  }
  if (d->carplay && d->connected && g_bt_enabled) {
    maybe_start_carplay_bridge(d);
  } else if (!d->connected) {
    stop_carplay_bridge_for_mac(d->mac);
  }
  return idx;
}

static void parse_dev_line(const char* rest, bool emit_events) {
  char mac[32] = {0}, cls_hex[32] = {0};
  int bonded = 0, connected = 0, carplay = 0, rssi = -60, consumed = 0;
  if (sscanf(rest, "%31s %d %d %31s %d %d %n", mac, &bonded, &connected, cls_hex, &carplay, &rssi, &consumed) >= 6) {
    const char* name = rest + consumed;
    while (*name == ' ') name++;
    uint32_t bt_cls = (uint32_t)strtoul(cls_hex, NULL, 16);
    upsert_dev_fields(mac, bonded, connected, bt_cls, carplay, rssi, name, emit_events);
  }
}

static int host_cmd_one_line(const char* cmd, char* out, size_t cap) {
  pthread_mutex_lock(&g_cmd_lock);
  int fd = connect_host_bt();
  if (fd < 0) {
    pthread_mutex_unlock(&g_cmd_lock);
    return -1;
  }
  char req[512];
  int n = snprintf(req, sizeof req, "%s\n", cmd);
  if (n > 0 && n < (int)sizeof req) (void)send(fd, req, (size_t)n, 0);
  size_t total = 0;
  ssize_t r;
  while (total + 1 < cap && (r = recv(fd, out + total, cap - 1 - total, 0)) > 0) {
    total += (size_t)r;
    char* nl = (char*)memchr(out, '\n', total);
    if (nl) {
      *nl = '\0';
      if (nl > out && nl[-1] == '\r') nl[-1] = '\0';
      break;
    }
  }
  out[total] = '\0';
  close(fd);
  pthread_mutex_unlock(&g_cmd_lock);
  return 0;
}

static void update_local_mac(const char* s) {
  if (!s) return;
  while (*s == ' ') s++;
  if (strlen(s) >= 17 && s[2] == ':' && s[5] == ':' && s[8] == ':' && s[11] == ':' && s[14] == ':') {
    if (strncmp(s, "00:00:00:00:00:00", 17) != 0 &&
        strncmp(s, "02:00:00:00:00:00", 17) != 0) {
      memcpy(g_local_mac, s, 17);
      g_local_mac[17] = '\0';
    }
  }
}

static void refresh_state_from_host_ex(bool force) {
  uint64_t now = now_mono_ms();
  if (!force) {
    if (g_sub_connected && strncmp(g_local_mac, "02:00:00:00:00:", 15) != 0) return;
    if (now > 0 && g_last_state_sync_ms > 0 && (now - g_last_state_sync_ms) < 3000ULL) return;
  }
  char line[512];
  if (host_cmd_one_line("STATE", line, sizeof line) == 0 && strncmp(line, "OK STATE ", 9) == 0) {
    int present = 1, enabled = 1, p1 = 1, p2 = 1, consumed = 0;
    if (sscanf(line + 9, "%d %d %d %d %n", &present, &enabled, &p1, &p2, &consumed) >= 2) {
      g_bt_enabled = enabled ? 1 : 0;
      const char* nm = line + 9 + consumed;
      while (*nm == ' ') nm++;
      if (*nm) {
        strncpy(g_adapter_name, nm, sizeof(g_adapter_name) - 1);
        g_adapter_name[sizeof(g_adapter_name) - 1] = '\0';
      }
      g_last_state_sync_ms = now_mono_ms();
    }
  }
  if (strncmp(g_local_mac, "02:00:00:00:00:", 15) == 0) {
    char mline[128];
    if (host_cmd_one_line("LOCAL_ADDR", mline, sizeof mline) == 0 &&
        strncmp(mline, "OK LOCAL_ADDR ", 14) == 0) {
      update_local_mac(mline + 14);
    }
  }
}

static void refresh_state_from_host(void) {
  refresh_state_from_host_ex(false);
}

static void refresh_devices_from_host_ex(bool force) {
  uint64_t now = now_mono_ms();
  if (!force) {
    if (g_sub_connected) return;
    if (now > 0 && g_last_devs_sync_ms > 0 && (now - g_last_devs_sync_ms) < 3000ULL) return;
  }
  pthread_mutex_lock(&g_cmd_lock);
  int fd = connect_host_bt();
  if (fd < 0) {
    pthread_mutex_unlock(&g_cmd_lock);
    return;
  }
  (void)send(fd, "DEVICES\n", 8, 0);
  static char buf[16384];
  size_t total = 0;
  ssize_t r;
  while (total + 1 < sizeof buf && (r = recv(fd, buf + total, sizeof buf - 1 - total, 0)) > 0) {
    total += (size_t)r;
    buf[total] = '\0';
    if (strstr(buf, "OK DEVICES") || strstr(buf, "ERR ")) break;
  }
  close(fd);
  pthread_mutex_unlock(&g_cmd_lock);

  char* p = buf;
  while (*p) {
    char* nl = strchr(p, '\n');
    if (nl) *nl = '\0';
    size_t l = strlen(p);
    if (l > 0 && p[l - 1] == '\r') p[l - 1] = '\0';
    if (strncmp(p, "DEV ", 4) == 0) {
      parse_dev_line(p + 4, false);
    }
    if (!nl) break;
    p = nl + 1;
  }
  g_last_devs_sync_ms = now_mono_ms();
}

static void refresh_devices_from_host(void) {
  refresh_devices_from_host_ex(false);
}

static void* subscribe_thread_main(void* arg) {
  (void)arg;
  char rx[4096];
  for (;;) {
    int fd = connect_host_bt();
    if (fd < 0) {
      g_sub_connected = 0;
      sleep(2);
      continue;
    }
    (void)send(fd, "SUBSCRIBE\n", 10, 0);
    size_t used = 0;
    for (;;) {
      ssize_t r = recv(fd, rx + used, sizeof(rx) - 1 - used, 0);
      if (r <= 0) break;
      used += (size_t)r;
      rx[used] = '\0';
      char* start = rx;
      char* nl;
      while ((nl = strchr(start, '\n')) != NULL) {
        *nl = '\0';
        if (nl > start && nl[-1] == '\r') nl[-1] = '\0';
        if (strcmp(start, "OK SUBSCRIBE") == 0) {
          uint64_t ts = now_mono_ms();
          g_last_state_sync_ms = ts;
          g_last_devs_sync_ms = ts;
          g_sub_connected = 1;
        } else if (strncmp(start, "EVENT_LOCAL_ADDR ", 17) == 0) {
          g_sub_connected = 1;
          update_local_mac(start + 17);
        } else if (strncmp(start, "EVENT_IAP2_INBOUND ", 19) == 0) {
          g_sub_connected = 1;
          const char* raw_mac = start + 19;
          while (*raw_mac == ' ') raw_mac++;
          if (strlen(raw_mac) >= 17) {
            uint64_t inb_seq = 0;
            const char* seq_p = raw_mac + 17;
            while (*seq_p == ' ') seq_p++;
            if (*seq_p >= '0' && *seq_p <= '9') {
              inb_seq = (uint64_t)strtoul(seq_p, NULL, 10);
            }
            char* mcopy = (char*)malloc(18);
            if (mcopy) {
              memcpy(mcopy, raw_mac, 17);
              mcopy[17] = '\0';
              dispatch_async(g_bt_q, ^{
                int already_handling = prepare_inbound_carplay_bridge(mcopy, inb_seq);
                uint64_t mid = mac_str_to_id(mcopy, NULL);
                int idx = mid ? find_dev_idx_by_mac_id(mid) : -1;
                if (idx < 0 && mid) {
                  idx = upsert_dev_fields(mcopy, 1, 1, 0x0408u, 1, -55, mcopy, true);
                }
                if (idx >= 0) {
                  g_devs[idx].connected = 1;
                  g_devs[idx].carplay = 1;
                  if (g_bt_enabled && !already_handling) {
                    maybe_start_carplay_bridge_ex(&g_devs[idx], true);
                  }
                  broadcast_service_event_idx(idx);
                  broadcast_accessory_event_idx(idx);
                  broadcast_local_event(5ULL);
                }
                free(mcopy);
              });
            }
          }
        } else if (strncmp(start, "EVENT_ADAPTER ", 14) == 0 || strncmp(start, "EVENT_DEV ", 10) == 0) {
          g_sub_connected = 1;
          size_t slen = strlen(start) + 1;
          char* copy = (char*)malloc(slen);
          if (copy) {
            memcpy(copy, start, slen);
            dispatch_async(g_bt_q, ^{
              uint64_t ts = now_mono_ms();
              if (strncmp(copy, "EVENT_ADAPTER ", 14) == 0) {
                g_last_state_sync_ms = ts;
                int en = 1, c = 0;
                if (sscanf(copy + 14, "%d %n", &en, &c) >= 1) {
                  int changed = (g_bt_enabled != (en ? 1 : 0));
                  g_bt_enabled = en ? 1 : 0;
                  const char* nm = copy + 14 + c;
                  while (*nm == ' ') nm++;
                  if (*nm) {
                    strncpy(g_adapter_name, nm, sizeof(g_adapter_name) - 1);
                    g_adapter_name[sizeof(g_adapter_name) - 1] = '\0';
                  }
                  if (!g_bt_enabled) {
                    stop_all_carplay_bridges();
                  }
                  if (changed) {
                    broadcast_local_event(0ULL);
                    broadcast_cb_le_state();
                  }
                }
              } else if (strncmp(copy, "EVENT_DEV ", 10) == 0) {
                g_last_devs_sync_ms = ts;
                parse_dev_line(copy + 10, true);
              }
              free(copy);
            });
          }
        }
        start = nl + 1;
      }
      size_t rem = used - (size_t)(start - rx);
      if (rem > 0 && start != rx) memmove(rx, start, rem);
      used = rem;
      if (used >= sizeof(rx) - 2) used = 0;
    }
    g_sub_connected = 0;
    close(fd);
    sleep(1);
  }
  return NULL;
}

static void* pty_relay_worker(void* arg) {
  RelayPair* rp = (RelayPair*)arg;
  uint8_t buf[2048];
  for (;;) {
    ssize_t n = read(rp->fd_a, buf, sizeof buf);
    if (n <= 0) break;
    size_t off = 0;
    while (off < (size_t)n) {
      ssize_t w = write(rp->fd_b, buf + off, (size_t)n - off);
      if (w <= 0) goto done;
      off += (size_t)w;
    }
  }
done:
  if (rp->close_on_exit) {
    shutdown(rp->fd_b, SHUT_RDWR);
    close(rp->fd_a);
    close(rp->fd_b);
  } else {
    shutdown(rp->fd_b, SHUT_RDWR);
  }
  free(rp);
  return NULL;
}

static int open_carplay_com_port(const char* mac_str, char out_pty[128]) {
  int master_fd = -1, slave_fd = -1;
  out_pty[0] = '\0';
  if (openpty(&master_fd, &slave_fd, out_pty, NULL, NULL) != 0 || master_fd < 0) {
    return -1;
  }
  close(slave_fd);

  int tcp_fd = connect_host_bt();
  if (tcp_fd < 0) {
    return 0;
  }
  char hdr[160];
  int hn = snprintf(hdr, sizeof hdr, "RFCOMM_RAW %s 00000000-deca-fade-deca-deafdecacaff\n", mac_str);
  (void)send(tcp_fd, hdr, (size_t)hn, 0);

  char status[128];
  size_t st_len = 0;
  while (st_len + 1 < sizeof status) {
    char ch;
    ssize_t r = recv(tcp_fd, &ch, 1, 0);
    if (r <= 0) break;
    if (ch == '\n') break;
    if (ch != '\r') status[st_len++] = ch;
  }
  status[st_len] = '\0';
  if (strncmp(status, "OK RFCOMM_RAW", 13) != 0) {
    close(tcp_fd);
    return 0;
  }

  RelayPair* p2t = (RelayPair*)calloc(1, sizeof(RelayPair));
  RelayPair* t2p = (RelayPair*)calloc(1, sizeof(RelayPair));
  if (p2t && t2p) {
    p2t->fd_a = master_fd;
    p2t->fd_b = tcp_fd;
    p2t->close_on_exit = 0;
    t2p->fd_a = tcp_fd;
    t2p->fd_b = master_fd;
    t2p->close_on_exit = 1;
    pthread_t th1, th2;
    if (pthread_create(&th1, NULL, pty_relay_worker, p2t) == 0) pthread_detach(th1);
    if (pthread_create(&th2, NULL, pty_relay_worker, t2p) == 0) pthread_detach(th2);
  }
  return 0;
}

// ============================================================================
// Wireless CarPlay iAP2 <-> CoreAccessories (ACCTransportClient) Bridge
// ============================================================================
// On iOS 27.2.1, accessoryd (com.apple.accessories.transport-server) has no built-in
// Bluetooth transport plugin; bluetoothd (replaced by idroid-bt) bridges Bluetooth Classic
// RFCOMM iAP2 streams into accessoryd using CoreAccessories' ACCTransportClient API.

// iOS 27 CoreAccessories enum values (verified from dyld_shared_cache_arm64e.73 & bluetoothd 0x1007a45c0..0x1007a4640):
// ACCConnection_Type_t: 0=Virtual, 1=Lightning, 2=Bluetooth, 6=USB
// ACCTransportType_t:   0=USBDeviceMode, 2=BluetoothClassic, 3=BluetoothLE, 4=AirPlay
// ACCEndpoint_Protocol_t: 0=None (auto-detect -> triggers accessoryd iAP2 detect FF 55 02 00 EE 10), 3=iAP1, 4=iAP2
#define MAX_CARPLAY_BRIDGES 4
#define kCFStringEncodingUTF8_ 0x08000100U
#define ACC_CONN_TYPE_BLUETOOTH 2
#define ACC_TRANSPORT_BLUETOOTH_CLASSIC 2
#define ACC_PROTOCOL_AUTODETECT_IAP2 0

typedef struct {
  int in_use;
  int active;
  int thread_running;
  int stop_requested;
  int connecting_rfcomm;
  int pending_retry_signal;
  int auto_retry_count;
  int tcp_fd;
  char mac[18];
  uint64_t claimed_inbound_seq;
  uint64_t pending_inbound_seq;
  uint64_t started_ms;
  uint64_t last_attempt_ms;
  pthread_t worker_tid;
  pthread_mutex_t tx_lock;
} CarPlayBridgeSlot;

static pthread_mutex_t g_cp_lock;
static CarPlayBridgeSlot g_cp_slots[MAX_CARPLAY_BRIDGES];

static int g_acc_resolved = 0;
static int g_acc_ok = 0;
static int g_acc_use_c_api = 0;
static void* (*fn_acc_createConnection)(int, void*) = NULL;
static void* (*fn_acc_createEndpoint)(void*, int, int, void*, void*, int) = NULL;
static int (*fn_acc_processIncomingData)(void*, void*) = NULL;
static int (*fn_acc_destroyConnection)(void*) = NULL;
static void* (*fn_objc_getClass)(const char*) = NULL;
static void* (*fn_sel_registerName)(const char*) = NULL;
static void (*fn_objc_msgSend_raw)(void) = NULL;
static void* (*fn_objc_autoreleasePoolPush)(void) = NULL;
static void (*fn_objc_autoreleasePoolPop)(void*) = NULL;
static void* (*fn_CFStringCreateWithCString)(void*, const char*, uint32_t) = NULL;
static void* (*fn_CFDataCreate)(void*, const uint8_t*, long) = NULL;
static const uint8_t* (*fn_CFDataGetBytePtr)(void*) = NULL;
static long (*fn_CFDataGetLength)(void*) = NULL;
static void* (*fn_CFRetain)(void*) = NULL;
static void (*fn_CFRelease)(void*) = NULL;

static void* g_cls_ACCTransportClient = NULL;
static void* g_sel_sharedClient = NULL;
static void* g_sel_createConn = NULL;
static void* g_sel_createEndpoint = NULL;
static void* g_sel_processIncoming = NULL;
static void* g_sel_destroyConn = NULL;

static int ensure_core_accessories_loaded(void) {
  if (g_acc_resolved) return g_acc_ok;
  g_acc_resolved = 1;

  void* h_objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_LAZY);
  void* h_cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
  void* h_ca = dlopen("/System/Library/PrivateFrameworks/CoreAccessories.framework/CoreAccessories", RTLD_LAZY);
  if (!h_objc || !h_cf || !h_ca) return 0;

  fn_objc_autoreleasePoolPush = (void* (*)(void))dlsym(h_objc, "objc_autoreleasePoolPush");
  fn_objc_autoreleasePoolPop = (void (*)(void*))dlsym(h_objc, "objc_autoreleasePoolPop");

  fn_CFStringCreateWithCString = (void* (*)(void*, const char*, uint32_t))dlsym(h_cf, "CFStringCreateWithCString");
  fn_CFDataCreate = (void* (*)(void*, const uint8_t*, long))dlsym(h_cf, "CFDataCreate");
  fn_CFDataGetBytePtr = (const uint8_t* (*)(void*))dlsym(h_cf, "CFDataGetBytePtr");
  fn_CFDataGetLength = (long (*)(void*))dlsym(h_cf, "CFDataGetLength");
  fn_CFRetain = (void* (*)(void*))dlsym(h_cf, "CFRetain");
  fn_CFRelease = (void (*)(void*))dlsym(h_cf, "CFRelease");

  if (!fn_CFStringCreateWithCString || !fn_CFDataCreate || !fn_CFDataGetBytePtr ||
      !fn_CFDataGetLength || !fn_CFRetain || !fn_CFRelease) {
    return 0;
  }

  // Prefer the exact C API used by Apple's /usr/sbin/bluetoothd (0x1007a45c0..0x1007a526c).
  fn_acc_createConnection = (void* (*)(int, void*))dlsym(h_ca, "acc_transportClient_createConnection");
  fn_acc_createEndpoint = (void* (*)(void*, int, int, void*, void*, int))dlsym(h_ca, "acc_transportClient_createEndpoint");
  fn_acc_processIncomingData = (int (*)(void*, void*))dlsym(h_ca, "acc_transportClient_processIncomingData");
  fn_acc_destroyConnection = (int (*)(void*))dlsym(h_ca, "acc_transportClient_destroyConnection");
  if (fn_acc_createConnection && fn_acc_createEndpoint &&
      fn_acc_processIncomingData && fn_acc_destroyConnection) {
    g_acc_use_c_api = 1;
    g_acc_ok = 1;
    return 1;
  }

  fn_objc_getClass = (void* (*)(const char*))dlsym(h_objc, "objc_getClass");
  fn_sel_registerName = (void* (*)(const char*))dlsym(h_objc, "sel_registerName");
  fn_objc_msgSend_raw = (void (*)(void))dlsym(h_objc, "objc_msgSend");
  if (!fn_objc_getClass || !fn_sel_registerName || !fn_objc_msgSend_raw) return 0;

  g_cls_ACCTransportClient = fn_objc_getClass("ACCTransportClient");
  if (!g_cls_ACCTransportClient) return 0;

  g_sel_sharedClient = fn_sel_registerName("sharedClient");
  g_sel_createConn = fn_sel_registerName("createConnectionWithType:andIdentifier:");
  g_sel_createEndpoint = fn_sel_registerName(
      "createEndpointWithTransportType:andProtocol:andIdentifier:andDataOutHandler:forConnectionWithUUID:publishConnection:");
  g_sel_processIncoming = fn_sel_registerName("processIncomingData:forEndpointWithUUID:");
  g_sel_destroyConn = fn_sel_registerName("destroyConnectionWithUUID:");

  if (!g_sel_sharedClient || !g_sel_createConn || !g_sel_createEndpoint ||
      !g_sel_processIncoming || !g_sel_destroyConn) {
    return 0;
  }
  g_acc_ok = 1;
  return 1;
}

static void carplay_slot_write_rfcomm(CarPlayBridgeSlot* slot, const uint8_t* data, size_t len) {
  if (!slot || !data || !len) return;
  pthread_mutex_lock(&slot->tx_lock);
  int fd = slot->tcp_fd;
  if (fd >= 0 && slot->active) {
    size_t off = 0;
    while (off < len) {
      ssize_t w = send(fd, data + off, len - off, 0);
      if (w <= 0) break;
      off += (size_t)w;
    }
  }
  pthread_mutex_unlock(&slot->tx_lock);
}

static int open_host_rfcomm_raw(CarPlayBridgeSlot* slot, const char* mac_str, uint64_t* out_claimed_seq) {
  if (out_claimed_seq) *out_claimed_seq = 0;
  int tcp_fd = connect_host_bt();
  if (tcp_fd < 0) return -1;
  pthread_mutex_lock(&slot->tx_lock);
  if (slot->stop_requested || !slot->active) {
    pthread_mutex_unlock(&slot->tx_lock);
    close(tcp_fd);
    return -1;
  }
  slot->tcp_fd = tcp_fd;
  pthread_mutex_unlock(&slot->tx_lock);

  char hdr[160];
  int hn = snprintf(hdr, sizeof hdr, "RFCOMM_RAW %s 00000000-deca-fade-deca-deafdecacaff\n", mac_str);
  if (send(tcp_fd, hdr, (size_t)hn, 0) != (ssize_t)hn) {
    pthread_mutex_lock(&slot->tx_lock);
    if (slot->tcp_fd == tcp_fd) slot->tcp_fd = -1;
    pthread_mutex_unlock(&slot->tx_lock);
    close(tcp_fd);
    return -1;
  }
  char status[128];
  size_t st_len = 0;
  while (st_len + 1 < sizeof status) {
    char ch;
    ssize_t r = recv(tcp_fd, &ch, 1, 0);
    if (r <= 0) break;
    if (ch == '\n') break;
    if (ch != '\r') status[st_len++] = ch;
  }
  status[st_len] = '\0';
  if (strncmp(status, "OK RFCOMM_RAW", 13) != 0) {
    pthread_mutex_lock(&slot->tx_lock);
    if (slot->tcp_fd == tcp_fd) slot->tcp_fd = -1;
    pthread_mutex_unlock(&slot->tx_lock);
    close(tcp_fd);
    return -1;
  }
  if (out_claimed_seq && status[13] == ' ') {
    *out_claimed_seq = (uint64_t)strtoul(status + 14, NULL, 10);
  }
  return tcp_fd;
}

static void maybe_start_carplay_bridge_ex(const BtDev* d, bool force);

static void* carplay_bridge_worker(void* arg) {
  CarPlayBridgeSlot* slot = (CarPlayBridgeSlot*)arg;
  char mac[18];
  pthread_mutex_lock(&g_cp_lock);
  strncpy(mac, slot->mac, sizeof(mac) - 1);
  mac[sizeof(mac) - 1] = '\0';
  slot->connecting_rfcomm = 1;
  pthread_mutex_unlock(&g_cp_lock);

  uint64_t claimed_seq = 0;
  int tcp_fd = open_host_rfcomm_raw(slot, mac, &claimed_seq);
  if (tcp_fd < 0) {
    int retry_pending = 0;
    pthread_mutex_lock(&g_cp_lock);
    if (slot->active && !slot->stop_requested &&
        (slot->pending_inbound_seq != 0 || slot->pending_retry_signal != 0)) {
      slot->pending_inbound_seq = 0;
      slot->pending_retry_signal = 0;
      retry_pending = 1;
    }
    pthread_mutex_unlock(&g_cp_lock);
    if (retry_pending) {
      tcp_fd = open_host_rfcomm_raw(slot, mac, &claimed_seq);
    }
  }

  int sched_followup_num = 0;
  pthread_mutex_lock(&g_cp_lock);
  slot->connecting_rfcomm = 0;
  slot->pending_retry_signal = 0;
  int keep_going = (tcp_fd >= 0 && slot->active && !slot->stop_requested);
  if (keep_going) {
    slot->auto_retry_count = 0;
    slot->claimed_inbound_seq = claimed_seq;
    if (claimed_seq != 0 && slot->pending_inbound_seq <= claimed_seq) {
      slot->pending_inbound_seq = 0;
    }
    slot->started_ms = now_mono_ms();
  } else {
    slot->active = 0;
    if (!slot->stop_requested) {
      slot->last_attempt_ms = now_mono_ms();
      if (slot->auto_retry_count < 2) {
        slot->auto_retry_count += 1;
        sched_followup_num = slot->auto_retry_count;
      }
    }
  }
  pthread_mutex_unlock(&g_cp_lock);

  if (!keep_going) {
    if (tcp_fd >= 0) {
      pthread_mutex_lock(&slot->tx_lock);
      if (slot->tcp_fd == tcp_fd) slot->tcp_fd = -1;
      pthread_mutex_unlock(&slot->tx_lock);
      close(tcp_fd);
    }
    // Bounded 2-shot follow-up (+1.5s / +3.5s) for headunits (e.g. Toyota Hangsheng) whose
    // iAP2 RFCOMM server finishes initializing 1-3s after Classic ACL/HFP/A2DP connect.
    if (sched_followup_num > 0 && g_bt_q) {
      char* mcopy = (char*)malloc(18);
      if (mcopy) {
        memcpy(mcopy, mac, 18);
        int64_t delay_ns = (sched_followup_num == 1) ? 1500000000LL : 3500000000LL;
        dispatch_after(dispatch_time(0ULL, delay_ns), g_bt_q, ^{
          uint64_t mid = mac_str_to_id(mcopy, NULL);
          int idx = mid ? find_dev_idx_by_mac_id(mid) : -1;
          if (idx >= 0 && g_bt_enabled && g_devs[idx].connected && g_devs[idx].carplay) {
            maybe_start_carplay_bridge_ex(&g_devs[idx], true);
          }
          free(mcopy);
        });
      }
    }
    return NULL;
  }

  pthread_mutex_lock(&slot->tx_lock);
  slot->tcp_fd = tcp_fd;
  pthread_mutex_unlock(&slot->tx_lock);

  if (!ensure_core_accessories_loaded()) {
    pthread_mutex_lock(&slot->tx_lock);
    slot->tcp_fd = -1;
    pthread_mutex_unlock(&slot->tx_lock);
    close(tcp_fd);
    pthread_mutex_lock(&g_cp_lock);
    slot->active = 0;
    pthread_mutex_unlock(&g_cp_lock);
    return NULL;
  }

  void* setup_pool = fn_objc_autoreleasePoolPush ? fn_objc_autoreleasePoolPush() : NULL;
  void* (*msg_id0)(void*, void*) = (void* (*)(void*, void*))fn_objc_msgSend_raw;
  void* (*msg_create_conn)(void*, void*, int, void*) =
      (void* (*)(void*, void*, int, void*))fn_objc_msgSend_raw;
  void* (*msg_create_ep)(void*, void*, int, int, void*, void*, void*, int) =
      (void* (*)(void*, void*, int, int, void*, void*, void*, int))fn_objc_msgSend_raw;
  int (*msg_proc_in)(void*, void*, void*, void*) =
      (int (*)(void*, void*, void*, void*))fn_objc_msgSend_raw;
  int (*msg_destroy_conn)(void*, void*, void*) =
      (int (*)(void*, void*, void*))fn_objc_msgSend_raw;

  void* client = (!g_acc_use_c_api && msg_id0) ? msg_id0(g_cls_ACCTransportClient, g_sel_sharedClient) : NULL;
  void* mac_cfstr = fn_CFStringCreateWithCString(NULL, mac, kCFStringEncodingUTF8_);
  void* conn_uuid = NULL;
  void* ep_uuid = NULL;

  // Verified from bluetoothd 0x1007a48d0 & CoreAccessories 0x2055d0930:
  // block args are (CFStringRef connectionUUID, CFStringRef endpointUUID, CFDataRef outgoingData).
  void (^data_out_handler)(void*, void*, void*) = ^(void* c_uuid, void* e_uuid, void* out_data) {
    (void)c_uuid;
    (void)e_uuid;
    if (!out_data) return;
    const uint8_t* bytes = fn_CFDataGetBytePtr(out_data);
    long len = fn_CFDataGetLength(out_data);
    if (bytes && len > 0) {
      carplay_slot_write_rfcomm(slot, bytes, (size_t)len);
    }
  };

  if (g_acc_use_c_api && mac_cfstr) {
    // acc_transportClient_createConnection / createEndpoint return +1 retained CFStringRefs.
    conn_uuid = fn_acc_createConnection(ACC_CONN_TYPE_BLUETOOTH, mac_cfstr);
    if (conn_uuid) {
      ep_uuid = fn_acc_createEndpoint(
          conn_uuid,
          ACC_TRANSPORT_BLUETOOTH_CLASSIC,
          ACC_PROTOCOL_AUTODETECT_IAP2,
          NULL /* identifier = NULL per bluetoothd 0x1007a4638 */,
          (void*)data_out_handler,
          1 /* announce = true */);
    }
  } else if (client && mac_cfstr) {
    void* raw_conn = msg_create_conn(client, g_sel_createConn, ACC_CONN_TYPE_BLUETOOTH, mac_cfstr);
    if (raw_conn) {
      conn_uuid = fn_CFRetain(raw_conn);
      void* raw_ep = msg_create_ep(
          client,
          g_sel_createEndpoint,
          ACC_TRANSPORT_BLUETOOTH_CLASSIC,
          ACC_PROTOCOL_AUTODETECT_IAP2,
          NULL,
          (void*)data_out_handler,
          conn_uuid,
          1 /* publishConnection = YES */);
      if (raw_ep) {
        ep_uuid = fn_CFRetain(raw_ep);
      }
    }
  }
  if (setup_pool && fn_objc_autoreleasePoolPop) fn_objc_autoreleasePoolPop(setup_pool);

  if (conn_uuid && ep_uuid && (g_acc_use_c_api || client)) {
    uint8_t rx_buf[4096];
    for (;;) {
      ssize_t n = recv(tcp_fd, rx_buf, sizeof rx_buf, 0);
      if (n <= 0) break;
      void* iter_pool = fn_objc_autoreleasePoolPush ? fn_objc_autoreleasePoolPush() : NULL;
      void* cf_data = fn_CFDataCreate(NULL, rx_buf, (long)n);
      if (cf_data) {
        if (g_acc_use_c_api) {
          (void)fn_acc_processIncomingData(cf_data, ep_uuid);
        } else {
          (void)msg_proc_in(client, g_sel_processIncoming, cf_data, ep_uuid);
        }
        fn_CFRelease(cf_data);
      }
      if (iter_pool && fn_objc_autoreleasePoolPop) fn_objc_autoreleasePoolPop(iter_pool);
    }
  }

  void* end_pool = fn_objc_autoreleasePoolPush ? fn_objc_autoreleasePoolPush() : NULL;
  if (conn_uuid) {
    if (g_acc_use_c_api) {
      (void)fn_acc_destroyConnection(conn_uuid);
    } else if (client) {
      (void)msg_destroy_conn(client, g_sel_destroyConn, conn_uuid);
    }
  }
  if (ep_uuid) fn_CFRelease(ep_uuid);
  if (conn_uuid) fn_CFRelease(conn_uuid);
  if (mac_cfstr) fn_CFRelease(mac_cfstr);
  if (end_pool && fn_objc_autoreleasePoolPop) fn_objc_autoreleasePoolPop(end_pool);

  pthread_mutex_lock(&slot->tx_lock);
  if (slot->tcp_fd == tcp_fd) slot->tcp_fd = -1;
  pthread_mutex_unlock(&slot->tx_lock);
  close(tcp_fd);

  pthread_mutex_lock(&g_cp_lock);
  slot->active = 0;
  slot->connecting_rfcomm = 0;
  if (!slot->stop_requested) {
    slot->last_attempt_ms = now_mono_ms();
  }
  pthread_mutex_unlock(&g_cp_lock);
  return NULL;
}

static void maybe_start_carplay_bridge_ex(const BtDev* d, bool force) {
  if (!d || !d->carplay || !d->connected || !d->mac[0]) return;
  uint64_t now = now_mono_ms();
  CarPlayBridgeSlot* target = NULL;
  pthread_t reap_tid = (pthread_t)0;
  int need_reap = 0;

  pthread_mutex_lock(&g_cp_lock);
  for (int i = 0; i < MAX_CARPLAY_BRIDGES; ++i) {
    if (g_cp_slots[i].in_use && strcasecmp(g_cp_slots[i].mac, d->mac) == 0) {
      if (g_cp_slots[i].active) {
        if (g_cp_slots[i].connecting_rfcomm) {
          g_cp_slots[i].pending_retry_signal = 1;
        }
        pthread_mutex_unlock(&g_cp_lock);
        return;
      }
      if (!force && now > 0 && g_cp_slots[i].last_attempt_ms > 0 &&
          (now - g_cp_slots[i].last_attempt_ms) < 100ULL) {
        pthread_mutex_unlock(&g_cp_lock);
        return;
      }
      target = &g_cp_slots[i];
      break;
    }
  }
  if (!target) {
    for (int i = 0; i < MAX_CARPLAY_BRIDGES; ++i) {
      if (!g_cp_slots[i].in_use || !g_cp_slots[i].active) {
        target = &g_cp_slots[i];
        if (!target->in_use) {
          pthread_mutex_init(&target->tx_lock, NULL);
          target->in_use = 1;
        }
        break;
      }
    }
  }
  if (!target) {
    pthread_mutex_unlock(&g_cp_lock);
    return;
  }
  if (target->thread_running) {
    reap_tid = target->worker_tid;
    target->thread_running = 0;
    need_reap = 1;
  }
  strncpy(target->mac, d->mac, sizeof(target->mac) - 1);
  target->mac[sizeof(target->mac) - 1] = '\0';
  target->active = 1;
  target->stop_requested = 0;
  target->connecting_rfcomm = 1;
  target->pending_retry_signal = 0;
  target->claimed_inbound_seq = 0;
  target->pending_inbound_seq = 0;
  target->started_ms = now;
  target->tcp_fd = -1;
  target->last_attempt_ms = now;
  pthread_mutex_unlock(&g_cp_lock);

  if (need_reap) {
    (void)pthread_join(reap_tid, NULL);
  }

  pthread_t th;
  if (pthread_create(&th, NULL, carplay_bridge_worker, target) == 0) {
    pthread_mutex_lock(&g_cp_lock);
    target->worker_tid = th;
    target->thread_running = 1;
    pthread_mutex_unlock(&g_cp_lock);
  } else {
    pthread_mutex_lock(&g_cp_lock);
    target->active = 0;
    target->connecting_rfcomm = 0;
    target->thread_running = 0;
    pthread_mutex_unlock(&g_cp_lock);
  }
}

static void maybe_start_carplay_bridge(const BtDev* d) {
  maybe_start_carplay_bridge_ex(d, false);
}

static void stop_carplay_bridge_for_mac(const char* mac) {
  if (!mac || !mac[0]) return;
  CarPlayBridgeSlot* found = NULL;
  pthread_t join_tid = (pthread_t)0;
  int need_join = 0;
  pthread_mutex_lock(&g_cp_lock);
  for (int i = 0; i < MAX_CARPLAY_BRIDGES; ++i) {
    if (g_cp_slots[i].in_use && strcasecmp(g_cp_slots[i].mac, mac) == 0) {
      g_cp_slots[i].stop_requested = 1;
      if (g_cp_slots[i].active || g_cp_slots[i].thread_running) {
        g_cp_slots[i].active = 0;
        if (g_cp_slots[i].thread_running) {
          join_tid = g_cp_slots[i].worker_tid;
          g_cp_slots[i].thread_running = 0;
          need_join = 1;
        }
        found = &g_cp_slots[i];
      }
      g_cp_slots[i].last_attempt_ms = 0;
      break;
    }
  }
  pthread_mutex_unlock(&g_cp_lock);
  if (found) {
    pthread_mutex_lock(&found->tx_lock);
    int fd = found->tcp_fd;
    if (fd >= 0) shutdown(fd, SHUT_RDWR);
    pthread_mutex_unlock(&found->tx_lock);
  }
  if (need_join) {
    (void)pthread_join(join_tid, NULL);
  }
  if (found) {
    pthread_mutex_lock(&g_cp_lock);
    found->last_attempt_ms = 0;
    found->claimed_inbound_seq = 0;
    found->pending_inbound_seq = 0;
    found->connecting_rfcomm = 0;
    found->pending_retry_signal = 0;
    found->auto_retry_count = 0;
    pthread_mutex_unlock(&g_cp_lock);
  }
}

static int prepare_inbound_carplay_bridge(const char* mac, uint64_t inb_seq) {
  if (!mac || !mac[0]) return 0;
  int need_recycle = 0;
  int already_handling = 0;
  pthread_mutex_lock(&g_cp_lock);
  for (int i = 0; i < MAX_CARPLAY_BRIDGES; ++i) {
    if (g_cp_slots[i].in_use && strcasecmp(g_cp_slots[i].mac, mac) == 0) {
      if (g_cp_slots[i].active) {
        if (inb_seq > 0 && g_cp_slots[i].claimed_inbound_seq == inb_seq) {
          already_handling = 1;
        } else if (g_cp_slots[i].connecting_rfcomm) {
          g_cp_slots[i].pending_inbound_seq = inb_seq;
          already_handling = 1;
        } else {
          need_recycle = 1;
        }
      }
      break;
    }
  }
  pthread_mutex_unlock(&g_cp_lock);
  if (need_recycle) {
    stop_carplay_bridge_for_mac(mac);
  }
  return already_handling;
}

static int should_preserve_carplay_bridge_on_connect(const char* mac, bool is_explicit_user_connect) {
  if (!mac || !mac[0]) return 0;
  int preserve = 0;
  uint64_t now = now_mono_ms();
  pthread_mutex_lock(&g_cp_lock);
  for (int i = 0; i < MAX_CARPLAY_BRIDGES; ++i) {
    if (g_cp_slots[i].in_use && strcasecmp(g_cp_slots[i].mac, mac) == 0) {
      if (g_cp_slots[i].active) {
        if (!is_explicit_user_connect) {
          preserve = 1;
        } else if (g_cp_slots[i].connecting_rfcomm) {
          preserve = 1;
        } else if (g_cp_slots[i].claimed_inbound_seq > 0 &&
                   now > 0 && g_cp_slots[i].started_ms > 0 &&
                   (now - g_cp_slots[i].started_ms) < 8000ULL) {
          preserve = 1;
        }
      }
      break;
    }
  }
  pthread_mutex_unlock(&g_cp_lock);
  return preserve;
}

static void stop_all_carplay_bridges(void) {
  for (int i = 0; i < MAX_CARPLAY_BRIDGES; ++i) {
    CarPlayBridgeSlot* s = NULL;
    pthread_t join_tid = (pthread_t)0;
    int need_join = 0;
    pthread_mutex_lock(&g_cp_lock);
    if (g_cp_slots[i].in_use && (g_cp_slots[i].active || g_cp_slots[i].thread_running)) {
      g_cp_slots[i].stop_requested = 1;
      g_cp_slots[i].active = 0;
      g_cp_slots[i].last_attempt_ms = 0;
      if (g_cp_slots[i].thread_running) {
        join_tid = g_cp_slots[i].worker_tid;
        g_cp_slots[i].thread_running = 0;
        need_join = 1;
      }
      s = &g_cp_slots[i];
    }
    pthread_mutex_unlock(&g_cp_lock);
    if (s) {
      pthread_mutex_lock(&s->tx_lock);
      if (s->tcp_fd >= 0) shutdown(s->tcp_fd, SHUT_RDWR);
      pthread_mutex_unlock(&s->tx_lock);
    }
    if (need_join) {
      (void)pthread_join(join_tid, NULL);
    }
    if (s) {
      pthread_mutex_lock(&g_cp_lock);
      s->last_attempt_ms = 0;
      s->claimed_inbound_seq = 0;
      s->pending_inbound_seq = 0;
      s->connecting_rfcomm = 0;
      pthread_mutex_unlock(&g_cp_lock);
    }
  }
}

static void handle_mobile_bluetooth_msg(xpc_connection_t peer, xpc_object_t req, const char* msg_id) {
  xpc_object_t args = xpc_dictionary_get_dictionary(req, "kCBMsgArgs");
  xpc_object_t reply = xpc_dictionary_create_reply(req);
  BtPeer* bp = get_or_add_peer(peer, true);

  if (strcmp(msg_id, "kCBMsgIdSessionAttach") == 0) {
    refresh_state_from_host();
    refresh_devices_from_host();
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgSessionID", bp ? bp->session_id : 0x00010000ULL);
    }
  } else if (strcmp(msg_id, "kCBMsgIdSessionDetach") == 0) {
    if (bp) {
      bp->n_local_cbids = 0;
      bp->n_service_cbids = 0;
      bp->n_accessory_cbids = 0;
      bp->n_disc_agents = 0;
      bp->n_pair_agents = 0;
      stop_host_scan_if_idle();
    }
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetDefaultMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgLocalDeviceID", bp ? bp->local_dev_id : 0x00010001ULL);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceAddCallbacksMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdLocalDeviceRegisterForPowerUpdatesMsg") == 0) {
    uint64_t cbid = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgID") : 0;
    if (bp) add_cbid(bp->local_cbids, &bp->n_local_cbids, cbid);
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceRemoveCallbacksMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdLocalDeviceUnregisterForPowerUpdatesMsg") == 0) {
    uint64_t cbid = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgID") : 0;
    if (bp) remove_cbid(bp->local_cbids, &bp->n_local_cbids, cbid);
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceMaskCallbacks") == 0) {
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetModulePowerMsg") == 0) {
    refresh_state_from_host();
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgBTPowerMode", g_bt_enabled ? BT_TRUE : BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceSetModulePowerMsg") == 0) {
    uint64_t mode = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgBTPowerMode") : BT_TRUE;
    int want_on = (((uint32_t)mode == 0xFFFFFFFFu) || mode == 1ULL) ? 1 : 0;
    char resp[128];
    host_cmd_one_line(want_on ? "SET_POWER 1" : "SET_POWER 0", resp, sizeof resp);
    g_bt_enabled = want_on;
    if (!want_on) {
      stop_all_carplay_bridges();
    }
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
    dispatch_async(g_bt_q, ^{
      broadcast_local_event(0ULL);
      broadcast_cb_le_state();
    });
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetAirplaneModeStatusMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgAirplaneMode", BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetDenylistEnabledMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgBool", BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetDeviceNamesThatMayBeDenylistedMsg") == 0) {
    if (reply) {
      xpc_object_t arr = xpc_array_create(NULL, 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_value(reply, "kCBMsgArgDeviceArray", arr);
      xpc_release(arr);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetAddressStringMsg") == 0) {
    if (strncmp(g_local_mac, "02:00:00:00:00:", 15) == 0) refresh_state_from_host_ex(true);
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_string(reply, "kCBMsgArgAddressString", g_local_mac);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetNameMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_string(reply, "kCBMsgArgDeviceName", g_adapter_name);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetDiscoverableMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgDiscoverable", (g_bt_enabled && g_discoverable) ? BT_TRUE : BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceSetDiscoverableMsg") == 0) {
    int want_disc = 1;
    if (args) {
      if (xpc_dictionary_get_value(args, "kCBMsgArgDiscoverable") != NULL) {
        uint64_t dv = xpc_dictionary_get_uint64(args, "kCBMsgArgDiscoverable");
        want_disc = (((uint32_t)dv == 0xFFFFFFFFu) || dv == 1ULL) ? 1 : 0;
      } else if (xpc_dictionary_get_value(args, "kCBMsgArgBool") != NULL) {
        uint64_t bv = xpc_dictionary_get_uint64(args, "kCBMsgArgBool");
        want_disc = (((uint32_t)bv == 0xFFFFFFFFu) || bv == 1ULL) ? 1 : 0;
      } else if (xpc_dictionary_get_value(args, "kCBMsgArgMode") != NULL) {
        uint64_t mv = xpc_dictionary_get_uint64(args, "kCBMsgArgMode");
        want_disc = mv != 0 ? 1 : 0;
      }
    }
    g_discoverable = want_disc;
    if (g_bt_enabled) {
      char resp[128];
      host_cmd_one_line(want_disc ? "SET_DISCOVERABLE 1 180" : "SET_DISCOVERABLE 0 0", resp, sizeof resp);
    }
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgDiscoverable", (g_bt_enabled && g_discoverable) ? BT_TRUE : BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetConnectableMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdLocalDeviceSetConnectableMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgConnectable", g_bt_enabled ? BT_TRUE : BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetScanningMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgScanning", g_scanning ? BT_TRUE : BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetAdvertisingStatusMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgAdvertising", BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceSupportsServiceMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgServiceSuppored", BT_TRUE);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgSupported", BT_TRUE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetPairingStatusMsg") == 0) {
    int any = 0;
    for (int i = 0; i < g_ndevs; ++i) if (g_devs[i].bonded) any = 1;
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgPaired", any ? BT_TRUE : BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetConnectionStatusMsg") == 0) {
    int any = 0;
    for (int i = 0; i < g_ndevs; ++i) if (g_devs[i].connected) any = 1;
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgConnected", any ? BT_TRUE : BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetPairedDevicesMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdLocalDeviceGetConnectedDevicesMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdLocalDeviceGetConnectingDevicesMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdDiscoveryAgentGetDevicesMsg") == 0) {
    refresh_devices_from_host();
    int mode = 0;  // 0=paired, 1=connected, 2=connecting(none), 3=all
    if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetConnectedDevicesMsg") == 0) mode = 1;
    else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetConnectingDevicesMsg") == 0) mode = 2;
    else if (strcmp(msg_id, "kCBMsgIdDiscoveryAgentGetDevicesMsg") == 0) mode = 3;
    if (reply) {
      xpc_object_t arr = xpc_array_create(NULL, 0);
      if (g_bt_enabled && mode != 2) {
        for (int i = 0; i < g_ndevs; ++i) {
          if (mode == 0 && !g_devs[i].bonded) continue;
          if (mode == 1 && !g_devs[i].connected) continue;
          xpc_object_t elem = xpc_uint64_create(peer_dev_handle(bp, i));
          xpc_array_append_value(arr, elem);
          xpc_release(elem);
        }
      }
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_value(reply, "kCBMsgArgDeviceArray", arr);
      xpc_release(arr);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetConnectedLEDevicesMsg") == 0) {
    if (reply) {
      xpc_object_t arr = xpc_array_create(NULL, 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_value(reply, "kCBMsgArgLEDeviceArray", arr);
      xpc_release(arr);
    }
  } else if (strcmp(msg_id, "kCBMsgIdDiscoveryAgentCreateMsg") == 0) {
    uint64_t cbid = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgID") : 1ULL;
    uint64_t agent_id = (bp ? bp->session_id : 0x00010000ULL) | 0x0101ULL;
    if (bp) {
      uint32_t sub = (bp->next_agent_sub++ & 0x7Fu) + 1u;
      agent_id = bp->session_id | (0x0100ULL + sub);
      int slot = (bp->n_disc_agents < MAX_CBS_PER_PEER) ? bp->n_disc_agents++ : (MAX_CBS_PER_PEER - 1);
      bp->disc_agents[slot].agent_id = agent_id;
      bp->disc_agents[slot].cbid = cbid;
      bp->disc_agents[slot].scanning = 0;
    }
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgDiscoveryAgentID", agent_id);
    }
  } else if (strcmp(msg_id, "kCBMsgIdDiscoveryAgentStartScanMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdDiscoveryAgentStartScanForAdvertizedDataMsg") == 0) {
    uint64_t req_agent = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgDiscoveryAgentID") : 0;
    uint64_t cbid = 1ULL;
    uint64_t agent_id = req_agent;
    if (bp) {
      int found = 0;
      for (int a = 0; a < bp->n_disc_agents; ++a) {
        if (!req_agent || bp->disc_agents[a].agent_id == req_agent) {
          bp->disc_agents[a].scanning = 1;
          agent_id = bp->disc_agents[a].agent_id;
          cbid = bp->disc_agents[a].cbid;
          found = 1;
          break;
        }
      }
      if (!found && bp->n_disc_agents > 0) {
        bp->disc_agents[bp->n_disc_agents - 1].scanning = 1;
        agent_id = bp->disc_agents[bp->n_disc_agents - 1].agent_id;
        cbid = bp->disc_agents[bp->n_disc_agents - 1].cbid;
      }
    }
    g_scanning = 1;
    uint64_t now_scan = now_mono_ms();
    if (!g_last_scan_rpc_ms || (now_scan > g_last_scan_rpc_ms && (now_scan - g_last_scan_rpc_ms) >= 8000ULL)) {
      g_last_scan_rpc_ms = now_scan;
      char resp[128];
      host_cmd_one_line("SCAN_START", resp, sizeof resp);
    }
    refresh_devices_from_host();
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);

    uint64_t peer_sid = bp ? bp->session_id : 0x00010000ULL;
    xpc_connection_t p_ret = (xpc_connection_t)xpc_retain(peer);
    dispatch_async(g_bt_q, ^{
      xpc_object_t st = xpc_dictionary_create(NULL, NULL, 0);
      xpc_dictionary_set_uint64(st, "kCBMsgArgDiscoveryAgentID", agent_id);
      xpc_dictionary_set_uint64(st, "kCBMsgArgID", cbid);
      xpc_dictionary_set_uint64(st, "kCBMsgArgBTDevice", 0);
      xpc_dictionary_set_uint64(st, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(st, "kCBMsgArgStatus", 1ULL);
      send_xpc_event(p_ret, "kCBMsgIdDiscoveryAgentStatusEvent", st);
      xpc_release(st);
      for (int i = 0; i < g_ndevs; ++i) {
        // Bonded devices are already loaded via GetPairedDevicesMsg; skip redundant discovery events.
        if (g_devs[i].bonded) continue;
        xpc_object_t da = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_uint64(da, "kCBMsgArgDiscoveryAgentID", agent_id);
        xpc_dictionary_set_uint64(da, "kCBMsgArgID", cbid);
        xpc_dictionary_set_uint64(da, "kCBMsgArgBTDevice", peer_sid | (DEV_HANDLE_BASE + (uint64_t)i));
        xpc_dictionary_set_uint64(da, "kCBMsgArgEvent", 0ULL);
        xpc_dictionary_set_uint64(da, "kCBMsgArgAttributes", 0xFFFFFFFFULL);
        send_xpc_event(p_ret, "kCBMsgIdDiscoveryAgentDiscoveryEvent", da);
        xpc_release(da);
      }
      xpc_release(p_ret);
    });
  } else if (strcmp(msg_id, "kCBMsgIdDiscoveryAgentStopScanMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdDiscoveryAgentDestroyMsg") == 0) {
    uint64_t req_agent = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgDiscoveryAgentID") : 0;
    bool destroy = (strcmp(msg_id, "kCBMsgIdDiscoveryAgentDestroyMsg") == 0);
    if (bp) {
      for (int a = 0; a < bp->n_disc_agents; ++a) {
        if (!req_agent || bp->disc_agents[a].agent_id == req_agent) {
          bp->disc_agents[a].scanning = 0;
          if (destroy) {
            bp->disc_agents[a] = bp->disc_agents[bp->n_disc_agents - 1];
            bp->n_disc_agents--;
          }
          break;
        }
      }
    }
    stop_host_scan_if_idle();
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strcmp(msg_id, "kCBMsgIdPairingAgentCreateMsg") == 0) {
    uint64_t cbid = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgID") : 1ULL;
    uint64_t agent_id = (bp ? bp->session_id : 0x00010000ULL) | 0x0201ULL;
    if (bp) {
      uint32_t sub = (bp->next_agent_sub++ & 0x7Fu) + 1u;
      agent_id = bp->session_id | (0x0200ULL + sub);
      int slot = (bp->n_pair_agents < MAX_CBS_PER_PEER) ? bp->n_pair_agents++ : (MAX_CBS_PER_PEER - 1);
      bp->pair_agents[slot].agent_id = agent_id;
      bp->pair_agents[slot].cbid = cbid;
      bp->pair_agents[slot].scanning = 1;
    }
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgPairingAgentID", agent_id);
    }
  } else if (strcmp(msg_id, "kCBMsgIdPairingAgentStartMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdPairingAgentStopMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdPairingAgentDestroyMsg") == 0) {
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strcmp(msg_id, "kCBMsgIdPairingAgentDeletePairedDeviceMsg") == 0) {
    uint64_t raw_h = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgBTDevice") : 0;
    if (!raw_h && args) raw_h = xpc_dictionary_get_uint64(args, "kCBMsgArgDeviceID");
    int tidx = -1;
    char fb_mac[18] = {0};
    BtDev* td = raw_h ? resolve_dev_handle(raw_h, &tidx, fb_mac) : NULL;
    if (!td && args) {
      size_t blen = 0;
      const uint8_t* b = (const uint8_t*)xpc_dictionary_get_data(args, "kCBMsgArgAddressBytes", &blen);
      const char* s = xpc_dictionary_get_string(args, "kCBMsgArgAddressString");
      uint64_t mid = 0;
      if (b && blen >= 6) {
        mid = ((uint64_t)b[0] << 40) | ((uint64_t)b[1] << 32) | ((uint64_t)b[2] << 24) |
              ((uint64_t)b[3] << 16) | ((uint64_t)b[4] << 8) | (uint64_t)b[5];
      } else if (s && s[0]) {
        mid = mac_str_to_id(s, NULL);
      }
      if (mid) {
        tidx = find_dev_idx_by_mac_id(mid);
        if (tidx >= 0) td = &g_devs[tidx];
        else id_to_mac_str(mid, fb_mac);
      }
    }
    const char* tmac = td ? td->mac : fb_mac;
    if (tmac && tmac[0] && strcmp(tmac, "00:00:00:00:00:00") != 0) {
      stop_carplay_bridge_for_mac(tmac);
      char cmd[64], resp[128];
      snprintf(cmd, sizeof cmd, "UNPAIR %s", tmac);
      host_cmd_one_line(cmd, resp, sizeof resp);
    }
    if (td) {
      td->connected = 0;
      td->bonded = 0;
    }
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
    if (tidx >= 0) {
      int snap_idx = tidx;
      dispatch_async(g_bt_q, ^{
        broadcast_service_event_idx(snap_idx);
        broadcast_accessory_event_idx(snap_idx);
        broadcast_local_event(4ULL);
        broadcast_local_event(5ULL);
      });
    }
  } else if (strcmp(msg_id, "kCBMsgIdAccessoryGetDefaultMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgAccessoryManagerID", bp ? bp->accessory_mgr_id : 0x00010002ULL);
    }
  } else if (strcmp(msg_id, "kCBMsgIdAccessoryAddCallbacksMsg") == 0) {
    uint64_t cbid = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgID") : 0;
    if (bp) add_cbid(bp->accessory_cbids, &bp->n_accessory_cbids, cbid);
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strcmp(msg_id, "kCBMsgIdAccessoryRemoveCallbacksMsg") == 0) {
    uint64_t cbid = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgID") : 0;
    if (bp) remove_cbid(bp->accessory_cbids, &bp->n_accessory_cbids, cbid);
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strcmp(msg_id, "kCBMsgIdAccessoryGetDevicesMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdAccessoryGetNonAppleHAEPairedDevicesMsg") == 0) {
    refresh_devices_from_host();
    bool only_hae = (strcmp(msg_id, "kCBMsgIdAccessoryGetNonAppleHAEPairedDevicesMsg") == 0);
    if (reply) {
      xpc_object_t arr = xpc_array_create(NULL, 0);
      if (g_bt_enabled && !only_hae) {
        for (int i = 0; i < g_ndevs; ++i) {
          if (!g_devs[i].connected) continue;
          xpc_object_t elem = xpc_uint64_create(peer_dev_handle(bp, i));
          xpc_array_append_value(arr, elem);
          xpc_release(elem);
        }
      }
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_value(reply, "kCBMsgArgDeviceArray", arr);
      xpc_release(arr);
    }
  } else if (strcmp(msg_id, "kCBMsgIdDeviceAddressFromStringMsg") == 0) {
    const char* s = args ? xpc_dictionary_get_string(args, "kCBMsgArgAddressString") : NULL;
    uint8_t b[6] = {0};
    mac_str_to_id(s, b);
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_data(reply, "kCBMsgArgAddressBytes", b, 6);
    }
  } else if (strcmp(msg_id, "kCBMsgIdDeviceAddressToStringMsg") == 0) {
    size_t len = 0;
    const uint8_t* b = args ? (const uint8_t*)xpc_dictionary_get_data(args, "kCBMsgArgAddressBytes", &len) : NULL;
    char mac[18] = "00:00:00:00:00:00";
    if (b && len >= 6) snprintf(mac, sizeof mac, "%02X:%02X:%02X:%02X:%02X:%02X", b[0], b[1], b[2], b[3], b[4], b[5]);
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_string(reply, "kCBMsgArgAddressString", mac);
    }
  } else if (strcmp(msg_id, "kCBMsgIdDeviceFromAddressMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdDeviceFromIdentifierMsg") == 0) {
    size_t len = 0;
    const uint8_t* b = args ? (const uint8_t*)xpc_dictionary_get_data(args, "kCBMsgArgAddressBytes", &len) : NULL;
    const char* s = args ? xpc_dictionary_get_string(args, "kCBMsgArgAddressString") : NULL;
    uint64_t mac_id = 0;
    if (b && len >= 6) {
      mac_id = ((uint64_t)b[0] << 40) | ((uint64_t)b[1] << 32) | ((uint64_t)b[2] << 24) |
               ((uint64_t)b[3] << 16) | ((uint64_t)b[4] << 8) | (uint64_t)b[5];
    } else if (s) {
      mac_id = mac_str_to_id(s, NULL);
    } else if (g_ndevs > 0) {
      mac_id = g_devs[0].mac_id;
    }
    int idx = mac_id ? find_dev_idx_by_mac_id(mac_id) : -1;
    if (mac_id && idx < 0) {
      refresh_devices_from_host();
      idx = find_dev_idx_by_mac_id(mac_id);
    }
    if (mac_id && idx < 0) {
      char mac[18];
      id_to_mac_str(mac_id, mac);
      idx = upsert_dev_fields(mac, 0, 0, 0x0408u, 0, -60, mac, false);
    }
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", idx >= 0 ? 0ULL : 1ULL);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgBTDevice", idx >= 0 ? peer_dev_handle(bp, idx) : 0ULL);
    }
  } else if (strcmp(msg_id, "kCBMsgIdDeviceServiceAddCallbacksMsg") == 0) {
    uint64_t cbid = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgID") : 0;
    if (bp) add_cbid(bp->service_cbids, &bp->n_service_cbids, cbid);
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strcmp(msg_id, "kCBMsgIdDeviceServiceRemoveCallbacksMsg") == 0) {
    uint64_t cbid = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgID") : 0;
    if (bp) remove_cbid(bp->service_cbids, &bp->n_service_cbids, cbid);
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strncmp(msg_id, "kCBMsgIdDevice", 14) == 0) {
    uint64_t raw_handle = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgBTDevice") : 0;
    int dev_idx = -1;
    char fallback_mac[18] = "00:00:00:00:00:00";
    BtDev* d = resolve_dev_handle(raw_handle, &dev_idx, fallback_mac);
    const char* mac = d ? d->mac : fallback_mac;
    const char* name = (d && d->name[0]) ? d->name : fallback_mac;

    if (strcmp(msg_id, "kCBMsgIdDeviceGetAddressStringMsg") == 0) {
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_string(reply, "kCBMsgArgAddressString", mac);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetNameMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceGetDefaultNameMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceGetProductNameMsg") == 0) {
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_string(reply, "kCBMsgArgName", name);
        xpc_dictionary_set_string(reply, "kCBMsgArgDeviceName", name);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetDeviceClassMsg") == 0) {
      uint64_t cls = d ? (uint64_t)d->bt_class : 0x0408ULL;
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgDeviceClass", cls);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgClassOfDevice", cls);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetDeviceTypeMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceGetUserSelectedDeviceTypeMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceGetVirtualTypeMsg") == 0) {
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgDeviceType", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgBTDeviceType", 0);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetDeviceIdMsg") == 0) {
      // Do NOT use Apple VID 0x004c with PID 0: CoreBluetooth/BluetoothSettings marks unknown
      // Apple PIDs outside 0x2002..0x2016 as unsupported unreleased Apple accessories!
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgVendorIdSource", 1ULL);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgVendorId", 0x000fULL);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgProductId", 0x0001ULL);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgVersionId", 1ULL);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetPairingStatusMsg") == 0) {
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgPaired", (d && d->bonded) ? BT_TRUE : BT_FALSE);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetConnectionStatusMsg") == 0) {
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgConnected", (d && d->connected) ? BT_TRUE : BT_FALSE);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetSupportedServicesMsg") == 0) {
      uint64_t mask = (d && d->carplay) ? 0xFFFFFFFFULL : 0x0001801BULL;
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgServiceMask", mask);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgServices", mask);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetConnectedServicesMsg") == 0) {
      uint64_t mask = (d && d->connected) ? ((d->carplay) ? 0xFFFFFFFFULL : 0x0001801BULL) : 0ULL;
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgServiceMask", mask);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgServices", mask);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetGroupsMsg") == 0) {
      if (reply) {
        xpc_object_t arr = xpc_array_create(NULL, 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_value(reply, "kCBMsgArgGrouIdArray", arr);
        xpc_release(arr);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceConnectMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceConnectServicesMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceConnectServicesWithParametersMsg") == 0) {
      bool is_explicit = (strcmp(msg_id, "kCBMsgIdDeviceConnectMsg") == 0);
      if (!should_preserve_carplay_bridge_on_connect(mac, is_explicit)) {
        stop_carplay_bridge_for_mac(mac);
      }
      char cmd[64], resp[128];
      resp[0] = '\0';
      snprintf(cmd, sizeof cmd, "CONNECT %s", mac);
      host_cmd_one_line(cmd, resp, sizeof resp);
      if (d && (d->bonded || strncmp(resp, "OK", 2) == 0)) d->connected = 1;
      if (d && d->carplay && d->connected && g_bt_enabled) {
        maybe_start_carplay_bridge_ex(d, true);
      }
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      if (dev_idx >= 0) {
        int snap_idx = dev_idx;
        dispatch_async(g_bt_q, ^{
          broadcast_service_event_idx(snap_idx);
          broadcast_accessory_event_idx(snap_idx);
          broadcast_local_event(5ULL);
        });
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceDisconnectMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDevicePhysicalLinkDisconnectMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceDisconnectServicesMsg") == 0) {
      stop_carplay_bridge_for_mac(mac);
      char cmd[64], resp[128];
      snprintf(cmd, sizeof cmd, "DISCONNECT %s", mac);
      host_cmd_one_line(cmd, resp, sizeof resp);
      if (d) d->connected = 0;
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      if (dev_idx >= 0) {
        int snap_idx = dev_idx;
        dispatch_async(g_bt_q, ^{
          broadcast_service_event_idx(snap_idx);
          broadcast_accessory_event_idx(snap_idx);
          broadcast_local_event(5ULL);
        });
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceUnpairMsg") == 0) {
      stop_carplay_bridge_for_mac(mac);
      char cmd[64], resp[128];
      snprintf(cmd, sizeof cmd, "UNPAIR %s", mac);
      host_cmd_one_line(cmd, resp, sizeof resp);
      if (d) {
        d->connected = 0;
        d->bonded = 0;
      }
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      if (dev_idx >= 0) {
        int snap_idx = dev_idx;
        dispatch_async(g_bt_q, ^{
          broadcast_service_event_idx(snap_idx);
          broadcast_accessory_event_idx(snap_idx);
          broadcast_local_event(4ULL);
          broadcast_local_event(5ULL);
        });
      }
    } else if (strcmp(msg_id, "kCBMsgIdDevicePairMsg") == 0) {
      char cmd[64], resp[128];
      snprintf(cmd, sizeof cmd, "PAIR %s", mac);
      host_cmd_one_line(cmd, resp, sizeof resp);
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetComPortForServiceMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceGetComPortForServiceWithSandboxExtensionMsg") == 0) {
      char pty_path[128] = {0};
      int rc = open_carplay_com_port(mac, pty_path);
      if (reply) {
        if (rc == 0 && pty_path[0]) {
          xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
          xpc_dictionary_set_data(reply, "kCBMsgArgData", pty_path, strlen(pty_path) + 1);
        } else {
          xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 1ULL);
        }
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetServiceSettingsMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceGetAdvertisedValueForKeyMsg") == 0) {
      // MobileBluetooth (+0x188e4) passes xpc_dictionary_get_string(reply, "kCBMsgArgValue")
      // directly to strcpy() whenever kCBMsgArgResult == 0. Return result=1 (not set) AND
      // a valid empty string so callers never dereference NULL.
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 1ULL);
        xpc_dictionary_set_string(reply, "kCBMsgArgValue", "");
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceSetServiceSettingsMsg") == 0) {
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
    } else {
      if (reply) {
        int not_found = (strstr(msg_id, "ServiceSettings") != NULL ||
                         strstr(msg_id, "AdvertisedValue") != NULL ||
                         strstr(msg_id, "MagicCloud") != NULL);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", not_found ? 1ULL : 0ULL);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgBool", BT_FALSE);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgPaired", BT_FALSE);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgSupported", BT_FALSE);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgGenuine", BT_FALSE);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgSyncSettings", 0ULL);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgState", 0ULL);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgCount", 0ULL);
        xpc_dictionary_set_string(reply, "kCBMsgArgValue", "");
        xpc_dictionary_set_string(reply, "kCBMsgArgName", name[0] ? name : "Bluetooth Device");
        xpc_dictionary_set_string(reply, "kCBMsgArgDeviceName", name[0] ? name : "Bluetooth Device");
        xpc_dictionary_set_string(reply, "kCBMsgArgAddressString", mac[0] ? mac : "02:00:00:00:00:00");
        xpc_dictionary_set_string(reply, "kCBMsgArgSerialNumber", "0000000000");
        xpc_dictionary_set_string(reply, "kCBMsgArgModelNumber", "CarPlay");
        xpc_dictionary_set_string(reply, "kCBMsgArgFWVersion", "1.0");
        xpc_dictionary_set_string(reply, "kCBMsgArgHWVersion", "1.0");
        xpc_dictionary_set_string(reply, "kCBMsgArgManufacturer", "Generic");
        xpc_dictionary_set_string(reply, "kCBMsgArgBundleIdString", "");
        xpc_dictionary_set_string(reply, "kCBMsgArgAccessoryBundleID", "");
        xpc_dictionary_set_string(reply, "kCBMsgArgPath", "");
        xpc_dictionary_set_data(reply, "kCBMsgArgData", "", 1);
        xpc_object_t empty_arr = xpc_array_create(NULL, 0);
        if (empty_arr) {
          xpc_dictionary_set_value(reply, "kCBMsgArgDeviceArray", empty_arr);
          xpc_release(empty_arr);
        }
      }
    }
  } else {
    if (reply) {
      int not_found = (strstr(msg_id, "UserSelectedDevice") != NULL ||
                       strstr(msg_id, "ServiceSettings") != NULL ||
                       strstr(msg_id, "AdvertisedValue") != NULL);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", not_found ? 1ULL : 0ULL);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgBool", BT_FALSE);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgIsAccessory", BT_FALSE);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgSupported", BT_FALSE);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgState", 0ULL);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgCount", 0ULL);
      xpc_dictionary_set_string(reply, "kCBMsgArgValue", "");
      xpc_dictionary_set_string(reply, "kCBMsgArgName", g_adapter_name[0] ? g_adapter_name : "iPhone");
      xpc_dictionary_set_string(reply, "kCBMsgArgDeviceName", g_adapter_name[0] ? g_adapter_name : "iPhone");
      xpc_dictionary_set_string(reply, "kCBMsgArgAddressString", g_local_mac);
      xpc_dictionary_set_string(reply, "kCBMsgArgBundleIdString", "");
      xpc_dictionary_set_string(reply, "kCBMsgArgAccessoryBundleID", "");
      xpc_dictionary_set_string(reply, "kCBMsgArgPath", "");
      xpc_dictionary_set_data(reply, "kCBMsgArgData", "", 1);
      xpc_object_t empty_arr = xpc_array_create(NULL, 0);
      if (empty_arr) {
        xpc_dictionary_set_value(reply, "kCBMsgArgDeviceArray", empty_arr);
        xpc_release(empty_arr);
      }
    }
  }

  if (reply) {
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
  }
}

static void handle_legacy_command(xpc_connection_t peer, xpc_object_t req, const char* cmd) {
  xpc_object_t reply = xpc_dictionary_create_reply(req);
  if (!reply) return;
  char resp[4096];
  if (host_cmd_one_line(cmd, resp, sizeof resp) != 0) {
    xpc_dictionary_set_int64(reply, "error", -2);
    xpc_dictionary_set_string(reply, "status", "ERR HOST_UNAVAILABLE");
  } else {
    xpc_dictionary_set_int64(reply, "error", strncmp(resp, "OK", 2) == 0 ? 0 : -1);
    xpc_dictionary_set_string(reply, "status", resp[0] ? resp : "ERR EMPTY");
  }
  xpc_connection_send_message(peer, reply);
  xpc_release(reply);
}

static void handle_core_bluetooth_msg(xpc_connection_t peer, xpc_object_t req, int64_t msg_id) {
  BtPeer* bp = get_or_add_peer(peer, true);
  if (bp) bp->is_cb_le = 1;

  xpc_object_t reply = xpc_dictionary_create_reply(req);
  if (reply) {
    xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
    xpc_dictionary_set_int64(reply, "kCBMsgArgState", g_bt_enabled ? 5 : 4);
    xpc_dictionary_set_int64(reply, "kCBMsgArgAuthorization", 3);
    // Only attach empty device/peer arrays on array-returning queries
    // (12=CBMsgIdPairingAgentRetrievePairedDevices, 69=CBMsgIdRetrievePeripheralsWithIdentifiers,
    // 73=CBMsgIdRetrieveConnectedPeripheralsWithServices). Attaching __NSArray0 unconditionally
    // crashes dictionary-returning queries such as msg_id=82 (sharingd peerWithInfo:).
    if (msg_id == 12 || msg_id == 69 || msg_id == 73) {
      xpc_object_t empty1 = xpc_array_create(NULL, 0);
      xpc_object_t empty2 = xpc_array_create(NULL, 0);
      xpc_dictionary_set_value(reply, "kCBMsgArgDevices", empty1);
      xpc_dictionary_set_value(reply, "kCBMsgArgPeers", empty2);
      xpc_release(empty1);
      xpc_release(empty2);
    }
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
  }

  // Fire-and-forget check-in / TCC / state queries from CBManager / CBCentralManager:
  // 1=CBMsgIdCheckIn, 3=CBMsgIdReadyForTCC, 7=CBMsgIdGetLocalDeviceStates, 8=CBMsgIdCheckAppTCC.
  if (msg_id == 1 || msg_id == 3 || msg_id == 7) {
    if (msg_id == 1) refresh_state_from_host();
    bool send_tcc = (msg_id == 1 || msg_id == 3);
    xpc_connection_t p_ret = (xpc_connection_t)xpc_retain(peer);
    dispatch_async(g_bt_q, ^{
      push_cb_le_state_to_conn(p_ret, send_tcc);
      xpc_release(p_ret);
    });
  } else if (msg_id == 8) {
    xpc_connection_t p_ret = (xpc_connection_t)xpc_retain(peer);
    dispatch_async(g_bt_q, ^{
      xpc_object_t args = xpc_dictionary_create(NULL, NULL, 0);
      xpc_dictionary_set_int64(args, "kCBMsgArgAuthorization", 3);
      xpc_dictionary_set_int64(args, "kCBMsgArgTCCState", 1);
      send_cb_int_event(p_ret, 9, args);  // CBMsgIdAppTCCCheckComplete = 9
      xpc_release(args);
      xpc_release(p_ret);
    });
  }
}

static void handle_any_xpc_request(xpc_connection_t peer, xpc_object_t req) {
  const char* cmd = xpc_dictionary_get_string(req, "command");
  if (cmd && cmd[0]) {
    handle_legacy_command(peer, req, cmd);
    return;
  }
  xpc_object_t id_val = xpc_dictionary_get_value(req, "kCBMsgId");
  if (id_val) {
    xpc_type_t id_type = xpc_get_type(id_val);
    if (id_type == XPC_TYPE_STRING) {
      const char* msg_id = xpc_dictionary_get_string(req, "kCBMsgId");
      if (msg_id) {
        handle_mobile_bluetooth_msg(peer, req, msg_id);
        return;
      }
    } else if (id_type == XPC_TYPE_INT64) {
      handle_core_bluetooth_msg(peer, req, xpc_dictionary_get_int64(req, "kCBMsgId"));
      return;
    } else if (id_type == XPC_TYPE_UINT64) {
      handle_core_bluetooth_msg(peer, req, (int64_t)xpc_dictionary_get_uint64(req, "kCBMsgId"));
      return;
    }
  }
  xpc_object_t reply = xpc_dictionary_create_reply(req);
  if (reply) {
    xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
    xpc_dictionary_set_int64(reply, "kCBMsgArgState", g_bt_enabled ? 5 : 4);
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
  }
}

static void start_mach_service(const char* name) {
  xpc_connection_t listener = mach_listener(name, g_bt_q, XPC_CONNECTION_MACH_SERVICE_LISTENER);
  if (!listener) return;
  xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_connection_set_target_queue((xpc_connection_t)peer, g_bt_q);
    xpc_connection_set_event_handler((xpc_connection_t)peer, ^(xpc_object_t ev) {
      xpc_type_t t = xpc_get_type(ev);
      if (t == XPC_TYPE_DICTIONARY) {
        handle_any_xpc_request((xpc_connection_t)peer, ev);
      } else if (t == XPC_TYPE_ERROR) {
        remove_peer((xpc_connection_t)peer);
      }
    });
    xpc_connection_resume((xpc_connection_t)peer);
  });
  xpc_connection_resume(listener);
}

static const char* const kServices[] = {
    "com.apple.server.bluetooth.general.xpc",
    "com.apple.server.bluetooth.le.att.xpc",
    "com.apple.server.bluetooth.le.pipe.xpc",
    "com.apple.server.bluetooth.classic.xpc",
    "com.apple.server.bluetooth.bbprovider.xpc",
    "com.apple.server.bluetooth",
    "com.apple.bluetooth.BTPacketLogger",
    "com.apple.bluetooth.BTPacketLogger.ios",
    "com.apple.BTAudioHALPlugin.xpc",
    "dev.idroid.bt.service",
};

// Event-driven SCDynamicStore State:/Network/Service/dev.idroid.en0/{IPv4,DNS} publisher for
// configd (IPMonitor + DNSConfiguration) and native /usr/sbin/mDNSResponder.
// Aligned with upstream tiann/iDroid (#701) while keeping com.apple.dnssd.service on native
// mDNSResponder so Bonjour (_carplay-ctrl._tcp / _airplay._tcp), libc getaddrinfo, and
// Network.framework all run natively with zero timers or polling.
typedef void* (*fn_cfstr_create_t)(void*, const char*, uint32_t);
typedef void* (*fn_cfarr_create_t)(void*, const void**, long, const void*);
typedef long (*fn_cfarr_count_t)(void*);
typedef void* (*fn_cfdict_create_t)(void*, const void**, const void**, long, const void*, const void*);
typedef const void* (*fn_cfdict_get_t)(void*, const void*);
typedef void (*fn_cfrel_t)(void*);
typedef void* (*fn_sc_create_t)(void*, void*, void (*)(void*, void*, void*), void*);
typedef void* (*fn_sc_copy_t)(void*, void*);
typedef uint8_t (*fn_sc_set_t)(void*, void*, void*);
typedef uint8_t (*fn_sc_set_mult_t)(void*, void*, void*, void*);
typedef uint8_t (*fn_sc_notify_keys_t)(void*, void*, void*);
typedef uint8_t (*fn_sc_set_queue_t)(void*, dispatch_queue_t);
extern int ioctl(int, unsigned long, ...);

static struct {
  int ready;
  uint32_t last_ip_be;
  void* store;
  void* svc_ipv4_key;
  void* svc_dns_key;
  void* global_dns_key;
  void* servers_key;
  void* svc_dns_dict;
  void* global_dns_dict;
  const void* arr_cbs;
  const void* dict_kcbs;
  const void* dict_vcbs;
  fn_cfstr_create_t cfstr;
  fn_cfarr_create_t cfarr;
  fn_cfarr_count_t cfarr_count;
  fn_cfdict_create_t cfdict;
  fn_cfdict_get_t cfdict_get;
  fn_cfrel_t cfrel;
  fn_sc_copy_t sc_copy;
  fn_sc_set_t sc_set;
  fn_sc_set_mult_t sc_set_mult;
} g_sc_dns;

static uint32_t query_en0_ipv4_be(void) {
  int fd = socket(AF_INET, 2 /* SOCK_DGRAM */, 0);
  if (fd < 0) return 0;
  uint8_t ifr[32];
  memset(ifr, 0, sizeof ifr);
  memcpy(ifr, "en0", 3);
  uint32_t ip_be = 0;
  if (ioctl(fd, 0xc0206921UL /* SIOCGIFADDR */, ifr) == 0) {
    memcpy(&ip_be, ifr + 20, 4);
  }
  close(fd);
  return ip_be;
}

static void format_ipv4_be(uint32_t ip_be, char out[16]) {
  const uint8_t* b = (const uint8_t*)&ip_be;
  snprintf(out, 16, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
}

static char g_last_dns_sig[256] = "";
static int g_last_dns_had_router = -1;
static int g_logged_sc_publish = 0;

// ============================================================================
// RFC 1035 Loopback UDP DNS Server (127.0.0.1:53 -> sysctl net.idroid.resolve4)
// ============================================================================
// Native /usr/sbin/mDNSResponder owns com.apple.dnssd.service so Bonjour
// (_carplay-ctrl._tcp / _airplay._tcp) works natively on en0, while its unicast
// queries hit 127.0.0.1:53 first and resolve through Android's active default
// WAN resolver (5G / VPN / Private DNS) even when Wi-Fi is on an offline CarPlay SoftAP.
enum { kDnsHeader = 12, kDnsMax = 512, kDnsTtl = 60 };

struct DnsQuery {
  int fd;
  struct sockaddr_storage from;
  socklen_t from_len;
  size_t len;
  uint8_t packet[kDnsMax + 1];
};

static void reply_dns_query(struct DnsQuery* q) {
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

static int serve_dns_queries(void) {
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
      dispatch_queue_create("dev.idroid.bt.dns.udp", NULL));
  if (!source) {
    close(fd);
    return 0;
  }
  dispatch_source_set_event_handler(source, ^{
    for (;;) {
      struct DnsQuery* q = (struct DnsQuery*)malloc(sizeof *q);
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
        reply_dns_query(q);
        free(q);
      });
    }
  });
  dispatch_resume(source);
  return 1;
}

static int load_active_dns_servers(char out_ips[6][20]) {
  int n = 0;
  if (g_local_dns_ready) {
    snprintf(out_ips[n++], 20, "127.0.0.1");
  }
  char buf[384];
  memset(buf, 0, sizeof buf);
  int fd = open("/private/var/run/idroid-dns-servers", 0 /* O_RDONLY */);
  if (fd >= 0) {
    ssize_t r = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (r > 0) {
      buf[r] = '\0';
      char* cur = buf;
      while (*cur && n < 6) {
        while (*cur == ' ' || *cur == '\t' || *cur == '\r' || *cur == '\n') ++cur;
        if (!*cur) break;
        char* end = cur;
        while (*end && *end != ' ' && *end != '\t' && *end != '\r' && *end != '\n') ++end;
        char ch = *end;
        *end = '\0';
        unsigned a = 0, b = 0, c = 0, d = 0;
        if (sscanf(cur, "%u.%u.%u.%u", &a, &b, &c, &d) == 4 &&
            a <= 255 && b <= 255 && c <= 255 && d <= 255 && a != 0 && a != 127) {
          char norm[20];
          snprintf(norm, sizeof norm, "%u.%u.%u.%u", a, b, c, d);
          int dup = 0;
          for (int i = 0; i < n; ++i) {
            if (strcmp(out_ips[i], norm) == 0) { dup = 1; break; }
          }
          if (!dup) {
            snprintf(out_ips[n], 20, "%s", norm);
            ++n;
          }
        }
        *end = ch;
        cur = end;
      }
    }
  }
  const char* fallbacks[3] = {"223.5.5.5", "119.29.29.29", "8.8.8.8"};
  for (int f = 0; f < 3 && n < 6; ++f) {
    int dup = 0;
    for (int i = 0; i < n; ++i) {
      if (strcmp(out_ips[i], fallbacks[f]) == 0) { dup = 1; break; }
    }
    if (!dup) {
      snprintf(out_ips[n], 20, "%s", fallbacks[f]);
      ++n;
    }
  }
  return n;
}

static void ensure_en0_service_and_dns_published(void) {
  if (!g_sc_dns.ready || !g_sc_dns.store || !g_sc_dns.sc_set_mult) return;
  const uint32_t kUtf8 = 0x08000100u;

  uint32_t ip_be = query_en0_ipv4_be();
  const int has_router = (ip_be != 0) ? 1 : 0;

  char dns_ips[6][20];
  int ndns = load_active_dns_servers(dns_ips);
  char sig[256];
  int pos = 0;
  sig[0] = '\0';
  for (int i = 0; i < ndns; ++i) {
    int w = snprintf(sig + pos, sizeof(sig) - (size_t)pos, "%s%s", i ? "," : "", dns_ips[i]);
    if (w > 0 && pos + w < (int)sizeof(sig)) pos += w;
  }

  int need_svc_dns = (strcmp(sig, g_last_dns_sig) != 0) || (has_router != g_last_dns_had_router);
  if (!need_svc_dns) {
    void* cur_dns = g_sc_dns.sc_copy(g_sc_dns.store, g_sc_dns.svc_dns_key);
    if (!cur_dns) {
      need_svc_dns = 1;
    } else {
      const void* arr = g_sc_dns.cfdict_get(cur_dns, g_sc_dns.servers_key);
      if (!arr || g_sc_dns.cfarr_count((void*)arr) <= 0) need_svc_dns = 1;
      g_sc_dns.cfrel(cur_dns);
    }
  }

  int need_svc_ipv4 = (ip_be != 0 && ip_be != g_sc_dns.last_ip_be);
  if (ip_be != 0 && !need_svc_ipv4) {
    void* cur_ip = g_sc_dns.sc_copy(g_sc_dns.store, g_sc_dns.svc_ipv4_key);
    if (!cur_ip) need_svc_ipv4 = 1;
    else g_sc_dns.cfrel(cur_ip);
  }

  if (!need_svc_dns && !need_svc_ipv4) return;

  void* srv_strs[6] = {NULL, NULL, NULL, NULL, NULL, NULL};
  const void* srv_vals[6];
  long srv_cnt = 0;
  for (int i = 0; i < ndns; ++i) {
    void* s = g_sc_dns.cfstr(NULL, dns_ips[i], kUtf8);
    if (s) {
      srv_strs[srv_cnt] = s;
      srv_vals[srv_cnt] = s;
      ++srv_cnt;
    }
  }
  void* srv_arr = (srv_cnt > 0) ? g_sc_dns.cfarr(NULL, srv_vals, srv_cnt, g_sc_dns.arr_cbs) : NULL;
  void* dns_dict = NULL;
  void* supp_key = NULL;
  void* root_dom = NULL;
  void* dom_arr = NULL;
  if (srv_arr) {
    if (has_router) {
      // Upstream #701 invariant: when IPv4 Router is present, omit SupplementalMatchDomains
      // so configd IPMonitor elects dev.idroid.en0 as Primary Service -> State:/Network/Global/{IPv4,DNS}!
      const void* dk[1] = {g_sc_dns.servers_key};
      const void* dv[1] = {srv_arr};
      dns_dict = g_sc_dns.cfdict(NULL, dk, dv, 1, g_sc_dns.dict_kcbs, g_sc_dns.dict_vcbs);
    } else {
      supp_key = g_sc_dns.cfstr(NULL, "SupplementalMatchDomains", kUtf8);
      root_dom = g_sc_dns.cfstr(NULL, "", kUtf8);
      if (supp_key && root_dom) {
        const void* dom_vals[1] = {root_dom};
        dom_arr = g_sc_dns.cfarr(NULL, dom_vals, 1, g_sc_dns.arr_cbs);
        if (dom_arr) {
          const void* dk[2] = {g_sc_dns.servers_key, supp_key};
          const void* dv[2] = {srv_arr, dom_arr};
          dns_dict = g_sc_dns.cfdict(NULL, dk, dv, 2, g_sc_dns.dict_kcbs, g_sc_dns.dict_vcbs);
        }
      }
    }
  }

  void* ipv4_dict = NULL;
  char ip_str[16] = "0.0.0.0", gw_str[16] = "0.0.0.0";
  if (ip_be != 0) {
    format_ipv4_be(ip_be, ip_str);
    uint32_t gw_be = (ip_be & __builtin_bswap32(0xffffff00u)) | __builtin_bswap32(0x00000001u);
    if (gw_be == ip_be) gw_be = (ip_be & __builtin_bswap32(0xffffff00u)) | __builtin_bswap32(0x000000feu);
    format_ipv4_be(gw_be, gw_str);

    void* s_ip = g_sc_dns.cfstr(NULL, ip_str, kUtf8);
    void* s_mask = g_sc_dns.cfstr(NULL, "255.255.255.0", kUtf8);
    void* s_gw = g_sc_dns.cfstr(NULL, gw_str, kUtf8);
    void* s_if = g_sc_dns.cfstr(NULL, "en0", kUtf8);
    void* k_addr = g_sc_dns.cfstr(NULL, "Addresses", kUtf8);
    void* k_mask = g_sc_dns.cfstr(NULL, "SubnetMasks", kUtf8);
    void* k_if = g_sc_dns.cfstr(NULL, "InterfaceName", kUtf8);
    void* k_gw = g_sc_dns.cfstr(NULL, "Router", kUtf8);
    if (s_ip && s_mask && s_gw && s_if && k_addr && k_mask && k_if && k_gw) {
      const void* ip_el[1] = {s_ip};
      const void* mk_el[1] = {s_mask};
      void* a_ip = g_sc_dns.cfarr(NULL, ip_el, 1, g_sc_dns.arr_cbs);
      void* a_mk = g_sc_dns.cfarr(NULL, mk_el, 1, g_sc_dns.arr_cbs);
      if (a_ip && a_mk) {
        const void* ik[4] = {k_addr, k_mask, k_if, k_gw};
        const void* iv[4] = {a_ip, a_mk, s_if, s_gw};
        ipv4_dict = g_sc_dns.cfdict(NULL, ik, iv, 4, g_sc_dns.dict_kcbs, g_sc_dns.dict_vcbs);
      }
      if (a_ip) g_sc_dns.cfrel(a_ip);
      if (a_mk) g_sc_dns.cfrel(a_mk);
    }
    if (s_ip) g_sc_dns.cfrel(s_ip);
    if (s_mask) g_sc_dns.cfrel(s_mask);
    if (s_gw) g_sc_dns.cfrel(s_gw);
    if (s_if) g_sc_dns.cfrel(s_if);
    if (k_addr) g_sc_dns.cfrel(k_addr);
    if (k_mask) g_sc_dns.cfrel(k_mask);
    if (k_if) g_sc_dns.cfrel(k_if);
    if (k_gw) g_sc_dns.cfrel(k_gw);
  }

  const void* m_keys[2];
  const void* m_vals[2];
  long m_cnt = 0;
  if (ipv4_dict) {
    m_keys[m_cnt] = g_sc_dns.svc_ipv4_key;
    m_vals[m_cnt] = ipv4_dict;
    m_cnt++;
  }
  if (dns_dict) {
    m_keys[m_cnt] = g_sc_dns.svc_dns_key;
    m_vals[m_cnt] = dns_dict;
    m_cnt++;
  }
  if (m_cnt > 0) {
    void* both = g_sc_dns.cfdict(NULL, m_keys, m_vals, m_cnt, g_sc_dns.dict_kcbs, g_sc_dns.dict_vcbs);
    if (both) {
      int ok = g_sc_dns.sc_set_mult(g_sc_dns.store, both, NULL, NULL) ? 1 : 0;
      if (ok) {
        if (ipv4_dict) g_sc_dns.last_ip_be = ip_be;
        snprintf(g_last_dns_sig, sizeof g_last_dns_sig, "%s", sig);
        g_last_dns_had_router = has_router;
      }
      if (!g_logged_sc_publish || !ok) {
        char msg[256];
        int mn = snprintf(msg, sizeof msg,
                          "[idroid-bt] SCDynamicStoreSetMultiple(dev.idroid.en0 ip=%s gw=%s dns=[%s]) -> %d\n",
                          ip_str, gw_str, sig, ok);
        if (mn > 0) (void)write(2, msg, (size_t)mn);
        if (ok) g_logged_sc_publish = 1;
      }
      g_sc_dns.cfrel(both);
    }
  }

  if (ipv4_dict) g_sc_dns.cfrel(ipv4_dict);
  if (dns_dict) g_sc_dns.cfrel(dns_dict);
  if (dom_arr) g_sc_dns.cfrel(dom_arr);
  if (supp_key) g_sc_dns.cfrel(supp_key);
  if (root_dom) g_sc_dns.cfrel(root_dom);
  if (srv_arr) g_sc_dns.cfrel(srv_arr);
  for (long i = 0; i < srv_cnt; ++i) {
    if (srv_strs[i]) g_sc_dns.cfrel(srv_strs[i]);
  }
}

static void sc_dns_changed_cb(void* store, void* changed_keys, void* info) {
  (void)store;
  (void)changed_keys;
  (void)info;
  ensure_en0_service_and_dns_published();
}

static void setup_wan_dns_dynamic_store(void) {
  void* h_cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
  void* h_sc = dlopen("/System/Library/Frameworks/SystemConfiguration.framework/SystemConfiguration", RTLD_LAZY);
  if (!h_cf || !h_sc) return;

  g_sc_dns.cfstr = (fn_cfstr_create_t)dlsym(h_cf, "CFStringCreateWithCString");
  g_sc_dns.cfarr = (fn_cfarr_create_t)dlsym(h_cf, "CFArrayCreate");
  g_sc_dns.cfdict = (fn_cfdict_create_t)dlsym(h_cf, "CFDictionaryCreate");
  g_sc_dns.arr_cbs = dlsym(h_cf, "kCFTypeArrayCallBacks");
  g_sc_dns.dict_kcbs = dlsym(h_cf, "kCFTypeDictionaryKeyCallBacks");
  g_sc_dns.dict_vcbs = dlsym(h_cf, "kCFTypeDictionaryValueCallBacks");
  g_sc_dns.cfarr_count = (fn_cfarr_count_t)dlsym(h_cf, "CFArrayGetCount");
  g_sc_dns.cfdict_get = (fn_cfdict_get_t)dlsym(h_cf, "CFDictionaryGetValue");
  g_sc_dns.cfrel = (fn_cfrel_t)dlsym(h_cf, "CFRelease");

  fn_sc_create_t sc_create = (fn_sc_create_t)dlsym(h_sc, "SCDynamicStoreCreate");
  g_sc_dns.sc_copy = (fn_sc_copy_t)dlsym(h_sc, "SCDynamicStoreCopyValue");
  g_sc_dns.sc_set = (fn_sc_set_t)dlsym(h_sc, "SCDynamicStoreSetValue");
  g_sc_dns.sc_set_mult = (fn_sc_set_mult_t)dlsym(h_sc, "SCDynamicStoreSetMultiple");
  fn_sc_notify_keys_t sc_notify = (fn_sc_notify_keys_t)dlsym(h_sc, "SCDynamicStoreSetNotificationKeys");
  fn_sc_set_queue_t sc_queue = (fn_sc_set_queue_t)dlsym(h_sc, "SCDynamicStoreSetDispatchQueue");

  if (!g_sc_dns.cfstr || !g_sc_dns.cfarr || !g_sc_dns.cfdict || !g_sc_dns.cfarr_count ||
      !g_sc_dns.cfdict_get || !g_sc_dns.cfrel || !sc_create || !g_sc_dns.sc_copy ||
      !g_sc_dns.sc_set || !g_sc_dns.sc_set_mult || !sc_notify || !sc_queue) {
    return;
  }

  const uint32_t kUtf8 = 0x08000100u;
  void* name = g_sc_dns.cfstr(NULL, "dev.idroid.en0.publisher", kUtf8);
  g_sc_dns.svc_ipv4_key = g_sc_dns.cfstr(NULL, "State:/Network/Service/dev.idroid.en0/IPv4", kUtf8);
  g_sc_dns.svc_dns_key = g_sc_dns.cfstr(NULL, "State:/Network/Service/dev.idroid.en0/DNS", kUtf8);
  g_sc_dns.global_dns_key = g_sc_dns.cfstr(NULL, "State:/Network/Global/DNS", kUtf8);
  g_sc_dns.servers_key = g_sc_dns.cfstr(NULL, "ServerAddresses", kUtf8);
  void* supp_key = g_sc_dns.cfstr(NULL, "SupplementalMatchDomains", kUtf8);
  void* root_dom = g_sc_dns.cfstr(NULL, "", kUtf8);
  void* if_ip_key = g_sc_dns.cfstr(NULL, "State:/Network/Interface/en0/IPv4", kUtf8);
  void* if_lk_key = g_sc_dns.cfstr(NULL, "State:/Network/Interface/en0/Link", kUtf8);
  void* s0 = g_local_dns_ready ? g_sc_dns.cfstr(NULL, "127.0.0.1", kUtf8) : NULL;
  void* s1 = g_sc_dns.cfstr(NULL, "223.5.5.5", kUtf8);
  void* s2 = g_sc_dns.cfstr(NULL, "119.29.29.29", kUtf8);
  void* s3 = g_sc_dns.cfstr(NULL, "8.8.8.8", kUtf8);
  if (!name || !g_sc_dns.svc_ipv4_key || !g_sc_dns.svc_dns_key || !g_sc_dns.global_dns_key ||
      !g_sc_dns.servers_key || !supp_key || !root_dom || !if_ip_key || !if_lk_key ||
      (g_local_dns_ready && !s0) || !s1 || !s2 || !s3) {
    return;
  }

  const void* srv_vals[4];
  long n_init_srvs = 0;
  if (s0) srv_vals[n_init_srvs++] = s0;
  srv_vals[n_init_srvs++] = s1;
  srv_vals[n_init_srvs++] = s2;
  srv_vals[n_init_srvs++] = s3;
  void* srv_arr = g_sc_dns.cfarr(NULL, srv_vals, n_init_srvs, g_sc_dns.arr_cbs);
  const void* dom_vals[1] = {root_dom};
  void* dom_arr = g_sc_dns.cfarr(NULL, dom_vals, 1, g_sc_dns.arr_cbs);

  const void* sd_keys[2] = {g_sc_dns.servers_key, supp_key};
  const void* sd_vals[2] = {srv_arr, dom_arr};
  g_sc_dns.svc_dns_dict = g_sc_dns.cfdict(NULL, sd_keys, sd_vals, 2, g_sc_dns.dict_kcbs, g_sc_dns.dict_vcbs);

  const void* gd_keys[1] = {g_sc_dns.servers_key};
  const void* gd_vals[1] = {srv_arr};
  g_sc_dns.global_dns_dict = g_sc_dns.cfdict(NULL, gd_keys, gd_vals, 1, g_sc_dns.dict_kcbs, g_sc_dns.dict_vcbs);

  g_sc_dns.store = sc_create(NULL, name, sc_dns_changed_cb, NULL);
  if (g_sc_dns.store && g_sc_dns.svc_dns_dict) {
    g_sc_dns.ready = 1;
    const void* watch[5] = {
        if_ip_key, if_lk_key, g_sc_dns.svc_ipv4_key, g_sc_dns.svc_dns_key, g_sc_dns.global_dns_key};
    void* watch_arr = g_sc_dns.cfarr(NULL, watch, 5, g_sc_dns.arr_cbs);
    if (watch_arr) {
      (void)sc_notify(g_sc_dns.store, watch_arr, NULL);
      g_sc_dns.cfrel(watch_arr);
    }
    (void)sc_queue(g_sc_dns.store, g_bt_q);
    ensure_en0_service_and_dns_published();
  }
  if (s0) g_sc_dns.cfrel(s0);
  g_sc_dns.cfrel(s1);
  g_sc_dns.cfrel(s2);
  g_sc_dns.cfrel(s3);
  g_sc_dns.cfrel(supp_key);
  g_sc_dns.cfrel(root_dom);
  g_sc_dns.cfrel(if_ip_key);
  g_sc_dns.cfrel(if_lk_key);
  if (srv_arr) g_sc_dns.cfrel(srv_arr);
  if (dom_arr) g_sc_dns.cfrel(dom_arr);
  g_sc_dns.cfrel(name);
}

int main(void) {
  pthread_mutex_init(&g_cmd_lock, NULL);
  pthread_mutex_init(&g_cp_lock, NULL);
  g_bt_q = dispatch_queue_create("dev.idroid.bt.queue", NULL);
  g_local_dns_ready = serve_dns_queries();
  dispatch_async(g_bt_q, ^{
    setup_wan_dns_dynamic_store();
  });
  refresh_state_from_host_ex(true);
  refresh_devices_from_host_ex(true);

  pthread_t sub_th;
  if (pthread_create(&sub_th, NULL, subscribe_thread_main, NULL) == 0) {
    pthread_detach(sub_th);
  }

  for (size_t i = 0; i < sizeof(kServices) / sizeof(kServices[0]); ++i) {
    start_mach_service(kServices[i]);
  }
  dispatch_main();
  return 0;
}
