// Primary-window placement capture and restoration on Windows.
// Included by win_life.h and tested directly by win_place_test.c.
#ifndef MB_WIN_PLACE_H
#define MB_WIN_PLACE_H
#include <limits.h>
#include <windows.h>

static inline void mb_win_place_rect_to_workspace(const RECT *screen_r, const RECT *mon_rect,
                                                  const RECT *work_rect, RECT *out) {
  LONG dx = work_rect->left - mon_rect->left;
  LONG dy = work_rect->top - mon_rect->top;
  out->left = screen_r->left - dx;
  out->top = screen_r->top - dy;
  out->right = screen_r->right - dx;
  out->bottom = screen_r->bottom - dy;
}

static inline void mb_win_place_rect_to_screen(const RECT *work_r, const RECT *mon_rect,
                                               const RECT *work_rect, RECT *out) {
  LONG dx = work_rect->left - mon_rect->left;
  LONG dy = work_rect->top - mon_rect->top;
  out->left = work_r->left + dx;
  out->top = work_r->top + dy;
  out->right = work_r->right + dx;
  out->bottom = work_r->bottom + dy;
}

// Capture the window's placement for persistence.
// Returns 0 when the window is hidden (e.g. already put away to the tray) so a later quit does not
// overwrite a previously captured visible/maximized placement with SW_HIDE.
// For normal (non-minimized, non-maximized, non-fullscreen) windows, uses GetWindowRect converted to
// workspace coordinates so Aero Snap / Win+Arrow bounds and target monitor are preserved instead of
// GetWindowPlacement's stale pre-snap rcNormalPosition.
static inline int mb_win_place_capture(HWND h, int full_screen, const WINDOWPLACEMENT *saved_place,
                                       WINDOWPLACEMENT *out) {
  if (!h || !out || !IsWindowVisible(h)) return 0;
  if (full_screen && saved_place && saved_place->length == sizeof *saved_place) {
    *out = *saved_place;
    return 1;
  }
  WINDOWPLACEMENT p = {sizeof p};
  if (!GetWindowPlacement(h, &p)) return 0;
  if (!IsIconic(h) && !IsZoomed(h)) {
    RECT wr;
    if (GetWindowRect(h, &wr)) {
      HMONITOR mon = MonitorFromRect(&wr, MONITOR_DEFAULTTONEAREST);
      MONITORINFO mi = {sizeof mi};
      if (mon && GetMonitorInfoW(mon, &mi))
        mb_win_place_rect_to_workspace(&wr, &mi.rcMonitor, &mi.rcWork, &p.rcNormalPosition);
      else
        p.rcNormalPosition = wr;
    }
  }
  *out = p;
  return 1;
}

static inline int mb_win_place_rect_to_screen_checked(const RECT *work_r, const RECT *mon_rect,
                                                      const RECT *work_rect, RECT *out) {
  LONGLONG dx = (LONGLONG)work_rect->left - (LONGLONG)mon_rect->left;
  LONGLONG dy = (LONGLONG)work_rect->top - (LONGLONG)mon_rect->top;
  LONGLONG l = (LONGLONG)work_r->left + dx;
  LONGLONG t = (LONGLONG)work_r->top + dy;
  LONGLONG r = (LONGLONG)work_r->right + dx;
  LONGLONG b = (LONGLONG)work_r->bottom + dy;
  if (l < LONG_MIN || l > LONG_MAX || t < LONG_MIN || t > LONG_MAX ||
      r < LONG_MIN || r > LONG_MAX || b < LONG_MIN || b > LONG_MAX)
    return 0;
  out->left = (LONG)l;
  out->top = (LONG)t;
  out->right = (LONG)r;
  out->bottom = (LONG)b;
  return 1;
}

static inline int mb_win_place_valid_on_screen(const WINDOWPLACEMENT *saved) {
  if (!saved || saved->length != sizeof *saved) return 0;
  const RECT *r = &saved->rcNormalPosition;
  LONGLONG w = (LONGLONG)r->right - (LONGLONG)r->left;
  LONGLONG h = (LONGLONG)r->bottom - (LONGLONG)r->top;
  if (w < 100 || h < 100 || w > LONG_MAX || h > LONG_MAX) return 0;
  RECT screen_r = *r;
  HMONITOR mon = MonitorFromRect(r, MONITOR_DEFAULTTONEAREST);
  if (mon) {
    MONITORINFO mi = {sizeof mi};
    if (GetMonitorInfoW(mon, &mi)) {
      if (!mb_win_place_rect_to_screen_checked(r, &mi.rcMonitor, &mi.rcWork, &screen_r)) return 0;
    }
  }
  return MonitorFromRect(&screen_r, MONITOR_DEFAULTTONULL) != NULL;
}

// Apply a saved placement to a still-hidden window and return the ShowWindow command to reveal it.
static inline int mb_win_place_restore(HWND h, const WINDOWPLACEMENT *saved) {
  if (!h || !mb_win_place_valid_on_screen(saved)) return SW_SHOW;
  WINDOWPLACEMENT p = *saved;
  // (left minimized: opened as it was before, maximized where it was)
  int max = p.showCmd == SW_SHOWMAXIMIZED ||
            (p.showCmd == SW_SHOWMINIMIZED && (p.flags & WPF_RESTORETOMAXIMIZED));
  p.showCmd = SW_HIDE;
  p.flags = 0;
  SetWindowPlacement(h, &p);
  // (again: the first may have moved it onto a screen of another scale, whose WM_DPICHANGED sized it by that scale)
  SetWindowPlacement(h, &p);
  return max ? SW_SHOWMAXIMIZED : SW_SHOW;
}
#endif
