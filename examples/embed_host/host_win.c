// Stage 2a Standalone Win32 Host Spike (`examples/embed_host/host_win.c`):
// Proves an ordinary Windows Win32 host (owning its own message loop and
// top-level HWNDs — NEVER calling mb_host_run) can LoadLibrary a Pion+Invar
// cdylib DLL and pass all 5 Windows embed gates:
//   1. Two independent D3D11/WARP child HWNDs render live frames in two host HWNDs
//   2. Chinese Unicode WM_CHAR input + VK_RETURN on_submit updates Pion state
//   3. Detaching surface #1 leaves surface #2 alive & rendering fresh frames
//   4. 50 consecutive attach/detach cycles succeed with zero leaks/crashes
//   5. Parent HWND close never calls exit(0) or PostQuitMessage(0)

#define UNICODE
#define _UNICODE
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>

typedef int (*init_fn)(void);
typedef int (*attach_fn)(void *parent_hwnd, const char *label, int clear_bg);
typedef void (*detach_fn)(int wid);
typedef void *(*view_fn)(int wid);
typedef int (*frames_fn)(int wid);
typedef int (*has_str_fn)(int wid, const char *expected);
typedef void (*focus_fn)(int wid, int on);
typedef void (*poke_fn)(int wid);

static int g_quit_seen = 0;

static void pump_ms(DWORD ms) {
  DWORD until = GetTickCount() + ms;
  MSG m;
  while ((LONG)(until - GetTickCount()) > 0) {
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
      if (m.message == WM_QUIT) {
        g_quit_seen = 1;
        return;
      }
      TranslateMessage(&m);
      DispatchMessageW(&m);
    }
    Sleep(5);
  }
}

// Messages pumped till window `wid` has drawn a frame past `after` (frames counted by `frames`), `most` ms at most:
// its count then. A redraw asked while the window has its frame before still on the device waits for that one to be
// drawn (the host's frames in flight, win_flight.h), on a software rasterizer up to a frame's time (100-250 ms on the
// runner's WARP): the redraw must come, not within a fixed beat.
static int pump_until_frame(frames_fn frames, int wid, int after, DWORD most) {
  DWORD until = GetTickCount() + most;
  while ((LONG)(until - GetTickCount()) > 0 && !g_quit_seen) {
    pump_ms(10);
    if (frames(wid) > after) break;
  }
  return frames(wid);
}

// Each letter of `chars` typed into `child`: its key down, its character, its key up, sent; no message pumped between.
static void type_keys(HWND child, const char *chars) {
  for (int i = 0; chars[i]; i++) {
    WPARAM vk = (WPARAM)(chars[i] - 'a' + 'A');
    SendMessageW(child, WM_KEYDOWN, vk, 0);
    SendMessageW(child, WM_CHAR, (WPARAM)chars[i], 0);
    SendMessageW(child, WM_KEYUP, vk, 0);
  }
}

static LRESULT CALLBACK host_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  return DefWindowProcW(h, msg, wp, lp);
}

