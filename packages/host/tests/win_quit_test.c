#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "win_quit.h"
#include "relaunch_argv.h"

static char trace_buf[1024];
static uint32_t last_failsafe_code = 999u;
static uint32_t last_term_code = 999u;
static FILE *child_log = NULL;

static void trace_append(const char *step) {
  if (trace_buf[0]) strcat(trace_buf, ",");
  strcat(trace_buf, step);
  if (child_log) {
    fprintf(child_log, "%s\n", step);
    fflush(child_log);
  }
}

static void h_arm_failsafe(uint32_t code) {
  last_failsafe_code = code;
  trace_append("failsafe");
}
static void h_place_keep(void) { trace_append("place"); }
static void h_hide_windows(void) { trace_append("hide"); }
static void h_tray_gone(void) { trace_append("tray"); }
static void h_hotkeys_clear(void) { trace_append("hotkeys"); }
static void h_suspend_stop(void) { trace_append("suspend"); }
static void h_secret_off(void) { trace_append("secret"); }
static void h_update_on_quit(void) { trace_append("update"); }
static void h_logs_end(void) { trace_append("logs"); }
static void h_flush_stdio(void) {
  fflush(NULL);
  trace_append("flush");
}
static void h_term_fake(uint32_t code) {
  last_term_code = code;
  trace_append("term");
}
static void h_term_real(uint32_t code) {
  trace_append("term");
  if (child_log) {
    fclose(child_log);
    child_log = NULL;
  }
  TerminateProcess(GetCurrentProcess(), (UINT)code);
}

static void atexit_crash_trap(void) {
  // Simulates a CRT static destructor / DllMain teardown crash (0xC000000D) that must never run.
  RaiseException(0xC000000Du, EXCEPTION_NONCONTINUABLE, 0, NULL);
}

static void assert_eq_str(const char *got, const char *want, const char *label) {
  if (strcmp(got, want) != 0) {
    fprintf(stderr, "FAIL %s: got '%s', want '%s'\n", label, got, want);
    exit(1);
  }
}

static void assert_eq_int(int got, int want, const char *label) {
  if (got != want) {
    fprintf(stderr, "FAIL %s: got %d, want %d\n", label, got, want);
    exit(1);
  }
}

static int bq_cb_calls = 0;
static int bq_cb_ret = 0;
static int bq_arm_calls = 0;
static uint32_t bq_last_timeout = 0;
static int bq_cancel_calls = 0;
static volatile long *bq_sync_flag = NULL;

static int32_t bq_test_cb(void) {
  bq_cb_calls++;
  if (bq_sync_flag) *bq_sync_flag = 1;
  return bq_cb_ret;
}

static void bq_test_arm(uint32_t ms) {
  bq_arm_calls++;
  bq_last_timeout = ms;
}

static void bq_test_cancel(void) { bq_cancel_calls++; }

