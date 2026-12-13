// SPDX-License-Identifier: GPL-3.0-or-later

// Kernel memory shared by every guest process: one memfd mapped by the first ikernel
// process before anything else and inherited by fork at the same address, so pointers
// into it are valid in every process. Holds the IPC tables, messages and the process
// table. Locks and futexes in it are process-shared.
#pragma once
#include <cstddef>
#include <cstdint>

#include <atomic>

namespace idroid::shm {

// Maps the arena (call once, in the first process).
void init();

// Allocation from the arena (zeroed). Thread- and process-safe.
void* alloc(size_t size);
void free(void* p);
// Zeroes [p, p+len) of arena memory, giving whole pages back to the system.
void zero(void* p, size_t len);
template <typename T>
T* make(size_t count = 1) { return static_cast<T*>(alloc(sizeof(T) * count)); }

// A futex lock that works across processes (shared, not private, futexes). The word
// holds the owner's thread id: if a process dies holding the lock (SIGKILL from launchd,
// a crash inside the kernel), a locker that has waited a while finds the owner gone and
// takes it. (Not Linux's robust futex list: Android's seccomp filter for app processes
// rejects set_robust_list.)
class Lock {
 public:
  void lock();
  void unlock();

  std::atomic<uint32_t> s_{0};
};

struct Hold {
  explicit Hold(Lock& l) : l_(l) { l_.lock(); }
  ~Hold() { l_.unlock(); }
  Hold(const Hold&) = delete;
  Hold& operator=(const Hold&) = delete;
  Lock& l_;
};

// Shared futex helpers.
void wake_all(std::atomic<uint32_t>* word);
// Wakes waiters on *word without modifying *word (for unlock-before-wake after incrementing under lock).
void futex_wake_one(std::atomic<uint32_t>* word);
void futex_wake_all(std::atomic<uint32_t>* word);
// Waits while *word == expect; timeout_ns < 0: forever. Returns false on timeout.
bool wait(std::atomic<uint32_t>* word, uint32_t expect, int64_t timeout_ns, bool* interrupted = nullptr);

// Cross-process shared host state updated by backboardd's PanelLink and read by all guest
// processes (e.g. powerd for battery status, Safari/apps for NECP network path).
struct HostState {
  static constexpr uint32_t kMaxBatteryInterest = 8;
  struct BatteryInterest {
    uint32_t port_id;
    uint64_t ref[8];
  };
  std::atomic<uint32_t> battery_level{100};
  std::atomic<uint32_t> battery_flags{0};
  std::atomic<uint32_t> battery_voltage_mv{4000};
  std::atomic<int32_t> battery_temp_c100{2950};
  std::atomic<uint32_t> battery_seen{0};
  Lock battery_interest_lock;
  BatteryInterest battery_interest[kMaxBatteryInterest]{};
  uint32_t battery_interest_count{0};

  std::atomic<uint32_t> net_online{1};
  std::atomic<uint32_t> net_transport{1};
  std::atomic<uint32_t> net_flags{0};
  std::atomic<uint32_t> net_seen{0};
  // Packed hardware Bluetooth MAC (bit 48 = valid, bits [47:0] = 6 MAC bytes) so GetPrimaryMACAddress(),
  // IOKit IOMACAddress / DeviceTree mac-address-*, Bonjour _carplay-ctrl._tcp, and AirPlay SETUP["deviceID"]
  // match the phone's real Bluetooth MAC expected by WinPlay and OEM CarPlay receivers.
  std::atomic<uint64_t> hw_bt_mac{0};

  // Cross-process shared Wi-Fi state & scan cache updated asynchronously by wifid's
  // persistent HostWifi subscriber so UI processes (Preferences, SpringBoard, CarPlay,
  // airplayd, carkitd, configd) read state in <100ns from RAM without per-ioctl TCP stalls.
  static constexpr uint32_t kMaxWifiScanNets = 48;
  struct WifiScanEntry {
    char ssid[36];
    uint8_t bssid[6];
    uint16_t pad;
    int32_t rssi;
    int32_t freq;
    int32_t channel;
    char security[24];
  };

