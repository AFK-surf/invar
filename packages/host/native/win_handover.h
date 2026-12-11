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

#endif
