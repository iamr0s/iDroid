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
// Uninitialized arena allocation for callers that immediately overwrite all `size` bytes.
void* alloc_raw(size_t size);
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
// interrupted, when given, says a signal ended the wait (futex EINTR) rather than a
// wake: the caller decides whether to re-enter or report it, as XNU's abortable waits do.
bool wait(std::atomic<uint32_t>* word, uint32_t expect, int64_t timeout_ns,
          bool* interrupted = nullptr);

// Cross-process virtual HID bridge for IOHIDResource / IOHIDUserDevice -> IOHIDEventDriver
// (Wireless & Wired CarPlay touchscreen, rotary knob, D-pad, media/telephony steering controls).
struct CarPlayHidState {
  static constexpr uint32_t kMaxCarPlayHidSlots = 8;
  static constexpr uint32_t kMaxHidTransducers = 10;
  static constexpr uint32_t kMaxHidElements = 64;
  static constexpr uint32_t kMaxHidUsagePairs = 8;
  static constexpr uint32_t kMaxHidRawProps = 4096;
  static constexpr uint32_t kMaxHidMatchSubs = 8;
  static constexpr uint32_t kMaxCarPlayInterestSubs = 8;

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
    uint64_t notify_port_key{0};
    uint16_t primary_page{0};
    uint16_t primary_usage{0};
    bool uses_report_ids{false};
    bool has_digitizer{false};
    bool display_integrated{false};
    uint8_t usage_pair_count{0};
    HidUsagePair usage_pairs[kMaxHidUsagePairs]{};
    uint8_t transducer_count{0};
    HidBitField contact_count;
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
    uint64_t wake_port_key{0};
    uint64_t iter_port_key{0};
    uint64_t iter_idx{0};
    int32_t owner_pid{0};
    std::atomic<uint32_t> pending_mask{0};
    uint64_t ref[8]{};
  };

  struct CarPlayInterestSub {
    uint64_t port_key{0};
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
};

CarPlayHidState* carplay_hid_state();

}  // namespace idroid::shm
