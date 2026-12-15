#ifndef IV_WIRE_H
#define IV_WIRE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
  IV_WIRE_V1 = 1,
  IV_MAX_BYTES = 8 * 1024 * 1024,
  IV_MAX_INSTANCES = 24576,
  IV_MAX_DAMAGE = 64,
  IV_MAX_UPDATES = 256,
  IV_MAX_SIDE = 16384,
  IV_SLOTS = 3,
  IV_INSTANCE_FLOATS = 256 / sizeof(float)  // v1 fixes the expanded record at 256 bytes
};

enum { IV_FULL_FRAME = 1, IV_FULL_RESOURCES = 2 };
enum { IV_CAP_BACKDROP = 1 };
enum { IV_DROP = 0, IV_R8 = 1, IV_BGRA8_PREMUL = 2 };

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
} iv_frame;

// The receiver supplies the live binding and its last accepted base. Zero serial means cold.
typedef struct {
  uint64_t epoch, generation, serial;
  uint32_t surface, atlas_generation, capabilities;
} iv_base;

// Buffers must be disjoint and stable during the call. Instances are expanded float32
// records (no retained group headers). Capacities for instances count floats, not bytes.
iv_result iv_wire_encode(const iv_frame *frame, const float *instances, size_t floats,
                         uint8_t *dst, size_t capacity, size_t *written);

// Set out->struct_size before decoding. On success pixels borrow immutable packet bytes.
// The receiver must resolve IDs and check the actual target and resource extents before use.
// A new epoch needs both FULL flags, fresh adaptive slots and the host's atlas_generation.
iv_result iv_wire_decode(const uint8_t *src, size_t length, const iv_base *base,
                         iv_frame *out, float *instances, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
