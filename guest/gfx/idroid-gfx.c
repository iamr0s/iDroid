// SPDX-License-Identifier: GPL-3.0-or-later

// Guest Metal / CoreGraphics / CoreAnimation compatibility shim (/usr/libexec/idroid-gfx.dylib, arm64e).
// Fixes two concrete hardware-GPU rendering bugs:
//  1. CarPlay AMap Dashboard Guidance Card Black Box:
//     AMapiPhone renders its 840x540 4x MSAA 3D junction maneuver card using separate
//     MTLPixelFormatDepth16Unorm (250) and MTLPixelFormatStencil8 (253) textures, which
//     metal2vulkan refuses with Unsupported(RenderPass { kind: DepthStencilViews }).
//     We unify separate depth + stencil pipeline pixel formats and render pass attachments
//     onto a cached combined MTLPixelFormatDepth32Float_Stencil8 (260) private texture.
//  2. CarPlay Solid-Black Wallpaper (CarPlayWallpaper.app) & GPU-rendered IOSurface snapshots:
//     CarPlayWallpaper renders its wallpaper layer via +[CARenderer rendererWithMTLTexture:options:]
//     into a 'BGRA' IOSurface and immediately calls CGImageCreateFromIOSurface() without
//     IOSurfaceLock(). Under reims-vgpu, GPU pixels stay in Vulkan device memory until
//     IOSurfaceLock triggers RGFX_CMD_SURFACE_DOWNLOAD, causing CPU readback to return #000000
//     black and cache it permanently. We trigger a read-only IOSurfaceLock/IOSurfaceUnlock
//     before CGImageCreateFromIOSurface() reads pixel memory (and on -[CARenderer endFrame]).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define RTLD_LAZY 0x1
#define RTLD_DEFAULT ((void*)-2)

int snprintf(char*, size_t, const char*, ...);
size_t strlen(const char*);
int strcmp(const char*, const char*);
int strncmp(const char*, const char*, size_t);
char* strstr(const char*, const char*);
char* strrchr(const char*, int);
void* memcpy(void*, const void*, size_t);
void* memset(void*, int, size_t);
void* dlopen(const char*, int);
void* dlsym(void*, const char*);
int open(const char*, int, ...);
long write(int, const void*, size_t);
int close(int);

typedef struct { long __sig; char __opaque[56]; } pthread_mutex_t;
int pthread_mutex_lock(pthread_mutex_t*);
int pthread_mutex_unlock(pthread_mutex_t*);

void _dyld_register_func_for_add_image(void (*func)(const void* mh, intptr_t vmaddr_slide));
void* objc_getClass(const char* name);
void* sel_registerName(const char* str);
void* class_getInstanceMethod(void* cls, void* sel);
void* class_getClassMethod(void* cls, void* sel);
void* method_getImplementation(void* m);
void objc_msgSend(void);

typedef struct {
  uint64_t target_va;
  uint64_t replace_va;
  uint64_t orig_va;
} VtHookEntry;

typedef struct {
  uint64_t count;
  uint64_t entries_addr;
} VtHookBatch;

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

static void gfx_log(const char* msg) {
  if (msg) (void)idroid_mac_syscall("iDroidVT", 2, (void*)msg);
}

// Typed objc_msgSend wrappers (ARM64 ABI compliant)
static inline void* msg_id(void* obj, void* sel) {
  return ((void* (*)(void*, void*))objc_msgSend)(obj, sel);
}
static inline void* msg_id_1(void* obj, void* sel, void* a0) {
  return ((void* (*)(void*, void*, void*))objc_msgSend)(obj, sel, a0);
}
static inline uint64_t msg_u64(void* obj, void* sel) {
  return ((uint64_t (*)(void*, void*))objc_msgSend)(obj, sel);
}
static inline void msg_set_u64(void* obj, void* sel, uint64_t v) {
  ((void (*)(void*, void*, uint64_t))objc_msgSend)(obj, sel, v);
}
static inline void msg_set_id(void* obj, void* sel, void* v) {
  ((void (*)(void*, void*, void*))objc_msgSend)(obj, sel, v);
}
static inline void msg_void(void* obj, void* sel) {
  ((void (*)(void*, void*))objc_msgSend)(obj, sel);
}

#define MTLPixelFormatDepth32Float_Stencil8 260ULL
#define MTLTextureType2D                    2ULL
#define MTLTextureType2DMultisample         4ULL
#define MTLStorageModePrivate               2ULL
#define MTLTextureUsageRenderTarget         4ULL

