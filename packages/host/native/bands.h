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
  return isnan(v) ? 0.0f : fminf(fmaxf(v, -1.0e8f), 1.0e8f);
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
  float kf = f[(size_t)i * MB_BAND_INST + 5];
  if (!isfinite(kf) || kf < -0.5f || kf > 2.5f) return 0;
  int kind = (int)(kf + 0.5f);
  return kind == 0 || kind == 2;
}

// Whether a non-zero-kind instance `b` (with validated finite kind `k` in [0, 18], k != 0, k != 12)
// is a framebuffer-read, target-switch, non-SRC_OVER, or fail-closed barrier for cross-instance occlusion.
static inline int mb_is_non_zero_barrier(const float *b, int k) {
  if (k == 5 || k == 6 || k == 7 || k == 8 || k == 9 || k == 13 || k == 14 || k == 15 || k == 17) return 1;
  if (!isfinite(b[22]) || !isfinite(b[23])) return 1;
  if (k == 4 && (!isfinite(b[20]) || b[20] < 0.0f || b[20] > 4194304.0f)) return 1;
  if ((k == 10 || k == 11 || k == 18) && b[23] != 0.0f) return 1;
  if (b[23] < 0.0f) return 1;
  return 0;
}

// Subtract axis-aligned rect `o` from `src[0..src_n-1]`, preserving each strip's `.flat` flag.
// Returns 1 on success with disjoint result in `dst[0..*dst_n-1]`, or 0 on MB_STRIPS overflow.
static int mb_strip_sub_rect(const MBStrip *src, int src_n, MBStrip o, MBStrip *dst, int *dst_n, long *dst_area) {
  int n = 0;
  long area = 0;
  for (int k = 0; k < src_n; k++) {
    MBStrip s = src[k];
    MBStrip m = mb_strip_meet(s, o);
    if (m.x1 <= m.x0 || m.y1 <= m.y0) {
      if (n >= MB_STRIPS) return 0;
      dst[n++] = s;
      area += mb_strip_area(s);
      continue;
    }
    MBStrip parts[4] = {
        {s.x0, s.y0, s.x1, m.y0, s.flat},
        {s.x0, m.y1, s.x1, s.y1, s.flat},
        {s.x0, m.y0, m.x0, m.y1, s.flat},
        {m.x1, m.y0, s.x1, m.y1, s.flat},
    };
    for (int p = 0; p < 4; p++) {
      long pa = mb_strip_area(parts[p]);
      if (pa == 0) continue;
      if (n >= MB_STRIPS) return 0;
      dst[n++] = parts[p];
      area += pa;
    }
  }
  *dst_n = n;
  *dst_area = area;
  return 1;
}

