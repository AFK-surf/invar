// window_place.h: where a secondary window opens across several screens (top-left and Cocoa coordinates).
#include "window_place.h"
#include <stdio.h>
#include <stdlib.h>

static int fails;
#define CHECK(c)                                                    \
  do {                                                              \
    if (!(c)) {                                                     \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); \
      fails++;                                                      \
    }                                                               \
  } while (0)

static MbPlaceRect rect(double x, double y, double w, double h) {
  MbPlaceRect r = {x, y, w, h};
  return r;
}

static int inside(MbPlaceRect r, MbPlaceRect work) {
  return r.x >= work.x && r.y >= work.y && r.x + r.w <= work.x + work.w && r.y + r.h <= work.y + work.h;
}

static int same_rect(MbPlaceRect a, MbPlaceRect b) { return a.x == b.x && a.y == b.y && a.w == b.w && a.h == b.h; }

static MbPlaceIn on(MbPlaceRect bounds, MbPlaceRect work, double w, double h) {
  MbPlaceIn in = {0};
  in.bounds = bounds;
  in.work = work;
  in.want_w = w, in.want_h = h;
  in.same_step = 28;
  in.anchor_step = 32;
  return in;
}

// Top-left coordinates (Windows, X11, the hosts' unified space): a main screen and screens left, right, above, below.
static const MbPlaceRect main_b = {0, 0, 1920, 1080}, main_w = {0, 0, 1920, 1040};
static const MbPlaceRect left_b = {-1280, 100, 1280, 1024}, left_w = {-1280, 125, 1280, 999};
static const MbPlaceRect right_b = {1920, -200, 2560, 1440}, right_w = {1920, -200, 2560, 1400};
static const MbPlaceRect top_b = {200, -900, 1440, 900}, top_w = {200, -875, 1440, 875};
static const MbPlaceRect below_b = {0, 1080, 3840, 2160}, below_w = {0, 1080, 3840, 2100};

static void single_screen(void) {
  MbPlaceRect at;
  MbPlaceIn in = on(main_b, main_w, 800, 600);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, rect(560, 220, 800, 600)));
  in.has_anchor = 1, in.anchor = rect(100, 100, 900, 700);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_ANCHOR);
  CHECK(same_rect(at, rect(132, 132, 800, 600)));
  // (larger than the work area: held to it, centred)
  in = on(main_b, main_w, 2400, 1300);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, main_w));
  // (a minimum larger than the work area is held to it too)
  in = on(main_b, main_w, 300, 200);
  in.least_w = 5000, in.least_h = 5000;
  mb_place_window(&in, &at);
  CHECK(same_rect(at, main_w));
  // (no work area: the whole screen)
  in = on(main_b, rect(0, 0, 0, 0), 400, 400);
  mb_place_window(&in, &at);
  CHECK(same_rect(at, rect(760, 340, 400, 400)));
}

static void side_screens(void) {
  MbPlaceRect at;
  // Left of the main screen (negative x): centred in its own work area, never on the main screen.
  MbPlaceIn in = on(left_b, left_w, 800, 600);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, rect(-1040, 324.5, 800, 600)));
  CHECK(inside(at, left_w));
  // Above (negative y), a different resolution.
  in = on(top_b, top_w, 1000, 700);
  mb_place_window(&in, &at);
  CHECK(same_rect(at, rect(420, -787.5, 1000, 700)) && inside(at, top_w));
  // Below, a larger screen.
  in = on(below_b, below_w, 1000, 700);
  mb_place_window(&in, &at);
  CHECK(same_rect(at, rect(1420, 1780, 1000, 700)) && inside(at, below_w));
  // Right, its top above the main screen's.
  in = on(right_b, right_w, 1000, 700);
  in.has_anchor = 1, in.anchor = rect(2000, -150, 1200, 800);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_ANCHOR);
  CHECK(same_rect(at, rect(2032, -118, 1000, 700)));
}

