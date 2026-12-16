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
} iv_remote_sink;

#pragma GCC visibility push(default)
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
void iv_remote_presented(const iv_gpu_lease *lease);
uint64_t iv_remote_take(int id);
void iv_remote_retire(const iv_gpu_lease *lease, int outcome);
#pragma GCC visibility pop

#ifdef __cplusplus
}
#endif
#endif
