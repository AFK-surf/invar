// Cross-platform unit tests for Windows embedded host frame scheduling
// (`win_embed_sched.h`): burst coalescing, scoped op-6 target resolution &
// idle wake, in-tick timer pacing, smart idle timer delay (zero 16ms self-wake
// during long trim windows), and dual-surface hidden->show / detach->reuse.
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "away_frames.h"
#include "win_embed_sched.h"
#include "win_suspend.h"

static void test_burst_coalescing(void) {
  MbWinEmbedSched s;
  mb_win_embed_sched_reset(&s);

  // 1,000 consecutive global requests outside tick must post at most 1 WM_APP.
  int posts = 0;
  for (int i = 0; i < 1000; i++) {
    if (mb_win_embed_should_post_wake(&s, 1)) posts++;
  }
  assert(posts == 1);
  assert(s.wake_posted == 1);

  // PostMessage failure clears the gate so the next request retries.
  mb_win_embed_wake_failed(&s);
  assert(s.wake_posted == 0);
  assert(mb_win_embed_should_post_wake(&s, 1) == 1);
  assert(s.wake_posted == 1);

  // Without an embed message HWND, no wake is posted and gate stays clear.
  mb_win_embed_sched_reset(&s);
  assert(mb_win_embed_should_post_wake(&s, 0) == 0);
  assert(s.wake_posted == 0);
}

static void test_in_tick_suppression_and_rearm(void) {
  MbWinEmbedSched s;
  mb_win_embed_sched_reset(&s);

  // Delivery of WM_APP(0, 0) clears wake_posted; entering tick suppresses WM_APP.
  assert(mb_win_embed_should_post_wake(&s, 1) == 1);
  mb_win_embed_on_wm_app_zero(&s);
  assert(s.wake_posted == 0);

  assert(mb_win_embed_tick_enter(&s) == 1);
  // Nested re-entrant tick is rejected.
  assert(mb_win_embed_tick_enter(&s) == 0);
  // Requests during draw_frame() inside tick must NOT post WM_APP (paced by timer).
  assert(mb_win_embed_should_post_wake(&s, 1) == 0);
  assert(s.wake_posted == 0);
  mb_win_embed_tick_leave(&s);

  // Once tick exits, a new external request can post immediately.
  assert(mb_win_embed_should_post_wake(&s, 1) == 1);
}

static void test_op6_target_resolution(void) {
  int live[4] = {0, 1, 1, 0};

  // Embed mode, idle (win_active=0, wid=0): slot 0 is never a live surface -> -1
  // so native_host falls back to mb_host_request_frame() instead of dirtying slot 0.
  assert(mb_win_embed_resolve_op6_target(1, 0, 0, 4, live) == -1);

  // Embed mode, active inside slot 2 input/frame (wid=0, win_active=2) -> 2.
  assert(mb_win_embed_resolve_op6_target(1, 0, 2, 4, live) == 2);

  // Embed mode, explicit wid=2 while idle (win_active=0) -> 2.
  assert(mb_win_embed_resolve_op6_target(1, 2, 0, 4, live) == 2);

  // Embed mode, explicit dead wid=3 -> -1 (no wake, fallback).
  assert(mb_win_embed_resolve_op6_target(1, 3, 0, 4, live) == -1);

  // Standalone mode (embed_mode=0): slot 0 is valid!
  assert(mb_win_embed_resolve_op6_target(0, 0, 0, 4, live) == 0);
  assert(mb_win_embed_resolve_op6_target(0, 0, 1, 4, live) == 1);
  assert(mb_win_embed_resolve_op6_target(0, 2, 0, 4, live) == 2);
}

