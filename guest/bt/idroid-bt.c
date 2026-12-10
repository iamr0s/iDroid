// SPDX-License-Identifier: GPL-3.0-or-later

// Guest MobileBluetooth + CarPlay RFCOMM PTY XPC daemon (/usr/libexec/idroid-bt).
// Replaces crashing /usr/sbin/bluetoothd on non-root Android by bridging Apple's
// com.apple.server.bluetooth.general.xpc (MobileBluetooth.framework / BluetoothManager.framework)
// and CarPlay iAP2 com-port PTYs (openpty <-> RFCOMM_RAW) to HostBluetooth.java (127.0.0.1:27044).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if __has_include(<xpc/xpc.h>)
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>
#include <util.h>
#include <xpc/xpc.h>

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");
#else
typedef long ssize_t;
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

#define AF_INET 2
#define SOCK_STREAM 1
#define SHUT_RDWR 2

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

int close(int);
ssize_t read(int, void*, size_t);
ssize_t write(int, const void*, size_t);
int socket(int, int, int);
int connect(int, const struct sockaddr*, uint32_t);
ssize_t send(int, const void*, size_t, int);
ssize_t recv(int, void*, size_t, int);
int shutdown(int, int);
int usleep(unsigned int);
unsigned int sleep(unsigned int);

int pthread_create(pthread_t*, const void*, void* (*)(void*), void*);
int pthread_detach(pthread_t);
int pthread_mutex_init(pthread_mutex_t*, const void*);
int pthread_mutex_lock(pthread_mutex_t*);
int pthread_mutex_unlock(pthread_mutex_t*);
int openpty(int*, int*, char*, void*, void*);

typedef void* dispatch_queue_t;
extern struct dispatch_queue_s { char _opaque[64]; } _dispatch_main_q;
#define dispatch_get_main_queue() ((dispatch_queue_t)&_dispatch_main_q)
dispatch_queue_t dispatch_queue_create(const char*, void*);
void dispatch_async(dispatch_queue_t, void (^)(void));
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

// MobileBluetooth BTBool / BTPowerMode convention: true/on checks `cmn w8, #1` (0xFFFFFFFF)
#define BT_TRUE 0xFFFFFFFFULL
#define BT_FALSE 0ULL
#define HOST_BT_PORT 27044
#define MAX_BT_DEVS 128
#define MAX_PEERS 64

typedef struct {
  uint64_t id;
  char mac[18];
  char name[128];
  uint32_t bt_class;
  int bonded;
  int connected;
  int carplay;
  int rssi;
} BtDev;

