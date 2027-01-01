// How an embedded surface takes the pointer and the focus (embed_flags.h), as mac_app.m and win_app.c ask it: every
// flag combination, the bits beyond the mask dropped, and a window of the app's own never taken for an embedded one.
//   cc -std=c99 -Wall -Wextra -Wcomment -Werror -O2 -Ipackages/host/native
//     packages/host/tests/embed_flags_test.c -o target/embed_flags_test && target/embed_flags_test
#include <stdint.h>
#include <stdio.h>
#include <string.h>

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

// mb_embed_present_now_ex as both platforms enter it (embed_flags.h invariants 2 and 3), modelled: a present draws a
// frame (the app's), which may call back into the ABI (`nest`: 1 a present, 2 a bounds set, 3 both); a bounds set
// inside a frame or a present records the size and its frame change (WM_SIZE, the Mac's setFrameSize:) draws nothing
// there; outside, on a shown surface, that change draws one frame of its own.
typedef struct {
  int frame_depth, draw_depth, in_tick, present_depth;
  int shown, nest;
  int frames, presents_ok, nested_present, nested_bounds;
  int32_t w, h, drawn_w, drawn_h;
  int32_t parent_w, parent_h;
} PresentModel;
static void pm_frame(PresentModel *m);
static int32_t pm_set_bounds(PresentModel *m, int32_t w, int32_t h) {
  if (!mb_embed_bounds_ok(w, h)) return 0;
  m->w = w;
  m->h = h;
  // (the frame change sent back: drawn at once only where nothing is on the stack and the surface is shown)
  if (m->shown && mb_embed_present_may_enter(m->frame_depth, m->draw_depth, m->in_tick, m->present_depth)) {
    m->in_tick = 1;
    pm_frame(m);
    m->in_tick = 0;
  }
  return 1;
}
static int32_t pm_present(PresentModel *m, uint32_t flags) {
  if (!mb_embed_present_may_enter(m->frame_depth, m->draw_depth, m->in_tick, m->present_depth)) return 0;
  m->present_depth++;
  m->in_tick = 1;
  if (mb_embed_present_syncs_parent(flags, m->parent_w, m->parent_h)) (void)pm_set_bounds(m, m->parent_w, m->parent_h);
  int ok = 0;
  if (m->w > 0 && m->h > 0) {
    pm_frame(m);
    ok = 1;
  }
  m->in_tick = 0;
  m->present_depth--;
  if (ok) m->presents_ok++;
  return ok;
}
static void pm_frame(PresentModel *m) {
  m->frame_depth++;
  m->frames++;
  m->drawn_w = m->w;
  m->drawn_h = m->h;
  int nest = m->nest;
  m->nest = 0;
  if (nest & 1) m->nested_present = pm_present(m, MB_EMBED_PRESENT_SYNC_PARENT);
  if (nest & 2) m->nested_bounds = pm_set_bounds(m, 33, 44);
  m->frame_depth--;
}

static void test_present_flags(void) {
  // The values the C ABI shares on both platforms (win.h kept them: MB_EMBED_PRESENT_NO_DWM_FLUSH was 1 there first).
  CHECK(MB_EMBED_PRESENT_NO_DWM_FLUSH == 1u);
  CHECK(MB_EMBED_PRESENT_SYNC_PARENT == 2u);
  CHECK(MB_EMBED_PRESENT_FLAGS_MASK == 3u);
  CHECK(mb_embed_present_flags_sanitize(0u) == 0u);
  CHECK(mb_embed_present_flags_sanitize(0xFFFFFFFFu) == 3u);
  CHECK(mb_embed_present_flags_sanitize(0x80000004u) == 0u);
  CHECK(mb_embed_present_flags_sanitize(0x80000006u) == MB_EMBED_PRESENT_SYNC_PARENT);
  // The compositor waited for unless NO_DWM_FLUSH, whatever else comes with it (0: mb_embed_present_now's wait).
  for (uint32_t f = 0; f < 16u; f++) {
    for (int hi = 0; hi <= 1; hi++) {
      uint32_t flags = f | (hi ? 0x80000000u : 0u);
      CHECK(mb_embed_present_waits_compositor(flags) == ((f & 1u) ? 0 : 1));
      // sized to a parent only when asked, and only to one of some size
      CHECK(mb_embed_present_syncs_parent(flags, 300.0, 200.0) == ((f & 2u) ? 1 : 0));
      CHECK(mb_embed_present_syncs_parent(flags, 0.0, 200.0) == 0);
      CHECK(mb_embed_present_syncs_parent(flags, 300.0, 0.0) == 0);
      CHECK(mb_embed_present_syncs_parent(flags, -1.0, -1.0) == 0);
    }
  }
  CHECK(mb_embed_present_syncs_parent(MB_EMBED_PRESENT_SYNC_PARENT, 0.5, 0.5) == 1);  // (points: a fraction is a size)
}