static void saved_role(void) {
  MbPlaceRect at;
  // A role kept on the left screen, opened on the main one: its size only, never back onto the left screen.
  MbPlaceIn in = on(main_b, main_w, 0, 0);
  MbPlaceRect kept = rect(-1200, 300, 700, 500);
  CHECK(mb_place_pick_size(0, 0, 0, 1, kept.w, kept.h, 900, 720, &in.want_w, &in.want_h) == 2);
  in.has_saved = 1, in.saved = kept;
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, rect(610, 270, 700, 500)) && inside(at, main_w));
  // With a window to act from there: beside it, still on the main screen.
  in.has_anchor = 1, in.anchor = rect(50, 60, 900, 700);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_ANCHOR);
  CHECK(same_rect(at, rect(82, 92, 700, 500)));
  // Kept on the main screen: where it was.
  kept = rect(300, 200, 700, 500);
  in.saved = kept;
  CHECK(mb_place_window(&in, &at) == MB_PLACE_SAVED);
  CHECK(same_rect(at, kept));
  // Kept straddling the main screen's right edge, its centre on the main screen: held inside the work area.
  in.saved = rect(1500, 700, 700, 500);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_SAVED);
  CHECK(same_rect(at, rect(1220, 540, 700, 500)));
  // Its centre on the right screen: not taken on the main one.
  in.saved = rect(1600, 100, 700, 500);
  CHECK(!mb_place_on_target(main_b, in.saved) && mb_place_on_target(right_b, in.saved));
  CHECK(mb_place_window(&in, &at) == MB_PLACE_ANCHOR);
  // A live one of the role elsewhere lends its size before the kept one.
  double w = 0, h = 0;
  CHECK(mb_place_pick_size(1, 640, 480, 1, 700, 500, 900, 720, &w, &h) == 1 && w == 640 && h == 480);
  CHECK(mb_place_pick_size(0, 0, 0, 0, 700, 500, 900, 720, &w, &h) == 3 && w == 900 && h == 720);
}

static void same_role(void) {
  MbPlaceRect at;
  // One of the role on the target: cascaded from it, before the kept place and the anchor.
  MbPlaceIn in = on(right_b, right_w, 800, 600);
  in.has_same = 1, in.same = rect(2100, 0, 800, 600);
  in.has_saved = 1, in.saved = rect(2500, 300, 800, 600);
  in.has_anchor = 1, in.anchor = rect(1950, -100, 900, 700);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_SAME);
  CHECK(same_rect(at, rect(2128, 28, 800, 600)));
  // Cascading at the right and bottom edges: held inside, never slid onto a neighbour.
  in.same = rect(3700, 580, 800, 600);
  mb_place_window(&in, &at);
  CHECK(same_rect(at, rect(3680, 600, 800, 600)) && inside(at, right_w));
  CHECK(at.x + at.w <= right_b.x + right_b.w);
  // The main screen's bottom-right corner, the screen below and the right one its neighbours.
  in = on(main_b, main_w, 800, 600);
  in.has_anchor = 1, in.anchor = rect(1100, 430, 820, 610);
  in.anchor_step = mb_place_anchor_step(7, 1.0);
  mb_place_window(&in, &at);
  CHECK(same_rect(at, rect(1120, 440, 800, 600)) && inside(at, main_w));
}

static void anchor_steps(void) {
  CHECK(mb_place_anchor_step(1, 1.0) == 32);
  CHECK(mb_place_anchor_step(8, 1.0) == 256);
  CHECK(mb_place_anchor_step(9, 1.0) == 32);
  CHECK(mb_place_anchor_step(31, 2.0) == 448);
  CHECK(mb_place_anchor_step(0, 0.0) == 32);
}

