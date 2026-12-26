// The Windows host before its first window is made (packages/host/native/first_window.h): what is posted to the app
// held and handed on in the order it came, a call never let go of; what is said of the window done in the order said.
//   cc -Wall -Wextra -Werror -Ipackages/host/native packages/host/tests/first_window_test.c -o target/first_window_test
#include <stdio.h>
#include "first_window.h"
#include "win_backdrop.h"
#include "win_reveal.h"

static int failures;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failures++;                                                     \
    }                                                                 \
  } while (0)

// (as win_app.c posts them: a wake (WM_APP) one as good as many, a call (WM_MB_CALL) kept, a word told (by id) neither)
enum { WAKE = 0x8000, CALL = 0x8009, TOLD = 0x800C };
static mb_held_msgs q;  // (static: 32 KiB)
static mb_held_msg out[MB_HELD_MOST];

static int push_wake(void) { return mb_held_push(&q, WAKE, 1, 0, 1, 0); }
static int push_call(uintptr_t fn) { return mb_held_push(&q, CALL, fn, 7, 0, 1); }
static int push_told(int id) { return mb_held_push(&q, TOLD, 3, id, 0, 0); }

static int mock_uncloak_calls;
static int mock_cloak_ok(void *h, int on) {
  (void)h;
  if (!on) mock_uncloak_calls++;
  return 1;
}

