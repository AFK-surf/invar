#ifndef INVAR_WIN_OVERLAY_H
#define INVAR_WIN_OVERLAY_H

#include <stdint.h>
#include <windows.h>

#ifndef WDA_NONE
#define WDA_NONE 0x00000000u
#endif
#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011u
#endif

// Framework-owned fullscreen overlay window contract on Windows:
// - Final style: WS_POPUP with TOOLWINDOW | NOREDIRECTIONBITMAP | LAYERED | TRANSPARENT | NOACTIVATE
//   (no taskbar button, no Alt-Tab entry, click-through, non-activating, DComp transparent).
// - Creation sequence: create hidden WITHOUT WS_EX_LAYERED | WS_EX_TRANSPARENT (`mb_win_overlay_create_ex_style`),
//   apply `WDA_EXCLUDEFROMCAPTURE`, then add `WS_EX_LAYERED | WS_EX_TRANSPARENT` + `SWP_FRAMECHANGED` and verify
//   `GetWindowDisplayAffinity` still reports `WDA_EXCLUDEFROMCAPTURE`. Observed on build 20348 (Windows Server 2022;
//   Windows 10 builds 19041-19045 not measured), `SetWindowDisplayAffinity` fails with error 8 on layered windows that
//   have never had `SetLayeredWindowAttributes` / `UpdateLayeredWindow` called on them (style behavior measured by
//   `examples/embed_host/host_win.c` Gate 18; full production path exercised by `examples/backdrop_probe`). Setting
//   exclusion before adding the click-through bits keeps the exact same final window state.
// - Rectangle taken directly from MonitorFromWindow(coverOf)'s rcMonitor in physical pixels
//   (never converted through logical points or window 0's DPI).
// - WDA_EXCLUDEFROMCAPTURE requires Windows 10 2004 (build 19041) or newer.

static inline DWORD mb_win_overlay_style(void) {
  return WS_POPUP;
}

// Final extended style contract (all 5 bits).
static inline DWORD mb_win_overlay_ex_style(void) {
  return WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
}

// Initial extended style for CreateWindowExW: omits WS_EX_LAYERED | WS_EX_TRANSPARENT so
// SetWindowDisplayAffinity succeeds before click-through bits are added.
static inline DWORD mb_win_overlay_create_ex_style(void) {
  return mb_win_overlay_ex_style() & ~(DWORD)(WS_EX_LAYERED | WS_EX_TRANSPARENT);
}

static inline int mb_win_overlay_build_supported(uint32_t major, uint32_t build) {
  return major > 10u || (major == 10u && build >= 19041u);
}

// Validates a JSON window ID (`coverOf` / `below`): must be a finite integer after parsing to `double` in `[0, max_wins)`
// (`jnum` parses via `strtod`). Returns 1 and writes `*out_wid` on success; returns 0 on NaN, Inf, fractional, or out-of-range values.
static inline int mb_win_overlay_parse_wid(double v, int max_wins, int *out_wid) {
  if (max_wins <= 0 || !(v >= 0.0 && v < (double)max_wins)) return 0;
  int id = (int)v;
  if ((double)id != v) return 0;
  if (out_wid) *out_wid = id;
  return 1;
}

// Resolves `cover_h` (and optional `below_h`) to the target monitor's physical-pixel rcMonitor
// and the top-level root HWND of `below_h` (for embedded child windows via GA_ROOT).
// Returns 0 if either HWND is invalid, the monitor rect is empty, or `below` is minimized/hidden.
static inline int mb_win_overlay_resolve_target(HWND cover_h, HWND below_h, int has_below, RECT *out_rect,
                                                HWND *out_below_root) {
  if (out_below_root) *out_below_root = NULL;
  if (!cover_h || !IsWindow(cover_h) || !out_rect) return 0;
  HWND cover_root = GetAncestor(cover_h, GA_ROOT);
  if (!cover_root) cover_root = cover_h;
  HMONITOR mon = MonitorFromWindow(cover_root, MONITOR_DEFAULTTONEAREST);
  if (!mon) return 0;
  MONITORINFO mi;
  ZeroMemory(&mi, sizeof mi);
  mi.cbSize = (DWORD)sizeof mi;
  if (!GetMonitorInfoW(mon, &mi)) return 0;
  if (mi.rcMonitor.right <= mi.rcMonitor.left || mi.rcMonitor.bottom <= mi.rcMonitor.top) return 0;
  if (has_below) {
    if (!below_h || !IsWindow(below_h)) return 0;
    HWND broot = GetAncestor(below_h, GA_ROOT);
    if (!broot) broot = below_h;
    if (IsIconic(broot) || !IsWindowVisible(broot)) return 0;
    if (out_below_root) *out_below_root = broot;
  }
  *out_rect = mi.rcMonitor;
  return 1;
}