static void test_bounds_and_reentry(void) {
  // A bounds set: no size negative; 0 is a size (a surface of none); where it is placed is the host's.
  CHECK(mb_embed_bounds_ok(0, 0) && mb_embed_bounds_ok(1, 0) && mb_embed_bounds_ok(INT32_MAX, INT32_MAX));
  CHECK(!mb_embed_bounds_ok(-1, 0) && !mb_embed_bounds_ok(0, -1) && !mb_embed_bounds_ok(INT32_MIN, 5));

  // Entry: only with nothing on the stack.
  CHECK(mb_embed_present_may_enter(0, 0, 0, 0));
  CHECK(!mb_embed_present_may_enter(1, 0, 0, 0) && !mb_embed_present_may_enter(0, 1, 0, 0));
  CHECK(!mb_embed_present_may_enter(0, 0, 1, 0) && !mb_embed_present_may_enter(0, 0, 0, 1));

  // 1. hidden: bounds set, then presented at that size before it is shown; nothing drawn by the set itself
  PresentModel m;
  memset(&m, 0, sizeof m);
  m.parent_w = 300, m.parent_h = 200;
  CHECK(pm_set_bounds(&m, -1, 5) == 0 && m.w == 0);
  CHECK(pm_set_bounds(&m, 120, 80) == 1 && m.frames == 0);
  CHECK(pm_present(&m, MB_EMBED_PRESENT_NO_DWM_FLUSH) == 1 && m.frames == 1 && m.drawn_w == 120 && m.drawn_h == 80);
  // 2. SYNC_PARENT: sized to the parent first, one frame, at that size (its frame change drawing none inside)
  CHECK(pm_present(&m, MB_EMBED_PRESENT_SYNC_PARENT) == 1 && m.frames == 2 && m.drawn_w == 300 && m.drawn_h == 200);
  m.shown = 1;
  CHECK(pm_set_bounds(&m, 100, 50) == 1 && m.frames == 3);  // (shown, outside: its change draws, as before)
  CHECK(pm_present(&m, MB_EMBED_PRESENT_SYNC_PARENT) == 1 && m.frames == 4 && m.drawn_w == 300);
  // 3. a present asked inside its own frame: 0, the outer one's result and frame kept
  m.nest = 1;
  CHECK(pm_present(&m, 0) == 1);
  CHECK(m.nested_present == 0 && m.frames == 5 && m.presents_ok == 4);
  // 4. a bounds set inside the frame: taken, its change drawing nothing there (drawn at the old size, the new kept)
  m.nest = 2;
  CHECK(pm_present(&m, 0) == 1);
  CHECK(m.nested_bounds == 1 && m.frames == 6 && m.drawn_w == 300 && m.w == 33 && m.h == 44);
  // 5. both, the depths back to 0 after: the next present enters
  m.nest = 3;
  m.nested_present = -1;
  CHECK(pm_present(&m, MB_EMBED_PRESENT_SYNC_PARENT) == 1 && m.nested_present == 0 && m.frames == 7);
  CHECK(m.frame_depth == 0 && m.in_tick == 0 && m.present_depth == 0);
  CHECK(pm_present(&m, 0) == 1 && m.frames == 8 && m.drawn_w == 33);
  // 6. a surface of no size: nothing drawn, 0
  CHECK(pm_set_bounds(&m, 0, 10) == 1);
  m.shown = 0;
  CHECK(pm_present(&m, 0) == 0);
  m.parent_w = 0;
  CHECK(pm_present(&m, MB_EMBED_PRESENT_SYNC_PARENT) == 0 && m.w == 0);
}

