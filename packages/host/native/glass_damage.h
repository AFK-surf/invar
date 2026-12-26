// Close dirty rectangles over captures that must read the target during this partial frame.
#ifndef MB_GLASS_DAMAGE_H
#define MB_GLASS_DAMAGE_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// A progressive blur's (kind 5, a[22] < -0.5) level j of k: its Gaussian's deviation, in whole-size pixels. sp^(j/k),
// but with three levels the middle one sits at the soft scroll edge's core, 3.25 of its 32 (at least 1.35 of lv1's, at
// most sp^(2/3)), so mode 4 reads that core as a level whole (the shaders' mb_prog_pyr, sig2)
static inline float mb_prog_level_px(float sp, int j, int k) {
  float s = sp > 1.0f ? sp : 1.0f;
  if (k == 3 && j == 2) {
    float s1 = powf(s, 1.0f / 3.0f);
    return fminf(powf(s, 2.0f / 3.0f), fmaxf(s1 * 1.35f, s * 0.1015625f));
  }
  return powf(s, (float)j / (float)k);
}

// Per-edge progressive blur capture reach past the box (points): under UIScrollEdgeEffect.soft (mode 4,
// w_halo = 0.60 * m(min(1, d / |fade|)), lv3 sigma = blur), wider fade spans damp the halo near the boundary so
// worst-case half-plane truncation stays <= the fade=0 baseline (3.48/255 at 2*blur) across all |fade| >= 0.
static inline double mb_prog_edge_reach(double blur, double fade_span) {
  double pm = 2.0 * blur - 0.55 * fabs(fade_span);
  return pm > 0.0 ? pm : 0.0;
}

// What a progressive blur's capture reaches past its box (points): up to 2 blurs past each edge it fades out at
// (a[53] top, a[55] foot, a[57] left, a[59] right), tightened by mb_prog_edge_reach(blur, fade_span) within its clip
// (16..19), so what lies beyond comes through its halo as on iOS without pulling in distant unrelated motion;
// an edge it does not fade at (a drawer's top, a split pane's side) reaches nothing
static inline void mb_prog_capture_reach(const float *a, double blur, double *x0, double *y0, double *x1, double *y1) {
  if (blur <= 0.0) return;
  if (a[53] != 0.0f) {
    double pm = mb_prog_edge_reach(blur, (double)a[53]);
    if (pm > 0.0) *y0 = fmin(*y0, fmax(*y0 - pm, (double)a[17]));
  }
  if (a[55] != 0.0f) {
    double pm = mb_prog_edge_reach(blur, (double)a[55]);
    if (pm > 0.0) *y1 = fmax(*y1, fmin(*y1 + pm, (double)a[19]));
  }
  if (a[57] != 0.0f) {
    double pm = mb_prog_edge_reach(blur, (double)a[57]);
    if (pm > 0.0) *x0 = fmin(*x0, fmax(*x0 - pm, (double)a[16]));
  }
  if (a[59] != 0.0f) {
    double pm = mb_prog_edge_reach(blur, (double)a[59]);
    if (pm > 0.0) *x1 = fmax(*x1, fmin(*x1 + pm, (double)a[18]));
  }
}

// Dirty parts use x, y, width, height in points.
static inline void mb_rect_bbox(const double a[4], const double b[4], double box[4]) {
  for (int axis = 0; axis < 2; axis++) {
    double lo = fmin(a[axis], b[axis]);
    double hi = fmax(a[axis] + a[axis + 2], b[axis] + b[axis + 2]);
    box[axis] = lo;
    box[axis + 2] = hi - lo;
  }
}

static inline double mb_rect_merge_waste(const double a[4], const double b[4]) {
  double box[4];
  mb_rect_bbox(a, b, box);
  double w = fmin(a[0] + a[2], b[0] + b[2]) - fmax(a[0], b[0]);
  double h = fmin(a[1] + a[3], b[1] + b[3]) - fmax(a[1], b[1]);
  return box[2] * box[3] - a[2] * a[3] - b[2] * b[3] + fmax(0.0, w) * fmax(0.0, h);
}

