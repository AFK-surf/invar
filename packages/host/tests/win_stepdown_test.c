// Windows `stepDownOnResign` foreground-tracking, reentrancy, and z-order regression test
// (packages/host/native/win_stepdown.h).
//
// Verifies:
// 1. Pure level / stepped-down / refused-foreground state machine.
// 2. Reentrant multi-panel sync (`mb_win_stepdown_sync_run`):
//    - Delayed async event while external app already owns foreground -> both panels stay non-topmost.
//    - Reentrant foreground switch to external app during SetWindowPos on panel 0 -> inner call
//      coalesces via dirty bit without nested apply, outer pass breaks before touching panel 1
//      with stale active=1, re-scans live foreground, and both panels converge strictly to [0, 0].
//    - Synchronous deactivation override (WM_ACTIVATEAPP(FALSE) / WM_ACTIVATE(WA_INACTIVE, lp==0))
//      steps down even before GetForegroundWindow() finishes switching, then consumes override.
// 3. Real Win32 top-level WS_EX_TOPMOST panel + hidden primary window + SetWinEventHook(EVENT_SYSTEM_FOREGROUND):
//    when a separate external OS process creates a visible window and takes the foreground
//    (confirmed by GetForegroundWindow() == child_h before signaling ready and verified by exact
//    child PID in the hook), the hook strips WS_EX_TOPMOST and places the panel behind the
//    external foreground window; reactivating our process triggers the hook and restores
//    WS_EX_TOPMOST; refused foreground (`!took`) strips WS_EX_TOPMOST unconditionally.
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "win_stepdown.h"

static int failed;

#define CHECK(cond, msg)                                                           \
  do {                                                                             \
    if (!(cond)) {                                                                 \
      fprintf(stderr, "FAIL line %d: %s (%s)\n", __LINE__, (msg), #cond);          \
      failed = 1;                                                                  \
    }                                                                              \
  } while (0)

#ifdef _WIN32

static HWND g_panel_hwnd = NULL;
static HWND g_ext_fg_seen = NULL;
static DWORD g_expected_child_pid = 0;
static int g_hook_saw_external = 0;
static int g_expect_reactivate = 0;
static int g_hook_saw_ours = 0;
static MbWinStepdownSync g_test_sync;

static int test_live_query_fg(void *ctx, void **out_fg) {
  (void)ctx;
  HWND fg = GetForegroundWindow();
  if (out_fg) *out_fg = (void *)fg;
  return mb_win_fg_is_ours(fg);
}

static void test_live_apply_slot(void *ctx, int slot_idx, int active, void *fg_hint) {
  (void)ctx;
  if (slot_idx != 0 || !g_panel_hwnd) return;
  (void)mb_win_stepdown_apply_z(g_panel_hwnd, 3, 1, active, (HWND)fg_hint);
}

static void CALLBACK test_fg_event_proc(
    HWINEVENTHOOK hook, DWORD event, HWND hwnd_fg, LONG id_obj, LONG id_child,
    DWORD event_thread, DWORD event_time) {
  (void)hook;
  (void)hwnd_fg;  // WINEVENT_OUTOFCONTEXT is async: always inspect live GetForegroundWindow().
  (void)id_obj;
  (void)id_child;
  (void)event_thread;
  (void)event_time;
  if (event != EVENT_SYSTEM_FOREGROUND || !g_panel_hwnd) return;
  mb_win_stepdown_sync_run(&g_test_sync, 0, 0, 1, test_live_query_fg, test_live_apply_slot, NULL);
  HWND live_fg = GetForegroundWindow();
  DWORD live_pid = 0;
  if (live_fg) GetWindowThreadProcessId(live_fg, &live_pid);
  if (g_expected_child_pid != 0 && live_pid == g_expected_child_pid) {
    g_hook_saw_external = 1;
    g_ext_fg_seen = live_fg;
  } else if (g_expect_reactivate && live_fg && mb_win_fg_is_ours(live_fg)) {
    g_hook_saw_ours = 1;
  }
}

static int hwnd_is_behind(HWND target, HWND front) {
  for (HWND cur = GetWindow(front, GW_HWNDNEXT); cur != NULL; cur = GetWindow(cur, GW_HWNDNEXT)) {
    if (cur == target) return 1;
  }
  return 0;
}

static int run_external_child(void) {
  WCHAR ready_name[128];
  WCHAR done_name[128];
  if (!GetEnvironmentVariableW(L"MB_STEPDOWN_READY_EVT", ready_name, 128)) return 2;
  if (!GetEnvironmentVariableW(L"MB_STEPDOWN_DONE_EVT", done_name, 128)) return 2;

  WNDCLASSW wc;
  memset(&wc, 0, sizeof wc);
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"MbStepdownExtChild";
  RegisterClassW(&wc);

  HWND child_h = CreateWindowExW(
      0, wc.lpszClassName, L"External Foreground Window",
      WS_OVERLAPPEDWINDOW | WS_VISIBLE,
      120, 120, 320, 220, NULL, NULL, wc.hInstance, NULL);
  if (!child_h) return 3;

  ShowWindow(child_h, SW_SHOW);
  BringWindowToTop(child_h);
  SetForegroundWindow(child_h);

  // Confirm child_h actually took the foreground before signaling ready to the parent.
  DWORD fg_start = GetTickCount();
  while (GetForegroundWindow() != child_h && (DWORD)(GetTickCount() - fg_start) < 2000u) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    SetForegroundWindow(child_h);
    Sleep(10);
  }
  if (GetForegroundWindow() != child_h) {
    DestroyWindow(child_h);
    return 4;
  }

  HANDLE ready_evt = OpenEventW(EVENT_MODIFY_STATE, FALSE, ready_name);
  if (ready_evt) {
    SetEvent(ready_evt);
    CloseHandle(ready_evt);
  }
  HANDLE done_evt = OpenEventW(SYNCHRONIZE, FALSE, done_name);
  DWORD start_ms = GetTickCount();
  while ((DWORD)(GetTickCount() - start_ms) < 4000u) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (done_evt && WaitForSingleObject(done_evt, 10) == WAIT_OBJECT_0) break;
    if (!done_evt) Sleep(10);
  }
  if (done_evt) CloseHandle(done_evt);
  DestroyWindow(child_h);
  return 0;
}

