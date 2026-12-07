// Separable 4-tap Catmull-Rom ([-1, 9, 9, -1] / 16) mip chain for 8-bit 4-channel images.
// Channel-order agnostic on channels 0..2 (RGBA or BGRA); channel 3 is alpha (premultiplied clamped
// c <= a when opaque == 0, forced to 255 when opaque != 0).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__SSE2__) || (defined(_MSC_VER) && !defined(__clang__) && (defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)))
#define MB_CR_SIMD_SSE2 1
#include <emmintrin.h>
#elif defined(__aarch64__) && defined(__ARM_NEON) && \
    (!defined(__BYTE_ORDER__) || __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
#define MB_CR_SIMD_NEON 1
#include <arm_neon.h>
#endif

static inline uint8_t mb_cr_clamp_u8(int v) {
  return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

static inline int mb_cr_mip_count(int w, int h) {
  int mips = 1;
  unsigned int m = (unsigned int)(w > h ? w : h);
  while (m > 1u && mips < 16) {
    m >>= 1;
    mips++;
  }
  return mips;
}

static inline size_t mb_cr_mip_ring_bytes(int w) {
  int nw = w > 1 ? (w >> 1) : 1;
  return (size_t)nw * 16u;
}

static inline void mb_cr_pixel_scalar(const uint8_t *a, const uint8_t *b, const uint8_t *c, const uint8_t *d,
                                      uint8_t *out, int opaque) {
  uint8_t al = opaque ? 255 : mb_cr_clamp_u8((-(int)a[3] + 9 * (int)b[3] + 9 * (int)c[3] - (int)d[3] + 8) >> 4);
  uint8_t c0 = mb_cr_clamp_u8((-(int)a[0] + 9 * (int)b[0] + 9 * (int)c[0] - (int)d[0] + 8) >> 4);
  uint8_t c1 = mb_cr_clamp_u8((-(int)a[1] + 9 * (int)b[1] + 9 * (int)c[1] - (int)d[1] + 8) >> 4);
  uint8_t c2 = mb_cr_clamp_u8((-(int)a[2] + 9 * (int)b[2] + 9 * (int)c[2] - (int)d[2] + 8) >> 4);
  if (!opaque) {
    if (c0 > al) c0 = al;
    if (c1 > al) c1 = al;
    if (c2 > al) c2 = al;
  }
  out[0] = c0;
  out[1] = c1;
  out[2] = c2;
  out[3] = al;
}

#if defined(MB_CR_SIMD_SSE2)
static inline __m128i mb_cr_4px_sse2(__m128i va, __m128i vb, __m128i vc, __m128i vd, int opaque) {
  const __m128i zero = _mm_setzero_si128();
  const __m128i bias = _mm_set1_epi16(8);
  __m128i bc_lo = _mm_add_epi16(_mm_unpacklo_epi8(vb, zero), _mm_unpacklo_epi8(vc, zero));
  __m128i ad_lo = _mm_add_epi16(_mm_unpacklo_epi8(va, zero), _mm_unpacklo_epi8(vd, zero));
  __m128i s_lo = _mm_add_epi16(bc_lo, _mm_slli_epi16(bc_lo, 3));
  s_lo = _mm_srai_epi16(_mm_add_epi16(_mm_sub_epi16(s_lo, ad_lo), bias), 4);

  __m128i bc_hi = _mm_add_epi16(_mm_unpackhi_epi8(vb, zero), _mm_unpackhi_epi8(vc, zero));
  __m128i ad_hi = _mm_add_epi16(_mm_unpackhi_epi8(va, zero), _mm_unpackhi_epi8(vd, zero));
  __m128i s_hi = _mm_add_epi16(bc_hi, _mm_slli_epi16(bc_hi, 3));
  s_hi = _mm_srai_epi16(_mm_add_epi16(_mm_sub_epi16(s_hi, ad_hi), bias), 4);

  __m128i out = _mm_packus_epi16(s_lo, s_hi);
  if (opaque) {
    out = _mm_or_si128(out, _mm_set1_epi32((int)0xFF000000u));
  } else {
    __m128i a = _mm_srli_epi32(out, 24);
    a = _mm_or_si128(a, _mm_slli_epi32(a, 8));
    a = _mm_or_si128(a, _mm_slli_epi32(a, 16));
    out = _mm_min_epu8(out, a);
  }
  return out;
}
#elif defined(MB_CR_SIMD_NEON)
static inline uint8x16_t mb_cr_4px_neon(uint8x16_t va, uint8x16_t vb, uint8x16_t vc, uint8x16_t vd, int opaque) {
  const int16x8_t bias = vdupq_n_s16(8);
  int16x8_t bc_lo = vreinterpretq_s16_u16(vaddl_u8(vget_low_u8(vb), vget_low_u8(vc)));
  int16x8_t ad_lo = vreinterpretq_s16_u16(vaddl_u8(vget_low_u8(va), vget_low_u8(vd)));
  int16x8_t s_lo = vaddq_s16(vsubq_s16(vaddq_s16(bc_lo, vshlq_n_s16(bc_lo, 3)), ad_lo), bias);
  uint8x8_t r_lo = vqmovun_s16(vshrq_n_s16(s_lo, 4));

  int16x8_t bc_hi = vreinterpretq_s16_u16(vaddl_u8(vget_high_u8(vb), vget_high_u8(vc)));
  int16x8_t ad_hi = vreinterpretq_s16_u16(vaddl_u8(vget_high_u8(va), vget_high_u8(vd)));
  int16x8_t s_hi = vaddq_s16(vsubq_s16(vaddq_s16(bc_hi, vshlq_n_s16(bc_hi, 3)), ad_hi), bias);
  uint8x8_t r_hi = vqmovun_s16(vshrq_n_s16(s_hi, 4));

  uint8x16_t out = vcombine_u8(r_lo, r_hi);
  if (opaque) {
    out = vreinterpretq_u8_u32(vorrq_u32(vreinterpretq_u32_u8(out), vdupq_n_u32(0xFF000000u)));
  } else {
    uint32x4_t a = vshrq_n_u32(vreinterpretq_u32_u8(out), 24);
    a = vorrq_u32(a, vshlq_n_u32(a, 8));
    a = vorrq_u32(a, vshlq_n_u32(a, 16));
    out = vminq_u8(out, vreinterpretq_u8_u32(a));
  }
  return out;
}
#endif

static inline void mb_cr_hrow(const uint8_t *r, int mw, uint8_t *out, int nw, int opaque) {
  if (mw == 1) {
    memcpy(out, r, 4);
    if (opaque) out[3] = 255;
    return;
  }
  {
    int xp1 = 1 < mw ? 1 : mw - 1;
    int xp2 = 2 < mw ? 2 : mw - 1;
    mb_cr_pixel_scalar(r, r, r + (size_t)xp1 * 4u, r + (size_t)xp2 * 4u, out, opaque);
  }
  int x = 1;
#if defined(MB_CR_SIMD_SSE2)
  for (; x <= nw - 4 && 2 * x + 8 < mw; x += 4) {
    const uint8_t *p = r + (size_t)(2 * x - 1) * 4u;
    __m128 ab0 = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)p));
    __m128 ab1 = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)(p + 16)));
    __m128 cd0 = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)(p + 8)));
    __m128 cd1 = _mm_castsi128_ps(_mm_loadu_si128((const __m128i *)(p + 24)));
    __m128i va = _mm_castps_si128(_mm_shuffle_ps(ab0, ab1, _MM_SHUFFLE(2, 0, 2, 0)));
    __m128i vb = _mm_castps_si128(_mm_shuffle_ps(ab0, ab1, _MM_SHUFFLE(3, 1, 3, 1)));
    __m128i vc = _mm_castps_si128(_mm_shuffle_ps(cd0, cd1, _MM_SHUFFLE(2, 0, 2, 0)));
    __m128i vd = _mm_castps_si128(_mm_shuffle_ps(cd0, cd1, _MM_SHUFFLE(3, 1, 3, 1)));
    _mm_storeu_si128((__m128i *)(out + (size_t)x * 4u), mb_cr_4px_sse2(va, vb, vc, vd, opaque));
  }
