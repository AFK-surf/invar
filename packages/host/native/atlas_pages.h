// How many pages a glyph atlas may have: a texture array of squares `side` texels a side (hostapi's
// zz_invar_atlas_pages.pion places glyphs in it, a glyph on page p said p * side down past its place in it). At least
// 2, at most 32 and 128 MiB, and what the device takes; or what the program says (mb_render_set_atlas_max_pages,
// else INVAR_ATLAS_PAGES: 1 is one page, as before pages).
#ifndef MB_ATLAS_PAGES_H
#define MB_ATLAS_PAGES_H

#include <stdint.h>
#include "invar_env.h"
#include <stdlib.h>
#ifdef _WIN32
#include <wchar.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define MB_ATLAS_PAGES_BUDGET (128LL * 1024 * 1024)
#define MB_ATLAS_PAGES_MOST 32
#define MB_ATLAS_SIDE_MIN 256

static inline int mb_atlas_floor_pow2(int v) {
  if (v <= 0) return 0;
  int p = 1;
  while (p <= v / 2) p <<= 1;
  return p;
}

// Initial glyph-atlas page side clamped to GL_MAX_TEXTURE_SIZE (power-of-two so hostapi::Atlas divides cleanly into
// 512px plots without wasted margin, keeping `desired` whenever `max_2d >= desired`; ES3 guarantees max_2d >= 2048).
static inline int mb_atlas_side_initial(int desired, int max_2d) {
  if (desired <= 0) return 0;
  if (max_2d <= 0 || max_2d >= desired) return desired;
  int p = mb_atlas_floor_pow2(max_2d);
  return p >= MB_ATLAS_SIDE_MIN ? p : MB_ATLAS_SIDE_MIN;
}

// Next smaller page side after glTexStorage3D(GL_TEXTURE_2D_ARRAY, ...) fails on `failed_side` (e.g. Android emulator
// gfxstream enforcing GL_MAX_3D_TEXTURE_SIZE < 4096 on 2D texture arrays, or GPU OOM): jumps straight to
// floor_pow2(max_3d) when that is smaller than `failed_side`, else halves down to MB_ATLAS_SIDE_MIN; 0 stops retry.
static inline int mb_atlas_side_fallback(int failed_side, int max_3d) {
  if (failed_side <= MB_ATLAS_SIDE_MIN) return 0;
  int next = failed_side / 2;
  if (max_3d > 0 && max_3d < failed_side) {
    int p3d = mb_atlas_floor_pow2(max_3d);
    if (p3d > 0 && p3d < next) next = p3d;
  }
  return next >= MB_ATLAS_SIDE_MIN ? next : 0;
}

// what the program said (mb_render_set_atlas_max_pages; 0: nothing), the host's render file's
extern int mb_atlas_pages_said;

#ifdef _WIN32
const wchar_t *mb_win_env(const wchar_t *name);
static inline int mb_atlas_pages_env(void) {
  const wchar_t *v = mb_win_env(L"INVAR_ATLAS_PAGES");
  return v && *v ? (int)wcstol(v, NULL, 10) : 0;
}
#else
static inline int mb_atlas_pages_env(void) {
  const char *v = invar_getenv("INVAR_ATLAS_PAGES");
  return v && *v ? atoi(v) : 0;
}
#endif

static inline int mb_atlas_pages_cap(int side, int texel_bytes, int device_most) {
  if (side <= 0) return 0;
  int said = mb_atlas_pages_said > 0 ? mb_atlas_pages_said : mb_atlas_pages_env();
  int n;
  if (said > 0) {
    n = said > MB_ATLAS_PAGES_MOST ? MB_ATLAS_PAGES_MOST : said;
  } else {
    long long page = (long long)side * side * (texel_bytes > 0 ? texel_bytes : 1);
    long long fit = MB_ATLAS_PAGES_BUDGET / page;
    n = fit > MB_ATLAS_PAGES_MOST ? MB_ATLAS_PAGES_MOST : (int)fit;
    if (n < 2) n = 2;
  }
  if (device_most > 0 && n > device_most) n = device_most;
  return n < 1 ? 1 : n;
}

#ifdef __cplusplus
}
#endif

#endif