// Extract up to 2 strictly covered (cover == 1, alpha == 1) integer pixel rects from a strictly opaque
// kind-0 instance `b`. Returns the number of rects (0, 1, or 2), larger rect first.
static int mb_occluder_rects(const float *b, float scale, MBStrip rects[2]) {
  if (b[20] != 0.0f || b[11] != 1.0f || b[32] != 0.0f || b[35] > 0.5f || b[22] > 0.0f || b[23] != 0.0f) return 0;
  if (!(b[44] == 0.0f && b[45] == 0.0f && b[46] == 0.0f && b[47] == 0.0f)) return 0;
  if (!(b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f)) return 0;
  if (!isfinite(b[6]) || !isfinite(b[15]) || !isfinite(b[35])) return 0;
  if (!isfinite(b[16]) || !isfinite(b[17]) || !isfinite(b[18]) || !isfinite(b[19])) return 0;
  if (b[18] <= b[16] || b[19] <= b[17]) return 0;
  for (int k = 0; k < 4; k++) {
    if (!isfinite(b[24 + k]) || !isfinite(b[28 + k])) return 0;
  }
  float border_in = 0.0f;
  if (b[6] > 0.0f) {
    if (b[15] == 1.0f && isfinite(b[12]) && isfinite(b[13]) && isfinite(b[14])) border_in = 0.0f;
    else border_in = b[6];
  }
  MBRound hole = {0};
  if (!mb_inside(b, 0.0f, border_in, scale, &hole)) return 0;
  const float m = MB_BAND_MARGIN;
  int bx0 = (int)ceilf(hole.x0 + m);
  int by0 = (int)ceilf(hole.y0 + m);
  int bx1 = (int)floorf(hole.x1 - m);
  int by1 = (int)floorf(hole.y1 - m);
  // Intersect with quantized hard clip (1 px inset covers 1/128 px rounding + pixel center).
  int hx0 = (int)ceilf(mb_clamp_px_f(b[16] * scale) + 1.0f);
  int hy0 = (int)ceilf(mb_clamp_px_f(b[17] * scale) + 1.0f);
  int hx1 = (int)floorf(mb_clamp_px_f(b[18] * scale) - 1.0f);
  int hy1 = (int)floorf(mb_clamp_px_f(b[19] * scale) - 1.0f);
  if (hx0 > bx0) bx0 = hx0;
  if (hy0 > by0) by0 = hy0;
  if (hx1 < bx1) bx1 = hx1;
  if (hy1 < by1) by1 = hy1;
  int has_rc = (b[24] > 0.0f || b[25] > 0.0f || b[26] > 0.0f || b[27] > 0.0f);
  float rc_bx0 = 0.0f, rc_by0 = 0.0f, rc_bx1 = 0.0f, rc_by1 = 0.0f;
  float rc_lc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  if (has_rc) {
    for (int k = 0; k < 4; k++)
      if (!isfinite(b[60 + k])) return 0;
    rc_bx0 = b[60] * scale;
    rc_by0 = b[61] * scale;
    rc_bx1 = b[62] * scale;
    rc_by1 = b[63] * scale;
    if (!mb_finite_px(rc_bx0) || !mb_finite_px(rc_by0) || !mb_finite_px(rc_bx1) || !mb_finite_px(rc_by1)) return 0;
    int rx0 = (int)ceilf(rc_bx0 + m);
    int ry0 = (int)ceilf(rc_by0 + m);
    int rx1 = (int)floorf(rc_bx1 - m);
    int ry1 = (int)floorf(rc_by1 - m);
    if (rx0 > bx0) bx0 = rx0;
    if (ry0 > by0) by0 = ry0;
    if (rx1 < bx1) bx1 = rx1;
    if (ry1 < by1) by1 = ry1;
    for (int k = 0; k < 4; k++) {
      // Match shadow rounded-clip reach: require <= -0.5f for 1.0f circular factor (SNORM16 safety).
      rc_lc[k] = b[24 + k] > 0.0f
          ? b[24 + k] * (b[28 + k] <= -0.5f ? 1.0f : (b[28 + k] >= 1.0f ? 1.25f : 1.75f)) * scale + m
          : 0.0f;
      if (!mb_finite_px(rc_lc[k])) return 0;
    }
  }
  if (bx1 <= bx0 || by1 <= by0) return 0;
  // Horizontal middle band avoiding top/bottom corners of both the box and rounded clip.
  int hy_top = (int)ceilf(hole.y0 + m + fmaxf(hole.r[0], hole.r[1]));
  int hy_bot = (int)floorf(hole.y1 - m - fmaxf(hole.r[2], hole.r[3]));
  int vx_l = (int)ceilf(hole.x0 + m + fmaxf(hole.r[0], hole.r[3]));
  int vx_r = (int)floorf(hole.x1 - m - fmaxf(hole.r[1], hole.r[2]));
  if (has_rc) {
    int ry_t = (int)ceilf(rc_by0 + fmaxf(rc_lc[0], rc_lc[1]));
    int ry_b = (int)floorf(rc_by1 - fmaxf(rc_lc[2], rc_lc[3]));
    int rx_l = (int)ceilf(rc_bx0 + fmaxf(rc_lc[0], rc_lc[3]));
    int rx_r = (int)floorf(rc_bx1 - fmaxf(rc_lc[1], rc_lc[2]));
    if (ry_t > hy_top) hy_top = ry_t;
    if (ry_b < hy_bot) hy_bot = ry_b;
    if (rx_l > vx_l) vx_l = rx_l;
    if (rx_r < vx_r) vx_r = rx_r;
  }
  if (hy_top < by0) hy_top = by0;
  if (hy_bot > by1) hy_bot = by1;
  if (vx_l < bx0) vx_l = bx0;
  if (vx_r > bx1) vx_r = bx1;
  MBStrip h = mb_strip(bx0, hy_top, bx1, hy_bot);
  MBStrip v = mb_strip(vx_l, by0, vx_r, by1);
  long ah = mb_strip_area(h), av = mb_strip_area(v);
  if (ah <= 0 && av <= 0) return 0;
  if (ah > 0 && av > 0) {
    // Drop redundant rect if one already contains the other.
    if (h.x0 <= v.x0 && h.y0 <= v.y0 && h.x1 >= v.x1 && h.y1 >= v.y1) {
      rects[0] = h;
      return 1;
    }
    if (v.x0 <= h.x0 && v.y0 <= h.y0 && v.x1 >= h.x1 && v.y1 >= h.y1) {
      rects[0] = v;
      return 1;
    }
    if (av >= ah) {
      rects[0] = v;
      rects[1] = h;
    } else {
      rects[0] = h;
      rects[1] = v;
    }
    return 2;
  }
  rects[0] = ah > 0 ? h : v;
  return 1;
}

