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
#define MB_WIN_EX_TOOLWINDOW 0x00000080u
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

#endif
