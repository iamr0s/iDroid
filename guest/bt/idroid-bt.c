// SPDX-License-Identifier: GPL-3.0-or-later

// Guest MobileBluetooth / CoreBluetooth XPC daemon (/usr/libexec/idroid-bt).
// Bridges Apple's com.apple.server.bluetooth.*.xpc services (MobileBluetooth.framework /
// BluetoothManager.framework / CoreBluetooth.framework) to HostBluetooth.java over
// private Unix socket /private/var/run/idroid-bt.sock.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if __has_include(<xpc/xpc.h>)
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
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
#include <unistd.h>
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
void dispatch_sync(dispatch_queue_t, void (^)(void));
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

// MobileBluetooth boolean / power-mode convention: true/on is encoded as 0xFFFFFFFF.
#define BT_TRUE 0xFFFFFFFFULL
#define BT_FALSE 0ULL
#define HOST_BT_SOCK_PATH "/private/var/run/idroid-bt.sock"
#define MAX_BT_DEVS 128
#define DEV_DISCOVERY_TTL_MS 90000ULL
#define MAX_PEERS 64
#define MAX_CBS_PER_PEER 8

// MobileBluetooth encodes the owning session ID in bits [31:16] of each handle
// (sessionID, localDeviceID, accessoryManagerID, discoveryAgentID, pairingAgentID,
// and BTDevice).
#define DEV_HANDLE_BASE 0x1001ULL
#define DEV_HANDLE_MAX  0xFFFEULL

#define BT_CONN_ACL  1
#define BT_CONN_HFP  2
#define BT_CONN_A2DP 4

#define BT_SERVICE_HANDSFREE  0x00000001ULL
#define BT_SERVICE_AUDIO_SINK 0x00000008ULL

typedef struct {
  uint64_t mac_id;
  uint64_t handle_id;
  uint64_t last_seen_ms;
  uint64_t sync_gen;
  char mac[18];
  char name[128];
  uint32_t bt_class;
  int bonded;
  int connected;
  int conn_mask;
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
} BtPeer;

static dispatch_queue_t g_bt_q;
static dispatch_queue_t g_host_rpc_q;
static pthread_mutex_t g_cmd_lock;
static BtDev g_devs[MAX_BT_DEVS];
static int g_ndevs = 0;
static BtPeer g_peers[MAX_PEERS];
static int g_npeers = 0;
static int g_bt_enabled = 1;
static int g_discoverable = 0;
static int g_scanning = 0;
static char g_adapter_name[128] = "iPhone";
static char g_local_mac[18] = "02:00:00:00:00:02";
static uint64_t g_next_session_seq = 1;
static uint64_t g_next_dev_handle = DEV_HANDLE_BASE;
static volatile int g_sub_connected = 0;
static uint64_t g_last_state_sync_ms = 0;
static uint64_t g_last_devs_sync_ms = 0;
static uint64_t g_last_scan_rpc_ms = 0;
static uint64_t g_sync_gen = 0;
static volatile uint64_t g_last_connect_fail_ms = 0;

static uint64_t now_mono_ms(void) {
  uint64_t cnt = 0, freq = 0;
  __asm__ volatile("mrs %0, cntvct_el0" : "=r"(cnt));
  __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
  if (!freq) return 0;
  return (cnt / freq) * 1000ULL + ((cnt % freq) * 1000ULL) / freq;
}

static uint64_t alloc_session_id(void) {
  uint64_t seq = g_next_session_seq++;
  if (seq > 0x7ffeULL) {
    g_next_session_seq = 2;
    seq = 1;
  }
  return seq << 16;
}

static uint64_t alloc_dev_handle_id(void) {
  for (uint32_t tries = 0; tries < (uint32_t)(DEV_HANDLE_MAX - DEV_HANDLE_BASE + 1); ++tries) {
    uint64_t h = g_next_dev_handle++;
    if (g_next_dev_handle > DEV_HANDLE_MAX) g_next_dev_handle = DEV_HANDLE_BASE;
    bool in_use = false;
    for (int i = 0; i < g_ndevs; ++i) {
      if (g_devs[i].handle_id == h) {
        in_use = true;
        break;
      }
    }
    if (!in_use) return h;
  }
  return DEV_HANDLE_BASE;
}

