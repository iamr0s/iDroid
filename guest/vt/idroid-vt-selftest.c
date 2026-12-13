// SPDX-License-Identifier: GPL-3.0-or-later

// End-to-end arm64e guest self-test for CarPlay VideoToolbox -> HostVideoEncoder bridge.
// Exercises:
//  1. kernel/proc.cpp guest_env() automatic DYLD_INSERT_LIBRARIES=/usr/libexec/idroid-vt.dylib
//     injection via execve() into an arm64e executable (cpusubtype=0x80000002, ptr_fmt=12).
//  2. iOS 27 arm64e dyld loading idroid-vt.dylib and applying __DATA,__interpose on VideoToolbox.
//  3. VTCompressionSessionCreate(1280x720, 'avc1'), VTSessionSetProperty(AverageBitRate),
//     VTCompressionSessionGetPixelBufferPool(), encoding both '420f' pool buffers and 'BGRA'
//     pixel buffers (via callback and block outputHandler), and verifying valid H.264
//     CMSampleBuffers returned from Android MediaCodec on 127.0.0.1:27049.

#include <stddef.h>
#include <stdint.h>

int printf(const char*, ...);
int execve(const char*, char* const[], char* const[]);
void* dlopen(const char*, int);
void* dlsym(void*, const char*);
void* memset(void*, int, size_t);

typedef struct {
  int64_t value;
  int32_t timescale;
  uint32_t flags;
  int64_t epoch;
} CMTime_;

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

extern int32_t VTCompressionSessionCreate(
    void* allocator,
    int32_t width,
    int32_t height,
    uint32_t codecType,
    void* encoderSpecification,
    void* sourceImageBufferAttributes,
    void* compressedDataAllocator,
    VTCompressionOutputCallback_ outputCallback,
    void* outputCallbackRefCon,
    void** compressionSessionOut);
extern int32_t VTCompressionSessionPrepareToEncodeFrames(void* session);
extern void* VTCompressionSessionGetPixelBufferPool(void* session);
extern int32_t VTCompressionSessionEncodeFrame(
    void* session,
    void* imageBuffer,
    CMTime_ presentationTimeStamp,
    CMTime_ duration,
    void* frameProperties,
    void* sourceFrameRefCon,
    uint32_t* infoFlagsOut);
extern int32_t VTCompressionSessionEncodeFrameWithOutputHandler(
    void* session,
    void* imageBuffer,
    CMTime_ presentationTimeStamp,
    CMTime_ duration,
    void* frameProperties,
    uint32_t* infoFlagsOut,
    VTCompressionOutputHandler_ outputHandler);
extern int32_t VTCompressionSessionCompleteFrames(void* session, CMTime_ completeUntilPTS);
extern void VTCompressionSessionInvalidate(void* session);
extern int32_t VTSessionSetProperty(void* session, void* propertyKey, void* propertyValue);

static int g_cb_frames = 0;
static size_t g_total_encoded_bytes = 0;
static size_t (*fn_CMSampleBufferGetTotalSampleSize)(void*) = NULL;
static void* (*fn_CMSampleBufferGetFormatDescription)(void*) = NULL;

static void on_encoded(void* refcon, void* frameRef, int32_t status, uint32_t flags, void* sbuf) {
  (void)refcon;
  (void)frameRef;
  (void)flags;
  if (status == 0 && sbuf) {
    size_t sz = fn_CMSampleBufferGetTotalSampleSize ? fn_CMSampleBufferGetTotalSampleSize(sbuf) : 0;
    void* fdesc = fn_CMSampleBufferGetFormatDescription ? fn_CMSampleBufferGetFormatDescription(sbuf) : NULL;
    printf("[vt-selftest] callback status=%d sbuf=%p bytes=%zu fmt=%p\n", status, sbuf, sz, fdesc);
    if (sz > 0 && fdesc != NULL) {
      g_cb_frames++;
      g_total_encoded_bytes += sz;
    }
  } else {
    printf("[vt-selftest] callback FAILED status=%d sbuf=%p\n", status, sbuf);
  }
}

