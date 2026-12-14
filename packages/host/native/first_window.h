// What the Windows host keeps for its first window before mb_host_run makes it (win_app.c): what is posted to the app
// (held in order, handed on as the window is made) and what the app says of the window to be (done in the order said
// as it is shown). Pure, no system headers (packages/host/tests/first_window_test.c).
#ifndef MB_FIRST_WINDOW_H
#define MB_FIRST_WINDOW_H

#include <stdint.h>
#include <string.h>

// (a wake, a call, a word from outside: posted from any thread while the app builds its tree, before its loop runs)
#define MB_HELD_MOST 1024

typedef struct {
  unsigned msg;
  uintptr_t wp;
  intptr_t lp;
  int keep;  // never let go of to make room (a call: its callback and what it owns are the caller's till it runs)
} mb_held_msg;

typedef struct {
  mb_held_msg at[MB_HELD_MOST];
  int n;
  unsigned dropped;  // let go of, the oldest that could be first, to make room
} mb_held_msgs;

// What became of a message posted before the window was made (mb_held_push).
enum {
  MB_HELD_REFUSED = 0,  // not held: the hold full of what may not be let go of (the caller takes it back: a call's 0)
  MB_HELD_KEPT = 1,     // held
  MB_HELD_SAME = 2,     // the same one held already (`same`: a wake, a state to tell; one is as good as many)
  MB_HELD_MADE_ROOM = 3 // held, the oldest that may be let go of let go of for it (counted in `dropped`)
};

// Held till the window is made. `same`: one held already of this message and words is this one too (nothing more
// held). `keep`: never let go of to make room, and refused (MB_HELD_REFUSED) where nothing else can be.
static inline int mb_held_push(mb_held_msgs *q, unsigned msg, uintptr_t wp, intptr_t lp, int same, int keep) {
  if (same)
    for (int i = 0; i < q->n; i++)
      if (q->at[i].msg == msg && q->at[i].wp == wp && q->at[i].lp == lp) return MB_HELD_SAME;
  int made_room = 0;
  if (q->n == MB_HELD_MOST) {
    int oldest = -1;
    for (int i = 0; i < q->n; i++)
      if (!q->at[i].keep) {
        oldest = i;
        break;
      }
    if (oldest < 0) return MB_HELD_REFUSED;
    memmove(&q->at[oldest], &q->at[oldest + 1], (size_t)(q->n - oldest - 1) * sizeof q->at[0]);
    q->n--;
    q->dropped++;
    made_room = 1;
  }
  mb_held_msg *m = &q->at[q->n++];
  m->msg = msg, m->wp = wp, m->lp = lp, m->keep = keep;
  return made_room ? MB_HELD_MADE_ROOM : MB_HELD_KEPT;
}

// All held, oldest first, into `out` (room for MB_HELD_MOST); the hold emptied. The count.
static inline int mb_held_take_all(mb_held_msgs *q, mb_held_msg *out) {
  int n = q->n;
  if (n) memcpy(out, q->at, (size_t)n * sizeof q->at[0]);
  q->n = 0;
  return n;
}

// What the app says of its first window before it is made, kept in the order it is said and done in that order as
// mb_host_run shows it (first_said_done): one of each kind, the newest of it, moved to the end as it is said again,
// so what is said last is done last. Where it is, its frame, centred, full screen, its level, whether the mouse goes
// through it and whether it is kept out of what is captured of the screen are done before it is shown (it is seen where it is to be); closed and its tip once the run's start
// has its tray and title (after life_start). Minimized or zoomed is not done after: it is how the window is first
// shown (mb_first_show), whichever way that is (as the run makes it, or later as it is brought back).
enum {
  MB_SAID_FRAME = 1,
  MB_SAID_CENTER = 2,
  MB_SAID_FULL_SCREEN = 3,
  MB_SAID_LEVEL = 4,
  MB_SAID_IGNORES_MOUSE = 5,
  MB_SAID_HIT_RECTS = 6,
  MB_SAID_EXCLUDE_CAPTURE = 7,
  MB_SAID_CLOSE = 8,
  MB_SAID_TIP = 9,
  MB_SAID_KINDS = 10
};

// How the window is first shown, as said before it was made (window_act's 1 or 2: the last said; a zoom said twice
// undone): as it was last left (MB_SHOW_AS_PLACED), or minimized, or zoomed; full screen said, as it is (normal).
enum { MB_SHOW_AS_PLACED = 0, MB_SHOW_MINIMIZED = 1, MB_SHOW_ZOOMED = 2, MB_SHOW_NORMAL = 3 };

typedef struct {
  int order[MB_SAID_KINDS];  // the kinds said, oldest first
  int n;
  int shown_as;  // MB_SHOW_AS_PLACED, MB_SHOW_MINIMIZED or MB_SHOW_ZOOMED: window_act's 1 / 2 as said
} mb_first_said;

static inline int mb_said_before_shown(int kind) { return kind >= MB_SAID_FRAME && kind <= MB_SAID_EXCLUDE_CAPTURE; }

// `kind` said (again): the newest of it, last in the order.
static inline void mb_first_said_put(mb_first_said *s, int kind) {
  if (kind <= 0 || kind >= MB_SAID_KINDS) return;
  for (int i = 0; i < s->n; i++)
    if (s->order[i] == kind) {
      memmove(&s->order[i], &s->order[i + 1], (size_t)(s->n - i - 1) * sizeof s->order[0]);
      s->n--;
      break;
    }
  s->order[s->n++] = kind;
}

// window_act's `what` said: minimized (1) or zoomed (2: said twice, undone, as on a window there) how it is first
// shown; closed (3) once the run has begun; none such, nothing.
static inline void mb_first_said_act(mb_first_said *s, int what) {
  if (what == 1) s->shown_as = MB_SHOW_MINIMIZED;
  else if (what == 2) s->shown_as = s->shown_as == MB_SHOW_ZOOMED ? MB_SHOW_AS_PLACED : MB_SHOW_ZOOMED;
  else if (what == 3) mb_first_said_put(s, MB_SAID_CLOSE);
}

// How the window is first shown (MB_SHOW_*): full screen said (`full_screen`), normal (over a zoomed or minimized
// place too); else as said, or as it was last left.
static inline int mb_first_show(const mb_first_said *s, int full_screen) {
  return full_screen ? MB_SHOW_NORMAL : s->shown_as;
}

static inline int mb_first_said_has(const mb_first_said *s, int kind) {
  for (int i = 0; i < s->n; i++)
    if (s->order[i] == kind) return 1;
  return 0;
}

// What is due before the window is shown (`after` 0) or after the run's start (1), in the order said (`out` room for
// MB_SAID_KINDS). The count.
static inline int mb_first_said_due(const mb_first_said *s, int after, int *out) {
  int n = 0;
  for (int i = 0; i < s->n; i++)
    if (mb_said_before_shown(s->order[i]) != after) out[n++] = s->order[i];
  return n;
}

// The window's corner radius before it is made, as it will be shown (mb_host_window_corner): rounded (8) on Windows 11
// (`build` 22000 on), none full screen (`full_screen` said) or zoomed.
static inline int mb_first_corner(int build, int full_screen, const mb_first_said *s) {
  return build < 22000 || full_screen || mb_first_show(s, 0) == MB_SHOW_ZOOMED ? 0 : 8;
}

#endif
