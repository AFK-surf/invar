// What the screen did with the frames a window presented (@hostapi.present_sample), settled the way Android's
// PresentTracker (android/app/src/main/java/dev/invar/PresentTracker.java) settles them, line for line: each frame
// drawn is kept by its number until the system says when its GPU work completed and when the display showed it,
// then settled once, oldest first. A frame the display never showed (after the display was seen to show any), shown
// past what it owed, or shown with refreshes gone stale since the frame before in a motion going on, is jank, counted
// with the refreshes it missed; how long its GPU work took from the drawing thread's start is counted apart. Never
// jank: a frame paced on purpose, one whose times never came (still pending after 500 ms, more than 16 in flight:
// retired silently, the chain broken), a display that never says when a frame was shown, anything across a reset.
// Each active frame counted as jank is given one cause (MB_PS_NEVER_SHOWN..: mb_ps_cause, by PresentTracker's list), the
// causes summing to the active jank. The process's sums take them in the same snapshot as the count.
// packages/host/tests/present_settle_test.c runs PresentTrackerTest's scenarios on it with the same numbers.
//
// Below it, what the Apple renderer (apple_render.m) keeps around it, without allocating:
//   MBPresentSaid  a window's table the system's answers are written into from Metal's threads (a drawable's
//                  presented handler, a command buffer's completed handler), read by the thread that settles
//   MBPresentAcc   the process's sums of what settled and of where the drawing side's time went (the stages), added
//                  to by the drawing side, taken whole by the app's thread (mb_host_present_sample)
#pragma once

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <string.h>

enum {
  MB_PS_SLOTS = 16,
  MB_PS_CAUSES = 9,
  MB_PS_CAUSE_AT = 12,
  MB_PS_RATE_AT = MB_PS_CAUSE_AT + MB_PS_CAUSES,
  MB_PS_RATE_FIELDS = 9,
  MB_PS_FIELDS = MB_PS_RATE_AT + MB_PS_RATE_FIELDS,
};
// (PresentTracker's causes, in its order)
enum {
  MB_PS_IN_TIME = -1,
  MB_PS_NEVER_SHOWN = 0,
  MB_PS_RATE_CHANGE = 1,
  MB_PS_CPU_LATE = 2,
  MB_PS_GPU_LATE = 3,
  MB_PS_SKIPPED_BEAT = 4,
  MB_PS_SYSTEM_LATE = 5,
  MB_PS_UNKNOWN = 6,
  MB_PS_HOST_DRAWN = 7,
  MB_PS_DRAW_BLOCKED = 8,
};
#define MB_PS_MODE_MISMATCH 0.10
#define MB_PS_HZ_60_PERIOD_NS ((int64_t)(1e9 / 65.0))
#define MB_PS_HZ_90_PERIOD_NS ((int64_t)(1e9 / 96.0))
#define MB_PS_HZ_80_PERIOD_NS ((int64_t)(1e9 / 82.0))
#define MB_PS_PENDING (-2LL)
#define MB_PS_INVALID (-1LL)
#define MB_PS_RETIRE_NS 500000000LL
#define MB_PS_GPU_OVER_8_NS 8333333LL
#define MB_PS_GPU_OVER_16_NS 16666667LL
#define MB_PS_GPU_MOST_NS 60000000000LL
#define MB_PS_GAP_MOST_NS 2000000000LL

// Fills out[0] (rendering complete) and out[1] (display present) for frame `id` (ns; -1 never, -2 not yet): 1, else 0
// (its id no longer kept).
typedef int (*mb_ps_read_fn)(void *ctx, int64_t id, int64_t out[2]);

// A display link tells when a frame is due, but the window's compositor can show it a few refreshes later.
// Measure that offset in refreshes from the last 32 showings of frames ready by their deadline.
enum { MB_PS_DELAYS = 32 };
typedef struct {
  int64_t period, gen;
  float mode_hz;
  int beats[MB_PS_DELAYS], count, next;
} MBPresentDelay;

typedef struct {
  int64_t id[MB_PS_SLOTS], draw_start[MB_PS_SLOTS], draw_end[MB_PS_SLOTS], cpu_delta[MB_PS_SLOTS];
  int64_t deadline[MB_PS_SLOTS], vsync[MB_PS_SLOTS], held_end[MB_PS_SLOTS], held_cpu[MB_PS_SLOTS];
  int64_t shows[MB_PS_SLOTS], period[MB_PS_SLOTS], gen[MB_PS_SLOTS], submitted[MB_PS_SLOTS];
  float top[MB_PS_SLOTS], mode_hz[MB_PS_SLOTS];
  uint8_t paced[MB_PS_SLOTS], gpu_paced[MB_PS_SLOTS], active[MB_PS_SLOTS], asked_next[MB_PS_SLOTS];
  uint8_t following[MB_PS_SLOTS], after_quiet[MB_PS_SLOTS], replaced[MB_PS_SLOTS], host_drew[MB_PS_SLOTS];
  int head, count;
  int64_t prev_present, prev_gen;
  int prev_asked_next, saw_present;
  MBPresentDelay delay;
  // (only for the causes: PresentTracker's; the last cause kept plus one, 0: none known)
  int64_t prev_period, prev_vsync, prev_draw_start, prev_held_end, prev_held_cpu, last_present;
  int last_cause1, host_pending;
  int causes[MB_PS_CAUSES];
  int present_frames, present_jank, present_missed, active_frames, active_jank, active_low_hz;
  int active_hz_60, active_hz_90, active_hz_mid, active_mode_mismatch, display_mode_changes;
  double active_period_min_ms, active_period_max_ms, last_mode_hz;
  uint8_t has_mode_hz, rate_changed;
  int gpu_frames, gpu_over_8, gpu_over_16;
  double gpu_worst_ms, worst_miss_ms, top_hz;
  int changed;
} MBPresentTracker;

