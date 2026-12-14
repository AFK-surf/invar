// What hiding the first window to the tray icon does (@hostapi.set_hide_to_tray), the same on Windows (win_app.c,
// win_life.h) and Linux (linux_app.c, linux_life.h): pure, no system's headers (packages/host/tests/tray_hide_test.c).
#ifndef MB_TRAY_HIDE_H
#define MB_TRAY_HIDE_H

#include <stddef.h>
#include <stdint.h>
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

// Whether the Windows host should (re-)add its notification-area icon (on startup, TaskbarCreated after Explorer
// restart, or before hiding to tray): an app that explicitly hid its tray icon (`suppressed != 0`, via menu_setup
// `"role":"tray"` with `"visible":false`) never has the icon silently re-added.
static inline int mb_tray_should_readd(int has_app_id, int left_event, int suppressed) {
  if (suppressed) return 0;
  return mb_tray_put_at_start(has_app_id, left_event);
}

enum {
  MB_TRAY_CLOSE_HIDE_TO_TRAY = 0,  // tray icon present: hide primary window to tray
  MB_TRAY_CLOSE_MINIMIZE = 1,      // no tray icon, default policy: minimize primary window
  MB_TRAY_CLOSE_QUIT = 2,          // no tray icon + opt-in ("close_without_tray":"quit"): let WM_CLOSE quit
};

// Decision when the primary window of an app closes (win_life.h put_away):
// - If a tray icon is available (`can_tray != 0`), hide to the tray icon.
// - Otherwise, if the app opted in (`close_without_tray_quit != 0`), let WM_CLOSE proceed and quit.
// - Otherwise, keep the default fallback of minimizing to the taskbar.
static inline int mb_tray_close_action(int can_tray, int close_without_tray_quit) {
  if (can_tray) return MB_TRAY_CLOSE_HIDE_TO_TRAY;
  return close_without_tray_quit ? MB_TRAY_CLOSE_QUIT : MB_TRAY_CLOSE_MINIMIZE;
}

#define MB_WIN_REG_BINARY 3u

// Windows Task Manager / Settings StartupApproved\Run status decoding (win_life.h mb_host_auto_launch):
// When a Run entry is disabled in Task Manager, Windows writes a REG_BINARY value (typically 12 bytes) under
// HKCU\Software\Microsoft\Windows\CurrentVersion\Explorer\StartupApproved\Run whose first byte has bit 0 set
// (e.g. 0x03 or 0x07 = disabled; even values such as 0x02 or 0x06 = enabled).
// Returns 1 if enabled (or absent / non-binary / empty, matching Windows default), 0 if disabled.
static inline int mb_win_startup_approved_enabled(
    int value_present, uint32_t reg_type, const uint8_t *data, size_t len) {
  if (!value_present || reg_type != MB_WIN_REG_BINARY || !data || len < 1) return 1;
  return (data[0] & 1u) == 0u ? 1 : 0;
}

// ABI::Windows::ApplicationModel::StartupTaskState values (windows.applicationmodel.h).
enum {
  MB_WIN_STARTUP_TASK_DISABLED = 0,
  MB_WIN_STARTUP_TASK_DISABLED_BY_USER = 1,
  MB_WIN_STARTUP_TASK_ENABLED = 2,
  MB_WIN_STARTUP_TASK_DISABLED_BY_POLICY = 3,
  MB_WIN_STARTUP_TASK_ENABLED_BY_POLICY = 4,
};

static inline int mb_win_startup_task_state_enabled(int state) {
  return (state == MB_WIN_STARTUP_TASK_ENABLED || state == MB_WIN_STARTUP_TASK_ENABLED_BY_POLICY) ? 1 : 0;
}

static inline int mb_win_startup_task_set_ok(int want_enabled, int resulting_state) {
  int is_enabled = mb_win_startup_task_state_enabled(resulting_state);
  return (want_enabled ? is_enabled : !is_enabled) ? 1 : 0;
}

// GetCurrentPackageFullName(&len, NULL) returns ERROR_INSUFFICIENT_BUFFER (122) for packaged MSIX processes,
// ERROR_SUCCESS (0) with len > 0 if a buffer succeeded, or APPMODEL_ERROR_NO_PACKAGE (15700) when unpackaged.
static inline int mb_win_package_identity_from_query(long rc, uint32_t len) {
  return (rc == 122L || (rc == 0L && len > 0u)) ? 1 : 0;
}

#endif
