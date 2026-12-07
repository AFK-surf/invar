// Unit tests for packages/host/native/bands.h:
// Verifies strip/piece splitting preserves tailed bubbles and adaptive-ink instances (slot 23 < 0)
// without clipping protruding tails or forcing flat-color paths, while normal rects/rings/shadows still band.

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
  memset(a, 0, 60 * sizeof(float));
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
  float inst[60];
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

static void test_tailed_bubble_not_split(void) {
  float inst[60];
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS];

  // Right-tailed tall rounded chat bubble matching real neutral_bubble_glass (260x120 @ 3x, r=18pt, a[23]==-1.0f).
  init_inst(inst, 40.0f, 40.0f, 260.0f, 120.0f, 0.0f);
  check(mb_bands(inst, 0, 1, 3.0f, to, out) > 0,
        "260x120 @ 3x rounded r=18pt plain rect (a[23]==0) should split into pieces");
  inst[23] = -1.0f;
  check(mb_bands(inst, 0, 1, 3.0f, to, out) == -1,
        "260x120 @ 3x rounded r=18pt bubble with right tail (a[23]==-1) must not split into pieces");

  // Right-tailed chat bubble (320x240 @ 2x, a[23] == -1.0f): tail protrudes past right edge, must draw whole.
  init_inst(inst, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  inst[23] = -1.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1,
        "large kind==0 bubble with right tail (a[23]==-1) must not split into pieces");

  // Left-tailed chat bubble (a[23] == -2.0f): tail protrudes past left edge, must draw whole.
  inst[23] = -2.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1,
        "large kind==0 bubble with left tail (a[23]==-2) must not split into pieces");

  // Negative adaptive bare-text / fractional slot 23 must also bypass flat pieces.
  inst[23] = -0.01f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1,
        "kind==0 with negative fractional a[23] must not split into pieces");

  inst[23] = -40960.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1,
        "kind==0 with packed negative bare-text a[23] must not split into pieces");
}

static void test_border_ring_and_shadow_negative_slot23(void) {
  float inst[60];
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
  float pair[120];
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS];

  // Shadow (a[23]==0) immediately followed by opaque tailed bubble (b[23]==-1):
  // the shadow itself still bands around the bubble's opaque rounded-rect interior,
  // while the bubble itself draws whole.
  init_inst(pair, 40.0f, 40.0f, 320.0f, 240.0f, 2.0f);
  pair[7] = 12.0f;
  pair[12] = 0.0f;
  init_inst(pair + 60, 40.0f, 40.0f, 320.0f, 240.0f, 0.0f);
  pair[60 + 23] = -1.0f;
  check(mb_bands(pair, 0, 2, 2.0f, to, out) > 0,
        "shadow under opaque tailed bubble can still band its occluded interior");
  check(mb_bands(pair, 1, 2, 2.0f, to, out) == -1,
        "opaque tailed bubble itself must draw whole");

  // Small plain rect below MB_PIECE_COST draws whole.
  float small[60];
  init_inst(small, 40.0f, 40.0f, 20.0f, 20.0f, 0.0f);
  check(mb_bands(small, 0, 1, 1.0f, to, out) == -1,
        "small kind==0 rect below MB_PIECE_COST should draw whole");
}

static void test_rounded_clip_pieces_and_clip_out(void) {
  float inst[60];
  MBStrip to = mb_strip(0, 0, 2000, 2000);
  MBStrip out[MB_STRIPS];

  // Full-panel rounded rect inside matching rounded clip (rc=42, rs=1.0, 564x750 @ 2x):
  // should emit flat pieces strictly outside all 4 rounded clip corners, tiling whole cleanly.
  init_inst(inst, 64.0f, 6.0f, 564.0f, 750.0f, 0.0f);
  inst[4] = 42.0f;
  inst[16] = 64.0f; inst[17] = 6.0f; inst[18] = 628.0f; inst[19] = 756.0f;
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

  // Inverted rounded clip (c2 < c0): MUST reject flat pieces.
  inst[44] = inst[45] = inst[46] = inst[47] = 0.0f;
  inst[16] = 500.0f; inst[18] = 300.0f;
  check(mb_bands(inst, 0, 1, 2.0f, to, out) == -1, "inverted rounded clip must not split into flat pieces");
}

int main(void) {
  test_plain_rect_pieces();
  test_tailed_bubble_not_split();
  test_border_ring_and_shadow_negative_slot23();
  test_shadow_under_tailed_bubble_and_small_rect();
  test_rounded_clip_pieces_and_clip_out();
  if (g_failures > 0) {
    fprintf(stderr, "bands_test: %d FAILED\n", g_failures);
    return 1;
  }
  printf("bands_test: OK\n");
  return 0;
}
