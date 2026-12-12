// What a desktop host does with an event of a window of the run that has closed (macOS mac_app.m view_wid, Linux
// linux_app.c win_in; Windows drops what comes to a window being closed in its window procedure, win_closing.h
// mb_win_closing_drops): pure, no system's headers (tested in hotkey_and_single_instance_test.c).
//
// An event that comes after its window closed (a key's release, the pointer's, a focus change as the window goes, an
// input method's last word, a paste read back, an edit menu's action, a frame of its display link, a drag over it) is
// dropped: handed to no window, never to the first nor to a window opened since under the same number (both hosts take
// the least number free). So the window an event is of is known by what it is, never by its number alone: on macOS the
// view it came to, the one its number's slot holds now (view_wid); on Linux the key its handler was given, its number
// and which opening of its slot it is (mb_win_key). Each host has one gate every way in goes through before anything
// reaches the app (MB_VIEW_IN / MB_WITH_SELF_WID, win_in / win_of_key). No static check holds a new way in to it: the
// hosts' tests hold the gate's answer, review the rest.
//
// What it would have changed of the app's held state goes with the window: the keys and modifiers the app holds are
// each window's own (ui's modifiers_said and key catchers, kept per window), a window's physical keys are counted in
// its own slot (mb_host_non_mod_keys_held sums the open ones; a key pressed in a closed view is counted in no window's,
// its own release letting it go), and the modifiers the app reads (mb_host_mods_held) are the system's, read when
// asked. The window the person comes back to is told the modifiers held then as it takes the focus, as before.
#ifndef MB_LATE_EVENT_H
#define MB_LATE_EVENT_H

// The window an event is handed to the app as: `wid` (0 the first), or -1, dropped, where it is a window beside the
// first that is not open (`open`: the host's slot of it is there), or none at all (`wid` < 0).
static inline int mb_event_window(int wid, int open) {
  if (wid < 0) return -1;
  return wid > 0 && !open ? -1 : wid;
}

// A window's key (Linux: every handler of its widgets and every callback for it is given it as its data): its number
// (below 32) and which opening of its slot it is, `gen` (26 bits: a slot opened 67 million times before one comes
// round again). A key names the window it was made for, never another opened after it in the same slot.
#define MB_WIN_KEY_WID_BITS 5
#define MB_WIN_KEY_GEN_MASK 0x3FFFFFFu
static inline int mb_win_key(int wid, unsigned gen) {
  return (int)((gen & MB_WIN_KEY_GEN_MASK) << MB_WIN_KEY_WID_BITS) | (wid & ((1 << MB_WIN_KEY_WID_BITS) - 1));
}
static inline int mb_win_key_wid(int key) { return key & ((1 << MB_WIN_KEY_WID_BITS) - 1); }
static inline unsigned mb_win_key_gen(int key) { return ((unsigned)key >> MB_WIN_KEY_WID_BITS) & MB_WIN_KEY_GEN_MASK; }
// The next opening's `gen` from the run's count `next`: never 0 (the first window's, opened once), within the key's
// bits.
static inline unsigned mb_win_gen_next(unsigned *next) {
  unsigned g = *next & MB_WIN_KEY_GEN_MASK;
  if (g == 0) g = 1;
  *next = (g + 1) & MB_WIN_KEY_GEN_MASK;
  return g;
}

// Asynchronous window-close notification (MB_OUTSIDE_WINDOW) vs slot reuse ABA guards:
// - An app-initiated close (op=3) already evicted the window synchronously on the Pion side, so the host must not
//   post a redundant deferred MB_OUTSIDE_WINDOW that could hit a newly reopened window on the same slot.
// - An external/user close keeps its slot un-reusable while its deferred MB_OUTSIDE_WINDOW is still queued, and tags
//   the queued message with a monotonic generation so duplicate or cancelled notifications are dropped.
static inline int mb_win_close_should_tell(int app_closing) { return !app_closing; }
static inline int mb_win_slot_can_open(int slot_live, int slot_close_pending) {
  return !slot_live && !slot_close_pending;
}
static inline int mb_win_close_tell_valid(int wid, unsigned msg_gen, int slot_live, int slot_close_pending,
                                          unsigned slot_close_gen) {
  return wid > 0 && !slot_live && slot_close_pending && slot_close_gen == msg_gen;
}

#endif
