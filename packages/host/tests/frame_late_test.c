// frame_late.h on its own, as macOS, iOS and Windows tell how late the frame before reached the screen: the display
// link's sub-millisecond jitter (at or under MB_FRAME_LATE_DEADBAND_MS) is told as 0, lateness past it whole, by
// both the begin-based (mac_app.m, win_app.c) and the target-based (ios_app.m) helper; a chain with no next frame
// asked for, or a scripted one, tells 0.
//   cc -std=c11 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/frame_late_test.c
//     -o target/frame_late_test && target/frame_late_test
#include "frame_late.h"

#include <math.h>
#include <stdio.h>

static int failed;

static void expect(double got, double want, const char *what) {
  if (!(fabs(got - want) <= 1e-9)) {
    fprintf(stderr, "%s: late %.9f, want %.9f\n", what, got, want);
    failed++;
  }
}

int main(void) {
  // Begin-based: the previous frame began at 100 ms, a 10 ms period, this one begins at 110 + x: late = x.
  static const struct {
    double x, want;
    const char *what;
  } cases[] = {
      {0.0, 0.0, "on time"},
      {0.25, 0.0, "0.25 ms jitter"},
      {0.5, 0.0, "0.5 ms jitter (the dead band's edge)"},
      {0.51, 0.51, "0.51 ms late"},
      {1.0, 1.0, "1 ms late"},
      {16.67, 16.67, "a 60 Hz beat late"},
  };
  for (unsigned i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    expect(mb_frame_late_from_begin(100.0, 110.0 + cases[i].x, 10.0, 0), cases[i].want, cases[i].what);
    expect(mb_frame_late_from_target(100.0, 100.0 + cases[i].x), cases[i].want, cases[i].what);
  }
  // Early is never late.
  expect(mb_frame_late_from_begin(100.0, 105.0, 10.0, 0), 0.0, "begin early");
  expect(mb_frame_late_from_target(100.0, 99.0), 0.0, "target early");
  // A NaN clock reading is never told as lateness.
  expect(mb_frame_late_from_begin(100.0, NAN, 10.0, 0), 0.0, "begin NaN");
  expect(mb_frame_late_from_target(100.0, NAN), 0.0, "target NaN");
  // No chain (no next frame asked for) or scripted: 0, however far apart.
  expect(mb_frame_late_from_begin(mb_frame_late_next(0, 100.0), 200.0, 10.0, 0), 0.0, "chain broken");
  expect(mb_frame_late_from_target(mb_frame_late_next(0, 100.0), 200.0), 0.0, "target chain broken");
  expect(mb_frame_late_from_begin(100.0, 200.0, 10.0, 1), 0.0, "scripted");
  expect(mb_frame_late_next(1, 42.0), 42.0, "chain kept");
  if (failed) {
    fprintf(stderr, "frame_late_test: %d failed\n", failed);
    return 1;
  }
  printf("frame_late_test: ok\n");
  return 0;
}