static inline int mb_ps_slot(const MBPresentTracker *t, int k) { return (t->head + k) % MB_PS_SLOTS; }

// (Java's Math.round of a positive quotient)
static inline int64_t mb_ps_round(double x) { return (int64_t)floor(x + 0.5); }

// The same tolerance as the rate-change test. A new continuity, display mode or cadence learns afresh.
static inline int mb_ps_same_link(const MBPresentDelay *d, int64_t period, float mode_hz, int64_t gen) {
  if (!d->count || d->gen != gen || d->mode_hz != mode_hz) return 0;
  int64_t off = period - d->period;
  return (off < 0 ? -off : off) <= d->period / 16;
}

static inline void mb_ps_learn_delay(MBPresentTracker *t, int i, int64_t present, int64_t gpu) {
  int64_t target = t->deadline[i], p = t->period[i];
  if (target <= 0 || t->vsync[i] <= 0 || p <= 0) return;
  MBPresentDelay *d = &t->delay;
  if (!mb_ps_same_link(d, p, t->mode_hz[i], t->gen[i])) {
    d->count = d->next = 0;
    d->period = p;
    d->mode_hz = t->mode_hz[i];
    d->gen = t->gen[i];
  }
  // Never teach the window that missing a submission deadline is normal.
  int64_t lag = present - target;
  if (t->draw_end[i] > target || gpu > target || lag < -p / 2 || lag > MB_PS_RETIRE_NS) return;
  d->beats[d->next] = (int)mb_ps_round((double)lag / (double)p);
  d->next = (d->next + 1) % MB_PS_DELAYS;
  if (d->count < MB_PS_DELAYS) d->count++;
}

// The second smallest offset keeps one early answer from making every other frame late. Until two have
// been shown, only the gaps in an ongoing motion can tell us a refresh was missed.
static inline int64_t mb_ps_expected_show(const MBPresentTracker *t, int64_t target, int64_t period, float mode_hz,
                                          int64_t gen) {
  const MBPresentDelay *d = &t->delay;
  if (target <= 0 || period <= 0 || d->count < 2 || !mb_ps_same_link(d, period, mode_hz, gen)) return 0;
  int first = INT32_MAX, second = INT32_MAX;
  for (int i = 0; i < d->count && second > 0; i++) {
    int n = d->beats[i];
    if (n < first) {
      second = first;
      first = n;
    } else if (n < second) {
      second = n;
    }
  }
  return target + second * period;
}

static inline void mb_ps_retire(MBPresentTracker *t, int silently) {
  t->head = (t->head + 1) % MB_PS_SLOTS;
  t->count--;
  if (silently) t->prev_present = 0;
}

// Frame `frame_id` drawn (PresentTracker.submit): a negative id keeps nothing; the same id as the last kept is the same
// frame said again. The last four describe the display link and any replacement (0: not said).
static inline void mb_ps_submit_why(MBPresentTracker *t, int64_t frame_id, int64_t draw_start, int64_t draw_end,
                                    int64_t cpu_delta, int64_t shows, int64_t period, float top, int64_t gen, int paced,
                                    int gpu_paced, int active, int asked_next, int following, int after_quiet,
                                    int64_t submitted, float mode_hz, int64_t deadline, int64_t vsync, int replaced) {
  if (frame_id < 0) return;
  int i, again = 0;
  if (t->count > 0 && t->id[mb_ps_slot(t, t->count - 1)] == frame_id) {
    i = mb_ps_slot(t, t->count - 1);
    again = 1;
  } else {
    if (t->count == MB_PS_SLOTS) {
      t->head = (t->head + 1) % MB_PS_SLOTS;
      t->count--;
      t->prev_present = 0;
    }
    i = mb_ps_slot(t, t->count);
    t->count++;
  }
  t->id[i] = frame_id;
  t->draw_start[i] = draw_start;
  t->draw_end[i] = draw_end;
  t->cpu_delta[i] = cpu_delta;
  t->shows[i] = shows;
  t->period[i] = period;
  t->top[i] = top;
  t->gen[i] = gen;
  t->paced[i] = (uint8_t)(paced != 0);
  t->gpu_paced[i] = (uint8_t)(gpu_paced != 0);
  t->active[i] = (uint8_t)(active != 0);
  t->asked_next[i] = (uint8_t)(asked_next != 0);
  t->following[i] = (uint8_t)(following != 0);
  t->after_quiet[i] = (uint8_t)(after_quiet != 0 || (again && t->after_quiet[i]));
  t->submitted[i] = submitted;
  t->mode_hz[i] = mode_hz;
  t->deadline[i] = deadline;
  t->vsync[i] = vsync;
  t->replaced[i] = (uint8_t)(replaced != 0 || (again && t->replaced[i]));
  t->host_drew[i] = (uint8_t)(t->host_pending || (again && t->host_drew[i]));
  t->host_pending = 0;
  t->held_end[i] = draw_end;
  t->held_cpu[i] = cpu_delta;
}