static void test_timer_delay_policy(void) {
  int live[4] = {0, 1, 1, 0};
  double paced[4] = {-1.0, -1.0, -1.0, -1.0};

  // Any immediate want_frame -> 16ms frame cadence.
  assert(mb_win_embed_next_timer_ms(1, 1000.0, -1.0, paced, live, 4) == 16u);

  // Completely idle -> 0 (KillTimer).
  assert(mb_win_embed_next_timer_ms(0, 1000.0, -1.0, paced, live, 4) == 0u);

  // 5s runtime trim wake_at -> 5000ms (no 16ms polling storm!).
  assert(mb_win_embed_next_timer_ms(0, 1000.0, 6000.0, paced, live, 4) == 5000u);

  // Earlier paced_at on live slot 2 beats 5s wake_at.
  paced[2] = 1045.2;
  assert(mb_win_embed_next_timer_ms(0, 1000.0, 6000.0, paced, live, 4) == 46u);

  // Paced deadline on dead slot 3 is ignored.
  paced[2] = -1.0;
  paced[3] = 1005.0;
  assert(mb_win_embed_next_timer_ms(0, 1000.0, 6000.0, paced, live, 4) == 5000u);

  // Overdue / tiny deadline clamps to Win32 minimum 10ms.
  assert(mb_win_embed_next_timer_ms(0, 1000.0, 995.0, paced, live, 4) == 10u);

  // Huge deadline clamps to 60000ms.
  assert(mb_win_embed_next_timer_ms(0, 1000.0, 900000.0, paced, live, 4) == 60000u);

  // Armed 16ms frame MUST NOT be delayed by a later 5000ms wake_after deadline!
  assert(mb_win_embed_next_timer_ms(1, 1000.0, 6000.0, paced, live, 4) == 16u);
  // Earlier paced_at (1016ms) MUST NOT be delayed by a 5000ms wake_after deadline!
  paced[1] = 1016.0;
  assert(mb_win_embed_next_timer_ms(0, 1000.0, 6000.0, paced, live, 4) == 16u);

  // Absolute deadline preservation across inter-frame wake_after() bursts:
  // A frame armed at t=1000 for due=1016 MUST NOT be pushed to 1031 or 1181
  // when wake_after() fires at t=1015 and repeatedly every 15ms.
  MbWinEmbedSched ps;
  mb_win_embed_sched_reset(&ps);
  paced[1] = -1.0;
  unsigned int d = 0u;
  double now = 1000.0;
  double due = -1.0;
  int set_calls = 0;
  int act = mb_win_embed_plan_timer(&ps, 1, now, -1.0, paced, live, 4, 1, &d);
  assert(act == 1 && d == 16u);
  due = now + (double)d;
  set_calls++;
  assert(due == 1016.0);

  now = 1015.0;
  act = mb_win_embed_plan_timer(&ps, 1, now, now + 5000.0, paced, live, 4, 0, &d);
  assert(act == 0 && due == 1016.0 && set_calls == 1);

  for (int i = 1; i <= 10; i++) {
    now += 15.0;
    act = mb_win_embed_plan_timer(&ps, 1, now, now + (5000.0 - 30.0 * i), paced, live, 4, 0, &d);
    assert(act == 0 && due == 1016.0 && set_calls == 1);
  }

  // An earlier wake_after() while idle on a 5000ms timer DOES shorten the timer!
  mb_win_embed_sched_reset(&ps);
  now = 1000.0;
  act = mb_win_embed_plan_timer(&ps, 0, now, 6000.0, paced, live, 4, 0, &d);
  assert(act == 1 && d == 5000u && ps.timer_deadline_ms == 6000.0);
  now = 1015.0;
  act = mb_win_embed_plan_timer(&ps, 0, now, 1065.0, paced, live, 4, 0, &d);
  assert(act == 1 && d == 50u && ps.timer_deadline_ms == 1065.0);

  // Timer firing keeps timer_armed=1 (Win32 SetTimer is repeating until KillTimer);
  // idle tick kills the repeating OS timer cleanly.
  mb_win_embed_on_timer_fired(&ps);
  assert(ps.timer_armed == 1 && ps.timer_deadline_ms < 0.0);
  act = mb_win_embed_plan_timer(&ps, 0, 1065.0, -1.0, paced, live, 4, 0, &d);
  assert(act == -1 && ps.timer_armed == 0);
  // Once killed, another idle tick emits 0 (no redundant KillTimer).
  act = mb_win_embed_plan_timer(&ps, 0, 1080.0, -1.0, paced, live, 4, 0, &d);
  assert(act == 0 && ps.timer_armed == 0);
}

