// MBFB1: a recorded stream of the frames a host was handed (the 60-float instance buffers, their clear colour and the
// parts said to differ), replayed offscreen by invar-bench-gpu --replay. Plain C99, no renderer: parsed, encoded and
// checked here alone (mbfb_replay_test.c), drawn by bench_gpu_clock.c.
//
// Little-endian throughout. Header (44 bytes): magic "MBFB1\0\0\0", uint32 inst_floats (60), float64 w, h, scale
// (finite, > 0), uint32 frame_count (1..100000), uint32 flags (bit 0: dark). Then each frame: float64 clear r, g, b,
// uint32 inst_count (0..1000000), uint32 dirty_whole (0 or 1), uint32 dirty_n (0..8), float64 dirty rects
// [dirty_n * 4] (x, y, w, h), float32 inst [inst_count * inst_floats]. Nothing after the last frame.
//
// Every read is bounded by what is left: a file truncated, with a wrong magic or instance width, a size that is not
// finite or not positive, a count out of range or bytes past the last frame is refused (nonzero), never read past.

#ifndef INVAR_MBFB_REPLAY_H
#define INVAR_MBFB_REPLAY_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__GNUC__) || defined(__clang__)
#define MBFB_UNUSED __attribute__((unused))
#else
#define MBFB_UNUSED
#endif

#define MBFB_MAGIC "MBFB1\0\0\0"
#define MBFB_HEADER_BYTES 44u
#define MBFB_INST_FLOATS 60u
#define MBFB_MAX_FRAMES 100000u
#define MBFB_MAX_INST 1000000u
#define MBFB_MAX_DIRTY 8u
#define MBFB_FLAG_DARK 1u
// (the instance slot holding a texture's id: > 0 an image's, < 0 a glass group's, 0 none)
#define MBFB_TID_SLOT 20u
// (the instance slot holding its kind; a kept group's header, kind 13, stands for instances a host keeps, not recorded)
#define MBFB_KIND_SLOT 5u
#define MBFB_KIND_GROUP_HEAD 13

enum {
  MBFB_OK = 0,
  MBFB_E_TRUNCATED = 1,
  MBFB_E_MAGIC = 2,
  MBFB_E_INST_FLOATS = 3,
  MBFB_E_SIZE = 4,
  MBFB_E_FRAME_COUNT = 5,
  MBFB_E_INST_COUNT = 6,
  MBFB_E_DIRTY_WHOLE = 7,
  MBFB_E_DIRTY_N = 8,
  MBFB_E_NOT_FINITE = 9,
  MBFB_E_TRAILING = 10,
  MBFB_E_NOMEM = 11,
  MBFB_E_IO = 12,
};

typedef struct {
  double clear[3];
  uint32_t inst_count;
  uint32_t dirty_whole;
  uint32_t dirty_n;
  double dirty[MBFB_MAX_DIRTY * 4];
  float *inst;  // inst_count * MBFB_INST_FLOATS (NULL where none)
} MbfbFrame;

typedef struct {
  double w, h, scale;
  uint32_t flags;
  uint32_t frame_count;
  MbfbFrame *frames;
} MbfbStream;

static MBFB_UNUSED const char *mbfb_error_name(int e) {
  switch (e) {
    case MBFB_OK: return "ok";
    case MBFB_E_TRUNCATED: return "truncated";
    case MBFB_E_MAGIC: return "bad magic (not MBFB1)";
    case MBFB_E_INST_FLOATS: return "inst_floats is not 60";
    case MBFB_E_SIZE: return "w, h or scale not finite and positive";
    case MBFB_E_FRAME_COUNT: return "frame_count out of 1..100000";
    case MBFB_E_INST_COUNT: return "inst_count out of 0..1000000";
    case MBFB_E_DIRTY_WHOLE: return "dirty_whole is not 0 or 1";
    case MBFB_E_DIRTY_N: return "dirty_n out of 0..8";
    case MBFB_E_NOT_FINITE: return "clear colour or dirty rect not finite";
    case MBFB_E_TRAILING: return "bytes past the last frame";
    case MBFB_E_NOMEM: return "out of memory";
    case MBFB_E_IO: return "cannot read the file";
    default: return "unknown error";
  }
}

