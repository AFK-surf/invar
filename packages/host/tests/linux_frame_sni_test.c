// Native Linux unit & GTK4/X11 integration test for:
//   1. Multi-monitor SNI point-to-monitor selection, HiDPI scaling, and workarea fallback (`linux_frame_math.h`);
//   2. Real GTK4/X11 `mb_host_window_set_frame` positioning before realize, live move, and hide->reposition->show
//      cycle verified via X11 `XGetWindowAttributes` + `XTranslateCoordinates`.
// Linked against the compiled Linux host objects (`linux_*.o` + `wake_bridge.o`) in `scripts/check-linux-host.sh`.
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <dlfcn.h>
#include <gtk/gtk.h>
#ifdef GDK_WINDOWING_X11
#include <gdk/x11/gdkx.h>
#endif
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "moonbit.h"
#include "linux_display_watch.h"
#include "linux_frame_math.h"

moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + ((size_t)len + 1) * sizeof(uint16_t));
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  return (moonbit_string_t)(raw + 2);
}

moonbit_string_t moonbit_make_string(int32_t len, uint16_t fill) {
  moonbit_string_t s = moonbit_make_string_raw(len);
  for (int32_t i = 0; i < len; i++) s[i] = fill;
  return s;
}

moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + (size_t)len + 1);
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  uint8_t *p = (uint8_t *)(raw + 2);
  if (len > 0) memset(p, fill, (size_t)len);
  return p;
}

void moonbit_decref(void *p) { (void)p; }

extern void mb_host_window_set_frame(int32_t wid, double x, double y, double w, double h);
extern void mb_host_window_set_visible(int32_t wid, int32_t visible);
extern int32_t mb_host_screen_work_area(int32_t wid, double *out4);
extern int32_t mb_host_screen_full_bounds(int32_t wid, double *out4);
extern int32_t mb_host_screen_work_area_at_cursor(double *out4);
extern int32_t mb_host_screen_full_bounds_at_cursor(double *out4);
extern void mb_linux_test_bind_window_slot(int32_t wid, GtkWidget *win);
extern int32_t mb_linux_test_place_check(int32_t wid, int32_t arm);
extern void mb_host_system_tip(const char *text, int64_t len, double x, double y, double w, double h);
extern const char *mb_linux_test_tip(int32_t wid, double *box4);
extern void mb_linux_test_tip_canvas(int32_t wid, GtkWidget *area);

extern void mb_host_menu_setup(moonbit_string_t json);
extern GVariant *mb_linux_tray_layout_reply(int parent);

static int g_failed = 0;
#define CHECK(cond)                                                                                   \
  do {                                                                                                \
    if (!(cond)) {                                                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                 \
      g_failed = 1;                                                                                   \
    }                                                                                                 \
  } while (0)

static void test_tray_checkmarks(void) {
  guint32 previous = 0;
  for (int flip = 0; flip <= 1; flip++) {
    char json[256];
    snprintf(json, sizeof json, "[{\"role\":\"tray\",\"items\":[{\"checked\":%s},{\"checked\":%s},{},"
                                "{\"checked\":1},{\"separator\":true,\"checked\":true}]}]",
             flip ? "false" : "true", flip ? "true" : "false");
    moonbit_string_t input = moonbit_make_string_raw((int32_t)strlen(json));
    for (size_t j = 0; json[j]; j++) input[j] = (uint16_t)json[j];
    mb_host_menu_setup(input);
    free((uint32_t *)input - 2);
    for (int id = 1; id <= 5; id++) {
      GVariant *reply = g_variant_ref_sink(mb_linux_tray_layout_reply(id));
      guint32 revision;
      GVariant *layout;
      g_variant_get(reply, "(u@(ia{sv}av))", &revision, &layout);
      if (id == 1) {
        if (flip) CHECK(revision == previous + 1);
        previous = revision;
      }
      GVariant *props = g_variant_get_child_value(layout, 1);
      const char *type = NULL;
      gint32 state = -1;
      CHECK(g_variant_lookup(props, "toggle-type", "&s", &type) == (id <= 2));
      CHECK(g_variant_lookup(props, "toggle-state", "i", &state) == (id <= 2));
      if (id <= 2) {
        CHECK(type && !strcmp(type, "checkmark"));
        CHECK(state == (id == 1 ? !flip : flip));
      }
      g_variant_unref(props);
      g_variant_unref(layout);
      g_variant_unref(reply);
    }
  }
}