  Lock wifi_lock;
  std::atomic<uint32_t> wifi_state_valid{0};
  std::atomic<int32_t> wifi_sub_pid{0};
  std::atomic<int64_t> wifi_state_updated_ms{0};
  std::atomic<int64_t> wifi_sub_heartbeat_ms{0};
  bool wifi_enabled{false};
  bool wifi_connected{false};
  bool wifi_host_connected{false};
  bool wifi_has_ipv6_ll{false};
  bool wifi_assoc_pending{false};
  bool wifi_guest_disassoc{false};
  int32_t wifi_assoc_result{1};  // 0=in-progress, 1=APPLE80211_RESULT_SUCCESS, 2=failed, 3=timeout
  uint32_t wifi_assoc_seq{0};
  int32_t wifi_rssi{-100};
  int32_t wifi_freq{0};
  int32_t wifi_channel{0};
  int32_t wifi_link_speed{0};
  uint32_t wifi_ip_be{0};
  uint32_t wifi_host_ifindex{0};
  uint32_t wifi_net_id{0};
  uint8_t wifi_ipv6_ll[16]{};
  uint8_t wifi_bssid[6]{};
  char wifi_ssid[36]{};
  char wifi_disassoc_ssid[36]{};
  char wifi_security[24]{};
  char wifi_ifname[16]{};

  std::atomic<uint32_t> wifi_scan_valid{0};
  std::atomic<int64_t> wifi_scan_updated_ms{0};
  uint32_t wifi_scan_count{0};
  WifiScanEntry wifi_scan_nets[kMaxWifiScanNets]{};

  // Cross-process virtual HID bridge for IOHIDResource / IOHIDUserDevice -> IOHIDEventDriver,
  // aligned 1:1 with XNU IOHIDFamily (IOHIDDescriptorParser + IOHIDEventDriver).
  static constexpr uint32_t kMaxCarPlayHidSlots = 8;
  static constexpr uint32_t kMaxHidTransducers = 10;
  static constexpr uint32_t kMaxHidElements = 64;
  static constexpr uint32_t kMaxHidUsagePairs = 8;
  static constexpr uint32_t kMaxHidRawProps = 4096;
  static constexpr uint32_t kMaxHidMatchSubs = 8;

  struct HidBitField {
    uint8_t report_id{0};
    bool valid{false};
    bool is_signed{false};
    bool is_relative{false};
    uint16_t bit_off{0};
    uint16_t bit_size{0};
    int32_t logical_min{0};
    int32_t logical_max{0};
  };

  // XNU IOHIDDigitizerCollection equivalent: one finger / stylus transducer collection.
  struct HidTransducerLayout {
    uint8_t report_id{0};
    uint8_t transducer_type{2};  // 1=Stylus, 2=Finger, 3=Hand
    HidBitField touch;           // 0x0D:0x42 TipSwitch, 0x0D:0x33 Touch, 0x09:0x01 Button1
    HidBitField in_range;        // 0x0D:0x32 InRange
    HidBitField valid;           // 0x0D:0x47 Confidence/TouchValid, 0x0D:0x37 DataValid
    HidBitField id;              // 0x0D:0x51 ContactID, 0x0D:0x38 TransducerIndex
    HidBitField x;               // 0x01:0x30 X
    HidBitField y;               // 0x01:0x31 Y
    HidBitField z;               // 0x01:0x32 Z
    HidBitField pressure;        // 0x0D:0x30 TipPressure
    HidBitField width;           // 0x0D:0x48 Width
    HidBitField height;          // 0x0D:0x49 Height
  };

  struct HidTransducerState {
    bool down{false};
    bool in_range{false};
    uint32_t identity{0};
    float x{0.0f};
    float y{0.0f};
    float z{0.0f};
    float pressure{0.0f};
  };

  enum HidElemFlags : uint8_t {
    kHidElemArray = 1u << 0,
    kHidElemRelative = 1u << 1,
    kHidElemSigned = 1u << 2,
    kHidElemNullState = 1u << 3,
  };

  // XNU IOHIDElementPrivate equivalent for buttons, keys, consumer/telephony controls,
  // rotary dials/wheels/scroll, and hat-switches across all Report IDs.
  struct HidInputElement {
    uint8_t report_id{0};
    uint8_t flags{0};
    uint16_t bit_off{0};
    uint16_t bit_size{0};
    uint16_t usage_page{0};
    uint16_t usage{0};
    uint16_t usage_max{0};
    uint16_t pad{0};
    int32_t logical_min{0};
    int32_t logical_max{0};
    uint32_t last_val{0};
    bool has_prev{false};
  };

  struct HidUsagePair {
    uint16_t page{0};
    uint16_t usage{0};
  };

