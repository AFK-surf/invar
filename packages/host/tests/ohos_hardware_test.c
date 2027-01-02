#include <assert.h>
#include <stdio.h>
#include "ohos_hardware.h"

static const double pi = 3.14159265358979323846;
static int near(double a, double b) { return fabs(a - b) < 1e-10; }

static void rotation(void) {
  OhosTilt t = {0};
  double out[5] = {-1};
  assert(!oh_tilt_read(&t, NULL, 5) && !oh_tilt_read(&t, out, 4) && out[0] == -1);
  assert(oh_tilt_read(&t, out, 5) == 5 && !out[0] && !out[1]);
  oh_tilt_reset(&t, OH_TILT_STARTING);
  int gen = t.gen;
  assert(t.state == 1 && t.seq == 1 && !t.dirty);
  assert(!oh_tilt_update(&t, gen, 2, NAN, 0, 0, 1));
  assert(!oh_tilt_update(&t, gen, 2, 0, 0, 0, 0));
  assert(oh_tilt_update(&t, gen, 2, 0, 0, 0, 1));
  assert(oh_tilt_read(&t, out, 5) == 5 && out[0] == 2 && out[1] == 2);
  assert(t.dirty && !out[2] && !out[3] && !out[4]);
  for (int sign = -1; sign <= 1; sign += 2) {
    double a = sign * pi / 3, v = sin(a / 2), w = cos(a / 2);
    assert(oh_tilt_update(&t, gen, 2, v, 0, 0, w));
    assert(near(t.pitch, a) && !t.roll && !t.yaw);
    assert(oh_tilt_update(&t, gen, 2, 0, v, 0, w));
    assert(near(t.roll, a) && !t.pitch && !t.yaw);
    assert(oh_tilt_update(&t, gen, 2, 0, 0, v, w));
    assert(near(t.yaw, a) && !t.pitch && !t.roll);
  }
  assert(oh_tilt_update(&t, gen, 2, 1, 2, 3, 4));
  assert(near(t.pitch, asin(2.0 / 3)) && near(t.roll, atan(.5)) && near(t.yaw, atan(2)));
  oh_tilt_reset(&t, OH_TILT_OFF);
  assert(!t.state && !t.dirty && !t.pitch && !t.roll && !t.yaw && t.seq == 10);
  assert(!oh_tilt_update(&t, gen, 2, 1, 0, 0, 1));
  for (int state = 3; state <= 5; state++) {
    oh_tilt_reset(&t, OH_TILT_STARTING);
    assert(!oh_tilt_update(&t, gen, state, 0, 0, 0, 0));
    assert(oh_tilt_update(&t, t.gen, state, 0, 0, 0, 0) && t.dirty && t.state == state);
    assert(!oh_tilt_update(&t, t.gen, 2, 1, 0, 0, 1));
  }
  t.gen = t.seq = INT32_MAX;
  oh_tilt_reset(&t, OH_TILT_STARTING);
  assert(t.gen == 1 && t.seq == 1);
}

static void pen(void) {
  double out[7] = {-1};
  MBStylusSample p = oh_pen(0, .5, 30, 40);
  assert(!mb_stylus_read(&p, out, 7) && out[0] == -1);
  p = oh_pen(MB_STYLUS_TIP, .375, 45, 0);
  assert(!mb_stylus_read(&p, out, 6) && out[0] == -1);
  assert(mb_stylus_read(&p, out, 7) == 7 && out[0] == 1 && out[1] == .375 && out[2] == 1);
  assert(near(out[3], pi / 4) && !out[4] && !out[5] && out[6] == 7);
  p = oh_pen(MB_STYLUS_ERASER, 1, -45, -45);
  assert(p.tool == 2 && near(p.altitude, atan(1 / sqrt(2))) && near(p.azimuth, 5 * pi / 4));
  p = oh_pen(1, 0, 0, 90);
  assert(near(p.altitude, 0) && near(p.azimuth, pi / 2));
  p = oh_pen(1, 0, 0, 0);
  assert(near(p.altitude, pi / 2) && p.flags == 5);
  p = oh_pen(1, NAN, NAN, 0);
  assert(p.flags == 4 && !p.force);
}

int main(void) {
  rotation();
  pen();
  assert(oh_window_radius(12.75) == 12.75 && !oh_window_radius(-1));
  assert(!oh_window_radius(INFINITY) && !oh_window_radius(NAN));
  puts("ohos_hardware_test: ok");
  return 0;
}
