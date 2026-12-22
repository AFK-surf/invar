// A group's header moved by a path the host works out alone, frame by frame (@hostapi.group_way, @hostapi.self_drive):
// where the app's own way has it at a moment (packages/ui/src/head_path.pion: head_way_at), the same float to the bit
// on every host, so a frame the host draws alone is the frame the app would have drawn.
//
// To the bit means the same operations on the same doubles in the same order, rounded the same: exp, sin and cos are
// the app's own (AFK-surf/pion-packages dmath, FreeBSD msun's), never the platform's libm (Apple's, bionic, glibc and the
// MSVC CRT each round some differently); sqrt, floor, ceil and round are IEEE-exact everywhere; and no multiply-add is
// fused (FP_CONTRACT off here, and -ffp-contract=off where a compiler takes no pragma for it: GCC).
//
// Included by groups.h; checked against the app's numbers in packages/damage/parity (arm64 and x86_64).
#ifndef MB_HEAD_WAY_H
#define MB_HEAD_WAY_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#elif defined(__GNUC__)
#pragma GCC push_options
#pragma GCC optimize("fp-contract=off")
#elif defined(_MSC_VER)
#pragma fp_contract(off)
#endif

// How many numbers a header's path is said by (ui::head_way_numbers).
#define MB_WAY_NUMBERS 20

static inline uint32_t mb_dm_hi(double x) {
  uint64_t b;
  memcpy(&b, &x, sizeof b);
  return (uint32_t)(b >> 32);
}

static inline uint32_t mb_dm_lo(double x) {
  uint64_t b;
  memcpy(&b, &x, sizeof b);
  return (uint32_t)b;
}

static inline double mb_dm_from(uint64_t b) {
  double x;
  memcpy(&x, &b, sizeof x);
  return x;
}

static inline double mb_dm_set_hi(double d, uint32_t v) {
  uint64_t b;
  memcpy(&b, &d, sizeof b);
  b = (b & 0x00000000FFFFFFFFull) | ((uint64_t)v << 32);
  return mb_dm_from(b);
}

static inline double mb_dm_set_lo(double d, uint32_t v) {
  uint64_t b;
  memcpy(&b, &d, sizeof b);
  b = (b & 0xFFFFFFFF00000000ull) | (uint64_t)v;
  return mb_dm_from(b);
}

// dmath's exp (FreeBSD e_exp.c).
static inline double mb_dm_exp(double ori_x) {
  double x = ori_x;
  const double one = 1.0;
  const double o_threshold = 7.09782712893383973096e+02;
  const double u_threshold = -7.45133219101941108420e+02;
  const double ln2_hi = 6.93147180369123816490e-01;
  const double ln2_lo = 1.90821492927058770002e-10;
  const double invln2 = 1.44269504088896338700e+00;
  const double p1 = 1.66666666666666019037e-01;
  const double p2 = -2.77777777770155933842e-03;
  const double p3 = 6.61375632143793436117e-05;
  const double p4 = -1.65339022054652515390e-06;
  const double p5 = 4.13813679705723846039e-08;
  const double e = 2.718281828459045;
  const double huge = 1.0e+300;
  const double twom1000 = 9.33263618503218878990e-302;
  const double two1023 = 8.988465674311579539e307;
  double hi = 0.0, lo = 0.0;
  int32_t k = 0;
  uint64_t ori_bits;
  memcpy(&ori_bits, &ori_x, sizeof ori_bits);
  uint32_t hx = (uint32_t)(ori_bits >> 32);
  int32_t xsb = (int32_t)((hx >> 31) & 1);
  hx = hx & 0x7FFFFFFF;
  if (hx >= 0x40862E42) {
    if (hx >= 0x7FF00000) {
      uint32_t lx = (uint32_t)ori_bits;
      if (((hx & 0xFFFFF) | lx) != 0) return ori_x + ori_x;
      return xsb == 0 ? ori_x : 0.0;
    }
    if (ori_x > o_threshold) return huge * huge;
    if (ori_x < u_threshold) return twom1000 * twom1000;
  }
  if (hx > 0x3FD62E42) {
    if (hx < 0x3FF0A2B2) {
      if (ori_x == 1.0) return e;
      hi = xsb == 0 ? ori_x - ln2_hi : ori_x + ln2_hi;
      lo = xsb == 0 ? ln2_lo : -ln2_lo;
      k = 1 - xsb - xsb;
    } else {
      k = (int32_t)(invln2 * ori_x + (xsb == 0 ? 0.5 : -0.5));
      double t = (double)k;
      hi = ori_x - t * ln2_hi;
      lo = t * ln2_lo;
    }
    x = hi - lo;
  } else if (hx < 0x3E300000) {
    if (huge + x > one) return one + x;
  } else {
    k = 0;
  }
  double t = x * x;
  double twopk;
  if (k >= -1021) {
    twopk = mb_dm_from((uint64_t)(uint32_t)(0x3FF00000 + (int32_t)((uint32_t)k << 20)) << 32);
  } else {
    twopk = mb_dm_from((0x3FF00000ull + (uint64_t)((uint32_t)(k + 1000) << 20)) << 32);
  }
  double c = x - t * (p1 + t * (p2 + t * (p3 + t * (p4 + t * p5))));
  if (k == 0) return one - (x * c / (c - 2.0) - x);
  double y = one - (lo - x * c / (2.0 - c) - hi);
  if (k >= -1021) {
    if (k == 1024) return y * 2.0 * two1023;
    return y * twopk;
  }
  return y * twopk * twom1000;
}

