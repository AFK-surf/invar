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
// (a realloc that fails where a test says: groups.h's mb_drive grows with realloc alone)
static int realloc_fails;
static void *failing_realloc(void *p, size_t size) { return realloc_fails ? NULL : realloc(p, size); }
#define calloc counted_calloc
#define realloc failing_realloc
#include "groups.h"
#undef calloc
#undef realloc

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
  // (bits 0..12, then 14..17: bit 13 is a perspective quad's own, kind 17)
  static const int bits[17] = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15, 16, 17};
  static const int slots[17][2] = {{16, 0}, {17, 0}, {18, 0}, {19, 0}, {40, 0}, {41, 0}, {42, 0}, {43, 0}, {33, 34},
                                   {52, 0}, {54, 0}, {56, 0}, {58, 0}, {60, 0}, {61, 0}, {62, 0}, {63, 0}};
  static const int down[17] = {0, 1, 0, 1, 0, 1, 0, 1, 0, 1, 1, 0, 0, 0, 1, 0, 1};
  for (int bit = 0; bit < 17; bit++) {
    float g[N], f[N];
    double m[1] = {(double)(1 << bits[bit])};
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
  // a round clip (its square cut, its rounded shape 60..63 whole): the square cut alone cut, the shape as it was
  inst_at(g, 0, 0, 0);
  g[16] = 0, g[17] = 0, g[18] = 100, g[19] = 100;
  for (int j = 24; j < 32; j++) g[j] = 8;
  g[60] = 0, g[61] = 0, g[62] = 100, g[63] = 100;
  // a round clip with a second rounded shape: both as they were, the square cut cut
  memcpy(g + N, g, sizeof(float) * N);
  g[N + 40] = 0, g[N + 41] = 0, g[N + 42] = 100, g[N + 43] = 100;
  for (int j = 44; j < 52; j++) g[N + j] = 6;
  // a square clip with a second rounded shape: the square cut cut
  memcpy(g + 2 * N, g + N, sizeof(float) * N);
  for (int j = 24; j < 32; j++) g[2 * N + j] = 0;
  for (int j = 60; j < 64; j++) g[2 * N + j] = 0;
  // a round clip with an exclusion outer (negative radii): the square cut cut, the hole and shape untouched
  memcpy(g + 3 * N, g + N, sizeof(float) * N);
  for (int j = 44; j < 48; j++) g[3 * N + j] = -12;
  mb_host_group_set(5, g, m, 4);
  head_at(f, 0, 0, 5, 0, 4);
  f[16] = -5, f[17] = 10, f[18] = 1000, f[19] = 100;
  poison(f + N, 3);
  float o[4 * N];
  mb_groups_floats(o, f, 4);
  for (int k = 0; k < 4; k++) {
    CHECK(o[k * N + 16] == 0 && o[k * N + 17] == 10 && o[k * N + 18] == 100 && o[k * N + 19] == 100);
    for (int j = 24; j < 32; j++) CHECK(o[k * N + j] == g[k * N + j]);
    for (int j = 40; j < 52; j++) CHECK(o[k * N + j] == g[k * N + j]);
    for (int j = 60; j < 64; j++) CHECK(o[k * N + j] == g[k * N + j]);
  }
  forget();
}

// A rounded clip (0, 0)-(100, 100), its corners 26, cut to (-50, -50)-(150, `foot`): its foot cut, every corner kept.
static void cut_foot(float foot) {
  float e[N] = {0};
  e[18] = 100.0f;
  e[19] = 100.0f;
  for (int j = 24; j < 32; j++) e[j] = 26.0f;
  e[62] = 100.0f, e[63] = 100.0f;
  mb_group_inst_moved(e, 0, 0.0f, 0.0f, 0.0f, 1, -50.0f, -50.0f, 150.0f, foot);
  CHECK(e[19] == foot);
  for (int j = 24; j < 32; j++) CHECK(e[j] == 26.0f);
  CHECK(e[60] == 0.0f && e[61] == 0.0f && e[62] == 100.0f && e[63] == 100.0f);
}

