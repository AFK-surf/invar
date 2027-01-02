// Unit tests for packages/host/native/bands.h:
// Verifies strip/piece splitting safely handles tailed bubbles (a[23] == -1/-2 with a[21..22] == 0),
// filled+bordered rects (positive and negative cutout borders), shared rounded-clip shadow holes,
// and capsule / quasi-capsule straight middles, backed by an exact corner.sl CPU per-pixel reference oracle.

#include <math.h>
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

// Exact C port of packages/host/native/corner.sl (mb_sd_box / mb_sd_clip) and mb_qpx quantization
// for verifying every carved-out and flat pixel emitted by mb_bands / mb_pieces.
static float ref_clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }

static float ref_smoothness(float r, float room) {
  return r <= 0.0f ? 0.0f : ref_clampf((room - r) / (0.25f * r), 0.0f, 1.0f);
}

static float ref_capsule_room(float ha, float rr) {
  return fminf((ha - rr) / (0.4f * rr), 1.0f);
}

static float ref_capsule_ease(float u, float k) {
  float u0 = 1.0f - 0.675f * k;
  float u1 = 1.0f + 0.4f * k;
  if (k <= 0.0f || u <= u0 || u >= u1) return 0.0f;
  float h = u1 - u0;
  float t = (u - u0) / h;
  float t2 = t * t, t3 = t2 * t, t4 = t3 * t;
  float m = 1.0f - t, m2 = m * m;
  float s = sqrtf(u0 * (2.0f - u0));
  float v = 1.0f - u0;
  float s3 = s * s * s;
  float c0 = 1.0f - s;
  float c1 = -v / s * h;
  float c2 = h * h / s3;
  float c3 = -3.0f * v * h * h * h / (s3 * s * s);
  float w0 = 1.0f - t4 * (35.0f - 84.0f * t + 70.0f * t2 - 20.0f * t3);
  float w1 = t - t4 * (20.0f - 45.0f * t + 36.0f * t2 - 10.0f * t3);
  float w2 = (t2 - t4 * (10.0f - 20.0f * t + 15.0f * t2 - 4.0f * t3)) / 2.0f;
  float w3 = (t3 - t4 * (4.0f - 6.0f * t + 4.0f * t2 - t3)) / 6.0f;
  float eased = c0 * w0 + c1 * w1 + c2 * w2 + c3 * w3 + k * k * sqrtf(k) * t4 * m2 * m2;
  float circ = u < 1.0f ? 1.0f - sqrtf(u * (2.0f - u)) : 0.0f;
  return eased - circ;
}

static float ref_corner_shape(float px, float py, float hx, float hy, float r, float s, float band) {
  float R = fminf(r * (1.0f + 0.25f * s), fminf(hx, hy));
  float qx = fabsf(px) - hx + R;
  float qy = fabsf(py) - hy + R;
  float mx = fmaxf(qx, 0.0f);
  float my = fmaxf(qy, 0.0f);
  float l = sqrtf(mx * mx + my * my);
  if (s <= 0.0f || fminf(mx, my) <= 0.0f || l <= R - band || l >= 1.107f * R + band)
    return l + fminf(fmaxf(qx, qy), 0.0f) - R;
  float hi = fmaxf(mx, my);
  float t = fminf(mx, my) / hi;
  if (s >= 1.0f) {
    float A = 1.0000098f + t * (-0.00106380035f + t * (0.0390446602f + t * (1.21491043f + t * (-1.49650831f + t * (1.90947795f + t * (-2.77580972f + t * (2.11536546f + t * -0.591224537f)))))));
    float B = 1.00001404f + t * (-0.00136262193f + t * (0.039570688f + t * (0.648050719f + t * (-0.725922772f + t * (0.327888394f + t * (-0.914717465f + t * (1.13728689f + t * -0.403984265f)))))));
    return hi * A - R * B;
  }
  float n = 2.0f + 0.8284271247461903f * s;
  float tn1 = powf(t, n - 1.0f);
  float tn = tn1 * t;
  float u = powf(1.0f + tn, 1.0f / n);
  return (hi * u - R) * (1.0f + tn) / (u * sqrtf(1.0f + tn1 * tn1));
}

static float ref_capsule_tail(float along, float across, float ha, float hc, float rr) {
  float k = ref_capsule_room(ha, rr);
  float tight = 1.0f - ref_smoothness(rr, hc);
  if (k <= 0.0f || tight <= 0.0f) return 0.0f;
  float e = ref_capsule_ease((ha - along) / rr, k);
  if (e == 0.0f) return 0.0f;
  float qa = along - ha + rr;
  float qc = across - hc + rr;
  float ma = fmaxf(qa, 0.0f);
  float mc = fmaxf(qc, 0.0f);
  float l = sqrtf(ma * ma + mc * mc);
  float n = l > 0.0f ? mc / l : (qc >= qa ? 1.0f : 0.0f);
  return tight * e * rr * n;
}

static float ref_sd_corner(float px, float py, float hx, float hy, float r, float s, float band) {
  if (s < 0.0f) return ref_corner_shape(px, py, hx, hy, r, 0.0f, band);
  float d = ref_corner_shape(px, py, hx, hy, r, s, band);
  float rr = fminf(r * (1.0f + 0.25f * s), fminf(hx, hy));
  if (s >= 1.0f || rr <= 0.0f) return d;
  float ax = fabsf(px), ay = fabsf(py);
  return d + (1.0f - s) * (ref_capsule_tail(ax, ay, hx, hy, rr) + ref_capsule_tail(ay, ax, hy, hx, rr));
}

static float ref_corner_of(float px, float py, const float r[4]) {
  return px < 0.0f ? (py < 0.0f ? r[0] : r[3]) : (py < 0.0f ? r[1] : r[2]);
}

static float ref_clip_corner(float px, float py, float kx, float ky, float ix, float iy,
                             float hx, float hy, float r, float s, float band) {
  float R = r * (1.0f + 0.25f * fmaxf(s, 0.0f));
  float hvx = fmaxf(hx, R), hvy = fmaxf(hy, R);
  float rx = fmaxf(hvx - (px - kx) * ix, 0.0f);
  float ry = fmaxf(hvy - (py - ky) * iy, 0.0f);
  return ref_sd_corner(rx, ry, hvx, hvy, r, s, band);
}

static float ref_sd_clip(float px, float py, const float c[4], const float r[4], const float s[4], float band) {
  float hx = fmaxf((c[2] - c[0]) * 0.5f, 0.0f);
  float hy = fmaxf((c[3] - c[1]) * 0.5f, 0.0f);
  float qx = fabsf(px - (c[0] + hx)) - hx;
  float qy = fabsf(py - (c[1] + hy)) - hy;
  float mx = fmaxf(qx, 0.0f), my = fmaxf(qy, 0.0f);
  float d = sqrtf(mx * mx + my * my) + fminf(fmaxf(qx, qy), 0.0f);
  float tlx = px - c[0], tly = py - c[1];
  float brx = c[2] - px, bry = c[3] - py;
  if (r[0] > 0.0f) {
    float l = r[0] * (s[0] < 0.0f ? 1.0f : (s[0] >= 1.0f ? 1.25f : 1.75f));
    if (tlx < l && tly < l) d = fmaxf(d, ref_clip_corner(px, py, c[0], c[1], 1.0f, 1.0f, hx, hy, r[0], s[0], band));
  }
  if (r[1] > 0.0f) {
    float l = r[1] * (s[1] < 0.0f ? 1.0f : (s[1] >= 1.0f ? 1.25f : 1.75f));
    if (brx < l && tly < l) d = fmaxf(d, ref_clip_corner(px, py, c[2], c[1], -1.0f, 1.0f, hx, hy, r[1], s[1], band));
  }
  if (r[2] > 0.0f) {
    float l = r[2] * (s[2] < 0.0f ? 1.0f : (s[2] >= 1.0f ? 1.25f : 1.75f));
    if (brx < l && bry < l) d = fmaxf(d, ref_clip_corner(px, py, c[2], c[3], -1.0f, -1.0f, hx, hy, r[2], s[2], band));
  }
  if (r[3] > 0.0f) {
    float l = r[3] * (s[3] < 0.0f ? 1.0f : (s[3] >= 1.0f ? 1.25f : 1.75f));
    if (tlx < l && bry < l) d = fmaxf(d, ref_clip_corner(px, py, c[0], c[3], 1.0f, -1.0f, hx, hy, r[3], s[3], band));
  }
  return d;
}

static float ref_sd_box(float px, float py, float hx, float hy, float r, float band) {
  float room = fminf(hx, hy);
  if (r < 0.0f) return ref_sd_corner(px, py, hx, hy, fminf(-r, room), -1.0f, band);
  float rr = fminf(r, room);
  return ref_sd_corner(px, py, hx, hy, rr, ref_smoothness(rr, room), band);
}

static float ref_qpx(float c, float s) {
  float p = c * s;
  if (!(s >= 1.0e-3f && s <= 1.0e4f && fabsf(p) <= 200000.0f)) return p;
  return floorf(p * 64.0f + 0.5f) / 64.0f;
}

static void init_rc_inst(float *a, float x, float y, float w, float h, float r, float kind) {
  memset(a, 0, MB_BAND_INST * sizeof(float));
  a[0] = x; a[1] = y; a[2] = w; a[3] = h; a[4] = r; a[5] = kind;
  a[8] = 0.2f; a[9] = 0.4f; a[10] = 0.8f; a[11] = 1.0f;
  a[16] = 0.0f; a[17] = 0.0f; a[18] = 1000.0f; a[19] = 1000.0f;
  a[36] = a[37] = a[38] = a[39] = r;
}

static void set_rounded_clip(float *a, float x0, float y0, float x1, float y1,
                             float rc0, float rc1, float rc2, float rc3,
                             float rs0, float rs1, float rs2, float rs3) {
  a[16] = x0 - 1.0f; a[17] = y0 - 1.0f; a[18] = x1 + 1.0f; a[19] = y1 + 1.0f;
  a[24] = rc0; a[25] = rc1; a[26] = rc2; a[27] = rc3;
  a[28] = rs0; a[29] = rs1; a[30] = rs2; a[31] = rs3;
  a[60] = x0; a[61] = y0; a[62] = x1; a[63] = y1;
}

