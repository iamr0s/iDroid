// SPDX-License-Identifier: GPL-3.0-or-later

// Guest VideoToolbox H.264 hardware encoder bridge (/usr/libexec/idroid-vt.dylib, arm64e).
// Injected strictly into airplayd / videocodecd via DYLD_INSERT_LIBRARIES and installs 4-byte
// inline prologue trampolines (via ikernel __mac_syscall("iDroidVT", 1)) directly onto
// VideoToolbox.framework inside dyld_shared_cache_arm64e so intra-cache direct `bl` calls from
// MediaToolbox (FigVirtualDisplayProcessor) are 100% intercepted and offloaded to Android Host
// MediaCodec (HostVideoEncoder.java on 127.0.0.1:27049).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "../../kernel/venc_shm.h"

typedef long ssize_t;
typedef unsigned long CFTypeID_;
typedef struct { long __sig; char __opaque[56]; } pthread_mutex_t;

struct in_addr { uint32_t s_addr; };
struct sockaddr { uint8_t sa_len; uint8_t sa_family; char sa_data[14]; };
struct sockaddr_in {
  uint8_t sin_len;
  uint8_t sin_family;
  uint16_t sin_port;
  struct in_addr sin_addr;
  char sin_zero[8];
};

#define AF_INET 2
#define SOCK_STREAM 1
#define IPPROTO_TCP 6
#define TCP_NODELAY 1
#define SOL_SOCKET_DARWIN 0xffff
#define SO_NOSIGPIPE_DARWIN 0x1022
#define SO_SNDTIMEO_DARWIN 0x1005
#define SO_RCVTIMEO_DARWIN 0x1006
#define RTLD_LAZY 0x1
#define RTLD_DEFAULT ((void*)-2)

int close(int);
ssize_t write(int, const void*, size_t);
int snprintf(char*, size_t, const char*, ...);
size_t strlen(const char*);
int socket(int, int, int);
int connect(int, const struct sockaddr*, uint32_t);
ssize_t send(int, const void*, size_t, int);
ssize_t recv(int, void*, size_t, int);
int setsockopt(int, int, int, const void*, uint32_t);
int shutdown(int, int);

void* malloc(size_t);
void* realloc(void*, size_t);
void free(void*);
void* memcpy(void*, const void*, size_t);
void* memset(void*, int, size_t);
int strcmp(const char*, const char*);

int pthread_mutex_init(pthread_mutex_t*, const void*);
int pthread_mutex_lock(pthread_mutex_t*);
int pthread_mutex_unlock(pthread_mutex_t*);

void* dlopen(const char*, int);
void* dlsym(void*, const char*);

typedef struct {
  int64_t value;
  int32_t timescale;
  uint32_t flags;
  int64_t epoch;
} CMTime_;

typedef struct {
  CMTime_ duration;
  CMTime_ presentationTimeStamp;
  CMTime_ decodeTimeStamp;
} CMSampleTimingInfo_;

typedef void (*VTCompressionOutputCallback_)(
    void* outputCallbackRefCon,
    void* sourceFrameRefCon,
    int32_t status,
    uint32_t infoFlags,
    void* sampleBuffer);

typedef void (^VTCompressionOutputHandler_)(
    int32_t status,
    uint32_t infoFlags,
    void* sampleBuffer);

typedef int32_t (*fn_VTCompressionSessionCreate_t)(
    void*, int32_t, int32_t, uint32_t, void*, void*, void*,
    VTCompressionOutputCallback_, void*, void**);
typedef int32_t (*fn_VTCompressionSessionCreateWithOptions_t)(
    void*, int32_t, int32_t, uint32_t, void*, void*, void*,
    VTCompressionOutputCallback_, void*, void*, void**);
typedef int32_t (*fn_VTCompressionSessionPrepareToEncodeFrames_t)(void*);
typedef void* (*fn_VTCompressionSessionGetPixelBufferPool_t)(void*);
typedef int32_t (*fn_VTCompressionSessionEncodeFrame_t)(
    void*, void*, CMTime_, CMTime_, void*, void*, uint32_t*);
typedef int32_t (*fn_VTCompressionSessionEncodeFrameWithOutputHandler_t)(
    void*, void*, CMTime_, CMTime_, void*, uint32_t*, VTCompressionOutputHandler_);
typedef int32_t (*fn_VTCompressionSessionCompleteFrames_t)(void*, CMTime_);
typedef void (*fn_VTCompressionSessionInvalidate_t)(void*);
typedef int32_t (*fn_VTSessionSetProperty_t)(void*, void*, void*);
typedef int32_t (*fn_VTSessionSetProperties_t)(void*, void*);
typedef int32_t (*fn_VTSessionSetBooleanProperty_t)(void*, void*, uint8_t);
typedef int32_t (*fn_VTSessionCopyProperty_t)(void*, void*, void*, void**);
typedef int32_t (*fn_VTSessionCopySupportedPropertyDictionary_t)(void*, void**);
typedef int32_t (*fn_VTSessionCopySerializableProperties_t)(void*, void*, void**);
typedef int32_t (*fn_VTPixelTransferSessionCreate_t)(void*, void**);
typedef void (*fn_VTPixelTransferSessionInvalidate_t)(void*);
typedef int32_t (*fn_VTPixelTransferSessionTransferImage_t)(void*, void*, void*);

// Original relocated VideoToolbox trampolines (fallback for non-H.264 codecs).
static fn_VTCompressionSessionCreate_t orig_VTCompressionSessionCreate = NULL;
static fn_VTCompressionSessionCreateWithOptions_t orig_VTCompressionSessionCreateWithOptions = NULL;
static fn_VTCompressionSessionPrepareToEncodeFrames_t orig_VTCompressionSessionPrepareToEncodeFrames = NULL;
static fn_VTCompressionSessionGetPixelBufferPool_t orig_VTCompressionSessionGetPixelBufferPool = NULL;
static fn_VTCompressionSessionEncodeFrame_t orig_VTCompressionSessionEncodeFrame = NULL;
static fn_VTCompressionSessionEncodeFrameWithOutputHandler_t orig_VTCompressionSessionEncodeFrameWithOutputHandler = NULL;
static fn_VTCompressionSessionCompleteFrames_t orig_VTCompressionSessionCompleteFrames = NULL;
static fn_VTCompressionSessionInvalidate_t orig_VTCompressionSessionInvalidate = NULL;
static fn_VTSessionSetProperty_t orig_VTCompressionSessionSetProperty = NULL;
static fn_VTSessionSetProperties_t orig_VTCompressionSessionSetProperties = NULL;
static fn_VTSessionCopyProperty_t orig_VTCompressionSessionCopyProperty = NULL;
static fn_VTSessionCopySupportedPropertyDictionary_t orig_VTCompressionSessionCopySupportedPropertyDictionary = NULL;
static fn_VTSessionCopySerializableProperties_t orig_VTCompressionSessionCopySerializableProperties = NULL;
static fn_VTSessionSetProperty_t orig_VTSessionSetProperty = NULL;
static fn_VTSessionSetProperties_t orig_VTSessionSetProperties = NULL;
static fn_VTSessionSetBooleanProperty_t orig_VTSessionSetBooleanProperty = NULL;
static fn_VTSessionCopyProperty_t orig_VTSessionCopyProperty = NULL;
static fn_VTSessionCopySupportedPropertyDictionary_t orig_VTSessionCopySupportedPropertyDictionary = NULL;
static fn_VTSessionCopySerializableProperties_t orig_VTSessionCopySerializableProperties = NULL;
static fn_VTPixelTransferSessionCreate_t orig_VTPixelTransferSessionCreate = NULL;
static fn_VTPixelTransferSessionInvalidate_t orig_VTPixelTransferSessionInvalidate = NULL;
static fn_VTPixelTransferSessionTransferImage_t orig_VTPixelTransferSessionTransferImage = NULL;

static long idroid_mac_syscall(const char* policy, int call, void* arg) {
  register uint64_t x0 __asm__("x0") = (uint64_t)policy;
  register uint64_t x1 __asm__("x1") = (uint64_t)(uint32_t)call;
  register uint64_t x2 __asm__("x2") = (uint64_t)arg;
  register uint64_t x16 __asm__("x16") = 381ULL;  // B___mac_syscall
  __asm__ volatile(
      "svc #0x80\n\t"
      "b.cc 1f\n\t"
      "mov x0, #-1\n\t"
      "1:\n\t"
      : "+r"(x0), "+r"(x1)
      : "r"(x2), "r"(x16)
      : "memory", "cc");
  return (long)x0;
}

static void vt_log(const char* msg) {
  if (!msg) return;
  (void)idroid_mac_syscall("iDroidVT", 2, (void*)msg);
  (void)write(2, msg, strlen(msg));
}

// Dynamic CoreFoundation / CoreVideo / IOSurface / CoreMedia pointers
static int g_syms_init = 0;
static int g_syms_ok = 0;
static pthread_mutex_t g_vt_lock = {0x32AAABA7L, {0}};

static const void* (*fn_CFRetain)(const void*) = NULL;
static void (*fn_CFRelease)(const void*) = NULL;
static CFTypeID_ (*fn_CFGetTypeID)(const void*) = NULL;
static CFTypeID_ (*fn_CFArrayGetTypeID)(void) = NULL;
static CFTypeID_ (*fn_CFNumberGetTypeID)(void) = NULL;
static int (*fn_CFBooleanGetValue)(const void*) = NULL;
static const void* (*fn_CFNumberCreate)(void*, long, const void*) = NULL;
static int (*fn_CFNumberGetValue)(const void*, long, void*) = NULL;
static void* (*fn_CFDictionaryCreateMutable)(void*, long, const void*, const void*) = NULL;
static const void* (*fn_CFDictionaryGetValue)(const void*, const void*) = NULL;
static void (*fn_CFDictionarySetValue)(void*, const void*, const void*) = NULL;
static long (*fn_CFDictionaryGetCount)(const void*) = NULL;
static void (*fn_CFDictionaryGetKeysAndValues)(const void*, const void**, const void**) = NULL;
static long (*fn_CFArrayGetCount)(const void*) = NULL;
static const void* (*fn_CFArrayGetValueAtIndex)(const void*, long) = NULL;
static int (*fn_CFEqual)(const void*, const void*) = NULL;

static const void* k_CFTypeDictKeyCallBacks = NULL;
static const void* k_CFTypeDictValueCallBacks = NULL;
static const void* k_CFBooleanTrue = NULL;
static const void* k_CFBooleanFalse = NULL;
static const void* k_ForceKeyFrameKey = NULL;
static const void* k_AvgBitRateKey = NULL;
static const void* k_DataRateLimitsKey = NULL;
static const void* k_NumPendingFramesKey = NULL;
static const void* k_UsingHwAccelKey = NULL;
static const void* k_AttachNotSync = NULL;
static const void* k_AttachDependsOnOthers = NULL;
static const void* k_CVPixelFormatKey = NULL;
static const void* k_CVWidthKey = NULL;
static const void* k_CVHeightKey = NULL;
static const void* k_CVIOSurfacePropsKey = NULL;
static const void* k_CVBytesPerRowAlignKey = NULL;
static const void* k_CVPlaneAlignKey = NULL;
static const void* k_CVExtRightKey = NULL;
static const void* k_CVExtBottomKey = NULL;

static uint32_t (*fn_CVPixelBufferGetPixelFormatType)(void*) = NULL;
static size_t (*fn_CVPixelBufferGetWidth)(void*) = NULL;
static size_t (*fn_CVPixelBufferGetHeight)(void*) = NULL;
static int32_t (*fn_CVPixelBufferLockBaseAddress)(void*, uint64_t) = NULL;
static int32_t (*fn_CVPixelBufferUnlockBaseAddress)(void*, uint64_t) = NULL;
static void* (*fn_CVPixelBufferGetBaseAddress)(void*) = NULL;
static size_t (*fn_CVPixelBufferGetBytesPerRow)(void*) = NULL;
static void* (*fn_CVPixelBufferGetBaseAddressOfPlane)(void*, size_t) = NULL;
static size_t (*fn_CVPixelBufferGetBytesPerRowOfPlane)(void*, size_t) = NULL;
static void* (*fn_CVPixelBufferGetIOSurface)(void*) = NULL;
static int32_t (*fn_CVPixelBufferPoolCreate)(void*, void*, void*, void**) = NULL;

static int32_t (*fn_IOSurfaceLock)(void*, uint32_t, uint32_t*) = NULL;
static int32_t (*fn_IOSurfaceUnlock)(void*, uint32_t, uint32_t*) = NULL;
static void* (*fn_IOSurfaceGetBaseAddress)(void*) = NULL;
static size_t (*fn_IOSurfaceGetBytesPerRow)(void*) = NULL;
static void* (*fn_IOSurfaceGetBaseAddressOfPlane)(void*, size_t) = NULL;
static size_t (*fn_IOSurfaceGetBytesPerRowOfPlane)(void*, size_t) = NULL;
static uint32_t (*fn_IOSurfaceGetPixelFormat)(void*) = NULL;