// The root window cloak by surface (embed_flags.h MbEmbedCloakBook), against a modelled DWM whose calls can fail
// and whose windows can be destroyed: cloaked while any surface asks it, uncloaked as the last lets it go (off,
// detached, closed), each root on its own; an uncloak that fails kept owed and called again (the same ask again, any
// later ask, a detach, a retry) until it succeeds or the window is gone; a cloak that fails changing nothing.
#define CLK_N 8
#define CLK_P 4
#define CLK_ROOTS 8
static MbEmbedRootCloak clk_slots[CLK_N];
static uintptr_t clk_pend[CLK_P];
static MbEmbedCloakBook clk = {clk_slots, CLK_N, clk_pend, CLK_P};
static int dwm_cloaked[CLK_ROOTS], dwm_fail_on[CLK_ROOTS], dwm_fail_off[CLK_ROOTS], dwm_gone[CLK_ROOTS];
static int dwm_calls;
static int dwm(uintptr_t root, int on, void *ctx) {
  (void)ctx;
  dwm_calls++;
  if (root == 0 || root >= CLK_ROOTS) return 0;
  if (dwm_gone[root]) return on ? 0 : 1;
  if (on ? dwm_fail_on[root] : dwm_fail_off[root]) return 0;
  dwm_cloaked[root] = on ? 1 : 0;
  return 1;
}
static void clk_reset(void) {
  memset(clk_slots, 0, sizeof clk_slots);
  memset(clk_pend, 0, sizeof clk_pend);
  memset(dwm_cloaked, 0, sizeof dwm_cloaked);
  memset(dwm_fail_on, 0, sizeof dwm_fail_on);
  memset(dwm_fail_off, 0, sizeof dwm_fail_off);
  memset(dwm_gone, 0, sizeof dwm_gone);
  dwm_calls = 0;
}
static int clk_set(int wid, uintptr_t root, int on) { return mb_embed_root_cloak_set(&clk, wid, root, on, dwm, NULL); }
static void clk_drop(int wid) { mb_embed_root_cloak_drop(&clk, wid, dwm, NULL); }
// (with no call failing: every root a surface asks cloaked, none other, nothing owed)
static int clk_settled(void) {
  for (uintptr_t r = 1; r < CLK_ROOTS; r++)
    if (!dwm_gone[r] && dwm_cloaked[r] != mb_embed_root_cloak_held(&clk, -1, r)) return 0;
  return !mb_embed_root_cloak_owed(&clk);
}

