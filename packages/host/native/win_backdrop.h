#ifndef MB_WIN_BACKDROP_H
#define MB_WIN_BACKDROP_H

#include <stdint.h>

// Windows 11 22H2+ (build 22621+) DWM system backdrop policy shared by win_app.c and host unit tests.
//
// Invar renders top-level windows via DirectComposition (CreateTargetForHwnd + CreateSwapChainForComposition).
// On a GDI-redirected HWND (dwExStyle == 0), enabling DWMWA_SYSTEMBACKDROP_TYPE required
// DwmExtendFrameIntoClientArea({-1, -1, -1, -1}) to punch through the opaque GDI redirection bitmap.
// On an inset window (WS_OVERLAPPEDWINDOW + WM_NCCALCSIZE removing the top non-client height), extending
// the top frame margin to -1 causes DWM to paint native minimize/maximize/close caption buttons into the
// extended glass layer behind a translucent custom title bar.
//
// Creating top-level windows on Windows 11 22H2+ (when DirectComposition is enabled) with
// WS_EX_NOREDIRECTIONBITMAP removes the GDI redirection surface so DWMWA_SYSTEMBACKDROP_TYPE composites
// directly behind the premultiplied DirectComposition visual tree with {0, 0, 0, 0} DWM margins — keeping
// the inset top non-client frame empty (no ghost caption buttons) while preserving WS_OVERLAPPEDWINDOW
// rounded corners, drop shadow, Aero Snap, taskbar-respecting maximize, Alt+Space, and HTMAXBUTTON
// Snap Layouts.

#ifndef MB_DWMWA_SYSTEMBACKDROP_TYPE
#define MB_DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#define MB_DWMSBT_NONE 1u
#define MB_DWMSBT_MAINWINDOW 2u
#define MB_DWMSBT_TRANSIENTWINDOW 3u
#define MB_DWMSBT_TABBEDWINDOW 4u

#define MB_WIN_EX_TOPMOST 0x00000008u
#define MB_WIN_EX_TRANSPARENT 0x00000020u
#define MB_WIN_EX_TOOLWINDOW 0x00000080u
#define MB_WIN_EX_LAYERED 0x00080000u
#define MB_WIN_EX_NOREDIRECTIONBITMAP 0x00200000u

static inline int mb_win_backdrop_build_supported(uint32_t major, uint32_t build, int dcomp_disabled) {
  if (dcomp_disabled) return 0;
  return (major > 10u || (major == 10u && build >= 22621u)) ? 1 : 0;
}

static inline uint32_t mb_win_backdrop_dwm_type(int kind) {
  if (kind <= 0 || kind > 5) return MB_DWMSBT_NONE;
  if (kind == 3) return MB_DWMSBT_MAINWINDOW;
  if (kind == 4) return MB_DWMSBT_TABBEDWINDOW;
  return MB_DWMSBT_TRANSIENTWINDOW;
}

// Extended window style for top-level windows created in win_app.c (main window: panel=0, clear=0;
// secondary windows: panel/clear per WindowSpec). Embedded WS_CHILD windows never use this helper.
static inline uint32_t mb_win_toplevel_ex_style(int panel, int clear, int backdrop_supported) {
  if (panel) {
    return MB_WIN_EX_TOOLWINDOW | MB_WIN_EX_TOPMOST | (clear ? MB_WIN_EX_NOREDIRECTIONBITMAP : 0u);
  }
  if (clear) {
    return MB_WIN_EX_NOREDIRECTIONBITMAP | MB_WIN_EX_TOOLWINDOW;
  }
  return backdrop_supported ? MB_WIN_EX_NOREDIRECTIONBITMAP : 0u;
}

// Uniform MARGINS value passed to DwmExtendFrameIntoClientArea when applying or clearing a backdrop.
// Windows with WS_EX_NOREDIRECTIONBITMAP always use 0 (never -1) so DWM keeps the inset top frame empty
// and does not paint ghost caption buttons behind translucent title bars.
static inline int mb_win_backdrop_frame_margin(int no_redir, int active) {
  if (no_redir) return 0;
  return active ? -1 : 0;
}

// Computes updated WS_EX_LAYERED / WS_EX_TRANSPARENT bits when toggling Win32 click-through
// (`ignoresMouseEvents`) on a top-level window. Cross-process click-through requires BOTH
// WS_EX_LAYERED and WS_EX_TRANSPARENT; when WS_EX_LAYERED is added here on a GDI-redirected
// window (`!no_redir`), `*need_lwa` is set to 1 so the caller invokes
// `SetLayeredWindowAttributes(h, 0, 255, LWA_ALPHA)` (otherwise a GDI-redirected layered window
// renders invisible). Any pre-existing WS_EX_LAYERED bit not owned by this helper is preserved
// when click-through is turned off.
static inline uint32_t mb_win_ignores_mouse_ex_style(
    uint32_t cur_ex, int ignores, int *layered_by_ignores, int no_redir, int *need_lwa) {
  int owned = layered_by_ignores ? *layered_by_ignores : 0;
  int lwa = 0;
  uint32_t next = cur_ex;
  if (ignores) {
    if ((next & MB_WIN_EX_LAYERED) == 0u) {
      next |= MB_WIN_EX_LAYERED;
      owned = 1;
      if (!no_redir) lwa = 1;
    }
    next |= MB_WIN_EX_TRANSPARENT;
  } else {
    next &= ~MB_WIN_EX_TRANSPARENT;
    if (owned) {
      next &= ~MB_WIN_EX_LAYERED;
      owned = 0;
    }
  }
  if (layered_by_ignores) *layered_by_ignores = owned;
  if (need_lwa) *need_lwa = lwa;
  return next;
}

#endif