static int32_t (*fn_CMVideoFormatDescriptionCreateFromH264ParameterSets)(
    void*, size_t, const uint8_t* const*, const size_t*, int, void**) = NULL;
static int32_t (*fn_CMVideoFormatDescriptionCreateFromHEVCParameterSets)(
    void*, size_t, const uint8_t* const*, const size_t*, int, const void*, void**) = NULL;
static int32_t (*fn_CMBlockBufferCreateWithMemoryBlock)(
    void*, void*, size_t, void*, const void*, size_t, size_t, uint32_t, void**) = NULL;
static int32_t (*fn_CMBlockBufferReplaceDataBytes)(
    const void*, void*, size_t, size_t) = NULL;
static int32_t (*fn_CMSampleBufferCreateReady)(
    void*, void*, void*, long, long, const CMSampleTimingInfo_*, long, const size_t*, void**) = NULL;
static const void* (*fn_CMSampleBufferGetSampleAttachmentsArray)(void*, int) = NULL;

static const void* load_cf_const(void* handle, const char* sym) {
  const void** p = (const void**)dlsym(handle ? handle : RTLD_DEFAULT, sym);
  return p ? *p : NULL;
}

static int ensure_media_syms(void) {
  if (g_syms_init) return g_syms_ok;
  g_syms_init = 1;

  void* h_cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", RTLD_LAZY);
  void* h_cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY);
  void* h_io = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_LAZY);
  void* h_cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
  void* h_vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
  if (!h_cf || !h_cv || !h_cm) return 0;

  fn_CFRetain = (const void* (*)(const void*))dlsym(h_cf, "CFRetain");
  fn_CFRelease = (void (*)(const void*))dlsym(h_cf, "CFRelease");
  fn_CFGetTypeID = (CFTypeID_ (*)(const void*))dlsym(h_cf, "CFGetTypeID");
  fn_CFArrayGetTypeID = (CFTypeID_ (*)(void))dlsym(h_cf, "CFArrayGetTypeID");
  fn_CFNumberGetTypeID = (CFTypeID_ (*)(void))dlsym(h_cf, "CFNumberGetTypeID");
  fn_CFBooleanGetValue = (int (*)(const void*))dlsym(h_cf, "CFBooleanGetValue");
  fn_CFNumberCreate = (const void* (*)(void*, long, const void*))dlsym(h_cf, "CFNumberCreate");
  fn_CFNumberGetValue = (int (*)(const void*, long, void*))dlsym(h_cf, "CFNumberGetValue");
  fn_CFDictionaryCreateMutable = (void* (*)(void*, long, const void*, const void*))dlsym(h_cf, "CFDictionaryCreateMutable");
  fn_CFDictionaryGetValue = (const void* (*)(const void*, const void*))dlsym(h_cf, "CFDictionaryGetValue");
  fn_CFDictionarySetValue = (void (*)(void*, const void*, const void*))dlsym(h_cf, "CFDictionarySetValue");
  fn_CFDictionaryGetCount = (long (*)(const void*))dlsym(h_cf, "CFDictionaryGetCount");
  fn_CFDictionaryGetKeysAndValues = (void (*)(const void*, const void**, const void**))dlsym(h_cf, "CFDictionaryGetKeysAndValues");
  fn_CFArrayGetCount = (long (*)(const void*))dlsym(h_cf, "CFArrayGetCount");
  fn_CFArrayGetValueAtIndex = (const void* (*)(const void*, long))dlsym(h_cf, "CFArrayGetValueAtIndex");
  fn_CFEqual = (int (*)(const void*, const void*))dlsym(h_cf, "CFEqual");

  k_CFTypeDictKeyCallBacks = dlsym(h_cf, "kCFTypeDictionaryKeyCallBacks");
  k_CFTypeDictValueCallBacks = dlsym(h_cf, "kCFTypeDictionaryValueCallBacks");
  k_CFBooleanTrue = load_cf_const(h_cf, "kCFBooleanTrue");
  k_CFBooleanFalse = load_cf_const(h_cf, "kCFBooleanFalse");
  k_ForceKeyFrameKey = load_cf_const(h_vt, "kVTEncodeFrameOptionKey_ForceKeyFrame");
  k_AvgBitRateKey = load_cf_const(h_vt, "kVTCompressionPropertyKey_AverageBitRate");
  k_DataRateLimitsKey = load_cf_const(h_vt, "kVTCompressionPropertyKey_DataRateLimits");
  k_NumPendingFramesKey = load_cf_const(h_vt, "kVTCompressionPropertyKey_NumberOfPendingFrames");
  k_UsingHwAccelKey = load_cf_const(h_vt, "kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder");
  k_AttachNotSync = load_cf_const(h_cm, "kCMSampleAttachmentKey_NotSync");
  k_AttachDependsOnOthers = load_cf_const(h_cm, "kCMSampleAttachmentKey_DependsOnOthers");
  k_CVPixelFormatKey = load_cf_const(h_cv, "kCVPixelBufferPixelFormatTypeKey");
  k_CVWidthKey = load_cf_const(h_cv, "kCVPixelBufferWidthKey");
  k_CVHeightKey = load_cf_const(h_cv, "kCVPixelBufferHeightKey");
  k_CVIOSurfacePropsKey = load_cf_const(h_cv, "kCVPixelBufferIOSurfacePropertiesKey");
  k_CVBytesPerRowAlignKey = load_cf_const(h_cv, "kCVPixelBufferBytesPerRowAlignmentKey");
  k_CVPlaneAlignKey = load_cf_const(h_cv, "kCVPixelBufferPlaneAlignmentKey");
  k_CVExtRightKey = load_cf_const(h_cv, "kCVPixelBufferExtendedPixelsRightKey");
  k_CVExtBottomKey = load_cf_const(h_cv, "kCVPixelBufferExtendedPixelsBottomKey");

  fn_CVPixelBufferGetPixelFormatType = (uint32_t (*)(void*))dlsym(h_cv, "CVPixelBufferGetPixelFormatType");
  fn_CVPixelBufferGetWidth = (size_t (*)(void*))dlsym(h_cv, "CVPixelBufferGetWidth");
  fn_CVPixelBufferGetHeight = (size_t (*)(void*))dlsym(h_cv, "CVPixelBufferGetHeight");
  fn_CVPixelBufferLockBaseAddress = (int32_t (*)(void*, uint64_t))dlsym(h_cv, "CVPixelBufferLockBaseAddress");
  fn_CVPixelBufferUnlockBaseAddress = (int32_t (*)(void*, uint64_t))dlsym(h_cv, "CVPixelBufferUnlockBaseAddress");
  fn_CVPixelBufferGetBaseAddress = (void* (*)(void*))dlsym(h_cv, "CVPixelBufferGetBaseAddress");
  fn_CVPixelBufferGetBytesPerRow = (size_t (*)(void*))dlsym(h_cv, "CVPixelBufferGetBytesPerRow");
  fn_CVPixelBufferGetBaseAddressOfPlane = (void* (*)(void*, size_t))dlsym(h_cv, "CVPixelBufferGetBaseAddressOfPlane");
  fn_CVPixelBufferGetBytesPerRowOfPlane = (size_t (*)(void*, size_t))dlsym(h_cv, "CVPixelBufferGetBytesPerRowOfPlane");
  fn_CVPixelBufferGetIOSurface = (void* (*)(void*))dlsym(h_cv, "CVPixelBufferGetIOSurface");
  fn_CVPixelBufferPoolCreate = (int32_t (*)(void*, void*, void*, void**))dlsym(h_cv, "CVPixelBufferPoolCreate");

  if (h_io) {
    fn_IOSurfaceLock = (int32_t (*)(void*, uint32_t, uint32_t*))dlsym(h_io, "IOSurfaceLock");
    fn_IOSurfaceUnlock = (int32_t (*)(void*, uint32_t, uint32_t*))dlsym(h_io, "IOSurfaceUnlock");
    fn_IOSurfaceGetBaseAddress = (void* (*)(void*))dlsym(h_io, "IOSurfaceGetBaseAddress");
    fn_IOSurfaceGetBytesPerRow = (size_t (*)(void*))dlsym(h_io, "IOSurfaceGetBytesPerRow");
    fn_IOSurfaceGetBaseAddressOfPlane = (void* (*)(void*, size_t))dlsym(h_io, "IOSurfaceGetBaseAddressOfPlane");
    fn_IOSurfaceGetBytesPerRowOfPlane = (size_t (*)(void*, size_t))dlsym(h_io, "IOSurfaceGetBytesPerRowOfPlane");
    fn_IOSurfaceGetPixelFormat = (uint32_t (*)(void*))dlsym(h_io, "IOSurfaceGetPixelFormat");
  }

  fn_CMVideoFormatDescriptionCreateFromH264ParameterSets =
      (int32_t (*)(void*, size_t, const uint8_t* const*, const size_t*, int, void**))dlsym(
          h_cm, "CMVideoFormatDescriptionCreateFromH264ParameterSets");
  fn_CMVideoFormatDescriptionCreateFromHEVCParameterSets =
      (int32_t (*)(void*, size_t, const uint8_t* const*, const size_t*, int, const void*, void**))dlsym(
          h_cm, "CMVideoFormatDescriptionCreateFromHEVCParameterSets");
  fn_CMBlockBufferCreateWithMemoryBlock =
      (int32_t (*)(void*, void*, size_t, void*, const void*, size_t, size_t, uint32_t, void**))dlsym(
          h_cm, "CMBlockBufferCreateWithMemoryBlock");
  fn_CMBlockBufferReplaceDataBytes =
      (int32_t (*)(const void*, void*, size_t, size_t))dlsym(
          h_cm, "CMBlockBufferReplaceDataBytes");
  fn_CMSampleBufferCreateReady =
      (int32_t (*)(void*, void*, void*, long, long, const CMSampleTimingInfo_*, long, const size_t*, void**))dlsym(
          h_cm, "CMSampleBufferCreateReady");
  fn_CMSampleBufferGetSampleAttachmentsArray =
      (const void* (*)(void*, int))dlsym(h_cm, "CMSampleBufferGetSampleAttachmentsArray");

  if (!fn_CFRetain || !fn_CFRelease || !fn_CFDictionaryCreateMutable ||
      !fn_CVPixelBufferGetPixelFormatType || !fn_CVPixelBufferGetWidth ||
      !fn_CVPixelBufferGetHeight || !fn_CVPixelBufferLockBaseAddress || !fn_CVPixelBufferUnlockBaseAddress ||
      !fn_CMVideoFormatDescriptionCreateFromH264ParameterSets ||
      !fn_CMBlockBufferCreateWithMemoryBlock || !fn_CMBlockBufferReplaceDataBytes ||
      !fn_CMSampleBufferCreateReady) {
    return 0;
  }
  g_syms_ok = 1;
  return 1;
}

#define MAX_VT_SLOTS 16
#define HOST_VENC_PORT 27049
#define MAGIC_VTH1 0x56544831U
#define kVTPropertyNotSupportedErr (-12900)
#define kVTInvalidSessionErr (-12903)
#define kVTParameterErr (-12902)

typedef struct {
  int in_use;
  int host_only;
  int host_failed;
  int used_host;
  int force_next_idr;
  int bitrate_dirty;
  int tcp_fd;
  int use_shm;
  int32_t shm_handle;
  struct IdroidVencShmHeader* shm_hdr;
  uint64_t shm_total_bytes;
  int32_t width;
  int32_t height;
  int32_t pool_pfmt;
  uint32_t codec_type;
  uint32_t bitrate;
  uint64_t frame_seq;
  void* session;
  void* pool;
  VTCompressionOutputCallback_ callback;
  void* refcon;
  uint8_t* nv12_buf;
  size_t nv12_cap;
  uint8_t* rx_buf;
  size_t rx_cap;
  pthread_mutex_t io_lock;
} HostVtSlot;

static HostVtSlot g_slots[MAX_VT_SLOTS];

#define MAX_XFER_SLOTS 16
static void* g_sw_xfer_sessions[MAX_XFER_SLOTS];
static int g_sw_xfer_logged = 0;

static int is_sw_xfer_session_locked(void* session) {
  if (!session) return 0;
  for (int i = 0; i < MAX_XFER_SLOTS; ++i) {
    if (g_sw_xfer_sessions[i] == session) return 1;
  }
  return 0;
}

static void fourcc_to_str(uint32_t fcc, char out[5]) {
  uint8_t c0 = (uint8_t)((fcc >> 24) & 0xFFU);
  uint8_t c1 = (uint8_t)((fcc >> 16) & 0xFFU);
  uint8_t c2 = (uint8_t)((fcc >> 8) & 0xFFU);
  uint8_t c3 = (uint8_t)(fcc & 0xFFU);
  out[0] = (c0 >= 32 && c0 < 127) ? (char)c0 : '?';
  out[1] = (c1 >= 32 && c1 < 127) ? (char)c1 : '?';
  out[2] = (c2 >= 32 && c2 < 127) ? (char)c2 : '?';
  out[3] = (c3 >= 32 && c3 < 127) ? (char)c3 : '?';
  out[4] = '\0';
}

