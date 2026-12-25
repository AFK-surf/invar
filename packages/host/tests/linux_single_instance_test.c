// Real D-Bus lifecycle E2E test for `packages/host/native/linux_life.h`.
//
// Directly includes `linux_life.h` (including its `__attribute__((constructor)) life_begin()`)
// and spawns itself under a real `dbus-run-session` bus (with Xvfb / active X11 or Wayland display
// for GTK4 `GtkApplication` registration) to verify all 9 lifecycle cases:
//   1. Primary unique instance registers `life_app` in constructor (`is_remote == FALSE`), and a
//      subsequent `life_ensure_single()` call in `main()` (simulating `mb_host_run()`) is idempotent.
//   2. Duplicate unique launch hands over via `g_application_activate()` and `_exit(0)`s pre-`main`.
//   3. Duplicate unique launch with scheme URI hands over via `g_application_open()` and `_exit(0)`s
//      pre-`main`, delivering `say_link` (`{"link":"demoapp://open/42"}`) to primary.
//   4. `INVAR_NO_SINGLE_INSTANCE=1` registers `G_APPLICATION_NON_UNIQUE`, reaches `main()`, keeps
//      `life_app != NULL` + D-Bus connection + `started_link`, and does NOT wake primary.
//   5. `INVAR_SINGLE_INSTANCE=gui` defers `life_ensure_single()` in constructor (`life_app == NULL`,
//      `prgname` set) so CLI subcommands reach `main()` concurrently even with DISPLAY/WAYLAND_DISPLAY
//      unset (completely headless) without waking primary.
//   6. `INVAR_SINGLE_INSTANCE=gui` calling `life_ensure_single()` explicitly in `main()` (simulating
//      `mb_host_run()`) hands over to primary and `_exit(0)`s cleanly.
//   7. `INVAR_WINDOW=secondary` skips single-instance registration (`life_app == NULL`, reaches `main()`)
//      without waking primary.
//   8. Clean primary shutdown with zero leaked child processes.
//   9. A run that is closing while its folder is replaced (`closing_hold`, `life_out_of_sight`): its window is off the
//      screen though it goes on; two launches meanwhile hand nothing to it, and once it is gone one of them is the app's
//      one run and the other is handed to it.
// Before any of them, in the orchestrator: a notification clicked fronts the app once, and one shown says its words on
// stdout only in a run someone stands for (looked_at_run), else its tag and how long its title and body are.

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <assert.h>
#include <errno.h>
#include <gtk/gtk.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

// Minimal host stubs required to include `linux_life.h` directly in a standalone test binary.
typedef uint16_t *moonbit_string_t;
static moonbit_string_t moonbit_make_string_raw(int32_t len) {
  return (uint16_t *)calloc((size_t)(len + 1), sizeof(uint16_t));
}
static char *utf8(moonbit_string_t s) { return g_strdup(s ? (const char *)s : ""); }
static moonbit_string_t mstr(const char *s) {
  size_t n = s ? strlen(s) : 0;
  uint16_t *p = moonbit_make_string_raw((int32_t)n);
  for (size_t i = 0; i < n; i++) p[i] = (unsigned char)s[i];
  return p;
}

#define MB_WINS 4
typedef struct {
  GtkWidget *win;
} WinSlot;
static WinSlot win_slots[MB_WINS];
static int win_active = 0;
static int (*window_close_cb)(void) = NULL;
static void win_use(int k) { win_active = k; }
static void win_put_back(int k) { win_active = k; }
static void schedule(void) {}
static void app_state(void) {}
static void roles_on_quit(void) {}
static void update_on_quit(void) {}

static const char *g_events_path = NULL;
static int g_primary_timed_out = 0;

static void log_event(const char *line) {
  if (!g_events_path) return;
  FILE *f = fopen(g_events_path, "a");
  if (!f) return;
  fprintf(f, "%s\n", line);
  fclose(f);
}

static void mb_post(const char *channel, const char *json, size_t n, const uint8_t *bytes, size_t bn) {
  (void)bytes;
  (void)bn;
  if (g_events_path && channel && !strcmp(channel, "system") && json) {
    char buf[512];
    int k = snprintf(buf, sizeof buf, "POST:%.*s", (int)n, json);
    if (k > 0) log_event(buf);
  }
}

