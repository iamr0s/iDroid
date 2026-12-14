// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <android/log.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <vector>

#include "../../kernel/venc_shm.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "iDroidVenc", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "iDroidVenc", __VA_ARGS__)

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

namespace {

constexpr int32_t kColorYUV420Planar = 19;       // I420
constexpr int32_t kColorYUV420SemiPlanar = 21;   // NV12

using FnGetInputFormat = AMediaFormat* (*)(AMediaCodec*);

pthread_mutex_t g_venc_mtx = PTHREAD_MUTEX_INITIALIZER;
bool g_venc_running = false;
int g_venc_listen_fd = -1;
int g_venc_stop_efd = -1;
pthread_t g_venc_thread{};

struct VencSession {
  int sock_fd = -1;
  int req_efd = -1;
  int done_efd = -1;
  void* shm_base = nullptr;
  uint32_t shm_bytes = 0;
  AMediaCodec* codec = nullptr;
  bool is_hevc = false;
  int32_t color_fmt = kColorYUV420SemiPlanar;
  int32_t width = 0;
  int32_t height = 0;
  int32_t in_stride = 0;
  int32_t in_slice_height = 0;
  uint32_t cur_bitrate = 0;

  std::vector<uint8_t> vps;
  std::vector<uint8_t> sps;
  std::vector<uint8_t> pps;
};

void send_reply(int sock_fd, int32_t status, uint32_t total_bytes, const int fds[3]) {
  IdroidVencReply rep{status, total_bytes};
  iovec iov{&rep, sizeof(rep)};
  alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(int) * 3)] = {};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  if (fds && fds[0] >= 0 && fds[1] >= 0 && fds[2] >= 0) {
    msg.msg_control = cbuf;
    msg.msg_controllen = sizeof(cbuf);
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int) * 3);
    memcpy(CMSG_DATA(cm), fds, sizeof(int) * 3);
  }
  ssize_t n;
  do {
    n = sendmsg(sock_fd, &msg, MSG_NOSIGNAL);
  } while (n < 0 && errno == EINTR);
}

// Finds Annex-B start codes (00 00 01 or 00 00 00 01) and invokes cb(nal_ptr, nal_len).
template <typename Fn>
void parse_annexb(const uint8_t* buf, size_t len, Fn&& cb) {
  auto find_sc = [&](size_t from, size_t* sc_len) -> size_t {
    for (size_t i = from; i + 3 <= len; ++i) {
      if (buf[i] == 0 && buf[i + 1] == 0) {
        if (buf[i + 2] == 1) {
          *sc_len = 3;
          return i;
        }
        if (i + 4 <= len && buf[i + 2] == 0 && buf[i + 3] == 1) {
          *sc_len = 4;
          return i;
        }
      }
    }
    *sc_len = 0;
    return len;
  };

  size_t sc_len = 0;
  size_t pos = find_sc(0, &sc_len);
  while (pos < len) {
    size_t nal_start = pos + sc_len;
    size_t next_sc_len = 0;
    size_t next_pos = find_sc(nal_start, &next_sc_len);
    size_t nal_end = next_pos;
    while (nal_end > nal_start && buf[nal_end - 1] == 0) --nal_end;
    if (nal_end > nal_start) {
      cb(buf + nal_start, nal_end - nal_start);
    }
    pos = next_pos;
    sc_len = next_sc_len;
  }
}

void harvest_params_from_buf(VencSession* s, const uint8_t* data, size_t len) {
  if (!data || len == 0) return;
  parse_annexb(data, len, [&](const uint8_t* nal, size_t nlen) {
    if (nlen == 0 || nlen > IDROID_VENC_MAX_PARAM) return;
    if (s->is_hevc) {
      if (nlen < 2) return;
      uint8_t ntype = (nal[0] >> 1) & 0x3Fu;
      if (ntype == 32) s->vps.assign(nal, nal + nlen);
      else if (ntype == 33) s->sps.assign(nal, nal + nlen);
      else if (ntype == 34) s->pps.assign(nal, nal + nlen);
    } else {
      uint8_t ntype = nal[0] & 0x1Fu;
      if (ntype == 7) s->sps.assign(nal, nal + nlen);
      else if (ntype == 8) s->pps.assign(nal, nal + nlen);
    }
  });
}