static int send_all(int fd, const void* data, size_t len) {
  const uint8_t* p = (const uint8_t*)data;
  size_t off = 0;
  while (off < len) {
    ssize_t n = send(fd, p + off, len - off, 0);
    if (n <= 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

static int recv_all(int fd, void* data, size_t len) {
  uint8_t* p = (uint8_t*)data;
  size_t off = 0;
  while (off < len) {
    ssize_t n = recv(fd, p + off, len - off, 0);
    if (n <= 0) return -1;
    off += (size_t)n;
  }
  return 0;
}

static int connect_host_venc(int32_t w, int32_t h, uint32_t bitrate) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  int one = 1;
  (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  (void)setsockopt(fd, SOL_SOCKET_DARWIN, SO_NOSIGPIPE_DARWIN, &one, sizeof one);
  struct { int64_t tv_sec; int32_t tv_usec; int32_t pad; } tv = { 2, 0, 0 };
  (void)setsockopt(fd, SOL_SOCKET_DARWIN, SO_SNDTIMEO_DARWIN, &tv, 16);
  (void)setsockopt(fd, SOL_SOCKET_DARWIN, SO_RCVTIMEO_DARWIN, &tv, 16);

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_len = sizeof addr;
  addr.sin_family = AF_INET;
  addr.sin_port = (uint16_t)(((HOST_VENC_PORT & 0xFF) << 8) | ((HOST_VENC_PORT >> 8) & 0xFF));
  addr.sin_addr.s_addr = 0x0100007FU;  // 127.0.0.1
  if (connect(fd, (const struct sockaddr*)&addr, sizeof addr) != 0) {
    close(fd);
    return -1;
  }

  uint32_t hello[5] = {
      MAGIC_VTH1,
      (uint32_t)w,
      (uint32_t)h,
      60U,
      bitrate
  };
  int32_t status = -1;
  if (send_all(fd, hello, sizeof hello) != 0 || recv_all(fd, &status, sizeof status) != 0 || status != 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static int open_host_venc_shm(int32_t w, int32_t h, uint32_t bitrate, uint32_t codec_fourcc,
                              int32_t* handle_out, struct IdroidVencShmHeader** hdr_out,
                              uint64_t* total_out) {
  struct IdroidVtShmOpenArgs args;
  memset(&args, 0, sizeof args);
  args.width = (uint32_t)w;
  args.height = (uint32_t)h;
  args.fps = 60U;
  args.bitrate = bitrate;
  args.codec_fourcc = codec_fourcc;
  args.handle_out = -1;
  if (idroid_mac_syscall("iDroidVT", 10, &args) != 0 || args.handle_out < 0 || !args.guest_va_out) {
    return -1;
  }
  struct IdroidVencShmHeader* hdr = (struct IdroidVencShmHeader*)(uintptr_t)args.guest_va_out;
  if (hdr->magic != IDROID_VENC_SHM_MAGIC) {
    int32_t hdl = args.handle_out;
    (void)idroid_mac_syscall("iDroidVT", 12, &hdl);
    return -1;
  }
  *handle_out = args.handle_out;
  *hdr_out = hdr;
  *total_out = args.total_bytes_out;
  return 0;
}

static void close_slot_locked(HostVtSlot* s) {
  if (!s) return;
  if (s->use_shm && s->shm_handle >= 0) {
    int32_t hdl = s->shm_handle;
    (void)idroid_mac_syscall("iDroidVT", 12, &hdl);
    s->use_shm = 0;
    s->shm_handle = -1;
    s->shm_hdr = NULL;
    s->shm_total_bytes = 0;
  }
  if (s->tcp_fd >= 0) {
    uint32_t bye = 2U;
    (void)send(s->tcp_fd, &bye, sizeof bye, 0);
    close(s->tcp_fd);
    s->tcp_fd = -1;
  }
  if (s->nv12_buf) {
    free(s->nv12_buf);
    s->nv12_buf = NULL;
    s->nv12_cap = 0;
  }
  if (s->rx_buf) {
    free(s->rx_buf);
    s->rx_buf = NULL;
    s->rx_cap = 0;
  }
  if (s->pool && fn_CFRelease) {
    fn_CFRelease(s->pool);
    s->pool = NULL;
  }
  if (s->host_only && s->session && fn_CFRelease) {
    fn_CFRelease(s->session);
  }
  s->in_use = 0;
  s->session = NULL;
}

static HostVtSlot* find_slot(void* session) {
  if (!session) return NULL;
  for (int i = 0; i < MAX_VT_SLOTS; ++i) {
    if (g_slots[i].in_use && g_slots[i].session == session) return &g_slots[i];
  }
  return NULL;
}

// Branch-free even/odd-row paired loops with BT.709 Limited-Range (Y 16..235, UV 16..240)
// and 2x2 4-pixel chroma averaging to eliminate color shift, crushed blacks, and chroma fringes.
static void convert_bgra_to_nv12_strided(const uint8_t* __restrict src, size_t src_bpr,
                                         uint8_t* __restrict dst_y, size_t dst_y_bpr,
                                         uint8_t* __restrict dst_uv, size_t dst_uv_bpr,
                                         int32_t w, int32_t h) {
  int32_t pairs = w & ~1;
  for (int32_t y = 0; y < h; y += 2) {
    const uint8_t* row0 = src + (size_t)y * src_bpr;
    const uint8_t* row1 = (y + 1 < h) ? (src + (size_t)(y + 1) * src_bpr) : row0;
    uint8_t* y0 = dst_y + (size_t)y * dst_y_bpr;
    uint8_t* y1 = (y + 1 < h) ? (dst_y + (size_t)(y + 1) * dst_y_bpr) : NULL;
    uint8_t* uv = dst_uv + (size_t)(y >> 1) * dst_uv_bpr;
    for (int32_t x = 0; x < pairs; x += 2) {
      size_t o0 = (size_t)x << 2;
      uint32_t b00 = row0[o0 + 0], g00 = row0[o0 + 1], r00 = row0[o0 + 2];
      uint32_t b01 = row0[o0 + 4], g01 = row0[o0 + 5], r01 = row0[o0 + 6];
      uint32_t b10 = row1[o0 + 0], g10 = row1[o0 + 1], r10 = row1[o0 + 2];
      uint32_t b11 = row1[o0 + 4], g11 = row1[o0 + 5], r11 = row1[o0 + 6];
      y0[x]     = (uint8_t)(((47U * r00 + 157U * g00 + 16U * b00 + 128U) >> 8) + 16U);
      y0[x + 1] = (uint8_t)(((47U * r01 + 157U * g01 + 16U * b01 + 128U) >> 8) + 16U);
      if (y1) {
        y1[x]     = (uint8_t)(((47U * r10 + 157U * g10 + 16U * b10 + 128U) >> 8) + 16U);
        y1[x + 1] = (uint8_t)(((47U * r11 + 157U * g11 + 16U * b11 + 128U) >> 8) + 16U);
      }
      int32_t ra = (int32_t)((r00 + r01 + r10 + r11 + 2U) >> 2);
      int32_t ga = (int32_t)((g00 + g01 + g10 + g11 + 2U) >> 2);
      int32_t ba = (int32_t)((b00 + b01 + b10 + b11 + 2U) >> 2);
      int32_t u = ((-26 * ra - 86 * ga + 112 * ba + 128) >> 8) + 128;
      int32_t v = ((112 * ra - 102 * ga - 10 * ba + 128) >> 8) + 128;
      uv[x]     = (uint8_t)(u < 16 ? 16 : (u > 240 ? 240 : u));
      uv[x + 1] = (uint8_t)(v < 16 ? 16 : (v > 240 ? 240 : v));
    }
    if (pairs < w) {
      size_t ox = (size_t)pairs << 2;
      y0[pairs] = (uint8_t)(((47U * row0[ox + 2] + 157U * row0[ox + 1] + 16U * row0[ox + 0] + 128U) >> 8) + 16U);
      if (y1) {
        y1[pairs] = (uint8_t)(((47U * row1[ox + 2] + 157U * row1[ox + 1] + 16U * row1[ox + 0] + 128U) >> 8) + 16U);
      }
    }
  }
}

static void convert_bgra_to_nv12(const uint8_t* __restrict src, size_t src_bpr,
                                 uint8_t* __restrict dst_y, uint8_t* __restrict dst_uv,
                                 int32_t w, int32_t h) {
  convert_bgra_to_nv12_strided(src, src_bpr, dst_y, (size_t)w, dst_uv, (size_t)w, w, h);
}

static void convert_rgba_to_nv12_strided(const uint8_t* __restrict src, size_t src_bpr,
                                         uint8_t* __restrict dst_y, size_t dst_y_bpr,
                                         uint8_t* __restrict dst_uv, size_t dst_uv_bpr,
                                         int32_t w, int32_t h) {
  int32_t pairs = w & ~1;
  for (int32_t y = 0; y < h; y += 2) {
    const uint8_t* row0 = src + (size_t)y * src_bpr;
    const uint8_t* row1 = (y + 1 < h) ? (src + (size_t)(y + 1) * src_bpr) : row0;
    uint8_t* y0 = dst_y + (size_t)y * dst_y_bpr;
    uint8_t* y1 = (y + 1 < h) ? (dst_y + (size_t)(y + 1) * dst_y_bpr) : NULL;
    uint8_t* uv = dst_uv + (size_t)(y >> 1) * dst_uv_bpr;
    for (int32_t x = 0; x < pairs; x += 2) {
      size_t o0 = (size_t)x << 2;
      uint32_t r00 = row0[o0 + 0], g00 = row0[o0 + 1], b00 = row0[o0 + 2];
      uint32_t r01 = row0[o0 + 4], g01 = row0[o0 + 5], b01 = row0[o0 + 6];
      uint32_t r10 = row1[o0 + 0], g10 = row1[o0 + 1], b10 = row1[o0 + 2];
      uint32_t r11 = row1[o0 + 4], g11 = row1[o0 + 5], b11 = row1[o0 + 6];
      y0[x]     = (uint8_t)(((47U * r00 + 157U * g00 + 16U * b00 + 128U) >> 8) + 16U);
      y0[x + 1] = (uint8_t)(((47U * r01 + 157U * g01 + 16U * b01 + 128U) >> 8) + 16U);
      if (y1) {
        y1[x]     = (uint8_t)(((47U * r10 + 157U * g10 + 16U * b10 + 128U) >> 8) + 16U);
        y1[x + 1] = (uint8_t)(((47U * r11 + 157U * g11 + 16U * b11 + 128U) >> 8) + 16U);
      }
      int32_t ra = (int32_t)((r00 + r01 + r10 + r11 + 2U) >> 2);
      int32_t ga = (int32_t)((g00 + g01 + g10 + g11 + 2U) >> 2);
      int32_t ba = (int32_t)((b00 + b01 + b10 + b11 + 2U) >> 2);
      int32_t u = ((-26 * ra - 86 * ga + 112 * ba + 128) >> 8) + 128;
      int32_t v = ((112 * ra - 102 * ga - 10 * ba + 128) >> 8) + 128;
      uv[x]     = (uint8_t)(u < 16 ? 16 : (u > 240 ? 240 : u));
      uv[x + 1] = (uint8_t)(v < 16 ? 16 : (v > 240 ? 240 : v));
    }
    if (pairs < w) {
      size_t ox = (size_t)pairs << 2;
      y0[pairs] = (uint8_t)(((47U * row0[ox + 0] + 157U * row0[ox + 1] + 16U * row0[ox + 2] + 128U) >> 8) + 16U);
      if (y1) {
        y1[pairs] = (uint8_t)(((47U * row1[ox + 0] + 157U * row1[ox + 1] + 16U * row1[ox + 2] + 128U) >> 8) + 16U);
      }
    }
  }
}

static void convert_rgba_to_nv12(const uint8_t* __restrict src, size_t src_bpr,
                                 uint8_t* __restrict dst_y, uint8_t* __restrict dst_uv,
                                 int32_t w, int32_t h) {
  convert_rgba_to_nv12_strided(src, src_bpr, dst_y, (size_t)w, dst_uv, (size_t)w, w, h);
}

static int host_encode_one_frame(
    HostVtSlot* s,
    void* imageBuffer,
    CMTime_ pts,
    CMTime_ duration,
    void* frameProperties,
    void* sourceFrameRefCon,
    uint32_t* infoFlagsOut,
    VTCompressionOutputHandler_ blockHandler) {
  if (!s || s->host_failed || !imageBuffer) return -1;
  if (!blockHandler && !s->callback) return -1;

  size_t pw = fn_CVPixelBufferGetWidth(imageBuffer);
  size_t ph = fn_CVPixelBufferGetHeight(imageBuffer);
  int32_t w = s->width;
  int32_t h = s->height;
  if (pw < (size_t)w || ph < (size_t)h) {
    char msg[128];
    snprintf(msg, sizeof msg, "[idroid-vt] frame size mismatch buf=%zux%zu < sess=%dx%d\n", pw, ph, w, h);
    vt_log(msg);
    return -1;
  }

  void* surf = fn_CVPixelBufferGetIOSurface ? fn_CVPixelBufferGetIOSurface(imageBuffer) : NULL;
  uint32_t pfmt = fn_CVPixelBufferGetPixelFormatType(imageBuffer);
  if (pfmt == 0 && surf && fn_IOSurfaceGetPixelFormat) {
    pfmt = fn_IOSurfaceGetPixelFormat(surf);
  }
  const uint32_t k420f = 0x34323066U;  // '420f'
  const uint32_t k420v = 0x34323076U;  // '420v'
  const uint32_t kBGRA = 0x42475241U;  // 'BGRA'
  const uint32_t kRGBA = 0x52474241U;  // 'RGBA'
  const uint32_t kABGR = 0x41424752U;  // 'ABGR'
  const uint32_t k32BGRA = 32U;
  if (pfmt != k420f && pfmt != k420v && pfmt != kBGRA && pfmt != kRGBA && pfmt != kABGR && pfmt != k32BGRA) {
    char msg[128];
    snprintf(msg, sizeof msg, "[idroid-vt] unsupported pixel format 0x%08x (%zu x %zu)\n", pfmt, pw, ph);
    vt_log(msg);
    return -1;
  }

  pthread_mutex_lock(&s->io_lock);
  const bool is_hevc = (s->codec_type == IDROID_CODEC_HVC1 || s->codec_type == IDROID_CODEC_HEV1);
  if (!s->use_shm && s->tcp_fd < 0) {
    int32_t sh_hdl = -1;
    struct IdroidVencShmHeader* sh_hdr = NULL;
    uint64_t sh_bytes = 0;
    if (open_host_venc_shm(w, h, s->bitrate, s->codec_type, &sh_hdl, &sh_hdr, &sh_bytes) == 0) {
      s->use_shm = 1;
      s->shm_handle = sh_hdl;
      s->shm_hdr = sh_hdr;
      s->shm_total_bytes = sh_bytes;
      s->force_next_idr = 1;
    } else if (!is_hevc) {
      s->tcp_fd = connect_host_venc(w, h, s->bitrate);
      if (s->tcp_fd < 0) {
        pthread_mutex_unlock(&s->io_lock);
        return -1;
      }
      s->force_next_idr = 1;
    } else {
      pthread_mutex_unlock(&s->io_lock);
      return -1;
    }
  }

  size_t y_sz = (size_t)w * (size_t)h;
  size_t uv_sz = y_sz / 2;
  size_t frame_sz = y_sz + uv_sz;
  uint8_t* dst_nv12 = NULL;
  uint32_t shm_slot_idx = 0;
  if (s->use_shm && s->shm_hdr) {
    uint64_t wseq = __atomic_load_n(&s->shm_hdr->write_seq, __ATOMIC_RELAXED);
    shm_slot_idx = (uint32_t)(wseq % IDROID_VENC_NUM_SLOTS);
    dst_nv12 = ((uint8_t*)s->shm_hdr) + s->shm_hdr->slot_offsets[shm_slot_idx];
  } else {
    if (s->nv12_cap < frame_sz) {
      uint8_t* nb = (uint8_t*)realloc(s->nv12_buf, frame_sz);
      if (!nb) {
        pthread_mutex_unlock(&s->io_lock);
        return -1;
      }
      s->nv12_buf = nb;
      s->nv12_cap = frame_sz;
    }
    dst_nv12 = s->nv12_buf;
  }

  if (surf && fn_IOSurfaceLock) (void)fn_IOSurfaceLock(surf, 1U, NULL);
  int cv_locked = (fn_CVPixelBufferLockBaseAddress(imageBuffer, 1ULL) == 0);

  int copy_ok = 0;
  if (pfmt == k420f || pfmt == k420v) {
    const uint8_t* p0 = (cv_locked && fn_CVPixelBufferGetBaseAddressOfPlane)
                            ? (const uint8_t*)fn_CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 0)
                            : NULL;
    const uint8_t* p1 = (cv_locked && fn_CVPixelBufferGetBaseAddressOfPlane)
                            ? (const uint8_t*)fn_CVPixelBufferGetBaseAddressOfPlane(imageBuffer, 1)
                            : NULL;
    size_t bpr0 = (cv_locked && fn_CVPixelBufferGetBytesPerRowOfPlane)
                      ? fn_CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 0)
                      : 0;
    size_t bpr1 = (cv_locked && fn_CVPixelBufferGetBytesPerRowOfPlane)
                      ? fn_CVPixelBufferGetBytesPerRowOfPlane(imageBuffer, 1)
                      : 0;
    if ((!p0 || !p1) && surf && fn_IOSurfaceGetBaseAddressOfPlane && fn_IOSurfaceGetBytesPerRowOfPlane) {
      p0 = (const uint8_t*)fn_IOSurfaceGetBaseAddressOfPlane(surf, 0);
      p1 = (const uint8_t*)fn_IOSurfaceGetBaseAddressOfPlane(surf, 1);
      bpr0 = fn_IOSurfaceGetBytesPerRowOfPlane(surf, 0);
      bpr1 = fn_IOSurfaceGetBytesPerRowOfPlane(surf, 1);
    }
    if (p0 && p1 && bpr0 >= (size_t)w && bpr1 >= (size_t)w) {
      if (bpr0 == (size_t)w) {
        memcpy(dst_nv12, p0, y_sz);
      } else {
        for (int32_t r = 0; r < h; ++r) {
          memcpy(dst_nv12 + (size_t)r * (size_t)w, p0 + (size_t)r * bpr0, (size_t)w);
        }
      }
      uint8_t* uv_dst = dst_nv12 + y_sz;
      int32_t uv_h = h / 2;
      if (bpr1 == (size_t)w) {
        memcpy(uv_dst, p1, uv_sz);
      } else {
        for (int32_t r = 0; r < uv_h; ++r) {
          memcpy(uv_dst + (size_t)r * (size_t)w, p1 + (size_t)r * bpr1, (size_t)w);
        }
      }
      copy_ok = 1;
    }
  } else {
    const uint8_t* rgb = (cv_locked && fn_CVPixelBufferGetBaseAddress)
                             ? (const uint8_t*)fn_CVPixelBufferGetBaseAddress(imageBuffer)
                             : NULL;
    size_t bpr = (cv_locked && fn_CVPixelBufferGetBytesPerRow)
                     ? fn_CVPixelBufferGetBytesPerRow(imageBuffer)
                     : 0;
    if (!rgb && surf && fn_IOSurfaceGetBaseAddress && fn_IOSurfaceGetBytesPerRow) {
      rgb = (const uint8_t*)fn_IOSurfaceGetBaseAddress(surf);
      bpr = fn_IOSurfaceGetBytesPerRow(surf);
    }
    if (rgb && bpr >= (size_t)w * 4U) {
      if (pfmt == kRGBA || pfmt == kABGR) {
        convert_rgba_to_nv12(rgb, bpr, dst_nv12, dst_nv12 + y_sz, w, h);
      } else {
        convert_bgra_to_nv12(rgb, bpr, dst_nv12, dst_nv12 + y_sz, w, h);
      }
      copy_ok = 1;
    }
  }

  if (cv_locked) (void)fn_CVPixelBufferUnlockBaseAddress(imageBuffer, 1ULL);
  if (surf && fn_IOSurfaceUnlock) (void)fn_IOSurfaceUnlock(surf, 1U, NULL);

  if (!copy_ok) {
    char msg[128];
    snprintf(msg, sizeof msg, "[idroid-vt] pixel copy failed fmt=0x%08x surf=%p\n", pfmt, surf);
    vt_log(msg);
    pthread_mutex_unlock(&s->io_lock);
    return -1;
  }

  int want_idr = s->force_next_idr ? 1 : 0;
  s->force_next_idr = 0;
  if (frameProperties && fn_CFDictionaryGetValue && k_ForceKeyFrameKey) {
    const void* v = fn_CFDictionaryGetValue(frameProperties, k_ForceKeyFrameKey);
    if (v && ((k_CFBooleanTrue && v == k_CFBooleanTrue) ||
              (fn_CFBooleanGetValue && fn_CFBooleanGetValue(v)))) {
      want_idr = 1;
    }
  }

  uint32_t req_flags = (want_idr ? 1U : 0U) | (s->bitrate_dirty ? 2U : 0U);
  s->bitrate_dirty = 0;
  int64_t pts_us = (int64_t)(s->frame_seq * 16667ULL);
  if ((pts.flags & 1U) && pts.timescale > 0) {
    pts_us = (pts.value * 1000000LL) / (int64_t)pts.timescale;
  }

  const uint8_t* vps_ptr = NULL;
  size_t vps_len = 0;
  const uint8_t* sps_ptr = NULL;
  size_t sps_len = 0;
  const uint8_t* pps_ptr = NULL;
  size_t pps_len = 0;
  const uint8_t* nalu_ptr = NULL;
  size_t nalu_len = 0;
  uint32_t out_flags = 0;

  if (s->use_shm && s->shm_hdr) {
    struct IdroidVencShmHeader* hdr = s->shm_hdr;
    hdr->req_slot = shm_slot_idx;
    hdr->req_flags = req_flags;
    hdr->req_bitrate = s->bitrate;
    hdr->req_pts_us = pts_us;
    uint64_t next_seq = __atomic_load_n(&hdr->write_seq, __ATOMIC_RELAXED) + 1ULL;
    __atomic_store_n(&hdr->write_seq, next_seq, __ATOMIC_RELEASE);

    int32_t hdl = s->shm_handle;
    if (idroid_mac_syscall("iDroidVT", 11, &hdl) != 0) {
      (void)idroid_mac_syscall("iDroidVT", 12, &hdl);
      s->use_shm = 0;
      s->shm_handle = -1;
      s->shm_hdr = NULL;
      pthread_mutex_unlock(&s->io_lock);
      return -1;
    }
    (void)__atomic_load_n(&hdr->done_seq, __ATOMIC_ACQUIRE);
    if (hdr->resp_status != 0 || hdr->sps_len == 0 || hdr->pps_len == 0 || hdr->resp_out_len == 0 ||
        hdr->resp_out_len > hdr->out_capacity) {
      char msg[160];
      snprintf(msg, sizeof msg, "[idroid-vt] shm encode err status=%d vps=%u sps=%u pps=%u out=%u\n",
               hdr->resp_status, hdr->vps_len, hdr->sps_len, hdr->pps_len, hdr->resp_out_len);
      vt_log(msg);
      pthread_mutex_unlock(&s->io_lock);
      return -1;
    }
    vps_ptr = hdr->vps;
    vps_len = hdr->vps_len;
    sps_ptr = hdr->sps;
    sps_len = hdr->sps_len;
    pps_ptr = hdr->pps;
    pps_len = hdr->pps_len;
    nalu_ptr = ((const uint8_t*)hdr) + hdr->out_offset;
    nalu_len = hdr->resp_out_len;
    out_flags = hdr->resp_flags;
  } else {
    struct __attribute__((packed)) {
      uint32_t cmd;
      uint32_t flags;
      uint32_t bitrate;
      uint32_t pix_fmt;
      int64_t pts_us;
    } req = { 1U, req_flags, s->bitrate, 1U, pts_us };

    struct __attribute__((packed)) {
      int32_t status;
      uint32_t out_flags;
      uint16_t sps_len;
      uint16_t pps_len;
      uint32_t avcc_len;
    } resp;

    if (send_all(s->tcp_fd, &req, sizeof req) != 0 ||
        send_all(s->tcp_fd, s->nv12_buf, frame_sz) != 0 ||
        recv_all(s->tcp_fd, &resp, sizeof resp) != 0) {
      close(s->tcp_fd);
      s->tcp_fd = -1;
      pthread_mutex_unlock(&s->io_lock);
      return -1;
    }

    size_t total_pay = (size_t)resp.sps_len + (size_t)resp.pps_len + (size_t)resp.avcc_len;
    if (resp.status != 0 || resp.sps_len == 0 || resp.pps_len == 0 || resp.avcc_len == 0 || total_pay > (16U * 1024U * 1024U)) {
      if (total_pay > 0 && total_pay <= (16U * 1024U * 1024U)) {
        if (s->rx_cap < total_pay) {
          uint8_t* rb = (uint8_t*)realloc(s->rx_buf, total_pay);
          if (rb) { s->rx_buf = rb; s->rx_cap = total_pay; }
        }
        if (s->rx_cap >= total_pay) (void)recv_all(s->tcp_fd, s->rx_buf, total_pay);
      }
      char msg[128];
      snprintf(msg, sizeof msg, "[idroid-vt] host encode err status=%d sps=%u pps=%u avcc=%u\n",
               resp.status, resp.sps_len, resp.pps_len, resp.avcc_len);
      vt_log(msg);
      pthread_mutex_unlock(&s->io_lock);
      return -1;
    }

    if (s->rx_cap < total_pay) {
      uint8_t* rb = (uint8_t*)realloc(s->rx_buf, total_pay);
      if (!rb) {
        close(s->tcp_fd);
        s->tcp_fd = -1;
        pthread_mutex_unlock(&s->io_lock);
        return -1;
      }
      s->rx_buf = rb;
      s->rx_cap = total_pay;
    }

    if (recv_all(s->tcp_fd, s->rx_buf, total_pay) != 0) {
      close(s->tcp_fd);
      s->tcp_fd = -1;
      pthread_mutex_unlock(&s->io_lock);
      return -1;
    }
    sps_ptr = s->rx_buf;
    sps_len = resp.sps_len;
    pps_ptr = s->rx_buf + resp.sps_len;
    pps_len = resp.pps_len;
    nalu_ptr = pps_ptr + resp.pps_len;
    nalu_len = resp.avcc_len;
    out_flags = resp.out_flags;
  }

  void* fmt_desc = NULL;
  if (is_hevc) {
    if (!fn_CMVideoFormatDescriptionCreateFromHEVCParameterSets || vps_len == 0) {
      pthread_mutex_unlock(&s->io_lock);
      return -1;
    }
    const uint8_t* hevc_ptrs[3] = { vps_ptr, sps_ptr, pps_ptr };
    size_t hevc_sizes[3] = { vps_len, sps_len, pps_len };
    if (fn_CMVideoFormatDescriptionCreateFromHEVCParameterSets(
            NULL, 3, hevc_ptrs, hevc_sizes, 4, NULL, &fmt_desc) != 0 || !fmt_desc) {
      pthread_mutex_unlock(&s->io_lock);
      return -1;
    }
  } else {
    const uint8_t* param_ptrs[2] = { sps_ptr, pps_ptr };
    size_t param_sizes[2] = { sps_len, pps_len };
    if (fn_CMVideoFormatDescriptionCreateFromH264ParameterSets(
            NULL, 2, param_ptrs, param_sizes, 4, &fmt_desc) != 0 || !fmt_desc) {
      pthread_mutex_unlock(&s->io_lock);
      return -1;
    }
  }

  void* block_buf = NULL;
  if (fn_CMBlockBufferCreateWithMemoryBlock(
          NULL, NULL, nalu_len, NULL, NULL, 0, nalu_len, 1U, &block_buf) != 0 ||
      !block_buf) {
    fn_CFRelease(fmt_desc);
    pthread_mutex_unlock(&s->io_lock);
    return -1;
  }
  if (fn_CMBlockBufferReplaceDataBytes(nalu_ptr, block_buf, 0, nalu_len) != 0) {
    fn_CFRelease(block_buf);
    fn_CFRelease(fmt_desc);
    pthread_mutex_unlock(&s->io_lock);
    return -1;
  }

  CMTime_ invalid_time = { 0, 0, 0, 0 };
  CMSampleTimingInfo_ timing = { duration, pts, invalid_time };
  size_t sample_sz = nalu_len;
  void* sample_buf = NULL;
  int32_t sb_err = fn_CMSampleBufferCreateReady(
      NULL, block_buf, fmt_desc, 1L, 1L, &timing, 1L, &sample_sz, &sample_buf);
  fn_CFRelease(block_buf);
  fn_CFRelease(fmt_desc);

  if (sb_err != 0 || !sample_buf) {
    pthread_mutex_unlock(&s->io_lock);
    return -1;
  }

  int is_idr = (out_flags & 1U) ? 1 : 0;
  if (fn_CMSampleBufferGetSampleAttachmentsArray && fn_CFArrayGetCount &&
      fn_CFArrayGetValueAtIndex && fn_CFDictionarySetValue) {
    const void* arr = fn_CMSampleBufferGetSampleAttachmentsArray(sample_buf, 1);
    if (arr && fn_CFArrayGetCount(arr) > 0) {
      void* dict = (void*)fn_CFArrayGetValueAtIndex(arr, 0);
      if (dict) {
        if (!is_idr) {
          if (k_AttachNotSync && k_CFBooleanTrue) fn_CFDictionarySetValue(dict, k_AttachNotSync, k_CFBooleanTrue);
          if (k_AttachDependsOnOthers && k_CFBooleanTrue) fn_CFDictionarySetValue(dict, k_AttachDependsOnOthers, k_CFBooleanTrue);
        } else {
          if (k_AttachNotSync && k_CFBooleanFalse) fn_CFDictionarySetValue(dict, k_AttachNotSync, k_CFBooleanFalse);
          if (k_AttachDependsOnOthers && k_CFBooleanFalse) fn_CFDictionarySetValue(dict, k_AttachDependsOnOthers, k_CFBooleanFalse);
        }
      }
    }
  }

  s->used_host = 1;
  s->frame_seq++;
  if (s->frame_seq == 1 || (s->frame_seq % 300ULL) == 0ULL) {
    char fcc_s[5], msg[192];
    fourcc_to_str(s->codec_type, fcc_s);
    snprintf(msg, sizeof msg, "[idroid-vt] encoded '%s' frame #%llu (%dx%d, transport=%s, idr=%d, bytes=%zu, br=%u)\n",
             fcc_s, (unsigned long long)s->frame_seq, w, h, s->use_shm ? "shm-memfd" : "tcp",
             is_idr, nalu_len, s->bitrate);
    vt_log(msg);
  }
  VTCompressionOutputCallback_ cb = s->callback;
  void* refcon = s->refcon;
  pthread_mutex_unlock(&s->io_lock);

  if (infoFlagsOut) *infoFlagsOut = 0U;
  if (blockHandler) {
    blockHandler(0, 0U, sample_buf);
  } else if (cb) {
    cb(refcon, sourceFrameRefCon, 0, 0U, sample_buf);
  }
  fn_CFRelease(sample_buf);
  return 0;
}

static int32_t extract_requested_pool_pfmt(void* srcAttrs) {
  const int32_t kDefault420f = 0x34323066;  // '420f'
  const int32_t kBGRA = 0x42475241;         // 'BGRA'
  const int32_t kRGBA = 0x52474241;         // 'RGBA'
  const int32_t kABGR = 0x41424752;         // 'ABGR'
  const int32_t k420v = 0x34323076;         // '420v'
  if (!srcAttrs || !fn_CFDictionaryGetValue || !k_CVPixelFormatKey || !fn_CFNumberGetValue) {
    return kDefault420f;
  }
  const void* val = fn_CFDictionaryGetValue(srcAttrs, k_CVPixelFormatKey);
  if (!val) return kDefault420f;

  if (fn_CFGetTypeID && fn_CFArrayGetTypeID && fn_CFArrayGetCount && fn_CFArrayGetValueAtIndex &&
      fn_CFGetTypeID(val) == fn_CFArrayGetTypeID()) {
    long cnt = fn_CFArrayGetCount(val);
    int32_t first_valid = 0;
    for (long i = 0; i < cnt; ++i) {
      const void* elem = fn_CFArrayGetValueAtIndex(val, i);
      int32_t fmt = 0;
      if (elem && fn_CFNumberGetValue(elem, 3 /* kCFNumberSInt32Type */, &fmt)) {
        if (fmt == 32) fmt = kBGRA;
        if (fmt == kBGRA) return kBGRA;
        if (!first_valid && (fmt == kDefault420f || fmt == k420v || fmt == kRGBA || fmt == kABGR)) {
          first_valid = fmt;
        }
      }
    }
    if (first_valid) return first_valid;
    return kDefault420f;
  }

  int32_t fmt = 0;
  if (fn_CFNumberGetValue(val, 3 /* kCFNumberSInt32Type */, &fmt)) {
    if (fmt == 32) return kBGRA;
    if (fmt == kBGRA || fmt == kRGBA || fmt == kABGR || fmt == kDefault420f || fmt == k420v) {
      return fmt;
    }
  }
  return kDefault420f;
}

static int32_t create_session_common(
    void* allocator,
    int32_t width,
    int32_t height,
    uint32_t codecType,
    void* encoderSpecification,
    void* sourceImageBufferAttributes,
    void* compressedDataAllocator,
    VTCompressionOutputCallback_ outputCallback,
    void* outputCallbackRefCon,
    void* options,
    int has_options,
    void** compressionSessionOut) {
  if (!compressionSessionOut) return kVTParameterErr;
  *compressionSessionOut = NULL;

  // Support H.264 ('avc1', 'ftvc') and HEVC ('hvc1', 'hev1') via native memfd + NDK AMediaCodec.
  const uint32_t kAvc1 = IDROID_CODEC_AVC1;
  const uint32_t kFtvc = IDROID_CODEC_FTVC;
  const uint32_t kHvc1 = IDROID_CODEC_HVC1;
  const uint32_t kHev1 = IDROID_CODEC_HEV1;
  const bool is_hevc = (codecType == kHvc1 || codecType == kHev1);
  const bool is_supported = (codecType == kAvc1 || codecType == kFtvc || is_hevc);
  char fcc_str[5];
  fourcc_to_str(codecType, fcc_str);

  int32_t even_w = width & ~1;
  int32_t even_h = height & ~1;
  if (is_supported && even_w >= 64 && even_h >= 64 && ensure_media_syms() &&
      (!is_hevc || fn_CMVideoFormatDescriptionCreateFromHEVCParameterSets != NULL)) {
    int32_t req_pfmt = extract_requested_pool_pfmt(sourceImageBufferAttributes);
    char pfmt_str[5];
    fourcc_to_str((uint32_t)req_pfmt, pfmt_str);

    uint64_t px = (uint64_t)(uint32_t)even_w * (uint64_t)(uint32_t)even_h;
    uint64_t calc_br = is_hevc ? (px * 4ULL) : (px * 5ULL);
    if (calc_br < 5000000ULL) calc_br = 5000000ULL;
    if (calc_br > 32000000ULL) calc_br = 32000000ULL;
    uint32_t def_br = (uint32_t)calc_br;

    int32_t sh_hdl = -1;
    struct IdroidVencShmHeader* sh_hdr = NULL;
    uint64_t sh_bytes = 0;
    int fd = -1;
    int got_shm = (open_host_venc_shm(even_w, even_h, def_br, codecType, &sh_hdl, &sh_hdr, &sh_bytes) == 0);
    if (!got_shm && !is_hevc) {
      fd = connect_host_venc(even_w, even_h, def_br);
    }
    if (got_shm || fd >= 0) {
      void* cf_sess = fn_CFDictionaryCreateMutable(
          NULL, 0, k_CFTypeDictKeyCallBacks, k_CFTypeDictValueCallBacks);
      if (cf_sess) {
        pthread_mutex_lock(&g_vt_lock);
        HostVtSlot* slot = NULL;
        for (int i = 0; i < MAX_VT_SLOTS; ++i) {
          if (!g_slots[i].in_use) {
            slot = &g_slots[i];
            break;
          }
        }
        if (slot) {
          memset(slot, 0, sizeof(*slot));
          pthread_mutex_init(&slot->io_lock, NULL);
          fn_CFRetain(cf_sess);  // +1 internal slot retention until Invalidate
          slot->in_use = 1;
          slot->host_only = 1;
          slot->tcp_fd = fd;
          slot->use_shm = got_shm ? 1 : 0;
          slot->shm_handle = got_shm ? sh_hdl : -1;
          slot->shm_hdr = got_shm ? sh_hdr : NULL;
          slot->shm_total_bytes = got_shm ? sh_bytes : 0;
          slot->width = even_w;
          slot->height = even_h;
          slot->pool_pfmt = req_pfmt;
          slot->codec_type = codecType;
          slot->bitrate = def_br;
          slot->force_next_idr = 1;
          slot->session = cf_sess;
          slot->callback = outputCallback;
          slot->refcon = outputCallbackRefCon;
          pthread_mutex_unlock(&g_vt_lock);

          *compressionSessionOut = cf_sess;  // +1 caller retention
          char msg[224];
          snprintf(msg, sizeof msg,
                   "[idroid-vt] %s('%s') session opened %dx%d (pool_fmt='%s', transport=%s)\n",
                   is_hevc ? "HEVC" : "H264", fcc_str, even_w, even_h, pfmt_str,
                   got_shm ? "shm-memfd+AMediaCodec" : "tcp-fallback");
          vt_log(msg);
          return 0;
        }
        pthread_mutex_unlock(&g_vt_lock);
        fn_CFRelease(cf_sess);
      }
      if (got_shm) {
        (void)idroid_mac_syscall("iDroidVT", 12, &sh_hdl);
      }
      if (fd >= 0) close(fd);
    } else {
      char msg[160];
      snprintf(msg, sizeof msg, "[idroid-vt] Host encoder connect failed for '%s' %dx%d\n",
               fcc_str, even_w, even_h);
      vt_log(msg);
    }
  } else {
    char msg[160];
    snprintf(msg, sizeof msg, "[idroid-vt] unsupported codec='%s' (0x%08x) %dx%d -> fallback\n",
             fcc_str, codecType, width, height);
    vt_log(msg);
  }

  if (has_options && orig_VTCompressionSessionCreateWithOptions) {
    return orig_VTCompressionSessionCreateWithOptions(
        allocator, width, height, codecType, encoderSpecification,
        sourceImageBufferAttributes, compressedDataAllocator,
        outputCallback, outputCallbackRefCon, options, compressionSessionOut);
  }
  if (orig_VTCompressionSessionCreate) {
    return orig_VTCompressionSessionCreate(
        allocator, width, height, codecType, encoderSpecification,
        sourceImageBufferAttributes, compressedDataAllocator,
        outputCallback, outputCallbackRefCon, compressionSessionOut);
  }
  return kVTInvalidSessionErr;
}

static int32_t my_VTCompressionSessionCreate(
    void* allocator,
    int32_t width,
    int32_t height,
    uint32_t codecType,
    void* encoderSpecification,
    void* sourceImageBufferAttributes,
    void* compressedDataAllocator,
    VTCompressionOutputCallback_ outputCallback,
    void* outputCallbackRefCon,
    void** compressionSessionOut) {
  return create_session_common(
      allocator, width, height, codecType, encoderSpecification,
      sourceImageBufferAttributes, compressedDataAllocator,
      outputCallback, outputCallbackRefCon, NULL, 0, compressionSessionOut);
}

static int32_t my_VTCompressionSessionCreateWithOptions(
    void* allocator,
    int32_t width,
    int32_t height,
    uint32_t codecType,
    void* encoderSpecification,
    void* sourceImageBufferAttributes,
    void* compressedDataAllocator,
    VTCompressionOutputCallback_ outputCallback,
    void* outputCallbackRefCon,
    void* options,
    void** compressionSessionOut) {
  return create_session_common(
      allocator, width, height, codecType, encoderSpecification,
      sourceImageBufferAttributes, compressedDataAllocator,
      outputCallback, outputCallbackRefCon, options, 1, compressionSessionOut);
}

static int32_t my_VTCompressionSessionPrepareToEncodeFrames(void* session) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  int is_host = (s != NULL);
  pthread_mutex_unlock(&g_vt_lock);
  if (is_host) return 0;
  return orig_VTCompressionSessionPrepareToEncodeFrames
             ? orig_VTCompressionSessionPrepareToEncodeFrames(session)
             : kVTInvalidSessionErr;
}

static void* my_VTCompressionSessionGetPixelBufferPool(void* session) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  if (!s) {
    pthread_mutex_unlock(&g_vt_lock);
    return orig_VTCompressionSessionGetPixelBufferPool
               ? orig_VTCompressionSessionGetPixelBufferPool(session)
               : NULL;
  }
  if (!s->pool && fn_CVPixelBufferPoolCreate && fn_CFDictionaryCreateMutable &&
      fn_CFDictionarySetValue && fn_CFNumberCreate &&
      k_CVPixelFormatKey && k_CVWidthKey && k_CVHeightKey) {
    void* attrs = fn_CFDictionaryCreateMutable(NULL, 8, k_CFTypeDictKeyCallBacks, k_CFTypeDictValueCallBacks);
    void* io_props = fn_CFDictionaryCreateMutable(NULL, 0, k_CFTypeDictKeyCallBacks, k_CFTypeDictValueCallBacks);
    int32_t pfmt = s->pool_pfmt ? s->pool_pfmt : 0x34323066;  // requested format ('BGRA' or '420f')
    int32_t w = s->width;
    int32_t h = s->height;
    int32_t align64 = 64;
    int32_t ext_r = ((w + 15) & ~15) - w;
    int32_t ext_b = ((h + 15) & ~15) - h;
    const void* n_fmt = fn_CFNumberCreate(NULL, 3 /* kCFNumberSInt32Type */, &pfmt);
    const void* n_w = fn_CFNumberCreate(NULL, 3, &w);
    const void* n_h = fn_CFNumberCreate(NULL, 3, &h);
    const void* n_align = fn_CFNumberCreate(NULL, 3, &align64);
    const void* n_extr = fn_CFNumberCreate(NULL, 3, &ext_r);
    const void* n_extb = fn_CFNumberCreate(NULL, 3, &ext_b);
    if (attrs && n_fmt && n_w && n_h) {
      fn_CFDictionarySetValue(attrs, k_CVPixelFormatKey, n_fmt);
      fn_CFDictionarySetValue(attrs, k_CVWidthKey, n_w);
      fn_CFDictionarySetValue(attrs, k_CVHeightKey, n_h);
      if (n_align && k_CVBytesPerRowAlignKey) fn_CFDictionarySetValue(attrs, k_CVBytesPerRowAlignKey, n_align);
      if (n_align && k_CVPlaneAlignKey) fn_CFDictionarySetValue(attrs, k_CVPlaneAlignKey, n_align);
      if (n_extr && k_CVExtRightKey) fn_CFDictionarySetValue(attrs, k_CVExtRightKey, n_extr);
      if (n_extb && k_CVExtBottomKey) fn_CFDictionarySetValue(attrs, k_CVExtBottomKey, n_extb);
      if (io_props && k_CVIOSurfacePropsKey) {
        fn_CFDictionarySetValue(attrs, k_CVIOSurfacePropsKey, io_props);
      }
      void* pool = NULL;
      int32_t perr = fn_CVPixelBufferPoolCreate(NULL, NULL, attrs, &pool);
      if (perr == 0 && pool) {
        s->pool = pool;
        char pfmt_str[5];
        fourcc_to_str((uint32_t)pfmt, pfmt_str);
        char msg[160];
        snprintf(msg, sizeof msg, "[idroid-vt] created pixelBufferPool %p fmt='%s' %dx%d (align=64)\n",
                 pool, pfmt_str, w, h);
        vt_log(msg);
      } else {
        char msg[128];
        snprintf(msg, sizeof msg, "[idroid-vt] CVPixelBufferPoolCreate failed err=%d fmt=0x%08x\n", perr, pfmt);
        vt_log(msg);
      }
    }
    if (n_fmt) fn_CFRelease(n_fmt);
    if (n_w) fn_CFRelease(n_w);
    if (n_h) fn_CFRelease(n_h);
    if (n_align) fn_CFRelease(n_align);
    if (n_extr) fn_CFRelease(n_extr);
    if (n_extb) fn_CFRelease(n_extb);
    if (io_props) fn_CFRelease(io_props);
    if (attrs) fn_CFRelease(attrs);
  }
  void* ret = s->pool;
  pthread_mutex_unlock(&g_vt_lock);
  return ret;
}

static int32_t my_VTCompressionSessionEncodeFrame(
    void* session,
    void* imageBuffer,
    CMTime_ presentationTimeStamp,
    CMTime_ duration,
    void* frameProperties,
    void* sourceFrameRefCon,
    uint32_t* infoFlagsOut) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  pthread_mutex_unlock(&g_vt_lock);

  if (s) {
    if (host_encode_one_frame(s, imageBuffer, presentationTimeStamp, duration,
                              frameProperties, sourceFrameRefCon, infoFlagsOut, NULL) == 0) {
      return 0;
    }
    if (s->host_only) return kVTInvalidSessionErr;
  }
  return orig_VTCompressionSessionEncodeFrame
             ? orig_VTCompressionSessionEncodeFrame(
                   session, imageBuffer, presentationTimeStamp, duration,
                   frameProperties, sourceFrameRefCon, infoFlagsOut)
             : kVTInvalidSessionErr;
}

