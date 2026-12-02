// Pure UTF-8 app-call registration for @hostapi.app_said and @hostapi.app_tell (zero moonbit.h dependency).
//
// An app registers its own native callbacks before the first frame via `invar_host_app_calls_utf8`:
// - `said` receives borrowed UTF-8 `(name, name_len)` (NOT guaranteed NUL-terminated; always read by `name_len`)
//   and delivers its UTF-8 reply by calling `reply(reply_ctx, utf8, utf8_len)` synchronously on the calling
//   thread before `said` returns. `reply` and `reply_ctx` are valid ONLY for the duration of that single `said`
//   invocation — retaining them or invoking `reply` asynchronously / after `said` returns is undefined behavior.
//   Because `reply` copies synchronously before returning, the caller keeps full ownership of its buffer (stack
//   buffer, static literal, Objective-C NSString UTF8String, or heap buffer freed in the caller's own CRT — no
//   cross-CRT malloc/free coupling). Omitting `reply`, or passing `utf8 == NULL` / `utf8_len == 0`, yields `""`.
//   If `reply` is called more than once in one `said` invocation, the last call wins (earlier copies are freed).
//   Invalid UTF-8 sequences in `utf8` are replaced with U+FFFD; embedded NUL bytes terminate at the first NUL.
// - `tell` receives borrowed UTF-8 `(name, name_len)` and `(arg, arg_len)` (neither is guaranteed NUL-terminated;
//   always read by length).
// - When registered (non-NULL), each UTF-8 callback takes precedence over legacy `mb_host_app_calls` and avoids
//   any UTF-16 conversion. Passing `NULL` clears the UTF-8 slot (restoring legacy fallback or default no-op).
#ifndef INVAR_APP_CALLS_API_H
#define INVAR_APP_CALLS_API_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*invar_utf8_sink_fn)(void *ctx, const char *utf8, size_t len);
typedef void (*invar_app_said_utf8_fn)(
    const char *name,
    size_t name_len,
    invar_utf8_sink_fn reply,
    void *reply_ctx);
typedef void (*invar_app_tell_utf8_fn)(
    const char *name,
    size_t name_len,
    const char *arg,
    size_t arg_len);

void invar_host_app_calls_utf8(invar_app_said_utf8_fn said, invar_app_tell_utf8_fn tell);

#ifdef __cplusplus
}
#endif

#endif