void harvest_csd_from_format(VencSession* s, AMediaFormat* fmt) {
  if (!fmt) return;
  const char* const kCsdKeys[3] = {"csd-0", "csd-1", "csd-2"};
  for (const char* key : kCsdKeys) {
    void* ptr = nullptr;
    size_t sz = 0;
    if (AMediaFormat_getBuffer(fmt, key, &ptr, &sz) && ptr && sz > 0) {
      harvest_params_from_buf(s, static_cast<const uint8_t*>(ptr), sz);
    }
  }
}

AMediaCodec* configure_encoder(bool is_hevc, int32_t width, int32_t height, int32_t fps,
                               int32_t bitrate, int32_t* out_color_fmt,
                               int32_t* out_stride, int32_t* out_slice_h) {
  const char* mime = is_hevc ? "video/hevc" : "video/avc";
  const int32_t color_candidates[4] = {
      kColorYUV420SemiPlanar, kColorYUV420SemiPlanar, kColorYUV420SemiPlanar, kColorYUV420Planar};

  static FnGetInputFormat fn_get_in_fmt =
      reinterpret_cast<FnGetInputFormat>(dlsym(RTLD_DEFAULT, "AMediaCodec_getInputFormat"));

  for (int attempt = 0; attempt < 4; ++attempt) {
    AMediaCodec* codec = AMediaCodec_createEncoderByType(mime);
    if (!codec) return nullptr;

    AMediaFormat* fmt = AMediaFormat_new();
    const int32_t cfmt = color_candidates[attempt];
    AMediaFormat_setString(fmt, AMEDIAFORMAT_KEY_MIME, mime);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, width);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, height);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_COLOR_FORMAT, cfmt);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_BIT_RATE, bitrate);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_FRAME_RATE, fps);
    AMediaFormat_setInt32(fmt, AMEDIAFORMAT_KEY_I_FRAME_INTERVAL, 30);

    // BT.709 Limited SDR
    AMediaFormat_setInt32(fmt, "color-standard", 1);
    AMediaFormat_setInt32(fmt, "color-range", 2);
    AMediaFormat_setInt32(fmt, "color-transfer", 3);

    if (attempt < 2) {
      AMediaFormat_setInt32(fmt, "max-bframes", 0);
      AMediaFormat_setInt32(fmt, "priority", 0);
      AMediaFormat_setInt32(fmt, "prepend-header-to-sync-frames", 1);
      if (attempt == 0) {
        AMediaFormat_setInt32(fmt, "latency", 0);
        if (is_hevc) {
          AMediaFormat_setInt32(fmt, "profile", 1 /* HEVCProfileMain */);
        } else {
          AMediaFormat_setInt32(fmt, "profile", 8 /* AVCProfileHigh */);
        }
      }
    }

    media_status_t st = AMediaCodec_configure(codec, fmt, nullptr, nullptr,
                                              AMEDIACODEC_CONFIGURE_FLAG_ENCODE);
    AMediaFormat_delete(fmt);
    if (st == AMEDIA_OK) {
      st = AMediaCodec_start(codec);
    }
    if (st == AMEDIA_OK) {
      *out_color_fmt = cfmt;
      *out_stride = width;
      *out_slice_h = height;
      if (fn_get_in_fmt) {
        AMediaFormat* in_fmt = fn_get_in_fmt(codec);
        if (in_fmt) {
          int32_t stride = 0, slice_h = 0;
          if (AMediaFormat_getInt32(in_fmt, "stride", &stride) && stride >= width) {
            *out_stride = stride;
          }
          if (AMediaFormat_getInt32(in_fmt, "slice-height", &slice_h) && slice_h >= height) {
            *out_slice_h = slice_h;
          }
          AMediaFormat_delete(in_fmt);
        }
      }
      return codec;
    }
    AMediaCodec_delete(codec);
  }
  return nullptr;
}

