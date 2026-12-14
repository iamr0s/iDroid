// SPDX-License-Identifier: GPL-3.0-or-later

#include "usbmux.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <unordered_map>

#include "signals.h"

namespace idroid::usbmux {
namespace {

constexpr size_t kV1HeaderBytes = 8;
constexpr size_t kV2HeaderBytes = 16;
constexpr size_t kTcpHeaderBytes = 20;
constexpr size_t kMaxMuxFrameBytes = 65536;
// 16 (v2) + 20 (TCP) + 8152 = 8188 bytes (not divisible by 64, 512, or 1024).
constexpr size_t kMaxSegmentPayload = 8152;
// usbmuxd interprets th_win in 256-byte units (2048 << 8 = 512 KiB window).
constexpr uint16_t kDefaultTcpWindow = 2048;

uint16_t read_be16(const uint8_t* p) {
  return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t read_be32(const uint8_t* p) {
  return (static_cast<uint32_t>(p[0]) << 24) |
         (static_cast<uint32_t>(p[1]) << 16) |
         (static_cast<uint32_t>(p[2]) << 8) |
         static_cast<uint32_t>(p[3]);
}

void write_be16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>((v >> 8) & 0xffU);
  p[1] = static_cast<uint8_t>(v & 0xffU);
}

void write_be32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>((v >> 24) & 0xffU);
  p[1] = static_cast<uint8_t>((v >> 16) & 0xffU);
  p[2] = static_cast<uint8_t>((v >> 8) & 0xffU);
  p[3] = static_cast<uint8_t>(v & 0xffU);
}

std::atomic<bool> g_enabled{false};

uint64_t conn_key(uint16_t sport, uint16_t dport) {
  return (static_cast<uint64_t>(sport) << 16) | dport;
}

}  // namespace

Engine::Engine(Backend& backend) : backend_(backend) {}

void Engine::reset() {
  for (const auto& c : conns_) {
    backend_.on_tcp_close(c.sport, c.dport, true);
  }
  conns_.clear();
  rx_buf_.clear();
  version_ = 1;
  tx_seq_ = 0;
  rx_seq_ = 0xffffU;
}

Engine::Conn* Engine::find_conn(uint16_t sport, uint16_t dport) {
  for (auto& c : conns_) {
    if (c.sport == sport && c.dport == dport) return &c;
  }
  return nullptr;
}

void Engine::remove_conn(uint16_t sport, uint16_t dport) {
  auto it = std::remove_if(conns_.begin(), conns_.end(), [&](const Conn& c) {
    return c.sport == sport && c.dport == dport;
  });
  conns_.erase(it, conns_.end());
}

void Engine::on_usb_rx(std::span<const uint8_t> bytes) {
  if (bytes.empty()) return;
  rx_buf_.insert(rx_buf_.end(), bytes.begin(), bytes.end());

  size_t offset = 0;
  while (rx_buf_.size() - offset >= kV1HeaderBytes) {
    const uint8_t* hdr = rx_buf_.data() + offset;
    uint32_t proto = read_be32(hdr);
    uint32_t total_len = read_be32(hdr + 4);

    // Detect a v1 20-byte VERSION handshake even if we were previously in v2 mode
    // (e.g. cable hot-replug or host usbmuxd / AppleMobileDeviceService restart).
    bool is_v1_version_reset = false;
    if (proto == kProtoVersion && total_len == 20) {
      if (rx_buf_.size() - offset < 20) break;
      if (read_be32(hdr + 8) != kV2Magic) {
        is_v1_version_reset = true;
      }
    }

    size_t hdr_len = (version_ >= 2 && !is_v1_version_reset) ? kV2HeaderBytes : kV1HeaderBytes;
    if (!is_v1_version_reset && version_ == 1 && total_len >= kV2HeaderBytes &&
        rx_buf_.size() - offset >= kV2HeaderBytes && read_be32(hdr + 8) == kV2Magic) {
      version_ = 2;
      hdr_len = kV2HeaderBytes;
    }

    if (total_len < hdr_len || total_len > kMaxMuxFrameBytes) {
      rx_buf_.clear();
      return;
    }

    if (rx_buf_.size() - offset < total_len) {
      break;
    }

    if (hdr_len == kV2HeaderBytes) {
      uint32_t magic = read_be32(hdr + 8);
      if (magic != kV2Magic) {
        rx_buf_.clear();
        return;
      }
      rx_seq_ = read_be16(hdr + 12);
    }

    std::span<const uint8_t> body(hdr + hdr_len, total_len - hdr_len);
    handle_frame(proto, body);
    offset += total_len;
  }

  if (offset > 0) {
    rx_buf_.erase(rx_buf_.begin(), rx_buf_.begin() + static_cast<std::ptrdiff_t>(offset));
  }
}