static inline void mb_dirty_part_add(double parts[][4], int *n, int cap,
                                     double x, double y, double w, double h) {
  if (cap <= 0 || !isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) ||
      !(w > 0.0 && h > 0.0)) return;
  double x1 = x + w, y1 = y + h;
  if (!isfinite(x1) || !isfinite(y1)) return;
  for (int i = 0; i < *n; i++) {
    const double *d = parts[i];
    if (d[0] <= x && d[1] <= y && d[0] + d[2] >= x1 && d[1] + d[3] >= y1) return;
  }
  int kept = 0;
  for (int i = 0; i < *n; i++) {
    const double *d = parts[i];
    if (x <= d[0] && y <= d[1] && x1 >= d[0] + d[2] && y1 >= d[1] + d[3]) continue;
    if (kept != i) memcpy(parts[kept], d, sizeof(parts[i]));
    kept++;
  }
  const double inc[4] = {x, y, w, h};
  if (kept < cap) {
    memcpy(parts[kept], inc, sizeof(inc));
    *n = kept + 1;
    return;
  }

  // Count the incoming rectangle as the last candidate. Merging two existing
  // parts can cost less than stretching any one of them to reach it.
  int best_a = 0, best_b = cap;
  double best_waste = INFINITY, best_area = INFINITY;
  for (int i = 0; i < cap; i++) {
    for (int j = i + 1; j <= cap; j++) {
      const double *b = j == cap ? inc : parts[j];
      double waste = mb_rect_merge_waste(parts[i], b);
      if (waste > best_waste) continue;
      double box[4];
      mb_rect_bbox(parts[i], b, box);
      double area = box[2] * box[3];
      if (waste < best_waste || area < best_area) {
        best_a = i; best_b = j;
        best_waste = waste; best_area = area;
      }
    }
  }
  const double *b = best_b == cap ? inc : parts[best_b];
  double *a = parts[best_a];
  double box[4];
  mb_rect_bbox(a, b, box);
  // Preserve the far edge when converting the bounds back to extents rounds down.
  for (int axis = 0; axis < 2; axis++) {
    if (box[axis] + box[axis + 2] < fmax(a[axis] + a[axis + 2], b[axis] + b[axis + 2]))
      box[axis + 2] = nextafter(box[axis + 2], INFINITY);
  }
  memcpy(a, box, sizeof(box));
  if (best_b < cap) memcpy(parts[best_b], inc, sizeof(inc));
  // The merged box can also cover a third rectangle that crossed the pair.
  kept = 0;
  for (int i = 0; i < cap; i++) {
    const double *d = parts[i];
    if (i != best_a && box[0] <= d[0] && box[1] <= d[1] &&
        box[0] + box[2] >= d[0] + d[2] && box[1] + box[3] >= d[1] + d[3]) continue;
    if (kept != i) memcpy(parts[kept], d, sizeof(parts[i]));
    kept++;
  }
  *n = kept;
}
#endif // MB_GLASS_DAMAGE_H

// The frame mailbox can include the rectangle helpers before a renderer defines its stride.
#if defined(MB_INST) && !defined(MB_GLASS_DAMAGE_INST_H)
#define MB_GLASS_DAMAGE_INST_H

// Bare adaptive text (kind 7, slot 23 below 0) samples one box for the whole text it is of: its centre in slots
// 21-22, half its width and height packed in slot 23 as -(hw * 4096 + hh) (packages/ui glass.pion bare_text_ink).
static inline void mb_bare_text_box(const float *a, double *cx, double *cy, double *hx, double *hy) {
  double v = -(double)a[23];
  double w = floor(v / 4096.0);
  *cx = a[21]; *cy = a[22];
  *hx = fmax(w, 1.0); *hy = fmax(v - w * 4096.0, 1.0);
}

