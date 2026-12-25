#ifndef MB_ANDROID_GLSYNC_JOB_H
#define MB_ANDROID_GLSYNC_JOB_H

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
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
  uint64_t wait;                 // Its word in the wait record below (0: not recorded). Set before it is queued.
  _Atomic(int64_t) began_ns;     // When the GL thread took it up (0: not yet).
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
  atomic_init(&j->began_ns, 0);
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

// ---- What the app's thread is waiting on the GL thread for, readable from any thread meanwhile ----
//
// Diagnostics only: nothing waits on it or decides by it. One static record, no lock, no allocation. The word says
// kind (bits 56-63), phase (48-55), a call's number (32-47) and id (0-31); 0: nobody waits. A second thread waiting at
// the same time is not recorded (the first one's record stands).
enum {
  MB_GLSYNC_WAIT_WRITING = 0,  // being filled in: read as nobody
  MB_GLSYNC_WAIT_QUEUED = 1,   // the GL thread has not taken it up
  MB_GLSYNC_WAIT_BEGAN = 2,    // it has: at the frame, glyphs, images and layer ops that go before the job
  MB_GLSYNC_WAIT_RUNNING = 3,  // at the job itself
};
#define MB_GLSYNC_WAIT_PHASE(p) ((uint64_t)(p) << 48)
#define MB_GLSYNC_WAIT_PHASE_MASK MB_GLSYNC_WAIT_PHASE(0xff)

typedef struct MBGlSyncWait {
  _Atomic(uint64_t) word;
  _Atomic(int64_t) since_ns;
  _Atomic(uint32_t) calls;
} MBGlSyncWait;

typedef struct MBGlSyncWaiting {
  int kind, id, phase;
  int64_t since_ns;
} MBGlSyncWaiting;

// (the waiting thread, before the job is queued)
static inline void mb_glsync_wait_begin(MBGlSyncWait *w, MBGlSyncJob *j, int64_t now_ns) {
  uint32_t call = atomic_fetch_add_explicit(&w->calls, 1, memory_order_relaxed) & 0xffffu;
  uint64_t key = (uint64_t)(uint8_t)j->kind << 56 | (uint64_t)call << 32 | (uint32_t)j->id;
  uint64_t none = 0;
  j->wait = 0;
  if (!key || !atomic_compare_exchange_strong_explicit(&w->word, &none, key, memory_order_acq_rel,
                                                       memory_order_relaxed)) return;
  j->wait = key;
  atomic_store_explicit(&w->since_ns, now_ns, memory_order_release);
  atomic_store_explicit(&w->word, key | MB_GLSYNC_WAIT_PHASE(MB_GLSYNC_WAIT_QUEUED), memory_order_release);
}

// (the GL thread; a job its waiter gave up on changes nothing: the word is another's or 0 by then)
static inline void mb_glsync_wait_phase(MBGlSyncWait *w, const MBGlSyncJob *j, int phase) {
  if (!j->wait) return;
  uint64_t was = j->wait | MB_GLSYNC_WAIT_PHASE(phase - 1);
  (void)atomic_compare_exchange_strong_explicit(&w->word, &was, j->wait | MB_GLSYNC_WAIT_PHASE(phase),
                                                memory_order_acq_rel, memory_order_relaxed);
}

// (the waiting thread, its wait over; `key`: the job's `wait`)
static inline void mb_glsync_wait_end(MBGlSyncWait *w, uint64_t key) {
  if (key) atomic_store_explicit(&w->word, 0, memory_order_release);
}

// Any thread: 1 and what is waited for, or 0. The word read again after the time, so the two are of one wait.
static inline int mb_glsync_wait_read(MBGlSyncWait *w, MBGlSyncWaiting *out) {
  uint64_t a = atomic_load_explicit(&w->word, memory_order_acquire);
  if (!(a & MB_GLSYNC_WAIT_PHASE_MASK)) return 0;
  int64_t since = atomic_load_explicit(&w->since_ns, memory_order_acquire);
  uint64_t b = atomic_load_explicit(&w->word, memory_order_acquire);
  if ((a ^ b) & ~MB_GLSYNC_WAIT_PHASE_MASK) return 0;
  out->kind = (int)(b >> 56);
  out->phase = (int)(b >> 48 & 0xff);
  out->id = (int)(uint32_t)b;
  out->since_ns = since;
  return 1;
}

static inline const char *mb_glsync_kind_name(int kind) {
  switch (kind) {
    case 1: return "drawn_pixels";
    case 2: return "render_pixels";
    case 3: return "image_pixels";
    case 6: return "shader_create";
    case 7: return "shader_destroy";
    case 8: return "shader_run";
    case 9: return "layer_read";
    case 10: return "mesh_draw";
    case 11: return "layer_upload";
    case 12: return "gpu3d";
  }
  return "?";
}

// The wait under way as one line for a report; 0 and nothing written where nobody waits.
static inline int mb_glsync_wait_line(MBGlSyncWait *w, int64_t now_ns, char *out, size_t cap) {
  MBGlSyncWaiting now;
  if (!mb_glsync_wait_read(w, &now)) return 0;
  // (`now_ns` taken before the record is read: a wait may have begun in between)
  int64_t waited = now_ns > now.since_ns ? now_ns - now.since_ns : 0;
  snprintf(out, cap, "HANG now: waiting for gl_sync kind=%d (%s) id=%d for %lld ms, GL thread %s", now.kind,
           mb_glsync_kind_name(now.kind), now.id, (long long)(waited / 1000000),
           now.phase == MB_GLSYNC_WAIT_QUEUED  ? "has not begun it"
           : now.phase == MB_GLSYNC_WAIT_BEGAN ? "began: at the work queued before it"
                                               : "began: running it");
  return 1;
}

#endif
