#ifndef MB_ANDROID_CORNERS_H
#define MB_ANDROID_CORNERS_H

#include <math.h>
#include <stdint.h>
#include <string.h>

// The screen's own corners where the app's view reaches them (@hostapi.window_corner_at, window_corner), in dp: told
// by MainActivity from WindowInsets.getRoundedCorner (Android 12, API 31, and later) on the UI thread, read by the app
// on its thread as it builds. In the corner rule's order (ios_nav.h's): 0 top left, 1 top right, 2 bottom right, 3
// bottom left. Each corner is kept as its double's bits in one 64-bit word, stored and loaded atomically, so a read
// never sees a torn value; the four are not one snapshot (a turn read halfway through has two corners from before),
// but whoever tells them asks for a frame after, which reads all four again. Zeroed: all square (0.0's bits are 0).
typedef struct {
  uint64_t bits[4];
} MBAndroidCorners;

// A radius as kept: none (0) for one that is not a finite number or not above 0.
static inline double mb_android_corner_clean(double v) { return isfinite(v) && v > 0.0 ? v : 0.0; }

static inline uint64_t mb_android_corner_bits(double v) {
  uint64_t b;
  memcpy(&b, &v, sizeof b);
  return b;
}

// Corner `k` (any int: its low two bits pick the corner).
static inline double mb_android_corners_at(const MBAndroidCorners *c, int k) {
  uint64_t b = __atomic_load_n(&c->bits[k & 3], __ATOMIC_ACQUIRE);
  double v;
  memcpy(&v, &b, sizeof v);
  return v;
}

// The roundest of the four (ios_nav.h's mb_host_window_corner).
static inline double mb_android_corners_most(const MBAndroidCorners *c) {
  double most = 0.0;
  for (int k = 0; k < 4; k++) {
    double r = mb_android_corners_at(c, k);
    if (r > most) most = r;
  }
  return most;
}

// The four told (each cleaned): whether any of them changed.
static inline int mb_android_corners_set(MBAndroidCorners *c, double tl, double tr, double br, double bl) {
  const double v[4] = {tl, tr, br, bl};
  int changed = 0;
  for (int k = 0; k < 4; k++) {
    uint64_t b = mb_android_corner_bits(mb_android_corner_clean(v[k]));
    if (__atomic_exchange_n(&c->bits[k], b, __ATOMIC_ACQ_REL) != b) changed = 1;
  }
  return changed;
}

#endif
