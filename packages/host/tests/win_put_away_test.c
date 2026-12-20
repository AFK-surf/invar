// The first window closed by its person and put away on Windows (packages/host/native/win_put_away.h): set as it is
// closed, kept as it is minimized by its own put away, let go of as its person restores it from the taskbar; never
// said of a window shown; a window minimized by its person, or hidden by the app, never set. Beside it the window's own
// buttons as the title bar's (packages/host/native/win_window_act.h): the system command each is, whether it goes
// through WM_SYSCOMMAND, and which WM_SIZE draws its new size at once.

#include <stdio.h>

#include "win_put_away.h"
#include "win_window_act.h"

static int failed;

// (a top-level window shown and drawn at 800 x 600, restored to 1200 x 900: drawn at once; each case one thing off)
static MbWinSizeSync sized(void) {
  MbWinSizeSync s = {0};
  s.size_kind = SIZE_RESTORED;
  s.pw = 1200;
  s.ph = 900;
  s.drawn_pw = 800;
  s.drawn_ph = 600;
  s.visible = 1;
  s.render_ready = 1;
  return s;
}

static void expect(const char *what, int got, int want) {
  if (got != want) {
    fprintf(stderr, "FAIL %s: %d, want %d\n", what, got, want);
    failed = 1;
  }
}