// Selectors initialized once
static int g_sels_ready = 0;
static void* sel_alloc = NULL;
static void* sel_init = NULL;
static void* sel_copy = NULL;
static void* sel_release = NULL;
static void* sel_device = NULL;
static void* sel_iosurface = NULL;
static void* sel_depthFmt = NULL;
static void* sel_setDepthFmt = NULL;
static void* sel_stencilFmt = NULL;
static void* sel_setStencilFmt = NULL;
static void* sel_depthAtt = NULL;
static void* sel_stencilAtt = NULL;
static void* sel_texture = NULL;
static void* sel_setTexture = NULL;
static void* sel_resolveTex = NULL;
static void* sel_setResolveTex = NULL;
static void* sel_storeAction = NULL;
static void* sel_setStoreAction = NULL;
static void* sel_width = NULL;
static void* sel_height = NULL;
static void* sel_sampleCount = NULL;
static void* sel_setTextureType = NULL;
static void* sel_setPixelFormat = NULL;
static void* sel_setWidth = NULL;
static void* sel_setHeight = NULL;
static void* sel_setSampleCount = NULL;
static void* sel_setStorageMode = NULL;
static void* sel_setUsage = NULL;
static void* sel_newTexWithDesc = NULL;
static void* sel_commandQueue = NULL;
static void* sel_commandBuffer = NULL;
static void* sel_commit = NULL;
static void* sel_waitUntilCompleted = NULL;

static int32_t (*fn_IOSurfaceLock)(void*, uint32_t, uint32_t*) = NULL;
static int32_t (*fn_IOSurfaceUnlock)(void*, uint32_t, uint32_t*) = NULL;

static void ensure_sels(void) {
  if (g_sels_ready) return;
  sel_alloc = sel_registerName("alloc");
  sel_init = sel_registerName("init");
  sel_copy = sel_registerName("copy");
  sel_release = sel_registerName("release");
  sel_device = sel_registerName("device");
  sel_iosurface = sel_registerName("iosurface");
  sel_depthFmt = sel_registerName("depthAttachmentPixelFormat");
  sel_setDepthFmt = sel_registerName("setDepthAttachmentPixelFormat:");
  sel_stencilFmt = sel_registerName("stencilAttachmentPixelFormat");
  sel_setStencilFmt = sel_registerName("setStencilAttachmentPixelFormat:");
  sel_depthAtt = sel_registerName("depthAttachment");
  sel_stencilAtt = sel_registerName("stencilAttachment");
  sel_texture = sel_registerName("texture");
  sel_setTexture = sel_registerName("setTexture:");
  sel_resolveTex = sel_registerName("resolveTexture");
  sel_setResolveTex = sel_registerName("setResolveTexture:");
  sel_storeAction = sel_registerName("storeAction");
  sel_setStoreAction = sel_registerName("setStoreAction:");
  sel_width = sel_registerName("width");
  sel_height = sel_registerName("height");
  sel_sampleCount = sel_registerName("sampleCount");
  sel_setTextureType = sel_registerName("setTextureType:");
  sel_setPixelFormat = sel_registerName("setPixelFormat:");
  sel_setWidth = sel_registerName("setWidth:");
  sel_setHeight = sel_registerName("setHeight:");
  sel_setSampleCount = sel_registerName("setSampleCount:");
  sel_setStorageMode = sel_registerName("setStorageMode:");
  sel_setUsage = sel_registerName("setUsage:");
  sel_newTexWithDesc = sel_registerName("newTextureWithDescriptor:");
  sel_commandQueue = sel_registerName("newCommandQueue");
  sel_commandBuffer = sel_registerName("commandBuffer");
  sel_commit = sel_registerName("commit");
  sel_waitUntilCompleted = sel_registerName("waitUntilCompleted");

  void* h_io = dlopen("/System/Library/Frameworks/IOSurface.framework/IOSurface", RTLD_LAZY);
  if (h_io) {
    fn_IOSurfaceLock = (int32_t (*)(void*, uint32_t, uint32_t*))dlsym(h_io, "IOSurfaceLock");
    fn_IOSurfaceUnlock = (int32_t (*)(void*, uint32_t, uint32_t*))dlsym(h_io, "IOSurfaceUnlock");
  }
  g_sels_ready = 1;
}

// ---- 1. IOSurface GPU-to-CPU Readback Sync for CGImageCreateFromIOSurface & CARenderer ----

typedef void* (*fn_CGImageCreateFromIOSurface_t)(void* surface, void* options);
static fn_CGImageCreateFromIOSurface_t orig_CGImageCreateFromIOSurface = NULL;

typedef void* (*fn_CARenderer_withMTL_t)(void* cls, void* sel, void* tex, void* opts);
typedef void (*fn_CARenderer_endFrame_t)(void* self, void* sel);
static fn_CARenderer_withMTL_t orig_CARenderer_withMTL = NULL;
static fn_CARenderer_endFrame_t orig_CARenderer_endFrame = NULL;

#define MAX_CA_TRACK 16
static struct {
  void* renderer;
  void* tex;
} g_ca_track[MAX_CA_TRACK];
static uint32_t g_ca_next = 0;
static pthread_mutex_t g_gfx_lock = {0x32AAABA7L, {0}};