static long sum_strip_area(const MBStrip *out, int n) {
  long area = 0;
  for (int i = 0; i < n; i++) area += mb_strip_area(out[i]);
  return area;
}

static int strips_non_overlapping(const MBStrip *out, int n) {
  for (int i = 0; i < n; i++) {
    for (int j = i + 1; j < n; j++) {
      if (mb_strip_area(mb_strip_meet(out[i], out[j])) > 0) return 0;
    }
  }
  return 1;
}

static long g_oracle_pixels = 0;
static int g_oracle_violations = 0;

static void check_oracle_pixel(const float *box, float up, float border_in, int check_rclip,
                               int rclip_snorm_zero, float fpx, float fpy, float scale, const char *label) {
  // Match shader's unquantized rect origin and quantized clip_cover_px evaluation.
  float bx = box[0];
  float by = box[1] - up;
  float hx = box[2] * 0.5f, hy = box[3] * 0.5f;
  float qx = fpx / scale - (bx + hx);
  float qy = fpy / scale - (by + hy);
  float rr[4] = {box[36], box[37], box[38], box[39]};
  float rad = ref_corner_of(qx, qy, rr);
  float band = 1.0f + 2.0f / scale + (box[6] > 0.0f ? box[6] : 0.0f);
  float d_box = ref_sd_box(qx, qy, hx, hy, rad, band);
  float limit_box = -(border_in + 0.5f / scale);
  int bad = !(d_box <= limit_box);
  float d_clip = -1.0f;
  if (check_rclip) {
    float cx0 = ref_qpx(box[60], scale), cy0 = ref_qpx(box[61], scale);
    float cx1 = ref_qpx(box[62], scale), cy1 = ref_qpx(box[63], scale);
    float c[4] = {0.0f, 0.0f, (cx1 - cx0) / scale, (cy1 - cy0) / scale};
    float rc[4] = {box[24], box[25], box[26], box[27]};
    float rs[4] = {box[28], box[29], box[30], box[31]};
    if (rclip_snorm_zero) {
      for (int k = 0; k < 4; k++)
        if (rs[k] < 0.0f && rs[k] > -0.5f) rs[k] = 0.0f;
    }
    d_clip = ref_sd_clip((fpx - cx0) / scale, (fpy - cy0) / scale, c, rc, rs, 1.0f + 2.0f / scale);
    if (!(d_clip <= -0.5f / scale)) bad = 1;
  }
  g_oracle_pixels++;
  if (bad) {
    if (g_oracle_violations < 5) {
      fprintf(stderr, "FAIL ORACLE [%s] scale=%.3f px=(%.1f,%.1f) d_box=%.6f limit=%.6f d_clip=%.6f\n",
              label, scale, fpx, fpy, d_box, limit_box, d_clip);
    }
    g_oracle_violations++;
    g_failures++;
  }
}

typedef struct { int x0, x1; } XSpan;

static int cmp_xspan(const void *a, const void *b) {
  const XSpan *sa = (const XSpan *)a, *sb = (const XSpan *)b;
  return (sa->x0 > sb->x0) - (sa->x0 < sb->x0);
}

static void oracle_verify_bands(const float *f, int32_t i, int32_t count, float scale, MBStrip to,
                                int want_bands, const char *label) {
  MBStrip out[MB_STRIPS];
  int n = mb_bands(f, i, count, scale, to, out);
  if (want_bands) check(n > 0, label);
  if (n < 0) return;

  const float *a = f + (size_t)i * MB_BAND_INST;
  int kind = (int)(a[5] + 0.5f);
  MBStrip whole = mb_whole(a, kind, scale, to);
  check(strips_non_overlapping(out, n), label);
  for (int k = 0; k < n; k++) {
    check(out[k].x0 >= whole.x0 && out[k].x1 <= whole.x1 &&
          out[k].y0 >= whole.y0 && out[k].y1 <= whole.y1, label);
  }

  if (kind == 0 && a[11] > 0.0f) {
    // mb_pieces: strips must tile whole exactly; every flat pixel must satisfy oracle.
    check(sum_strip_area(out, n) == mb_strip_area(whole), label);
    float bw = a[6] > 0.0f ? a[6] : 0.0f;
    int has_rc = (a[24] > 0.0f || a[25] > 0.0f || a[26] > 0.0f || a[27] > 0.0f);
    for (int k = 0; k < n; k++) {
      if (!out[k].flat) continue;
      for (int y = out[k].y0; y < out[k].y1; y++) {
        for (int x = out[k].x0; x < out[k].x1; x++) {
          check_oracle_pixel(a, 0.0f, bw, has_rc, 0, (float)x + 0.5f, (float)y + 0.5f, scale, label);
        }
      }
    }
  } else {
    // Carved-out hole: every pixel in `whole` NOT covered by any strip must satisfy oracle (including n == 0).
    const float *box = (kind == 2 && a[12] >= -0.5f && a[12] <= 0.5f) ? (a + MB_BAND_INST) : a;
    float up = (kind == 2 && a[12] > 0.5f) ? a[13] : 0.0f;
    float border_in = (kind == 2 && a[12] >= -0.5f && a[12] <= 0.5f)
        ? ((box[6] > 0.0f && box[15] != 1.0f) ? box[6] : 0.0f)
        : (kind == 0 ? a[6] : 0.0f);
    int has_rc = (kind == 2 && a[12] >= -0.5f && a[12] <= 0.5f) &&
                 (box[24] > 0.0f || box[25] > 0.0f || box[26] > 0.0f || box[27] > 0.0f);
    int snorm_zero = 0;
    if (has_rc) {
      for (int k = 0; k < 4; k++)
        if (box[28 + k] < 0.0f && box[28 + k] > -0.5f) snorm_zero = 1;
    }
    float sq0 = ref_qpx(box[16], scale), sq1 = ref_qpx(box[17], scale);
    float sq2 = ref_qpx(box[18], scale), sq3 = ref_qpx(box[19], scale);
    XSpan spans[MB_STRIPS];
    for (int y = whole.y0; y < whole.y1; y++) {
      int ns = 0;
      for (int k = 0; k < n; k++) {
        if (out[k].y0 <= y && y < out[k].y1) {
          spans[ns].x0 = out[k].x0;
          spans[ns].x1 = out[k].x1;
          ns++;
        }
      }
      if (ns > 1) qsort(spans, (size_t)ns, sizeof(XSpan), cmp_xspan);
      int cur = whole.x0;
      for (int s = 0; s <= ns; s++) {
        int end = (s < ns) ? spans[s].x0 : whole.x1;
        for (int x = cur; x < end; x++) {
          float fpx = (float)x + 0.5f, fpy = (float)y + 0.5f;
          if (fpx < sq0 || fpy < sq1 || fpx > sq2 || fpy > sq3) continue;
          check_oracle_pixel(box, up, border_in, has_rc, snorm_zero, fpx, fpy, scale, label);
        }
        if (s < ns && spans[s].x1 > cur) cur = spans[s].x1;
      }
    }
  }
}

static void oracle_verify_occluded(const float *f, int32_t i, int32_t count, int32_t occl_end,
                                   float scale, MBStrip to, const char *label);

