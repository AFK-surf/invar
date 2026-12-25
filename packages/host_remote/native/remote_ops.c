// Platform-neutral V2 operation stream state machine of the remote host.
// Plain C11 (no OS headers); see remote_ops.h for contracts.
#include "remote_ops.h"
#include "../../host/native/gpu3d_exec.h"
#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(IV_G3D_CAP_SUPPORTED == MB_GPU3D_CAP_SUPPORTED &&
               IV_G3D_CAP_MSAA_4X == MB_GPU3D_CAP_MSAA_4X &&
               IV_G3D_CAP_FLOAT_TARGETS == MB_GPU3D_CAP_FLOAT_TARGETS &&
               IV_G3D_CAP_FLOAT_MSAA == MB_GPU3D_CAP_FLOAT_MSAA &&
               IV_G3D_CAP_DEPTH_SAMPLE == MB_GPU3D_CAP_DEPTH_SAMPLE &&
               IV_G3D_CAP_DEPTH_RESOLVE_4X == MB_GPU3D_CAP_DEPTH_RESOLVE_4X &&
               IV_G3D_CAP_BGRA8_TARGETS == MB_GPU3D_CAP_BGRA8_TARGETS,
               "wire 3D cap bits must match gpu3d_exec.h");
_Static_assert(IV_G3D_TARGET_FLOAT16 == MB_GPU3D_TARGET_FLOAT16 &&
               IV_G3D_TARGET_DEPTH == MB_GPU3D_TARGET_DEPTH &&
               IV_G3D_TARGET_MSAA_4X == MB_GPU3D_TARGET_MSAA_4X &&
               IV_G3D_TARGET_MIPMAPS == MB_GPU3D_TARGET_MIPMAPS,
               "wire 3D target flag bits must match gpu3d_exec.h");

// ---- Global state ----

ivo_state ivo_g = {
    .live_bytes = IV_GPU_LIVE_BYTES,
    .layer_cooldown_base_ms = 2000.0,
    .layer_cooldown_max_ms = 64000.0,
};

// ---- Allocation wrappers & test fault-injection seam ----

#ifdef IVO_TEST_FAULT_INJECT
static int ivo_fail_rec_after = -1;
static int ivo_fail_bk_after = -1;
static size_t ivo_live_blob_count = 0U;

void ivo_test_fail_recoverable_after(int n) { ivo_fail_rec_after = n; }
void ivo_test_fail_bookkeeping_after(int n) { ivo_fail_bk_after = n; }
size_t ivo_test_live_blobs(void) { return ivo_live_blob_count; }
#endif

static void *ivo_alloc_recoverable(size_t bytes) {
#ifdef IVO_TEST_FAULT_INJECT
  if (ivo_fail_rec_after >= 0) {
    if (ivo_fail_rec_after == 0) {
      ivo_fail_rec_after = -1;
      return NULL;
    }
    --ivo_fail_rec_after;
  }
#endif
  return malloc(bytes ? bytes : 1U);
}

static void *ivo_alloc_bookkeeping(size_t bytes) {
#ifdef IVO_TEST_FAULT_INJECT
  if (ivo_fail_bk_after >= 0) {
    if (ivo_fail_bk_after == 0) {
      ivo_fail_bk_after = -1;
      abort();
    }
    --ivo_fail_bk_after;
  }
#endif
  void *p = malloc(bytes ? bytes : 1U);
  if (!p) abort();
  return p;
}

static void *ivo_realloc_bookkeeping(void *ptr, size_t bytes) {
#ifdef IVO_TEST_FAULT_INJECT
  if (ivo_fail_bk_after >= 0) {
    if (ivo_fail_bk_after == 0) {
      ivo_fail_bk_after = -1;
      abort();
    }
    --ivo_fail_bk_after;
  }
#endif
  void *p = realloc(ptr, bytes ? bytes : 1U);
  if (!p) abort();
  return p;
}

static size_t ivo_grow_cap(size_t cap, size_t need) {
  size_t next = cap ? cap : 8U;
  while (next < need) {
    if (next > SIZE_MAX / 2U) abort();
    next *= 2U;
  }
  return next;
}

// ---- Reference-counted byte buffer ----

static size_t ivo_blob_hdr_size(void) {
  return (sizeof(ivo_blob) + 15U) & ~(size_t)15U;
}

ivo_blob *ivo_blob_new_uninit(size_t len) {
  size_t hdr = ivo_blob_hdr_size();
  if (len > SIZE_MAX - hdr) return NULL;
  ivo_blob *b = (ivo_blob *)ivo_alloc_recoverable(hdr + len);
  if (!b) return NULL;
  b->refs = 1U;
  b->len = len;
  b->data = len ? ((uint8_t *)b + hdr) : NULL;
#ifdef IVO_TEST_FAULT_INJECT
  ++ivo_live_blob_count;
#endif
  return b;
}

ivo_blob *ivo_blob_new(const void *src, size_t len) {
  ivo_blob *b = ivo_blob_new_uninit(len);
  if (!b) return NULL;
  if (len && src) memcpy(b->data, src, len);
  return b;
}

static ivo_blob *ivo_blob_new_bookkeeping(const void *src, size_t len) {
  size_t hdr = ivo_blob_hdr_size();
  if (len > SIZE_MAX - hdr) abort();
  ivo_blob *b = (ivo_blob *)ivo_alloc_bookkeeping(hdr + len);
  b->refs = 1U;
  b->len = len;
  b->data = len ? ((uint8_t *)b + hdr) : NULL;
  if (len && src) memcpy(b->data, src, len);
#ifdef IVO_TEST_FAULT_INJECT
  ++ivo_live_blob_count;
#endif
  return b;
}

ivo_blob *ivo_blob_retain(ivo_blob *b) {
  if (b) ++b->refs;
  return b;
}

void ivo_blob_release(ivo_blob *b) {
  if (!b) return;
  if (--b->refs == 0U) {
#ifdef IVO_TEST_FAULT_INJECT
    --ivo_live_blob_count;
#endif
    free(b);
  }
}

// ---- Typed tables ----

// 1) ivo_u32_set (sorted ascending)
static size_t u32_set_lower_bound(const ivo_u32_set *s, uint32_t key) {
  size_t lo = 0, hi = s->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2U;
    if (s->items[mid] < key) lo = mid + 1U;
    else hi = mid;
  }
  return lo;
}

bool ivo_u32_set_has(const ivo_u32_set *s, uint32_t key) {
  size_t idx = u32_set_lower_bound(s, key);
  return idx < s->count && s->items[idx] == key;
}

void ivo_u32_set_add(ivo_u32_set *s, uint32_t key) {
  size_t idx = u32_set_lower_bound(s, key);
  if (idx < s->count && s->items[idx] == key) return;
  if (s->count == s->cap) {
    size_t nc = ivo_grow_cap(s->cap, s->count + 1U);
    s->items = (uint32_t *)ivo_realloc_bookkeeping(s->items, nc * sizeof(uint32_t));
    s->cap = nc;
  }
  if (idx < s->count) {
    memmove(&s->items[idx + 1U], &s->items[idx], (s->count - idx) * sizeof(uint32_t));
  }
  s->items[idx] = key;
  ++s->count;
}

void ivo_u32_set_remove(ivo_u32_set *s, uint32_t key) {
  size_t idx = u32_set_lower_bound(s, key);
  if (idx >= s->count || s->items[idx] != key) return;
  if (idx + 1U < s->count) {
    memmove(&s->items[idx], &s->items[idx + 1U], (s->count - idx - 1U) * sizeof(uint32_t));
  }
  --s->count;
}

static void u32_set_clear(ivo_u32_set *s) { s->count = 0; }
static void u32_set_free(ivo_u32_set *s) {
  free(s->items);
  s->items = NULL;
  s->count = 0;
  s->cap = 0;
}

// 2) ivo_i32_set (sorted ascending)
static size_t i32_set_lower_bound(const ivo_i32_set *s, int key) {
  size_t lo = 0, hi = s->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2U;
    if (s->items[mid] < key) lo = mid + 1U;
    else hi = mid;
  }
  return lo;
}

static bool ivo_i32_set_has(const ivo_i32_set *s, int key) {
  size_t idx = i32_set_lower_bound(s, key);
  return idx < s->count && s->items[idx] == key;
}

static void i32_set_add(ivo_i32_set *s, int key) {
  size_t idx = i32_set_lower_bound(s, key);
  if (idx < s->count && s->items[idx] == key) return;
  if (s->count == s->cap) {
    size_t nc = ivo_grow_cap(s->cap, s->count + 1U);
    s->items = (int *)ivo_realloc_bookkeeping(s->items, nc * sizeof(int));
    s->cap = nc;
  }
  if (idx < s->count) {
    memmove(&s->items[idx + 1U], &s->items[idx], (s->count - idx) * sizeof(int));
  }
  s->items[idx] = key;
  ++s->count;
}

static void i32_set_remove(ivo_i32_set *s, int key) {
  size_t idx = i32_set_lower_bound(s, key);
  if (idx >= s->count || s->items[idx] != key) return;
  if (idx + 1U < s->count) {
    memmove(&s->items[idx], &s->items[idx + 1U], (s->count - idx - 1U) * sizeof(int));
  }
  --s->count;
}

static void i32_set_clear(ivo_i32_set *s) { s->count = 0; }
static void i32_set_free(ivo_i32_set *s) {
  free(s->items);
  s->items = NULL;
  s->count = 0;
  s->cap = 0;
}

// 3) ivo_prog_map (sorted ascending by id)
static size_t prog_map_lower_bound(const ivo_prog_map *m, uint32_t id) {
  size_t lo = 0, hi = m->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2U;
    if (m->items[mid].id < id) lo = mid + 1U;
    else hi = mid;
  }
  return lo;
}

static ivo_prog_entry *prog_map_find(ivo_prog_map *m, uint32_t id) {
  size_t idx = prog_map_lower_bound(m, id);
  return (idx < m->count && m->items[idx].id == id) ? &m->items[idx] : NULL;
}

// Full sequence of an op reported up to upto from its low 32 bits; 0 when there is none.
static uint64_t acked_seq_from_lo(uint32_t lo, uint64_t upto) {
  uint64_t cand = (upto & ~(uint64_t)UINT32_MAX) | (uint64_t)lo;
  if (cand > upto) {
    if (cand <= (uint64_t)UINT32_MAX) return 0U;
    cand -= (uint64_t)UINT32_MAX + 1U;
  }
  return cand;
}

static ivo_blob *prog_map_get(const ivo_prog_map *m, uint32_t id) {
  size_t idx = prog_map_lower_bound(m, id);
  return (idx < m->count && m->items[idx].id == id) ? m->items[idx].source : NULL;
}

static void prog_map_set(ivo_prog_map *m, uint32_t id, ivo_blob *src, uint64_t def_seq) {
  size_t idx = prog_map_lower_bound(m, id);
  if (idx < m->count && m->items[idx].id == id) {
    ivo_blob_retain(src);
    ivo_blob_release(m->items[idx].source);
    m->items[idx].source = src;
    m->items[idx].def_seq = def_seq;
    return;
  }
  if (m->count == m->cap) {
    size_t nc = ivo_grow_cap(m->cap, m->count + 1U);
    m->items = (ivo_prog_entry *)ivo_realloc_bookkeeping(m->items, nc * sizeof(ivo_prog_entry));
    m->cap = nc;
  }
  if (idx < m->count) {
    memmove(&m->items[idx + 1U], &m->items[idx], (m->count - idx) * sizeof(ivo_prog_entry));
  }
  m->items[idx].id = id;
  m->items[idx].def_seq = def_seq;
  m->items[idx].source = ivo_blob_retain(src);
  ++m->count;
}

static void prog_map_remove(ivo_prog_map *m, uint32_t id) {
  size_t idx = prog_map_lower_bound(m, id);
  if (idx >= m->count || m->items[idx].id != id) return;
  ivo_blob_release(m->items[idx].source);
  if (idx + 1U < m->count) {
    memmove(&m->items[idx], &m->items[idx + 1U], (m->count - idx - 1U) * sizeof(ivo_prog_entry));
  }
  --m->count;
}

static void prog_map_clear(ivo_prog_map *m) {
  for (size_t i = 0; i < m->count; ++i) ivo_blob_release(m->items[i].source);
  m->count = 0;
}
static void prog_map_free(ivo_prog_map *m) {
  prog_map_clear(m);
  free(m->items);
  m->items = NULL;
  m->cap = 0;
}

// 4) ivo_blocked_map (sorted ascending by layer_id)
static size_t blocked_lower_bound(const ivo_blocked_map *m, uint32_t layer_id) {
  size_t lo = 0, hi = m->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2U;
    if (m->items[mid].layer_id < layer_id) lo = mid + 1U;
    else hi = mid;
  }
  return lo;
}

ivo_blocked_layer *ivo_blocked_find(ivo_blocked_map *m, uint32_t layer_id) {
  size_t idx = blocked_lower_bound(m, layer_id);
  return (idx < m->count && m->items[idx].layer_id == layer_id) ? &m->items[idx] : NULL;
}

static ivo_blocked_layer *blocked_get_or_create(ivo_blocked_map *m, uint32_t layer_id, double base_ms) {
  size_t idx = blocked_lower_bound(m, layer_id);
  if (idx < m->count && m->items[idx].layer_id == layer_id) return &m->items[idx];
  if (m->count == m->cap) {
    size_t nc = ivo_grow_cap(m->cap, m->count + 1U);
    m->items = (ivo_blocked_layer *)ivo_realloc_bookkeeping(m->items, nc * sizeof(ivo_blocked_layer));
    m->cap = nc;
  }
  if (idx < m->count) {
    memmove(&m->items[idx + 1U], &m->items[idx], (m->count - idx) * sizeof(ivo_blocked_layer));
  }
  memset(&m->items[idx], 0, sizeof(ivo_blocked_layer));
  m->items[idx].layer_id = layer_id;
  m->items[idx].cooldown_ms = base_ms;
  ++m->count;
  return &m->items[idx];
}

static void blocked_remove(ivo_blocked_map *m, uint32_t layer_id) {
  size_t idx = blocked_lower_bound(m, layer_id);
  if (idx >= m->count || m->items[idx].layer_id != layer_id) return;
  if (idx + 1U < m->count) {
    memmove(&m->items[idx], &m->items[idx + 1U], (m->count - idx - 1U) * sizeof(ivo_blocked_layer));
  }
  --m->count;
}

void ivo_blocked_clear(ivo_blocked_map *m) { m->count = 0; }
static void blocked_free(ivo_blocked_map *m) {
  free(m->items);
  m->items = NULL;
  m->count = 0;
  m->cap = 0;
}

// 5) ivo_g3d_buffer_map (sorted ascending by id)
static size_t g3d_buf_lower_bound(const ivo_g3d_buffer_map *m, uint32_t id) {
  size_t lo = 0, hi = m->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2U;
    if (m->items[mid].id < id) lo = mid + 1U;
    else hi = mid;
  }
  return lo;
}

ivo_g3d_buffer *ivo_g3d_buffer_find(ivo_g3d_buffer_map *m, uint32_t id) {
  size_t idx = g3d_buf_lower_bound(m, id);
  return (idx < m->count && m->items[idx].id == id) ? &m->items[idx] : NULL;
}

static void g3d_buf_set(ivo_g3d_buffer_map *m, uint32_t id, uint32_t usage, uint32_t total_len, ivo_blob *shadow) {
  size_t idx = g3d_buf_lower_bound(m, id);
  if (idx < m->count && m->items[idx].id == id) {
    ivo_blob_release(m->items[idx].shadow);
    m->items[idx].usage = usage;
    m->items[idx].total_length = total_len;
    m->items[idx].shadow = shadow;  // takes ownership
    return;
  }
  if (m->count == m->cap) {
    size_t nc = ivo_grow_cap(m->cap, m->count + 1U);
    m->items = (ivo_g3d_buffer *)ivo_realloc_bookkeeping(m->items, nc * sizeof(ivo_g3d_buffer));
    m->cap = nc;
  }
  if (idx < m->count) {
    memmove(&m->items[idx + 1U], &m->items[idx], (m->count - idx) * sizeof(ivo_g3d_buffer));
  }
  m->items[idx].id = id;
  m->items[idx].usage = usage;
  m->items[idx].total_length = total_len;
  m->items[idx].shadow = shadow;  // takes ownership
  ++m->count;
}

