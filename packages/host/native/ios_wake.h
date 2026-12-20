// The iOS host's wake (@hostapi.wake_after, @hostapi.frames_paced) and how its display link and wake timer follow it
// (ios_app.m), kept free of UIKit so packages/host/tests/ios_wake_test.c runs it on macOS against a display of its
// own: every choice the host makes about when the link ticks, when it stops and when the timer comes is made here,
// ios_app.m only doing what it says. Times are ms on the display link's targets' clock (CACurrentMediaTime's).
//
// The wake is woken two display frames ahead of it, frames of the display's top rate: never two of the link's own
// periods, which at a paced rate is the whole paced step (50 ms at 20 Hz), so the lead (100 ms) was longer than the
// wait and the timer fired at once after every paced frame. A paced frame's link is left running at the paced rate
// instead, its next tick the wake's frame, the timer kept only as a backstop a paced step after it should the link
// not tick. The paced rate holds only for the frame that says it (mb_ios_wake_frame_begin clears it): a frame that
// asks only a wake (a timer a minute on, as a paced cycle ends) has its link stopped as it ends, never left ticking
// at the cycle's rate till then.
#pragma once

#include <math.h>
#include <stdint.h>

typedef struct MBIosWake {
  // the frame the app waits for (wake_after: a resident cycle's next step), by its time, or -1
  double wake_for;
  // the time of the frame being built (what wake_after counts from), -1 between frames
  double building_for;
  // the display's own frame at its top rate: what the wake's timer is ahead of (two of them)
  double display_frame_ms;
  // how many frames a second what moves on by the clock needs, as this frame said it (frames_paced; 0: every frame),
  // and the time of the paced frame it asked (-1: none)
  double paced_hz;
  double paced_at;
  // the rate the display link was last told (link_rate: 0 the display's own, -1 none yet)
  double link_hz;
  // the screen's top rate (0: none yet, the view in no window) and Low Power Mode as the link was last told them (-1
  // none yet): the range it is told follows them as much as the pace (mb_ios_wake_link_rate)
  int link_raw_max_hz;
  int link_low_power;
  // a paced frame come due with the presenting queue busy (mb_ios_wake_tick_for): its link told the display's rate
  // till it is drawn, so it comes at the first refresh free, while the frame keeps its time (wake_for) and its pace
  // (paced_hz: still a paced frame, never drawn before its time)
  int retry_unpaced;
  // when the wake's timer comes, or -1: two display frames ahead of the wake, or a paced step after it (backstop)
  double timer_at;
  int timer_backstop;
  // changed with every arming or disarming of the timer: a fire of an earlier arming finds it moved
  uint64_t timer_seq;
} MBIosWake;

#define MB_IOS_WAKE_INIT {-1, -1, 1000.0 / 120.0, 0, -1, -1, -1, -1, 0, -1, 0, 0}

// The display's top rate (frames a second; 0 unknown: the link's own period, `period_ms`, stands for it).
static inline void mb_ios_wake_display(MBIosWake *w, double top_hz, double period_ms) {
  if (top_hz > 0) w->display_frame_ms = 1000.0 / top_hz;
  else if (period_ms > 0) w->display_frame_ms = period_ms;
}

// The frame rate range a display link is told (CAFrameRateRange; `is_default`: CAFrameRateRangeDefault).
typedef struct MBIosRateRange {
  int is_default;
  float min_hz;
  float max_hz;
  float pref_hz;
} MBIosRateRange;

// The range for frames paced to `paced_hz` (0: every frame) on a screen whose own top rate is `raw_screen_max_hz` (its
// maximumFramesPerSecond, Low Power Mode aside; 0: not known yet, the view in no window), `low_power` on or not. A
// paced rate exactly; a ProMotion screen its top rate, or in Low Power Mode an explicit 30 to 60 Hz (60 preferred, as
// the macOS host asks there); a screen of 60 Hz or less the system's default; a screen not known yet as if a ProMotion
// one, till the view is in a window (mb_ios_wake_link_rate then tells the link again).
static inline MBIosRateRange mb_ios_desired_frame_rate_range(double paced_hz, int raw_screen_max_hz, int low_power) {
  MBIosRateRange r = {0, 0.0f, 0.0f, 0.0f};
  if (paced_hz > 0.0) {
    r.min_hz = r.max_hz = r.pref_hz = (float)paced_hz;
  } else if (raw_screen_max_hz > 60) {
    if (low_power) {
      r.min_hz = 30.0f;
      r.max_hz = r.pref_hz = 60.0f;
    } else {
      r.min_hz = 60.0f;
      r.max_hz = r.pref_hz = (float)raw_screen_max_hz;
    }
  } else if (raw_screen_max_hz > 0) {
    r.is_default = 1;
  } else if (low_power) {
    r.min_hz = 30.0f;
    r.max_hz = r.pref_hz = 60.0f;
  } else {
    r.min_hz = 60.0f;
    r.max_hz = r.pref_hz = 120.0f;
  }
  return r;
}