// dmath's scalbn (FreeBSD s_scalbn.c).
static inline double mb_dm_scalbn(double x, int32_t n) {
  double y = x;
  if (n > 1023) {
    y *= mb_dm_from(9214364837600034816ull);
    n -= 1023;
    if (n > 1023) {
      y *= mb_dm_from(9214364837600034816ull);
      n -= 1023;
      if (n > 1023) n = 1023;
    }
  } else if (n < -1022) {
    y *= mb_dm_from(4503599627370496ull) * mb_dm_from(4845873199050653696ull);
    n += 1022 - 53;
    if (n < -1022) {
      y *= mb_dm_from(4503599627370496ull) * mb_dm_from(4845873199050653696ull);
      n += 1022 - 53;
      if (n < -1022) n = -1022;
    }
  }
  return y * mb_dm_from((uint64_t)(int64_t)(0x3ff + n) << 52);
}

static const int32_t mb_dm_two_over_pi[66] = {
    0xA2F983, 0x6E4E44, 0x1529FC, 0x2757D1, 0xF534DD, 0xC0DB62, 0x95993C, 0x439041, 0xFE5163, 0xABDEBB, 0xC561B7,
    0x246E3A, 0x424DD2, 0xE00649, 0x2EEA09, 0xD1921C, 0xFE1DEB, 0x1CB129, 0xA73EE8, 0x8235F5, 0x2EBB44, 0x84E99C,
    0x7026B4, 0x5F7E41, 0x3991D6, 0x398353, 0x39F49C, 0x845F8B, 0xBDF928, 0x3B1FF8, 0x97FFDE, 0x05980F, 0xEF2F11,
    0x8B5A0A, 0x6D1F6D, 0x367ECF, 0x27CB09, 0xB74F46, 0x3F669E, 0x5FEA2D, 0x7527BA, 0xC7EBE5, 0xF17B3D, 0x0739F7,
    0x8A5292, 0xEA6BFB, 0x5FB11F, 0x8D5D08, 0x560330, 0x46FC7B, 0x6BABF0, 0xCFBC20, 0x9AF436, 0x1DA9E3, 0x91615E,
    0xE61B08, 0x659985, 0x5F14A0, 0x68408D, 0xFFD880, 0x4D7327, 0x310606, 0x1556CA, 0x73A8C9, 0x60E27B, 0xC08C6B,
};

static const double mb_dm_pi_over_2[8] = {
    1.57079625129699707031e+00, 7.54978941586159635335e-08, 5.39030252995776476554e-15, 3.28200341580791294123e-22,
    1.27065575308067607349e-29, 1.22933308981111328932e-36, 2.73370053816464559624e-44, 2.16741683877804819444e-51,
};