static void g3d_buf_remove(ivo_g3d_buffer_map *m, uint32_t id) {
  size_t idx = g3d_buf_lower_bound(m, id);
  if (idx >= m->count || m->items[idx].id != id) return;
  ivo_blob_release(m->items[idx].shadow);
  if (idx + 1U < m->count) {
    memmove(&m->items[idx], &m->items[idx + 1U], (m->count - idx - 1U) * sizeof(ivo_g3d_buffer));
  }
  --m->count;
}

static void g3d_buf_clear(ivo_g3d_buffer_map *m) {
  for (size_t i = 0; i < m->count; ++i) ivo_blob_release(m->items[i].shadow);
  m->count = 0;
}
static void g3d_buf_free(ivo_g3d_buffer_map *m) {
  g3d_buf_clear(m);
  free(m->items);
  m->items = NULL;
  m->cap = 0;
}

// 6) ivo_u64_map (sorted ascending by key)
static size_t u64_map_lower_bound(const ivo_u64_map *m, uint32_t key) {
  size_t lo = 0, hi = m->count;
  while (lo < hi) {
    size_t mid = lo + (hi - lo) / 2U;
    if (m->items[mid].key < key) lo = mid + 1U;
    else hi = mid;
  }
  return lo;
}

static bool ivo_u64_map_get(const ivo_u64_map *m, uint32_t key, uint64_t *out) {
  size_t idx = u64_map_lower_bound(m, key);
  if (idx >= m->count || m->items[idx].key != key) return false;
  if (out) *out = m->items[idx].value;
  return true;
}

static void u64_map_set(ivo_u64_map *m, uint32_t key, uint64_t val) {
  size_t idx = u64_map_lower_bound(m, key);
  if (idx < m->count && m->items[idx].key == key) {
    m->items[idx].value = val;
    return;
  }
  if (m->count == m->cap) {
    size_t nc = ivo_grow_cap(m->cap, m->count + 1U);
    m->items = (ivo_u64_entry *)ivo_realloc_bookkeeping(m->items, nc * sizeof(ivo_u64_entry));
    m->cap = nc;
  }
  if (idx < m->count) {
    memmove(&m->items[idx + 1U], &m->items[idx], (m->count - idx) * sizeof(ivo_u64_entry));
  }
  m->items[idx].key = key;
  m->items[idx].value = val;
  ++m->count;
}

static void u64_map_remove(ivo_u64_map *m, uint32_t key) {
  size_t idx = u64_map_lower_bound(m, key);
  if (idx >= m->count || m->items[idx].key != key) return;
  if (idx + 1U < m->count) {
    memmove(&m->items[idx], &m->items[idx + 1U], (m->count - idx - 1U) * sizeof(ivo_u64_entry));
  }
  --m->count;
}

static void u64_map_clear(ivo_u64_map *m) { m->count = 0; }
static void u64_map_free(ivo_u64_map *m) {
  free(m->items);
  m->items = NULL;
  m->count = 0;
  m->cap = 0;
}

// 7) ivo_op_queue (FIFO)
static void op_queue_push(ivo_op_queue *q, const ivo_queued_op *item) {
  if (q->count == q->cap) {
    size_t nc = ivo_grow_cap(q->cap, q->count + 1U);
    q->items = (ivo_queued_op *)ivo_realloc_bookkeeping(q->items, nc * sizeof(ivo_queued_op));
    q->cap = nc;
  }
  q->items[q->count++] = *item;
}

static void op_queue_clear(ivo_op_queue *q) {
  for (size_t i = 0; i < q->count; ++i) ivo_blob_release(q->items[i].source);
  q->count = 0;
}

static void op_queue_free(ivo_op_queue *q) {
  op_queue_clear(q);
  free(q->items);
  q->items = NULL;
  q->cap = 0;
}

// 8) ivo_import_queue (FIFO)
static void import_queue_push(ivo_import_queue *q, const ivo_import *item) {
  if (q->count == q->cap) {
    size_t nc = ivo_grow_cap(q->cap, q->count + 1U);
    q->items = (ivo_import *)ivo_realloc_bookkeeping(q->items, nc * sizeof(ivo_import));
    q->cap = nc;
  }
  q->items[q->count++] = *item;
}

static void import_queue_clear(ivo_import_queue *q) { q->count = 0; }
static void import_queue_free(ivo_import_queue *q) {
  free(q->items);
  q->items = NULL;
  q->count = 0;
  q->cap = 0;
}

// 9) ivo_report_queue (FIFO, max 64)
static void report_queue_push(ivo_report_queue *q, ivo_blob *blob) {
  if (q->count == q->cap) {
    size_t nc = ivo_grow_cap(q->cap, q->count + 1U);
    q->items = (ivo_blob **)ivo_realloc_bookkeeping(q->items, nc * sizeof(ivo_blob *));
    q->cap = nc;
  }
  q->items[q->count++] = blob;  // takes ownership (may be NULL)
}

static ivo_blob *report_queue_pop_front(ivo_report_queue *q) {
  ivo_blob *b = q->items[0];
  if (q->count > 1U) {
    memmove(&q->items[0], &q->items[1], (q->count - 1U) * sizeof(ivo_blob *));
  }
  --q->count;
  return b;
}

static void report_queue_clear(ivo_report_queue *q) {
  for (size_t i = 0; i < q->count; ++i) ivo_blob_release(q->items[i]);
  q->count = 0;
}

// 10) Local ordered-unique uint32_t vector (first-seen order, for lost_layers)
typedef struct {
  uint32_t *items;
  size_t count;
  size_t cap;
} ivo_u32_ord_set;

static void u32_ord_add(ivo_u32_ord_set *s, uint32_t val) {
  for (size_t i = 0; i < s->count; ++i) {
    if (s->items[i] == val) return;
  }
  if (s->count == s->cap) {
    size_t nc = ivo_grow_cap(s->cap, s->count + 1U);
    s->items = (uint32_t *)ivo_realloc_bookkeeping(s->items, nc * sizeof(uint32_t));
    s->cap = nc;
  }
  s->items[s->count++] = val;
}

static void u32_ord_free(ivo_u32_ord_set *s) {
  free(s->items);
  s->items = NULL;
  s->count = 0;
  s->cap = 0;
}

// ---- Clock & capability helpers ----

static double layer_now_ms(void) {
  return ivo_g.clock_override_ms > 0.0 ? ivo_g.clock_override_ms : ivo_host.now_ms();
}

bool ivo_shader_enabled(void) {
  return ivo_g.abi_version >= IV_WIRE_V2 && (ivo_g.caps & IV_CAP_SHADER) != 0;
}

bool ivo_layer_render_enabled(void) {
  return ivo_g.abi_version >= IV_WIRE_V2 && (ivo_g.caps & IV_CAP_SHADER) != 0 &&
         (ivo_g.caps & IV_CAP_LAYER) != 0;
}

bool ivo_mesh_enabled(void) {
  return ivo_g.abi_version >= IV_WIRE_V2 && (ivo_g.caps & IV_CAP_SHADER) != 0 &&
         (ivo_g.caps & IV_CAP_MESH) != 0;
}

bool ivo_gpu3d_enabled(void) {
  return ivo_g.abi_version >= IV_WIRE_V2 &&
         (ivo_g.caps & (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D)) ==
             (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D);
}

bool ivo_import_enabled(void) {
  return ivo_g.abi_version >= IV_WIRE_V2 && (ivo_g.caps & IV_CAP_SHADER) != 0 &&
         (ivo_g.caps & IV_CAP_IMPORT) != 0;
}

// Whether the device compiles pipelines on another thread and says later how each came out.
static bool takes_late_pipelines(void) {
  return ivo_gpu3d_enabled() && (ivo_g.g3d_runtime_caps & IV_G3D_CAP_LATE_PIPELINES) != 0;
}

// ---- Little-endian reads & op classification ----

static uint32_t rd32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64_le(const uint8_t *p) {
  return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32);
}

static bool is_layer_write_op(const iv_op *op, uint32_t *target_layer_out, bool *overwrites_out) {
  if (!op) return false;
  uint32_t layer = 0;
  bool overwrites = true;
  if (op->kind == IV_OP_SHADER_RUN) {
    layer = op->u.shader_run.layer;
  } else if (op->kind == IV_OP_LAYER_IMPORT) {
    layer = op->u.layer_import.layer;
  } else if (op->kind == IV_OP_LAYER_RENDER) {
    layer = op->u.layer_render.layer;
  } else if (op->kind == IV_OP_MESH_DRAW) {
    layer = op->u.mesh_draw.layer;
    overwrites = (op->u.mesh_draw.flags & IV_MESH_FLAG_CLEAR) != 0;
  } else if (op->kind == IV_OP_G3D_PASS) {
    layer = op->u.g3d_pass.layer;
    overwrites = (op->u.g3d_pass.data != NULL && op->u.g3d_pass.length >= 4U &&
                  rd32_le(op->u.g3d_pass.data) != 0);
  } else {
    return false;
  }
  if (target_layer_out) *target_layer_out = layer;
  if (overwrites_out) *overwrites_out = overwrites;
  return true;
}

static bool is_pipeline_def(uint32_t kind) {
  return kind == IV_OP_G3D_PIPELINE || kind == IV_OP_G3D_PIPELINE_LATE;
}

static bool is_g3d_upload_op(uint32_t kind) {
  return kind == IV_OP_G3D_BUFFER || is_pipeline_def(kind);
}

static bool is_object_def_op(const iv_op *op, uint32_t *obj_id_out) {
  if (!op) return false;
  if (op->kind == IV_OP_PROGRAM) {
    if (obj_id_out) *obj_id_out = op->u.program.id;
    return true;
  }
  return false;
}

static size_t op_wire_size(const iv_op *op) {
  if (op->kind == IV_OP_PROGRAM) return 8U + 12U + op->u.program.length;
  if (op->kind == IV_OP_PROGRAM_DROP) return 8U + 4U;
  if (op->kind == IV_OP_LAYER_DROP) return 8U + 4U;
  if (op->kind == IV_OP_SHADER_RUN) return 8U + 40U + 4U * op->u.shader_run.uniform_count;
  if (op->kind == IV_OP_LAYER_RENDER)
    return 8U + 24U + (size_t)op->u.layer_render.instance_count * 4U * IV_INSTANCE_FLOATS;
  if (op->kind == IV_OP_MESH_DRAW)
    return 8U + 28U + (size_t)op->u.mesh_draw.vertex_count * (4U * IV_MESH_VERT_FLOATS) +
           (size_t)op->u.mesh_draw.index_count * 4U +
           (size_t)op->u.mesh_draw.command_count * (4U * IV_MESH_CMD_FLOATS);
  if (op->kind == IV_OP_G3D_BUFFER) return 8U + 20U + op->u.g3d_buffer.length;
  if (op->kind == IV_OP_G3D_BUFFER_DROP) return 8U + 4U;
  if (op->kind == IV_OP_G3D_SAMPLER) return 8U + 24U;
  if (op->kind == IV_OP_G3D_SAMPLER_DROP) return 8U + 4U;
  if (is_pipeline_def(op->kind)) return 8U + 8U + op->u.g3d_pipeline.length;
  if (op->kind == IV_OP_G3D_PIPELINE_DROP) return 8U + 4U;
  if (op->kind == IV_OP_G3D_PASS) return 8U + 20U + op->u.g3d_pass.length;
  if (op->kind == IV_OP_G3D_RESET) return 8U;
  if (op->kind == IV_OP_LAYER_IMPORT) return 8U + 20U;
  return 0;
}

// ---- Layer cooldown & reset throttle ----

static double layer_refusal_grace_ms(void) {
  return ivo_g.layer_cooldown_base_ms >= 250.0 ? 50.0 : fmin(50.0, 0.2 * ivo_g.layer_cooldown_base_ms);
}

bool ivo_is_layer_blocked(int layer_id) {
  if (layer_id < 0) return false;
  ivo_blocked_layer *b = ivo_blocked_find(&ivo_g.blocked_layers, (uint32_t)layer_id);
  if (!b || b->until_ms == 0.0) return false;
  if (layer_now_ms() >= b->until_ms) {
    b->until_ms = 0.0;
    return false;
  }
  return true;
}

static bool flush_reset_tail(void);

static void recompute_delayed_reset(void) {
  double earliest = 0.0;
  for (size_t i = 0; i < ivo_g.blocked_layers.count; ++i) {
    const ivo_blocked_layer *b = &ivo_g.blocked_layers.items[i];
    if (b->owed_reset && (earliest == 0.0 || b->settle_at_ms < earliest)) {
      earliest = b->settle_at_ms;
    }
  }
  ivo_g.reset_delayed_at_ms = earliest;
}

static void schedule_reset_timer(void) {
  if (ivo_g.clock_override_ms > 0.0) return;
  double due = ivo_g.reset_cooldown_until_ms;
  if (ivo_g.reset_delayed_at_ms > 0.0 && (due == 0.0 || ivo_g.reset_delayed_at_ms < due)) {
    due = ivo_g.reset_delayed_at_ms;
  }
  if (due == 0.0) {
    ivo_g.reset_timer_target_ms = 0.0;
    return;
  }
  if (ivo_g.reset_timer_target_ms > 0.0 && ivo_g.reset_timer_target_ms <= due) return;
  ivo_g.reset_timer_target_ms = due;
  uint64_t gen = ++ivo_g.reset_timer_gen;
  double delay_ms = due - layer_now_ms();
  double clamped_ms = fmin(fmax(delay_ms, 1.0), 86400000.0);
  ivo_host.arm_timer(IVO_TIMER_RESET, clamped_ms, gen);
}

static bool emit_reset_now(double now, bool is_tail) {
  if (!ivo_shader_enabled()) return false;
  if (is_tail) {
    ivo_g.reset_cooldown_ms = fmin(2.0 * ivo_g.reset_cooldown_ms, ivo_g.layer_cooldown_max_ms);
  } else if (ivo_g.reset_last_sent_ms == 0.0 ||
             now - ivo_g.reset_last_sent_ms >= 2.0 * ivo_g.reset_cooldown_ms) {
    ivo_g.reset_cooldown_ms = ivo_g.layer_cooldown_base_ms;
  }
  ivo_g.reset_last_sent_ms = now;
  ivo_g.reset_cooldown_until_ms = now + ivo_g.reset_cooldown_ms;
  ivo_g.reset_pending_tail = false;
  ivo_g.layer_event_seq = ivo_g.next_op_seq;
  if (ivo_g.next_op_seq > ivo_g.g3d_reset_seq) ivo_g.g3d_reset_seq = ivo_g.next_op_seq;
  ivo_host.outside(22, 0, 0);
  return true;
}

static bool flush_reset_tail(void) {
  double now = layer_now_ms();
  for (size_t i = 0; i < ivo_g.blocked_layers.count; ++i) {
    ivo_blocked_layer *b = &ivo_g.blocked_layers.items[i];
    if (b->until_ms > 0.0 && now >= b->until_ms) b->until_ms = 0.0;
  }
  bool any_delayed_ready = false;
  for (size_t i = 0; i < ivo_g.blocked_layers.count; ++i) {
    ivo_blocked_layer *b = &ivo_g.blocked_layers.items[i];
    if (b->owed_reset && now >= b->settle_at_ms) {
      if (b->until_ms > 0.0) {
        b->settle_at_ms = b->until_ms + layer_refusal_grace_ms();
      } else {
        b->owed_reset = false;
        b->settle_at_ms = 0.0;
        any_delayed_ready = true;
      }
    }
  }
  bool sent = false;
  if (ivo_g.reset_cooldown_until_ms > 0.0 && now >= ivo_g.reset_cooldown_until_ms) {
    if (ivo_g.reset_pending_tail) {
      sent = emit_reset_now(now, true);
    } else {
      ivo_g.reset_cooldown_until_ms = 0.0;
    }
  }
  if (any_delayed_ready && !sent) {
    if (ivo_g.reset_cooldown_until_ms == 0.0) {
      sent = emit_reset_now(now, false);
    } else {
      ivo_g.reset_pending_tail = true;
    }
  }
  recompute_delayed_reset();
  schedule_reset_timer();
  return sent;
}

