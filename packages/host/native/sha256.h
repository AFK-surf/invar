#ifndef MB_SHA256_H
#define MB_SHA256_H
#include <stddef.h>

static inline unsigned mb_sha_rotr(unsigned x, int n) { return (x >> n) | (x << (32 - n)); }

// SHA-256 of `a` (`an` bytes) followed by `b` (`bn` bytes), into `out`: nothing allocated.
static inline void mb_sha256_2(const unsigned char *a, size_t an, const unsigned char *b, size_t bn, unsigned char out[32]) {
  static const unsigned k[64] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98,
      0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
      0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8,
      0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
      0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819,
      0xd6990624, 0xf40e3585, 0x106aa070, 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
      0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7,
      0xc67178f2};
  unsigned h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  // (its message: the data, a 1 bit, zeros, its length in bits as 64 bits, in whole blocks of 64 bytes)
  size_t len = an + bn, total = (len + 9 + 63) / 64 * 64;
  unsigned long long bits = (unsigned long long)len * 8;
  for (size_t at = 0; at < total; at += 64) {
    unsigned char blk[64];
    for (size_t i = 0; i < 64; i++) {
      size_t q = at + i;
      blk[i] = q < an ? a[q] : q < len ? b[q - an] : q == len ? 0x80 : q >= total - 8 ? (unsigned char)(bits >> (8 * (total - 1 - q))) : 0;
    }
    unsigned w[64];
    for (int i = 0; i < 16; i++)
      w[i] = (unsigned)blk[4 * i] << 24 | (unsigned)blk[4 * i + 1] << 16 | (unsigned)blk[4 * i + 2] << 8 | blk[4 * i + 3];
    for (int i = 16; i < 64; i++) {
      unsigned s0 = mb_sha_rotr(w[i - 15], 7) ^ mb_sha_rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
      unsigned s1 = mb_sha_rotr(w[i - 2], 17) ^ mb_sha_rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
      w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    unsigned va = h[0], vb = h[1], vc = h[2], vd = h[3], ve = h[4], vf = h[5], vg = h[6], vh = h[7];
    for (int i = 0; i < 64; i++) {
      unsigned t1 = vh + (mb_sha_rotr(ve, 6) ^ mb_sha_rotr(ve, 11) ^ mb_sha_rotr(ve, 25)) + ((ve & vf) ^ (~ve & vg)) + k[i] + w[i];
      unsigned t2 = (mb_sha_rotr(va, 2) ^ mb_sha_rotr(va, 13) ^ mb_sha_rotr(va, 22)) + ((va & vb) ^ (va & vc) ^ (vb & vc));
      vh = vg, vg = vf, vf = ve, ve = vd + t1, vd = vc, vc = vb, vb = va, va = t1 + t2;
    }
    h[0] += va, h[1] += vb, h[2] += vc, h[3] += vd, h[4] += ve, h[5] += vf, h[6] += vg, h[7] += vh;
  }
  for (int i = 0; i < 8; i++)
    for (int j = 0; j < 4; j++) out[4 * i + j] = (unsigned char)(h[i] >> (24 - 8 * j));
}

#endif
