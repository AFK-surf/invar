// groups.h on its own: what it keeps stays as large as what is kept at once, and headers are drawn out as it says.
//   cc -Ipackages/host/native packages/host/native/groups_test.c -o groups_test -lm && ./groups_test
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// (each table made: groups.h makes them with calloc alone)
static int tables, calloc_fails;
static void *counted_calloc(size_t n, size_t size) {
  if (calloc_fails) return NULL;
  tables++;
  return calloc(n, size);
}
#define calloc counted_calloc
#include "groups.h"
#undef calloc

static int checks;
#define CHECK(c)                                                  \
  do {                                                            \
    checks++;                                                     \
    if (!(c)) {                                                   \
      fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c);     \
      exit(1);                                                    \
    }                                                             \
  } while (0)

#define N MB_GROUP_INST
#define POISON 12345.5

static void inst_at(float *e, float x, float y, float kind) {
  memset(e, 0, sizeof(float) * N);
  e[0] = x;
  e[1] = y;
  e[2] = 10.0f;
  e[3] = 20.0f;
  e[5] = kind;
  e[18] = e[19] = 1e9f;
}

static void head_at(float *e, float x, float y, int id, int first, int n) {
  memset(e, 0, sizeof(float) * N);
  e[0] = x;
  e[1] = y;
  e[5] = MB_GROUP_HEAD;
  e[12] = (float)id;
  e[13] = (float)first;
  e[14] = (float)n;
}

static void poison(float *e, int n) {
  for (int j = 0; j < n * N; j++) e[j] = j % 2 ? (float)POISON : NAN;
}

static void forget(void) {
  for (size_t i = 0; i < mb_groups_cap; i++)
    if (mb_groups[i].id > 0) mb_host_group_drop(mb_groups[i].id);
  CHECK(mb_groups_live == 0);
  free(mb_groups);
  mb_groups = NULL;
  mb_groups_cap = mb_groups_taken = 0;
  tables = 0;
}

static void counted(void) {
  size_t live = 0, gone = 0;
  for (size_t i = 0; i < mb_groups_cap; i++) {
    live += mb_groups[i].id > 0;
    gone += mb_groups[i].id < 0;
  }
  CHECK(live == mb_groups_live && live + gone == mb_groups_taken);
  CHECK(mb_groups_taken * 2 < mb_groups_cap + 1);
}

static void test_churn(void) {
  float e[N];
  double m[1] = {0};
  inst_at(e, 1, 2, 0);
  for (int id = 1; id <= 100000; id++) {
    mb_host_group_set(id, e, m, 1);
    CHECK(mb_group_find(id));
    mb_host_group_drop(id);
  }
  counted();
  CHECK(mb_groups_live == 0);
  // (never more places; each time put again, a quarter of them at least taken since)
  CHECK(mb_groups_cap <= 256);
  CHECK(tables <= 1 + 100000 / 64);
  printf("churn, 0 kept: cap %zu, tables %d\n", mb_groups_cap, tables);
  forget();

  // a window of rows over a long list, the oldest let go as one more comes in
  static const int windows[] = {1, 60, 62, 63, 64, 100, 120, 125, 126, 127, 128, 140, 154, 160, 179, 200, 254, 256, 310, 358, 600};
  for (size_t w = 0; w < sizeof windows / sizeof *windows; w++) {
    int held = windows[w];
    for (int id = 1; id <= 100000; id++) {
      e[0] = id;
      mb_host_group_set(id, e, m, 1);
      if (id > held) mb_host_group_drop(id - held);
    }
    counted();
    CHECK(mb_groups_live == (size_t)held);
    size_t fits = 256;
    while (fits < (size_t)(held + 1) * 8) fits *= 2;
    CHECK(mb_groups_cap <= fits);
    CHECK((size_t)tables <= 5 + 100000 / (mb_groups_cap / 4));
    for (int id = 100000 - held + 1; id <= 100000; id++) {
      mb_group *g = mb_group_find(id);
      CHECK(g && g->inst[0] == id);
    }
    CHECK(!mb_group_find(100000 - held));
    printf("churn, %d kept: cap %zu, tables %d\n", held, mb_groups_cap, tables);
    forget();
  }

  // the same group set again and again
  for (int i = 0; i < 100000; i++) mb_host_group_set(7, e, m, 1);
  CHECK(mb_groups_live == 1 && mb_groups_taken == 1 && tables == 1);
  forget();
}

static void test_insert(void) {
  float e[N];
  double m[1] = {0};
  inst_at(e, 1, 2, 0);
  size_t cap = 0;
  for (int id = 1; id <= 1000; id++) {
    int was = tables;
    mb_host_group_set(id, e, m, 1);
    if (tables != was) {
      // (each table made twice the one before it, never as many again)
      CHECK(tables == was + 1);
      CHECK(mb_groups_cap == (cap ? cap * 2 : 256));
    }
    cap = mb_groups_cap;
  }
  counted();
  // 256, 512, 1024, 2048
  CHECK(mb_groups_cap == 2048 && tables == 4 && mb_groups_live == 1000);
  for (int id = 1; id <= 1000; id++) CHECK(mb_group_find(id));
  printf("1000 kept: cap %zu, tables %d\n", mb_groups_cap, tables);
  forget();
}

static void test_no_group(void) {
  float e[N];
  double m[1] = {0};
  inst_at(e, 1, 2, 0);
  mb_host_group_drop(3);
  mb_host_group_set(3, e, m, 1);
  mb_host_group_drop(0);
  mb_host_group_drop(-1);
  mb_host_group_set(0, e, m, 1);
  mb_host_group_set(-1, e, m, 1);
  mb_host_group_drop(4);
  counted();
  CHECK(mb_groups_live == 1 && mb_groups_taken == 1);
  mb_host_group_drop(3);
  mb_host_group_drop(3);
  mb_host_group_drop(-1);
  counted();
  CHECK(mb_groups_live == 0);
  forget();
}

