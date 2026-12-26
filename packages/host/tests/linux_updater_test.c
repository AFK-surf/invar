// Native unit test for Linux slot-trial updater host hooks (`linux_update.h` + `linux_life.h` path helper).
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <glib.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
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
static void away_frame_soon(void) {}  // (linux_app.c: the frame built while no window is on the screen)
static void quit_now(void) { quit_calls++; }
static int app_link(const char *s) { return s && !strncmp(s, "myapp:", 6); }
static int window_run(void) { return 0; }
static int life_quitting = 0;  // (linux_life.h: quitting)
static int life_quit_deferred = 0, life_shutting_down = 0;
static int life_leaving(void) { return life_quitting || life_quit_deferred; }

static const char *test_sight;  // the file made as the app goes out of sight
static void life_out_of_sight(void) {
  if (test_sight) close(open(test_sight, O_CREAT | O_WRONLY, 0600));
}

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

static int said_retrying = 0;
#define UPDATE_SAID(phase) (strcmp((phase), "retrying") ? (void)0 : (void)said_retrying++)

#define UPDATE_LOCK_WAIT_MS 300
#include "linux_slot_path.h"
static int test_closing_ms = 120000;
#define CLOSING_WAIT_MS test_closing_ms
#include "linux_closing.h"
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
  unsetenv("INVAR_WINDOW");
  unsetenv("INVAR_WINDOW_OF");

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
  unsetenv("INVAR_UPDATER_BIN");
  assert(setenv("TEST_UPDATER_NONCE", "nonce-xyz-99", 1) == 0);

  char *found = update_find_helper();
  assert(found != NULL && strcmp(found, helper_bin) == 0);
  g_free(found);

  // 1. Before `mb_host_update_mark_ready()`, first-frame hook MUST NOT spawn helper or latch `update_health_sent`.
  update_commit_health_once();
  assert(update_health_sent == 0);
  assert(!g_file_test(helper_log, G_FILE_TEST_EXISTS));

  // 2. Child windows and scripted runs (`INVAR_SCRIPT`) MUST NOT commit health even if app is ready.
  int wakes_before = wake_calls;
  mb_host_update_mark_ready();
  assert(wake_calls == wakes_before + 1);
  assert(setenv("INVAR_WINDOW", "1", 1) == 0);
  update_commit_health_once();
  assert(update_health_sent == 0);
  unsetenv("INVAR_WINDOW");
  assert(setenv("INVAR_SCRIPT", "shot", 1) == 0);
  update_commit_health_once();
  assert(update_health_sent == 0);
  unsetenv("INVAR_SCRIPT");

  // 3. Main window after `mb_host_update_mark_ready()` MUST spawn `commit-health` once with exact args + inherited env.
  update_commit_health_once();
  assert(update_health_sent == 1);
  // Wait up to 5s for detached worker thread to invoke mock helper.
  gchar *log_text = NULL;
  for (int i = 0; i < 100; i++) {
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

  // 5. `update_on_quit()` skips when `update_applying_now` is set or in a child window.
  char *staged = g_build_filename(tmp, "quit_staged.tar.gz", NULL);
  write_text_file(staged, "keep-me");
  update_phase = "ready";
  update_ready = g_strdup(staged);
  update_ready_sha256 = g_strdup("0000000000000000000000000000000000000000000000000000000000000000");
  update_applying_now = 1;
  update_on_quit();
  assert(update_ready != NULL && g_file_test(staged, G_FILE_TEST_EXISTS));
  update_applying_now = 0;
  assert(setenv("INVAR_WINDOW_OF", "parent", 1) == 0);
  update_on_quit();
  assert(update_ready != NULL && g_file_test(staged, G_FILE_TEST_EXISTS));
  unsetenv("INVAR_WINDOW_OF");
  g_clear_pointer(&update_ready, g_free);
  g_clear_pointer(&update_ready_sha256, g_free);
  update_phase = "idle";
  g_unlink(staged);
  g_free(staged);

  g_free(helper_bin);
  g_free(helper_log);
  g_free(state_path);
  g_free(ver_file);
  g_free(slot_exe);
  g_free(slot_dir);
  g_free(xdg_data);
}

// ---- the install by a process of its own ----

static void run(const char *script, const char *a, const char *b, const char *c) {
  char *argv[] = {"/bin/sh", "-ec", (char *)script, "run", (char *)a, (char *)b, (char *)c, NULL};
  int status = -1;
  assert(g_spawn_sync(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL, &status, NULL));
  assert(status == 0);
}

// A release of the app: its folder with the program, VERSION and `install.sh`, as `updates/<name>`; its SHA-256.
static const char *package_program;  // the file its program is a copy of (NULL: a script)
static char *make_package(int build, const char *program, const char *install, char **sha) {
  char *name = g_strdup_printf("demo-app-0.1.%d-%s-linux.tar.gz", build, own_arch());
  char *dir = update_dir("updates"), *path = g_build_filename(dir, name, NULL);
  char *make = update_dir("make"), *folder = g_build_filename(make, "demo-app", NULL), *version = g_strdup_printf("0.1.%d\n", build);
  char *f = g_build_filename(folder, program, NULL), *v = g_build_filename(folder, "VERSION", NULL);
  char *i = g_build_filename(folder, "install.sh", NULL);
  run("rm -rf \"$1\"; mkdir -p \"$1/demo-app\" \"$2\"", make, dir, NULL);
  char *body = g_strdup_printf("#!/bin/sh\necho %d >> \"$XDG_DATA_HOME/opened.log\"\n"
                               "exec \"$INVAR_UPDATER_STATE_DIR/../demo-updater\" commit-health --state-dir "
                               "\"$INVAR_UPDATER_STATE_DIR\" --build %d --pid $$\n", build, build);
  if (package_program) run("cp \"$1\" \"$2\"", package_program, f, NULL);
  else write_text_file(f, body);
  assert(chmod(f, 0755) == 0);
  write_text_file(v, version);
  write_text_file(i, install);
  const char *helper = getenv("TEST_UPDATER");
  if (helper) run("cp \"$1\" \"$2/demo-updater\"", helper, folder, NULL);
  run("tar -czf \"$1\" -C \"$2\" demo-app; rm -rf \"$2\"", path, make, NULL);
  *sha = update_sha256(path);
  g_free(body), g_free(name), g_free(dir), g_free(make), g_free(folder), g_free(version), g_free(f), g_free(v), g_free(i);
  return path;
}

