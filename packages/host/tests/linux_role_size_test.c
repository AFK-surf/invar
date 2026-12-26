// Run each phase in a fresh GTK process under a private X server and state directory.
#include <gtk/gtk.h>
#include <gdk/x11/gdkx.h>
#include <X11/Xlib.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "linux.h"

extern void mb_host_run(moonbit_string_t, mb_frame_fn, mb_pointer_fn, mb_wheel_fn, mb_key_fn, mb_text_fn);
extern int32_t mb_host_windows(int32_t, int32_t, moonbit_string_t);
extern void mb_host_window_set_level(int32_t, int32_t);
extern void mb_host_window_set_visible(int32_t, int32_t);
extern void mb_host_window_set_frame(int32_t, double, double, double, double);
extern void mb_host_window_hide(void);
extern int32_t mb_host_set_outside(mb_outside_fn);
extern void mb_host_set_window_close(int32_t (*)(int32_t));
extern void mb_host_exit(int32_t);
extern void mb_host_present(float *, int32_t, double, double, double);
extern void mb_host_window_setup(double, double, double, double, int32_t);
extern void mb_host_window_hold(void);
extern void mb_host_window_show(void);
extern void mb_host_request_frame(void);

static void pointer(int32_t wid, int32_t kind, double x, double y, int32_t id) { (void)wid, (void)kind, (void)x, (void)y, (void)id; }
static void wheel(int32_t wid, double x, double y, double a, double b, int32_t phase) { (void)wid, (void)x, (void)y, (void)a, (void)b, (void)phase; }
static void key(int32_t wid, int32_t k, int32_t mods) { (void)wid, (void)k, (void)mods; }
static void text(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) { (void)wid, (void)kind, (void)s, (void)a, (void)b; }
// The first window's frames: the size each was drawn at (its drawing area's, points).
static int frames, frame_w, frame_h;
static void frame(int32_t wid, double w, double h, double scale, double time) {
  if (wid == 0) {
    frames++;
    frame_w = (int)w, frame_h = (int)h;
    fprintf(stderr, "frame %d: %dx%d at %.0fx\n", frames, frame_w, frame_h, scale);
  }
  float inst[60] = {0};
  mb_host_present(inst, 1, 0, 0, 0);
}

static const char *phase;
static GtkWindow *window;
static int wid;

static void check_size(GtkWindow *win, int w, int h) {
  int got_w, got_h;
  gtk_window_get_default_size(win, &got_w, &got_h);
  fprintf(stderr, "%s: expected %dx%d, got %dx%d\n", phase, w, h, got_w, got_h);
  assert(got_w == w && got_h == h);
}

static GtkWindow *open_role(const char *role, const char *options, int w, int h) {
  static int serial;
  char title[32], spec[256];
  snprintf(title, sizeof title, "Test%d", ++serial);
  snprintf(spec, sizeof spec, "{\"title\":\"%s\",\"role\":\"%s\",\"inset\":true,\"w\":340,\"h\":260%s}",
           title, role, options);
  moonbit_string_t s = pion_mb_str_from_utf8(spec, (int64_t)strlen(spec));
  wid = mb_host_windows(1, 0, s);
  moonbit_decref(s);
  assert(wid > 0);
  GListModel *list = gtk_window_get_toplevels();
  for (guint i = 0; i < g_list_model_get_n_items(list); i++) {
    GtkWindow *win = g_list_model_get_item(list, i);
    gboolean found = !g_strcmp0(gtk_window_get_title(win), title);
    g_object_unref(win);
    if (found) {
      if (w < 0) {
        gtk_widget_measure(GTK_WIDGET(win), GTK_ORIENTATION_HORIZONTAL, -1, &w, NULL, NULL, NULL);
        gtk_widget_measure(GTK_WIDGET(win), GTK_ORIENTATION_VERTICAL, -1, &h, NULL, NULL, NULL);
      }
      check_size(win, w, h);
      return win;
    }
  }
  abort();
}

// A ready redraw must not keep a close or its notification waiting for an idle desktop.
static GtkWindow *app_window, *user_window;
static int app_id, user_id, app_told, user_told;
static int app_removed, user_notified;

static gboolean listed(GtkWindow *win) {
  GList *windows = gtk_window_list_toplevels();
  gboolean found = g_list_find(windows, win) != NULL;
  g_list_free(windows);
  return found;
}

static void outside(int32_t kind, int32_t id, int32_t value) {
  if (kind != MB_OUTSIDE_WINDOW) return;
  fprintf(stderr, "busy-close: outside id=%d value=%d\n", id, value);
  assert(value == -1 && (id == app_id || id == user_id));
  if (id == user_id) user_told++;
  else app_told++;
}

