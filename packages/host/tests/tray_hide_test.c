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

  // Re-adding the tray icon (Explorer restart / win_can_hide_to_tray): suppressed strictly blocks re-adding.
  CHECK(mb_tray_should_readd(1, 0, 0) == 1);
  CHECK(mb_tray_should_readd(0, 1, 0) == 1);
  CHECK(mb_tray_should_readd(0, 0, 0) == 0);
  CHECK(mb_tray_should_readd(1, 0, 1) == 0);
  CHECK(mb_tray_should_readd(1, 1, 1) == 0);
  CHECK(mb_tray_should_readd(0, 1, 1) == 0);

  // Primary window close policy: tray present always hides to tray; without tray, default minimizes and opt-in quits.
  CHECK(mb_tray_close_action(1, 0) == MB_TRAY_CLOSE_HIDE_TO_TRAY);
  CHECK(mb_tray_close_action(1, 1) == MB_TRAY_CLOSE_HIDE_TO_TRAY);
  CHECK(mb_tray_close_action(0, 0) == MB_TRAY_CLOSE_MINIMIZE);
  CHECK(mb_tray_close_action(0, 1) == MB_TRAY_CLOSE_QUIT);

  // Windows StartupApproved\Run status decoding:
  {
    const uint8_t en02[12] = {0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t en06[12] = {0x06, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    const uint8_t dis03[12] = {0x03, 0, 0, 0, 1, 2, 3, 4, 5, 6, 7, 8};
    const uint8_t dis07[12] = {0x07, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    CHECK(mb_win_startup_approved_enabled(0, MB_WIN_REG_BINARY, dis03, sizeof dis03) == 1);  // absent -> enabled
    CHECK(mb_win_startup_approved_enabled(1, MB_WIN_REG_BINARY, en02, sizeof en02) == 1);
    CHECK(mb_win_startup_approved_enabled(1, MB_WIN_REG_BINARY, en06, sizeof en06) == 1);
    CHECK(mb_win_startup_approved_enabled(1, MB_WIN_REG_BINARY, dis03, sizeof dis03) == 0);
    CHECK(mb_win_startup_approved_enabled(1, MB_WIN_REG_BINARY, dis07, sizeof dis07) == 0);
    CHECK(mb_win_startup_approved_enabled(1, 1u /* REG_SZ */, dis03, sizeof dis03) == 1);   // non-binary -> enabled
    CHECK(mb_win_startup_approved_enabled(1, MB_WIN_REG_BINARY, dis03, 0) == 1);            // empty -> enabled
    CHECK(mb_win_startup_approved_enabled(1, MB_WIN_REG_BINARY, NULL, 12) == 1);            // NULL -> enabled
  }

  // Windows MSIX package identity + StartupTaskState decoding:
  {
    CHECK(mb_win_package_identity_from_query(122L /* ERROR_INSUFFICIENT_BUFFER */, 0u) == 1);
    CHECK(mb_win_package_identity_from_query(0L /* ERROR_SUCCESS */, 42u) == 1);
    CHECK(mb_win_package_identity_from_query(0L, 0u) == 0);
    CHECK(mb_win_package_identity_from_query(15700L /* APPMODEL_ERROR_NO_PACKAGE */, 0u) == 0);

    CHECK(mb_win_startup_task_state_enabled(MB_WIN_STARTUP_TASK_DISABLED) == 0);
    CHECK(mb_win_startup_task_state_enabled(MB_WIN_STARTUP_TASK_DISABLED_BY_USER) == 0);
    CHECK(mb_win_startup_task_state_enabled(MB_WIN_STARTUP_TASK_ENABLED) == 1);
    CHECK(mb_win_startup_task_state_enabled(MB_WIN_STARTUP_TASK_DISABLED_BY_POLICY) == 0);
    CHECK(mb_win_startup_task_state_enabled(MB_WIN_STARTUP_TASK_ENABLED_BY_POLICY) == 1);
    CHECK(mb_win_startup_task_state_enabled(-1) == 0);
    CHECK(mb_win_startup_task_state_enabled(99) == 0);

    CHECK(mb_win_startup_task_set_ok(1, MB_WIN_STARTUP_TASK_ENABLED) == 1);
    CHECK(mb_win_startup_task_set_ok(1, MB_WIN_STARTUP_TASK_ENABLED_BY_POLICY) == 1);
    CHECK(mb_win_startup_task_set_ok(1, MB_WIN_STARTUP_TASK_DISABLED_BY_USER) == 0);
    CHECK(mb_win_startup_task_set_ok(1, MB_WIN_STARTUP_TASK_DISABLED_BY_POLICY) == 0);
    CHECK(mb_win_startup_task_set_ok(0, MB_WIN_STARTUP_TASK_DISABLED) == 1);
    CHECK(mb_win_startup_task_set_ok(0, MB_WIN_STARTUP_TASK_DISABLED_BY_USER) == 1);
    CHECK(mb_win_startup_task_set_ok(0, MB_WIN_STARTUP_TASK_DISABLED_BY_POLICY) == 1);
    CHECK(mb_win_startup_task_set_ok(0, MB_WIN_STARTUP_TASK_ENABLED_BY_POLICY) == 0);
  }

  if (failures) return 1;
  printf("tray_hide_test: ok\n");
  return 0;
}