static inline void mb_bare_text_boxf(const float *a, float *cx, float *cy, float *hx, float *hy) {
  double x, y, w, h;
  mb_bare_text_box(a, &x, &y, &w, &h);
  *cx = (float)x; *cy = (float)y; *hx = (float)w; *hy = (float)h;
}

typedef struct {
  float id;
  double x0, y0, x1, y1, blur, refract, rim;
  int32_t start, end;
  int can_probe, cached;
} MBGlassDamage;

// Only frosted (kind 5) and liquid (kind 6) glass carry capture IDs in slot 20; kind 11 stores gradient offsets and
// kind 2 stores popover arrow codes there, which may also be negative.
static inline int mb_is_glass_capture(int kind, float id) {
  return (kind == 5 || kind == 6) && id < 0.0f;
}

static inline int mb_inst_tid(int kind, float raw) {
  if (kind == 5 || kind == 6) return raw < 0.0f ? (int)raw : 0;
  if (kind == 4 || kind == 9 || kind == 17) return raw > 0.0f ? (int)raw : 0;
  return 0;
}

// A lens or a layer boundary ends explicit sharing, including in a partial pass
// where that subtree is culled. Ordinary image draws keep the glass sampler.
static inline int mb_glass_binding_boundary(int kind) {
  return kind == 8 || kind == 14 || kind == 15;
}

// Which copy each glass under a capture is drawn with, for a kept blur to be shown again only over the same: glass draws
// with the copy taken for its capture's glass before it, till another capture's or a boundary (`bound` 0 then) comes
// between, and with one taken anew after that, so the same instances look otherwise with other glass between them.
// `said`: of each glass taken into what is under the capture, in order, how many of the instances taken came after its
// copy was (0: its own).
typedef struct {
  float bound;
  int32_t at;
  uint64_t said;
} MBGlassCopies;
// Reset the bound glass copy at a binding boundary (k == 8/14/15) or a host backdrop stream.
static inline void mb_glass_copy_reset(MBGlassCopies *c) {
  c->bound = 0.0f;
}
// At any non-boundary instance (taken or not), `n` instances taken before it.
static inline void mb_glass_copy_met(MBGlassCopies *c, float id, int32_t n) {
  if (id < 0.0f && c->bound != id) c->bound = id, c->at = n;
}
// Unconditional per-instance transition before `if (!hit) continue;`: resets on binding boundaries
// and tracks new copy intervals on glass instances without relying on `i > 0 && tid != prev`.
static inline void mb_glass_copy_step(MBGlassCopies *c, int kind, float id, int32_t n) {
  if (mb_glass_binding_boundary(kind)) mb_glass_copy_reset(c);
  else if (mb_is_glass_capture(kind, id)) mb_glass_copy_met(c, id, n);
}
// At each instance taken.
static inline void mb_glass_copy_taken(MBGlassCopies *c, float id, int32_t n) {
  if (!(id < 0.0f)) return;
  mb_glass_copy_met(c, id, n);
  c->said = c->said * 1099511628211ull + (uint64_t)(n - c->at) + 1;
}
static inline void mb_glass_copy_taken_kind(MBGlassCopies *c, int kind, float id, int32_t n) {
  if (!mb_is_glass_capture(kind, id)) return;
  mb_glass_copy_taken(c, id, n);
}

// With bounds, measure the actual grab in points. Without bounds, reserve an exact cache hit through the last part.
typedef int (*MBGlassDamageProbe)(const float *, int32_t, int32_t, int32_t, int32_t, const double *, double *);

typedef struct {
  uint32_t mask;
  int32_t start[32];
} MBGlassDamagePins;

static inline int mb_damage_pin(MBGlassDamagePins *pins, int32_t start, int slot, int limit) {
  if (slot < 0 || slot >= 32) return 0;
  uint32_t bit = (uint32_t)1 << slot;
  if (pins->mask & bit) return pins->start[slot] == start;
  int used = 0;
  for (uint32_t v = pins->mask; v; v &= v - 1) used++;
  if (used >= limit) return 0;
  pins->mask |= bit;
  pins->start[slot] = start;
  return 1;
}