size_t copy_nv12_to_codec_input(const VencSession* s, const uint8_t* src_nv12,
                                uint8_t* dst, size_t dst_cap) {
  const size_t w = static_cast<size_t>(s->width);
  const size_t h = static_cast<size_t>(s->height);
  const size_t y_bytes = w * h;
  const size_t uv_bytes = y_bytes / 2;
  const size_t stride = static_cast<size_t>(std::max(s->in_stride, s->width));
  const size_t slice_h = static_cast<size_t>(std::max(s->in_slice_height, s->height));

  if (s->color_fmt == kColorYUV420SemiPlanar) {
    const size_t needed = stride * slice_h + stride * (h / 2);
    if (dst_cap < needed) {
      if (dst_cap < y_bytes + uv_bytes) return 0;
      memcpy(dst, src_nv12, y_bytes + uv_bytes);
      return y_bytes + uv_bytes;
    }
    if (stride == w && slice_h == h) {
      memcpy(dst, src_nv12, y_bytes + uv_bytes);
      return y_bytes + uv_bytes;
    }
    for (size_t r = 0; r < h; ++r) {
      memcpy(dst + r * stride, src_nv12 + r * w, w);
    }
    uint8_t* dst_uv = dst + stride * slice_h;
    const uint8_t* src_uv = src_nv12 + y_bytes;
    for (size_t r = 0; r < h / 2; ++r) {
      memcpy(dst_uv + r * stride, src_uv + r * w, w);
    }
    return needed;
  }

  // Fallback: kColorYUV420Planar (I420) — de-interleave NV12 UV -> U + V
  const size_t u_stride = stride / 2;
  const size_t u_plane = u_stride * (slice_h / 2);
  const size_t needed = stride * slice_h + 2 * u_plane;
  if (dst_cap < needed) return 0;
  for (size_t r = 0; r < h; ++r) {
    memcpy(dst + r * stride, src_nv12 + r * w, w);
  }
  uint8_t* dst_u = dst + stride * slice_h;
  uint8_t* dst_v = dst_u + u_plane;
  const uint8_t* src_uv = src_nv12 + y_bytes;
  for (size_t r = 0; r < h / 2; ++r) {
    const uint8_t* row = src_uv + r * w;
    uint8_t* u_row = dst_u + r * u_stride;
    uint8_t* v_row = dst_v + r * u_stride;
    for (size_t c = 0; c < w / 2; ++c) {
      u_row[c] = row[2 * c];
      v_row[c] = row[2 * c + 1];
    }
  }
  return needed;
}