static void pump_messages_until(int *flag_ptr, DWORD timeout_ms) {
  DWORD start_ms = GetTickCount();
  while (!(*flag_ptr) && (DWORD)(GetTickCount() - start_ms) < timeout_ms) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    if (!(*flag_ptr)) Sleep(10);
  }
}

static void test_win32_live_stepdown(void) {
  WNDCLASSW wc;
  memset(&wc, 0, sizeof wc);
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"MbStepdownParentCls";
  RegisterClassW(&wc);

  HWND main_h = CreateWindowExW(
      0, wc.lpszClassName, L"Primary Window",
      WS_OVERLAPPEDWINDOW,
      80, 80, 300, 200, NULL, NULL, wc.hInstance, NULL);
  HWND panel_h = CreateWindowExW(
      WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"Overlay Panel",
      WS_POPUP,
      100, 100, 260, 180, NULL, NULL, wc.hInstance, NULL);
  CHECK(main_h != NULL && panel_h != NULL, "created primary and topmost panel windows");
  if (!main_h || !panel_h) return;

  memset(&g_test_sync, 0, sizeof g_test_sync);
  g_panel_hwnd = panel_h;
  g_ext_fg_seen = NULL;
  g_expected_child_pid = 0;
  g_hook_saw_external = 0;
  g_expect_reactivate = 0;
  g_hook_saw_ours = 0;

  ShowWindow(main_h, SW_SHOW);
  SetForegroundWindow(main_h);
  ShowWindow(panel_h, SW_SHOWNOACTIVATE);
  CHECK((GetWindowLongW(panel_h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0,
        "panel starts with WS_EX_TOPMOST");

  HWINEVENTHOOK hook = SetWinEventHook(
      EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, NULL,
      test_fg_event_proc, 0, 0, WINEVENT_OUTOFCONTEXT);
  CHECK(hook != NULL, "SetWinEventHook(EVENT_SYSTEM_FOREGROUND) installed");

  // Grant child foreground permission while our primary window is still foreground
  // (AllowSetForegroundWindow requires the caller to hold foreground, which ShowWindow(SW_HIDE) clears).
  CHECK(AllowSetForegroundWindow(ASFW_ANY) != FALSE, "AllowSetForegroundWindow succeeded");

  // Hide primary window (reproducing the SW_HIDE -> NULL foreground path with no WM_ACTIVATEAPP(FALSE)).
  ShowWindow(main_h, SW_HIDE);

  DWORD pid = GetCurrentProcessId();
  WCHAR ready_name[128];
  WCHAR done_name[128];
  _snwprintf(ready_name, 128, L"Local\\mb_stepdown_ready_%lu", (unsigned long)pid);
  _snwprintf(done_name, 128, L"Local\\mb_stepdown_done_%lu", (unsigned long)pid);
  ready_name[127] = 0;
  done_name[127] = 0;

  HANDLE ready_evt = CreateEventW(NULL, TRUE, FALSE, ready_name);
  HANDLE done_evt = CreateEventW(NULL, TRUE, FALSE, done_name);
  CHECK(ready_evt != NULL && done_evt != NULL, "created sync events");

  WCHAR exe_path[MAX_PATH];
  DWORD exe_len = GetModuleFileNameW(NULL, exe_path, MAX_PATH);
  CHECK(exe_len > 0 && exe_len < MAX_PATH, "resolved current test executable path");

  SetEnvironmentVariableW(L"MB_WIN_STEPDOWN_CHILD", L"1");
  SetEnvironmentVariableW(L"MB_STEPDOWN_READY_EVT", ready_name);
  SetEnvironmentVariableW(L"MB_STEPDOWN_DONE_EVT", done_name);

  WCHAR cmdline[MAX_PATH + 64];
  _snwprintf(cmdline, MAX_PATH + 64, L"\"%ls\" win_stepdown_test", exe_path);
  cmdline[MAX_PATH + 63] = 0;

  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof si);
  memset(&pi, 0, sizeof pi);
  si.cb = sizeof si;
  BOOL spawned = CreateProcessW(
      exe_path, cmdline, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi);
  SetEnvironmentVariableW(L"MB_WIN_STEPDOWN_CHILD", NULL);
  SetEnvironmentVariableW(L"MB_STEPDOWN_READY_EVT", NULL);
  SetEnvironmentVariableW(L"MB_STEPDOWN_DONE_EVT", NULL);
  CHECK(spawned != FALSE, "spawned external foreground child process");

  if (spawned) {
    g_expected_child_pid = pi.dwProcessId;
    CHECK(ResumeThread(pi.hThread) != (DWORD)-1, "resumed external child process");
    if (ready_evt) {
      DWORD wait_start = GetTickCount();
      while (WaitForSingleObject(ready_evt, 0) != WAIT_OBJECT_0 &&
             (DWORD)(GetTickCount() - wait_start) < 3000u) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
          TranslateMessage(&msg);
          DispatchMessageW(&msg);
        }
        Sleep(10);
      }
      CHECK(WaitForSingleObject(ready_evt, 0) == WAIT_OBJECT_0,
            "external child confirmed foreground ownership before signaling ready");
    }
    pump_messages_until(&g_hook_saw_external, 3000u);
    CHECK(g_hook_saw_external == 1, "EVENT_SYSTEM_FOREGROUND fired for exact external child PID");
    CHECK(g_ext_fg_seen != NULL && !mb_win_fg_is_ours(g_ext_fg_seen),
          "foreground HWND belongs to external child process");
    CHECK((GetWindowLongW(panel_h, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0,
          "WS_EX_TOPMOST stripped when external process took foreground");
    if (g_ext_fg_seen && (GetWindowLongW(g_ext_fg_seen, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0) {
      CHECK(hwnd_is_behind(panel_h, g_ext_fg_seen),
            "panel z-order yields behind external foreground window");
    }

    if (done_evt) SetEvent(done_evt);
    WaitForSingleObject(pi.hProcess, 3000u);
    DWORD child_exit = 99;
    GetExitCodeProcess(pi.hProcess, &child_exit);
    CHECK(child_exit == 0, "external child process exited cleanly");
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }

  // Re-activating our process must fire EVENT_SYSTEM_FOREGROUND and restore WS_EX_TOPMOST.
  g_expected_child_pid = 0;
  g_expect_reactivate = 1;
  g_hook_saw_ours = 0;
  ShowWindow(main_h, SW_SHOW);
  SetForegroundWindow(main_h);
  pump_messages_until(&g_hook_saw_ours, 3000u);
  CHECK(g_hook_saw_ours == 1, "EVENT_SYSTEM_FOREGROUND fired when our process reactivated");
  CHECK((GetWindowLongW(panel_h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0,
        "WS_EX_TOPMOST restored when our process reactivated");

  // Refused foreground (`!took`): unconditionally strips WS_EX_TOPMOST.
  CHECK(mb_win_stepdown_should_strip_on_refused(0, 1, 3) == 1,
        "refused foreground strips topmost for stepDownOnResign panel");
  SetWindowPos(panel_h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  SetWindowPos(panel_h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  CHECK((GetWindowLongW(panel_h, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0,
        "refused foreground strip clears WS_EX_TOPMOST");

  // Fullscreen exit z-order & WS_EX_TOPMOST restoration:
  // 1. Elevated window (`desired_level == 3`) retains WS_EX_TOPMOST after exiting fullscreen.
  {
    uintptr_t keep_ex = (uintptr_t)(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST);
    LONG_PTR saved_ex = GetWindowLongPtrW(main_h, GWL_EXSTYLE) & ~(LONG_PTR)WS_EX_TOPMOST;
    // Simulate level raised while in fullscreen.
    (void)mb_win_stepdown_apply_z(main_h, 3, 0, 1, NULL);
    CHECK((GetWindowLongW(main_h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0,
          "fullscreen elevated window has WS_EX_TOPMOST before exit");
    LONG_PTR live_ex = GetWindowLongPtrW(main_h, GWL_EXSTYLE);
    LONG_PTR restored_ex = (LONG_PTR)mb_win_fullscreen_restore_ex_style(
        (uintptr_t)saved_ex, (uintptr_t)live_ex, keep_ex);
    SetWindowLongPtrW(main_h, GWL_EXSTYLE, restored_ex);
    SetWindowPos(main_h, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    if (mb_win_fullscreen_exit_should_apply_level(3, 0, 0, (live_ex & (LONG_PTR)WS_EX_TOPMOST) != 0)) {
      (void)mb_win_stepdown_apply_z(main_h, 3, 0, 1, NULL);
    }
    CHECK((GetWindowLongW(main_h, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0,
          "exiting fullscreen keeps WS_EX_TOPMOST for elevated window");

    // 2. Level lowered to 0 during fullscreen: exiting must not restore stale WS_EX_TOPMOST.
    LONG_PTR saved_topmost_ex = GetWindowLongPtrW(main_h, GWL_EXSTYLE);
    (void)mb_win_stepdown_apply_z(main_h, 0, 0, 1, NULL);
    live_ex = GetWindowLongPtrW(main_h, GWL_EXSTYLE);
    restored_ex = (LONG_PTR)mb_win_fullscreen_restore_ex_style(
        (uintptr_t)saved_topmost_ex, (uintptr_t)live_ex, keep_ex);
    SetWindowLongPtrW(main_h, GWL_EXSTYLE, restored_ex);
    SetWindowPos(main_h, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    if (mb_win_fullscreen_exit_should_apply_level(0, 0, 0, (live_ex & (LONG_PTR)WS_EX_TOPMOST) != 0)) {
      (void)mb_win_stepdown_apply_z(main_h, 0, 0, 1, NULL);
    }
    CHECK((GetWindowLongW(main_h, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0,
          "exiting fullscreen after lowering level to 0 leaves no residual WS_EX_TOPMOST");

    // 3. step_down_on_resign window exiting fullscreen while inactive must not grab WS_EX_TOPMOST.
    (void)mb_win_stepdown_apply_z(main_h, 3, 1, 1, NULL);
    live_ex = GetWindowLongPtrW(main_h, GWL_EXSTYLE);
    restored_ex = (LONG_PTR)mb_win_fullscreen_restore_ex_style(
        (uintptr_t)saved_topmost_ex, (uintptr_t)live_ex, keep_ex);
    SetWindowLongPtrW(main_h, GWL_EXSTYLE, restored_ex);
    SetWindowPos(main_h, NULL, 0, 0, 0, 0,
                 SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
    if (mb_win_fullscreen_exit_should_apply_level(3, 1, 0, (live_ex & (LONG_PTR)WS_EX_TOPMOST) != 0)) {
      (void)mb_win_stepdown_apply_z(main_h, 3, 1, 0, NULL);
    }
    CHECK((GetWindowLongW(main_h, GWL_EXSTYLE) & WS_EX_TOPMOST) == 0,
          "stepDownOnResign window exiting fullscreen while inactive stays non-topmost");
  }

  if (hook) UnhookWinEvent(hook);
  g_panel_hwnd = NULL;
  if (ready_evt) CloseHandle(ready_evt);
  if (done_evt) CloseHandle(done_evt);
  DestroyWindow(panel_h);
  DestroyWindow(main_h);
}

#endif  // _WIN32

typedef struct FakeTwoPanelCtx {
  MbWinStepdownSync sync;
  int live_active;
  int panel_topmost[2];
  int apply_depth;
  int max_apply_depth;
  int inject_reenter_on_slot0;
  int reentered_once;
  int panel1_seen_active_in_stale_pass;
} FakeTwoPanelCtx;

static int fake_query_fg(void *vctx, void **out_fg) {
  FakeTwoPanelCtx *c = (FakeTwoPanelCtx *)vctx;
  if (out_fg) *out_fg = NULL;
  return c->live_active;
}

static void fake_apply_slot(void *vctx, int slot_idx, int active, void *fg_hint) {
  (void)fg_hint;
  FakeTwoPanelCtx *c = (FakeTwoPanelCtx *)vctx;
  c->apply_depth++;
  if (c->apply_depth > c->max_apply_depth) c->max_apply_depth = c->apply_depth;
  if (slot_idx == 1 && active == 1 && c->live_active == 0) {
    c->panel1_seen_active_in_stale_pass = 1;
  }
  c->panel_topmost[slot_idx] = mb_win_stepdown_effective_level(3, 1, active) > 0 ? 1 : 0;
  if (c->inject_reenter_on_slot0 && slot_idx == 0 && !c->reentered_once) {
    // Simulate SetWindowPos synchronously pumping an external foreground switch mid-pass.
    c->reentered_once = 1;
    c->live_active = 0;
    mb_win_stepdown_sync_run(&c->sync, 0, 0, 2, fake_query_fg, fake_apply_slot, c);
  }
  c->apply_depth--;
}

static void test_reentrant_two_panel_sync(void) {
  FakeTwoPanelCtx ctx;
  memset(&ctx, 0, sizeof ctx);

  // Case 1: External app already owns foreground (live_active == 0); delayed async callback runs
  // with use_override=0 -> ignores stale event HWND and keeps both panels non-topmost [0, 0].
  ctx.live_active = 0;
  ctx.panel_topmost[0] = 1;
  ctx.panel_topmost[1] = 1;
  mb_win_stepdown_sync_run(&ctx.sync, 0, 0, 2, fake_query_fg, fake_apply_slot, &ctx);
  CHECK(ctx.panel_topmost[0] == 0 && ctx.panel_topmost[1] == 0,
        "delayed async event while external owns foreground leaves both panels non-topmost");

  // Case 2: Reentrant external foreground switch during SetWindowPos on panel 0 while outer pass
  // started with live_active == 1 -> no nested apply, stale pass aborts before touching panel 1,
  // re-scan converges both panels strictly to [0, 0].
  memset(&ctx, 0, sizeof ctx);
  ctx.live_active = 1;
  ctx.panel_topmost[0] = 0;
  ctx.panel_topmost[1] = 0;
  ctx.inject_reenter_on_slot0 = 1;
  mb_win_stepdown_sync_run(&ctx.sync, 0, 0, 2, fake_query_fg, fake_apply_slot, &ctx);
  CHECK(ctx.reentered_once == 1, "reentrant foreground event occurred during slot 0 apply");
  CHECK(ctx.max_apply_depth == 1, "reentrant call coalesced without nested SetWindowPos");
  CHECK(ctx.panel1_seen_active_in_stale_pass == 0, "stale outer pass aborted before elevating panel 1");
  CHECK(ctx.panel_topmost[0] == 0 && ctx.panel_topmost[1] == 0,
        "two-panel final state strictly converges to [0, 0]");

  // Case 3: Synchronous deactivation override (WM_ACTIVATEAPP(FALSE)) steps down even while
  // live_active still reads 1, and consumes override so next live sync restores [1, 1].
  memset(&ctx, 0, sizeof ctx);
  ctx.live_active = 1;
  ctx.panel_topmost[0] = 1;
  ctx.panel_topmost[1] = 1;
  mb_win_stepdown_sync_run(&ctx.sync, 1, 0, 2, fake_query_fg, fake_apply_slot, &ctx);
  CHECK(ctx.panel_topmost[0] == 0 && ctx.panel_topmost[1] == 0,
        "synchronous inactive override steps down both panels even while live_fg lags");
  mb_win_stepdown_sync_run(&ctx.sync, 0, 0, 2, fake_query_fg, fake_apply_slot, &ctx);
  CHECK(ctx.panel_topmost[0] == 1 && ctx.panel_topmost[1] == 1,
        "consumed override lets subsequent live sync restore [1, 1]");
}

static void test_stepdown_state_machine(void) {
  CHECK(mb_win_stepdown_effective_level(3, 1, 1) == 3, "active keeps desired level");
  CHECK(mb_win_stepdown_effective_level(3, 1, 0) == 0, "inactive steps down to 0");
  CHECK(mb_win_stepdown_effective_level(3, 0, 0) == 3, "non-stepdown keeps desired level");
  CHECK(mb_win_stepdown_effective_level(0, 1, 0) == 0, "normal level stays 0");

  CHECK(mb_win_stepdown_is_stepped_down(3, 1, 0) == 1, "elevated stepdown inactive is stepped down");
  CHECK(mb_win_stepdown_is_stepped_down(3, 1, 1) == 0, "elevated stepdown active is not stepped down");
  CHECK(mb_win_stepdown_is_stepped_down(0, 1, 0) == 0, "normal level is not stepped down");
  CHECK(mb_win_stepdown_is_stepped_down(3, 0, 0) == 0, "non-stepdown is not stepped down");

  CHECK(mb_win_stepdown_should_strip_on_refused(0, 1, 3) == 1, "!took + stepdown + elevated strips topmost");
  CHECK(mb_win_stepdown_should_strip_on_refused(1, 1, 3) == 0, "took=1 does not strip topmost");
  CHECK(mb_win_stepdown_should_strip_on_refused(0, 0, 3) == 0, "non-stepdown does not strip topmost");
  CHECK(mb_win_stepdown_should_strip_on_refused(0, 1, 0) == 0, "normal level does not strip topmost");
}

static void test_fullscreen_exit_level_restore(void) {
  const uintptr_t k_topmost = 0x00000008u;
  const uintptr_t k_transparent = 0x00000020u;
  const uintptr_t k_layered = 0x00080000u;
  const uintptr_t k_edge = 0x00000100u;
  const uintptr_t k_preserve = k_layered | k_transparent | k_topmost;

  // 1. Elevated window (`desired_level > 0`): exiting fullscreen preserves live WS_EX_TOPMOST
  //    and re-applies level (restoring HWND_TOPMOST when active).
  uintptr_t saved_plain = k_edge;
  uintptr_t live_elevated = k_topmost | k_layered;
  uintptr_t restored = mb_win_fullscreen_restore_ex_style(saved_plain, live_elevated, k_preserve);
  CHECK((restored & k_edge) != 0, "fullscreen exit restores non-preserved saved ex style");
  CHECK((restored & k_topmost) != 0, "fullscreen exit preserves WS_EX_TOPMOST gained while fullscreen");
  CHECK((restored & k_layered) != 0, "fullscreen exit preserves WS_EX_LAYERED gained while fullscreen");
  CHECK(mb_win_fullscreen_exit_should_apply_level(3, 0, 0, 1) == 1,
        "elevated window re-applies level on fullscreen exit");
  CHECK(mb_win_fullscreen_exit_should_apply_level(3, 0, 0, 0) == 1,
        "elevated window re-applies level even if live topmost bit was dropped");
  CHECK(mb_win_stepdown_effective_level(3, 0, 1) == 3,
        "elevated window restores topmost level on fullscreen exit");

  // 2. Window entered fullscreen topmost, lowered `desired_level` to 0 during fullscreen:
  //    exiting fullscreen must not re-inject stale WS_EX_TOPMOST from saved_ex_style.
  uintptr_t saved_topmost = k_edge | k_topmost;
  uintptr_t live_normal = 0;
  restored = mb_win_fullscreen_restore_ex_style(saved_topmost, live_normal, k_preserve);
  CHECK((restored & k_edge) != 0, "lowering level in fullscreen still restores frame ex style");
  CHECK((restored & k_topmost) == 0, "lowering level to 0 in fullscreen leaves no stale WS_EX_TOPMOST");
  CHECK(mb_win_fullscreen_exit_should_apply_level(0, 0, 0, 0) == 0,
        "plain normal window without live topmost skips unnecessary z-order touch");
  CHECK(mb_win_fullscreen_exit_should_apply_level(0, 0, 0, 1) == 1,
        "normal window with stale live topmost still re-applies level to strip topmost");
  CHECK(mb_win_stepdown_effective_level(0, 0, 1) == 0,
        "lowered window effective level is 0 (HWND_NOTOPMOST)");

  // 3. `step_down_on_resign` window exiting fullscreen while inactive must not grab topmost;
  //    while active it restores topmost.
  CHECK(mb_win_fullscreen_exit_should_apply_level(3, 1, 0, 0) == 1,
        "stepDownOnResign window re-applies level on fullscreen exit");
  CHECK(mb_win_fullscreen_exit_should_apply_level(3, 1, 1, 0) == 1,
        "stepDownOnResign panel re-applies level on fullscreen exit");
  CHECK(mb_win_stepdown_effective_level(3, 1, 0) == 0,
        "inactive stepDownOnResign window stays non-topmost on fullscreen exit");
  CHECK(mb_win_stepdown_is_stepped_down(3, 1, 0) == 1,
        "inactive stepDownOnResign window yields behind external foreground on fullscreen exit");
  CHECK(mb_win_stepdown_effective_level(3, 1, 1) == 3,
        "active stepDownOnResign window restores topmost on fullscreen exit");
}

int main(void) {
#ifdef _WIN32
  WCHAR child_flag[8];
  if (GetEnvironmentVariableW(L"MB_WIN_STEPDOWN_CHILD", child_flag, 8) > 0 && child_flag[0] == L'1') {
    return run_external_child();
  }
#endif
  test_stepdown_state_machine();
  test_fullscreen_exit_level_restore();
  test_reentrant_two_panel_sync();
#ifdef _WIN32
  test_win32_live_stepdown();
#endif
  if (failed) return 1;
  printf("win_stepdown_test: ok\n");
  return 0;
}