static void test_part(void) {
  // three of which the second and third are said, moved, the band's pieces on, the clip's y alone moved
  float g[3 * N];
  double m[3] = {0, 2 | 8, 0};
  inst_at(g, 1, 1, 0);
  inst_at(g + N, 0.1f, 0.7f, 11);
  g[N + 12] = 3;
  g[N + 13] = 2;
  g[N + 16] = 1, g[N + 17] = 2, g[N + 18] = 300, g[N + 19] = 400;
  inst_at(g + 2 * N, 5, 6, 0);
  mb_host_group_set(7, g, m, 3);
  // (kept as its own: what it was made from may go)
  poison(g, 3);

  // a ground, the header and its poisoned room, one after it, the pieces of shapes at the tail
  float f[6 * N];
  inst_at(f, 0, 0, 0);
  head_at(f + N, 0.2f, 0.1f, 7, 1, 2);
  f[N + 15] = 5;
  poison(f + 2 * N, 1);
  inst_at(f + 3 * N, 8, 9, 1);
  for (int k = 4; k < 6; k++) {
    for (int j = 0; j < N; j++) f[k * N + j] = (float)(k * 100 + j + 0.1);
    f[k * N + 5] = 12;
  }
  float o[6 * N];
  mb_groups_floats(o, f, 6);
  for (int j = 0; j < N; j++) {
    CHECK(o[j] == f[j]);
    for (int k = 3; k < 6; k++) CHECK(o[k * N + j] == f[k * N + j]);
  }
  const float *a = o + N, *b = o + 2 * N;
  // (moved in float32, matching damage::Groups bit-for-bit; kind 11 slot 12 is atlas u, not shifted by seg_by)
  CHECK(a[0] == (0.1f + 0.2f) && a[1] == (0.7f + 0.1f));
  CHECK(a[12] == 3 && a[13] == 2);
  CHECK(a[16] == 1 && a[17] == (2.0f + 0.1f) && a[18] == 300 && a[19] == (400.0f + 0.1f));
  CHECK(b[0] == (5.0f + 0.2f) && b[1] == (6.0f + 0.1f) && b[12] == 0 && b[5] == 0);
  for (int j = 0; j < 2 * N; j++) CHECK(!isnan(o[N + j]) && o[N + j] != (float)POISON);

  // float32 translation matches native float32 add bit-for-bit
  for (int i = 1; i < 1000; i++) {
    float x = (float)(i * 0.1), dx = (float)(i * 0.37);
    inst_at(g, x, 0, 0);
    mb_host_group_set(8, g, m, 1);
    head_at(f, dx, 0, 8, 0, 1);
    mb_groups_floats(o, f, 1);
    CHECK(o[0] == (float)(x + dx));
  }
  forget();
}

static void test_moves(void) {
  // each bit of an instance's moves moves its own numbers alone
  static const int slots[13][2] = {{16, 0}, {17, 0}, {18, 0}, {19, 0}, {40, 0}, {41, 0}, {42, 0},
                                   {43, 0}, {33, 34}, {52, 0}, {54, 0}, {56, 0}, {58, 0}};
  static const int down[13] = {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 1, 0, 0};
  for (int bit = 0; bit < 13; bit++) {
    float g[N], f[N];
    double m[1] = {(double)(1 << bit)};
    for (int j = 0; j < N; j++) g[j] = (float)(1000 + j);
    g[5] = 0;
    mb_host_group_set(5, g, m, 1);
    head_at(f, 0.25f, 0.5f, 5, 0, 1);
    float o[N];
    mb_groups_floats(o, f, 1);
    for (int j = 0; j < N; j++) {
      float want = g[j];
      if (j == 0) want += 0.25f;
      if (j == 1) want += 0.5f;
      if (j == slots[bit][0]) want += down[bit] ? 0.5f : 0.25f;
      if (slots[bit][1] && j == slots[bit][1]) want += 0.5f;
      CHECK(o[j] == want);
    }
  }
  forget();
}

static void test_clip(void) {
  float g[4 * N], f[4 * N];
  double m[4] = {0, 0, 0, 0};
  // a round clip with no outer: cut, the corners of the sides that moved square
  inst_at(g, 0, 0, 0);
  g[16] = 0, g[17] = 0, g[18] = 100, g[19] = 100;
  for (int j = 24; j < 32; j++) g[j] = 8;
  // a round clip with an outer: the outer cut, the clip as it was
  memcpy(g + N, g, sizeof(float) * N);
  g[N + 40] = 0, g[N + 41] = 0, g[N + 42] = 100, g[N + 43] = 100;
  // a square clip with an outer: the clip cut
  memcpy(g + 2 * N, g + N, sizeof(float) * N);
  for (int j = 24; j < 32; j++) g[2 * N + j] = 0;
  // a round clip with an exclusion outer (negative radii): inner cut, exclusion hole preserved untouched
  memcpy(g + 3 * N, g + N, sizeof(float) * N);
  for (int j = 44; j < 48; j++) g[3 * N + j] = -12;
  mb_host_group_set(5, g, m, 4);
  head_at(f, 0, 0, 5, 0, 4);
  f[16] = -5, f[17] = 10, f[18] = 1000, f[19] = 100;
  poison(f + N, 3);
  float o[4 * N];
  mb_groups_floats(o, f, 4);
  CHECK(o[16] == 0 && o[17] == 10 && o[18] == 100 && o[19] == 100);
  CHECK(o[24] == 0 && o[25] == 0 && o[26] == 8 && o[27] == 8 && o[28] == 0 && o[29] == 0 && o[30] == 8 && o[31] == 8);
  CHECK(o[N + 17] == 0 && o[N + 24] == 8 && o[N + 40] == 0 && o[N + 41] == 10 && o[N + 43] == 100);
  CHECK(o[2 * N + 17] == 10 && o[2 * N + 41] == 0);
  CHECK(o[3 * N + 17] == 10 && o[3 * N + 24] == 0 && o[3 * N + 25] == 0 && o[3 * N + 26] == 8);
  CHECK(o[3 * N + 40] == 0 && o[3 * N + 41] == 0 && o[3 * N + 42] == 100 && o[3 * N + 43] == 100);
  CHECK(o[3 * N + 44] == -12 && o[3 * N + 45] == -12 && o[3 * N + 46] == -12 && o[3 * N + 47] == -12);
  forget();
}