void Engine::handle_frame(uint32_t proto, std::span<const uint8_t> body) {
  switch (proto) {
    case kProtoVersion:
      handle_version(body);
      break;
    case kProtoTcp:
      handle_tcp(body);
      break;
    case kProtoSetup:
    case kProtoControl:
    default:
      break;
  }
}

void Engine::handle_version(std::span<const uint8_t> body) {
  if (body.size() < 12) return;
  uint32_t host_major = read_be32(body.data());

  for (const auto& c : conns_) {
    backend_.on_tcp_close(c.sport, c.dport, true);
  }
  conns_.clear();
  tx_seq_ = 0;
  rx_seq_ = 0xffffU;

  uint32_t negotiated = (host_major >= 2) ? 2U : 1U;
  uint8_t reply[12] = {};
  write_be32(reply, negotiated);
  write_be32(reply + 4, 0);
  write_be32(reply + 8, 0);
  // VERSION reply itself is always sent with the 8-byte v1 header per Apple usbmux spec.
  send_mux_frame(kProtoVersion, reply, /*force_v1=*/true);

  version_ = negotiated;
  if (version_ == 2) {
    const uint8_t setup_payload[1] = {0x07};
    send_mux_frame(kProtoSetup, setup_payload, /*force_v1=*/false);
  }
}

void Engine::handle_tcp(std::span<const uint8_t> body) {
  if (body.size() < kTcpHeaderBytes) return;
  const uint8_t* th = body.data();
  uint16_t sport = read_be16(th + 0);
  uint16_t dport = read_be16(th + 2);
  uint32_t seq = read_be32(th + 4);
  uint8_t data_off = static_cast<uint8_t>((th[12] >> 4) * 4U);
  uint8_t flags = th[13];
  if (data_off < kTcpHeaderBytes || body.size() < data_off) return;

  std::span<const uint8_t> payload(body.data() + data_off, body.size() - data_off);

  if (flags & kTcpRst) {
    if (find_conn(sport, dport)) {
      remove_conn(sport, dport);
      backend_.on_tcp_close(sport, dport, true);
    }
    return;
  }

  if (flags & kTcpSyn) {
    if (find_conn(sport, dport)) {
      remove_conn(sport, dport);
      backend_.on_tcp_close(sport, dport, true);
    }
    Conn c{};
    c.sport = sport;
    c.dport = dport;
    c.dev_seq = 0x10000000U ^ (static_cast<uint32_t>(sport) << 16) ^ dport;
    c.host_next = seq + 1;
    c.syn_acked = false;
    conns_.push_back(c);

    bool connected_now = false;
    if (!backend_.on_tcp_connect(sport, dport, &connected_now)) {
      remove_conn(sport, dport);
      send_tcp_packet(sport, dport, 0, seq + 1, static_cast<uint8_t>(kTcpRst | kTcpAck));
      return;
    }
    if (connected_now) {
      notify_connected(sport, dport, true);
    }
    return;
  }

  Conn* c = find_conn(sport, dport);
  if (!c || !c->syn_acked) {
    send_tcp_packet(sport, dport, 0, seq + static_cast<uint32_t>(payload.size()),
                    static_cast<uint8_t>(kTcpRst | kTcpAck));
    return;
  }

  if (!payload.empty()) {
    c->host_next = seq + static_cast<uint32_t>(payload.size());
    send_tcp_packet(sport, dport, c->dev_seq, c->host_next, kTcpAck);
    backend_.on_tcp_data(sport, dport, payload);
    c = find_conn(sport, dport);
    if (!c) return;
  }

  if (flags & kTcpFin) {
    c->host_next = (payload.empty() ? seq : c->host_next) + 1;
    uint32_t ack_num = c->host_next;
    uint32_t reply_seq = c->dev_seq;
    uint8_t reply_flags = kTcpAck;
    if (!c->fin_sent) {
      reply_flags = static_cast<uint8_t>(kTcpFin | kTcpAck);
      c->dev_seq += 1;
      c->fin_sent = true;
    }
    uint16_t sp = c->sport;
    uint16_t dp = c->dport;
    remove_conn(sp, dp);
    send_tcp_packet(sp, dp, reply_seq, ack_num, reply_flags);
    backend_.on_tcp_close(sp, dp, false);
  }
}

