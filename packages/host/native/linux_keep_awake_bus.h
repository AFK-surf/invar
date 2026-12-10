// The display kept on on Linux, on the session bus: linux_keep_awake.h's calls made with GDBus, each one async on the
// thread's main context (the GTK main loop: nothing waits on the bus, every error let go of quietly). Included by
// linux_device.h (mb_host_keep_awake) and by its test (packages/host/tests/linux_keep_awake_bus_test.c, against a
// screen saver of its own on a private bus).

#ifndef MB_LINUX_KEEP_AWAKE_BUS_H
#define MB_LINUX_KEEP_AWAKE_BUS_H

#include <gio/gio.h>

#include "linux_keep_awake.h"

static mb_keep_awake keep_awake;
static GDBusConnection *keep_awake_conn;
static const char *(*keep_awake_app)(void);  // the app's name, asked as Inhibit is ("" or none: "Invar")

static void keep_awake_bus_got(GObject *src, GAsyncResult *res, gpointer user) {
  (void)src, (void)user;
  GError *err = NULL;
  GDBusConnection *c = g_bus_get_finish(res, &err);
  g_clear_error(&err);
  if (c) {
    g_clear_object(&keep_awake_conn);
    keep_awake_conn = c;
  }
  mb_keep_awake_bus_got(&keep_awake, c != NULL);
}

static void keep_awake_bus_get(mb_keep_awake *k) {
  (void)k;
  g_bus_get(G_BUS_TYPE_SESSION, NULL, keep_awake_bus_got, NULL);
}

static void keep_awake_inhibited(GObject *src, GAsyncResult *res, gpointer user) {
  (void)user;
  GError *err = NULL;
  GVariant *r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &err);
  g_clear_error(&err);
  guint32 cookie = 0;
  if (r) {
    g_variant_get(r, "(u)", &cookie);
    g_variant_unref(r);
  }
  mb_keep_awake_inhibited(&keep_awake, r != NULL, cookie);
}

static void keep_awake_inhibit(mb_keep_awake *k) {
  (void)k;
  const char *name = keep_awake_app ? keep_awake_app() : NULL;
  g_dbus_connection_call(keep_awake_conn, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                         "org.freedesktop.ScreenSaver", "Inhibit",
                         g_variant_new("(ss)", name && *name ? name : "Invar", "Keep display awake"),
                         G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, 10000, NULL, keep_awake_inhibited, NULL);
}

static void keep_awake_uninhibit(mb_keep_awake *k, uint32_t cookie) {
  (void)k;
  if (!keep_awake_conn) return;
  // (no answer waited for: an inhibition is gone with its connection anyway)
  g_dbus_connection_call(keep_awake_conn, "org.freedesktop.ScreenSaver", "/org/freedesktop/ScreenSaver",
                         "org.freedesktop.ScreenSaver", "UnInhibit", g_variant_new("(u)", (guint32)cookie), NULL,
                         G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
}

static const mb_keep_awake_calls keep_awake_calls = {keep_awake_bus_get, keep_awake_inhibit, keep_awake_uninhibit};

// keep_awake(on), `app` the app's name as Inhibit is asked: on the thread whose main context answers it.
static void keep_awake_on(int32_t on, const char *(*app)(void)) {
  keep_awake_app = app;
  if (!keep_awake.calls) mb_keep_awake_init(&keep_awake, &keep_awake_calls, NULL);
  mb_keep_awake_set(&keep_awake, on);
}

#endif