static void test_clip_corners(void) {
  // a cut of any depth keeps the corners round (#995): only the square cut moves
  cut_foot(99.7f);
  cut_foot(99.5f);
  cut_foot(99.4f);
  cut_foot(98.0f);
  cut_foot(60.0f);
  // the same through a header
  float g[N], f[N];
  double m[1] = {0};
  inst_at(g, 0, 0, 0);
  g[16] = 0, g[17] = 0, g[18] = 100, g[19] = 100;
  for (int j = 24; j < 32; j++) g[j] = 26;
  g[62] = 100, g[63] = 100;
  mb_host_group_set(6, g, m, 1);
  head_at(f, 0, 0, 6, 0, 1);
  f[16] = 2, f[17] = 0.3f, f[18] = 1000, f[19] = 1000;
  float o[N];
  mb_groups_floats(o, f, 1);
  CHECK(o[16] == 2 && o[17] == 0.3f && o[18] == 100 && o[19] == 100);
  for (int j = 24; j < 32; j++) CHECK(o[j] == 26);
  // a rounded shape moving with the group (bits 14..17) keeps its place in it
  double mv[1] = {(double)((1 << 14) | (1 << 15) | (1 << 16) | (1 << 17))};
  mb_host_group_set(6, g, mv, 1);
  head_at(f, 3, 4, 6, 0, 1);
  f[16] = 0, f[17] = 0, f[18] = 0, f[19] = 0;
  mb_groups_floats(o, f, 1);
  CHECK(o[60] == 3 && o[61] == 4 && o[62] == 103 && o[63] == 104);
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
  // a square cut turned inside out cuts all, a rounded shape or not: culled
  inst_at(f, 0, 0, 0);
  f[16] = 5, f[17] = 5, f[18] = 0, f[19] = 0;
  for (int j = 24; j < 28; j++) f[j] = 4;
  f[62] = 10, f[63] = 10;
  CHECK(mb_groups_floats(o, f, 1) == 0);
  // one inside its square cut but wholly outside its rounded shape's rect: culled
  inst_at(f, 0, 0, 0);
  f[16] = -100, f[17] = -100, f[18] = 100, f[19] = 100;
  for (int j = 24; j < 28; j++) f[j] = 4;
  f[60] = 50, f[61] = 50, f[62] = 90, f[63] = 90;
  CHECK(mb_groups_floats(o, f, 1) == 0);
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

static void flag_glass(float *e) { e[5] = 5.0f; e[20] = -1.0f; }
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
  e[20] = 8388609.0f;
  CHECK(mb_inst_tid(e) == 8388609.0f); // MB_VIEW_TEX + 1: never round a texture ID
  CHECK(mb_inst_scan_flags(e) == (MB_SCAN_HOLE | MB_SCAN_POS_TEX));
  e[5] = 17;
  CHECK(mb_inst_scan_flags(e) == MB_SCAN_POS_TEX);
  e[5] = 11;
  e[21] = e[22] = 0.625f;
  e[20] = -0.125f;
  CHECK(mb_inst_scan_flags(e) == 0);
  e[20] = 1.125f;
  CHECK(mb_inst_scan_flags(e) == 0);
  inst_at(e, 0, 0, 2);
  e[20] = -3.0f; // popover arrow
  CHECK(mb_inst_scan_flags(e) == 0);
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
  // Both ends survive a clip that culls ordinary geometry, even inside a nested group.
  for (int kind = 14; kind <= 15; kind++) {
    inst_at(g, 1, 2, kind);
    CHECK(mb_inst_scan_flags(g) == MB_SCAN_BLUR_LAYER);
    mb_host_group_set(7, g, m, 2);
    f[16] = 0, f[17] = 2000, f[18] = 100, f[19] = 3000;
    CHECK(scan_same(f, 5) == MB_SCAN_BLUR_LAYER);
  }
  head_at(f, 0, 0, 8, 0, 5);
  inst_at(g, 1, 2, 0);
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
  static const float kinds[] = {0, 0, 1, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 14, 15, 16, 17, 13, 13};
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
  if (rnd(4) == 0) {
    for (int j = 24; j < 28; j++) e[j] = rnd(2) ? rndf(0, 8) : 0;
    rnd_clip(e + 60);
  }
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
        m[i] = rnd(2) ? 0 : (double)rnd(1 << 18);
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
  CHECK(seen == (MB_SCAN_GLASS | MB_SCAN_POS_TEX | MB_SCAN_AD | MB_SCAN_VEIL | MB_SCAN_HOLE | MB_SCAN_BLUR_LAYER));
  CHECK(flagged > 100 && plain > 100);
  printf("scan random: %d frames flagged, %d none\n", flagged, plain);
  forget();
}

