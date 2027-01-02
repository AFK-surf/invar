// An instance drawn in strips (scissor rectangles) that leave out where what it writes changes nothing: a shadow's
// inside where it is only outside its box (kind 2, 12 > 0: zero there), a ground's inside where it has only its border
// (kind 0, no colour: zero between its edges), and a shadow's inside where the box it is under, the instance right
// after it, writes over it whole (kind 0, opaque, the same clip: what the shadow wrote there is gone; less its border
// where that is not opaque). Cut around one rectangle, a ring with large corners keeps most of what it shades for
// nothing; so it is cut into bands of rows, each drawing only the columns outside where its inside certainly is
// (MyGo's gpu/bands.go): what is shaded grows with the ring's length, not its area. The bands across its corners are
// as many as pay for their draw calls (MB_BAND_COST). A large ground of one colour is drawn in nine pieces, the cross between its corners by a flat
// pipeline (mb_pieces). The same quad drawn, only cut by the scissor: each pixel drawn is the pixel drawn whole, to the
// byte (scripts/render_dl.sh render_strips: INVAR_STRIPS=0 draws every instance whole). The web's renderer
// (web/host.js) draws every instance whole.
//
// An inside's corners: a corner of radius r as smooth as its box has room for (corner.sl mb_sd_box), wholly smooth
// (room 1.25 r or more), lies outside the circle of its R (1.25 r) about the same centre (a superellipse holds its
// circle), so the circle's rounded rect is inside the shape; one less smooth eases into its edges (a capsule's end,
// mb_capsule_tail) up to 1.4 room along the long side when long_half >= 1.4 room (the orthogonal tail is then 0), so
// its straight middle alone is cut (zero-radius rect in mb_inside, 1.4 room reach in mb_pieces).

#include <math.h>
#include "invar_env.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// what a draw call of its own costs, in pixels shaded (MyGo's bandCost)
#define MB_BAND_COST 4096
// what a piece drawn of its own costs, in pixels the flat pipeline draws instead of the shader (MyGo's pieceCost)
#define MB_PIECE_COST 16384
// how far in, in pixels, past the half a pixel that its edge's cover reaches, a pixel is taken to be inside
#define MB_BAND_MARGIN 2.0f
// the fewest rows a band across corners has
#define MB_BAND_ROWS 8
// the most strips: two a band, the bands across the corners 32 at the top and at the foot, and three more
#define MB_STRIPS 140
// the numbers of an instance (packages/ui/src/scene.pion)
#define MB_BAND_INST 64

// a strip, in pixels from the target's top left; `flat`: drawn by the flat pipeline (its colour, nothing worked out)
typedef struct {
  int x0, y0, x1, y1, flat;
} MBStrip;

static inline MBStrip mb_strip(int x0, int y0, int x1, int y1) {
  MBStrip s = {x0, y0, x1, y1, 0};
  return s;
}

// A rounded rect in pixels: x0 y0 x1 y1, its corners' circles' radii (top left, top right, bottom right, bottom left).
typedef struct {
  float x0, y0, x1, y1, r[4];
} MBRound;

// The columns `s`, shrunk by t, covers at row y: 0 none.
static int mb_round_span(const MBRound *s, float y, float t, float *l, float *r) {
  float x0 = s->x0 + t, y0 = s->y0 + t, x1 = s->x1 - t, y1 = s->y1 - t;
  if (y < y0 || y > y1 || x1 <= x0) return 0;
  int top = y < (s->y0 + s->y1) * 0.5f;
  float left = top ? s->r[0] : s->r[3], right = top ? s->r[1] : s->r[2];
  float dy = top ? y - y0 : y1 - y;
  float in[2];
  float radii[2] = {left, right};
  for (int k = 0; k < 2; k++) {
    float rho = radii[k] - t;
    if (rho < 0) rho = 0;
    in[k] = 0;
    if (dy < rho) {
      float d = rho - dy;
      in[k] = rho - sqrtf(fmaxf(rho * rho - d * d, 0));
    }
  }
  *l = x0 + in[0];
  *r = x1 - in[1];
  return *l < *r;
}

// The columns `s`, shrunk by t, covers at every row from y0 to y1 (as it is convex: those it covers at both).
static int mb_round_narrowest(const MBRound *s, float y0, float y1, float t, float *l, float *r) {
  float l0, r0, l1, r1;
  int a = mb_round_span(s, y0, t, &l0, &r0), b = mb_round_span(s, y1, t, &l1, &r1);
  *l = fmaxf(l0, l1);
  *r = fminf(r0, r1);
  return a && b && *l < *r;
}

