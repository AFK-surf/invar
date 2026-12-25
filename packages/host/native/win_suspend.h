#ifndef MB_WIN_SUSPEND_H
#define MB_WIN_SUSPEND_H

// Windows display-off / session-lock / system-suspend rendering gate, shared by win_app.c, win_life.h,
// and win_vbuf_test.cpp. Keeps rendering suspended whenever the console display is powered off, the
// interactive session is locked or disconnected, or the system is entering sleep, and preserves any
// pending dirty/paced frame intent so waking or unlocking immediately schedules a clean redraw.

#ifndef MB_WIN_PBT_APMSUSPEND
#define MB_WIN_PBT_APMSUSPEND 0x0004UL
#endif
#ifndef MB_WIN_PBT_APMRESUMESUSPEND
#define MB_WIN_PBT_APMRESUMESUSPEND 0x0007UL
#endif
#ifndef MB_WIN_PBT_APMRESUMEAUTOMATIC
#define MB_WIN_PBT_APMRESUMEAUTOMATIC 0x0012UL
#endif
#ifndef MB_WIN_PBT_POWERSETTINGCHANGE
#define MB_WIN_PBT_POWERSETTINGCHANGE 0x8013UL
#endif

#ifndef MB_WIN_WM_WTSSESSION_CHANGE
#define MB_WIN_WM_WTSSESSION_CHANGE 0x02B1U
#endif
#ifndef MB_WIN_WTS_CONSOLE_CONNECT
#define MB_WIN_WTS_CONSOLE_CONNECT 0x1UL
#endif
#ifndef MB_WIN_WTS_CONSOLE_DISCONNECT
#define MB_WIN_WTS_CONSOLE_DISCONNECT 0x2UL
#endif
#ifndef MB_WIN_WTS_REMOTE_CONNECT
#define MB_WIN_WTS_REMOTE_CONNECT 0x3UL
#endif
#ifndef MB_WIN_WTS_REMOTE_DISCONNECT
#define MB_WIN_WTS_REMOTE_DISCONNECT 0x4UL
#endif
#ifndef MB_WIN_WTS_SESSION_LOCK
#define MB_WIN_WTS_SESSION_LOCK 0x7UL
#endif
#ifndef MB_WIN_WTS_SESSION_UNLOCK
#define MB_WIN_WTS_SESSION_UNLOCK 0x8UL
#endif

// Return codes for state transition helpers: 0 = suspended unchanged, 1 = entered suspend (0 -> 1),
// 2 = exited suspend (1 -> 0).
#define MB_WIN_SUSPEND_UNCHANGED 0
#define MB_WIN_SUSPEND_ENTERED 1
#define MB_WIN_SUSPEND_EXITED 2

typedef struct {
  int display_off;
  int session_locked;
  int session_disconnected;
  int system_suspended;
} MbWinSuspend;

static inline int mb_win_suspend_active(const MbWinSuspend *s) {
  if (!s) return 0;
  return (s->display_off || s->session_locked || s->session_disconnected || s->system_suspended) ? 1 : 0;
}

static inline int mb_win_suspend_edge(int was_active, int now_active) {
  if (!was_active && now_active) return MB_WIN_SUSPEND_ENTERED;
  if (was_active && !now_active) return MB_WIN_SUSPEND_EXITED;
  return MB_WIN_SUSPEND_UNCHANGED;
}

// GUID_SESSION_DISPLAY_STATUS / GUID_CONSOLE_DISPLAY_STATE payload: 0 = off, 1 = on, 2 = dimmed (still visible).
static inline int mb_win_suspend_on_display_state(MbWinSuspend *s, unsigned long state) {
  int was = mb_win_suspend_active(s);
  s->display_off = (state == 0UL) ? 1 : 0;
  return mb_win_suspend_edge(was, mb_win_suspend_active(s));
}

// WM_WTSSESSION_CHANGE wParam handler.
static inline int mb_win_suspend_on_wts_change(MbWinSuspend *s, unsigned long event_code) {
  int was = mb_win_suspend_active(s);
  switch (event_code) {
    case MB_WIN_WTS_SESSION_LOCK:
      s->session_locked = 1;
      break;
    case MB_WIN_WTS_SESSION_UNLOCK:
      s->session_locked = 0;
      break;
    case MB_WIN_WTS_CONSOLE_DISCONNECT:
    case MB_WIN_WTS_REMOTE_DISCONNECT:
      s->session_disconnected = 1;
      break;
    case MB_WIN_WTS_CONSOLE_CONNECT:
    case MB_WIN_WTS_REMOTE_CONNECT:
      // Connecting to console or RDP means this session has an active display again; clear any stale
      // display_off (e.g. physical monitor off while connecting via RDP), while keeping session_locked until unlock.
      s->session_disconnected = 0;
      s->display_off = 0;
      break;
    default:
      break;
  }
  return mb_win_suspend_edge(was, mb_win_suspend_active(s));
}

// Fail-open recovery on direct user input to one of our windows: real keyboard/mouse input wakes the display and
// system, so display_off and system_suspended clear unconditionally. session_locked and session_disconnected clear
// unless WTS explicitly confirms they are still active (`wts_locked == 1` / `wts_connected == 0`), so synthetic
// PostMessage input cannot bypass an active lock/disconnect while still failing open if WTS is unavailable (`-1`).
static inline int mb_win_suspend_on_input(MbWinSuspend *s, int wts_locked, int wts_connected) {
  int was = mb_win_suspend_active(s);
  s->display_off = 0;
  s->system_suspended = 0;
  if (wts_locked != 1) s->session_locked = 0;
  if (wts_connected != 0) s->session_disconnected = 0;
  return mb_win_suspend_edge(was, mb_win_suspend_active(s));
}