// (a frame without the extra timing information)
static inline void mb_ps_submit(MBPresentTracker *t, int64_t frame_id, int64_t draw_start, int64_t draw_end,
                                int64_t cpu_delta, int64_t shows, int64_t period, float top, int64_t gen, int paced,
                                int gpu_paced, int active, int asked_next, int following, int after_quiet,
                                int64_t submitted) {
  mb_ps_submit_why(t, frame_id, draw_start, draw_end, cpu_delta, shows, period, top, gen, paced, gpu_paced, active,
                   asked_next, following, after_quiet, submitted, 0, 0, 0, 0);
}

// The host drew a frame alone, nothing submitted for it (PresentTracker.noteHostFrame).
static inline void mb_ps_note_host(MBPresentTracker *t) { t->host_pending = 1; }

// The swap of the frame submitted last returned (PresentTracker.swappedLast).
static inline void mb_ps_swapped_last(MBPresentTracker *t, int64_t done, int64_t cpu) {
  if (t->count == 0) return;
  t->held_end[mb_ps_slot(t, t->count - 1)] = done;
  t->held_cpu[mb_ps_slot(t, t->count - 1)] = cpu;
}

static inline void mb_ps_top(MBPresentTracker *t, int i) {
  if (t->top[i] > 0) t->top_hz = t->top[i];
}

static inline void mb_ps_gpu(MBPresentTracker *t, int i, int64_t rendering_complete) {
  if (rendering_complete <= 0) return;
  int64_t start = t->draw_start[i];
  if (t->gpu_paced[i] && t->cpu_delta[i] >= 0) {
    int64_t s = t->draw_end[i] - t->cpu_delta[i];
    if (s > start) start = s;
  }
  int64_t ns = rendering_complete - start;
  if (ns < 0 || ns > MB_PS_GPU_MOST_NS) return;
  t->gpu_frames++;
  if (ns > MB_PS_GPU_OVER_8_NS) t->gpu_over_8++;
  if (ns > MB_PS_GPU_OVER_16_NS) t->gpu_over_16++;
  double ms = ns / 1e6;
  if (ms > t->gpu_worst_ms) t->gpu_worst_ms = ms;
  mb_ps_top(t, i);
  t->changed = 1;
}

// Who kept the frame drawn from `start` to `end`, `cpu` of it running (-1 not known), past `limit`.
static inline int mb_ps_handed(int64_t start, int64_t end, int64_t cpu, int64_t limit) {
  if (end <= limit) return MB_PS_IN_TIME;
  // (without the time it did not run, it would have ended at start + cpu)
  return cpu >= 0 && start + cpu <= limit ? MB_PS_DRAW_BLOCKED : MB_PS_CPU_LATE;
}

// By when frame `i` had to be ready to show at `due`: its deadline, as many periods on (or back).
static inline int64_t mb_ps_limit(const MBPresentTracker *t, int i, int64_t due) {
  return t->deadline[i] + mb_ps_round((double)(due - t->shows[i]) / (double)t->period[i]) * t->period[i];
}

