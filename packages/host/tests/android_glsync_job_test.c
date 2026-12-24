#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "android_glsync_job.h"

typedef struct {
  int32_t *ids;
  uint8_t *data;
  size_t len;
} Fake3dIn;

static void fake3d_free(void *ptr) {
  Fake3dIn *f = (Fake3dIn *)ptr;
  if (!f) return;
  free(f->ids);
  free(f->data);
  free(f);
}

static void test_deep_copy_ownership(void) {
  double uniforms[] = {1.5, -2.5, 3.0};
  int32_t tex_ids[] = {11, 22};
  MBGlSyncShaderArgs *sa = mb_glsync_shader_args_clone(7, 64, 32, uniforms, 3, tex_ids, 2, 1);
  assert(sa != NULL);
  memset(uniforms, 0, sizeof uniforms);
  memset(tex_ids, 0, sizeof tex_ids);
  assert(sa->target_layer_id == 7 && sa->n_uniforms == 3 && sa->uniforms[1] == -2.5);
  assert(sa->n_tex == 2 && sa->tex_ids[0] == 11 && sa->tex_ids[1] == 22);
  mb_glsync_shader_args_free(sa);

  // Reject negative counts / NULL pointers cleanly.
  assert(!mb_glsync_shader_args_clone(1, 8, 8, NULL, 2, NULL, 0, 0));
  assert(!mb_glsync_shader_args_clone(1, 8, 8, NULL, -1, NULL, 0, 0));

  float verts[] = {0, 1, 2, 3, 4, 5, 6, 7};
  int32_t indices[] = {0, 1, 0};
  float cmds[24];
  for (int i = 0; i < 24; i++) cmds[i] = (float)i;
  MBGlSyncMeshArgs *ma = mb_glsync_mesh_args_clone(16, 16, 1, verts, 2, indices, 3, cmds, 1);
  assert(ma != NULL);
  memset(verts, 0, sizeof verts);
  memset(indices, 0, sizeof indices);
  memset(cmds, 0, sizeof cmds);
  assert(ma->verts[7] == 7.0f && ma->indices[1] == 1 && ma->cmds[23] == 23.0f);
  mb_glsync_mesh_args_free(ma);

  assert(!mb_glsync_mesh_args_clone(8, 8, 0, NULL, 1, NULL, 0, NULL, 0));

  // Verify shader source string clone.
  char src[] = "vec4 invar_frag(vec2 uv){return vec4(uv,0,1);}";
  char *dup = mb_glsync_strdup(src);
  assert(dup != NULL);
  memset(src, 'x', sizeof(src) - 1);
  assert(strcmp(dup, "vec4 invar_frag(vec2 uv){return vec4(uv,0,1);}") == 0);
  free(dup);
}

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  int gl_entered;
  int release_gl;
  int gl_finished;
  MBGlSyncJob *job;
} StallCtx;

static void *stall_gl_thread(void *arg) {
  StallCtx *ctx = (StallCtx *)arg;
  MBGlSyncJob *j = ctx->job;
  pthread_mutex_lock(&ctx->mu);
  ctx->gl_entered = 1;
  pthread_cond_broadcast(&ctx->cv);
  while (!ctx->release_gl) pthread_cond_wait(&ctx->cv, &ctx->mu);
  pthread_mutex_unlock(&ctx->mu);

  // Simulate slow GL work writing to owned_out after waiter already cancelled and freed caller stack memory.
  uint8_t *dst = (uint8_t *)j->owned_out;
  memset(dst, 0x5a, j->owned_out_len);
  j->result = (int32_t)j->owned_out_len;
  mb_glsync_job_release(j);

  pthread_mutex_lock(&ctx->mu);
  ctx->gl_finished = 1;
  pthread_cond_broadcast(&ctx->cv);
  pthread_mutex_unlock(&ctx->mu);
  return NULL;
}

