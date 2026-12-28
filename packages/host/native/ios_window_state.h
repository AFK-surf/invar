// Pure helpers for iOS window controls ("traffic lights") detection and
// orientation override state across pre-controller launch, init, and runtime
// toggles. Shared between ios_app.m and macOS-runnable unit tests
// (ios_window_state_test.m).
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

// Mirror UIInterfaceOrientationMask bit positions (verified with _Static_assert
// in ios_app.m against UIKit's UIOrientation.h).
enum {
  MB_IOS_ORIENT_PORTRAIT = 1u << 1,
  MB_IOS_ORIENT_PORTRAIT_UPSIDE_DOWN = 1u << 2,
  MB_IOS_ORIENT_LANDSCAPE_RIGHT = 1u << 3,
  MB_IOS_ORIENT_LANDSCAPE_LEFT = 1u << 4,
  MB_IOS_ORIENT_LANDSCAPE = MB_IOS_ORIENT_LANDSCAPE_LEFT | MB_IOS_ORIENT_LANDSCAPE_RIGHT,
  MB_IOS_ORIENT_ALL_BUT_UPSIDE_DOWN = MB_IOS_ORIENT_PORTRAIT | MB_IOS_ORIENT_LANDSCAPE,
  MB_IOS_ORIENT_ALL = MB_IOS_ORIENT_ALL_BUT_UPSIDE_DOWN | MB_IOS_ORIENT_PORTRAIT_UPSIDE_DOWN,
};

typedef struct {
  int32_t sideways;
  int32_t turnable;
  int32_t system_bars_hidden;
  int32_t attached;
} MBIOSOrientationState;

#define MB_IOS_ORIENTATION_STATE_INIT { 0, 0, 0, 0 }

// Update desired sideways mode. Returns 1 when an attached controller must be
// updated, or 0 if unchanged or stored before controller creation.
static inline int32_t mb_ios_orientation_set_sideways(MBIOSOrientationState *st, int32_t on) {
  int32_t next = on != 0 ? 1 : 0;
  if (st->sideways == next) return 0;
  st->sideways = next;
  return st->attached ? 1 : 0;
}

// Update desired turnable mode. Returns 1 when an attached controller must be
// updated, or 0 if unchanged or stored before controller creation.
static inline int32_t mb_ios_orientation_set_turnable(MBIOSOrientationState *st, int32_t on) {
  int32_t next = on != 0 ? 1 : 0;
  if (st->turnable == next) return 0;
  st->turnable = next;
  return st->attached ? 1 : 0;
}

// Update desired explicit system-bar hiding mode (status bar + Home indicator
// auto-hide, independent of sideways landscape locking). Returns 1 when an
// attached controller must be updated, or 0 if unchanged or stored before
// controller creation.
static inline int32_t mb_ios_orientation_set_system_bars_hidden(MBIOSOrientationState *st,
                                                                int32_t hidden) {
  int32_t next = hidden != 0 ? 1 : 0;
  if (st->system_bars_hidden == next) return 0;
  st->system_bars_hidden = next;
  return st->attached ? 1 : 0;
}

// Sync pending orientation and system-bar flags into a newly created
// MBController before UIKit first queries supportedInterfaceOrientations /
// status bar / home indicator.
static inline void mb_ios_orientation_attach(MBIOSOrientationState *st,
                                             int32_t *out_sideways,
                                             int32_t *out_turnable,
                                             int32_t *out_system_bars_hidden) {
  st->attached = 1;
  if (out_sideways) *out_sideways = st->sideways;
  if (out_turnable) *out_turnable = st->turnable;
  if (out_system_bars_hidden) *out_system_bars_hidden = st->system_bars_hidden;
}

// Effective system-bar hidden state: either sideways mode or explicit hiding.
static inline int32_t mb_ios_system_bars_hidden(int32_t sideways,
                                                int32_t system_bars_hidden) {
  return (sideways != 0 || system_bars_hidden != 0) ? 1 : 0;
}

// Compute supportedInterfaceOrientations mask for MBController's `held`.
// `sideways` takes precedence over hinge/foldable, iPad, and `turnable`.
static inline uint32_t mb_ios_orientation_mask(int32_t sideways,
                                               int32_t has_hinge,
                                               int32_t is_pad,
                                               int32_t turnable) {
  if (sideways) return MB_IOS_ORIENT_LANDSCAPE;
  if (has_hinge) return MB_IOS_ORIENT_ALL_BUT_UPSIDE_DOWN;
  uint32_t upright = is_pad ? MB_IOS_ORIENT_ALL : MB_IOS_ORIENT_PORTRAIT;
  return turnable ? (MB_IOS_ORIENT_ALL_BUT_UPSIDE_DOWN | upright) : upright;
}

#endif
