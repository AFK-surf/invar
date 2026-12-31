#include "iv_wire.h"
#include "../native/inst_tid.h"

#include <float.h>
#include <string.h>

_Static_assert(sizeof(float) == 4 && FLT_RADIX == 2 && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128,
               "wire v1 needs binary32");

// Little-endian header, damage rects, update descriptors, instances, (v2: ops), then pixel runs.
// Every offset must equal the next canonical position. There are no gaps or aliases.
enum {
  HEADER_V1 = IV_WIRE_V1_HEADER_BYTES,
  HEADER_V2 = IV_WIRE_V2_HEADER_BYTES,
  RECT = 16,
  UPDATE = 32,
  OP_HEADER = 8,
  BOTH = IV_FULL_FRAME | IV_FULL_RESOURCES
};

_Static_assert(HEADER_V1 == 152 && HEADER_V2 == 168, "wire header sizes must match v1/v2 layout");

_Static_assert(HEADER_V2 + RECT * IV_MAX_DAMAGE + UPDATE * IV_MAX_UPDATES +
                   4ULL * IV_MAX_INSTANCES * IV_INSTANCE_FLOATS <= IV_MAX_BYTES,
               "fixed sections must fit before counting ops and pixel bytes");

static uint32_t get32(const uint8_t *p) {
  return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void put32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static uint64_t get64(const uint8_t *p) {
  return get32(p) | (uint64_t)get32(p + 4) << 32;
}

static void put64(uint8_t *p, uint64_t v) {
  put32(p, (uint32_t)v);
  put32(p + 4, (uint32_t)(v >> 32));
}

static float getf(const uint8_t *p) {
  uint32_t u = get32(p);
  float f;
  memcpy(&f, &u, 4);
  return f;
}

static void putf(uint8_t *p, float f) {
  uint32_t u;
  memcpy(&u, &f, 4);
  put32(p, u);
}

static iv_rect get_rect(const uint8_t *p) {
  return (iv_rect){get32(p), get32(p + 4), get32(p + 8), get32(p + 12)};
}

static void put_rect(uint8_t *p, iv_rect r) {
  put32(p, r.x);
  put32(p + 4, r.y);
  put32(p + 8, r.width);
  put32(p + 12, r.height);
}

static int fits(iv_rect r, uint32_t w, uint32_t h) {
  return r.width && r.width <= w && r.x <= w - r.width &&
         r.height && r.height <= h && r.y <= h - r.height;
}

static int bounded(float v) {
  uint32_t u;
  memcpy(&u, &v, 4);
  return (u & 0x7fffffffU) <= 0x4b800000U;  // finite, at most 2^24 in magnitude
}

// A layer render's logical size (pixels over scale) stays within the 2^24
// bound every other wire coordinate carries. Call with a positive scale.
static int layer_logical_ok(uint32_t w, uint32_t h, float scale) {
  return (double)w / (double)scale <= 16777216.0 && (double)h / (double)scale <= 16777216.0;
}

static int valid_instances(const float *native, const uint8_t *wire, uint32_t count) {
  uint32_t lens_end = 0;
  unsigned depth = 0;
  for (uint32_t i = 0; i < count; ++i) {
    size_t start = (size_t)i * IV_INSTANCE_FLOATS;
    int child = i < lens_end;
    float kind = 0;
    for (unsigned j = 0; j < IV_INSTANCE_FLOATS; ++j) {
      float v = native ? native[start + j] : getf(wire + 4 * (start + j));
      // packages/ui/src/scene.pion uses +/-1e9 for the unbounded square clip.
      if (!bounded(v) && !(j >= 16 && j < 20 && (v == 1e9f || v == -1e9f))) return 0;
      if (j == 5) {
        if (v < 0 || v > 18 || v != (float)(int)v || v == 13) return 0;
        kind = v;
        // Metal and GLES consume lens children in a flat pass. Reject the records
        // they skip so no child can change the enclosing pass's blur stack.
        if (child && (kind == 5 || kind == 6 || kind == 8 || kind == 9 ||
                      kind == 12 || kind == 14 || kind == 15)) return 0;
        if (kind == 14 && ++depth > 4) return 0;  // MB_BLUR_LAYERS
        if (kind == 15) {
          if (!depth) return 0;
          --depth;
        }
      }
      if (j == 12 && kind == 8) {
        if (v < 0 || v > (float)(count - i - 1) || v != (float)(int)v) return 0;
        lens_end = i + 1 + (uint32_t)v;
      }
      if (j == 20 && child && mb_inst_tid_f((int)kind, v) < 0) return 0;
    }
  }
  return depth == 0;
}

static int finite_bits(uint32_t u) {
  return (u & 0x7f800000U) != 0x7f800000U;
}

static int finite_f(float v) {
  uint32_t u;
  memcpy(&u, &v, 4);
  return finite_bits(u);
}

static int mesh_f32_exact_u32(float f, uint32_t *out) {
  if (!finite_f(f) || f < 0.0f || f > 16777216.0f) return 0;
  uint32_t v = (uint32_t)f;
  if ((float)v != f) return 0;
  *out = v;
  return 1;
}

static iv_result valid_mesh(uint32_t layer, uint32_t width, uint32_t height, uint32_t flags,
                            uint32_t vc, uint32_t ic, uint32_t cc,
                            const float *verts, const uint32_t *indices, const float *cmds,
                            const uint8_t *wire, uint32_t wire_payload, uint32_t *payload_out) {
  if (flags & ~(uint32_t)IV_MESH_FLAG_CLEAR) return IV_UNSUPPORTED;
  if (width > IV_MAX_SIDE || height > IV_MAX_SIDE || cc > IV_MAX_MESH_CMDS ||
      vc > IV_MAX_MESH_DRAW_BYTES / (4U * IV_MESH_VERT_FLOATS) ||
      ic > IV_MAX_MESH_DRAW_BYTES / 4U)
    return IV_LIMIT;
  uint64_t payload64 = 28ULL + (uint64_t)vc * (4ULL * IV_MESH_VERT_FLOATS) +
                       (uint64_t)ic * 4ULL + (uint64_t)cc * (4ULL * IV_MESH_CMD_FLOATS);
  if ((uint64_t)OP_HEADER + payload64 > (uint64_t)IV_MAX_MESH_DRAW_BYTES) return IV_LIMIT;
  if (!layer || layer > 0xffffffU - IV_LAYER_TEX_BASE || !width || !height ||
      !vc || !cc || ic < 3U)
    return IV_INVALID;
  const uint8_t *vw = NULL, *iw = NULL, *cw = NULL;
  if (wire) {
    if (wire_payload != (uint32_t)payload64) return IV_INVALID;
    vw = wire + 28U;
    iw = vw + (size_t)vc * (4U * IV_MESH_VERT_FLOATS);
    cw = iw + (size_t)ic * 4U;
  } else {
    if (!verts || !indices || !cmds) return IV_INVALID;
  }
  size_t nvf = (size_t)vc * IV_MESH_VERT_FLOATS;
  for (size_t i = 0; i < nvf; ++i) {
    if (vw ? !finite_bits(get32(vw + 4 * i)) : !finite_f(verts[i])) return IV_INVALID;
  }
  uint32_t target_tid = IV_LAYER_TEX_BASE + layer;
  uint64_t sum_ic = 0;
  for (uint32_t i = 0; i < cc; ++i) {
    float c[IV_MESH_CMD_FLOATS];
    size_t base = (size_t)i * IV_MESH_CMD_FLOATS;
    for (unsigned j = 0; j < IV_MESH_CMD_FLOATS; ++j) {
      if (cw) {
        uint32_t bits = get32(cw + 4 * (base + j));
        if (!finite_bits(bits)) return IV_INVALID;
        memcpy(&c[j], &bits, 4);
      } else {
        c[j] = cmds[base + j];
        if (!finite_f(c[j])) return IV_INVALID;
      }
    }
    if (c[23] != 0.0f) return IV_INVALID;
    uint32_t io = 0, cnt = 0, bv = 0, t0 = 0, t1 = 0, bm = 0, sm = 0;
    if (!mesh_f32_exact_u32(c[0], &io) || !mesh_f32_exact_u32(c[1], &cnt) ||
        !mesh_f32_exact_u32(c[2], &bv) || !mesh_f32_exact_u32(c[3], &t0) ||
        !mesh_f32_exact_u32(c[4], &t1) || !mesh_f32_exact_u32(c[5], &bm) ||
        !mesh_f32_exact_u32(c[6], &sm))
      return IV_INVALID;
    if (bm > 6U || sm > 2U) return IV_INVALID;
    if (t0 != 0 && (t0 <= IV_LAYER_TEX_BASE || t0 > 0xffffffU || t0 == target_tid)) return IV_INVALID;
    if (t1 != 0 && (t1 <= IV_LAYER_TEX_BASE || t1 > 0xffffffU || t1 == target_tid)) return IV_INVALID;
    if (cnt < 3U || (cnt % 3U) != 0 || io > ic || cnt > ic - io || bv >= vc) return IV_INVALID;
    sum_ic += cnt;
    if (sum_ic > (uint64_t)ic) return IV_LIMIT;
    uint32_t max_rel = vc - bv;
    for (uint32_t k = 0; k < cnt; ++k) {
      uint32_t idx = iw ? get32(iw + 4 * (size_t)(io + k)) : indices[io + k];
      if (idx >= max_rel) return IV_INVALID;
    }
  }
  if (payload_out) *payload_out = (uint32_t)payload64;
  return IV_OK;
}

static iv_result validate_op_struct(const iv_op *op, uint32_t caps, uint32_t *payload_out) {
  switch (op->kind) {
    case IV_OP_PROGRAM:
      if (!(caps & IV_CAP_SHADER)) return IV_UNSUPPORTED;
      if (op->u.program.lang != IV_SHADER_LANG_MSL && op->u.program.lang != IV_SHADER_LANG_HLSL)
        return IV_UNSUPPORTED;
      if (!op->u.program.id || !op->u.program.length || !op->u.program.source) return IV_INVALID;
      if (op->u.program.length > IV_MAX_SHADER_SOURCE) return IV_LIMIT;
      if (memchr(op->u.program.source, 0, op->u.program.length) != NULL) return IV_INVALID;
      *payload_out = 12U + op->u.program.length;
      return IV_OK;
    case IV_OP_PROGRAM_DROP:
      if (!(caps & IV_CAP_SHADER)) return IV_UNSUPPORTED;
      if (!op->u.program_drop.id) return IV_INVALID;
      *payload_out = 4U;
      return IV_OK;
    case IV_OP_LAYER_DROP:
      if (!(caps & IV_CAP_SHADER)) return IV_UNSUPPORTED;
      if (!op->u.layer_drop.layer || op->u.layer_drop.layer > 0xffffffU - IV_LAYER_TEX_BASE) return IV_INVALID;
      *payload_out = 4U;
      return IV_OK;
    case IV_OP_SHADER_RUN: {
      if (!(caps & IV_CAP_SHADER)) return IV_UNSUPPORTED;
      const uint32_t allowed_flags = IV_SHADER_FLAG_FLOAT16 | IV_SHADER_FLAG_MIPMAPS;
      if (op->u.shader_run.flags & ~allowed_flags) return IV_UNSUPPORTED;
      if (op->u.shader_run.width > IV_MAX_SIDE || op->u.shader_run.height > IV_MAX_SIDE ||
          op->u.shader_run.uniform_count > IV_MAX_SHADER_UNIFORMS) return IV_LIMIT;
      if (!op->u.shader_run.program || !op->u.shader_run.layer ||
          op->u.shader_run.layer > 0xffffffU - IV_LAYER_TEX_BASE ||
          !op->u.shader_run.width || !op->u.shader_run.height) return IV_INVALID;
      uint32_t target_tid = IV_LAYER_TEX_BASE + op->u.shader_run.layer;
      for (int i = 0; i < IV_MAX_SHADER_INPUTS; ++i) {
        uint32_t tid = op->u.shader_run.inputs[i];
        if (tid != 0 && (tid <= IV_LAYER_TEX_BASE || tid > 0xffffffU || tid == target_tid))
          return IV_INVALID;
      }
      for (uint32_t i = 0; i < op->u.shader_run.uniform_count; ++i)
        if (!finite_f(op->u.shader_run.uniforms[i])) return IV_INVALID;
      *payload_out = 40U + 4U * op->u.shader_run.uniform_count;
      return IV_OK;
    }
    case IV_OP_LAYER_RENDER: {
      if (!(caps & IV_CAP_LAYER)) return IV_UNSUPPORTED;
      if (op->u.layer_render.width > IV_MAX_SIDE || op->u.layer_render.height > IV_MAX_SIDE ||
          op->u.layer_render.instance_count > IV_MAX_INSTANCES ||
          op->u.layer_render.instance_count > IV_MAX_LAYER_RENDER_INSTANCES)
        return IV_LIMIT;
      if (!op->u.layer_render.layer || op->u.layer_render.layer > 0xffffffU - IV_LAYER_TEX_BASE ||
          !op->u.layer_render.width || !op->u.layer_render.height ||
          !bounded(op->u.layer_render.scale) || !(op->u.layer_render.scale > 0.0f && op->u.layer_render.scale <= 16.0f) ||
          !layer_logical_ok(op->u.layer_render.width, op->u.layer_render.height, op->u.layer_render.scale))
        return IV_INVALID;
      if (op->u.layer_render.instance_count && !op->u.layer_render.instances) return IV_INVALID;
      if (op->u.layer_render.instance_count &&
          !valid_instances(op->u.layer_render.instances, NULL, op->u.layer_render.instance_count))
        return IV_INVALID;
      *payload_out = 24U + op->u.layer_render.instance_count * (4U * IV_INSTANCE_FLOATS);
      return IV_OK;
    }
    case IV_OP_MESH_DRAW: {
      if (!(caps & IV_CAP_MESH)) return IV_UNSUPPORTED;
      return valid_mesh(op->u.mesh_draw.layer, op->u.mesh_draw.width, op->u.mesh_draw.height,
                        op->u.mesh_draw.flags, op->u.mesh_draw.vertex_count,
                        op->u.mesh_draw.index_count, op->u.mesh_draw.command_count,
                        op->u.mesh_draw.verts, op->u.mesh_draw.indices, op->u.mesh_draw.cmds,
                        NULL, 0, payload_out);
    }
    case IV_OP_G3D_BUFFER: {
      if (!(caps & IV_CAP_GPU3D)) return IV_UNSUPPORTED;
      uint32_t id = op->u.g3d_buffer.id;
      uint32_t usage = op->u.g3d_buffer.usage;
      uint32_t total = op->u.g3d_buffer.total_length;
      uint32_t off = op->u.g3d_buffer.offset;
      uint32_t len = op->u.g3d_buffer.length;
      if (total > IV_G3D_BUFFER_MAX || len > IV_G3D_CHUNK_MAX) return IV_LIMIT;
      if (!id || usage > 3U || !total || !len || off > total || len > total - off || !op->u.g3d_buffer.data)
        return IV_INVALID;
      *payload_out = 20U + len;
      return IV_OK;
    }
    case IV_OP_G3D_BUFFER_DROP:
      if (!(caps & IV_CAP_GPU3D)) return IV_UNSUPPORTED;
      if (!op->u.g3d_buffer_drop.id) return IV_INVALID;
      *payload_out = 4U;
      return IV_OK;
    case IV_OP_G3D_SAMPLER:
      if (!(caps & IV_CAP_GPU3D)) return IV_UNSUPPORTED;
      if (!op->u.g3d_sampler.id || op->u.g3d_sampler.wrap_s > 2U || op->u.g3d_sampler.wrap_t > 2U ||
          op->u.g3d_sampler.mag_f > 5U || op->u.g3d_sampler.min_f > 5U || op->u.g3d_sampler.cmp_f > 8U)
        return IV_INVALID;
      *payload_out = 24U;
      return IV_OK;
    case IV_OP_G3D_SAMPLER_DROP:
      if (!(caps & IV_CAP_GPU3D)) return IV_UNSUPPORTED;
      if (!op->u.g3d_sampler_drop.id) return IV_INVALID;
      *payload_out = 4U;
      return IV_OK;
    case IV_OP_G3D_PIPELINE:
    case IV_OP_G3D_PIPELINE_LATE:
      if (!(caps & IV_CAP_GPU3D)) return IV_UNSUPPORTED;
      if (op->u.g3d_pipeline.length > IV_G3D_PIPELINE_MAX) return IV_LIMIT;
      if (!op->u.g3d_pipeline.id || !op->u.g3d_pipeline.length || !op->u.g3d_pipeline.data)
        return IV_INVALID;
      *payload_out = 8U + op->u.g3d_pipeline.length;
      return IV_OK;
    case IV_OP_G3D_PIPELINE_DROP:
      if (!(caps & IV_CAP_GPU3D)) return IV_UNSUPPORTED;
      if (!op->u.g3d_pipeline_drop.id) return IV_INVALID;
      *payload_out = 4U;
      return IV_OK;
    case IV_OP_G3D_PASS:
      if (!(caps & IV_CAP_GPU3D)) return IV_UNSUPPORTED;
      if ((op->u.g3d_pass.flags & ~(uint32_t)IV_G3D_PASS_FLAGS_MASK) != 0) return IV_UNSUPPORTED;
      if (op->u.g3d_pass.width > IV_MAX_SIDE || op->u.g3d_pass.height > IV_MAX_SIDE ||
          op->u.g3d_pass.length > IV_G3D_PASS_MAX)
        return IV_LIMIT;
      if (!op->u.g3d_pass.layer || op->u.g3d_pass.layer > 0xffffffU - IV_LAYER_TEX_BASE ||
          !op->u.g3d_pass.width || !op->u.g3d_pass.height || !op->u.g3d_pass.length || !op->u.g3d_pass.data)
        return IV_INVALID;
      *payload_out = 20U + op->u.g3d_pass.length;
      return IV_OK;
    case IV_OP_G3D_RESET:
      if (!(caps & IV_CAP_GPU3D)) return IV_UNSUPPORTED;
      *payload_out = 0U;
      return IV_OK;
    case IV_OP_LAYER_IMPORT:
      if (!(caps & IV_CAP_IMPORT)) return IV_UNSUPPORTED;
      if (op->u.layer_import.flags & ~(uint32_t)IV_IMPORT_FLAG_MIPMAPS) return IV_UNSUPPORTED;
      if (op->u.layer_import.width > IV_MAX_SIDE || op->u.layer_import.height > IV_MAX_SIDE) return IV_LIMIT;
      if (!op->u.layer_import.layer || op->u.layer_import.layer > 0xffffffU - IV_LAYER_TEX_BASE ||
          !op->u.layer_import.frame || !op->u.layer_import.width || !op->u.layer_import.height)
        return IV_INVALID;
      *payload_out = 20U;
      return IV_OK;
    default:
      return IV_UNSUPPORTED;
  }
}

iv_result iv_wire_op_check(const iv_op *op) {
  if (!op) return IV_INVALID;
  uint32_t payload = 0;
  return validate_op_struct(op, IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT, &payload);
}

static iv_result write_op(uint8_t *dst, const iv_op *op, uint32_t payload) {
  put32(dst, op->kind);
  put32(dst + 4, payload);
  uint8_t *p = dst + OP_HEADER;
  switch (op->kind) {
    case IV_OP_PROGRAM:
      put32(p, op->u.program.id);
      put32(p + 4, op->u.program.lang);
      put32(p + 8, op->u.program.length);
      memcpy(p + 12, op->u.program.source, op->u.program.length);
      return IV_OK;
    case IV_OP_PROGRAM_DROP:
      put32(p, op->u.program_drop.id);
      return IV_OK;
    case IV_OP_LAYER_DROP:
      put32(p, op->u.layer_drop.layer);
      return IV_OK;
    case IV_OP_SHADER_RUN:
      put32(p, op->u.shader_run.program);
      put32(p + 4, op->u.shader_run.layer);
      put32(p + 8, op->u.shader_run.width);
      put32(p + 12, op->u.shader_run.height);
      put32(p + 16, op->u.shader_run.flags);
      for (int i = 0; i < IV_MAX_SHADER_INPUTS; ++i) put32(p + 20 + 4 * i, op->u.shader_run.inputs[i]);
      put32(p + 36, op->u.shader_run.uniform_count);
      for (uint32_t i = 0; i < op->u.shader_run.uniform_count; ++i)
        putf(p + 40 + 4 * i, op->u.shader_run.uniforms[i]);
      return IV_OK;
    case IV_OP_LAYER_RENDER: {
      put32(p, op->u.layer_render.layer);
      put32(p + 4, op->u.layer_render.width);
      put32(p + 8, op->u.layer_render.height);
      putf(p + 12, op->u.layer_render.scale);
      put32(p + 16, op->u.layer_render.atlas_generation);
      put32(p + 20, op->u.layer_render.instance_count);
      size_t nfloats = (size_t)op->u.layer_render.instance_count * IV_INSTANCE_FLOATS;
      for (size_t i = 0; i < nfloats; ++i) putf(p + 24 + 4 * i, op->u.layer_render.instances[i]);
      return IV_OK;
    }
    case IV_OP_MESH_DRAW: {
      uint32_t vc = op->u.mesh_draw.vertex_count;
      uint32_t ic = op->u.mesh_draw.index_count;
      uint32_t cc = op->u.mesh_draw.command_count;
      put32(p, op->u.mesh_draw.layer);
      put32(p + 4, op->u.mesh_draw.width);
      put32(p + 8, op->u.mesh_draw.height);
      put32(p + 12, op->u.mesh_draw.flags);
      put32(p + 16, vc);
      put32(p + 20, ic);
      put32(p + 24, cc);
      uint8_t *q = p + 28;
      size_t nvf = (size_t)vc * IV_MESH_VERT_FLOATS;
      for (size_t i = 0; i < nvf; ++i) putf(q + 4 * i, op->u.mesh_draw.verts[i]);
      q += nvf * 4;
      for (size_t i = 0; i < ic; ++i) put32(q + 4 * i, op->u.mesh_draw.indices[i]);
      q += (size_t)ic * 4;
      size_t ncf = (size_t)cc * IV_MESH_CMD_FLOATS;
      for (size_t i = 0; i < ncf; ++i) putf(q + 4 * i, op->u.mesh_draw.cmds[i]);
      return IV_OK;
    }
    case IV_OP_G3D_BUFFER:
      put32(p, op->u.g3d_buffer.id);
      put32(p + 4, op->u.g3d_buffer.usage);
      put32(p + 8, op->u.g3d_buffer.total_length);
      put32(p + 12, op->u.g3d_buffer.offset);
      put32(p + 16, op->u.g3d_buffer.length);
      memcpy(p + 20, op->u.g3d_buffer.data, op->u.g3d_buffer.length);
      return IV_OK;
    case IV_OP_G3D_BUFFER_DROP:
      put32(p, op->u.g3d_buffer_drop.id);
      return IV_OK;
    case IV_OP_G3D_SAMPLER:
      put32(p, op->u.g3d_sampler.id);
      put32(p + 4, op->u.g3d_sampler.wrap_s);
      put32(p + 8, op->u.g3d_sampler.wrap_t);
      put32(p + 12, op->u.g3d_sampler.mag_f);
      put32(p + 16, op->u.g3d_sampler.min_f);
      put32(p + 20, op->u.g3d_sampler.cmp_f);
      return IV_OK;
    case IV_OP_G3D_SAMPLER_DROP:
      put32(p, op->u.g3d_sampler_drop.id);
      return IV_OK;
    case IV_OP_G3D_PIPELINE:
    case IV_OP_G3D_PIPELINE_LATE:
      put32(p, op->u.g3d_pipeline.id);
      put32(p + 4, op->u.g3d_pipeline.length);
      memcpy(p + 8, op->u.g3d_pipeline.data, op->u.g3d_pipeline.length);
      return IV_OK;
    case IV_OP_G3D_PIPELINE_DROP:
      put32(p, op->u.g3d_pipeline_drop.id);
      return IV_OK;
    case IV_OP_G3D_PASS:
      put32(p, op->u.g3d_pass.layer);
      put32(p + 4, op->u.g3d_pass.width);
      put32(p + 8, op->u.g3d_pass.height);
      put32(p + 12, op->u.g3d_pass.flags);
      put32(p + 16, op->u.g3d_pass.length);
      memcpy(p + 20, op->u.g3d_pass.data, op->u.g3d_pass.length);
      return IV_OK;
    case IV_OP_G3D_RESET:
      return IV_OK;
    case IV_OP_LAYER_IMPORT:
      put32(p, op->u.layer_import.layer);
      put32(p + 4, op->u.layer_import.frame);
      put32(p + 8, op->u.layer_import.width);
      put32(p + 12, op->u.layer_import.height);
      put32(p + 16, op->u.layer_import.flags);
      return IV_OK;
    default:
      return IV_INVALID;
  }
}

static iv_result validate_ops_wire(const uint8_t *wire, uint32_t bytes, uint32_t count, uint32_t caps) {
  uint32_t pos = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (bytes - pos < OP_HEADER) return IV_INVALID;
    uint32_t kind = get32(wire + pos);
    uint32_t payload = get32(wire + pos + 4);
    pos += OP_HEADER;
    if (kind == IV_OP_PROGRAM || kind == IV_OP_PROGRAM_DROP ||
        kind == IV_OP_SHADER_RUN || kind == IV_OP_LAYER_DROP) {
      if (!(caps & IV_CAP_SHADER)) return IV_UNSUPPORTED;
    } else if (kind == IV_OP_LAYER_RENDER) {
      if (!(caps & IV_CAP_LAYER)) return IV_UNSUPPORTED;
    } else if (kind == IV_OP_MESH_DRAW) {
      if (!(caps & IV_CAP_MESH)) return IV_UNSUPPORTED;
    } else if (iv_op_is_g3d(kind)) {
      if (!(caps & IV_CAP_GPU3D)) return IV_UNSUPPORTED;
    } else if (kind == IV_OP_LAYER_IMPORT) {
      if (!(caps & IV_CAP_IMPORT)) return IV_UNSUPPORTED;
    } else {
      return IV_UNSUPPORTED;
    }
    if (payload > bytes - pos) return IV_INVALID;
    const uint8_t *p = wire + pos;
    if (kind == IV_OP_PROGRAM) {
      if (payload < 12U) return IV_INVALID;
      uint32_t id = get32(p), lang = get32(p + 4), slen = get32(p + 8);
      if (lang != IV_SHADER_LANG_MSL && lang != IV_SHADER_LANG_HLSL) return IV_UNSUPPORTED;
      if (!id || !slen) return IV_INVALID;
      if (slen > IV_MAX_SHADER_SOURCE) return IV_LIMIT;
      if (payload - 12U != slen) return IV_INVALID;
      if (memchr(p + 12, 0, slen) != NULL) return IV_INVALID;
    } else if (kind == IV_OP_PROGRAM_DROP) {
      if (payload != 4U || !get32(p)) return IV_INVALID;
    } else if (kind == IV_OP_LAYER_DROP) {
      if (payload != 4U) return IV_INVALID;
      uint32_t lid = get32(p);
      if (!lid || lid > 0xffffffU - IV_LAYER_TEX_BASE) return IV_INVALID;
    } else if (kind == IV_OP_SHADER_RUN) {
      if (payload < 40U) return IV_INVALID;
      uint32_t prog = get32(p), layer = get32(p + 4), w = get32(p + 8), h = get32(p + 12), flags = get32(p + 16);
      uint32_t ucount = get32(p + 36);
      if (flags & ~(uint32_t)(IV_SHADER_FLAG_FLOAT16 | IV_SHADER_FLAG_MIPMAPS)) return IV_UNSUPPORTED;
      if (w > IV_MAX_SIDE || h > IV_MAX_SIDE || ucount > IV_MAX_SHADER_UNIFORMS) return IV_LIMIT;
      if (!prog || !layer || layer > 0xffffffU - IV_LAYER_TEX_BASE || !w || !h) return IV_INVALID;
      if (payload - 40U != ucount * 4U) return IV_INVALID;
      uint32_t target_tid = IV_LAYER_TEX_BASE + layer;
      for (int k = 0; k < IV_MAX_SHADER_INPUTS; ++k) {
        uint32_t tid = get32(p + 20 + 4 * k);
        if (tid != 0 && (tid <= IV_LAYER_TEX_BASE || tid > 0xffffffU || tid == target_tid))
          return IV_INVALID;
      }
      for (uint32_t k = 0; k < ucount; ++k)
        if (!finite_bits(get32(p + 40 + 4 * k))) return IV_INVALID;
    } else if (kind == IV_OP_LAYER_RENDER) {
      if (payload < 24U) return IV_INVALID;
      uint32_t layer = get32(p), w = get32(p + 4), h = get32(p + 8);
      float sc = getf(p + 12);
      uint32_t icount = get32(p + 20);
      if (w > IV_MAX_SIDE || h > IV_MAX_SIDE || icount > IV_MAX_INSTANCES ||
          icount > IV_MAX_LAYER_RENDER_INSTANCES) return IV_LIMIT;
      if (!layer || layer > 0xffffffU - IV_LAYER_TEX_BASE || !w || !h ||
          !bounded(sc) || !(sc > 0.0f && sc <= 16.0f) || !layer_logical_ok(w, h, sc)) return IV_INVALID;
      if (payload - 24U != icount * (4U * IV_INSTANCE_FLOATS)) return IV_INVALID;
      if (icount && !valid_instances(NULL, p + 24, icount)) return IV_INVALID;
    } else if (kind == IV_OP_MESH_DRAW) {
      if (payload < 28U) return IV_INVALID;
      iv_result mr = valid_mesh(get32(p), get32(p + 4), get32(p + 8), get32(p + 12),
                                get32(p + 16), get32(p + 20), get32(p + 24),
                                NULL, NULL, NULL, p, payload, NULL);
      if (mr != IV_OK) return mr;
    } else if (kind == IV_OP_G3D_BUFFER) {
      if (payload < 20U) return IV_INVALID;
      uint32_t id = get32(p), usage = get32(p + 4), total = get32(p + 8), off = get32(p + 12), len = get32(p + 16);
      if (total > IV_G3D_BUFFER_MAX || len > IV_G3D_CHUNK_MAX) return IV_LIMIT;
      if (!id || usage > 3U || !total || !len || off > total || len > total - off) return IV_INVALID;
      if (payload - 20U != len) return IV_INVALID;
    } else if (kind == IV_OP_G3D_BUFFER_DROP || kind == IV_OP_G3D_SAMPLER_DROP ||
               kind == IV_OP_G3D_PIPELINE_DROP) {
      if (payload != 4U || !get32(p)) return IV_INVALID;
    } else if (kind == IV_OP_G3D_SAMPLER) {
      if (payload != 24U) return IV_INVALID;
      uint32_t id = get32(p), ws = get32(p + 4), wt = get32(p + 8);
      uint32_t mag = get32(p + 12), min = get32(p + 16), cmp = get32(p + 20);
      if (!id || ws > 2U || wt > 2U || mag > 5U || min > 5U || cmp > 8U) return IV_INVALID;
    } else if (kind == IV_OP_G3D_PIPELINE || kind == IV_OP_G3D_PIPELINE_LATE) {
      if (payload < 8U) return IV_INVALID;
      uint32_t id = get32(p), len = get32(p + 4);
      if (len > IV_G3D_PIPELINE_MAX) return IV_LIMIT;
      if (!id || !len || payload - 8U != len) return IV_INVALID;
    } else if (kind == IV_OP_G3D_PASS) {
      if (payload < 20U) return IV_INVALID;
      uint32_t layer = get32(p), w = get32(p + 4), h = get32(p + 8), flags = get32(p + 12), len = get32(p + 16);
      if ((flags & ~(uint32_t)IV_G3D_PASS_FLAGS_MASK) != 0) return IV_UNSUPPORTED;
      if (w > IV_MAX_SIDE || h > IV_MAX_SIDE || len > IV_G3D_PASS_MAX) return IV_LIMIT;
      if (!layer || layer > 0xffffffU - IV_LAYER_TEX_BASE || !w || !h || !len || payload - 20U != len)
        return IV_INVALID;
    } else if (kind == IV_OP_G3D_RESET) {
      if (payload != 0U) return IV_INVALID;
    } else if (kind == IV_OP_LAYER_IMPORT) {
      if (payload != 20U) return IV_INVALID;
      uint32_t layer = get32(p), frame = get32(p + 4), w = get32(p + 8), h = get32(p + 12), flags = get32(p + 16);
      if (flags & ~(uint32_t)IV_IMPORT_FLAG_MIPMAPS) return IV_UNSUPPORTED;
      if (w > IV_MAX_SIDE || h > IV_MAX_SIDE) return IV_LIMIT;
      if (!layer || layer > 0xffffffU - IV_LAYER_TEX_BASE || !frame || !w || !h) return IV_INVALID;
    } else {
      return IV_UNSUPPORTED;
    }
    pos += payload;
  }
  return pos == bytes ? IV_OK : IV_INVALID;
}