static inline int mb_damage_slot(const MBGlassDamagePins *pins, int32_t start) {
  uint32_t mask = pins->mask;
  for (int i = 0; mask; i++, mask >>= 1) {
    if ((mask & 1u) && pins->start[i] == start) return i;
  }
  return -1;
}

static int mb_damage_uncached_groups(const float *f, int32_t count, MBGlassDamage *groups, double width,
                                     double height, double scale, const int *donor_of) {
  int ng = 0, cur_g = -1;
  for (int32_t i = 0; i < count; ) {
    const float *a = f + (size_t)i * MB_INST;
    int kind = (int)(a[5] + 0.5f);
    if (kind == 8) {
      int32_t child_n = (int32_t)(a[12] + 0.5f);
      if (child_n < 0) child_n = 0;
      if (i + 1 + child_n > count) child_n = count - i - 1;
      i += 1 + child_n;
      continue;
    }
    if (mb_is_glass_capture(kind, a[20])) {
      double x0 = kind == 6 ? a[0] : fmax(a[0], a[16]);
      double y0 = kind == 6 ? a[1] : fmax(a[1], a[17]);
      double x1 = kind == 6 ? a[0] + a[2] : fmin(a[0] + a[2], a[18]);
      double y1 = kind == 6 ? a[1] + a[3] : fmin(a[1] + a[3], a[19]);
      if (kind == 5 && a[21] == 0 && a[22] == 0 && a[23] < -0.5f && a[23] > -2.5f) {
        x0 = fmax(a[0] - 8, a[16]); y0 = fmax(a[1] - 8, a[17]);
        x1 = fmin(a[0] + a[2] + 8, a[18]); y1 = fmin(a[1] + a[3] + 8, a[19]);
      }
      if (kind != 6 && (x1 <= x0 || y1 <= y0)) {
        if (kind == 5) cur_g = -1;
        i++;
        continue;
      }
      // Contained (kind 5, a[7] < 0) and progressive (kind 5, a[22] < -0.5) glass capture only their own box
      // (grab_of uses margin = 0; a progressive one past its faded edges alone), so do not inflate them by 3*blur into
      // adjacent columns.
      int is_contained = (kind == 5 && a[7] < 0.0f);
      int is_progressive = (kind == 5 && a[22] < -0.5f);
      // (a progressive blur's capture reaches past the edges it fades at: mb_prog_capture_reach, as grab_of)
      if (is_progressive) mb_prog_capture_reach(a, fabs(a[7]), &x0, &y0, &x1, &y1);
      double blur = (is_contained || is_progressive || (kind == 6 && a[7] < 0.0f)) ? 0.0 : fabs(a[7]);
      if (kind == 6 && a[7] >= -0.001f && a[7] < 0.1f && a[11] > 0.01f && a[11] < 0.12f) blur = 1.2;
      double clear_scale = kind == 6 && fabs(a[7]) < 0.01 && a[11] > 0.005 && a[11] < 0.31 ? 2.2 : 1.0;
      double refract = kind == 6 ? fmax(0.0, a[21] * clear_scale * (1.0 + fabs(a[22]))) : 0.0;
      double rim = kind == 6 ? (a[23] < -0.5f ? 8.0 : fmax(a[23], 0.0)) : 0.0;
      int k = 0;
      while (k < ng && groups[k].id != a[20]) k++;
      if (k == ng) {
        MBGlassDamage g = {a[20], x0, y0, x1, y1, blur, refract, rim, 0, 0, 0, 0};
        groups[ng++] = g;
      } else {
        MBGlassDamage *g = &groups[k];
        g->x0 = fmin(g->x0, x0); g->y0 = fmin(g->y0, y0);
        g->x1 = fmax(g->x1, x1); g->y1 = fmax(g->y1, y1);
        g->blur = fmax(g->blur, blur); g->refract = fmax(g->refract, refract); g->rim = fmax(g->rim, rim);
      }
      if (kind == 5 || kind == 6) cur_g = k;
    } else if (cur_g >= 0 && (kind == 2 || kind == 7 || kind == 10 || kind == 11 || kind == 18) && a[23] < 0.0f &&
               (!donor_of || donor_of[i] == 0)) {
      double cx, cy, hx, hy;
      if (kind == 2 || kind == 7) {
        mb_bare_text_box(a, &cx, &cy, &hx, &hy);
      } else if (kind == 10) {
        cx = a[0] + a[2] * 0.5; cy = a[1] + a[3] * 0.5;
        hx = hy = fmax(-a[23] * 0.5, 1.0);
      } else {
        cx = a[0] + a[2] * 0.5 + a[6]; cy = a[1] + a[3] * 0.5 + a[7];
        hx = hy = fmax(-a[23] * 0.5, 1.0);
      }
      MBGlassDamage *g = &groups[cur_g];
      g->x0 = fmin(g->x0, cx - hx); g->y0 = fmin(g->y0, cy - hy);
      g->x1 = fmax(g->x1, cx + hx); g->y1 = fmax(g->y1, cy + hy);
    }
    i++;
  }
  for (int j = 0; j < ng; j++) {
    MBGlassDamage *g = &groups[j];
    // A merged group's first rim and blur can apply to its other shapes; bound all of them conservatively.
    double m = 3.0 * g->blur + g->refract + 2.0 * g->rim + 2.0 + 2.0 / (scale > 0.0 ? scale : 1.0);
    g->x0 = fmax(0.0, g->x0 - m); g->y0 = fmax(0.0, g->y0 - m);
    g->x1 = fmin(width, g->x1 + m); g->y1 = fmin(height, g->y1 + m);
  }
  return ng;
}

