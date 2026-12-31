// The groups of instances the host keeps (@hostapi.group_set): a list's row kept as it was drawn, which the app then
// says among a frame's instances by a header alone (kind 13, packages/ui/src/scene.pion), moved, instead of writing every
// instance of it again each frame. Each host's renderer draws the headers out here as it takes a frame (mb_groups_floats),
// as packages/ui/src/view_ride.pion's ride_put writes them, straight into the floats it draws from, compacting out cullable
// off-clip geometry (kinds 0/1/2/3/10/11 outside active lens children and preserving kind 12 payloads) and returning the
// compacted instance count (`<= count`) that every downstream pass, comparator (`same_as_shown`), and redraw must use.
//
// A header's numbers: 0, 1 how far its group's instances are moved; 5 13; 12 the group; 13 the first of its instances,
// 14 how many (the header and the room after it the frame gives them, unwritten), 15 how far on its shapes' pieces
// (a band's 12, kind 11) are among the frame's; 16-19 a square clip they are all cut to (x0, y0, x1, y1; all 0: none), a
// list's column's whole (packages/ui/src/view_ride.pion's ListRiding). Each of the group's instances moved: its rect (0, 1)
// always; its square cut (16-19), its second rounded shape's rect (40-43), its first's (60-63) and its turn's point
// (33, 34) as its `moves` bits say; then its square cut (16-19) alone cut to the header's clip, its rounded shapes kept
// whole (a rounded box cut through by a list's edge keeps its corners round, #995). A group may hold headers of others (a list's rows kept, in the list's group kept whole), each in one
// place of it: a header of such a group stands for all of it, its 14 how many it draws out to (each header in it as
// many as that one says), each header in it drawn out where it comes, moved with it and cut to its clip as well.
//
// A group's instances are kept in float32, as the app encodes them: each moved in float32 and emitted straight into
// the renderer's float32 instance buffer, matching `damage::Groups` bit-for-bit (`packages/damage/parity`).
//
// Included once, by each host's renderer (apple_render.m, gles_render.h, win_render.cpp).
#ifndef MB_GROUPS_H
#define MB_GROUPS_H

#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "head_way.h"
#include "inst_tid.h"

#define MB_GROUP_INST 64
#define MB_GROUP_HEAD 13.0f
// Headers are drawn out in headers no deeper than this (a group that comes round to itself ends there).
#define MB_GROUP_DEPTH 8

#ifdef __cplusplus
#define MB_GROUPS_C extern "C"
#else
#define MB_GROUPS_C
#endif

typedef struct {
  // 0: none here; -1: one let go here (looked past)
  int32_t id;
  int32_t n;
  float *inst;
  int32_t *moves;
  // whether it holds headers of others (a list's, its rows kept)
  int32_t heads;
  // whether every instance in a leaf group is an unrotated safe kind whose conservative
  // local quad bounds [min_x..max_y] allow O(1) whole-group skip against a header's clip
  int32_t all_cullable;
  // whether every instance in an all_cullable leaf group is also unclipped by its own square cut and rounded shapes
  // (so when [min_x+dx..max_y+dy] lies completely inside the header's clip, the group skips per-instance cull checks)
  int32_t all_unclipped;
  double min_x, min_y, max_x, max_y;
  // the MB_SCAN_* flags of its own instances, headers of others left out (a group a header in it says may be set again
  // after this one: its flags are found as it is drawn out, never kept here)
  uint32_t scan_flags;
  // Whether adding either signed zero preserves the bits of every moved coordinate.
  int32_t zero_delta_exact, has_lens;
  // Leaf proofs for copying without per-instance culling or square clip updates.
  int32_t all_survive_unclipped, all_clips_finite;
  float clip_min_x, clip_min_y, clip_max_x, clip_max_y;
} mb_group;

// What a renderer asks of a frame's instances once they are drawn out (apple_render.m's present): glass (negative texture ID),
// a picture, stream or layer's texture (positive ID), adaptive glass (kind 6 that adapts and is not clear), a word's
// veil (kind 2 or 7, 23 below 0, 6 not 0) and a native view's hole (kind 9). None of the numbers they read is one a
// group's move or cut changes (mb_group_inst_moved), so an instance's flags are its kept instance's.
#define MB_SCAN_GLASS (1u << 0)
#define MB_SCAN_POS_TEX (1u << 1)
#define MB_SCAN_AD (1u << 2)
#define MB_SCAN_VEIL (1u << 3)
#define MB_SCAN_HOLE (1u << 4)
#define MB_SCAN_BLUR_LAYER (1u << 5)

static inline uint32_t mb_inst_scan_flags(const float *b) {
  int kind = (int)(b[5] + 0.5f);
  float t = mb_inst_tid(b);
  uint32_t s = 0;
  if (t < 0.0f) s |= MB_SCAN_GLASS;
  else if (t > 0.0f) s |= MB_SCAN_POS_TEX;
  if (kind == 6 && b[14] < -0.5f && !(b[7] <= 0.1f && b[11] < 0.12f)) s |= MB_SCAN_AD;
  if ((kind == 2 || kind == 7) && b[23] < 0.0f && b[6] != 0.0f) s |= MB_SCAN_VEIL;
  if (kind == 9) s |= MB_SCAN_HOLE;
  if (kind == 14 || kind == 15) s |= MB_SCAN_BLUR_LAYER;
  return s;
}

static mb_group *mb_groups;
static size_t mb_groups_cap;
// (those here)
static size_t mb_groups_live;
// (those here and those let go, what a look goes past)
static size_t mb_groups_taken;

