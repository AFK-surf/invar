// Cross-platform unit tests for Windows embedded host frame scheduling
// (`win_embed_sched.h`): burst coalescing, scoped op-6 target resolution &
// idle wake, in-tick timer pacing, smart idle timer delay (zero 16ms self-wake
// during long trim windows), and dual-surface hidden->show / detach->reuse.
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "win_embed_sched.h"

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

  // Timer firing resets armed state; idle tick kills timer cleanly.
  mb_win_embed_on_timer_fired(&ps);
  assert(ps.timer_armed == 0);
  act = mb_win_embed_plan_timer(&ps, 0, 1065.0, -1.0, paced, live, 4, 1, &d);
  assert(act == -1 && ps.timer_armed == 0);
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

int main(void) {
  test_burst_coalescing();
  test_in_tick_suppression_and_rearm();
  test_op6_target_resolution();
  test_timer_delay_policy();
  test_dual_surface_pump_simulation();
  printf("win_embed_sched_test: PASS (burst coalesce, in-tick timer pacing, op6 target/fallback, smart idle timer, dual-surface pump)\n");
  return 0;
}
