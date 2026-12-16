// Each window's wake its own (wake_slots.h): neither window's frame takes back the other's, a wake met wakes its own
// window alone, the run's own wakes every window.
#include <stdio.h>
#include <stdlib.h>

#include "wake_slots.h"

static int fails;
#define CHECK(c, ...)                         \
  do {                                        \
    if (!(c)) {                               \
      fprintf(stderr, "FAIL %d: ", __LINE__); \
      fprintf(stderr, __VA_ARGS__);           \
      fprintf(stderr, "\n");                  \
      fails++;                                \
    }                                         \
  } while (0)

static int woken[MB_WAKE_SLOTS + 1];
static void on_due(int k, void *ctx) {
  (void)ctx;
  woken[k == MB_WAKE_LOOSE ? MB_WAKE_SLOTS : k]++;
}
static void woken_clear(void) {
  for (int k = 0; k <= MB_WAKE_SLOTS; k++) woken[k] = 0;
}

int main(void) {
  // (as a static one is made, all zero: none asked, none met, an ask kept)
  MBWakeSlots z = {0};
  CHECK(mb_wake_slots_next(&z) < 0.0, "none asked as made: %f", mb_wake_slots_next(&z));
  woken_clear();
  CHECK(mb_wake_slots_due(&z, 1.0e9, on_due, NULL) == 0, "none met as made");
  mb_wake_slots_ask(&z, 2, 50.0);
  CHECK(mb_wake_slots_next(&z) == 50.0, "an ask kept as made: %f", mb_wake_slots_next(&z));
  // (a wake for the moment 0 itself is a wake)
  mb_wake_slots_ask(&z, 3, 0.0);
  CHECK(mb_wake_slots_next(&z) == 0.0, "a wake at 0 kept: %f", mb_wake_slots_next(&z));

  MBWakeSlots w;
  mb_wake_slots_init(&w);
  CHECK(mb_wake_slots_next(&w) < 0.0, "none at first");

  // (window 0's frame asks a wake at 100; window 1's frame, drawn after it, asks one at 250)
  mb_wake_slots_frame_begun(&w, 0);
  mb_wake_slots_ask(&w, 0, 100.0);
  mb_wake_slots_frame_begun(&w, 1);
  mb_wake_slots_ask(&w, 1, 250.0);
  CHECK(w.armed[0] && w.at[0] == 100.0, "window 1's frame took back window 0's wake: %f", w.at[0]);
  CHECK(mb_wake_slots_next(&w) == 100.0, "the earliest waited for: %f", mb_wake_slots_next(&w));

  // (at 100: window 0 alone woken)
  woken_clear();
  CHECK(mb_wake_slots_due(&w, 100.0, on_due, NULL) == 1, "one met at 100");
  CHECK(woken[0] == 1 && woken[1] == 0, "window 0 alone woken: %d %d", woken[0], woken[1]);
  CHECK(mb_wake_slots_next(&w) == 250.0, "window 1's still waited for: %f", mb_wake_slots_next(&w));

  // (window 0's frame for it asks nothing more; window 1's wake comes at its time)
  mb_wake_slots_frame_begun(&w, 0);
  woken_clear();
  CHECK(mb_wake_slots_due(&w, 249.0, on_due, NULL) == 0, "nothing met before 250");
  CHECK(mb_wake_slots_due(&w, 250.5, on_due, NULL) == 1 && woken[1] == 1 && woken[0] == 0, "window 1 alone at 250");
  CHECK(mb_wake_slots_next(&w) < 0.0, "none left");

  // (a window's own frame lets go of its wake: one it no longer asks is not met)
  mb_wake_slots_ask(&w, 2, 400.0);
  mb_wake_slots_frame_begun(&w, 2);
  woken_clear();
  CHECK(mb_wake_slots_due(&w, 500.0, on_due, NULL) == 0, "a wake its own frame let go of is not met");

  // (the earliest of a window's asks kept; one closed is gone)
  mb_wake_slots_ask(&w, 3, 700.0);
  mb_wake_slots_ask(&w, 3, 650.0);
  mb_wake_slots_ask(&w, 3, 900.0);
  CHECK(w.armed[3] && w.at[3] == 650.0, "the earliest kept: %f", w.at[3]);
  mb_wake_slots_drop(&w, 3);
  CHECK(mb_wake_slots_next(&w) < 0.0, "closed: gone");

  // (the run's own wake, no window in place: met once, every window's frame asked by whoever meets it)
  mb_wake_slots_ask(&w, MB_WAKE_LOOSE, 1000.0);
  mb_wake_slots_ask(&w, 1, 1200.0);
  CHECK(mb_wake_slots_next(&w) == 1000.0, "the run's waited for: %f", mb_wake_slots_next(&w));
  woken_clear();
  CHECK(mb_wake_slots_due(&w, 1000.0, on_due, NULL) == 1 && woken[MB_WAKE_SLOTS] == 1 && woken[1] == 0,
        "the run's met alone at 1000");
  CHECK(mb_wake_slots_next(&w) == 1200.0, "window 1's kept: %f", mb_wake_slots_next(&w));

  // (not a number: never asked)
  mb_wake_slots_ask(&w, 0, NAN);
  CHECK(!w.armed[0], "NaN never asked");

  if (fails) {
    fprintf(stderr, "wake_slots_test: %d failed\n", fails);
    return 1;
  }
  printf("wake_slots_test: ok\n");
  return 0;
}
