#ifndef INVAR_WIN_OVERLAY_H
#define INVAR_WIN_OVERLAY_H

#include <stdint.h>
#include <windows.h>

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011u
#endif

// Framework-owned fullscreen overlay window contract on Windows:
// - WS_POPUP with TOOLWINDOW | NOREDIRECTIONBITMAP | LAYERED | TRANSPARENT | NOACTIVATE
//   (no taskbar button, no Alt-Tab entry, click-through, non-activating, DComp transparent).
// - Rectangle taken directly from MonitorFromWindow(coverOf)'s rcMonitor in physical pixels
//   (never converted through logical points or window 0's DPI).
// - WDA_EXCLUDEFROMCAPTURE requires Windows 10 2004 (build 19041) or newer.

static inline DWORD mb_win_overlay_style(void) {
  return WS_POPUP;
}

static inline DWORD mb_win_overlay_ex_style(void) {
  return WS_EX_TOOLWINDOW | WS_EX_NOREDIRECTIONBITMAP | WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE;
}

static inline int mb_win_overlay_build_supported(uint32_t major, uint32_t build) {
  return major > 10u || (major == 10u && build >= 19041u);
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

#endif
