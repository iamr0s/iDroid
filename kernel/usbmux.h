// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace idroid::usbmux {

// Protocol constants for Apple USB Multiplexer (Class 0xFF, SubClass 0xFE, Protocol 0x02).
constexpr uint32_t kProtoTcp = 0;
constexpr uint32_t kProtoVersion = 1;
constexpr uint32_t kProtoControl = 2;
constexpr uint32_t kProtoSetup = 6;
constexpr uint32_t kV2Magic = 0xfeedfaceU;

// TCP flag constants (RFC 793).
constexpr uint8_t kTcpFin = 0x01;
constexpr uint8_t kTcpSyn = 0x02;
constexpr uint8_t kTcpRst = 0x04;
constexpr uint8_t kTcpPsh = 0x08;
constexpr uint8_t kTcpAck = 0x10;

// Pure state-machine engine for Apple usbmux v1/v2 framing and pseudo-TCP demultiplexing,
// decoupled from file descriptors so it can be deterministically unit-tested in usbmuxtest
// as well as driven by FunctionFS ep1/ep2 in the live kernel bridge.
class Engine {
 public:
  // Callback interface invoked by Engine when a mux TCP stream interacts with guest TCP ports.
  class Backend {
   public:
    virtual ~Backend() = default;
    // Opens a non-blocking TCP connection to 127.0.0.1:`dport` for host source port `sport`.
    // Returns true if connection is established or in progress (Engine completes SYN+ACK when
    // notify_connected(sport, dport) is called, or immediately if *out_connected_now=true).
    virtual bool on_tcp_connect(uint16_t sport, uint16_t dport, bool* out_connected_now) = 0;
    // Forwards TCP payload bytes from USB host -> guest daemon (e.g. lockdownd:62078).
    virtual void on_tcp_data(uint16_t sport, uint16_t dport, std::span<const uint8_t> payload) = 0;
    // Closes the guest TCP socket (half-close on FIN or abortive on RST).
    virtual void on_tcp_close(uint16_t sport, uint16_t dport, bool abortive) = 0;
    // Emits a complete USB Bulk IN frame to be written to FunctionFS ep1.
    virtual void emit_usb_frame(std::span<const uint8_t> frame) = 0;
  };

  explicit Engine(Backend& backend);

  void reset();
  uint32_t protocol_version() const { return version_; }

  // Feeds raw bytes read from FunctionFS ep2 (Bulk OUT from PC / Car head unit).
  // Handles both single-transfer frames and coalesced/fragmented bulk transfers.
  void on_usb_rx(std::span<const uint8_t> bytes);

  // Called by Backend when an asynchronous connect to 127.0.0.1:`dport` succeeds or fails.
  void notify_connected(uint16_t sport, uint16_t dport, bool ok);

  // Called by Backend when guest TCP socket (e.g. lockdownd:62078) sends `data` back to USB host.
  // Automatically segments into ZLP-safe USB Bulk IN frames (never a multiple of 64/512/1024).
  void send_guest_data(uint16_t sport, uint16_t dport, std::span<const uint8_t> data);

  // Called by Backend when guest TCP socket reaches EOF or errors.
  void send_guest_eof(uint16_t sport, uint16_t dport, bool abortive = false);

 private:
  struct Conn {
    uint16_t sport = 0;
    uint16_t dport = 0;
    uint32_t dev_seq = 0;    // next sequence number device will send
    uint32_t host_next = 0;  // next sequence number expected from host
    bool syn_acked = false;
    bool fin_sent = false;
  };

  Conn* find_conn(uint16_t sport, uint16_t dport);
  void remove_conn(uint16_t sport, uint16_t dport);
  void handle_frame(uint32_t proto, std::span<const uint8_t> body);
  void handle_version(std::span<const uint8_t> body);
  void handle_tcp(std::span<const uint8_t> body);
  void send_mux_frame(uint32_t proto, std::span<const uint8_t> body, bool force_v1 = false);
  void send_tcp_packet(uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack,
                       uint8_t flags, std::span<const uint8_t> payload = {});

  Backend& backend_;
  uint32_t version_ = 1;
  uint16_t tx_seq_ = 0;
  uint16_t rx_seq_ = 0xffffU;
  std::vector<uint8_t> rx_buf_;
  std::vector<Conn> conns_;
};

// Marks the usbmux bridge active when --usbmux-socket is passed to ikernel (before iokit::init()).
void enable();
bool enabled();

// Runs the SCM_RIGHTS control loop ("IDUM" / "STOP") on an already-connected AF_UNIX stream fd.
void serve_control_fd(int ctrl_fd);

// Starts the background host thread connecting to <home>/usbmux.sock, receiving FunctionFS
// ep1/ep2 descriptors via SCM_RIGHTS, and multiplexing USB Bulk streams to 127.0.0.1:<dport>.
void start(const char* socket_path);

}  // namespace idroid::usbmux