static void sync_iosurface_from_gpu(void* surface) {
  if (!surface) return;
  ensure_sels();
  if (fn_IOSurfaceLock && fn_IOSurfaceUnlock) {
    (void)fn_IOSurfaceLock(surface, 1U /* kIOSurfaceLockReadOnly */, NULL);
    (void)fn_IOSurfaceUnlock(surface, 1U /* kIOSurfaceLockReadOnly */, NULL);
  }
}

static void* my_CARenderer_withMTL(void* cls, void* sel, void* tex, void* opts) {
  void* r = orig_CARenderer_withMTL ? orig_CARenderer_withMTL(cls, sel, tex, opts) : NULL;
  if (r && tex) {
    pthread_mutex_lock(&g_gfx_lock);
    uint32_t slot = g_ca_next++ % MAX_CA_TRACK;
    g_ca_track[slot].renderer = r;
    g_ca_track[slot].tex = tex;
    pthread_mutex_unlock(&g_gfx_lock);
  }
  return r;
}

static void my_CARenderer_endFrame(void* self, void* sel) {
  if (orig_CARenderer_endFrame) orig_CARenderer_endFrame(self, sel);
  if (!self) return;
  void* tex = NULL;
  pthread_mutex_lock(&g_gfx_lock);
  for (int i = 0; i < MAX_CA_TRACK; ++i) {
    if (g_ca_track[i].renderer == self) {
      tex = g_ca_track[i].tex;
      break;
    }
  }
  pthread_mutex_unlock(&g_gfx_lock);
  if (tex) {
    ensure_sels();
    void* surf = msg_id(tex, sel_iosurface);
    if (surf) {
      // Submit & wait an empty barrier command buffer on the texture's device so CARenderer's
      // in-flight command buffer finishes executing on gpu-host before IOSurfaceLock downloads it.
      void* dev = msg_id(tex, sel_device);
      if (dev) {
        void* q = msg_id(dev, sel_commandQueue);
        if (q) {
          void* cb = msg_id(q, sel_commandBuffer);
          if (cb) {
            msg_void(cb, sel_commit);
            msg_void(cb, sel_waitUntilCompleted);
          }
          msg_void(q, sel_release);
        }
      }
      sync_iosurface_from_gpu(surf);
    }
  }
}

static void* my_CGImageCreateFromIOSurface(void* surface, void* options) {
  if (surface) {
    sync_iosurface_from_gpu(surface);
  }
  return orig_CGImageCreateFromIOSurface ? orig_CGImageCreateFromIOSurface(surface, options) : NULL;
}

// ---- 2. Combined Depth+Stencil Unifier & Shader Inspector for RgfxMetalDevice & RgfxCmdBuffer ----

typedef void* (*fn_newRPS2_t)(void* self, void* sel, void* desc, void** err);
typedef void* (*fn_newRPS4_t)(void* self, void* sel, void* desc, uint64_t opts, void** refl, void** err);
typedef void (*fn_newRPSAsync2_t)(void* self, void* sel, void* desc, void* handler);
typedef void (*fn_newRPSAsync3_t)(void* self, void* sel, void* desc, uint64_t opts, void* handler);
typedef void* (*fn_renderEnc_t)(void* self, void* sel, void* passDesc);
typedef void* (*fn_newLibData_t)(void* self, void* sel, void* data, void** err);
typedef void* (*fn_newLibFile_t)(void* self, void* sel, void* pathOrUrl, void** err);

static fn_newRPS2_t orig_newRPS2 = NULL;
static fn_newRPS4_t orig_newRPS4 = NULL;
static fn_newRPSAsync2_t orig_newRPSAsync2 = NULL;
static fn_newRPSAsync3_t orig_newRPSAsync3 = NULL;
static fn_renderEnc_t orig_renderEnc = NULL;
static fn_renderEnc_t orig_parallelRenderEnc = NULL;
static fn_newLibData_t orig_newLibData = NULL;
static fn_newLibFile_t orig_newLibFile = NULL;
static fn_newLibFile_t orig_newLibURL = NULL;
static uint32_t g_ds_fix_logged = 0;

#define MAX_DS_CACHE 12
static struct {
  void* dev;
  uint64_t w;
  uint64_t h;
  uint64_t samples;
  void* combined_tex;
} g_ds_cache[MAX_DS_CACHE];
static uint32_t g_ds_next = 0;