static int bring_back_calls = 0;
static void test_notice_bring_back(void) { bring_back_calls++; }
#define MB_NOTICE_BRING_BACK() test_notice_bring_back()
static void (*outside_cb)(int32_t, int32_t, int32_t) = NULL;
enum { MB_OUTSIDE_NOTICE = 24 };

// linux_app.c's: whether someone stands for the run (scripted, driven…); here as each case sets it
static int g_looked_at = 0;
static int looked_at_run(void) { return g_looked_at; }

#include "linux_life.h"

static int g_notice_cb_kind = 0;
static int g_notice_cb_front = 0;
static void on_test_outside(int32_t kind, int32_t id, int32_t state) {
  (void)id;
  (void)state;
  g_notice_cb_kind = kind;
  if (g_notice_cb_front) notice_front_seq++;
}

static void claim_notice(int32_t kind, int32_t id, int32_t state) {
  on_test_outside(kind, id, state);
  uint64_t before = notice_front_seq;
  g_assert_cmpint(mb_host_notice_state(5), ==, 1);
  g_assert_cmpint(mb_host_notice_state(5), ==, 0);
  g_assert_cmpuint(notice_front_seq, ==, before + 1);
}

static int test_notice_clicked_front_seq(void) {
  outside_cb = on_test_outside;
  bring_back_calls = 0;
  g_notice_cb_kind = 0;
  g_notice_cb_front = 0;
  notice_clicked("t1", "/o/ws1/st1/s1");
  if (g_notice_cb_kind != MB_OUTSIDE_NOTICE || bring_back_calls != 1) {
    fprintf(stderr, "ERROR: expected MB_OUTSIDE_NOTICE + bring_back when callback did not front\n");
    return 0;
  }
  bring_back_calls = 0;
  g_notice_cb_kind = 0;
  g_notice_cb_front = 1;
  notice_clicked("t2", "/o/ws2/st2/s2");
  if (g_notice_cb_kind != MB_OUTSIDE_NOTICE || bring_back_calls != 0) {
    fprintf(stderr, "ERROR: expected bring_back skipped when callback fronted a window\n");
    return 0;
  }
  g_notice_cb_front = 0;
  g_notice_cb_kind = 0;
  outside_cb = claim_notice;
  notice_clicked("claimed", "/later");
  g_assert_cmpint(g_notice_cb_kind, ==, MB_OUTSIDE_NOTICE);
  g_assert_cmpint(bring_back_calls, ==, 0);
  g_assert_cmpstr(notice_opened, ==, "/later");
  g_assert_cmpint(mb_host_notice_state(5), ==, 0);
  outside_cb = on_test_outside;
  notice_clicked("next", "/next");
  g_assert_cmpint(bring_back_calls, ==, 1);
  g_assert_cmpint(mb_host_notice_state(5), ==, 0);
  outside_cb = NULL;
  g_clear_pointer(&notice_opened, g_free);
  return 1;
}

// What mb_host_notice_show says on stdout for `title` and `body` ("" where it could not be read back).
static void notice_said(const char *title, const char *body, char *out, size_t cap, int silent) {
  out[0] = 0;
  fflush(stdout);
  FILE *f = tmpfile();
  if (!f) return;
  int saved = dup(fileno(stdout));
  dup2(fileno(f), fileno(stdout));
  // (this file's utf8 reads a moonbit_string_t as the C string it points at)
  mb_host_notice_show((moonbit_string_t) "", (moonbit_string_t) "chat-7", (moonbit_string_t)title,
                      (moonbit_string_t)body, (moonbit_string_t) "/o/chat-7", silent);
  assert(notices && notices->len > 0);
  notice_kept *kept = g_ptr_array_index(notices, notices->len - 1);
  assert(kept->silent == silent);
  fflush(stdout);
  dup2(saved, fileno(stdout));
  close(saved);
  rewind(f);
  size_t n = fread(out, 1, cap - 1, f);
  out[n] = 0;
  fclose(f);
  notice_drop("chat-7");
}