int iv_wire_op_read(const uint8_t *ops_wire, size_t ops_bytes, size_t *offset, iv_op *out) {
  if (!ops_wire || !offset || !out || *offset >= ops_bytes || ops_bytes - *offset < OP_HEADER) return 0;
  size_t pos = *offset;
  uint32_t kind = get32(ops_wire + pos);
  uint32_t payload = get32(ops_wire + pos + 4);
  pos += OP_HEADER;
  if (payload > ops_bytes - pos) return 0;
  const uint8_t *p = ops_wire + pos;
  memset(out, 0, sizeof(*out));
  out->kind = kind;
  if (kind == IV_OP_PROGRAM) {
    if (payload < 12U) return 0;
    uint32_t slen = get32(p + 8);
    if (payload - 12U != slen) return 0;
    out->u.program.id = get32(p);
    out->u.program.lang = get32(p + 4);
    out->u.program.length = slen;
    out->u.program.source = (const char *)(p + 12);
  } else if (kind == IV_OP_PROGRAM_DROP) {
    if (payload != 4U) return 0;
    out->u.program_drop.id = get32(p);
  } else if (kind == IV_OP_LAYER_DROP) {
    if (payload != 4U) return 0;
    out->u.layer_drop.layer = get32(p);
  } else if (kind == IV_OP_SHADER_RUN) {
    if (payload < 40U) return 0;
    uint32_t ucount = get32(p + 36);
    if (ucount > IV_MAX_SHADER_UNIFORMS || payload - 40U != ucount * 4U) return 0;
    out->u.shader_run.program = get32(p);
    out->u.shader_run.layer = get32(p + 4);
    out->u.shader_run.width = get32(p + 8);
    out->u.shader_run.height = get32(p + 12);
    out->u.shader_run.flags = get32(p + 16);
    for (int k = 0; k < IV_MAX_SHADER_INPUTS; ++k) out->u.shader_run.inputs[k] = get32(p + 20 + 4 * k);
    out->u.shader_run.uniform_count = ucount;
    for (uint32_t k = 0; k < ucount; ++k) out->u.shader_run.uniforms[k] = getf(p + 40 + 4 * k);
  } else if (kind == IV_OP_LAYER_RENDER) {
    if (payload < 24U) return 0;
    uint32_t icount = get32(p + 20);
    if (icount > IV_MAX_LAYER_RENDER_INSTANCES || payload - 24U != icount * (4U * IV_INSTANCE_FLOATS)) return 0;
    out->u.layer_render.layer = get32(p);
    out->u.layer_render.width = get32(p + 4);
    out->u.layer_render.height = get32(p + 8);
    out->u.layer_render.scale = getf(p + 12);
    out->u.layer_render.atlas_generation = get32(p + 16);
    out->u.layer_render.instance_count = icount;
    out->u.layer_render.instances = NULL;
    out->u.layer_render.instances_wire = icount ? (p + 24) : NULL;
  } else if (kind == IV_OP_MESH_DRAW) {
    if (payload < 28U) return 0;
    uint32_t vc = get32(p + 16), ic = get32(p + 20), cc = get32(p + 24);
    if (vc > IV_MAX_MESH_DRAW_BYTES / (4U * IV_MESH_VERT_FLOATS) ||
        ic > IV_MAX_MESH_DRAW_BYTES / 4U || cc > IV_MAX_MESH_CMDS)
      return 0;
    uint64_t expected = 28ULL + (uint64_t)vc * (4ULL * IV_MESH_VERT_FLOATS) +
                        (uint64_t)ic * 4ULL + (uint64_t)cc * (4ULL * IV_MESH_CMD_FLOATS);
    if (expected != (uint64_t)payload || (uint64_t)OP_HEADER + expected > (uint64_t)IV_MAX_MESH_DRAW_BYTES)
      return 0;
    out->u.mesh_draw.layer = get32(p);
    out->u.mesh_draw.width = get32(p + 4);
    out->u.mesh_draw.height = get32(p + 8);
    out->u.mesh_draw.flags = get32(p + 12);
    out->u.mesh_draw.vertex_count = vc;
    out->u.mesh_draw.index_count = ic;
    out->u.mesh_draw.command_count = cc;
    out->u.mesh_draw.verts = NULL;
    out->u.mesh_draw.indices = NULL;
    out->u.mesh_draw.cmds = NULL;
    out->u.mesh_draw.verts_wire = p + 28U;
    out->u.mesh_draw.indices_wire = out->u.mesh_draw.verts_wire + (size_t)vc * (4U * IV_MESH_VERT_FLOATS);
    out->u.mesh_draw.cmds_wire = out->u.mesh_draw.indices_wire + (size_t)ic * 4U;
  } else if (kind == IV_OP_G3D_BUFFER) {
    if (payload < 20U) return 0;
    uint32_t len = get32(p + 16);
    if (len > IV_G3D_CHUNK_MAX || payload - 20U != len) return 0;
    out->u.g3d_buffer.id = get32(p);
    out->u.g3d_buffer.usage = get32(p + 4);
    out->u.g3d_buffer.total_length = get32(p + 8);
    out->u.g3d_buffer.offset = get32(p + 12);
    out->u.g3d_buffer.length = len;
    out->u.g3d_buffer.data = NULL;
    out->u.g3d_buffer.data_wire = p + 20U;
  } else if (kind == IV_OP_G3D_BUFFER_DROP) {
    if (payload != 4U) return 0;
    out->u.g3d_buffer_drop.id = get32(p);
  } else if (kind == IV_OP_G3D_SAMPLER) {
    if (payload != 24U) return 0;
    out->u.g3d_sampler.id = get32(p);
    out->u.g3d_sampler.wrap_s = get32(p + 4);
    out->u.g3d_sampler.wrap_t = get32(p + 8);
    out->u.g3d_sampler.mag_f = get32(p + 12);
    out->u.g3d_sampler.min_f = get32(p + 16);
    out->u.g3d_sampler.cmp_f = get32(p + 20);
  } else if (kind == IV_OP_G3D_SAMPLER_DROP) {
    if (payload != 4U) return 0;
    out->u.g3d_sampler_drop.id = get32(p);
  } else if (kind == IV_OP_G3D_PIPELINE || kind == IV_OP_G3D_PIPELINE_LATE) {
    if (payload < 8U) return 0;
    uint32_t len = get32(p + 4);
    if (len > IV_G3D_PIPELINE_MAX || payload - 8U != len) return 0;
    out->u.g3d_pipeline.id = get32(p);
    out->u.g3d_pipeline.length = len;
    out->u.g3d_pipeline.data = NULL;
    out->u.g3d_pipeline.data_wire = p + 8U;
  } else if (kind == IV_OP_G3D_PIPELINE_DROP) {
    if (payload != 4U) return 0;
    out->u.g3d_pipeline_drop.id = get32(p);
  } else if (kind == IV_OP_G3D_PASS) {
    if (payload < 20U) return 0;
    uint32_t flags = get32(p + 12);
    uint32_t len = get32(p + 16);
    if ((flags & ~(uint32_t)IV_G3D_PASS_FLAGS_MASK) != 0 || len > IV_G3D_PASS_MAX || payload - 20U != len) return 0;
    out->u.g3d_pass.layer = get32(p);
    out->u.g3d_pass.width = get32(p + 4);
    out->u.g3d_pass.height = get32(p + 8);
    out->u.g3d_pass.flags = flags;
    out->u.g3d_pass.length = len;
    out->u.g3d_pass.data = NULL;
    out->u.g3d_pass.data_wire = p + 20U;
  } else if (kind == IV_OP_G3D_RESET) {
    if (payload != 0U) return 0;
  } else if (kind == IV_OP_LAYER_IMPORT) {
    if (payload != 20U) return 0;
    out->u.layer_import.layer = get32(p);
    out->u.layer_import.frame = get32(p + 4);
    out->u.layer_import.width = get32(p + 8);
    out->u.layer_import.height = get32(p + 12);
    out->u.layer_import.flags = get32(p + 16);
  } else {
    return 0;
  }
  *offset = pos + payload;
  return 1;
}