// Cocoa: y up, the main screen's bottom-left (0, 0); a screen above it and one to its left, lower.
static void cocoa(void) {
  MbPlaceRect main_cb = {0, 0, 1512, 982}, main_cw = {0, 0, 1512, 949};
  MbPlaceRect up_cb = {-200, 982, 2560, 1440}, up_cw = {-200, 982, 2560, 1415};
  MbPlaceRect low_cb = {-1920, -400, 1920, 1080}, low_cw = {-1920, -400, 1920, 1055};
  MbPlaceRect at;
  MbPlaceIn in = on(up_cb, up_cw, 800, 600);
  in.y_up = 1;
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, rect(680, 1389.5, 800, 600)) && inside(at, up_cw));
  // Cascade "down" is a smaller y: the top edge 28 below the other's.
  in.has_same = 1, in.same = rect(100, 1500, 800, 600);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_SAME);
  CHECK(same_rect(at, rect(128, 1472, 800, 600)));
  // A different size keeps the cascade's top edge.
  in.want_w = 600, in.want_h = 400;
  mb_place_window(&in, &at);
  CHECK(at.y + at.h == 1500 + 600 - 28);
  // At the bottom of the screen above: held above the main screen, never onto it.
  in.want_w = 800, in.want_h = 600;
  in.same = rect(100, 990, 800, 600);
  mb_place_window(&in, &at);
  CHECK(same_rect(at, rect(128, 982, 800, 600)) && inside(at, up_cw));
  // A kept frame on the main screen does not bring a window on the lower-left one back there.
  in = on(low_cb, low_cw, 700, 500);
  in.y_up = 1;
  in.has_saved = 1, in.saved = rect(200, 200, 700, 500);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, rect(-1310, -122.5, 700, 500)) && inside(at, low_cw));
  // ... but on the main one, the kept frame is where it was; its top edge kept at another size.
  in = on(main_cb, main_cw, 700, 500);
  in.y_up = 1;
  in.has_saved = 1, in.saved = rect(200, 200, 700, 500);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_SAVED && same_rect(at, rect(200, 200, 700, 500)));
  in.want_h = 400;
  mb_place_window(&in, &at);
  CHECK(at.y + at.h == 700);
  // An anchor at the top of the main screen: cascaded down from it.
  in = on(main_cb, main_cw, 700, 500);
  in.y_up = 1;
  in.has_anchor = 1, in.anchor = rect(10, 249, 900, 700);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_ANCHOR);
  CHECK(same_rect(at, rect(42, 417, 700, 500)));
}

// In the background, asked for the pointer's screen or with a hidden anchor, the host gives no anchor: the window is
// centred on the pointer's screen whatever is kept elsewhere.
static void at_cursor(void) {
  MbPlaceRect at;
  MbPlaceIn in = on(left_b, left_w, 900, 720);
  in.has_saved = 1, in.saved = rect(100, 100, 900, 720);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, rect(-1090, 264.5, 900, 720)) && inside(at, left_w));
}

// Which window a new one opens beside: never one held out of sight, hidden or minimized (`ok` 0), none in the
// background.
static void anchors(void) {
  unsigned char ok[4] = {0, 0, 0, 0};
  // The first held (window_hold) and nothing else shown: none, so the pointer's screen.
  CHECK(mb_place_pick_anchor(1, ok, 4, 0, -1) == -1);
  CHECK(mb_place_pick_anchor(1, ok, 4, 0, 0) == -1);
  // The first held, a secondary window shown: that one, whether it is the key one or not.
  ok[2] = 1;
  CHECK(mb_place_pick_anchor(1, ok, 4, 0, 2) == 2);
  CHECK(mb_place_pick_anchor(1, ok, 4, 0, -1) == 2);
  // In place, else key, else the first.
  ok[0] = ok[1] = ok[3] = 1;
  CHECK(mb_place_pick_anchor(1, ok, 4, 3, 1) == 3);
  CHECK(mb_place_pick_anchor(1, ok, 4, -1, 1) == 1);
  CHECK(mb_place_pick_anchor(1, ok, 4, 9, -1) == 0);
  // In the background: none.
  CHECK(mb_place_pick_anchor(0, ok, 4, 3, 1) == -1);
  CHECK(mb_place_pick_anchor(1, NULL, 4, 3, 1) == -1);
}

