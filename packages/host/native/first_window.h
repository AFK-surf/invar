// What the Windows host holds for its first window before it is made (win_app.c pre_proc, win_first): the app's own
// messages a loop pumped before the window was there, handed to it in the order they came once it is. Pure, no system
// headers (packages/host/tests/first_window_test.c).
#ifndef MB_FIRST_WINDOW_H
#define MB_FIRST_WINDOW_H

#include <stdint.h>
#include <stdlib.h>

typedef struct {
  unsigned msg;
  uintptr_t wp;
  intptr_t lp;
} mb_held_msg;

typedef struct {
  mb_held_msg *at;
  int n, cap, next;  // held, room, the first not yet handed on
} mb_held_msgs;

// Held till the window is made. 1: held; 0: no memory for it (the caller says so: never dropped unsaid).
static inline int mb_held_push(mb_held_msgs *q, unsigned msg, uintptr_t wp, intptr_t lp) {
  if (q->n == q->cap) {
    int cap = q->cap ? q->cap * 2 : 16;
    mb_held_msg *at = (mb_held_msg *)realloc(q->at, (size_t)cap * sizeof *at);
    if (!at) return 0;
    q->at = at, q->cap = cap;
  }
  mb_held_msg *m = &q->at[q->n++];
  m->msg = msg, m->wp = wp, m->lp = lp;
  return 1;
}

// The next held, oldest first (1), or none left (0: the hold emptied and its memory given back). A message handled may
// hold more (handed on before them, in the order they came).
static inline int mb_held_take(mb_held_msgs *q, mb_held_msg *out) {
  if (q->next >= q->n) {
    free(q->at);
    q->at = NULL, q->n = q->cap = q->next = 0;
    return 0;
  }
  *out = q->at[q->next++];
  return 1;
}

// The first window as each host entry that touches it is told it is not made yet (win_app.c win_need): made there and
// then (MB_FIRST_MAKE) on the app's own thread, before the app's run has begun; refused (MB_FIRST_REFUSE, with a line
// said) on any other thread, where no window of the app's can be made; there (MB_FIRST_THERE) when it is; refused too
// where no run promised one (an embedded run's, or a host call before the app's ui::run).
enum { MB_FIRST_THERE = 0, MB_FIRST_MAKE = 1, MB_FIRST_REFUSE = 2 };
static inline int mb_first_need(int made, int promised, int on_app_thread) {
  if (made) return MB_FIRST_THERE;
  if (!promised || !on_app_thread) return MB_FIRST_REFUSE;
  return MB_FIRST_MAKE;
}

// What the app says of its first window before it is made (win_app.c first_held), done as it is shown (first_said_done),
// in this order: full screen, then minimized / zoomed / closed (window_act's 1 / 2 / 3: a zoom said twice undone), then
// its tip over a box.
typedef struct {
  int full_screen, act, tip;
} mb_first_said;
enum { MB_FIRST_DUE_FULL_SCREEN = 1, MB_FIRST_DUE_ACT = 2, MB_FIRST_DUE_TIP = 3 };
static inline void mb_first_said_act(mb_first_said *s, int what) {
  if (what < 1 || what > 3) return;
  s->act = what == 2 && s->act == 2 ? 0 : what;
}
// What is due as it is shown, in order (`out` room for 3). The count.
static inline int mb_first_said_due(const mb_first_said *s, int *out) {
  int n = 0;
  if (s->full_screen) out[n++] = MB_FIRST_DUE_FULL_SCREEN;
  if (s->act) out[n++] = MB_FIRST_DUE_ACT;
  if (s->tip) out[n++] = MB_FIRST_DUE_TIP;
  return n;
}

#endif
