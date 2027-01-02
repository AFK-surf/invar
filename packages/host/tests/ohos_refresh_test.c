#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "ohos_refresh.h"

struct OH_DisplaySoloist { int active; };
static OH_DisplaySoloist clock_stub;
static int fail_create, fail_range, fail_start, fail_stop, starts, stops, destroyed;
static DisplaySoloist_ExpectedRateRange range;
static uintptr_t last_tag;

OH_DisplaySoloist *OH_DisplaySoloist_Create(bool exclusive) {
  assert(!exclusive);
  return fail_create ? NULL : &clock_stub;
}

int32_t OH_DisplaySoloist_SetExpectedFrameRateRange(OH_DisplaySoloist *clock, DisplaySoloist_ExpectedRateRange *r) {
  assert(clock && !clock->active);
  range = *r;
  return fail_range ? -1 : 0;
}

int32_t OH_DisplaySoloist_Start(OH_DisplaySoloist *clock, OH_DisplaySoloist_FrameCallback tick, void *data) {
  assert(!clock->active && tick && data);
  if (fail_start) return -1;
  clock->active = 1;
  starts++;
  tick(1, 2, data);
  return 0;
}

int32_t OH_DisplaySoloist_Stop(OH_DisplaySoloist *clock) {
  assert(clock->active);
  if (fail_stop) return -1;
  clock->active = 0;
  stops++;
  return 0;
}

int32_t OH_DisplaySoloist_Destroy(OH_DisplaySoloist *clock) {
  clock->active = 0;
  destroyed++;
  return 0;
}

static void tick(long long at, long long target, void *data) {
  assert(at < target);
  last_tag = (uintptr_t)data;
}

static void test_device(void) {
  OhosAppearance v = {2, 1, false};
  assert(oh_device_redraw(false, v, v));
  int rates[] = {144, 120, 90, 60, 10};
  for (int i = 0; i < 5; ++i) {
    int redraw = oh_device_redraw(true, v, v);
    assert(!redraw && !oh_refresh_rate(rates[i], 1, redraw));
  }
  assert(oh_device_redraw(true, v, (OhosAppearance){3, 1, false}));
  assert(oh_device_redraw(true, v, (OhosAppearance){2, 1.25, false}));
  assert(oh_device_redraw(true, v, (OhosAppearance){2, 1, true}));
}

static void test_pace(void) {
  // At 144 Hz the nearest whole refresh counts are 10, 5 and 2.
  const int top[] = {120, 144}, requested[] = {15, 30, 60}, beats[][3] = {{8, 4, 2}, {10, 5, 2}};
  for (int i = 0; i < 2; ++i) {
    double wake = INFINITY;
    for (int j = 0; j < 3; ++j) {
      assert(oh_refresh_pace(100, top[i], requested[j], &wake));
      assert(fabs(wake - (100 + (beats[i][j] - 0.5) * 1000 / top[i])) < 1e-9);
    }
  }
  double earlier = 101;
  assert(oh_refresh_pace(100, 120, 15, &earlier) && earlier == 101);
  assert(!oh_refresh_pace(-1, 120, 15, &earlier));
  assert(!oh_refresh_pace(100, 0, 15, &earlier));
  assert(!oh_refresh_pace(100, 120, 120, &earlier));
  assert(!oh_refresh_pace(100, 120, NAN, &earlier) && earlier == 101);
}

int main(void) {
  test_device();
  test_pace();
  OhosRefresh r = {0};
  assert(!oh_refresh_rate(0, 1, 1) && !oh_refresh_rate(60, 1, 1));
  assert(!oh_refresh_rate(144, 0, 1) && !oh_refresh_rate(120, 1, 0));
  assert(!oh_refresh_tag(&r, 0));
  int rates[] = {90, 120, 144};
  for (int i = 0; i < 3; ++i) {
    int hz = oh_refresh_rate(rates[i], 1, 1);
    uintptr_t tag = oh_refresh_tag(&r, hz);
    assert(hz == rates[i] && tag && tag != last_tag);
    assert(oh_refresh_start(&r, hz, tick) && last_tag == tag);
    assert(range.min == 60 && range.max == hz && range.expected == hz);
    assert(oh_refresh_tag(&r, hz) == tag && oh_refresh_start(&r, hz, tick));
    assert(starts == i + 1);
    oh_refresh_stop(&r);
    assert(!r.running && !clock_stub.active && stops == starts);
  }
  oh_refresh_destroy(&r);
  assert(!r.clock && !r.generation && stops == starts && destroyed == 1);
  oh_refresh_destroy(&r);
  assert(destroyed == 1);
  r.generation = UINTPTR_MAX;
  int *failures[] = {&fail_create, &fail_range, &fail_start};
  for (int i = 0; i < 3; ++i) {
    int hz = rates[i];
    *failures[i] = 1;
    assert(oh_refresh_tag(&r, hz) && !oh_refresh_start(&r, hz, tick));
    assert(!oh_refresh_tag(&r, hz) && !r.running);
    *failures[i] = 0;
  }
  assert(oh_refresh_tag(&r, 120) && oh_refresh_start(&r, 120, tick));
  oh_refresh_destroy(&r);
  assert(!r.clock && !r.running && !r.failed && !r.generation);
  assert(stops == starts && destroyed == 2 && !clock_stub.active);
  assert(oh_refresh_tag(&r, 120) && oh_refresh_start(&r, 120, tick));
  fail_stop = 1;
  oh_refresh_stop(&r);
  assert(!r.clock && !r.running && destroyed == 3);
  puts("PASS  OHOS refresh: demand, rates, reuse, stale tags, fallback, destroy, device and pacing");
  return 0;
}
