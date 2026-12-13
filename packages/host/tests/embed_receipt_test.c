// The host's receipt of an embedded surface's next frame presented (embed_receipt.h), as win_app.c and mac_app.m
// drive it: a frame begun (arm), the ticket it carries (frame_ticket), presented or not (presented), told (take); and
// Windows' retry of a receipt frame not on the screen (after_present, retry), which surfaces take receipts and its
// word's post.
//   cc -Wall -Wextra -Werror -O2 -Ipackages/host/native packages/host/tests/embed_receipt_test.c \
//     -o target/embed_receipt_test && target/embed_receipt_test
#include <stdio.h>
#include <string.h>

#include "embed_receipt.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static uint64_t seq;

// (a post's stubs: ok[0] the message's answer, ok[1] the timer's; calls counted)
struct PostStub {
  int ok[2];
  int *calls;
};
static int post_stub_message(void *ctx) {
  struct PostStub *p = ctx;
  p->calls[0]++;
  return p->ok[0];
}
static int post_stub_timer(void *ctx) {
  struct PostStub *p = ctx;
  p->calls[1]++;
  return p->ok[1];
}

// A frame begun and presented (ok) or not: the ticket it carried (0: none).
static uint64_t frame(MbReceipt *r, int ok) {
  mb_receipt_arm(r);
  uint64_t t = mb_receipt_frame_ticket(r);
  if (ok) mb_receipt_presented(r, t);
  return t;
}

