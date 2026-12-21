// Native WARP regression tests for Windows embedder shared-texture layer import.
// Kept in its own header so it can be syntax-checked locally without WGC headers.
#pragma once

#include <d3d11.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "win_import_fixture.h"
#include "win_render.h"

extern "C" {
void mb_test_fail_layer_alloc(int n);
int32_t mb_test_win_layer_read_mip_rgba(int32_t id, int32_t mip, uint8_t *out, int32_t max_len);
int mb_render_init_offscreen(double w, double h, double scale);

// Test hooks compiled into win_render.cpp under MB_NO_MOONBIT_H:
void mb_test_import_reset_acquire_count(void);
int mb_test_import_acquire_count(void);
void mb_test_import_fail_release(int n);
void mb_test_import_fail_device_removed(int n);
void mb_test_import_fail_view_alloc(int n);
void mb_test_import_reset_cand_live(void);
int mb_test_import_cand_live(void);
int mb_test_import_active_count(void);
void mb_test_import_set_next_req(int32_t next_req);
int mb_test_import_desc_valid(const D3D11_TEXTURE2D_DESC *d, uint32_t max_dim);
}

namespace win_layer_import_test {

struct Ev {
  int32_t kind;
  int32_t req;
  int32_t status;
};

static Ev g_evs[32];
static int g_ev_n = 0;
static Ev g_alt_evs[32];
static int g_alt_ev_n = 0;

static mb_outside_fn g_cur_listener = NULL;
static mb_outside_fn get_cur_listener(void) { return g_cur_listener; }

// Optional callback hooks for re-entrancy tests inside tell().
static int32_t g_cb_on_req_reimport_frame = 0;
static int32_t g_cb_on_req_reimport_layer = 0;
static int32_t g_cb_on_req_reimport_w = 0;
static int32_t g_cb_on_req_reimport_h = 0;
static int32_t g_cb_reimport_req_out = 0;
static int32_t g_cb_destroy_layer_on_first = 0;
static int32_t g_cb_destroy_done = 0;
static int g_cb_clear_listener_on_first = 0;
static mb_outside_fn g_cb_replace_listener_on_first = NULL;

// Recovery hook state (installed via mb_render_set_gpu_reset_cb).
static int g_reset_cb_count = 0;
static int32_t g_reset_destroy_layer = 0;
static int g_reset_clear_listener = 0;

static void record_ev_alt(int32_t kind, int32_t req, int32_t status) {
  if (g_alt_ev_n < (int)(sizeof(g_alt_evs) / sizeof(g_alt_evs[0]))) {
    g_alt_evs[g_alt_ev_n++] = {kind, req, status};
  }
}

static void record_ev(int32_t kind, int32_t req, int32_t status) {
  if (g_ev_n < (int)(sizeof(g_evs) / sizeof(g_evs[0]))) {
    g_evs[g_ev_n++] = {kind, req, status};
  }
  if (g_cb_clear_listener_on_first) {
    g_cb_clear_listener_on_first = 0;
    g_cur_listener = NULL;
  }
  if (g_cb_replace_listener_on_first) {
    mb_outside_fn next = g_cb_replace_listener_on_first;
    g_cb_replace_listener_on_first = NULL;
    g_cur_listener = next;
  }
  if (g_cb_on_req_reimport_frame > 0) {
    int32_t f = g_cb_on_req_reimport_frame;
    g_cb_on_req_reimport_frame = 0;
    g_cb_reimport_req_out = mb_render_layer_import(
        (uint32_t)f, g_cb_on_req_reimport_layer, g_cb_on_req_reimport_w, g_cb_on_req_reimport_h, 0);
  }
  if (g_cb_destroy_layer_on_first > 0 && !g_cb_destroy_done) {
    g_cb_destroy_done = 1;
    mb_host_layer_destroy(g_cb_destroy_layer_on_first);
  }
}

static void on_gpu_reset_hook(void) {
  g_reset_cb_count++;
  if (g_reset_clear_listener) {
    g_reset_clear_listener = 0;
    g_cur_listener = NULL;
  }
  if (g_reset_destroy_layer > 0) {
    int32_t lid = g_reset_destroy_layer;
    g_reset_destroy_layer = 0;
    mb_host_layer_destroy(lid);
  }
}

static void reset_evs(void) {
  g_ev_n = 0;
  g_alt_ev_n = 0;
  g_cur_listener = record_ev;
  g_cb_on_req_reimport_frame = 0;
  g_cb_on_req_reimport_layer = 0;
  g_cb_on_req_reimport_w = 0;
  g_cb_on_req_reimport_h = 0;
  g_cb_reimport_req_out = 0;
  g_cb_destroy_layer_on_first = 0;
  g_cb_destroy_done = 0;
  g_cb_clear_listener_on_first = 0;
  g_cb_replace_listener_on_first = NULL;
  g_reset_cb_count = 0;
  g_reset_destroy_layer = 0;
  g_reset_clear_listener = 0;
}

static int check_cond(int cond, const char *label, int line) {
  if (!cond) {
    fprintf(stderr, "FAIL win_layer_import_test.h:%d: %s\n", line, label);
    return 0;
  }
  return 1;
}

#define LI_CHECK(c) do { if (!check_cond((c), #c, __LINE__)) { ok = 0; goto done; } } while (0)

static int run_desc_table_tests(void) {
  int ok = 1;
  D3D11_TEXTURE2D_DESC base = {};
  base.Width = 64;
  base.Height = 64;
  base.MipLevels = 1;
  base.ArraySize = 1;
  base.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  base.SampleDesc.Count = 1;
  base.SampleDesc.Quality = 0;
  base.Usage = D3D11_USAGE_DEFAULT;
  base.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  base.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

  LI_CHECK(mb_test_import_desc_valid(&base, 16384) == 1);

  {
    D3D11_TEXTURE2D_DESC d = base;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    LI_CHECK(mb_test_import_desc_valid(&d, 16384) == 0);
  }
  {
    D3D11_TEXTURE2D_DESC d = base;
    d.MipLevels = 2;
    LI_CHECK(mb_test_import_desc_valid(&d, 16384) == 0);
  }
  {
    D3D11_TEXTURE2D_DESC d = base;
    d.MipLevels = 0;
    LI_CHECK(mb_test_import_desc_valid(&d, 16384) == 0);
  }
  {
    D3D11_TEXTURE2D_DESC d = base;
    d.SampleDesc.Count = 4;
    LI_CHECK(mb_test_import_desc_valid(&d, 16384) == 0);
  }
  {
    D3D11_TEXTURE2D_DESC d = base;
    d.ArraySize = 2;
    LI_CHECK(mb_test_import_desc_valid(&d, 16384) == 0);
  }
  {
    D3D11_TEXTURE2D_DESC d = base;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE;
    LI_CHECK(mb_test_import_desc_valid(&d, 16384) == 0);
  }
  {
    D3D11_TEXTURE2D_DESC d = base;
    d.Width = 0;
    LI_CHECK(mb_test_import_desc_valid(&d, 16384) == 0);
  }
  {
    D3D11_TEXTURE2D_DESC d = base;
    d.Height = 16385;
    LI_CHECK(mb_test_import_desc_valid(&d, 16384) == 0);
  }
done:
  return ok;
}

static int run(void) {
  int ok = 1;
  MbWinImportProducer *prod = NULL;
  MbWinImportTex *tex4 = NULL;
  MbWinImportTex *tex4_b = NULL;
  MbWinImportTex *tex4_mip = NULL;
  MbWinImportTex *tex8 = NULL;
  MbWinImportTex *tex_bad_fmt = NULL;
  MbWinImportTex *tex_cap[9] = {};

  constexpr int32_t kLayerA = 4100001;
  constexpr int32_t kLayerB = 4100002;
  constexpr int32_t kLayerF16 = 4100003;

  mb_test_import_reset_cand_live();

  // 0. Pure descriptor validation table.
  LI_CHECK(run_desc_table_tests() == 1);

  prod = mb_win_import_producer_create(mb_render_device());
  LI_CHECK(prod != NULL);

  tex4 = mb_win_import_tex_create(prod, 4, 4);
  tex4_b = mb_win_import_tex_create(prod, 4, 4);
  tex4_mip = mb_win_import_tex_create(prod, 4, 4);
  tex8 = mb_win_import_tex_create(prod, 8, 4);
  LI_CHECK(tex4 != NULL && tex4_b != NULL && tex4_mip != NULL && tex8 != NULL);

  // Real non-conforming shared texture (RGBA8 with keyed mutex): must be creatable and openable
  // on Invar's device, then rejected by offer() at descriptor validation without device reset.
  tex_bad_fmt = mb_win_import_tex_create_custom(prod, 4, 4, (uint32_t)DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 1);
  LI_CHECK(tex_bad_fmt != NULL);
  LI_CHECK(mb_win_import_can_open_shared(mb_render_device(), mb_win_import_tex_handle(tex_bad_fmt)) == 1);
  {
    uint64_t gen_before = mb_render_device_gen();
    LI_CHECK(mb_render_import_offer(50, mb_win_import_tex_handle(tex_bad_fmt)) == 0);
    LI_CHECK(mb_render_device_gen() == gen_before);
    LI_CHECK(mb_test_import_active_count() == 0);
  }

  // 1. Seed layer A with known RGBA bytes for cleanup-order regressions.
  uint8_t seed4[4 * 4 * 4];
  for (int i = 0; i < 16; i++) {
    seed4[i * 4 + 0] = (uint8_t)(10 + i * 7);
    seed4[i * 4 + 1] = (uint8_t)(20 + i * 5);
    seed4[i * 4 + 2] = (uint8_t)(30 + i * 3);
    seed4[i * 4 + 3] = 255;
  }
  LI_CHECK(mb_host_layer_upload_rgba(kLayerA, 4, 4, seed4, (int32_t)sizeof(seed4)) == 1);

  // Prepare distinct premultiplied RGBA pixels on tex4.
  uint8_t src4[4 * 4 * 4];
  for (int i = 0; i < 16; i++) {
    uint8_t a = (i % 4 == 0) ? 128 : ((i % 4 == 1) ? 0 : 255);
    src4[i * 4 + 0] = (a == 0) ? 0 : (uint8_t)((200 * (int)a) / 255);
    src4[i * 4 + 1] = (a == 0) ? 0 : (uint8_t)((80 * (int)a) / 255);
    src4[i * 4 + 2] = (a == 0) ? 0 : (uint8_t)((40 * (int)a) / 255);
    src4[i * 4 + 3] = a;
  }
  LI_CHECK(mb_win_import_tex_write_rgba(prod, tex4, src4, (int)sizeof(src4)) == 1);
  LI_CHECK(mb_render_import_offer(100, mb_win_import_tex_handle(tex4)) == 1);
  LI_CHECK(mb_test_import_active_count() == 1);
  // Duplicate frame ID must be rejected while the table still has free slots.
  LI_CHECK(mb_render_import_offer(100, mb_win_import_tex_handle(tex4_b)) == 0);
  LI_CHECK(mb_test_import_active_count() == 1);

  // 2a. Cleanup-order regression (a): candidate allocation fails -> mutex NEVER acquired,
  // live layer byte-identical, zero candidate leaks.
  {
    mb_test_import_reset_acquire_count();
    mb_test_fail_layer_alloc(1);
    int32_t r_fail = mb_render_layer_import(100, kLayerA, 4, 4, 0);
    mb_test_fail_layer_alloc(0);
    LI_CHECK(r_fail == 0);
    LI_CHECK(mb_test_import_acquire_count() == 0);
    LI_CHECK(mb_test_import_cand_live() == 0);
    LI_CHECK(mb_render_imports_untold() == 0);
    uint8_t got[4 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerA, got, (int32_t)sizeof(got)) == (int32_t)sizeof(got));
    LI_CHECK(memcmp(got, seed4, sizeof(seed4)) == 0);
  }

