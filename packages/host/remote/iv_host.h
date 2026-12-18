#ifndef IV_HOST_H
#define IV_HOST_H

#include "iv_gpu.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct iv_host iv_host;
typedef struct {
  float x, y, width, height;
  float left, top, right, bottom, scale;
} iv_bounds;

enum { IV_RELEASED, IV_HIDDEN, IV_CANCELED };

// Main thread only. A larger process epoch invalidates every old binding.
// Rebinding a surface in the same epoch preserves an earned, untaken receipt.
// Use a new generation and discard old mappings at disconnect.
iv_result iv_host_create(uint64_t epoch, uint32_t surface, uint64_t generation, iv_host **out);
iv_result iv_host_set_abi(iv_host *host, uint32_t abi_version, uint32_t capabilities);
iv_result iv_host_bind(iv_host *host, uint64_t epoch, uint64_t generation);
void iv_host_destroy(iv_host *host);

// Bounds and sampling outsets are in points. Draw relative to the returned
// pixel-aligned origin. Damage is target-local in pixels. One open frame per
// process. Begin before shaping. Set clear, instance_count, damage and backdrop.
// Retry an encode failure or abort. A refused atlas upload is terminal for
// this draw: encode returns IV_LIMIT and closes it. Begin again and reshape.
// Keep packet storage immutable until release.
iv_result iv_host_begin(iv_host *host, uint32_t slot, const iv_bounds *bounds, iv_frame *frame);
iv_result iv_host_encode(iv_host *host, const iv_frame *frame, const float *instances, size_t floats,
                         uint8_t *packet, size_t capacity, size_t *written, iv_gpu_lease *lease);
void iv_host_abort(iv_host *host);
int iv_host_atlas_refused(void);

// CPU BGRA8 premultiplied patches. The first defines the extent, drop before
// resizing. Admission reserves a v1 full replay of live images and atlas tiles.
// Leave room for the scene too: encode checks the actual expanded instances.
iv_result iv_host_image(iv_host *host, const iv_update *update);

// Retire the encoding lease as soon as GPU encoding/submission has finished
// consuming the packet. This returns one of IV_SLOTS. The compositor manages
// overlay texture reads and scanout separately, even if they outlive the lease.
//
// Signal presented only for actual visible presentation, before retiring that
// lease (stale notifications are ignored). It reserves no slot. Take the earned
// receipt once from the UI event loop, even after retirement. GPU completion
// and retirement alone earn nothing. Use IV_HIDDEN for unseen frames, or
// IV_CANCELED for failed/discarded submissions and discard dependent deltas.
// Both return the slot and leave an unfulfilled ticket wanted.
uint64_t iv_host_request(iv_host *host);
void iv_host_cancel(iv_host *host, uint64_t ticket);
void iv_host_presented(iv_host *host, const iv_gpu_lease *lease);
uint64_t iv_host_take(iv_host *host);
void iv_host_retire(iv_host *host, const iv_gpu_lease *lease, int outcome);

#ifdef __cplusplus
}
#endif
#endif