int main(void) {
  // nothing asked: no frame carries one, nothing told
  {
    MbReceipt r = {0};
    CHECK(frame(&r, 1) == 0 && mb_receipt_take(&r) == 0);
  }
  // tickets: nonzero, each new
  {
    MbReceipt a = {0}, b = {0};
    uint64_t t1 = mb_receipt_ask(&a, &seq), t2 = mb_receipt_ask(&b, &seq);
    CHECK(t1 != 0 && t2 != 0 && t1 != t2);
    uint64_t wrap = UINT64_MAX;
    CHECK(mb_receipt_ask(&a, &wrap) != 0);
  }
  // presented once: told once
  {
    MbReceipt r = {0};
    uint64_t t = mb_receipt_ask(&r, &seq);
    CHECK(frame(&r, 1) == t);
    CHECK(mb_receipt_take(&r) == t && mb_receipt_take(&r) == 0);
    CHECK(frame(&r, 1) == 0 && mb_receipt_take(&r) == 0);
  }
  // not presented (hidden, no drawable, refused): nothing told; the frame after presented tells it
  {
    MbReceipt r = {0};
    uint64_t t = mb_receipt_ask(&r, &seq);
    CHECK(frame(&r, 0) == t && mb_receipt_take(&r) == 0);
    CHECK(frame(&r, 0) == t && mb_receipt_take(&r) == 0);
    CHECK(frame(&r, 1) == t && mb_receipt_take(&r) == t);
  }
  // asked in a frame: not that frame's (begun before it), the next's
  {
    MbReceipt r = {0};
    mb_receipt_arm(&r);
    uint64_t t = mb_receipt_ask(&r, &seq);
    CHECK(mb_receipt_frame_ticket(&r) == 0);
    CHECK(!mb_receipt_presented(&r, mb_receipt_frame_ticket(&r)) && mb_receipt_take(&r) == 0);
    CHECK(frame(&r, 1) == t && mb_receipt_take(&r) == t);
  }
  // asked again in a frame begun with the older: that frame carries neither
  {
    MbReceipt r = {0};
    uint64_t t1 = mb_receipt_ask(&r, &seq);
    mb_receipt_arm(&r);
    uint64_t t2 = mb_receipt_ask(&r, &seq);
    CHECK(mb_receipt_frame_ticket(&r) == 0);
    CHECK(!mb_receipt_presented(&r, t1));
    CHECK(frame(&r, 1) == t2 && mb_receipt_take(&r) == t2);
  }
  // continuous frames (a motion going on): each carries the one ticket till one is presented, told once; the frames
  // presented after it (late words of the ones replaced or in flight) tell nothing
  {
    MbReceipt r = {0};
    uint64_t t = mb_receipt_ask(&r, &seq);
    for (int k = 0; k < 4; k++) CHECK(frame(&r, 0) == t);
    CHECK(mb_receipt_presented(&r, t));
    for (int k = 0; k < 3; k++) CHECK(!mb_receipt_presented(&r, t));
    CHECK(mb_receipt_take(&r) == t && mb_receipt_take(&r) == 0);
  }
  // withdrawn (the layout empty again): no frame carries it; a late word of it tells nothing
  {
    MbReceipt r = {0};
    uint64_t t = mb_receipt_ask(&r, &seq);
    mb_receipt_arm(&r);
    mb_receipt_cancel(&r, t);
    CHECK(mb_receipt_frame_ticket(&r) == 0 && !mb_receipt_presented(&r, t));
    CHECK(frame(&r, 1) == 0 && mb_receipt_take(&r) == 0);
  }
  // withdrawn, asked again, the old one's word late: only the new one is told, by a frame begun after it
  {
    MbReceipt r = {0};
    uint64_t t1 = mb_receipt_ask(&r, &seq);
    CHECK(frame(&r, 0) == t1);
    mb_receipt_cancel(&r, t1);
    uint64_t t2 = mb_receipt_ask(&r, &seq);
    CHECK(!mb_receipt_presented(&r, t1) && mb_receipt_take(&r) == 0);
    CHECK(frame(&r, 1) == t2 && mb_receipt_take(&r) == t2);
  }
  // presented, not told yet, then asked again: the old goes untold, the new waits for its own frame
  {
    MbReceipt r = {0};
    uint64_t t1 = mb_receipt_ask(&r, &seq);
    CHECK(frame(&r, 1) == t1 && r.due == t1);
    uint64_t t2 = mb_receipt_ask(&r, &seq);
    CHECK(mb_receipt_take(&r) == 0);
    CHECK(frame(&r, 1) == t2 && mb_receipt_take(&r) == t2);
  }
  // withdrawn once presented, before it is told: not told; another ticket's withdrawal leaves it
  {
    MbReceipt r = {0};
    uint64_t t = mb_receipt_ask(&r, &seq);
    CHECK(frame(&r, 1) == t);
    mb_receipt_cancel(&r, t + 1000);
    mb_receipt_cancel(&r, 0);
    CHECK(r.due == t);
    mb_receipt_cancel(&r, t);
    CHECK(mb_receipt_take(&r) == 0);
  }
  // its slot made fresh (detached, another surface in its wid): the old ticket's word tells nothing
  {
    MbReceipt r = {0};
    uint64_t t = mb_receipt_ask(&r, &seq);
    CHECK(frame(&r, 0) == t);
    memset(&r, 0, sizeof r);
    CHECK(!mb_receipt_presented(&r, t) && mb_receipt_take(&r) == 0);
    CHECK(frame(&r, 1) == 0);
  }
  // ---- Windows' retry, as win_app.c drives it: each frame's present said by the test (a refused present, an
  // occluded one, a shown one), the swap chain's test (mb_render_present_test) and the message's post stubbed ----
  // a static surface, its first receipt frame refused: retried (no poke), the retry presented told once
  {
    MbReceipt r = {0};
    int occ = -1;
    uint64_t t = mb_receipt_ask(&r, &seq);
    mb_receipt_arm(&r);
    CHECK(mb_receipt_after_present(&r, mb_receipt_frame_ticket(&r), 0, 0, 0, &occ) == MB_RECEIPT_RETRY && occ == 0);
    CHECK(r.want == t && r.due == 0);
    // (at the back-off: drawn, its last frame not occluded, no test asked)
    CHECK(mb_receipt_retry(&r, occ, -1) == MB_RECEIPT_RETRY_DRAW);
    mb_receipt_arm(&r);
    CHECK(mb_receipt_after_present(&r, mb_receipt_frame_ticket(&r), 1, 1, 0, &occ) == MB_RECEIPT_DUE);
    CHECK(mb_receipt_take(&r) == t && mb_receipt_take(&r) == 0);
    // (a retry deadline still set after it was told: dropped, nothing drawn)
    CHECK(mb_receipt_retry(&r, occ, 1) == MB_RECEIPT_RETRY_DROP);
    // (the frame after it carries none: nothing asked again)
    mb_receipt_arm(&r);
    CHECK(mb_receipt_after_present(&r, mb_receipt_frame_ticket(&r), 0, 0, 0, &occ) == MB_RECEIPT_NONE);
  }
  // refused, then withdrawn before the retry: nothing asked again, never told
  {
    MbReceipt r = {0};
    int occ = 0;
    uint64_t t = mb_receipt_ask(&r, &seq);
    mb_receipt_arm(&r);
    CHECK(mb_receipt_after_present(&r, mb_receipt_frame_ticket(&r), 0, 0, 0, &occ) == MB_RECEIPT_RETRY);
    mb_receipt_cancel(&r, t);
    mb_receipt_arm(&r);
    CHECK(mb_receipt_after_present(&r, mb_receipt_frame_ticket(&r), 1, 1, 0, &occ) == MB_RECEIPT_NONE);
    // (a late present of the refused frame's ticket: nothing)
    CHECK(mb_receipt_after_present(&r, t, 1, 1, 0, &occ) == MB_RECEIPT_NONE && mb_receipt_take(&r) == 0);
  }
  // occluded: retried only as a test; still occluded, no frame drawn (asked again later); a change asked meanwhile is
  // drawn as any frame (it carries the ticket, its present occluded too: nothing told); no longer occluded, drawn and
  // told once with nothing else asked
  {
    MbReceipt r = {0};
    int occ = 0;
    uint64_t t = mb_receipt_ask(&r, &seq);
    mb_receipt_arm(&r);
    CHECK(mb_receipt_after_present(&r, mb_receipt_frame_ticket(&r), 1, 0, 0, &occ) == MB_RECEIPT_RETRY && occ == 1);
    CHECK(mb_receipt_retry(&r, occ, 0) == MB_RECEIPT_RETRY_LATER);
    CHECK(mb_receipt_retry(&r, occ, 0) == MB_RECEIPT_RETRY_LATER);
    mb_receipt_arm(&r);
    CHECK(mb_receipt_frame_ticket(&r) == t);
    CHECK(mb_receipt_after_present(&r, t, 1, 0, 0, &occ) == MB_RECEIPT_RETRY && occ == 1 && r.due == 0);
    CHECK(mb_receipt_retry(&r, occ, 1) == MB_RECEIPT_RETRY_DRAW);
    CHECK(mb_receipt_retry(&r, occ, -1) == MB_RECEIPT_RETRY_DRAW);
    mb_receipt_arm(&r);
    CHECK(mb_receipt_after_present(&r, mb_receipt_frame_ticket(&r), 1, 1, 0, &occ) == MB_RECEIPT_DUE && occ == 0);
    CHECK(mb_receipt_take(&r) == t);
    // (withdrawn while occluded: the test's retry draws nothing for it)
    uint64_t t2 = mb_receipt_ask(&r, &seq);
    mb_receipt_arm(&r);
    CHECK(mb_receipt_after_present(&r, t2, 1, 0, 0, &occ) == MB_RECEIPT_RETRY && occ == 1);
    mb_receipt_cancel(&r, t2);
    CHECK(mb_receipt_retry(&r, occ, 0) == MB_RECEIPT_RETRY_DROP);
    CHECK(mb_receipt_retry(&r, occ, 1) == MB_RECEIPT_RETRY_DROP);
  }
  // a must_present frame not presented: retried by its own (win_reveal.h), the receipt asks nothing more
  {
    MbReceipt r = {0};
    int occ = 0;
    uint64_t t = mb_receipt_ask(&r, &seq);
    mb_receipt_arm(&r);
    CHECK(mb_receipt_after_present(&r, t, 0, 0, 1, &occ) == MB_RECEIPT_NONE && r.want == t);
    // (one presented but unseen (occluded, its root minimized): its own retry done, the receipt's retry asked as any
    // other's, not left to a must_present retry that will not come)
    CHECK(mb_receipt_after_present(&r, t, 1, 0, 1, &occ) == MB_RECEIPT_RETRY && occ == 1 && r.want == t);
    CHECK(mb_receipt_after_present(&r, t, 1, 1, 1, &occ) == MB_RECEIPT_DUE && mb_receipt_take(&r) == t);
  }
  // its word: a message; that refused, a timer; both refused, left (0) for the next frame's or tick's end
  {
    int calls[2] = {0, 0};
    struct PostStub p = {{1, 1}, calls};
    int (*post)(void *) = post_stub_message;
    int (*timer)(void *) = post_stub_timer;
    CHECK(mb_receipt_post(post, timer, &p) == 1 && calls[0] == 1 && calls[1] == 0);
    p.ok[0] = 0;
    CHECK(mb_receipt_post(post, timer, &p) == 1 && calls[0] == 2 && calls[1] == 1);
    p.ok[1] = 0;
    CHECK(mb_receipt_post(post, timer, &p) == 0 && calls[0] == 3 && calls[1] == 2);
  }
  // which Windows surfaces take receipts: an embedded child window, never a texture surface (whose slot is a child too)
  CHECK(mb_receipt_win_surface(1, 0) == 1);
  CHECK(mb_receipt_win_surface(1, 1) == 0);
  CHECK(mb_receipt_win_surface(0, 1) == 0);
  CHECK(mb_receipt_win_surface(0, 0) == 0);
  if (failed) {
    fprintf(stderr, "embed_receipt_test: failed\n");
    return 1;
  }
  printf("embed_receipt_test: OK\n");
  return 0;
}