typedef struct {
  uint32_t header, updates, instances, ops, pixels, floats;
} Layout;

static iv_result layout(const iv_frame *f, Layout *l) {
  if (f->abi_version != IV_WIRE_V1 && f->abi_version != IV_WIRE_V2) return IV_UNSUPPORTED;
  uint32_t allowed_caps = f->abi_version == IV_WIRE_V2
                              ? (IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT)
                              : IV_CAP_BACKDROP;
  if ((f->capabilities & ~allowed_caps) || (f->flags & ~(uint32_t)BOTH)) return IV_UNSUPPORTED;
  if ((f->capabilities & (IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_IMPORT)) && !(f->capabilities & IV_CAP_SHADER))
    return IV_UNSUPPORTED;
  if ((f->capabilities & IV_CAP_GPU3D) &&
      (f->capabilities & (IV_CAP_SHADER | IV_CAP_LAYER)) != (IV_CAP_SHADER | IV_CAP_LAYER))
    return IV_UNSUPPORTED;
  if (f->abi_version == IV_WIRE_V1 && (f->op_count || f->ops_bytes || f->ops_first_seq)) return IV_UNSUPPORTED;
  if (f->instance_count > IV_MAX_INSTANCES || f->damage_count > IV_MAX_DAMAGE ||
      f->update_count > IV_MAX_UPDATES || f->op_count > IV_MAX_OPS ||
      f->width > IV_MAX_SIDE || f->height > IV_MAX_SIDE)
    return IV_LIMIT;
  if (f->op_count) {
    if (!f->ops_first_seq || f->ops_first_seq > UINT64_MAX - (uint64_t)(f->op_count - 1U))
      return IV_INVALID;
  } else if (f->ops_first_seq) {
    return IV_INVALID;
  }
  if (!f->surface || f->slot >= IV_SLOTS || !f->epoch || !f->generation || !f->serial ||
      !f->width || !f->height || !bounded(f->origin_x) || !bounded(f->origin_y) ||
      !bounded(f->scale) || !(f->scale > 0 && f->scale <= 16) ||
      !bounded(f->logical_width) || !bounded(f->logical_height) ||
      !(f->logical_width > 0 && f->logical_height > 0)) return IV_INVALID;
  double dx = (double)f->logical_width * f->scale - f->width;
  double dy = (double)f->logical_height * f->scale - f->height;
  if (dx <= -1 || dx >= 1 || dy <= -1 || dy >= 1) return IV_INVALID;
  for (int i = 0; i < 4; ++i)
    if (!bounded(f->clear[i]) || f->clear[i] < 0 || f->clear[i] > 1) return IV_INVALID;
  if (f->backdrop && !(f->capabilities & IV_CAP_BACKDROP)) return IV_INVALID;
  if ((f->capabilities & IV_CAP_SHADER) && f->backdrop > IV_LAYER_TEX_BASE) return IV_INVALID;
  if ((f->flags & IV_FULL_RESOURCES) && !(f->flags & IV_FULL_FRAME)) return IV_INVALID;
  if (f->flags & IV_FULL_FRAME) {
    if (f->damage_count || f->base_serial) return IV_INVALID;
  } else if (!f->base_serial || f->base_serial >= f->serial) {
    return IV_INVALID;
  }
  l->header = f->abi_version == IV_WIRE_V2 ? HEADER_V2 : HEADER_V1;
  l->updates = l->header + RECT * f->damage_count;
  l->instances = l->updates + UPDATE * f->update_count;
  l->floats = f->instance_count * IV_INSTANCE_FLOATS;
  l->ops = l->instances + l->floats * 4;
  l->pixels = l->ops;
  return IV_OK;
}

