#include <assert.h>
#include <stdio.h>
#include "layer_op_queue.h"

static void render(MBLayerOpQueue *q, int id, float value, uint64_t published) {
  float inst[] = {value, -value};
  assert(mb_layer_op_push_render(q, id, 24, 12, 1.5, inst, 1, 2, 0, published));
  assert(q->ops[q->n - 1].inst_copy != inst);
}

static MBLayerOp *take(MBLayerOpQueue *q, uint64_t seq, size_t expected) {
  MBLayerOp *batch;
  size_t n;
  assert(mb_layer_op_take_up_to(q, seq, &batch, &n));
  assert(n == expected);
  for (size_t i = 0; i < n; ++i) {
    assert(batch[i].seq <= seq);
    if (i) assert(batch[i - 1].seq < batch[i].seq);
  }
  return batch;
}

static void test_frame_boundary(void) {
  MBLayerOpQueue q = {0};
  render(&q, 1, 10, 0);
  render(&q, 2, 20, 0);
  uint64_t published = q.next_seq;
  assert(!mb_layer_op_has_render_after(&q, published));
  render(&q, 1, 30, published);
  assert(mb_layer_op_push_destroy(&q, 2, published));
  assert(mb_layer_op_has_render_after(&q, published));
  assert(!take(&q, 0, 0));
  MBLayerOp *a = take(&q, published, 2);
  assert(a[0].id == 1 && a[0].inst_copy[0] == 10 && a[0].inst_copy[1] == -10);
  assert(a[0].pw == 24 && a[0].ph == 12 && a[0].scale == 1.5 && a[0].count == 1);
  assert(a[1].id == 2 && a[1].inst_copy[0] == 20);
  assert(q.n == 2 && !take(&q, published, 0));
  MBLayerOp *b = take(&q, UINT64_MAX, 2);
  assert(b[0].id == 1 && b[0].inst_copy[0] == 30);
  assert(b[1].id == 2 && b[1].kind == MB_LAYER_OP_DESTROY);
  mb_layer_op_free_batch(a, 2);
  mb_layer_op_free_batch(b, 2);
  mb_layer_op_destroy_pools(&q);
}

static void test_unpublished(void) {
  MBLayerOpQueue q = {0};
  render(&q, 1, 10, 0);
  render(&q, 2, 20, 0);
  render(&q, 1, 30, 0);
  assert(q.n == 2 && q.ops[0].id == 2 && q.ops[1].inst_copy[0] == 30);
  assert(!mb_layer_op_push_render(&q, 1, 1, 1, 1, (float[]){1}, 1, SIZE_MAX, 0, 0));
  assert(q.n == 2 && q.next_seq == 3 && q.ops[1].inst_copy[0] == 30);
  assert(mb_layer_op_push_destroy(&q, 1, 0));
  assert(q.n == 2 && !mb_layer_op_has_render_after(&q, 2));
  assert(mb_layer_op_push_render(&q, 1, 24, 12, 1, NULL, 0, 0, 0, 0));
  assert(mb_layer_op_has_render_after(&q, 4));
  MBLayerOp *a = take(&q, UINT64_MAX, 3);
  assert(a[0].id == 2 && a[0].seq == 2);
  assert(a[1].id == 1 && a[1].kind == MB_LAYER_OP_DESTROY && a[1].seq == 4);
  assert(a[2].id == 1 && a[2].kind == MB_LAYER_OP_RENDER && !a[2].inst_copy && !a[2].count);
  mb_layer_op_free_batch(a, 3);
  mb_layer_op_destroy_pools(&q);
}

static void test_skipped_frames(void) {
  MBLayerOpQueue q = {0};
  render(&q, 1, 10, 0);
  render(&q, 2, 20, 0);
  render(&q, 3, 30, 0);
  render(&q, 2, 40, 3);
  assert(mb_layer_op_push_destroy(&q, 1, 3));
  render(&q, 1, 50, 5);
  assert(q.n == 6);
  MBLayerOp *a = take(&q, 6, 4);
  assert(a[0].id == 3 && a[0].seq == 3);
  assert(a[1].id == 2 && a[1].inst_copy[0] == 40);
  assert(a[2].id == 1 && a[2].kind == MB_LAYER_OP_DESTROY);
  assert(a[3].id == 1 && a[3].inst_copy[0] == 50);
  mb_layer_op_free_batch(a, 4);
  mb_layer_op_destroy_pools(&q);
}

static void test_layer_reads(void) {
  for (int destroy = 0; destroy <= 1; ++destroy) {
    MBLayerOpQueue q = {0};
    render(&q, 1, 10, 0);
    assert(mb_layer_op_push_render(&q, 2, 24, 12, 1, (float[]){20}, 1, 1, 1, 0));
    if (destroy) {
      assert(mb_layer_op_push_destroy(&q, 1, 0));
    } else {
      render(&q, 1, 30, 0);
    }
    assert(q.n == 3);
    MBLayerOp *a = take(&q, UINT64_MAX, 3);
    assert(a[0].id == 1 && a[0].inst_copy[0] == 10);
    assert(a[1].id == 2 && a[1].reads_layers);
    assert(a[2].id == 1 && a[2].kind == (destroy ? MB_LAYER_OP_DESTROY : MB_LAYER_OP_RENDER));
    mb_layer_op_free_batch(a, 3);
    mb_layer_op_destroy_pools(&q);
  }

  // When the old reader itself is superseded, its producer can go too.
  MBLayerOpQueue q = {0};
  render(&q, 1, 10, 0);
  assert(mb_layer_op_push_render(&q, 2, 24, 12, 1, (float[]){20}, 1, 1, 1, 0));
  uint64_t published = q.next_seq;
  render(&q, 1, 30, published);
  assert(mb_layer_op_push_render(&q, 2, 24, 12, 1, (float[]){40}, 1, 1, 1, published));
  assert(q.n == 4);
  MBLayerOp *a = take(&q, UINT64_MAX, 2);
  assert(a[0].id == 1 && a[0].inst_copy[0] == 30);
  assert(a[1].id == 2 && a[1].inst_copy[0] == 40 && a[1].reads_layers);
  mb_layer_op_free_batch(a, 2);
  mb_layer_op_destroy_pools(&q);
}

