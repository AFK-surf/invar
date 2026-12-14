// Unit tests for packages/host/native/bands.h:
// Verifies strip/piece splitting safely handles tailed bubbles (a[23] == -1/-2 with a[21..22] == 0)
// and filled+bordered rects (positive and negative cutout borders) without clipping protruding tails
// or border curves, while adaptive-ink instances, hollow tailed rings, and shadows with a[23] < 0 draw whole.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bands.h"

static int g_failures = 0;

static void check(int cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    g_failures++;
  }
}

static void init_inst(float *a, float x, float y, float w, float h, float kind) {
  memset(a, 0, MB_BAND_INST * sizeof(float));
  a[0] = x;
  a[1] = y;
  a[2] = w;
  a[3] = h;
  a[4] = 18.0f;   // base corner radius
  a[5] = kind;
  a[8] = 0.2f;
  a[9] = 0.4f;
  a[10] = 0.8f;
  a[11] = 1.0f;   // opaque fill
  a[16] = 0.0f;
  a[17] = 0.0f;
  a[18] = 1000.0f;
  a[19] = 1000.0f;
  a[36] = 18.0f;  // per-corner radii (tl, tr, br, bl) read by mb_inside / mb_pieces
  a[37] = 18.0f;
  a[38] = 18.0f;
  a[39] = 18.0f;
}

static void test_plain_rect_pieces(void) {
  float inst[MB_BAND_INST];
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS];
  int n = mb_bands(inst, 0, 1, 2.0f, to, out);
  int flat_count = 0;
  for (int i = 0; i < n; i++) {
    if (out[i].flat) flat_count++;
  }
  check(n > 0, "large plain kind==0 rect should split into pieces");
  check(flat_count > 0, "large plain kind==0 rect should emit flat middle pieces");
}

static void verify_tail_bubble_pieces(const float *inst, float scale, int tail_corner, const char *label) {
  MBStrip to = mb_strip(0, 0, 4000, 4000);
  MBStrip out[MB_STRIPS];
  int n = mb_bands(inst, 0, 1, scale, to, out);
  check(n > 0, label);
  if (n <= 0) return;

  MBStrip whole = mb_whole(inst, 0, scale, to);
  int want_x0 = (int)floorf((inst[0] - 9.0f) * scale);
  int want_y0 = (int)floorf((inst[1] - 9.0f) * scale);
  int want_x1 = (int)ceilf((inst[0] + inst[2] + 9.0f) * scale);
  int want_y1 = (int)ceilf((inst[1] + inst[3] + 9.0f) * scale);
  check(whole.x0 <= want_x0 && whole.y0 <= want_y0 && whole.x1 >= want_x1 && whole.y1 >= want_y1,
        "tailed bubble mb_whole must cover +/-9pt tail growth");

  float bw = inst[6] > 0.0f ? inst[6] : 0.0f;
  float edge_in = bw * scale + MB_BAND_MARGIN;
  float ts = fminf(fmaxf(fminf(inst[2], inst[3]) / 36.0f, 0.55f), 1.0f);
  float tail_reach = (18.0f * ts + bw) * scale + MB_BAND_MARGIN;
  float x0 = inst[0] * scale;
  float y0 = inst[1] * scale;
  float x1 = (inst[0] + inst[2]) * scale;
  float y1 = (inst[1] + inst[3]) * scale;

  long flat_area = 0;
  long total_area = 0;
  for (int i = 0; i < n; i++) {
    long a = mb_strip_area(out[i]);
    total_area += a;
    if (out[i].flat) {
      flat_area += a;
      check(out[i].x0 >= (int)ceilf(x0 + edge_in), "tailed flat strip inside left edge+border");
      check(out[i].x1 <= (int)floorf(x1 - edge_in), "tailed flat strip inside right edge+border");
      check(out[i].y0 >= (int)ceilf(y0 + edge_in), "tailed flat strip inside top edge+border");
      check(out[i].y1 <= (int)floorf(y1 - edge_in), "tailed flat strip inside bottom edge+border");
      if (tail_corner == 2) {
        int in_tail_br = out[i].x1 > (int)floorf(x1 - tail_reach) && out[i].y1 > (int)floorf(y1 - tail_reach);
        check(!in_tail_br, "right-tailed flat strip must avoid bottom-right tail box");
      } else {
        int in_tail_bl = out[i].x0 < (int)ceilf(x0 + tail_reach) && out[i].y1 > (int)floorf(y1 - tail_reach);
        check(!in_tail_bl, "left-tailed flat strip must avoid bottom-left tail box");
      }
    }
  }
  check(total_area == mb_strip_area(whole), "tailed bubble pieces must tile whole area exactly");
  check(flat_area > 0, "tailed bubble should emit flat interior pieces");
}