static void check_primary(void) {
  assert(mb_host_windows(4, 0, NULL) == 0);
  assert(mb_host_windows(8, 0, NULL) & 1);
}

static gboolean close_done(gpointer data) {
  // Catch duplicates after the redraws stop. A late delivery cannot repair a missed redraw.
  fprintf(stderr, "busy-close: after redraws app=%d user=%d\n", app_told, user_told);
  check_primary();
  assert(!mb_host_windows(8, app_id, NULL) && !mb_host_windows(8, user_id, NULL));
  assert(app_told == 0 && user_told == 1);
  mb_host_exit(app_removed && user_notified ? 0 : 1);
  return G_SOURCE_REMOVE;
}

static gboolean busy_redraw(gpointer data) {
  static int step;
  check_primary();
  if (++step == 1) {
    assert(listed(app_window) && listed(user_window));
    assert(mb_host_windows(8, app_id, NULL) & 1);
    assert(mb_host_windows(8, user_id, NULL) & 1);
    fprintf(stderr, "busy-close: redraw 1 app=%d user=%d\n", app_id, user_id);
    mb_host_windows(3, app_id, NULL);
    mb_host_windows(3, app_id, NULL);
    assert(listed(app_window) && (mb_host_windows(8, app_id, NULL) & 1));
    assert(!app_told && !user_told);
    return G_SOURCE_CONTINUE;
  }
  if (step == 2) {
    int present = listed(app_window), state = mb_host_windows(8, app_id, NULL);
    app_removed = !present && !state;
    fprintf(stderr, "busy-close: redraw 2 app listed=%d state=%d\n", present, state);
    assert(listed(user_window) && (mb_host_windows(8, user_id, NULL) & 1));
    gtk_window_close(user_window);
    assert(!user_told);
    return G_SOURCE_CONTINUE;
  }
  user_notified = user_told == 1;
  fprintf(stderr, "busy-close: redraw 3 user notifications=%d\n", user_told);
  assert(!listed(user_window) && !mb_host_windows(8, user_id, NULL));
  g_idle_add_full(G_PRIORITY_LOW, close_done, NULL, NULL);
  return G_SOURCE_REMOVE;
}

static void painted(GdkFrameClock *clock, gpointer data) {
  static int count;
  g_signal_handlers_disconnect_by_func(clock, painted, data);
  if (++count == 2) g_idle_add_full(GDK_PRIORITY_REDRAW, busy_redraw, NULL, NULL);
}

static int open_for_close(GtkWindow **slot) {
  GtkWindow *win = open_role("", "", 340, 260);
  g_set_weak_pointer(slot, win);  // A strong reference could delay destroy.
  g_signal_connect(gtk_widget_get_frame_clock(GTK_WIDGET(win)), "after-paint", G_CALLBACK(painted), win);
  return wid;
}

static void busy_close(void) {
  assert(!mb_host_windows(18, 0, NULL));  // bare X server
  app_id = open_for_close(&app_window);
  user_id = open_for_close(&user_window);
  assert(app_id != user_id && app_window != user_window);
  mb_host_set_outside(outside);
}

// The app may dismiss a window the user just closed and reuse its slot before the queued close is delivered.
static int old_id, stale, closing_new, new_told;

static void reuse_outside(int32_t kind, int32_t id, int32_t value) {
  if (kind != MB_OUTSIDE_WINDOW) return;
  fprintf(stderr, "reuse-close: outside id=%d value=%d listed=%d open=%d\n",
          id, value, listed(window), mb_host_windows(8, id, NULL) & 1);
  assert(id == old_id && value == -1);
  if (closing_new) new_told++;
  else stale++;
}

static gboolean reuse_finish(gpointer data) {
  check_primary();
  int state = mb_host_windows(8, old_id, NULL);
  fprintf(stderr, "reuse-close: closed=%d listed=%d state=%d stale=%d new_told=%d\n",
          old_id, listed(window), state, stale, new_told);
  assert(!listed(window) && !state && new_told == 1);
  mb_host_exit(stale ? 1 : 0);
  return G_SOURCE_REMOVE;
}

static gboolean reuse_done(gpointer data) {
  check_primary();
  int open = mb_host_windows(8, wid, NULL) & 1;
  fprintf(stderr, "reuse-close: new=%d listed=%d open=%d stale=%d\n", wid, listed(window), open, stale);
  assert(wid == old_id && listed(window) && open);
  closing_new = 1;
  gtk_window_close(window);
  assert(!new_told);
  g_idle_add_full(G_PRIORITY_LOW, reuse_finish, NULL, NULL);
  return G_SOURCE_REMOVE;
}

