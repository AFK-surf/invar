#ifndef MB_LAYER_OP_QUEUE_H
#define MB_LAYER_OP_QUEUE_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Limits for the Android two-thread async layer, 2D shader/mesh & 3D command queue.
#define MB_LAYER_OP_MAX_SINGLE_BYTES (16u * 1024u * 1024u)
#define MB_LAYER_OP_MAX_QUEUE_BYTES  (32u * 1024u * 1024u)
#define MB_LAYER_OP_MAX_QUEUE_OPS    4096u
#define MB_LAYER_ARENA_DEFAULT_BYTES (1024u * 1024u)
#define MB_LAYER_ARENA_POOL_MAX_KEEP (2u * 1024u * 1024u)
#define MB_LAYER_ARENA_POOL_SLOTS    3

// Enqueue status codes (match gpu3d_err_* semantics: 0=full, -1=invalid, -2=lost, -3=too large).
enum {
  MB_LAYER_OP_TOO_LARGE = -3,
  MB_LAYER_OP_LOST      = -2,
  MB_LAYER_OP_INVALID   = -1,
  MB_LAYER_OP_FULL      =  0,
  MB_LAYER_OP_OK        =  1,
};

// Resource kinds for failure tracking (match ui::Gpu3dResKind order).
enum {
  MB_GPU3D_RES_BUFFER   = 0,
  MB_GPU3D_RES_SAMPLER  = 1,
  MB_GPU3D_RES_PIPELINE = 2,
  MB_GPU3D_RES_TEXTURE  = 3,
};

enum {
  MB_LAYER_OP_RENDER = 0,
  MB_LAYER_OP_DESTROY = 1,
  MB_LAYER_OP_G3_BUFFER = 2,
  MB_LAYER_OP_G3_UPDATE = 3,
  MB_LAYER_OP_G3_TEXTURE = 4,
  MB_LAYER_OP_G3_SAMPLER = 5,
  MB_LAYER_OP_G3_PIPE = 6,
  MB_LAYER_OP_G3_BATCH = 7,
  MB_LAYER_OP_G3_PASS = 8,
  MB_LAYER_OP_G3_DROP_BUFFER = 9,
  MB_LAYER_OP_G3_DROP_TEXTURE = 10,
  MB_LAYER_OP_G3_DROP_SAMPLER = 11,
  MB_LAYER_OP_G3_DROP_PIPE = 12,
  MB_LAYER_OP_G3_RESET = 13,
  MB_LAYER_OP_SHADER_RUN = 14,   // a custom shader into layer `id`
  MB_LAYER_OP_MESH = 15,         // a mesh batch into layer `id`
  MB_LAYER_OP_SHADER_DROP = 16,  // shader `id` let go
  MB_LAYER_OP_UPLOAD_RGBA = 17,  // pure-write RGBA8 pixels into layer `id`
};

static inline int mb_layer_op_is_3d_work(int kind) {
  return kind >= MB_LAYER_OP_G3_BUFFER && kind <= MB_LAYER_OP_G3_PASS;
}

static inline int mb_layer_op_is_3d(int kind) {
  return kind >= MB_LAYER_OP_G3_BUFFER && kind <= MB_LAYER_OP_G3_RESET;
}

// A 2D shader's, mesh's, or RGBA upload's write into a layer.
static inline int mb_layer_op_is_2d_write(int kind) {
  return kind == MB_LAYER_OP_SHADER_RUN || kind == MB_LAYER_OP_MESH || kind == MB_LAYER_OP_UPLOAD_RGBA;
}

// What is handed over even with no new frame of the app's.
static inline int mb_layer_op_is_work(int kind) {
  return mb_layer_op_is_3d_work(kind) || mb_layer_op_is_2d_write(kind);
}

// All but RENDER and DESTROY: done in order, and no RENDER before one is dropped for a RENDER after it.
static inline int mb_layer_op_is_barrier(int kind) { return kind > MB_LAYER_OP_DESTROY; }

static inline int mb_layer_op_is_g3d_drop_or_reset(int kind) {
  return kind >= MB_LAYER_OP_G3_DROP_BUFFER && kind <= MB_LAYER_OP_G3_RESET;
}

typedef struct {
  int32_t w, h, fmt, mips, usage, flags;
  int32_t wrap_s, wrap_t, mag, min_filter, cmp;
  int64_t offset;
  size_t ids_bytes;
  size_t data_bytes;
} MBG3dOpMeta;

// Payload: SHADER_RUN's uniforms then texture ids; MESH's vertices, indices, commands.
typedef struct {
  int32_t shader_id, flags, n_uniforms, n_tex;
  int32_t clear, n_verts, n_indices, n_cmds;
} MBLayer2dMeta;

typedef struct {
  const void *data;
  size_t bytes;
} MBLayerPart;

typedef struct MBLayerArena {
  uint8_t *buf;
  size_t cap, used;
  size_t refs;
  struct MBLayerArena *next;
} MBLayerArena;

// The caller serializes queue access. Detached batches own their payload arenas.
typedef struct {
  int kind;
  int32_t id, pw, ph, count;
  double scale;
  float *inst_copy;       // points into payload/arena for MB_LAYER_OP_RENDER
  uint8_t *payload;       // owned copy (points into arena if arena != NULL)
  size_t payload_len;
  MBLayerArena *arena;
  MBG3dOpMeta g3;
  MBLayer2dMeta d2;
  uint64_t seq;
  uint64_t ctx_gen;
  uint8_t reads_layers;
  uint8_t failed;  // set by the GL thread as it drains
} MBLayerOp;

