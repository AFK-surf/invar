#ifndef MB_WIN_FG_TAKE_H
#define MB_WIN_FG_TAKE_H

// Taking the foreground on Windows for a window the user just asked for with a global hotkey (win_app.c
// win_take_foreground), as pure decisions shared with hotkey_and_single_instance_test.c.
//
// The foreground lock lets a process set the foreground window only when it is in front already, received the last
// input event, or was handed the right. A RegisterHotKey hotkey (WM_HOTKEY) counts as that input; a double-tap seen by
// the low-level keyboard hook (win_life.h) does not: the keys went to the app in front. Where the plain
// SetForegroundWindow is refused within MB_WIN_FG_HOTKEY_GRACE_MS of a hotkey of either kind, the host sends one
// empty mouse input (no key, no move) so this process is the last to receive input, and tries once more. Outside that
// window nothing is sent: the host never takes the foreground on its own.

// How long after a hotkey fired the host may send that input: the app's callback runs within a frame or two of it,
// a panel opened there may draw its first frame (a cold swap chain, shaders) before it is focused, and the app may
// focus a beat later (300 ms in the probe); a key the user presses meanwhile hands the right to the app in front
// anyway, so a longer window buys nothing.
#define MB_WIN_FG_HOTKEY_GRACE_MS 2000.0
// How long the caller waits for SendInput, sent from a thread of its own (it has been seen not to return).
#define MB_WIN_FG_NUDGE_WAIT_MS 100

// Whether a hotkey fired at `hotkey_ms` (-1: none since the last one used) is recent enough at `now_ms`.
static inline int mb_win_fg_hotkey_recent(double now_ms, double hotkey_ms) {
  return hotkey_ms >= 0.0 && now_ms >= hotkey_ms && now_ms - hotkey_ms <= MB_WIN_FG_HOTKEY_GRACE_MS;
}

// Whether to send the input and try again: the plain try failed, a hotkey is recent, and no earlier send is stuck.
static inline int mb_win_fg_should_nudge(int plain_took, int hotkey_recent, int nudge_busy) {
  return !plain_took && hotkey_recent && !nudge_busy;
}

// What a try leaves of the hotkey's time: once the window took the foreground (with or without the input) or the
// input was sent at all (taken or refused, as an elevated window in front refuses it), it is used up (-1). One hotkey
// lets the host send the input at most once, and nothing else the app does in the window after it (a message, the
// tray, bringing the first window back) borrows it.
static inline double mb_win_fg_hotkey_after(double hotkey_ms, int nudge_sent, int took) {
  return (nudge_sent || took) ? -1.0 : hotkey_ms;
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
