// Linux host deferred-quit (mb_host_set_before_quit) native unit tests:
//   1. Unregistered callback -> quit() exits 0 immediately.
//   2. Callback returning 1 -> quit() exits 0 immediately.
//   3. Callback returning 0 -> quit() defers, repeated quit() does not re-enter callback,
//      then mb_host_exit(0) exits 0 cleanly and cancels the fallback timer.
//   4. Callback synchronously calling mb_host_exit(0) -> exits 0 cleanly without re-entry.
//   5. Bounded fallback timer (overridden to 60ms) fires automatically on the GLib main loop
//      and exits 0 if the app never calls mb_host_exit(0).
#define _POSIX_C_SOURCE 200809L
#include <glib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#include "moonbit.h"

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

typedef int32_t (*mb_before_quit_fn)(void);
extern void mb_host_set_before_quit(mb_before_quit_fn f);
extern void mb_host_exit(int32_t code);
extern void mb_linux_test_trigger_quit(void);
extern void mb_linux_test_set_before_quit_timeout_ms(uint32_t ms);
extern int32_t mb_linux_test_quit_deferred(void);

static int g_calls = 0;

static int32_t cb_allow(void) {
  g_calls++;
  return 1;
}

static int32_t cb_defer(void) {
  g_calls++;
  return 0;
}

static int32_t cb_sync_exit(void) {
  g_calls++;
  mb_host_exit(0);
  return 0;
}

static gboolean finish_deferred_cb(gpointer data) {
  (void)data;
  if (g_calls != 1 || mb_linux_test_quit_deferred() != 1) _exit(91);
  mb_host_exit(0);
  return G_SOURCE_REMOVE;
}

static gboolean watchdog_cb(gpointer data) {
  (void)data;
  _exit(98);
  return G_SOURCE_REMOVE;
}

static int run_child_case(void (*fn)(void)) {
  fflush(NULL);
  pid_t pid = fork();
  if (pid < 0) return -1;
  if (pid == 0) {
    fn();
    _exit(99);
  }
  int st = 0;
  if (waitpid(pid, &st, 0) != pid) return -2;
  if (!WIFEXITED(st)) return -3;
  return WEXITSTATUS(st);
}

static void case_unregistered(void) {
  mb_host_set_before_quit(NULL);
  mb_linux_test_trigger_quit();
}

static void case_allow(void) {
  g_calls = 0;
  mb_host_set_before_quit(cb_allow);
  mb_linux_test_trigger_quit();
}

static void case_defer_then_exit(void) {
  g_calls = 0;
  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  mb_linux_test_set_before_quit_timeout_ms(5000);
  mb_host_set_before_quit(cb_defer);
  mb_linux_test_trigger_quit();
  if (g_calls != 1 || mb_linux_test_quit_deferred() != 1) _exit(90);
  // Duplicate quit while deferred must not re-enter callback.
  mb_linux_test_trigger_quit();
  if (g_calls != 1) _exit(92);
  g_timeout_add(30, finish_deferred_cb, NULL);
  g_timeout_add(2000, watchdog_cb, NULL);
  g_main_loop_run(loop);
  g_main_loop_unref(loop);
}

static void case_sync_exit(void) {
  g_calls = 0;
  mb_host_set_before_quit(cb_sync_exit);
  mb_linux_test_trigger_quit();
}

static void case_fallback_timeout(void) {
  g_calls = 0;
  GMainLoop *loop = g_main_loop_new(NULL, FALSE);
  mb_linux_test_set_before_quit_timeout_ms(60);
  mb_host_set_before_quit(cb_defer);
  mb_linux_test_trigger_quit();
  if (g_calls != 1 || mb_linux_test_quit_deferred() != 1) _exit(93);
  g_timeout_add(2000, watchdog_cb, NULL);
  g_main_loop_run(loop);
  g_main_loop_unref(loop);
}

static void assert_case(const char *name, void (*fn)(void), int want) {
  int got = run_child_case(fn);
  if (got != want) {
    fprintf(stderr, "FAIL linux_before_quit_test %s: got exit %d, want %d\n", name, got, want);
    exit(1);
  }
}

int main(void) {
  assert_case("unregistered", case_unregistered, 0);
  assert_case("allow", case_allow, 0);
  assert_case("defer_then_exit", case_defer_then_exit, 0);
  assert_case("sync_exit", case_sync_exit, 0);
  assert_case("fallback_timeout", case_fallback_timeout, 0);
  printf("linux_before_quit_test: OK\n");
  return 0;
}