// A rounded clip (0, 0)-(100, 100), its corners 26, cut to (-50, -50)-(150, `foot`), its outer an exclusion's (`out`,
// which it keeps) or none: the corners at its foot, -1 where the two differ; whether it took its own shape as its outer.
static float cut_foot_corner(float foot, int out, int *own) {
  float e[N] = {0};
  e[18] = 100.0f;
  e[19] = 100.0f;
  for (int j = 24; j < 32; j++) e[j] = 26.0f;
  if (out) {
    e[40] = 200.0f, e[41] = 200.0f, e[42] = 220.0f, e[43] = 220.0f;
    for (int j = 44; j < 48; j++) e[j] = -4.0f;
  }
  mb_group_inst_moved(e, 0, 0.0f, 0.0f, 0.0f, 1, -50.0f, -50.0f, 150.0f, foot);
  CHECK(e[24] == 26.0f && e[25] == 26.0f && e[28] == 26.0f && e[29] == 26.0f);
  *own = e[40] == 0.0f && e[41] == 0.0f && e[42] == 100.0f && e[43] == 100.0f && e[44] == 26.0f && e[47] == 26.0f &&
         e[48] == 26.0f && e[51] == 26.0f;
  if (out) CHECK(e[40] == 200.0f && e[44] == -4.0f);
  return e[26] == e[27] && e[26] == e[30] && e[26] == e[31] ? e[26] : -1.0f;
}

static void test_clip_hair(void) {
  int own = 0;
  // with no outer, a cut moving its foot more than no pixel shows (MB_CLIP_LEAST) squares those corners and keeps
  // what is left of their curves as its outer, its own shape uncut (#995): the same curve cut, however little
  CHECK(cut_foot_corner(99.995f, 0, &own) == 26.0f && !own);
  CHECK(cut_foot_corner(99.7f, 0, &own) == 0.0f && own);
  CHECK(cut_foot_corner(99.5f, 0, &own) == 0.0f && own);
  CHECK(cut_foot_corner(99.4f, 0, &own) == 0.0f && own);
  CHECK(cut_foot_corner(98.0f, 0, &own) == 0.0f && own);
  // where its outer slot is taken (an exclusion's): a cut by a hair (MB_CLIP_HAIR) or less keeps the corners round, one
  // by more squares them
  CHECK(cut_foot_corner(99.7f, 1, &own) == 26.0f && !own);
  CHECK(cut_foot_corner(99.5f, 1, &own) == 26.0f && !own);
  CHECK(cut_foot_corner(99.4f, 1, &own) == 0.0f && !own);
  CHECK(cut_foot_corner(98.0f, 1, &own) == 0.0f && !own);
  // the same through a header: a top cut by 0.3 and a left by 2 square the corners they move, its own shape its outer
  float g[N], f[N];
  double m[1] = {0};
  inst_at(g, 0, 0, 0);
  g[16] = 0, g[17] = 0, g[18] = 100, g[19] = 100;
  for (int j = 24; j < 32; j++) g[j] = 26;
  mb_host_group_set(6, g, m, 1);
  head_at(f, 0, 0, 6, 0, 1);
  f[16] = 2, f[17] = 0.3f, f[18] = 1000, f[19] = 1000;
  float o[N];
  mb_groups_floats(o, f, 1);
  CHECK(o[16] == 2 && o[17] == 0.3f && o[18] == 100 && o[19] == 100);
  CHECK(o[24] == 0 && o[25] == 0 && o[26] == 26 && o[27] == 0);
  CHECK(o[28] == 0 && o[29] == 0 && o[30] == 26 && o[31] == 0);
  CHECK(o[40] == 0 && o[41] == 0 && o[42] == 100 && o[43] == 100);
  for (int j = 44; j < 52; j++) CHECK(o[j] == 26);
  forget();
  // a cut past its corners' curves (a circle's, s < 0: its radius) squares them and gives it no outer; one into them,
  // that curve kept as its outer
  float e[N] = {0};
  e[18] = 100.0f;
  e[19] = 100.0f;
  for (int j = 24; j < 28; j++) e[j] = 26.0f, e[j + 4] = -1.0f;
  mb_group_inst_moved(e, 0, 0.0f, 0.0f, 0.0f, 1, -50.0f, 26.0f, 150.0f, 150.0f);
  CHECK(e[17] == 26.0f && e[24] == 0.0f && e[25] == 0.0f && e[26] == 26.0f && e[27] == 26.0f);
  for (int j = 40; j < 52; j++) CHECK(e[j] == 0.0f);
  memset(e, 0, sizeof e);
  e[18] = 100.0f;
  e[19] = 100.0f;
  for (int j = 24; j < 28; j++) e[j] = 26.0f, e[j + 4] = -1.0f;
  mb_group_inst_moved(e, 0, 0.0f, 0.0f, 0.0f, 1, -50.0f, 25.5f, 150.0f, 150.0f);
  CHECK(e[17] == 25.5f && e[24] == 0.0f && e[25] == 0.0f);
  CHECK(e[40] == 0.0f && e[41] == 0.0f && e[42] == 100.0f && e[43] == 100.0f && e[44] == 26.0f && e[48] == -1.0f);
  // an exclusion's outer (< 0) already: left as it is, not taken over
  memset(e, 0, sizeof e);
  e[18] = 100.0f;
  e[19] = 100.0f;
  for (int j = 24; j < 28; j++) e[j] = 26.0f;
  e[40] = -10.0f, e[41] = -10.0f, e[42] = 20.0f, e[43] = 20.0f;
  for (int j = 44; j < 48; j++) e[j] = -4.0f;
  mb_group_inst_moved(e, 0, 0.0f, 0.0f, 0.0f, 1, -50.0f, 3.0f, 150.0f, 150.0f);
  CHECK(e[17] == 3.0f && e[24] == 0.0f && e[40] == -10.0f && e[42] == 20.0f && e[44] == -4.0f);
}