static void test_frame_math(void) {
  // 1. X11 pixel conversion (1x, 2x, negative origin, clamping against 0-size BadValue and 16-bit wrap).
  int px = 0, py = 0;
  unsigned int pw = 0, ph = 0;
  mb_linux_frame_to_x11_px(40.0, 40.0, 260.0, 320.0, 1, &px, &py, &pw, &ph);
  CHECK(px == 40 && py == 40 && pw == 260 && ph == 320);

  mb_linux_frame_to_x11_px(850.0, 190.0, 260.0, 400.0, 2, &px, &py, &pw, &ph);
  CHECK(px == 1700 && py == 380 && pw == 520 && ph == 800);

  mb_linux_frame_to_x11_px(-200.0, -50.0, 0.2, 0.0, 1, &px, &py, &pw, &ph);
  CHECK(px == -200 && py == -50 && pw == 1 && ph == 1);

  mb_linux_frame_to_x11_px(999999.0, -999999.0, 999999.0, 999999.0, 2, &px, &py, &pw, &ph);
  CHECK(px == 32767 && py == -32768 && pw == 32767 && ph == 32767);

  // 1b. Wayland zwlr_layer_surface_v1 output-local margins (primary, secondary right/left, clamps).
  int32_t wl_l = 0, wl_t = 0;
  uint32_t wl_w = 0, wl_h = 0;
  mb_linux_wayland_layer_margins(40.0, 40.0, 260.0, 320.0, 0, 0, &wl_l, &wl_t, &wl_w, &wl_h);
  CHECK(wl_l == 40 && wl_t == 40 && wl_w == 260 && wl_h == 320);
  mb_linux_wayland_layer_margins(850.0, 190.0, 260.0, 400.0, 0, 0, &wl_l, &wl_t, &wl_w, &wl_h);
  CHECK(wl_l == 850 && wl_t == 190 && wl_w == 260 && wl_h == 400);
  mb_linux_wayland_layer_margins(2100.0, 60.0, 260.0, 360.0, 1920, 0, &wl_l, &wl_t, &wl_w, &wl_h);
  CHECK(wl_l == 180 && wl_t == 60 && wl_w == 260 && wl_h == 360);
  mb_linux_wayland_layer_margins(-1800.0, 80.0, 260.0, 300.0, -1920, 0, &wl_l, &wl_t, &wl_w, &wl_h);
  CHECK(wl_l == 120 && wl_t == 80 && wl_w == 260 && wl_h == 300);
  mb_linux_wayland_layer_margins(NAN, INFINITY, 0.0, -5.0, 0, 0, &wl_l, &wl_t, &wl_w, &wl_h);
  CHECK(wl_l == 0 && wl_t == 0 && wl_w == 1 && wl_h == 1);
  mb_linux_wayland_layer_margins(999999.0, -999999.0, 999999.0, 999999.0, 0, 0, &wl_l, &wl_t, &wl_w, &wl_h);
  CHECK(wl_l == 32767 && wl_t == -32768 && wl_w == 32767 && wl_h == 32767);

  // 2. Dual horizontal 1x monitors: primary (0,0,1920,1080) + secondary (1920,0,2560,1440).
  const double dual_h[8] = {
    0.0, 0.0, 1920.0, 1080.0,
    1920.0, 0.0, 2560.0, 1440.0,
  };
  const double s11[2] = {1.0, 1.0};
  double lx = 0.0, ly = 0.0;
  CHECK(mb_linux_pick_monitor_for_point(100.0, 20.0, dual_h, s11, 2, 0, &lx, &ly) == 0);
  CHECK(lx == 100.0 && ly == 20.0);
  CHECK(mb_linux_pick_monitor_for_point(4200.0, 24.0, dual_h, s11, 2, 0, &lx, &ly) == 1);
  CHECK(lx == 4200.0 && ly == 24.0);
  // Shared vertical seam x=1920 belongs to secondary monitor 1 via half-open [0, 1920) vs [1920, 4480).
  CHECK(mb_linux_pick_monitor_for_point(1920.0, 24.0, dual_h, s11, 2, 0, &lx, &ly) == 1);
  // Outer past-right-edge point falls back to nearest monitor 1, never monitor 0.
  CHECK(mb_linux_pick_monitor_for_point(4600.0, 24.0, dual_h, s11, 2, 0, &lx, &ly) == 1);

  // 3. Negative-left secondary monitor + primary at origin.
  const double neg_left[8] = {
    -1920.0, 0.0, 1920.0, 1080.0,
    0.0, 0.0, 1920.0, 1080.0,
  };
  CHECK(mb_linux_pick_monitor_for_point(-120.0, 18.0, neg_left, s11, 2, 0, &lx, &ly) == 0);
  CHECK(lx == -120.0 && ly == 18.0);
  CHECK(mb_linux_pick_monitor_for_point(0.0, 18.0, neg_left, s11, 2, 0, &lx, &ly) == 1);

  // 4. Stacked vertical monitors.
  const double stacked[8] = {
    0.0, 0.0, 1920.0, 1080.0,
    0.0, 1080.0, 1920.0, 1080.0,
  };
  CHECK(mb_linux_pick_monitor_for_point(500.0, 1100.0, stacked, s11, 2, 0, &lx, &ly) == 1);
  CHECK(mb_linux_pick_monitor_for_point(500.0, 1079.0, stacked, s11, 2, 0, &lx, &ly) == 0);

  // 5. Single 2x HiDPI monitor: GNOME logical vs outer edge vs KDE X11 physical SNI coords.
  const double single_2x[4] = {0.0, 0.0, 1920.0, 1080.0};
  const double s2[1] = {2.0};
  CHECK(mb_linux_pick_monitor_for_point(1800.0, 20.0, single_2x, s2, 1, 0, &lx, &ly) == 0);
  CHECK(lx == 1800.0 && ly == 20.0);
  // Exact right edge (1920, 20) stays logical (1920, 20), NOT divided by 2!
  CHECK(mb_linux_pick_monitor_for_point(1920.0, 20.0, single_2x, s2, 1, 0, &lx, &ly) == 0);
  CHECK(lx == 1920.0 && ly == 20.0);
  // Physical X11 SNI coordinate (3600, 20) outside logical bounds maps to logical (1800, 10).
  CHECK(mb_linux_pick_monitor_for_point(3600.0, 20.0, single_2x, s2, 1, 0, &lx, &ly) == 0);
  CHECK(fabs(lx - 1800.0) < 0.01 && fabs(ly - 10.0) < 0.01);

  // 6. Dual 2x HiDPI monitors with prefer_physical=1 (XQueryPointer): physical (2500, 500)
  //    belongs to monitor 0 [0..3840) and MUST NOT alias to monitor 1 logical [1920..3840).
  const double dual_2x[8] = {
    0.0, 0.0, 1920.0, 1080.0,
    1920.0, 0.0, 1920.0, 1080.0,
  };
  const double s22[2] = {2.0, 2.0};
  CHECK(mb_linux_pick_monitor_for_point(2500.0, 500.0, dual_2x, s22, 2, 1, &lx, &ly) == 0);
  CHECK(fabs(lx - 1250.0) < 0.01 && fabs(ly - 250.0) < 0.01);
  CHECK(mb_linux_pick_monitor_for_point(4500.0, 500.0, dual_2x, s22, 2, 1, &lx, &ly) == 1);
  CHECK(fabs(lx - 2250.0) < 0.01 && fabs(ly - 250.0) < 0.01);

  // 6b. SNI Activate resolution (`mb_linux_resolve_tray_activate`):
  //     - X11 dual 2x (0..1920 and 1920..3840): physical (3600, 20) belongs to monitor 0 -> (1800, 10),
  //       never aliased to monitor 1 logical bounds!
  //     - X11 single 4K 2x: physical (1500, 20) in left half scales to logical (750, 10),
  //       never kept unscaled as (1500, 20)!
  //     - Wayland dual 2x: logical SNI coords select monitor directly without dividing by scale.
  CHECK(mb_linux_resolve_tray_activate(1, 1, 3600.0, 20.0, 0.0, 0.0, dual_2x, s22, 2, &lx, &ly) == 0);
  CHECK(fabs(lx - 1800.0) < 0.01 && fabs(ly - 10.0) < 0.01);
  CHECK(mb_linux_resolve_tray_activate(1, 0, 0.0, 0.0, 3600.0, 20.0, dual_2x, s22, 2, &lx, &ly) == 0);
  CHECK(fabs(lx - 1800.0) < 0.01 && fabs(ly - 10.0) < 0.01);
  CHECK(mb_linux_resolve_tray_activate(1, 1, 1500.0, 20.0, 1500.0, 20.0, single_2x, s2, 1, &lx, &ly) == 0);
  CHECK(fabs(lx - 750.0) < 0.01 && fabs(ly - 10.0) < 0.01);
  CHECK(mb_linux_resolve_tray_activate(1, 1, 5000.0, 20.0, 0.0, 0.0, dual_2x, s22, 2, &lx, &ly) == 1);
  CHECK(fabs(lx - 2500.0) < 0.01 && fabs(ly - 10.0) < 0.01);
  CHECK(mb_linux_resolve_tray_activate(0, 0, 0.0, 0.0, 1800.0, 10.0, dual_2x, s22, 2, &lx, &ly) == 0);
  CHECK(fabs(lx - 1800.0) < 0.01 && fabs(ly - 10.0) < 0.01);
  CHECK(mb_linux_resolve_tray_activate(0, 0, 0.0, 0.0, 2200.0, 10.0, dual_2x, s22, 2, &lx, &ly) == 1);
  CHECK(fabs(lx - 2200.0) < 0.01 && fabs(ly - 10.0) < 0.01);

  // 7. NaN & empty input handling.
  CHECK(mb_linux_pick_monitor_for_point(NAN, 10.0, dual_h, s11, 2, 0, &lx, &ly) == 0);
  CHECK(mb_linux_pick_monitor_for_point(10.0, 10.0, dual_h, s11, 0, 0, &lx, &ly) == -1);

  // 8. Workarea selection with empty-workarea fallback.
  const double g0[4] = {1920.0, 0.0, 2560.0, 1440.0};
  const double w0[4] = {1920.0, 32.0, 2560.0, 1408.0};
  const double w_empty[4] = {0.0, 0.0, 0.0, 0.0};
  double out[4] = {0};
  CHECK(mb_linux_select_workarea(g0, w0, out) == 1);
  CHECK(out[0] == 1920.0 && out[1] == 32.0 && out[2] == 2560.0 && out[3] == 1408.0);
  CHECK(mb_linux_select_workarea(g0, w_empty, out) == 1);
  CHECK(out[0] == 1920.0 && out[1] == 0.0 && out[2] == 2560.0 && out[3] == 1440.0);
}

