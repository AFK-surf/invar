#ifndef IV_WIRE_H
#define IV_WIRE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  IV_WIRE_V1 = 1,
  IV_WIRE_V2 = 2,
  IV_WIRE_V1_HEADER_BYTES = 152,
  IV_WIRE_V2_HEADER_BYTES = 168,
  IV_MAX_BYTES = 8 * 1024 * 1024,
  IV_MAX_INSTANCES = 24576,
  IV_MAX_DAMAGE = 64,
  IV_MAX_UPDATES = 256,
  IV_MAX_OPS = 256,
  IV_MAX_TEXTURES = 512,
  IV_MAX_PROGRAMS = 256,
  // Service-wide shader target layer cap and per-packet new-source compile quota.
  IV_MAX_LAYERS = 256,
  IV_MAX_COMPILE_PER_PACKET = 4,
  // Maximum unacknowledged embedder texture imports in flight and lent per pass.
  IV_MAX_IMPORTS = 8,
  // Default and maximum service-wide device live resource cap (128 MiB .. 1 GiB).
  IV_GPU_LIVE_BYTES = 128 * 1024 * 1024,
  IV_GPU_LIVE_BYTES_MAX = 1024 * 1024 * 1024,
  IV_MAX_SHADER_SOURCE = 256 * 1024,
  IV_MAX_SHADER_UNIFORMS = 64,
  IV_MAX_SHADER_INPUTS = 4,
  IV_MAX_LAYER_RENDER_BYTES = 2 * 1024 * 1024,
  IV_MAX_LAYER_RENDER_INSTANCES = (IV_MAX_LAYER_RENDER_BYTES - 8 - 24) / 256,
  IV_MAX_MESH_DRAW_BYTES = 2 * 1024 * 1024,
  IV_MAX_MESH_CMDS = 64,
  IV_MESH_VERT_FLOATS = 4,
  IV_MESH_CMD_FLOATS = 24,
  IV_MAX_G3D_BUFFERS = 1024,
  IV_MAX_G3D_SAMPLERS = 64,
  IV_MAX_G3D_PIPELINES = 256,
  IV_G3D_BUFFER_MAX = 8 * 1024 * 1024,
  IV_G3D_CHUNK_MAX = 256 * 1024,
  IV_G3D_SHADOW_MAX = 1 * 1024 * 1024,
  IV_G3D_PIPELINE_MAX = 512 * 1024,
  IV_G3D_PASS_MAX = 1 * 1024 * 1024,
  // Service-wide 3D buffer live memory cap (128 MiB; excludes executor RT attachments).
  IV_GPU3D_LIVE_BYTES = 128 * 1024 * 1024,
  // Service-wide 3D render-target attachment (MSAA color + depth + depth resolve) live memory cap
  // (1024 MiB), tracked separately from IV_GPU3D_LIVE_BYTES via mb_gpu3d_calc_rt_mem. At 36 B/px
  // (BGRA8 + DEPTH + MSAA_4X), a 5120x2880 full-screen target uses 506 MiB (530,841,600 B);
  // 1024 MiB fits the attachments of an 8-bit 6K full-screen target or several smaller targets.
  // Color target textures remain bounded by the service live-bytes cap (IV_GPU_LIVE_BYTES =
  // 128 MiB by default, configurable up to IV_GPU_LIVE_BYTES_MAX = 1 GiB; 4 B/px 8-bit, 8 B/px
  // float16 — e.g. two 6K 8-bit color layers need ~155 MiB and require raising live_bytes).
  IV_GPU3D_RT_LIVE_BYTES = 1024 * 1024 * 1024,
  IV_GPU3D_STAGING_BYTES = 16 * 1024 * 1024,
  IV_G3D_PIPELINE_COMPILE_UNITS = 2,
  IV_LAYER_TEX_BASE = 12582912,
  IV_MAX_SIDE = 16384,
  IV_SLOTS = 3,
  IV_REPORT_MAX = 8192,
  IV_REPORT_V1 = 1,
  IV_REPORT_V2 = 2,
  IV_REPORT_V3 = 3,
  IV_REPORT_HEADER_BYTES = 56,
  IV_REPORT_RECORD_BYTES = 16,
  IV_REPORT_MAX_RECORDS = (IV_REPORT_MAX - IV_REPORT_HEADER_BYTES) / IV_REPORT_RECORD_BYTES,
  IV_REPORT_FLAG_OVERFLOW = 1,
  IV_INSTANCE_FLOATS = 256 / sizeof(float)  // v1/v2 fix the expanded record at 256 bytes
};