typedef struct {
  MBLayerOp *ops;
  size_t n, cap;
  size_t queued_bytes;
  uint64_t next_seq;
  uint64_t ctx_gen;
  MBLayerArena *active_arena;
  MBLayerArena *arena_pool[MB_LAYER_ARENA_POOL_SLOTS];
  int arena_pool_n;
  MBLayerOp *batch_pool[MB_LAYER_ARENA_POOL_SLOTS];
  size_t batch_pool_cap[MB_LAYER_ARENA_POOL_SLOTS];
  int batch_pool_n;
  // Counters for deterministic allocation tests.
  uint64_t arena_allocs;
  uint64_t batch_allocs;
} MBLayerOpQueue;

static inline void mb_layer_op_ensure_ctx_gen(MBLayerOpQueue *q) {
  if (q->ctx_gen == 0) q->ctx_gen = 1;
}

static inline MBLayerArena *mb_layer_arena_take(MBLayerOpQueue *q, size_t need) {
  if (need <= MB_LAYER_ARENA_DEFAULT_BYTES && q->arena_pool_n > 0) {
    MBLayerArena *a = q->arena_pool[--q->arena_pool_n];
    q->arena_pool[q->arena_pool_n] = NULL;
    a->used = 0;
    a->refs = 0;
    a->next = NULL;
    return a;
  }
  size_t cap = need > MB_LAYER_ARENA_DEFAULT_BYTES ? need : MB_LAYER_ARENA_DEFAULT_BYTES;
  MBLayerArena *a = (MBLayerArena *)calloc(1, sizeof *a);
  if (!a) return NULL;
  a->buf = (uint8_t *)malloc(cap);
  if (!a->buf) {
    free(a);
    return NULL;
  }
  a->cap = cap;
  q->arena_allocs++;
  return a;
}

static inline void mb_layer_arena_put(MBLayerOpQueue *q, MBLayerArena *a) {
  if (!a) return;
  if (a->refs > 0) {
    a->refs--;
    if (a->refs > 0) return;
  }
  if (q && a->cap <= MB_LAYER_ARENA_POOL_MAX_KEEP && q->arena_pool_n < MB_LAYER_ARENA_POOL_SLOTS) {
    a->used = 0;
    a->next = NULL;
    q->arena_pool[q->arena_pool_n++] = a;
    return;
  }
  free(a->buf);
  free(a);
}

static inline uint8_t *mb_layer_queue_alloc_bytes(MBLayerOpQueue *q, size_t bytes, MBLayerArena **out_arena) {
  *out_arena = NULL;
  if (!bytes) return NULL;
  if (bytes > MB_LAYER_ARENA_DEFAULT_BYTES) {
    // Dedicated arena for oversized ops (e.g. 4.88 MB startup buffer): freed after drain.
    MBLayerArena *big = mb_layer_arena_take(q, bytes);
    if (!big) return NULL;
    big->used = bytes;
    big->refs = 1;
    *out_arena = big;
    return big->buf;
  }
  size_t aligned = (bytes + 15u) & ~(size_t)15u;
  if (aligned < bytes) return NULL;
  MBLayerArena *a = q->active_arena;
  if (!a || aligned > a->cap - a->used) {
    if (a) mb_layer_arena_put(q, a);  // drop queue's active-slot ref
    a = mb_layer_arena_take(q, aligned);
    if (!a) {
      q->active_arena = NULL;
      return NULL;
    }
    a->refs = 1;  // held by queue as active_arena
    q->active_arena = a;
  }
  uint8_t *p = a->buf + a->used;
  a->used += aligned;
  a->refs++;
  *out_arena = a;
  return p;
}

static inline void mb_layer_op_release_payload(MBLayerOpQueue *q, MBLayerOp *op) {
  if (op->arena) {
    mb_layer_arena_put(q, op->arena);
    op->arena = NULL;
  } else {
    free(op->payload);
  }
  op->payload = NULL;
  op->inst_copy = NULL;
  op->payload_len = 0;
}

static inline void mb_layer_op_free_batch_q(MBLayerOpQueue *q, MBLayerOp *ops, size_t n, size_t cap) {
  for (size_t i = 0; i < n; ++i) mb_layer_op_release_payload(q, &ops[i]);
  if (!ops) return;
  if (q && cap > 0 && cap <= MB_LAYER_OP_MAX_QUEUE_OPS && q->batch_pool_n < MB_LAYER_ARENA_POOL_SLOTS) {
    q->batch_pool[q->batch_pool_n] = ops;
    q->batch_pool_cap[q->batch_pool_n] = cap;
    q->batch_pool_n++;
    return;
  }
  free(ops);
}

static inline void mb_layer_op_free_batch(MBLayerOp *ops, size_t n) {
  mb_layer_op_free_batch_q(NULL, ops, n, 0);
}

static inline void mb_layer_op_discard_all(MBLayerOpQueue *q) {
  for (size_t i = 0; i < q->n; ++i) mb_layer_op_release_payload(q, &q->ops[i]);
  free(q->ops);
  q->ops = NULL;
  q->n = q->cap = 0;
  q->queued_bytes = 0;
  if (q->active_arena) {
    mb_layer_arena_put(q, q->active_arena);
    q->active_arena = NULL;
  }
}