static size_t mb_group_slot(int32_t id) { return ((uint32_t)id * 2654435761u) & (mb_groups_cap - 1); }

// Where group `id` is, or NULL.
static mb_group *mb_group_find(int32_t id) {
  // (0 and -1 say a place, never a group)
  if (id <= 0 || !mb_groups_cap) return NULL;
  for (size_t i = mb_group_slot(id), k = 0; k < mb_groups_cap; i = (i + 1) & (mb_groups_cap - 1), k++) {
    if (mb_groups[i].id == id) return &mb_groups[i];
    if (mb_groups[i].id == 0) return NULL;
  }
  return NULL;
}

// Put where there is room for it (mb_groups_room).
static void mb_group_put(mb_group g) {
  size_t i = mb_group_slot(g.id);
  while (mb_groups[i].id > 0) i = (i + 1) & (mb_groups_cap - 1);
  if (mb_groups[i].id == 0) mb_groups_taken++;
  mb_groups_live++;
  mb_groups[i] = g;
}

// Room for one more, less than half the places taken: those here put again, those let go left behind, in as many places
// where those here take less than a quarter of them (a list scrolled, its rows' groups kept and let go for ever, stays
// as large as what it keeps at once), else in twice as many. A quarter of the places at least free to take either way:
// put again no more often than that.
static void mb_groups_room(void) {
  if (mb_groups_cap && (mb_groups_taken + 1) * 2 < mb_groups_cap) return;
  mb_group *old = mb_groups;
  size_t cap = mb_groups_cap;
  size_t to = !cap ? 256 : (mb_groups_live + 1) * 4 >= cap ? cap * 2 : cap;
  mb_group *made = (mb_group *)calloc(to, sizeof(mb_group));
  // (no room for it: those here as they are)
  if (!made) return;
  mb_groups = made;
  mb_groups_cap = to;
  mb_groups_taken = 0;
  mb_groups_live = 0;
  for (size_t i = 0; i < cap; i++)
    if (old[i].id > 0) mb_group_put(old[i]);
  free(old);
}

#ifdef MB_DRIVE_HOST
// (the host's frames drawn alone ended: the app draws or changes groups again)
static void mb_drive_group_said(void);
#endif

MB_GROUPS_C int32_t mb_host_groups_here(void) { return 1; }

MB_GROUPS_C void mb_host_group_drop(int32_t id) {
#ifdef MB_DRIVE_HOST
  mb_drive_group_said();
#endif
  mb_group *g = mb_group_find(id);
  if (!g) return;
  free(g->inst);
  free(g->moves);
  g->inst = NULL;
  g->moves = NULL;
  g->n = 0;
  g->id = -1;
  mb_groups_live--;
}

// Whether instance `e` is an unrotated, non-glass, non-adaptive, non-fading geometry kind whose quad is strictly
// bounded by [rect - grow, rect + grow] with zero renderer-side tracking side effects (never culls images/views/streams
// kind 4, glass 5/6, adaptive 7, lenses 8, native holes 9, or trailing shape segment payloads 12).
static inline int mb_inst_cull_grow(const float *e, double *grow_out) {
  if (e[32] != 0.0f || e[20] != 0.0f || e[23] != 0.0f ||
      e[53] != 0.0f || e[55] != 0.0f || e[57] != 0.0f || e[59] != 0.0f)
    return 0;
  int kind = (int)(e[5] + 0.5f);
  if (kind == 1 || kind == 3 || kind == 10 || kind == 11) {
    *grow_out = 0.0;
    return 1;
  }
  if (kind == 0) {
    if (e[21] != 0.0f || e[22] != 0.0f) return 0;
    *grow_out = 1.0;
    return 1;
  }
  // (a gradient: its rect and 1pt of edge, as a rect's; 21, 22 its direction, no notch)
  if (kind == 16) {
    *grow_out = 1.0;
    return 1;
  }
  if (kind == 2) {
    *grow_out = fabs((double)e[7]) * 3.0 + 2.0;
    return 1;
  }
  return 0;
}

// The box (*x0 *y0 *x1 *y1) cut to the rect of instance `b`'s first rounded shape (60..63, where 24..27 has a radius),
// `rpad` points round it for its covered edge: its square cut (16..19) cuts hard, by itself.
static inline void mb_inst_round_box_pad(const float *b, float *x0, float *y0, float *x1, float *y1, float rpad) {
  if (!(b[24] > 0.0f || b[25] > 0.0f || b[26] > 0.0f || b[27] > 0.0f)) return;
  if (b[60] - rpad > *x0) *x0 = b[60] - rpad;
  if (b[61] - rpad > *y0) *y0 = b[61] - rpad;
  if (b[62] + rpad < *x1) *x1 = b[62] + rpad;
  if (b[63] + rpad < *y1) *y1 = b[63] + rpad;
}

// mb_inst_round_box_pad a point round it.
static inline void mb_inst_round_box(const float *b, float *x0, float *y0, float *x1, float *y1) {
  mb_inst_round_box_pad(b, x0, y0, x1, y1, 1.0f);
}