#ifdef GDK_WINDOWING_X11
typedef int (*x_sync_fn)(Display *, Bool);
typedef Status (*x_get_attrs_fn)(Display *, Window, XWindowAttributes *);
typedef Bool (*x_translate_fn)(Display *, Window, Window, int, int, int *, int *, Window *);
typedef int (*x_move_resize_fn)(Display *, Window, int, int, unsigned int, unsigned int);

static void pump_gtk_x11(Display *xdisp, x_sync_fn fn_sync) {
  for (int i = 0; i < 20; i++) {
    while (g_main_context_iteration(NULL, FALSE)) {}
    if (xdisp && fn_sync) fn_sync(xdisp, False);
    g_usleep(5000);
  }
  while (g_main_context_iteration(NULL, FALSE)) {}
  if (xdisp && fn_sync) fn_sync(xdisp, False);
}

static Display *x11_display_of(GdkDisplay *disp) {
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *xdisp = gdk_x11_display_get_xdisplay(disp);
  G_GNUC_END_IGNORE_DEPRECATIONS
  return xdisp;
}

static int read_x11_rect(GtkWidget *win, x_sync_fn fn_sync, x_get_attrs_fn fn_attrs, x_translate_fn fn_trans,
                         int *out_x, int *out_y, int *out_w, int *out_h, int *out_scale) {
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(win));
  if (!surf || !GDK_IS_X11_SURFACE(surf)) return 0;
  GdkDisplay *disp = gdk_surface_get_display(surf);
  if (!disp || !GDK_IS_X11_DISPLAY(disp)) return 0;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *xdisp = gdk_x11_display_get_xdisplay(disp);
  Window xid = gdk_x11_surface_get_xid(surf);
  G_GNUC_END_IGNORE_DEPRECATIONS
  if (!xdisp || !xid) return 0;
  pump_gtk_x11(xdisp, fn_sync);
  XWindowAttributes attr;
  memset(&attr, 0, sizeof attr);
  if (!fn_attrs(xdisp, xid, &attr)) return 0;
  int rx = 0, ry = 0;
  Window child = 0;
  if (!fn_trans(xdisp, xid, DefaultRootWindow(xdisp), 0, 0, &rx, &ry, &child)) return 0;
  *out_x = rx;
  *out_y = ry;
  *out_w = attr.width;
  *out_h = attr.height;
  int s = gdk_surface_get_scale_factor(surf);
  *out_scale = s >= 1 ? s : 1;
  return 1;
}

