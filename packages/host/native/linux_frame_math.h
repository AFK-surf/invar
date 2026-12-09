#ifndef MB_LINUX_FRAME_MATH_H
#define MB_LINUX_FRAME_MATH_H

#include <math.h>
#include <stdint.h>
#include "display_capture_math.h"

// Convert a global logical-point frame (x, y, w, h) + target monitor logical origin (mon_x, mon_y)
// into output-local logical margins and positive dimensions for zwlr_layer_surface_v1 anchored to
// TOP | LEFT with exclusive_zone = -1. Clamps dimensions to [1, 32767] so set_size never sends 0
// on an unstretched axis (which raises a Wayland protocol error).
static inline void mb_linux_wayland_layer_margins(
    double x, double y, double w, double h, int mon_x, int mon_y,
    int32_t *out_left, int32_t *out_top, uint32_t *out_w, uint32_t *out_h) {
  double lx = isfinite(x) ? x - (double)mon_x : 0.0;
  double ly = isfinite(y) ? y - (double)mon_y : 0.0;
  double lw = (isfinite(w) && w > 0.0) ? w : 1.0;
  double lh = (isfinite(h) && h > 0.0) ? h : 1.0;
  if (lx < -32768.0) lx = -32768.0;
  if (lx > 32767.0) lx = 32767.0;
  if (ly < -32768.0) ly = -32768.0;
  if (ly > 32767.0) ly = 32767.0;
  if (lw < 1.0) lw = 1.0;
  if (lw > 32767.0) lw = 32767.0;
  if (lh < 1.0) lh = 1.0;
  if (lh > 32767.0) lh = 32767.0;
  long rl = lround(lx);
  long rt = lround(ly);
  long rw = lround(lw);
  long rh = lround(lh);
  if (rw < 1) rw = 1;
  if (rh < 1) rh = 1;
  if (out_left) *out_left = (int32_t)rl;
  if (out_top) *out_top = (int32_t)rt;
  if (out_w) *out_w = (uint32_t)rw;
  if (out_h) *out_h = (uint32_t)rh;
}

// Convert a logical-point frame (x, y, w, h) + integer GTK/X11 scale factor (>= 1)
// into X11 server device-pixel coordinates safe for XMoveResizeWindow / XSizeHints.
// Clamps positions to 16-bit signed X11 wire bounds [-32768, 32767] and sizes to [1, 32767]
// so width/height are never 0 (which raises X11 BadValue).
static inline void mb_linux_frame_to_x11_px(
    double x, double y, double w, double h, int scale,
    int *out_x, int *out_y, unsigned int *out_w, unsigned int *out_h) {
  int s = scale >= 1 ? scale : 1;
  double sx = isfinite(x) ? x * (double)s : 0.0;
  double sy = isfinite(y) ? y * (double)s : 0.0;
  double sw = (isfinite(w) && w > 0.0) ? w * (double)s : 1.0;
  double sh = (isfinite(h) && h > 0.0) ? h * (double)s : 1.0;
  if (sx < -32768.0) sx = -32768.0;
  if (sx > 32767.0) sx = 32767.0;
  if (sy < -32768.0) sy = -32768.0;
  if (sy > 32767.0) sy = 32767.0;
  if (sw < 1.0) sw = 1.0;
  if (sw > 32767.0) sw = 32767.0;
  if (sh < 1.0) sh = 1.0;
  if (sh > 32767.0) sh = 32767.0;
  long rx = lround(sx);
  long ry = lround(sy);
  long rw = lround(sw);
  long rh = lround(sh);
  if (rw < 1) rw = 1;
  if (rh < 1) rh = 1;
  if (out_x) *out_x = (int)rx;
  if (out_y) *out_y = (int)ry;
  if (out_w) *out_w = (unsigned int)rw;
  if (out_h) *out_h = (unsigned int)rh;
}