static void test_dual_surface_pump_simulation(void) {
  // Simulate sidebar (wid=1) + overlay (wid=2) across idle op-6 wake,
  // burst coalescing, hidden->show deferral, animation->settle, and detach->reuse.
  struct SimSlot {
    int live;
    int visible;
    int want_frame;
    int deferred;
    int drawn;
    int animate_frames_left;
  };
  SimSlot slots[4];
  memset(slots, 0, sizeof slots);
  slots[1].live = 1;
  slots[1].visible = 1;
  slots[2].live = 1;
  slots[2].visible = 1;

  MbWinEmbedSched sched;
  mb_win_embed_sched_reset(&sched);
  int wm_app_posts = 0;
  unsigned int timer_ms = 0;
  double now = 1000.0;

  auto post_wake = [&]() {
    if (mb_win_embed_should_post_wake(&sched, 1)) wm_app_posts++;
  };
  auto run_tick = [&]() {
    assert(mb_win_embed_tick_enter(&sched) == 1);
    for (int k = 1; k < 4; k++) {
      if (!slots[k].live || !slots[k].want_frame) continue;
      slots[k].want_frame = 0;
      if (!slots[k].visible) {
        slots[k].deferred = 1;
        continue;
      }
      slots[k].drawn++;
      if (slots[k].animate_frames_left > 0) {
        slots[k].animate_frames_left--;
        slots[k].want_frame = 1;
        post_wake();  // inside tick: must NOT post WM_APP!
      }
    }
    int any = 0;
    int live[4] = {0, slots[1].live, slots[2].live, slots[3].live};
    double paced[4] = {-1.0, -1.0, -1.0, -1.0};
    for (int k = 1; k < 4; k++) {
      if (slots[k].live && slots[k].want_frame) any = 1;
    }
    timer_ms = mb_win_embed_next_timer_ms(any, now, -1.0, paced, live, 4);
    mb_win_embed_tick_leave(&sched);
  };

  // 1. Idle scoped op-6 on overlay (wid=2) wakes ONLY overlay with 1 WM_APP.
  int live[4] = {0, slots[1].live, slots[2].live, slots[3].live};
  int t = mb_win_embed_resolve_op6_target(1, 2, 0, 4, live);
  assert(t == 2);
  slots[t].want_frame = 1;
  slots[t].animate_frames_left = 2;
  post_wake();
  assert(wm_app_posts == 1);

  // Deliver WM_APP -> frame 1 of overlay (animation asks for next frame -> timer 16ms, 0 extra WM_APP).
  mb_win_embed_on_wm_app_zero(&sched);
  run_tick();
  assert(slots[1].drawn == 0 && slots[2].drawn == 1);
  assert(wm_app_posts == 1 && timer_ms == 16u);

  // Timer tick 1 & 2 finish animation; after settle, timer_ms == 0 (zero idle self-wake).
  now += 16.0;
  run_tick();
  assert(slots[2].drawn == 2 && timer_ms == 16u);
  now += 16.0;
  run_tick();
  assert(slots[2].drawn == 3 && timer_ms == 0u && wm_app_posts == 1);

  // 2. Hidden overlay defers redraw, kills timer; showing it restores and paints immediately.
  slots[2].visible = 0;
  slots[2].want_frame = 1;
  post_wake();
  assert(wm_app_posts == 2);
  mb_win_embed_on_wm_app_zero(&sched);
  run_tick();
  assert(slots[2].drawn == 3 && slots[2].deferred == 1 && timer_ms == 0u);

  slots[2].visible = 1;
  if (slots[2].deferred) {
    slots[2].deferred = 0;
    slots[2].want_frame = 1;
    post_wake();
  }
  assert(wm_app_posts == 3);
  mb_win_embed_on_wm_app_zero(&sched);
  run_tick();
  assert(slots[2].drawn == 4 && timer_ms == 0u);

  // 3. Detach slot 1, reuse slot 1 cleanly while slot 2 stays alive.
  slots[1] = SimSlot{};
  slots[1].live = 1;
  slots[1].visible = 1;
  slots[1].want_frame = 1;
  post_wake();
  mb_win_embed_on_wm_app_zero(&sched);
  run_tick();
  assert(slots[1].drawn == 1 && slots[2].drawn == 4 && timer_ms == 0u);
}

static void test_refresh_cadence_and_trim_policy(void) {
  // High-refresh displays (240/144/120/90 Hz) clamp to Win32 USER_TIMER_MINIMUM (10 ms)
  // rather than hardcoding 16 ms; 60 Hz & invalid periods stay at 16 ms.
  assert(mb_win_embed_frame_cadence_ms(1000.0 / 240.0) == 10u);
  assert(mb_win_embed_frame_cadence_ms(1000.0 / 144.0) == 10u);
  assert(mb_win_embed_frame_cadence_ms(1000.0 / 120.0) == 10u);
  assert(mb_win_embed_frame_cadence_ms(1000.0 / 90.0) == 10u);
  assert(mb_win_embed_frame_cadence_ms(12.0) == 12u);
  assert(mb_win_embed_frame_cadence_ms(16.667) == 16u);
  assert(mb_win_embed_frame_cadence_ms(0.0) == 16u);
  assert(mb_win_embed_frame_cadence_ms(-5.0) == 16u);

  int live[4] = {0, 1, 1, 0};
  double paced[4] = {-1.0, -1.0, -1.0, -1.0};
  assert(mb_win_embed_next_timer_ms_paced(1, 1000.0, -1.0, paced, live, 4, 10u) == 10u);
  assert(mb_win_embed_next_timer_ms_paced(1, 1000.0, 6000.0, paced, live, 4, 10u) == 10u);

  // Transient child-HWND hide (is_embedded_child=1) must NOT trim to 16x16 or evict VRAM.
  assert(mb_win_embed_should_trim_on_hide(/*is_embedded_child=*/1, /*root_min=*/0, /*susp=*/0) == 0);
  // Minimized top-level window or suspended display still trims cleanly.
  assert(mb_win_embed_should_trim_on_hide(/*is_embedded_child=*/1, /*root_min=*/1, /*susp=*/0) == 1);
  assert(mb_win_embed_should_trim_on_hide(/*is_embedded_child=*/1, /*root_min=*/0, /*susp=*/1) == 1);
  // Top-level windows (standalone or opened via win_open inside embed host) keep trim-on-hide.
  assert(mb_win_embed_should_trim_on_hide(/*is_embedded_child=*/0, /*root_min=*/0, /*susp=*/0) == 1);
  // A window kept warm (keepWarm): ordinary hide and minimize retain buffers, suspension reclaims them.
  assert(mb_win_should_trim_on_hide(/*is_embedded_child=*/0, /*root_min=*/0, /*susp=*/0, /*keep_warm=*/1) == 0);
  assert(mb_win_should_trim_on_hide(/*is_embedded_child=*/0, /*root_min=*/1, /*susp=*/0, /*keep_warm=*/1) == 0);
  assert(mb_win_should_trim_on_hide(/*is_embedded_child=*/0, /*root_min=*/0, /*susp=*/1, /*keep_warm=*/1) == 1);
  assert(mb_win_should_trim_on_hide(/*is_embedded_child=*/1, /*root_min=*/0, /*susp=*/0, /*keep_warm=*/1) == 0);
  for (int child = 0; child < 2; child++)
    for (int root_min = 0; root_min < 2; root_min++)
      for (int susp = 0; susp < 2; susp++)
        assert(mb_win_should_trim_on_hide(child, root_min, susp, 0) ==
               mb_win_embed_should_trim_on_hide(child, root_min, susp));
}

