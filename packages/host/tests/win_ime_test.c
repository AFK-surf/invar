#include <stdio.h>
#include <stdlib.h>
#include "win_ime.h"

static int failures = 0;

static void check(int cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    failures++;
  }
}

int main(void) {
  int32_t session = 0;
  check(!mb_win_ime_change_session(&session, 0), "idle frame keeps session");
  check(mb_win_ime_change_session(&session, 1) && session == 1, "first field starts session");
  check(!mb_win_ime_change_session(&session, 1), "same epoch preserves composition");
  check(mb_win_ime_change_session(&session, 2), "authoritative edit resets even without preedit");
  check(mb_win_ime_change_session(&session, -3), "key catcher starts its own session");
  check(mb_win_ime_change_session(&session, 0) && session == 0, "blur resets session");

  int win0_tag = 0;
  int win1_tag = 0;
  const void *h0 = &win0_tag;
  const void *h1 = &win1_tag;

  // Focused window may place IME/caret when active; inactive window cannot.
  check(mb_win_ime_can_place(1, h0, h0) == 1, "focused active window can place IME");
  check(mb_win_ime_can_place(0, h0, h0) == 0, "focused inactive window cannot place IME");

  // Non-focused window painting on the same UI thread must NOT move the shared caret or HIMC.
  check(mb_win_ime_can_place(1, h1, h0) == 0, "background window must not place IME while win0 has focus");
  check(mb_win_ime_can_place(1, h0, NULL) == 0, "window must not place IME when focus is NULL");
  check(mb_win_ime_can_place(1, NULL, NULL) == 0, "NULL slot hwnd never matches NULL focus");

  // System caret creation/destruction is thread-global and must be gated to the focused window.
  check(mb_win_ime_should_create_caret(1, 0, h0, h0) == 1, "focused window creates caret on 0->1");
  check(mb_win_ime_should_create_caret(1, 1, h0, h0) == 0, "focused window does not recreate caret on 1->1");
  check(mb_win_ime_should_create_caret(1, 0, h1, h0) == 0, "background window must not create caret");

  check(mb_win_ime_should_destroy_caret(0, 1, h0, h0) == 1, "focused window destroys caret on 1->0");
  check(mb_win_ime_should_destroy_caret(0, 0, h0, h0) == 0, "focused window does not destroy caret on 0->0");
  check(mb_win_ime_should_destroy_caret(0, 1, h1, h0) == 0, "background window must not destroy focused window caret");

  // Cancelling composition on the shared thread-default HIMC is only safe for the focused window.
  check(mb_win_ime_can_cancel_composition(h0, h0) == 1, "focused window may cancel HIMC composition");
  check(mb_win_ime_can_cancel_composition(h1, h0) == 0, "background window must not cancel focused window composition");
  check(mb_win_ime_can_cancel_composition(h0, NULL) == 0, "no window cancels HIMC when focus is NULL");

  // The system caret is as tall as the caret's line in pixels (re-made when a taller field takes the input method),
  // never of no height.
  check(mb_win_ime_caret_px(197, 233) == 36, "caret as tall as a 36px line");
  check(mb_win_ime_caret_px(204, 223) == 19, "caret as tall as a 19px line");
  check(mb_win_ime_caret_px(10, 10) == 1, "a line of no height still has a 1px caret");
  check(mb_win_ime_caret_px(10, 4) == 1, "an upside-down line still has a 1px caret");

  // IMR_QUERYCHARPOSITION is answered only where the caret is known to be the character asked for: the first
  // character (0), by the focused window with an active field, before anything is composed.
  check(mb_win_ime_answers_char_pos(1, h0, h0, 0, 0) == 1, "char 0 answered before a composition");
  check(mb_win_ime_answers_char_pos(1, h0, h0, 1, 0) == 0, "char 1 not answered before a composition");
  check(mb_win_ime_answers_char_pos(1, h0, h0, 2, 0) == 0, "char 2 not answered before a composition");
  check(mb_win_ime_answers_char_pos(1, h0, h0, 999, 0) == 0, "char 999 not answered before a composition");
  // (a composition under way: none answered, the first character included: the caret is at the composition's
  // cursor by then, not at its start)
  check(mb_win_ime_answers_char_pos(1, h0, h0, 0, 2) == 0, "char 0 not answered once 2 are composed");
  check(mb_win_ime_answers_char_pos(1, h0, h0, 1, 2) == 0, "char 1 not answered once 2 are composed");
  check(mb_win_ime_answers_char_pos(1, h0, h0, 2, 2) == 0, "char 2 not answered once 2 are composed");
  check(mb_win_ime_answers_char_pos(1, h0, h0, 999, 2) == 0, "char 999 not answered once 2 are composed");
  // (not the focused window, no focus at all, or no active field: never)
  check(mb_win_ime_answers_char_pos(1, h1, h0, 0, 0) == 0, "background window does not answer char 0");
  check(mb_win_ime_answers_char_pos(1, h0, NULL, 0, 0) == 0, "no window answers char 0 when focus is NULL");
  check(mb_win_ime_answers_char_pos(0, h0, h0, 0, 0) == 0, "focused window without an active field does not answer");

  // WebView focus recovery guard matrix:
  int child_tag = 0;
  const void *child_hwnd = &child_tag;
  check(mb_win_ime_should_steal_focus(1, 0, 0, 1, 1, h0, child_hwnd, 1, 1) == 1,
        "activating field reclaims focus from same-window Invar web view");
  check(mb_win_ime_should_steal_focus(1, 1, 1, 1, 1, h0, child_hwnd, 1, 1) == 1,
        "switching field session (was==1, recovery_pending==1) reclaims focus from same-window Invar web view");
  check(mb_win_ime_should_steal_focus(1, 1, 0, 1, 1, h0, child_hwnd, 1, 1) == 0,
        "already-active field without session change does not re-steal focus on redraw");
  check(mb_win_ime_should_steal_focus(0, 0, 1, 1, 1, h0, child_hwnd, 1, 1) == 0,
        "inactive field does not steal focus even when recovery_pending is set");
  check(mb_win_ime_should_steal_focus(1, 0, 0, 0, 1, h0, child_hwnd, 1, 1) == 0,
        "non-foreground window never steals focus");
  check(mb_win_ime_should_steal_focus(1, 0, 0, 1, 0, h0, child_hwnd, 1, 1) == 0,
        "non-activating embedded surface never steals focus");
  check(mb_win_ime_should_steal_focus(1, 0, 0, 1, 1, h0, h0, 0, 1) == 0,
        "window already holding focus does not call SetFocus again");
  check(mb_win_ime_should_steal_focus(1, 0, 0, 1, 1, h0, child_hwnd, 0, 1) == 0,
        "cross-window child hwnd never steals focus");
  check(mb_win_ime_should_steal_focus(1, 0, 0, 1, 1, h0, child_hwnd, 1, 0) == 0,
        "external non-Invar control never loses focus");
  check(mb_win_ime_should_steal_focus(1, 0, 0, 1, 1, NULL, child_hwnd, 1, 1) == 0,
        "NULL slot hwnd never steals focus");
  check(mb_win_ime_should_steal_focus(1, 0, 0, 1, 1, h0, NULL, 1, 1) == 0,
        "NULL focus hwnd never steals focus");

  if (failures > 0) {
    fprintf(stderr, "win_ime_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("win_ime_test: all assertions passed\n");
  return 0;
}
