// CPU clipping for retained group viewports, matching paint/clip_depth.pion.
// Distances only select a clip. The copied instance values remain float32.
#ifndef MB_GROUP_CLIP_H
#define MB_GROUP_CLIP_H

#include <math.h>

static inline double mb_gc_det_pow(double x, double e) {
  if (x <= 0.0) {
    return 0.0;
  }
  if (x == 1.0 || e == 0.0) {
    return 1.0;
  }
  if (e == 1.0) {
    return x;
  }
  if (e == 0.5) {
    return sqrt(x);
  }
  if (e == 2.0) {
    return x * x;
  }
  double m = x;
  int k = 0;
  while (m >= 1.4142135623730951) {
    m = m * 0.5;
    k = k + 1;
  }
  while (m < 0.7071067811865476) {
    m = m * 2.0;
    k = k - 1;
  }
  double z = (m - 1.0) / (m + 1.0);
  double z2 = z * z;
  double term = z;
  double sum = 0.0;
  int j = 1;
  while (j < 40) {
    double dt = term / (double)j;
    sum = sum + dt;
    if (fabs(dt) < 1.0e-17) {
      break;
    }
    term = term * z2;
    j = j + 2;
  }
  double y = e * (2.0 * sum + (double)k * 0.6931471805599453);
  double w = floor(y / 0.6931471805599453 + 0.5);
  double r = y - w * 0.6931471805599453;
  double ex = 1.0;
  double t = 1.0;
  for (int i = 1; i < 24; i++) {
    t = t * r / (double)i;
    ex = ex + t;
    if (fabs(t) < 1.0e-17) {
      break;
    }
  }
  int wi = (int)w;
  while (wi > 0) {
    ex = ex * 2.0;
    wi = wi - 1;
  }
  while (wi < 0) {
    ex = ex * 0.5;
    wi = wi + 1;
  }
  return ex;
}

static inline double mb_gc_smoothness(double radius, double room) {
  if (radius <= 0.0) {
    return 0.0;
  } else {
    return fmin(fmax((room - radius) / (0.25 * radius), 0.0), 1.0);
  }
}

static inline double mb_gc_capsule_room(double ha, double rr) { return fmin((ha - rr) / (0.4 * rr), 1.0); }

static inline double mb_gc_capsule_ease(double u, double k) {
  double u0 = 1.0 - 0.675 * k;
  double u1 = 1.0 + 0.4 * k;
  if (k <= 0.0 || u <= u0 || u >= u1) {
    return 0.0;
  }
  double h = u1 - u0;
  double t = (u - u0) / h;
  double t2 = t * t;
  double t3 = t2 * t;
  double t4 = t3 * t;
  double m = 1.0 - t;
  double m2 = m * m;
  double s = sqrt(u0 * (2.0 - u0));
  double v = 1.0 - u0;
  double s3 = s * s * s;
  double c0 = 1.0 - s;
  double c1 = -v / s * h;
  double c2 = h * h / s3;
  double c3 = -3.0 * v * h * h * h / (s3 * s * s);
  double w0 = 1.0 - t4 * (35.0 - 84.0 * t + 70.0 * t2 - 20.0 * t3);
  double w1 = t - t4 * (20.0 - 45.0 * t + 36.0 * t2 - 10.0 * t3);
  double w2 = (t2 - t4 * (10.0 - 20.0 * t + 15.0 * t2 - 4.0 * t3)) / 2.0;
  double w3 = (t3 - t4 * (4.0 - 6.0 * t + 4.0 * t2 - t3)) / 6.0;
  double eased = c0 * w0 + c1 * w1 + c2 * w2 + c3 * w3 + k * k * sqrt(k) * t4 * m2 * m2;
  double round = (u < 1.0 ? 1.0 - sqrt(u * (2.0 - u)) : 0.0);
  return eased - round;
}

static inline double mb_gc_capsule_tail(double along, double across, double ha, double hc, double rr) {
  double k = mb_gc_capsule_room(ha, rr);
  double tight = 1.0 - mb_gc_smoothness(rr, hc);
  if (k <= 0.0 || tight <= 0.0) {
    return 0.0;
  }
  double e = mb_gc_capsule_ease((ha - along) / rr, k);
  if (e == 0.0) {
    return 0.0;
  }
  double qa = along - ha + rr;
  double qc = across - hc + rr;
  double ma = fmax(qa, 0.0);
  double mc = fmax(qc, 0.0);
  double l = sqrt(ma * ma + mc * mc);
  double n = (l > 0.0 ? mc / l : (qc >= qa ? 1.0 : 0.0));
  return tight * e * rr * n;
}

static inline double mb_gc_smooth_a(double t) {
  return 1.0000098 + t * (-0.00106380035 +
                          t * (0.0390446602 +
                               t * (1.21491043 +
                                    t * (-1.49650831 +
                                         t * (1.90947795 + t * (-2.77580972 + t * (2.11536546 + t * -0.591224537)))))));
}

static inline double mb_gc_smooth_b(double t) {
  return 1.00001404 +
         t * (-0.00136262193 +
              t * (0.039570688 +
                   t * (0.648050719 +
                        t * (-0.725922772 +
                             t * (0.327888394 + t * (-0.914717465 + t * (1.13728689 + t * -0.403984265)))))));
}

