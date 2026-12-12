// Declarative per-region mouse hit-testing (window_set_hit_rects): pure C logic shared across
// macOS, Windows, Linux hosts and native unit tests (zero OS headers).
//
// Semantics:
// - Empty array (count <= 0 or rects == NULL): disables region mode (active = 0) and restores
//   full-window hit-testing (still subject to explicit window_set_ignores_mouse).
// - Non-empty array (count > 0 && rects != NULL): enables region mode (active = 1), keeping only
//   finite rectangles with w > 0 && h > 0. If all rectangles are filtered out, active stays 1 with
//   n == 0 so no point hits (entire window passes clicks through unless drag_active).
// - Hit test: half-open [x, x + w) x [y, y + h) in logical points relative to window content
//   top-left (0, 0).
// - Rounded corners (mb_hit_region_takes): a window rounded by the host has the outside of its corners pass
//   clicks through as if a region left them out, with or without click regions (intersected with them).
// - Effective click-through priority:
//     1. explicit_ignores != 0  -> 1 (explicit window_set_ignores_mouse(wid, true) always wins)
//     2. !hit_rect_mode         -> 0 (full window clickable)
//     3. drag_active != 0       -> 0 (active mouse drag/press keeps window clickable)
//     4. otherwise              -> cursor_inside ? 0 : 1
#ifndef MB_HIT_RECTS_H
#define MB_HIT_RECTS_H

#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct MbHitRects {
  double *rects;  // packed [x, y, w, h] * n (length 4 * n)
  int n;
  int cap;
  int active;
} MbHitRects;

static inline void mb_hit_rects_free(MbHitRects *hr) {
  if (!hr) return;
  free(hr->rects);
  hr->rects = NULL;
  hr->n = 0;
  hr->cap = 0;
  hr->active = 0;
}

static inline int mb_hit_rects_is_valid_rect(double x, double y, double w, double h) {
  return isfinite(x) && isfinite(y) && isfinite(w) && isfinite(h) && w > 0.0 && h > 0.0 &&
         isfinite(x + w) && isfinite(y + h);
}

// Updates `hr` from `count` packed (x, y, w, h) tuples.
// Returns 1 on success, 0 on allocation failure (preserving prior state on OOM).
static inline int mb_hit_rects_set(MbHitRects *hr, const double *rects, int count) {
  if (!hr) return 0;
  if (count <= 0 || !rects) {
    mb_hit_rects_free(hr);
    return 1;
  }
  if (count > INT_MAX / 4) return 0;
  int valid = 0;
  for (int i = 0; i < count; i++) {
    const double *r = rects + (size_t)i * 4;
    if (mb_hit_rects_is_valid_rect(r[0], r[1], r[2], r[3])) valid++;
  }
  if (valid == 0) {
    free(hr->rects);
    hr->rects = NULL;
    hr->n = 0;
    hr->cap = 0;
    hr->active = 1;
    return 1;
  }
  double *buf = hr->rects;
  if (valid > hr->cap) {
    buf = (double *)malloc((size_t)valid * 4 * sizeof(double));
    if (!buf) return 0;
    free(hr->rects);
    hr->rects = buf;
    hr->cap = valid;
  }
  int out = 0;
  for (int i = 0; i < count; i++) {
    const double *r = rects + (size_t)i * 4;
    if (mb_hit_rects_is_valid_rect(r[0], r[1], r[2], r[3])) {
      double *dst = buf + (size_t)out * 4;
      dst[0] = r[0];
      dst[1] = r[1];
      dst[2] = r[2];
      dst[3] = r[3];
      out++;
    }
  }
  hr->n = out;
  hr->active = 1;
  return 1;
}

static inline int mb_hit_rects_contains(const MbHitRects *hr, double px, double py) {
  if (!hr || !isfinite(px) || !isfinite(py)) return 0;
  for (int i = 0; i < hr->n; i++) {
    const double *r = hr->rects + (size_t)i * 4;
    if (px >= r[0] && px < r[0] + r[2] && py >= r[1] && py < r[1] + r[3]) return 1;
  }
  return 0;
}

