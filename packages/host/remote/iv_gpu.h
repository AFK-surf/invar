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

// Device creation descriptor. Native objects are borrowed locally.
// Older embedders passing struct_size == offsetof(iv_gpu_device, gpu3d_api) are accepted
// with gpu3d_api == NULL (runtime 3D capability 0) and live_bytes == IV_GPU_LIVE_BYTES.
// Passing struct_size == offsetof(iv_gpu_device, live_bytes) or live_bytes == 0 defaults
// to IV_GPU_LIVE_BYTES (128 MiB). Non-zero live_bytes must be in
// [IV_GPU_LIVE_BYTES, IV_GPU_LIVE_BYTES_MAX] (128 MiB .. 1 GiB) or iv_gpu_create returns IV_INVALID.
typedef struct {
  uint32_t struct_size, abi_version, capabilities, backend;
  uint64_t epoch;
  union {
    struct { void *device, *queue; } metal;
    struct { void *device, *context; } d3d11;
  } native;
  const void *gpu3d_api;  // optional const mb_gpu3d_host_api *; checked via struct_size
  uint64_t live_bytes;    // optional (checked via struct_size); 0 = IV_GPU_LIVE_BYTES, else [IV_GPU_LIVE_BYTES, IV_GPU_LIVE_BYTES_MAX]
} iv_gpu_device;

typedef struct {
  uint32_t frame;
  void *texture;  // Metal: id<MTLTexture>
} iv_gpu_import;

typedef struct {
  uint32_t struct_size, backend, surface, slot, backdrop_id;
  union {
    struct { void *buffer, *target, *backdrop; } metal;
    struct { void *context, *target, *backdrop; } d3d11;
  } native;
  uint32_t import_count;          // optional (checked via struct_size): textures lent to this pass, at most IV_MAX_IMPORTS
  const iv_gpu_import *imports;
} iv_gpu_pass;

typedef struct {
  uint64_t epoch, generation, serial;
  uint32_t surface, slot;
} iv_gpu_lease;

// One service per process, called serially, serving a single guest (op sequence
// numbers are not shared across guests). Native objects are borrowed locally.
// The host owns queue order, retained command buffers, fences and presentation.
// Use a fresh epoch after a restart and a new generation on each rebind.
// Calling iv_gpu_bind with a newer generation on an already-bound surface rebinds
// it in place without clearing service-scoped GPU objects (use this on resize).
// Create off the frame thread: this builds the pipelines for the supplied device.
// Device loss (Direct3D 11: DXGI_ERROR_DEVICE_REMOVED or DXGI_ERROR_DEVICE_RESET from a call, or
// GetDeviceRemovedReason() != S_OK) is IV_DEVICE_LOST, distinct from IV_NEED_FULL: iv_gpu_create returns it for a
// device already removed, and once iv_gpu_encode returns it the service is lost for good: every later
// iv_gpu_encode returns it too, before the pass or packet is looked at further, once its arguments are well formed
// (a NULL gpu, pass, packet or out, a short struct_size or a slot past IV_SLOTS still IV_INVALID first, and another
// backend IV_UNSUPPORTED). The host then destroys the service (iv_gpu_destroy, allowed with leases
// outstanding), makes a new device, creates and binds a new service under a newer epoch, and restarts the guest
// with that epoch (iv_remote_restart) so it replays everything. IV_NEED_FULL alone keeps the device.
iv_result iv_gpu_create(const iv_gpu_device *device, iv_gpu **out);
// Runtime 3D capability bitmask supported by this device (0 if IV_CAP_GPU3D was not
// granted, gpu3d_api was NULL, or 3D executor initialization failed). Reports the
// subset of IV_G3D_CAP_* proven end-to-end over the remote channel (SUPPORTED,
// MSAA_4X, FLOAT_TARGETS, FLOAT_MSAA, BGRA8_TARGETS; DEPTH_SAMPLE and DEPTH_RESOLVE_4X
// stay masked because depth attachments are internal). Use this to populate
// iv_remote_sink.gpu3d_caps before the first report arrives.
uint32_t iv_gpu_gpu3d_caps(const iv_gpu *gpu);
iv_result iv_gpu_bind(iv_gpu *gpu, uint32_t surface, uint64_t generation);
iv_result iv_gpu_unbind(iv_gpu *gpu, uint32_t surface, uint64_t generation);

