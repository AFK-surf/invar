/* Unit, negative-validation, lifecycle-balance, and fixed-seed fuzz tests for
 * `packages/host/native/gpu3d_exec.h`.
 * Build & run with ASan + UBSan:
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined
 *      -fno-sanitize-recover=undefined -Ipackages/host/native
 *      packages/host/tests/gpu3d_exec_test.c -lm -o target/gpu3d_exec_test && target/gpu3d_exec_test
 */
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// Test-only malloc failure injection hook scoped strictly to `gpu3d_exec.h`.
// Set `g_test_malloc_fail_at > 0` to fail the Nth `malloc` call inside `gpu3d_exec.h`.
static int g_test_malloc_fail_at = 0;
static int g_test_malloc_calls = 0;

static void *test_gpu3d_malloc_hook(size_t sz) {
  g_test_malloc_calls++;
  if (g_test_malloc_fail_at > 0) {
    if (--g_test_malloc_fail_at == 0) return NULL;
  }
  return malloc(sz);
}

#define malloc(sz) test_gpu3d_malloc_hook(sz)
#include "gpu3d_exec.h"
#undef malloc

// ---- Strict mock backend with handle-kind tracking, create/destroy counts, and pass parser ----

#define MOCK_MAXH 4000000
static uint8_t g_hkind[MOCK_MAXH]; // 0 dead, 1 buf, 2 samp, 3 pipe, 4 rt, 5 tex
static int64_t g_next_h = 0;
static int g_live[6];
static int64_t g_created[6];
static int64_t g_destroyed[6];
static int g_pass_calls = 0;
static int g_device_closes = 0;
static int g_last_has_cc = -1;
static float g_last_cc[4] = {-1.0f, -1.0f, -1.0f, -1.0f};
static int32_t g_last_pipe_color_fmt = -1;
static int g_flaky_rate = 0;
static int g_fail_next_pass = 0;

#define CHECK(cond)                                                                                   \
  do {                                                                                                \
    if (!(cond)) {                                                                                    \
      fprintf(stderr, "gpu3d_exec_test FAIL at %s:%d: %s\n", __FILE__, __LINE__, #cond);              \
      abort();                                                                                        \
    }                                                                                                 \
  } while (0)

static void mock_reset_state(void) {
  memset(g_hkind, 0, sizeof(g_hkind));
  g_next_h = 0;
  memset(g_live, 0, sizeof(g_live));
  memset(g_created, 0, sizeof(g_created));
  memset(g_destroyed, 0, sizeof(g_destroyed));
  g_pass_calls = 0;
  g_device_closes = 0;
  g_last_has_cc = -1;
  g_last_pipe_color_fmt = -1;
  g_flaky_rate = 0;
  g_fail_next_pass = 0;
}

static int mock_flaky(void) { return g_flaky_rate && (rand() % 100) < g_flaky_rate; }

static int64_t mock_mk(int k) {
  CHECK(g_next_h + 1 < MOCK_MAXH);
  g_hkind[++g_next_h] = (uint8_t)k;
  g_live[k]++;
  g_created[k]++;
  return g_next_h;
}

static void mock_kill(int64_t h, int k) {
  CHECK(h > 0 && h < MOCK_MAXH && g_hkind[h] == k);
  g_hkind[h] = 0;
  g_live[k]--;
  g_destroyed[k]++;
}

static void mock_need(int64_t h, int k) { CHECK(h > 0 && h < MOCK_MAXH && g_hkind[h] == k); }

static const char *mock_backend_name(void) { return "mock-metal"; }
static void mock_free(void *p) { free(p); }

static int64_t mock_device_adopt(const mb_gpu3d_host_device *h, char **err) {
  (void)err;
  CHECK(h && h->struct_size >= sizeof(mb_gpu3d_host_device) && h->device != NULL);
  return 999999;
}

static int mock_device_caps(int64_t dev, mb_gpu3d_host_caps *out, char **err) {
  (void)dev;
  (void)err;
  CHECK(out && out->struct_size >= sizeof(mb_gpu3d_host_caps));
  out->max_texture_dim = 16384;
  out->msaa_4x = 1;
  out->float_targets = 1;
  out->float_msaa = 1;
  out->depth_resolve_4x = 1;
  out->bgra8_targets = 1;
  return 0;
}

static void mock_device_close(int64_t dev) {
  (void)dev;
  g_device_closes++;
  for (int64_t i = 1; i <= g_next_h; i++) {
    if (g_hkind[i]) {
      g_live[g_hkind[i]]--;
      g_destroyed[g_hkind[i]]++;
      g_hkind[i] = 0;
    }
  }
  g_next_h = 0;
}

static int64_t mock_buf_new(int64_t dev, int u, const void *d, int64_t l, char **err) {
  (void)dev;
  (void)u;
  (void)d;
  (void)l;
  (void)err;
  return mock_flaky() ? -1 : mock_mk(1);
}
static int mock_buf_upd(int64_t dev, int64_t b, int64_t off, const void *d, int64_t l, char **err) {
  (void)dev;
  (void)off;
  (void)d;
  (void)l;
  (void)err;
  mock_need(b, 1);
  return 0;
}
static void mock_buf_del(int64_t dev, int64_t b) {
  (void)dev;
  mock_kill(b, 1);
}
static int64_t mock_tex_wrap(int64_t dev, const mb_gpu3d_host_texture *t, char **err) {
  (void)dev;
  (void)err;
  CHECK(t && t->texture != NULL);
  return mock_flaky() ? -1 : mock_mk(5);
}
static void mock_tex_del(int64_t dev, int64_t t) {
  (void)dev;
  mock_kill(t, 5);
}
static int64_t mock_samp_new(int64_t dev, int a, int b, int c, int d, int f, char **err) {
  (void)dev;
  (void)a;
  (void)b;
  (void)c;
  (void)d;
  (void)f;
  (void)err;
  return mock_flaky() ? -1 : mock_mk(2);
}
static void mock_samp_del(int64_t dev, int64_t s) {
  (void)dev;
  mock_kill(s, 2);
}
static int64_t mock_rt_wrap(int64_t dev, const mb_gpu3d_host_texture *t, int df, int s, char **err) {
  (void)dev;
  (void)df;
  (void)s;
  (void)err;
  CHECK(t && t->texture != NULL);
  return mock_flaky() ? -1 : mock_mk(4);
}
static void mock_rt_del(int64_t dev, int64_t r) {
  (void)dev;
  mock_kill(r, 4);
}
static int64_t mock_pipe_new(int64_t dev, const void *d, int64_t l, char **err) {
  (void)dev;
  (void)err;
  if (mock_flaky()) return -1;
  size_t off = 0;
  if (d && l > 0 && mb_gpu3d_find_pipeline_color_fmt_offset((const uint8_t *)d, (size_t)l, &off)) {
    int32_t fmt = -1;
    memcpy(&fmt, (const uint8_t *)d + off, 4);
    g_last_pipe_color_fmt = fmt;
  }
  return mock_mk(3);
}
static void mock_pipe_del(int64_t dev, int64_t p) {
  (void)dev;
  mock_kill(p, 3);
}

static int32_t m_rd32(const uint8_t *p, int64_t len, int64_t *pos) {
  CHECK(*pos + 4 <= len);
  int32_t v;
  memcpy(&v, p + *pos, 4);
  *pos += 4;
  return v;
}
static int64_t m_rd64(const uint8_t *p, int64_t len, int64_t *pos) {
  CHECK(*pos + 8 <= len);
  int64_t v;
  memcpy(&v, p + *pos, 8);
  *pos += 8;
  return v;
}

static int mock_render_pass(int64_t dev, int64_t rt, const void *pass, int64_t len, void *cmd, char **err) {
  (void)dev;
  (void)cmd;
  (void)err;
  mock_need(rt, 4);
  g_pass_calls++;
  const uint8_t *p = (const uint8_t *)pass;
  int64_t pos = 0;
  int32_t hc = m_rd32(p, len, &pos);
  g_last_has_cc = hc;
  for (int i = 0; i < 4; i++) {
    int32_t bits = m_rd32(p, len, &pos);
    memcpy(&g_last_cc[i], &bits, 4);
  }
  int32_t hd = m_rd32(p, len, &pos);
  (void)m_rd32(p, len, &pos);
  CHECK((hc == 0 || hc == 1) && (hd == 0 || hd == 1));
  for (int i = 0; i < 4; i++) (void)m_rd32(p, len, &pos);
  int32_t nd = m_rd32(p, len, &pos);
  CHECK(nd >= 0 && nd <= MB_GPU3D_MAX_DRAWS);
  for (int d = 0; d < nd; d++) {
    mock_need(m_rd64(p, len, &pos), 3);
    mock_need(m_rd64(p, len, &pos), 1);
    int64_t ib = m_rd64(p, len, &pos);
    if (ib) mock_need(ib, 1);
    int32_t ib_u32 = m_rd32(p, len, &pos);
    CHECK(ib_u32 == 0 || ib_u32 == 1);
    (void)m_rd32(p, len, &pos);
    (void)m_rd32(p, len, &pos);
    int32_t nu = m_rd32(p, len, &pos);
    CHECK(nu >= 0 && nu <= 16);
    for (int u = 0; u < nu; u++) {
      int32_t s = m_rd32(p, len, &pos);
      CHECK(s >= 0 && s < 16);
      mock_need(m_rd64(p, len, &pos), 1);
    }
    int32_t nt = m_rd32(p, len, &pos);
    CHECK(nt >= 0 && nt <= 16);
    for (int t = 0; t < nt; t++) {
      int32_t ts = m_rd32(p, len, &pos);
      int32_t ss = m_rd32(p, len, &pos);
      CHECK(ts >= 0 && ts < 16 && ss >= 0 && ss < 16);
      mock_need(m_rd64(p, len, &pos), 5);
      mock_need(m_rd64(p, len, &pos), 2);
    }
    int32_t hsc = m_rd32(p, len, &pos);
    (void)m_rd32(p, len, &pos);
    (void)m_rd32(p, len, &pos);
    int32_t sw = m_rd32(p, len, &pos);
    int32_t sh = m_rd32(p, len, &pos);
    CHECK(hsc == 0 || hsc == 1);
    if (hsc) CHECK(sw >= 0 && sh >= 0);
  }
  if (nd > 0) {
    for (int d = 0; d < nd; d++) {
      int32_t ic = m_rd32(p, len, &pos);
      int32_t nvb = m_rd32(p, len, &pos);
      CHECK(ic >= 0 && ic <= MB_GPU3D_MAX_INSTANCES && nvb >= 1 && nvb <= MB_GPU3D_MAX_VERTEX_BUFFERS);
      for (int k = 1; k < nvb; k++) mock_need(m_rd64(p, len, &pos), 1);
    }
  }
  CHECK(pos == len);
  if (g_fail_next_pass) {
    g_fail_next_pass = 0;
    return -1;
  }
  return 0;
}

static const mb_gpu3d_host_api MOCK_API = {
    .struct_size = sizeof(mb_gpu3d_host_api),
    .version = 1,
    .backend_name = mock_backend_name,
    .free_fn = mock_free,
    .device_adopt = mock_device_adopt,
    .device_caps = mock_device_caps,
    .device_close = mock_device_close,
    .buffer_new = mock_buf_new,
    .buffer_update = mock_buf_upd,
    .buffer_destroy = mock_buf_del,
    .texture_wrap = mock_tex_wrap,
    .texture_destroy = mock_tex_del,
    .sampler_new = mock_samp_new,
    .sampler_destroy = mock_samp_del,
    .rt_wrap = mock_rt_wrap,
    .rt_destroy = mock_rt_del,
    .pipeline_new = mock_pipe_new,
    .pipeline_destroy = mock_pipe_del,
    .render_pass_host = mock_render_pass,
};

// ---- Helper byte builder ----

typedef struct {
  uint8_t b[8192];
  size_t n;
} wbuf_t;

static void w_i32(wbuf_t *w, int32_t v) {
  CHECK(w->n + 4 <= sizeof(w->b));
  memcpy(w->b + w->n, &v, 4);
  w->n += 4;
}
static void w_f32(wbuf_t *w, float v) {
  CHECK(w->n + 4 <= sizeof(w->b));
  memcpy(w->b + w->n, &v, 4);
  w->n += 4;
}
static void w_str(wbuf_t *w, const char *s) {
  int32_t n = (int32_t)strlen(s);
  w_i32(w, n);
  CHECK(w->n + (size_t)n <= sizeof(w->b));
  if (n > 0) memcpy(w->b + w->n, s, (size_t)n);
  w->n += (size_t)n;
}

static void w_pass_hdr(wbuf_t *w, int32_t has_cc, float r, float g, float b, float a, int32_t has_cd, float cd,
                       int32_t vx, int32_t vy, int32_t vw, int32_t vh, int32_t nd) {
  w->n = 0;
  w_i32(w, has_cc);
  w_f32(w, r);
  w_f32(w, g);
  w_f32(w, b);
  w_f32(w, a);
  w_i32(w, has_cd);
  w_f32(w, cd);
  w_i32(w, vx);
  w_i32(w, vy);
  w_i32(w, vw);
  w_i32(w, vh);
  w_i32(w, nd);
}

static void w_draw_simple(wbuf_t *w, int32_t pipe_id, int32_t n_vb, const int32_t *vbs, int32_t ib_id, int32_t ib_u32,
                          int32_t count, int32_t first, int32_t inst, int32_t n_u, const int32_t *u_slots,
                          const int32_t *u_ids, int32_t n_t, const int32_t *t_slots, const int32_t *s_slots,
                          const int32_t *t_ids, const int32_t *s_ids, int32_t has_sc, int32_t sx, int32_t sy,
                          int32_t sw, int32_t sh) {
  w_i32(w, pipe_id);
  w_i32(w, n_vb);
  for (int32_t i = 0; i < n_vb; i++) w_i32(w, vbs[i]);
  w_i32(w, ib_id);
  w_i32(w, ib_u32);
  w_i32(w, count);
  w_i32(w, first);
  w_i32(w, inst);
  w_i32(w, n_u);
  for (int32_t i = 0; i < n_u; i++) {
    w_i32(w, u_slots[i]);
    w_i32(w, u_ids[i]);
  }
  w_i32(w, n_t);
  for (int32_t i = 0; i < n_t; i++) {
    w_i32(w, t_slots[i]);
    w_i32(w, s_slots[i]);
    w_i32(w, t_ids[i]);
    w_i32(w, s_ids[i]);
  }
  w_i32(w, has_sc);
  w_i32(w, sx);
  w_i32(w, sy);
  w_i32(w, sw);
  w_i32(w, sh);
}

static int g_tex_a = 1, g_tex_b = 2, g_tex_c = 3;
static void *g_tid42_ptr = &g_tex_b;

static int test_lookup_tex(void *ctx, int32_t tid, mb_gpu3d_host_texture *out) {
  void *target_ptr = ctx;
  memset(out, 0, sizeof(*out));
  out->struct_size = (uint32_t)sizeof(*out);
  out->w = 32;
  out->h = 32;
  out->fmt = MB_GPU3D_FMT_BGRA8_UNORM;
  out->levels = 1;
  if (tid == 42) {
    out->texture = g_tid42_ptr;
    return 1;
  }
  if (tid == 77) {
    // Distinct tid that aliases the target texture pointer (for X03).
    out->texture = target_ptr;
    return 1;
  }
  if (tid == 1001) {
    // Same tid as target_layer_id=1 + layer_tex_base=1000, but different pointer (for X02).
    out->texture = &g_tex_c;
    return 1;
  }
  return 0;
}

// ---- Deterministic tests covering X01–X30, #5, #6, and create/destroy balance ----

static void test_hashmap_tombstones(void) {
  // Covers X11: linear probing must preserve tombstones so later keys in a probe chain stay reachable.
  mb_gpu3d_id_map m;
  memset(&m, 0, sizeof(m));
  // With initial cap=16, keys 1, 17, 33 all hash near each other; test a wide stride of colliding hashes.
  int64_t old_v = 0;
  for (int32_t k = 1; k <= 64; k++) CHECK(mb_gpu3d_map_set(&m, k, (int64_t)k * 10, &old_v));
  for (int32_t k = 1; k <= 64; k += 2) CHECK(mb_gpu3d_map_del(&m, k) == (int64_t)k * 10);
  for (int32_t k = 2; k <= 64; k += 2) CHECK(mb_gpu3d_map_get(&m, k) == (int64_t)k * 10);
  for (int32_t k = 1; k <= 64; k += 2) CHECK(mb_gpu3d_map_get(&m, k) == 0);
  // Also explicitly force hash collision mod cap (cap=128 after 64 inserts):
  // find two distinct keys with identical (mb_gpu3d_hash_i32(k) & (cap-1)).
  size_t mask = m.cap - 1u;
  int32_t k1 = 1000, k2 = -1;
  uint32_t h1 = mb_gpu3d_hash_i32(k1) & (uint32_t)mask;
  for (int32_t cand = 1001; cand < 100000; cand++) {
    if ((mb_gpu3d_hash_i32(cand) & (uint32_t)mask) == h1) {
      k2 = cand;
      break;
    }
  }
  CHECK(k2 > 0);
  CHECK(mb_gpu3d_map_set(&m, k1, 111, &old_v));
  CHECK(mb_gpu3d_map_set(&m, k2, 222, &old_v));
  CHECK(mb_gpu3d_map_del(&m, k1) == 111);
  CHECK(mb_gpu3d_map_get(&m, k2) == 222);
  mb_gpu3d_map_free(&m);
}

static void test_pipeline_rgba8_bgra8_patch(void) {
  // Covers X15: RGBA8_UNORM (0) is patched to BGRA8_UNORM (7) when host_color_fmt == BGRA8_UNORM.
  mock_reset_state();
  mb_gpu3d_exec ex;
  memset(&ex, 0, sizeof(ex));
  int dummy_dev = 1;
  CHECK(mb_gpu3d_exec_init(&ex, &MOCK_API, MB_GPU3D_HOST_METAL, &dummy_dev, NULL, MB_GPU3D_FMT_BGRA8_UNORM, 1000));
  wbuf_t pd = {0};
  w_str(&pd, "");
  w_str(&pd, "");
  w_str(&pd, "vertex void v() {}");
  w_str(&pd, "v");
  w_str(&pd, "f");
  w_i32(&pd, 0); // n_ub
  w_i32(&pd, 0); // n_tb
  w_i32(&pd, 0); // stride
  w_i32(&pd, 0); // n_attrs
  w_i32(&pd, MB_GPU3D_FMT_RGBA8_UNORM); // color_format
  for (int i = 0; i < 14; i++) w_i32(&pd, 0);
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 1, pd.b, (int64_t)pd.n));
  CHECK(g_last_pipe_color_fmt == MB_GPU3D_FMT_BGRA8_UNORM);
  mb_gpu3d_exec_reset(&ex);
  CHECK(g_live[3] == 0 && g_created[3] == g_destroyed[3]);
}

static void test_all_validations_and_lifecycle(void) {
  mock_reset_state();
  mb_gpu3d_exec ex;
  memset(&ex, 0, sizeof(ex));
  int dummy_dev = 1, dummy_cmd = 1;
  CHECK(mb_gpu3d_exec_init(&ex, &MOCK_API, MB_GPU3D_HOST_METAL, &dummy_dev, NULL, MB_GPU3D_FMT_BGRA8_UNORM, 1000));

  uint8_t data[16] = {1};
  // Create valid resources: vb=1, ib=2, ub=3, extra_vb=4..12, samp=10, pipe=20
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, sizeof(data)));
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 2, 1, data, sizeof(data)));
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 3, 3, data, sizeof(data)));
  for (int32_t k = 4; k <= 12; k++) CHECK(mb_gpu3d_exec_buffer_create(&ex, k, 0, data, sizeof(data)));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 10, 0, 0, 1, 1, 0));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 20, data, sizeof(data)));

  mb_gpu3d_host_texture tgt;
  memset(&tgt, 0, sizeof(tgt));
  tgt.struct_size = (uint32_t)sizeof(tgt);
  tgt.texture = &g_tex_a;
  tgt.w = 64;
  tgt.h = 48;
  tgt.fmt = MB_GPU3D_FMT_BGRA8_UNORM;
  tgt.levels = 1;

  wbuf_t w = {0};
  int32_t vb1[1] = {1};
  int32_t u0[1] = {0}, uid3[1] = {3};
  int32_t t0[1] = {0}, s0[1] = {0}, tid42[1] = {42}, sid10[1] = {10};

  // Baseline valid 1-draw pass (1x, no depth, target_is_new=1 with has_cc=0 -> forced transparent black)
  w_pass_hdr(&w, 0, 0.5f, 0.5f, 0.5f, 1.0f, 0, 1.0f, 0, 0, 64, 48, 1);
  w_draw_simple(&w, 20, 1, vb1, 2, 0, 3, 0, 1, 1, u0, uid3, 1, t0, s0, tid42, sid10, 1, 0, 0, 32, 32);
  g_pass_calls = 0;
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &tgt, 1, MB_GPU3D_FMT_NONE, 1, w.b, (int64_t)w.n, test_lookup_tex, tgt.texture,
                           &dummy_cmd));
  CHECK(g_pass_calls == 1);
  CHECK(g_last_has_cc == 1 && g_last_cc[0] == 0.0f && g_last_cc[1] == 0.0f && g_last_cc[2] == 0.0f &&
        g_last_cc[3] == 0.0f);
  CHECK(g_live[5] == 0 && g_created[5] == g_destroyed[5]); // transient input tex destroyed

  // Existing target (target_is_new=0) preserves has_cc=0
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, MB_GPU3D_FMT_NONE, 1, w.b, (int64_t)w.n, test_lookup_tex, tgt.texture,
                           &dummy_cmd));
  CHECK(g_last_has_cc == 0);

  // Even if render_pass_host fails, transient input tex wrapper is still destroyed
  g_fail_next_pass = 1;
  CHECK(!mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, MB_GPU3D_FMT_NONE, 1, w.b, (int64_t)w.n, test_lookup_tex, tgt.texture,
                            &dummy_cmd));
  CHECK(g_live[5] == 0 && g_created[5] == g_destroyed[5]);

  // Helper macro: assert pass is rejected AND mock render_pass_host was NOT called, tex balance holds
#define EXPECT_REJECT(df, smp)                                                                              \
  do {                                                                                                      \
    int before_calls = g_pass_calls;                                                                        \
    CHECK(!mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, (df), (smp), w.b, (int64_t)w.n, test_lookup_tex,             \
                              tgt.texture, &dummy_cmd));                                                    \
    CHECK(g_pass_calls == before_calls);                                                                    \
    CHECK(g_live[5] == 0 && g_created[5] == g_destroyed[5]);                                                \
  } while (0)

  // X01: trailing bytes after valid 1-draw pass
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
  w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  w_i32(&w, 0x12345678);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);

  // X02: self-sampling via tid == target_tid (1001 == 1000 + 1), even with different texture ptr
  {
    int32_t self_tid[1] = {1001};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, self_tid, sid10, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  }

  // X03: self-sampling via htex.texture == target->texture (distinct tid 77)
  {
    int32_t alias_tid[1] = {77};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, alias_tid, sid10, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  }

  // X04: duplicate uniform slot
  {
    int32_t us[2] = {2, 2}, ui[2] = {3, 3};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 2, us, ui, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  }

  // X05: duplicate texture slot
  {
    int32_t ts[2] = {1, 1}, ss[2] = {0, 1}, ti[2] = {42, 42}, si[2] = {10, 10};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 2, ts, ss, ti, si, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  }

  // X06 & #5: n_draws > MB_GPU3D_MAX_DRAWS and tiny payload claiming huge n_draws (must not grow tails_cap!)
  {
    size_t cap_before = ex.tails_cap;
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, MB_GPU3D_MAX_DRAWS + 1);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
    CHECK(ex.tails_cap == cap_before);

    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, MB_GPU3D_MAX_DRAWS);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
    CHECK(ex.tails_cap == cap_before); // #5: rejected before realloc
  }

  // X07: 4x MSAA without clear_color
  w_pass_hdr(&w, 0, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 4);

  // X08: depth without clear_depth
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_DEPTH32_FLOAT, 1);

  // X09: unresolved pipeline id
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
  w_draw_simple(&w, 999, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);

  // X10: unresolved vertex buffer id (stream 0 and extra stream 1)
  {
    int32_t bad_vb[1] = {999};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 1, bad_vb, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);

    int32_t bad_vb2[2] = {1, 999};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 2, bad_vb2, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  }

  // X18: viewport out of bounds
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 1, 0, 64, 48, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 1, 64, 48, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);

  // X19: instance_count > MB_GPU3D_MAX_INSTANCES
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
  w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, MB_GPU3D_MAX_INSTANCES + 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0,
                0, 0, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);

  // X20: unresolved uniform buffer id
  {
    int32_t bad_u[1] = {999};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 1, u0, bad_u, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  }

  // X21: unresolved sampler id
  {
    int32_t bad_s[1] = {999};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, tid42, bad_s, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  }

  // X22: unresolved index buffer id
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
  w_draw_simple(&w, 20, 1, vb1, 999, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);

  // X23: index_is_u32 not in {0, 1}
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
  w_draw_simple(&w, 20, 1, vb1, 2, 2, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);

  // X24: clear_depth outside [0, 1]
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 1, -0.01f, 0, 0, 64, 48, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_DEPTH32_FLOAT, 1);
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 1, 1.01f, 0, 0, 64, 48, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_DEPTH32_FLOAT, 1);

  // X25: non-finite clear_color
  w_pass_hdr(&w, 1, INFINITY, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  w_pass_hdr(&w, 1, NAN, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 0);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);

  // X28: n_vb > 8 (memory safety: would overflow extra_vbs[7])
  {
    int32_t vbs9[9] = {1, 4, 5, 6, 7, 8, 9, 10, 11};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 9, vbs9, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  }

  // X29: uniform slot >= 16 (UB shift `1u << slot`) and texture slot >= 16
  {
    int32_t bad_uslot[1] = {16};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 1, bad_uslot, uid3, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);

    int32_t bad_tslot[1] = {16};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
    w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, bad_tslot, s0, tid42, sid10, 0, 0, 0, 0, 0);
    EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  }

  // X30: invalid scissor (has_sc=2, sw=-1, sh=-1)
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
  w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 2, 0, 0, 10, 10);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
  w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 1, 0, 0, -1, 10);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 64, 48, 1);
  w_draw_simple(&w, 20, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 1, 0, 0, 10, -1);
  EXPECT_REJECT(MB_GPU3D_FMT_NONE, 1);

