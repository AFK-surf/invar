#ifndef MB_WIN_REVEAL_H
#define MB_WIN_REVEAL_H

// Windows window-reveal and bounded-backoff present retry state machine, shared by win_app.c and win_vbuf_test.cpp.
// Distinguishes SUCCEEDED(hr) (presented == 1, including DXGI_STATUS_OCCLUDED so locked/occluded desktops reveal
// immediately without spinning) from real submission failure (presented == 0, e.g. Map(vbuf) OOM / device loss):
// failed must_present frames retry immediately up to MB_WIN_FAST_PRESENT_RETRIES times, then back off onto the
// message loop's paced_at timer (MB_WIN_RETRY_BACKOFF_MS) so the loop never spins at vsync yet always recovers and
// uncloaks once submission succeeds.

#define MB_WIN_FAST_PRESENT_RETRIES 8
#define MB_WIN_RETRY_BACKOFF_MS 250.0

static inline int mb_win_must_present(int held, int is_win0, int win0_reveal, int window_to_show, int window_shown) {
  return held == 1 || (is_win0 && (win0_reveal == 1 || (window_to_show && !window_shown)));
}

static inline void mb_win_on_present_result(int must_present, int presented, int visible, int is_win0,
                                            int pics_missing, double frame_w, double frame_h, double now_ms,
                                            int *held, int *win0_reveal, int *submitted_this, int *presented_this,
                                            int *present_retries, int *want_frame, double *paced_at,
                                            double *paced_margin) {
  if (presented) {
    *submitted_this = 1;
    *present_retries = 0;
  }
  if (visible) *presented_this = 1;
  if (presented && *held) *held = 2;
  if (presented && is_win0 && *win0_reveal == 1 && !pics_missing && frame_w > 32.0 && frame_h > 32.0) {
    *win0_reveal = 2;
  }
  if (must_present && !presented) {
    if (*present_retries < MB_WIN_FAST_PRESENT_RETRIES) {
      (*present_retries)++;
      *want_frame = 1;
    } else {
      double retry_at = now_ms + MB_WIN_RETRY_BACKOFF_MS;
      if (*paced_at < 0.0 || retry_at < *paced_at) {
        *paced_at = retry_at;
        *paced_margin = 0.0;
      }
    }
  }
}

static inline int mb_win_try_reveal_win0(int *window_to_show, int *window_shown, int has_hwnd, int submitted_this) {
  if (*window_to_show && !*window_shown && has_hwnd && submitted_this) {
    *window_to_show = 0;
    *window_shown = 1;
    return 1;
  }
  return 0;
}

// Deferred front request for a cloaked (`held != 0`) top-level window (mb_host_windows op 2, bring_back,
// held_shown_now):
// - While `held != 0`, records `*front_on_uncloak = 1` and returns 1 so the caller skips `win_take_foreground`
//   (preserving `win_intent_at` until the window is actually uncloaked).
// - When `held == 0`, clears `*front_on_uncloak` and returns 0 so the caller attempts foreground immediately.
static inline int mb_win_front_defer_if_held(int held, int *front_on_uncloak) {
  if (held) {
    if (front_on_uncloak) *front_on_uncloak = 1;
    return 1;
  }
  if (front_on_uncloak) *front_on_uncloak = 0;
  return 0;
}

// Consumes a deferred front request once a held window finishes uncloaking (`uncloaked != 0`).
// Clears `*front_on_uncloak` whenever the window is closing, hidden, or uncloaked; returns 1 only when the
// window just uncloaked, is neither closing nor hidden, and had a pending front request.
static inline int mb_win_front_take_on_uncloak(int uncloaked, int closing, int hidden, int *front_on_uncloak) {
  if (!front_on_uncloak) return 0;
  if (closing || hidden) {
    *front_on_uncloak = 0;
    return 0;
  }
  if (!uncloaked) return 0;
  int pending = *front_on_uncloak != 0;
  *front_on_uncloak = 0;
  return pending;
}

// Clears any deferred front request (on window close or hide before uncloak).
static inline void mb_win_front_clear(int *front_on_uncloak) {
  if (front_on_uncloak) *front_on_uncloak = 0;
}

// Whether a live top-level window whose `win_take_foreground` call returned `took` needs a
// `SetWindowPos(h, HWND_TOP, ..., SWP_NOACTIVATE)` z-order fallback so it is not left buried behind
// sibling windows when the OS foreground lock refuses activation.
static inline int mb_win_front_needs_z_fallback(int has_hwnd, int took) {
  return has_hwnd && !took;
}

// Cross-platform `mb_host_windows(op=2)` return contract: 1 whenever the target window exists and is not
// closing (regardless of whether the OS foreground lock granted activation), 0 only when the window does
// not exist or is closing.
static inline int mb_win_front_op_result(int has_hwnd, int closing) {
  return (has_hwnd && !closing) ? 1 : 0;
}

#endif