// Whether an already-moved, cullable instance `t` (with vertex expansion `grow`) lies strictly outside its own clips: its
// square cut (16..19, hard: an inverted one cuts all), then the rects of its rounded shapes (60..63 where 24..27 has a
// radius, 40..43 where 44..47 has a positive one), each with a conservative 3 pt safety margin (covers the rounded-clip
// AA half-pixel band 0.5/scale and the 1/128 px a clip's edge moves quantized to a 64th, mb_qpx, for all display
// scales >= 0.25, corner.sl mb_sd_clip; below that the renderers cull nothing here: mb_groups_cull_at).
static inline int mb_inst_clip_box_out(double *x0, double *y0, double *x1, double *y1, double c0, double c1, double c2,
                                       double c3) {
  if (c2 < c0) c2 = c0;
  if (c3 < c1) c3 = c1;
  if (c0 - 3.0 > *x0) *x0 = c0 - 3.0;
  if (c2 + 3.0 < *x1) *x1 = c2 + 3.0;
  if (c1 - 3.0 > *y0) *y0 = c1 - 3.0;
  if (c3 + 3.0 < *y1) *y1 = c3 + 3.0;
  return *x1 < *x0 || *y1 < *y0;
}

static inline int mb_inst_clipped_out(const float *t, double grow) {
  double t0 = (double)t[0], t1 = (double)t[1], t2 = (double)t[2], t3 = (double)t[3];
  double x0 = (t2 < 0.0 ? t0 + t2 : t0) - grow;
  double x1 = (t2 < 0.0 ? t0 : t0 + t2) + grow;
  double y0 = (t3 < 0.0 ? t1 + t3 : t1) - grow;
  double y1 = (t3 < 0.0 ? t1 : t1 + t3) + grow;
  if (t[18] < t[16] || t[19] < t[17]) return 1;
  if (mb_inst_clip_box_out(&x0, &y0, &x1, &y1, (double)t[16], (double)t[17], (double)t[18], (double)t[19])) return 1;
  if ((t[24] > 0.0f || t[25] > 0.0f || t[26] > 0.0f || t[27] > 0.0f) &&
      mb_inst_clip_box_out(&x0, &y0, &x1, &y1, (double)t[60], (double)t[61], (double)t[62], (double)t[63]))
    return 1;
  if ((t[44] > 0.0f || t[45] > 0.0f || t[46] > 0.0f || t[47] > 0.0f) &&
      mb_inst_clip_box_out(&x0, &y0, &x1, &y1, (double)t[40], (double)t[41], (double)t[42], (double)t[43]))
    return 1;
  return 0;
}

static inline int mb_zero_add_exact(float v) {
  return !isnan(v) && !(v == 0.0f && signbit(v));
}

static int mb_inst_zero_delta_exact(const float *e, int32_t m) {
  if (!mb_zero_add_exact(e[0]) || !mb_zero_add_exact(e[1])) return 0;
  if (e[5] == 17.0f) {
    for (int j = 32; j < 40; j++)
      if (!mb_zero_add_exact(e[j])) return 0;
  } else {
    if ((m & 256) && (!mb_zero_add_exact(e[33]) || !mb_zero_add_exact(e[34]))) return 0;
    for (int j = 0; j < 4; j++)
      if ((m & (512 << j)) && !mb_zero_add_exact(e[52 + 2 * j])) return 0;
  }
  for (int j = 0; j < 4; j++) {
    if ((m & (1 << j)) && !mb_zero_add_exact(e[16 + j])) return 0;
    if ((m & (16 << j)) && !mb_zero_add_exact(e[40 + j])) return 0;
    if ((m & (16384 << j)) && !mb_zero_add_exact(e[60 + j])) return 0;
  }
  return 1;
}

