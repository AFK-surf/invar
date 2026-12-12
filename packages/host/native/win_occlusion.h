#ifndef MB_WIN_OCCLUSION_H
#define MB_WIN_OCCLUSION_H

// Windows top-level Z-order full-occlusion geometry and probe helpers.
// Pure C geometry core (zero Win32 header dependencies) with an opt-in Win32 probe
// enabled when MB_WIN_OCCLUSION_WIN32 is defined after <windows.h> and <dwmapi.h>.
// All ambiguous or overflow cases fail open (return 0 = not occluded) so a visible
// window is never frozen.

#ifndef MB_WIN_OCC_MAX_REM
#define MB_WIN_OCC_MAX_REM 64
#endif

#ifndef MB_WIN_OCC_MAX_WALK
#define MB_WIN_OCC_MAX_WALK 256
#endif

#ifndef MB_WIN_OCC_CORNER_INSET
#define MB_WIN_OCC_CORNER_INSET 12
#endif

typedef struct {
  int left;
  int top;
  int right;
  int bottom;
} MbWinRect;

typedef struct {
  MbWinRect rects[MB_WIN_OCC_MAX_REM];
  int count;
  int valid;
  int overflowed;
} MbWinOccState;

static inline int mb_win_rect_empty(MbWinRect r) {
  return (r.right <= r.left || r.bottom <= r.top) ? 1 : 0;
}

static inline MbWinRect mb_win_rect_intersect(MbWinRect a, MbWinRect b) {
  MbWinRect res;
  res.left = (a.left > b.left) ? a.left : b.left;
  res.top = (a.top > b.top) ? a.top : b.top;
  res.right = (a.right < b.right) ? a.right : b.right;
  res.bottom = (a.bottom < b.bottom) ? a.bottom : b.bottom;
  if (mb_win_rect_empty(res)) {
    res.left = 0;
    res.top = 0;
    res.right = 0;
    res.bottom = 0;
  }
  return res;
}

// Inset non-maximized covering windows by `corner_inset` px on each side so rounded
// window corners (e.g. 8-16 px on Windows 11) never cause a false full-occlusion
// verdict when a corner gap remains visible. Maximized windows are not inset.
static inline MbWinRect mb_win_cover_inset_rect(MbWinRect cover, int is_zoomed, int corner_inset) {
  if (mb_win_rect_empty(cover)) {
    MbWinRect empty = {0, 0, 0, 0};
    return empty;
  }
  if (is_zoomed || corner_inset <= 0) return cover;
  long long w = (long long)cover.right - (long long)cover.left;
  long long h = (long long)cover.bottom - (long long)cover.top;
  long long twice = 2LL * (long long)corner_inset;
  if (w <= twice || h <= twice) {
    MbWinRect empty = {0, 0, 0, 0};
    return empty;
  }
  cover.left += corner_inset;
  cover.top += corner_inset;
  cover.right -= corner_inset;
  cover.bottom -= corner_inset;
  return cover;
}

static inline void mb_win_occ_init(MbWinOccState *st, MbWinRect target) {
  if (!st) return;
  st->count = 0;
  st->valid = 0;
  st->overflowed = 0;
  if (mb_win_rect_empty(target)) return;
  st->rects[0] = target;
  st->count = 1;
  st->valid = 1;
}

static inline int mb_win_occ_is_covered(const MbWinOccState *st) {
  if (!st || !st->valid || st->overflowed) return 0;
  return (st->count == 0) ? 1 : 0;
}

