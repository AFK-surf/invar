#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <dwmapi.h>
#define MB_WIN_OCCLUSION_WIN32
#endif

#include "win_occlusion.h"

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
#endif

int main(void) {
  test_pure_geometry();
#ifdef _WIN32
  test_win32_hwnd_probe();
#endif
  if (g_failures != 0) {
    fprintf(stderr, "win_occlusion_test: %d failure(s)\n", g_failures);
    return 1;
  }
  printf("win_occlusion_test: ok\n");
  return 0;
}