int32_t encode_one_frame(VencSession* s, IdroidVencShmHeader* hdr) {
  const uint32_t slot = hdr->req_slot % IDROID_VENC_NUM_SLOTS;
  const uint8_t* src_nv12 = reinterpret_cast<const uint8_t*>(hdr) + hdr->slot_offsets[slot];
  const uint32_t flags = hdr->req_flags;
  const uint32_t req_br = hdr->req_bitrate;
  const int64_t pts_us = hdr->req_pts_us;

  if ((flags & 3u) != 0) {
    AMediaFormat* params = AMediaFormat_new();
    bool has_param = false;
    if (flags & 1u) {
      AMediaFormat_setInt32(params, "request-sync", 0);
      has_param = true;
    }
    if ((flags & 2u) && req_br >= 500000u && req_br <= 80000000u && req_br != s->cur_bitrate) {
      AMediaFormat_setInt32(params, "video-bitrate", static_cast<int32_t>(req_br));
      s->cur_bitrate = req_br;
      has_param = true;
    }
    if (has_param) {
      (void)AMediaCodec_setParameters(s->codec, params);
    }
    AMediaFormat_delete(params);
  }

  ssize_t in_idx = AMediaCodec_dequeueInputBuffer(s->codec, 500000 /* 500 ms */);
  if (in_idx < 0) return -10;
  size_t in_cap = 0;
  uint8_t* in_buf = AMediaCodec_getInputBuffer(s->codec, static_cast<size_t>(in_idx), &in_cap);
  if (!in_buf) {
    AMediaCodec_queueInputBuffer(s->codec, static_cast<size_t>(in_idx), 0, 0, pts_us, 0);
    return -11;
  }
  size_t in_len = copy_nv12_to_codec_input(s, src_nv12, in_buf, in_cap);
  if (in_len == 0) {
    AMediaCodec_queueInputBuffer(s->codec, static_cast<size_t>(in_idx), 0, 0, pts_us, 0);
    return -12;
  }
  if (AMediaCodec_queueInputBuffer(s->codec, static_cast<size_t>(in_idx), 0, in_len, pts_us, 0) != AMEDIA_OK) {
    return -13;
  }

  uint8_t* out_dst = reinterpret_cast<uint8_t*>(hdr) + hdr->out_offset;
  const size_t out_cap = hdr->out_capacity;
  size_t out_written = 0;
  bool is_sync = false;

  for (int tries = 0; tries < 32; ++tries) {
    AMediaCodecBufferInfo info{};
    ssize_t out_idx = AMediaCodec_dequeueOutputBuffer(s->codec, &info, 500000 /* 500 ms */);
    if (out_idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
      continue;
    }
    if (out_idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
      AMediaFormat* ofmt = AMediaCodec_getOutputFormat(s->codec);
      harvest_csd_from_format(s, ofmt);
      if (ofmt) AMediaFormat_delete(ofmt);
      continue;
    }
    if (out_idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
      continue;
    }
    if (out_idx < 0) {
      return -14;
    }

    size_t obuf_cap = 0;
    uint8_t* obuf = AMediaCodec_getOutputBuffer(s->codec, static_cast<size_t>(out_idx), &obuf_cap);
    if (obuf && info.size > 0 && static_cast<size_t>(info.offset + info.size) <= obuf_cap) {
      const uint8_t* payload = obuf + info.offset;
      const size_t plen = static_cast<size_t>(info.size);

      if (info.flags & AMEDIACODEC_BUFFER_FLAG_CODEC_CONFIG) {
        harvest_params_from_buf(s, payload, plen);
        AMediaCodec_releaseOutputBuffer(s->codec, static_cast<size_t>(out_idx), false);
        continue;
      }

      if (info.flags & 1 /* BUFFER_FLAG_KEY_FRAME */) is_sync = true;

      bool has_sc = (plen >= 4 && payload[0] == 0 && payload[1] == 0 &&
                     (payload[2] == 1 || (payload[2] == 0 && payload[3] == 1)));
      auto emit_nal = [&](const uint8_t* nal, size_t nlen) {
        if (nlen == 0) return;
        if (s->is_hevc) {
          if (nlen < 2) return;
          uint8_t ntype = (nal[0] >> 1) & 0x3Fu;
          if (ntype == 32 && nlen <= IDROID_VENC_MAX_PARAM) { s->vps.assign(nal, nal + nlen); return; }
          if (ntype == 33 && nlen <= IDROID_VENC_MAX_PARAM) { s->sps.assign(nal, nal + nlen); return; }
          if (ntype == 34 && nlen <= IDROID_VENC_MAX_PARAM) { s->pps.assign(nal, nal + nlen); return; }
          if (ntype == 35) return;  // skip AUD
          if (ntype >= 16 && ntype <= 21) is_sync = true;
        } else {
          uint8_t ntype = nal[0] & 0x1Fu;
          if (ntype == 7 && nlen <= IDROID_VENC_MAX_PARAM) { s->sps.assign(nal, nal + nlen); return; }
          if (ntype == 8 && nlen <= IDROID_VENC_MAX_PARAM) { s->pps.assign(nal, nal + nlen); return; }
          if (ntype == 9) return;  // skip AUD
          if (ntype == 5) is_sync = true;
        }
        if (out_written + 4 + nlen > out_cap) return;
        out_dst[out_written + 0] = static_cast<uint8_t>((nlen >> 24) & 0xFFu);
        out_dst[out_written + 1] = static_cast<uint8_t>((nlen >> 16) & 0xFFu);
        out_dst[out_written + 2] = static_cast<uint8_t>((nlen >> 8) & 0xFFu);
        out_dst[out_written + 3] = static_cast<uint8_t>(nlen & 0xFFu);
        memcpy(out_dst + out_written + 4, nal, nlen);
        out_written += 4 + nlen;
      };

      if (has_sc) {
        parse_annexb(payload, plen, emit_nal);
      } else {
        emit_nal(payload, plen);
      }
    }
    AMediaCodec_releaseOutputBuffer(s->codec, static_cast<size_t>(out_idx), false);

    if (out_written > 0) {
      if (s->sps.empty() || s->pps.empty() || (s->is_hevc && s->vps.empty())) {
        AMediaFormat* ofmt = AMediaCodec_getOutputFormat(s->codec);
        harvest_csd_from_format(s, ofmt);
        if (ofmt) AMediaFormat_delete(ofmt);
      }
      if (s->sps.empty() || s->pps.empty() || (s->is_hevc && s->vps.empty())) {
        return -15;
      }
      hdr->vps_len = static_cast<uint16_t>(s->vps.size());
      hdr->sps_len = static_cast<uint16_t>(s->sps.size());
      hdr->pps_len = static_cast<uint16_t>(s->pps.size());
      if (!s->vps.empty()) memcpy(hdr->vps, s->vps.data(), s->vps.size());
      memcpy(hdr->sps, s->sps.data(), s->sps.size());
      memcpy(hdr->pps, s->pps.data(), s->pps.size());
      hdr->resp_out_len = static_cast<uint32_t>(out_written);
      hdr->resp_flags = is_sync ? 1u : 0u;
      return 0;
    }
  }
  return -16;
}