static gboolean reuse_slot(gpointer data) {
  check_primary();
  assert(listed(window) && (mb_host_windows(8, old_id, NULL) & 1));
  gtk_window_close(window);
  int state = mb_host_windows(8, old_id, NULL);
  fprintf(stderr, "reuse-close: old=%d listed=%d state=%d stale=%d\n", old_id, listed(window), state, stale);
  assert(!listed(window) && !state && !stale);
  mb_host_windows(3, old_id, NULL);
  g_set_weak_pointer(&window, open_role("", "", 340, 260));
  assert(wid == old_id && listed(window) && (mb_host_windows(8, wid, NULL) & 1) && !stale);
  g_idle_add_full(G_PRIORITY_LOW, reuse_done, NULL, NULL);
  return G_SOURCE_REMOVE;
}

static void reuse_painted(GdkFrameClock *clock, gpointer data) {
  g_signal_handlers_disconnect_by_func(clock, reuse_painted, data);
  g_idle_add_full(G_PRIORITY_HIGH_IDLE, reuse_slot, NULL, NULL);
}

// A window beside the first its person closes: the app asked with that window in place, and the first in place again after,
// whether it keeps it or lets it go.
static int asks;

static int32_t ask_close(int32_t id) {
  int32_t here = mb_host_windows(4, 0, NULL);
  fprintf(stderr, "ask-close: asked=%d in place=%d\n", id, here);
  assert(id == wid && here == wid);
  return asks++;  // (kept once, then let go)
}

static void ask_painted(GdkFrameClock *clock, gpointer data) {
  g_signal_handlers_disconnect_by_func(clock, ask_painted, data);
  assert(!mb_host_windows(4, 0, NULL));
  gtk_window_close(window);
  assert(asks == 1 && listed(window) && !mb_host_windows(4, 0, NULL));
  gtk_window_close(window);
  assert(asks == 2 && !listed(window) && !mb_host_windows(4, 0, NULL));
  mb_host_exit(0);
}

static gboolean in_state(gpointer data) {
  GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(window));
  GdkToplevelState state = gdk_toplevel_get_state(GDK_TOPLEVEL(surface));
  if (!(state & GPOINTER_TO_UINT(data))) return G_SOURCE_CONTINUE;
  fprintf(stderr, "%s: GDK state %u\n", phase, (unsigned)state);
  check_size(window, 620, 410);
  if (state & GDK_TOPLEVEL_STATE_MAXIMIZED) gtk_window_close(window);
  mb_host_exit(0);
  return G_SOURCE_REMOVE;
}

G_GNUC_BEGIN_IGNORE_DEPRECATIONS
// Openbox publishes both state and stacking order. Read them independently of GTK's view.
static int property_index(Display *d, Window x, const char *name, unsigned long value) {
  Atom type;
  int format, index = -1;
  unsigned long count, after;
  unsigned char *bytes = NULL;
  assert(XGetWindowProperty(d, x, XInternAtom(d, name, False), 0, 256, False, AnyPropertyType,
                            &type, &format, &count, &after, &bytes) == Success);
  if (format == 32) {
    for (unsigned long i = 0; i < count; i++)
      if (((unsigned long *)bytes)[i] == value) index = (int)i;
  }
  if (bytes) XFree(bytes);
  return index;
}

static Window xid(GtkWindow *win) {
  return gdk_x11_surface_get_xid(gtk_native_get_surface(GTK_NATIVE(win)));
}