#undef EXPECT_REJECT

  // X13, X14 & #6: RT cache keeps at most one wrapper per layer; switching (depth_fmt, samples) or
  // texture evicts the old RT and keeps rt_mem_bytes exact.
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 1, 1.0f, 0, 0, 64, 48, 0);
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, w.b, (int64_t)w.n, test_lookup_tex,
                           tgt.texture, &dummy_cmd));
  // 64*48 * (4*4 msaa color + 4*4 msaa depth + 4 resolved depth) = 3072 * 36 = 110592
  CHECK(g_live[4] == 1 && ex.rt_len == 1);
  CHECK(mb_gpu3d_exec_rt_mem_bytes(&ex) == 64u * 48u * 36u);

  // Switch back to 1x + depth on same layer/tex -> old 4x RT evicted, only 1 live RT, mem = 64*48*4
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, w.b, (int64_t)w.n, test_lookup_tex,
                           tgt.texture, &dummy_cmd));
  CHECK(g_live[4] == 1 && ex.rt_len == 1);
  CHECK(mb_gpu3d_exec_rt_mem_bytes(&ex) == 64u * 48u * 4u);

  // Only a pass into the same target makes nothing for it: the same in every part, of the same layer.
  CHECK(mb_gpu3d_exec_rt_wrapped(&ex, 1, &tgt, MB_GPU3D_FMT_DEPTH32_FLOAT, 1));
  CHECK(!mb_gpu3d_exec_rt_wrapped(&ex, 2, &tgt, MB_GPU3D_FMT_DEPTH32_FLOAT, 1));
  CHECK(!mb_gpu3d_exec_rt_wrapped(&ex, 1, &tgt, MB_GPU3D_FMT_NONE, 1));
  CHECK(!mb_gpu3d_exec_rt_wrapped(&ex, 1, &tgt, MB_GPU3D_FMT_DEPTH32_FLOAT, 4));
  for (int part = 0; part < 5; part++) {
    mb_gpu3d_host_texture other = tgt;
    if (part == 0) other.texture = &g_tex_b;
    else *(part == 1 ? &other.w : part == 2 ? &other.h : part == 3 ? &other.fmt : &other.levels) += 1;
    CHECK(!mb_gpu3d_exec_rt_wrapped(&ex, 1, &other, MB_GPU3D_FMT_DEPTH32_FLOAT, 1));
  }

  // Swap backing texture on same layer -> old RT evicted
  int64_t rt_del_before = g_destroyed[4];
  tgt.texture = &g_tex_b;
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, w.b, (int64_t)w.n, test_lookup_tex,
                           tgt.texture, &dummy_cmd));
  CHECK(g_destroyed[4] == rt_del_before + 1 && g_live[4] == 1);

  // X12 & X26: invalidate_layer calls rt_destroy and zeros attachment bytes
  mb_gpu3d_exec_invalidate_layer(&ex, 1);
  CHECK(g_live[4] == 0 && ex.rt_len == 0 && mb_gpu3d_exec_rt_mem_bytes(&ex) == 0);
  CHECK(!mb_gpu3d_exec_rt_wrapped(&ex, 1, &tgt, MB_GPU3D_FMT_DEPTH32_FLOAT, 1));
  CHECK(g_created[4] == g_destroyed[4]);

  // Full reset leaves zero live objects across all 5 handle kinds
  mb_gpu3d_exec_reset(&ex);
  for (int k = 1; k <= 5; k++) {
    CHECK(g_live[k] == 0);
    CHECK(g_created[k] == g_destroyed[k]);
  }
}

// ---- Fixed-seed fuzz test with strict mock backend & reference model ----

#define FZ_NID 96
static int g_fz_texobj[64];
static int g_fz_ref[3][FZ_NID + 4];

static int fz_ridx(int32_t id) {
  if (id > 0 && id <= FZ_NID) return id;
  if (id >= INT32_MAX - 2) return FZ_NID + 1 + (INT32_MAX - id);
  return -1;
}
static int32_t fz_iddx(int i) { return i <= FZ_NID ? i : INT32_MAX - (i - FZ_NID - 1); }

static int fz_lookup(void *ctx, int32_t tid, mb_gpu3d_host_texture *o) {
  (void)ctx;
  CHECK(tid > 0);
  if (rand() % 8 == 0) return 0;
  memset(o, 0, sizeof(*o));
  o->struct_size = (uint32_t)sizeof(*o);
  o->texture = &g_fz_texobj[((uint32_t)tid + (uint32_t)(rand() % 16 == 0)) % 64u];
  o->w = 16 << (rand() % 2);
  o->h = 16;
  o->fmt = MB_GPU3D_FMT_BGRA8_UNORM;
  o->levels = 1;
  return 1;
}

static uint8_t g_fz_blob[1 << 16];
static int64_t g_fz_blen;
static void fz_p32(int32_t v) {
  if (g_fz_blen + 4 <= (int64_t)sizeof(g_fz_blob)) {
    memcpy(g_fz_blob + g_fz_blen, &v, 4);
    g_fz_blen += 4;
  }
}
static int32_t fz_rid(void) {
  int r = rand() % 20;
  if (r == 0) return -1 - rand() % 5;
  if (r == 1) return 0;
  if (r == 2) return INT32_MAX - rand() % 3;
  return 1 + rand() % FZ_NID;
}
static int32_t fz_rsmall(int lo, int hi) {
  if (rand() % 25 == 0) return (int32_t)((uint32_t)rand() * 2654435761u);
  return lo + rand() % (hi - lo + 1);
}

static void fz_gen_pass(void) {
  g_fz_blen = 0;
  fz_p32(rand() % 6 ? 1 : fz_rsmall(0, 2));
  for (int i = 0; i < 4; i++) {
    float f = (rand() % 50 == 0) ? INFINITY : (float)(rand() % 100) / 100.0f;
    int32_t b;
    memcpy(&b, &f, 4);
    fz_p32(b);
  }
  fz_p32(rand() % 6 ? 1 : fz_rsmall(0, 2));
  {
    float f = (rand() % 30 == 0) ? 2.0f : 1.0f;
    int32_t b;
    memcpy(&b, &f, 4);
    fz_p32(b);
  }
  fz_p32(fz_rsmall(0, 4));
  fz_p32(fz_rsmall(0, 4));
  fz_p32(fz_rsmall(1, 16));
  fz_p32(fz_rsmall(1, 16));
  int nd = rand() % 20 == 0 ? fz_rsmall(0, 70000) : rand() % 6;
  fz_p32(nd);
  int real = nd > 40 ? rand() % 40 : nd;
  for (int d = 0; d < real; d++) {
    fz_p32(fz_rid());
    int nvb = rand() % 15 == 0 ? fz_rsmall(0, 12) : 1 + rand() % 3;
    fz_p32(nvb);
    int rvb = nvb < 0 || nvb > 12 ? 2 : nvb;
    for (int k = 0; k < rvb; k++) fz_p32(fz_rid());
    fz_p32(rand() % 2 ? 0 : fz_rid());
    fz_p32(fz_rsmall(0, 1));
    fz_p32(fz_rsmall(0, 30));
    fz_p32(fz_rsmall(0, 3));
    fz_p32(fz_rsmall(0, 100));
    int nu = rand() % 10 == 0 ? fz_rsmall(0, 20) : rand() % 3;
    fz_p32(nu);
    int ru = nu < 0 || nu > 20 ? 1 : nu;
    for (int u = 0; u < ru; u++) {
      fz_p32(rand() % 10 == 0 ? fz_rsmall(-2, 40) : rand() % 16);
      fz_p32(fz_rid());
    }
    int nt = rand() % 10 == 0 ? fz_rsmall(0, 20) : rand() % 3;
    fz_p32(nt);
    int rt = nt < 0 || nt > 20 ? 1 : nt;
    for (int t = 0; t < rt; t++) {
      fz_p32(rand() % 10 == 0 ? fz_rsmall(-2, 40) : rand() % 16);
      fz_p32(rand() % 16);
      fz_p32(rand() % 4 == 0 ? 1000 + rand() % 10 : fz_rid());
      fz_p32(fz_rid());
    }
    fz_p32(fz_rsmall(0, 1));
    fz_p32(fz_rsmall(-5, 5));
    fz_p32(fz_rsmall(-5, 5));
    fz_p32(fz_rsmall(-1, 10));
    fz_p32(fz_rsmall(-1, 10));
  }
  int nm = rand() % 4;
  for (int i = 0; i < nm && g_fz_blen > 0; i++) {
    int op = rand() % 4;
    if (op == 0) g_fz_blob[rand() % g_fz_blen] ^= (uint8_t)(1u << (rand() % 8));
    else if (op == 1) g_fz_blen = rand() % g_fz_blen;
    else if (op == 2 && g_fz_blen + 4 < (int64_t)sizeof(g_fz_blob)) fz_p32(rand());
    else {
      int64_t at = rand() % g_fz_blen;
      int32_t v = rand() % 3 ? 1 + rand() % FZ_NID : rand();
      if (at + 4 <= g_fz_blen) memcpy(g_fz_blob + at - (at % 4), &v, 4);
    }
  }
}

static void test_fuzz_fixed_seed(double secs) {
  mock_reset_state();
  memset(g_fz_ref, 0, sizeof(g_fz_ref));
  srand(12345u);
  static mb_gpu3d_exec ex;
  memset(&ex, 0, sizeof(ex));
  int devobj = 1;
  CHECK(mb_gpu3d_exec_init(&ex, &MOCK_API, MB_GPU3D_HOST_METAL, &devobj, NULL, MB_GPU3D_FMT_BGRA8_UNORM, 0x40000000));
  mb_gpu3d_id_map *maps[3] = {&ex.buffers, &ex.samplers, &ex.pipelines};
  uint8_t data[64] = {0};
  clock_t t0 = clock();
  long iters = 0, ok_n = 0, rej_n = 0;
  size_t max_tails_cap = 0;
  while ((double)(clock() - t0) / CLOCKS_PER_SEC < secs) {
    iters++;
    g_flaky_rate = (iters / 50000) % 3 == 1 ? 20 : 0;
    int op = rand() % 16;
    int k = rand() % 3;
    int32_t id = fz_rid();
    if (op < 4) {
      int ok = k == 0   ? mb_gpu3d_exec_buffer_create(&ex, id, rand() % 4, data, 1 + rand() % 64)
               : k == 1 ? mb_gpu3d_exec_sampler_create(&ex, id, 0, 0, 0, 0, 0)
                        : mb_gpu3d_exec_pipeline_create(&ex, id, data, 4 + rand() % 60);
      if (ok) {
        CHECK(id > 0);
        if (fz_ridx(id) > 0) g_fz_ref[k][fz_ridx(id)] = 1;
      }
    } else if (op < 8) {
      if (k == 0) mb_gpu3d_exec_buffer_destroy(&ex, id);
      else if (k == 1) mb_gpu3d_exec_sampler_destroy(&ex, id);
      else mb_gpu3d_exec_pipeline_destroy(&ex, id);
      if (fz_ridx(id) > 0) g_fz_ref[k][fz_ridx(id)] = 0;
    } else if (op < 14) {
      fz_gen_pass();
      int32_t layer = 1 + rand() % 8;
      int samples = rand() % 3 ? 4 : 1;
      if (rand() % 20 == 0) samples = rand() % 6;
      mb_gpu3d_host_texture tgt;
      memset(&tgt, 0, sizeof(tgt));
      tgt.struct_size = (uint32_t)sizeof(tgt);
      tgt.texture = &g_fz_texobj[(layer + (rand() % 4 == 0)) % 64];
      tgt.w = 16 << (rand() % 2);
      tgt.h = 16;
      tgt.fmt = MB_GPU3D_FMT_BGRA8_UNORM;
      tgt.levels = 1;
      int r = mb_gpu3d_exec_pass(&ex, layer, &tgt, rand() % 2, rand() % 2 ? MB_GPU3D_FMT_DEPTH32_FLOAT : -1, samples,
                                 g_fz_blob, g_fz_blen ? g_fz_blen : 1, fz_lookup, NULL, &devobj);
      if (r) ok_n++;
      else rej_n++;
      CHECK(g_live[5] == 0);
    } else if (op == 14) {
      mb_gpu3d_exec_invalidate_layer(&ex, 1 + rand() % 8);
    } else if (rand() % 2000 == 0) {
      mb_gpu3d_exec_reset(&ex);
      for (int a = 1; a <= 5; a++) CHECK(g_live[a] == 0);
      memset(g_fz_ref, 0, sizeof(g_fz_ref));
      CHECK(
          mb_gpu3d_exec_init(&ex, &MOCK_API, MB_GPU3D_HOST_METAL, &devobj, NULL, MB_GPU3D_FMT_BGRA8_UNORM, 0x40000000));
    }
    if ((iters & 15) == 0) {
      for (int kk = 0; kk < 3; kk++) {
        size_t cnt = 0;
        for (int i = 1; i <= FZ_NID + 3; i++) {
          int has = mb_gpu3d_map_get(maps[kk], fz_iddx(i)) > 0;
          CHECK(has == g_fz_ref[kk][i]);
          cnt += (size_t)has;
        }
        CHECK(cnt == maps[kk]->count);
      }
    }
    CHECK((int)ex.buffers.count == g_live[1] && (int)ex.samplers.count == g_live[2] &&
          (int)ex.pipelines.count == g_live[3] && (int)ex.rt_len == g_live[4] && g_live[5] == 0);
    uint64_t mem = 0;
    for (size_t i = 0; i < ex.rt_len; i++) mem += ex.rts[i].mem_bytes;
    CHECK(mem == ex.rt_mem_bytes);
    if (ex.tails_cap > max_tails_cap) max_tails_cap = ex.tails_cap;
  }
  CHECK(max_tails_cap <= 1024u); // #5: bounded by input length, never blown up to 65536
  mb_gpu3d_exec_reset(&ex);
  for (int a = 1; a <= 5; a++) {
    CHECK(g_live[a] == 0);
    CHECK(g_created[a] == g_destroyed[a]);
  }
  printf("gpu3d_exec_test: fuzz iters=%ld ok=%ld rej=%ld max_tails_cap=%zu\n", iters, ok_n, rej_n, max_tails_cap);
}

// ---- Table snapshot save/restore, clear, and pure pass scan tests ----

static void build_simple_pass(wbuf_t *w, int32_t has_cc, int32_t has_cd, int32_t vw, int32_t vh,
                              int32_t pipe_id, int32_t vb_id, int32_t ib_id, int32_t ubuf_id,
                              int32_t tid, int32_t sid) {
  w->n = 0;
  w_i32(w, has_cc);
  w_f32(w, 0.1f);
  w_f32(w, 0.2f);
  w_f32(w, 0.3f);
  w_f32(w, 1.0f);
  w_i32(w, has_cd);
  w_f32(w, 1.0f);
  w_i32(w, 0);
  w_i32(w, 0);
  w_i32(w, vw);
  w_i32(w, vh);
  w_i32(w, 1); // n_draws
  w_i32(w, pipe_id);
  w_i32(w, 1); // n_vb
  w_i32(w, vb_id);
  w_i32(w, ib_id);
  w_i32(w, 0); // ib_u32
  w_i32(w, 3); // count
  w_i32(w, 0); // first
  w_i32(w, 1); // inst_count
  if (ubuf_id > 0) {
    w_i32(w, 1);
    w_i32(w, 0);
    w_i32(w, ubuf_id);
  } else {
    w_i32(w, 0);
  }
  if (tid > 0 && sid > 0) {
    w_i32(w, 1);
    w_i32(w, 0);
    w_i32(w, 0);
    w_i32(w, tid);
    w_i32(w, sid);
  } else {
    w_i32(w, 0);
  }
  w_i32(w, 0);
  w_i32(w, 0);
  w_i32(w, 0);
  w_i32(w, 0);
  w_i32(w, 0);
}

static int g_snap_tex_obj[32];

static int snap_lookup_tex(void *ctx, int32_t tid, mb_gpu3d_host_texture *o) {
  (void)ctx;
  if (tid < 1 || tid > 20) return 0;
  memset(o, 0, sizeof(*o));
  o->struct_size = (uint32_t)sizeof(*o);
  o->texture = &g_snap_tex_obj[tid];
  o->w = 16;
  o->h = 16;
  o->fmt = MB_GPU3D_FMT_BGRA8_UNORM;
  o->levels = 1;
  return 1;
}

static void test_tables_snapshot_save_restore(void) {
  mock_reset_state();
  mb_gpu3d_exec ex;
  memset(&ex, 0, sizeof(ex));
  int devobj = 1;
  CHECK(mb_gpu3d_exec_init(&ex, &MOCK_API, MB_GPU3D_HOST_METAL, &devobj, NULL, MB_GPU3D_FMT_BGRA8_UNORM, 0x40000000));

  uint8_t data[16] = {1, 2, 3, 4};
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, 16));
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 2, 1, data, 16));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 10, 0, 0, 0, 0, 0));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 100, data, 16));

  int64_t orig_b1 = mb_gpu3d_map_get(&ex.buffers, 1);
  int64_t orig_b2 = mb_gpu3d_map_get(&ex.buffers, 2);
  int64_t orig_s10 = mb_gpu3d_map_get(&ex.samplers, 10);
  int64_t orig_p100 = mb_gpu3d_map_get(&ex.pipelines, 100);
  CHECK(orig_b1 > 0 && orig_b2 > 0 && orig_s10 > 0 && orig_p100 > 0);

  // Scenario A: save, add new objects, verify deep copy, restore with zero destroy hooks, run pass with old objects.
  mb_gpu3d_tables_snapshot snap1;
  CHECK(mb_gpu3d_exec_tables_save(&ex, &snap1));

  CHECK(mb_gpu3d_exec_buffer_create(&ex, 3, 0, data, 16));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 20, 0, 0, 0, 0, 0));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 200, data, 16));

  // Snapshot must remain isolated from mutations on `ex`.
  CHECK(snap1.buffers.count == 2 && mb_gpu3d_map_get(&snap1.buffers, 3) == 0);
  CHECK(snap1.samplers.count == 1 && mb_gpu3d_map_get(&snap1.samplers, 20) == 0);
  CHECK(snap1.pipelines.count == 1 && mb_gpu3d_map_get(&snap1.pipelines, 200) == 0);

  int64_t destroyed_before[6];
  memcpy(destroyed_before, g_destroyed, sizeof(destroyed_before));
  mb_gpu3d_exec_tables_restore(&ex, &snap1);
  for (int k = 1; k <= 5; k++) CHECK(g_destroyed[k] == destroyed_before[k]);

  CHECK(ex.buffers.count == 2);
  CHECK(mb_gpu3d_map_get(&ex.buffers, 1) == orig_b1);
  CHECK(mb_gpu3d_map_get(&ex.buffers, 2) == orig_b2);
  CHECK(mb_gpu3d_map_get(&ex.buffers, 3) == 0);
  CHECK(ex.samplers.count == 1 && mb_gpu3d_map_get(&ex.samplers, 10) == orig_s10);
  CHECK(mb_gpu3d_map_get(&ex.samplers, 20) == 0);
  CHECK(ex.pipelines.count == 1 && mb_gpu3d_map_get(&ex.pipelines, 100) == orig_p100);
  CHECK(mb_gpu3d_map_get(&ex.pipelines, 200) == 0);

  // Restored tables must execute a pass referencing the saved objects.
  wbuf_t w;
  build_simple_pass(&w, 1, 1, 16, 16, 100, 1, 0, 2, 5, 10);
  mb_gpu3d_host_texture tgt;
  memset(&tgt, 0, sizeof(tgt));
  tgt.struct_size = (uint32_t)sizeof(tgt);
  tgt.texture = &g_snap_tex_obj[31];
  tgt.w = 16;
  tgt.h = 16;
  tgt.fmt = MB_GPU3D_FMT_BGRA8_UNORM;
  tgt.levels = 1;
  int calls_before = g_pass_calls;
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, w.b, (int64_t)w.n, snap_lookup_tex, NULL,
                           &devobj));
  CHECK(g_pass_calls == calls_before + 1);
  mb_gpu3d_tables_snapshot_free(&snap1); // safe no-op after restore

  // Scenario B: save, then overwrite & delete existing keys in-place in `ex` (catches shallow copy without growth).
  mb_gpu3d_tables_snapshot snap2;
  CHECK(mb_gpu3d_exec_tables_save(&ex, &snap2));
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, 16)); // replaces handle for id=1
  mb_gpu3d_exec_buffer_destroy(&ex, 2);
  mb_gpu3d_exec_sampler_destroy(&ex, 10);
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 100, data, 16)); // replaces handle for id=100

  CHECK(mb_gpu3d_map_get(&snap2.buffers, 1) == orig_b1);
  CHECK(mb_gpu3d_map_get(&snap2.buffers, 2) == orig_b2);
  CHECK(mb_gpu3d_map_get(&snap2.samplers, 10) == orig_s10);
  CHECK(mb_gpu3d_map_get(&snap2.pipelines, 100) == orig_p100);

  memcpy(destroyed_before, g_destroyed, sizeof(destroyed_before));
  mb_gpu3d_exec_tables_restore(&ex, &snap2);
  for (int k = 1; k <= 5; k++) CHECK(g_destroyed[k] == destroyed_before[k]);
  CHECK(mb_gpu3d_map_get(&ex.buffers, 1) == orig_b1);
  CHECK(mb_gpu3d_map_get(&ex.buffers, 2) == orig_b2);
  CHECK(mb_gpu3d_map_get(&ex.samplers, 10) == orig_s10);
  CHECK(mb_gpu3d_map_get(&ex.pipelines, 100) == orig_p100);

  // Scenario C: save & free without restore must not call destroy hooks or leak.
  mb_gpu3d_tables_snapshot snap3;
  CHECK(mb_gpu3d_exec_tables_save(&ex, &snap3));
  memcpy(destroyed_before, g_destroyed, sizeof(destroyed_before));
  mb_gpu3d_tables_snapshot_free(&snap3);
  for (int k = 1; k <= 5; k++) CHECK(g_destroyed[k] == destroyed_before[k]);

  // Scenario D: allocation failure injection during save (1st=buffers, 2nd=samplers, 3rd=pipelines)
  // must return 0, zero `out`, free any partial clones without leaking, and leave `ex` untouched.
  for (int fail_at = 1; fail_at <= 3; fail_at++) {
    mb_gpu3d_tables_snapshot oom_snap;
    memset(&oom_snap, 0x5A, sizeof(oom_snap));
    memcpy(destroyed_before, g_destroyed, sizeof(destroyed_before));
    g_test_malloc_fail_at = fail_at;
    int save_ok = mb_gpu3d_exec_tables_save(&ex, &oom_snap);
    g_test_malloc_fail_at = 0;
    CHECK(!save_ok);
    CHECK(oom_snap.buffers.slots == NULL && oom_snap.buffers.cap == 0 && oom_snap.buffers.count == 0 &&
          oom_snap.buffers.used == 0);
    CHECK(oom_snap.samplers.slots == NULL && oom_snap.samplers.cap == 0 && oom_snap.samplers.count == 0 &&
          oom_snap.samplers.used == 0);
    CHECK(oom_snap.pipelines.slots == NULL && oom_snap.pipelines.cap == 0 && oom_snap.pipelines.count == 0 &&
          oom_snap.pipelines.used == 0);
    for (int k = 1; k <= 5; k++) CHECK(g_destroyed[k] == destroyed_before[k]);
    CHECK(mb_gpu3d_map_get(&ex.buffers, 1) == orig_b1);
    CHECK(mb_gpu3d_map_get(&ex.buffers, 2) == orig_b2);
    CHECK(mb_gpu3d_map_get(&ex.samplers, 10) == orig_s10);
    CHECK(mb_gpu3d_map_get(&ex.pipelines, 100) == orig_p100);
  }

  // Scenario E: tombstoned table save -> restore -> insert past rehash/grow threshold -> missing-key lookup returns.
  // Catches under-counting `used` as `count` in `mb_gpu3d_map_clone` (mutant i01), which would let live+tombstones
  // fill every slot and cause linear probing of a missing key to loop forever.
  {
    mb_gpu3d_exec ex_tomb;
    memset(&ex_tomb, 0, sizeof(ex_tomb));
    CHECK(mb_gpu3d_exec_init(&ex_tomb, &MOCK_API, MB_GPU3D_HOST_METAL, &devobj, NULL, MB_GPU3D_FMT_BGRA8_UNORM,
                             0x40000000));
    // Insert 20 buffers (initial cap=32, grow threshold used>=22) then delete 19 -> count=1, used=20, cap=32.
    for (int32_t id = 1; id <= 20; id++) CHECK(mb_gpu3d_exec_buffer_create(&ex_tomb, id, 0, data, 16));
    for (int32_t id = 1; id <= 19; id++) mb_gpu3d_exec_buffer_destroy(&ex_tomb, id);
    CHECK(ex_tomb.buffers.count == 1 && ex_tomb.buffers.used == 20 && ex_tomb.buffers.cap == 32);
    int64_t keep_h20 = mb_gpu3d_map_get(&ex_tomb.buffers, 20);
    CHECK(keep_h20 > 0);

    mb_gpu3d_tables_snapshot tomb_snap;
    CHECK(mb_gpu3d_exec_tables_save(&ex_tomb, &tomb_snap));
    CHECK(tomb_snap.buffers.count == 1 && tomb_snap.buffers.used == ex_tomb.buffers.used &&
          tomb_snap.buffers.used > tomb_snap.buffers.count && tomb_snap.buffers.cap == ex_tomb.buffers.cap);
    CHECK(tomb_snap.samplers.slots == NULL && tomb_snap.pipelines.slots == NULL);

    mb_gpu3d_exec_tables_restore(&ex_tomb, &tomb_snap);
    CHECK(ex_tomb.buffers.count == 1 && ex_tomb.buffers.used == 20 && ex_tomb.buffers.cap == 32);
    CHECK(mb_gpu3d_map_get(&ex_tomb.buffers, 20) == keep_h20);

    // Continue inserting past the 70% load threshold (used=22 triggers rehash/grow) up to 40 new keys.
    for (int32_t id = 101; id <= 140; id++) CHECK(mb_gpu3d_exec_buffer_create(&ex_tomb, id, 0, data, 16));
    CHECK(ex_tomb.buffers.count == 41);
    CHECK(ex_tomb.buffers.cap >= 64);
    CHECK(mb_gpu3d_map_get(&ex_tomb.buffers, 20) == keep_h20);
    for (int32_t id = 101; id <= 140; id++) CHECK(mb_gpu3d_map_get(&ex_tomb.buffers, id) > 0);
    // Missing-key lookups must terminate and return 0.
    CHECK(mb_gpu3d_map_get(&ex_tomb.buffers, 1) == 0);
    CHECK(mb_gpu3d_map_get(&ex_tomb.buffers, 999999) == 0);

    mb_gpu3d_exec_reset(&ex_tomb);
  }

  // Invalid args.
  CHECK(!mb_gpu3d_exec_tables_save(NULL, &snap3));
  CHECK(!mb_gpu3d_exec_tables_save(&ex, NULL));

  mb_gpu3d_exec_reset(&ex);
  for (int k = 1; k <= 5; k++) {
    CHECK(g_live[k] == 0);
    CHECK(g_created[k] == g_destroyed[k]);
  }
  printf("gpu3d_exec_test: tables_snapshot_save_restore OK\n");
}