static void test_nested(void) {
  float row[2 * N];
  double m[4] = {0, 0, 0, 0};
  // (each kept whatever its clip: an instance with 20 set is never culled (mb_inst_cull_grow), so where it is drawn
  // out is seen however far the frame's header moves it past its clip)
  inst_at(row, 1, 2, 0);
  row[20] = 1;
  inst_at(row + N, 3, 4, 11);
  row[N + 20] = 1;
  row[N + 12] = 1;
  mb_host_group_set(7, row, m, 2);
  // a list of two of the row and one of its own between, in a list of that
  float list[3 * N];
  head_at(list, 10, 20, 7, 0, 2);
  list[15] = 100;
  list[16] = 5, list[17] = 6, list[18] = 70, list[19] = 80;
  inst_at(list + N, 30, 40, 1);
  list[N + 20] = 1;
  head_at(list + 2 * N, 50, 60, 7, 1, 1);
  mb_host_group_set(8, list, m, 3);
  float outer[N];
  head_at(outer, 1000, 2000, 8, 0, 4);
  mb_host_group_set(9, outer, m, 1);

  float f[6 * N];
  head_at(f, 10000, 20000, 9, 0, 6);
  f[15] = 7;
  f[16] = 1, f[17] = 10, f[18] = 60, f[19] = 1000;
  poison(f + N, 5);
  float o[6 * N];
  // (it says more than it holds: nothing there, compacted out)
  CHECK(mb_groups_floats(o, f, 6) == 4);
  CHECK(o[0] == 11011 && o[1] == 22022);
  CHECK(o[N] == 11013 && o[N + 1] == 22024 && o[N + 12] == 1);
  CHECK(o[2 * N] == 11030 && o[2 * N + 1] == 22040 && o[2 * N + 5] == 1);
  CHECK(o[3 * N] == 11053 && o[3 * N + 1] == 22064 && o[3 * N + 12] == 1);
  // (the header's own clip and the outer's, as much of both; none of its own: the outer's)
  CHECK(o[16] == 5 && o[17] == 10 && o[18] == 60 && o[19] == 80);
  CHECK(o[3 * N + 16] == 1 && o[3 * N + 17] == 10 && o[3 * N + 18] == 60 && o[3 * N + 19] == 1000);

  // fewer than it holds: cut off there, what is after it as it is
  head_at(f, 0, 0, 8, 0, 1);
  inst_at(f + N, 77, 78, 0);
  CHECK(mb_groups_floats(o, f, 2) == 2);
  CHECK(o[0] == 11 && o[N] == 77);
  // more than the frame has room for; a part of a group past what it holds, one not kept, of no number: nothing
  head_at(f, 0, 0, 8, 0, 100);
  poison(f + N, 1);
  CHECK(mb_groups_floats(o, f, 2) == 2);
  CHECK(o[0] == 11 && o[N] == 13);
  static const int none[4][3] = {{7, 1, 2}, {7, -1, 2}, {6, 0, 2}, {0, 0, 2}};
  for (int i = 0; i < 4; i++) {
    head_at(f, 0, 0, none[i][0], none[i][1], none[i][2]);
    poison(f + N, 1);
    CHECK(mb_groups_floats(o, f, 2) == 0);
  }
  // how many said as none: one
  head_at(f, 0, 0, 7, 0, 0);
  mb_groups_floats(o, f, 2);
  CHECK(o[0] == 1);
  forget();
}

static void test_round(void) {
  // groups that come round to themselves: a header first, one after an instance, two of each other
  float g[3 * N], f[40 * N];
  double m[3] = {0};
  static float o[40 * N];
  head_at(g, 1, 1, 7, 0, 40);
  inst_at(g + N, 5, 5, 0);
  mb_host_group_set(7, g, m, 2);
  head_at(f, 0, 0, 7, 0, 40);
  poison(f + N, 39);
  mb_groups_floats(o, f, 40);
  for (int j = 0; j < 40 * N; j++) CHECK(!isnan(o[j]) && o[j] != (float)POISON);
  inst_at(g, 5, 5, 0);
  head_at(g + N, 1, 1, 7, 0, 40);
  head_at(g + 2 * N, 2, 2, 7, 0, 40);
  mb_host_group_set(7, g, m, 3);
  // (what it said past what it draws: compacted out, the count returned what is drawn)
  CHECK(mb_groups_floats(o, f, 40) == 8);
  for (int i = 0; i < 8; i++) CHECK(o[i * N] == 5 + i);
  head_at(g, 0, 0, 8, 0, 40);
  mb_host_group_set(7, g, m, 1);
  head_at(g, 0, 0, 7, 0, 40);
  mb_host_group_set(8, g, m, 1);
  CHECK(mb_groups_floats(o, f, 40) == 0);
  forget();
}