void ivo_request_reset(double not_before) {
  if (!ivo_shader_enabled()) return;
  double now = layer_now_ms();
  if (not_before > now) {
    if (ivo_g.reset_delayed_at_ms == 0.0 || not_before < ivo_g.reset_delayed_at_ms) {
      ivo_g.reset_delayed_at_ms = not_before;
    }
    schedule_reset_timer();
    return;
  }
  if (flush_reset_tail()) return;
  if (ivo_g.reset_cooldown_until_ms == 0.0) {
    emit_reset_now(now, false);
  } else {
    ivo_g.reset_pending_tail = true;
  }
  recompute_delayed_reset();
  schedule_reset_timer();
}

static ivo_blocked_layer *layer_entry(uint32_t layer_id) {
  return blocked_get_or_create(&ivo_g.blocked_layers, layer_id, ivo_g.layer_cooldown_base_ms);
}

static ivo_blocked_layer *block_layer(uint32_t layer_id, bool persistent) {
  if (!layer_id) return NULL;
  double now = layer_now_ms();
  ivo_blocked_layer *b = layer_entry(layer_id);
  if (b->until_ms > now) {
    if (persistent) b->persistent = true;
    return b;
  } else if (b->last_fail_ms > 0.0 && now - b->last_fail_ms >= 2.0 * b->cooldown_ms) {
    b->cooldown_ms = ivo_g.layer_cooldown_base_ms;
  }
  b->persistent = persistent;
  b->until_ms = now + b->cooldown_ms;
  b->cooldown_ms = fmin(2.0 * b->cooldown_ms, ivo_g.layer_cooldown_max_ms);
  b->last_fail_ms = now;
  b->blocked_at_seq = ivo_g.next_op_seq;
  return b;
}

static bool layer_refuses_write(int layer_id) {
  if (layer_id < 0) return false;
  ivo_blocked_layer *b = ivo_blocked_find(&ivo_g.blocked_layers, (uint32_t)layer_id);
  if (!b) return false;
  if (ivo_is_layer_blocked(layer_id)) {
    if (!b->owed_reset) {
      b->owed_reset = true;
      double settle = b->until_ms + layer_refusal_grace_ms();
      b->settle_at_ms = settle;
      ivo_request_reset(settle);
    }
    return true;
  }
  return false;
}

static void clear_layer_owed_reset(int layer_id) {
  if (layer_id < 0) return;
  ivo_blocked_layer *b = ivo_blocked_find(&ivo_g.blocked_layers, (uint32_t)layer_id);
  if (b && b->owed_reset) {
    b->owed_reset = false;
    b->settle_at_ms = 0.0;
    recompute_delayed_reset();
  }
}

// ---- Op queueing ----

bool ivo_queue_op(const iv_op *op, ivo_blob *source) {
  if (iv_wire_op_check(op) != IV_OK) return false;
  size_t bytes = op_wire_size(op);
  if (!bytes) return false;
  bool is_drop = (op->kind == IV_OP_PROGRAM_DROP || op->kind == IV_OP_LAYER_DROP ||
                  op->kind == IV_OP_G3D_BUFFER_DROP || op->kind == IV_OP_G3D_SAMPLER_DROP ||
                  op->kind == IV_OP_G3D_PIPELINE_DROP || op->kind == IV_OP_G3D_RESET);
  if (is_drop) {
    if (op->kind == IV_OP_G3D_RESET) {
      if (ivo_g.unacked_ops.count > 0 &&
          ivo_g.unacked_ops.items[ivo_g.unacked_ops.count - 1U].op.kind == IV_OP_G3D_RESET)
        return true;
    } else {
      for (size_t i = ivo_g.unacked_ops.count; i > 0; --i) {
        const ivo_queued_op *prev = &ivo_g.unacked_ops.items[i - 1U];
        if (op->kind == IV_OP_PROGRAM_DROP) {
          if (prev->op.kind == IV_OP_PROGRAM_DROP && prev->op.u.program_drop.id == op->u.program_drop.id)
            return true;
          if (prev->op.kind == IV_OP_PROGRAM && prev->op.u.program.id == op->u.program_drop.id)
            break;
        } else if (op->kind == IV_OP_LAYER_DROP) {
          if (prev->op.kind == IV_OP_LAYER_DROP && prev->op.u.layer_drop.layer == op->u.layer_drop.layer)
            return true;
          uint32_t prev_target = 0;
          if (is_layer_write_op(&prev->op, &prev_target, NULL) && prev_target == op->u.layer_drop.layer)
            break;
        } else if (op->kind == IV_OP_G3D_BUFFER_DROP) {
          if (prev->op.kind == IV_OP_G3D_RESET) break;
          if (prev->op.kind == IV_OP_G3D_BUFFER_DROP &&
              prev->op.u.g3d_buffer_drop.id == op->u.g3d_buffer_drop.id)
            return true;
          if (prev->op.kind == IV_OP_G3D_BUFFER &&
              prev->op.u.g3d_buffer.id == op->u.g3d_buffer_drop.id)
            break;
        } else if (op->kind == IV_OP_G3D_SAMPLER_DROP) {
          if (prev->op.kind == IV_OP_G3D_RESET) break;
          if (prev->op.kind == IV_OP_G3D_SAMPLER_DROP &&
              prev->op.u.g3d_sampler_drop.id == op->u.g3d_sampler_drop.id)
            return true;
          if (prev->op.kind == IV_OP_G3D_SAMPLER &&
              prev->op.u.g3d_sampler.id == op->u.g3d_sampler_drop.id)
            break;
        } else if (op->kind == IV_OP_G3D_PIPELINE_DROP) {
          if (prev->op.kind == IV_OP_G3D_RESET) break;
          if (prev->op.kind == IV_OP_G3D_PIPELINE_DROP &&
              prev->op.u.g3d_pipeline_drop.id == op->u.g3d_pipeline_drop.id)
            return true;
          if (is_pipeline_def(prev->op.kind) &&
              prev->op.u.g3d_pipeline.id == op->u.g3d_pipeline_drop.id)
            break;
        }
      }
    }
  } else {
    if (ivo_g.unacked_ops.count >= (size_t)IVO_MAX_UNACKED_OPS) return false;
    if (ivo_g.unacked_op_bytes >= (size_t)IVO_MAX_QUEUED_OP_BYTES ||
        bytes > (size_t)IVO_MAX_QUEUED_OP_BYTES - ivo_g.unacked_op_bytes)
      return false;
    if (is_g3d_upload_op(op->kind) &&
        (ivo_g.unacked_g3d_upload_bytes >= (size_t)IVO_MAX_QUEUED_G3D_UPLOAD_BYTES ||
         bytes > (size_t)IVO_MAX_QUEUED_G3D_UPLOAD_BYTES - ivo_g.unacked_g3d_upload_bytes))
      return false;
  }
  ivo_queued_op item;
  item.seq = ++ivo_g.next_op_seq;
  item.op = *op;
  item.source = ivo_blob_retain(source);
  if (op->kind == IV_OP_PROGRAM && source) item.op.u.program.source = (const char *)source->data;
  if (op->kind == IV_OP_LAYER_RENDER && source) item.op.u.layer_render.instances = (const float *)source->data;
  if (op->kind == IV_OP_MESH_DRAW && source) {
    const uint8_t *base = source->data;
    size_t vbytes = (size_t)op->u.mesh_draw.vertex_count * (4U * IV_MESH_VERT_FLOATS);
    size_t ibytes = (size_t)op->u.mesh_draw.index_count * 4U;
    item.op.u.mesh_draw.verts = (const float *)base;
    item.op.u.mesh_draw.indices = (const uint32_t *)(base + vbytes);
    item.op.u.mesh_draw.cmds = (const float *)(base + vbytes + ibytes);
  }
  if (op->kind == IV_OP_G3D_BUFFER && source) item.op.u.g3d_buffer.data = source->data;
  if (is_pipeline_def(op->kind) && source) item.op.u.g3d_pipeline.data = source->data;
  if (op->kind == IV_OP_G3D_PASS && source) item.op.u.g3d_pass.data = source->data;
  item.wire_bytes = bytes;
  op_queue_push(&ivo_g.unacked_ops, &item);
  ivo_g.unacked_op_bytes += bytes;
  if (is_g3d_upload_op(op->kind)) ivo_g.unacked_g3d_upload_bytes += bytes;
  return true;
}

// ---- Owed-surface fallback timer ----

uint64_t ivo_owed_timer_fires(void) { return ivo_g.owed_timer_fires; }
uint64_t ivo_owed_timer_stale_fires(void) { return ivo_g.owed_timer_stale_fires; }
uint32_t ivo_owed_timer_delay_ms(void) { return ivo_g.owed_timer_last_delay_ms; }
uint32_t ivo_owed_timer_inflight(void) { return ivo_g.owed_timer_inflight; }

static bool any_active_surface(void) {
  for (int wid = ivo_host.next_surface(0); wid > 0; wid = ivo_host.next_surface(wid)) {
    if (ivo_host.surface_state(wid) == IVO_SURFACE_ACTIVE) return true;
  }
  return false;
}

static bool has_active_owed_surface(void) {
  for (size_t i = 0; i < ivo_g.owed_surfaces.count; ++i) {
    if (ivo_host.surface_state(ivo_g.owed_surfaces.items[i]) == IVO_SURFACE_ACTIVE) return true;
  }
  return false;
}

// A pipeline whose definition no report has covered yet. An app may be waiting for it with nothing else to draw, and the
// frame that carries it or the report may be lost: until one comes, the op stream owes it again, whichever surface can
// tick. The device answers an op it has applied before with a fresh report. ui reads the status in any frame.
static bool awaits_pipeline(void) {
  for (size_t i = 0; i < ivo_g.unacked_ops.count; ++i) {
    if (is_pipeline_def(ivo_g.unacked_ops.items[i].op.kind)) return true;
  }
  return false;
}

// Whether one is compiling on the device, which can say so only in a report: an embedder that is not told when to take
// one (iv_gpu_device.wake) takes the next with a frame, and the app may have nothing to draw.
static bool awaits_late(void) { return ivo_g.g3d_late.count > 0U; }

// Whether a surface that can tick has something to send again. With every surface paused the timer sleeps, until
// ivo_resume_owed.
static bool owed_can_send(void) {
  return has_active_owed_surface() || ((awaits_pipeline() || awaits_late()) && any_active_surface());
}

static void arm_owed_timer(void) {
  if (ivo_g.owed_timer_armed || !owed_can_send()) return;
  ivo_g.owed_timer_armed = true;
  ++ivo_g.owed_timer_inflight;
  uint64_t gen = ivo_g.owed_timer_gen;
  // (a compile takes its time and is no sign that reports stopped: asked for at least every 400 ms)
  uint32_t most = awaits_late() ? 2U : 6U;
  uint32_t shift = ivo_g.owed_idle_fires < most ? ivo_g.owed_idle_fires : most;
  uint32_t delay_ms = 100U << shift;
  ivo_g.owed_timer_last_delay_ms = delay_ms;
  ivo_host.arm_timer(IVO_TIMER_OWED, (double)delay_ms, gen);
}

// A pipeline was defined. The frame just asked for may never come, so the timer runs from here, not from its packet.
static void owe_pipeline(void) {
  if (!ivo_g.owed_timer_armed) {
    ivo_g.owed_idle_fires = 0U;
    ivo_g.owed_last_acked_seq = ivo_g.acked_op_seq;
  }
  arm_owed_timer();
}

void ivo_timer(int which, uint64_t gen) {
  if (which == IVO_TIMER_RESET) {
    if (gen != ivo_g.reset_timer_gen) return;
    ivo_g.reset_timer_target_ms = 0.0;
    flush_reset_tail();
    return;
  }
  if (which == IVO_TIMER_OWED) {
    if (ivo_g.owed_timer_inflight > 0U) --ivo_g.owed_timer_inflight;
    if (gen != ivo_g.owed_timer_gen) {
      ++ivo_g.owed_timer_stale_fires;
      return;
    }
    ivo_g.owed_timer_armed = false;
    if (!owed_can_send()) return;
    ++ivo_g.owed_timer_fires;
    if (ivo_g.acked_op_seq == ivo_g.owed_last_acked_seq) {
      if (ivo_g.owed_idle_fires < 6U) ++ivo_g.owed_idle_fires;
    } else {
      ivo_g.owed_idle_fires = 0U;
      ivo_g.owed_last_acked_seq = ivo_g.acked_op_seq;
    }
    // (the surface that sent a pipeline may be paused, gone or out of buffers, and so may any other one picked: ask all)
    bool any = awaits_pipeline() || awaits_late();
    for (int wid = ivo_host.next_surface(0); wid > 0; wid = ivo_host.next_surface(wid)) {
      if (ivo_host.surface_state(wid) != IVO_SURFACE_ACTIVE) continue;
      if (any || ivo_owed(wid)) ivo_host.schedule_surface(wid);
    }
    if (ivo_g.unacked_ops.count > 0U || awaits_late()) arm_owed_timer();
  }
}

void ivo_timer_cancelled(int which) {
  if (which == IVO_TIMER_OWED && ivo_g.owed_timer_inflight > 0U) {
    --ivo_g.owed_timer_inflight;
  }
}

bool ivo_utf8_valid(const char *bytes, size_t len) {
  return iv_wire_utf8_valid(bytes, len) != 0;
}

// ---- Import settlement ----

static void imports_fail_all(void) {
  for (size_t i = 0; i < ivo_g.imports_settling.count; ++i) {
    ivo_g.imports_settling.items[i].state = 0;
  }
  for (size_t i = 0; i < ivo_g.imports_pending.count; ++i) {
    ivo_import e = ivo_g.imports_pending.items[i];
    e.state = 0;
    import_queue_push(&ivo_g.imports_settling, &e);
  }
  import_queue_clear(&ivo_g.imports_pending);
}

static void imports_fail_on_overflow(void) {
  for (size_t i = 0; i < ivo_g.imports_settling.count; ++i) {
    ivo_g.imports_settling.items[i].state = 0;
  }
  for (size_t i = 0; i < ivo_g.imports_pending.count; ++i) {
    ivo_import *e = &ivo_g.imports_pending.items[i];
    if (e->muted) continue;
    e->muted = true;
    ivo_import note;
    note.request = e->request;
    note.state = 0;
    note.seq = e->seq;
    note.layer = e->layer;
    note.muted = false;
    import_queue_push(&ivo_g.imports_settling, &note);
  }
}

// One at a time, taken out before it is told.
static void imports_tell(void) {
  while (ivo_g.imports_settling.count > 0U) {
    ivo_import e = ivo_g.imports_settling.items[0];
    if (ivo_g.imports_settling.count > 1U) {
      memmove(&ivo_g.imports_settling.items[0], &ivo_g.imports_settling.items[1],
              (ivo_g.imports_settling.count - 1U) * sizeof(ivo_import));
    }
    --ivo_g.imports_settling.count;
    if (!e.muted) ivo_host.outside(28, e.request, e.state);
  }
}

void ivo_settle_imports(void) { imports_tell(); }

// ---- Device restart & lifecycle ----

