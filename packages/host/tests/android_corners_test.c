// Unit tests for packages/host/native/android_corners.h (the screen's corners the Android host reports).
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "android_corners.h"

int main(void) {
  MBAndroidCorners c = {{0, 0, 0, 0}};

  // 1. Nothing told: all square.
  for (int k = 0; k < 4; k++) assert(mb_android_corners_at(&c, k) == 0.0);
  assert(mb_android_corners_most(&c) == 0.0);

  // 2. Told: kept in order (top left, top right, bottom right, bottom left), the roundest the most.
  assert(mb_android_corners_set(&c, 10.0, 20.0, 30.5, 40.25) == 1);
  assert(mb_android_corners_at(&c, 0) == 10.0);
  assert(mb_android_corners_at(&c, 1) == 20.0);
  assert(mb_android_corners_at(&c, 2) == 30.5);
  assert(mb_android_corners_at(&c, 3) == 40.25);
  assert(mb_android_corners_most(&c) == 40.25);

  // 3. Any k: its low two bits pick the corner (k & 3), negatives too.
  assert(mb_android_corners_at(&c, 4) == 10.0);
  assert(mb_android_corners_at(&c, 7) == 40.25);
  assert(mb_android_corners_at(&c, -1) == 40.25);
  assert(mb_android_corners_at(&c, -4) == 10.0);

  // 4. The same again: nothing changed.
  assert(mb_android_corners_set(&c, 10.0, 20.0, 30.5, 40.25) == 0);

  // 5. Not finite or not above zero: none.
  assert(mb_android_corners_set(&c, NAN, INFINITY, -5.0, -INFINITY) == 1);
  for (int k = 0; k < 4; k++) assert(mb_android_corners_at(&c, k) == 0.0);
  assert(mb_android_corners_most(&c) == 0.0);
  assert(mb_android_corners_set(&c, -0.0, 0.0, NAN, -1.0) == 0);
  assert(!signbit(mb_android_corners_at(&c, 0)));

  // 6. One corner changing alone is a change; the most follows it.
  assert(mb_android_corners_set(&c, 0.0, 0.0, 52.5, 0.0) == 1);
  assert(mb_android_corners_most(&c) == 52.5);
  assert(mb_android_corners_at(&c, 2) == 52.5);
  assert(mb_android_corners_at(&c, 1) == 0.0);

  // 7. The cleaning alone.
  assert(mb_android_corner_clean(12.0) == 12.0);
  assert(mb_android_corner_clean(0.0) == 0.0);
  assert(mb_android_corner_clean(-1e-9) == 0.0);
  assert(mb_android_corner_clean(NAN) == 0.0);

  printf("  OK   android_corners_test: order, k & 3, cleaning, change detection, most\n");
  return 0;
}
