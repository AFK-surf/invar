// Where a secondary window opens when the app gives no coordinates: pure geometry shared by the macOS, Windows and
// Linux hosts (and their tests). Every rectangle is in one screen space of the caller's: top-left (y down) by default,
// Cocoa's bottom-left (y up) with `y_up`, which only turns the cascade's "down" around.
//
// The target screen is the caller's to pick (the screen of the window the app acts from, else the pointer's), and
// nothing of another screen leaks in: a window of the same role cascades from only where it is on the target, a kept
// place is taken again only where its centre is on the target (else only its size is), and whatever is chosen is held
// inside the target's work area, never slid onto a neighbour.
#ifndef MB_WINDOW_PLACE_H
#define MB_WINDOW_PLACE_H

typedef struct {
  double x, y, w, h;
} MbPlaceRect;

// What `mb_place_window` chose.
enum {
  MB_PLACE_SAME = 1,    // cascaded from a live window of the same role on the target
  MB_PLACE_SAVED = 2,   // the kept place, its centre on the target
  MB_PLACE_ANCHOR = 3,  // cascaded from the window the app acts from, on the target
  MB_PLACE_CENTER = 4   // centred in the target's work area
};

typedef struct {
  MbPlaceRect bounds;  // the target screen, whole
  MbPlaceRect work;    // its work area (visibleFrame, rcWork, the X11 workarea)
  double want_w, want_h;   // the size chosen (mb_place_pick_size), before it is held to the work area
  double least_w, least_h; // the window's minimum, itself never more than the work area
  int has_same;
  MbPlaceRect same;    // a live window of the same role, on the target
  int has_saved;
  MbPlaceRect saved;   // the role's kept place: its top-left where it was, its size the one it opens at
  MbPlaceRect saved_was; // that kept frame as it was (its own size: on a screen of another scale, its own); empty: `saved`
  int has_anchor;
  MbPlaceRect anchor;  // the visible window the app acts from, on the target
  double same_step;    // the cascade from `same` (28 points)
  double anchor_step;  // the cascade from `anchor` (32 points a window, mb_place_anchor_step)
  int y_up;            // Cocoa's coordinates: "down" is a smaller y
} MbPlaceIn;

static inline double mb_place_clampd(double v, double lo, double hi) {
  if (hi < lo) hi = lo;
  return v < lo ? lo : (v > hi ? hi : v);
}

static inline int mb_place_rect_ok(MbPlaceRect r) {
  return r.w > 0 && r.h > 0 && r.x == r.x && r.y == r.y && r.w == r.w && r.h == r.h;
}

// Whether `p` lies in `r`: left and top edges in, right and bottom out.
static inline int mb_place_contains(MbPlaceRect r, double px, double py) {
  return px >= r.x && px < r.x + r.w && py >= r.y && py < r.y + r.h;
}

// Whether a kept frame's centre is on the target screen (so its place may be taken again there).
static inline int mb_place_on_target(MbPlaceRect bounds, MbPlaceRect r) {
  return mb_place_rect_ok(bounds) && mb_place_rect_ok(r) && mb_place_contains(bounds, r.x + r.w / 2, r.y + r.h / 2);
}

// The size a window of a role opens at: a live one's of the same role (wherever it is), else the role's kept size,
// else what was asked. Returns 1, 2 or 3 for which.
static inline int mb_place_pick_size(int has_same, double same_w, double same_h, int has_saved, double saved_w,
                                     double saved_h, double asked_w, double asked_h, double *out_w, double *out_h) {
  if (has_same && same_w > 0 && same_h > 0) {
    *out_w = same_w, *out_h = same_h;
    return 1;
  }
  if (has_saved && saved_w > 0 && saved_h > 0) {
    *out_w = saved_w, *out_h = saved_h;
    return 2;
  }
  *out_w = asked_w, *out_h = asked_h;
  return 3;
}