static void handle_device_restart(uint64_t new_instance, uint64_t new_ops_applied,
                                  uint64_t new_content_lost, uint64_t new_fail_total,
                                  bool only_if_had_gpu) {
  ++ivo_g.stream_gen;
  imports_fail_all();
  bool had_gpu = ivo_g.enqueued_programs.count > 0U || ivo_g.layers_sent.count > 0U ||
                 ivo_g.blocked_layers.count > 0U || ivo_g.failed_programs.count > 0U ||
                 ivo_g.g3d_buffers.count > 0U || ivo_g.g3d_samplers.count > 0U ||
                 ivo_g.g3d_pipelines.count > 0U || ivo_g.unacked_ops.count > 0U ||
                 ivo_g.acked_op_seq > 0U || ivo_g.shader_programs.count > 0U;
  op_queue_clear(&ivo_g.unacked_ops);
  i32_set_clear(&ivo_g.owed_surfaces);
  ivo_g.owed_timer_armed = false;
  ++ivo_g.owed_timer_gen;
  ivo_g.head_stall_seq = 0U;
  ivo_g.head_stall_ticks = 0U;
  ivo_g.owed_idle_fires = 0U;
  ivo_g.owed_last_acked_seq = new_ops_applied;
  ivo_g.reset_cooldown_ms = ivo_g.layer_cooldown_base_ms;
  ivo_g.reset_cooldown_until_ms = 0.0;
  ivo_g.reset_last_sent_ms = 0.0;
  ivo_g.reset_delayed_at_ms = 0.0;
  ivo_g.reset_timer_target_ms = 0.0;
  ivo_g.reset_pending_tail = false;
  ++ivo_g.reset_timer_gen;
  ivo_g.layer_event_seq = 0U;
  ivo_g.g3d_reset_seq = new_ops_applied;
  ivo_g.g3d_ending_seq = 0U;
  ivo_g.unacked_op_bytes = 0U;
  ivo_g.unacked_g3d_upload_bytes = 0U;
  ivo_g.acked_op_seq = ivo_g.sent_op_seq = ivo_g.next_op_seq = new_ops_applied;
  ivo_g.dev_instance = new_instance;
  ivo_g.dev_content_lost = new_content_lost;
  ivo_g.dev_fail_total = new_fail_total;
  u32_set_clear(&ivo_g.enqueued_programs);
  u32_set_clear(&ivo_g.failed_programs);
  u32_set_clear(&ivo_g.layers_sent);
  ivo_blocked_clear(&ivo_g.blocked_layers);
  g3d_buf_clear(&ivo_g.g3d_buffers);
  ivo_g.g3d_live_buffer_bytes = 0U;
  u64_map_clear(&ivo_g.g3d_layer_rt_bytes);
  u32_set_clear(&ivo_g.g3d_layer_special_target);
  ivo_g.g3d_live_rt_bytes = 0U;
  u32_set_clear(&ivo_g.g3d_samplers);
  u64_map_clear(&ivo_g.g3d_pipelines);
  u32_set_clear(&ivo_g.g3d_failed_buffers);
  u32_set_clear(&ivo_g.g3d_failed_samplers);
  u32_set_clear(&ivo_g.g3d_failed_pipelines);
  u32_set_clear(&ivo_g.g3d_late);
  for (size_t i = 0; i < ivo_g.shader_programs.count; ++i) {
    ivo_g.shader_programs.items[i].def_seq = 0;
  }
  if (ivo_shader_enabled() && ivo_g.shader_programs.count > 0U) {
    // shader_programs is kept sorted ascending by id.
    for (size_t i = 0; i < ivo_g.shader_programs.count; ++i) {
      uint32_t pid = ivo_g.shader_programs.items[i].id;
      ivo_blob *src = ivo_g.shader_programs.items[i].source;
      iv_op op = {.kind = IV_OP_PROGRAM,
                  .u.program = {.id = pid,
                                .lang = ivo_g.shader_lang,
                                .length = (uint32_t)src->len,
                                .source = (const char *)src->data}};
      if (ivo_queue_op(&op, src)) {
        ivo_g.shader_programs.items[i].def_seq = ivo_g.next_op_seq;
        ivo_u32_set_add(&ivo_g.enqueued_programs, pid);
      }
    }
  }
  if (ivo_shader_enabled() && (!only_if_had_gpu || had_gpu)) {
    ivo_host.outside(22, 0, 0);
  }
  if (ivo_g.unacked_ops.count > 0U) ivo_host.schedule_any(0);
  imports_tell();
}

void ivo_configure(uint32_t abi_version, uint32_t shader_lang, uint32_t caps, uint32_t gpu3d_caps,
                   uint64_t live_bytes, bool epoch_changed) {
  if (epoch_changed) ivo_g.epoch_ops_sent = false;
  ivo_g.abi_version = abi_version;
  ivo_g.shader_lang = shader_lang;
  ivo_g.caps = caps;
  ivo_g.live_bytes = live_bytes;
  ivo_g.g3d_runtime_caps = gpu3d_caps;

  prog_map_free(&ivo_g.shader_programs);
  u32_set_free(&ivo_g.enqueued_programs);
  u32_set_free(&ivo_g.failed_programs);
  u32_set_free(&ivo_g.layers_sent);
  blocked_free(&ivo_g.blocked_layers);
  g3d_buf_free(&ivo_g.g3d_buffers);
  u32_set_free(&ivo_g.g3d_samplers);
  u64_map_free(&ivo_g.g3d_pipelines);
  u32_set_free(&ivo_g.g3d_failed_buffers);
  u32_set_free(&ivo_g.g3d_failed_samplers);
  u32_set_free(&ivo_g.g3d_failed_pipelines);
  u32_set_free(&ivo_g.g3d_late);
  ivo_g.g3d_error = MB_GPU3D_ERR_NONE;
  ivo_g.g3d_live_buffer_bytes = 0U;
  u64_map_free(&ivo_g.g3d_layer_rt_bytes);
  u32_set_free(&ivo_g.g3d_layer_special_target);
  ivo_g.g3d_live_rt_bytes = 0U;
  ivo_g.unacked_g3d_upload_bytes = 0U;
  ivo_g.g3d_reset_seq = 0U;
  ivo_g.g3d_ending_seq = 0U;
  op_queue_free(&ivo_g.unacked_ops);
  ++ivo_g.stream_gen;
  report_queue_clear(&ivo_g.queued_ops_reports);
  ivo_g.ops_report_overflow = false;
  imports_fail_all();
  import_queue_free(&ivo_g.imports_pending);
  i32_set_free(&ivo_g.owed_surfaces);
  ivo_g.owed_timer_armed = false;
  ++ivo_g.owed_timer_gen;
  ivo_g.owed_idle_fires = 0U;
  ivo_g.owed_last_acked_seq = 0U;
  ivo_g.reset_cooldown_ms = ivo_g.layer_cooldown_base_ms;
  ivo_g.reset_cooldown_until_ms = 0.0;
  ivo_g.reset_last_sent_ms = 0.0;
  ivo_g.reset_delayed_at_ms = 0.0;
  ivo_g.reset_timer_target_ms = 0.0;
  ivo_g.reset_pending_tail = false;
  ++ivo_g.reset_timer_gen;
  ivo_g.layer_event_seq = 0U;
  ivo_g.unacked_op_bytes = 0U;
  ivo_g.next_op_seq = ivo_g.acked_op_seq = ivo_g.sent_op_seq = 0U;
  ivo_g.dev_instance = ivo_g.dev_content_lost = ivo_g.dev_fail_total = 0U;
  ivo_g.head_stall_seq = 0U;
  ivo_g.head_stall_ticks = 0U;
}

void ivo_restart(void) {
  ivo_g.epoch_ops_sent = false;
  report_queue_clear(&ivo_g.queued_ops_reports);
  ivo_g.ops_report_overflow = false;
  handle_device_restart(0U, 0U, 0U, 0U, true);
}

void ivo_tick(void) { flush_reset_tail(); }

void ivo_surface_detached(int wid) { i32_set_remove(&ivo_g.owed_surfaces, wid); }

bool ivo_owed(int wid) { return ivo_i32_set_has(&ivo_g.owed_surfaces, wid); }

bool ivo_resume_owed(int wid) {
  if (ivo_g.unacked_ops.count > 0U || awaits_late()) arm_owed_timer();
  return ivo_owed(wid) || awaits_pipeline() || awaits_late();
}

// ---- Shader create / destroy ----

int ivo_shader_create(int wid, int id, const char *src_bytes, int src_len) {
  if (!ivo_shader_enabled() || id <= 0 || !src_bytes || src_len <= 0 || src_len > IV_MAX_SHADER_SOURCE)
    return 0;
  if (memchr(src_bytes, 0, (size_t)src_len) != NULL) return 0;
  ivo_blob *src = ivo_blob_new(src_bytes, (size_t)src_len);
  if (!src) return 0;
  uint32_t pid = (uint32_t)id;
  ivo_blob *existing = prog_map_get(&ivo_g.shader_programs, pid);
  if (ivo_u32_set_has(&ivo_g.enqueued_programs, pid) &&
      !ivo_u32_set_has(&ivo_g.failed_programs, pid) &&
      existing && existing->len == src->len &&
      (src->len == 0U || memcmp(existing->data, src->data, src->len) == 0)) {
    ivo_blob_release(src);
    return 1;
  }
  if (!ivo_u32_set_has(&ivo_g.enqueued_programs, pid) &&
      ivo_g.enqueued_programs.count >= (size_t)IV_MAX_PROGRAMS) {
    ivo_blob_release(src);
    return 0;
  }
  iv_op op = {.kind = IV_OP_PROGRAM,
              .u.program = {.id = pid,
                            .lang = ivo_g.shader_lang,
                            .length = (uint32_t)src_len,
                            .source = (const char *)src->data}};
  if (!ivo_queue_op(&op, src)) {
    ivo_blob_release(src);
    return 0;
  }
  prog_map_set(&ivo_g.shader_programs, pid, src, ivo_g.next_op_seq);
  ivo_blob_release(src);
  ivo_u32_set_remove(&ivo_g.failed_programs, pid);
  ivo_u32_set_add(&ivo_g.enqueued_programs, pid);
  ivo_host.schedule_any(wid);
  return 1;
}

void ivo_shader_destroy(int id) {
  if (id <= 0) return;
  uint32_t pid = (uint32_t)id;
  prog_map_remove(&ivo_g.shader_programs, pid);
  ivo_u32_set_remove(&ivo_g.failed_programs, pid);
  if (!ivo_u32_set_has(&ivo_g.enqueued_programs, pid)) return;
  ivo_u32_set_remove(&ivo_g.enqueued_programs, pid);
  iv_op op = {.kind = IV_OP_PROGRAM_DROP, .u.program_drop = {.id = pid}};
  if (ivo_queue_op(&op, NULL)) ivo_host.schedule_any(0);
}

// ---- Reports & re-entrancy FIFO ----

static bool is_layer_write_reason(iv_op_fail_reason reason) {
  return reason == IV_OP_FAIL_LAYER_LIMIT ||
         reason == IV_OP_FAIL_LAYER_BUDGET ||
         reason == IV_OP_FAIL_LAYER_PENDING ||
         reason == IV_OP_FAIL_LAYER_INTERNAL ||
         reason == IV_OP_FAIL_LAYER_CONTENT ||
         reason == IV_OP_FAIL_LAYER_INPUT_MISSING ||
         reason == IV_OP_FAIL_LAYER_IMPORT;
}

typedef struct {
  uint32_t count, flags, g3d_caps;
  uint64_t epoch, inst, ops, lost, fail_total;
} iv_report_header;

static bool parse_ops_report_header(const uint8_t *bytes, size_t length, iv_report_header *h) {
  if (!bytes || length < IV_REPORT_HEADER_BYTES || length > IV_REPORT_MAX) return false;
  uint32_t ver = rd32_le(bytes + 0);
  h->count = rd32_le(bytes + 4);
  h->flags = rd32_le(bytes + 8);
  h->g3d_caps = rd32_le(bytes + 12);
  if (ver != IV_REPORT_V3 || (h->flags & ~(uint32_t)IV_REPORT_FLAG_OVERFLOW) != 0U ||
      h->count > IV_REPORT_MAX_RECORDS ||
      length != IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)h->count)
    return false;
  h->epoch = rd64_le(bytes + 16);
  h->inst = rd64_le(bytes + 24);
  h->ops = rd64_le(bytes + 32);
  h->lost = rd64_le(bytes + 40);
  h->fail_total = rd64_le(bytes + 48);
  return true;
}

