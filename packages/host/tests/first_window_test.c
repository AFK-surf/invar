// The Windows host before its first window is made (packages/host/native/first_window.h): what is posted to the app
// held and handed on in the order it came, and what each entry that needs the window is told.
//   cc -Wall -Wextra -Werror -Ipackages/host/native packages/host/tests/first_window_test.c -o target/first_window_test
#include <stdio.h>
#include "first_window.h"

static int failures;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failures++;                                                     \
    }                                                                 \
  } while (0)

int main(void) {
  // held in the order they came, every one of them (more than the first room), none left after
  mb_held_msgs q = {0};
  for (unsigned k = 0; k < 40; k++) CHECK(mb_held_push(&q, 0x8000u + k, k, -(intptr_t)k));
  mb_held_msg m = {0, 0, 0};
  for (unsigned k = 0; k < 40; k++) {
    CHECK(mb_held_take(&q, &m));
    CHECK(m.msg == 0x8000u + k && m.wp == k && m.lp == -(intptr_t)k);
  }
  CHECK(!mb_held_take(&q, &m));
  CHECK(q.at == NULL && q.n == 0 && q.next == 0);

  // one handed on holds more (a wake asked while a call ran): handed on after those held before it
  CHECK(mb_held_push(&q, 1, 0, 0));
  CHECK(mb_held_push(&q, 2, 0, 0));
  unsigned order[4], n = 0;
  while (mb_held_take(&q, &m)) {
    order[n++] = m.msg;
    if (m.msg == 1) CHECK(mb_held_push(&q, 3, 0, 0));
  }
  CHECK(n == 3 && order[0] == 1 && order[1] == 2 && order[2] == 3);

  // an entry that needs the window: there; made on the app's thread once promised; refused elsewhere, never silent
  CHECK(mb_first_need(1, 1, 1) == MB_FIRST_THERE);
  CHECK(mb_first_need(1, 0, 0) == MB_FIRST_THERE);
  CHECK(mb_first_need(0, 1, 1) == MB_FIRST_MAKE);
  CHECK(mb_first_need(0, 1, 0) == MB_FIRST_REFUSE);
  CHECK(mb_first_need(0, 0, 1) == MB_FIRST_REFUSE);

  // what is said of the window before it is made: done as it is shown, in order, none lost
  mb_first_said said = {0, 0, 0};
  int due[3] = {0, 0, 0};
  CHECK(mb_first_said_due(&said, due) == 0);
  said.full_screen = 1;
  mb_first_said_act(&said, 1);
  said.tip = 1;
  CHECK(mb_first_said_due(&said, due) == 3);
  CHECK(due[0] == MB_FIRST_DUE_FULL_SCREEN && due[1] == MB_FIRST_DUE_ACT && due[2] == MB_FIRST_DUE_TIP);
  CHECK(said.act == 1);
  mb_first_said_act(&said, 2);
  CHECK(said.act == 2);  // zoomed, said after minimized: the last said
  mb_first_said_act(&said, 2);
  CHECK(said.act == 0);  // a zoom said twice: undone, as on a window there
  mb_first_said_act(&said, 3);
  CHECK(said.act == 3);  // closed as it is shown
  mb_first_said_act(&said, 9);
  CHECK(said.act == 3);  // none such: nothing

  if (failures) return 1;
  printf("first_window_test: ok\n");
  return 0;
}