static uint64_t peer_dev_handle(const BtPeer* bp, int dev_idx) {
  uint64_t sid = bp ? bp->session_id : 0x00010000ULL;
  uint64_t low = (dev_idx >= 0 && dev_idx < g_ndevs && g_devs[dev_idx].handle_id)
                     ? g_devs[dev_idx].handle_id
                     : (DEV_HANDLE_BASE + (uint64_t)dev_idx);
  return sid | low;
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
    g_last_connect_fail_ms = now_mono_ms();
    return -1;
  }
  g_last_connect_fail_ms = 0;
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

static void host_cmd_fire_async(const char* cmd) {
  if (!cmd || !g_host_rpc_q) return;
  size_t len = strlen(cmd) + 1;
  char* copy = (char*)malloc(len);
  if (!copy) return;
  memcpy(copy, cmd, len);
  dispatch_async(g_host_rpc_q, ^{
    char resp[128];
    host_cmd_one_line(copy, resp, sizeof resp);
    free(copy);
  });
}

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
    host_cmd_fire_async("SCAN_STOP");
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

static uint64_t service_mask_for_conn(int conn_mask) {
  uint64_t mask = 0ULL;
  if (conn_mask & BT_CONN_HFP) mask |= BT_SERVICE_HANDSFREE;
  if (conn_mask & BT_CONN_A2DP) mask |= BT_SERVICE_AUDIO_SINK;
  return mask;
}

static void broadcast_service_mask_event(int dev_idx, uint64_t mask, bool connected) {
  if (dev_idx < 0 || dev_idx >= g_ndevs || mask == 0ULL) return;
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
      xpc_dictionary_set_uint64(args, "kCBMsgArgEventType", connected ? 0ULL : 1ULL);
      xpc_dictionary_set_uint64(args, "kCBMsgArgEvent", connected ? 11ULL : 12ULL);
      send_xpc_event(bp->conn, "kCBMsgIdServiceEvent", args);
      xpc_release(args);
    }
  }
}