static iv_result patch_size(const iv_update *u, uint32_t *end) {
  if (!u->id) return IV_INVALID;
  iv_rect r = u->rect;
  if (u->format == IV_DROP)
    return (r.x || r.y || r.width || r.height || u->length) ? IV_INVALID : IV_OK;
  if (u->format != IV_R8 && u->format != IV_BGRA8_PREMUL) return IV_UNSUPPORTED;
  if (!fits(r, IV_MAX_SIDE, IV_MAX_SIDE)) return IV_INVALID;
  uint64_t size = (uint64_t)r.width * r.height * (u->format == IV_R8 ? 1 : 4);
  if (size > IV_MAX_BYTES - *end) return IV_LIMIT;
  if (size != u->length) return IV_INVALID;
  *end += u->length;
  return IV_OK;
}

iv_result iv_wire_encode(const iv_frame *f, const float *instances, size_t floats,
                         uint8_t *dst, size_t capacity, size_t *written) {
  if (!written) return IV_INVALID;
  *written = 0;
  if (!f || f->struct_size < sizeof(*f) || !dst) return IV_INVALID;
  Layout l;
  iv_result result = layout(f, &l);
  if (result != IV_OK) return result;
  if (l.floats > floats || (l.floats && !instances)) return IV_INVALID;
  uint32_t ops_bytes = 0;
  if (f->op_count) {
    if (f->ops) {
      for (uint32_t i = 0; i < f->op_count; ++i) {
        uint32_t payload = 0;
        result = validate_op_struct(&f->ops[i], f->capabilities, &payload);
        if (result != IV_OK) return result;
        if (payload > IV_MAX_BYTES - l.ops - ops_bytes || OP_HEADER > IV_MAX_BYTES - l.ops - ops_bytes - payload)
          return IV_LIMIT;
        ops_bytes += OP_HEADER + payload;
      }
    } else if (f->ops_wire) {
      if (f->ops_bytes > IV_MAX_BYTES - l.ops) return IV_LIMIT;
      result = validate_ops_wire(f->ops_wire, f->ops_bytes, f->op_count, f->capabilities);
      if (result != IV_OK) return result;
      ops_bytes = f->ops_bytes;
    } else {
      return IV_INVALID;
    }
  } else if (f->ops_bytes) {
    return IV_INVALID;
  }
  l.pixels = l.ops + ops_bytes;
  uint32_t end = l.pixels;
  for (uint32_t i = 0; i < f->damage_count; ++i)
    if (!fits(f->damage[i], f->width, f->height)) return IV_INVALID;
  for (uint32_t i = 0; i < f->update_count; ++i) {
    const iv_update *u = &f->updates[i];
    result = patch_size(u, &end);
    if (result != IV_OK) return result;
    if (u->length && !u->pixels) return IV_INVALID;
  }
  if (end > capacity) return IV_NO_SPACE;
  if (!valid_instances(instances, NULL, f->instance_count)) return IV_INVALID;

  memcpy(dst, "IVFR", 4);
  put32(dst + 4, l.header);
  put32(dst + 8, f->abi_version);
  put32(dst + 12, f->capabilities);
  put32(dst + 16, end);
  put32(dst + 20, f->flags);
  put64(dst + 24, f->epoch);
  put32(dst + 32, f->surface);
  put32(dst + 36, f->slot);
  put64(dst + 40, f->generation);
  put64(dst + 48, f->serial);
  put64(dst + 56, f->base_serial);
  put64(dst + 64, f->ticket);
  put32(dst + 72, f->atlas_generation);
  put32(dst + 76, f->width);
  put32(dst + 80, f->height);
  putf(dst + 84, f->scale);
  putf(dst + 88, f->origin_x);
  putf(dst + 92, f->origin_y);
  putf(dst + 96, f->logical_width);
  putf(dst + 100, f->logical_height);
  for (int i = 0; i < 4; ++i) putf(dst + 104 + i * 4, f->clear[i]);
  put32(dst + 120, f->backdrop);
  put32(dst + 124, f->instance_count);
  put32(dst + 128, f->damage_count);
  put32(dst + 132, f->update_count);
  put32(dst + 136, l.header);
  put32(dst + 140, l.updates);
  put32(dst + 144, l.instances);
  put32(dst + 148, l.pixels);
  if (f->abi_version == IV_WIRE_V2) {
    put32(dst + 152, f->op_count);
    put32(dst + 156, l.ops);
    put64(dst + 160, f->ops_first_seq);
  }
  for (uint32_t i = 0; i < f->damage_count; ++i) put_rect(dst + l.header + RECT * i, f->damage[i]);
  uint32_t pos = l.pixels;
  for (uint32_t i = 0; i < f->update_count; ++i) {
    const iv_update *u = &f->updates[i];
    uint8_t *p = dst + l.updates + UPDATE * i;
    put32(p, u->id);
    put32(p + 4, u->format);
    put_rect(p + 8, u->rect);
    put32(p + 24, pos);
    put32(p + 28, u->length);
    if (u->length) memcpy(dst + pos, u->pixels, u->length);
    pos += u->length;
  }
  for (uint32_t i = 0; i < l.floats; ++i) putf(dst + l.instances + 4 * i, instances[i]);
  if (f->op_count) {
    if (f->ops) {
      uint32_t opos = l.ops;
      for (uint32_t i = 0; i < f->op_count; ++i) {
        uint32_t payload = 0;
        validate_op_struct(&f->ops[i], f->capabilities, &payload);
        result = write_op(dst + opos, &f->ops[i], payload);
        if (result != IV_OK) return result;
        opos += OP_HEADER + payload;
      }
    } else if (ops_bytes) {
      memcpy(dst + l.ops, f->ops_wire, ops_bytes);
    }
  }
  *written = end;
  return IV_OK;
}

