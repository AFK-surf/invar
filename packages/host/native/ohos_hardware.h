#pragma once

#include <math.h>
#include <stdint.h>
#include "stylus.h"

// Kept under the host mutex. The shell returns the generation it received at
// subscription time, including on a failed subscription.
enum { OH_TILT_OFF, OH_TILT_STARTING, OH_TILT_ACTIVE, OH_TILT_DENIED, OH_TILT_UNAVAILABLE, OH_TILT_ERROR };

typedef struct {
  int32_t gen, state, seq, dirty;
  double pitch, roll, yaw;
} OhosTilt;

static inline int32_t oh_next(int32_t n) { return n == INT32_MAX ? 1 : n + 1; }

static inline void oh_tilt_reset(OhosTilt *t, int32_t state) {
  *t = (OhosTilt){.gen = oh_next(t->gen), .state = state, .seq = oh_next(t->seq)};
}

static inline int oh_tilt_update(OhosTilt *t, int32_t gen, int32_t state, double x, double y, double z, double w) {
  if (gen != t->gen || (t->state != OH_TILT_STARTING && t->state != OH_TILT_ACTIVE)) return 0;
  if (state < OH_TILT_ACTIVE || state > OH_TILT_ERROR) return 0;
  if (state == OH_TILT_ACTIVE) {
    // Android Tilt.java: -orientation[1], orientation[2], -orientation[0].
    // Use the same entries of the rotation matrix, normalized for sensor drift.
    double n = x*x + y*y + z*z + w*w;
    if (!isfinite(n) || n < 1e-12) return 0;
    double s = 2 / n;
    t->pitch = asin(fmax(-1, fmin(1, s * (y*z + w*x))));
    t->roll = atan2(s * (w*y - x*z), 1 - s * (x*x + y*y));
    t->yaw = atan2(s * (w*z - x*y), 1 - s * (x*x + z*z));
  } else {
    t->pitch = t->roll = t->yaw = 0;
  }
  t->state = state;
  t->seq = oh_next(t->seq);
  t->dirty = 1;
  return 1;
}

static inline int32_t oh_tilt_read(const OhosTilt *t, double *out, int32_t len) {
  if (!out || len < 5) return 0;
  out[0] = t->state;
  out[1] = t->seq;
  out[2] = t->pitch;
  out[3] = t->roll;
  out[4] = t->yaw;
  return 5;
}

static inline double oh_window_radius(double vp) { return isfinite(vp) && vp > 0 ? vp : 0; }

// Positive tilt is right and down, in degrees. Project the shaft onto the
// screen to get clockwise azimuth from +X. An upright pen has no bearing.
static inline MBStylusSample oh_pen(int tool, double force, double tx, double ty) {
  if (tool != MB_STYLUS_TIP && tool != MB_STYLUS_ERASER) return (MBStylusSample){0};
  const double pi = 3.14159265358979323846;
  MBStylusSample p = {.tool = tool, .force = isfinite(force) ? fmax(0, fmin(1, force)) : 0,
                      .maximum = 1, .altitude = pi / 2, .flags = MB_STYLUS_RELATIVE};
  if (!(fabs(tx) <= 90 && fabs(ty) <= 90)) return p;
  double x = tan(tx * (pi / 180)), y = tan(ty * (pi / 180));
  p.flags |= MB_STYLUS_TILT;
  if (x || y) {
    p.altitude = atan2(1, hypot(x, y));
    p.azimuth = atan2(y, x);
    if (p.azimuth < 0) p.azimuth += 2 * pi;
    p.flags |= MB_STYLUS_AZIMUTH;
  }
  return p;
}
