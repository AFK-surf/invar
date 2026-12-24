// Shared, renderer-agnostic C11 3D pass executor over `pion_gpu_host_api` v1.
// Holds zero global state so the standalone Metal host, the future remote device process,
// and the future Windows D3D11 renderer can all drive the exact same implementation.
//
// `packages/host` does not link `packages/gpu`: the function table is supplied at runtime
// via `mb_gpu3d_exec_init` (e.g. from the optional `host_gpu3d` bridge package).
//
// Remote device process contract (multi-guest isolation):
// - Create one independent `mb_gpu3d_exec` instance per guest connection (never share an
//   executor across guests).
// - Resource IDs (`id` for buffers, samplers, pipelines) are allocated by the guest.
// - `lookup_tex` MUST only resolve textures owned by that guest connection so one guest can
//   never sample or alias another guest's textures.
#pragma once

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- ABI mirror of `pion_gpu.h` / `pion_gpu_host.h` (v1) ----

#define MB_GPU3D_HOST_METAL 1u
#define MB_GPU3D_HOST_D3D11 2u
#define MB_GPU3D_HOST_GLES3 3u

#define MB_GPU3D_OK 0

#define MB_GPU3D_FMT_NONE (-1)
#define MB_GPU3D_FMT_RGBA8_UNORM 0
#define MB_GPU3D_FMT_RGBA8_UNORM_SRGB 1
#define MB_GPU3D_FMT_RG16_FLOAT 2
#define MB_GPU3D_FMT_RGBA16_FLOAT 3
#define MB_GPU3D_FMT_DEPTH24_STENCIL8 4
#define MB_GPU3D_FMT_DEPTH32_FLOAT 5
#define MB_GPU3D_FMT_RGBA32_FLOAT 6
#define MB_GPU3D_FMT_BGRA8_UNORM 7

#define MB_GPU3D_MAX_DRAWS 65536
#define MB_GPU3D_MAX_VERTEX_BUFFERS 8
#define MB_GPU3D_MAX_INSTANCES (1 << 24)
#define MB_GPU3D_MAX_BINDINGS 16
#define MB_GPU3D_MAX_BATCH_PIPELINES 256
#define MB_GPU3D_MAX_BATCH_BYTES (256u * 1024u * 1024u)

#ifndef MB_LAYER_DEPTH_TEX
#define MB_LAYER_DEPTH_TEX 16777216
#endif

#ifndef MB_GPU3D_TEX_BASE
#define MB_GPU3D_TEX_BASE 20971520
#endif

#define MB_GPU3D_TEX_MAX_ID 4194303

#if !defined(__cplusplus) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(MB_LAYER_DEPTH_TEX == 16777216, "MB_LAYER_DEPTH_TEX must equal 4 << 22");
_Static_assert(MB_GPU3D_TEX_BASE == 20971520, "MB_GPU3D_TEX_BASE must equal 5 << 22");
_Static_assert(MB_GPU3D_TEX_MAX_ID == (1 << 22) - 1, "MB_GPU3D_TEX_MAX_ID must equal (1 << 22) - 1");
#endif

// Capability bits mirrored in `packages/hostapi/src/invar_ext.pion`.
#define MB_GPU3D_CAP_SUPPORTED 1
#define MB_GPU3D_CAP_MSAA_4X 2
#define MB_GPU3D_CAP_FLOAT_TARGETS 4
#define MB_GPU3D_CAP_FLOAT_MSAA 8
#define MB_GPU3D_CAP_DEPTH_SAMPLE 16
#define MB_GPU3D_CAP_DEPTH_RESOLVE_4X 32
#define MB_GPU3D_CAP_BGRA8_TARGETS 64

// Target flags mirrored in `packages/hostapi/src/invar_ext.pion`.
#define MB_GPU3D_TARGET_FLOAT16 1
#define MB_GPU3D_TARGET_DEPTH 2
#define MB_GPU3D_TARGET_MSAA_4X 4
#define MB_GPU3D_TARGET_MIPMAPS 8

typedef struct mb_gpu3d_host_device {
  uint32_t struct_size;
  uint32_t backend;
  void *device;
  void *context;
} mb_gpu3d_host_device;

typedef struct mb_gpu3d_host_texture {
  uint32_t struct_size;
  void *texture;
  int w, h, fmt, levels;
} mb_gpu3d_host_texture;

typedef struct mb_gpu3d_host_caps {
  uint32_t struct_size;
  int max_texture_dim;
  int msaa_4x;
  int float_targets;
  int float_msaa;
  int depth_resolve_4x;
  int bgra8_targets;
} mb_gpu3d_host_caps;

typedef struct mb_gpu3d_host_api {
  uint32_t struct_size;
  uint32_t version;
  const char *(*backend_name)(void);
  void (*free_fn)(void *p);
  int64_t (*device_adopt)(const mb_gpu3d_host_device *host, char **err);
  int (*device_caps)(int64_t dev, mb_gpu3d_host_caps *out, char **err);
  void (*device_close)(int64_t dev);
  int64_t (*buffer_new)(int64_t dev, int usage, const void *data, int64_t len, char **err);
  int (*buffer_update)(int64_t dev, int64_t buf, int64_t offset, const void *data, int64_t len, char **err);
  void (*buffer_destroy)(int64_t dev, int64_t buf);
  int64_t (*texture_new)(int64_t dev, int w, int h, int fmt, int mipmaps, const void *data, int64_t len, char **err);
  int64_t (*texture_wrap)(int64_t dev, const mb_gpu3d_host_texture *tex, char **err);
  void (*texture_destroy)(int64_t dev, int64_t tex);
  int64_t (*sampler_new)(int64_t dev, int wrap_s, int wrap_t, int mag_f, int min_f, int cmp_f, char **err);
  void (*sampler_destroy)(int64_t dev, int64_t samp);
  int64_t (*rt_new_ex)(int64_t dev, int w, int h, int color_fmt, int depth_fmt, int samples, int mipmaps, char **err);
  int64_t (*rt_wrap)(int64_t dev, const mb_gpu3d_host_texture *color, int depth_fmt, int samples, char **err);
  int64_t (*rt_texture)(int64_t dev, int64_t rt, char **err);
  int64_t (*rt_depth_texture)(int64_t dev, int64_t rt, char **err);
  int (*rt_size)(int64_t dev, int64_t rt, int64_t *out);
  void (*rt_destroy)(int64_t dev, int64_t rt);
  int64_t (*pipeline_new)(int64_t dev, const void *desc, int64_t len, char **err);
  int (*pipelines_new)(int64_t dev, const void *descs, int64_t len, int64_t *out, int64_t cap, int32_t *failed_index,
                       char **err);
  void (*pipeline_destroy)(int64_t dev, int64_t pipe);
  int (*render_pass_host)(int64_t dev, int64_t rt, const void *pass, int64_t len, void *host_cmd, char **err);
} mb_gpu3d_host_api;

#if !defined(__cplusplus) && defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L
_Static_assert(offsetof(mb_gpu3d_host_device, struct_size) == 0 &&
                   offsetof(mb_gpu3d_host_device, backend) == 4 &&
                   offsetof(mb_gpu3d_host_device, device) == 8 &&
                   offsetof(mb_gpu3d_host_device, context) == 8 + sizeof(void *),
               "mb_gpu3d_host_device v1 field offsets must match pion_gpu_host.h");
_Static_assert(offsetof(mb_gpu3d_host_texture, struct_size) == 0 &&
                   offsetof(mb_gpu3d_host_texture, texture) == sizeof(void *) &&
                   offsetof(mb_gpu3d_host_texture, w) == 2 * sizeof(void *) &&
                   offsetof(mb_gpu3d_host_texture, h) == 2 * sizeof(void *) + 4 &&
                   offsetof(mb_gpu3d_host_texture, fmt) == 2 * sizeof(void *) + 8 &&
                   offsetof(mb_gpu3d_host_texture, levels) == 2 * sizeof(void *) + 12,
               "mb_gpu3d_host_texture v1 field offsets must match pion_gpu_host.h");
_Static_assert(offsetof(mb_gpu3d_host_caps, struct_size) == 0 &&
                   offsetof(mb_gpu3d_host_caps, max_texture_dim) == 4 &&
                   offsetof(mb_gpu3d_host_caps, msaa_4x) == 8 &&
                   offsetof(mb_gpu3d_host_caps, float_targets) == 12 &&
                   offsetof(mb_gpu3d_host_caps, float_msaa) == 16 &&
                   offsetof(mb_gpu3d_host_caps, depth_resolve_4x) == 20 &&
                   offsetof(mb_gpu3d_host_caps, bgra8_targets) == 24,
               "mb_gpu3d_host_caps v1 field offsets must match pion_gpu_host.h");
#endif

// Host texture lookup callback: given a framework texture id `tid` (> 0), fills `out` and
// returns 1 if the texture is live and sampleable, or 0 if unavailable.
typedef int (*mb_gpu3d_lookup_tex_fn)(void *ctx, int32_t tid, mb_gpu3d_host_texture *out);

// ---- Internal hash map (int32_t id -> int64_t gpu handle) ----

typedef struct {
  int32_t key;
  uint8_t state;  // 0 = empty, 1 = live, 2 = tombstone
  int64_t val;
} mb_gpu3d_id_slot;

typedef struct {
  mb_gpu3d_id_slot *slots;
  size_t cap;
  size_t count;
  size_t used;
} mb_gpu3d_id_map;

typedef struct {
  int32_t layer_id;
  void *native_tex;
  int w, h, fmt, levels;
  int depth_fmt;
  int samples;
  int64_t rt_handle;
  uint64_t mem_bytes;
} mb_gpu3d_rt_entry;

typedef struct {
  int32_t instance_count;
  int32_t n_vb;
  int64_t extra_vbs[MB_GPU3D_MAX_VERTEX_BUFFERS - 1];
} mb_gpu3d_draw_tail;

typedef struct mb_gpu3d_exec {
  const mb_gpu3d_host_api *api;
  int64_t dev;
  mb_gpu3d_host_caps caps;
  int caps_valid;
  uint32_t backend;
  int target_8bit_fmt;
  int32_t layer_tex_base;
  int32_t layer_depth_tex_base;

  mb_gpu3d_id_map buffers;
  mb_gpu3d_id_map samplers;
  mb_gpu3d_id_map pipelines;
  mb_gpu3d_id_map textures;

  // Wrapped render targets are cached per layer (owning MSAA/depth attachments); if a layer's
  // backing texture is replaced by another path, the stale wrapper is evicted on the next 3D
  // pass for that layer or on layer destruction. Input textures are NOT cached across passes.
  mb_gpu3d_rt_entry *rts;
  size_t rt_len;
  size_t rt_cap;
  uint64_t rt_mem_bytes;

  // Reusable scratch buffers for zero-allocation per-frame pass translation and transient input
  // texture wrappers (destroyed immediately after `render_pass_host` returns).
  uint8_t *pass_buf;
  size_t pass_cap;
  mb_gpu3d_draw_tail *tails_buf;
  size_t tails_cap;
  int64_t *tmp_texs;
  size_t tmp_tex_cap;
} mb_gpu3d_exec;

typedef struct mb_gpu3d_live_counts {
  int32_t buffers;
  int32_t samplers;
  int32_t pipelines;
  int32_t rts;
  int32_t texs;
} mb_gpu3d_live_counts;

// ---- Helpers ----

static inline uint32_t mb_gpu3d_hash_i32(int32_t k) {
  uint32_t x = (uint32_t)k;
  x ^= x >> 16;
  x *= 0x7feb352du;
  x ^= x >> 15;
  x *= 0x846ca68bu;
  x ^= x >> 16;
  return x;
}