static iv_result parse_header_and_layout(const uint8_t *src, size_t length, const iv_base *base,
                                         iv_frame *out_f, Layout *out_l) {
  if (length > IV_MAX_BYTES) return IV_LIMIT;
  if (length < HEADER_V1 || memcmp(src, "IVFR", 4) || get32(src + 16) != length) return IV_INVALID;
  uint32_t abi = get32(src + 8);
  if (abi != IV_WIRE_V1 && abi != IV_WIRE_V2) return IV_UNSUPPORTED;
  if (base) {
    uint32_t max_abi = base->abi_version ? base->abi_version : IV_WIRE_V1;
    if (abi > max_abi) return IV_UNSUPPORTED;
  }
  uint32_t header = abi == IV_WIRE_V2 ? HEADER_V2 : HEADER_V1;
  if (length < header || get32(src + 4) != header) return IV_INVALID;
  iv_frame f = {0};
  f.struct_size = sizeof(f);
  f.abi_version = abi;
  f.capabilities = get32(src + 12);
  f.flags = get32(src + 20);
  f.epoch = get64(src + 24);
  f.surface = get32(src + 32);
  f.slot = get32(src + 36);
  f.generation = get64(src + 40);
  f.serial = get64(src + 48);
  f.base_serial = get64(src + 56);
  f.ticket = get64(src + 64);
  f.atlas_generation = get32(src + 72);
  f.width = get32(src + 76);
  f.height = get32(src + 80);
  f.scale = getf(src + 84);
  f.origin_x = getf(src + 88);
  f.origin_y = getf(src + 92);
  f.logical_width = getf(src + 96);
  f.logical_height = getf(src + 100);
  for (int i = 0; i < 4; ++i) f.clear[i] = getf(src + 104 + 4 * i);
  f.backdrop = get32(src + 120);
  f.instance_count = get32(src + 124);
  f.damage_count = get32(src + 128);
  f.update_count = get32(src + 132);
  if (abi == IV_WIRE_V2) {
    f.op_count = get32(src + 152);
    f.ops_first_seq = get64(src + 160);
  }
  Layout l;
  iv_result result = layout(&f, &l);
  if (result != IV_OK) return result;
  if (base && (f.capabilities & ~base->capabilities)) return IV_UNSUPPORTED;
  uint32_t pixels_off = get32(src + 148);
  if (get32(src + 136) != header || get32(src + 140) != l.updates || get32(src + 144) != l.instances)
    return IV_INVALID;
  if (abi == IV_WIRE_V1) {
    if (l.ops > length || pixels_off != l.ops) return IV_INVALID;
  } else {
    if (l.ops > length || get32(src + 156) != l.ops || pixels_off < l.ops || pixels_off > length)
      return IV_INVALID;
    f.ops_bytes = pixels_off - l.ops;
    f.ops_wire = f.ops_bytes ? (src + l.ops) : NULL;
  }
  l.pixels = pixels_off;
  *out_f = f;
  *out_l = l;
  return IV_OK;
}