static int wait_for(const char *path, int ms) {
  for (int t = 0; t < ms && !g_file_test(path, G_FILE_TEST_EXISTS); t += 20) g_usleep(20000);
  return g_file_test(path, G_FILE_TEST_EXISTS);
}

static int wait_phase(const char *phase, int ms) {
  for (int t = 0; t < ms && strcmp(*(const char *volatile *)&update_phase, phase); t += 20) g_usleep(20000);
  return !strcmp(update_phase, phase);
}

static int lock_free_within(int ms) {
  for (int t = 0;; t += 20) {
    int fd = update_lock_take();
    if (fd >= 0) {
      close(fd);
      return 1;
    }
    assert(fd == -1);
    if (t >= ms) return 0;
    g_usleep(20000);
  }
}

static void set_ready(const char *tgz, const char *sha) {
  g_free(update_ready), g_free(update_ready_sha256);
  update_ready = g_strdup(tgz), update_ready_sha256 = g_strdup(sha);
  update_phase = "ready";
  update_in_place = 0;
}

static int left_behind(void) {
  char *dir = update_dir("updates");
  GDir *d = g_dir_open(dir, 0, NULL);
  int n = 0;
  for (const char *f; d && (f = g_dir_read_name(d));) n += g_str_has_prefix(f, "stage");
  if (d) g_dir_close(d);
  g_free(dir);
  return n;
}

static void test_install_process(const char *tmp) {
  char *done = g_build_filename(tmp, "installed", NULL), *fds = g_build_filename(tmp, "fds", NULL);
  char *leaky = g_build_filename(tmp, "leaky", NULL), *slow = g_build_filename(tmp, "slow", NULL);
  char *helper_log = g_build_filename(tmp, "helper.log", NULL), *sha = NULL, *sum = NULL;
  char *path_was = g_strdup(getenv("PATH")), *path_slow = g_strdup_printf("%s:%s", slow, path_was);
  assert(setenv("TEST_DONE", done, 1) == 0 && setenv("TEST_FDS", fds, 1) == 0);
  sum = g_build_filename(slow, "sha256sum", NULL);
  char *real = g_find_program_in_path("sha256sum");
  assert(real);
  char *body = g_strdup_printf("#!/bin/sh\nsleep 3\nexec %s \"$@\"\n", real);
  write_text_file(sum, body);
  assert(chmod(sum, 0755) == 0);
  g_free(body);

  // 1. quit with the check and the installer held up 3 s each: at once; the install ends after the app and its whole
  // process group are gone, having none of the app's descriptors but the lock, which it lets go as it ends.
  char *pkg = make_package(2043, "demo-app",
                           "sleep 3\nls -l /proc/self/fd > \"$TEST_FDS\"\necho 2043 > \"$TEST_DONE.part\"\n"
                           "mv \"$TEST_DONE.part\" \"$TEST_DONE\"\n", &sha);
  gint64 t0 = g_get_monotonic_time();
  pid_t app = fork();
  assert(app >= 0);
  if (!app) {
    setpgid(0, 0);
    setenv("PATH", path_slow, 1);
    // (as a program that is not careful has them: not marked to be closed)
    int a = open(leaky, O_CREAT | O_RDWR, 0600), sv[2];
    if (a < 0 || socketpair(AF_UNIX, SOCK_STREAM, 0, sv)) _exit(9);
    set_ready(pkg, sha);
    gint64 q = g_get_monotonic_time();
    update_on_quit();
    int ms = (int)((g_get_monotonic_time() - q) / 1000);
    printf("quit with an update ready: %d ms\n", ms);
    fflush(stdout);
    _exit(update_ready ? 8 : ms < 1000 ? 0 : 7);
  }
  int status = -1;
  assert(waitpid(app, &status, 0) == app && status == 0);
  assert(g_get_monotonic_time() - t0 < 2 * G_USEC_PER_SEC);
  kill(-app, SIGKILL);  // (none is left in it, or what is)
  assert(!g_file_test(done, G_FILE_TEST_EXISTS));
  // 2. meanwhile: the app opened again neither installs, nor fails, nor takes the archive in use away.
  assert(update_lock_take() == -1);
  set_ready(pkg, sha);
  update_on_quit();
  assert(update_ready && !strcmp(update_phase, "ready"));
  mb_host_update_apply(NULL);
  assert(update_ready && !strcmp(update_phase, "ready"));
  char *name = g_strdup_printf("demo-app-0.1.2050-%s-linux.tar.gz", own_arch());
  mb_host_update_fetch((moonbit_string_t)(void *)"http://127.0.0.1:1/x", (moonbit_string_t)(void *)sha, 16,
                       (moonbit_string_t)(void *)name, 0, (moonbit_string_t)(void *)"");
  assert(wait_phase("idle", 5000));
  g_usleep(50000);
  assert(!update_working && g_file_test(pkg, G_FILE_TEST_EXISTS));
  assert(wait_for(done, 15000));
  assert(g_get_monotonic_time() - t0 >= 6 * G_USEC_PER_SEC);
  assert(lock_free_within(5000));
  assert(!g_file_test(pkg, G_FILE_TEST_EXISTS) && left_behind() == 0);
  char *had = NULL;
  assert(g_file_get_contents(fds, &had, NULL, NULL));
  assert(strstr(had, "apply.lock") && !strstr(had, "leaky") && !strstr(had, "socket:"));
  g_free(had), g_free(pkg), g_free(sha);
  g_unlink(done);

  // 3. what is not to be installed is not, and why.
  struct {
    int build;
    const char *program, *install, *why;
    int kept;
  } bad[] = {{2043, "demo-app", "exit 0\n", "archive changed before apply (SHA-256)", 0},
             {2042, "demo-app", "touch \"$TEST_DONE\"\n", "not newer", 1},
             {2099, "demo-app", "touch \"$TEST_DONE\"\n", "quarantined after a previous failed update", 1},
             {2043, "other", "touch \"$TEST_DONE\"\n", "not this app", 1},
             {2043, "demo-app", "exit 4\n", "its installer failed", 1}};
  for (size_t i = 0; i < G_N_ELEMENTS(bad); i++) {
    pkg = make_package(bad[i].build, bad[i].program, bad[i].install, &sha);
    if (i == 0) write_text_file(pkg, "another file");
    GPid pid = update_install_start(pkg, sha, update_lock_take());
    assert(pid && waitpid(pid, &status, 0) == pid);
    const char *why = update_install_why(status);
    if (!why || strcmp(why, bad[i].why)) fprintf(stderr, "case %zu: %s\n", i, why ? why : "installed");
    assert(why && !strcmp(why, bad[i].why));
    assert(g_file_test(pkg, G_FILE_TEST_EXISTS) == bad[i].kept && !g_file_test(done, G_FILE_TEST_EXISTS));
    int left = left_behind(), let_go = lock_free_within(5000);
    if (left || !let_go) fprintf(stderr, "case %zu: %d folders left, lock let go: %d\n", i, left, let_go);
    assert(!left && let_go);
    g_unlink(pkg), g_free(pkg), g_free(sha);
  }

  // 4. the system on its way down: none started, the archive kept.
  pkg = make_package(2043, "demo-app", "sleep 1\necho 2043 > \"$TEST_DONE\"\n", &sha);
  set_ready(pkg, sha);
  life_shutting_down = 1;
  update_on_quit();
  mb_host_update_apply(NULL);
  assert(update_ready && !strcmp(update_phase, "ready") && lock_free_within(0));
  life_shutting_down = 0;

  // 5. the app closed while it is put in place to be opened again: it is installed, and not opened again.
  g_unlink(helper_log);
  app = fork();
  assert(app >= 0);
  if (!app) {
    mb_host_update_apply(NULL);
    if (strcmp(update_phase, "installing")) _exit(6);
    life_quitting = 1;
    update_on_quit();
    _exit(0);
  }
  assert(waitpid(app, &status, 0) == app && status == 0);
  assert(!g_file_test(done, G_FILE_TEST_EXISTS) && wait_for(done, 5000) && lock_free_within(5000));
  g_usleep(200000);
  assert(!g_file_test(helper_log, G_FILE_TEST_EXISTS));
  g_unlink(done), g_free(pkg), g_free(sha);

  // 6. closed, its quit put off while the app saves, as the install ends: not opened again; the quit called off, the
  // person's press opens it again without another install.
  pkg = make_package(2043, "demo-app", "echo 2043 > \"$TEST_DONE\"\n", &sha);
  set_ready(pkg, sha);
  life_quit_deferred = 1;
  mb_host_update_apply(NULL);
  assert(!strcmp(update_phase, "ready"));  // (nothing begins on the way out)
  life_quit_deferred = 0;
  mb_host_update_apply(NULL);
  assert(!strcmp(update_phase, "installing"));
  life_quit_deferred = 1;
  assert(wait_phase("ready", 5000) && update_in_place && quit_calls == 0);
  assert(g_file_test(done, G_FILE_TEST_EXISTS) && !g_file_test(helper_log, G_FILE_TEST_EXISTS));
  g_unlink(done);
  update_on_quit();
  assert(lock_free_within(0));
  life_quit_deferred = 0;
  mb_host_update_apply(NULL);
  assert(update_applying_now && quit_calls == 1 && wait_for(helper_log, 10000));
  assert(!g_file_test(done, G_FILE_TEST_EXISTS));
  update_applying_now = 0, quit_calls = 0;
  set_ready("", "");
  g_clear_pointer(&update_ready, g_free);
  update_phase = "idle";

  // 7. the lock of a process that is killed is free.
  app = fork();
  assert(app >= 0);
  if (!app) {
    if (update_lock_take() >= 0) kill(getpid(), SIGKILL);
    _exit(1);
  }
  assert(waitpid(app, &status, 0) == app && WIFSIGNALED(status) && lock_free_within(0));

  unsetenv("TEST_DONE"), unsetenv("TEST_FDS");
  g_free(pkg), g_free(sha), g_free(real), g_free(sum), g_free(name), g_free(done), g_free(fds), g_free(leaky);
  g_free(slow), g_free(helper_log), g_free(path_was), g_free(path_slow);
  printf("install process: ok\n");
}