static void report_one(const uint8_t *bytes, size_t length) {
  iv_report_header h;
  if (!parse_ops_report_header(bytes, length, &h)) {
    flush_reset_tail();
    return;
  }
  uint32_t count = h.count;
  uint32_t rep_flags = h.flags;
  uint32_t rep_g3d_caps = h.g3d_caps;
  uint64_t rep_epoch = h.epoch;
  uint64_t rep_inst = h.inst;
  uint64_t rep_ops = h.ops;
  uint64_t rep_lost = h.lost;
  uint64_t rep_fail_total = h.fail_total;
  if (!rep_inst || rep_epoch != ivo_host.epoch()) {
    flush_reset_tail();
    return;
  }
  bool need_reset_event = false;
  bool new_caps = ((rep_g3d_caps ^ ivo_g.g3d_runtime_caps) & ~(uint32_t)IV_G3D_CAP_LATE_PIPELINES) != 0U;
  if (ivo_gpu3d_enabled()) ivo_g.g3d_runtime_caps = rep_g3d_caps;
  if (ivo_gpu3d_enabled() && new_caps) {
    if (ivo_g.next_op_seq > ivo_g.g3d_reset_seq) ivo_g.g3d_reset_seq = ivo_g.next_op_seq;
    need_reset_event = true;
  }
  uint64_t gen = ivo_g.stream_gen;
  bool tail_sent = flush_reset_tail();
  if (gen != ivo_g.stream_gen) return;
  uint64_t import_lost_base = (ivo_g.dev_instance && rep_inst == ivo_g.dev_instance) ? ivo_g.dev_content_lost : 0U;
  if (!ivo_g.dev_instance || (rep_inst != ivo_g.dev_instance && ivo_g.acked_op_seq == 0U)) {
    ivo_g.dev_instance = rep_inst;
    ivo_g.dev_content_lost = rep_lost;
    ivo_g.dev_fail_total = 0U;
  } else if (rep_inst != ivo_g.dev_instance) {
    ivo_g.g3d_runtime_caps = ivo_gpu3d_enabled() ? rep_g3d_caps : 0U;
    handle_device_restart(rep_inst, rep_ops, rep_lost, rep_fail_total, false);
    return;
  }
  if (rep_ops > ivo_g.next_op_seq) {
    ivo_g.g3d_runtime_caps = ivo_gpu3d_enabled() ? rep_g3d_caps : 0U;
    handle_device_restart(rep_inst, rep_ops, rep_lost, rep_fail_total, false);
    return;
  }

  uint64_t prev_acked = ivo_g.acked_op_seq;
  ivo_op_queue acked_batch = {0};
  ivo_u32_set failed_write_seqs = {0};
  ivo_u32_set failed_g3d_seqs = {0};
  ivo_u32_ord_set lost_layers = {0};

  if (rep_ops > ivo_g.acked_op_seq) {
    ivo_g.acked_op_seq = rep_ops;
    size_t prune = 0U;
    while (prune < ivo_g.unacked_ops.count && ivo_g.unacked_ops.items[prune].seq <= ivo_g.acked_op_seq) {
      ivo_g.unacked_op_bytes -= ivo_g.unacked_ops.items[prune].wire_bytes;
      if (is_g3d_upload_op(ivo_g.unacked_ops.items[prune].op.kind)) {
        ivo_g.unacked_g3d_upload_bytes -= ivo_g.unacked_ops.items[prune].wire_bytes;
      }
      ++prune;
    }
    if (prune > 0U) {
      acked_batch.items = (ivo_queued_op *)ivo_alloc_bookkeeping(prune * sizeof(ivo_queued_op));
      acked_batch.count = prune;
      acked_batch.cap = prune;
      memcpy(acked_batch.items, ivo_g.unacked_ops.items, prune * sizeof(ivo_queued_op));
      size_t rem = ivo_g.unacked_ops.count - prune;
      if (rem > 0U) {
        memmove(&ivo_g.unacked_ops.items[0], &ivo_g.unacked_ops.items[prune], rem * sizeof(ivo_queued_op));
      }
      ivo_g.unacked_ops.count = rem;
    }
  }
  if (rep_lost > ivo_g.dev_content_lost) {
    ivo_g.dev_content_lost = rep_lost;
    need_reset_event = true;
  }
  uint64_t fail_delta = rep_fail_total >= ivo_g.dev_fail_total ? (rep_fail_total - ivo_g.dev_fail_total) : 0U;
  if (rep_fail_total > ivo_g.dev_fail_total) ivo_g.dev_fail_total = rep_fail_total;
  bool records_dropped = (rep_flags & IV_REPORT_FLAG_OVERFLOW) != 0U || fail_delta > (uint64_t)count;
  if (records_dropped) need_reset_event = true;
  bool import_proven = !records_dropped && rep_lost <= import_lost_base;

  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t *p = bytes + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)i;
    iv_op_fail_reason reason = (iv_op_fail_reason)rd32_le(p + 0);
    uint32_t seq_lo = rd32_le(p + 4);
    if (is_layer_write_reason(reason)) {
      ivo_u32_set_add(&failed_write_seqs, seq_lo);
    } else if (reason == IV_OP_FAIL_G3D_OBJECT_CONTENT || reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL) {
      ivo_u32_set_add(&failed_g3d_seqs, seq_lo);
    }
  }

  if (acked_batch.count > 0U && ivo_g.blocked_layers.count > 0U && !records_dropped) {
    for (size_t i = 0; i < acked_batch.count; ++i) {
      const ivo_queued_op *it = &acked_batch.items[i];
      uint32_t tgt = 0;
      if (!is_layer_write_op(&it->op, &tgt, NULL)) continue;
      if (it->op.kind == IV_OP_LAYER_IMPORT && !import_proven) continue;
      if (ivo_u32_set_has(&failed_write_seqs, (uint32_t)it->seq)) continue;
      ivo_blocked_layer *d = ivo_blocked_find(&ivo_g.blocked_layers, tgt);
      if (d) d->deferred = false;
    }
  }

  bool late_settled = false;
  bool any_promoted = false;
  if (acked_batch.count > 0U && ivo_g.blocked_layers.count > 0U) {
    double now = layer_now_ms();
    bool any_unblocked = false;
    for (size_t bi = 0; bi < ivo_g.blocked_layers.count; ++bi) {
      ivo_blocked_layer *b = &ivo_g.blocked_layers.items[bi];
      if (!b->persistent || b->until_ms <= 0.0) continue;
      uint32_t blid = b->layer_id;
      for (size_t i = 0; i < acked_batch.count; ++i) {
        const ivo_queued_op *it = &acked_batch.items[i];
        if (it->op.kind == IV_OP_LAYER_DROP && it->op.u.layer_drop.layer != blid &&
            it->seq > b->blocked_at_seq) {
          b->until_ms = 0.0;
          any_unblocked = true;
          if (b->owed_reset) {
            b->settle_at_ms = now;
            any_promoted = true;
          }
          break;
        }
      }
    }
    if (any_unblocked) recompute_delayed_reset();
  }

  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t *p = bytes + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)i;
    iv_op_fail_reason reason = (iv_op_fail_reason)rd32_le(p + 0);
    uint32_t seq_lo = rd32_le(p + 4);
    uint32_t rec_layer = rd32_le(p + 8);
    uint32_t aux = rd32_le(p + 12);
    if (reason == IV_OP_FAIL_COMPILE || reason == IV_OP_FAIL_PROGRAM_LIMIT ||
        reason == IV_OP_FAIL_PROGRAM_MISSING) {
      uint32_t obj_id = 0;
      uint64_t fail_seq = 0;
      if (reason == IV_OP_FAIL_PROGRAM_MISSING) {
        for (size_t j = 0; j < acked_batch.count; ++j) {
          const ivo_queued_op *it = &acked_batch.items[j];
          if ((uint32_t)it->seq == seq_lo && it->op.kind == IV_OP_SHADER_RUN) {
            fail_seq = it->seq;
            obj_id = it->op.u.shader_run.program;
            break;
          }
        }
      } else {
        for (size_t j = 0; j < acked_batch.count; ++j) {
          const ivo_queued_op *it = &acked_batch.items[j];
          uint32_t oid = 0;
          if ((uint32_t)it->seq == seq_lo && is_object_def_op(&it->op, &oid)) {
            fail_seq = it->seq;
            obj_id = oid;
            break;
          }
        }
      }
      if (!obj_id) obj_id = aux;
      if (!fail_seq) fail_seq = acked_seq_from_lo(seq_lo, rep_ops);
      if (obj_id) {
        const ivo_prog_entry *pe = prog_map_find(&ivo_g.shader_programs, obj_id);
        if (!pe || pe->def_seq == 0U) {
          // Destroyed or not yet enqueued for the current device instance: ignore.
        } else if (fail_seq == 0U || fail_seq >= pe->def_seq) {
          ivo_u32_set_add(&ivo_g.failed_programs, obj_id);
        }
      }
    } else if (is_layer_write_reason(reason)) {
      if (reason == IV_OP_FAIL_LAYER_IMPORT) continue;
      uint64_t fail_seq = 0;
      uint32_t target_layer = rec_layer;
      for (size_t j = 0; j < acked_batch.count; ++j) {
        const ivo_queued_op *it = &acked_batch.items[j];
        uint32_t tgt = 0;
        if ((uint32_t)it->seq == seq_lo && is_layer_write_op(&it->op, &tgt, NULL)) {
          fail_seq = it->seq;
          target_layer = tgt;
          break;
        }
      }
      if (!target_layer) continue;
      bool covered = false;
      if (fail_seq) {
        for (size_t j = 0; j < acked_batch.count; ++j) {
          const ivo_queued_op *it = &acked_batch.items[j];
          if (it->seq <= fail_seq) continue;
          if (it->op.kind == IV_OP_LAYER_DROP && it->op.u.layer_drop.layer == target_layer) {
            covered = true;
            break;
          }
          uint32_t tgt = 0;
          bool overwrites = false;
          if (it->op.kind == IV_OP_LAYER_IMPORT && !import_proven) continue;
          if (is_layer_write_op(&it->op, &tgt, &overwrites) && overwrites && tgt == target_layer &&
              !ivo_u32_set_has(&failed_write_seqs, (uint32_t)it->seq)) {
            covered = true;
            break;
          }
        }
      }
      bool by_inflight_write = false;
      for (size_t j = 0; j < ivo_g.unacked_ops.count; ++j) {
        if (covered) break;
        const ivo_queued_op *it = &ivo_g.unacked_ops.items[j];
        if (fail_seq && it->seq <= fail_seq) continue;
        if (it->op.kind == IV_OP_LAYER_DROP && it->op.u.layer_drop.layer == target_layer) {
          covered = true;
          by_inflight_write = false;
          break;
        }
        uint32_t tgt = 0;
        bool overwrites = false;
        if (it->op.kind != IV_OP_LAYER_IMPORT &&
            is_layer_write_op(&it->op, &tgt, &overwrites) && overwrites && tgt == target_layer) {
          by_inflight_write = true;
        }
      }
      if (!covered && by_inflight_write) {
        bool waits = true;
        if (reason == IV_OP_FAIL_LAYER_LIMIT || reason == IV_OP_FAIL_LAYER_BUDGET) {
          ivo_blocked_layer *d = layer_entry(target_layer);
          waits = !d->deferred;
          d->deferred = true;
        }
        if (waits) continue;
      }
      if (covered) continue;
      if (reason != IV_OP_FAIL_LAYER_INPUT_MISSING) {
        bool persistent = (reason == IV_OP_FAIL_LAYER_LIMIT || reason == IV_OP_FAIL_LAYER_BUDGET);
        ivo_blocked_layer *b = block_layer(target_layer, persistent);
        if (b && (!fail_seq || fail_seq > ivo_g.layer_event_seq)) {
          b->owed_reset = true;
          double settle = b->until_ms + layer_refusal_grace_ms();
          b->settle_at_ms = settle;
          ivo_request_reset(settle);
          if (gen != ivo_g.stream_gen) goto done;
          u32_ord_add(&lost_layers, target_layer);
        }
      } else if (!fail_seq || fail_seq > ivo_g.layer_event_seq) {
        need_reset_event = true;
      }
    } else if (rec_layer == IV_G3D_OBJ_PIPELINE && takes_late_pipelines() &&
               (reason == IV_OP_G3D_PIPELINE_READY || reason == IV_OP_FAIL_G3D_OBJECT_CONTENT ||
                reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL)) {
      // The op was acknowledged by this report or by one before it. If it is not what defined the pipeline last, that one
      // was dropped, defined again or reset since.
      uint64_t def_seq = 0U;
      if (!ivo_u64_map_get(&ivo_g.g3d_pipelines, aux, &def_seq) || (uint32_t)def_seq != seq_lo ||
          def_seq > ivo_g.acked_op_seq || def_seq <= ivo_g.g3d_reset_seq)
        continue;
      if (ivo_u32_set_has(&ivo_g.g3d_late, aux)) late_settled = true;
      ivo_u32_set_remove(&ivo_g.g3d_late, aux);
      if (reason == IV_OP_G3D_PIPELINE_READY) continue;
      ivo_u32_set_add(&ivo_g.g3d_failed_pipelines, aux);
      if (reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL) need_reset_event = true;
    } else if (reason == IV_OP_FAIL_G3D_OBJECT_CONTENT || reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL) {
      uint32_t obj_kind = rec_layer;
      uint32_t obj_id = aux;
      if (!obj_id || (obj_kind != IV_G3D_OBJ_BUFFER && obj_kind != IV_G3D_OBJ_SAMPLER &&
                      obj_kind != IV_G3D_OBJ_PIPELINE))
        continue;
      uint32_t def_op_kind = obj_kind == IV_G3D_OBJ_BUFFER ? IV_OP_G3D_BUFFER :
                             obj_kind == IV_G3D_OBJ_SAMPLER ? IV_OP_G3D_SAMPLER : IV_OP_G3D_PIPELINE;
      uint32_t drop_op_kind = obj_kind == IV_G3D_OBJ_BUFFER ? IV_OP_G3D_BUFFER_DROP :
                              obj_kind == IV_G3D_OBJ_SAMPLER ? IV_OP_G3D_SAMPLER_DROP : IV_OP_G3D_PIPELINE_DROP;
      uint64_t fail_seq = 0;
      for (size_t j = 0; j < acked_batch.count; ++j) {
        const ivo_queued_op *it = &acked_batch.items[j];
        if ((uint32_t)it->seq == seq_lo && it->op.kind == def_op_kind) {
          uint32_t iid = def_op_kind == IV_OP_G3D_BUFFER ? it->op.u.g3d_buffer.id :
                         def_op_kind == IV_OP_G3D_SAMPLER ? it->op.u.g3d_sampler.id : it->op.u.g3d_pipeline.id;
          if (iid == obj_id) {
            fail_seq = it->seq;
            break;
          }
        }
      }
      if (fail_seq && fail_seq <= ivo_g.g3d_reset_seq) continue;
      bool live_now = (obj_kind == IV_G3D_OBJ_BUFFER && ivo_g3d_buffer_find(&ivo_g.g3d_buffers, obj_id) != NULL) ||
                      (obj_kind == IV_G3D_OBJ_SAMPLER && ivo_u32_set_has(&ivo_g.g3d_samplers, obj_id)) ||
                      (obj_kind == IV_G3D_OBJ_PIPELINE && ivo_u64_map_get(&ivo_g.g3d_pipelines, obj_id, NULL));
      if (!live_now) continue;
      bool covered = false;
      if (fail_seq) {
        for (size_t j = 0; j < acked_batch.count; ++j) {
          const ivo_queued_op *it = &acked_batch.items[j];
          if (it->seq <= fail_seq) continue;
          if (it->op.kind == IV_OP_G3D_RESET) { covered = true; break; }
          if (it->op.kind == drop_op_kind) {
            uint32_t did = drop_op_kind == IV_OP_G3D_BUFFER_DROP ? it->op.u.g3d_buffer_drop.id :
                           drop_op_kind == IV_OP_G3D_SAMPLER_DROP ? it->op.u.g3d_sampler_drop.id :
                           it->op.u.g3d_pipeline_drop.id;
            if (did == obj_id) { covered = true; break; }
          } else if (it->op.kind == def_op_kind &&
                     !ivo_u32_set_has(&failed_g3d_seqs, (uint32_t)it->seq)) {
            uint32_t did = def_op_kind == IV_OP_G3D_BUFFER ? it->op.u.g3d_buffer.id :
                           def_op_kind == IV_OP_G3D_SAMPLER ? it->op.u.g3d_sampler.id :
                           it->op.u.g3d_pipeline.id;
            bool completes = (def_op_kind != IV_OP_G3D_BUFFER) ||
                             (it->op.u.g3d_buffer.offset + it->op.u.g3d_buffer.length ==
                              it->op.u.g3d_buffer.total_length);
            if (did == obj_id && completes) { covered = true; break; }
          }
        }
      }
      for (size_t j = 0; j < ivo_g.unacked_ops.count; ++j) {
        if (covered) break;
        const ivo_queued_op *it = &ivo_g.unacked_ops.items[j];
        if (fail_seq && it->seq <= fail_seq) continue;
        if (it->op.kind == IV_OP_G3D_RESET) { covered = true; break; }
        if (it->op.kind == drop_op_kind) {
          uint32_t did = drop_op_kind == IV_OP_G3D_BUFFER_DROP ? it->op.u.g3d_buffer_drop.id :
                         drop_op_kind == IV_OP_G3D_SAMPLER_DROP ? it->op.u.g3d_sampler_drop.id :
                         it->op.u.g3d_pipeline_drop.id;
          if (did == obj_id) { covered = true; break; }
        } else if (it->op.kind == def_op_kind) {
          uint32_t did = def_op_kind == IV_OP_G3D_BUFFER ? it->op.u.g3d_buffer.id :
                         def_op_kind == IV_OP_G3D_SAMPLER ? it->op.u.g3d_sampler.id :
                         it->op.u.g3d_pipeline.id;
          if (did == obj_id) { covered = true; break; }
        }
      }
      if (covered) continue;
      if (obj_kind == IV_G3D_OBJ_BUFFER) {
        ivo_u32_set_add(&ivo_g.g3d_failed_buffers, obj_id);
      } else if (obj_kind == IV_G3D_OBJ_SAMPLER) {
        ivo_u32_set_add(&ivo_g.g3d_failed_samplers, obj_id);
      } else {
        ivo_u32_set_add(&ivo_g.g3d_failed_pipelines, obj_id);
      }
      if (reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL && (!fail_seq || fail_seq > ivo_g.g3d_reset_seq)) {
        need_reset_event = true;
      }
    }
  }

  if (ivo_g.imports_pending.count > 0U && ivo_g.acked_op_seq > 0U) {
    size_t settled_n = 0U;
    while (settled_n < ivo_g.imports_pending.count &&
           ivo_g.imports_pending.items[settled_n].seq <= ivo_g.acked_op_seq) {
      ++settled_n;
    }
    if (settled_n > 0U) {
      ivo_import *settled = (ivo_import *)ivo_alloc_bookkeeping(settled_n * sizeof(ivo_import));
      memcpy(settled, ivo_g.imports_pending.items, settled_n * sizeof(ivo_import));
      size_t rem = ivo_g.imports_pending.count - settled_n;
      if (rem > 0U) {
        memmove(&ivo_g.imports_pending.items[0], &ivo_g.imports_pending.items[settled_n],
                rem * sizeof(ivo_import));
      }
      ivo_g.imports_pending.count = rem;
      for (size_t i = 0; i < settled_n; ++i) {
        ivo_import imp = settled[i];
        if (imp.muted) continue;
        bool still_import = false;
        for (size_t j = 0; j < acked_batch.count; ++j) {
          if (acked_batch.items[j].seq == imp.seq) {
            still_import = (acked_batch.items[j].op.kind == IV_OP_LAYER_IMPORT);
            break;
          }
        }
        bool ok = import_proven &&
                  !ivo_u32_set_has(&failed_write_seqs, (uint32_t)imp.seq) && still_import;
        imp.state = ok ? 1 : 0;
        import_queue_push(&ivo_g.imports_settling, &imp);
      }
      free(settled);
    }
  }

  if (lost_layers.count > 0U && ivo_shader_enabled()) {
    for (size_t i = 0; i < lost_layers.count; ++i) {
      ivo_host.outside(27, (int)lost_layers.items[i], 0);
      if (gen != ivo_g.stream_gen) goto done;
    }
  }
  if (need_reset_event && !tail_sent) {
    ivo_g.g3d_ending_seq = ivo_g.acked_op_seq;
    ivo_request_reset(0.0);
    if (gen != ivo_g.stream_gen) goto done;
  } else if (any_promoted) {
    flush_reset_tail();
    if (gen != ivo_g.stream_gen) goto done;
  }
  if (rep_ops > prev_acked && ivo_g.owed_surfaces.count > 0U) {
    size_t n = ivo_g.owed_surfaces.count;
    int stack_ids[64];
    int stack_stale[64];
    int *ids = n <= 64U ? stack_ids : (int *)ivo_alloc_bookkeeping(n * sizeof(int));
    int *stale = n <= 64U ? stack_stale : (int *)ivo_alloc_bookkeeping(n * sizeof(int));
    size_t stale_n = 0U;
    memcpy(ids, ivo_g.owed_surfaces.items, n * sizeof(int));
    for (size_t i = 0; i < n; ++i) {
      if (ivo_host.surface_state(ids[i]) != IVO_SURFACE_NONE) {
        ivo_host.schedule_surface(ids[i]);
      } else {
        stale[stale_n++] = ids[i];
      }
    }
    for (size_t i = 0; i < stale_n; ++i) i32_set_remove(&ivo_g.owed_surfaces, stale[i]);
    if (ids != stack_ids) free(ids);
    if (stale != stack_stale) free(stale);
    if (ivo_g.owed_surfaces.count > 0U && ivo_g.unacked_ops.count > 0U) arm_owed_timer();
  } else if (ivo_g.owed_surfaces.count == 0U && ivo_g.unacked_ops.count > 0U) {
    ivo_host.schedule_any(0);
  }
  // A pipeline the app may be waiting for: its status is read as a frame begins, and nothing asks again after this
  // report. So every surface owes a frame, also a paused one, which keeps it until it is resumed: whichever ticks next
  // tells the app, whatever pauses or closes before.
  bool tell = late_settled;
  for (size_t i = 0; i < acked_batch.count && !tell; ++i) tell = acked_batch.items[i].op.kind == IV_OP_G3D_PIPELINE;
  if (tell) {
    for (int wid = ivo_host.next_surface(0); wid > 0; wid = ivo_host.next_surface(wid)) ivo_host.schedule_surface(wid);
  }
  imports_tell();