// As discard_all, for a GL context gone or a frame let go, but keeps SHADER_DROPs: a shader's source outlives its
// context, so one never let go would be kept for good.
static inline void mb_layer_op_discard_stale(MBLayerOpQueue *q) {
  size_t kept = 0;
  for (size_t i = 0; i < q->n; ++i) {
    if (q->ops[i].kind == MB_LAYER_OP_SHADER_DROP) q->ops[kept++] = q->ops[i];
    else mb_layer_op_release_payload(q, &q->ops[i]);
  }
  q->n = kept;
  if (!kept) {
    mb_layer_op_discard_all(q);
    return;
  }
  q->queued_bytes = 0;
  if (q->active_arena) {
    mb_layer_arena_put(q, q->active_arena);
    q->active_arena = NULL;
  }
}

static inline void mb_layer_op_destroy_pools(MBLayerOpQueue *q) {
  mb_layer_op_discard_all(q);
  for (int i = 0; i < q->arena_pool_n; ++i) {
    free(q->arena_pool[i]->buf);
    free(q->arena_pool[i]);
    q->arena_pool[i] = NULL;
  }
  q->arena_pool_n = 0;
  for (int i = 0; i < q->batch_pool_n; ++i) {
    free(q->batch_pool[i]);
    q->batch_pool[i] = NULL;
    q->batch_pool_cap[i] = 0;
  }
  q->batch_pool_n = 0;
}

static inline void mb_layer_op_seal_frame(MBLayerOpQueue *q) {
  if (q->active_arena) {
    mb_layer_arena_put(q, q->active_arena);
    q->active_arena = NULL;
  }
}

static inline uint64_t mb_layer_op_advance_ctx_gen(MBLayerOpQueue *q) {
  mb_layer_op_ensure_ctx_gen(q);
  mb_layer_op_discard_stale(q);
  if (q->ctx_gen < UINT64_MAX) q->ctx_gen++;
  for (size_t i = 0; i < q->n; ++i) q->ops[i].ctx_gen = q->ctx_gen;
  return q->ctx_gen;
}

static inline int mb_layer_op_has_after(const MBLayerOpQueue *q, uint64_t seq) {
  return q->n && q->ops[q->n - 1].seq > seq;
}

static inline int mb_layer_op_has_render_after(const MBLayerOpQueue *q, uint64_t seq) {
  for (size_t i = q->n; i && q->ops[i - 1].seq > seq; --i)
    if (q->ops[i - 1].kind == MB_LAYER_OP_RENDER) return 1;
  return 0;
}

static inline int mb_layer_op_has_work_after(const MBLayerOpQueue *q, uint64_t seq) {
  for (size_t i = q->n; i && q->ops[i - 1].seq > seq; --i)
    if (mb_layer_op_is_work(q->ops[i - 1].kind)) return 1;
  return 0;
}

static inline int mb_layer_op_append(MBLayerOpQueue *q, MBLayerOp op, uint64_t published_seq) {
  mb_layer_op_ensure_ctx_gen(q);
  if (q->next_seq == UINT64_MAX) return 0;
  // Only legacy 2D full-overwrite RENDER ops coalesce. Any later kind or reader is a strict barrier.
  if (op.kind == MB_LAYER_OP_UPLOAD_RGBA && q->n > 0) {
    // Consecutive unpublished full-overwrite RGBA uploads to the same layer and dimensions with no intervening op
    // coalesce (different dimensions would skip texture recreation and preserve stale mipmap state).
    MBLayerOp *prev = &q->ops[q->n - 1];
    if (prev->seq > published_seq && prev->kind == MB_LAYER_OP_UPLOAD_RGBA && prev->id == op.id &&
        prev->pw == op.pw && prev->ph == op.ph && !prev->reads_layers) {
      if (q->queued_bytes >= prev->payload_len) q->queued_bytes -= prev->payload_len;
      else q->queued_bytes = 0;
      mb_layer_op_release_payload(q, prev);
      op.seq = ++q->next_seq;
      if (!op.ctx_gen) op.ctx_gen = q->ctx_gen;
      *prev = op;
      q->queued_bytes += op.payload_len;
      return 1;
    }
  }
  if (op.kind == MB_LAYER_OP_RENDER || op.kind == MB_LAYER_OP_DESTROY) {
    for (size_t i = q->n; i && q->ops[i - 1].seq > published_seq; --i) {
      MBLayerOp *prev = &q->ops[i - 1];
      if (mb_layer_op_is_barrier(prev->kind) || prev->reads_layers) break;
      if (prev->kind != MB_LAYER_OP_RENDER) continue;
      if (prev->id != op.id) continue;
      if (q->queued_bytes >= prev->payload_len) q->queued_bytes -= prev->payload_len;
      else q->queued_bytes = 0;
      mb_layer_op_release_payload(q, prev);
      memmove(prev, prev + 1, (q->n - i) * sizeof *prev);
      --q->n;
      break;
    }
  }
  if (q->n == q->cap) {
    if (!q->ops && q->batch_pool_n > 0) {
      size_t pcap = 0;
      int best = 0;
      for (int i = 1; i < q->batch_pool_n; ++i)
        if (q->batch_pool_cap[i] > q->batch_pool_cap[best]) best = i;
      MBLayerOp *ops = q->batch_pool[best];
      pcap = q->batch_pool_cap[best];
      q->batch_pool[best] = q->batch_pool[--q->batch_pool_n];
      q->batch_pool_cap[best] = q->batch_pool_cap[q->batch_pool_n];
      q->batch_pool[q->batch_pool_n] = NULL;
      q->batch_pool_cap[q->batch_pool_n] = 0;
      q->ops = ops;
      q->cap = pcap;
    } else {
      if (q->cap > SIZE_MAX / sizeof *q->ops / 2) return 0;
      size_t cap = q->cap ? q->cap * 2 : 16;
      MBLayerOp *ops = (MBLayerOp *)realloc(q->ops, cap * sizeof *ops);
      if (!ops) return 0;
      q->ops = ops;
      q->cap = cap;
    }
  }
  op.seq = ++q->next_seq;
  if (!op.ctx_gen) op.ctx_gen = q->ctx_gen;
  q->ops[q->n++] = op;
  q->queued_bytes += op.payload_len;
  return 1;
}

