// A second launch's handover on Windows (packages/host/native/win_handover.h), with real windows: the run's first
// window minimized and a panel of the same class kept hidden above it (topmost, as a tray or floating panel is).
// FindWindowW, as the app started again uses it, finds the panel, not the first window; the handover sent there is
// still taken (what the host's window procedure does for every window of the run), and any other WM_COPYDATA is not.
// And which start is the app's one run (mb_win_single), its threads for the processes: two that come while a run is on
// its way out, which holds its mutex still and has no window any more.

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

// ---- the one run ----

static WCHAR run_name[80], up_name[80];
static volatile LONG window_there, handed_runs, looked;

static int hand(void) {
  InterlockedIncrement(&looked);
  if (!window_there) return 0;
  InterlockedIncrement(&handed_runs);
  return 1;
}

typedef struct {
  HANDLE thread, run, up;
  int is;
} a_start;

static DWORD WINAPI start_main(LPVOID p) {
  a_start *s = (a_start *)p;
  s->is = mb_win_single(run_name, up_name, 20000, hand, &s->run, &s->up);
  return 0;
}

static int over(a_start *s, DWORD ms) { return WaitForSingleObject(s->thread, ms) == WAIT_OBJECT_0; }

static void one_run(void) {
  _snwprintf(run_name, 80, L"Local\\invar handover test %lu", GetCurrentProcessId());
  _snwprintf(up_name, 80, L"%ls window", run_name);
  HANDLE going = NULL, going_up = NULL;
  expect("the first start is the run", mb_win_single(run_name, up_name, 0, hand, &going, &going_up) == 1);
  expect("no window said yet", going && going_up && !mb_win_window_up(up_name));
  HANDLE none = NULL, none_up = NULL;
  expect("a second one, none to hand to in its time", mb_win_single(run_name, up_name, 60, hand, &none, &none_up) == -1);
  expect("it looked for a window, and holds nothing", looked == 1 && !none && !none_up);

  // on its way out: its window was there, and is not any more
  SetEvent(going_up);
  a_start s[2];
  memset(s, 0, sizeof s);
  for (int i = 0; i < 2; i++) s[i].thread = CreateThread(NULL, 0, start_main, &s[i], 0, NULL);
  for (ULONGLONG began = GetTickCount64();
       InterlockedCompareExchange(&looked, 0, 0) <= 2 && GetTickCount64() - began < 5000;) {
    if (over(&s[0], 0) || over(&s[1], 0)) break;
    Sleep(10);
  }
  int polled = InterlockedCompareExchange(&looked, 0, 0) > 2;
  expect("two starts wait for it", polled && !over(&s[0], 200) && !over(&s[1], 0));
  CloseHandle(going);
  CloseHandle(going_up);
  HANDLE both[2] = {s[0].thread, s[1].thread};
  DWORD first = WaitForMultipleObjects(2, both, FALSE, 10000);
  expect("it gone, one of them goes on", first <= WAIT_OBJECT_0 + 1);
  if (first <= WAIT_OBJECT_0 + 1) {
    a_start *is = &s[first - WAIT_OBJECT_0], *waits = &s[1 - (first - WAIT_OBJECT_0)];
    expect("as the one run", is->is == 1 && is->run && is->up);
    expect("its window not there yet, whatever the last one said", !mb_win_window_up(up_name));
    expect("the other still waits", !over(waits, 200));
    window_there = 1;
    SetEvent(is->up);
    expect("and hands over once its window is there", over(waits, 10000) && waits->is == 0 && handed_runs == 1);
    CloseHandle(is->run);
    CloseHandle(is->up);
  }
  for (int i = 0; i < 2; i++) CloseHandle(s[i].thread);
}

int main(void) {
  one_run();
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