enum { IV_FULL_FRAME = 1, IV_FULL_RESOURCES = 2 };
enum { IV_CAP_BACKDROP = 1, IV_CAP_SHADER = 2, IV_CAP_LAYER = 4, IV_CAP_MESH = 8, IV_CAP_GPU3D = 16, IV_CAP_IMPORT = 32 };
enum { IV_DROP = 0, IV_R8 = 1, IV_BGRA8_PREMUL = 2 };

// Wire-owned 3D target flags and runtime capability bits (verified by _Static_assert against
// gpu3d_exec.h's MB_GPU3D_* values in iv_metal.m and remote.m, independent of include order).
enum {
  IV_G3D_CAP_SUPPORTED = 1,
  IV_G3D_CAP_MSAA_4X = 2,
  IV_G3D_CAP_FLOAT_TARGETS = 4,
  IV_G3D_CAP_FLOAT_MSAA = 8,
  IV_G3D_CAP_DEPTH_SAMPLE = 16,
  IV_G3D_CAP_DEPTH_RESOLVE_4X = 32,
  IV_G3D_CAP_BGRA8_TARGETS = 64
};
// Beside the bits above in the device's gpu3d_caps, and of no use to the app: it takes IV_OP_G3D_PIPELINE_LATE.
enum { IV_G3D_CAP_LATE_PIPELINES = 1 << 16 };
enum {
  IV_G3D_TARGET_FLOAT16 = 1,
  IV_G3D_TARGET_DEPTH = 2,
  IV_G3D_TARGET_MSAA_4X = 4,
  IV_G3D_TARGET_MIPMAPS = 8,
  IV_G3D_TARGET_DEPTH_ONLY = 16
};
enum {
  IV_G3D_PASS_FLAGS_MASK =
      IV_G3D_TARGET_FLOAT16 | IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MSAA_4X | IV_G3D_TARGET_MIPMAPS |
      IV_G3D_TARGET_DEPTH_ONLY
};

