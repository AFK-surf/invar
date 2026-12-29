// Platform-neutral core of the remote host: sink validation, target bounds, the surface's slot, ticket and receipt
// state, damage clipping and the windowless input helpers. Plain C (C99 with designated initializers, no OS headers)
// so the AppKit host (remote.m) and windowless hosts compile one copy and native tests run it on every platform.
// Nothing here is exported: these are internal to the host library.
#ifndef IV_REMOTE_COMMON_H
#define IV_REMOTE_COMMON_H

#include "iv_remote.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---- Sink ----

// A sink accepted by iv_remote_validate_sink, normalized: `sink` is the caller's copy zero-filled past its
// struct_size, `gpu3d_caps` already zero without IV_CAP_GPU3D, `live_bytes` IV_GPU_LIVE_BYTES when not given.
typedef struct {
  iv_remote_sink sink;
  uint32_t caps, gpu3d_caps;
  uint64_t live_bytes;
} iv_remote_sink_config;

// Checks `config` for iv_remote_configure at `start` against the current `epoch` (`epoch_ops_sent`: an op has been
// sent in it): IV_INVALID for a short struct, missing packet/wake, zero start or live_bytes out of range;
// IV_UNSUPPORTED for an unknown ABI, capabilities beyond the ABI's or missing what they require; IV_STALE for an
// older start, or reusing the epoch with IV_CAP_SHADER once ops were sent. Fills `out` only on IV_OK.
iv_result iv_remote_validate_sink(const iv_remote_sink *config, uint64_t start, uint64_t epoch, int epoch_ops_sent,
                                  iv_remote_sink_config *out);

// ---- Bounds ----

// The bounds and layout size iv_remote_resize_with_target binds: layout `w` x `h` points at `scale` (finite, > 0,
// <= 16, within IV_MAX_SIDE pixels), with an optional `target` (its scale 0 or `scale`) replacing the whole view.
// IV_INVALID or iv_layout_extent's error leaves the outputs untouched.
iv_result iv_remote_compute_bounds(double w, double h, double scale, const iv_bounds *target, iv_bounds *bounds,
                                   double *layout_w, double *layout_h);

// ---- Slots, tickets and receipts ----

enum { IV_REMOTE_SCANOUT_FRAMES = 64 };  // released leases remembered per surface (presented after retire)

typedef struct {
  iv_gpu_lease leases[IV_SLOTS];             // the encoding lease held in each slot (serial 0: free)
  uint64_t wanted, due, ticket[IV_SLOTS];    // ticket requested, ticket earned and untaken, ticket each slot carries
  iv_gpu_lease released[IV_REMOTE_SCANOUT_FRAMES];
  unsigned release_index;
  unsigned char discarded[IV_SLOTS];         // built on a canceled packet: earns no receipt
  double starved_since_ms, last_starved_diag_ms;
} iv_remote_slot_state;

enum {
  IV_REMOTE_STARVE_BEGAN = 1,  // no slot is free, and demand has just stalled (arm a recheck)
  IV_REMOTE_STARVE_DIAG = 2,   // report IV_DIAG_SLOT_STARVATION with the elapsed time
};

// A free slot at `now` in `*slot` (IV_SLOTS when none). Returns IV_REMOTE_STARVE_* bits; `*elapsed_ms` is set with
// IV_REMOTE_STARVE_DIAG (at least 100 ms stalled, at most once a second).
int iv_remote_slots_available(iv_remote_slot_state *s, double now, unsigned *slot, double *elapsed_ms);
// Every lease and released entry forgotten (a new binding). Tickets stay.
void iv_remote_slots_reset(iv_remote_slot_state *s);
// A new request: `ticket` wanted, nothing due, no released lease may earn it.
void iv_remote_slots_request(iv_remote_slot_state *s, uint64_t ticket);
void iv_remote_slots_cancel(iv_remote_slot_state *s, uint64_t ticket);
uint64_t iv_remote_slots_take(iv_remote_slot_state *s);
// `lease` encoded for `ticket` now holds its slot.
void iv_remote_slots_assign(iv_remote_slot_state *s, const iv_gpu_lease *lease, uint64_t ticket);
// `lease` shown: the wanted ticket it earns (now due; cancel it on the host), or 0 when it earns none.
uint64_t iv_remote_slots_presented(iv_remote_slot_state *s, const iv_gpu_lease *lease);
// `lease` retired with `*outcome` (IV_RELEASED..IV_CANCELED). 0: not the lease in its slot (ignore it). Else the slot
// is free, `*outcome` is what to retire it with on the host (IV_HIDDEN for a discarded one), and `*was_full` whether
// every slot was held before. IV_CANCELED discards every later lease and released entry.
int iv_remote_slots_retire(iv_remote_slot_state *s, const iv_gpu_lease *lease, int *outcome, int *was_full);

// ---- Damage ----