static void* get_or_create_combined_ds_texture(void* dev, uint64_t w, uint64_t h, uint64_t samples) {
  if (!dev || w == 0 || h == 0) return NULL;
  if (samples < 1) samples = 1;

  pthread_mutex_lock(&g_gfx_lock);
  for (int i = 0; i < MAX_DS_CACHE; ++i) {
    if (g_ds_cache[i].dev == dev && g_ds_cache[i].w == w &&
        g_ds_cache[i].h == h && g_ds_cache[i].samples == samples &&
        g_ds_cache[i].combined_tex != NULL) {
      void* hit = g_ds_cache[i].combined_tex;
      pthread_mutex_unlock(&g_gfx_lock);
      return hit;
    }
  }
  pthread_mutex_unlock(&g_gfx_lock);

  void* td_cls = objc_getClass("MTLTextureDescriptor");
  if (!td_cls) return NULL;
  void* td = msg_id(msg_id(td_cls, sel_alloc), sel_init);
  if (!td) return NULL;
  msg_set_u64(td, sel_setTextureType, samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D);
  msg_set_u64(td, sel_setPixelFormat, MTLPixelFormatDepth32Float_Stencil8);
  msg_set_u64(td, sel_setWidth, w);
  msg_set_u64(td, sel_setHeight, h);
  if (samples > 1) msg_set_u64(td, sel_setSampleCount, samples);
  msg_set_u64(td, sel_setStorageMode, MTLStorageModePrivate);
  msg_set_u64(td, sel_setUsage, MTLTextureUsageRenderTarget);

  void* tex = msg_id_1(dev, sel_newTexWithDesc, td);
  msg_void(td, sel_release);
  if (!tex) return NULL;

  pthread_mutex_lock(&g_gfx_lock);
  uint32_t slot = g_ds_next++ % MAX_DS_CACHE;
  if (g_ds_cache[slot].combined_tex) {
    msg_void(g_ds_cache[slot].combined_tex, sel_release);
  }
  g_ds_cache[slot].dev = dev;
  g_ds_cache[slot].w = w;
  g_ds_cache[slot].h = h;
  g_ds_cache[slot].samples = samples;
  g_ds_cache[slot].combined_tex = tex;
  pthread_mutex_unlock(&g_gfx_lock);
  return tex;
}

static void* maybe_unify_pipeline_desc(void* desc) {
  if (!desc) return NULL;
  ensure_sels();
  uint64_t dfmt = msg_u64(desc, sel_depthFmt);
  uint64_t sfmt = msg_u64(desc, sel_stencilFmt);
  if (dfmt != 0 && sfmt != 0 && (dfmt != MTLPixelFormatDepth32Float_Stencil8 || sfmt != MTLPixelFormatDepth32Float_Stencil8)) {
    void* copy = msg_id(desc, sel_copy);
    if (copy) {
      msg_set_u64(copy, sel_setDepthFmt, MTLPixelFormatDepth32Float_Stencil8);
      msg_set_u64(copy, sel_setStencilFmt, MTLPixelFormatDepth32Float_Stencil8);
      if (!g_ds_fix_logged) {
        char buf[160];
        snprintf(buf, sizeof buf, "[idroid-gfx] unified separate pipeline Depth(%llu)+Stencil(%llu) -> Depth32Float_Stencil8(260)\n",
                 (unsigned long long)dfmt, (unsigned long long)sfmt);
        gfx_log(buf);
      }
      return copy;
    }
  }
  return NULL;
}

static inline void* msg_idx(void* obj, void* sel, uint64_t idx) {
  return ((void* (*)(void*, void*, uint64_t))objc_msgSend)(obj, sel, idx);
}