static iv_result validate_packet_sections(const uint8_t *src, size_t length, iv_frame *f,
                                          const Layout *l, int check_instances) {
  for (uint32_t i = 0; i < f->damage_count; ++i) {
    f->damage[i] = get_rect(src + l->header + RECT * i);
    if (!fits(f->damage[i], f->width, f->height)) return IV_INVALID;
  }
  if (f->abi_version == IV_WIRE_V2) {
    iv_result result = validate_ops_wire(f->ops_wire, f->ops_bytes, f->op_count, f->capabilities);
    if (result != IV_OK) return result;
  }
  uint32_t end = l->pixels;
  for (uint32_t i = 0; i < f->update_count; ++i) {
    const uint8_t *p = src + l->updates + UPDATE * i;
    iv_update *u = &f->updates[i];
    u->id = get32(p);
    u->format = get32(p + 4);
    u->rect = get_rect(p + 8);
    u->length = get32(p + 28);
    if (get32(p + 24) != end) return IV_INVALID;
    u->pixels = u->length ? src + end : NULL;
    iv_result result = patch_size(u, &end);
    if (result != IV_OK) return result;
    if (end > length) return IV_INVALID;
  }
  if (end != length) return IV_INVALID;
  if (check_instances && !valid_instances(NULL, src + l->instances, f->instance_count)) return IV_INVALID;
  return IV_OK;
}