done:
  u32_ord_free(&lost_layers);
  u32_set_free(&failed_g3d_seqs);
  u32_set_free(&failed_write_seqs);
  op_queue_free(&acked_batch);
}

void ivo_report(const uint8_t *bytes, size_t length) {
  if (ivo_g.in_ops_report) {
    if (ivo_g.queued_ops_reports.count < (size_t)IVO_MAX_QUEUED_OPS_REPORTS) {
      ivo_blob *copy = (bytes && length > 0U && length <= IV_REPORT_MAX)
                           ? ivo_blob_new_bookkeeping(bytes, length)
                           : NULL;
      report_queue_push(&ivo_g.queued_ops_reports, copy);
    } else {
      iv_report_header h;
      if (parse_ops_report_header(bytes, length, &h) && h.inst != 0U && h.epoch == ivo_host.epoch()) {
        ivo_g.ops_report_overflow = true;
      }
    }
    return;
  }
  ivo_g.in_ops_report = true;
  report_one(bytes, length);
  while (ivo_g.queued_ops_reports.count > 0U || ivo_g.ops_report_overflow) {
    if (ivo_g.queued_ops_reports.count > 0U) {
      ivo_blob *next = report_queue_pop_front(&ivo_g.queued_ops_reports);
      report_one(next ? next->data : NULL, next ? next->len : 0U);
      ivo_blob_release(next);
    } else {
      ivo_g.ops_report_overflow = false;
      imports_fail_on_overflow();
      if (ivo_shader_enabled()) ivo_request_reset(0.0);
      imports_tell();
    }
  }
  ivo_g.in_ops_report = false;
}

// ---- Layer & 3D mirror helper ----

static void g3d_clear_layer_rt_mirror(uint32_t layer_id) {
  uint64_t old = 0;
  if (ivo_u64_map_get(&ivo_g.g3d_layer_rt_bytes, layer_id, &old)) {
    size_t ob = (size_t)old;
    ivo_g.g3d_live_rt_bytes = ivo_g.g3d_live_rt_bytes >= ob ? (ivo_g.g3d_live_rt_bytes - ob) : 0U;
    u64_map_remove(&ivo_g.g3d_layer_rt_bytes, layer_id);
  }
  ivo_u32_set_remove(&ivo_g.g3d_layer_special_target, layer_id);
}

// ---- Shader run, layer import, layer destroy ----

int ivo_shader_run(int wid, int prog_id, int layer_id, int w, int h, const double *uniforms, int n_uniforms,
                   const int *tex_ids, int n_tex, int flags) {
  if (!ivo_shader_enabled() || prog_id <= 0 || layer_id <= 0 ||
      layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) || w <= 0 || w > IV_MAX_SIDE || h <= 0 || h > IV_MAX_SIDE)
    return 0;
  if (flags & ~(IV_SHADER_FLAG_FLOAT16 | IV_SHADER_FLAG_MIPMAPS)) return 0;
  if (n_uniforms < 0 || (n_uniforms > 0 && !uniforms) || n_tex < 0 || (n_tex > 0 && !tex_ids)) return 0;
  uint32_t pid = (uint32_t)prog_id;
  if (ivo_u32_set_has(&ivo_g.failed_programs, pid)) return 0;
  ivo_blob *src = prog_map_get(&ivo_g.shader_programs, pid);
  if (!src) return 0;
  uint32_t lid = (uint32_t)layer_id;
  if (layer_refuses_write(layer_id)) return 0;

  if (!ivo_u32_set_has(&ivo_g.layers_sent, lid) && ivo_g.layers_sent.count >= (size_t)IV_MAX_LAYERS) return 0;
  size_t bpp = (flags & IV_SHADER_FLAG_FLOAT16) ? 8U : 4U;
  if ((size_t)w * (size_t)h * bpp > (size_t)ivo_g.live_bytes) return 0;

  iv_op run = {.kind = IV_OP_SHADER_RUN};
  run.u.shader_run.program = pid;
  run.u.shader_run.layer = lid;
  run.u.shader_run.width = (uint32_t)w;
  run.u.shader_run.height = (uint32_t)h;
  run.u.shader_run.flags = (uint32_t)flags;
  int nt = n_tex > IV_MAX_SHADER_INPUTS ? IV_MAX_SHADER_INPUTS : n_tex;
  uint32_t target_tid = (uint32_t)IV_LAYER_TEX_BASE + lid;
  for (int i = 0; i < nt; ++i) {
    if (tex_ids[i] < 0) return 0;
    uint32_t tid = (uint32_t)tex_ids[i];
    if (tid != 0U && (tid <= IV_LAYER_TEX_BASE || tid > 0xffffffU || tid == target_tid)) return 0;
    run.u.shader_run.inputs[i] = tid;
  }
  int nu = n_uniforms > IV_MAX_SHADER_UNIFORMS ? IV_MAX_SHADER_UNIFORMS : n_uniforms;
  run.u.shader_run.uniform_count = (uint32_t)nu;
  for (int i = 0; i < nu; ++i) {
    float fv = (float)uniforms[i];
    if (!isfinite(fv)) return 0;
    run.u.shader_run.uniforms[i] = fv;
  }
  if (iv_wire_op_check(&run) != IV_OK) return 0;

  bool need_prog = !ivo_u32_set_has(&ivo_g.enqueued_programs, pid);
  if (need_prog && ivo_g.enqueued_programs.count >= (size_t)IV_MAX_PROGRAMS) return 0;
  iv_op prog_op = {.kind = IV_OP_PROGRAM,
                   .u.program = {.id = pid,
                                 .lang = ivo_g.shader_lang,
                                 .length = (uint32_t)src->len,
                                 .source = (const char *)src->data}};
  if (need_prog && iv_wire_op_check(&prog_op) != IV_OK) return 0;
  size_t need_count = need_prog ? 2U : 1U;
  size_t need_bytes = op_wire_size(&run) + (need_prog ? op_wire_size(&prog_op) : 0U);
  if (ivo_g.unacked_ops.count >= (size_t)IVO_MAX_UNACKED_OPS ||
      need_count > (size_t)IVO_MAX_UNACKED_OPS - ivo_g.unacked_ops.count ||
      ivo_g.unacked_op_bytes >= (size_t)IVO_MAX_QUEUED_OP_BYTES ||
      need_bytes > (size_t)IVO_MAX_QUEUED_OP_BYTES - ivo_g.unacked_op_bytes)
    return 0;
  if (need_prog) {
    ivo_queue_op(&prog_op, src);
    ivo_prog_entry *pe = prog_map_find(&ivo_g.shader_programs, pid);
    if (pe) pe->def_seq = ivo_g.next_op_seq;
    ivo_u32_set_add(&ivo_g.enqueued_programs, pid);
  }
  ivo_queue_op(&run, NULL);
  if (ivo_u32_set_has(&ivo_g.g3d_layer_special_target, lid) &&
      (flags & (IV_SHADER_FLAG_FLOAT16 | IV_SHADER_FLAG_MIPMAPS)) == 0) {
    g3d_clear_layer_rt_mirror(lid);
  }
  clear_layer_owed_reset(layer_id);
  ivo_u32_set_add(&ivo_g.layers_sent, lid);
  ivo_host.schedule_any(wid);
  return 1;
}

int ivo_layer_import(int wid, int frame, int layer_id, int w, int h, int flags) {
  if (!ivo_import_enabled() || frame <= 0 || layer_id <= 0 ||
      layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) || w <= 0 || w > IV_MAX_SIDE || h <= 0 || h > IV_MAX_SIDE)
    return 0;
  if (flags & ~IV_IMPORT_FLAG_MIPMAPS) return 0;
  if (ivo_g.import_next_request == INT_MAX) return 0;
  if (ivo_g.imports_pending.count >= (size_t)IV_MAX_IMPORTS) return 0;
  uint32_t lid = (uint32_t)layer_id;
  for (size_t i = 0; i < ivo_g.imports_pending.count; ++i) {
    if (!ivo_g.imports_pending.items[i].muted && ivo_g.imports_pending.items[i].layer == lid) return 0;
  }
  if (ivo_u32_set_has(&ivo_g.g3d_layer_special_target, lid)) return 0;
  if (layer_refuses_write(layer_id)) return 0;
  if (!ivo_u32_set_has(&ivo_g.layers_sent, lid) && ivo_g.layers_sent.count >= (size_t)IV_MAX_LAYERS) return 0;
  if ((size_t)w * (size_t)h * 4U > (size_t)ivo_g.live_bytes) return 0;
  iv_op imp = {.kind = IV_OP_LAYER_IMPORT,
               .u.layer_import = {.layer = lid,
                                  .frame = (uint32_t)frame,
                                  .width = (uint32_t)w,
                                  .height = (uint32_t)h,
                                  .flags = (uint32_t)flags}};
  if (iv_wire_op_check(&imp) != IV_OK) return 0;
  if (!ivo_queue_op(&imp, NULL)) return 0;
  int req = ++ivo_g.import_next_request;
  ivo_import entry;
  entry.request = req;
  entry.state = 0;
  entry.seq = ivo_g.next_op_seq;
  entry.layer = lid;
  entry.muted = false;
  import_queue_push(&ivo_g.imports_pending, &entry);
  ivo_u32_set_add(&ivo_g.layers_sent, lid);
  ivo_host.schedule_any(wid);
  return req;
}

void ivo_layer_destroy(int wid, int layer_id) {
  if (layer_id <= 0) return;
  uint32_t lid = (uint32_t)layer_id;
  for (size_t i = 0; i < ivo_g.imports_pending.count; ++i) {
    if (ivo_g.imports_pending.items[i].layer == lid) ivo_g.imports_pending.items[i].muted = true;
  }
  for (size_t i = 0; i < ivo_g.imports_settling.count; ++i) {
    if (ivo_g.imports_settling.items[i].layer == lid) ivo_g.imports_settling.items[i].muted = true;
  }
  g3d_clear_layer_rt_mirror(lid);
  blocked_remove(&ivo_g.blocked_layers, lid);
  recompute_delayed_reset();
  if (!ivo_u32_set_has(&ivo_g.layers_sent, lid)) return;
  ivo_u32_set_remove(&ivo_g.layers_sent, lid);
  iv_op drop = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = lid}};
  if (ivo_queue_op(&drop, NULL)) ivo_host.schedule_any(wid);
}

// ---- Layer render (four-stage handoff with host) ----

bool ivo_layer_render_begin(int layer_id, int pw, int ph, double scale, const float *inst, int count) {
  if (!ivo_layer_render_enabled()) return false;
  if (layer_id <= 0 || layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) ||
      pw <= 0 || pw > IV_MAX_SIDE || ph <= 0 || ph > IV_MAX_SIDE ||
      !isfinite(scale) || !(scale > 0.0 && scale <= 16.0) || count < 0 || count > IV_MAX_INSTANCES ||
      (count > 0 && !inst))
    return false;
  // Ask the wire itself, with the float the op will carry, so this stage never admits a size or scale the codec rejects.
  iv_op probe = {.kind = IV_OP_LAYER_RENDER,
                 .u.layer_render = {.layer = (uint32_t)layer_id, .width = (uint32_t)pw, .height = (uint32_t)ph,
                                    .scale = (float)scale}};
  if (iv_wire_op_check(&probe) != IV_OK) return false;
  if (layer_refuses_write(layer_id)) return false;
  return true;
}

bool ivo_layer_render_admit(int layer_id, int pw, int ph) {
  uint32_t lid = (uint32_t)layer_id;
  if (!ivo_u32_set_has(&ivo_g.layers_sent, lid) && ivo_g.layers_sent.count >= (size_t)IV_MAX_LAYERS)
    return false;
  if ((size_t)pw * (size_t)ph * 4U > (size_t)ivo_g.live_bytes) return false;
  return true;
}

bool ivo_layer_render_copy(const float *rows, int n, ivo_blob **out) {
  *out = NULL;
  if (n < 0 || n > IV_MAX_LAYER_RENDER_INSTANCES) return false;
  size_t inst_bytes = (size_t)n * IV_INSTANCE_FLOATS * sizeof(float);
  if (8U + 24U + inst_bytes > (size_t)IV_MAX_LAYER_RENDER_BYTES) return false;
  if (inst_bytes == 0U) return true;
  ivo_blob *inst_data = ivo_blob_new(rows, inst_bytes);
  if (!inst_data) return false;
  *out = inst_data;
  return true;
}

