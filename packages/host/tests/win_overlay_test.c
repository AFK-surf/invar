#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <math.h>
#include <stdio.h>
#include "win_overlay.h"

static int failed = 0;

#define CHECK(expr)                                                              \
  do {                                                                           \
    if (!(expr)) {                                                               \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);            \
      failed++;                                                                  \
    }                                                                            \
  } while (0)

static HWND open_test_overlay(HWND cover_h, HWND below_h, int has_below, const wchar_t *cls, HINSTANCE inst,
                              int *live_count) {
  RECT rc;
  HWND below_root = NULL;
  if (!mb_win_overlay_resolve_target(cover_h, below_h, has_below, &rc, &below_root)) return NULL;
  DWORD ex = mb_win_overlay_create_ex_style();
  DWORD st = mb_win_overlay_style();
  HWND h = CreateWindowExW(ex, cls, L"", st, rc.left, rc.top, rc.right - rc.left, rc.bottom - rc.top, NULL, NULL,
                           inst, NULL);
  if (!h) return NULL;
  if (!mb_win_overlay_exclude_then_click_through(h, NULL, NULL)) {
    DestroyWindow(h);
    return NULL;
  }
  if (!mb_win_overlay_order(h, below_root)) {
    DestroyWindow(h);
    return NULL;
  }
  ShowWindow(h, SW_SHOWNOACTIVATE);
  if (live_count) (*live_count)++;
  return h;
}