static int32_t my_VTCompressionSessionEncodeFrameWithOutputHandler(
    void* session,
    void* imageBuffer,
    CMTime_ presentationTimeStamp,
    CMTime_ duration,
    void* frameProperties,
    uint32_t* infoFlagsOut,
    VTCompressionOutputHandler_ outputHandler) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  pthread_mutex_unlock(&g_vt_lock);

  if (s) {
    if (host_encode_one_frame(s, imageBuffer, presentationTimeStamp, duration,
                              frameProperties, NULL, infoFlagsOut, outputHandler) == 0) {
      return 0;
    }
    if (s->host_only) return kVTInvalidSessionErr;
  }
  return orig_VTCompressionSessionEncodeFrameWithOutputHandler
             ? orig_VTCompressionSessionEncodeFrameWithOutputHandler(
                   session, imageBuffer, presentationTimeStamp, duration,
                   frameProperties, infoFlagsOut, outputHandler)
             : kVTInvalidSessionErr;
}

static int32_t my_VTCompressionSessionCompleteFrames(void* session, CMTime_ completeUntilPTS) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  int is_host = (s != NULL);
  pthread_mutex_unlock(&g_vt_lock);
  if (is_host) return 0;
  return orig_VTCompressionSessionCompleteFrames
             ? orig_VTCompressionSessionCompleteFrames(session, completeUntilPTS)
             : kVTInvalidSessionErr;
}