iv_result iv_wire_decode(const uint8_t *src, size_t length, const iv_base *base,
                         iv_frame *out, float *instances, size_t capacity) {
  if (!src || !base || !out || out->struct_size < sizeof(*out)) return IV_INVALID;
  iv_frame f;
  Layout l;
  iv_result result = parse_header_and_layout(src, length, base, &f, &l);
  if (result != IV_OK) return result;
  if (f.epoch != base->epoch || f.surface != base->surface || f.generation != base->generation ||
      f.serial <= base->serial) return IV_STALE;
  if ((!base->serial || f.atlas_generation != base->atlas_generation) && f.flags != BOTH)
    return IV_NEED_FULL;
  if (!(f.flags & IV_FULL_FRAME) && f.base_serial != base->serial) return IV_NEED_FULL;
  result = validate_packet_sections(src, length, &f, &l, 0);
  if (result != IV_OK) return result;
  if (l.floats > capacity || (l.floats && !instances)) return IV_NO_SPACE;
  const uint8_t *data = src + l.instances;
  if (!valid_instances(NULL, data, f.instance_count)) return IV_INVALID;
  for (uint32_t i = 0; i < l.floats; ++i) instances[i] = getf(data + 4 * i);
  *out = f;
  return IV_OK;
}

iv_result iv_wire_inspect(const uint8_t *src, size_t length, iv_frame *out) {
  if (!src || !out || out->struct_size < sizeof(*out)) return IV_INVALID;
  iv_frame f;
  Layout l;
  iv_result result = parse_header_and_layout(src, length, NULL, &f, &l);
  if (result != IV_OK) return result;
  result = validate_packet_sections(src, length, &f, &l, 1);
  if (result != IV_OK) return result;
  *out = f;
  return IV_OK;
}