static void test_destroy_only(void) {
  MBLayerOpQueue q = {0};
  assert(!mb_layer_op_has_after(&q, 0));
  assert(mb_layer_op_push_destroy(&q, 1, 0));
  assert(mb_layer_op_has_after(&q, 0) && !mb_layer_op_has_render_after(&q, 0));
  assert(!mb_layer_op_has_after(&q, q.next_seq));
  MBLayerOp *a = take(&q, q.next_seq, 1);
  assert(a->kind == MB_LAYER_OP_DESTROY && !mb_layer_op_has_after(&q, 0));
  mb_layer_op_free_batch(a, 1);
  mb_layer_op_destroy_pools(&q);
}

static void test_sequence_exhaustion(void) {
  MBLayerOpQueue q = {.next_seq = UINT64_MAX - 1};
  render(&q, 1, 10, 0);
  float *original = q.ops[0].inst_copy;
  assert(q.next_seq == UINT64_MAX);
  assert(!mb_layer_op_push_render(&q, 1, 24, 12, 1, (float[]){20}, 1, 1, 0, 0));
  assert(!mb_layer_op_push_destroy(&q, 1, 0));
  assert(q.next_seq == UINT64_MAX && q.n == 1 && q.ops[0].inst_copy == original);
  MBLayerOp *a = take(&q, UINT64_MAX, 1);
  assert(a->seq == UINT64_MAX && a->kind == MB_LAYER_OP_RENDER && a->inst_copy[0] == 10);
  mb_layer_op_free_batch(a, 1);
  mb_layer_op_destroy_pools(&q);
}

static void test_g3d_fifo_deep_copy_and_barrier(void) {
  MBLayerOpQueue q = {0};
  uint8_t buf_data[64];
  memset(buf_data, 0xAB, sizeof buf_data);
  MBG3dOpMeta meta = {.usage = 0, .data_bytes = sizeof buf_data};
  // 2D render followed by 3D ops and another 2D render on same layer: 3D ops act as strict barriers.
  render(&q, 1, 10, 0);
  assert(!mb_layer_op_has_work_after(&q, 0));
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 10, &meta, NULL, buf_data, 0, 1, 0) == MB_LAYER_OP_OK);
  assert(mb_layer_op_has_work_after(&q, 0));
  memset(buf_data, 0x00, sizeof buf_data);  // mutate caller memory immediately after push
  uint8_t upd_data[16];
  memset(upd_data, 0xCD, sizeof upd_data);
  MBG3dOpMeta umeta = {.offset = 8, .data_bytes = sizeof upd_data};
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_UPDATE, 10, &umeta, NULL, upd_data, 0, 1, 0) == MB_LAYER_OP_OK);
  memset(upd_data, 0x11, sizeof upd_data);
  MBG3dOpMeta pmeta = {.w = 64, .h = 48, .flags = 0, .data_bytes = 4};
  uint8_t pass_blob[4] = {1, 2, 3, 4};
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_PASS, 2, &pmeta, NULL, pass_blob, 1, 1, 0) == MB_LAYER_OP_OK);
  render(&q, 1, 99, 0);
  assert(q.n == 5);
  mb_layer_op_seal_frame(&q);
  uint64_t pub = q.next_seq;
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_DROP_BUFFER, 10, NULL, NULL, NULL, 0, 0, pub) == MB_LAYER_OP_OK);
  // Destroy-only frames do NOT count as 3D work for backlog throttling.
  assert(!mb_layer_op_has_work_after(&q, pub));

  MBLayerOp *batch = NULL;
  size_t n = 0, cap = 0;
  assert(mb_layer_op_take_up_to_cap(&q, pub, &batch, &n, &cap));
  assert(n == 5);
  assert(batch[0].kind == MB_LAYER_OP_RENDER && batch[0].id == 1 && batch[0].inst_copy[0] == 10);
  assert(batch[1].kind == MB_LAYER_OP_G3_BUFFER && batch[1].payload[0] == 0xAB && batch[1].payload[63] == 0xAB);
  assert(batch[2].kind == MB_LAYER_OP_G3_UPDATE && batch[2].g3.offset == 8 && batch[2].payload[0] == 0xCD);
  assert(batch[3].kind == MB_LAYER_OP_G3_PASS && batch[3].reads_layers == 1 && batch[3].payload[3] == 4);
  assert(batch[4].kind == MB_LAYER_OP_RENDER && batch[4].id == 1 && batch[4].inst_copy[0] == 99);
  mb_layer_op_free_batch_q(&q, batch, n, cap);
  mb_layer_op_destroy_pools(&q);
}