// An installer that replaces the app's one folder (`<root>/app`, no slots), held up before and after it does.
static const char flat_install[] =
    "set -eu\n"
    "here=${0%/*} dest=$XDG_DATA_HOME/dev.invar.updater_test/app\n"
    "rm -rf \"$dest.new\" \"$dest.old\"\n"
    "cp -R \"$here\" \"$dest.new\"\n"
    "sleep \"${TEST_HOLD:-0}\"\n"
    "[ -z \"${TEST_FAIL:-}\" ] || exit 4\n"
    "if [ -d \"$dest\" ]; then mv \"$dest\" \"$dest.old\"; fi\n"
    "mv \"$dest.new\" \"$dest\"\n"
    "sleep \"${TEST_HOLD:-0}\"\n"
    "rm -rf \"$dest.old\"\n";

static void set_flat(int build, const char *program) {
  char *app = g_build_filename(g_get_user_data_dir(), test_app_id, "app", NULL), *v = g_strdup_printf("0.1.%d", build);
  run("rm -rf \"$1\"; mkdir -p \"$1\"; cp \"$2\" \"$1/demo-app\"; chmod 755 \"$1/demo-app\"; echo \"$3\" > \"$1/VERSION\"",
      app, program, v);
  g_free(app), g_free(v);
}

// `--opened <file>`: this program as the app in its folder, opened by the person: the build it runs, and from where.
static int opened(const char *out) {
  closing_wait();
  char *self = g_file_read_link("/proc/self/exe", NULL), *dir = g_path_get_dirname(self), *text = NULL;
  char *version = g_build_filename(dir, "VERSION", NULL);
  g_usleep(300 * 1000);  // (still there a while later)
  g_file_get_contents(version, &text, NULL, NULL);
  char *line = g_strdup_printf("%s %s\n", text ? g_strstrip(text) : "none", self);
  int fd = open(out, O_WRONLY | O_CREAT | O_APPEND, 0600);
  return fd >= 0 && write(fd, line, strlen(line)) == (ssize_t)strlen(line) ? 0 : 1;
}

