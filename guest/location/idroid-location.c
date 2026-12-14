// SPDX-License-Identifier: GPL-3.0-or-later

// Event-driven iOS Location Services bridge (/usr/libexec/idroid-location).
// Reads Android LocationManager fixes posted to ikernel over the battery link (kernel/sensors.h)
// via blocking futex sysctl("net.idroid.location.wait") with zero periodic polling, switches on
// Location Services once per Data root (+[CLLocationManager setLocationServicesEnabled:YES]),
// and feeds real-time CLLocation fixes to locationd via CoreLocation's CLSimulationManager.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#if __has_include(<sys/sysctl.h>)
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#else
#define F_OK 0
#define O_WRONLY 0x0001
#define O_CREAT 0x0200
#define O_CLOEXEC 0x1000000
#define EINTR 4
#define ENOENT 2
#define RTLD_NOW 0x2

int* __error(void);
#define errno (*__error())

int access(const char*, int);
int open(const char*, int, ...);
int close(int);
unsigned int sleep(unsigned int);
int sysctlbyname(const char*, void*, size_t*, void*, size_t);
void* dlopen(const char*, int);
void* dlsym(void*, const char*);
#define isfinite(x) __builtin_isfinite(x)
#endif

static const char kEnabledMark[] = "/private/var/db/idroid-location-enabled";
static const int64_t kMaxFirstAgeMs = 2 * 60 * 1000;

struct __attribute__((packed)) Fix {
  double latitude, longitude;
  float altitude, horizontal_accuracy, vertical_accuracy, speed, course;
};

struct __attribute__((packed)) Value {
  uint32_t generation, zero;
  int64_t age_ms;
  struct Fix fix;
};

_Static_assert(sizeof(struct Value) == 52, "net.idroid.location layout");

typedef struct {
  double latitude;
  double longitude;
} CLLocationCoordinate2D;

typedef void* (*fn_get_class_t)(const char*);
typedef void* (*fn_sel_reg_t)(const char*);
typedef void* (*fn_pool_push_t)(void);
typedef void (*fn_pool_pop_t)(void*);
typedef void (*fn_objc_rel_t)(void*);

typedef void* (*msg_id0_t)(void*, void*);
typedef void* (*msg_id_dbl_t)(void*, void*, double);
typedef uint8_t (*msg_bool0_t)(void*, void*);
typedef uint8_t (*msg_bool_sel_t)(void*, void*, void*);
typedef void (*msg_void0_t)(void*, void*);
typedef void (*msg_void_bool_t)(void*, void*, uint8_t);
typedef void (*msg_void_id_t)(void*, void*, void*);
typedef void* (*msg_init_loc_t)(void*, void*, CLLocationCoordinate2D, double, double, double,
                                double, double, void*);

static struct {
  fn_get_class_t get_class;
  fn_sel_reg_t sel;
  fn_pool_push_t pool_push;
  fn_pool_pop_t pool_pop;
  fn_objc_rel_t release;
  void* msg_send;

  void* cls_sim_mgr;
  void* cls_loc_mgr;
  void* cls_loc;
  void* cls_date;

  void* sel_new;
  void* sel_alloc;
  void* sel_responds;
  void* sel_inst_responds;
  void* sel_loc_enabled;
  void* sel_set_loc_enabled;
  void* sel_date_since_now;
  void* sel_init_loc;
  void* sel_clear;
  void* sel_append;
  void* sel_flush;
  void* sel_start;
  void* sel_stop;
} g_rt;

static int init_runtime(void) {
  void* h_objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_NOW);
  void* h_fnd = dlopen("/System/Library/Frameworks/Foundation.framework/Foundation", RTLD_NOW);
  void* h_cl = dlopen("/System/Library/Frameworks/CoreLocation.framework/CoreLocation", RTLD_NOW);
  if (!h_objc || !h_fnd || !h_cl) return 0;

  g_rt.get_class = (fn_get_class_t)dlsym(h_objc, "objc_getClass");
  g_rt.sel = (fn_sel_reg_t)dlsym(h_objc, "sel_registerName");
  g_rt.pool_push = (fn_pool_push_t)dlsym(h_objc, "objc_autoreleasePoolPush");
  g_rt.pool_pop = (fn_pool_pop_t)dlsym(h_objc, "objc_autoreleasePoolPop");
  g_rt.release = (fn_objc_rel_t)dlsym(h_objc, "objc_release");
  g_rt.msg_send = dlsym(h_objc, "objc_msgSend");
  if (!g_rt.get_class || !g_rt.sel || !g_rt.msg_send) return 0;

  g_rt.cls_sim_mgr = g_rt.get_class("CLSimulationManager");
  g_rt.cls_loc_mgr = g_rt.get_class("CLLocationManager");
  g_rt.cls_loc = g_rt.get_class("CLLocation");
  g_rt.cls_date = g_rt.get_class("NSDate");
  if (!g_rt.cls_sim_mgr || !g_rt.cls_loc_mgr || !g_rt.cls_loc || !g_rt.cls_date) return 0;

  g_rt.sel_new = g_rt.sel("new");
  g_rt.sel_alloc = g_rt.sel("alloc");
  g_rt.sel_responds = g_rt.sel("respondsToSelector:");
  g_rt.sel_inst_responds = g_rt.sel("instancesRespondToSelector:");
  g_rt.sel_loc_enabled = g_rt.sel("locationServicesEnabled");
  g_rt.sel_set_loc_enabled = g_rt.sel("setLocationServicesEnabled:");
  g_rt.sel_date_since_now = g_rt.sel("dateWithTimeIntervalSinceNow:");
  g_rt.sel_init_loc = g_rt.sel(
      "initWithCoordinate:altitude:horizontalAccuracy:verticalAccuracy:course:speed:timestamp:");
  g_rt.sel_clear = g_rt.sel("clearSimulatedLocations");
  g_rt.sel_append = g_rt.sel("appendSimulatedLocation:");
  g_rt.sel_flush = g_rt.sel("flush");
  g_rt.sel_start = g_rt.sel("startLocationSimulation");
  g_rt.sel_stop = g_rt.sel("stopLocationSimulation");

  msg_bool_sel_t inst_resp = (msg_bool_sel_t)g_rt.msg_send;
  if (!inst_resp(g_rt.cls_sim_mgr, g_rt.sel_inst_responds, g_rt.sel_append)) return 0;
  return 1;
}

