// Direct3D 11 3D pass integration test & benchmark for `win_render.cpp` + `gpu3d_exec.h` +
// `packages/gpu` (`pion_gpu_host_api_v1`).
//
// Usage:
//   win_gpu3d_test           - run full correctness & lifecycle test suite (offscreen WARP or HW)
//   win_gpu3d_test --bench   - run 125k instanced hair strand benchmark (1280x720, 4x MSAA + depth)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu3d_exec.h"
#include "pion_gpu_host.h"
#include "win_render.h"

static volatile LONG g_wakes = 0;
static HANDLE g_woken = NULL;  // a semaphore: one count a wake

// Test stubs for external host symbols referenced by `win_render.cpp` when linked standalone.
static ID3D11ShaderResourceView *g_test_img_bgrx_srv = NULL;
static int32_t g_test_img_bgrx_id = 9001;

extern "C" {
size_t invar_test_array_length(const void *p) {
  (void)p;
  return 0;
}
const wchar_t *mb_win_env(const wchar_t *name) {
  static wchar_t buf[8][MAX_PATH * 2];
  static int slot = 0;
  wchar_t *dst = buf[(slot++) & 7];
  DWORD n = GetEnvironmentVariableW(name, dst, MAX_PATH * 2);
  if (n == 0 || n >= MAX_PATH * 2) return NULL;
  return dst;
}
const wchar_t *mb_win_app_id(void) { return L""; }
const wchar_t *mb_win_data_said(void) { return L""; }
int mb_win_data_dir_only(void) { return 0; }
uint64_t mb_image_generation(void) { return 0; }
uint64_t mb_image_free_generation(void) { return 0; }
int32_t mb_atlas_gen_now(void) { return 0; }
void mb_atlas_lost(void) {}
void mb_image_device_lost(void) {
  if (g_test_img_bgrx_srv) {
    g_test_img_bgrx_srv->Release();
    g_test_img_bgrx_srv = NULL;
  }
}
void mb_image_device_restored(void) {}
void mb_stream_device_lost(void) {}
void mb_stream_device_restored(void) {}
void mb_views_device_lost(void) {}
void mb_views_device_restored(void) {}
void *mb_image_srv(int id) {
  if (id == g_test_img_bgrx_id) return (void *)g_test_img_bgrx_srv;
  return NULL;
}
void *mb_stream_srv(int id) {
  (void)id;
  return NULL;
}
uint64_t mb_stream_frame_seq(int id) {
  (void)id;
  return 0;
}
int32_t mb_stream_is_backdrop_only(int32_t id) {
  (void)id;
  return 0;
}
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_flush_ahead(void) {}
int mb_views_count(void) { return 0; }
int mb_views_stream_of(int vid) {
  (void)vid;
  return 0;
}
void mb_views_draw_under(uint8_t *out, int w, int h, double scale) {
  (void)out;
  (void)w;
  (void)h;
  (void)scale;
}
double mb_app_scale(void) { return 1.0; }
void mb_host_request_frame(void) {}
void mb_host_wake_after(double ms) { (void)ms; }
void mb_host_wake_now(void) {
  InterlockedIncrement(&g_wakes);
  if (g_woken) ReleaseSemaphore(g_woken, 1, NULL);
}
void mb_host_wake_window_after(int wid, double ms) {
  (void)wid;
  (void)ms;
}

// Host renderer exports implemented in `win_render.cpp`.
int mb_render_init_offscreen(double w, double h, double scale);
void *mb_render_device(void);
int invar_win_offscreen_read_rgba(uint8_t *out, int max_bytes);
void mb_host_layer_destroy(int32_t id);
int32_t mb_host_layer_read_rgba(int32_t id, uint8_t *out, int32_t max_len);
int32_t mb_host_layer_upload_rgba(int32_t id, int32_t pw, int32_t ph, const uint8_t *rgba, int32_t len);
int32_t mb_host_layer_render(int32_t id, int32_t pw, int32_t ph, double scale, const float *inst, int32_t count);

int32_t mb_host_gpu3d_set_api(const void *api_ptr);
int32_t mb_host_gpu3d_caps(void);
int32_t mb_host_gpu3d_backend_name(char *buf, int32_t cap);
int32_t mb_host_gpu3d_buffer_create(int32_t id, int32_t usage, const uint8_t *data, int64_t len);
int32_t mb_host_gpu3d_buffer_update(int32_t id, int64_t offset, const uint8_t *data, int64_t len);
void mb_host_gpu3d_buffer_destroy(int32_t id);
int32_t mb_host_gpu3d_texture_create(int32_t id, int32_t w, int32_t h, int32_t fmt, int32_t mipmaps,
                                     const uint8_t *data, int64_t len);
void mb_host_gpu3d_texture_destroy(int32_t id);
int32_t mb_host_gpu3d_sampler_create(int32_t id, int32_t wrap_s, int32_t wrap_t, int32_t mag_f, int32_t min_f,
                                     int32_t cmp_f);
void mb_host_gpu3d_sampler_destroy(int32_t id);
int32_t mb_host_gpu3d_pipeline_create(int32_t id, const uint8_t *desc, int64_t len);
int32_t mb_host_gpu3d_pipelines_create(const int32_t *ids, int32_t count, const uint8_t *descs_frame,
                                       int64_t frame_len);
int32_t mb_host_gpu3d_pipeline_start(int32_t id, const uint8_t *desc, int64_t len);
int32_t mb_host_gpu3d_pipelines_start(const int32_t *ids, int32_t count, const uint8_t *descs_frame,
                                      int64_t frame_len);
int32_t mb_host_gpu3d_pipeline_status(int32_t id);
int32_t mb_host_gpu3d_last_error(void);
void mb_host_gpu3d_pipeline_destroy(int32_t id);
int32_t mb_host_gpu3d_pass_run(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t target_flags,
                               const uint8_t *pass_bytes, int64_t pass_len);
void mb_host_gpu3d_reset(void);
uint64_t mb_host_gpu3d_rt_mem_bytes(void);
void mb_host_gpu3d_live_counts(int32_t *out5);
void mb_host_gpu3d_set_timing(int32_t on);
void mb_host_gpu3d_last_timing(double *out2);

void mb_test_win_gpu3d_fail_next_pass_device_lost(void);
int32_t mb_test_win_gpu3d_queries_created(void);
int32_t mb_test_win_gpu3d_adapter_info(char *buf, int32_t cap, int32_t *is_sw_out);
int32_t mb_test_win_layer_read_mip_rgba(int32_t id, int32_t mip, uint8_t *out, int32_t max_len);
}

static int g_checks = 0, g_failed = 0;

#define CHECK(cond)                                                               \
  do {                                                                            \
    g_checks++;                                                                   \
    if (!(cond)) {                                                                \
      g_failed++;                                                                 \
      fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond);    \
    }                                                                             \
  } while (0)

#define CHECK_EQ(a, b)                                                                            \
  do {                                                                                            \
    long long _a = (long long)(a), _b = (long long)(b);                                           \
    g_checks++;                                                                                   \
    if (_a != _b) {                                                                               \
      g_failed++;                                                                                 \
      fprintf(stderr, "%s:%d: CHECK_EQ failed: %s (%lld) != %s (%lld)\n", __FILE__, __LINE__, #a, \
              _a, #b, _b);                                                                        \
    }                                                                                             \
  } while (0)

// ---- Minimal descriptor & pass encoders matching `ui::gpu3d` wire format ----

struct WBuf {
  uint8_t *p;
  size_t n, cap;
};

static void wb_put(WBuf *b, const void *src, size_t len) {
  if (b->n + len > b->cap) {
    size_t nc = b->cap ? b->cap * 2 : 256;
    while (nc < b->n + len) nc *= 2;
    b->p = (uint8_t *)realloc(b->p, nc);
    b->cap = nc;
  }
  if (len) memcpy(b->p + b->n, src, len);
  b->n += len;
}
static void w32(WBuf *b, int32_t v) { wb_put(b, &v, 4); }
static void wf32(WBuf *b, float v) { wb_put(b, &v, 4); }
static void wstr(WBuf *b, const char *s) {
  size_t l = strlen(s);
  w32(b, (int32_t)l);
  wb_put(b, s, l);
}

// Encodes a `PipelineDesc` with v0.2 stream tail + v0.4 HLSL tail.
static WBuf encode_pipe_solid(const char *hlsl, const char *vs, const char *fs, int color_fmt, int has_depth,
                              int samples, int instanced) {
  WBuf b = {NULL, 0, 0};
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  // 1 uniform block: b0 "U"
  w32(&b, 1);
  w32(&b, 0);
  wstr(&b, "U");
  // 0 textures
  w32(&b, 0);
  if (!instanced) {
    // 1 stream: pos (float2)
    w32(&b, 8);
    w32(&b, 1);
    w32(&b, 0);
    w32(&b, PION_GPU_VF_FLOAT32X2);
    w32(&b, 0);
  } else {
    // 2 streams: stream 0 = pos (float2, stride 8), stream 1 = inst_xy_z_pad (float4) + col (float4), stride 32
    w32(&b, 8);
    w32(&b, 3);
    w32(&b, 0);
    w32(&b, PION_GPU_VF_FLOAT32X2);
    w32(&b, 0);
    w32(&b, 1);
    w32(&b, PION_GPU_VF_FLOAT32X4);
    w32(&b, 0);
    w32(&b, 2);
    w32(&b, PION_GPU_VF_FLOAT32X4);
    w32(&b, 16);
  }
  w32(&b, color_fmt);
  w32(&b, has_depth);
  w32(&b, samples);
  w32(&b, PION_GPU_TOPO_TRIANGLES);
  w32(&b, PION_GPU_CULL_NONE);
  w32(&b, PION_GPU_FRONT_CCW);
  w32(&b, has_depth ? 1 : 0);
  w32(&b, has_depth ? 1 : 0);
  w32(&b, has_depth ? PION_GPU_CMP_LESS : PION_GPU_CMP_ALWAYS);
  w32(&b, 0);  // blend disabled
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  // v0.2 tail
  w32(&b, 0);
  wf32(&b, 0.0f);
  wf32(&b, 0.0f);
  if (!instanced) {
    w32(&b, 1);
    w32(&b, 8);
    w32(&b, 0);
    w32(&b, 0);
  } else {
    w32(&b, 2);
    w32(&b, 8);
    w32(&b, 0);  // vertex
    w32(&b, 32);
    w32(&b, 1);  // instance
    w32(&b, 0);
    w32(&b, 1);
    w32(&b, 1);
  }
  // v0.4 HLSL tail
  wstr(&b, hlsl);
  wstr(&b, vs);
  wstr(&b, fs);
  return b;
}

static WBuf encode_pipe_tex(const char *hlsl, int color_fmt) {
  WBuf b = {NULL, 0, 0};
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  wstr(&b, "");
  w32(&b, 0);  // 0 uniform blocks
  w32(&b, 1);  // 1 texture binding: t0, s0
  w32(&b, 0);
  w32(&b, 0);
  wstr(&b, "u_tex");
  // stride 16: pos(float2 @0), uv(float2 @8)
  w32(&b, 16);
  w32(&b, 2);
  w32(&b, 0);
  w32(&b, PION_GPU_VF_FLOAT32X2);
  w32(&b, 0);
  w32(&b, 1);
  w32(&b, PION_GPU_VF_FLOAT32X2);
  w32(&b, 8);
  w32(&b, color_fmt);
  w32(&b, 0);
  w32(&b, 1);
  w32(&b, PION_GPU_TOPO_TRIANGLES);
  w32(&b, PION_GPU_CULL_NONE);
  w32(&b, PION_GPU_FRONT_CCW);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, PION_GPU_CMP_ALWAYS);
  w32(&b, 0);
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  w32(&b, PION_GPU_BLEND_ONE);
  w32(&b, PION_GPU_BLEND_ZERO);
  w32(&b, PION_GPU_OP_ADD);
  // v0.2 tail
  w32(&b, 0);
  wf32(&b, 0.0f);
  wf32(&b, 0.0f);
  w32(&b, 1);
  w32(&b, 16);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 0);
  // v0.4 HLSL tail
  wstr(&b, hlsl);
  wstr(&b, "vs_main");
  wstr(&b, "ps_main");
  return b;
}

