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

  if (failures > 0) {
    fprintf(stderr, "win_ime_test: %d failure(s)\n", failures);
    return 1;
  }
  printf("win_ime_test: all assertions passed\n");
  return 0;
}
