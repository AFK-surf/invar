#ifndef MB_ANDROID_GLSYNC_JOB_H
#define MB_ANDROID_GLSYNC_JOB_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Per-call owned job for Android's synchronous GL requests (readbacks, queries, and low-frequency
// calls that still wait for a result). Replaces the single global `sync_ask` struct so an aborted
// or timed-out waiter never leaves the GL thread touching caller stack or output memory.
// Pure C11 with no JNI/GL dependencies so standalone Linux tests can run under ASan/TSan.
typedef struct MBGlSyncShaderArgs {
  int32_t target_layer_id, pw, ph, n_uniforms, n_tex, flags;
  double *uniforms;
  int32_t *tex_ids;
} MBGlSyncShaderArgs;

typedef struct MBGlSyncMeshArgs {
  int32_t pw, ph, clear;
  int32_t n_verts, n_indices, n_cmds;
  float *verts;
  int32_t *indices;
  float *cmds;
} MBGlSyncMeshArgs;

enum {
  MB_GLSYNC_PENDING = 0,
  MB_GLSYNC_STARTED = 1,
  MB_GLSYNC_CANCELLED = 2,
};

typedef struct MBGlSyncJob {
  atomic_int refs;
  atomic_int state;  // Single CAS transition: PENDING -> STARTED or PENDING -> CANCELLED.
  int kind, id;
  int32_t count, x, y, w, h;
  double r, g, b, scale;
  void *owned_in;
  void (*free_in)(void *p);
  void *owned_out;
  size_t owned_out_len;
  int32_t result;
} MBGlSyncJob;

static inline void *mb_glsync_memdup(const void *src, size_t n) {
  if (!n) return NULL;
  if (!src) return NULL;
  void *p = malloc(n);
  if (p) memcpy(p, src, n);
  return p;
}

static inline char *mb_glsync_strdup(const char *s) {
  if (!s) return NULL;
  size_t n = strlen(s) + 1u;
  char *p = (char *)malloc(n);
  if (p) memcpy(p, s, n);
  return p;
}

static inline void mb_glsync_shader_args_free(void *ptr) {
  MBGlSyncShaderArgs *a = (MBGlSyncShaderArgs *)ptr;
  if (!a) return;
  free(a->uniforms);
  free(a->tex_ids);
  free(a);
}

static inline MBGlSyncShaderArgs *mb_glsync_shader_args_clone(
    int32_t target_layer_id, int32_t pw, int32_t ph,
    const double *uniforms, int32_t n_uniforms,
    const int32_t *tex_ids, int32_t n_tex, int32_t flags) {
  if (n_uniforms < 0 || (n_uniforms > 0 && !uniforms)) return NULL;
  if (n_tex < 0 || (n_tex > 0 && !tex_ids)) return NULL;
  int32_t nu = n_uniforms > 64 ? 64 : n_uniforms;
  int32_t nt = n_tex > 4 ? 4 : n_tex;
  MBGlSyncShaderArgs *a = (MBGlSyncShaderArgs *)calloc(1, sizeof *a);
  if (!a) return NULL;
  a->target_layer_id = target_layer_id;
  a->pw = pw;
  a->ph = ph;
  a->n_uniforms = nu;
  a->n_tex = nt;
  a->flags = flags;
  if (nu > 0) {
    a->uniforms = (double *)mb_glsync_memdup(uniforms, (size_t)nu * sizeof(double));
    if (!a->uniforms) {
      mb_glsync_shader_args_free(a);
      return NULL;
    }
  }
  if (nt > 0) {
    a->tex_ids = (int32_t *)mb_glsync_memdup(tex_ids, (size_t)nt * sizeof(int32_t));
    if (!a->tex_ids) {
      mb_glsync_shader_args_free(a);
      return NULL;
    }
  }
  return a;
}

static inline void mb_glsync_mesh_args_free(void *ptr) {
  MBGlSyncMeshArgs *a = (MBGlSyncMeshArgs *)ptr;
  if (!a) return;
  free(a->verts);
  free(a->indices);
  free(a->cmds);
  free(a);
}

