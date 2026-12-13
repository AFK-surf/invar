// Windows `stepDownOnResign` z-order & foreground-tracking helpers shared by win_app.c and
// packages/host/tests/win_stepdown_test.c.
//
// Keeps elevated overlay windows from staying stuck at WS_EX_TOPMOST after an external process
// takes the foreground (including when the primary window was hidden via ShowWindow(SW_HIDE) so
// Windows never delivered WM_ACTIVATEAPP(FALSE), when an async WINEVENT_OUTOFCONTEXT callback
// carries a stale hwnd_fg, when SetWindowPos re-enters a foreground callback mid-pass, or when
// win_front_panel foreground lock failed).
#ifndef MB_WIN_STEPDOWN_H
#define MB_WIN_STEPDOWN_H

#include <stddef.h>
#include <stdint.h>

static inline int mb_win_stepdown_effective_level(
    int desired_level, int step_down_on_resign, int app_active) {
  return (step_down_on_resign && !app_active) ? 0 : desired_level;
}

static inline int mb_win_stepdown_is_stepped_down(
    int desired_level, int step_down_on_resign, int app_active) {
  return (step_down_on_resign && desired_level > 0 && !app_active) ? 1 : 0;
}

// When win_front_panel fails to take the foreground (`!took`), unconditionally strip WS_EX_TOPMOST
// for any elevated `stepDownOnResign` window rather than gating on a pre-call `waits` snapshot.
static inline int mb_win_stepdown_should_strip_on_refused(
    int took, int step_down_on_resign, int desired_level) {
  return (!took && step_down_on_resign && desired_level > 0) ? 1 : 0;
}

// Restores GWL_EXSTYLE when exiting full screen while preserving live bits that may have changed
// during full screen (such as WS_EX_LAYERED, WS_EX_TRANSPARENT, and WS_EX_TOPMOST).
static inline uintptr_t mb_win_fullscreen_restore_ex_style(
    uintptr_t saved_ex, uintptr_t live_ex, uintptr_t preserve_mask) {
  return (saved_ex & ~preserve_mask) | (live_ex & preserve_mask);
}

// Whether exiting full screen must re-apply the window's effective z-order level:
// - Elevated (`desired_level > 0`), `step_down_on_resign`, and `panel` windows re-apply their
//   effective level (restoring HWND_TOPMOST when active, or stripping/stepping down when inactive).
// - Plain normal windows leave z-order untouched unless a stale WS_EX_TOPMOST bit is still live.
static inline int mb_win_fullscreen_exit_should_apply_level(
    int desired_level, int step_down_on_resign, int panel, int live_has_topmost) {
  return (desired_level > 0 || step_down_on_resign || panel || live_has_topmost) ? 1 : 0;
}

// Reentrancy-safe, dirty-bit coalescing sync state for multi-panel step-down updates.
typedef struct MbWinStepdownSync {
  int in_sync;
  int dirty;
  int has_override;
  int override_active;
} MbWinStepdownSync;

typedef int (*mb_win_stepdown_query_fg_fn)(void *ctx, void **out_fg);
typedef void (*mb_win_stepdown_apply_slot_fn)(void *ctx, int slot_idx, int active, void *fg_hint);

// Runs a coalesced step-down pass across `slot_count` slots.
// - `use_override == 0`: live query (EVENT_SYSTEM_FOREGROUND, WM_ACTIVATEAPP(TRUE)); always reads
//   live foreground via `query_fg` and never trusts a potentially stale async event HWND.
// - `use_override == 1`: synchronous deactivation (WM_ACTIVATEAPP(FALSE), WM_ACTIVATE(WA_INACTIVE)
//   with lp == 0) where `GetForegroundWindow()` may not yet have finished switching away; uses
//   `override_active` for that pass and clears it immediately.
// - If re-entered while `st->in_sync != 0` (e.g. SetWindowPos dispatching a nested WinEvent),
//   sets `st->dirty = 1` and returns immediately; the outer loop aborts the stale pass and
//   re-scans all slots against the latest foreground so every panel converges to the same state.
static inline void mb_win_stepdown_sync_run(
    MbWinStepdownSync *st,
    int use_override,
    int override_active,
    int slot_count,
    mb_win_stepdown_query_fg_fn query_fg,
    mb_win_stepdown_apply_slot_fn apply_slot,
    void *ctx) {
  if (!st || !query_fg || !apply_slot || slot_count <= 0) return;
  if (st->in_sync) {
    st->dirty = 1;
    if (use_override) {
      st->has_override = 1;
      st->override_active = override_active ? 1 : 0;
    } else {
      st->has_override = 0;
      st->override_active = 0;
    }
    return;
  }
  st->in_sync = 1;
  st->dirty = 1;
  st->has_override = use_override ? 1 : 0;
  st->override_active = use_override ? (override_active ? 1 : 0) : 0;
  while (st->dirty) {
    st->dirty = 0;
    void *live_fg = NULL;
    int live_active = query_fg(ctx, &live_fg) ? 1 : 0;
    int pass_active = live_active;
    if (st->has_override) {
      pass_active = st->override_active;
      st->has_override = 0;
      st->override_active = 0;
    }
    for (int i = 0; i < slot_count; i++) {
      apply_slot(ctx, i, pass_active, live_fg);
      if (st->dirty) break;
    }
  }
  st->in_sync = 0;
}

#ifdef _WIN32

static inline int mb_win_fg_is_ours(HWND fg) {
  if (!fg) return 0;
  DWORD fg_pid = 0;
  GetWindowThreadProcessId(fg, &fg_pid);
  return fg_pid == GetCurrentProcessId() ? 1 : 0;
}

// Applies the effective z-band for `h` given `app_active` and optional foreground hint `fg_hint`.
// When stepped down, strips WS_EX_TOPMOST first and yields behind the external foreground window
// (preferring non-topmost external `fg_hint`, then `GetForegroundWindow()`, else `HWND_BOTTOM`).
// Returns 1 if stepped down, 0 otherwise.
static inline int mb_win_stepdown_apply_z(
    HWND h, int desired_level, int step_down_on_resign, int app_active, HWND fg_hint) {
  if (!h) return 0;
  int eff = mb_win_stepdown_effective_level(desired_level, step_down_on_resign, app_active);
  int stepped_down = mb_win_stepdown_is_stepped_down(desired_level, step_down_on_resign, app_active);
  HWND z = eff > 0 ? HWND_TOPMOST : HWND_NOTOPMOST;
  SetWindowPos(h, z, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  if (!stepped_down) return 0;

  HWND ext_fg = NULL;
  if (fg_hint && fg_hint != h && !mb_win_fg_is_ours(fg_hint)) {
    ext_fg = fg_hint;
  } else {
    HWND cur_fg = GetForegroundWindow();
    if (cur_fg && cur_fg != h && !mb_win_fg_is_ours(cur_fg)) {
      ext_fg = cur_fg;
    }
  }
  if (ext_fg) {
    if ((GetWindowLongW(ext_fg, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
      SetWindowPos(h, ext_fg, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
  } else {
    SetWindowPos(h, HWND_BOTTOM, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  }
  return 1;
}

#endif  // _WIN32

#endif  // MB_WIN_STEPDOWN_H