MB_GROUPS_C void mb_host_group_set(int32_t id, const float *inst, const double *moves, int32_t n) {
#ifdef MB_DRIVE_HOST
  mb_drive_group_said();
#endif
  mb_host_group_drop(id);
  if (id <= 0 || n < 0) return;
  mb_group g = {id, n, (float *)malloc(sizeof(float) * MB_GROUP_INST * (size_t)(n > 0 ? n : 1)),
                (int32_t *)malloc(sizeof(int32_t) * (size_t)(n > 0 ? n : 1)), 0, 1, 1, 0.0, 0.0, 0.0, 0.0, 0u,
                1, 0, 1, n > 0, 0, 0, 0, 0};
  mb_groups_room();
  // (no room for it: not kept; one place is always left free, where a look ends)
  if (!g.inst || !g.moves || mb_groups_taken + 1 >= mb_groups_cap) {
    free(g.inst);
    free(g.moves);
    return;
  }
  memcpy(g.inst, inst, sizeof(float) * MB_GROUP_INST * (size_t)n);
  int have_box = 0;
  for (int32_t i = 0; i < n; i++) {
    const float *e = inst + (size_t)i * MB_GROUP_INST;
    int32_t m = (int32_t)moves[i];
    g.moves[i] = m;
    if (e[5] == MB_GROUP_HEAD) {
      g.heads = 1;
      g.all_cullable = g.all_unclipped = 0;
      g.all_survive_unclipped = g.all_clips_finite = 0;
      continue;
    }
    g.scan_flags |= mb_inst_scan_flags(e);
    if ((int)(e[5] + 0.5f) == 8) g.has_lens = 1;
    if (g.zero_delta_exact && !mb_inst_zero_delta_exact(e, m)) g.zero_delta_exact = 0;
    if (g.heads) continue;
    double grow = 0.0;
    int cullable = mb_inst_cull_grow(e, &grow);
    if (g.all_survive_unclipped && cullable && mb_inst_clipped_out(e, grow)) g.all_survive_unclipped = 0;
    if (g.all_clips_finite) {
      if (!isfinite(e[16]) || !isfinite(e[17]) || !isfinite(e[18]) || !isfinite(e[19])) {
        g.all_clips_finite = 0;
      } else {
        if (!i || e[16] < g.clip_min_x) g.clip_min_x = e[16];
        if (!i || e[17] < g.clip_min_y) g.clip_min_y = e[17];
        if (!i || e[18] > g.clip_max_x) g.clip_max_x = e[18];
        if (!i || e[19] > g.clip_max_y) g.clip_max_y = e[19];
      }
    }
    if (g.all_cullable) {
      if (cullable && g.all_clips_finite &&
          isfinite(e[0]) && isfinite(e[1]) && isfinite(e[2]) && isfinite(e[3]) && isfinite(grow)) {
        double e0 = (double)e[0], e1 = (double)e[1], e2 = (double)e[2], e3 = (double)e[3];
        double qx0 = (e2 < 0.0 ? e0 + e2 : e0) - grow;
        double qx1 = (e2 < 0.0 ? e0 : e0 + e2) + grow;
        double qy0 = (e3 < 0.0 ? e1 + e3 : e1) - grow;
        double qy1 = (e3 < 0.0 ? e1 : e1 + e3) + grow;
        if (!have_box) {
          g.min_x = qx0; g.max_x = qx1;
          g.min_y = qy0; g.max_y = qy1;
          have_box = 1;
        } else {
          if (qx0 < g.min_x) g.min_x = qx0;
          if (qx1 > g.max_x) g.max_x = qx1;
          if (qy0 < g.min_y) g.min_y = qy0;
          if (qy1 > g.max_y) g.max_y = qy1;
        }
        if (g.all_unclipped) {
          int no_outer = (e[44] == 0.0f && e[45] == 0.0f && e[46] == 0.0f && e[47] == 0.0f) &&
                         !(e[24] > 0.0f || e[25] > 0.0f || e[26] > 0.0f || e[27] > 0.0f);
          int clip_covers = ((m & 0xF) == 0xF)
                              ? ((double)e[16] <= qx0 && (double)e[18] >= qx1 && (double)e[17] <= qy0 && (double)e[19] >= qy1)
                              : ((m & 0xF) == 0 && e[16] <= -1e5f && e[18] >= 1e5f && e[17] <= -1e5f && e[19] >= 1e5f);
          if (!no_outer || !clip_covers) g.all_unclipped = 0;
        }
      } else {
        g.all_cullable = 0;
        g.all_unclipped = 0;
      }
    }
  }
  if (!have_box) {
    g.all_cullable = 0;
    g.all_unclipped = 0;
  }
  mb_group_put(g);
}

static inline void mb_group_move_box(float *b, int32_t bits, float dx, float dy) {
  if (bits & 1) b[0] += dx;
  if (bits & 2) b[1] += dy;
  if (bits & 4) b[2] += dx;
  if (bits & 8) b[3] += dy;
}

static inline void mb_group_cut(float *e, float h0, float h1, float h2, float h3) {
  // (its square cut alone, its rounded shapes whole: ui/view_ride.pion's inst_cut_to, damage/src/groups.pion's inst_out)
  if (e[16] < h0) e[16] = h0;
  if (e[17] < h1) e[17] = h1;
  if (e[18] > h2) e[18] = h2;
  if (e[19] > h3) e[19] = h3;
}

// Instance `e` of a group moved by (dx, dy) as its `moves` bits `m` say, its shapes' pieces `seg_by` on, cut to
// (h0, h1, h2, h3) where `cut`.
static void mb_group_inst_moved(float *e, int32_t m, float dx, float dy, float seg_by, int cut, float h0,
                                float h1, float h2, float h3) {
  (void)seg_by;
  e[0] += dx;
  e[1] += dy;
  if (e[5] == 17.0f) {
    e[32] += dx; e[33] += dy;
    e[34] += dx; e[35] += dy;
    e[36] += dx; e[37] += dy;
    e[38] += dx; e[39] += dy;
  }
  if (m & 0xF) mb_group_move_box(e + 16, m, dx, dy);
  if (m & 0xF0) mb_group_move_box(e + 40, m >> 4, dx, dy);
  if (m & 0x3C000) mb_group_move_box(e + 60, m >> 14, dx, dy);
  if (e[5] != 17.0f) {
    if (m & 256) {
      e[33] += dx;
      e[34] += dy;
    }
    // Fade edges, down then across (ride_moves bits 9-12).
    if (m & 0x1E00) {
      if (m & 512) e[52] += dy;
      if (m & 1024) e[54] += dy;
      if (m & 2048) e[56] += dx;
      if (m & 4096) e[58] += dx;
    }
  }
  if (cut) mb_group_cut(e, h0, h1, h2, h3);
}