// Why frame `i`, jank, was shown when it was (PresentTracker.cause: its list, in its order).
static inline int mb_ps_cause(const MBPresentTracker *t, int i, int64_t present, int64_t rendering_complete,
                              int chained) {
  int64_t p = t->period[i], s = t->shows[i];
  int hosted = chained && t->host_drew[i], linked = chained && !hosted;
  int on_time = s > 0 && present <= s + p / 2;
  if (hosted && (s <= 0 || on_time)) return MB_PS_HOST_DRAWN;
  int64_t off = p - t->prev_period, longer = p > t->prev_period ? p : t->prev_period;
  if (off < 0) off = -off;
  if (linked && off * 16 > t->prev_period && present - t->prev_present <= longer * 3 / 2) return MB_PS_RATE_CHANGE;
  if (!chained && t->last_present > 0 && present - t->last_present <= p * 3 / 2 && t->last_present + p > s + p / 2)
    return t->last_cause1 ? t->last_cause1 - 1 : MB_PS_UNKNOWN;
  int64_t apart = linked && t->vsync[i] > 0 && t->prev_vsync > 0 ? t->vsync[i] - t->prev_vsync : -1;
  int64_t due;
  if (s > 0) {
    due = linked && t->prev_present + p > s ? t->prev_present + p : s;
  } else {
    if (apart < 0) return MB_PS_UNKNOWN;
    int64_t beats = mb_ps_round((double)apart / (double)p);
    due = t->prev_present + (beats < 1 ? 1 : beats) * p;
    on_time = present <= due + p / 2;
  }
  if (on_time) {
    if (apart < 0) return MB_PS_UNKNOWN;
    if (apart < p * 3 / 2) return MB_PS_SYSTEM_LATE;
    if (!t->following[i]) {
      double mode = (double)t->mode_hz[i];
      int slow_mode = mode > 0 && 1e9 / (double)p - mode > MB_PS_MODE_MISMATCH * mode && (double)apart <= 1.5e9 / mode;
      return slow_mode ? MB_PS_UNKNOWN : MB_PS_SKIPPED_BEAT;
    }
    if (!t->replaced[i]) return MB_PS_UNKNOWN;
    if (s <= 0 || t->deadline[i] <= 0) return MB_PS_CPU_LATE;
    int held = mb_ps_handed(t->prev_draw_start, t->prev_held_end, t->prev_held_cpu,
                            mb_ps_limit(t, i, t->prev_present + p));
    return held == MB_PS_DRAW_BLOCKED ? MB_PS_DRAW_BLOCKED : MB_PS_CPU_LATE;
  }
  if (s <= 0 || t->deadline[i] <= 0)
    return mb_ps_handed(t->draw_start[i], t->draw_end[i], t->cpu_delta[i], due) == MB_PS_CPU_LATE ? MB_PS_CPU_LATE
                                                                                                 : MB_PS_UNKNOWN;
  int64_t limit = mb_ps_limit(t, i, due);
  int thread = mb_ps_handed(t->draw_start[i], t->draw_end[i], t->cpu_delta[i], limit);
  if (thread != MB_PS_IN_TIME) return thread;
  if (rendering_complete <= 0 || rendering_complete < t->draw_start[i]) return MB_PS_UNKNOWN;
  return rendering_complete > limit ? MB_PS_GPU_LATE : MB_PS_SYSTEM_LATE;
}

static inline void mb_ps_settle(MBPresentTracker *t, int i, int64_t present, int64_t rendering_complete) {
  if (present > 0) t->saw_present = 1;
  if (t->paced[i]) {
    t->prev_present = 0;
    if (present > 0) {
      t->last_present = present;
      t->last_cause1 = 0;
    }
    return;
  }
  if (present <= 0) {
    t->prev_present = 0;
    if (present != MB_PS_INVALID || !t->saw_present) return;
    t->present_frames++;
    t->present_jank++;
    t->present_missed++;
    if (t->active[i]) {
      t->active_frames++;
      t->active_jank++;
      t->causes[MB_PS_NEVER_SHOWN]++;
    }
    mb_ps_top(t, i);
    t->changed = 1;
    return;
  }
  int64_t p = t->period[i];
  double mode = (double)t->mode_hz[i];
  if (isfinite(mode) && mode >= 0.0) {
    if (t->has_mode_hz && fabs(mode - t->last_mode_hz) > 0.01) t->display_mode_changes++;
    t->last_mode_hz = mode;
    t->has_mode_hz = 1;
  }
  t->rate_changed = 1;
  t->present_frames++;
  if (t->active[i]) {
    t->active_frames++;
    if (t->top[i] > 0 && p > (int64_t)(1.25e9 / (double)t->top[i])) t->active_low_hz++;
    if (p >= MB_PS_HZ_60_PERIOD_NS) t->active_hz_60++;
    if (p > 0) {
      if (p >= MB_PS_HZ_90_PERIOD_NS && p < MB_PS_HZ_80_PERIOD_NS) t->active_hz_90++;
      else if (p >= MB_PS_HZ_80_PERIOD_NS && p < MB_PS_HZ_60_PERIOD_NS) t->active_hz_mid++;
      double ms = (double)p / 1e6;
      if (t->active_period_min_ms <= 0.0 || ms < t->active_period_min_ms) t->active_period_min_ms = ms;
      if (ms > t->active_period_max_ms) t->active_period_max_ms = ms;
      if (isfinite(mode) && mode > 0.0 && fabs(1e9 / (double)p - mode) > MB_PS_MODE_MISMATCH * mode)
        t->active_mode_mismatch++;
    }
  }
  int64_t missed = 0;
  double miss_ms = 0;
  int chained = !t->after_quiet[i] && t->prev_present > 0 && t->gen[i] == t->prev_gen && p > 0 &&
                (t->prev_asked_next || t->following[i]) && present - t->prev_present < MB_PS_GAP_MOST_NS;
  if (chained) {
    int64_t gap = present - t->prev_present;
    if (gap > p * 3 / 2) {
      missed = mb_ps_round((double)gap / (double)p) - 1;
      if (missed < 1) missed = 1;
      miss_ms = (double)(gap - p) / 1e6;
    }
  } else if (t->shows[i] > 0 && p > 0 && present > t->shows[i] + p / 2) {
    missed = mb_ps_round((double)(present - t->shows[i]) / (double)p);
    if (missed < 1) missed = 1;
    miss_ms = (double)(present - t->shows[i]) / 1e6;
  }
  if (missed > 0) {
    t->present_jank++;
    t->present_missed += missed > INT32_MAX ? INT32_MAX : (int)missed;
    if (miss_ms > t->worst_miss_ms) t->worst_miss_ms = miss_ms;
    int why = mb_ps_cause(t, i, present, rendering_complete, chained);
    t->last_cause1 = why + 1;
    if (t->active[i]) {
      t->active_jank++;
      t->causes[why]++;
    }
  } else if (t->shows[i] <= 0 || present <= t->shows[i] + p / 2) {
    // (else late still, by what made the frames before it late: their cause kept)
    t->last_cause1 = 0;
  }
  mb_ps_learn_delay(t, i, present, rendering_complete);
  t->last_present = present;
  t->prev_period = p;
  t->prev_vsync = t->vsync[i];
  t->prev_draw_start = t->draw_start[i];
  t->prev_held_end = t->held_end[i];
  t->prev_held_cpu = t->held_cpu[i];
  t->prev_present = present;
  t->prev_gen = t->gen[i];
  t->prev_asked_next = t->asked_next[i];
  mb_ps_top(t, i);
  t->changed = 1;
}

