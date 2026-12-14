// The window minimized, maximized or restored by the app's own buttons or its top row's double click, as the title
// bar's would be (win_app.c mb_host_window_act, mb_host_window_drag, the maximize button let go): a WM_SYSCOMMAND posted
// to it, which DefWindowProc carries out as it does the system's own buttons, with the system's minimize and maximize
// transitions; ShowWindow only where the window has no such button to stand in for. And a top-level window's discrete
// change of size (maximized, restored, snapped, sized by the app) drawn at once, in its WM_SIZE, as a size dragged by
// its border is: the compositor's transition then starts from the frame at the new size, not the old one stretched and
// the new one faded in a beat later. Tested on its own in packages/host/tests/win_put_away_test.c.

#ifndef MB_WIN_WINDOW_ACT_H
#define MB_WIN_WINDOW_ACT_H

#include <windows.h>

// (hostapi::window_act's what: 1 minimized, 2 maximized or back as it was; the system command for it, 0 for none)
static inline WPARAM mb_win_act_syscommand(int what, int zoomed) {
  if (what == 1) return SC_MINIMIZE;
  if (what == 2) return zoomed ? SC_RESTORE : SC_MAXIMIZE;
  return 0;
}

// (whether the command goes through WM_SYSCOMMAND for a window of this style: a top-level one with the button the
// system's own would be; a child (an embedded one), or a popup with no such button, is shown as asked by ShowWindow)
static inline int mb_win_act_by_syscommand(WPARAM sc, LONG_PTR style) {
  // (the boxes' bits are WS_GROUP's and WS_TABSTOP's without WS_SYSMENU: a window with no system menu has neither)
  if ((style & WS_CHILD) || !(style & WS_SYSMENU)) return 0;
  switch (sc & 0xFFF0) {
    case SC_MINIMIZE: return (style & WS_MINIMIZEBOX) != 0;
    case SC_MAXIMIZE: return (style & WS_MAXIMIZEBOX) != 0;
    case SC_RESTORE: return (style & (WS_MAXIMIZEBOX | WS_MINIMIZEBOX)) != 0;
    default: return 0;
  }
}

// (the ShowWindow the same command is where it does not go through WM_SYSCOMMAND)
static inline int mb_win_act_show_cmd(WPARAM sc) {
  switch (sc & 0xFFF0) {
    case SC_MINIMIZE: return SW_MINIMIZE;
    case SC_MAXIMIZE: return SW_MAXIMIZE;
    case SC_RESTORE: return SW_RESTORE;
    default: return SW_SHOWNA;
  }
}

// What a top-level window's WM_SIZE is drawn at once on (mb_win_size_sync_draws).
typedef struct MbWinSizeSync {
  int size_kind;      // WM_SIZE's wParam
  int pw, ph;         // its client area now, in pixels (WM_SIZE's lParam)
  int drawn_pw;       // the size its last frame was set at (0, 0 before its first)
  int drawn_ph;
  int trimmed;        // its swap chain taken to 16x16 while it was minimized (win_note_trimmed): drawn whatever its size
  int embedded;       // an embedded child or texture (their own synchronous path, win_embed_sched.h)
  int sizing;         // in the move or size loop (WM_SIZE's own draw there)
  int visible;        // IsWindowVisible
  int suspended;      // the session suspended or locked (win_suspend.h)
  int occluded;       // throttled as covered (win_occlusion.h)
  int render_ready;   // the renderer made (none before the first window's)
  int reentered;      // inside a frame, a tick, or such a draw already
  int closing;
  int held;           // held out of sight (cloaked) till a frame of it is presented: opening, shown again, revealed
} MbWinSizeSync;

// (1 when the change of size is drawn in its WM_SIZE: maximized, or restored (from maximized, snapped, or sized by
// the app) to a size its last frame was not set at, or from minimized where its buffer was trimmed, in a top-level
// window shown and drawn before; never minimized, never while it is being made (not visible, no renderer, no frame
// yet) or held out of sight for the frame that reveals it, never twice for one size)
static inline int mb_win_size_sync_draws(const MbWinSizeSync *s) {
  if (s->size_kind != SIZE_MAXIMIZED && s->size_kind != SIZE_RESTORED) return 0;
  if (s->pw <= 0 || s->ph <= 0) return 0;
  if (s->drawn_pw <= 0 || s->drawn_ph <= 0) return 0;  // (none drawn yet: its first frame is its showing's)
  if (s->embedded || s->sizing || s->reentered || s->closing || s->held) return 0;
  if (!s->visible || s->suspended || s->occluded || !s->render_ready) return 0;
  return s->trimmed || s->pw != s->drawn_pw || s->ph != s->drawn_ph;
}

#endif
