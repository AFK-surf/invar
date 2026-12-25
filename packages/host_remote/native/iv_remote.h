#ifndef IV_REMOTE_H
#define IV_REMOTE_H

#include "../../host/remote/iv_host.h"
#include "../../host/native/embed_flags.h"
#ifdef __APPLE__
#include "../../host/remote/iv_mac.h"
#endif

// Exported entry points. A Windows DLL build defines IV_REMOTE_BUILD_DLL; everything else links them as is.
#ifndef IV_REMOTE_API
#if defined(_WIN32) && defined(IV_REMOTE_BUILD_DLL)
#define IV_REMOTE_API __declspec(dllexport)
#else
#define IV_REMOTE_API
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

// All calls on the main thread. Copy the packet and lease before returning
// nonzero. A zero return cancels the submission. Schedule a later tick on
// wake. Callbacks must not reenter the host.
// Windowless (Windows): wake may also come from another thread (an image
// decoded, a timer, a call posted to the main thread); the next tick takes
// in what it brought. Such a wake only posts to the main thread and returns:
// never wait on the main thread in it (the last detach waits for every wake
// under way to return).
typedef struct {
  uint32_t struct_size, abi_version;
  void *context;
  void (*wake)(void *);
  int (*packet)(void *, const iv_gpu_lease *, const uint8_t *, size_t);
  int (*hit)(void *, int id, double x, double y);
  uint32_t capabilities;  // optional (checked via struct_size); older sinks default to 0
  uint32_t gpu3d_caps;    // optional (checked via struct_size); initial runtime 3D caps (IV_G3D_CAP_*, iv_gpu_gpu3d_caps() as it is) before first report; updated before entry flush on each report v3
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

// Unhandled shortcuts: the hardware key and modifier bits (Shift 1, Control 2, Option/Alt 4, Command 8). The
// handler returns nonzero to consume the key. Same signatures as iv_mac_unhandled_key_fn / _handler_fn.
typedef void (*iv_remote_unhandled_key_fn)(int id, int keycode, int mods);
typedef int (*iv_remote_unhandled_key_handler_fn)(int id, int keycode, int mods, void *context);

// Windowless input (hosts without an OS view to take events from, such as Windows). Optional host outputs, all
// on the main thread, borrowed for the call; `id` is the surface. Text is UTF-8, its offsets UTF-16 units.
enum { IV_REMOTE_INPUT_ABI_V1 = 1 };
typedef struct {
  uint32_t struct_size, abi_version;  // sizeof(iv_remote_input_v1), IV_REMOTE_INPUT_ABI_V1
  void *context;
  void (*set_cursor)(void *context, int id, int cursor);
  // Caret rect in surface points; `active` 0 ends composition (the text is then empty).
  void (*set_ime)(void *context, int id, int active, double x, double y, double w, double h, const char *utf8,
                  size_t utf8_len, int sel_start, int sel_count);
  int (*set_clipboard)(void *context, const char *utf8, size_t utf8_len);  // nonzero when written
  // Packed (x, y, w, h) in surface points; count 0 takes the whole surface.
  void (*set_hit_rects)(void *context, int id, const double *rects, int count);
  // What is read out of the surface, or what changed of it: iv_ax.h reads it. See iv_remote_set_ax_active.
  void (*set_ax_tree)(void *context, int id, const uint8_t *bytes, size_t length);
  void (*request_drag)(void *context, int id);  // during a primary down: move the window as its title bar would
} iv_remote_input_v1;

// iv_remote_input_pointer kinds: the host pointer kinds where one exists. CANCEL ends the press without an up
// (as iv_remote_input_capture_lost does for every press).
enum {
  IV_REMOTE_POINTER_DOWN = 0,
  IV_REMOTE_POINTER_MOVE = 1,
  IV_REMOTE_POINTER_UP = 2,
  IV_REMOTE_POINTER_LEAVE = 7,
  IV_REMOTE_POINTER_CANCEL = 16,
};

#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)
#pragma GCC visibility push(default)
#endif
// Optional process-wide observer. Pass NULL to unregister. Do not reenter.
IV_REMOTE_API void iv_remote_set_diagnostic(iv_remote_diag_fn callback, void *context);
// Reconfiguring with IV_CAP_SHADER after any op has been sent in the current
// epoch returns IV_STALE, so delayed reports from the prior configuration
// cannot acknowledge newly numbered ops: pass a newer epoch to reconfigure, or
// use iv_remote_restart(newer_epoch) to restart the existing configuration.
// A configuration without IV_CAP_SHADER is still accepted in that epoch;
// granting IV_CAP_SHADER again in it still returns IV_STALE.
IV_REMOTE_API iv_result iv_remote_configure(const iv_remote_sink *sink, uint64_t epoch);
// A NULL parent on a windowless host attaches a logical surface: valid, with iv_remote_view returning NULL (do not
// read that as a failed attach; a negative id is one).
IV_REMOTE_API int iv_remote_attach(void *parent, const char *label, int clear);
IV_REMOTE_API void iv_remote_detach(int id);
IV_REMOTE_API iv_result iv_remote_restart(uint64_t epoch);
IV_REMOTE_API iv_result iv_remote_resize(int id, double width, double height, double scale);
// Layout and input stay in window points. A null target selects the whole
// view. Target outsets expand before pixel alignment. Its scale may be zero
// (inherit) or must match scale. Position the result at the packet origin.
IV_REMOTE_API iv_result iv_remote_resize_with_target(int id, double layout_w, double layout_h, double scale,
                                       const iv_bounds *target);
IV_REMOTE_API void *iv_remote_view(int id);  // the host's OS view, NULL for a logical surface
// Opt in per surface. The first responder handles editing shortcuts during
// text input. Other Command equivalents report the hardware key and modifier
// bits (Shift 1, Control 2, Option 4, Command 8):
// - iv_remote_set_unhandled_key (legacy): observes the shortcut and always
//   returns NO so AppKit continues menu/key-equivalent dispatch.
// - iv_remote_set_unhandled_key_handler: returns nonzero to consume the event
//   (performKeyEquivalent: returns YES, preventing AppKit menu fallback), or 0
//   to let AppKit continue dispatch.
// Setting either replaces the other; NULL or detach clears both. Do not reenter the host.
IV_REMOTE_API void iv_remote_set_unhandled_key(int id, iv_remote_unhandled_key_fn callback);
IV_REMOTE_API void iv_remote_set_unhandled_key_handler(int id, iv_remote_unhandled_key_handler_fn callback, void *context);
IV_REMOTE_API void iv_remote_flags(int id, int flags);
IV_REMOTE_API void iv_remote_set_hit_rects(int id, const double *rects, int count);
// Nonzero keeps the binding, slots and dirty state but suppresses wakes, tick
// encoding, slot starvation diagnostics and retry polling for this surface.
// Keep retiring leases. Zero reschedules pending redraws, tickets and owed work.
IV_REMOTE_API void iv_remote_set_paused(int id, int paused);
IV_REMOTE_API iv_result iv_remote_tick(double monotonic_ms);
IV_REMOTE_API void iv_remote_invalidate(int id);
IV_REMOTE_API void iv_remote_abort(int id);
IV_REMOTE_API uint64_t iv_remote_request(int id);
IV_REMOTE_API void iv_remote_cancel(int id, uint64_t ticket);
// Report only actual visible presentation. A copied lease may be presented
// after IV_RELEASED (up to 64 outstanding scanout frames per surface).
IV_REMOTE_API void iv_remote_presented(const iv_gpu_lease *lease);
IV_REMOTE_API uint64_t iv_remote_take(int id);
// Return the encoding slot as soon as GPU encoding/submission is complete.
// The compositor owns its scanout/overlay texture independently. IV_RELEASED
// alone earns no receipt. Use IV_HIDDEN for unseen and IV_CANCELED for failed work.
IV_REMOTE_API void iv_remote_retire(const iv_gpu_lease *lease, int outcome);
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
// failure. Image-upload pressure prioritizes scene images over op-only images,
// never emits a LAYER_RENDER with a missing ready dependency, pre-uploads
// multi-image head dependencies largest-first across ticks, and settles
// unresidable heads (exceeding 256 images or 8 MiB) in 1 tick or stalled heads
// after 4 no-progress ticks to LAYER_DROP(target). IV_CAP_MESH (requires IV_WIRE_V2 and
// IV_CAP_SHADER) enables mesh_supported() and IV_OP_MESH_DRAW (<= 2 MiB, 1..64
// commands, layer-only sources). IV_CAP_IMPORT (requires IV_WIRE_V2 and
// IV_CAP_SHADER) enables ordered one-shot embedder texture imports
// (IV_OP_LAYER_IMPORT, at most IV_MAX_IMPORTS = 8 unacknowledged): the embedder
// assigns a process-unique immutable frame ID in 1..2^31-1 (app-side entry
// takes signed 32-bit Int and rejects <= 0), calls
// iv_wire_import_frames on each packet and lends still-held textures in
// iv_gpu_pass.imports (premultiplied sRGB, top-left origin, non-aliasing, and
// the device backend's own conditions in iv_gpu.h: on Metal the same MTLDevice,
// 2D BGRA8Unorm, sampleable, tracked, kept readable until lease retire; on
// Direct3D 11 a same-device ID3D11Texture2D whose level 0 can be copied whole),
// invalidates old frames on device restart (new epoch), and MUST deliver device
// reports in order without loss (on Metal after committing the command buffer;
// on Direct3D 11 as the host contract in iv_gpu.h says), or call
// iv_remote_restart with a newer epoch if reports cannot be delivered. Soft
// IV_OP_FAIL_LAYER_IMPORT records do not block the target or request a reset;
// each accepted import settles once with outside event 28 unless its layer is
// destroyed first (in which case event 28 is muted and the UI settles locally;
// state 0 also covers unknown outcomes).
// Reading a never-written layer is an
// application error and may trigger throttled resets.
// A call made from inside a listener callback of an outer report (for example
// a pumped message loop) is queued, not read at once: up to 64 such reports are
// read synchronously in FIFO order once the outer report is done, before the
// outermost iv_remote_ops_report call returns. A well-formed current-epoch
// report arriving past that bound is dropped: after the queue drains, each
// import not settled by then settles with 0 (it keeps its IV_MAX_IMPORTS place
// until acknowledged or the stream restarts) and, with IV_CAP_SHADER (implied
// by IV_CAP_IMPORT), a throttled reset is requested. Only a successful
// iv_remote_configure or iv_remote_restart discards reports queued before it.
IV_REMOTE_API void iv_remote_ops_report(const uint8_t *bytes, size_t length);
// Main-thread test probes for fallback wakes independent of other UI activity.
IV_REMOTE_API uint64_t iv_remote_owed_timer_fires_for_test(void);
IV_REMOTE_API uint64_t iv_remote_owed_timer_stale_fires_for_test(void);
IV_REMOTE_API uint32_t iv_remote_owed_timer_delay_ms_for_test(void);
IV_REMOTE_API uint32_t iv_remote_owed_timer_inflight_for_test(void);

#ifndef __APPLE__
// Windowless input, on the main thread. The AppKit host takes its input from its NSView instead. NULL clears the
// callbacks; see iv_remote_input_v1 for the outputs. Coordinates are surface points, `event_ms` the event's
// monotonic time, `mods` the bits above. Buttons: 0 primary, 2 secondary, 3 middle, 4+ others.
IV_REMOTE_API iv_result iv_remote_set_input_callbacks(const iv_remote_input_v1 *callbacks);
IV_REMOTE_API void iv_remote_input_pointer(int id, int kind, double x, double y, int button, int mods, double event_ms);
// Deltas in points (a notched wheel already scaled); phase as the host wheel phases (0 none, 1 changed, 2 ended,
// 3 momentum, 4 notched, 5 began).
IV_REMOTE_API void iv_remote_input_wheel(int id, double x, double y, double dx, double dy, int phase, int mods, double event_ms);
IV_REMOTE_API void iv_remote_input_capture_lost(int id);  // every press held on the surface canceled
IV_REMOTE_API void iv_remote_input_focus(int id, int focused);
// Host key codes (as the app takes them; 0: the modifiers alone changed). A shortcut (a character key with Control or
// the Windows key) goes first to the surface's unhandled key handler; one it consumes never reaches the app. Returns
// whether the key was consumed (0: let the platform go on with it).
IV_REMOTE_API int iv_remote_input_key(int id, int down, int keycode, int mods, double event_ms);
// Text kinds as the host's text input (composition, commit, caret, selection); offsets in UTF-16 units.
IV_REMOTE_API void iv_remote_input_text_utf16(int id, int kind, const uint16_t *utf16, size_t length, int sel_start,
                                int sel_count);
IV_REMOTE_API void iv_remote_input_ax_action(int id, const char *utf8, size_t length);
// Whether anything reads the widgets out: one answer for every surface, those attached later too.
//   never said | as 1, wherever set_ax_tree is set: what changes is told with the frames that change it
//   0          | no tree is made or told, and none is kept. Actions still reach the app
//   1, after 0 | each surface that has drawn is told whole, through set_ax_tree, before this returns, and what changes
//              | from then on with its frames; one that has not drawn is told whole with its first frame
// It may be said before anything else, iv_remote_configure too, and is kept over configure, restart and
// set_input_callbacks. The same answer again does nothing. set_ax_tree is not called to say that the tree is gone: an
// embedder that says 0 drops its own (iv_ax_tree_clear).
// A set_ax_tree that iv_remote_set_input_callbacks sets, or a context, other than the one before has none of the
// widgets: while this is 1 it is told as at 1 after 0, before iv_remote_set_input_callbacks returns, so either may be
// called first. Set from within a tick or a callback, it is told whole with the next frame, and may be told a part
// before that.
// IV_BUSY, and nothing done, from within a tick or one of the host's callbacks. A client's first question that comes
// there is answered with an empty root; post this to the main thread, and what set_ax_tree is then told is what
// changed under that root.
IV_REMOTE_API iv_result iv_remote_set_ax_active(int active);
// What the widgets being read out has cost since the process began.
typedef struct {
  uint64_t passes;   // frames, and answers at once, that looked for what changed
  uint64_t updates;  // calls of set_ax_tree
  uint64_t bytes;    // what they were handed
  uint64_t active;   // what iv_remote_set_ax_active last took, 1 where it never did
} iv_remote_ax_counts;
IV_REMOTE_API void iv_remote_get_ax_counts(iv_remote_ax_counts *out);
// Whether (x, y) takes the pointer: the hit rects and the sink's hit callback.
IV_REMOTE_API int iv_remote_hit_test(int id, double x, double y);
#endif

#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)
#pragma GCC visibility pop
#endif

#ifdef __cplusplus
}
#endif
#endif