void* session_worker(void* arg) {
  auto* s = static_cast<VencSession*>(arg);
  auto* hdr = static_cast<IdroidVencShmHeader*>(s->shm_base);
  uint64_t last_seq = 0;

  while (true) {
    pollfd pfds[2] = {
        {s->req_efd, POLLIN, 0},
        {s->sock_fd, POLLRDHUP | POLLHUP | POLLERR, 0},
    };
    int pr;
    do {
      pr = poll(pfds, 2, -1);
    } while (pr < 0 && errno == EINTR);
    if (pr <= 0) break;

    if (pfds[0].revents & POLLIN) {
      uint64_t cnt = 0;
      while (read(s->req_efd, &cnt, sizeof(cnt)) == sizeof(cnt)) {}
    }
    if (hdr->closing.load(std::memory_order_acquire) != 0) {
      break;
    }
    const uint64_t wseq = hdr->write_seq.load(std::memory_order_acquire);
    if (wseq != last_seq) {
      last_seq = wseq;
      hdr->resp_status = encode_one_frame(s, hdr);
      hdr->done_seq.store(wseq, std::memory_order_release);
      uint64_t one = 1;
      (void)write(s->done_efd, &one, sizeof(one));
    }
    if (pfds[1].revents & (POLLRDHUP | POLLHUP | POLLERR | POLLNVAL)) {
      break;
    }
  }

  LOGI("closing native AMediaCodec session (%s %dx%d)",
       s->is_hevc ? "HEVC" : "H.264", s->width, s->height);
  if (s->codec) {
    AMediaCodec_stop(s->codec);
    AMediaCodec_delete(s->codec);
  }
  if (s->shm_base) munmap(s->shm_base, s->shm_bytes);
  if (s->req_efd >= 0) close(s->req_efd);
  if (s->done_efd >= 0) close(s->done_efd);
  if (s->sock_fd >= 0) close(s->sock_fd);
  delete s;
  return nullptr;
}