// The window the app names (a spec's "fromWindow"): a secondary window on screen B (1) asks, the open runs later in the
// first window's frame (0 in place, on screen A): the window opens beside 1. Closed, hidden or out of range, the named
// window gives way to the rest; the pointer's screen (atCursor) and the background still come first.
static void from_window(void) {
  unsigned char ok[4] = {1, 1, 0, 0};
  // Named and shown: before the first window in place and the key one.
  CHECK(mb_place_pick_anchor_from(1, 0, 1, ok, 4, 0, 0) == 1);
  CHECK(mb_place_pick_anchor_from(1, 0, -1, ok, 4, 0, 0) == 0);
  // Beside it, on screen B (right of main), not on A.
  int at = mb_place_pick_anchor_from(1, 0, 1, ok, 4, 0, 0);
  MbPlaceRect wins[2] = {rect(200, 100, 1200, 800), rect(2200, 100, 900, 700)};
  MbPlaceIn in = on(at == 1 ? right_b : main_b, at == 1 ? right_w : main_w, 900, 700);
  in.has_anchor = 1, in.anchor = wins[at];
  MbPlaceRect got;
  CHECK(mb_place_window(&in, &got) == MB_PLACE_ANCHOR && inside(got, right_w));
  // Closed, hidden or minimized (ok 0): the one in place, then the key one, as without it.
  ok[1] = 0;
  CHECK(mb_place_pick_anchor_from(1, 0, 1, ok, 4, 0, 0) == 0);
  ok[0] = 0, ok[3] = 1;
  CHECK(mb_place_pick_anchor_from(1, 0, 1, ok, 4, 0, 3) == 3);
  // Not a window: out of range or none.
  ok[0] = ok[1] = 1;
  CHECK(mb_place_pick_anchor_from(1, 0, 4, ok, 4, 0, -1) == 0);
  CHECK(mb_place_pick_anchor_from(1, 0, 99, ok, 4, 0, -1) == 0);
  // atCursor comes first; in the background, none.
  CHECK(mb_place_pick_anchor_from(1, 1, 1, ok, 4, 0, 0) == -1);
  CHECK(mb_place_pick_anchor_from(0, 0, 1, ok, 4, 0, 0) == -1);
  CHECK(mb_place_pick_anchor_from(1, 0, 1, NULL, 4, 0, 0) == -1);
  // The JSON number: whole numbers from 0 only.
  volatile double zero = 0.0;
  CHECK(mb_place_from_wid(2.0) == 2 && mb_place_from_wid(0.0) == 0);
  CHECK(mb_place_from_wid(-1.0) == -1 && mb_place_from_wid(1.5) == -1 && mb_place_from_wid(zero / zero) == -1);
  CHECK(mb_place_from_wid(1e300) == -1);
}

// Mixed scales: which screen a kept place was on is told by its own frame, not by the new size at the target's scale.
static void mixed_scale(void) {
  MbPlaceRect at;
  // 100% left screen [0, 1920), 200% right screen [1920, 5760). Kept at 100% just left of the boundary: 800 px wide
  // from x 1500, its centre 1900 (left). The new window at 200% is 1600 px: from the same corner its centre would be
  // 2300, on the right screen.
  MbPlaceRect right = {1920, 0, 3840, 2160}, right_work = {1920, 0, 3840, 2100};
  MbPlaceIn in = on(right, right_work, 1600, 1200);
  in.has_saved = 1;
  in.saved = rect(1500, 200, 1600, 1200);
  in.saved_was = rect(1500, 200, 800, 600);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(inside(at, right_work));
  // Without the frame as it was, the new size would wrongly claim it for the right screen.
  in.saved_was = rect(0, 0, 0, 0);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_SAVED);
  // Kept on the right screen: taken there.
  in.saved = rect(3000, 300, 1600, 1200);
  in.saved_was = rect(3000, 300, 800, 600);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_SAVED && same_rect(at, rect(3000, 300, 1600, 1200)));
}

// A window's least size takes part in where it is put: at an edge, it is moved in until its minimum fits.
static void least_size(void) {
  MbPlaceRect at;
  MbPlaceIn in = on(main_b, main_w, 300, 200);
  in.least_w = 700, in.least_h = 500;
  in.has_anchor = 1, in.anchor = rect(1500, 700, 400, 300);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_ANCHOR);
  CHECK(same_rect(at, rect(1220, 540, 700, 500)) && inside(at, main_w));
}

// A large screen's size on a lesser screen: the frame (content and its decorations' margin) held to that screen's
// work area, the content what is left of it, placed inside.
static void lesser_screen(void) {
  MbPlaceRect lesser_b = {1920, 0, 1024, 768}, lesser_w = {1920, 27, 1024, 741};
  double margin_w = 46, margin_h = 46;  // a client-side shadow
  MbPlaceRect at;
  MbPlaceIn in = on(lesser_b, lesser_w, 1600 + margin_w, 900 + margin_h);
  in.has_saved = 1;
  in.saved = rect(100, 100, in.want_w, in.want_h);
  in.saved_was = rect(100, 100, 1646, 946);  // kept on the large main screen
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, lesser_w));
  CHECK(at.w - margin_w == 978 && at.h - margin_h == 695);
}

