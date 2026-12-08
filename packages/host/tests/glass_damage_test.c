// Unit tests for packages/host/native/glass_damage.h: host-added dirty rectangles closed over the glass captures they
// meet, bare adaptive words (slot 23 below 0) reaching the capture of the glass they follow by their whole box, a lens's
// children (kind 8) left out, and words a donor's capture serves (donor_of) left out of the glass they follow.
#include <math.h>
#include <stdio.h>
#include <string.h>

#define MB_INST 60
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

int main(void) {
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
  if (!failed) printf("glass_damage_test: OK\n");
  return failed;
}