// A notification's words are the person's: on the log only in a run someone stands for, else its tag and how long its
// title and body are (UTF-8 bytes).
static int test_notice_log_words(void) {
  GtkApplication *saved_app = life_app;
  life_app = NULL;  // (kept, not sent to the desktop)
  char said[512];
  g_looked_at = 0;
  notice_said("Lunch at noon?", "Sam: the usual place, caf\xc3\xa9 by the river", said, sizeof said, 0);
  int ok = !strcmp(said, "NOTICE chat-7\ttitle=14\tbody=40\n") && !strstr(said, "Lunch") && !strstr(said, "river");
  if (!ok) fprintf(stderr, "ERROR: a product run's notice said its words or not its lengths: %s", said);
  g_looked_at = 1;
  notice_said("Lunch at noon?", "Sam: the usual place, caf\xc3\xa9 by the river", said, sizeof said, 1);
  if (strcmp(said, "NOTICE chat-7\tLunch at noon?\tSam: the usual place, caf\xc3\xa9 by the river\n") != 0) {
    fprintf(stderr, "ERROR: a scripted run's notice did not say its words as before: %s", said);
    ok = 0;
  }
  g_looked_at = 0;
  life_app = saved_app;
  return ok;
}

static void on_test_activate(GApplication *a, gpointer data) {
  (void)a;
  (void)data;
  log_event("ACTIVATE");
}

static void on_test_open(GApplication *a, GFile **files, gint n, const char *hint, gpointer data) {
  (void)a;
  (void)files;
  (void)n;
  (void)hint;
  (void)data;
  log_event("OPEN");
}

static gboolean poll_stop_file(gpointer data) {
  const char *stop_path = (const char *)g_object_get_data(G_OBJECT(life_app), "test-stop-path");
  if (stop_path && access(stop_path, F_OK) == 0) {
    g_main_loop_quit((GMainLoop *)data);
    return G_SOURCE_REMOVE;
  }
  return G_SOURCE_CONTINUE;
}

static gboolean safety_timeout(gpointer data) {
  fprintf(stderr, "ERROR: primary GMainLoop timed out waiting for stop file\n");
  g_primary_timed_out = 1;
  g_main_loop_quit((GMainLoop *)data);
  return G_SOURCE_REMOVE;
}

static int run_primary(const char *ready_path, const char *events_path, const char *stop_path) {
  g_events_path = events_path;
  if (!life_single_checked) {
    fprintf(stderr, "ERROR: primary expected life_single_checked == 1\n");
    return 10;
  }
  if (!life_app) {
    fprintf(stderr, "ERROR: primary expected life_app != NULL\n");
    return 11;
  }
  if (g_application_get_is_remote(G_APPLICATION(life_app))) {
    fprintf(stderr, "ERROR: primary expected is_remote == FALSE\n");
    return 12;
  }
  if (!g_application_get_dbus_connection(G_APPLICATION(life_app))) {
    fprintf(stderr, "ERROR: primary expected live GDBusConnection\n");
    return 13;
  }
  if (!g_get_prgname() || strcmp(g_get_prgname(), "dev.invar.SingleInstanceE2E") != 0) {
    fprintf(stderr, "ERROR: primary expected prgname dev.invar.SingleInstanceE2E, got %s\n",
            g_get_prgname() ? g_get_prgname() : "(null)");
    return 14;
  }

  // Verify idempotency guard (`if (life_single_checked) return;`) when `mb_host_run()` calls
  // `life_ensure_single()` again after constructor registration.
  GtkApplication *app_before = life_app;
  life_ensure_single();
  if (life_app != app_before) {
    fprintf(stderr, "ERROR: second life_ensure_single() replaced life_app (idempotency broken)\n");
    return 17;
  }

  g_signal_connect(life_app, "activate", G_CALLBACK(on_test_activate), NULL);
  g_signal_connect(life_app, "open", G_CALLBACK(on_test_open), NULL);
  g_object_set_data(G_OBJECT(life_app), "test-stop-path", (gpointer)stop_path);

  FILE *f = fopen(ready_path, "w");
  if (!f) return 15;
  fputs("ready\n", f);
  fclose(f);

  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  g_timeout_add(20, poll_stop_file, loop);
  g_timeout_add(10000, safety_timeout, loop);
  g_main_loop_run(loop);
  g_main_loop_unref(loop);
  return g_primary_timed_out ? 16 : 0;
}