static void test_exec_clear(void) {
  mock_reset_state();
  mb_gpu3d_exec ex;
  memset(&ex, 0, sizeof(ex));
  int devobj = 1;
  CHECK(mb_gpu3d_exec_init(&ex, &MOCK_API, MB_GPU3D_HOST_METAL, &devobj, NULL, MB_GPU3D_FMT_BGRA8_UNORM, 0x40000000));

  uint8_t data[16] = {1, 2, 3, 4};
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, 16));
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 2, 1, data, 16));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 10, 0, 0, 0, 0, 0));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 11, 1, 1, 0, 0, 0));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 100, data, 16));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 101, data, 16));

  // Execute one pass to also populate cached RT.
  wbuf_t w;
  build_simple_pass(&w, 1, 1, 16, 16, 100, 1, 0, 2, 5, 10);
  mb_gpu3d_host_texture tgt;
  memset(&tgt, 0, sizeof(tgt));
  tgt.struct_size = (uint32_t)sizeof(tgt);
  tgt.texture = &g_snap_tex_obj[31];
  tgt.w = 16;
  tgt.h = 16;
  tgt.fmt = MB_GPU3D_FMT_BGRA8_UNORM;
  tgt.levels = 1;
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, w.b, (int64_t)w.n, snap_lookup_tex, NULL,
                           &devobj));
  CHECK(g_live[1] == 2 && g_live[2] == 2 && g_live[3] == 2 && g_live[4] == 1 && g_live[5] == 0);
  CHECK(g_device_closes == 0);

  mb_gpu3d_exec_clear(&ex);

  // Every live object destroyed, device NOT closed, tables & RT cache empty.
  CHECK(g_device_closes == 0);
  CHECK(ex.dev > 0 && ex.caps_valid == 1);
  CHECK(ex.buffers.count == 0 && ex.samplers.count == 0 && ex.pipelines.count == 0);
  CHECK(ex.rt_len == 0 && ex.rt_mem_bytes == 0);
  for (int k = 1; k <= 5; k++) {
    CHECK(g_live[k] == 0);
    CHECK(g_destroyed[k] == g_created[k]);
  }

  // Must be immediately usable to create new objects and run a pass without re-init.
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, 16));
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 2, 1, data, 16));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 10, 0, 0, 0, 0, 0));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 100, data, 16));
  int calls_before = g_pass_calls;
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, w.b, (int64_t)w.n, snap_lookup_tex, NULL,
                           &devobj));
  CHECK(g_pass_calls == calls_before + 1);
  CHECK(g_device_closes == 0);

  mb_gpu3d_exec_reset(&ex);
  CHECK(g_device_closes == 1);
  for (int k = 1; k <= 5; k++) {
    CHECK(g_live[k] == 0);
    CHECK(g_created[k] == g_destroyed[k]);
  }
  printf("gpu3d_exec_test: exec_clear OK\n");
}

typedef struct {
  int32_t pipes[16];
  int n_pipes;
  int32_t bufs[32];
  int n_bufs;
  int32_t samps[16];
  int n_samps;
  int32_t texs[16];
  int n_texs;
  int fail_kind;
  int32_t fail_id;
} scan_rec_t;

static int scan_rec_cb(void *ctx, int kind, int32_t id) {
  scan_rec_t *r = (scan_rec_t *)ctx;
  if (r->fail_kind == kind && r->fail_id == id) return 0;
  if (kind == MB_GPU3D_SCAN_PIPELINE) {
    CHECK(r->n_pipes < 16);
    r->pipes[r->n_pipes++] = id;
  } else if (kind == MB_GPU3D_SCAN_BUFFER) {
    CHECK(r->n_bufs < 32);
    r->bufs[r->n_bufs++] = id;
  } else if (kind == MB_GPU3D_SCAN_SAMPLER) {
    CHECK(r->n_samps < 16);
    r->samps[r->n_samps++] = id;
  } else if (kind == MB_GPU3D_SCAN_TEXTURE) {
    CHECK(r->n_texs < 16);
    r->texs[r->n_texs++] = id;
  } else {
    CHECK(0);
  }
  return 1;
}

static void test_pass_scan_handcrafted(void) {
  // Pass with 2 draws: draw 0 has 2 VBs, IB, 2 uniforms, 2 textures/samplers, scissor;
  // draw 1 has 1 VB, no IB, 0 uniforms, 0 textures, no scissor.
  wbuf_t w;
  w.n = 0;
  w_i32(&w, 1); // has_cc = 1
  w_f32(&w, 0.0f);
  w_f32(&w, 0.0f);
  w_f32(&w, 0.0f);
  w_f32(&w, 1.0f);
  w_i32(&w, 1); // has_cd = 1
  w_f32(&w, 1.0f);
  w_i32(&w, 0);
  w_i32(&w, 0);
  w_i32(&w, 64);
  w_i32(&w, 64);
  w_i32(&w, 2); // n_draws = 2
  // Draw 0
  w_i32(&w, 100); // pipe
  w_i32(&w, 2);   // n_vb
  w_i32(&w, 1);   // vb0
  w_i32(&w, 2);   // vb1
  w_i32(&w, 3);   // ib
  w_i32(&w, 1);   // ib_u32
  w_i32(&w, 6);   // count
  w_i32(&w, 0);   // first
  w_i32(&w, 2);   // inst
  w_i32(&w, 2);   // n_u
  w_i32(&w, 0);
  w_i32(&w, 4);
  w_i32(&w, 3);
  w_i32(&w, 5);
  w_i32(&w, 2); // n_t
  w_i32(&w, 0);
  w_i32(&w, 0);
  w_i32(&w, 50);
  w_i32(&w, 10);
  w_i32(&w, 2);
  w_i32(&w, 1);
  w_i32(&w, 51);
  w_i32(&w, 11);
  w_i32(&w, 1); // has_sc
  w_i32(&w, 4);
  w_i32(&w, 4);
  w_i32(&w, 32);
  w_i32(&w, 32);
  // Draw 1
  w_i32(&w, 101); // pipe
  w_i32(&w, 1);   // n_vb
  w_i32(&w, 6);   // vb0
  w_i32(&w, 0);   // ib = 0 (none)
  w_i32(&w, 0);   // ib_u32
  w_i32(&w, 3);   // count
  w_i32(&w, 0);   // first
  w_i32(&w, 1);   // inst
  w_i32(&w, 0);   // n_u
  w_i32(&w, 0);   // n_t
  w_i32(&w, 0);
  w_i32(&w, 0);
  w_i32(&w, 0);
  w_i32(&w, 0);
  w_i32(&w, 0);

  scan_rec_t rec;
  memset(&rec, 0, sizeof(rec));
  int has_cc = -1;
  CHECK(mb_gpu3d_pass_scan(w.b, (int64_t)w.n, 64, 64, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 0x40000001, &has_cc, scan_rec_cb,
                           &rec));
  CHECK(has_cc == 1);
  CHECK(rec.n_pipes == 2 && rec.pipes[0] == 100 && rec.pipes[1] == 101);
  CHECK(rec.n_bufs == 6 && rec.bufs[0] == 1 && rec.bufs[1] == 2 && rec.bufs[2] == 3 && rec.bufs[3] == 4 &&
        rec.bufs[4] == 5 && rec.bufs[5] == 6);
  CHECK(rec.n_samps == 2 && rec.samps[0] == 10 && rec.samps[1] == 11);
  CHECK(rec.n_texs == 2 && rec.texs[0] == 50 && rec.texs[1] == 51);

  // Callback failure on each resource kind must reject and leave out_has_cc untouched.
  const struct {
    int kind;
    int32_t id;
  } miss_cases[] = {
      {MB_GPU3D_SCAN_PIPELINE, 101},
      {MB_GPU3D_SCAN_BUFFER, 2},
      {MB_GPU3D_SCAN_BUFFER, 3}, // IB
      {MB_GPU3D_SCAN_BUFFER, 5}, // uniform
      {MB_GPU3D_SCAN_SAMPLER, 11},
      {MB_GPU3D_SCAN_TEXTURE, 51},
  };
  for (size_t i = 0; i < sizeof(miss_cases) / sizeof(miss_cases[0]); i++) {
    memset(&rec, 0, sizeof(rec));
    rec.fail_kind = miss_cases[i].kind;
    rec.fail_id = miss_cases[i].id;
    has_cc = -1;
    CHECK(!mb_gpu3d_pass_scan(w.b, (int64_t)w.n, 64, 64, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 0x40000001, &has_cc,
                              scan_rec_cb, &rec));
    CHECK(has_cc == -1);
  }

  // Pass with has_cc = 0, samples = 1, no depth.
  wbuf_t w0;
  build_simple_pass(&w0, 0, 0, 32, 32, 100, 1, 0, 0, 0, 0);
  has_cc = -1;
  CHECK(mb_gpu3d_pass_scan(w0.b, (int64_t)w0.n, 32, 32, MB_GPU3D_FMT_NONE, 1, 0x40000001, &has_cc, NULL, NULL));
  CHECK(has_cc == 0);
  // Same pass rejected with samples = 4 (needs has_cc) or depth_fmt != NONE (needs has_cd).
  CHECK(!mb_gpu3d_pass_scan(w0.b, (int64_t)w0.n, 32, 32, MB_GPU3D_FMT_NONE, 4, 0x40000001, &has_cc, NULL, NULL));
  CHECK(!mb_gpu3d_pass_scan(w0.b, (int64_t)w0.n, 32, 32, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, 0x40000001, &has_cc, NULL,
                            NULL));

  // Self-sampling (tid == target_tid) rejected.
  wbuf_t wself;
  build_simple_pass(&wself, 1, 0, 32, 32, 100, 1, 0, 0, 0x40000001, 10);
  CHECK(!mb_gpu3d_pass_scan(wself.b, (int64_t)wself.n, 32, 32, MB_GPU3D_FMT_NONE, 1, 0x40000001, &has_cc, NULL, NULL));

  // Duplicate uniform slot rejected.
  wbuf_t wdupu;
  wdupu.n = 0;
  w_i32(&wdupu, 1);
  for (int i = 0; i < 4; i++) w_f32(&wdupu, 0.0f);
  w_i32(&wdupu, 0);
  w_f32(&wdupu, 1.0f);
  w_i32(&wdupu, 0);
  w_i32(&wdupu, 0);
  w_i32(&wdupu, 16);
  w_i32(&wdupu, 16);
  w_i32(&wdupu, 1);
  w_i32(&wdupu, 100);
  w_i32(&wdupu, 1);
  w_i32(&wdupu, 1);
  w_i32(&wdupu, 0);
  w_i32(&wdupu, 0);
  w_i32(&wdupu, 3);
  w_i32(&wdupu, 0);
  w_i32(&wdupu, 1);
  w_i32(&wdupu, 2); // n_u = 2
  w_i32(&wdupu, 1);
  w_i32(&wdupu, 2);
  w_i32(&wdupu, 1); // duplicate slot 1
  w_i32(&wdupu, 3);
  w_i32(&wdupu, 0);
  w_i32(&wdupu, 0);
  w_i32(&wdupu, 0);
  w_i32(&wdupu, 0);
  w_i32(&wdupu, 0);
  w_i32(&wdupu, 0);
  CHECK(!mb_gpu3d_pass_scan(wdupu.b, (int64_t)wdupu.n, 16, 16, MB_GPU3D_FMT_NONE, 1, 0x40000001, &has_cc, NULL, NULL));

  // Trailing byte rejected.
  w0.b[w0.n++] = 0;
  CHECK(!mb_gpu3d_pass_scan(w0.b, (int64_t)w0.n, 32, 32, MB_GPU3D_FMT_NONE, 1, 0x40000001, &has_cc, NULL, NULL));
  printf("gpu3d_exec_test: pass_scan_handcrafted OK\n");
}

static int g_diff_tex_obj[32];

static int diff_tex_exists(int32_t tid) { return (tid >= 1 && tid <= 12) || (tid >= 1001 && tid <= 1004); }

static int diff_lookup_tex(void *ctx, int32_t tid, mb_gpu3d_host_texture *o) {
  (void)ctx;
  if (!diff_tex_exists(tid)) return 0;
  memset(o, 0, sizeof(*o));
  o->struct_size = (uint32_t)sizeof(*o);
  int slot = (tid <= 12) ? tid : (16 + (tid - 1001));
  o->texture = &g_diff_tex_obj[slot];
  o->w = 16;
  o->h = 16;
  o->fmt = MB_GPU3D_FMT_BGRA8_UNORM;
  o->levels = 1;
  return 1;
}

static int diff_scan_cb(void *ctx, int kind, int32_t id) {
  const mb_gpu3d_exec *ex = (const mb_gpu3d_exec *)ctx;
  if (kind == MB_GPU3D_SCAN_PIPELINE) return mb_gpu3d_map_get(&ex->pipelines, id) > 0;
  if (kind == MB_GPU3D_SCAN_BUFFER) return mb_gpu3d_map_get(&ex->buffers, id) > 0;
  if (kind == MB_GPU3D_SCAN_SAMPLER) return mb_gpu3d_map_get(&ex->samplers, id) > 0;
  if (kind == MB_GPU3D_SCAN_TEXTURE) return diff_tex_exists(id);
  return 0;
}

static uint32_t diff_rng_next(uint32_t *state) {
  uint32_t x = *state;
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  *state = x;
  return x;
}

static int diff_rng_mod(uint32_t *state, int bound) { return (int)(diff_rng_next(state) % (uint32_t)bound); }

typedef struct {
  int32_t has_cc, has_cd;
  float cc0, cd;
  int32_t vx, vy, vw, vh, nd_field, nd_emit;
  int32_t pipe, nvb_field, nvb_emit, vb, ib, ibu32, count, first, inst;
  int32_t nu, uslot0, uslot1, ubuf;
  int32_t nt, tslot0, tslot1, sslot, tid, sid;
  int32_t hsc, sx, sy, sw, sh;
  int samples, depth, tw, th;
  int32_t layer;
  int trailing;
} diff_bound_spec_t;

static diff_bound_spec_t diff_bound_base(void) {
  diff_bound_spec_t s = {
      1, 1, 0.5f, 1.0f, 0, 0, 16, 16, 1, 1, 1, 1, 1, 1, 0, 0, 3, 0, 1, 0,
      0, 1, 2,    0,    0, 1, 0,  3,  3, 0, 0, 0, 0, 0, 1, MB_GPU3D_FMT_DEPTH32_FLOAT, 16, 16, 1, 0};
  return s;
}

static void diff_bound_emit(const diff_bound_spec_t *s) {
  g_fz_blen = 0;
  float f;
  int32_t b;
  fz_p32(s->has_cc);
  f = s->cc0;
  memcpy(&b, &f, 4);
  fz_p32(b);
  for (int i = 0; i < 3; i++) {
    f = 0.25f;
    memcpy(&b, &f, 4);
    fz_p32(b);
  }
  fz_p32(s->has_cd);
  f = s->cd;
  memcpy(&b, &f, 4);
  fz_p32(b);
  fz_p32(s->vx);
  fz_p32(s->vy);
  fz_p32(s->vw);
  fz_p32(s->vh);
  fz_p32(s->nd_field);
  for (int32_t d = 0; d < s->nd_emit; d++) {
    fz_p32(s->pipe);
    fz_p32(s->nvb_field);
    for (int32_t k = 0; k < s->nvb_emit; k++) fz_p32(s->vb);
    fz_p32(s->ib);
    fz_p32(s->ibu32);
    fz_p32(s->count);
    fz_p32(s->first);
    fz_p32(s->inst);
    fz_p32(s->nu);
    for (int32_t u = 0; u < s->nu; u++) {
      fz_p32(u == 0 ? s->uslot0 : s->uslot1);
      fz_p32(s->ubuf);
    }
    fz_p32(s->nt);
    for (int32_t t = 0; t < s->nt; t++) {
      fz_p32(t == 0 ? s->tslot0 : s->tslot1);
      fz_p32(s->sslot);
      fz_p32(s->tid);
      fz_p32(s->sid);
    }
    fz_p32(s->hsc);
    fz_p32(s->sx);
    fz_p32(s->sy);
    fz_p32(s->sw);
    fz_p32(s->sh);
  }
  for (int i = 0; i < s->trailing; i++) {
    if (g_fz_blen < (int64_t)sizeof(g_fz_blob)) g_fz_blob[g_fz_blen++] = 0;
  }
}

static void diff_bound_check(const char *name, const diff_bound_spec_t *s, mb_gpu3d_exec *ex, int *devobj,
                             int expect_cap_diff) {
  diff_bound_emit(s);
  const int32_t layer_base = 0x40000000;
  mb_gpu3d_host_texture tgt;
  memset(&tgt, 0, sizeof(tgt));
  tgt.struct_size = (uint32_t)sizeof(tgt);
  tgt.texture = &g_diff_tex_obj[24 + s->layer];
  tgt.w = s->tw;
  tgt.h = s->th;
  tgt.fmt = MB_GPU3D_FMT_BGRA8_UNORM;
  tgt.levels = 1;
  int hc = -1;
  int scan_ok = mb_gpu3d_pass_scan(g_fz_blob, g_fz_blen, s->tw, s->th, s->depth, s->samples, layer_base + s->layer, &hc,
                                   diff_scan_cb, ex);
  int before = g_pass_calls;
  int exec_ok = mb_gpu3d_exec_pass(ex, s->layer, &tgt, 0, s->depth, s->samples, g_fz_blob, g_fz_blen, diff_lookup_tex,
                                   NULL, devobj);
  int reached = (g_pass_calls == before + 1);
  if (exec_ok != reached || (!expect_cap_diff && (scan_ok != reached || (scan_ok && hc != g_last_has_cc))) ||
      (expect_cap_diff && !(scan_ok == 1 && reached == 0))) {
    fprintf(stderr, "gpu3d_exec_test boundary mismatch [%s]: scan_ok=%d exec_ok=%d reached=%d hc=%d last_hc=%d\n", name,
            scan_ok, exec_ok, reached, hc, g_last_has_cc);
  }
  CHECK(exec_ok == reached);
  if (expect_cap_diff) {
    CHECK(scan_ok == 1 && reached == 0);
  } else {
    CHECK(scan_ok == reached);
    if (scan_ok) CHECK(hc == g_last_has_cc);
  }
  CHECK(g_live[5] == 0);
}

