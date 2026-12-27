// App-registered native call handlers and unsolicited push for macOS and iOS
// (packages/hostapi/src/native.pion, matching Android's dev.invar.Natives; implemented in apple_native.h).
// Kept separate from apple.h (matching post_api.h) so callers and tests can include it without rebuilding
// unrelated Apple host objects.
//
// Plain C ABI so Swift (@_silgen_name), Objective-C, and C callers can bind directly.
// - With no handler registered (no named entry and no default handler), mb_host_native_call returns 0,
//   mb_host_native_state returns -1, mb_host_native_result returns "", and mb_host_native_end is a no-op.
// - With at least one handler registered, mb_host_native_call allocates a unique positive id (> 0, skipping 0 on wrap)
//   and a non-zero monotonic 64-bit generation `token`, sets state 0 (pending), and calls the exact named handler or
//   the default handler; an unmatched name fails immediately with "no native call <name> in this app". A name
//   containing an embedded NUL (U+0000) fails immediately without invoking any named or default handler.
// - Handlers run synchronously on the caller's thread inside mb_host_native_call (normally the main/UI thread) with
//   no internal locks held. `name_utf8` and `params_utf8` are borrowed NUL-terminated UTF-8 strings valid only during
//   the handler invocation.
// - mb_host_native_unregister and mb_host_native_register_default(NULL, NULL) remove the table entry immediately
//   without blocking for in-flight handler invocations or pending calls; callers must keep `ctx` alive until every
//   in-flight invocation that received it has returned.
// - mb_host_native_reply(id, token, ok, payload_utf8) is thread-safe and one-shot: pass the exact `(id, token)` pair
//   given to the handler. Only the first reply for that live `(id, token)` slot takes effect; duplicates, replies
//   after mb_host_native_end, and stale tokens after int32_t id wraparound are ignored. A NULL payload becomes "null"
//   when ok != 0 or "" when ok == 0. If payload sanitization/allocation fails, the call fails (state -1) rather than
//   succeeding with an empty payload. Accepted replies dispatch mb_host_outside(MB_OUTSIDE_NATIVE, id, state)
//   asynchronously on the main queue; replies arriving while the handler is still on the stack are deferred until the
//   handler returns so nested run-loop pumps cannot deliver early.
// - mb_host_native_push enqueues an event onto channel "native:<name>" via mb_post_try from any thread. Returns 1 only
//   if enqueued, or 0 if `name` is NULL, empty, exceeds MB_NATIVE_PUSH_NAME_MAX bytes, or allocation fails; NULL
//   `json_utf8` sends "{}".
#pragma once

#include <stdint.h>

// Matches ui outside_native (10); gap in apple.h's MB_OUTSIDE_* enum between MB_OUTSIDE_CLIP (9) and MB_OUTSIDE_POSTED (11).
enum {
  MB_OUTSIDE_NATIVE = 10,
};

#define MB_NATIVE_PUSH_NAME_MAX 192

typedef void (*mb_native_handler_fn)(int32_t id, uint64_t token, const char *name_utf8, const char *params_utf8,
                                     void *ctx);

#ifdef __cplusplus
extern "C" {
#endif

void mb_host_native_register(const char *name, mb_native_handler_fn handler, void *ctx);
void mb_host_native_unregister(const char *name);
void mb_host_native_register_default(mb_native_handler_fn handler, void *ctx);
void mb_host_native_reply(int32_t id, uint64_t token, int32_t ok, const char *payload_utf8);
int32_t mb_host_native_push(const char *name, const char *json_utf8);

#ifdef __cplusplus
}
#endif
