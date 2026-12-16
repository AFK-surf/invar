// The app's own native calls (@hostapi.app_said, app_tell): what an app does natively that is its own and not a
// platform's (a service of its own on this machine, a file only it keeps). The app hands them over as it starts, before
// its first frame (a constructor of its stub, or its main's own call where the C has none: MSVC's), and Invar passes
// each call on as it is: `said` answers a name with text the app reads, `tell` asks it to do something. Before that,
// and in an app that hands none, `said` is "" and `tell` does nothing. Included once by each platform's host.
#ifndef MB_APP_CALLS_H
#define MB_APP_CALLS_H

#include "app_calls_api.h"
#include "moonbit.h"

typedef moonbit_string_t (*mb_app_said_fn)(moonbit_string_t name);
typedef void (*mb_app_tell_fn)(moonbit_string_t name, moonbit_string_t arg);

static mb_app_said_fn mb_app_said_to;
static mb_app_tell_fn mb_app_tell_to;
static invar_app_said_utf8_fn invar_app_said_utf8_to;
static invar_app_tell_utf8_fn invar_app_tell_utf8_to;

int invar_host_app_said_utf8(
    const char *name,
    size_t name_len,
    invar_utf8_sink_fn reply,
    void *reply_ctx);
int invar_host_app_tell_utf8(
    const char *name,
    size_t name_len,
    const char *arg,
    size_t arg_len);

#if defined(_WIN32)
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
void invar_host_app_calls_utf8(invar_app_said_utf8_fn said, invar_app_tell_utf8_fn tell) {
  invar_app_said_utf8_to = said;
  invar_app_tell_utf8_to = tell;
}

int invar_host_app_said_utf8(
    const char *name,
    size_t name_len,
    invar_utf8_sink_fn reply,
    void *reply_ctx) {
  if (!invar_app_said_utf8_to) return 0;
  invar_app_said_utf8_to(name ? name : "", name ? name_len : 0, reply, reply_ctx);
  return 1;
}

int invar_host_app_tell_utf8(
    const char *name,
    size_t name_len,
    const char *arg,
    size_t arg_len) {
  if (!invar_app_tell_utf8_to) return 0;
  invar_app_tell_utf8_to(
      name ? name : "",
      name ? name_len : 0,
      arg ? arg : "",
      arg ? arg_len : 0);
  return 1;
}

#if defined(_WIN32)
__declspec(dllexport)
#else
__attribute__((visibility("default")))
#endif
void mb_host_app_calls(mb_app_said_fn said, mb_app_tell_fn tell) {
  mb_app_said_to = said;
  mb_app_tell_to = tell;
}

// (name and arg borrowed: host_native.pion's #borrow; what `said` gives is the caller's)
moonbit_string_t mb_host_app_said(moonbit_string_t name) {
  return mb_app_said_to ? mb_app_said_to(name) : moonbit_make_string(0, 0);
}

void mb_host_app_tell(moonbit_string_t name, moonbit_string_t arg) {
  if (mb_app_tell_to) mb_app_tell_to(name, arg);
}

#endif
