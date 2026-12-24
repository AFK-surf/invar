#ifndef MB_WIN_EMBED_SCHED_H
#define MB_WIN_EMBED_SCHED_H

#include <math.h>

// Windows embedded host mode frame-wake coalescing, scoped op-6 target
// resolution, idle timer delay, transient-hide trim, and bucketed swapchain
// sizing policies, shared by win_app.c, win_render.cpp, and win_embed_sched_test.cpp.
//
// Invariants:
//  1. Burst frame requests outside mb_embed_tick() coalesce to at most one
//     in-flight WM_APP(0, 0) message; PostMessage failure resets the gate so
//     the next request retries.
//  2. Frame requests issued inside mb_embed_tick() (`in_tick != 0`, e.g. from
//     animations during draw_frame()) do not re-post WM_APP immediately; at
//     tick completion mb_embed_tick() arms MB_EMBED_TIMER_ID paced to display
//     refresh (clamped to Win32 USER_TIMER_MINIMUM 10 ms..16 ms; hosts driving
//     mb_embed_tick() on BeginFrame/VSync advance at full 120/144/240 Hz).
//  3. Local op-6 requests (`mb_win_embed_resolve_op6_target`) honor an
//     explicit `wid > 0` or fall back to `win_active`; in embed_mode slot 0 is
//     never a live surface, so returning -1 makes native_host fall back to
//     mb_host_request_frame() rather than silently dirtying slot 0 with 0 wakes.
//  4. Idle timer delay (`mb_win_embed_next_timer_ms_paced`) returns frame_ms
//     when any live surface still wants an immediate frame, exact clamped
//     [10, 60000] ms when only a future wake_at or paced_at deadline is queued,
//     and 0 when completely idle (caller kills MB_EMBED_TIMER_ID).
//  5. Transient child-HWND hide (`mb_win_embed_should_trim_on_hide`) keeps
//     GPU swapchains and blur targets warm in embed_mode while the host top-
//     level window remains visible, avoiding 16x16 ResizeBuffers + IDXGIDevice3::
//     Trim() stalls on every sidebar collapse, hover flyout, or overlay close.
//  6. Embedded DirectComposition resize (`mb_win_embed_plan_bucket_size`) uses
//     256px-bucketed swapchains with a shrink margin so per-pixel resizes avoid
//     synchronous DXGI ResizeBuffers stalls while keeping VRAM bounded.

typedef struct MbWinEmbedSched {
  int wake_posted;
  int in_tick;
  int timer_armed;
  int host_pump_active;
  double timer_deadline_ms;
} MbWinEmbedSched;

static inline void mb_win_embed_sched_reset(MbWinEmbedSched *s) {
  s->wake_posted = 0;
  s->in_tick = 0;
  s->timer_armed = 0;
  s->host_pump_active = 0;
  s->timer_deadline_ms = -1.0;
}

// Win32 SetTimer is repeating until KillTimer is called, so timer delivery
// clears only the expected deadline while keeping timer_armed=1 until
// mb_win_embed_plan_timer*() emits -1 (KillTimer).
static inline void mb_win_embed_on_timer_fired(MbWinEmbedSched *s) {
  s->timer_deadline_ms = -1.0;
}

static inline void mb_win_embed_on_timer_killed(MbWinEmbedSched *s) {
  s->timer_armed = 0;
  s->timer_deadline_ms = -1.0;
}

// Explicit clock-ownership handoff for external VSync-driven hosts (e.g.
// Chromium CompositorAnimationObserver). Single-shot mb_embed_tick() callers
// leave host_pump_active=0 and retain immediate internal WM_APP/WM_TIMER
// delivery; VSync hosts set 1 while observing BeginFrame and 0 on stop so
// fallback resumes immediately with zero heuristic timeout delay.
static inline void mb_win_embed_set_host_pump(MbWinEmbedSched *s, int active) {
  if (!s) return;
  s->host_pump_active = active ? 1 : 0;
}

