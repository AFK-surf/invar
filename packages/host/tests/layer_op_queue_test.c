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
}

int main(void) {
  test_sequence_exhaustion();
  test_layer_reads();
  test_destroy_only();
  test_frame_boundary();
  test_unpublished();
  test_skipped_frames();
  MBLayerOpQueue q = {0};
  for (int i = 1; i <= 64; ++i) render(&q, i, 1, 0);
  mb_layer_op_discard_all(&q);
  assert(!q.ops && !q.n && !q.cap && !mb_layer_op_has_render_after(&q, 0));
  render(&q, 1, 1, 64);
  assert(q.ops[0].seq == 65);
  mb_layer_op_discard_all(&q);
  puts("layer_op_queue_test: OK");
  return 0;
}