// The window a new one opens beside, of `n` (0 the first): the one in place, else the key (active, foreground) one,
// else the first, else the first other; each only where `ok[k]` (shown: not hidden, held out of sight, minimized or
// closing). -1 for none, and none while the app is not in front (`front` 0): the window then opens on the pointer's
// screen.
static inline int mb_place_pick_anchor(int front, const unsigned char *ok, int n, int in_place, int key) {
  if (!front || !ok) return -1;
  int order[3];
  order[0] = in_place, order[1] = key, order[2] = 0;
  for (int i = 0; i < 3; i++)
    if (order[i] >= 0 && order[i] < n && ok[order[i]]) return order[i];
  for (int k = 1; k < n; k++)
    if (ok[k]) return k;
  return -1;
}

// A spec's "fromWindow" number as a window id: a whole number from 0, else -1 (none: NaN, negative, fractional).
static inline int mb_place_from_wid(double v) {
  return v >= 0 && v < 1e9 && (double)(int)v == v ? (int)v : -1;
}

// The same, where the app names the window it acts from (a spec's "fromWindow": `from`, -1 for none): that one, where it
// is one of the `n` and shown, before the one in place (a deferred open runs in the first window's frame, not the one
// it was asked from), else as mb_place_pick_anchor. None where the window is to open at the pointer (`at_cursor`).
static inline int mb_place_pick_anchor_from(int front, int at_cursor, int from, const unsigned char *ok, int n,
                                            int in_place, int key) {
  if (at_cursor) return -1;
  int acts = ok && from >= 0 && from < n && ok[from] ? from : in_place;
  return mb_place_pick_anchor(front, ok, n, acts, key);
}

// A window's least client size (points) held so that, with its frame (`frame_px` pixels) at `scale`, it fits a work
// area `work_px` pixels across: the minimum the system enforces (WM_GETMINMAXINFO, GTK's size request) and the one
// placement holds the window to are then the same, never one wider than the screen.
static inline double mb_place_hold_least(double least, double work_px, double frame_px, double scale) {
  double room = (work_px - frame_px) / (scale > 0 ? scale : 1.0);
  if (room < 0) room = 0;
  return least < room ? least : room;
}

// The room a window's own size has inside `work` once its frame is taken off: the window manager's (`ext`: left, right,
// top, bottom) and its own around its default size (`margin_*`, a client-side shadow).
static inline MbPlaceRect mb_place_client_room(MbPlaceRect work, const double ext[4], double margin_w, double margin_h) {
  MbPlaceRect r = work;
  r.x += ext[0], r.y += ext[2];
  r.w = mb_place_clampd(work.w - ext[0] - ext[1] - margin_w, 0, work.w);
  r.h = mb_place_clampd(work.h - ext[2] - ext[3] - margin_h, 0, work.h);
  return r;
}

// A least size (pixels) lowered to the size a window is being made: what a window manager is told before the resize,
// so it never refuses it on a minimum the toolkit has yet to lower.
static inline int mb_place_least_within(int least, int size) { return least > size ? (size > 0 ? size : 0) : least; }

// An X11 move and resize for a frame `held` (the window manager's frame included; `ext`: its left, right, top and bottom
// edges): the size asked is the client's, the position the frame's top-left under the default NorthWestGravity (the
// reference point is the frame's corner, as a kept place is moved to), the client's own top-left only under
// StaticGravity. `out`: x, y, w, h.
static inline void mb_place_x11_move(MbPlaceRect held, const double ext[4], int static_gravity, double out[4]) {
  out[0] = held.x + (static_gravity ? ext[0] : 0);
  out[1] = held.y + (static_gravity ? ext[2] : 0);
  out[2] = held.w - ext[0] - ext[1];
  out[3] = held.h - ext[2] - ext[3];
  if (out[2] < 1) out[2] = 1;
  if (out[3] < 1) out[3] = 1;
}

// The window manager's least size (WM_NORMAL_HINTS) lowered to the size a window is being made (`size_w` x `size_h`
// pixels), only where they were read (`got`) and say one (`has_min`): whether to write them back, every other hint
// left as it was.
static inline int mb_place_lower_min_hints(int got, int has_min, int *min_w, int *min_h, int size_w, int size_h) {
  if (!got || !has_min) return 0;
  int lw = mb_place_least_within(*min_w, size_w), lh = mb_place_least_within(*min_h, size_h);
  if (lw == *min_w && lh == *min_h) return 0;
  *min_w = lw, *min_h = lh;
  return 1;
}

