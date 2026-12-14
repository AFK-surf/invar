// Tests Windows primary-window placement capture and restoration (win_place.h) against real HWNDs.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "win_place.h"

static void test_coord_helpers(void) {
  // Primary monitor with a 40px top taskbar.
  RECT mon = {0, 0, 1920, 1080};
  RECT work = {0, 40, 1920, 1080};
  RECT screen_r = {100, 40, 1300, 840};
  RECT work_r = {0}, back_r = {0};
  mb_win_place_rect_to_workspace(&screen_r, &mon, &work, &work_r);
  assert(work_r.left == 100 && work_r.top == 0 && work_r.right == 1300 && work_r.bottom == 800);
  mb_win_place_rect_to_screen(&work_r, &mon, &work, &back_r);
  assert(EqualRect(&back_r, &screen_r));

  // Secondary monitor to the left with an 80px left taskbar.
  RECT mon2 = {-1920, 0, 0, 1080};
  RECT work2 = {-1840, 0, 0, 1080};
  RECT screen2 = {-1840, 50, -640, 850};
  mb_win_place_rect_to_workspace(&screen2, &mon2, &work2, &work_r);
  assert(work_r.left == -1920 && work_r.top == 50 && work_r.right == -720 && work_r.bottom == 850);
  mb_win_place_rect_to_screen(&work_r, &mon2, &work2, &back_r);
  assert(EqualRect(&back_r, &screen2));
}

static void test_capture_and_restore(void) {
  HMONITOR primary = MonitorFromPoint((POINT){0, 0}, MONITOR_DEFAULTTOPRIMARY);
  MONITORINFO mi = {sizeof mi};
  assert(GetMonitorInfoW(primary, &mi));
  RECT w = mi.rcWork;

  // Create a visible normal window at a known screen rect.
  int x = w.left + 80;
  int y = w.top + 60;
  int cx = 520;
  int cy = 380;
  HWND h1 = CreateWindowExW(0, L"STATIC", L"PlaceTest1", WS_OVERLAPPEDWINDOW, x, y, cx, cy, NULL, NULL, NULL, NULL);
  assert(h1);

  // Hidden before first show: capture must refuse so it cannot overwrite a saved placement.
  WINDOWPLACEMENT p = {0};
  assert(!mb_win_place_capture(h1, 0, NULL, &p));

  ShowWindow(h1, SW_SHOWNOACTIVATE);
  assert(SetWindowPos(h1, NULL, x, y, cx, cy, SWP_NOACTIVATE | SWP_NOZORDER));
  RECT want_rect = {0};
  assert(GetWindowRect(h1, &want_rect));

  // Normal visible capture records exact on-screen rect (converted to workspace coords).
  assert(mb_win_place_capture(h1, 0, NULL, &p));
  assert(p.length == sizeof p);
  assert(mb_win_place_valid_on_screen(&p));

  // Restore onto a brand-new hidden window positioned elsewhere.
  HWND h2 = CreateWindowExW(0, L"STATIC", L"PlaceTest2", WS_OVERLAPPEDWINDOW, w.left + 10, w.top + 10, 240, 180,
                            NULL, NULL, NULL, NULL);
  assert(h2);
  int show_cmd = mb_win_place_restore(h2, &p);
  assert(show_cmd == SW_SHOW);
  RECT got_rect = {0};
  assert(GetWindowRect(h2, &got_rect));
  assert(EqualRect(&got_rect, &want_rect));
  DestroyWindow(h2);

  // Full-screen capture returns saved_place instead of the borderless full-screen rect.
  WINDOWPLACEMENT fs_saved = p;
  assert(SetWindowPos(h1, NULL, w.left, w.top, w.right - w.left, w.bottom - w.top, SWP_NOACTIVATE | SWP_NOZORDER));
  WINDOWPLACEMENT fs_out = {0};
  assert(mb_win_place_capture(h1, 1, &fs_saved, &fs_out));
  assert(memcmp(&fs_out, &fs_saved, sizeof fs_out) == 0);

  // Maximize -> capture records SW_SHOWMAXIMIZED -> hide to tray -> capture returns 0 (does not clobber).
  ShowWindow(h1, SW_SHOWMAXIMIZED);
  assert(IsZoomed(h1));
  WINDOWPLACEMENT max_p = {0};
  assert(mb_win_place_capture(h1, 0, NULL, &max_p));
  assert(max_p.showCmd == SW_SHOWMAXIMIZED);

  ShowWindow(h1, SW_HIDE);
  WINDOWPLACEMENT hidden_p = max_p;
  assert(!mb_win_place_capture(h1, 0, NULL, &hidden_p));
  assert(hidden_p.showCmd == SW_SHOWMAXIMIZED);

  // Restoring a saved maximized placement returns SW_SHOWMAXIMIZED, and revealing a hidden-start
  // window with that deferred show command actually maximizes it (IsZoomed == TRUE).
  HWND h3 = CreateWindowExW(0, L"STATIC", L"PlaceTest3", WS_OVERLAPPEDWINDOW, w.left + 10, w.top + 10, 240, 180,
                            NULL, NULL, NULL, NULL);
  assert(h3);
  int hidden_first_show = mb_win_place_restore(h3, &max_p);
  assert(hidden_first_show == SW_SHOWMAXIMIZED);
  assert(!IsWindowVisible(h3));
  ShowWindow(h3, hidden_first_show);
  assert(IsZoomed(h3));
  ShowWindow(h3, SW_HIDE);

  // Minimized-from-maximized also restores as SW_SHOWMAXIMIZED.
  WINDOWPLACEMENT min_max_p = max_p;
  min_max_p.showCmd = SW_SHOWMINIMIZED;
  min_max_p.flags = WPF_RESTORETOMAXIMIZED;
  assert(mb_win_place_restore(h3, &min_max_p) == SW_SHOWMAXIMIZED);

  // Invalid placements (too small, overflowing 32-bit LONG diff, or off-screen) are rejected.
  WINDOWPLACEMENT tiny_p = p;
  tiny_p.rcNormalPosition.right = tiny_p.rcNormalPosition.left + 50;
  assert(!mb_win_place_valid_on_screen(&tiny_p));
  assert(mb_win_place_restore(h3, &tiny_p) == SW_SHOW);

  WINDOWPLACEMENT overflow_p = p;
  overflow_p.rcNormalPosition.left = LONG_MIN;
  overflow_p.rcNormalPosition.right = 100;
  assert(!mb_win_place_valid_on_screen(&overflow_p));
  assert(mb_win_place_restore(h3, &overflow_p) == SW_SHOW);

  WINDOWPLACEMENT off_p = p;
  off_p.rcNormalPosition.left = -50000;
  off_p.rcNormalPosition.top = -50000;
  off_p.rcNormalPosition.right = -49000;
  off_p.rcNormalPosition.bottom = -49000;
  assert(!mb_win_place_valid_on_screen(&off_p));
  assert(mb_win_place_restore(h3, &off_p) == SW_SHOW);

  DestroyWindow(h3);
  DestroyWindow(h1);
}

int main(void) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  test_coord_helpers();
  test_capture_and_restore();
  puts("win_place_test: ok");
  return 0;
}
