// Hide to tray decisions (packages/host/native/tray_hide.h) shared by the Windows and Linux hosts.
//   cc -Wall -Wextra -Werror -Ipackages/host/native packages/host/tests/tray_hide_test.c -o target/tray_hide_test
#include <stdio.h>
#include <string.h>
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

  // The icon's hover tip held off while its menu is up (the native one, or a window shown as it); back after.
  CHECK(mb_tray_tip_held(1, 0) == 1);
  CHECK(mb_tray_tip_held(0, 1) == 1);
  CHECK(mb_tray_tip_held(1, 1) == 1);
  CHECK(mb_tray_tip_held(0, 0) == 0);
  // Its words: the app's "tooltip" where given, else the app's name.
  CHECK(strcmp(mb_tray_tip_words("Example: 3 new", "Example"), "Example: 3 new") == 0);
  CHECK(strcmp(mb_tray_tip_words("", "Example"), "Example") == 0);
  CHECK(strcmp(mb_tray_tip_words(NULL, "Example"), "Example") == 0);
  CHECK(strcmp(mb_tray_tip_words(NULL, NULL), "") == 0);

  // A window of role "tray_menu" holds the tip off only while it is seen: not made ahead hidden (cloaked, visible:
  // false), minimized, closing or gone.
  CHECK(mb_tray_menu_window_shown(1, 0, 0, 1, 0) == 1);
  CHECK(mb_tray_menu_window_shown(1, 0, 1, 1, 0) == 0);  // made ahead with visible:false, WS_VISIBLE and cloaked
  CHECK(mb_tray_menu_window_shown(1, 0, 0, 1, 1) == 0);  // minimized
  CHECK(mb_tray_menu_window_shown(1, 1, 0, 1, 0) == 0);  // being closed
  CHECK(mb_tray_menu_window_shown(1, 0, 0, 0, 0) == 0);  // not visible
  CHECK(mb_tray_menu_window_shown(0, 0, 0, 1, 0) == 0);  // no window

  // The words: each {app} the app's name; cut where they are too long at a character's end, never in one.
  {
    char out[64];
    mb_tray_tip_put_words(out, sizeof out, "{app}: 3 new", "Example");
    CHECK(strcmp(out, "Example: 3 new") == 0);
    mb_tray_tip_put_words(out, sizeof out, "{app} and {app}", "Ex");
    CHECK(strcmp(out, "Ex and Ex") == 0);
    mb_tray_tip_put_words(out, sizeof out, "", "Example");
    CHECK(strcmp(out, "") == 0);
    mb_tray_tip_put_words(out, sizeof out, "{ap", "Example");
    CHECK(strcmp(out, "{ap") == 0);
    // (8 bytes room: "ab" then a 3-byte character twice, the second cut, so "ab" and the first alone)
    char cut8[8];
    mb_tray_tip_put_words(cut8, sizeof cut8, "ab\xe4\xb8\xad\xe6\x96\x87", "x");
    CHECK(strcmp(cut8, "ab\xe4\xb8\xad") == 0);
    // (a 4-byte emoji cut at each of its bytes: none of it kept)
    for (size_t cap = 2; cap <= 5; cap++) {
      char e[8];
      mb_tray_tip_put_words(e, cap, "\xf0\x9f\x98\x80", "x");
      CHECK(strcmp(e, cap == 5 ? "\xf0\x9f\x98\x80" : "") == 0);
    }
    // (the name cut too, where it is what fills the words)
    mb_tray_tip_put_words(cut8, sizeof cut8, "a{app}", "\xe4\xb8\xad\xe6\x96\x87\xe4\xb8\xad");
    CHECK(strcmp(cut8, "a\xe4\xb8\xad\xe6\x96\x87") == 0);
    // (exactly full: kept whole)
    mb_tray_tip_put_words(cut8, sizeof cut8, "1234567", "x");
    CHECK(strcmp(cut8, "1234567") == 0);
  }

  // the run's start: an app id puts it; a tray menu said with "left":"event" before the window puts it without one
  CHECK(mb_tray_put_at_start(1, 0) == 1);
  CHECK(mb_tray_put_at_start(1, 1) == 1);
  CHECK(mb_tray_put_at_start(0, 1) == 1);
  CHECK(mb_tray_put_at_start(0, 0) == 0);

  if (failures) return 1;
  printf("tray_hide_test: ok\n");
  return 0;
}