static void test_host_vsync_single_clock_and_detach_kill(void) {
  // 1. Last surface detached before scheduled WM_TIMER fires -> MUST emit KillTimer (-1).
  MbWinEmbedSched s;
  mb_win_embed_sched_reset(&s);
  int live[3] = {0, 1, 0};
  double paced[3] = {-1.0, -1.0, -1.0};
  unsigned int d = 0u;
  int act = mb_win_embed_plan_timer_paced(&s, 0, 0.0, 25.0, paced, live, 3, 0, 10u, &d);
  assert(act == 1 && d == 25u && s.timer_armed == 1);
  // Surface detaches before t=25; WM_TIMER fires -> timer_armed stays 1 until KillTimer.
  live[1] = 0;
  mb_win_embed_on_timer_fired(&s);
  assert(s.timer_armed == 1);
  act = mb_win_embed_plan_timer_paced(&s, 0, 25.0, -1.0, paced, live, 3, 0, 10u, &d);
  assert(act == -1 && s.timer_armed == 0);

  // 2. Explicit host VSync clock ownership (`mb_win_embed_set_host_pump`):
  //    a) Default (host_pump_active=0): single-shot mb_embed_tick() preserves immediate
  //       internal WM_APP/WM_TIMER scheduling (0 ms delay).
  //    b) host_pump_active=1: 120 consecutive external VSync ticks emit 0 SetTimer calls.
  //    c) host_pump_active=0 while want_frame=1: immediately arms 10 ms fallback timer
  //       (<= 10 ms to first fallback frame, zero heuristic timeout stall).
  mb_win_embed_sched_reset(&s);
  live[1] = 1;
  int set_calls = 0, kill_calls = 0;
  double os_due = -1.0;
  unsigned int os_period = 0u;
  auto apply_plan = [&](int any_want, double now_ms, int force_rearm) {
    unsigned int delay = 0u;
    int a = mb_win_embed_plan_timer_paced(&s, any_want, now_ms, -1.0, paced, live, 3, force_rearm, 10u, &delay);
    if (a > 0) {
      set_calls++;
      os_period = delay;
      os_due = now_ms + (double)delay;
    } else if (a < 0) {
      kill_calls++;
      os_due = -1.0;
      os_period = 0u;
    }
  };

  // Single-shot mode (host_pump_active=0): immediate 10 ms timer when want_frame=1.
  assert(mb_win_embed_host_pump_active(&s) == 0);
  apply_plan(1, 0.0, 0);
  assert(set_calls == 1 && os_period == 10u && os_due == 10.0);

  // Hand off to external host VSync pump -> kills fallback timer once, then 0 SetTimer across 120 ticks.
  mb_win_embed_set_host_pump(&s, 1);
  apply_plan(1, 5.0, 0);
  assert(kill_calls == 1 && s.timer_armed == 0 && os_due < 0.0);
  set_calls = kill_calls = 0;
  for (int i = 0; i < 120; i++) {
    double now = 5.0 + i * (1000.0 / 120.0);
    apply_plan(1, now, 0);
  }
  assert(set_calls == 0 && kill_calls == 0 && s.timer_armed == 0);

  // Host hands clock back while animation still wants frames -> immediate 10 ms fallback timer!
  double handoff_now = 1005.0;
  mb_win_embed_set_host_pump(&s, 0);
  apply_plan(1, handoff_now, 0);
  assert(set_calls == 1 && s.timer_armed == 1 && os_period == 10u && os_due == handoff_now + 10.0);
}

