// The first window closed by its person and put away on Windows (packages/host/native/win_put_away.h): set as it is
// closed, kept as it is minimized by its own put away, let go of as its person restores it from the taskbar; never
// said of a window shown; a window minimized by its person, or hidden by the app, never set.

#include <stdio.h>

#include "win_put_away.h"

static int failed;

static void expect(const char *what, int got, int want) {
  if (got != want) {
    fprintf(stderr, "FAIL %s: %d, want %d\n", what, got, want);
    failed = 1;
  }
}

int main(void) {
  // (closed where there is no notification area: put away, minimized; its own WM_SIZE minimized keeps it)
  int put_away = 1;
  expect("its own minimizing changes nothing", mb_win_put_away_sized(&put_away, 1, 1), 0);
  expect("put away, minimized", mb_win_put_away_bit(put_away, 0), 4);
  // (a WM_SIZE while it is hidden, a screen's change: it stays put away)
  expect("sized while hidden changes nothing", mb_win_put_away_sized(&put_away, 0, 0), 0);
  expect("still put away", mb_win_put_away_bit(put_away, 0), 4);
  // (restored from the taskbar: out again, told once)
  expect("restored from the taskbar lets it go", mb_win_put_away_sized(&put_away, 0, 1), 1);
  expect("out again", put_away, 0);
  expect("out: no bit", mb_win_put_away_bit(put_away, 1), 0);
  expect("sized again changes nothing", mb_win_put_away_sized(&put_away, 0, 1), 0);
  // (minimized by its person, or hidden by the app: never put away)
  expect("minimized by its person", mb_win_put_away_sized(&put_away, 1, 1), 0);
  expect("minimized by its person: no bit", mb_win_put_away_bit(put_away, 0), 0);
  // (put away and shown again otherwise than brought back: never said of a shown window)
  expect("put away but shown: no bit", mb_win_put_away_bit(1, 1), 0);
  if (failed) return 1;
  printf("win_put_away_test: ok\n");
  return 0;
}