static gboolean check_levels(gpointer data) {
  static int step, id;
  static Window target, other;
  Display *d = gdk_x11_display_get_xdisplay(gdk_display_get_default());
  Window root = DefaultRootWindow(d);
  Atom above = XInternAtom(d, "_NET_WM_STATE_ABOVE", False);
  if (!step) {
    assert(mb_host_windows(18, 0, NULL));
    target = xid(open_role("", ",\"level\":\"floating\"", 340, 260));
    id = wid;
    step++;
    return G_SOURCE_CONTINUE;
  }
  if (step == 12) {
    if (mb_host_windows(8, id, NULL)) return G_SOURCE_CONTINUE;
    mb_host_window_set_level(id, 1);  // closed
    target = xid(open_role("", "", 340, 260));
    assert(wid == id);
    step++;
    return G_SOURCE_CONTINUE;
  }
  int a = property_index(d, root, "_NET_CLIENT_LIST_STACKING", target);
  if (step == 10) {
    if (a >= 0) return G_SOURCE_CONTINUE;
    mb_host_window_set_visible(id, 1);
    step++;
    return G_SOURCE_CONTINUE;
  }
  if (a < 0) return G_SOURCE_CONTINUE;
  int raised = property_index(d, target, "_NET_WM_STATE", above) >= 0;
  int want = step == 1 || step == 2 || step == 4 || step == 6 || step == 8 || step == 9 || step == 11;
  if (raised != want) return G_SOURCE_CONTINUE;
  int b = other ? property_index(d, root, "_NET_CLIENT_LIST_STACKING", other) : -1;
  if (other) {
    if (b < 0 || (want && a < b)) return G_SOURCE_CONTINUE;
    assert(property_index(d, other, "_NET_WM_STATE", above) < 0);
  }
  int focused = other && property_index(d, root, "_NET_ACTIVE_WINDOW", other) >= 0;
  if (step == 2 && !focused) return G_SOURCE_CONTINUE;
  if (step >= 3 && step <= 9) assert(focused);
  fprintf(stderr, "level step=%d id=%d xid=%lx ABOVE=%d stack=%d other=%lx stack=%d other-active=%d\n",
          step, id, target, raised, a, other, b, focused);
  switch (step++) {
    case 1: other = xid(open_role("", "", 340, 260)); break;  // lose focus, stay above
    case 2: mb_host_window_set_level(id, 0); break;
    case 3: mb_host_window_set_level(id, 2); break;
    case 4: mb_host_window_set_level(id, 0); break;
    case 5: mb_host_window_set_level(id, 3); break;
    case 6: mb_host_window_set_level(id, 0); break;
    case 7: mb_host_window_set_level(id, 1); break;
    case 8:
      mb_host_window_set_level(-1, 1);
      mb_host_window_set_level(id, 4);
      mb_host_window_set_level(id, 1);
      break;
    case 9: mb_host_window_set_visible(id, 0); break;
    case 11:
      mb_host_windows(3, id, NULL);
      mb_host_window_set_level(id, 1);
      break;
    case 13: mb_host_exit(0); break;
  }
  return G_SOURCE_CONTINUE;
}

// Send both requests in one batch on a bare X server. No intervening frame
// should be necessary for a window manager close to keep the new size.
static int configured, notified;
static gboolean observe(GdkDisplay *display, XEvent *event, gpointer data) {
  if (event->type == ConfigureNotify && event->xconfigure.window == (Window)(uintptr_t)data) {
    configured++;
    fprintf(stderr, "ConfigureNotify %dx%d\n", event->xconfigure.width, event->xconfigure.height);
  }
  return FALSE;
}

static void changed(GtkWindow *win, GParamSpec *spec, gpointer data) { notified++; }

static gboolean finish(gpointer data) {
  mb_host_exit(0);
  return G_SOURCE_REMOVE;
}

static gboolean on_close(GtkWindow *win, gpointer data) {
  int w, h;
  gtk_window_get_default_size(win, &w, &h);
  fprintf(stderr, "close-request: GTK %dx%d after %d configure, %d default-size notifications\n",
          w, h, configured, notified);
  assert(configured > 0);
  g_idle_add(finish, NULL);
  return FALSE;
}

static void resize_close(GdkFrameClock *clock, gpointer data) {
  g_signal_handlers_disconnect_by_func(clock, resize_close, data);
  GdkSurface *s = gtk_native_get_surface(GTK_NATIVE(window));
  GdkDisplay *display = gdk_surface_get_display(s);
  Display *d = gdk_x11_display_get_xdisplay(display);
  Window x = gdk_x11_surface_get_xid(s);
  int scale = gdk_surface_get_scale_factor(s);
  int w, h;
  gtk_window_get_default_size(window, &w, &h);
  int width = (gdk_surface_get_width(s) - w + 760) * scale;
  int height = (gdk_surface_get_height(s) - h + 460) * scale;
  XEvent event = {0};
  event.xclient.type = ClientMessage;
  event.xclient.window = x;
  event.xclient.format = 32;
  event.xclient.message_type = XInternAtom(d, "WM_PROTOCOLS", False);
  event.xclient.data.l[0] = XInternAtom(d, "WM_DELETE_WINDOW", False);
  event.xclient.data.l[1] = CurrentTime;
  g_signal_connect(display, "xevent", G_CALLBACK(observe), (gpointer)(uintptr_t)x);
  g_signal_connect(window, "notify::default-width", G_CALLBACK(changed), NULL);
  g_signal_connect(window, "notify::default-height", G_CALLBACK(changed), NULL);
  g_signal_connect(window, "close-request", G_CALLBACK(on_close), NULL);
  fprintf(stderr, "resize-close: GTK %dx%d, X request %dx%d, scale %d\n", w, h, width, height, scale);
  XResizeWindow(d, x, width - (scale - 1), height - (scale - 1));
  XSendEvent(d, x, False, NoEventMask, &event);
  XFlush(d);
}
G_GNUC_END_IGNORE_DEPRECATIONS