static void test_abort_while_gl_running_owns_memory(void) {
  StallCtx ctx;
  memset(&ctx, 0, sizeof ctx);
  pthread_mutex_init(&ctx.mu, NULL);
  pthread_cond_init(&ctx.cv, NULL);

  Fake3dIn *in = (Fake3dIn *)calloc(1, sizeof *in);
  assert(in != NULL);
  in->ids = (int32_t *)malloc(2 * sizeof(int32_t));
  in->data = (uint8_t *)malloc(64);
  assert(in->ids && in->data);
  in->ids[0] = 3;
  in->ids[1] = 4;
  memset(in->data, 0x33, 64);
  in->len = 64;

  MBGlSyncJob *job = mb_glsync_job_new(12, 0, 0, 0, 0, 0, 0, 0, 0, 16, 16, in, fake3d_free, 1024);
  assert(job != NULL);
  ctx.job = job;

  pthread_t th;
  assert(pthread_create(&th, NULL, stall_gl_thread, &ctx) == 0);

  pthread_mutex_lock(&ctx.mu);
  while (!ctx.gl_entered) pthread_cond_wait(&ctx.cv, &ctx.mu);
  pthread_mutex_unlock(&ctx.mu);

  // Caller aborts, frees its own output buffer immediately, and drops its ref while GL is still blocked.
  uint8_t *caller_out = (uint8_t *)malloc(1024);
  assert(caller_out != NULL);
  memset(caller_out, 0xee, 1024);
  (void)mb_glsync_job_try_cancel(job);
  mb_glsync_job_release(job);
  free(caller_out);

  // Release GL worker: it writes only to job->owned_out and frees the job when dropping the last ref.
  pthread_mutex_lock(&ctx.mu);
  ctx.release_gl = 1;
  pthread_cond_broadcast(&ctx.cv);
  while (!ctx.gl_finished) pthread_cond_wait(&ctx.cv, &ctx.mu);
  pthread_mutex_unlock(&ctx.mu);
  assert(pthread_join(th, NULL) == 0);

  pthread_cond_destroy(&ctx.cv);
  pthread_mutex_destroy(&ctx.mu);
}

static void test_completed_and_not_enqueued(void) {
  MBGlSyncJob *j1 = mb_glsync_job_new(9, 1, 16, 0, 0, 0, 0, 0, 0, 0, 0, NULL, NULL, 16);
  assert(j1 != NULL && !mb_glsync_job_started(j1));
  assert(mb_glsync_job_try_start(j1) == 1);
  assert(mb_glsync_job_started(j1));
  assert(mb_glsync_job_try_cancel(j1) == 0 && !mb_glsync_job_cancelled(j1));
  memset(j1->owned_out, 0x7c, 16);
  j1->result = 8;
  mb_glsync_job_release(j1);  // GL drops its ref
  uint8_t out[16] = {0};
  mb_glsync_job_copy_out(j1, out, 1, 0);
  assert(out[0] == 0x7c && out[7] == 0x7c && out[8] == 0);
  mb_glsync_job_release(j1);  // waiter drops its ref

  // Fixed-size copy-out (kinds 1, 2, 12 COUNTS/MEMORY).
  MBGlSyncJob *jf = mb_glsync_job_new(1, 0, 0, 0, 0, 0, 0, 0, 0, 2, 2, NULL, NULL, 16);
  assert(jf != NULL);
  memset(jf->owned_out, 0x42, 16);
  jf->result = 1;
  uint8_t px[16] = {0};
  mb_glsync_job_copy_out(jf, px, 0, 0);
  assert(px[0] == 0x42 && px[15] == 0x42);
  mb_glsync_job_release(jf);
  mb_glsync_job_release(jf);

  // NUL-terminated varlen copy-out (kind 12 G3_NAME).
  MBGlSyncJob *jn = mb_glsync_job_new(12, 0, 0, 0, 0, 0, 0, 0, 0, 16, 0, NULL, NULL, 16);
  assert(jn != NULL);
  memcpy(jn->owned_out, "gles3", 6);
  jn->result = 5;
  char name[16];
  memset(name, 'z', sizeof name);
  mb_glsync_job_copy_out(jn, name, 1, 1);
  assert(strcmp(name, "gles3") == 0);
  mb_glsync_job_release(jn);
  mb_glsync_job_release(jn);

  // Not enqueued: caller drops both refs cleanly.
  MBGlSyncJob *j2 = mb_glsync_job_new(7, 5, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL, NULL, 0);
  assert(j2 != NULL);
  assert(mb_glsync_job_try_cancel(j2) == 1);
  assert(mb_glsync_job_cancelled(j2) && mb_glsync_job_try_start(j2) == 0 && !mb_glsync_job_started(j2));
  mb_glsync_job_release(j2);
  mb_glsync_job_release(j2);
}

static MBGlSyncJob *wait_job(int kind, int id) {
  return mb_glsync_job_new(kind, id, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL, NULL, 0);
}

static void drop_both(MBGlSyncJob *j) {
  mb_glsync_job_release(j);
  mb_glsync_job_release(j);
}