// Supply a tracked BGRA8Unorm 2D render target with shader reads enabled.
// Instances (points) and damage (pixels) are target-local. The host positions
// the result at the frame origin. An authorized backdrop is a sampled image
// with the frame's backdrop ID. Glyph page p starts at y = p * atlas side.
// The first image patch defines its extent. Drop before resizing. Each surface
// has at most IV_MAX_TEXTURES (512) replayable resources (atlases and images).
// IV_CAP_SHADER is off by default: enabling it authorizes the guest to compile
// and run guest-provided fragment shaders on the device GPU (which can occupy
// the GPU until command-buffer timeout; up to IV_MAX_COMPILE_PER_PACKET (4)
// new-source programs compile synchronously on the encode thread per packet).
// Grant IV_CAP_SHADER only to guests trusted to that extent. When IV_CAP_SHADER
// is granted, backdrop IDs must be <= IV_LAYER_TEX_BASE (disjoint from shader
// target layers), and shader inputs are restricted to 0 or target layers.
// Enabling IV_CAP_LAYER (requires IV_WIRE_V2 and IV_CAP_SHADER) additionally
// allows IV_OP_LAYER_RENDER, which renders an expanded instance batch (at most
// IV_MAX_LAYER_RENDER_BYTES = 2 MiB) into a service-scoped 8-bit BGRA target
// layer using the carrying packet's surface texture table (atlases and images)
// and stateless offscreen encoding (no window adaptive glass state); any content
// or atlas-generation mismatch skips only that op and reports
// IV_OP_FAIL_LAYER_CONTENT without failing the packet.
// Enabling IV_CAP_MESH (requires IV_WIRE_V2 and IV_CAP_SHADER) additionally
// allows IV_OP_MESH_DRAW, which renders a 2D indexed textured triangle mesh
// batch (at most IV_MAX_MESH_DRAW_BYTES = 2 MiB, 1..64 commands, sum of command
// index counts <= total index count) into a service-scoped 8-bit BGRA target
// layer (non-BGRA8 or mipmapped existing targets are rebuilt and cleared).
// Source textures are restricted to 0 or service-scoped target layers; missing
// source layers bind the 1x1 transparent stand-in texture (matching standalone
// Metal: shader_mode == 1 produces opaque white on transparent input) and do
// not fail the op, but emit a soft IV_OP_FAIL_LAYER_INPUT_MISSING record (reading
// a never-written layer is an application error and may trigger throttled resets).
// Target allocation, budget, pending, and internal failures across SHADER_RUN,
// LAYER_RENDER, MESH_DRAW, and LAYER_IMPORT remove the existing target, report unified
// IV_OP_FAIL_LAYER_* records with the op's sequence number, and do not fail the
// packet.
// Enabling IV_CAP_IMPORT (requires IV_WIRE_V2 and IV_CAP_SHADER) allows
// IV_OP_LAYER_IMPORT, which copies a lent embedder texture into a service-scoped
// 8-bit BGRA target layer. Embedder contract for IV_CAP_IMPORT:
// 1. Grant IV_CAP_IMPORT on both ends (requires IV_WIRE_V2 and IV_CAP_SHADER).
// 2. When a frame is ready, pass its process-unique immutable frame ID (in
//    1..2^31-1, as the app-side entry takes signed 32-bit Int and rejects <= 0)
//    and pixel dimensions to the app; do not mutate the texture until released.
// 3. Call iv_wire_import_frames on each packet and pass any still-held frames in
//    iv_gpu_pass.imports (distinct non-zero frame IDs, non-null textures, at most
//    IV_MAX_IMPORTS = 8; malformed import lists fail the whole pass with IV_INVALID).
// 4. Each lent texture must be on the same MTLDevice, 2D, BGRA8Unorm, sampleable,
//    tracked (not MTLHazardTrackingModeUntracked), premultiplied sRGB with top-left
//    origin, and must not alias the pass target, backdrop, or target layer. Ensure
//    prior writes are visible (already completed or synchronized on the pass command
//    buffer) and keep read access valid until the carrying pass's lease retires.
//    Missing, wrong-sized, or unusable textures are soft op failures
//    (IV_OP_FAIL_LAYER_IMPORT, aux = frame) and leave the target untouched.
// 5. Release a frame only after all app requests referencing that frame ID have
//    received on_done and notified the embedder via its own channel (a single
//    frame ID may be referenced by multiple requests), or after an embedder-chosen
//    timeout if the app does not respond.
// 6. After a device restart (new epoch), invalidate all previous frames.
// 7. Deliver device reports in order without loss after committing the command
//    buffer; if reports cannot be delivered, restart with a newer epoch.
// Shader programs (IV_MAX_PROGRAMS = 256) and target layers
// (IV_MAX_LAYERS = 256) are service-scoped (epoch-scoped), shared across bound
// surfaces, preserved across IV_FULL_RESOURCES and any surface bind/unbind
// sequence, and released only by IV_OP_PROGRAM_DROP / IV_OP_LAYER_DROP or
// iv_gpu_destroy. Ordered GPU ops are deduplicated and applied exactly once in
// sequence order by the device; no extra packet delivery ordering is required.
// Ops piggyback on frames: a truncated surface (whose packet could not carry
// the full unacknowledged window) reschedules itself on the next report, or via
// a 100 ms fallback timer backing off to 6.4 s if reports stop arriving; if the
// host accepts a packet without delivering it to the device, the protocol does
// not retransmit it on its own, relying on the host to later drive a full
// replay on that surface (as already required for frames) or a subsequent frame
// to carry the remaining unacknowledged prefix. Every command buffer for which iv_gpu_encode returns IV_OK
// must eventually be passed to iv_gpu_retire even if never committed, otherwise
// the uncommitted slot blocks subsequent encodes with IV_NO_SPACE.
// Surface textures (atlases and images) and shader target layers count toward the
// service-wide configured live_bytes limit (default IV_GPU_LIVE_BYTES = 128 MiB,
// up to IV_GPU_LIVE_BYTES_MAX = 1 GiB) by Metal allocatedSize across three ledgers,
// each capped at live_bytes: live resident resources, pending-retire resources
// (each resource counted once until its last referencing lease retires, including
// copy sources), and shared intermediates (including uploads, captures, blur and
// adaptive state). Because all three ledgers may be populated concurrently, peak
// unified-memory usage can reach ~2-3x the configured live_bytes (e.g. 2-3 GiB
// when configured to 1 GiB). Borrowed
// targets and backdrops are excluded. Never sample the target. Discard the buffer
// on error. Commit in encode order before the next encode, or cancel by retiring
// the unsubmitted buffer and replay both FULL flags on the next frame.
iv_result iv_gpu_encode(iv_gpu *gpu, const iv_gpu_pass *pass, const uint8_t *packet,
                        size_t length, iv_gpu_lease *out);