static void test_tailed_bubble_pieces_and_adaptive_bypass(void) {
  float inst[MB_BAND_INST];
  MBStrip to = mb_strip(0, 0, 4000, 4000);
  MBStrip out[MB_STRIPS];

  // Right-tailed tall rounded chat bubble (260x120 @ 3x, r=18pt, a[23]==-1.0f):
  // splits into flat interior + non-flat corners/tail while preserving the full +9pt tail quad.
  init_inst(inst, 40.0f, 40.0f, 260.0f, 120.0f, 0.0f);
  check(mb_bands(inst, 0, 1, 3.0f, to, out) > 0,
        "260x120 @ 3x rounded r=18pt plain rect (a[23]==0) should split into pieces");
  inst[23] = -1.0f;
  verify_tail_bubble_pieces(inst, 3.0f, 2,
                            "260x120 @ 3x rounded r=18pt bubble with right tail (a[23]==-1) should split safely");

  // Large right-tailed & left-tailed chat bubbles (320x240 @ 2x), including bordered variant.
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  inst[23] = -1.0f;
  verify_tail_bubble_pieces(inst, 2.0f, 2,
                            "large kind==0 bubble with right tail (a[23]==-1) should split safely");

  inst[23] = -2.0f;
  verify_tail_bubble_pieces(inst, 2.0f, 3,
                            "large kind==0 bubble with left tail (a[23]==-2) should split safely");

  inst[6] = 2.0f;
  inst[15] = 0.8f;
  inst[11] = 0.65f;
  verify_tail_bubble_pieces(inst, 3.0f, 3,
                            "large translucent bordered kind==0 bubble with left tail @3x should split safely");

  // Tail bubble with a[36..39]==0 falls back to a[4], while non-tail plain rect ignores a[4].
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  inst[36] = inst[37] = inst[38] = inst[39] = 0.0f;
  inst[4] = 110.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) > 0,
        "non-tail kind==0 with a[36..39]==0 ignores a[4] and still splits into pieces");
  inst[4] = 18.0f;
  inst[23] = -1.0f;
  verify_tail_bubble_pieces(inst, 2.0f, 2,
                            "tailed bubble with only a[4] set should fall back to a[4] and split safely");

  // Small-height wide bubble hitting ts = 0.55 clamp (min(w,h)/36 < 0.55) @ 3x still splits safely.
  init_inst(inst, 20.0f, 20.0f, 960.0f, 19.5f, 0.0f);
  inst[4] = 0.0f;
  inst[36] = inst[37] = inst[38] = inst[39] = 0.0f;
  inst[23] = -1.0f;
  verify_tail_bubble_pieces(inst, 3.0f, 2,
                            "small-height wide bubble hitting ts=0.55 @3x should split safely");

  // Non-zero a[21] or a[22] with a[23]==-1 is NOT a tail bubble (adaptive bare-text); must draw whole.
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  inst[21] = 1.0f;
  inst[23] = -1.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1,
        "kind==0 with a[21]!=0 and a[23]==-1 must not split into pieces");

  // Negative adaptive bare-text / fractional / out-of-range slot 23 must also bypass flat pieces.
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  inst[23] = -0.01f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1,
        "kind==0 with negative fractional a[23] must not split into pieces");

  inst[23] = -3.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1,
        "kind==0 with a[23]==-3 must not split into pieces");

  inst[23] = -40960.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1,
        "kind==0 with packed negative bare-text a[23] must not split into pieces");
}

