// The groups of instances the host keeps (@hostapi.group_set): a list's row kept as it was drawn, which the app then
// says among a frame's instances by a header alone (kind 13, packages/ui/src/scene.pion), moved, instead of writing every
// instance of it again each frame. Each host's renderer draws the headers out here as it takes a frame (mb_groups_floats),
// as packages/ui/src/view_ride.pion's ride_put writes them, straight into the floats it draws from, compacting out cullable
// off-clip geometry (kinds 0/1/2/3/10/11 outside active lens children and preserving kind 12 payloads) and returning the
// compacted instance count (`<= count`) that every downstream pass, comparator (`same_as_shown`), and redraw must use.
//
// A header's numbers: 0, 1 how far its group's instances are moved; 5 13; 12 the group; 13 the first of its instances,
// 14 how many (the header and the room after it the frame gives them, unwritten), 15 how far on its shapes' pieces
// (a band's 12, kind 11) are among the frame's; 16-19 a clip they are all cut to (x0, y0, x1, y1; all 0: none), a list's
// column's whole (packages/ui/src/view_ride.pion's ListRiding). Slots 24-31 are the viewport's corner radii and
// smoothness, and 40-51 its enclosing rounded clip. Each of the group's instances moved: its rect (0, 1) always;
// its clip (16-19), its outer (40-43) and its turn's point (33, 34) as its `moves` bits say; then cut to the header's
// clip: its own where that is square (no corner's radius, 24-27) or it has no outer, a corner the cut moves square;
// else its outer. A group may hold headers of others (a list's rows kept, in the list's group kept whole), each in one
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
#include "group_clip.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define MB_GROUP_INST 60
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
  // whether any instance in an all_cullable leaf group carries rounded clip corners (slots 24..27 > 0)
  int32_t has_round_clip;
  // upper bounds on rounded-clipped instances' clamped clip origins (fixed vs moving with dx/dy),
  // guaranteeing post-clamp rounded clips stay within [h0, h2] x [h1, h3] (never inverted past h2/h3)
  double rc_fix_x0, rc_fix_y0, rc_mov_x0, rc_mov_y0;
  // whether every instance in an all_cullable leaf group is also unclipped by its own clip/outer-clip
  // (so when [min_x+dx..max_y+dy] lies completely inside the header's clip, the group skips per-instance cull checks)
  int32_t all_unclipped;
  double min_x, min_y, max_x, max_y;
} mb_group;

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

MB_GROUPS_C int32_t mb_host_groups_here(void) { return 1; }