static void test_real_x11_window_frame(void) {
  int require_x11 = (getenv("CI") && !strcmp(getenv("CI"), "true")) ||
                    (getenv("INVAR_REQUIRE_X11_FRAME") && !strcmp(getenv("INVAR_REQUIRE_X11_FRAME"), "1"));
  if (!gtk_init_check()) {
    if (require_x11) {
      fprintf(stderr, "FAIL: gtk_init_check() failed under CI / INVAR_REQUIRE_X11_FRAME=1\n");
      g_failed = 1;
    } else {
      printf("linux_frame_sni_test: skipping X11 GTK4 check (no display)\n");
    }
    return;
  }
  GdkDisplay *disp = gdk_display_get_default();
  if (!disp || !GDK_IS_X11_DISPLAY(disp)) {
    if (require_x11) {
      fprintf(stderr, "FAIL: default GdkDisplay is not X11 under CI / INVAR_REQUIRE_X11_FRAME=1\n");
      g_failed = 1;
    } else {
      printf("linux_frame_sni_test: skipping X11 GTK4 check (non-X11 display)\n");
    }
    return;
  }

  void *xh = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
  if (!xh) xh = dlopen("libX11.so", RTLD_LAZY | RTLD_LOCAL);
  CHECK(xh != NULL);
  if (!xh) return;
  x_sync_fn fn_sync = NULL;
  x_get_attrs_fn fn_attrs = NULL;
  x_translate_fn fn_trans = NULL;
  x_move_resize_fn fn_move_resize = NULL;
  *(void **)&fn_sync = dlsym(xh, "XSync");
  *(void **)&fn_attrs = dlsym(xh, "XGetWindowAttributes");
  *(void **)&fn_trans = dlsym(xh, "XTranslateCoordinates");
  *(void **)&fn_move_resize = dlsym(xh, "XMoveResizeWindow");
  CHECK(fn_sync && fn_attrs && fn_trans && fn_move_resize);
  if (!fn_sync || !fn_attrs || !fn_trans || !fn_move_resize) return;

  GtkWidget *win = gtk_window_new();
  gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
  mb_linux_test_bind_window_slot(1, win);

  // Placed by the host, then by the app (opened hidden, window_set_frame, shown): the host's pending check of its own
  // place is called off, so it never moves the window back to the work area it chose.
  CHECK(mb_linux_test_place_check(1, 1) == 3);
  mb_host_window_set_frame(1, 40.0, 40.0, 260.0, 320.0);
  CHECK(mb_linux_test_place_check(1, 0) == 0);

  // Case A: set_frame BEFORE realize/map -> (40, 40, 260, 320).
  mb_host_window_set_frame(1, 40.0, 40.0, 260.0, 320.0);
  mb_host_window_set_visible(1, 1);
  int rx = -1, ry = -1, rw = 0, rh = 0, sc = 1;
  CHECK(read_x11_rect(win, fn_sync, fn_attrs, fn_trans, &rx, &ry, &rw, &rh, &sc));
  CHECK(rx == 40 * sc && ry == 40 * sc && rw == 260 * sc && rh == 320 * sc);
  if (!(rx == 40 * sc && ry == 40 * sc && rw == 260 * sc && rh == 320 * sc)) {
    fprintf(stderr, "  Case A got (%d, %d, %d, %d) scale=%d\n", rx, ry, rw, rh, sc);
  }

  // Case B: move live window to (420, 120, 280, 340) — fits inside 1600x1000 even at GDK_SCALE=2 under a WM.
  mb_host_window_set_frame(1, 420.0, 120.0, 280.0, 340.0);
  CHECK(read_x11_rect(win, fn_sync, fn_attrs, fn_trans, &rx, &ry, &rw, &rh, &sc));
  CHECK(rx == 420 * sc && ry == 120 * sc && rw == 280 * sc && rh == 340 * sc);
  if (!(rx == 420 * sc && ry == 120 * sc && rw == 280 * sc && rh == 340 * sc)) {
    fprintf(stderr, "  Case B got (%d, %d, %d, %d) scale=%d\n", rx, ry, rw, rh, sc);
  }

  // Case C: hide -> set_frame -> re-show (tray popover lifecycle).
  mb_host_window_set_visible(1, 0);
  pump_gtk_x11(x11_display_of(disp), fn_sync);
  mb_host_window_set_frame(1, 120.0, 140.0, 260.0, 320.0);
  mb_host_window_set_visible(1, 1);
  CHECK(read_x11_rect(win, fn_sync, fn_attrs, fn_trans, &rx, &ry, &rw, &rh, &sc));
  CHECK(rx == 120 * sc && ry == 140 * sc && rw == 260 * sc && rh == 320 * sc);
  if (!(rx == 120 * sc && ry == 140 * sc && rw == 260 * sc && rh == 320 * sc)) {
    fprintf(stderr, "  Case C got (%d, %d, %d, %d) scale=%d\n", rx, ry, rw, rh, sc);
  }

  // Case D: invalid args are ignored without disturbing the active frame.
  mb_host_window_set_frame(1, NAN, 10.0, 260.0, 320.0);
  mb_host_window_set_frame(1, 10.0, 10.0, 0.0, 320.0);
  mb_host_window_set_frame(1, 10.0, 10.0, 260.0, -5.0);
  CHECK(read_x11_rect(win, fn_sync, fn_attrs, fn_trans, &rx, &ry, &rw, &rh, &sc));
  CHECK(rx == 120 * sc && ry == 140 * sc && rw == 260 * sc && rh == 320 * sc);

  // Case E: hide -> show WITHOUT a new set_frame preserves user-driven drag/resize (one-shot semantics).
  {
    GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(win));
    CHECK(surf != NULL && GDK_IS_X11_SURFACE(surf));
    if (surf && GDK_IS_X11_SURFACE(surf)) {
      G_GNUC_BEGIN_IGNORE_DEPRECATIONS
      Window xid = gdk_x11_surface_get_xid(surf);
      G_GNUC_END_IGNORE_DEPRECATIONS
      fn_move_resize(x11_display_of(disp), xid, 220 * sc, 110 * sc, (unsigned int)(300 * sc), (unsigned int)(280 * sc));
      CHECK(read_x11_rect(win, fn_sync, fn_attrs, fn_trans, &rx, &ry, &rw, &rh, &sc));
      CHECK(rx == 220 * sc && ry == 110 * sc && rw == 300 * sc && rh == 280 * sc);
      mb_host_window_set_visible(1, 0);
      pump_gtk_x11(x11_display_of(disp), fn_sync);
      mb_host_window_set_visible(1, 1);
      CHECK(read_x11_rect(win, fn_sync, fn_attrs, fn_trans, &rx, &ry, &rw, &rh, &sc));
      // Must NOT snap back to the old set_frame (120, 140, 260, 320): size stays 300x280 and
      // position is never overwritten back to (120, 140) (a reparenting WM may re-center on remap,
      // while raw Xvfb keeps (220, 110)).
      CHECK(rw == 300 * sc && rh == 280 * sc);
      CHECK(!(rx == 120 * sc && ry == 140 * sc));
      if (!(rw == 300 * sc && rh == 280 * sc && !(rx == 120 * sc && ry == 140 * sc))) {
        fprintf(stderr, "  Case E got (%d, %d, %d, %d) scale=%d\n", rx, ry, rw, rh, sc);
      }
    }
  }

  // Case F: screen_work_area & screen_work_area_at_cursor return valid positive bounds.
  double wa[4] = {0}, fb[4] = {0}, wac[4] = {0}, fbc[4] = {0};
  CHECK(mb_host_screen_work_area(1, wa) == 1 && wa[2] > 0.0 && wa[3] > 0.0);
  CHECK(mb_host_screen_full_bounds(1, fb) == 1 && fb[2] > 0.0 && fb[3] > 0.0);
  CHECK(mb_host_screen_work_area_at_cursor(wac) == 1 && wac[2] > 0.0 && wac[3] > 0.0);
  CHECK(mb_host_screen_full_bounds_at_cursor(fbc) == 1 && fbc[2] > 0.0 && fbc[3] > 0.0);

  mb_linux_test_bind_window_slot(1, NULL);
  gtk_window_destroy(GTK_WINDOW(win));
  pump_gtk_x11(x11_display_of(disp), fn_sync);
}
// The system's own hover tip (mb_host_system_tip, linux_app.c on_query_tip): GTK's tooltip of the canvas, the same
// code the app runs, over a real X11 window with the pointer warped onto it: the words and box kept, the tip GTK shows
// (its GtkTooltipWindow mapped, its label the words) over the box the pointer rests in, the box beside it, the words
// changed under a still pointer, taken away as none is said and as the pointer leaves.
typedef int (*x_warp_fn)(Display *, Window, Window, int, int, unsigned int, unsigned int, int, int);