// Bounds in edge form. Keep crossing strips separate when their bounding
// box would spend more than half as much again on unmodified pixels.
static inline int mb_damage_mergeable(const double *a, const double *b) {
  if (a[0] >= b[2] || b[0] >= a[2] || a[1] >= b[3] || b[1] >= a[3]) return 0;
  double w = fmax(a[2], b[2]) - fmin(a[0], b[0]);
  double h = fmax(a[3], b[3]) - fmin(a[1], b[1]);
  return w * h <= 1.5 * ((a[2] - a[0]) * (a[3] - a[1]) + (b[2] - b[0]) * (b[3] - b[1]));
}

// Trim only ends already covered by a larger part, including any
// padding the capture added beyond the original bar.
static void mb_damage_trim_strips(double rects[][4], int n) {
  for (int i = 0; i < n; i++) {
    double *a = rects[i];
    for (int j = 0; j < n; j++) {
      const double *b = rects[j];
      // Trim the thinner part only, independently of their order.
      if ((a[2] - a[0]) * (a[3] - a[1]) >= (b[2] - b[0]) * (b[3] - b[1]) ||
          mb_damage_mergeable(a, b)) continue;
      for (int axis = 0; axis < 2; axis++) {
        int cross = 1 - axis;
        if (b[cross] > a[cross] || b[cross + 2] < a[cross + 2]) continue;
        if (b[axis] <= a[axis] && a[axis] < b[axis + 2] && b[axis + 2] < a[axis + 2])
          a[axis] = b[axis + 2];
        if (a[axis] < b[axis] && b[axis] < a[axis + 2] && a[axis + 2] <= b[axis + 2])
          a[axis + 2] = b[axis];
      }
    }
  }
}