// Scalar expansion of valid, fully populated slices. Read the stored instances and masks
// directly, without the group's bounds, flags or stationary shortcuts.
static int ref_groups_floats(float *out, const float *h, int cull, int *lens, uint32_t *flags) {
  const mb_group *g = mb_group_find((int)h[12]);
  int cut = h[16] != 0 || h[17] != 0 || h[18] != 0 || h[19] != 0;
  int first = (int)h[13], n = (int)h[14], written = 0;
  float dx = h[0], dy = h[1];
  for (int i = first, used = 0; used < n; i++) {
    CHECK(g && i < g->n);
    const float *e = g->inst + i * N;
    float t[N];
    memcpy(t, e, sizeof t);
    t[0] += dx;
    t[1] += dy;
    if (e[5] == MB_GROUP_HEAD) {
      if (cut && !t[16] && !t[17] && !t[18] && !t[19]) memcpy(t + 16, h + 16, 4 * sizeof(float));
    } else {
      int m = g->moves[i];
      for (int j = 0; j < 4; j++) {
        float by = j % 2 ? dy : dx;
        if (m & (1 << j)) t[16 + j] += by;
        if (m & (16 << j)) t[40 + j] += by;
        if (m & (16384 << j)) t[60 + j] += by;
      }
      if (e[5] == 17) {
        for (int j = 32; j < 40; j++) t[j] += j % 2 ? dy : dx;
      } else {
        if (m & 256) t[33] += dx, t[34] += dy;
        for (int j = 0; j < 4; j++)
          if (m & (512 << j)) t[52 + 2 * j] += j < 2 ? dy : dx;
      }
    }
    if (cut) {
      if (t[16] < h[16]) t[16] = h[16];
      if (t[17] < h[17]) t[17] = h[17];
      if (t[18] > h[18]) t[18] = h[18];
      if (t[19] > h[19]) t[19] = h[19];
    }
    if (e[5] == MB_GROUP_HEAD) {
      written += ref_groups_floats(out + written * N, t, cull, lens, flags);
      used += (int)t[14];
      continue;
    }
    used++;
    double grow;
    if (cull && !*lens && mb_inst_cull_grow(e, &grow)) {
      if (cut) {
        if (h[18] < h[16] || h[19] < h[17]) continue;
        double x = e[0], y = e[1], w = e[2], height = e[3];
        if (fmax(x, x + w) + dx + grow < h[16] - 2.0 || fmin(x, x + w) + dx - grow > h[18] + 2.0 ||
            fmax(y, y + height) + dy + grow < h[17] - 2.0 || fmin(y, y + height) + dy - grow > h[19] + 2.0)
          continue;
      }
      if (mb_inst_clipped_out(t, grow)) continue;
    }
    if (*lens) (*lens)--;
    else if ((int)(t[5] + 0.5f) == 8) *lens = (int)(t[12] + 0.5f);
    *flags |= mb_inst_scan_flags(t);
    memcpy(out + written++ * N, t, sizeof t);
  }
  return written;
}

