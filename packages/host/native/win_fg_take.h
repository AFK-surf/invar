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
// tries once more. Outside that window nothing is sent: the host never takes the foreground on its own.

// How long after the user's act the host may send that input: the app's callback runs within a frame or two of it,
// a panel opened there may draw its first frame (a cold swap chain, shaders) before it is focused, and the app may
// focus a beat later (300 ms in the probe); a key the user presses meanwhile hands the right to the app in front
// anyway. 5 s, not 2: a slow frame before the app's callback delays all of it, 2.5 s measured once (a Windows runner's
// software renderer, a cold first frame: the panel asked after 2 s and was refused). The cost known and taken: the
// user who, waiting, goes to another program within the 5 s may have the app take the foreground back from it, once,
// as what they asked for arrives late.
#define MB_WIN_FG_INTENT_GRACE_MS 5000.0
// How long the caller waits for SendInput, sent from a thread of its own (it has been seen not to return).
#define MB_WIN_FG_NUDGE_WAIT_MS 100

// Whether the user's act noted at `intent_ms` (-1: none since the last one used) is recent enough at `now_ms`.
static inline int mb_win_fg_intent_recent(double now_ms, double intent_ms) {
  return intent_ms >= 0.0 && now_ms >= intent_ms && now_ms - intent_ms <= MB_WIN_FG_INTENT_GRACE_MS;
}

// Records a fresh user foreground-intent timestamp (e.g. global hotkey, tray icon click, or toast notification tap).
static inline double mb_win_fg_note_intent(double now_ms) {
  return now_ms;
}

// Whether to send the input and try again: the plain try failed, the user's act is recent, and no earlier send is
// stuck.
static inline int mb_win_fg_should_nudge(int plain_took, int intent_recent, int nudge_busy) {
  return !plain_took && intent_recent && !nudge_busy;
}

// What a try leaves of the user's act's time: once the window took the foreground (with or without the input) or the
// input was sent at all (taken or refused, as an elevated window in front refuses it), it is used up (-1). One act
// lets the host send the input at most once, and nothing else the app does in the window after it (a message,
// bringing the first window back) borrows it.
static inline double mb_win_fg_intent_after(double intent_ms, int nudge_sent, int took) {
  return (nudge_sent || took) ? -1.0 : intent_ms;
}

// Whether a notification area icon's callback event (Shell_NotifyIcon version 4: LOWORD of its lParam) is the user
// choosing the icon: a click on it (NIN_SELECT) or Space / Enter on it (NIN_KEYSELECT), and its context menu asked for
// (WM_CONTEXTMENU) where the app takes that as a click (`"right": "event"`, `context_is_app`). Hovering and its balloon
// are not, nor the context menu where the host pops `items`: a menu item chosen there needs none, the menu's own
// SetForegroundWindow before TrackPopupMenu having made this process the one in front.
static inline int mb_win_tray_event_is_intent(unsigned event, int context_is_app) {
  return event == 0x0400u /* NIN_SELECT */ || event == 0x0401u /* NIN_KEYSELECT */ ||
         (context_is_app && event == 0x007Bu /* WM_CONTEXTMENU */);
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
