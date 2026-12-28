// packages/host/native/ios_window_state.h tests: iPadOS 26+ windowed top-left
// control ("traffic light") detection and pre-controller / runtime orientation
// state transitions.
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

  // Orientation state: pre-controller calls must persist into controller init.
  // 13. set_turnable(1) before controller attach -> turnable == 1, iPhone allows landscape & portrait.
  {
    MBIOSOrientationState st = MB_IOS_ORIENTATION_STATE_INIT;
    int32_t sideways = -1, turnable = -1;
    CHECK(mb_ios_orientation_set_turnable(&st, 1) == 0);
    mb_ios_orientation_attach(&st, &sideways, &turnable, NULL);
    CHECK(sideways == 0 && turnable == 1);
    CHECK(mb_ios_orientation_mask(sideways, 0, 0, turnable) == MB_IOS_ORIENT_ALL_BUT_UPSIDE_DOWN);
    CHECK(mb_ios_orientation_mask(sideways, 0, 1, turnable) == MB_IOS_ORIENT_ALL);
  }

  // 14. set_turnable(1) then set_turnable(0) before attach -> turnable == 0, iPhone stays portrait.
  {
    MBIOSOrientationState st = MB_IOS_ORIENTATION_STATE_INIT;
    int32_t sideways = -1, turnable = -1;
    CHECK(mb_ios_orientation_set_turnable(&st, 1) == 0);
    CHECK(mb_ios_orientation_set_turnable(&st, 0) == 0);
    mb_ios_orientation_attach(&st, &sideways, &turnable, NULL);
    CHECK(sideways == 0 && turnable == 0);
    CHECK(mb_ios_orientation_mask(sideways, 0, 0, turnable) == MB_IOS_ORIENT_PORTRAIT);
    CHECK(mb_ios_orientation_mask(sideways, 0, 1, turnable) == MB_IOS_ORIENT_ALL);
  }

  // 15. set_sideways(1) before attach -> sideways == 1, landscape takes precedence over turnable/hinge/iPad.
  {
    MBIOSOrientationState st = MB_IOS_ORIENTATION_STATE_INIT;
    int32_t sideways = -1, turnable = -1;
    CHECK(mb_ios_orientation_set_sideways(&st, 1) == 0);
    mb_ios_orientation_attach(&st, &sideways, &turnable, NULL);
    CHECK(sideways == 1 && turnable == 0);
    CHECK(mb_ios_orientation_mask(sideways, 0, 0, 0) == MB_IOS_ORIENT_LANDSCAPE);
    CHECK(mb_ios_orientation_mask(sideways, 0, 0, 1) == MB_IOS_ORIENT_LANDSCAPE);
    CHECK(mb_ios_orientation_mask(sideways, 1, 0, 0) == MB_IOS_ORIENT_LANDSCAPE);
    CHECK(mb_ios_orientation_mask(sideways, 0, 1, 0) == MB_IOS_ORIENT_LANDSCAPE);
  }

  // 16. set_sideways(1) then set_sideways(0) before attach -> sideways == 0, iPhone portrait.
  {
    MBIOSOrientationState st = MB_IOS_ORIENTATION_STATE_INIT;
    int32_t sideways = -1, turnable = -1;
    CHECK(mb_ios_orientation_set_sideways(&st, 1) == 0);
    CHECK(mb_ios_orientation_set_sideways(&st, 0) == 0);
    mb_ios_orientation_attach(&st, &sideways, &turnable, NULL);
    CHECK(sideways == 0 && turnable == 0);
    CHECK(mb_ios_orientation_mask(sideways, 0, 0, turnable) == MB_IOS_ORIENT_PORTRAIT);
  }

  // 17. Runtime toggles after attach report changes once and keep precedence rules.
  {
    MBIOSOrientationState st = MB_IOS_ORIENTATION_STATE_INIT;
    int32_t sideways = -1, turnable = -1;
    mb_ios_orientation_attach(&st, &sideways, &turnable, NULL);
    CHECK(sideways == 0 && turnable == 0);
    CHECK(mb_ios_orientation_set_turnable(&st, 0) == 0);
    CHECK(mb_ios_orientation_set_turnable(&st, 1) == 1);
    CHECK(mb_ios_orientation_set_turnable(&st, 2) == 0);
    CHECK(mb_ios_orientation_set_sideways(&st, 1) == 1);
    CHECK(mb_ios_orientation_set_sideways(&st, 1) == 0);
    CHECK(mb_ios_orientation_mask(st.sideways, 0, 0, st.turnable) == MB_IOS_ORIENT_LANDSCAPE);
    // Turning turnable off while sideways stays landscape.
    CHECK(mb_ios_orientation_set_turnable(&st, 0) == 1);
    CHECK(mb_ios_orientation_mask(st.sideways, 0, 0, st.turnable) == MB_IOS_ORIENT_LANDSCAPE);
    // Re-enable turnable and exit sideways -> falls back to all-but-upside-down on iPhone.
    CHECK(mb_ios_orientation_set_turnable(&st, 1) == 1);
    CHECK(mb_ios_orientation_set_sideways(&st, 0) == 1);
    CHECK(mb_ios_orientation_mask(st.sideways, 0, 0, st.turnable) == MB_IOS_ORIENT_ALL_BUT_UPSIDE_DOWN);
    // Exiting turnable restores portrait on iPhone (and all-but-upside-down on a foldable).
    CHECK(mb_ios_orientation_set_turnable(&st, 0) == 1);
    CHECK(mb_ios_orientation_mask(st.sideways, 0, 0, st.turnable) == MB_IOS_ORIENT_PORTRAIT);
    CHECK(mb_ios_orientation_mask(st.sideways, 1, 0, st.turnable) == MB_IOS_ORIENT_ALL_BUT_UPSIDE_DOWN);
    // Re-attaching a new controller inherits the latest state.
    CHECK(mb_ios_orientation_set_sideways(&st, 1) == 1);
    sideways = -1;
    turnable = -1;
    mb_ios_orientation_attach(&st, &sideways, &turnable, NULL);
    CHECK(sideways == 1 && turnable == 0);
  }

  // 18. set_system_bars_hidden(1) before attach persists into init without changing orientation.
  {
    MBIOSOrientationState st = MB_IOS_ORIENTATION_STATE_INIT;
    int32_t sideways = -1, turnable = -1, bars_hidden = -1;
    CHECK(mb_ios_orientation_set_system_bars_hidden(&st, 1) == 0);
    mb_ios_orientation_attach(&st, &sideways, &turnable, &bars_hidden);
    CHECK(sideways == 0 && turnable == 0 && bars_hidden == 1);
    CHECK(mb_ios_orientation_mask(sideways, 0, 0, turnable) == MB_IOS_ORIENT_PORTRAIT);
    CHECK(mb_ios_system_bars_hidden(sideways, bars_hidden) == 1);
  }

  // 19. Runtime toggles of system_bars_hidden are independent of sideways and keep sideways hiding intact.
  {
    MBIOSOrientationState st = MB_IOS_ORIENTATION_STATE_INIT;
    int32_t sideways = -1, turnable = -1, bars_hidden = -1;
    mb_ios_orientation_attach(&st, &sideways, &turnable, &bars_hidden);
    CHECK(sideways == 0 && turnable == 0 && bars_hidden == 0);
    CHECK(mb_ios_system_bars_hidden(st.sideways, st.system_bars_hidden) == 0);
    CHECK(mb_ios_orientation_set_system_bars_hidden(&st, 0) == 0);
    CHECK(mb_ios_orientation_set_system_bars_hidden(&st, 1) == 1);
    CHECK(mb_ios_orientation_set_system_bars_hidden(&st, 2) == 0);
    CHECK(mb_ios_system_bars_hidden(st.sideways, st.system_bars_hidden) == 1);
    CHECK(mb_ios_orientation_mask(st.sideways, 0, 0, st.turnable) == MB_IOS_ORIENT_PORTRAIT);
    // Turning sideways on and clearing explicit system_bars_hidden still hides bars while sideways is active.
    CHECK(mb_ios_orientation_set_sideways(&st, 1) == 1);
    CHECK(mb_ios_orientation_set_system_bars_hidden(&st, 0) == 1);
    CHECK(mb_ios_system_bars_hidden(st.sideways, st.system_bars_hidden) == 1);
    // Exiting sideways restores bars once explicit system_bars_hidden is 0.
    CHECK(mb_ios_orientation_set_sideways(&st, 0) == 1);
    CHECK(mb_ios_system_bars_hidden(st.sideways, st.system_bars_hidden) == 0);
    // Re-attaching a new controller inherits the latest system_bars_hidden state.
    CHECK(mb_ios_orientation_set_system_bars_hidden(&st, 1) == 1);
    bars_hidden = -1;
    mb_ios_orientation_attach(&st, &sideways, &turnable, &bars_hidden);
    CHECK(sideways == 0 && turnable == 0 && bars_hidden == 1);
  }

  if (failed) return 1;
  printf("ios_window_state_test: OK\n");
  return 0;
}