static const int32_t mb_dm_npio2_hw[32] = {
    0x3FF921FB, 0x400921FB, 0x4012D97C, 0x401921FB, 0x401F6A7A, 0x4022D97C, 0x4025FDBB, 0x402921FB,
    0x402C463A, 0x402F6A7A, 0x4031475C, 0x4032D97C, 0x40346B9C, 0x4035FDBB, 0x40378FDB, 0x403921FB,
    0x403AB41B, 0x403C463A, 0x403DD85A, 0x403F6A7A, 0x40407E4C, 0x4041475C, 0x4042106C, 0x4042D97C,
    0x4043A28C, 0x40446B9C, 0x404534AC, 0x4045FDBB, 0x4046C6CB, 0x40478FDB, 0x404858EB, 0x404921FB,
};

#define MB_DM_PI_OVER_4 0.785398163397448309616
#define MB_DM_PIO2_1 1.5707963267341256e+00
#define MB_DM_PIO2_1T 6.0771005065061922e-11
#define MB_DM_PIO2_2 6.0771005063039660e-11
#define MB_DM_PIO2_2T 2.0222662487959506e-21
#define MB_DM_PIO2_3 2.0222662487111665e-21
#define MB_DM_PIO2_3T 8.4784276603688996e-32
#define MB_DM_INV_PIO2 6.3661977236758138e-01
#define MB_DM_TWO24 16777216.0

// dmath's __kernel_rem_pio2 (FreeBSD k_rem_pio2.c), for prec 2 (all sin and cos ask).
static inline int32_t mb_dm_kernel_rem_pio2(const double *x, double *y, int32_t e0, int32_t nx) {
  const int32_t jk = 4; // init_jk[2]
  const double two24 = 16777216.0;
  const double twon24 = 5.96046447753906250000e-08;
  int32_t jz, jx, jv, jp, carry, n, iq[20], i, j, k, m, q0, ih;
  double z, fw, f[20], fq[20], q[20];
  memset(iq, 0, sizeof iq);
  memset(f, 0, sizeof f);
  memset(fq, 0, sizeof fq);
  memset(q, 0, sizeof q);
  jp = jk;
  jx = nx - 1;
  jv = (e0 - 3) / 24;
  if (jv < 0) jv = 0;
  q0 = e0 - 24 * (jv + 1);
  j = jv - jx;
  m = jx + jk;
  for (i = 0; i <= m; i++, j++) f[i] = j < 0 ? 0.0 : (double)mb_dm_two_over_pi[j];
  for (i = 0; i <= jk; i++) {
    for (j = 0, fw = 0.0; j <= jx; j++) fw += x[j] * f[jx + i - j];
    q[i] = fw;
  }
  jz = jk;
  for (;;) {
    for (i = 0, j = jz, z = q[jz]; j > 0; i++, j--) {
      fw = floor(twon24 * z);
      iq[i] = (int32_t)(z - two24 * fw);
      z = q[j - 1] + fw;
    }
    z = mb_dm_scalbn(z, q0);
    z -= 8.0 * floor(z * 0.125);
    n = (int32_t)z;
    z -= (double)n;
    ih = 0;
    if (q0 > 0) {
      i = iq[jz - 1] >> (24 - q0);
      n += i;
      iq[jz - 1] -= i << (24 - q0);
      ih = iq[jz - 1] >> (23 - q0);
    } else if (q0 == 0) {
      ih = iq[jz - 1] >> 23;
    } else if (z >= 0.5) {
      ih = 2;
    }
    if (ih > 0) {
      n += 1;
      carry = 0;
      for (i = 0; i < jz; i++) {
        j = iq[i];
        if (carry == 0) {
          if (j != 0) {
            carry = 1;
            iq[i] = 0x1000000 - j;
          }
        } else {
          iq[i] = 0xffffff - j;
        }
      }
      if (q0 > 0) {
        if (q0 == 1) iq[jz - 1] &= 0x7fffff;
        else if (q0 == 2) iq[jz - 1] &= 0x3fffff;
      }
      if (ih == 2) {
        z = 1.0 - z;
        if (carry != 0) z -= mb_dm_scalbn(1.0, q0);
      }
    }
    if (z == 0.0) {
      j = 0;
      for (i = jz - 1; i >= jk; i--) j |= iq[i];
      if (j == 0) {
        for (k = 1; iq[jk - k] == 0; k++) {
        }
        for (i = jz + 1; i <= jz + k; i++) {
          f[jx + i] = (double)mb_dm_two_over_pi[jv + i];
          for (j = 0, fw = 0.0; j <= jx; j++) fw += x[j] * f[jx + i - j];
          q[i] = fw;
        }
        jz += k;
        continue;
      }
    }
    break;
  }
  if (z == 0.0) {
    jz -= 1;
    q0 -= 24;
    while (iq[jz] == 0) {
      jz--;
      q0 -= 24;
    }
  } else {
    z = mb_dm_scalbn(z, -q0);
    if (z >= two24) {
      fw = floor(twon24 * z);
      iq[jz] = (int32_t)(z - two24 * fw);
      jz += 1;
      q0 += 24;
      iq[jz] = (int32_t)fw;
    } else {
      iq[jz] = (int32_t)z;
    }
  }
  fw = mb_dm_scalbn(1.0, q0);
  for (i = jz; i >= 0; i--) {
    q[i] = fw * (double)iq[i];
    fw *= twon24;
  }
  for (i = jz; i >= 0; i--) {
    for (fw = 0.0, k = 0; k <= jp && k <= jz - i; k++) fw += mb_dm_pi_over_2[k] * q[i + k];
    fq[jz - i] = fw;
  }
  fw = 0.0;
  for (i = jz; i >= 0; i--) fw += fq[i];
  y[0] = ih == 0 ? fw : -fw;
  fw = fq[0] - fw;
  for (i = 1; i <= jz; i++) fw += fq[i];
  y[1] = ih == 0 ? fw : -fw;
  return n & 7;
}

