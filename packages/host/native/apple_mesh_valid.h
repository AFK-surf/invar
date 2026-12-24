// Pure-C standalone mesh_draw_batch argument validator shared between
// packages/host/native/apple_render.m and packages/host_remote/tests/reliability.m.
#ifndef APPLE_MESH_VALID_H
#define APPLE_MESH_VALID_H
#include <stddef.h>
#include <stdint.h>

static inline int apple_mesh_f32_exact_int(float f, int32_t *out) {
  if (!(f == f) || f < -16777216.0f || f >= 16777216.0f) return 0;
  int32_t v = (int32_t)f;
  if ((float)v != f) return 0;
  *out = v;
  return 1;
}

static inline int apple_mesh_validate_standalone(int32_t layer_tex_base,
                                                 int32_t target_layer_id, int32_t phys_w, int32_t phys_h,
                                                 const float *verts, int32_t n_verts,
                                                 const int32_t *indices, int32_t n_indices,
                                                 const float *cmds, int32_t n_cmds) {
  if (target_layer_id <= 0 || phys_w <= 0 || phys_h <= 0) return 0;
  if (n_verts < 0 || n_indices < 0 || n_cmds < 0) return 0;
  if (n_verts > 0 && !verts) return 0;
  if (n_indices > 0 && !indices) return 0;
  if (n_cmds > 0 && !cmds) return 0;
  int32_t target_tid = layer_tex_base + target_layer_id;
  for (int32_t i = 0; i < n_cmds; i++) {
    const float *c = cmds + (size_t)i * 24;
    int32_t io = 0, ic = 0, bv = 0, t0 = 0, t1 = 0, bm = 0, sm = 0;
    if (!apple_mesh_f32_exact_int(c[0], &io) || !apple_mesh_f32_exact_int(c[1], &ic) ||
        !apple_mesh_f32_exact_int(c[2], &bv) || !apple_mesh_f32_exact_int(c[3], &t0) ||
        !apple_mesh_f32_exact_int(c[4], &t1) || !apple_mesh_f32_exact_int(c[5], &bm) ||
        !apple_mesh_f32_exact_int(c[6], &sm)) return 0;
    if (t0 == target_tid || t1 == target_tid || t0 >= 16777216 || t1 >= 16777216) return 0;
    if (bm < 0 || bm > 6 || sm < 0 || sm > 2) return 0;
    if (ic < 3 || io < 0 || ic > n_indices - io || bv < 0 || bv >= n_verts) return 0;
    int32_t max_rel = n_verts - bv;
    for (int32_t k = 0; k < ic; k++) {
      int32_t idx = indices[io + k];
      if (idx < 0 || idx >= max_rel) return 0;
    }
  }
  return 1;
}

#endif