static void my_VTCompressionSessionInvalidate(void* session) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  int host_only = s ? s->host_only : 0;
  if (s) close_slot_locked(s);
  pthread_mutex_unlock(&g_vt_lock);
  if (host_only) return;
  if (orig_VTCompressionSessionInvalidate) orig_VTCompressionSessionInvalidate(session);
}

static void record_slot_property_locked(HostVtSlot* s, void* propertyKey, void* propertyValue) {
  if (!s || !propertyKey) return;
  uint64_t px = (uint64_t)(uint32_t)s->width * (uint64_t)(uint32_t)s->height;
  uint64_t floor_br = px * 7ULL;
  if (floor_br < 8000000ULL) floor_br = 8000000ULL;
  if (floor_br > 32000000ULL) floor_br = 32000000ULL;
  if (propertyValue && k_AvgBitRateKey && fn_CFEqual && fn_CFNumberGetValue &&
      fn_CFEqual(propertyKey, k_AvgBitRateKey)) {
    double br_d = 0.0;
    int64_t br_i = 0;
    uint32_t new_br = 0;
    if (fn_CFNumberGetValue(propertyValue, 4 /* kCFNumberSInt64Type */, &br_i) &&
        br_i >= 500000LL && br_i <= 80000000LL) {
      new_br = (uint32_t)br_i;
    } else if (fn_CFNumberGetValue(propertyValue, 6 /* kCFNumberFloat64Type */, &br_d) &&
               br_d >= 500000.0 && br_d <= 80000000.0) {
      new_br = (uint32_t)br_d;
    }
    if (new_br > 0) {
      if (new_br < (uint32_t)floor_br) new_br = (uint32_t)floor_br;
      if (new_br != s->bitrate) {
        s->bitrate = new_br;
        s->bitrate_dirty = 1;
      }
    }
  } else if (propertyValue && k_DataRateLimitsKey && fn_CFEqual && fn_CFArrayGetCount &&
             fn_CFArrayGetValueAtIndex && fn_CFNumberGetValue &&
             fn_CFEqual(propertyKey, k_DataRateLimitsKey)) {
    // FigVirtualDisplayProcessor passes [bytes, seconds, ...] (e.g. [1000000, 1, 2, 1e-7]).
    int is_arr = (!fn_CFGetTypeID || !fn_CFArrayGetTypeID) ||
                 (fn_CFGetTypeID(propertyValue) == fn_CFArrayGetTypeID());
    if (is_arr && fn_CFArrayGetCount(propertyValue) >= 2) {
      const void* n_bytes = fn_CFArrayGetValueAtIndex(propertyValue, 0);
      const void* n_secs = fn_CFArrayGetValueAtIndex(propertyValue, 1);
      double bytes_d = 0.0, secs_d = 0.0;
      if (n_bytes && n_secs &&
          fn_CFNumberGetValue(n_bytes, 6 /* kCFNumberFloat64Type */, &bytes_d) &&
          fn_CFNumberGetValue(n_secs, 6 /* kCFNumberFloat64Type */, &secs_d) &&
          bytes_d > 1000.0 && secs_d >= 0.05) {
        double bps = (bytes_d * 8.0) / secs_d;
        if (bps < (double)floor_br) bps = (double)floor_br;
        if (bps > 80000000.0) bps = 80000000.0;
        uint32_t new_br = (uint32_t)bps;
        if (new_br != s->bitrate) {
          s->bitrate = new_br;
          s->bitrate_dirty = 1;
        }
      }
    }
  }
  if (s->host_only && s->session && fn_CFDictionarySetValue && propertyValue) {
    fn_CFDictionarySetValue(s->session, propertyKey, propertyValue);
  }
}

