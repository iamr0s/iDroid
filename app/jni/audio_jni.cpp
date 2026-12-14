// SPDX-License-Identifier: GPL-3.0-or-later

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include <aaudio/AAudio.h>
#include <android/log.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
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
#include <time.h>
#include <unistd.h>

#include <atomic>
#include <vector>

#include "../../kernel/audio_shm.h"

#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "iDroidAudio", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "iDroidAudio", __VA_ARGS__)

#ifndef MFD_CLOEXEC
#define MFD_CLOEXEC 0x0001U
#endif

namespace {

constexpr int32_t kAudioRate = 48000;
constexpr int32_t kAudioChannels = 2;
constexpr size_t kFrameBytes = 4;  // stereo 16-bit PCM
constexpr int64_t kSpkIdleCloseNs = 4000000000LL;  // close AAudio track after 4s of silence
constexpr int64_t kSpkCbStallNs = 250000000LL;     // reopen if callback stalls > 250ms
constexpr uint64_t kMaxLatencyBytes = 17280;       // ~90 ms @ 48kHz stereo 16-bit

pthread_mutex_t g_ctrl_mtx = PTHREAD_MUTEX_INITIALIZER;
bool g_running = false;
pthread_t g_ctrl_thread{};
uint32_t g_epoch_seq = 0;

int g_memfd = -1;
IdroidAudioShm* g_shm = nullptr;
int g_listen_fd = -1;
int g_ctrl_efd = -1;
int g_spk_wake_efd = -1;
std::vector<int> g_client_fds;

AAudioStream* g_spk_stream = nullptr;
AAudioStream* g_mic_stream = nullptr;
int32_t g_mic_hw_channels = 2;

std::atomic<bool> g_mic_allowed{false};
std::atomic<bool> g_spk_enabled{true};
std::atomic<bool> g_want_mic_open{false};
std::atomic<bool> g_mic_is_open{false};
std::atomic<bool> g_spk_reopen{false};
std::atomic<bool> g_spk_idle_close{false};
std::atomic<bool> g_mic_reopen{false};

// Speaker dry/prefill state (accessed on AAudio output callback thread; reset before openStream)
std::atomic<bool> g_spk_primed{false};
std::atomic<uint64_t> g_last_mic_token{0};
std::atomic<int64_t> g_last_mic_change_ns{0};

int64_t now_mono_ns() {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

void wake_ctrl() {
  int efd = g_ctrl_efd;
  if (efd >= 0) {
    uint64_t one = 1;
    (void)write(efd, &one, sizeof(one));
  }
}

void eval_mic_demand(IdroidAudioShm* shm, int64_t now) {
  if (!shm) return;
  const uint64_t mic_tok = shm->mic_active_until_ns.load(std::memory_order_acquire);
  bool want_mic = false;
  if (mic_tok != 0) {
    uint64_t prev_tok = g_last_mic_token.load(std::memory_order_relaxed);
    if (mic_tok != prev_tok) {
      g_last_mic_token.store(mic_tok, std::memory_order_relaxed);
      g_last_mic_change_ns.store(now, std::memory_order_relaxed);
    }
    const int64_t changed_at = g_last_mic_change_ns.load(std::memory_order_relaxed);
    if (g_mic_allowed.load(std::memory_order_relaxed) && (now - changed_at) < 3000000000LL) {
      want_mic = true;
    }
  } else {
    g_last_mic_token.store(0, std::memory_order_relaxed);
  }
  if (want_mic != g_want_mic_open.load(std::memory_order_relaxed)) {
    g_want_mic_open.store(want_mic, std::memory_order_release);
    if (want_mic != g_mic_is_open.load(std::memory_order_acquire)) {
      wake_ctrl();
    }
  }
}

aaudio_data_callback_result_t spk_data_cb(AAudioStream* /*stream*/, void* /*userData*/,
                                          void* audioData, int32_t numFrames) {
  if (numFrames <= 0 || !audioData) return AAUDIO_CALLBACK_RESULT_CONTINUE;
  const size_t want_bytes = static_cast<size_t>(numFrames) * kFrameBytes;
  uint8_t* dst = static_cast<uint8_t*>(audioData);
  IdroidAudioShm* shm = g_shm;
  if (!shm) {
    memset(dst, 0, want_bytes);
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
  }

  const int64_t now = now_mono_ns();
  shm->spk_last_cb_ns.store(now, std::memory_order_release);
  eval_mic_demand(shm, now);

  if (!g_spk_enabled.load(std::memory_order_relaxed)) {
    const uint64_t w = shm->spk_write_pos.load(std::memory_order_acquire);
    shm->spk_read_pos.store(w, std::memory_order_release);
    g_spk_primed.store(false, std::memory_order_relaxed);
    memset(dst, 0, want_bytes);
    g_spk_idle_close.store(true, std::memory_order_release);
    wake_ctrl();
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
  }

  const uint64_t w = shm->spk_write_pos.load(std::memory_order_acquire);
  uint64_t r = shm->spk_read_pos.load(std::memory_order_relaxed);
  if (w < r) r = w;
  uint64_t avail = w - r;

  if (avail == 0) {
    const int64_t last_sig = shm->spk_last_signal_ns.load(std::memory_order_acquire);
    if (last_sig == 0 || (now - last_sig) > kSpkIdleCloseNs) {
      if (!g_spk_idle_close.exchange(true, std::memory_order_acq_rel)) {
        wake_ctrl();
      }
    }
  }

  // Cushion 20 ms (3840 bytes @ 48kHz stereo 16-bit) when starting from dry so guest 10 ms
  // mixer bursts never cause an immediate AAudio callback underrun.
  constexpr uint64_t kPrimeBytes = 3840;
  if (!g_spk_primed.load(std::memory_order_relaxed)) {
    if (avail < kPrimeBytes) {
      memset(dst, 0, want_bytes);
      return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    g_spk_primed.store(true, std::memory_order_relaxed);
  }

  // Cap maximum buffered speaker latency to ~90 ms (17280 bytes).
  if (avail > kMaxLatencyBytes) {
    r = (w - (kMaxLatencyBytes / 2)) & ~3ULL;
    avail = w - r;
  }

  const size_t take = (avail >= want_bytes) ? want_bytes : static_cast<size_t>(avail & ~3ULL);
  if (take > 0) {
    const size_t idx = static_cast<size_t>(r & IDROID_AUDIO_RING_MASK);
    const size_t first = IDROID_AUDIO_RING_BYTES - idx;
    if (first >= take) {
      memcpy(dst, shm->spk_ring + idx, take);
    } else {
      memcpy(dst, shm->spk_ring + idx, first);
      memcpy(dst + first, shm->spk_ring, take - first);
    }
    shm->spk_read_pos.store(r + take, std::memory_order_release);
  }
  if (take < want_bytes) {
    memset(dst + take, 0, want_bytes - take);
    if (take == 0) g_spk_primed.store(false, std::memory_order_relaxed);
  }
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void spk_error_cb(AAudioStream* /*stream*/, void* /*userData*/, aaudio_result_t error) {
  LOGW("AAudio speaker stream disconnected/error (%d), scheduling reopen", static_cast<int>(error));
  g_spk_reopen.store(true, std::memory_order_release);
  wake_ctrl();
}

aaudio_data_callback_result_t mic_data_cb(AAudioStream* /*stream*/, void* /*userData*/,
                                          void* audioData, int32_t numFrames) {
  if (numFrames <= 0 || !audioData) return AAUDIO_CALLBACK_RESULT_CONTINUE;
  IdroidAudioShm* shm = g_shm;
  if (!shm) return AAUDIO_CALLBACK_RESULT_CONTINUE;

  const int64_t now = now_mono_ns();
  eval_mic_demand(shm, now);
  if (!g_mic_allowed.load(std::memory_order_relaxed) || !g_want_mic_open.load(std::memory_order_relaxed)) {
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
  }

  const size_t out_bytes = static_cast<size_t>(numFrames) * kFrameBytes;
  if (out_bytes > IDROID_AUDIO_RING_BYTES / 2) return AAUDIO_CALLBACK_RESULT_CONTINUE;

  uint64_t w = shm->mic_write_pos.load(std::memory_order_relaxed);
  if (g_mic_hw_channels == 2) {
    const uint8_t* src = static_cast<const uint8_t*>(audioData);
    const size_t idx = static_cast<size_t>(w & IDROID_AUDIO_RING_MASK);
    const size_t first = IDROID_AUDIO_RING_BYTES - idx;
    if (first >= out_bytes) {
      memcpy(shm->mic_ring + idx, src, out_bytes);
    } else {
      memcpy(shm->mic_ring + idx, src, first);
      memcpy(shm->mic_ring, src + first, out_bytes - first);
    }
  } else {
    const int16_t* src = static_cast<const int16_t*>(audioData);
    for (int32_t i = 0; i < numFrames; ++i) {
      const int16_t s = src[i];
      const int16_t pair[2] = {s, s};
      const size_t idx = static_cast<size_t>((w + static_cast<size_t>(i) * 4u) & IDROID_AUDIO_RING_MASK);
      memcpy(shm->mic_ring + idx, pair, 4);
    }
  }
  shm->mic_write_pos.store(w + out_bytes, std::memory_order_release);
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void mic_error_cb(AAudioStream* /*stream*/, void* /*userData*/, aaudio_result_t error) {
  LOGW("AAudio microphone stream disconnected/error (%d), scheduling reopen", static_cast<int>(error));
  g_mic_reopen.store(true, std::memory_order_release);
  wake_ctrl();
}

void close_spk_stream_locked(const char* reason) {
  if (g_shm) {
    g_shm->spk_stream_open.store(0, std::memory_order_release);
  }
  if (g_spk_stream) {
    AAudioStream_requestStop(g_spk_stream);
    AAudioStream_close(g_spk_stream);
    g_spk_stream = nullptr;
    LOGI("AAudio speaker closed (%s)", reason ? reason : "stop");
  }
  g_spk_idle_close.store(false, std::memory_order_release);
}

bool open_spk_stream_locked() {
  close_spk_stream_locked("reopen");
  if (g_shm) {
    const uint64_t w = g_shm->spk_write_pos.load(std::memory_order_acquire);
    const uint64_t r = g_shm->spk_read_pos.load(std::memory_order_relaxed);
    if (w > r && (w - r) > kMaxLatencyBytes) {
      g_shm->spk_read_pos.store((w - (kMaxLatencyBytes / 2)) & ~3ULL, std::memory_order_release);
    }
    g_shm->spk_need_reopen.store(0, std::memory_order_release);
    g_shm->spk_last_cb_ns.store(now_mono_ns(), std::memory_order_release);
  }
  g_spk_primed.store(false, std::memory_order_release);
  g_spk_idle_close.store(false, std::memory_order_release);

  const aaudio_performance_mode_t kPerfModes[2] = {
      AAUDIO_PERFORMANCE_MODE_LOW_LATENCY,
      AAUDIO_PERFORMANCE_MODE_NONE,
  };
  for (aaudio_performance_mode_t perf : kPerfModes) {
    AAudioStreamBuilder* b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK || !b) return false;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_OUTPUT);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(b, perf);
    AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_MEDIA);
    AAudioStreamBuilder_setContentType(b, AAUDIO_CONTENT_TYPE_MUSIC);
    AAudioStreamBuilder_setSampleRate(b, kAudioRate);
    AAudioStreamBuilder_setChannelCount(b, kAudioChannels);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setDataCallback(b, spk_data_cb, nullptr);
    AAudioStreamBuilder_setErrorCallback(b, spk_error_cb, nullptr);

    AAudioStream* s = nullptr;
    aaudio_result_t rc = AAudioStreamBuilder_openStream(b, &s);
    AAudioStreamBuilder_delete(b);
    if (rc != AAUDIO_OK || !s) {
      LOGW("AAudio speaker openStream(perf=%d) failed: %d", static_cast<int>(perf), static_cast<int>(rc));
      continue;
    }
    rc = AAudioStream_requestStart(s);
    if (rc != AAUDIO_OK) {
      LOGW("AAudio speaker requestStart(perf=%d) failed: %d", static_cast<int>(perf), static_cast<int>(rc));
      AAudioStream_close(s);
      continue;
    }
    g_spk_stream = s;
    g_spk_reopen.store(false, std::memory_order_release);
    if (g_shm) {
      g_shm->spk_rate.store(kAudioRate, std::memory_order_relaxed);
      g_shm->spk_channels.store(kAudioChannels, std::memory_order_relaxed);
      g_shm->spk_bits.store(16, std::memory_order_relaxed);
      g_shm->spk_last_cb_ns.store(now_mono_ns(), std::memory_order_release);
      g_shm->spk_stream_open.store(1, std::memory_order_release);
    }
    LOGI("AAudio speaker active: rate=%d ch=%d burst=%d perf=%d",
         AAudioStream_getSampleRate(s), AAudioStream_getChannelCount(s),
         AAudioStream_getFramesPerBurst(s), AAudioStream_getPerformanceMode(s));
    return true;
  }
  return false;
}

void close_mic_stream_locked() {
  if (g_mic_stream) {
    AAudioStream_requestStop(g_mic_stream);
    AAudioStream_close(g_mic_stream);
    g_mic_stream = nullptr;
    LOGI("AAudio microphone closed (idle)");
  }
  g_mic_is_open.store(false, std::memory_order_release);
  if (g_shm) g_shm->mic_host_ready.store(0, std::memory_order_release);
}

bool open_mic_stream_locked() {
  close_mic_stream_locked();
  if (!g_mic_allowed.load(std::memory_order_acquire)) return false;

  const int32_t kChCandidates[2] = {2, 1};
  for (int32_t req_ch : kChCandidates) {
    AAudioStreamBuilder* b = nullptr;
    if (AAudio_createStreamBuilder(&b) != AAUDIO_OK || !b) return false;
    AAudioStreamBuilder_setDirection(b, AAUDIO_DIRECTION_INPUT);
    AAudioStreamBuilder_setSharingMode(b, AAUDIO_SHARING_MODE_SHARED);
    AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    AAudioStreamBuilder_setInputPreset(b, AAUDIO_INPUT_PRESET_VOICE_RECOGNITION);
    AAudioStreamBuilder_setSampleRate(b, kAudioRate);
    AAudioStreamBuilder_setChannelCount(b, req_ch);
    AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_I16);
    AAudioStreamBuilder_setDataCallback(b, mic_data_cb, nullptr);
    AAudioStreamBuilder_setErrorCallback(b, mic_error_cb, nullptr);

    AAudioStream* s = nullptr;
    aaudio_result_t rc = AAudioStreamBuilder_openStream(b, &s);
    AAudioStreamBuilder_delete(b);
    if (rc != AAUDIO_OK || !s) continue;

    g_mic_hw_channels = AAudioStream_getChannelCount(s);
    if (g_mic_hw_channels != 1 && g_mic_hw_channels != 2) {
      AAudioStream_close(s);
      continue;
    }
    rc = AAudioStream_requestStart(s);
    if (rc != AAUDIO_OK) {
      AAudioStream_close(s);
      continue;
    }
    g_mic_stream = s;
    g_mic_reopen.store(false, std::memory_order_release);
    g_mic_is_open.store(true, std::memory_order_release);
    if (g_shm) {
      g_shm->mic_rate.store(kAudioRate, std::memory_order_relaxed);
      g_shm->mic_channels.store(kAudioChannels, std::memory_order_relaxed);
      g_shm->mic_host_ready.store(1, std::memory_order_release);
    }
    LOGI("AAudio microphone active: rate=%d hw_ch=%d burst=%d",
         AAudioStream_getSampleRate(s), g_mic_hw_channels, AAudioStream_getFramesPerBurst(s));
    return true;
  }
  LOGW("AAudio microphone openStream failed (permission or HAL unavailable)");
  return false;
}

void serve_shm_client_locked(int cfd) {
  ucred peer{};
  socklen_t plen = sizeof(peer);
  if (getsockopt(cfd, SOL_SOCKET, SO_PEERCRED, &peer, &plen) != 0 || peer.uid != getuid()) {
    close(cfd);
    return;
  }
  uint32_t tag = IDROID_AUDIO_SHM_MAGIC;
  iovec iov{&tag, sizeof(tag)};
  const int fds[2] = {g_memfd, g_spk_wake_efd};
  alignas(cmsghdr) char cbuf[CMSG_SPACE(sizeof(fds))] = {};
  msghdr msg{};
  msg.msg_iov = &iov;
  msg.msg_iovlen = 1;
  msg.msg_control = cbuf;
  msg.msg_controllen = sizeof(cbuf);
  cmsghdr* cm = CMSG_FIRSTHDR(&msg);
  cm->cmsg_level = SOL_SOCKET;
  cm->cmsg_type = SCM_RIGHTS;
  cm->cmsg_len = CMSG_LEN(sizeof(fds));
  memcpy(CMSG_DATA(cm), fds, sizeof(fds));

  ssize_t sent;
  do {
    sent = sendmsg(cfd, &msg, MSG_NOSIGNAL);
  } while (sent < 0 && errno == EINTR);
  if (sent != sizeof(tag)) {
    close(cfd);
    return;
  }
  fcntl(cfd, F_SETFL, fcntl(cfd, F_GETFL) | O_NONBLOCK);
  if (g_client_fds.size() >= 16) {
    close(g_client_fds.front());
    g_client_fds.erase(g_client_fds.begin());
  }
  g_client_fds.push_back(cfd);
  LOGI("served audio SHM memfd + wake_efd to ikernel pid=%d (active_peers=%zu)",
       static_cast<int>(peer.pid), g_client_fds.size());
}

void* ctrl_thread_main(void* /*arg*/) {
  std::vector<pollfd> pfds;
  while (true) {
    pfds.clear();
    pthread_mutex_lock(&g_ctrl_mtx);
    if (!g_running) {
      pthread_mutex_unlock(&g_ctrl_mtx);
      break;
    }
    pfds.push_back({g_listen_fd, POLLIN, 0});
    pfds.push_back({g_ctrl_efd, POLLIN, 0});
    pfds.push_back({g_spk_wake_efd, POLLIN, 0});
    for (int cfd : g_client_fds) {
      pfds.push_back({cfd, POLLIN, 0});
    }
    pthread_mutex_unlock(&g_ctrl_mtx);

    int pr;
    do {
      pr = poll(pfds.data(), static_cast<nfds_t>(pfds.size()), -1);
    } while (pr < 0 && errno == EINTR);
    if (pr < 0) break;

    if (pfds[1].revents & POLLIN) {
      uint64_t val = 0;
      while (read(g_ctrl_efd, &val, sizeof(val)) == sizeof(val)) {}
    }
    if (pfds[2].revents & POLLIN) {
      uint64_t val = 0;
      while (read(g_spk_wake_efd, &val, sizeof(val)) == sizeof(val)) {}
    }

    pthread_mutex_lock(&g_ctrl_mtx);
    if (!g_running) {
      pthread_mutex_unlock(&g_ctrl_mtx);
      break;
    }

    // Prune any disconnected ikernel peer sockets (event-driven via POLLHUP/EOF).
    for (size_t i = 3; i < pfds.size(); ++i) {
      if (pfds[i].revents & (POLLIN | POLLHUP | POLLERR)) {
        const int dead_fd = pfds[i].fd;
        for (auto it = g_client_fds.begin(); it != g_client_fds.end(); ++it) {
          if (*it == dead_fd) {
            close(dead_fd);
            g_client_fds.erase(it);
            break;
          }
        }
      }
    }

    if (pfds[0].revents & POLLIN) {
      while (true) {
        int cfd = accept4(g_listen_fd, nullptr, nullptr, SOCK_CLOEXEC);
        if (cfd < 0) break;
        serve_shm_client_locked(cfd);
      }
    }

    const int64_t now = now_mono_ns();
    if (g_shm) {
      eval_mic_demand(g_shm, now);
    }

    const bool spk_enabled = g_spk_enabled.load(std::memory_order_acquire);
    const int64_t last_sig = g_shm ? g_shm->spk_last_signal_ns.load(std::memory_order_acquire) : 0;
    const bool has_recent_signal = (last_sig > 0) && ((now - last_sig) <= kSpkIdleCloseNs);
    bool force_reopen = g_spk_reopen.exchange(false, std::memory_order_acq_rel);
    if (g_shm && g_shm->spk_need_reopen.exchange(0, std::memory_order_acq_rel) != 0) {
      force_reopen = true;
    }
    if (g_spk_stream && has_recent_signal) {
      const aaudio_stream_state_t st = AAudioStream_getState(g_spk_stream);
      const int64_t last_cb = g_shm ? g_shm->spk_last_cb_ns.load(std::memory_order_acquire) : 0;
      if ((st != AAUDIO_STREAM_STATE_STARTED && st != AAUDIO_STREAM_STATE_STARTING) ||
          (last_cb > 0 && (now - last_cb) > kSpkCbStallNs)) {
        LOGW("AAudio speaker stalled/paused (state=%d cb_age_ms=%lld), reopening",
             static_cast<int>(st),
             static_cast<long long>((now - last_cb) / 1000000LL));
        force_reopen = true;
      }
    }

    if (spk_enabled && has_recent_signal) {
      g_spk_idle_close.store(false, std::memory_order_release);
      if (!g_spk_stream || force_reopen) {
        open_spk_stream_locked();
      }
    } else if (g_spk_stream && (!spk_enabled || !has_recent_signal ||
                                g_spk_idle_close.exchange(false, std::memory_order_acq_rel))) {
      close_spk_stream_locked(!spk_enabled ? "disabled" : "idle");
    }

    const bool want_mic = g_want_mic_open.load(std::memory_order_acquire) &&
                          g_mic_allowed.load(std::memory_order_acquire);
    if (want_mic) {
      if (!g_mic_stream || g_mic_reopen.exchange(false, std::memory_order_acq_rel)) {
        open_mic_stream_locked();
      }
    } else if (g_mic_stream) {
      close_mic_stream_locked();
    }
    pthread_mutex_unlock(&g_ctrl_mtx);
  }

  pthread_mutex_lock(&g_ctrl_mtx);
  close_mic_stream_locked();
  close_spk_stream_locked("shutdown");
  for (int cfd : g_client_fds) close(cfd);
  g_client_fds.clear();
  pthread_mutex_unlock(&g_ctrl_mtx);
  return nullptr;
}

}  // namespace