static void test_root_cloak(void) {
  clk_reset();
  // 1. one surface: on, off; off again with nothing asked calls nothing
  CHECK(clk_set(1, 1, 1) == 1 && dwm_cloaked[1] && clk_slots[1].on && clk_slots[1].root == 1 && clk_settled());
  CHECK(clk_set(1, 0, 0) == 1 && !dwm_cloaked[1] && !clk_slots[1].on && clk_slots[1].root == 0 && clk_settled());
  dwm_calls = 0;
  CHECK(clk_set(1, 0, 0) == 1 && dwm_calls == 0);
  CHECK(clk_set(1, 0, 1) == 0);  // (on with no root)

  // 2. two surfaces of one root: the first off keeps it cloaked (no call), the second off uncloaks it
  CHECK(clk_set(1, 1, 1) && clk_set(2, 1, 1));
  dwm_calls = 0;
  CHECK(clk_set(1, 0, 0) == 1 && dwm_calls == 0 && dwm_cloaked[1] && clk_settled());
  CHECK(clk_set(2, 0, 0) == 1 && !dwm_cloaked[1] && clk_settled());

  // 3. detached while asking: uncloaked only as the last one goes, whichever order
  CHECK(clk_set(1, 1, 1) && clk_set(2, 1, 1) && clk_set(3, 2, 1));
  clk_drop(5);  // (a slot that asked nothing)
  clk_drop(2);
  CHECK(dwm_cloaked[1] && dwm_cloaked[2] && clk_settled());
  clk_drop(3);
  CHECK(dwm_cloaked[1] && !dwm_cloaked[2] && clk_settled());
  clk_drop(1);
  CHECK(!dwm_cloaked[1] && clk_settled());
  clk_drop(1);  // (dropped twice: nothing)
  CHECK(clk_settled());

  // 4. a surface moved to another root while asking: the new one cloaked, the old let go (only if no other asks it)
  CHECK(clk_set(1, 1, 1) && clk_set(1, 2, 1));
  CHECK(!dwm_cloaked[1] && dwm_cloaked[2] && clk_settled());
  CHECK(clk_set(4, 2, 1) && clk_set(1, 3, 1));
  CHECK(dwm_cloaked[2] && dwm_cloaked[3] && clk_settled());  // (4 still asks root 2)
  CHECK(clk_set(1, 0, 0) == 1 && !dwm_cloaked[3] && dwm_cloaked[2] && clk_settled());
  clk_drop(4);
  CHECK(!dwm_cloaked[2] && clk_settled());

  // 5. a cloak refused: 0, nothing changed (what it asked before kept)
  clk_reset();
  dwm_fail_on[3] = 1;
  CHECK(clk_set(6, 3, 1) == 0 && !clk_slots[6].on && clk_slots[6].root == 0 && clk_settled());
  CHECK(clk_set(6, 1, 1) == 1);
  CHECK(clk_set(6, 3, 1) == 0 && clk_slots[6].on && clk_slots[6].root == 1 && dwm_cloaked[1] && clk_settled());
  dwm_fail_on[3] = 0;
  clk_drop(6);
  CHECK(clk_settled());

  // 6. an uncloak refused as it is asked off: 0, owed; asked again it is called again (1 once it succeeds)
  clk_reset();
  CHECK(clk_set(1, 1, 1));
  dwm_fail_off[1] = 1;
  CHECK(clk_set(1, 0, 0) == 0 && dwm_cloaked[1] && !clk_slots[1].on && clk_slots[1].root == 1);
  CHECK(mb_embed_root_cloak_owed(&clk));
  dwm_calls = 0;
  CHECK(clk_set(1, 0, 0) == 0 && dwm_calls >= 1 && dwm_cloaked[1]);  // (still refused: called, still owed)
  dwm_fail_off[1] = 0;
  CHECK(clk_set(1, 0, 0) == 1 && !dwm_cloaked[1] && clk_settled());
  // 6b. owed, then asked on again for the same root: it is the slot's again, nothing owed
  CHECK(clk_set(1, 1, 1));
  dwm_fail_off[1] = 1;
  CHECK(clk_set(1, 0, 0) == 0);
  CHECK(clk_set(1, 1, 1) == 1 && clk_slots[1].on && dwm_cloaked[1]);
  dwm_fail_off[1] = 0;
  CHECK(clk_settled());
  // 6c. owed, then detached: the book keeps it, a retry uncloaks it
  dwm_fail_off[1] = 1;
  CHECK(clk_set(1, 0, 0) == 0);
  clk_drop(1);
  CHECK(clk_slots[1].root == 0 && dwm_cloaked[1] && mb_embed_root_cloak_owed(&clk));
  mb_embed_root_cloak_retry(&clk, dwm, NULL);
  CHECK(dwm_cloaked[1] && mb_embed_root_cloak_owed(&clk));  // (still refused)
  dwm_fail_off[1] = 0;
  mb_embed_root_cloak_retry(&clk, dwm, NULL);
  CHECK(!dwm_cloaked[1] && clk_settled());

  // 7. moved to another root whose old one's uncloak is refused: the new one the slot's, the old kept in the book;
  // the retry made by the next ask uncloaks it
  clk_reset();
  CHECK(clk_set(1, 1, 1));
  dwm_fail_off[1] = 1;
  CHECK(clk_set(1, 2, 1) == 1 && clk_slots[1].root == 2 && dwm_cloaked[1] && dwm_cloaked[2]);
  CHECK(mb_embed_root_cloak_owed(&clk));
  dwm_fail_off[1] = 0;
  CHECK(clk_set(2, 0, 0) == 1);  // (another slot's ask, nothing of its own: the owed one retried)
  CHECK(!dwm_cloaked[1] && dwm_cloaked[2] && clk_settled());
  // 7b. moved, the new root's cloak refused: nothing changed, the old one still the slot's
  dwm_fail_on[3] = 1;
  CHECK(clk_set(1, 3, 1) == 0 && clk_slots[1].root == 2 && clk_slots[1].on && dwm_cloaked[2] && clk_settled());
  dwm_fail_on[3] = 0;

  // 8. detached while asking, its uncloak refused: kept in the book; a slot asking that root again takes it over
  clk_reset();
  CHECK(clk_set(1, 1, 1));
  dwm_fail_off[1] = 1;
  clk_drop(1);
  CHECK(dwm_cloaked[1] && mb_embed_root_cloak_find(&clk, 1) >= 0 && mb_embed_root_cloak_owed(&clk));
  CHECK(clk_set(2, 1, 1) == 1 && clk_slots[2].on);
  CHECK(!mb_embed_root_cloak_owed(&clk) && mb_embed_root_cloak_find(&clk, 1) >= 0);
  dwm_fail_off[1] = 0;
  clk_drop(2);
  CHECK(!dwm_cloaked[1] && clk_settled());

  // 9. owed by a window since destroyed: done (nothing left to uncloak), forgotten
  clk_reset();
  CHECK(clk_set(1, 4, 1));
  dwm_fail_off[4] = 1;
  clk_drop(1);
  CHECK(mb_embed_root_cloak_owed(&clk));
  dwm_gone[4] = 1;
  mb_embed_root_cloak_retry(&clk, dwm, NULL);
  CHECK(!mb_embed_root_cloak_owed(&clk));
  dwm_gone[4] = 0, dwm_fail_off[4] = 0;
  dwm_cloaked[4] = 0;

  // 10. one root owed twice (a slot's and the book's): one success forgets both
  clk_reset();
  CHECK(clk_set(1, 1, 1) && clk_set(2, 1, 1));
  dwm_fail_off[1] = 1;
  clk_drop(2);                    // (1 still asks it: nothing owed)
  CHECK(!mb_embed_root_cloak_owed(&clk));
  CHECK(clk_set(1, 0, 0) == 0);   // (owed by slot 1)
  CHECK(clk_set(3, 1, 1) == 1);   // (slot 3 asks it: slot 1's debt let go at the next retry)
  mb_embed_root_cloak_retry(&clk, dwm, NULL);
  CHECK(clk_slots[1].root == 0 && dwm_cloaked[1]);
  dwm_fail_off[1] = 0;
  clk_drop(3);
  CHECK(!dwm_cloaked[1] && clk_settled());

  // 10b. every root Invar cloaked has its entry before it is cloaked, kept till it is seen uncloaked: the book full,
  // a new root refused (0, not cloaked, the slot as it was); moving and dropping never lose one (one slot over every
  // root, its old roots' uncloaks refused all along)
  clk_reset();
  for (uintptr_t r = 1; r < CLK_ROOTS; r++) dwm_fail_off[r] = 1;
  for (uintptr_t r = 1; r <= CLK_P; r++) CHECK(clk_set(1, r, 1) == 1 && clk_slots[1].root == r);
  for (uintptr_t r = 1; r <= CLK_P; r++) CHECK(dwm_cloaked[r] && mb_embed_root_cloak_find(&clk, r) >= 0);
  dwm_calls = 0;
  CHECK(clk_set(1, CLK_P + 1, 1) == 0 && !dwm_cloaked[CLK_P + 1] && clk_slots[1].root == CLK_P && clk_slots[1].on);
  CHECK(clk_set(2, CLK_P + 2, 1) == 0 && !dwm_cloaked[CLK_P + 2] && !clk_slots[2].on);
  CHECK(clk_set(2, 2, 1) == 1 && clk_slots[2].on);  // (a root with its entry already: taken)
  clk_drop(1);
  clk_drop(2);
  for (uintptr_t r = 1; r <= CLK_P; r++) CHECK(dwm_cloaked[r] && mb_embed_root_cloak_find(&clk, r) >= 0);
  CHECK(mb_embed_root_cloak_owed(&clk));
  memset(dwm_fail_off, 0, sizeof dwm_fail_off);
  mb_embed_root_cloak_retry(&clk, dwm, NULL);
  for (uintptr_t r = 1; r < CLK_ROOTS; r++) CHECK(!dwm_cloaked[r]);
  CHECK(clk_settled());
  for (int k = 0; k < CLK_P; k++) CHECK(clk_pend[k] == 0);
  // (entries free again: a new root taken)
  CHECK(clk_set(1, CLK_P + 1, 1) == 1);
  clk_drop(1);
  CHECK(clk_settled());

  // 11. out of range or no book: nothing
  CHECK(mb_embed_root_cloak_set(&clk, -1, 1, 1, dwm, NULL) == 0 && mb_embed_root_cloak_set(&clk, CLK_N, 1, 1, dwm, NULL) == 0);
  CHECK(mb_embed_root_cloak_set(NULL, 1, 1, 1, dwm, NULL) == 0 && mb_embed_root_cloak_set(&clk, 1, 1, 1, NULL, NULL) == 0);
  mb_embed_root_cloak_drop(&clk, CLK_N, dwm, NULL);
  mb_embed_root_cloak_drop(NULL, 1, dwm, NULL);
  mb_embed_root_cloak_retry(NULL, dwm, NULL);
  CHECK(!mb_embed_root_cloak_owed(NULL) && !mb_embed_root_cloak_held(NULL, -1, 1) && clk_settled());

  // 12. a run of asks, drops and retries by 3 surfaces over 3 roots with calls failing at random: once nothing fails
  // and every surface is dropped and the owed retried, no root is left cloaked and nothing owed
  clk_reset();
  unsigned seed = 12345u;
  for (int i = 0; i < 4000; i++) {
    seed = seed * 1103515245u + 12345u;
    int wid = 1 + (int)((seed >> 16) % 3u);
    uintptr_t root = 1 + (uintptr_t)((seed >> 20) % 3u);
    int op = (int)((seed >> 24) % 4u);
    for (uintptr_t r = 1; r <= 3; r++) {
      dwm_fail_off[r] = ((seed >> (8 + r)) & 3u) == 0;
      dwm_fail_on[r] = ((seed >> (12 + r)) & 7u) == 0;
    }
    if (op == 2) clk_drop(wid);
    else if (op == 3) mb_embed_root_cloak_retry(&clk, dwm, NULL);
    else (void)clk_set(wid, root, op);
    // (whatever failed: a root some surface asks is cloaked)
    for (uintptr_t r = 1; r <= 3; r++) {
      int asked_not_cloaked = mb_embed_root_cloak_held(&clk, -1, r) && !dwm_cloaked[r];
      // (and none cloaked without its entry: no uncloak ever lost)
      int cloaked_untracked = dwm_cloaked[r] && mb_embed_root_cloak_find(&clk, r) < 0;
      CHECK(!asked_not_cloaked && !cloaked_untracked);
      if (asked_not_cloaked || cloaked_untracked) i = 4000;
    }
  }
  memset(dwm_fail_off, 0, sizeof dwm_fail_off);
  memset(dwm_fail_on, 0, sizeof dwm_fail_on);
  for (int wid = 1; wid <= 3; wid++) clk_drop(wid);
  mb_embed_root_cloak_retry(&clk, dwm, NULL);
  CHECK(!dwm_cloaked[1] && !dwm_cloaked[2] && !dwm_cloaked[3] && clk_settled());
}