static void test_692_overdraw_and_negatives(void) {
  const float scale = 2.25f;
  MBStrip to = mb_strip(0, 0, (int)ceilf(692.0f * scale), (int)ceilf(763.0f * scale));
  float pair[2 * MB_BAND_INST], inst[MB_BAND_INST];
  MBStrip out[MB_STRIPS];

  // Control 1: plain card shadow (480x288@2.25 r=16) without rounded clip (<20% area).
  init_rc_inst(pair, 100.0f, 200.0f, 480.0f, 288.0f, 16.0f, 2.0f);
  pair[7] = 4.0f; pair[12] = 0.0f;
  init_rc_inst(pair + MB_BAND_INST, 100.0f, 200.0f, 480.0f, 288.0f, 16.0f, 0.0f);
  int nc1 = mb_bands(pair, 0, 2, scale, to, out);
  check(nc1 > 0 && sum_strip_area(out, nc1) * 5 < mb_strip_area(mb_whole(pair, 2, scale, to)),
        "Control-1 plain 480x288@2.25 shadow bands <20%");

  // Red-1: shadow+opaque card (614.2x168.9@2.25 r=26) under shared rounded clip rc=15.78, rs=1.0.
  const float cx0 = 64.0f, cy0 = 6.2f, cx1 = 686.2f, cy1 = 756.9f, cr = 15.78f;
  init_rc_inst(pair, 68.0f, 548.0f, 614.2f, 168.9f, 26.0f, 2.0f);
  pair[7] = 1.0f; pair[12] = 0.0f;
  set_rounded_clip(pair, cx0, cy0, cx1, cy1, cr, cr, cr, cr, 1.0f, 1.0f, 1.0f, 1.0f);
  float *b = pair + MB_BAND_INST;
  init_rc_inst(b, 68.0f, 548.0f, 614.2f, 168.9f, 26.0f, 0.0f);
  set_rounded_clip(b, cx0, cy0, cx1, cy1, cr, cr, cr, cr, 1.0f, 1.0f, 1.0f, 1.0f);
  check(mb_cut_alike(pair, b) == 1, "Red-1 precondition mb_cut_alike == 1");
  int nr1 = mb_bands(pair, 0, 2, scale, to, out);
  long sr1 = nr1 > 0 ? sum_strip_area(out, nr1) : mb_strip_area(mb_whole(pair, 2, scale, to));
  check(nr1 > 0 && sr1 < 150000L, "Red-1 rounded-clip shadow bands <0.150 MP");
  oracle_verify_bands(pair, 0, 2, scale, to, 1, "Red-1-oracle");

  // Negative controls for Red-1 single-instance shadow-under-next-box path (mb_cut_alike == 0):
  // With occl_end == 1 (cross-instance occlusion off), must strictly return -1.
  // With cross-instance occlusion enabled (count == 2), `b` itself is a valid opaque kind-0 occluder
  // whose own clip is strictly enforced, so carving `pair` inside `b`'s guaranteed region is exact.
  b[24] = b[25] = b[26] = b[27] = 12.0f;
  check(mb_cut_alike(pair, b) == 0 && mb_bands_in(pair, 0, 2, 1, scale, to, out) == -1,
        "Red-1 neg: mismatched rounded clip radii (single-instance gate)");
  oracle_verify_occluded(pair, 0, 2, 2, scale, to, "Red-1-mismatched-rc-cross-occl");
  b[24] = b[25] = b[26] = b[27] = 0.0f; b[28] = b[29] = b[30] = b[31] = 0.0f;
  check(mb_cut_alike(pair, b) == 0 && mb_bands_in(pair, 0, 2, 1, scale, to, out) == -1,
        "Red-1 neg: clipped shadow with unclipped card (single-instance gate)");
  oracle_verify_occluded(pair, 0, 2, 2, scale, to, "Red-1-unclipped-card-cross-occl");
  set_rounded_clip(b, cx0, cy0, cx1, cy1, cr, cr, cr, cr, 1.0f, 1.0f, 1.0f, 1.0f);
  b[32] = 0.25f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: rotation on card only");
  pair[32] = 0.25f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: matching rotation on both");
  pair[32] = b[32] = 0.0f;
  pair[35] = b[35] = 1.0f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: external clip from rotated ancestor");
  pair[35] = b[35] = 0.0f;
  pair[40] = b[40] = cx0; pair[41] = b[41] = cy0; pair[42] = b[42] = cx1; pair[43] = b[43] = cy1;
  pair[44] = pair[45] = pair[46] = pair[47] = b[44] = b[45] = b[46] = b[47] = 10.0f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: positive outer clip");
  pair[44] = pair[45] = pair[46] = pair[47] = b[44] = b[45] = b[46] = b[47] = -10.0f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: negative outer clip");
  for (int k = 40; k < 48; k++) pair[k] = b[k] = 0.0f;
  pair[53] = b[53] = 10.0f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: fade b[53]");
  pair[53] = b[53] = 0.0f; pair[55] = b[55] = 10.0f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: fade b[55]");
  pair[55] = b[55] = 0.0f; pair[57] = b[57] = 10.0f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: fade b[57]");
  pair[57] = b[57] = 0.0f; pair[59] = b[59] = 10.0f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: fade b[59]");
  pair[59] = b[59] = 0.0f;
  b[20] = 1.0f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: b[20]!=0");
  b[20] = 0.0f; b[11] = 0.9f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: b[11]!=1");
  b[11] = 1.0f; b[22] = 1.0f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: b[22]>0");
  b[22] = 0.0f; b[23] = -1.0f;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: b[23]<0");
  b[23] = 0.0f;
  pair[60] = b[60] = cx1; pair[62] = b[62] = cx0;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: inverted rounded clip");
  pair[60] = b[60] = NAN; pair[62] = b[62] = cx1;
  check(mb_bands(pair, 0, 2, scale, to, out) == -1, "Red-1 neg: NaN rounded clip");

  // Red-2a/2b/2c: capsule 614.2x52@2.25 r=26.
  const float x = 40.0f, y = 100.0f, w = 614.2f, h = 52.0f, r = 26.0f;
  init_rc_inst(pair, x, y, w, h, r, 2.0f);
  pair[7] = 4.0f; pair[12] = 0.0f;
  init_rc_inst(pair + MB_BAND_INST, x, y, w, h, r, 0.0f);
  int na = mb_bands(pair, 0, 2, scale, to, out);
  check(na > 0 && sum_strip_area(out, na) < mb_strip_area(mb_whole(pair, 2, scale, to)),
        "Red-2a capsule shadow+fill bands");
  oracle_verify_bands(pair, 0, 2, scale, to, 1, "Red-2a-oracle");

  init_rc_inst(inst, x, y, w, h, r, 0.0f);
  inst[11] = 0.0f; inst[6] = 0.89f; inst[15] = 1.0f;
  int nb = mb_bands(inst, 0, 1, scale, to, out);
  check(nb > 0 && sum_strip_area(out, nb) < mb_strip_area(mb_whole(inst, 0, scale, to)),
        "Red-2b capsule hollow border bands");
  oracle_verify_bands(inst, 0, 1, scale, to, 1, "Red-2b-oracle");

  init_rc_inst(inst, x, y, w, h, r, 0.0f);
  int nc = mb_bands(inst, 0, 1, scale, to, out);
  int flat = 0;
  for (int i = 0; i < nc; i++) if (out[i].flat) flat++;
  check(nc > 0 && flat >= 1, "Red-2c capsule solid fill emits flat");
  oracle_verify_bands(inst, 0, 1, scale, to, 1, "Red-2c-oracle");

  // Negative controls: pure circle 52x52 r=26 and short capsules (long_half < 1.4 * room).
  float neg_geoms[4][3] = {
    {52.0f, 52.0f, 26.0f},  // pure circle
    {72.0f, 52.0f, 26.0f},  // horizontal short capsule (36 < 36.4)
    {52.0f, 72.0f, 26.0f},  // vertical short capsule (36 < 36.4)
    {60.0f, 52.0f, 21.0f},  // short quasi-capsule (30 < 1.4*room=36.4, though 30 >= 1.4*21=29.4)
  };
  for (int gi = 0; gi < 4; gi++) {
    float nw = neg_geoms[gi][0], nh = neg_geoms[gi][1], nr = neg_geoms[gi][2];
    init_rc_inst(pair, x, y, nw, nh, nr, 2.0f);
    pair[7] = 4.0f; pair[12] = 0.0f;
    init_rc_inst(pair + MB_BAND_INST, x, y, nw, nh, nr, 0.0f);
    check(mb_bands(pair, 0, 2, scale, to, out) == -1, "short capsule/circle shadow+fill returns -1");
    init_rc_inst(inst, x, y, nw, nh, nr, 0.0f);
    inst[11] = 0.0f; inst[6] = 0.89f; inst[15] = 1.0f;
    check(mb_bands(inst, 0, 1, scale, to, out) == -1, "short capsule/circle hollow border returns -1");
    init_rc_inst(inst, x, y, nw, nh, nr, 0.0f);
    check(mb_bands(inst, 0, 1, scale, to, out) == -1, "short capsule/circle solid fill returns -1");
  }
}