extern "C" JNIEXPORT jboolean JNICALL
Java_dev_idroid_panel_AudioLink_nativeStart(JNIEnv* /*env*/, jclass /*cls*/) {
  pthread_mutex_lock(&g_ctrl_mtx);
  if (g_running) {
    g_spk_enabled.store(true, std::memory_order_release);
    wake_ctrl();
    pthread_mutex_unlock(&g_ctrl_mtx);
    return JNI_TRUE;
  }

  int mfd = static_cast<int>(syscall(__NR_memfd_create, "idroid_audio", MFD_CLOEXEC));
  if (mfd < 0 || ftruncate(mfd, sizeof(IdroidAudioShm)) != 0) {
    if (mfd >= 0) close(mfd);
    pthread_mutex_unlock(&g_ctrl_mtx);
    LOGW("memfd_create(idroid_audio) failed: errno=%d", errno);
    return JNI_FALSE;
  }
  void* map = mmap(nullptr, sizeof(IdroidAudioShm), PROT_READ | PROT_WRITE, MAP_SHARED, mfd, 0);
  if (map == MAP_FAILED) {
    close(mfd);
    pthread_mutex_unlock(&g_ctrl_mtx);
    return JNI_FALSE;
  }
  memset(map, 0, sizeof(IdroidAudioShm));
  auto* shm = static_cast<IdroidAudioShm*>(map);
  shm->magic = IDROID_AUDIO_SHM_MAGIC;
  shm->version = IDROID_AUDIO_SHM_VERSION;
  uint32_t epoch = ++g_epoch_seq;
  if (epoch == 0) epoch = ++g_epoch_seq;
  shm->host_epoch.store(epoch, std::memory_order_relaxed);
  shm->spk_rate.store(kAudioRate, std::memory_order_relaxed);
  shm->spk_channels.store(kAudioChannels, std::memory_order_relaxed);
  shm->spk_bits.store(16, std::memory_order_relaxed);
  shm->mic_rate.store(kAudioRate, std::memory_order_relaxed);
  shm->mic_channels.store(kAudioChannels, std::memory_order_relaxed);

  int ls = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (ls < 0) {
    munmap(map, sizeof(IdroidAudioShm));
    close(mfd);
    pthread_mutex_unlock(&g_ctrl_mtx);
    return JNI_FALSE;
  }
  sockaddr_un addr{};
  addr.sun_family = AF_UNIX;
  addr.sun_path[0] = '\0';
  constexpr size_t kNameLen = sizeof(IDROID_AUDIO_SOCK_NAME) - 1;
  memcpy(addr.sun_path + 1, IDROID_AUDIO_SOCK_NAME, kNameLen);
  socklen_t alen = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + kNameLen);
  if (bind(ls, reinterpret_cast<sockaddr*>(&addr), alen) != 0 || listen(ls, 8) != 0) {
    LOGW("cannot bind @%s: errno=%d", IDROID_AUDIO_SOCK_NAME, errno);
    close(ls);
    munmap(map, sizeof(IdroidAudioShm));
    close(mfd);
    pthread_mutex_unlock(&g_ctrl_mtx);
    return JNI_FALSE;
  }

  int cefd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  int wefd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (cefd < 0 || wefd < 0) {
    if (cefd >= 0) close(cefd);
    if (wefd >= 0) close(wefd);
    close(ls);
    munmap(map, sizeof(IdroidAudioShm));
    close(mfd);
    pthread_mutex_unlock(&g_ctrl_mtx);
    return JNI_FALSE;
  }

  g_memfd = mfd;
  g_shm = shm;
  g_listen_fd = ls;
  g_ctrl_efd = cefd;
  g_spk_wake_efd = wefd;
  g_spk_enabled.store(true, std::memory_order_release);
  g_running = true;

  if (pthread_create(&g_ctrl_thread, nullptr, ctrl_thread_main, nullptr) != 0) {
    g_running = false;
    close(wefd);
    close(cefd);
    close(ls);
    munmap(map, sizeof(IdroidAudioShm));
    close(mfd);
    g_spk_wake_efd = g_ctrl_efd = g_listen_fd = g_memfd = -1;
    g_shm = nullptr;
    pthread_mutex_unlock(&g_ctrl_mtx);
    return JNI_FALSE;
  }
  LOGI("native AAudio SHM server listening on @%s (%zu KiB dual ring, on-demand eventfd)",
       IDROID_AUDIO_SOCK_NAME, static_cast<size_t>(IDROID_AUDIO_RING_BYTES / 1024));
  pthread_mutex_unlock(&g_ctrl_mtx);
  return JNI_TRUE;
}