static inline int mb_gpu3d_map_grow(mb_gpu3d_id_map *m, size_t new_cap) {
  mb_gpu3d_id_slot *ns = (mb_gpu3d_id_slot *)calloc(new_cap, sizeof(mb_gpu3d_id_slot));
  if (!ns) return 0;
  size_t mask = new_cap - 1u;
  for (size_t i = 0; i < m->cap; i++) {
    if (m->slots[i].state == 1) {
      size_t idx = (size_t)mb_gpu3d_hash_i32(m->slots[i].key) & mask;
      while (ns[idx].state == 1) idx = (idx + 1u) & mask;
      ns[idx] = m->slots[i];
    }
  }
  free(m->slots);
  m->slots = ns;
  m->cap = new_cap;
  m->used = m->count;
  return 1;
}

static inline int64_t mb_gpu3d_map_get(const mb_gpu3d_id_map *m, int32_t key) {
  if (!m->slots || m->count == 0 || key <= 0) return 0;
  size_t mask = m->cap - 1u;
  size_t idx = (size_t)mb_gpu3d_hash_i32(key) & mask;
  for (;;) {
    const mb_gpu3d_id_slot *s = &m->slots[idx];
    if (s->state == 0) return 0;
    if (s->state == 1 && s->key == key) return s->val;
    idx = (idx + 1u) & mask;
  }
}

static inline int mb_gpu3d_map_set(mb_gpu3d_id_map *m, int32_t key, int64_t val, int64_t *old_out) {
  if (old_out) *old_out = 0;
  if (key <= 0) return 0;
  if (!m->slots || (m->used + 1u) * 10u >= m->cap * 7u) {
    size_t nc = m->cap ? m->cap * 2u : 32u;
    if (m->count * 4u < m->cap && m->cap >= 32u) nc = m->cap;
    if (!mb_gpu3d_map_grow(m, nc)) return 0;
  }
  size_t mask = m->cap - 1u;
  size_t idx = (size_t)mb_gpu3d_hash_i32(key) & mask;
  size_t first_tomb = (size_t)-1;
  for (;;) {
    mb_gpu3d_id_slot *s = &m->slots[idx];
    if (s->state == 0) {
      size_t put = (first_tomb != (size_t)-1) ? first_tomb : idx;
      if (first_tomb == (size_t)-1) m->used++;
      m->slots[put].key = key;
      m->slots[put].val = val;
      m->slots[put].state = 1;
      m->count++;
      return 1;
    }
    if (s->state == 1 && s->key == key) {
      if (old_out) *old_out = s->val;
      s->val = val;
      return 1;
    }
    if (s->state == 2 && first_tomb == (size_t)-1) first_tomb = idx;
    idx = (idx + 1u) & mask;
  }
}

static inline int64_t mb_gpu3d_map_del(mb_gpu3d_id_map *m, int32_t key) {
  if (!m->slots || m->count == 0 || key <= 0) return 0;
  size_t mask = m->cap - 1u;
  size_t idx = (size_t)mb_gpu3d_hash_i32(key) & mask;
  for (;;) {
    mb_gpu3d_id_slot *s = &m->slots[idx];
    if (s->state == 0) return 0;
    if (s->state == 1 && s->key == key) {
      int64_t old = s->val;
      s->state = 2;
      s->val = 0;
      m->count--;
      return old;
    }
    idx = (idx + 1u) & mask;
  }
}

static inline void mb_gpu3d_map_free(mb_gpu3d_id_map *m) {
  free(m->slots);
  m->slots = NULL;
  m->cap = 0;
  m->count = 0;
  m->used = 0;
}

static inline uint64_t mb_gpu3d_calc_rt_mem(int w, int h, int fmt, int depth_fmt, int samples, int depth_resolve_4x) {
  if (w <= 0 || h <= 0) return 0;
  uint64_t px = (uint64_t)w * (uint64_t)h;
  uint64_t bpp = (fmt == MB_GPU3D_FMT_RGBA16_FLOAT) ? 8u : 4u;
  uint64_t bytes = 0;
  if (samples == 4) bytes += px * 4u * bpp;
  if (depth_fmt != MB_GPU3D_FMT_NONE) {
    bytes += px * (uint64_t)(samples > 0 ? samples : 1) * 4u;
    if (samples == 4 && depth_resolve_4x) bytes += px * 4u;
  }
  return bytes;
}

static inline int mb_gpu3d_read_i32(const uint8_t *p, size_t len, size_t *pos, int32_t *out) {
  if (*pos + 4u > len) return 0;
  uint32_t v = (uint32_t)p[*pos] | ((uint32_t)p[*pos + 1u] << 8) | ((uint32_t)p[*pos + 2u] << 16) |
               ((uint32_t)p[*pos + 3u] << 24);
  *pos += 4u;
  *out = (int32_t)v;
  return 1;
}

static inline int mb_gpu3d_read_f32(const uint8_t *p, size_t len, size_t *pos, float *out) {
  int32_t bits = 0;
  if (!mb_gpu3d_read_i32(p, len, pos, &bits)) return 0;
  float f = 0.0f;
  memcpy(&f, &bits, 4u);
  *out = f;
  return 1;
}

static inline int mb_gpu3d_skip_str(const uint8_t *p, size_t len, size_t *pos) {
  int32_t slen = 0;
  if (!mb_gpu3d_read_i32(p, len, pos, &slen)) return 0;
  if (slen < 0 || (size_t)slen > len - *pos) return 0;
  *pos += (size_t)slen;
  return 1;
}

static inline int mb_gpu3d_buf_ensure(mb_gpu3d_exec *ex, size_t need) {
  if (need <= ex->pass_cap) return 1;
  size_t nc = ex->pass_cap ? ex->pass_cap * 2u : 512u;
  while (nc < need) nc *= 2u;
  uint8_t *nb = (uint8_t *)realloc(ex->pass_buf, nc);
  if (!nb) return 0;
  ex->pass_buf = nb;
  ex->pass_cap = nc;
  return 1;
}

static inline int mb_gpu3d_put_i32(mb_gpu3d_exec *ex, size_t *wpos, int32_t v) {
  if (!mb_gpu3d_buf_ensure(ex, *wpos + 4u)) return 0;
  uint32_t u = (uint32_t)v;
  ex->pass_buf[*wpos + 0u] = (uint8_t)(u & 0xFFu);
  ex->pass_buf[*wpos + 1u] = (uint8_t)((u >> 8) & 0xFFu);
  ex->pass_buf[*wpos + 2u] = (uint8_t)((u >> 16) & 0xFFu);
  ex->pass_buf[*wpos + 3u] = (uint8_t)((u >> 24) & 0xFFu);
  *wpos += 4u;
  return 1;
}

static inline int mb_gpu3d_put_i64(mb_gpu3d_exec *ex, size_t *wpos, int64_t v) {
  if (!mb_gpu3d_buf_ensure(ex, *wpos + 8u)) return 0;
  uint64_t u = (uint64_t)v;
  for (int i = 0; i < 8; i++) ex->pass_buf[*wpos + (size_t)i] = (uint8_t)((u >> (i * 8)) & 0xFFu);
  *wpos += 8u;
  return 1;
}

static inline int mb_gpu3d_put_f32(mb_gpu3d_exec *ex, size_t *wpos, float f) {
  int32_t bits = 0;
  memcpy(&bits, &f, 4u);
  return mb_gpu3d_put_i32(ex, wpos, bits);
}

// ---- Public executor lifecycle ----

static inline int mb_gpu3d_api_valid(const mb_gpu3d_host_api *api) {
  if (!api) return 0;
  if (api->struct_size < (uint32_t)sizeof(mb_gpu3d_host_api)) return 0;
  if (api->version < 1u) return 0;
  if (!api->device_adopt || !api->device_caps || !api->device_close) return 0;
  if (!api->buffer_new || !api->buffer_update || !api->buffer_destroy) return 0;
  if (!api->texture_wrap || !api->texture_destroy) return 0;
  if (!api->sampler_new || !api->sampler_destroy) return 0;
  if (!api->rt_wrap || !api->rt_destroy) return 0;
  if (!api->pipeline_new || !api->pipeline_destroy) return 0;
  if (!api->render_pass_host) return 0;
  return 1;
}

static inline void mb_gpu3d_exec_reset(mb_gpu3d_exec *ex) {
  if (!ex) return;
  if (ex->api && ex->dev > 0) {
    // Closing the adopted device frees all bridge objects cleanly; drop our tables too.
    ex->api->device_close(ex->dev);
  }
  ex->dev = 0;
  ex->caps_valid = 0;
  memset(&ex->caps, 0, sizeof(ex->caps));

  mb_gpu3d_map_free(&ex->buffers);
  mb_gpu3d_map_free(&ex->samplers);
  mb_gpu3d_map_free(&ex->pipelines);
  mb_gpu3d_map_free(&ex->textures);

  free(ex->rts);
  ex->rts = NULL;
  ex->rt_len = 0;
  ex->rt_cap = 0;
  ex->rt_mem_bytes = 0;

  free(ex->pass_buf);
  ex->pass_buf = NULL;
  ex->pass_cap = 0;

  free(ex->tails_buf);
  ex->tails_buf = NULL;
  ex->tails_cap = 0;

  free(ex->tmp_texs);
  ex->tmp_texs = NULL;
  ex->tmp_tex_cap = 0;
}

static inline int mb_gpu3d_exec_init(mb_gpu3d_exec *ex, const mb_gpu3d_host_api *api, uint32_t backend,
                                     void *native_dev, void *native_ctx, int target_8bit_fmt, int32_t layer_tex_base) {
  if (!ex || !native_dev || !mb_gpu3d_api_valid(api)) return 0;
  mb_gpu3d_exec_reset(ex);
  ex->api = api;
  ex->backend = backend;
  ex->target_8bit_fmt = target_8bit_fmt;
  ex->layer_tex_base = layer_tex_base;
  ex->layer_depth_tex_base = (layer_tex_base >= 0 && layer_tex_base <= INT32_MAX - 4194304)
                                 ? (layer_tex_base + 4194304)
                                 : 0;

  mb_gpu3d_host_device hdev;
  memset(&hdev, 0, sizeof(hdev));
  hdev.struct_size = (uint32_t)sizeof(hdev);
  hdev.backend = backend;
  hdev.device = native_dev;
  hdev.context = native_ctx;

  char *err = NULL;
  int64_t dev = api->device_adopt(&hdev, &err);
  if (err && api->free_fn) api->free_fn(err);
  if (dev <= 0) {
    ex->api = NULL;
    return 0;
  }
  ex->dev = dev;

  mb_gpu3d_host_caps caps;
  memset(&caps, 0, sizeof(caps));
  caps.struct_size = (uint32_t)sizeof(caps);
  err = NULL;
  if (api->device_caps(dev, &caps, &err) == MB_GPU3D_OK) {
    ex->caps = caps;
    ex->caps_valid = 1;
  }
  if (err && api->free_fn) api->free_fn(err);
  return 1;
}