static void test_host_frame_demand(void) {
  MbWinEmbedSched s;
  mb_win_embed_sched_reset(&s);
  mb_win_embed_set_host_pump(&s, 1);
  int live[] = {0, 1, 1, 0};
  double paced[] = {0, -1, -1, 0};
  auto needs = [&](double now, int want, double wake) {
    return mb_win_embed_needs_frame(want, now, wake, paced, live, 4);
  };
  assert(!needs(100, 0, -1));
  assert(needs(100, 1, -1));
  assert(needs(100, mb_win_should_step_adaptive(1, 0), -1));
  assert(!needs(100, mb_win_should_step_adaptive(1, 1), -1));
  assert(needs(100, 0, 100));

  paced[1] = 300;
  paced[2] = 150;
  assert(!needs(100, 0, 200));
  unsigned int delay = 0;
  assert(mb_win_embed_plan_timer(&s, 0, 100, 200, paced, live, 4, 0, &delay) == 1 && delay == 50);
  mb_win_embed_set_host_pump(&s, 0);
  // Replacing an armed timer at handoff would push a nearly due wake back by USER_TIMER_MINIMUM.
  assert(mb_win_embed_plan_timer(&s, 0, 149, 200, paced, live, 4, 0, &delay) == 0);
  assert(s.timer_armed && s.timer_deadline_ms == 150 && !needs(149, 0, 200));
  mb_win_embed_on_timer_fired(&s);
  assert(needs(150, 0, 200));
  live[2] = 0;
  assert(!needs(150, 0, 200));
  assert(mb_win_embed_plan_timer(&s, 0, 150, 200, paced, live, 4, 0, &delay) == 1 && delay == 50);
  assert(needs(200, 0, 200));
  assert(!needs(200, 0, -1));
  assert(needs(301, 0, -1));

  mb_win_embed_sched_reset(&s);
  mb_win_embed_set_host_pump(&s, 1);
  assert(!needs(250, 0, -1));
  mb_win_embed_set_host_pump(&s, 0);
  assert(mb_win_embed_plan_timer(&s, 0, 250, -1, paced, live, 4, 0, &delay) == 1 && delay == 50);
  mb_win_embed_on_timer_fired(&s);
  assert(needs(300, 0, -1));
}

static void test_embed_bucketed_swapchain_resize(void) {
  int tw = 0, th = 0;
  // Initial 360x1080 active resize allocates 512x1280 bucket (1 ResizeBuffers).
  assert(mb_win_embed_plan_bucket_size(360, 1080, 0, 0, 0, 1, 0, 16384, &tw, &th) == 1);
  assert(tw == 512 && th == 1280);

  // 200-step resize within [260..512] x [800..1280] while resizing: ZERO ResizeBuffers!
  int chain_w = tw, chain_h = th;
  int resize_calls = 0;
  for (int i = 0; i < 200; i++) {
    int pw = 260 + (i % 253);
    int ph = 800 + ((i * 3) % 481);
    if (mb_win_embed_plan_bucket_size(pw, ph, chain_w, chain_h, 1, 1, 0, 16384, &tw, &th)) {
      resize_calls++;
      chain_w = tw;
      chain_h = th;
    }
  }
  assert(resize_calls == 0);

  // After 180 ms settle, win_resizing clears (can_bucket=0): single reconcile returns
  // exact (360, 1080) so chain_overallocated == 0 and Present1 dirty rects resume!
  assert(mb_win_embed_plan_bucket_size(360, 1080, chain_w, chain_h, 1, 0, 0, 16384, &tw, &th) == 1);
  assert(tw == 360 && th == 1080);
  // Steady-state idle frames at exact size -> 0 ResizeBuffers.
  assert(mb_win_embed_plan_bucket_size(360, 1080, 360, 1080, 1, 0, 0, 16384, &tw, &th) == 0);
}

// The views' words as each frame begins while the window is away (win_suspend.h's mb_win_said_new, win_views.cpp's
// mb_views_waiting): every word come since is from outside, whatever the queue's length; words left after a frame took
// some make one more; words nobody takes make one frame as they come, none after. Kept per view (View::said_seen).
static void test_views_said_new(void) {
  MbWinSaid seen = {0, 0};
  unsigned long long arrived = 0, waiting = 0;
  // a word a frame, three times: each a frame (the queue one long each time)
  for (int i = 0; i < 3; i++) {
    arrived++, waiting++;
    assert(mb_win_said_new(&seen, arrived, waiting) == 1);
    waiting--;  // (that frame took it)
  }
  assert(mb_win_said_new(&seen, arrived, waiting) == 0);
  // two taken, two come: the same length, still a frame
  arrived += 2, waiting += 2;
  assert(mb_win_said_new(&seen, arrived, waiting) == 1);
  waiting -= 2;
  arrived += 2, waiting += 2;
  assert(mb_win_said_new(&seen, arrived, waiting) == 1);
  waiting -= 2;
  assert(mb_win_said_new(&seen, arrived, waiting) == 0);
  // a hundred come: a frame takes 64, the 36 left another, then none
  arrived += 100, waiting += 100;
  assert(mb_win_said_new(&seen, arrived, waiting) == 1);
  waiting -= 64;
  assert(mb_win_said_new(&seen, arrived, waiting) == 1);
  waiting -= 36;
  assert(mb_win_said_new(&seen, arrived, waiting) == 0);
  assert(mb_win_said_new(&seen, arrived, waiting) == 0);
  // a view whose app hears none: its word a frame as it comes, then never again however often looked at
  MbWinSaid deaf = {0, 0};
  unsigned long long deaf_arrived = 1, deaf_waiting = 1;
  assert(mb_win_said_new(&deaf, deaf_arrived, deaf_waiting) == 1);
  for (int i = 0; i < 5; i++) assert(mb_win_said_new(&deaf, deaf_arrived, deaf_waiting) == 0);
  // (a word for the heard view beside it meanwhile: that view's frame, the deaf one making none)
  arrived++, waiting++;
  assert(mb_win_said_new(&seen, arrived, waiting) == 1);
  assert(mb_win_said_new(&deaf, deaf_arrived, deaf_waiting) == 0);
  waiting--;
  assert(mb_win_said_new(&seen, arrived, waiting) == 0);
  assert(mb_win_said_new(&deaf, deaf_arrived, deaf_waiting) == 0);
  printf("views_said_new: ok\n");
}

