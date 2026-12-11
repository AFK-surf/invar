// The system's idle seconds on Linux (hostapi::system_idle_seconds), asked of what the session has, in turn; -1 when
// none says (a Wayland session other than GNOME's, KDE's among them, says none):
//   1. GNOME's idle monitor on the session bus (org.gnome.Mutter.IdleMonitor GetIdletime: ms; GNOME on Wayland and on
//      X11). The bus is asked only where one is known to be there (DBUS_SESSION_BUS_ADDRESS, or $XDG_RUNTIME_DIR/bus),
//      so a machine without one (a headless runner) fails at once and never autolaunches one. The call is
//      synchronous on the shared connection, which GDBus allows from any thread (it waits on no main context, the
//      GTK loop's included), and bounded to 200 ms; connecting to the bus the first time (g_bus_get_sync) is not.
//   2. On an X11 session only (never on Wayland: WAYLAND_DISPLAY set or XDG_SESSION_TYPE=wayland, where the X server
//      is XWayland's and sees only its own clients' input, so a person typing in a Wayland window would read as
//      away), the X screen saver extension (XScreenSaverQueryInfo: ms) on a display opened for the ask and closed
//      after it (no connection kept), libX11 and libXss loaded when first needed (no link-time dependency). Its
//      opening has no time bound of its own: an X server that does not answer holds this ask as it holds the app's
//      windows.
// Nothing of the windows'. Included by linux_app.c and its test (packages/host/tests/linux_idle_test.c).

#ifndef MB_LINUX_IDLE_H
#define MB_LINUX_IDLE_H

#include <dlfcn.h>
#include <gio/gio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define MB_LINUX_IDLE_ASK_MS 200

// (whether a session bus is known to be there: its address said, or the user's bus socket in its usual place)
static int mb_linux_idle_bus_there(void) {
  const char *a = getenv("DBUS_SESSION_BUS_ADDRESS");
  if (a && *a) return 1;
  const char *rt = getenv("XDG_RUNTIME_DIR");
  if (!rt || !*rt) return 0;
  char path[4096];
  if (snprintf(path, sizeof(path), "%s/bus", rt) >= (int)sizeof(path)) return 0;
  struct stat st;
  return stat(path, &st) == 0 && S_ISSOCK(st.st_mode);
}

// (1: GNOME's idle monitor; -1 when there is none, or it does not answer in time)
static double mb_linux_idle_mutter(void) {
  if (!mb_linux_idle_bus_there()) return -1.0;
  GError *err = NULL;
  GDBusConnection *c = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &err);
  g_clear_error(&err);
  if (!c) return -1.0;
  GVariant *r = g_dbus_connection_call_sync(c, "org.gnome.Mutter.IdleMonitor", "/org/gnome/Mutter/IdleMonitor/Core",
                                            "org.gnome.Mutter.IdleMonitor", "GetIdletime", NULL, G_VARIANT_TYPE("(t)"),
                                            G_DBUS_CALL_FLAGS_NO_AUTO_START, MB_LINUX_IDLE_ASK_MS, NULL, &err);
  g_clear_error(&err);
  g_object_unref(c);
  if (!r) return -1.0;
  guint64 ms = 0;
  g_variant_get(r, "(t)", &ms);
  g_variant_unref(r);
  return (double)ms / 1000.0;
}

// (Xlib and the screen saver extension, as much of them as the ask needs)
typedef struct {
  unsigned long window;
  int state;
  int kind;
  unsigned long til_or_since;
  unsigned long idle;
  unsigned long event_mask;
} mb_xss_info;

typedef struct {
  int tried, ok;
  void *(*open_display)(const char *);
  int (*close_display)(void *);
  unsigned long (*default_root)(void *);
  int (*free_)(void *);
  int (*query_extension)(void *, int *, int *);
  mb_xss_info *(*alloc_info)(void);
  int (*query_info)(void *, unsigned long, mb_xss_info *);
} mb_linux_idle_x;

static GMutex mb_linux_idle_x_lock;
static mb_linux_idle_x mb_linux_idle_xlib;

static int mb_linux_idle_x_load(void) {
  mb_linux_idle_x *x = &mb_linux_idle_xlib;
  if (x->tried) return x->ok;
  x->tried = 1;
  void *x11 = dlopen("libX11.so.6", RTLD_NOW | RTLD_LOCAL);
  void *xss = x11 ? dlopen("libXss.so.1", RTLD_NOW | RTLD_LOCAL) : NULL;
  if (!xss) return 0;
  x->open_display = (void *(*)(const char *))dlsym(x11, "XOpenDisplay");
  x->close_display = (int (*)(void *))dlsym(x11, "XCloseDisplay");
  x->default_root = (unsigned long (*)(void *))dlsym(x11, "XDefaultRootWindow");
  x->free_ = (int (*)(void *))dlsym(x11, "XFree");
  x->query_extension = (int (*)(void *, int *, int *))dlsym(xss, "XScreenSaverQueryExtension");
  x->alloc_info = (mb_xss_info * (*)(void)) dlsym(xss, "XScreenSaverAllocInfo");
  x->query_info = (int (*)(void *, unsigned long, mb_xss_info *))dlsym(xss, "XScreenSaverQueryInfo");
  x->ok = x->open_display && x->close_display && x->default_root && x->free_ && x->query_extension && x->alloc_info &&
          x->query_info;
  return x->ok;
}

// (whether this session's X server may be asked: an X11 session's, a display named; never a Wayland session's, by its
// XDG_SESSION_TYPE or its WAYLAND_DISPLAY, whatever DISPLAY says: XWayland sees only its own clients' input)
static int mb_linux_idle_x11_allowed(const char *session_type, const char *wayland_display, const char *display) {
  if (session_type && strcmp(session_type, "wayland") == 0) return 0;
  if (wayland_display && *wayland_display) return 0;
  return display && *display;
}

// (2: the X screen saver extension, on an X11 session alone; -1 elsewhere or when it cannot be asked)
static double mb_linux_idle_x11(void) {
  if (!mb_linux_idle_x11_allowed(getenv("XDG_SESSION_TYPE"), getenv("WAYLAND_DISPLAY"), getenv("DISPLAY")))
    return -1.0;
  double out = -1.0;
  g_mutex_lock(&mb_linux_idle_x_lock);
  if (mb_linux_idle_x_load()) {
    mb_linux_idle_x *x = &mb_linux_idle_xlib;
    void *d = x->open_display(NULL);
    if (d) {
      int ev = 0, er = 0;
      if (x->query_extension(d, &ev, &er)) {
        mb_xss_info *info = x->alloc_info();
        if (info) {
          if (x->query_info(d, x->default_root(d), info)) out = (double)info->idle / 1000.0;
          x->free_(info);
        }
      }
      x->close_display(d);
    }
  }
  g_mutex_unlock(&mb_linux_idle_x_lock);
  return out;
}

static double mb_linux_system_idle_seconds(void) {
  double s = mb_linux_idle_mutter();
  if (s >= 0.0) return s;
  return mb_linux_idle_x11();
}

#endif
