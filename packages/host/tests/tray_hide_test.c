// Hide to tray decisions (packages/host/native/tray_hide.h) shared by the Windows and Linux hosts.
//   cc -Wall -Wextra -Werror -Ipackages/host/native packages/host/tests/tray_hide_test.c -o target/tray_hide_test
#include <stdio.h>
#include "tray_hide.h"

static int failures;
#define CHECK(c)                                                    \
  do {                                                              \
    if (!(c)) {                                                     \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failures++;                                                   \
    }                                                               \
  } while (0)

int main(void) {
  // window_hide: the policy off hides as before, whatever the tray.
  CHECK(mb_tray_hide_on_hide(0, 0, 1) == MB_TRAY_HIDE_PLAIN);
  CHECK(mb_tray_hide_on_hide(0, 1, 1) == MB_TRAY_HIDE_PLAIN);
  // On with a tray icon: to it, marked (shown or not).
  CHECK(mb_tray_hide_on_hide(1, 1, 1) == MB_TRAY_HIDE_TO_TRAY);
  CHECK(mb_tray_hide_on_hide(1, 1, 0) == MB_TRAY_HIDE_TO_TRAY);
  // On with no tray icon: a shown window minimized, never hidden out of reach; one not shown yet stays as it is.
  CHECK(mb_tray_hide_on_hide(1, 0, 1) == MB_TRAY_HIDE_MINIMIZE);
  CHECK(mb_tray_hide_on_hide(1, 0, 0) == MB_TRAY_HIDE_PLAIN);

  // Minimize: to the tray only for the first window, the policy on and an icon there.
  CHECK(mb_tray_minimize_to_tray(1, 1, 1) == 1);
  CHECK(mb_tray_minimize_to_tray(0, 1, 1) == 0);
  CHECK(mb_tray_minimize_to_tray(1, 0, 1) == 0);
  CHECK(mb_tray_minimize_to_tray(1, 1, 0) == 0);

  // The icon lost (TaskbarCreated whose re-add failed, the SNI watcher gone): a window hidden to it comes back.
  CHECK(mb_tray_lost_restores(0, 1, 0) == 1);
  // The icon put again, the window not in the tray, or already shown: nothing.
  CHECK(mb_tray_lost_restores(1, 1, 0) == 0);
  CHECK(mb_tray_lost_restores(0, 0, 0) == 0);
  CHECK(mb_tray_lost_restores(0, 1, 1) == 0);


  // the run's start: an app id puts it; a tray menu said with "left":"event" before the window puts it without one
  CHECK(mb_tray_put_at_start(1, 0) == 1);
  CHECK(mb_tray_put_at_start(1, 1) == 1);
  CHECK(mb_tray_put_at_start(0, 1) == 1);
  CHECK(mb_tray_put_at_start(0, 0) == 0);

  if (failures) return 1;
  printf("tray_hide_test: ok\n");
  return 0;
}