static void enable_once(void) {
  if (access(kEnabledMark, F_OK) == 0) return;
  msg_bool0_t b0 = (msg_bool0_t)g_rt.msg_send;
  msg_bool_sel_t bsel = (msg_bool_sel_t)g_rt.msg_send;
  msg_void_bool_t vbool = (msg_void_bool_t)g_rt.msg_send;
  if (!b0(g_rt.cls_loc_mgr, g_rt.sel_loc_enabled) &&
      bsel(g_rt.cls_loc_mgr, g_rt.sel_responds, g_rt.sel_set_loc_enabled)) {
    vbool(g_rt.cls_loc_mgr, g_rt.sel_set_loc_enabled, 1);
  }
  int fd = open(kEnabledMark, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
  if (fd >= 0) close(fd);
}

static void* create_cllocation(const struct Value* v) {
  const struct Fix* f = &v->fix;
  CLLocationCoordinate2D c;
  c.latitude = f->latitude;
  c.longitude = f->longitude;
  int has_alt = isfinite(f->altitude) ? 1 : 0;
  double alt = has_alt ? (double)f->altitude : 0.0;
  double hacc = (double)f->horizontal_accuracy;
  double vacc = (has_alt && f->vertical_accuracy > 0.0f) ? (double)f->vertical_accuracy : -1.0;
  double course = (f->course >= 0.0f) ? (double)f->course : -1.0;
  double speed = (f->speed >= 0.0f) ? (double)f->speed : -1.0;
  double rel_sec = -(double)(v->age_ms > 0 ? v->age_ms : 0) / 1000.0;

  msg_id_dbl_t date_fn = (msg_id_dbl_t)g_rt.msg_send;
  msg_id0_t id0 = (msg_id0_t)g_rt.msg_send;
  msg_init_loc_t init_loc = (msg_init_loc_t)g_rt.msg_send;

  void* when = date_fn(g_rt.cls_date, g_rt.sel_date_since_now, rel_sec);
  void* raw = id0(g_rt.cls_loc, g_rt.sel_alloc);
  if (!raw) return NULL;
  return init_loc(raw, g_rt.sel_init_loc, c, alt, hacc, vacc, course, speed, when);
}

static int wait_next_fix(uint32_t seen_gen, struct Value* out, int* use_wait_oid) {
  size_t len = sizeof *out;
  errno = 0;
  if (*use_wait_oid) {
    uint32_t arg = seen_gen;
    if (sysctlbyname("net.idroid.location.wait", out, &len, &arg, sizeof arg) == 0 &&
        len == sizeof *out) {
      return 1;
    }
    if (errno == EINTR) return 0;
    if (errno == ENOENT) {
      // Kernel only returns ENOENT on .wait if the OID itself is absent (fallback to 1s read).
      size_t probe_len = sizeof *out;
      errno = 0;
      if (sysctlbyname("net.idroid.location", out, &probe_len, NULL, 0) == 0 &&
          probe_len == sizeof *out) {
        *use_wait_oid = 0;
        return 1;
      }
      if (errno != ENOENT) return 0;
      sleep(1);
      return 0;
    }
    sleep(1);
    return 0;
  }
  if (sysctlbyname("net.idroid.location", out, &len, NULL, 0) == 0 && len == sizeof *out) {
    if (out->generation != seen_gen) return 1;
  }
  sleep(1);
  return 0;
}

int main(void) {
  if (!init_runtime()) return 0;

  void* outer_pool = g_rt.pool_push ? g_rt.pool_push() : NULL;
  msg_id0_t id0 = (msg_id0_t)g_rt.msg_send;
  msg_void0_t v0 = (msg_void0_t)g_rt.msg_send;
  msg_void_id_t vid = (msg_void_id_t)g_rt.msg_send;

  void* sim = id0(g_rt.cls_sim_mgr, g_rt.sel_new);
  if (outer_pool && g_rt.pool_pop) g_rt.pool_pop(outer_pool);
  if (!sim) return 0;

  uint32_t sent = 0;
  uint32_t wait_gen = 0;
  int use_wait_oid = 1;

  for (;;) {
    struct Value v;
    if (!wait_next_fix(wait_gen, &v, &use_wait_oid)) continue;
    wait_gen = v.generation;
    if (!sent && v.age_ms > kMaxFirstAgeMs) continue;
    if (v.generation == sent) continue;

    void* pool = g_rt.pool_push ? g_rt.pool_push() : NULL;
    if (!sent) {
      enable_once();
      v0(sim, g_rt.sel_stop);
    }
    void* loc = create_cllocation(&v);
    if (loc) {
      v0(sim, g_rt.sel_clear);
      vid(sim, g_rt.sel_append, loc);
      v0(sim, g_rt.sel_flush);
      v0(sim, g_rt.sel_start);
      if (g_rt.release) g_rt.release(loc);
      sent = v.generation;
    }
    if (pool && g_rt.pool_pop) g_rt.pool_pop(pool);
  }
}