  // 2a-partial. Texture + RTV created, SRV creation fails -> mutex NEVER acquired,
  // partial candidate objects released (cand_live == 0), live layer byte-identical.
  {
    mb_test_import_reset_acquire_count();
    mb_test_import_fail_view_alloc(1);
    int32_t r_pfail = mb_render_layer_import(100, kLayerA, 4, 4, 0);
    mb_test_import_fail_view_alloc(0);
    LI_CHECK(r_pfail == 0);
    LI_CHECK(mb_test_import_acquire_count() == 0);
    LI_CHECK(mb_test_import_cand_live() == 0);
    LI_CHECK(mb_render_imports_untold() == 0);
    uint8_t got[4 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerA, got, (int32_t)sizeof(got)) == (int32_t)sizeof(got));
    LI_CHECK(memcmp(got, seed4, sizeof(seed4)) == 0);
  }

  // 2b. Cleanup-order regression (b): copy issued, simulated ReleaseSync failure -> live layer byte-identical,
  // registration invalidated, candidate objects released (cand_live == 0).
  {
    LI_CHECK(mb_win_import_tex_fill_rgba(prod, tex4_b, 240, 16, 16, 255) == 1);
    LI_CHECK(mb_render_import_offer(101, mb_win_import_tex_handle(tex4_b)) == 1);
    mb_test_import_reset_acquire_count();
    mb_test_import_fail_release(1);
    int32_t r_rel = mb_render_layer_import(101, kLayerA, 4, 4, 0);
    mb_test_import_fail_release(0);
    LI_CHECK(r_rel == 0);
    LI_CHECK(mb_test_import_acquire_count() == 1);
    LI_CHECK(mb_test_import_cand_live() == 0);
    LI_CHECK(mb_render_imports_untold() == 0);
    uint8_t got[4 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerA, got, (int32_t)sizeof(got)) == (int32_t)sizeof(got));
    LI_CHECK(memcmp(got, seed4, sizeof(seed4)) == 0);
    // Frame 101 must be invalidated: retrying must return 0 without acquiring the mutex.
    mb_test_import_reset_acquire_count();
    LI_CHECK(mb_render_layer_import(101, kLayerA, 4, 4, 0) == 0);
    LI_CHECK(mb_test_import_acquire_count() == 0);
  }

  // 3. Pixel parity including premultiplied alpha + settlement queue + NULL listener retention.
  {
    int32_t req1 = mb_render_layer_import(100, kLayerA, 4, 4, 0);
    LI_CHECK(req1 > 0);
    LI_CHECK(mb_test_import_cand_live() == 0);
    LI_CHECK(mb_render_imports_untold() == 1);
    LI_CHECK(mb_render_imports_ask_in_ms() == 0.0);
    uint8_t got[4 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerA, got, (int32_t)sizeof(got)) == (int32_t)sizeof(got));
    LI_CHECK(memcmp(got, src4, sizeof(src4)) == 0);

    // NULL getter and NULL returned listener must both retain queued item.
    mb_render_imports_tell(NULL);
    LI_CHECK(mb_render_imports_untold() == 1);
    g_cur_listener = NULL;
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(mb_render_imports_untold() == 1);

    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].kind == MB_OUTSIDE_LAYER_IMPORT &&
             g_evs[0].req == req1 && g_evs[0].status == 1);
    LI_CHECK(mb_render_imports_untold() == 0);
    LI_CHECK(mb_render_imports_ask_in_ms() < 0.0);
  }

  // 4. Same-size second import + resize import.
  {
    LI_CHECK(mb_win_import_tex_fill_rgba(prod, tex4_b, 20, 210, 40, 255) == 1);
    LI_CHECK(mb_render_import_offer(102, mb_win_import_tex_handle(tex4_b)) == 1);
    int32_t req2 = mb_render_layer_import(102, kLayerA, 4, 4, 0);
    LI_CHECK(req2 > 0);
    uint8_t got[4 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerA, got, (int32_t)sizeof(got)) == (int32_t)sizeof(got));
    LI_CHECK(got[0] == 20 && got[1] == 210 && got[2] == 40 && got[3] == 255);

    LI_CHECK(mb_win_import_tex_fill_rgba(prod, tex8, 12, 34, 220, 255) == 1);
    LI_CHECK(mb_render_import_offer(103, mb_win_import_tex_handle(tex8)) == 1);
    int32_t req3 = mb_render_layer_import(103, kLayerA, 8, 4, 0);
    LI_CHECK(req3 > req2);
    uint8_t got8[8 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerA, got8, (int32_t)sizeof(got8)) == (int32_t)sizeof(got8));
    LI_CHECK(got8[0] == 12 && got8[1] == 34 && got8[2] == 220 && got8[3] == 255);

    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 2 && g_evs[0].req == req2 && g_evs[0].status == 1 &&
             g_evs[1].req == req3 && g_evs[1].status == 1);
  }

  // 5. Same-size mip toggle using a dedicated immutable texture (mips=0 -> mips=1 -> read mip 1 -> mips=0 -> mip 1 == 0).
  {
    LI_CHECK(mb_win_import_tex_fill_rgba(prod, tex4_mip, 60, 120, 180, 255) == 1);
    LI_CHECK(mb_render_import_offer(104, mb_win_import_tex_handle(tex4_mip)) == 1);
    int32_t req_nomip = mb_render_layer_import(104, kLayerB, 4, 4, 0);
    LI_CHECK(req_nomip > 0);
    int32_t req_mip = mb_render_layer_import(104, kLayerB, 4, 4, 1);
    LI_CHECK(req_mip > req_nomip);
    uint8_t mip1[2 * 2 * 4] = {};
    LI_CHECK(mb_test_win_layer_read_mip_rgba(kLayerB, 1, mip1, (int32_t)sizeof(mip1)) == (int32_t)sizeof(mip1));
    LI_CHECK(abs((int)mip1[0] - 60) <= 1 && abs((int)mip1[1] - 120) <= 1 &&
             abs((int)mip1[2] - 180) <= 1 && mip1[3] == 255);
    int32_t req_back = mb_render_layer_import(104, kLayerB, 4, 4, 0);
    LI_CHECK(req_back > req_mip);
    LI_CHECK(mb_test_win_layer_read_mip_rgba(kLayerB, 1, mip1, (int32_t)sizeof(mip1)) == 0);
    mb_render_import_revoke(104);
    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 3);
  }

  // 6. Mutex contention (WAIT_TIMEOUT) -> returns 0, live layer unchanged, cand_live == 0; after unlock -> succeeds.
  {
    uint8_t before[4 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerB, before, (int32_t)sizeof(before)) == (int32_t)sizeof(before));
    LI_CHECK(mb_win_import_tex_lock(tex4) == 1);
    LI_CHECK(mb_render_layer_import(100, kLayerB, 4, 4, 0) == 0);
    LI_CHECK(mb_test_import_cand_live() == 0);
    uint8_t after[4 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerB, after, (int32_t)sizeof(after)) == (int32_t)sizeof(after));
    LI_CHECK(memcmp(before, after, sizeof(before)) == 0);
    LI_CHECK(mb_win_import_tex_unlock(prod, tex4) == 1);
    int32_t req_ok = mb_render_layer_import(100, kLayerB, 4, 4, 0);
    LI_CHECK(req_ok > 0);
    LI_CHECK(mb_test_import_cand_live() == 0);
    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == req_ok && g_evs[0].status == 1);
  }

  // 7. Rejections: dimension mismatch, unregistered frame, revoked frame, float16 target (byte-identical), out-of-range IDs.
  {
    uint8_t snap[4 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerB, snap, (int32_t)sizeof(snap)) == (int32_t)sizeof(snap));
    // Dimension mismatch
    LI_CHECK(mb_render_layer_import(100, kLayerB, 8, 4, 0) == 0);
    LI_CHECK(mb_render_layer_import(100, kLayerB, 4, 8, 0) == 0);
    // Unregistered frame
    LI_CHECK(mb_render_layer_import(999, kLayerB, 4, 4, 0) == 0);
    // Out-of-range frame/layer/dims
    LI_CHECK(mb_render_layer_import(0, kLayerB, 4, 4, 0) == 0);
    LI_CHECK(mb_render_layer_import(0x80000000u, kLayerB, 4, 4, 0) == 0);
    LI_CHECK(mb_render_layer_import(100, 0, 4, 4, 0) == 0);
    LI_CHECK(mb_render_layer_import(100, -1, 4, 4, 0) == 0);
    LI_CHECK(mb_render_layer_import(100, (0xffffff - MB_LAYER_TEX) + 1, 4, 4, 0) == 0);
    LI_CHECK(mb_render_layer_import(100, kLayerB, 0, 4, 0) == 0);
    LI_CHECK(mb_render_layer_import(100, kLayerB, 4, -2, 0) == 0);
    // Live layer untouched
    uint8_t snap2[4 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerB, snap2, (int32_t)sizeof(snap2)) == (int32_t)sizeof(snap2));
    LI_CHECK(memcmp(snap, snap2, sizeof(snap)) == 0);

    // Revoke (idempotent)
    mb_render_import_revoke(103);
    mb_render_import_revoke(103);
    LI_CHECK(mb_render_layer_import(103, kLayerA, 8, 4, 0) == 0);

    // Float16 target rejected and left byte-identical
    LI_CHECK(mb_host_shader_create(39, "", "", "float4 invar_frag(float2 uv) { return float4(1,0,0,1); }") == 1);
    LI_CHECK(mb_host_shader_run(39, kLayerF16, 4, 4, NULL, 0, NULL, 0, 1) == 1);
    mb_host_shader_destroy(39);
    uint8_t f16_before[4 * 4 * 4] = {};
    uint8_t f16_after[4 * 4 * 4] = {};
    LI_CHECK(mb_host_layer_read_rgba(kLayerF16, f16_before, (int32_t)sizeof(f16_before)) == (int32_t)sizeof(f16_before));
    LI_CHECK(mb_render_layer_import(100, kLayerF16, 4, 4, 0) == 0);
    LI_CHECK(mb_host_layer_read_rgba(kLayerF16, f16_after, (int32_t)sizeof(f16_after)) == (int32_t)sizeof(f16_after));
    LI_CHECK(memcmp(f16_before, f16_after, sizeof(f16_before)) == 0);
    mb_host_layer_destroy(kLayerF16);
  }

  // 8. Registration capacity (8 max, 9th rejected) & untold queue capacity (8 max, 9th rejected).
  {
    mb_render_import_revoke(100);
    mb_render_import_revoke(102);
    LI_CHECK(mb_test_import_active_count() == 0);
    for (int i = 0; i < 9; i++) {
      tex_cap[i] = mb_win_import_tex_create(prod, 4, 4);
      LI_CHECK(tex_cap[i] != NULL);
      LI_CHECK(mb_win_import_tex_fill_rgba(prod, tex_cap[i], (uint8_t)(i * 20), 50, 100, 255) == 1);
    }
    for (int i = 0; i < 8; i++) {
      LI_CHECK(mb_render_import_offer((uint32_t)(200 + i), mb_win_import_tex_handle(tex_cap[i])) == 1);
    }
    // 9th frame rejected
    LI_CHECK(mb_render_import_offer(208, mb_win_import_tex_handle(tex_cap[8])) == 0);

    int32_t qreqs[8] = {};
    for (int i = 0; i < 8; i++) {
      qreqs[i] = mb_render_layer_import((uint32_t)(200 + i), kLayerA, 4, 4, 0);
      LI_CHECK(qreqs[i] > 0);
      if (i > 0) LI_CHECK(qreqs[i] > qreqs[i - 1]);
    }
    // 9th untold result rejected
    LI_CHECK(mb_render_layer_import(200, kLayerA, 4, 4, 0) == 0);
    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 8);
    for (int i = 0; i < 8; i++) {
      LI_CHECK(g_evs[i].req == qreqs[i] && g_evs[i].status == 1);
    }
    for (int i = 1; i < 8; i++) mb_render_import_revoke((uint32_t)(200 + i));
  }

  // 9a. tell() limit boundary: re-import inside callback is deferred to next tell().
  {
    int32_t reqA = mb_render_layer_import(200, kLayerA, 4, 4, 0);
    LI_CHECK(reqA > 0);
    reset_evs();
    g_cb_on_req_reimport_frame = 200;
    g_cb_on_req_reimport_layer = kLayerB;
    g_cb_on_req_reimport_w = 4;
    g_cb_on_req_reimport_h = 4;
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == reqA && g_evs[0].status == 1);
    LI_CHECK(g_cb_reimport_req_out > reqA);
    LI_CHECK(mb_render_imports_untold() == 1);

    int32_t reqC = g_cb_reimport_req_out;
    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == reqC && g_evs[0].status == 1);
    LI_CHECK(mb_render_imports_untold() == 0);
  }

  // 9b. Listener cleared inside A's callback -> B stays queued until a listener is re-installed.
  {
    int32_t reqA = mb_render_layer_import(200, kLayerA, 4, 4, 0);
    int32_t reqB = mb_render_layer_import(200, kLayerB, 4, 4, 0);
    LI_CHECK(reqA > 0 && reqB > reqA);
    reset_evs();
    g_cb_clear_listener_on_first = 1;
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == reqA && g_evs[0].status == 1);
    LI_CHECK(mb_render_imports_untold() == 1);
    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == reqB && g_evs[0].status == 1);
    LI_CHECK(mb_render_imports_untold() == 0);
  }

  // 9c. Listener replaced inside A's callback -> B is delivered to the new listener in the same pass.
  {
    int32_t reqA = mb_render_layer_import(200, kLayerA, 4, 4, 0);
    int32_t reqB = mb_render_layer_import(200, kLayerB, 4, 4, 0);
    LI_CHECK(reqA > 0 && reqB > reqA);
    reset_evs();
    g_cb_replace_listener_on_first = record_ev_alt;
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == reqA && g_evs[0].status == 1);
    LI_CHECK(g_alt_ev_n == 1 && g_alt_evs[0].req == reqB && g_alt_evs[0].status == 1);
    LI_CHECK(mb_render_imports_untold() == 0);
  }

  // 10. Layer destroy inside tell() mutes queued result for that destroyed layer,
  // and destroying the current callback's own layer does not drop subsequent queued items.
  {
    int32_t reqA = mb_render_layer_import(200, kLayerA, 4, 4, 0);
    int32_t reqB = mb_render_layer_import(200, kLayerB, 4, 4, 0);
    LI_CHECK(reqA > 0 && reqB > reqA);
    reset_evs();
    g_cb_destroy_layer_on_first = kLayerB;
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == reqA && g_evs[0].status == 1);
    LI_CHECK(mb_render_imports_untold() == 0);

    int32_t reqC = mb_render_layer_import(200, kLayerA, 4, 4, 0);
    int32_t reqD = mb_render_layer_import(200, kLayerB, 4, 4, 0);
    LI_CHECK(reqC > 0 && reqD > reqC);
    reset_evs();
    g_cb_destroy_layer_on_first = kLayerA;
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 2 && g_evs[0].req == reqC && g_evs[0].status == 1 &&
             g_evs[1].req == reqD && g_evs[1].status == 1);
    LI_CHECK(mb_render_imports_untold() == 0);
  }

  // 11. Simulated device removal before commit -> returns 0, cand_live == 0, triggers loss,
  // registrations cleared immediately (active_count == 0 before any offer), previously queued item reports 0.
  {
    int32_t req_pre = mb_render_layer_import(200, kLayerA, 4, 4, 0);
    LI_CHECK(req_pre > 0);
    uint64_t gen_before = mb_render_device_gen();
    mb_test_import_fail_device_removed(1);
    int32_t req_lost = mb_render_layer_import(200, kLayerB, 4, 4, 0);
    mb_test_import_fail_device_removed(0);
    LI_CHECK(req_lost == 0);
    LI_CHECK(mb_test_import_cand_live() == 0);
    LI_CHECK(mb_render_device_gen() != gen_before);
    LI_CHECK(mb_test_import_active_count() == 0);
    LI_CHECK(mb_render_layer_import(200, kLayerA, 4, 4, 0) == 0);
    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == req_pre && g_evs[0].status == 0);
  }

  // 12. Offscreen device switch clears registrations immediately (active_count == 0) and downgrades untold results to 0.
  {
    LI_CHECK(mb_render_import_offer(300, mb_win_import_tex_handle(tex_cap[0])) == 1);
    LI_CHECK(mb_test_import_active_count() == 1);
    int32_t req_sw = mb_render_layer_import(300, kLayerA, 4, 4, 0);
    LI_CHECK(req_sw > 0);
    LI_CHECK(mb_render_init_offscreen(160.0, 120.0, 2.0) == 1);
    LI_CHECK(mb_test_import_active_count() == 0);
    LI_CHECK(mb_render_layer_import(300, kLayerA, 4, 4, 0) == 0);
    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == req_sw && g_evs[0].status == 0);
  }

  // 13a. Simulated device removal detected during tell(): downgrades head to 0 before recovery.
  {
    LI_CHECK(mb_render_import_offer(301, mb_win_import_tex_handle(tex_cap[0])) == 1);
    int32_t req_tl = mb_render_layer_import(301, kLayerA, 4, 4, 0);
    LI_CHECK(req_tl > 0);
    mb_test_import_fail_device_removed(1);
    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    mb_test_import_fail_device_removed(0);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == req_tl && g_evs[0].status == 0);
    LI_CHECK(mb_test_import_active_count() == 0);
  }

  // 13b. Recovery hook destroys head item's layer during tell() -> head is muted (no 28), next item delivered as 0.
  {
    LI_CHECK(mb_render_import_offer(302, mb_win_import_tex_handle(tex_cap[0])) == 1);
    int32_t req_h = mb_render_layer_import(302, kLayerA, 4, 4, 0);
    int32_t req_n = mb_render_layer_import(302, kLayerB, 4, 4, 0);
    LI_CHECK(req_h > 0 && req_n > req_h);
    reset_evs();
    g_reset_destroy_layer = kLayerA;
    mb_render_set_gpu_reset_cb(on_gpu_reset_hook);
    mb_test_import_fail_device_removed(1);
    mb_render_imports_tell(get_cur_listener);
    mb_test_import_fail_device_removed(0);
    mb_render_set_gpu_reset_cb(NULL);
    LI_CHECK(g_reset_cb_count == 1);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == req_n && g_evs[0].status == 0);
    LI_CHECK(mb_render_imports_untold() == 0);
  }

  // 13c. Recovery hook clears listener AND destroys head -> no 28 emitted, next item remains queued until listener restored.
  {
    LI_CHECK(mb_render_import_offer(303, mb_win_import_tex_handle(tex_cap[0])) == 1);
    int32_t req_h = mb_render_layer_import(303, kLayerA, 4, 4, 0);
    int32_t req_n = mb_render_layer_import(303, kLayerB, 4, 4, 0);
    LI_CHECK(req_h > 0 && req_n > req_h);
    reset_evs();
    g_reset_clear_listener = 1;
    g_reset_destroy_layer = kLayerA;
    mb_render_set_gpu_reset_cb(on_gpu_reset_hook);
    mb_test_import_fail_device_removed(1);
    mb_render_imports_tell(get_cur_listener);
    mb_test_import_fail_device_removed(0);
    mb_render_set_gpu_reset_cb(NULL);
    LI_CHECK(g_reset_cb_count == 1);
    LI_CHECK(g_ev_n == 0);
    LI_CHECK(mb_render_imports_untold() == 1);
    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == req_n && g_evs[0].status == 0);
    LI_CHECK(mb_render_imports_untold() == 0);
  }

  // 14. Request ID crosses INT32_MAX - 1 -> INT32_MAX threshold and rejects without wrapping.
  {
    LI_CHECK(mb_render_import_offer(304, mb_win_import_tex_handle(tex_cap[0])) == 1);
    mb_test_import_set_next_req(INT32_MAX - 1);
    int32_t req_last = mb_render_layer_import(304, kLayerA, 4, 4, 0);
    LI_CHECK(req_last == INT32_MAX - 1);
    LI_CHECK(mb_render_layer_import(304, kLayerA, 4, 4, 0) == 0);
    reset_evs();
    mb_render_imports_tell(get_cur_listener);
    LI_CHECK(g_ev_n == 1 && g_evs[0].req == INT32_MAX - 1 && g_evs[0].status == 1);
    mb_test_import_set_next_req(10000);
    mb_render_import_revoke(304);
  }

done:
  mb_render_set_gpu_reset_cb(NULL);
  mb_test_fail_layer_alloc(0);
  mb_test_import_fail_view_alloc(0);
  mb_test_import_fail_release(0);
  mb_test_import_fail_device_removed(0);
  mb_host_layer_destroy(kLayerA);
  mb_host_layer_destroy(kLayerB);
  mb_host_layer_destroy(kLayerF16);
  for (int i = 0; i < 9; i++) mb_win_import_tex_destroy(tex_cap[i]);
  mb_win_import_tex_destroy(tex_bad_fmt);
  mb_win_import_tex_destroy(tex8);
  mb_win_import_tex_destroy(tex4_mip);
  mb_win_import_tex_destroy(tex4_b);
  mb_win_import_tex_destroy(tex4);
  mb_win_import_producer_destroy(prod);
  printf("  [%s] Windows layer import (WARP)\n", ok ? "PASS" : "FAIL");
  return ok;
}

#undef LI_CHECK

}  // namespace win_layer_import_test