// An app with no slots, quit with an update ready: out of sight at once, gone once its folder is replaced, and opened
// again meanwhile only then: `want` the build each such run is of.
static void quit_flat(const char *tmp, const char *self, int fails, int applying, const char *want) {
  char *sight = g_build_filename(tmp, "sight", NULL), *log = g_build_filename(tmp, "flat.log", NULL), *sha = NULL;
  char *app_exe = g_build_filename(g_get_user_data_dir(), test_app_id, "app", "demo-app", NULL);
  char *was = own_exe;
  g_unlink(sight), g_unlink(log);
  set_flat(2042, self);
  package_program = self;
  char *pkg = make_package(2043, "demo-app", flat_install, &sha);
  package_program = NULL;
  assert(setenv("TEST_HOLD", "1.5", 1) == 0);
  if (fails) assert(setenv("TEST_FAIL", "1", 1) == 0);
  gint64 t0 = g_get_monotonic_time();
  pid_t app = fork();
  assert(app >= 0);
  if (!app) {
    own_exe = app_exe;
    test_sight = sight;
    set_ready(pkg, sha);
    if (applying) mb_host_update_apply(NULL);
    update_on_quit();
    _exit(life_quitting != applying || quit_calls);
  }
  assert(wait_for(sight, 5000));
  int hidden = (int)((g_get_monotonic_time() - t0) / 1000), status = -1;
  assert(waitpid(app, &status, WNOHANG) == 0);
#ifdef __linux__
  char *argv[] = {app_exe, "--opened", log, NULL};
  GPid again[3];
  for (int i = 0; i < 3; i++) {
    // (two before the folder is replaced, one after)
    if (i == 2) g_usleep(2200 * 1000);
    assert(fails || waitpid(app, &status, WNOHANG) == 0);
    assert(g_spawn_async(NULL, argv, NULL, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &again[i], NULL));
  }
#endif
  if (!fails) assert(!g_file_test(log, G_FILE_TEST_EXISTS));
  assert(waitpid(app, &status, 0) == app && status == 0);
  int gone = (int)((g_get_monotonic_time() - t0) / 1000);
  assert(gone >= (fails ? 1500 : 3000));
  char *old = g_strconcat(g_get_user_data_dir(), "/", test_app_id, "/app.old", NULL);
  assert(!g_file_test(old, G_FILE_TEST_EXISTS) && lock_free_within(5000));
#ifdef __linux__
  char *line = g_strdup_printf("%s %s\n", want, app_exe), *three = g_strconcat(line, line, line, NULL), *said = NULL;
  for (int i = 0; i < 3; i++) assert(waitpid(again[i], &status, 0) == again[i] && status == 0);
  assert(g_file_get_contents(log, &said, NULL, NULL));
  if (strcmp(said, three)) fprintf(stderr, "opened again:\n%swanted:\n%s", said, three);
  assert(!strcmp(said, three));
  g_free(line), g_free(three), g_free(said);
#else
  (void)want;
#endif
  printf("no slots%s%s: out of sight after %d ms, gone after %d ms\n", applying ? ", closed while it installs" : "",
         fails ? ", its installer failing" : "", hidden, gone);
  unsetenv("TEST_HOLD"), unsetenv("TEST_FAIL");
  own_exe = was;
  g_unlink(pkg);
  g_free(old), g_free(pkg), g_free(sha), g_free(sight), g_free(log), g_free(app_exe);
}

static void term_for_the_loop(int sig) { (void)sig; }

// An app with no slots whose installer does not end: gone after CLOSING_WAIT_MS (1 s here), or at once on a SIGTERM,
// though the app had given that to its loop; the install goes on by itself, to its end.
static void quit_stuck(const char *tmp, const char *self, int applying, int term) {
  char *sight = g_build_filename(tmp, "sight", NULL), *go = g_build_filename(tmp, "go", NULL), *sha = NULL;
  char *done = g_build_filename(tmp, "stuck-done", NULL), *began = g_build_filename(tmp, "stuck-began", NULL);
  assert(setenv("TEST_GO", go, 1) == 0 && setenv("TEST_DONE", done, 1) == 0 && setenv("TEST_BEGAN", began, 1) == 0);
  set_flat(2042, self);
  char *pkg = make_package(2043, "demo-app", "touch \"$TEST_BEGAN\"\ni=0\n"
                                             "while [ ! -e \"$TEST_GO\" ] && [ $i -lt 300 ]; do sleep 0.1; i=$((i + 1)); done\n"
                                             "touch \"$TEST_DONE\"\n", &sha);
  gint64 t0 = g_get_monotonic_time();
  pid_t app = fork();
  assert(app >= 0);
  if (!app) {
    own_exe = g_build_filename(g_get_user_data_dir(), test_app_id, "app", "demo-app", NULL);
    test_sight = sight;
    test_closing_ms = term ? 20000 : 1000;
    signal(SIGTERM, term_for_the_loop);
    set_ready(pkg, sha);
    if (applying) mb_host_update_apply(NULL);
    update_on_quit();
    _exit(0);
  }
  assert(wait_for(sight, 5000) && wait_for(began, 5000));
  if (term) {
    t0 = g_get_monotonic_time();
    assert(kill(app, SIGTERM) == 0);
  }
  int status = -1;
  assert(waitpid(app, &status, 0) == app);
  int ms = (int)((g_get_monotonic_time() - t0) / 1000);
  if (term) assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM && ms < 1000);
  else assert(status == 0 && ms >= 1000 && ms < 3000);
  assert(!closing_held() && update_lock_take() == -1 && !g_file_test(done, G_FILE_TEST_EXISTS));
  write_text_file(go, "");
  assert(wait_for(done, 5000) && lock_free_within(5000) && !g_file_test(pkg, G_FILE_TEST_EXISTS));
  printf("no slots, the installer not ending%s: gone %d ms after %s\n", applying ? ", closed while it installs" : "", ms,
         term ? "a SIGTERM" : "the quit");
  g_unlink(sight), g_unlink(go), g_unlink(done), g_unlink(began);
  unsetenv("TEST_GO"), unsetenv("TEST_DONE"), unsetenv("TEST_BEGAN");
  g_free(sight), g_free(go), g_free(done), g_free(began), g_free(pkg), g_free(sha);
}