static void broadcast_service_event_idx(int dev_idx, int prev_conn_mask, int next_conn_mask) {
  uint64_t prev_m = service_mask_for_conn(prev_conn_mask);
  uint64_t next_m = service_mask_for_conn(next_conn_mask);
  uint64_t added = next_m & ~prev_m;
  uint64_t removed = prev_m & ~next_m;
  if (added) broadcast_service_mask_event(dev_idx, added, true);
  if (removed) broadcast_service_mask_event(dev_idx, removed, false);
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

static bool is_session_dev_handle(uint64_t handle) {
  uint64_t low = handle & 0xFFFFULL;
  return (handle & 0xFFFFFFFF00000000ULL) == 0 && low >= DEV_HANDLE_BASE && low <= DEV_HANDLE_MAX;
}

static BtDev* resolve_dev_handle(uint64_t handle, int* out_idx, char out_mac[18]) {
  if (is_session_dev_handle(handle)) {
    uint64_t low = handle & 0xFFFFULL;
    for (int i = 0; i < g_ndevs; ++i) {
      if (g_devs[i].handle_id == low) {
        if (out_idx) *out_idx = i;
        if (out_mac) strncpy(out_mac, g_devs[i].mac, 18);
        return &g_devs[i];
      }
    }
    // Expired or evicted session-scoped handle: never fabricate a MAC from its numeric value.
    if (out_idx) *out_idx = -1;
    if (out_mac) out_mac[0] = '\0';
    return NULL;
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

static void remove_dev_at(int idx, bool emit_lost) {
  if (idx < 0 || idx >= g_ndevs) return;
  if (emit_lost && g_scanning) {
    broadcast_discovery_event_idx(idx, 1ULL);  // BT_DISCOVERY_DEVICE_LOST
  }
  if (idx != g_ndevs - 1) {
    g_devs[idx] = g_devs[g_ndevs - 1];
  }
  g_ndevs--;
}

static void expire_stale_devs(uint64_t now, bool emit_lost) {
  for (int i = 0; i < g_ndevs; ) {
    BtDev* d = &g_devs[i];
    if (!d->bonded && !d->connected && d->last_seen_ms > 0 && now >= d->last_seen_ms &&
        (now - d->last_seen_ms) > DEV_DISCOVERY_TTL_MS) {
      remove_dev_at(i, emit_lost);
    } else {
      ++i;
    }
  }
}

static int upsert_dev_fields(const char* mac, int bonded, int conn_mask, uint32_t bt_class,
                             int rssi, const char* name, bool emit_events, uint64_t sub_gen) {
  uint64_t now = now_mono_ms();
  uint64_t mac_id = mac_str_to_id(mac, NULL);
  int idx = find_dev_idx_by_mac_id(mac_id);
  bool is_new = false;
  int prev_bonded = 0, prev_conn = 0, prev_conn_mask = 0;
  uint32_t prev_cls = 0;
  char prev_name[128] = {0};
  BtDev* d = NULL;
  if (idx < 0) {
    if (g_ndevs >= MAX_BT_DEVS) {
      expire_stale_devs(now, emit_events);
    }
    if (g_ndevs >= MAX_BT_DEVS) {
      int evict = -1;
      for (int i = 0; i < g_ndevs; ++i) {
        if (g_devs[i].bonded || g_devs[i].connected) continue;
        if (evict < 0 || g_devs[i].last_seen_ms < g_devs[evict].last_seen_ms) {
          evict = i;
        }
      }
      if (evict < 0) return -1;
      remove_dev_at(evict, emit_events);
    }
    idx = g_ndevs++;
    d = &g_devs[idx];
    memset(d, 0, sizeof *d);
    d->mac_id = mac_id;
    d->handle_id = alloc_dev_handle_id();
    id_to_mac_str(mac_id, d->mac);
    is_new = true;
  } else {
    d = &g_devs[idx];
    prev_bonded = d->bonded;
    prev_conn = d->connected;
    prev_conn_mask = d->conn_mask;
    prev_cls = d->bt_class;
    strncpy(prev_name, d->name, sizeof(prev_name) - 1);
  }
  d->last_seen_ms = now;
  if (sub_gen > 0) d->sync_gen = sub_gen;
  uint32_t eff_cls = bt_class ? bt_class : 0x0408u;
  int connected = (conn_mask != 0) ? 1 : 0;
  d->bonded = bonded;
  d->connected = connected;
  d->conn_mask = conn_mask;
  d->bt_class = eff_cls;
  d->rssi = rssi;
  if (name && name[0]) {
    strncpy(d->name, name, sizeof(d->name) - 1);
    d->name[sizeof(d->name) - 1] = '\0';
  } else if (!d->name[0]) {
    strncpy(d->name, d->mac, sizeof(d->name) - 1);
  }
  bool state_changed = is_new || (prev_bonded != bonded) || (prev_conn_mask != conn_mask) ||
                       (prev_cls != eff_cls) || (strcmp(prev_name, d->name) != 0);
  if (emit_events) {
    // Emit DiscoveryEvent ONLY on new device or real metadata/state transition — never on pure RSSI jitter!
    if (state_changed && (is_new || g_scanning)) {
      broadcast_discovery_event_idx(idx, is_new ? 0ULL : 2ULL);
    }
    if (!is_new && prev_bonded != bonded) {
      broadcast_local_event(4ULL);  // BT_LOCAL_DEVICE_PAIRING_STATUS_CHANGED
    }
    if ((is_new && conn_mask != 0) || (!is_new && prev_conn_mask != conn_mask)) {
      broadcast_service_event_idx(idx, is_new ? 0 : prev_conn_mask, conn_mask);
      if ((is_new && connected) || (!is_new && prev_conn != connected)) {
        broadcast_accessory_event_idx(idx);
      }
      broadcast_local_event(5ULL);  // BT_LOCAL_DEVICE_CONNECTION_STATUS_CHANGED
    }
  }
  return idx;
}

static void reconcile_devices_for_sync_gen(uint64_t expected_gen) {
  bool any_bonded_removed = false;
  bool any_conn_removed = false;
  for (int i = 0; i < g_ndevs; ) {
    BtDev* d = &g_devs[i];
    if (d->sync_gen != expected_gen) {
      if (d->bonded) any_bonded_removed = true;
      if (d->connected || d->conn_mask != 0) {
        any_conn_removed = true;
        int old_mask = d->conn_mask;
        d->connected = 0;
        d->conn_mask = 0;
        broadcast_service_event_idx(i, old_mask, 0);
        broadcast_accessory_event_idx(i);
      }
      remove_dev_at(i, true);
    } else {
      ++i;
    }
  }
  if (any_bonded_removed) broadcast_local_event(4ULL);
  if (any_conn_removed) broadcast_local_event(5ULL);
}

static void parse_dev_line(const char* rest, bool emit_events, uint64_t sub_gen) {
  char mac[32] = {0}, cls_hex[32] = {0};
  int bonded = 0, connected = 0, rssi = -60, consumed = 0;
  if (sscanf(rest, "%31s %d %d %31s %d %n", mac, &bonded, &connected, cls_hex, &rssi, &consumed) >= 5) {
    const char* name = rest + consumed;
    while (*name == ' ') name++;
    uint32_t bt_cls = (uint32_t)strtoul(cls_hex, NULL, 16);
    upsert_dev_fields(mac, bonded, connected, bt_cls, rssi, name, emit_events, sub_gen);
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
  bool have_state = false;
  int next_en = 1, next_disc = 0;
  char next_name[128] = {0};
  if (host_cmd_one_line("STATE", line, sizeof line) == 0 && strncmp(line, "OK STATE ", 9) == 0) {
    int present = 1, enabled = 1, p1 = 1, p2 = 1, disc = 0, consumed = 0;
    if (sscanf(line + 9, "%d %d %d %d %d %n", &present, &enabled, &p1, &p2, &disc, &consumed) >= 5) {
      have_state = true;
      next_en = enabled ? 1 : 0;
      next_disc = (enabled && disc) ? 1 : 0;
      const char* nm = line + 9 + consumed;
      while (*nm == ' ') nm++;
      if (*nm) {
        strncpy(next_name, nm, sizeof(next_name) - 1);
        next_name[sizeof(next_name) - 1] = '\0';
      }
    }
  }
  bool have_mac = false;
  char next_mac[32] = {0};
  if (strncmp(g_local_mac, "02:00:00:00:00:", 15) == 0) {
    char mline[128];
    if (host_cmd_one_line("LOCAL_ADDR", mline, sizeof mline) == 0 &&
        strncmp(mline, "OK LOCAL_ADDR ", 14) == 0) {
      have_mac = true;
      strncpy(next_mac, mline + 14, sizeof(next_mac) - 1);
      next_mac[sizeof(next_mac) - 1] = '\0';
    }
  }
  if ((have_state || have_mac) && g_bt_q) {
    size_t name_len = (have_state && next_name[0]) ? strlen(next_name) : 0;
    char* name_copy = name_len ? (char*)malloc(name_len + 1) : NULL;
    if (name_copy) memcpy(name_copy, next_name, name_len + 1);
    size_t mac_len = have_mac ? strlen(next_mac) : 0;
    char* mac_copy = mac_len ? (char*)malloc(mac_len + 1) : NULL;
    if (mac_copy) memcpy(mac_copy, next_mac, mac_len + 1);
    dispatch_async(g_bt_q, ^{
      if (mac_copy) {
        update_local_mac(mac_copy);
        free(mac_copy);
      }
      if (have_state && !g_sub_connected) {
        int power_changed = (g_bt_enabled != next_en);
        int disc_changed = (g_discoverable != next_disc);
        g_bt_enabled = next_en;
        g_discoverable = next_disc;
        if (name_copy) {
          strncpy(g_adapter_name, name_copy, sizeof(g_adapter_name) - 1);
          g_adapter_name[sizeof(g_adapter_name) - 1] = '\0';
        }
        g_last_state_sync_ms = now_mono_ms();
        if (power_changed) broadcast_local_event(0ULL);
        if (disc_changed) broadcast_local_event(1ULL);
      }
      if (name_copy) free(name_copy);
    });
  }
}

static void refresh_state_from_host(void) {
  // Never block XPC replies on g_bt_q: subscribe_thread_main maintains real-time state.
  if (g_sub_connected) return;
  uint64_t now = now_mono_ms();
  uint64_t fail_ms = g_last_connect_fail_ms;
  if (fail_ms > 0 && now >= fail_ms && (now - fail_ms) < 1500ULL) return;
  if (now > 0 && g_last_state_sync_ms > 0 && (now - g_last_state_sync_ms) < 3000ULL) return;
  g_last_state_sync_ms = now;
  if (g_host_rpc_q) {
    dispatch_async(g_host_rpc_q, ^{
      refresh_state_from_host_ex(true);
    });
  }
}

static void refresh_devices_from_host(void) {
  // Never block XPC replies on g_bt_q: subscribe_thread_main streams real-time EVENT_DEV updates.
  if (g_sub_connected) return;
  uint64_t now = now_mono_ms();
  uint64_t fail_ms = g_last_connect_fail_ms;
  if (fail_ms > 0 && now >= fail_ms && (now - fail_ms) < 1500ULL) return;
  if (now > 0 && g_last_devs_sync_ms > 0 && (now - g_last_devs_sync_ms) < 3000ULL) return;
  g_last_devs_sync_ms = now;
  uint64_t start_gen = g_sync_gen;
  if (g_host_rpc_q) {
    dispatch_async(g_host_rpc_q, ^{
      pthread_mutex_lock(&g_cmd_lock);
      int fd = connect_host_bt();
      if (fd < 0) {
        pthread_mutex_unlock(&g_cmd_lock);
        return;
      }
      (void)send(fd, "DEVICES\n", 8, 0);
      char* buf = (char*)malloc(16384);
      if (!buf) {
        close(fd);
        pthread_mutex_unlock(&g_cmd_lock);
        return;
      }
      size_t total = 0;
      ssize_t r;
      while (total + 1 < 16384 && (r = recv(fd, buf + total, 16384 - 1 - total, 0)) > 0) {
        total += (size_t)r;
        buf[total] = '\0';
        if (strstr(buf, "OK DEVICES") || strstr(buf, "ERR ")) break;
      }
      buf[total] = '\0';
      close(fd);
      pthread_mutex_unlock(&g_cmd_lock);

      dispatch_async(g_bt_q, ^{
        if (g_sub_connected || g_sync_gen != start_gen) {
          free(buf);
          return;
        }
        char* p = buf;
        while (*p) {
          char* nl = strchr(p, '\n');
          if (nl) *nl = '\0';
          size_t l = strlen(p);
          if (l > 0 && p[l - 1] == '\r') p[l - 1] = '\0';
          if (strncmp(p, "DEV ", 4) == 0) {
            parse_dev_line(p + 4, true, 0);
          }
          if (!nl) break;
          p = nl + 1;
        }
        g_last_devs_sync_ms = now_mono_ms();
        free(buf);
      });
    });
  }
}

static void* subscribe_thread_main(void* arg) {
  (void)arg;
  char rx[4096];
  unsigned int retry_us = 150000;
  uint64_t sub_seq = 0;
  for (;;) {
    int fd = connect_host_bt();
    if (fd < 0) {
      dispatch_async(g_bt_q, ^{ g_sub_connected = 0; });
      usleep(retry_us);
      if (retry_us < 1000000) retry_us += 150000;
      continue;
    }
    retry_us = 150000;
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
          uint64_t cur_gen = ++sub_seq;
          dispatch_async(g_bt_q, ^{
            g_sub_connected = 1;
            g_sync_gen = cur_gen;
            uint64_t ts = now_mono_ms();
            g_last_state_sync_ms = ts;
            g_last_devs_sync_ms = ts;
          });
        } else if (strcmp(start, "EVENT_SYNC_DONE") == 0) {
          uint64_t cur_gen = sub_seq;
          dispatch_async(g_bt_q, ^{
            g_sub_connected = 1;
            if (cur_gen > 0) {
              g_sync_gen = cur_gen;
              reconcile_devices_for_sync_gen(cur_gen);
            }
          });
        } else if (strncmp(start, "EVENT_LOCAL_ADDR ", 17) == 0) {
          size_t slen = strlen(start + 17) + 1;
          char* copy = (char*)malloc(slen);
          if (copy) {
            memcpy(copy, start + 17, slen);
            dispatch_async(g_bt_q, ^{
              g_sub_connected = 1;
              update_local_mac(copy);
              free(copy);
            });
          }
        } else if (strncmp(start, "EVENT_ADAPTER ", 14) == 0 ||
                   strncmp(start, "EVENT_DEV ", 10) == 0 ||
                   strncmp(start, "EVENT_SCAN_STATE ", 17) == 0) {
          uint64_t cur_gen = sub_seq;
          size_t slen = strlen(start) + 1;
          char* copy = (char*)malloc(slen);
          if (copy) {
            memcpy(copy, start, slen);
            dispatch_async(g_bt_q, ^{
              g_sub_connected = 1;
              uint64_t ts = now_mono_ms();
              if (strncmp(copy, "EVENT_ADAPTER ", 14) == 0) {
                g_last_state_sync_ms = ts;
                int en = 1, disc = 0, c = 0;
                if (sscanf(copy + 14, "%d %d %n", &en, &disc, &c) >= 2) {
                  int next_en = en ? 1 : 0;
                  int next_disc = (next_en && disc) ? 1 : 0;
                  int power_changed = (g_bt_enabled != next_en);
                  int disc_changed = (g_discoverable != next_disc);
                  g_bt_enabled = next_en;
                  g_discoverable = next_disc;
                  const char* nm = copy + 14 + c;
                  while (*nm == ' ') nm++;
                  if (*nm) {
                    strncpy(g_adapter_name, nm, sizeof(g_adapter_name) - 1);
                    g_adapter_name[sizeof(g_adapter_name) - 1] = '\0';
                  }
                  if (power_changed) {
                    broadcast_local_event(0ULL);
                  }
                  if (disc_changed) {
                    broadcast_local_event(1ULL);
                  }
                }
              } else if (strncmp(copy, "EVENT_DEV ", 10) == 0) {
                g_last_devs_sync_ms = ts;
                parse_dev_line(copy + 10, true, cur_gen);
              } else if (strncmp(copy, "EVENT_SCAN_STATE ", 17) == 0) {
                int active = 0;
                if (sscanf(copy + 17, "%d", &active) == 1 && !active) {
                  g_scanning = 0;
                  g_last_scan_rpc_ms = 0;
                  for (int i = 0; i < g_npeers; ++i) {
                    BtPeer* peer_i = &g_peers[i];
                    for (int a = 0; a < peer_i->n_disc_agents; ++a) {
                      if (!peer_i->disc_agents[a].scanning) continue;
                      peer_i->disc_agents[a].scanning = 0;
                      xpc_object_t st = xpc_dictionary_create(NULL, NULL, 0);
                      xpc_dictionary_set_uint64(st, "kCBMsgArgDiscoveryAgentID", peer_i->disc_agents[a].agent_id);
                      xpc_dictionary_set_uint64(st, "kCBMsgArgID", peer_i->disc_agents[a].cbid);
                      xpc_dictionary_set_uint64(st, "kCBMsgArgBTDevice", 0);
                      xpc_dictionary_set_uint64(st, "kCBMsgArgResult", 0);
                      xpc_dictionary_set_uint64(st, "kCBMsgArgStatus", 0ULL);
                      send_xpc_event(peer_i->conn, "kCBMsgIdDiscoveryAgentStatusEvent", st);
                      xpc_release(st);
                    }
                  }
                }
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
    dispatch_async(g_bt_q, ^{ g_sub_connected = 0; });
    close(fd);
    usleep(200000);
  }
  return NULL;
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
    char resp[128] = {0};
    int ok = (host_cmd_one_line(want_on ? "SET_POWER 1" : "SET_POWER 0", resp, sizeof resp) == 0 &&
              strncmp(resp, "OK", 2) == 0);
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", ok ? 0ULL : 1ULL);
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
    if (strncmp(g_local_mac, "02:00:00:00:00:", 15) == 0) refresh_state_from_host();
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
    char resp[128] = {0};
    int ok = (host_cmd_one_line(want_disc ? "SET_DISCOVERABLE 1 180" : "SET_DISCOVERABLE 0 0", resp, sizeof resp) == 0 &&
              strncmp(resp, "OK", 2) == 0);
    if (ok) g_discoverable = want_disc;
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", ok ? 0ULL : 1ULL);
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
    if (strcmp(msg_id, "kCBMsgIdDiscoveryAgentGetDevicesMsg") == 0) {
      expire_stale_devs(now_mono_ms(), false);
    }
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
    int agent_idx = -1;
    if (bp) {
      for (int a = 0; a < bp->n_disc_agents; ++a) {
        if (!req_agent || bp->disc_agents[a].agent_id == req_agent) {
          agent_idx = a;
          agent_id = bp->disc_agents[a].agent_id;
          cbid = bp->disc_agents[a].cbid;
          break;
        }
      }
      if (agent_idx < 0 && bp->n_disc_agents > 0) {
        agent_idx = bp->n_disc_agents - 1;
        agent_id = bp->disc_agents[agent_idx].agent_id;
        cbid = bp->disc_agents[agent_idx].cbid;
      }
    }
    int scan_ok = 0;
    uint64_t now_scan = now_mono_ms();
    if (g_scanning && g_last_scan_rpc_ms && now_scan >= g_last_scan_rpc_ms &&
        (now_scan - g_last_scan_rpc_ms) < 8000ULL) {
      scan_ok = 1;
    } else {
      __block int start_ok = 0;
      if (g_host_rpc_q) {
        dispatch_sync(g_host_rpc_q, ^{
          char resp[128] = {0};
          if (host_cmd_one_line("SCAN_START", resp, sizeof resp) == 0 && strncmp(resp, "OK", 2) == 0) {
            start_ok = 1;
          }
        });
      } else {
        char resp[128] = {0};
        if (host_cmd_one_line("SCAN_START", resp, sizeof resp) == 0 && strncmp(resp, "OK", 2) == 0) {
          start_ok = 1;
        }
      }
      if (start_ok) {
        g_last_scan_rpc_ms = now_scan;
        scan_ok = 1;
      }
    }
    if (!scan_ok) {
      g_scanning = 0;
      if (bp && agent_idx >= 0) bp->disc_agents[agent_idx].scanning = 0;
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 1ULL);
    } else {
      if (bp && agent_idx >= 0) bp->disc_agents[agent_idx].scanning = 1;
      g_scanning = 1;
      refresh_devices_from_host();
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);

      uint64_t peer_sid = bp ? bp->session_id : 0x00010000ULL;
      xpc_connection_t p_ret = (xpc_connection_t)xpc_retain(peer);
      dispatch_async(g_bt_q, ^{
        BtPeer* cur_peer = get_or_add_peer(p_ret, false);
        bool still_active = false;
        if (g_scanning && cur_peer) {
          for (int a = 0; a < cur_peer->n_disc_agents; ++a) {
            if (cur_peer->disc_agents[a].agent_id == agent_id && cur_peer->disc_agents[a].scanning) {
              still_active = true;
              break;
            }
          }
        }
        if (!still_active) {
          xpc_release(p_ret);
          return;
        }
        expire_stale_devs(now_mono_ms(), false);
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
          xpc_dictionary_set_uint64(da, "kCBMsgArgBTDevice", peer_sid | g_devs[i].handle_id);
          xpc_dictionary_set_uint64(da, "kCBMsgArgEvent", 0ULL);
          xpc_dictionary_set_uint64(da, "kCBMsgArgAttributes", 0xFFFFFFFFULL);
          send_xpc_event(p_ret, "kCBMsgIdDiscoveryAgentDiscoveryEvent", da);
          xpc_release(da);
        }
        xpc_release(p_ret);
      });
    }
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
    int ok = 0;
    if (tmac && tmac[0] && strcmp(tmac, "00:00:00:00:00:00") != 0) {
      char cmd[64], resp[128];
      snprintf(cmd, sizeof cmd, "UNPAIR %s", tmac);
      if (host_cmd_one_line(cmd, resp, sizeof resp) == 0 && strncmp(resp, "OK", 2) == 0) {
        ok = 1;
      }
    }
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", ok ? 0ULL : 1ULL);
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
    }
    int idx = mac_id ? find_dev_idx_by_mac_id(mac_id) : -1;
    if (mac_id && idx < 0) {
      refresh_devices_from_host();
      idx = find_dev_idx_by_mac_id(mac_id);
    }
    if (mac_id && idx < 0) {
      char mac[18];
      id_to_mac_str(mac_id, mac);
      idx = upsert_dev_fields(mac, 0, 0, 0x0408u, -60, mac, false, 0);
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

    if (!d && raw_handle != 0 && is_session_dev_handle(raw_handle)) {
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 1ULL);
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetAddressStringMsg") == 0) {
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
      uint64_t mask = 0x0001801BULL;
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgServiceMask", mask);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgServices", mask);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetConnectedServicesMsg") == 0) {
      uint64_t mask = d ? service_mask_for_conn(d->conn_mask) : 0ULL;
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
      char cmd[64], resp[128];
      resp[0] = '\0';
      snprintf(cmd, sizeof cmd, "CONNECT %s", mac);
      host_cmd_one_line(cmd, resp, sizeof resp);
      int ok = (strncmp(resp, "OK", 2) == 0);
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", ok ? 0ULL : 1ULL);
    } else if (strcmp(msg_id, "kCBMsgIdDeviceDisconnectMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDevicePhysicalLinkDisconnectMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceDisconnectServicesMsg") == 0) {
      char cmd[64], resp[128];
      resp[0] = '\0';
      snprintf(cmd, sizeof cmd, "DISCONNECT %s", mac);
      host_cmd_one_line(cmd, resp, sizeof resp);
      int ok = (strncmp(resp, "OK", 2) == 0);
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", ok ? 0ULL : 1ULL);
    } else if (strcmp(msg_id, "kCBMsgIdDeviceUnpairMsg") == 0) {
      char cmd[64], resp[128];
      resp[0] = '\0';
      snprintf(cmd, sizeof cmd, "UNPAIR %s", mac);
      host_cmd_one_line(cmd, resp, sizeof resp);
      int ok = (strncmp(resp, "OK", 2) == 0);
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", ok ? 0ULL : 1ULL);
    } else if (strcmp(msg_id, "kCBMsgIdDevicePairMsg") == 0) {
      char cmd[64], resp[128];
      resp[0] = '\0';
      snprintf(cmd, sizeof cmd, "PAIR %s", mac);
      host_cmd_one_line(cmd, resp, sizeof resp);
      int ok = (strncmp(resp, "OK", 2) == 0);
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", ok ? 0ULL : 1ULL);
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetComPortForServiceMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceGetComPortForServiceWithSandboxExtensionMsg") == 0) {
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 1ULL);
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceGetServiceSettingsMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceGetAdvertisedValueForKeyMsg") == 0) {
      // Return result=1 (not set) with an empty string value so callers that read
      // kCBMsgArgValue unconditionally do not observe NULL.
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
        xpc_dictionary_set_string(reply, "kCBMsgArgModelNumber", "Generic");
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

static void handle_any_xpc_request(xpc_connection_t peer, xpc_object_t req) {
  xpc_object_t id_val = xpc_dictionary_get_value(req, "kCBMsgId");
  if (id_val && xpc_get_type(id_val) == XPC_TYPE_STRING) {
    const char* msg_id = xpc_dictionary_get_string(req, "kCBMsgId");
    if (msg_id) {
      handle_mobile_bluetooth_msg(peer, req, msg_id);
      return;
    }
  }
  xpc_object_t reply = xpc_dictionary_create_reply(req);
  if (reply) {
    xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 1ULL);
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
};

int main(void) {
  pthread_mutex_init(&g_cmd_lock, NULL);
  g_bt_q = dispatch_queue_create("dev.idroid.bt.queue", NULL);
  g_host_rpc_q = dispatch_queue_create("dev.idroid.bt.rpc", NULL);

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