// Rectangles are x, y, width, height in points. Updates *pn after clipping empty rectangles and merging overlapping
// dirty rectangles. Returns 0 on allocation failure so the caller can redraw the whole frame. Bounds conservatively
// contain grab_of's captures, with padding for host rounding.
// A fixed scratch buffer bounds the number of visible groups. Callers that cannot
// expand damage require all visible captures to be cached, even outside damage.
static int mb_glass_damage_plan_ex(const float *f, int32_t count, double rects[][4], int *pn,
                                double width, double height, double scale, const int *donor_of,
                                MBGlassDamageProbe probe, const double *key, int (*host_backdrop)(int, int),
                                MBGlassDamage *scratch, int capacity, int require_cached) {
  int n = pn ? *pn : 0;
  if (n <= 0) {
    if (pn) *pn = 0;
    return 1;
  }
  int kept = 0;
  for (int i = 0; i < n; i++) {
    double x0 = fmax(0.0, rects[i][0]), y0 = fmax(0.0, rects[i][1]);
    double x1 = fmin(width, rects[i][0] + rects[i][2]);
    double y1 = fmin(height, rects[i][1] + rects[i][3]);
    if (x1 <= x0 || y1 <= y0) continue;
    rects[kept][0] = x0; rects[kept][1] = y0;
    rects[kept][2] = x1 - x0; rects[kept][3] = y1 - y0;
    kept++;
  }
  n = kept;
  *pn = n;
  if (!n) return 1;
  int total = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *a = f + (size_t)i * MB_INST;
    if (mb_is_glass_capture((int)(a[5] + 0.5f), a[20])) total++;
  }
  if (!total) return 1;
  if (require_cached && !scratch) return 0;
  if (scratch && (!probe || capacity <= 0)) return 0;
  MBGlassDamage *groups = scratch ? scratch : (MBGlassDamage *)malloc((size_t)total * sizeof(*groups));
  if (!groups) return 0;
  int ng = 0;
  int32_t pieces = count;
  while (pieces > 0 && (int)(f[(size_t)(pieces - 1) * MB_INST + 5] + 0.5f) == 12) pieces--;
  if (probe) {
    int bound = 0, depth = 0;
    for (int32_t start = 0; start < pieces;) {
      const float *a = f + (size_t)start * MB_INST;
      int kind = (int)(a[5] + 0.5f), tid = mb_inst_tid(kind, a[20]);
      if (mb_glass_binding_boundary(kind)) bound = 0;
      if (kind == 8) {
        int children = (int)(a[12] + 0.5f);
        start += 1 + (children < 0 ? 0 : children > pieces - start - 1 ? pieces - start - 1 : children);
        continue;
      }
      if (kind == 14 || kind == 15) {
        if (kind == 14) depth++;
        else if (depth) depth--;
        start++;
        continue;
      }
      if (!mb_is_glass_capture(kind, a[20])) {
        if (bound && tid > 0 && host_backdrop && host_backdrop(kind, tid)) bound = 0;
        start++;
        continue;
      }
      int32_t end = start + 1;
      while (end < pieces) {
        const float *b = f + (size_t)end * MB_INST;
        int k = (int)(b[5] + 0.5f);
        if (!mb_is_glass_capture(k, b[20]) || (int)b[20] != tid) break;
        end++;
      }
      if (tid != bound) {
        double box[4];
        if (probe(f, start, end, count, pieces, key, box)) {
          if (scratch && ng >= capacity) return 0;
          MBGlassDamage *g = &groups[ng++];
          // take_parts rounds the incoming damage out and adds a pixel.
          double pad = 2.0 / scale;
          g->x0 = fmax(0, box[0] - pad); g->y0 = fmax(0, box[1] - pad);
          g->x1 = fmin(width, box[2] + pad); g->y1 = fmin(height, box[3] + pad);
          g->start = start; g->end = end; g->cached = -1;
          g->can_probe = !depth && (kind == 5 || kind == 6);
          if (require_cached) {
            if (!g->can_probe || !probe(f, start, end, count, pieces, key, NULL)) return 0;
            g->cached = 1;
          }
        }
        bound = tid;
      }
      start = end;
    }
  } else {
    ng = mb_damage_uncached_groups(f, count, groups, width, height, scale, donor_of);
  }
  for (int i = 0; i < n; i++) {
    rects[i][2] += rects[i][0];
    rects[i][3] += rects[i][1];
  }
  int changed;
  do {
    changed = 0;
    // Grow compact parts first. A bar may need the padded capture to
    // cover the end of a strip. Then close any remaining intersections.
    for (int pass = 0; pass < 2; pass++) {
      if (pass == 1) mb_damage_trim_strips(rects, n);
      for (int i = 0; i < n; i++) {
        double *a = rects[i];
        for (int j = 0; j < ng; j++) {
          MBGlassDamage *g = &groups[j];
          if (g->x1 <= g->x0 || g->y1 <= g->y0 || a[0] >= g->x1 || a[2] <= g->x0 ||
              a[1] >= g->y1 || a[3] <= g->y0) continue;
          if (g->cached < 0)
            g->cached = g->can_probe && probe && probe(f, g->start, g->end, count, pieces, key, NULL);
          if (g->cached || (a[0] <= g->x0 && a[1] <= g->y0 && a[2] >= g->x1 && a[3] >= g->y1)) continue;
          const double box[] = {g->x0, g->y0, g->x1, g->y1};
          if (pass == 0 && !mb_damage_mergeable(a, box)) continue;
          a[0] = fmin(a[0], g->x0); a[1] = fmin(a[1], g->y0);
          a[2] = fmax(a[2], g->x1); a[3] = fmax(a[3], g->y1);
          changed = 1;
        }
      }
      // A later capture may have reached an earlier one. Finish growing
      // compact parts before trimming strips and expanding the remainder.
      if (pass == 0 && changed) break;
    }
    for (int i = 0; i < n; i++) {
      for (int j = i + 1; j < n;) {
        if (mb_damage_mergeable(rects[i], rects[j])) {
          rects[i][0] = fmin(rects[i][0], rects[j][0]);
          rects[i][1] = fmin(rects[i][1], rects[j][1]);
          rects[i][2] = fmax(rects[i][2], rects[j][2]);
          rects[i][3] = fmax(rects[i][3], rects[j][3]);
          for (int k = j + 1; k < n; k++) {
            rects[k - 1][0] = rects[k][0]; rects[k - 1][1] = rects[k][1];
            rects[k - 1][2] = rects[k][2]; rects[k - 1][3] = rects[k][3];
          }
          n--;
          changed = 1;
        } else {
          j++;
        }
      }
    }
  } while (changed);
  for (int i = 0; i < n; i++) {
    rects[i][2] -= rects[i][0];
    rects[i][3] -= rects[i][1];
  }
  *pn = n;
  if (!scratch) free(groups);
  return 1;
}

static int mb_glass_damage_plan_in(const float *f, int32_t count, double rects[][4], int *pn,
                                double width, double height, double scale, const int *donor_of,
                                MBGlassDamageProbe probe, const double *key, int (*host_backdrop)(int, int),
                                MBGlassDamage *scratch, int capacity) {
  return mb_glass_damage_plan_ex(f, count, rects, pn, width, height, scale, donor_of, probe, key, host_backdrop,
                                 scratch, capacity, scratch != NULL);
}

static int mb_glass_damage_plan(const float *f, int32_t count, double rects[][4], int *pn,
                                double width, double height, double scale, const int *donor_of,
                                MBGlassDamageProbe probe, const double *key, int (*host_backdrop)(int, int)) {
  return mb_glass_damage_plan_in(f, count, rects, pn, width, height, scale, donor_of, probe, key, host_backdrop, NULL, 0);
}
static inline int mb_glass_damage_expand(const float *f, int32_t count, double rects[][4], int *pn,
                                         double width, double height, double scale, const int *donor_of) {
  return mb_glass_damage_plan(f, count, rects, pn, width, height, scale, donor_of, NULL, NULL, NULL);
}
#endif // MB_GLASS_DAMAGE_INST_H