static void test_no_slots(const char *tmp, const char *self) {
  char *slot = g_build_filename(g_get_user_data_dir(), test_app_id, "releases", "2042", "demo-app", NULL);
  char *flat = g_build_filename(g_get_user_data_dir(), test_app_id, "app", "demo-app", NULL);
  assert(linux_in_slot(slot) && !linux_in_slot(flat) && !linux_in_slot("/opt/releases/2042/demo-app") && !linux_in_slot(NULL));
  g_free(slot), g_free(flat);
  quit_flat(tmp, self, 0, 0, "0.1.2043");
  quit_flat(tmp, self, 0, 1, "0.1.2043");
  quit_flat(tmp, self, 1, 0, "0.1.2042");
  for (int i = 0; i < 4; i++) quit_stuck(tmp, self, i & 1, i & 2);
}

// An installer that leaves a process running: the lock is not kept by it.
static void test_left_running(const char *tmp) {
  char *flock_there = g_find_program_in_path("flock"), *left = g_build_filename(tmp, "left", NULL), *text = NULL, *sha = NULL;
  if (!flock_there) {
    printf("linux_updater_test: no flock program; skipped the installer that leaves a process running\n");
    g_free(left);
    return;
  }
  assert(setenv("TEST_LEFT", left, 1) == 0);
  char *pkg = make_package(2043, "demo-app", "sleep 60 &\necho $! > \"$TEST_LEFT\"\n", &sha);
  int status = -1;
  GPid pid = update_install_start(pkg, sha, update_lock_take());
  assert(pid && waitpid(pid, &status, 0) == pid && status == 0);
  assert(lock_free_within(0));
  assert(g_file_get_contents(left, &text, NULL, NULL));
  pid_t running = (pid_t)atoi(text);
  assert(running > 1 && kill(running, 0) == 0);
  kill(running, SIGKILL);
  unsetenv("TEST_LEFT");
  g_free(flock_there), g_free(left), g_free(text), g_free(pkg), g_free(sha);
}

// `--kill-at <n> new|same|flat`, run by scripts/check-linux-update-kill.sh with an XDG_DATA_HOME of its own, the real slot
// updater (TEST_UPDATER) and linux_kill_step.c (TEST_KILL_SO): build 2042 installed as an app's installer does
// (DESKTOP.md's contract), 2043 installed over it (`same`: over a 2043 staged already) and everything of that install
// killed before its n-th change to the disk; then the app is started. 0: it opened, and the next update went in;
// 3: the install was through before n. `flat`: an app with no slots, its folder replaced; 4: killed between the two
// moves, the app is not there (its old folder is, beside), till an installer is run again.
static const char model_install[] =
    "set -e\n"
    "here=${0%/*} root=$XDG_DATA_HOME/dev.invar.updater_test state=$XDG_DATA_HOME/dev.invar.updater_test/updater\n"
    "build=$(cat \"$here/VERSION\") build=${build##*.}\n"
    "mkdir -p \"$root/releases\" \"$root/app\" \"$state\"\n"
    "rm -rf \"$root\"/releases/*.staging.*\n"
    "cp -R \"$here\" \"$root/releases/$build.staging.$$\"\n"
    "\"$here/demo-updater\" stage-slot --root \"$root\" --state-dir \"$state\" --exe demo-app --build \"$build\" \\\n"
    "  --promote-from \"$root/releases/$build.staging.$$\"\n"
    "cp \"$here/demo-updater\" \"$root/.demo-updater.$$\"\n"
    "mv -f \"$root/.demo-updater.$$\" \"$root/demo-updater\"\n"
    "printf '#!/bin/sh\\nexec \"%s/demo-updater\" launch-slot --root \"%s\" --state-dir \"%s\" --exe demo-app "
    "--health-timeout-ms 5000\\n' \"$root\" \"$root\" \"$state\" > \"$root/app/.demo-app.$$\"\n"
    "chmod 755 \"$root/app/.demo-app.$$\"\n"
    "mv -f \"$root/app/.demo-app.$$\" \"$root/app/demo-app\"\n";

static const char *kill_install = model_install;
static int install_model(int build) {
  char *sha = NULL, *pkg = make_package(build, "demo-app", kill_install, &sha);
  int lock = update_lock_take(), status = -1;
  assert(lock >= 0);
  GPid pid = update_install_start(pkg, sha, lock);
  assert(pid && waitpid(pid, &status, 0) == pid);
  g_free(pkg), g_free(sha);
  return status;
}

// Poll until `path` is readable, ends with a newline, and its last line parses to a build > 0.
static int wait_opened_build(const char *path, int ms) {
  gint64 deadline = g_get_monotonic_time() + (gint64)ms * 1000;
  for (;;) {
    gchar *text = NULL;
    if (g_file_get_contents(path, &text, NULL, NULL) && text) {
      size_t len = strlen(text);
      if (len > 0 && text[len - 1] == '\n') {
        g_strchomp(text);
        const char *last = strrchr(text, '\n');
        int build = atoi(last ? last + 1 : text);
        g_free(text);
        if (build > 0) return build;
      } else {
        g_free(text);
      }
    } else {
      g_free(text);
    }
    if (g_get_monotonic_time() >= deadline) return 0;
    g_usleep(20000);
  }
}

// the app started by what its desktop entry runs: the build that opened, 0 none
static int open_model(void) {
  char *log = g_build_filename(getenv("XDG_DATA_HOME"), "opened.log", NULL);
  char *wrapper = g_build_filename(getenv("XDG_DATA_HOME"), test_app_id, "app", "demo-app", NULL);
  g_unlink(log);
  char *argv[] = {wrapper, NULL};
  g_spawn_sync(NULL, argv, NULL, G_SPAWN_DEFAULT, NULL, NULL, NULL, NULL, NULL, NULL);
  int build = wait_opened_build(log, 15000);
  g_free(log), g_free(wrapper);
  return build;
}

