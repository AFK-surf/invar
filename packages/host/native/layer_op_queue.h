#ifndef MB_LAYER_OP_QUEUE_H
#define MB_LAYER_OP_QUEUE_H

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// The caller serializes queue access. Detached batches own their instance buffers.
typedef struct {
  enum { MB_LAYER_OP_RENDER, MB_LAYER_OP_DESTROY } kind;
  int32_t id, pw, ph, count;
  double scale;
  float *inst_copy;
  uint64_t seq;
  uint8_t reads_layers;
} MBLayerOp;

typedef struct {
  MBLayerOp *ops;
  size_t n, cap;
  uint64_t next_seq;
} MBLayerOpQueue;

static inline void mb_layer_op_free_batch(MBLayerOp *ops, size_t n) {
  for (size_t i = 0; i < n; ++i) free(ops[i].inst_copy);
  free(ops);
}

static inline void mb_layer_op_discard_all(MBLayerOpQueue *q) {
  mb_layer_op_free_batch(q->ops, q->n);
  q->ops = NULL;
  q->n = q->cap = 0;
}

static inline int mb_layer_op_has_after(const MBLayerOpQueue *q, uint64_t seq) {
  return q->n && q->ops[q->n - 1].seq > seq;
}

static inline int mb_layer_op_has_render_after(const MBLayerOpQueue *q, uint64_t seq) {
  for (size_t i = q->n; i && q->ops[i - 1].seq > seq; --i)
    if (q->ops[i - 1].kind == MB_LAYER_OP_RENDER) return 1;
  return 0;
}

static inline int mb_layer_op_append(MBLayerOpQueue *q, MBLayerOp op, uint64_t published_seq) {
  if (q->next_seq == UINT64_MAX) return 0;
  // A different layer may sample the old texture before its replacement.
  // Leave such producers in place until we know which readers survive.
  for (size_t i = q->n; i && q->ops[i - 1].seq > published_seq; --i) {
    MBLayerOp *prev = &q->ops[i - 1];
    if (prev->kind != MB_LAYER_OP_RENDER) continue;
    if (prev->id != op.id) {
      if (prev->reads_layers) break;
      continue;
    }
    free(prev->inst_copy);
    memmove(prev, prev + 1, (q->n - i) * sizeof *prev);
    --q->n;
    break;
  }
  if (q->n == q->cap) {
    if (q->cap > SIZE_MAX / sizeof *q->ops / 2) return 0;
    size_t cap = q->cap ? q->cap * 2 : 16;
    MBLayerOp *ops = realloc(q->ops, cap * sizeof *ops);
    if (!ops) return 0;
    q->ops = ops;
    q->cap = cap;
  }
  op.seq = ++q->next_seq;
  q->ops[q->n++] = op;
  return 1;
}

static inline int mb_layer_op_push_render(MBLayerOpQueue *q, int32_t id, int32_t pw, int32_t ph, double scale,
                                          const float *inst, int32_t count, size_t inst_floats,
                                          uint8_t reads_layers, uint64_t published_seq) {
  MBLayerOp op = {.kind = MB_LAYER_OP_RENDER, .id = id, .pw = pw, .ph = ph, .scale = scale, .count = count};
  op.reads_layers = reads_layers;
  if (count < 0) return 0;
  if (count) {
    if (!inst || !inst_floats || inst_floats > SIZE_MAX / sizeof(float)) return 0;
    size_t bytes = inst_floats * sizeof(float);
    op.inst_copy = malloc(bytes);
    if (!op.inst_copy) return 0;
    memcpy(op.inst_copy, inst, bytes);
  }
  if (mb_layer_op_append(q, op, published_seq)) return 1;
  free(op.inst_copy);
  return 0;
}

static inline int mb_layer_op_push_destroy(MBLayerOpQueue *q, int32_t id, uint64_t published_seq) {
  return mb_layer_op_append(q, (MBLayerOp){.kind = MB_LAYER_OP_DESTROY, .id = id}, published_seq);
}

// The GL thread may skip published frames. Coalesce only within the prefix
// whose glyphs have been uploaded, never against the next frame being made.
static inline int mb_layer_op_take_up_to(MBLayerOpQueue *q, uint64_t max_seq, MBLayerOp **out_ops, size_t *out_n) {
  *out_ops = NULL;
  *out_n = 0;
  size_t n = 0;
  while (n < q->n && q->ops[n].seq <= max_seq) ++n;
  if (!n) return 1;
  MBLayerOp *batch = q->ops;
  if (n == q->n) {
    q->ops = NULL;
    q->n = q->cap = 0;
  } else {
    batch = malloc(n * sizeof *batch);
    if (!batch) return 0;
    memcpy(batch, q->ops, n * sizeof *batch);
    q->n -= n;
    memmove(q->ops, q->ops + n, q->n * sizeof *batch);
  }
  // Compact into the tail, newest first. Only surviving readers can make
  // an earlier version observable. The retained suffix stays in FIFO order.
  size_t first = n;
  for (size_t i = n; i > 0; --i) {
    MBLayerOp op = batch[i - 1];
    if (op.kind == MB_LAYER_OP_RENDER) {
      size_t j = first;
      while (j < n && batch[j].id != op.id && !batch[j].reads_layers) ++j;
      if (j < n && batch[j].id == op.id) {
        free(op.inst_copy);
        continue;
      }
    }
    batch[--first] = op;
  }
  if (first) memmove(batch, batch + first, (n - first) * sizeof *batch);
  *out_ops = batch;
  *out_n = n - first;
  return 1;
}

#endif