static void test_pass_scan_differential(void) {
  mock_reset_state();
  const uint32_t seed = 0x5CA17E57u;
  const int n_samples = 4000;
  uint32_t rng = seed;

  mb_gpu3d_exec ex;
  memset(&ex, 0, sizeof(ex));
  int devobj = 1;
  const int32_t layer_base = 0x40000000;
  CHECK(mb_gpu3d_exec_init(&ex, &MOCK_API, MB_GPU3D_HOST_METAL, &devobj, NULL, MB_GPU3D_FMT_BGRA8_UNORM, layer_base));

  uint8_t data[16] = {1, 2, 3, 4};
  for (int32_t id = 1; id <= 12; id++) {
    CHECK(mb_gpu3d_exec_buffer_create(&ex, id, 0, data, 16));
    CHECK(mb_gpu3d_exec_sampler_create(&ex, id, 0, 0, 0, 0, 0));
    CHECK(mb_gpu3d_exec_pipeline_create(&ex, id, data, 16));
  }

  // Handcrafted boundary cases covering slots 15/16, inst_count MAX/MAX+1, VB count 0/8/9,
  // viewport/scissor/float edges, n_draws mismatches, trailing bytes, and documented caps exception.
  int n_boundary = 0;
  diff_bound_spec_t bs;
#define DIFF_BCASE(stmt)                                                                                               \
  do {                                                                                                                 \
    bs = diff_bound_base();                                                                                            \
    stmt;                                                                                                              \
    diff_bound_check(#stmt, &bs, &ex, &devobj, 0);                                                                     \
    n_boundary++;                                                                                                      \
  } while (0)
  DIFF_BCASE((void)0);
  DIFF_BCASE(bs.nd_field = 0; bs.nd_emit = 0);
  DIFF_BCASE(bs.nu = 1; bs.uslot0 = 15);
  DIFF_BCASE(bs.nu = 1; bs.uslot0 = 16);
  DIFF_BCASE(bs.nu = 2; bs.uslot0 = 15; bs.uslot1 = 15);
  DIFF_BCASE(bs.nt = 1; bs.tslot0 = 15);
  DIFF_BCASE(bs.nt = 1; bs.tslot0 = 16);
  DIFF_BCASE(bs.nt = 1; bs.sslot = 15);
  DIFF_BCASE(bs.nt = 1; bs.sslot = 16);
  DIFF_BCASE(bs.nt = 2; bs.tslot0 = 2; bs.tslot1 = 2);
  DIFF_BCASE(bs.nt = 2; bs.tslot0 = 0; bs.tslot1 = 1);
  DIFF_BCASE(bs.nt = 1; bs.tid = 0x40000001);
  DIFF_BCASE(bs.nt = 1; bs.tid = 0x40400001);
  DIFF_BCASE(bs.nt = 1; bs.tid = 1005);
  DIFF_BCASE(bs.nt = 1; bs.tid = 1004);
  DIFF_BCASE(bs.nu = 16);
  DIFF_BCASE(bs.nu = 17);
  DIFF_BCASE(bs.nt = 17);
  DIFF_BCASE(bs.nvb_field = 8; bs.nvb_emit = 8);
  DIFF_BCASE(bs.nvb_field = 9; bs.nvb_emit = 9);
  DIFF_BCASE(bs.nvb_field = 0; bs.nvb_emit = 0);
  DIFF_BCASE(bs.inst = MB_GPU3D_MAX_INSTANCES);
  DIFF_BCASE(bs.inst = MB_GPU3D_MAX_INSTANCES + 1);
  DIFF_BCASE(bs.inst = 0);
  DIFF_BCASE(bs.count = -1);
  DIFF_BCASE(bs.first = -1);
  DIFF_BCASE(bs.ib = -1);
  DIFF_BCASE(bs.ib = 13);
  DIFF_BCASE(bs.ibu32 = 2);
  DIFF_BCASE(bs.hsc = 1; bs.sw = -1);
  DIFF_BCASE(bs.hsc = 0; bs.sw = -1);
  DIFF_BCASE(bs.hsc = 1; bs.sx = -5; bs.sw = 4; bs.sh = 4);
  DIFF_BCASE(bs.hsc = 2);
  DIFF_BCASE(bs.cd = 0.0f);
  DIFF_BCASE(bs.cd = 1.0f);
  DIFF_BCASE(bs.cd = -0.0f);
  DIFF_BCASE(bs.cc0 = INFINITY);
  DIFF_BCASE(bs.vx = 0; bs.vw = 16);
  DIFF_BCASE(bs.vx = 1; bs.vw = 16);
  DIFF_BCASE(bs.vw = 2147483647);
  DIFF_BCASE(bs.vx = 2147483647; bs.vw = 1);
  DIFF_BCASE(bs.nd_field = 2; bs.nd_emit = 1);
  DIFF_BCASE(bs.nd_field = 1; bs.nd_emit = 2);
  DIFF_BCASE(bs.trailing = 1);
  DIFF_BCASE(bs.nd_field = MB_GPU3D_MAX_DRAWS + 1; bs.nd_emit = 0);
  DIFF_BCASE(bs.samples = 4; bs.has_cc = 0);
  DIFF_BCASE(bs.samples = 4);
  DIFF_BCASE(bs.samples = 2);
  DIFF_BCASE(bs.depth = MB_GPU3D_FMT_NONE; bs.has_cd = 0);
  DIFF_BCASE(bs.has_cd = 0);
  DIFF_BCASE(bs.has_cc = 0);
  DIFF_BCASE(bs.pipe = 13);
  DIFF_BCASE(bs.pipe = 0);
  DIFF_BCASE(bs.nt = 1; bs.sid = 13);
  DIFF_BCASE(bs.nu = 1; bs.ubuf = 13);
  DIFF_BCASE(bs.nd_field = 1000; bs.nd_emit = 1000);
#undef DIFF_BCASE
  // Documented exception: device capability check (`caps.msaa_4x`) belongs to `exec_pass`, not `pass_scan`.
  ex.caps.msaa_4x = 0;
  bs = diff_bound_base();
  bs.samples = 4;
  diff_bound_check("[doc] samples=4 no msaa cap", &bs, &ex, &devobj, 1);
  n_boundary++;
  ex.caps.msaa_4x = 1;
  CHECK(n_boundary == 57);

  int ok_n = 0, rej_n = 0;
  for (int s = 0; s < n_samples; s++) {
    int32_t layer_id = 1 + diff_rng_mod(&rng, 4);
    int32_t target_tid = layer_base + layer_id;
    int samples = diff_rng_mod(&rng, 2) ? 4 : 1;
    if (diff_rng_mod(&rng, 25) == 0) samples = diff_rng_mod(&rng, 6);
    int depth_fmt = diff_rng_mod(&rng, 2) ? MB_GPU3D_FMT_DEPTH32_FLOAT : MB_GPU3D_FMT_NONE;

    mb_gpu3d_host_texture tgt;
    memset(&tgt, 0, sizeof(tgt));
    tgt.struct_size = (uint32_t)sizeof(tgt);
    tgt.texture = &g_diff_tex_obj[24 + layer_id]; // never aliases input textures
    tgt.w = 16 << diff_rng_mod(&rng, 2);
    tgt.h = 16 << diff_rng_mod(&rng, 2);
    tgt.fmt = MB_GPU3D_FMT_BGRA8_UNORM;
    tgt.levels = 1;

    // Generate a structured pass: ~50% clean valid, ~50% targeted or random mutations.
    int want_clean = (s % 2 == 0);
    g_fz_blen = 0;
    int32_t hc = want_clean ? ((samples == 4) ? 1 : diff_rng_mod(&rng, 2)) : diff_rng_mod(&rng, 3);
    fz_p32(hc);
    for (int i = 0; i < 4; i++) {
      float f = (!want_clean && diff_rng_mod(&rng, 30) == 0) ? NAN : (float)diff_rng_mod(&rng, 100) / 100.0f;
      int32_t bits;
      memcpy(&bits, &f, 4);
      fz_p32(bits);
    }
    int32_t hd = want_clean ? ((depth_fmt != MB_GPU3D_FMT_NONE) ? 1 : diff_rng_mod(&rng, 2)) : diff_rng_mod(&rng, 3);
    fz_p32(hd);
    {
      float cd = (!want_clean && diff_rng_mod(&rng, 30) == 0) ? 1.5f : 0.5f;
      int32_t bits;
      memcpy(&bits, &cd, 4);
      fz_p32(bits);
    }
    int32_t vx = want_clean ? diff_rng_mod(&rng, 4) : (diff_rng_mod(&rng, 10) - 2);
    int32_t vy = want_clean ? diff_rng_mod(&rng, 4) : (diff_rng_mod(&rng, 10) - 2);
    int32_t vw = want_clean ? (1 + diff_rng_mod(&rng, tgt.w - vx)) : (diff_rng_mod(&rng, tgt.w + 8) - 2);
    int32_t vh = want_clean ? (1 + diff_rng_mod(&rng, tgt.h - vy)) : (diff_rng_mod(&rng, tgt.h + 8) - 2);
    fz_p32(vx);
    fz_p32(vy);
    fz_p32(vw);
    fz_p32(vh);

    int32_t nd = (!want_clean && diff_rng_mod(&rng, 15) == 0) ? (1000 + diff_rng_mod(&rng, 70000)) : diff_rng_mod(&rng, 4);
    fz_p32(nd);
    int32_t emit_d = (nd > 8) ? diff_rng_mod(&rng, 4) : nd;
    for (int32_t d = 0; d < emit_d; d++) {
      int32_t pid = want_clean ? (1 + diff_rng_mod(&rng, 12)) : (diff_rng_mod(&rng, 16) - 1);
      fz_p32(pid);
      int32_t nvb = want_clean ? (1 + diff_rng_mod(&rng, 3)) : diff_rng_mod(&rng, 11);
      fz_p32(nvb);
      int32_t rvb = (nvb < 0 || nvb > 8) ? 1 : nvb;
      for (int32_t k = 0; k < rvb; k++) {
        fz_p32(want_clean ? (1 + diff_rng_mod(&rng, 12)) : (diff_rng_mod(&rng, 16) - 1));
      }
      int32_t ib = diff_rng_mod(&rng, 2) ? 0 : (want_clean ? (1 + diff_rng_mod(&rng, 12)) : (diff_rng_mod(&rng, 16) - 2));
      fz_p32(ib);
      fz_p32(want_clean ? diff_rng_mod(&rng, 2) : diff_rng_mod(&rng, 3));
      fz_p32(want_clean ? diff_rng_mod(&rng, 30) : (diff_rng_mod(&rng, 30) - 3));
      fz_p32(want_clean ? diff_rng_mod(&rng, 4) : (diff_rng_mod(&rng, 6) - 1));
      fz_p32(want_clean ? (1 + diff_rng_mod(&rng, 4)) : (diff_rng_mod(&rng, 20) - 2));

      int32_t nu = diff_rng_mod(&rng, 4);
      fz_p32(nu);
      for (int32_t u = 0; u < nu; u++) {
        int32_t slot = want_clean ? u : (diff_rng_mod(&rng, 5) - 1);
        fz_p32(slot);
        fz_p32(want_clean ? (1 + diff_rng_mod(&rng, 12)) : (diff_rng_mod(&rng, 16) - 1));
      }
      int32_t nt = diff_rng_mod(&rng, 4);
      fz_p32(nt);
      for (int32_t t = 0; t < nt; t++) {
        int32_t tslot = want_clean ? t : (diff_rng_mod(&rng, 5) - 1);
        int32_t sslot = want_clean ? diff_rng_mod(&rng, 16) : (diff_rng_mod(&rng, 20) - 1);
        int32_t tid;
        if (want_clean) {
          tid = diff_rng_mod(&rng, 2) ? (1 + diff_rng_mod(&rng, 12)) : (1001 + diff_rng_mod(&rng, 4));
        } else if (diff_rng_mod(&rng, 6) == 0) {
          tid = target_tid;
        } else {
          tid = diff_rng_mod(&rng, 16) - 1;
        }
        int32_t sid = want_clean ? (1 + diff_rng_mod(&rng, 12)) : (diff_rng_mod(&rng, 16) - 1);
        fz_p32(tslot);
        fz_p32(sslot);
        fz_p32(tid);
        fz_p32(sid);
      }
      int32_t hsc = want_clean ? diff_rng_mod(&rng, 2) : diff_rng_mod(&rng, 3);
      fz_p32(hsc);
      fz_p32(diff_rng_mod(&rng, 8) - 2);
      fz_p32(diff_rng_mod(&rng, 8) - 2);
      fz_p32(want_clean ? diff_rng_mod(&rng, 16) : (diff_rng_mod(&rng, 16) - 3));
      fz_p32(want_clean ? diff_rng_mod(&rng, 16) : (diff_rng_mod(&rng, 16) - 3));
    }

    if (!want_clean && g_fz_blen > 0) {
      int mut = diff_rng_mod(&rng, 5);
      if (mut == 0) g_fz_blob[diff_rng_mod(&rng, (int)g_fz_blen)] ^= (uint8_t)(1u << diff_rng_mod(&rng, 8));
      else if (mut == 1) g_fz_blen = diff_rng_mod(&rng, (int)g_fz_blen);
      else if (mut == 2 && g_fz_blen + 4 < (int64_t)sizeof(g_fz_blob)) fz_p32((int32_t)diff_rng_next(&rng));
    }

    int scan_has_cc = -1;
    int scan_ok = mb_gpu3d_pass_scan(g_fz_blob, g_fz_blen, tgt.w, tgt.h, depth_fmt, samples, target_tid, &scan_has_cc,
                                     diff_scan_cb, &ex);
    int calls_before = g_pass_calls;
    int exec_ok = mb_gpu3d_exec_pass(&ex, layer_id, &tgt, 0, depth_fmt, samples, g_fz_blob, g_fz_blen, diff_lookup_tex,
                                     NULL, &devobj);
    int reached_host = (g_pass_calls == calls_before + 1);
    CHECK(exec_ok == reached_host);
    CHECK(scan_ok == reached_host);
    if (scan_ok) {
      CHECK(scan_has_cc == g_last_has_cc);
      ok_n++;
    } else {
      rej_n++;
    }
    CHECK(g_live[5] == 0);
  }

  CHECK(ok_n > 500 && rej_n > 500);
  mb_gpu3d_exec_reset(&ex);
  for (int k = 1; k <= 5; k++) {
    CHECK(g_live[k] == 0);
    CHECK(g_created[k] == g_destroyed[k]);
  }
  printf("gpu3d_exec_test: pass_scan_differential prng=xorshift32 seed=0x%08x boundary=%d samples=%d ok=%d rej=%d "
         "mismatches=0\n",
         seed, n_boundary, n_samples, ok_n, rej_n);
}

static int id_map_is_empty(const mb_gpu3d_id_map *map) {
  return !map->slots && !map->cap && !map->count && !map->used;
}

static void assert_id_map_equal(const mb_gpu3d_id_map *actual, const mb_gpu3d_id_map *expected) {
  CHECK(actual->cap == expected->cap);
  CHECK(actual->count == expected->count);
  CHECK(actual->used == expected->used);
  for (size_t i = 0; i < expected->cap; ++i) {
    CHECK(actual->slots[i].state == expected->slots[i].state);
    CHECK(actual->slots[i].key == expected->slots[i].key);
    CHECK(actual->slots[i].val == expected->slots[i].val);
  }
}

static void test_snapshot_edges(void) {
  mock_reset_state();
  mb_gpu3d_exec ex = {0};
  int devobj = 1;
  CHECK(mb_gpu3d_exec_init(&ex, &MOCK_API, MB_GPU3D_HOST_METAL, &devobj, NULL, MB_GPU3D_FMT_BGRA8_UNORM, 0x40000000));

  // Unallocated tables produce an empty snapshot without allocating.
  mb_gpu3d_tables_snapshot snap;
  CHECK(mb_gpu3d_exec_tables_save(&ex, &snap));
  CHECK(id_map_is_empty(&snap.buffers) && id_map_is_empty(&snap.samplers) && id_map_is_empty(&snap.pipelines));

  // All-tombstone table normalizes to an empty snapshot and restores cleanly.
  uint8_t data[16] = {1};
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, sizeof(data)));
  mb_gpu3d_exec_buffer_destroy(&ex, 1);
  CHECK(ex.buffers.count == 0 && ex.buffers.used == 1);
  CHECK(mb_gpu3d_exec_tables_save(&ex, &snap));
  CHECK(id_map_is_empty(&snap.buffers));
  mb_gpu3d_exec_tables_restore(&ex, &snap);
  CHECK(id_map_is_empty(&ex.buffers));

  // Live + tombstone table deep-copies slots and preserves exact metadata.
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, sizeof(data)));
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 2, 0, data, sizeof(data)));
  mb_gpu3d_exec_buffer_destroy(&ex, 2);
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 10, 0, 0, 0, 0, 0));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 100, data, sizeof(data)));
  CHECK(ex.buffers.count == 1 && ex.buffers.used == 2);
  CHECK(mb_gpu3d_exec_tables_save(&ex, &snap));
  CHECK(snap.buffers.slots != ex.buffers.slots);
  CHECK(snap.samplers.slots != ex.samplers.slots);
  CHECK(snap.pipelines.slots != ex.pipelines.slots);
  assert_id_map_equal(&snap.buffers, &ex.buffers);

  // Allocation failure at each of the three table clones zeroes `out` and leaves `ex` untouched.
  mb_gpu3d_tables_snapshot failed;
  for (int fail = 1; fail <= 3; ++fail) {
    memset(&failed, 0xa5, sizeof(failed));
    g_test_malloc_calls = 0;
    g_test_malloc_fail_at = fail;
    int saved = mb_gpu3d_exec_tables_save(&ex, &failed);
    g_test_malloc_fail_at = 0;
    CHECK(!saved);
    CHECK(g_test_malloc_calls == fail);
    CHECK(id_map_is_empty(&failed.buffers) && id_map_is_empty(&failed.samplers) &&
          id_map_is_empty(&failed.pipelines));
    assert_id_map_equal(&ex.buffers, &snap.buffers);
    assert_id_map_equal(&ex.samplers, &snap.samplers);
    assert_id_map_equal(&ex.pipelines, &snap.pipelines);
  }

  // `reset -> clear -> restore -> clear` on a closed executor does not double-close or leak.
  mb_gpu3d_exec_reset(&ex);
  mb_gpu3d_exec_clear(&ex);
  CHECK(ex.dev == 0 && g_device_closes == 1);
  CHECK(id_map_is_empty(&ex.buffers));
  mb_gpu3d_exec_tables_restore(&ex, &snap);
  CHECK(ex.dev == 0 && g_device_closes == 1);
  CHECK(ex.buffers.count == 1 && id_map_is_empty(&snap.buffers) &&
        id_map_is_empty(&snap.samplers) && id_map_is_empty(&snap.pipelines));
  mb_gpu3d_exec_clear(&ex);
  mb_gpu3d_tables_snapshot_free(&snap);
  CHECK(id_map_is_empty(&ex.buffers) && g_device_closes == 1);
  printf("gpu3d_exec_test: snapshot_edges OK\n");
}

typedef struct {
  int64_t handle;
  int kind;
} deferred_drop_t;

static deferred_drop_t g_deferred_drops[4];
static size_t g_deferred_drop_count;

static void defer_destroy_handle(int64_t handle, int kind) {
  CHECK(g_deferred_drop_count < sizeof(g_deferred_drops) / sizeof(g_deferred_drops[0]));
  mock_need(handle, kind);
  g_deferred_drops[g_deferred_drop_count++] = (deferred_drop_t){handle, kind};
}

static void defer_buffer_destroy(int64_t dev, int64_t handle) {
  (void)dev;
  defer_destroy_handle(handle, 1);
}

static void defer_sampler_destroy(int64_t dev, int64_t handle) {
  (void)dev;
  defer_destroy_handle(handle, 2);
}

static void defer_pipeline_destroy(int64_t dev, int64_t handle) {
  (void)dev;
  defer_destroy_handle(handle, 3);
}

static void test_snapshot_deferred_restore(void) {
  mock_reset_state();
  g_deferred_drop_count = 0;
  mb_gpu3d_exec ex = {0};
  mb_gpu3d_host_api api = MOCK_API;
  api.buffer_destroy = defer_buffer_destroy;
  api.sampler_destroy = defer_sampler_destroy;
  api.pipeline_destroy = defer_pipeline_destroy;
  int devobj = 1;
  CHECK(mb_gpu3d_exec_init(&ex, &api, MB_GPU3D_HOST_METAL, &devobj, NULL, MB_GPU3D_FMT_BGRA8_UNORM, 0x40000000));

  uint8_t data[16] = {1};
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, sizeof(data)));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 10, 0, 0, 0, 0, 0));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 100, data, sizeof(data)));
  mb_gpu3d_tables_snapshot snap;
  CHECK(mb_gpu3d_exec_tables_save(&ex, &snap));

  // Replace buffer and pipeline, destroy sampler; deferred hooks keep old handles live.
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, sizeof(data)));
  int64_t new_buffer = mb_gpu3d_map_get(&ex.buffers, 1);
  mb_gpu3d_exec_sampler_destroy(&ex, 10);
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 100, data, sizeof(data)));
  int64_t new_pipeline = mb_gpu3d_map_get(&ex.pipelines, 100);
  CHECK(g_deferred_drop_count == 3);

  // Restore snapshot, discard newly created handles, and render with the restored old handles.
  mb_gpu3d_exec_tables_restore(&ex, &snap);
  CHECK(g_deferred_drop_count == 3);
  mock_kill(new_buffer, 1);
  mock_kill(new_pipeline, 3);

  wbuf_t w;
  build_simple_pass(&w, 0, 0, 16, 16, 100, 1, 0, 0, 5, 10);
  mb_gpu3d_host_texture target = {
      .struct_size = sizeof(target),
      .texture = &g_snap_tex_obj[31],
      .w = 16,
      .h = 16,
      .fmt = MB_GPU3D_FMT_BGRA8_UNORM,
      .levels = 1,
  };
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &target, 0, MB_GPU3D_FMT_NONE, 1, w.b, (int64_t)w.n, snap_lookup_tex, NULL,
                           &devobj));
  CHECK(g_pass_calls == 1);
  mb_gpu3d_tables_snapshot_free(&snap);
  mb_gpu3d_exec_reset(&ex);
  printf("gpu3d_exec_test: snapshot_deferred_restore OK\n");
}

static void check_pass_scan_case(mb_gpu3d_exec *ex, const mb_gpu3d_host_texture *target, wbuf_t *w, int expected) {
  int devobj = 1;
  int before = g_pass_calls;
  int has_cc = -1;
  CHECK(mb_gpu3d_pass_scan(w->b, (int64_t)w->n, target->w, target->h, MB_GPU3D_FMT_NONE, 1, 0x40000001, &has_cc,
                           diff_scan_cb, ex) == expected);
  CHECK(mb_gpu3d_exec_pass(ex, 1, target, 0, MB_GPU3D_FMT_NONE, 1, w->b, (int64_t)w->n, diff_lookup_tex, NULL,
                           &devobj) == expected);
  CHECK(g_pass_calls - before == expected);
  CHECK(has_cc == (expected ? g_last_has_cc : -1));
}

static void test_pass_scan_limit_edges(void) {
  mock_reset_state();
  mb_gpu3d_exec ex = {0};
  int devobj = 1;
  CHECK(mb_gpu3d_exec_init(&ex, &MOCK_API, MB_GPU3D_HOST_METAL, &devobj, NULL, MB_GPU3D_FMT_BGRA8_UNORM, 0x40000000));
  uint8_t data[16] = {1};
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, sizeof(data)));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 1, 0, 0, 0, 0, 0));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 1, data, sizeof(data)));
  mb_gpu3d_host_texture target = {
      .struct_size = sizeof(target),
      .texture = &g_diff_tex_obj[25],
      .w = 16,
      .h = 16,
      .fmt = MB_GPU3D_FMT_BGRA8_UNORM,
      .levels = 1,
  };

  // Valid pass at exact upper limits: max VBs, max instances, max uniform slots, max texture slots,
  // shared sampler slot, and negative-origin empty scissor.
  wbuf_t w;
  build_simple_pass(&w, 1, 0, 16, 16, 1, 1, 0, 0, 0, 0);
  w.n = 48;
  w_i32(&w, 1); // pipeline
  w_i32(&w, MB_GPU3D_MAX_VERTEX_BUFFERS);
  for (int i = 0; i < MB_GPU3D_MAX_VERTEX_BUFFERS; ++i) w_i32(&w, 1);
  w_i32(&w, 1); // index buffer
  w_i32(&w, 1); // u32
  w_i32(&w, 3); // count
  w_i32(&w, 0); // first
  w_i32(&w, MB_GPU3D_MAX_INSTANCES);
  w_i32(&w, MB_GPU3D_MAX_BINDINGS);
  for (int i = 0; i < MB_GPU3D_MAX_BINDINGS; ++i) {
    w_i32(&w, i);
    w_i32(&w, 1);
  }
  w_i32(&w, MB_GPU3D_MAX_BINDINGS);
  for (int i = 0; i < MB_GPU3D_MAX_BINDINGS; ++i) {
    w_i32(&w, i);
    w_i32(&w, 15); // distinct texture slots share one sampler slot
    w_i32(&w, 1);
    w_i32(&w, 1);
  }
  w_i32(&w, 1);
  w_i32(&w, -1); // scissor x
  w_i32(&w, -1); // scissor y
  w_i32(&w, 0);  // empty scissor is allowed
  w_i32(&w, 0);
  check_pass_scan_case(&ex, &target, &w, 1);

  // Single-point late-rejection mutations from the valid max-limits pass.
  wbuf_t changed = w;
  --changed.n; // final scissor value is truncated
  check_pass_scan_case(&ex, &target, &changed, 0);
  changed = w;
  changed.b[changed.n++] = 0; // trailing byte
  check_pass_scan_case(&ex, &target, &changed, 0);
  changed = w;
  const size_t texture_table = 48 + (2 + MB_GPU3D_MAX_VERTEX_BUFFERS + 5 + 1 + 2 * MB_GPU3D_MAX_BINDINGS + 1) * 4;
  changed.b[texture_table + 16] = 0; // duplicate the first texture slot
  check_pass_scan_case(&ex, &target, &changed, 0);
  changed = w;
  changed.b[texture_table + 16 + 8] = 13; // valid integer ID absent from the mock host
  check_pass_scan_case(&ex, &target, &changed, 0);

  // New-target forced transparent-black clear: pass_scan reports raw has_cc=0 while exec_pass clears to 0.
  build_simple_pass(&w, 0, 0, 16, 16, 1, 1, 0, 0, 0, 0);
  int has_cc = -1;
  CHECK(mb_gpu3d_pass_scan(w.b, (int64_t)w.n, 16, 16, MB_GPU3D_FMT_NONE, 1, 0x40000001, &has_cc, diff_scan_cb, &ex));
  CHECK(has_cc == 0);
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &target, 1, MB_GPU3D_FMT_NONE, 1, w.b, (int64_t)w.n, diff_lookup_tex, NULL,
                           &devobj));
  CHECK(g_last_has_cc == 1);
  for (int i = 0; i < 4; ++i) CHECK(g_last_cc[i] == 0.0f);
  mb_gpu3d_exec_reset(&ex);
  printf("gpu3d_exec_test: pass_scan_limit_edges OK\n");
}

// ---- Depth texture sampling & batch pipeline creation tests ----

static int g_depth_view_calls = 0;
static int64_t g_depth_view_handle = 0;
static int g_depth_view_fail = 0;
static int g_batch_calls = 0;
static int g_batch_fail = 0;
static int g_batch_bad_handle_at = -1;
static int g_batch_saw_bgra8_all = 0;
static int g_single_pipe_fail_at = -1;
static int g_single_pipe_calls = 0;

static int64_t mock_rt_depth_tex(int64_t dev, int64_t rt, char **err) {
  (void)dev;
  (void)err;
  mock_need(rt, 4);
  g_depth_view_calls++;
  if (g_depth_view_fail) return -1;
  if (g_depth_view_handle <= 0) g_depth_view_handle = 777777;
  return g_depth_view_handle;
}

static int mock_render_pass_depth(int64_t dev, int64_t rt, const void *pass, int64_t len, void *cmd, char **err) {
  (void)dev;
  (void)cmd;
  (void)err;
  mock_need(rt, 4);
  g_pass_calls++;
  const uint8_t *p = (const uint8_t *)pass;
  int64_t pos = 0;
  (void)m_rd32(p, len, &pos);
  for (int i = 0; i < 4; i++) (void)m_rd32(p, len, &pos);
  (void)m_rd32(p, len, &pos);
  (void)m_rd32(p, len, &pos);
  for (int i = 0; i < 4; i++) (void)m_rd32(p, len, &pos);
  int32_t nd = m_rd32(p, len, &pos);
  for (int d = 0; d < nd; d++) {
    mock_need(m_rd64(p, len, &pos), 3);
    mock_need(m_rd64(p, len, &pos), 1);
    int64_t ib = m_rd64(p, len, &pos);
    if (ib) mock_need(ib, 1);
    (void)m_rd32(p, len, &pos);
    (void)m_rd32(p, len, &pos);
    (void)m_rd32(p, len, &pos);
    int32_t nu = m_rd32(p, len, &pos);
    for (int u = 0; u < nu; u++) { (void)m_rd32(p, len, &pos); mock_need(m_rd64(p, len, &pos), 1); }
    int32_t nt = m_rd32(p, len, &pos);
    for (int t = 0; t < nt; t++) {
      (void)m_rd32(p, len, &pos);
      (void)m_rd32(p, len, &pos);
      int64_t th = m_rd64(p, len, &pos);
      if (th != g_depth_view_handle) mock_need(th, 5);
      mock_need(m_rd64(p, len, &pos), 2);
    }
    for (int i = 0; i < 5; i++) (void)m_rd32(p, len, &pos);
  }
  if (g_fail_next_pass) {
    g_fail_next_pass = 0;
    return -1;
  }
  return 0;
}