static int kill_at(const char *at, const char *what) {
  char *count = g_build_filename(g_get_user_data_dir(), "steps", NULL);
  // (this run's own version, read once: below every build installed here)
  char *version = g_build_filename(g_get_user_data_dir(), "run", "VERSION", NULL);
  write_text_file(version, "0.1.2041\n");
  own_exe = g_build_filename(g_get_user_data_dir(), "run", "demo-app", NULL);
  assert(mb_host_app_version() == 2041);
  int flat = !strcmp(what, "flat");
  if (flat) kill_install = flat_install;
  assert(install_model(2042) == 0 && open_model() == 2042);
  if (!strcmp(what, "same")) assert(install_model(2043) == 0);
  assert(setenv("KILL_AT", at, 1) == 0 && setenv("KILL_COUNT", count, 1) == 0);
  char *sha = NULL, *pkg = make_package(2043, "demo-app", kill_install, &sha);
  assert(setenv("LD_PRELOAD", getenv("TEST_KILL_SO"), 1) == 0);
  int status = -1;
  GPid pid = update_install_start(pkg, sha, update_lock_take());
  unsetenv("LD_PRELOAD");
  assert(pid && waitpid(pid, &status, 0) == pid);
  int through = status == 0;
  if (!through && !(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL)) {
    fprintf(stderr, "step %s (%s): the install ended with %d, not killed\n", at, what, status);
    return 1;
  }
  if (!lock_free_within(5000)) {
    fprintf(stderr, "step %s (%s): the lock is still held\n", at, what);
    return 1;
  }
  char *app = g_build_filename(g_get_user_data_dir(), test_app_id, "app", NULL), *old = g_strconcat(app, ".old/demo-app", NULL);
  int missing = flat && !g_file_test(app, G_FILE_TEST_EXISTS) && g_file_test(old, G_FILE_TEST_IS_EXECUTABLE);
  int opened = missing ? 2042 : open_model();
  if (opened != 2043 && (through || opened != 2042)) {
    fprintf(stderr, "step %s (%s): build %d opened\n", at, what, opened);
    return 1;
  }
  int next = install_model(2044) == 0 ? open_model() : -1;
  if (next != 2044 || left_behind()) {
    fprintf(stderr, "step %s (%s): %d opened, then the next update: %d\n", at, what, opened, next);
    return 1;
  }
  printf("step %s (%s): %s, opened %d\n", at, what, through ? "through" : missing ? "killed, not there" : "killed", opened);
  return through ? 3 : missing ? 4 : 0;
}

typedef struct {
  int listen_fd;
  int saw_range_8;
  int saw_range_16;
  int saw_no_cache;
} SoupLoopbackServer;

static void send_all(int fd, const char *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = send(fd, data + off, len - off, MSG_NOSIGNAL);
    if (n <= 0) break;
    off += (size_t)n;
  }
}

static gpointer soup_loopback_thread(gpointer arg) {
  SoupLoopbackServer *srv = (SoupLoopbackServer *)arg;
  for (int i = 0; i < 4; i++) {
    int cfd = accept(srv->listen_fd, NULL, NULL);
    if (cfd < 0) break;
    char req[4096];
    size_t got = 0;
    while (got + 1 < sizeof req) {
      ssize_t n = recv(cfd, req + got, sizeof req - 1 - got, 0);
      if (n <= 0) break;
      got += (size_t)n;
      req[got] = '\0';
      if (strstr(req, "\r\n\r\n")) break;
    }
    if (i == 0) {
      if (strstr(req, "Cache-Control: no-cache") || strstr(req, "cache-control: no-cache")) srv->saw_no_cache = 1;
      const char *resp =
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 16\r\n"
          "Connection: close\r\n\r\n"
          "01234567";
      send_all(cfd, resp, strlen(resp));
    } else if (i == 1) {
      if (strstr(req, "Range: bytes=8-") || strstr(req, "range: bytes=8-")) srv->saw_range_8 = 1;
      const char *resp =
          "HTTP/1.1 206 Partial Content\r\n"
          "Content-Length: 8\r\n"
          "Content-Range: bytes 8-15/16\r\n"
          "Connection: close\r\n\r\n"
          "89abcdef";
      send_all(cfd, resp, strlen(resp));
    } else if (i == 2) {
      if (strstr(req, "Range: bytes=16-") || strstr(req, "range: bytes=16-")) srv->saw_range_16 = 1;
      const char *resp =
          "HTTP/1.1 416 Range Not Satisfiable\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n\r\n";
      send_all(cfd, resp, strlen(resp));
    } else {
      const char *resp =
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 4\r\n"
          "Connection: close\r\n\r\n"
          "PNG!";
      send_all(cfd, resp, strlen(resp));
    }
    close(cfd);
  }
  close(srv->listen_fd);
  return NULL;
}

