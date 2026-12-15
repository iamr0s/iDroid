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
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>
#else
typedef void* pthread_t;
typedef long ssize_t;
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
ssize_t read(int, void*, size_t);
int close(int);
unsigned int sleep(unsigned int);
int sysctlbyname(const char*, void*, size_t*, void*, size_t);
void* dlopen(const char*, int);
void* dlsym(void*, const char*);
char* strstr(const char*, const char*);
int pthread_create(pthread_t*, const void*, void* (*)(void*), void*);
int pthread_detach(pthread_t);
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
typedef void* (*msg_id_id_t)(void*, void*, void*);
typedef void* (*msg_id_idx_t)(void*, void*, uintptr_t);
typedef void* (*msg_id_cstr_t)(void*, void*, const char*);
typedef void* (*msg_id_dbl_t)(void*, void*, double);
typedef uintptr_t (*msg_uint0_t)(void*, void*);
typedef int (*msg_int0_t)(void*, void*);
typedef const char* (*msg_cstr0_t)(void*, void*);
typedef uint8_t (*msg_bool0_t)(void*, void*);
typedef uint8_t (*msg_bool_sel_t)(void*, void*, void*);
typedef void (*msg_void0_t)(void*, void*);
typedef void (*msg_void_bool_t)(void*, void*, uint8_t);
typedef void (*msg_void_id_t)(void*, void*, void*);
typedef void* (*msg_init_loc_t)(void*, void*, CLLocationCoordinate2D, double, double, double,
                                double, double, void*);

typedef uint32_t (*fn_notify_reg_fd_t)(const char*, int*, int, int*);
typedef uint32_t (*fn_notify_get_state_t)(int, uint64_t*);
typedef void* (*fn_cl_copy0_t)(void);

#define kNotifyReuse 1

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
  void* cls_str;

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
  void* sel_str_utf8;
  void* sel_utf8;
  void* sel_count;
  void* sel_all_keys;
  void* sel_obj_at;
  void* sel_obj_for_key;
  void* sel_bool_val;
  void* sel_int_val;
} g_rt;

static struct {
  fn_notify_reg_fd_t reg_fd;
  fn_notify_get_state_t get_state;
  fn_cl_copy0_t copy_techs;
  fn_cl_copy0_t copy_apps;
  int notify_fd;
  int tok_statusbar;
  int tok_tech;
  int tok_apps;
} g_demand = {NULL, NULL, NULL, NULL, -1, -1, -1, -1};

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
  g_rt.cls_str = g_rt.get_class("NSString");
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
  g_rt.sel_str_utf8 = g_rt.sel("stringWithUTF8String:");
  g_rt.sel_utf8 = g_rt.sel("UTF8String");
  g_rt.sel_count = g_rt.sel("count");
  g_rt.sel_all_keys = g_rt.sel("allKeys");
  g_rt.sel_obj_at = g_rt.sel("objectAtIndex:");
  g_rt.sel_obj_for_key = g_rt.sel("objectForKey:");
  g_rt.sel_bool_val = g_rt.sel("boolValue");
  g_rt.sel_int_val = g_rt.sel("intValue");

  void* h_sys = dlopen("/usr/lib/libSystem.B.dylib", RTLD_NOW);
  if (h_sys) {
    g_demand.reg_fd = (fn_notify_reg_fd_t)dlsym(h_sys, "notify_register_file_descriptor");
    g_demand.get_state = (fn_notify_get_state_t)dlsym(h_sys, "notify_get_state");
  }
  g_demand.copy_techs = (fn_cl_copy0_t)dlsym(h_cl, "CLCopyTechnologiesInUse");
  g_demand.copy_apps = (fn_cl_copy0_t)dlsym(h_cl, "CLCopyAppsUsingLocation");

  msg_bool_sel_t inst_resp = (msg_bool_sel_t)g_rt.msg_send;
  if (!inst_resp(g_rt.cls_sim_mgr, g_rt.sel_inst_responds, g_rt.sel_append)) return 0;
  return 1;
}

