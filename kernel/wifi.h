// SPDX-License-Identifier: GPL-3.0-or-later

// Host Wi-Fi bridge for iOS's en0 control plane (Apple80211 ioctls and Darwin
// PF_SYSTEM SYSPROTO_EVENT delivery). The Android app streams live Wi-Fi state
// and nearby scan tables over --wifi-socket and executes guest control commands
// (power, scan, associate, disassociate); ikernel keeps the latest snapshot in
// the shared arena so wifid, configd, and SpringBoard observe the same state.
#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

#include "trap.h"

namespace idroid::wifi {

inline constexpr uint32_t kReportMagic = 0x46574449;   // 'IDWF'
inline constexpr uint32_t kScanMagic = 0x53574449;     // 'IDWS'
inline constexpr uint32_t kCommandMagic = 0x43574449;  // 'IDWC'

inline constexpr size_t kMaxScanResults = 64;
inline constexpr size_t kMaxScanIeBytes = 512;

// Host-reported Wi-Fi security classification carried in Report::security and ScanEntry::security.
enum Security : uint8_t {
  kSecUnknown = 0,
  kSecOpen = 1,
  kSecWep = 2,
  kSecWpa2Psk = 3,
  kSecWpa3Sae = 4,
  kSecEap = 5,
};

// Fixed-size payload following the 4-byte 'IDWF' magic on the Wi-Fi host link.
// All fields are little-endian except ipv4_addr / ipv4_mask / ipv4_gw / ipv6_ll (network byte order).
struct Report {
  uint32_t powered;       // 1 = Wi-Fi radio on, 0 = off
  uint32_t associated;    // 1 = connected to an AP, 0 = idle
  int32_t rssi;           // dBm (e.g. -55), 0 if unknown
  uint32_t frequency;     // MHz (e.g. 2437, 5180), 0 if unknown
  uint32_t link_speed;    // Mbps (e.g. 866), 0 if unknown
  uint32_t ipv4_addr;     // network byte order, 0 if none
  uint32_t ipv4_mask;     // network byte order, 0 if none
  uint32_t ipv4_gw;       // network byte order, 0 if none
  uint32_t ssid_len;      // 0..32
  uint8_t ssid[32];       // UTF-8 SSID bytes
  uint8_t bssid[6];       // AP MAC address
  uint8_t security;       // Security enum value (0 = unknown)
  uint8_t has_ipv6_ll;    // 1 = ipv6_ll holds en0 link-local IPv6 (fe80::)
  uint8_t ipv6_ll[16];    // network byte order link-local IPv6 address
  uint32_t host_ifindex;  // host Linux Wi-Fi interface index (e.g. wlan0), 0 if unknown
  int32_t assoc_result;   // 0 = idle/in-progress, 1 = associated, 2 = failed
  uint32_t assoc_seq;     // sequence of last completed ASSOCIATE command, 0 if none
  uint8_t has_hw_mac;     // 1 = hw_mac[6] carries active host wlan0 STA MAC
  uint8_t hw_mac[6];      // active host wlan0 STA MAC for Wireless CarPlay en0 alignment
  uint8_t reserved[1];
};
static_assert(sizeof(Report) == 112);

// Flag set on Command::arg (ASSOCIATE) when Command::psk holds a 64-hex-char raw 32-byte PMK
// (derived via PBKDF2-SHA1 by iOS wifid) rather than a raw ASCII passphrase.
inline constexpr uint32_t kAssocArgRawHexPmk = 0x80000000u;

// One nearby AP in an 'IDWS' scan batch (u32 'IDWS', u32 scan_seq, u32 count, ScanEntry[count]).
struct ScanEntry {
  int32_t rssi;
  uint32_t frequency;
  uint16_t capability;    // 802.11 capability info (0 = synthesize from security)
  uint8_t security;       // Security enum value
  uint8_t ssid_len;       // 0..32
  uint8_t ssid[32];
  uint8_t bssid[6];
  uint16_t ie_len;        // 0..kMaxScanIeBytes (0 = synthesize minimal IEs)
  uint8_t ies[kMaxScanIeBytes];
};
static_assert(sizeof(ScanEntry) == 564);

enum CommandOp : uint32_t {
  kCmdNone = 0,
  kCmdSetPower = 1,
  kCmdScan = 2,
  kCmdAssociate = 3,
  kCmdDisassociate = 4,
};

// Fixed-size server-to-client control command sent over --wifi-socket.
struct Command {
  uint32_t magic;      // kCommandMagic ('IDWC')
  uint32_t seq;        // monotonic command sequence (> 0)
  uint32_t op;         // CommandOp
  uint32_t arg;        // SET_POWER: 0/1; ASSOCIATE: Apple80211 auth_upper
  uint32_t ssid_len;   // 0..32
  uint8_t ssid[32];
  uint8_t bssid[6];
  uint16_t psk_len;    // 0..128
  uint8_t psk[128];
};
static_assert(sizeof(Command) == 188);

inline constexpr uint8_t kEn0Mac[6] = {0x02, 0xd2, 0x7a, 0x00, 0x00, 0x01};

// Allocates shared arena state; call once before the first fork.
void init();

// Marks the Wi-Fi bridge active (called when --wifi-socket is given, before iokit::init()).
void enable();
bool enabled();

// Overrides en0's reported MAC address (e.g. from --bt-mac so Wireless CarPlay Bonjour deviceID matches).
void set_mac(const uint8_t mac[6]);
const uint8_t* mac();

// Tracks whether the Android WifiLink client is currently attached to --wifi-socket.
void set_client_connected(bool connected);

// Waits briefly for the host's first Wi-Fi report after the listener starts.
bool wait_for_report();

// Updates the shared Wi-Fi state and emits Darwin kernel events on transitions.
void report(const Report& r);

// Replaces the shared nearby-AP scan table and delivers KEV_IEEE80211 SCAN_DONE.
void report_scans(uint32_t scan_seq, const ScanEntry* entries, size_t count);

// Command queue hooks used by hostlink::serve_wifi to forward SIOCSA80211 requests.
std::atomic<uint32_t>* cmd_generation();
void wake_cmd_watchers();
bool next_command(uint32_t after_seq, Command* out, uint32_t* new_cursor);

// Copies the latest Wi-Fi snapshot (returns a sensible fallback if no report arrived yet).
void current(Report* out);
bool powered();
bool associated();

// Returns active host Wi-Fi LAN parameters for dual-network socket routing and getifaddrs().
bool host_lan_info(uint32_t* ipv4_addr, uint32_t* ipv4_mask, uint32_t* ipv4_gw,
                   uint32_t* host_ifindex, bool* has_ipv6_ll, uint8_t ipv6_ll_out[16]);

// Fork hooks for per-process kernel-event socket state.
void before_fork();
void after_fork(bool child);

// Opens a PF_SYSTEM / SYSPROTO_EVENT socketpair delivering Apple80211 + network events.
int open_kev_socket();
bool set_kev_filter(int fd, uint64_t arg, trap::Sys* out);
void on_fd_closed(int fd);

// Handles Apple80211 ioctls (SIOCGA80211 / SIOCSA80211) and interface write acks.
// Returns true if handled.
bool handle_ioctl(int fd, uint32_t cmd, uint64_t arg, trap::Sys* out);

}  // namespace idroid::wifi