static void test_embed_paced_skip_policy(void) {
  // With a high-resolution waitable timer, paced scheduling stays enabled across all modes and rates.
  const double rates[] = {10.0, 20.0, 30.0, 30.1, 60.0, 120.0};
  const int nrates = (int)(sizeof(rates) / sizeof(rates[0]));
  for (int em = 0; em < 2; em++) {
    for (int hp = 0; hp < 2; hp++) {
      for (int i = 0; i < nrates; i++) {
        assert(mb_win_embed_should_skip_paced(em, hp, /*has_wake_timer=*/1, rates[i]) == 0);
      }
    }
  }

  // Without a high-resolution waitable timer, standalone mode keeps <= 30 Hz paced and skips > 30 Hz.
  for (int hp = 0; hp < 2; hp++) {
    assert(mb_win_embed_should_skip_paced(/*embed_mode=*/0, hp, /*has_wake_timer=*/0, 10.0) == 0);
    assert(mb_win_embed_should_skip_paced(/*embed_mode=*/0, hp, /*has_wake_timer=*/0, 20.0) == 0);
    assert(mb_win_embed_should_skip_paced(/*embed_mode=*/0, hp, /*has_wake_timer=*/0, 30.0) == 0);
    assert(mb_win_embed_should_skip_paced(/*embed_mode=*/0, hp, /*has_wake_timer=*/0, 30.1) == 1);
    assert(mb_win_embed_should_skip_paced(/*embed_mode=*/0, hp, /*has_wake_timer=*/0, 60.0) == 1);
    assert(mb_win_embed_should_skip_paced(/*embed_mode=*/0, hp, /*has_wake_timer=*/0, 120.0) == 1);
  }

  // Embed mode without external VSync host pump and without wake_timer must skip paced_at even for <= 30 Hz
  // so 20 Hz animations are not quantized down to ~16 Hz by coarse Win32 SetTimer ticks.
  for (int i = 0; i < nrates; i++) {
    assert(mb_win_embed_should_skip_paced(/*embed_mode=*/1, /*host_pump_active=*/0, /*has_wake_timer=*/0, rates[i]) ==
           1);
  }

  // Embed mode WITH external VSync host pump polls paced_at on VSync ticks accurately: keep <= 30 Hz paced, skip > 30 Hz.
  assert(mb_win_embed_should_skip_paced(/*embed_mode=*/1, /*host_pump_active=*/1, /*has_wake_timer=*/0, 10.0) == 0);
  assert(mb_win_embed_should_skip_paced(/*embed_mode=*/1, /*host_pump_active=*/1, /*has_wake_timer=*/0, 20.0) == 0);
  assert(mb_win_embed_should_skip_paced(/*embed_mode=*/1, /*host_pump_active=*/1, /*has_wake_timer=*/0, 30.0) == 0);
  assert(mb_win_embed_should_skip_paced(/*embed_mode=*/1, /*host_pump_active=*/1, /*has_wake_timer=*/0, 30.1) == 1);
  assert(mb_win_embed_should_skip_paced(/*embed_mode=*/1, /*host_pump_active=*/1, /*has_wake_timer=*/0, 60.0) == 1);
  assert(mb_win_embed_should_skip_paced(/*embed_mode=*/1, /*host_pump_active=*/1, /*has_wake_timer=*/0, 120.0) == 1);
}

// mb_embed_present_now_ex's compositor wait: flags 0 (mb_embed_present_now) waits as it always did,
// MB_EMBED_PRESENT_NO_DWM_FLUSH does not, whatever other bits come with it; the flag's value is win.h's.
static void test_present_now_flush_flags(void) {
  assert(MB_EMBED_PRESENT_NO_DWM_FLUSH == 1u);
  assert(mb_win_embed_present_now_flushes(0u) == 1);
  assert(mb_win_embed_present_now_flushes(MB_EMBED_PRESENT_NO_DWM_FLUSH) == 0);
  assert(mb_win_embed_present_now_flushes(MB_EMBED_PRESENT_NO_DWM_FLUSH | 0x80000000u) == 0);
  assert(mb_win_embed_present_now_flushes(0x2u) == 1);   // (bits not defined: no change)
  assert(mb_win_embed_present_now_flushes(0xFFFFFFFEu) == 1);
}