static inline int32_t mb_gpu3d_exec_caps_bits(const mb_gpu3d_exec *ex) {
  if (!ex || !ex->api || ex->dev <= 0 || !ex->caps_valid) return 0;
  int32_t bits = MB_GPU3D_CAP_SUPPORTED;
  if (ex->api->rt_depth_texture != NULL) {
    bits |= MB_GPU3D_CAP_DEPTH_SAMPLE;
    if (ex->caps.depth_resolve_4x) bits |= MB_GPU3D_CAP_DEPTH_RESOLVE_4X;
  }
  if (ex->caps.msaa_4x) bits |= MB_GPU3D_CAP_MSAA_4X;
  if (ex->caps.float_targets) bits |= MB_GPU3D_CAP_FLOAT_TARGETS;
  if (ex->caps.float_msaa) bits |= MB_GPU3D_CAP_FLOAT_MSAA;
  if (ex->caps.bgra8_targets) bits |= MB_GPU3D_CAP_BGRA8_TARGETS;
  return bits;
}

static inline uint64_t mb_gpu3d_exec_rt_mem_bytes(const mb_gpu3d_exec *ex) {
  return ex ? ex->rt_mem_bytes : 0;
}

static inline mb_gpu3d_live_counts mb_gpu3d_exec_live_counts(const mb_gpu3d_exec *ex) {
  mb_gpu3d_live_counts c;
  memset(&c, 0, sizeof(c));
  if (!ex) return c;
  c.buffers = (int32_t)ex->buffers.count;
  c.samplers = (int32_t)ex->samplers.count;
  c.pipelines = (int32_t)ex->pipelines.count;
  c.rts = (int32_t)ex->rt_len;
  c.texs = (int32_t)ex->textures.count;
  return c;
}

static inline int32_t mb_gpu3d_exec_backend_name(const mb_gpu3d_exec *ex, char *buf, int32_t cap) {
  if (!ex || !ex->api || ex->dev <= 0 || !ex->caps_valid || !ex->api->backend_name) return 0;
  if (!buf || cap <= 1) return 0;
  const char *name = ex->api->backend_name();
  if (!name || !name[0]) return 0;
  size_t n = strlen(name);
  if (n >= (size_t)cap) return 0;
  for (size_t i = 0; i < n; i++) {
    unsigned char ch = (unsigned char)name[i];
    if (ch >= 'A' && ch <= 'Z') ch = (unsigned char)(ch + ('a' - 'A'));
    buf[i] = (char)ch;
  }
  buf[n] = '\0';
  return (int32_t)n;
}

static inline int mb_gpu3d_tex_fmt_bpp(int fmt) {
  switch (fmt) {
    case MB_GPU3D_FMT_RGBA8_UNORM:
    case MB_GPU3D_FMT_RGBA8_UNORM_SRGB:
    case MB_GPU3D_FMT_RG16_FLOAT:
      return 4;
    case MB_GPU3D_FMT_RGBA16_FLOAT:
      return 8;
    case MB_GPU3D_FMT_RGBA32_FLOAT:
      return 16;
    default:
      return 0;
  }
}

static inline int mb_gpu3d_mip_count(int w, int h) {
  int levels = 1;
  int cw = w > 0 ? w : 1;
  int ch = h > 0 ? h : 1;
  while (cw > 1 || ch > 1) {
    if (cw > 1) cw /= 2;
    if (ch > 1) ch /= 2;
    levels++;
  }
  return levels;
}

static inline int mb_gpu3d_validate_texture_args(const mb_gpu3d_exec *ex, int32_t id, int w, int h, int fmt,
                                                 int mipmaps, const void *data, int64_t len) {
  if (!ex || !ex->api || ex->dev <= 0) return 0;
  if (id <= 0 || id > MB_GPU3D_TEX_MAX_ID) return 0;
  if (w <= 0 || h <= 0) return 0;
  if (mipmaps != 0 && mipmaps != 1) return 0;
  int bpp = mb_gpu3d_tex_fmt_bpp(fmt);
  if (bpp <= 0) return 0;
  if (fmt == MB_GPU3D_FMT_RGBA32_FLOAT && mipmaps != 0) return 0;
  if (!data || len <= 0) return 0;
  if (ex->caps_valid && ex->caps.max_texture_dim > 0 &&
      (w > ex->caps.max_texture_dim || h > ex->caps.max_texture_dim)) {
    return 0;
  }
  uint64_t uw = (uint64_t)w;
  uint64_t uh = (uint64_t)h;
  uint64_t ub = (uint64_t)bpp;
  if (uw > UINT64_MAX / uh || uw * uh > UINT64_MAX / ub) return 0;
  if (uw * uh * ub != (uint64_t)len) return 0;
  return 1;
}

static inline float mb_gpu3d_srgb_to_lin(float c) {
  if (c <= 0.04045f) return c / 12.92f;
  return powf((c + 0.055f) / 1.055f, 2.4f);
}