static inline int mb_layer_op_push_render(MBLayerOpQueue *q, int32_t id, int32_t pw, int32_t ph, double scale,
                                          const float *inst, int32_t count, size_t inst_floats,
                                          uint8_t reads_layers, uint64_t published_seq) {
  mb_layer_op_ensure_ctx_gen(q);
  MBLayerOp op = {0};
  op.kind = MB_LAYER_OP_RENDER;
  op.id = id;
  op.pw = pw;
  op.ph = ph;
  op.scale = scale;
  op.count = count;
  op.reads_layers = reads_layers;
  op.ctx_gen = q->ctx_gen;
  if (count < 0) return 0;
  if (count) {
    if (!inst || !inst_floats || inst_floats > SIZE_MAX / sizeof(float)) return 0;
    size_t bytes = inst_floats * sizeof(float);
    uint8_t *p = mb_layer_queue_alloc_bytes(q, bytes, &op.arena);
    if (!p) return 0;
    memcpy(p, inst, bytes);
    op.payload = p;
    op.inst_copy = (float *)p;
    op.payload_len = bytes;
  }
  if (mb_layer_op_append(q, op, published_seq)) return 1;
  mb_layer_op_release_payload(q, &op);
  return 0;
}

static inline int mb_layer_op_push_render_owned(MBLayerOpQueue *q, int32_t id, int32_t pw, int32_t ph, double scale,
                                                float *inst_owned, int32_t count, size_t inst_bytes,
                                                uint8_t reads_layers, uint64_t published_seq) {
  mb_layer_op_ensure_ctx_gen(q);
  MBLayerOp op = {0};
  op.kind = MB_LAYER_OP_RENDER;
  op.id = id;
  op.pw = pw;
  op.ph = ph;
  op.scale = scale;
  op.count = count;
  op.reads_layers = reads_layers;
  op.ctx_gen = q->ctx_gen;
  if (count < 0) {
    free(inst_owned);
    return 0;
  }
  if (count > 0) {
    if (!inst_owned || !inst_bytes) {
      free(inst_owned);
      return 0;
    }
    op.payload = (uint8_t *)inst_owned;
    op.inst_copy = inst_owned;
    op.payload_len = inst_bytes;
  } else if (inst_owned) {
    free(inst_owned);
  }
  if (mb_layer_op_append(q, op, published_seq)) return 1;
  mb_layer_op_release_payload(q, &op);
  return 0;
}

static inline int mb_layer_op_push_destroy(MBLayerOpQueue *q, int32_t id, uint64_t published_seq) {
  mb_layer_op_ensure_ctx_gen(q);
  MBLayerOp op = {0};
  op.kind = MB_LAYER_OP_DESTROY;
  op.id = id;
  op.ctx_gen = q->ctx_gen;
  return mb_layer_op_append(q, op, published_seq);
}

// `op` queued with its payload copied, `parts` one after another. `capped`: refused once the queue is full.
static inline int mb_layer_op_push_parts(MBLayerOpQueue *q, MBLayerOp op, const MBLayerPart *parts, int n_parts,
                                         int capped, uint64_t published_seq) {
  size_t total = 0;
  for (int i = 0; i < n_parts; ++i) {
    if (parts[i].bytes > 0 && !parts[i].data) return MB_LAYER_OP_INVALID;
    if (parts[i].bytes > SIZE_MAX - total) return MB_LAYER_OP_INVALID;
    total += parts[i].bytes;
  }
  if (total > MB_LAYER_OP_MAX_SINGLE_BYTES) return MB_LAYER_OP_TOO_LARGE;
  if (capped) {
    if (q->n >= MB_LAYER_OP_MAX_QUEUE_OPS) return MB_LAYER_OP_FULL;
    if (total > MB_LAYER_OP_MAX_QUEUE_BYTES - (q->queued_bytes < MB_LAYER_OP_MAX_QUEUE_BYTES
                                                   ? q->queued_bytes
                                                   : MB_LAYER_OP_MAX_QUEUE_BYTES)) {
      return MB_LAYER_OP_FULL;
    }
  }
  op.ctx_gen = q->ctx_gen;
  if (total > 0) {
    uint8_t *p = mb_layer_queue_alloc_bytes(q, total, &op.arena);
    if (!p) return MB_LAYER_OP_FULL;
    op.payload = p;
    op.payload_len = total;
    for (int i = 0; i < n_parts; ++i) {
      if (parts[i].bytes > 0) memcpy(p, parts[i].data, parts[i].bytes);
      p += parts[i].bytes;
    }
  }
  if (mb_layer_op_append(q, op, published_seq)) return MB_LAYER_OP_OK;
  mb_layer_op_release_payload(q, &op);
  return MB_LAYER_OP_FULL;
}