static MBFB_UNUSED uint32_t mbfb_le_u32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static MBFB_UNUSED double mbfb_le_f64(const uint8_t *p) {
  uint64_t u = 0;
  for (int i = 7; i >= 0; i--) u = (u << 8) | p[i];
  double d;
  memcpy(&d, &u, sizeof d);
  return d;
}

static MBFB_UNUSED float mbfb_le_f32(const uint8_t *p) {
  uint32_t u = mbfb_le_u32(p);
  float f;
  memcpy(&f, &u, sizeof f);
  return f;
}

static MBFB_UNUSED void mbfb_put_u32(uint8_t *p, uint32_t v) {
  for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static MBFB_UNUSED void mbfb_put_f64(uint8_t *p, double d) {
  uint64_t u;
  memcpy(&u, &d, sizeof u);
  for (int i = 0; i < 8; i++) p[i] = (uint8_t)(u >> (8 * i));
}

static MBFB_UNUSED void mbfb_put_f32(uint8_t *p, float f) {
  uint32_t u;
  memcpy(&u, &f, sizeof u);
  mbfb_put_u32(p, u);
}

static MBFB_UNUSED void mbfb_free(MbfbStream *s) {
  if (!s) return;
  if (s->frames) {
    for (uint32_t i = 0; i < s->frame_count; i++) free(s->frames[i].inst);
    free(s->frames);
  }
  memset(s, 0, sizeof *s);
}

// (a cursor over the bytes: `take` hands the next n of them, or NULL where fewer are left, the cursor unmoved)
typedef struct {
  const uint8_t *p;
  size_t left;
} MbfbCursor;

static MBFB_UNUSED const uint8_t *mbfb_take(MbfbCursor *c, size_t n) {
  if (n > c->left) return NULL;
  const uint8_t *at = c->p;
  c->p += n;
  c->left -= n;
  return at;
}

// Parses `len` bytes into `out` (owned: mbfb_free), MBFB_OK or the first error (`out` then empty).
static MBFB_UNUSED int mbfb_parse(const uint8_t *buf, size_t len, MbfbStream *out) {
  memset(out, 0, sizeof *out);
  if (!buf && len) return MBFB_E_IO;
  MbfbCursor c = {buf, len};
  const uint8_t *h = mbfb_take(&c, MBFB_HEADER_BYTES);
  if (!h) return MBFB_E_TRUNCATED;
  if (memcmp(h, MBFB_MAGIC, 8) != 0) return MBFB_E_MAGIC;
  if (mbfb_le_u32(h + 8) != MBFB_INST_FLOATS) return MBFB_E_INST_FLOATS;
  double w = mbfb_le_f64(h + 12), hh = mbfb_le_f64(h + 20), scale = mbfb_le_f64(h + 28);
  if (!isfinite(w) || !isfinite(hh) || !isfinite(scale) || !(w > 0.0) || !(hh > 0.0) || !(scale > 0.0))
    return MBFB_E_SIZE;
  uint32_t frames = mbfb_le_u32(h + 36);
  if (frames < 1 || frames > MBFB_MAX_FRAMES) return MBFB_E_FRAME_COUNT;
  // (every frame at least 36 bytes: a count past what is left is refused before anything is allocated for it)
  if ((uint64_t)frames * 36u > (uint64_t)c.left) return MBFB_E_TRUNCATED;
  out->w = w;
  out->h = hh;
  out->scale = scale;
  out->flags = mbfb_le_u32(h + 40);
  out->frames = (MbfbFrame *)calloc(frames, sizeof(MbfbFrame));
  if (!out->frames) return MBFB_E_NOMEM;
  out->frame_count = frames;
  int err = MBFB_OK;
  for (uint32_t fi = 0; fi < frames && err == MBFB_OK; fi++) {
    MbfbFrame *f = &out->frames[fi];
    const uint8_t *fh = mbfb_take(&c, 36);
    if (!fh) { err = MBFB_E_TRUNCATED; break; }
    for (int k = 0; k < 3; k++) {
      f->clear[k] = mbfb_le_f64(fh + 8 * k);
      if (!isfinite(f->clear[k])) err = MBFB_E_NOT_FINITE;
    }
    if (err) break;
    f->inst_count = mbfb_le_u32(fh + 24);
    f->dirty_whole = mbfb_le_u32(fh + 28);
    f->dirty_n = mbfb_le_u32(fh + 32);
    if (f->inst_count > MBFB_MAX_INST) { err = MBFB_E_INST_COUNT; break; }
    if (f->dirty_whole > 1) { err = MBFB_E_DIRTY_WHOLE; break; }
    if (f->dirty_n > MBFB_MAX_DIRTY) { err = MBFB_E_DIRTY_N; break; }
    const uint8_t *dr = mbfb_take(&c, (size_t)f->dirty_n * 4u * 8u);
    if (!dr) { err = MBFB_E_TRUNCATED; break; }
    for (uint32_t k = 0; k < f->dirty_n * 4u; k++) {
      f->dirty[k] = mbfb_le_f64(dr + 8 * k);
      if (!isfinite(f->dirty[k])) err = MBFB_E_NOT_FINITE;
    }
    if (err) break;
    // (at most 1e6 * 60 floats: 240 MB, within a size_t; checked against what is left before allocating)
    uint64_t nfl = (uint64_t)f->inst_count * MBFB_INST_FLOATS;
    if (nfl * 4u > (uint64_t)c.left) { err = MBFB_E_TRUNCATED; break; }
    const uint8_t *ip = mbfb_take(&c, (size_t)(nfl * 4u));
    if (nfl) {
      f->inst = (float *)malloc((size_t)nfl * sizeof(float));
      if (!f->inst) { err = MBFB_E_NOMEM; break; }
      for (uint64_t k = 0; k < nfl; k++) f->inst[k] = mbfb_le_f32(ip + 4 * k);
    }
  }
  if (err == MBFB_OK && c.left != 0) err = MBFB_E_TRAILING;
  if (err != MBFB_OK) mbfb_free(out);
  return err;
}

// The bytes `s` is written as (malloc'd into *out, *out_len): MBFB_OK, or MBFB_E_* where `s` breaks a bound the
// parser holds it to.
static MBFB_UNUSED int mbfb_encode(const MbfbStream *s, uint8_t **out, size_t *out_len) {
  *out = NULL;
  *out_len = 0;
  if (!isfinite(s->w) || !isfinite(s->h) || !isfinite(s->scale) || !(s->w > 0.0) || !(s->h > 0.0) ||
      !(s->scale > 0.0))
    return MBFB_E_SIZE;
  if (s->frame_count < 1 || s->frame_count > MBFB_MAX_FRAMES) return MBFB_E_FRAME_COUNT;
  uint64_t total = MBFB_HEADER_BYTES;
  for (uint32_t i = 0; i < s->frame_count; i++) {
    const MbfbFrame *f = &s->frames[i];
    if (f->inst_count > MBFB_MAX_INST) return MBFB_E_INST_COUNT;
    if (f->dirty_whole > 1) return MBFB_E_DIRTY_WHOLE;
    if (f->dirty_n > MBFB_MAX_DIRTY) return MBFB_E_DIRTY_N;
    total += 36u + (uint64_t)f->dirty_n * 32u + (uint64_t)f->inst_count * MBFB_INST_FLOATS * 4u;
  }
  if (total > (uint64_t)SIZE_MAX) return MBFB_E_NOMEM;
  uint8_t *b = (uint8_t *)malloc((size_t)total);
  if (!b) return MBFB_E_NOMEM;
  uint8_t *p = b;
  memcpy(p, MBFB_MAGIC, 8);
  mbfb_put_u32(p + 8, MBFB_INST_FLOATS);
  mbfb_put_f64(p + 12, s->w);
  mbfb_put_f64(p + 20, s->h);
  mbfb_put_f64(p + 28, s->scale);
  mbfb_put_u32(p + 36, s->frame_count);
  mbfb_put_u32(p + 40, s->flags);
  p += MBFB_HEADER_BYTES;
  for (uint32_t i = 0; i < s->frame_count; i++) {
    const MbfbFrame *f = &s->frames[i];
    for (int k = 0; k < 3; k++) mbfb_put_f64(p + 8 * k, f->clear[k]);
    mbfb_put_u32(p + 24, f->inst_count);
    mbfb_put_u32(p + 28, f->dirty_whole);
    mbfb_put_u32(p + 32, f->dirty_n);
    p += 36;
    for (uint32_t k = 0; k < f->dirty_n * 4u; k++, p += 8) mbfb_put_f64(p, f->dirty[k]);
    uint64_t nfl = (uint64_t)f->inst_count * MBFB_INST_FLOATS;
    for (uint64_t k = 0; k < nfl; k++, p += 4) mbfb_put_f32(p, f->inst[k]);
  }
  *out = b;
  *out_len = (size_t)total;
  return MBFB_OK;
}

// Reads and parses the file at `path` (`path_len` bytes, not NUL-terminated).
static MBFB_UNUSED int mbfb_load(const char *path, size_t path_len, MbfbStream *out) {
  memset(out, 0, sizeof *out);
  char *z = (char *)malloc(path_len + 1);
  if (!z) return MBFB_E_NOMEM;
  memcpy(z, path, path_len);
  z[path_len] = '\0';
  FILE *fp = fopen(z, "rb");
  free(z);
  if (!fp) return MBFB_E_IO;
  uint8_t *buf = NULL;
  size_t len = 0, cap = 0;
  int err = MBFB_OK;
  for (;;) {
    if (len == cap) {
      size_t ncap = cap ? cap * 2 : 1u << 16;
      if (ncap < cap) { err = MBFB_E_NOMEM; break; }
      uint8_t *nb = (uint8_t *)realloc(buf, ncap);
      if (!nb) { err = MBFB_E_NOMEM; break; }
      buf = nb;
      cap = ncap;
    }
    size_t got = fread(buf + len, 1, cap - len, fp);
    len += got;
    if (got == 0) {
      if (ferror(fp)) err = MBFB_E_IO;
      break;
    }
  }
  fclose(fp);
  if (err == MBFB_OK) err = mbfb_parse(buf, len, out);
  free(buf);
  return err;
}

// Group headers left in the stream (kind 13, its slot rounded): each stands for a kept group's instances (the host's,
// @hostapi.group_set) the stream does not hold, so a replay draws none of them; a stream recorded before
// damage::Groups::draw_out wrote them out. How many.
static MBFB_UNUSED uint64_t mbfb_unresolved_group_headers(const MbfbStream *s) {
  uint64_t n = 0;
  for (uint32_t i = 0; i < s->frame_count; i++) {
    const MbfbFrame *f = &s->frames[i];
    for (uint32_t k = 0; k < f->inst_count; k++) {
      float kind = f->inst[(size_t)k * MBFB_INST_FLOATS + MBFB_KIND_SLOT];
      if (isfinite(kind) && floorf(kind + 0.5f) == (float)MBFB_KIND_GROUP_HEAD) n++;
    }
  }
  return n;
}

// Images left out (--zero-textures): every instance's image id (> 0) put to none, glass groups (< 0) kept. How many.
static MBFB_UNUSED uint64_t mbfb_zero_textures(MbfbStream *s) {
  uint64_t n = 0;
  for (uint32_t i = 0; i < s->frame_count; i++) {
    MbfbFrame *f = &s->frames[i];
    for (uint32_t k = 0; k < f->inst_count; k++) {
      float *tid = &f->inst[(size_t)k * MBFB_INST_FLOATS + MBFB_TID_SLOT];
      if (*tid > 0.0f) {
        *tid = 0.0f;
        n++;
      }
    }
  }
  return n;
}

#endif
