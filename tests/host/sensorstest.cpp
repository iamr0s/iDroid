// SPDX-License-Identifier: GPL-3.0-or-later

// Host test of kernel/sensors.cpp: shared-arena location fixes, monotonic validation,
// and event-driven futex wait_location wakeup.
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <thread>
#include <unistd.h>

#include "../../kernel/sensors.h"
#include "../../kernel/shm.h"

namespace idroid {
void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
}
[[noreturn]] void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vfprintf(stderr, fmt, ap);
  va_end(ap);
  fputc('\n', stderr);
  abort();
}
}  // namespace idroid

using namespace idroid;

static int failures = 0;

static void check(bool cond, const char* msg) {
  printf("%s: %s\n", msg, cond ? "ok" : "FAILED");
  if (!cond) ++failures;
}

static int64_t boottime_ns() {
  timespec ts;
  clock_gettime(CLOCK_BOOTTIME, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

static sensors::Report report(double latitude, int64_t at) {
  sensors::Report r{};
  r.fix.latitude = latitude;
  r.fix.longitude = 121.0;
  r.fix.horizontal_accuracy = 10;
  r.fix.vertical_accuracy = -1;
  r.fix.speed = -1;
  r.fix.course = 85.0f;
  r.boottime_ns = at;
  return r;
}

int main() {
  shm::init();
  sensors::init();
  sensors::Fix f;
  uint32_t generation = 0;
  int64_t age = 0;
  check(!sensors::location(&f, &generation, &age), "no fix before the first");

  sensors::Report bad = report(91, boottime_ns());
  sensors::report_location(bad);
  check(!sensors::location(&f, &generation, &age), "a latitude past 90 is dropped");

  const int64_t now = boottime_ns();
  sensors::report_location(report(10, now - 30 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 1 && f.latitude == 10,
        "the first fix is kept");
  check(age >= 30000 && age < 40000, "its age counts from when Android made it");

  sensors::report_location(report(20, now - 10 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 2 && f.latitude == 20,
        "a newer fix replaces it");

  sensors::report_location(report(30, now - 20 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 2 && f.latitude == 20,
        "an older fix delivered later does not");

  sensors::report_location(report(40, boottime_ns() + 3600 * 1000000000LL));
  check(sensors::location(&f, &generation, &age) && generation == 3 && f.latitude == 40 && age < 5000,
        "a fix from the future counts as made now");

  // Verify zero-polling futex wait_location wakes immediately when generation advances.
  std::thread poster([] {
    usleep(30000);
    sensors::report_location(report(31.2304, boottime_ns()));
  });
  sensors::Fix wf{};
  uint32_t wgen = 0;
  int64_t wage = 0;
  bool woke = sensors::wait_location(3, 1500, &wf, &wgen, &wage);
  poster.join();
  check(woke && wgen == 4 && wf.latitude > 31.23 && wf.latitude < 31.24,
        "wait_location wakes via futex on fresh report");

  uint32_t dgen = 99;
  check(!sensors::location_demand(&dgen) && dgen == 0, "location demand starts idle (gen 0)");
  sensors::set_location_demand(false);
  check(!sensors::location_demand(&dgen) && dgen == 0, "idempotent false demand keeps generation");
  sensors::set_location_demand(true);
  check(sensors::location_demand(&dgen) && dgen == 1, "enabling location demand advances generation");
  sensors::set_location_demand(true);
  check(sensors::location_demand(&dgen) && dgen == 1, "idempotent true demand keeps generation");
  sensors::set_location_demand(false);
  check(!sensors::location_demand(&dgen) && dgen == 2, "disabling location demand advances generation");

  if (failures) {
    printf("%d failed\n", failures);
    return 1;
  }
  printf("done\n");
  return 0;
}