// Encodes an upper-layer pass blob (matches `mb_gpu3d_exec_pass` input format).
static WBuf encode_pass_1draw(int w, int h, int has_cc, const float cc[4], int has_cd, float cd, int32_t pipe_id,
                              int n_vb, const int32_t *vbs, int32_t count, int32_t inst_count, int32_t ub_id,
                              int32_t tex_tid, int32_t samp_id) {
  WBuf b = {NULL, 0, 0};
  w32(&b, has_cc);
  for (int i = 0; i < 4; i++) wf32(&b, cc ? cc[i] : 0.0f);
  w32(&b, has_cd);
  wf32(&b, cd);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, w);
  w32(&b, h);
  if (pipe_id <= 0) {
    w32(&b, 0);
    return b;
  }
  w32(&b, 1);
  w32(&b, pipe_id);
  w32(&b, n_vb);
  for (int i = 0; i < n_vb; i++) w32(&b, vbs[i]);
  w32(&b, 0);  // ib_id
  w32(&b, 0);  // ib_u32
  w32(&b, count);
  w32(&b, 0);  // first
  w32(&b, inst_count);
  if (ub_id > 0) {
    w32(&b, 1);
    w32(&b, 0);
    w32(&b, ub_id);
  } else {
    w32(&b, 0);
  }
  if (tex_tid > 0 && samp_id > 0) {
    w32(&b, 1);
    w32(&b, 0);
    w32(&b, 0);
    w32(&b, tex_tid);
    w32(&b, samp_id);
  } else {
    w32(&b, 0);
  }
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 0);
  w32(&b, 0);
  return b;
}

static const char *HLSL_SOLID =
    "cbuffer U : register(b0) { float4 u_col; };\n"
    "float4 vs_main(float2 pos : ATTR0) : SV_Position { return float4(pos, 0.5, 1.0); }\n"
    "float4 ps_main() : SV_Target { return u_col; }\n";

static const char *HLSL_INSTANCED =
    "cbuffer U : register(b0) { float4 u_tint; };\n"
    "struct VIn { float2 pos : ATTR0; float4 off_z : ATTR1; float4 col : ATTR2; };\n"
    "struct VOut { float4 pos : SV_Position; float4 col : TEXCOORD0; };\n"
    "VOut vs_main(VIn v) {\n"
    "  VOut o;\n"
    "  o.pos = float4(v.pos * v.off_z.w + v.off_z.xy, v.off_z.z, 1.0);\n"
    "  o.col = v.col * u_tint;\n"
    "  return o;\n"
    "}\n"
    "float4 ps_main(VOut v) : SV_Target { return v.col; }\n";

static const char *HLSL_TEX =
    "Texture2D u_tex : register(t0);\n"
    "SamplerState u_s : register(s0);\n"
    "struct VIn { float2 pos : ATTR0; float2 uv : ATTR1; };\n"
    "struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "VOut vs_main(VIn v) { VOut o; o.pos = float4(v.pos, 0.5, 1.0); o.uv = v.uv; return o; }\n"
    "float4 ps_main(VOut v) : SV_Target { return u_tex.Sample(u_s, v.uv); }\n";

static const float FULL_QUAD[12] = {
    -1.0f, -1.0f, 1.0f, -1.0f, 1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f,
};

static const float FULL_QUAD_UV[24] = {
    -1.0f, -1.0f, 0.0f, 1.0f, 1.0f, -1.0f, 1.0f, 1.0f, 1.0f,  1.0f, 1.0f, 0.0f,
    -1.0f, -1.0f, 0.0f, 1.0f, 1.0f, 1.0f,  1.0f, 0.0f, -1.0f, 1.0f, 0.0f, 0.0f,
};

// Build a single 2D textured-quad instance (kind 4 = image/layer, 64 floats) covering [0,0,128,128].
static void make_layer_quad_inst(float out[64], int32_t layer_id) {
  memset(out, 0, 64 * sizeof(float));
  out[0] = 0.0f;
  out[1] = 0.0f;
  out[2] = 128.0f;
  out[3] = 128.0f;
  out[5] = 4.0f;  // kind = image/layer
  out[8] = 1.0f;
  out[9] = 1.0f;
  out[10] = 1.0f;
  out[11] = 1.0f;
  out[12] = 0.0f;
  out[13] = 0.0f;
  out[14] = 1.0f;
  out[15] = 1.0f;
  out[16] = 0.0f;
  out[17] = 0.0f;
  out[18] = 1e9f;
  out[19] = 1e9f;
  out[20] = (float)(MB_LAYER_TEX + layer_id);
}

// Spy wrapper over `render_pass_host` so M5 (`allocated_new`) is pinned deterministically even
// on WARP (where freshly allocated textures are already zero-filled).
static const pion_gpu_host_api *g_real_gpu_api = NULL;
static pion_gpu_host_api g_spy_gpu_api;
static int32_t g_spy_last_has_cc = -1;

static int spy_render_pass_host(int64_t dev, int64_t rt, const void *pass_bytes, int64_t pass_len, void *host_cmd,
                                char **err_out) {
  if (pass_bytes && pass_len >= 4) {
    int32_t has_cc = 0;
    memcpy(&has_cc, pass_bytes, 4);
    g_spy_last_has_cc = has_cc;
  } else {
    g_spy_last_has_cc = -1;
  }
  return g_real_gpu_api->render_pass_host(dev, rt, pass_bytes, pass_len, host_cmd, err_out);
}

// ---- Pipelines compiled off the render thread ----

static HANDLE g_job_gate = NULL;  // closed: the jobs wait in `run`, compiling nothing yet
static volatile LONG g_jobs_begun = 0, g_jobs_over = 0, g_jobs_on_caller = 0;
static DWORD g_render_thread = 0;

static int spy_pipeline_job_run(int64_t job) {
  if (GetCurrentThreadId() == g_render_thread) InterlockedIncrement(&g_jobs_on_caller);
  InterlockedIncrement(&g_jobs_begun);
  if (g_job_gate) (void)WaitForSingleObject(g_job_gate, 20000);
  int rc = g_real_gpu_api->pipeline_job_run(job);
  InterlockedIncrement(&g_jobs_over);
  return rc;
}

static int wait_count(volatile LONG *n, LONG want) {
  for (int i = 0; i < 20000 && InterlockedCompareExchange(n, 0, 0) < want; i++) Sleep(1);
  return InterlockedCompareExchange(n, 0, 0) >= want;
}

// As an app does: the pipeline asked about once a wake, never in a loop.
static int32_t status_after_wake(int32_t id) {
  int32_t st = 0;
  while (!(st = mb_host_gpu3d_pipeline_status(id)) && WaitForSingleObject(g_woken, 20000) == WAIT_OBJECT_0) {
  }
  return st;
}

static void jobs_begin(int gated) {
  while (WaitForSingleObject(g_woken, 0) == WAIT_OBJECT_0) {
  }
  g_wakes = g_jobs_begun = g_jobs_over = 0;
  if (gated) ResetEvent(g_job_gate);
  else SetEvent(g_job_gate);
}

static WBuf encode_batch(const WBuf *descs, int n) {
  WBuf b = {NULL, 0, 0};
  w32(&b, n);
  for (int i = 0; i < n; i++) {
    w32(&b, (int32_t)descs[i].n);
    wb_put(&b, descs[i].p, descs[i].n);
  }
  return b;
}

// Buffers 80 (a full quad) and 81 (a colour), pipeline 80 that draws them, made by the calling thread.
static void background_scene(const float col[4]) {
  CHECK_EQ(mb_host_gpu3d_buffer_create(80, PION_GPU_BUF_VERTEX, (const uint8_t *)FULL_QUAD, sizeof FULL_QUAD), 1);
  CHECK_EQ(mb_host_gpu3d_buffer_create(81, PION_GPU_BUF_UNIFORM, (const uint8_t *)col, 16), 1);
  WBuf p = encode_pipe_solid(HLSL_SOLID, "vs_main", "ps_main", MB_GPU3D_FMT_RGBA8_UNORM, 0, 1, 0);
  CHECK_EQ(mb_host_gpu3d_pipeline_create(80, p.p, (int64_t)p.n), 1);
  free(p.p);
}

static int draw_solid_of(int32_t layer, int32_t pipe, int32_t buf, int32_t tid) {
  const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  int32_t vb[1] = {buf};
  WBuf b = encode_pass_1draw(16, 16, 1, black, 0, 1.0f, pipe, 1, vb, 6, 1, 81, tid, tid ? 80 : 0);
  int ok = mb_host_gpu3d_pass_run(layer, 16, 16, 0, b.p, (int64_t)b.n);
  free(b.p);
  return ok;
}

static int draw_solid(int32_t layer, int32_t pipe) { return draw_solid_of(layer, pipe, 80, 0); }

// 0xRRGGBB of the middle of a 16x16 layer, -1 if there is no such layer.
static int layer_mid(int32_t layer) {
  uint8_t px[16 * 16 * 4];
  if (mb_host_layer_read_rgba(layer, px, (int32_t)sizeof px) != (int32_t)sizeof px) return -1;
  const uint8_t *c = &px[(8 * 16 + 8) * 4];
  return c[0] << 16 | c[1] << 8 | c[2];
}

static int32_t live_count(int which) {
  int32_t lc[5] = {0};
  mb_host_gpu3d_live_counts(lc);
  return lc[which];
}