extern "C" JNIEXPORT void JNICALL
Java_dev_idroid_panel_AudioLink_nativeOnForeground(JNIEnv* /*env*/, jclass /*cls*/) {
  g_spk_enabled.store(true, std::memory_order_release);
  wake_ctrl();
}

extern "C" JNIEXPORT void JNICALL
Java_dev_idroid_panel_AudioLink_nativeSetSpeakerEnabled(JNIEnv* /*env*/, jclass /*cls*/, jboolean enabled) {
  g_spk_enabled.store(enabled == JNI_TRUE, std::memory_order_release);
  wake_ctrl();
}

extern "C" JNIEXPORT void JNICALL
Java_dev_idroid_panel_AudioLink_nativeSetMicAllowed(JNIEnv* /*env*/, jclass /*cls*/, jboolean allowed) {
  g_mic_allowed.store(allowed == JNI_TRUE, std::memory_order_release);
  wake_ctrl();
}

extern "C" JNIEXPORT void JNICALL
Java_dev_idroid_panel_AudioLink_nativeStop(JNIEnv* /*env*/, jclass /*cls*/) {
  pthread_t th{};
  bool had = false;
  pthread_mutex_lock(&g_ctrl_mtx);
  if (g_running) {
    g_running = false;
    th = g_ctrl_thread;
    had = true;
    wake_ctrl();
  }
  pthread_mutex_unlock(&g_ctrl_mtx);
  if (had) pthread_join(th, nullptr);

  pthread_mutex_lock(&g_ctrl_mtx);
  if (g_spk_wake_efd >= 0) { close(g_spk_wake_efd); g_spk_wake_efd = -1; }
  if (g_ctrl_efd >= 0) { close(g_ctrl_efd); g_ctrl_efd = -1; }
  if (g_listen_fd >= 0) { close(g_listen_fd); g_listen_fd = -1; }
  if (g_shm) { munmap(g_shm, sizeof(IdroidAudioShm)); g_shm = nullptr; }
  if (g_memfd >= 0) { close(g_memfd); g_memfd = -1; }
  pthread_mutex_unlock(&g_ctrl_mtx);
}
