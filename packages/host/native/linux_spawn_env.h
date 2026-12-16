// The software-rendering fallback (linux_try_software_reexec): whether this run is on it, and the environment a program
// it spawns (an external tool, the app run again after an in-place update) gets without what that set, so the spawned
// one tries the hardware first.
#pragma once

#include <glib.h>
#include <string.h>
#include "invar_env.h"

// This run is on the fallback: INVAR_SW_FALLBACK=1, or its old name's where the new one is not said (invar_env.h).
static inline int mb_linux_sw_fallback(void) {
  const char *v = invar_getenv("INVAR_SW_FALLBACK");
  return v && strcmp(v, "1") == 0;
}

// The variables the fallback set, its marker under both names: n of them into `out` (at least 4).
static inline int mb_linux_sw_fallback_vars(const char **out, char *old, size_t old_cap) {
  int n = 0;
  out[n++] = "INVAR_SW_FALLBACK";
  if (invar_env_old_name("INVAR_SW_FALLBACK", old, old_cap)) out[n++] = old;
  out[n++] = "LIBGL_ALWAYS_SOFTWARE";
  out[n++] = "LP_NUM_THREADS";
  return n;
}

// This environment without the fallback's variables where this run is on it, else NULL (spawn with the environment as
// it is); g_strfreev it.
static inline char **mb_linux_clean_spawn_env(void) {
  if (!mb_linux_sw_fallback()) return NULL;
  const char *vars[4];
  char old[64];
  int n = mb_linux_sw_fallback_vars(vars, old, sizeof old);
  char **env = g_get_environ();
  for (int i = 0; i < n; i++) env = g_environ_unsetenv(env, vars[i]);
  return env;
}
