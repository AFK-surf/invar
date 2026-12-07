// Strips software-rendering fallback environment variables injected by linux_try_software_reexec()
// when spawning external tools or relaunching after an in-place app update.
#pragma once

#include <glib.h>

static inline char **mb_linux_clean_spawn_env(void) {
  if (g_strcmp0(g_getenv("INVAR_SW_FALLBACK"), "1") != 0) return NULL;
  char **env = g_get_environ();
  env = g_environ_unsetenv(env, "INVAR_SW_FALLBACK");
  env = g_environ_unsetenv(env, "LIBGL_ALWAYS_SOFTWARE");
  env = g_environ_unsetenv(env, "GALLIUM_DRIVER");
  env = g_environ_unsetenv(env, "LP_NUM_THREADS");
  return env;
}