static void test_background_pipelines(void) {
  const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f}, green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
  g_render_thread = GetCurrentThreadId();
  g_woken = CreateSemaphoreW(NULL, 0, 1 << 20, NULL);
  g_job_gate = CreateEventW(NULL, TRUE, TRUE, NULL);
  CHECK(g_woken && g_job_gate);
  background_scene(red);
  WBuf good = encode_pipe_solid(HLSL_SOLID, "vs_main", "ps_main", MB_GPU3D_FMT_RGBA8_UNORM, 0, 1, 0);
  WBuf bad = encode_pipe_solid("float4 vs_main(float2 pos : ATTR0) : SV_Position { return nothing; }\n", "vs_main",
                               "ps_main", MB_GPU3D_FMT_RGBA8_UNORM, 0, 1, 0);

  // While one compiles: `start` has returned, others draw, and what needs it is refused and touches nothing.
  {
    jobs_begin(1);
    CHECK_EQ(draw_solid(80, 80), 1);
    int32_t rts = live_count(3);
    CHECK_EQ(mb_host_gpu3d_pipeline_start(82, good.p, (int64_t)good.n), 1);
    CHECK(wait_count(&g_jobs_begun, 1));
    CHECK_EQ(mb_host_gpu3d_pipeline_status(82), 0);
    double ran[2], runs[2];
    mb_host_gpu3d_last_timing(ran);
    CHECK_EQ(draw_solid(82, 82), 0);  // a new target
    CHECK_EQ(mb_host_gpu3d_last_error(), MB_GPU3D_ERR_WAITS);  // (that is all there is against it)
    CHECK_EQ(layer_mid(82), -1);
    CHECK_EQ(draw_solid(80, 82), 0);  // one that has a picture
    CHECK_EQ(layer_mid(80), 0xFF0000);
    CHECK_EQ(mb_host_gpu3d_last_error(), MB_GPU3D_ERR_WAITS);
    // What else is against it is said while it compiles: a buffer or a layer that is not there, its own target.
    CHECK_EQ(mb_host_gpu3d_sampler_create(80, 0, 0, 0, 0, 0), 1);
    const struct { int32_t layer, buf, tid, err; } odd[] = {
        {82, 80, MB_LAYER_TEX + 80, MB_GPU3D_ERR_WAITS}, {82, 99, 0, MB_GPU3D_ERR_INVALID},
        {82, 80, MB_LAYER_TEX + 99, MB_GPU3D_ERR_INVALID}, {80, 80, MB_LAYER_TEX + 80, MB_GPU3D_ERR_INVALID},
        {0, 80, 0, MB_GPU3D_ERR_INVALID}};
    for (const auto &o : odd) {
      CHECK_EQ(draw_solid_of(o.layer, 82, o.buf, o.tid), 0);
      CHECK_EQ(mb_host_gpu3d_last_error(), o.err);
    }
    CHECK_EQ(live_count(3), rts);
    mb_host_gpu3d_last_timing(runs);
    CHECK(runs[0] == ran[0]);  // refused before a target was made for it: no pass was timed since
    CHECK_EQ(draw_solid(81, 80), 1);
    CHECK_EQ(mb_host_gpu3d_last_error(), MB_GPU3D_ERR_NONE);
    CHECK_EQ(layer_mid(81), 0xFF0000);
    CHECK_EQ(g_wakes, 0);
    SetEvent(g_job_gate);
    CHECK_EQ(status_after_wake(82), 1);
    CHECK_EQ(g_wakes, 1);
    CHECK_EQ(draw_solid(82, 82), 1);
    CHECK_EQ(layer_mid(82), 0xFF0000);
  }

  // One that cannot be compiled brings a frame too.
  {
    jobs_begin(0);
    CHECK_EQ(mb_host_gpu3d_pipeline_start(83, bad.p, (int64_t)bad.n), 1);
    CHECK_EQ(status_after_wake(83), -1);
    CHECK_EQ(g_wakes, 1);
    CHECK_EQ(draw_solid(83, 83), 0);
    CHECK_EQ(mb_host_gpu3d_last_error(), MB_GPU3D_ERR_INVALID);
  }

  // A batch: one job and one wake, all of it ready together or none.
  {
    int32_t ids[3] = {84, 85, 86};
    WBuf descs[3] = {good, good, good};
    WBuf all = encode_batch(descs, 3);
    jobs_begin(0);
    CHECK_EQ(mb_host_gpu3d_pipelines_start(ids, 3, all.p, (int64_t)all.n), 1);
    for (int i = 0; i < 3; i++) CHECK_EQ(status_after_wake(ids[i]), 1);
    CHECK_EQ(g_wakes, 1);
    CHECK_EQ(g_jobs_begun, 1);
    CHECK_EQ(draw_solid(86, 86), 1);
    free(all.p);
    int32_t before = live_count(2);
    int32_t ids2[3] = {87, 88, 89};
    descs[1] = bad;
    all = encode_batch(descs, 3);
    CHECK_EQ(mb_host_gpu3d_pipelines_start(ids2, 3, all.p, (int64_t)all.n), 1);
    for (int i = 0; i < 3; i++) CHECK_EQ(status_after_wake(ids2[i]), -1);
    CHECK_EQ(live_count(2), before);
    free(all.p);
  }

  // Released meanwhile: the job ends by itself, its result nobody's.
  {
    jobs_begin(1);
    int32_t before = live_count(2);
    CHECK_EQ(mb_host_gpu3d_pipeline_start(90, good.p, (int64_t)good.n), 1);
    CHECK(wait_count(&g_jobs_begun, 1));
    mb_host_gpu3d_pipeline_destroy(90);
    CHECK_EQ(mb_host_gpu3d_pipeline_status(90), -1);
    SetEvent(g_job_gate);
    CHECK(wait_count(&g_jobs_over, 1));
    CHECK_EQ(mb_host_gpu3d_pipeline_status(90), -1);
    CHECK_EQ(live_count(2), before);
  }

  // The device lost meanwhile: what was compiled for it goes nowhere, and lets go of it. The same id compiled again for
  // the new one is its own.
  {
    jobs_begin(1);
    ID3D11Device *old = (ID3D11Device *)mb_render_device();
    old->AddRef();
    CHECK_EQ(mb_host_gpu3d_pipeline_start(91, good.p, (int64_t)good.n), 1);
    CHECK(wait_count(&g_jobs_begun, 1));
    mb_test_win_gpu3d_fail_next_pass_device_lost();
    CHECK_EQ(draw_solid(80, 80), 0);
    CHECK_EQ(mb_host_gpu3d_last_error(), MB_GPU3D_ERR_LOST);
    CHECK((ID3D11Device *)mb_render_device() != old);
    CHECK_EQ(mb_host_gpu3d_pipeline_status(91), -1);
    background_scene(green);
    CHECK_EQ(mb_host_gpu3d_pipeline_start(91, good.p, (int64_t)good.n), 1);
    CHECK_EQ(mb_host_gpu3d_pipeline_status(91), 0);
    CHECK_EQ(live_count(2), 2);  // (one being compiled counts)
    CHECK(wait_count(&g_jobs_begun, 2));
    CHECK_EQ(g_jobs_over, 0);  // beside the first, still at it (or it gave up waiting for the gate)
    SetEvent(g_job_gate);
    CHECK_EQ(status_after_wake(91), 1);
    CHECK(wait_count(&g_jobs_over, 2));
    CHECK_EQ(g_wakes, 1);
    CHECK_EQ(live_count(2), 2);
    CHECK_EQ(draw_solid(91, 91), 1);
    CHECK_EQ(layer_mid(91), 0x00FF00);
    ULONG refs = 0;
    for (int i = 0; i < 20000; i++) {
      old->AddRef();
      if ((refs = old->Release()) == 1) break;
      Sleep(1);
    }
    CHECK_EQ(refs, 1);
    old->Release();
  }

  // The 3D side let go of meanwhile.
  {
    jobs_begin(1);
    CHECK_EQ(mb_host_gpu3d_pipeline_start(92, good.p, (int64_t)good.n), 1);
    CHECK(wait_count(&g_jobs_begun, 1));
    mb_host_gpu3d_reset();
    CHECK_EQ(mb_host_gpu3d_pipeline_status(92), -1);
    SetEvent(g_job_gate);
    CHECK(wait_count(&g_jobs_over, 1));
    CHECK_EQ(live_count(2), 0);
  }
  CHECK_EQ(g_jobs_on_caller, 0);
  free(good.p);
  free(bad.p);
}

static double ms_since(LARGE_INTEGER t0) {
  LARGE_INTEGER t1, f;
  QueryPerformanceCounter(&t1);
  QueryPerformanceFrequency(&f);
  return (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)f.QuadPart;
}

static int cmp_double(const void *a, const void *b);
static double pct_sorted(const double *a, int n, double p);

// What a pipeline's first draw costs beside its second, each with the picture read back. Said, not checked: on WARP it
// is the CPU's making of the shaders, no measure of a GPU's driver.
static void say_first_draws(void) {
  enum { N = 16 };
  const float half[4] = {0.5f, 0.5f, 0.5f, 1.0f};
  background_scene(half);
  (void)draw_solid(80, 80);
  (void)layer_mid(80);
  double t[4][N];
  jobs_begin(0);
  for (int i = 0; i < N; i++) {
    char hlsl[1024];
    snprintf(hlsl, sizeof hlsl,
             "cbuffer U : register(b0) { float4 u_col; };\n"
             "float4 vs_main(float2 pos : ATTR0) : SV_Position { return float4(pos, 0.5, 1.0); }\n"
             "float4 ps_main(float4 p : SV_Position) : SV_Target {\n"
             "  float3 c = u_col.rgb;\n"
             "  for (int i = 0; i < 24; i++) c = frac(c * %d.25 + sin(p.xyx * 0.01 + i) * u_col.a);\n"
             "  return float4(c, 1.0);\n"
             "}\n",
             i + 1);
    WBuf d = encode_pipe_solid(hlsl, "vs_main", "ps_main", MB_GPU3D_FMT_RGBA8_UNORM, 0, 1, 0);
    LARGE_INTEGER t0;
    QueryPerformanceCounter(&t0);
    CHECK_EQ(mb_host_gpu3d_pipeline_start(100 + i, d.p, (int64_t)d.n), 1);
    t[0][i] = ms_since(t0);
    CHECK_EQ(status_after_wake(100 + i), 1);
    t[1][i] = ms_since(t0);
    for (int k = 2; k < 4; k++) {
      QueryPerformanceCounter(&t0);
      CHECK_EQ(draw_solid(80, 100 + i), 1);
      CHECK(layer_mid(80) >= 0);
      t[k][i] = ms_since(t0);
    }
    free(d.p);
  }
  static const char *const what[4] = {"start returns", "compiled", "first draw", "second draw"};
  for (int k = 0; k < 4; k++) {
    qsort(t[k], N, sizeof(double), cmp_double);
    printf("win_gpu3d_test: %d pipelines on this device: %s after p50=%.3fms max=%.3fms\n", N, what[k],
           pct_sorted(t[k], N, 50.0), t[k][N - 1]);
  }
}