static void test_before_quit(void) {
  MbWinBeforeQuitState st = {0, 0};
  volatile long quitting = 0;
  MbWinBeforeQuitHooks hooks = {
      .before_quit_cb = NULL,
      .arm_fallback_timer = bq_test_arm,
      .cancel_fallback_timer = bq_test_cancel,
  };

  // 1. Unregistered callback -> immediate quit (1), no timer armed.
  bq_arm_calls = 0;
  assert_eq_int(mb_win_before_quit_request(&st, &quitting, 30000u, &hooks), 1, "bq null cb");
  assert_eq_int(bq_arm_calls, 0, "bq null no timer");
  assert_eq_int(st.deferred, 0, "bq null not deferred");

  // 2. Callback returning 1 -> immediate quit (1), no timer armed.
  hooks.before_quit_cb = bq_test_cb;
  bq_cb_calls = 0;
  bq_cb_ret = 1;
  bq_sync_flag = NULL;
  bq_arm_calls = 0;
  assert_eq_int(mb_win_before_quit_request(&st, &quitting, 30000u, &hooks), 1, "bq allow");
  assert_eq_int(bq_cb_calls, 1, "bq allow called once");
  assert_eq_int(bq_arm_calls, 0, "bq allow no timer");
  assert_eq_int(st.deferred, 0, "bq allow not deferred");

  // 3. Callback returning 0 -> defer (0), arm timer (default 30s if 0), duplicate request does not re-enter.
  bq_cb_calls = 0;
  bq_cb_ret = 0;
  bq_arm_calls = 0;
  bq_last_timeout = 0;
  assert_eq_int(mb_win_before_quit_request(&st, &quitting, 0u, &hooks), 0, "bq defer");
  assert_eq_int(bq_cb_calls, 1, "bq defer called once");
  assert_eq_int(st.deferred, 1, "bq defer state");
  assert_eq_int(bq_arm_calls, 1, "bq defer armed timer");
  assert_eq_int((int)bq_last_timeout, 30000, "bq default 30s timeout");
  assert_eq_int(mb_win_before_quit_request(&st, &quitting, 5000u, &hooks), 0, "bq no re-entry");
  assert_eq_int(bq_cb_calls, 1, "bq duplicate ignored");
  assert_eq_int(bq_arm_calls, 1, "bq duplicate no extra timer");

  // 4. Cancel clears deferred and cancels fallback timer.
  bq_cancel_calls = 0;
  mb_win_before_quit_cancel(&st, &hooks);
  assert_eq_int(st.deferred, 0, "bq cancel clears deferred");
  assert_eq_int(bq_cancel_calls, 1, "bq cancel invokes timer cancel");

  MbWinQuitHooks clean = {.terminate_process = h_term_fake};
  last_term_code = 999u;
  assert_eq_int(mb_win_quit_run(&quitting, 0, &clean), 1, "handoff runs clean quit");
  assert_eq_int((int)last_term_code, 0, "handoff exits successfully");
  assert_eq_int(bq_cb_calls, 1, "handoff does not re-enter callback");

  // 5. Callback synchronously starting quit -> returns 1 without arming timer.
  quitting = 0;
  bq_cb_calls = 0;
  bq_cb_ret = 0;
  bq_arm_calls = 0;
  bq_sync_flag = &quitting;
  assert_eq_int(mb_win_before_quit_request(&st, &quitting, 5000u, &hooks), 1, "bq sync quit");
  assert_eq_int(bq_cb_calls, 1, "bq sync quit called once");
  assert_eq_int(bq_arm_calls, 0, "bq sync quit no timer");
  assert_eq_int(st.deferred, 0, "bq sync quit not deferred");
  bq_sync_flag = NULL;

  // 6. Already quitting -> returns 1 immediately without calling callback.
  quitting = 1;
  bq_cb_calls = 0;
  assert_eq_int(mb_win_before_quit_request(&st, &quitting, 5000u, &hooks), 1, "bq already quitting");
  assert_eq_int(bq_cb_calls, 0, "bq already quitting skips cb");
}

static int run_child_case(const char *mode, const char *log_path) {
  atexit(atexit_crash_trap);
  child_log = fopen(log_path, "wb");
  if (!child_log) return 99;
  volatile long quitting = 0;
  int32_t code = strcmp(mode, "nonzero") == 0 ? 7 : 0;
  MbWinQuitHooks hooks = {
      .embed_mode = 0,
      .is_embedded_dll = 0,
      .arm_failsafe = h_arm_failsafe,
      .place_keep = h_place_keep,
      .hide_windows = h_hide_windows,
      .tray_gone = h_tray_gone,
      .hotkeys_clear_all = h_hotkeys_clear,
      .life_suspend_stop = h_suspend_stop,
      .secret_off = h_secret_off,
      .update_on_quit = h_update_on_quit,
      .logs_end = h_logs_end,
      .flush_stdio = h_flush_stdio,
      .terminate_process = h_term_real,
  };
  mb_win_quit_run(&quitting, code, &hooks);
  // Should never return past TerminateProcess.
  return 98;
}

