// scroll_phase.h: what a smooth scroll in a surface's points is told the app as (linux_app.c's scroll): a touchpad's
// fingers moving 1, its stop 2, another smooth source (a TrackPoint, which may never say a stop) 0, its stop 2 still.
#include "scroll_phase.h"

#include <stdio.h>

static int failed;

static void expect(int stop, int touchpad, int want, const char *what) {
  int got = mb_scroll_phase(stop, touchpad);
  if (got != want) {
    fprintf(stderr, "%s: phase %d, want %d\n", what, got, want);
    failed = 1;
  }
}

int main(void) {
  expect(0, 1, 1, "touchpad fingers moving");
  expect(1, 1, 2, "touchpad stop");
  expect(0, 0, 0, "trackpoint sample, no stop promised");
  expect(1, 0, 2, "trackpoint stop, where one is said");
  if (failed) return 1;
  printf("scroll_phase_test: ok\n");
  return 0;
}