void Engine::notify_connected(uint16_t sport, uint16_t dport, bool ok) {
  Conn* c = find_conn(sport, dport);
  if (!c) return;
  if (!ok) {
    uint32_t ack = c->host_next;
    remove_conn(sport, dport);
    send_tcp_packet(sport, dport, 0, ack, static_cast<uint8_t>(kTcpRst | kTcpAck));
    return;
  }
  if (c->syn_acked) return;
  c->syn_acked = true;
  uint32_t syn_seq = c->dev_seq;
  c->dev_seq += 1;
  send_tcp_packet(sport, dport, syn_seq, c->host_next, static_cast<uint8_t>(kTcpSyn | kTcpAck));
}

void Engine::send_guest_data(uint16_t sport, uint16_t dport, std::span<const uint8_t> data) {
  if (data.empty()) return;
  const size_t mux_hdr_len = (version_ >= 2) ? kV2HeaderBytes : kV1HeaderBytes;
  size_t pos = 0;
  while (pos < data.size()) {
    Conn* c = find_conn(sport, dport);
    if (!c || !c->syn_acked) return;

    size_t chunk = std::min(kMaxSegmentPayload, data.size() - pos);
    // Avoid exact multiples of 64 bytes (covers 64 FS, 512 HS, and 1024 SS USB bulk maxpacket)
    // so every FunctionFS ep1 write self-terminates as a short packet with zero ZLP stalls.
    if (((mux_hdr_len + kTcpHeaderBytes + chunk) % 64U) == 0U) {
      if (chunk > 1) {
        chunk -= 1;
      }
    }

    std::span<const uint8_t> seg = data.subspan(pos, chunk);
    uint32_t seq = c->dev_seq;
    uint32_t ack = c->host_next;
    c->dev_seq += static_cast<uint32_t>(chunk);
    send_tcp_packet(sport, dport, seq, ack, static_cast<uint8_t>(kTcpPsh | kTcpAck), seg);
    pos += chunk;
  }
}

void Engine::send_guest_eof(uint16_t sport, uint16_t dport, bool abortive) {
  Conn* c = find_conn(sport, dport);
  if (!c) return;
  uint32_t seq = c->dev_seq;
  uint32_t ack = c->host_next;
  remove_conn(sport, dport);
  if (abortive) {
    send_tcp_packet(sport, dport, seq, ack, static_cast<uint8_t>(kTcpRst | kTcpAck));
  } else {
    send_tcp_packet(sport, dport, seq, ack, static_cast<uint8_t>(kTcpFin | kTcpAck));
  }
}