static int mock_pipelines_new(int64_t dev, const void *descs, int64_t len, int64_t *out, int64_t cap,
                              int32_t *failed_index, char **err) {
  (void)dev;
  (void)err;
  g_batch_calls++;
  if (g_batch_fail) {
    if (failed_index) *failed_index = 0;
    return -1;
  }
  const uint8_t *p = (const uint8_t *)descs;
  size_t pos = 0;
  int32_t cnt = 0;
  CHECK(mb_gpu3d_read_i32(p, (size_t)len, &pos, &cnt));
  CHECK(cap >= cnt);
  int all_bgra = 1;
  for (int32_t i = 0; i < cnt; i++) {
    int32_t dlen = 0;
    CHECK(mb_gpu3d_read_i32(p, (size_t)len, &pos, &dlen));
    size_t fmt_off = 0;
    if (mb_gpu3d_find_pipeline_color_fmt_offset(p + pos, (size_t)dlen, &fmt_off)) {
      int32_t fmt = -1;
      memcpy(&fmt, p + pos + fmt_off, 4);
      if (fmt != MB_GPU3D_FMT_BGRA8_UNORM) all_bgra = 0;
    } else {
      all_bgra = 0;
    }
    pos += (size_t)dlen;
    out[i] = (i == g_batch_bad_handle_at) ? -1 : mock_mk(3);
  }
  CHECK(pos == (size_t)len);
  g_batch_saw_bgra8_all = all_bgra;
  return cnt;
}

static int64_t mock_pipe_new_counting(int64_t dev, const void *d, int64_t l, char **err) {
  g_single_pipe_calls++;
  if (g_single_pipe_calls == g_single_pipe_fail_at) return -1;
  return mock_pipe_new(dev, d, l, err);
}

static void w_minimal_pipe(wbuf_t *pd, int32_t color_fmt) {
  pd->n = 0;
  w_str(pd, "");
  w_str(pd, "");
  w_str(pd, "vertex void v() {}");
  w_str(pd, "v");
  w_str(pd, "f");
  w_i32(pd, 0);
  w_i32(pd, 0);
  w_i32(pd, 0);
  w_i32(pd, 0);
  w_i32(pd, color_fmt);
  for (int i = 0; i < 14; i++) w_i32(pd, 0);
}

static void w_pipe_batch_frame(wbuf_t *frame, const wbuf_t *descs, int32_t count) {
  frame->n = 0;
  w_i32(frame, count);
  for (int32_t i = 0; i < count; i++) {
    w_i32(frame, (int32_t)descs[i].n);
    CHECK(frame->n + descs[i].n <= sizeof(frame->b));
    memcpy(frame->b + frame->n, descs[i].b, descs[i].n);
    frame->n += descs[i].n;
  }
}

static mb_gpu3d_host_texture g_ds_tex_a;
static mb_gpu3d_host_texture g_ds_tex_b;
static int g_ds_obj_a = 1, g_ds_obj_b = 2, g_ds_obj_c = 3;

static int ds_lookup_tex(void *ctx, int32_t tid, mb_gpu3d_host_texture *out) {
  int32_t base = *(int32_t *)ctx;
  if (tid == base + 1 && g_ds_tex_a.texture) { *out = g_ds_tex_a; return 1; }
  if (tid == base + 2 && g_ds_tex_b.texture) { *out = g_ds_tex_b; return 1; }
  return 0;
}

static void test_depth_sample_and_batch_pipelines(void) {
  mock_reset_state();
  g_depth_view_calls = 0;
  g_depth_view_handle = 0;
  g_depth_view_fail = 0;
  g_batch_calls = 0;
  g_batch_fail = 0;
  g_batch_bad_handle_at = -1;
  g_batch_saw_bgra8_all = 0;
  g_single_pipe_fail_at = -1;
  g_single_pipe_calls = 0;

  int dummy_dev = 1, dummy_cmd = 1;
  int32_t base = 12582912;

  // 1. Caps bits gate on `rt_depth_texture != NULL`.
  {
    mb_gpu3d_exec ex0 = {0};
    CHECK(mb_gpu3d_exec_init(&ex0, &MOCK_API, MB_GPU3D_HOST_METAL, &dummy_dev, NULL, MB_GPU3D_FMT_BGRA8_UNORM, base));
    int32_t bits0 = mb_gpu3d_exec_caps_bits(&ex0);
    CHECK((bits0 & MB_GPU3D_CAP_DEPTH_SAMPLE) == 0);
    CHECK((bits0 & MB_GPU3D_CAP_DEPTH_RESOLVE_4X) == 0);
    mb_gpu3d_exec_reset(&ex0);
  }

  mb_gpu3d_host_api api = MOCK_API;
  api.rt_depth_texture = mock_rt_depth_tex;
  api.pipelines_new = mock_pipelines_new;
  api.render_pass_host = mock_render_pass_depth;

  mb_gpu3d_exec ex = {0};
  CHECK(mb_gpu3d_exec_init(&ex, &api, MB_GPU3D_HOST_METAL, &dummy_dev, NULL, MB_GPU3D_FMT_BGRA8_UNORM, base));
  CHECK(ex.layer_depth_tex_base == MB_LAYER_DEPTH_TEX);
  int32_t bits = mb_gpu3d_exec_caps_bits(&ex);
  CHECK((bits & MB_GPU3D_CAP_DEPTH_SAMPLE) != 0);
  CHECK((bits & MB_GPU3D_CAP_DEPTH_RESOLVE_4X) != 0);

  uint8_t data[16] = {1};
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, sizeof(data)));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 1, 0, 0, 0, 0, 0));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 1, data, sizeof(data)));

  g_ds_tex_a = (mb_gpu3d_host_texture){sizeof(mb_gpu3d_host_texture), &g_ds_obj_a, 32, 32, MB_GPU3D_FMT_BGRA8_UNORM, 1};
  g_ds_tex_b = (mb_gpu3d_host_texture){sizeof(mb_gpu3d_host_texture), &g_ds_obj_b, 32, 32, MB_GPU3D_FMT_BGRA8_UNORM, 1};
  mb_gpu3d_host_texture tex_c = {sizeof(mb_gpu3d_host_texture), &g_ds_obj_c, 32, 32, MB_GPU3D_FMT_BGRA8_UNORM, 1};

  wbuf_t wp = {0};
  w_pass_hdr(&wp, 1, 0, 0, 0, 1, 1, 1.0f, 0, 0, 32, 32, 0);
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &g_ds_tex_a, 1, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp.b, (int64_t)wp.n,
                           ds_lookup_tex, &base, &dummy_cmd));
  CHECK(mb_gpu3d_exec_pass(&ex, 2, &g_ds_tex_b, 1, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, wp.b, (int64_t)wp.n,
                           ds_lookup_tex, &base, &dummy_cmd));

  // Pass 2 samples 1x depth (A) and 4x resolved depth (B) without calling texture_destroy on borrowed handle.
  int32_t vb1[1] = {1}, ts2[2] = {0, 1}, ss2[2] = {0, 0};
  int32_t tids_ab[2] = {MB_LAYER_DEPTH_TEX + 1, MB_LAYER_DEPTH_TEX + 2}, sids2[2] = {1, 1};
  w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
  w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 2, ts2, ss2, tids_ab, sids2, 0, 0, 0, 0, 0);
  int64_t tex_created_before = g_created[5], tex_destroyed_before = g_destroyed[5];
  CHECK(mb_gpu3d_exec_pass(&ex, 3, &tex_c, 1, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n,
                           ds_lookup_tex, &base, &dummy_cmd));
  CHECK(g_depth_view_calls == 2);
  CHECK(g_created[5] == tex_created_before && g_destroyed[5] == tex_destroyed_before);

  // Negative depth cases
  int32_t t0[1] = {0}, s0[1] = {0}, sid1[1] = {1};
  // Self depth sample
  {
    int32_t self_d[1] = {MB_LAYER_DEPTH_TEX + 1};
    w_pass_hdr(&wp, 1, 0, 0, 0, 1, 1, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, self_d, sid1, 0, 0, 0, 0, 0);
    CHECK(!mb_gpu3d_exec_pass(&ex, 1, &g_ds_tex_a, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp.b, (int64_t)wp.n,
                              ds_lookup_tex, &base, &dummy_cmd));
    CHECK(!mb_gpu3d_pass_scan(wp.b, (int64_t)wp.n, 32, 32, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, base + 1,
                              NULL, NULL, NULL));
  }
  // Base sentinel (lid 0)
  {
    int32_t d0[1] = {MB_LAYER_DEPTH_TEX};
    w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, d0, sid1, 0, 0, 0, 0, 0);
    CHECK(!mb_gpu3d_exec_pass(&ex, 3, &tex_c, 0, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n,
                              ds_lookup_tex, &base, &dummy_cmd));
  }
  // 4x depth rejected when depth_resolve_4x == 0
  {
    int32_t d2[1] = {MB_LAYER_DEPTH_TEX + 2};
    w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, d2, sid1, 0, 0, 0, 0, 0);
    ex.caps.depth_resolve_4x = 0;
    CHECK(!mb_gpu3d_exec_pass(&ex, 3, &tex_c, 0, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n,
                              ds_lookup_tex, &base, &dummy_cmd));
    ex.caps.depth_resolve_4x = 1;
  }
  // rt_depth_texture returning <= 0 rejects pass
  {
    int32_t d1[1] = {MB_LAYER_DEPTH_TEX + 1};
    w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, d1, sid1, 0, 0, 0, 0, 0);
    g_depth_view_fail = 1;
    CHECK(!mb_gpu3d_exec_pass(&ex, 3, &tex_c, 0, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n,
                              ds_lookup_tex, &base, &dummy_cmd));
    g_depth_view_fail = 0;
  }
  // Layer without depth (target C) rejected
  {
    int32_t d3[1] = {MB_LAYER_DEPTH_TEX + 3};
    w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, d3, sid1, 0, 0, 0, 0, 0);
    CHECK(!mb_gpu3d_exec_pass(&ex, 4, &tex_c, 0, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n,
                              ds_lookup_tex, &base, &dummy_cmd));
  }
  // Stale color texture metadata evicts RT entry and rejects pass
  {
    int32_t d1[1] = {MB_LAYER_DEPTH_TEX + 1};
    w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, d1, sid1, 0, 0, 0, 0, 0);
    size_t rt_before = ex.rt_len;
    int64_t rt_del_before = g_destroyed[4];
    g_ds_tex_a.w = 16; // resized behind executor's back
    CHECK(!mb_gpu3d_exec_pass(&ex, 3, &tex_c, 0, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n,
                              ds_lookup_tex, &base, &dummy_cmd));
    CHECK(ex.rt_len == rt_before - 1 && g_destroyed[4] == rt_del_before + 1);
  }
  // Aliasing src color texture == target->texture rejects pass
  {
    int32_t d2[1] = {MB_LAYER_DEPTH_TEX + 2};
    w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, d2, sid1, 0, 0, 0, 0, 0);
    mb_gpu3d_host_texture alias_tgt = g_ds_tex_b;
    CHECK(!mb_gpu3d_exec_pass(&ex, 3, &alias_tgt, 0, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n,
                              ds_lookup_tex, &base, &dummy_cmd));
  }

  // P1 regression: failed depth write must not leave a borrowable depth RT.
  {
    g_ds_tex_a.w = 32; // restore A metadata
    wbuf_t wp_clr = {0};
    wbuf_t wp_smp = {0};
    int32_t d1[1] = {MB_LAYER_DEPTH_TEX + 1};
    // 1) Existing same-size color-only layer A fails on first has_depth=true pass -> depth sample rejected.
    w_pass_hdr(&wp_clr, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 0);
    CHECK(mb_gpu3d_exec_pass(&ex, 1, &g_ds_tex_a, 0, MB_GPU3D_FMT_NONE, 1, wp_clr.b, (int64_t)wp_clr.n,
                             ds_lookup_tex, &base, &dummy_cmd));
    w_pass_hdr(&wp_clr, 1, 0, 0, 0, 1, 1, 1.0f, 0, 0, 32, 32, 0);
    g_fail_next_pass = 1;
    CHECK(!mb_gpu3d_exec_pass(&ex, 1, &g_ds_tex_a, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp_clr.b, (int64_t)wp_clr.n,
                              ds_lookup_tex, &base, &dummy_cmd));
    w_pass_hdr(&wp_smp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp_smp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, d1, sid1, 0, 0, 0, 0, 0);
    CHECK(!mb_gpu3d_exec_pass(&ex, 3, &tex_c, 0, MB_GPU3D_FMT_NONE, 1, wp_smp.b, (int64_t)wp_smp.n,
                              ds_lookup_tex, &base, &dummy_cmd));

    // 2) Existing 4x depth layer B fails while switching 4x -> 1x -> depth sample rejected.
    w_pass_hdr(&wp_clr, 1, 0, 0, 0, 1, 1, 1.0f, 0, 0, 32, 32, 0);
    CHECK(mb_gpu3d_exec_pass(&ex, 2, &g_ds_tex_b, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, wp_clr.b, (int64_t)wp_clr.n,
                             ds_lookup_tex, &base, &dummy_cmd));
    g_fail_next_pass = 1;
    CHECK(!mb_gpu3d_exec_pass(&ex, 2, &g_ds_tex_b, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp_clr.b, (int64_t)wp_clr.n,
                              ds_lookup_tex, &base, &dummy_cmd));
    int32_t d2[1] = {MB_LAYER_DEPTH_TEX + 2};
    w_pass_hdr(&wp_smp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp_smp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, d2, sid1, 0, 0, 0, 0, 0);
    CHECK(!mb_gpu3d_exec_pass(&ex, 3, &tex_c, 0, MB_GPU3D_FMT_NONE, 1, wp_smp.b, (int64_t)wp_smp.n,
                              ds_lookup_tex, &base, &dummy_cmd));

    // 3) Subsequent successful depth pass restores depth sampling.
    CHECK(mb_gpu3d_exec_pass(&ex, 1, &g_ds_tex_a, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp_clr.b, (int64_t)wp_clr.n,
                             ds_lookup_tex, &base, &dummy_cmd));
    CHECK(mb_gpu3d_exec_pass(&ex, 2, &g_ds_tex_b, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp_clr.b, (int64_t)wp_clr.n,
                             ds_lookup_tex, &base, &dummy_cmd));
    w_pass_hdr(&wp_smp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp_smp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, d1, sid1, 0, 0, 0, 0, 0);
    CHECK(mb_gpu3d_exec_pass(&ex, 3, &tex_c, 0, MB_GPU3D_FMT_NONE, 1, wp_smp.b, (int64_t)wp_smp.n,
                             ds_lookup_tex, &base, &dummy_cmd));
    w_pass_hdr(&wp_smp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
    w_draw_simple(&wp_smp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, t0, s0, d2, sid1, 0, 0, 0, 0, 0);
    CHECK(mb_gpu3d_exec_pass(&ex, 3, &tex_c, 0, MB_GPU3D_FMT_NONE, 1, wp_smp.b, (int64_t)wp_smp.n,
                             ds_lookup_tex, &base, &dummy_cmd));
  }

  // 2. `mb_gpu3d_exec_pipelines_create_batch` tests
  wbuf_t pd[2];
  memset(pd, 0, sizeof(pd));
  w_minimal_pipe(&pd[0], MB_GPU3D_FMT_RGBA8_UNORM);
  w_minimal_pipe(&pd[1], MB_GPU3D_FMT_RGBA8_UNORM);
  wbuf_t frame;
  memset(&frame, 0, sizeof(frame));
  w_pipe_batch_frame(&frame, pd, 2);

  int32_t ids0[1] = {1};
  int32_t empty_frame = 0;
  CHECK(mb_gpu3d_exec_pipelines_create_batch(&ex, NULL, 0, &empty_frame, 4));
  uint8_t empty_trail[5] = {0};
  CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, NULL, 0, empty_trail, 5));
  CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, ids0, -1, &empty_frame, 4));
  CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, ids0, 257, &empty_frame, 4));
  int32_t dup_ids[2] = {10, 10};
  CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, dup_ids, 2, frame.b, (int64_t)frame.n));
  int32_t bad_ids[2] = {0, 10};
  CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, bad_ids, 2, frame.b, (int64_t)frame.n));
  CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, dup_ids, 2, frame.b, (int64_t)frame.n - 1));

  // Valid batch patches RGBA8 -> BGRA8 for all entries and replaces old id=1 atomically.
  int64_t old_p1 = mb_gpu3d_map_get(&ex.pipelines, 1);
  int32_t ok_ids[2] = {1, 20};
  int64_t p_del_before = g_destroyed[3];
  CHECK(mb_gpu3d_exec_pipelines_create_batch(&ex, ok_ids, 2, frame.b, (int64_t)frame.n));
  CHECK(g_batch_calls == 1 && g_batch_saw_bgra8_all == 1);
  CHECK(mb_gpu3d_map_get(&ex.pipelines, 1) != old_p1 && mb_gpu3d_map_get(&ex.pipelines, 20) > 0);
  CHECK(g_destroyed[3] == p_del_before + 1);

  // Batch failure leaves existing id=1 untouched.
  int64_t cur_p1 = mb_gpu3d_map_get(&ex.pipelines, 1);
  g_batch_fail = 1;
  CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, ok_ids, 2, frame.b, (int64_t)frame.n));
  g_batch_fail = 0;
  CHECK(mb_gpu3d_map_get(&ex.pipelines, 1) == cur_p1);

  // Backend returning partial invalid handle destroys valid sibling handles and fails.
  g_batch_bad_handle_at = 1;
  int p_live_before = g_live[3];
  CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, ok_ids, 2, frame.b, (int64_t)frame.n));
  g_batch_bad_handle_at = -1;
  CHECK(g_live[3] == p_live_before);

  // OOM during patch malloc fails cleanly without mutating existing map entries.
  {
    int64_t pre_p1 = mb_gpu3d_map_get(&ex.pipelines, 1);
    int pre_live = g_live[3];
    g_test_malloc_fail_at = 1;
    CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, ok_ids, 2, frame.b, (int64_t)frame.n));
    g_test_malloc_fail_at = 0;
    CHECK(mb_gpu3d_map_get(&ex.pipelines, 1) == pre_p1 && g_live[3] == pre_live);
  }

  // Larger batch (20 pipelines) exercises pre-reserved map growth before insertion.
  {
    int32_t many_ids[20];
    wbuf_t many_pd[20];
    static wbuf_t many_frame;
    for (int i = 0; i < 20; i++) {
      many_ids[i] = 100 + i;
      w_minimal_pipe(&many_pd[i], MB_GPU3D_FMT_RGBA8_UNORM);
    }
    w_pipe_batch_frame(&many_frame, many_pd, 20);
    CHECK(mb_gpu3d_exec_pipelines_create_batch(&ex, many_ids, 20, many_frame.b, (int64_t)many_frame.n));
    for (int i = 0; i < 20; i++) CHECK(mb_gpu3d_map_get(&ex.pipelines, 100 + i) > 0);
  }

  // `pipelines_new == NULL` fallback rollback and success.
  mb_gpu3d_exec_reset(&ex);
  api.pipelines_new = NULL;
  api.pipeline_new = mock_pipe_new_counting;
  CHECK(mb_gpu3d_exec_init(&ex, &api, MB_GPU3D_HOST_METAL, &dummy_dev, NULL, MB_GPU3D_FMT_BGRA8_UNORM, base));
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 1, data, sizeof(data)));
  int64_t fb_p1 = mb_gpu3d_map_get(&ex.pipelines, 1);
  g_single_pipe_calls = 0;
  g_single_pipe_fail_at = 2;
  int live_fb = g_live[3];
  CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, ok_ids, 2, frame.b, (int64_t)frame.n));
  CHECK(g_single_pipe_calls == 2 && g_live[3] == live_fb && mb_gpu3d_map_get(&ex.pipelines, 1) == fb_p1);

  g_single_pipe_calls = 0;
  g_single_pipe_fail_at = -1;
  CHECK(mb_gpu3d_exec_pipelines_create_batch(&ex, ok_ids, 2, frame.b, (int64_t)frame.n));
  CHECK(g_single_pipe_calls == 2 && mb_gpu3d_map_get(&ex.pipelines, 1) != fb_p1 &&
        mb_gpu3d_map_get(&ex.pipelines, 20) > 0);

  mb_gpu3d_exec_reset(&ex);
  for (int k = 1; k <= 5; k++) {
    CHECK(g_live[k] == 0 && g_created[k] == g_destroyed[k]);
  }
  printf("gpu3d_exec_test: depth_sample_and_batch_pipelines OK\n");
}

static uint8_t g_cap_pipe_buf[4][2048];
static size_t g_cap_pipe_len[4];
static int g_cap_pipe_n = 0;

static int64_t mock_pipe_capture(int64_t dev, const void *d, int64_t l, char **err) {
  (void)dev;
  (void)err;
  CHECK(d && l > 0 && (size_t)l <= sizeof(g_cap_pipe_buf[0]));
  if (g_cap_pipe_n < 4) {
    memcpy(g_cap_pipe_buf[g_cap_pipe_n], d, (size_t)l);
    g_cap_pipe_len[g_cap_pipe_n] = (size_t)l;
  }
  g_cap_pipe_n++;
  return mock_mk(3);
}

static int mock_pipelines_capture(int64_t dev, const void *descs, int64_t len, int64_t *out, int64_t cap,
                                  int32_t *failed_index, char **err) {
  (void)dev;
  (void)failed_index;
  (void)err;
  const uint8_t *p = (const uint8_t *)descs;
  size_t pos = 0;
  int32_t cnt = 0;
  CHECK(mb_gpu3d_read_i32(p, (size_t)len, &pos, &cnt));
  CHECK(cap >= cnt);
  for (int32_t i = 0; i < cnt; i++) {
    int32_t dlen = 0;
    CHECK(mb_gpu3d_read_i32(p, (size_t)len, &pos, &dlen));
    CHECK(dlen > 0 && (size_t)dlen <= (size_t)len - pos);
    if (g_cap_pipe_n < 4) {
      CHECK((size_t)dlen <= sizeof(g_cap_pipe_buf[0]));
      memcpy(g_cap_pipe_buf[g_cap_pipe_n], p + pos, (size_t)dlen);
      g_cap_pipe_len[g_cap_pipe_n] = (size_t)dlen;
    }
    g_cap_pipe_n++;
    pos += (size_t)dlen;
    out[i] = mock_mk(3);
  }
  CHECK(pos == (size_t)len);
  return cnt;
}

static void w_full_pipe_v01(wbuf_t *pd, int32_t color_fmt, int32_t n_attrs) {
  pd->n = 0;
  w_str(pd, "vs_glsl");
  w_str(pd, "fs_glsl");
  w_str(pd, "msl_src");
  w_str(pd, "vs_m");
  w_str(pd, "fs_m");
  w_i32(pd, 0); // n_ub
  w_i32(pd, 0); // n_tb
  w_i32(pd, 12); // stride
  w_i32(pd, n_attrs);
  for (int32_t a = 0; a < n_attrs; a++) {
    w_i32(pd, a);
    w_i32(pd, 2); // Float32x3
    w_i32(pd, a * 12);
  }
  w_i32(pd, color_fmt);
  for (int i = 0; i < 15; i++) w_i32(pd, 0); // remaining 15 v0.1 ints (64 bytes total from color_format)
}

static void w_pipe_v02(wbuf_t *pd, int32_t poly_on, int32_t n_streams, int32_t step_mode, int32_t n_attrs,
                       int32_t stream_idx) {
  w_i32(pd, poly_on);
  w_f32(pd, 0.0f);
  w_f32(pd, 0.0f);
  w_i32(pd, n_streams);
  for (int32_t s = 0; s < n_streams; s++) {
    w_i32(pd, 12);
    w_i32(pd, step_mode);
  }
  for (int32_t a = 0; a < n_attrs; a++) w_i32(pd, stream_idx);
}

static void w_pipe_v04(wbuf_t *pd, const char *src, const char *vs, const char *fs) {
  w_str(pd, src);
  w_str(pd, vs);
  w_str(pd, fs);
}

static void w_pipe_v05(wbuf_t *pd, const char *src, const char *vs, const char *fs) {
  w_str(pd, src);
  w_str(pd, vs);
  w_str(pd, fs);
}