// (the words of the tooltip GTK shows now under `w`, NULL none)
static const char *tip_label_under(GtkWidget *w, int in_tip) {
  int tip = in_tip || !strcmp(G_OBJECT_TYPE_NAME(w), "GtkTooltipWindow");
  if (tip && !gtk_widget_get_mapped(w)) return NULL;
  if (tip && GTK_IS_LABEL(w)) return gtk_label_get_text(GTK_LABEL(w));
  for (GtkWidget *c = gtk_widget_get_first_child(w); c; c = gtk_widget_get_next_sibling(c)) {
    const char *t = tip_label_under(c, tip);
    if (t) return t;
  }
  return NULL;
}

static int tip_wait(GtkWidget *win, Display *xd, x_sync_fn fn_sync, const char *want, int ms) {
  for (int waited = 0; waited <= ms; waited += 25) {
    while (g_main_context_iteration(NULL, FALSE)) {}
    if (xd && fn_sync) fn_sync(xd, False);
    const char *t = tip_label_under(win, 0);
    if (want ? (t && !strcmp(t, want)) : !t) return 1;
    g_usleep(25000);
  }
  const char *t = tip_label_under(win, 0);
  fprintf(stderr, "  system tip: wanted %s, shown %s\n", want ? want : "(none)", t ? t : "(none)");
  return 0;
}

