// A run's switches are named INVAR_<NAME> (its environment, Windows' RCDATA "INVAR_ENV", Android's debug.invar.<name>
// properties, Apple's Info.plist keys Invar<Name>). Every native reader of a switch goes through here.
#ifndef INVAR_ENV_H
#define INVAR_ENV_H

#include <stdlib.h>
#include <string.h>

#define INVAR_ENV_PREFIX "INVAR_"
#define INVAR_ENV_PREFIX_LEN 6
#define INVAR_PROP_PREFIX "debug.invar."

#if defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)
// The app's identity on Linux under the name it had before, where the new one is not set at all: a build from before
// the rename (2026-12-16) that updates itself starts the new build with its own environment (update_again), which its
// launcher gave only these; the new build's installer rewrites the launcher, but that first run of it would otherwise
// have no app id (its id names its data, updates and single instance).
// TODO(remove once no install updates straight from a build before 2026-12-16)
static inline const char *invar_linux_identity_old_name(const char *name) {
  if (!name) return NULL;
  if (strcmp(name, "INVAR_APP_ID") == 0) return "MBUI_APP_ID";
  if (strcmp(name, "INVAR_APP_NAME") == 0) return "MBUI_APP_NAME";
  return NULL;
}

// Switch `name` as the environment says it (the app's identity: else under invar_linux_identity_old_name); NULL where
// it does not.
static inline const char *invar_getenv(const char *name) {
  const char *v = getenv(name), *old = v ? NULL : invar_linux_identity_old_name(name);
  return old ? getenv(old) : v;
}
#else
// Switch `name` as the environment says it; NULL where it does not.
static inline const char *invar_getenv(const char *name) { return getenv(name); }
#endif

// Reads debug property `name` into `out` (PROP_VALUE_MAX bytes): its value's length, or -1 where it is not set at all.
typedef int (*invar_prop_read_fn)(const char *name, char *out);

// Debug property switch `name` (debug.invar.<name>) into `out` as `read` gives it: whether it is set. One set to the
// empty string is set, as an environment variable set empty is: properties are never removed, so
// `setprop debug.invar.<name> ""` is how a shell takes one back.
static inline int invar_prop_said(const char *name, char *out, invar_prop_read_fn read) { return read(name, out) >= 0; }

#ifdef _WIN32
#include <wchar.h>

// As invar_getenv, of the CRT's UTF-16 environment.
static inline const wchar_t *invar_wgetenv(const wchar_t *name) { return _wgetenv(name); }
#endif

#ifdef __OBJC__
#import <Foundation/Foundation.h>

// What Info.plist `info` says under key `key` (Invar<Name>); nil where it says nothing.
static inline id invar_info(NSDictionary *info, NSString *key) { return info[key]; }
#endif

#endif
