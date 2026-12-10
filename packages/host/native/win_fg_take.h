#ifndef MB_WIN_FG_TAKE_H
#define MB_WIN_FG_TAKE_H

// Taking the foreground on Windows for a window the user just asked for (win_app.c win_take_foreground), as pure
// decisions shared with hotkey_and_single_instance_test.c.
//
// The foreground lock lets a process set the foreground window only when it is in front already, received the last
// input event, or was handed the right. What the user does to ask for one of our windows may not count as our input:
// a double-tap seen by the low-level keyboard hook (win_life.h) went to the app in front; a click on our notification
// area icon went to the shell, which may or may not hand us the right. Where the plain SetForegroundWindow is refused
// within MB_WIN_FG_INTENT_GRACE_MS of such an act of the user's (win_intent_at: the events that note it are listed
// there), the host sends one empty mouse input (no key, no move) so this process is the last to receive input, and
// tries once more. Outside that window nothing is sent: the host never takes the foreground on its own. Within it, as
// often as the app asks (its first window brought back, then its panel focused), unless the user has gone to another
// program since (mb_win_fg_user_left): never taken back from where they went.

// How long after the user's act the host may send that input. The user gone to another program meanwhile is told by
// mb_win_fg_user_left, so this bound is left with one use: the app must not take the foreground on its own long after
// anything was asked. It must outlast what may come between the act and the app's call: the app's callback runs within
// a frame or two of it, but a panel opened there may draw its first frame (a cold swap chain, shaders) first, and a
// slow frame before the callback delays it all: 2.5 s measured once (Windows' software renderer, a cold first frame:
// the app's call came after 2 s and was refused). 5 s.
#define MB_WIN_FG_INTENT_GRACE_MS 5000.0
// How long the caller waits for SendInput, sent from a thread of its own (it has been seen not to return).
#define MB_WIN_FG_NUDGE_WAIT_MS 100

// Whether the user's act noted at `intent_ms` (-1: none, or void: the user gone elsewhere since) is recent enough at
// `now_ms`.
static inline int mb_win_fg_intent_recent(double now_ms, double intent_ms) {
  return intent_ms >= 0.0 && now_ms >= intent_ms && now_ms - intent_ms <= MB_WIN_FG_INTENT_GRACE_MS;
}

// Whether the user has gone to another program since their act: another program's window is in front now (by its
// process, `now_pid`, and thread, `now_tid`: a window's handle may be another's once it is gone) after this program has
// been in front since the act (`been_front`: then any other program's in front is the user's going, the one they acted
// in too: Escape giving the foreground back to it as the panel closed, or a click on it), or, before that, another than
// the one in front as they acted (`act_pid`, `act_tid`: the double tap pressed in it, still in front as the app takes
// its time). None in front now (0, read as the foreground changes hands) and this program's own (`self_pid`) are no
// going. Their act's window then spent: what the app does after it never takes the foreground back from where they
// went.
// Once seen, their going is for good: the caller voids the act (win_intent_at -1), so coming back to the program they
// acted in after it never makes the act good again. This program in front since and none in front now (read as the
// foreground changes hands away from it) is their going too: it had the foreground and has it no more.
static inline int mb_win_fg_user_left(unsigned long self_pid, unsigned long act_pid, unsigned long act_tid,
                                      int been_front, unsigned long now_pid, unsigned long now_tid) {
  if (now_pid == self_pid) return 0;
  if (been_front) return 1;
  if (now_pid == 0) return 0;
  return !(now_pid == act_pid && now_tid == act_tid);
}

// Whether the window in front now is to stand for the one in front as the user acted (the act's noted again): the act
// was noted with the shell's window in front (`act_was_shell`: a click on the notification area icon, its overflow
// flyout the shell's window, in front for a moment and going as the click ends, the foreground falling back to the
// program the user was in), this program not in front since, and the one in front now (`now_pid`) is neither the
// shell's (`shell_pid`, GetShellWindow's process: Explorer's taskbar and flyouts are its) nor this program's, nor none.
// Once noted again so, the rules above hold from it: that program still in front is no going, another is.
static inline int mb_win_fg_act_from_shell(int act_was_shell, int been_front, unsigned long self_pid,
                                           unsigned long shell_pid, unsigned long now_pid) {
  return act_was_shell && !been_front && now_pid != 0 && now_pid != self_pid && now_pid != shell_pid;
}

// Whether to send the input and try again: the plain try failed, the user's act is recent, they have not gone to
// another program since (mb_win_fg_user_left), and no earlier send is stuck. As often as the app tries in the act's
// window: a try spends nothing of it.
static inline int mb_win_fg_should_nudge(int plain_took, int intent_recent, int user_left, int nudge_busy) {
  return !plain_took && intent_recent && !user_left && !nudge_busy;
}

// Whether a notification area icon's callback event (Shell_NotifyIcon version 4: LOWORD of its lParam) is the user
// choosing the icon: a click on it (NIN_SELECT) or Space / Enter on it (NIN_KEYSELECT). Hovering, its balloon, its
// context menu popping up are not; a menu item chosen there needs none, the menu's own SetForegroundWindow before
// TrackPopupMenu having made this process the one in front.
static inline int mb_win_tray_event_is_intent(unsigned event) {
  return event == 0x0400u /* NIN_SELECT */ || event == 0x0401u /* NIN_KEYSELECT */;
}

// The external window to give the foreground back to as a panel hides (win_restore_external_fg): the one in front
// before it, kept only where the panel took the foreground. A panel refused was never active, so no deactivation will
// clear it, and a later hide would yank the foreground to a window the user has long left.
static inline void *mb_win_fg_restore_to(int took, void *before) {
  return took ? before : (void *)0;
}

// Whether the window got the keyboard: it is the foreground window and the keys' focus is in it (itself or a child
// of it, a web view's).
static inline int mb_win_fg_took(int fg_is_window, int focus_in_window) {
  return fg_is_window && focus_in_window;
}

#endif