static void test_filled_bordered_rect_pieces(void) {
  float inst[MB_BAND_INST];
  MBStrip to = mb_strip(0, 0, 4000, 4000);
  MBStrip out[MB_STRIPS];

  // Filled rounded panel with positive border (a[11] > 0, a[6] = 3pt, a[15] = 0.9) and negative-alpha cutout border (a[15] = -0.5).
  float border_alphas[2] = {0.9f, -0.5f};
  for (int bi = 0; bi < 2; bi++) {
    init_inst(inst, 64.0f, 6.0f, 564.0f, 750.0f, 0.0f);
    inst[4] = 42.0f;
    inst[36] = inst[37] = inst[38] = inst[39] = 42.0f;
    inst[6] = 3.0f;
    inst[12] = 0.9f; inst[13] = 0.9f; inst[14] = 0.95f;
    inst[15] = border_alphas[bi];
    int n = mb_bands(inst, 0, 1, 2.0f, to, out);
    check(n > 0, "large filled+bordered kind==0 rect should split into pieces");
    if (n <= 0) continue;
    MBStrip whole = mb_whole(inst, 0, 2.0f, to);
    float edge_in = 3.0f * 2.0f + MB_BAND_MARGIN;
    long flat_area = 0, total_area = 0;
    for (int i = 0; i < n; i++) {
      long a = mb_strip_area(out[i]);
      total_area += a;
      if (out[i].flat) {
        flat_area += a;
        check(out[i].x0 >= (int)ceilf(64.0f * 2.0f + edge_in), "bordered flat strip inside left border");
        check(out[i].x1 <= (int)floorf((64.0f + 564.0f) * 2.0f - edge_in), "bordered flat strip inside right border");
        check(out[i].y0 >= (int)ceilf(6.0f * 2.0f + edge_in), "bordered flat strip inside top border");
        check(out[i].y1 <= (int)floorf((6.0f + 750.0f) * 2.0f - edge_in), "bordered flat strip inside bottom border");
      }
    }
    check(total_area == mb_strip_area(whole), "bordered rect pieces must tile whole area exactly");
    check(flat_area > mb_strip_area(whole) * 7 / 10, "bordered panel should render >70% area flat");
  }
}

static void test_border_ring_and_shadow_negative_slot23(void) {
  float inst[MB_BAND_INST];
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS];

  // Border-only ring (fill alpha == 0, border width > 0): bands normally when a[23] == 0.
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  inst[11] = 0.0f;
  inst[6] = 2.0f;
  inst[15] = 1.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) > 0,
        "large border-only kind==0 ring with a[23]==0 should band");

  inst[23] = -1.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1,
        "border-only kind==0 ring with a[23]<0 must draw whole");

  // Outer-only shadow (kind == 2, a[12] > 0.5): bands normally when a[23] == 0.
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 2.0f);
  inst[7] = 12.0f;   // blur sigma
  inst[12] = 1.0f;   // outer-only flag
  inst[13] = 0.0f;   // spread
  check(mb_bands(inst, 0, 1, 2.0f, to, out) > 0,
        "large outer-only kind==2 shadow with a[23]==0 should band");

  inst[23] = -1.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1,
        "kind==2 shadow with a[23]<0 must draw whole");
}

static void test_shadow_under_tailed_bubble_and_small_rect(void) {
  float pair[2 * MB_BAND_INST];
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS];

  // Shadow (a[23]==0) immediately followed by opaque plain rect (b[23]==0): bands normally.
  init_inst(pair, 40.0f, 40.0f, 320.0f, 240.0f, 2.0f);
  pair[7] = 12.0f;
  pair[12] = 0.0f;
  init_inst(pair + MB_BAND_INST, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  check(mb_bands(pair, 0, 2, 2.0f, to, out) > 0,
        "shadow under normal opaque rect should band its occluded interior");

  // Shadow under opaque tailed bubble (b[23]==-1/-2) or bare adaptive kind-0 (b[23]<0):
  // shadow MUST draw whole so the concave bottom-edge tail cutout cannot lose its shadow,
  // while the large tailed bubble itself splits its flat interior safely.
  pair[MB_BAND_INST + 23] = -1.0f;
  check(mb_bands(pair, 0, 2, 2.0f, to, out) == -1,
        "shadow under opaque tailed bubble must draw whole");
  check(mb_bands(pair, 1, 2, 2.0f, to, out) > 0,
        "large opaque tailed bubble itself splits flat interior safely");
  pair[MB_BAND_INST + 23] = -40960.0f;
  check(mb_bands(pair, 0, 2, 2.0f, to, out) == -1,
        "shadow under bare adaptive kind-0 must draw whole");

  // Small plain rect below MB_PIECE_COST draws whole.
  float small[MB_BAND_INST];
  init_inst(small, 40.0f, 40.0f, 20.0f, 20.0f, 0.0f);
  check(mb_bands(small, 0, 1, 1.0f, to, out) == -1,
        "small kind==0 rect below MB_PIECE_COST should draw whole");
}