static void log_refused_rps_desc(void* desc) {
  if (!desc) return;
  void* vf = msg_id(desc, sel_registerName("vertexFunction"));
  void* ff = msg_id(desc, sel_registerName("fragmentFunction"));
  void* vn = vf ? msg_id(vf, sel_registerName("name")) : NULL;
  void* fn = ff ? msg_id(ff, sel_registerName("name")) : NULL;
  const char* vstr = vn ? (const char*)msg_id(vn, sel_registerName("UTF8String")) : "(null)";
  const char* fstr = fn ? (const char*)msg_id(fn, sel_registerName("UTF8String")) : "(null)";
  void* catts = msg_id(desc, sel_registerName("colorAttachments"));
  void* ca0 = catts ? msg_idx(catts, sel_registerName("objectAtIndexedSubscript:"), 0) : NULL;
  void* ca1 = catts ? msg_idx(catts, sel_registerName("objectAtIndexedSubscript:"), 1) : NULL;
  uint64_t pf0 = ca0 ? msg_u64(ca0, sel_registerName("pixelFormat")) : 0;
  uint64_t bl0 = ca0 ? msg_u64(ca0, sel_registerName("isBlendingEnabled")) : 0;
  uint64_t pf1 = ca1 ? msg_u64(ca1, sel_registerName("pixelFormat")) : 0;
  uint64_t df = msg_u64(desc, sel_depthFmt);
  uint64_t sf = msg_u64(desc, sel_stencilFmt);
  uint64_t sc = msg_u64(desc, sel_registerName("rasterSampleCount"));

  char buf[512];
  snprintf(buf, sizeof buf,
           "[idroid-gfx] REFUSED RPS vf=%s ff=%s pf0=%llu(blend=%llu) pf1=%llu d=%llu s=%llu sc=%llu\n",
           vstr ? vstr : "?", fstr ? fstr : "?",
           (unsigned long long)pf0, (unsigned long long)bl0, (unsigned long long)pf1,
           (unsigned long long)df, (unsigned long long)sf, (unsigned long long)sc);
  gfx_log(buf);

  void* vd = msg_id(desc, sel_registerName("vertexDescriptor"));
  if (vd) {
    void* attrs = msg_id(vd, sel_registerName("attributes"));
    void* layouts = msg_id(vd, sel_registerName("layouts"));
    for (uint64_t i = 0; i < 8; ++i) {
      void* a = attrs ? msg_idx(attrs, sel_registerName("objectAtIndexedSubscript:"), i) : NULL;
      uint64_t fmt = a ? msg_u64(a, sel_registerName("format")) : 0;
      if (fmt != 0) {
        uint64_t off = msg_u64(a, sel_registerName("offset"));
        uint64_t bi = msg_u64(a, sel_registerName("bufferIndex"));
        snprintf(buf, sizeof buf, "[idroid-gfx]   vattr[%llu]: fmt=%llu off=%llu buf=%llu\n",
                 (unsigned long long)i, (unsigned long long)fmt,
                 (unsigned long long)off, (unsigned long long)bi);
        gfx_log(buf);
      }
    }
    for (uint64_t i = 0; i < 8; ++i) {
      void* l = layouts ? msg_idx(layouts, sel_registerName("objectAtIndexedSubscript:"), i) : NULL;
      uint64_t st = l ? msg_u64(l, sel_registerName("stride")) : 0;
      if (st != 0) {
        uint64_t sf2 = msg_u64(l, sel_registerName("stepFunction"));
        snprintf(buf, sizeof buf, "[idroid-gfx]   vlayout[%llu]: stride=%llu step=%llu\n",
                 (unsigned long long)i, (unsigned long long)st, (unsigned long long)sf2);
        gfx_log(buf);
      }
    }
  }
  if (vf) {
    void* vas = msg_id(vf, sel_registerName("vertexAttributes"));
    uint64_t cnt = vas ? msg_u64(vas, sel_registerName("count")) : 0;
    for (uint64_t i = 0; i < cnt && i < 8; ++i) {
      void* va = msg_idx(vas, sel_registerName("objectAtIndexedSubscript:"), i);
      if (!va) continue;
      void* an = msg_id(va, sel_registerName("name"));
      const char* astr = an ? (const char*)msg_id(an, sel_registerName("UTF8String")) : "?";
      uint64_t aidx = msg_u64(va, sel_registerName("attributeIndex"));
      uint64_t atype = msg_u64(va, sel_registerName("attributeType"));
      snprintf(buf, sizeof buf, "[idroid-gfx]   vf.attr[%llu]: name=%s idx=%llu type=%llu\n",
               (unsigned long long)i, astr ? astr : "?",
               (unsigned long long)aidx, (unsigned long long)atype);
      gfx_log(buf);
    }
  }
}

static bool resolve_upgraded_metallib_path(const char* in_path, char out_path[256]) {
  if (!in_path || !in_path[0]) return false;
  if (strncmp(in_path, "/usr/share/idroid/metallib/", 27) == 0) return false;
  const char* base = strrchr(in_path, '/');
  base = base ? (base + 1) : in_path;
  if (!base[0]) return false;
  int n = snprintf(out_path, 256, "/usr/share/idroid/metallib/%s", base);
  if (n <= 0 || n >= 256) return false;
  int fd = open(out_path, 0 /* O_RDONLY */);
  if (fd < 0) return false;
  close(fd);
  return true;
}

static void* my_newLibData(void* self, void* sel, void* data, void** err) {
  return orig_newLibData ? orig_newLibData(self, sel, data, err) : NULL;
}

static void* my_newLibFile(void* self, void* sel, void* path, void** err) {
  if (!orig_newLibFile) return NULL;
  if (path) {
    const char* pstr = (const char*)msg_id(path, sel_registerName("UTF8String"));
    char ov_path[256];
    if (resolve_upgraded_metallib_path(pstr, ov_path) && orig_newLibURL) {
      void* ns_cls = objc_getClass("NSString");
      void* url_cls = objc_getClass("NSURL");
      if (ns_cls && url_cls) {
        void* ns_orig = path;
        void* url_orig = msg_id_1(url_cls, sel_registerName("fileURLWithPath:"), ns_orig);
        void* ns_ov = msg_id_1(ns_cls, sel_registerName("stringWithUTF8String:"), (void*)ov_path);
        void* url_ov = ns_ov ? msg_id_1(url_cls, sel_registerName("fileURLWithPath:"), ns_ov) : NULL;
        if (url_ov) {
          void* lib = orig_newLibURL(self, sel_registerName("newLibraryWithURL:error:"), url_ov, err);
          if (lib) {
            void* sel_set_url = sel_registerName("rgfxSetMadeFromURL:");
            if (url_orig && ((uint64_t (*)(void*, void*, void*))objc_msgSend)(
                                lib, sel_registerName("respondsToSelector:"), sel_set_url)) {
              msg_set_id(lib, sel_set_url, url_orig);
            }
            char buf[320];
            snprintf(buf, sizeof buf, "[idroid-gfx] redirected AIR 1.x MTLLibrary file -> %s\n", ov_path);
            gfx_log(buf);
            return lib;
          }
        }
      }
    }
  }
  return orig_newLibFile(self, sel, path, err);
}

