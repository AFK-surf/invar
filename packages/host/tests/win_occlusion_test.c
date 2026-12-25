#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwmapi.h>
#define MB_WIN_OCCLUSION_WIN32
#endif

#include "win_occlusion.h"
#ifdef _WIN32
#define MB_WIN_OCC_WATCH_MS 100  // (a second in an app)
#include "win_occlusion_watch.h"
#endif

static int g_failures = 0;

#define CHECK(cond)                                                                      \
  do {                                                                                   \
    if (!(cond)) {                                                                       \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                    \
      g_failures++;                                                                      \
    }                                                                                    \
  } while (0)

static void test_pure_geometry(void) {
  MbWinRect target = {100, 100, 500, 400};

  // Empty target / null or zero covers always fail open (0).
  MbWinRect empty_r = {100, 100, 100, 400};
  MbWinRect cover_all = {0, 0, 1000, 1000};
  CHECK(mb_win_rect_fully_covered(empty_r, &cover_all, 1) == 0);
  CHECK(mb_win_rect_fully_covered(target, NULL, 1) == 0);
  CHECK(mb_win_rect_fully_covered(target, &cover_all, 0) == 0);

  // Single window exact and enclosing coverage.
  CHECK(mb_win_rect_fully_covered(target, &target, 1) == 1);
  CHECK(mb_win_rect_fully_covered(target, &cover_all, 1) == 1);

  // Two windows stitched horizontally and vertically.
  MbWinRect horiz[2] = {{100, 100, 300, 400}, {300, 100, 500, 400}};
  CHECK(mb_win_rect_fully_covered(target, horiz, 2) == 1);

  MbWinRect vert[2] = {{100, 100, 500, 250}, {100, 250, 500, 400}};
  CHECK(mb_win_rect_fully_covered(target, vert, 2) == 1);

  // 1px vertical gap or 1px horizontal gap must NOT count as covered.
  MbWinRect gap_v[2] = {{100, 100, 299, 400}, {300, 100, 500, 400}};
  CHECK(mb_win_rect_fully_covered(target, gap_v, 2) == 0);

  MbWinRect gap_h[2] = {{100, 100, 500, 249}, {100, 250, 500, 400}};
  CHECK(mb_win_rect_fully_covered(target, gap_h, 2) == 0);

  // Partial overlap leaving one corner exposed.
  MbWinRect partial[2] = {{100, 100, 499, 400}, {100, 100, 500, 399}};
  CHECK(mb_win_rect_fully_covered(target, partial, 2) == 0);

  // Non-maximized 12px corner inset fails open when cover equals target,
  // succeeds when cover extends >= 12px on all sides, and empties tiny covers.
  MbWinRect inset_same = mb_win_cover_inset_rect(target, 0, MB_WIN_OCC_CORNER_INSET);
  CHECK(mb_win_rect_fully_covered(target, &inset_same, 1) == 0);

  MbWinRect expanded = {100 - 12, 100 - 12, 500 + 12, 400 + 12};
  MbWinRect inset_exp = mb_win_cover_inset_rect(expanded, 0, MB_WIN_OCC_CORNER_INSET);
  CHECK(mb_win_rect_fully_covered(target, &inset_exp, 1) == 1);

  MbWinRect tiny = {0, 0, 24, 24};
  CHECK(mb_win_rect_empty(mb_win_cover_inset_rect(tiny, 0, MB_WIN_OCC_CORNER_INSET)) == 1);

  // Maximized window is not inset.
  MbWinRect zoomed_same = mb_win_cover_inset_rect(target, 1, MB_WIN_OCC_CORNER_INSET);
  CHECK(mb_win_rect_fully_covered(target, &zoomed_same, 1) == 1);

  // Off-screen clipping intersection: partially off-monitor target whose on-screen
  // portion is fully covered returns 1; completely off-monitor target fails open (0).
  MbWinRect monitor = {0, 0, 1920, 1080};
  MbWinRect half_off = {-200, 100, 300, 500};
  MbWinRect clipped = mb_win_rect_intersect(half_off, monitor);
  CHECK(clipped.left == 0 && clipped.top == 100 && clipped.right == 300 && clipped.bottom == 500);
  MbWinRect on_screen_cover = {0, 50, 400, 600};
  CHECK(mb_win_rect_fully_covered(clipped, &on_screen_cover, 1) == 1);

  MbWinRect fully_off = {-500, 100, -100, 500};
  MbWinRect clipped_empty = mb_win_rect_intersect(fully_off, monitor);
  CHECK(mb_win_rect_empty(clipped_empty) == 1);
  CHECK(mb_win_rect_fully_covered(clipped_empty, &cover_all, 1) == 0);

  // Remainder split overflow must fail open (return 0) even if a final giant cover follows.
  // Subtracting a 9x9 grid of disjoint 2x2 holes splits the remainder beyond MB_WIN_OCC_MAX_REM (64).
  MbWinRect big_target = {0, 0, 1000, 1000};
  MbWinRect holes[82];
  int idx = 0;
  for (int row = 0; row < 9; row++) {
    for (int col = 0; col < 9; col++) {
      int x = 10 + col * 100;
      int y = 10 + row * 100;
      holes[idx].left = x;
      holes[idx].top = y;
      holes[idx].right = x + 2;
      holes[idx].bottom = y + 2;
      idx++;
    }
  }
  holes[idx] = big_target;
  idx++;
  CHECK(mb_win_rect_fully_covered(big_target, holes, idx) == 0);
}

