// Unit tests for packages/host/native/glass_damage.h: host-added dirty rectangles closed over the glass captures they
// meet, bare adaptive words (slot 23 below 0) reaching the capture of the glass they follow by their whole box, a lens's
// children (kind 8) left out, and words a donor's capture serves (donor_of) left out of the glass they follow.
#include <math.h>
#include <stdio.h>
#include <string.h>

#define MB_INST 64
#include "glass_damage.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static void inst(float *a, float x, float y, float w, float h, int kind, float tid) {
  memset(a, 0, MB_INST * sizeof(float));
  a[0] = x; a[1] = y; a[2] = w; a[3] = h;
  a[5] = (float)kind;
  a[11] = 1.0f;
  a[16] = -1e9f; a[17] = -1e9f; a[18] = 1e9f; a[19] = 1e9f;
  a[20] = tid;
}

// (a frosted glass at the top, 0..300 × 0..40, blur 2)
static int scene(float *f) {
  inst(f, 0, 0, 300, 40, 5, -1.0f);
  f[7] = 2.0f;
  return 1;
}

// bare words after it: their box centred at (cx, cy), half hw × hh, packed as ui's bare_text_ink
static void bare_words(float *a, float cx, float cy, float hw, float hh) {
  inst(a, cx - hw, cy - hh, 8, 8, 7, 0.0f);
  a[21] = cx; a[22] = cy;
  a[23] = -(hw * 4096.0f + hh);
}

static MBGlassDamagePins pins;
static int pin_first(const float *f, int32_t start, int32_t end, int32_t count, int32_t pieces, const double *key, double *box) {
  if (box) {
    const float *a = f + start * MB_INST;
    box[0] = a[0]; box[1] = a[1]; box[2] = a[0] + a[2]; box[3] = a[1] + a[3];
    return 1;
  }
  (void)end; (void)count; (void)pieces; (void)key;
  return start == 0 && mb_damage_pin(&pins, start, 3, 1);
}

// A host can designate a ready image as input for the next capture.
static int hosted_backdrop(int kind, int tid) {
  return kind == 4 && tid == 2;
}

static int scratch_cache_hit;
static int probe_scratch_vis(const float *f, int32_t start, int32_t end, int32_t count, int32_t pieces,
                             const double *key, double *box) {
  (void)end; (void)count; (void)pieces; (void)key;
  const float *a = f + (size_t)start * MB_INST;
  // Simulate grab_of_with_donors() returning 0 for offscreen / empty-area glass.
  if (a[0] + a[2] <= 0.0f || a[1] + a[3] <= 0.0f) return 0;
  if (box) {
    box[0] = a[0]; box[1] = a[1]; box[2] = a[0] + a[2]; box[3] = a[1] + a[3];
    return 1;
  }
  return scratch_cache_hit && mb_damage_pin(&pins, start, 4, 4);
}

static void test_scratch_expansion(void) {
  float f[2 * MB_INST];
  inst(f, 10, 10, 100, 40, 5, -1);
  inst(f + MB_INST, 40, 200, 60, 30, 6, -2);
  MBGlassDamage scratch[2];
  double dirty[][4] = {{15, 20, 5, 5}, {50, 210, 5, 5}};
  int n = 1;
  pins.mask = 0;
  CHECK(mb_glass_damage_plan_ex(f, 2, dirty, &n, 300, 600, 2, NULL, pin_first, NULL, NULL, scratch, 2, 0));
  CHECK(n == 1 && dirty[0][0] == 15 && dirty[0][1] == 20 && dirty[0][2] == 5 && dirty[0][3] == 5);
  CHECK(scratch[1].cached == -1 && mb_damage_slot(&pins, 0) == 3);
  n = 2;
  pins.mask = 0;
  CHECK(mb_glass_damage_plan_ex(f, 2, dirty, &n, 300, 600, 2, NULL, pin_first, NULL, NULL, scratch, 2, 0));
  CHECK(n == 2 && mb_damage_slot(&pins, 0) == 3 && scratch[1].cached == 0);
  CHECK(dirty[0][2] == 5 && dirty[0][3] == 5);
  CHECK(dirty[1][0] == 39 && dirty[1][1] == 199 && dirty[1][2] == 62 && dirty[1][3] == 32);
  CHECK(!mb_glass_damage_plan_ex(f, 2, dirty, &n, 300, 600, 2, NULL, pin_first, NULL, NULL, scratch, 1, 0));
}