// A frame drawn at once outside the tick (mb_embed_present_now_ex, an embedded child's WM_SIZE), modelled as win_app.c
// draws it: entered with mb_win_embed_sync_draw_enter, left once on every way out. An embedder's SetWindowPos from
// inside the frame sends its WM_SIZE back synchronously: that WM_SIZE never draws inside it.
typedef struct SyncDrawModel {
  MbWinEmbedSched s;
  int draw_depth;
  int frame_depth;
  int draws;           // draw_frame() calls
  int max_draw_depth;  // deepest draw_frame() nesting seen
  int want_frame;      // the WM_SIZE's frame left to the next beat
} SyncDrawModel;

static void model_draw_frame(SyncDrawModel *m, int resize_in_frame);

// win_app.c WM_SIZE, an embedded child ready for its synchronous resize: 1 when it drew at once.
static int model_wm_size(SyncDrawModel *m) {
  m->want_frame = 1;  // (mb_win_restore_frame_on_show before the guard)
  if (!mb_win_embed_sync_draw_enter(&m->s, m->draw_depth, m->frame_depth)) return 0;
  model_draw_frame(m, 0);
  m->want_frame = 0;
  mb_win_embed_tick_leave(&m->s);
  return 1;
}

// draw_frame(): draw_depth counted, the app's frame (frame_depth) inside; an embedder sizing its child from what it is
// told first (outside_cb, before the app's frame) or from the app's frame sends a WM_SIZE back.
static void model_draw_frame(SyncDrawModel *m, int resize_in_frame) {
  m->draw_depth++;
  m->draws++;
  if (m->draw_depth > m->max_draw_depth) m->max_draw_depth = m->draw_depth;
  if (resize_in_frame == 1) assert(model_wm_size(m) == 0);  // (told outside, before the app's frame)
  m->frame_depth++;
  if (resize_in_frame == 2) assert(model_wm_size(m) == 0);  // (the app's frame)
  m->frame_depth--;
  m->draw_depth--;
}

// mb_embed_present_now_ex: `gone_after_tell` is the window closed, reopened in its slot or minimized by what
// tell_state() told (the early way out); returns 1 when drawn.
static int model_present_now(SyncDrawModel *m, int gone_after_tell, int resize_in_frame) {
  if (!mb_win_embed_sync_draw_enter(&m->s, m->draw_depth, m->frame_depth)) return 0;
  int drew = 0;
  if (!gone_after_tell) {
    model_draw_frame(m, resize_in_frame);
    drew = 1;
  }
  mb_win_embed_tick_leave(&m->s);
  return drew;
}

static void sync_draw_model_reset(SyncDrawModel *m) {
  memset(m, 0, sizeof *m);
  mb_win_embed_sched_reset(&m->s);
}

static void test_sync_draw_reentry(void) {
  SyncDrawModel m;

  // The guard alone: entered only outside a tick, a draw and the app's frame; entered, it is the tick.
  sync_draw_model_reset(&m);
  assert(mb_win_embed_sync_draw_enter(&m.s, 1, 0) == 0);  // inside draw_frame, before the app's frame: no tick yet
  assert(m.s.in_tick == 0);
  assert(mb_win_embed_sync_draw_enter(&m.s, 0, 1) == 0);
  assert(mb_win_embed_sync_draw_enter(&m.s, 1, 1) == 0);
  assert(m.s.in_tick == 0);
  assert(mb_win_embed_sync_draw_enter(&m.s, 0, 0) == 1);
  assert(m.s.in_tick == 1);
  assert(mb_win_embed_sync_draw_enter(&m.s, 0, 0) == 0);  // (inside it: nothing more)
  assert(mb_win_embed_should_post_wake(&m.s, 1) == 0);    // (a frame asked inside it: the timer's, as a tick's)
  mb_win_embed_tick_leave(&m.s);
  assert(m.s.in_tick == 0);

  // present_now whose frame sizes the child (from what it tells first, or from the app's frame): one draw, never
  // nested; the WM_SIZE's frame left to the next beat; the tick left.
  for (int where = 1; where <= 2; where++) {
    sync_draw_model_reset(&m);
    assert(model_present_now(&m, 0, where) == 1);
    assert(m.draws == 1);
    assert(m.max_draw_depth == 1);
    assert(m.want_frame == 1);
    assert(m.s.in_tick == 0);
    assert(m.draw_depth == 0 && m.frame_depth == 0);
    // (a later WM_SIZE, outside any frame: drawn at once as before)
    assert(model_wm_size(&m) == 1);
    assert(m.draws == 2);
    assert(m.max_draw_depth == 1);
    assert(m.want_frame == 0);
    assert(m.s.in_tick == 0);
  }

  // present_now's early way out (the window gone or minimized by what it told): nothing drawn, the tick left.
  sync_draw_model_reset(&m);
  assert(model_present_now(&m, 1, 0) == 0);
  assert(m.draws == 0);
  assert(m.s.in_tick == 0);
  assert(model_present_now(&m, 0, 0) == 1);  // (and the next one draws)
  assert(m.s.in_tick == 0);

  // A WM_SIZE whose own frame sizes the child again: drawn once, never nested.
  sync_draw_model_reset(&m);
  assert(mb_win_embed_sync_draw_enter(&m.s, 0, 0) == 1);
  model_draw_frame(&m, 2);
  mb_win_embed_tick_leave(&m.s);
  assert(m.draws == 1 && m.max_draw_depth == 1 && m.want_frame == 1 && m.s.in_tick == 0);

  // Inside draw_frame with no tick (what draw_frame tells outside before the app's frame, where in_tick may be 0): a
  // WM_SIZE there and a present_now there draw nothing.
  sync_draw_model_reset(&m);
  m.draw_depth = 1;
  assert(model_wm_size(&m) == 0);
  assert(model_present_now(&m, 0, 0) == 0);
  assert(m.draws == 0 && m.s.in_tick == 0);
}