static void test_g3d_dropped_frames_and_limits(void) {
  MBLayerOpQueue q = {0};
  // 350 queued 3D ops across skipped frames survive intact in FIFO order.
  uint8_t small[16];
  MBG3dOpMeta sm = {.data_bytes = sizeof small};
  for (int i = 0; i < 350; ++i) {
    memset(small, (uint8_t)(i & 0xFF), sizeof small);
    assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_UPDATE, 1, &sm, NULL, small, 0, 1, (uint64_t)(i / 10)) ==
           MB_LAYER_OP_OK);
  }
  MBLayerOp *batch = NULL;
  size_t n = 0, cap = 0;
  assert(mb_layer_op_take_up_to_cap(&q, UINT64_MAX, &batch, &n, &cap));
  assert(n == 350);
  for (size_t i = 0; i < n; ++i) {
    assert(batch[i].payload[0] == (uint8_t)(i & 0xFF));
  }
  mb_layer_op_free_batch_q(&q, batch, n, cap);

  // Single 4.88 MiB buffer succeeds; 16 MiB + 1 returns TOO_LARGE so host falls back to gl_sync.
  size_t big_sz = 488u * 10240u;  // ~4.88 MiB
  uint8_t *big = (uint8_t *)calloc(1, big_sz);
  assert(big);
  big[0] = 0x5A;
  big[big_sz - 1] = 0xA5;
  MBG3dOpMeta bm = {.data_bytes = big_sz};
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 77, &bm, NULL, big, 0, 1, 0) == MB_LAYER_OP_OK);
  assert(q.queued_bytes == big_sz);
  assert(mb_layer_op_take_up_to_cap(&q, UINT64_MAX, &batch, &n, &cap));
  assert(n == 1 && batch[0].payload[0] == 0x5A && batch[0].payload[big_sz - 1] == 0xA5);
  mb_layer_op_free_batch_q(&q, batch, n, cap);
  // Dedicated oversized arena (> 2 MiB) must NOT remain retained in arena_pool.
  for (int i = 0; i < q.arena_pool_n; ++i) assert(q.arena_pool[i]->cap <= MB_LAYER_ARENA_POOL_MAX_KEEP);

  size_t over_sz = MB_LAYER_OP_MAX_SINGLE_BYTES + 1u;
  uint8_t *over = (uint8_t *)malloc(over_sz);
  assert(over);
  MBG3dOpMeta om = {.data_bytes = over_sz};
  // Stale generation still takes precedence over TOO_LARGE.
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 78, &om, NULL, over, 0, 99, 0) == MB_LAYER_OP_LOST);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 78, &om, NULL, over, 0, 1, 0) == MB_LAYER_OP_TOO_LARGE);
  free(over);

  // Fill queue to 32 MiB; next work op returns FULL without dropping earlier ops; DROP/RESET still succeed.
  size_t chunk_sz = 8u * 1024u * 1024u;
  uint8_t *chunk = (uint8_t *)calloc(1, chunk_sz);
  assert(chunk);
  MBG3dOpMeta cm = {.data_bytes = chunk_sz};
  for (int i = 0; i < 4; ++i) {
    chunk[0] = (uint8_t)(i + 1);
    assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 100 + i, &cm, NULL, chunk, 0, 1, 0) == MB_LAYER_OP_OK);
  }
  assert(q.queued_bytes == MB_LAYER_OP_MAX_QUEUE_BYTES);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_UPDATE, 100, &sm, NULL, small, 0, 1, 0) == MB_LAYER_OP_FULL);
  assert(q.n == 4 && q.queued_bytes == MB_LAYER_OP_MAX_QUEUE_BYTES);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_DROP_BUFFER, 100, NULL, NULL, NULL, 0, 0, 0) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_RESET, 0, NULL, NULL, NULL, 0, 0, 0) == MB_LAYER_OP_OK);
  assert(mb_layer_op_take_up_to_cap(&q, UINT64_MAX, &batch, &n, &cap));
  assert(n == 6 && batch[0].payload[0] == 1 && batch[3].payload[0] == 4);
  mb_layer_op_free_batch_q(&q, batch, n, cap);

  // Fill queue to the 4096-op cap with zero-byte ops; next work op returns FULL while DROP/RESET still succeed.
  for (size_t i = 0; i < MB_LAYER_OP_MAX_QUEUE_OPS; ++i) {
    assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_SAMPLER, (int32_t)(i + 1), NULL, NULL, NULL, 0, 1, 0) ==
           MB_LAYER_OP_OK);
  }
  assert(q.n == MB_LAYER_OP_MAX_QUEUE_OPS);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_SAMPLER, 9999, NULL, NULL, NULL, 0, 1, 0) == MB_LAYER_OP_FULL);
  assert(q.n == MB_LAYER_OP_MAX_QUEUE_OPS);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_DROP_SAMPLER, 1, NULL, NULL, NULL, 0, 0, 0) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_RESET, 0, NULL, NULL, NULL, 0, 0, 0) == MB_LAYER_OP_OK);
  assert(q.n == MB_LAYER_OP_MAX_QUEUE_OPS + 2u);
  assert(mb_layer_op_take_up_to_cap(&q, UINT64_MAX, &batch, &n, &cap));
  assert(n == MB_LAYER_OP_MAX_QUEUE_OPS + 2u && batch[0].id == 1 &&
         batch[MB_LAYER_OP_MAX_QUEUE_OPS].kind == MB_LAYER_OP_G3_DROP_SAMPLER &&
         batch[MB_LAYER_OP_MAX_QUEUE_OPS + 1u].kind == MB_LAYER_OP_G3_RESET);
  mb_layer_op_free_batch_q(&q, batch, n, cap);
  free(chunk);
  free(big);
  mb_layer_op_destroy_pools(&q);
}

static void test_g3d_arena_and_batch_reuse(void) {
  MBLayerOpQueue q = {0};
  uint8_t payload[2560];  // 160 * 2560 = 409,600 bytes (~400 KB/frame)
  memset(payload, 0x33, sizeof payload);
  MBG3dOpMeta m = {.data_bytes = sizeof payload};

  // Warm up 1 steady-state frame (publish + seal + take + free).
  for (int i = 0; i < 160; ++i) {
    assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_UPDATE, 1, &m, NULL, payload, 0, 1, 0) == MB_LAYER_OP_OK);
  }
  mb_layer_op_seal_frame(&q);
  MBLayerOp *b = NULL;
  size_t n = 0, cap = 0;
  assert(mb_layer_op_take_up_to_cap(&q, q.next_seq, &b, &n, &cap));
  assert(n == 160);
  mb_layer_op_free_batch_q(&q, b, n, cap);

  uint64_t arena_after_warm = q.arena_allocs;
  uint64_t batch_after_warm = q.batch_allocs;
  for (int f = 0; f < 10; ++f) {
    uint64_t pub = q.next_seq;
    for (int i = 0; i < 160; ++i) {
      assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_UPDATE, 1, &m, NULL, payload, 0, 1, pub) == MB_LAYER_OP_OK);
    }
    mb_layer_op_seal_frame(&q);
    assert(mb_layer_op_take_up_to_cap(&q, q.next_seq, &b, &n, &cap));
    assert(n == 160);
    mb_layer_op_free_batch_q(&q, b, n, cap);
  }
  assert(q.arena_allocs == arena_after_warm);
  assert(q.batch_allocs == batch_after_warm);
  mb_layer_op_destroy_pools(&q);
}

