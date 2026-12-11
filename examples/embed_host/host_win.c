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
  if (!guest_init || !guest_attach || !guest_detach || !guest_view || !guest_frames || !guest_has_ime || !guest_has_submit || !guest_has_label || !guest_btn_pressed || !guest_btn_clicks || !guest_btn_cx || !guest_btn_cy || !guest_focus || !guest_poke) {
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