static uint32_t query_location_demand(void) {
  if (g_demand.get_state && g_demand.tok_statusbar != -1) {
    uint64_t sb = 0;
    if (g_demand.get_state(g_demand.tok_statusbar, &sb) == 0 && sb != 0) return 1u;
  }
  void* pool = g_rt.pool_push ? g_rt.pool_push() : NULL;
  uint32_t active = 0u;
  msg_uint0_t u0 = (msg_uint0_t)g_rt.msg_send;

  if (g_demand.copy_techs) {
    void* techs = g_demand.copy_techs();
    if (techs) {
      if (u0(techs, g_rt.sel_count) > 0) active = 1u;
      if (g_rt.release) g_rt.release(techs);
    }
  }
  if (!active && g_demand.copy_apps && g_rt.cls_str) {
    void* apps = g_demand.copy_apps();
    if (apps) {
      msg_id0_t id0 = (msg_id0_t)g_rt.msg_send;
      msg_id_idx_t id_at = (msg_id_idx_t)g_rt.msg_send;
      msg_id_id_t id_key = (msg_id_id_t)g_rt.msg_send;
      msg_id_cstr_t mk_str = (msg_id_cstr_t)g_rt.msg_send;
      msg_bool_sel_t resp = (msg_bool_sel_t)g_rt.msg_send;
      msg_cstr0_t cstr0 = (msg_cstr0_t)g_rt.msg_send;
      msg_bool0_t b0 = (msg_bool0_t)g_rt.msg_send;
      msg_int0_t i0 = (msg_int0_t)g_rt.msg_send;

      void* k_in_use = mk_str(g_rt.cls_str, g_rt.sel_str_utf8, "LocationServicesInUse");
      void* k_level = mk_str(g_rt.cls_str, g_rt.sel_str_utf8, "InUseLevel");
      void* keys = resp(apps, g_rt.sel_responds, g_rt.sel_all_keys)
                       ? id0(apps, g_rt.sel_all_keys)
                       : NULL;
      uintptr_t n = keys ? u0(keys, g_rt.sel_count) : 0;
      for (uintptr_t i = 0; i < n; ++i) {
        void* key = id_at(keys, g_rt.sel_obj_at, i);
        if (!key) continue;
        if (resp(key, g_rt.sel_responds, g_rt.sel_utf8)) {
          const char* ks = cstr0(key, g_rt.sel_utf8);
          if (ks && strstr(ks, "idroid-location")) continue;
        }
        void* info = id_key(apps, g_rt.sel_obj_for_key, key);
        if (!info || !resp(info, g_rt.sel_responds, g_rt.sel_obj_for_key)) continue;
        void* v_use = k_in_use ? id_key(info, g_rt.sel_obj_for_key, k_in_use) : NULL;
        if (v_use && resp(v_use, g_rt.sel_responds, g_rt.sel_bool_val) &&
            b0(v_use, g_rt.sel_bool_val)) {
          active = 1u;
          break;
        }
        void* v_lvl = k_level ? id_key(info, g_rt.sel_obj_for_key, k_level) : NULL;
        if (v_lvl && resp(v_lvl, g_rt.sel_responds, g_rt.sel_int_val) &&
            i0(v_lvl, g_rt.sel_int_val) > 0) {
          active = 1u;
          break;
        }
      }
      if (g_rt.release) g_rt.release(apps);
    }
  }
  if (pool && g_rt.pool_pop) g_rt.pool_pop(pool);
  return active;
}

static void* demand_watch_main(void* unused) {
  (void)unused;
  uint32_t last = 0xffffffffu;
  for (;;) {
    uint32_t cur = query_location_demand();
    if (cur != last) {
      if (sysctlbyname("net.idroid.location.demand", NULL, NULL, &cur, sizeof cur) == 0)
        last = cur;
    }
    int fired = 0;
    ssize_t r = read(g_demand.notify_fd, &fired, sizeof fired);
    if (r < 0 && errno == EINTR) continue;
    if (r <= 0) break;
  }
  return NULL;
}

static void start_demand_watcher(void) {
  if (!g_demand.reg_fd) return;
  int fd = -1;
  int flags = 0;
  if (g_demand.reg_fd("com.apple.locationd.statusbar", &fd, flags, &g_demand.tok_statusbar) == 0 &&
      fd >= 0) {
    flags = kNotifyReuse;
  }
  if (g_demand.reg_fd("com.apple.locationd.techstatus", &fd, flags, &g_demand.tok_tech) == 0 &&
      fd >= 0) {
    flags = kNotifyReuse;
  }
  (void)g_demand.reg_fd("com.apple.locationd.appstatus", &fd, flags, &g_demand.tok_apps);
  if (fd < 0) return;
  g_demand.notify_fd = fd;
  pthread_t t;
  if (pthread_create(&t, NULL, demand_watch_main, NULL) == 0) pthread_detach(t);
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
  enable_once();
  if (outer_pool && g_rt.pool_pop) g_rt.pool_pop(outer_pool);
  if (!sim) return 0;

  start_demand_watcher();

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