// Pick the monitor index containing (px, py) across `n` monitors whose logical
// geometries are packed as [x0, y0, w0, h0, ...] with optional `scales[i]` (>= 1.0).
// When `prefer_physical != 0` (e.g. X11 XQueryPointer root coordinates, which are always
// physical server pixels), checks physical [x*s, (x+w)*s) x [y*s, (y+h)*s) first so dual
// HiDPI monitors never alias physical coords on monitor 0 into logical coords on monitor 1.
// When `prefer_physical == 0` (e.g. D-Bus SNI Activate(x, y), which may be logical on GNOME
// or physical on Qt/KDE X11), checks half-open logical -> closed outer logical edge ->
// physical HiDPI -> nearest logical monitor.
// Returns -1 only if `n <= 0`, `geom4 == NULL`, or no monitor has positive dimensions.
static inline int mb_linux_pick_monitor_for_point(
    double px, double py, const double *geom4, const double *scales, int n,
    int prefer_physical, double *out_lx, double *out_ly) {
  if (!geom4 || n <= 0) return -1;
  if (!isfinite(px) || !isfinite(py)) {
    for (int i = 0; i < n; i++) {
      if (geom4[i * 4 + 2] > 0.0 && geom4[i * 4 + 3] > 0.0) {
        if (out_lx) *out_lx = 0.0;
        if (out_ly) *out_ly = 0.0;
        return i;
      }
    }
    return -1;
  }
  if (prefer_physical && scales) {
    for (int i = 0; i < n; i++) {
      double s = (isfinite(scales[i]) && scales[i] > 1.0) ? scales[i] : 1.0;
      double x = geom4[i * 4 + 0] * s;
      double y = geom4[i * 4 + 1] * s;
      double w = geom4[i * 4 + 2] * s;
      double h = geom4[i * 4 + 3] * s;
      if (w <= 0.0 || h <= 0.0) continue;
      if (px >= x && px < x + w && py >= y && py < y + h) {
        if (out_lx) *out_lx = px / s;
        if (out_ly) *out_ly = py / s;
        return i;
      }
    }
    for (int i = 0; i < n; i++) {
      double s = (isfinite(scales[i]) && scales[i] > 1.0) ? scales[i] : 1.0;
      double x = geom4[i * 4 + 0] * s;
      double y = geom4[i * 4 + 1] * s;
      double w = geom4[i * 4 + 2] * s;
      double h = geom4[i * 4 + 3] * s;
      if (w <= 0.0 || h <= 0.0) continue;
      if (px >= x && px <= x + w && py >= y && py <= y + h) {
        if (out_lx) *out_lx = px / s;
        if (out_ly) *out_ly = py / s;
        return i;
      }
    }
    // Nearest monitor in physical space.
    int best = -1;
    double best_d2 = 0.0;
    double best_s = 1.0;
    for (int i = 0; i < n; i++) {
      double s = (isfinite(scales[i]) && scales[i] > 1.0) ? scales[i] : 1.0;
      double x = geom4[i * 4 + 0] * s;
      double y = geom4[i * 4 + 1] * s;
      double w = geom4[i * 4 + 2] * s;
      double h = geom4[i * 4 + 3] * s;
      if (w <= 0.0 || h <= 0.0) continue;
      double cx = px < x ? x : (px > x + w ? x + w : px);
      double cy = py < y ? y : (py > y + h ? y + h : py);
      double dx = px - cx, dy = py - cy;
      double d2 = dx * dx + dy * dy;
      if (best < 0 || d2 < best_d2) {
        best = i;
        best_d2 = d2;
        best_s = s;
      }
    }
    if (best >= 0) {
      if (out_lx) *out_lx = px / best_s;
      if (out_ly) *out_ly = py / best_s;
    }
    return best;
  }
  // Pass 1: half-open logical containment.
  for (int i = 0; i < n; i++) {
    double x = geom4[i * 4 + 0];
    double y = geom4[i * 4 + 1];
    double w = geom4[i * 4 + 2];
    double h = geom4[i * 4 + 3];
    if (w <= 0.0 || h <= 0.0) continue;
    if (px >= x && px < x + w && py >= y && py < y + h) {
      if (out_lx) *out_lx = px;
      if (out_ly) *out_ly = py;
      return i;
    }
  }
  // Pass 1b: closed outer logical boundary containment.
  for (int i = 0; i < n; i++) {
    double x = geom4[i * 4 + 0];
    double y = geom4[i * 4 + 1];
    double w = geom4[i * 4 + 2];
    double h = geom4[i * 4 + 3];
    if (w <= 0.0 || h <= 0.0) continue;
    if (px >= x && px <= x + w && py >= y && py <= y + h) {
      if (out_lx) *out_lx = px;
      if (out_ly) *out_ly = py;
      return i;
    }
  }
  // Pass 2: physical X11 HiDPI containment when monitor scale > 1.
  if (scales) {
    for (int i = 0; i < n; i++) {
      double s = scales[i];
      if (!isfinite(s) || s <= 1.0) continue;
      double x = geom4[i * 4 + 0] * s;
      double y = geom4[i * 4 + 1] * s;
      double w = geom4[i * 4 + 2] * s;
      double h = geom4[i * 4 + 3] * s;
      if (w <= 0.0 || h <= 0.0) continue;
      if (px >= x && px <= x + w && py >= y && py <= y + h) {
        if (out_lx) *out_lx = px / s;
        if (out_ly) *out_ly = py / s;
        return i;
      }
    }
  }
  // Pass 3: nearest logical monitor.
  int best = mb_screen_index_for_point(px, py, geom4, n, 0);
  if (best >= 0) {
    if (out_lx) *out_lx = px;
    if (out_ly) *out_ly = py;
  }
  return best;
}