static int32_t my_VTSessionSetProperty(void* session, void* propertyKey, void* propertyValue) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  if (s) {
    record_slot_property_locked(s, propertyKey, propertyValue);
    int host_only = s->host_only;
    pthread_mutex_unlock(&g_vt_lock);
    if (host_only) return 0;
  } else if (is_sw_xfer_session_locked(session)) {
    if (fn_CFDictionarySetValue && propertyKey && propertyValue) {
      fn_CFDictionarySetValue(session, propertyKey, propertyValue);
    }
    pthread_mutex_unlock(&g_vt_lock);
    return 0;
  } else {
    pthread_mutex_unlock(&g_vt_lock);
  }
  return orig_VTSessionSetProperty
             ? orig_VTSessionSetProperty(session, propertyKey, propertyValue)
             : kVTInvalidSessionErr;
}

static int32_t my_VTCompressionSessionSetProperty(void* session, void* propertyKey, void* propertyValue) {
  return my_VTSessionSetProperty(session, propertyKey, propertyValue);
}

static int32_t my_VTSessionSetProperties(void* session, void* propertyDict) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  if (s) {
    if (propertyDict && fn_CFDictionaryGetCount && fn_CFDictionaryGetKeysAndValues) {
      long cnt = fn_CFDictionaryGetCount(propertyDict);
      if (cnt > 0 && cnt <= 64) {
        const void* keys[64];
        const void* vals[64];
        fn_CFDictionaryGetKeysAndValues(propertyDict, keys, vals);
        for (long i = 0; i < cnt; ++i) {
          record_slot_property_locked(s, (void*)keys[i], (void*)vals[i]);
        }
      }
    }
    int host_only = s->host_only;
    pthread_mutex_unlock(&g_vt_lock);
    if (host_only) return 0;
  } else if (is_sw_xfer_session_locked(session)) {
    pthread_mutex_unlock(&g_vt_lock);
    return 0;
  } else {
    pthread_mutex_unlock(&g_vt_lock);
  }
  return orig_VTSessionSetProperties
             ? orig_VTSessionSetProperties(session, propertyDict)
             : kVTInvalidSessionErr;
}

