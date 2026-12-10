// SPDX-License-Identifier: GPL-3.0-or-later

// Guest XPC bridge for non-root Android Bluetooth (BLE GATT + Classic RFCOMM).
// Connects to HostBluetooth.java on 127.0.0.1:27044 and forwards supported high-level
// Bluetooth commands while gracefully reporting unsupported operations.
#include <arpa/inet.h>
#include <dispatch/dispatch.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include <xpc/xpc.h>

extern xpc_connection_t mach_listener(const char*, dispatch_queue_t, uint64_t)
    __asm__("_xpc_connection_create_mach_service");

static int connect_host_bt(void) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  struct sockaddr_in sa;
  memset(&sa, 0, sizeof sa);
  sa.sin_family = AF_INET;
  sa.sin_port = htons(27044);
  sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (connect(fd, (struct sockaddr*)&sa, sizeof sa) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static void handle_request(xpc_connection_t peer, xpc_object_t req) {
  const char* cmd = xpc_dictionary_get_string(req, "command");
  xpc_object_t reply = xpc_dictionary_create_reply(req);
  if (!reply) return;
  if (!cmd || !cmd[0]) {
    xpc_dictionary_set_int64(reply, "error", -1);
    xpc_dictionary_set_string(reply, "status", "ERR BAD_CMD");
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
    return;
  }
  int fd = connect_host_bt();
  if (fd < 0) {
    xpc_dictionary_set_int64(reply, "error", -2);
    xpc_dictionary_set_string(reply, "status", "ERR HOST_UNAVAILABLE");
    xpc_connection_send_message(peer, reply);
    xpc_release(reply);
    return;
  }
  char line[1024];
  int n = snprintf(line, sizeof line, "%s\n", cmd);
  if (n > 0 && n < (int)sizeof line) {
    (void)send(fd, line, (size_t)n, 0);
  }
  char resp[4096];
  size_t total = 0;
  ssize_t r;
  while (total + 1 < sizeof resp && (r = recv(fd, resp + total, sizeof resp - 1 - total, 0)) > 0) {
    total += (size_t)r;
    if (memchr(resp, '\n', total)) break;
  }
  resp[total] = '\0';
  close(fd);
  xpc_dictionary_set_int64(reply, "error", strncmp(resp, "OK", 2) == 0 ? 0 : -1);
  xpc_dictionary_set_string(reply, "status", total ? resp : "ERR EMPTY");
  xpc_connection_send_message(peer, reply);
  xpc_release(reply);
}

int main(void) {
  xpc_connection_t listener = mach_listener("dev.idroid.bt.service", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
  xpc_connection_set_event_handler(listener, ^(xpc_object_t peer) {
    if (xpc_get_type(peer) != XPC_TYPE_CONNECTION) return;
    xpc_connection_set_event_handler(peer, ^(xpc_object_t req) {
      if (xpc_get_type(req) == XPC_TYPE_DICTIONARY) handle_request(peer, req);
    });
    xpc_connection_resume(peer);
  });
  xpc_connection_resume(listener);
  dispatch_main();
}
