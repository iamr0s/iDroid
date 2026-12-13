// SPDX-License-Identifier: GPL-3.0-or-later

// DNS-SD getaddrinfo requests from Network.framework. The Android resolver uses
// the active network's DNS settings, including Private DNS.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if __has_include(<xpc/xpc.h>)
#include <dispatch/dispatch.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <xpc/xpc.h>

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");
#else
int snprintf(char*, size_t, const char*, ...);
int strcmp(const char*, const char*);
size_t strlen(const char*);
int sysctlbyname(const char*, void*, size_t*, void*, size_t);

#define QOS_CLASS_USER_INITIATED 0x19

typedef void* dispatch_queue_t;
dispatch_queue_t dispatch_get_global_queue(long, unsigned long);
void dispatch_async(dispatch_queue_t, void (^)(void));
void dispatch_main(void);

typedef void* xpc_object_t;
typedef void* xpc_connection_t;
typedef const struct _xpc_type_s* xpc_type_t;
extern const struct _xpc_type_s { char _o[16]; } _xpc_type_connection;
extern const struct _xpc_type_s _xpc_type_dictionary;

#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1ULL << 0)

xpc_type_t xpc_get_type(xpc_object_t);
xpc_object_t xpc_retain(xpc_object_t);
void xpc_release(xpc_object_t);
xpc_connection_t xpc_connection_create_mach_service(const char*, dispatch_queue_t, uint64_t);
#define mach_listener xpc_connection_create_mach_service
void xpc_connection_set_event_handler(xpc_connection_t, void (^)(xpc_object_t));
void xpc_connection_resume(xpc_connection_t);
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

static void answer(xpc_connection_t peer, xpc_object_t request);

int main(void) {
  dispatch_queue_t lookups = dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0);
  xpc_connection_t listener = mach_listener("com.apple.dnssd.service", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
  xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_connection_set_event_handler(peer, ^(xpc_object_t request) {
      if (xpc_get_type(request) != XPC_TYPE_DICTIONARY) return;
      xpc_retain(peer);
      xpc_retain(request);
      dispatch_async(lookups, ^{
        answer(peer, request);
        xpc_release(request);
        xpc_release(peer);
      });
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
  xpc_dictionary_set_data(rr, "rdata", addr ? addr : "", addr ? (type == 28 ? 16 : 4) : 0);
  xpc_dictionary_set_uint64(rr, "rtype", type);
  xpc_dictionary_set_string(rr, "rname", name);
  xpc_dictionary_set_uint64(rr, "rprotocol", 1);
  xpc_array_append_value(results, rr);
  xpc_release(rr);
}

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
  struct Record {
    uint32_t type;
    uint8_t data[16];
  } records[32] = {{0}};
  size_t len = sizeof records;
  if (sysctlbyname("net.idroid.addresses", records, &len, (void*)host, host_len) ||
      len < sizeof records[0])
    len = 0;
  char name[256];
  snprintf(name, sizeof name, "%s%s", host, host[host_len - 1] == '.' ? "" : ".");
  xpc_object_t results = xpc_array_create(NULL, 0);
  if (xpc_dictionary_get_value(params, "service_scheme")) add_record(results, name, 65, NULL);
  size_t count = len / sizeof records[0];
  int has_v4 = 0, has_v6 = 0;
  for (size_t i = 0; i < count; ++i) {
    if (records[i].type == 1) {
      has_v4 = 1;
      add_record(results, name, 1, records[i].data);
    } else if (records[i].type == 28) {
      has_v6 = 1;
      add_record(results, name, 28, records[i].data);
    }
  }
  if (!has_v6) add_record(results, name, 28, NULL);
  if (!has_v4) add_record(results, name, 1, NULL);
  xpc_object_t event = xpc_dictionary_create(NULL, NULL, 0);
  xpc_dictionary_set_uint64(event, "id", xpc_dictionary_get_uint64(request, "id"));
  xpc_dictionary_set_value(event, "results", results);
  xpc_connection_send_message(peer, event);
  xpc_release(results);
  xpc_release(event);
}