static inline void mb_win_occ_subtract(MbWinOccState *st, MbWinRect cover) {
  if (!st || !st->valid || st->overflowed || st->count <= 0) return;
  if (mb_win_rect_empty(cover)) return;
  MbWinRect next_rects[MB_WIN_OCC_MAX_REM];
  int next_count = 0;
  for (int i = 0; i < st->count; i++) {
    MbWinRect r = st->rects[i];
    MbWinRect ix = mb_win_rect_intersect(r, cover);
    if (mb_win_rect_empty(ix)) {
      if (next_count >= MB_WIN_OCC_MAX_REM) {
        st->overflowed = 1;
        return;
      }
      next_rects[next_count++] = r;
      continue;
    }
    if (ix.top > r.top) {
      if (next_count >= MB_WIN_OCC_MAX_REM) {
        st->overflowed = 1;
        return;
      }
      MbWinRect band = {r.left, r.top, r.right, ix.top};
      next_rects[next_count++] = band;
    }
    if (ix.bottom < r.bottom) {
      if (next_count >= MB_WIN_OCC_MAX_REM) {
        st->overflowed = 1;
        return;
      }
      MbWinRect band = {r.left, ix.bottom, r.right, r.bottom};
      next_rects[next_count++] = band;
    }
    if (ix.left > r.left) {
      if (next_count >= MB_WIN_OCC_MAX_REM) {
        st->overflowed = 1;
        return;
      }
      MbWinRect band = {r.left, ix.top, ix.left, ix.bottom};
      next_rects[next_count++] = band;
    }
    if (ix.right < r.right) {
      if (next_count >= MB_WIN_OCC_MAX_REM) {
        st->overflowed = 1;
        return;
      }
      MbWinRect band = {ix.right, ix.top, r.right, ix.bottom};
      next_rects[next_count++] = band;
    }
  }
  for (int i = 0; i < next_count; i++) st->rects[i] = next_rects[i];
  st->count = next_count;
}

static inline int mb_win_rect_fully_covered(MbWinRect target, const MbWinRect *covers, int cover_count) {
  if (mb_win_rect_empty(target) || !covers || cover_count <= 0) return 0;
  MbWinOccState st;
  mb_win_occ_init(&st, target);
  for (int i = 0; i < cover_count; i++) {
    mb_win_occ_subtract(&st, covers[i]);
    if (st.overflowed) return 0;
    if (mb_win_occ_is_covered(&st)) return 1;
  }
  return mb_win_occ_is_covered(&st);
}

#endif /* MB_WIN_OCCLUSION_H */

#if defined(_WIN32) && defined(MB_WIN_OCCLUSION_WIN32) && !defined(MB_WIN_OCCLUSION_WIN32_IMPL)
#define MB_WIN_OCCLUSION_WIN32_IMPL

#ifndef DWMWA_EXTENDED_FRAME_BOUNDS
#define DWMWA_EXTENDED_FRAME_BOUNDS 9
#endif
#ifndef DWMWA_CLOAKED
#define DWMWA_CLOAKED 14
#endif