static void test_win_panel_activate_on_press(void) {
  CHECK(MB_WIN_PA_NOACTIVATE == 3);

  // Standalone floating panel with "activateOnPress": false:
  // - mouse and primary-touch presses return MA_NOACTIVATE / PA_NOACTIVATE
  // - press-time focus (SetFocus / WebView2 press MoveFocus) is skipped
  // - explicit focus (mb_embed_should_focus -> NativeView::focus, focus_back, foreground IME) stays allowed
  // - .moves_window(true) double-click auto-maximize/restore is skipped
  CHECK(mb_win_panel_non_activating_on_press(0, 1, 1) == 1);
  CHECK(mb_win_mouse_activate(0, 0, 1, 1) == MB_EMBED_MA_NOACTIVATE);
  CHECK(mb_win_pointer_activate(0, 1, 1) == MB_WIN_PA_NOACTIVATE);
  CHECK(mb_win_should_focus_on_press(0, 0, 1, 1) == 0);
  CHECK(mb_embed_should_focus(0, 0) == 1);
  CHECK(mb_win_should_dblclick_zoom(0, 1, 1) == 0);
  // Unknown or embedded-only flags on a standalone panel do not change its behavior.
  CHECK(mb_win_mouse_activate(0, MB_EMBED_FLAGS_MASK, 1, 1) == MB_EMBED_MA_NOACTIVATE);
  CHECK(mb_win_should_focus_on_press(0, MB_EMBED_FLAGS_MASK, 1, 1) == 0);

  // Default omitted or "activateOnPress": true: standalone panel keeps existing activating/focus/dblclick behavior.
  CHECK(mb_win_panel_non_activating_on_press(0, 1, 0) == 0);
  CHECK(mb_win_mouse_activate(0, 0, 1, 0) == MB_EMBED_MA_DEFAULT);
  CHECK(mb_win_pointer_activate(0, 1, 0) == MB_EMBED_MA_DEFAULT);
  CHECK(mb_win_should_focus_on_press(0, 0, 1, 0) == 1);
  CHECK(mb_win_should_dblclick_zoom(0, 1, 0) == 1);
  CHECK(mb_win_mouse_activate(0, MB_EMBED_NON_ACTIVATING, 1, 0) == MB_EMBED_MA_DEFAULT);
  CHECK(mb_win_should_focus_on_press(0, MB_EMBED_NON_ACTIVATING, 1, 0) == 1);

  // Non-panel top-level windows are unaffected even if no_activate_on_press is set.
  for (int no_act = 0; no_act <= 1; no_act++) {
    CHECK(mb_win_panel_non_activating_on_press(0, 0, no_act) == 0);
    CHECK(mb_win_mouse_activate(0, 0, 0, no_act) == MB_EMBED_MA_DEFAULT);
    CHECK(mb_win_pointer_activate(0, 0, no_act) == MB_EMBED_MA_DEFAULT);
    CHECK(mb_win_should_focus_on_press(0, 0, 0, no_act) == 1);
    CHECK(mb_win_should_dblclick_zoom(0, 0, no_act) == 1);
  }

  // Embedded child surfaces follow embed_flags only; panel / no_activate_on_press never alter them.
  int embedded_vals[] = {1, 5, -1};
  for (int ei = 0; ei < 3; ei++) {
    int embedded = embedded_vals[ei];
    for (int32_t f = 0; f <= 3; f++) {
      for (int hi = 0; hi <= 1; hi++) {
        int32_t flags = f | (hi ? (int32_t)0x40000000 : 0) | (hi ? 4 : 0);
        for (int panel = 0; panel <= 1; panel++) {
          for (int no_act = 0; no_act <= 1; no_act++) {
            CHECK(mb_win_panel_non_activating_on_press(embedded, panel, no_act) == 0);
            CHECK(mb_win_mouse_activate(embedded, flags, panel, no_act) ==
                  mb_embed_win_mouse_activate(embedded, flags));
            CHECK(mb_win_pointer_activate(embedded, panel, no_act) == MB_EMBED_MA_DEFAULT);
            CHECK(mb_win_should_focus_on_press(embedded, flags, panel, no_act) ==
                  mb_embed_should_focus(embedded, flags));
            CHECK(mb_win_should_dblclick_zoom(embedded, panel, no_act) == 1);
          }
        }
      }
    }
  }
}