void Engine::send_tcp_packet(uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
                             uint8_t flags, std::span<const uint8_t> payload) {
  std::vector<uint8_t> tcp(kTcpHeaderBytes + payload.size(), 0);
  write_be16(tcp.data() + 0, dport);
  write_be16(tcp.data() + 2, sport);
  write_be32(tcp.data() + 4, seq);
  write_be32(tcp.data() + 8, ack);
  tcp[12] = static_cast<uint8_t>((kTcpHeaderBytes / 4U) << 4);
  tcp[13] = flags;
  write_be16(tcp.data() + 14, kDefaultTcpWindow);
  write_be16(tcp.data() + 16, 0);
  write_be16(tcp.data() + 18, 0);
  if (!payload.empty()) {
    memcpy(tcp.data() + kTcpHeaderBytes, payload.data(), payload.size());
  }
  send_mux_frame(kProtoTcp, tcp, /*force_v1=*/false);
}

void Engine::send_mux_frame(uint32_t proto, std::span<const uint8_t> body, bool force_v1) {
  const bool use_v2 = !force_v1 && (version_ >= 2);
  const size_t hdr_len = use_v2 ? kV2HeaderBytes : kV1HeaderBytes;
  const uint32_t total_len = static_cast<uint32_t>(hdr_len + body.size());
  std::vector<uint8_t> frame(total_len);
  write_be32(frame.data() + 0, proto);
  write_be32(frame.data() + 4, total_len);
  if (use_v2) {
    write_be32(frame.data() + 8, kV2Magic);
    write_be16(frame.data() + 12, tx_seq_++);
    write_be16(frame.data() + 14, rx_seq_);
  }
  if (!body.empty()) {
    memcpy(frame.data() + hdr_len, body.data(), body.size());
  }
  backend_.emit_usb_frame(frame);
}

void enable() {
  g_enabled.store(true, std::memory_order_release);
}

bool enabled() {
  return g_enabled.load(std::memory_order_acquire);
}

namespace {

class LiveMuxBridge final : public Engine::Backend {
 public:
  LiveMuxBridge(int ep1_in_fd, int ep2_out_fd)
      : ep1_fd_(ep1_in_fd), ep2_fd_(ep2_out_fd), engine_(*this) {}

  ~LiveMuxBridge() override {
    for (auto& [key, s] : sockets_) {
      if (s.fd >= 0) close(s.fd);
    }
    sockets_.clear();
    if (ep1_fd_ >= 0) close(ep1_fd_);
    if (ep2_fd_ >= 0) close(ep2_fd_);
  }

  bool on_tcp_connect(uint16_t sport, uint16_t dport, bool* out_connected_now) override {
    *out_connected_now = false;
    int fd = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return false;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);

    sockaddr_in sin{};
    sin.sin_family = AF_INET;
    sin.sin_port = htons(dport);
    sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int rc = connect(fd, reinterpret_cast<sockaddr*>(&sin), sizeof sin);
    if (rc < 0 && errno != EINPROGRESS) {
      close(fd);
      return false;
    }

    uint64_t key = conn_key(sport, dport);
    auto it = sockets_.find(key);
    if (it != sockets_.end() && it->second.fd >= 0) {
      close(it->second.fd);
      sockets_.erase(it);
    }
    GuestSock gs{};
    gs.fd = fd;
    gs.sport = sport;
    gs.dport = dport;
    gs.connecting = (rc < 0);
    sockets_.emplace(key, std::move(gs));
    *out_connected_now = (rc == 0);
    return true;
  }