// Applies capture exclusion (`WDA_EXCLUDEFROMCAPTURE`) to an overlay HWND; returns 1 on success, 0 on failure.
// Shared between `win_app.c:win_open_overlay` and `win_overlay_test.c` so capture-exclusion regressions are tested.
static inline int mb_win_overlay_apply_exclude_from_capture(HWND overlay_h) {
  if (!overlay_h || !IsWindow(overlay_h)) return 0;
  return SetWindowDisplayAffinity(overlay_h, WDA_EXCLUDEFROMCAPTURE) ? 1 : 0;
}

// Applies capture exclusion (`WDA_EXCLUDEFROMCAPTURE`) first, then adds `WS_EX_LAYERED | WS_EX_TRANSPARENT`
// + `SWP_FRAMECHANGED`, then verifies `GetWindowDisplayAffinity` still reads back `WDA_EXCLUDEFROMCAPTURE`.
// Shared across `win_app.c:win_open_overlay`, `mb_win_overlay_exclusion_probe`, and `win_overlay_test.c`.
static inline int mb_win_overlay_exclude_then_click_through(HWND overlay_h, DWORD *out_err, const char **out_step) {
  if (out_err) *out_err = 0;
  if (out_step) *out_step = NULL;
  if (!overlay_h || !IsWindow(overlay_h)) {
    if (out_step) *out_step = "IsWindow";
    return 0;
  }
  if (!SetWindowDisplayAffinity(overlay_h, WDA_EXCLUDEFROMCAPTURE)) {
    if (out_err) *out_err = GetLastError();
    if (out_step) *out_step = "SetWindowDisplayAffinity";
    return 0;
  }
  const LONG_PTR click_bits = (LONG_PTR)(WS_EX_LAYERED | WS_EX_TRANSPARENT);
  LONG_PTR cur = GetWindowLongPtrW(overlay_h, GWL_EXSTYLE);
  SetLastError(0);
  SetWindowLongPtrW(overlay_h, GWL_EXSTYLE, cur | click_bits);
  DWORD swl_err = GetLastError();
  LONG_PTR after = GetWindowLongPtrW(overlay_h, GWL_EXSTYLE);
  if ((after & click_bits) != click_bits) {
    if (out_err) *out_err = swl_err;
    if (out_step) *out_step = "SetWindowLongPtrW";
    return 0;
  }
  SetWindowPos(overlay_h, NULL, 0, 0, 0, 0,
               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  DWORD aff = 0;
  if (!GetWindowDisplayAffinity(overlay_h, &aff) || aff != WDA_EXCLUDEFROMCAPTURE) {
    if (out_err) *out_err = GetLastError();
    if (out_step) *out_step = "GetWindowDisplayAffinity";
    return 0;
  }
  return 1;
}

// One-shot runtime probe verifying whether this Windows build supports the exact overlay
// create -> exclude -> add-click-through sequence.
// Returns 1 if accepted, 0 if refused by the exclusion/style sequence, or -1 if CreateWindowExW failed (inconclusive;
// callers should not cache -1 as a permanent refusal).
static inline int mb_win_overlay_exclusion_probe(const wchar_t *cls, HINSTANCE inst, DWORD *out_err) {
  if (out_err) *out_err = 0;
  if (!cls || !*cls) return -1;
  HWND h = CreateWindowExW(mb_win_overlay_create_ex_style(), cls, L"", mb_win_overlay_style(), 0, 0, 1, 1, NULL, NULL,
                           inst, NULL);
  if (!h) {
    if (out_err) *out_err = GetLastError();
    return -1;
  }
  DWORD err = 0;
  int ok = mb_win_overlay_exclude_then_click_through(h, &err, NULL);
  DestroyWindow(h);
  if (out_err) *out_err = err;
  return ok ? 1 : 0;
}

// Orders `overlay_h` either at topmost (when `below_root == NULL`) or directly below `below_root`
// after aligning the topmost band with `below_root`.
static inline int mb_win_overlay_order(HWND overlay_h, HWND below_root) {
  if (!overlay_h || !IsWindow(overlay_h)) return 0;
  const UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE;
  if (!below_root) {
    return SetWindowPos(overlay_h, HWND_TOPMOST, 0, 0, 0, 0, flags) ? 1 : 0;
  }
  if (!IsWindow(below_root) || IsIconic(below_root) || !IsWindowVisible(below_root)) return 0;
  BOOL below_topmost = (GetWindowLongW(below_root, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0;
  if (!SetWindowPos(overlay_h, below_topmost ? HWND_TOPMOST : HWND_NOTOPMOST, 0, 0, 0, 0, flags)) return 0;
  return SetWindowPos(overlay_h, below_root, 0, 0, 0, 0, flags) ? 1 : 0;
}

typedef struct {
  int already_ok;
  int direct_ok;
  DWORD direct_err;
  int retried;
  int stripped_bits;
  DWORD strip_err;
  int strip_swp_ok;
  int retry_ok;
  DWORD retry_err;
  int accepted;
  int restore_ok;
  int readback_ok;
  DWORD readback_aff;
  const char *refused_at;
  DWORD refused_err;
  int click_bits_after;
} MbWinCaptureAffinityTrace;

// Aligns capture exclusion (`WDA_EXCLUDEFROMCAPTURE` when `exclude != 0`, else `WDA_NONE`) on a regular top-level
// window. When `force_set == 0`, reads back `GetWindowDisplayAffinity` first and returns 1 immediately if already
// equal to the target value; when `force_set != 0`, skips that shortcut and always calls `SetWindowDisplayAffinity`.
// Tries `SetWindowDisplayAffinity` directly first. Only when the direct call fails AND `allow_strip_retry != 0` AND
// the window carries `WS_EX_LAYERED` or `WS_EX_TRANSPARENT` (caller restricts `allow_strip_retry` to
// `s->layered_by_ignores && s->no_redir`), temporarily strips `WS_EX_LAYERED | WS_EX_TRANSPARENT` + `SWP_FRAMECHANGED`,
// retries `SetWindowDisplayAffinity` if the strip refresh succeeded and the bits are clear, and on every exit after
// stripping attempts to restore click-through via `restore_fn(restore_ctx)` (which returns 1 if it verified
// click-through bits match the desired state; or, when `restore_fn == NULL`, restores the stripped bits +
// `SWP_FRAMECHANGED` and verifies `GWL_EXSTYLE`). Returns `tr.accepted` (whether the OS accepted
// `SetWindowDisplayAffinity` or, with `force_set == 0`, read-back already matched); check `mb_win_capture_complete`
// for whether both the capture state was accepted and the click-through style is intact.
// Caveat: during the brief retry window between stripping and restoring the click-through bits, the window is
// momentarily not click-through.
static inline int mb_win_set_exclude_from_capture_retry(HWND h, int exclude, int allow_strip_retry, int force_set,
                                                        int (*restore_fn)(void *), void *restore_ctx,
                                                        MbWinCaptureAffinityTrace *out_trace) {
  MbWinCaptureAffinityTrace tr;
  ZeroMemory(&tr, sizeof tr);
  const DWORD want = exclude ? WDA_EXCLUDEFROMCAPTURE : WDA_NONE;
  if (!h || !IsWindow(h)) {
    tr.refused_at = "window";
    tr.refused_err = 0;
    if (out_trace) *out_trace = tr;
    return 0;
  }
  if (!force_set) {
    DWORD cur_aff = 0;
    if (GetWindowDisplayAffinity(h, &cur_aff) && cur_aff == want) {
      tr.already_ok = 1;
      tr.accepted = 1;
      tr.readback_ok = 1;
      tr.readback_aff = cur_aff;
      if (out_trace) *out_trace = tr;
      return 1;
    }
  }
  if (SetWindowDisplayAffinity(h, want)) {
    tr.direct_ok = 1;
    tr.accepted = 1;
    DWORD aff = 0;
    tr.readback_ok = GetWindowDisplayAffinity(h, &aff) ? 1 : 0;
    tr.readback_aff = tr.readback_ok ? aff : 0;
    if (out_trace) *out_trace = tr;
    return 1;
  }
  tr.direct_err = GetLastError();
  if (!allow_strip_retry) {
    tr.refused_at = "direct";
    tr.refused_err = tr.direct_err;
    if (out_trace) *out_trace = tr;
    return 0;
  }
  const LONG_PTR click_bits = (LONG_PTR)(WS_EX_LAYERED | WS_EX_TRANSPARENT);
  LONG_PTR cur = GetWindowLongPtrW(h, GWL_EXSTYLE);
  LONG_PTR had_bits = cur & click_bits;
  if (!had_bits) {
    tr.refused_at = "direct";
    tr.refused_err = tr.direct_err;
    if (out_trace) *out_trace = tr;
    return 0;
  }
  SetLastError(0);
  LONG_PTR prev_ex = SetWindowLongPtrW(h, GWL_EXSTYLE, cur & ~click_bits);
  DWORD strip_err = (prev_ex == 0) ? GetLastError() : 0;
  if (prev_ex == 0 && strip_err != 0) {
    tr.strip_err = strip_err;
    tr.refused_at = "strip";
    tr.refused_err = strip_err;
    if (out_trace) *out_trace = tr;
    return 0;
  }
  tr.stripped_bits = (int)had_bits;
  BOOL strip_swp = SetWindowPos(h, NULL, 0, 0, 0, 0,
                                SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
  DWORD strip_swp_err = strip_swp ? 0 : GetLastError();
  LONG_PTR after_strip = GetWindowLongPtrW(h, GWL_EXSTYLE);
  if (strip_swp && (after_strip & click_bits) == 0) {
    tr.strip_swp_ok = 1;
    tr.retried = 1;
    if (SetWindowDisplayAffinity(h, want)) {
      tr.retry_ok = 1;
      tr.accepted = 1;
    } else {
      tr.retry_err = GetLastError();
      tr.refused_at = "retry";
      tr.refused_err = tr.retry_err;
    }
  } else {
    tr.strip_err = strip_swp_err;
    tr.refused_at = "strip refresh";
    tr.refused_err = strip_swp_err;
  }
  if (restore_fn) {
    tr.restore_ok = restore_fn(restore_ctx) ? 1 : 0;
  } else {
    LONG_PTR now = GetWindowLongPtrW(h, GWL_EXSTYLE);
    SetLastError(0);
    LONG_PTR prev_r = SetWindowLongPtrW(h, GWL_EXSTYLE, now | had_bits);
    DWORD r_err = (prev_r == 0) ? GetLastError() : 0;
    BOOL swp_ok = SetWindowPos(h, NULL, 0, 0, 0, 0,
                               SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
    LONG_PTR after_r = GetWindowLongPtrW(h, GWL_EXSTYLE);
    tr.restore_ok = (r_err == 0 && swp_ok && (after_r & had_bits) == had_bits) ? 1 : 0;
  }
  tr.click_bits_after = (int)(GetWindowLongPtrW(h, GWL_EXSTYLE) & click_bits);
  DWORD aff = 0;
  tr.readback_ok = GetWindowDisplayAffinity(h, &aff) ? 1 : 0;
  tr.readback_aff = tr.readback_ok ? aff : 0;
  if (out_trace) *out_trace = tr;
  return tr.accepted;
}

// 1: a strip was applied and the click-through style was not put back, whatever the system said to the capture state.
static inline int mb_win_capture_style_lost(const MbWinCaptureAffinityTrace *t) {
  return (t->stripped_bits != 0 && !t->restore_ok) ? 1 : 0;
}

// 1 only when the system holds the asked capture state and nothing was left behind.
static inline int mb_win_capture_complete(const MbWinCaptureAffinityTrace *t) {
  return (t->accepted && !mb_win_capture_style_lost(t)) ? 1 : 0;
}

#endif