static void tip_say(const char *words, double x, double y, double w, double h) {
  mb_host_system_tip(words, (int64_t)strlen(words), x, y, w, h);
}

static void test_real_x11_system_tip(void) {
  // (what is kept, display or not)
  double box[4] = {0};
  tip_say("Alice", 10, 20, 80, 40);
  const char *kept = mb_linux_test_tip(0, box);
  CHECK(kept && !strcmp(kept, "Alice") && box[0] == 10 && box[1] == 20 && box[2] == 80 && box[3] == 40);
  mb_host_system_tip("", 0, 0, 0, 0, 0);
  CHECK(mb_linux_test_tip(0, NULL) == NULL);
  tip_say("X", 0, 0, 0, 10);
  CHECK(mb_linux_test_tip(0, NULL) == NULL);

  GdkDisplay *disp = gdk_display_get_default();
  if (!disp || !GDK_IS_X11_DISPLAY(disp)) return;
  void *xh = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
  if (!xh) xh = dlopen("libX11.so", RTLD_LAZY | RTLD_LOCAL);
  CHECK(xh != NULL);
  if (!xh) return;
  x_sync_fn fn_sync = NULL;
  x_warp_fn fn_warp = NULL;
  *(void **)&fn_sync = dlsym(xh, "XSync");
  *(void **)&fn_warp = dlsym(xh, "XWarpPointer");
  CHECK(fn_sync && fn_warp);
  if (!fn_sync || !fn_warp) return;
  Display *xd = x11_display_of(disp);

  GtkWidget *win = gtk_window_new();
  gtk_window_set_decorated(GTK_WINDOW(win), FALSE);
  gtk_window_set_default_size(GTK_WINDOW(win), 400, 200);
  GtkWidget *area = gtk_drawing_area_new();
  gtk_widget_set_hexpand(area, TRUE);
  gtk_widget_set_vexpand(area, TRUE);
  gtk_window_set_child(GTK_WINDOW(win), area);
  mb_linux_test_tip_canvas(0, area);
  gtk_window_present(GTK_WINDOW(win));
  pump_gtk_x11(xd, fn_sync);
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(win));
  CHECK(surf && GDK_IS_X11_SURFACE(surf));
  if (!surf || !GDK_IS_X11_SURFACE(surf)) return;
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Window xid = gdk_x11_surface_get_xid(surf);
  G_GNUC_END_IGNORE_DEPRECATIONS
  int sc = gdk_surface_get_scale_factor(surf);
  if (sc < 1) sc = 1;
  // (the pointer onto the canvas at (x, y) points, as a person's move: X11 tells GTK of the motion)
  #define TIP_POINT(px, py)                                                     \
    do {                                                                        \
      fn_warp(xd, None, xid, 0, 0, 0, 0, (int)((px) * sc), (int)((py) * sc));    \
      fn_sync(xd, False);                                                       \
    } while (0)

  TIP_POINT(60, 70);
  tip_say("Tip A", 20, 40, 100, 60);
  TIP_POINT(61, 71);
  CHECK(tip_wait(win, xd, fn_sync, "Tip A", 3000));
  // (straight on to B beside it)
  TIP_POINT(160, 70);
  tip_say("Tip B", 120, 40, 100, 60);
  TIP_POINT(161, 71);
  CHECK(tip_wait(win, xd, fn_sync, "Tip B", 3000));
  // (its words changed under the still pointer)
  tip_say("Tip B (changed)", 120, 40, 100, 60);
  CHECK(tip_wait(win, xd, fn_sync, "Tip B (changed)", 3000));
  // (none said: taken away)
  mb_host_system_tip("", 0, 0, 0, 0, 0);
  CHECK(tip_wait(win, xd, fn_sync, NULL, 3000));
  // (a box said that the pointer is not in: GTK asked where the pointer is, none shown there)
  tip_say("Elsewhere", 300, 40, 50, 60);
  TIP_POINT(161, 72);
  for (int waited = 0; waited < 800; waited += 25) {
    while (g_main_context_iteration(NULL, FALSE)) {}
    g_usleep(25000);
  }
  CHECK(tip_label_under(win, 0) == NULL);
  // (said again, then the pointer gone off the window: taken away by GTK itself)
  tip_say("Tip B", 120, 40, 100, 60);
  TIP_POINT(162, 72);
  CHECK(tip_wait(win, xd, fn_sync, "Tip B", 3000));
  fn_warp(xd, None, DefaultRootWindow(xd), 0, 0, 0, 0, 1590, 990);
  fn_sync(xd, False);
  CHECK(tip_wait(win, xd, fn_sync, NULL, 3000));
  #undef TIP_POINT
  printf("linux_frame_sni_test: system tip shown checks ran (GTK's own tooltip over a real X11 window)\n");

  mb_host_system_tip("", 0, 0, 0, 0, 0);
  mb_linux_test_tip_canvas(0, NULL);
  gtk_window_destroy(GTK_WINDOW(win));
  pump_gtk_x11(xd, fn_sync);
}
#endif