static void test_g3d_ctx_gen_discard_and_reject(void) {
  MBLayerOpQueue q = {0};
  uint8_t d[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  MBG3dOpMeta m = {.data_bytes = sizeof d};
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 1, &m, NULL, d, 0, 1, 0) == MB_LAYER_OP_OK);
  uint64_t g2 = mb_layer_op_advance_ctx_gen(&q);
  assert(g2 == 2 && q.n == 0 && q.queued_bytes == 0);
  // Stale generation submit rejected immediately.
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 2, &m, NULL, d, 0, 1, 0) == MB_LAYER_OP_LOST);
  // Inject a stale-stamped op directly to simulate an in-flight race during take().
  MBLayerOp stale = {.kind = MB_LAYER_OP_G3_BUFFER, .id = 3, .ctx_gen = 1};
  assert(mb_layer_op_append(&q, stale, 0));
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 4, &m, NULL, d, 0, g2, 0) == MB_LAYER_OP_OK);
  MBLayerOp *b = NULL;
  size_t n = 0, cap = 0;
  assert(mb_layer_op_take_up_to_cap(&q, UINT64_MAX, &b, &n, &cap));
  assert(n == 1 && b[0].id == 4 && b[0].ctx_gen == g2);
  mb_layer_op_free_batch_q(&q, b, n, cap);
  mb_layer_op_destroy_pools(&q);
}

static void test_gpu3d_fail_table(void) {
  MBGpu3dFailTable t = {0};
  // First failure flips dirty 0 -> 1; subsequent failures coalesce (wake=0).
  assert(mb_gpu3d_fail_record(&t, MB_GPU3D_RES_BUFFER, 5, 2) == 1);
  assert(mb_gpu3d_fail_record(&t, MB_GPU3D_RES_BUFFER, 5, 2) == 0);  // idempotent
  assert(mb_gpu3d_fail_record(&t, MB_GPU3D_RES_TEXTURE, 5, 2) == 0); // distinct kind, same id
  assert(mb_gpu3d_fail_record(&t, MB_GPU3D_RES_PIPELINE, 9, 1) == 0); // older gen
  assert(t.count == 3 && t.dirty == 1);
  for (int i = 20; i < 120; ++i) (void)mb_gpu3d_fail_record(&t, MB_GPU3D_RES_BUFFER, i, 2);
  mb_gpu3d_fail_remove(&t, MB_GPU3D_RES_BUFFER, 20);
  int32_t out[64 * 2];
  int32_t got1 = mb_gpu3d_fail_take(&t, 2, out, 64);
  assert(got1 == 64 && t.dirty == 1);
  int32_t got2 = mb_gpu3d_fail_take(&t, 2, out, 64);
  // Total gen=2 live entries were: (BUF,5), (TEX,5), plus 21..119 (99 entries) = 101; (PIPE,9,gen=1) dropped.
  assert(got1 + got2 == 101 && t.count == 0 && t.dirty == 0);
  assert(mb_gpu3d_fail_record(&t, MB_GPU3D_RES_SAMPLER, 7, 2) == 1);
  mb_gpu3d_fail_clear(&t);
  assert(t.count == 0 && t.dirty == 0 && !t.slots);
}

static void test_gpu3d_pipe_table(void) {
  MBGpu3dPipeTable t = {0};
  assert(mb_gpu3d_pipe_get(&t, 1, 2) == -1);
  // Late finish for missing entry must not resurrect it.
  assert(!mb_gpu3d_pipe_finish(&t, 1, 2, 1) && mb_gpu3d_pipe_get(&t, 1, 2) == -1);
  mb_gpu3d_pipe_set(&t, 1, 2, 0);
  mb_gpu3d_pipe_set(&t, 2, 2, 0);
  assert(mb_gpu3d_pipe_get(&t, 1, 2) == 0);
  assert(mb_gpu3d_pipe_get(&t, 1, 3) == -1);  // stale ctx_gen
  // Wrong generation finish must not mutate entry.
  assert(!mb_gpu3d_pipe_finish(&t, 1, 3, -1) && mb_gpu3d_pipe_get(&t, 1, 2) == 0);
  // Only pending -> ready/failed succeeds once.
  assert(mb_gpu3d_pipe_finish(&t, 1, 2, 1) && !mb_gpu3d_pipe_finish(&t, 1, 2, -1));
  assert(mb_gpu3d_pipe_finish(&t, 2, 2, -1) && !mb_gpu3d_pipe_finish(&t, 2, 2, 1));
  assert(mb_gpu3d_pipe_get(&t, 1, 2) == 1 && mb_gpu3d_pipe_get(&t, 2, 2) == -1);
  mb_gpu3d_pipe_remove(&t, 1);
  assert(mb_gpu3d_pipe_get(&t, 1, 2) == -1 && mb_gpu3d_pipe_get(&t, 2, 2) == -1);
  assert(!mb_gpu3d_pipe_finish(&t, 1, 2, 1) && mb_gpu3d_pipe_get(&t, 1, 2) == -1);
  for (int i = 10; i < 90; ++i) mb_gpu3d_pipe_set(&t, i, 2, 1);
  assert(mb_gpu3d_pipe_get(&t, 89, 2) == 1);
  mb_gpu3d_pipe_clear(&t);
  assert(t.count == 0 && !t.slots && mb_gpu3d_pipe_get(&t, 89, 2) == -1);
}