static void* my_newLibURL(void* self, void* sel, void* url, void** err) {
  if (!orig_newLibURL) return NULL;
  if (url) {
    void* p = msg_id(url, sel_registerName("path"));
    const char* pstr = p ? (const char*)msg_id(p, sel_registerName("UTF8String")) : NULL;
    char ov_path[256];
    if (resolve_upgraded_metallib_path(pstr, ov_path)) {
      void* ns_cls = objc_getClass("NSString");
      void* url_cls = objc_getClass("NSURL");
      if (ns_cls && url_cls) {
        void* ns_ov = msg_id_1(ns_cls, sel_registerName("stringWithUTF8String:"), (void*)ov_path);
        void* url_ov = ns_ov ? msg_id_1(url_cls, sel_registerName("fileURLWithPath:"), ns_ov) : NULL;
        if (url_ov) {
          void* lib = orig_newLibURL(self, sel, url_ov, err);
          if (lib) {
            void* sel_set_url = sel_registerName("rgfxSetMadeFromURL:");
            if (((uint64_t (*)(void*, void*, void*))objc_msgSend)(
                    lib, sel_registerName("respondsToSelector:"), sel_set_url)) {
              msg_set_id(lib, sel_set_url, url);
            }
            char buf[320];
            snprintf(buf, sizeof buf, "[idroid-gfx] redirected AIR 1.x MTLLibrary URL -> %s\n", ov_path);
            gfx_log(buf);
            return lib;
          }
        }
      }
    }
  }
  return orig_newLibURL(self, sel, url, err);
}

static void* my_newRPS2(void* self, void* sel, void* desc, void** err) {
  void* copy = maybe_unify_pipeline_desc(desc);
  void* use = copy ? copy : desc;
  void* res = orig_newRPS2 ? orig_newRPS2(self, sel, use, err) : NULL;
  if (!res) log_refused_rps_desc(use);
  if (copy) msg_void(copy, sel_release);
  return res;
}

static void* my_newRPS4(void* self, void* sel, void* desc, uint64_t opts, void** refl, void** err) {
  void* copy = maybe_unify_pipeline_desc(desc);
  void* use = copy ? copy : desc;
  void* res = orig_newRPS4 ? orig_newRPS4(self, sel, use, opts, refl, err) : NULL;
  if (!res) log_refused_rps_desc(use);
  if (copy) msg_void(copy, sel_release);
  return res;
}

static void my_newRPSAsync2(void* self, void* sel, void* desc, void* handler) {
  void* copy = maybe_unify_pipeline_desc(desc);
  if (orig_newRPSAsync2) orig_newRPSAsync2(self, sel, copy ? copy : desc, handler);
  if (copy) msg_void(copy, sel_release);
}

static void my_newRPSAsync3(void* self, void* sel, void* desc, uint64_t opts, void* handler) {
  void* copy = maybe_unify_pipeline_desc(desc);
  if (orig_newRPSAsync3) orig_newRPSAsync3(self, sel, copy ? copy : desc, opts, handler);
  if (copy) msg_void(copy, sel_release);
}

static void* unify_and_encode(void* self, void* sel, void* passDesc, fn_renderEnc_t orig_fn) {
  if (!passDesc || !orig_fn) {
    return orig_fn ? orig_fn(self, sel, passDesc) : NULL;
  }
  ensure_sels();
  void* dAtt = msg_id(passDesc, sel_depthAtt);
  void* sAtt = msg_id(passDesc, sel_stencilAtt);
  void* dTex = dAtt ? msg_id(dAtt, sel_texture) : NULL;
  void* sTex = sAtt ? msg_id(sAtt, sel_texture) : NULL;
  if (dTex && sTex && dTex != sTex) {
    void* dev = msg_id(self, sel_device);
    uint64_t w = msg_u64(dTex, sel_width);
    uint64_t h = msg_u64(dTex, sel_height);
    uint64_t samples = msg_u64(dTex, sel_sampleCount);
    void* combined = get_or_create_combined_ds_texture(dev, w, h, samples);
    if (combined) {
      void* copyPass = msg_id(passDesc, sel_copy);
      if (copyPass) {
        void* cd = msg_id(copyPass, sel_depthAtt);
        void* cs = msg_id(copyPass, sel_stencilAtt);
        if (cd) {
          msg_set_id(cd, sel_setTexture, combined);
          if (msg_id(cd, sel_resolveTex)) {
            msg_set_id(cd, sel_setResolveTex, NULL);
            uint64_t sa = msg_u64(cd, sel_storeAction);
            if (sa == 2 || sa == 3) msg_set_u64(cd, sel_setStoreAction, 0);
          }
        }
        if (cs) {
          msg_set_id(cs, sel_setTexture, combined);
          if (msg_id(cs, sel_resolveTex)) {
            msg_set_id(cs, sel_setResolveTex, NULL);
            uint64_t sa = msg_u64(cs, sel_storeAction);
            if (sa == 2 || sa == 3) msg_set_u64(cs, sel_setStoreAction, 0);
          }
        }
        if (g_ds_fix_logged < 2) {
          g_ds_fix_logged = 2;
          char buf[160];
          snprintf(buf, sizeof buf, "[idroid-gfx] unified DepthStencilViews pass %llux%llu (%llu samples) -> combined D32FS8\n",
                   (unsigned long long)w, (unsigned long long)h, (unsigned long long)(samples ? samples : 1));
          gfx_log(buf);
        }
        void* enc = orig_fn(self, sel, copyPass);
        msg_void(copyPass, sel_release);
        return enc;
      }
    }
  }
  return orig_fn(self, sel, passDesc);
}