static void test_scratch_invisible_glass(void) {
  float f[2 * MB_INST];
  inst(f, -200, 0, 50, 40, 5, -1);          // offscreen invisible glass group
  inst(f + MB_INST, 10, 10, 100, 40, 5, -2); // visible glass group
  MBGlassDamage scratch[8];

  // Offscreen invisible group + visible cached group: scratch mode skips the invisible group and pins the visible one.
  {
    double dirty[1][4] = {{10, 200, 10, 10}};
    int n = 1;
    pins.mask = 0;
    scratch_cache_hit = 1;
    CHECK(mb_glass_damage_plan_in(f, 2, dirty, &n, 300, 600, 2.0, NULL, probe_scratch_vis, NULL, NULL, scratch, 8) == 1);
    CHECK(n == 1 && dirty[0][0] == 10.0 && dirty[0][1] == 200.0 && dirty[0][2] == 10.0 && dirty[0][3] == 10.0);
    CHECK(mb_damage_slot(&pins, 0) == -1 && mb_damage_slot(&pins, 1) == 4);
  }
  // Visible uncached group: scratch mode MUST still fail and return 0.
  {
    double dirty[1][4] = {{10, 200, 10, 10}};
    int n = 1;
    pins.mask = 0;
    scratch_cache_hit = 0;
    CHECK(mb_glass_damage_plan_in(f, 2, dirty, &n, 300, 600, 2.0, NULL, probe_scratch_vis, NULL, NULL, scratch, 8) == 0);
  }
  // Only an invisible glass group in the frame: scratch mode returns 1 without pinning anything.
  {
    double dirty[1][4] = {{10, 200, 10, 10}};
    int n = 1;
    pins.mask = 0;
    scratch_cache_hit = 0;
    CHECK(mb_glass_damage_plan_in(f, 1, dirty, &n, 300, 600, 2.0, NULL, probe_scratch_vis, NULL, NULL, scratch, 8) == 1);
    CHECK(n == 1 && pins.mask == 0);
  }
  // More than `capacity` glass instances sharing 1 tid (1 visible group) must still succeed in scratch mode,
  // while more than `capacity` distinct visible groups must return 0.
  {
    float shared[4 * MB_INST];
    for (int i = 0; i < 4; i++) inst(shared + i * MB_INST, 10.0f + i * 20.0f, 10.0f, 18.0f, 40.0f, 5, -1);
    MBGlassDamage cap2[2];
    double dirty[1][4] = {{10, 200, 10, 10}};
    int n = 1;
    pins.mask = 0;
    scratch_cache_hit = 1;
    CHECK(mb_glass_damage_plan_in(shared, 4, dirty, &n, 300, 600, 2.0, NULL, probe_scratch_vis, NULL, NULL, cap2, 2) == 1);
    CHECK(n == 1 && mb_damage_slot(&pins, 0) == 4);

    float distinct[3 * MB_INST];
    for (int i = 0; i < 3; i++) inst(distinct + i * MB_INST, 10.0f + i * 30.0f, 10.0f, 20.0f, 40.0f, 5, -(float)(i + 1));
    n = 1;
    pins.mask = 0;
    CHECK(mb_glass_damage_plan_in(distinct, 3, dirty, &n, 300, 600, 2.0, NULL, probe_scratch_vis, NULL, NULL, cap2, 2) == 0);
  }
}

static void test_shared_capture(int kind, int tid, int reset) {
  float f[3 * MB_INST];
  inst(f, 55, 145, 190, 40, 5, -1);
  inst(f + MB_INST, 50, 50, 2, 2, kind, tid);
  inst(f + 2 * MB_INST, 90, 155, 80, 20, 5, -1);
  double dirty[1][4] = {{88, 152, 6, 22}};
  int n = 1;
  pins.mask = 0;
  CHECK(mb_glass_damage_plan(f, 3, dirty, &n, 320, 230, 2, NULL, pin_first, NULL, hosted_backdrop));
  CHECK(n == 1 && mb_damage_slot(&pins, 0) == 3);
  CHECK(dirty[0][0] == 88 && dirty[0][1] == 152);
  CHECK(dirty[0][2] == (reset ? 83 : 6) && dirty[0][3] == (reset ? 24 : 22));
}

static void check_dirty_coverage(const double input[][4], int count, double parts[][4], int n) {
  for (int i = 0; i < count; i++) {
    const double *r = input[i];
    int covered = 0;
    for (int j = 0; j < n; j++) {
      const double *d = parts[j];
      if (d[0] <= r[0] && d[1] <= r[1] &&
          d[0] + d[2] >= r[0] + r[2] && d[1] + d[3] >= r[1] + r[3]) covered = 1;
    }
    CHECK(covered);
  }
}