static long mb_strip_area(MBStrip s) {
  return s.x1 > s.x0 && s.y1 > s.y0 ? (long)(s.x1 - s.x0) * (s.y1 - s.y0) : 0;
}

static MBStrip mb_strip_meet(MBStrip a, MBStrip b) {
  MBStrip m = {a.x0 > b.x0 ? a.x0 : b.x0, a.y0 > b.y0 ? a.y0 : b.y0, a.x1 < b.x1 ? a.x1 : b.x1, a.y1 < b.y1 ? a.y1 : b.y1,
               0};
  return m;
}

// Whether a pixel coordinate is finite and small enough that float32 ULP <= 0.0625 px (<< MB_BAND_MARGIN)
// and float-to-int conversions cannot overflow.
static inline int mb_finite_px(float v) {
  return isfinite(v) && fabsf(v) <= 1.0e6f;
}

static inline int mb_valid_scale(float s) {
  return isfinite(s) && s >= 1.0e-3f && s <= 1.0e4f;
}

// Clamp a pixel coordinate symmetrically before float-to-int conversion to prevent C11 6.3.1.4 UB.
static inline float mb_clamp_px_f(float v) {
  return isfinite(v) ? fminf(fmaxf(v, -1.0e8f), 1.0e8f) : 0.0f;
}

// The inside of the box of instance `a` (its rect moved up by `up`, shrunk by `in`), in pixels: its corners as
// corner.sl's mb_sd_box draws them (36-39), each wholly smooth, circular, or square; for a capsule or quasi-capsule
// (0 <= s < 1) with long_half >= 1.4 * room, returns only its straight middle (zero radii) inset past each corner's
// reach; 0 where no safe inside exists (e.g. a pure circle or short capsule with long_half < 1.4 * room).
static int mb_inside(const float *a, float up, float in, float scale, MBRound *o) {
  if (!mb_valid_scale(scale) || !isfinite(up) || !isfinite(in)) return 0;
  if (!isfinite(a[0]) || !isfinite(a[1]) || !isfinite(a[2]) || !isfinite(a[3])) return 0;
  for (int i = 0; i < 4; i++) {
    if (!isfinite(a[36 + i])) return 0;
  }
  float bx0 = a[0] * scale, bx1 = (a[0] + a[2]) * scale;
  float by0 = (a[1] - up) * scale, by1 = (a[1] - up + a[3]) * scale;
  if (!mb_finite_px(bx0) || !mb_finite_px(bx1) || !mb_finite_px(by0) || !mb_finite_px(by1)) return 0;
  float hw = a[2] * 0.5f, hh = a[3] * 0.5f;
  float room = fminf(hw, hh);
  if (room <= in) return 0;
  int has_capsule = 0;
  float reach[4];
  for (int i = 0; i < 4; i++) {
    float raw = a[36 + i];
    if (raw < 0.0f) {
      float rr = fminf(-raw, room);
      o->r[i] = rr * scale;
      reach[i] = rr;
      continue;
    }
    float rr = fminf(raw, room);
    if (rr <= 0.0f) {
      o->r[i] = 0.0f;
      reach[i] = 0.0f;
      continue;
    }
    // (corner.sl mb_smoothness: wholly smooth, R a quarter longer)
    if (room - rr < 0.25f * rr) {
      // (corner.sl mb_sd_corner: rr_eff = min(rr * (1 + 0.25 * s), room) = room, tail ends at 1.4 * room along the
      // long edge; requiring long_half >= 1.4 * room also forces mb_smoothness(room, long_half) == 1 so the
      // orthogonal mb_capsule_tail is identically 0)
      float long_half = fmaxf(hw, hh);
      if (hw == hh || long_half < 1.4f * room) return 0;
      has_capsule = 1;
      o->r[i] = 0.0f;
      reach[i] = 1.4f * room;
      continue;
    }
    float R = fminf(rr * 1.25f, room);
    o->r[i] = R * scale;
    reach[i] = R;
  }
  float t = in * scale;
  if (has_capsule) {
    o->r[0] = o->r[1] = o->r[2] = o->r[3] = 0.0f;
    if (hw > hh) {
      float left_in = fmaxf(reach[0], reach[3]) * scale;
      float right_in = fmaxf(reach[1], reach[2]) * scale;
      o->x0 = bx0 + fmaxf(left_in, t);
      o->x1 = bx1 - fmaxf(right_in, t);
      o->y0 = by0 + t;
      o->y1 = by1 - t;
    } else {
      float top_in = fmaxf(reach[0], reach[1]) * scale;
      float bot_in = fmaxf(reach[2], reach[3]) * scale;
      o->x0 = bx0 + t;
      o->x1 = bx1 - t;
      o->y0 = by0 + fmaxf(top_in, t);
      o->y1 = by1 - fmaxf(bot_in, t);
    }
    return o->x0 < o->x1 && o->y0 < o->y1;
  }
  o->x0 = bx0;
  o->y0 = by0;
  o->x1 = bx1;
  o->y1 = by1;
  // shrunk by `in` (points): its corners' circles too
  o->x0 += t; o->y0 += t; o->x1 -= t; o->y1 -= t;
  for (int i = 0; i < 4; i++) o->r[i] = fmaxf(o->r[i] - t, 0);
  return o->x0 < o->x1 && o->y0 < o->y1;
}