// An app closing with its folder replaced: its window shown, then off the screen while this thread is held for 2 s.
static int run_closing(const char *ready_path) {
  if (!life_app || g_application_get_is_remote(G_APPLICATION(life_app))) return 70;
  GtkWidget *w = win_slots[0].win = gtk_window_new();
  gtk_window_present(GTK_WINDOW(w));
  gint64 until = g_get_monotonic_time() + 5 * G_USEC_PER_SEC;
  while (!gtk_widget_get_mapped(w) && g_get_monotonic_time() < until) g_main_context_iteration(NULL, FALSE);
  if (!gtk_widget_get_mapped(w)) return 71;
  closing_hold();
  life_out_of_sight();
  GdkSurface *surface = gtk_native_get_surface(GTK_NATIVE(w));
  if (gtk_widget_get_mapped(w) || (surface && gdk_surface_get_mapped(surface))) return 72;
  FILE *f = fopen(ready_path, "w");
  if (!f) return 73;
  fclose(f);
  g_usleep(2 * G_USEC_PER_SEC);
  return 0;
}

static void on_again_activate(GApplication *a, gpointer data) {
  (void)a;
  g_main_loop_quit((GMainLoop *)data);
}

// Opened again while one was closing: this one is the app's one run; well once the other launch was handed to it.
static int run_opened_again(void) {
  if (!life_app || g_application_get_is_remote(G_APPLICATION(life_app)) || closing_held()) return 80;
  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  g_signal_connect(life_app, "activate", G_CALLBACK(on_again_activate), loop);
  g_timeout_add(8000, safety_timeout, loop);
  g_main_loop_run(loop);
  return g_primary_timed_out ? 81 : 0;
}

static int wait_for_file(const char *path, int timeout_ms) {
  int waited = 0;
  while (waited < timeout_ms) {
    if (access(path, F_OK) == 0) return 1;
    struct timespec ts = {0, 10 * 1000 * 1000};
    nanosleep(&ts, NULL);
    waited += 10;
  }
  return 0;
}

static int count_substr_in_file(const char *path, const char *needle) {
  gchar *content = NULL;
  if (!g_file_get_contents(path, &content, NULL, NULL) || !content) return 0;
  int count = 0;
  const char *p = content;
  size_t nlen = strlen(needle);
  while ((p = strstr(p, needle)) != NULL) {
    count++;
    p += nlen;
  }
  g_free(content);
  return count;
}

static int wait_for_event_count(const char *events_path, const char *needle, int want, int timeout_ms) {
  int waited = 0;
  while (waited < timeout_ms) {
    if (count_substr_in_file(events_path, needle) >= want) return 1;
    struct timespec ts = {0, 10 * 1000 * 1000};
    nanosleep(&ts, NULL);
    waited += 10;
  }
  return 0;
}

static int spawn_checked(char **argv, char **envp, int *exit_code_out, gchar **stdout_out) {
  gchar *out = NULL, *err = NULL;
  gint status = 0;
  GError *ge = NULL;
  gboolean ok = g_spawn_sync(NULL, argv, envp, G_SPAWN_DEFAULT, NULL, NULL, &out, &err, &status, &ge);
  if (!ok) {
    fprintf(stderr, "ERROR: g_spawn_sync failed: %s\n", ge ? ge->message : "unknown");
    g_clear_error(&ge);
    g_free(out);
    g_free(err);
    return 0;
  }
  if (err && *err) fprintf(stderr, "child stderr: %s\n", err);
  g_free(err);
  int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
  *exit_code_out = code;
  *stdout_out = out;
  return 1;
}

static char **make_child_env(const char *no_single, const char *single_mode, const char *window_tag, int strip_display) {
  char **env = g_get_environ();
  env = g_environ_setenv(env, "INVAR_APP_ID", "dev.invar.SingleInstanceE2E", TRUE);
  env = g_environ_setenv(env, "INVAR_SCHEMES", "demoapp", TRUE);
  if (window_tag) {
    env = g_environ_setenv(env, "INVAR_WINDOW", window_tag, TRUE);
  } else {
    env = g_environ_unsetenv(env, "INVAR_WINDOW");
  }
  if (no_single) {
    env = g_environ_setenv(env, "INVAR_NO_SINGLE_INSTANCE", no_single, TRUE);
  } else {
    env = g_environ_unsetenv(env, "INVAR_NO_SINGLE_INSTANCE");
  }
  if (single_mode) {
    env = g_environ_setenv(env, "INVAR_SINGLE_INSTANCE", single_mode, TRUE);
  } else {
    env = g_environ_unsetenv(env, "INVAR_SINGLE_INSTANCE");
  }
  if (strip_display) {
    env = g_environ_unsetenv(env, "DISPLAY");
    env = g_environ_unsetenv(env, "WAYLAND_DISPLAY");
  }
  return env;
}