static void test_dirty_parts(void) {
  const double bars[][4] = {
    {0, 0, 300, 40}, {0, 560, 300, 40}, {298, 40, 2, 520},
    {4, 2, 40, 32}, {80, 568, 28, 20}, {100, 4, 50, 20},
    {4, 574, 32, 18}, {248, 8, 44, 26}, {244, 564, 40, 30}
  };
  int n = 0;
  double parts[8][4];
  mb_dirty_part_add(parts, &n, 0, 1, 1, 1, 1);
  mb_dirty_part_add(parts, &n, 8, 1, 1, NAN, 1);
  mb_dirty_part_add(parts, &n, 8, 1, 1, 1, 0);
  CHECK(n == 0);
  for (int i = 0; i < 9; i++) {
    const double *r = bars[i];
    mb_dirty_part_add(parts, &n, 8, r[0], r[1], r[2], r[3]);
  }
  CHECK(n == 3 && memcmp(parts, bars, 3 * sizeof(parts[0])) == 0);
  check_dirty_coverage(bars, 9, parts, n);

  // Compact multiple contained parts on either side of a survivor.
  const double absorbed[][4] = {{1, 1, 3, 3}, {20, 10, 1, 1}, {6, 6, 2, 2}, {0, 0, 10, 10}};
  n = 0;
  for (int i = 0; i < 4; i++) {
    const double *r = absorbed[i];
    mb_dirty_part_add(parts, &n, 3, r[0], r[1], r[2], r[3]);
  }
  CHECK(n == 2 && parts[0][0] == 20 && parts[1][2] == 10);
  check_dirty_coverage(absorbed, 4, parts, n);

  const double separate[][4] = {
    {0, 0, 4, 4}, {5, 0, 4, 4}, {50, 50, 4, 4}, {80, 80, 4, 4}, {100, 100, 4, 4},
    {120, 120, 4, 4}, {140, 140, 4, 4}, {160, 160, 4, 4}, {300, 580, 4, 4}
  };
  n = 0;
  for (int i = 0; i < 9; i++) {
    const double *r = separate[i];
    mb_dirty_part_add(parts, &n, 8, r[0], r[1], r[2], r[3]);
  }
  CHECK(n == 8 && parts[0][2] == 9 && parts[0][3] == 4);
  CHECK(memcmp(parts[1], separate[8], sizeof(parts[1])) == 0);
  check_dirty_coverage(separate, 9, parts, n);

  const double invalid[][4] = {
    {NAN, 0, 1, 1}, {0, NAN, 1, 1}, {0, 0, INFINITY, 1}, {-INFINITY, 0, 1, 1},
    {1e308, 0, 1e308, 1}, {0, 1e308, 1, 1e308}
  };
  for (int used = 0; used <= 8; used += 8) {
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
      n = used;
      memcpy(parts, separate, sizeof(parts));
      const double *r = invalid[i];
      mb_dirty_part_add(parts, &n, 8, r[0], r[1], r[2], r[3]);
      CHECK(n == used && memcmp(parts, separate, sizeof(parts)) == 0);
    }
  }

  // Joining adjacent parts also absorbs the rectangle crossing their shared edge.
  const double crossing[][4] = {{0, 0, 10, 10}, {10, 0, 10, 10}, {8, 2, 4, 6}, {500, 500, 10, 10}};
  n = 0;
  for (int i = 0; i < 4; i++) {
    const double *r = crossing[i];
    mb_dirty_part_add(parts, &n, 3, r[0], r[1], r[2], r[3]);
  }
  CHECK(n == 2);
  check_dirty_coverage(crossing, 4, parts, n);

  // Both touching pairs waste zero. Prefer the smaller box with the incoming part.
  const double touching[][4] = {{0, 0, 20, 2}, {20, 0, 4, 2}, {24, 0, 1, 2}};
  n = 0;
  for (int i = 0; i < 3; i++)
    mb_dirty_part_add(parts, &n, 2, touching[i][0], 0, touching[i][2], 2);
  CHECK(n == 2 && parts[0][2] == 20 && parts[1][2] == 5);
  check_dirty_coverage(touching, 3, parts, n);
  const double elbow[][4] = {{0, 0, 4, 2}, {2, 1, 2, 3}};
  CHECK(mb_rect_merge_waste(elbow[0], elbow[1]) == 4);

  // At capacity one, reconstructing the far edge as -1.1 + 1.3 rounds below 0.2.
  const double fractional[][4] = {{-1.1, 0, 1, 1}, {0, 0, 0.2, 1}};
  n = 0;
  for (int i = 0; i < 2; i++)
    mb_dirty_part_add(parts, &n, 1, fractional[i][0], 0, fractional[i][2], 1);
  CHECK(n == 1);
  check_dirty_coverage(fractional, 2, parts, n);
}