static void test_no_room(void) {
  // no table to be made: none kept at first, then those here as they are, as many as fit, the rest not kept
  float e[N], f[N];
  double m[1] = {0};
  float o[N];
  inst_at(e, 1, 2, 0);
  calloc_fails = 1;
  mb_host_group_set(1, e, m, 1);
  CHECK(mb_groups_cap == 0 && !mb_group_find(1));
  mb_host_group_drop(1);
  head_at(f, 0, 0, 1, 0, 1);
  CHECK(mb_groups_floats(o, f, 1) == 0);
  calloc_fails = 0;
  mb_host_group_set(1, e, m, 1);
  calloc_fails = 1;
  for (int id = 2; id <= 1000; id++) mb_host_group_set(id, e, m, 1);
  CHECK(mb_groups_cap == 256 && mb_groups_live == 255 && mb_groups_taken == 255);
  for (int id = 1; id <= 1000; id++) CHECK(!mb_group_find(id) == (id > 255));
  for (int id = 1; id <= 255; id++) mb_host_group_drop(id);
  mb_host_group_set(2000, e, m, 1);
  CHECK(!mb_group_find(2000));
  calloc_fails = 0;
  for (int id = 1; id <= 1000; id++) mb_host_group_set(id, e, m, 1);
  for (int id = 1; id <= 1000; id++) CHECK(mb_group_find(id));
  counted();
  forget();
}

static void test_cull(void) {
  // off-clip geometry compacted out, order kept, the count returned what is drawn
  float f[7 * N];
  float o[7 * N];
  inst_at(f, 1, 1, 0);
  inst_at(f + N, 5000, 5, 1);
  f[N + 18] = 100, f[N + 19] = 100;
  inst_at(f + 2 * N, 2, 2, 4);
  f[2 * N + 18] = 1, f[2 * N + 19] = 1;
  inst_at(f + 3 * N, 3, 3, 0);
  f[3 * N + 16] = 50, f[3 * N + 18] = 10;
  inst_at(f + 4 * N, 4, 4, 2);
  // (a shadow's blur grows it: 3 a sigma and 2 more, so one 6 past its clip is still drawn)
  f[4 * N + 7] = 2;
  f[4 * N + 16] = 20, f[4 * N + 18] = 100, f[4 * N + 19] = 100;
  for (int k = 5; k < 7; k++) {
    for (int j = 0; j < N; j++) f[k * N + j] = k * 100 + j + 0.1;
    f[k * N + 5] = 12;
  }
  CHECK(mb_groups_floats(o, f, 7) == 5);
  CHECK(o[0] == 1 && o[N] == 2 && o[N + 5] == 4 && o[2 * N] == 4 && o[2 * N + 5] == 2);
  // (an image is never culled, however far from its clip; the shapes' pieces stay at the tail as they were)
  for (int k = 3; k < 5; k++)
    for (int j = 0; j < N; j++) CHECK(o[k * N + j] == (float)f[(k + 2) * N + j]);
  // a lens's children all kept, off-clip or not: the lens counts them
  inst_at(f, 0, 0, 8);
  f[12] = 2;
  inst_at(f + N, 9000, 9000, 0);
  f[N + 18] = 10, f[N + 19] = 10;
  inst_at(f + 2 * N, 9000, 9000, 1);
  f[2 * N + 18] = 10, f[2 * N + 19] = 10;
  inst_at(f + 3 * N, 9000, 9000, 1);
  f[3 * N + 18] = 10, f[3 * N + 19] = 10;
  CHECK(mb_groups_floats(o, f, 4) == 3);
  CHECK(o[5] == 8 && o[N] == 9000 && o[2 * N] == 9000);
  // a rounded clip turned inside out still covers near its corner: not culled
  inst_at(f, 0, 0, 0);
  f[16] = 5, f[17] = 5, f[18] = 0, f[19] = 0;
  for (int j = 24; j < 28; j++) f[j] = 4;
  CHECK(mb_groups_floats(o, f, 1) == 1);
  // a group of rows wholly past its header's clip skipped at once; one wholly in it drawn out as it is
  float g[2 * N];
  double m[2] = {0, 0};
  inst_at(g, 0, 0, 0);
  inst_at(g + N, 0, 30, 1);
  // (no clip of their own: one that takes all)
  for (int i = 0; i < 2; i++) g[i * N + 16] = g[i * N + 17] = -1e6, g[i * N + 18] = g[i * N + 19] = 1e6;
  mb_host_group_set(3, g, m, 2);
  mb_group *kept = mb_group_find(3);
  CHECK(kept && kept->all_cullable && kept->all_unclipped && kept->min_x == -1 && kept->max_y == 50);
  head_at(f, 0, 500, 3, 0, 2);
  f[16] = 0, f[17] = 0, f[18] = 100, f[19] = 100;
  inst_at(f + 2 * N, 7, 7, 0);
  CHECK(mb_groups_floats(o, f, 3) == 1 && o[0] == 7);
  head_at(f, 10, 20, 3, 0, 2);
  f[16] = 0, f[17] = 0, f[18] = 100, f[19] = 100;
  CHECK(mb_groups_floats(o, f, 3) == 3 && o[0] == 10 && o[1] == 20 && o[N + 1] == 50 && o[2 * N] == 7);
  // (cut to the header's clip)
  CHECK(o[19] == 100 && o[N + 19] == 100);
  // every instance in its place (mb_groups_floats_all, as damage::Groups draws it out): the group past the clip
  // drawn out where it is, a part said past its end and one not kept zeros, the count the frame's
  head_at(f, 0, 500, 3, 0, 2);
  f[16] = 0, f[17] = 0, f[18] = 100, f[19] = 100;
  poison(f + N, 1);
  head_at(f + 2 * N, 0, 0, 77, 0, 2);
  poison(f + 3 * N, 1);
  head_at(f + 4 * N, 0, 0, 3, 1, 2);
  poison(f + 5 * N, 1);
  inst_at(f + 6 * N, 9000, 9000, 0);
  f[6 * N + 18] = 10, f[6 * N + 19] = 10;
  CHECK(mb_groups_floats_all(o, f, 7) == 7);
  CHECK(o[1] == 500 && o[N + 1] == 530 && o[6 * N] == 9000);
  for (int j = 2 * N; j < 6 * N; j++) CHECK(o[j] == 0);
  CHECK(mb_groups_floats(o, f, 7) == 0);
  // half in: each row cut on its own
  inst_at(f + 2 * N, 7, 7, 0);
  head_at(f, 0, 75, 3, 0, 2);
  f[16] = 0, f[17] = 0, f[18] = 100, f[19] = 100;
  CHECK(mb_groups_floats(o, f, 3) == 2 && o[1] == 75 && o[N] == 7);
  forget();
}