// The size the first window opens at on the target screen: the one kept for it (`kept`, its place unusable: never
// kept, or on a screen no longer there), else the one it is made at; the target then holds it (mb_place_window).
static inline void mb_place_first_size(int kept, double kept_w, double kept_h, double made_w, double made_h,
                                       double *out_w, double *out_h) {
  int use = kept && kept_w > 0 && kept_h > 0;
  *out_w = use ? kept_w : made_w;
  *out_h = use ? kept_h : made_h;
}

// The anchor cascade's step for the `wid`th window: 32 points a window, a bounded number of times over, so a run
// with many windows comes back up instead of marching off its screen.
static inline double mb_place_anchor_step(int wid, double scale) {
  int k = wid < 1 ? 1 : ((wid - 1) % 8) + 1;
  return 32.0 * k * (scale > 0 ? scale : 1.0);
}

// The frame `r` held inside `work`: no larger than it, no smaller than the minimum (itself held to it), and moved,
// never resized further, until it lies wholly inside.
static inline MbPlaceRect mb_place_hold(MbPlaceRect r, MbPlaceRect work, double least_w, double least_h) {
  double lw = mb_place_clampd(least_w, 0, work.w), lh = mb_place_clampd(least_h, 0, work.h);
  r.w = mb_place_clampd(r.w, lw, work.w);
  r.h = mb_place_clampd(r.h, lh, work.h);
  r.x = mb_place_clampd(r.x, work.x, work.x + work.w - r.w);
  r.y = mb_place_clampd(r.y, work.y, work.y + work.h - r.h);
  return r;
}

// Below and to the right of `from` by `step`, `size` keeping its top-left corner's place.
static inline MbPlaceRect mb_place_cascade(MbPlaceRect from, double w, double h, double step, int y_up) {
  MbPlaceRect r;
  r.w = w, r.h = h;
  r.x = from.x + step;
  // (top-left: the top edge `y`, moved down; Cocoa: the top edge `y + h`, moved down)
  r.y = y_up ? from.y + from.h - step - h : from.y + step;
  return r;
}

static inline int mb_place_window(const MbPlaceIn *in, MbPlaceRect *out) {
  MbPlaceRect work = mb_place_rect_ok(in->work) ? in->work : in->bounds;
  double w = in->want_w > 0 ? in->want_w : work.w, h = in->want_h > 0 ? in->want_h : work.h;
  MbPlaceRect r;
  int how;
  if (in->has_same && mb_place_rect_ok(in->same)) {
    r = mb_place_cascade(in->same, w, h, in->same_step, in->y_up);
    how = MB_PLACE_SAME;
  } else if (in->has_saved &&
             mb_place_on_target(in->bounds, mb_place_rect_ok(in->saved_was) ? in->saved_was : in->saved)) {
    r = in->saved;
    r.w = w, r.h = h;
    // (a different size than the kept one's keeps its top edge where it was)
    if (in->y_up) r.y = in->saved.y + in->saved.h - h;
    how = MB_PLACE_SAVED;
  } else if (in->has_anchor && mb_place_rect_ok(in->anchor)) {
    r = mb_place_cascade(in->anchor, w, h, in->anchor_step, in->y_up);
    how = MB_PLACE_ANCHOR;
  } else {
    r.w = w, r.h = h;
    r.x = work.x + (work.w - w) / 2;
    r.y = work.y + (work.h - h) / 2;
    how = MB_PLACE_CENTER;
  }
  r = mb_place_hold(r, work, in->least_w, in->least_h);
  if (how == MB_PLACE_CENTER) {
    // (centred again at the size it was held to)
    r.x = work.x + (work.w - r.w) / 2;
    r.y = work.y + (work.h - r.h) / 2;
  }
  *out = r;
  return how;
}

#endif