static int run_orchestrator(const char *argv0) {
  if (getenv("INVAR_APP_ID") && *getenv("INVAR_APP_ID")) {
    fprintf(stderr, "ERROR: linux_single_instance_test orchestrator must be run with INVAR_APP_ID unset\n");
    return 2;
  }
  if (!getenv("DBUS_SESSION_BUS_ADDRESS")) {
    fprintf(stderr, "ERROR: linux_single_instance_test requires DBUS_SESSION_BUS_ADDRESS (run under dbus-run-session)\n");
    return 2;
  }

  char exe_buf[4096];
  const char *self_exe = argv0;
  ssize_t exe_n = readlink("/proc/self/exe", exe_buf, sizeof exe_buf - 1);
  if (exe_n > 0) {
    exe_buf[exe_n] = '\0';
    self_exe = exe_buf;
  }

  char tmpl[] = "/tmp/invar-linux-si-XXXXXX";
  char *dir = mkdtemp(tmpl);
  assert(dir != NULL);
  char *ready_path = g_build_filename(dir, "ready", NULL);
  char *events_path = g_build_filename(dir, "events.log", NULL);
  char *stop_path = g_build_filename(dir, "stop", NULL);

  // 1. Spawn primary unique instance (also tests `life_ensure_single()` idempotency guard)
  char *primary_argv[] = {(char *)self_exe, "--primary", ready_path, events_path, stop_path, NULL};
  char **primary_env = make_child_env(NULL, NULL, NULL, 0);
  GPid primary_pid = 0;
  GError *ge = NULL;
  gboolean spawned = g_spawn_async(NULL, primary_argv, primary_env, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &primary_pid, &ge);
  g_strfreev(primary_env);
  if (!spawned) {
    fprintf(stderr, "ERROR: failed to spawn primary: %s\n", ge ? ge->message : "unknown");
    g_clear_error(&ge);
    return 3;
  }

  int rc = 0;
  if (!wait_for_file(ready_path, 5000)) {
    fprintf(stderr, "ERROR: primary did not become ready within 5s\n");
    rc = 4;
    goto cleanup;
  }

  // 2. Duplicate unique launch (no link) -> constructor hands over and _exit(0)s before main
  {
    char *argv[] = {(char *)self_exe, "--expect-no-main", NULL};
    char **env = make_child_env(NULL, NULL, NULL, 0);
    int code = -1;
    gchar *out = NULL;
    if (!spawn_checked(argv, env, &code, &out)) {
      g_strfreev(env);
      rc = 50;
      goto cleanup;
    }
    g_strfreev(env);
    if (code != 0 || !out || strstr(out, "REACHED_MAIN") != NULL || strstr(out, "handed to it") == NULL) {
      fprintf(stderr, "ERROR: case 2 duplicate activate failed (rc=%d, out=%s)\n", code, out ? out : "(null)");
      g_free(out);
      rc = 5;
      goto cleanup;
    }
    g_free(out);
    if (!wait_for_event_count(events_path, "ACTIVATE", 1, 3000)) {
      fprintf(stderr, "ERROR: primary never received ACTIVATE from duplicate launch\n");
      rc = 6;
      goto cleanup;
    }
  }

  // 3. Duplicate unique launch with deep link -> constructor hands over link via open()
  {
    char *argv[] = {(char *)self_exe, "--expect-no-main", "demoapp://open/42", NULL};
    char **env = make_child_env(NULL, NULL, NULL, 0);
    int code = -1;
    gchar *out = NULL;
    if (!spawn_checked(argv, env, &code, &out)) {
      g_strfreev(env);
      rc = 51;
      goto cleanup;
    }
    g_strfreev(env);
    if (code != 0 || !out || strstr(out, "REACHED_MAIN") != NULL || strstr(out, "handed to it with a link") == NULL) {
      fprintf(stderr, "ERROR: case 3 duplicate deep-link failed (rc=%d, out=%s)\n", code, out ? out : "(null)");
      g_free(out);
      rc = 7;
      goto cleanup;
    }
    g_free(out);
    if (!wait_for_event_count(events_path, "POST:{\"link\":\"demoapp://open/42\"}", 1, 3000)) {
      fprintf(stderr, "ERROR: primary never received say_link for demoapp://open/42\n");
      rc = 8;
      goto cleanup;
    }
    if (!wait_for_event_count(events_path, "OPEN", 1, 3000)) {
      fprintf(stderr, "ERROR: primary never completed OPEN signal from duplicate deep-link\n");
      rc = 16;
      goto cleanup;
    }
  }

  // 4. INVAR_NO_SINGLE_INSTANCE=1 -> G_APPLICATION_NON_UNIQUE reaches main, keeps life_app + started_link
  {
    int act_before = count_substr_in_file(events_path, "ACTIVATE");
    int open_before = count_substr_in_file(events_path, "OPEN");
    char *argv[] = {(char *)self_exe, "--check-non-unique", "demoapp://self/99", NULL};
    char **env = make_child_env("1", NULL, NULL, 0);
    int code = -1;
    gchar *out = NULL;
    if (!spawn_checked(argv, env, &code, &out)) {
      g_strfreev(env);
      rc = 52;
      goto cleanup;
    }
    g_strfreev(env);
    if (code != 0 || !out || strstr(out, "NON_UNIQUE_OK") == NULL) {
      fprintf(stderr, "ERROR: case 4 INVAR_NO_SINGLE_INSTANCE=1 failed (rc=%d, out=%s)\n", code, out ? out : "(null)");
      g_free(out);
      rc = 9;
      goto cleanup;
    }
    g_free(out);
    struct timespec ts = {0, 80 * 1000 * 1000};
    nanosleep(&ts, NULL);
    if (count_substr_in_file(events_path, "ACTIVATE") != act_before ||
        count_substr_in_file(events_path, "OPEN") != open_before) {
      fprintf(stderr, "ERROR: case 4 INVAR_NO_SINGLE_INSTANCE=1 unexpectedly woke primary\n");
      rc = 10;
      goto cleanup;
    }
  }

  // 5. INVAR_SINGLE_INSTANCE=gui (CLI subcommand) with DISPLAY & WAYLAND_DISPLAY stripped ->
  //    constructor defers life_ensure_single() so CLI runs completely headless & concurrently.
  {
    int act_before = count_substr_in_file(events_path, "ACTIVATE");
    char *argv[] = {(char *)self_exe, "--check-deferred-cli", NULL};
    char **env = make_child_env(NULL, "gui", NULL, 1);
    int code = -1;
    gchar *out = NULL;
    if (!spawn_checked(argv, env, &code, &out)) {
      g_strfreev(env);
      rc = 53;
      goto cleanup;
    }
    g_strfreev(env);
    if (code != 0 || !out || strstr(out, "DEFERRED_CLI_OK") == NULL) {
      fprintf(stderr, "ERROR: case 5 INVAR_SINGLE_INSTANCE=gui headless CLI failed (rc=%d, out=%s)\n", code,
              out ? out : "(null)");
      g_free(out);
      rc = 11;
      goto cleanup;
    }
    g_free(out);
    if (count_substr_in_file(events_path, "ACTIVATE") != act_before) {
      fprintf(stderr, "ERROR: case 5 INVAR_SINGLE_INSTANCE=gui CLI unexpectedly woke primary\n");
      rc = 12;
      goto cleanup;
    }
  }

  // 6. INVAR_SINGLE_INSTANCE=gui calling life_ensure_single() in main -> hands over to primary & _exit(0)s
  {
    char *argv[] = {(char *)self_exe, "--check-deferred-gui", NULL};
    char **env = make_child_env(NULL, "gui", NULL, 0);
    int code = -1;
    gchar *out = NULL;
    if (!spawn_checked(argv, env, &code, &out)) {
      g_strfreev(env);
      rc = 54;
      goto cleanup;
    }
    g_strfreev(env);
    if (code != 0 || !out || strstr(out, "AFTER_GUI_HANDOVER") != NULL || strstr(out, "handed to it") == NULL) {
      fprintf(stderr, "ERROR: case 6 deferred GUI handover failed (rc=%d, out=%s)\n", code, out ? out : "(null)");
      g_free(out);
      rc = 13;
      goto cleanup;
    }
    g_free(out);
    if (!wait_for_event_count(events_path, "ACTIVATE", 2, 3000)) {
      fprintf(stderr, "ERROR: primary never received second ACTIVATE from deferred GUI handover\n");
      rc = 14;
      goto cleanup;
    }
  }

  // 7. INVAR_WINDOW=secondary -> window_run() skips single-instance registration cleanly
  {
    int act_before = count_substr_in_file(events_path, "ACTIVATE");
    char *argv[] = {(char *)self_exe, "--check-window-run", NULL};
    char **env = make_child_env(NULL, NULL, "secondary", 0);
    int code = -1;
    gchar *out = NULL;
    if (!spawn_checked(argv, env, &code, &out)) {
      g_strfreev(env);
      rc = 55;
      goto cleanup;
    }
    g_strfreev(env);
    if (code != 0 || !out || strstr(out, "WINDOW_RUN_OK") == NULL) {
      fprintf(stderr, "ERROR: case 7 INVAR_WINDOW=secondary failed (rc=%d, out=%s)\n", code, out ? out : "(null)");
      g_free(out);
      rc = 18;
      goto cleanup;
    }
    g_free(out);
    struct timespec ts = {0, 80 * 1000 * 1000};
    nanosleep(&ts, NULL);
    if (count_substr_in_file(events_path, "ACTIVATE") != act_before) {
      fprintf(stderr, "ERROR: case 7 INVAR_WINDOW=secondary unexpectedly woke primary\n");
      rc = 19;
      goto cleanup;
    }
  }

  // 9. closing, its window gone, and opened again twice meanwhile
  {
    FILE *sf = fopen(stop_path, "w");
    if (sf) fclose(sf);
    int st = 0;
    if (waitpid(primary_pid, &st, 0) < 0 || st != 0) rc = 60;
    g_spawn_close_pid(primary_pid);
    unlink(stop_path), unlink(ready_path);
    char *closing_argv[] = {(char *)self_exe, "--closing", ready_path, NULL};
    char *again_argv[] = {(char *)self_exe, "--opened-again", NULL};
    char **env = g_environ_setenv(make_child_env(NULL, NULL, NULL, 0), "XDG_DATA_HOME", dir, TRUE);
    char *updater = g_build_filename(dir, "dev.invar.SingleInstanceE2E", "updater", NULL);
    g_mkdir_with_parents(updater, 0700);
    g_free(updater);
    GPid closing = 0, again[2] = {0, 0};
    if (!rc && !g_spawn_async(NULL, closing_argv, env, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &closing, NULL)) rc = 61;
    if (!rc && !wait_for_file(ready_path, 8000)) rc = 62;
    gint64 t0 = g_get_monotonic_time();
    for (int i = 0; i < 2 && !rc; i++)
      if (!g_spawn_async(NULL, again_argv, env, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &again[i], NULL)) rc = 63;
    if (closing && (waitpid(closing, &st, 0) < 0 || st != 0) && !rc) {
      fprintf(stderr, "ERROR: case 9 the closing run ended with status %d\n", st);
      rc = 64;
    }
    // (one is handed to the other and ends before main; the other ends well only once it was handed it)
    for (int i = 0; i < 2; i++) {
      if (again[i] && (waitpid(again[i], &st, 0) < 0 || st != 0) && !rc) {
        fprintf(stderr, "ERROR: case 9 launch %d ended with status %d\n", i, st);
        rc = 65;
      }
    }
    if (!rc && g_get_monotonic_time() - t0 < 1500 * 1000) rc = 66;  // (not before the closing one was gone)
    g_strfreev(env);
    char *lock_path = g_build_filename(dir, "dev.invar.SingleInstanceE2E", "updater", "closing.lock", NULL);
    unlink(lock_path);
    for (int i = 0; i < 2; i++) {
      char *slash = strrchr(lock_path, '/');
      *slash = 0;
      rmdir(lock_path);
    }
    g_free(lock_path);
    if (rc) fprintf(stderr, "ERROR: case 9 (rc=%d)\n", rc);
    goto gone;
  }

cleanup: {
  FILE *sf = fopen(stop_path, "w");
  if (sf) {
    fputs("stop\n", sf);
    fclose(sf);
  }
  int st = 0;
  if (waitpid(primary_pid, &st, 0) < 0 || !WIFEXITED(st) || WEXITSTATUS(st) != 0) {
    fprintf(stderr, "ERROR: primary exited abnormally (status=%d)\n", st);
    if (rc == 0) rc = 15;
  }
  g_spawn_close_pid(primary_pid);
}
gone: {
  unlink(ready_path);
  unlink(events_path);
  unlink(stop_path);
  rmdir(dir);
  g_free(ready_path);
  g_free(events_path);
  g_free(stop_path);
}

  if (rc == 0) {
    printf("PASS: linux_single_instance_test (8 real D-Bus lifecycle cases)\n");
  }
  return rc;
}

