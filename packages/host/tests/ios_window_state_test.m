// packages/host/native/ios_window_state.h tests: iPadOS 26+ windowed top-left
// control ("traffic light") detection across windowed, fullscreen, iPhone,
// asymmetric single-corner, and RTL cases.
//   cc -Wall -Wextra -Werror -Ipackages/host/native \
//     packages/host/tests/ios_window_state_test.m -lm \
//     -o target/ios_window_state_test && target/ios_window_state_test
#include <math.h>
#include <stdio.h>
#include "ios_window_state.h"

static int failed;

#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

int main(void) {
  // Positive cases: iPadOS 26/27 windowed top-left controls (LTR).
  // 1. Free window.
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 10.0, 0.0, 10.0, 0.0 },
                                            (MBIOSEdgeInsets){ 10.0, 66.0, 10.0, 9.5 },
                                            (MBIOSEdgeInsets){ 53.0, 0.0, 10.0, 0.0 }) == 1);
  // 2. Top-edge window.
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 32.0, 0.0, 10.0, 0.0 },
                                            (MBIOSEdgeInsets){ 32.0, 66.0, 10.0, 9.5 },
                                            (MBIOSEdgeInsets){ 75.0, 0.0, 10.0, 0.0 }) == 1);
  // 3. Drag first step.
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 32.0, 0.0, 20.0, 0.0 },
                                            (MBIOSEdgeInsets){ 32.0, 66.0, 20.0, 9.5 },
                                            (MBIOSEdgeInsets){ 75.0, 0.0, 20.0, 0.0 }) == 1);
  // 4. Compatibility small window.
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 47.0, 0.0, 20.0, 0.0 },
                                            (MBIOSEdgeInsets){ 47.0, 66.0, 20.0, 9.5 },
                                            (MBIOSEdgeInsets){ 90.0, 0.0, 20.0, 0.0 }) == 1);

  // Negative cases: no top-left window controls.
  // 5. iPad fullscreen (symmetric corner radii).
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 32.0, 0.0, 20.0, 0.0 },
                                            (MBIOSEdgeInsets){ 32.0, 9.5, 20.0, 9.5 },
                                            (MBIOSEdgeInsets){ 32.0, 0.0, 20.0, 0.0 }) == 0);
  // 6. iPhone portrait (symmetric corner radii).
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 62.0, 0.0, 34.0, 0.0 },
                                            (MBIOSEdgeInsets){ 62.0, 18.0, 34.0, 18.0 },
                                            (MBIOSEdgeInsets){ 62.0, 0.0, 34.0, 0.0 }) == 0);
  // 7. iPhone landscape (62 pt on both left and right).
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 0.0, 62.0, 21.0, 62.0 },
                                            (MBIOSEdgeInsets){ 0.0, 62.0, 21.0, 62.0 },
                                            (MBIOSEdgeInsets){ 18.0, 62.0, 21.0, 62.0 }) == 0);
  // 8. Right 84 pt bar, no top bar, 9.5 pt single top-left corner.
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 0.0, 0.0, 20.0, 84.0 },
                                            (MBIOSEdgeInsets){ 0.0, 9.5, 20.0, 84.0 },
                                            (MBIOSEdgeInsets){ 9.5, 0.0, 20.0, 84.0 }) == 0);
  // 9. Right 62 pt bar, 18 pt single top-left corner.
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 0.0, 0.0, 21.0, 62.0 },
                                            (MBIOSEdgeInsets){ 0.0, 18.0, 21.0, 62.0 },
                                            (MBIOSEdgeInsets){ 18.0, 0.0, 21.0, 62.0 }) == 0);
  // 10. Right 84 pt bar, outer screen corner radius 8 pt.
  double c8 = 8.0 * (1.0 - 1.0 / sqrt(2.0));
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 0.0, 0.0, 20.0, 84.0 },
                                            (MBIOSEdgeInsets){ 0.0, c8, 20.0, 84.0 },
                                            (MBIOSEdgeInsets){ c8, 0.0, 20.0, 84.0 }) == 0);
  // 11. Right 84 pt bar, inner screen corner radius 59 pt.
  double c59 = 59.0 * (1.0 - 1.0 / sqrt(2.0));
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 0.0, 0.0, 20.0, 84.0 },
                                            (MBIOSEdgeInsets){ 0.0, c59, 20.0, 84.0 },
                                            (MBIOSEdgeInsets){ c59, 0.0, 20.0, 84.0 }) == 0);

  // 12. RTL top-right controls are not top-left (not handled yet).
  CHECK(mb_ios_window_has_top_left_controls((MBIOSEdgeInsets){ 10.0, 0.0, 10.0, 0.0 },
                                            (MBIOSEdgeInsets){ 10.0, 9.5, 10.0, 66.0 },
                                            (MBIOSEdgeInsets){ 53.0, 0.0, 10.0, 0.0 }) == 0);

  if (failed) return 1;
  printf("ios_window_state_test: OK\n");
  return 0;
}