static void check_expansion(const float *h, int children) {
  float frame[10 * N], expected[10 * N], actual[10 * N];
  int start = children > 0;
  int count = start + (int)h[14];
  CHECK(count <= 10);
  if (start) {
    inst_at(frame, 0, 0, 8);
    frame[12] = (float)children;
    memcpy(expected, frame, N * sizeof(float));
  }
  memcpy(frame + start * N, h, N * sizeof(float));
  for (int cull = 0; cull <= 1; cull++) {
    uint32_t flags = 0, got = 0;
    int lens = children;
    int n = start + ref_groups_floats(expected + start * N, h, cull, &lens, &flags);
    CHECK(mb_groups_floats_scan(actual, frame, count, cull, &got) == n);
    CHECK(got == flags);
    CHECK(memcmp(expected, actual, (size_t)n * N * sizeof(float)) == 0);
  }
}

static void test_stationary(void) {
  float e[6 * N], h[N];
  double m[6] = {0x3c00f, 0xff, 15, 15, 15, 0};
  const int kinds[] = {4, 1, 2, 17, 0, 8};
  for (int i = 0; i < 6; i++) {
    float *b = e + i * N;
    inst_at(b, 5, 5, kinds[i]);
    b[18] = b[19] = 50;
    b[62] = b[63] = b[42] = b[43] = 50;
  }
  e[20] = 1;
  e[N + 44] = e[4 * N + 24] = 3;
  e[3 * N + 20] = -1;
  mb_host_group_set(1, e, m, 5);
  const mb_group *g = mb_group_find(1);
  CHECK(g && g->zero_delta_exact && g->all_survive_unclipped && g->all_clips_finite);
  CHECK(!g->has_lens && !g->all_unclipped);
  head_at(h, 0, 0, 1, 0, 5);
  check_expansion(h, 0);
  h[18] = h[19] = 50;
  check_expansion(h, 0);
  h[13] = 1;
  h[14] = 3;
  check_expansion(h, 0);

  // A lens protects an otherwise invisible child, inside or outside the group.
  e[5 * N + 12] = 1;
  memcpy(e, e + 5 * N, N * sizeof(float));
  e[N] = 100;
  mb_host_group_set(1, e, m, 5);
  CHECK(mb_group_find(1)->has_lens);
  head_at(h, 0, 0, 1, 0, 5);
  check_expansion(h, 0);
  mb_host_group_set(1, e + N, m + 1, 4);
  h[14] = 4;
  check_expansion(h, 1);
  check_expansion(h, 0);

  inst_at(e, 8, 8, 1);
  e[18] = e[19] = 50;
  m[0] = 15;
  mb_host_group_set(1, e, m, 1);
  CHECK(mb_group_find(1)->all_unclipped);
  h[14] = 1;
  h[18] = h[19] = 30;
  check_expansion(h, 0);
  h[16] = 31;
  check_expansion(h, 0);
  h[16] = 0;
  h[17] = 31;
  check_expansion(h, 0);
  h[17] = 0;
  h[16] = 10;
  e[18] = 9;
  mb_host_group_set(1, e, m, 1);
  CHECK(mb_group_find(1)->all_survive_unclipped);
  check_expansion(h, 0);

  const int slots[] = {0, 1, 16, 32, 33, 34, 40, 52, 54, 56, 58, 60};
  m[0] = 0x3ffff;
  for (size_t i = 0; i < sizeof slots / sizeof slots[0]; i++) {
    inst_at(e, 1, 2, slots[i] == 32 ? 17 : 4);
    e[slots[i]] = -0.0f;
    mb_host_group_set(1, e, m, 1);
    CHECK(!mb_group_find(1)->zero_delta_exact);
    for (int signs = 0; signs < 4; signs++) {
      head_at(h, signs & 1 ? -0.0f : 0.0f, signs & 2 ? -0.0f : 0.0f, 1, 0, 1);
      check_expansion(h, 0);
    }
    e[slots[i]] = NAN;
    mb_host_group_set(1, e, m, 1);
    CHECK(!mb_group_find(1)->zero_delta_exact);
    check_expansion(h, 0);
  }
  e[16] = NAN;
  m[0] = 0;
  mb_host_group_set(1, e, m, 1);
  CHECK(mb_group_find(1)->zero_delta_exact && !mb_group_find(1)->all_clips_finite);
  h[18] = h[19] = 50;
  check_expansion(h, 0);
  forget();
}