int main(void) {
  // 1. Build-version gating for WDA_EXCLUDEFROMCAPTURE (Win10 2004 = build 19041+).
  CHECK(mb_win_overlay_build_supported(10, 19040) == 0);
  CHECK(mb_win_overlay_build_supported(10, 19041) == 1);
  CHECK(mb_win_overlay_build_supported(10, 22621) == 1);
  CHECK(mb_win_overlay_build_supported(11, 0) == 1);
  CHECK(mb_win_overlay_build_supported(6, 9600) == 0);

  // 1b. Strict finite-integer validation for coverOf / below window IDs.
  {
    int parsed = -99;
    CHECK(mb_win_overlay_parse_wid(0.0, 32, &parsed) == 1 && parsed == 0);
    CHECK(mb_win_overlay_parse_wid(1.0, 32, &parsed) == 1 && parsed == 1);
    CHECK(mb_win_overlay_parse_wid(31.0, 32, &parsed) == 1 && parsed == 31);
    CHECK(mb_win_overlay_parse_wid(-0.0, 32, &parsed) == 1 && parsed == 0);
    CHECK(mb_win_overlay_parse_wid(-1.0, 32, &parsed) == 0);
    CHECK(mb_win_overlay_parse_wid(0.5, 32, &parsed) == 0);
    CHECK(mb_win_overlay_parse_wid(1.9, 32, &parsed) == 0);
    CHECK(mb_win_overlay_parse_wid(32.0, 32, &parsed) == 0);
    CHECK(mb_win_overlay_parse_wid(1e30, 32, &parsed) == 0);
    CHECK(mb_win_overlay_parse_wid(-1e30, 32, &parsed) == 0);
    CHECK(mb_win_overlay_parse_wid((double)NAN, 32, &parsed) == 0);
    CHECK(mb_win_overlay_parse_wid((double)INFINITY, 32, &parsed) == 0);
    CHECK(mb_win_overlay_parse_wid(-(double)INFINITY, 32, &parsed) == 0);
    CHECK(mb_win_overlay_parse_wid(0.0, 0, &parsed) == 0);
  }

  // 2. Style bits contract.
  DWORD st = mb_win_overlay_style();
  DWORD ex = mb_win_overlay_ex_style();
  CHECK((st & WS_POPUP) != 0);
  CHECK((st & WS_OVERLAPPEDWINDOW) == 0);
  CHECK((ex & WS_EX_TOOLWINDOW) != 0);
  CHECK((ex & WS_EX_NOREDIRECTIONBITMAP) != 0);
  CHECK((ex & WS_EX_LAYERED) != 0);
  CHECK((ex & WS_EX_TRANSPARENT) != 0);
  CHECK((ex & WS_EX_NOACTIVATE) != 0);

  HINSTANCE inst = GetModuleHandleW(NULL);
  WNDCLASSW wc;
  ZeroMemory(&wc, sizeof wc);
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = inst;
  wc.lpszClassName = L"InvarWinOverlayTestCls";
  RegisterClassW(&wc);

  HWND host_w = CreateWindowExW(0, wc.lpszClassName, L"host", WS_OVERLAPPEDWINDOW, 40, 40, 320, 240, NULL, NULL,
                                inst, NULL);
  CHECK(host_w != NULL);
  if (!host_w) return 1;
  ShowWindow(host_w, SW_SHOWNOACTIVATE);

  int live = 0;

  // 3. Failure paths: NULL/invalid coverOf, invalid below, hidden below, minimized below leave 0 windows.
  CHECK(open_test_overlay(NULL, NULL, 0, wc.lpszClassName, inst, &live) == NULL);
  CHECK(live == 0);
  CHECK(open_test_overlay(host_w, NULL, 1, wc.lpszClassName, inst, &live) == NULL);
  CHECK(live == 0);

  HWND hidden_w = CreateWindowExW(0, wc.lpszClassName, L"hidden", WS_OVERLAPPEDWINDOW, 60, 60, 200, 150, NULL, NULL,
                                  inst, NULL);
  CHECK(hidden_w != NULL);
  CHECK(open_test_overlay(host_w, hidden_w, 1, wc.lpszClassName, inst, &live) == NULL);
  CHECK(live == 0);
  {
    RECT r0;
    HWND b0 = NULL;
    // (the resolver itself refuses a hidden `below`, not only the later ordering step)
    CHECK(mb_win_overlay_resolve_target(host_w, hidden_w, 1, &r0, &b0) == 0);
  }
  if (hidden_w) DestroyWindow(hidden_w);

  HWND min_w = CreateWindowExW(0, wc.lpszClassName, L"min", WS_OVERLAPPEDWINDOW, 60, 60, 200, 150, NULL, NULL,
                               inst, NULL);
  CHECK(min_w != NULL);
  if (min_w) {
    ShowWindow(min_w, SW_SHOWMINNOACTIVE);
    CHECK(open_test_overlay(host_w, min_w, 1, wc.lpszClassName, inst, &live) == NULL);
    CHECK(live == 0);
    RECT r1;
    HWND b1 = NULL;
    CHECK(mb_win_overlay_resolve_target(host_w, min_w, 1, &r1, &b1) == 0);
    DestroyWindow(min_w);
  }

  // 4. Overlay covering host_w without below: rect matches monitor rcMonitor, styles match, topmost, not in taskbar.
  MONITORINFO mi;
  ZeroMemory(&mi, sizeof mi);
  mi.cbSize = (DWORD)sizeof mi;
  HMONITOR mon = MonitorFromWindow(host_w, MONITOR_DEFAULTTONEAREST);
  CHECK(GetMonitorInfoW(mon, &mi) != 0);

  HWND fg_before = GetForegroundWindow();
  DWORD probe_err = 0;
  int probe_ok = mb_win_overlay_exclusion_probe(wc.lpszClassName, inst, &probe_err);
  HWND ov_top = open_test_overlay(host_w, NULL, 0, wc.lpszClassName, inst, &live);
  CHECK(probe_ok == (ov_top != NULL ? 1 : 0));
  CHECK(probe_ok == 1 && probe_err == 0);
  CHECK(ov_top != NULL && live == 1);
  if (ov_top) {
    CHECK(GetForegroundWindow() == fg_before);
    // (win_app.c win_open_overlay refuses the overlay unless WDA_EXCLUDEFROMCAPTURE succeeds on this very style)
    DWORD aff = 0;
    CHECK(GetWindowDisplayAffinity(ov_top, &aff) != 0 && aff == WDA_EXCLUDEFROMCAPTURE);
    RECT wr;
    CHECK(GetWindowRect(ov_top, &wr) != 0);
    CHECK(wr.left == mi.rcMonitor.left && wr.top == mi.rcMonitor.top && wr.right == mi.rcMonitor.right &&
          wr.bottom == mi.rcMonitor.bottom);
    LONG_PTR got_ex = GetWindowLongPtrW(ov_top, GWL_EXSTYLE);
    CHECK((got_ex & WS_EX_TOOLWINDOW) != 0);
    CHECK((got_ex & WS_EX_NOREDIRECTIONBITMAP) != 0);
    CHECK((got_ex & WS_EX_LAYERED) != 0);
    CHECK((got_ex & WS_EX_TRANSPARENT) != 0);
    CHECK((got_ex & WS_EX_NOACTIVATE) != 0);
    CHECK((got_ex & WS_EX_TOPMOST) != 0);
    DestroyWindow(ov_top);
    live--;
  }

  // 5. Overlay ordered directly below non-topmost host_w: GW_HWNDPREV of overlay is host_w, not topmost.
  HWND ov_below = open_test_overlay(host_w, host_w, 1, wc.lpszClassName, inst, &live);
  CHECK(ov_below != NULL && live == 1);
  if (ov_below) {
    LONG_PTR got_ex = GetWindowLongPtrW(ov_below, GWL_EXSTYLE);
    CHECK((got_ex & WS_EX_TOPMOST) == 0);
    CHECK(GetWindow(ov_below, GW_HWNDPREV) == host_w);
    CHECK(GetWindow(host_w, GW_HWNDNEXT) == ov_below);
    DestroyWindow(ov_below);
    live--;
  }

  // 5b. Overlay ordered directly below a TOPMOST window: it joins the topmost band, directly beneath it.
  HWND top_w = CreateWindowExW(WS_EX_TOPMOST, wc.lpszClassName, L"top", WS_OVERLAPPEDWINDOW, 80, 80, 200, 150, NULL,
                               NULL, inst, NULL);
  CHECK(top_w != NULL);
  if (top_w) {
    ShowWindow(top_w, SW_SHOWNOACTIVATE);
    HWND ov_tb = open_test_overlay(host_w, top_w, 1, wc.lpszClassName, inst, &live);
    CHECK(ov_tb != NULL && live == 1);
    if (ov_tb) {
      CHECK((GetWindowLongPtrW(ov_tb, GWL_EXSTYLE) & WS_EX_TOPMOST) != 0);
      CHECK(GetWindow(ov_tb, GW_HWNDPREV) == top_w);
      DestroyWindow(ov_tb);
      live--;
    }
    DestroyWindow(top_w);
  }

  // 6. Overlay ordered below an embedded child window resolves GA_ROOT and sits directly below host_w.
  HWND child_w = CreateWindowExW(0, wc.lpszClassName, L"child", WS_CHILD | WS_VISIBLE, 0, 0, 80, 60, host_w, NULL,
                                 inst, NULL);
  CHECK(child_w != NULL);
  if (child_w) {
    HWND ov_child = open_test_overlay(child_w, child_w, 1, wc.lpszClassName, inst, &live);
    CHECK(ov_child != NULL && live == 1);
    if (ov_child) {
      CHECK(GetWindow(ov_child, GW_HWNDPREV) == host_w);
      DestroyWindow(ov_child);
      live--;
    }
    DestroyWindow(child_w);
  }

  // 7. Regular transparent click-through window capture exclusion toggle via shared retry helper (both directions).
  {
    const DWORD kClickEx = WS_EX_NOREDIRECTIONBITMAP | WS_EX_TOOLWINDOW | WS_EX_LAYERED | WS_EX_TRANSPARENT;
    HWND ct_w = CreateWindowExW(kClickEx, wc.lpszClassName, L"clickthrough", WS_POPUP, 0, 0, 64, 64, NULL, NULL,
                                inst, NULL);
    CHECK(ct_w != NULL);
    if (ct_w) {
      MbWinCaptureAffinityTrace tr_ex, tr_in;
      DWORD aff = 0;
      CHECK(mb_win_set_exclude_from_capture_retry(ct_w, 1, 1, 1, NULL, NULL, &tr_ex) == 1);
      CHECK(tr_ex.accepted == 1);
      CHECK(mb_win_capture_complete(&tr_ex) == 1);
      CHECK(GetWindowDisplayAffinity(ct_w, &aff) != 0 && aff == WDA_EXCLUDEFROMCAPTURE);
      CHECK((GetWindowLongPtrW(ct_w, GWL_EXSTYLE) & (WS_EX_LAYERED | WS_EX_TRANSPARENT)) ==
            (WS_EX_LAYERED | WS_EX_TRANSPARENT));

      aff = WDA_EXCLUDEFROMCAPTURE;
      CHECK(mb_win_set_exclude_from_capture_retry(ct_w, 0, 1, 1, NULL, NULL, &tr_in) == 1);
      CHECK(tr_in.accepted == 1);
      CHECK(mb_win_capture_complete(&tr_in) == 1);
      CHECK(GetWindowDisplayAffinity(ct_w, &aff) != 0 && aff == WDA_NONE);
      CHECK((GetWindowLongPtrW(ct_w, GWL_EXSTYLE) & (WS_EX_LAYERED | WS_EX_TRANSPARENT)) ==
            (WS_EX_LAYERED | WS_EX_TRANSPARENT));
      DestroyWindow(ct_w);
    }
  }

  DestroyWindow(host_w);
  UnregisterClassW(wc.lpszClassName, inst);
  CHECK(live == 0);
  if (failed) return 1;
  printf("win_overlay_test: ok\n");
  return 0;
}