  void on_tcp_data(uint16_t sport, uint16_t dport, std::span<const uint8_t> payload) override {
    auto it = sockets_.find(conn_key(sport, dport));
    if (it == sockets_.end() || it->second.fd < 0) return;
    GuestSock& gs = it->second;
    if (!gs.connecting && gs.tx_pending.empty()) {
      ssize_t n = send(gs.fd, payload.data(), payload.size(), MSG_NOSIGNAL);
      if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          n = 0;
        } else {
          int fd = gs.fd;
          sockets_.erase(it);
          close(fd);
          engine_.send_guest_eof(sport, dport, true);
          return;
        }
      }
      if (static_cast<size_t>(n) < payload.size()) {
        gs.tx_pending.insert(gs.tx_pending.end(), payload.begin() + n, payload.end());
      }
    } else {
      gs.tx_pending.insert(gs.tx_pending.end(), payload.begin(), payload.end());
    }
  }

  void on_tcp_close(uint16_t sport, uint16_t dport, bool /*abortive*/) override {
    auto it = sockets_.find(conn_key(sport, dport));
    if (it != sockets_.end()) {
      int fd = it->second.fd;
      sockets_.erase(it);
      if (fd >= 0) close(fd);
    }
  }

  void emit_usb_frame(std::span<const uint8_t> frame) override {
    if (ep1_fd_ < 0 || frame.empty()) return;
    size_t off = 0;
    while (off < frame.size()) {
      ssize_t w = write(ep1_fd_, frame.data() + off, frame.size() - off);
      if (w < 0) {
        if (errno == EINTR) continue;
        ep_broken_ = true;
        return;
      }
      off += static_cast<size_t>(w);
    }
  }

  // Runs event-driven poll() until ctrl_fd signals shutdown/replacement or FunctionFS detaches.
  // Returns false if FunctionFS detached, true if ctrl_fd has a new command waiting.
  bool run_until_ctrl_or_detach(int ctrl_fd) {
    std::vector<pollfd> pfds;
    std::vector<uint64_t> keys;
    uint8_t usb_buf[16384];
    uint8_t tcp_buf[16384];

    while (!ep_broken_) {
      pfds.clear();
      keys.clear();

      pfds.push_back(pollfd{ctrl_fd, POLLIN, 0});
      pfds.push_back(pollfd{ep2_fd_, POLLIN, 0});

      for (const auto& [k, gs] : sockets_) {
        short ev = POLLIN;
        if (gs.connecting || !gs.tx_pending.empty()) ev |= POLLOUT;
        pfds.push_back(pollfd{gs.fd, ev, 0});
        keys.push_back(k);
      }

      int rc = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), -1);
      if (rc < 0) {
        if (errno == EINTR) continue;
        break;
      }

      if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
        return (pfds[0].revents & POLLIN) != 0;
      }

      if (pfds[1].revents & (POLLIN | POLLERR | POLLHUP)) {
        ssize_t n = read(ep2_fd_, usb_buf, sizeof usb_buf);
        if (n <= 0) {
          if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
            // Spurious wakeup
          } else {
            break;
          }
        } else {
          engine_.on_usb_rx(std::span<const uint8_t>(usb_buf, static_cast<size_t>(n)));
        }
      }

      for (size_t i = 0; i < keys.size(); ++i) {
        short rev = pfds[2 + i].revents;
        if (!rev) continue;
        auto it = sockets_.find(keys[i]);
        if (it == sockets_.end()) continue;
        uint16_t sp = it->second.sport;
        uint16_t dp = it->second.dport;

        if (it->second.connecting && (rev & (POLLOUT | POLLERR | POLLHUP))) {
          int err = 0;
          socklen_t elen = sizeof err;
          if (getsockopt(it->second.fd, SOL_SOCKET, SO_ERROR, &err, &elen) < 0 || err != 0) {
            int fd = it->second.fd;
            sockets_.erase(it);
            close(fd);
            engine_.notify_connected(sp, dp, false);
            continue;
          }
          it->second.connecting = false;
          engine_.notify_connected(sp, dp, true);
          it = sockets_.find(keys[i]);
          if (it == sockets_.end()) continue;
        }

        if ((rev & POLLOUT) && !it->second.connecting && !it->second.tx_pending.empty()) {
          auto& q = it->second.tx_pending;
          std::vector<uint8_t> flat(q.begin(), q.end());
          ssize_t sent = send(it->second.fd, flat.data(), flat.size(), MSG_NOSIGNAL);
          if (sent > 0) {
            q.erase(q.begin(), q.begin() + sent);
          } else if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            int fd = it->second.fd;
            sockets_.erase(it);
            close(fd);
            engine_.send_guest_eof(sp, dp, true);
            continue;
          }
        }

        if (rev & (POLLIN | POLLHUP | POLLERR)) {
          ssize_t n = recv(it->second.fd, tcp_buf, sizeof tcp_buf, 0);
          if (n > 0) {
            engine_.send_guest_data(sp, dp, std::span<const uint8_t>(tcp_buf, static_cast<size_t>(n)));
          } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
            bool abortive = (n < 0);
            int fd = it->second.fd;
            sockets_.erase(it);
            close(fd);
            engine_.send_guest_eof(sp, dp, abortive);
          }
        }
      }
    }
    return false;
  }

 private:
  struct GuestSock {
    int fd = -1;
    uint16_t sport = 0;
    uint16_t dport = 0;
    bool connecting = false;
    std::deque<uint8_t> tx_pending;
  };

  int ep1_fd_ = -1;
  int ep2_fd_ = -1;
  bool ep_broken_ = false;
  Engine engine_;
  std::unordered_map<uint64_t, GuestSock> sockets_;
};

