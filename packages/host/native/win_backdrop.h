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

#ifndef MB_DWMWA_VISIBLE_FRAME_BORDER_THICKNESS
#define MB_DWMWA_VISIBLE_FRAME_BORDER_THICKNESS 37
#endif

// With the native caption removed, the topmost client pixels still belong to the visible frame.
static inline int mb_win_inset_top_border_px(int inset, int full_screen, int zoomed, int clear, int embedded,
                                             int composed, uint32_t dwm_border_px, int dwm_ok) {
  if (!inset || full_screen || zoomed || clear || embedded || !composed || !dwm_ok) return 0;
  return dwm_border_px <= 16u ? (int)dwm_border_px : 0;
}

#ifndef MB_DWMWA_SYSTEMBACKDROP_TYPE
#define MB_DWMWA_SYSTEMBACKDROP_TYPE 38
#endif
#define MB_DWMWA_USE_HOSTBACKDROPBRUSH 17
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

#define MB_WIN11_FIRST_BUILD 22000u

// A spec's corner radius as the host keeps it: negative, NaN or infinite counts as 0 (square).
static inline double mb_win_corner_radius_norm(double r) {
  if (!(r > 0.0) || r - r != 0.0) return 0.0;
  return r;
}

// Whether a window opened as `panel` / `borderless` with corner radius `r` (points) asks to be rounded.
static inline int mb_win_rounded_frameless(int panel, int borderless, double r) {
  return (panel || borderless) && mb_win_corner_radius_norm(r) > 0.0;
}

// A clipped visual must have transparent corners even on systems without the DWM system backdrop.
static inline uint32_t mb_win_toplevel_ex_style_rounded(int panel, int borderless, int clear, int backdrop_supported,
                                                       double corner_radius) {
  uint32_t ex = mb_win_toplevel_ex_style(panel, clear, backdrop_supported);
  if (mb_win_rounded_frameless(panel, borderless, corner_radius)) ex |= MB_WIN_EX_NOREDIRECTIONBITMAP;
  return ex;
}

// Whether a top-level HWND created with `no_redir` (WS_EX_NOREDIRECTIONBITMAP) should opt into
// DWMWA_USE_HOSTBACKDROPBRUSH before DirectComposition target creation so clipped lower-target
// HostBackdropBrush backdrops (rounded panels or clear top-level windows using set_window_backdrop_rect)
// can attach without requiring an outer window cornerRadius.
static inline int mb_win_wants_host_brush(int panel, int borderless, int clear, int no_redir,
                                          int backdrop_supported, double corner_radius) {
  if (!backdrop_supported || !no_redir) return 0;
  return clear || mb_win_rounded_frameless(panel, borderless, corner_radius);
}

// 0: none, 1: the existing window-wide DWM material, 2: a clipped host backdrop on the lower target.
static inline int mb_win_backdrop_mode(int clear, int frameless, double corner_radius, int composed,
                                       int dwm_backdrop_supported) {
  if (!composed || !dwm_backdrop_supported) return 0;
  if (frameless && mb_win_corner_radius_norm(corner_radius) > 0.0) return 2;
  return clear ? 0 : 1;
}

// Classifies a clipped HostBackdropBrush rectangle request (x, y, w, h) in logical points:
//  1: valid non-empty rect (all finite, w > 0 && h > 0) -> attach/update
//  0: explicit clear (all finite, w <= 0 || h <= 0) -> clear and return true
// -1: invalid (any non-finite coordinate or dimension) -> reject without modifying an active rect and return false
static inline int mb_win_backdrop_rect_kind(double x, double y, double w, double h) {
  if (x - x != 0.0 || y - y != 0.0 || w - w != 0.0 || h - h != 0.0) return -1;
  return (w > 0.0 && h > 0.0) ? 1 : 0;
}

// Whether a clipped HostBackdropBrush rectangle (x, y, w, h) in logical points is finite and non-empty.
static inline int mb_win_backdrop_rect_valid(double x, double y, double w, double h) {
  return mb_win_backdrop_rect_kind(x, y, w, h) > 0;
}

// Whether scaled single-precision pixel geometry stays finite and non-empty (prevents double->float overflow).
static inline int mb_win_backdrop_rect_scaled_valid(double x, double y, double w, double h, double radius,
                                                    double scale) {
  if (!(scale > 0.0) || scale - scale != 0.0) return 0;
  float sx = (float)(x * scale);
  float sy = (float)(y * scale);
  float sw = (float)(w * scale);
  float sh = (float)(h * scale);
  float sr = (float)(mb_win_corner_radius_norm(radius) * scale);
  if (sx - sx != 0.0f || sy - sy != 0.0f || sw - sw != 0.0f || sh - sh != 0.0f || sr - sr != 0.0f) return 0;
  return sw > 0.0f && sh > 0.0f;
}