// Choose a valid positive workarea rect when available, otherwise fall back to full monitor geometry.
static inline int mb_linux_select_workarea(const double geom[4], const double work[4], double out[4]) {
  if (!out) return 0;
  if (work && isfinite(work[0]) && isfinite(work[1]) && isfinite(work[2]) && isfinite(work[3]) &&
      work[2] > 0.0 && work[3] > 0.0) {
    out[0] = work[0];
    out[1] = work[1];
    out[2] = work[2];
    out[3] = work[3];
    return 1;
  }
  if (geom && isfinite(geom[0]) && isfinite(geom[1]) && isfinite(geom[2]) && isfinite(geom[3]) &&
      geom[2] > 0.0 && geom[3] > 0.0) {
    out[0] = geom[0];
    out[1] = geom[1];
    out[2] = geom[2];
    out[3] = geom[3];
    return 1;
  }
  return 0;
}

// Resolve the target monitor index and logical anchor (out_lx, out_ly) for a StatusNotifierItem
// Activate(sni_x, sni_y) event:
//   - On X11 (is_x11 != 0): prefer XQueryPointer root physical coords when available (have_x11_ptr != 0),
//     falling back to SNI coords, always using prefer_physical=1 so HiDPI X11 physical coordinates
//     never alias into a secondary monitor's logical bounds or skip scale division.
//   - On Wayland (is_x11 == 0): use SNI logical coords with prefer_physical=0.
static inline int mb_linux_resolve_tray_activate(
    int is_x11, int have_x11_ptr, double ptr_x, double ptr_y, double sni_x, double sni_y,
    const double *geom4, const double *scales, int n, double *out_lx, double *out_ly) {
  if (is_x11) {
    double px = have_x11_ptr ? ptr_x : sni_x;
    double py = have_x11_ptr ? ptr_y : sni_y;
    return mb_linux_pick_monitor_for_point(px, py, geom4, scales, n, 1, out_lx, out_ly);
  }
  return mb_linux_pick_monitor_for_point(sni_x, sni_y, geom4, scales, n, 0, out_lx, out_ly);
}

#ifdef GTK_MAJOR_VERSION
#include <dlfcn.h>
#include <stdlib.h>
#include <string.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/x11/gdkx.h>
#endif

