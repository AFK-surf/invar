// Pure helper for detecting iPadOS 26+ windowed top-left system window controls
// ("traffic lights") from UIViewLayoutRegion corner-adapted safe area insets.
// Shared between ios_app.m and macOS-runnable unit tests (ios_window_state_test.m).
#ifndef INVAR_IOS_WINDOW_STATE_H
#define INVAR_IOS_WINDOW_STATE_H

#include <stdint.h>

typedef struct {
  double top;
  double left;
  double bottom;
  double right;
} MBIOSEdgeInsets;

// Minimum excess inset (points) beyond symmetric screen corner radii and raw
// safeAreaInsets to identify windowed top-left controls. On iOS 27.0 Simulator,
// traffic lights measure ~66x43 pt while single rounded corners stay <= 18 pt.
enum { MB_IOS_CONTROLS_LEAST = 24 };

// Detect iPadOS 26+ windowed top-left system window controls (LTR only).
// When the layout direction is RTL, controls sit at the top right and this
// returns 0 (not handled yet).
static inline int32_t mb_ios_window_has_top_left_controls(MBIOSEdgeInsets safe,
                                                          MBIOSEdgeInsets reg_h,
                                                          MBIOSEdgeInsets reg_v) {
  double extra_left = reg_h.left - safe.left;
  double extra_right = reg_h.right - safe.right;
  double extra_top = reg_v.top - safe.top;
  return extra_left - extra_right >= MB_IOS_CONTROLS_LEAST && extra_top >= MB_IOS_CONTROLS_LEAST ? 1 : 0;
}

#endif