#elif defined(MB_CR_SIMD_NEON)
  for (; x <= nw - 4 && 2 * x + 8 < mw; x += 4) {
    const uint8_t *p = r + (size_t)(2 * x - 1) * 4u;
    uint32x4_t ab0 = vreinterpretq_u32_u8(vld1q_u8(p));
    uint32x4_t ab1 = vreinterpretq_u32_u8(vld1q_u8(p + 16));
    uint32x4_t cd0 = vreinterpretq_u32_u8(vld1q_u8(p + 8));
    uint32x4_t cd1 = vreinterpretq_u32_u8(vld1q_u8(p + 24));
    uint8x16_t va = vreinterpretq_u8_u32(vuzp1q_u32(ab0, ab1));
    uint8x16_t vb = vreinterpretq_u8_u32(vuzp2q_u32(ab0, ab1));
    uint8x16_t vc = vreinterpretq_u8_u32(vuzp1q_u32(cd0, cd1));
    uint8x16_t vd = vreinterpretq_u8_u32(vuzp2q_u32(cd0, cd1));
    vst1q_u8(out + (size_t)x * 4u, mb_cr_4px_neon(va, vb, vc, vd, opaque));
  }
#endif
  for (; x < nw; x++) {
    int x0 = x * 2;
    int xm1 = x0 - 1;
    int xp1 = x0 + 1 < mw ? x0 + 1 : mw - 1;
    int xp2 = x0 + 2 < mw ? x0 + 2 : mw - 1;
    mb_cr_pixel_scalar(r + (size_t)xm1 * 4u, r + (size_t)x0 * 4u, r + (size_t)xp1 * 4u, r + (size_t)xp2 * 4u,
                       out + (size_t)x * 4u, opaque);
  }
}