// The link to be told its range again (1, the range in `out` where given) where the pace, the screen's top rate or
// Low Power Mode changed since it was last told; 0 where none did. A paced frame held back by a busy presenting queue
// has its link at the display's rate (retry_unpaced).
static inline int mb_ios_wake_link_rate(MBIosWake *w, int raw_screen_max_hz, int low_power, MBIosRateRange *out) {
  int raw = raw_screen_max_hz > 0 ? raw_screen_max_hz : 0;
  int lp = low_power ? 1 : 0;
  double hz = w->retry_unpaced ? 0.0 : w->paced_hz;
  if (w->link_hz == hz && w->link_raw_max_hz == raw && w->link_low_power == lp) return 0;
  w->link_hz = hz;
  w->link_raw_max_hz = raw;
  w->link_low_power = lp;
  if (out) *out = mb_ios_desired_frame_rate_range(hz, raw, lp);
  return 1;
}

// The timer set to `at` (-1: stopped), as a backstop or ahead of the wake; 1 where that changed it (the host sets its
// timer again), 0 where it was so already.
static inline int mb_ios_wake_timer(MBIosWake *w, double at, int backstop) {
  if (at < 0) backstop = 0;
  if (w->timer_at == at && w->timer_backstop == backstop) return 0;
  w->timer_at = at;
  w->timer_backstop = backstop;
  w->timer_seq++;
  return 1;
}

// The timer armed for the wake as it now is (none: stopped). `paced_link`: the link runs on at the paced rate this
// frame said (mb_ios_wake_keeps_paced), its own tick the wake's frame, the timer a paced step after it only should
// the link not tick; otherwise two display frames ahead of the wake (never before `now`), to start the link stopped
// till then.
static inline int mb_ios_wake_rearm(MBIosWake *w, double now, int paced_link) {
  if (w->wake_for < 0) return mb_ios_wake_timer(w, -1, 0);
  if (paced_link && w->paced_hz > 0 && !w->retry_unpaced) return mb_ios_wake_timer(w, w->wake_for + 1000.0 / w->paced_hz, 1);
  return mb_ios_wake_timer(w, fmax(w->wake_for - 2.0 * w->display_frame_ms, now), 0);
}

enum {
  // the timer armed again (the host sets it)
  MB_IOS_ASK_ARMED = 1,
  // the pace let go of: the link to be told the display's rate at once (link_rate)
  MB_IOS_ASK_UNPACED = 2,
};

// A wake asked `ms` after the frame being built's time, else after now (wake_after): the earliest kept (one asked
// later never takes an earlier's place). Inside a frame the timer is armed as the frame ends (mb_ios_wake_frame_end),
// when it is known whether the frame is paced. Outside one it is armed at once, ahead of the wake; one that comes
// before a paced cycle's next wake lets go of that pace too, the link told the display's rate again, so the wake's
// frame is the display's first at or past it, not the paced link's next tick, as much as a paced step after it.
static inline int mb_ios_wake_ask(MBIosWake *w, double now, double ms) {
  double at = (w->building_for >= 0 ? w->building_for : now) + ms;
  if (w->wake_for >= 0 && w->wake_for <= at) return 0;
  w->wake_for = at;
  if (w->building_for >= 0) return 0;
  int r = 0;
  if (w->paced_hz > 0) {
    w->paced_hz = 0;
    w->paced_at = -1;
    w->retry_unpaced = 0;
    r |= MB_IOS_ASK_UNPACED;
  }
  if (mb_ios_wake_rearm(w, now, 0)) r |= MB_IOS_ASK_ARMED;
  return r;
}