// Adds damage (x, y, w, h) in layout points to `frame`, clipped to its pixels. A negative extent, non-finite
// value, or a full damage list turns the frame into a full redraw (`*full`, the list emptied); nothing is added
// once `*full`.
void iv_remote_dirty_rect(iv_frame *frame, int *full, double x, double y, double w, double h);

// ---- Unchanged zero-damage present skip ----

// Surface and frame state at ivr_present entry. Plain booleans and counters so the AppKit host (remote.m) and
// windowless hosts (remote_win.cpp) share one predicate for skipping a genuinely unchanged zero-damage frame
// instead of letting iv_host_encode promote damage_count == 0 into IV_FULL_FRAME.
typedef struct {
  int nested;
  int has_submitted;
  int dirty_told;
  int full;
  uint32_t damage_count;
  uint32_t frame_flags;
  int force_present;
  uint64_t wanted_ticket;
  uint64_t frame_ticket;
  int atlas_retry;
  int atlas_lost;
  int atlas_refused;
  int text_gen_changed;
  uint32_t extra_unbinds;
  int host_dirty;
  int ops_active;
  int scene_images_unbound;
  int clear_same;
  int backdrop_same;
  int instance_count_same;
} iv_remote_skip_check;

// Returns 1 when ivr_present can safely skip encoding and submitting a wire packet because the caller reported
// zero damage and every surface, atlas, image, receipt and op-stream state is unchanged since the last packet.
int iv_remote_can_skip_unchanged(const iv_remote_skip_check *c);

// ---- Windowless input ----

// Checks callbacks for iv_remote_set_input_callbacks: NULL clears them (`out` zeroed); else IV_UNSUPPORTED for
// another ABI and IV_INVALID for a struct shorter than v1. All callbacks are optional.
iv_result iv_remote_validate_input_v1(const iv_remote_input_v1 *in, iv_remote_input_v1 *out);
// Whether (x, y) takes the pointer: no rects (count <= 0 or NULL) is the whole surface; else half-open
// [x, x + w) x [y, y + h) of the finite, non-empty rects among `count` packed (x, y, w, h).
int iv_remote_hit_rects_contains(const double *rects, int count, double x, double y);
// UTF-16 to UTF-8, a lone surrogate as U+FFFD. Writes the whole characters that fit in `capacity` bytes (no
// terminator; `out` may be NULL to measure) and returns the length the whole conversion takes.
size_t iv_remote_utf16_to_utf8(const uint16_t *utf16, size_t length, char *out, size_t capacity);

// ---- Dedicated op-stream timer slots (reset & owed) ----

enum {
  IV_REMOTE_TIMER_NONE = 0,
  IV_REMOTE_TIMER_RESET = 1,
  IV_REMOTE_TIMER_OWED = 2,
};

typedef struct {
  int armed;
  double at_ms;
  uint64_t gen;
} iv_remote_timer_slot;

typedef struct {
  iv_remote_timer_slot reset;
  iv_remote_timer_slot owed;
} iv_remote_op_timers;

// Arms the dedicated slot for `which` (IV_REMOTE_TIMER_RESET or IV_REMOTE_TIMER_OWED) at absolute time `at_ms`
// with `gen`. Returns 1 if an already-armed IV_REMOTE_TIMER_OWED slot was replaced before firing (so the host
// notifies the core to decrement owed_timer_inflight without counting a stale fire), else 0.
int iv_remote_op_timers_arm(iv_remote_op_timers *t, int which, double at_ms, uint64_t gen);

// Computes the earliest absolute deadline across the dedicated slots (only when `can_wake` is non-zero) and an
// optional caller deadline (`has_other` / `other_at_ms`). Dedicated slots keep their armed state when `can_wake`
// is 0; they simply do not arm the OS timer. Returns 1 and writes `*out_at_ms` when a deadline exists, else 0.
int iv_remote_op_timers_earliest(const iv_remote_op_timers *t, int can_wake, int has_other, double other_at_ms,
                                 double *out_at_ms);

// Pops at most one due dedicated slot (at_ms <= now_ms) whose bit `(1 << which)` is not set in `done_mask`.
// When both are due, the earlier `at_ms` wins; exact ties fire IV_REMOTE_TIMER_RESET before IV_REMOTE_TIMER_OWED.
// Clears the popped slot before returning so re-entrant callbacks may inspect, replace or re-arm either slot
// without stale state; callers loop with updated `done_mask |= (1 << which)`.
int iv_remote_op_timers_pop_due(iv_remote_op_timers *t, double now_ms, int done_mask, uint64_t *out_gen);

// ---- Image ID allocation ----

// Advances the image ID counter within [1, IV_LAYER_TEX_BASE - 1] so allocated image IDs never enter
// the reserved layer texture ID namespace (>= IV_LAYER_TEX_BASE).
uint32_t iv_remote_next_image_id(uint32_t prev);

#ifdef __cplusplus
}
#endif
#endif