static void test_pixel_oracle_matrix(void) {
  const float scales[6] = {1.0f, 2.0f, 2.25f, 2.625f, 2.75f, 3.0f};
  float pair[2 * MB_BAND_INST], inst[MB_BAND_INST];

  for (int si = 0; si < 6; si++) {
    float sc = scales[si];
    MBStrip to = mb_strip(0, 0, (int)ceilf(900.0f * sc), (int)ceilf(900.0f * sc));

    // Horizontal & vertical capsules + quasi-capsules (0 < s < 1).
    float cap_r[4] = {26.0f, 25.8f, 22.0f, 20.9f};
    for (int ri = 0; ri < 4; ri++) {
      float r = cap_r[ri];
      // Horizontal
      init_rc_inst(pair, 40.0f, 100.0f, 614.2f, 52.0f, r, 2.0f);
      pair[7] = 4.0f; pair[12] = 0.0f;
      init_rc_inst(pair + MB_BAND_INST, 40.0f, 100.0f, 614.2f, 52.0f, r, 0.0f);
      oracle_verify_bands(pair, 0, 2, sc, to, sc >= 2.0f, "h-capsule-shadow");
      init_rc_inst(inst, 40.0f, 100.0f, 614.2f, 52.0f, r, 0.0f);
      inst[11] = 0.0f; inst[6] = 0.89f; inst[15] = 1.0f;
      oracle_verify_bands(inst, 0, 1, sc, to, 0, "h-capsule-hollow");
      init_rc_inst(inst, 40.0f, 100.0f, 614.2f, 52.0f, r, 0.0f);
      oracle_verify_bands(inst, 0, 1, sc, to, sc >= 2.25f, "h-capsule-fill");

      // Vertical
      init_rc_inst(pair, 100.0f, 40.0f, 52.0f, 614.2f, r, 2.0f);
      pair[7] = 4.0f; pair[12] = 0.0f;
      init_rc_inst(pair + MB_BAND_INST, 100.0f, 40.0f, 52.0f, 614.2f, r, 0.0f);
      oracle_verify_bands(pair, 0, 2, sc, to, sc >= 2.0f, "v-capsule-shadow");
      init_rc_inst(inst, 100.0f, 40.0f, 52.0f, 614.2f, r, 0.0f);
      inst[11] = 0.0f; inst[6] = 0.89f; inst[15] = 1.0f;
      oracle_verify_bands(inst, 0, 1, sc, to, 0, "v-capsule-hollow");
      init_rc_inst(inst, 100.0f, 40.0f, 52.0f, 614.2f, r, 0.0f);
      // At 2.25x the vertical 9-piece split has 137182 flat px < 9 * MB_PIECE_COST (147456); splits from 2.625x up.
      oracle_verify_bands(inst, 0, 1, sc, to, sc >= 2.625f, "v-capsule-fill");
    }

    // Asymmetric 4-corner capsules (horizontal & vertical).
    float asym[3][4] = {
      {26.0f, 0.0f, -20.0f, 10.0f},
      {0.0f, 22.0f, 26.0f, -15.0f},
      {24.0f, 18.0f, 0.0f, 26.0f},
    };
    for (int ai = 0; ai < 3; ai++) {
      init_rc_inst(pair, 40.0f, 100.0f, 614.2f, 52.0f, 0.0f, 2.0f);
      pair[7] = 4.0f; pair[12] = 0.0f;
      init_rc_inst(pair + MB_BAND_INST, 40.0f, 100.0f, 614.2f, 52.0f, 0.0f, 0.0f);
      for (int c = 0; c < 4; c++) pair[36 + c] = pair[MB_BAND_INST + 36 + c] = asym[ai][c];
      oracle_verify_bands(pair, 0, 2, sc, to, sc >= 2.0f, "asym-h-capsule-shadow");
      init_rc_inst(inst, 40.0f, 100.0f, 614.2f, 52.0f, 0.0f, 0.0f);
      for (int c = 0; c < 4; c++) inst[36 + c] = asym[ai][c];
      oracle_verify_bands(inst, 0, 1, sc, to, 0, "asym-h-capsule-fill");

      init_rc_inst(pair, 100.0f, 40.0f, 52.0f, 614.2f, 0.0f, 2.0f);
      pair[7] = 4.0f; pair[12] = 0.0f;
      init_rc_inst(pair + MB_BAND_INST, 100.0f, 40.0f, 52.0f, 614.2f, 0.0f, 0.0f);
      for (int c = 0; c < 4; c++) pair[36 + c] = pair[MB_BAND_INST + 36 + c] = asym[ai][c];
      oracle_verify_bands(pair, 0, 2, sc, to, sc >= 2.0f, "asym-v-capsule-shadow");
    }

    // Shared rounded-clip shadow scenarios:
    struct {
      float bx, by, bw, bh, br;
      float rc[4], rs[4];
      float border_w, border_a;
      const char *name;
    } rcases[7] = {
      // Straight middle band (Red-1)
      {68.0f, 548.0f, 614.2f, 168.9f, 26.0f, {15.78f, 15.78f, 15.78f, 15.78f}, {1, 1, 1, 1}, 0, 0, "rc-mid"},
      // Pressed against TL and BR rounded clip corner boxes
      {64.0f, 6.2f, 622.2f, 750.7f, 16.0f, {40.0f, 40.0f, 40.0f, 40.0f}, {1, 1, 1, 1}, 0, 0, "rc-corner-hug"},
      // Overhanging outside clip rect on left and bottom
      {40.0f, 500.0f, 670.0f, 300.0f, 20.0f, {30.0f, 30.0f, 30.0f, 30.0f}, {1, 1, 1, 1}, 0, 0, "rc-overhang"},
      // Negative smoothness (circular clip)
      {64.0f, 6.2f, 622.2f, 750.7f, 12.0f, {48.0f, 48.0f, 48.0f, 48.0f}, {-1, -1, -1, -1}, 0, 0, "rc-circular"},
      // Semi-smooth clip (0.5 and 0.0 -> 1.75x reach)
      {64.0f, 6.2f, 622.2f, 750.7f, 12.0f, {40.0f, 40.0f, 40.0f, 40.0f}, {0.5f, 0.0f, 0.5f, 0.0f}, 0, 0, "rc-semi"},
      // Asymmetric clip corners + translucent border
      {64.0f, 6.2f, 622.2f, 750.7f, 12.0f, {40.0f, 0.0f, 20.0f, 60.0f}, {1.0f, 0.0f, 0.5f, -1.0f}, 3.0f, 0.4f, "rc-asym-border"},
      // Rounded clip + capsule card
      {68.0f, 120.0f, 614.2f, 52.0f, 26.0f, {30.0f, 30.0f, 30.0f, 30.0f}, {1, 1, 1, 1}, 0, 0, "rc-capsule"},
    };
    for (int ci = 0; ci < 7; ci++) {
      init_rc_inst(pair, rcases[ci].bx, rcases[ci].by, rcases[ci].bw, rcases[ci].bh, rcases[ci].br, 2.0f);
      pair[7] = 8.0f; pair[12] = 0.0f;
      set_rounded_clip(pair, 64.0f, 6.2f, 686.2f, 756.9f,
                       rcases[ci].rc[0], rcases[ci].rc[1], rcases[ci].rc[2], rcases[ci].rc[3],
                       rcases[ci].rs[0], rcases[ci].rs[1], rcases[ci].rs[2], rcases[ci].rs[3]);
      float *b = pair + MB_BAND_INST;
      init_rc_inst(b, rcases[ci].bx, rcases[ci].by, rcases[ci].bw, rcases[ci].bh, rcases[ci].br, 0.0f);
      b[6] = rcases[ci].border_w;
      b[12] = 0.1f; b[13] = 0.2f; b[14] = 0.3f; b[15] = rcases[ci].border_a;
      set_rounded_clip(b, 64.0f, 6.2f, 686.2f, 756.9f,
                       rcases[ci].rc[0], rcases[ci].rc[1], rcases[ci].rc[2], rcases[ci].rc[3],
                       rcases[ci].rs[0], rcases[ci].rs[1], rcases[ci].rs[2], rcases[ci].rs[3]);
      oracle_verify_bands(pair, 0, 2, sc, to, 1, rcases[ci].name);
    }
  }
  // P1-1 regressions: clip cuts hole so hole.y0 + m + rTop > hBottom (or mirrored bottom),
  // previously letting mTop/mBottom escape [hTop, hBottom] and overlap the tail band.
  {
    float *b = pair + MB_BAND_INST;
    MBStrip rto = mb_strip(0, 0, 1200, 600);
    // Top-rounded card clipped to bottom slice [300, 430].
    init_rc_inst(pair, 0.0f, 0.0f, 1024.0f, 400.0f, 0.0f, 2.0f);
    pair[7] = 4.0f; pair[12] = 0.0f;
    pair[36] = pair[37] = 128.0f; pair[38] = pair[39] = 0.0f;
    set_rounded_clip(pair, -20.0f, 300.0f, 1044.0f, 430.0f, 8.0f, 8.0f, 8.0f, 8.0f, 1, 1, 1, 1);
    init_rc_inst(b, 0.0f, 0.0f, 1024.0f, 400.0f, 0.0f, 0.0f);
    b[36] = b[37] = 128.0f; b[38] = b[39] = 0.0f;
    set_rounded_clip(b, -20.0f, 300.0f, 1044.0f, 430.0f, 8.0f, 8.0f, 8.0f, 8.0f, 1, 1, 1, 1);
    oracle_verify_bands(pair, 0, 2, 1.0f, rto, 1, "P1-1-top-rounded-bottom-clip");

    // Bottom-rounded card mirror clipped to top slice [-30, 100].
    init_rc_inst(pair, 0.0f, 0.0f, 1024.0f, 400.0f, 0.0f, 2.0f);
    pair[7] = 4.0f; pair[12] = 0.0f;
    pair[36] = pair[37] = 0.0f; pair[38] = pair[39] = 128.0f;
    set_rounded_clip(pair, -20.0f, -30.0f, 1044.0f, 100.0f, 8.0f, 8.0f, 8.0f, 8.0f, 1, 1, 1, 1);
    init_rc_inst(b, 0.0f, 0.0f, 1024.0f, 400.0f, 0.0f, 0.0f);
    b[36] = b[37] = 0.0f; b[38] = b[39] = 128.0f;
    set_rounded_clip(b, -20.0f, -30.0f, 1044.0f, 100.0f, 8.0f, 8.0f, 8.0f, 8.0f, 1, 1, 1, 1);
    oracle_verify_bands(pair, 0, 2, 1.0f, rto, 1, "P1-1-bottom-rounded-top-clip");
  }

  // P1-2 regressions: huge finite coordinates (float32 ULP loss) and NaN in single-instance inputs.
  {
    const float scale = 2.25f;
    const float cx0 = 64.0f, cy0 = 6.2f, cx1 = 686.2f, cy1 = 756.9f, cr = 15.78f;
    float *b = pair + MB_BAND_INST;
    MBStrip out[MB_STRIPS];
    MBStrip hto = mb_strip(0, 0, 1024, 512);
    MBStrip to = mb_strip(0, 0, (int)ceilf(692.0f * scale), (int)ceilf(763.0f * scale));
    // Huge rounded clip rect (536870912 = 2^29) under shadow+card: must return -1.
    init_rc_inst(pair, 0.0f, 0.0f, 1024.0f, 128.0f, 0.0f, 2.0f);
    pair[7] = 4.0f; pair[12] = 0.0f;
    set_rounded_clip(pair, 0.0f, 0.0f, 536870912.0f, 128.0f, 16.0f, 16.0f, 16.0f, 16.0f, 1, 1, 1, 1);
    init_rc_inst(b, 0.0f, 0.0f, 1024.0f, 128.0f, 0.0f, 0.0f);
    set_rounded_clip(b, 0.0f, 0.0f, 536870912.0f, 128.0f, 16.0f, 16.0f, 16.0f, 16.0f, 1, 1, 1, 1);
    check(mb_bands(pair, 0, 2, 1.0f, hto, out) == -1, "P1-2 neg: huge 2^29 rounded clip returns -1");

    // Huge single capsule (0, 0, 536870912, 256): solid fill & hollow border must return -1.
    init_rc_inst(inst, 0.0f, 0.0f, 536870912.0f, 256.0f, 128.0f, 0.0f);
    check(mb_bands(inst, 0, 1, 1.0f, hto, out) == -1, "P1-2 neg: huge 2^29 capsule solid fill returns -1");
    inst[11] = 0.0f; inst[6] = 2.0f; inst[15] = 1.0f;
    check(mb_bands(inst, 0, 1, 1.0f, hto, out) == -1, "P1-2 neg: huge 2^29 capsule hollow border returns -1");

    // NaN radius and NaN coordinates on single instances must return -1.
    init_rc_inst(inst, 40.0f, 100.0f, 614.2f, 52.0f, 26.0f, 0.0f);
    inst[36] = NAN;
    check(mb_bands(inst, 0, 1, 2.25f, to, out) == -1, "P1-2 neg: NaN corner radius solid fill returns -1");
    inst[11] = 0.0f; inst[6] = 0.89f; inst[15] = 1.0f;
    check(mb_bands(inst, 0, 1, 2.25f, to, out) == -1, "P1-2 neg: NaN corner radius hollow border returns -1");
    init_rc_inst(inst, NAN, 100.0f, 614.2f, 52.0f, 26.0f, 0.0f);
    check(mb_bands(inst, 0, 1, 2.25f, to, out) == -1, "P1-2 neg: NaN x coord solid fill returns -1");
    init_rc_inst(inst, 40.0f, 100.0f, 614.2f, 52.0f, 26.0f, 2.0f);
    inst[7] = 4.0f; inst[12] = 1.0f; inst[13] = NAN;
    check(mb_bands(inst, 0, 1, 2.25f, to, out) == -1, "P1-2 neg: NaN outer shadow up returns -1");
    init_rc_inst(pair, 68.0f, 548.0f, 614.2f, 168.9f, 26.0f, 2.0f);
    pair[7] = 1.0f; pair[12] = 0.0f;
    set_rounded_clip(pair, cx0, cy0, cx1, cy1, NAN, cr, cr, cr, 1, 1, 1, 1);
    init_rc_inst(b, 68.0f, 548.0f, 614.2f, 168.9f, 26.0f, 0.0f);
    set_rounded_clip(b, cx0, cy0, cx1, cy1, NAN, cr, cr, cr, 1, 1, 1, 1);
    check(mb_bands(pair, 0, 2, scale, to, out) == -1, "P1-2 neg: NaN rc radius returns -1");
  }

  // P2-1 regression: tiny negative clip smoothness (-1e-6f) rounds to 0 under SNORM16 on GLES3/D3D11.
  // Verify bands.h protects the full 1.75x corner reach (left bound >= 1031 vs old 1.0x bug at 612.5).
  {
    float *b = pair + MB_BAND_INST;
    MBStrip to = mb_strip(0, 0, 2048, 1176);
    init_rc_inst(pair, 0.0f, 0.0f, 2048.0f, 1176.0f, 0.0f, 2.0f);
    pair[7] = 4.0f; pair[12] = 0.0f;
    pair[16] = 0.0f; pair[17] = 0.0f; pair[18] = 2048.0f; pair[19] = 1176.0f;
    set_rounded_clip(pair, 0.0f, 0.0f, 2048.0f, 1176.0f, 588.0f, 0.0f, 0.0f, 0.0f, -1e-6f, 0.0f, 0.0f, 0.0f);
    init_rc_inst(b, 0.0f, 0.0f, 2048.0f, 1176.0f, 0.0f, 0.0f);
    b[16] = 0.0f; b[17] = 0.0f; b[18] = 2048.0f; b[19] = 1176.0f;
    set_rounded_clip(b, 0.0f, 0.0f, 2048.0f, 1176.0f, 588.0f, 0.0f, 0.0f, 0.0f, -1e-6f, 0.0f, 0.0f, 0.0f);
    oracle_verify_bands(pair, 0, 2, 1.0f, to, 1, "P2-1-tiny-neg-s-snorm16");
  }

  // R3 P1/P2 negative controls: prevent float-to-int C11 UB and extreme scale/radius/clip inputs.
  {
    float *b = pair + MB_BAND_INST;
    MBStrip out[MB_STRIPS];
    // 1. Asymmetric solid capsule with huge border width (bw=1e9).
    init_rc_inst(inst, 0.0f, 0.0f, 1024.0f, 256.0f, 0.0f, 0.0f);
    inst[36] = 0.0f; inst[37] = 128.0f; inst[38] = 128.0f; inst[39] = 0.0f;
    inst[6] = 1.0e9f;
    check(mb_bands(inst, 0, 1, 3.0f, mb_strip(0, 0, 3072, 768), out) == -1,
          "R3 P1 neg: asymmetric capsule huge bw returns -1");

    // 2. Shared rounded-clip shadow with huge blur radius (a[7]=1e9).
    init_rc_inst(pair, 0.0f, 0.0f, 1024.0f, 256.0f, 0.0f, 2.0f);
    pair[7] = 1.0e9f; pair[12] = 0.0f;
    set_rounded_clip(pair, 0.0f, 0.0f, 1024.0f, 256.0f, 8.0f, 8.0f, 8.0f, 8.0f, 1, 1, 1, 1);
    init_rc_inst(b, 0.0f, 0.0f, 1024.0f, 256.0f, 0.0f, 0.0f);
    set_rounded_clip(b, 0.0f, 0.0f, 1024.0f, 256.0f, 8.0f, 8.0f, 8.0f, 8.0f, 1, 1, 1, 1);
    check(mb_bands(pair, 0, 2, 1.0f, mb_strip(0, 0, 1024, 256), out) == -1,
          "R3 P1 neg: shared rounded-clip shadow huge blur returns -1");

    // 3. Huge scale (2^28) with point coords divided by scale.
    float huge_s = 268435456.0f;
    init_rc_inst(pair, 0.0f, 0.0f, 1024.0f / huge_s, 256.0f / huge_s, 0.0f, 2.0f);
    pair[7] = 4.0f; pair[12] = 0.0f;
    set_rounded_clip(pair, 0.0f, 0.0f, 1024.0f / huge_s, 256.0f / huge_s,
                     8.0f / huge_s, 8.0f / huge_s, 8.0f / huge_s, 8.0f / huge_s, 1, 1, 1, 1);
    init_rc_inst(b, 0.0f, 0.0f, 1024.0f / huge_s, 256.0f / huge_s, 0.0f, 0.0f);
    set_rounded_clip(b, 0.0f, 0.0f, 1024.0f / huge_s, 256.0f / huge_s,
                     8.0f / huge_s, 8.0f / huge_s, 8.0f / huge_s, 8.0f / huge_s, 1, 1, 1, 1);
    check(mb_bands(pair, 0, 2, huge_s, mb_strip(0, 0, 1024, 256), out) == -1,
          "R3 P1 neg: huge scale 2^28 returns -1");

    // 4. Tiny scale (2^-60) with solid capsule coords multiplied by 2^60.
    float tiny_s = ldexpf(1.0f, -60);
    float inv_tiny_s = ldexpf(1.0f, 60);
    init_rc_inst(inst, 0.0f, 0.0f, 1024.0f * inv_tiny_s, 256.0f * inv_tiny_s, 128.0f * inv_tiny_s, 0.0f);
    check(mb_bands(inst, 0, 1, tiny_s, mb_strip(0, 0, 1024, 256), out) == -1,
          "R3 P2 neg: tiny scale 2^-60 returns -1");

    // 5. Inverted huge hard clips (a[16] = +1e12, a[18] = -1e12).
    init_rc_inst(inst, 0.0f, 0.0f, 614.2f, 52.0f, 26.0f, 0.0f);
    inst[16] = 1.0e12f; inst[18] = -1.0e12f;
    check(mb_bands(inst, 0, 1, 2.25f, mb_strip(0, 0, 1400, 200), out) == -1,
          "R3 P2 neg: inverted huge hard clips return -1");
  }

  printf("bands_test oracle: %ld pixels checked, %d violations\n", g_oracle_pixels, g_oracle_violations);
}

