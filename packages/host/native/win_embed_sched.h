#ifndef MB_WIN_EMBED_SCHED_H
#define MB_WIN_EMBED_SCHED_H

#include <math.h>

// Windows embedded host mode frame-wake coalescing, scoped op-6 target
// resolution, and idle timer delay policy, shared by win_app.c and
// win_embed_sched_test.cpp.
//
// Invariants:
//  1. Burst frame requests outside mb_embed_tick() coalesce to at most one
//     in-flight WM_APP(0, 0) message; PostMessage failure resets the gate so
//     the next request retries.
//  2. Frame requests issued inside mb_embed_tick() (`in_tick != 0`, e.g. from
//     animations during draw_frame()) do not re-post WM_APP immediately; at
//     tick completion mb_embed_tick() arms MB_EMBED_TIMER_ID (16 ms) so the
//     host UI thread is never starved by a tight WM_APP spin loop.
//  3. Local op-6 requests (`mb_win_embed_resolve_op6_target`) honor an
//     explicit `wid > 0` or fall back to `win_active`; in embed_mode slot 0 is
//     never a live surface, so returning -1 makes native_host fall back to
//     mb_host_request_frame() rather than silently dirtying slot 0 with 0 wakes.
//  4. Idle timer delay (`mb_win_embed_next_timer_ms`) returns 16 ms when any
//     live surface still wants an immediate frame, exact clamped [10, 60000] ms
//     when only a future wake_at or paced_at deadline is queued, and 0 when
//     completely idle (caller kills MB_EMBED_TIMER_ID).

typedef struct MbWinEmbedSched {
  int wake_posted;
  int in_tick;
  int timer_armed;
  double timer_deadline_ms;
} MbWinEmbedSched;

static inline void mb_win_embed_sched_reset(MbWinEmbedSched *s) {
  s->wake_posted = 0;
  s->in_tick = 0;
  s->timer_armed = 0;
  s->timer_deadline_ms = -1.0;
}

static inline void mb_win_embed_on_timer_fired(MbWinEmbedSched *s) {
  s->timer_armed = 0;
  s->timer_deadline_ms = -1.0;
}

static inline void mb_win_embed_on_timer_killed(MbWinEmbedSched *s) {
  s->timer_armed = 0;
  s->timer_deadline_ms = -1.0;
}

static inline int mb_win_embed_should_post_wake(MbWinEmbedSched *s, int has_msg_hwnd) {
  if (!has_msg_hwnd) return 0;
  if (s->in_tick || s->wake_posted) return 0;
  s->wake_posted = 1;
  return 1;
}

static inline void mb_win_embed_wake_failed(MbWinEmbedSched *s) {
  s->wake_posted = 0;
}

static inline void mb_win_embed_on_wm_app_zero(MbWinEmbedSched *s) {
  s->wake_posted = 0;
}

static inline int mb_win_embed_tick_enter(MbWinEmbedSched *s) {
  if (s->in_tick) return 0;
  s->in_tick = 1;
  return 1;
}

static inline void mb_win_embed_tick_leave(MbWinEmbedSched *s) {
  s->in_tick = 0;
}

static inline int mb_win_embed_resolve_op6_target(int embed_mode, int wid, int win_active, int max_wins,
                                                  const int *slot_live) {
  int target = (wid > 0 && wid < max_wins) ? wid : win_active;
  if (target < 0 || target >= max_wins) return -1;
  if (embed_mode) {
    if (target == 0 || !slot_live || !slot_live[target]) return -1;
    return target;
  }
  return target;
}

static inline unsigned int mb_win_embed_next_timer_ms(int any_want_frame, double now_ms, double wake_at,
                                                      const double *paced_at, const int *slot_live, int max_wins) {
  double earliest = any_want_frame ? (now_ms + 16.0) : -1.0;
  if (wake_at >= 0.0 && isfinite(wake_at) && (earliest < 0.0 || wake_at < earliest)) earliest = wake_at;
  if (paced_at && slot_live) {
    for (int k = 1; k < max_wins; k++) {
      if (!slot_live[k]) continue;
      double p = paced_at[k];
      if (p >= 0.0 && isfinite(p) && (earliest < 0.0 || p < earliest)) earliest = p;
    }
  }
  if (earliest < 0.0) return 0u;
  double rem = earliest - now_ms;
  if (rem <= 10.0) return 10u;
  if (rem >= 60000.0) return 60000u;
  return (unsigned int)ceil(rem);
}

// Plans whether to call SetTimer (+1), KillTimer (-1), or leave the armed Win32
// timer untouched (0). Preserves the earliest absolute deadline across
// inter-frame `wake_after()` calls so replacing the same timer ID never pushes
// an already-scheduled frame later.
static inline int mb_win_embed_plan_timer(MbWinEmbedSched *s, int any_want_frame, double now_ms, double wake_at,
                                          const double *paced_at, const int *slot_live, int max_wins,
                                          int force_rearm, unsigned int *out_delay_ms) {
  unsigned int delay = mb_win_embed_next_timer_ms(any_want_frame, now_ms, wake_at, paced_at, slot_live, max_wins);
  if (delay == 0u) {
    int was_armed = s->timer_armed;
    s->timer_armed = 0;
    s->timer_deadline_ms = -1.0;
    if (out_delay_ms) *out_delay_ms = 0u;
    return (was_armed || force_rearm) ? -1 : 0;
  }
  double next_deadline = now_ms + (double)delay;
  if (!force_rearm && s->timer_armed && s->timer_deadline_ms <= next_deadline) {
    if (out_delay_ms) *out_delay_ms = 0u;
    return 0;
  }
  s->timer_armed = 1;
  s->timer_deadline_ms = next_deadline;
  if (out_delay_ms) *out_delay_ms = delay;
  return 1;
}

#endif