static inline int mb_hit_rects_effective_ignores(
    int explicit_ignores, int hit_rect_mode, int cursor_inside, int drag_active) {
  if (explicit_ignores) return 1;
  if (!hit_rect_mode) return 0;
  if (drag_active) return 0;
  return cursor_inside ? 0 : 1;
}

// Whether (px, py) (logical points from the window's top left) is inside its w x h client area with corners rounded
// to radius r (taken to at most half the shorter side; r <= 0: the plain rectangle).
static inline int mb_hit_round_rect_contains(double px, double py, double w, double h, double r) {
  if (!isfinite(px) || !isfinite(py) || !(w > 0.0) || !(h > 0.0)) return 0;
  if (px < 0.0 || py < 0.0 || px >= w || py >= h) return 0;
  if (!(r > 0.0) || !isfinite(r)) return 1;
  double half = (w < h ? w : h) * 0.5;
  if (r > half) r = half;
  double cx = px < r ? r : (px > w - r ? w - r : px);
  double cy = py < r ? r : (py > h - r ? h - r : py);
  double dx = px - cx, dy = py - cy;
  return dx * dx + dy * dy <= r * r;
}

// Whether a window with click regions `hr` and rounded corners `corner_r` (0: square) takes a click at (px, py):
// region mode (hr->active) as mb_hit_rects_contains has it, cut further by the rounded corners; with no click
// regions, a point off the window altogether counts as taken (nothing there to pass through, so the window's styles
// stay as they are while the pointer is elsewhere) and only the corners' outside passes clicks through.
// (px, py) is the pixel origin in logical points. Test both shapes at the same pixel centre,
// adding half_px (0.5 divided by the display scale) once per axis.
static inline int mb_hit_region_takes(const MbHitRects *hr, double corner_r, double px, double py, double half_px,
                                      double w, double h) {
  int rects = hr && hr->active;
  double cx = px + half_px, cy = py + half_px;
  if (rects && !mb_hit_rects_contains(hr, cx, cy)) return 0;
  if (!(corner_r > 0.0)) return 1;
  if (!rects && (cx < 0.0 || cy < 0.0 || cx >= w || cy >= h)) return 1;
  return mb_hit_round_rect_contains(cx, cy, w, h, corner_r);
}

// Converts a valid logical-point rect (x, y, w, h) to integer bounds [floor(x), ceil(x+w)) x
// [floor(y), ceil(y+h)) suitable for cairo_rectangle_int_t / GDK input regions.
// Returns 1 if the resulting integer rect is non-empty, 0 otherwise.
static inline int mb_hit_rect_to_int_bounds(
    double x, double y, double w, double h, int *ox, int *oy, int *ow, int *oh) {
  if (!mb_hit_rects_is_valid_rect(x, y, w, h)) return 0;
  const double lo_lim = -1000000.0;
  const double hi_lim = 1000000.0;
  double fx0 = floor(x);
  double fy0 = floor(y);
  double fx1 = ceil(x + w);
  double fy1 = ceil(y + h);
  if (fx0 < lo_lim) fx0 = lo_lim;
  if (fy0 < lo_lim) fy0 = lo_lim;
  if (fx1 > hi_lim) fx1 = hi_lim;
  if (fy1 > hi_lim) fy1 = hi_lim;
  int ix0 = (int)fx0;
  int iy0 = (int)fy0;
  int ix1 = (int)fx1;
  int iy1 = (int)fy1;
  if (ix1 <= ix0 || iy1 <= iy0) return 0;
  if (ox) *ox = ix0;
  if (oy) *oy = iy0;
  if (ow) *ow = ix1 - ix0;
  if (oh) *oh = iy1 - iy0;
  return 1;
}

#endif