static LRESULT CALLBACK red_host_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_ERASEBKGND) {
    RECT rc;
    GetClientRect(h, &rc);
    HBRUSH br = CreateSolidBrush(RGB(255, 0, 0));
    FillRect((HDC)wp, &rc, br);
    DeleteObject(br);
    return 1;
  }
  if (msg == WM_PAINT) {
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(h, &ps);
    HBRUSH br = CreateSolidBrush(RGB(255, 0, 0));
    FillRect(hdc, &ps.rcPaint, br);
    DeleteObject(br);
    EndPaint(h, &ps);
    return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

int main(int argc, const char **argv) {
  if (argc < 2) {
    fprintf(stderr, "Usage: %s <path/to/embed_guest.dll>\n", argv[0]);
    return 2;
  }

  HMODULE lib = LoadLibraryA(argv[1]);
  if (!lib) {
    fprintf(stderr, "FAIL: LoadLibraryA(%s) err=%lu\n", argv[1], (unsigned long)GetLastError());
    return 1;
  }

  init_fn guest_init = (init_fn)GetProcAddress(lib, "guest_embed_init");
  attach_fn guest_attach = (attach_fn)GetProcAddress(lib, "guest_embed_attach");
  detach_fn guest_detach = (detach_fn)GetProcAddress(lib, "guest_embed_detach");
  view_fn guest_view = (view_fn)GetProcAddress(lib, "guest_embed_view");
  frames_fn guest_frames = (frames_fn)GetProcAddress(lib, "guest_embed_frames");
  has_str_fn guest_has_ime = (has_str_fn)GetProcAddress(lib, "guest_embed_has_ime_text");
  has_str_fn guest_has_submit = (has_str_fn)GetProcAddress(lib, "guest_embed_has_submitted_text");
  has_str_fn guest_has_label = (has_str_fn)GetProcAddress(lib, "guest_embed_has_label");
  frames_fn guest_btn_pressed = (frames_fn)GetProcAddress(lib, "guest_embed_btn_pressed");
  frames_fn guest_btn_clicks = (frames_fn)GetProcAddress(lib, "guest_embed_btn_clicks");
  frames_fn guest_btn_cx = (frames_fn)GetProcAddress(lib, "guest_embed_btn_center_x");
  frames_fn guest_btn_cy = (frames_fn)GetProcAddress(lib, "guest_embed_btn_center_y");
  focus_fn guest_focus = (focus_fn)GetProcAddress(lib, "guest_embed_focus");
  poke_fn guest_poke = (poke_fn)GetProcAddress(lib, "guest_embed_poke");
  frames_fn guest_composed = (frames_fn)GetProcAddress(lib, "guest_embed_composed");
  typedef int (*env_match_fn)(const char *name, const char *expected);
  env_match_fn guest_env_matches = (env_match_fn)GetProcAddress(lib, "guest_embed_env_matches");
  if (!guest_init || !guest_attach || !guest_detach || !guest_view || !guest_frames || !guest_has_ime || !guest_has_submit || !guest_has_label || !guest_btn_pressed || !guest_btn_clicks || !guest_btn_cx || !guest_btn_cy || !guest_focus || !guest_poke || !guest_composed || !guest_env_matches) {
    fprintf(stderr, "FAIL: missing guest_embed_* exports\n");
    return 1;
  }

  if (guest_init() != 1) {
    fprintf(stderr, "FAIL: guest_embed_init failed\n");
    return 1;
  }

  WNDCLASSEXW wc = {sizeof wc};
  wc.lpfnWndProc = host_wndproc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"InvarEmbedHostTestWin";
  RegisterClassExW(&wc);

  HWND winA = CreateWindowExW(0, wc.lpszClassName, L"Host A", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              80, 80, 320, 520, NULL, NULL, wc.hInstance, NULL);
  HWND winB = CreateWindowExW(0, wc.lpszClassName, L"Host B", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                              440, 80, 320, 520, NULL, NULL, wc.hInstance, NULL);
  if (!winA || !winB) {
    fprintf(stderr, "FAIL: CreateWindowExW host windows failed\n");
    return 1;
  }

  int widA = guest_attach((void *)winA, "WinSidebar-A", 0);
  int widB = guest_attach((void *)winB, "WinSidebar-B", 0);
  if (widA <= 0 || widB <= 0 || widA == widB) {
    fprintf(stderr, "FAIL: attach wids A=%d B=%d\n", widA, widB);
    return 1;
  }

  pump_ms(300);
  int fA = guest_frames(widA);
  int fB = guest_frames(widB);
  if (fA <= 0 || fB <= 0) {
    fprintf(stderr, "FAIL: frames not rendered (fA=%d, fB=%d)\n", fA, fB);
    return 1;
  }

  // Click TextField in Surface A (~x=150, y=95) and send Chinese Unicode WM_CHAR + VK_RETURN.
  HWND childA = (HWND)guest_view(widA);
  LPARAM lpClick = MAKELPARAM(150, 95);
  SendMessageW(childA, WM_LBUTTONDOWN, MK_LBUTTON, lpClick);
  SendMessageW(childA, WM_LBUTTONUP, 0, lpClick);
  pump_ms(60);
  const WCHAR text[] = L"\u4f60\u597dInvar";
  for (int i = 0; text[i]; i++) {
    SendMessageW(childA, WM_CHAR, (WPARAM)text[i], 0);
  }
  pump_ms(80);
  int imeOk = guest_has_ime(widA, "\xe4\xbd\xa0\xe5\xa5\xbdInvar");
  SendMessageW(childA, WM_KEYDOWN, VK_RETURN, 0);
  SendMessageW(childA, WM_KEYUP, VK_RETURN, 0);
  pump_ms(80);
  int submitOk = guest_has_submit(widA, "\xe4\xbd\xa0\xe5\xa5\xbdInvar");

  // Detach Surface A and verify Surface B keeps rendering after resize!
  guest_detach(widA);
  int fB_before = guest_frames(widB);
  HWND childB = (HWND)guest_view(widB);
  SetWindowPos(childB, NULL, 0, 0, 340, 520, SWP_NOMOVE | SWP_NOZORDER);
  pump_ms(200);
  int fB_after = pump_until_frame(guest_frames, widB, fB_before, 1500);
  if (fB_after <= fB_before) {
    fprintf(stderr, "FAIL: Surface B stopped rendering after detach A (%d -> %d)\n", fB_before, fB_after);
    return 1;
  }

  // Gate 6: WM_DPICHANGED_AFTERPARENT (0x02E3) redraws Surface B, real Win32
  // SetCapture(winB) capture transfer cancels a held button press cleanly (0 stuck
  // pressed state, 0 bogus click), and L-down + M-down + L-up retains capture for M!
  int fB_pre_dpi = guest_frames(widB);
  SendMessageW(childB, 0x02E3, 0, 0);
  DWORD dpi_t0 = GetTickCount();
  int fB_post_dpi = pump_until_frame(guest_frames, widB, fB_pre_dpi, 1500);
  printf("Gate 6 WM_DPICHANGED_AFTERPARENT redrew Surface B after %lu ms\n", (unsigned long)(GetTickCount() - dpi_t0));
  if (fB_post_dpi <= fB_pre_dpi) {
    fprintf(stderr, "FAIL: Gate 6 WM_DPICHANGED_AFTERPARENT did not redraw Surface B (%d -> %d)\n",
            fB_pre_dpi, fB_post_dpi);
    return 1;
  }
  // Press down on CaptureBtn using its actual placed layout center scaled by childB DPI.
  int btn_cx = guest_btn_cx(widB);
  int btn_cy = guest_btn_cy(widB);
  if (btn_cx <= 0 || btn_cy <= 0) {
    fprintf(stderr, "FAIL: Gate 6 CaptureBtn has empty layout rect on wid=%d (cx=%d cy=%d)\n", widB, btn_cx, btn_cy);
    return 1;
  }
  UINT dpiB = GetDpiForWindow(childB);
  double scaleB = dpiB > 0 ? (double)dpiB / 96.0 : 1.0;
  int btn_px = (int)(btn_cx * scaleB + 0.5);
  int btn_py = (int)(btn_cy * scaleB + 0.5);
  LPARAM lpBtn = MAKELPARAM(btn_px, btn_py);
  SendMessageW(childB, WM_LBUTTONDOWN, MK_LBUTTON, lpBtn);
  pump_ms(60);
  if (guest_btn_pressed(widB) != 1) {
    fprintf(stderr,
            "FAIL: Gate 6 CaptureBtn not pressed after WM_LBUTTONDOWN (wid=%d dip=(%d,%d) px=(%d,%d) dpi=%u pressed=%d clicks=%d)\n",
            widB, btn_cx, btn_cy, btn_px, btn_py, dpiB, guest_btn_pressed(widB), guest_btn_clicks(widB));
    return 1;
  }
  // Steal capture via real Win32 SetCapture(winB) -> triggers real WM_CAPTURECHANGED on childB.
  SetCapture(winB);
  ReleaseCapture();
  pump_ms(60);
  if (guest_btn_pressed(widB) != 0 || guest_btn_clicks(widB) != 0) {
    fprintf(stderr, "FAIL: Gate 6 capture transfer did not cancel press cleanly (pressed=%d clicks=%d)\n",
            guest_btn_pressed(widB), guest_btn_clicks(widB));
    return 1;
  }
  // Dual-button capture order: L-down -> M-down -> L-up must keep capture on childB until M-up.
  SendMessageW(childB, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(40, 40));
  SendMessageW(childB, WM_MBUTTONDOWN, MK_LBUTTON | MK_MBUTTON, MAKELPARAM(40, 40));
  SendMessageW(childB, WM_LBUTTONUP, MK_MBUTTON, MAKELPARAM(40, 40));
  if (GetCapture() != childB) {
    fprintf(stderr, "FAIL: Gate 6 L-up released capture while middle button was still held\n");
    return 1;
  }
  SendMessageW(childB, WM_MBUTTONUP, 0, MAKELPARAM(40, 40));
  if (GetCapture() == childB) {
    fprintf(stderr, "FAIL: Gate 6 M-up did not release capture after both buttons released\n");
    return 1;
  }

  // Gate 7: keys that come before the frame a surface's input method waits for (host.m's Gate 4d). A surface in a
  // host window not shown yet is given the focus from outside its frames, the window is shown, and two keys are sent
  // with no message pumped between: both MUST reach the field (the frame owed is drawn before the key is handled).
  // The same with the window already shown. Then what the surface shows is changed from outside with nothing of the
  // keyboard's in it: the keys that follow MUST draw no frame of their own.
  {
    HWND winC = CreateWindowExW(0, wc.lpszClassName, L"Host C", WS_OVERLAPPEDWINDOW, 800, 80, 320, 520, NULL, NULL,
                                wc.hInstance, NULL);
    int widC = winC ? guest_attach((void *)winC, "WinEarly", 0) : -1;
    HWND childC = widC > 0 ? (HWND)guest_view(widC) : NULL;
    if (!childC) {
      fprintf(stderr, "FAIL: Gate 7 attach into a hidden host window failed (wid=%d)\n", widC);
      return 1;
    }
    pump_ms(60);
    guest_focus(widC, 1);
    ShowWindow(winC, SW_SHOWNOACTIVATE);
    type_keys(childC, "ab");
    pump_ms(200);
    if (!guest_has_ime(widC, "ab")) {
      fprintf(stderr, "FAIL: Gate 7 keys typed as the window was shown, before its first frame, did not all reach the field (want \"ab\")\n");
      return 1;
    }
    guest_focus(widC, 0);
    pump_ms(200);
    guest_focus(widC, 1);
    type_keys(childC, "cd");
    pump_ms(200);
    if (!guest_has_ime(widC, "abcd")) {
      fprintf(stderr, "FAIL: Gate 7 keys typed right after the field was given the focus from outside did not all reach it (want \"abcd\")\n");
      return 1;
    }
    pump_ms(300);
    guest_poke(widC);
    int owedAt = guest_frames(widC);
    type_keys(childC, "ef");
    int drawnByKeys = guest_frames(widC) - owedAt;
    pump_ms(200);
    if (drawnByKeys != 0 || !guest_has_ime(widC, "abcdef")) {
      fprintf(stderr, "FAIL: Gate 7 keys with nothing of the input method owed drew %d frame(s) of their own (want 0, and \"abcdef\" typed)\n",
              drawnByKeys);
      return 1;
    }
    guest_detach(widC);
    DestroyWindow(winC);
    pump_ms(60);
  }

  // 50 attach/detach cycles (including real NULL parent -> SetParent -> ShowWindow path).
  for (int i = 0; i < 50; i++) {
    int use_null = (i % 2 == 1);
    int w = guest_attach(use_null ? NULL : (void *)winA, "Cycle", i % 2);
    if (w <= 0) {
      fprintf(stderr, "FAIL: cycle %d attach failed\n", i);
      return 1;
    }
    if (use_null) {
      HWND ch = (HWND)guest_view(w);
      if (!ch) {
        fprintf(stderr, "FAIL: cycle %d null child hwnd\n", i);
        return 1;
      }
      SetParent(ch, winA);
      ShowWindow(ch, SW_SHOW);
    }
    if (i % 10 == 0) pump_ms(20);
    guest_detach(w);
  }

  // Gate 5b: Host destroys parent HWND BEFORE calling guest_detach; re-attaching
  // into the recycled wid slot must build a fresh working Pion window tree and
  // NEVER post WM_QUIT!
  HWND winTemp = CreateWindowExW(0, wc.lpszClassName, L"Host Temp", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
                                 200, 200, 300, 420, NULL, NULL, wc.hInstance, NULL);
  int widTemp = guest_attach((void *)winTemp, "HostDestroyed", 0);
  if (widTemp <= 0) {
    fprintf(stderr, "FAIL: Gate 5b temp attach failed\n");
    return 1;
  }
  pump_ms(80);
  DestroyWindow(winTemp);
  pump_ms(80);
  int widReused = guest_attach((void *)winA, "ReusedAfterHostDestroy", 0);
  if (widReused <= 0 || widReused != widTemp) {
    fprintf(stderr, "FAIL: Gate 5b expected slot reuse widReused=%d == widTemp=%d\n", widReused, widTemp);
    return 1;
  }
  pump_ms(200);
  int fReused = guest_frames(widReused);
  int reusedLabelOk = guest_has_label(widReused, "ReusedAfterHostDestroy");
  guest_detach(widReused);
  if (fReused <= 0 || !reusedLabelOk) {
    fprintf(stderr, "FAIL: Gate 5b reused slot did not build fresh tree (frames=%d labelOk=%d)\n",
            fReused, reusedLabelOk);
    return 1;
  }

  // Gate 8: real-desktop regression for opaque fallback (clear_bg=2) -> runtime switch back to DComp composed.
  // Parent window paints solid red RGB(255,0,0). Start with MBUI_NO_DCOMP=1 so the surface draws an opaque light
  // (#edeae5) frame on its dedicated HTTRANSPARENT child HWND (own_hwnd), verify hit-testing stays on target_hwnd,
  // clear MBUI_NO_DCOMP so backoff switches back to DComp composed with a dark (#29251e) rounded card (radius=18),
  // verify own_hwnd is destroyed, hit-testing still hits target_hwnd, and real desktop pixels on the rounded corner
  // blend with the red parent (partial > 0) instead of a frozen stale opaque redirection surface.
  {
    WNDCLASSEXW rwc = {sizeof rwc};
    rwc.lpfnWndProc = red_host_wndproc;
    rwc.hInstance = GetModuleHandleW(NULL);
    rwc.lpszClassName = L"InvarRedOpaqueFallbackParent";
    RegisterClassExW(&rwc);

    HWND winRed = CreateWindowExW(WS_EX_TOPMOST, rwc.lpszClassName, L"RedFallbackHost",
                                  WS_POPUP | WS_VISIBLE, 120, 120, 220, 220,
                                  NULL, NULL, rwc.hInstance, NULL);
    if (!winRed) {
      fprintf(stderr, "FAIL: Gate 8 CreateWindowExW red parent failed\n");
      return 1;
    }
    ShowWindow(winRed, SW_SHOW);
    UpdateWindow(winRed);
    pump_ms(60);

    SetEnvironmentVariableW(L"MBUI_NO_DCOMP", L"1");
    int widOpt = guest_attach((void *)winRed, "OpaqueFallbackCard", 2);
    HWND childOpt = widOpt > 0 ? (HWND)guest_view(widOpt) : NULL;
    if (widOpt <= 0 || !childOpt) {
      SetEnvironmentVariableW(L"MBUI_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 attach clear_bg=2 under MBUI_NO_DCOMP=1 failed (wid=%d)\n", widOpt);
      return 1;
    }
    if (guest_composed(widOpt) != 0) {
      SetEnvironmentVariableW(L"MBUI_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 expected composed=0 under MBUI_NO_DCOMP=1, got %d\n", guest_composed(widOpt));
      return 1;
    }
    int fOpaque = pump_until_frame(guest_frames, widOpt, 0, 2000);
    pump_ms(80);
    if (fOpaque <= 0) {
      SetEnvironmentVariableW(L"MBUI_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 no opaque frame drawn (frames=%d)\n", fOpaque);
      return 1;
    }
    HWND ownChild = GetWindow(childOpt, GW_CHILD);
    if (!ownChild) {
      SetEnvironmentVariableW(L"MBUI_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 expected dedicated own_hwnd child during opaque fallback\n");
      return 1;
    }
    POINT hitPt = {110, 110};
    ClientToScreen(childOpt, &hitPt);
    HWND hitOpaque = WindowFromPoint(hitPt);
    if (hitOpaque != childOpt) {
      SetEnvironmentVariableW(L"MBUI_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 mouse hit during opaque fallback went to %p instead of target_hwnd %p (own=%p)\n",
              (void *)hitOpaque, (void *)childOpt, (void *)ownChild);
      return 1;
    }
    if (!guest_has_label(widOpt, "OpaqueFallbackCard")) {
      SetEnvironmentVariableW(L"MBUI_NO_DCOMP", NULL);
      fprintf(stderr, "FAIL: Gate 8 label check failed during opaque fallback\n");
      return 1;
    }

    // Verify win_life.h app_env / mb_host_env dynamic buffer handles >=520-char (2048-char) values
    // set via SetEnvironmentVariableW across the EXE/DLL boundary and clears cleanly.
    {
      WCHAR longW[2049];
      char longA[2049];
      for (int i = 0; i < 2048; i++) {
        char c = (char)('a' + (i % 26));
        longW[i] = (WCHAR)c;
        longA[i] = c;
      }
      longW[2048] = 0;
      longA[2048] = 0;
      SetEnvironmentVariableW(L"INVAR_LONG_ENV_TEST", longW);
      int longOk = guest_env_matches("INVAR_LONG_ENV_TEST", longA);
      SetEnvironmentVariableW(L"INVAR_LONG_ENV_TEST", NULL);
      int clearedOk = guest_env_matches("INVAR_LONG_ENV_TEST", "");
      if (!longOk || !clearedOk) {
        SetEnvironmentVariableW(L"MBUI_NO_DCOMP", NULL);
        fprintf(stderr, "FAIL: Gate 8 long env (2048 chars) check failed (longOk=%d clearedOk=%d)\n", longOk, clearedOk);
        return 1;
      }
    }

    // Clear MBUI_NO_DCOMP and wait for backoff recovery back to DirectComposition composed mode AND
    // destruction of own_hwnd (which happens only after the first composed frame Presents and commits).
    int fBeforeClear = guest_frames(widOpt);
    SetEnvironmentVariableW(L"MBUI_NO_DCOMP", NULL);
    DWORD waitUntil = GetTickCount() + 4000;
    while ((LONG)(waitUntil - GetTickCount()) > 0 && !g_quit_seen) {
      pump_ms(20);
      if (guest_composed(widOpt) == 1 && GetWindow(childOpt, GW_CHILD) == NULL) break;
    }
    if (guest_composed(widOpt) != 1) {
      WCHAR envBuf[32] = {0};
      DWORD envLen = GetEnvironmentVariableW(L"MBUI_NO_DCOMP", envBuf, 32);
      fprintf(stderr,
              "FAIL: Gate 8 did not recover to composed=1 after clearing MBUI_NO_DCOMP (fBefore=%d fNow=%d ownChild=%p envLen=%lu)\n",
              fBeforeClear, guest_frames(widOpt), (void *)GetWindow(childOpt, GW_CHILD), (unsigned long)envLen);
      return 1;
    }
    if (GetWindow(childOpt, GW_CHILD) != NULL) {
      fprintf(stderr, "FAIL: Gate 8 own_hwnd was not destroyed after composed recovery\n");
      return 1;
    }
    pump_ms(120);
    int fAfterSwitch = guest_frames(widOpt);
    if (fAfterSwitch <= fBeforeClear) {
      fprintf(stderr, "FAIL: Gate 8 no composed frame drawn after recovery (%d -> %d)\n", fBeforeClear, fAfterSwitch);
      return 1;
    }
    HWND hitComposed = WindowFromPoint(hitPt);
    if (hitComposed != childOpt) {
      fprintf(stderr, "FAIL: Gate 8 mouse hit after composed switch went to %p instead of target_hwnd %p\n",
              (void *)hitComposed, (void *)childOpt);
      return 1;
    }

    // Capture real desktop pixels over the top-left 48x48 of childOpt via GetDC(NULL) + BitBlt.
    POINT tl = {0, 0};
    ClientToScreen(childOpt, &tl);
    const int capW = 48, capH = 48;
    HDC screenDC = GetDC(NULL);
    HDC memDC = CreateCompatibleDC(screenDC);
    BITMAPINFO bmi;
    ZeroMemory(&bmi, sizeof bmi);
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = capW;
    bmi.bmiHeader.biHeight = -capH;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    unsigned char *bits = NULL;
    HBITMAP dib = CreateDIBSection(memDC, &bmi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    HGDIOBJ oldBmp = SelectObject(memDC, dib);
    BitBlt(memDC, 0, 0, capW, capH, screenDC, tl.x, tl.y, SRCCOPY);
    SelectObject(memDC, oldBmp);
    DeleteDC(memDC);
    ReleaseDC(NULL, screenDC);
    if (!bits) {
      DeleteObject(dib);
      fprintf(stderr, "FAIL: Gate 8 CreateDIBSection failed\n");
      return 1;
    }

    // Inspect corner (1,1), interior (40,40), and 20x20 rounded corner arc for red-blended partial pixels.
    int c1_idx = (1 * capW + 1) * 4;
    int c1_r = bits[c1_idx + 2], c1_g = bits[c1_idx + 1], c1_b = bits[c1_idx + 0];
    int in_idx = (40 * capW + 40) * 4;
    int in_r = bits[in_idx + 2], in_g = bits[in_idx + 1], in_b = bits[in_idx + 0];
    int partial = 0;
    for (int y = 0; y < 20; y++) {
      for (int x = 0; x < 20; x++) {
        int idx = (y * capW + x) * 4;
        int r = bits[idx + 2], g = bits[idx + 1], b = bits[idx + 0];
        if (r > 55 && r < 240 && (r - b) >= 30 && g <= 50) partial++;
      }
    }
    DeleteObject(dib);
    printf("Gate 8 opaque->composed desktop readback: corner=(%d,%d,%d) interior=(%d,%d,%d) partial=%d\n",
           c1_r, c1_g, c1_b, in_r, in_g, in_b, partial);
    if (c1_r < 230 || c1_g > 25 || c1_b > 25 || partial <= 0 || in_r > 65 || in_g > 60 || in_b > 55) {
      fprintf(stderr,
              "FAIL: Gate 8 rounded corner did not blend with red parent (corner=(%d,%d,%d) interior=(%d,%d,%d) partial=%d)\n",
              c1_r, c1_g, c1_b, in_r, in_g, in_b, partial);
      return 1;
    }
    guest_detach(widOpt);
    DestroyWindow(winRed);
    pump_ms(60);
  }

  guest_detach(widB);
  DestroyWindow(winA);
  DestroyWindow(winB);
  pump_ms(60);
  if (g_quit_seen) {
    fprintf(stderr, "FAIL: Gate 5 — embedded host saw unexpected WM_QUIT!\n");
    return 1;
  }

  printf("{\"ok\":true,\"platform\":\"windows\",\"widA\":%d,\"widB\":%d,\"framesA\":%d,\"framesBInitial\":%d,\"framesBAfterDetachA\":%d,\"framesReusedAfterHostDestroy\":%d,\"imeChineseOk\":%s,\"submitOnReturnOk\":%s,\"cycles50\":true,\"noWmQuit\":true}\n",
         widA, widB, fA, fB_before, fB_after, fReused, imeOk ? "true" : "false", submitOk ? "true" : "false");
  fflush(stdout);
  return (imeOk && submitOk) ? 0 : 1;
}