static inline float mb_gpu3d_lin_to_srgb(float c) {
  if (c <= 0.0f) return 0.0f;
  if (c >= 1.0f) return 1.0f;
  if (c <= 0.0031308f) return c * 12.92f;
  return 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

static inline uint8_t mb_gpu3d_u8_clamp(float v) {
  float s = v * 255.0f + 0.5f;
  if (s <= 0.0f) return 0;
  if (s >= 255.0f) return 255;
  return (uint8_t)s;
}

static inline float mb_gpu3d_f16_to_f32(uint16_t h) {
  uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
  uint32_t exp = (uint32_t)((h >> 10) & 0x1Fu);
  uint32_t mant = (uint32_t)(h & 0x03FFu);
  uint32_t bits = 0;
  if (exp == 0u) {
    if (mant == 0u) {
      bits = sign;
    } else {
      exp = 113u;
      while ((mant & 0x0400u) == 0u) {
        mant <<= 1;
        exp--;
      }
      mant &= 0x03FFu;
      bits = sign | (exp << 23) | (mant << 13);
    }
  } else if (exp == 31u) {
    bits = sign | 0x7F800000u | (mant << 13);
  } else {
    bits = sign | ((exp + 112u) << 23) | (mant << 13);
  }
  float f = 0.0f;
  memcpy(&f, &bits, 4u);
  return f;
}

static inline uint16_t mb_gpu3d_f32_to_f16(float f) {
  uint32_t bits = 0;
  memcpy(&bits, &f, 4u);
  uint32_t sign = (bits >> 16) & 0x8000u;
  int32_t exp = (int32_t)((bits >> 23) & 0xFFu) - 127 + 15;
  uint32_t mant = bits & 0x007FFFFFu;
  if (exp <= 0) {
    if (exp < -10) return (uint16_t)sign;
    uint32_t full = mant | 0x00800000u;
    uint32_t shift = (uint32_t)(14 - exp);
    uint32_t half_mant = full >> shift;
    uint32_t rem = full & ((1u << shift) - 1u);
    uint32_t halfway = 1u << (shift - 1u);
    if (rem > halfway || (rem == halfway && (half_mant & 1u))) half_mant++;
    return (uint16_t)(sign | half_mant);
  }
  if (exp >= 31) {
    if (exp == 143 && mant != 0u) return (uint16_t)(sign | 0x7E00u);
    return (uint16_t)(sign | 0x7C00u);
  }
  uint32_t half_bits = sign | ((uint32_t)exp << 10) | (mant >> 13);
  uint32_t rem = mant & 0x1FFFu;
  if (rem > 0x1000u || (rem == 0x1000u && (half_bits & 1u))) half_bits++;
  return (uint16_t)half_bits;
}

// CPU 2x2 clamped box-filter mipmap downsample shared across Metal/D3D11 adopted-device paths.
static inline int mb_gpu3d_downsample_mip(int fmt, const uint8_t *src, int sw, int sh,
                                          uint8_t *dst, int dw, int dh) {
  if (!src || !dst || sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return 0;
  int bpp = mb_gpu3d_tex_fmt_bpp(fmt);
  if (bpp <= 0 || fmt == MB_GPU3D_FMT_RGBA32_FLOAT) return 0;
  for (int dy = 0; dy < dh; dy++) {
    int sy0 = dy * 2;
    if (sy0 >= sh) sy0 = sh - 1;
    int sy1 = sy0 + 1 < sh ? sy0 + 1 : sy0;
    for (int dx = 0; dx < dw; dx++) {
      int sx0 = dx * 2;
      if (sx0 >= sw) sx0 = sw - 1;
      int sx1 = sx0 + 1 < sw ? sx0 + 1 : sx0;
      const uint8_t *p00 = src + ((size_t)sy0 * (size_t)sw + (size_t)sx0) * (size_t)bpp;
      const uint8_t *p10 = src + ((size_t)sy0 * (size_t)sw + (size_t)sx1) * (size_t)bpp;
      const uint8_t *p01 = src + ((size_t)sy1 * (size_t)sw + (size_t)sx0) * (size_t)bpp;
      const uint8_t *p11 = src + ((size_t)sy1 * (size_t)sw + (size_t)sx1) * (size_t)bpp;
      uint8_t *dp = dst + ((size_t)dy * (size_t)dw + (size_t)dx) * (size_t)bpp;
      if (fmt == MB_GPU3D_FMT_RGBA8_UNORM) {
        for (int c = 0; c < 4; c++) {
          float avg = ((float)p00[c] + (float)p10[c] + (float)p01[c] + (float)p11[c]) * (0.25f / 255.0f);
          dp[c] = mb_gpu3d_u8_clamp(avg);
        }
      } else if (fmt == MB_GPU3D_FMT_RGBA8_UNORM_SRGB) {
        for (int c = 0; c < 3; c++) {
          float avg = (mb_gpu3d_srgb_to_lin((float)p00[c] / 255.0f) +
                       mb_gpu3d_srgb_to_lin((float)p10[c] / 255.0f) +
                       mb_gpu3d_srgb_to_lin((float)p01[c] / 255.0f) +
                       mb_gpu3d_srgb_to_lin((float)p11[c] / 255.0f)) *
                      0.25f;
          dp[c] = mb_gpu3d_u8_clamp(mb_gpu3d_lin_to_srgb(avg));
        }
        float a_avg = ((float)p00[3] + (float)p10[3] + (float)p01[3] + (float)p11[3]) * (0.25f / 255.0f);
        dp[3] = mb_gpu3d_u8_clamp(a_avg);
      } else {
        int ch = (fmt == MB_GPU3D_FMT_RG16_FLOAT) ? 2 : 4;
        for (int c = 0; c < ch; c++) {
          uint16_t h00 = 0, h10 = 0, h01 = 0, h11 = 0;
          memcpy(&h00, p00 + c * 2, 2u);
          memcpy(&h10, p10 + c * 2, 2u);
          memcpy(&h01, p01 + c * 2, 2u);
          memcpy(&h11, p11 + c * 2, 2u);
          float avg = (mb_gpu3d_f16_to_f32(h00) + mb_gpu3d_f16_to_f32(h10) +
                       mb_gpu3d_f16_to_f32(h01) + mb_gpu3d_f16_to_f32(h11)) *
                      0.25f;
          uint16_t oh = mb_gpu3d_f32_to_f16(avg);
          memcpy(dp + c * 2, &oh, 2u);
        }
      }
    }
  }
  return 1;
}

// ---- Resource operations ----

static inline int mb_gpu3d_exec_buffer_create(mb_gpu3d_exec *ex, int32_t id, int usage, const void *data, int64_t len) {
  if (!ex || !ex->api || ex->dev <= 0 || id <= 0 || !data || len <= 0) return 0;
  char *err = NULL;
  int64_t h = ex->api->buffer_new(ex->dev, usage, data, len, &err);
  if (err && ex->api->free_fn) ex->api->free_fn(err);
  if (h <= 0) return 0;
  int64_t old = 0;
  if (!mb_gpu3d_map_set(&ex->buffers, id, h, &old)) {
    ex->api->buffer_destroy(ex->dev, h);
    return 0;
  }
  if (old > 0) ex->api->buffer_destroy(ex->dev, old);
  return 1;
}

static inline int mb_gpu3d_exec_buffer_update(mb_gpu3d_exec *ex, int32_t id, int64_t offset, const void *data,
                                              int64_t len) {
  if (!ex || !ex->api || ex->dev <= 0 || id <= 0 || offset < 0 || !data || len <= 0) return 0;
  int64_t h = mb_gpu3d_map_get(&ex->buffers, id);
  if (h <= 0) return 0;
  char *err = NULL;
  int rc = ex->api->buffer_update(ex->dev, h, offset, data, len, &err);
  if (err && ex->api->free_fn) ex->api->free_fn(err);
  return rc == MB_GPU3D_OK ? 1 : 0;
}

static inline void mb_gpu3d_exec_buffer_destroy(mb_gpu3d_exec *ex, int32_t id) {
  if (!ex || !ex->api || ex->dev <= 0 || id <= 0) return;
  int64_t h = mb_gpu3d_map_del(&ex->buffers, id);
  if (h > 0) ex->api->buffer_destroy(ex->dev, h);
}

static inline int mb_gpu3d_exec_texture_store(mb_gpu3d_exec *ex, int32_t id, int64_t h) {
  int64_t old = 0;
  if (!mb_gpu3d_map_set(&ex->textures, id, h, &old)) {
    ex->api->texture_destroy(ex->dev, h);
    return 0;
  }
  if (old > 0) ex->api->texture_destroy(ex->dev, old);
  return 1;
}

static inline int mb_gpu3d_exec_texture_create(mb_gpu3d_exec *ex, int32_t id, int w, int h, int fmt, int mipmaps,
                                               const void *data, int64_t len) {
  if (!mb_gpu3d_validate_texture_args(ex, id, w, h, fmt, mipmaps, data, len)) return 0;
  if (!ex->api->texture_new) return 0;
  char *err = NULL;
  int64_t th = ex->api->texture_new(ex->dev, w, h, fmt, mipmaps, data, len, &err);
  if (err && ex->api->free_fn) ex->api->free_fn(err);
  if (th <= 0) return 0;
  return mb_gpu3d_exec_texture_store(ex, id, th);
}

// Wraps an already-allocated host texture (used for adopted-device mipmapped uploads where
// `texture_new` rejects `mipmaps != 0`) and records the wrapped handle under `ex->textures`.
static inline int mb_gpu3d_exec_texture_wrap_owned(mb_gpu3d_exec *ex, int32_t id, const mb_gpu3d_host_texture *htex) {
  if (!ex || !ex->api || ex->dev <= 0 || id <= 0 || id > MB_GPU3D_TEX_MAX_ID || !htex || !htex->texture) return 0;
  if (mb_gpu3d_tex_fmt_bpp(htex->fmt) <= 0 || htex->w <= 0 || htex->h <= 0 || htex->levels <= 0) return 0;
  if (htex->fmt == MB_GPU3D_FMT_RGBA32_FLOAT && htex->levels != 1) return 0;
  char *err = NULL;
  int64_t th = ex->api->texture_wrap(ex->dev, htex, &err);
  if (err && ex->api->free_fn) ex->api->free_fn(err);
  if (th <= 0) return 0;
  return mb_gpu3d_exec_texture_store(ex, id, th);
}

static inline void mb_gpu3d_exec_texture_destroy(mb_gpu3d_exec *ex, int32_t id) {
  if (!ex || !ex->api || ex->dev <= 0 || id <= 0 || id > MB_GPU3D_TEX_MAX_ID) return;
  int64_t h = mb_gpu3d_map_del(&ex->textures, id);
  if (h > 0) ex->api->texture_destroy(ex->dev, h);
}

static inline int mb_gpu3d_exec_sampler_create(mb_gpu3d_exec *ex, int32_t id, int wrap_s, int wrap_t, int mag_f,
                                               int min_f, int cmp_f) {
  if (!ex || !ex->api || ex->dev <= 0 || id <= 0) return 0;
  char *err = NULL;
  int64_t h = ex->api->sampler_new(ex->dev, wrap_s, wrap_t, mag_f, min_f, cmp_f, &err);
  if (err && ex->api->free_fn) ex->api->free_fn(err);
  if (h <= 0) return 0;
  int64_t old = 0;
  if (!mb_gpu3d_map_set(&ex->samplers, id, h, &old)) {
    ex->api->sampler_destroy(ex->dev, h);
    return 0;
  }
  if (old > 0) ex->api->sampler_destroy(ex->dev, old);
  return 1;
}

static inline void mb_gpu3d_exec_sampler_destroy(mb_gpu3d_exec *ex, int32_t id) {
  if (!ex || !ex->api || ex->dev <= 0 || id <= 0) return;
  int64_t h = mb_gpu3d_map_del(&ex->samplers, id);
  if (h > 0) ex->api->sampler_destroy(ex->dev, h);
}

// Finds the byte offset of `color_format` and attribute count in a serialized `PipelineDesc` (`pion_gpu_host.h` §1).
// Returns 1 on success and writes into `*out_off` / `*out_n_attrs` (if non-NULL), or 0 if malformed.
static inline int mb_gpu3d_find_pipeline_color_fmt_and_attrs(const uint8_t *p, size_t len, size_t *out_off,
                                                             int32_t *out_n_attrs) {
  size_t pos = 0;
  // 5 strings: glsl_vertex, glsl_fragment, msl_source, msl_vertex_entry, msl_fragment_entry
  for (int i = 0; i < 5; i++) {
    if (!mb_gpu3d_skip_str(p, len, &pos)) return 0;
  }
  int32_t n_ub = 0;
  if (!mb_gpu3d_read_i32(p, len, &pos, &n_ub) || n_ub < 0 || n_ub > MB_GPU3D_MAX_BINDINGS) return 0;
  for (int32_t i = 0; i < n_ub; i++) {
    int32_t slot = 0;
    if (!mb_gpu3d_read_i32(p, len, &pos, &slot)) return 0;
    if (!mb_gpu3d_skip_str(p, len, &pos)) return 0;
  }
  int32_t n_tb = 0;
  if (!mb_gpu3d_read_i32(p, len, &pos, &n_tb) || n_tb < 0 || n_tb > MB_GPU3D_MAX_BINDINGS) return 0;
  for (int32_t i = 0; i < n_tb; i++) {
    int32_t ts = 0, ss = 0;
    if (!mb_gpu3d_read_i32(p, len, &pos, &ts) || !mb_gpu3d_read_i32(p, len, &pos, &ss)) return 0;
    if (!mb_gpu3d_skip_str(p, len, &pos)) return 0;
  }
  int32_t stride = 0, n_attrs = 0;
  if (!mb_gpu3d_read_i32(p, len, &pos, &stride) || !mb_gpu3d_read_i32(p, len, &pos, &n_attrs)) return 0;
  if (n_attrs < 0 || n_attrs > MB_GPU3D_MAX_BINDINGS) return 0;
  size_t attr_bytes = (size_t)n_attrs * 12u;
  if (attr_bytes > len - pos) return 0;
  pos += attr_bytes;
  if (pos + 4u > len) return 0;
  *out_off = pos;
  if (out_n_attrs) *out_n_attrs = n_attrs;
  return 1;
}

static inline int mb_gpu3d_find_pipeline_color_fmt_offset(const uint8_t *p, size_t len, size_t *out_off) {
  return mb_gpu3d_find_pipeline_color_fmt_and_attrs(p, len, out_off, NULL);
}

// Validates and strips an optional v0.5 WGSL tail (`wgsl_src`, `wgsl_vs`, `wgsl_fs`) appended
// after the v0.2 and v0.4 HLSL tails in a serialized `PipelineDesc`.
// Native `pion_gpu.c` strictly requires `r.pos == r.len` right after v0.4.
// Returns 1 and writes the stripped byte length (`<= len`) to `*out_len`, or 0 on malformed /
// truncated v0.2/v0.4/v0.5 tails or unexpected trailing bytes after v0.5.
static inline int mb_gpu3d_strip_pipeline_v05(const uint8_t *p, size_t len, size_t *out_len) {
  size_t cf_off = 0;
  int32_t n_attrs = 0;
  *out_len = len;
  if (!mb_gpu3d_find_pipeline_color_fmt_and_attrs(p, len, &cf_off, &n_attrs)) return 1;
  // v0.1 ends 64 bytes (16 i32s) after `color_format`.
  if (len - cf_off <= 64u) return 1;
  size_t pos = cf_off + 64u;
  // v0.2 extension: polygon_offset_enabled, factor, units, n_streams, streams, attr_stream_idx
  int32_t poly_on = 0, factor_bits = 0, units_bits = 0, n_streams = 0;
  if (!mb_gpu3d_read_i32(p, len, &pos, &poly_on) || !mb_gpu3d_read_i32(p, len, &pos, &factor_bits) ||
      !mb_gpu3d_read_i32(p, len, &pos, &units_bits) || !mb_gpu3d_read_i32(p, len, &pos, &n_streams)) {
    return 0;
  }
  if (poly_on != 0 && poly_on != 1) return 0;
  if (n_streams < 1 || n_streams > MB_GPU3D_MAX_VERTEX_BUFFERS) return 0;
  for (int32_t s = 0; s < n_streams; s++) {
    int32_t st_stride = 0, step_mode = 0;
    if (!mb_gpu3d_read_i32(p, len, &pos, &st_stride) || !mb_gpu3d_read_i32(p, len, &pos, &step_mode)) return 0;
    if (st_stride < 0 || (step_mode != 0 && step_mode != 1)) return 0;
  }
  for (int32_t a = 0; a < n_attrs; a++) {
    int32_t st_idx = 0;
    if (!mb_gpu3d_read_i32(p, len, &pos, &st_idx)) return 0;
    if (st_idx < 0 || st_idx >= n_streams) return 0;
  }
  if (pos == len) return 1;
  // v0.4 HLSL tail: hlsl_src, hlsl_vs, hlsl_fs
  for (int i = 0; i < 3; i++) {
    if (!mb_gpu3d_skip_str(p, len, &pos)) return 0;
  }
  size_t v04_end = pos;
  if (v04_end == len) return 1;
  // v0.5 WGSL tail: wgsl_src, wgsl_vs, wgsl_fs (must end cleanly at `len`).
  for (int i = 0; i < 3; i++) {
    if (!mb_gpu3d_skip_str(p, len, &pos)) return 0;
  }
  if (pos != len) return 0;
  *out_len = v04_end;
  return 1;
}

static inline int mb_gpu3d_exec_pipeline_create(mb_gpu3d_exec *ex, int32_t id, const void *desc, int64_t len) {
  if (!ex || !ex->api || ex->dev <= 0 || id <= 0 || !desc || len <= 0) return 0;
  const uint8_t *src = (const uint8_t *)desc;
  size_t pass_len = (size_t)len;
  if (!mb_gpu3d_strip_pipeline_v05(src, (size_t)len, &pass_len)) return 0;

  uint8_t *patched = NULL;
  const void *to_pass = desc;

  if (ex->target_8bit_fmt == MB_GPU3D_FMT_BGRA8_UNORM) {
    size_t off = 0;
    if (mb_gpu3d_find_pipeline_color_fmt_offset(src, pass_len, &off)) {
      size_t tmp_pos = off;
      int32_t fmt = -1;
      if (mb_gpu3d_read_i32(src, pass_len, &tmp_pos, &fmt) && fmt == MB_GPU3D_FMT_RGBA8_UNORM) {
        patched = (uint8_t *)malloc(pass_len);
        if (!patched) return 0;
        memcpy(patched, src, pass_len);
        uint32_t bgra = (uint32_t)MB_GPU3D_FMT_BGRA8_UNORM;
        patched[off + 0u] = (uint8_t)(bgra & 0xFFu);
        patched[off + 1u] = (uint8_t)((bgra >> 8) & 0xFFu);
        patched[off + 2u] = (uint8_t)((bgra >> 16) & 0xFFu);
        patched[off + 3u] = (uint8_t)((bgra >> 24) & 0xFFu);
        to_pass = patched;
      }
    }
  }

  char *err = NULL;
  int64_t h = ex->api->pipeline_new(ex->dev, to_pass, (int64_t)pass_len, &err);
  free(patched);
  if (err && ex->api->free_fn) ex->api->free_fn(err);
  if (h <= 0) return 0;
  int64_t old = 0;
  if (!mb_gpu3d_map_set(&ex->pipelines, id, h, &old)) {
    ex->api->pipeline_destroy(ex->dev, h);
    return 0;
  }
  if (old > 0) ex->api->pipeline_destroy(ex->dev, old);
  return 1;
}

static inline int mb_gpu3d_exec_pipelines_create_batch(mb_gpu3d_exec *ex, const int32_t *ids, int32_t count,
                                                       const void *descs_frame, int64_t frame_len) {
  if (!ex || !ex->api || ex->dev <= 0) return 0;
  if (count < 0 || count > MB_GPU3D_MAX_BATCH_PIPELINES) return 0;
  if (!descs_frame || frame_len < 4 || (uint64_t)frame_len > (uint64_t)MB_GPU3D_MAX_BATCH_BYTES) return 0;

  const uint8_t *in = (const uint8_t *)descs_frame;
  size_t flen = (size_t)frame_len;
  size_t pos = 0;
  int32_t frame_count = 0;
  if (!mb_gpu3d_read_i32(in, flen, &pos, &frame_count) || frame_count != count) return 0;
  if (count == 0) return pos == flen ? 1 : 0;
  if (!ids) return 0;

  for (int32_t i = 0; i < count; i++) {
    if (ids[i] <= 0) return 0;
    for (int32_t j = 0; j < i; j++) {
      if (ids[i] == ids[j]) return 0;
    }
  }

  size_t offs[MB_GPU3D_MAX_BATCH_PIPELINES];
  size_t dlens[MB_GPU3D_MAX_BATCH_PIPELINES];
  size_t stripped_dlens[MB_GPU3D_MAX_BATCH_PIPELINES];
  int any_stripped = 0;
  size_t new_flen = 4u;
  for (int32_t i = 0; i < count; i++) {
    int32_t dlen = 0;
    if (!mb_gpu3d_read_i32(in, flen, &pos, &dlen) || dlen <= 0 || (size_t)dlen > flen - pos) return 0;
    offs[i] = pos;
    dlens[i] = (size_t)dlen;
    pos += (size_t)dlen;
    size_t slen = dlens[i];
    if (!mb_gpu3d_strip_pipeline_v05(in + offs[i], dlens[i], &slen)) return 0;
    stripped_dlens[i] = slen;
    if (slen != dlens[i]) any_stripped = 1;
    new_flen += 4u + slen;
  }
  if (pos != flen) return 0;

  size_t use_offs[MB_GPU3D_MAX_BATCH_PIPELINES];
  size_t use_dlens[MB_GPU3D_MAX_BATCH_PIPELINES];
  uint8_t *patched = NULL;
  const void *to_pass = descs_frame;
  size_t pass_flen = flen;
  if (any_stripped) {
    patched = (uint8_t *)malloc(new_flen);
    if (!patched) return 0;
    uint32_t cnt_u = (uint32_t)count;
    patched[0] = (uint8_t)(cnt_u & 0xFFu);
    patched[1] = (uint8_t)((cnt_u >> 8) & 0xFFu);
    patched[2] = (uint8_t)((cnt_u >> 16) & 0xFFu);
    patched[3] = (uint8_t)((cnt_u >> 24) & 0xFFu);
    size_t wpos = 4u;
    for (int32_t i = 0; i < count; i++) {
      uint32_t sl_u = (uint32_t)stripped_dlens[i];
      patched[wpos + 0u] = (uint8_t)(sl_u & 0xFFu);
      patched[wpos + 1u] = (uint8_t)((sl_u >> 8) & 0xFFu);
      patched[wpos + 2u] = (uint8_t)((sl_u >> 16) & 0xFFu);
      patched[wpos + 3u] = (uint8_t)((sl_u >> 24) & 0xFFu);
      wpos += 4u;
      memcpy(patched + wpos, in + offs[i], stripped_dlens[i]);
      use_offs[i] = wpos;
      use_dlens[i] = stripped_dlens[i];
      if (ex->target_8bit_fmt == MB_GPU3D_FMT_BGRA8_UNORM) {
        size_t off = 0;
        if (mb_gpu3d_find_pipeline_color_fmt_offset(patched + wpos, stripped_dlens[i], &off)) {
          size_t tmp_pos = off;
          int32_t fmt = -1;
          if (mb_gpu3d_read_i32(patched + wpos, stripped_dlens[i], &tmp_pos, &fmt) &&
              fmt == MB_GPU3D_FMT_RGBA8_UNORM) {
            uint32_t bgra = (uint32_t)MB_GPU3D_FMT_BGRA8_UNORM;
            size_t abs_off = wpos + off;
            patched[abs_off + 0u] = (uint8_t)(bgra & 0xFFu);
            patched[abs_off + 1u] = (uint8_t)((bgra >> 8) & 0xFFu);
            patched[abs_off + 2u] = (uint8_t)((bgra >> 16) & 0xFFu);
            patched[abs_off + 3u] = (uint8_t)((bgra >> 24) & 0xFFu);
          }
        }
      }
      wpos += stripped_dlens[i];
    }
    to_pass = patched;
    pass_flen = new_flen;
  } else {
    for (int32_t i = 0; i < count; i++) {
      use_offs[i] = offs[i];
      use_dlens[i] = dlens[i];
    }
    if (ex->target_8bit_fmt == MB_GPU3D_FMT_BGRA8_UNORM) {
      for (int32_t i = 0; i < count; i++) {
        size_t off = 0;
        if (mb_gpu3d_find_pipeline_color_fmt_offset(in + offs[i], dlens[i], &off)) {
          size_t tmp_pos = off;
          int32_t fmt = -1;
          if (mb_gpu3d_read_i32(in + offs[i], dlens[i], &tmp_pos, &fmt) && fmt == MB_GPU3D_FMT_RGBA8_UNORM) {
            if (!patched) {
              patched = (uint8_t *)malloc(flen);
              if (!patched) return 0;
              memcpy(patched, in, flen);
            }
            uint32_t bgra = (uint32_t)MB_GPU3D_FMT_BGRA8_UNORM;
            size_t abs_off = offs[i] + off;
            patched[abs_off + 0u] = (uint8_t)(bgra & 0xFFu);
            patched[abs_off + 1u] = (uint8_t)((bgra >> 8) & 0xFFu);
            patched[abs_off + 2u] = (uint8_t)((bgra >> 16) & 0xFFu);
            patched[abs_off + 3u] = (uint8_t)((bgra >> 24) & 0xFFu);
          }
        }
      }
      if (patched) to_pass = patched;
    }
  }

  int64_t out_handles[MB_GPU3D_MAX_BATCH_PIPELINES];
  memset(out_handles, 0, (size_t)count * sizeof(out_handles[0]));

  if (ex->api->pipelines_new != NULL) {
    int32_t failed_idx = -1;
    char *err = NULL;
    int rc = ex->api->pipelines_new(ex->dev, to_pass, (int64_t)pass_flen, out_handles, (int64_t)count, &failed_idx,
                                    &err);
    free(patched);
    patched = NULL;
    if (err && ex->api->free_fn) ex->api->free_fn(err);
    if (rc != count) return 0;
    for (int32_t i = 0; i < count; i++) {
      if (out_handles[i] <= 0) {
        for (int32_t j = 0; j < count; j++) {
          if (out_handles[j] > 0) ex->api->pipeline_destroy(ex->dev, out_handles[j]);
        }
        return 0;
      }
    }
  } else {
    const uint8_t *base = (const uint8_t *)to_pass;
    for (int32_t i = 0; i < count; i++) {
      char *err = NULL;
      int64_t h = ex->api->pipeline_new(ex->dev, base + use_offs[i], (int64_t)use_dlens[i], &err);
      if (err && ex->api->free_fn) ex->api->free_fn(err);
      if (h <= 0) {
        for (int32_t j = 0; j < i; j++) ex->api->pipeline_destroy(ex->dev, out_handles[j]);
        free(patched);
        return 0;
      }
      out_handles[i] = h;
    }
    free(patched);
    patched = NULL;
  }

  // Reserve enough room in `ex->pipelines` up front so inserting all `count` handles cannot fail
  // mid-way (leaves existing entries untouched on OOM and destroys overwritten old handles only
  // after every new handle has been installed).
  if (!ex->pipelines.slots || (ex->pipelines.used + (size_t)count) * 10u >= ex->pipelines.cap * 7u) {
    size_t nc = ex->pipelines.cap ? ex->pipelines.cap : 32u;
    size_t need = ex->pipelines.count + (size_t)count;
    while (need * 10u >= nc * 7u) {
      if (nc > SIZE_MAX / 2u) {
        for (int32_t i = 0; i < count; i++) ex->api->pipeline_destroy(ex->dev, out_handles[i]);
        return 0;
      }
      nc *= 2u;
    }
    if (!mb_gpu3d_map_grow(&ex->pipelines, nc)) {
      for (int32_t i = 0; i < count; i++) ex->api->pipeline_destroy(ex->dev, out_handles[i]);
      return 0;
    }
  }

  int64_t old_handles[MB_GPU3D_MAX_BATCH_PIPELINES];
  for (int32_t i = 0; i < count; i++) {
    old_handles[i] = 0;
    (void)mb_gpu3d_map_set(&ex->pipelines, ids[i], out_handles[i], &old_handles[i]);
  }
  for (int32_t i = 0; i < count; i++) {
    if (old_handles[i] > 0) ex->api->pipeline_destroy(ex->dev, old_handles[i]);
  }
  return 1;
}

static inline void mb_gpu3d_exec_pipeline_destroy(mb_gpu3d_exec *ex, int32_t id) {
  if (!ex || !ex->api || ex->dev <= 0 || id <= 0) return;
  int64_t h = mb_gpu3d_map_del(&ex->pipelines, id);
  if (h > 0) ex->api->pipeline_destroy(ex->dev, h);
}

// Drops all cached render target wrappers associated with `layer_id`.
static inline void mb_gpu3d_exec_invalidate_layer(mb_gpu3d_exec *ex, int32_t layer_id) {
  if (!ex || layer_id <= 0) return;
  for (size_t i = 0; i < ex->rt_len;) {
    if (ex->rts[i].layer_id == layer_id) {
      if (ex->api && ex->dev > 0 && ex->rts[i].rt_handle > 0) {
        ex->api->rt_destroy(ex->dev, ex->rts[i].rt_handle);
      }
      if (ex->rt_mem_bytes >= ex->rts[i].mem_bytes) ex->rt_mem_bytes -= ex->rts[i].mem_bytes;
      else ex->rt_mem_bytes = 0;
      ex->rts[i] = ex->rts[ex->rt_len - 1u];
      ex->rt_len--;
    } else {
      i++;
    }
  }
}

static inline int mb_gpu3d_tmp_tex_push(mb_gpu3d_exec *ex, size_t *count, int64_t h) {
  if (*count == ex->tmp_tex_cap) {
    size_t nc = ex->tmp_tex_cap ? ex->tmp_tex_cap * 2u : 16u;
    int64_t *nt = (int64_t *)realloc(ex->tmp_texs, nc * sizeof(int64_t));
    if (!nt) return 0;
    ex->tmp_texs = nt;
    ex->tmp_tex_cap = nc;
  }
  ex->tmp_texs[(*count)++] = h;
  return 1;
}

static inline void mb_gpu3d_tmp_tex_destroy_all(mb_gpu3d_exec *ex, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (ex->tmp_texs[i] > 0) ex->api->texture_destroy(ex->dev, ex->tmp_texs[i]);
  }
}

static inline int64_t mb_gpu3d_exec_get_or_wrap_rt(mb_gpu3d_exec *ex, int32_t layer_id,
                                                   const mb_gpu3d_host_texture *target, int depth_fmt, int samples) {
  // Keep at most one wrapped RT per layer: evict any existing entry for `layer_id` whose
  // backing texture, dimensions, format, mip levels, depth format, or sample count differs.
  for (size_t i = 0; i < ex->rt_len;) {
    mb_gpu3d_rt_entry *e = &ex->rts[i];
    if (e->layer_id == layer_id) {
      int exact = (e->native_tex == target->texture && e->w == target->w && e->h == target->h &&
                   e->fmt == target->fmt && e->levels == target->levels && e->depth_fmt == depth_fmt &&
                   e->samples == samples);
      if (exact) {
        return e->rt_handle;
      }
      if (e->rt_handle > 0) ex->api->rt_destroy(ex->dev, e->rt_handle);
      if (ex->rt_mem_bytes >= e->mem_bytes) ex->rt_mem_bytes -= e->mem_bytes;
      else ex->rt_mem_bytes = 0;
      ex->rts[i] = ex->rts[ex->rt_len - 1u];
      ex->rt_len--;
      continue;
    }
    i++;
  }

  char *err = NULL;
  int64_t rt = ex->api->rt_wrap(ex->dev, target, depth_fmt, samples, &err);
  if (err && ex->api->free_fn) ex->api->free_fn(err);
  if (rt <= 0) return 0;

  if (ex->rt_len == ex->rt_cap) {
    size_t nc = ex->rt_cap ? ex->rt_cap * 2u : 16u;
    mb_gpu3d_rt_entry *nr = (mb_gpu3d_rt_entry *)realloc(ex->rts, nc * sizeof(mb_gpu3d_rt_entry));
    if (!nr) {
      ex->api->rt_destroy(ex->dev, rt);
      return 0;
    }
    ex->rts = nr;
    ex->rt_cap = nc;
  }
  uint64_t mem = mb_gpu3d_calc_rt_mem(target->w, target->h, target->fmt, depth_fmt, samples, ex->caps.depth_resolve_4x);
  mb_gpu3d_rt_entry *e = &ex->rts[ex->rt_len++];
  e->layer_id = layer_id;
  e->native_tex = target->texture;
  e->w = target->w;
  e->h = target->h;
  e->fmt = target->fmt;
  e->levels = target->levels;
  e->depth_fmt = depth_fmt;
  e->samples = samples;
  e->rt_handle = rt;
  e->mem_bytes = mem;
  ex->rt_mem_bytes += mem;
  return rt;
}

// Validates and translates an upper-layer pass blob (Pion resource IDs + framework texture IDs)
// into a `pion_gpu_render_pass_host` blob, then encodes it into `host_cmd`.
// When `target_is_new` is non-zero (freshly allocated target texture) and the pass omits
// `clear_color`, forces a transparent-black clear `(0, 0, 0, 0)` so uninitialized VRAM is never
// exposed. Input textures are wrapped transiently and destroyed immediately after
// `render_pass_host` returns so freed host textures are never retained.
// On any validation, lookup, or backend failure, encodes nothing into `host_cmd` and returns 0.
static inline int mb_gpu3d_exec_pass(mb_gpu3d_exec *ex, int32_t target_layer_id, const mb_gpu3d_host_texture *target,
                                     int target_is_new, int depth_fmt, int samples, const void *pass_bytes,
                                     int64_t pass_len, mb_gpu3d_lookup_tex_fn lookup_tex, void *lookup_ctx,
                                     void *host_cmd) {
  if (!ex || !ex->api || ex->dev <= 0 || target_layer_id <= 0 || !target || !target->texture || !pass_bytes ||
      pass_len <= 0 || ((host_cmd == NULL) != (ex->backend == MB_GPU3D_HOST_GLES3))) {
    return 0;
  }
  if (samples != 1 && samples != 4) return 0;
  if (samples == 4 && !ex->caps.msaa_4x) return 0;

  const uint8_t *in = (const uint8_t *)pass_bytes;
  size_t len = (size_t)pass_len;
  size_t rpos = 0;

  int32_t has_cc = 0, has_cd = 0;
  float cc[4] = {0, 0, 0, 0}, cd = 1.0f;
  int32_t vx = 0, vy = 0, vw = 0, vh = 0, n_draws = 0;

  if (!mb_gpu3d_read_i32(in, len, &rpos, &has_cc) || (has_cc != 0 && has_cc != 1)) return 0;
  for (int i = 0; i < 4; i++) {
    if (!mb_gpu3d_read_f32(in, len, &rpos, &cc[i]) || !isfinite(cc[i])) return 0;
  }
  if (!mb_gpu3d_read_i32(in, len, &rpos, &has_cd) || (has_cd != 0 && has_cd != 1)) return 0;
  if (!mb_gpu3d_read_f32(in, len, &rpos, &cd) || !isfinite(cd) || cd < 0.0f || cd > 1.0f) return 0;
  // Wrapped target internal attachments are not preserved across passes: enforce clears.
  if (samples == 4 && !has_cc) return 0;
  if (depth_fmt != MB_GPU3D_FMT_NONE && !has_cd) return 0;
  // Freshly allocated target textures must never expose uninitialized VRAM on load.
  if (target_is_new && !has_cc) {
    has_cc = 1;
    cc[0] = 0.0f;
    cc[1] = 0.0f;
    cc[2] = 0.0f;
    cc[3] = 0.0f;
  }
  if (!mb_gpu3d_read_i32(in, len, &rpos, &vx) || !mb_gpu3d_read_i32(in, len, &rpos, &vy) ||
      !mb_gpu3d_read_i32(in, len, &rpos, &vw) || !mb_gpu3d_read_i32(in, len, &rpos, &vh)) {
    return 0;
  }
  if (vx < 0 || vy < 0 || vw <= 0 || vh <= 0 || vx > target->w - vw || vy > target->h - vh) return 0;
  if (!mb_gpu3d_read_i32(in, len, &rpos, &n_draws) || n_draws < 0 || n_draws > MB_GPU3D_MAX_DRAWS) return 0;
  // Each draw record is at least 15 i32 fields (60 bytes: pipe, n_vb, >=1 vb, ib, u32, count,
  // first, inst, n_u, n_t, 5 scissor ints). Reject before sizing `tails_buf` so a tiny untrusted
  // payload cannot trigger a multi-megabyte allocation.
  if ((size_t)n_draws * 60u > len - rpos) return 0;

  if ((size_t)n_draws > ex->tails_cap) {
    size_t nc = ex->tails_cap ? ex->tails_cap * 2u : 16u;
    while (nc < (size_t)n_draws) nc *= 2u;
    mb_gpu3d_draw_tail *nt = (mb_gpu3d_draw_tail *)realloc(ex->tails_buf, nc * sizeof(mb_gpu3d_draw_tail));
    if (!nt) return 0;
    ex->tails_buf = nt;
    ex->tails_cap = nc;
  }

  size_t wpos = 0;
  size_t tmp_tex_n = 0;
  int ok = 0;
  int32_t target_tid = ex->layer_tex_base + target_layer_id;
  int64_t rt = 0;
  char *err = NULL;
  int rc = 0;
  if (!mb_gpu3d_put_i32(ex, &wpos, has_cc)) goto done;
  for (int i = 0; i < 4; i++) {
    if (!mb_gpu3d_put_f32(ex, &wpos, cc[i])) goto done;
  }
  if (!mb_gpu3d_put_i32(ex, &wpos, has_cd) || !mb_gpu3d_put_f32(ex, &wpos, cd)) goto done;
  if (!mb_gpu3d_put_i32(ex, &wpos, vx) || !mb_gpu3d_put_i32(ex, &wpos, vy) || !mb_gpu3d_put_i32(ex, &wpos, vw) ||
      !mb_gpu3d_put_i32(ex, &wpos, vh) || !mb_gpu3d_put_i32(ex, &wpos, n_draws)) {
    goto done;
  }

  for (int32_t d = 0; d < n_draws; d++) {
    int32_t pipe_id = 0, n_vb = 0;
    if (!mb_gpu3d_read_i32(in, len, &rpos, &pipe_id) || pipe_id <= 0) goto done;
    int64_t pipe_h = mb_gpu3d_map_get(&ex->pipelines, pipe_id);
    if (pipe_h <= 0) goto done;

    if (!mb_gpu3d_read_i32(in, len, &rpos, &n_vb) || n_vb < 1 || n_vb > MB_GPU3D_MAX_VERTEX_BUFFERS) goto done;
    int64_t vb0 = 0;
    mb_gpu3d_draw_tail *tail = &ex->tails_buf[d];
    tail->n_vb = n_vb;
    for (int32_t k = 0; k < n_vb; k++) {
      int32_t vb_id = 0;
      if (!mb_gpu3d_read_i32(in, len, &rpos, &vb_id) || vb_id <= 0) goto done;
      int64_t vh_buf = mb_gpu3d_map_get(&ex->buffers, vb_id);
      if (vh_buf <= 0) goto done;
      if (k == 0) vb0 = vh_buf;
      else tail->extra_vbs[k - 1] = vh_buf;
    }

    int32_t ib_id = 0, ib_u32 = 0, count = 0, first = 0, inst_count = 0;
    if (!mb_gpu3d_read_i32(in, len, &rpos, &ib_id) || !mb_gpu3d_read_i32(in, len, &rpos, &ib_u32) ||
        !mb_gpu3d_read_i32(in, len, &rpos, &count) || !mb_gpu3d_read_i32(in, len, &rpos, &first) ||
        !mb_gpu3d_read_i32(in, len, &rpos, &inst_count)) {
      goto done;
    }
    if ((ib_u32 != 0 && ib_u32 != 1) || count < 0 || first < 0 || inst_count < 0 || inst_count > MB_GPU3D_MAX_INSTANCES)
      goto done;
    int64_t ib_h = 0;
    if (ib_id != 0) {
      if (ib_id < 0) goto done;
      ib_h = mb_gpu3d_map_get(&ex->buffers, ib_id);
      if (ib_h <= 0) goto done;
    }
    tail->instance_count = inst_count;

    if (!mb_gpu3d_put_i64(ex, &wpos, pipe_h) || !mb_gpu3d_put_i64(ex, &wpos, vb0) ||
        !mb_gpu3d_put_i64(ex, &wpos, ib_h) || !mb_gpu3d_put_i32(ex, &wpos, ib_u32) ||
        !mb_gpu3d_put_i32(ex, &wpos, count) || !mb_gpu3d_put_i32(ex, &wpos, first)) {
      goto done;
    }

    int32_t n_u = 0;
    if (!mb_gpu3d_read_i32(in, len, &rpos, &n_u) || n_u < 0 || n_u > MB_GPU3D_MAX_BINDINGS) goto done;
    if (!mb_gpu3d_put_i32(ex, &wpos, n_u)) goto done;
    uint32_t u_seen = 0;
    for (int32_t u = 0; u < n_u; u++) {
      int32_t slot = 0, buf_id = 0;
      if (!mb_gpu3d_read_i32(in, len, &rpos, &slot) || !mb_gpu3d_read_i32(in, len, &rpos, &buf_id)) goto done;
      if (slot < 0 || slot >= MB_GPU3D_MAX_BINDINGS || (u_seen & (1u << slot)) || buf_id <= 0) goto done;
      u_seen |= (1u << slot);
      int64_t bh = mb_gpu3d_map_get(&ex->buffers, buf_id);
      if (bh <= 0) goto done;
      if (!mb_gpu3d_put_i32(ex, &wpos, slot) || !mb_gpu3d_put_i64(ex, &wpos, bh)) goto done;
    }

    int32_t n_t = 0;
    if (!mb_gpu3d_read_i32(in, len, &rpos, &n_t) || n_t < 0 || n_t > MB_GPU3D_MAX_BINDINGS) goto done;
    if (!mb_gpu3d_put_i32(ex, &wpos, n_t)) goto done;
    uint32_t t_seen = 0;
    for (int32_t t = 0; t < n_t; t++) {
      int32_t tslot = 0, sslot = 0, tid = 0, sid = 0;
      if (!mb_gpu3d_read_i32(in, len, &rpos, &tslot) || !mb_gpu3d_read_i32(in, len, &rpos, &sslot) ||
          !mb_gpu3d_read_i32(in, len, &rpos, &tid) || !mb_gpu3d_read_i32(in, len, &rpos, &sid)) {
        goto done;
      }
      if (tslot < 0 || tslot >= MB_GPU3D_MAX_BINDINGS || sslot < 0 || sslot >= MB_GPU3D_MAX_BINDINGS) goto done;
      if (t_seen & (1u << tslot)) goto done;
      t_seen |= (1u << tslot);
      if (tid <= 0 || tid == target_tid || sid <= 0) goto done;
      int64_t sh = mb_gpu3d_map_get(&ex->samplers, sid);
      if (sh <= 0) goto done;
      int64_t th = 0;
      if (tid >= MB_GPU3D_TEX_BASE) {
        if (tid == MB_GPU3D_TEX_BASE || tid >= MB_GPU3D_TEX_BASE + MB_GPU3D_TEX_MAX_ID + 1) goto done;
        int32_t tex_id = tid - MB_GPU3D_TEX_BASE;
        th = mb_gpu3d_map_get(&ex->textures, tex_id);
        if (th <= 0) goto done;
        // Owned by `ex->textures`: must NOT be pushed into `tmp_texs`.
      } else if (ex->layer_depth_tex_base > 0 && tid >= ex->layer_depth_tex_base) {
        if (!lookup_tex) goto done;
        if (tid == ex->layer_depth_tex_base) goto done;
        int32_t src_lid = tid - ex->layer_depth_tex_base;
        if (src_lid <= 0 || src_lid == target_layer_id) goto done;
        if (!ex->api->rt_depth_texture) goto done;
        if (src_lid > INT32_MAX - ex->layer_tex_base) goto done;
        mb_gpu3d_rt_entry *e = NULL;
        for (size_t ri = 0; ri < ex->rt_len; ri++) {
          if (ex->rts[ri].layer_id == src_lid) {
            e = &ex->rts[ri];
            break;
          }
        }
        if (!e || e->rt_handle <= 0 || e->depth_fmt == MB_GPU3D_FMT_NONE) goto done;
        if (e->samples == 4 && !ex->caps.depth_resolve_4x) goto done;
        void *exp_tex = e->native_tex;
        int exp_w = e->w, exp_h = e->h, exp_fmt = e->fmt, exp_levels = e->levels;
        int64_t src_rt = e->rt_handle;
        mb_gpu3d_host_texture src_color;
        memset(&src_color, 0, sizeof(src_color));
        src_color.struct_size = (uint32_t)sizeof(src_color);
        if (!lookup_tex(lookup_ctx, ex->layer_tex_base + src_lid, &src_color) || !src_color.texture ||
            src_color.texture != exp_tex || src_color.w != exp_w || src_color.h != exp_h ||
            src_color.fmt != exp_fmt || src_color.levels != exp_levels) {
          mb_gpu3d_exec_invalidate_layer(ex, src_lid);
          goto done;
        }
        if (src_color.texture == target->texture) goto done;
        char *derr = NULL;
        th = ex->api->rt_depth_texture(ex->dev, src_rt, &derr);
        if (derr && ex->api->free_fn) ex->api->free_fn(derr);
        if (th <= 0) goto done;
        // Borrowed from `rt`: must NOT be pushed into `tmp_texs` (lifecycle tied to `rt_destroy`).
      } else {
        if (!lookup_tex) goto done;
        mb_gpu3d_host_texture htex;
        memset(&htex, 0, sizeof(htex));
        htex.struct_size = (uint32_t)sizeof(htex);
        if (!lookup_tex(lookup_ctx, tid, &htex) || !htex.texture) goto done;
        if (htex.texture == target->texture) goto done;
        char *werr = NULL;
        th = ex->api->texture_wrap(ex->dev, &htex, &werr);
        if (werr && ex->api->free_fn) ex->api->free_fn(werr);
        if (th <= 0) goto done;
        if (!mb_gpu3d_tmp_tex_push(ex, &tmp_tex_n, th)) {
          ex->api->texture_destroy(ex->dev, th);
          goto done;
        }
      }
      if (!mb_gpu3d_put_i32(ex, &wpos, tslot) || !mb_gpu3d_put_i32(ex, &wpos, sslot) ||
          !mb_gpu3d_put_i64(ex, &wpos, th) || !mb_gpu3d_put_i64(ex, &wpos, sh)) {
        goto done;
      }
    }

    int32_t has_sc = 0, sx = 0, sy = 0, sw = 0, sh = 0;
    if (!mb_gpu3d_read_i32(in, len, &rpos, &has_sc) || !mb_gpu3d_read_i32(in, len, &rpos, &sx) ||
        !mb_gpu3d_read_i32(in, len, &rpos, &sy) || !mb_gpu3d_read_i32(in, len, &rpos, &sw) ||
        !mb_gpu3d_read_i32(in, len, &rpos, &sh)) {
      goto done;
    }
    if ((has_sc != 0 && has_sc != 1) || (has_sc && (sw < 0 || sh < 0))) goto done;
    if (!mb_gpu3d_put_i32(ex, &wpos, has_sc) || !mb_gpu3d_put_i32(ex, &wpos, sx) || !mb_gpu3d_put_i32(ex, &wpos, sy) ||
        !mb_gpu3d_put_i32(ex, &wpos, sw) || !mb_gpu3d_put_i32(ex, &wpos, sh)) {
      goto done;
    }
  }

  // Reject any trailing garbage in upper-layer pass bytes.
  if (rpos != len) goto done;

  // v0.2 trailing extension (only when n_draws > 0).
  for (int32_t d = 0; d < n_draws; d++) {
    const mb_gpu3d_draw_tail *tail = &ex->tails_buf[d];
    if (!mb_gpu3d_put_i32(ex, &wpos, tail->instance_count) || !mb_gpu3d_put_i32(ex, &wpos, tail->n_vb)) goto done;
    for (int32_t k = 0; k < tail->n_vb - 1; k++) {
      if (!mb_gpu3d_put_i64(ex, &wpos, tail->extra_vbs[k])) goto done;
    }
  }

  rt = mb_gpu3d_exec_get_or_wrap_rt(ex, target_layer_id, target, depth_fmt, samples);
  if (rt <= 0) goto done;

  err = NULL;
  rc = ex->api->render_pass_host(ex->dev, rt, ex->pass_buf, (int64_t)wpos, host_cmd, &err);
  if (err && ex->api->free_fn) ex->api->free_fn(err);
  if (rc == MB_GPU3D_OK) {
    ok = 1;
  } else {
    mb_gpu3d_exec_invalidate_layer(ex, target_layer_id);
  }

done:
  mb_gpu3d_tmp_tex_destroy_all(ex, tmp_tex_n);
  return ok;
}

// ---- Table snapshots, device-preserving clear, and pure pass scan ----

// Deep-copy snapshot of all per-ID resource tables owned by `mb_gpu3d_exec`
// (`buffers`, `samplers`, `pipelines`). Wrapped render target cache (`rts`) and
// transient scratch buffers (`pass_buf`, `tails_buf`, `tmp_texs`) are NOT part
// of the snapshot: render targets are lazily re-wrapped per layer and scratch
// buffers carry no cross-call state.
typedef struct mb_gpu3d_tables_snapshot {
  mb_gpu3d_id_map buffers;
  mb_gpu3d_id_map samplers;
  mb_gpu3d_id_map pipelines;
  mb_gpu3d_id_map textures;
} mb_gpu3d_tables_snapshot;

static inline int mb_gpu3d_map_clone(const mb_gpu3d_id_map *src, mb_gpu3d_id_map *dst) {
  dst->slots = NULL;
  dst->cap = 0;
  dst->count = 0;
  dst->used = 0;
  if (!src || !src->slots || src->cap == 0 || src->count == 0) return 1;
  mb_gpu3d_id_slot *ns = (mb_gpu3d_id_slot *)malloc(src->cap * sizeof(mb_gpu3d_id_slot));
  if (!ns) return 0;
  memcpy(ns, src->slots, src->cap * sizeof(mb_gpu3d_id_slot));
  dst->slots = ns;
  dst->cap = src->cap;
  dst->count = src->count;
  dst->used = src->used;
  return 1;
}

// Releases memory owned by `snap` without calling any host destroy hooks.
// Safe to call on a zeroed or already-restored snapshot.
static inline void mb_gpu3d_tables_snapshot_free(mb_gpu3d_tables_snapshot *snap) {
  if (!snap) return;
  mb_gpu3d_map_free(&snap->buffers);
  mb_gpu3d_map_free(&snap->samplers);
  mb_gpu3d_map_free(&snap->pipelines);
  mb_gpu3d_map_free(&snap->textures);
}

// Deep-copies `ex`'s per-ID tables (`buffers`, `samplers`, `pipelines`, `textures`) into
// `out`. `out` must be uninitialized or previously freed. On allocation
// failure, zeros `out`, leaves `ex` unchanged, and returns 0.
static inline int mb_gpu3d_exec_tables_save(const mb_gpu3d_exec *ex, mb_gpu3d_tables_snapshot *out) {
  if (!ex || !out) return 0;
  mb_gpu3d_tables_snapshot tmp;
  memset(&tmp, 0, sizeof(tmp));
  if (!mb_gpu3d_map_clone(&ex->buffers, &tmp.buffers) ||
      !mb_gpu3d_map_clone(&ex->samplers, &tmp.samplers) ||
      !mb_gpu3d_map_clone(&ex->pipelines, &tmp.pipelines) ||
      !mb_gpu3d_map_clone(&ex->textures, &tmp.textures)) {
    mb_gpu3d_tables_snapshot_free(&tmp);
    memset(out, 0, sizeof(*out));
    return 0;
  }
  *out = tmp;
  return 1;
}

// Restores `ex`'s per-ID tables from `snap` by moving ownership of the saved
// slot arrays into `ex` and zeroing `snap` (infallible, zero allocations).
// Does NOT call any `ex->api->*_destroy` hooks: callers own the lifetime of
// any backend handles that were created or replaced after `save`.
// Each snapshot may be restored at most once: `snap` is zeroed on restore, so
// restoring the same snapshot a second time clears `ex`'s tables.
static inline void mb_gpu3d_exec_tables_restore(mb_gpu3d_exec *ex, mb_gpu3d_tables_snapshot *snap) {
  if (!ex || !snap) return;
  mb_gpu3d_map_free(&ex->buffers);
  mb_gpu3d_map_free(&ex->samplers);
  mb_gpu3d_map_free(&ex->pipelines);
  mb_gpu3d_map_free(&ex->textures);
  ex->buffers = snap->buffers;
  ex->samplers = snap->samplers;
  ex->pipelines = snap->pipelines;
  ex->textures = snap->textures;
  memset(snap, 0, sizeof(*snap));
}

// Destroys every live buffer, sampler, pipeline, texture, and cached wrapped render
// target in `ex` via `ex->api->*_destroy` and clears the tables, WITHOUT
// closing `ex->dev`. Unlike `mb_gpu3d_exec_reset` (which calls `device_close`
// and frees scratch buffers), `ex` remains initialized and ready to create new
// resources immediately without re-calling `mb_gpu3d_exec_init`.
// Cached render targets (`rts`) are also destroyed so stale MSAA/depth
// attachments are never retained across a logical reset.
static inline void mb_gpu3d_exec_clear(mb_gpu3d_exec *ex) {
  if (!ex) return;
  if (ex->api && ex->dev > 0) {
    for (size_t i = 0; i < ex->buffers.cap; i++) {
      if (ex->buffers.slots[i].state == 1 && ex->buffers.slots[i].val > 0) {
        ex->api->buffer_destroy(ex->dev, ex->buffers.slots[i].val);
      }
    }
    for (size_t i = 0; i < ex->samplers.cap; i++) {
      if (ex->samplers.slots[i].state == 1 && ex->samplers.slots[i].val > 0) {
        ex->api->sampler_destroy(ex->dev, ex->samplers.slots[i].val);
      }
    }
    for (size_t i = 0; i < ex->pipelines.cap; i++) {
      if (ex->pipelines.slots[i].state == 1 && ex->pipelines.slots[i].val > 0) {
        ex->api->pipeline_destroy(ex->dev, ex->pipelines.slots[i].val);
      }
    }
    for (size_t i = 0; i < ex->textures.cap; i++) {
      if (ex->textures.slots[i].state == 1 && ex->textures.slots[i].val > 0) {
        ex->api->texture_destroy(ex->dev, ex->textures.slots[i].val);
      }
    }
    for (size_t i = 0; i < ex->rt_len; i++) {
      if (ex->rts[i].rt_handle > 0) {
        ex->api->rt_destroy(ex->dev, ex->rts[i].rt_handle);
      }
    }
  }
  mb_gpu3d_map_free(&ex->buffers);
  mb_gpu3d_map_free(&ex->samplers);
  mb_gpu3d_map_free(&ex->pipelines);
  mb_gpu3d_map_free(&ex->textures);
  ex->rt_len = 0;
  ex->rt_mem_bytes = 0;
}

enum {
  MB_GPU3D_SCAN_PIPELINE = 1,
  MB_GPU3D_SCAN_BUFFER = 2,
  MB_GPU3D_SCAN_SAMPLER = 3,
  MB_GPU3D_SCAN_TEXTURE = 4,
};

// Callback invoked by `mb_gpu3d_pass_scan` for each referenced resource ID.
// Return non-zero to continue scanning, or 0 to abort (e.g. missing resource).
typedef int (*mb_gpu3d_pass_scan_cb)(void *ctx, int kind, int32_t id);

// Pure structural validator and resource-ID scanner for upper-layer pass bytes.
// Performs zero GPU calls and zero heap allocations. Enforces the same wire
// bounds, float finiteness, clear requirements, viewport/scissor bounds,
// non-duplicate binding slots, `tid != target_tid`, and exact length checks as
// `mb_gpu3d_exec_pass` (device capability checks such as `caps.msaa_4x` and
// host texture pointer aliasing remain the executor's responsibility).
// On success, writes the pass's raw `has_cc` flag (0 or 1) to `*out_has_cc`
// when non-NULL and returns 1. On any validation failure or callback returning
// 0, leaves `*out_has_cc` untouched and returns 0.
static inline int mb_gpu3d_pass_scan(const void *pass_bytes, int64_t pass_len,
                                     int target_w, int target_h,
                                     int depth_fmt, int samples, int32_t target_tid,
                                     int *out_has_cc,
                                     mb_gpu3d_pass_scan_cb cb, void *cb_ctx) {
  if (!pass_bytes || pass_len <= 0) return 0;
  if (samples != 1 && samples != 4) return 0;
  if (target_w <= 0 || target_h <= 0) return 0;

  const uint8_t *in = (const uint8_t *)pass_bytes;
  size_t len = (size_t)pass_len;
  size_t rpos = 0;

  int32_t has_cc = 0, has_cd = 0;
  float cc[4] = {0, 0, 0, 0}, cd = 1.0f;
  int32_t vx = 0, vy = 0, vw = 0, vh = 0, n_draws = 0;

  if (!mb_gpu3d_read_i32(in, len, &rpos, &has_cc) || (has_cc != 0 && has_cc != 1)) return 0;
  for (int i = 0; i < 4; i++) {
    if (!mb_gpu3d_read_f32(in, len, &rpos, &cc[i]) || !isfinite(cc[i])) return 0;
  }
  if (!mb_gpu3d_read_i32(in, len, &rpos, &has_cd) || (has_cd != 0 && has_cd != 1)) return 0;
  if (!mb_gpu3d_read_f32(in, len, &rpos, &cd) || !isfinite(cd) || cd < 0.0f || cd > 1.0f) return 0;
  if (samples == 4 && !has_cc) return 0;
  if (depth_fmt != MB_GPU3D_FMT_NONE && !has_cd) return 0;

  if (!mb_gpu3d_read_i32(in, len, &rpos, &vx) || !mb_gpu3d_read_i32(in, len, &rpos, &vy) ||
      !mb_gpu3d_read_i32(in, len, &rpos, &vw) || !mb_gpu3d_read_i32(in, len, &rpos, &vh)) {
    return 0;
  }
  if (vx < 0 || vy < 0 || vw <= 0 || vh <= 0 || vx > target_w - vw || vy > target_h - vh) return 0;
  if (!mb_gpu3d_read_i32(in, len, &rpos, &n_draws) || n_draws < 0 || n_draws > MB_GPU3D_MAX_DRAWS) return 0;
  if ((size_t)n_draws * 60u > len - rpos) return 0;

  for (int32_t d = 0; d < n_draws; d++) {
    int32_t pipe_id = 0, n_vb = 0;
    if (!mb_gpu3d_read_i32(in, len, &rpos, &pipe_id) || pipe_id <= 0) return 0;
    if (cb && !cb(cb_ctx, MB_GPU3D_SCAN_PIPELINE, pipe_id)) return 0;

    if (!mb_gpu3d_read_i32(in, len, &rpos, &n_vb) || n_vb < 1 || n_vb > MB_GPU3D_MAX_VERTEX_BUFFERS) return 0;
    for (int32_t k = 0; k < n_vb; k++) {
      int32_t vb_id = 0;
      if (!mb_gpu3d_read_i32(in, len, &rpos, &vb_id) || vb_id <= 0) return 0;
      if (cb && !cb(cb_ctx, MB_GPU3D_SCAN_BUFFER, vb_id)) return 0;
    }

    int32_t ib_id = 0, ib_u32 = 0, count = 0, first = 0, inst_count = 0;
    if (!mb_gpu3d_read_i32(in, len, &rpos, &ib_id) || !mb_gpu3d_read_i32(in, len, &rpos, &ib_u32) ||
        !mb_gpu3d_read_i32(in, len, &rpos, &count) || !mb_gpu3d_read_i32(in, len, &rpos, &first) ||
        !mb_gpu3d_read_i32(in, len, &rpos, &inst_count)) {
      return 0;
    }
    if ((ib_u32 != 0 && ib_u32 != 1) || count < 0 || first < 0 || inst_count < 0 || inst_count > MB_GPU3D_MAX_INSTANCES)
      return 0;
    if (ib_id != 0) {
      if (ib_id < 0) return 0;
      if (cb && !cb(cb_ctx, MB_GPU3D_SCAN_BUFFER, ib_id)) return 0;
    }

    int32_t n_u = 0;
    if (!mb_gpu3d_read_i32(in, len, &rpos, &n_u) || n_u < 0 || n_u > MB_GPU3D_MAX_BINDINGS) return 0;
    uint32_t u_seen = 0;
    for (int32_t u = 0; u < n_u; u++) {
      int32_t slot = 0, buf_id = 0;
      if (!mb_gpu3d_read_i32(in, len, &rpos, &slot) || !mb_gpu3d_read_i32(in, len, &rpos, &buf_id)) return 0;
      if (slot < 0 || slot >= MB_GPU3D_MAX_BINDINGS || (u_seen & (1u << slot)) || buf_id <= 0) return 0;
      u_seen |= (1u << slot);
      if (cb && !cb(cb_ctx, MB_GPU3D_SCAN_BUFFER, buf_id)) return 0;
    }

    int32_t n_t = 0;
    if (!mb_gpu3d_read_i32(in, len, &rpos, &n_t) || n_t < 0 || n_t > MB_GPU3D_MAX_BINDINGS) return 0;
    uint32_t t_seen = 0;
    for (int32_t t = 0; t < n_t; t++) {
      int32_t tslot = 0, sslot = 0, tid = 0, sid = 0;
      if (!mb_gpu3d_read_i32(in, len, &rpos, &tslot) || !mb_gpu3d_read_i32(in, len, &rpos, &sslot) ||
          !mb_gpu3d_read_i32(in, len, &rpos, &tid) || !mb_gpu3d_read_i32(in, len, &rpos, &sid)) {
        return 0;
      }
      if (tslot < 0 || tslot >= MB_GPU3D_MAX_BINDINGS || sslot < 0 || sslot >= MB_GPU3D_MAX_BINDINGS) return 0;
      if (t_seen & (1u << tslot)) return 0;
      t_seen |= (1u << tslot);
      if (tid <= 0 || tid == target_tid ||
          tid == MB_GPU3D_TEX_BASE || tid >= MB_GPU3D_TEX_BASE + MB_GPU3D_TEX_MAX_ID + 1 ||
          (target_tid > 0 && target_tid <= INT32_MAX - 4194304 && tid == target_tid + 4194304) ||
          sid <= 0) {
        return 0;
      }
      if (cb && !cb(cb_ctx, MB_GPU3D_SCAN_SAMPLER, sid)) return 0;
      if (cb && !cb(cb_ctx, MB_GPU3D_SCAN_TEXTURE, tid)) return 0;
    }

    int32_t has_sc = 0, sx = 0, sy = 0, sw = 0, sh = 0;
    if (!mb_gpu3d_read_i32(in, len, &rpos, &has_sc) || !mb_gpu3d_read_i32(in, len, &rpos, &sx) ||
        !mb_gpu3d_read_i32(in, len, &rpos, &sy) || !mb_gpu3d_read_i32(in, len, &rpos, &sw) ||
        !mb_gpu3d_read_i32(in, len, &rpos, &sh)) {
      return 0;
    }
    if ((has_sc != 0 && has_sc != 1) || (has_sc && (sw < 0 || sh < 0))) return 0;
  }

  if (rpos != len) return 0;
  if (out_has_cc) *out_has_cc = (int)has_cc;
  return 1;
}

#ifdef __cplusplus
}
#endif