// Two monitors, the second to the left of the first: a window is covered only where it is covered on each it is on.
static void test_two_monitors(void) {
  MbWinRect first = {0, 0, 1920, 1080}, second = {-1280, 0, 0, 1024}, all = {-1280, 0, 1920, 1080};
  MbWinRect across = {-200, 100, 300, 500};
  MbWinRect seen = mb_win_occ_on_screens(across, first, all, 2);
  CHECK(seen.left == -200 && seen.right == 300);
  CHECK(mb_win_rect_fully_covered(seen, &first, 1) == 0);
  CHECK(mb_win_rect_fully_covered(seen, &second, 1) == 0);
  MbWinRect both[2] = {first, second};
  CHECK(mb_win_rect_fully_covered(seen, both, 2) == 1);
  // (on the second alone: what is full screen on the first covers nothing of it)
  MbWinRect there = {-1000, 100, -500, 500};
  seen = mb_win_occ_on_screens(there, second, all, 2);
  CHECK(mb_win_rect_fully_covered(seen, &first, 1) == 0);
  CHECK(mb_win_rect_fully_covered(seen, &second, 1) == 1);
  // (one monitor: the part past its edge is seen by nobody)
  seen = mb_win_occ_on_screens(across, first, first, 1);
  CHECK(mb_win_rect_fully_covered(seen, &first, 1) == 1);
}

#ifdef _WIN32
static void pump_messages_briefly(void) {
  MSG msg;
  for (int i = 0; i < 32; i++) {
    if (!PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) break;
    TranslateMessage(&msg);
    DispatchMessageW(&msg);
  }
}