static void test_pipeline_v05_wgsl_strip(void) {
  mock_reset_state();
  int dummy_dev = 1;
  int32_t base = 12582912;

  mb_gpu3d_host_api api = MOCK_API;
  api.pipeline_new = mock_pipe_capture;
  api.pipelines_new = mock_pipelines_capture;

  mb_gpu3d_exec ex = {0};
  CHECK(mb_gpu3d_exec_init(&ex, &api, MB_GPU3D_HOST_METAL, &dummy_dev, NULL, MB_GPU3D_FMT_BGRA8_UNORM, base));

  // Build v0.1+v0.2+v0.4+v0.5 (with non-empty HLSL)
  wbuf_t p_v04 = {0};
  w_full_pipe_v01(&p_v04, MB_GPU3D_FMT_RGBA8_UNORM, 1);
  w_pipe_v02(&p_v04, 0, 1, 0, 1, 0);
  w_pipe_v04(&p_v04, "hlsl_code", "vs_h", "ps_h");

  wbuf_t p_v05 = p_v04;
  w_pipe_v05(&p_v05, "wgsl_code", "vs_w", "fs_w");

  // Single create strips v0.5 cleanly and patches RGBA8 -> BGRA8.
  g_cap_pipe_n = 0;
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 1, p_v05.b, (int64_t)p_v05.n));
  CHECK(g_cap_pipe_n == 1 && g_cap_pipe_len[0] == p_v04.n);
  size_t cf_off = 0;
  CHECK(mb_gpu3d_find_pipeline_color_fmt_offset(g_cap_pipe_buf[0], g_cap_pipe_len[0], &cf_off));
  int32_t got_fmt = -1;
  memcpy(&got_fmt, g_cap_pipe_buf[0] + cf_off, 4);
  CHECK(got_fmt == MB_GPU3D_FMT_BGRA8_UNORM);
  // Every byte except patched color_format must match p_v04 verbatim.
  for (size_t i = 0; i < p_v04.n; i++) {
    if (i >= cf_off && i < cf_off + 4) continue;
    CHECK(g_cap_pipe_buf[0][i] == p_v04.b[i]);
  }

  // Empty v0.4 + v0.5 also strips cleanly to exact v0.4 boundary.
  wbuf_t p_empty_v04 = {0};
  w_full_pipe_v01(&p_empty_v04, MB_GPU3D_FMT_RGBA16_FLOAT, 1);
  w_pipe_v02(&p_empty_v04, 1, 1, 0, 1, 0);
  w_pipe_v04(&p_empty_v04, "", "", "");
  wbuf_t p_wgsl_only = p_empty_v04;
  w_pipe_v05(&p_wgsl_only, "@vertex fn vs_w(){}", "vs_w", "fs_w");
  g_cap_pipe_n = 0;
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 2, p_wgsl_only.b, (int64_t)p_wgsl_only.n));
  CHECK(g_cap_pipe_n == 1 && g_cap_pipe_len[0] == p_empty_v04.n);
  CHECK(memcmp(g_cap_pipe_buf[0], p_empty_v04.b, p_empty_v04.n) == 0);

  // Truncated v0.5, missing string, negative length, trailing byte after v0.5 -> rejected BEFORE pipeline_new.
  g_cap_pipe_n = 0;
  CHECK(!mb_gpu3d_exec_pipeline_create(&ex, 3, p_v05.b, (int64_t)p_v05.n - 1));
  CHECK(!mb_gpu3d_exec_pipeline_create(&ex, 3, p_v05.b, (int64_t)(p_v04.n + 4)));
  {
    wbuf_t p_trail = p_v05;
    p_trail.b[p_trail.n++] = 0xAB;
    CHECK(!mb_gpu3d_exec_pipeline_create(&ex, 3, p_trail.b, (int64_t)p_trail.n));
  }
  {
    wbuf_t p_neg = p_v04;
    w_i32(&p_neg, -1);
    w_str(&p_neg, "vs_w");
    w_str(&p_neg, "fs_w");
    CHECK(!mb_gpu3d_exec_pipeline_create(&ex, 3, p_neg.b, (int64_t)p_neg.n));
  }
  // Truncated v0.4 and invalid v0.2 -> rejected BEFORE pipeline_new.
  CHECK(!mb_gpu3d_exec_pipeline_create(&ex, 3, p_v04.b, (int64_t)p_v04.n - 1));
  {
    wbuf_t p_bad_v02 = {0};
    w_full_pipe_v01(&p_bad_v02, MB_GPU3D_FMT_RGBA8_UNORM, 1);
    w_pipe_v02(&p_bad_v02, 2, 1, 0, 1, 0); // poly_on = 2 invalid
    CHECK(!mb_gpu3d_exec_pipeline_create(&ex, 3, p_bad_v02.b, (int64_t)p_bad_v02.n));
  }
  {
    wbuf_t p_bad_st = {0};
    w_full_pipe_v01(&p_bad_st, MB_GPU3D_FMT_RGBA8_UNORM, 1);
    w_pipe_v02(&p_bad_st, 0, 0, 0, 1, 0); // n_streams = 0 invalid
    CHECK(!mb_gpu3d_exec_pipeline_create(&ex, 3, p_bad_st.b, (int64_t)p_bad_st.n));
  }
  {
    wbuf_t p_bad_idx = {0};
    w_full_pipe_v01(&p_bad_idx, MB_GPU3D_FMT_RGBA8_UNORM, 1);
    w_pipe_v02(&p_bad_idx, 0, 1, 0, 1, 1); // stream_idx out of range
    CHECK(!mb_gpu3d_exec_pipeline_create(&ex, 3, p_bad_idx.b, (int64_t)p_bad_idx.n));
  }
  CHECK(g_cap_pipe_n == 0);

  // Batch create: mixed v0.4 + v0.5 entries (pipelines_new path) strips only v0.5 and patches BGRA8.
  wbuf_t descs[2] = {p_v04, p_v05};
  wbuf_t frame = {0};
  w_pipe_batch_frame(&frame, descs, 2);
  int32_t ids[2] = {10, 11};
  g_cap_pipe_n = 0;
  CHECK(mb_gpu3d_exec_pipelines_create_batch(&ex, ids, 2, frame.b, (int64_t)frame.n));
  CHECK(g_cap_pipe_n == 2 && g_cap_pipe_len[0] == p_v04.n && g_cap_pipe_len[1] == p_v04.n);
  CHECK(memcmp(g_cap_pipe_buf[0], g_cap_pipe_buf[1], p_v04.n) == 0);
  int32_t bfmt = -1;
  memcpy(&bfmt, g_cap_pipe_buf[1] + cf_off, 4);
  CHECK(bfmt == MB_GPU3D_FMT_BGRA8_UNORM);

  // Batch with one truncated v0.5 rejects entire batch before calling backend.
  wbuf_t bad_v05 = p_v05;
  bad_v05.n -= 1;
  wbuf_t bad_descs[2] = {p_v04, bad_v05};
  w_pipe_batch_frame(&frame, bad_descs, 2);
  int32_t bad_ids[2] = {10, 12};
  int64_t keep_p10 = mb_gpu3d_map_get(&ex.pipelines, 10);
  g_cap_pipe_n = 0;
  CHECK(!mb_gpu3d_exec_pipelines_create_batch(&ex, bad_ids, 2, frame.b, (int64_t)frame.n));
  CHECK(g_cap_pipe_n == 0 && mb_gpu3d_map_get(&ex.pipelines, 10) == keep_p10 &&
        mb_gpu3d_map_get(&ex.pipelines, 12) == 0);

  // Batch fallback path (`pipelines_new == NULL`) also strips v0.5 cleanly.
  mb_gpu3d_exec_reset(&ex);
  api.pipelines_new = NULL;
  CHECK(mb_gpu3d_exec_init(&ex, &api, MB_GPU3D_HOST_METAL, &dummy_dev, NULL, MB_GPU3D_FMT_BGRA8_UNORM, base));
  w_pipe_batch_frame(&frame, descs, 2);
  g_cap_pipe_n = 0;
  CHECK(mb_gpu3d_exec_pipelines_create_batch(&ex, ids, 2, frame.b, (int64_t)frame.n));
  CHECK(g_cap_pipe_n == 2 && g_cap_pipe_len[0] == p_v04.n && g_cap_pipe_len[1] == p_v04.n);
  CHECK(memcmp(g_cap_pipe_buf[0], g_cap_pipe_buf[1], p_v04.n) == 0);

  mb_gpu3d_exec_reset(&ex);
  for (int k = 1; k <= 5; k++) {
    CHECK(g_live[k] == 0 && g_created[k] == g_destroyed[k]);
  }
  printf("gpu3d_exec_test: pipeline_v05_wgsl_strip OK\n");
}

static const char *g_mock_backend_str = "mock";
static const char *mock_backend_name_var(void) { return g_mock_backend_str; }
static int64_t mock_tex_new(int64_t dev, int w, int h, int fmt, int mipmaps, const void *data, int64_t len,
                            char **err) {
  (void)dev;
  (void)err;
  CHECK(w > 0 && h > 0 && data != NULL && len > 0);
  CHECK(mipmaps == 0 || mipmaps == 1);
  CHECK(fmt != MB_GPU3D_FMT_RGBA32_FLOAT || mipmaps == 0);
  return mock_flaky() ? -1 : mock_mk(5);
}

static void test_texture_and_backend_name(void) {
  mock_reset_state();
  mb_gpu3d_exec ex;
  memset(&ex, 0, sizeof(ex));
  char name_buf[32];
  CHECK(mb_gpu3d_exec_backend_name(&ex, name_buf, (int32_t)sizeof(name_buf)) == 0);

  int dummy_dev = 1;
  mb_gpu3d_host_api api_no_texnew = MOCK_API;
  CHECK(mb_gpu3d_api_valid(&api_no_texnew));
  CHECK(mb_gpu3d_exec_init(&ex, &api_no_texnew, MB_GPU3D_HOST_METAL, &dummy_dev, NULL,
                           MB_GPU3D_FMT_BGRA8_UNORM, 12582912));
  uint8_t px4[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 255, 255};
  // Missing `texture_new` fails closed cleanly without crashing.
  CHECK(!mb_gpu3d_exec_texture_create(&ex, 1, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 0, px4, sizeof(px4)));
  mb_gpu3d_exec_reset(&ex);

  mb_gpu3d_host_api api = MOCK_API;
  api.backend_name = mock_backend_name_var;
  api.texture_new = mock_tex_new;
  g_mock_backend_str = "MeTaL";
  CHECK(mb_gpu3d_exec_init(&ex, &api, MB_GPU3D_HOST_METAL, &dummy_dev, NULL,
                           MB_GPU3D_FMT_BGRA8_UNORM, 12582912));
  CHECK(mb_gpu3d_exec_backend_name(&ex, name_buf, 1) == 0);
  CHECK(mb_gpu3d_exec_backend_name(&ex, name_buf, 5) == 0);
  CHECK(mb_gpu3d_exec_backend_name(&ex, name_buf, (int32_t)sizeof(name_buf)) == 5);
  CHECK(strcmp(name_buf, "metal") == 0);

  // All 5 formats valid (4 with mipmaps=1, RGBA32_FLOAT only with mipmaps=0).
  uint8_t px8[32];
  uint8_t px16[64];
  memset(px8, 0, sizeof(px8));
  memset(px16, 0, sizeof(px16));
  CHECK(mb_gpu3d_exec_texture_create(&ex, 1, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 0, px4, sizeof(px4)));
  CHECK(mb_gpu3d_exec_texture_create(&ex, 2, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM_SRGB, 1, px4, sizeof(px4)));
  CHECK(mb_gpu3d_exec_texture_create(&ex, 3, 2, 2, MB_GPU3D_FMT_RG16_FLOAT, 1, px4, sizeof(px4)));
  CHECK(mb_gpu3d_exec_texture_create(&ex, 4, 2, 2, MB_GPU3D_FMT_RGBA16_FLOAT, 1, px8, sizeof(px8)));
  CHECK(mb_gpu3d_exec_texture_create(&ex, 5, 2, 2, MB_GPU3D_FMT_RGBA32_FLOAT, 0, px16, sizeof(px16)));
  CHECK(mb_gpu3d_exec_live_counts(&ex).texs == 5);
  CHECK(g_live[5] == 5);

  // Invalid IDs, dims, formats, mipmaps, length, overflow, max_texture_dim.
  CHECK(!mb_gpu3d_exec_texture_create(&ex, 0, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 0, px4, sizeof(px4)));
  CHECK(!mb_gpu3d_exec_texture_create(&ex, -1, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 0, px4, sizeof(px4)));
  CHECK(!mb_gpu3d_exec_texture_create(&ex, MB_GPU3D_TEX_MAX_ID + 1, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 0, px4, sizeof(px4)));
  CHECK(!mb_gpu3d_exec_texture_create(&ex, 10, 0, 2, MB_GPU3D_FMT_RGBA8_UNORM, 0, px4, sizeof(px4)));
  CHECK(!mb_gpu3d_exec_texture_create(&ex, 10, 2, 2, MB_GPU3D_FMT_DEPTH32_FLOAT, 0, px4, sizeof(px4)));
  CHECK(!mb_gpu3d_exec_texture_create(&ex, 10, 2, 2, MB_GPU3D_FMT_BGRA8_UNORM, 0, px4, sizeof(px4)));
  CHECK(!mb_gpu3d_exec_texture_create(&ex, 10, 2, 2, MB_GPU3D_FMT_RGBA32_FLOAT, 1, px16, sizeof(px16)));
  CHECK(!mb_gpu3d_exec_texture_create(&ex, 10, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 2, px4, sizeof(px4)));
  CHECK(!mb_gpu3d_exec_texture_create(&ex, 10, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 0, px4, sizeof(px4) - 1));
  CHECK(!mb_gpu3d_exec_texture_create(&ex, 10, 0x40000000, 4, MB_GPU3D_FMT_RGBA8_UNORM, 0, px4, sizeof(px4)));
  CHECK(!mb_gpu3d_exec_texture_create(&ex, 10, ex.caps.max_texture_dim + 1, 1, MB_GPU3D_FMT_RGBA8_UNORM, 0, px4, sizeof(px4)));
  CHECK(mb_gpu3d_exec_live_counts(&ex).texs == 5);

  // Overwrite destroys old handle cleanly.
  int64_t created_before = g_created[5];
  int64_t destroyed_before = g_destroyed[5];
  CHECK(mb_gpu3d_exec_texture_create(&ex, 1, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 1, px4, sizeof(px4)));
  CHECK(g_created[5] == created_before + 1 && g_destroyed[5] == destroyed_before + 1 && g_live[5] == 5);

  // Owned wrap helper (rejects RGBA32_FLOAT levels != 1).
  int dummy_tex = 1;
  mb_gpu3d_host_texture ht = {(uint32_t)sizeof(ht), &dummy_tex, 2, 2, MB_GPU3D_FMT_RGBA32_FLOAT, 2};
  CHECK(!mb_gpu3d_exec_texture_wrap_owned(&ex, 6, &ht));
  ht.fmt = MB_GPU3D_FMT_RGBA8_UNORM_SRGB;
  CHECK(mb_gpu3d_exec_texture_wrap_owned(&ex, 6, &ht));
  CHECK(mb_gpu3d_exec_live_counts(&ex).texs == 6 && g_live[5] == 6);

  // CPU mipmap downsample accuracy: linear vs sRGB and f16 round-trip.
  CHECK(mb_gpu3d_mip_count(4, 2) == 3 && mb_gpu3d_mip_count(1, 1) == 1);
  uint8_t srgb_src[16] = {255, 0, 0, 255, 0, 0, 0, 0, 255, 0, 0, 255, 0, 0, 0, 0};
  uint8_t unorm_dst[4] = {0}, srgb_dst[4] = {0};
  CHECK(mb_gpu3d_downsample_mip(MB_GPU3D_FMT_RGBA8_UNORM, srgb_src, 2, 2, unorm_dst, 1, 1));
  CHECK(mb_gpu3d_downsample_mip(MB_GPU3D_FMT_RGBA8_UNORM_SRGB, srgb_src, 2, 2, srgb_dst, 1, 1));
  CHECK(unorm_dst[0] == 128 && unorm_dst[3] == 128);
  CHECK(srgb_dst[0] >= 186 && srgb_dst[0] <= 190 && srgb_dst[3] == 128);
  uint16_t h_one = mb_gpu3d_f32_to_f16(1.0f), h_three = mb_gpu3d_f32_to_f16(3.0f);
  CHECK(fabsf(mb_gpu3d_f16_to_f32(mb_gpu3d_f32_to_f16(0.5f)) - 0.5f) < 1e-4f);
  uint16_t rg_src[8] = {h_one, h_three, h_three, h_one, h_one, h_three, h_three, h_one};
  uint16_t rg_dst[2] = {0};
  CHECK(mb_gpu3d_downsample_mip(MB_GPU3D_FMT_RG16_FLOAT, (const uint8_t *)rg_src, 2, 2, (uint8_t *)rg_dst, 1, 1));
  CHECK(fabsf(mb_gpu3d_f16_to_f32(rg_dst[0]) - 2.0f) < 1e-3f && fabsf(mb_gpu3d_f16_to_f32(rg_dst[1]) - 2.0f) < 1e-3f);

  // `exec_pass` resolves MB_GPU3D_TEX_BASE + id even with lookup_tex == NULL and does NOT push into tmp_texs.
  wbuf_t pd = {0};
  w_full_pipe_v01(&pd, MB_GPU3D_FMT_RGBA8_UNORM, 1);
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 1, pd.b, (int64_t)pd.n));
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, px4, sizeof(px4)));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 1, 0, 0, 0, 0, 0));
  mb_gpu3d_host_texture tgt = {(uint32_t)sizeof(tgt), &dummy_dev, 8, 8, MB_GPU3D_FMT_BGRA8_UNORM, 1};
  int32_t tids[3] = {MB_GPU3D_TEX_BASE + 1, MB_GPU3D_TEX_BASE, MB_GPU3D_TEX_BASE + MB_GPU3D_TEX_MAX_ID + 1};
  for (int i = 0; i < 3; i++) {
    wbuf_t pb = {0};
    w_i32(&pb, 1); w_f32(&pb, 0); w_f32(&pb, 0); w_f32(&pb, 0); w_f32(&pb, 1);
    w_i32(&pb, 0); w_f32(&pb, 1);
    w_i32(&pb, 0); w_i32(&pb, 0); w_i32(&pb, 8); w_i32(&pb, 8);
    w_i32(&pb, 1); w_i32(&pb, 1); w_i32(&pb, 1); w_i32(&pb, 1);
    w_i32(&pb, 0); w_i32(&pb, 0); w_i32(&pb, 3); w_i32(&pb, 0); w_i32(&pb, 1);
    w_i32(&pb, 0);
    w_i32(&pb, 1); w_i32(&pb, 0); w_i32(&pb, 0); w_i32(&pb, tids[i]); w_i32(&pb, 1);
    w_i32(&pb, 0); w_i32(&pb, 0); w_i32(&pb, 0); w_i32(&pb, 0); w_i32(&pb, 0);
    int scan_ok = mb_gpu3d_pass_scan(pb.b, (int64_t)pb.n, 8, 8, MB_GPU3D_FMT_NONE, 1, 12582913, NULL, NULL, NULL);
    int exec_ok = mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, MB_GPU3D_FMT_NONE, 1, pb.b, (int64_t)pb.n, NULL, NULL, &dummy_dev);
    CHECK(scan_ok == (i == 0));
    CHECK(exec_ok == (i == 0));
    CHECK(g_live[5] == 6);
  }

  // `tables_save` / `tables_restore` preserves textures map.
  mb_gpu3d_tables_snapshot snap;
  CHECK(mb_gpu3d_exec_tables_save(&ex, &snap));
  CHECK(snap.textures.count == 6);
  mb_gpu3d_exec_texture_destroy(&ex, 6);
  CHECK(mb_gpu3d_exec_live_counts(&ex).texs == 5 && g_live[5] == 5);
  mb_gpu3d_exec_tables_restore(&ex, &snap);
  CHECK(mb_gpu3d_exec_live_counts(&ex).texs == 6);
  // Restore removed the live pointer to id 6 without calling destroy; clear id 6 cleanly before exec_clear.
  mb_gpu3d_map_del(&ex.textures, 6);
  CHECK(mb_gpu3d_exec_live_counts(&ex).texs == 5);

  mb_gpu3d_exec_clear(&ex);
  CHECK(mb_gpu3d_exec_live_counts(&ex).texs == 0 && g_live[5] == 0);
  CHECK(mb_gpu3d_exec_backend_name(&ex, name_buf, (int32_t)sizeof(name_buf)) == 5);

  mb_gpu3d_exec_reset(&ex);
  CHECK(mb_gpu3d_exec_backend_name(&ex, name_buf, (int32_t)sizeof(name_buf)) == 0);
  for (int k = 1; k <= 5; k++) {
    CHECK(g_live[k] == 0 && g_created[k] == g_destroyed[k]);
  }
  printf("gpu3d_exec_test: texture_and_backend_name OK\n");
}

// ---- Pipelines compiled by a worker (`mb_gpu3d_exec_pipelines_start`) ----
//
// The bridge's jobs are played by a table that holds each one to its rules: run at most once, ended exactly once (by
// `finish`, only after its run, or by `drop`), never touched after. `spawn` keeps the work for the test to run at the
// moment it wants, or gives it to a thread.

enum { JT_MAX = 65536, JT_NEW = 1, JT_RUNNING, JT_RAN, JT_ENDED };
typedef struct {
  int state;
  int count;
  int fail;
} jt_job;
static jt_job jt_jobs[JT_MAX];
static pthread_mutex_t jt_mu = PTHREAD_MUTEX_INITIALIZER;
static int jt_asks, jt_cap, jt_live, jt_now, jt_refuse_once;
static int jt_n, jt_refuse, jt_fail, jt_finishes, jt_drops, jt_threads, jt_refuse_spawn;
static int jt_wakes, jt_working;  // atomics
static char jt_said[1200];
static int jt_says;
static void (*jt_during)(void);
static struct {
  void (*fn)(void *);
  void *arg;
} jt_kept[JT_MAX];
static int jt_kept_n, jt_kept_at;

static char *jt_str(const char *s) {
  char *p = (char *)malloc(strlen(s) + 1);
  CHECK(p != NULL);
  strcpy(p, s);
  return p;
}
static int64_t jt_new(int64_t dev, const void *descs, int64_t len, char **err) {
  CHECK(dev == 999999 && descs && len >= 4);
  jt_asks++;
  int no = jt_refuse ? jt_refuse : jt_refuse_once;
  jt_refuse_once = 0;
  pthread_mutex_lock(&jt_mu);
  if (!no && jt_cap && jt_live >= jt_cap) no = -7;
  pthread_mutex_unlock(&jt_mu);
  if (no) {
    *err = jt_str("too many");
    return no;
  }
  int32_t count = 0;
  memcpy(&count, descs, 4);
  pthread_mutex_lock(&jt_mu);
  jt_live++;
  CHECK(jt_n + 1 < JT_MAX);
  int64_t j = ++jt_n;
  jt_jobs[j] = (jt_job){JT_NEW, count, jt_fail};
  pthread_mutex_unlock(&jt_mu);
  return j;
}
static int jt_run(int64_t j) {
  pthread_mutex_lock(&jt_mu);
  CHECK(jt_jobs[j].state == JT_NEW || jt_jobs[j].state == JT_ENDED);
  int go = jt_jobs[j].state == JT_NEW;
  if (go) jt_jobs[j].state = JT_RUNNING;
  pthread_mutex_unlock(&jt_mu);
  if (!go) return -2;
  if (jt_during) jt_during();
  if (jt_threads) sched_yield();
  pthread_mutex_lock(&jt_mu);
  if (jt_jobs[j].state == JT_RUNNING) jt_jobs[j].state = JT_RAN;
  int fail = jt_jobs[j].fail;
  pthread_mutex_unlock(&jt_mu);
  return fail ? -4 : 0;
}
static int jt_finish(int64_t dev, int64_t j, int64_t *out, int64_t cap, int32_t *failed, char **err) {
  CHECK(dev == 999999);
  pthread_mutex_lock(&jt_mu);
  CHECK(jt_jobs[j].state == JT_RAN && cap >= jt_jobs[j].count);
  jt_jobs[j].state = JT_ENDED;
  jt_live--;
  int fail = jt_jobs[j].fail, count = jt_jobs[j].count;
  pthread_mutex_unlock(&jt_mu);
  jt_finishes++;
  if (fail) {
    *failed = 0;
    *err = jt_str("pipeline 0: no such function");
    return -4;
  }
  for (int i = 0; i < count; i++) out[i] = mock_mk(3);
  return count;
}
static void jt_drop(int64_t j) {
  pthread_mutex_lock(&jt_mu);
  CHECK(jt_jobs[j].state != JT_ENDED && jt_jobs[j].state != 0);
  jt_jobs[j].state = JT_ENDED;
  jt_live--;
  pthread_mutex_unlock(&jt_mu);
  jt_drops++;
}
static int jt_batch_now(int64_t dev, const void *descs, int64_t len, int64_t *out, int64_t cap, int32_t *failed,
                        char **err) {
  (void)dev;
  (void)len;
  int32_t count = 0;
  memcpy(&count, descs, 4);
  // (never by a host that has workers, but for what is asked for as made at once)
  CHECK(cap >= count && jt_now);
  g_batch_calls++;
  if (jt_fail) {
    *failed = 0;
    *err = jt_str("pipeline 0: no such function");
    return -4;
  }
  for (int i = 0; i < count; i++) out[i] = mock_mk(3);
  return count;
}
static void *jt_thread(void *arg) {
  int k = (int)(intptr_t)arg;
  jt_kept[k].fn(jt_kept[k].arg);
  __atomic_sub_fetch(&jt_working, 1, __ATOMIC_ACQ_REL);
  return NULL;
}
static int jt_spawn(void (*fn)(void *), void *arg) {
  if (jt_refuse_spawn) return 0;
  CHECK(jt_kept_n < JT_MAX);
  int k = jt_kept_n++;
  jt_kept[k].fn = fn;
  jt_kept[k].arg = arg;
  if (jt_threads) {
    pthread_t t;
    __atomic_add_fetch(&jt_working, 1, __ATOMIC_ACQ_REL);
    CHECK(pthread_create(&t, NULL, jt_thread, (void *)(intptr_t)k) == 0);
    pthread_detach(t);
  }
  return 1;
}
static mb_gpu3d_run *jt_running;  // whose worker `jt_work` runs
static void jt_wake(void) {
  // (the frame it brings may ask at once, on another thread)
  CHECK(!jt_running || mb_gpu3d_flag_get(&jt_running->over));
  __atomic_add_fetch(&jt_wakes, 1, __ATOMIC_ACQ_REL);
}
static void jt_say(const char *line) {
  snprintf(jt_said, sizeof(jt_said), "%s", line);
  jt_says++;
}
static int jt_work(void) {  // the oldest work kept; 0: none
  if (jt_kept_at == jt_kept_n) return 0;
  int k = jt_kept_at++;
  jt_running = (mb_gpu3d_run *)jt_kept[k].arg;
  jt_kept[k].fn(jt_kept[k].arg);
  jt_running = NULL;
  return 1;
}

