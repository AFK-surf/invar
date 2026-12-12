// Run each phase in a fresh GTK process under a private X server and state directory.
#include <gtk/gtk.h>
#include <gdk/x11/gdkx.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "linux.h"

extern void mb_host_run(moonbit_string_t, mb_frame_fn, mb_pointer_fn, mb_wheel_fn, mb_key_fn, mb_text_fn);
extern int32_t mb_host_windows(int32_t, int32_t, moonbit_string_t);
extern void mb_host_window_set_level(int32_t, int32_t);
extern void mb_host_window_set_visible(int32_t, int32_t);
extern void mb_host_exit(int32_t);
extern void mb_host_present(float *, int32_t, double, double, double);

static void pointer(int32_t kind, double x, double y, int32_t id) {}
static void wheel(double x, double y, double a, double b, int32_t phase) {}
static void key(int32_t k, int32_t mods) {}
static void text(int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {}
static void frame(double w, double h, double scale, double time) {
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
    GtkWindow *hidden = open_role("", ",\"visible\":false", 340, 260);
    id = wid;
    mb_host_window_set_level(id, 1);
    mb_host_window_set_visible(id, 1);
    target = xid(hidden);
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

static gboolean exercise(gpointer unused) {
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
  g_idle_add(exercise, NULL);
  mb_host_run(pion_mb_str_from_utf8("Primary", 7), frame, pointer, wheel, key, text);
  return 1;
}