int main(void) {
  test_dirty_parts();
  // 1) the box packed in slot 23 as -(hw * 4096 + hh), each at least 1
  {
    float a[MB_INST];
    bare_words(a, 120.0f, 30.0f, 37.0f, 9.0f);
    double cx, cy, hx, hy;
    mb_bare_text_box(a, &cx, &cy, &hx, &hy);
    CHECK(cx == 120.0 && cy == 30.0 && hx == 37.0 && hy == 9.0);
    a[23] = -(0.0f * 4096.0f + 0.0f) - 0.25f;
    mb_bare_text_box(a, &cx, &cy, &hx, &hy);
    CHECK(hx == 1.0 && hy == 1.0);
    float fx, fy, fw, fh;
    bare_words(a, 64.5f, 12.0f, 4095.0f, 4095.0f);
    mb_bare_text_boxf(a, &fx, &fy, &fw, &fh);
    CHECK(fx == 64.5f && fy == 12.0f && fw == 4095.0f && fh == 4095.0f);
  }
  // 2) a dirty rect meeting the glass grows to it whole; one past it, apart, is kept as it is
  {
    float f[4 * MB_INST];
    int n = scene(f);
    double r[4][4] = {{10, 10, 4, 4}, {10, 200, 4, 4}};
    int rn = 2;
    CHECK(mb_glass_damage_expand(f, n, r, &rn, 300, 600, 2.0, NULL));
    CHECK(rn == 2 && r[0][0] == 0.0 && r[0][1] == 0.0 && r[0][2] >= 300.0 && r[0][3] >= 40.0);
    CHECK(r[1][0] == 10.0 && r[1][1] == 200.0 && r[1][2] == 4.0);
  }
  // 3) bare words after the glass reach it by their whole box (here down to y 70): a rect over them meets it
  {
    float f[4 * MB_INST];
    int n = scene(f);
    bare_words(f + n++ * MB_INST, 150.0f, 60.0f, 40.0f, 10.0f);
    double r[4][4] = {{150, 66, 2, 2}};
    int rn = 1;
    CHECK(mb_glass_damage_expand(f, n, r, &rn, 300, 600, 2.0, NULL));
    CHECK(rn == 1 && r[0][1] == 0.0 && r[0][3] >= 70.0);
    // (the same words a donor's capture serves: left out of this glass's, the rect kept)
    int donor_of[4] = {0, -7, 0, 0};
    double q[4][4] = {{150, 66, 2, 2}};
    int qn = 1;
    CHECK(mb_glass_damage_expand(f, n, q, &qn, 300, 600, 2.0, donor_of));
    CHECK(qn == 1 && q[0][0] == 150.0 && q[0][1] == 66.0 && q[0][2] == 2.0 && q[0][3] == 2.0);
  }
  // 4) a lens's children (kind 8, slot 12 how many) are its own: glass among them is no capture of the frame's
  {
    float f[4 * MB_INST];
    inst(f, 0, 0, 300, 300, 8, 0.0f);
    f[12] = 1.0f;
    inst(f + MB_INST, 0, 0, 300, 40, 5, -1.0f);
    f[MB_INST + 7] = 2.0f;
    double r[4][4] = {{10, 10, 4, 4}};
    int rn = 1;
    CHECK(mb_glass_damage_expand(f, 2, r, &rn, 300, 600, 2.0, NULL));
    CHECK(rn == 1 && r[0][0] == 10.0 && r[0][2] == 4.0);
  }
  // A shared edge or one pixel of overlap with each bar must not dirty the middle.
  for (int overlap = 0; overlap <= 1; overlap++) {
    float f[MB_INST];
    scene(f);
    double r[][4] = {{0, 0, 300, 80}, {0, 520, 300, 80}, {299.5, 80 - 0.5 * overlap, 0.5, 440 + overlap}};
    int n = 3;
    CHECK(mb_glass_damage_expand(f, 1, r, &n, 300, 600, 2.0, NULL));
    CHECK(n == 3 && r[0][3] == 80 && r[1][3] == 80 && r[2][2] == 0.5);
  }
  // A strip reaching into a bar is trimmed to the expanded capture,
  // whichever of the two is visited first.
  for (int i = 0; i < 2; i++) {
    float f[MB_INST];
    scene(f);
    for (int padded = 0; padded <= 1; padded++) {
      double r[2][4] = {0};
      double *strip = r[i], *bar = r[1 - i];
      strip[0] = 299.5; strip[2] = 0.5; strip[3] = 600;
      bar[2] = 300; bar[3] = padded ? 45 : 80;
      int n = 2;
      CHECK(mb_glass_damage_expand(f, 1, r, &n, 300, 600, 2.0, NULL));
      double edge = padded ? 49 : 80;
      CHECK(n == 2 && bar[0] == 0 && bar[1] == 0 && bar[2] == 300 && bar[3] == edge);
      CHECK(strip[0] == 299.5 && strip[1] == edge && strip[2] == 0.5 && strip[3] == 600 - edge);
    }
  }
  // Padding makes these two captures overlap. The bar reaches both
  // even if the lower one is visited before the upper one.
  for (int reverse = 0; reverse <= 1; reverse++) {
    float f[2 * MB_INST];
    inst(f + reverse * MB_INST, 0, 0, 300, 48, 5, -1);
    inst(f + (1 - reverse) * MB_INST, 0, 58, 300, 48, 5, -2);
    f[7] = f[MB_INST + 7] = 2;
    for (int i = 0; i < 2; i++) {
      double r[2][4] = {0};
      double *strip = r[i], *bar = r[1 - i];
      strip[0] = 299.5; strip[2] = 0.5; strip[3] = 600;
      bar[2] = 300; bar[3] = 44;
      int n = 2;
      CHECK(mb_glass_damage_expand(f, 2, r, &n, 300, 600, 2.0, NULL));
      CHECK(n == 2 && bar[0] == 0 && bar[1] == 0 && bar[2] == 300 && bar[3] == 115);
      CHECK(strip[0] == 299.5 && strip[1] == 115 && strip[2] == 0.5 && strip[3] == 485);
    }
  }
  // 5) rects off the target dropped, overlapping ones merged
  {
    float f[1 * MB_INST] = {0};
    double r[4][4] = {{-50, -50, 10, 10}, {10, 100, 20, 20}, {25, 110, 20, 20}};
    int rn = 3;
    CHECK(mb_glass_damage_expand(f, 0, r, &rn, 300, 600, 2.0, NULL));
    CHECK(rn == 2);
    float g[1 * MB_INST];
    scene(g);
    double s[4][4] = {{-50, -50, 10, 10}, {10, 100, 20, 20}, {25, 110, 20, 20}};
    int sn = 3;
    CHECK(mb_glass_damage_expand(g, 1, s, &sn, 300, 600, 2.0, NULL));
    CHECK(sn == 1 && s[0][0] == 10.0 && s[0][1] == 100.0 && s[0][2] == 35.0 && s[0][3] == 30.0);
  }
  // 6) progressive (kind 5, a[22] < -0.5) and contained (kind 5, a[7] < 0) glass use zero blur margin
  //    (matching grab_of), so a dirty rect in an adjacent column does not chain-react into the sidebar's blur.
  {
    float f[2 * MB_INST];
    // Sidebar progressive blur at x=46..296, y=0..43 (blur=8.5, a[22]=-1.0)
    inst(f, 46.0f, 0.0f, 250.0f, 43.0f, 5, -1.0f);
    f[7] = 8.5f;
    f[22] = -1.0f;
    // Adjacent column dirty rect at x=303..1022, y=0..817 (7pt right of sidebar)
    double r[4][4] = {{303.0, 0.0, 719.0, 817.0}};
    int rn = 1;
    CHECK(mb_glass_damage_expand(f, 1, r, &rn, 1470.0, 866.0, 2.0, NULL));
    CHECK(rn == 1 && r[0][0] == 303.0 && r[0][2] == 719.0);
    // A dirty rect actually inside the progressive blur still expands to the full progressive blur box
    double r2[4][4] = {{100.0, 10.0, 20.0, 20.0}};
    int rn2 = 1;
    CHECK(mb_glass_damage_expand(f, 1, r2, &rn2, 1470.0, 866.0, 2.0, NULL));
    CHECK(rn2 == 1 && r2[0][0] <= 46.0 && r2[0][0] >= 40.0 && r2[0][0] + r2[0][2] >= 296.0 && r2[0][0] + r2[0][2] <= 300.0);
    // Contained frosted glass (kind 5, a[7] = -12.0) also uses zero blur margin
    inst(f, 46.0f, 0.0f, 250.0f, 43.0f, 5, -1.0f);
    f[7] = -12.0f;
    double r3[4][4] = {{303.0, 0.0, 719.0, 817.0}};
    int rn3 = 1;
    CHECK(mb_glass_damage_expand(f, 1, r3, &rn3, 1470.0, 866.0, 2.0, NULL));
    CHECK(rn3 == 1 && r3[0][0] == 303.0 && r3[0][2] == 719.0);
  }
  // 7) a progressive blur's capture reaches max(0, 2*blur - 0.55*|fade|) past the edges it fades out at, within its
  //    clip (mb_prog_capture_reach, as grab_of): glass 0..300 x 0..80, blur 32, fade 40 toward its foot -> reach 42
  //    to 122; bare words below its foot (95..100) widen it, but the reach is from the glass's own box, not past the
  //    words: a change at 126 leaves it be, at 118 takes it, and one beside an edge that does not fade too
  {
    float f[2 * MB_INST];
    inst(f, 0.0f, 0.0f, 300.0f, 80.0f, 5, -1.0f);
    f[7] = 32.0f;
    f[22] = -1.0f;
    f[54] = 80.0f;
    f[55] = 40.0f;
    bare_words(f + MB_INST, 150.0f, 95.0f, 20.0f, 5.0f);
    double below[4][4] = {{100.0, 126.0, 20.0, 5.0}};
    int nb = 1;
    CHECK(mb_glass_damage_expand(f, 2, below, &nb, 400.0, 400.0, 2.0, NULL));
    CHECK(nb == 1 && below[0][0] == 100.0 && below[0][1] == 126.0 && below[0][2] == 20.0 && below[0][3] == 5.0);
    double in_reach[4][4] = {{100.0, 118.0, 20.0, 2.0}};
    int ni = 1;
    CHECK(mb_glass_damage_expand(f, 2, in_reach, &ni, 400.0, 400.0, 2.0, NULL));
    CHECK(ni == 1 && in_reach[0][0] <= 0.0 && in_reach[0][1] <= 0.0 && in_reach[0][0] + in_reach[0][2] >= 300.0 &&
          in_reach[0][1] + in_reach[0][3] >= 122.0 && in_reach[0][1] + in_reach[0][3] <= 126.0);
    double beside[4][4] = {{310.0, 10.0, 20.0, 20.0}};
    int ns = 1;
    CHECK(mb_glass_damage_expand(f, 2, beside, &ns, 400.0, 400.0, 2.0, NULL));
    CHECK(ns == 1 && beside[0][0] == 310.0 && beside[0][2] == 20.0);
    // (and within its clip: a clip at 110 holds the reach there)
    f[19] = 110.0f;
    double clipped[4][4] = {{100.0, 115.0, 20.0, 2.0}};
    int nc = 1;
    CHECK(mb_glass_damage_expand(f, 2, clipped, &nc, 400.0, 400.0, 2.0, NULL));
    CHECK(nc == 1 && clipped[0][1] == 115.0 && clipped[0][3] == 2.0);
  }
  // 7b) wide-fade soft top bar (y=0..110, blur=32, f[55]=-74 -> reach=23.3 to 133.3):
  //     motion +36.3pt below (y=146.3..171.7) does not recapture the top bar; motion at +20pt (y=130..132) still does
  {
    float f[MB_INST];
    inst(f, 0.0f, 0.0f, 300.0f, 110.0f, 5, -1.0f);
    f[7] = 32.0f;
    f[22] = -1.0f;
    f[54] = 110.0f;
    f[55] = -74.0f;
    CHECK(fabs(mb_prog_edge_reach(32.0, -74.0) - 23.3) < 1e-9);
    double spinner[4][4] = {{100.0, 146.3, 16.0, 25.4}};
    int ns = 1;
    CHECK(mb_glass_damage_expand(f, 1, spinner, &ns, 400.0, 400.0, 2.0, NULL));
    CHECK(ns == 1 && spinner[0][0] == 100.0 && spinner[0][1] == 146.3 && spinner[0][2] == 16.0 &&
          fabs(spinner[0][3] - 25.4) < 1e-9);
    double near_edge[4][4] = {{100.0, 130.0, 20.0, 2.0}};
    int nn = 1;
    CHECK(mb_glass_damage_expand(f, 1, near_edge, &nn, 400.0, 400.0, 2.0, NULL));
    CHECK(nn == 1 && near_edge[0][0] <= 0.0 && near_edge[0][1] <= 0.0 &&
          near_edge[0][0] + near_edge[0][2] >= 300.0 &&
          near_edge[0][1] + near_edge[0][3] >= 133.3 && near_edge[0][1] + near_edge[0][3] <= 137.0);
  }
  // 7c) ultra-wide fade (blur=32, f[55]=-120 -> pm=0): capture stays at box y1, y1 + 1 does not recapture under
  //     probed bounds (pad = 2/scale = 1pt), and y1 + 4 (past uncached 2 + 2/scale = 3pt pad) leaves damage untouched
  {
    float f[MB_INST];
    inst(f, 0.0f, 0.0f, 300.0f, 80.0f, 5, -1.0f);
    f[7] = 32.0f;
    f[22] = -1.0f;
    f[54] = 80.0f;
    f[55] = -120.0f;
    double cx0 = 0.0, cy0 = 0.0, cx1 = 300.0, cy1 = 80.0;
    mb_prog_capture_reach(f, 32.0, &cx0, &cy0, &cx1, &cy1);
    CHECK(mb_prog_edge_reach(32.0, -120.0) == 0.0 && cy1 == 80.0);
    double probed_y1p1[4][4] = {{100.0, 81.0, 20.0, 2.0}};
    int np1 = 1;
    pins.mask = 0;
    CHECK(mb_glass_damage_plan(f, 1, probed_y1p1, &np1, 400.0, 400.0, 2.0, NULL, pin_first, NULL, NULL));
    CHECK(np1 == 1 && probed_y1p1[0][0] == 100.0 && probed_y1p1[0][1] == 81.0 &&
          probed_y1p1[0][2] == 20.0 && probed_y1p1[0][3] == 2.0);
    double just_below[4][4] = {{100.0, 84.0, 20.0, 2.0}};
    int nj = 1;
    CHECK(mb_glass_damage_expand(f, 1, just_below, &nj, 400.0, 400.0, 2.0, NULL));
    CHECK(nj == 1 && just_below[0][0] == 100.0 && just_below[0][1] == 84.0 &&
          just_below[0][2] == 20.0 && just_below[0][3] == 2.0);
  }
  // 7d) ultra-narrow fade (blur=32, f[55]=0.5 -> pm=63.725 to 143.725): keeps near-2*blur reach
  {
    float f[MB_INST];
    inst(f, 0.0f, 0.0f, 300.0f, 80.0f, 5, -1.0f);
    f[7] = 32.0f;
    f[22] = -1.0f;
    f[54] = 80.0f;
    f[55] = 0.5f;
    CHECK(fabs(mb_prog_edge_reach(32.0, 0.5) - 63.725) < 1e-9);
    double near_2b[4][4] = {{100.0, 142.0, 20.0, 2.0}};
    int nn = 1;
    CHECK(mb_glass_damage_expand(f, 1, near_2b, &nn, 400.0, 400.0, 2.0, NULL));
    CHECK(nn == 1 && near_2b[0][0] <= 0.0 && near_2b[0][1] <= 0.0 &&
          near_2b[0][0] + near_2b[0][2] >= 300.0 &&
          near_2b[0][1] + near_2b[0][3] >= 143.725 && near_2b[0][1] + near_2b[0][3] <= 148.0);
    double past_2b[4][4] = {{100.0, 148.0, 20.0, 2.0}};
    int np = 1;
    CHECK(mb_glass_damage_expand(f, 1, past_2b, &np, 400.0, 400.0, 2.0, NULL));
    CHECK(np == 1 && past_2b[0][0] == 100.0 && past_2b[0][1] == 148.0 &&
          past_2b[0][2] == 20.0 && past_2b[0][3] == 2.0);
  }
  // An upper miss grows over a lower hit and into a third miss. The lower
  // slot stays reserved through every iteration and cannot be reassigned.
  {
    float f[3 * MB_INST];
    inst(f, 0, 20, 200, 40, 5, -1);
    inst(f + MB_INST, 100, 20, 40, 40, 5, -2);
    inst(f + 2 * MB_INST, 136, 20, 40, 40, 5, -3);
    double dirty[1][4] = {{110, 30, 2, 2}};
    int n = 1;
    CHECK(mb_glass_damage_plan(f, 3, dirty, &n, 300, 100, 1, NULL, pin_first, NULL, NULL));
    CHECK(n == 1 && dirty[0][0] == 98 && dirty[0][2] == 80);
    CHECK(mb_damage_slot(&pins, 0) == 3 && mb_damage_slot(&pins, 1) == -1);
    CHECK(!mb_damage_pin(&pins, 1, 3, 1) && !mb_damage_pin(&pins, 2, 4, 1));
    CHECK(mb_damage_pin(&pins, 0, 3, 1));
  }
  test_shared_capture(4, 1, 0);
  test_shared_capture(9, 2, 0);
  test_shared_capture(4, 2, 1);
  test_shared_capture(8, 0, 1);
  test_shared_capture(14, 0, 1);
  test_shared_capture(15, 0, 1);
  test_scratch_invisible_glass();
  test_scratch_expansion();
  // 8) MBGlassCopies SSOT state machine boundaries:
  //    (a) i == 0 !hit glass updates bound/at;
  //    (b) crossing k == 8/14/15 boundary resets bound even when next !hit glass has same tid;
  //    (c) D3D backdrop stream mirror (mb_glass_copy_reset) resets bound between same-tid glasses;
  //    (d) consecutive same-tid instances share one copy interval.
  {
    // (a) i == 0 !hit glass (-1), then hit rect (0), then hit glass (-1)
    MBGlassCopies with_i0 = {0}, without_i0 = {0};
    mb_glass_copy_step(&with_i0, 5, -1.0f, 0);   // i==0 !hit
    mb_glass_copy_step(&with_i0, 0, 0.0f, 0);    // i==1 hit -> picked 0..1
    mb_glass_copy_taken(&with_i0, 0.0f, 0);
    mb_glass_copy_step(&with_i0, 5, -1.0f, 1);   // i==2 hit (reuses copy at 0)
    mb_glass_copy_taken(&with_i0, -1.0f, 1);
    CHECK(with_i0.bound == -1.0f && with_i0.at == 0);

    mb_glass_copy_step(&without_i0, 0, 0.0f, 0); // i==0 hit -> picked 0..1
    mb_glass_copy_taken(&without_i0, 0.0f, 0);
    mb_glass_copy_step(&without_i0, 5, -1.0f, 1);// i==1 hit (new copy at 1)
    mb_glass_copy_taken(&without_i0, -1.0f, 1);
    CHECK(without_i0.bound == -1.0f && without_i0.at == 1);
    CHECK(with_i0.said != without_i0.said);

    // (b) crossing k == 8, 14, 15 followed by !hit glass with same tid == -1
    const int bounds[3] = {8, 14, 15};
    for (int b = 0; b < 3; b++) {
      MBGlassCopies crossed = {0}, uncrossed = {0}, no_nhit = {0};
      // crossed: hit(-1) -> boundary(k) -> !hit(-1) -> hit(0) -> hit(-1)
      mb_glass_copy_step(&crossed, 5, -1.0f, 0);
      mb_glass_copy_taken(&crossed, -1.0f, 0);
      mb_glass_copy_step(&crossed, bounds[b], 0.0f, 1);
      CHECK(crossed.bound == 0.0f);
      mb_glass_copy_step(&crossed, 5, -1.0f, 1); // !hit same tid after boundary
      CHECK(crossed.bound == -1.0f && crossed.at == 1);
      mb_glass_copy_step(&crossed, 0, 0.0f, 1);
      mb_glass_copy_taken(&crossed, 0.0f, 1);
      mb_glass_copy_step(&crossed, 5, -1.0f, 2);
      mb_glass_copy_taken(&crossed, -1.0f, 2);

      // uncrossed: hit(-1) -> hit(0) -> hit(-1) (copy still at 0)
      mb_glass_copy_step(&uncrossed, 5, -1.0f, 0);
      mb_glass_copy_taken(&uncrossed, -1.0f, 0);
      mb_glass_copy_step(&uncrossed, 0, 0.0f, 1);
      mb_glass_copy_taken(&uncrossed, 0.0f, 1);
      mb_glass_copy_step(&uncrossed, 5, -1.0f, 2);
      mb_glass_copy_taken(&uncrossed, -1.0f, 2);

      // no_nhit: hit(-1) -> boundary(k) -> hit(0) -> hit(-1) (copy taken at 2)
      mb_glass_copy_step(&no_nhit, 5, -1.0f, 0);
      mb_glass_copy_taken(&no_nhit, -1.0f, 0);
      mb_glass_copy_step(&no_nhit, bounds[b], 0.0f, 1);
      mb_glass_copy_step(&no_nhit, 0, 0.0f, 1);
      mb_glass_copy_taken(&no_nhit, 0.0f, 1);
      mb_glass_copy_step(&no_nhit, 5, -1.0f, 2);
      mb_glass_copy_taken(&no_nhit, -1.0f, 2);

      CHECK(crossed.said != uncrossed.said);
      CHECK(crossed.said != no_nhit.said);
      CHECK(uncrossed.said != no_nhit.said);
    }

    // (c) D3D is_backdrop_stream mirror: mb_glass_copy_reset between two same-tid glasses
    MBGlassCopies with_stream = {0}, without_stream = {0};
    mb_glass_copy_step(&with_stream, 5, -1.0f, 0);
    mb_glass_copy_taken(&with_stream, -1.0f, 0);
    mb_glass_copy_step(&with_stream, 4, 20001.0f, 1);
    mb_glass_copy_reset(&with_stream); // !hit ready backdrop stream
    mb_glass_copy_step(&with_stream, 5, -1.0f, 1);
    mb_glass_copy_taken(&with_stream, -1.0f, 1);

    mb_glass_copy_step(&without_stream, 5, -1.0f, 0);
    mb_glass_copy_taken(&without_stream, -1.0f, 0);
    mb_glass_copy_step(&without_stream, 5, -1.0f, 1);
    mb_glass_copy_taken(&without_stream, -1.0f, 1);
    CHECK(with_stream.at == 1 && without_stream.at == 0);
    CHECK(with_stream.said != without_stream.said);

    // (e) kind 11 negative gradient offset (slot 20 < 0) and kind 2 popover arrow (slot 20 <= -2.5) are NOT glass captures
    MBGlassCopies with_grad = {0}, plain = {0};
    mb_glass_copy_step(&with_grad, 5, -1.0f, 0);
    mb_glass_copy_taken_kind(&with_grad, 5, -1.0f, 0);
    mb_glass_copy_step(&with_grad, 11, -0.0481f, 1);
    mb_glass_copy_taken_kind(&with_grad, 11, -0.0481f, 1);
    mb_glass_copy_step(&with_grad, 2, -100.0f, 2);
    mb_glass_copy_taken_kind(&with_grad, 2, -100.0f, 2);
    mb_glass_copy_step(&with_grad, 5, -1.0f, 3);
    mb_glass_copy_taken_kind(&with_grad, 5, -1.0f, 3);

    mb_glass_copy_step(&plain, 5, -1.0f, 0);
    mb_glass_copy_taken_kind(&plain, 5, -1.0f, 0);
    mb_glass_copy_step(&plain, 0, 0.0f, 1);
    mb_glass_copy_step(&plain, 0, 0.0f, 2);
    mb_glass_copy_step(&plain, 5, -1.0f, 3);
    mb_glass_copy_taken_kind(&plain, 5, -1.0f, 3);
    CHECK(with_grad.bound == -1.0f && with_grad.at == 0);
    CHECK(with_grad.said == plain.said);

    // Non-glass instances with negative slot 20 must not create bogus glass damage groups
    float gf[4 * MB_INST];
    inst(gf + 0 * MB_INST, 0, 0, 320, 230, 0, 0);
    inst(gf + 1 * MB_INST, 10, 10, 40, 40, 11, -0.0481f);
    inst(gf + 2 * MB_INST, 60, 10, 40, 40, 11, -1.5f);
    inst(gf + 3 * MB_INST, 120, 10, 40, 40, 2, -100.0f);
    double gd[1][4] = {{15, 15, 20, 20}};
    int gn = 1;
    CHECK(mb_glass_damage_plan(gf, 4, gd, &gn, 320, 230, 2, NULL, NULL, NULL, NULL));
    CHECK(gn == 1 && gd[0][0] == 15 && gd[0][1] == 15 && gd[0][2] == 20 && gd[0][3] == 20);
  }
  if (!failed) printf("glass_damage_test: OK\n");
  return failed;
}