// Whether instances a and b are cut alike: the same square cut, rounded shapes, fades and turn (16-19, 24-35, 40-63).
static int mb_cut_alike(const float *a, const float *b) {
  for (int k = 16; k < MB_BAND_INST; k++) {
    if (k >= 20 && k < 24) continue;
    if (k >= 36 && k < 40) continue;
    if (a[k] != b[k]) return 0;
  }
  return 1;
}

// Whether kind-0 instance `a` is a speech-bubble shape with a corner tail (slots 21-23: 0, 0, -1 or -2).
static inline int mb_is_tail_bubble(const float *a) {
  return a[23] < -0.5f && a[23] > -2.5f && a[21] == 0.0f && a[22] == 0.0f;
}

static inline int mb_is_popover_arrow(const float *a) {
  return a[23] <= -2.5f && a[21] == 0.0f && a[22] == 0.0f;
}

// The quad of instance `a` as the vertex shader grows it (src/host: `grow`), in whole pixels, cut to `to` and to its
// clip's rect (where it is not turned).
static MBStrip mb_whole(const float *a, int kind, float scale, MBStrip to) {
  float grow = kind == 2 ? (a[7] * 3.0f + (a[20] <= -2.5f ? 14.0f : 2.0f))
             : (kind == 0 && mb_is_popover_arrow(a)) ? 14.0f
             : (kind == 0 && mb_is_tail_bubble(a)) ? 9.0f : 1.0f;
  MBStrip whole = mb_strip((int)floorf(mb_clamp_px_f((a[0] - grow) * scale)),
                           (int)floorf(mb_clamp_px_f((a[1] - grow) * scale)),
                           (int)ceilf(mb_clamp_px_f((a[0] + a[2] + grow) * scale)),
                           (int)ceilf(mb_clamp_px_f((a[1] + a[3] + grow) * scale)));
  if (a[35] < 0.5f) {
    // (its square cut, hard; the rect of its rounded shape, a pixel round it for its covered edge)
    MBStrip clip = mb_strip((int)floorf(mb_clamp_px_f(a[16] * scale)),
                            (int)floorf(mb_clamp_px_f(a[17] * scale)),
                            (int)ceilf(mb_clamp_px_f(a[18] * scale)),
                            (int)ceilf(mb_clamp_px_f(a[19] * scale)));
    whole = mb_strip_meet(whole, clip);
    if (a[24] > 0.0f || a[25] > 0.0f || a[26] > 0.0f || a[27] > 0.0f) {
      MBStrip rclip = mb_strip((int)floorf(mb_clamp_px_f(a[60] * scale)) - 1,
                               (int)floorf(mb_clamp_px_f(a[61] * scale)) - 1,
                               (int)ceilf(mb_clamp_px_f(a[62] * scale)) + 1,
                               (int)ceilf(mb_clamp_px_f(a[63] * scale)) + 1);
      whole = mb_strip_meet(whole, rclip);
    }
  }
  return mb_strip_meet(whole, to);
}