static void* my_renderEnc(void* self, void* sel, void* passDesc) {
  return unify_and_encode(self, sel, passDesc, orig_renderEnc);
}

static void* my_parallelRenderEnc(void* self, void* sel, void* passDesc) {
  return unify_and_encode(self, sel, passDesc, orig_parallelRenderEnc);
}

static int g_rgfx_hooked = 0;

static void try_hook_rgfx(void) {
  if (__atomic_load_n(&g_rgfx_hooked, __ATOMIC_ACQUIRE)) return;
  void* cls_dev = objc_getClass("RgfxMetalDevice");
  void* cls_cb = objc_getClass("RgfxCmdBuffer");
  if (!cls_dev || !cls_cb) return;

  pthread_mutex_lock(&g_gfx_lock);
  if (g_rgfx_hooked) {
    pthread_mutex_unlock(&g_gfx_lock);
    return;
  }
  void* m_rps2 = class_getInstanceMethod(cls_dev, sel_registerName("newRenderPipelineStateWithDescriptor:error:"));
  void* m_rps4 = class_getInstanceMethod(cls_dev, sel_registerName("newRenderPipelineStateWithDescriptor:options:reflection:error:"));
  void* m_rpsa2 = class_getInstanceMethod(cls_dev, sel_registerName("newRenderPipelineStateWithDescriptor:completionHandler:"));
  void* m_rpsa3 = class_getInstanceMethod(cls_dev, sel_registerName("newRenderPipelineStateWithDescriptor:options:completionHandler:"));
  void* m_enc = class_getInstanceMethod(cls_cb, sel_registerName("renderCommandEncoderWithDescriptor:"));
  void* m_penc = class_getInstanceMethod(cls_cb, sel_registerName("parallelRenderCommandEncoderWithDescriptor:"));
  void* m_libd = class_getInstanceMethod(cls_dev, sel_registerName("newLibraryWithData:error:"));
  void* m_libf = class_getInstanceMethod(cls_dev, sel_registerName("newLibraryWithFile:error:"));
  void* m_libu = class_getInstanceMethod(cls_dev, sel_registerName("newLibraryWithURL:error:"));

  VtHookEntry entries[9];
  memset(entries, 0, sizeof entries);
  uint64_t cnt = 0;
  int idx_rps2 = -1, idx_rps4 = -1, idx_rpsa2 = -1, idx_rpsa3 = -1;
  int idx_enc = -1, idx_penc = -1, idx_libd = -1, idx_libf = -1, idx_libu = -1;
  if (m_rps2) { idx_rps2 = (int)cnt; entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_rps2), (uint64_t)my_newRPS2, 0 }; }
  if (m_rps4) { idx_rps4 = (int)cnt; entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_rps4), (uint64_t)my_newRPS4, 0 }; }
  if (m_rpsa2) { idx_rpsa2 = (int)cnt; entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_rpsa2), (uint64_t)my_newRPSAsync2, 0 }; }
  if (m_rpsa3) { idx_rpsa3 = (int)cnt; entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_rpsa3), (uint64_t)my_newRPSAsync3, 0 }; }
  if (m_enc) { idx_enc = (int)cnt; entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_enc), (uint64_t)my_renderEnc, 0 }; }
  if (m_penc) { idx_penc = (int)cnt; entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_penc), (uint64_t)my_parallelRenderEnc, 0 }; }
  if (m_libd) { idx_libd = (int)cnt; entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_libd), (uint64_t)my_newLibData, 0 }; }
  if (m_libf) { idx_libf = (int)cnt; entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_libf), (uint64_t)my_newLibFile, 0 }; }
  if (m_libu) { idx_libu = (int)cnt; entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_libu), (uint64_t)my_newLibURL, 0 }; }

  if (cnt > 0) {
    VtHookBatch batch = { cnt, (uint64_t)entries };
    long rc = idroid_mac_syscall("iDroidVT", 1, &batch);
    if (idx_rps2 >= 0 && entries[idx_rps2].orig_va) orig_newRPS2 = (fn_newRPS2_t)entries[idx_rps2].orig_va;
    if (idx_rps4 >= 0 && entries[idx_rps4].orig_va) orig_newRPS4 = (fn_newRPS4_t)entries[idx_rps4].orig_va;
    if (idx_rpsa2 >= 0 && entries[idx_rpsa2].orig_va) orig_newRPSAsync2 = (fn_newRPSAsync2_t)entries[idx_rpsa2].orig_va;
    if (idx_rpsa3 >= 0 && entries[idx_rpsa3].orig_va) orig_newRPSAsync3 = (fn_newRPSAsync3_t)entries[idx_rpsa3].orig_va;
    if (idx_enc >= 0 && entries[idx_enc].orig_va) orig_renderEnc = (fn_renderEnc_t)entries[idx_enc].orig_va;
    if (idx_penc >= 0 && entries[idx_penc].orig_va) orig_parallelRenderEnc = (fn_renderEnc_t)entries[idx_penc].orig_va;
    if (idx_libd >= 0 && entries[idx_libd].orig_va) orig_newLibData = (fn_newLibData_t)entries[idx_libd].orig_va;
    if (idx_libf >= 0 && entries[idx_libf].orig_va) orig_newLibFile = (fn_newLibFile_t)entries[idx_libf].orig_va;
    if (idx_libu >= 0 && entries[idx_libu].orig_va) orig_newLibURL = (fn_newLibFile_t)entries[idx_libu].orig_va;
    __atomic_store_n(&g_rgfx_hooked, 1, __ATOMIC_RELEASE);
    char buf[128];
    snprintf(buf, sizeof buf, "[idroid-gfx] hooked reims-graphics (%ld/%llu)\n",
             rc, (unsigned long long)cnt);
    gfx_log(buf);
  }
  pthread_mutex_unlock(&g_gfx_lock);
}

