// linux_spawn_env.h: a run on the software-rendering fallback spawns programs without the fallback's variables
// (INVAR_SW_FALLBACK, LIBGL_ALWAYS_SOFTWARE, LP_NUM_THREADS); a run not on it spawns them with the environment as it is.
#include <stdio.h>
#include <stdlib.h>
#include "linux_spawn_env.h"

static int fails;

#define CHECK(cond)                                                \
  do {                                                             \
    if (!(cond)) {                                                 \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      fails++;                                                     \
    }                                                              \
  } while (0)

static void clear(void) {
  unsetenv("INVAR_SW_FALLBACK");
  unsetenv("LIBGL_ALWAYS_SOFTWARE");
  unsetenv("LP_NUM_THREADS");
}

static void set_fallback(void) {
  clear();
  setenv("INVAR_SW_FALLBACK", "1", 1);
  setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1);
  setenv("LP_NUM_THREADS", "2", 1);
  setenv("KEEP_ME", "yes", 1);
}

static void filtered(void) {
  set_fallback();
  CHECK(mb_linux_sw_fallback());
  char **env = mb_linux_clean_spawn_env();
  CHECK(env != NULL);
  if (!env) return;
  CHECK(g_environ_getenv(env, "INVAR_SW_FALLBACK") == NULL);
  CHECK(g_environ_getenv(env, "LIBGL_ALWAYS_SOFTWARE") == NULL);
  CHECK(g_environ_getenv(env, "LP_NUM_THREADS") == NULL);
  CHECK(g_strcmp0(g_environ_getenv(env, "KEEP_ME"), "yes") == 0);
  g_strfreev(env);
}

int main(void) {
  filtered();

  // the marker said otherwise: not on the fallback, nothing taken out
  set_fallback();
  setenv("INVAR_SW_FALLBACK", "0", 1);
  CHECK(!mb_linux_sw_fallback());
  CHECK(mb_linux_clean_spawn_env() == NULL);

  clear();
  CHECK(!mb_linux_sw_fallback());
  CHECK(mb_linux_clean_spawn_env() == NULL);

  const char *vars[3];
  CHECK(mb_linux_sw_fallback_vars(vars) == 3);

  if (fails) return 1;
  printf("linux_spawn_env_test: OK\n");
  return 0;
}