static int32_t my_VTCompressionSessionSetProperties(void* session, void* propertyDict) {
  return my_VTSessionSetProperties(session, propertyDict);
}

static int32_t my_VTSessionSetBooleanProperty(void* session, void* propertyKey, uint8_t booleanValue) {
  const void* val = booleanValue ? k_CFBooleanTrue : k_CFBooleanFalse;
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  if (s) {
    if (val) record_slot_property_locked(s, propertyKey, (void*)val);
    int host_only = s->host_only;
    pthread_mutex_unlock(&g_vt_lock);
    if (host_only) return 0;
  } else if (is_sw_xfer_session_locked(session)) {
    if (val && propertyKey && fn_CFDictionarySetValue) {
      fn_CFDictionarySetValue(session, propertyKey, val);
    }
    pthread_mutex_unlock(&g_vt_lock);
    return 0;
  } else {
    pthread_mutex_unlock(&g_vt_lock);
  }
  return orig_VTSessionSetBooleanProperty
             ? orig_VTSessionSetBooleanProperty(session, propertyKey, booleanValue)
             : kVTInvalidSessionErr;
}

static int32_t my_VTSessionCopyProperty(void* session, void* propertyKey, void* allocator, void** propertyValueOut) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  if (s && s->host_only) {
    if (propertyValueOut) *propertyValueOut = NULL;
    if (propertyKey && s->session && fn_CFDictionaryGetValue && fn_CFRetain) {
      const void* v = fn_CFDictionaryGetValue(s->session, propertyKey);
      if (v) {
        fn_CFRetain(v);
        if (propertyValueOut) *propertyValueOut = (void*)v;
        pthread_mutex_unlock(&g_vt_lock);
        return 0;
      }
    }
    if (propertyKey && fn_CFEqual) {
      if (k_NumPendingFramesKey && fn_CFEqual(propertyKey, k_NumPendingFramesKey) && fn_CFNumberCreate) {
        int32_t zero = 0;
        const void* num = fn_CFNumberCreate(allocator, 3 /* kCFNumberSInt32Type */, &zero);
        if (propertyValueOut) *propertyValueOut = (void*)num;
        else if (num && fn_CFRelease) fn_CFRelease(num);
        pthread_mutex_unlock(&g_vt_lock);
        return 0;
      }
      if (k_UsingHwAccelKey && fn_CFEqual(propertyKey, k_UsingHwAccelKey) && k_CFBooleanTrue && fn_CFRetain) {
        fn_CFRetain(k_CFBooleanTrue);
        if (propertyValueOut) *propertyValueOut = (void*)k_CFBooleanTrue;
        pthread_mutex_unlock(&g_vt_lock);
        return 0;
      }
      if (k_AvgBitRateKey && fn_CFEqual(propertyKey, k_AvgBitRateKey) && fn_CFNumberCreate) {
        int64_t br = (int64_t)s->bitrate;
        const void* num = fn_CFNumberCreate(allocator, 4 /* kCFNumberSInt64Type */, &br);
        if (propertyValueOut) *propertyValueOut = (void*)num;
        else if (num && fn_CFRelease) fn_CFRelease(num);
        pthread_mutex_unlock(&g_vt_lock);
        return 0;
      }
    }
    pthread_mutex_unlock(&g_vt_lock);
    return kVTPropertyNotSupportedErr;
  }
  if (is_sw_xfer_session_locked(session)) {
    if (propertyValueOut) *propertyValueOut = NULL;
    if (propertyKey && fn_CFDictionaryGetValue && fn_CFRetain) {
      const void* v = fn_CFDictionaryGetValue(session, propertyKey);
      if (v) {
        fn_CFRetain(v);
        if (propertyValueOut) *propertyValueOut = (void*)v;
        pthread_mutex_unlock(&g_vt_lock);
        return 0;
      }
    }
    pthread_mutex_unlock(&g_vt_lock);
    return kVTPropertyNotSupportedErr;
  }
  pthread_mutex_unlock(&g_vt_lock);
  return orig_VTSessionCopyProperty
             ? orig_VTSessionCopyProperty(session, propertyKey, allocator, propertyValueOut)
             : kVTInvalidSessionErr;
}

static int32_t my_VTCompressionSessionCopyProperty(void* session, void* propertyKey, void* allocator, void** propertyValueOut) {
  return my_VTSessionCopyProperty(session, propertyKey, allocator, propertyValueOut);
}

static int32_t my_VTSessionCopySupportedPropertyDictionary(void* session, void** supportedPropertyDictionaryOut) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  if (s && s->host_only) {
    pthread_mutex_unlock(&g_vt_lock);
    if (supportedPropertyDictionaryOut && fn_CFDictionaryCreateMutable) {
      *supportedPropertyDictionaryOut = fn_CFDictionaryCreateMutable(
          NULL, 0, k_CFTypeDictKeyCallBacks, k_CFTypeDictValueCallBacks);
      return *supportedPropertyDictionaryOut ? 0 : kVTParameterErr;
    }
    return 0;
  }
  pthread_mutex_unlock(&g_vt_lock);
  return orig_VTSessionCopySupportedPropertyDictionary
             ? orig_VTSessionCopySupportedPropertyDictionary(session, supportedPropertyDictionaryOut)
             : kVTInvalidSessionErr;
}

static int32_t my_VTCompressionSessionCopySupportedPropertyDictionary(void* session, void** supportedPropertyDictionaryOut) {
  return my_VTSessionCopySupportedPropertyDictionary(session, supportedPropertyDictionaryOut);
}

static int32_t my_VTSessionCopySerializableProperties(void* session, void* allocator, void** dictionaryOut) {
  pthread_mutex_lock(&g_vt_lock);
  HostVtSlot* s = find_slot(session);
  if (s && s->host_only) {
    pthread_mutex_unlock(&g_vt_lock);
    if (dictionaryOut && fn_CFDictionaryCreateMutable) {
      *dictionaryOut = fn_CFDictionaryCreateMutable(
          NULL, 0, k_CFTypeDictKeyCallBacks, k_CFTypeDictValueCallBacks);
    }
    return 0;
  }
  pthread_mutex_unlock(&g_vt_lock);
  return orig_VTSessionCopySerializableProperties
             ? orig_VTSessionCopySerializableProperties(session, allocator, dictionaryOut)
             : kVTInvalidSessionErr;
}

static int32_t my_VTCompressionSessionCopySerializableProperties(void* session, void* allocator, void** dictionaryOut) {
  return my_VTSessionCopySerializableProperties(session, allocator, dictionaryOut);
}