// What the system says of the frames in flight now (PresentTracker.poll): those settled, oldest first, up to the first
// still pending. Whether anything settled since the last take.
static inline int mb_ps_poll(MBPresentTracker *t, mb_ps_read_fn read, void *ctx, int64_t now) {
  int64_t v[2];
  while (t->count > 0) {
    int i = t->head;
    if (!read(ctx, t->id[i], v)) {
      mb_ps_retire(t, 1);
      continue;
    }
    if (v[1] == MB_PS_PENDING) {
      if (now - t->submitted[i] <= MB_PS_RETIRE_NS) break;
      mb_ps_gpu(t, i, v[0]);
      mb_ps_retire(t, 1);
      continue;
    }
    mb_ps_gpu(t, i, v[0]);
    mb_ps_settle(t, i, v[1], v[0]);
    mb_ps_retire(t, 0);
  }
  return t->changed;
}

// A continuity ended (the app gone to the background, a window trimmed or let go of: PresentTracker.reset): what the
// system already said settled as it would be, every frame shown at its time; a frame the display has not said it
// showed, or said it never did (the system lets go of what is in flight as it hides the app), let go uncounted, never
// jank: nothing after is chained to what came before.
static inline int mb_ps_wind_down(MBPresentTracker *t, mb_ps_read_fn read, void *ctx) {
  int64_t v[2];
  while (t->count > 0) {
    int i = t->head;
    if (read(ctx, t->id[i], v) && v[1] > 0) {
      mb_ps_gpu(t, i, v[0]);
      mb_ps_settle(t, i, v[1], v[0]);
      mb_ps_retire(t, 0);
    } else {
      mb_ps_retire(t, 1);
    }
  }
  return t->changed;
}

static inline void mb_ps_reset(MBPresentTracker *t) {
  t->head = 0;
  t->count = 0;
  t->prev_present = 0;
  t->prev_asked_next = 0;
  t->saw_present = 0;
  t->delay.count = 0;
  t->last_present = 0;
  t->last_cause1 = 0;
  t->host_pending = 0;
}

// What settled since the last take into `out` (MB_PS_FIELDS: PresentTracker.take's first twelve, then its causes, then
// whether a frame's rate is said and what of it: MB_PS_RATE_AT), put back to none: whether anything settled.
static inline int mb_ps_take(MBPresentTracker *t, double out[MB_PS_FIELDS]) {
  if (!t->changed) return 0;
  out[0] = t->present_frames;
  out[1] = t->present_jank;
  out[2] = t->present_missed;
  out[3] = t->active_frames;
  out[4] = t->active_jank;
  out[5] = t->active_low_hz;
  out[6] = t->gpu_frames;
  out[7] = t->gpu_over_8;
  out[8] = t->gpu_over_16;
  out[9] = t->gpu_worst_ms;
  out[10] = t->worst_miss_ms;
  out[11] = t->top_hz;
  for (int k = 0; k < MB_PS_CAUSES; k++) {
    out[MB_PS_CAUSE_AT + k] = t->causes[k];
    t->causes[k] = 0;
  }
  if (t->rate_changed) {
    out[MB_PS_RATE_AT + 0] = 1.0;
    out[MB_PS_RATE_AT + 1] = t->active_hz_60;
    out[MB_PS_RATE_AT + 2] = t->has_mode_hz ? t->last_mode_hz : -1.0;
    out[MB_PS_RATE_AT + 3] = t->display_mode_changes;
    out[MB_PS_RATE_AT + 4] = t->active_hz_90;
    out[MB_PS_RATE_AT + 5] = t->active_hz_mid;
    out[MB_PS_RATE_AT + 6] = t->active_period_min_ms;
    out[MB_PS_RATE_AT + 7] = t->active_period_max_ms;
    out[MB_PS_RATE_AT + 8] = t->active_mode_mismatch;
    t->active_hz_60 = t->active_hz_90 = t->active_hz_mid = t->active_mode_mismatch = t->display_mode_changes = 0;
    t->active_period_min_ms = t->active_period_max_ms = 0.0;
    t->rate_changed = 0;
  } else {
    for (int k = 0; k < MB_PS_RATE_FIELDS; k++) out[MB_PS_RATE_AT + k] = 0.0;
  }
  t->present_frames = t->present_jank = t->present_missed = t->active_frames = t->active_jank = t->active_low_hz = 0;
  t->gpu_frames = t->gpu_over_8 = t->gpu_over_16 = 0;
  t->gpu_worst_ms = t->worst_miss_ms = t->top_hz = 0;
  t->changed = 0;
  return 1;
}