static void mapped(GdkFrameClock *clock, gpointer data) {
  GtkWidget *widget = GTK_WIDGET(window);
  GtkWidget *canvas = gtk_widget_get_last_child(gtk_window_get_child(window));
  GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(window));
  GdkMonitor *monitor = gdk_display_get_monitor_at_surface(gdk_surface_get_display(surface), surface);
  GdkRectangle bounds;
  gdk_monitor_get_geometry(monitor, &bounds);
  int mw, mh, cw, ch;
  gtk_widget_measure(widget, GTK_ORIENTATION_HORIZONTAL, -1, &mw, NULL, NULL, NULL);
  gtk_widget_measure(widget, GTK_ORIENTATION_VERTICAL, -1, &mh, NULL, NULL, NULL);
  gtk_widget_get_size_request(canvas, &cw, &ch);
  int w = gtk_widget_get_width(canvas), h = gtk_widget_get_height(canvas);
  fprintf(stderr, "%s: monitor %dx%d, surface %dx%d, minimum %dx%d, canvas %dx%d (request %dx%d)\n",
          phase, bounds.width, bounds.height, gdk_surface_get_width(surface), gdk_surface_get_height(surface),
          mw, mh, w, h, cw, ch);
  assert(gtk_widget_get_mapped(canvas) && GTK_IS_GL_AREA(canvas));
  assert(gdk_surface_get_width(surface) <= bounds.width && gdk_surface_get_height(surface) <= bounds.height);
  if (!strcmp(phase, "minimum")) {
    assert(cw == 700 && ch == 450);
    check_size(window, mw, mh);
  } else {
    check_size(window, bounds.width, bounds.height);
    if (!strcmp(phase, "oversize")) assert(mw == bounds.width && mh == bounds.height);
  }
  if (strcmp(phase, "small")) assert(w == cw && h == ch);
  mb_host_exit(0);
}

// INVAR_WIN (and window_setup's size) is the first window's drawing area, whatever its frame: with an inset
// window's empty title bar and GTK's decorations, or GTK's own title bar, or none. The person can still make it as
// small as its minimum.
static int area_w, area_h, area_min_w, area_min_h, area_shrunk;

static GtkWindow *primary(void) {
  GListModel *list = gtk_window_get_toplevels();
  for (guint i = 0; i < g_list_model_get_n_items(list); i++) {
    GtkWindow *win = g_list_model_get_item(list, i);
    g_object_unref(win);
    if (!g_strcmp0(gtk_window_get_title(win), "Primary")) return win;
  }
  abort();
}

static gboolean area_check(gpointer data) {
  GtkWindow *win = primary();
  GtkWidget *canvas = gtk_widget_get_last_child(gtk_window_get_child(win));
  int w = gtk_widget_get_width(canvas), h = gtk_widget_get_height(canvas), dw, dh, cw, ch;
  gtk_window_get_default_size(win, &dw, &dh);
  gtk_widget_get_size_request(canvas, &cw, &ch);
  fprintf(stderr, "%s: window %dx%d (default %dx%d), area %dx%d (request %dx%d), last frame %dx%d of %d\n", phase,
          gtk_widget_get_width(GTK_WIDGET(win)), gtk_widget_get_height(GTK_WIDGET(win)), dw, dh, w, h, cw, ch,
          frame_w, frame_h, frames);
  // (its minimum the app's, never the size it was opened at)
  assert(cw == (area_min_w ? area_min_w : -1) && ch == (area_min_h ? area_min_h : -1));
  if (!area_shrunk) {
    assert(w == area_w && h == area_h);
    assert(frame_w == area_w && frame_h == area_h);
    if (!area_min_w) {
      mb_host_exit(0);
      return G_SOURCE_REMOVE;
    }
    // down to its minimum: the window's own, measured
    int mw, mh;
    gtk_widget_measure(GTK_WIDGET(win), GTK_ORIENTATION_HORIZONTAL, -1, &mw, NULL, NULL, NULL);
    gtk_widget_measure(GTK_WIDGET(win), GTK_ORIENTATION_VERTICAL, -1, &mh, NULL, NULL, NULL);
    gtk_window_set_default_size(win, mw, mh);
    area_shrunk = 1;
    return G_SOURCE_CONTINUE;
  }
  assert(w == area_min_w && h == area_min_h);
  assert(frame_w == area_min_w && frame_h == area_min_h);
  mb_host_exit(0);
  return G_SOURCE_REMOVE;
}