void handle_new_client(int cfd) {
  ucred peer{};
  socklen_t plen = sizeof(peer);
  if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &peer, &plen) != 0 || peer.uid != getuid()) {
    close(cfd);
    return;
  }
  IdroidVencHello hello{};
  ssize_t nr;
  do {
    nr = recv(cfd, &hello, sizeof(hello), 0);
  } while (nr < 0 && errno == EINTR);
  if (nr != sizeof(hello) || hello.magic != IDROID_VENC_HELLO_MAGIC) {
    send_reply(cfd, -1, 0, nullptr);
    close(cfd);
    return;
  }

  const uint32_t w = hello.width & ~1u;
  const uint32_t h = hello.height & ~1u;
  if (w < 64 || h < 64 || w > 4096 || h > 4096) {
    send_reply(cfd, -2, 0, nullptr);
    close(cfd);
    return;
  }

  bool is_hevc = false;
  if (hello.codec_fourcc == IDROID_CODEC_HVC1 || hello.codec_fourcc == IDROID_CODEC_HEV1) {
    is_hevc = true;
  } else if (hello.codec_fourcc == IDROID_CODEC_AVC1 || hello.codec_fourcc == IDROID_CODEC_FTVC) {
    is_hevc = false;
  } else {
    send_reply(cfd, -3, 0, nullptr);
    close(cfd);
    return;
  }

  uint32_t fps = (hello.fps > 0 && hello.fps <= 120) ? hello.fps : 60;
  uint32_t def_br = std::max(6000000u, w * h * 5u);
  uint32_t br = (hello.bitrate >= 500000u && hello.bitrate <= 80000000u) ? hello.bitrate : def_br;

  int32_t color_fmt = kColorYUV420SemiPlanar;
  int32_t in_stride = static_cast<int32_t>(w);
  int32_t in_slice_h = static_cast<int32_t>(h);
  AMediaCodec* codec = configure_encoder(is_hevc, static_cast<int32_t>(w), static_cast<int32_t>(h),
                                         static_cast<int32_t>(fps), static_cast<int32_t>(br),
                                         &color_fmt, &in_stride, &in_slice_h);
  if (!codec) {
    LOGW("AMediaCodec configure failed for %s %ux%u@%u", is_hevc ? "HEVC" : "H.264", w, h, fps);
    send_reply(cfd, -4, 0, nullptr);
    close(cfd);
    return;
  }

  const uint32_t hdr_aligned = (static_cast<uint32_t>(sizeof(IdroidVencShmHeader)) + 63u) & ~63u;
  const uint32_t frame_bytes = w * h * 3u / 2u;
  const uint32_t slot_aligned = (frame_bytes + 63u) & ~63u;
  const uint32_t out_offset = hdr_aligned + IDROID_VENC_NUM_SLOTS * slot_aligned;
  const uint32_t total_bytes = out_offset + IDROID_VENC_MAX_OUT;

  int mfd = static_cast<int>(syscall(__NR_memfd_create, "idroid_venc", MFD_CLOEXEC));
  int req_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  int done_efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  void* map = MAP_FAILED;
  if (mfd >= 0 && ftruncate(mfd, total_bytes) == 0) {
    map = mmap(nullptr, total_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
  }
  if (mfd < 0 || req_efd < 0 || done_efd < 0 || map == MAP_FAILED) {
    if (map != MAP_FAILED) munmap(map, total_bytes);
    if (mfd >= 0) close(mfd);
    if (req_efd >= 0) close(req_efd);
    if (done_efd >= 0) close(done_efd);
    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    send_reply(cfd, -5, 0, nullptr);
    close(cfd);
    return;
  }

  memset(map, 0, hdr_aligned);
  auto* hdr = static_cast<IdroidVencShmHeader*>(map);
  hdr->magic = IDROID_VENC_SHM_MAGIC;
  hdr->version = IDROID_VENC_SHM_VERSION;
  hdr->width = w;
  hdr->height = h;
  hdr->frame_bytes = frame_bytes;
  hdr->codec_fourcc = hello.codec_fourcc;
  hdr->total_bytes = total_bytes;
  for (uint32_t i = 0; i < IDROID_VENC_NUM_SLOTS; ++i) {
    hdr->slot_offsets[i] = hdr_aligned + i * slot_aligned;
  }
  hdr->out_offset = out_offset;
  hdr->out_capacity = IDROID_VENC_MAX_OUT;

  const int send_fds[3] = {mfd, req_efd, done_efd};
  send_reply(cfd, 0, total_bytes, send_fds);
  close(mfd);  // mapped in our address space and duplicated into peer via SCM_RIGHTS

  auto* sess = new VencSession();
  sess->sock_fd = cfd;
  sess->req_efd = req_efd;
  sess->done_efd = done_efd;
  sess->shm_base = map;
  sess->shm_bytes = total_bytes;
  sess->codec = codec;
  sess->is_hevc = is_hevc;
  sess->color_fmt = color_fmt;
  sess->width = static_cast<int32_t>(w);
  sess->height = static_cast<int32_t>(h);
  sess->in_stride = in_stride;
  sess->in_slice_height = in_slice_h;
  sess->cur_bitrate = br;

  LOGI("opened native AMediaCodec SHM session: %s %ux%u@%ufps br=%u fmt=%d stride=%d sliceH=%d shm=%u KiB",
       is_hevc ? "HEVC" : "H.264", w, h, fps, br, color_fmt, in_stride, in_slice_h, total_bytes / 1024u);

  pthread_t th{};
  pthread_attr_t attr{};
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  if (pthread_create(&th, &attr, session_worker, sess) != 0) {
    pthread_attr_destroy(&attr);
    AMediaCodec_stop(codec);
    AMediaCodec_delete(codec);
    munmap(map, total_bytes);
    close(req_efd);
    close(done_efd);
    close(cfd);
    delete sess;
    return;
  }
  pthread_attr_destroy(&attr);
}

