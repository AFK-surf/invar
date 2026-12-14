// How an embedded surface takes the pointer and the focus (embed_flags.h), as mac_app.m and win_app.c ask it: every
// flag combination, the bits beyond the mask dropped, and a window of the app's own never taken for an embedded one.
//   cc -std=c99 -Wall -Wextra -Wcomment -Werror -O2 -Ipackages/host/native
//     packages/host/tests/embed_flags_test.c -o target/embed_flags_test && target/embed_flags_test
#include <stdint.h>
#include <stdio.h>

#include "embed_flags.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

// win_app.c's surface for one button's press and release, as its procedure takes them: the entry first (a press
// makes its up its own again; the up of a cancelled press swallowed), then a web view's (`on_view`) or the canvas's.
// surf_down / surf_up: 1 a web view took it, 2 the canvas took it, 3 the canvas dropped it (an up of no down it holds
// on a click-through surface), 0 swallowed. surf_set: mb_embed_set_flags's drop.
typedef struct {
  int sup, canvas_mask, right_down, views_held, cancels;
  int32_t flags;
} Surf;
static int canvas_bit(int btn) { return btn == MB_EMBED_BTN_L ? 1 : btn == MB_EMBED_BTN_M ? 2 : 0; }
static int surf_down(Surf *f, int btn, int on_view) {
  mb_embed_suppress_on_down(&f->sup, btn);
  if (on_view) {
    f->views_held |= btn;
    return 1;
  }
  if (btn == MB_EMBED_BTN_R) f->right_down = 1;
  else f->canvas_mask |= canvas_bit(btn);
  return 2;
}
static int surf_up(Surf *f, int btn, int on_view) {
  if (mb_embed_suppress_on_up(&f->sup, btn)) return 0;  // (nothing else touched: no capture let go)
  if (on_view && !(f->canvas_mask & canvas_bit(btn))) {
    f->views_held &= ~btn;
    return 1;
  }
  int held = btn == MB_EMBED_BTN_R ? f->right_down : (f->canvas_mask & canvas_bit(btn)) != 0;
  if (btn == MB_EMBED_BTN_R) f->right_down = 0;
  else f->canvas_mask &= ~canvas_bit(btn);
  return mb_embed_canvas_takes_up(1, f->flags, held) ? 2 : 3;
}
static void surf_set(Surf *f, int32_t flags) {
  MbEmbedPointerDrop d = mb_embed_click_through_drop(f->flags, flags, f->canvas_mask, f->right_down);
  f->flags = flags;
  if (!d.views) return;
  int views_held = f->views_held;
  f->views_held = 0;
  mb_embed_suppress_after_drop(&f->sup, d, views_held);
  f->cancels += d.primary + d.middle + d.secondary;
  f->canvas_mask = 0;
  f->right_down = 0;
}

