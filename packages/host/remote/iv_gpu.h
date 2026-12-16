#ifndef IV_GPU_H
#define IV_GPU_H

#include "../wire/iv_wire.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct iv_gpu iv_gpu;
enum { IV_GPU_METAL = 1, IV_GPU_D3D11 = 2 };
#define IV_ATLAS_MASK UINT32_C(0x80000000)
#define IV_ATLAS_COLOR UINT32_C(0x80000001)

typedef struct {
  uint32_t struct_size, abi_version, capabilities, backend;
  uint64_t epoch;
  union {
    struct { void *device, *queue; } metal;
    struct { void *device, *context; } d3d11;
  } native;
} iv_gpu_device;

typedef struct {
  uint32_t struct_size, backend, surface, slot, backdrop_id;
  union {
    struct { void *buffer, *target, *backdrop; } metal;
    struct { void *context, *target, *backdrop; } d3d11;
  } native;
} iv_gpu_pass;

typedef struct {
  uint64_t epoch, generation, serial;
  uint32_t surface, slot;
} iv_gpu_lease;

// One service per process, called serially. Native objects are borrowed locally.
// The host owns queue order, retained command buffers, fences and presentation.
// Use a fresh epoch after a restart and a new generation on each rebind.
// Create off the frame thread: this builds the pipelines for the supplied device.
iv_result iv_gpu_create(const iv_gpu_device *device, iv_gpu **out);
iv_result iv_gpu_bind(iv_gpu *gpu, uint32_t surface, uint64_t generation);
iv_result iv_gpu_unbind(iv_gpu *gpu, uint32_t surface, uint64_t generation);

// Supply a tracked BGRA8Unorm 2D render target with shader reads enabled.
// Instances (points) and damage (pixels) are target-local. The host positions
// the result at the frame origin. An authorized backdrop is a sampled image
// with the frame's backdrop ID. Glyph page p starts at y = p * atlas side.
// The first image patch defines its extent. Drop before resizing. Each surface
// has at most 512 resources. Service-wide limits by Metal allocatedSize:
// 128 MiB live resources, 128 MiB pending (each resource counted once until
// its last referencing lease retires, including copy sources), and 128 MiB
// shared intermediates (including uploads, captures, blur and adaptive state). Borrowed
// targets and backdrops are excluded. Never sample the target. Discard the buffer
// on error. Commit in encode order before the next encode, or cancel by retiring
// the unsubmitted buffer and replay both FULL flags on the next frame.
iv_result iv_gpu_encode(iv_gpu *gpu, const iv_gpu_pass *pass, const uint8_t *packet,
                        size_t length, iv_gpu_lease *out);

// Retire after GPU and consumer release, including hidden frames. Never a receipt.
// IV_NO_SPACE means still in use. A failed buffer needs a full replay.
iv_result iv_gpu_retire(iv_gpu *gpu, const iv_gpu_lease *lease);
int iv_gpu_settling(iv_gpu *gpu, uint32_t surface);
iv_result iv_gpu_destroy(iv_gpu *gpu);

#ifdef __cplusplus
}
#endif
#endif
