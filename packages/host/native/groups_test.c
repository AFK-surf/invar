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
  // (moved in float32, matching damage::Groups bit-for-bit)
  CHECK(a[0] == (0.1f + 0.2f) && a[1] == (0.7f + 0.1f));
  CHECK(a[12] == 8 && a[13] == 2);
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

// A rounded clip (0, 0)-(100, 100), its corners 26, cut to (-50, -50)-(150, `foot`): the corners at its foot, -1 where
// the two differ.
static float cut_foot_corner(float foot) {
  float e[N] = {0};
  e[18] = 100.0f;
  e[19] = 100.0f;
  for (int j = 24; j < 32; j++) e[j] = 26.0f;
  mb_group_inst_moved(e, 0, 0.0f, 0.0f, 0.0f, 1, -50.0f, -50.0f, 150.0f, foot);
  CHECK(e[24] == 26.0f && e[25] == 26.0f && e[28] == 26.0f && e[29] == 26.0f);
  return e[26] == e[27] && e[26] == e[30] && e[26] == e[31] ? e[26] : -1.0f;
}

static void test_clip_hair(void) {
  // a cut by a hair (MB_CLIP_HAIR) or less keeps the corners round, one by more squares them
  CHECK(cut_foot_corner(99.7f) == 26.0f);
  CHECK(cut_foot_corner(99.5f) == 26.0f);
  CHECK(cut_foot_corner(99.4f) == 0.0f);
  CHECK(cut_foot_corner(98.0f) == 0.0f);
  // the same through a header: a top cut by 0.3 keeps the top's corners, a left cut by 2 squares the left's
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
  CHECK(o[24] == 0 && o[25] == 26 && o[26] == 26 && o[27] == 0);
  CHECK(o[28] == 0 && o[29] == 26 && o[30] == 26 && o[31] == 0);
  forget();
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
  CHECK(o[N] == 11013 && o[N + 1] == 22024 && o[N + 12] == 108);
  CHECK(o[2 * N] == 11030 && o[2 * N + 1] == 22040 && o[2 * N + 5] == 1);
  CHECK(o[3 * N] == 11053 && o[3 * N + 1] == 22064 && o[3 * N + 12] == 8);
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

// A viewport containing a retained row. The outer mask must remain on the
// window while the row crosses its left corner. Lens children keep their slots.
static void test_rounded_viewport(void) {
  float leaf[2 * N], row[N], frame[2 * N], out[2 * N];
  double moves[2] = {15, 15};
  inst_at(leaf, 0, 0, 0);
  leaf[16] = -1000;
  leaf[17] = -1000;
  inst_at(leaf + N, 2, 2, 0);
  leaf[N + 16] = 2;
  leaf[N + 17] = 2;
  leaf[N + 18] = 22;
  leaf[N + 19] = 22;
  for (int i = 0; i < 4; ++i)
    leaf[N + 24 + i] = 5;
  mb_host_group_set(71, leaf, moves, 2);
  head_at(row, 0, 0, 71, 0, 2);
  mb_host_group_set(72, row, moves, 1);
  head_at(frame, 0, -1, 72, 0, 2);
  frame[18] = 120;
  frame[19] = 80;
  frame[24] = 26;
  frame[28] = 1;
  CHECK(mb_groups_floats_all(out, frame, 2) == 2);
  CHECK(out[24] == 26 && out[28] == 1 && out[44] == 0);
  CHECK(out[N + 17] == 1 && out[N + 24] == 5 && out[N + 44] == 26 && out[N + 48] == 1);
  CHECK(mb_groups_floats(out, frame, 2) == 2);
  frame[1] = -2000;
  CHECK(mb_groups_floats(out, frame, 2) == 0);
  forget();
}

int main(void) {
  test_rounded_viewport();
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
  printf("groups_test: ok, %d checks\n", checks);
  return 0;
}
