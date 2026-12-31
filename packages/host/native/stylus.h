// A value snapshot. No UITouch, MotionEvent or app-owned buffer outlives its callback.
#ifndef MB_STYLUS_H
#define MB_STYLUS_H

#include <stdint.h>

enum { MB_STYLUS_TIP = 1, MB_STYLUS_ERASER = 2 };
enum { MB_STYLUS_TILT = 1, MB_STYLUS_AZIMUTH = 2, MB_STYLUS_RELATIVE = 4 };
typedef struct {
  int32_t tool;
  double force, maximum, altitude, azimuth;
  int32_t pending, flags;
} MBStylusSample;

// hostapi::event_stylus. No partial writes, including on a finger or cancellation.
static inline int32_t mb_stylus_read(const MBStylusSample *s, double *out, int32_t len) {
  if (!s || !out || len < 7 || (s->tool != MB_STYLUS_TIP && s->tool != MB_STYLUS_ERASER)) return 0;
  out[0] = s->tool;
  out[1] = s->force;
  out[2] = s->maximum;
  out[3] = s->altitude;
  out[4] = s->azimuth;
  out[5] = s->pending;
  out[6] = s->flags;
  return 7;
}

#endif