// ── A window's table of what the system said (Metal's threads write, the settling thread reads) ──────────────────────
// Frame `fid` has slot fid % 16 (16 in flight at most: the tracker's own bound). The drawing side puts the frame there
// as it presents it: its drawable, by the object's address (`who`) and its id (drawableID). A presented handler finds
// its drawable's slot by both and writes the time it was shown, then marks the slot with both (release); a completed
// handler writes its frame's GPU end and marks it with the frame's number. A mark that is not the slot's frame's own is
// a stale writer's (a handler past its frame's retirement, or for a window let go of since): read as not said yet.
// Why both: a drawable alive in its handler has an address no other live drawable has, and no frame put since its own
// was put can hold its address (its own was alive all the while), so a handler never takes a frame for another's, even
// where a window's slot was given to a new window whose layer and drawable ids began again (mb_render_forget).

typedef struct {
  _Atomic int64_t frame[MB_PS_SLOTS];
  _Atomic uint64_t drawable[MB_PS_SLOTS], who[MB_PS_SLOTS];
  _Atomic int64_t present[MB_PS_SLOTS], gpu_end[MB_PS_SLOTS];
  _Atomic uint64_t present_mark[MB_PS_SLOTS], present_who[MB_PS_SLOTS];
  _Atomic int64_t gpu_mark[MB_PS_SLOTS];
} MBPresentSaid;

// (the settling thread, before it presents frame `fid` with drawable `drawable_id` at address `who`)
// (the marks put back first, then the drawable told with release: a handler that reads it (acquire) sees the marks put
// back before it writes its own, never after)
static inline void mb_ps_said_put(MBPresentSaid *s, int64_t fid, uint64_t drawable_id, uint64_t who) {
  if (fid < 0) return;
  int k = (int)(fid % MB_PS_SLOTS);
  atomic_store_explicit(&s->present_mark[k], 0, memory_order_relaxed);
  atomic_store_explicit(&s->present_who[k], 0, memory_order_relaxed);
  atomic_store_explicit(&s->gpu_mark[k], -1, memory_order_relaxed);
  atomic_store_explicit(&s->who[k], who, memory_order_release);
  atomic_store_explicit(&s->drawable[k], drawable_id + 1, memory_order_release);
  atomic_store_explicit(&s->frame[k], fid, memory_order_release);
}

// A table put back to none, each slot as its own atomics (a window let go of: no frame of it is ever read again, and a
// handler late for one of its drawables matches nothing).
static inline void mb_ps_said_clear(MBPresentSaid *s) {
  for (int k = 0; k < MB_PS_SLOTS; k++) {
    atomic_store_explicit(&s->drawable[k], 0, memory_order_relaxed);
    atomic_store_explicit(&s->who[k], 0, memory_order_relaxed);
    atomic_store_explicit(&s->present_mark[k], 0, memory_order_relaxed);
    atomic_store_explicit(&s->present_who[k], 0, memory_order_relaxed);
    atomic_store_explicit(&s->gpu_mark[k], -1, memory_order_relaxed);
    atomic_store_explicit(&s->frame[k], -1, memory_order_release);
  }
}

// (a presented handler, any thread) drawable `drawable_id` at address `who` shown at `present` ns (MB_PS_INVALID:
// never): 1 where its frame is still kept
static inline int mb_ps_said_present(MBPresentSaid *s, uint64_t drawable_id, uint64_t who, int64_t present) {
  if (!who) return 0;
  for (int k = 0; k < MB_PS_SLOTS; k++) {
    if (atomic_load_explicit(&s->drawable[k], memory_order_acquire) != drawable_id + 1 ||
        atomic_load_explicit(&s->who[k], memory_order_acquire) != who)
      continue;
    atomic_store_explicit(&s->present[k], present, memory_order_relaxed);
    atomic_store_explicit(&s->present_who[k], who, memory_order_relaxed);
    atomic_store_explicit(&s->present_mark[k], drawable_id + 1, memory_order_release);
    return 1;
  }
  return 0;
}

// (a completed handler, any thread) frame `fid`'s GPU work ended at `end` ns
static inline void mb_ps_said_gpu(MBPresentSaid *s, int64_t fid, int64_t end) {
  if (fid < 0) return;
  int k = (int)(fid % MB_PS_SLOTS);
  atomic_store_explicit(&s->gpu_end[k], end, memory_order_relaxed);
  atomic_store_explicit(&s->gpu_mark[k], fid, memory_order_release);
}