// A frame owed by a surface off the screen: looked for, never drawn, till it is on it; no deadline with none owed.
static void test_owed_look(void) {
  double at = 0.0;
  assert(mb_win_embed_owed_look(0, 0, 1, 100.0, &at) == MB_EMBED_OWED_NONE && at == 0.0);
  assert(mb_win_embed_owed_look(0, 0, 0, 100.0, &at) == MB_EMBED_OWED_NONE && at == 0.0);
  assert(mb_win_embed_owed_look(1, 0, 1, 100.0, &at) == MB_EMBED_OWED_WAIT);
  assert(at == 100.0 + MB_WIN_EMBED_OWED_LOOK_MS);
  // (ticks before its deadline leave it; at it, the next)
  assert(mb_win_embed_owed_look(1, 0, 1, 600.0, &at) == MB_EMBED_OWED_WAIT);
  assert(at == 100.0 + MB_WIN_EMBED_OWED_LOOK_MS);
  assert(mb_win_embed_owed_look(1, 0, 1, 1100.0, &at) == MB_EMBED_OWED_WAIT);
  assert(at == 1100.0 + MB_WIN_EMBED_OWED_LOOK_MS);
  // (the display off: nothing looked for till its end is told; then again)
  assert(mb_win_embed_owed_look(1, 1, 1, 1200.0, &at) == MB_EMBED_OWED_NONE && at == 0.0);
  assert(mb_win_embed_owed_look(1, 0, 1, 1300.0, &at) == MB_EMBED_OWED_WAIT && at > 1300.0);
  assert(mb_win_embed_owed_look(1, 0, 0, 1400.0, &at) == MB_EMBED_OWED_DRAW && at == 0.0);
  // (a frame drawn meanwhile: the deadline goes with what was owed)
  at = 9000.0;
  assert(mb_win_embed_owed_look(0, 0, 0, 1500.0, &at) == MB_EMBED_OWED_NONE && at == 0.0);
}

// How often a surface out of sight builds for what comes from outside: at once while little does, so many a second
// where it never stops, and the one put off told once as it is due.
static void test_away_frames(void) {
  MbAwayFrames a = {};
  for (int i = 0; i < MB_AWAY_FRAMES_AT_ONCE; i++) assert(mb_away_frame_take(&a, 5000.0) == 1);
  assert(mb_away_frame_take(&a, 5000.0) == 0 && a.due > 5000.0 && a.due <= 5100.0 + 1e-6);
  double due = a.due;
  assert(mb_away_frame_due(&a, due - 1.0) == 0 && a.due == due);
  assert(mb_away_frame_due(&a, due) == 1 && mb_away_frame_due(&a, due) == 0);
  assert(mb_away_frame_take(&a, due) == 1);
  // (a word every 4 ms for a minute: ten a second after the first of them)
  MbAwayFrames b = {};
  int built = 0;
  for (double t = 1000.0; t < 61000.0; t += 4.0) built += mb_away_frame_take(&b, t);
  assert(built >= MB_AWAY_FRAMES_AT_ONCE + 595 && built <= MB_AWAY_FRAMES_AT_ONCE + 601);
  // (then quiet a while: as many at once again; one a second for ever: each)
  for (int i = 0; i < MB_AWAY_FRAMES_AT_ONCE; i++) assert(mb_away_frame_take(&b, 70000.0) == 1);
  assert(mb_away_frame_take(&b, 70000.0) == 0);
  MbAwayFrames c = {};
  for (int i = 0; i < 1000; i++) assert(mb_away_frame_take(&c, i * 1000.0) == 1);
}

int main(void) {
  test_owed_look();
  test_away_frames();
  test_views_said_new();
  test_burst_coalescing();
  test_in_tick_suppression_and_rearm();
  test_op6_target_resolution();
  test_timer_delay_policy();
  test_dual_surface_pump_simulation();
  test_refresh_cadence_and_trim_policy();
  test_host_vsync_single_clock_and_detach_kill();
  test_host_frame_demand();
  test_embed_bucketed_swapchain_resize();
  test_embed_paced_skip_policy();
  test_present_now_flush_flags();
  test_sync_draw_reentry();
  printf("win_embed_sched_test: PASS (burst coalesce, in-tick timer pacing, op6 target/fallback, smart idle timer, dual-surface pump, refresh cadence/trim, host VSync single-clock, bucketed resize + settle reconcile, paced skip policy, present_now flush flags, sync draw reentry)\n");
  return 0;
}