int ivo_layer_render_commit(int wid, int layer_id, int pw, int ph, double scale, uint32_t atlas_gen, int n,
                            ivo_blob *inst_data) {
  uint32_t lid = (uint32_t)layer_id;
  iv_op op = {
      .kind = IV_OP_LAYER_RENDER,
      .u.layer_render = {
          .layer = lid,
          .width = (uint32_t)pw,
          .height = (uint32_t)ph,
          .atlas_generation = atlas_gen,
          .instance_count = (uint32_t)n,
          .scale = (float)scale,
          .instances = inst_data ? (const float *)inst_data->data : NULL,
      },
  };
  if (!ivo_queue_op(&op, inst_data)) {
    ivo_blob_release(inst_data);
    return 0;
  }
  ivo_blob_release(inst_data);
  if (ivo_u32_set_has(&ivo_g.g3d_layer_special_target, lid)) g3d_clear_layer_rt_mirror(lid);
  clear_layer_owed_reset(layer_id);
  ivo_u32_set_add(&ivo_g.layers_sent, lid);
  ivo_host.schedule_any(wid);
  return 1;
}

// ---- Mesh draw batch ----

int ivo_mesh_draw_batch(int wid, int target_layer_id, int phys_w, int phys_h, int clear,
                        const float *verts, int n_verts,
                        const int32_t *indices, int n_indices,
                        const float *cmds, int n_cmds) {
  if (!ivo_mesh_enabled()) return 0;
  if (target_layer_id <= 0 || target_layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) ||
      phys_w <= 0 || phys_w > IV_MAX_SIDE || phys_h <= 0 || phys_h > IV_MAX_SIDE)
    return 0;
  if (n_verts <= 0 || n_indices < 3 || n_cmds <= 0 || n_cmds > IV_MAX_MESH_CMDS ||
      !verts || !indices || !cmds)
    return 0;
  uint32_t lid = (uint32_t)target_layer_id;
  if (layer_refuses_write(target_layer_id)) return 0;
  if (!ivo_u32_set_has(&ivo_g.layers_sent, lid) && ivo_g.layers_sent.count >= (size_t)IV_MAX_LAYERS) return 0;
  if ((size_t)phys_w * (size_t)phys_h * 4U > (size_t)ivo_g.live_bytes) return 0;
  if ((uint32_t)n_verts > (uint32_t)IV_MAX_MESH_DRAW_BYTES / (4U * IV_MESH_VERT_FLOATS) ||
      (uint32_t)n_indices > (uint32_t)IV_MAX_MESH_DRAW_BYTES / 4U)
    return 0;
  size_t vbytes = (size_t)n_verts * (4U * IV_MESH_VERT_FLOATS);
  size_t ibytes = (size_t)n_indices * 4U;
  size_t cbytes = (size_t)n_cmds * (4U * IV_MESH_CMD_FLOATS);
  if (8U + 28U + vbytes + ibytes + cbytes > (size_t)IV_MAX_MESH_DRAW_BYTES) return 0;
  for (int i = 0; i < n_indices; ++i) {
    if (indices[i] < 0) return 0;
  }
  ivo_blob *packed = ivo_blob_new_uninit(vbytes + ibytes + cbytes);
  if (!packed) return 0;
  uint8_t *dst = packed->data;
  memcpy(dst, verts, vbytes);
  uint32_t *dst_i = (uint32_t *)(dst + vbytes);
  for (int i = 0; i < n_indices; ++i) dst_i[i] = (uint32_t)indices[i];
  memcpy(dst + vbytes + ibytes, cmds, cbytes);
  iv_op op = {
      .kind = IV_OP_MESH_DRAW,
      .u.mesh_draw = {
          .layer = lid,
          .width = (uint32_t)phys_w,
          .height = (uint32_t)phys_h,
          .flags = clear ? IV_MESH_FLAG_CLEAR : 0U,
          .vertex_count = (uint32_t)n_verts,
          .index_count = (uint32_t)n_indices,
          .command_count = (uint32_t)n_cmds,
          .verts = (const float *)dst,
          .indices = (const uint32_t *)(dst + vbytes),
          .cmds = (const float *)(dst + vbytes + ibytes),
      },
  };
  if (iv_wire_op_check(&op) != IV_OK) {
    ivo_blob_release(packed);
    return 0;
  }
  if (!ivo_queue_op(&op, packed)) {
    ivo_blob_release(packed);
    return 0;
  }
  ivo_blob_release(packed);
  if (ivo_u32_set_has(&ivo_g.g3d_layer_special_target, lid)) g3d_clear_layer_rt_mirror(lid);
  if (clear) clear_layer_owed_reset(target_layer_id);
  ivo_u32_set_add(&ivo_g.layers_sent, lid);
  ivo_host.schedule_any(wid);
  return 1;
}

// ---- GPU 3D ----

// Every call starts out refused for good, until something else is found.
static bool g3d_queue(const iv_op *op, ivo_blob *source) {
  if (ivo_queue_op(op, source)) return true;
  if (iv_wire_op_check(op) == IV_OK) ivo_g.g3d_error = MB_GPU3D_ERR_FULL;
  return false;
}

static bool g3d_enqueue_buffer_chunks(uint32_t id, uint32_t usage, const uint8_t *data, uint32_t total_len) {
  size_t n_chunks = ((size_t)total_len + IV_G3D_CHUNK_MAX - 1U) / IV_G3D_CHUNK_MAX;
  size_t total_wire = n_chunks * (8U + 20U) + (size_t)total_len;
  if (ivo_g.unacked_ops.count >= (size_t)IVO_MAX_UNACKED_OPS ||
      n_chunks > (size_t)IVO_MAX_UNACKED_OPS - ivo_g.unacked_ops.count ||
      ivo_g.unacked_op_bytes >= (size_t)IVO_MAX_QUEUED_OP_BYTES ||
      total_wire > (size_t)IVO_MAX_QUEUED_OP_BYTES - ivo_g.unacked_op_bytes ||
      ivo_g.unacked_g3d_upload_bytes >= (size_t)IVO_MAX_QUEUED_G3D_UPLOAD_BYTES ||
      total_wire > (size_t)IVO_MAX_QUEUED_G3D_UPLOAD_BYTES - ivo_g.unacked_g3d_upload_bytes) {
    ivo_g.g3d_error = MB_GPU3D_ERR_FULL;
    return false;
  }
  ivo_blob *stack_chunks[32];
  ivo_blob **chunks = n_chunks <= 32U ? stack_chunks : (ivo_blob **)ivo_alloc_bookkeeping(n_chunks * sizeof(ivo_blob *));
  size_t built = 0U;
  for (uint32_t off = 0; off < total_len;) {
    uint32_t clen = total_len - off > IV_G3D_CHUNK_MAX ? (uint32_t)IV_G3D_CHUNK_MAX : (total_len - off);
    ivo_blob *cd = ivo_blob_new(data + off, clen);
    if (!cd) {
      for (size_t i = 0; i < built; ++i) ivo_blob_release(chunks[i]);
      if (chunks != stack_chunks) free(chunks);
      return false;
    }
    chunks[built++] = cd;
    off += clen;
  }
  uint32_t off = 0;
  bool ok = true;
  for (size_t i = 0; i < built; ++i) {
    ivo_blob *cd = chunks[i];
    uint32_t clen = (uint32_t)cd->len;
    iv_op op = {
        .kind = IV_OP_G3D_BUFFER,
        .u.g3d_buffer = {
            .id = id,
            .usage = usage,
            .total_length = total_len,
            .offset = off,
            .length = clen,
            .data = cd->data,
        },
    };
    if (ok && !g3d_queue(&op, cd)) ok = false;
    ivo_blob_release(cd);
    off += clen;
  }
  if (chunks != stack_chunks) free(chunks);
  return ok;
}

int ivo_gpu3d_caps(void) {
  return ivo_gpu3d_enabled() ? (int)ivo_g.g3d_runtime_caps : 0;
}

int ivo_gpu3d_last_error(void) { return takes_late_pipelines() ? ivo_g.g3d_error : MB_GPU3D_ERR_NONE; }

void ivo_gpu3d_refused(void) { ivo_g.g3d_error = MB_GPU3D_ERR_INVALID; }

int ivo_gpu3d_buffer_create(int wid, int id, int usage, const uint8_t *data, int len) {
  ivo_gpu3d_refused();
  if (!ivo_gpu3d_enabled() || id <= 0 || usage < 0 || usage > 3 || !data || len <= 0 || len > IV_G3D_BUFFER_MAX)
    return 0;
  if ((usage == 1 && (len % 2) != 0) || (usage == 2 && (len % 4) != 0)) return 0;
  uint32_t bid = (uint32_t)id;
  ivo_g3d_buffer *old = ivo_g3d_buffer_find(&ivo_g.g3d_buffers, bid);
  if (!old && ivo_g.g3d_buffers.count >= (size_t)IV_MAX_G3D_BUFFERS) return 0;
  size_t old_len = old ? (size_t)old->total_length : 0U;
  size_t used_other = ivo_g.g3d_live_buffer_bytes - old_len;
  if (used_other > (size_t)IV_GPU3D_LIVE_BYTES || (size_t)len > (size_t)IV_GPU3D_LIVE_BYTES - used_other)
    return 0;
  ivo_blob *shadow = NULL;
  if (len <= IV_G3D_SHADOW_MAX) {
    shadow = ivo_blob_new(data, (size_t)len);
    if (!shadow) return 0;
  }
  if (!g3d_enqueue_buffer_chunks(bid, (uint32_t)usage, data, (uint32_t)len)) {
    ivo_blob_release(shadow);
    return 0;
  }
  g3d_buf_set(&ivo_g.g3d_buffers, bid, (uint32_t)usage, (uint32_t)len, shadow);
  ivo_g.g3d_live_buffer_bytes = ivo_g.g3d_live_buffer_bytes - old_len + (size_t)len;
  ivo_u32_set_remove(&ivo_g.g3d_failed_buffers, bid);
  ivo_host.schedule_any(wid);
  return 1;
}

int ivo_gpu3d_buffer_update(int wid, int id, int offset, const uint8_t *data, int len) {
  ivo_gpu3d_refused();
  if (!ivo_gpu3d_enabled() || id <= 0 || offset < 0 || !data || len <= 0) return 0;
  uint32_t bid = (uint32_t)id;
  ivo_g3d_buffer *info = ivo_g3d_buffer_find(&ivo_g.g3d_buffers, bid);
  if (!info || !info->shadow) return 0;
  if ((size_t)offset > info->total_length || (size_t)len > info->total_length - (size_t)offset) return 0;
  size_t n_chunks = ((size_t)info->total_length + IV_G3D_CHUNK_MAX - 1U) / IV_G3D_CHUNK_MAX;
  size_t total_wire = n_chunks * (8U + 20U) + (size_t)info->total_length;
  if (ivo_g.unacked_ops.count >= (size_t)IVO_MAX_UNACKED_OPS ||
      n_chunks > (size_t)IVO_MAX_UNACKED_OPS - ivo_g.unacked_ops.count ||
      ivo_g.unacked_op_bytes >= (size_t)IVO_MAX_QUEUED_OP_BYTES ||
      total_wire > (size_t)IVO_MAX_QUEUED_OP_BYTES - ivo_g.unacked_op_bytes ||
      ivo_g.unacked_g3d_upload_bytes >= (size_t)IVO_MAX_QUEUED_G3D_UPLOAD_BYTES ||
      total_wire > (size_t)IVO_MAX_QUEUED_G3D_UPLOAD_BYTES - ivo_g.unacked_g3d_upload_bytes) {
    ivo_g.g3d_error = MB_GPU3D_ERR_FULL;
    return 0;
  }
  ivo_blob *next_shadow = ivo_blob_new(info->shadow->data, info->shadow->len);
  if (!next_shadow) return 0;
  memcpy(next_shadow->data + (size_t)offset, data, (size_t)len);
  if (!g3d_enqueue_buffer_chunks(bid, info->usage, next_shadow->data, info->total_length)) {
    ivo_blob_release(next_shadow);
    return 0;
  }
  ivo_blob_release(info->shadow);
  info->shadow = next_shadow;
  ivo_u32_set_remove(&ivo_g.g3d_failed_buffers, bid);
  ivo_host.schedule_any(wid);
  return 1;
}

void ivo_gpu3d_buffer_destroy(int wid, int id) {
  if (id <= 0) return;
  uint32_t bid = (uint32_t)id;
  ivo_u32_set_remove(&ivo_g.g3d_failed_buffers, bid);
  ivo_g3d_buffer *info = ivo_g3d_buffer_find(&ivo_g.g3d_buffers, bid);
  if (!info) return;
  ivo_g.g3d_live_buffer_bytes -= info->total_length;
  g3d_buf_remove(&ivo_g.g3d_buffers, bid);
  iv_op drop = {.kind = IV_OP_G3D_BUFFER_DROP, .u.g3d_buffer_drop = {.id = bid}};
  if (ivo_queue_op(&drop, NULL)) ivo_host.schedule_any(wid);
}

int ivo_gpu3d_sampler_create(int wid, int id, int wrap_s, int wrap_t, int mag_f, int min_f, int cmp_f) {
  ivo_gpu3d_refused();
  if (!ivo_gpu3d_enabled() || id <= 0 || wrap_s < 0 || wrap_s > 2 || wrap_t < 0 || wrap_t > 2 ||
      mag_f < 0 || mag_f > 5 || min_f < 0 || min_f > 5 || cmp_f < 0 || cmp_f > 8)
    return 0;
  uint32_t sid = (uint32_t)id;
  if (!ivo_u32_set_has(&ivo_g.g3d_samplers, sid) && ivo_g.g3d_samplers.count >= (size_t)IV_MAX_G3D_SAMPLERS)
    return 0;
  iv_op op = {
      .kind = IV_OP_G3D_SAMPLER,
      .u.g3d_sampler = {
          .id = sid,
          .wrap_s = (uint32_t)wrap_s,
          .wrap_t = (uint32_t)wrap_t,
          .mag_f = (uint32_t)mag_f,
          .min_f = (uint32_t)min_f,
          .cmp_f = (uint32_t)cmp_f,
      },
  };
  if (!g3d_queue(&op, NULL)) return 0;
  ivo_u32_set_add(&ivo_g.g3d_samplers, sid);
  ivo_u32_set_remove(&ivo_g.g3d_failed_samplers, sid);
  ivo_host.schedule_any(wid);
  return 1;
}

void ivo_gpu3d_sampler_destroy(int wid, int id) {
  if (id <= 0) return;
  uint32_t sid = (uint32_t)id;
  ivo_u32_set_remove(&ivo_g.g3d_failed_samplers, sid);
  if (!ivo_u32_set_has(&ivo_g.g3d_samplers, sid)) return;
  ivo_u32_set_remove(&ivo_g.g3d_samplers, sid);
  iv_op drop = {.kind = IV_OP_G3D_SAMPLER_DROP, .u.g3d_sampler_drop = {.id = sid}};
  if (ivo_queue_op(&drop, NULL)) ivo_host.schedule_any(wid);
}

int ivo_gpu3d_pipeline_create(int wid, int id, const uint8_t *desc, int desc_len) {
  ivo_gpu3d_refused();
  if (!ivo_gpu3d_enabled() || id <= 0 || !desc || desc_len <= 0 || desc_len > IV_G3D_PIPELINE_MAX) return 0;
  uint32_t pid = (uint32_t)id;
  if (!ivo_u64_map_get(&ivo_g.g3d_pipelines, pid, NULL) && ivo_g.g3d_pipelines.count >= (size_t)IV_MAX_G3D_PIPELINES)
    return 0;
  ivo_blob *blob = ivo_blob_new(desc, (size_t)desc_len);
  if (!blob) return 0;
  bool late = takes_late_pipelines();
  iv_op op = {
      .kind = late ? IV_OP_G3D_PIPELINE_LATE : IV_OP_G3D_PIPELINE,
      .u.g3d_pipeline = {.id = pid, .length = (uint32_t)desc_len, .data = blob->data},
  };
  if (!g3d_queue(&op, blob)) {
    ivo_blob_release(blob);
    return 0;
  }
  ivo_blob_release(blob);
  u64_map_set(&ivo_g.g3d_pipelines, pid, ivo_g.next_op_seq);
  if (late) ivo_u32_set_add(&ivo_g.g3d_late, pid);
  ivo_u32_set_remove(&ivo_g.g3d_failed_pipelines, pid);
  ivo_host.schedule_any(wid);
  owe_pipeline();
  return 1;
}