static inline double mb_gc_corner_shape(double px, double py, double hx, double hy, double r, double s) {
  double rr = fmin(r * (1.0 + (1.25 - 1.0) * s), fmin(hx, hy));
  double qx = fabs(px) - hx + rr;
  double qy = fabs(py) - hy + rr;
  double mx = fmax(qx, 0.0);
  double my = fmax(qy, 0.0);
  double l = sqrt(mx * mx + my * my);
  if (s <= 0.0 || fmin(mx, my) <= 0.0) {
    return l + fmin(fmax(qx, qy), 0.0) - rr;
  }
  double hi = fmax(mx, my);
  double t = fmin(mx, my) / hi;
  if (s >= 1.0) {
    return hi * mb_gc_smooth_a(t) - rr * mb_gc_smooth_b(t);
  }
  double n = 2.0 + (2.8284271247461903 - 2.0) * s;
  double tn1 = mb_gc_det_pow(t, n - 1.0);
  double tn = tn1 * t;
  double u = mb_gc_det_pow(1.0 + tn, 1.0 / n);
  return (hi * u - rr) * (1.0 + tn) / (u * sqrt(1.0 + tn1 * tn1));
}

static inline double mb_gc_sd_corner(double px, double py, double hx, double hy, double r, double s) {
  double d = mb_gc_corner_shape(px, py, hx, hy, r, s);
  double rr = fmin(r * (1.0 + (1.25 - 1.0) * s), fmin(hx, hy));
  if (s >= 1.0 || rr <= 0.0) {
    return d;
  }
  return d + (1.0 - s) * (mb_gc_capsule_tail(fabs(px), fabs(py), hx, hy, rr) +
                          mb_gc_capsule_tail(fabs(py), fabs(px), hy, hx, rr));
}

static inline double mb_gc_corner(const float *box, const float *r, int j, double x, double y) {
  int left = (j == 0 || j == 3), top = j < 2;
  double reach = r[j] * (1.0 + 0.25 * (double)r[j + 4]);
  double hx = fmax(((double)box[2] - box[0]) * 0.5, reach);
  double hy = fmax(((double)box[3] - box[1]) * 0.5, reach);
  double u = left ? x - box[0] : box[2] - x;
  double v = top ? y - box[1] : box[3] - y;
  return mb_gc_sd_corner(fmax(hx - u, 0), fmax(hy - v, 0), hx, hy, r[j], r[j + 4]);
}

static inline double mb_gc_depth(const float *box, const float *r, const float *child) {
  static const double ca[9] = {1.0,
                               0.9807852804032304,
                               0.9238795325112867,
                               0.8314696123025452,
                               0.7071067811865476,
                               0.5555702330196023,
                               0.38268343236508984,
                               0.19509032201612833,
                               6.123233995736766e-17};
  static const double sa[9] = {0.0,
                               0.19509032201612825,
                               0.3826834323650898,
                               0.5555702330196022,
                               0.7071067811865475,
                               0.8314696123025452,
                               0.9238795325112867,
                               0.9807852804032304,
                               1.0};
  static const double smooth_ca[9] = {1.0,
                                      0.9863745888687935,
                                      0.9455540909103733,
                                      0.8776529823854106,
                                      0.7826540273556802,
                                      0.6599380872701716,
                                      0.5070176700286196,
                                      0.31486244859445406,
                                      3.432924244521128e-12};
  static const double smooth_sa[9] = {0.0,
                                      0.31486244859445395,
                                      0.5070176700286196,
                                      0.6599380872701713,
                                      0.7826540273556802,
                                      0.8776529823854106,
                                      0.9455540909103733,
                                      0.9863745888687935,
                                      1.0};
  const float *inner = child + 16, *cr = child + 24;
  double best = -1e9;
  for (int j = 0; j < 4; ++j) {
    if (r[j] <= 0)
      continue;
    int left = (j == 0 || j == 3), top = j < 2;
    double reach = r[j] * (1.0 + 0.25 * (double)r[j + 4]);
    double x = box[left ? 0 : 2], y = box[top ? 1 : 3];
    double x0 = left ? x : x - reach, x1 = left ? x + reach : x;
    double y0 = top ? y : y - reach, y1 = top ? y + reach : y;
    if (inner[2] <= x0 || inner[0] >= x1 || inner[3] <= y0 || inner[1] >= y1)
      continue;
    for (int i = 0; i < 4; ++i) {
      int sl = (i == 0 || i == 3), st = i < 2;
      double cx = inner[sl ? 0 : 2], cy = inner[st ? 1 : 3];
      double sr = cr[i], si = cr[i + 4];
      if (sr > 0 && cx == x && cy == y && sr >= r[j])
        continue;
      double span = sr > 0 ? sr * (1.0 + 0.25 * si) : 0;
      if ((sl ? cx + span : cx) < x0 || (sl ? cx : cx - span) > x1 || (st ? cy + span : cy) < y0 ||
          (st ? cy : cy - span) > y1)
        continue;
      double exponent = 2.0 / (2.0 + 0.8284271247461903 * si);
      for (int q = 0; q <= (sr > 0 ? 8 : 0); ++q) {
        double px = cx, py = cy;
        if (sr > 0) {
          px += (sl ? 1 : -1) * (span - span * (si == 1.0 ? smooth_ca[q] : mb_gc_det_pow(ca[q], exponent)));
          py += (st ? 1 : -1) * (span - span * (si == 1.0 ? smooth_sa[q] : mb_gc_det_pow(sa[q], exponent)));
        }
        if (px < inner[0] || px > inner[2] || py < inner[1] || py > inner[3])
          continue;
        int inside = 1;
        for (int k = 0; k < 4; ++k) {
          if (cr[k] > 0 && mb_gc_corner(inner, cr, k, px, py) > 0.01) {
            inside = 0;
            break;
          }
        }
        if (inside)
          best = fmax(best, mb_gc_corner(box, r, j, px, py));
      }
    }
  }
  return best;
}
#endif