MB_GROUPS_C void mb_host_group_drop(int32_t id) {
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

// Whether an already-moved, cullable instance `t` (with vertex expansion `grow`) lies strictly outside its own active
// clip(s) with a conservative 2 pt safety margin (covers rounded-clip AA half-pixel band 0.5/scale for all display
// scales >= 0.25; matching fmain / corner.sl mb_sd_clip where rounded clips clamp hs >= 0 so an inverted rounded clip
// can still cover near its top-left corner, whereas square clips hard-discard whenever c2 < c0 or c3 < c1).
static inline int mb_inst_clipped_out(const float *t, double grow) {
  double t0 = (double)t[0], t1 = (double)t[1], t2 = (double)t[2], t3 = (double)t[3];
  double qx0 = (t2 < 0.0 ? t0 + t2 : t0) - grow;
  double qx1 = (t2 < 0.0 ? t0 : t0 + t2) + grow;
  double qy0 = (t3 < 0.0 ? t1 + t3 : t1) - grow;
  double qy1 = (t3 < 0.0 ? t1 : t1 + t3) + grow;
  int rc = (t[24] > 0.0f || t[25] > 0.0f || t[26] > 0.0f || t[27] > 0.0f);
  double cx0 = (double)t[16], cy0 = (double)t[17], cx1 = (double)t[18], cy1 = (double)t[19];
  if (!rc) {
    if (cx1 < cx0 || cy1 < cy0) return 1;
  } else {
    if (cx1 < cx0) cx1 = cx0;
    if (cy1 < cy0) cy1 = cy0;
  }
  double x0 = qx0 > cx0 - 2.0 ? qx0 : cx0 - 2.0;
  double x1 = qx1 < cx1 + 2.0 ? qx1 : cx1 + 2.0;
  double y0 = qy0 > cy0 - 2.0 ? qy0 : cy0 - 2.0;
  double y1 = qy1 < cy1 + 2.0 ? qy1 : cy1 + 2.0;
  if (x1 < x0 || y1 < y0) return 1;
  if (t[44] > 0.0f || t[45] > 0.0f || t[46] > 0.0f || t[47] > 0.0f) {
    double ox0 = (double)t[40], oy0 = (double)t[41];
    double ox1 = (double)t[42] > ox0 ? (double)t[42] : ox0;
    double oy1 = (double)t[43] > oy0 ? (double)t[43] : oy0;
    if (ox0 - 2.0 > x0) x0 = ox0 - 2.0;
    if (ox1 + 2.0 < x1) x1 = ox1 + 2.0;
    if (oy0 - 2.0 > y0) y0 = oy0 - 2.0;
    if (oy1 + 2.0 < y1) y1 = oy1 + 2.0;
    if (x1 < x0 || y1 < y0) return 1;
  }
  return 0;
}

MB_GROUPS_C void mb_host_group_set(int32_t id, const float *inst, const double *moves, int32_t n) {
  mb_host_group_drop(id);
  if (id <= 0 || n < 0) return;
  mb_group g = {id, n, (float *)malloc(sizeof(float) * MB_GROUP_INST * (size_t)(n > 0 ? n : 1)),
                (int32_t *)malloc(sizeof(int32_t) * (size_t)(n > 0 ? n : 1)), 0, 1, 0, -1e30, -1e30, -1e30, -1e30, 1,
                0.0, 0.0, 0.0, 0.0};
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
      g.all_cullable = 0;
      g.all_unclipped = 0;
    } else if (g.all_cullable) {
      double grow = 0.0;
      int has_rc = (e[24] > 0.0f || e[25] > 0.0f || e[26] > 0.0f || e[27] > 0.0f);
      int malformed_outer = has_rc &&
                            (e[40] != 0.0f || e[41] != 0.0f || e[42] != 0.0f || e[43] != 0.0f) &&
                            (e[44] == 0.0f && e[45] == 0.0f && e[46] == 0.0f && e[47] == 0.0f);
      if (mb_inst_cull_grow(e, &grow) && !malformed_outer &&
          isfinite(e[0]) && isfinite(e[1]) && isfinite(e[2]) && isfinite(e[3]) && isfinite(grow) &&
          isfinite(e[16]) && isfinite(e[17]) && isfinite(e[18]) && isfinite(e[19]) &&
          (!has_rc || (isfinite(e[40]) && isfinite(e[41])))) {
        if (has_rc) {
          g.has_round_clip = 1;
          g.all_unclipped = 0;
          int use_outer = !(e[40] == 0.0f && e[41] == 0.0f && e[42] == 0.0f && e[43] == 0.0f) &&
                          !(e[44] < 0.0f || e[45] < 0.0f || e[46] < 0.0f || e[47] < 0.0f);
          double a0 = (double)(use_outer ? e[40] : e[16]);
          double a1 = (double)(use_outer ? e[41] : e[17]);
          if (m & (use_outer ? 16 : 1)) {
            if (a0 > g.rc_mov_x0) g.rc_mov_x0 = a0;
          } else {
            if (a0 > g.rc_fix_x0) g.rc_fix_x0 = a0;
          }
          if (m & (use_outer ? 32 : 2)) {
            if (a1 > g.rc_mov_y0) g.rc_mov_y0 = a1;
          } else {
            if (a1 > g.rc_fix_y0) g.rc_fix_y0 = a1;
          }
        }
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
          int no_outer = (e[44] == 0.0f && e[45] == 0.0f && e[46] == 0.0f && e[47] == 0.0f);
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

// How far a group's cut may move a rounded clip's edge and leave its corners there round: half a point, as far as a
// list's row set on the device's pixels stands past its foot (damage/src/groups.pion clip_hair, the same).
#define MB_CLIP_HAIR 0.5
static inline int mb_clip_moved(double a, double b) { return a - b > MB_CLIP_HAIR + 1e-6 || b - a > MB_CLIP_HAIR + 1e-6; }

// Intersect a moved instance with a square viewport.
static void mb_group_rect_cut(float *e, float h0, float h1, float h2, float h3) {
  if ((e[24] == 0.0f && e[25] == 0.0f && e[26] == 0.0f && e[27] == 0.0f) ||
      (e[40] == 0.0f && e[41] == 0.0f && e[42] == 0.0f && e[43] == 0.0f) ||
      (e[44] < 0.0f || e[45] < 0.0f || e[46] < 0.0f || e[47] < 0.0f)) {
    // (a square clip, or a round one with no outer: it cut to it, a corner the cut moves square, as
    // ui/scene.pion's clamp_inst_clip; never it as its outer, which with no corner's radius is none)
    float m0 = e[16], m1 = e[17], m2 = e[18], m3 = e[19];
    if (e[16] < h0) e[16] = h0;
    if (e[17] < h1) e[17] = h1;
    if (e[18] > h2) e[18] = h2;
    if (e[19] > h3) e[19] = h3;
    // (by more than a hair: MB_CLIP_HAIR)
    int l = mb_clip_moved((double)e[16], (double)m0), t = mb_clip_moved((double)e[17], (double)m1);
    int r = mb_clip_moved((double)e[18], (double)m2), f = mb_clip_moved((double)e[19], (double)m3);
    if (l || t) e[24] = e[28] = 0.0f;
    if (r || t) e[25] = e[29] = 0.0f;
    if (r || f) e[26] = e[30] = 0.0f;
    if (l || f) e[27] = e[31] = 0.0f;
  } else {
    if (e[40] < h0) e[40] = h0;
    if (e[41] < h1) e[41] = h1;
    if (e[42] > h2) e[42] = h2;
    if (e[43] > h3) e[43] = h3;
  }
}

// Instance `e` of a group moved by (dx, dy) as its `moves` bits `m` say, its shapes' pieces `seg_by` on, cut to
// (h0, h1, h2, h3) where `cut`.
static void mb_group_inst_moved(float *e, int32_t m, float dx, float dy, float seg_by, int cut, float h0,
                                float h1, float h2, float h3) {
  e[0] += dx;
  e[1] += dy;
  if (e[5] == 11.0f) e[12] += seg_by;
  if (e[5] == 17.0f) {
    e[32] += dx; e[33] += dy;
    e[34] += dx; e[35] += dy;
    e[36] += dx; e[37] += dy;
    e[38] += dx; e[39] += dy;
  }
  if (m) {
    for (int j = 0; j < 4; j++) {
      float by = j % 2 == 0 ? dx : dy;
      if (m & (1 << j)) e[16 + j] += by;
      if (m & (1 << (4 + j))) e[40 + j] += by;
    }
    if (e[5] != 17.0f) {
      if (m & 256) {
        e[33] += dx;
        e[34] += dy;
      }
      // (where it fades out towards a cut, 52, 54 down and 56, 58 across: what holds it inside the group said, moved
      // with it: view_ride.pion's ride_moves, bits 9-12)
      for (int j = 0; j < 4; j++)
        if (m & (512 << j)) e[52 + 2 * j] += j < 2 ? dy : dx;
    }
  }
  if (cut) mb_group_rect_cut(e, h0, h1, h2, h3);
}

// A rounded group viewport stays in window coordinates. Expand child headers
// first, then intersect their moved instances with this viewport.
static int mb_group_round(const float *h) {
  for (int j = 0; j < 4; ++j)
    if (h[24 + j] > 0 || h[44 + j] > 0)
      return 1;
  return 0;
}

static int mb_group_outer_covers(const float *h) {
  for (int j = 0; j < 4; ++j) {
    double diff = (double)h[16 + j] - h[40 + j];
    if ((j < 2 && diff < -1e-6) || (j >= 2 && diff > 1e-6))
      return 0;
    if (h[24 + j] > 0) {
      int x = (j == 0 || j == 3) ? 0 : 2, y = j < 2 ? 1 : 3;
      if (fabs((double)h[16 + x] - h[40 + x]) >= 1e-6 || fabs((double)h[16 + y] - h[40 + y]) >= 1e-6 ||
          h[24 + j] != h[44 + j] || h[28 + j] != h[48 + j])
        return 0;
    }
  }
  return 1;
}

static void mb_group_round_cut(float *e, const float *h) {
  if (e[5] == 12)
    return;
  float old[4];
  memcpy(old, e + 16, sizeof old);
  for (int j = 0; j < 4; ++j) {
    if (j < 2 ? e[16 + j] < h[16 + j] : e[16 + j] > h[16 + j])
      e[16 + j] = h[16 + j];
  }
  if (e[18] <= e[16] || e[19] <= e[17]) {
    e[16] = e[17] = 0;
    e[18] = e[19] = -1;
    memset(e + 24, 0, 8 * sizeof(float));
    memset(e + 40, 0, 12 * sizeof(float));
    return;
  }
  int outer = 0;
  for (int j = 0; j < 4; ++j) {
    int xi = (j == 0 || j == 3) ? 0 : 2, yi = j < 2 ? 1 : 3;
    float x = e[16 + xi], y = e[16 + yi], r = h[24 + j];
    int own = !mb_clip_moved(x, old[xi]) && !mb_clip_moved(y, old[yi]);
    int parent = fabs((double)x - h[16 + xi]) < 1e-6 && fabs((double)y - h[16 + yi]) < 1e-6;
    if (parent && (!own || r > e[24 + j])) {
      e[24 + j] = r;
      e[28 + j] = h[28 + j];
    } else if (!own) {
      e[24 + j] = e[28 + j] = 0;
    }
    if (r > 0 && !parent) {
      float reach = r * (1.0f + 0.25f * h[28 + j]);
      if (fabsf(x - h[16 + xi]) < reach && fabsf(y - h[16 + yi]) < reach)
        outer = 1;
    }
  }
  for (int j = 0; j < 4; ++j)
    if (e[44 + j] < 0)
      return;
  double own = mb_gc_depth(e + 40, e + 44, e);
  double best = fmax(0.01, own);
  int from = own > 0.01 ? -2 : -1;
  if (outer) {
    double depth = mb_gc_depth(h + 16, h + 24, e);
    if (depth > best) {
      best = depth;
      from = 16;
    }
  }
  double beyond = mb_gc_depth(h + 40, h + 44, e);
  if (beyond > 0.01 && (beyond > best || (from == 16 && beyond >= best - 1e-6 && mb_group_outer_covers(h))))
    from = 40;
  if (from >= 0) {
    memcpy(e + 40, h + from, 4 * sizeof(float));
    memcpy(e + 44, h + (from == 16 ? 24 : 44), 8 * sizeof(float));
  } else if (from == -1)
    memset(e + 40, 0, 12 * sizeof(float));
}

typedef struct mb_group_clip_chain {
  const float *header;
  int round;
  const struct mb_group_clip_chain *parent;
} mb_group_clip_chain;

static inline void mb_group_round_cuts(float *e, const mb_group_clip_chain *clip) {
  for (; clip; clip = clip->parent) {
    const float *h = clip->header;
    if (clip->round)
      mb_group_round_cut(e, h);
    else
      mb_group_rect_cut(e, h[16], h[17], h[18], h[19]);
  }
}

// Instance `e` of a group (float32, as kept) into `o` as floats, moved and cut as mb_group_inst_moved says.
// Where `cull`, drops cullable off-clip instances (returning 0) when outside an active lens (`*lens_rem == 0`);
// updates `*lens_rem` when emitting a lens (`kind == 8`) or its children.
static int32_t mb_group_inst_emit(float *o, const float *e, int32_t m, float dx, float dy, float seg_by, int cut,
                                  float h0, float h1, float h2, float h3, int32_t *lens_rem, int cull, const mb_group_clip_chain *rounded) {
  double grow = 0.0;
  if (cull && *lens_rem == 0 && mb_inst_cull_grow(e, &grow)) {
    if (cut) {
      int rc = (e[24] > 0.0f || e[25] > 0.0f || e[26] > 0.0f || e[27] > 0.0f);
      int malformed_outer = rc &&
                            (e[40] != 0.0f || e[41] != 0.0f || e[42] != 0.0f || e[43] != 0.0f) &&
                            (e[44] == 0.0f && e[45] == 0.0f && e[46] == 0.0f && e[47] == 0.0f);
      if (!malformed_outer) {
        if (!rc && (h2 < h0 || h3 < h1)) return 0;
        int rc_in_h = 1;
        if (rc) {
          int use_outer = !(e[40] == 0.0f && e[41] == 0.0f && e[42] == 0.0f && e[43] == 0.0f) &&
                          !(e[44] < 0.0f || e[45] < 0.0f || e[46] < 0.0f || e[47] < 0.0f);
          double a0 = (double)(use_outer ? e[40] : e[16]) + ((m & (use_outer ? 16 : 1)) ? (double)dx : 0.0);
          double a1 = (double)(use_outer ? e[41] : e[17]) + ((m & (use_outer ? 32 : 2)) ? (double)dy : 0.0);
          rc_in_h = (a0 <= (double)h2 && a1 <= (double)h3);
        }
        if (rc_in_h && h2 >= h0 && h3 >= h1) {
          double e0 = (double)e[0], e1 = (double)e[1], e2 = (double)e[2], e3 = (double)e[3];
          double qx0 = (e2 < 0.0 ? e0 + e2 : e0) + (double)dx - grow;
          double qx1 = (e2 < 0.0 ? e0 : e0 + e2) + (double)dx + grow;
          double qy0 = (e3 < 0.0 ? e1 + e3 : e1) + (double)dy - grow;
          double qy1 = (e3 < 0.0 ? e1 : e1 + e3) + (double)dy + grow;
          if (qx1 < (double)h0 - 2.0 || qx0 > (double)h2 + 2.0 || qy1 < (double)h1 - 2.0 || qy0 > (double)h3 + 2.0) return 0;
        }
      }
    }
    memcpy(o, e, sizeof(float) * MB_GROUP_INST);
    mb_group_inst_moved(o, m, dx, dy, seg_by, cut, h0, h1, h2, h3);
    mb_group_round_cuts(o, rounded);
    if (mb_inst_clipped_out(o, grow)) return 0;
    return 1;
  }
  memcpy(o, e, sizeof(float) * MB_GROUP_INST);
  mb_group_inst_moved(o, m, dx, dy, seg_by, cut, h0, h1, h2, h3);
  mb_group_round_cuts(o, rounded);
  if (*lens_rem > 0) {
    (*lens_rem)--;
  } else if ((int)(o[5] + 0.5f) == 8) {
    int32_t cn = (int32_t)(o[12] + 0.5f);
    if (cn > 0) *lens_rem = cn;
  }
  return 1;
}

// Header `h`'s group drawn out into `d` as floats, `room` logical input slots at most (the header's own place and the
// room after it): each of its instances moved and cut as the header says, with cullable off-clip instances compacted
// out where `cull` (else each in its place, what it says past what it holds zeros). Writes the logical slots consumed
// from `room` into `*in_used` and returns the instances written.
static int32_t mb_group_out(float *d, int32_t room, const float *h, int32_t *lens_rem, int32_t *in_used, int depth,
                            int cull, const mb_group_clip_chain *rounded) {
  int32_t first = (int32_t)h[13], n = (int32_t)h[14];
  float dx = h[0], dy = h[1], seg_by = h[15];
  // (its clip, 16-19, where it says one: each of its instances cut to it as well, ui/view_ride.pion's inst_cut_to)
  float h0 = h[16], h1 = h[17], h2 = h[18], h3 = h[19];
  int cut = !(h0 == 0.0f && h1 == 0.0f && h2 == 0.0f && h3 == 0.0f);
  mb_group_clip_chain here = {h, mb_group_round(h), rounded};
  if (here.round) {
    rounded = &here;
    cut = 0;
  }
  if (n < 1) n = 1;
  if (n > room) n = room;
  // (headers no deeper than MB_GROUP_DEPTH: a group that comes round to itself ends there)
  mb_group *g = depth < MB_GROUP_DEPTH ? mb_group_find((int32_t)h[12]) : NULL;
  if (g && g->heads) {
    int32_t logical_w = 0, out_w = 0;
    for (int32_t i = 0; i < g->n && logical_w < n; i++) {
      const float *e = g->inst + (size_t)i * MB_GROUP_INST;
      if (e[5] == MB_GROUP_HEAD) {
        // (a header in it: moved with it, its pieces as far on again, its clip this one's where it says none, else as
        // much of both)
        float hv[MB_GROUP_INST];
        memcpy(hv, e, sizeof hv);
        hv[0] += dx;
        hv[1] += dy;
        hv[15] += seg_by;
        const mb_group_clip_chain *ancestors = rounded;
        if (cut && mb_group_round(hv)) {
          ancestors = &here;
        } else if (cut) {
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
        out_w += mb_group_out(d + (size_t)out_w * MB_GROUP_INST, n - logical_w, hv, lens_rem, &sub_in, depth + 1, cull, ancestors);
        logical_w += sub_in;
        continue;
      }
      out_w += mb_group_inst_emit(d + (size_t)out_w * MB_GROUP_INST, e, g->moves[i], dx, dy, seg_by, cut, h0, h1, h2,
                                  h3, lens_rem, cull, rounded);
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
  if (!g || first < 0 || first + n > g->n) {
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
  if (cull && rounded && *lens_rem == 0 && g->all_cullable) {
    const float *r = rounded->header;
    if (g->max_x + dx < r[16] - 2.0 || g->min_x + dx > r[18] + 2.0 ||
        g->max_y + dy < r[17] - 2.0 || g->min_y + dy > r[19] + 2.0) {
      *in_used = n;
      return 0;
    }
  }
  if (cull && *lens_rem == 0 && cut && g->all_cullable) {
    int rc_in_h = !g->has_round_clip ||
                  (g->rc_fix_x0 <= (double)h2 && g->rc_fix_y0 <= (double)h3 &&
                   g->rc_mov_x0 + (double)dx <= (double)h2 && g->rc_mov_y0 + (double)dy <= (double)h3);
    if ((!g->has_round_clip && (h2 < h0 || h3 < h1)) ||
        (rc_in_h && h2 >= h0 && h3 >= h1 &&
         (g->max_x + (double)dx < (double)h0 - 2.0 || g->min_x + (double)dx > (double)h2 + 2.0 ||
          g->max_y + (double)dy < (double)h1 - 2.0 || g->min_y + (double)dy > (double)h3 + 2.0))) {
      *in_used = n;
      return 0;
    }
    if (!rounded && g->all_unclipped &&
        g->min_x + (double)dx >= (double)h0 && g->max_x + (double)dx <= (double)h2 &&
        g->min_y + (double)dy >= (double)h1 && g->max_y + (double)dy <= (double)h3 &&
        g->min_x + (double)dx >= -1e5 && g->max_x + (double)dx <= 1e5 &&
        g->min_y + (double)dy >= -1e5 && g->max_y + (double)dy <= 1e5) {
      for (int32_t i = 0; i < n; i++) {
        float *o = d + (size_t)i * MB_GROUP_INST;
        memcpy(o, g->inst + (size_t)(first + i) * MB_GROUP_INST, sizeof(float) * MB_GROUP_INST);
        mb_group_inst_moved(o, g->moves[first + i], dx, dy, seg_by, cut, h0, h1, h2, h3);
      }
      *in_used = n;
      return n;
    }
  }
  int32_t out_w = 0;
  for (int32_t i = 0; i < n; i++)
    out_w += mb_group_inst_emit(d + (size_t)out_w * MB_GROUP_INST, g->inst + (size_t)(first + i) * MB_GROUP_INST,
                                g->moves[first + i], dx, dy, seg_by, cut, h0, h1, h2, h3, lens_rem, cull, rounded);
  *in_used = n;
  return out_w;
}

// The frame `buf` (`count` float32 instances) into `f` as floats (at most count * MB_GROUP_INST of them), each header
// drawn out in place; where `cull`, cullable off-clip instances compacted out. The instances written (always <= count).
static int32_t mb_groups_floats_as(float *f, const float *buf, int32_t count, int cull) {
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
    int32_t used = 0;
    out += mb_group_out(f + (size_t)out * MB_GROUP_INST, count - k, h, &lens_rem, &used, 0, cull, NULL);
    k += used;
  }
  return out;
}

// The frame as the renderers draw it: off-clip geometry compacted out, the count returned the one every pass after it
// (drawing, comparing with the last frame, drawing it again) takes.
static int32_t mb_groups_floats(float *f, const float *buf, int32_t count) { return mb_groups_floats_as(f, buf, count, 1); }

// The frame with every instance in its place (`count` of them: what is said past a group's end zeros), as the app's own
// damage::Groups draws it out (packages/damage/parity: the two the same to the bit).
static inline int32_t mb_groups_floats_all(float *f, const float *buf, int32_t count) {
  return mb_groups_floats_as(f, buf, count, 0);
}

#endif