static mb_gpu3d_host_api jt_api;
static mb_gpu3d_exec jt_ex;
static int jt_dev = 1;

static void jt_init(void) {
  CHECK(mb_gpu3d_exec_init(&jt_ex, &jt_api, MB_GPU3D_HOST_METAL, &jt_dev, NULL, MB_GPU3D_FMT_RGBA8_UNORM, 1000));
}
static void jt_begin(void) {
  mock_reset_state();
  memset(jt_jobs, 0, sizeof(jt_jobs));
  jt_asks = jt_cap = jt_live = jt_now = jt_refuse_once = 0;
  jt_n = jt_refuse = jt_fail = jt_finishes = jt_drops = jt_wakes = jt_says = jt_refuse_spawn = 0;
  jt_kept_n = jt_kept_at = 0;
  jt_said[0] = 0;
  jt_during = NULL;
  g_batch_calls = 0;
  jt_api = MOCK_API;
  jt_api.pipelines_new = jt_batch_now;
  jt_api.pipeline_job_new = jt_new;
  jt_api.pipeline_job_run = jt_run;
  jt_api.pipeline_job_finish = jt_finish;
  jt_api.pipeline_job_drop = jt_drop;
  memset(&jt_ex, 0, sizeof(jt_ex));
  jt_ex.ways = (mb_gpu3d_ways){jt_spawn, jt_wake, jt_say};
  jt_init();
}
// Every worker has run, every job ended once, nothing is left on the device.
static void jt_end(void) {
  while (jt_work()) {}
  mb_gpu3d_exec_reset(&jt_ex);
  for (int j = 1; j <= jt_n; j++) CHECK(jt_jobs[j].state == JT_ENDED);
  CHECK(g_live[3] == 0 && jt_ex.batches == NULL && jt_ex.waiting.count == 0);
}
static int jt_start(int32_t first, int32_t n) {
  wbuf_t w = {0};
  int32_t ids[64];
  CHECK(n <= 64);
  w_i32(&w, n);
  for (int32_t i = 0; i < n; i++) {
    ids[i] = first + i;
    w_i32(&w, 4);
    w_i32(&w, 7);
  }
  return mb_gpu3d_exec_pipelines_start(&jt_ex, ids, n, w.b, (int64_t)w.n);
}
static int jt_all(int32_t first, int32_t n, int want) {
  for (int32_t i = 0; i < n; i++) {
    if (mb_gpu3d_exec_pipeline_status(&jt_ex, first + i) != want) return 0;
  }
  return 1;
}
static int jt_pass(int32_t pipe) {
  int tex = 0, cmd = 1;
  int32_t vb = 900;
  uint8_t data[36] = {0};
  if (!mb_gpu3d_map_get(&jt_ex.buffers, vb)) CHECK(mb_gpu3d_exec_buffer_create(&jt_ex, vb, 0, data, sizeof(data)));
  mb_gpu3d_host_texture target = {sizeof(target), &tex, 32, 32, MB_GPU3D_FMT_RGBA8_UNORM, 1};
  wbuf_t w = {0};
  w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 1);
  w_draw_simple(&w, pipe, 1, &vb, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  int waits = mb_gpu3d_exec_pass_waits(&jt_ex, w.b, (int64_t)w.n, 32, 32, MB_GPU3D_FMT_NONE, 1, 1001, test_lookup_tex,
                                       &tex) > 0;
  int drawn = mb_gpu3d_exec_pass(&jt_ex, 1, &target, 0, MB_GPU3D_FMT_NONE, 1, w.b, (int64_t)w.n, test_lookup_tex, &tex,
                                 &cmd);
  CHECK(!(waits && drawn));
  return drawn ? 1 : waits ? 0 : -1;
}

static void test_jobs_compile_aside(void) {
  jt_begin();
  uint8_t desc[4] = {1};
  CHECK(mb_gpu3d_exec_pipeline_start(&jt_ex, 7, desc, sizeof(desc)));
  CHECK(jt_start(10, 34));
  CHECK(jt_n == 2 && jt_jobs[1].count == 1 && jt_jobs[2].count == 34);
  CHECK(mb_gpu3d_exec_live_counts(&jt_ex).pipelines == 35);
  CHECK(jt_all(7, 1, 0) && jt_all(10, 34, 0) && jt_all(9, 1, -1) && jt_all(0, 1, -1));
  CHECK(jt_pass(7) == 0 && jt_pass(43) == 0 && jt_pass(99) == -1);
  CHECK(jt_wakes == 0 && g_created[3] == 0);

  // Its end wakes the host once. Until somebody asks, nothing is taken from the bridge.
  CHECK(jt_work() && jt_wakes == 1 && jt_finishes == 0);
  CHECK(jt_all(7, 1, 1) && jt_finishes == 1 && jt_pass(7) == 1);
  CHECK(jt_all(10, 34, 0) && jt_pass(20) == 0);
  CHECK(jt_work() && jt_wakes == 2);
  CHECK(jt_all(10, 34, 1) && jt_finishes == 2 && jt_pass(43) == 1);
  CHECK(jt_all(7, 1, 1) && jt_all(10, 34, 1) && jt_finishes == 2 && jt_wakes == 2);
  CHECK(mb_gpu3d_exec_live_counts(&jt_ex).pipelines == 35 && g_live[3] == 35);
  CHECK(jt_ex.batches == NULL && jt_says == 0 && jt_drops == 0);
  jt_end();
}

// A pass that cannot be drawn anyway does not wait for its pipeline: the app is told so at once.
static void test_jobs_wait_only_for_the_pipeline(void) {
  jt_begin();
  CHECK(jt_start(1, 1) && jt_start(2, 1));
  CHECK(jt_work() && jt_all(1, 1, 1) && jt_all(2, 1, 0));
  uint8_t data[64] = {0};
  CHECK(mb_gpu3d_exec_buffer_create(&jt_ex, 5, 0, data, 36) && mb_gpu3d_exec_buffer_create(&jt_ex, 6, 3, data, 64));
  CHECK(mb_gpu3d_exec_sampler_create(&jt_ex, 7, 0, 0, 0, 0, 0));
  jt_api.texture_new = mock_tex_new;
  CHECK(mb_gpu3d_exec_texture_create(&jt_ex, 8, 4, 4, MB_GPU3D_FMT_RGBA8_UNORM, 0, data, 64));
  jt_ex.layer_tex_base = 1000;
  jt_ex.layer_depth_tex_base = 2000;
  mb_gpu3d_rt_entry rts[2] = {{.layer_id = 3, .depth_fmt = MB_GPU3D_FMT_DEPTH32_FLOAT},
                              {.layer_id = 4, .depth_fmt = MB_GPU3D_FMT_NONE}};
  enum { PIPES, VB, IB, UB, SAMP, TEX, WAITS };
  const int32_t base = MB_GPU3D_TEX_BASE;
  const struct { int32_t v[7]; } cases[] = {
      {{2, 5, 0, 6, 7, 42, 1}},        // a layer's color
      {{2, 5, 5, 6, 7, base + 8, 1}},  // a texture of its own
      {{2, 5, 0, 6, 7, 2003, 1}},      // a layer's depth
      {{1, 5, 0, 6, 7, 42, 0}},        // its pipeline is done
      {{2, 99, 0, 6, 7, 42, -1}}, {{2, 5, 99, 6, 7, 42, -1}}, {{2, 5, 0, 99, 7, 42, -1}},
      {{2, 5, 0, 6, 99, 42, -1}}, {{2, 5, 0, 6, 7, 43, -1}},  {{2, 5, 0, 6, 7, base + 9, -1}},
      {{2, 5, 0, 6, 7, 2004, -1}}, {{2, 5, 0, 6, 7, 2005, -1}},
      {{2, 5, 0, 6, 7, 1001, -1}},     // the target's own
      {{99, 5, 0, 6, 7, 42, -1}},      // (beside one that waits)
  };
  int tex = 0;
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
    const int32_t *c = cases[i].v, slot = 0, one = 5, other = c[PIPES] == 99 ? 2 : c[PIPES];
    wbuf_t w = {0};
    w_pass_hdr(&w, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 32, 2);
    w_draw_simple(&w, other, 1, &one, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
    w_draw_simple(&w, c[PIPES], 1, &c[VB], c[IB], 0, 3, 0, 1, 1, &slot, &c[UB], 1, &slot, &slot, &c[TEX], &c[SAMP], 0, 0,
                  0, 0, 0);
    jt_ex.rts = rts;
    jt_ex.rt_len = 2;
    int waits = mb_gpu3d_exec_pass_waits(&jt_ex, w.b, (int64_t)w.n, 32, 32, MB_GPU3D_FMT_NONE, 1, 1001, test_lookup_tex,
                                         &tex);
    if (waits != c[WAITS]) fprintf(stderr, "case %zu: %d\n", i, waits);
    CHECK(waits == c[WAITS]);
    if (c[WAITS] > 0) {
      CHECK(mb_gpu3d_exec_pass_waits(&jt_ex, w.b, (int64_t)w.n - 4, 32, 32, MB_GPU3D_FMT_NONE, 1, 1001, test_lookup_tex,
                                     &tex) == -1);
    }
    jt_ex.rts = NULL;
    jt_ex.rt_len = 0;
  }
  jt_end();
}

// Asking every frame about a scene's pipelines reads this executor's tables alone: a table whose every call aborts.
static void jt_never(void) { abort(); }
static void test_jobs_asking_calls_nothing(void) {
  jt_begin();
  CHECK(jt_start(1, 34) && jt_start(101, 34));
  CHECK(jt_work() && jt_all(1, 34, 1));
  mb_gpu3d_host_api none;
  void (*never)(void) = jt_never;
  memcpy(&none, &jt_api, sizeof(none));
  for (size_t at = offsetof(mb_gpu3d_host_api, backend_name); at < sizeof(none); at += sizeof(never)) {
    memcpy((char *)&none + at, &never, sizeof(never));
  }
  jt_ex.api = &none;
  for (int frame = 0; frame < 100; frame++) {
    CHECK(jt_all(1, 34, 1) && jt_all(101, 34, 0) && jt_all(201, 34, -1));
  }
  jt_ex.api = &jt_api;
  jt_end();
}

static void test_jobs_fail_as_one(void) {
  jt_begin();
  jt_fail = 1;
  CHECK(jt_start(1, 3));
  jt_fail = 0;
  CHECK(jt_start(4, 2));
  CHECK(jt_work() && jt_wakes == 1);  // (a failure too)
  CHECK(jt_all(1, 3, -1) && jt_all(4, 2, 0));
  CHECK(jt_says == 1 && strstr(jt_said, "3D pipeline 1: failed: pipeline 0: no such function"));
  CHECK(jt_pass(1) == -1 && g_live[3] == 0);
  for (int32_t id = 1; id <= 3; id++) mb_gpu3d_exec_pipeline_destroy(&jt_ex, id);
  CHECK(jt_work() && jt_all(4, 2, 1));
  jt_end();
}

static void jt_release_two(void) {
  mb_gpu3d_exec_pipeline_destroy(&jt_ex, 1);
  mb_gpu3d_exec_pipeline_destroy(&jt_ex, 2);
}
static void test_jobs_released_meanwhile(void) {
  // before its run, during it, and after it: nobody is woken for what nobody waits for, except by what had ended
  for (int when = 0; when < 3; when++) {
    jt_begin();
    CHECK(jt_start(1, 2));
    if (when == 0) jt_release_two();
    if (when == 1) jt_during = jt_release_two;
    CHECK(jt_work());
    jt_during = NULL;
    if (when == 2) jt_release_two();
    CHECK(jt_all(1, 2, -1) && jt_drops == 1 && jt_finishes == 0 && g_created[3] == 0);
    CHECK(jt_wakes == (when == 2) && jt_ex.batches == NULL && jt_ex.waiting.count == 0);
    jt_end();
  }
  // one of three: the others go on, and what was made for it is given back
  jt_begin();
  CHECK(jt_start(1, 3));
  mb_gpu3d_exec_pipeline_destroy(&jt_ex, 2);
  CHECK(jt_all(2, 1, -1) && jt_drops == 0 && mb_gpu3d_exec_live_counts(&jt_ex).pipelines == 2);
  CHECK(jt_work() && jt_all(1, 1, 1) && jt_all(3, 1, 1) && jt_all(2, 1, -1));
  CHECK(g_created[3] == 3 && g_destroyed[3] == 1);
  jt_end();
}

static void test_jobs_id_used_again(void) {
  jt_begin();
  CHECK(jt_start(5, 1));
  mb_gpu3d_exec_pipeline_destroy(&jt_ex, 5);
  CHECK(jt_start(5, 1));
  CHECK(jt_work() && jt_all(5, 1, 0) && jt_wakes == 0);  // the first one's end says nothing of the second
  CHECK(jt_work() && jt_all(5, 1, 1) && jt_wakes == 1);
  // over a live one, and over one still compiling
  CHECK(jt_start(4, 3) && g_live[3] == 0 && jt_all(4, 3, 0));
  CHECK(jt_start(5, 1) && jt_ex.waiting.count == 3);
  CHECK(jt_work() && jt_all(4, 1, 1) && jt_all(6, 1, 1) && jt_all(5, 1, 0));
  CHECK(jt_work() && jt_all(4, 3, 1) && g_live[3] == 3);
  // made at once over one still compiling: the late result is given back
  CHECK(jt_start(8, 2));
  uint8_t desc[4] = {1};
  CHECK(mb_gpu3d_exec_pipeline_create(&jt_ex, 8, desc, sizeof(desc)) && jt_all(8, 1, 1));
  CHECK(jt_work() && jt_all(8, 2, 1) && g_live[3] == 5);
  // the same for a batch made at once
  int32_t ids[2] = {21, 22};
  wbuf_t w = {0};
  w_i32(&w, 2);
  for (int i = 0; i < 4; i++) w_i32(&w, i & 1 ? 7 : 4);
  jt_now = 1;
  CHECK(jt_start(20, 2) && mb_gpu3d_exec_pipelines_create_batch(&jt_ex, ids, 2, w.b, (int64_t)w.n));
  CHECK(jt_all(20, 1, 0) && jt_all(21, 2, 1) && jt_ex.waiting.count == 1);
  CHECK(jt_work() && jt_all(20, 3, 1) && g_live[3] == 8);
  jt_end();
}

// The device closed while a batch compiles, and another made with the same ids in use again.
static void test_jobs_device_gone(void) {
  for (int how = 0; how < 3; how++) {
    jt_begin();
    CHECK(jt_start(1, 2) && jt_start(3, 2));
    CHECK(jt_work());  // (the first has ended, unasked)
    int wakes = jt_wakes;
    if (how == 0) mb_gpu3d_exec_reset(&jt_ex);
    if (how == 1) mb_gpu3d_exec_clear(&jt_ex);
    if (how != 1) jt_init();  // (how 2: adopted again without a reset of its own)
    CHECK(jt_drops == 2 && jt_all(1, 4, -1) && jt_ex.waiting.count == 0);
    CHECK(jt_ex.ways.spawn == jt_spawn);
    CHECK(jt_start(3, 1));
    CHECK(jt_work() && jt_wakes == wakes);
    CHECK(jt_all(3, 1, 0) && jt_finishes == 0 && g_created[3] == 0);
    CHECK(jt_work() && jt_all(3, 1, 1) && jt_all(4, 1, -1));
    jt_end();
  }
}

static void jt_hold(void) { mb_gpu3d_exec_jobs_hold(&jt_ex); }
static void test_jobs_held(void) {
  jt_begin();
  CHECK(jt_start(1, 2) && jt_start(3, 3) && jt_start(6, 1));
  CHECK(jt_work());        // ended before: its result stands
  jt_during = jt_hold;     // the second is being compiled, the third has not begun
  CHECK(jt_work());
  jt_during = NULL;
  CHECK(jt_drops == 2 && jt_wakes == 1);
  CHECK(jt_all(1, 2, 1) && jt_all(3, 3, 0) && jt_all(6, 1, 0));
  CHECK(jt_start(7, 1) && jt_n == 3 && jt_all(7, 1, 0));  // none is begun meanwhile
  mb_gpu3d_exec_pipeline_destroy(&jt_ex, 4);
  mb_gpu3d_exec_pipeline_destroy(&jt_ex, 6);
  jt_hold();
  CHECK(jt_work() && !jt_work());  // (the third's worker, its job gone)
  CHECK(jt_all(3, 1, 0) && jt_all(5, 1, 0) && jt_wakes == 1);
  mb_gpu3d_exec_jobs_resume(&jt_ex);
  CHECK(jt_n == 5 && jt_all(3, 1, 0) && jt_all(7, 1, 0));
  while (jt_work()) {}
  CHECK(jt_wakes == 3 && jt_all(3, 1, 1) && jt_all(4, 1, -1) && jt_all(5, 1, 1) && jt_all(6, 1, -1) && jt_all(7, 1, 1));
  mb_gpu3d_exec_jobs_resume(&jt_ex);
  CHECK(jt_n == 5 && g_live[3] == 5);
  CHECK(jt_start(30, 1) && jt_n == 6 && jt_work() && jt_all(30, 1, 1));

  // no job to be had when it resumes: the host is woken, and it goes on waiting
  jt_hold();
  CHECK(jt_start(20, 2));
  jt_refuse = -7;
  int wakes = jt_wakes;
  mb_gpu3d_exec_jobs_resume(&jt_ex);
  CHECK(jt_wakes == wakes + 1 && jt_all(20, 2, 0) && jt_wakes == wakes + 2);
  jt_refuse = 0;
  CHECK(jt_all(20, 2, 0) && jt_work() && jt_all(20, 2, 1));
  jt_end();
}

// More batches than the bridge takes jobs at once: they wait their turn, and none is ever compiled here.
static void test_jobs_more_than_there_is_room_for(void) {
  enum { N = 1500, CAP = 1024 };
  for (int way = 0; way < 3; way++) {
    jt_begin();
    jt_cap = CAP;
    if (way == 2) jt_hold();
    for (int32_t i = 0; i < N; i++) CHECK(jt_start(1 + i * 4, 1 + i % 3));
    if (way == 2) {
      CHECK(jt_n == 0);
      mb_gpu3d_exec_jobs_resume(&jt_ex);
    }
    CHECK(jt_n == CAP && jt_asks == CAP + 1 && jt_wakes == 0);  // (asked no more once refused)
    for (int32_t i = 0; i < N; i++) CHECK(jt_all(1 + i * 4, 1 + i % 3, 0));
    CHECK(jt_asks == CAP + 1);
    // one place given back, by an end or by a release: the oldest that waits has it
    if (way == 0) CHECK(jt_work() && jt_n == CAP && jt_all(1, 1, 1));
    if (way != 0) mb_gpu3d_exec_pipeline_destroy(&jt_ex, 1);
    CHECK(jt_n == CAP + 1 && jt_jobs[CAP + 1].count == 1 + CAP % 3);
    // one that waits is released: its turn is the next one's
    for (int32_t p = 0; p < 1 + (CAP + 1) % 3; p++) mb_gpu3d_exec_pipeline_destroy(&jt_ex, 1 + (CAP + 1) * 4 + p);
    CHECK(jt_n == CAP + 1);
    // as frames do: whatever ended is asked about
    int wakes = -1;
    while (wakes != jt_wakes) {
      wakes = jt_wakes;
      for (int k = 0; k < 300; k++) (void)jt_work();
      for (int32_t i = 1; i < N; i++) (void)mb_gpu3d_exec_pipeline_status(&jt_ex, 1 + i * 4);
    }
    for (int32_t i = 1; i < N; i++) CHECK(jt_all(1 + i * 4, 1 + i % 3, i == CAP + 1 ? -1 : 1));
    for (int j = CAP + 2; j <= jt_n; j++) CHECK(jt_jobs[j].count == 1 + j % 3);
    CHECK(jt_n == N - 1 && jt_says == 0);
    jt_end();
  }
}

static void test_jobs_not_to_be_had(void) {
  // No room, and no job of this executor whose end would make some; or no thread. Asked for again once a frame.
  for (int thread = 0; thread < 2; thread++) {
    jt_begin();
    int *refuse = thread ? &jt_refuse_spawn : &jt_refuse;
    *refuse = -7;
    CHECK(jt_start(1, 3) && jt_start(4, 2) && jt_asks == 1 && jt_wakes == 1);
    mb_gpu3d_exec_pipeline_destroy(&jt_ex, 1);
    for (int frame = 2; frame < 50; frame++) {
      CHECK(jt_all(2, 4, 0) && jt_asks == frame && jt_wakes == frame);
    }
    // (one released before it had a job made no room)
    CHECK(jt_start(6, 1) && jt_asks == 49);
    mb_gpu3d_exec_pipeline_destroy(&jt_ex, 6);
    CHECK(jt_asks == 49 && jt_wakes == 49);
    *refuse = 0;
    CHECK(jt_all(2, 4, 0) && jt_asks == 50 && jt_wakes == 49);
    // (the first's end makes room for the second)
    CHECK(jt_work() && !jt_work() && jt_all(2, 2, 1) && jt_work() && jt_all(4, 2, 1));
    CHECK(jt_says == 0 && jt_drops == (thread ? 49 : 0));

    // never any: failed in the end, and said, which leaves the next its own tries
    *refuse = -7;
    CHECK(jt_start(1, 1) && jt_start(2, 1));
    int frames = 1;
    while (jt_all(1, 1, 0)) frames++;
    CHECK(frames == MB_GPU3D_MAX_JOB_TRIES - 1 && jt_says == 1 && jt_all(1, 1, -1) && jt_all(2, 1, 0));
    CHECK(strstr(jt_said, thread ? "3D pipeline 1: failed: no reason given" : "3D pipeline 1: failed: too many"));
    *refuse = 0;
    CHECK(jt_all(2, 1, 0) && jt_work() && jt_all(2, 1, 1));
    jt_end();
  }
  // refused for good: before `start` returns
  jt_begin();
  jt_refuse = -4;
  CHECK(!jt_start(1, 2) && jt_all(1, 2, -1) && jt_says == 1 && jt_ex.batches == NULL);
  // or when its turn comes: the host is told, and the next has the place
  jt_refuse = 0;
  jt_cap = 1;
  CHECK(jt_start(1, 1) && jt_start(2, 2) && jt_start(4, 1) && jt_n == 1);
  jt_refuse_once = -4;
  CHECK(jt_work());
  int wakes = jt_wakes;
  CHECK(jt_all(1, 1, 1) && jt_wakes == wakes + 1 && jt_all(2, 2, -1) && jt_says == 2 && jt_n == 2);
  CHECK(jt_work() && jt_all(4, 1, 1));
  // held: nothing is asked for
  jt_refuse = -7;
  jt_hold();
  int asks = jt_asks;
  CHECK(jt_start(5, 1) && jt_all(5, 1, 0) && jt_asks == asks);
  jt_end();
  // a host with no way to, and a table that ends before the jobs, with rubbish after it
  for (int old = 0; old < 2; old++) {
    jt_begin();
    if (old) {
      memset((char *)&jt_api + MB_GPU3D_HOST_API_MIN_SIZE, 0x5a, sizeof(jt_api) - MB_GPU3D_HOST_API_MIN_SIZE);
      jt_api.struct_size = (uint32_t)MB_GPU3D_HOST_API_MIN_SIZE;
      CHECK(mb_gpu3d_api_valid(&jt_api));
      mb_gpu3d_host_api copy;
      mb_gpu3d_api_copy_without_jobs(&copy, &jt_api);
      CHECK(mb_gpu3d_api_valid(&copy) && !copy.pipeline_job_new && !copy.pipeline_job_drop);
      jt_api.struct_size--;
      CHECK(!mb_gpu3d_api_valid(&jt_api));
      jt_api.struct_size++;
    } else {
      memset(&jt_ex.ways, 0, sizeof(jt_ex.ways));
    }
    uint8_t desc[4] = {1};
    jt_now = 1;
    CHECK(jt_start(1, 3) && mb_gpu3d_exec_pipeline_start(&jt_ex, 4, desc, sizeof(desc)));
    CHECK(jt_all(1, 4, 1) && jt_n == 0 && jt_kept_n == 0 && g_batch_calls == 1);
    jt_end();
  }
  // a table with jobs that ends before the GLES3 batches, with rubbish after it, and one that has those as well
  jt_begin();
  memset((char *)&jt_api + MB_GPU3D_HOST_API_JOBS_SIZE, 0x5a, sizeof(jt_api) - MB_GPU3D_HOST_API_JOBS_SIZE);
  jt_api.struct_size = (uint32_t)MB_GPU3D_HOST_API_JOBS_SIZE;
  CHECK(!mb_gpu3d_api_has_gles3_batch(&jt_api) && jt_start(1, 3) && jt_n == 1 && jt_work() && jt_all(1, 3, 1));
  jt_api.struct_size = sizeof(jt_api);
  CHECK(mb_gpu3d_api_has_gles3_batch(&jt_api) && mb_gpu3d_api_has_jobs(&jt_api) && !mb_gpu3d_api_has_gles3_batch(NULL));
  mb_gpu3d_host_api copy;
  mb_gpu3d_api_copy_without_jobs(&copy, &jt_api);
  CHECK(!mb_gpu3d_api_has_gles3_batch(&copy) && !copy.gles3_batch_begin && !copy.gles3_batch_end);
  for (int gone = 0; gone < 2; gone++) {
    copy = jt_api;
    if (gone) copy.gles3_batch_end = NULL;
    else copy.gles3_batch_begin = NULL;
    CHECK(!mb_gpu3d_api_has_gles3_batch(&copy) && mb_gpu3d_api_has_jobs(&copy));
  }
  jt_end();
  // what is no batch
  jt_begin();
  int32_t id = 1, zero = 0;
  uint8_t desc[4] = {1};
  CHECK(!mb_gpu3d_exec_pipelines_start(&jt_ex, &id, 1, desc, sizeof(desc)));
  CHECK(!mb_gpu3d_exec_pipelines_start(&jt_ex, &id, 2, desc, sizeof(desc)));
  CHECK(!mb_gpu3d_exec_pipelines_start(&jt_ex, NULL, 1, desc, sizeof(desc)));
  CHECK(mb_gpu3d_exec_pipelines_start(&jt_ex, NULL, 0, &zero, 4));
  CHECK(!mb_gpu3d_exec_pipeline_start(&jt_ex, 0, desc, sizeof(desc)));
  CHECK(!mb_gpu3d_exec_pipeline_start(&jt_ex, 1, desc, 0) && !mb_gpu3d_exec_pipeline_start(&jt_ex, 1, NULL, 4));
  CHECK(jt_n == 0 && jt_ex.batches == NULL && jt_all(1, 1, -1));
  // out of memory at each allocation
  int ok = 0;
  for (int at = 1; at < 10 && !ok; at++) {
    g_test_malloc_fail_at = at;
    ok = mb_gpu3d_exec_pipeline_start(&jt_ex, 1, desc, sizeof(desc));
    CHECK(ok || (jt_ex.batches == NULL && jt_ex.waiting.count == 0));
  }
  g_test_malloc_fail_at = 0;
  CHECK(ok);
  jt_end();
}