static long g_occl_oracle_pixels = 0;
static int g_occl_oracle_violations = 0;

static int ref_is_barrier_inst(const float *b) {
  if (!isfinite(b[5]) || b[5] < -0.5f || b[5] > 18.5f) return 1;
  int kj = (int)(b[5] + 0.5f);
  if (kj == 12) return 0;
  if (kj == 5 || kj == 6 || kj == 7 || kj == 8 || kj == 9 ||
      kj == 13 || kj == 14 || kj == 15 || kj == 17) return 1;
  if (!isfinite(b[22]) || !isfinite(b[23])) return 1;
  if (kj == 4) {
    if (!isfinite(b[20]) || b[20] < 0.0f || b[20] > 4194304.0f) return 1;
  }
  if (kj == 10 || kj == 11 || kj == 18) {
    if (b[23] != 0.0f) return 1;
  }
  if (kj == 0 && b[23] < 0.0f) {
    int is_tail = isfinite(b[21]) && b[21] == 0.0f && b[22] == 0.0f &&
                  b[23] < -0.5f && b[23] > -2.5f;
    return is_tail ? 0 : 1;
  }
  if (b[23] < 0.0f) return 1;
  return 0;
}

static int oracle_covers_pixel_by_any_occluder(const float *f, int32_t i, int32_t occl_end,
                                               float fpx, float fpy, float scale) {
  int32_t scanned = 0;
  for (int32_t j = i + 1; j < occl_end && scanned < 640; j++, scanned++) {
    const float *b = f + (size_t)j * MB_BAND_INST;
    if (ref_is_barrier_inst(b)) break;
    int kj = (int)(b[5] + 0.5f);
    if (kj != 0) continue;
    if (b[20] != 0.0f || b[11] != 1.0f || b[32] != 0.0f || b[35] > 0.5f || b[22] > 0.0f || b[23] != 0.0f) continue;
    if (!(b[44] == 0.0f && b[45] == 0.0f && b[46] == 0.0f && b[47] == 0.0f)) continue;
    if (!(b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f)) continue;
    float sq0 = ref_qpx(b[16], scale), sq1 = ref_qpx(b[17], scale);
    float sq2 = ref_qpx(b[18], scale), sq3 = ref_qpx(b[19], scale);
    if (fpx < sq0 || fpy < sq1 || fpx > sq2 || fpy > sq3) continue;
    float border_in = (b[6] > 0.0f && b[15] != 1.0f) ? b[6] : 0.0f;
    float hx = b[2] * 0.5f, hy = b[3] * 0.5f;
    float qx = fpx / scale - (b[0] + hx);
    float qy = fpy / scale - (b[1] + hy);
    float rr[4] = {b[36], b[37], b[38], b[39]};
    float rad = ref_corner_of(qx, qy, rr);
    float band = 1.0f + 2.0f / scale + (b[6] > 0.0f ? b[6] : 0.0f);
    float d_box = ref_sd_box(qx, qy, hx, hy, rad, band);
    if (d_box > -(border_in + 0.5f / scale)) continue;
    int has_rc = (b[24] > 0.0f || b[25] > 0.0f || b[26] > 0.0f || b[27] > 0.0f);
    if (has_rc) {
      float cx0 = ref_qpx(b[60], scale), cy0 = ref_qpx(b[61], scale);
      float cx1 = ref_qpx(b[62], scale), cy1 = ref_qpx(b[63], scale);
      float c[4] = {0.0f, 0.0f, (cx1 - cx0) / scale, (cy1 - cy0) / scale};
      float rc[4] = {b[24], b[25], b[26], b[27]};
      float rs[4] = {b[28], b[29], b[30], b[31]};
      for (int k = 0; k < 4; k++)
        if (rs[k] < 0.0f && rs[k] > -0.5f) rs[k] = 0.0f;
      float d_clip = ref_sd_clip((fpx - cx0) / scale, (fpy - cy0) / scale, c, rc, rs, 1.0f + 2.0f / scale);
      if (d_clip > -0.5f / scale) continue;
    }
    return 1;
  }
  return 0;
}

