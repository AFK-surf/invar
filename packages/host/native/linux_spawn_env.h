// The software-rendering fallback (linux_try_software_reexec): whether this run is on it, and the environment a program
// it spawns (an external tool, the app run again after an in-place update) gets without what that set, so the spawned
// one tries the hardware first.
#pragma once

#include <glib.h>
#include <string.h>
#include "invar_env.h"

// This run is on the fallback: INVAR_SW_FALLBACK=1 (invar_env.h).
static inline int mb_linux_sw_fallback(void) {
  const char *v = invar_getenv("INVAR_SW_FALLBACK");
  return v && strcmp(v, "1") == 0;
}

// The variables the fallback set: n of them into `out` (at least 3).
static inline int mb_linux_sw_fallback_vars(const char **out) {
  int n = 0;
  out[n++] = "INVAR_SW_FALLBACK";
  out[n++] = "LIBGL_ALWAYS_SOFTWARE";
  out[n++] = "LP_NUM_THREADS";
  return n;
}

// This environment without the fallback's variables where this run is on it, else NULL (spawn with the environment as
// it is); g_strfreev it.
static inline char **mb_linux_clean_spawn_env(void) {
  if (!mb_linux_sw_fallback()) return NULL;
  const char *vars[3];
  int n = mb_linux_sw_fallback_vars(vars);
  char **env = g_get_environ();
  for (int i = 0; i < n; i++) env = g_environ_unsetenv(env, vars[i]);
  return env;
}