static int run_tests(void) {
  if (!mb_render_init_offscreen(128.0, 128.0, 1.0)) {
    fprintf(stderr, "FAIL: mb_render_init_offscreen failed\n");
    return 1;
  }
  char info[384] = "";
  int32_t is_sw = 1;
  CHECK(mb_test_win_gpu3d_adapter_info(info, (int32_t)sizeof info, &is_sw));
  printf("win_gpu3d_test: %s\n", info);

  // 1. Bridge table lifecycle: uninstalled -> install -> duplicate -> foreign refused -> uninstall -> reinstall.
  CHECK_EQ(mb_host_gpu3d_caps(), 0);
  CHECK_EQ(mb_host_gpu3d_buffer_create(1, PION_GPU_BUF_VERTEX, (const uint8_t *)FULL_QUAD, sizeof FULL_QUAD), 0);

  const pion_gpu_host_api *api = pion_gpu_host_api_v1();
  CHECK(api != NULL);
  g_real_gpu_api = api;
  g_spy_gpu_api = *api;
  g_spy_gpu_api.render_pass_host = spy_render_pass_host;
  g_spy_gpu_api.pipeline_job_run = spy_pipeline_job_run;
  CHECK_EQ(mb_host_gpu3d_set_api(api), 1);
  CHECK_EQ(mb_host_gpu3d_set_api(api), 1);  // idempotent
  pion_gpu_host_api other_api = *api;
  CHECK_EQ(mb_host_gpu3d_set_api(&other_api), 0);  // different table refused while installed
  CHECK_EQ(mb_host_gpu3d_set_api(NULL), 1);        // uninstall
  CHECK_EQ(mb_host_gpu3d_caps(), 0);
  CHECK_EQ(mb_host_gpu3d_set_api(&g_spy_gpu_api), 1);  // reinstall with render_pass_host spy

  int32_t caps = mb_host_gpu3d_caps();
  CHECK((caps & MB_GPU3D_CAP_SUPPORTED) != 0);
  CHECK((caps & MB_GPU3D_CAP_DEPTH_SAMPLE) != 0);
  CHECK((caps & MB_GPU3D_CAP_BGRA8_TARGETS) != 0);

  // 2. Instanced + depth 3D pass into 8-bit BGRA8 layer: check R/B order, top-left origin, depth, premul.
  CHECK_EQ(mb_host_gpu3d_buffer_create(1, PION_GPU_BUF_VERTEX, (const uint8_t *)FULL_QUAD, sizeof FULL_QUAD), 1);
  // 3 instances:
  //   inst 0: top-left (x=-0.5, y=+0.5, z=0.8, scale=0.45) GREEN (far)
  //   inst 1: top-left (x=-0.5, y=+0.5, z=0.2, scale=0.45) RED (near -> occludes green!)
  //   inst 2: bottom-right (x=+0.5, y=-0.5, z=0.5, scale=0.45) BLUE
  const float inst_data[24] = {
      -0.5f, 0.5f, 0.8f, 0.45f, 0.0f, 1.0f, 0.0f, 1.0f, -0.5f, 0.5f, 0.2f, 0.45f,
      1.0f,  0.0f, 0.0f, 1.0f,  0.5f, -0.5f, 0.5f, 0.45f, 0.0f, 0.0f, 1.0f, 1.0f,
  };
  CHECK_EQ(mb_host_gpu3d_buffer_create(2, PION_GPU_BUF_VERTEX, (const uint8_t *)inst_data, sizeof inst_data), 1);
  const float white[4] = {1.0f, 1.0f, 1.0f, 1.0f};
  CHECK_EQ(mb_host_gpu3d_buffer_create(3, PION_GPU_BUF_UNIFORM, (const uint8_t *)white, sizeof white), 1);

  WBuf p_inst = encode_pipe_solid(HLSL_INSTANCED, "vs_main", "ps_main", MB_GPU3D_FMT_RGBA8_UNORM, 1, 1, 1);
  CHECK_EQ(mb_host_gpu3d_pipeline_create(1, p_inst.p, (int64_t)p_inst.n), 1);
  free(p_inst.p);

  const float bg0[4] = {0.0f, 0.0f, 0.0f, 1.0f};
  int32_t vbs2[2] = {1, 2};
  WBuf pass1 = encode_pass_1draw(64, 64, 1, bg0, 1, 1.0f, 1, 2, vbs2, 6, 3, 3, 0, 0);
  CHECK_EQ(mb_host_gpu3d_pass_run(10, 64, 64, MB_GPU3D_TARGET_DEPTH, pass1.p, (int64_t)pass1.n), 1);
  free(pass1.p);

  uint8_t px64[64 * 64 * 4];
  CHECK_EQ(mb_host_layer_read_rgba(10, px64, (int32_t)sizeof px64), (int32_t)sizeof px64);
  // Top-left quadrant center (16, 16) -> near RED (255, 0, 0, 255), NOT swapped to blue and NOT occluded by far green.
  const uint8_t *tl = &px64[(16 * 64 + 16) * 4];
  CHECK(tl[0] == 255 && tl[1] == 0 && tl[2] == 0 && tl[3] == 255);
  // Bottom-right quadrant center (48, 48) -> BLUE (0, 0, 255, 255).
  const uint8_t *br = &px64[(48 * 64 + 48) * 4];
  CHECK(br[0] == 0 && br[1] == 0 && br[2] == 255 && br[3] == 255);

  // 3. 4x MSAA + depth, Float16 target, and Mipmapped target (M4).
  WBuf p_msaa = encode_pipe_solid(HLSL_SOLID, "vs_main", "ps_main", MB_GPU3D_FMT_RGBA8_UNORM, 1, 4, 0);
  CHECK_EQ(mb_host_gpu3d_pipeline_create(2, p_msaa.p, (int64_t)p_msaa.n), 1);
  free(p_msaa.p);
  const float red[4] = {1.0f, 0.0f, 0.0f, 1.0f};
  CHECK_EQ(mb_host_gpu3d_buffer_update(3, 0, (const uint8_t *)red, sizeof red), 1);
  int32_t vb1[1] = {1};
  WBuf pass_msaa = encode_pass_1draw(32, 32, 1, bg0, 1, 1.0f, 2, 1, vb1, 6, 1, 3, 0, 0);
  CHECK_EQ(mb_host_gpu3d_pass_run(11, 32, 32, MB_GPU3D_TARGET_MSAA_4X | MB_GPU3D_TARGET_DEPTH, pass_msaa.p,
                                  (int64_t)pass_msaa.n),
           1);
  free(pass_msaa.p);
  uint8_t px32[32 * 32 * 4];
  CHECK_EQ(mb_host_layer_read_rgba(11, px32, (int32_t)sizeof px32), (int32_t)sizeof px32);
  CHECK(px32[(16 * 32 + 16) * 4 + 0] == 255 && px32[(16 * 32 + 16) * 4 + 2] == 0);

  // M1: destroying layer 11 must immediately drop its wrapped RT from live_counts & rt_mem_bytes.
  int32_t lc_before[5] = {0}, lc_after[5] = {0};
  uint64_t mem_before = mb_host_gpu3d_rt_mem_bytes();
  mb_host_gpu3d_live_counts(lc_before);
  CHECK(lc_before[3] >= 2 && mem_before > 0);
  mb_host_layer_destroy(11);
  mb_host_gpu3d_live_counts(lc_after);
  uint64_t mem_after = mb_host_gpu3d_rt_mem_bytes();
  CHECK_EQ(lc_after[3], lc_before[3] - 1);
  CHECK(mem_after < mem_before);

  // Float16 target
  WBuf p_f16 = encode_pipe_solid(HLSL_SOLID, "vs_main", "ps_main", MB_GPU3D_FMT_RGBA16_FLOAT, 0, 1, 0);
  CHECK_EQ(mb_host_gpu3d_pipeline_create(3, p_f16.p, (int64_t)p_f16.n), 1);
  free(p_f16.p);
  const float green[4] = {0.0f, 1.0f, 0.0f, 1.0f};
  CHECK_EQ(mb_host_gpu3d_buffer_update(3, 0, (const uint8_t *)green, sizeof green), 1);
  WBuf pass_f16 = encode_pass_1draw(16, 16, 1, bg0, 0, 1.0f, 3, 1, vb1, 6, 1, 3, 0, 0);
  CHECK_EQ(mb_host_gpu3d_pass_run(12, 16, 16, MB_GPU3D_TARGET_FLOAT16, pass_f16.p, (int64_t)pass_f16.n), 1);
  free(pass_f16.p);
  uint8_t px16[16 * 16 * 4];
  CHECK_EQ(mb_host_layer_read_rgba(12, px16, (int32_t)sizeof px16), (int32_t)sizeof px16);
  CHECK(px16[(8 * 16 + 8) * 4 + 1] == 255 && px16[(8 * 16 + 8) * 4 + 0] == 0);

  // Mipmapped target (M4): solid green -> read back mip 1 (16x16) and assert green.
  WBuf p_solid = encode_pipe_solid(HLSL_SOLID, "vs_main", "ps_main", MB_GPU3D_FMT_RGBA8_UNORM, 0, 1, 0);
  CHECK_EQ(mb_host_gpu3d_pipeline_create(4, p_solid.p, (int64_t)p_solid.n), 1);
  free(p_solid.p);
  WBuf pass_mip = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, 4, 1, vb1, 6, 1, 3, 0, 0);
  CHECK_EQ(mb_host_gpu3d_pass_run(13, 32, 32, MB_GPU3D_TARGET_MIPMAPS, pass_mip.p, (int64_t)pass_mip.n), 1);
  free(pass_mip.p);
  uint8_t mip1[16 * 16 * 4];
  memset(mip1, 0, sizeof mip1);
  CHECK_EQ(mb_test_win_layer_read_mip_rgba(13, 1, mip1, (int32_t)sizeof mip1), (int32_t)sizeof mip1);
  CHECK(mip1[(8 * 16 + 8) * 4 + 1] == 255 && mip1[(8 * 16 + 8) * 4 + 0] == 0);

  // 4. Layer-as-input, self-sampling refusal, BGRX input refusal, missing input refusal.
  CHECK_EQ(mb_host_gpu3d_buffer_create(4, PION_GPU_BUF_VERTEX, (const uint8_t *)FULL_QUAD_UV, sizeof FULL_QUAD_UV), 1);
  CHECK_EQ(mb_host_gpu3d_sampler_create(1, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP, PION_GPU_FILTER_NEAREST,
                                        PION_GPU_FILTER_NEAREST, 0),
           1);
  WBuf p_tex = encode_pipe_tex(HLSL_TEX, MB_GPU3D_FMT_RGBA8_UNORM);
  CHECK_EQ(mb_host_gpu3d_pipeline_create(5, p_tex.p, (int64_t)p_tex.n), 1);
  free(p_tex.p);

  // Sample layer 13 (green) into layer 14.
  int32_t vb_uv[1] = {4};
  WBuf pass_sample = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, 5, 1, vb_uv, 6, 1, 0, MB_LAYER_TEX + 13, 1);
  CHECK_EQ(mb_host_gpu3d_pass_run(14, 32, 32, 0, pass_sample.p, (int64_t)pass_sample.n), 1);
  free(pass_sample.p);
  CHECK_EQ(mb_host_layer_read_rgba(14, px32, (int32_t)sizeof px32), (int32_t)sizeof px32);
  CHECK(px32[(16 * 32 + 16) * 4 + 1] == 255 && px32[(16 * 32 + 16) * 4 + 0] == 0);

  // Self-sampling layer 14 into layer 14 must be refused and leave layer 14 green.
  WBuf pass_self = encode_pass_1draw(32, 32, 1, red, 0, 1.0f, 5, 1, vb_uv, 6, 1, 0, MB_LAYER_TEX + 14, 1);
  CHECK_EQ(mb_host_gpu3d_pass_run(14, 32, 32, 0, pass_self.p, (int64_t)pass_self.n), 0);
  free(pass_self.p);
  CHECK_EQ(mb_host_layer_read_rgba(14, px32, (int32_t)sizeof px32), (int32_t)sizeof px32);
  CHECK(px32[(16 * 32 + 16) * 4 + 1] == 255);

  // BGRX input texture (32-bit BMP format) must be refused.
  {
    ID3D11Device *hdev = (ID3D11Device *)mb_render_device();
    CHECK(hdev != NULL);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = 8;
    td.Height = 8;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8X8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *t_bgrx = NULL;
    CHECK(SUCCEEDED(hdev->CreateTexture2D(&td, NULL, &t_bgrx)) && t_bgrx);
    CHECK(SUCCEEDED(hdev->CreateShaderResourceView(t_bgrx, NULL, &g_test_img_bgrx_srv)) && g_test_img_bgrx_srv);
    t_bgrx->Release();
    WBuf pass_bgrx = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, 5, 1, vb_uv, 6, 1, 0, g_test_img_bgrx_id, 1);
    CHECK_EQ(mb_host_gpu3d_pass_run(14, 32, 32, 0, pass_bgrx.p, (int64_t)pass_bgrx.n), 0);
    free(pass_bgrx.p);
    g_test_img_bgrx_srv->Release();
    g_test_img_bgrx_srv = NULL;
  }

  // Missing image SRV (simulating stale image after device change) must be refused.
  {
    WBuf pass_miss = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, 5, 1, vb_uv, 6, 1, 0, 9002, 1);
    CHECK_EQ(mb_host_gpu3d_pass_run(14, 32, 32, 0, pass_miss.p, (int64_t)pass_miss.n), 0);
    free(pass_miss.p);
  }

  // 5. Host state untouched + cache invalidation (M6).
  {
    float inst[64];
    make_layer_quad_inst(inst, 14);
    uint8_t frame_a[128 * 128 * 4], frame_b[128 * 128 * 4];
    // Render layer 14 red via 3D pass, submit 2D scene sampling it.
    CHECK_EQ(mb_host_gpu3d_buffer_update(3, 0, (const uint8_t *)red, sizeof red), 1);
    WBuf p_red = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, 4, 1, vb1, 6, 1, 3, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(14, 32, 32, 0, p_red.p, (int64_t)p_red.n), 1);
    free(p_red.p);
    mb_render_present(inst, 1, 0.0, 0.0, 0.0);
    CHECK_EQ(invar_win_offscreen_read_rgba(frame_a, (int)sizeof frame_a), 1);
    CHECK(frame_a[(64 * 128 + 64) * 4 + 0] == 255 && frame_a[(64 * 128 + 64) * 4 + 2] == 0);

    // Same 2D scene with an unrelated 3D pass inserted before it must match frame_a byte-for-byte.
    WBuf p_other = encode_pass_1draw(16, 16, 1, green, 0, 1.0f, 4, 1, vb1, 6, 1, 3, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(15, 16, 16, 0, p_other.p, (int64_t)p_other.n), 1);
    free(p_other.p);
    mb_render_present(inst, 1, 0.0, 0.0, 0.0);
    CHECK_EQ(invar_win_offscreen_read_rgba(frame_b, (int)sizeof frame_b), 1);
    CHECK_EQ(memcmp(frame_a, frame_b, sizeof frame_a), 0);

    // M6: Update layer 14 to blue via 3D pass -> submitting same 2D scene must reflect blue (not stale cache).
    const float blue[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    CHECK_EQ(mb_host_gpu3d_buffer_update(3, 0, (const uint8_t *)blue, sizeof blue), 1);
    WBuf p_blue = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, 4, 1, vb1, 6, 1, 3, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(14, 32, 32, 0, p_blue.p, (int64_t)p_blue.n), 1);
    free(p_blue.p);
    mb_render_present(inst, 1, 0.0, 0.0, 0.0);
    CHECK_EQ(invar_win_offscreen_read_rgba(frame_b, (int)sizeof frame_b), 1);
    CHECK(frame_b[(64 * 128 + 64) * 4 + 0] == 0 && frame_b[(64 * 128 + 64) * 4 + 2] == 255);
  }

  // 6. Resize & allocated_new (M5): upload red into layer 16 (16x16), then rebuild at 32x32 with no clear.
  //    Spy verifies `allocated_new` forces `has_clear_color == 1` on the fresh target and `0` on reuse.
  {
    uint8_t solid_red[16 * 16 * 4];
    for (int i = 0; i < 16 * 16; i++) {
      solid_red[i * 4 + 0] = 255;
      solid_red[i * 4 + 1] = 0;
      solid_red[i * 4 + 2] = 0;
      solid_red[i * 4 + 3] = 255;
    }
    CHECK_EQ(mb_host_layer_upload_rgba(16, 16, 16, solid_red, (int32_t)sizeof solid_red), 1);
    WBuf pass_noclear = encode_pass_1draw(32, 32, 0, NULL, 0, 1.0f, 0, 0, NULL, 0, 0, 0, 0, 0);
    g_spy_last_has_cc = -1;
    CHECK_EQ(mb_host_gpu3d_pass_run(16, 32, 32, 0, pass_noclear.p, (int64_t)pass_noclear.n), 1);
    CHECK_EQ(g_spy_last_has_cc, 1);  // fresh target: forced clear
    g_spy_last_has_cc = -1;
    CHECK_EQ(mb_host_gpu3d_pass_run(16, 32, 32, 0, pass_noclear.p, (int64_t)pass_noclear.n), 1);
    CHECK_EQ(g_spy_last_has_cc, 0);  // reused target: preserves caller's has_clear_color == 0
    free(pass_noclear.p);
    CHECK_EQ(mb_host_layer_read_rgba(16, px32, (int32_t)sizeof px32), (int32_t)sizeof px32);
    CHECK(px32[(16 * 32 + 16) * 4 + 0] == 0 && px32[(16 * 32 + 16) * 4 + 3] == 0);
  }

  // 7. Timing on software adapter (R5): must never create timestamp queries and gpu_ms == 0.0.
  {
    mb_host_gpu3d_set_timing(1);
    WBuf p_t = encode_pass_1draw(16, 16, 1, bg0, 0, 1.0f, 4, 1, vb1, 6, 1, 3, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(15, 16, 16, 0, p_t.p, (int64_t)p_t.n), 1);
    free(p_t.p);
    double timing[2] = {-1.0, -1.0};
    mb_host_gpu3d_last_timing(timing);
    CHECK(timing[0] >= 0.0);
    if (is_sw) {
      CHECK_EQ(mb_test_win_gpu3d_queries_created(), 0);
      CHECK(timing[1] == 0.0);
    }
    mb_host_gpu3d_set_timing(0);
  }

  // 8. M2: Device generation self-check (`mb_render_init_offscreen` twice without manual reset).
  {
    CHECK_EQ(mb_render_init_offscreen(128.0, 128.0, 1.0), 1);
    // Old pipeline / buffer IDs must fail cleanly after automatic generation-triggered reset.
    WBuf p_old = encode_pass_1draw(16, 16, 1, bg0, 0, 1.0f, 4, 1, vb1, 6, 1, 3, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(20, 16, 16, 0, p_old.p, (int64_t)p_old.n), 0);
    // Re-create resources on the new device and verify rendering recovers.
    CHECK_EQ(mb_host_gpu3d_buffer_create(1, PION_GPU_BUF_VERTEX, (const uint8_t *)FULL_QUAD, sizeof FULL_QUAD), 1);
    CHECK_EQ(mb_host_gpu3d_buffer_create(3, PION_GPU_BUF_UNIFORM, (const uint8_t *)red, sizeof red), 1);
    WBuf ps = encode_pipe_solid(HLSL_SOLID, "vs_main", "ps_main", MB_GPU3D_FMT_RGBA8_UNORM, 0, 1, 0);
    CHECK_EQ(mb_host_gpu3d_pipeline_create(4, ps.p, (int64_t)ps.n), 1);
    free(ps.p);
    CHECK_EQ(mb_host_gpu3d_pass_run(20, 16, 16, 0, p_old.p, (int64_t)p_old.n), 1);
    free(p_old.p);
    CHECK_EQ(mb_host_layer_read_rgba(20, px16, (int32_t)sizeof px16), (int32_t)sizeof px16);
    CHECK(px16[(8 * 16 + 8) * 4 + 0] == 255);
  }

  // 9. R6: Simulated device lost mid-pass must return 0 immediately without touching freed layers,
  // and subsequent re-creation must recover cleanly.
  {
    mb_test_win_gpu3d_fail_next_pass_device_lost();
    WBuf p_lost = encode_pass_1draw(16, 16, 1, bg0, 0, 1.0f, 4, 1, vb1, 6, 1, 3, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(20, 16, 16, MB_GPU3D_TARGET_MIPMAPS, p_lost.p, (int64_t)p_lost.n), 0);
    // Old IDs are dead after teardown.
    CHECK_EQ(mb_host_gpu3d_pass_run(20, 16, 16, 0, p_lost.p, (int64_t)p_lost.n), 0);
    // Recreate on rebuilt device and draw again.
    CHECK_EQ(mb_host_gpu3d_buffer_create(1, PION_GPU_BUF_VERTEX, (const uint8_t *)FULL_QUAD, sizeof FULL_QUAD), 1);
    CHECK_EQ(mb_host_gpu3d_buffer_create(3, PION_GPU_BUF_UNIFORM, (const uint8_t *)green, sizeof green), 1);
    WBuf ps = encode_pipe_solid(HLSL_SOLID, "vs_main", "ps_main", MB_GPU3D_FMT_RGBA8_UNORM, 0, 1, 0);
    CHECK_EQ(mb_host_gpu3d_pipeline_create(4, ps.p, (int64_t)ps.n), 1);
    free(ps.p);
    CHECK_EQ(mb_host_gpu3d_pass_run(21, 16, 16, 0, p_lost.p, (int64_t)p_lost.n), 1);
    free(p_lost.p);
    CHECK_EQ(mb_host_layer_read_rgba(21, px16, (int32_t)sizeof px16), (int32_t)sizeof px16);
    CHECK(px16[(8 * 16 + 8) * 4 + 1] == 255);
  }

  // 10. Golden pipeline descriptor shared verbatim with `packages/ui/src/gpu3d_test.pion`
  // ("ui: gpu3d pipeline golden bytes match D3D11 host test"): verify D3D11 decoder parses the Pion-encoded v0.4 HLSL tail.
  {
    static const char GOLDEN_PIPE_HEX[] =
        "0000000000000000000000000700000076735f6d61696e0700000066735f6d61696e0000000000000000080000000100000000000000010000000000000000000000000000000100000000000000000000000000000000000000000000000000000000000000010000000000000000000000010000000000000000000000000000000000000000000000010000000800000000000000000000006d000000666c6f61743420767328666c6f61743220703a4154545230293a53565f506f736974696f6e7b72657475726e20666c6f61743428702c302e352c31293b7d0a666c6f61743420707328293a53565f5461726765747b72657475726e20666c6f61743428302c312c312c31293b7d020000007673020000007073";
    uint8_t golden[(sizeof(GOLDEN_PIPE_HEX) - 1) / 2];
    for (size_t i = 0; i < sizeof(golden); i++) {
      auto hd = [](char c) -> uint8_t { return (uint8_t)(c >= 'a' ? c - 'a' + 10 : c - '0'); };
      golden[i] = (uint8_t)((hd(GOLDEN_PIPE_HEX[i * 2]) << 4) | hd(GOLDEN_PIPE_HEX[i * 2 + 1]));
    }
    CHECK_EQ(mb_host_gpu3d_pipeline_create(99, golden, (int64_t)sizeof(golden)), 1);
    WBuf p_gold = encode_pass_1draw(16, 16, 1, bg0, 0, 1.0f, 99, 1, vb1, 6, 1, 0, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(22, 16, 16, 0, p_gold.p, (int64_t)p_gold.n), 1);
    free(p_gold.p);
    CHECK_EQ(mb_host_layer_read_rgba(22, px16, (int32_t)sizeof px16), (int32_t)sizeof px16);
    const uint8_t *c = &px16[(8 * 16 + 8) * 4];
    CHECK(c[0] == 0 && c[1] == 255 && c[2] == 255 && c[3] == 255);
    mb_host_gpu3d_pipeline_destroy(99);
  }

  // 11. Depth texture sampling (1x + 4x MSAA resolve), invalidation, and batch pipelines.
  {
    static const char *HLSL_DEPTH_WRITE =
        "float4 vs_main(float3 pos : ATTR0) : SV_Position { return float4(pos, 1.0); }\n"
        "float4 ps_main() : SV_Target { return float4(1.0, 0.0, 0.0, 1.0); }\n";
    static const char *HLSL_DEPTH_READ =
        "Texture2D<float> u_tex : register(t0);\n"
        "SamplerState u_s : register(s0);\n"
        "struct VIn { float2 pos : ATTR0; float2 uv : ATTR1; };\n"
        "struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "VOut vs_main(VIn v) { VOut o; o.pos = float4(v.pos, 0.5, 1.0); o.uv = v.uv; return o; }\n"
        "float4 ps_main(VOut v) : SV_Target { float d = u_tex.Sample(u_s, v.uv); return float4(d, d, d, 1.0); }\n";

    auto encode_depth_write_pipe = [](const char *hlsl, int samples) -> WBuf {
      WBuf b = {NULL, 0, 0};
      wstr(&b, ""); wstr(&b, ""); wstr(&b, ""); wstr(&b, ""); wstr(&b, "");
      w32(&b, 0); w32(&b, 0);
      w32(&b, 12); w32(&b, 1); w32(&b, 0); w32(&b, PION_GPU_VF_FLOAT32X3); w32(&b, 0);
      w32(&b, MB_GPU3D_FMT_RGBA8_UNORM);
      w32(&b, 1); w32(&b, samples);
      w32(&b, PION_GPU_TOPO_TRIANGLES); w32(&b, PION_GPU_CULL_NONE); w32(&b, PION_GPU_FRONT_CCW);
      w32(&b, 1); w32(&b, 1); w32(&b, PION_GPU_CMP_LESS);
      w32(&b, 0); w32(&b, PION_GPU_BLEND_ONE); w32(&b, PION_GPU_BLEND_ZERO); w32(&b, PION_GPU_OP_ADD);
      w32(&b, PION_GPU_BLEND_ONE); w32(&b, PION_GPU_BLEND_ZERO); w32(&b, PION_GPU_OP_ADD);
      w32(&b, 0); wf32(&b, 0.0f); wf32(&b, 0.0f);
      w32(&b, 1); w32(&b, 12); w32(&b, 0); w32(&b, 0);
      wstr(&b, hlsl); wstr(&b, "vs_main"); wstr(&b, "ps_main");
      return b;
    };

    WBuf pdw1 = encode_depth_write_pipe(HLSL_DEPTH_WRITE, 1);
    WBuf pdw4 = encode_depth_write_pipe(HLSL_DEPTH_WRITE, 4);
    WBuf pdr = encode_pipe_tex(HLSL_DEPTH_READ, MB_GPU3D_FMT_RGBA8_UNORM);

    // Batch compile all 3 pipelines in one framed call.
    WBuf batch = {NULL, 0, 0};
    w32(&batch, 3);
    w32(&batch, (int32_t)pdw1.n); wb_put(&batch, pdw1.p, pdw1.n);
    w32(&batch, (int32_t)pdw4.n); wb_put(&batch, pdw4.p, pdw4.n);
    w32(&batch, (int32_t)pdr.n); wb_put(&batch, pdr.p, pdr.n);
    int32_t bids[3] = {50, 51, 52};
    CHECK_EQ(mb_host_gpu3d_pipelines_create(bids, 3, batch.p, (int64_t)batch.n), 1);
    free(batch.p);

    // Batch with a broken HLSL shader must fail cleanly without leaking pipelines.
    int32_t lc0[5] = {0}, lc1[5] = {0};
    mb_host_gpu3d_live_counts(lc0);
    WBuf pbad = encode_depth_write_pipe("float4 vs_main( { broken", 1);
    WBuf bad_batch = {NULL, 0, 0};
    w32(&bad_batch, 2);
    w32(&bad_batch, (int32_t)pdw1.n); wb_put(&bad_batch, pdw1.p, pdw1.n);
    w32(&bad_batch, (int32_t)pbad.n); wb_put(&bad_batch, pbad.p, pbad.n);
    int32_t bad_ids[2] = {60, 61};
    CHECK_EQ(mb_host_gpu3d_pipelines_create(bad_ids, 2, bad_batch.p, (int64_t)bad_batch.n), 0);
    mb_host_gpu3d_live_counts(lc1);
    CHECK_EQ(lc1[2], lc0[2]);
    free(bad_batch.p); free(pbad.p); free(pdw1.p); free(pdw4.p); free(pdr.p);

    // Left half depth=0.25, right half depth=0.75.
    const float verts_d[36] = {
        -1.0f, -1.0f, 0.25f, 0.0f, -1.0f, 0.25f, 0.0f, 1.0f, 0.25f,
        -1.0f, -1.0f, 0.25f, 0.0f, 1.0f, 0.25f, -1.0f, 1.0f, 0.25f,
         0.0f, -1.0f, 0.75f, 1.0f, -1.0f, 0.75f, 1.0f, 1.0f, 0.75f,
         0.0f, -1.0f, 0.75f, 1.0f, 1.0f, 0.75f, 0.0f, 1.0f, 0.75f,
    };
    CHECK_EQ(mb_host_gpu3d_buffer_create(50, PION_GPU_BUF_VERTEX, (const uint8_t *)verts_d, sizeof verts_d), 1);
    CHECK_EQ(mb_host_gpu3d_buffer_create(51, PION_GPU_BUF_VERTEX, (const uint8_t *)FULL_QUAD_UV, sizeof FULL_QUAD_UV), 1);
    CHECK_EQ(mb_host_gpu3d_sampler_create(50, PION_GPU_ADDR_CLAMP, PION_GPU_ADDR_CLAMP, PION_GPU_FILTER_NEAREST,
                                          PION_GPU_FILTER_NEAREST, 0),
             1);

    int32_t vb_dw[1] = {50}, vb_dr[1] = {51};
    // 1x depth pass into layer 30, sample into layer 31.
    WBuf pw1 = encode_pass_1draw(32, 32, 1, bg0, 1, 1.0f, 50, 1, vb_dw, 12, 1, 0, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(30, 32, 32, MB_GPU3D_TARGET_DEPTH, pw1.p, (int64_t)pw1.n), 1);
    free(pw1.p);
    WBuf pr1 = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, 52, 1, vb_dr, 6, 1, 0, MB_LAYER_DEPTH_TEX + 30, 50);
    CHECK_EQ(mb_host_gpu3d_pass_run(31, 32, 32, 0, pr1.p, (int64_t)pr1.n), 1);
    CHECK_EQ(mb_host_layer_read_rgba(31, px32, (int32_t)sizeof px32), (int32_t)sizeof px32);
    uint8_t left1 = px32[(16 * 32 + 8) * 4];
    uint8_t right1 = px32[(16 * 32 + 24) * 4];
    CHECK(left1 >= 58 && left1 <= 70 && right1 >= 185 && right1 <= 198 && left1 < right1);

    // Self-depth-sampling rejected.
    CHECK_EQ(mb_host_gpu3d_pass_run(30, 32, 32, MB_GPU3D_TARGET_DEPTH, pr1.p, (int64_t)pr1.n), 0);

    // Switching layer 30 from has_depth=true to has_depth=false rejects depth sampling.
    WBuf p_nd = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, 0, 0, NULL, 0, 0, 0, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(30, 32, 32, 0, p_nd.p, (int64_t)p_nd.n), 1);
    free(p_nd.p);
    CHECK_EQ(mb_host_gpu3d_pass_run(31, 32, 32, 0, pr1.p, (int64_t)pr1.n), 0);

    // Re-enable depth on layer 30, verify sampling recovers, then check upload_rgba invalidates it.
    WBuf pw1_again = encode_pass_1draw(32, 32, 1, bg0, 1, 1.0f, 50, 1, vb_dw, 12, 1, 0, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(30, 32, 32, MB_GPU3D_TARGET_DEPTH, pw1_again.p, (int64_t)pw1_again.n), 1);
    CHECK_EQ(mb_host_gpu3d_pass_run(31, 32, 32, 0, pr1.p, (int64_t)pr1.n), 1);

    // In-place upload_rgba invalidates layer 30's depth RT.
    uint8_t zero32[32 * 32 * 4];
    memset(zero32, 0, sizeof zero32);
    CHECK_EQ(mb_host_layer_upload_rgba(30, 32, 32, zero32, (int32_t)sizeof zero32), 1);
    CHECK_EQ(mb_host_gpu3d_pass_run(31, 32, 32, 0, pr1.p, (int64_t)pr1.n), 0);
    free(pr1.p);

    // Non-3D overwrite via mb_host_layer_render invalidates layer 34's depth RT.
    CHECK_EQ(mb_host_gpu3d_pass_run(34, 32, 32, MB_GPU3D_TARGET_DEPTH, pw1_again.p, (int64_t)pw1_again.n), 1);
    free(pw1_again.p);
    WBuf pr34 = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, 52, 1, vb_dr, 6, 1, 0, MB_LAYER_DEPTH_TEX + 34, 50);
    CHECK_EQ(mb_host_gpu3d_pass_run(31, 32, 32, 0, pr34.p, (int64_t)pr34.n), 1);
    CHECK_EQ(mb_host_layer_render(34, 32, 32, 1.0, NULL, 0), 1);
    CHECK_EQ(mb_host_gpu3d_pass_run(31, 32, 32, 0, pr34.p, (int64_t)pr34.n), 0);
    mb_host_layer_destroy(34);
    free(pr34.p);

    // 4x MSAA depth resolve path (branched on runtime caps).
    int32_t cur_caps = mb_host_gpu3d_caps();
    WBuf pw4 = encode_pass_1draw(32, 32, 1, bg0, 1, 1.0f, 51, 1, vb_dw, 12, 1, 0, 0, 0);
    CHECK_EQ(mb_host_gpu3d_pass_run(32, 32, 32, MB_GPU3D_TARGET_MSAA_4X | MB_GPU3D_TARGET_DEPTH, pw4.p,
                                    (int64_t)pw4.n),
             1);
    free(pw4.p);
    WBuf pr4 = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, 52, 1, vb_dr, 6, 1, 0, MB_LAYER_DEPTH_TEX + 32, 50);
    if ((cur_caps & MB_GPU3D_CAP_DEPTH_RESOLVE_4X) != 0) {
      CHECK_EQ(mb_host_gpu3d_pass_run(33, 32, 32, 0, pr4.p, (int64_t)pr4.n), 1);
      CHECK_EQ(mb_host_layer_read_rgba(33, px32, (int32_t)sizeof px32), (int32_t)sizeof px32);
      uint8_t left4 = px32[(16 * 32 + 8) * 4];
      uint8_t right4 = px32[(16 * 32 + 24) * 4];
      CHECK(left4 >= 58 && left4 <= 70 && right4 >= 185 && right4 <= 198 && left4 < right4);
    } else {
      CHECK_EQ(mb_host_gpu3d_pass_run(33, 32, 32, 0, pr4.p, (int64_t)pr4.n), 0);
    }
    mb_host_layer_destroy(32);
    CHECK_EQ(mb_host_gpu3d_pass_run(33, 32, 32, 0, pr4.p, (int64_t)pr4.n), 0);
    free(pr4.p);
  }

  // ---- Gap 1b: backend_name + standalone Gpu3dTexture (5 formats, CPU mipmaps, top-left, destroy/reset) ----
  {
    char bname[32] = {0};
    int32_t bn = mb_host_gpu3d_backend_name(bname, (int32_t)sizeof(bname));
    CHECK_EQ(bn, 5);
    CHECK(strcmp(bname, "d3d11") == 0);

    static const char *kTexSampleHlsl =
        "Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n"
        "struct VIn { float2 p : ATTR0; float2 uv : ATTR1; };\n"
        "struct VOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
        "VOut vs(VIn v) { VOut o; o.pos = float4(v.p, 0.0, 1.0); o.uv = v.uv; return o; }\n"
        "float4 fs(VOut v) : SV_Target { return t0.Sample(s0, v.uv); }\n"
        "float4 fs_m1(VOut v) : SV_Target { return t0.SampleLevel(s0, v.uv, 1.0); }\n";

    auto enc_tex_pipe = [](const char *fs_entry) -> WBuf {
      WBuf b = {NULL, 0, 0};
      wstr(&b, ""); wstr(&b, ""); wstr(&b, ""); wstr(&b, ""); wstr(&b, "");
      w32(&b, 0); // uniforms
      w32(&b, 1); w32(&b, 0); w32(&b, 0); wstr(&b, "t0");
      w32(&b, 16); w32(&b, 2);
      w32(&b, 0); w32(&b, PION_GPU_VF_FLOAT32X2); w32(&b, 0);
      w32(&b, 1); w32(&b, PION_GPU_VF_FLOAT32X2); w32(&b, 8);
      w32(&b, MB_GPU3D_FMT_RGBA8_UNORM);
      w32(&b, 0); w32(&b, 1);
      w32(&b, PION_GPU_TOPO_TRIANGLES); w32(&b, PION_GPU_CULL_NONE); w32(&b, PION_GPU_FRONT_CCW);
      w32(&b, 0); w32(&b, 0); w32(&b, PION_GPU_CMP_ALWAYS);
      w32(&b, 0);
      w32(&b, PION_GPU_BLEND_ONE); w32(&b, PION_GPU_BLEND_ZERO); w32(&b, PION_GPU_OP_ADD);
      w32(&b, PION_GPU_BLEND_ONE); w32(&b, PION_GPU_BLEND_ZERO); w32(&b, PION_GPU_OP_ADD);
      w32(&b, 0); wf32(&b, 0.0f); wf32(&b, 0.0f);
      w32(&b, 1); w32(&b, 16); w32(&b, 0); w32(&b, 0); w32(&b, 0);
      wstr(&b, kTexSampleHlsl); wstr(&b, "vs"); wstr(&b, fs_entry);
      return b;
    };
    WBuf pt0 = enc_tex_pipe("fs");
    WBuf pt1 = enc_tex_pipe("fs_m1");
    CHECK_EQ(mb_host_gpu3d_pipeline_create(70, pt0.p, (int64_t)pt0.n), 1);
    CHECK_EQ(mb_host_gpu3d_pipeline_create(71, pt1.p, (int64_t)pt1.n), 1);
    free(pt0.p); free(pt1.p);

    float fsq[24] = {
        -1.0f,  1.0f, 0.0f, 0.0f,  -1.0f, -1.0f, 0.0f, 1.0f,   1.0f, -1.0f, 1.0f, 1.0f,
        -1.0f,  1.0f, 0.0f, 0.0f,   1.0f, -1.0f, 1.0f, 1.0f,   1.0f,  1.0f, 1.0f, 0.0f,
    };
    CHECK_EQ(mb_host_gpu3d_buffer_create(70, PION_GPU_BUF_VERTEX, (const uint8_t *)fsq, sizeof(fsq)), 1);
    CHECK_EQ(mb_host_gpu3d_sampler_create(70, 0, 0, 0, 0, 0), 1); // nearest
    CHECK_EQ(mb_host_gpu3d_sampler_create(71, 0, 0, 1, 2, 0), 1); // linear + mip linear

    uint8_t tb[16] = {255, 0, 0, 255,  255, 0, 0, 255,  0, 0, 255, 255,  0, 0, 255, 255};
    CHECK_EQ(mb_host_gpu3d_texture_create(1, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 1, tb, sizeof(tb)), 1);
    uint8_t srgb_gray[16] = {128, 128, 128, 255, 128, 128, 128, 255, 128, 128, 128, 255, 128, 128, 128, 255};
    CHECK_EQ(mb_host_gpu3d_texture_create(2, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM_SRGB, 0, srgb_gray, sizeof(srgb_gray)), 1);
    uint8_t srgb_half[16] = {255, 0, 0, 255, 0, 0, 0, 255, 255, 0, 0, 255, 0, 0, 0, 255};
    CHECK_EQ(mb_host_gpu3d_texture_create(3, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM_SRGB, 1, srgb_half, sizeof(srgb_half)), 1);
    uint16_t h025 = mb_gpu3d_f32_to_f16(0.25f), h05 = mb_gpu3d_f32_to_f16(0.5f);
    uint16_t h075 = mb_gpu3d_f32_to_f16(0.75f), h1 = mb_gpu3d_f32_to_f16(1.0f);
    uint16_t rg[8] = {h05, h075, h05, h075, h05, h075, h05, h075};
    CHECK_EQ(mb_host_gpu3d_texture_create(4, 2, 2, MB_GPU3D_FMT_RG16_FLOAT, 1, (const uint8_t *)rg, sizeof(rg)), 1);
    uint16_t f16[16] = {h025, h05, h075, h1, h025, h05, h075, h1, h025, h05, h075, h1, h025, h05, h075, h1};
    CHECK_EQ(mb_host_gpu3d_texture_create(5, 2, 2, MB_GPU3D_FMT_RGBA16_FLOAT, 1, (const uint8_t *)f16, sizeof(f16)), 1);
    float f32[16] = {0.2f, 0.4f, 0.6f, 1.0f, 0.2f, 0.4f, 0.6f, 1.0f,
                     0.2f, 0.4f, 0.6f, 1.0f, 0.2f, 0.4f, 0.6f, 1.0f};
    CHECK_EQ(mb_host_gpu3d_texture_create(6, 2, 2, MB_GPU3D_FMT_RGBA32_FLOAT, 1, (const uint8_t *)f32, sizeof(f32)), 0);
    CHECK_EQ(mb_host_gpu3d_texture_create(6, 2, 2, MB_GPU3D_FMT_RGBA32_FLOAT, 0, (const uint8_t *)f32, sizeof(f32)), 1);

    int32_t lc[5] = {0};
    mb_host_gpu3d_live_counts(lc);
    CHECK_EQ(lc[4], 6);

    const float bg0[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    int32_t vb70[1] = {70};
    uint8_t out32[32 * 32 * 4];
    auto draw_and_read = [&](int32_t pipe_id, int32_t tid, int32_t samp_id) -> int {
      WBuf pr = encode_pass_1draw(32, 32, 1, bg0, 0, 1.0f, pipe_id, 1, vb70, 6, 1, 0, tid, samp_id);
      int ok = mb_host_gpu3d_pass_run(70, 32, 32, 0, pr.p, (int64_t)pr.n);
      free(pr.p);
      if (!ok) return 0;
      return mb_host_layer_read_rgba(70, out32, (int32_t)sizeof(out32)) == (int32_t)sizeof(out32);
    };

    CHECK_EQ(draw_and_read(70, MB_GPU3D_TEX_BASE + 1, 70), 1);
    CHECK(out32[(4 * 32 + 16) * 4 + 0] >= 250 && out32[(4 * 32 + 16) * 4 + 2] <= 5);
    CHECK(out32[(28 * 32 + 16) * 4 + 2] >= 250 && out32[(28 * 32 + 16) * 4 + 0] <= 5);
    CHECK_EQ(draw_and_read(71, MB_GPU3D_TEX_BASE + 1, 71), 1);
    CHECK(out32[(16 * 32 + 16) * 4 + 0] >= 122 && out32[(16 * 32 + 16) * 4 + 0] <= 133);
    CHECK_EQ(draw_and_read(70, MB_GPU3D_TEX_BASE + 2, 70), 1);
    CHECK(out32[(16 * 32 + 16) * 4 + 0] >= 48 && out32[(16 * 32 + 16) * 4 + 0] <= 62);
    CHECK_EQ(draw_and_read(71, MB_GPU3D_TEX_BASE + 3, 71), 1);
    CHECK(out32[(16 * 32 + 16) * 4 + 0] >= 120 && out32[(16 * 32 + 16) * 4 + 0] <= 136);
    CHECK_EQ(draw_and_read(70, MB_GPU3D_TEX_BASE + 4, 71), 1);
    CHECK(out32[(16 * 32 + 16) * 4 + 0] >= 122 && out32[(16 * 32 + 16) * 4 + 0] <= 133);
    CHECK(out32[(16 * 32 + 16) * 4 + 1] >= 186 && out32[(16 * 32 + 16) * 4 + 1] <= 196);
    CHECK_EQ(draw_and_read(70, MB_GPU3D_TEX_BASE + 5, 71), 1);
    CHECK(out32[(16 * 32 + 16) * 4 + 0] >= 59 && out32[(16 * 32 + 16) * 4 + 0] <= 69);
    CHECK(out32[(16 * 32 + 16) * 4 + 1] >= 122 && out32[(16 * 32 + 16) * 4 + 1] <= 133);
    CHECK(out32[(16 * 32 + 16) * 4 + 2] >= 186 && out32[(16 * 32 + 16) * 4 + 2] <= 196);
    CHECK_EQ(draw_and_read(70, MB_GPU3D_TEX_BASE + 6, 70), 1);
    CHECK(out32[(16 * 32 + 16) * 4 + 0] >= 46 && out32[(16 * 32 + 16) * 4 + 0] <= 56);
    CHECK(out32[(16 * 32 + 16) * 4 + 1] >= 97 && out32[(16 * 32 + 16) * 4 + 1] <= 107);
    CHECK(out32[(16 * 32 + 16) * 4 + 2] >= 148 && out32[(16 * 32 + 16) * 4 + 2] <= 158);
    // Linear sampler on RGBA32_FLOAT rejected.
    CHECK_EQ(draw_and_read(70, MB_GPU3D_TEX_BASE + 6, 71), 0);
    // Out-of-range GPU3D_TEX_BASE rejected.
    CHECK_EQ(draw_and_read(70, MB_GPU3D_TEX_BASE, 70), 0);
    CHECK_EQ(draw_and_read(70, MB_GPU3D_TEX_BASE + MB_GPU3D_TEX_MAX_ID + 1, 70), 0);
    // Destroy fails closed.
    mb_host_gpu3d_texture_destroy(1);
    mb_host_gpu3d_live_counts(lc);
    CHECK_EQ(lc[4], 5);
    CHECK_EQ(draw_and_read(70, MB_GPU3D_TEX_BASE + 1, 70), 0);
  }

  test_background_pipelines();
  say_first_draws();

  mb_host_gpu3d_reset();
  {
    int32_t lc[5] = {-1, -1, -1, -1, -1};
    mb_host_gpu3d_live_counts(lc);
    CHECK_EQ(lc[4], 0);
  }
  if (g_failed) {
    fprintf(stderr, "win_gpu3d_test: %d of %d checks FAILED\n", g_failed, g_checks);
    return 1;
  }
  printf("win_gpu3d_test: %d checks OK\n", g_checks);
  return 0;
}

