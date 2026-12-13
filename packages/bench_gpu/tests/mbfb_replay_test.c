// mbfb_replay.h alone (no renderer): a multi-frame stream encoded and parsed back the same, every malformed stream
// refused without reading past its bytes, --zero-textures putting only images' ids to none.
// Run: cc -std=c99 -Wall -Wextra -Werror -fsanitize=address,undefined -Ipackages/bench_gpu/compat
//      packages/bench_gpu/tests/mbfb_replay_test.c -o <out> && <out>

#define _POSIX_C_SOURCE 200809L
#include <unistd.h>

#include "mbfb_replay.h"

static int failed;
#define CHECK(c)                                                    \
  do {                                                              \
    if (!(c)) {                                                     \
      fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #c); \
      failed++;                                                     \
    }                                                               \
  } while (0)

// (the stream the round trip and the refusals start from: 3 frames, the second with 2 dirty rects, the third empty)
static MbfbFrame frames[3];
static float inst0[2 * MBFB_INST_FLOATS], inst1[3 * MBFB_INST_FLOATS];

static MbfbStream sample(void) {
  memset(frames, 0, sizeof frames);
  for (int i = 0; i < 2 * (int)MBFB_INST_FLOATS; i++) inst0[i] = (float)i * 0.5f;
  for (int i = 0; i < 3 * (int)MBFB_INST_FLOATS; i++) inst1[i] = -(float)i;
  inst0[MBFB_TID_SLOT] = 7.0f;                    // an image
  inst0[MBFB_INST_FLOATS + MBFB_TID_SLOT] = -2.0f;  // a glass group
  inst1[MBFB_TID_SLOT] = 0.0f;
  frames[0] = (MbfbFrame){{0.1, 0.2, 0.3}, 2, 1, 0, {0}, inst0};
  frames[1] = (MbfbFrame){{1.0, 1.0, 1.0}, 3, 0, 2, {0}, inst1};
  const double d[8] = {0, 0, 10, 20, 30.5, 40, 5, 6};
  memcpy(frames[1].dirty, d, sizeof d);
  frames[2] = (MbfbFrame){{0, 0, 0}, 0, 0, 0, {0}, NULL};
  return (MbfbStream){390.0, 844.0, 3.0, MBFB_FLAG_DARK, 3, frames};
}

static int parse_copy(const uint8_t *b, size_t n) {
  // (an exact-size copy, so a read past the end is the sanitizer's to catch)
  uint8_t *c = (uint8_t *)malloc(n ? n : 1);
  if (n) memcpy(c, b, n);
  MbfbStream s;
  int e = mbfb_parse(c, n, &s);
  CHECK(e == MBFB_OK || (s.frames == NULL && s.frame_count == 0));
  mbfb_free(&s);
  free(c);
  return e;
}

