// Pure C unit tests for Linux page-key re-injection deduplication and held-key/repeat tracking (linux_page_keys.h).
#include <assert.h>
#include <stdio.h>
#include <stdint.h>

#include "../native/linux_page_keys.h"

typedef struct {
  MBLinuxOfferedEvents offered;
  MBLinuxHeldKeys held;
  int asks;
  int last_repeat;
  int key_ups;
  int32_t last_up_code;
} Harness;

// Mirrors on_event + mb_host_page_key interaction.
static int dispatch_press(Harness *h, const void *ev, uint32_t time, uint32_t keycode, uint32_t keyval,
                          uint32_t state, int32_t code, int app_takes) {
  if (mb_linux_offered_consume(&h->offered, ev, time, keycode, keyval, state)) return 0;
  h->asks++;
  int is_repeat = mb_linux_held_has(&h->held, keycode);
  h->last_repeat = is_repeat;
  mb_linux_held_record(&h->held, keycode, code, 0);
  if (app_takes) {
    mb_linux_held_record(&h->held, keycode, code, 1);
    return 1;
  }
  mb_linux_offered_mark(&h->offered, ev, time, keycode, keyval, state);
  return 0;
}

static int dispatch_release(Harness *h, uint32_t keycode) {
  int32_t code = mb_linux_held_take(&h->held, keycode);
  if (code) {
    h->key_ups++;
    h->last_up_code = code;
    return 1;
  }
  return 0;
}

static void test_reinjected_event_asked_once(void) {
  Harness h = {0};
  int ev_tag = 1;
  const void *ev = &ev_tag;

  // Initial press: app rejects -> event marked offered so WebKitGTK re-injection is skipped.
  assert(dispatch_press(&h, ev, 100, 56, 'b', 4, 1098, 0) == 0);
  assert(h.asks == 1 && h.last_repeat == 0);

  // WebKitGTK re-injects the exact same GdkEvent*: must NOT re-ask app or report repeat.
  assert(dispatch_press(&h, ev, 100, 56, 'b', 4, 1098, 0) == 0);
  assert(h.asks == 1 && h.last_repeat == 0);

  // Consume clears the slot so a later recycled event with the same tuple is still treated as a fresh press.
  assert(dispatch_release(&h, 56) == 0);
  assert(h.held.count == 0 && h.key_ups == 0);
  assert(dispatch_press(&h, ev, 100, 56, 'b', 4, 1098, 0) == 0);
  assert(h.asks == 2 && h.last_repeat == 0);
}

static void test_slow_page_reinject_after_release(void) {
  Harness h = {0};
  int ev1 = 1, ev2 = 2;

  // Press rejected -> release -> slow page re-injects ev1 -> next press ev2 must have is_repeat == 0.
  assert(dispatch_press(&h, &ev1, 200, 56, 'b', 4, 1098, 0) == 0);
  assert(h.asks == 1 && h.last_repeat == 0);
  assert(dispatch_release(&h, 56) == 0);
  assert(h.held.count == 0);

  // Delayed WebKitGTK re-injection after release must NOT ask app or leak a held_keys entry.
  assert(dispatch_press(&h, &ev1, 200, 56, 'b', 4, 1098, 0) == 0);
  assert(h.asks == 1);
  assert(h.held.count == 0);

  // Next real press reports is_repeat == 0.
  assert(dispatch_press(&h, &ev2, 350, 56, 'b', 4, 1098, 0) == 0);
  assert(h.asks == 2 && h.last_repeat == 0);
}

static void test_hold_to_talk_keeps_taken_across_rejected_repeat(void) {
  Harness h = {0};
  int ev1 = 1, ev2 = 2, ev3 = 3;

  // Initial press taken (1).
  assert(dispatch_press(&h, &ev1, 10, 65, ' ', 0, 1032, 1) == 1);
  assert(h.last_repeat == 0);

  // Repeat presses rejected (0): must report repeat == 1 and MUST NOT clear taken back to 0.
  assert(dispatch_press(&h, &ev2, 410, 65, ' ', 0, 1032, 0) == 0);
  assert(h.last_repeat == 1);
  assert(dispatch_press(&h, &ev3, 460, 65, ' ', 0, 1032, 0) == 0);
  assert(h.last_repeat == 1);

  // Release MUST still deliver MB_OUTSIDE_KEY_UP.
  assert(dispatch_release(&h, 65) == 1);
  assert(h.key_ups == 1 && h.last_up_code == 1032 && h.held.count == 0);
}

static void test_all_rejected_emits_no_key_up_and_reports_repeats(void) {
  Harness h = {0};
  int ev1 = 1, ev2 = 2, ev3 = 3;

  assert(dispatch_press(&h, &ev1, 10, 42, 'g', 4, 1103, 0) == 0);
  assert(h.last_repeat == 0);
  assert(dispatch_press(&h, &ev2, 410, 42, 'g', 4, 1103, 0) == 0);
  assert(h.last_repeat == 1);
  assert(dispatch_press(&h, &ev3, 460, 42, 'g', 4, 1103, 0) == 0);
  assert(h.last_repeat == 1);

  assert(dispatch_release(&h, 42) == 0);
  assert(h.key_ups == 0 && h.held.count == 0);
}

static void test_release_all_only_returns_taken(void) {
  MBLinuxHeldKeys held = {0};
  mb_linux_held_record(&held, 10, 1001, 0);
  mb_linux_held_record(&held, 20, 1002, 1);
  mb_linux_held_record(&held, 30, 1003, 1);
  mb_linux_held_record(&held, 30, 1003, 0);  // must stay taken
  int32_t out[MB_LINUX_HELD_CAP];
  int n = mb_linux_held_release_all(&held, out);
  assert(held.count == 0);
  assert(n == 2 && out[0] == 1002 && out[1] == 1003);
}

int main(void) {
  test_reinjected_event_asked_once();
  test_slow_page_reinject_after_release();
  test_hold_to_talk_keeps_taken_across_rejected_repeat();
  test_all_rejected_emits_no_key_up_and_reports_repeats();
  test_release_all_only_returns_taken();
  printf("linux_page_keys_test: ok\n");
  return 0;
}