// ---- Benchmark mode: 125,000 instanced hair strands (1280x720, 4x MSAA + depth, offscreen) ----

static const char *HAIR_HLSL =
    "cbuffer Uniforms : register(b0) { float4 params; };\n"
    "struct VIn { float2 seg_side : ATTR0; float4 root_len : ATTR1; float4 dir_phase : ATTR2; };\n"
    "struct VOut { float4 pos : SV_Position; float t : TEXCOORD0; float shade : TEXCOORD1; float hue : TEXCOORD2; };\n"
    "VOut hair_vs(VIn v) {\n"
    "  float t = v.seg_side.x, side = v.seg_side.y;\n"
    "  float3 root = v.root_len.xyz;\n"
    "  float len = v.root_len.w;\n"
    "  float3 dir = normalize(v.dir_phase.xyz);\n"
    "  float phase = v.dir_phase.w;\n"
    "  float time = params.x, aspect = params.y;\n"
    "  float bend = t * t;\n"
    "  float sway_x = sin(time * 2.4 + phase + root.x * 3.1) * 0.14 * bend;\n"
    "  float sway_y = cos(time * 1.9 + phase * 1.3 + root.z * 2.7) * 0.06 * bend;\n"
    "  float3 p = root + dir * (len * t) + float3(sway_x, sway_y - 0.18 * bend, 0.0);\n"
    "  float3 view_pos = p - float3(0.0, 0.0, 2.35);\n"
    "  float inv_z = 1.0 / max(0.35, -view_pos.z);\n"
    "  float2 ndc = float2(view_pos.x * 1.65 * inv_z / aspect, view_pos.y * 1.65 * inv_z);\n"
    "  float width = (0.0042 * (1.0 - 0.72 * t)) * inv_z;\n"
    "  float2 perp = normalize(float2(-dir.y, dir.x + 0.001));\n"
    "  ndc += perp * (side * width / float2(aspect, 1.0));\n"
    "  float depth = saturate((-view_pos.z - 0.5) / 4.0);\n"
    "  VOut o;\n"
    "  o.pos = float4(ndc, depth, 1.0);\n"
    "  o.t = t;\n"
    "  o.shade = clamp(0.45 + 0.55 * dot(normalize(dir + float3(0.2, 0.6, 0.8)), float3(0.3, 0.7, 0.65)), 0.15, 1.0);\n"
    "  o.hue = frac(phase * 0.15915494);\n"
    "  return o;\n"
    "}\n"
    "float4 hair_fs(VOut v) : SV_Target {\n"
    "  float3 root_col = float3(0.16, 0.10, 0.07);\n"
    "  float3 tip_col = lerp(float3(0.76, 0.50, 0.28), float3(0.92, 0.74, 0.48), v.hue);\n"
    "  float spec = pow(max(0.0, 1.0 - abs(v.t - 0.55) * 2.4), 3.0) * 0.28;\n"
    "  float3 c = lerp(root_col, tip_col, v.t) * v.shade + float3(spec, spec, spec);\n"
    "  return float4(c, 1.0);\n"
    "}\n";