int main(void) {
  // The values the C ABI and hostapi (embed_non_activating, embed_click_through) share.
  CHECK(MB_EMBED_NON_ACTIVATING == 1);
  CHECK(MB_EMBED_CLICK_THROUGH == 2);
  CHECK(MB_EMBED_FLAGS_MASK == 3);
  CHECK(MB_EMBED_MA_DEFAULT == 0);
  CHECK(MB_EMBED_MA_NOACTIVATE == 3);  // winuser.h MA_NOACTIVATE

  // Sanitize keeps the known bits only, whatever else is set (a later host's flags, a negative value).
  CHECK(mb_embed_flags_sanitize(0) == 0);
  CHECK(mb_embed_flags_sanitize(1) == 1);
  CHECK(mb_embed_flags_sanitize(2) == 2);
  CHECK(mb_embed_flags_sanitize(3) == 3);
  CHECK(mb_embed_flags_sanitize(4) == 0);
  CHECK(mb_embed_flags_sanitize(0x7FFFFFF0) == 0);
  CHECK(mb_embed_flags_sanitize(0x7FFFFFF2) == 2);
  CHECK(mb_embed_flags_sanitize(-1) == 3);
  CHECK(mb_embed_flags_sanitize(INT32_MIN) == 0);

  // Every combination, embedded or not, with and without unknown high bits.
  for (int embedded = 0; embedded <= 1; embedded++) {
    for (int32_t f = 0; f <= 3; f++) {
      for (int hi = 0; hi <= 1; hi++) {
        int32_t flags = f | (hi ? (int32_t)0x40000000 : 0) | (hi ? 4 : 0);
        int na = embedded && (f & MB_EMBED_NON_ACTIVATING);
        int ct = embedded && (f & MB_EMBED_CLICK_THROUGH);
        CHECK(mb_embed_is_non_activating(embedded, flags) == (na ? 1 : 0));
        CHECK(mb_embed_is_click_through(embedded, flags) == (ct ? 1 : 0));
        CHECK(mb_embed_should_focus(embedded, flags) == (na ? 0 : 1));
        CHECK(mb_embed_win_mouse_activate(embedded, flags) == (na ? MB_EMBED_MA_NOACTIVATE : MB_EMBED_MA_DEFAULT));
        // the first press: a non-activating surface's always; otherwise the platform's own answer
        CHECK(mb_embed_accepts_first_mouse(embedded, flags, 0) == (na ? 1 : 0));
        CHECK(mb_embed_accepts_first_mouse(embedded, flags, 1) == 1);
        CHECK(mb_embed_accepts_first_mouse(embedded, flags, 7) == 1);
      }
    }
  }

  // A window of the app's own: flags never apply, whatever its field holds.
  CHECK(mb_embed_should_focus(0, MB_EMBED_FLAGS_MASK));
  CHECK(!mb_embed_is_click_through(0, MB_EMBED_FLAGS_MASK));
  CHECK(mb_embed_win_mouse_activate(0, MB_EMBED_NON_ACTIVATING) == MB_EMBED_MA_DEFAULT);
  // An embedded surface is any nonzero `embedded`.
  CHECK(mb_embed_is_click_through(5, MB_EMBED_CLICK_THROUGH));
  CHECK(!mb_embed_should_focus(-1, MB_EMBED_NON_ACTIVATING));

  // The keys taken from the surface only as non-activating is turned on.
  for (int32_t before = 0; before <= 3; before++) {
    for (int32_t after = 0; after <= 3; after++) {
      int want = !(before & MB_EMBED_NON_ACTIVATING) && (after & MB_EMBED_NON_ACTIVATING);
      CHECK(mb_embed_should_resign_focus(before, after) == want);
      CHECK(mb_embed_should_resign_focus(before | 8, after | 16) == want);
    }
  }
  CHECK(!mb_embed_should_resign_focus(0, 4));
  CHECK(mb_embed_should_resign_focus(4, -1));

  // A web view's press on a surface (Windows' win_views.cpp mb_views_input, asking mb_app_may_focus): the mouse
  // the page's on every surface, its keys moved to it (MoveFocus) only where the surface may take them.
  CHECK(mb_embed_should_focus(1, 0) && mb_embed_should_focus(1, MB_EMBED_CLICK_THROUGH));
  CHECK(!mb_embed_should_focus(1, MB_EMBED_NON_ACTIVATING));
  CHECK(!mb_embed_should_focus(1, MB_EMBED_NON_ACTIVATING | MB_EMBED_CLICK_THROUGH));

  // Click-through turned on: what of a press is dropped, for each mask and secondary state; nothing unless it is
  // turned on (already on, turned off, or never).
  for (int32_t before = 0; before <= 3; before++) {
    for (int32_t after = 0; after <= 3; after++) {
      for (int mask = 0; mask <= 3; mask++) {
        for (int right = 0; right <= 1; right++) {
          MbEmbedPointerDrop d = mb_embed_click_through_drop(before, after, mask, right);
          int on = !(before & MB_EMBED_CLICK_THROUGH) && (after & MB_EMBED_CLICK_THROUGH);
          CHECK(d.views == on);
          CHECK(d.primary == (on && (mask & 1)));
          CHECK(d.middle == (on && (mask & 2)));
          CHECK(d.secondary == (on && right));
          CHECK(d.release == (on && mask != 0));
        }
      }
    }
  }
  // (unknown bits change nothing)
  MbEmbedPointerDrop hi = mb_embed_click_through_drop(0x40, 0x40 | MB_EMBED_CLICK_THROUGH, 1, 0);
  CHECK(hi.views && hi.primary && hi.release && !hi.middle && !hi.secondary);

  // An up on the canvas: always on a surface that is not click-through; on a click-through one only the up of a down
  // it holds (none without its down, after the drop above cleared it).
  for (int embedded = 0; embedded <= 1; embedded++) {
    for (int32_t f = 0; f <= 3; f++) {
      int ct = embedded && (f & MB_EMBED_CLICK_THROUGH);
      CHECK(mb_embed_canvas_takes_up(embedded, f, 1) == 1);
      CHECK(mb_embed_canvas_takes_up(embedded, f, 0) == (ct ? 0 : 1));
    }
  }
  // The drop, then an up arriving anyway (a capture the system hands back late): nothing reaches the canvas.
  {
    int mask = 1;
    MbEmbedPointerDrop d = mb_embed_click_through_drop(0, MB_EMBED_CLICK_THROUGH, mask, 0);
    if (d.views) mask = 0;
    CHECK(d.primary && mask == 0);
    CHECK(!mb_embed_canvas_takes_up(1, MB_EMBED_CLICK_THROUGH, (mask & 1) != 0));
  }

  // A press cancelled by click-through, then click-through off again before the button is let go, on the model of
  // win_app.c's surface (below): its up swallowed wherever it is let go, the canvas or a web view; the next press and
  // its up handed on as any, in both directions.
  {
    Surf f = {0, 0, 0, 0, 0, 0};
    // (1) a web view's press, click-through on and off, let go over the canvas: swallowed
    CHECK(surf_down(&f, MB_EMBED_BTN_L, 1) == 1);
    surf_set(&f, MB_EMBED_CLICK_THROUGH);
    CHECK(f.views_held == 0 && f.sup == MB_EMBED_BTN_L);
    surf_set(&f, 0);
    CHECK(surf_up(&f, MB_EMBED_BTN_L, 0) == 0 && f.sup == 0);
    //     the next press on the canvas and its up: the canvas's
    CHECK(surf_down(&f, MB_EMBED_BTN_L, 0) == 2);
    CHECK(surf_up(&f, MB_EMBED_BTN_L, 0) == 2);
    // (2) the canvas's press, click-through on and off, let go over a web view: swallowed (never the view's)
    CHECK(surf_down(&f, MB_EMBED_BTN_M, 0) == 2);
    surf_set(&f, MB_EMBED_CLICK_THROUGH);
    CHECK(f.canvas_mask == 0 && f.sup == MB_EMBED_BTN_M && f.cancels == 1);
    surf_set(&f, 0);
    CHECK(surf_up(&f, MB_EMBED_BTN_M, 1) == 0 && f.sup == 0);
    //     the next press on the web view and its up: the view's
    CHECK(surf_down(&f, MB_EMBED_BTN_M, 1) == 1);
    CHECK(surf_up(&f, MB_EMBED_BTN_M, 1) == 1);
    // (3) every button at once (the canvas's primary and secondary, a web view's X1): all three swallowed, still
    // click-through or not, the canvas's three cancels told once each
    f.cancels = 0;
    surf_down(&f, MB_EMBED_BTN_L, 0);
    surf_down(&f, MB_EMBED_BTN_R, 0);
    f.views_held |= MB_EMBED_BTN_X1;
    surf_set(&f, MB_EMBED_CLICK_THROUGH);
    CHECK(f.sup == (MB_EMBED_BTN_L | MB_EMBED_BTN_R | MB_EMBED_BTN_X1) && f.cancels == 2);
    CHECK(surf_up(&f, MB_EMBED_BTN_R, 0) == 0);
    surf_set(&f, 0);
    CHECK(surf_up(&f, MB_EMBED_BTN_X1, 1) == 0 && surf_up(&f, MB_EMBED_BTN_L, 1) == 0 && f.sup == 0);
    // (4) a button pressed again before its old up came: that press's up handed on
    surf_down(&f, MB_EMBED_BTN_L, 0);
    surf_set(&f, MB_EMBED_CLICK_THROUGH);
    surf_set(&f, 0);
    CHECK(surf_down(&f, MB_EMBED_BTN_L, 0) == 2 && f.sup == 0);
    CHECK(surf_up(&f, MB_EMBED_BTN_L, 0) == 2);
    // (4b) the canvas's primary held, click-through on and off, a web view's middle pressed (its new capture): the old
    // primary's up swallowed, the view's press and its capture kept, its middle's up the view's
    CHECK(surf_down(&f, MB_EMBED_BTN_L, 0) == 2);
    surf_set(&f, MB_EMBED_CLICK_THROUGH);
    surf_set(&f, 0);
    CHECK(surf_down(&f, MB_EMBED_BTN_M, 1) == 1 && f.views_held == MB_EMBED_BTN_M);
    CHECK(surf_up(&f, MB_EMBED_BTN_L, 0) == 0);
    CHECK(f.views_held == MB_EMBED_BTN_M);
    CHECK(surf_up(&f, MB_EMBED_BTN_M, 1) == 1 && f.views_held == 0);
    // (5) still click-through: an up the canvas holds no down of reaches it not (none without its down)
    surf_set(&f, MB_EMBED_CLICK_THROUGH);
    CHECK(surf_up(&f, MB_EMBED_BTN_L, 0) == 3);
    // (6) no drop (already click-through), nothing held: nothing swallowed; an up never cancelled never swallowed
    int sup = 0;
    mb_embed_suppress_after_drop(&sup, mb_embed_click_through_drop(MB_EMBED_CLICK_THROUGH, MB_EMBED_FLAGS_MASK, 3, 1), 0);
    mb_embed_suppress_after_drop(&sup, mb_embed_click_through_drop(0, MB_EMBED_CLICK_THROUGH, 0, 0), 0);
    CHECK(sup == 0);
    CHECK(!mb_embed_suppress_on_up(&sup, MB_EMBED_BTN_L) && !mb_embed_suppress_on_up(&sup, MB_EMBED_BTN_X2));
  }

  // The web views' pointer dropped for surface 4: hovered only (one leave), captured only (one leave, release),
  // both the same view (one leave, release), both different views (two leaves, release), and another window's
  // views left alone.
  {
    int hov, cap, lh, lc, rel;
    hov = 7, cap = 0;
    rel = mb_embed_views_drop(4, &hov, 4, &cap, -1, &lh, &lc);
    CHECK(hov == 0 && cap == 0 && lh == 1 && lc == 0 && rel == 0);
    hov = 0, cap = 9;
    rel = mb_embed_views_drop(4, &hov, -1, &cap, 4, &lh, &lc);
    CHECK(hov == 0 && cap == 0 && lh == 0 && lc == 1 && rel == 1);
    hov = 9, cap = 9;
    rel = mb_embed_views_drop(4, &hov, 4, &cap, 4, &lh, &lc);
    CHECK(hov == 0 && cap == 0 && lh == 1 && lc == 0 && rel == 1);
    hov = 7, cap = 9;
    rel = mb_embed_views_drop(4, &hov, 4, &cap, 4, &lh, &lc);
    CHECK(hov == 0 && cap == 0 && lh == 1 && lc == 1 && rel == 1);
    hov = 7, cap = 9;
    rel = mb_embed_views_drop(4, &hov, 2, &cap, 3, &lh, &lc);
    CHECK(hov == 7 && cap == 9 && lh == 0 && lc == 0 && rel == 0);
    hov = 7, cap = 9;
    rel = mb_embed_views_drop(4, &hov, 2, &cap, 4, &lh, &lc);
    CHECK(hov == 7 && cap == 0 && lh == 0 && lc == 1 && rel == 1);
    hov = 0, cap = 0;
    rel = mb_embed_views_drop(4, &hov, -1, &cap, -1, &lh, &lc);
    CHECK(hov == 0 && cap == 0 && lh == 0 && lc == 0 && rel == 0);
  }

  if (failed) return 1;
  printf("embed_flags_test: ok\n");
  return 0;
}
