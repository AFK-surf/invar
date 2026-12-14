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
  // when the wake's timer comes, or -1: two display frames ahead of the wake, or a paced step after it (backstop)
  double timer_at;
  int timer_backstop;
  // changed with every arming or disarming of the timer: a fire of an earlier arming finds it moved
  uint64_t timer_seq;
} MBIosWake;

#define MB_IOS_WAKE_INIT {-1, -1, 1000.0 / 120.0, 0, -1, -1, -1, 0, 0}

// The display's top rate (frames a second; 0 unknown: the link's own period, `period_ms`, stands for it).
static inline void mb_ios_wake_display(MBIosWake *w, double top_hz, double period_ms) {
  if (top_hz > 0) w->display_frame_ms = 1000.0 / top_hz;
  else if (period_ms > 0) w->display_frame_ms = period_ms;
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
  if (paced_link && w->paced_hz > 0) return mb_ios_wake_timer(w, w->wake_for + 1000.0 / w->paced_hz, 1);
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
}

// A frame begun for `target`: what it waits for and its pace said again by the frame, if it still does.
static inline void mb_ios_wake_frame_begin(MBIosWake *w, double target) {
  w->wake_for = -1;
  w->paced_hz = 0;
  w->paced_at = -1;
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
};

// A tick for the display's frame at `target`, `period_ms` after the tick's own (the link's step as it really ticks:
// the system may keep it at the display's rate whatever it was told), the link told link_hz: a frame waited for drawn
// on the first of the display's frames at or past its time, not when the timer happens to fire. Where the link really
// ticks at a paced rate its next tick is a whole paced step on: one nearer the wake than half of what that step adds
// past a display frame is the wake's, so one come a little early never puts the frame a whole step late. Where it
// ticks at the display's rate the wake (half a display frame short of the paced frame: mb_ios_wake_pace) is met by
// the first frame at or past it, none early: a paced cycle never drawn twice as often as it asked. A link not paced but woken far from the wake (asked for a frame
// since, let go of) is no reason to tick at the display's rate till then: idle, stopped, the timer bringing it back.
static inline int mb_ios_wake_tick(MBIosWake *w, double target, double period_ms, int want) {
  if (want) return MB_IOS_TICK_DRAW;
  if (w->wake_for < 0) return MB_IOS_TICK_IDLE;
  double early = 0;
  if (w->link_hz > 0 && period_ms > 1.5 * w->display_frame_ms)
    early = 0.5 * fmax(0.0, fmin(period_ms, 1000.0 / w->link_hz) - w->display_frame_ms);
  if (target >= w->wake_for - early) {
    w->wake_for = -1;
    mb_ios_wake_timer(w, -1, 0);
    return MB_IOS_TICK_DRAW;
  }
  if (w->link_hz > 0 && w->timer_backstop) return MB_IOS_TICK_WAIT;
  if (w->wake_for - target <= 2.0 * w->display_frame_ms) return MB_IOS_TICK_WAIT;
  return MB_IOS_TICK_IDLE;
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
  mb_ios_wake_timer(w, -1, 0);
}