// mb_groups_floats_scan against drawing out and then going over every instance written (the pass it saves): the same
// instances to the bit, the count the same, and the flags each instance written says, whatever is cut, culled, sliced,
// not kept, nested or set again after the group holding its header was.
static uint32_t scan_ref(const float *o, int32_t n) {
  uint32_t sf = 0;
  for (int32_t i = 0; i < n; i++) sf |= mb_inst_scan_flags(o + (size_t)i * N);
  return sf;
}

static uint32_t scan_same(const float *f, int32_t count) {
  float *a = malloc(sizeof(float) * N * (size_t)(count > 0 ? count : 1));
  float *b = malloc(sizeof(float) * N * (size_t)(count > 0 ? count : 1));
  uint32_t got = 0;
  for (int cull = 0; cull < 2; cull++) {
    memset(a, 0, sizeof(float) * N * (size_t)count);
    memset(b, 0xA5, sizeof(float) * N * (size_t)count);
    int32_t na = cull ? mb_groups_floats(a, f, count) : mb_groups_floats_all(a, f, count);
    uint32_t sf = 0xDEADBEEF;
    int32_t nb = mb_groups_floats_scan(b, f, count, cull, &sf);
    CHECK(na == nb);
    CHECK(memcmp(a, b, sizeof(float) * N * (size_t)na) == 0);
    CHECK(sf == scan_ref(a, na));
    if (cull) got = sf;
  }
  // (no flags asked: the instances the same)
  CHECK(mb_groups_floats_scan(a, f, count, 1, NULL) == mb_groups_floats(b, f, count));
  free(a);
  free(b);
  return got;
}

static void flag_glass(float *e) { e[20] = -1.0f; }
static void flag_tex(float *e) { e[20] = 3.0f; }
static void flag_ad(float *e) {
  e[5] = 6.0f;
  e[14] = -1.0f;
  e[7] = 1.0f;
}
static void flag_veil(float *e) {
  e[5] = 2.0f;
  e[23] = -1.0f;
  e[6] = 1.0f;
}