// logind's word that the system goes down, and that it does not after all (on_shutdown): what an update's install asks.
static int test_shutdown_told(void) {
  const gboolean going[] = {TRUE, FALSE};
  for (int i = 0; i < 2; i++) {
    GVariant *v = g_variant_ref_sink(g_variant_new("(b)", going[i]));
    on_shutdown(NULL, NULL, NULL, NULL, "PrepareForShutdown", v, NULL);
    g_variant_unref(v);
    if (life_shutting_down != (going[i] ? 1 : 0)) {
      fprintf(stderr, "ERROR: PrepareForShutdown(%d) left life_shutting_down=%d\n", going[i], life_shutting_down);
      return 0;
    }
  }
  return 1;
}

int main(int argc, char **argv) {
  if (argc >= 5 && !strcmp(argv[1], "--primary")) {
    return run_primary(argv[2], argv[3], argv[4]);
  }
  if (argc >= 3 && !strcmp(argv[1], "--closing")) return run_closing(argv[2]);
  if (argc >= 2 && !strcmp(argv[1], "--opened-again")) return run_opened_again();
  if (argc >= 2 && !strcmp(argv[1], "--expect-no-main")) {
    printf("REACHED_MAIN\n");
    return 99;
  }
  if (argc >= 2 && !strcmp(argv[1], "--check-non-unique")) {
    if (!life_single_checked || !life_app) {
      fprintf(stderr, "ERROR: non-unique expected life_single_checked=1 and life_app!=NULL\n");
      return 20;
    }
    if (g_application_get_is_remote(G_APPLICATION(life_app))) {
      fprintf(stderr, "ERROR: non-unique expected is_remote==FALSE\n");
      return 21;
    }
    if (!g_application_get_dbus_connection(G_APPLICATION(life_app))) {
      fprintf(stderr, "ERROR: non-unique expected live GDBusConnection\n");
      return 22;
    }
    if (!started_link || strcmp(started_link, "demoapp://self/99") != 0) {
      fprintf(stderr, "ERROR: non-unique expected started_link=demoapp://self/99, got %s\n",
              started_link ? started_link : "(null)");
      return 23;
    }
    printf("NON_UNIQUE_OK\n");
    return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "--check-deferred-cli")) {
    if (life_single_checked != 0 || life_app != NULL) {
      fprintf(stderr, "ERROR: deferred CLI expected life_single_checked==0 && life_app==NULL\n");
      return 30;
    }
    if (!g_get_prgname() || strcmp(g_get_prgname(), "dev.invar.SingleInstanceE2E") != 0) {
      fprintf(stderr, "ERROR: deferred CLI expected prgname=dev.invar.SingleInstanceE2E\n");
      return 31;
    }
    printf("DEFERRED_CLI_OK\n");
    return 0;
  }
  if (argc >= 2 && !strcmp(argv[1], "--check-deferred-gui")) {
    if (life_single_checked != 0 || life_app != NULL) {
      fprintf(stderr, "ERROR: deferred GUI pre-check expected life_single_checked==0 && life_app==NULL\n");
      return 40;
    }
    life_ensure_single();
    printf("AFTER_GUI_HANDOVER\n");
    return 41;
  }
  if (argc >= 2 && !strcmp(argv[1], "--check-window-run")) {
    if (!life_single_checked || life_app != NULL) {
      fprintf(stderr, "ERROR: window_run expected life_single_checked==1 && life_app==NULL\n");
      return 45;
    }
    printf("WINDOW_RUN_OK\n");
    return 0;
  }
  if (!test_notice_clicked_front_seq()) return 50;
  if (!test_notice_log_words()) return 51;
  if (!test_shutdown_told()) return 52;
  return run_orchestrator(argv[0]);
}