static void test_rounded_clip_pieces_and_clip_out(void) {
  float inst[MB_BAND_INST];
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS];

  // Full-panel rounded rect inside matching rounded clip (rc=42, rs=1.0, 564x750 @ 2x):
  // should emit flat pieces strictly outside all 4 rounded clip corners, tiling whole cleanly.
  init_inst(inst, 64.0f, 6.0f, 564.0f, 750.0f, 0.0f);
  inst[4] = 42.0f;
  // (its square cut the panel grown by a point, its rounded shape the panel whole: scene.pion's push_box_clip)
  inst[16] = 63.0f; inst[17] = 5.0f; inst[18] = 629.0f; inst[19] = 757.0f;
  inst[60] = 64.0f; inst[61] = 6.0f; inst[62] = 628.0f; inst[63] = 756.0f;
  inst[24] = inst[25] = inst[26] = inst[27] = 42.0f;
  inst[28] = inst[29] = inst[30] = inst[31] = 1.0f;
  inst[36] = inst[37] = inst[38] = inst[39] = 42.0f;
  int n = mb_bands(inst, 0, 1, 2.0f, to, out);
  check(n > 0, "large rect with rounded clip (rc=42, rs=1.0) should split into pieces");
  long flat_area = 0, total_area = 0;
  float reach = 42.0f * 1.25f * 2.0f + MB_BAND_MARGIN;
  for (int i = 0; i < n; i++) {
    long a = mb_strip_area(out[i]);
    total_area += a;
    if (out[i].flat) {
      flat_area += a;
      // Every flat pixel must stay strictly inside clip edges by MB_BAND_MARGIN
      check(out[i].x0 >= (int)ceilf(64.0f * 2.0f + MB_BAND_MARGIN), "flat strip inside left clip edge");
      check(out[i].x1 <= (int)floorf(628.0f * 2.0f - MB_BAND_MARGIN), "flat strip inside right clip edge");
      check(out[i].y0 >= (int)ceilf(6.0f * 2.0f + MB_BAND_MARGIN), "flat strip inside top clip edge");
      check(out[i].y1 <= (int)floorf(756.0f * 2.0f - MB_BAND_MARGIN), "flat strip inside bottom clip edge");
      // Every flat strip must avoid all 4 rounded clip corner boxes
      int in_tl = out[i].x0 < (int)ceilf(64.0f * 2.0f + reach) && out[i].y0 < (int)ceilf(6.0f * 2.0f + reach);
      int in_tr = out[i].x1 > (int)floorf(628.0f * 2.0f - reach) && out[i].y0 < (int)ceilf(6.0f * 2.0f + reach);
      int in_br = out[i].x1 > (int)floorf(628.0f * 2.0f - reach) && out[i].y1 > (int)floorf(756.0f * 2.0f - reach);
      int in_bl = out[i].x0 < (int)ceilf(64.0f * 2.0f + reach) && out[i].y1 > (int)floorf(756.0f * 2.0f - reach);
      check(!in_tl && !in_tr && !in_br && !in_bl, "flat strip must avoid all 4 rounded clip corners");
    }
  }
  MBStrip whole = mb_whole(inst, 0, 2.0f, to);
  check(total_area == mb_strip_area(whole), "rounded-clip pieces must tile whole area exactly");
  check(flat_area > mb_strip_area(whole) * 7 / 10, "rounded-clip panel should render >70% area flat");

  // Positive outer rounded clip (orc > 0): still emits flat pieces avoiding both clips' corners.
  inst[40] = 64.0f; inst[41] = 6.0f; inst[42] = 628.0f; inst[43] = 756.0f;
  inst[44] = inst[45] = inst[46] = inst[47] = 24.0f;
  inst[48] = inst[49] = inst[50] = inst[51] = 0.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) > 0, "positive outer rounded clip should still split into pieces");

  // Negative outer rounded clip (clip_out, orc < 0): MUST reject flat pieces.
  inst[44] = inst[45] = inst[46] = inst[47] = -24.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1, "negative outer clip (clip_out) must not split into flat pieces");

  // Inverted square cut (c2 < c0): MUST reject flat pieces.
  inst[44] = inst[45] = inst[46] = inst[47] = 0.0f;
  inst[16] = 500.0f; inst[18] = 300.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1, "inverted square cut must not split into flat pieces");
}

