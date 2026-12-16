// A second launch's handover on Windows (packages/host/native/win_handover.h), with real windows: the run's first
// window minimized and a panel of the same class kept hidden above it (topmost, as a tray or floating panel is).
// FindWindowW, as the app started again uses it, finds the panel, not the first window; the handover sent there is
// still taken (what the host's window procedure does for every window of the run), and any other WM_COPYDATA is not.

#include <stdio.h>
#include <string.h>
#include <wchar.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "win_handover.h"

static int failed;

static void expect(const char *what, int ok) {
  if (!ok) {
    fprintf(stderr, "FAIL %s\n", what);
    failed = 1;
  }
}

static HWND handed_to;
static WCHAR handed[64];

static LRESULT CALLBACK proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_COPYDATA) {
    const COPYDATASTRUCT *cd = mb_win_handover_of((const COPYDATASTRUCT *)lp);
    if (!cd) return FALSE;
    size_t n = cd->cbData / sizeof(WCHAR);
    if (n >= 64) n = 63;
    memcpy(handed, cd->lpData, n * sizeof(WCHAR));
    handed[n] = 0;
    handed_to = h;
    return TRUE;
  }
  return DefWindowProcW(h, msg, wp, lp);
}

static LRESULT send_data(HWND to, ULONG_PTR mark, const WCHAR *s) {
  COPYDATASTRUCT cd = {mark, (DWORD)(wcslen(s) * sizeof(WCHAR)), (void *)s};
  DWORD_PTR r = 0;
  if (!SendMessageTimeoutW(to, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 5000, &r)) return -1;
  return (LRESULT)r;
}

int main(void) {
  // (a class of this test's own, so no other program's window is found)
  WCHAR cls[64];
  _snwprintf(cls, 64, L"invar handover test %lu", GetCurrentProcessId());
  cls[63] = 0;
  WNDCLASSEXW wc = {sizeof wc};
  wc.lpfnWndProc = proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = cls;
  expect("the class registered", RegisterClassExW(&wc) != 0);
  HWND first = CreateWindowExW(0, cls, L"first", WS_OVERLAPPEDWINDOW, 0, 0, 320, 240, NULL, NULL, wc.hInstance, NULL);
  expect("the first window made", first != NULL);
  ShowWindow(first, SW_SHOWMINNOACTIVE);
  HWND panel = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls, L"", WS_POPUP, 0, 0, 200,
                               120, NULL, NULL, wc.hInstance, NULL);
  expect("the panel made, never shown", panel != NULL && !IsWindowVisible(panel));

  HWND found = FindWindowW(cls, NULL);
  expect("FindWindowW finds the hidden panel above the first window", found == panel);

  LRESULT r = send_data(found, MB_HANDED, L"myapp://home");
  expect("the handover is taken where it arrives", r == TRUE);
  expect("its link read whole", wcscmp(handed, L"myapp://home") == 0);
  expect("by the window it reached", handed_to == panel);

  handed_to = NULL;
  r = send_data(found, 1, L"other");
  expect("another program's WM_COPYDATA is not taken", r == FALSE && handed_to == NULL);
  expect("no data is not the handover", mb_win_handover_of(NULL) == NULL);

  DestroyWindow(panel);
  DestroyWindow(first);
  if (failed) return 1;
  printf("win_handover_test: ok\n");
  return 0;
}