static void test_wait_record(void) {
  static MBGlSyncWait w;
  MBGlSyncWaiting now;
  char line[200];
  assert(!mb_glsync_wait_read(&w, &now) && !mb_glsync_wait_line(&w, 0, line, sizeof line));

  MBGlSyncJob *a = wait_job(8, -7), *b = wait_job(12, 0);
  mb_glsync_wait_begin(&w, a, 1000000);
  assert(mb_glsync_wait_read(&w, &now));
  assert(now.kind == 8 && now.id == -7 && now.phase == MB_GLSYNC_WAIT_QUEUED && now.since_ns == 1000000);
  assert(mb_glsync_wait_line(&w, 1235000000, line, sizeof line));
  assert(!strcmp(line, "HANG now: waiting for gl_sync kind=8 (shader_run) id=-7 for 1234 ms, GL thread has not begun it"));

  // A clock read before the wait began: 0, never below.
  assert(mb_glsync_wait_line(&w, -50000000, line, sizeof line) && strstr(line, " for 0 ms,"));

  // A second waiter neither takes the first's record nor ends it.
  mb_glsync_wait_begin(&w, b, 5000000);
  assert(b->wait == 0);
  mb_glsync_wait_phase(&w, b, MB_GLSYNC_WAIT_BEGAN);
  mb_glsync_wait_end(&w, b->wait);
  assert(mb_glsync_wait_read(&w, &now) && now.kind == 8 && now.phase == MB_GLSYNC_WAIT_QUEUED);

  mb_glsync_wait_phase(&w, a, MB_GLSYNC_WAIT_BEGAN);
  assert(mb_glsync_wait_read(&w, &now) && now.phase == MB_GLSYNC_WAIT_BEGAN && now.since_ns == 1000000);
  mb_glsync_wait_phase(&w, a, MB_GLSYNC_WAIT_RUNNING);
  assert(mb_glsync_wait_read(&w, &now) && now.phase == MB_GLSYNC_WAIT_RUNNING);
  mb_glsync_wait_end(&w, a->wait);
  assert(!mb_glsync_wait_read(&w, &now));

  // The GL thread takes up a job its waiter gave up on, another of the same kind and id waited for: nothing changes.
  MBGlSyncJob *late = wait_job(8, 3), *next = wait_job(8, 3);
  mb_glsync_wait_begin(&w, late, 1);
  mb_glsync_wait_end(&w, late->wait);
  mb_glsync_wait_phase(&w, late, MB_GLSYNC_WAIT_BEGAN);
  assert(!mb_glsync_wait_read(&w, &now));
  mb_glsync_wait_begin(&w, next, 2);
  mb_glsync_wait_phase(&w, late, MB_GLSYNC_WAIT_BEGAN);
  assert(mb_glsync_wait_read(&w, &now) && now.phase == MB_GLSYNC_WAIT_QUEUED && now.since_ns == 2);
  mb_glsync_wait_end(&w, next->wait);
  drop_both(a);
  drop_both(b);
  drop_both(late);
  drop_both(next);
}

// Read by another thread as waits come and go: what it reads is always of one wait (since_ns made from kind and id).
static MBGlSyncWait raced;
static atomic_int raced_over;

static void *read_waits(void *arg) {
  (void)arg;
  while (!atomic_load(&raced_over)) {
    MBGlSyncWaiting now;
    if (!mb_glsync_wait_read(&raced, &now)) continue;
    assert(now.since_ns == (int64_t)now.kind * 1000000 + now.id);
    assert(now.phase >= MB_GLSYNC_WAIT_QUEUED && now.phase <= MB_GLSYNC_WAIT_RUNNING);
  }
  return NULL;
}

static void *make_waits(void *arg) {
  int kind = (int)(intptr_t)arg;
  MBGlSyncJob *j = wait_job(kind, 0);
  for (int i = 0; i < 100000; i++) {
    j->id = i;
    mb_glsync_wait_begin(&raced, j, (int64_t)kind * 1000000 + i);
    mb_glsync_wait_phase(&raced, j, MB_GLSYNC_WAIT_BEGAN);
    mb_glsync_wait_phase(&raced, j, MB_GLSYNC_WAIT_RUNNING);
    mb_glsync_wait_end(&raced, j->wait);
  }
  drop_both(j);
  return NULL;
}

static void test_wait_read_while_changing(void) {
  pthread_t reader, one, two;
  assert(pthread_create(&reader, NULL, read_waits, NULL) == 0);
  assert(pthread_create(&one, NULL, make_waits, (void *)(intptr_t)8) == 0);
  assert(pthread_create(&two, NULL, make_waits, (void *)(intptr_t)12) == 0);
  assert(pthread_join(one, NULL) == 0 && pthread_join(two, NULL) == 0);
  atomic_store(&raced_over, 1);
  assert(pthread_join(reader, NULL) == 0);
  MBGlSyncWaiting now;
  assert(!mb_glsync_wait_read(&raced, &now));
}

int main(void) {
  test_wait_record();
  test_wait_read_while_changing();
  test_deep_copy_ownership();
  test_abort_while_gl_running_owns_memory();
  test_completed_and_not_enqueued();
  puts("android_glsync_job_test: OK");
  return 0;
}