int main(void) {
  // The values the C ABI and hostapi (embed_non_activating, embed_click_through) share.
  CHECK(MB_EMBED_NON_ACTIVATING == 1);
  CHECK(MB_EMBED_CLICK_THROUGH == 2);
  CHECK(MB_EMBED_WINDOW_CLICK_THROUGH == 4);
  CHECK(MB_EMBED_FLAGS_MASK == 7);
  CHECK(MB_EMBED_MA_DEFAULT == 0);
  CHECK(MB_EMBED_MA_NOACTIVATE == 3);  // winuser.h MA_NOACTIVATE

  // Sanitize keeps the known bits only, whatever else is set (a later host's flags, a negative value).
  CHECK(mb_embed_flags_sanitize(0) == 0);
  CHECK(mb_embed_flags_sanitize(1) == 1);
  CHECK(mb_embed_flags_sanitize(2) == 2);
  CHECK(mb_embed_flags_sanitize(3) == 3);
  CHECK(mb_embed_flags_sanitize(4) == 4);
  CHECK(mb_embed_flags_sanitize(7) == 7);
  CHECK(mb_embed_flags_sanitize(8) == 0);
  CHECK(mb_embed_flags_sanitize(0x7FFFFFF0) == 0);
  CHECK(mb_embed_flags_sanitize(0x7FFFFFF2) == 2);
  CHECK(mb_embed_flags_sanitize(-1) == 7);
  CHECK(mb_embed_flags_sanitize(INT32_MIN) == 0);

  // Every combination, embedded or not, with and without unknown high bits.
  for (int embedded = 0; embedded <= 1; embedded++) {
    for (int32_t f = 0; f <= 7; f++) {
      for (int hi = 0; hi <= 1; hi++) {
        int32_t flags = f | (hi ? (int32_t)0x40000000 : 0) | (hi ? 8 : 0);
        int na = embedded && (f & MB_EMBED_NON_ACTIVATING);
        int ct = embedded && (f & MB_EMBED_CLICK_THROUGH);
        int wc = embedded && (f & MB_EMBED_WINDOW_CLICK_THROUGH);
        CHECK(mb_embed_is_non_activating(embedded, flags) == (na ? 1 : 0));
        CHECK(mb_embed_is_click_through(embedded, flags) == (ct ? 1 : 0));
        CHECK(mb_embed_owns_window_click_through(embedded, flags) == (wc ? 1 : 0));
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
  CHECK(!mb_embed_owns_window_click_through(0, MB_EMBED_FLAGS_MASK));
  CHECK(mb_embed_win_mouse_activate(0, MB_EMBED_NON_ACTIVATING) == MB_EMBED_MA_DEFAULT);
  // An embedded surface is any nonzero `embedded`.
  CHECK(mb_embed_is_click_through(5, MB_EMBED_CLICK_THROUGH));
  CHECK(mb_embed_owns_window_click_through(5, MB_EMBED_WINDOW_CLICK_THROUGH | 8));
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

  test_present_flags();
  test_bounds_and_reentry();
  test_root_cloak();
  test_win_panel_activate_on_press();

  if (failed) return 1;
  printf("embed_flags_test: ok\n");
  return 0;
}