static void test_win32_hwnd_probe(void) {
  WNDCLASSEXW wc;
  ZeroMemory(&wc, sizeof(wc));
  wc.cbSize = sizeof(wc);
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"MbWinOcclusionTestClass";
  ATOM atom = RegisterClassExW(&wc);
  CHECK(atom != 0);
  if (!atom) return;

  POINT origin = {0, 0};
  HMONITOR mon = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
  int base_x = 120;
  int base_y = 120;
  if (mon) {
    MONITORINFO mi;
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(mon, &mi)) {
      base_x = (int)mi.rcMonitor.left + 120;
      base_y = (int)mi.rcMonitor.top + 120;
    }
  }

  // (never the foreground window, which the probe holds as not occluded, whatever another test's windows do)
  HWND bot_h = CreateWindowExW(
      WS_EX_NOACTIVATE, wc.lpszClassName, L"OccBot", WS_POPUP,
      base_x, base_y, 200, 200, NULL, NULL, wc.hInstance, NULL);
  HWND top_h = CreateWindowExW(
      0, wc.lpszClassName, L"OccTop", WS_POPUP,
      base_x - 40, base_y - 40, 280, 280, NULL, NULL, wc.hInstance, NULL);
  CHECK(bot_h != NULL && top_h != NULL);
  if (!bot_h || !top_h) {
    if (bot_h) DestroyWindow(bot_h);
    if (top_h) DestroyWindow(top_h);
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return;
  }

  ShowWindow(bot_h, SW_SHOWNOACTIVATE);
  ShowWindow(top_h, SW_SHOW);
  SetWindowPos(top_h, HWND_TOPMOST, base_x - 40, base_y - 40, 280, 280, SWP_NOACTIVATE | SWP_SHOWWINDOW);
  SetWindowPos(bot_h, top_h, base_x, base_y, 200, 200, SWP_NOACTIVATE | SWP_SHOWWINDOW);
  pump_messages_briefly();

  // Case 1: Opaque top window completely covers bottom window (with >= 40px margin > 12px inset).
  CHECK(mb_win_probe_hwnd_occluded(bot_h) == 1);

  // Case 1b: Passing opaque top_h in skip_hwnds (e.g. in-process clear/backdrop window) must NOT occlude.
  CHECK(mb_win_probe_hwnd_occluded_ex(bot_h, &top_h, 1) == 0);

  // Case 2: Layered translucent top window (alpha = 200) must NOT occlude.
  LONG_PTR orig_ex = GetWindowLongPtrW(top_h, GWL_EXSTYLE);
  SetWindowLongPtrW(top_h, GWL_EXSTYLE, orig_ex | WS_EX_LAYERED);
  CHECK(SetLayeredWindowAttributes(top_h, 0, 200, LWA_ALPHA) != 0);
  pump_messages_briefly();
  CHECK(mb_win_probe_hwnd_occluded(bot_h) == 0);

  // Case 2b: Layered window with flags == 0 (no LWA_ALPHA) must fail open and NOT occlude.
  CHECK(SetLayeredWindowAttributes(top_h, 0, 255, 0) != 0);
  pump_messages_briefly();
  CHECK(mb_win_probe_hwnd_occluded(bot_h) == 0);

  // Case 3: Layered opaque top window (alpha = 255, no colorkey) DOES occlude.
  CHECK(SetLayeredWindowAttributes(top_h, 0, 255, LWA_ALPHA) != 0);
  pump_messages_briefly();
  CHECK(mb_win_probe_hwnd_occluded(bot_h) == 1);

  // Case 4: WS_EX_TRANSPARENT top window must NOT occlude.
  SetWindowLongPtrW(top_h, GWL_EXSTYLE, orig_ex | WS_EX_LAYERED | WS_EX_TRANSPARENT);
  pump_messages_briefly();
  CHECK(mb_win_probe_hwnd_occluded(bot_h) == 0);

  // Case 5: Restore opaque style and move top window away -> NOT occluded.
  SetWindowLongPtrW(top_h, GWL_EXSTYLE, orig_ex);
  SetWindowPos(top_h, HWND_TOPMOST, base_x + 400, base_y, 280, 280, SWP_NOACTIVATE);
  pump_messages_briefly();
  CHECK(mb_win_probe_hwnd_occluded(bot_h) == 0);

  // Case 6: Move back over bottom window, then hide top window -> NOT occluded.
  SetWindowPos(top_h, HWND_TOPMOST, base_x - 40, base_y - 40, 280, 280, SWP_NOACTIVATE);
  pump_messages_briefly();
  CHECK(mb_win_probe_hwnd_occluded(bot_h) == 1);
  ShowWindow(top_h, SW_HIDE);
  pump_messages_briefly();
  CHECK(mb_win_probe_hwnd_occluded(bot_h) == 0);

  DestroyWindow(top_h);
  DestroyWindow(bot_h);
  UnregisterClassW(wc.lpszClassName, wc.hInstance);
}

// The watch as win_app.c has it, over one window of the app's (`w_under`) and what covers it: each look on this thread
// counted, as each is a wake of the app's.
#define WM_LOOK (WM_APP + 9)
static HWND w_under;
static int w_occluded, w_looks, w_away, w_heard;