static void on_dyld_image_added(const void* mh, intptr_t slide) {
  (void)mh;
  (void)slide;
  if (!__atomic_load_n(&g_rgfx_hooked, __ATOMIC_ACQUIRE)) {
    try_hook_rgfx();
  }
}

__attribute__((constructor))
static void idroid_gfx_init(void) {
  ensure_sels();

  VtHookEntry entries[3];
  memset(entries, 0, sizeof entries);
  uint64_t cnt = 0;
  int idx_cg = -1, idx_ca_new = -1, idx_ca_end = -1;

  void* sym_cg = NULL;
  void* h_iio = dlopen("/System/Library/Frameworks/ImageIO.framework/ImageIO", RTLD_LAZY);
  if (h_iio) {
    sym_cg = dlsym(h_iio, "CGImageCreateFromIOSurface");
  }
  if (!sym_cg) {
    void* h_cg = dlopen("/System/Library/Frameworks/CoreGraphics.framework/CoreGraphics", RTLD_LAZY);
    if (h_cg) sym_cg = dlsym(h_cg, "CGImageCreateFromIOSurface");
  }
  if (sym_cg) {
    idx_cg = (int)cnt;
    entries[cnt++] = (VtHookEntry){ (uint64_t)sym_cg, (uint64_t)my_CGImageCreateFromIOSurface, 0 };
  }

  void* h_qc = dlopen("/System/Library/Frameworks/QuartzCore.framework/QuartzCore", RTLD_LAZY);
  if (h_qc) {
    void* cls_ca = objc_getClass("CARenderer");
    if (cls_ca) {
      void* m_new = class_getClassMethod(cls_ca, sel_registerName("rendererWithMTLTexture:options:"));
      void* m_end = class_getInstanceMethod(cls_ca, sel_registerName("endFrame"));
      if (m_new) {
        idx_ca_new = (int)cnt;
        entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_new), (uint64_t)my_CARenderer_withMTL, 0 };
      }
      if (m_end) {
        idx_ca_end = (int)cnt;
        entries[cnt++] = (VtHookEntry){ (uint64_t)method_getImplementation(m_end), (uint64_t)my_CARenderer_endFrame, 0 };
      }
    }
  }

  if (cnt > 0) {
    VtHookBatch batch = { cnt, (uint64_t)entries };
    (void)idroid_mac_syscall("iDroidVT", 1, &batch);
    if (idx_cg >= 0 && entries[idx_cg].orig_va)
      orig_CGImageCreateFromIOSurface = (fn_CGImageCreateFromIOSurface_t)entries[idx_cg].orig_va;
    if (idx_ca_new >= 0 && entries[idx_ca_new].orig_va)
      orig_CARenderer_withMTL = (fn_CARenderer_withMTL_t)entries[idx_ca_new].orig_va;
    if (idx_ca_end >= 0 && entries[idx_ca_end].orig_va)
      orig_CARenderer_endFrame = (fn_CARenderer_endFrame_t)entries[idx_ca_end].orig_va;
  }

  try_hook_rgfx();
  _dyld_register_func_for_add_image(on_dyld_image_added);
}
