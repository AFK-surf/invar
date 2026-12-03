// Native unit test for Linux slot-trial updater host hooks (`linux_update.h` + `linux_life.h` path helper).
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <errno.h>
#include <glib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mini_json.h"

// Minimal host stubs required by `linux_update.h` without GTK4/display startup.
typedef uint16_t *moonbit_string_t;
typedef void (*mb_outside_fn)(int32_t kind, int32_t id, int32_t value);
enum { MB_OUTSIDE_UPDATE = 7 };

static moonbit_string_t moonbit_make_string_raw(int32_t len) {
  uint16_t *p = (uint16_t *)calloc((size_t)(len + 1), sizeof(uint16_t));
  return p;
}

static char test_app_id[128] = "dev.invar.updater_test";
static int wake_calls = 0;
static int schedule_calls = 0;
static int quit_calls = 0;

static const char *app_id(void) { return test_app_id; }
static void mb_app_wake(void) { wake_calls++; }
static void schedule(void) { schedule_calls++; }
static void quit(void) { quit_calls++; }

static char *utf8(moonbit_string_t s) { return g_strdup(s ? (const char *)s : ""); }
static moonbit_string_t mstr(const char *s) {
  size_t n = s ? strlen(s) : 0;
  uint16_t *p = moonbit_make_string_raw((int32_t)n);
  for (size_t i = 0; i < n; i++) p[i] = (unsigned char)s[i];
  return p;
}
static void json_put(GString *b, const char *s) {
  if (s) g_string_append(b, s);
}

#include "linux_slot_path.h"
#include "linux_update.h"

static void write_text_file(const char *path, const char *content) {
  char *dir = g_path_get_dirname(path);
  assert(g_mkdir_with_parents(dir, 0700) == 0);
  g_free(dir);
  GError *err = NULL;
  assert(g_file_set_contents(path, content, -1, &err));
  assert(err == NULL);
}

static void test_build_from_filename(void) {
  assert(update_build_from_filename("invar-app-0.1.2042-x64-linux.tar.gz") == 2042);
  assert(update_build_from_filename("invar-app-0.1.2043-arm64-linux.tar.gz") == 2043);
  assert(update_build_from_filename("invar-app-99-x64-linux.tar.gz") == 99);
  assert(update_build_from_filename("invar-app-7-x64-linux.tar.gz") == 0);      // < 2 digits rejected
  assert(update_build_from_filename("invar-app-2042-x64-win.exe") == 0);       // wrong OS
  assert(update_build_from_filename("invar-app-abc2042-x64-linux.tar.gz") == 0); // bad delimiter
  assert(update_build_from_filename("") == 0);
  assert(update_build_from_filename(NULL) == 0);
}

static void test_slot_launcher_resolution(const char *tmp) {
  char *wrapper = g_build_filename(tmp, "root", "app", "demo-app", NULL);
  char *slot_bin = g_build_filename(tmp, "root", "releases", "2042", "demo-app", NULL);
  write_text_file(wrapper, "#!/bin/sh\nexit 0\n");
  assert(chmod(wrapper, 0755) == 0);
  write_text_file(slot_bin, "#!/bin/sh\nexit 0\n");
  assert(chmod(slot_bin, 0755) == 0);

  char out[1280];
  assert(mb_linux_launcher_exec_path_from(slot_bin, out, sizeof out) == 1);
  assert(strcmp(out, wrapper) == 0);

  // Fallback to exe path when wrapper is missing.
  assert(unlink(wrapper) == 0);
  assert(mb_linux_launcher_exec_path_from(slot_bin, out, sizeof out) == 1);
  assert(strcmp(out, slot_bin) == 0);

  g_free(wrapper);
  g_free(slot_bin);
}

