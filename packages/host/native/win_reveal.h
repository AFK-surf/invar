#ifndef MB_WIN_REVEAL_H
#define MB_WIN_REVEAL_H

// Windows window-reveal and bounded-backoff present retry state machine, shared by win_app.c and win_vbuf_test.cpp.
// Distinguishes SUCCEEDED(hr) (presented == 1, including DXGI_STATUS_OCCLUDED so locked/occluded desktops reveal
// immediately without spinning) from real submission failure (presented == 0, e.g. Map(vbuf) OOM / device loss):
// failed must_present frames retry immediately up to MB_WIN_FAST_PRESENT_RETRIES times, then back off onto the
// message loop's paced_at timer (MB_WIN_RETRY_BACKOFF_MS) so the loop never spins at vsync yet always recovers and
// uncloaks once submission succeeds.

#include <stdint.h>

#define MB_WIN_FAST_PRESENT_RETRIES 8
#define MB_WIN_RETRY_BACKOFF_MS 250.0

static inline int mb_win_must_present(int held, int is_win0, int win0_reveal, int window_to_show, int window_shown) {
  return held == 1 || (is_win0 && (win0_reveal == 1 || (window_to_show && !window_shown)));
}

// `backed_off`: the frame refused for the device or compositor being busy, the renderer's backoff `backoff_rem_ms`
// still to run (win_render.h mb_render_present_backed_off, mb_render_present_backoff_rem_ms, read once as the present
// returns). A must_present frame so refused keeps its window held (cloaked), uses no fast retry and asks no frame now:
// its deadline (`present_backoff_until`, on the host's clock `now_ms`, above 0 even for a backoff already past) holds it
// back from the rounds (mb_win_present_held_back) till the loop's next pass (mb_win_backoff_tick) finds it met and asks
// the frame then; so no round draws for it only to wait for the compositor's beat (DwmFlush) on the window's thread. A
// frame presented clears it. A frame failed otherwise (a submit refused, Map(vbuf) out of memory) is tried again at
// once, MB_WIN_FAST_PRESENT_RETRIES times, then backed off.
static inline void mb_win_on_present_result_ex(int must_present, int presented, int backed_off, double backoff_rem_ms,
                                               int visible, int is_win0, int pics_missing, double frame_w,
                                               double frame_h, double now_ms, int *held, int *win0_reveal,
                                               int *submitted_this, int *presented_this, int *present_retries,
                                               int *want_frame, double *paced_at, double *paced_margin,
                                               double *present_backoff_until) {
  if (presented) {
    *submitted_this = 1;
    *present_retries = 0;
    if (present_backoff_until) *present_backoff_until = 0.0;
  }
  if (visible) *presented_this = 1;
  if (presented && *held) *held = 2;
  if (presented && is_win0 && *win0_reveal == 1 && !pics_missing && frame_w > 32.0 && frame_h > 32.0) {
    *win0_reveal = 2;
  }
  if (must_present && !presented && backed_off && present_backoff_until) {
    double until = now_ms + (backoff_rem_ms > 0.0 ? backoff_rem_ms : 0.0);
    if (until <= 0.0) until = 1.0;
    *present_backoff_until = until;
    *want_frame = 0;
  } else if (must_present && !presented) {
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

static inline void mb_win_on_present_result(int must_present, int presented, int visible, int is_win0,
                                            int pics_missing, double frame_w, double frame_h, double now_ms,
                                            int *held, int *win0_reveal, int *submitted_this, int *presented_this,
                                            int *present_retries, int *want_frame, double *paced_at,
                                            double *paced_margin) {
  mb_win_on_present_result_ex(must_present, presented, 0, 0.0, visible, is_win0, pics_missing, frame_w, frame_h,
                              now_ms, held, win0_reveal, submitted_this, presented_this, present_retries, want_frame,
                              paced_at, paced_margin, (double *)0);
}

// A held window's frames held back from the rounds (win_app.c frames_round, any_want_frame) while its backoff deadline
// stands (`present_backoff_until` above 0): a state of the window's own, set as its present returns and cleared only
// at the loop's next pass (mb_win_backoff_tick), never by a clock read in the middle of a round. A window not held is
// never held back.
static inline int mb_win_present_held_back(int must_present, double present_backoff_until) {
  return must_present && present_backoff_until > 0.0;
}

// Whether a window takes part in this round: a frame wanted or a settling step due, unless held back.
static inline int mb_win_window_wants_round(int want_frame, int step_adaptive, int held_back) {
  return !held_back && (want_frame || step_adaptive);
}

// A round that drew (`any`) yet presented nothing while frames are still wanted after it: the compositor's beat waited
// for (mb_render_pace_skipped) so the loop does not spin at once. Held back windows never count as wanted.
static inline int mb_win_should_pace_skipped(int any, int any_presented, int any_want_after) {
  return any && !any_presented && any_want_after;
}

// The window the next round begins with (of `n`; `owed[k]`: its last Present was refused and it has not presented
// since). How many Presents may wait for the compositor is counted by the device, all its windows together (DXGI's
// SetMaximumFrameLatency: 1 on a software adapter, 2 on a GPU), so the first drawn takes them: were it always window 0,
// one that moves for good would leave the others refused for as long, one just opened never seen. The one refused goes
// first, in turn from the one the last round began with; none refused, window 0.
static inline int mb_win_round_first(const int *owed, int n, int first) {
  for (int i = 0; i < n; i++) {
    int k = (first + i) % n;
    if (owed[k]) return k;
  }
  return 0;
}

// A window's backoff deadline at the loop's pass (`now_ms`, the pass's one reading of the host's clock): dropped where
// the window no longer must present; put off as a frame deferred where it is away; met: cleared and its frame asked;
// 1 while it still stands (a deadline the loop's timer must wake for), 0 otherwise.
static inline int mb_win_backoff_tick(double now_ms, int must_present, int away, double *present_backoff_until,
                                      int *want_frame, int *deferred_frame) {
  if (*present_backoff_until <= 0.0) return 0;
  if (!must_present) {
    *present_backoff_until = 0.0;
    return 0;
  }
  if (away) {
    *present_backoff_until = 0.0;
    *deferred_frame = 1;
    return 0;
  }
  if (now_ms >= *present_backoff_until) {
    *present_backoff_until = 0.0;
    *want_frame = 1;
    return 0;
  }
  return 1;
}

static inline int mb_win_try_reveal_win0(int *window_to_show, int *window_shown, int has_hwnd, int submitted_this) {
  if (*window_to_show && !*window_shown && has_hwnd && submitted_this) {
    *window_to_show = 0;
    *window_shown = 1;
    return 1;
  }
  return 0;
}

// A hidden top-level window brought back after a trim took its swap chain to a 16x16 buffer (win_app.c
// WM_SHOWWINDOW(FALSE) -> mb_render_trim_window, and mb_render_trim / mb_render_trim_all, which trim every hidden or
// minimized window): shown as it is, DWM could compose that buffer for the frames before the redraw is presented.
// So it is held again as a window opening is (win_open: cloaked, `held` 1, uncloaked by held_shown_now once its frame
// is presented and the compositor has taken it). Embedded children are never cloaked (DWM cloaks only top-level
// windows); a window already visible, one already held, or one closing is left as it is; a failed cloak is no hold
// (the window shown as before, never kept out of sight).
typedef int (*mb_win_cloak_fn)(void *h, int on);

// A window's swap chain set to 16x16 by a trim, the buffer a frame began on gone whether or not the resize succeeded
// (the renderer says which: mb_render_trim*'s mask; a hidden one's cleared and presented, a minimized one's not, so
// DWM keeps its taskbar thumbnail). Two things follow, kept apart:
// - its buffer's generation (`buf_gen`) takes a step: a frame begun on the buffer before is lost
//   (mb_win_frame_lost), whatever took it (hidden, minimized, suspended);
// - a top-level window is `trimmed` till a frame of it is presented: shown again from hidden it is cloaked and held
//   (mb_win_reshow_hold); restored from minimized it was never out of DWM's sight, so it is not cloaked.
// A reveal owed on a frame of the buffer before (`held` 2; the first's `win0_reveal` 2) waits again for a frame
// presented after it, never let go of on what the trim gave back.
static inline void mb_win_buffer_lost(int embedded, uint64_t *buf_gen, int *trimmed, int *held, int *win0_reveal) {
  (*buf_gen)++;
  if (!embedded) *trimmed = 1;
  if (*held == 2) *held = 1;
  if (win0_reveal && *win0_reveal == 2) *win0_reveal = 1;
}

// A frame is drawn into the buffer its window's size was set to as it began (draw_frame: mb_render_set_size, its
// `frame_buf_gen` taken then). A trim between that and its present (the app hiding or minimizing the window in its
// own frame, or in the texture-ready callback of its present) gave that buffer back: nothing of the frame is
// presented or counted (no reveal, no `trimmed` cleared by it). 1 where the frame is lost so: drawn again at once
// where the window is not away, else once it is back (`deferred_frame`), never spinning for a window out of sight.
static inline int mb_win_frame_lost(uint64_t buf_gen, uint64_t frame_buf_gen, int away, int *want_frame,
                                    int *deferred_frame) {
  if (buf_gen == frame_buf_gen) return 0;
  if (away) *deferred_frame = 1;
  else *want_frame = 1;
  return 1;
}

// A frame submitted (SUCCEEDED, occluded included): the swap chain is at the window's size again.
static inline void mb_win_trim_on_present(int presented, int *trimmed) {
  if (presented) *trimmed = 0;
}

// (`held` 2 here: hidden again with its uncloak refused, still cloaked, its reveal owed: mb_win_rehide_release)
static inline int mb_win_reshow_wants_hold(int embedded, int closing, int visible, int trimmed, int held) {
  return !embedded && !closing && !visible && trimmed && held != 1;
}

// Before the window is shown again: 1 where it is now cloaked and held till its first frame back is presented. One
// still cloaked with its reveal owed (`held` 2) is held again on that cloak (no second cloak), so the reveal waits
// for a frame presented after this showing, never one from before it.
static inline int mb_win_reshow_hold(void *h, int embedded, int closing, int visible, int trimmed, int *held,
                                     int *present_retries, mb_win_cloak_fn cloak_fn) {
  if (!h || !cloak_fn || !mb_win_reshow_wants_hold(embedded, closing, visible, trimmed, *held)) return 0;
  if (*held != 2 && !cloak_fn(h, 1)) return 0;
  *held = 1;
  *present_retries = 0;
  return 1;
}

// Hidden again (after its SW_HIDE) while held: the hold let go of, so its next showing is held afresh and a frame it
// presents meanwhile uncloaks nothing; uncloaked unless the app keeps it cloaked. A closing window keeps its cloak.
// 1 where it was uncloaked. An uncloak refused leaves it `held` 2 (its frame there, its uncloak owed): shown again, it
// is not cloaked anew and held_shown_now tries the uncloak again (mb_win_held_shown_step), never left cloaked for good.
static inline int mb_win_rehide_release(void *h, int closing, int keep_cloaked, int *held, int *present_retries,
                                        mb_win_cloak_fn cloak_fn) {
  if (closing || !*held) return 0;
  *held = 0;
  *present_retries = 0;
  if (keep_cloaked || !h || !cloak_fn) return 0;
  if (cloak_fn(h, 0)) return 1;
  *held = 2;
  return 0;
}

// The first window held again as it is brought back: the app's reveal's frame (`win0_reveal` 2) was of the frames
// before; its reveal waits again for a complete frame after it (as a trim has it, mb_win_buffer_lost).
static inline void mb_win0_reveal_on_trim(int *win0_reveal) {
  if (*win0_reveal == 2) *win0_reveal = 1;
}

// An uncloak refused: tried again once MB_WIN_RETRY_BACKOFF_MS is past (`uncloak_retry_at`), not at each round another
// window's frames bring (held_shown_now runs after every round), and the paced timer set so an idle loop wakes for it.
static inline int mb_win_uncloak_waits(double now_ms, const double *uncloak_retry_at) {
  return *uncloak_retry_at >= 0.0 && now_ms < *uncloak_retry_at;
}
// (a paced frame at `at`, unless one comes sooner)
static inline void mb_win_pace_at(double at, double *paced_at, double *paced_margin) {
  if (*paced_at < 0.0 || at < *paced_at) {
    *paced_at = at;
    *paced_margin = 0.0;
  }
}
static inline void mb_win_uncloak_retry(double now_ms, double *uncloak_retry_at, double *paced_at,
                                        double *paced_margin) {
  *uncloak_retry_at = now_ms + MB_WIN_RETRY_BACKOFF_MS;
  mb_win_pace_at(*uncloak_retry_at, paced_at, paced_margin);
}

// A window beside the first whose held frame the compositor has (`held` 2, held_shown_now): uncloaked (unless the app
// keeps it cloaked) and let go of; an uncloak refused keeps `held` 2 and is tried again. 1 where it was uncloaked.
static inline int mb_win_held_shown_step(void *h, int *held, int keep_cloaked, double now_ms,
                                         double *uncloak_retry_at, double *paced_at, double *paced_margin,
                                         mb_win_cloak_fn cloak_fn) {
  if (*held != 2) return 0;
  if (keep_cloaked || !h || !cloak_fn) {
    *held = 0;
    *uncloak_retry_at = -1.0;
    return 0;
  }
  // (not due: DWM not asked, the retry's wake kept, an earlier pace that has been taken since not losing it)
  if (mb_win_uncloak_waits(now_ms, uncloak_retry_at)) {
    mb_win_pace_at(*uncloak_retry_at, paced_at, paced_margin);
    return 0;
  }
  if (!cloak_fn(h, 0)) {
    mb_win_uncloak_retry(now_ms, uncloak_retry_at, paced_at, paced_margin);
    return 0;
  }
  *held = 0;
  *uncloak_retry_at = -1.0;
  return 1;
}

// The first window's one decision to uncloak after a round (held_shown_now), whatever holds it: its own hold as it is
// brought back (`held`: 1 waiting, 2 its frame there), the app's reveal after a frame (`win0_reveal`: 1 waiting for a
// complete frame, no pictures missing and over 32 px, 2 that frame there) and its first showing (`first_ready`:
// mb_win_try_reveal_win0 just took it; `first_pending`: shown by the app, its frame still to come). Uncloaked once,
// and only where something became ready and nothing still waits: a hold whose frame is there while the app's reveal
// still waits ends its own wait, the window kept cloaked till that reveal's frame. keep_cloaked (or closing) lets the
// reasons go without uncloaking; a refused uncloak keeps them as they are (the first showing's kept as held 2) and is
// tried again once due.
// 1 where it was uncloaked.
static inline int mb_win0_reveal_step(void *h, int *held, int *win0_reveal, int first_ready, int first_pending,
                                      int closing, int keep_cloaked, double now_ms, double *uncloak_retry_at,
                                      double *paced_at, double *paced_margin, mb_win_cloak_fn cloak_fn) {
  if (!(*held == 2 || *win0_reveal == 2 || first_ready)) return 0;
  if (*held == 1 || *win0_reveal == 1 || first_pending) {
    if (*held == 2) *held = 0;
    return 0;
  }
  if (closing || keep_cloaked || !h || !cloak_fn) {
    *held = 0;
    *win0_reveal = 0;
    *uncloak_retry_at = -1.0;
    return 0;
  }
  // (owed, its retry not due: kept owed, DWM not asked, the retry's wake kept; or refused, tried again later. Each
  // reason kept as it is, so a trim meanwhile still sends the app's reveal back to waiting: mb_win0_reveal_on_trim;
  // only the first showing, which has no state of its own left once taken, is kept owed as `held` 2)
  if (mb_win_uncloak_waits(now_ms, uncloak_retry_at)) {
    if (first_ready && *held == 0 && *win0_reveal == 0) *held = 2;
    mb_win_pace_at(*uncloak_retry_at, paced_at, paced_margin);
    return 0;
  }
  if (!cloak_fn(h, 0)) {
    if (first_ready && *held == 0 && *win0_reveal == 0) *held = 2;
    mb_win_uncloak_retry(now_ms, uncloak_retry_at, paced_at, paced_margin);
    return 0;
  }
  *held = 0;
  *win0_reveal = 0;
  *uncloak_retry_at = -1.0;
  return 1;
}

// Once the first window is actually uncloaked (whether via mb_host_window_show or mb_app_reveal_after_frame),
// clear any startup window_hold() still pending so win_slot_hidden() no longer keeps the visible window
// click-through (WS_EX_LAYERED | WS_EX_TRANSPARENT) or ineligible as an anchor.
static inline void mb_win0_clear_hold_on_uncloak(int uncloaked, int window_held, int *window_to_show,
                                                 int *window_shown) {
  if (uncloaked && window_held && window_shown && !*window_shown) {
    if (window_to_show) *window_to_show = 0;
    *window_shown = 1;
  }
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

// Whether a Win32 ShowWindow() command represents a minimized state:
// SW_SHOWMINIMIZED (2), SW_MINIMIZE (6), or SW_SHOWMINNOACTIVE (7).
static inline int mb_win_show_cmd_is_minimized(int show_cmd) {
  return show_cmd == 2 || show_cmd == 6 || show_cmd == 7;
}

// Initial ShowWindow() command for a held (DWM-cloaked) primary window before mb_host_window_show():
// - When not held cloaked: returns `show_cmd` unchanged.
// - When held cloaked: maps minimized commands (2/6/7) to SW_SHOWMINNOACTIVE (7) and all other commands to
//   SW_SHOWNOACTIVATE (4), so DWM composes offscreen frames without stealing system foreground focus.
static inline int mb_win_held_init_show_cmd(int held_cloaked, int show_cmd) {
  if (!held_cloaked) return show_cmd;
  return mb_win_show_cmd_is_minimized(show_cmd) ? 7 : 4;
}

// Whether releasing a held primary window via mb_host_window_show() should arm deferred foreground activation
// (`front_on_uncloak`) for when DWM uncloaks the window after its first frame presents:
// 1 when `!no_activate` and the initial `show_cmd` is an activating visible state (not SW_HIDE=0, not
// minimized 2/6/7, and not non-activating SW_SHOWNOACTIVATE=4 / SW_SHOWNA=8).
static inline int mb_win_held_should_front_on_show(int show_cmd, int no_activate) {
  if (no_activate) return 0;
  if (show_cmd == 0 || show_cmd == 4 || show_cmd == 8 || mb_win_show_cmd_is_minimized(show_cmd)) return 0;
  return 1;
}

// Whether a held (DWM-cloaked) primary window whose initial command was SW_SHOWMAXIMIZED/SW_MAXIMIZE (3)
// was downgraded to SW_SHOWNOACTIVATE (4) and must restore its maximized state upon uncloak.
static inline int mb_win_held_needs_max_restore(int held_cloaked, int hidden, int show_cmd) {
  return held_cloaked && !hidden && show_cmd == 3;
}

#endif