static void verify_subprocess(const char *mode, DWORD want_exit, const char *want_log) {
  WCHAR self[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(NULL, self, MAX_PATH * 2);
  assert_eq_int(n > 0 && n < MAX_PATH * 2, 1, "GetModuleFileNameW");

  WCHAR tmp_dir[MAX_PATH];
  DWORD tn = GetTempPathW(MAX_PATH, tmp_dir);
  assert_eq_int(tn > 0 && tn < MAX_PATH, 1, "GetTempPathW");
  WCHAR log_w[MAX_PATH * 2];
  _snwprintf(log_w, MAX_PATH * 2, L"%lsinvar_win_quit_test_%lu_%hs.log", tmp_dir,
             (unsigned long)GetCurrentProcessId(), mode);
  DeleteFileW(log_w);

  WCHAR cmd[MAX_PATH * 4];
  _snwprintf(cmd, MAX_PATH * 4, L"\"%ls\" --child %hs \"%ls\"", self, mode, log_w);

  STARTUPINFOW si;
  memset(&si, 0, sizeof si);
  si.cb = sizeof si;
  PROCESS_INFORMATION pi;
  memset(&pi, 0, sizeof pi);
  BOOL ok = CreateProcessW(self, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
  assert_eq_int(ok ? 1 : 0, 1, "CreateProcessW child");

  DWORD wait_rc = WaitForSingleObject(pi.hProcess, 5000);
  assert_eq_int(wait_rc == WAIT_OBJECT_0 ? 1 : 0, 1, "child WaitForSingleObject");
  DWORD exit_code = 0xFFFFFFFFu;
  assert_eq_int(GetExitCodeProcess(pi.hProcess, &exit_code) ? 1 : 0, 1, "GetExitCodeProcess");
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  assert_eq_int((int)exit_code, (int)want_exit, mode);

  char log_utf8[MAX_PATH * 2];
  WideCharToMultiByte(CP_UTF8, 0, log_w, -1, log_utf8, (int)sizeof log_utf8, NULL, NULL);
  FILE *f = fopen(log_utf8, "rb");
  assert_eq_int(f != NULL ? 1 : 0, 1, "open child log");
  char got[1024];
  size_t r = fread(got, 1, sizeof got - 1, f);
  fclose(f);
  got[r] = '\0';
  DeleteFileW(log_w);
  assert_eq_str(got, want_log, mode);
}

// 5. The app run again (@hostapi.relaunch): what a run does when asked, and the command line the new one gets (the
// link it was started with, the argument started_with found, left out; the rest as it was, character for character).
static void expect_drop(const wchar_t *cmd, int drop, const wchar_t *want, const char *label) {
  wchar_t out[512];
  size_t n = mb_win_cmdline_drop(cmd, drop, out, 512);
  if (n == (size_t)-1 || wcscmp(out, want) != 0 || n != wcslen(want)) {
    fprintf(stderr, "FAIL %s: got '%ls', want '%ls'\n", label, n == (size_t)-1 ? L"(too long)" : out, want);
    exit(1);
  }
}

static void test_relaunch(void) {
  // (relaunch_argv.h's, the three desktops': embedded, a window beside the first, quitting, asked already, an update
  // that runs the app again, a program to run)
  assert_eq_int(mb_relaunch_plan(0, 0, 0, 0, 0, 1), MB_RELAUNCH_SPAWN, "relaunch: the app's own run");
  assert_eq_int(mb_relaunch_plan(1, 0, 0, 0, 0, 1), MB_RELAUNCH_NOT, "relaunch: embedded, or a DLL in another program");
  assert_eq_int(mb_relaunch_plan(0, 1, 0, 0, 0, 1), MB_RELAUNCH_NOT, "relaunch: a window beside the first");
  assert_eq_int(mb_relaunch_plan(0, 0, 1, 0, 0, 1), MB_RELAUNCH_NOT, "relaunch: quitting already");
  assert_eq_int(mb_relaunch_plan(0, 0, 0, 1, 0, 1), MB_RELAUNCH_NOT, "relaunch: asked already");
  assert_eq_int(mb_relaunch_plan(0, 0, 0, 0, 1, 1), MB_RELAUNCH_BY_UPDATE, "relaunch: an update runs it again");
  assert_eq_int(mb_relaunch_plan(0, 0, 0, 1, 1, 1), MB_RELAUNCH_NOT, "relaunch: an update, asked already: once");
  assert_eq_int(mb_relaunch_plan(0, 0, 1, 0, 1, 1), MB_RELAUNCH_NOT, "relaunch: an update, quitting already");
  assert_eq_int(mb_relaunch_plan(1, 0, 0, 0, 1, 1), MB_RELAUNCH_NOT, "relaunch: embedded, update or not");
  assert_eq_int(mb_relaunch_plan(0, 0, 0, 0, 0, 0), MB_RELAUNCH_NOT, "relaunch: no program to run");
  assert_eq_int(mb_relaunch_plan(0, 0, 0, 0, 1, 0), MB_RELAUNCH_BY_UPDATE, "relaunch: an update, no program needed");

  // (no link: all of it, character for character, its blanks and quotes as they were)
  expect_drop(L"\"C:\\Program Files\\App\\app.exe\"  --flag   \"a b\"", 0,
              L"\"C:\\Program Files\\App\\app.exe\"  --flag   \"a b\"", "no link: as it was");
  expect_drop(L"app.exe", 0, L"app.exe", "the program alone");
  expect_drop(L"app.exe --x", 5, L"app.exe --x", "a number past the last: as it was");
  // (the link last, first, in the middle; quoted; with its blanks before it)
  expect_drop(L"app.exe --x myapp://open/1", 2, L"app.exe --x", "link last");
  expect_drop(L"app.exe myapp://open/1 --x", 1, L"app.exe --x", "link first");
  expect_drop(L"\"C:\\A B\\app.exe\" --a \"myapp://open?q=a b\" --b", 2, L"\"C:\\A B\\app.exe\" --a --b",
              "link quoted, in the middle");
  // (the same link twice: the one started_with found, the first, alone left out)
  expect_drop(L"app.exe myapp://x --y myapp://x", 1, L"app.exe --y myapp://x", "link twice: the first alone");
  // (quotes and backslashes in the arguments before it counted as CommandLineToArgvW counts them)
  expect_drop(L"app.exe \"a \\\" b\" myapp://x --z", 2, L"app.exe \"a \\\" b\" --z", "escaped quote before");
  expect_drop(L"app.exe \"a \"\" b\" myapp://x", 2, L"app.exe \"a \"\" b\"", "doubled quote before");
  expect_drop(L"app.exe \"c:\\dir\\\\\" myapp://x", 2, L"app.exe \"c:\\dir\\\\\"", "backslashes before a quote");
  // (too small a buffer: said so)
  {
    wchar_t tiny[4];
    if (mb_win_cmdline_drop(L"app.exe --x", 0, tiny, 4) != (size_t)-1) {
      fprintf(stderr, "FAIL relaunch: too small a buffer not said\n");
      exit(1);
    }
  }
}

int main(int argc, char **argv) {
  if (argc == 4 && strcmp(argv[1], "--child") == 0) {
    return run_child_case(argv[2], argv[3]);
  }

  // 1. Clean exit (code == 0): exact ordering, includes update_on_quit, re-entry blocked.
  {
    volatile long quitting = 0;
    trace_buf[0] = '\0';
    last_failsafe_code = 999u;
    last_term_code = 999u;
    MbWinQuitHooks hooks = {
        .embed_mode = 0,
        .is_embedded_dll = 0,
        .arm_failsafe = h_arm_failsafe,
        .place_keep = h_place_keep,
        .hide_windows = h_hide_windows,
        .tray_gone = h_tray_gone,
        .hotkeys_clear_all = h_hotkeys_clear,
        .life_suspend_stop = h_suspend_stop,
        .secret_off = h_secret_off,
        .update_on_quit = h_update_on_quit,
        .logs_end = h_logs_end,
        .flush_stdio = h_flush_stdio,
        .terminate_process = h_term_fake,
    };
    assert_eq_int(mb_win_quit_run(&quitting, 0, &hooks), 1, "clean quit returns 1");
    assert_eq_int(mb_win_quit_run(&quitting, 0, &hooks), 0, "re-entrant quit returns 0");
    assert_eq_int((int)last_failsafe_code, 0, "clean failsafe code");
    assert_eq_int((int)last_term_code, 0, "clean term code");
    assert_eq_str(trace_buf, "failsafe,place,hide,tray,hotkeys,suspend,secret,update,logs,flush,term",
                  "clean quit order");
  }

  // 2. Non-zero exit skips update_on_quit and propagates code.
  {
    volatile long quitting = 0;
    trace_buf[0] = '\0';
    last_failsafe_code = 999u;
    last_term_code = 999u;
    MbWinQuitHooks hooks = {
        .embed_mode = 0,
        .is_embedded_dll = 0,
        .arm_failsafe = h_arm_failsafe,
        .place_keep = h_place_keep,
        .hide_windows = h_hide_windows,
        .tray_gone = h_tray_gone,
        .hotkeys_clear_all = h_hotkeys_clear,
        .life_suspend_stop = h_suspend_stop,
        .secret_off = h_secret_off,
        .update_on_quit = h_update_on_quit,
        .logs_end = h_logs_end,
        .flush_stdio = h_flush_stdio,
        .terminate_process = h_term_fake,
    };
    assert_eq_int(mb_win_quit_run(&quitting, 2, &hooks), 1, "nonzero quit returns 1");
    assert_eq_int((int)last_failsafe_code, 2, "nonzero failsafe code");
    assert_eq_int((int)last_term_code, 2, "nonzero term code");
    assert_eq_str(trace_buf, "failsafe,place,hide,tray,hotkeys,suspend,secret,logs,flush,term",
                  "nonzero quit order");
  }

  // 3. Embed mode and embedded DLL guards never run teardown or terminate the host process.
  {
    volatile long quitting = 0;
    trace_buf[0] = '\0';
    MbWinQuitHooks hooks = {
        .embed_mode = 1,
        .is_embedded_dll = 0,
        .arm_failsafe = h_arm_failsafe,
        .place_keep = h_place_keep,
        .terminate_process = h_term_fake,
    };
    assert_eq_int(mb_win_quit_run(&quitting, 0, &hooks), 0, "embed_mode skipped");
    assert_eq_int((int)quitting, 0, "embed_mode leaves quitting unset");
    assert_eq_str(trace_buf, "", "embed_mode zero side effects");

    hooks.embed_mode = 0;
    hooks.is_embedded_dll = 1;
    assert_eq_int(mb_win_quit_run(&quitting, 0, &hooks), 0, "is_embedded_dll skipped");
    assert_eq_int((int)quitting, 0, "is_embedded_dll leaves quitting unset");
    assert_eq_str(trace_buf, "", "is_embedded_dll zero side effects");
  }

  test_relaunch();
  test_before_quit();

  // 4. Real subprocesses with an atexit 0xC000000D trap must exit cleanly via TerminateProcess.
  verify_subprocess("clean", 0,
                    "failsafe\nplace\nhide\ntray\nhotkeys\nsuspend\nsecret\nupdate\nlogs\nflush\nterm\n");
  verify_subprocess("nonzero", 7,
                    "failsafe\nplace\nhide\ntray\nhotkeys\nsuspend\nsecret\nlogs\nflush\nterm\n");

  printf("win_quit_test: OK\n");
  return 0;
}
