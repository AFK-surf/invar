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
  uint32_t gpu3d_caps;    // optional (checked via struct_size); initial runtime 3D caps (IV_G3D_CAP_*) before first report; updated before entry flush on each report v3
  // Optional (checked via struct_size); 0 = IV_GPU_LIVE_BYTES (128 MiB), else
  // [IV_GPU_LIVE_BYTES, IV_GPU_LIVE_BYTES_MAX] (1 GiB); out-of-range returns IV_INVALID.
  // Must match iv_gpu_device.live_bytes (device does not advertise its budget;
  // guest > device fails with IV_OP_FAIL_LAYER_BUDGET and 2s->64s backoff without converging;
  // guest < device rejects locally with 0 and leaves device headroom unused).
  uint64_t live_bytes;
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
// Reconfiguring with IV_CAP_IMPORT after any op has been sent in the current
// epoch requires a strictly newer epoch (otherwise IV_STALE) so delayed reports
// from the prior configuration cannot acknowledge newly numbered ops.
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
// bits (Shift 1, Control 2, Option 4, Command 8):
// - iv_remote_set_unhandled_key (legacy): observes the shortcut and always
//   returns NO so AppKit continues menu/key-equivalent dispatch.
// - iv_remote_set_unhandled_key_handler: returns nonzero to consume the event
//   (performKeyEquivalent: returns YES, preventing AppKit menu fallback), or 0
//   to let AppKit continue dispatch.
// Setting either replaces the other; NULL or detach clears both. Do not reenter the host.
void iv_remote_set_unhandled_key(int id, iv_mac_unhandled_key_fn callback);
void iv_remote_set_unhandled_key_handler(int id, iv_mac_unhandled_key_handler_fn callback, void *context);
void iv_remote_flags(int id, int flags);
void iv_remote_set_hit_rects(int id, const double *rects, int count);
// Nonzero keeps the binding, slots and dirty state but suppresses wakes, tick
// encoding, slot starvation diagnostics and retry polling for this surface.
// Keep retiring leases. Zero reschedules pending redraws, tickets and owed work.
void iv_remote_set_paused(int id, int paused);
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
// Main thread only; not re-entrant (do not deliver the next report until the
// previous call returns — embedders that pump messages from a listener callback
// must queue incoming reports). Deliver an opaque GPU ops report (report v3, up to
// IV_REPORT_MAX = 8192 bytes) taken from the device's iv_gpu_take_report in
// take order. Reports may be delayed or dropped, but not reordered (embedders
// granting IV_CAP_IMPORT must not drop reports; see below). Failure
// records carry the failed op's low-32 sequence number; covered failures
// (superseded by a newer non-failed whole-target overwrite — SHADER_RUN,
// LAYER_RENDER, MESH_DRAW with IV_MESH_FLAG_CLEAR — or LAYER_DROP to the same
// target) are ignored. Uncovered hard layer-write failures (SHADER_RUN,
// LAYER_RENDER, MESH_DRAW) block only that target layer for an exponential
// per-layer cooldown (2 s -> 64 s), emit outside_layer_lost(layer_id) so ui
// effect/perspective layers and TextureWarp handles take their flat fallback on
// the next frame, and schedule a delayed reset not before
// unblock + a short ~50 ms grace (so per-frame writers that rewrite right after
// unblock settle without an extra reset, while one-shot writers are woken once
// their redraw can succeed). Sliding page layers (NavTransition::layered) are
// not covered. Persistent failures (LIMIT/BUDGET) unblock early
// when any LAYER_DROP is acknowledged without resetting cooldown, promoting any
// owed delayed reset to immediate (only drops for another layer queued after
// block start); transient failures (PENDING/INTERNAL/CONTENT) wait out
// cooldown. Soft IV_OP_FAIL_LAYER_INPUT_MISSING records, content_lost, and
// report-loss/overflow detections do not block targets and request an
// immediate reset. All OUTSIDE_GPU_RESET(0) emissions share a single global
// throttle (immediate when no cooldown is active, at most one tail reset at
// cooldown expiry with 2 s -> 64 s doubling and reset to 2 s after quiet
// >= 2 * cooldown; <= 2 resets per global cooldown cycle regardless of failing
// layer count). When the unacknowledged op window is full, shader_create /
// shader_run / layer_render / mesh_draw_batch return false transiently. If an
// unsent head layer write plus the packet header and current scene instances
// alone exceed the 8 MiB packet cap, it is replaced in place at the same
// sequence number by LAYER_DROP(target) and handled locally as a transient
// failure (image-upload pressure evicts images instead of replacing the head). IV_CAP_MESH (requires IV_WIRE_V2 and
// IV_CAP_SHADER) enables mesh_supported() and IV_OP_MESH_DRAW (<= 2 MiB, 1..64
// commands, layer-only sources). IV_CAP_IMPORT (requires IV_WIRE_V2 and
// IV_CAP_SHADER) enables ordered one-shot embedder texture imports
// (IV_OP_LAYER_IMPORT, at most IV_MAX_IMPORTS = 8 unacknowledged): the embedder
// assigns a process-unique immutable frame ID in 1..2^31-1 (app-side entry
// takes signed 32-bit Int and rejects <= 0), calls
// iv_wire_import_frames on each packet and lends still-held textures in
// iv_gpu_pass.imports (same MTLDevice, 2D BGRA8Unorm, sampleable, tracked,
// premultiplied sRGB, top-left origin, non-aliasing, kept readable until lease
// retire), invalidates old frames on device restart (new epoch), and MUST
// deliver device reports in order without loss after committing the command
// buffer (or call iv_remote_restart with a newer epoch if reports cannot be
// delivered). Soft IV_OP_FAIL_LAYER_IMPORT records do not block the target or
// request a reset; each accepted import settles once with outside event 28
// unless its layer is destroyed first (in which case event 28 is muted and the
// UI settles locally; state 0 also covers unknown outcomes).
// Reading a never-written layer is an
// application error and may trigger throttled resets.
void iv_remote_ops_report(const uint8_t *bytes, size_t length);
// Main-thread test probes for fallback wakes independent of other UI activity.
uint64_t iv_remote_owed_timer_fires_for_test(void);
uint64_t iv_remote_owed_timer_stale_fires_for_test(void);
uint32_t iv_remote_owed_timer_delay_ms_for_test(void);
uint32_t iv_remote_owed_timer_inflight_for_test(void);
#pragma GCC visibility pop

#ifdef __cplusplus
}
#endif
#endif