// dmath's rem_pio2 (FreeBSD e_rem_pio2.c).
static inline int32_t mb_dm_rem_pio2(double x, double *y) {
  int32_t hx = (int32_t)mb_dm_hi(x);
  int32_t ix = hx & 0x7fffffff;
  double z = 0.0;
  if (ix <= 0x3fe921fb) {
    y[0] = x;
    y[1] = 0.0;
    return 0;
  }
  if (ix < 0x4002d97c) {
    if (hx > 0) {
      z = x - MB_DM_PIO2_1;
      if (ix != 0x3ff921fb) {
        y[0] = z - MB_DM_PIO2_1T;
        y[1] = z - y[0] - MB_DM_PIO2_1T;
      } else {
        z = z - MB_DM_PIO2_2;
        y[0] = z - MB_DM_PIO2_2T;
        y[1] = z - y[0] - MB_DM_PIO2_2T;
      }
      return 1;
    } else {
      z = x + MB_DM_PIO2_1;
      if (ix != 0x3ff921fb) {
        y[0] = z + MB_DM_PIO2_1T;
        y[1] = z - y[0] + MB_DM_PIO2_1T;
      } else {
        double z2 = z + MB_DM_PIO2_2;
        y[0] = z2 + MB_DM_PIO2_2T;
        y[1] = z2 - y[0] + MB_DM_PIO2_2T;
      }
      return -1;
    }
  }
  if (ix <= 0x413921fb) {
    double t = fabs(x);
    int32_t n = (int32_t)(t * MB_DM_INV_PIO2 + 0.5);
    double fn = (double)n;
    double r = t - fn * MB_DM_PIO2_1;
    double w = fn * MB_DM_PIO2_1T;
    if (n < 32 && ix != mb_dm_npio2_hw[n - 1]) {
      y[0] = r - w;
    } else {
      int32_t j = ix >> 20;
      y[0] = r - w;
      int32_t i = j - ((int32_t)(mb_dm_hi(y[0]) >> 20) & 0x7ff);
      if (i > 16) {
        double t2 = r;
        w = fn * MB_DM_PIO2_2;
        r = t2 - w;
        w = fn * MB_DM_PIO2_2T - (t2 - r - w);
        y[0] = r - w;
        i = j - ((int32_t)(mb_dm_hi(y[0]) >> 20) & 0x7ff);
        if (i > 49) {
          double t3 = r;
          w = fn * MB_DM_PIO2_3;
          r = t3 - w;
          w = fn * MB_DM_PIO2_3T - (t3 - r - w);
          y[0] = r - w;
        }
      }
    }
    y[1] = r - y[0] - w;
    if (hx > 0) return n;
    y[0] = -y[0];
    y[1] = -y[1];
    return -n;
  }
  if (ix >= 0x7ff00000) {
    y[0] = x - x;
    y[1] = y[0];
    return 0;
  }
  z = mb_dm_set_lo(z, mb_dm_lo(x));
  int32_t e0 = (ix >> 20) - 1046;
  z = mb_dm_set_hi(z, (uint32_t)ix - ((uint32_t)e0 << 20));
  double tx[3];
  for (int i = 0; i < 2; i++) {
    tx[i] = (double)(int32_t)z;
    z = (z - tx[i]) * MB_DM_TWO24;
  }
  tx[2] = z;
  int32_t nx = 3;
  while (tx[nx - 1] == 0.0) nx--;
  int32_t n = mb_dm_kernel_rem_pio2(tx, y, e0, nx);
  if (hx > 0) return n;
  y[0] = -y[0];
  y[1] = -y[1];
  return -n;
}