static inline int mb_layer_op_push_g3d(MBLayerOpQueue *q, int kind, int32_t id, const MBG3dOpMeta *meta,
                                       const int32_t *ids, const uint8_t *data,
                                       uint8_t reads_layers, uint64_t expected_ctx_gen,
                                       uint64_t published_seq) {
  mb_layer_op_ensure_ctx_gen(q);
  if (!mb_layer_op_is_3d(kind)) return MB_LAYER_OP_INVALID;
  if (expected_ctx_gen && expected_ctx_gen != q->ctx_gen) return MB_LAYER_OP_LOST;
  MBLayerOp op = {0};
  op.kind = kind;
  op.id = id;
  op.reads_layers = reads_layers;
  if (meta) op.g3 = *meta;
  const MBLayerPart parts[2] = {{ids, op.g3.ids_bytes}, {data, op.g3.data_bytes}};
  return mb_layer_op_push_parts(q, op, parts, 2, !mb_layer_op_is_g3d_drop_or_reset(kind), published_seq);
}

// At most 64 uniforms and 4 textures are taken, as gl_shader_run does.
static inline int mb_layer_op_push_shader_run(MBLayerOpQueue *q, int32_t shader_id, int32_t target_layer_id,
                                              int32_t pw, int32_t ph, const double *uniforms, int32_t n_uniforms,
                                              const int32_t *tex_ids, int32_t n_tex, int32_t flags,
                                              uint64_t published_seq) {
  mb_layer_op_ensure_ctx_gen(q);
  if (n_uniforms < 0 || n_tex < 0) return MB_LAYER_OP_INVALID;
  MBLayerOp op = {0};
  op.kind = MB_LAYER_OP_SHADER_RUN;
  op.id = target_layer_id;
  op.pw = pw;
  op.ph = ph;
  op.reads_layers = 1;
  op.d2.shader_id = shader_id;
  op.d2.flags = flags;
  op.d2.n_uniforms = n_uniforms > 64 ? 64 : n_uniforms;
  op.d2.n_tex = n_tex > 4 ? 4 : n_tex;
  const MBLayerPart parts[2] = {{uniforms, (size_t)op.d2.n_uniforms * sizeof(double)},
                                {tex_ids, (size_t)op.d2.n_tex * sizeof(int32_t)}};
  return mb_layer_op_push_parts(q, op, parts, 2, 1, published_seq);
}

// 4 floats a vertex, 24 a command (gl_mesh_draw_batch).
static inline int mb_layer_op_push_mesh(MBLayerOpQueue *q, int32_t target_layer_id, int32_t pw, int32_t ph,
                                        int32_t clear, const float *verts, int32_t n_verts, const int32_t *indices,
                                        int32_t n_indices, const float *cmds, int32_t n_cmds,
                                        uint64_t published_seq) {
  mb_layer_op_ensure_ctx_gen(q);
  if (n_verts < 0 || n_indices < 0 || n_cmds < 0) return MB_LAYER_OP_INVALID;
  if ((size_t)n_verts > MB_LAYER_OP_MAX_SINGLE_BYTES / (4u * sizeof(float)) ||
      (size_t)n_indices > MB_LAYER_OP_MAX_SINGLE_BYTES / sizeof(int32_t) ||
      (size_t)n_cmds > MB_LAYER_OP_MAX_SINGLE_BYTES / (24u * sizeof(float))) return MB_LAYER_OP_TOO_LARGE;
  MBLayerOp op = {0};
  op.kind = MB_LAYER_OP_MESH;
  op.id = target_layer_id;
  op.pw = pw;
  op.ph = ph;
  op.reads_layers = 1;
  op.d2.clear = clear;
  op.d2.n_verts = n_verts;
  op.d2.n_indices = n_indices;
  op.d2.n_cmds = n_cmds;
  const MBLayerPart parts[3] = {{verts, (size_t)n_verts * 4u * sizeof(float)},
                                {indices, (size_t)n_indices * sizeof(int32_t)},
                                {cmds, (size_t)n_cmds * 24u * sizeof(float)}};
  return mb_layer_op_push_parts(q, op, parts, 3, 1, published_seq);
}

static inline int mb_layer_op_push_shader_drop(MBLayerOpQueue *q, int32_t shader_id, uint64_t published_seq) {
  mb_layer_op_ensure_ctx_gen(q);
  MBLayerOp op = {0};
  op.kind = MB_LAYER_OP_SHADER_DROP;
  op.id = shader_id;
  return mb_layer_op_push_parts(q, op, NULL, 0, 0, published_seq);
}

// Pure-write RGBA8 upload into layer `target_layer_id` (copies exactly pw * ph * 4 bytes).
static inline int mb_layer_op_push_upload_rgba(MBLayerOpQueue *q, int32_t target_layer_id,
                                               int32_t pw, int32_t ph, const uint8_t *rgba, int32_t len,
                                               uint64_t published_seq) {
  mb_layer_op_ensure_ctx_gen(q);
  if (target_layer_id <= 0 || pw <= 0 || ph <= 0 || pw > 16384 || ph > 16384 || !rgba || len <= 0)
    return MB_LAYER_OP_INVALID;
  size_t need = (size_t)pw * 4u * (size_t)ph;
  if ((size_t)len < need) return MB_LAYER_OP_INVALID;
  MBLayerOp op = {0};
  op.kind = MB_LAYER_OP_UPLOAD_RGBA;
  op.id = target_layer_id;
  op.pw = pw;
  op.ph = ph;
  op.reads_layers = 0;
  const MBLayerPart parts[1] = {{rgba, need}};
  return mb_layer_op_push_parts(q, op, parts, 1, 1, published_seq);
}