// Shared pure-C admission check for IV_OP_G3D_PASS.flags against runtime gpu3d_caps (used by both
// remote guest and remote device; mirrors ui::gpu3d and gpu3d_exec.h).
static inline int iv_gpu3d_target_flags_allowed(uint32_t flags, uint32_t caps) {
  if ((flags & ~(uint32_t)IV_G3D_PASS_FLAGS_MASK) != 0) return 0;
  if ((caps & (uint32_t)IV_G3D_CAP_SUPPORTED) == 0) return 0;
  if ((flags & (uint32_t)IV_G3D_TARGET_DEPTH_ONLY) != 0 &&
      ((flags & (uint32_t)(IV_G3D_TARGET_FLOAT16 | IV_G3D_TARGET_MSAA_4X | IV_G3D_TARGET_MIPMAPS)) != 0 ||
       (flags & (uint32_t)IV_G3D_TARGET_DEPTH) == 0 ||
       (caps & (uint32_t)IV_G3D_CAP_DEPTH_SAMPLE) == 0))
    return 0;
  if ((flags & (uint32_t)IV_G3D_TARGET_MSAA_4X) != 0 &&
      (caps & (uint32_t)IV_G3D_CAP_MSAA_4X) == 0)
    return 0;
  if ((flags & (uint32_t)IV_G3D_TARGET_FLOAT16) != 0 &&
      (caps & (uint32_t)IV_G3D_CAP_FLOAT_TARGETS) == 0)
    return 0;
  if ((flags & (uint32_t)IV_G3D_TARGET_FLOAT16) != 0 &&
      (flags & (uint32_t)IV_G3D_TARGET_MSAA_4X) != 0 &&
      (caps & (uint32_t)IV_G3D_CAP_FLOAT_MSAA) == 0)
    return 0;
  return 1;
}
enum {
  IV_OP_PROGRAM = 1,
  IV_OP_PROGRAM_DROP = 2,
  IV_OP_SHADER_RUN = 3,
  IV_OP_LAYER_DROP = 4,
  IV_OP_LAYER_RENDER = 5,
  IV_OP_MESH_DRAW = 6,
  IV_OP_G3D_BUFFER = 7,
  IV_OP_G3D_BUFFER_DROP = 8,
  IV_OP_G3D_SAMPLER = 9,
  IV_OP_G3D_SAMPLER_DROP = 10,
  IV_OP_G3D_PIPELINE = 11,
  IV_OP_G3D_PIPELINE_DROP = 12,
  IV_OP_G3D_PASS = 13,
  IV_OP_G3D_RESET = 14,
  IV_OP_LAYER_IMPORT = 15,
  // As IV_OP_G3D_PIPELINE, but not done once it is acknowledged: the device compiles it on another thread, and a later
  // report has one record of this op: IV_OP_G3D_PIPELINE_READY or an IV_OP_FAIL_G3D_OBJECT_*. (None if the pipeline was
  // dropped, defined again or reset meanwhile.) Until then a pass must not use it. Only for a device whose report has
  // IV_G3D_CAP_LATE_PIPELINES: another refuses the whole packet.
  IV_OP_G3D_PIPELINE_LATE = 16
};
static inline int iv_op_is_g3d(uint32_t kind) {
  return (kind >= IV_OP_G3D_BUFFER && kind <= IV_OP_G3D_RESET) || kind == IV_OP_G3D_PIPELINE_LATE;
}
// Shader languages carried by IV_OP_PROGRAM. Accepting IV_SHADER_LANG_HLSL widens the set of valid
// wire v2 packets; older decoders that do not recognize 2 reject the whole packet (iv_wire_inspect
// also rejects it and iv_wire_import_frames returns 0). IV_CAP_SHADER alone does not indicate which
// language the playback side accepts, so an embedder granting IV_CAP_SHADER to a Windows producer must
// ensure the playback device can execute HLSL programs (paired upgrade).
enum { IV_SHADER_LANG_MSL = 1, IV_SHADER_LANG_HLSL = 2 };
enum { IV_SHADER_FLAG_FLOAT16 = 1, IV_SHADER_FLAG_MIPMAPS = 2 };
enum { IV_IMPORT_FLAG_MIPMAPS = 1 };
enum { IV_MESH_FLAG_CLEAR = 1 };
enum { IV_G3D_OBJ_BUFFER = 1, IV_G3D_OBJ_SAMPLER = 2, IV_G3D_OBJ_PIPELINE = 3 };

// Op-level failure and diagnostic reasons carried in the opaque device report (iv_gpu_take_report).
// Report v3 header (56 bytes): {u32 version (3), u32 count, u32 flags, u32 gpu3d_caps,
//   u64 epoch, u64 instance, u64 ops_applied, u64 content_lost, u64 fail_total}.
// Report v3 record layout (16 bytes): {u32 reason, u32 seq_lo, u32 layer_id, u32 aux}.
// Program-class records put program_id in aux; layer-write records put target layer_id in layer_id
// and 0 in aux (except IV_OP_FAIL_LAYER_IMPORT, which puts the requested frame id in aux); 3D
// resource records put IV_G3D_OBJ_* in layer_id and object id in aux.
// All records carry the low 32 bits of the op's sequence number in seq_lo. fail_total counts every record ever made,
// IV_OP_G3D_PIPELINE_READY too: so the guest finds out that one was lost, whichever it was.
typedef enum {
  IV_OP_FAIL_COMPILE = 1,               // invalid UTF-8 or shader compile failed; old program removed
  IV_OP_FAIL_PROGRAM_LIMIT = 2,         // service reached IV_MAX_PROGRAMS
  IV_OP_FAIL_PROGRAM_MISSING = 3,       // SHADER_RUN referenced an unknown or failed program
  IV_OP_FAIL_LAYER_LIMIT = 4,           // persistent: service reached IV_MAX_LAYERS; existing target removed
  IV_OP_FAIL_LAYER_BUDGET = 5,          // persistent: service live bytes exceeded configured live_bytes (default IV_GPU_LIVE_BYTES); existing target removed
  IV_OP_FAIL_LAYER_PENDING = 6,         // transient: per-packet pending budget / scratch IV_LIMIT exceeded; existing target removed
  IV_OP_FAIL_LAYER_INTERNAL = 7,        // transient: device allocation, pipeline, or encode failure; existing target removed
  IV_OP_FAIL_LAYER_CONTENT = 8,         // transient: carrier validation or atlas_generation check failed; existing target removed
  IV_OP_FAIL_LAYER_INPUT_MISSING = 9,   // soft: op executed with stand-in / skipped missing input layer (target NOT removed)
  IV_OP_FAIL_G3D_OBJECT_CONTENT = 10,   // deterministic 3D resource failure (compile, descriptor, chunk order); old object removed, no reset
  IV_OP_FAIL_G3D_OBJECT_INTERNAL = 11,  // transient 3D resource failure (OOM, device lost, limit/budget mismatch); old object removed, throttled reset
  IV_OP_FAIL_LAYER_IMPORT = 12,         // soft; the frame was not lent in the carrying pass, its size differs from the op, or the texture cannot be used; target NOT removed; layer_id = target, aux = frame
  IV_OP_G3D_PIPELINE_READY = 13,        // no failure: the pipeline of an IV_OP_G3D_PIPELINE_LATE can be drawn with
} iv_op_fail_reason;