static void test_render_owned_no_leak(void) {
  MBLayerOpQueue q = {0};
  const int count = 4;
  const size_t bytes = (size_t)count * 4u * sizeof(float);

  // 1) Normal push/take path matching mb_host_layer_render ownership.
  float *p1 = (float *)malloc(bytes);
  assert(p1);
  p1[0] = 11.0f;
  assert(mb_layer_op_push_render_owned(&q, 1, 32, 32, 1.0, p1, count, bytes, 0, 0));
  assert(q.queued_bytes == bytes && q.ops[0].payload == (uint8_t *)p1 && q.ops[0].inst_copy == p1);

  // 2) Coalesced overwrite frees the previous owned buffer and updates queued_bytes accurately.
  float *p2 = (float *)malloc(bytes * 2u);
  assert(p2);
  p2[0] = 22.0f;
  assert(mb_layer_op_push_render_owned(&q, 1, 32, 32, 1.0, p2, count * 2, bytes * 2u, 0, 0));
  assert(q.n == 1 && q.queued_bytes == bytes * 2u && q.ops[0].payload == (uint8_t *)p2 &&
         q.ops[0].inst_copy == p2);

  // 3) Discard frees owned buffer and zeros queued_bytes.
  mb_layer_op_discard_all(&q);
  assert(q.n == 0 && q.queued_bytes == 0);

  // 4) Take + free frees owned buffer and zeros queued_bytes.
  float *p3 = (float *)malloc(bytes);
  assert(p3);
  p3[0] = 33.0f;
  assert(mb_layer_op_push_render_owned(&q, 2, 16, 16, 1.0, p3, count, bytes, 0, 0));
  assert(q.queued_bytes == bytes);
  MBLayerOp *b = NULL;
  size_t n = 0, cap = 0;
  assert(mb_layer_op_take_up_to_cap(&q, UINT64_MAX, &b, &n, &cap));
  assert(n == 1 && b[0].inst_copy[0] == 33.0f && q.queued_bytes == 0);
  mb_layer_op_free_batch_q(&q, b, n, cap);
  mb_layer_op_destroy_pools(&q);
}

static void test_g3d_recreate_epoch_and_double_recreate(void) {
  // Real order: recreate -> stale frame handed over (dropPending keeps gen!) ->
  // imagesUntold -> G3_RESET adopts gen -> epoch observer rebuilds buffer/pipe + draw_3d ->
  // appCtxGen(cgen) runs afterwards. Then repeat twice consecutively.
  MBLayerOpQueue q = {0};
  uint64_t app_ctx_gen = 1;
  uint64_t pub = 0, taken = 0;
  uint8_t d[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  MBG3dOpMeta m = {.data_bytes = sizeof d};
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 1, &m, NULL, d, 0, app_ctx_gen, pub) == MB_LAYER_OP_OK);

  // Recreation #1: GL bumps ctx_gen (1 -> 2), captures cgen = 2.
  uint64_t cgen1 = mb_layer_op_advance_ctx_gen(&q);
  assert(cgen1 == 2);
  // Old frame tries to push with stale app_ctx_gen=1 -> LOST.
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_UPDATE, 1, &m, NULL, d, 0, app_ctx_gen, pub) == MB_LAYER_OP_LOST);
  // Old frame handed over -> dropPending discards queue WITHOUT bumping ctx_gen!
  mb_layer_op_discard_all(&q);
  pub = taken = q.next_seq;
  assert(q.ctx_gen == cgen1);
  // imagesUntold discards queue WITHOUT bumping ctx_gen, then gpu3d_reset() runs G3_RESET and adopts cgen1.
  mb_layer_op_discard_all(&q);
  assert(mb_layer_op_reset_adopt_gen(&q, &app_ctx_gen, pub) == MB_LAYER_OP_OK);
  assert(app_ctx_gen == 2 && q.ctx_gen == 2);
  // gpu_surface_epoch observer runs IMMEDIATELY before appCtxGen(cgen1): rebuild + draw_3d all succeed!
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 10, &m, NULL, d, 0, app_ctx_gen, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_PIPE, 11, &m, NULL, d, 0, app_ctx_gen, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_PASS, 12, &m, NULL, d, 1, app_ctx_gen, pub) == MB_LAYER_OP_OK);
  // Late appCtxGen(cgen1) is a safe no-op.
  if (cgen1 > app_ctx_gen) app_ctx_gen = cgen1;
  assert(app_ctx_gen == 2);

  // Double consecutive recreation (#2 -> gen 3, #3 -> gen 4) before logic processes cb2.
  uint64_t cgen2 = mb_layer_op_advance_ctx_gen(&q);
  uint64_t cgen3 = mb_layer_op_advance_ctx_gen(&q);
  assert(cgen2 == 3 && cgen3 == 4);
  // Logic runs cb2(cgen2=3): dropPending keeps gen 4; imagesUntold + G3_RESET adopts gen 4.
  mb_layer_op_discard_all(&q);
  pub = taken = q.next_seq;
  assert(q.ctx_gen == 4);
  assert(mb_layer_op_reset_adopt_gen(&q, &app_ctx_gen, pub) == MB_LAYER_OP_OK);
  assert(app_ctx_gen == 4);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 20, &m, NULL, d, 0, app_ctx_gen, pub) == MB_LAYER_OP_OK);
  // Late appCtxGen(cgen2=3) must NOT regress app_ctx_gen below 4.
  if (cgen2 > app_ctx_gen) app_ctx_gen = cgen2;
  assert(app_ctx_gen == 4);
  // Logic runs cb3(cgen3=4): rebuild + draw_3d succeed at gen 4.
  mb_layer_op_discard_all(&q);
  pub = taken = q.next_seq;
  assert(mb_layer_op_reset_adopt_gen(&q, &app_ctx_gen, pub) == MB_LAYER_OP_OK);
  assert(app_ctx_gen == 4);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 30, &m, NULL, d, 0, app_ctx_gen, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_PIPE, 31, &m, NULL, d, 0, app_ctx_gen, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_PASS, 32, &m, NULL, d, 1, app_ctx_gen, pub) == MB_LAYER_OP_OK);
  MBLayerOp *b = NULL;
  size_t n = 0, cap = 0;
  assert(mb_layer_op_take_up_to_cap(&q, UINT64_MAX, &b, &n, &cap));
  assert(n == 4 && b[0].kind == MB_LAYER_OP_G3_RESET && b[1].id == 30 && b[3].id == 32);
  mb_layer_op_free_batch_q(&q, b, n, cap);
  (void)taken;
  mb_layer_op_destroy_pools(&q);
}