// Instance `e` of a group (float32, as kept) into `o` as floats, moved and cut as mb_group_inst_moved says.
// Where `cull`, drops cullable off-clip instances (returning 0) when outside an active lens (`*lens_rem == 0`);
// updates `*lens_rem` when emitting a lens (`kind == 8`) or its children.
static int32_t mb_group_emit_as(float *o, const float *e, int32_t m, float dx, float dy, float seg_by, int cut,
                                  float h0, float h1, float h2, float h3, int32_t *lens_rem, int cull, int stationary) {
  double grow = 0.0;
  int check = cull && *lens_rem == 0 && mb_inst_cull_grow(e, &grow);
  if (check && cut) {
    // (the header's clip cuts its square cut hard: an inverted one draws nothing, one it lies wholly outside nothing)
    if (h2 < h0 || h3 < h1) return 0;
    double e0 = (double)e[0], e1 = (double)e[1], e2 = (double)e[2], e3 = (double)e[3];
    double qx0 = (e2 < 0.0 ? e0 + e2 : e0) + (double)dx - grow;
    double qx1 = (e2 < 0.0 ? e0 : e0 + e2) + (double)dx + grow;
    double qy0 = (e3 < 0.0 ? e1 + e3 : e1) + (double)dy - grow;
    double qy1 = (e3 < 0.0 ? e1 : e1 + e3) + (double)dy + grow;
    if (qx1 < (double)h0 - 2.0 || qx0 > (double)h2 + 2.0 || qy1 < (double)h1 - 2.0 || qy0 > (double)h3 + 2.0) return 0;
  }
  memcpy(o, e, sizeof(float) * MB_GROUP_INST);
  if (stationary) {
    if (cut) mb_group_cut(o, h0, h1, h2, h3);
  } else {
    mb_group_inst_moved(o, m, dx, dy, seg_by, cut, h0, h1, h2, h3);
  }
  if (check) return !mb_inst_clipped_out(o, grow);
  if (*lens_rem > 0) {
    (*lens_rem)--;
  } else if ((int)(o[5] + 0.5f) == 8) {
    int32_t cn = (int32_t)(o[12] + 0.5f);
    if (cn > 0) *lens_rem = cn;
  }
  return 1;
}

static int32_t mb_group_inst_emit(float *o, const float *e, int32_t m, float dx, float dy, float seg_by, int cut,
                                  float h0, float h1, float h2, float h3, int32_t *lens_rem, int cull) {
  return mb_group_emit_as(o, e, m, dx, dy, seg_by, cut, h0, h1, h2, h3, lens_rem, cull, 0);
}

static inline void mb_group_slice_flags(const mb_group *g, int32_t first, int32_t n, uint32_t *sf) {
  if (!sf) return;
  if (first == 0 && n == g->n) {
    *sf |= g->scan_flags;
  } else {
    for (int32_t i = 0; i < n; i++) *sf |= mb_inst_scan_flags(g->inst + (size_t)(first + i) * MB_GROUP_INST);
  }
}