// A minimum wider than the target's work area: held to it (its frame included, at the target's scale), so the minimum
// the system enforces and the size placement holds the window to agree.
static void least_held(void) {
  // A 1600-point minimum on a 1024-pixel-wide work area at 100%, a 16-pixel frame: 1008 points.
  CHECK(mb_place_hold_least(1600, 1024, 16, 1.0) == 1008);
  // At 200% (2048 pixels across): 1016 points.
  CHECK(mb_place_hold_least(1600, 2048, 16, 2.0) == 1016);
  // One that fits stays; no room at all is 0.
  CHECK(mb_place_hold_least(400, 1024, 16, 1.0) == 400);
  CHECK(mb_place_hold_least(400, 10, 16, 1.0) == 0);
  // Held, it no longer pushes the window past the screen: the window fills the work area exactly.
  MbPlaceRect lesser_b = {1920, 0, 1024, 768}, lesser_w = {1920, 0, 1024, 728};
  MbPlaceIn in = on(lesser_b, lesser_w, 1616, 916);
  in.least_w = mb_place_hold_least(1600, lesser_w.w, 16, 1.0) + 16;
  in.least_h = mb_place_hold_least(900, lesser_w.h, 16, 1.0) + 16;
  MbPlaceRect at;
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER && same_rect(at, lesser_w));
}

// The first window, larger than the pointer's screen: its size held to that screen's work area, centred there.
static void first_window(void) {
  MbPlaceRect lesser_b = {-1024, 0, 1024, 768}, lesser_w = {-1024, 0, 1024, 740};
  MbPlaceIn in = on(lesser_b, lesser_w, 1200, 800);
  MbPlaceRect at;
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, lesser_w));
  in.want_w = 900, in.want_h = 700;
  mb_place_window(&in, &at);
  CHECK(same_rect(at, rect(-962, 20, 900, 700)));
}

// The first window on Windows with nothing kept, 1280 x 820 asked on a 1024 x 768 screen at 100% with another screen
// right beside it: its frame held to and centred in that screen's work area, never moved onto the neighbour (which a
// frame grown past the small screen would otherwise pick).
static void first_window_small(void) {
  MbPlaceRect small_b = {0, 0, 1024, 768}, small_w = {0, 0, 1024, 728};
  MbPlaceRect beside_w = {1024, 0, 1920, 1040};
  MbPlaceIn in = on(small_b, small_w, 1280 + 16, 820 + 39);  // the client area and the system's frame
  in.least_w = 400 + 16, in.least_h = 300 + 39;
  MbPlaceRect at;
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, small_w) && inside(at, small_w));
  CHECK(at.x + at.w <= beside_w.x);
  // Smaller than the screen: centred there at its own size.
  in.want_w = 800 + 16, in.want_h = 600 + 39;
  mb_place_window(&in, &at);
  CHECK(same_rect(at, rect(104, 44.5, 816, 639)) && inside(at, small_w));
}

// The room the real frame leaves: a check after mapping holds the window's minimum to it before it sizes the window.
static void client_room(void) {
  MbPlaceRect lesser = {1920, 0, 1024, 768};
  double ext[4] = {8, 8, 30, 8};  // the window manager's frame, larger than estimated (none)
  MbPlaceRect room = mb_place_client_room(lesser, ext, 0, 0);
  CHECK(same_rect(room, rect(1928, 30, 1008, 730)));
  // A minimum held to the estimate (1024) no longer fits; held to the real room it does.
  CHECK(mb_place_hold_least(1024, room.w, 0, 1.0) == 1008);
  // With a client-side shadow too; never below nothing.
  room = mb_place_client_room(lesser, ext, 46, 46);
  CHECK(room.w == 962 && room.h == 684);
  double huge[4] = {600, 600, 500, 500};
  room = mb_place_client_room(lesser, huge, 0, 0);
  CHECK(room.w == 0 && room.h == 0);
  // The window manager's minimum lowered to the size the window is made before the resize: 1024 -> 1008; one that fits
  // is left; never below nothing.
  CHECK(mb_place_least_within(1024, 1008) == 1008);
  CHECK(mb_place_least_within(400, 1008) == 400);
  CHECK(mb_place_least_within(400, -5) == 0);
}

// X11: a frame held inside the work area is moved to as the frame's top-left (NorthWestGravity, the default: never one
// edge too far right and down) with the client's size; under StaticGravity, the client's own top-left.
static void x11_move(void) {
  MbPlaceRect held = {1920, 27, 1024, 741};
  double ext[4] = {4, 4, 24, 4}, out[4];
  mb_place_x11_move(held, ext, 0, out);
  CHECK(out[0] == 1920 && out[1] == 27 && out[2] == 1016 && out[3] == 713);
  mb_place_x11_move(held, ext, 1, out);
  CHECK(out[0] == 1924 && out[1] == 51 && out[2] == 1016 && out[3] == 713);
  double none[4] = {0, 0, 0, 0};
  mb_place_x11_move(held, none, 0, out);
  CHECK(out[0] == 1920 && out[1] == 27 && out[2] == 1024 && out[3] == 741);
}

