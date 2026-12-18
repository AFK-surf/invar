/* Unit, negative-validation, lifecycle-balance, and fixed-seed fuzz tests for
 * `packages/host/native/gpu3d_exec.h`.
 * Build & run with ASan + UBSan:
 *   cc -std=c11 -O2 -Wall -Wextra -Werror -fsanitize=address,undefined
 *      -fno-sanitize-recover=undefined -Ipackages/host/native
 *      packages/host/tests/gpu3d_exec_test.c -lm -o target/gpu3d_exec_test && target/gpu3d_exec_test
 */
#include "gpu3d_exec.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

// ---- Strict mock backend with handle-kind tracking, create/destroy counts, and pass parser ----

#define MOCK_MAXH 4000000
static uint8_t g_hkind[MOCK_MAXH]; // 0 dead, 1 buf, 2 samp, 3 pipe, 4 rt, 5 tex
static int64_t g_next_h = 0;
static int g_live[6];
static int64_t g_created[6];
static int64_t g_destroyed[6];
static int g_pass_calls = 0;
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

  // Swap backing texture on same layer -> old RT evicted
  int64_t rt_del_before = g_destroyed[4];
  tgt.texture = &g_tex_b;
  CHECK(mb_gpu3d_exec_pass(&ex, 1, &tgt, 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 1, w.b, (int64_t)w.n, test_lookup_tex,
                           tgt.texture, &dummy_cmd));
  CHECK(g_destroyed[4] == rt_del_before + 1 && g_live[4] == 1);

  // X12 & X26: invalidate_layer calls rt_destroy and zeros attachment bytes
  mb_gpu3d_exec_invalidate_layer(&ex, 1);
  CHECK(g_live[4] == 0 && ex.rt_len == 0 && mb_gpu3d_exec_rt_mem_bytes(&ex) == 0);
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

int main(void) {
  test_hashmap_tombstones();
  test_pipeline_rgba8_bgra8_patch();
  test_all_validations_and_lifecycle();
  double fuzz_secs = 10.0;
  const char *env = getenv("GPU3D_FUZZ_SECS");
  if (env && env[0]) fuzz_secs = atof(env);
  if (fuzz_secs > 0.0) test_fuzz_fixed_seed(fuzz_secs);
  printf("gpu3d_exec_test: OK\n");
  return 0;
}
