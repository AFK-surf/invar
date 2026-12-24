// An embedded surface made ready to be shown, as its host asked (win.h mb_embed_prepare_show): one surface's state, as
// win_app.c keeps it in the surface's slot, and the words owed to the host, all surfaces' in one queue (a surface gone
// is still told of, and its number may be another's by then).
//   a ticket open    asked (its pages told they show, a frame of each and the surface's own waited for), then ready:
//                    kept drawn until the surface is shown, the host withdraws it, or too long after
//   its one word     READY, TIMED_OUT, CANCELLED or DETACHED, whichever comes first, once
//   LAPSED           after READY alone: neither shown nor withdrawn in MB_PREPARE_LAPSE_MS, put back out of sight
#ifndef MB_EMBED_PREPARE_H
#define MB_EMBED_PREPARE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// What the host is told (win.h says each)
enum {
  MB_EMBED_PREPARED_READY = 1,
  MB_EMBED_PREPARED_TIMED_OUT = 2,
  MB_EMBED_PREPARED_CANCELLED = 3,
  MB_EMBED_PREPARED_DETACHED = 4,
  MB_EMBED_PREPARED_LAPSED = 5,
};

#define MB_PREPARE_TIMEOUT_MS 2000.0  // asked and not ready: told so, put back
#define MB_PREPARE_LAPSE_MS 5000.0    // ready and not shown
#define MB_PREPARE_REDRAW_MS 33.0     // what changes meanwhile drawn no more often
#define MB_PREPARE_POLL_MS 10         // how often what is waited for is looked at
// The most the device is waited for as a surface is shown (WM_SHOWWINDOW), its frame's drawing apart, and the one
// composition after it.
#define MB_SHOW_WAIT_MS 100.0

enum { MB_PREPARE_NONE, MB_PREPARE_ASKED, MB_PREPARE_READY };
typedef struct {
  uint64_t ticket;
  int phase;
  double since;  // when it was asked, then when it was ready
} MbPrepare;

typedef struct {
  uint64_t ticket;
  int32_t wid;
  int32_t how;
} MbPrepareWord;
typedef struct {
  MbPrepareWord *at;
  int n, cap;
} MbPrepareWords;

// Room for `more` words beyond those kept: 0 where there is none to be had.
static inline int mb_prepare_room(MbPrepareWords *q, int more) {
  if (q->cap - q->n >= more) return 1;
  int cap = (q->n + more) * 2;
  MbPrepareWord *at = (MbPrepareWord *)realloc(q->at, (size_t)cap * sizeof *at);
  if (!at) return 0;
  q->at = at;
  q->cap = cap;
  return 1;
}
static inline void mb_prepare_say(MbPrepareWords *q, int32_t wid, uint64_t ticket, int how) {
  if (q->n >= q->cap) return;  // (never: mb_prepare_ask kept room for all that can be said)
  q->at[q->n].ticket = ticket;
  q->at[q->n].wid = wid;
  q->at[q->n].how = how;
  q->n++;
}
// Ticket `t`'s READY not told yet, or NULL.
static inline MbPrepareWord *mb_prepare_untold(MbPrepareWords *q, uint64_t t) {
  for (int i = 0; i < q->n; i++)
    if (q->at[i].ticket == t && q->at[i].how == MB_EMBED_PREPARED_READY) return &q->at[i];
  return NULL;
}
static inline int mb_prepare_take(MbPrepareWords *q, MbPrepareWord *out) {
  if (!q->n) return 0;
  *out = q->at[0];
  q->n--;
  memmove(q->at, q->at + 1, (size_t)q->n * sizeof *q->at);
  return 1;
}

