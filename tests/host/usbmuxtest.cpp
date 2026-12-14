// SPDX-License-Identifier: GPL-3.0-or-later

#include "../../kernel/usbmux.h"

#include <arpa/inet.h>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <vector>

namespace idroid {
int create_host_thread(pthread_t* t, const pthread_attr_t* attr, void* (*main)(void*), void* arg) {
  return pthread_create(t, attr, main, arg);
}
}  // namespace idroid

namespace {

using namespace idroid::usbmux;

uint16_t r16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t r32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) | p[3];
}

void w16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>((v >> 8) & 0xffU);
  p[1] = static_cast<uint8_t>(v & 0xffU);
}

void w32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xffU);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xffU);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xffU);
  p[3] = static_cast<uint8_t>(v & 0xffU);
}

std::vector<uint8_t> make_v1_version(uint32_t major) {
  std::vector<uint8_t> f(20, 0);
  w32(f.data() + 0, kProtoVersion);
  w32(f.data() + 4, 20);
  w32(f.data() + 8, major);
  return f;
}

std::vector<uint8_t> make_v2_tcp(uint16_t tx_seq, uint16_t rx_seq, uint16_t sport, uint16_t dport,
                                 uint32_t seq, uint32_t ack, uint8_t flags,
                                 std::span<const uint8_t> payload = {}) {
  uint32_t len = static_cast<uint32_t>(16 + 20 + payload.size());
  std::vector<uint8_t> f(len, 0);
  w32(f.data() + 0, kProtoTcp);
  w32(f.data() + 4, len);
  w32(f.data() + 8, kV2Magic);
  w16(f.data() + 12, tx_seq);
  w16(f.data() + 14, rx_seq);

  uint8_t* th = f.data() + 16;
  w16(th + 0, sport);
  w16(th + 2, dport);
  w32(th + 4, seq);
  w32(th + 8, ack);
  th[12] = 0x50;
  th[13] = flags;
  w16(th + 14, 512);
  if (!payload.empty()) {
    memcpy(th + 20, payload.data(), payload.size());
  }
  return f;
}

struct MockBackend final : Engine::Backend {
  bool reject_connect = false;
  std::vector<std::vector<uint8_t>> usb_tx;
  std::unordered_map<uint32_t, std::vector<uint8_t>> rx_by_sport;
  int closed_count = 0;

  bool on_tcp_connect(uint16_t /*sport*/, uint16_t /*dport*/, bool* out_connected_now) override {
    if (reject_connect) return false;
    *out_connected_now = true;
    return true;
  }

  void on_tcp_data(uint16_t sport, uint16_t /*dport*/, std::span<const uint8_t> payload) override {
    auto& v = rx_by_sport[sport];
    v.insert(v.end(), payload.begin(), payload.end());
  }

  void on_tcp_close(uint16_t /*sport*/, uint16_t /*dport*/, bool /*abortive*/) override {
    ++closed_count;
  }

  void emit_usb_frame(std::span<const uint8_t> frame) override {
    assert((frame.size() % 64U) != 0U);
    usb_tx.emplace_back(frame.begin(), frame.end());
  }
};

void test_state_machine_and_zlp_invariants() {
  MockBackend b;
  Engine eng(b);

  // 1. Negotiate usbmux v2.
  eng.on_usb_rx(make_v1_version(2));
  assert(eng.protocol_version() == 2);
  assert(b.usb_tx.size() == 2);
  assert(b.usb_tx[0].size() == 20);
  assert(r32(b.usb_tx[0].data() + 0) == kProtoVersion);
  assert(r32(b.usb_tx[0].data() + 8) == 2);
  assert(b.usb_tx[1].size() == 17);
  assert(r32(b.usb_tx[1].data() + 0) == kProtoSetup);
  assert(r32(b.usb_tx[1].data() + 8) == kV2Magic);
  assert(b.usb_tx[1][16] == 0x07);
  b.usb_tx.clear();

  // 2. Concurrent multi-stream TCP SYN to lockdownd (62078) and AFC (49153).
  eng.on_usb_rx(make_v2_tcp(0, 0, 51001, 62078, 1000, 0, kTcpSyn));
  eng.on_usb_rx(make_v2_tcp(1, 0, 51002, 49153, 2000, 0, kTcpSyn));
  assert(b.usb_tx.size() == 2);
  assert(b.usb_tx[0][16 + 13] == (kTcpSyn | kTcpAck));
  assert(r16(b.usb_tx[0].data() + 16 + 0) == 62078);
  assert(r16(b.usb_tx[0].data() + 16 + 2) == 51001);
  assert(r32(b.usb_tx[0].data() + 16 + 8) == 1001);
  uint32_t dev_isn_1 = r32(b.usb_tx[0].data() + 16 + 4);
  b.usb_tx.clear();

  // 3. Fragmented USB Bulk OUT reception across two chunks.
  const char* req = "<plist><dict><key>Request</key><string>QueryType</string></dict></plist>";
  auto psh = make_v2_tcp(2, 2, 51001, 62078, 1001, dev_isn_1 + 1,
                         static_cast<uint8_t>(kTcpPsh | kTcpAck),
                         std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(req), strlen(req)));
  eng.on_usb_rx(std::span<const uint8_t>(psh.data(), 11));
  assert(b.rx_by_sport[51001].empty());
  eng.on_usb_rx(std::span<const uint8_t>(psh.data() + 11, psh.size() - 11));
  assert(b.rx_by_sport[51001].size() == strlen(req));
  assert(memcmp(b.rx_by_sport[51001].data(), req, strlen(req)) == 0);
  b.usb_tx.clear();

  // 4. Test ZLP-critical payload lengths: 28 (16+20+28=64), 476 (16+20+476=512),
  // 988 (16+20+988=1024), and 20000 (multi-segment).
  for (size_t sz : {28ULL, 476ULL, 988ULL, 8156ULL, 20000ULL}) {
    b.usb_tx.clear();
    std::vector<uint8_t> payload(sz);
    for (size_t i = 0; i < sz; ++i) payload[i] = static_cast<uint8_t>((i * 131) & 0xffU);
    eng.send_guest_data(51001, 62078, payload);

    std::vector<uint8_t> reassembled;
    for (const auto& frame : b.usb_tx) {
      assert((frame.size() % 64U) != 0U);
      assert(frame.size() > 36);
      reassembled.insert(reassembled.end(), frame.begin() + 36, frame.end());
    }
    assert(reassembled == payload);
  }

  // 5. Hot-replug v1 VERSION reset while in v2 mode must tear down active sessions and renegotiate.
  int prev_closed = b.closed_count;
  eng.on_usb_rx(make_v1_version(2));
  assert(b.closed_count == prev_closed + 2);
  assert(eng.protocol_version() == 2);
}