static void oracle_verify_occluded(const float *f, int32_t i, int32_t count, int32_t occl_end,
                                   float scale, MBStrip to, const char *label) {
  MBStrip out[MB_STRIPS];
  int n = mb_bands_in(f, i, count, occl_end, scale, to, out);
  check(n >= 0, label);
  if (n < 0) return;
  const float *a = f + (size_t)i * MB_BAND_INST;
  int kind = (int)(a[5] + 0.5f);
  MBStrip whole = mb_whole(a, kind, scale, to);
  check(strips_non_overlapping(out, n), label);
  int seen_nonflat = 0;
  for (int k = 0; k < n; k++) {
    check(out[k].x0 >= whole.x0 && out[k].x1 <= whole.x1 &&
          out[k].y0 >= whole.y0 && out[k].y1 <= whole.y1, label);
    if (out[k].flat) check(!seen_nonflat, "flat strips must be grouped before non-flat strips");
    else seen_nonflat = 1;
  }
  // Check every pixel in `whole` omitted by `out` (covered by an opaque occluder before first barrier),
  // and every flat pixel against subject `a`'s oracle.
  XSpan spans[MB_STRIPS];
  for (int y = whole.y0; y < whole.y1; y++) {
    int ns = 0;
    for (int k = 0; k < n; k++) {
      if (out[k].flat && out[k].y0 <= y && y < out[k].y1) {
        int has_rc = (a[24] > 0.0f || a[25] > 0.0f || a[26] > 0.0f || a[27] > 0.0f);
        float bw = a[6] > 0.0f ? a[6] : 0.0f;
        for (int x = out[k].x0; x < out[k].x1; x += 4) {
          check_oracle_pixel(a, 0.0f, bw, has_rc, 0, (float)x + 0.5f, (float)y + 0.5f, scale, label);
        }
      }
      if (out[k].y0 <= y && y < out[k].y1) {
        spans[ns].x0 = out[k].x0;
        spans[ns].x1 = out[k].x1;
        ns++;
      }
    }
    if (ns > 1) qsort(spans, (size_t)ns, sizeof(XSpan), cmp_xspan);
    int cur = whole.x0;
    for (int s = 0; s <= ns; s++) {
      int end = (s < ns) ? spans[s].x0 : whole.x1;
      for (int x = cur; x < end; x++) {
        g_occl_oracle_pixels++;
        if (!oracle_covers_pixel_by_any_occluder(f, i, occl_end, (float)x + 0.5f, (float)y + 0.5f, scale)) {
          if (g_occl_oracle_violations < 5) {
            fprintf(stderr, "FAIL OCCL ORACLE [%s] scale=%.3f px=(%d,%d)\n", label, scale, x, y);
          }
          g_occl_oracle_violations++;
          g_failures++;
        }
      }
      if (s < ns && spans[s].x1 > cur) cur = spans[s].x1;
    }
  }
}

static void test_p2_clamp_and_band_kind_ub(void) {
  check(mb_clamp_px_f(INFINITY) == 1.0e8f, "mb_clamp_px_f(+inf) must clamp to +1e8f");
  check(mb_clamp_px_f(-INFINITY) == -1.0e8f, "mb_clamp_px_f(-inf) must clamp to -1e8f");
  check(mb_clamp_px_f(NAN) == 0.0f, "mb_clamp_px_f(NaN) must return 0.0f");
  check(mb_clamp_px_f(123.5f) == 123.5f, "mb_clamp_px_f(finite) unchanged");

  float inst[MB_BAND_INST];
  MBStrip to = mb_strip(0, 0, 1000, 1000);
  MBStrip out[MB_STRIPS];
  float bad_kinds[5] = {NAN, INFINITY, -INFINITY, 1.0e30f, -1.0e30f};
  for (int k = 0; k < 5; k++) {
    init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, bad_kinds[k]);
    check(mb_band_kind(inst, 0) == 0, "mb_band_kind rejects non-finite/huge kind");
    check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1, "mb_bands rejects non-finite/huge kind");
  }
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  check(mb_band_kind(inst, 0) == 1, "mb_band_kind accepts kind 0");
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 2.0f);
  check(mb_band_kind(inst, 0) == 1, "mb_band_kind accepts kind 2");
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 4.0f);
  check(mb_band_kind(inst, 0) == 0, "mb_band_kind rejects kind 4");
}

static void test_cross_instance_full_and_partial_occlusion(void) {
  const float scale = 2.0f;
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS];
  float scene[4 * MB_BAND_INST];

  // 1a. Single large opaque card fully covering base panel -> n == 0.
  init_rc_inst(scene, 100.0f, 100.0f, 300.0f, 200.0f, 0.0f, 0.0f);
  init_rc_inst(scene + MB_BAND_INST, 90.0f, 90.0f, 320.0f, 220.0f, 0.0f, 0.0f);
  check(mb_bands(scene, 0, 2, scale, to, out) == 0,
        "single oversized opaque card fully covering panel must return 0");
  oracle_verify_occluded(scene, 0, 2, 2, scale, to, "single-full-occl");

  // 1b. Two overlapping side-by-side opaque panes fully covering base panel -> n == 0.
  init_rc_inst(scene, 100.0f, 100.0f, 400.0f, 300.0f, 0.0f, 0.0f);
  init_rc_inst(scene + MB_BAND_INST, 90.0f, 90.0f, 220.0f, 320.0f, 0.0f, 0.0f);
  init_rc_inst(scene + 2 * MB_BAND_INST, 290.0f, 90.0f, 220.0f, 320.0f, 0.0f, 0.0f);
  check(mb_bands(scene, 0, 3, scale, to, out) == 0,
        "two overlapping opaque panes fully covering panel must return 0");
  oracle_verify_occluded(scene, 0, 3, 3, scale, to, "two-pane-full-occl");

  // 1c. band_lv_on / occl_end cap prevents using occluder at >= occl_end.
  int n_cap = mb_bands_in(scene, 0, 3, 2, scale, to, out);
  check(n_cap > 0, "mb_bands_in with occl_end=2 must not return 0 (right pane excluded)");
  oracle_verify_occluded(scene, 0, 3, 2, scale, to, "occl-end-cap");

  // 2. Large panel partially occluded by opaque rounded card: retains .flat == 1 and reduces area.
  init_rc_inst(scene, 40.0f, 40.0f, 560.0f, 600.0f, 24.0f, 0.0f);
  init_rc_inst(scene + MB_BAND_INST, 80.0f, 140.0f, 480.0f, 300.0f, 20.0f, 0.0f);
  MBStrip base_out[MB_STRIPS];
  int nb = mb_bands(scene, 0, 1, scale, to, base_out);
  int no = mb_bands(scene, 0, 2, scale, to, out);
  long ab = sum_strip_area(base_out, nb);
  long ao = sum_strip_area(out, no);
  int flat_cnt = 0;
  for (int k = 0; k < no; k++) if (out[k].flat) flat_cnt++;
  check(nb > 0 && no > 0, "partial occlusion should split panel");
  check(flat_cnt > 0, "partial occlusion must preserve .flat == 1 interior strips");
  check(ao < ab, "partial occlusion must strictly reduce shaded area");
  oracle_verify_occluded(scene, 0, 2, 2, scale, to, "partial-rounded-retain-flat");

  // 3. Rounded-clip occluder, non-opaque border inset vs opaque border, and rejected occluders.
  init_rc_inst(scene, 40.0f, 40.0f, 560.0f, 600.0f, 16.0f, 0.0f);
  init_rc_inst(scene + MB_BAND_INST, 80.0f, 120.0f, 480.0f, 360.0f, 16.0f, 0.0f);
  set_rounded_clip(scene + MB_BAND_INST, 100.0f, 140.0f, 540.0f, 460.0f, 36.0f, 36.0f, 36.0f, 36.0f,
                   -1e-6f, 0.5f, 1.0f, -1.0f);
  oracle_verify_occluded(scene, 0, 2, 2, scale, to, "rc-occluder-snorm16");

  // Non-opaque border (translucent or cutout): inner hole shrunk by border width.
  init_rc_inst(scene, 40.0f, 40.0f, 560.0f, 600.0f, 0.0f, 0.0f);
  init_rc_inst(scene + MB_BAND_INST, 30.0f, 30.0f, 580.0f, 620.0f, 0.0f, 0.0f);
  scene[MB_BAND_INST + 6] = 20.0f;
  scene[MB_BAND_INST + 12] = 0.2f; scene[MB_BAND_INST + 13] = 0.2f; scene[MB_BAND_INST + 14] = 0.2f;
  scene[MB_BAND_INST + 15] = 0.5f;
  int n_tb = mb_bands(scene, 0, 2, scale, to, out);
  check(n_tb > 0, "translucent border occluder leaves border ring uncovered (not 0)");
  oracle_verify_occluded(scene, 0, 2, 2, scale, to, "translucent-border-occluder");
  scene[MB_BAND_INST + 15] = -1.0f;
  check(mb_bands(scene, 0, 2, scale, to, out) > 0, "cutout border occluder leaves border ring uncovered");
  oracle_verify_occluded(scene, 0, 2, 2, scale, to, "cutout-border-occluder");
  scene[MB_BAND_INST + 15] = 1.0f;
  check(mb_bands(scene, 0, 2, scale, to, out) == 0, "opaque border occluder fully covers panel");

  // Rejected occluders (must yield identical result to single-instance baseline).
  int base_only = mb_bands(scene, 0, 1, scale, to, base_out);
  long base_only_area = sum_strip_area(base_out, base_only);
  const char *rej_names[11] = {
    "rej-outer-clip-pos", "rej-outer-clip-neg", "rej-rotated", "rej-rot-anc-clip",
    "rej-fade-53", "rej-fade-55", "rej-fade-57", "rej-fade-59",
    "rej-alpha-lt1", "rej-tid-nonzero", "rej-kind4-matte"
  };
  for (int ri = 0; ri < 11; ri++) {
    float *o = scene + MB_BAND_INST;
    init_rc_inst(o, 30.0f, 30.0f, 580.0f, 620.0f, 0.0f, 0.0f);
    switch (ri) {
      case 0: o[40] = 30; o[41] = 30; o[42] = 610; o[43] = 650; o[44] = 8; break;
      case 1: o[40] = 30; o[41] = 30; o[42] = 610; o[43] = 650; o[44] = -8; break;
      case 2: o[32] = 0.25f; break;
      case 3: o[35] = 1.0f; break;
      case 4: o[53] = 10.0f; break;
      case 5: o[55] = 10.0f; break;
      case 6: o[57] = 10.0f; break;
      case 7: o[59] = 10.0f; break;
      case 8: o[11] = 0.99f; break;
      case 9: o[20] = 1.0f; break;
      case 10: o[5] = 4.0f; o[20] = 1.0f; o[21] = 1.0f; o[22] = 1.0f; o[23] = 1.0f; break;
    }
    int nr = mb_bands(scene, 0, 2, scale, to, out);
    check(nr == base_only && sum_strip_area(out, nr) == base_only_area, rej_names[ri]);
  }

  // Large kind==2 drop shadow occluded by non-adjacent opaque panel after a harmless glyph.
  // Shadow blur 10pt grows quad by 32pt to [8, 8, 572, 472] pt; occluder [0, 0, 620, 520] covers it past MB_BAND_MARGIN.
  init_rc_inst(scene, 40.0f, 40.0f, 500.0f, 400.0f, 16.0f, 2.0f);
  scene[7] = 10.0f; scene[12] = 0.0f;
  init_rc_inst(scene + MB_BAND_INST, 10.0f, 10.0f, 20.0f, 20.0f, 0.0f, 1.0f);
  scene[MB_BAND_INST + 23] = 16.0f;
  init_rc_inst(scene + 2 * MB_BAND_INST, 0.0f, 0.0f, 620.0f, 520.0f, 0.0f, 0.0f);
  check(mb_bands(scene, 0, 3, scale, to, out) == 0,
        "shadow occluded by non-adjacent oversized opaque panel returns 0");

  // Shadow with next box opaque AND later covering panel.
  init_rc_inst(scene, 80.0f, 80.0f, 400.0f, 300.0f, 16.0f, 2.0f);
  scene[7] = 16.0f; scene[12] = 0.0f;
  init_rc_inst(scene + MB_BAND_INST, 80.0f, 80.0f, 400.0f, 300.0f, 16.0f, 0.0f);
  init_rc_inst(scene + 2 * MB_BAND_INST, 0.0f, 0.0f, 700.0f, 600.0f, 0.0f, 0.0f);
  check(mb_bands(scene, 0, 3, scale, to, out) == 0,
        "shadow banded under next box then fully covered by later panel returns 0");

  // P1 regressions: base_n == 0 (dirty rect `to` completely inside single hole) must return 0, not -1.
  // (a) kind==2 outside-only shadow (a[12] = 1) + adjacent semi-transparent card (a[11] = 0.5).
  init_rc_inst(scene, 40.0f, 40.0f, 500.0f, 400.0f, 16.0f, 2.0f);
  scene[7] = 10.0f; scene[12] = 1.0f; scene[13] = 0.0f;
  init_rc_inst(scene + MB_BAND_INST, 40.0f, 40.0f, 500.0f, 400.0f, 16.0f, 0.0f);
  scene[MB_BAND_INST + 11] = 0.5f;
  MBStrip inner_to = mb_strip(300, 300, 700, 600);
  check(mb_bands(scene, 0, 2, scale, inner_to, out) == 0,
        "P1 base_n==0: outside-only shadow with dirty rect inside box must return 0");

  // (b) kind==0 border-only ring (a[11] == 0, a[6] > 0) with dirty rect strictly inside ring hole.
  init_rc_inst(scene, 40.0f, 40.0f, 500.0f, 400.0f, 16.0f, 0.0f);
  scene[11] = 0.0f; scene[6] = 4.0f; scene[12] = 0.2f; scene[13] = 0.2f; scene[14] = 0.2f; scene[15] = 1.0f;
  check(mb_bands(scene, 0, 1, scale, inner_to, out) == 0,
        "P1 base_n==0: border-only ring with dirty rect inside hole must return 0");

  // Fractional & integer scale matrix for cross-instance occlusion oracle (no violations across scales).
  const float scales[5] = {1.5f, 2.0f, 2.25f, 2.625f, 3.0f};
  for (int si = 0; si < 5; si++) {
    float sc = scales[si];
    MBStrip sto = mb_strip(0, 0, (int)ceilf(700.0f * sc), (int)ceilf(700.0f * sc));
    init_rc_inst(scene, 40.0f, 40.0f, 560.0f, 560.0f, 20.0f, 0.0f);
    init_rc_inst(scene + MB_BAND_INST, 80.0f, 100.0f, 440.0f, 240.0f, 22.0f, 0.0f);
    set_rounded_clip(scene + MB_BAND_INST, 96.0f, 116.0f, 504.0f, 324.0f, 28.0f, 28.0f, 28.0f, 28.0f,
                     -1e-6f, 0.5f, 1.0f, -1.0f);
    init_rc_inst(scene + 2 * MB_BAND_INST, 120.0f, 360.0f, 380.0f, 180.0f, 16.0f, 0.0f);
    scene[2 * MB_BAND_INST + 6] = 6.0f; scene[2 * MB_BAND_INST + 15] = 0.5f;
    char lbl[96];
    snprintf(lbl, sizeof(lbl), "scale-matrix-%.3f", sc);
    oracle_verify_occluded(scene, 0, 3, 3, sc, sto, lbl);
    // Also verify base_n == 0 at every scale.
    int ix0 = (int)ceilf(120.0f * sc), iy0 = (int)ceilf(120.0f * sc);
    int ix1 = (int)floorf(480.0f * sc), iy1 = (int)floorf(400.0f * sc);
    MBStrip rto = mb_strip(ix0, iy0, ix1, iy1);
    init_rc_inst(scene, 40.0f, 40.0f, 560.0f, 560.0f, 16.0f, 0.0f);
    scene[11] = 0.0f; scene[6] = 4.0f; scene[12] = 0.2f; scene[13] = 0.2f; scene[14] = 0.2f; scene[15] = 1.0f;
    check(mb_bands(scene, 0, 1, sc, rto, out) == 0, "P1 base_n==0 ring across scale matrix");
  }
}

