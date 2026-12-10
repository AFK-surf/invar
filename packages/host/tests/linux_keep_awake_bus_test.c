// The display kept on on Linux, on a real bus (packages/host/native/linux_keep_awake_bus.h): no session bus at all, then
// a private one (GTestDBus) with no screen saver on it, then one of the test's own answering Inhibit / UnInhibit. Each
// way it is asked is answered on the main loop alone; none of them waits, fails loudly or leaves an inhibition
// behind (let go of at once, or let go while Inhibit is on its way), and each failure is tried again as it is next
// asked. Without dbus-daemon (where it would run its private bus) it says so and passes.
#include <gio/gio.h>
#include <stdio.h>
#include <string.h>

#include "linux_keep_awake_bus.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static const char *test_app(void) { return "Keep Awake Test"; }
static const char *no_app(void) { return ""; }

// ---- the screen saver of the test's own ----

static int ss_active, ss_inhibits, ss_uninhibits;
static guint32 ss_next = 100;
static char ss_app[64], ss_reason[64];

static const char ss_xml[] =
    "<node><interface name='org.freedesktop.ScreenSaver'>"
    "<method name='Inhibit'><arg type='s' direction='in'/><arg type='s' direction='in'/>"
    "<arg type='u' direction='out'/></method>"
    "<method name='UnInhibit'><arg type='u' direction='in'/></method>"
    "</interface></node>";

static void ss_call(GDBusConnection *c, const gchar *sender, const gchar *path, const gchar *iface,
                    const gchar *method, GVariant *params, GDBusMethodInvocation *inv, gpointer user) {
  (void)c, (void)sender, (void)path, (void)iface, (void)user;
  if (!strcmp(method, "Inhibit")) {
    const char *app = NULL, *reason = NULL;
    g_variant_get(params, "(&s&s)", &app, &reason);
    g_strlcpy(ss_app, app, sizeof ss_app);
    g_strlcpy(ss_reason, reason, sizeof ss_reason);
    ss_inhibits++;
    ss_active++;
    g_dbus_method_invocation_return_value(inv, g_variant_new("(u)", ss_next++));
  } else {
    ss_uninhibits++;
    ss_active--;
    g_dbus_method_invocation_return_value(inv, NULL);
  }
}

static const GDBusInterfaceVTable ss_vtable = {ss_call, NULL, NULL, {0}};

// ---- the main loop turned till `done` (or 5 s) ----

static int spin_till(int (*done)(void)) {
  gint64 end = g_get_monotonic_time() + 5 * G_TIME_SPAN_SECOND;
  while (!done() && g_get_monotonic_time() < end) g_main_context_iteration(NULL, FALSE), g_usleep(1000);
  return done();
}
static int settled(void) { return !keep_awake.busy; }
static int held_and_seen(void) { return keep_awake.held && ss_active == 1; }
static int none_seen(void) { return !keep_awake.busy && ss_active == 0 && ss_uninhibits >= ss_inhibits; }

// A while of the main loop's, for what must not come.
static void spin_ms(int ms) {
  gint64 end = g_get_monotonic_time() + ms * 1000;
  while (g_get_monotonic_time() < end) g_main_context_iteration(NULL, FALSE), g_usleep(1000);
}