// Asked, one of at most `surfaces` that may be: the ticket open where its word is still to come (one ask), else a new
// one (`*seq`'s next, nonzero), one ready before it let go of untold. 0: no memory for its word, nothing changed.
static inline uint64_t mb_prepare_ask(MbPrepare *p, MbPrepareWords *q, int surfaces, uint64_t *seq, double now) {
  if (p->phase == MB_PREPARE_ASKED || (p->phase == MB_PREPARE_READY && mb_prepare_untold(q, p->ticket)))
    return p->ticket;
  // (each open ticket says two words at most, its own and LAPSED)
  if (!mb_prepare_room(q, 2 * surfaces)) return 0;
  uint64_t t = ++*seq;
  if (!t) t = ++*seq;
  p->ticket = t;
  p->phase = MB_PREPARE_ASKED;
  p->since = now;
  return t;
}
static inline void mb_prepare_end(MbPrepare *p) {
  p->phase = MB_PREPARE_NONE;
  p->ticket = 0;
}
static inline void mb_prepare_ready(MbPrepare *p, MbPrepareWords *q, int32_t wid, double now) {
  if (p->phase != MB_PREPARE_ASKED) return;
  p->phase = MB_PREPARE_READY;
  p->since = now;
  mb_prepare_say(q, wid, p->ticket, MB_EMBED_PREPARED_READY);
}
// Ended before it was shown, `how` CANCELLED or DETACHED: its word where none was told, in place of a READY not told.
static inline void mb_prepare_stop(MbPrepare *p, MbPrepareWords *q, int32_t wid, int how) {
  if (p->phase == MB_PREPARE_NONE) return;
  MbPrepareWord *w = mb_prepare_untold(q, p->ticket);
  if (w) w->how = how;
  else if (p->phase == MB_PREPARE_ASKED) mb_prepare_say(q, wid, p->ticket, how);
  mb_prepare_end(p);
}
// `ticket` withdrawn by the host: 1 where it was open.
static inline int mb_prepare_cancel(MbPrepare *p, MbPrepareWords *q, int32_t wid, uint64_t ticket) {
  if (!ticket || p->phase == MB_PREPARE_NONE || p->ticket != ticket) return 0;
  mb_prepare_stop(p, q, wid, MB_EMBED_PREPARED_CANCELLED);
  return 1;
}
// Looked at, the surface on the screen or not (`shown`): 1 where it is over now. Ready and shown, it is, nothing said;
// shown while it is only asked, it goes on, its word still to come.
static inline int mb_prepare_look(MbPrepare *p, MbPrepareWords *q, int32_t wid, int shown, double now) {
  if (p->phase == MB_PREPARE_READY && shown) {
    mb_prepare_end(p);
    return 1;
  }
  if (p->phase == MB_PREPARE_ASKED && now - p->since >= MB_PREPARE_TIMEOUT_MS) {
    mb_prepare_say(q, wid, p->ticket, MB_EMBED_PREPARED_TIMED_OUT);
    mb_prepare_end(p);
    return 1;
  }
  if (p->phase == MB_PREPARE_READY && now - p->since >= MB_PREPARE_LAPSE_MS) {
    mb_prepare_say(q, wid, p->ticket, MB_EMBED_PREPARED_LAPSED);
    mb_prepare_end(p);
    return 1;
  }
  return 0;
}

// What is drawn of it meanwhile, out of sight: its own frame, that again once its pages have drawn (settled) where they
// changed anything in it, and what changes otherwise no more often than MB_PREPARE_REDRAW_MS, but not once it is
// settled and still asked for: a surface that is never at rest is ready with that frame, as one at rest.
typedef struct {
  int drawn, settled;
  double done_at;  // when its last frame was first seen done on the device (0: not yet)
  double draw_at;  // when it may next be drawn
} MbPrepareDraw;
enum { MB_PREPARE_WAIT, MB_PREPARE_DRAW, MB_PREPARE_DONE };
// Looked at at `now`: its frame to be drawn (then mb_prepare_drew), it ready, or nothing yet. `asked`: its word still to
// come; `pages`: its pages have drawn; `owed`: it asks for a frame; `through`: the device is done with its last one;
// `period`: one composition's.
static inline int mb_prepare_next(MbPrepareDraw *d, int asked, int pages, int owed, int through, double period,
                                  double now) {
  if (d->settled && !pages) d->settled = 0;  // (another document in one of them, or another page)
  if (asked && d->drawn && pages && !d->settled) {
    if (owed) return MB_PREPARE_DRAW;
    d->settled = 1;
  }
  if (!asked || !d->settled) return (!d->drawn || owed) && through && now >= d->draw_at ? MB_PREPARE_DRAW : MB_PREPARE_WAIT;
  if (!through) return MB_PREPARE_WAIT;
  if (d->done_at <= 0.0) d->done_at = now;
  return now - d->done_at >= period ? MB_PREPARE_DONE : MB_PREPARE_WAIT;
}
// Drawn at `now`, `pages` as mb_prepare_next was told; `ok`: presented.
static inline void mb_prepare_drew(MbPrepareDraw *d, int pages, int ok, double now) {
  d->drawn = ok;
  d->settled = ok && pages;
  d->done_at = 0.0;
  d->draw_at = now + MB_PREPARE_REDRAW_MS;
}

#endif