// A frame paced to `hz` asked (frames_paced) on a display whose top rate is `top_hz`: the display's frame a whole
// number of its frames on woken for, the link told the rate (1). 0 where it cannot be paced (`can_pace` 0: no frame
// being built, one already asked for, a scripted run; or a rate no slower than the display's): the next tick's then,
// as any frame asked for (the host's requestFrame).
static inline int mb_ios_wake_pace(MBIosWake *w, double now, double top_hz, double hz, int can_pace) {
  double every = top_hz > 0 && hz > 0 ? round(top_hz / hz) : 1;
  if (!can_pace || w->building_for < 0 || every <= 1) return 0;
  // (half a display frame short of it: the tick at it, whatever its time's rounding)
  double ms = (every - 0.5) * 1000.0 / top_hz;
  // (paced twice in a frame: the sooner, the faster rate, kept)
  if (w->paced_at < 0 || w->building_for + ms < w->paced_at) {
    w->paced_hz = top_hz / every;
    w->paced_at = w->building_for + ms;
  }
  mb_ios_wake_ask(w, now, ms);
  return 1;
}

// A frame asked for (requestFrame): the display's every frame again.
static inline void mb_ios_wake_frame_asked(MBIosWake *w) {
  w->paced_hz = 0;
  w->paced_at = -1;
  w->retry_unpaced = 0;
}

// A frame begun for `target`: what it waits for and its pace said again by the frame, if it still does.
static inline void mb_ios_wake_frame_begin(MBIosWake *w, double target) {
  w->wake_for = -1;
  w->paced_hz = 0;
  w->paced_at = -1;
  w->retry_unpaced = 0;
  w->building_for = target;
}

// Whether the run's wake is the paced frame's own: none asked before it (wake_after, the same frame or since).
static inline int mb_ios_wake_paced_owns(const MBIosWake *w) {
  return w->paced_hz > 0 && w->paced_at >= 0 && w->wake_for >= w->paced_at - 1e-6;
}

// Whether the link runs on, at the paced rate, after a frame that asked for no other (`want`): the frame paced and
// its wake the run's, the app seen.
static inline int mb_ios_wake_keeps_paced(const MBIosWake *w, int want, int background) {
  return !want && !background && w->wake_for >= 0 && mb_ios_wake_paced_owns(w);
}

// The frame built (its link `link_running`, as the frame ends): the timer armed for what it asked.
static inline int mb_ios_wake_frame_end(MBIosWake *w, double now, int want, int link_running, int background) {
  w->building_for = -1;
  // (a wake of its own asked sooner than the paced frame, in the same frame: that one is the display's first frame at
  // or past it, the pace let go of, not the paced link's next tick as much as a paced step after it)
  if (w->paced_hz > 0 && !mb_ios_wake_paced_owns(w)) {
    w->paced_hz = 0;
    w->paced_at = -1;
    w->retry_unpaced = 0;
  }
  return mb_ios_wake_rearm(w, now, link_running && mb_ios_wake_keeps_paced(w, want, background));
}

// The link stopped (nothing more to draw, the app gone to the background): the timer ahead of the wake again, a
// backstop it was (the link that would have ticked at it ticks no more) or none (come already, the link it woke stopped
// again too far from the wake), so the wake is never left with nothing to wake for it.
static inline int mb_ios_wake_link_stopped(MBIosWake *w, double now) { return mb_ios_wake_rearm(w, now, 0); }

enum {
  // a tick to draw at: a frame asked for, or the wake's (met: let go of, the timer with it)
  MB_IOS_TICK_DRAW = 1,
  // a tick to let go by, the link left running: the next or one soon after it is the wake's
  MB_IOS_TICK_WAIT = 0,
  // nothing for this tick: no wake, or one too far off to tick toward (the link is stopped, settling aside)
  MB_IOS_TICK_IDLE = 2,
  // a frame to draw (asked for, or the wake's come due) but the presenting queue busy: none built, the frame and its
  // wake kept for the first tick free (mb_ios_wake_tick_for)
  MB_IOS_TICK_BUSY = 3,
};