// (mb_ps_read_fn over a MBPresentSaid)
static inline int mb_ps_said_read(void *ctx, int64_t fid, int64_t out[2]) {
  MBPresentSaid *s = (MBPresentSaid *)ctx;
  if (fid < 0) return 0;
  int k = (int)(fid % MB_PS_SLOTS);
  if (atomic_load_explicit(&s->frame[k], memory_order_acquire) != fid) return 0;
  uint64_t d = atomic_load_explicit(&s->drawable[k], memory_order_relaxed);
  uint64_t w = atomic_load_explicit(&s->who[k], memory_order_relaxed);
  // (a slot never put, a table all zero: no frame of it, whatever its marks)
  if (d == 0 || w == 0) return 0;
  out[1] = atomic_load_explicit(&s->present_mark[k], memory_order_acquire) == d &&
                   atomic_load_explicit(&s->present_who[k], memory_order_relaxed) == w
               ? atomic_load_explicit(&s->present[k], memory_order_relaxed)
               : MB_PS_PENDING;
  out[0] = atomic_load_explicit(&s->gpu_mark[k], memory_order_acquire) == fid
               ? atomic_load_explicit(&s->gpu_end[k], memory_order_relaxed)
               : MB_PS_PENDING;
  return 1;
}

// ── The process's sums (@hostapi.present_sample) ────────────────────────────────────────────────────────────────────
// 0-11 PresentTracker's (above); then the drawing side's stages: 12 frames timed; for the wait from the frame handed
// over to its drawing begun (queue), for a buffer of the ring (ring: the GPU's frames in flight all held), for a
// drawable (drawable), the rest of the drawing (encode: the instances put in, encoded, committed) and the whole drawing
// (job), each the frames that took longer than the display's frame and the longest (ms): 13-22; the display link's
// frame, shortest and longest (ms, 23-24); frames whose tick was not the display's own (a timer standing in for it:
// 25); the windows of the run and the screens (26-27, as last said). RateDiag's follow at 93..107 (94..96 always 0: not
// measured here; 97, 98, 101 and 102 never said; 100 counts a display's change once for each window on it), the
// tracker's causes at 108..116.
// MB_PS_ALL is only the contiguous prefix. Callers provide @hostapi.present_sample_slots doubles.
enum {
  MB_PS_ALL = 28,
  MB_PS_RATE_OUT_AT = 93,
  MB_PS_CAUSE_OUT_AT = 108,
  MB_PS_OUT_SLOTS = 119,
  MB_PS_STAGE_FRAMES = 12,
  MB_PS_QUEUE = 0,
  MB_PS_RING = 1,
  MB_PS_DRAWABLE = 2,
  MB_PS_ENCODE = 3,
  MB_PS_JOB = 4,
  MB_PS_STAGES = 5,
  MB_PS_LINK_MIN = 23,
  MB_PS_LINK_MAX = 24,
  MB_PS_FALLBACK = 25,
  MB_PS_WINDOWS = 26,
  MB_PS_SCREENS = 27,
};

// The caller serializes access to these sums. Taking the slots independently could split a frame's jank
// and its cause across two samples.
typedef struct {
  double v[MB_PS_ALL];
  double causes[MB_PS_CAUSES];
  int has_rate;
  int rate_mode_active;
  double active_hz_60, active_hz_90, active_hz_mid, active_mode_mismatch, display_mode_changes;
  double active_period_min_ms, active_period_max_ms, display_mode_hz;
  int settled;         // a tracker delta, even if only GPU timings were available (Android's present_has)
  int64_t late_total;  // read separately by present_classes (-1: no frame's showing said yet)
} MBPresentAcc;

static inline void mb_ps_acc_init(MBPresentAcc *a) {
  memset(a->v, 0, sizeof a->v);
  a->v[MB_PS_WINDOWS] = a->v[MB_PS_SCREENS] = -1;
  memset(a->causes, 0, sizeof a->causes);
  a->has_rate = 0;
  a->rate_mode_active = 0;
  a->active_hz_60 = a->active_hz_90 = a->active_hz_mid = a->active_mode_mismatch = a->display_mode_changes = 0.0;
  a->active_period_min_ms = a->active_period_max_ms = 0.0;
  a->display_mode_hz = -1.0;
  a->settled = 0;
  a->late_total = -1;
}

