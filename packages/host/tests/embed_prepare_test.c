// An embedded surface made ready to be shown (embed_prepare.h), as win_app.c drives it: each ticket's one word, whatever
// ends it, asks made again, what follows READY, and the words kept in order past their surface.
//   cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/embed_prepare_test.c \
//     -o target/embed_prepare_test && target/embed_prepare_test
#include <stdio.h>

#include "embed_prepare.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static MbPrepareWords q;
static uint64_t seq;
#define SURFACES 4

static uint64_t ask(MbPrepare *p, double now) { return mb_prepare_ask(p, &q, SURFACES, &seq, now); }
// the next word is `how` of `t`, of surface `wid`
static int said(int32_t wid, uint64_t t, int how) {
  MbPrepareWord w;
  return mb_prepare_take(&q, &w) && w.wid == wid && w.ticket == t && w.how == how;
}
static int quiet(void) { return q.n == 0; }

// A surface made ready, looked at every `poll` ms as a timer has it, its pages drawn from `pages_at` on, the device done
// with a frame `gpu` ms after it is drawn; `busy`: it asks for another frame in each it draws. When it was ready (-1:
// not before it is given up on); its draws counted, and whether its pages had drawn at the last.
static int draws, last_with_pages;
static double made_ready(double poll, double period, double gpu, double pages_at, int busy) {
  MbPrepareDraw d;
  memset(&d, 0, sizeof d);
  draws = last_with_pages = 0;
  int owed = 1;
  double through_at = 0;
  for (double now = 1; now < MB_PREPARE_TIMEOUT_MS; now += poll) {
    int pages = d.drawn && now >= pages_at;
    int next = mb_prepare_next(&d, 1, pages, owed, now >= through_at, period, now);
    if (next == MB_PREPARE_DONE) return now;
    if (next != MB_PREPARE_DRAW) continue;
    draws++;
    last_with_pages = pages;
    owed = busy;
    through_at = now + gpu;
    mb_prepare_drew(&d, pages, 1, now);
  }
  return -1;
}

