// A run's switches are named INVAR_<NAME> (its environment, Windows' RCDATA "INVAR_ENV", Android's debug.invar.<name>
// properties, Apple's Info.plist keys Invar<Name>). Where one is not said under its name, it is read under the name
// it had before (MBUI_<NAME>, "MBUI_ENV", debug.mbui.<name>, MBUI<Name>): what starts a program, or packs an app,
// may still say that one. Every native reader of a switch goes through here; nothing writes the old names.
// TODO(remove after 2026-12-24): the old names, once what starts and packs the apps says the new ones.
#ifndef INVAR_ENV_H
#define INVAR_ENV_H

#include <stdlib.h>
#include <string.h>

#define INVAR_ENV_PREFIX "INVAR_"
#define INVAR_ENV_PREFIX_LEN 6
#define INVAR_OLD_ENV_PREFIX "MBUI_"
#define INVAR_PROP_PREFIX "debug.invar."
#define INVAR_OLD_PROP_PREFIX "debug.mbui."

// The old name of switch `name` (INVAR_<NAME>: MBUI_<NAME>) into `out`: 0 where `name` is no switch's or does not fit.
static inline int invar_env_old_name(const char *name, char *out, size_t cap) {
  if (!name || strncmp(name, INVAR_ENV_PREFIX, INVAR_ENV_PREFIX_LEN) != 0) return 0;
  size_t pre = sizeof INVAR_OLD_ENV_PREFIX - 1, rest = strlen(name + INVAR_ENV_PREFIX_LEN);
  if (pre + rest + 1 > cap) return 0;
  memcpy(out, INVAR_OLD_ENV_PREFIX, pre);
  memcpy(out + pre, name + INVAR_ENV_PREFIX_LEN, rest + 1);
  return 1;
}

// Switch `name` as the environment says it, else as it says its old name; NULL where it says neither.
static inline const char *invar_getenv(const char *name) {
  const char *v = getenv(name);
  char old[256];
  if (!v && invar_env_old_name(name, old, sizeof old)) v = getenv(old);
  return v;
}

// The debug property of switch `name` ("debug.invar.<name>": "debug.mbui.<name>"), as invar_env_old_name.
static inline int invar_prop_old_name(const char *name, char *out, size_t cap) {
  size_t new_n = sizeof INVAR_PROP_PREFIX - 1, old_n = sizeof INVAR_OLD_PROP_PREFIX - 1;
  if (!name || strncmp(name, INVAR_PROP_PREFIX, new_n) != 0) return 0;
  size_t rest = strlen(name + new_n);
  if (old_n + rest + 1 > cap) return 0;
  memcpy(out, INVAR_OLD_PROP_PREFIX, old_n);
  memcpy(out + old_n, name + new_n, rest + 1);
  return 1;
}

// Reads debug property `name` into `out` (PROP_VALUE_MAX bytes): its value's length, or -1 where it is not set at all.
typedef int (*invar_prop_read_fn)(const char *name, char *out);

// Debug property switch `name` (debug.invar.<name>) into `out` as `read` gives it, else its old name's: whether either is
// set. One set to the empty string is set, and stands over the old name's, as an environment variable set empty does
// in invar_getenv: properties are never removed, so `setprop debug.invar.<name> ""` is how a shell takes one back.
static inline int invar_prop_said(const char *name, char *out, invar_prop_read_fn read) {
  char old[64];
  if (read(name, out) >= 0) return 1;
  return invar_prop_old_name(name, old, sizeof old) && read(old, out) >= 0;
}

// A page's way to the app is window.invarHost; its old name (mbuiHost) is one with it, read and set through it, so
// a page or preload still saying the old name works (INVAR_HOST_OLD_NAME_JS, after the host's script that makes
// invarHost). An app's preload that takes the old name away hides the way to the app: then the new one goes too
// (INVAR_PRELOAD_TAIL_JS, after the preload, in the same script).
#define INVAR_HOST_OLD_NAME_JS                                                                                          \
  "Object.defineProperty(window,'mbuiHost',{configurable:true,get:function(){return window.invarHost},"              \
  "set:function(v){window.invarHost=v}});"
#define INVAR_PRELOAD_TAIL_JS "\n;if(!('mbuiHost' in window))delete window.invarHost;"

#ifdef _WIN32
#include <wchar.h>

#define INVAR_OLD_ENV_RESOURCE L"MBUI_ENV"

// As invar_env_old_name, of a UTF-16 name.
static inline int invar_wenv_old_name(const wchar_t *name, wchar_t *out, size_t cap) {
  if (!name || wcsncmp(name, L"" INVAR_ENV_PREFIX, INVAR_ENV_PREFIX_LEN) != 0) return 0;
  const wchar_t *old = L"" INVAR_OLD_ENV_PREFIX;
  size_t pre = wcslen(old), rest = wcslen(name + INVAR_ENV_PREFIX_LEN);
  if (pre + rest + 1 > cap) return 0;
  memcpy(out, old, pre * sizeof(wchar_t));
  memcpy(out + pre, name + INVAR_ENV_PREFIX_LEN, (rest + 1) * sizeof(wchar_t));
  return 1;
}

// As invar_getenv, of the CRT's UTF-16 environment.
static inline const wchar_t *invar_wgetenv(const wchar_t *name) {
  const wchar_t *v = _wgetenv(name);
  wchar_t old[256];
  if (!v && invar_wenv_old_name(name, old, sizeof old / sizeof old[0])) v = _wgetenv(old);
  return v;
}
#endif

#ifdef __OBJC__
#import <Foundation/Foundation.h>

// What Info.plist `info` says under key `key` (Invar<Name>), else under its old key (MBUI<Name>); nil where neither.
static inline id invar_info(NSDictionary *info, NSString *key) {
  id v = info[key];
  if (v || ![key hasPrefix:@"Invar"]) return v;
  return info[[@"MBUI" stringByAppendingString:[key substringFromIndex:5]]];
}
#endif

#endif