// What a tracker settled (mb_ps_take's `d`) added: counts summed, worsts the most, the top rate the last said; the
// frames shown late counted from the run's start once a frame's showing was told (Android's present_late_total).
static inline void mb_ps_acc_settled(MBPresentAcc *a, const double d[MB_PS_FIELDS]) {
  for (int k = 0; k < 9; k++) a->v[k] += d[k];
  for (int k = 9; k <= 10; k++)
    if (d[k] > a->v[k]) a->v[k] = d[k];
  if (d[11] > 0) a->v[11] = d[11];
  for (int k = 0; k < MB_PS_CAUSES; k++) a->causes[k] += d[MB_PS_CAUSE_AT + k];
  if (d[MB_PS_RATE_AT] > 0.0) {
    a->has_rate = 1;
    a->active_hz_60 += d[MB_PS_RATE_AT + 1];
    double mode_hz = d[MB_PS_RATE_AT + 2];
    if (isfinite(mode_hz) && mode_hz >= 0.0) {
      if (d[3] > 0.0) {
        a->display_mode_hz = mode_hz;
        a->rate_mode_active = 1;
      } else if (!a->rate_mode_active) {
        a->display_mode_hz = mode_hz;
      }
    }
    a->display_mode_changes += d[MB_PS_RATE_AT + 3];
    a->active_hz_90 += d[MB_PS_RATE_AT + 4];
    a->active_hz_mid += d[MB_PS_RATE_AT + 5];
    double pmin = d[MB_PS_RATE_AT + 6];
    double pmax = d[MB_PS_RATE_AT + 7];
    if (pmin > 0.0 && (a->active_period_min_ms <= 0.0 || pmin < a->active_period_min_ms))
      a->active_period_min_ms = pmin;
    if (pmax > a->active_period_max_ms) a->active_period_max_ms = pmax;
    a->active_mode_mismatch += d[MB_PS_RATE_AT + 8];
  }
  a->settled = 1;
  if (d[0] > 0) a->late_total = (a->late_total < 0 ? 0 : a->late_total) + (int64_t)d[1];
}

// A frame's drawing timed: each stage's `ms` (below 0: not timed) against the display's frame `period_ms`, the link's
// frame and whether its tick was a timer's.
static inline void mb_ps_acc_stages(MBPresentAcc *a, const double ms[MB_PS_STAGES], double period_ms, double link_ms,
                                    int fallback) {
  a->v[MB_PS_STAGE_FRAMES]++;
  for (int s = 0; s < MB_PS_STAGES; s++) {
    if (ms[s] < 0) continue;
    if (period_ms > 0 && ms[s] > period_ms) a->v[13 + 2 * s]++;
    if (ms[s] > a->v[14 + 2 * s]) a->v[14 + 2 * s] = ms[s];
  }
  if (link_ms > 0) {
    if (a->v[MB_PS_LINK_MIN] <= 0 || link_ms < a->v[MB_PS_LINK_MIN]) a->v[MB_PS_LINK_MIN] = link_ms;
    if (link_ms > a->v[MB_PS_LINK_MAX]) a->v[MB_PS_LINK_MAX] = link_ms;
  }
  if (fallback) a->v[MB_PS_FALLBACK]++;
}

static inline void mb_ps_acc_said(MBPresentAcc *a, int windows, int screens) {
  a->v[MB_PS_WINDOWS] = windows;
  a->v[MB_PS_SCREENS] = screens;
}

// Take the prefix and, only for a tracker delta, the causes and, where a frame was shown, the rate. All other slots
// keep present_sample_read's -1.
// Windows and screens persist across takes. Nothing added since the last take: 0, nothing written.
static inline int mb_ps_acc_take(MBPresentAcc *a, double out[static MB_PS_OUT_SLOTS]) {
  if (!a->settled && a->v[MB_PS_STAGE_FRAMES] == 0) return 0;
  memcpy(out, a->v, sizeof a->v);
  memset(a->v, 0, MB_PS_WINDOWS * sizeof(double));
  if (a->settled) {
    if (a->has_rate) {
      out[MB_PS_RATE_OUT_AT + 0] = a->active_hz_60;
      out[MB_PS_RATE_OUT_AT + 1] = 0.0;
      out[MB_PS_RATE_OUT_AT + 2] = 0.0;
      out[MB_PS_RATE_OUT_AT + 3] = 0.0;
      if (a->display_mode_hz >= 0.0) out[MB_PS_RATE_OUT_AT + 6] = a->display_mode_hz;
      out[MB_PS_RATE_OUT_AT + 7] = a->display_mode_changes;
      out[MB_PS_RATE_OUT_AT + 10] = a->active_hz_90;
      out[MB_PS_RATE_OUT_AT + 11] = a->active_hz_mid;
      out[MB_PS_RATE_OUT_AT + 12] = a->active_period_min_ms > 0.0 ? a->active_period_min_ms : -1.0;
      out[MB_PS_RATE_OUT_AT + 13] = a->active_period_max_ms > 0.0 ? a->active_period_max_ms : -1.0;
      out[MB_PS_RATE_OUT_AT + 14] = a->active_mode_mismatch;
      a->has_rate = 0;
      // (rate_mode_active stays: the app takes a sample at every frame, so an idle window's often comes alone. It then
      // leaves 99 at -1, and the reader keeps the active window's.)
      a->active_hz_60 = a->active_hz_90 = a->active_hz_mid = a->active_mode_mismatch = a->display_mode_changes = 0.0;
      a->active_period_min_ms = a->active_period_max_ms = 0.0;
      a->display_mode_hz = -1.0;
    }
    memcpy(out + MB_PS_CAUSE_OUT_AT, a->causes, sizeof a->causes);
    memset(a->causes, 0, sizeof a->causes);
    a->settled = 0;
  }
  return 1;
}
