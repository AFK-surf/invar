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

// How WM_MB_DRAG hands a pointer-initiated window drag to `target`:
// - standalone (not embedded, or target == source): WM_NCLBUTTONDOWN / HTCAPTION on our own WndProc.
// - embedded child handing off to an external top-level host HWND (target != source): WM_SYSCOMMAND /
//   (SC_MOVE | HTCAPTION) (0xF012 / SC_DRAGMOVE), so host windows that defer WM_NCLBUTTONDOWN(HTCAPTION)
//   until their own HWND receives WM_NCMOUSEMOVE/WM_MOUSEMOVE (e.g. Chromium HWNDMessageHandler) enter
//   DefWindowProc's native drag loop immediately instead of stalling while the cursor moves over the child HWND.
// The embedded handoff itself waits on the captured child until the pointer moves by at least 1 px in the same
// screen coordinate space as the WM_LBUTTONDOWN press (`mb_win_embed_drag_should_defer` / `mb_win_embed_drag_moved`),
// so click-and-hold, single-click focus, and double-click maximize never enter Windows' modal drag loop or briefly
// pause host page rendering. Queued WM_MB_DRAG messages are tagged with a per-press generation and validated against
// current capture ownership (`mb_win_drag_should_dispatch`), so a capture transfer or release between PostMessageW
// and dispatch cancels the handoff instead of releasing another window's capture.
enum {
  MB_WIN_DRAG_IDLE = 0,
  MB_WIN_DRAG_PENDING = 1,
  MB_WIN_DRAG_QUEUED = 2,
};

typedef struct MbWinDragMsg {
  UINT msg;
  WPARAM wp;
} MbWinDragMsg;

static inline MbWinDragMsg mb_win_drag_handoff(int embed_mode, int same_window) {
  if (embed_mode && !same_window) {
    MbWinDragMsg r = {WM_SYSCOMMAND, (WPARAM)(SC_MOVE | HTCAPTION)};
    return r;
  }
  {
    MbWinDragMsg r = {WM_NCLBUTTONDOWN, (WPARAM)HTCAPTION};
    return r;
  }
}

static inline int mb_win_embed_drag_should_defer(int embed_mode, int same_window) {
  return embed_mode && !same_window;
}

static inline int mb_win_embed_drag_moved(int drag_state, int lbutton_down, int start_x, int start_y, int cur_x,
                                          int cur_y) {
  return drag_state == MB_WIN_DRAG_PENDING && lbutton_down && (cur_x != start_x || cur_y != start_y);
}

static inline int mb_win_drag_should_dispatch(int drag_state, unsigned int cur_gen, unsigned int msg_gen,
                                              int lbutton_down, int owns_capture, int primary_held) {
  return drag_state == MB_WIN_DRAG_QUEUED && cur_gen == msg_gen && lbutton_down && owns_capture && primary_held;
}

static inline int mb_win_drag_target_still_valid(int child_window_valid, int slot_live, int target_window_valid,
                                                 int same_root) {
  return child_window_valid && slot_live && target_window_valid && same_root;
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

// (1 when WM_GETOBJECT should be answered by UIA for this window slot: any live,
// non-overlay, non-closing window slot, including non-embedded secondary windows.)
static inline int mb_win_allow_uia_getobject(int win_active, int has_ws, int is_overlay, int closing) {
  return win_active >= 0 && has_ws && !is_overlay && !closing;
}

// (1 when WM_SYSCOMMAND is a bare Alt/F10 menu-bar activation with no menu attached:
// suppressing it prevents DefWindowProcW from entering a modal menu loop / WM_ENTERMENULOOP
// and stealing focus while leaving Alt+Space (lp == ' '), Alt+F4 (SC_CLOSE), and windows
// with a real HMENU untouched.)
static inline int mb_win_suppress_bare_keymenu(WPARAM sc, LPARAM lp, int has_menu) {
  return (sc & 0xFFF0) == SC_KEYMENU && lp == 0 && !has_menu;
}

#endif