// WM_NORMAL_HINTS: written back only where they were read and carry a minimum, the minimum lowered where it is larger
// than the size the window is made; nothing else touched.
static void lower_hints(void) {
  int mw = 1600, mh = 900;
  CHECK(!mb_place_lower_min_hints(0, 1, &mw, &mh, 1016, 713) && mw == 1600 && mh == 900);  // not read
  CHECK(!mb_place_lower_min_hints(1, 0, &mw, &mh, 1016, 713) && mw == 1600 && mh == 900);  // no minimum said
  CHECK(mb_place_lower_min_hints(1, 1, &mw, &mh, 1016, 713) && mw == 1016 && mh == 713);
  mw = 400, mh = 300;
  CHECK(!mb_place_lower_min_hints(1, 1, &mw, &mh, 1016, 713) && mw == 400 && mh == 300);  // fits: left
  mw = 400, mh = 900;
  CHECK(mb_place_lower_min_hints(1, 1, &mw, &mh, 1016, 713) && mw == 400 && mh == 713);  // only the one too large
}

// The first window where its kept place is unusable (kept on Wayland, no place; or on a monitor no longer there): the
// size kept for it, held to the pointer's screen and centred there; never kept: its own size.
static void first_kept(void) {
  double w = 0, h = 0;
  mb_place_first_size(1, 1500, 950, 900, 720, &w, &h);
  CHECK(w == 1500 && h == 950);
  mb_place_first_size(0, 1500, 950, 900, 720, &w, &h);
  CHECK(w == 900 && h == 720);
  mb_place_first_size(1, 0, 0, 900, 720, &w, &h);
  CHECK(w == 900 && h == 720);
  MbPlaceRect lesser_b = {-1280, 0, 1280, 800}, lesser_w = {-1280, 0, 1280, 770};
  MbPlaceIn in = on(lesser_b, lesser_w, 1500, 950);
  MbPlaceRect at;
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER && same_rect(at, lesser_w));
  in.want_w = 1000, in.want_h = 600;
  mb_place_window(&in, &at);
  CHECK(same_rect(at, rect(-1140, 85, 1000, 600)));
}

// The first window's kept size where its kept place is unusable: held once, to the pointer's screen (1920 wide), never
// first to another (the first monitor, 1024 wide): 1500 stays 1500.
static void first_kept_once(void) {
  MbPlaceRect pointer_b = {1024, 0, 1920, 1080}, pointer_w = {1024, 0, 1920, 1040};
  double w = 0, h = 0;
  mb_place_first_size(1, 1500, 950, 1024, 700, &w, &h);
  MbPlaceIn in = on(pointer_b, pointer_w, w, h);
  MbPlaceRect at;
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
  CHECK(same_rect(at, rect(1234, 45, 1500, 950)));
}

// A role's kept place judged by its whole frame as it was (816 wide from 1516, the window manager's 8 + 8 included):
// centre 1924, the screen right of x 1920, as the live window was; by the client's 800 alone, 1916, the wrong screen.
static void kept_frame_side(void) {
  MbPlaceRect east_b = {1920, 0, 1920, 1080}, east_w = {1920, 0, 1920, 1040};
  MbPlaceRect live = {1516, 100, 816, 639};
  CHECK(mb_place_on_target(east_b, live));
  MbPlaceIn in = on(east_b, east_w, 816, 639);
  in.has_saved = 1, in.saved = rect(1516, 100, 816, 639), in.saved_was = live;
  MbPlaceRect at;
  CHECK(mb_place_window(&in, &at) == MB_PLACE_SAVED);
  in.saved_was = rect(1516, 100, 800, 623);
  CHECK(mb_place_window(&in, &at) == MB_PLACE_CENTER);
}

int main(void) {
  single_screen();
  side_screens();
  saved_role();
  same_role();
  anchor_steps();
  cocoa();
  at_cursor();
  anchors();
  from_window();
  mixed_scale();
  least_size();
  lesser_screen();
  least_held();
  first_window();
  first_window_small();
  client_room();
  x11_move();
  lower_hints();
  first_kept();
  first_kept_once();
  kept_frame_side();
  if (fails) {
    fprintf(stderr, "window_place_test: %d failed\n", fails);
    return 1;
  }
  puts("window_place_test: ok");
  return 0;
}