static void area_mapped(GtkWidget *win, gpointer data) {
  fprintf(stderr, "%s: mapped after %d frames (last %dx%d)\n", phase, frames, frame_w, frame_h);
  g_timeout_add(500, area_check, NULL);
}

static gboolean area_show(gpointer data) {
  // held: drawn meanwhile at the size it is to have
  fprintf(stderr, "%s: held, %d frames (last %dx%d)\n", phase, frames, frame_w, frame_h);
  assert(frames > 0 && frame_w == area_w && frame_h == area_h);
  mb_host_window_show();
  mb_host_request_frame();  // (shown as the next frame ends)
  return G_SOURCE_REMOVE;
}

static void area_begin(void) {
  GtkWindow *win = primary();
  if (gtk_widget_get_mapped(GTK_WIDGET(win))) area_mapped(GTK_WIDGET(win), NULL);
  else g_signal_connect(win, "map", G_CALLBACK(area_mapped), NULL);
  if (!strcmp(phase, "area-held")) g_timeout_add(300, area_show, NULL);
}

static void x11_root_pos(GtkWindow *win, int *out_x, int *out_y) {
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(win));
  assert(surf && GDK_IS_X11_SURFACE(surf));
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *dpy = gdk_x11_display_get_xdisplay(gdk_surface_get_display(surf));
  Window xid = gdk_x11_surface_get_xid(surf);
  Window root = gdk_x11_display_get_xrootwindow(gdk_surface_get_display(surf));
  G_GNUC_END_IGNORE_DEPRECATIONS
  Window child = 0;
  int rx = 0, ry = 0;
  assert(XTranslateCoordinates(dpy, xid, root, 0, 0, &rx, &ry, &child));
  *out_x = rx;
  *out_y = ry;
}

static void x11_move_resize(GtkWindow *win, int x, int y, int w, int h) {
  GdkSurface *surf = gtk_native_get_surface(GTK_NATIVE(win));
  assert(surf && GDK_IS_X11_SURFACE(surf));
  G_GNUC_BEGIN_IGNORE_DEPRECATIONS
  Display *dpy = gdk_x11_display_get_xdisplay(gdk_surface_get_display(surf));
  Window xid = gdk_x11_surface_get_xid(surf);
  G_GNUC_END_IGNORE_DEPRECATIONS
  XMoveResizeWindow(dpy, xid, x, y, (unsigned int)w, (unsigned int)h);
  XSync(dpy, False);
}

static GtkWindow *primary_window(void) {
  GListModel *list = gtk_window_get_toplevels();
  assert(g_list_model_get_n_items(list) >= 1);
  GtkWindow *win = g_list_model_get_item(list, 0);
  g_object_unref(win);
  return win;
}

static int place_step;
static GtkWindow *place_primary, *place_role;

