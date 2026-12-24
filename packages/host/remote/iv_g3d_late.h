// The pipelines of IV_OP_G3D_PIPELINE_LATE on the device: each compiled on another thread, then handed to the service.
//
// They have an executor to themselves, on the service's 3D device, that holds only what compiles: the one the service
// draws with has a pipeline once it can be drawn with, and until then nothing of it. `iv_late_key` ids are this
// executor's own, so one defined again under its id is another here.
//
// The thread that calls the service calls all of this. Another one only ever gets to iv_wake_now.
#ifndef IV_G3D_LATE_H
#define IV_G3D_LATE_H

#include "../native/gpu3d_exec.h"
#include "iv_gpu.h"

// ---- iv_gpu_device.wake ----

#if defined(_WIN32)
typedef SRWLOCK iv_wake_lock;
#define IV_WAKE_LOCK_INIT SRWLOCK_INIT
#define IV_WAKE_LOCK(l) AcquireSRWLockExclusive(l)
#define IV_WAKE_UNLOCK(l) ReleaseSRWLockExclusive(l)
#define IV_THREAD_LOCAL thread_local
#else
#include <pthread.h>
typedef pthread_mutex_t iv_wake_lock;
#define IV_WAKE_LOCK_INIT PTHREAD_MUTEX_INITIALIZER
#define IV_WAKE_LOCK(l) pthread_mutex_lock(l)
#define IV_WAKE_UNLOCK(l) pthread_mutex_unlock(l)
#define IV_THREAD_LOCAL __thread
#endif

static iv_wake_lock iv_wake_mutex = IV_WAKE_LOCK_INIT;
static void (*iv_wake_fn)(void *ctx);
static void *iv_wake_ctx;
static const iv_gpu *iv_wake_of;
// Set while this thread is in the embedder's callback: the service refuses it then.
static IV_THREAD_LOCAL int iv_in_wake;

static void iv_wake_begin(const iv_gpu *gpu, void (*fn)(void *ctx), void *ctx) {
  IV_WAKE_LOCK(&iv_wake_mutex);
  iv_wake_fn = fn;
  iv_wake_ctx = ctx;
  iv_wake_of = gpu;
  IV_WAKE_UNLOCK(&iv_wake_mutex);
}

// Waits for a call under way. No call for `gpu` begins after it.
static void iv_wake_end(const iv_gpu *gpu) {
  IV_WAKE_LOCK(&iv_wake_mutex);
  if (iv_wake_of == gpu) {
    iv_wake_fn = NULL;
    iv_wake_ctx = NULL;
    iv_wake_of = NULL;
  }
  IV_WAKE_UNLOCK(&iv_wake_mutex);
}

// A compile is over, on whichever thread ran it.
static void iv_wake_now(void) {
  IV_WAKE_LOCK(&iv_wake_mutex);
  if (iv_wake_fn) {
    iv_in_wake = 1;
    iv_wake_fn(iv_wake_ctx);
    iv_in_wake = 0;
  }
  IV_WAKE_UNLOCK(&iv_wake_mutex);
}

// ---- the pipelines ----

typedef struct {
  uint32_t id, len;
  uint64_t seq;  // of the op that defined it
  int32_t key;
  int64_t rc;  // what the bridge last said of its job, if that was a refusal or a failure, or 0
  uint8_t *desc;
} iv_late_pipe;

typedef struct {
  const mb_gpu3d_host_api *real;
  mb_gpu3d_host_api api;
  mb_gpu3d_exec exec;
  iv_late_pipe pipes[IV_MAX_G3D_PIPELINES];
  uint32_t n;
  int32_t last_key;
  int64_t rc;  // the same of the one iv_late_define was last given
} iv_late;

// One that is done: `handle` can be drawn with and is the caller's, or it is 0 and `rc` the reason if the bridge gave one.
// `desc` is the caller's to free.
typedef struct {
  uint32_t id, len;
  uint64_t seq;
  int64_t handle, rc;
  uint8_t *desc;
} iv_late_result;

// The one in a call of its executor: the bridge's functions are not told whose they are.
static iv_late *iv_late_now;

// What the bridge says of the job of `b`, which may be another one than the one asked about: the end of one job makes
// room for the next.
static void iv_late_said(const mb_gpu3d_batch *b, int64_t rc) {
  iv_late *l = iv_late_now;
  l->rc = rc < 0 ? rc : 0;
  for (uint32_t i = 0; i < l->n; ++i)
    if (l->pipes[i].key == b->ids[0]) l->pipes[i].rc = l->rc;
}

static int64_t iv_late_job_new(int64_t dev, const void *descs, int64_t len, char **err) {
  int64_t job = iv_late_now->real->pipeline_job_new(dev, descs, len, err);
  for (const mb_gpu3d_batch *b = iv_late_now->exec.batches; b; b = b->next)
    if (b->frame == descs) iv_late_said(b, job);
  return job;
}