static inline void mb_cr_vrow(const uint8_t *ra, const uint8_t *rb, const uint8_t *rc, const uint8_t *rd,
                              uint8_t *out, int nw, int opaque) {
  int x = 0;
#if defined(MB_CR_SIMD_SSE2)
  for (; x <= nw - 4; x += 4) {
    size_t off = (size_t)x * 4u;
    __m128i va = _mm_loadu_si128((const __m128i *)(ra + off));
    __m128i vb = _mm_loadu_si128((const __m128i *)(rb + off));
    __m128i vc = _mm_loadu_si128((const __m128i *)(rc + off));
    __m128i vd = _mm_loadu_si128((const __m128i *)(rd + off));
    _mm_storeu_si128((__m128i *)(out + off), mb_cr_4px_sse2(va, vb, vc, vd, opaque));
  }
#elif defined(MB_CR_SIMD_NEON)
  for (; x <= nw - 4; x += 4) {
    size_t off = (size_t)x * 4u;
    uint8x16_t va = vld1q_u8(ra + off);
    uint8x16_t vb = vld1q_u8(rb + off);
    uint8x16_t vc = vld1q_u8(rc + off);
    uint8x16_t vd = vld1q_u8(rd + off);
    vst1q_u8(out + off, mb_cr_4px_neon(va, vb, vc, vd, opaque));
  }
#endif
  for (; x < nw; x++) {
    size_t off = (size_t)x * 4u;
    mb_cr_pixel_scalar(ra + off, rb + off, rc + off, rd + off, out + off, opaque);
  }
}

static inline const uint8_t *mb_cr_ring_row(const uint8_t *prev, int mw, int nw, uint8_t *ring4,
                                            int cached_src[4], int sy, int opaque) {
  int slot = sy & 3;
  uint8_t *dst_row = ring4 + (size_t)slot * (size_t)nw * 4u;
  if (cached_src[slot] != sy) {
    mb_cr_hrow(prev + (size_t)sy * (size_t)mw * 4u, mw, dst_row, nw, opaque);
    cached_src[slot] = sy;
  }
  return dst_row;
}

// Processes output rows [y_start, y_end) using a 4-row rolling ring buffer (min(mh, 4) * nw * 4 bytes,
// or 0 bytes when mh == 1) so horizontal outputs stay in L1 cache and bands run independently in parallel.
static inline void mb_cr_mip_step_rows(const uint8_t *prev, int mw, int mh, uint8_t *dst,
                                       int y_start, int y_end, uint8_t *ring4, int opaque) {
  int nw = mw > 1 ? (mw >> 1) : 1;
  size_t row_bytes = (size_t)nw * 4u;
  if (y_start >= y_end) return;
  if (mh == 1) {
    if (y_start == 0) mb_cr_hrow(prev, mw, dst, nw, opaque);
    return;
  }
  int cached_src[4] = {-1, -1, -1, -1};
  for (int y = y_start; y < y_end; y++) {
    int y0 = y * 2;
    int ym1 = y0 > 0 ? y0 - 1 : 0;
    int yp1 = y0 + 1 < mh ? y0 + 1 : mh - 1;
    int yp2 = y0 + 2 < mh ? y0 + 2 : mh - 1;
    const uint8_t *ra = mb_cr_ring_row(prev, mw, nw, ring4, cached_src, ym1, opaque);
    const uint8_t *rb = mb_cr_ring_row(prev, mw, nw, ring4, cached_src, y0, opaque);
    const uint8_t *rc = mb_cr_ring_row(prev, mw, nw, ring4, cached_src, yp1, opaque);
    const uint8_t *rd = mb_cr_ring_row(prev, mw, nw, ring4, cached_src, yp2, opaque);
    mb_cr_vrow(ra, rb, rc, rd, dst + (size_t)y * row_bytes, nw, opaque);
  }
}

static inline void mb_cr_mip_step(const uint8_t *prev, int mw, int mh, uint8_t *dst, uint8_t *tmp, int opaque) {
  int nh = mh > 1 ? (mh >> 1) : 1;
  mb_cr_mip_step_rows(prev, mw, mh, dst, 0, nh, tmp, opaque);
}