static void test_scan(void) {
  const uint32_t all = MB_SCAN_GLASS | MB_SCAN_POS_TEX | MB_SCAN_AD | MB_SCAN_VEIL | MB_SCAN_HOLE;
  // each flag on an instance alone, as apple_render.m's scan said it
  float e[N];
  inst_at(e, 0, 0, 0);
  CHECK(mb_inst_scan_flags(e) == 0);
  flag_glass(e);
  CHECK(mb_inst_scan_flags(e) == MB_SCAN_GLASS);
  inst_at(e, 0, 0, 4);
  flag_tex(e);
  CHECK(mb_inst_scan_flags(e) == MB_SCAN_POS_TEX);
  inst_at(e, 0, 0, 0);
  flag_ad(e);
  CHECK(mb_inst_scan_flags(e) == MB_SCAN_AD);
  // (adaptive glass that is clear: none)
  e[7] = 0.05f, e[11] = 0.1f;
  CHECK(mb_inst_scan_flags(e) == 0);
  inst_at(e, 0, 0, 0);
  flag_veil(e);
  CHECK(mb_inst_scan_flags(e) == MB_SCAN_VEIL);
  e[5] = 7.0f;
  CHECK(mb_inst_scan_flags(e) == MB_SCAN_VEIL);
  e[6] = 0.0f;
  CHECK(mb_inst_scan_flags(e) == 0);
  inst_at(e, 0, 0, 9);
  CHECK(mb_inst_scan_flags(e) == MB_SCAN_HOLE);
  memset(e, 0, sizeof e);
  e[20] = NAN;
  CHECK(mb_inst_scan_flags(e) == 0);

  // a leaf group of rows all cullable: no flags kept, none found, culled or in
  float g[6 * N];
  double m[6] = {0};
  for (int i = 0; i < 4; i++) {
    inst_at(g + i * N, 0, 30.0f * i, i % 2 ? 1 : 0);
    g[i * N + 16] = g[i * N + 17] = -1e6, g[i * N + 18] = g[i * N + 19] = 1e6;
  }
  mb_host_group_set(3, g, m, 4);
  CHECK(mb_group_find(3)->scan_flags == 0 && mb_group_find(3)->all_unclipped);
  float f[12 * N];
  head_at(f, 10, 20, 3, 0, 4);
  f[16] = 0, f[17] = 0, f[18] = 1000, f[19] = 1000;
  CHECK(scan_same(f, 4) == 0);
  head_at(f, 10, 5000, 3, 0, 4);
  f[16] = 0, f[17] = 0, f[18] = 1000, f[19] = 1000;
  CHECK(scan_same(f, 4) == 0);
  // (half in: rows cut on their own)
  head_at(f, 10, 950, 3, 0, 4);
  f[16] = 0, f[17] = 0, f[18] = 1000, f[19] = 1000;
  CHECK(scan_same(f, 4) == 0);

  // a leaf group with each flag on a row of its own, among cullable rows
  for (int i = 0; i < 6; i++) {
    inst_at(g + i * N, 0, 30.0f * i, 0);
    g[i * N + 16] = g[i * N + 17] = -1e6, g[i * N + 18] = g[i * N + 19] = 1e6;
  }
  flag_glass(g + 1 * N);
  flag_tex(g + 2 * N);
  g[2 * N + 5] = 4;
  flag_ad(g + 3 * N);
  flag_veil(g + 4 * N);
  g[5 * N + 5] = 9;
  mb_host_group_set(4, g, m, 6);
  CHECK(mb_group_find(4)->scan_flags == all);
  head_at(f, 0, 0, 4, 0, 6);
  CHECK(scan_same(f, 6) == all);
  // (sliced: only what the slice holds)
  static const struct { int first, n; uint32_t want; } slices[] = {
      {0, 1, 0},
      {1, 1, MB_SCAN_GLASS},
      {2, 2, MB_SCAN_POS_TEX | MB_SCAN_AD},
      {4, 2, MB_SCAN_VEIL | MB_SCAN_HOLE},
      {3, 1, MB_SCAN_AD},
      {5, 1, MB_SCAN_HOLE},
      {5, 2, 0},  // past its end: not kept, zeros
      {-1, 1, 0},
  };
  for (size_t i = 0; i < sizeof slices / sizeof slices[0]; i++) {
    head_at(f, 0, 0, 4, slices[i].first, slices[i].n);
    poison(f + N, 1);
    CHECK(scan_same(f, 2) == slices[i].want);
  }
  // (its cullable rows culled, its flagged ones kept: never culled, mb_inst_cull_grow)
  head_at(f, 0, 0, 4, 0, 6);
  f[16] = 0, f[17] = 2000, f[18] = 100, f[19] = 3000;
  CHECK(scan_same(f, 6) == all);
  // (top-level instances among them: their own flags; culled ones none)
  head_at(f, 0, 0, 3, 0, 4);
  inst_at(f + 4 * N, 9000, 9000, 0);
  f[4 * N + 18] = 10, f[4 * N + 19] = 10;
  inst_at(f + 5 * N, 1, 1, 9);
  CHECK(scan_same(f, 6) == MB_SCAN_HOLE);

  // nested: a list's group holding a row's header and one flagged instance of its own; the row set again after
  inst_at(g, 1, 2, 0);
  inst_at(g + N, 3, 4, 1);
  mb_host_group_set(7, g, m, 2);
  float list[3 * N];
  head_at(list, 10, 20, 7, 0, 2);
  inst_at(list + N, 30, 40, 1);
  head_at(list + 2 * N, 50, 60, 7, 1, 1);
  mb_host_group_set(8, list, m, 3);
  CHECK(mb_group_find(8)->heads && mb_group_find(8)->scan_flags == 0);
  head_at(f, 0, 0, 8, 0, 5);
  poison(f + N, 4);
  CHECK(scan_same(f, 5) == 0);
  // (the row given glass and a hole after the list was set: found, the list's own flags none)
  flag_glass(g);
  g[N + 5] = 9;
  mb_host_group_set(7, g, m, 2);
  CHECK(scan_same(f, 5) == (MB_SCAN_GLASS | MB_SCAN_HOLE));
  // (the list's slice of the row past its hole: glass alone)
  head_at(list + 2 * N, 50, 60, 7, 0, 1);
  mb_host_group_set(8, list, m, 3);
  CHECK(scan_same(f, 5) == (MB_SCAN_GLASS | MB_SCAN_HOLE));
  // (the row set again with neither, a veil instead)
  inst_at(g, 1, 2, 0);
  inst_at(g + N, 3, 4, 0);
  flag_veil(g + N);
  mb_host_group_set(7, g, m, 2);
  CHECK(scan_same(f, 5) == MB_SCAN_VEIL);
  // (and with nothing: none, though the list was set with it)
  inst_at(g + N, 3, 4, 1);
  mb_host_group_set(7, g, m, 2);
  CHECK(scan_same(f, 5) == 0);
  // (the list's own instance flagged: its own, kept)
  flag_ad(list + N);
  mb_host_group_set(8, list, m, 3);
  CHECK(mb_group_find(8)->scan_flags == MB_SCAN_AD);
  CHECK(scan_same(f, 5) == MB_SCAN_AD);
  // (the row let go of: zeros where it was, the list's own as before)
  mb_host_group_drop(7);
  CHECK(scan_same(f, 5) == MB_SCAN_AD);
  // (an outer group of the list, the list's own clip, nested twice)
  float outer[N];
  head_at(outer, 1000, 2000, 8, 0, 4);
  mb_host_group_set(9, outer, m, 1);
  flag_tex(g);
  g[5] = 4;
  mb_host_group_set(7, g, m, 2);
  head_at(f, 0, 0, 9, 0, 6);
  f[16] = 1, f[17] = 10, f[18] = 60, f[19] = 1000;
  poison(f + N, 5);
  CHECK(scan_same(f, 6) == (MB_SCAN_AD | MB_SCAN_POS_TEX));

  // a group that comes round to itself (deeper than MB_GROUP_DEPTH): its flagged instance as often as it is written
  float r[2 * N];
  inst_at(r, 5, 5, 0);
  flag_glass(r);
  head_at(r + N, 1, 1, 10, 0, 40);
  mb_host_group_set(10, r, m, 2);
  static float big[40 * N];
  head_at(big, 0, 0, 10, 0, 40);
  poison(big + N, 39);
  CHECK(scan_same(big, 40) == MB_SCAN_GLASS);
  // (its header first: what it holds after the header never reached, the header taking all it says)
  head_at(r, 1, 1, 10, 0, 40);
  inst_at(r + N, 5, 5, 0);
  flag_glass(r + N);
  mb_host_group_set(10, r, m, 2);
  CHECK(scan_same(big, 40) == 0);
  // (one empty, none kept: nothing)
  mb_host_group_set(11, r, m, 0);
  head_at(f, 0, 0, 11, 0, 3);
  poison(f + N, 2);
  CHECK(scan_same(f, 3) == 0);

  // a lens's children: kept all, zeros it counts included, their flags as written
  inst_at(f, 0, 0, 8);
  f[12] = 3;
  head_at(f + N, 9000, 9000, 4, 1, 2);
  poison(f + 2 * N, 1);
  inst_at(f + 3 * N, 9000, 9000, 0);
  f[3 * N + 18] = 10, f[3 * N + 19] = 10;
  inst_at(f + 4 * N, 9000, 9000, 0);
  f[4 * N + 18] = 10, f[4 * N + 19] = 10;
  CHECK(scan_same(f, 5) == (MB_SCAN_GLASS | MB_SCAN_POS_TEX));
  forget();
}

