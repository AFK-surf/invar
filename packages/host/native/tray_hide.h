// What hiding the first window to the tray icon does (@hostapi.set_hide_to_tray), the same on Windows (win_app.c,
// win_life.h) and Linux (linux_app.c, linux_life.h): pure, no system's headers (packages/host/tests/tray_hide_test.c).
#ifndef MB_TRAY_HIDE_H
#define MB_TRAY_HIDE_H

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

// The tray icon put as the run starts (win_life.h life_start), as the first window is made: for an app with an identity
// of its own (an app id), or one whose tray menu asked a left click be its own event (@hostapi.menu_setup, "left":
// "event"). The menu said before the window was made could not put it then (no window to tell it to); left to the
// identity alone here, it never came for an app without one.
static inline int mb_tray_put_at_start(int has_app_id, int left_event) { return has_app_id || left_event; }

#endif
