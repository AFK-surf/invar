// Guard-page unit test for 4-byte `FixedArray[Int]` FFI entrypoints in `pion_mb_compat.c`:
// `pion_host_glyphs_ahead` and `pion_host_shader_run`.
// Places each packed int32_t input directly before a `PROT_NONE` guard page so any 8-byte
// stride over-read faults immediately, and checks that every even and odd slot arrives intact.
#if !defined(_WIN32)
#define _DEFAULT_SOURCE
#endif
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
      abort();                                                               \
    }                                                                        \
  } while (0)

extern void pion_host_glyphs_ahead(int32_t *keys, int32_t n);
extern int32_t pion_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                                    const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids,
                                    int32_t n_tex, int32_t flags);

static int g_ahead_calls = 0;
static int32_t g_ahead_n = 0;
static int32_t g_ahead_keys[512];

void mb_host_glyphs_ahead(int32_t *keys, int32_t n) {
  g_ahead_calls++;
  g_ahead_n = n;
  CHECK(n >= 0 && n <= 512);
  for (int32_t i = 0; i < n; i++) g_ahead_keys[i] = keys[i];
}

static int g_shader_calls = 0;
static int32_t g_shader_nt = 0;
static int32_t g_shader_tids[4];

int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                           const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids,
                           int32_t n_tex, int32_t flags) {
  (void)shader_id;
  (void)target_layer_id;
  (void)pw;
  (void)ph;
  (void)uniforms;
  (void)n_uniforms;
  (void)flags;
  g_shader_calls++;
  g_shader_nt = n_tex;
  CHECK(n_tex >= 0 && n_tex <= 4);
  for (int32_t i = 0; i < n_tex; i++) g_shader_tids[i] = tex_ids[i];
  return 1;
}

int main(void) {
  long raw_ps = sysconf(_SC_PAGESIZE);
  CHECK(raw_ps > 0);
  size_t ps = (size_t)raw_ps;
#ifdef MAP_ANON
  int flags = MAP_PRIVATE | MAP_ANON;
#else
  int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#endif
  char *buf = (char *)mmap(NULL, ps * 2, PROT_READ | PROT_WRITE, flags, -1, 0);
  CHECK(buf != MAP_FAILED);
  CHECK(mprotect(buf + ps, ps, PROT_NONE) == 0);

  // 1. Small batch placed flush against the PROT_NONE guard page (includes key 0, odd indices,
  //    paint-priority bit 1<<30, and negative sentinel).
  {
    const int32_t expected[6] = {0, 101, 202, 303, (1 << 30) | 404, -1};
    int32_t *keys = (int32_t *)(buf + ps - sizeof(expected));
    memcpy(keys, expected, sizeof(expected));
    g_ahead_calls = 0;
    pion_host_glyphs_ahead(keys, 6);
    CHECK(g_ahead_calls == 1);
    CHECK(g_ahead_n == 6);
    for (int i = 0; i < 6; i++) CHECK(g_ahead_keys[i] == expected[i]);
  }

  // 2. Large batch (300 keys) placed flush against the guard page.
  {
    const int32_t n = 300;
    int32_t *keys = (int32_t *)(buf + ps - (size_t)n * sizeof(int32_t));
    for (int32_t i = 0; i < n; i++) keys[i] = 1000 + i * 7 + (i & 1);
    g_ahead_calls = 0;
    pion_host_glyphs_ahead(keys, n);
    CHECK(g_ahead_calls == 1);
    CHECK(g_ahead_n == n);
    for (int32_t i = 0; i < n; i++) CHECK(g_ahead_keys[i] == 1000 + i * 7 + (i & 1));
  }

  // 3. NULL / non-positive counts must be no-ops.
  g_ahead_calls = 0;
  pion_host_glyphs_ahead(NULL, 4);
  pion_host_glyphs_ahead((int32_t *)buf, 0);
  pion_host_glyphs_ahead((int32_t *)buf, -3);
  CHECK(g_ahead_calls == 0);

  // 4. `pion_host_shader_run` reads exactly `min(n_tex, 4)` packed int32_t texture IDs flush
  //    against the guard page (both exact 4 and >4 clamp).
  {
    const int32_t expected[4] = {11, 22, 33, 44};
    int32_t *tids = (int32_t *)(buf + ps - sizeof(expected));
    memcpy(tids, expected, sizeof(expected));
    g_shader_calls = 0;
    CHECK(pion_host_shader_run(1, 2, 16, 16, NULL, 0, tids, 4, 0) == 1);
    CHECK(g_shader_calls == 1);
    CHECK(g_shader_nt == 4);
    for (int i = 0; i < 4; i++) CHECK(g_shader_tids[i] == expected[i]);

    // Clamping n_tex > 4 must NOT read past index 3 into the guard page.
    CHECK(pion_host_shader_run(1, 2, 16, 16, NULL, 0, tids, 8, 0) == 1);
    CHECK(g_shader_calls == 2);
    CHECK(g_shader_nt == 4);
    for (int i = 0; i < 4; i++) CHECK(g_shader_tids[i] == expected[i]);

    // NULL tex_ids with n_tex > 0 must fail safely without calling mb_host_shader_run.
    CHECK(pion_host_shader_run(1, 2, 16, 16, NULL, 0, NULL, 2, 0) == 0);
    CHECK(g_shader_calls == 2);
  }

  CHECK(munmap(buf, ps * 2) == 0);
  printf("compat_int32_stride_test: all assertions passed\n");
  return 0;
}