static void mb_strips_bounds_pt(const MBStrip *cur, int cur_n, float inv_scale,
                                float *x0, float *y0, float *x1, float *y1) {
  int ix0 = cur[0].x0, iy0 = cur[0].y0, ix1 = cur[0].x1, iy1 = cur[0].y1;
  for (int k = 1; k < cur_n; k++) {
    if (cur[k].x0 < ix0) ix0 = cur[k].x0;
    if (cur[k].y0 < iy0) iy0 = cur[k].y0;
    if (cur[k].x1 > ix1) ix1 = cur[k].x1;
    if (cur[k].y1 > iy1) iy1 = cur[k].y1;
  }
  *x0 = (float)ix0 * inv_scale;
  *y0 = (float)iy0 * inv_scale;
  *x1 = (float)ix1 * inv_scale;
  *y1 = (float)iy1 * inv_scale;
}

static inline int mb_occl_accept(int cur_n, long cur_area, int new_n, long new_area) {
  long saved = cur_area - new_area;
  if (new_n == 0) return 1;
  if (new_n <= cur_n && saved > 0) return 1;
  return saved > (long)(new_n - cur_n) * MB_BAND_COST;
}

#define MB_OCCL_SCAN_LIMIT 640

// Carve strictly opaque kind-0 occluders in [start_j, occl_end) out of `cur[0..*cur_n-1]`,
// stopping at the first barrier or after MB_OCCL_SCAN_LIMIT scanned instances.
// Returns 1 if `cur` was modified with a net gain (or *cur_n == 0), 0 if unchanged.
static int mb_occlude_strips(const float *f, int32_t start_j, int32_t occl_end, float scale,
                             MBStrip cur[MB_STRIPS], int *cur_n_io, long *cur_area_io) {
  int cur_n = *cur_n_io;
  long cur_area = *cur_area_io;
  if (cur_n <= 0 || start_j >= occl_end) return 0;
  float inv_scale = 1.0f / scale;
  float ub_x0 = 0.0f, ub_y0 = 0.0f, ub_x1 = 0.0f, ub_y1 = 0.0f;
  mb_strips_bounds_pt(cur, cur_n, inv_scale, &ub_x0, &ub_y0, &ub_x1, &ub_y1);
  int modified = 0;
  MBStrip tmp1[MB_STRIPS], tmp2[MB_STRIPS];
  int32_t scanned = 0;
  for (int32_t j = start_j; j < occl_end && scanned < MB_OCCL_SCAN_LIMIT; j++, scanned++) {
    const float *b = f + (size_t)j * MB_BAND_INST;
    float kf = b[5];
    if (!isfinite(kf) || kf < -0.5f || kf > 18.5f) break;
    int kj = (int)(kf + 0.5f);
    if (kj == 12) continue;
    if (kj < 0 || kj > 18) break;
    if (kj != 0) {
      if (mb_is_non_zero_barrier(b, kj)) break;
      continue;
    }
    if (!isfinite(b[22]) || !isfinite(b[23])) break;
    if (b[23] < 0.0f) {
      if (!mb_is_tail_bubble(b)) break;
      continue;
    }
    if (b[11] != 1.0f || b[20] != 0.0f || b[22] > 0.0f || b[23] != 0.0f) continue;
    // Fast coarse AABB reject in points against remaining strips' bounding box.
    if (!isfinite(b[0]) || !isfinite(b[1]) || !isfinite(b[2]) || !isfinite(b[3])) continue;
    if (b[0] >= ub_x1 + 1.0f || b[0] + b[2] <= ub_x0 - 1.0f || b[1] >= ub_y1 + 1.0f || b[1] + b[3] <= ub_y0 - 1.0f)
      continue;
    MBStrip orects[2] = {{0}};
    int n_or = mb_occluder_rects(b, scale, orects);
    if (n_or == 0) continue;
    int n1 = 0;
    long a1 = 0;
    if (!mb_strip_sub_rect(cur, cur_n, orects[0], tmp1, &n1, &a1)) continue;
    int use_both = 0;
    int n2 = 0;
    long a2 = 0;
    if (n_or == 2 && n1 > 0) {
      if (mb_strip_sub_rect(tmp1, n1, orects[1], tmp2, &n2, &a2)) {
        if (mb_occl_accept(cur_n, cur_area, n2, a2)) {
          use_both = 1;
        }
      }
    }
    int committed = 0;
    if (use_both && (n2 == 0 || (mb_occl_accept(n1, a1, n2, a2) || !mb_occl_accept(cur_n, cur_area, n1, a1)))) {
      cur_n = n2;
      cur_area = a2;
      if (cur_n > 0) memcpy(cur, tmp2, sizeof(MBStrip) * (size_t)cur_n);
      committed = 1;
    } else if (mb_occl_accept(cur_n, cur_area, n1, a1)) {
      cur_n = n1;
      cur_area = a1;
      if (cur_n > 0) memcpy(cur, tmp1, sizeof(MBStrip) * (size_t)cur_n);
      committed = 1;
    }
    if (!committed) continue;
    modified = 1;
    if (cur_n == 0) break;
    mb_strips_bounds_pt(cur, cur_n, inv_scale, &ub_x0, &ub_y0, &ub_x1, &ub_y1);
  }
  *cur_n_io = cur_n;
  *cur_area_io = cur_area;
  return modified;
}