// Fail-open recovery on window activation/focus: programmatic activation (e.g. single-instance handover or
// bring_back()) does NOT turn a powered-off monitor back on, so display_off is preserved. Only system_suspended
// clears unconditionally; session_locked clears when WTS confirms unlocked (`wts_locked == 0`), and
// session_disconnected clears when WTS confirms active (`wts_connected == 1`).
static inline int mb_win_suspend_on_activate(MbWinSuspend *s, int wts_locked, int wts_connected) {
  int was = mb_win_suspend_active(s);
  s->system_suspended = 0;
  if (wts_locked == 0) s->session_locked = 0;
  if (wts_connected == 1) s->session_disconnected = 0;
  return mb_win_suspend_edge(was, mb_win_suspend_active(s));
}

// WM_POWERBROADCAST wParam handler for system sleep / resume.
static inline int mb_win_suspend_on_power_event(MbWinSuspend *s, unsigned long wp) {
  int was = mb_win_suspend_active(s);
  if (wp == MB_WIN_PBT_APMSUSPEND) {
    s->system_suspended = 1;
  } else if (wp == MB_WIN_PBT_APMRESUMEAUTOMATIC || wp == MB_WIN_PBT_APMRESUMESUSPEND) {
    s->system_suspended = 0;
  }
  return mb_win_suspend_edge(was, mb_win_suspend_active(s));
}

static inline int mb_win_window_away(int pw, int ph, int visible, int iconic, int suspended) {
  return (pw <= 0 || ph <= 0 || !visible || iconic || suspended) ? 1 : 0;
}

static inline int mb_win_state_bits_for(int has_hwnd, int visible, int iconic, int foreground, int suspended) {
  if (!has_hwnd || !visible || iconic || suspended) return 0;
  return 1 | (foreground ? 2 : 0);
}

// Window `k`'s glass stepped with that window in place, as its frame is drawn: what the step asks (its next try after a
// Present refused, mb_host_wake_after) is filed under the window in place, so with another there its frame was asked
// instead. `put_back` the one before after it (the first where that has closed).
static inline int mb_win_step_in_place(int k, int active, void (*use)(int), void (*put_back)(int), int (*step)(int)) {
  (void)use, (void)put_back, (void)active;
  int res = step(k);
  return res;
}

static inline int mb_win_should_step_adaptive(int settling, int away) {
  return (settling && !away) ? 1 : 0;
}

// Defer any pending visual frame / paced timer / adaptive settle when a window becomes away or suspended.
static inline void mb_win_defer_frame_on_away(int *want_frame, double *paced_at, double *paced_margin,
                                              int *deferred_frame, int settling) {
  if (*want_frame || *paced_at >= 0.0 || settling) *deferred_frame = 1;
  *want_frame = 0;
  *paced_at = -1.0;
  *paced_margin = 0.0;
}

// Restore deferred frame intent when a window becomes visible again (or unconditionally when `force_redraw`).
static inline int mb_win_restore_frame_on_show(int *want_frame, int *deferred_frame, int force_redraw) {
  if (force_redraw || *deferred_frame) {
    *want_frame = 1;
    *deferred_frame = 0;
    return 1;
  }
  return 0;
}

// After a frame the app built while its window was away (win_app.c draw_frame: not presented), `still_away` as it is
// once the app's frame returned. Still away: what the frame asked deferred till it is visible again, so frames_round()
// does not spin DwmFlush. Brought back by the app in that frame: nothing of it was presented and its showing already
// came, so the frame it is owed is asked now (one ask, no second wake).
static inline void mb_win_after_away_frame(int still_away, int *want_frame, double *paced_at, double *paced_margin,
                                           int *deferred_frame) {
  if (still_away) {
    mb_win_defer_frame_on_away(want_frame, paced_at, paced_margin, deferred_frame, 0);
    *deferred_frame = 1;
    return;
  }
  mb_win_restore_frame_on_show(want_frame, deferred_frame, 1);
}

// Fallback period (ms) for mb_host_frames_paced when DWM composition timing is unavailable (e.g. display
// transitioning off or desktop switched). Returns > 0 for sub-60 Hz paced animations so they never collapse
// into an unthrottled want_frame=1 spin loop.
static inline double mb_win_paced_fallback_ms(double hz) {
  if (hz > 0.0 && hz < 60.0) return 1000.0 / hz;
  return 0.0;
}

// The views' words for the app, as a frame begins (win_views.cpp's mb_views_waiting): `arrived` all that ever came
// (counted as each comes), `waiting` those not taken yet. From outside, a frame built for them while the window is
// away, where one came since the last look, or the frame since took some and more wait (a frame takes so many of a
// view's at most); not for words nobody takes (a view whose app hears none), which only stand there.
typedef struct {
  unsigned long long arrived, waiting;  // as the last look saw them
} MbWinSaid;
static inline int mb_win_said_new(MbWinSaid *seen, unsigned long long arrived, unsigned long long waiting) {
  unsigned long long came = arrived - seen->arrived;
  int took = waiting < seen->waiting + came;
  seen->arrived = arrived;
  seen->waiting = waiting;
  return came > 0 || (took && waiting > 0);
}

#endif