// A ground of one colour (kind 0, no notch, with or without a border or bubble tail) in up to eleven pieces: where it
// is certainly covered whole and none of its corners', border's, tail's or rounded clips' curves reaches (its cover 1
// and inner 1: the rows between the corners, the columns between them, within its edges/border and clips by
// MB_BAND_MARGIN), what the shader writes is its fill colour alone, (col.rgb, 1) col.a (both regular borders and
// negative-alpha cutout borders evaluate to `fill` when a == 1, inner == 1, cover == 1): that cross drawn flat (the
// flat pipeline: the same colour, nothing worked out), the outer pieces round it as before (MyGo's gpu/corners.go).
// Into `out` as mb_bands.
static int mb_pieces(const float *a, float scale, MBStrip to, MBStrip out[MB_STRIPS]) {
  if (!mb_valid_scale(scale)) return -1;
  if (!isfinite(a[0]) || !isfinite(a[1]) || !isfinite(a[2]) || !isfinite(a[3]) ||
      !isfinite(a[4]) || !isfinite(a[6])) return -1;
  if (!isfinite(a[16]) || !isfinite(a[17]) || !isfinite(a[18]) || !isfinite(a[19])) return -1;
  for (int k = 0; k < 4; k++) {
    if (!isfinite(a[36 + k]) || !isfinite(a[24 + k]) || !isfinite(a[28 + k]) ||
        !isfinite(a[44 + k]) || !isfinite(a[48 + k])) return -1;
  }
  float x0 = a[0] * scale, y0 = a[1] * scale, x1 = (a[0] + a[2]) * scale, y1 = (a[1] + a[3]) * scale;
  if (!mb_finite_px(x0) || !mb_finite_px(y0) || !mb_finite_px(x1) || !mb_finite_px(y1)) return -1;
  // Reject negative outer clip radii (clip_out rounded exclusion), fades, and external clip from rotated ancestor (slot 35).
  if (a[44] < 0.0f || a[45] < 0.0f || a[46] < 0.0f || a[47] < 0.0f) return -1;
  if (a[53] != 0 || a[55] != 0 || a[57] != 0 || a[59] != 0 || a[35] > 0.5f) return -1;
  int has_rc = (a[24] > 0.0f || a[25] > 0.0f || a[26] > 0.0f || a[27] > 0.0f);
  int has_orc = (a[44] > 0.0f || a[45] > 0.0f || a[46] > 0.0f || a[47] > 0.0f);
  if (has_rc) {
    for (int k = 0; k < 4; k++)
      if (!isfinite(a[60 + k]) || !mb_finite_px(a[60 + k] * scale)) return -1;
  }
  if (has_orc) {
    for (int k = 0; k < 4; k++)
      if (!isfinite(a[40 + k]) || !mb_finite_px(a[40 + k] * scale)) return -1;
  }
  int tail = mb_is_tail_bubble(a);
  // sd_bubble_shape places the tail at bottom-right (corner 2) for pad_w == -1, bottom-left (corner 3) for pad_w == -2.
  int tail_c = tail ? (a[23] > -1.5f ? 2 : 3) : -1;
  float bw = a[6] > 0.0f ? a[6] : 0.0f;
  const float m = MB_BAND_MARGIN;
  MBStrip whole = mb_whole(a, 0, scale, to);
  // each corner's reach, R (mb_inside), in pixels: wholly smooth or square (tail corner uses its 18*ts tail box)
  float hw = a[2] * 0.5f, hh = a[3] * 0.5f, room = fminf(hw, hh), R[4];
  int has_rr = (a[36] != 0.0f || a[37] != 0.0f || a[38] != 0.0f || a[39] != 0.0f);
  float ts = tail ? fminf(fmaxf(fminf(a[2], a[3]) / 36.0f, 0.55f), 1.0f) : 0.0f;
  for (int i = 0; i < 4; i++) {
    if (i == tail_c) {
      R[i] = (18.0f * ts + bw) * scale + m;
      continue;
    }
    float raw = (tail && !has_rr) ? a[4] : a[36 + i];
    if (raw < 0.0f) {
      float rr = fminf(-raw, room);
      R[i] = rr * scale;
      continue;
    }
    float rr = fminf(raw, room);
    if (rr <= 0) {
      R[i] = 0;
      continue;
    }
    if (room - rr < 0.25f * rr) {
      // (corner.sl mb_sd_corner: capsule tail reaches 1.4 * room when long_half >= 1.4 * room; unclipped by room so
      // short-axis reach crosses the midline and only the straight middle becomes flat)
      float long_half = fmaxf(hw, hh);
      if (hw == hh || long_half < 1.4f * room) return -1;
      R[i] = 1.4f * room * scale + m;
      continue;
    }
    R[i] = fminf(rr * 1.25f, room) * scale;
  }
  // within its square cut (its pixels' middles strictly inside) and its rounded shapes' rects (by margin), and `to`
  MBStrip in = mb_strip_meet(
      mb_strip((int)ceilf(mb_clamp_px_f(a[16] * scale) + 1.0f), (int)ceilf(mb_clamp_px_f(a[17] * scale) + 1.0f),
               (int)floorf(mb_clamp_px_f(a[18] * scale) - 1.0f), (int)floorf(mb_clamp_px_f(a[19] * scale) - 1.0f)),
      to);
  if (has_rc) {
    MBStrip rin = mb_strip((int)ceilf(a[60] * scale + m), (int)ceilf(a[61] * scale + m),
                           (int)floorf(a[62] * scale - m), (int)floorf(a[63] * scale - m));
    in = mb_strip_meet(in, rin);
  }
  if (has_orc) {
    MBStrip oin = mb_strip((int)ceilf(a[40] * scale + m), (int)ceilf(a[41] * scale + m),
                           (int)floorf(a[42] * scale - m), (int)floorf(a[43] * scale - m));
    in = mb_strip_meet(in, oin);
  }
  float edge_in = bw * scale + m;
  if (bw >= room || !mb_finite_px(edge_in)) return -1;
  for (int i = 0; i < 4; i++) {
    if (!mb_finite_px(R[i])) return -1;
  }
  int c0 = whole.x0, c5 = whole.x1, r0 = whole.y0, r5 = whole.y1;
  int c1 = (int)ceilf(x0 + edge_in), c4 = (int)floorf(x1 - edge_in), r1 = (int)ceilf(y0 + edge_in),
      r4 = (int)floorf(y1 - edge_in);
  if (c1 < in.x0) c1 = in.x0;
  if (c4 > in.x1) c4 = in.x1;
  if (r1 < in.y0) r1 = in.y0;
  if (r4 > in.y1) r4 = in.y1;
  if (c1 < c0 || r1 < r0 || c4 > c5 || r4 > r5 || c1 >= c4 || r1 >= r4) return -1;
  // the columns between the corners (the top's and the foot's), the rows between them (the left's and the right's)
  int c2 = (int)ceilf(x0 + fmaxf(R[0], R[3])), c3 = (int)floorf(x1 - fmaxf(R[1], R[2]));
  int r2 = (int)ceilf(y0 + fmaxf(R[0], R[1])), r3 = (int)floorf(y1 - fmaxf(R[3], R[2]));
  // tighten the flat cross past any rounded clip corners (same conservative corner-box reach as mb_sd_clip)
  if (has_rc) {
    float lc[4];
    for (int k = 0; k < 4; k++) {
      lc[k] = a[24 + k] > 0.0f ? a[24 + k] * (a[28 + k] >= 1.0f ? 1.25f : 1.75f) * scale + m : 0.0f;
      if (!mb_finite_px(lc[k])) return -1;
    }
    int cc2 = (int)ceilf(a[60] * scale + fmaxf(lc[0], lc[3]));
    int cc3 = (int)floorf(a[62] * scale - fmaxf(lc[1], lc[2]));
    int cr2 = (int)ceilf(a[61] * scale + fmaxf(lc[0], lc[1]));
    int cr3 = (int)floorf(a[63] * scale - fmaxf(lc[2], lc[3]));
    if (cc2 > c2) c2 = cc2;
    if (cc3 < c3) c3 = cc3;
    if (cr2 > r2) r2 = cr2;
    if (cr3 < r3) r3 = cr3;
  }
  if (has_orc) {
    float olc[4];
    for (int k = 0; k < 4; k++) {
      olc[k] = a[44 + k] > 0.0f ? a[44 + k] * (a[48 + k] >= 1.0f ? 1.25f : 1.75f) * scale + m : 0.0f;
      if (!mb_finite_px(olc[k])) return -1;
    }
    int oc2 = (int)ceilf(a[40] * scale + fmaxf(olc[0], olc[3]));
    int oc3 = (int)floorf(a[42] * scale - fmaxf(olc[1], olc[2]));
    int or2 = (int)ceilf(a[41] * scale + fmaxf(olc[0], olc[1]));
    int or3 = (int)floorf(a[43] * scale - fmaxf(olc[2], olc[3]));
    if (oc2 > c2) c2 = oc2;
    if (oc3 < c3) c3 = oc3;
    if (or2 > r2) r2 = or2;
    if (or3 < r3) r3 = or3;
  }
  if (c2 < c1) c2 = c1;
  if (c3 > c4) c3 = c4;
  if (r2 < r1) r2 = r1;
  if (r3 > r4) r3 = r4;
  if (c2 >= c3) c2 = c3 = (c1 + c4) / 2;
  if (r2 >= r3) r2 = r3 = (r1 + r4) / 2;
  MBStrip p[11] = {
      mb_strip(c2, r1, c3, r2), mb_strip(c1, r2, c4, r3), mb_strip(c2, r3, c3, r4),
      mb_strip(c0, r0, c5, r1), mb_strip(c0, r1, c2, r2), mb_strip(c3, r1, c5, r2), mb_strip(c0, r2, c1, r3),
      mb_strip(c4, r2, c5, r3), mb_strip(c0, r3, c2, r4), mb_strip(c3, r3, c5, r4), mb_strip(c0, r4, c5, r5),
  };
  long flat = 0;
  int n = 0;
  for (int k = 0; k < 11; k++) {
    if (mb_strip_area(p[k]) == 0) continue;
    p[k].flat = k < 3;
    if (k < 3) flat += mb_strip_area(p[k]);
    out[n++] = p[k];
  }
  // (what the flat pipeline saves pays for the draw calls: MB_PIECE_COST)
  if (flat < (long)n * MB_PIECE_COST) return -1;
  return n;
}