// Group strips with `.flat == 1` before `.flat == 0` so draw_banded switches pipelines at most once.
static void mb_group_flat_first(const MBStrip *src, int n, MBStrip *out) {
  int pos = 0;
  for (int k = 0; k < n; k++)
    if (src[k].flat) out[pos++] = src[k];
  for (int k = 0; k < n; k++)
    if (!src[k].flat) out[pos++] = src[k];
}

// The strips instance i of `count` in f is drawn in, into `out`, cut to `to` (the target, or the part of it drawn
// again; pixels, from the top left): how many, or -1 where it is drawn whole (what it leaves out too little to pay for
// the draw calls, or nothing to leave out). Cross-instance occlusion scans only [i + 1, occl_end).
static int mb_bands_in(const float *f, int32_t i, int32_t count, int32_t occl_end,
                       float scale, MBStrip to, MBStrip out[MB_STRIPS]) {
  // (INVAR_STRIPS=0: every instance whole, the picture to compare with: scripts/render_dl.sh render_strips)
  static int off = -1;
  if (off < 0) {
    const char *e = invar_getenv("INVAR_STRIPS");
    off = e && e[0] == '0';
  }
  if (off) return -1;
  if (!mb_valid_scale(scale)) return -1;
  if (occl_end > count) occl_end = count;
  const float *a = f + (size_t)i * MB_BAND_INST;
  if (!isfinite(a[5]) || a[5] < -0.5f || a[5] > 2.5f) return -1;
  if (!isfinite(a[0]) || !isfinite(a[1]) || !isfinite(a[2]) || !isfinite(a[3]) ||
      !isfinite(a[16]) || !isfinite(a[17]) || !isfinite(a[18]) || !isfinite(a[19])) return -1;
  if (!mb_finite_px(a[0] * scale) || !mb_finite_px((a[0] + a[2]) * scale) ||
      !mb_finite_px(a[1] * scale) || !mb_finite_px((a[1] + a[3]) * scale)) return -1;
  int kind = (int)(a[5] + 0.5f);
  // (nothing turned: its strips are where it is laid out; no ground under bare adaptive words, slot 23 < 0 except tail bubbles)
  int tail = (kind == 0) && mb_is_tail_bubble(a);
  if (a[32] != 0 || a[20] != 0 || (a[23] < 0 && !tail)) return -1;
  MBStrip whole = mb_whole(a, kind, scale, to);
  long whole_area = mb_strip_area(whole);
  MBStrip base[MB_STRIPS];
  int base_n = -1;
  MBRound hole = {0};
  int has_rc = 0;
  float rc_bx0 = 0.0f, rc_by0 = 0.0f, rc_bx1 = 0.0f, rc_by1 = 0.0f;
  float rc_x0 = 0.0f, rc_y0 = 0.0f, rc_x1 = 0.0f, rc_y1 = 0.0f;
  float rc_lc[4] = {0.0f, 0.0f, 0.0f, 0.0f};
  const float m = MB_BAND_MARGIN;
  int do_single_hole = 0;
  if (kind == 2) {
    if (!isfinite(a[7]) || a[7] < 0.0f || !mb_finite_px((a[7] * 3.0f + 2.0f) * scale)) return -1;
    // (inside its box alone, an inset shadow: drawn whole)
    if (a[12] < -0.5f) return -1;
    if (a[12] > 0.5f) {
      // only outside its box, 13 above it: nothing inside the box
      if (isfinite(a[13]) && mb_inside(a, a[13], 0, scale, &hole)) do_single_hole = 1;
    } else if (i + 1 < count) {
      // under the box drawn right after it, opaque: what it writes inside that box written over whole (alpha 1,
      // cover 1: hard square clip, and under a shared rounded clip only inside its guaranteed cover == 1 region;
      // no outer clip of either sign, not cut by a turned ancestor's clip, nothing fading), no notch, tail, or bare
      // adaptive ink. A border not opaque (translucent, or a cutout: 15 below 0) lets the shadow through only on the
      // border: inside it by its width (inner 1, with a 1 and cover 1) the box writes (col.rgb, 1) whatever the
      // border, so the hole is the box less its border (an opaque one keeps the whole box)
      const float *b = a + MB_BAND_INST;
      int next_ok = isfinite(b[5]) && b[5] >= -0.5f && b[5] <= 0.5f && (int)(b[5] + 0.5f) == 0 &&
                    b[20] == 0 && b[11] == 1.0f && b[22] <= 0 && b[23] >= 0 &&
                    mb_cut_alike(a, b) && b[35] <= 0.5f &&
                    b[53] == 0 && b[55] == 0 && b[57] == 0 && b[59] == 0;
      if (next_ok) {
        for (int k = 0; k < 4; k++) {
          if (b[44 + k] != 0 || !isfinite(b[24 + k]) || !isfinite(b[28 + k])) {
            next_ok = 0;
            break;
          }
        }
      }
      if (next_ok) {
        has_rc = (b[24] > 0.0f || b[25] > 0.0f || b[26] > 0.0f || b[27] > 0.0f);
        if (has_rc) {
          for (int k = 0; k < 4; k++)
            if (!isfinite(b[60 + k])) { next_ok = 0; break; }
        }
      }
      if (next_ok && has_rc) {
        rc_bx0 = b[60] * scale;
        rc_by0 = b[61] * scale;
        rc_bx1 = b[62] * scale;
        rc_by1 = b[63] * scale;
        rc_x0 = rc_bx0 + m;
        rc_y0 = rc_by0 + m;
        rc_x1 = rc_bx1 - m;
        rc_y1 = rc_by1 - m;
        if (!mb_finite_px(rc_bx0) || !mb_finite_px(rc_by0) || !mb_finite_px(rc_bx1) || !mb_finite_px(rc_by1) ||
            !(rc_x0 < rc_x1 && rc_y0 < rc_y1)) {
          next_ok = 0;
        } else {
          for (int k = 0; k < 4; k++) {
            // Require <= -0.5f for the 1.0f circular factor so tiny negative values (which SNORM16 rounds to 0 on
            // GLES3/D3D11) stay protected by the 1.75f branch.
            rc_lc[k] = b[24 + k] > 0.0f
                ? b[24 + k] * (b[28 + k] <= -0.5f ? 1.0f : (b[28 + k] >= 1.0f ? 1.25f : 1.75f)) * scale + m
                : 0.0f;
            if (!mb_finite_px(rc_lc[k])) { next_ok = 0; break; }
          }
        }
      }
      if (next_ok) {
        float border_in = (b[6] > 0.0f && b[15] != 1.0f) ? b[6] : 0.0f;
        if (mb_inside(b, 0, border_in, scale, &hole)) do_single_hole = 1;
      }
    }
  } else if (kind == 0) {
    if (a[22] > 0 || (a[23] < 0 && !tail)) return -1;
    // a ground of one colour (with or without a border or bubble tail): in pieces, its middle flat (mb_pieces)
    if (a[11] > 0) {
      if ((double)fabsf(a[2]) * (double)fabsf(a[3]) * (double)scale * (double)scale >= (double)MB_PIECE_COST)
        base_n = mb_pieces(a, scale, to, base);
    } else {
      // only its border: nothing between its edges (fill 0, its border's cover whole)
      if (a[11] != 0 || a[6] <= 0 || tail) return -1;
      if (mb_inside(a, 0, a[6], scale, &hole)) do_single_hole = 1;
    }
  } else {
    return -1;
  }
  if (do_single_hole && whole_area > MB_BAND_COST) {
    int top = whole.y0, bottom = whole.y1;
    int hTop = (int)ceilf(has_rc ? fmaxf(hole.y0 + m, rc_y0) : hole.y0 + m);
    int hBottom = (int)floorf(has_rc ? fminf(hole.y1 - m, rc_y1) : hole.y1 - m);
    float rTop = fmaxf(hole.r[0], hole.r[1]), rBottom = fmaxf(hole.r[2], hole.r[3]);
    // what bands could leave out at most: the hole's rectangle; a hole takes four draw calls or more, three more than
    // drawing whole
    int hLeft = (int)ceilf(has_rc ? fmaxf(hole.x0 + m, rc_x0) : hole.x0 + m);
    int hRight = (int)floorf(has_rc ? fminf(hole.x1 - m, rc_x1) : hole.x1 - m);
    MBStrip hr = mb_strip(hLeft, hTop, hRight, hBottom);
    if (mb_strip_area(mb_strip_meet(whole, hr)) > 2 * MB_BAND_COST) {
      int mTop = (int)ceilf(hole.y0 + m + rTop), mBottom = (int)floorf(hole.y1 - m - rBottom);
#define MB_CLAMP(y, lo, hi) ((y) < (lo) ? (lo) : (y) > (hi) ? (hi) : (y))
      hTop = MB_CLAMP(hTop, top, bottom);
      hBottom = MB_CLAMP(hBottom, top, bottom);
      mTop = MB_CLAMP(mTop, hTop, hBottom);
      mBottom = MB_CLAMP(mBottom, hTop, hBottom);
#undef MB_CLAMP
      if (mTop > mBottom) mTop = mBottom = (mTop + mBottom) / 2;
      MBStrip tryb[MB_STRIPS];
      long best = whole_area + MB_BAND_COST, last = -1;
      int rows = mTop - hTop > hBottom - mBottom ? mTop - hTop : hBottom - mBottom;
      for (int k = 1; k <= 32 && (k == 1 || rows / k >= MB_BAND_ROWS); k *= 2) {
        int n = 0;
        long cost = 0;
        // a band of rows y0 to y1: all its columns, less those the hole covers at every row of it
        for (int s = 0; s < 2 * k + 3; s++) {
          int y0 = 0, y1 = 0;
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
            float l = 0.0f, r = 0.0f;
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
          base_n = n;
          memcpy(base, tryb, sizeof(MBStrip) * (size_t)n);
        }
        if (last >= 0 && cost >= last) break;
        last = cost;
      }
    }
  }
  if (base_n == 0) return 0;
  // Cross-instance opaque panel occlusion carving (large objects only).
  if (whole_area >= 4 * MB_BAND_COST && i + 1 < occl_end) {
    MBStrip cur[MB_STRIPS];
    int cur_n = 0;
    long cur_area = 0;
    if (base_n > 0) {
      cur_n = base_n;
      memcpy(cur, base, sizeof(MBStrip) * (size_t)base_n);
      for (int k = 0; k < cur_n; k++) cur_area += mb_strip_area(cur[k]);
    } else {
      cur[0] = whole;
      cur_n = 1;
      cur_area = whole_area;
    }
    long init_area = cur_area;
    int init_n = cur_n;
    if (mb_occlude_strips(f, i + 1, occl_end, scale, cur, &cur_n, &cur_area)) {
      if (cur_n == 0) return 0;
      long cur_cost = cur_area + (long)cur_n * MB_BAND_COST;
      long init_cost = init_area + (long)init_n * MB_BAND_COST;
      long whole_cost = whole_area + MB_BAND_COST;
      long cur_flat_area = 0;
      for (int k = 0; k < cur_n; k++)
        if (cur[k].flat) cur_flat_area += mb_strip_area(cur[k]);
      long cmp_cost = cur_flat_area > 0 ? init_cost : (init_cost < whole_cost ? init_cost : whole_cost);
      if (cur_cost < cmp_cost) {
        mb_group_flat_first(cur, cur_n, out);
        return cur_n;
      }
    }
  }
  if (base_n >= 0) {
    if (base_n > 0) memcpy(out, base, sizeof(MBStrip) * (size_t)base_n);
    return base_n;
  }
  return -1;
}

static int mb_bands(const float *f, int32_t i, int32_t count, float scale, MBStrip to, MBStrip out[MB_STRIPS]) {
  return mb_bands_in(f, i, count, count, scale, to, out);
}