static int cmp_double(const void *a, const void *b) {
  double da = *(const double *)a, db = *(const double *)b;
  return (da > db) - (da < db);
}

static double pct_sorted(const double *a, int n, double p) {
  if (n <= 0) return 0.0;
  if (n == 1) return a[0];
  double pos = (p / 100.0) * (double)(n - 1);
  int lo = (int)floor(pos);
  int hi = (lo + 1 < n) ? (lo + 1) : (n - 1);
  double f = pos - (double)lo;
  return a[lo] * (1.0 - f) + a[hi] * f;
}

static int run_bench(void) {
  const int W = 1280, H = 720, STRANDS = 125000, SEGS = 4, WARMUP = 5, ITERS = 30;
  if (!mb_render_init_offscreen((double)W, (double)H, 1.0)) {
    fprintf(stderr, "bench: mb_render_init_offscreen failed\n");
    return 1;
  }
  char info[384] = "";
  int32_t is_sw = 1;
  mb_test_win_gpu3d_adapter_info(info, (int32_t)sizeof info, &is_sw);
  printf("win_gpu3d_bench: %s\n", info);
  if (!mb_host_gpu3d_set_api(pion_gpu_host_api_v1())) {
    fprintf(stderr, "bench: set_api failed\n");
    return 1;
  }
  // Build 4-segment strand strip (8 tris = 24 verts).
  float seg_verts[24 * 2];
  int vi = 0;
  for (int s = 0; s < SEGS; s++) {
    float t0 = (float)s / (float)SEGS;
    float t1 = (float)(s + 1) / (float)SEGS;
    float quad[12] = {t0, -1.0f, t0, 1.0f, t1, 1.0f, t0, -1.0f, t1, 1.0f, t1, -1.0f};
    for (int k = 0; k < 12; k++) seg_verts[vi++] = quad[k];
  }
  float *inst = (float *)malloc((size_t)STRANDS * 8 * sizeof(float));
  if (!inst) return 1;
  uint32_t rng = 0x12345678u;
  for (int i = 0; i < STRANDS; i++) {
    rng = rng * 1664525u + 1013904223u;
    float u = (float)(rng & 0xFFFFu) / 65535.0f;
    rng = rng * 1664525u + 1013904223u;
    float v = (float)(rng & 0xFFFFu) / 65535.0f;
    float theta = u * 6.2831853f;
    float phi = (v - 0.5f) * 2.2f;
    float cx = cosf(phi) * cosf(theta), cy = sinf(phi), cz = cosf(phi) * sinf(theta);
    inst[i * 8 + 0] = cx * 0.72f;
    inst[i * 8 + 1] = cy * 0.72f;
    inst[i * 8 + 2] = cz * 0.72f;
    inst[i * 8 + 3] = 0.28f + 0.14f * u;
    inst[i * 8 + 4] = cx;
    inst[i * 8 + 5] = cy + 0.2f;
    inst[i * 8 + 6] = cz;
    inst[i * 8 + 7] = theta;
  }
  float ubuf[4] = {0.0f, (float)W / (float)H, 0.0f, 0.0f};
  if (!mb_host_gpu3d_buffer_create(1, PION_GPU_BUF_VERTEX, (const uint8_t *)seg_verts, sizeof seg_verts) ||
      !mb_host_gpu3d_buffer_create(2, PION_GPU_BUF_VERTEX, (const uint8_t *)inst,
                                   (int64_t)((size_t)STRANDS * 8 * sizeof(float))) ||
      !mb_host_gpu3d_buffer_create(3, PION_GPU_BUF_UNIFORM, (const uint8_t *)ubuf, sizeof ubuf)) {
    free(inst);
    return 1;
  }
  free(inst);

  WBuf p = encode_pipe_solid(HAIR_HLSL, "hair_vs", "hair_fs", MB_GPU3D_FMT_RGBA8_UNORM, 1, 4, 1);
  if (!mb_host_gpu3d_pipeline_create(1, p.p, (int64_t)p.n)) {
    free(p.p);
    return 1;
  }
  free(p.p);

  const float bg[4] = {0.08f, 0.08f, 0.10f, 1.0f};
  int32_t vbs[2] = {1, 2};
  WBuf pass = encode_pass_1draw(W, H, 1, bg, 1, 1.0f, 1, 2, vbs, 24, STRANDS, 3, 0, 0);
  mb_host_gpu3d_set_timing(1);

  double cpu_ms[30], gpu_ms[30];
  int gpu_n = 0;
  for (int i = 0; i < WARMUP + ITERS; i++) {
    ubuf[0] = (float)i * 0.016f;
    mb_host_gpu3d_buffer_update(3, 0, (const uint8_t *)ubuf, sizeof ubuf);
    if (!mb_host_gpu3d_pass_run(100, W, H, MB_GPU3D_TARGET_MSAA_4X | MB_GPU3D_TARGET_DEPTH, pass.p, (int64_t)pass.n)) {
      fprintf(stderr, "bench: pass_run failed at iter %d\n", i);
      free(pass.p);
      return 1;
    }
    double t[2] = {0.0, 0.0};
    mb_host_gpu3d_last_timing(t);
    if (i >= WARMUP) {
      cpu_ms[i - WARMUP] = t[0];
      if (!is_sw && t[1] > 0.0) gpu_ms[gpu_n++] = t[1];
    }
  }
  free(pass.p);
  qsort(cpu_ms, ITERS, sizeof(double), cmp_double);
  printf("win_gpu3d_bench (%d strands, %dx%d, 4x MSAA+depth): CPU p50=%.3fms p95=%.3fms p99=%.3fms", STRANDS, W, H,
         pct_sorted(cpu_ms, ITERS, 50.0), pct_sorted(cpu_ms, ITERS, 95.0), pct_sorted(cpu_ms, ITERS, 99.0));
  if (is_sw || gpu_n == 0) {
    printf(" | GPU: unmeasured (%s)\n", is_sw ? "software adapter" : "no completed query");
  } else {
    qsort(gpu_ms, (size_t)gpu_n, sizeof(double), cmp_double);
    printf(" | GPU p50=%.3fms p95=%.3fms p99=%.3fms (n=%d)\n", pct_sorted(gpu_ms, gpu_n, 50.0),
           pct_sorted(gpu_ms, gpu_n, 95.0), pct_sorted(gpu_ms, gpu_n, 99.0), gpu_n);
  }
  mb_host_gpu3d_reset();
  return 0;
}

int main(int argc, char **argv) {
  if (argc >= 2 && strcmp(argv[1], "--bench") == 0) return run_bench();
  return run_tests();
}