void* venc_accept_main(void* /*arg*/) {
  while (true) {
    pollfd pfds[2] = {
        {g_venc_listen_fd, POLLIN, 0},
        {g_venc_stop_efd, POLLIN, 0},
    };
    int pr;
    do {
      pr = poll(pfds, 2, -1);
    } while (pr < 0 && errno == EINTR);
    if (pr <= 0) break;
    if (pfds[1].revents & POLLIN) break;
    if (pfds[0].revents & POLLIN) {
      while (true) {
        int cfd = accept4(g_venc_listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) break;
        handle_new_client(cfd);
      }
    }
  }
  return nullptr;
}

}  // namespace

extern "C" JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_HostVideoEncoder_nativeStart(JNIEnv* /*env*/, jclass /*cls*/) {
  pthread_mutex_lock(&g_venc_mtx);
  if (g_venc_running) {
    pthread_mutex_unlock(&g_venc_mtx);
    return JNI_TRUE;
  }

  int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (ls < 0) {
    pthread_mutex_unlock(&g_venc_mtx);
    return JNI_FALSE;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  addr.sun_path[0] = '\0';
  constexpr size_t kNameLen = sizeof(IDROID_VENC_SOCK_NAME) - 1;
  memcpy(addr.sun_path + 1, IDROID_VENC_SOCK_NAME, kNameLen);
  socklen_t alen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + kNameLen);
  if (bind(ls, reinterpret_cast<sockaddr*>(&addr), alen) != 0 || listen(ls, 8) != 0) {
    LOGW("cannot bind @%s: errno=%d", IDROID_VENC_SOCK_NAME, errno);
    close(ls);
    pthread_mutex_unlock(&g_venc_mtx);
    return JNI_FALSE;
  }

  int efd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (efd < 0) {
    close(ls);
    pthread_mutex_unlock(&g_venc_mtx);
    return JNI_FALSE;
  }

  g_venc_listen_fd = ls;
  g_venc_stop_efd = efd;
  g_venc_running = true;
  if (pthread_create(&g_venc_thread, nullptr, venc_accept_main, nullptr) != 0) {
    g_venc_running = false;
    close(efd);
    close(ls);
    g_venc_listen_fd = g_venc_stop_efd = -1;
    pthread_mutex_unlock(&g_venc_mtx);
    return JNI_FALSE;
  }
  LOGI("native AMediaCodec SHM server listening on @%s (H.264 + HEVC)", IDROID_VENC_SOCK_NAME);
  pthread_mutex_unlock(&g_venc_mtx);
  return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_dev_idroid_panel_HostVideoEncoder_nativeStop(JNIEnv* /*env*/, jclass /*cls*/) {
  pthread_t th{};
  bool had = false;
  pthread_mutex_lock(&g_venc_mtx);
  if (g_venc_running) {
    g_venc_running = false;
    th = g_venc_thread;
    had = true;
    uint64_t one = 1;
    if (g_venc_stop_efd >= 0) (void)write(g_venc_stop_efd, &one, sizeof(one));
  }
  pthread_mutex_unlock(&g_venc_mtx);
  if (had) pthread_join(th, nullptr);

  pthread_mutex_lock(&g_venc_mtx);
  if (g_venc_stop_efd >= 0) { close(g_venc_stop_efd); g_venc_stop_efd = -1; }
  if (g_venc_listen_fd >= 0) { close(g_venc_listen_fd); g_venc_listen_fd = -1; }
  pthread_mutex_unlock(&g_venc_mtx);
}
