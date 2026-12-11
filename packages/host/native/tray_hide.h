// What hiding the first window to the tray icon does (@hostapi.set_hide_to_tray), the same on Windows (win_app.c,
// win_life.h) and Linux (linux_app.c, linux_life.h): pure, no system's headers (packages/host/tests/tray_hide_test.c).
#ifndef MB_TRAY_HIDE_H
#define MB_TRAY_HIDE_H

#include <stddef.h>
#include <string.h>

enum {
  MB_TRAY_HIDE_PLAIN = 0,     // hidden as before (the policy off, or a window not shown yet)
  MB_TRAY_HIDE_TO_TRAY = 1,   // hidden to the tray icon, marked so (tray_hidden): back should the icon go
  MB_TRAY_HIDE_MINIMIZE = 2,  // no tray icon to come back by: minimized instead, never out of reach
};

// The app hides its first window (window_hide) with the policy `enabled`, a tray icon there or not (`can_tray`), the
// window shown or not (`visible`).
static inline int mb_tray_hide_on_hide(int enabled, int can_tray, int visible) {
  if (!enabled) return MB_TRAY_HIDE_PLAIN;
  if (can_tray) return MB_TRAY_HIDE_TO_TRAY;
  return visible ? MB_TRAY_HIDE_MINIMIZE : MB_TRAY_HIDE_PLAIN;
}

// The first window minimized (its button, the system's, window_act(1)): to the tray icon instead (1) or minimized (0).
static inline int mb_tray_minimize_to_tray(int enabled, int can_tray, int first) {
  return enabled && can_tray && first;
}

// The tray icon gone (Explorer restarted and putting it again failed, the desktop's icon watcher gone) while the first
// window is hidden to it and not shown: brought back where it can be reached (1).
static inline int mb_tray_lost_restores(int tray_on, int tray_hidden, int visible) {
  return !tray_on && tray_hidden && !visible;
}

// Whether the icon's own hover tip is held off now: while the app's menu of the icon is up, its native one
// (`menu_tracking`) or a window of the app's shown as the icon's menu (`tray_menu_shown`: role "tray_menu"), the
// system's tip is not shown over it nor kept where it already is (it would cover the menu's items and take their
// clicks); it comes back as the menu goes.
static inline int mb_tray_tip_held(int menu_tracking, int tray_menu_shown) { return menu_tracking || tray_menu_shown; }

// The icon's hover tip words: the app's (`"tooltip"` of its `"role": "tray"` menu, `said`) where given, else its
// name (`name`).
static inline const char *mb_tray_tip_words(const char *said, const char *name) {
  return said && *said ? said : (name ? name : "");
}

// Whether a window of the app's with the role "tray_menu" is shown as the icon's menu now: open, not being closed,
// not hidden by the app (a panel made ahead with visible:false, its window cloaked), visible and not minimized (as
// win_life.h tell_state judges a window seen).
static inline int mb_tray_menu_window_shown(int open, int closing, int hidden_by_app, int visible, int iconic) {
  return open && !closing && !hidden_by_app && visible && !iconic;
}

// How many of UTF-8 `s`'s first `n` bytes are whole characters (`s` longer than `n`): `n` less a character cut at
// its end (back to where the character byte `n` goes on with begins).
static inline size_t mb_utf8_whole(const char *s, size_t n) {
  size_t k = n;
  while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
  return k;
}

// The tip's words put in `out` (`cap` bytes with the ending 0): `in` with each `{app}` the app's name (`name`, as
// item titles have it), cut where `out` is full at a character's end, never in one (a D-Bus string of a character cut
// is refused whole).
static inline void mb_tray_tip_put_words(char *out, size_t cap, const char *in, const char *name) {
  if (!out || !cap) return;
  size_t at = 0;
  out[0] = 0;
  if (!in) return;
  if (!name) name = "";
  while (*in) {
    const char *piece = in;
    size_t len;
    const char *mark = strstr(in, "{app}");
    if (mark == in) {
      piece = name;
      len = strlen(name);
      in += 5;
    } else {
      len = mark ? (size_t)(mark - in) : strlen(in);
      in += len;
    }
    size_t room = cap - 1 - at;
    if (len > room) {
      len = mb_utf8_whole(piece, room);
      memcpy(out + at, piece, len);
      out[at + len] = 0;
      return;
    }
    memcpy(out + at, piece, len);
    at += len;
    out[at] = 0;
  }
}

// The tray icon put as the run starts (win_life.h life_start), as the first window is made: for an app with an identity
// of its own (an app id), or one whose tray menu asked a left click be its own event (@hostapi.menu_setup, "left":
// "event"). The menu said before the window was made could not put it then (no window to tell it to); left to the
// identity alone here, it never came for an app without one.
static inline int mb_tray_put_at_start(int has_app_id, int left_event) { return has_app_id || left_event; }

#endif