typedef struct {
  GObject parent;
  int geom_seq;
  int scale_val;
} MockDisplayMonitor;

typedef struct {
  GObjectClass parent_class;
} MockDisplayMonitorClass;

G_DEFINE_TYPE(MockDisplayMonitor, mock_display_monitor, G_TYPE_OBJECT)

enum {
  MOCK_PROP_GEOMETRY = 1,
  MOCK_PROP_SCALE_FACTOR = 2,
};

static void mock_display_monitor_get_property(GObject *obj, guint prop_id, GValue *val, GParamSpec *pspec) {
  MockDisplayMonitor *m = (MockDisplayMonitor *)obj;
  if (prop_id == MOCK_PROP_GEOMETRY) g_value_set_int(val, m->geom_seq);
  else if (prop_id == MOCK_PROP_SCALE_FACTOR) g_value_set_int(val, m->scale_val);
  else G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, prop_id, pspec);
}

static void mock_display_monitor_set_property(GObject *obj, guint prop_id, const GValue *val, GParamSpec *pspec) {
  MockDisplayMonitor *m = (MockDisplayMonitor *)obj;
  if (prop_id == MOCK_PROP_GEOMETRY) m->geom_seq = g_value_get_int(val);
  else if (prop_id == MOCK_PROP_SCALE_FACTOR) m->scale_val = g_value_get_int(val);
  else G_OBJECT_WARN_INVALID_PROPERTY_ID(obj, prop_id, pspec);
}