// Atomically adopts the current context generation (after old handles were marked dead and before
// gpu_surface_epoch advances) and enqueues G3_RESET. Caller holds queue lock.
static inline int mb_layer_op_reset_adopt_gen(MBLayerOpQueue *q, uint64_t *app_ctx_gen,
                                              uint64_t published_seq) {
  mb_layer_op_ensure_ctx_gen(q);
  if (app_ctx_gen) *app_ctx_gen = q->ctx_gen;
  return mb_layer_op_push_g3d(q, MB_LAYER_OP_G3_RESET, 0, NULL, NULL, NULL, 0, 0, published_seq);
}

// Frame-publish boundary shared by Native_publish and unit tests: also seals an ops-only handoff
// when has_frame == 0 (e.g. idle resource preloading where fm_publish() returns 0).
static inline int mb_layer_op_publish_step(MBLayerOpQueue *q, int has_frame,
                                           uint64_t *published_seq, int *last_pub_had_3d) {
  int has_work = mb_layer_op_has_work_after(q, *published_seq);
  if (!has_frame && !has_work) return 0;
  if (last_pub_had_3d) *last_pub_had_3d = has_work;  // (2D shaders and meshes count too)
  mb_layer_op_seal_frame(q);
  *published_seq = q->next_seq;
  return 1;
}

// Frame-take boundary shared by Native_take and unit tests: advances taken_seq for an ops-only
// handoff when shown == 1 so Native.draw drains queued work even with no new 2D frame.
static inline int mb_layer_op_take_step(int has_frame, int shown, uint64_t *taken_seq,
                                        uint64_t published_seq, int *out_ops_only) {
  int has_ops = (*taken_seq < published_seq);
  if (!has_frame && (!shown || !has_ops)) {
    if (out_ops_only) *out_ops_only = 0;
    return 0;
  }
  *taken_seq = published_seq;
  if (out_ops_only) *out_ops_only = (!has_frame && shown && has_ops);
  return 1;
}

static inline MBLayerOp *mb_layer_batch_take(MBLayerOpQueue *q, size_t need, size_t *out_cap) {
  for (int i = q->batch_pool_n - 1; i >= 0; --i) {
    if (q->batch_pool_cap[i] >= need) {
      MBLayerOp *b = q->batch_pool[i];
      *out_cap = q->batch_pool_cap[i];
      q->batch_pool[i] = q->batch_pool[--q->batch_pool_n];
      q->batch_pool_cap[i] = q->batch_pool_cap[q->batch_pool_n];
      q->batch_pool[q->batch_pool_n] = NULL;
      q->batch_pool_cap[q->batch_pool_n] = 0;
      return b;
    }
  }
  size_t cap = need < 64u ? 64u : need;
  MBLayerOp *b = (MBLayerOp *)malloc(cap * sizeof *b);
  if (!b) {
    *out_cap = 0;
    return NULL;
  }
  q->batch_allocs++;
  *out_cap = cap;
  return b;
}

// The GL thread may skip published frames. Coalesce only legacy 2D RENDER ops within the prefix
// whose glyphs have been uploaded; every later kind is a strict FIFO barrier and never dropped.
static inline int mb_layer_op_take_up_to_cap(MBLayerOpQueue *q, uint64_t max_seq,
                                             MBLayerOp **out_ops, size_t *out_n, size_t *out_cap) {
  *out_ops = NULL;
  *out_n = 0;
  if (out_cap) *out_cap = 0;
  size_t n = 0;
  while (n < q->n && q->ops[n].seq <= max_seq) ++n;
  if (!n) return 1;
  mb_layer_op_ensure_ctx_gen(q);
  size_t batch_cap = 0;
  MBLayerOp *batch = NULL;
  if (n == q->n) {
    batch = q->ops;
    batch_cap = q->cap;
    q->ops = NULL;
    q->n = q->cap = 0;
    q->queued_bytes = 0;
  } else {
    batch = mb_layer_batch_take(q, n, &batch_cap);
    if (!batch) return 0;
    memcpy(batch, q->ops, n * sizeof *batch);
    size_t moved_bytes = 0;
    for (size_t i = 0; i < n; ++i) moved_bytes += batch[i].payload_len;
    if (q->queued_bytes >= moved_bytes) q->queued_bytes -= moved_bytes;
    else q->queued_bytes = 0;
    q->n -= n;
    memmove(q->ops, q->ops + n, q->n * sizeof *batch);
  }
  // Compact into the tail, newest first. Drop stale ctx_gen ops and superseded 2D RENDERs.
  size_t first = n;
  for (size_t i = n; i > 0; --i) {
    MBLayerOp op = batch[i - 1];
    if (op.ctx_gen && op.ctx_gen != q->ctx_gen) {
      mb_layer_op_release_payload(q, &op);
      continue;
    }
    if (op.kind == MB_LAYER_OP_RENDER) {
      size_t j = first;
      while (j < n && batch[j].id != op.id && !batch[j].reads_layers && !mb_layer_op_is_barrier(batch[j].kind)) ++j;
      if (j < n && batch[j].kind <= MB_LAYER_OP_DESTROY && batch[j].id == op.id) {
        mb_layer_op_release_payload(q, &op);
        continue;
      }
    }
    batch[--first] = op;
  }
  if (first) memmove(batch, batch + first, (n - first) * sizeof *batch);
  *out_ops = batch;
  *out_n = n - first;
  if (out_cap) *out_cap = batch_cap;
  return 1;
}

static inline int mb_layer_op_take_up_to(MBLayerOpQueue *q, uint64_t max_seq, MBLayerOp **out_ops, size_t *out_n) {
  return mb_layer_op_take_up_to_cap(q, max_seq, out_ops, out_n, NULL);
}