static void test_g3d_ops_only_publish_and_take(void) {
  // Simulates idle preload where no 2D frame was presented (fm_publish() returns 0).
  MBLayerOpQueue q = {0};
  uint64_t pub = 0, taken = 0;
  int last_had_3d = 0, ops_only = 0;
  uint8_t d[16];
  memset(d, 0x77, sizeof d);
  MBG3dOpMeta m = {.data_bytes = sizeof d};

  // No ops, no frame -> publish_step returns 0.
  assert(!mb_layer_op_publish_step(&q, 0, &pub, &last_had_3d));
  assert(!mb_layer_op_take_step(0, 1, &taken, pub, &ops_only));

  // Push G3_DROP only, no frame -> publish_step returns 0 (does not wake idle frame).
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_DROP_BUFFER, 9, NULL, NULL, NULL, 0, 0, pub) == MB_LAYER_OP_OK);
  assert(!mb_layer_op_publish_step(&q, 0, &pub, &last_had_3d));

  // First 3D work op flips unpublished 3D state 0 -> 1 (single wake); second stays 1 (no extra wake).
  int was1 = mb_layer_op_has_work_after(&q, pub);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_BUFFER, 10, &m, NULL, d, 0, 1, pub) == MB_LAYER_OP_OK);
  int was2 = mb_layer_op_has_work_after(&q, pub);
  assert(mb_layer_op_push_g3d(&q, MB_LAYER_OP_G3_TEXTURE, 11, &m, NULL, d, 0, 1, pub) == MB_LAYER_OP_OK);
  assert(!was1 && was2);

  // Even with has_frame == 0 (fm_publish() == 0), publish_step seals and marks last_had_3d = 1.
  assert(mb_layer_op_publish_step(&q, 0, &pub, &last_had_3d));
  assert(last_had_3d == 1 && pub == q.next_seq);
  // take_step with has_frame == 0, shown == 0 does not invent an ops-only redraw (glSync drains UINT64_MAX).
  assert(!mb_layer_op_take_step(0, 0, &taken, pub, &ops_only));
  // take_step with has_frame == 0, shown == 1 advances taken and marks ops_only == 1 so Native.draw drains!
  assert(mb_layer_op_take_step(0, 1, &taken, pub, &ops_only));
  assert(ops_only == 1 && taken == pub);

  MBLayerOp *b = NULL;
  size_t n = 0, cap = 0;
  assert(mb_layer_op_take_up_to_cap(&q, taken, &b, &n, &cap));
  assert(n == 3 && b[0].kind == MB_LAYER_OP_G3_DROP_BUFFER && b[1].id == 10 && b[2].id == 11);
  mb_layer_op_free_batch_q(&q, b, n, cap);
  assert(!mb_layer_op_publish_step(&q, 0, &pub, &last_had_3d));
  mb_layer_op_destroy_pools(&q);
}