static gboolean place_tick(gpointer unused) {
  (void)unused;
  if (!strcmp(phase, "place-save")) {
    if (place_step == 0) {
      place_primary = primary_window();
      place_role = open_role("placed", "", 340, 260);
      place_step = 1;
      return G_SOURCE_CONTINUE;
    }
    if (place_step == 1) {
      x11_move_resize(place_primary, 200, 120, 1040, 620);
      x11_move_resize(place_role, 380, 260, 520, 340);
      place_step = 2;
      return G_SOURCE_CONTINUE;
    }
    if (place_step == 2) {
      int px = 0, py = 0, rx = 0, ry = 0;
      x11_root_pos(place_primary, &px, &py);
      x11_root_pos(place_role, &rx, &ry);
      fprintf(stderr, "place-save: primary=(%d,%d) role=(%d,%d)\n", px, py, rx, ry);
      check_size(place_primary, 1040, 620);
      check_size(place_role, 520, 340);
      gtk_window_close(place_role);
      place_step = 3;
      return G_SOURCE_CONTINUE;
    }
    mb_host_exit(0);
    return G_SOURCE_REMOVE;
  }
  if (!strcmp(phase, "place-reopen")) {
    if (place_step == 0) {
      place_primary = primary_window();
      place_role = open_role("placed", "", 520, 340);
      place_step = 1;
      return G_SOURCE_CONTINUE;
    }
    int px = 0, py = 0, rx = 0, ry = 0;
    x11_root_pos(place_primary, &px, &py);
    x11_root_pos(place_role, &rx, &ry);
    fprintf(stderr, "place-reopen: primary=(%d,%d) role=(%d,%d)\n", px, py, rx, ry);
    check_size(place_primary, 1040, 620);
    check_size(place_role, 520, 340);
    assert(px >= 198 && px <= 210 && py >= 120 && py <= 160);
    assert(rx >= 378 && rx <= 390 && ry >= 258 && ry <= 290);
    mb_host_exit(0);
    return G_SOURCE_REMOVE;
  }
  if (!strcmp(phase, "place-set-frame")) {
    if (place_step == 0) {
      place_primary = primary_window();
      mb_host_window_set_frame(0, 60, 80, 700, 420);
      mb_host_window_show();
      mb_host_request_frame();
      place_step = 1;
      return G_SOURCE_CONTINUE;
    }
    if (!gtk_widget_get_mapped(GTK_WIDGET(place_primary))) return G_SOURCE_CONTINUE;
    if (place_step == 1) {
      place_step = 2;
      return G_SOURCE_CONTINUE;
    }
    int px = 0, py = 0;
    x11_root_pos(place_primary, &px, &py);
    fprintf(stderr, "place-set-frame: primary=(%d,%d)\n", px, py);
    assert(px >= 58 && px <= 70 && py >= 80 && py <= 115);
    mb_host_exit(0);
    return G_SOURCE_REMOVE;
  }
  if (!strcmp(phase, "place-max-save")) {
    if (place_step == 0) {
      place_primary = primary_window();
      // Keep a secondary window open so close-request on the primary routes through
      // linux_life.h on_close -> put_away() instead of exiting immediately.
      place_role = open_role("", "", 340, 260);
      gtk_window_maximize(place_primary);
      place_step = 1;
      return G_SOURCE_CONTINUE;
    }
    if (place_step == 1) {
      if (!gtk_window_is_maximized(place_primary) || !gtk_widget_get_mapped(GTK_WIDGET(place_role)))
        return G_SOURCE_CONTINUE;
      gtk_window_close(place_primary);
      place_step = 2;
      return G_SOURCE_CONTINUE;
    }
    assert(!gtk_widget_get_visible(GTK_WIDGET(place_primary)));
    mb_host_exit(0);
    return G_SOURCE_REMOVE;
  }
  if (!strcmp(phase, "place-max-reopen") ||
      !strcmp(phase, "place-max-reopen-held") ||
      !strcmp(phase, "place-max-reopen-hidden")) {
    place_primary = primary_window();
    if (place_step == 0 && (!strcmp(phase, "place-max-reopen-held") || !strcmp(phase, "place-max-reopen-hidden"))) {
      mb_host_window_show();
      mb_host_request_frame();
      place_step = 1;
      return G_SOURCE_CONTINUE;
    }
    if (!gtk_window_is_maximized(place_primary)) {
      if (++place_step < 25) return G_SOURCE_CONTINUE;
    }
    fprintf(stderr, "%s: maximized=%d\n", phase, gtk_window_is_maximized(place_primary));
    assert(gtk_window_is_maximized(place_primary));
    mb_host_exit(0);
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_REMOVE;
}

static gboolean exercise(gpointer unused) {
  if (!strncmp(phase, "place-", 6)) {
    g_timeout_add(150, place_tick, NULL);
    return G_SOURCE_REMOVE;
  }
  if (!strncmp(phase, "area-", 5)) {
    area_begin();
    return G_SOURCE_REMOVE;
  }
  if (!strcmp(phase, "reuse-close")) {
    g_set_weak_pointer(&window, open_role("", "", 340, 260));
    old_id = wid;
    mb_host_set_outside(reuse_outside);
    g_signal_connect(gtk_widget_get_frame_clock(GTK_WIDGET(window)), "after-paint", G_CALLBACK(reuse_painted), NULL);
    return G_SOURCE_REMOVE;
  }
  if (!strcmp(phase, "ask-close")) {
    g_set_weak_pointer(&window, open_role("", "", 340, 260));
    mb_host_set_window_close(ask_close);
    g_signal_connect(gtk_widget_get_frame_clock(GTK_WIDGET(window)), "after-paint", G_CALLBACK(ask_painted), NULL);
    return G_SOURCE_REMOVE;
  }
  if (!strcmp(phase, "busy-close")) {
    busy_close();
    return G_SOURCE_REMOVE;
  }
  if (!strcmp(phase, "levels")) {
    g_timeout_add(20, check_levels, NULL);
    return G_SOURCE_REMOVE;
  } else if (!strcmp(phase, "fast")) {
    assert(!mb_host_windows(18, 0, NULL));  // bare X server
    fprintf(stderr, "X11 without WM: levels unsupported\n");
    window = open_role("quick", "", 340, 260);
    GdkFrameClock *clock = gtk_widget_get_frame_clock(GTK_WIDGET(window));
    g_signal_connect(clock, "after-paint", G_CALLBACK(resize_close), NULL);
    return G_SOURCE_REMOVE;
  } else if (!strcmp(phase, "reopen")) {
    open_role("quick", "", 760, 460);
  } else if (!strcmp(phase, "large")) {
    gtk_window_set_default_size(open_role("large", "", 340, 260), 1260, 760);
  } else if (!strcmp(phase, "minimum") || !strcmp(phase, "oversize") || !strcmp(phase, "small")) {
    if (!strcmp(phase, "small")) window = open_role("large", "", 800, 500);
    else if (!strcmp(phase, "minimum")) window = open_role("one", ",\"minW\":700,\"minH\":450", -1, -1);
    else window = open_role("one", ",\"minW\":2000,\"minH\":2000", 1600, 1000);
    g_signal_connect(gtk_widget_get_frame_clock(GTK_WIDGET(window)), "after-paint", G_CALLBACK(mapped), NULL);
    return G_SOURCE_REMOVE;
  } else if (!strcmp(phase, "save")) {
    GtkWindow *first = open_role("one", "", 340, 260);
    gtk_window_set_default_size(first, 540, 360);
    GtkWindow *second = open_role("one", "", 540, 360);
    gtk_window_set_default_size(second, 620, 410);
    gtk_window_close(first);
    check_size(second, 620, 410);
    open_role("one", ",\"x\":12", 340, 260);
    open_role("one", ",\"y\":12", 340, 260);
    open_role("one", ",\"panel\":true", 340, 260);
    open_role("one", ",\"borderless\":true", 340, 260);
    open_role("one", "", 620, 410);
    mb_host_windows(3, wid, NULL);
    gtk_window_close(second);
    open_role("one", "", 620, 410);
    mb_host_windows(3, wid, NULL);
    GtkWindow *other = open_role("two", "", 340, 260);
    gtk_window_set_default_size(other, 510, 310);
    // Quit with the other role open and the last close still pending.
  } else if (!strcmp(phase, "verify")) {
    open_role("one", "", 620, 410);
    open_role("two", "", 510, 310);
    open_role("one", ",\"minW\":440,\"minH\":320", 620, 410);
  } else if (!strcmp(phase, "default")) {
    GtkWindow *first = open_role("one", "", 340, 260);
    gtk_window_set_default_size(first, 450, 300);
    mb_host_windows(3, wid, NULL);
    open_role("one", "", 450, 300);
  } else {
    window = open_role("one", "", 620, 410);
    GdkToplevelState state;
    if (!strcmp(phase, "maximize")) {
      state = GDK_TOPLEVEL_STATE_MAXIMIZED;
      gtk_window_maximize(window);
    } else if (!strcmp(phase, "fullscreen")) {
      state = GDK_TOPLEVEL_STATE_FULLSCREEN;
      gtk_window_fullscreen(window);
    } else {
      state = GDK_TOPLEVEL_STATE_MINIMIZED;
      gtk_window_minimize(window);
    }
    g_timeout_add(20, in_state, GUINT_TO_POINTER(state));
    return G_SOURCE_REMOVE;
  }
  mb_host_exit(0);
  return G_SOURCE_REMOVE;
}

static gboolean timed_out(gpointer unused) {
  fprintf(stderr, "timeout waiting for GTK phase %s\n", phase);
  exit(1);
}

int main(int argc, char **argv) {
  assert(argc == 2 && getenv("XDG_STATE_HOME"));
  phase = argv[1];
  g_timeout_add_seconds(8, timed_out, NULL);
  if (!strncmp(phase, "area-", 5)) {
    // INVAR_WIN=<w>x<h> the area's size; the app's own (window_setup) where it is not set
    const char *size = getenv("INVAR_WIN");
    area_w = 640, area_h = 480;
    if (size) assert(sscanf(size, "%dx%d", &area_w, &area_h) == 2);
    int inset = strcmp(phase, "area-framed") != 0;
    if (!strcmp(phase, "area-min")) area_min_w = 300, area_min_h = 400;
    mb_host_window_setup(area_min_w, area_min_h, 640, 480, inset);
    if (!strcmp(phase, "area-held")) mb_host_window_hold();
  } else if (!strcmp(phase, "place-max-reopen-held") || !strcmp(phase, "place-set-frame")) {
    mb_host_window_hold();
  } else if (!strcmp(phase, "place-max-reopen-hidden")) {
    mb_host_window_hide();
  }
  g_idle_add(exercise, NULL);
  mb_host_run(pion_mb_str_from_utf8("Primary", 7), frame, pointer, wheel, key, text);
  return 1;
}