static inline MBGlSyncMeshArgs *mb_glsync_mesh_args_clone(
    int32_t pw, int32_t ph, int32_t clear,
    const float *verts, int32_t n_verts,
    const int32_t *indices, int32_t n_indices,
    const float *cmds, int32_t n_cmds) {
  if (n_verts < 0 || n_indices < 0 || n_cmds < 0) return NULL;
  if ((n_verts > 0 && !verts) || (n_indices > 0 && !indices) || (n_cmds > 0 && !cmds)) return NULL;
  if ((size_t)n_verts > SIZE_MAX / (4u * sizeof(float))) return NULL;
  if ((size_t)n_indices > SIZE_MAX / sizeof(int32_t)) return NULL;
  if ((size_t)n_cmds > SIZE_MAX / (24u * sizeof(float))) return NULL;
  MBGlSyncMeshArgs *a = (MBGlSyncMeshArgs *)calloc(1, sizeof *a);
  if (!a) return NULL;
  a->pw = pw;
  a->ph = ph;
  a->clear = clear;
  a->n_verts = n_verts;
  a->n_indices = n_indices;
  a->n_cmds = n_cmds;
  if (n_verts > 0) {
    a->verts = (float *)mb_glsync_memdup(verts, (size_t)n_verts * 4u * sizeof(float));
    if (!a->verts) {
      mb_glsync_mesh_args_free(a);
      return NULL;
    }
  }
  if (n_indices > 0) {
    a->indices = (int32_t *)mb_glsync_memdup(indices, (size_t)n_indices * sizeof(int32_t));
    if (!a->indices) {
      mb_glsync_mesh_args_free(a);
      return NULL;
    }
  }
  if (n_cmds > 0) {
    a->cmds = (float *)mb_glsync_memdup(cmds, (size_t)n_cmds * 24u * sizeof(float));
    if (!a->cmds) {
      mb_glsync_mesh_args_free(a);
      return NULL;
    }
  }
  return a;
}

static inline MBGlSyncJob *mb_glsync_job_new(int kind, int id, int32_t count,
                                             double r, double g, double b, double scale,
                                             int32_t x, int32_t y, int32_t w, int32_t h,
                                             void *owned_in, void (*free_in)(void *),
                                             size_t out_len) {
  MBGlSyncJob *j = (MBGlSyncJob *)calloc(1, sizeof *j);
  if (!j) {
    if (free_in) free_in(owned_in);
    return NULL;
  }
  if (out_len > 0) {
    j->owned_out = calloc(1, out_len);
    if (!j->owned_out) {
      if (free_in) free_in(owned_in);
      free(j);
      return NULL;
    }
  }
  atomic_init(&j->refs, 2);
  atomic_init(&j->state, MB_GLSYNC_PENDING);
  j->kind = kind;
  j->id = id;
  j->count = count;
  j->r = r;
  j->g = g;
  j->b = b;
  j->scale = scale;
  j->x = x;
  j->y = y;
  j->w = w;
  j->h = h;
  j->owned_in = owned_in;
  j->free_in = free_in;
  j->owned_out_len = out_len;
  return j;
}

static inline int mb_glsync_job_try_start(MBGlSyncJob *j) {
  if (!j) return 0;
  int expected = MB_GLSYNC_PENDING;
  return atomic_compare_exchange_strong_explicit(
      &j->state, &expected, MB_GLSYNC_STARTED, memory_order_acq_rel, memory_order_acquire);
}

static inline int mb_glsync_job_started(const MBGlSyncJob *j) {
  return j && atomic_load_explicit(&j->state, memory_order_acquire) == MB_GLSYNC_STARTED;
}

static inline int mb_glsync_job_try_cancel(MBGlSyncJob *j) {
  if (!j) return 0;
  int expected = MB_GLSYNC_PENDING;
  return atomic_compare_exchange_strong_explicit(
      &j->state, &expected, MB_GLSYNC_CANCELLED, memory_order_acq_rel, memory_order_acquire);
}

static inline int mb_glsync_job_cancelled(const MBGlSyncJob *j) {
  return !j || atomic_load_explicit(&j->state, memory_order_acquire) == MB_GLSYNC_CANCELLED;
}

static inline void mb_glsync_job_copy_out(const MBGlSyncJob *j, void *caller_out,
                                          int is_varlen_result, int is_nul_terminated) {
  if (!j || !caller_out || !j->owned_out || !j->owned_out_len) return;
  if (is_varlen_result) {
    if (j->result > 0) {
      size_t n = (size_t)j->result + (is_nul_terminated ? 1u : 0u);
      if (n > j->owned_out_len) n = j->owned_out_len;
      memcpy(caller_out, j->owned_out, n);
    }
    return;
  }
  if (j->result) memcpy(caller_out, j->owned_out, j->owned_out_len);
}

static inline void mb_glsync_job_release(MBGlSyncJob *j) {
  if (!j) return;
  if (atomic_fetch_sub_explicit(&j->refs, 1, memory_order_acq_rel) == 1) {
    if (j->free_in) j->free_in(j->owned_in);
    free(j->owned_out);
    free(j);
  }
}

#endif