static void w_ask(void) { mb_win_occ_ask(w_under, WM_LOOK); }
// Something told, of any window there is: other programs' too, as the tests run beside this one open and close theirs.
static void w_event(void) {
  w_heard++;
  w_ask();
}

static void w_look(void) {
  w_looks++;
  mb_win_occ_taken();
  int may = IsWindowVisible(w_under) && !IsIconic(w_under) && GetForegroundWindow() != w_under;
  w_occluded = may && mb_win_probe_hwnd_occluded(w_under);
  MbWinOccSeenAll now = {0};
  now.target = w_under;
  now.msg = WM_LOOK;
  if (may) {
    now.wins[0].h = w_under;
    now.wins[0].occluded = w_occluded;
    now.n = 1;
  }
  if (mb_win_occ_follow(&now, w_away)) w_ask();
}

static LRESULT CALLBACK w_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_LOOK) {
    w_look();
    return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

static void w_pump(int ms, int until_occluded) {
  for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < (ULONGLONG)ms && w_occluded != until_occluded;) {
    MSG msg;
    MsgWaitForMultipleObjects(0, NULL, FALSE, 5, QS_ALLINPUT);
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
  }
}

// Settled: what was asked for looked at, nothing more on its way.
static void w_settle(void) { w_pump(60, -1); }

// The pool's looks held off (and let on again), so what is seen is what was heard.
static void w_pool(int on) {
  LARGE_INTEGER due;
  due.QuadPart = MB_WIN_OCC_WATCH_MS * -10000LL;
  FILETIME at = {due.LowPart, (DWORD)due.HighPart};
  SetThreadpoolTimer(mb_win_occ_watch.timer, on ? &at : NULL, on ? MB_WIN_OCC_WATCH_MS : 0, 0);
  if (!on) WaitForThreadpoolTimerCallbacks(mb_win_occ_watch.timer, TRUE);
}

#define COVERED(ms) (w_pump(ms, 1), w_occluded == 1)
#define SEEN(ms) (w_pump(ms, 0), w_occluded == 0)

