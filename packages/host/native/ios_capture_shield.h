// Pure-C state machine and lock-free coalescing hub for iOS QA1838
// capture-exclusion privacy overlay lifecycle across UIScene connect,
// resign-active, background, become-active, disconnect, and runtime toggles.
// Kept free of UIKit imports so host unit tests can exercise every transition
// and cross-thread coalescing invariant deterministically.
#ifndef INVAR_IOS_CAPTURE_SHIELD_H
#define INVAR_IOS_CAPTURE_SHIELD_H

#include <stdatomic.h>
#include <stdint.h>

typedef enum {
  MB_IOS_SHIELD_NONE = 0,
  MB_IOS_SHIELD_SHOW = 1,
  MB_IOS_SHIELD_HIDE = 2,
} MBIosCaptureShieldAction;

typedef struct {
  int32_t connected;
  int32_t active;
  int32_t shown;
} MBIosCaptureShieldState;

#define MB_IOS_CAPTURE_SHIELD_STATE_INIT { 0, 0, 0 }

// Process-wide desired flag and coalescing gate for off-main-thread updates.
typedef struct {
  _Atomic int32_t desired;
  _Atomic int32_t sync_scheduled;
} MBIosCaptureShieldHub;

#define MB_IOS_CAPTURE_SHIELD_HUB_INIT { 0, 0 }

// On iOS only the primary window (wid == 0) is valid.
static inline int32_t mb_ios_capture_shield_valid_wid(int32_t wid) {
  return wid == 0 ? 1 : 0;
}

// Store the latest desired exclusion flag from any thread.
// When `on_main` is non-zero, returns 1 so the caller syncs immediately on the
// main thread. When `on_main` is 0, atomically claims the coalescing gate and
// returns 1 only on the 0 -> 1 transition (coalescing bursts of off-main calls
// onto main-queue syncs).
static inline int32_t mb_ios_capture_shield_hub_set_desired(
    MBIosCaptureShieldHub *hub, int32_t exclude, int32_t on_main) {
  int32_t next = exclude != 0 ? 1 : 0;
  atomic_store_explicit(&hub->desired, next, memory_order_seq_cst);
  if (on_main) return 1;
  return atomic_exchange_explicit(&hub->sync_scheduled, 1, memory_order_seq_cst) == 0 ? 1 : 0;
}

// Read the latest desired state (e.g. inside scene delegate callbacks).
static inline int32_t mb_ios_capture_shield_hub_load_desired(
    const MBIosCaptureShieldHub *hub) {
  return atomic_load_explicit(&hub->desired, memory_order_seq_cst);
}

// Begin a main-queue sync: clears `sync_scheduled` BEFORE loading `desired`
// under seq_cst total order so any concurrent off-main store either precedes
// the load (observed here) or follows the clear (scheduling a follow-up sync).
static inline int32_t mb_ios_capture_shield_hub_take_main_desired(
    MBIosCaptureShieldHub *hub) {
  atomic_store_explicit(&hub->sync_scheduled, 0, memory_order_seq_cst);
  return atomic_load_explicit(&hub->desired, memory_order_seq_cst);
}

static inline MBIosCaptureShieldAction mb_ios_capture_shield_reconcile(
    MBIosCaptureShieldState *st, int32_t desired) {
  int32_t want = (st->connected && !st->active && desired != 0) ? 1 : 0;
  if (want == st->shown) return MB_IOS_SHIELD_NONE;
  st->shown = want;
  return want ? MB_IOS_SHIELD_SHOW : MB_IOS_SHIELD_HIDE;
}

static inline MBIosCaptureShieldAction mb_ios_capture_shield_connect(
    MBIosCaptureShieldState *st, int32_t is_active, int32_t desired) {
  st->connected = 1;
  st->active = is_active != 0 ? 1 : 0;
  return mb_ios_capture_shield_reconcile(st, desired);
}

static inline MBIosCaptureShieldAction mb_ios_capture_shield_resign_active(
    MBIosCaptureShieldState *st, int32_t desired) {
  st->active = 0;
  return mb_ios_capture_shield_reconcile(st, desired);
}

static inline MBIosCaptureShieldAction mb_ios_capture_shield_enter_background(
    MBIosCaptureShieldState *st, int32_t desired) {
  st->active = 0;
  return mb_ios_capture_shield_reconcile(st, desired);
}

static inline MBIosCaptureShieldAction mb_ios_capture_shield_become_active(
    MBIosCaptureShieldState *st, int32_t desired) {
  st->active = 1;
  return mb_ios_capture_shield_reconcile(st, desired);
}

static inline MBIosCaptureShieldAction mb_ios_capture_shield_set_desired(
    MBIosCaptureShieldState *st, int32_t desired) {
  return mb_ios_capture_shield_reconcile(st, desired);
}

static inline MBIosCaptureShieldAction mb_ios_capture_shield_disconnect(
    MBIosCaptureShieldState *st) {
  st->connected = 0;
  st->active = 0;
  if (!st->shown) return MB_IOS_SHIELD_NONE;
  st->shown = 0;
  return MB_IOS_SHIELD_HIDE;
}

typedef struct {
  double x;
  double y;
  double w;
  double h;
} MBIosCaptureShieldRect;

// Returns 1 if a presented view controller is not dismissing, belongs to the
// same window, and covers the full window bounds (within sub-pixel tolerance)
// so UIKit delegates full-window orientation and system chrome to it.
// Returns 0 for partial sheets, alerts, popovers, and share sheets so the
// underlying full-window controller remains authoritative.
static inline int32_t mb_ios_capture_shield_presented_fills_window(
    int32_t is_dismissing,
    int32_t same_window,
    MBIosCaptureShieldRect presented_in_window,
    MBIosCaptureShieldRect window_bounds) {
  if (is_dismissing || !same_window) return 0;
  if (window_bounds.w <= 0.0 || window_bounds.h <= 0.0) return 0;
  if (presented_in_window.w <= 0.0 || presented_in_window.h <= 0.0) return 0;
  const double eps = 0.5;
  return (presented_in_window.x <= window_bounds.x + eps &&
          presented_in_window.y <= window_bounds.y + eps &&
          presented_in_window.x + presented_in_window.w >= window_bounds.x + window_bounds.w - eps &&
          presented_in_window.y + presented_in_window.h >= window_bounds.y + window_bounds.h - eps)
             ? 1
             : 0;
}

#endif