// Take the pending opaque GPU ops report (at most IV_REPORT_MAX = 8192 bytes;
// report v3: 56-byte header carrying runtime gpu3d_caps at offset 12 + 16-byte records)
// to forward in take order to the guest's iv_remote_ops_report. Call after iv_gpu_encode
// returns IV_OK (after committing the command buffer) and after each iv_gpu_retire. If capacity is
// at least IV_REPORT_HEADER_BYTES (56) but cannot hold all pending records,
// writes as many records as fit, sets IV_REPORT_FLAG_OVERFLOW, clears the
// pending backlog, and still advances ops_applied acknowledgment. Returns 0
// when nothing new is pending or capacity < IV_REPORT_HEADER_BYTES.
size_t iv_gpu_take_report(iv_gpu *gpu, uint8_t *dst, size_t capacity);

// Retire after GPU and consumer release, including hidden frames. Never a receipt.
// IV_NO_SPACE means still in use. A failed buffer needs a full replay.
iv_result iv_gpu_retire(iv_gpu *gpu, const iv_gpu_lease *lease);
int iv_gpu_settling(iv_gpu *gpu, uint32_t surface);
// IV_NO_SPACE while any lease is outstanding (the GPU may still read what it holds), unless the device is lost:
// then every outstanding lease is let go of with the targets and resources it holds, and the service is freed
// (IV_OK). Never retire a lease of a destroyed service.
iv_result iv_gpu_destroy(iv_gpu *gpu);

#ifdef __cplusplus
}
#endif
#endif