static void test_watch(void) {
  WNDCLASSW wc = {0};
  wc.lpfnWndProc = w_proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"MbWinOccWatchTest";
  RegisterClassW(&wc);
  const DWORD ex = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
  w_under = CreateWindowExW(ex | WS_EX_TOPMOST, wc.lpszClassName, L"under", WS_POPUP, 160, 160, 200, 200, NULL, NULL,
                            wc.hInstance, NULL);
  HWND over = CreateWindowExW(ex | WS_EX_TOPMOST, wc.lpszClassName, L"over", WS_POPUP, 120, 120, 280, 280, NULL, NULL,
                              wc.hInstance, NULL);
  CHECK(w_under && over);
  if (!w_under || !over) return;
  const UINT still = SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE;
  MbWinOccWatch *w = &mb_win_occ_watch;
  mb_win_occ_listen(w_event);
  ShowWindow(w_under, SW_SHOWNOACTIVATE);
  w_ask();
  w_settle();
  CHECK(w_occluded == 0 && w->ticking && !w->moves);  // (moves unheard while nothing covers it)

  // Each way of being covered and seen again that is told: at once, the pool's look held off.
  w_pool(0);
  SetWindowPos(over, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
  CHECK(COVERED(3000));
  CHECK(w->moves != NULL);
  // dragged away while it covers
  for (int x = 120; x <= 440; x += 40) SetWindowPos(over, NULL, x, 120, 0, 0, still);
  CHECK(SEEN(3000));
  w_settle();
  CHECK(!w->moves);
  // moved back: not told, the pool's to find (where another program's window had it looked at, it says nothing of ours:
  // moved away and back again; told of its own move, it would be every time)
  int told = 1;
  for (int tries = 0; tries < 40 && told; tries++) {
    SetWindowPos(over, NULL, 440, 120, 0, 0, still);
    CHECK(SEEN(3000));
    w_settle();
    w_heard = 0;
    SetWindowPos(over, NULL, 120, 120, 0, 0, still);
    w_settle();
    told = w_heard;
  }
  CHECK(!told && w_occluded == 0);
  w_pool(1);
  CHECK(COVERED(3000));
  w_settle();
  w_pool(0);
  // half uncovered is seen
  SetWindowPos(over, NULL, 220, 120, 0, 0, still);
  CHECK(SEEN(3000));
  // covered as a look finds it, with nothing told: looked at once more, for what moved before moves were heard
  w_settle();
  w->on_event = NULL;
  SetWindowPos(over, NULL, 120, 120, 0, 0, still);
  w_looks = 0;
  w_ask();
  CHECK(COVERED(3000));
  w_settle();
  CHECK(w_looks == 2);
  w->on_event = w_event;
  // minimized
  ShowWindow(over, SW_SHOWMINNOACTIVE);
  CHECK(SEEN(3000));
  ShowWindow(over, SW_SHOWNOACTIVATE);
  CHECK(COVERED(3000));
  // hidden
  ShowWindow(over, SW_HIDE);
  CHECK(SEEN(3000));
  ShowWindow(over, SW_SHOWNOACTIVATE);
  CHECK(COVERED(3000));
  // cloaked, as what is left on another virtual desktop
  BOOL cloak = TRUE;
  CHECK(SUCCEEDED(DwmSetWindowAttribute(over, 13 /* DWMWA_CLOAK */, &cloak, sizeof cloak)));
  CHECK(SEEN(3000));
  cloak = FALSE;
  CHECK(SUCCEEDED(DwmSetWindowAttribute(over, 13, &cloak, sizeof cloak)));
  CHECK(COVERED(3000));
  w_settle();

  // Nothing changed, covered or not: the pool looks, this thread is never woken for it.
  w->on_event = NULL;
  w_pool(1);
  for (int covered = 1; covered >= 0; covered--) {
    if (!covered) {
      ShowWindow(over, SW_HIDE);
      CHECK(SEEN(3000));  // (by the pool alone)
    }
    w_settle();
    w_looks = 0;
    LONG before = w->looks;
    w_pump(MB_WIN_OCC_WATCH_MS * 5, -1);
    CHECK(w->looks - before >= 2);
    CHECK(w_looks == 0);
  }
  w->on_event = w_event;

  // Nothing to look at: the display off, the window minimized, no window left. Neither looks nor moves.
  ShowWindow(over, SW_SHOWNOACTIVATE);
  CHECK(COVERED(3000));
  w_settle();
  for (int why = 0; why < 3; why++) {
    CHECK(w->ticking && w->moves);
    if (why == 0) w_away = 1, w_look();
    if (why == 1) ShowWindow(w_under, SW_SHOWMINNOACTIVE);
    if (why == 2) mb_win_occ_stop();
    w_settle();
    CHECK(!w->ticking && !w->moves);
    WaitForThreadpoolTimerCallbacks(w->timer, FALSE);
    LONG before = w->looks;
    w_pump(MB_WIN_OCC_WATCH_MS * 3, -1);
    CHECK(w->looks == before);
    if (why == 0) w_away = 0, w_look();
    if (why == 1) {
      ShowWindow(w_under, SW_SHOWNOACTIVATE);
      SetWindowPos(over, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
      w_ask();
    }
    if (why < 2) CHECK(COVERED(3000));
    w_settle();
  }
  // (a look still on its way as it stopped starts nothing again)
  w_look();
  CHECK(!w->ticking && !w->moves);
  DestroyWindow(over);
  DestroyWindow(w_under);
  UnregisterClassW(wc.lpszClassName, wc.hInstance);
}
#endif

int main(void) {
  test_pure_geometry();
  test_two_monitors();
#ifdef _WIN32
  test_win32_hwnd_probe();
  test_watch();
#endif
  if (g_failures != 0) {
    fprintf(stderr, "win_occlusion_test: %d failure(s)\n", g_failures);
    return 1;
  }
  printf("win_occlusion_test: ok\n");
  return 0;
}