int main(void) {
  // a call held, then a thread waking the app a thousand and more times: one wake held, the call never let go of
  CHECK(push_call(0x1234) == MB_HELD_KEPT);
  CHECK(push_wake() == MB_HELD_KEPT);
  for (int k = 0; k < 2000; k++) CHECK(push_wake() == MB_HELD_SAME);
  CHECK(q.n == 2 && q.dropped == 0);
  int n = mb_held_take_all(&q, out);
  CHECK(n == 2 && out[0].msg == CALL && out[0].wp == 0x1234 && out[1].msg == WAKE);
  CHECK(q.n == 0);

  // held in the order they came, every one up to the bound
  for (int k = 0; k < MB_HELD_MOST; k++) CHECK(push_told(k) == MB_HELD_KEPT);
  n = mb_held_take_all(&q, out);
  CHECK(n == MB_HELD_MOST);
  for (int k = 0; k < n; k++) CHECK(out[k].msg == TOLD && out[k].lp == k);

  // full: room made by letting the oldest that is not a call go, the calls kept wherever they are
  CHECK(push_call(1) == MB_HELD_KEPT);
  for (int k = 0; k < MB_HELD_MOST - 1; k++) CHECK(push_told(k) == MB_HELD_KEPT);
  CHECK(push_told(5000) == MB_HELD_MADE_ROOM && q.dropped == 1);
  CHECK(push_call(2) == MB_HELD_MADE_ROOM && q.dropped == 2);
  n = mb_held_take_all(&q, out);
  CHECK(n == MB_HELD_MOST);
  CHECK(out[0].msg == CALL && out[0].wp == 1);         // the first call, kept first
  CHECK(out[1].msg == TOLD && out[1].lp == 2);         // the told 0 and 1 let go of
  CHECK(out[n - 2].msg == TOLD && out[n - 2].lp == 5000);
  CHECK(out[n - 1].msg == CALL && out[n - 1].wp == 2);
  q.dropped = 0;

  // full of calls alone: another call refused (its caller takes back what it gave), as is anything else
  for (int k = 0; k < MB_HELD_MOST; k++) CHECK(push_call((uintptr_t)k + 1) == MB_HELD_KEPT);
  CHECK(push_call(99999) == MB_HELD_REFUSED);
  CHECK(push_told(1) == MB_HELD_REFUSED);
  CHECK(q.n == MB_HELD_MOST && q.dropped == 0);
  n = mb_held_take_all(&q, out);
  for (int k = 0; k < n; k++) CHECK(out[k].msg == CALL && out[k].wp == (uintptr_t)k + 1);

  // what is said of the window: done in the order said, the last said last; before it is shown or after the start
  mb_first_said s;
  memset(&s, 0, sizeof s);
  int due[MB_SAID_KINDS];
  CHECK(mb_first_said_due(&s, 0, due) == 0 && mb_first_said_due(&s, 1, due) == 0);
  mb_first_said_put(&s, MB_SAID_FRAME);
  mb_first_said_put(&s, MB_SAID_CENTER);
  CHECK(mb_first_said_due(&s, 0, due) == 2 && due[0] == MB_SAID_FRAME && due[1] == MB_SAID_CENTER);  // centred last
  mb_first_said_put(&s, MB_SAID_FRAME);                                                              // framed again
  CHECK(mb_first_said_due(&s, 0, due) == 2 && due[0] == MB_SAID_CENTER && due[1] == MB_SAID_FRAME);  // its frame last
  mb_first_said_put(&s, MB_SAID_TIP);
  mb_first_said_act(&s, 1);
  mb_first_said_put(&s, MB_SAID_FULL_SCREEN);
  mb_first_said_put(&s, MB_SAID_LEVEL);
  mb_first_said_put(&s, MB_SAID_IGNORES_MOUSE);
  mb_first_said_put(&s, MB_SAID_EXCLUDE_CAPTURE);  // kept out of what is captured: before it is ever seen
  CHECK(mb_first_said_due(&s, 0, due) == 6 && due[2] == MB_SAID_FULL_SCREEN && due[3] == MB_SAID_LEVEL &&
        due[4] == MB_SAID_IGNORES_MOUSE && due[5] == MB_SAID_EXCLUDE_CAPTURE);
  // (minimized or zoomed: how it is first shown, never done after; its tip once the run's start has its tray, title)
  CHECK(mb_first_said_due(&s, 1, due) == 1 && due[0] == MB_SAID_TIP);
  CHECK(mb_first_show(&s, 0) == MB_SHOW_MINIMIZED);
  mb_first_said_act(&s, 2);
  CHECK(mb_first_show(&s, 0) == MB_SHOW_ZOOMED);  // the last said
  CHECK(mb_first_show(&s, 1) == MB_SHOW_NORMAL);  // full screen said: normal, whatever else
  mb_first_said_act(&s, 2);                      // a zoom said twice: undone, as it was last left
  CHECK(mb_first_show(&s, 0) == MB_SHOW_AS_PLACED);
  mb_first_said_act(&s, 3);  // closed: once the run has begun
  CHECK(mb_first_said_has(&s, MB_SAID_CLOSE) && mb_first_said_due(&s, 1, due) == 2 && due[1] == MB_SAID_CLOSE);
  mb_first_said_act(&s, 9);  // none such: nothing
  CHECK(mb_first_show(&s, 0) == MB_SHOW_AS_PLACED && mb_first_said_due(&s, 1, due) == 2);

  // its corner before it is made: rounded on Windows 11, none full screen (said, whatever else) or zoomed
  memset(&s, 0, sizeof s);
  CHECK(mb_first_corner(22631, 0, &s) == 8);
  CHECK(mb_first_corner(19045, 0, &s) == 0);
  CHECK(mb_first_corner(22631, 1, &s) == 0);  // full screen said: none (not as a normal window's)
  mb_first_said_act(&s, 2);
  CHECK(mb_first_corner(22631, 0, &s) == 0);  // zoomed
  CHECK(mb_first_corner(22631, 1, &s) == 0);

  // held cloaked primary window initial ShowWindow() command (win_reveal.h):
  // non-held passes through unchanged; held cloaked never activates
  enum {
    TEST_SW_HIDE = 0,
    TEST_SW_SHOWNORMAL = 1,
    TEST_SW_SHOWMINIMIZED = 2,
    TEST_SW_SHOWMAXIMIZED = 3,
    TEST_SW_SHOWNOACTIVATE = 4,
    TEST_SW_SHOW = 5,
    TEST_SW_MINIMIZE = 6,
    TEST_SW_SHOWMINNOACTIVE = 7,
    TEST_SW_SHOWNA = 8,
    TEST_SW_RESTORE = 9,
    TEST_SW_SHOWDEFAULT = 10
  };
  CHECK(mb_win_held_init_show_cmd(0, TEST_SW_SHOW) == TEST_SW_SHOW);
  CHECK(mb_win_held_init_show_cmd(0, TEST_SW_SHOWNORMAL) == TEST_SW_SHOWNORMAL);
  CHECK(mb_win_held_init_show_cmd(0, TEST_SW_SHOWMAXIMIZED) == TEST_SW_SHOWMAXIMIZED);
  CHECK(mb_win_held_init_show_cmd(0, TEST_SW_SHOWMINIMIZED) == TEST_SW_SHOWMINIMIZED);
  CHECK(mb_win_held_init_show_cmd(0, TEST_SW_MINIMIZE) == TEST_SW_MINIMIZE);
  CHECK(mb_win_held_init_show_cmd(0, TEST_SW_SHOWMINNOACTIVE) == TEST_SW_SHOWMINNOACTIVE);

  CHECK(mb_win_held_init_show_cmd(1, TEST_SW_SHOW) == TEST_SW_SHOWNOACTIVATE);
  CHECK(mb_win_held_init_show_cmd(1, TEST_SW_SHOWNORMAL) == TEST_SW_SHOWNOACTIVATE);
  CHECK(mb_win_held_init_show_cmd(1, TEST_SW_SHOWMAXIMIZED) == TEST_SW_SHOWNOACTIVATE);
  CHECK(mb_win_held_init_show_cmd(1, TEST_SW_SHOWNOACTIVATE) == TEST_SW_SHOWNOACTIVATE);
  CHECK(mb_win_held_init_show_cmd(1, TEST_SW_RESTORE) == TEST_SW_SHOWNOACTIVATE);
  CHECK(mb_win_held_init_show_cmd(1, TEST_SW_SHOWDEFAULT) == TEST_SW_SHOWNOACTIVATE);
  CHECK(mb_win_held_init_show_cmd(1, TEST_SW_SHOWMINIMIZED) == TEST_SW_SHOWMINNOACTIVE);
  CHECK(mb_win_held_init_show_cmd(1, TEST_SW_MINIMIZE) == TEST_SW_SHOWMINNOACTIVE);
  CHECK(mb_win_held_init_show_cmd(1, TEST_SW_SHOWMINNOACTIVE) == TEST_SW_SHOWMINNOACTIVE);

  // deferred foreground decision when mb_host_window_show() releases a held primary window
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOW, 0) == 1);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOWNORMAL, 0) == 1);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOWMAXIMIZED, 0) == 1);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_RESTORE, 0) == 1);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOWDEFAULT, 0) == 1);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOW, 1) == 0);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOWNORMAL, 1) == 0);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOWMAXIMIZED, 1) == 0);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOWMINIMIZED, 0) == 0);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_MINIMIZE, 0) == 0);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOWMINNOACTIVE, 0) == 0);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_HIDE, 0) == 0);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOWNOACTIVATE, 0) == 0);
  CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOWNA, 0) == 0);

  // pending maximize restore when SW_SHOWMAXIMIZED was downgraded while held cloaked
  CHECK(mb_win_held_needs_max_restore(1, 0, TEST_SW_SHOWMAXIMIZED) == 1);
  CHECK(mb_win_held_needs_max_restore(0, 0, TEST_SW_SHOWMAXIMIZED) == 0);
  CHECK(mb_win_held_needs_max_restore(1, 1, TEST_SW_SHOWMAXIMIZED) == 0);
  CHECK(mb_win_held_needs_max_restore(1, 0, TEST_SW_SHOW) == 0);
  CHECK(mb_win_held_needs_max_restore(1, 0, TEST_SW_SHOWMINIMIZED) == 0);

  // end-to-end held primary window state machine: cloak -> show_noactivate -> window_show() -> frame -> uncloak -> front
  {
    int win_to_show = 0, win_shown = 0, slot_held = 0, reveal_st = 0, front_pending = 0;
    double retry_at = -1.0, paced_at = -1.0, paced_margin = 0.0;
    int fake_hwnd = 1;
    mock_uncloak_calls = 0;

    // 1. Window created held cloaked with SW_SHOW: downgraded to SW_SHOWNOACTIVATE, no foreground armed yet
    int init_cmd = mb_win_held_init_show_cmd(1, TEST_SW_SHOW);
    CHECK(init_cmd == TEST_SW_SHOWNOACTIVATE && front_pending == 0);

    // 2. App calls mb_host_window_show(): marks to_show and arms deferred foreground
    win_to_show = 1;
    CHECK(mb_win_held_should_front_on_show(TEST_SW_SHOW, 0) == 1);
    CHECK(mb_win_front_defer_if_held(1, &front_pending) == 1 && front_pending == 1);

    // 3. Before first frame is submitted: stays cloaked and front_pending remains armed
    int ready0 = mb_win_try_reveal_win0(&win_to_show, &win_shown, 1, 0);
    CHECK(ready0 == 0 && win_shown == 0);
    int uncloaked0 = mb_win0_reveal_step(&fake_hwnd, &slot_held, &reveal_st, ready0, win_to_show && !win_shown, 0, 0,
                                         10.0, &retry_at, &paced_at, &paced_margin, mock_cloak_ok);
    CHECK(uncloaked0 == 0 && mock_uncloak_calls == 0);
    CHECK(mb_win_front_take_on_uncloak(uncloaked0, 0, 0, &front_pending) == 0 && front_pending == 1);

    // 4. First frame submitted: uncloaks and consumes deferred foreground exactly once
    int ready1 = mb_win_try_reveal_win0(&win_to_show, &win_shown, 1, 1);
    CHECK(ready1 == 1 && win_to_show == 0 && win_shown == 1);
    int uncloaked1 = mb_win0_reveal_step(&fake_hwnd, &slot_held, &reveal_st, ready1, win_to_show && !win_shown, 0, 0,
                                         20.0, &retry_at, &paced_at, &paced_margin, mock_cloak_ok);
    CHECK(uncloaked1 == 1 && mock_uncloak_calls == 1);
    CHECK(mb_win_front_take_on_uncloak(uncloaked1, 0, 0, &front_pending) == 1 && front_pending == 0);
    CHECK(mb_win_front_take_on_uncloak(1, 0, 0, &front_pending) == 0);
  }

  // held minimized window never arms foreground and stays un-fronted on uncloak
  {
    int front_pending = 0;
    CHECK(mb_win_held_init_show_cmd(1, TEST_SW_SHOWMINIMIZED) == TEST_SW_SHOWMINNOACTIVE);
    if (mb_win_held_should_front_on_show(TEST_SW_SHOWMINIMIZED, 0)) {
      mb_win_front_defer_if_held(1, &front_pending);
    }
    CHECK(front_pending == 0);
    CHECK(mb_win_front_take_on_uncloak(1, 0, 0, &front_pending) == 0);
  }

  // deferred foreground cleared if hidden or closing before uncloak
  {
    int front_pending = 0;
    CHECK(mb_win_front_defer_if_held(1, &front_pending) == 1 && front_pending == 1);
    CHECK(mb_win_front_take_on_uncloak(1, 0, 1, &front_pending) == 0 && front_pending == 0);
    CHECK(mb_win_front_defer_if_held(1, &front_pending) == 1 && front_pending == 1);
    CHECK(mb_win_front_take_on_uncloak(1, 1, 0, &front_pending) == 0 && front_pending == 0);
  }

  // window_hold() + mb_app_reveal_after_frame(0) (without mb_host_window_show): uncloaking clears the startup hold
  // so win_slot_hidden() stops keeping the visible window click-through (WS_EX_LAYERED | WS_EX_TRANSPARENT)
  {
    int window_held = 1, win_to_show = 0, win_shown = 0, slot_held = 0, reveal_st = 1, cloaked = 1;
    double retry_at = -1.0, paced_at = -1.0, paced_margin = 0.0;
    int fake_hwnd = 1;
    mock_uncloak_calls = 0;

    // 1. While waiting for reveal frame (reveal_st == 1): stays cloaked, held, and click-through
    int u0 = mb_win0_reveal_step(&fake_hwnd, &slot_held, &reveal_st, 0, 0, 0, 0, 10.0, &retry_at, &paced_at,
                                 &paced_margin, mock_cloak_ok);
    mb_win0_clear_hold_on_uncloak(u0, window_held, &win_to_show, &win_shown);
    CHECK(u0 == 0 && win_shown == 0 && mock_uncloak_calls == 0);
    CHECK(mb_win_effective_ignores(0, cloaked, 0, window_held && !win_shown, 0, 0, 0) == 1);

    // 2. When keep_cloaked prevents uncloak even after reveal frame is ready: hold and click-through stay on
    reveal_st = 2;
    int u_kept = mb_win0_reveal_step(&fake_hwnd, &slot_held, &reveal_st, 0, 0, 0, 1, 20.0, &retry_at, &paced_at,
                                     &paced_margin, mock_cloak_ok);
    mb_win0_clear_hold_on_uncloak(u_kept, window_held, &win_to_show, &win_shown);
    CHECK(u_kept == 0 && win_shown == 0 && mock_uncloak_calls == 0);
    CHECK(mb_win_effective_ignores(0, cloaked, 0, window_held && !win_shown, 0, 0, 0) == 1);

    // 3. Reveal frame ready and uncloaked: hold clears and click-through turns off immediately
    reveal_st = 2;
    int u1 = mb_win0_reveal_step(&fake_hwnd, &slot_held, &reveal_st, 0, 0, 0, 0, 30.0, &retry_at, &paced_at,
                                 &paced_margin, mock_cloak_ok);
    if (u1) cloaked = 0;
    mb_win0_clear_hold_on_uncloak(u1, window_held, &win_to_show, &win_shown);
    CHECK(u1 == 1 && mock_uncloak_calls == 1 && win_shown == 1 && win_to_show == 0 && reveal_st == 0);
    CHECK(mb_win_effective_ignores(0, cloaked, 0, window_held && !win_shown, 0, 0, 0) == 0);
  }

  // One Present a beat taken by the device, all its windows together (a software adapter's): four windows, the first
  // with a new frame every beat, the others one still frame each. Each is seen, and in turn, the first held back least.
  {
    int first = 0, moving = 0, seen[4] = {0, 0, 0, 0}, owed[4] = {0, 0, 0, 0};
    for (int beat = 1; beat <= 40; beat++) {
      int room = 1;
      for (int i = 0; i < 4; i++) {
        int k = (first + i) % 4;
        if (k > 0 && seen[k]) continue;
        owed[k] = !room;
        if (!room) continue;
        room = 0;
        seen[k] = beat;
        moving += k == 0;
      }
      first = mb_win_round_first(owed, 4, first);
    }
    CHECK(seen[1] == 2 && seen[2] == 3 && seen[3] == 4);
    CHECK(moving == 37);
    // none refused: from the first; the next refused, from where the last round began
    int none[4] = {0, 0, 0, 0}, two[4] = {0, 1, 0, 1};
    CHECK(mb_win_round_first(none, 4, 3) == 0);
    CHECK(mb_win_round_first(two, 4, 0) == 1 && mb_win_round_first(two, 4, 2) == 3);
  }

  if (failures) return 1;
  printf("first_window_test: ok\n");
  return 0;
}