// A tick for the display's frame at `target`, `period_ms` after the tick's own (the link's step as it really ticks:
// the system may keep it at the display's rate whatever it was told), the link told link_hz: a frame waited for drawn
// on the first of the display's frames at or past its time, not when the timer happens to fire. Where the link really
// ticks at a paced rate its next tick is a whole paced step on: one nearer the wake than half of what that step adds
// past a display frame is the wake's, so one come a little early never puts the frame a whole step late. Where it
// ticks at the display's rate the wake (half a display frame short of the paced frame: mb_ios_wake_pace) is met by
// the first frame at or past it, none early: a paced cycle never drawn twice as often as it asked. A link not paced but woken far from the wake (asked for a frame
// since, let go of) is no reason to tick at the display's rate till then: idle, stopped, the timer bringing it back.
// `busy`: the presenting queue still holds the frame handed over (mb_render_present_busy_of): a frame due now would
// only take its place. It is not drawn (MB_IOS_TICK_BUSY): a frame asked for stays asked for; a wake come due stays
// the wake, its time and pace kept, so a frame drawn later is never drawn before its time nor stripped of its pace; a
// paced one has its link told the display's rate (retry_unpaced) and its backstop let go of, so it comes at the first
// refresh free, not a paced step on (the link, far from the wake, stopped till the timer ahead of it as ever).
static inline int mb_ios_wake_tick_for(MBIosWake *w, double target, double period_ms, int want, int busy) {
  if (want) return busy ? MB_IOS_TICK_BUSY : MB_IOS_TICK_DRAW;
  if (w->wake_for < 0) return MB_IOS_TICK_IDLE;
  double early = 0;
  if (w->link_hz > 0 && period_ms > 1.5 * w->display_frame_ms)
    early = 0.5 * fmax(0.0, fmin(period_ms, 1000.0 / w->link_hz) - w->display_frame_ms);
  if (target >= w->wake_for - early) {
    if (busy) {
      if (w->paced_hz > 0) w->retry_unpaced = 1;
      if (w->timer_backstop) mb_ios_wake_timer(w, -1, 0);
      return MB_IOS_TICK_BUSY;
    }
    w->wake_for = -1;
    mb_ios_wake_timer(w, -1, 0);
    return MB_IOS_TICK_DRAW;
  }
  if (w->link_hz > 0 && w->timer_backstop) return MB_IOS_TICK_WAIT;
  if (w->wake_for - target <= 2.0 * w->display_frame_ms) return MB_IOS_TICK_WAIT;
  return MB_IOS_TICK_IDLE;
}

// A tick with the presenting queue free (mb_ios_wake_tick_for).
static inline int mb_ios_wake_tick(MBIosWake *w, double target, double period_ms, int want) {
  return mb_ios_wake_tick_for(w, target, period_ms, want, 0);
}

// Whether a tick asks the presenting queue whether it is busy (mb_render_present_busy_of): only where a frame could
// be due (one asked for, a wake waited for, the host's own frames of a slide), so an idle settle tick asks nothing;
// never in a scripted run, whose every frame is its step's.
static inline int mb_ios_wake_checks_busy(const MBIosWake *w, int want, int drive_on, int scripted) {
  return !scripted && (want || w->wake_for >= 0 || drive_on);
}

enum {
  // the host's frame of a slide (self_drive) presented (mb_render_drive_present); past its end, the app's frame drawn
  // instead (MB_IOS_STEP_DRAW's path, the drive stopped and a frame asked for)
  MB_IOS_STEP_DRIVE = 0,
  // the host's frames on, the presenting queue busy: none presented, the next refresh's at its own time
  MB_IOS_STEP_BUSY_DRIVE = 1,
  // a frame due, the presenting queue busy: none built (MB_IOS_TICK_BUSY)
  MB_IOS_STEP_BUSY = 2,
  // a tick let go by, the link left running (MB_IOS_TICK_WAIT)
  MB_IOS_STEP_WAIT = 3,
  // the app's frame drawn
  MB_IOS_STEP_DRAW = 4,
  // nothing to draw: an adaptive settle step, or the link stopped
  MB_IOS_STEP_IDLE = 5,
};