// Per-object failure state table keyed by (kind, id) with ctx_gen.
// Bounded strictly by live object count: never overflows and never marks healthy objects dead.
typedef struct {
  uint8_t state;  // 0 = empty, 1 = live, 2 = tombstone
  uint8_t kind;
  int32_t id;
  uint64_t ctx_gen;
} MBGpu3dFailSlot;

typedef struct {
  MBGpu3dFailSlot *slots;
  size_t cap, count, used;
  int dirty;  // 1 when unread failure entries exist
} MBGpu3dFailTable;

static inline uint32_t mb_gpu3d_fail_hash(uint8_t kind, int32_t id) {
  uint32_t x = ((uint32_t)kind << 28) ^ (uint32_t)id;
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return x;
}

static inline int mb_gpu3d_fail_grow(MBGpu3dFailTable *t, size_t new_cap) {
  MBGpu3dFailSlot *ns = (MBGpu3dFailSlot *)calloc(new_cap, sizeof *ns);
  if (!ns) return 0;
  size_t mask = new_cap - 1u;
  for (size_t i = 0; i < t->cap; ++i) {
    if (t->slots[i].state != 1) continue;
    size_t idx = (size_t)mb_gpu3d_fail_hash(t->slots[i].kind, t->slots[i].id) & mask;
    while (ns[idx].state == 1) idx = (idx + 1u) & mask;
    ns[idx] = t->slots[i];
  }
  free(t->slots);
  t->slots = ns;
  t->cap = new_cap;
  t->used = t->count;
  return 1;
}

// Records (kind, id, ctx_gen) as failed. Returns 1 iff dirty transitioned 0 -> 1 (coalesced wake).
static inline int mb_gpu3d_fail_record(MBGpu3dFailTable *t, uint8_t kind, int32_t id, uint64_t ctx_gen) {
  if (id <= 0) return 0;
  if (!t->slots || (t->used + 1u) * 10u >= t->cap * 7u) {
    size_t nc = t->cap ? t->cap * 2u : 32u;
    if (t->count * 4u < t->cap && t->cap >= 32u) nc = t->cap;
    if (!mb_gpu3d_fail_grow(t, nc)) return 0;
  }
  size_t mask = t->cap - 1u;
  size_t idx = (size_t)mb_gpu3d_fail_hash(kind, id) & mask;
  size_t first_tomb = (size_t)-1;
  for (;;) {
    MBGpu3dFailSlot *s = &t->slots[idx];
    if (s->state == 0) {
      size_t put = first_tomb != (size_t)-1 ? first_tomb : idx;
      if (first_tomb == (size_t)-1) t->used++;
      t->slots[put] = (MBGpu3dFailSlot){.state = 1, .kind = kind, .id = id, .ctx_gen = ctx_gen};
      t->count++;
      int wake = !t->dirty;
      t->dirty = 1;
      return wake;
    }
    if (s->state == 1 && s->kind == kind && s->id == id) {
      s->ctx_gen = ctx_gen;
      int wake = !t->dirty;
      t->dirty = 1;
      return wake;
    }
    if (s->state == 2 && first_tomb == (size_t)-1) first_tomb = idx;
    idx = (idx + 1u) & mask;
  }
}

static inline void mb_gpu3d_fail_remove(MBGpu3dFailTable *t, uint8_t kind, int32_t id) {
  if (!t->slots || !t->count || id <= 0) return;
  size_t mask = t->cap - 1u;
  size_t idx = (size_t)mb_gpu3d_fail_hash(kind, id) & mask;
  for (;;) {
    MBGpu3dFailSlot *s = &t->slots[idx];
    if (s->state == 0) return;
    if (s->state == 1 && s->kind == kind && s->id == id) {
      s->state = 2;
      t->count--;
      if (!t->count) t->dirty = 0;
      return;
    }
    idx = (idx + 1u) & mask;
  }
}

static inline int mb_gpu3d_fail_has(const MBGpu3dFailTable *t, uint8_t kind, int32_t id) {
  if (!t->slots || !t->count || id <= 0) return 0;
  size_t mask = t->cap - 1u;
  size_t idx = (size_t)mb_gpu3d_fail_hash(kind, id) & mask;
  for (; t->slots[idx].state != 0; idx = (idx + 1u) & mask) {
    if (t->slots[idx].state == 1 && t->slots[idx].kind == kind && t->slots[idx].id == id) return 1;
  }
  return 0;
}

static inline void mb_gpu3d_fail_clear(MBGpu3dFailTable *t) {
  free(t->slots);
  t->slots = NULL;
  t->cap = t->count = t->used = 0;
  t->dirty = 0;
}

// Pops up to `max_pairs` matching (kind, id) pairs into `out_pairs` (2 * max_pairs ints).
// Entries from older ctx_gen values are dropped silently. Clears `dirty` once empty.
static inline int32_t mb_gpu3d_fail_take(MBGpu3dFailTable *t, uint64_t expected_ctx_gen,
                                         int32_t *out_pairs, int32_t max_pairs) {
  if (!t->slots || !t->count || !out_pairs || max_pairs <= 0) return 0;
  int32_t taken = 0;
  for (size_t i = 0; i < t->cap && taken < max_pairs; ++i) {
    MBGpu3dFailSlot *s = &t->slots[i];
    if (s->state != 1) continue;
    if (expected_ctx_gen && s->ctx_gen != expected_ctx_gen) {
      s->state = 2;
      t->count--;
      continue;
    }
    out_pairs[(size_t)taken * 2u] = (int32_t)s->kind;
    out_pairs[(size_t)taken * 2u + 1u] = s->id;
    s->state = 2;
    t->count--;
    taken++;
  }
  if (!t->count) t->dirty = 0;
  return taken;
}