static void mock_display_monitor_class_init(MockDisplayMonitorClass *klass) {
  GObjectClass *oc = G_OBJECT_CLASS(klass);
  oc->get_property = mock_display_monitor_get_property;
  oc->set_property = mock_display_monitor_set_property;
  g_object_class_install_property(
      oc, MOCK_PROP_GEOMETRY,
      g_param_spec_int("geometry", "geometry", "geometry seq", 0, 1000000, 0, G_PARAM_READWRITE));
  g_object_class_install_property(
      oc, MOCK_PROP_SCALE_FACTOR,
      g_param_spec_int("scale-factor", "scale-factor", "scale factor", 1, 8, 1, G_PARAM_READWRITE));
}

static void mock_display_monitor_init(MockDisplayMonitor *m) {
  m->geom_seq = 0;
  m->scale_val = 1;
}

static void test_display_watch_emit_cb(void *ctx) {
  int *count = (int *)ctx;
  (*count)++;
}

static void test_linux_display_watch(void) {
  GListStore *store = g_list_store_new(mock_display_monitor_get_type());
  MockDisplayMonitor *m0 = (MockDisplayMonitor *)g_object_new(mock_display_monitor_get_type(), NULL);
  g_list_store_append(store, m0);

  MbLinuxDisplayWatch watch = {0};
  int emit_count = 0;
  mb_linux_display_watch_start(&watch, G_LIST_MODEL(store), test_display_watch_emit_cb, &emit_count);
  while (g_main_context_iteration(NULL, FALSE)) {}
  // Initial enumeration must not emit a spurious startup display_changed event.
  CHECK(emit_count == 0);
  CHECK(watch.entries != NULL && watch.entries->len == 1);

  // Same-tick geometry + scale-factor notifications coalesce into a single idle emission.
  g_object_set(m0, "geometry", 1, "scale-factor", 2, NULL);
  while (g_main_context_iteration(NULL, FALSE)) {}
  CHECK(emit_count == 1);

  // Adding a monitor emits once and binds its property signals.
  MockDisplayMonitor *m1 = (MockDisplayMonitor *)g_object_new(mock_display_monitor_get_type(), NULL);
  g_list_store_append(store, m1);
  while (g_main_context_iteration(NULL, FALSE)) {}
  CHECK(emit_count == 2);
  CHECK(watch.entries->len == 2);

  // Simultaneous updates on both monitors coalesce into one emission.
  g_object_set(m0, "geometry", 2, NULL);
  g_object_set(m1, "scale-factor", 2, NULL);
  while (g_main_context_iteration(NULL, FALSE)) {}
  CHECK(emit_count == 3);

  // Removing m1 emits once and cleanly disconnects its handlers (zero dangling callbacks).
  g_list_store_remove(store, 1);
  while (g_main_context_iteration(NULL, FALSE)) {}
  CHECK(emit_count == 4);
  CHECK(watch.entries->len == 1);
  g_object_set(m1, "geometry", 99, "scale-factor", 3, NULL);
  while (g_main_context_iteration(NULL, FALSE)) {}
  CHECK(emit_count == 4);

  // Stopping cancels any pending coalesced idle source and disconnects remaining monitors.
  g_object_set(m0, "geometry", 3, NULL);
  CHECK(watch.idle_id != 0);
  mb_linux_display_watch_stop(&watch);
  CHECK(watch.idle_id == 0 && watch.model == NULL && watch.entries == NULL);
  while (g_main_context_iteration(NULL, FALSE)) {}
  CHECK(emit_count == 4);
  g_object_set(m0, "geometry", 4, NULL);
  while (g_main_context_iteration(NULL, FALSE)) {}
  CHECK(emit_count == 4);

  g_object_unref(m1);
  g_object_unref(m0);
  g_object_unref(store);
}

#include "linux_clipboard_files.h"

int main(int argc, char **argv) {
  if (argc >= 2 && !strcmp(argv[1], "--clipboard-files-only"))
    return test_clipboard_files(argc == 3 ? argv[2] : NULL);
  test_tray_checkmarks();
  test_frame_math();
  test_linux_display_watch();
#ifdef GDK_WINDOWING_X11
  test_real_x11_window_frame();
  test_real_x11_system_tip();
#endif
  if (g_failed) return 1;
  printf("linux_frame_sni_test: ok\n");
  return 0;
}
