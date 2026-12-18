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
  // Service-wide device live resource cap (128 MiB).
  IV_GPU_LIVE_BYTES = 128 * 1024 * 1024,
  IV_MAX_SHADER_SOURCE = 256 * 1024,
  IV_MAX_SHADER_UNIFORMS = 64,
  IV_MAX_SHADER_INPUTS = 4,
  IV_LAYER_TEX_BASE = 12582912,
  IV_MAX_SIDE = 16384,
  IV_SLOTS = 3,
  IV_REPORT_MAX = 4096,
  IV_REPORT_V1 = 1,
  IV_INSTANCE_FLOATS = 256 / sizeof(float)  // v1/v2 fix the expanded record at 256 bytes
};

enum { IV_FULL_FRAME = 1, IV_FULL_RESOURCES = 2 };
enum { IV_CAP_BACKDROP = 1, IV_CAP_SHADER = 2 };
enum { IV_DROP = 0, IV_R8 = 1, IV_BGRA8_PREMUL = 2 };
enum { IV_OP_PROGRAM = 1, IV_OP_PROGRAM_DROP = 2, IV_OP_SHADER_RUN = 3, IV_OP_LAYER_DROP = 4 };
enum { IV_SHADER_LANG_MSL = 1 };
enum { IV_SHADER_FLAG_FLOAT16 = 1, IV_SHADER_FLAG_MIPMAPS = 2 };

// Op-level failure reasons carried in the opaque device report (iv_gpu_take_report).
typedef enum {
  IV_OP_FAIL_COMPILE = 1,          // invalid UTF-8 or shader compile failed; old program removed
  IV_OP_FAIL_PROGRAM_LIMIT = 2,    // service reached IV_MAX_PROGRAMS
  IV_OP_FAIL_PROGRAM_MISSING = 3,  // SHADER_RUN referenced an unknown or failed program
  IV_OP_FAIL_LAYER_LIMIT = 4,      // service reached IV_MAX_LAYERS; existing layer removed
  IV_OP_FAIL_LAYER_BUDGET = 5,     // service live bytes exceeded IV_GPU_LIVE_BYTES; existing layer removed
  IV_OP_FAIL_PENDING_BUDGET = 6,   // per-packet pending budget exceeded; existing layer removed
  IV_OP_FAIL_INTERNAL = 7,         // device allocation or pipeline creation failed; existing layer removed
} iv_op_fail_reason;

typedef enum {
  IV_OK, IV_INVALID, IV_UNSUPPORTED, IV_LIMIT, IV_NO_SPACE, IV_STALE, IV_NEED_FULL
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

// Validate a single GPU op using the exact same rules as iv_wire_encode (assuming IV_CAP_SHADER).
iv_result iv_wire_op_check(const iv_op *op);

// Decode the next validated op from out->ops_wire[0..out->ops_bytes). Start with *offset = 0.
// Returns 1 when an op was decoded into *out, 0 at end of section or on invalid input.
int iv_wire_op_read(const uint8_t *ops_wire, size_t ops_bytes, size_t *offset, iv_op *out);

#ifdef __cplusplus
}
#endif
#endif