// Per-pipeline compilation status table (matches hostapi::gpu3d_pipeline_* values:
// -1 = failed, 0 = pending, 1 = ready). Keyed by id with ctx_gen; unseen or stale ids return -1.
typedef struct {
  uint8_t state;   // 0 = empty, 1 = live, 2 = tombstone
  int8_t status;   // -1 = failed, 0 = pending, 1 = ready
  int32_t id;
  uint64_t ctx_gen;
} MBGpu3dPipeSlot;

typedef struct {
  MBGpu3dPipeSlot *slots;
  size_t cap, count, used;
} MBGpu3dPipeTable;

static inline int mb_gpu3d_pipe_grow(MBGpu3dPipeTable *t, size_t new_cap) {
  MBGpu3dPipeSlot *ns = (MBGpu3dPipeSlot *)calloc(new_cap, sizeof *ns);
  if (!ns) return 0;
  size_t mask = new_cap - 1u;
  for (size_t i = 0; i < t->cap; ++i) {
    if (t->slots[i].state != 1) continue;
    size_t idx = (size_t)mb_gpu3d_fail_hash(MB_GPU3D_RES_PIPELINE, t->slots[i].id) & mask;
    while (ns[idx].state == 1) idx = (idx + 1u) & mask;
    ns[idx] = t->slots[i];
  }
  free(t->slots);
  t->slots = ns;
  t->cap = new_cap;
  t->used = t->count;
  return 1;
}

static inline void mb_gpu3d_pipe_set(MBGpu3dPipeTable *t, int32_t id, uint64_t ctx_gen, int8_t status) {
  if (id <= 0) return;
  if (!t->slots || (t->used + 1u) * 10u >= t->cap * 7u) {
    size_t nc = t->cap ? t->cap * 2u : 32u;
    if (t->count * 4u < t->cap && t->cap >= 32u) nc = t->cap;
    if (!mb_gpu3d_pipe_grow(t, nc)) return;
  }
  size_t mask = t->cap - 1u;
  size_t idx = (size_t)mb_gpu3d_fail_hash(MB_GPU3D_RES_PIPELINE, id) & mask;
  size_t first_tomb = (size_t)-1;
  for (;;) {
    MBGpu3dPipeSlot *s = &t->slots[idx];
    if (s->state == 0) {
      size_t put = first_tomb != (size_t)-1 ? first_tomb : idx;
      if (first_tomb == (size_t)-1) t->used++;
      t->slots[put] = (MBGpu3dPipeSlot){.state = 1, .status = status, .id = id, .ctx_gen = ctx_gen};
      t->count++;
      return;
    }
    if (s->state == 1 && s->id == id) {
      s->ctx_gen = ctx_gen;
      s->status = status;
      return;
    }
    if (s->state == 2 && first_tomb == (size_t)-1) first_tomb = idx;
    idx = (idx + 1u) & mask;
  }
}

static inline int mb_gpu3d_pipe_finish(MBGpu3dPipeTable *t, int32_t id, uint64_t expected_ctx_gen, int8_t status) {
  if (!t->slots || !t->count || id <= 0) return 0;
  size_t mask = t->cap - 1u;
  size_t idx = (size_t)mb_gpu3d_fail_hash(MB_GPU3D_RES_PIPELINE, id) & mask;
  for (;;) {
    MBGpu3dPipeSlot *s = &t->slots[idx];
    if (s->state == 0) return 0;
    if (s->state == 1 && s->id == id) {
      if (s->status != 0 || (expected_ctx_gen && s->ctx_gen != expected_ctx_gen)) return 0;
      s->status = status;
      return 1;
    }
    idx = (idx + 1u) & mask;
  }
}

static inline int32_t mb_gpu3d_pipe_get(const MBGpu3dPipeTable *t, int32_t id, uint64_t expected_ctx_gen) {
  if (!t->slots || !t->count || id <= 0) return -1;
  size_t mask = t->cap - 1u;
  size_t idx = (size_t)mb_gpu3d_fail_hash(MB_GPU3D_RES_PIPELINE, id) & mask;
  for (;;) {
    const MBGpu3dPipeSlot *s = &t->slots[idx];
    if (s->state == 0) return -1;
    if (s->state == 1 && s->id == id) {
      if (expected_ctx_gen && s->ctx_gen != expected_ctx_gen) return -1;
      return (int32_t)s->status;
    }
    idx = (idx + 1u) & mask;
  }
}

static inline void mb_gpu3d_pipe_remove(MBGpu3dPipeTable *t, int32_t id) {
  if (!t->slots || !t->count || id <= 0) return;
  size_t mask = t->cap - 1u;
  size_t idx = (size_t)mb_gpu3d_fail_hash(MB_GPU3D_RES_PIPELINE, id) & mask;
  for (;;) {
    MBGpu3dPipeSlot *s = &t->slots[idx];
    if (s->state == 0) return;
    if (s->state == 1 && s->id == id) {
      s->state = 2;
      t->count--;
      return;
    }
    idx = (idx + 1u) & mask;
  }
}

static inline void mb_gpu3d_pipe_clear(MBGpu3dPipeTable *t) {
  free(t->slots);
  t->slots = NULL;
  t->cap = t->count = t->used = 0;
}

#endif