bool recv_ctrl_cmd(int ctrl_fd, char tag[4], int* out_ep1, int* out_ep2) {
  *out_ep1 = -1;
  *out_ep2 = -1;
  iovec iov{tag, 4};
  alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 2)] = {};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof cbuf;

  ssize_t n;
  do {
    n = recvmsg(ctrl_fd, &msg, MSG_CMSG_CLOEXEC);
  } while (n < 0 && errno == EINTR);
  if (n != 4) return false;

  for (cmsghdr* cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
    if (cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS &&
        cmsg->cmsg_len >= CMSG_LEN(sizeof(int) * 2)) {
      int fds[2] = {-1, -1};
      memcpy(fds, CMSG_DATA(cmsg), sizeof fds);
      *out_ep1 = fds[0];
      *out_ep2 = fds[1];
    }
  }
  return true;
}

void* worker_main(void* raw_path) {
  char* owned = static_cast<char*>(raw_path);
  std::string path(owned);
  free(owned);

  for (;;) {
    int ctrl = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (ctrl < 0) return nullptr;

    sockaddr_un sun{};
    sun.sun_family = AF_UNIX;
    if (path.size() >= sizeof sun.sun_path) {
      close(ctrl);
      return nullptr;
    }
    memcpy(sun.sun_path, path.c_str(), path.size() + 1);
    socklen_t slen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);

    if (connect(ctrl, reinterpret_cast<sockaddr*>(&sun), slen) != 0) {
      close(ctrl);
      poll(nullptr, 0, 500);
      continue;
    }

    serve_control_fd(ctrl);
    close(ctrl);
  }
}

}  // namespace

void serve_control_fd(int ctrl_fd) {
  for (;;) {
    char tag[4] = {};
    int ep1 = -1, ep2 = -1;
    if (!recv_ctrl_cmd(ctrl_fd, tag, &ep1, &ep2)) break;
    if (memcmp(tag, "IDUM", 4) == 0 && ep1 >= 0 && ep2 >= 0) {
      LiveMuxBridge bridge(ep1, ep2);
      if (!bridge.run_until_ctrl_or_detach(ctrl_fd)) {
        const char det[4] = {'D', 'E', 'T', '!'};
        (void)send(ctrl_fd, det, sizeof det, MSG_NOSIGNAL);
      }
    } else {
      if (ep1 >= 0) close(ep1);
      if (ep2 >= 0) close(ep2);
    }
  }
}

void start(const char* socket_path) {
  if (!socket_path || !socket_path[0]) return;
  enable();
  char* copy = strdup(socket_path);
  if (!copy) return;
  pthread_t t;
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int err = create_host_thread(&t, &attr, worker_main, copy);
  pthread_attr_destroy(&attr);
  if (err != 0) {
    free(copy);
  }
}

}  // namespace idroid::usbmux
