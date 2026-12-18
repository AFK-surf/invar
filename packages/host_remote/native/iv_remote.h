#ifndef IV_REMOTE_H
#define IV_REMOTE_H

#include "../../host/remote/iv_mac.h"

#ifdef __cplusplus
extern "C" {
#endif

// All calls on the main thread. Copy the packet and lease before returning
// nonzero. A zero return cancels the submission. Schedule a later tick on
// wake. Callbacks must not reenter the host.
typedef struct {
  uint32_t struct_size, abi_version;
  void *context;
  void (*wake)(void *);
  int (*packet)(void *, const iv_gpu_lease *, const uint8_t *, size_t);
  int (*hit)(void *, int id, double x, double y);
  uint32_t capabilities;  // optional (checked via struct_size); older sinks default to 0
} iv_remote_sink;

enum {
  IV_DIAG_SLOT_STARVATION = 1, // detail = IV_SLOTS, elapsed_ms since demand stalled
  IV_DIAG_ENCODE_FAILED = 2,   // detail = iv_result, including packet rejection
  IV_DIAG_IMAGE_FAILED = 3,    // detail = iv_result from image binding or eviction
};
typedef void (*iv_remote_diag_fn)(void *context, int id, int kind, int detail, double elapsed_ms);

#pragma GCC visibility push(default)
// Optional process-wide observer. Pass NULL to unregister. Do not reenter.
void iv_remote_set_diagnostic(iv_remote_diag_fn callback, void *context);
iv_result iv_remote_configure(const iv_remote_sink *sink, uint64_t epoch);
int iv_remote_attach(void *parent, const char *label, int clear);
void iv_remote_detach(int id);
iv_result iv_remote_restart(uint64_t epoch);
iv_result iv_remote_resize(int id, double width, double height, double scale);
// Layout and input stay in window points. A null target selects the whole
// view. Target outsets expand before pixel alignment. Its scale may be zero
// (inherit) or must match scale. Position the result at the packet origin.
iv_result iv_remote_resize_with_target(int id, double layout_w, double layout_h, double scale,
                                       const iv_bounds *target);
void *iv_remote_view(int id);
// Opt in per surface. The first responder handles editing shortcuts during
// text input. Other Command equivalents report the hardware key and modifier
// bits (Shift 1, Control 2, Option 4, Command 8) and continue to AppKit.
// NULL or detach clears the callback. Do not reenter the host.
void iv_remote_set_unhandled_key(int id, iv_mac_unhandled_key_fn callback);
void iv_remote_flags(int id, int flags);
iv_result iv_remote_tick(double monotonic_ms);
void iv_remote_invalidate(int id);
void iv_remote_abort(int id);
uint64_t iv_remote_request(int id);
void iv_remote_cancel(int id, uint64_t ticket);
// Report only actual visible presentation. A copied lease may be presented
// after IV_RELEASED (up to 64 outstanding scanout frames per surface).
void iv_remote_presented(const iv_gpu_lease *lease);
uint64_t iv_remote_take(int id);
// Return the encoding slot as soon as GPU encoding/submission is complete.
// The compositor owns its scanout/overlay texture independently. IV_RELEASED
// alone earns no receipt. Use IV_HIDDEN for unseen and IV_CANCELED for failed work.
void iv_remote_retire(const iv_gpu_lease *lease, int outcome);
// Main thread only. Deliver an opaque GPU ops report taken from the device's
// iv_gpu_take_report in take order. Reports may be delayed or dropped, but not
// reordered. Failure records do not carry an object generation, so rapid ID
// reuse right after destruction could attribute a late report to the new object
// (the UI layer allocates IDs monotonically with wraparound and does not
// immediately reuse them). When the unacknowledged op window is full,
// shader_create / shader_run / layer_render / mesh_draw_batch return false
// transiently and may be retried on a later frame; IV_CAP_MESH (requires
// IV_WIRE_V2 and IV_CAP_SHADER) enables mesh_supported() and IV_OP_MESH_DRAW
// (<= 2 MiB, 1..64 commands, layer-only sources; device failures mark the
// target layer rejected without triggering LAYER_RENDER cooldown/reset).
// Each uncovered LAYER_RENDER failure event enters
// an exponential cooldown (2 s -> 64 s) and emits one OUTSIDE_GPU_RESET(0)
// (ops already queued before that event do not re-trigger reset or backoff).
// Only the first event after a quiet period of >= 2 * cooldown allows early
// unblock on LAYER_DROP ack, so persistent failures cause at most two
// back-to-back events before exponential backoff; successful LAYER_RENDER acks
// do not reset cooldown.
void iv_remote_ops_report(const uint8_t *bytes, size_t length);
// Main-thread test probe for fallback wakes independent of other UI activity.
uint64_t iv_remote_owed_timer_fires_for_test(void);
#pragma GCC visibility pop

#ifdef __cplusplus
}
#endif
#endif