// Whether instance i (of `count` in f) might be drawn in strips: what mb_bands looks at first.
static inline int mb_band_kind(const float *f, int32_t i) {
  int kind = (int)(f[(size_t)i * MB_BAND_INST + 5] + 0.5f);
  return kind == 0 || kind == 2;
}

// The strips instance i of `count` in f is drawn in, into `out`, cut to `to` (the target, or the part of it drawn
// again; pixels, from the top left): how many, or -1 where it is drawn whole (what it leaves out too little to pay for
// the draw calls, or nothing to leave out).
static int mb_bands(const float *f, int32_t i, int32_t count, float scale, MBStrip to, MBStrip out[MB_STRIPS]) {
  // (INVAR_STRIPS=0: every instance whole, the picture to compare with: scripts/render_dl.sh render_strips)
  static int off = -1;
  if (off < 0) {
    const char *e = invar_getenv("INVAR_STRIPS");
    off = e && e[0] == '0';
  }
  if (off) return -1;
  if (!mb_valid_scale(scale)) return -1;
  const float *a = f + (size_t)i * MB_BAND_INST;
  if (!isfinite(a[0]) || !isfinite(a[1]) || !isfinite(a[2]) || !isfinite(a[3]) ||
      !isfinite(a[16]) || !isfinite(a[17]) || !isfinite(a[18]) || !isfinite(a[19])) return -1;
  if (!mb_finite_px(a[0] * scale) || !mb_finite_px((a[0] + a[2]) * scale) ||
      !mb_finite_px(a[1] * scale) || !mb_finite_px((a[1] + a[3]) * scale)) return -1;
  int kind = (int)(a[5] + 0.5f);
  // (nothing turned: its strips are where it is laid out; no ground under bare adaptive words, slot 23 < 0 except tail bubbles)
  int tail = (kind == 0) && mb_is_tail_bubble(a);
  if (a[32] != 0 || a[20] != 0 || (a[23] < 0 && !tail)) return -1;
  MBRound hole;
  int has_rc = 0;
  float rc_bx0 = 0.0f, rc_by0 = 0.0f, rc_bx1 = 0.0f, rc_by1 = 0.0f;
  float rc_x0 = 0.0f, rc_y0 = 0.0f, rc_x1 = 0.0f, rc_y1 = 0.0f;
  float rc_lc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  const float m = MB_BAND_MARGIN;
  if (kind == 2) {
    if (!isfinite(a[7]) || a[7] < 0.0f || !mb_finite_px((a[7] * 3.0f + 2.0f) * scale)) return -1;
    // (inside its box alone, an inset shadow: drawn whole)
    if (a[12] < -0.5f) return -1;
    if (a[12] > 0.5f) {
      // only outside its box, 13 above it: nothing inside the box
      if (!isfinite(a[13]) || !mb_inside(a, a[13], 0, scale, &hole)) return -1;
    } else {
      // under the box drawn right after it, opaque: what it writes inside that box written over whole (alpha 1,
      // cover 1: hard square clip, and under a shared rounded clip only inside its guaranteed cover == 1 region;
      // no outer clip of either sign, not cut by a turned ancestor's clip, nothing fading), no notch, tail, or bare
      // adaptive ink. A border not opaque (translucent, or a cutout: 15 below 0) lets the shadow through only on the
      // border: inside it by its width (inner 1, with a 1 and cover 1) the box writes (col.rgb, 1) whatever the
      // border, so the hole is the box less its border (an opaque one keeps the whole box)
      if (i + 1 >= count) return -1;
      const float *b = a + MB_BAND_INST;
      if ((int)(b[5] + 0.5f) != 0 || b[20] != 0 || b[11] != 1.0f || b[22] > 0 || b[23] < 0) return -1;
      if (!mb_cut_alike(a, b)) return -1;
      if (b[35] > 0.5f) return -1;
      for (int k = 0; k < 4; k++) {
        if (b[44 + k] != 0) return -1;
        if (!isfinite(b[24 + k]) || !isfinite(b[28 + k])) return -1;
      }
      if (b[53] != 0 || b[55] != 0 || b[57] != 0 || b[59] != 0) return -1;
      has_rc = (b[24] > 0.0f || b[25] > 0.0f || b[26] > 0.0f || b[27] > 0.0f);
      if (has_rc) {
        for (int k = 0; k < 4; k++)
          if (!isfinite(b[60 + k])) return -1;
        rc_bx0 = b[60] * scale;
        rc_by0 = b[61] * scale;
        rc_bx1 = b[62] * scale;
        rc_by1 = b[63] * scale;
        if (!mb_finite_px(rc_bx0) || !mb_finite_px(rc_by0) || !mb_finite_px(rc_bx1) || !mb_finite_px(rc_by1)) return -1;
        rc_x0 = rc_bx0 + m;
        rc_y0 = rc_by0 + m;
        rc_x1 = rc_bx1 - m;
        rc_y1 = rc_by1 - m;
        if (!(rc_x0 < rc_x1 && rc_y0 < rc_y1)) return -1;
        for (int k = 0; k < 4; k++) {
          // Require <= -0.5f for the 1.0f circular factor so tiny negative values (which SNORM16 rounds to 0 on
          // GLES3/D3D11) stay protected by the 1.75f branch.
          rc_lc[k] = b[24 + k] > 0.0f
              ? b[24 + k] * (b[28 + k] <= -0.5f ? 1.0f : (b[28 + k] >= 1.0f ? 1.25f : 1.75f)) * scale + m
              : 0.0f;
          if (!mb_finite_px(rc_lc[k])) return -1;
        }
      }
      float border_in = (b[6] > 0.0f && b[15] != 1.0f) ? b[6] : 0.0f;
      if (!mb_inside(b, 0, border_in, scale, &hole)) return -1;
    }
  } else if (kind == 0) {
    if (a[22] > 0 || (a[23] < 0 && !tail)) return -1;
    // a ground of one colour (with or without a border or bubble tail): in pieces, its middle flat (mb_pieces)
    if (a[11] > 0) {
      if ((double)fabsf(a[2]) * (double)fabsf(a[3]) * (double)scale * (double)scale < (double)MB_PIECE_COST) return -1;
      return mb_pieces(a, scale, to, out);
    }
    // only its border: nothing between its edges (fill 0, its border's cover whole)
    if (a[11] != 0 || a[6] <= 0 || tail) return -1;
    if (!mb_inside(a, 0, a[6], scale, &hole)) return -1;
  } else {
    return -1;
  }
  MBStrip whole = mb_whole(a, kind, scale, to);
  if (mb_strip_area(whole) <= MB_BAND_COST) return -1;
  int top = whole.y0, bottom = whole.y1;
  int hTop = (int)ceilf(has_rc ? fmaxf(hole.y0 + m, rc_y0) : hole.y0 + m);
  int hBottom = (int)floorf(has_rc ? fminf(hole.y1 - m, rc_y1) : hole.y1 - m);
  float rTop = fmaxf(hole.r[0], hole.r[1]), rBottom = fmaxf(hole.r[2], hole.r[3]);
  // what bands could leave out at most: the hole's rectangle; a hole takes four draw calls or more, three more than
  // drawing whole
  int hLeft = (int)ceilf(has_rc ? fmaxf(hole.x0 + m, rc_x0) : hole.x0 + m);
  int hRight = (int)floorf(has_rc ? fminf(hole.x1 - m, rc_x1) : hole.x1 - m);
  MBStrip hr = mb_strip(hLeft, hTop, hRight, hBottom);
  if (mb_strip_area(mb_strip_meet(whole, hr)) <= 2 * MB_BAND_COST) return -1;
  int mTop = (int)ceilf(hole.y0 + m + rTop), mBottom = (int)floorf(hole.y1 - m - rBottom);
#define MB_CLAMP(y, lo, hi) ((y) < (lo) ? (lo) : (y) > (hi) ? (hi) : (y))
  hTop = MB_CLAMP(hTop, top, bottom);
  hBottom = MB_CLAMP(hBottom, top, bottom);
  mTop = MB_CLAMP(mTop, hTop, hBottom);
  mBottom = MB_CLAMP(mBottom, hTop, hBottom);
#undef MB_CLAMP
  if (mTop > mBottom) mTop = mBottom = (mTop + mBottom) / 2;
  MBStrip tryb[MB_STRIPS];
  long best = mb_strip_area(whole) + MB_BAND_COST, last = -1;
  int found = -1;
  int rows = mTop - hTop > hBottom - mBottom ? mTop - hTop : hBottom - mBottom;
  for (int k = 1; k <= 32 && (k == 1 || rows / k >= MB_BAND_ROWS); k *= 2) {
    int n = 0;
    long cost = 0;
    // a band of rows y0 to y1: all its columns, less those the hole covers at every row of it
    for (int s = 0; s < 2 * k + 3; s++) {
      int y0, y1;
      if (hTop >= hBottom) {
        if (s > 0) break;
        y0 = top; y1 = bottom;
      } else if (s == 0) {
        y0 = top; y1 = hTop;
      } else if (s <= k) {
        y0 = hTop + (mTop - hTop) * (s - 1) / k; y1 = hTop + (mTop - hTop) * s / k;
      } else if (s == k + 1) {
        y0 = mTop; y1 = mBottom;
      } else if (s <= 2 * k + 1) {
        int j = s - k - 2;
        y0 = mBottom + (hBottom - mBottom) * j / k; y1 = mBottom + (hBottom - mBottom) * (j + 1) / k;
      } else {
        y0 = hBottom; y1 = bottom;
      }
      if (y0 >= y1) continue;
      int hl = 0, hrr = 0;
      if (y0 >= hTop && y1 <= hBottom) {
        float l, r;
        if (mb_round_narrowest(&hole, (float)y0, (float)y1, m, &l, &r)) {
          if (has_rc) {
            float cl = rc_x0, cr = rc_x1;
            if ((float)y0 < rc_by0 + rc_lc[0]) cl = fmaxf(cl, rc_bx0 + rc_lc[0]);
            if ((float)y1 > rc_by1 - rc_lc[3]) cl = fmaxf(cl, rc_bx0 + rc_lc[3]);
            if ((float)y0 < rc_by0 + rc_lc[1]) cr = fminf(cr, rc_bx1 - rc_lc[1]);
            if ((float)y1 > rc_by1 - rc_lc[2]) cr = fminf(cr, rc_bx1 - rc_lc[2]);
            l = fmaxf(l, cl);
            r = fminf(r, cr);
          }
          if (l < r) {
            hl = (int)ceilf(l);
            hrr = (int)floorf(r);
            if (hl < whole.x0) hl = whole.x0;
            if (hrr > whole.x1) hrr = whole.x1;
          }
        }
      }
      MBStrip st[2];
      int ns = 0;
      if (hl >= hrr) {
        st[ns++] = mb_strip(whole.x0, y0, whole.x1, y1);
      } else {
        st[ns++] = mb_strip(whole.x0, y0, hl, y1);
        st[ns++] = mb_strip(hrr, y0, whole.x1, y1);
      }
      for (int q = 0; q < ns; q++) {
        if (mb_strip_area(st[q]) == 0) continue;
        tryb[n++] = st[q];
        cost += mb_strip_area(st[q]) + MB_BAND_COST;
      }
    }
    if (cost < best) {
      best = cost;
      found = n;
      memcpy(out, tryb, sizeof(MBStrip) * n);
    }
    if (last >= 0 && cost >= last) break;
    last = cost;
  }
  return found;
}