int main(void) {
  // a surface never at rest is ready as one at rest is, whatever the timer, the display and the device make of it
  {
    static const double polls[] = {1, 10, 15.625}, periods[] = {4.2, 16.67, 33.4, 41.7}, gpus[] = {0, 5, 20, 45};
    for (int busy = 0; busy < 2; busy++)
      for (int i = 0; i < 3; i++)
        for (int j = 0; j < 4; j++)
          for (int k = 0; k < 4; k++) {
            double at = made_ready(polls[i], periods[j], gpus[k], 200, busy);
            CHECK(at >= 200 + periods[j] && at <= 200 + 45 + 2 * gpus[k] + periods[j] + 4 * polls[i]);
            // (its last frame is the one drawn over its pages, where it had any to draw)
            CHECK(last_with_pages == busy && draws >= 1 && draws <= 2 + 200 / MB_PREPARE_REDRAW_MS);
          }
    // its pages there from the start: the frame they came with, then the one over them, no more
    CHECK(made_ready(15.625, 16.67, 0, 0, 1) > 0 && draws == 2);
    CHECK(made_ready(15.625, 16.67, 0, 0, 0) > 0 && draws == 1);
  }
  // one draw a look and no more; none once settled till it is ready, then again as it changes, no more often than it may
  {
    MbPrepareDraw d;
    memset(&d, 0, sizeof d);
    CHECK(mb_prepare_next(&d, 1, 1, 1, 1, 16, 100) == MB_PREPARE_DRAW);
    mb_prepare_drew(&d, 1, 1, 100);
    CHECK(mb_prepare_next(&d, 1, 1, 1, 0, 16, 140) == MB_PREPARE_WAIT);
    CHECK(mb_prepare_next(&d, 1, 1, 1, 1, 16, 150) == MB_PREPARE_WAIT);
    CHECK(mb_prepare_next(&d, 1, 1, 1, 1, 16, 165) == MB_PREPARE_WAIT);
    CHECK(mb_prepare_next(&d, 1, 1, 1, 1, 16, 166) == MB_PREPARE_DONE);
    CHECK(mb_prepare_next(&d, 0, 0, 1, 1, 16, 167) == MB_PREPARE_DRAW);
    mb_prepare_drew(&d, 0, 1, 167);
    CHECK(mb_prepare_next(&d, 0, 0, 1, 1, 16, 199) == MB_PREPARE_WAIT);
    CHECK(mb_prepare_next(&d, 0, 0, 0, 1, 16, 201) == MB_PREPARE_WAIT);
    CHECK(mb_prepare_next(&d, 0, 0, 1, 0, 16, 201) == MB_PREPARE_WAIT);
    CHECK(mb_prepare_next(&d, 0, 0, 1, 1, 16, 201) == MB_PREPARE_DRAW);
  }
  // a page's document gone for another once settled: its frame drawn again over the new one's; a frame that was not
  // presented is none, and is tried again no more often than any
  {
    MbPrepareDraw d;
    memset(&d, 0, sizeof d);
    mb_prepare_drew(&d, 1, 1, 100);
    CHECK(mb_prepare_next(&d, 1, 0, 0, 1, 16, 110) == MB_PREPARE_WAIT && !d.settled);
    CHECK(mb_prepare_next(&d, 1, 0, 1, 1, 16, 140) == MB_PREPARE_DRAW);
    mb_prepare_drew(&d, 0, 1, 140);
    CHECK(mb_prepare_next(&d, 1, 1, 1, 0, 16, 150) == MB_PREPARE_DRAW);
    mb_prepare_drew(&d, 1, 0, 150);
    CHECK(mb_prepare_next(&d, 1, 1, 1, 1, 16, 182) == MB_PREPARE_WAIT);
    CHECK(mb_prepare_next(&d, 1, 1, 0, 1, 16, 183) == MB_PREPARE_DRAW);
  }
  // ready, told, then shown: one word
  {
    MbPrepare p = {0};
    uint64_t t = ask(&p, 0);
    CHECK(t != 0 && quiet());
    CHECK(!mb_prepare_look(&p, &q, 1, 0, 10));
    mb_prepare_ready(&p, &q, 1, 30);
    mb_prepare_ready(&p, &q, 1, 31);
    CHECK(said(1, t, MB_EMBED_PREPARED_READY) && quiet());
    CHECK(mb_prepare_look(&p, &q, 1, 1, 40) && p.phase == MB_PREPARE_NONE && quiet());
    CHECK(!mb_prepare_look(&p, &q, 1, 0, 1e6) && quiet());
  }
  // asked again while its word is to come: one ticket, one word; once told, a new ticket with a word of its own
  {
    MbPrepare p = {0};
    uint64_t t = ask(&p, 0);
    CHECK(ask(&p, 5) == t);
    mb_prepare_ready(&p, &q, 1, 30);
    CHECK(ask(&p, 31) == t);
    CHECK(said(1, t, MB_EMBED_PREPARED_READY) && quiet());
    uint64_t t2 = ask(&p, 100);
    CHECK(t2 != t && t2 != 0 && p.phase == MB_PREPARE_ASKED);
    CHECK(!mb_prepare_cancel(&p, &q, 1, t) && quiet());
    mb_prepare_ready(&p, &q, 1, 130);
    CHECK(said(1, t2, MB_EMBED_PREPARED_READY) && quiet());
    // (the lapse is the new one's alone, from its own READY)
    CHECK(!mb_prepare_look(&p, &q, 1, 0, 30 + MB_PREPARE_LAPSE_MS));
    CHECK(mb_prepare_look(&p, &q, 1, 0, 130 + MB_PREPARE_LAPSE_MS));
    CHECK(said(1, t2, MB_EMBED_PREPARED_LAPSED) && quiet());
  }
  // never ready: timed out, once, and not a moment before
  {
    MbPrepare p = {0};
    uint64_t t = ask(&p, 100);
    CHECK(!mb_prepare_look(&p, &q, 2, 0, 100 + MB_PREPARE_TIMEOUT_MS - 1) && quiet());
    CHECK(mb_prepare_look(&p, &q, 2, 0, 100 + MB_PREPARE_TIMEOUT_MS));
    mb_prepare_ready(&p, &q, 2, 100 + MB_PREPARE_TIMEOUT_MS);
    CHECK(!mb_prepare_cancel(&p, &q, 2, t));
    CHECK(said(2, t, MB_EMBED_PREPARED_TIMED_OUT) && quiet());
  }
  // withdrawn: while asked, before READY is told (in its place), and after (nothing more, no LAPSED)
  {
    MbPrepare p = {0};
    uint64_t t = ask(&p, 0);
    CHECK(!mb_prepare_cancel(&p, &q, 1, t + 1) && !mb_prepare_cancel(&p, &q, 1, 0));
    CHECK(mb_prepare_cancel(&p, &q, 1, t) && !mb_prepare_cancel(&p, &q, 1, t));
    uint64_t t2 = ask(&p, 1);
    CHECK(t2 != t);
    mb_prepare_ready(&p, &q, 1, 2);
    CHECK(mb_prepare_cancel(&p, &q, 1, t2));
    CHECK(said(1, t, MB_EMBED_PREPARED_CANCELLED) && said(1, t2, MB_EMBED_PREPARED_CANCELLED) && quiet());
    uint64_t t3 = ask(&p, 3);
    mb_prepare_ready(&p, &q, 1, 4);
    CHECK(said(1, t3, MB_EMBED_PREPARED_READY));
    CHECK(mb_prepare_cancel(&p, &q, 1, t3) && quiet());
    CHECK(!mb_prepare_look(&p, &q, 1, 0, 1e6) && quiet());
  }
  // its surface gone, another in its slot asking before the old one's word is told: each its own, in order
  {
    MbPrepare p = {0};
    uint64_t t = ask(&p, 0);
    mb_prepare_stop(&p, &q, 3, MB_EMBED_PREPARED_DETACHED);
    memset(&p, 0, sizeof p);
    uint64_t t2 = ask(&p, 1);
    mb_prepare_ready(&p, &q, 3, 2);
    CHECK(t2 != t && said(3, t, MB_EMBED_PREPARED_DETACHED) && said(3, t2, MB_EMBED_PREPARED_READY) && quiet());
    mb_prepare_stop(&p, &q, 3, MB_EMBED_PREPARED_DETACHED);
    mb_prepare_stop(&p, &q, 3, MB_EMBED_PREPARED_DETACHED);
    CHECK(quiet());
  }
  // shown with its word still to come: it goes on, and is told
  {
    MbPrepare p = {0};
    uint64_t t = ask(&p, 0);
    CHECK(!mb_prepare_look(&p, &q, 1, 1, 10) && p.phase == MB_PREPARE_ASKED);
    mb_prepare_ready(&p, &q, 1, 20);
    CHECK(mb_prepare_look(&p, &q, 1, 1, 20) && said(1, t, MB_EMBED_PREPARED_READY) && quiet());
    t = ask(&p, 30);
    CHECK(mb_prepare_look(&p, &q, 1, 1, 30 + MB_PREPARE_TIMEOUT_MS) && said(1, t, MB_EMBED_PREPARED_TIMED_OUT) && quiet());
  }
  // a host that never lets a word be told: none lost, none twice
  {
    MbPrepare p[SURFACES];
    memset(p, 0, sizeof p);
    uint64_t first = seq + 1;
    for (int round = 0; round < 200; round++)
      for (int k = 0; k < SURFACES; k++) {
        double now = round * 1e5;
        CHECK(ask(&p[k], now) != 0);
        if (round % 3 == 0) mb_prepare_stop(&p[k], &q, k, MB_EMBED_PREPARED_CANCELLED);
        else if (round % 3 == 1) mb_prepare_look(&p[k], &q, k, 0, now + 1e4);
        else mb_prepare_ready(&p[k], &q, k, now), mb_prepare_look(&p[k], &q, k, 0, now + 1e4);
      }
    int own = 0, lapsed = 0;
    uint64_t at = first;
    MbPrepareWord w;
    while (mb_prepare_take(&q, &w)) {
      int after = w.how == MB_EMBED_PREPARED_LAPSED;
      CHECK(w.ticket == (after ? at - 1 : at));
      if (after) lapsed++;
      else own++, at++;
    }
    CHECK(own == 200 * SURFACES && lapsed == 66 * SURFACES);
  }
  free(q.at);
  printf("embed_prepare_test: %s\n", failed ? "FAILED" : "ok");
  return failed;
}