void test_live_scm_rights_bridge() {
  int srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
  assert(srv >= 0);
  sockaddr_in sin{};
  sin.sin_family = AF_INET;
  sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  sin.sin_port = 0;
  assert(bind(srv, reinterpret_cast<sockaddr*>(&sin), sizeof sin) == 0);
  socklen_t slen = sizeof sin;
  assert(getsockname(srv, reinterpret_cast<sockaddr*>(&sin), &slen) == 0);
  uint16_t lockdown_port = ntohs(sin.sin_port);
  assert(listen(srv, 4) == 0);

  std::thread lockdown_thread([srv]() {
    int c = accept(srv, nullptr, nullptr);
    assert(c >= 0);
    char buf[256] = {};
    ssize_t n = recv(c, buf, sizeof buf, 0);
    assert(n == 9 && memcmp(buf, "QueryType", 9) == 0);
    const char* reply = "com.apple.mobile.lockdown";
    assert(send(c, reply, strlen(reply), 0) == static_cast<ssize_t>(strlen(reply)));
    close(c);
    close(srv);
  });

  int ctrl_pair[2] = {-1, -1};
  assert(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ctrl_pair) == 0);
  enable();
  assert(enabled());
  int ctrl = ctrl_pair[0];
  std::thread mux_worker([fd = ctrl_pair[1]]() {
    serve_control_fd(fd);
    close(fd);
  });

  int ep1_pair[2] = {-1, -1};
  int ep2_pair[2] = {-1, -1};
  assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ep1_pair) == 0);
  assert(socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, ep2_pair) == 0);

  char tag[4] = {'I', 'D', 'U', 'M'};
  iovec iov{tag, 4};
  alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 2)] = {};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof cbuf;
  cmsghdr* cm = CMSG_FIRSTHDR(&msg);
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  cm->cmsg_len = CMSG_LEN(sizeof(int) * 2);
  int pass_fds[2] = {ep1_pair[1], ep2_pair[1]};
  memcpy(CMSG_DATA(cm), pass_fds, sizeof pass_fds);
  assert(sendmsg(ctrl, &msg, 0) == 4);
  close(ep1_pair[1]);
  close(ep2_pair[1]);

  auto ver = make_v1_version(2);
  assert(write(ep2_pair[0], ver.data(), ver.size()) == static_cast<ssize_t>(ver.size()));

  uint8_t rx[4096];
  ssize_t r1 = read(ep1_pair[0], rx, sizeof rx);
  assert(r1 == 20 && r32(rx) == kProtoVersion && r32(rx + 8) == 2);
  ssize_t r2 = read(ep1_pair[0], rx, sizeof rx);
  assert(r2 == 17 && r32(rx) == kProtoSetup);

  auto syn = make_v2_tcp(0, 0, 54321, lockdown_port, 700, 0, kTcpSyn);
  assert(write(ep2_pair[0], syn.data(), syn.size()) == static_cast<ssize_t>(syn.size()));
  ssize_t r3 = read(ep1_pair[0], rx, sizeof rx);
  assert(r3 == 36 && rx[16 + 13] == (kTcpSyn | kTcpAck));
  uint32_t dev_seq = r32(rx + 16 + 4);

  const uint8_t q[] = {'Q', 'u', 'e', 'r', 'y', 'T', 'y', 'p', 'e'};
  auto data_pkt = make_v2_tcp(1, 1, 54321, lockdown_port, 701, dev_seq + 1,
                              static_cast<uint8_t>(kTcpPsh | kTcpAck), q);
  assert(write(ep2_pair[0], data_pkt.data(), data_pkt.size()) == static_cast<ssize_t>(data_pkt.size()));

  std::string got_payload;
  bool got_fin = false;
  while (!got_fin) {
    ssize_t rn = read(ep1_pair[0], rx, sizeof rx);
    assert(rn >= 36);
    uint8_t fl = rx[16 + 13];
    if (rn > 36) {
      got_payload.append(reinterpret_cast<const char*>(rx + 36), static_cast<size_t>(rn - 36));
    }
    if (fl & kTcpFin) got_fin = true;
  }
  assert(got_payload == "com.apple.mobile.lockdown");

  close(ep1_pair[0]);
  close(ep2_pair[0]);
  close(ctrl);
  mux_worker.join();
  lockdown_thread.join();
}

}  // namespace

int main() {
  test_state_machine_and_zlp_invariants();
  test_live_scm_rights_bridge();
  std::puts("usbmuxtest: ok");
  return 0;
}