// Whether a clear composed surface (an embedded child HWND with a top-level host root opted into
// DWMWA_USE_HOSTBACKDROPBRUSH, or a standalone clear window opted into DWMWA_USE_HOSTBACKDROPBRUSH)
// may attach a clipped lower-target HostBackdropBrush rectangle.
static inline int mb_win_backdrop_rect_allowed(int is_embedded_child, int is_embedded_texture, int clear, int composed,
                                               int panel_supported, int host_brush_enabled, int has_root) {
  if (is_embedded_texture || !clear || !composed || !panel_supported || !host_brush_enabled) return 0;
  if (is_embedded_child && !has_root) return 0;
  return 1;
}

// Action for an active clipped backdrop rectangle given current eligibility, effective visibility,
// root iconic/suspend state, and client dimensions:
//  1: attach or update the lower target now
//  0: release the lower target while keeping the request (hidden, ancestor-hidden, minimized, suspended, or empty)
// -1: release the lower target (request off or ineligible/unsupported)
static inline int mb_win_backdrop_rect_action(int rect_on, int allowed, int visible, int iconic, int suspended,
                                              int client_w, int client_h) {
  if (!rect_on || !allowed) return -1;
  if (!visible || iconic || suspended || client_w <= 0 || client_h <= 0) return 0;
  return 1;
}

// Whether hiding, minimizing, or suspending a window with an active clipped backdrop rect should release
// its lower HostBackdropBrush target. keepWarm panels retain their lower target across ordinary hides
// while not iconic or suspended so hotkey reopens stay instant; minimize and suspend still release it.
static inline int mb_win_backdrop_rect_should_release_on_hide(int rect_on, int backdrop_host, int backdrop,
                                                              int keep_warm, int iconic, int suspended) {
  if (!rect_on || !backdrop_host || backdrop) return 0;
  if (keep_warm && !iconic && !suspended) return 0;
  return 1;
}

// What a window's material does once its surface's composition, the system's settings or the device changed.
// want: the kind the app last set and the host took (0: none); active: the kind on the window now; available: whether
// it can show one now. -1 takes it off and keeps want, 1 puts want back, 0 leaves it as it is.
static inline int mb_win_backdrop_resync(int want, int active, int available) {
  if (active && !available) return -1;
  if (!active && want > 0 && available) return 1;
  return 0;
}

static inline double mb_win_corner_reported(int build, int frameless, int zoomed, int full_screen,
                                            double corner_radius, int composed) {
  if (zoomed || full_screen) return 0.0;
  if (!frameless) return build >= (int)MB_WIN11_FIRST_BUILD ? 8.0 : 0.0;
  return composed ? mb_win_corner_radius_norm(corner_radius) : 0.0;
}

// Uniform MARGINS value passed to DwmExtendFrameIntoClientArea when applying or clearing a backdrop.
// Windows with WS_EX_NOREDIRECTIONBITMAP always use 0 (never -1) so DWM keeps the inset top frame empty
// and does not paint ghost caption buttons behind translucent title bars.
static inline int mb_win_backdrop_frame_margin(int no_redir, int active) {
  if (no_redir) return 0;
  return active ? -1 : 0;
}

// Whether a top-level window passes the pointer through (`mb_win_ignores_mouse_ex_style`'s `ignores`). Said to
// (`explicit_ignores`), or out of sight yet where Win32's WindowFromPoint still finds it: cloaked by DWM till its
// frame is on the screen (`held`: DWMWA_CLOAK hides only what is composed, IsWindowVisible stays TRUE), `closing`
// (cloaked, its WM_CLOSE to come) or hidden by the app; none of these taken back by a press held or the pointer inside
// a click region. Otherwise its click regions decide (`hit_rect_mode`, as hit_rects.h mb_hit_rects_effective_ignores):
// a press or drag under way keeps it, else the pointer inside one.
static inline int mb_win_effective_ignores(int explicit_ignores, int held, int closing, int hidden_by_app,
                                           int hit_rect_mode, int cursor_inside, int drag_active) {
  if (explicit_ignores || held || closing || hidden_by_app) return 1;
  if (!hit_rect_mode) return 0;
  if (drag_active) return 0;
  return cursor_inside ? 0 : 1;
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