// What a tick does (mb_ios_wake_tick_plan), the host doing only that: `action` (MB_IOS_STEP_*), and before it the
// host's frames ended (`stop_drive`), a frame asked for (`set_want`), the wake's timer set again where it moved
// (`sync_timer`), the link told its rate again (`rate_again`).
typedef struct MBIosTickPlan {
  int action;
  int stop_drive;
  int set_want;
  int sync_timer;
  int rate_again;
} MBIosTickPlan;

// The tick for the display's frame at `target` (mb_ios_wake_tick_for), with the host's frames of a slide `drive_on`
// (read once as the tick begins) and the presenting queue `busy`: the app drawing this one instead (its frame asked
// for, a wake come due, held back or not) ends the host's frames, whatever it presents; otherwise they go on, drawn
// here alone, the app asleep.
static inline MBIosTickPlan mb_ios_wake_tick_plan(MBIosWake *w, double target, double period_ms, int want, int drive_on,
                                                  int busy) {
  MBIosTickPlan p = {MB_IOS_STEP_IDLE, 0, 0, 0, 0};
  int t = mb_ios_wake_tick_for(w, target, period_ms, want, busy);
  int app_claims = want || t == MB_IOS_TICK_DRAW || t == MB_IOS_TICK_BUSY;
  if (drive_on && app_claims) p.stop_drive = 1;
  if (drive_on && !app_claims) {
    p.action = busy ? MB_IOS_STEP_BUSY_DRIVE : MB_IOS_STEP_DRIVE;
    return p;
  }
  if (t == MB_IOS_TICK_BUSY) {
    // (held back: the wake's timer as the tick left it, the link at the rate it says, a held paced frame's the
    // display's)
    p.action = MB_IOS_STEP_BUSY;
    p.sync_timer = 1;
    p.rate_again = 1;
    return p;
  }
  if (t == MB_IOS_TICK_WAIT) {
    p.action = MB_IOS_STEP_WAIT;
    return p;
  }
  if (t == MB_IOS_TICK_DRAW) {
    p.action = MB_IOS_STEP_DRAW;
    // (the wake's frame: its timer let go of, a frame asked for)
    if (!want) {
      p.sync_timer = 1;
      p.set_want = 1;
    }
    return p;
  }
  p.action = MB_IOS_STEP_IDLE;
  return p;
}

enum {
  // the link left running: another frame asked for
  MB_IOS_AFTER_KEEP = 0,
  // the link left running, told its rate now (a paced frame's next tick the wake's; the host's frames after it)
  MB_IOS_AFTER_RATE = 1,
  // nothing more asked: the link stopped unless adaptive glass is still settling (asked by the host only then, never
  // after a paced or driven frame: the query takes the presenting lock the frame just handed over holds)
  MB_IOS_AFTER_IDLE = 2,
};

// What the link does after the app's frame is drawn, `want` another, the host's frames `drive_on` (as the frame left
// them: the app may hand them over in it), the app in the `background` or not.
static inline int mb_ios_wake_after_draw(const MBIosWake *w, int want, int drive_on, int background) {
  if (mb_ios_wake_keeps_paced(w, want, background)) return MB_IOS_AFTER_RATE;
  if (drive_on && !want) return MB_IOS_AFTER_RATE;
  if (want) return MB_IOS_AFTER_KEEP;
  return MB_IOS_AFTER_IDLE;
}

enum {
  // nothing armed (a fire of an arming since stopped)
  MB_IOS_FIRE_NONE = 0,
  // the link to be woken (or, in the background, the wake let go of)
  MB_IOS_FIRE_WAKE = 1,
  // come before its time (a fire of an arming since moved later): the timer set again for its own
  MB_IOS_FIRE_AGAIN = 2,
};

// The wake's timer come at `now`.
static inline int mb_ios_wake_fired(MBIosWake *w, double now) {
  if (w->timer_at < 0) return MB_IOS_FIRE_NONE;
  if (now < w->timer_at - 1.0) return MB_IOS_FIRE_AGAIN;
  mb_ios_wake_timer(w, -1, 0);
  return MB_IOS_FIRE_WAKE;
}

// The wake let go of (its timer come with the app in the background: a frame asked for as it comes back instead).
static inline void mb_ios_wake_drop(MBIosWake *w) {
  w->wake_for = -1;
  w->retry_unpaced = 0;
  mb_ios_wake_timer(w, -1, 0);
}