void ivo_gpu3d_pipeline_destroy(int wid, int id) {
  if (id <= 0) return;
  uint32_t pid = (uint32_t)id;
  ivo_u32_set_remove(&ivo_g.g3d_failed_pipelines, pid);
  if (!ivo_u64_map_get(&ivo_g.g3d_pipelines, pid, NULL)) return;
  u64_map_remove(&ivo_g.g3d_pipelines, pid);
  ivo_u32_set_remove(&ivo_g.g3d_late, pid);
  iv_op drop = {.kind = IV_OP_G3D_PIPELINE_DROP, .u.g3d_pipeline_drop = {.id = pid}};
  if (ivo_queue_op(&drop, NULL)) ivo_host.schedule_any(wid);
}

int ivo_gpu3d_pipeline_status(int id) {
  uint64_t def_seq = 0U;
  if (id <= 0 || !ivo_u64_map_get(&ivo_g.g3d_pipelines, (uint32_t)id, &def_seq)) return IVO_G3D_PIPELINE_FAILED;
  // (a reset asked for always comes, at once or by its timer, and ends the handle: the app is told of that alone)
  if (def_seq > ivo_g.acked_op_seq || def_seq <= ivo_g.g3d_ending_seq || ivo_u32_set_has(&ivo_g.g3d_late, (uint32_t)id))
    return IVO_G3D_PIPELINE_PENDING;
  return ivo_u32_set_has(&ivo_g.g3d_failed_pipelines, (uint32_t)id) ? IVO_G3D_PIPELINE_FAILED : IVO_G3D_PIPELINE_READY;
}

// `ctx`: a bool, set when the pass uses a pipeline that is still compiling.
static int guest_g3d_pass_scan_cb(void *ctx, int kind, int32_t id) {
  if (id <= 0) return 0;
  uint32_t uid = (uint32_t)id;
  if (kind == MB_GPU3D_SCAN_PIPELINE) {
    if (ivo_u32_set_has(&ivo_g.g3d_late, uid)) *(bool *)ctx = true;
    return ivo_u64_map_get(&ivo_g.g3d_pipelines, uid, NULL) && !ivo_u32_set_has(&ivo_g.g3d_failed_pipelines, uid);
  }
  if (kind == MB_GPU3D_SCAN_BUFFER) {
    return ivo_g3d_buffer_find(&ivo_g.g3d_buffers, uid) != NULL &&
           !ivo_u32_set_has(&ivo_g.g3d_failed_buffers, uid);
  }
  if (kind == MB_GPU3D_SCAN_SAMPLER) {
    return ivo_u32_set_has(&ivo_g.g3d_samplers, uid) && !ivo_u32_set_has(&ivo_g.g3d_failed_samplers, uid);
  }
  if (kind == MB_GPU3D_SCAN_TEXTURE) {
    return id > (int32_t)IV_LAYER_TEX_BASE && id <= 0xffffff;
  }
  return 0;
}

int ivo_gpu3d_pass_run(int wid, int target_layer_id, int phys_w, int phys_h, int flags,
                       const uint8_t *pass_bytes, int pass_len) {
  ivo_gpu3d_refused();
  if (!ivo_gpu3d_enabled() || target_layer_id <= 0 || target_layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) ||
      phys_w <= 0 || phys_w > IV_MAX_SIDE || phys_h <= 0 || phys_h > IV_MAX_SIDE ||
      !pass_bytes || pass_len <= 0 || pass_len > IV_G3D_PASS_MAX)
    return 0;
  if (!iv_gpu3d_target_flags_allowed((uint32_t)flags, ivo_g.g3d_runtime_caps)) return 0;
  if (layer_refuses_write(target_layer_id)) return 0;
  uint32_t lid = (uint32_t)target_layer_id;
  if (!ivo_u32_set_has(&ivo_g.layers_sent, lid) && ivo_g.layers_sent.count >= (size_t)IV_MAX_LAYERS) return 0;
  bool want_f16 = (flags & MB_GPU3D_TARGET_FLOAT16) != 0;
  bool has_depth = (flags & MB_GPU3D_TARGET_DEPTH) != 0;
  int samples = (flags & MB_GPU3D_TARGET_MSAA_4X) ? 4 : 1;
  bool mips = ((flags & MB_GPU3D_TARGET_MIPMAPS) != 0) && (phys_w > 1 || phys_h > 1);
  int exec_fmt = want_f16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM;
  int depth_fmt = has_depth ? MB_GPU3D_FMT_DEPTH32_FLOAT : MB_GPU3D_FMT_NONE;
  size_t bpp = want_f16 ? 8U : 4U;
  size_t est_target = (size_t)phys_w * (size_t)phys_h * bpp;
  if (mips) est_target += (est_target + 2U) / 3U;
  if (est_target > (size_t)ivo_g.live_bytes) return 0;
  uint64_t old_rt_u64 = 0;
  ivo_u64_map_get(&ivo_g.g3d_layer_rt_bytes, lid, &old_rt_u64);
  size_t old_rt = (size_t)old_rt_u64;
  uint64_t new_rt = mb_gpu3d_calc_rt_mem(phys_w, phys_h, exec_fmt, depth_fmt, samples, 1);
  size_t other_rt = ivo_g.g3d_live_rt_bytes >= old_rt ? (ivo_g.g3d_live_rt_bytes - old_rt) : 0U;
  if (other_rt > (size_t)IV_GPU3D_RT_LIVE_BYTES || new_rt > (uint64_t)((size_t)IV_GPU3D_RT_LIVE_BYTES - other_rt))
    return 0;
  int has_cc = 0;
  bool compiling = false;
  if (!mb_gpu3d_pass_scan(pass_bytes, (int64_t)pass_len, phys_w, phys_h,
                          depth_fmt, samples, (int32_t)(IV_LAYER_TEX_BASE + lid),
                          &has_cc, guest_g3d_pass_scan_cb, &compiling))
    return 0;
  if (compiling) {
    // (nothing else against it)
    ivo_g.g3d_error = MB_GPU3D_ERR_WAITS;
    return 0;
  }
  ivo_blob *blob = ivo_blob_new(pass_bytes, (size_t)pass_len);
  if (!blob) return 0;
  iv_op op = {
      .kind = IV_OP_G3D_PASS,
      .u.g3d_pass = {
          .layer = lid,
          .width = (uint32_t)phys_w,
          .height = (uint32_t)phys_h,
          .flags = (uint32_t)flags,
          .length = (uint32_t)pass_len,
          .data = blob->data,
      },
  };
  if (!g3d_queue(&op, blob)) {
    ivo_blob_release(blob);
    return 0;
  }
  ivo_blob_release(blob);
  ivo_g.g3d_live_rt_bytes = (ivo_g.g3d_live_rt_bytes >= old_rt ? (ivo_g.g3d_live_rt_bytes - old_rt) : 0U) + (size_t)new_rt;
  if (new_rt > 0U) u64_map_set(&ivo_g.g3d_layer_rt_bytes, lid, new_rt);
  else u64_map_remove(&ivo_g.g3d_layer_rt_bytes, lid);
  if (want_f16 || mips) ivo_u32_set_add(&ivo_g.g3d_layer_special_target, lid);
  else ivo_u32_set_remove(&ivo_g.g3d_layer_special_target, lid);
  if (has_cc) clear_layer_owed_reset(target_layer_id);
  ivo_u32_set_add(&ivo_g.layers_sent, lid);
  ivo_host.schedule_any(wid);
  return 1;
}

void ivo_gpu3d_reset(int wid) {
  if (!ivo_gpu3d_enabled()) return;
  g3d_buf_clear(&ivo_g.g3d_buffers);
  ivo_g.g3d_live_buffer_bytes = 0U;
  u64_map_clear(&ivo_g.g3d_layer_rt_bytes);
  u32_set_clear(&ivo_g.g3d_layer_special_target);
  ivo_g.g3d_live_rt_bytes = 0U;
  u32_set_clear(&ivo_g.g3d_samplers);
  u64_map_clear(&ivo_g.g3d_pipelines);
  u32_set_clear(&ivo_g.g3d_failed_buffers);
  u32_set_clear(&ivo_g.g3d_failed_samplers);
  u32_set_clear(&ivo_g.g3d_failed_pipelines);
  u32_set_clear(&ivo_g.g3d_late);
  iv_op op = {.kind = IV_OP_G3D_RESET};
  if (ivo_queue_op(&op, NULL)) {
    if (ivo_g.next_op_seq > ivo_g.g3d_reset_seq) ivo_g.g3d_reset_seq = ivo_g.next_op_seq;
    ivo_host.schedule_any(wid);
  }
}

// ---- Present handoffs ----

void ivo_fill(ivo_present_batch *batch) {
  batch->filled_count = 0U;
  batch->op_count = 0U;
  batch->ops_first_seq = 0U;
  if (!ivo_shader_enabled() || ivo_g.unacked_ops.count == 0U) return;
  unsigned compile_units = 0U;
  batch->ops_first_seq = ivo_g.unacked_ops.items[0].seq;
  for (size_t i = 0; i < ivo_g.unacked_ops.count; ++i) {
    if (batch->op_count >= (uint32_t)IV_MAX_OPS) break;
    const ivo_queued_op *item = &ivo_g.unacked_ops.items[i];
    unsigned units = (item->op.kind == IV_OP_PROGRAM) ? 1U :
                     (item->op.kind == IV_OP_G3D_PIPELINE) ? (unsigned)IV_G3D_PIPELINE_COMPILE_UNITS : 0U;
    if (units && compile_units + units > (unsigned)IV_MAX_COMPILE_PER_PACKET) break;
    compile_units += units;
    batch->ops[batch->op_count] = item->op;
    batch->blobs[batch->op_count] = ivo_blob_retain(item->source);
    ++batch->op_count;
  }
  batch->filled_count = batch->op_count;
}

int ivo_shrink(ivo_present_batch *batch, uint32_t frame_op_count, uint32_t frame_damage_count,
               uint32_t frame_instance_count) {
  if (frame_op_count == 0U) return IVO_SHRINK_NO_OPS;
  if (frame_op_count == 1U && ivo_g.unacked_ops.count > 0U) {
    ivo_queued_op *head = &ivo_g.unacked_ops.items[0];
    uint32_t hol_layer = 0;
    size_t head_scene_bytes = 168U + (size_t)frame_damage_count * 16U +
                              (size_t)frame_instance_count * IV_INSTANCE_FLOATS * 4U +
                              head->wire_bytes;
    if (head_scene_bytes > (size_t)IV_MAX_BYTES &&
        head->seq > ivo_g.sent_op_seq && is_layer_write_op(&head->op, &hol_layer, NULL)) {
      iv_op drop = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = hol_layer}};
      size_t dbytes = op_wire_size(&drop);
      uint64_t head_seq = head->seq;
      ivo_g.unacked_op_bytes = ivo_g.unacked_op_bytes - head->wire_bytes + dbytes;
      head->op = drop;
      ivo_blob_release(head->source);
      head->source = NULL;
      head->wire_bytes = dbytes;
      batch->ops[0] = drop;
      if (batch->filled_count > 0U) {
        ivo_blob_release(batch->blobs[0]);
        batch->blobs[0] = NULL;
      }
      ivo_blocked_layer *b = block_layer(hol_layer, false);
      if (b && head_seq > ivo_g.layer_event_seq) {
        b->owed_reset = true;
        double settle = b->until_ms + layer_refusal_grace_ms();
        b->settle_at_ms = settle;
        ivo_request_reset(settle);
      }
      return IVO_SHRINK_REPLACED;
    }
  }
  return IVO_SHRINK_HALVE;
}

void ivo_fill_end(ivo_present_batch *batch) {
  for (uint32_t i = 0; i < batch->filled_count; ++i) {
    ivo_blob_release(batch->blobs[i]);
    batch->blobs[i] = NULL;
  }
  batch->filled_count = 0U;
  batch->op_count = 0U;
  batch->ops_first_seq = 0U;
}

bool ivo_is_layer_write_op(const iv_op *op, uint32_t *target_layer_out) {
  return is_layer_write_op(op, target_layer_out, NULL);
}

size_t ivo_op_wire_size(const iv_op *op) { return op_wire_size(op); }

void ivo_mark_owed(int wid) {
  bool newly_owed = !ivo_i32_set_has(&ivo_g.owed_surfaces, wid);
  i32_set_add(&ivo_g.owed_surfaces, wid);
  if (newly_owed) {
    ivo_g.owed_idle_fires = 0U;
    ivo_g.owed_last_acked_seq = ivo_g.acked_op_seq;
    ivo_g.owed_timer_armed = false;
    ++ivo_g.owed_timer_gen;
  }
  arm_owed_timer();
}

bool ivo_can_replace_head(uint32_t frame_damage_count, uint32_t frame_instance_count) {
  if (ivo_g.unacked_ops.count == 0U) return false;
  const ivo_queued_op *head = &ivo_g.unacked_ops.items[0];
  uint32_t hol_layer = 0;
  size_t head_scene_bytes = 168U + (size_t)frame_damage_count * 16U +
                            (size_t)frame_instance_count * IV_INSTANCE_FLOATS * 4U +
                            head->wire_bytes;
  return head_scene_bytes > (size_t)IV_MAX_BYTES &&
         head->seq > ivo_g.sent_op_seq && is_layer_write_op(&head->op, &hol_layer, NULL);
}

bool ivo_settle_head_to_drop(uint64_t expected_stream_gen, uint64_t expected_head_seq,
                             bool *request_reset_out, double *settle_at_out) {
  if (request_reset_out) *request_reset_out = false;
  if (settle_at_out) *settle_at_out = 0.0;
  if (expected_stream_gen != ivo_g.stream_gen || ivo_g.unacked_ops.count == 0U) return false;
  ivo_queued_op *head = &ivo_g.unacked_ops.items[0];
  uint32_t hol_layer = 0;
  if (head->seq != expected_head_seq || head->seq <= ivo_g.sent_op_seq ||
      !is_layer_write_op(&head->op, &hol_layer, NULL))
    return false;
  iv_op drop = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = hol_layer}};
  size_t dbytes = op_wire_size(&drop);
  uint64_t head_seq = head->seq;
  ivo_g.unacked_op_bytes = ivo_g.unacked_op_bytes - head->wire_bytes + dbytes;
  head->op = drop;
  ivo_blob_release(head->source);
  head->source = NULL;
  head->wire_bytes = dbytes;
  ivo_g.head_stall_seq = 0U;
  ivo_g.head_stall_ticks = 0U;
  ivo_blocked_layer *b = block_layer(hol_layer, false);
  if (b && head_seq > ivo_g.layer_event_seq) {
    b->owed_reset = true;
    double settle = b->until_ms + layer_refusal_grace_ms();
    b->settle_at_ms = settle;
    if (request_reset_out) *request_reset_out = true;
    if (settle_at_out) *settle_at_out = settle;
  }
  return true;
}

void ivo_sent(ivo_present_batch *batch, uint32_t sent_ops, int wid) {
  ivo_fill_end(batch);
  if (sent_ops > 0U && ivo_g.unacked_ops.count >= (size_t)sent_ops) {
    uint64_t last_sent = ivo_g.unacked_ops.items[sent_ops - 1U].seq;
    if (last_sent > ivo_g.sent_op_seq) ivo_g.sent_op_seq = last_sent;
    ivo_g.epoch_ops_sent = true;
  }
  if ((size_t)sent_ops < ivo_g.unacked_ops.count || awaits_pipeline()) {
    ivo_mark_owed(wid);
  } else {
    i32_set_remove(&ivo_g.owed_surfaces, wid);
    // (no op is owed for these, only the next frame: not marked, which would have it drawn whole)
    if (awaits_late()) arm_owed_timer();
  }
}
