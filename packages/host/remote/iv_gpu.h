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
// Passing struct_size == offsetof(iv_gpu_device, wake) or wake == NULL: no such call, all else the same.
typedef struct {
  uint32_t struct_size, abi_version, capabilities, backend;
  uint64_t epoch;
  union {
    struct { void *device, *queue; } metal;
    struct { void *device, *context; } d3d11;
  } native;
  const void *gpu3d_api;  // optional const mb_gpu3d_host_api *; checked via struct_size
  uint64_t live_bytes;    // optional (checked via struct_size); 0 = IV_GPU_LIVE_BYTES, else [IV_GPU_LIVE_BYTES, IV_GPU_LIVE_BYTES_MAX]
  // Optional (read only when struct_size covers both): called with wake_ctx when a 3D pipeline of
  // IV_OP_G3D_PIPELINE_LATE has compiled, or failed to: iv_gpu_take_report has something to say then.
  //  - It comes on any thread, one call at a time, and also on the calling thread within a call of this service.
  //  - It may not call the service: every function here refuses that (IV_BUSY, or 0), doing nothing (iv_gpu_gpu3d_caps
  //    alone answers). It may not wait for the thread that calls the service either. So it only has that thread, later,
  //    take a report (once the frame encoded last is committed) and forward it.
  //  - iv_gpu_destroy waits for a call under way; none comes after it.
  // Without it, the report with the result is the one taken with the next frame: the guest asks for one every 100 to
  // 400 ms while a pipeline compiles.
  void (*wake)(void *ctx);
  void *wake_ctx;
} iv_gpu_device;