static inline int mb_win_embed_host_pump_active(const MbWinEmbedSched *s) {
  return s && s->host_pump_active != 0;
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

// A frame drawn at once outside the tick (mb_embed_present_now_ex, an embedded child's WM_SIZE): entered as a tick of
// its own, so whatever it draws through (the app's frame, what it tells outside first, an embedder's SetWindowPos that
// sends a WM_SIZE back) never draws another inside it; never entered inside a tick, inside draw_frame (`draw_depth`,
// what it tells outside before the app's frame among it) or inside the app's frame (`frame_depth`). 1 when entered:
// the caller leaves it (mb_win_embed_tick_leave) on every way out.
static inline int mb_win_embed_sync_draw_enter(MbWinEmbedSched *s, int draw_depth, int frame_depth) {
  if (draw_depth > 0 || frame_depth > 0) return 0;
  return mb_win_embed_tick_enter(s);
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

// Maps display refresh period (ms) to the Win32 SetTimer fallback cadence for
// embedded animations. Win32 SetTimer enforces USER_TIMER_MINIMUM (10 ms), so
// >= 90 Hz displays use 10 ms fallback while host-driven VSync mb_embed_tick()
// advances at full native refresh rate (120/144/240 Hz).
static inline unsigned int mb_win_embed_frame_cadence_ms(double refresh_period_ms) {
  if (!isfinite(refresh_period_ms) || refresh_period_ms <= 0.0) return 16u;
  if (refresh_period_ms <= 11.2) return 10u;
  if (refresh_period_ms >= 16.0) return 16u;
  return (unsigned int)floor(refresh_period_ms + 0.5);
}

static inline double mb_win_embed_deadline(double wake_at, const double *paced_at, const int *slot_live, int max_wins) {
  double earliest = wake_at >= 0.0 && isfinite(wake_at) ? wake_at : -1.0;
  if (paced_at && slot_live) {
    for (int k = 1; k < max_wins; k++) {
      if (!slot_live[k]) continue;
      double p = paced_at[k];
      if (p >= 0.0 && isfinite(p) && (earliest < 0.0 || p < earliest)) earliest = p;
    }
  }
  return earliest;
}

static inline int mb_win_embed_needs_frame(int any_want_frame, double now_ms, double wake_at,
                                           const double *paced_at, const int *slot_live, int max_wins) {
  if (any_want_frame) return 1;
  double due = mb_win_embed_deadline(wake_at, paced_at, slot_live, max_wins);
  return due >= 0.0 && due <= now_ms;
}

static inline unsigned int mb_win_embed_next_timer_ms_paced(int any_want_frame, double now_ms, double wake_at,
                                                            const double *paced_at, const int *slot_live, int max_wins,
                                                            unsigned int frame_ms) {
  unsigned int cadence = (frame_ms >= 10u && frame_ms <= 16u) ? frame_ms : 16u;
  double earliest = mb_win_embed_deadline(wake_at, paced_at, slot_live, max_wins);
  if (any_want_frame && (earliest < 0.0 || now_ms + cadence < earliest)) earliest = now_ms + cadence;
  if (earliest < 0.0) return 0u;
  double rem = earliest - now_ms;
  if (rem <= 10.0) return 10u;
  if (rem >= 60000.0) return 60000u;
  return (unsigned int)ceil(rem);
}

static inline unsigned int mb_win_embed_next_timer_ms(int any_want_frame, double now_ms, double wake_at,
                                                      const double *paced_at, const int *slot_live, int max_wins) {
  return mb_win_embed_next_timer_ms_paced(any_want_frame, now_ms, wake_at, paced_at, slot_live, max_wins, 16u);
}

// Plans whether to call SetTimer (+1), KillTimer (-1), or leave the armed Win32
// timer untouched (0). Preserves the earliest absolute deadline across
// inter-frame `wake_after()` calls so replacing the same timer ID never pushes
// an already-scheduled frame later. While an external host explicitly owns the
// VSync frame clock (`host_pump_active != 0`), animation frames do not arm a
// competing Win32 timer (0 SetTimer calls); explicit timed deadlines (wake_at,
// paced_at, resize reconcile) still arm normally.
static inline int mb_win_embed_plan_timer_paced(MbWinEmbedSched *s, int any_want_frame, double now_ms, double wake_at,
                                                const double *paced_at, const int *slot_live, int max_wins,
                                                int force_rearm, unsigned int frame_ms, unsigned int *out_delay_ms) {
  int effective_any = mb_win_embed_host_pump_active(s) ? 0 : any_want_frame;
  unsigned int delay =
      mb_win_embed_next_timer_ms_paced(effective_any, now_ms, wake_at, paced_at, slot_live, max_wins, frame_ms);
  if (delay == 0u) {
    int was_armed = s->timer_armed;
    s->timer_armed = 0;
    s->timer_deadline_ms = -1.0;
    if (out_delay_ms) *out_delay_ms = 0u;
    return (was_armed || force_rearm) ? -1 : 0;
  }
  double next_deadline = now_ms + (double)delay;
  if (!force_rearm && s->timer_armed && s->timer_deadline_ms >= 0.0 && s->timer_deadline_ms <= next_deadline) {
    if (out_delay_ms) *out_delay_ms = 0u;
    return 0;
  }
  s->timer_armed = 1;
  s->timer_deadline_ms = next_deadline;
  if (out_delay_ms) *out_delay_ms = delay;
  return 1;
}

static inline int mb_win_embed_plan_timer(MbWinEmbedSched *s, int any_want_frame, double now_ms, double wake_at,
                                          const double *paced_at, const int *slot_live, int max_wins,
                                          int force_rearm, unsigned int *out_delay_ms) {
  return mb_win_embed_plan_timer_paced(s, any_want_frame, now_ms, wake_at, paced_at, slot_live, max_wins, force_rearm,
                                       16u, out_delay_ms);
}

// A frame an embedded child owes (put off while it was not on the screen) is drawn once it is on it again, and what
// brings it back may tell its window nothing (its root window restored, an ancestor shown, a new parent). Looked at
// again at each tick, and by itself every MB_WIN_EMBED_OWED_LOOK_MS (`*look_at`: its deadline, 0 none): only looked at,
// nothing drawn while it is `away`, and with nothing owed, or the display off (`suspended`, whose end is told), no
// deadline at all. MB_EMBED_OWED_DRAW: on the screen, the frame it owes to be asked now.
#define MB_WIN_EMBED_OWED_LOOK_MS 1000.0
// (its root window told as being restored, which may come just before it is: looked at once more so soon after)
#define MB_WIN_EMBED_OWED_SOON_MS 50.0
enum { MB_EMBED_OWED_NONE, MB_EMBED_OWED_WAIT, MB_EMBED_OWED_DRAW };
static inline int mb_win_embed_owed_look(int owed, int suspended, int away, double now_ms, double *look_at) {
  if (!owed || suspended) {
    *look_at = 0.0;
    return MB_EMBED_OWED_NONE;
  }
  if (!away) {
    *look_at = 0.0;
    return MB_EMBED_OWED_DRAW;
  }
  if (*look_at <= 0.0 || now_ms >= *look_at) *look_at = now_ms + MB_WIN_EMBED_OWED_LOOK_MS;
  return MB_EMBED_OWED_WAIT;
}

// Transient child-HWND hide (sidebar collapse, hover flyout retract, overlay
// close) must keep the embedded swapchain & GPU buffers warm while the host
// top-level window is still active; trim standalone or non-embedded top-level
// windows, minimized roots, or suspended displays.
static inline int mb_win_embed_should_trim_on_hide(int is_embedded_child, int root_minimized, int suspended) {
  if (!is_embedded_child) return 1;
  return (root_minimized || suspended) ? 1 : 0;
}

// A kept-warm surface retains its buffers even when minimized. Suspension forces reclamation.
static inline int mb_win_should_trim_on_hide(int is_embedded_child, int root_minimized, int suspended, int keep_warm) {
  if (keep_warm && !suspended) return 0;
  return mb_win_embed_should_trim_on_hide(is_embedded_child, root_minimized, suspended);
}

// Plans swapchain dimensions for mb_render_set_size(). Returns 0 when the
// existing swapchain and RTV can be reused with zero DXGI ResizeBuffers calls,
// or 1 when ResizeBuffers should run with (*out_target_w, *out_target_h).
// `shrink_margin == 0` keeps grow-only sizing during live drag resize;
// `shrink_margin > 0` (e.g. 512 px in embed_mode) reclaims VRAM if a surface
// shrinks by more than two 256 px buckets.
static inline int mb_win_embed_plan_bucket_size(int pw, int ph, int chain_w, int chain_h, int has_rtv, int can_bucket,
                                                int shrink_margin, int max_dim, int *out_target_w, int *out_target_h) {
  if (!can_bucket) {
    if (out_target_w) *out_target_w = pw;
    if (out_target_h) *out_target_h = ph;
    return (!has_rtv || pw != chain_w || ph != chain_h) ? 1 : 0;
  }
  int aligned_w = (pw + 255) & ~255;
  int aligned_h = (ph + 255) & ~255;
  if (max_dim > 0 && aligned_w > max_dim) aligned_w = pw;
  if (max_dim > 0 && aligned_h > max_dim) aligned_h = ph;
  int too_wide = (shrink_margin > 0 && chain_w - pw > shrink_margin);
  int too_tall = (shrink_margin > 0 && chain_h - ph > shrink_margin);
  if (has_rtv && pw <= chain_w && ph <= chain_h && !too_wide && !too_tall) {
    if (out_target_w) *out_target_w = chain_w;
    if (out_target_h) *out_target_h = chain_h;
    return 0;
  }
  int target_w = (pw > chain_w || too_wide) ? aligned_w : (chain_w > 0 ? chain_w : aligned_w);
  int target_h = (ph > chain_h || too_tall) ? aligned_h : (chain_h > 0 ? chain_h : aligned_h);
  if (max_dim > 0 && target_w > max_dim) target_w = pw;
  if (max_dim > 0 && target_h > max_dim) target_h = ph;
  if (out_target_w) *out_target_w = target_w;
  if (out_target_h) *out_target_h = target_h;
  return (!has_rtv || target_w != chain_w || target_h != chain_h) ? 1 : 0;
}

// Returns 1 when mb_host_frames_paced() should skip ws->paced_at and request an
// immediate frame (ws->want_frame = 1) instead. When no high-resolution
// waitable timer exists (`has_wake_timer == 0`), > 30 Hz animations always skip
// paced sleep, and embed_mode without an external VSync host pump
// (`!host_pump_active`) also skips paced_at so <= 30 Hz animations (e.g. 20 Hz
// spinners) are not quantized down to ~16 Hz by coarse Win32 SetTimer ticks.
// When an external VSync host pump drives mb_embed_tick() (`host_pump_active`),
// paced_at is polled accurately on VSync boundaries and stays enabled for <= 30 Hz.
static inline int mb_win_embed_should_skip_paced(int embed_mode, int host_pump_active, int has_wake_timer, double hz) {
  if (has_wake_timer) return 0;
  if (hz > 30.0) return 1;
  if (embed_mode && !host_pump_active) return 1;
  return 0;
}

// mb_embed_present_now_ex's flags (win.h, the same value: this header stands alone for its tests).
#ifndef MB_EMBED_PRESENT_NO_DWM_FLUSH
#define MB_EMBED_PRESENT_NO_DWM_FLUSH 1u
#endif

// Whether mb_embed_present_now_ex(wid, flags), its frame presented (its GPU work already finished and its composition
// committed), then waits for the compositor's next composition (DwmFlush: up to a whole refresh period, 4.2 ms at
// 240 Hz, 16.7 ms at 60 Hz): yes unless MB_EMBED_PRESENT_NO_DWM_FLUSH asks it not to (flags 0, mb_embed_present_now:
// as it always did). Other bits are ignored.
static inline int mb_win_embed_present_now_flushes(unsigned int flags) {
  return (flags & MB_EMBED_PRESENT_NO_DWM_FLUSH) ? 0 : 1;
}

#endif
