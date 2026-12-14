// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>

#ifdef __cplusplus
#include <atomic>
#define IDROID_ATOMIC(T) std::atomic<T>
#elif defined(__APPLE__)
#define IDROID_ATOMIC(T) volatile T
#else
#include <stdatomic.h>
#define IDROID_ATOMIC(T) _Atomic(T)
#endif

// Dual lock-free SPSC shared-memory audio bridge over abstract Unix domain socket
// "\0dev.idroid.panel.audio" + SCM_RIGHTS {memfd, spk_wake_efd}.
// - spk_ring: guest audiomxd (/dev/idroid-audio via ikernel hostlink) -> host NDK AAudio output
// - mic_ring: host NDK AAudio input -> guest audiomxd (iDroidAudio.driver "HPMic" via /dev/idroid-mic mmap)

#define IDROID_AUDIO_SHM_MAGIC   0x48534149u  // 'IASH'
#define IDROID_AUDIO_SHM_VERSION 2u
#define IDROID_AUDIO_RING_BYTES  65536u       // 64 KiB (~341 ms @ 48 kHz 2ch 16-bit), power of 2
#define IDROID_AUDIO_RING_MASK   (IDROID_AUDIO_RING_BYTES - 1u)
#define IDROID_AUDIO_SOCK_NAME   "dev.idroid.panel.audio"

struct IdroidAudioShm {
  uint32_t magic;
  uint32_t version;

  IDROID_ATOMIC(uint32_t) host_epoch;
  IDROID_ATOMIC(uint32_t) spk_rate;
  IDROID_ATOMIC(uint32_t) spk_channels;
  IDROID_ATOMIC(uint32_t) spk_bits;
  IDROID_ATOMIC(uint32_t) spk_active;
  IDROID_ATOMIC(uint32_t) spk_stream_open;
  IDROID_ATOMIC(uint32_t) spk_need_reopen;
  uint32_t reserved0;

  IDROID_ATOMIC(int64_t) spk_last_signal_ns;
  IDROID_ATOMIC(int64_t) spk_last_cb_ns;
  uint8_t pad0[8];

  // Speaker SPSC ring cursors (monotonic byte counters; index = pos & IDROID_AUDIO_RING_MASK)
  // spk_write_pos is owned EXCLUSIVELY by producer (ikernel hostlink);
  // spk_read_pos  is owned EXCLUSIVELY by consumer (host AAudio spk_data_cb).
  IDROID_ATOMIC(uint64_t) spk_write_pos;
  uint8_t pad1[56];
  IDROID_ATOMIC(uint64_t) spk_read_pos;
  uint8_t pad2[56];

  // Microphone demand & SPSC ring cursors (monotonic byte counters)
  IDROID_ATOMIC(uint64_t) mic_active_until_ns;
  IDROID_ATOMIC(uint32_t) mic_rate;
  IDROID_ATOMIC(uint32_t) mic_channels;
  IDROID_ATOMIC(uint32_t) mic_host_ready;
  uint8_t pad3[44];

  IDROID_ATOMIC(uint64_t) mic_write_pos;
  uint8_t pad4[56];
  IDROID_ATOMIC(uint64_t) mic_read_pos;
  uint8_t pad5[56];

  uint8_t spk_ring[IDROID_AUDIO_RING_BYTES];
  uint8_t mic_ring[IDROID_AUDIO_RING_BYTES];
};