typedef struct {
  uint32_t frame;
  void *texture;  // Metal: id<MTLTexture>; Direct3D 11: ID3D11Texture2D *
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
// Direct3D 11 wire v2 (IV_CAP_SHADER with HLSL, IV_CAP_LAYER, IV_CAP_MESH, IV_CAP_GPU3D, IV_CAP_IMPORT)
// commits ops sequentially onto the immediate context as each op runs rather than rolling them back when the carrying
// frame fails, and content_lost is always 0. Host contract for Direct3D 11 wire v2:
// 1. Call iv_gpu_take_report after every iv_gpu_encode (whether it returns IV_OK or IV_LIMIT / IV_NO_SPACE /
//    IV_NEED_FULL; skip only IV_DEVICE_LOST, which destroys and recreates the service) and after each iv_gpu_retire.
//    Deliver taken reports in take order to iv_remote_ops_report on the producer's tick thread, never re-entrantly
//    from the producer's packet callback.
// 2. When iv_gpu_encode fails, there is no device lease. Deliver iv_remote_retire(..., IV_CANCELED) first and then
//    the report taken from that call with no intervening producer tick, so the producer replays a full frame
//    (IV_FULL_FRAME | IV_FULL_RESOURCES) instead of an incremental frame based on the failed one.
// 3. Reports are epoch-scoped: after replacing the device under a newer epoch, stop forwarding reports from the old
//    epoch (the producer also discards them).
// 4. Deliver every taken report without loss; if a report cannot be delivered, restart with a newer epoch.
iv_result iv_gpu_create(const iv_gpu_device *device, iv_gpu **out);
// Runtime 3D capability bitmask supported by this device (0 if IV_CAP_GPU3D was not
// granted, gpu3d_api was NULL, or 3D executor initialization failed). Reports the
// subset of IV_G3D_CAP_* proven end-to-end over the remote channel (SUPPORTED,
// MSAA_4X, FLOAT_TARGETS, FLOAT_MSAA, BGRA8_TARGETS; DEPTH_SAMPLE and DEPTH_RESOLVE_4X
// stay masked because depth attachments are internal), and IV_G3D_CAP_LATE_PIPELINES, a
// fact about the device rather than of drawing: gpu3d_api compiles on other threads (its
// pipelines_job functions), so the guest may send IV_OP_G3D_PIPELINE_LATE. Use this to populate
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
// The op's logical size (width / scale by height / scale) is held to the same
// 2^24 bound as other logical coordinates: once the op's other checks pass,
// the wire codec rejects one beyond it (IV_INVALID) when encoding and when
// parsing, so a device never replays one.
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
// 4. Every lent texture holds premultiplied sRGB pixels with a top-left origin
//    and must not alias the pass target, the backdrop, or the target layer.
//    Missing or wrong-sized textures, and textures the device's source checks
//    reject, are soft op failures (IV_OP_FAIL_LAYER_IMPORT, aux = frame) and
//    leave the target untouched.
//    Metal: the texture is on the same MTLDevice, 2D, BGRA8Unorm, sampleable,
//    and tracked (not MTLHazardTrackingModeUntracked). Ensure prior writes are
//    visible (already completed or synchronized on the pass command buffer) and
//    keep read access valid until the carrying pass's lease retires.
//    Direct3D 11: the texture is a COM pointer that answers QueryInterface for
//    ID3D11Texture2D, created on the service's device, DXGI_FORMAT_B8G8R8A8_UNORM
//    exactly (its sRGB and typeless forms are refused), single-sample, with
//    ArraySize == 1 and the op's width and height at mip level 0 (further levels
//    are ignored), and without D3D11_RESOURCE_MISC_GUARDED,
//    D3D11_RESOURCE_MISC_RESTRICTED_CONTENT, D3D11_RESOURCE_MISC_HW_PROTECTED or
//    D3D11_RESOURCE_MISC_TILED; no bind flag is required. Those are the
//    conditions the service checks, and a texture failing one is the soft failure
//    above. The embedder guarantees the rest: the whole of level 0 can be read by
//    a copy on the service's immediate context when iv_gpu_encode is called (for
//    example, the texture is not mapped), and every earlier write to it is
//    already visible to that context. Aliasing is detected by COM identity only:
//    a texture that reaches the storage of the pass target, the backdrop, or the
//    target layer through another object (for example a second open of the same
//    shared handle) is not detected and must not be lent. The copy is issued in
//    op order during iv_gpu_encode (CopySubresourceRegion of level 0, then
//    GenerateMips when the target layer has more than one level), and the service
//    holds no reference to the lent texture once iv_gpu_encode returns; point 5
//    still decides when a frame may be released. An import whose copy was issued
//    remains applied if a later stage of the carrying frame fails without device
//    loss. Follow the Direct3D 11 report delivery rules above. An acknowledgement
//    does not signal GPU completion. The service takes no keyed mutex and does
//    not flush; an embedder lending a texture shared with another device
//    synchronizes access to it itself.
// 5. Release a frame only after all app requests referencing that frame ID have
//    received on_done and notified the embedder via its own channel (a single
//    frame ID may be referenced by multiple requests), or after an embedder-chosen
//    timeout if the app does not respond.
// 6. After a device restart (new epoch), invalidate all previous frames.
// 7. Deliver device reports in order without loss; if reports cannot be
//    delivered, restart with a newer epoch. Metal: commit the pass command buffer
//    before taking a report that acknowledges its ops. Direct3D 11: follow the
//    host contract above, which also takes a report after a failed iv_gpu_encode
//    unless it returned IV_DEVICE_LOST.
// Shader programs (IV_MAX_PROGRAMS = 256) and target layers
// (IV_MAX_LAYERS = 256) are service-scoped (epoch-scoped), shared across bound
// surfaces, and preserved across IV_FULL_RESOURCES and any surface bind/unbind
// sequence; existing entries can be removed by IV_OP_PROGRAM_DROP /
// IV_OP_LAYER_DROP, iv_gpu_destroy, a failed compile or a hard layer failure,
// or replaced by a successful later definition or layer rebuild. A removed or
// replaced layer texture stays alive while any lease still holds it. Ordered
// GPU ops are deduplicated and applied exactly once in sequence order by the
// device; no extra packet delivery ordering is required.
// Ops piggyback on frames: a truncated surface (whose packet could not carry
// the full unacknowledged window) reschedules itself on the next report, or via
// a 100 ms fallback timer backing off to 6.4 s if reports stop arriving; if the
// host accepts a packet without delivering it to the device, the protocol does
// not retransmit it on its own, relying on the host to later drive a full
// replay on that surface (as already required for frames) or a subsequent frame
// to carry the remaining unacknowledged prefix. Retire every lease returned by
// iv_gpu_encode, including Metal leases for uncommitted command buffers.
// Outstanding Direct3D 11 leases may also be released by destroying a lost
// service. An outstanding lease prevents reuse of its surface slot or render
// target (IV_NO_SPACE). On Metal, an uncommitted leased command buffer also
// blocks later encodes.
// Surface textures (atlases and images) and shader target layers count toward the
// service-wide configured live_bytes limit (default IV_GPU_LIVE_BYTES = 128 MiB,
// up to IV_GPU_LIVE_BYTES_MAX = 1 GiB) by Metal allocatedSize across three ledgers,
// each capped at live_bytes: live resident resources, pending-retire resources
// (each resource counted once until its last referencing lease retires, including
// copy sources), and shared intermediates (including uploads, captures, blur and
// adaptive state). Because all three ledgers may be populated concurrently, peak
// unified-memory usage can reach ~2-3x the configured live_bytes (e.g. 2-3 GiB
// when configured to 1 GiB). Borrowed
// targets and backdrops are excluded. Never sample the target. On Direct3D 11,
// target layer bytes are estimated from the full mip chain (no allocated-size
// query is available, and mesh target bytes are estimated as w * h * 4 without a
// post-allocation size recheck), and the dynamic offscreen layer instance vertex
// buffer as well as the per-service dynamic mesh vertex and index buffers
// (WRITE_DISCARD, each growing up to IV_MAX_MESH_DRAW_BYTES held by the service;
// the driver may still retain in-flight backing storage under WRITE_DISCARD) are
// outside live_bytes, matching the scene instance vertex buffer, so Direct3D 11
// does not fail IV_OP_MESH_DRAW with IV_OP_FAIL_LAYER_PENDING for mesh buffer
// bytes or take a post-commit buffer lease. Direct3D 11 has no mesh
// render-encoder creation step, so there is no IV_NEED_FULL exit: after
// submitting the draw it checks for device loss (IV_DEVICE_LOST), and the op
// can still report IV_OP_FAIL_LAYER_INPUT_MISSING. Direct3D 11 mesh
// pipeline readiness is per-service: the first IV_OP_MESH_DRAW on a service may
// synchronously compile the two mesh shaders, and a non-device-lost pipeline
// creation failure persists for the lifetime of that service (subsequent
// IV_OP_MESH_DRAW ops report IV_OP_FAIL_LAYER_INTERNAL until a new service /
// epoch is created). When reusing an existing target layer, Direct3D 11 does not clear it
// before SHADER_RUN (unwritten pixels retain prior contents), whereas Metal
// leaves them undefined; callers must treat unwritten pixels as undefined. On
// Direct3D 11, failure to allocate an intermediate texture during LAYER_RENDER,
// including a glass capture cache texture, fails the op and removes any
// existing target layer unless the device is lost. The op reports
// IV_OP_FAIL_LAYER_PENDING when a live_bytes refusal is the first failure in
// its pass. On Metal, discard the command buffer on error, and commit in encode
// order before the next encode (or cancel by retiring the unsubmitted buffer
// and replay both FULL flags on the next frame). On Direct3D 11 there is no
// cancellable command buffer: follow the wire v2 host contract on
// iv_gpu_create above. After IV_DEVICE_LOST, replace the service under a newer
// epoch and forward no report from the old one. For other encode failures,
// cancel the producer lease before forwarding any report from that call, with
// no producer tick in between.
// On Direct3D 11, IV_CAP_GPU3D (requires IV_WIRE_V2 | IV_CAP_SHADER | IV_CAP_LAYER)
// has the following differences from Metal: (1) 3D ops take effect in sequence and
// draws are submitted to the immediate context, with no rollback on carrying-frame
// failure; destroys are immediate (D3D11 retains in-flight referenced objects), so
// there is no pending-destroy-bytes stall; (2) when a 3D create or draw executed
// during iv_gpu_encode observes device loss (-2 or GetDeviceRemovedReason() != S_OK),
// iv_gpu_encode returns IV_DEVICE_LOST with no failure record for that op (adopt and
// capability queries instead degrade runtime gpu3d_caps to 0); (3) depth attachments
// use D24S8 rather than Depth32Float (using the same RT attachment byte formula); (4)
// at most IV_MAX_G3D_BUFFERS concurrent chunked buffer uploads may be staged at once
// (an excess first chunk reports IV_OP_FAIL_G3D_OBJECT_INTERNAL); (5) uniform buffers
// larger than 64 KiB (D3D11 constant buffer limit) are rejected before calling the
// host API with IV_OP_FAIL_G3D_OBJECT_CONTENT, and that CONTENT record does not
// itself request a reset, while other failures follow Metal's classification ({-4,
// -5, -6} CONTENT, others INTERNAL); (6) runtime 3D depends on gpu3d_api adopting the
// host device: the pion_gpu_host_api_v1() table adopts only a device that was not
// created with D3D11_CREATE_DEVICE_SINGLETHREADED and exposes the Direct3D 11.1
// interfaces (ID3D11Device1 / ID3D11DeviceContext1; feature level 10_0 is enough);
// when adoption fails or gpu3d_api is NULL, iv_gpu_gpu3d_caps returns 0, and MSAA_4X
// additionally requires BGRA8 4x MSAA quality levels > 0; (7) pipeline shaders are
// compiled by the host-supplied gpu3d_api under the same per-packet compile quota as
// Metal.
// On both, that quota (2) and the wait are IV_OP_G3D_PIPELINE's alone. IV_OP_G3D_PIPELINE_LATE is applied by handing
// the pipeline to another thread, up to 256 at once (one more is IV_OP_FAIL_G3D_OBJECT_INTERNAL), and iv_gpu_encode goes
// on: packets are applied as ever while it compiles, 3D passes with other pipelines too. Dropping it, resetting 3D or
// destroying the service waits for no compiler. A device lost meanwhile is no failure of the pipeline: the next
// iv_gpu_encode returns IV_DEVICE_LOST.
iv_result iv_gpu_encode(iv_gpu *gpu, const iv_gpu_pass *pass, const uint8_t *packet,
                        size_t length, iv_gpu_lease *out);

// Take the pending opaque GPU ops report (at most IV_REPORT_MAX = 8192 bytes;
// report v3: 56-byte header carrying runtime gpu3d_caps at offset 12 + 16-byte records)
// to forward in take order to the guest's iv_remote_ops_report. Call after iv_gpu_encode
// returns IV_OK (after committing the command buffer) and after each iv_gpu_retire; on
// Direct3D 11, also call after a failed iv_gpu_encode (any non-IV_DEVICE_LOST error) as
// required by the Direct3D 11 wire v2 host contract above. If capacity is
// at least IV_REPORT_HEADER_BYTES (56) but cannot hold all pending records,
// writes as many records as fit, sets IV_REPORT_FLAG_OVERFLOW, clears the
// pending backlog, and still advances ops_applied acknowledgment. Returns 0
// when nothing new is pending or capacity < IV_REPORT_HEADER_BYTES (without consuming).
// This is also where a pipeline compiled on another thread gets into use, so call it as well when iv_gpu_device.wake
// asks for it. On Metal nothing is taken in while a command buffer of iv_gpu_encode is neither committed nor given back:
// the result comes with the report after that.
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