// Probe whether top-level `hwnd`'s visible on-screen client area is 100% covered by
// opaque, non-cloaked, non-complex-region windows above it in Z-order, skipping any
// HWNDs listed in `skip_hwnds[0..skip_count-1]` (e.g. transparent/backdrop in-process
// overlay windows). Always fails open (returns 0) on foreground/hidden/minimized windows,
// empty client or off-monitor intersections, walk limit overflow, or remainder split overflow.
static inline int mb_win_probe_hwnd_occluded_ex(HWND hwnd, const HWND *skip_hwnds, int skip_count) {
  if (!hwnd || !IsWindowVisible(hwnd) || IsIconic(hwnd)) return 0;
  if (GetForegroundWindow() == hwnd) return 0;

  RECT cr;
  if (!GetClientRect(hwnd, &cr)) return 0;
  if (cr.right <= cr.left || cr.bottom <= cr.top) return 0;
  POINT tl = {cr.left, cr.top};
  POINT br = {cr.right, cr.bottom};
  if (!ClientToScreen(hwnd, &tl) || !ClientToScreen(hwnd, &br)) return 0;

  MbWinRect target = {(int)tl.x, (int)tl.y, (int)br.x, (int)br.y};
  if (mb_win_rect_empty(target)) return 0;

  // Clip against the monitor rect (or virtual screen when spanning multiple monitors)
  // so partially off-screen windows can still be detected when their visible portion
  // is fully covered, without falsely clipping away a second monitor's visible half.
  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  if (mon) {
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
      MbWinRect mon_rc = {(int)mi.rcMonitor.left, (int)mi.rcMonitor.top,
                          (int)mi.rcMonitor.right, (int)mi.rcMonitor.bottom};
      int mon_count = GetSystemMetrics(SM_CMONITORS);
      if (mon_count <= 1) {
        target = mb_win_rect_intersect(target, mon_rc);
      } else {
        int vx = GetSystemMetrics(SM_XVIRTUALSCREEN);
        int vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
        int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
        int vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
        if (vw > 0 && vh > 0) {
          MbWinRect vscreen = {vx, vy, vx + vw, vy + vh};
          target = mb_win_rect_intersect(target, vscreen);
        } else {
          target = mb_win_rect_intersect(target, mon_rc);
        }
      }
    }
  }
  if (mb_win_rect_empty(target)) return 0;

  MbWinOccState st;
  mb_win_occ_init(&st, target);

  int steps = 0;
  for (HWND prev = GetWindow(hwnd, GW_HWNDPREV); prev != NULL; prev = GetWindow(prev, GW_HWNDPREV)) {
    if (++steps > MB_WIN_OCC_MAX_WALK) return 0;
    if (skip_hwnds && skip_count > 0) {
      int skipped = 0;
      for (int s = 0; s < skip_count; s++) {
        if (skip_hwnds[s] == prev) {
          skipped = 1;
          break;
        }
      }
      if (skipped) continue;
    }
    if (!IsWindowVisible(prev) || IsIconic(prev)) continue;

    DWORD cloaked = 0;
    if (SUCCEEDED(DwmGetWindowAttribute(prev, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0) {
      continue;
    }

    LONG_PTR ex = GetWindowLongPtrW(prev, GWL_EXSTYLE);
    if ((ex & WS_EX_TRANSPARENT) != 0) continue;
    if ((ex & WS_EX_LAYERED) != 0) {
      BYTE alpha = 0;
      DWORD flags = 0;
      if (!GetLayeredWindowAttributes(prev, NULL, &alpha, &flags)) continue;
      if ((flags & LWA_COLORKEY) != 0) continue;
      if ((flags & LWA_ALPHA) == 0 || alpha != 255) continue;
    }

    RECT rgn_rc;
    int rgn_type = GetWindowRgnBox(prev, &rgn_rc);
    if (rgn_type == COMPLEXREGION || rgn_type == NULLREGION) continue;

    RECT wr;
    if (FAILED(DwmGetWindowAttribute(prev, DWMWA_EXTENDED_FRAME_BOUNDS, &wr, sizeof(wr)))) {
      if (!GetWindowRect(prev, &wr)) continue;
    }
    MbWinRect cover = {(int)wr.left, (int)wr.top, (int)wr.right, (int)wr.bottom};
    if (rgn_type == SIMPLEREGION) {
      RECT base_wr;
      if (!GetWindowRect(prev, &base_wr)) continue;
      MbWinRect rgn_screen = {
          (int)(base_wr.left + rgn_rc.left),
          (int)(base_wr.top + rgn_rc.top),
          (int)(base_wr.left + rgn_rc.right),
          (int)(base_wr.top + rgn_rc.bottom),
      };
      cover = mb_win_rect_intersect(cover, rgn_screen);
    }

    cover = mb_win_cover_inset_rect(cover, IsZoomed(prev) != 0, MB_WIN_OCC_CORNER_INSET);
    mb_win_occ_subtract(&st, cover);
    if (st.overflowed) return 0;
    if (mb_win_occ_is_covered(&st)) return 1;
  }

  return 0;
}

static inline int mb_win_probe_hwnd_occluded(HWND hwnd) {
  return mb_win_probe_hwnd_occluded_ex(hwnd, NULL, 0);
}

#endif /* _WIN32 && MB_WIN_OCCLUSION_WIN32 && !MB_WIN_OCCLUSION_WIN32_IMPL */