// Header `h`'s group drawn out into `d` as floats, `room` logical input slots at most (the header's own place and the
// room after it): each of its instances moved and cut as the header says, with cullable off-clip instances compacted
// out where `cull` (else each in its place, what it says past what it holds zeros). Writes the logical slots consumed
// from `room` into `*in_used` and returns the instances written.
//
// Where `sf`, the MB_SCAN_* flags of each instance written are added to it (the zeros written for what is not kept add
// none); NULL, nothing more done.
static int32_t mb_group_out(float *d, int32_t room, const float *h, int32_t *lens_rem, int32_t *in_used, int depth,
                            int cull, uint32_t *sf) {
  int32_t first = (int32_t)h[13], n = (int32_t)h[14];
  float dx = h[0], dy = h[1], seg_by = h[15];
  // (its clip, 16-19, where it says one: each of its instances cut to it as well, ui/view_ride.pion's inst_cut_to)
  float h0 = h[16], h1 = h[17], h2 = h[18], h3 = h[19];
  int cut = !(h0 == 0.0f && h1 == 0.0f && h2 == 0.0f && h3 == 0.0f);
  if (n < 1) n = 1;
  if (n > room) n = room;
  // (headers no deeper than MB_GROUP_DEPTH: a group that comes round to itself ends there)
  mb_group *g = depth < MB_GROUP_DEPTH ? mb_group_find((int32_t)h[12]) : NULL;
  // (flags asked only where its own instances have any: else none of them adds any, whichever are written)
  uint32_t *own_sf = sf && g && g->scan_flags ? sf : NULL;
  int stationary = g && g->zero_delta_exact && dx == 0.0f && dy == 0.0f;
  if (g && g->heads) {
    int32_t logical_w = 0, out_w = 0;
    for (int32_t i = 0; i < g->n && logical_w < n; i++) {
      const float *e = g->inst + (size_t)i * MB_GROUP_INST;
      if (e[5] == MB_GROUP_HEAD) {
        // (a header in it: moved with it, its pieces as far on again, its clip this one's where it says none, else as
        // much of both)
        float hv[20];
        memcpy(hv, e, sizeof hv);
        hv[0] += dx;
        hv[1] += dy;
        hv[15] += seg_by;
        if (cut) {
          if (hv[16] == 0.0f && hv[17] == 0.0f && hv[18] == 0.0f && hv[19] == 0.0f) {
            hv[16] = h0;
            hv[17] = h1;
            hv[18] = h2;
            hv[19] = h3;
          } else {
            if (hv[16] < h0) hv[16] = h0;
            if (hv[17] < h1) hv[17] = h1;
            if (hv[18] > h2) hv[18] = h2;
            if (hv[19] > h3) hv[19] = h3;
          }
        }
        int32_t sub_in = 0;
        // (its flags found as it is drawn out: it may have been set again since this group was)
        out_w += mb_group_out(d + (size_t)out_w * MB_GROUP_INST, n - logical_w, hv, lens_rem, &sub_in, depth + 1, cull,
                              sf);
        logical_w += sub_in;
        continue;
      }
      int32_t wrote = mb_group_emit_as(d + (size_t)out_w * MB_GROUP_INST, e, stationary ? 0 : g->moves[i], dx, dy,
                                       seg_by, cut, h0, h1, h2, h3, lens_rem, cull, stationary);
      if (own_sf && wrote) *own_sf |= mb_inst_scan_flags(e);
      out_w += wrote;
      logical_w++;
    }
    // (what it said it drew past what it holds: empty zero rects, culled only where no lens counts them as children)
    if (logical_w < n && (!cull || *lens_rem > 0)) {
      int32_t pad = n - logical_w;
      if (cull && pad > *lens_rem) pad = *lens_rem;
      memset(d + (size_t)out_w * MB_GROUP_INST, 0, sizeof(float) * MB_GROUP_INST * (size_t)pad);
      out_w += pad;
      *lens_rem -= pad < *lens_rem ? pad : *lens_rem;
    }
    *in_used = n;
    return out_w;
  }
  if (!g || first < 0 || first > g->n - n) {
    // (one not kept, never so: nothing drawn there; zero placeholders kept only while inside a lens where `cull`)
    int32_t out_w = 0;
    if (!cull || *lens_rem > 0) {
      int32_t pad = !cull || n < *lens_rem ? n : *lens_rem;
      memset(d, 0, sizeof(float) * MB_GROUP_INST * (size_t)pad);
      out_w = pad;
      *lens_rem -= pad < *lens_rem ? pad : *lens_rem;
    }
    *in_used = n;
    return out_w;
  }
  const float *src = g->inst + (size_t)first * MB_GROUP_INST;
  // Without culling, lens counts cannot affect any output slot.
  if (stationary && (!cull || (*lens_rem == 0 && !g->has_lens && g->all_survive_unclipped)) &&
      (!cut || (g->all_clips_finite && h0 <= h2 && h1 <= h3 &&
                g->clip_min_x >= h0 && g->clip_min_y >= h1 && g->clip_max_x <= h2 && g->clip_max_y <= h3))) {
    memcpy(d, src, sizeof(float) * MB_GROUP_INST * (size_t)n);
    mb_group_slice_flags(g, first, n, own_sf);
    *in_used = n;
    return n;
  }
  if (cull && *lens_rem == 0 && cut && g->all_cullable) {
    if (h2 < h0 || h3 < h1 ||
        g->max_x + (double)dx < (double)h0 - 2.0 || g->min_x + (double)dx > (double)h2 + 2.0 ||
        g->max_y + (double)dy < (double)h1 - 2.0 || g->min_y + (double)dy > (double)h3 + 2.0) {
      *in_used = n;
      return 0;
    }
    if (g->all_unclipped &&
        g->min_x + (double)dx >= (double)h0 && g->max_x + (double)dx <= (double)h2 &&
        g->min_y + (double)dy >= (double)h1 && g->max_y + (double)dy <= (double)h3 &&
        g->min_x + (double)dx >= -1e5 && g->max_x + (double)dx <= 1e5 &&
        g->min_y + (double)dy >= -1e5 && g->max_y + (double)dy <= 1e5) {
      if (stationary) {
        memcpy(d, src, sizeof(float) * MB_GROUP_INST * (size_t)n);
        for (int32_t i = 0; i < n; i++) mb_group_cut(d + (size_t)i * MB_GROUP_INST, h0, h1, h2, h3);
      } else {
        for (int32_t i = 0; i < n; i++) {
          float *o = d + (size_t)i * MB_GROUP_INST;
          memcpy(o, src + (size_t)i * MB_GROUP_INST, sizeof(float) * MB_GROUP_INST);
          mb_group_inst_moved(o, g->moves[first + i], dx, dy, seg_by, cut, h0, h1, h2, h3);
        }
      }
      mb_group_slice_flags(g, first, n, own_sf);
      *in_used = n;
      return n;
    }
  }
  int32_t out_w = 0;
  for (int32_t i = 0; i < n; i++) {
    const float *e = g->inst + (size_t)(first + i) * MB_GROUP_INST;
    float *o = d + (size_t)out_w * MB_GROUP_INST;
    int32_t wrote = stationary
        ? mb_group_emit_as(o, e, 0, dx, dy, seg_by, cut, h0, h1, h2, h3, lens_rem, cull, 1)
        : mb_group_inst_emit(o, e, g->moves[first + i], dx, dy, seg_by, cut, h0, h1, h2, h3, lens_rem, cull);
    if (own_sf && wrote) *own_sf |= mb_inst_scan_flags(e);
    out_w += wrote;
  }
  *in_used = n;
  return out_w;
}

// The frame `buf` (`count` float32 instances) into `f` as floats (at most count * MB_GROUP_INST of them), each header
// drawn out in place; where `cull`, cullable off-clip instances compacted out. The instances written (always <= count).
// What a header's group wrote (`n` instances at `s`) faded out as one by `fade` (its header's 11th), as the app's
// ride_fade_out has it (ui/view_ride.pion): each instance's opacity, outside a layer's own (kinds 14..15) save its
// closing one, times 1 - fade; a rect's border colour, a gradient's end, a horizontal-gradient glyph's right alpha
// and a gradient shape's end alpha with it.
static inline void mb_group_fade_out(float *s, int32_t n, float fade) {
  double keep = 1.0 - (double)fade;
  int depth = 0;
  for (int32_t j = 0; j < n; j++) {
    float *b = s + (size_t)j * MB_GROUP_INST;
    float kind = b[5];
    if (kind == 14.0f) {
      depth++;
      continue;
    }
    if (kind == 15.0f) {
      depth = depth > 0 ? depth - 1 : 0;
      if (depth == 0) b[11] = (float)((double)b[11] * keep);
      continue;
    }
    if (depth != 0) continue;
    b[11] = (float)((double)b[11] * keep);
    if (kind == 0.0f || kind == 16.0f) {
      b[15] = (float)((double)b[15] * keep);
    } else if ((kind == 1.0f && b[4] > 0.5f) ||
               (kind == 11.0f && b[23] == 0.0f && (b[21] != 0.0f || b[22] != 0.0f))) {
      b[39] = (float)((double)b[39] * keep);
    }
  }
}