int main(void) {
  // (closed where there is no notification area: put away, minimized; its own WM_SIZE minimized keeps it)
  int put_away = 1;
  expect("its own minimizing changes nothing", mb_win_put_away_sized(&put_away, 1, 1), 0);
  expect("put away, minimized", mb_win_put_away_bit(put_away, 0), 4);
  // (a WM_SIZE while it is hidden, a screen's change: it stays put away)
  expect("sized while hidden changes nothing", mb_win_put_away_sized(&put_away, 0, 0), 0);
  expect("still put away", mb_win_put_away_bit(put_away, 0), 4);
  // (restored from the taskbar: out again, told once)
  expect("restored from the taskbar lets it go", mb_win_put_away_sized(&put_away, 0, 1), 1);
  expect("out again", put_away, 0);
  expect("out: no bit", mb_win_put_away_bit(put_away, 1), 0);
  expect("sized again changes nothing", mb_win_put_away_sized(&put_away, 0, 1), 0);
  // (minimized by its person, or hidden by the app: never put away)
  expect("minimized by its person", mb_win_put_away_sized(&put_away, 1, 1), 0);
  expect("minimized by its person: no bit", mb_win_put_away_bit(put_away, 0), 0);
  // (put away and shown again otherwise than brought back: never said of a shown window)
  expect("put away but shown: no bit", mb_win_put_away_bit(1, 1), 0);
  // (the window's buttons: minimize, maximize, and maximize on a maximized window restoring it; others none)
  expect("minimize", (int)mb_win_act_syscommand(1, 0), SC_MINIMIZE);
  expect("minimize, maximized", (int)mb_win_act_syscommand(1, 1), SC_MINIMIZE);
  expect("maximize", (int)mb_win_act_syscommand(2, 0), SC_MAXIMIZE);
  expect("maximize, maximized: restored", (int)mb_win_act_syscommand(2, 1), SC_RESTORE);
  expect("close: no system command", (int)mb_win_act_syscommand(3, 0), 0);
  expect("none", (int)mb_win_act_syscommand(0, 0), 0);
  // (through WM_SYSCOMMAND where the window has the system's button for it; a child or a bare popup by ShowWindow)
  expect("overlapped: minimize", mb_win_act_by_syscommand(SC_MINIMIZE, WS_OVERLAPPEDWINDOW), 1);
  expect("overlapped: maximize", mb_win_act_by_syscommand(SC_MAXIMIZE, WS_OVERLAPPEDWINDOW), 1);
  expect("overlapped: restore", mb_win_act_by_syscommand(SC_RESTORE, WS_OVERLAPPEDWINDOW), 1);
  expect("full screen (no caption, boxes kept): maximize",
         mb_win_act_by_syscommand(SC_MAXIMIZE, WS_OVERLAPPEDWINDOW & ~(WS_CAPTION | WS_THICKFRAME)), 1);
  expect("popup: minimize by ShowWindow", mb_win_act_by_syscommand(SC_MINIMIZE, WS_POPUP), 0);
  expect("popup: maximize by ShowWindow", mb_win_act_by_syscommand(SC_MAXIMIZE, WS_POPUP), 0);
  expect("popup: restore by ShowWindow", mb_win_act_by_syscommand(SC_RESTORE, WS_POPUP), 0);
  expect("no maximize box: maximize by ShowWindow",
         mb_win_act_by_syscommand(SC_MAXIMIZE, WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX), 0);
  expect("no maximize box: minimize still the system's",
         mb_win_act_by_syscommand(SC_MINIMIZE, WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX), 1);
  expect("child: by ShowWindow", mb_win_act_by_syscommand(SC_MAXIMIZE, WS_CHILD | WS_OVERLAPPEDWINDOW), 0);
  expect("no system menu (the bits WS_TABSTOP's): maximize by ShowWindow",
         mb_win_act_by_syscommand(SC_MAXIMIZE, WS_OVERLAPPEDWINDOW & ~WS_SYSMENU), 0);
  expect("no system menu (the bits WS_GROUP's): minimize by ShowWindow",
         mb_win_act_by_syscommand(SC_MINIMIZE, WS_POPUP | WS_GROUP | WS_TABSTOP), 0);
  expect("no system menu: restore by ShowWindow",
         mb_win_act_by_syscommand(SC_RESTORE, WS_POPUP | WS_GROUP | WS_TABSTOP), 0);
  expect("no command", mb_win_act_by_syscommand(0, WS_OVERLAPPEDWINDOW), 0);
  expect("show: minimize", mb_win_act_show_cmd(SC_MINIMIZE), SW_MINIMIZE);
  expect("show: maximize", mb_win_act_show_cmd(SC_MAXIMIZE), SW_MAXIMIZE);
  expect("show: restore", mb_win_act_show_cmd(SC_RESTORE), SW_RESTORE);
  // (WM_MB_DRAG handoff: standalone keeps WM_NCLBUTTONDOWN/HTCAPTION; embedded child -> external host root defers until 1px move and uses WM_SYSCOMMAND/SC_MOVE|HTCAPTION)
  {
    MbWinDragMsg d = mb_win_drag_handoff(0, 1);
    expect("drag standalone same: msg", (int)d.msg, WM_NCLBUTTONDOWN);
    expect("drag standalone same: wp", (int)d.wp, HTCAPTION);
    expect("drag standalone same: no defer", mb_win_embed_drag_should_defer(0, 1), 0);
    d = mb_win_drag_handoff(0, 0);
    expect("drag standalone diff: msg", (int)d.msg, WM_NCLBUTTONDOWN);
    expect("drag standalone diff: wp", (int)d.wp, HTCAPTION);
    expect("drag standalone diff: no defer", mb_win_embed_drag_should_defer(0, 0), 0);
    d = mb_win_drag_handoff(1, 1);
    expect("drag embed same: msg", (int)d.msg, WM_NCLBUTTONDOWN);
    expect("drag embed same: wp", (int)d.wp, HTCAPTION);
    expect("drag embed same: no defer", mb_win_embed_drag_should_defer(1, 1), 0);
    d = mb_win_drag_handoff(1, 0);
    expect("drag embed host root: msg", (int)d.msg, WM_SYSCOMMAND);
    expect("drag embed host root: wp", (int)d.wp, (int)(SC_MOVE | HTCAPTION));
    expect("drag embed host root: defer", mb_win_embed_drag_should_defer(1, 0), 1);
    expect("embed drag moved: idle", mb_win_embed_drag_moved(MB_WIN_DRAG_IDLE, 1, 100, 50, 101, 50), 0);
    expect("embed drag moved: already queued", mb_win_embed_drag_moved(MB_WIN_DRAG_QUEUED, 1, 100, 50, 101, 50), 0);
    expect("embed drag moved: button up", mb_win_embed_drag_moved(MB_WIN_DRAG_PENDING, 0, 100, 50, 101, 50), 0);
    expect("embed drag moved: same point", mb_win_embed_drag_moved(MB_WIN_DRAG_PENDING, 1, 100, 50, 100, 50), 0);
    expect("embed drag moved: dx=1", mb_win_embed_drag_moved(MB_WIN_DRAG_PENDING, 1, 100, 50, 101, 50), 1);
    expect("embed drag moved: dy=-1", mb_win_embed_drag_moved(MB_WIN_DRAG_PENDING, 1, 100, 50, 100, 49), 1);
    expect("embed drag moved: delayed down A vs move B", mb_win_embed_drag_moved(MB_WIN_DRAG_PENDING, 1, 100, 50, 140, 50), 1);
    expect("embed drag moved: negative monitor coords", mb_win_embed_drag_moved(MB_WIN_DRAG_PENDING, 1, -200, -50, -201, -50), 1);
    // (queued WM_MB_DRAG dispatch guard: cancelled by capture transfer/release or generation mismatch)
    expect("drag dispatch: valid queued press", mb_win_drag_should_dispatch(MB_WIN_DRAG_QUEUED, 7, 7, 1, 1, 1), 1);
    expect("drag dispatch: cancelled to idle before dispatch", mb_win_drag_should_dispatch(MB_WIN_DRAG_IDLE, 7, 7, 1, 1, 1), 0);
    expect("drag dispatch: still pending (not queued)", mb_win_drag_should_dispatch(MB_WIN_DRAG_PENDING, 7, 7, 1, 1, 1), 0);
    expect("drag dispatch: stale generation from earlier press", mb_win_drag_should_dispatch(MB_WIN_DRAG_QUEUED, 8, 7, 1, 1, 1), 0);
    expect("drag dispatch: button released before dispatch", mb_win_drag_should_dispatch(MB_WIN_DRAG_QUEUED, 7, 7, 0, 1, 1), 0);
    expect("drag dispatch: capture transferred to sibling before dispatch", mb_win_drag_should_dispatch(MB_WIN_DRAG_QUEUED, 7, 7, 1, 0, 1), 0);
    expect("drag dispatch: primary capture mask cleared", mb_win_drag_should_dispatch(MB_WIN_DRAG_QUEUED, 7, 7, 1, 1, 0), 0);
    // (post-ReleaseCapture revalidation: child destroyed, detached, target gone, or reparented must abort)
    expect("drag post-release: all valid", mb_win_drag_target_still_valid(1, 1, 1, 1), 1);
    expect("drag post-release: child destroyed", mb_win_drag_target_still_valid(0, 1, 1, 1), 0);
    expect("drag post-release: slot detached", mb_win_drag_target_still_valid(1, 0, 1, 1), 0);
    expect("drag post-release: target destroyed", mb_win_drag_target_still_valid(1, 1, 0, 1), 0);
    expect("drag post-release: child reparented to new root", mb_win_drag_target_still_valid(1, 1, 1, 0), 0);
  }
  // (a discrete change of size drawn in its WM_SIZE)
  MbWinSizeSync s = sized();
  expect("restored to a new size: drawn", mb_win_size_sync_draws(&s), 1);
  s = sized();
  s.size_kind = SIZE_MAXIMIZED;
  expect("maximized: drawn", mb_win_size_sync_draws(&s), 1);
  s = sized();
  s.pw = 960;
  s.ph = 1080;
  expect("snapped to half the screen: drawn", mb_win_size_sync_draws(&s), 1);
  s = sized();
  s.ph = 600;
  expect("only its width changed: drawn", mb_win_size_sync_draws(&s), 1);
  s = sized();
  s.pw = 800;
  s.ph = 600;
  expect("the size it was drawn at: not again", mb_win_size_sync_draws(&s), 0);
  s.trimmed = 1;
  expect("same size, its buffer trimmed while minimized: drawn", mb_win_size_sync_draws(&s), 1);
  s = sized();
  s.size_kind = SIZE_MINIMIZED;
  s.pw = 0;
  s.ph = 0;
  expect("minimized: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.size_kind = SIZE_MINIMIZED;
  expect("minimized with a size: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.size_kind = SIZE_MAXSHOW;
  expect("another window maximized: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.size_kind = SIZE_MAXHIDE;
  expect("another window maximized over it: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.visible = 0;
  expect("hidden: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.sizing = 1;
  expect("in the move or size loop: its own draw", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.embedded = 1;
  expect("embedded: its own synchronous path", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.suspended = 1;
  expect("suspended: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.occluded = 1;
  expect("occluded: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.reentered = 1;
  expect("inside a frame or such a draw: not again", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.closing = 1;
  expect("closing: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.held = 1;
  expect("held out of sight for its revealing frame: not drawn", mb_win_size_sync_draws(&s), 0);
  s.trimmed = 1;
  expect("held, trimmed (shown again): not drawn", mb_win_size_sync_draws(&s), 0);
  s.size_kind = SIZE_MAXIMIZED;
  expect("held, maximized: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.pw = 800;
  s.ph = 600;
  s.trimmed = 1;
  expect("restored from minimized, trimmed, not held: drawn", mb_win_size_sync_draws(&s), 1);
  s = sized();
  s.render_ready = 0;
  expect("no renderer yet: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.drawn_pw = 0;
  s.drawn_ph = 0;
  expect("no frame drawn yet (being made): not drawn", mb_win_size_sync_draws(&s), 0);
  s.trimmed = 1;
  expect("no frame drawn yet, trimmed: not drawn", mb_win_size_sync_draws(&s), 0);
  s = sized();
  s.pw = 0;
  expect("no width: not drawn", mb_win_size_sync_draws(&s), 0);
  if (failed) return 1;
  printf("win_put_away_test: ok\n");
  return 0;
}