// Random frames of random groups (leaves, nested headers, slices, clips, culls, lenses, each flag), groups set again
// between frames: mb_groups_floats_scan the same as drawing out and going over it, each time.
static uint32_t rng_state = 0x9E3779B9u;
static uint32_t rnd(uint32_t n) {
  rng_state ^= rng_state << 13;
  rng_state ^= rng_state >> 17;
  rng_state ^= rng_state << 5;
  return n ? rng_state % n : 0;
}
static float rndf(float lo, float hi) { return lo + (hi - lo) * (float)rnd(10001) / 10000.0f; }

static void rnd_clip(float *c) {
  if (rnd(3) == 0) {
    c[0] = c[1] = c[2] = c[3] = 0;
  } else if (rnd(3) == 0) {
    c[0] = c[1] = -1e6f, c[2] = c[3] = 1e6f;
  } else {
    c[0] = rndf(-200, 200), c[1] = rndf(-200, 200);
    c[2] = c[0] + rndf(-20, 400), c[3] = c[1] + rndf(-20, 400);
  }
}

static void rnd_inst(float *e, int max_id) {
  static const float kinds[] = {0, 0, 1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 16, 17, 13, 13};
  float kind = kinds[rnd(sizeof kinds / sizeof kinds[0])];
  if (kind == 13) {
    head_at(e, rndf(-100, 100), rndf(-300, 300), 1 + (int)rnd((uint32_t)max_id + 1), (int)rnd(4) - (rnd(8) == 0),
            (int)rnd(6));
    if (rnd(2)) rnd_clip(e + 16);
    e[15] = rnd(3);
    return;
  }
  inst_at(e, rndf(-300, 300), rndf(-300, 300), kind);
  e[2] = rndf(-20, 60), e[3] = rndf(-20, 60);
  rnd_clip(e + 16);
  if (e[16] == 0 && e[18] == 0) e[18] = e[19] = 1e9f;
  if (rnd(4) == 0)
    for (int j = 24; j < 28; j++) e[j] = rnd(2) ? rndf(0, 8) : 0;
  if (rnd(5) == 0) rnd_clip(e + 40), e[44] = rnd(2) ? 4 : 0;
  if (rnd(6) == 0) e[20] = rnd(2) ? -1.0f : (float)(1 + rnd(5));
  if (rnd(6) == 0) e[23] = -1.0f, e[6] = rnd(3) ? 1.0f : 0.0f;
  if (rnd(6) == 0) e[14] = -1.0f, e[7] = rndf(0, 1), e[11] = rndf(0, 0.3f);
  if (rnd(8) == 0) e[7] = rndf(0, 4);
  if (kind == 8) e[12] = (float)rnd(4);
}

static void test_scan_random(void) {
  const int ids = 6;
  float g[8 * N], f[16 * N];
  double m[8];
  uint32_t seen = 0;
  int flagged = 0, plain = 0;
  for (int round = 0; round < 4000; round++) {
    // (each group set again now and then, after those whose headers it holds or those holding it)
    for (int id = 1; id <= ids; id++) {
      if (round > 0 && rnd(3)) continue;
      int n = (int)rnd(8);
      if (rnd(10) == 0) {
        mb_host_group_drop(id);
        continue;
      }
      for (int i = 0; i < n; i++) {
        rnd_inst(g + i * N, ids);
        m[i] = rnd(2) ? 0 : (double)rnd(1 << 13);
      }
      mb_host_group_set(id, g, m, n);
    }
    int count = 1 + (int)rnd(16);
    for (int i = 0; i < count; i++) {
      if (rnd(3) == 0) {
        head_at(f + i * N, rndf(-200, 200), rndf(-400, 400), 1 + (int)rnd(ids + 1), (int)rnd(3), (int)rnd(10));
        if (rnd(3)) rnd_clip(f + i * N + 16);
        int pad = (int)f[i * N + 14] - 1;
        for (int j = 1; j <= pad && i + j < count; j++) poison(f + (i + j) * N, 1);
        i += pad > 0 ? pad : 0;
      } else {
        rnd_inst(f + i * N, 0);
        if (f[i * N + 5] == MB_GROUP_HEAD) f[i * N + 5] = 0;
      }
    }
    uint32_t sf = scan_same(f, count);
    seen |= sf;
    flagged += sf != 0;
    plain += sf == 0;
  }
  // (each flag found, frames with none and with some)
  CHECK(seen == (MB_SCAN_GLASS | MB_SCAN_POS_TEX | MB_SCAN_AD | MB_SCAN_VEIL | MB_SCAN_HOLE));
  CHECK(flagged > 100 && plain > 100);
  printf("scan random: %d frames flagged, %d none\n", flagged, plain);
  forget();
}

int main(void) {
  test_cull();
  test_round();
  test_no_room();
  test_churn();
  test_insert();
  test_no_group();
  test_part();
  test_moves();
  test_clip();
  test_clip_hair();
  test_nested();
  test_scan();
  test_scan_random();
  printf("groups_test: ok, %d checks\n", checks);
  return 0;
}