// 2D shader runs, mesh batches and shader drops: in order with the layers they read and write, their arrays copied.
static void test_2d_writes(void) {
  MBLayerOpQueue q = {0};
  uint64_t pub = 0, taken = 0;
  int had_work = 0, ops_only = 0;
  double uniforms[70];
  for (int i = 0; i < 70; ++i) uniforms[i] = i + 0.5;
  int32_t tex[6] = {11, 12, 13, 14, 15, 16};
  float verts[8] = {1, 2, 3, 4, 5, 6, 7, 8};
  int32_t indices[3] = {0, 1, 0};
  float cmds[24] = {9};

  // Layer 1 is rendered, read by a shader, and rendered again: neither render may go.
  render(&q, 1, 10, pub);
  assert(mb_layer_op_push_shader_run(&q, 5, 2, 30, 20, uniforms, 70, tex, 6, 3, pub) == MB_LAYER_OP_OK);
  render(&q, 1, 20, pub);
  assert(mb_layer_op_push_mesh(&q, 2, 30, 20, 1, verts, 2, indices, 3, cmds, 1, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_shader_drop(&q, 5, pub) == MB_LAYER_OP_OK);
  assert(q.n == 5);
  memset(uniforms, 0, sizeof uniforms);
  memset(tex, 0, sizeof tex);
  memset(verts, 0, sizeof verts);
  memset(indices, 0, sizeof indices);
  memset(cmds, 0, sizeof cmds);
  // Handed over with no new frame of the app's; one published and never drawn is still there for the next.
  assert(mb_layer_op_publish_step(&q, 0, &pub, &had_work) && had_work == 1);
  render(&q, 1, 30, pub);
  assert(mb_layer_op_publish_step(&q, 1, &pub, &had_work) && had_work == 0);
  assert(mb_layer_op_take_step(0, 1, &taken, pub, &ops_only) && ops_only == 1);
  MBLayerOp *b = take(&q, taken, 6);
  assert(b[0].kind == MB_LAYER_OP_RENDER && b[0].inst_copy[0] == 10);
  assert(b[1].kind == MB_LAYER_OP_SHADER_RUN && b[1].id == 2 && b[1].pw == 30 && b[1].ph == 20);
  assert(b[1].d2.shader_id == 5 && b[1].d2.flags == 3 && b[1].d2.n_uniforms == 64 && b[1].d2.n_tex == 4);
  assert(((uintptr_t)b[1].payload & 7u) == 0);
  assert(((double *)b[1].payload)[0] == 0.5 && ((double *)b[1].payload)[63] == 63.5);
  assert(((int32_t *)(b[1].payload + 64 * sizeof(double)))[3] == 14);
  assert(b[2].kind == MB_LAYER_OP_RENDER && b[2].inst_copy[0] == 20);
  assert(b[3].kind == MB_LAYER_OP_MESH && b[3].id == 2 && b[3].d2.clear == 1 && b[3].d2.n_cmds == 1);
  assert(((float *)b[3].payload)[7] == 8 && ((int32_t *)(b[3].payload + 32))[1] == 1);
  assert(((float *)(b[3].payload + 32 + 12))[0] == 9);
  assert(b[4].kind == MB_LAYER_OP_SHADER_DROP && b[4].id == 5);
  assert(b[5].kind == MB_LAYER_OP_RENDER && b[5].inst_copy[0] == 30);
  mb_layer_op_free_batch(b, 6);

  assert(mb_layer_op_push_shader_run(&q, 5, 2, 1, 1, NULL, 1, NULL, 0, 0, pub) == MB_LAYER_OP_INVALID);
  assert(mb_layer_op_push_shader_run(&q, 5, 2, 1, 1, NULL, -1, NULL, 0, 0, pub) == MB_LAYER_OP_INVALID);
  assert(mb_layer_op_push_mesh(&q, 2, 1, 1, 0, verts, INT32_MAX, NULL, 0, NULL, 0, pub) == MB_LAYER_OP_TOO_LARGE);
  assert(!q.n);

  // Full: writes are refused, a drop is not. The context gone: only the drop stays, for the context after it.
  while (q.n < MB_LAYER_OP_MAX_QUEUE_OPS)
    assert(mb_layer_op_push_shader_run(&q, 5, 2, 1, 1, NULL, 0, NULL, 0, 0, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_shader_run(&q, 5, 2, 1, 1, NULL, 0, NULL, 0, 0, pub) == MB_LAYER_OP_FULL);
  assert(mb_layer_op_push_mesh(&q, 2, 1, 1, 1, NULL, 0, NULL, 0, NULL, 0, pub) == MB_LAYER_OP_FULL);
  assert(mb_layer_op_push_shader_drop(&q, 6, pub) == MB_LAYER_OP_OK);
  mb_layer_op_advance_ctx_gen(&q);
  mb_layer_op_discard_stale(&q);
  assert(q.n == 1 && q.queued_bytes == 0);
  b = take(&q, UINT64_MAX, 1);
  assert(b[0].kind == MB_LAYER_OP_SHADER_DROP && b[0].id == 6);
  mb_layer_op_free_batch(b, 1);
  mb_layer_op_destroy_pools(&q);
}

// Pure-write RGBA layer uploads: deep-copied, ordered with SHADER_RUN/MESH/DESTROY/RENDER,
// coalesced only when consecutive unpublished writes target the same layer with no barrier between.
static void test_upload_rgba(void) {
  MBLayerOpQueue q = {0};
  uint64_t pub = 0, taken = 0;
  int had_work = 0, ops_only = 0;

  assert(mb_layer_op_is_2d_write(MB_LAYER_OP_UPLOAD_RGBA));
  assert(mb_layer_op_is_work(MB_LAYER_OP_UPLOAD_RGBA));
  assert(mb_layer_op_is_barrier(MB_LAYER_OP_UPLOAD_RGBA));

  uint8_t px1[16] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120, 130, 140, 150, 160};
  uint8_t px2[16] = {11, 21, 31, 41, 51, 61, 71, 81, 91, 101, 111, 121, 131, 141, 151, 161};
  uint8_t px3[16] = {12, 22, 32, 42, 52, 62, 72, 82, 92, 102, 112, 122, 132, 142, 152, 162};

  // Validation.
  assert(mb_layer_op_push_upload_rgba(&q, 0, 2, 2, px1, 16, pub) == MB_LAYER_OP_INVALID);
  assert(mb_layer_op_push_upload_rgba(&q, 1, 0, 2, px1, 16, pub) == MB_LAYER_OP_INVALID);
  assert(mb_layer_op_push_upload_rgba(&q, 1, 2, 0, px1, 16, pub) == MB_LAYER_OP_INVALID);
  assert(mb_layer_op_push_upload_rgba(&q, 1, 16385, 1, px1, 16, pub) == MB_LAYER_OP_INVALID);
  assert(mb_layer_op_push_upload_rgba(&q, 1, 1, 16385, px1, 16, pub) == MB_LAYER_OP_INVALID);
  assert(mb_layer_op_push_upload_rgba(&q, 1, 2, 2, NULL, 16, pub) == MB_LAYER_OP_INVALID);
  assert(mb_layer_op_push_upload_rgba(&q, 1, 2, 2, px1, 15, pub) == MB_LAYER_OP_INVALID);
  // Oversized single upload (> 16 MB).
  static uint8_t dummy_byte = 0;
  assert(mb_layer_op_push_upload_rgba(&q, 1, 2048, 2049, &dummy_byte, 2048 * 2049 * 4, pub) == MB_LAYER_OP_TOO_LARGE);
  assert(q.n == 0 && q.queued_bytes == 0);

  // Consecutive unpublished uploads to same layer coalesce, keeping newest deep-copied payload.
  assert(mb_layer_op_push_upload_rgba(&q, 10, 2, 2, px1, 16, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_upload_rgba(&q, 10, 2, 2, px2, 16, pub) == MB_LAYER_OP_OK);
  assert(q.n == 1 && q.queued_bytes == 16);
  memset(px1, 0xFF, sizeof px1);
  memset(px2, 0xEE, sizeof px2);

  // Different layer is NOT coalesced.
  assert(mb_layer_op_push_upload_rgba(&q, 11, 2, 2, px3, 16, pub) == MB_LAYER_OP_OK);
  assert(q.n == 2 && q.queued_bytes == 32);

  // Intervening SHADER_RUN prevents coalescing even for same layer.
  assert(mb_layer_op_push_shader_run(&q, 5, 10, 2, 2, NULL, 0, NULL, 0, 0, pub) == MB_LAYER_OP_OK);
  uint8_t px4[16] = {44, 0, 0, 255};
  assert(mb_layer_op_push_upload_rgba(&q, 10, 2, 2, px4, 16, pub) == MB_LAYER_OP_OK);
  assert(q.n == 4 && q.queued_bytes == 48);

  // Round-trip cross-size uploads (2x2 -> 4x4 -> 2x2) must NOT coalesce (preserves texture recreation / mipmap reset).
  uint8_t px4x4[64] = {0};
  px4x4[0] = 66;
  uint8_t px2b[16] = {77, 0, 0, 255};
  assert(mb_layer_op_push_upload_rgba(&q, 10, 4, 4, px4x4, 64, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_upload_rgba(&q, 10, 2, 2, px2b, 16, pub) == MB_LAYER_OP_OK);
  assert(q.n == 6 && q.queued_bytes == 128);

  // Intervening MESH, DESTROY, and RENDER barriers each prevent coalescing same-layer same-size uploads.
  uint8_t px_m[16] = {81, 0, 0, 255};
  uint8_t px_d[16] = {82, 0, 0, 255};
  uint8_t px_r[16] = {83, 0, 0, 255};
  assert(mb_layer_op_push_mesh(&q, 10, 2, 2, 0, NULL, 0, NULL, 0, NULL, 0, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_upload_rgba(&q, 10, 2, 2, px_m, 16, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_destroy(&q, 10, pub));
  assert(mb_layer_op_push_upload_rgba(&q, 10, 2, 2, px_d, 16, pub) == MB_LAYER_OP_OK);
  render(&q, 10, 99, pub);
  assert(mb_layer_op_push_upload_rgba(&q, 10, 2, 2, px_r, 16, pub) == MB_LAYER_OP_OK);
  size_t expected_bytes = 128 + 16 + 16 + 2u * sizeof(float) + 16;
  assert(q.n == 12 && q.queued_bytes == expected_bytes);

  // Publish alone (has_frame == 0) seals as work & ops-only frame.
  assert(mb_layer_op_publish_step(&q, 0, &pub, &had_work) && had_work == 1);
  // Post-publish upload to same layer must NOT coalesce with published op.
  uint8_t px5[16] = {55, 0, 0, 255};
  assert(mb_layer_op_push_upload_rgba(&q, 10, 2, 2, px5, 16, pub) == MB_LAYER_OP_OK);
  assert(q.n == 13 && q.queued_bytes == expected_bytes + 16);

  // Verify exact order and copied payloads.
  assert(mb_layer_op_take_step(0, 1, &taken, pub, &ops_only) && ops_only == 1);
  MBLayerOp *b = take(&q, taken, 12);
  assert(b[0].kind == MB_LAYER_OP_UPLOAD_RGBA && b[0].id == 10 && b[0].payload[0] == 11);
  assert(b[1].kind == MB_LAYER_OP_UPLOAD_RGBA && b[1].id == 11 && b[1].payload[0] == 12);
  assert(b[2].kind == MB_LAYER_OP_SHADER_RUN && b[2].id == 10);
  assert(b[3].kind == MB_LAYER_OP_UPLOAD_RGBA && b[3].id == 10 && b[3].payload[0] == 44);
  assert(b[4].kind == MB_LAYER_OP_UPLOAD_RGBA && b[4].id == 10 && b[4].pw == 4 && b[4].ph == 4 && b[4].payload[0] == 66);
  assert(b[5].kind == MB_LAYER_OP_UPLOAD_RGBA && b[5].id == 10 && b[5].pw == 2 && b[5].ph == 2 && b[5].payload[0] == 77);
  assert(b[6].kind == MB_LAYER_OP_MESH && b[6].id == 10);
  assert(b[7].kind == MB_LAYER_OP_UPLOAD_RGBA && b[7].id == 10 && b[7].payload[0] == 81);
  assert(b[8].kind == MB_LAYER_OP_DESTROY && b[8].id == 10);
  assert(b[9].kind == MB_LAYER_OP_UPLOAD_RGBA && b[9].id == 10 && b[9].payload[0] == 82);
  assert(b[10].kind == MB_LAYER_OP_RENDER && b[10].id == 10 && b[10].inst_copy[0] == 99);
  assert(b[11].kind == MB_LAYER_OP_UPLOAD_RGBA && b[11].id == 10 && b[11].payload[0] == 83);
  mb_layer_op_free_batch(b, 12);
  assert(q.n == 1 && q.ops[0].id == 10 && q.ops[0].payload[0] == 55);

  // SHADER_DROP ordering and context loss discard UPLOAD_RGBA while keeping SHADER_DROP.
  assert(mb_layer_op_push_shader_drop(&q, 7, pub) == MB_LAYER_OP_OK);
  assert(q.n == 2);
  mb_layer_op_advance_ctx_gen(&q);
  mb_layer_op_discard_stale(&q);
  assert(q.n == 1 && q.queued_bytes == 0);
  b = take(&q, UINT64_MAX, 1);
  assert(b[0].kind == MB_LAYER_OP_SHADER_DROP && b[0].id == 7);
  mb_layer_op_free_batch(b, 1);

  // Queue full returns MB_LAYER_OP_FULL.
  while (q.n < MB_LAYER_OP_MAX_QUEUE_OPS)
    assert(mb_layer_op_push_shader_run(&q, 1, 1, 1, 1, NULL, 0, NULL, 0, 0, pub) == MB_LAYER_OP_OK);
  assert(mb_layer_op_push_upload_rgba(&q, 10, 2, 2, px4, 16, pub) == MB_LAYER_OP_FULL);

  mb_layer_op_destroy_pools(&q);
}

int main(void) {
  test_sequence_exhaustion();
  test_layer_reads();
  test_destroy_only();
  test_frame_boundary();
  test_unpublished();
  test_skipped_frames();
  test_render_owned_no_leak();
  test_g3d_fifo_deep_copy_and_barrier();
  test_g3d_dropped_frames_and_limits();
  test_g3d_arena_and_batch_reuse();
  test_g3d_ctx_gen_discard_and_reject();
  test_g3d_recreate_epoch_and_double_recreate();
  test_g3d_ops_only_publish_and_take();
  test_2d_writes();
  test_upload_rgba();
  test_gpu3d_fail_table();
  test_gpu3d_pipe_table();
  MBLayerOpQueue q = {0};
  for (int i = 1; i <= 64; ++i) render(&q, i, 1, 0);
  mb_layer_op_discard_all(&q);
  assert(!q.ops && !q.n && !q.cap && !mb_layer_op_has_render_after(&q, 0));
  render(&q, 1, 1, 64);
  assert(q.ops[0].seq == 65);
  mb_layer_op_discard_all(&q);
  mb_layer_op_destroy_pools(&q);
  puts("layer_op_queue_test: OK");
  return 0;
}