// Where `sf`, the MB_SCAN_* flags of the instances written added to it (mb_group_out).
static inline int32_t mb_groups_floats_as(float *f, const float *buf, int32_t count, int cull, uint32_t *sf) {
  int32_t k = 0, out = 0, lens_rem = 0;
  while (k < count) {
    const float *h = buf + (size_t)k * MB_GROUP_INST;
    if (h[5] != MB_GROUP_HEAD) {
      double grow = 0.0;
      if (cull && lens_rem == 0 && mb_inst_cull_grow(h, &grow) && mb_inst_clipped_out(h, grow)) {
        k++;
        continue;
      }
      float *o = f + (size_t)out * MB_GROUP_INST;
      memcpy(o, h, sizeof(float) * MB_GROUP_INST);
      if (sf) *sf |= mb_inst_scan_flags(h);
      out++;
      if (lens_rem > 0) {
        lens_rem--;
      } else if ((int)(h[5] + 0.5f) == 8) {
        int32_t cn = (int32_t)(h[12] + 0.5f);
        if (cn > 0) lens_rem = cn;
      }
      k++;
      continue;
    }
    if (cull && lens_rem == 0 && h[11] >= 1.0f) {
      mb_group *fg = mb_group_find((int32_t)h[12]);
      if (fg && !fg->heads && fg->all_cullable) {
        int32_t fn = (int32_t)h[14];
        if (fn < 1) fn = 1;
        if (fn > count - k) fn = count - k;
        k += fn;
        continue;
      }
    }
    int32_t used = 0;
    int32_t wrote = mb_group_out(f + (size_t)out * MB_GROUP_INST, count - k, h, &lens_rem, &used, 0, cull, sf);
    // (how far what it holds fades out as one: its 11th, a slide's alpha where the host moves headers by paths)
    if (h[11] != 0.0f) mb_group_fade_out(f + (size_t)out * MB_GROUP_INST, wrote, h[11]);
    out += wrote;
    k += used;
  }
  return out;
}

// The frame as the renderers draw it: off-clip geometry compacted out, the count returned the one every pass after it
// (drawing, comparing with the last frame, drawing it again) takes.
// Whether a frame drawn `scale` pixels a point may have its instances out of their clips culled here: only where the
// 3 pt margin of mb_inst_clip_box_out covers a pixel and a half of what the GPU may still draw (scale >= 0.25).
static inline int mb_groups_cull_at(double scale) { return scale >= 0.25; }

static inline int32_t mb_groups_floats(float *f, const float *buf, int32_t count) {
  return mb_groups_floats_as(f, buf, count, 1, NULL);
}

// mb_groups_floats_as (`cull` as it says) with the MB_SCAN_* flags of the instances written in `*out_flags`: what a
// renderer asks of a frame found as it is drawn out, not in a pass over it after.
static inline int32_t mb_groups_floats_scan(float *f, const float *buf, int32_t count, int cull, uint32_t *out_flags) {
  uint32_t sf = 0;
  int32_t n = mb_groups_floats_as(f, buf, count, cull, &sf);
  if (out_flags) *out_flags = sf;
  return n;
}

// The frame with every instance in its place (`count` of them: what is said past a group's end zeros), as the app's own
// damage::Groups draws it out (packages/damage/parity: the two the same to the bit).
static inline int32_t mb_groups_floats_all(float *f, const float *buf, int32_t count) {
  return mb_groups_floats_as(f, buf, count, 0, NULL);
}


// ---- The frames a host draws alone (@hostapi.self_drive): the app's last frame, each header with a path moved ----
//
// As the app hands it the frames to come (ui/frame_watch.pion's head_drive_hand_over): the frame it presented last,
// its headers not drawn out (mb_drive_presented), the paths of the headers that move (mb_drive_way, one per header
// number moved: 0 across, 1 down, 2 how far what it holds fades out as one), then till when (mb_drive_start). At each
// display frame before then the host draws mb_drive_frame's frame out as any (mb_groups_floats), the app asleep; the
// app drawing again (a frame presented, a group set), being woken or asked for a frame ends them (mb_drive_stop). One
// for each window: a window's frames are its own. The same as the fake host's (ui/fake_host.pion: FakeHost::drive_frame).

typedef struct {
  int32_t id;
  int32_t slot;
  double n[MB_WAY_NUMBERS];
} mb_way;

typedef struct {
  // the frame the app presented last, as it was handed (headers not drawn out), `n` instances, room for `cap`
  float *inst;
  int32_t n, cap;
  mb_way *ways;
  int32_t nways, ways_cap;
  // drawing its own frames till then, where `on`; a drive all zeros draws none
  double until;
  int32_t on;
  // a path it was told it could not keep (no memory): none of the frames to come are its own, the app draws them all
  // (never half the headers moved and half held)
  int32_t lost;
} mb_drive;