static inline int mb_linux_x11_query_root_pointer(GdkDisplay *disp, double *out_x, double *out_y) {
#ifdef GDK_WINDOWING_X11
  if (!disp || !GDK_IS_X11_DISPLAY(disp)) return 0;
  static int tried = 0;
  static Bool (*fn_query_pointer)(
      Display *, Window, Window *, Window *, int *, int *, int *, int *, unsigned int *) = NULL;
  if (!tried) {
    tried = 1;
    void *h = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!h) h = dlopen("libX11.so", RTLD_LAZY | RTLD_LOCAL);
    if (h) *(void **)&fn_query_pointer = dlsym(h, "XQueryPointer");
  }
  if (!fn_query_pointer) return 0;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *xdisp = gdk_x11_display_get_xdisplay(disp);
  G_GNUC_END_IGNORE_DEPRECATIONS
  if (!xdisp) return 0;
  Window root = DefaultRootWindow(xdisp);
  Window rret = 0, cret = 0;
  int rx = 0, ry = 0, wx = 0, wy = 0;
  unsigned int mask = 0;
  if (!fn_query_pointer(xdisp, root, &rret, &cret, &rx, &ry, &wx, &wy, &mask)) return 0;
  if (out_x) *out_x = (double)rx;
  if (out_y) *out_y = (double)ry;
  return 1;
#else
  (void)disp;
  (void)out_x;
  (void)out_y;
  return 0;
#endif
}

static inline int mb_linux_monitor_rect(GdkMonitor *mon, int work_area, GdkRectangle *out) {
  if (!mon || !out) return 0;
  memset(out, 0, sizeof *out);
  GdkRectangle geom = {0, 0, 0, 0};
  gdk_monitor_get_geometry(mon, &geom);
  double geom4[4] = {(double)geom.x, (double)geom.y, (double)geom.width, (double)geom.height};
  double work4[4] = {0.0, 0.0, 0.0, 0.0};
#ifdef GDK_WINDOWING_X11
  if (work_area && GDK_IS_X11_MONITOR(mon)) {
    GdkRectangle wrect = {0, 0, 0, 0};
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    gdk_x11_monitor_get_workarea(mon, &wrect);
    G_GNUC_END_IGNORE_DEPRECATIONS
    work4[0] = (double)wrect.x;
    work4[1] = (double)wrect.y;
    work4[2] = (double)wrect.width;
    work4[3] = (double)wrect.height;
  }
#else
  (void)work_area;
#endif
  double chosen[4] = {0.0, 0.0, 0.0, 0.0};
  if (!mb_linux_select_workarea(geom4, work_area ? work4 : NULL, chosen)) return 0;
  out->x = (int)lround(chosen[0]);
  out->y = (int)lround(chosen[1]);
  out->width = (int)lround(chosen[2]);
  out->height = (int)lround(chosen[3]);
  return out->width > 0 && out->height > 0;
}