// Values are fixed: new results are appended. IV_DEVICE_LOST is returned only by a device service (iv_gpu.h).
// IV_BUSY: asked from within what it would change; nothing done, and nothing wrong with it asked again later.
typedef enum {
  IV_OK, IV_INVALID, IV_UNSUPPORTED, IV_LIMIT, IV_NO_SPACE, IV_STALE, IV_NEED_FULL, IV_DEVICE_LOST, IV_BUSY
} iv_result;

typedef struct {
  uint32_t x, y, width, height;
} iv_rect;

// A tightly packed patch to a resource in the surface's namespace. DROP has no rect or bytes.
typedef struct {
  uint32_t id, format;
  iv_rect rect;
  uint32_t length;
  const uint8_t *pixels;
} iv_update;

// Ordered GPU operation carried in wire v2 between instances and pixel runs.
typedef struct {
  uint32_t kind;
  union {
    struct {
      uint32_t id, lang, length;
      const char *source;  // UTF-8 without NUL; borrows packet bytes on decode
    } program;
    struct {
      uint32_t id;
    } program_drop;
    struct {
      uint32_t layer;
    } layer_drop;
    struct {
      uint32_t program, layer, width, height, flags;
      uint32_t inputs[IV_MAX_SHADER_INPUTS];
      uint32_t uniform_count;
      float uniforms[IV_MAX_SHADER_UNIFORMS];
    } shader_run;
    struct {
      uint32_t layer, width, height, atlas_generation, instance_count;
      float scale;                   // in (0, 16]; width / scale and height / scale at most 2^24
      const float *instances;        // structured input for iv_wire_encode (instance_count * IV_INSTANCE_FLOATS)
      const uint8_t *instances_wire; // borrowed unaligned wire bytes on iv_wire_op_read
    } layer_render;
    struct {
      uint32_t layer, width, height, flags;
      uint32_t vertex_count, index_count, command_count;
      const float *verts;            // structured input for iv_wire_encode (vertex_count * IV_MESH_VERT_FLOATS)
      const uint32_t *indices;       // structured input for iv_wire_encode (index_count)
      const float *cmds;             // structured input for iv_wire_encode (command_count * IV_MESH_CMD_FLOATS)
      const uint8_t *verts_wire;     // borrowed unaligned wire bytes on iv_wire_op_read
      const uint8_t *indices_wire;   // borrowed unaligned wire bytes on iv_wire_op_read
      const uint8_t *cmds_wire;      // borrowed unaligned wire bytes on iv_wire_op_read
    } mesh_draw;
    struct {
      uint32_t id, usage, total_length, offset, length;
      const uint8_t *data;           // structured input for iv_wire_encode
      const uint8_t *data_wire;      // borrowed wire bytes on iv_wire_op_read
    } g3d_buffer;
    struct {
      uint32_t id;
    } g3d_buffer_drop;
    struct {
      uint32_t id, wrap_s, wrap_t, mag_f, min_f, cmp_f;
    } g3d_sampler;
    struct {
      uint32_t id;
    } g3d_sampler_drop;
    struct {
      uint32_t id, length;
      const uint8_t *data;           // structured input for iv_wire_encode
      const uint8_t *data_wire;      // borrowed wire bytes on iv_wire_op_read
    } g3d_pipeline;
    struct {
      uint32_t id;
    } g3d_pipeline_drop;
    struct {
      uint32_t layer, width, height, flags, length;
      const uint8_t *data;           // structured input for iv_wire_encode
      const uint8_t *data_wire;      // borrowed wire bytes on iv_wire_op_read
    } g3d_pass;
    struct {
      uint32_t layer, frame, width, height, flags;
    } layer_import;
  } u;
} iv_op;