// Workers on threads of their own against everything the render thread does.
static void test_jobs_threads(void) {
  jt_begin();
  jt_threads = 1;
  jt_cap = 12;
  srand(20261224);
  int seen_ready = 0, seen_failed = 0;
  // (until each thing has happened often enough, however slowly the workers come to run)
  for (int i = 0; i < 6000 || seen_ready < 50 || seen_failed < 50 || jt_drops < 50 || jt_finishes < 50; i++) {
    if (jt_kept_n > JT_MAX - 100) break;
    int32_t id = 1 + rand() % 40;
    switch (rand() % 12) {
      case 0:
      case 1:
      case 2:
        jt_fail = rand() % 5 == 0;
        jt_refuse = rand() % 20 == 0 ? -7 : 0;
        jt_refuse_spawn = rand() % 20 == 0;
        if (__atomic_load_n(&jt_working, __ATOMIC_ACQUIRE) < 24) (void)jt_start(id, 1 + rand() % 6);
        break;
      case 3:
      case 4:
        mb_gpu3d_exec_pipeline_destroy(&jt_ex, id);
        break;
      case 5:
        (void)jt_pass(id);
        break;
      case 6:
        if (rand() % 8 == 0) {
          mb_gpu3d_exec_reset(&jt_ex);
          jt_init();
        }
        break;
      case 7:
        if (rand() % 4 == 0) mb_gpu3d_exec_jobs_hold(&jt_ex);
        break;
      case 8:
        if (__atomic_load_n(&jt_working, __ATOMIC_ACQUIRE) < 24) mb_gpu3d_exec_jobs_resume(&jt_ex);
        break;
      case 9:
        sched_yield();
        break;
      default: {
        int s = mb_gpu3d_exec_pipeline_status(&jt_ex, id);
        seen_ready += s == 1;
        seen_failed += s == -1;
      }
    }
  }
  // At rest: whatever still waits becomes ready or failed, and the last end of a job is followed by a wake.
  jt_refuse = jt_refuse_spawn = 0;
  mb_gpu3d_exec_jobs_resume(&jt_ex);
  while (jt_ex.batches) {
    CHECK(mb_gpu3d_exec_any_run(&jt_ex));
    while (__atomic_load_n(&jt_working, __ATOMIC_ACQUIRE)) sched_yield();
    for (int32_t id = 1; id <= 50; id++) (void)mb_gpu3d_exec_pipeline_status(&jt_ex, id);
  }
  CHECK(seen_ready >= 50 && seen_failed >= 50 && jt_drops >= 50 && jt_finishes >= 50 && jt_wakes >= 50);
  jt_threads = 0;
  jt_kept_at = jt_kept_n;
  jt_end();
}

static int g_do_rt_new_calls;
static int g_do_rt_wrap_calls;
static int g_do_last_color_fmt;
static int g_do_last_depth_fmt;
static int g_do_last_samples;
static int g_do_last_mipmaps;
static int g_do_lookup_calls;
static int32_t g_do_last_pipe_fmt;
static struct { int64_t h; int fmt; int depth_fmt; int samples; } g_do_rt_fmts[16];
static int g_do_rt_fmts_n;
static struct { int64_t h; int fmt; int has_depth; int samples; } g_do_pipe_fmts[16];
static int g_do_pipe_fmts_n;

static void w_full_pipe_do(wbuf_t *pd, int32_t color_fmt, int32_t has_depth, int32_t sample_count) {
  pd->n = 0;
  w_str(pd, "");
  w_str(pd, "");
  w_str(pd, "vertex void v() {}");
  w_str(pd, "v");
  w_str(pd, "f");
  w_i32(pd, 0);
  w_i32(pd, 0);
  w_i32(pd, 0);
  w_i32(pd, 0);
  w_i32(pd, color_fmt);
  w_i32(pd, has_depth);
  w_i32(pd, sample_count);
  for (int i = 0; i < 13; i++) w_i32(pd, 0);
}

static void do_record_rt(int64_t h, int fmt, int depth_fmt, int samples) {
  for (int i = 0; i < g_do_rt_fmts_n; i++) {
    if (g_do_rt_fmts[i].h == h) {
      g_do_rt_fmts[i].fmt = fmt;
      g_do_rt_fmts[i].depth_fmt = depth_fmt;
      g_do_rt_fmts[i].samples = samples;
      return;
    }
  }
  if (g_do_rt_fmts_n < 16) {
    g_do_rt_fmts[g_do_rt_fmts_n].h = h;
    g_do_rt_fmts[g_do_rt_fmts_n].fmt = fmt;
    g_do_rt_fmts[g_do_rt_fmts_n].depth_fmt = depth_fmt;
    g_do_rt_fmts[g_do_rt_fmts_n++].samples = samples;
  }
}

static void do_record_pipe(int64_t h, int fmt, int has_depth, int samples) {
  for (int i = 0; i < g_do_pipe_fmts_n; i++) {
    if (g_do_pipe_fmts[i].h == h) {
      g_do_pipe_fmts[i].fmt = fmt;
      g_do_pipe_fmts[i].has_depth = has_depth;
      g_do_pipe_fmts[i].samples = samples;
      return;
    }
  }
  if (g_do_pipe_fmts_n < 16) {
    g_do_pipe_fmts[g_do_pipe_fmts_n].h = h;
    g_do_pipe_fmts[g_do_pipe_fmts_n].fmt = fmt;
    g_do_pipe_fmts[g_do_pipe_fmts_n].has_depth = has_depth;
    g_do_pipe_fmts[g_do_pipe_fmts_n++].samples = samples;
  }
}

static int64_t mock_rt_new_ex_do(int64_t dev, int w, int h, int color_fmt, int depth_fmt, int samples, int mipmaps,
                                 char **err) {
  (void)dev;
  (void)w;
  (void)h;
  (void)err;
  g_do_rt_new_calls++;
  g_do_last_color_fmt = color_fmt;
  g_do_last_depth_fmt = depth_fmt;
  g_do_last_samples = samples;
  g_do_last_mipmaps = mipmaps;
  int64_t rh = mock_mk(4);
  do_record_rt(rh, color_fmt, depth_fmt, samples);
  return rh;
}

static int64_t mock_rt_wrap_do(int64_t dev, const mb_gpu3d_host_texture *c, int depth_fmt, int samples, char **err) {
  g_do_rt_wrap_calls++;
  int64_t rh = mock_rt_wrap(dev, c, depth_fmt, samples, err);
  do_record_rt(rh, c ? c->fmt : -99, depth_fmt, samples);
  return rh;
}

static int64_t mock_pipe_new_do(int64_t dev, const void *d, int64_t l, char **err) {
  int32_t fmt = -99, has_depth = -1, samples = -1;
  size_t off = 0;
  CHECK(l > 0 && mb_gpu3d_find_pipeline_color_fmt_offset((const uint8_t *)d, (size_t)l, &off));
  CHECK((size_t)l - off == 64u);
  size_t pos = off;
  CHECK(mb_gpu3d_read_i32((const uint8_t *)d, (size_t)l, &pos, &fmt));
  CHECK(mb_gpu3d_read_i32((const uint8_t *)d, (size_t)l, &pos, &has_depth));
  CHECK(mb_gpu3d_read_i32((const uint8_t *)d, (size_t)l, &pos, &samples));
  g_do_last_pipe_fmt = fmt;
  int64_t ph = mock_pipe_new(dev, d, l, err);
  do_record_pipe(ph, fmt, has_depth, samples);
  return ph;
}

static int mock_render_pass_do(int64_t dev, int64_t rt, const void *pass, int64_t len, void *cmd, char **err) {
  int rt_idx = -1;
  for (int i = 0; i < g_do_rt_fmts_n; i++) {
    if (g_do_rt_fmts[i].h == rt) { rt_idx = i; break; }
  }
  if (rt_idx < 0) return -1;
  int rt_fmt = g_do_rt_fmts[rt_idx].fmt;
  int rt_has_depth = g_do_rt_fmts[rt_idx].depth_fmt != MB_GPU3D_FMT_NONE;
  int rt_samples = g_do_rt_fmts[rt_idx].samples;
  const uint8_t *p = (const uint8_t *)pass;
  int64_t pos = 0;
  (void)m_rd32(p, len, &pos);
  for (int i = 0; i < 4; i++) (void)m_rd32(p, len, &pos);
  (void)m_rd32(p, len, &pos);
  (void)m_rd32(p, len, &pos);
  for (int i = 0; i < 4; i++) (void)m_rd32(p, len, &pos);
  int32_t nd = m_rd32(p, len, &pos);
  for (int d = 0; d < nd; d++) {
    int64_t ph = m_rd64(p, len, &pos);
    int pi = -1;
    for (int i = 0; i < g_do_pipe_fmts_n; i++) {
      if (g_do_pipe_fmts[i].h == ph) { pi = i; break; }
    }
    if (pi < 0) return -1;
    int pf = g_do_pipe_fmts[pi].fmt;
    if (rt_fmt == MB_GPU3D_FMT_NONE ? (pf != MB_GPU3D_FMT_DEPTH32_FLOAT) : (pf != rt_fmt)) return -1;
    if (g_do_pipe_fmts[pi].has_depth != rt_has_depth || g_do_pipe_fmts[pi].samples != rt_samples) return -1;
    (void)m_rd64(p, len, &pos);
    (void)m_rd64(p, len, &pos);
    (void)m_rd32(p, len, &pos);
    (void)m_rd32(p, len, &pos);
    (void)m_rd32(p, len, &pos);
    int32_t nu = m_rd32(p, len, &pos);
    for (int u = 0; u < nu; u++) { (void)m_rd32(p, len, &pos); (void)m_rd64(p, len, &pos); }
    int32_t nt = m_rd32(p, len, &pos);
    for (int t = 0; t < nt; t++) {
      (void)m_rd32(p, len, &pos);
      (void)m_rd32(p, len, &pos);
      (void)m_rd64(p, len, &pos);
      (void)m_rd64(p, len, &pos);
    }
    for (int i = 0; i < 5; i++) (void)m_rd32(p, len, &pos);
  }
  return mock_render_pass_depth(dev, rt, pass, len, cmd, err);
}

static int do_lookup_counting(void *ctx, int32_t tid, mb_gpu3d_host_texture *out) {
  (void)ctx;
  (void)tid;
  (void)out;
  g_do_lookup_calls++;
  return 0;
}

static void test_depth_only_target(void) {
  mock_reset_state();
  g_do_rt_new_calls = 0;
  g_do_rt_wrap_calls = 0;
  g_do_last_color_fmt = -99;
  g_do_last_depth_fmt = -99;
  g_do_last_samples = -1;
  g_do_last_mipmaps = -1;
  g_do_lookup_calls = 0;
  g_do_last_pipe_fmt = -99;
  g_do_rt_fmts_n = 0;
  g_do_pipe_fmts_n = 0;

  // RT memory ledger: zero color bytes for depth-only targets.
  CHECK(mb_gpu3d_calc_rt_mem(64, 32, MB_GPU3D_FMT_NONE, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, 0) == 64u * 32u * 4u);
  CHECK(mb_gpu3d_calc_rt_mem(64, 32, MB_GPU3D_FMT_NONE, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 0) == 64u * 32u * 16u);

  mb_gpu3d_host_api api = MOCK_API;
  api.rt_new_ex = mock_rt_new_ex_do;
  api.rt_wrap = mock_rt_wrap_do;
  api.rt_depth_texture = mock_rt_depth_tex;
  api.pipeline_new = mock_pipe_new_do;
  api.render_pass_host = mock_render_pass_do;

  int dummy_dev = 1, dummy_cmd = 1;
  const int32_t layer_tex_base = 12582912;
  mb_gpu3d_exec ex = {0};
  CHECK(mb_gpu3d_exec_init(&ex, &api, MB_GPU3D_HOST_METAL, &dummy_dev, NULL, MB_GPU3D_FMT_BGRA8_UNORM, layer_tex_base));

  // DEPTH32_FLOAT pipeline format must NOT be patched to BGRA8_UNORM.
  wbuf_t pd = {0};
  w_full_pipe_do(&pd, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, 1);
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 1, pd.b, (int64_t)pd.n));
  CHECK(g_do_last_pipe_fmt == MB_GPU3D_FMT_DEPTH32_FLOAT);

  // RGBA8_UNORM pipeline format is patched to BGRA8_UNORM on Metal.
  w_full_pipe_do(&pd, MB_GPU3D_FMT_RGBA8_UNORM, 0, 1);
  CHECK(mb_gpu3d_exec_pipeline_create(&ex, 2, pd.b, (int64_t)pd.n));
  CHECK(g_do_last_pipe_fmt == MB_GPU3D_FMT_BGRA8_UNORM);

  uint8_t data[16] = {1};
  CHECK(mb_gpu3d_exec_buffer_create(&ex, 1, 0, data, sizeof(data)));
  CHECK(mb_gpu3d_exec_sampler_create(&ex, 1, 0, 0, 0, 0, 0));

  // pass_scan_ex depth_only validation.
  wbuf_t wp = {0};
  w_pass_hdr(&wp, 0, 0, 0, 0, 0, 1, 1.0f, 0, 0, 32, 16, 0);
  CHECK(mb_gpu3d_pass_scan_ex(wp.b, (int64_t)wp.n, 32, 16, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, 1, layer_tex_base + 1, NULL,
                              NULL, NULL));
  w_pass_hdr(&wp, 1, 0, 0, 0, 1, 1, 1.0f, 0, 0, 32, 16, 0);
  CHECK(!mb_gpu3d_pass_scan_ex(wp.b, (int64_t)wp.n, 32, 16, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, 1, layer_tex_base + 1, NULL,
                               NULL, NULL));
  w_pass_hdr(&wp, 0, 0, 0, 0, 0, 0, 1.0f, 0, 0, 32, 16, 0);
  CHECK(!mb_gpu3d_pass_scan_ex(wp.b, (int64_t)wp.n, 32, 16, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, 1, layer_tex_base + 1, NULL,
                               NULL, NULL));
  CHECK(!mb_gpu3d_pass_scan_ex(wp.b, (int64_t)wp.n, 32, 16, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1, layer_tex_base + 1, NULL,
                               NULL, NULL));
  CHECK(!mb_gpu3d_pass_scan_ex(wp.b, (int64_t)wp.n, 32, 16, MB_GPU3D_FMT_NONE, 1, 1, layer_tex_base + 1, NULL, NULL,
                               NULL));

  // Create depth-only RT via rt_new_ex (never rt_wrap), reuse on second pass, and reject invalid args.
  int32_t vb1[1] = {1}, ts1[1] = {0}, ss1[1] = {0}, tid1[1] = {MB_LAYER_DEPTH_TEX + 1}, sid1[1] = {1};
  mb_gpu3d_host_texture dt = {sizeof(mb_gpu3d_host_texture), NULL, 32, 16, MB_GPU3D_FMT_NONE, 1};
  w_pass_hdr(&wp, 0, 0, 0, 0, 0, 1, 1.0f, 0, 0, 32, 16, 1);
  w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &dt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp.b, (int64_t)wp.n, do_lookup_counting,
                           NULL, &dummy_cmd));
  CHECK(g_do_rt_new_calls == 1 && g_do_rt_wrap_calls == 0);
  CHECK(g_do_last_color_fmt == MB_GPU3D_FMT_NONE && g_do_last_depth_fmt == MB_GPU3D_FMT_DEPTH32_FLOAT);
  CHECK(g_do_last_samples == 1 && g_do_last_mipmaps == 0);
  CHECK(mb_gpu3d_exec_rt_depth_ready(&ex, 1, 32, 16, MB_GPU3D_FMT_DEPTH32_FLOAT));
  CHECK(mb_gpu3d_exec_rt_mem_bytes(&ex) == 32u * 16u * 4u);

  // Reuse cached depth-only RT without recreating.
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &dt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp.b, (int64_t)wp.n, do_lookup_counting,
                           NULL, &dummy_cmd));
  CHECK(g_do_rt_new_calls == 1);

  // Color pass with color pipeline sampling depth-only target's depth texture succeeds without lookup_tex.
  int color_obj = 7;
  mb_gpu3d_host_texture ct = {sizeof(mb_gpu3d_host_texture), &color_obj, 32, 16, MB_GPU3D_FMT_BGRA8_UNORM, 1};
  w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 16, 1);
  w_draw_simple(&wp, 2, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, ts1, ss1, tid1, sid1, 0, 0, 0, 0, 0);
  CHECK(mb_gpu3d_exec_pass(&ex, 2, &ct, 1, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n, do_lookup_counting, NULL,
                           &dummy_cmd));
  CHECK(g_do_lookup_calls == 0);
  CHECK(g_do_rt_wrap_calls == 1);

  // Self-sampling depth-only target is rejected without invalidating the valid RT.
  w_pass_hdr(&wp, 0, 0, 0, 0, 0, 1, 1.0f, 0, 0, 32, 16, 1);
  w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, ts1, ss1, tid1, sid1, 0, 0, 0, 0, 0);
  CHECK(!mb_gpu3d_exec_pass(&ex, 1, &dt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp.b, (int64_t)wp.n, do_lookup_counting,
                            NULL, &dummy_cmd));
  CHECK(mb_gpu3d_exec_rt_depth_ready(&ex, 1, 32, 16, MB_GPU3D_FMT_DEPTH32_FLOAT));

  // Bidirectional same-layer_id switching: depth-only (1) -> color (1) -> depth-only (1).
  w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 16, 1);
  w_draw_simple(&wp, 2, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &ct, 1, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n, do_lookup_counting, NULL,
                           &dummy_cmd));
  CHECK(!mb_gpu3d_exec_rt_depth_ready(&ex, 1, 32, 16, MB_GPU3D_FMT_DEPTH32_FLOAT));
  CHECK(g_do_rt_wrap_calls == 2);
  w_pass_hdr(&wp, 0, 0, 0, 0, 0, 1, 1.0f, 0, 0, 32, 16, 1);
  w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &dt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp.b, (int64_t)wp.n, do_lookup_counting,
                           NULL, &dummy_cmd));
  CHECK(mb_gpu3d_exec_rt_depth_ready(&ex, 1, 32, 16, MB_GPU3D_FMT_DEPTH32_FLOAT));
  CHECK(g_do_rt_new_calls == 2);
  CHECK(mb_gpu3d_exec_rt_mem_bytes(&ex) == 32u * 16u * 4u);

  // Format mismatch: color pipeline on depth-only target must fail (and invalidates target 1).
  w_pass_hdr(&wp, 0, 0, 0, 0, 0, 1, 1.0f, 0, 0, 32, 16, 1);
  w_draw_simple(&wp, 2, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  CHECK(!mb_gpu3d_exec_pass(&ex, 1, &dt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp.b, (int64_t)wp.n, do_lookup_counting,
                            NULL, &dummy_cmd));
  CHECK(!mb_gpu3d_exec_rt_depth_ready(&ex, 1, 32, 16, MB_GPU3D_FMT_DEPTH32_FLOAT));

  // Sampling destroyed/invalidated depth target must fail.
  w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 16, 1);
  w_draw_simple(&wp, 2, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, ts1, ss1, tid1, sid1, 0, 0, 0, 0, 0);
  CHECK(!mb_gpu3d_exec_pass(&ex, 2, &ct, 0, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n, do_lookup_counting, NULL,
                            &dummy_cmd));

  // Format mismatch: depth-only pipeline on color target must fail (and invalidates target 2).
  w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 16, 1);
  w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  CHECK(!mb_gpu3d_exec_pass(&ex, 2, &ct, 0, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n, do_lookup_counting, NULL,
                            &dummy_cmd));
  CHECK(mb_gpu3d_exec_rt_mem_bytes(&ex) == 0u);

  // Explicit invalidate_layer after recreate also blocks sampling.
  w_pass_hdr(&wp, 0, 0, 0, 0, 0, 1, 1.0f, 0, 0, 32, 16, 1);
  w_draw_simple(&wp, 1, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 0, NULL, NULL, NULL, NULL, 0, 0, 0, 0, 0);
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &dt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, wp.b, (int64_t)wp.n, do_lookup_counting,
                           NULL, &dummy_cmd));
  mb_gpu3d_exec_invalidate_layer(&ex, 1);
  CHECK(!mb_gpu3d_exec_rt_depth_ready(&ex, 1, 32, 16, MB_GPU3D_FMT_DEPTH32_FLOAT));
  CHECK(mb_gpu3d_exec_rt_mem_bytes(&ex) == 0u);
  w_pass_hdr(&wp, 1, 0, 0, 0, 1, 0, 1.0f, 0, 0, 32, 16, 1);
  w_draw_simple(&wp, 2, 1, vb1, 0, 0, 3, 0, 1, 0, NULL, NULL, 1, ts1, ss1, tid1, sid1, 0, 0, 0, 0, 0);
  CHECK(!mb_gpu3d_exec_pass(&ex, 2, &ct, 1, MB_GPU3D_FMT_NONE, 1, wp.b, (int64_t)wp.n, do_lookup_counting, NULL,
                            &dummy_cmd));
  CHECK(mb_gpu3d_exec_rt_mem_bytes(&ex) == 0u);

  mb_gpu3d_exec_reset(&ex);
  printf("gpu3d_exec_test: depth_only_target OK\n");
}

int main(void) {
  test_hashmap_tombstones();
  test_pipeline_rgba8_bgra8_patch();
  test_all_validations_and_lifecycle();
  test_tables_snapshot_save_restore();
  test_exec_clear();
  test_pass_scan_handcrafted();
  test_pass_scan_differential();
  test_snapshot_edges();
  test_snapshot_deferred_restore();
  test_pass_scan_limit_edges();
  test_depth_sample_and_batch_pipelines();
  test_depth_only_target();
  test_pipeline_v05_wgsl_strip();
  test_texture_and_backend_name();
  test_jobs_compile_aside();
  test_jobs_wait_only_for_the_pipeline();
  test_jobs_asking_calls_nothing();
  test_jobs_fail_as_one();
  test_jobs_released_meanwhile();
  test_jobs_id_used_again();
  test_jobs_device_gone();
  test_jobs_held();
  test_jobs_more_than_there_is_room_for();
  test_jobs_not_to_be_had();
  test_jobs_threads();
  double fuzz_secs = 10.0;
  const char *env = getenv("GPU3D_FUZZ_SECS");
  if (env && env[0]) fuzz_secs = atof(env);
  if (fuzz_secs > 0.0) test_fuzz_fixed_seed(fuzz_secs);
  printf("gpu3d_exec_test: OK\n");
  return 0;
}