  struct CarPlayHidSlot {
    std::atomic<uint32_t> active{0};
    std::atomic<uint64_t> registry_id{0};
    uint32_t notify_port_id{0};
    uint16_t primary_page{0};
    uint16_t primary_usage{0};
    bool uses_report_ids{false};
    bool has_digitizer{false};
    bool display_integrated{false};
    uint8_t usage_pair_count{0};
    HidUsagePair usage_pairs[kMaxHidUsagePairs]{};
    uint8_t transducer_count{0};
    HidBitField contact_count;  // 0x0D:0x54 ContactCount
    HidTransducerLayout transducers[kMaxHidTransducers]{};
    HidTransducerState transducer_state[kMaxHidTransducers]{};
    uint8_t element_count{0};
    HidInputElement elements[kMaxHidElements]{};
    uint32_t button_mask{0};
    char display_uuid[64]{};
    char product[64]{};
    uint32_t raw_props_len{0};
    uint8_t raw_props[kMaxHidRawProps]{};
  };

  struct HidMatchSub {
    uint32_t wake_port_id{0};
    uint32_t iter_port_id{0};
    uint32_t iter_idx{0};
    int32_t owner_pid{0};
    std::atomic<uint32_t> pending_mask{0};
    uint64_t ref[8]{};
  };

  static constexpr uint32_t kMaxCarPlayInterestSubs = 8;
  struct CarPlayInterestSub {
    uint32_t port_id{0};
    int32_t slot_idx{-1};
    uint64_t ref[8]{};
  };

  Lock carplay_hid_lock;
  std::atomic<uint64_t> carplay_next_reg_id{0};
  CarPlayHidSlot carplay_hid[kMaxCarPlayHidSlots]{};
  uint32_t hid_match_sub_count{0};
  HidMatchSub hid_match_subs[kMaxHidMatchSubs]{};
  uint32_t carplay_interest_count{0};
  CarPlayInterestSub carplay_interest[kMaxCarPlayInterestSubs]{};

  // Shared Wireless CarPlay FSM stage across all iOS daemons (0=S0_IDLE .. 10=S10_TEARDOWN).
  std::atomic<uint32_t> carplay_fsm_stage{0};
  std::atomic<int64_t> carplay_fsm_ts_ms{0};
};

HostState* host_state();

inline bool is_placeholder_hw_mac(const uint8_t m[6]) {
  if ((m[0] | m[1] | m[2] | m[3] | m[4] | m[5]) == 0) return true;
  if (m[0] == 0x02 && m[1] == 0x00 && m[2] == 0x00 && m[3] == 0x00 && m[4] == 0x00 && m[5] <= 0x02) return true;
  if (m[0] == 0x02 && m[1] == 0xd2 && m[2] == 0x7a && m[3] == 0x00 && m[4] == 0x00 && m[5] <= 0x02) return true;
  return false;
}

inline void set_hw_bt_mac(const uint8_t m[6]) {
  if (!m || is_placeholder_hw_mac(m)) return;
  if (HostState* hs = host_state()) {
    uint64_t packed = (1ULL << 48) |
                      (static_cast<uint64_t>(m[0]) << 40) |
                      (static_cast<uint64_t>(m[1]) << 32) |
                      (static_cast<uint64_t>(m[2]) << 24) |
                      (static_cast<uint64_t>(m[3]) << 16) |
                      (static_cast<uint64_t>(m[4]) << 8) |
                      static_cast<uint64_t>(m[5]);
    hs->hw_bt_mac.store(packed, std::memory_order_release);
  }
}

inline bool get_hw_bt_mac(uint8_t out[6]) {
  if (HostState* hs = host_state()) {
    uint64_t packed = hs->hw_bt_mac.load(std::memory_order_acquire);
    if ((packed & (1ULL << 48)) != 0) {
      out[0] = static_cast<uint8_t>((packed >> 40) & 0xffu);
      out[1] = static_cast<uint8_t>((packed >> 32) & 0xffu);
      out[2] = static_cast<uint8_t>((packed >> 24) & 0xffu);
      out[3] = static_cast<uint8_t>((packed >> 16) & 0xffu);
      out[4] = static_cast<uint8_t>((packed >> 8) & 0xffu);
      out[5] = static_cast<uint8_t>(packed & 0xffu);
      return true;
    }
  }
  static constexpr uint8_t kFallback[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
  for (int i = 0; i < 6; ++i) out[i] = kFallback[i];
  return false;
}

}  // namespace idroid::shm