static inline double mb_dm_kernel_sin(double x, double y, int iy) {
  const double s1 = -1.66666666666666324348e-01;
  const double s2 = 8.33333333332248946124e-03;
  const double s3 = -1.98412698298579493134e-04;
  const double s4 = 2.75573137070700676789e-06;
  const double s5 = -2.50507602534068634195e-08;
  const double s6 = 1.58969099521155010221e-10;
  uint32_t ix = mb_dm_hi(x) & 0x7fffffff;
  if (ix < 0x3e400000) {
    if ((int32_t)x == 0) return x;
  }
  double z = x * x;
  double v = z * x;
  double r = s2 + z * (s3 + z * (s4 + z * (s5 + z * s6)));
  if (iy == 0) return x + v * (s1 + z * r);
  return x - (z * (0.5 * y - v * r) - y - v * s1);
}

static inline double mb_dm_kernel_cos(double x, double y) {
  const double one = 1.0;
  const double c1 = 4.16666666666666019037e-02;
  const double c2 = -1.38888888888741095749e-03;
  const double c3 = 2.48015872894767294178e-05;
  const double c4 = -2.75573143513906633035e-07;
  const double c5 = 2.08757232129817482790e-09;
  const double c6 = -1.13596475577881948265e-11;
  uint32_t ix = mb_dm_hi(x) & 0x7fffffff;
  if (ix < 0x3e400000) {
    if ((int32_t)x == 0) return one;
  }
  double z = x * x;
  double r = z * (c1 + z * (c2 + z * (c3 + z * (c4 + z * (c5 + z * c6)))));
  if (ix < 0x3fd33333) return one - (0.5 * z - (z * r - x * y));
  double qx = ix > 0x3fe90000 ? 0.28125 : mb_dm_from((uint64_t)(ix - 0x00200000) << 32);
  double hz = 0.5 * z - qx;
  double a = one - qx;
  return a - (hz - (z * r - x * y));
}

static inline double mb_dm_sin(double x) {
  if (isinf(x) || isnan(x)) return mb_dm_from(0x7ff8000000000000ull);
  double y[2] = {0.0, 0.0};
  if (fabs(x) <= MB_DM_PI_OVER_4) return mb_dm_kernel_sin(x, 0.0, 0);
  int32_t n = mb_dm_rem_pio2(x, y);
  switch (n & 3) {
  case 0: return mb_dm_kernel_sin(y[0], y[1], 1);
  case 1: return mb_dm_kernel_cos(y[0], y[1]);
  case 2: return -mb_dm_kernel_sin(y[0], y[1], 1);
  default: return -mb_dm_kernel_cos(y[0], y[1]);
  }
}

static inline double mb_dm_cos(double x) {
  if (isinf(x) || isnan(x)) return mb_dm_from(0x7ff8000000000000ull);
  double y[2] = {0.0, 0.0};
  if (fabs(x) <= MB_DM_PI_OVER_4) return mb_dm_kernel_cos(x, 0.0);
  int32_t n = mb_dm_rem_pio2(x, y);
  switch (n & 3) {
  case 0: return mb_dm_kernel_cos(y[0], y[1]);
  case 1: return -mb_dm_kernel_sin(y[0], y[1], 1);
  case 2: return -mb_dm_kernel_cos(y[0], y[1]);
  default: return mb_dm_kernel_sin(y[0], y[1], 1);
  }
}

