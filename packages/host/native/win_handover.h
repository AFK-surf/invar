// A second launch's handover on Windows (win_life.h life_single): the app started again finds the running one's window
// by its class (`FindWindowW`) and sends it what it was started with (WM_COPYDATA marked MB_HANDED). Every window of
// the run has that class: the first and the windows beside it (window_open_id: a tray panel, a floating panel kept
// hidden between uses). FindWindowW takes the first of them in Z order, hidden or not, so a panel above the first
// window is found as often as the first. So whichever window it reaches takes it for the run (win_app.c wndproc), the
// first window brought back (life_handed); any other WM_COPYDATA is not taken. Tested on its own in
// packages/host/tests/win_handover_test.c.

#ifndef MB_WIN_HANDOVER_H
#define MB_WIN_HANDOVER_H

// WM_COPYDATA's mark of one of this app's own, started again: what it was started with
#define MB_HANDED 0x4D42484E

// (the handover, from WM_COPYDATA's lParam: its data, or NULL for any other)
static const COPYDATASTRUCT *mb_win_handover_of(const COPYDATASTRUCT *cd) {
  return cd && cd->dwData == MB_HANDED ? cd : NULL;
}

// The app's one run is the one that made the mutex `name`; the event `up` is set while its window is there. Whether it
// is: asked holding neither.
static int mb_win_window_up(const WCHAR *up) {
  HANDLE h = OpenEventW(SYNCHRONIZE, FALSE, up);
  int there = h && WaitForSingleObject(h, 0) == WAIT_OBJECT_0;
  if (h) CloseHandle(h);
  return there;
}

// This start becomes the app's one run (1, `*run` and `*window_up` its own from here on), or `hand` handed what it was
// started with to the one that runs (0), or that one had no window for `most_ms` (-1). `hand`: 1 done, 0 no window found.
// A run on its way out (it crashed, it quits) holds the mutex until its process is all gone, which is after its exit
// code can be read. So a start that waits keeps no handle of its own between two looks: holding one, two starts would
// each take the other for the run that is gone, and both wait for its window. Nor is the event of such a run believed
// without a window to go with it.
static int mb_win_single(const WCHAR *name, const WCHAR *up, DWORD most_ms, int (*hand)(void), HANDLE *run,
                         HANDLE *window_up) {
  for (ULONGLONG began = GetTickCount64();; Sleep(20)) {
    HANDLE m = CreateMutexW(NULL, FALSE, name);
    if (!m || GetLastError() != ERROR_ALREADY_EXISTS) {
      *run = m;
      *window_up = CreateEventW(NULL, TRUE, FALSE, up);
      if (*window_up) ResetEvent(*window_up);
      return 1;
    }
    CloseHandle(m);
    int last = GetTickCount64() - began >= most_ms;
    if ((last || mb_win_window_up(up)) && hand()) return 0;
    if (last) return -1;
  }
}

#endif