static void test_stationary_random(void) {
  float e[8 * N], h[N];
  double m[8];
  for (int k = 0; k < 3000; k++) {
    for (int i = 0; i < 8; i++) {
      float *b = e + i * N;
      rnd_inst(b, 0);
      if (b[5] == MB_GROUP_HEAD) inst_at(b, 0, 0, 1);
      if (rnd(20) == 0) b[rnd(2)] = -0.0f;
      m[i] = rnd(2) ? 15 : rnd(1 << 18);
    }
    mb_host_group_set(1, e, m, 8);
    for (int i = 0; i < 2; i++) {
      head_at(e + i * N, i ? rndf(-5, 5) : 0, 0, 1, i * 4, 4);
      if (rnd(2)) rnd_clip(e + i * N + 16);
    }
    mb_host_group_set(2, e, m, 2);
    head_at(h, 0, 0, 2, 0, 8);
    if (rnd(2)) {
      mb_host_group_set(3, h, m, 1);
      h[12] = 3;
    }
    if (rnd(2)) h[1] = rndf(-10, 10);
    if (rnd(2)) rnd_clip(h + 16);
    check_expansion(h, rnd(5) ? 0 : 3);
  }
  forget();
}

// The frames a host draws alone (mb_drive_*): none without a frame and a path, only before their end, the app's last
// frame with each header's numbers its paths move moved and nothing else, a kind 13 inside a header's room no header,
// the app drawing again ending them.
static void test_drive(void) {
  mb_drive d;
  // (all zeros: draws none)
  memset(&d, 0, sizeof d);
  CHECK(!mb_drive_due(&d, 0.0) && !mb_drive_due(&d, -5.0));
  float frame[4 * N];
  memset(frame, 0, sizeof frame);
  // (a header of group 7 holding 3 places, the last two a kind 13 that is no header; then an instance)
  frame[5] = MB_GROUP_HEAD;
  frame[0] = 10.0f;
  frame[1] = 20.0f;
  frame[11] = 0.0f;
  frame[12] = 7.0f;
  frame[14] = 3.0f;
  frame[N + 5] = MB_GROUP_HEAD;
  frame[N + 12] = 7.0f;
  frame[2 * N + 5] = MB_GROUP_HEAD;
  frame[2 * N + 12] = 7.0f;
  frame[3 * N + 0] = 5.0f;
  // (a tween of 100 ms from 0 to 100 set out at 1000, linear: base 10, scale 2 across)
  double way[MB_WAY_NUMBERS] = {0, 10.0, 2.0, 1, 100.0, 4, 0.0, 0.0, 100.0, 0.0, 1000.0, 100.0,
                                -INFINITY, INFINITY, 1.0, 0.0};
  mb_drive_start(&d, 2000.0);
  CHECK(!mb_drive_due(&d, 1010.0));
  mb_drive_presented(&d, frame, 4);
  mb_drive_start(&d, 2000.0);
  CHECK(!mb_drive_due(&d, 1010.0));
  mb_drive_way(&d, 7, way, MB_WAY_NUMBERS);
  way[2] = 3.0;
  mb_drive_way(&d, 7, way, MB_WAY_NUMBERS);
  CHECK(d.nways == 1);
  way[2] = 2.0;
  mb_drive_way(&d, 7, way, MB_WAY_NUMBERS);
  mb_drive_way(&d, 7, way, MB_WAY_NUMBERS - 1);
  CHECK(d.nways == 1);
  mb_drive_start(&d, 1100.0);
  CHECK(mb_drive_due(&d, 1050.0));
  CHECK(!mb_drive_due(&d, 1100.0));
  CHECK(!mb_drive_due(&d, 1100.0 - 1.0e-7));
  float out[4 * N];
  CHECK(mb_drive_frame(&d, out, 1050.0) == 4);
  CHECK(out[0] == 110.0f);
  CHECK(out[1] == 20.0f);
  CHECK(memcmp(out + 2, frame + 2, sizeof(float) * (4 * N - 2)) == 0);
  CHECK(mb_way_at(way, 900.0) == 10.0f && mb_way_at(way, 1200.0) == 210.0f);
  mb_drive_presented(&d, frame, 4);
  CHECK(!mb_drive_due(&d, 1050.0) && d.nways == 0);
  mb_drive_free(&d);
  CHECK(d.inst == NULL && !d.on && !mb_drive_due(&d, 0.0));
  // (a number it does not move, NaN, said for none; no frame, none written)
  double odd[MB_WAY_NUMBERS];
  memcpy(odd, way, sizeof odd);
  odd[0] = NAN;
  mb_drive_way(&d, 7, odd, MB_WAY_NUMBERS);
  odd[0] = 3.0;
  mb_drive_way(&d, 7, odd, MB_WAY_NUMBERS);
  odd[0] = -1.0;
  mb_drive_way(&d, 7, odd, MB_WAY_NUMBERS);
  CHECK(d.nways == 0);
  CHECK(mb_drive_frame(&d, out, 0.0) == 0);
  mb_drive_free(&d);
  // (memory refused: the 9th path not kept, so none of the frames its own, the app drawing them all, never half the
  // headers moved; the frame not kept, none either; told again with memory, its own again)
  mb_drive_presented(&d, frame, 4);
  for (int32_t id = 1; id <= 8; id++) mb_drive_way(&d, id, way, MB_WAY_NUMBERS);
  CHECK(d.nways == 8 && d.ways_cap == 8);
  realloc_fails = 1;
  mb_drive_way(&d, 9, way, MB_WAY_NUMBERS);
  realloc_fails = 0;
  CHECK(d.nways == 8 && d.lost);
  mb_drive_way(&d, 10, way, MB_WAY_NUMBERS);
  mb_drive_start(&d, 1100.0);
  CHECK(!mb_drive_due(&d, 1050.0));
  mb_drive_presented(&d, frame, 4);
  CHECK(!d.lost);
  for (int32_t id = 1; id <= 9; id++) mb_drive_way(&d, id, way, MB_WAY_NUMBERS);
  mb_drive_start(&d, 1100.0);
  CHECK(d.nways == 9 && mb_drive_due(&d, 1050.0));
  float big[64 * N];
  memset(big, 0, sizeof big);
  realloc_fails = 1;
  mb_drive_presented(&d, big, 64);
  realloc_fails = 0;
  mb_drive_way(&d, 7, way, MB_WAY_NUMBERS);
  mb_drive_start(&d, 1100.0);
  CHECK(d.n == 0 && !mb_drive_due(&d, 1050.0));
  mb_drive_free(&d);
  // (the frame kept for its own frames, the paths said before it kept with it: @hostapi.self_drive's order)
  mb_drive_way(&d, 7, way, MB_WAY_NUMBERS);
  mb_drive_keep(&d, frame, 4);
  mb_drive_start(&d, 1100.0);
  CHECK(d.nways == 1 && d.n == 4 && mb_drive_due(&d, 1050.0));
  mb_drive_free(&d);
  // (exp, sin and cos where their reductions take every way, and a spring of each damping: as the sanitizers see them)
  const double xs[] = {2.0e6, -2.0e6, 5.0e6, 8.0e6, 1.0e22, -720.0, -745.0, 709.8, 3.0, 1.0e-9, NAN, INFINITY, -INFINITY};
  for (size_t i = 0; i < sizeof xs / sizeof xs[0]; i++) {
    volatile double s = mb_dm_sin(xs[i]) + mb_dm_cos(xs[i]) + mb_dm_exp(xs[i]);
    (void)s;
  }
  CHECK(mb_dm_exp(0.0) == 1.0 && mb_dm_sin(0.0) == 0.0 && mb_dm_cos(0.0) == 1.0);
  for (int k = 0; k < 3; k++) {
    double spring[MB_WAY_NUMBERS] = {0, 0.0, 1.0, 0, k == 0 ? 0.5 : k == 1 ? 1.0 : 2.0, 400.0, 0.0, 300.0, 0.0, -50.0,
                                     0.0, 600.0, -INFINITY, INFINITY, 1.0, 0.0};
    float at0 = mb_way_at(spring, 0.0), atend = mb_way_at(spring, 700.0);
    CHECK(at0 == 300.0f && atend == 0.0f);
    for (int i = 1; i < 72; i++) CHECK(isfinite(mb_way_at(spring, i * 8.333)));
  }
  // (a spring that is none at its rest; one a rounding past critical where the critical one is; a curve of its own
  // points, and one whose points are no numbers the straight line)
  const double none[][2] = {{1.0, 0.0}, {1.0, -4.0}, {-1.0, 400.0}, {NAN, 400.0}, {2.0, NAN}, {INFINITY, 400.0}, {1.0, INFINITY}};
  for (size_t i = 0; i < sizeof none / sizeof none[0]; i++) CHECK(mb_way_spring(none[i][0], none[i][1], 300.0, 5.0, 0.1) == 0.0);
  for (int i = 0; i < 72; i++) {
    double t = i * 0.008333, crit = mb_way_spring(1.0, 400.0, 300.0, -50.0, t);
    CHECK(fabs(mb_way_spring(1.0 + 2.220446049250313e-16, 400.0, 300.0, -50.0, t) - crit) < 1.0e-11);
  }
  // (flung past what a number holds: where it is let go, and at its rest long after, never NaN)
  for (int k = 1; k < 4; k++) {
    CHECK(mb_way_spring(k * 0.5, 1.0e20, 1.0e300, 1.0e308, 0.0) == 1.0e300);
    CHECK(mb_way_spring(k * 0.5, 1.0e20, 1.0e300, 1.0e308, 1.0) == 0.0);
  }
  double curve[MB_WAY_NUMBERS] = {0, 0.0, 1.0, 2, 100.0, 0, 0.0, 0.0, 100.0, 0.0, 0.0, 100.0, -INFINITY, INFINITY, 1.0, 0.0,
                                  0.34, 1.56, 0.64, 1.0};
  CHECK(mb_way_at(curve, 0.0) == 0.0f && mb_way_at(curve, 100.0) == 100.0f && mb_way_at(curve, 60.0) > 100.0f);
  curve[17] = NAN;
  CHECK(mb_way_at(curve, 25.0) == 25.0f);
  // (an infinite x no number either, not 0 or 1; and a curve standing still in time half-way)
  const double infs[][4] = {{INFINITY, 0.0, 0.0, 0.0}, {-INFINITY, 0.0, 0.0, 0.0}, {0.0, 1.0, INFINITY, 0.0}, {0.0, 1.0, -INFINITY, 0.0}};
  for (size_t i = 0; i < sizeof infs / sizeof infs[0]; i++) {
    CHECK(mb_way_custom_bezier(infs[i][0], infs[i][1], infs[i][2], infs[i][3], 0.25) == 0.25);
  }
  CHECK(fabs(mb_way_custom_bezier(1.0, 0.0, 0.0, 0.0, 0.50000005) - 0.12674868744303432) < 1.0e-10);
}