static void test_cross_instance_barriers(void) {
  const float scale = 2.0f;
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS], base_out[MB_STRIPS];
  float scene[3 * MB_BAND_INST];

  init_rc_inst(scene, 100.0f, 100.0f, 300.0f, 200.0f, 0.0f, 0.0f);
  int base_n = mb_bands(scene, 0, 1, scale, to, base_out);
  long base_area = sum_strip_area(base_out, base_n);
  init_rc_inst(scene + 2 * MB_BAND_INST, 80.0f, 80.0f, 340.0f, 240.0f, 0.0f, 0.0f);

  // Every barrier placed between panel 0 and full-cover occluder 2 must block occlusion.
  for (int bi = 0; bi < 19; bi++) {
    float *bar = scene + MB_BAND_INST;
    init_rc_inst(bar, 100.0f, 100.0f, 40.0f, 40.0f, 0.0f, 0.0f);
    const char *label = "barrier";
    switch (bi) {
      case 0: bar[5] = 5.0f; bar[22] = -1.0f; label = "barrier kind=5 progressive blur"; break;
      case 1: bar[5] = 5.0f; bar[23] = -1.0f; label = "barrier kind=5 pad.w<0"; break;
      case 2: bar[5] = 5.0f; label = "barrier kind=5 frosted"; break;
      case 3: bar[5] = 6.0f; bar[20] = -1.0f; label = "barrier kind=6 liquid glass"; break;
      case 4: bar[5] = 7.0f; bar[23] = -40960.0f; label = "barrier kind=7 adaptive text"; break;
      case 5: bar[5] = 8.0f; label = "barrier kind=8 content_lens"; break;
      case 6: bar[5] = 9.0f; label = "barrier kind=9 hole"; break;
      case 7: bar[5] = 10.0f; bar[23] = 12.0f; label = "barrier kind=10 adaptive stroke"; break;
      case 8: bar[5] = 11.0f; bar[23] = 12.0f; label = "barrier kind=11 adaptive shape"; break;
      case 9: bar[5] = 18.0f; bar[23] = 12.0f; label = "barrier kind=18 adaptive quad"; break;
      case 10: bar[5] = 10.0f; bar[23] = -12.0f; label = "barrier kind=10 bare adaptive stroke"; break;
      case 11: bar[5] = 13.0f; label = "barrier kind=13 group head"; break;
      case 12: bar[5] = 14.0f; label = "barrier kind=14 push blur layer"; break;
      case 13: bar[5] = 15.0f; label = "barrier kind=15 pop blur layer"; break;
      case 14: bar[5] = 17.0f; label = "barrier kind=17 perspective quad"; break;
      case 15: bar[5] = 0.0f; bar[21] = 10.0f; bar[23] = -1.0f; label = "barrier kind=0 adaptive b[23]<0"; break;
      case 16: bar[5] = NAN; label = "barrier kind=NaN"; break;
      case 17: bar[5] = INFINITY; label = "barrier kind=Inf"; break;
      case 18: bar[5] = 4.0f; bar[20] = 5000000.0f; label = "barrier kind=4 stream/layer tid"; break;
    }
    int n = mb_bands(scene, 0, 3, scale, to, out);
    check(n == base_n && sum_strip_area(out, n) == base_area, label);
  }

  // Non-barriers placed between panel 0 and full-cover occluder 2 must NOT block occlusion.
  for (int ni = 0; ni < 7; ni++) {
    float *mid = scene + MB_BAND_INST;
    init_rc_inst(mid, 100.0f, 100.0f, 40.0f, 40.0f, 0.0f, 1.0f);
    const char *label = "non-barrier";
    switch (ni) {
      case 0: mid[5] = 1.0f; mid[23] = 16.0f; label = "non-barrier kind=1 glyph"; break;
      case 1: mid[5] = 3.0f; mid[23] = 16.0f; label = "non-barrier kind=3 color glyph"; break;
      case 2: mid[5] = 10.0f; mid[23] = 0.0f; label = "non-barrier kind=10 non-adaptive"; break;
      case 3: mid[5] = 11.0f; mid[23] = 0.0f; label = "non-barrier kind=11 non-adaptive"; break;
      case 4: mid[5] = 12.0f; mid[22] = NAN; mid[23] = INFINITY; label = "non-barrier kind=12 payload"; break;
      case 5: mid[5] = 16.0f; mid[23] = 1.0f; label = "non-barrier kind=16 gradient"; break;
      case 6: mid[5] = 0.0f; mid[21] = 0.0f; mid[22] = 0.0f; mid[23] = -1.0f; label = "non-barrier kind=0 tail_05"; break;
    }
    check(mb_bands(scene, 0, 3, scale, to, out) == 0, label);
  }

  printf("bands_test occlusion oracle: %ld pixels checked, %d violations\n",
         g_occl_oracle_pixels, g_occl_oracle_violations);
}

