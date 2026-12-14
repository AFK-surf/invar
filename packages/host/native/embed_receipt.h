// The host's receipt of an embedded surface's next frame presented (win.h / mac_embed.h mb_embed_request_presented),
// one surface's, as win_app.c and mac_app.m keep it in the surface's slot (made fresh with it: a surface detached, or
// another in its slot, has none of the old one's):
//   want    the ticket asked (0: none); asked again, the newer takes its place; withdrawn (cancel), none
//   armed   the ticket the frame under way was begun with (arm, as it begins): a ticket asked in a frame is the next
//           frame's, never the one under way's
//   due     the ticket of a frame presented, to be told (take: cleared before it is told)
// A frame is the ticket's (frame_ticket) only while that ticket is still the one asked; a frame presented with it makes
// it due once (presented), a frame not presented leaves it asked for one after it.
#ifndef MB_EMBED_RECEIPT_H
#define MB_EMBED_RECEIPT_H

#include <stdint.h>

// The receipt's calls (win_app.c, mac_app.m) are a library's exports where Invar is built into one an embedding host
// loads (GetProcAddress / dlsym), as invar_host_app_calls_utf8 is.
#if defined(_WIN32)
#define MB_EMBED_RECEIPT_API __declspec(dllexport)
#else
#define MB_EMBED_RECEIPT_API __attribute__((visibility("default")))
#endif

typedef struct {
  uint64_t want, armed, due;
} MbReceipt;

// A new ticket (nonzero, `*seq`'s next) asked: one presented of the old not told yet goes with it.
static inline uint64_t mb_receipt_ask(MbReceipt *r, uint64_t *seq) {
  uint64_t t = ++*seq;
  if (!t) t = ++*seq;
  r->want = t;
  r->due = 0;
  return t;
}

// As a frame begins: the ticket asked now is its.
static inline void mb_receipt_arm(MbReceipt *r) { r->armed = r->want; }

// The ticket of the frame under way (0: none): the one it was begun with, still asked.
static inline uint64_t mb_receipt_frame_ticket(const MbReceipt *r) {
  return r->armed && r->armed == r->want ? r->armed : 0;
}

// A frame of ticket `t` presented: 1 where `t` is still the one asked (now due), 0 otherwise (withdrawn, replaced).
static inline int mb_receipt_presented(MbReceipt *r, uint64_t t) {
  if (!t || r->want != t) return 0;
  r->want = 0;
  r->due = t;
  return 1;
}

// Ticket `t` withdrawn, asked or due.
static inline void mb_receipt_cancel(MbReceipt *r, uint64_t t) {
  if (!t) return;
  if (r->want == t) r->want = 0;
  if (r->due == t) r->due = 0;
}

// The ticket due (0: none), cleared before it is told.
static inline uint64_t mb_receipt_take(MbReceipt *r) {
  uint64_t t = r->due;
  r->due = 0;
  return t;
}

// What a frame carrying ticket `t` leaves to do once its present is known (win_app.c mb_host_present): `presented` its
// present submitted, `visible` and seen (not occluded, its root window not minimized, it not hidden), `must_present` a
// frame whose own failure (not presented) is retried already (win_reveal.h); presented unseen, its retry is the
// receipt's. MB_RECEIPT_DUE: `t` now due, to be told; MB_RECEIPT_RETRY: not seen, a frame asked again a back-off on
// (`*occluded`: submitted but unseen, drawn again only once it would be shown, mb_receipt_retry); MB_RECEIPT_NONE:
// nothing (no ticket, or `t` withdrawn or replaced meanwhile).
enum { MB_RECEIPT_NONE, MB_RECEIPT_DUE, MB_RECEIPT_RETRY };
static inline int mb_receipt_after_present(MbReceipt *r, uint64_t t, int presented, int visible, int must_present,
                                           int *occluded) {
  if (!t || r->want != t) return MB_RECEIPT_NONE;
  *occluded = presented && !visible;
  if (presented && visible) return mb_receipt_presented(r, t) ? MB_RECEIPT_DUE : MB_RECEIPT_NONE;
  return must_present && !presented ? MB_RECEIPT_NONE : MB_RECEIPT_RETRY;
}

// At its retry's deadline (Windows' own, apart from the frames' pacing): MB_RECEIPT_RETRY_DROP no ticket asked any more,
// nothing drawn for it; MB_RECEIPT_RETRY_LATER its last frame was submitted unseen (occluded, its root window minimized,
// it hidden: `unseen`) and `shown` (1 it would be shown, 0 not, -1 cannot say: asked only then) says not yet, asked
// again a back-off on with nothing drawn; MB_RECEIPT_RETRY_DRAW a frame drawn for it.
enum { MB_RECEIPT_RETRY_DROP, MB_RECEIPT_RETRY_LATER, MB_RECEIPT_RETRY_DRAW };
static inline int mb_receipt_retry(const MbReceipt *r, int unseen, int shown) {
  if (!r->want) return MB_RECEIPT_RETRY_DROP;
  if (unseen && shown == 0) return MB_RECEIPT_RETRY_LATER;
  return MB_RECEIPT_RETRY_DRAW;
}

// Whether a surface takes receipts on Windows: an embedded child window drawn into its own swap chain, never a texture
// surface (whose slot is an embedded child too, and whose published texture is not presented by Invar).
static inline int mb_receipt_win_surface(int embedded_child, int texture) { return embedded_child && !texture; }

// Its word posted: as a message (`post`), else a timer (`timer`, which takes no place in the queue); 0 where neither
// could be, left for the next frame's or tick's end.
static inline int mb_receipt_post(int (*post)(void *), int (*timer)(void *), void *ctx) {
  return post(ctx) || timer(ctx);
}

#endif