typedef struct {
  xpc_connection_t conn;
  int want_local;
  int want_discovery;
  int want_pairing;
  int want_service;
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
static int g_scanning = 0;
static char g_adapter_name[128] = "iPhone";
static uint64_t g_next_session = 1;

static uint16_t bswap16_u(uint16_t x) { return (uint16_t)((x >> 8) | (x << 8)); }
static uint32_t bswap32_u(uint32_t x) {
  return ((x >> 24) & 0xff) | ((x >> 8) & 0xff00) | ((x << 8) & 0xff0000) | ((x << 24) & 0xff000000u);
}

static int connect_host_bt(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof sa);
  sa.sin_len = sizeof sa;
  sa.sin_family = AF_INET;
  sa.sin_port = bswap16_u(HOST_BT_PORT);
  sa.sin_addr.s_addr = bswap32_u(0x7f000001u);
  if (connect(fd, (struct sockaddr*)&sa, sizeof sa) != 0) {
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
  return p;
}

static void remove_peer(xpc_connection_t conn) {
  for (int i = 0; i < g_npeers; ++i) {
    if (g_peers[i].conn == conn) {
      xpc_release(g_peers[i].conn);
      g_peers[i] = g_peers[g_npeers - 1];
      g_npeers--;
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

static void broadcast_local_event(uint64_t event_type) {
  xpc_object_t args = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_uint64(args, "kCBMsgArgEventType", event_type);
  xpc_dictionary_set_uint64(args, "kCBMsgArgResult", 0);
  for (int i = 0; i < g_npeers; ++i) {
    if (g_peers[i].want_local) send_xpc_event(g_peers[i].conn, "kCBMsgIdLocalDeviceStatusEvent", args);
  }
  xpc_release(args);
}

static void broadcast_discovery_event(uint64_t dev_id, uint64_t ev_code) {
  xpc_object_t args = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_uint64(args, "kCBMsgArgBTDevice", dev_id);
  xpc_dictionary_set_uint64(args, "kCBMsgArgEvent", ev_code);
  xpc_dictionary_set_uint64(args, "kCBMsgArgAttributes", 0xFFFFFFFFULL);
  for (int i = 0; i < g_npeers; ++i) {
    if (g_peers[i].want_discovery) send_xpc_event(g_peers[i].conn, "kCBMsgIdDiscoveryAgentDiscoveryEvent", args);
  }
  xpc_release(args);
}

static void broadcast_service_event(const BtDev* d) {
  uint64_t mask = d->carplay ? 0xFFFFFFFFULL : 0x0001801BULL;
  xpc_object_t args = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_uint64(args, "kCBMsgArgResult", 0);
  xpc_dictionary_set_uint64(args, "kCBMsgArgBTDevice", d->id);
  xpc_dictionary_set_uint64(args, "kCBMsgArgServiceMask", mask);
  xpc_dictionary_set_uint64(args, "kCBMsgArgEventType", d->connected ? 0ULL : 1ULL);
  xpc_dictionary_set_uint64(args, "kCBMsgArgEvent", d->connected ? 11ULL : 12ULL);
  for (int i = 0; i < g_npeers; ++i) {
    if (g_peers[i].want_service || g_peers[i].want_local)
      send_xpc_event(g_peers[i].conn, "kCBMsgIdServiceEvent", args);
  }
  xpc_release(args);
}

static BtDev* find_dev(uint64_t id) {
  for (int i = 0; i < g_ndevs; ++i) {
    if (g_devs[i].id == id) return &g_devs[i];
  }
  return NULL;
}

static BtDev* upsert_dev_fields(const char* mac, int bonded, int connected, uint32_t bt_class,
                                int carplay, int rssi, const char* name, bool emit_events) {
  uint64_t id = mac_str_to_id(mac, NULL);
  BtDev* d = find_dev(id);
  bool is_new = false;
  int prev_conn = 0;
  if (!d) {
    if (g_ndevs >= MAX_BT_DEVS) return NULL;
    d = &g_devs[g_ndevs++];
    memset(d, 0, sizeof *d);
    d->id = id;
    id_to_mac_str(id, d->mac);
    is_new = true;
  } else {
    prev_conn = d->connected;
  }
  d->bonded = bonded;
  d->connected = connected;
  d->bt_class = bt_class ? bt_class : 0x0408u;
  d->carplay = carplay;
  d->rssi = rssi;
  if (name && name[0]) {
    strncpy(d->name, name, sizeof(d->name) - 1);
    d->name[sizeof(d->name) - 1] = '\0';
  } else if (!d->name[0]) {
    strncpy(d->name, d->mac, sizeof(d->name) - 1);
  }
  if (emit_events) {
    if (is_new || g_scanning) broadcast_discovery_event(d->id, is_new ? 0ULL : 2ULL);
    if (!is_new && prev_conn != connected) {
      broadcast_service_event(d);
      broadcast_local_event(5ULL);
    }
  }
  return d;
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

static void refresh_state_from_host(void) {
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
    }
  }
}

static void refresh_devices_from_host(void) {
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
}

static void* subscribe_thread_main(void* arg) {
  (void)arg;
  char rx[4096];
  for (;;) {
    int fd = connect_host_bt();
    if (fd < 0) {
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
        if (strncmp(start, "EVENT_ADAPTER ", 14) == 0 || strncmp(start, "EVENT_DEV ", 10) == 0) {
          size_t slen = strlen(start) + 1;
          char* copy = (char*)malloc(slen);
          if (copy) {
            memcpy(copy, start, slen);
            dispatch_async(g_bt_q, ^{
              if (strncmp(copy, "EVENT_ADAPTER ", 14) == 0) {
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
                  if (changed) broadcast_local_event(0ULL);
                }
              } else if (strncmp(copy, "EVENT_DEV ", 10) == 0) {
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
  // Keep slave_fd open briefly or close after client opens? Wait: on Linux /dev/pts/<N> stays
  // alive as long as master_fd is open! Closing slave_fd in server lets EOF propagate cleanly
  // once accessoryd opens and later closes /dev/pts/<N>.
  close(slave_fd);

  int tcp_fd = connect_host_bt();
  if (tcp_fd < 0) {
    // Still return valid PTY so caller doesn't crash even if RFCOMM isn't reachable yet.
    return 0;
  }
  char hdr[160];
  int hn = snprintf(hdr, sizeof hdr, "RFCOMM_RAW %s 00000000-deca-fade-deca-deafdecacafe\n", mac_str);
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

static void handle_mobile_bluetooth_msg(xpc_connection_t peer, xpc_object_t req, const char* msg_id) {
  xpc_object_t args = xpc_dictionary_get_dictionary(req, "kCBMsgArgs");
  xpc_object_t reply = xpc_dictionary_create_reply(req);
  BtPeer* bp = get_or_add_peer(peer, true);

  if (strcmp(msg_id, "kCBMsgIdSessionAttach") == 0) {
    refresh_state_from_host();
    refresh_devices_from_host();
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgSessionID", g_next_session++);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetDefaultMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgLocalDeviceID", 1ULL);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceAddCallbacksMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdLocalDeviceMaskCallbacks") == 0 ||
             strcmp(msg_id, "kCBMsgIdLocalDeviceRegisterForPowerUpdatesMsg") == 0) {
    if (bp) bp->want_local = 1;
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
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
    dispatch_async(g_bt_q, ^{ broadcast_local_event(0ULL); });
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetAirplaneModeStatusMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgAirplaneMode", BT_FALSE);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetAddressStringMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_string(reply, "kCBMsgArgAddressString", "02:00:00:00:00:02");
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetNameMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_string(reply, "kCBMsgArgDeviceName", g_adapter_name);
    }
  } else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetDiscoverableMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdLocalDeviceSetDiscoverableMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgDiscoverable", g_bt_enabled ? BT_TRUE : BT_FALSE);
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
    int mode = 0; // 0=paired, 1=connected, 2=connecting(none), 3=all
    if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetConnectedDevicesMsg") == 0) mode = 1;
    else if (strcmp(msg_id, "kCBMsgIdLocalDeviceGetConnectingDevicesMsg") == 0) mode = 2;
    else if (strcmp(msg_id, "kCBMsgIdDiscoveryAgentGetDevicesMsg") == 0) mode = 3;
    if (reply) {
      xpc_object_t arr = xpc_array_create(NULL, 0);
      if (g_bt_enabled && mode != 2) {
        for (int i = 0; i < g_ndevs; ++i) {
          if (mode == 0 && !g_devs[i].bonded) continue;
          if (mode == 1 && !g_devs[i].connected) continue;
          xpc_object_t elem = xpc_uint64_create(g_devs[i].id);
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
    if (bp) bp->want_discovery = 1;
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgDiscoveryAgentID", 1ULL);
    }
  } else if (strcmp(msg_id, "kCBMsgIdDiscoveryAgentStartScanMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdDiscoveryAgentStartScanForAdvertizedDataMsg") == 0) {
    if (bp) bp->want_discovery = 1;
    g_scanning = 1;
    char resp[128];
    host_cmd_one_line("SCAN_START", resp, sizeof resp);
    refresh_devices_from_host();
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
    xpc_connection_t p_ret = (xpc_connection_t)xpc_retain(peer);
    dispatch_async(g_bt_q, ^{
      xpc_object_t st = xpc_dictionary_create(NULL, NULL, 0);
      xpc_dictionary_set_uint64(st, "kCBMsgArgBTDevice", 0);
      xpc_dictionary_set_uint64(st, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(st, "kCBMsgArgStatus", 1ULL);
      send_xpc_event(p_ret, "kCBMsgIdDiscoveryAgentStatusEvent", st);
      xpc_release(st);
      for (int i = 0; i < g_ndevs; ++i) {
        xpc_object_t da = xpc_dictionary_create(NULL, NULL, 0);
        xpc_dictionary_set_uint64(da, "kCBMsgArgBTDevice", g_devs[i].id);
        xpc_dictionary_set_uint64(da, "kCBMsgArgEvent", 0ULL);
        xpc_dictionary_set_uint64(da, "kCBMsgArgAttributes", 0xFFFFFFFFULL);
        send_xpc_event(p_ret, "kCBMsgIdDiscoveryAgentDiscoveryEvent", da);
        xpc_release(da);
      }
      xpc_release(p_ret);
    });
  } else if (strcmp(msg_id, "kCBMsgIdDiscoveryAgentStopScanMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdDiscoveryAgentDestroyMsg") == 0) {
    g_scanning = 0;
    char resp[128];
    host_cmd_one_line("SCAN_STOP", resp, sizeof resp);
    if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
  } else if (strcmp(msg_id, "kCBMsgIdPairingAgentCreateMsg") == 0) {
    if (bp) bp->want_pairing = 1;
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgPairingAgentID", 1ULL);
    }
  } else if (strcmp(msg_id, "kCBMsgIdAccessoryGetDefaultMsg") == 0) {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgAccessoryManagerID", 1ULL);
    }
  } else if (strcmp(msg_id, "kCBMsgIdAccessoryGetDevicesMsg") == 0 ||
             strcmp(msg_id, "kCBMsgIdAccessoryGetNonAppleHAEPairedDevicesMsg") == 0) {
    if (reply) {
      xpc_object_t arr = xpc_array_create(NULL, 0);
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
    uint64_t id = 0;
    if (b && len >= 6) {
      id = ((uint64_t)b[0] << 40) | ((uint64_t)b[1] << 32) | ((uint64_t)b[2] << 24) |
           ((uint64_t)b[3] << 16) | ((uint64_t)b[4] << 8) | (uint64_t)b[5];
    } else if (s) {
      id = mac_str_to_id(s, NULL);
    } else if (g_ndevs > 0) {
      id = g_devs[0].id;
    }
    if (id && !find_dev(id)) {
      char mac[18];
      id_to_mac_str(id, mac);
      upsert_dev_fields(mac, 0, 0, 0x0408u, 0, -60, mac, false);
    }
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", id ? 0ULL : 1ULL);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgBTDevice", id);
    }
  } else if (strncmp(msg_id, "kCBMsgIdDevice", 14) == 0) {
    uint64_t dev_id = args ? xpc_dictionary_get_uint64(args, "kCBMsgArgBTDevice") : 0;
    BtDev* d = find_dev(dev_id);
    char fallback_mac[18];
    id_to_mac_str(dev_id, fallback_mac);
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
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgVendorIdSource", 1ULL);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgVendorId", 0x004cULL);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgProductId", 0ULL);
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
    } else if (strcmp(msg_id, "kCBMsgIdDeviceServiceAddCallbacksMsg") == 0) {
      if (bp) bp->want_service = 1;
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
    } else if (strcmp(msg_id, "kCBMsgIdDeviceConnectMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceConnectServicesMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceConnectServicesWithParametersMsg") == 0) {
      char cmd[64], resp[128];
      snprintf(cmd, sizeof cmd, "CONNECT %s", mac);
      host_cmd_one_line(cmd, resp, sizeof resp);
      if (d && d->bonded) d->connected = 1;
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      if (d) {
        BtDev snap = *d;
        dispatch_async(g_bt_q, ^{ broadcast_service_event(&snap); });
      }
    } else if (strcmp(msg_id, "kCBMsgIdDeviceDisconnectMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDevicePhysicalLinkDisconnectMsg") == 0 ||
               strcmp(msg_id, "kCBMsgIdDeviceDisconnectServicesMsg") == 0) {
      char cmd[64], resp[128];
      snprintf(cmd, sizeof cmd, "DISCONNECT %s", mac);
      host_cmd_one_line(cmd, resp, sizeof resp);
      if (d) d->connected = 0;
      if (reply) xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      if (d) {
        BtDev snap = *d;
        dispatch_async(g_bt_q, ^{ broadcast_service_event(&snap); });
      }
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
    } else {
      if (reply) {
        xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgBool", BT_FALSE);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgPaired", BT_FALSE);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgSupported", BT_FALSE);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgGenuine", BT_FALSE);
        xpc_dictionary_set_uint64(reply, "kCBMsgArgSyncSettings", 0ULL);
      }
    }
  } else {
    if (reply) {
      xpc_dictionary_set_uint64(reply, "kCBMsgArgResult", 0);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgBool", BT_FALSE);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgIsAccessory", BT_FALSE);
      xpc_dictionary_set_uint64(reply, "kCBMsgArgSupported", BT_FALSE);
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

static void handle_any_xpc_request(xpc_connection_t peer, xpc_object_t req) {
  const char* cmd = xpc_dictionary_get_string(req, "command");
  if (cmd && cmd[0]) {
    handle_legacy_command(peer, req, cmd);
    return;
  }
  xpc_object_t id_val = xpc_dictionary_get_value(req, "kCBMsgId");
  if (id_val && xpc_get_type(id_val) == XPC_TYPE_STRING) {
    const char* msg_id = xpc_dictionary_get_string(req, "kCBMsgId");
    if (msg_id) {
      handle_mobile_bluetooth_msg(peer, req, msg_id);
      return;
    }
  }
  // Secondary bluetoothd MachServices (CoreBluetooth le.att.xpc, classic.xpc, wirelessproxd, etc.):
  // always answer synchronous requests cleanly so clients never block in send_message_with_reply_sync.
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
    "com.apple.bluetooth.xpc",
    "com.apple.bluetooth.cloudkit.xpc",
    "com.apple.bluetooth.BTPacketLogger",
    "com.apple.bluetooth.BTPacketLogger.ios",
    "com.apple.BTAudioHALPlugin.xpc",
    "com.apple.ExposureNotification",
    "com.apple.ULLAConcierge.xpc.diagnostics",
    "com.apple.usernotifications.delegate.com.apple.ExposureNotification.UserNotification",
    "com.apple.wirelessproxd",
    "dev.idroid.bt.service",
};

int main(void) {
  pthread_mutex_init(&g_cmd_lock, NULL);
  g_bt_q = dispatch_queue_create("dev.idroid.bt.queue", NULL);
  refresh_state_from_host();
  refresh_devices_from_host();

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