static void test_692_overdraw_and_1000_inst(void) {
  // Representative 692x763@2.25 multi-panel scene:
  //   [0] main panel backdrop (564x750 pt @ 2.25 = 1269x1688 px ~ 2.14 MP) or 622x751 (~2.365 MP)
  //   [1..5] opaque rounded message cards before barrier
  //   [6] progressive blur scrim barrier (kind=5, b[22]=-1)
  //   [7] composer bar after barrier (must NOT occlude panel [0])
  const float scale = 2.25f;
  MBStrip to = mb_strip(0, 0, (int)ceilf(692.0f * scale), (int)ceilf(763.0f * scale));
  const int N = 8;
  float scene[8 * MB_BAND_INST];
  init_rc_inst(scene + 0 * MB_BAND_INST, 64.0f, 6.0f, 622.2f, 750.7f, 16.0f, 0.0f);
  set_rounded_clip(scene + 0 * MB_BAND_INST, 64.0f, 6.0f, 686.2f, 756.7f, 16, 16, 16, 16, 1, 1, 1, 1);
  // 5 opaque cards covering ~35% of panel before the progressive blur barrier.
  float cards[5][4] = {
    {84.0f, 56.0f, 440.0f, 108.0f},
    {184.0f, 180.0f, 480.0f, 120.0f},
    {84.0f, 316.0f, 460.0f, 136.0f},
    {200.0f, 468.0f, 464.0f, 112.0f},
    {84.0f, 594.0f, 420.0f, 92.0f},
  };
  for (int c = 0; c < 5; c++) {
    float *p = scene + (c + 1) * MB_BAND_INST;
    init_rc_inst(p, cards[c][0], cards[c][1], cards[c][2], cards[c][3], 18.0f, 0.0f);
    set_rounded_clip(p, 64.0f, 6.0f, 686.2f, 756.7f, 16, 16, 16, 16, 1, 1, 1, 1);
  }
  init_rc_inst(scene + 6 * MB_BAND_INST, 64.0f, 680.0f, 622.2f, 76.7f, 0.0f, 5.0f);
  scene[6 * MB_BAND_INST + 22] = -1.0f;
  init_rc_inst(scene + 7 * MB_BAND_INST, 80.0f, 692.0f, 590.0f, 52.0f, 26.0f, 0.0f);

  MBStrip out[MB_STRIPS];
  long before_panel = 0, after_panel = 0, before_total = 0, after_total = 0;
  int before_strips = 0, after_strips = 0;
  for (int i = 0; i < N; i++) {
    int kind = (int)(scene[i * MB_BAND_INST + 5] + 0.5f);
    MBStrip whole = mb_whole(scene + i * MB_BAND_INST, kind, scale, to);
    long wa = mb_strip_area(whole);
    int nb = (i == 0 || (i >= 1 && i <= 5)) ? mb_bands_in(scene, i, N, i + 1, scale, to, out) : -1;
    long ba = nb >= 0 ? sum_strip_area(out, nb) : wa;
    int na = mb_bands(scene, i, N, scale, to, out);
    long aa = na >= 0 ? sum_strip_area(out, na) : wa;
    if (i == 0) {
      before_panel = ba;
      after_panel = aa;
      before_strips = nb >= 0 ? nb : 1;
      after_strips = na >= 0 ? na : 1;
    }
    before_total += ba;
    after_total += aa;
  }
  printf("bench 692x763@2.25 panel[0]: before=%ld px (%d strips) after=%ld px (%d strips) delta=%ld px (%.2f%%)\n",
         before_panel, before_strips, after_panel, after_strips,
         after_panel - before_panel, 100.0 * (double)(after_panel - before_panel) / (double)before_panel);
  printf("bench 692x763@2.25 total:    before=%ld px after=%ld px delta=%ld px (%.2f%%)\n",
         before_total, after_total,
         after_total - before_total, 100.0 * (double)(after_total - before_total) / (double)before_total);

  // Verify panel[0] pixels strictly match oracle.
  oracle_verify_occluded(scene, 0, N, N, scale, to, "bench-692-panel0");

  // 1,000-instance high-density realistic frame (main panel + 15 cards + 983 glyphs + barrier + bar)
  // AND adversarial 1,000 non-overlapping large panels without barriers.
  const int M = 1000;
  float *dense = (float *)calloc((size_t)M * MB_BAND_INST, sizeof(float));
  float *adv = (float *)calloc((size_t)M * MB_BAND_INST, sizeof(float));
  check(dense != NULL && adv != NULL, "calloc bench buffers");
  if (!dense || !adv) { free(dense); free(adv); return; }
  init_rc_inst(dense, 0.0f, 0.0f, 692.0f, 763.0f, 16.0f, 0.0f);
  for (int i = 1; i <= 15; i++) {
    init_rc_inst(dense + (size_t)i * MB_BAND_INST, 20.0f, (float)(i * 44), 480.0f, 38.0f, 10.0f, 0.0f);
  }
  for (int i = 16; i < 998; i++) {
    init_rc_inst(dense + (size_t)i * MB_BAND_INST, (float)((i * 37) % 660), (float)((i * 19) % 740), 10.0f, 14.0f, 0.0f, 1.0f);
    dense[(size_t)i * MB_BAND_INST + 23] = 14.0f;
  }
  init_rc_inst(dense + 998 * MB_BAND_INST, 0.0f, 690.0f, 692.0f, 73.0f, 0.0f, 5.0f);
  dense[998 * MB_BAND_INST + 22] = -1.0f;
  init_rc_inst(dense + 999 * MB_BAND_INST, 10.0f, 700.0f, 672.0f, 52.0f, 26.0f, 0.0f);

  for (int i = 0; i < M; i++) {
    int col = i % 40, row = i / 40;
    init_rc_inst(adv + (size_t)i * MB_BAND_INST, (float)(col * 100), (float)(row * 100), 90.0f, 90.0f, 0.0f, 0.0f);
  }
  MBStrip big_to = mb_strip(0, 0, 10000, 10000);
  long sink = 0;
  for (int i = 0; i < M; i++) {
    if (mb_band_kind(dense, i)) {
      int n = mb_bands(dense, i, M, scale, to, out);
      check(n >= -1 && n <= MB_STRIPS, "1000-inst dense valid band count");
      if (n > 0) check(strips_non_overlapping(out, n), "1000-inst dense non-overlapping");
      sink += n;
    }
  }
  for (int i = 0; i < M; i++) {
    if (mb_band_kind(adv, i)) {
      int n = mb_bands(adv, i, M, 2.0f, big_to, out);
      check(n >= -1 && n <= MB_STRIPS, "1000-inst adv valid band count");
      sink += n;
    }
  }
  // Verify deterministic overdraw reduction on the representative 692x763@2.25 fixture.
  check(after_panel < before_panel, "692x763@2.25 panel[0] must strictly reduce shaded pixels");
  check(after_total < before_total, "692x763@2.25 total must strictly reduce shaded pixels");
  // Verify scan cap (MB_OCCL_SCAN_LIMIT == 640): an occluder beyond 640 non-barrier slots is ignored.
  {
    const int L = 660;
    float *capped = (float *)calloc((size_t)L * MB_BAND_INST, sizeof(float));
    check(capped != NULL, "calloc scan-cap buffer");
    if (capped) {
      init_rc_inst(capped, 100.0f, 100.0f, 300.0f, 200.0f, 0.0f, 0.0f);
      for (int i = 1; i < L - 1; i++) {
        init_rc_inst(capped + (size_t)i * MB_BAND_INST, 10.0f, 10.0f, 8.0f, 8.0f, 0.0f, 1.0f);
        capped[(size_t)i * MB_BAND_INST + 23] = 8.0f;
      }
      init_rc_inst(capped + (size_t)(L - 1) * MB_BAND_INST, 80.0f, 80.0f, 340.0f, 240.0f, 0.0f, 0.0f);
      MBStrip base_c[MB_STRIPS];
      int nb_c = mb_bands(capped, 0, 1, 2.0f, to, base_c);
      int nc = mb_bands(capped, 0, L, 2.0f, to, out);
      check(nc == nb_c && sum_strip_area(out, nc) == sum_strip_area(base_c, nb_c),
            "MB_OCCL_SCAN_LIMIT=640 stops scanning before slot 659");
      // Exact boundary: slot 640 (640th scanned instance) hits and carves to 0; slot 641 does not.
      init_rc_inst(capped + (size_t)640 * MB_BAND_INST, 80.0f, 80.0f, 340.0f, 240.0f, 0.0f, 0.0f);
      check(mb_bands(capped, 0, 641, 2.0f, to, out) == 0,
            "MB_OCCL_SCAN_LIMIT=640 exact boundary: slot 640 included");
      init_rc_inst(capped + (size_t)640 * MB_BAND_INST, 10.0f, 10.0f, 8.0f, 8.0f, 0.0f, 1.0f);
      capped[(size_t)640 * MB_BAND_INST + 23] = 8.0f;
      init_rc_inst(capped + (size_t)641 * MB_BAND_INST, 80.0f, 80.0f, 340.0f, 240.0f, 0.0f, 0.0f);
      int n641 = mb_bands(capped, 0, 642, 2.0f, to, out);
      check(n641 == nb_c && sum_strip_area(out, n641) == sum_strip_area(base_c, nb_c),
            "MB_OCCL_SCAN_LIMIT=640 exact boundary: slot 641 excluded");
      free(capped);
    }
  }
  printf("bench 1000-inst dense & adversarial functional checks: OK (sink=%ld)\n", sink);
  free(dense);
  free(adv);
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
  test_692_overdraw_and_negatives();
  test_pixel_oracle_matrix();
  test_p2_clamp_and_band_kind_ub();
  test_cross_instance_full_and_partial_occlusion();
  test_cross_instance_barriers();
  test_692_overdraw_and_1000_inst();
  if (g_failures > 0) {
    fprintf(stderr, "bands_test: %d FAILED\n", g_failures);
    return 1;
  }
  printf("bands_test: OK\n");
  return 0;
}