static void test_bad_build_and_health_commit(const char *tmp) {
  // Redirect XDG_DATA_HOME into temp directory before calling GLib user data helpers.
  char *xdg_data = g_build_filename(tmp, "xdg_data", NULL);
  assert(g_mkdir_with_parents(xdg_data, 0700) == 0);
  assert(setenv("XDG_DATA_HOME", xdg_data, 1) == 0);
  unsetenv("MBUI_WINDOW");
  unsetenv("MBUI_WINDOW_OF");

  // Fake installed slot executable + VERSION file so `mb_host_app_version()` resolves to 2042.
  char *slot_dir = g_build_filename(xdg_data, test_app_id, "releases", "2042", NULL);
  char *slot_exe = g_build_filename(slot_dir, "demo-app", NULL);
  char *ver_file = g_build_filename(slot_dir, "VERSION", NULL);
  write_text_file(slot_exe, "#!/bin/sh\nexit 0\n");
  assert(chmod(slot_exe, 0755) == 0);
  write_text_file(ver_file, "0.1.2042\n");
  g_free(own_exe);
  own_exe = g_strdup(slot_exe);
  assert(mb_host_app_version() == 2042);

  // Write durable state.json with quarantined badBuilds and active trial for 2042.
  char *state_path = g_build_filename(xdg_data, test_app_id, "updater", "state.json", NULL);
  write_text_file(state_path,
                  "{\"phase\":\"trial\",\"trialBuild\":2042,\"currentBuild\":2041,\"badBuilds\":[2040,2099]}");
  assert(update_is_bad_build(2040) == 1);
  assert(update_is_bad_build(2099) == 1);
  assert(update_is_bad_build(2042) == 0);
  assert(update_is_bad_build(0) == 0);

  // Create a mock updater helper that logs argv + inherited nonce to a file.
  char *helper_log = g_build_filename(tmp, "helper.log", NULL);
  char *helper_bin = g_build_filename(xdg_data, test_app_id, "demo-updater", NULL);
  char *helper_script = g_strdup_printf(
      "#!/bin/sh\n"
      "printf '%%s|%%s|%%s|%%s|%%s|%%s|%%s|%%s\\n' \"$1\" \"$2\" \"$3\" \"$4\" \"$5\" \"$6\" \"$7\" \"$TEST_UPDATER_NONCE\" >> '%s'\n",
      helper_log);
  write_text_file(helper_bin, helper_script);
  assert(chmod(helper_bin, 0755) == 0);
  g_free(helper_script);
  unsetenv("MBUI_UPDATER_BIN");
  assert(setenv("TEST_UPDATER_NONCE", "nonce-xyz-99", 1) == 0);

  char *found = update_find_helper();
  assert(found != NULL && strcmp(found, helper_bin) == 0);
  g_free(found);

  // 1. Before `mb_host_update_mark_ready()`, first-frame hook MUST NOT spawn helper or latch `update_health_sent`.
  update_commit_health_once();
  assert(update_health_sent == 0);
  assert(!g_file_test(helper_log, G_FILE_TEST_EXISTS));

  // 2. Child windows and scripted runs (`MBUI_SCRIPT`) MUST NOT commit health even if app is ready.
  int wakes_before = wake_calls;
  mb_host_update_mark_ready();
  assert(wake_calls == wakes_before + 1);
  assert(setenv("MBUI_WINDOW", "1", 1) == 0);
  update_commit_health_once();
  assert(update_health_sent == 0);
  unsetenv("MBUI_WINDOW");
  assert(setenv("MBUI_SCRIPT", "shot", 1) == 0);
  update_commit_health_once();
  assert(update_health_sent == 0);
  unsetenv("MBUI_SCRIPT");

  // 3. Main window after `mb_host_update_mark_ready()` MUST spawn `commit-health` once with exact args + inherited env.
  update_commit_health_once();
  assert(update_health_sent == 1);
  // Wait up to 3s for detached worker thread to invoke mock helper.
  gchar *log_text = NULL;
  for (int i = 0; i < 60; i++) {
    if (g_file_get_contents(helper_log, &log_text, NULL, NULL) && log_text && strchr(log_text, '\n')) break;
    g_clear_pointer(&log_text, g_free);
    g_usleep(50000);
  }
  assert(log_text != NULL);
  char *expected_sdir = g_build_filename(xdg_data, test_app_id, "updater", NULL);
  char *expected_line = g_strdup_printf("commit-health|--state-dir|%s|--build|2042|--pid|%d|nonce-xyz-99\n",
                                        expected_sdir, (int)getpid());
  assert(strcmp(log_text, expected_line) == 0);
  g_free(expected_line);
  g_free(expected_sdir);
  g_free(log_text);

  // 4. Subsequent frame calls are strictly idempotent (no second spawn).
  update_commit_health_once();
  g_usleep(100000);
  assert(g_file_get_contents(helper_log, &log_text, NULL, NULL));
  int lines = 0;
  for (const char *p = log_text; *p; p++)
    if (*p == '\n') lines++;
  assert(lines == 1);
  assert(quit_calls == 0);
  (void)schedule_calls;
  g_free(log_text);

  // 5. `update_put()` MUST reject missing or mismatched SHA-256 and delete tampered archive.
  char *tampered = g_build_filename(tmp, "tampered.tar.gz", NULL);
  write_text_file(tampered, "corrupted payload");
  char *why = update_put(tampered, "");
  assert(why != NULL && strstr(why, "missing expected SHA-256") != NULL);
  g_free(why);
  why = update_put(tampered, "0000000000000000000000000000000000000000000000000000000000000000");
  assert(why != NULL && strstr(why, "SHA-256") != NULL);
  assert(!g_file_test(tampered, G_FILE_TEST_EXISTS));
  g_free(why);
  g_free(tampered);

  // 6. `update_on_quit()` skips when `update_applying_now` is set or in a child window.
  char *staged = g_build_filename(tmp, "quit_staged.tar.gz", NULL);
  write_text_file(staged, "keep-me");
  update_phase = "ready";
  update_ready = g_strdup(staged);
  update_ready_sha256 = g_strdup("0000000000000000000000000000000000000000000000000000000000000000");
  update_applying_now = 1;
  update_on_quit();
  assert(update_ready != NULL && g_file_test(staged, G_FILE_TEST_EXISTS));
  update_applying_now = 0;
  assert(setenv("MBUI_WINDOW_OF", "parent", 1) == 0);
  update_on_quit();
  assert(update_ready != NULL && g_file_test(staged, G_FILE_TEST_EXISTS));
  unsetenv("MBUI_WINDOW_OF");
  // Now clean quit runs SHA-256 check, catches mismatch, and clears `update_ready` + deletes tampered file.
  update_on_quit();
  assert(update_ready == NULL && update_ready_sha256 == NULL);
  assert(!g_file_test(staged, G_FILE_TEST_EXISTS));
  g_free(staged);

  g_free(helper_bin);
  g_free(helper_log);
  g_free(state_path);
  g_free(ver_file);
  g_free(slot_exe);
  g_free(slot_dir);
  g_free(xdg_data);
}

int main(void) {
  char tmpl[] = "/tmp/invar_linux_updater_test_XXXXXX";
  char *tmp = mkdtemp(tmpl);
  assert(tmp != NULL);
  char *xdg_data = g_build_filename(tmp, "xdg_data", NULL);
  assert(g_mkdir_with_parents(xdg_data, 0700) == 0);
  assert(setenv("XDG_DATA_HOME", xdg_data, 1) == 0);
  g_free(xdg_data);

  test_build_from_filename();
  test_slot_launcher_resolution(tmp);
  test_bad_build_and_health_commit(tmp);

  char *rm_argv[] = {"rm", "-rf", tmp, NULL};
  g_spawn_sync(NULL, rm_argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
  printf("linux_updater_test: ok\n");
  return 0;
}
