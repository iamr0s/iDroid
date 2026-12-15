// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <stdint.h>

#ifdef __cplusplus
#include <atomic>
#define IDROID_VENC_ATOMIC(T) std::atomic<T>
#elif defined(__APPLE__)
#define IDROID_VENC_ATOMIC(T) volatile T
#else
#include <stdatomic.h>
#define IDROID_VENC_ATOMIC(T) _Atomic(T)
#endif

// Lock-free 3-slot NV12 SPSC shared-memory + eventfd hardware video encoder bridge
// over abstract Unix domain socket "\0dev.idroid.panel.venc" + NDK AMediaCodec.
// Supports H.264 ('avc1', 'ftvc' -> video/avc, SPS/PPS + AVCC) and
// HEVC ('hvc1', 'hev1' -> video/hevc, VPS/SPS/PPS + HVCC).

#define IDROID_VENC_HELLO_MAGIC  0x32535456u  // 'VTS2'
#define IDROID_VENC_SHM_MAGIC    0x4d485356u  // 'VSHM'
#define IDROID_VENC_SHM_VERSION  1u
#define IDROID_VENC_NUM_SLOTS    3u
#define IDROID_VENC_MAX_OUT      (2u * 1024u * 1024u)  // 2 MiB bitstream slot
#define IDROID_VENC_MAX_PARAM    512u
#define IDROID_VENC_SOCK_NAME    "dev.idroid.panel.venc"

// Codec FourCCs (big-endian FourCharCode values used by Apple CoreMedia / VideoToolbox)
#define IDROID_CODEC_AVC1 0x61766331u  // 'avc1'
#define IDROID_CODEC_FTVC 0x66747663u  // 'ftvc'
#define IDROID_CODEC_HVC1 0x68766331u  // 'hvc1'
#define IDROID_CODEC_HEV1 0x68657631u  // 'hev1'

struct IdroidVencHello {
  uint32_t magic;
  uint32_t width;
  uint32_t height;
  uint32_t fps;
  uint32_t bitrate;
  uint32_t codec_fourcc;
};

struct IdroidVencReply {
  int32_t status;
  uint32_t total_shm_bytes;
};

// __mac_syscall("iDroidVT", 10, &IdroidVtShmOpenArgs)
struct IdroidVtShmOpenArgs {
  uint32_t width;
  uint32_t height;
  uint32_t fps;
  uint32_t bitrate;
  uint32_t codec_fourcc;
  int32_t handle_out;
  uint64_t guest_va_out;
  uint64_t total_bytes_out;
};

struct IdroidVencShmHeader {
  uint32_t magic;
  uint32_t version;
  uint32_t width;
  uint32_t height;
  uint32_t frame_bytes;
  uint32_t codec_fourcc;
  uint32_t total_bytes;
  uint32_t slot_offsets[IDROID_VENC_NUM_SLOTS];
  uint32_t out_offset;
  uint32_t out_capacity;

  // Producer (guest idroid-vt.dylib) -> Consumer (host venc_jni.cpp)
  IDROID_VENC_ATOMIC(uint64_t) write_seq;
  IDROID_VENC_ATOMIC(uint32_t) closing;
  uint32_t req_slot;
  uint32_t req_flags;     // bit 0: force IDR/keyframe, bit 1: update bitrate
  uint32_t req_bitrate;
  int64_t  req_pts_us;

  // Consumer (host venc_jni.cpp) -> Producer (guest idroid-vt.dylib)
  IDROID_VENC_ATOMIC(uint64_t) done_seq;
  int32_t  resp_status;
  uint32_t resp_flags;    // bit 0: keyframe / IDR
  uint32_t resp_out_len;
  uint16_t vps_len;
  uint16_t sps_len;
  uint16_t pps_len;
  uint16_t reserved_u16;

  uint8_t vps[IDROID_VENC_MAX_PARAM];
  uint8_t sps[IDROID_VENC_MAX_PARAM];
  uint8_t pps[IDROID_VENC_MAX_PARAM];
};
