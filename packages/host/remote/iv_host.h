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

// Zero-side-effect resource queries and stack-allocated simulation snapshot.
// Never call mb_host_atlas_generation() or mutate host state.
typedef struct {
  unsigned live_images;
  unsigned tombstones;
  unsigned pending_drops;
  size_t image_bytes;
  int replay;
  int packet_full;
} iv_host_res;

typedef struct {
  uint32_t id;
  uint32_t bytes;
  uint32_t dirty_bytes;
  uint8_t has_pixels;
  uint8_t drop;
  uint8_t sent;
  uint8_t dirty;
} iv_host_sim_image;

typedef struct {
  iv_host_sim_image images[IV_MAX_UPDATES];
  uint32_t abi_version;
  uint32_t tile_count;
  uint32_t dirty_tile_count;
  size_t tile_bytes;
  size_t dirty_tile_bytes;
  size_t tile_full_wire_bytes;
  uint32_t image_count;
  size_t image_bytes;
  int replay;
  int begun_full;
  uint16_t extra_unbinds;
} iv_host_sim;

void iv_host_resources(const iv_host *host, iv_host_res *out);
int iv_host_image_has_pixels(const iv_host *host, uint32_t id);
int iv_host_image_has_tombstone(const iv_host *host, uint32_t id);
int iv_host_image_clean_sent(const iv_host *host, uint32_t id);
int iv_host_image_needs_drop(const iv_host *host, uint32_t id);
int iv_host_is_drawing(const iv_host *host);
int iv_host_atlas_blocked(const iv_host *host);

void iv_host_sim_init(iv_host_sim *sim, const iv_host *host, uint16_t extra_unbinds);
void iv_host_sim_resources(const iv_host_sim *sim, iv_host_res *out);
int iv_host_sim_has_pixels(const iv_host_sim *sim, uint32_t id);
int iv_host_sim_has_tombstone(const iv_host_sim *sim, uint32_t id);
int iv_host_sim_clean_sent(const iv_host_sim *sim, uint32_t id);
int iv_host_sim_needs_drop(const iv_host_sim *sim, uint32_t id);
int iv_host_sim_fits_replay(const iv_host_sim *sim, size_t extra);
iv_result iv_host_sim_drop(iv_host_sim *sim, uint32_t id);
// Whole-image bind / drop simulation only (not partial patches or in-place
// resize of an existing live image).
iv_result iv_host_sim_bind(iv_host_sim *sim, uint32_t id, uint32_t bytes);
void iv_host_sim_drain_drops(iv_host_sim *sim);
iv_result iv_host_sim_encode(const iv_host_sim *sim, uint32_t damage_count, uint32_t instance_count,
                             size_t ops_wire_bytes);
// Strict delta-only encode check: returns IV_OK only when !sim->begun_full &&
// !sim->replay and the delta packet fits within IV_MAX_BYTES without falling
// back to a FULL frame.
iv_result iv_host_sim_encode_delta(const iv_host_sim *sim, uint32_t damage_count, uint32_t instance_count,
                                   size_t ops_wire_bytes);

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