static int iv_late_job_finish(int64_t dev, int64_t job, int64_t *out, int64_t cap, int32_t *failed_index, char **err) {
  int rc = iv_late_now->real->pipeline_job_finish(dev, job, out, cap, failed_index, err);
  for (const mb_gpu3d_batch *b = iv_late_now->exec.batches; b; b = b->next)
    if (b->run && b->run->job == job) iv_late_said(b, rc);
  return rc;
}

// 0: the bridge has no jobs. `main` is the executor the service draws with: this one is on its device, and is to be
// cleared before that is.
static int iv_late_begin(iv_late *l, const mb_gpu3d_host_api *real, const mb_gpu3d_exec *main,
                         int (*spawn)(void (*fn)(void *arg), void *arg)) {
  if (!mb_gpu3d_api_has_jobs(real)) return 0;
  l->real = real;
  memcpy(&l->api, real, sizeof l->api);
  l->api.struct_size = (uint32_t)sizeof l->api;
  l->api.pipeline_job_new = iv_late_job_new;
  l->api.pipeline_job_finish = iv_late_job_finish;
  l->exec.api = &l->api;
  l->exec.dev = main->dev;
  l->exec.backend = main->backend;
  l->exec.target_8bit_fmt = main->target_8bit_fmt;
  l->exec.ways.spawn = spawn;
  l->exec.ways.wake = iv_wake_now;
  return 1;
}

static iv_late_pipe *iv_late_find(iv_late *l, uint32_t id) {
  for (uint32_t i = 0; i < l->n; ++i)
    if (l->pipes[i].id == id) return &l->pipes[i];
  return NULL;
}

static void iv_late_forget(iv_late *l, iv_late_pipe *p) { *p = l->pipes[--l->n]; }

static void iv_late_drop(iv_late *l, uint32_t id) {
  iv_late_pipe *p = iv_late_find(l, id);
  if (!p) return;
  int32_t key = p->key;
  free(p->desc);
  iv_late_forget(l, p);
  iv_late_now = l;
  mb_gpu3d_exec_pipeline_destroy(&l->exec, key);
}

static void iv_late_clear(iv_late *l) {
  for (uint32_t i = 0; i < l->n; ++i) free(l->pipes[i].desc);
  l->n = 0;
  if (l->real) mb_gpu3d_exec_clear(&l->exec);
}

// 1: compiling, or waiting for its turn. 0: refused, `l->rc` says why if the bridge did.
//
// Nothing here is undone if the frame that carries the op is given up on: the op then comes again, with the same number,
// and finds its pipeline compiling already; so does a drop or a reset find it gone.
static int iv_late_define(iv_late *l, uint32_t id, uint64_t seq, const uint8_t *desc, uint32_t len) {
  iv_late_pipe *p = iv_late_find(l, id);
  if (p && p->len == len && memcmp(p->desc, desc, len) == 0) {
    p->seq = seq;
    return 1;
  }
  iv_late_drop(l, id);
  l->rc = 0;
  if (l->n >= IV_MAX_G3D_PIPELINES) return 0;
  uint8_t *copy = (uint8_t *)malloc(len);
  if (!copy) return 0;
  memcpy(copy, desc, len);
  int32_t key = l->last_key == INT32_MAX ? 1 : l->last_key + 1;
  l->last_key = key;
  iv_late_now = l;
  if (!mb_gpu3d_exec_pipeline_start(&l->exec, key, desc, (int64_t)len)) {
    free(copy);
    return 0;
  }
  p = &l->pipes[l->n++];
  p->id = id;
  p->len = len;
  p->seq = seq;
  p->key = key;
  p->rc = 0;
  p->desc = copy;
  return 1;
}

// The next one from `*at` on that is done, of those defined up to op `upto`. 0: no more.
static int iv_late_next(iv_late *l, uint32_t *at, uint64_t upto, iv_late_result *out) {
  iv_late_now = l;
  while (*at < l->n) {
    iv_late_pipe *p = &l->pipes[*at];
    if (p->seq > upto) {
      ++*at;
      continue;
    }
    int status = mb_gpu3d_exec_pipeline_status(&l->exec, p->key);
    if (status == 0) {
      ++*at;
      continue;
    }
    int64_t handle = status > 0 ? mb_gpu3d_map_del(&l->exec.pipelines, p->key) : 0;
    out->id = p->id;
    out->len = p->len;
    out->seq = p->seq;
    out->handle = handle;
    out->rc = handle > 0 ? 0 : p->rc;
    out->desc = p->desc;
    iv_late_forget(l, p);
    return 1;
  }
  return 0;
}

#endif