static void test_circular_corners_pieces(void) {
  float inst[MB_BAND_INST];
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  inst[4] = -36.0f;
  inst[36] = inst[37] = inst[38] = inst[39] = -36.0f;
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS];
  int n = mb_bands(inst, 0, 1, 2.0f, to, out);
  check(n > 0, "circular corner box should split into flat+shader pieces");
  long total_area = 0, flat_area = 0;
  for (int i = 0; i < n; i++) {
    long a = mb_strip_area(out[i]);
    total_area += a;
    if (out[i].flat) {
      flat_area += a;
      // Flat strips must stay outside the 36pt (72px at 2x) circular corner squares (box starts at 80px, 80px)
      int in_tl = out[i].x0 < 80 + 72 && out[i].y0 < 80 + 72;
      check(!in_tl, "circular flat strip must stay outside 36pt corner square");
    }
  }
  MBStrip whole = mb_whole(inst, 0, 2.0f, to);
  check(total_area == mb_strip_area(whole), "circular pieces must tile whole area exactly");
  check(flat_area > mb_strip_area(whole) * 5 / 10, "circular box should render >50% area flat");
}

// The rows of `out` (n strips) that a hole left: at row y the columns no strip covers between x0 and x1, the widest run.
static int widest_gap(const MBStrip *out, int n, int y, int x0, int x1, int *g0, int *g1) {
  int best = 0, run = 0;
  for (int x = x0; x < x1; x++) {
    int covered = 0;
    for (int k = 0; k < n && !covered; k++)
      covered = out[k].y0 <= y && y < out[k].y1 && out[k].x0 <= x && x < out[k].x1;
    if (covered) {
      run = 0;
      continue;
    }
    run++;
    if (run > best) {
      best = run;
      *g1 = x + 1;
      *g0 = x + 1 - run;
    }
  }
  return best;
}

