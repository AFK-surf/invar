// ios_wake.h against a display of its own: a display link ticking on the display's frames at the rate it was told,
// the wake's one timer, the app's frames, the presenting queue (busy or not: mb_render_present_busy_of), the host's
// own frames of a slide (self_drive), and ios_app.m's tick, drawFor, requestFrame, link_rate, link_stop and timer
// handler doing what ios_wake.h says, line for line. Counted: ticks, frames, timer fires, and timers armed for a time
// already come (each a wakeup at once: the 20 Hz paced storm the lead of two link periods made).
//   cc -std=c11 -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/ios_wake_test.c -lm
//     -o target/ios_wake_test && target/ios_wake_test
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "frame_late.h"
#include "ios_wake.h"

static int failed;
#define CHECK(c, ...)                                         \
  do {                                                        \
    if (!(c)) {                                               \
      failed++;                                               \
      fprintf(stderr, "%s:%d: failed: %s: ", __FILE__, __LINE__, #c); \
      fprintf(stderr, __VA_ARGS__);                           \
      fprintf(stderr, "\n");                                  \
    }                                                         \
  } while (0)

enum { APP_IDLE, APP_PACED, APP_WAKE, APP_MIXED_WAKE_FIRST, APP_MIXED_PACE_FIRST, APP_CONTINUOUS };
#define MOST_FRAMES 4096

typedef struct Sim {
  MBIosWake w;
  double top;       // the display's top rate (Hz)
  double vsync;     // its frame (ms)
  double now;
  // the display link: paused, its last tick's display frame, and the rate it was told (wk.link_hz, as link_rate says)
  int paused;
  long last_k;
  int want;
  int background;
  int settle_left;     // adaptive settling steps left (mb_render_adaptive_step)
  int rate_kept;       // the system ticks the link at the display's rate whatever it was told (ProMotion raised)
  double last_settle;  // ios_app.m's last_settle_ms
  // the wake's timer as the host set it (wake_timer_set): when it fires, or -1
  double timer;
  uint64_t timer_seq;
  // Low Power Mode, and the range the link was last told (link_rate)
  int low_power;
  MBIosRateRange last_range;
  int ranges_told;
  // the presenting queue busy (mb_render_present_busy_of(0)): always, or till `busy_until`
  int present_busy;
  double busy_until;
  // the host's frames of a slide (self_drive) on, till `drive_until`; a scripted run
  int drive_on;
  double drive_until;
  int script;
  // ios_app.m's last_target and frame_late
  double last_target;
  double frame_late;
  int last_motion_paced;
  // the app: what each frame asks
  int app;
  double app_hz, app_wake_ms;
  int paced_left;       // APP_PACED: frames still paced, then `then`
  int then;
  // counted
  int ticks, frames, fires, fire_wakes, instant_arms, waits;
  int deferred, drive_presents;
  double frame_at[MOST_FRAMES];
  int frame_paced[MOST_FRAMES];
} Sim;

static void sim_init(Sim *s, double top) {
  memset(s, 0, sizeof *s);
  MBIosWake w = MB_IOS_WAKE_INIT;
  s->w = w;
  s->top = top;
  s->vsync = 1000.0 / top;
  s->now = 1000.0;
  s->paused = 1;
  s->last_k = -1;
  s->last_settle = -1;
  s->timer = -1;
  s->busy_until = -1;
  s->last_target = -1;
}

static int present_busy(const Sim *s) { return s->present_busy || s->now < s->busy_until; }

// wake_timer_sync / wake_timer_set: the one timer set again where the arming changed
static void timer_sync(Sim *s) {
  if (s->timer_seq == s->w.timer_seq) return;
  s->timer_seq = s->w.timer_seq;
  if (s->w.timer_at >= 0 && s->w.timer_at <= s->now + 0.5) s->instant_arms++;
  s->timer = s->w.timer_at < 0 ? -1 : fmax(s->w.timer_at, s->now);
}

// link_rate: told where the pace, the screen's top rate or Low Power Mode changed
static void link_rate(Sim *s) {
  if (mb_ios_wake_link_rate(&s->w, (int)s->top, s->low_power, &s->last_range)) s->ranges_told++;
}
static void link_stop(Sim *s) {
  s->paused = 1;
  link_rate(s);
  if (mb_ios_wake_link_stopped(&s->w, s->now)) timer_sync(s);
}

static void request_frame(Sim *s) {
  s->want = 1;
  mb_ios_wake_frame_asked(&s->w);
  if (s->background) {
    link_stop(s);
    return;
  }
  link_rate(s);
  s->paused = 0;
}

static void wake_after(Sim *s, double ms) {
  int r = mb_ios_wake_ask(&s->w, s->now, ms);
  if (r & MB_IOS_ASK_ARMED) timer_sync(s);
  if (r & MB_IOS_ASK_UNPACED) {
    if (s->w.timer_at > s->now + 1.0 && !s->want && s->settle_left == 0) link_stop(s);
    else link_rate(s);
  }
}

static void frames_paced(Sim *s, double hz) {
  if (!mb_ios_wake_pace(&s->w, s->now, s->top, hz, !s->want)) request_frame(s);
}

// the app's frame (mb_cb.frame): it takes 2 ms to build
static void app_frame(Sim *s) {
  if (s->frames < MOST_FRAMES) s->frame_at[s->frames] = s->w.building_for;
  s->frames++;
  if (s->app == APP_PACED) {
    if (s->paced_left > 0) {
      s->paced_left--;
      frames_paced(s, s->app_hz);
    } else {
      s->app = s->then;  // (this frame what comes after the cycle asks)
    }
  }
  if (s->app == APP_CONTINUOUS) {
    request_frame(s);
  } else if (s->app == APP_WAKE) {
    wake_after(s, s->app_wake_ms);
  } else if (s->app == APP_MIXED_WAKE_FIRST || s->app == APP_MIXED_PACE_FIRST) {
    // (once: a wake of its own `app_wake_ms` on and the pace, in this order; the frames after it ask nothing)
    if (s->app == APP_MIXED_PACE_FIRST) frames_paced(s, s->app_hz);
    wake_after(s, s->app_wake_ms);
    if (s->app == APP_MIXED_WAKE_FIRST) frames_paced(s, s->app_hz);
    s->app = APP_IDLE;
  }
  s->now += 2.0;
}

static void draw_for(Sim *s, double target) {
  if (s->background) {
    s->want = 1;
    return;
  }
  s->want = 0;
  mb_ios_wake_frame_begin(&s->w, target);
  app_frame(s);
  if (mb_ios_wake_frame_end(&s->w, s->now, s->want, !s->paused, 0)) timer_sync(s);
}

static void tick(Sim *s, double target, double period) {
  s->ticks++;
  if (s->background) {
    if (s->drive_on) {
      s->drive_on = 0;
      s->want = 1;
    }
    link_stop(s);
    s->last_target = -1;
    s->last_settle = -1;
    return;
  }
  double stamp = target - period;  // (the link's timestamp: its tick's display frame)
  mb_ios_wake_display(&s->w, s->top, target - s->now);
  link_rate(s);
  int busy = mb_ios_wake_checks_busy(&s->w, s->want, s->drive_on, s->script) && present_busy(s);
  MBIosTickPlan plan = mb_ios_wake_tick_plan(&s->w, target, period, s->want, s->drive_on, busy);
  if (plan.stop_drive) s->drive_on = 0;
  switch (plan.action) {
  case MB_IOS_STEP_BUSY_DRIVE:
    s->deferred++;
    return;
  case MB_IOS_STEP_DRIVE:
    s->frame_late = mb_frame_late_from_target(s->last_target, stamp);
    if (target < s->drive_until - 1.0e-6) {  // (mb_render_drive_present: groups.h's mb_drive_due)
      s->drive_presents++;
      s->last_target = target;
      s->last_settle = -1;
      return;
    }
    s->drive_on = 0;
    s->want = 1;
    break;
  case MB_IOS_STEP_BUSY:
    s->deferred++;
    if (plan.sync_timer) timer_sync(s);
    if (plan.rate_again) link_rate(s);
    return;
  case MB_IOS_STEP_WAIT:
    s->waits++;
    s->last_target = -1;
    return;
  case MB_IOS_STEP_IDLE:
    s->last_target = -1;
    if (s->last_settle >= 0 && target - s->last_settle < 15.0) {
      if (s->settle_left > 0) return;
      link_stop(s);
      s->last_settle = -1;
      return;
    }
    if (s->settle_left > 0) {
      s->settle_left--;
      s->last_settle = target;
      return;
    }
    link_stop(s);
    s->last_settle = -1;
    return;
  default:  // MB_IOS_STEP_DRAW
    if (plan.sync_timer) timer_sync(s);
    if (plan.set_want) s->want = 1;
    break;
  }
  s->frame_late = mb_frame_late_from_target(s->last_target, stamp);
  s->last_motion_paced = s->w.paced_hz > 0;  // (mb_render_frame_motion's paced)
  if (s->frames < MOST_FRAMES) s->frame_paced[s->frames] = s->last_motion_paced;
  draw_for(s, target);
  s->last_target = mb_frame_late_next(s->want, target);
  s->last_settle = -1;
  int after = mb_ios_wake_after_draw(&s->w, s->want, s->drive_on, s->background);
  if (after == MB_IOS_AFTER_RATE) link_rate(s);
  else if (after == MB_IOS_AFTER_IDLE && s->settle_left == 0) link_stop(s);
}

// the wake's timer's handler
static void fire(Sim *s) {
  s->fires++;
  s->timer = -1;
  int f = mb_ios_wake_fired(&s->w, s->now);
  if (f == MB_IOS_FIRE_AGAIN) {
    s->timer_seq = s->w.timer_seq - 1;
    timer_sync(s);
    return;
  }
  s->timer_seq = s->w.timer_seq;
  if (f != MB_IOS_FIRE_WAKE) return;
  s->fire_wakes++;
  if (s->background) {
    mb_ios_wake_drop(&s->w);
    s->timer_seq = s->w.timer_seq;
    s->want = 1;
    s->paused = 1;
  } else {
    s->paused = 0;
  }
}

// The display link's next tick: the first display frame after now (and after its last tick) a whole number of the
// told rate's steps on the display's frames, its target the frame a step after it.
static double next_tick(const Sim *s, double *target) {
  if (s->paused) return INFINITY;
  long step = s->w.link_hz > 0 && !s->rate_kept ? lround(s->top / s->w.link_hz) : 1;
  if (step < 1) step = 1;
  long k = (long)floor(s->now / s->vsync) + 1;
  if (k <= s->last_k) k = s->last_k + 1;
  while (k % step) k++;
  *target = (double)(k + step) * s->vsync;
  return (double)k * s->vsync;
}

static void run_until(Sim *s, double end) {
  for (;;) {
    double target = 0, t = next_tick(s, &target), f = s->timer >= 0 ? s->timer : INFINITY;
    double at = fmin(t, f);
    if (at > end) {
      s->now = fmax(s->now, end);
      return;
    }
    if (f <= t) {
      s->now = fmax(s->now, f);
      fire(s);
    } else {
      s->last_k = lround(t / s->vsync);
      s->now = fmax(s->now, t + 0.3);
      tick(s, target, target - t);
    }
  }
}

typedef struct {
  int ticks, frames, fires, fire_wakes, instant_arms;
} Counts;
static Counts counts(const Sim *s) {
  Counts c = {s->ticks, s->frames, s->fires, s->fire_wakes, s->instant_arms};
  return c;
}

// 1. A 20 Hz paced cycle for a second: 20 frames a paced step apart, one tick each, no timer fired, none armed for a
// time come already; the link told 20 Hz and left running, the timer only a backstop after the wake.
static void test_paced_second(double top) {
  Sim s;
  sim_init(&s, top);
  s.app = APP_PACED;
  s.app_hz = 20;
  s.paced_left = 1000000;
  request_frame(&s);
  run_until(&s, 1200.0);  // (settled into the pace)
  Counts c0 = counts(&s);
  int f0 = s.frames;
  run_until(&s, 2200.0);
  Counts c = counts(&s);
  int frames = c.frames - c0.frames, ticks = c.ticks - c0.ticks;
  CHECK(frames == 20, "%.0f Hz display: %d frames in a second at 20 Hz", top, frames);
  CHECK(ticks == 20, "%.0f Hz display: %d ticks for %d frames", top, ticks, frames);
  CHECK(c.fires == c0.fires && c.fires == 0, "%.0f Hz display: %d timer fires", top, c.fires);
  CHECK(c.instant_arms == 0, "%.0f Hz display: %d timers armed for a time come already", top, c.instant_arms);
  for (int i = f0 + 1; i < s.frames && i < MOST_FRAMES; i++)
    CHECK(fabs(s.frame_at[i] - s.frame_at[i - 1] - 50.0) < 0.01, "frame %d %.2f ms after the one before", i,
          s.frame_at[i] - s.frame_at[i - 1]);
  CHECK(s.w.link_hz == 20.0 && !s.paused, "link at %.1f Hz, paused %d", s.w.link_hz, s.paused);
  CHECK(s.w.timer_backstop && s.w.timer_at == s.w.wake_for + 50.0, "timer at %.2f for the wake at %.2f (backstop %d)",
        s.w.timer_at, s.w.wake_for, s.w.timer_backstop);
  printf("ios_wake_test: paced_second ok (%.0f Hz display: %d frames, %d ticks, %d timer fires, %d armed at once)\n",
         top, frames, ticks, c.fires - c0.fires, c.instant_arms);
}

// 2. A paced cycle ended by a frame that asks only a wake a minute on: that frame's pace let go of, the link stopped
// as it ends (told the display's rate again), no tick for the minute, the timer two display frames ahead of the wake,
// and the wake's frame the first display frame at or past it.
static void test_paced_then_minute(double top) {
  Sim s;
  sim_init(&s, top);
  s.app = APP_PACED;
  s.app_hz = 20;
  s.paced_left = 10;
  s.then = APP_WAKE;
  s.app_wake_ms = 60000.0;
  request_frame(&s);
  run_until(&s, 1000.0 + 11 * 50.0 + 20.0);
  CHECK(s.frames == 11, "%d frames: 10 paced and the one that asks the minute", s.frames);
  double wake = s.w.wake_for, last = s.frame_at[10];
  CHECK(fabs(wake - (last + 60000.0)) < 0.01, "wake at %.2f, the frame at %.2f", wake, last);
  CHECK(s.w.paced_hz == 0 && s.w.link_hz == 0, "paced %.1f, link told %.1f", s.w.paced_hz, s.w.link_hz);
  CHECK(s.paused, "the link left running after the frame that asked only the minute");
  double dfm = 1000.0 / top;
  CHECK(!s.w.timer_backstop && fabs(s.w.timer_at - (wake - 2.0 * dfm)) < 0.01, "timer at %.2f, the wake at %.2f",
        s.w.timer_at, wake);
  Counts c0 = counts(&s);
  run_until(&s, wake - 2.0 * dfm - 0.01);
  Counts c1 = counts(&s);
  CHECK(c1.ticks == c0.ticks && c1.fires == c0.fires && c1.frames == c0.frames,
        "in the minute: %d ticks, %d fires, %d frames", c1.ticks - c0.ticks, c1.fires - c0.fires,
        c1.frames - c0.frames);
  s.app = APP_IDLE;
  run_until(&s, wake + 3.0 * dfm);
  Counts c2 = counts(&s);
  CHECK(c2.fire_wakes == c1.fire_wakes + 1 && c2.fires == c1.fires + 1, "%d timer fires at the wake",
        c2.fires - c1.fires);
  CHECK(c2.frames == c1.frames + 1, "%d frames at the wake", c2.frames - c1.frames);
  double at = s.frame_at[c2.frames - 1];
  CHECK(at >= wake && at - wake < dfm + 0.01, "the wake's frame for %.2f, the wake %.2f", at, wake);
  CHECK(c2.ticks - c1.ticks <= 3, "%d ticks for the wake's frame", c2.ticks - c1.ticks);
  CHECK(c2.instant_arms == 0, "%d timers armed for a time come already", c2.instant_arms);
  CHECK(s.paused && s.w.wake_for < 0 && s.w.timer_at < 0, "after the wake: paused %d, wake %.2f, timer %.2f",
        s.paused, s.w.wake_for, s.w.timer_at);
  printf("ios_wake_test: paced_then_minute ok (%.0f Hz display: 0 ticks in the minute, the timer %.2f ms ahead, the "
         "frame %.2f ms past the wake in %d ticks)\n",
         top, 2.0 * dfm, at - wake, c2.ticks - c1.ticks);
}

// 3. Wakes asked: the earliest kept, one asked later never takes its place, each arming a new one (a fire of the one
// before, come at its old time, wakes nothing); inside a frame, armed as the frame ends; a frame asked for (requestFrame)
// takes the paced rate back at once.
static void test_wake_asks(void) {
  Sim s;
  sim_init(&s, 120);
  double dfm = 1000.0 / 120;
  wake_after(&s, 500);
  uint64_t q500 = s.w.timer_seq;
  CHECK(s.w.wake_for == 1500 && fabs(s.w.timer_at - (1500 - 2 * dfm)) < 0.01, "wake %.2f timer %.2f", s.w.wake_for,
        s.w.timer_at);
  wake_after(&s, 300);
  uint64_t q300 = s.w.timer_seq;
  CHECK(s.w.wake_for == 1300 && q300 != q500, "earlier: wake %.2f, arming %llu after %llu", s.w.wake_for,
        (unsigned long long)q300, (unsigned long long)q500);
  wake_after(&s, 800);
  CHECK(s.w.wake_for == 1300 && s.w.timer_seq == q300, "later: wake %.2f, arming %llu", s.w.wake_for,
        (unsigned long long)s.w.timer_seq);
  // (the timer moved later meanwhile, a fire of its earlier arming already on its way: wakes nothing, set again)
  s.w.wake_for = 1400;
  mb_ios_wake_rearm(&s.w, s.now, 0);
  CHECK(s.w.timer_seq != q300, "moved later: a new arming");
  s.now = 1300 - 2 * dfm;
  CHECK(mb_ios_wake_fired(&s.w, s.now) == MB_IOS_FIRE_AGAIN && s.w.timer_at >= 0, "an early fire woke the link");
  s.now = 1400 - 2 * dfm;
  CHECK(mb_ios_wake_fired(&s.w, s.now) == MB_IOS_FIRE_WAKE && s.w.timer_at < 0, "the fire at its time");
  CHECK(mb_ios_wake_fired(&s.w, s.now) == MB_IOS_FIRE_NONE, "fired twice");

  // inside a frame: the earliest kept, nothing armed till the frame ends
  sim_init(&s, 120);
  mb_ios_wake_frame_begin(&s.w, 2000);
  uint64_t q0 = s.w.timer_seq;
  wake_after(&s, 400);
  wake_after(&s, 100);
  wake_after(&s, 250);
  CHECK(s.w.wake_for == 2100 && s.w.timer_seq == q0, "in a frame: wake %.2f, armed %d", s.w.wake_for,
        s.w.timer_seq != q0);
  CHECK(mb_ios_wake_frame_end(&s.w, s.now, 0, 0, 0) && fabs(s.w.timer_at - (2100 - 2 * dfm)) < 0.01,
        "armed as it ends: %.2f", s.w.timer_at);

  // a frame asked for in a paced cycle: the next display frame drawn, the link at the display's rate again
  sim_init(&s, 120);
  s.app = APP_PACED;
  s.app_hz = 20;
  s.paced_left = 1000000;
  request_frame(&s);
  run_until(&s, 1500.0);
  CHECK(s.w.link_hz == 20 && s.w.paced_hz == 20, "paced: link %.1f", s.w.link_hz);
  s.now += 7.0;
  s.app = APP_IDLE;
  int f0 = s.frames;
  double asked = s.now;
  request_frame(&s);
  CHECK(s.w.paced_hz == 0 && s.w.link_hz == 0 && !s.paused, "asked: paced %.1f link %.1f", s.w.paced_hz,
        s.w.link_hz);
  run_until(&s, asked + 2 * dfm + 0.5);
  CHECK(s.frames == f0 + 1 && s.frame_at[f0] - asked <= 2 * dfm + 0.01, "the frame asked for at %.2f, %.2f ms on",
        s.frame_at[f0], s.frame_at[f0] - asked);
  run_until(&s, asked + 200);
  CHECK(s.paused && s.w.timer_at < 0 && s.w.wake_for < 0, "after: paused %d timer %.2f", s.paused, s.w.timer_at);
  printf("ios_wake_test: wake_asks ok\n");
}

// 4. In the background: a paced cycle's link stopped by its tick, never started again by the wake's timer (the wake
// let go of as it fires, a frame asked for as the app comes back), nor by a frame asked for.
static void test_background(void) {
  Sim s;
  sim_init(&s, 120);
  s.app = APP_PACED;
  s.app_hz = 20;
  s.paced_left = 1000000;
  request_frame(&s);
  run_until(&s, 1500.0);
  s.background = 1;
  run_until(&s, 1600.0);
  CHECK(s.paused, "paced link left running in the background");
  CHECK(!s.w.timer_backstop, "backstop left for a link stopped");
  Counts c0 = counts(&s);
  request_frame(&s);
  CHECK(s.paused, "a frame asked for in the background started the link");
  run_until(&s, 60000.0);
  Counts c = counts(&s);
  CHECK(c.ticks == c0.ticks && c.frames == c0.frames, "in the background: %d ticks, %d frames", c.ticks - c0.ticks,
        c.frames - c0.frames);
  CHECK(s.w.wake_for < 0 && s.w.timer_at < 0 && s.want, "wake %.2f timer %.2f want %d", s.w.wake_for, s.w.timer_at,
        s.want);
  CHECK(c.fires - c0.fires <= 1, "%d timer fires in the background", c.fires - c0.fires);
  // back: the frame asked for drawn
  s.background = 0;
  s.app = APP_IDLE;
  request_frame(&s);
  run_until(&s, 60100.0);
  CHECK(s.frames == c.frames + 1 && s.paused, "back: %d frames, paused %d", s.frames - c.frames, s.paused);
  printf("ios_wake_test: background ok\n");
}

// 5. Adaptive glass settling after a frame that asks a wake far off: settled at 60 Hz at most (ios_app.m's cap), the
// link then stopped till the timer ahead of the wake.
static void test_settle_then_wake(void) {
  Sim s;
  sim_init(&s, 120);
  s.app = APP_WAKE;
  s.app_wake_ms = 2000;
  request_frame(&s);
  s.settle_left = 6;
  run_until(&s, 1100);
  s.app = APP_IDLE;
  double wake = s.w.wake_for;
  CHECK(wake > 2900, "wake %.2f", wake);
  run_until(&s, 1400);
  CHECK(s.settle_left == 0 && s.paused, "settling: %d left, paused %d", s.settle_left, s.paused);
  int t0 = s.ticks;
  CHECK(t0 <= 1 + 6 * 2 + 2, "%d ticks to settle 6 steps at 60 Hz", t0);
  run_until(&s, wake - 2 * 1000.0 / 120 - 0.01);
  CHECK(s.ticks == t0, "%d ticks before the wake's lead", s.ticks - t0);
  run_until(&s, wake + 20);
  CHECK(s.frames == 2, "%d frames", s.frames);
  printf("ios_wake_test: settle_then_wake ok\n");
}

// 6. The lead is the display's frame, never the paced link's step: two of those (100 ms at 20 Hz) are more than a
// paced wait (45.8 ms), every arming then a timer at once.
static void test_lead_is_display_frame(void) {
  MBIosWake w = MB_IOS_WAKE_INIT;
  mb_ios_wake_display(&w, 120, 50.0);
  CHECK(fabs(w.display_frame_ms - 1000.0 / 120) < 1e-9, "display frame %.3f", w.display_frame_ms);
  mb_ios_wake_display(&w, 0, 16.0);
  CHECK(w.display_frame_ms == 16.0, "no top rate: the link's period");
  mb_ios_wake_display(&w, 120, 50.0);
  mb_ios_wake_frame_begin(&w, 1000);
  CHECK(mb_ios_wake_pace(&w, 995, 120, 20, 1) && w.paced_hz == 20, "paced %.1f", w.paced_hz);
  CHECK(fabs(w.wake_for - (1000 + 5.5 * 1000 / 120)) < 1e-9, "wake %.3f", w.wake_for);
  mb_ios_wake_frame_end(&w, 997, 0, 0, 0);
  CHECK(w.timer_at > 997 + 1.0 && !w.timer_backstop, "link stopped: timer at %.2f", w.timer_at);
  // (no frame being built, a rate no slower than the display's, a frame asked for: not paced)
  MBIosWake v = MB_IOS_WAKE_INIT;
  CHECK(!mb_ios_wake_pace(&v, 0, 120, 20, 1), "paced outside a frame");
  mb_ios_wake_frame_begin(&v, 0);
  CHECK(!mb_ios_wake_pace(&v, 0, 120, 120, 1) && !mb_ios_wake_pace(&v, 0, 60, 90, 1) &&
            !mb_ios_wake_pace(&v, 0, 120, 20, 0) && v.paced_hz == 0,
        "paced where it cannot be");
  printf("ios_wake_test: lead_is_display_frame ok\n");
}

// 7. A wake asked outside the frames before a paced cycle's next (a touch's timer 15 ms on, the link ticking at 20 Hz):
// the pace let go of at once, the wake's frame the display's first at or past it, not the paced link's next tick.
static void test_earlier_wake_unpaces(void) {
  Sim s;
  sim_init(&s, 120);
  s.app = APP_PACED;
  s.app_hz = 20;
  s.paced_left = 100;
  request_frame(&s);
  run_until(&s, 1540);
  CHECK(s.w.link_hz == 20 && !s.paused, "paced: link %.1f paused %d", s.w.link_hz, s.paused);
  wake_after(&s, 15);
  double deadline = s.w.wake_for;
  int f0 = s.frames;
  CHECK(s.w.paced_hz == 0 && s.w.link_hz == 0, "after the wake: paced %.1f link %.1f", s.w.paced_hz, s.w.link_hz);
  run_until(&s, deadline + 1000.0 / 120);
  CHECK(s.frames > f0, "no frame by %.2f", deadline + 1000.0 / 120);
  double at = s.frames > f0 ? s.frame_at[f0] : -1;
  CHECK(at >= deadline && at - deadline < 1000.0 / 120 + 0.01, "the wake's frame %.2f ms past it", at - deadline);
  // (15 ms on is within the timer's lead, two display frames: it is armed for now, once, the link kept running)
  CHECK(s.instant_arms <= 1, "%d timers armed for a time come already", s.instant_arms);
  printf("ios_wake_test: earlier_wake_unpaces ok (the frame %.2f ms past the wake at %.2f)\n", at - deadline, deadline);
}

// 7b. One asked further on (200 ms, still before nothing paced comes: the cycle's pace let go of): the link stopped at
// once till the timer ahead of it, its frame the display's first at or past it.
static void test_earlier_far_wake_stops_link(void) {
  Sim s;
  sim_init(&s, 120);
  s.app = APP_PACED;
  s.app_hz = 20;
  s.paced_left = 100;
  request_frame(&s);
  run_until(&s, 1540);
  s.app = APP_IDLE;
  // (the paced wake moved later first, as a cycle with a longer step would have it: this one comes before it)
  s.w.wake_for += 400;
  mb_ios_wake_rearm(&s.w, s.now, 1);
  timer_sync(&s);
  wake_after(&s, 200);
  double deadline = s.w.wake_for;
  CHECK(s.paused && s.w.link_hz == 0 && s.w.paced_hz == 0, "paused %d link %.1f", s.paused, s.w.link_hz);
  int t0 = s.ticks, f0 = s.frames;
  run_until(&s, deadline - 2 * 1000.0 / 120 - 0.01);
  CHECK(s.ticks == t0, "%d ticks before the timer", s.ticks - t0);
  run_until(&s, deadline + 1000.0 / 120);
  CHECK(s.frames == f0 + 1 && s.frame_at[f0] >= deadline && s.frame_at[f0] - deadline < 1000.0 / 120 + 0.01,
        "the wake's frame %.2f ms past it", s.frame_at[f0] - deadline);
  printf("ios_wake_test: earlier_far_wake_stops_link ok\n");
}

// 8. A paced rate the system does not take (a ProMotion display kept at 120 Hz: touches, another layer's motion): the
// ticks at the display's rate, a paced cycle of 20, 30 or 60 still that many frames a second, not twice as many;
// and on a link that does tick at the rate told, 20 a second.
static void test_cadence(int kept, double hz) {
  Sim s;
  sim_init(&s, 120);
  s.rate_kept = kept;
  s.app = APP_PACED;
  s.app_hz = hz;
  s.paced_left = 1000000;
  request_frame(&s);
  run_until(&s, 1200.0);
  Counts c0 = counts(&s);
  run_until(&s, 2200.0);
  Counts c = counts(&s);
  int frames = c.frames - c0.frames;
  CHECK(frames == (int)hz, "%s, %.0f Hz asked: %d frames a second", kept ? "ticks at 120 Hz" : "ticks at the rate",
        hz, frames);
  CHECK(c.fires == 0 && c.instant_arms == 0, "%d fires, %d armed at once", c.fires, c.instant_arms);
  printf("ios_wake_test: cadence ok (%s, %.0f Hz asked: %d frames, %d ticks a second)\n",
         kept ? "the system keeps 120 Hz" : "the link at the rate told", hz, frames, c.ticks - c0.ticks);
}

// 9. A frame that asks both a wake of its own sooner than its paced frame and the pace, in either order (a touch's
// timer 10 ms on as a 20 Hz cycle goes on): the sooner wake the run's, the pace let go of, the link at the display's
// rate and the timer ahead of it, its frame the display's first at or past it, not the paced link's next tick.
static void test_mixed_frame(int pace_first) {
  MBIosWake w = MB_IOS_WAKE_INIT;
  mb_ios_wake_display(&w, 120, 50);
  mb_ios_wake_frame_begin(&w, 1500);
  if (pace_first) mb_ios_wake_pace(&w, 1492, 120, 20, 1);
  mb_ios_wake_ask(&w, 1492, 10);
  if (!pace_first) mb_ios_wake_pace(&w, 1492, 120, 20, 1);
  mb_ios_wake_frame_end(&w, 1494, 0, 1, 0);
  CHECK(w.wake_for == 1510 && w.paced_hz == 0 && !mb_ios_wake_keeps_paced(&w, 0, 0),
        "pace first %d: wake %.2f paced %.1f", pace_first, w.wake_for, w.paced_hz);
  // (the wake within the timer's lead of two display frames: armed for now)
  CHECK(!w.timer_backstop && fabs(w.timer_at - fmax(1510 - 2 * 1000.0 / 120, 1494)) < 0.01, "timer %.2f backstop %d",
        w.timer_at, w.timer_backstop);

  // on the display, the frame after a paced cycle's frames asking a wake 30 ms on and the pace: the wake's frame the
  // display's first at or past it
  Sim s;
  sim_init(&s, 120);
  s.app = APP_PACED;
  s.app_hz = 20;
  s.paced_left = 10;
  s.then = pace_first ? APP_MIXED_PACE_FIRST : APP_MIXED_WAKE_FIRST;
  s.app_wake_ms = 30;
  request_frame(&s);
  run_until(&s, 1000.0 + 10 * 50.0 + 20.0);
  int f0 = s.frames;
  double deadline = s.w.wake_for;
  CHECK(fabs(deadline - (s.frame_at[f0 - 1] + 30)) < 0.01 && s.w.paced_hz == 0 && s.paused,
        "pace first %d: wake %.2f after the frame at %.2f, paced %.1f, paused %d", pace_first, deadline,
        s.frame_at[f0 - 1], s.w.paced_hz, s.paused);
  run_until(&s, deadline + 1000.0 / 120);
  CHECK(s.frames == f0 + 1, "pace first %d: %d frames by the wake", pace_first, s.frames - f0);
  double at = s.frames > f0 ? s.frame_at[f0] : -1;
  CHECK(at >= deadline && at - deadline < 1000.0 / 120 + 0.01, "pace first %d: the wake's frame %.2f ms past it",
        pace_first, at - deadline);
  printf("ios_wake_test: mixed_frame ok (%s first: the wake's frame %.2f ms past it)\n",
         pace_first ? "the pace" : "the wake", at - deadline);
}

// 10. Paced twice in a frame: the sooner (the faster rate) kept, whichever came first.
static void test_paced_twice(void) {
  for (int order = 0; order < 2; order++) {
    MBIosWake w = MB_IOS_WAKE_INIT;
    mb_ios_wake_display(&w, 120, 1000.0 / 120);
    mb_ios_wake_frame_begin(&w, 1000);
    mb_ios_wake_pace(&w, 995, 120, order ? 30 : 20, 1);
    mb_ios_wake_pace(&w, 995, 120, order ? 20 : 30, 1);
    mb_ios_wake_frame_end(&w, 997, 0, 1, 0);
    CHECK(w.paced_hz == 30 && fabs(w.wake_for - (1000 + 3.5 * 1000 / 120)) < 1e-9 && mb_ios_wake_keeps_paced(&w, 0, 0),
          "order %d: paced %.1f wake %.3f", order, w.paced_hz, w.wake_for);
  }
  printf("ios_wake_test: paced_twice ok\n");
}

static int range_is(MBIosRateRange r, int def, float lo, float hi, float pref) {
  return r.is_default == def && r.min_hz == lo && r.max_hz == hi && r.pref_hz == pref;
}

// 11. The range the link is told, by the pace, the screen's own top rate (0: not in a window yet) and Low Power Mode:
// a ProMotion screen its top rate, 30 to 60 Hz in Low Power Mode; a 60 Hz screen the system's default either way; a
// screen not known yet as a 120 Hz one; a paced rate exactly, whatever the rest.
static void test_rate_range(void) {
  CHECK(range_is(mb_ios_desired_frame_rate_range(0, 120, 0), 0, 60, 120, 120), "120 Hz");
  CHECK(range_is(mb_ios_desired_frame_rate_range(0, 120, 1), 0, 30, 60, 60), "120 Hz, Low Power Mode");
  CHECK(range_is(mb_ios_desired_frame_rate_range(0, 80, 0), 0, 60, 80, 80), "80 Hz");
  CHECK(range_is(mb_ios_desired_frame_rate_range(0, 60, 0), 1, 0, 0, 0), "60 Hz");
  CHECK(range_is(mb_ios_desired_frame_rate_range(0, 60, 1), 1, 0, 0, 0), "60 Hz, Low Power Mode");
  CHECK(range_is(mb_ios_desired_frame_rate_range(0, 0, 0), 0, 60, 120, 120), "no screen yet");
  CHECK(range_is(mb_ios_desired_frame_rate_range(0, 0, 1), 0, 30, 60, 60), "no screen yet, Low Power Mode");
  CHECK(range_is(mb_ios_desired_frame_rate_range(0, -1, 0), 0, 60, 120, 120), "a screen read as -1");
  double paced[] = {20, 30};
  int screens[] = {0, 60, 120};
  for (int i = 0; i < 2; i++)
    for (int j = 0; j < 3; j++)
      for (int lp = 0; lp < 2; lp++) {
        float f = (float)paced[i];
        CHECK(range_is(mb_ios_desired_frame_rate_range(paced[i], screens[j], lp), 0, f, f, f),
              "paced %.0f on %d Hz, Low Power Mode %d", paced[i], screens[j], lp);
      }

  // told only where something changed
  MBIosWake w = MB_IOS_WAKE_INIT;
  MBIosRateRange r;
  CHECK(mb_ios_wake_link_rate(&w, 120, 0, &r) == 1 && range_is(r, 0, 60, 120, 120), "first");
  CHECK(mb_ios_wake_link_rate(&w, 120, 0, &r) == 0, "the same again");
  CHECK(mb_ios_wake_link_rate(&w, 120, 1, &r) == 1 && range_is(r, 0, 30, 60, 60), "Low Power Mode on");
  CHECK(mb_ios_wake_link_rate(&w, 120, 1, &r) == 0, "Low Power Mode on again");
  CHECK(mb_ios_wake_link_rate(&w, 120, 7, &r) == 0, "Low Power Mode said as another true");
  CHECK(mb_ios_wake_link_rate(&w, 120, 0, &r) == 1 && range_is(r, 0, 60, 120, 120), "Low Power Mode off");
  CHECK(mb_ios_wake_link_rate(&w, 60, 0, &r) == 1 && range_is(r, 1, 0, 0, 0), "moved to a 60 Hz screen");
  CHECK(mb_ios_wake_link_rate(&w, 120, 0, &r) == 1 && range_is(r, 0, 60, 120, 120), "back on the 120 Hz screen");
  w.paced_hz = 20;
  CHECK(mb_ios_wake_link_rate(&w, 120, 0, &r) == 1 && range_is(r, 0, 20, 20, 20), "paced 20");
  CHECK(mb_ios_wake_link_rate(&w, 120, 1, &r) == 1 && range_is(r, 0, 20, 20, 20), "paced 20, Low Power Mode");
  w.paced_hz = 30;
  CHECK(mb_ios_wake_link_rate(&w, 120, 1, &r) == 1 && range_is(r, 0, 30, 30, 30), "paced 30, Low Power Mode");
  w.paced_hz = 0;
  CHECK(mb_ios_wake_link_rate(&w, 120, 1, NULL) == 1 && w.link_hz == 0 && w.link_low_power == 1, "no out");

  // not in a window yet, then put in one: the range told again for its screen
  MBIosWake v = MB_IOS_WAKE_INIT;
  CHECK(mb_ios_wake_link_rate(&v, 0, 0, &r) == 1 && range_is(r, 0, 60, 120, 120), "no window");
  CHECK(mb_ios_wake_link_rate(&v, -5, 0, &r) == 0, "no window again (read as less than 0)");
  CHECK(mb_ios_wake_link_rate(&v, 60, 0, &r) == 1 && range_is(r, 1, 0, 0, 0), "in a window on a 60 Hz screen");
  MBIosWake u = MB_IOS_WAKE_INIT;
  CHECK(mb_ios_wake_link_rate(&u, 0, 1, &r) == 1 && range_is(r, 0, 30, 60, 60), "no window, Low Power Mode");
  CHECK(mb_ios_wake_link_rate(&u, 120, 1, &r) == 1 && range_is(r, 0, 30, 60, 60),
        "in a window on a 120 Hz screen, Low Power Mode");

  // on the display: the Sim's link told 30 to 60 Hz as Low Power Mode comes on, and back
  Sim s;
  sim_init(&s, 120);
  request_frame(&s);
  CHECK(range_is(s.last_range, 0, 60, 120, 120), "Sim: 120 Hz");
  s.low_power = 1;
  link_rate(&s);
  CHECK(range_is(s.last_range, 0, 30, 60, 60), "Sim: Low Power Mode");
  int told = s.ranges_told;
  link_rate(&s);
  CHECK(s.ranges_told == told, "Sim: told again with nothing changed");
  printf("ios_wake_test: rate_range ok\n");
}

// The display's next tick after now (its time), for a link at the display's rate.
static double next_vsync(const Sim *s) { return (floor(s->now / s->vsync) + 1) * s->vsync; }

// 12. Closed-loop presenting, frames asked one after another at 120 Hz: a tick whose presenting queue is busy builds
// no frame (the frame asked for kept, the link left running, last_target kept); the first tick after it draws, its
// lateness the refreshes it was held back.
static void test_busy_continuous(void) {
  Sim s;
  sim_init(&s, 120);
  s.app = APP_CONTINUOUS;
  request_frame(&s);
  run_until(&s, 1200.0);
  int f0 = s.frames;
  double lt0 = s.last_target, t1 = next_vsync(&s);
  CHECK(lt0 > 0 && s.want && !s.paused, "running: last_target %.2f want %d paused %d", lt0, s.want, s.paused);
  s.busy_until = t1 + s.vsync + 0.5;  // (two ticks)
  run_until(&s, t1 + s.vsync + 0.4);
  CHECK(s.frames == f0 && s.deferred == 2, "busy: %d frames, %d deferred", s.frames - f0, s.deferred);
  CHECK(s.want && !s.paused && s.last_target == lt0, "busy: want %d paused %d last_target %.2f (was %.2f)", s.want,
        s.paused, s.last_target, lt0);
  run_until(&s, t1 + 2 * s.vsync + 0.4);
  CHECK(s.frames == f0 + 1, "free: %d frames", s.frames - f0);
  CHECK(fabs(s.frame_late - 2 * s.vsync) < 0.01, "free: late %.2f ms, held back %.2f", s.frame_late, 2 * s.vsync);
  run_until(&s, t1 + 3 * s.vsync + 0.4);
  CHECK(s.frames == f0 + 2 && s.frame_late == 0, "after: %d frames, late %.2f", s.frames - f0, s.frame_late);
  // a script: never held back
  Sim c;
  sim_init(&c, 120);
  c.app = APP_CONTINUOUS;
  c.script = 1;
  c.present_busy = 1;
  request_frame(&c);
  run_until(&c, 1100.0);
  CHECK(c.deferred == 0 && c.frames >= 11, "scripted: %d deferred, %d frames", c.deferred, c.frames);
  printf("ios_wake_test: busy_continuous ok (held back 2 ticks, the next frame %.2f ms late)\n", 2 * s.vsync);
}

// 13. The host's frames of a slide (self_drive) with the presenting queue busy: none presented, none replaced, the
// slide kept on (link running, last_target kept); presented again once free, and one free past its end stops it, the
// app drawing its own frame.
static void test_busy_drive(void) {
  Sim s;
  sim_init(&s, 120);
  request_frame(&s);
  run_until(&s, 1020.0);
  CHECK(s.frames == 1 && s.paused, "%d frames, paused %d", s.frames, s.paused);
  // (the frame handed the slide over: the link kept running for it)
  s.drive_on = 1;
  s.drive_until = s.now + 100.0;
  s.paused = 0;
  run_until(&s, s.now + 30.0);
  int p0 = s.drive_presents;
  double lt0 = s.last_target, t1 = next_vsync(&s);
  CHECK(p0 >= 3 && lt0 > 0, "%d presented, last_target %.2f", p0, lt0);
  s.busy_until = t1 + s.vsync + 0.5;
  run_until(&s, t1 + s.vsync + 0.4);
  CHECK(s.drive_presents == p0 && s.deferred == 2, "busy: %d presented, %d deferred", s.drive_presents - p0,
        s.deferred);
  CHECK(s.drive_on && !s.paused && s.last_target == lt0 && s.frames == 1, "busy: drive %d paused %d last_target %.2f",
        s.drive_on, s.paused, s.last_target);
  run_until(&s, t1 + 2 * s.vsync + 0.4);
  CHECK(s.drive_presents == p0 + 1 && fabs(s.frame_late - 2 * s.vsync) < 0.01, "free: %d presented, late %.2f",
        s.drive_presents - p0, s.frame_late);
  // busy from before the end till past it: freed, the slide stopped, the app's frame drawn
  double end = s.drive_until;
  s.busy_until = end + 3 * s.vsync;
  run_until(&s, end + 2 * s.vsync);
  CHECK(s.drive_on && s.frames == 1, "busy past the end: drive %d, %d frames", s.drive_on, s.frames);
  run_until(&s, end + 6 * s.vsync);
  CHECK(!s.drive_on && s.frames == 2 && !s.want && s.paused, "after: drive %d, %d frames, want %d, paused %d",
        s.drive_on, s.frames, s.want, s.paused);
  CHECK(s.frame_at[1] > end, "the app's frame for %.2f, the end %.2f", s.frame_at[1], end);
  printf("ios_wake_test: busy_drive ok\n");
}

// 14. A wake (wake_after, a paced frame's) come due with the presenting queue busy: never lost, its frame drawn on the
// first tick free.
static void test_busy_wake(void) {
  Sim s;
  sim_init(&s, 120);
  s.app = APP_WAKE;
  s.app_wake_ms = 100;
  request_frame(&s);
  run_until(&s, 1010.0);
  s.app = APP_IDLE;
  double wake = s.w.wake_for;
  int f0 = s.frames;
  CHECK(f0 == 1 && wake > 1090, "%d frames, wake %.2f", f0, wake);
  s.busy_until = wake + 2 * s.vsync;
  run_until(&s, wake + 2 * s.vsync - 0.1);
  CHECK(s.frames == f0 && s.deferred >= 1 && s.w.wake_for == wake && !s.paused,
        "busy: %d frames, %d deferred, wake %.2f (was %.2f), paused %d", s.frames - f0, s.deferred, s.w.wake_for, wake,
        s.paused);
  run_until(&s, wake + 4 * s.vsync);
  CHECK(s.frames == f0 + 1 && s.frame_at[f0] >= wake + 2 * s.vsync - 0.01 && s.frame_at[f0] <= wake + 4 * s.vsync,
        "free: %d frames, the wake's frame for %.2f", s.frames - f0, s.frame_at[f0]);
  CHECK(s.paused && !s.want && s.w.wake_for < 0, "after: paused %d want %d", s.paused, s.want);
  CHECK(s.instant_arms == 0, "%d timers armed for a time come already", s.instant_arms);

  // A 20 Hz paced cycle whose link (at 20 Hz) ticks at the last frame's time `F` for the next paced frame, F + 50 (its
  // wake F + 45.83), the presenting queue busy then. Three ways on: busy a moment (1 ms: the frame just handed over),
  // busy past the paced frame's time, a frame asked for (a touch) before it.
  double held = -1;
  for (int way = 0; way < 3; way++) {
    Sim p;
    sim_init(&p, 120);
    p.app = APP_PACED;
    p.app_hz = 20;
    p.paced_left = 1000000;
    request_frame(&p);
    run_until(&p, 1500.0);
    int g0 = p.frames;
    double F = p.frame_at[g0 - 1], W = p.w.wake_for;
    CHECK(p.w.link_hz == 20 && fabs(W - (F + 5.5 * p.vsync)) < 0.01 && F > 1500 && F <= 1550,
          "way %d: link %.1f, the frame at %.2f, its wake %.2f", way, p.w.link_hz, F, W);
    p.busy_until = way == 1 ? F + 55.0 : F + 1.0;
    if (way == 2) {
      run_until(&p, F + 10.0);
      CHECK(p.frames == g0 && p.w.wake_for == W && p.w.paced_hz == 20 && p.w.retry_unpaced,
            "way 2 held: %d frames, wake %.2f, paced %.1f, retry %d", p.frames - g0, p.w.wake_for, p.w.paced_hz,
            p.w.retry_unpaced);
      p.app = APP_IDLE;
      request_frame(&p);
      run_until(&p, F + 30.0);
      CHECK(p.frames == g0 + 1 && fabs(p.frame_at[g0] - (F + 3 * p.vsync)) < 0.01 && p.frame_paced[g0] == 0,
            "way 2: %d frames, the frame asked for at %.2f (F + %.2f), paced %d", p.frames - g0, p.frame_at[g0],
            p.frame_at[g0] - F, p.frame_paced[g0]);
      CHECK(p.instant_arms == 0, "way 2: %d timers armed for a time come already", p.instant_arms);
      continue;
    }
    // (a tick's frame is for the display frame after it: the tick for F + 50 comes at F + 41.67)
    double want_at = way == 0 ? F + 50.0 : F + 8 * p.vsync;
    run_until(&p, want_at - p.vsync - 0.1);
    CHECK(p.frames == g0 && p.w.wake_for == W && p.w.paced_hz == 20,
          "way %d: %d frames before its time, wake %.2f, paced %.1f", way, p.frames - g0, p.w.wake_for, p.w.paced_hz);
    run_until(&p, want_at - p.vsync + 1.0);
    CHECK(p.frames == g0 + 1 && fabs(p.frame_at[g0] - want_at) < 0.01 && p.frame_at[g0] >= W,
          "way %d: %d frames, the paced frame at %.2f (F + %.2f), not %.2f", way, p.frames - g0, p.frame_at[g0],
          p.frame_at[g0] - F, want_at);
    CHECK(p.frame_paced[g0] == 1, "way %d: the held frame drawn as not paced", way);
    if (way == 1) held = p.frame_at[g0] - (F + 50.0);
    int g1 = g0 + 1, in_second = 0;
    run_until(&p, F + 1200.0);
    // (the frame after it the first of the paced link's ticks at or past its own wake: off the link's step a frame held
    // past its time puts the next a little later, never sooner)
    double gap = p.frame_at[g1] - p.frame_at[g0];
    CHECK(gap >= 5.5 * p.vsync - 0.01 && gap <= 100.0 + 0.01, "way %d: the frame after it %.2f ms on", way, gap);
    for (int i = g1; i < p.frames && i < MOST_FRAMES; i++)
      if (p.frame_at[i] < p.frame_at[g1] + 1000.0 - 0.01) in_second++;
    CHECK(in_second == 20 && p.w.paced_hz == 20 && p.w.link_hz == 20,
          "way %d after: %d frames in the second after it, paced %.1f, link %.1f", way, in_second, p.w.paced_hz,
          p.w.link_hz);
    for (int i = g1 + 1; i < p.frames && i < MOST_FRAMES; i++)
      CHECK(fabs(p.frame_at[i] - p.frame_at[i - 1] - 50.0) < 0.01 && p.frame_paced[i] == 1,
            "way %d: frame %d %.2f ms after the one before, paced %d", way, i, p.frame_at[i] - p.frame_at[i - 1],
            p.frame_paced[i]);
    CHECK(p.instant_arms == 0, "way %d: %d timers armed for a time come already", way, p.instant_arms);
  }
  printf("ios_wake_test: busy_wake ok (a paced frame never drawn before its time; held past it, drawn %.2f ms after)\n",
         held);
}

// 15. Held back, then the app gone to the background: the link stopped as ever, the frame asked for kept, drawn as the
// app comes back. And adaptive settling (no frame asked for) never held back.
static void test_busy_background_and_settle(void) {
  Sim s;
  sim_init(&s, 120);
  s.app = APP_CONTINUOUS;
  request_frame(&s);
  run_until(&s, 1100.0);
  s.present_busy = 1;
  run_until(&s, 1130.0);
  int f0 = s.frames;
  CHECK(s.deferred >= 3 && s.want && !s.paused, "busy: %d deferred", s.deferred);
  s.background = 1;
  run_until(&s, 1200.0);
  CHECK(s.paused && s.want && s.frames == f0 && s.last_target < 0, "background: paused %d want %d", s.paused, s.want);
  s.background = 0;
  s.present_busy = 0;
  s.app = APP_IDLE;
  request_frame(&s);
  run_until(&s, 1250.0);
  CHECK(s.frames == f0 + 1 && s.paused && !s.want, "back: %d frames, paused %d", s.frames - f0, s.paused);

  Sim g;
  sim_init(&g, 120);
  request_frame(&g);
  g.settle_left = 4;
  run_until(&g, 1001.0);
  CHECK(g.frames == 1 && !g.want && g.settle_left == 4, "%d frames, want %d, %d to settle", g.frames, g.want,
        g.settle_left);
  g.present_busy = 1;
  int d0 = g.deferred;
  run_until(&g, 1200.0);
  CHECK(g.settle_left == 0 && g.paused && g.deferred == d0, "settling: %d left, paused %d, %d deferred",
        g.settle_left, g.paused, g.deferred - d0);
  printf("ios_wake_test: busy_background_and_settle ok\n");
}

// 16. The tick's decisions themselves (mb_ios_wake_checks_busy, mb_ios_wake_tick_plan, mb_ios_wake_after_draw), each
// way they can go.
static int plan_is(MBIosTickPlan p, int action, int stop_drive, int set_want, int sync_timer, int rate_again) {
  return p.action == action && p.stop_drive == stop_drive && p.set_want == set_want && p.sync_timer == sync_timer &&
         p.rate_again == rate_again;
}
#define PLAN_CHECK(p, ...)                                                                                       \
  CHECK(plan_is(p, __VA_ARGS__), "plan: action %d stop_drive %d set_want %d sync_timer %d rate_again %d", (p).action, \
        (p).stop_drive, (p).set_want, (p).sync_timer, (p).rate_again)

static void test_tick_decisions(void) {
  MBIosWake idle = MB_IOS_WAKE_INIT;
  MBIosWake waiting = MB_IOS_WAKE_INIT;
  waiting.wake_for = 2000.0;
  // checks_busy: never scripted; an idle settle tick asks nothing; a frame asked for, a wake, the host's frames ask
  CHECK(!mb_ios_wake_checks_busy(&idle, 0, 0, 0), "idle asks");
  CHECK(mb_ios_wake_checks_busy(&idle, 1, 0, 0), "want does not ask");
  CHECK(mb_ios_wake_checks_busy(&waiting, 0, 0, 0), "wake does not ask");
  CHECK(mb_ios_wake_checks_busy(&idle, 0, 1, 0), "drive does not ask");
  CHECK(!mb_ios_wake_checks_busy(&idle, 1, 0, 1), "scripted want asks");
  CHECK(!mb_ios_wake_checks_busy(&waiting, 0, 1, 1), "scripted wake+drive asks");

  double vs = 1000.0 / 120.0;
  MBIosWake w;
  MBIosTickPlan p;
  // nothing: idle
  w = idle;
  p = mb_ios_wake_tick_plan(&w, 1000.0, vs, 0, 0, 0);
  PLAN_CHECK(p, MB_IOS_STEP_IDLE, 0, 0, 0, 0);
  // a frame asked for: drawn, no timer to touch, no want to set
  w = idle;
  p = mb_ios_wake_tick_plan(&w, 1000.0, vs, 1, 0, 0);
  PLAN_CHECK(p, MB_IOS_STEP_DRAW, 0, 0, 0, 0);
  // the wake come due: drawn, its timer let go of, a frame asked for
  w = waiting;
  w.timer_at = 2000.0 - 2 * vs;
  p = mb_ios_wake_tick_plan(&w, 2000.0, vs, 0, 0, 0);
  PLAN_CHECK(p, MB_IOS_STEP_DRAW, 0, 1, 1, 0);
  CHECK(w.wake_for < 0 && w.timer_at < 0, "wake met: wake %.2f timer %.2f", w.wake_for, w.timer_at);
  // the wake near: waited for
  w = waiting;
  p = mb_ios_wake_tick_plan(&w, 2000.0 - vs, vs, 0, 0, 0);
  PLAN_CHECK(p, MB_IOS_STEP_WAIT, 0, 0, 0, 0);
  // the wake far: idle
  w = waiting;
  p = mb_ios_wake_tick_plan(&w, 1500.0, vs, 0, 0, 0);
  PLAN_CHECK(p, MB_IOS_STEP_IDLE, 0, 0, 0, 0);
  // busy: a frame asked for held back, the wake come due held back (kept), the timer and the rate told again
  w = idle;
  p = mb_ios_wake_tick_plan(&w, 1000.0, vs, 1, 0, 1);
  PLAN_CHECK(p, MB_IOS_STEP_BUSY, 0, 0, 1, 1);
  w = waiting;
  p = mb_ios_wake_tick_plan(&w, 2000.0, vs, 0, 0, 1);
  PLAN_CHECK(p, MB_IOS_STEP_BUSY, 0, 0, 1, 1);
  CHECK(w.wake_for == 2000.0, "busy kept the wake: %.2f", w.wake_for);
  // the host's frames on, nothing of the app's: presented, or held back busy, never stopped
  w = idle;
  p = mb_ios_wake_tick_plan(&w, 1000.0, vs, 0, 1, 0);
  PLAN_CHECK(p, MB_IOS_STEP_DRIVE, 0, 0, 0, 0);
  w = idle;
  p = mb_ios_wake_tick_plan(&w, 1000.0, vs, 0, 1, 1);
  PLAN_CHECK(p, MB_IOS_STEP_BUSY_DRIVE, 0, 0, 0, 0);
  w = waiting;
  p = mb_ios_wake_tick_plan(&w, 1500.0, vs, 0, 1, 0);
  PLAN_CHECK(p, MB_IOS_STEP_DRIVE, 0, 0, 0, 0);
  // the host's frames ended by the app's: a frame asked for, a wake come due, a wake come due with the queue busy
  w = idle;
  p = mb_ios_wake_tick_plan(&w, 1000.0, vs, 1, 1, 0);
  PLAN_CHECK(p, MB_IOS_STEP_DRAW, 1, 0, 0, 0);
  w = idle;
  p = mb_ios_wake_tick_plan(&w, 1000.0, vs, 1, 1, 1);
  PLAN_CHECK(p, MB_IOS_STEP_BUSY, 1, 0, 1, 1);
  w = waiting;
  p = mb_ios_wake_tick_plan(&w, 2000.0, vs, 0, 1, 0);
  PLAN_CHECK(p, MB_IOS_STEP_DRAW, 1, 1, 1, 0);
  w = waiting;
  p = mb_ios_wake_tick_plan(&w, 2000.0, vs, 0, 1, 1);
  PLAN_CHECK(p, MB_IOS_STEP_BUSY, 1, 0, 1, 1);

  // after_draw
  MBIosWake paced = MB_IOS_WAKE_INIT;
  paced.paced_hz = 20;
  paced.paced_at = 1045.0;
  paced.wake_for = 1045.0;
  CHECK(mb_ios_wake_after_draw(&paced, 0, 0, 0) == MB_IOS_AFTER_RATE, "paced: rate");
  CHECK(mb_ios_wake_after_draw(&paced, 0, 0, 1) == MB_IOS_AFTER_IDLE, "paced in the background: idle");
  CHECK(mb_ios_wake_after_draw(&paced, 1, 0, 0) == MB_IOS_AFTER_KEEP, "paced, another asked: keep");
  CHECK(mb_ios_wake_after_draw(&idle, 0, 1, 0) == MB_IOS_AFTER_RATE, "drive: rate");
  CHECK(mb_ios_wake_after_draw(&idle, 0, 1, 1) == MB_IOS_AFTER_RATE, "drive in the background: rate");
  CHECK(mb_ios_wake_after_draw(&idle, 1, 1, 0) == MB_IOS_AFTER_KEEP, "drive, another asked: keep");
  CHECK(mb_ios_wake_after_draw(&idle, 0, 0, 0) == MB_IOS_AFTER_IDLE, "nothing: idle");
  CHECK(mb_ios_wake_after_draw(&waiting, 0, 0, 0) == MB_IOS_AFTER_IDLE, "a wake not paced: idle");
  CHECK(mb_ios_wake_after_draw(&idle, 1, 0, 0) == MB_IOS_AFTER_KEEP, "another asked: keep");
  CHECK(mb_ios_wake_after_draw(&idle, 1, 0, 1) == MB_IOS_AFTER_KEEP, "another asked in the background: keep");
  printf("ios_wake_test: tick_decisions ok\n");
}

int main(void) {
  test_tick_decisions();
  test_rate_range();
  test_busy_continuous();
  test_busy_drive();
  test_busy_wake();
  test_busy_background_and_settle();
  test_mixed_frame(0);
  test_mixed_frame(1);
  test_paced_twice();
  test_earlier_wake_unpaces();
  test_cadence(1, 20);
  test_cadence(1, 30);
  test_cadence(1, 60);
  test_cadence(0, 20);
  test_cadence(0, 30);
  test_earlier_far_wake_stops_link();
  test_paced_second(120);
  test_paced_second(60);
  test_paced_then_minute(120);
  test_paced_then_minute(60);
  test_wake_asks();
  test_background();
  test_settle_then_wake();
  test_lead_is_display_frame();
  if (failed) {
    fprintf(stderr, "ios_wake_test: %d failed\n", failed);
    return 1;
  }
  printf("ios_wake_test: all ok\n");
  return 0;
}