// The time gone as a motion reads it (flex::time_gone(t, 0), ui::gone_ms): on a 1e-6 ms grid, ties away from zero
// (Pion's Double::round is C99 round).
static inline double mb_way_gone(double t) { return round((t - 0.0) / 1.0e-6) * 1.0e-6; }

// A cubic bezier's y at x = t (ui/motion.pion's bezier_at).
static inline double mb_way_bezier(double x1, double y1, double x2, double y2, double t) {
  if (t <= 0.0) return 0.0;
  if (t >= 1.0) return 1.0;
  double cx = 3.0 * x1;
  double bx = 3.0 * (x2 - x1) - cx;
  double ax = 1.0 - cx - bx;
  double cy = 3.0 * y1;
  double by = 3.0 * (y2 - y1) - cy;
  double ay = 1.0 - cy - by;
#define MB_WAY_X_AT(s) (((ax * (s) + bx) * (s) + cx) * (s))
  double s = t;
  int found = 0;
  for (int i = 0; i < 8; i++) {
    double e = MB_WAY_X_AT(s) - t;
    double d = (3.0 * ax * s + 2.0 * bx) * s + cx;
    if (e == 0.0 || (fabs(e) < 1.0e-7 && fabs(e) <= 2.5e-7 * fabs(d))) {
      found = 1;
      break;
    }
    if (fabs(d) < 1.0e-6) break;
    s = s - e / d;
  }
  if (!found || s < 0.0 || s > 1.0) {
    double lo = 0.0, hi = 1.0;
    s = t;
    for (int i = 0; i < 60; i++) {
      double x = MB_WAY_X_AT(s);
      if (x == t || hi - lo <= 1.0e-12) break;
      if (x < t) lo = s;
      else hi = s;
      s = (lo + hi) / 2.0;
    }
  }
#undef MB_WAY_X_AT
  return ((ay * s + by) * s + cy) * s;
}

// The curve numbered `n` at `t` (ui::Ease::at by ui::ease_of_number: 0 Move, 1 Out, 2 Leave, 3 InOut, 5 Flight, else
// Linear).
static inline double mb_way_ease(int32_t n, double t) {
  switch (n) {
  case 0: {
    if (t <= 0.0) return 0.0;
    if (t >= 1.0) return 1.0;
    // (flex's move_k and move_end)
    const double move_k = 7.4;
    double move_end = 1.0 - (1.0 + move_k) * mb_dm_exp(-move_k);
    double x = move_k * t;
    return (1.0 - (1.0 + x) * mb_dm_exp(-x)) / move_end;
  }
  case 1: return mb_way_bezier(0.2, 0.7, 0.2, 1.0, t);
  case 2: return mb_way_bezier(0.4, 0.0, 1.0, 1.0, t);
  case 3: return mb_way_bezier(0.42, 0.0, 0.58, 1.0, t);
  case 5: return mb_way_bezier(0.6, 0.0, 0.2, 1.0, t);
  default: return t < 0.0 ? 0.0 : t > 1.0 ? 1.0 : t;
  }
}

// A curve of its own points at `t` (ui/motion.pion's custom_bezier_at): x1 and x2 kept in 0 to 1, the straight line where
// the points lie on it, are no numbers as they were said or come to more than 1e9 together.
static inline double mb_way_custom_bezier(double x1, double y1, double x2, double y2, double t) {
  int sound = fabs(x1) + fabs(y1) + fabs(x2) + fabs(y2) <= 1.0e9;
  x1 = x1 < 0.0 ? 0.0 : x1 > 1.0 ? 1.0 : x1;
  x2 = x2 < 0.0 ? 0.0 : x2 > 1.0 ? 1.0 : x2;
  if (sound && !(x1 == y1 && x2 == y2)) return mb_way_bezier(x1, y1, x2, y2, t);
  return t < 0.0 ? 0.0 : t > 1.0 ? 1.0 : t;
}