int main(void) {
  MbfbStream in = sample();
  uint8_t *b = NULL;
  size_t n = 0;
  CHECK(mbfb_encode(&in, &b, &n) == MBFB_OK);
  size_t want = 44 + (36 + 2 * 240) + (36 + 64 + 3 * 240) + 36;
  CHECK(n == want);
  CHECK(memcmp(b, "MBFB1\0\0\0", 8) == 0 && b[8] == 60 && b[9] == 0);

  // round trip
  {
    MbfbStream s;
    CHECK(mbfb_parse(b, n, &s) == MBFB_OK);
    CHECK(s.w == 390.0 && s.h == 844.0 && s.scale == 3.0 && s.flags == MBFB_FLAG_DARK && s.frame_count == 3);
    for (uint32_t i = 0; i < 3; i++) {
      const MbfbFrame *a = &in.frames[i], *o = &s.frames[i];
      CHECK(memcmp(a->clear, o->clear, sizeof a->clear) == 0);
      CHECK(a->inst_count == o->inst_count && a->dirty_whole == o->dirty_whole && a->dirty_n == o->dirty_n);
      CHECK(memcmp(a->dirty, o->dirty, sizeof(double) * 4 * a->dirty_n) == 0);
      CHECK(a->inst_count == 0 ? o->inst == NULL
                               : memcmp(a->inst, o->inst, sizeof(float) * MBFB_INST_FLOATS * a->inst_count) == 0);
    }
    // (and encoded again: the same bytes)
    uint8_t *b2 = NULL;
    size_t n2 = 0;
    CHECK(mbfb_encode(&s, &b2, &n2) == MBFB_OK && n2 == n && memcmp(b, b2, n) == 0);
    free(b2);
    // --zero-textures: the image's id put to none, the glass group's kept
    CHECK(mbfb_zero_textures(&s) == 1);
    CHECK(s.frames[0].inst[MBFB_TID_SLOT] == 0.0f && s.frames[0].inst[MBFB_INST_FLOATS + MBFB_TID_SLOT] == -2.0f);
    CHECK(mbfb_zero_textures(&s) == 0);
    // group headers left in: none in the sample; then kind 13 (12.6 rounds to it), not 13.5 nor 12.4 nor NaN
    CHECK(mbfb_unresolved_group_headers(&s) == 0);
    s.frames[0].inst[MBFB_KIND_SLOT] = 13.0f;
    s.frames[1].inst[MBFB_KIND_SLOT] = 12.6f;
    s.frames[1].inst[MBFB_INST_FLOATS + MBFB_KIND_SLOT] = 13.5f;
    s.frames[1].inst[2 * MBFB_INST_FLOATS + MBFB_KIND_SLOT] = NAN;
    s.frames[0].inst[MBFB_INST_FLOATS + MBFB_KIND_SLOT] = 12.4f;
    CHECK(mbfb_unresolved_group_headers(&s) == 2);
    mbfb_free(&s);
  }

  // every truncation refused (the file cut at each byte)
  {
    int refused = 0;
    for (size_t k = 0; k < n; k++) refused += parse_copy(b, k) == MBFB_E_TRUNCATED;
    CHECK(refused == (int)n);
    CHECK(parse_copy(b, n) == MBFB_OK);
  }

  uint8_t *m = (uint8_t *)malloc(n + 1);
#define MUTATED(stmt, expect)          \
  do {                                 \
    memcpy(m, b, n);                   \
    stmt;                              \
    CHECK(parse_copy(m, n) == (expect)); \
  } while (0)
  // header
  MUTATED(m[4] = '2', MBFB_E_MAGIC);
  MUTATED(m[7] = 1, MBFB_E_MAGIC);
  MUTATED(mbfb_put_u32(m + 8, 40), MBFB_E_INST_FLOATS);
  MUTATED(mbfb_put_f64(m + 12, NAN), MBFB_E_SIZE);
  MUTATED(mbfb_put_f64(m + 20, INFINITY), MBFB_E_SIZE);
  MUTATED(mbfb_put_f64(m + 28, 0.0), MBFB_E_SIZE);
  MUTATED(mbfb_put_f64(m + 12, -1.0), MBFB_E_SIZE);
  MUTATED(mbfb_put_u32(m + 36, 0), MBFB_E_FRAME_COUNT);
  MUTATED(mbfb_put_u32(m + 36, 100001), MBFB_E_FRAME_COUNT);
  // (more frames said than there are bytes for: refused before allocating them)
  MUTATED(mbfb_put_u32(m + 36, 100000), MBFB_E_TRUNCATED);
  MUTATED(mbfb_put_u32(m + 36, 4), MBFB_E_TRUNCATED);
  // first frame (at 44): clear, inst_count, dirty_whole, dirty_n
  MUTATED(mbfb_put_f64(m + 44, NAN), MBFB_E_NOT_FINITE);
  MUTATED(mbfb_put_u32(m + 44 + 24, 1000001), MBFB_E_INST_COUNT);
  MUTATED(mbfb_put_u32(m + 44 + 24, 0xFFFFFFFFu), MBFB_E_INST_COUNT);
  // (inst_count * 60 * 4 past 2^32 were it 32-bit: within range, so refused for the bytes it lacks, not wrapped)
  MUTATED(mbfb_put_u32(m + 44 + 24, 1000000), MBFB_E_TRUNCATED);
  MUTATED(mbfb_put_u32(m + 44 + 28, 2), MBFB_E_DIRTY_WHOLE);
  MUTATED(mbfb_put_u32(m + 44 + 32, 9), MBFB_E_DIRTY_N);
  MUTATED(mbfb_put_u32(m + 44 + 32, 0xFFFFFFFFu), MBFB_E_DIRTY_N);
  // second frame (at 44 + 36 + 480): a dirty rect not finite
  MUTATED(mbfb_put_f64(m + 560 + 36 + 8, INFINITY), MBFB_E_NOT_FINITE);
  // a byte past the last frame
  {
    memcpy(m, b, n);
    m[n] = 0;
    CHECK(parse_copy(m, n + 1) == MBFB_E_TRAILING);
  }
#undef MUTATED
  // the encoder holds a stream to the same bounds
  {
    MbfbStream bad = sample();
    uint8_t *x = NULL;
    size_t xn = 0;
    bad.frames[0].dirty_n = 9;
    CHECK(mbfb_encode(&bad, &x, &xn) == MBFB_E_DIRTY_N && x == NULL);
    bad = sample();
    bad.scale = INFINITY;
    CHECK(mbfb_encode(&bad, &x, &xn) == MBFB_E_SIZE && x == NULL);
  }
  // from a file: what was written read back; a missing file refused as unreadable
  {
    char path[] = "mbfb_replay_test.XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    FILE *fp = fdopen(fd, "wb");
    CHECK(fp && fwrite(b, 1, n, fp) == n);
    fclose(fp);
    MbfbStream s;
    CHECK(mbfb_load(path, strlen(path), &s) == MBFB_OK && s.frame_count == 3 && s.frames[1].dirty_n == 2);
    mbfb_free(&s);
    remove(path);
    CHECK(mbfb_load(path, strlen(path), &s) == MBFB_E_IO);
  }
  free(m);
  free(b);
  if (!failed) printf("mbfb_replay_test: OK\n");
  return failed ? 1 : 0;
}