// Native descriptors only. No native object representation or address goes on the wire.
// A slot retires by (epoch, surface, slot, generation, serial), even on cancellation.
// Only actual presentation can satisfy ticket. A zero ticket requests no receipt.
typedef struct {
  uint32_t struct_size, abi_version, capabilities, flags;
  uint64_t epoch, generation, serial, base_serial, ticket;
  uint32_t surface, slot, atlas_generation;
  uint32_t width, height;
  float scale, origin_x, origin_y, logical_width, logical_height;
  float clear[4];
  uint32_t backdrop;
  uint32_t instance_count, damage_count, update_count;
  iv_rect damage[IV_MAX_DAMAGE];
  iv_update updates[IV_MAX_UPDATES];
  uint32_t op_count, ops_bytes;
  uint64_t ops_first_seq;   // 1-based monotonic seq of ops[0] when op_count > 0; 0 otherwise
  const iv_op *ops;         // structured input for iv_wire_encode (v2)
  const uint8_t *ops_wire;  // borrowed validated wire section from iv_wire_decode (v2)
} iv_frame;

// The receiver supplies the live binding and its last accepted base. Zero serial means cold.
// Zero abi_version defaults to IV_WIRE_V1.
typedef struct {
  uint64_t epoch, generation, serial;
  uint32_t surface, atlas_generation, capabilities, abi_version;
} iv_base;

// Buffers must be disjoint and stable during the call. Instances are expanded float32
// records (no retained group headers). Capacities for instances count floats, not bytes.
iv_result iv_wire_encode(const iv_frame *frame, const float *instances, size_t floats,
                         uint8_t *dst, size_t capacity, size_t *written);

// Set out->struct_size before decoding. On success pixels and ops_wire borrow immutable packet
// bytes. The receiver must resolve IDs and check the actual target and resource extents before
// use. A new epoch needs both FULL flags, fresh adaptive slots and the host's atlas_generation.
iv_result iv_wire_decode(const uint8_t *src, size_t length, const iv_base *base,
                         iv_frame *out, float *instances, size_t capacity);

// Validate wire packet structure (header, layout, damage, ops, updates, instances)
// without session base state, and populate `out` (set out->struct_size before calling).
// On success updates[i].pixels and ops_wire borrow immutable packet bytes; on error `out`
// is left unchanged.
iv_result iv_wire_inspect(const uint8_t *src, size_t length, iv_frame *out);

// Validate a single GPU op using the exact same rules as iv_wire_encode (assuming SHADER | LAYER | MESH | GPU3D | IMPORT).
iv_result iv_wire_op_check(const iv_op *op);

// Decode the next validated op from out->ops_wire[0..out->ops_bytes). Start with *offset = 0.
// Returns 1 when an op was decoded into *out, 0 at end of section or on invalid input.
int iv_wire_op_read(const uint8_t *ops_wire, size_t ops_bytes, size_t *offset, iv_op *out);

// The distinct frames named by the IV_OP_LAYER_IMPORT ops of a well-formed wire v2 packet, in order of first
// appearance: writes at most `capacity` of them and returns how many there are (it may exceed `capacity`).
// Structure only (the same checks iv_wire_decode makes on the packet, without a binding to compare it with);
// 0 for wire v1, a packet without ops, or a malformed one. An embedder calls it on each packet it is handed
// to learn which frames the pass that carries the packet must lend.
size_t iv_wire_import_frames(const uint8_t *packet, size_t length, uint32_t *frames, size_t capacity);

// Strict RFC 3629 UTF-8 validator shared by producers and replay devices.
int iv_wire_utf8_valid(const char *bytes, size_t len);

#ifdef __cplusplus
}
#endif
#endif