static int32_t sw_pixel_transfer(void* srcBuf, void* dstBuf) {
  if (!srcBuf || !dstBuf || !ensure_media_syms()) return kVTParameterErr;

  void* s_surf = fn_CVPixelBufferGetIOSurface ? fn_CVPixelBufferGetIOSurface(srcBuf) : NULL;
  void* d_surf = fn_CVPixelBufferGetIOSurface ? fn_CVPixelBufferGetIOSurface(dstBuf) : NULL;
  uint32_t s_fmt = fn_CVPixelBufferGetPixelFormatType(srcBuf);
  uint32_t d_fmt = fn_CVPixelBufferGetPixelFormatType(dstBuf);
  if (!s_fmt && s_surf && fn_IOSurfaceGetPixelFormat) s_fmt = fn_IOSurfaceGetPixelFormat(s_surf);
  if (!d_fmt && d_surf && fn_IOSurfaceGetPixelFormat) d_fmt = fn_IOSurfaceGetPixelFormat(d_surf);

  size_t sw = fn_CVPixelBufferGetWidth(srcBuf);
  size_t sh = fn_CVPixelBufferGetHeight(srcBuf);
  size_t dw = fn_CVPixelBufferGetWidth(dstBuf);
  size_t dh = fn_CVPixelBufferGetHeight(dstBuf);
  size_t cw = (sw < dw) ? sw : dw;
  size_t ch = (sh < dh) ? sh : dh;
  if (cw < 2 || ch < 2) return kVTParameterErr;

  const uint32_t k420f = 0x34323066U;
  const uint32_t k420v = 0x34323076U;
  const uint32_t kBGRA = 0x42475241U;
  const uint32_t kRGBA = 0x52474241U;
  const uint32_t kABGR = 0x41424752U;

  if (s_surf && fn_IOSurfaceLock) (void)fn_IOSurfaceLock(s_surf, 1U, NULL);
  if (d_surf && fn_IOSurfaceLock) (void)fn_IOSurfaceLock(d_surf, 0U, NULL);
  int s_locked = (fn_CVPixelBufferLockBaseAddress(srcBuf, 1ULL) == 0);
  int d_locked = (fn_CVPixelBufferLockBaseAddress(dstBuf, 0ULL) == 0);

  int32_t rc = kVTPropertyNotSupportedErr;
  int s_rgb = (s_fmt == kBGRA || s_fmt == kRGBA || s_fmt == kABGR || s_fmt == 32U);
  int d_rgb = (d_fmt == kBGRA || d_fmt == kRGBA || d_fmt == kABGR || d_fmt == 32U);
  int s_nv12 = (s_fmt == k420f || s_fmt == k420v);
  int d_nv12 = (d_fmt == k420f || d_fmt == k420v);

  if (s_rgb && d_nv12) {
    const uint8_t* rgb = (s_locked && fn_CVPixelBufferGetBaseAddress)
                             ? (const uint8_t*)fn_CVPixelBufferGetBaseAddress(srcBuf)
                             : NULL;
    size_t s_bpr = (s_locked && fn_CVPixelBufferGetBytesPerRow) ? fn_CVPixelBufferGetBytesPerRow(srcBuf) : 0;
    if (!rgb && s_surf && fn_IOSurfaceGetBaseAddress && fn_IOSurfaceGetBytesPerRow) {
      rgb = (const uint8_t*)fn_IOSurfaceGetBaseAddress(s_surf);
      s_bpr = fn_IOSurfaceGetBytesPerRow(s_surf);
    }
    uint8_t* dy = (d_locked && fn_CVPixelBufferGetBaseAddressOfPlane)
                      ? (uint8_t*)fn_CVPixelBufferGetBaseAddressOfPlane(dstBuf, 0)
                      : NULL;
    uint8_t* duv = (d_locked && fn_CVPixelBufferGetBaseAddressOfPlane)
                       ? (uint8_t*)fn_CVPixelBufferGetBaseAddressOfPlane(dstBuf, 1)
                       : NULL;
    size_t dy_bpr = (d_locked && fn_CVPixelBufferGetBytesPerRowOfPlane)
                        ? fn_CVPixelBufferGetBytesPerRowOfPlane(dstBuf, 0)
                        : 0;
    size_t duv_bpr = (d_locked && fn_CVPixelBufferGetBytesPerRowOfPlane)
                         ? fn_CVPixelBufferGetBytesPerRowOfPlane(dstBuf, 1)
                         : 0;
    if ((!dy || !duv) && d_surf && fn_IOSurfaceGetBaseAddressOfPlane && fn_IOSurfaceGetBytesPerRowOfPlane) {
      dy = (uint8_t*)fn_IOSurfaceGetBaseAddressOfPlane(d_surf, 0);
      duv = (uint8_t*)fn_IOSurfaceGetBaseAddressOfPlane(d_surf, 1);
      dy_bpr = fn_IOSurfaceGetBytesPerRowOfPlane(d_surf, 0);
      duv_bpr = fn_IOSurfaceGetBytesPerRowOfPlane(d_surf, 1);
    }
    if (rgb && dy && duv && s_bpr >= cw * 4U && dy_bpr >= cw && duv_bpr >= cw) {
      if (s_fmt == kRGBA || s_fmt == kABGR) {
        convert_rgba_to_nv12_strided(rgb, s_bpr, dy, dy_bpr, duv, duv_bpr, (int32_t)cw, (int32_t)ch);
      } else {
        convert_bgra_to_nv12_strided(rgb, s_bpr, dy, dy_bpr, duv, duv_bpr, (int32_t)cw, (int32_t)ch);
      }
      rc = 0;
    }
  } else if (s_rgb && d_rgb) {
    const uint8_t* sp = (s_locked && fn_CVPixelBufferGetBaseAddress)
                            ? (const uint8_t*)fn_CVPixelBufferGetBaseAddress(srcBuf)
                            : NULL;
    size_t s_bpr = (s_locked && fn_CVPixelBufferGetBytesPerRow) ? fn_CVPixelBufferGetBytesPerRow(srcBuf) : 0;
    uint8_t* dp = (d_locked && fn_CVPixelBufferGetBaseAddress)
                      ? (uint8_t*)fn_CVPixelBufferGetBaseAddress(dstBuf)
                      : NULL;
    size_t d_bpr = (d_locked && fn_CVPixelBufferGetBytesPerRow) ? fn_CVPixelBufferGetBytesPerRow(dstBuf) : 0;
    if (sp && dp && s_bpr >= cw * 4U && d_bpr >= cw * 4U) {
      for (size_t r = 0; r < ch; ++r) {
        memcpy(dp + r * d_bpr, sp + r * s_bpr, cw * 4U);
      }
      rc = 0;
    }
  } else if (s_nv12 && d_nv12) {
    const uint8_t* sy = (s_locked && fn_CVPixelBufferGetBaseAddressOfPlane)
                            ? (const uint8_t*)fn_CVPixelBufferGetBaseAddressOfPlane(srcBuf, 0)
                            : NULL;
    const uint8_t* suv = (s_locked && fn_CVPixelBufferGetBaseAddressOfPlane)
                             ? (const uint8_t*)fn_CVPixelBufferGetBaseAddressOfPlane(srcBuf, 1)
                             : NULL;
    size_t sy_bpr = (s_locked && fn_CVPixelBufferGetBytesPerRowOfPlane) ? fn_CVPixelBufferGetBytesPerRowOfPlane(srcBuf, 0) : 0;
    size_t suv_bpr = (s_locked && fn_CVPixelBufferGetBytesPerRowOfPlane) ? fn_CVPixelBufferGetBytesPerRowOfPlane(srcBuf, 1) : 0;
    uint8_t* dy = (d_locked && fn_CVPixelBufferGetBaseAddressOfPlane)
                      ? (uint8_t*)fn_CVPixelBufferGetBaseAddressOfPlane(dstBuf, 0)
                      : NULL;
    uint8_t* duv = (d_locked && fn_CVPixelBufferGetBaseAddressOfPlane)
                       ? (uint8_t*)fn_CVPixelBufferGetBaseAddressOfPlane(dstBuf, 1)
                       : NULL;
    size_t dy_bpr = (d_locked && fn_CVPixelBufferGetBytesPerRowOfPlane) ? fn_CVPixelBufferGetBytesPerRowOfPlane(dstBuf, 0) : 0;
    size_t duv_bpr = (d_locked && fn_CVPixelBufferGetBytesPerRowOfPlane) ? fn_CVPixelBufferGetBytesPerRowOfPlane(dstBuf, 1) : 0;
    if (sy && suv && dy && duv && sy_bpr >= cw && dy_bpr >= cw && suv_bpr >= cw && duv_bpr >= cw) {
      for (size_t r = 0; r < ch; ++r) memcpy(dy + r * dy_bpr, sy + r * sy_bpr, cw);
      for (size_t r = 0; r < (ch >> 1); ++r) memcpy(duv + r * duv_bpr, suv + r * suv_bpr, cw);
      rc = 0;
    }
  }

  if (d_locked) (void)fn_CVPixelBufferUnlockBaseAddress(dstBuf, 0ULL);
  if (s_locked) (void)fn_CVPixelBufferUnlockBaseAddress(srcBuf, 1ULL);
  if (d_surf && fn_IOSurfaceUnlock) (void)fn_IOSurfaceUnlock(d_surf, 0U, NULL);
  if (s_surf && fn_IOSurfaceUnlock) (void)fn_IOSurfaceUnlock(s_surf, 1U, NULL);

  if (rc == 0 && !g_sw_xfer_logged) {
    g_sw_xfer_logged = 1;
    char sf[5], df[5], msg[192];
    fourcc_to_str(s_fmt, sf);
    fourcc_to_str(d_fmt, df);
    snprintf(msg, sizeof msg, "[idroid-vt] sw VTPixelTransferSession active ('%s' %zux%zu -> '%s' %zux%zu)\n",
             sf, sw, sh, df, dw, dh);
    vt_log(msg);
  }
  return rc;
}

static int32_t my_VTPixelTransferSessionCreate(void* allocator, void** pixelTransferSessionOut) {
  if (!pixelTransferSessionOut) return kVTParameterErr;
  *pixelTransferSessionOut = NULL;
  if (orig_VTPixelTransferSessionCreate) {
    int32_t rc = orig_VTPixelTransferSessionCreate(allocator, pixelTransferSessionOut);
    if (rc == 0 && *pixelTransferSessionOut != NULL) return 0;
  }
  if (!ensure_media_syms()) return kVTInvalidSessionErr;
  void* cf_xfer = fn_CFDictionaryCreateMutable(
      NULL, 0, k_CFTypeDictKeyCallBacks, k_CFTypeDictValueCallBacks);
  if (!cf_xfer) return kVTInvalidSessionErr;
  pthread_mutex_lock(&g_vt_lock);
  for (int i = 0; i < MAX_XFER_SLOTS; ++i) {
    if (!g_sw_xfer_sessions[i]) {
      g_sw_xfer_sessions[i] = cf_xfer;
      break;
    }
  }
  pthread_mutex_unlock(&g_vt_lock);
  *pixelTransferSessionOut = cf_xfer;
  vt_log("[idroid-vt] created software VTPixelTransferSession\n");
  return 0;
}

static void my_VTPixelTransferSessionInvalidate(void* session) {
  if (!session) return;
  int was_sw = 0;
  pthread_mutex_lock(&g_vt_lock);
  for (int i = 0; i < MAX_XFER_SLOTS; ++i) {
    if (g_sw_xfer_sessions[i] == session) {
      g_sw_xfer_sessions[i] = NULL;
      was_sw = 1;
    }
  }
  pthread_mutex_unlock(&g_vt_lock);
  if (was_sw) return;
  if (orig_VTPixelTransferSessionInvalidate) orig_VTPixelTransferSessionInvalidate(session);
}

static int32_t my_VTPixelTransferSessionTransferImage(void* session, void* srcBuf, void* dstBuf) {
  int is_sw = 0;
  pthread_mutex_lock(&g_vt_lock);
  is_sw = is_sw_xfer_session_locked(session);
  pthread_mutex_unlock(&g_vt_lock);

  if (!is_sw && orig_VTPixelTransferSessionTransferImage) {
    int32_t rc = orig_VTPixelTransferSessionTransferImage(session, srcBuf, dstBuf);
    if (rc == 0) return 0;
  }
  return sw_pixel_transfer(srcBuf, dstBuf);
}

typedef struct {
  uint64_t target_va;
  uint64_t replace_va;
  uint64_t orig_va;
} VtHookEntry;

typedef struct {
  uint64_t count;
  uint64_t entries_addr;
} VtHookBatch;

__attribute__((constructor))
static void idroid_vt_init(void) {
  void* h_vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
  if (!h_vt) {
    vt_log("[idroid-vt] ERROR: dlopen(VideoToolbox) failed\n");
    return;
  }

  struct {
    const char* name;
    void* replace_fn;
    void** orig_slot;
  } specs[22] = {
      { "VTCompressionSessionCreate", (void*)my_VTCompressionSessionCreate, (void**)&orig_VTCompressionSessionCreate },
      { "VTCompressionSessionCreateWithOptions", (void*)my_VTCompressionSessionCreateWithOptions, (void**)&orig_VTCompressionSessionCreateWithOptions },
      { "VTCompressionSessionPrepareToEncodeFrames", (void*)my_VTCompressionSessionPrepareToEncodeFrames, (void**)&orig_VTCompressionSessionPrepareToEncodeFrames },
      { "VTCompressionSessionGetPixelBufferPool", (void*)my_VTCompressionSessionGetPixelBufferPool, (void**)&orig_VTCompressionSessionGetPixelBufferPool },
      { "VTCompressionSessionEncodeFrame", (void*)my_VTCompressionSessionEncodeFrame, (void**)&orig_VTCompressionSessionEncodeFrame },
      { "VTCompressionSessionEncodeFrameWithOutputHandler", (void*)my_VTCompressionSessionEncodeFrameWithOutputHandler, (void**)&orig_VTCompressionSessionEncodeFrameWithOutputHandler },
      { "VTCompressionSessionCompleteFrames", (void*)my_VTCompressionSessionCompleteFrames, (void**)&orig_VTCompressionSessionCompleteFrames },
      { "VTCompressionSessionInvalidate", (void*)my_VTCompressionSessionInvalidate, (void**)&orig_VTCompressionSessionInvalidate },
      { "VTCompressionSessionSetProperty", (void*)my_VTCompressionSessionSetProperty, (void**)&orig_VTCompressionSessionSetProperty },
      { "VTCompressionSessionSetProperties", (void*)my_VTCompressionSessionSetProperties, (void**)&orig_VTCompressionSessionSetProperties },
      { "VTCompressionSessionCopyProperty", (void*)my_VTCompressionSessionCopyProperty, (void**)&orig_VTCompressionSessionCopyProperty },
      { "VTCompressionSessionCopySupportedPropertyDictionary", (void*)my_VTCompressionSessionCopySupportedPropertyDictionary, (void**)&orig_VTCompressionSessionCopySupportedPropertyDictionary },
      { "VTCompressionSessionCopySerializableProperties", (void*)my_VTCompressionSessionCopySerializableProperties, (void**)&orig_VTCompressionSessionCopySerializableProperties },
      { "VTSessionSetProperty", (void*)my_VTSessionSetProperty, (void**)&orig_VTSessionSetProperty },
      { "VTSessionSetProperties", (void*)my_VTSessionSetProperties, (void**)&orig_VTSessionSetProperties },
      { "VTSessionSetBooleanProperty", (void*)my_VTSessionSetBooleanProperty, (void**)&orig_VTSessionSetBooleanProperty },
      { "VTSessionCopyProperty", (void*)my_VTSessionCopyProperty, (void**)&orig_VTSessionCopyProperty },
      { "VTSessionCopySupportedPropertyDictionary", (void*)my_VTSessionCopySupportedPropertyDictionary, (void**)&orig_VTSessionCopySupportedPropertyDictionary },
      { "VTSessionCopySerializableProperties", (void*)my_VTSessionCopySerializableProperties, (void**)&orig_VTSessionCopySerializableProperties },
      { "VTPixelTransferSessionCreate", (void*)my_VTPixelTransferSessionCreate, (void**)&orig_VTPixelTransferSessionCreate },
      { "VTPixelTransferSessionInvalidate", (void*)my_VTPixelTransferSessionInvalidate, (void**)&orig_VTPixelTransferSessionInvalidate },
      { "VTPixelTransferSessionTransferImage", (void*)my_VTPixelTransferSessionTransferImage, (void**)&orig_VTPixelTransferSessionTransferImage },
  };

  VtHookEntry entries[22];
  memset(entries, 0, sizeof entries);
  for (int i = 0; i < 22; ++i) {
    void* sym = dlsym(h_vt, specs[i].name);
    entries[i].target_va = (uint64_t)sym;
    entries[i].replace_va = (uint64_t)specs[i].replace_fn;
    entries[i].orig_va = 0;
  }

  VtHookBatch batch = { 22ULL, (uint64_t)entries };
  long rc = idroid_mac_syscall("iDroidVT", 1, &batch);
  for (int i = 0; i < 22; ++i) {
    if (entries[i].orig_va) {
      *specs[i].orig_slot = (void*)entries[i].orig_va;
    }
  }

  char msg[160];
  snprintf(msg, sizeof msg, "[idroid-vt] arm64e inline cache hooks installed (%ld/22)\n", rc);
  vt_log(msg);
}

__attribute__((visibility("default")))
int idroid_vt_bridge_version(void) {
  return 200;
}