// Returns a newly referenced GdkMonitor* containing (px, py) (or nearest fallback), or NULL.
static inline GdkMonitor *mb_linux_monitor_at_point(
    GdkDisplay *disp, double px, double py, int prefer_physical, double *out_lx, double *out_ly) {
  if (!disp) return NULL;
  GListModel *ms = gdk_display_get_monitors(disp);
  if (!ms) return NULL;
  guint n = g_list_model_get_n_items(ms);
  if (n == 0) return NULL;
  double stack_geom[16 * 4];
  double stack_scales[16];
  double *geoms = n <= 16 ? stack_geom : (double *)malloc((size_t)n * 4 * sizeof(double));
  double *scales = n <= 16 ? stack_scales : (double *)malloc((size_t)n * sizeof(double));
  if (!geoms || !scales) {
    if (geoms && geoms != stack_geom) free(geoms);
    if (scales && scales != stack_scales) free(scales);
    if (out_lx) *out_lx = px;
    if (out_ly) *out_ly = py;
    return GDK_MONITOR(g_list_model_get_item(ms, 0));
  }
  for (guint i = 0; i < n; i++) {
    GdkMonitor *m = GDK_MONITOR(g_list_model_get_item(ms, i));
    GdkRectangle g = {0, 0, 0, 0};
    double s = 1.0;
    if (m) {
      gdk_monitor_get_geometry(m, &g);
      s = gdk_monitor_get_scale(m);
      if (s <= 0.0) s = 1.0;
      g_object_unref(m);
    }
    geoms[i * 4 + 0] = (double)g.x;
    geoms[i * 4 + 1] = (double)g.y;
    geoms[i * 4 + 2] = (double)g.width;
    geoms[i * 4 + 3] = (double)g.height;
    scales[i] = s;
  }
  double lx = px, ly = py;
  int idx = mb_linux_pick_monitor_for_point(px, py, geoms, scales, (int)n, prefer_physical, &lx, &ly);
  if (geoms != stack_geom) free(geoms);
  if (scales != stack_scales) free(scales);
  if (out_lx) *out_lx = lx;
  if (out_ly) *out_ly = ly;
  if (idx < 0 || (guint)idx >= n) idx = 0;
  return GDK_MONITOR(g_list_model_get_item(ms, (guint)idx));
}

// Resolve the monitor and logical anchor for a StatusNotifierItem Activate(sni_x, sni_y) event.
static inline GdkMonitor *mb_linux_tray_monitor_and_point(
    GdkDisplay *disp, double sni_x, double sni_y, double *out_lx, double *out_ly) {
  if (!disp) return NULL;
  int is_x11 = 0;
  int have_ptr = 0;
  double ptr_x = 0.0, ptr_y = 0.0;
#ifdef GDK_WINDOWING_X11
  if (GDK_IS_X11_DISPLAY(disp)) {
    is_x11 = 1;
    have_ptr = mb_linux_x11_query_root_pointer(disp, &ptr_x, &ptr_y);
  }
#endif
  GListModel *ms = gdk_display_get_monitors(disp);
  if (!ms) return NULL;
  guint n = g_list_model_get_n_items(ms);
  if (n == 0) return NULL;
  double stack_geom[16 * 4];
  double stack_scales[16];
  double *geoms = n <= 16 ? stack_geom : (double *)malloc((size_t)n * 4 * sizeof(double));
  double *scales = n <= 16 ? stack_scales : (double *)malloc((size_t)n * sizeof(double));
  if (!geoms || !scales) {
    if (geoms && geoms != stack_geom) free(geoms);
    if (scales && scales != stack_scales) free(scales);
    if (out_lx) *out_lx = sni_x;
    if (out_ly) *out_ly = sni_y;
    return GDK_MONITOR(g_list_model_get_item(ms, 0));
  }
  for (guint i = 0; i < n; i++) {
    GdkMonitor *m = GDK_MONITOR(g_list_model_get_item(ms, i));
    GdkRectangle g = {0, 0, 0, 0};
    double s = 1.0;
    if (m) {
      gdk_monitor_get_geometry(m, &g);
      s = gdk_monitor_get_scale(m);
      if (s <= 0.0) s = 1.0;
      g_object_unref(m);
    }
    geoms[i * 4 + 0] = (double)g.x;
    geoms[i * 4 + 1] = (double)g.y;
    geoms[i * 4 + 2] = (double)g.width;
    geoms[i * 4 + 3] = (double)g.height;
    scales[i] = s;
  }
  double lx = sni_x, ly = sni_y;
  int idx = mb_linux_resolve_tray_activate(
      is_x11, have_ptr, ptr_x, ptr_y, sni_x, sni_y, geoms, scales, (int)n, &lx, &ly);
  if (geoms != stack_geom) free(geoms);
  if (scales != stack_scales) free(scales);
  if (out_lx) *out_lx = lx;
  if (out_ly) *out_ly = ly;
  if (idx < 0 || (guint)idx >= n) idx = 0;
  return GDK_MONITOR(g_list_model_get_item(ms, (guint)idx));
}
#endif

#endif