int main(void) {
  if (!g_find_program_in_path("dbus-daemon")) {
    printf("linux_keep_awake_bus_test: no dbus-daemon, skipped\n");
    return 0;
  }
  // (no session bus: nothing held, the call answered quietly, nothing retried by itself)
  g_setenv("DBUS_SESSION_BUS_ADDRESS", "unix:path=/nonexistent/keep-awake-test-bus", TRUE);
  keep_awake_on(1, test_app);
  CHECK(spin_till(settled));
  CHECK(!keep_awake.held && !keep_awake.bus && !keep_awake_conn);

  GTestDBus *bus = g_test_dbus_new(G_TEST_DBUS_NONE);
  g_test_dbus_up(bus);

  // (a bus with no screen saver on it: asked again, it gets the bus, Inhibit fails quietly)
  keep_awake_on(1, test_app);
  CHECK(spin_till(settled));
  CHECK(!keep_awake.held && keep_awake_conn != NULL);
  keep_awake_on(0, test_app);
  CHECK(!keep_awake.busy && !keep_awake.held);

  // (the screen saver come, on a connection of its own)
  GError *err = NULL;
  GDBusConnection *ss = g_dbus_connection_new_for_address_sync(
      g_test_dbus_get_bus_address(bus),
      G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT | G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION, NULL, NULL, &err);
  CHECK(ss != NULL);
  if (!ss) {
    fprintf(stderr, "the screen saver's connection: %s\n", err ? err->message : "?");
    return 1;
  }
  GDBusNodeInfo *node = g_dbus_node_info_new_for_xml(ss_xml, NULL);
  guint reg = g_dbus_connection_register_object(ss, "/org/freedesktop/ScreenSaver", node->interfaces[0], &ss_vtable,
                                                NULL, NULL, &err);
  CHECK(reg != 0);
  GVariant *owned = g_dbus_connection_call_sync(ss, "org.freedesktop.DBus", "/org/freedesktop/DBus",
                                                "org.freedesktop.DBus", "RequestName",
                                                g_variant_new("(su)", "org.freedesktop.ScreenSaver", 4u),
                                                G_VARIANT_TYPE("(u)"), G_DBUS_CALL_FLAGS_NONE, -1, NULL, &err);
  CHECK(owned != NULL);
  if (owned) g_variant_unref(owned);

  // (kept on: one Inhibit, its app and its reason as said; kept on again, nothing more)
  keep_awake_on(1, test_app);
  keep_awake_on(1, test_app);
  CHECK(spin_till(held_and_seen));
  CHECK(ss_inhibits == 1 && !strcmp(ss_app, "Keep Awake Test") && !strcmp(ss_reason, "Keep display awake"));
  keep_awake_on(1, test_app);
  spin_ms(50);
  CHECK(ss_inhibits == 1 && ss_active == 1);

  // (let go: its cookie let go of; let go again, nothing more)
  keep_awake_on(0, test_app);
  keep_awake_on(0, test_app);
  CHECK(spin_till(none_seen));
  spin_ms(50);
  CHECK(ss_inhibits == 1 && ss_uninhibits == 1 && ss_active == 0);

  // (let go while Inhibit is on its way: the cookie let go of as it comes, none left behind)
  keep_awake_on(1, test_app);
  CHECK(keep_awake.busy);
  keep_awake_on(0, test_app);
  CHECK(spin_till(none_seen));
  spin_ms(50);
  CHECK(ss_inhibits == 2 && ss_uninhibits == 2 && ss_active == 0 && !keep_awake.held);

  // (1 -> 0 -> 1 while on its way: held once, at the end)
  keep_awake_on(1, test_app);
  keep_awake_on(0, test_app);
  keep_awake_on(1, test_app);
  CHECK(spin_till(held_and_seen));
  spin_ms(50);
  CHECK(ss_inhibits == 3 && ss_active == 1);
  keep_awake_on(0, test_app);
  CHECK(spin_till(none_seen));

  // (no name of its own: "Invar")
  keep_awake_on(1, no_app);
  CHECK(spin_till(held_and_seen));
  CHECK(!strcmp(ss_app, "Invar"));
  keep_awake_on(0, no_app);
  CHECK(spin_till(none_seen));

  g_dbus_connection_unregister_object(ss, reg);
  g_dbus_node_info_unref(node);
  g_object_unref(ss);
  g_clear_object(&keep_awake_conn);
  g_test_dbus_down(bus);
  g_object_unref(bus);
  if (failed) return 1;
  printf("linux_keep_awake_bus_test: ok\n");
  return 0;
}