// A card's shadow (kind 2, outside and under it) right before the card, opaque, with a border not opaque (a cutout,
// 15 below 0, or translucent): the shadow is drawn in a ring round the card's inside less its border (there the card
// writes (col.rgb, 1) whatever its border), never inside the border itself; drawn whole where the border leaves no
// inside, where the card has an outer clip of either sign, or is cut by a turned ancestor's clip (35).
static void test_shadow_under_box_with_border_not_opaque(void) {
  float pair[2 * MB_BAND_INST];
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS];
  const float scale = 2.0f;
  float bas[2] = {-1.0f, 0.4f};
  for (int bi = 0; bi < 2; bi++) {
    float bw = bas[bi] < 0.0f ? 1.0f : 3.0f;
    init_inst(pair, 40.0f, 40.0f, 320.0f, 240.0f, 2.0f);
    pair[7] = 12.0f;
    pair[12] = 0.0f;
    float *b = pair + MB_BAND_INST;
    init_inst(b, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
    b[6] = bw;
    b[12] = 0.1f; b[13] = 0.1f; b[14] = 0.1f; b[15] = bas[bi];
    int n = mb_bands(pair, 0, 2, scale, to, out);
    check(n > 0, bi == 0 ? "shadow under opaque card with cutout border (15 < 0) should band"
                         : "shadow under opaque card with translucent border (15 = 0.4) should band");
    if (n <= 0) continue;
    MBStrip whole = mb_whole(pair, 2, scale, to);
    long area = 0;
    for (int k = 0; k < n; k++) {
      area += mb_strip_area(out[k]);
      check(out[k].x0 >= whole.x0 && out[k].x1 <= whole.x1 && out[k].y0 >= whole.y0 && out[k].y1 <= whole.y1,
            "shadow strip within its whole quad");
    }
    // (the card's inside left out: the ring, its blur 12 reaching 38 pt round the card, under half its whole quad)
    check(area * 2 < mb_strip_area(whole), "shadow ring under bordered card under half its whole quad");
    // the middle row: the hole starts past the border and the margin on both sides
    int y = (int)((40.0f + 120.0f) * scale), g0 = 0, g1 = 0;
    int gap = widest_gap(out, n, y, whole.x0, whole.x1, &g0, &g1);
    check(gap > 0, "shadow under bordered card leaves its middle row's inside out");
    check(g0 >= (int)ceilf((40.0f + bw) * scale + MB_BAND_MARGIN),
          "hole's left edge in past the card's border by the margin");
    check(g1 <= (int)floorf((40.0f + 320.0f - bw) * scale - MB_BAND_MARGIN),
          "hole's right edge in past the card's border by the margin");
    // (the same card with an opaque border: the hole is the card whole, so it reaches further out)
    b[15] = 1.0f;
    int no = mb_bands(pair, 0, 2, scale, to, out);
    int og0 = 0, og1 = 0;
    check(no > 0 && widest_gap(out, no, y, whole.x0, whole.x1, &og0, &og1) > gap,
          "an opaque border's hole is the card whole, wider than a border not opaque leaves");
    b[15] = bas[bi];

    // a border leaving no inside (room, the half of its shorter side, no more than its width): whole
    b[6] = 121.0f;
    check(mb_bands(pair, 0, 2, scale, to, out) == -1, "shadow under card whose border leaves no inside draws whole");
    b[6] = bw;
    // an outer clip cut out (negative radii, rounded exclusion), the same on the shadow and the card: whole
    for (int k = 0; k < 4; k++) pair[40 + k] = b[40 + k] = 0.0f;
    pair[40] = b[40] = 100.0f; pair[41] = b[41] = 100.0f; pair[42] = b[42] = 200.0f; pair[43] = b[43] = 200.0f;
    for (int k = 0; k < 4; k++) pair[44 + k] = b[44 + k] = -10.0f;
    check(mb_bands(pair, 0, 2, scale, to, out) == -1, "shadow under card with an outer clip cut out draws whole");
    for (int k = 0; k < 4; k++) pair[44 + k] = b[44 + k] = 10.0f;
    check(mb_bands(pair, 0, 2, scale, to, out) == -1, "shadow under card with an outer rounded clip draws whole");
    for (int k = 0; k < 8; k++) pair[40 + k] = b[40 + k] = 0.0f;
    // cut by a turned ancestor's clip (35), the same on both: whole
    pair[35] = b[35] = 1.0f;
    check(mb_bands(pair, 0, 2, scale, to, out) == -1, "shadow under card cut by a turned ancestor's clip draws whole");
    pair[35] = b[35] = 0.0f;
    check(mb_bands(pair, 0, 2, scale, to, out) > 0, "shadow under bordered card bands again once restored");
  }
}

int main(void) {
  test_plain_rect_pieces();
  test_tailed_bubble_pieces_and_adaptive_bypass();
  test_filled_bordered_rect_pieces();
  test_border_ring_and_shadow_negative_slot23();
  test_shadow_under_tailed_bubble_and_small_rect();
  test_rounded_clip_pieces_and_clip_out();
  test_circular_corners_pieces();
  test_shadow_under_box_with_border_not_opaque();
  if (g_failures > 0) {
    fprintf(stderr, "bands_test: %d FAILED\n", g_failures);
    return 1;
  }
  printf("bands_test: OK\n");
  return 0;
}