// A header's 11th (how far what it holds fades out as one: a slide's alpha where the host moves headers by paths) drawn
// out as the app's ride_fade_out: each instance's opacity times 1 - fade, a rect's border and a horizontal-gradient
// glyph's right alpha with it, inside a layer of its own only the layer's close; 0, nothing touched.
static void test_fade(void) {
  forget();
  float g[5 * N];
  memset(g, 0, sizeof g);
  for (int i = 0; i < 5; i++) {
    g[i * N + 2] = 10.0f;
    g[i * N + 3] = 10.0f;
    g[i * N + 11] = 0.8f;
    g[i * N + 15] = 0.6f;
    g[i * N + 39] = 0.4f;
  }
  g[0 * N + 5] = 0.0f;   // a rect: its alpha and its border's
  g[1 * N + 5] = 1.0f;   // a glyph with a horizontal gradient: its alpha and its right alpha
  g[1 * N + 4] = 1.0f;
  g[2 * N + 5] = 14.0f;  // a layer of its own opened
  g[3 * N + 5] = 0.0f;   // inside it: untouched
  g[4 * N + 5] = 15.0f;  // its close: its alpha
  double moves[5] = {0};
  mb_host_group_set(3, g, moves, 5);
  float h[5 * N];
  memset(h, 0, sizeof h);
  h[5] = MB_GROUP_HEAD;
  h[12] = 3.0f;
  h[13] = 0.0f;
  h[14] = 5.0f;
  h[11] = 0.25f;
  float out[5 * N];
  CHECK(mb_groups_floats_all(out, h, 5) == 5);
  float keep = (float)((double)0.8f * (1.0 - (double)0.25f));
  CHECK(out[0 * N + 11] == keep && out[0 * N + 15] == (float)((double)0.6f * 0.75) && out[0 * N + 39] == 0.4f);
  CHECK(out[1 * N + 11] == keep && out[1 * N + 39] == (float)((double)0.4f * 0.75) && out[1 * N + 15] == 0.6f);
  CHECK(out[2 * N + 11] == 0.8f);
  CHECK(out[3 * N + 11] == 0.8f && out[3 * N + 15] == 0.6f);
  CHECK(out[4 * N + 11] == keep);
  h[11] = 0.0f;
  CHECK(mb_groups_floats_all(out, h, 5) == 5);
  for (int i = 0; i < 5; i++) CHECK(out[i * N + 11] == 0.8f);
  // Fully faded all_cullable group is skipped when cull=1, kept when cull=0; non-cullable (kind 4) is never skipped.
  float cg[2 * N];
  double cm[2] = {0, 0};
  inst_at(cg, 10, 10, 0);
  inst_at(cg + N, 30, 10, 1);
  mb_host_group_set(11, cg, cm, 2);
  float ch[2 * N];
  memset(ch, 0, sizeof ch);
  head_at(ch, 0, 0, 11, 0, 2);
  ch[11] = 1.0f;
  CHECK(mb_groups_floats(out, ch, 2) == 0);
  CHECK(mb_groups_floats_all(out, ch, 2) == 2);
  float ng[1 * N];
  double nm[1] = {0};
  inst_at(ng, 10, 10, 4);
  mb_host_group_set(12, ng, nm, 1);
  float nh[1 * N];
  memset(nh, 0, sizeof nh);
  head_at(nh, 0, 0, 12, 0, 1);
  nh[11] = 1.0f;
  CHECK(mb_groups_floats(out, nh, 1) == 1);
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
  test_clip_corners();
  test_nested();
  test_scan();
  test_scan_random();
  test_stationary();
  test_stationary_random();
  test_drive();
  test_fade();
  printf("groups_test: ok, %d checks\n", checks);
  return 0;
}