static void test_dlopen_libsoup(const char *tmp) {
  // 1. Missing shared object MUST fail cleanly and zero all function pointers.
  MbSoupApi missing;
  memset(&missing, 0x5a, sizeof missing);
  assert(mb_soup_load_from("libinvar_nonexistent_soup_999.so.0", &missing) == 0);
  assert(missing.soup_session_new == NULL);
  assert(missing.soup_message_headers_iter_next == NULL);

  // 2. When libsoup is unavailable, `update_fetch_with_soup(NULL, ...)` fails cleanly without retry or creating `.part`.
  char *no_soup_part = g_build_filename(tmp, "no_soup.part", NULL);
  int retry = 1;
  char *why = NULL;
  assert(update_fetch_with_soup(NULL, "http://127.0.0.1:1/pkg.tar.gz", no_soup_part, 16, &retry, &why) == 0);
  assert(retry == 0);
  assert(why != NULL && strstr(why, "libsoup-3.0") != NULL);
  assert(!g_file_test(no_soup_part, G_FILE_TEST_EXISTS));
  g_free(why);
  g_free(no_soup_part);

  // 3. Live dlopen("libsoup-3.0.so.0") ABI + loopback HTTP download/resume + header iterator round-trip.
  const MbSoupApi *soup = mb_soup_load();
  const char *req_soup = getenv("INVAR_REQUIRE_LIBSOUP");
  if (!soup) {
    assert(!(req_soup && strcmp(req_soup, "1") == 0));
    printf("linux_updater_test: libsoup-3.0.so.0 not installed; skipped live HTTP dlopen subtest\n");
    return;
  }

  // Exercise SoupMessageHeaders + MbSoupMessageHeadersIter layout used by linux_views.c.
  SoupMessageHeaders *hdrs = soup->soup_message_headers_new(MB_SOUP_HEADERS_RESPONSE);
  assert(hdrs != NULL);
  soup->soup_message_headers_append(hdrs, "Content-Type", "text/html");
  soup->soup_message_headers_append(hdrs, "X-Invar-Test", "dlopen-ok");
  MbSoupMessageHeadersIter it;
  const char *k = NULL, *v = NULL;
  int saw_ct = 0, saw_custom = 0;
  soup->soup_message_headers_iter_init(&it, hdrs);
  while (soup->soup_message_headers_iter_next(&it, &k, &v)) {
    if (!g_ascii_strcasecmp(k, "Content-Type") && !strcmp(v, "text/html")) saw_ct = 1;
    if (!g_ascii_strcasecmp(k, "X-Invar-Test") && !strcmp(v, "dlopen-ok")) saw_custom = 1;
  }
  assert(saw_ct == 1 && saw_custom == 1);
  soup->soup_message_headers_unref(hdrs);

  // Start ephemeral loopback server on 127.0.0.1:0 (bypass any ambient HTTP proxy env vars).
  unsetenv("http_proxy");
  unsetenv("HTTP_PROXY");
  unsetenv("all_proxy");
  unsetenv("ALL_PROXY");
  assert(setenv("no_proxy", "127.0.0.1,localhost", 1) == 0);
  assert(setenv("NO_PROXY", "127.0.0.1,localhost", 1) == 0);
  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  assert(lfd >= 0);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  assert(bind(lfd, (struct sockaddr *)&addr, sizeof addr) == 0);
  assert(listen(lfd, 8) == 0);
  socklen_t alen = sizeof addr;
  assert(getsockname(lfd, (struct sockaddr *)&addr, &alen) == 0);
  uint16_t port = ntohs(addr.sin_port);

  SoupLoopbackServer srv = {.listen_fd = lfd, .saw_range_8 = 0, .saw_range_16 = 0, .saw_no_cache = 0};
  GThread *th = g_thread_new("soup-loopback", soup_loopback_thread, &srv);
  char *url = g_strdup_printf("http://127.0.0.1:%u/pkg.tar.gz", (unsigned)port);
  char *part = g_build_filename(tmp, "dlopen_resume.part", NULL);

  // Attempt 1: truncated 200 OK (8/16 bytes) -> retryable partial download.
  why = NULL;
  assert(update_fetch(url, part, 16, &retry, &why) == 0);
  assert(retry == 1);
  assert(why != NULL);
  g_free(why);
  gchar *body = NULL;
  gsize body_len = 0;
  assert(g_file_get_contents(part, &body, &body_len, NULL));
  assert(body_len == 8 && memcmp(body, "01234567", 8) == 0);
  g_free(body);

  // Attempt 2: Range: bytes=8- -> 206 Partial Content -> completes exact 16-byte payload.
  why = NULL;
  assert(update_fetch(url, part, 16, &retry, &why) == 1);
  assert(why == NULL);
  body = NULL;
  body_len = 0;
  assert(g_file_get_contents(part, &body, &body_len, NULL));
  assert(body_len == 16 && memcmp(body, "0123456789abcdef", 16) == 0);
  g_free(body);

  // Attempt 3: already-complete file -> Range: bytes=16- -> 416 -> treated as complete.
  why = NULL;
  assert(update_fetch(url, part, 16, &retry, &why) == 1);
  assert(why == NULL);

  // Attempt 4: soup_session_send_and_read path used by linux_image.c.
  SoupSession *s = soup->soup_session_new();
  assert(s != NULL);
  SoupMessage *m = soup->soup_message_new("GET", url);
  assert(m != NULL);
  GBytes *img_bytes = soup->soup_session_send_and_read(s, m, NULL, NULL);
  assert(img_bytes != NULL);
  assert(soup->soup_message_get_status(m) == MB_SOUP_STATUS_OK);
  gsize img_len = 0;
  const char *img_ptr = (const char *)g_bytes_get_data(img_bytes, &img_len);
  assert(img_len == 4 && memcmp(img_ptr, "PNG!", 4) == 0);
  g_bytes_unref(img_bytes);
  g_object_unref(m);
  g_object_unref(s);

  g_thread_join(th);
  assert(srv.saw_no_cache == 1);
  assert(srv.saw_range_8 == 1);
  assert(srv.saw_range_16 == 1);
  g_free(part);
  g_free(url);
}

// A server on 127.0.0.1 answering each request in turn with one of `answers`, each request's head kept.
typedef struct {
  int listen_fd, count;
  const char *answers[4];
  char asked[4][2048];
} ScriptedServer;

static gpointer scripted_thread(gpointer arg) {
  ScriptedServer *srv = (ScriptedServer *)arg;
  for (int i = 0; i < srv->count; i++) {
    int cfd = accept(srv->listen_fd, NULL, NULL);
    if (cfd < 0) break;
    size_t got = 0;
    while (got + 1 < sizeof srv->asked[i]) {
      ssize_t n = recv(cfd, srv->asked[i] + got, sizeof srv->asked[i] - 1 - got, 0);
      if (n <= 0) break;
      got += (size_t)n;
      srv->asked[i][got] = '\0';
      if (strstr(srv->asked[i], "\r\n\r\n")) break;
    }
    send_all(cfd, srv->answers[i], strlen(srv->answers[i]));
    close(cfd);
  }
  close(srv->listen_fd);
  return NULL;
}

static char *scripted_start(ScriptedServer *srv, GThread **th) {
  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  assert(lfd >= 0);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  assert(bind(lfd, (struct sockaddr *)&addr, sizeof addr) == 0);
  assert(listen(lfd, 8) == 0);
  socklen_t alen = sizeof addr;
  assert(getsockname(lfd, (struct sockaddr *)&addr, &alen) == 0);
  srv->listen_fd = lfd;
  *th = g_thread_new("scripted", scripted_thread, srv);
  return g_strdup_printf("http://127.0.0.1:%u/releases/app-0.1.7-x64-linux.tar.gz", (unsigned)ntohs(addr.sin_port));
}