// An over-damped spring's slow way less its fast one, over the gap between their rates (ui::spring_gap).
static inline double mb_way_spring_gap(double ea, double eb, double gap, double t) {
  double z = gap * t;
  if (z < 0.125) {
    double k = 1.0 - z / 11.0;
    for (int i = 0; i < 9; i++) k = 1.0 - z / (double)(10 - i) * k;
    return eb * t * k;
  }
  return (eb - ea) / gap;
}

// A spring's displacement `t` s after it was let go `d` from its rest with velocity `v` (ui::head_spring_pos_at).
static inline double mb_way_spring(double ratio, double stiffness, double d, double v, double t) {
  double w = sqrt(stiffness);
  double r = -ratio * w;
  // (no spring: at its rest, ui::spring_sound)
  if (!(stiffness > 0.0 && stiffness < 1.0e150 && ratio >= 0.0 && ratio < 1.0e150)) return 0.0;
  if (t == 0.0) return d;
  if (ratio > 1.0) {
    double s = w * sqrt((ratio - 1.0) * (ratio + 1.0));
    double gm = r - s;
    double gp = stiffness / gm;
    double ea = mb_dm_exp(gm * t);
    double eb = mb_dm_exp(gp * t);
    // (at its rest, whatever it is times: never infinity times 0)
    if (eb == 0.0) return 0.0;
    return d * ea + (v - gm * d) * mb_way_spring_gap(ea, eb, s + s, t);
  } else if (ratio == 1.0) {
    double e = mb_dm_exp(-w * t);
    if (e == 0.0) return 0.0;
    return (d + (v + w * d) * t) * e;
  }
  double wd = w * sqrt(1.0 - ratio * ratio);
  double sn = 1.0 / wd * (-r * d + v);
  double wdt = wd * t;
  double e = mb_dm_exp(r * t);
  if (e == 0.0) return 0.0;
  return e * (d * mb_dm_cos(wdt) + sn * mb_dm_sin(wdt));
}

// The numbers' path (ui::head_way_numbers: [0] slot, [1] base, [2] scale, [3] kind 0 spring / 1 tween / 2 tween
// on a curve of its own, [4] [5] its two, [6] delay, [7] from, [8] to, [9] speed, [10] start, [11] length, [12] lo,
// [13] hi, [14] a, [15] b, [16]-[19] that curve's points x1 y1 x2 y2) `ms` after it set out (ui's head_path_pos_at).
static inline double mb_way_pos_at(const double *n, double ms) {
  double t = mb_way_gone(ms);
  if (t >= mb_way_gone(n[11])) return n[8];
  if (t < n[6]) return n[7];
  if (n[3] == 0.0) return n[8] + mb_way_spring(n[4], n[5], n[7] - n[8], n[9], (t - n[6]) / 1000.0);
  double len = n[4];
  double q = t - n[6];
  q = q < 0.0 ? 0.0 : q > len ? len : q;
  double f = len <= 0.0 ? 1.0 : q / len;
  return n[7] + (n[8] - n[7]) * (n[3] == 2.0 ? mb_way_custom_bezier(n[16], n[17], n[18], n[19], f)
                                             : mb_way_ease((int32_t)n[5], f));
}

// What the path says at `t` (ms, the app's clock): kept in lo to hi, times a, b more (ui::head_path_at).
static inline double mb_way_path_at(const double *n, double t) {
  double w;
  double dur = n[11], start = n[10];
  if (dur <= 0.0) w = n[8];
  else if (t >= start + ceil(dur)) w = mb_way_pos_at(n, ceil(dur));
  else if (t <= start) w = n[7];
  else w = mb_way_pos_at(n, t - start);
  w = w < n[12] ? n[12] : w > n[13] ? n[13] : w;
  return n[14] * w + n[15];
}

// The header's number its path moves, at `t`, as the app writes it (ui::head_way_at): base + scale * path, a float.
static inline float mb_way_at(const double *n, double t) { return (float)(n[1] + n[2] * mb_way_path_at(n, t)); }

// When the path is at its end (view::HeadPath::end).
static inline double mb_way_end(const double *n) { return n[10] + ceil(n[11]); }

#if defined(__clang__)
#pragma STDC FP_CONTRACT DEFAULT
#elif defined(__GNUC__)
#pragma GCC pop_options
#elif defined(_MSC_VER)
#pragma fp_contract(on)
#endif

#endif
