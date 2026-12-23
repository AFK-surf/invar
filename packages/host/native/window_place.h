// Where a secondary window opens when the app gives no coordinates: pure geometry shared by the macOS, Windows and
// Linux hosts (and their tests). Every rectangle is in one screen space of the caller's: top-left (y down) by default,
// Cocoa's bottom-left (y up) with `y_up`, which only turns the cascade's "down" around.
//
// The target screen is the caller's to pick (the screen of the window the app acts from, else the pointer's; or,
// when a secondary window explicitly opts in via restoreScreen, an online screen matching its saved frame), and
// nothing of another screen leaks in: a window of the same role cascades from only where it is on the target, a kept
// place is taken again only where its centre is on the target (or where restoreScreen matched it via saved_matched;
// else only its size is), and whatever is chosen is held inside the target's work area, never slid onto a neighbour.
#ifndef MB_WINDOW_PLACE_H
#define MB_WINDOW_PLACE_H

typedef struct {
  double x, y, w, h;
} MbPlaceRect;

// What `mb_place_window` chose.
enum {
  MB_PLACE_SAME = 1,    // cascaded from a live window of the same role on the target
  MB_PLACE_SAVED = 2,   // the kept place, its centre on the target (or matched via saved_matched)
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
  int saved_matched;   // non-zero when the caller already matched `saved_was` to `bounds` via mb_place_pick_saved_screen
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

static inline int mb_place_finite(double v) { return (v - v) == 0.0; }

static inline int mb_place_rect_ok_finite(MbPlaceRect r) {
  return mb_place_finite(r.x) && mb_place_finite(r.y) && mb_place_finite(r.w) && mb_place_finite(r.h) &&
         r.w > 0.0 && r.h > 0.0 && mb_place_finite(r.x + r.w) && mb_place_finite(r.y + r.h);
}

static inline int mb_place_rect_ok(MbPlaceRect r) { return mb_place_rect_ok_finite(r); }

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
  } else if (in->has_saved && mb_place_rect_ok(in->saved) &&
             (in->saved_matched ||
              mb_place_on_target(in->bounds, mb_place_rect_ok(in->saved_was) ? in->saved_was : in->saved))) {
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

// Which online screen a saved window frame belongs to: first any valid screen containing the frame's centre (Pass 1),
// else the screen whose work area (falling back to bounds if invalid) has the largest overlap meeting the reachability
// threshold min(120, saved.w/2) x min(80, saved.h/2) (Pass 2), else -1 (no matching online screen).
static inline int mb_place_pick_saved_screen(MbPlaceRect saved, const MbPlaceRect *bounds, const MbPlaceRect *works,
                                             int n) {
  if (n <= 0 || !bounds || !mb_place_rect_ok_finite(saved)) return -1;
  for (int i = 0; i < n; i++) {
    if (mb_place_rect_ok_finite(bounds[i]) && mb_place_on_target(bounds[i], saved)) return i;
  }
  double min_ow = 120.0 < saved.w * 0.5 ? 120.0 : saved.w * 0.5;
  double min_oh = 80.0 < saved.h * 0.5 ? 80.0 : saved.h * 0.5;
  int best = -1;
  double best_ow = 0.0;
  double best_oh = 0.0;
  for (int i = 0; i < n; i++) {
    if (!mb_place_rect_ok_finite(bounds[i])) continue;
    MbPlaceRect work = (works && mb_place_rect_ok_finite(works[i])) ? works[i] : bounds[i];
    double x0 = saved.x > work.x ? saved.x : work.x;
    double y0 = saved.y > work.y ? saved.y : work.y;
    double sx1 = saved.x + saved.w;
    double sy1 = saved.y + saved.h;
    double wx1 = work.x + work.w;
    double wy1 = work.y + work.h;
    double x1 = sx1 < wx1 ? sx1 : wx1;
    double y1 = sy1 < wy1 ? sy1 : wy1;
    double ow = x1 - x0;
    double oh = y1 - y0;
    if (ow > 0.0 && oh > 0.0 && ow >= min_ow && oh >= min_oh) {
      int better = (best < 0);
      if (!better) {
        // Scale width and height separately by each axis maximum so both products stay in (0, 1] without +Inf overflow.
        double sw = ow > best_ow ? ow : best_ow;
        double sh = oh > best_oh ? oh : best_oh;
        better = ((ow / sw) * (oh / sh) > (best_ow / sw) * (best_oh / sh));
      }
      if (better) {
        best = i;
        best_ow = ow;
        best_oh = oh;
      }
    }
  }
  return best;
}

// Target screen index for a secondary window when no explicit x/y are given. When restore_screen is requested for an
// ordinary window without a live sibling of the same role and without at_cursor, matches saved_was against online
// screens via mb_place_pick_saved_screen (including Pass-2 overlap) and sets *out_saved_matched = 1 on hit.
static inline int mb_place_pick_secondary_screen(int at_cursor, int restore_screen, int has_same, int has_saved,
                                                 MbPlaceRect saved_was, const MbPlaceRect *bounds,
                                                 const MbPlaceRect *works, int n, int default_idx,
                                                 int *out_saved_matched) {
  if (out_saved_matched) *out_saved_matched = 0;
  if (!at_cursor && restore_screen && !has_same && has_saved && bounds && n > 0) {
    int idx = mb_place_pick_saved_screen(saved_was, bounds, works, n);
    if (idx >= 0 && idx < n) {
      if (out_saved_matched) *out_saved_matched = 1;
      return idx;
    }
  }
  return default_idx;
}

// Restores the primary window across multiple screens without mapping an off-focus display's frame onto the fallback
// screen. Returns:
//   2: zoomed frame matched online screen (*out_screen = idx), filling its work area;
//   1: normal frame matched online screen (*out_screen = idx), held inside its work area;
//   3: normal frame's screen is disconnected (*out_screen = -1), centred on fallback with saved size;
//   0: no valid saved record (*out_screen = -1), centred on fallback with default size.
static inline int mb_place_restore_primary(int has_normal, MbPlaceRect saved_normal, int has_zoomed,
                                           MbPlaceRect saved_zoomed, const MbPlaceRect *bounds,
                                           const MbPlaceRect *works, int n, MbPlaceRect fb_bounds, MbPlaceRect fb_work,
                                           double default_w, double default_h, double least_w, double least_h,
                                           MbPlaceRect *out, int *out_screen) {
  if (!out) {
    if (out_screen) *out_screen = -1;
    return 0;
  }
  double lw = (mb_place_finite(least_w) && least_w > 0.0) ? least_w : 0.0;
  double lh = (mb_place_finite(least_h) && least_h > 0.0) ? least_h : 0.0;
  double dw = (mb_place_finite(default_w) && default_w > 0.0) ? default_w : 0.0;
  double dh = (mb_place_finite(default_h) && default_h > 0.0) ? default_h : 0.0;

  MbPlaceRect zero;
  zero.x = 0.0;
  zero.y = 0.0;
  zero.w = 0.0;
  zero.h = 0.0;

  if (has_zoomed) {
    int idx = mb_place_pick_saved_screen(saved_zoomed, bounds, works, n);
    if (idx >= 0) {
      MbPlaceRect work = (works && mb_place_rect_ok_finite(works[idx])) ? works[idx] : bounds[idx];
      *out = mb_place_hold(work, work, lw, lh);
      if (!mb_place_rect_ok_finite(*out)) {
        *out = zero;
        if (out_screen) *out_screen = -1;
        return 0;
      }
      if (out_screen) *out_screen = idx;
      return 2;
    }
  }

  int valid_normal = has_normal && mb_place_rect_ok_finite(saved_normal);
  if (valid_normal) {
    int idx = mb_place_pick_saved_screen(saved_normal, bounds, works, n);
    if (idx >= 0) {
      MbPlaceRect work = (works && mb_place_rect_ok_finite(works[idx])) ? works[idx] : bounds[idx];
      *out = mb_place_hold(saved_normal, work, lw, lh);
      if (!mb_place_rect_ok_finite(*out)) {
        *out = zero;
        if (out_screen) *out_screen = -1;
        return 0;
      }
      if (out_screen) *out_screen = idx;
      return 1;
    }
  }

  int fb_work_ok = mb_place_rect_ok_finite(fb_work);
  int fb_bounds_ok = mb_place_rect_ok_finite(fb_bounds);
  if (!fb_work_ok && !fb_bounds_ok) {
    *out = zero;
    if (out_screen) *out_screen = -1;
    return 0;
  }

  MbPlaceIn in;
  in.bounds = fb_bounds_ok ? fb_bounds : fb_work;
  in.work = fb_work_ok ? fb_work : fb_bounds;
  in.want_w = 0.0;
  in.want_h = 0.0;
  in.least_w = lw;
  in.least_h = lh;
  in.has_same = 0;
  in.same = zero;
  in.has_saved = 0;
  in.saved = zero;
  in.saved_was = zero;
  in.saved_matched = 0;
  in.has_anchor = 0;
  in.anchor = zero;
  in.same_step = 0.0;
  in.anchor_step = 0.0;
  in.y_up = 1;
  if (valid_normal) {
    mb_place_first_size(1, saved_normal.w, saved_normal.h, dw, dh, &in.want_w, &in.want_h);
    mb_place_window(&in, out);
    if (!mb_place_rect_ok_finite(*out)) {
      *out = zero;
      if (out_screen) *out_screen = -1;
      return 0;
    }
    if (out_screen) *out_screen = -1;
    return 3;
  }
  in.want_w = dw;
  in.want_h = dh;
  mb_place_window(&in, out);
  if (!mb_place_rect_ok_finite(*out)) {
    *out = zero;
    if (out_screen) *out_screen = -1;
    return 0;
  }
  if (out_screen) *out_screen = -1;
  return 0;
}

#endif