// FB-138: a data center kept the first of two packages put under one name and answered it (longer) against a feed
// naming the second's size and SHA-256. Bytes that are not the feed's are asked once more whole, then given up as
// "mismatch": never "retrying", never six downloads of the whole file.
static void test_not_the_feeds_file(const char *tmp) {
  if (!mb_soup_load()) {
    printf("linux_updater_test: libsoup-3.0.so.0 not installed; skipped not-the-feed's-file subtest\n");
    return;
  }
  char *dir = g_build_filename(tmp, "fetch", NULL);
  assert(g_mkdir_with_parents(dir, 0700) == 0);
  char *want = g_compute_checksum_for_string(G_CHECKSUM_SHA256, "0123456789abcdef", 16);
  const char *name = "app-0.1.7-x64-linux.tar.gz";
  char *part = g_strdup_printf("%s/%s.part", dir, name);

  // 1. a cache's longer copy, then the origin's own bytes, asked whole again with no-cache: taken.
  {
    ScriptedServer srv = {.count = 2,
                          .answers = {"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n0123456789abcdefXXXX",
                                      "HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\n0123456789abcdef"}};
    GThread *th;
    char *url = scripted_start(&srv, &th);
    char *why = NULL;
    said_retrying = 0;
    char *got = update_get(dir, url, want, 16, name, &why);
    g_thread_join(th);
    assert(got != NULL);
    assert(said_retrying == 0);
    assert(g_strrstr(srv.asked[1], "Range:") == NULL && g_strrstr(srv.asked[1], "no-cache") != NULL);
    g_unlink(got);
    g_free(got), g_free(why), g_free(url);
  }

  // 2. longer every time: two asks, then "mismatch", nothing kept.
  {
    ScriptedServer srv = {.count = 2,
                          .answers = {"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n0123456789abcdefXXXX",
                                      "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n0123456789abcdefXXXX"}};
    GThread *th;
    char *url = scripted_start(&srv, &th);
    char *why = NULL;
    said_retrying = 0;
    assert(update_get(dir, url, want, 16, name, &why) == NULL);
    g_thread_join(th);
    assert(said_retrying == 0);
    assert(why && !strcmp(why, "mismatch"));
    assert(!g_file_test(part, G_FILE_TEST_EXISTS));
    g_free(why), g_free(url);
  }

  // 3. the right size, other bytes, twice: "mismatch" after one more ask.
  {
    ScriptedServer srv = {.count = 2,
                          .answers = {"HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\nfedcba9876543210",
                                      "HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\nfedcba9876543210"}};
    GThread *th;
    char *url = scripted_start(&srv, &th);
    char *why = NULL;
    said_retrying = 0;
    assert(update_get(dir, url, want, 16, name, &why) == NULL);
    g_thread_join(th);
    assert(said_retrying == 0);
    assert(why && !strcmp(why, "mismatch"));
    g_free(why), g_free(url);
  }
  g_free(part), g_free(want), g_free(dir);
}

// The app run again (relaunch, relaunch_argv.h): its arguments without the link it was started with, and the shell's
// words that start it once the run before is gone, its end not yet taken by its parent (a zombie) counted gone.
static void test_relaunch_argv(void) {
  char *argv[] = {"/app", "--x", "myapp://a", "--y", "myapp://a"};
  const char *out[6];
  assert(mb_relaunch_argv(argv, 5, 2, out) == 4);
  assert(!strcmp(out[0], "/app") && !strcmp(out[1], "--x") && !strcmp(out[2], "--y") && !strcmp(out[3], "myapp://a"));
  assert(out[4] == NULL);
  assert(mb_relaunch_argv(argv, 5, 0, out) == 5 && !strcmp(out[2], "myapp://a"));
  assert(mb_relaunch_argv(argv, 5, 9, out) == 5);
  assert(mb_relaunch_argv(argv, 1, 0, out) == 1 && out[1] == NULL);
  char tiny[16];
  assert(!mb_relaunch_wait_script(tiny, sizeof tiny, 1, 100, 0));
  // (a process that ends after 300 ms and is not reaped: what starts after it, with its arguments as they were)
  char *sleeper[] = {"/bin/sleep", "0.3", NULL};
  GPid pid = 0;
  assert(g_spawn_async(NULL, sleeper, NULL, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &pid, NULL));
  char script[512];
  assert(mb_relaunch_wait_script(script, sizeof script, (long)pid, 100, 0));
  char *sh[] = {"/bin/sh", "-c", script, "/bin/echo", "a b", "c", NULL};
  gint64 t0 = g_get_monotonic_time();
  char *said = NULL;
  int status = 0;
  assert(g_spawn_sync(NULL, sh, NULL, G_SPAWN_DEFAULT, NULL, NULL, &said, NULL, &status, NULL));
  double ms = (double)(g_get_monotonic_time() - t0) / 1000.0;
  assert(said && !strcmp(said, "a b c\n"));
  assert(ms >= 250.0 && ms < 3000.0);
  g_spawn_close_pid(pid);
  waitpid(pid, NULL, 0);
  g_free(said);
  // (none such: at once)
  assert(mb_relaunch_wait_script(script, sizeof script, 999999999L, 100, 0));
  t0 = g_get_monotonic_time();
  assert(g_spawn_sync(NULL, sh, NULL, G_SPAWN_DEFAULT, NULL, NULL, &said, NULL, &status, NULL));
  assert(said && !strcmp(said, "a b c\n"));
  assert((g_get_monotonic_time() - t0) / 1000 < 1000);
  g_free(said);
  // (relaunch's own choices, the plan's facts as this host has them: none of them spawns here)
  char *exe_was = own_exe;
  own_exe = NULL;
  assert(relaunch() == 0);  // (no program to run)
  own_exe = exe_was;
  life_quitting = 1;
  assert(relaunch() == 0);  // (quitting already)
  life_quitting = 0;
  update_applying_now = 1;
  assert(relaunch() == 1);  // (the slot updater runs it again)
  assert(relaunch() == 0);  // (asked already: once)
  update_applying_now = 0;
  relaunch_asked = 0;
  printf("relaunch: argv and wait ok (%.0f ms behind a 300 ms run)\n", ms);
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--opened")) return opened(argv[2]);
  if (argc == 4 && !strcmp(argv[1], "--kill-at")) return kill_at(argv[2], argv[3]);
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
  test_install_process(tmp);
  char *self = realpath(argv[0], NULL);
  assert(self);
  test_no_slots(tmp, self);
  free(self);
  test_left_running(tmp);
  test_dlopen_libsoup(tmp);
  test_not_the_feeds_file(tmp);
  test_relaunch_argv();

  char *rm_argv[] = {"rm", "-rf", tmp, NULL};
  g_spawn_sync(NULL, rm_argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
  printf("linux_updater_test: ok\n");
  return 0;
}