size_t iv_wire_import_frames(const uint8_t *packet, size_t length, uint32_t *frames, size_t capacity) {
  if (!packet) return 0;
  iv_frame f;
  Layout l;
  if (parse_header_and_layout(packet, length, NULL, &f, &l) != IV_OK) return 0;
  if (f.abi_version != IV_WIRE_V2 || !f.op_count) return 0;
  if (validate_packet_sections(packet, length, &f, &l, 1) != IV_OK) return 0;
  uint32_t seen[IV_MAX_OPS];
  size_t count = 0;
  size_t off = 0;
  iv_op op;
  while (iv_wire_op_read(f.ops_wire, f.ops_bytes, &off, &op)) {
    if (op.kind != IV_OP_LAYER_IMPORT) continue;
    uint32_t fid = op.u.layer_import.frame;
    int dup = 0;
    for (size_t i = 0; i < count; ++i) {
      if (seen[i] == fid) { dup = 1; break; }
    }
    if (dup) continue;
    seen[count] = fid;
    if (frames && count < capacity) frames[count] = fid;
    ++count;
  }
  return count;
}

int iv_wire_utf8_valid(const char *bytes, size_t len) {
  if (len > 0U && !bytes) return 0;
  const uint8_t *p = (const uint8_t *)bytes;
  size_t i = 0U;
  while (i < len) {
    uint8_t b0 = p[i];
    if (b0 <= 0x7FU) {
      i += 1U;
    } else if (b0 >= 0xC2U && b0 <= 0xDFU) {
      if (i + 1U >= len) return 0;
      if ((p[i + 1U] & 0xC0U) != 0x80U) return 0;
      i += 2U;
    } else if (b0 == 0xE0U) {
      if (i + 2U >= len) return 0;
      uint8_t b1 = p[i + 1U], b2 = p[i + 2U];
      if (b1 < 0xA0U || b1 > 0xBFU || (b2 & 0xC0U) != 0x80U) return 0;
      i += 3U;
    } else if ((b0 >= 0xE1U && b0 <= 0xECU) || (b0 >= 0xEEU && b0 <= 0xEFU)) {
      if (i + 2U >= len) return 0;
      if ((p[i + 1U] & 0xC0U) != 0x80U || (p[i + 2U] & 0xC0U) != 0x80U) return 0;
      i += 3U;
    } else if (b0 == 0xEDU) {
      if (i + 2U >= len) return 0;
      uint8_t b1 = p[i + 1U], b2 = p[i + 2U];
      if (b1 < 0x80U || b1 > 0x9FU || (b2 & 0xC0U) != 0x80U) return 0;
      i += 3U;
    } else if (b0 == 0xF0U) {
      if (i + 3U >= len) return 0;
      uint8_t b1 = p[i + 1U], b2 = p[i + 2U], b3 = p[i + 3U];
      if (b1 < 0x90U || b1 > 0xBFU || (b2 & 0xC0U) != 0x80U || (b3 & 0xC0U) != 0x80U) return 0;
      i += 4U;
    } else if (b0 >= 0xF1U && b0 <= 0xF3U) {
      if (i + 3U >= len) return 0;
      if ((p[i + 1U] & 0xC0U) != 0x80U || (p[i + 2U] & 0xC0U) != 0x80U || (p[i + 3U] & 0xC0U) != 0x80U) return 0;
      i += 4U;
    } else if (b0 == 0xF4U) {
      if (i + 3U >= len) return 0;
      uint8_t b1 = p[i + 1U], b2 = p[i + 2U], b3 = p[i + 3U];
      if (b1 < 0x80U || b1 > 0x8FU || (b2 & 0xC0U) != 0x80U || (b3 & 0xC0U) != 0x80U) return 0;
      i += 4U;
    } else {
      return 0;
    }
  }
  return 1;
}
