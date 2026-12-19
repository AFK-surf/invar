#define MB_WGC_TESTING
#include "win_capture_support.h"
#include <stdio.h>

struct ProbeThreadArg {
  int32_t res;
  MbWgcSupportedTrace tr;
};

static ProbeThreadArg g_arg0 = {};
static ProbeThreadArg g_arg1 = {};
static HANDLE g_th[2] = {NULL, NULL};
static HANDLE g_sem = NULL;
static HANDLE g_gate = NULL;

static DWORD WINAPI probe_thread_proc(LPVOID param) {
  ProbeThreadArg *arg = (ProbeThreadArg *)param;
  arg->res = mb_capture_wgc_supported_traced(&arg->tr);
  return 0;
}

static int fail_and_exit(const char *msg) {
  fprintf(stderr, "FAIL: %s\n", msg);
  fflush(stderr);
  if (g_gate) SetEvent(g_gate);
  HANDLE live[2];
  DWORD n_live = 0;
  for (int i = 0; i < 2; i++) {
    if (g_th[i]) live[n_live++] = g_th[i];
  }
  if (n_live > 0) {
    DWORD wr = WaitForMultipleObjects(n_live, live, TRUE, 10000);
    if (wr != WAIT_OBJECT_0) {
      TerminateProcess(GetCurrentProcess(), 1);
    }
  }
  win_capture_support_detail::wgc_test_cold_sem = NULL;
  win_capture_support_detail::wgc_test_gate_ev = NULL;
  for (int i = 0; i < 2; i++) {
    if (g_th[i]) { CloseHandle(g_th[i]); g_th[i] = NULL; }
  }
  if (g_sem) { CloseHandle(g_sem); g_sem = NULL; }
  if (g_gate) { CloseHandle(g_gate); g_gate = NULL; }
  return 1;
}

int main(void) {
  g_sem = CreateSemaphoreW(NULL, 0, 2, NULL);
  g_gate = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!g_sem || !g_gate) {
    return fail_and_exit("CreateSemaphoreW / CreateEventW failed");
  }
  win_capture_support_detail::wgc_test_cold_sem = g_sem;
  win_capture_support_detail::wgc_test_gate_ev = g_gate;

  g_th[0] = CreateThread(NULL, 0, probe_thread_proc, &g_arg0, 0, NULL);
  g_th[1] = CreateThread(NULL, 0, probe_thread_proc, &g_arg1, 0, NULL);
  if (!g_th[0] || !g_th[1]) {
    return fail_and_exit("CreateThread failed");
  }

  // Wait for both callers to observe the cache as unknown before releasing them into InitOnceExecuteOnce.
  if (WaitForSingleObject(g_sem, 10000) != WAIT_OBJECT_0 ||
      WaitForSingleObject(g_sem, 10000) != WAIT_OBJECT_0) {
    return fail_and_exit("timed out waiting for both threads to reach the cold cache handshake");
  }
  SetEvent(g_gate);
  if (WaitForMultipleObjects(2, g_th, TRUE, 10000) != WAIT_OBJECT_0) {
    return fail_and_exit("timed out waiting for worker threads to finish");
  }

  win_capture_support_detail::wgc_test_cold_sem = NULL;
  win_capture_support_detail::wgc_test_gate_ev = NULL;
  CloseHandle(g_th[0]); g_th[0] = NULL;
  CloseHandle(g_th[1]); g_th[1] = NULL;
  CloseHandle(g_sem); g_sem = NULL;
  CloseHandle(g_gate); g_gate = NULL;

  LONG runs_after_pair = InterlockedCompareExchange(&win_capture_support_detail::wgc_test_runs, 0, 0);
  int one_ran_one_waited =
      ((g_arg0.tr.ran == 1 && g_arg0.tr.waited == 0 && g_arg1.tr.ran == 0 && g_arg1.tr.waited == 1) ||
       (g_arg1.tr.ran == 1 && g_arg1.tr.waited == 0 && g_arg0.tr.ran == 0 && g_arg0.tr.waited == 1)) ? 1 : 0;
  if (runs_after_pair != 1 || g_arg0.res != g_arg1.res || (g_arg0.res != 0 && g_arg0.res != 1) || !one_ran_one_waited) {
    char buf[256];
    snprintf(buf, sizeof buf,
             "concurrent first call mismatch (runs=%ld res=(%d,%d) ran=(%d,%d) waited=(%d,%d))",
             (long)runs_after_pair, g_arg0.res, g_arg1.res,
             g_arg0.tr.ran, g_arg1.tr.ran, g_arg0.tr.waited, g_arg1.tr.waited);
    return fail_and_exit(buf);
  }

  MbWgcSupportedTrace tr3 = {};
  int32_t res3 = mb_capture_wgc_supported_traced(&tr3);
  LONG runs_after_third = InterlockedCompareExchange(&win_capture_support_detail::wgc_test_runs, 0, 0);
  if (tr3.ran != 0 || tr3.waited != 0 || res3 != g_arg0.res || runs_after_third != 1) {
    char buf[256];
    snprintf(buf, sizeof buf,
             "cached third call mismatch (runs=%ld res3=%d want=%d ran=%d waited=%d)",
             (long)runs_after_third, res3, g_arg0.res, tr3.ran, tr3.waited);
    return fail_and_exit(buf);
  }

  printf("win_capture_support_test: ok (runs=%ld supported=%d ran=(%d,%d) waited=(%d,%d))\n",
         (long)runs_after_third, res3, g_arg0.tr.ran, g_arg1.tr.ran, g_arg0.tr.waited, g_arg1.tr.waited);
  return 0;
}