// (a moment taken as the same as another this near: ui's due_hair)
#define MB_DRIVE_HAIR 1.0e-6

// Its own frames ended, the paths let go: the app draws from here on.
static inline void mb_drive_stop(mb_drive *d) {
  d->on = 0;
  d->until = -1.0;
  d->nways = 0;
  d->lost = 0;
}

// The frame the frames to come are drawn from (`count` instances, its headers not drawn out: @hostapi.self_drive's),
// kept; the paths said for it kept as they are. Not kept (no memory): none of the frames to come its own.
static inline void mb_drive_keep(mb_drive *d, const float *buf, int32_t count) {
  d->n = 0;
  if (count <= 0 || !buf) return;
  if (d->cap < count) {
    float *grown = (float *)realloc(d->inst, sizeof(float) * (size_t)count * MB_GROUP_INST);
    if (!grown) return;
    d->inst = grown;
    d->cap = count;
  }
  memcpy(d->inst, buf, sizeof(float) * (size_t)count * MB_GROUP_INST);
  d->n = count;
}

// The app presented a frame (`count` instances, its headers not drawn out): its own frames end, that frame kept as the
// one the frames to come are drawn from.
static inline void mb_drive_presented(mb_drive *d, const float *buf, int32_t count) {
  mb_drive_stop(d);
  mb_drive_keep(d, buf, count);
}

// Group `id`'s header moved by the path the numbers say (ui::head_way_numbers, `len` of them) as the host draws alone:
// the number of it [0] says moved by it (one path a number, the last said kept).
static inline void mb_drive_way(mb_drive *d, int32_t id, const double *n, int32_t len) {
  // (a number it does not move, NaN among them, said for none)
  if (len < MB_WAY_NUMBERS || !n || !(n[0] >= 0.0 && n[0] <= 2.0)) return;
  int32_t slot = (int32_t)n[0];
  for (int32_t i = 0; i < d->nways; i++) {
    if (d->ways[i].id == id && d->ways[i].slot == slot) {
      memcpy(d->ways[i].n, n, sizeof(double) * MB_WAY_NUMBERS);
      return;
    }
  }
  if (d->nways >= d->ways_cap) {
    int32_t cap = d->ways_cap ? d->ways_cap * 2 : 8;
    mb_way *grown = (mb_way *)realloc(d->ways, sizeof(mb_way) * (size_t)cap);
    if (!grown) {
      d->lost = 1;
      return;
    }
    d->ways = grown;
    d->ways_cap = cap;
  }
  mb_way *w = &d->ways[d->nways++];
  w->id = id;
  w->slot = slot;
  memcpy(w->n, n, sizeof(double) * MB_WAY_NUMBERS);
}

// The frames to come drawn by it alone till `until` (the app's clock, ms): only where it has a frame and a path and
// kept every path it was told, else none (the app draws them, as it does where nothing was handed: the host asks the
// app for its frames as it would without mb_drive).
static inline void mb_drive_start(mb_drive *d, double until) {
  if (d->n > 0 && d->nways > 0 && !d->lost && until == until) {
    d->until = until;
    d->on = 1;
  }
}

// Whether the frame at `at` is its own to draw: before the end it was handed (the app woken for that one).
static inline int mb_drive_due(const mb_drive *d, double at) {
  return d->on && d->n > 0 && d->nways > 0 && at < d->until - MB_DRIVE_HAIR;
}

// The frame at `at` it draws alone into `out` (room for `d->n` instances): the app's last, each header with a path its
// numbers moved to where the path has them at `at`, the rest as they were. The instances written (`d->n`); drawn out
// as any frame after (mb_groups_floats).
static inline int32_t mb_drive_frame(const mb_drive *d, float *out, double at) {
  int32_t count = d->n;
  if (count <= 0 || !d->inst) return 0;
  memcpy(out, d->inst, sizeof(float) * (size_t)count * MB_GROUP_INST);
  int32_t k = 0;
  while (k < count) {
    float *h = out + (size_t)k * MB_GROUP_INST;
    if (h[5] != MB_GROUP_HEAD) {
      k++;
      continue;
    }
    int32_t id = (int32_t)h[12];
    for (int32_t i = 0; i < d->nways; i++) {
      const mb_way *w = &d->ways[i];
      if (w->id != id) continue;
      h[w->slot == 0 ? 0 : w->slot == 1 ? 1 : 11] = mb_way_at(w->n, at);
    }
    // (a header holds its group's place in the frame: `n` instances, as mb_groups_floats_as reads it)
    int32_t n = (int32_t)h[14];
    if (n < 1) n = 1;
    k += n;
  }
  return count;
}

// What it holds let go (a window closed).
static inline void mb_drive_free(mb_drive *d) {
  free(d->inst);
  free(d->ways);
  memset(d, 0, sizeof *d);
}

// A host that draws frames alone (MB_DRIVE_HOST: iOS, ios_app.m) says so and keeps an mb_drive for its window; every
// other says it does not (@hostapi.ways_here false), so the app never hands it frames to draw (group_way, self_drive).
#ifndef MB_DRIVE_HOST
MB_GROUPS_C int32_t mb_host_ways_here(void) { return 0; }
MB_GROUPS_C void mb_host_group_way(int32_t id, const double *way, int32_t n) {
  (void)id;
  (void)way;
  (void)n;
}
MB_GROUPS_C void mb_host_self_drive(double until, const float *inst, int32_t n) {
  (void)until;
  (void)inst;
  (void)n;
}
#endif

#endif