int main(int argc, char** argv, char** envp) {
  if (argc < 2) {
    char* args[3] = { (char*)"/usr/libexec/idroid-vt-selftest", (char*)"--worker", NULL };
    execve("/usr/libexec/idroid-vt-selftest", args, envp);
    printf("VT_SELFTEST_FAIL execve\n");
    return 10;
  }

  void* h_cf = dlopen("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation", 1);
  void* h_cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", 1);
  void* h_cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", 1);
  void* h_vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", 1);
  if (!h_cf || !h_cv || !h_cm || !h_vt) {
    printf("VT_SELFTEST_FAIL dlopen\n");
    return 11;
  }

  void (*fn_CFRelease)(const void*) = (void (*)(const void*))dlsym(h_cf, "CFRelease");
  const void* (*fn_CFNumberCreate)(void*, long, const void*) =
      (const void* (*)(void*, long, const void*))dlsym(h_cf, "CFNumberCreate");
  int32_t (*fn_CVPixelBufferPoolCreatePixelBuffer)(void*, void*, void**) =
      (int32_t (*)(void*, void*, void**))dlsym(h_cv, "CVPixelBufferPoolCreatePixelBuffer");
  int32_t (*fn_CVPixelBufferCreate)(void*, size_t, size_t, uint32_t, void*, void**) =
      (int32_t (*)(void*, size_t, size_t, uint32_t, void*, void**))dlsym(h_cv, "CVPixelBufferCreate");
  int32_t (*fn_CVPixelBufferLockBaseAddress)(void*, uint64_t) =
      (int32_t (*)(void*, uint64_t))dlsym(h_cv, "CVPixelBufferLockBaseAddress");
  int32_t (*fn_CVPixelBufferUnlockBaseAddress)(void*, uint64_t) =
      (int32_t (*)(void*, uint64_t))dlsym(h_cv, "CVPixelBufferUnlockBaseAddress");
  void* (*fn_CVPixelBufferGetBaseAddress)(void*) =
      (void* (*)(void*))dlsym(h_cv, "CVPixelBufferGetBaseAddress");
  size_t (*fn_CVPixelBufferGetBytesPerRow)(void*) =
      (size_t (*)(void*))dlsym(h_cv, "CVPixelBufferGetBytesPerRow");
  void* (*fn_CVPixelBufferGetBaseAddressOfPlane)(void*, size_t) =
      (void* (*)(void*, size_t))dlsym(h_cv, "CVPixelBufferGetBaseAddressOfPlane");
  size_t (*fn_CVPixelBufferGetBytesPerRowOfPlane)(void*, size_t) =
      (size_t (*)(void*, size_t))dlsym(h_cv, "CVPixelBufferGetBytesPerRowOfPlane");
  fn_CMSampleBufferGetTotalSampleSize = (size_t (*)(void*))dlsym(h_cm, "CMSampleBufferGetTotalSampleSize");
  fn_CMSampleBufferGetFormatDescription = (void* (*)(void*))dlsym(h_cm, "CMSampleBufferGetFormatDescription");

  void* sess = NULL;
  int32_t err = VTCompressionSessionCreate(
      NULL, 1280, 720, 0x61766331U /* 'avc1' */,
      NULL, NULL, NULL, on_encoded, NULL, &sess);
  printf("[vt-selftest] VTCompressionSessionCreate err=%d sess=%p\n", err, sess);
  if (err != 0 || !sess) {
    printf("VT_SELFTEST_FAIL create err=%d\n", err);
    return 12;
  }

  const void** pAvgKey = (const void**)dlsym(h_vt, "kVTCompressionPropertyKey_AverageBitRate");
  if (pAvgKey && *pAvgKey && fn_CFNumberCreate) {
    int64_t br = 8000000LL;
    const void* num = fn_CFNumberCreate(NULL, 4, &br);
    int32_t perr = VTSessionSetProperty(sess, (void*)*pAvgKey, (void*)num);
    printf("[vt-selftest] VTSessionSetProperty(AverageBitRate) err=%d\n", perr);
    if (num) fn_CFRelease(num);
  }

  (void)VTCompressionSessionPrepareToEncodeFrames(sess);

  // 1. Test CVPixelBufferPool ('420f') frame
  void* pool = VTCompressionSessionGetPixelBufferPool(sess);
  printf("[vt-selftest] pool=%p\n", pool);
  if (!pool || !fn_CVPixelBufferPoolCreatePixelBuffer) {
    printf("VT_SELFTEST_FAIL pool null\n");
    return 13;
  }
  void* nv12_pb = NULL;
  int32_t perr = fn_CVPixelBufferPoolCreatePixelBuffer(NULL, pool, &nv12_pb);
  if (perr != 0 || !nv12_pb) {
    printf("VT_SELFTEST_FAIL pool alloc err=%d\n", perr);
    return 14;
  }
  fn_CVPixelBufferLockBaseAddress(nv12_pb, 0);
  uint8_t* y0 = (uint8_t*)fn_CVPixelBufferGetBaseAddressOfPlane(nv12_pb, 0);
  uint8_t* uv0 = (uint8_t*)fn_CVPixelBufferGetBaseAddressOfPlane(nv12_pb, 1);
  size_t bpr0 = fn_CVPixelBufferGetBytesPerRowOfPlane(nv12_pb, 0);
  size_t bpr1 = fn_CVPixelBufferGetBytesPerRowOfPlane(nv12_pb, 1);
  if (y0) memset(y0, 0x90, bpr0 * 720);
  if (uv0) memset(uv0, 0x80, bpr1 * 360);
  fn_CVPixelBufferUnlockBaseAddress(nv12_pb, 0);

  CMTime_ pts1 = { 0, 60, 1, 0 };
  CMTime_ dur = { 1, 60, 1, 0 };
  uint32_t flagsOut = 0;
  err = VTCompressionSessionEncodeFrame(sess, nv12_pb, pts1, dur, NULL, NULL, &flagsOut);
  fn_CFRelease(nv12_pb);
  if (err != 0) {
    printf("VT_SELFTEST_FAIL encode_nv12 err=%d\n", err);
    return 15;
  }

  // 2. Test 'BGRA' frame (matches FigVirtualDisplayProcessor wirelessdisplay_writeback_pixel_format=BGRA)
  void* bgra_pb = NULL;
  err = fn_CVPixelBufferCreate(NULL, 1280, 720, 0x42475241U /* 'BGRA' */, NULL, &bgra_pb);
  if (err != 0 || !bgra_pb) {
    printf("VT_SELFTEST_FAIL bgra alloc err=%d\n", err);
    return 16;
  }
  fn_CVPixelBufferLockBaseAddress(bgra_pb, 0);
  uint8_t* bgra_ptr = (uint8_t*)fn_CVPixelBufferGetBaseAddress(bgra_pb);
  size_t bgra_bpr = fn_CVPixelBufferGetBytesPerRow(bgra_pb);
  if (bgra_ptr) {
    for (int y = 0; y < 720; ++y) {
      uint8_t* row = bgra_ptr + (size_t)y * bgra_bpr;
      for (int x = 0; x < 1280; ++x) {
        row[x * 4 + 0] = (uint8_t)(x & 0xFF);
        row[x * 4 + 1] = (uint8_t)(y & 0xFF);
        row[x * 4 + 2] = 0x40;
        row[x * 4 + 3] = 0xFF;
      }
    }
  }
  fn_CVPixelBufferUnlockBaseAddress(bgra_pb, 0);

  CMTime_ pts2 = { 1, 60, 1, 0 };
  err = VTCompressionSessionEncodeFrame(sess, bgra_pb, pts2, dur, NULL, NULL, &flagsOut);
  if (err != 0) {
    printf("VT_SELFTEST_FAIL encode_bgra err=%d\n", err);
    return 17;
  }

  // 3. Test block-based VTCompressionSessionEncodeFrameWithOutputHandler
  __block int block_ok = 0;
  CMTime_ pts3 = { 2, 60, 1, 0 };
  err = VTCompressionSessionEncodeFrameWithOutputHandler(
      sess, bgra_pb, pts3, dur, NULL, &flagsOut,
      ^(int32_t st, uint32_t inf, void* sb) {
        (void)inf;
        size_t sz = (st == 0 && sb && fn_CMSampleBufferGetTotalSampleSize)
                        ? fn_CMSampleBufferGetTotalSampleSize(sb)
                        : 0;
        printf("[vt-selftest] blockHandler status=%d bytes=%zu\n", st, sz);
        if (st == 0 && sz > 0) {
          block_ok = 1;
          g_total_encoded_bytes += sz;
        }
      });
  fn_CFRelease(bgra_pb);
  if (err != 0 || !block_ok) {
    printf("VT_SELFTEST_FAIL encode_block err=%d block_ok=%d\n", err, block_ok);
    return 18;
  }

  (void)VTCompressionSessionCompleteFrames(sess, pts3);
  VTCompressionSessionInvalidate(sess);
  fn_CFRelease(sess);

  // 4. Test intra-cache VideoToolbox entry point directly via dlsym(h_vt, "VTCompressionSessionCreateWithOptions")
  // at 2560x1440 BGRA + DataRateLimits + NumberOfPendingFrames (exact airplayd FigVirtualDisplayProcessor path).
  typedef int32_t (*fn_CreateWithOptions_t)(void*, int32_t, int32_t, uint32_t, void*, void*, void*,
                                            VTCompressionOutputCallback_, void*, void*, void**);
  typedef int32_t (*fn_CopyProp_t)(void*, void*, void*, void**);
  fn_CreateWithOptions_t pCreateOpts = (fn_CreateWithOptions_t)dlsym(h_vt, "VTCompressionSessionCreateWithOptions");
  fn_CopyProp_t pCopyProp = (fn_CopyProp_t)dlsym(h_vt, "VTSessionCopyProperty");
  const void* (*fn_CFArrayCreate)(void*, const void**, long, const void*) =
      (const void* (*)(void*, const void**, long, const void*))dlsym(h_cf, "CFArrayCreate");
  const void* kArrCb = dlsym(h_cf, "kCFTypeArrayCallBacks");

  if (!pCreateOpts || !pCopyProp) {
    printf("VT_SELFTEST_FAIL dlsym CreateWithOptions\n");
    return 20;
  }
  void* sess2k = NULL;
  err = pCreateOpts(NULL, 2560, 1440, 0x61766331U, NULL, NULL, NULL, on_encoded, NULL, NULL, &sess2k);
  printf("[vt-selftest] CreateWithOptions(2560x1440) err=%d sess=%p\n", err, sess2k);
  if (err != 0 || !sess2k) {
    printf("VT_SELFTEST_FAIL CreateWithOptions 2560x1440 err=%d\n", err);
    return 21;
  }
  const void** pDrlKey = (const void**)dlsym(h_vt, "kVTCompressionPropertyKey_DataRateLimits");
  if (pDrlKey && *pDrlKey && fn_CFArrayCreate && fn_CFNumberCreate) {
    int32_t limBytes = 1000000;
    double limSecs = 1.0;
    const void* n0 = fn_CFNumberCreate(NULL, 3, &limBytes);
    const void* n1 = fn_CFNumberCreate(NULL, 6, &limSecs);
    const void* elems[2] = { n0, n1 };
    const void* arr = fn_CFArrayCreate(NULL, elems, 2, kArrCb);
    int32_t derr = VTSessionSetProperty(sess2k, (void*)*pDrlKey, (void*)arr);
    printf("[vt-selftest] SetProperty(DataRateLimits) err=%d\n", derr);
    if (arr) fn_CFRelease(arr);
    if (n0) fn_CFRelease(n0);
    if (n1) fn_CFRelease(n1);
  }
  const void** pPendKey = (const void**)dlsym(h_vt, "kVTCompressionPropertyKey_NumberOfPendingFrames");
  if (pPendKey && *pPendKey) {
    void* pendVal = NULL;
    int32_t cerr = pCopyProp(sess2k, (void*)*pPendKey, NULL, &pendVal);
    printf("[vt-selftest] CopyProperty(NumberOfPendingFrames) err=%d val=%p\n", cerr, pendVal);
    if (pendVal) fn_CFRelease(pendVal);
  }
  void* bgra2k = NULL;
  err = fn_CVPixelBufferCreate(NULL, 2560, 1440, 0x42475241U, NULL, &bgra2k);
  if (err != 0 || !bgra2k) {
    printf("VT_SELFTEST_FAIL bgra2k alloc err=%d\n", err);
    return 22;
  }
  fn_CVPixelBufferLockBaseAddress(bgra2k, 0);
  uint8_t* p2k = (uint8_t*)fn_CVPixelBufferGetBaseAddress(bgra2k);
  size_t bpr2k = fn_CVPixelBufferGetBytesPerRow(bgra2k);
  if (p2k) memset(p2k, 0x5A, bpr2k * 1440);
  fn_CVPixelBufferUnlockBaseAddress(bgra2k, 0);
  CMTime_ pts4 = { 0, 60, 1, 0 };
  err = VTCompressionSessionEncodeFrame(sess2k, bgra2k, pts4, dur, NULL, NULL, &flagsOut);
  fn_CFRelease(bgra2k);
  VTCompressionSessionInvalidate(sess2k);
  fn_CFRelease(sess2k);
  if (err != 0) {
    printf("VT_SELFTEST_FAIL encode_2560x1440 err=%d\n", err);
    return 23;
  }

  // 5. Test CarPlay's exact 'ftvc' (0x66747663) codec FourCC + 'BGRA' sourceImageBufferAttributes pool + VTPixelTransferSession
  void* (*fn_CFDictionaryCreateMutable)(void*, long, const void*, const void*) =
      (void* (*)(void*, long, const void*, const void*))dlsym(h_cf, "CFDictionaryCreateMutable");
  void (*fn_CFDictionarySetValue)(void*, const void*, const void*) =
      (void (*)(void*, const void*, const void*))dlsym(h_cf, "CFDictionarySetValue");
  uint32_t (*fn_CVPixelBufferGetPixelFormatType)(void*) =
      (uint32_t (*)(void*))dlsym(h_cv, "CVPixelBufferGetPixelFormatType");
  const void* kDictKeyCb = dlsym(h_cf, "kCFTypeDictionaryKeyCallBacks");
  const void* kDictValCb = dlsym(h_cf, "kCFTypeDictionaryValueCallBacks");
  const void** pPfmtKey = (const void**)dlsym(h_cv, "kCVPixelBufferPixelFormatTypeKey");

  void* srcAttrs = fn_CFDictionaryCreateMutable ? fn_CFDictionaryCreateMutable(NULL, 2, kDictKeyCb, kDictValCb) : NULL;
  if (srcAttrs && pPfmtKey && *pPfmtKey && fn_CFNumberCreate && fn_CFDictionarySetValue) {
    int32_t bgraFmt = 0x42475241;  // 'BGRA'
    const void* nFmt = fn_CFNumberCreate(NULL, 3, &bgraFmt);
    fn_CFDictionarySetValue(srcAttrs, *pPfmtKey, nFmt);
    if (nFmt) fn_CFRelease(nFmt);
  }
  void* sessFtvc = NULL;
  err = pCreateOpts(NULL, 1600, 900, 0x66747663U /* 'ftvc' */, NULL, srcAttrs, NULL, on_encoded, NULL, NULL, &sessFtvc);
  if (srcAttrs) fn_CFRelease(srcAttrs);
  printf("[vt-selftest] CreateWithOptions('ftvc', 1600x900, BGRA) err=%d sess=%p\n", err, sessFtvc);
  if (err != 0 || !sessFtvc) {
    printf("VT_SELFTEST_FAIL ftvc create err=%d\n", err);
    return 24;
  }
  void* ftvcPool = VTCompressionSessionGetPixelBufferPool(sessFtvc);
  void* ftvcPb = NULL;
  if (!ftvcPool || fn_CVPixelBufferPoolCreatePixelBuffer(NULL, ftvcPool, &ftvcPb) != 0 || !ftvcPb) {
    printf("VT_SELFTEST_FAIL ftvc pool alloc\n");
    return 25;
  }
  uint32_t gotFmt = fn_CVPixelBufferGetPixelFormatType ? fn_CVPixelBufferGetPixelFormatType(ftvcPb) : 0;
  size_t gotBpr = fn_CVPixelBufferGetBytesPerRow(ftvcPb);
  printf("[vt-selftest] ftvc pool pb fmt=0x%08x bpr=%zu (align64=%zu)\n", gotFmt, gotBpr, gotBpr & 63U);
  if (gotFmt != 0x42475241U || (gotBpr & 63U) != 0) {
    printf("VT_SELFTEST_FAIL ftvc pool fmt/align mismatch\n");
    return 26;
  }
  fn_CVPixelBufferLockBaseAddress(ftvcPb, 0);
  uint8_t* pFtvc = (uint8_t*)fn_CVPixelBufferGetBaseAddress(ftvcPb);
  if (pFtvc) memset(pFtvc, 0x77, gotBpr * 900);
  fn_CVPixelBufferUnlockBaseAddress(ftvcPb, 0);
  err = VTCompressionSessionEncodeFrame(sessFtvc, ftvcPb, pts4, dur, NULL, NULL, &flagsOut);

  // Also test VTPixelTransferSession ('BGRA' -> '420f')
  typedef int32_t (*fn_XferCreate_t)(void*, void**);
  typedef int32_t (*fn_XferImg_t)(void*, void*, void*);
  typedef void (*fn_XferInv_t)(void*);
  fn_XferCreate_t pXferCreate = (fn_XferCreate_t)dlsym(h_vt, "VTPixelTransferSessionCreate");
  fn_XferImg_t pXferImg = (fn_XferImg_t)dlsym(h_vt, "VTPixelTransferSessionTransferImage");
  fn_XferInv_t pXferInv = (fn_XferInv_t)dlsym(h_vt, "VTPixelTransferSessionInvalidate");
  if (pXferCreate && pXferImg && pXferInv) {
    void* xfer = NULL;
    void* dst420 = NULL;
    if (pXferCreate(NULL, &xfer) == 0 && xfer &&
        fn_CVPixelBufferCreate(NULL, 1600, 900, 0x34323066U, NULL, &dst420) == 0 && dst420) {
      int32_t xerr = pXferImg(xfer, ftvcPb, dst420);
      printf("[vt-selftest] VTPixelTransferSessionTransferImage err=%d\n", xerr);
      if (xerr != 0) {
        printf("VT_SELFTEST_FAIL xfer err=%d\n", xerr);
        return 27;
      }
      fn_CFRelease(dst420);
      pXferInv(xfer);
      fn_CFRelease(xfer);
    }
  }

  fn_CFRelease(ftvcPb);
  VTCompressionSessionInvalidate(sessFtvc);
  fn_CFRelease(sessFtvc);
  if (err != 0) {
    printf("VT_SELFTEST_FAIL ftvc encode err=%d\n", err);
    return 28;
  }

  if (g_cb_frames == 4 && block_ok == 1 && g_total_encoded_bytes > 0) {
    printf("VT_SELFTEST_PASS frames=%d total_bytes=%zu\n", g_cb_frames + block_ok, g_total_encoded_bytes);
    return 0;
  }
  printf("VT_SELFTEST_FAIL counts cb=%d block=%d\n", g_cb_frames, block_ok);
  return 19;
}
