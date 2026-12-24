// Windows end-to-end host verifying real Pion guest UI/effect code inside remote_guest.dll
// through host_remote -> wire V2 -> iv_d3d11 (WARP by default, --hardware optional) -> BGRA8 readback.
// Exercises four Pion-to-pixels scenarios:
//   1. CustomShader (HLSL) -> ShaderTarget -> ui::shader_view
//   2. Effect::warp (mesh deformation + blur + dim) on a Pion red/blue stage with crisp outer border
//   3. ui::texture_import_to_target -> CustomShader (R<->B swap) -> ui::shader_view + on_done(true)
//   4. host_gpu3d 3D render pass (depth + clear + triangle) -> ShaderTarget -> ui::shader_view: its pipeline is compiled
//      on another thread, and the pass drawn by itself once that is reported
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "iv_remote.h"
#include "iv_gpu.h"
#include "iv_wire.h"
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4100 4189 4244 4267)
#endif
#include "pion_gpu_host.h"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

typedef void (*fn_void)(void);
typedef int (*fn_int_void)(void);
typedef void (*fn_select)(int, int);
typedef iv_result (*fn_configure)(const iv_remote_sink *, uint64_t);
typedef int (*fn_attach)(void *, const char *, int);
typedef void (*fn_detach)(int);
typedef iv_result (*fn_resize)(int, double, double, double);
typedef iv_result (*fn_tick)(double);
typedef void (*fn_invalidate)(int);
typedef void (*fn_retire)(const iv_gpu_lease *, int);
typedef void (*fn_ops_report)(const uint8_t *, size_t);

static int g_checks = 0;
static int g_failed = 0;
#define CHECK(cond)                                                            \
  do {                                                                         \
    g_checks++;                                                                \
    if (!(cond)) {                                                             \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                   \
      g_failed++;                                                              \
    }                                                                          \
  } while (0)

enum { SURF_W = 80, SURF_H = 80, STAGE_X = 8, STAGE_Y = 8, STAGE_W = 64, STAGE_H = 64 };

struct CapturedPacket {
  iv_gpu_lease lease;
  std::vector<uint8_t> bytes;
};

static std::vector<CapturedPacket> g_packets;
static int g_total_packets = 0;
static std::atomic<int> g_wake_count{0};

static void on_wake(void *ctx) {
  (void)ctx;
  g_wake_count.fetch_add(1, std::memory_order_relaxed);
}

static int on_packet(void *ctx, const iv_gpu_lease *lease, const uint8_t *bytes, size_t len) {
  (void)ctx;
  CapturedPacket pkt;
  pkt.lease = *lease;
  pkt.bytes.assign(bytes, bytes + len);
  g_packets.push_back(pkt);
  g_total_packets++;
  return 1;
}

// The device service's wake: a 3D pipeline it compiled on another thread has ended, there is a report to take.
static HANDLE g_late_ended;
static void on_late_ended(void *) { SetEvent(g_late_ended); }

static double now_ms(void) {
  static LARGE_INTEGER hz;
  LARGE_INTEGER t;
  if (!hz.QuadPart) QueryPerformanceFrequency(&hz);
  QueryPerformanceCounter(&t);
  return (double)t.QuadPart * 1000.0 / (double)hz.QuadPart;
}

static uint32_t rd32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t rd64_le(const uint8_t *p) {
  return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32);
}

static int iabs_val(int v) { return v < 0 ? -v : v; }

static const uint8_t *px_at(const std::vector<uint8_t> &px, int x, int y) {
  return &px[((size_t)y * SURF_W + (size_t)x) * 4];
}

static int near_rgba(const uint8_t *bgra, int r, int g, int b, int a, int tol) {
  return iabs_val((int)bgra[2] - r) <= tol && iabs_val((int)bgra[1] - g) <= tol &&
         iabs_val((int)bgra[0] - b) <= tol && iabs_val((int)bgra[3] - a) <= tol;
}

static int is_red_blue_blend(const uint8_t *bgra) {
  return bgra[2] >= 30 && bgra[0] >= 30 && bgra[1] <= 25 && ((int)bgra[2] + (int)bgra[0]) >= 140;
}

static HRESULT create_d3d11_device(D3D_DRIVER_TYPE drv, ID3D11Device **out_dev, ID3D11DeviceContext **out_ctx) {
  D3D_FEATURE_LEVEL levels[] = {
      D3D_FEATURE_LEVEL_11_1,
      D3D_FEATURE_LEVEL_11_0,
      D3D_FEATURE_LEVEL_10_1,
      D3D_FEATURE_LEVEL_10_0,
  };
  *out_dev = NULL;
  *out_ctx = NULL;
  HRESULT hr = D3D11CreateDevice(NULL, drv, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 4, D3D11_SDK_VERSION,
                                 out_dev, NULL, out_ctx);
  if (FAILED(hr)) {
    hr = D3D11CreateDevice(NULL, drv, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels + 1, 3, D3D11_SDK_VERSION,
                           out_dev, NULL, out_ctx);
  }
  if (SUCCEEDED(hr) && (!*out_dev || !*out_ctx)) hr = E_FAIL;
  return hr;
}

static int readback_bgra(ID3D11Device *dev, ID3D11DeviceContext *ctx, ID3D11Texture2D *target,
                         std::vector<uint8_t> *out) {
  D3D11_TEXTURE2D_DESC td;
  target->GetDesc(&td);
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  td.MiscFlags = 0;
  ID3D11Texture2D *staging = NULL;
  HRESULT hr = dev->CreateTexture2D(&td, NULL, &staging);
  CHECK(SUCCEEDED(hr) && staging != NULL);
  if (FAILED(hr) || !staging) return 0;
  ctx->CopyResource(staging, target);
  D3D11_MAPPED_SUBRESOURCE mapped;
  memset(&mapped, 0, sizeof(mapped));
  hr = ctx->Map(staging, 0, D3D11_MAP_READ, 0, &mapped);
  CHECK(SUCCEEDED(hr) && mapped.pData != NULL);
  int ok = 0;
  if (SUCCEEDED(hr) && mapped.pData) {
    out->assign((size_t)SURF_W * SURF_H * 4, 0);
    for (int y = 0; y < SURF_H; y++) {
      memcpy(&(*out)[(size_t)y * SURF_W * 4], (const uint8_t *)mapped.pData + (size_t)y * mapped.RowPitch,
             (size_t)SURF_W * 4);
    }
    ctx->Unmap(staging, 0);
    ok = 1;
  }
  staging->Release();
  return ok;
}

static ID3D11Texture2D *create_solid_bgra_tex(ID3D11Device *dev, UINT w, UINT h, uint8_t r, uint8_t g, uint8_t b,
                                              uint8_t a) {
  std::vector<uint8_t> init((size_t)w * h * 4);
  for (size_t i = 0; i < init.size(); i += 4) {
    init[i + 0] = b;
    init[i + 1] = g;
    init[i + 2] = r;
    init[i + 3] = a;
  }
  D3D11_TEXTURE2D_DESC td;
  memset(&td, 0, sizeof(td));
  td.Width = w;
  td.Height = h;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA sd;
  memset(&sd, 0, sizeof(sd));
  sd.pSysMem = init.data();
  sd.SysMemPitch = w * 4;
  ID3D11Texture2D *tex = NULL;
  HRESULT hr = dev->CreateTexture2D(&td, &sd, &tex);
  CHECK(SUCCEEDED(hr) && tex != NULL);
  return SUCCEEDED(hr) ? tex : NULL;
}

struct HostState {
  ID3D11Device *dev;
  ID3D11DeviceContext *ctx;
  ID3D11Texture2D *target;
  ID3D11Query *event_query;
  iv_gpu *gpu;
  uint64_t epoch;
  uint64_t max_applied;
  uint64_t ready;  // 3D pipelines reported compiled
  uint32_t bound_surface;
  uint64_t bound_gen;
  int wid;
  fn_tick tick;
  fn_invalidate invalidate;
  fn_retire retire;
  fn_ops_report ops_report;
};

static void wait_gpu_idle(ID3D11DeviceContext *ctx, ID3D11Query *event_query) {
  ctx->End(event_query);
  ctx->Flush();
  HRESULT hr = S_FALSE;
  for (int tries = 0; tries < 100000; tries++) {
    hr = ctx->GetData(event_query, NULL, 0, 0);
    if (hr != S_FALSE) break;
    Sleep(0);
  }
  CHECK(hr == S_OK);
}

static int consume_report(HostState *hs) {
  uint8_t rep[IV_REPORT_MAX];
  size_t rlen = iv_gpu_take_report(hs->gpu, rep, sizeof(rep));
  if (rlen == 0) return 0;
  CHECK(rlen >= IV_REPORT_HEADER_BYTES);
  if (rlen < IV_REPORT_HEADER_BYTES) {
    printf("FAIL: truncated ops report (%zu bytes < %d)\n", rlen, (int)IV_REPORT_HEADER_BYTES);
    return 0;
  }
  uint32_t version = rd32_le(rep + 0);
  uint32_t rec_count = rd32_le(rep + 4);
  uint32_t flags = rd32_le(rep + 8);
  uint64_t epoch = rd64_le(rep + 16);
  uint64_t applied = rd64_le(rep + 32);
  uint64_t content_lost = rd64_le(rep + 40);
  uint64_t fail_total = rd64_le(rep + 48);
  size_t expected_len = (size_t)IV_REPORT_HEADER_BYTES + (size_t)rec_count * (size_t)IV_REPORT_RECORD_BYTES;
  // The only records there may be say that a 3D pipeline is ready; fail_total counts them too.
  uint32_t ready = 0;
  if (rlen == expected_len)
    for (uint32_t i = 0; i < rec_count; i++)
      ready += rd32_le(rep + IV_REPORT_HEADER_BYTES + (size_t)i * IV_REPORT_RECORD_BYTES) == IV_OP_G3D_PIPELINE_READY;
  hs->ready += ready;
  if (version != IV_REPORT_V3 || rec_count != ready || flags != 0 || epoch != hs->epoch || content_lost != 0 ||
      fail_total != hs->ready || rlen != expected_len) {
    printf("FAIL: ops report ver=%u rec=%u flags=0x%x epoch=%llu lost=%llu fail=%llu len=%zu\n", (unsigned)version,
           (unsigned)rec_count, (unsigned)flags, (unsigned long long)epoch, (unsigned long long)content_lost,
           (unsigned long long)fail_total, rlen);
  }
  CHECK(version == IV_REPORT_V3);
  CHECK(rec_count == ready);
  CHECK(flags == 0);
  CHECK(epoch == hs->epoch);
  CHECK(content_lost == 0);
  CHECK(fail_total == hs->ready);
  CHECK(rlen == expected_len);
  if (applied > hs->max_applied) hs->max_applied = applied;
  hs->ops_report(rep, rlen);
  return 1;
}

static int pump_and_replay(HostState *hs, uint32_t import_frame_id, ID3D11Texture2D *import_tex) {
  g_packets.clear();
  CHECK(hs->tick(now_ms()) == IV_OK);
  if (g_packets.empty()) {
    hs->invalidate(hs->wid);
    CHECK(hs->tick(now_ms()) == IV_OK);
  }
  CHECK(!g_packets.empty());
  if (g_packets.empty()) return 0;

  int replayed = 0;
  for (size_t i = 0; i < g_packets.size(); i++) {
    const CapturedPacket &pkt = g_packets[i];
    if (hs->bound_surface != pkt.lease.surface || hs->bound_gen != pkt.lease.generation) {
      CHECK(iv_gpu_bind(hs->gpu, pkt.lease.surface, pkt.lease.generation) == IV_OK);
      hs->bound_surface = pkt.lease.surface;
      hs->bound_gen = pkt.lease.generation;
    }

    uint32_t req_frames[IV_MAX_IMPORTS];
    size_t req_n = iv_wire_import_frames(pkt.bytes.data(), pkt.bytes.size(), req_frames, IV_MAX_IMPORTS);
    iv_gpu_import lent[1];
    uint32_t lent_n = 0;
    if (import_frame_id != 0 && import_tex != NULL) {
      for (size_t k = 0; k < req_n && k < IV_MAX_IMPORTS; k++) {
        if (req_frames[k] == import_frame_id) {
          lent[0].frame = import_frame_id;
          lent[0].texture = import_tex;
          lent_n = 1;
          break;
        }
      }
    }

    iv_gpu_pass pass;
    memset(&pass, 0, sizeof(pass));
    pass.struct_size = sizeof(pass);
    pass.backend = IV_GPU_D3D11;
    pass.surface = pkt.lease.surface;
    pass.slot = pkt.lease.slot;
    pass.native.d3d11.context = hs->ctx;
    pass.native.d3d11.target = hs->target;
    pass.import_count = lent_n;
    pass.imports = lent_n > 0 ? lent : NULL;

    iv_gpu_lease gpu_lease;
    memset(&gpu_lease, 0, sizeof(gpu_lease));
    iv_result enc_rc = iv_gpu_encode(hs->gpu, &pass, pkt.bytes.data(), pkt.bytes.size(), &gpu_lease);
    CHECK(enc_rc == IV_OK);
    if (enc_rc != IV_OK) {
      printf("FAIL: iv_gpu_encode returned %d\n", (int)enc_rc);
      hs->retire(&pkt.lease, IV_CANCELED);
      consume_report(hs);
      return 0;
    }

    // D3D11 wire v2 contract: take/deliver report after iv_gpu_encode, wait for GPU completion
    // before iv_gpu_retire, then take/deliver report again after iv_gpu_retire.
    consume_report(hs);
    wait_gpu_idle(hs->ctx, hs->event_query);
    CHECK(iv_gpu_retire(hs->gpu, &gpu_lease) == IV_OK);
    hs->retire(&pkt.lease, IV_RELEASED);
    consume_report(hs);
    replayed++;
  }
  return replayed > 0;
}

int main(int argc, char **argv) {
  if (argc < 2) {
    printf("usage: remote_pixels_win <remote_guest.dll> [--hardware]\n");
    return 2;
  }
  const char *dll_path = argv[1];
  D3D_DRIVER_TYPE drv_type = D3D_DRIVER_TYPE_WARP;
  const char *drv_name = "WARP";
  for (int i = 2; i < argc; i++) {
    if (strcmp(argv[i], "--hardware") == 0) {
      drv_type = D3D_DRIVER_TYPE_HARDWARE;
      drv_name = "HARDWARE";
    } else {
      printf("unknown argument: %s\n", argv[i]);
      return 2;
    }
  }

  HMODULE mod = LoadLibraryA(dll_path);
  if (!mod) {
    printf("LoadLibraryA(%s) failed: %lu\n", dll_path, (unsigned long)GetLastError());
    return 1;
  }

  fn_void smoke_install = (fn_void)GetProcAddress(mod, "remote_smoke_install");
  fn_int_void smoke_caps_mask = (fn_int_void)GetProcAddress(mod, "remote_smoke_caps_mask");
  fn_int_void smoke_gpu3d_caps = (fn_int_void)GetProcAddress(mod, "remote_smoke_gpu3d_caps");
  fn_void pixels_start = (fn_void)GetProcAddress(mod, "remote_pixels_start");
  fn_select pixels_select = (fn_select)GetProcAddress(mod, "remote_pixels_select");
  fn_int_void pixels_last_ok = (fn_int_void)GetProcAddress(mod, "remote_pixels_last_ok");
  fn_int_void pixels_warp_active = (fn_int_void)GetProcAddress(mod, "remote_pixels_warp_active");
  fn_int_void pixels_imp_done_count = (fn_int_void)GetProcAddress(mod, "remote_pixels_import_done_count");
  fn_int_void pixels_imp_last_ok = (fn_int_void)GetProcAddress(mod, "remote_pixels_import_last_ok");
  fn_configure configure = (fn_configure)GetProcAddress(mod, "iv_remote_configure");
  fn_attach attach = (fn_attach)GetProcAddress(mod, "iv_remote_attach");
  fn_detach detach = (fn_detach)GetProcAddress(mod, "iv_remote_detach");
  fn_resize resize = (fn_resize)GetProcAddress(mod, "iv_remote_resize");
  fn_tick tick = (fn_tick)GetProcAddress(mod, "iv_remote_tick");
  fn_invalidate invalidate = (fn_invalidate)GetProcAddress(mod, "iv_remote_invalidate");
  fn_retire retire = (fn_retire)GetProcAddress(mod, "iv_remote_retire");
  fn_ops_report ops_report = (fn_ops_report)GetProcAddress(mod, "iv_remote_ops_report");

  CHECK(smoke_install && smoke_caps_mask && smoke_gpu3d_caps && pixels_start && pixels_select && pixels_last_ok &&
        pixels_warp_active && pixels_imp_done_count && pixels_imp_last_ok && configure && attach && detach && resize &&
        tick && invalidate && retire && ops_report);
  if (g_failed) {
    FreeLibrary(mod);
    return 1;
  }

  ID3D11Device *dev = NULL;
  ID3D11DeviceContext *ctx = NULL;
  HRESULT hr = create_d3d11_device(drv_type, &dev, &ctx);
  CHECK(SUCCEEDED(hr) && dev != NULL && ctx != NULL);
  if (FAILED(hr) || !dev || !ctx) {
    printf("FAIL: create_d3d11_device(%s) hr=0x%08lx\n", drv_name, (unsigned long)hr);
    FreeLibrary(mod);
    return 1;
  }

  D3D11_TEXTURE2D_DESC td;
  memset(&td, 0, sizeof(td));
  td.Width = SURF_W;
  td.Height = SURF_H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  ID3D11Texture2D *target = NULL;
  hr = dev->CreateTexture2D(&td, NULL, &target);
  CHECK(SUCCEEDED(hr) && target != NULL);
  if (FAILED(hr) || !target) {
    ctx->Release();
    dev->Release();
    FreeLibrary(mod);
    return 1;
  }

  D3D11_QUERY_DESC qd;
  memset(&qd, 0, sizeof(qd));
  qd.Query = D3D11_QUERY_EVENT;
  ID3D11Query *event_query = NULL;
  hr = dev->CreateQuery(&qd, &event_query);
  CHECK(SUCCEEDED(hr) && event_query != NULL);
  if (FAILED(hr) || !event_query) {
    target->Release();
    ctx->Release();
    dev->Release();
    FreeLibrary(mod);
    return 1;
  }

  const uint32_t full_caps = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT;
  iv_gpu_device gdev;
  memset(&gdev, 0, sizeof(gdev));
  gdev.struct_size = sizeof(gdev);
  gdev.abi_version = IV_WIRE_V2;
  gdev.capabilities = full_caps;
  gdev.backend = IV_GPU_D3D11;
  gdev.epoch = 1;
  gdev.native.d3d11.device = dev;
  gdev.native.d3d11.context = ctx;
  gdev.gpu3d_api = pion_gpu_host_api_v1();
  g_late_ended = CreateEventA(NULL, FALSE, FALSE, NULL);
  gdev.wake = on_late_ended;

  iv_gpu *gpu = NULL;
  CHECK(iv_gpu_create(&gdev, &gpu) == IV_OK && gpu != NULL);
  if (!gpu) {
    event_query->Release();
    target->Release();
    ctx->Release();
    dev->Release();
    FreeLibrary(mod);
    return 1;
  }

  uint32_t g3d_caps = iv_gpu_gpu3d_caps(gpu);
  CHECK((g3d_caps & IV_G3D_CAP_SUPPORTED) != 0);

  iv_remote_sink sink;
  memset(&sink, 0, sizeof(sink));
  sink.struct_size = sizeof(sink);
  sink.abi_version = IV_WIRE_V2;
  sink.wake = on_wake;
  sink.packet = on_packet;
  sink.capabilities = full_caps;
  sink.gpu3d_caps = g3d_caps;

  CHECK(configure(&sink, 1) == IV_OK);
  smoke_install();
  CHECK(smoke_caps_mask() == 0xF);
  CHECK((uint32_t)smoke_gpu3d_caps() == g3d_caps);

  pixels_start();
  int wid = attach(NULL, "pixels", 0);
  CHECK(wid > 0);
  CHECK(resize(wid, (double)SURF_W, (double)SURF_H, 1.0) == IV_OK);

  HostState hs;
  memset(&hs, 0, sizeof(hs));
  hs.dev = dev;
  hs.ctx = ctx;
  hs.target = target;
  hs.event_query = event_query;
  hs.gpu = gpu;
  hs.epoch = 1;
  hs.wid = wid;
  hs.tick = tick;
  hs.invalidate = invalidate;
  hs.retire = retire;
  hs.ops_report = ops_report;

  // Scenario 1: CustomShader (HLSL) -> ShaderTarget -> ui::shader_view
  uint64_t prev_applied = hs.max_applied;
  pixels_select(1, 0);
  if (pump_and_replay(&hs, 0, NULL)) {
    CHECK(pixels_last_ok() == 1);
    CHECK(hs.max_applied > prev_applied);
    std::vector<uint8_t> px;
    if (readback_bgra(dev, ctx, target, &px)) {
      const uint8_t *center = px_at(px, 40, 40);
      const uint8_t *tl = px_at(px, 12, 12);
      const uint8_t *br = px_at(px, 67, 67);
      const uint8_t *border = px_at(px, 2, 2);
      printf("scenario1(CustomShader): applied=%llu center=(%d,%d,%d,%d) border=(%d,%d,%d,%d)\n",
             (unsigned long long)hs.max_applied, center[2], center[1], center[0], center[3], border[2], border[1],
             border[0], border[3]);
      CHECK(near_rgba(center, 51, 204, 102, 255, 2));
      CHECK(near_rgba(tl, 51, 204, 102, 255, 2));
      CHECK(near_rgba(br, 51, 204, 102, 255, 2));
      CHECK(near_rgba(border, 40, 40, 40, 255, 2));
    }
  }

  // Scenario 2: Effect::warp (mesh deformation + blur + dim) on a Pion red/blue stage
  std::vector<uint8_t> base_px;
  pixels_select(2, 0);
  if (pump_and_replay(&hs, 0, NULL)) {
    CHECK(pixels_last_ok() == 1);
    if (readback_bgra(dev, ctx, target, &base_px)) {
      const uint8_t *lpx = px_at(base_px, 20, 40);
      const uint8_t *spx = px_at(base_px, 36, 40);
      const uint8_t *rpx = px_at(base_px, 60, 40);
      const uint8_t *border = px_at(base_px, 2, 2);
      int base_blend_px = 0;
      for (int x = 16; x <= 64; x++) {
        const uint8_t *bp = px_at(base_px, x, 40);
        if (is_red_blue_blend(bp)) base_blend_px++;
      }
      printf("scenario2(baseline): left=(%d,%d,%d) seamL=(%d,%d,%d) right=(%d,%d,%d) blend=%d border=(%d,%d,%d)\n",
             lpx[2], lpx[1], lpx[0], spx[2], spx[1], spx[0], rpx[2], rpx[1], rpx[0], base_blend_px, border[2],
             border[1], border[0]);
      CHECK(near_rgba(lpx, 240, 20, 20, 255, 2));
      CHECK(near_rgba(spx, 240, 20, 20, 255, 2));
      CHECK(near_rgba(rpx, 20, 20, 240, 255, 2));
      CHECK(base_blend_px == 0);
      CHECK(near_rgba(border, 40, 40, 40, 255, 2));
    }
  }

  prev_applied = hs.max_applied;
  pixels_select(2, 1);
  if (pump_and_replay(&hs, 0, NULL)) {
    CHECK(pixels_warp_active() == 1);
    CHECK(hs.max_applied > prev_applied);
    std::vector<uint8_t> warp_px;
    if (readback_bgra(dev, ctx, target, &warp_px) && !base_px.empty()) {
      int border_overflow = 0;
      int interior_changed = 0;
      double base_luma = 0.0;
      double warp_luma = 0.0;
      for (int y = 0; y < SURF_H; y++) {
        for (int x = 0; x < SURF_W; x++) {
          const uint8_t *wp = px_at(warp_px, x, y);
          const uint8_t *bp = px_at(base_px, x, y);
          int in_stage = (x >= STAGE_X && x < STAGE_X + STAGE_W && y >= STAGE_Y && y < STAGE_Y + STAGE_H);
          if (!in_stage) {
            if (!near_rgba(wp, 40, 40, 40, 255, 2)) border_overflow++;
          } else {
            int dr = iabs_val((int)wp[2] - (int)bp[2]);
            int dg = iabs_val((int)wp[1] - (int)bp[1]);
            int db = iabs_val((int)wp[0] - (int)bp[0]);
            if (dr > 10 || dg > 10 || db > 10) interior_changed++;
            base_luma += (double)bp[2] + (double)bp[1] + (double)bp[0];
            warp_luma += (double)wp[2] + (double)wp[1] + (double)wp[0];
          }
        }
      }
      const uint8_t *left_edge = px_at(warp_px, 14, 40);
      const uint8_t *right_edge = px_at(warp_px, 66, 40);
      const uint8_t *seam_l = px_at(warp_px, 36, 40);
      int x_mid = -1;
      int x_edge = -1;
      for (int x = 16; x <= 64; x++) {
        const uint8_t *mp = px_at(warp_px, x, 40);
        const uint8_t *ep = px_at(warp_px, x, 10);
        if (x_mid < 0 && mp[0] > mp[2]) x_mid = x;
        if (x_edge < 0 && ep[0] > ep[2]) x_edge = x;
      }
      int warp_blend_px = 0;
      if (x_mid >= 16 && x_mid <= 64) {
        for (int x = x_mid - 1; x >= 16 && is_red_blue_blend(px_at(warp_px, x, 40)); x--) warp_blend_px++;
        for (int x = x_mid; x <= 64 && is_red_blue_blend(px_at(warp_px, x, 40)); x++) warp_blend_px++;
      }
      double luma_ratio = base_luma > 0.0 ? (warp_luma / base_luma) : 0.0;
      printf("scenario2(Effect::warp): applied=%llu changed=%d overflow=%d luma=%.3f left=(%d,%d,%d) right=(%d,%d,%d) "
             "x_mid=%d x_edge=%d blend=%d seamL=(%d,%d,%d,%d)\n",
             (unsigned long long)hs.max_applied, interior_changed, border_overflow, luma_ratio, left_edge[2],
             left_edge[1], left_edge[0], right_edge[2], right_edge[1], right_edge[0], x_mid, x_edge, warp_blend_px,
             seam_l[2], seam_l[1], seam_l[0], seam_l[3]);
      CHECK(border_overflow == 0);
      CHECK(interior_changed > 1000);
      CHECK(luma_ratio < 0.85 && luma_ratio > 0.55);
      CHECK((int)left_edge[2] > (int)left_edge[0] + 80);
      CHECK((int)right_edge[0] > (int)right_edge[2] + 80);
      CHECK(x_mid >= 16 && x_mid <= 36);
      CHECK(x_edge >= 38);
      CHECK(x_edge - x_mid >= 5);
      CHECK(warp_blend_px >= 2);
      CHECK((int)seam_l[0] > (int)seam_l[2] + 60);
    }
  }

  // Scenario 3: ui::texture_import_to_target -> CustomShader (R<->B swap) -> ui::shader_view
  ID3D11Texture2D *imp_tex = create_solid_bgra_tex(dev, STAGE_W, STAGE_H, 220, 40, 180, 255);
  if (imp_tex) {
    prev_applied = hs.max_applied;
    pixels_select(3, 91);
    if (pump_and_replay(&hs, 91, imp_tex)) {
      CHECK(pixels_last_ok() == 1);
      CHECK(hs.max_applied > prev_applied);
      CHECK(pixels_imp_done_count() == 1);
      CHECK(pixels_imp_last_ok() == 1);
      std::vector<uint8_t> px;
      if (readback_bgra(dev, ctx, target, &px)) {
        const uint8_t *center = px_at(px, 40, 40);
        const uint8_t *tl = px_at(px, 16, 16);
        const uint8_t *br = px_at(px, 64, 64);
        const uint8_t *border = px_at(px, 2, 2);
        printf("scenario3(Import+Swap): applied=%llu done=%d last_ok=%d center=(%d,%d,%d,%d) border=(%d,%d,%d,%d)\n",
               (unsigned long long)hs.max_applied, pixels_imp_done_count(), pixels_imp_last_ok(), center[2], center[1],
               center[0], center[3], border[2], border[1], border[0], border[3]);
        CHECK(near_rgba(center, 180, 40, 220, 255, 2));
        CHECK(near_rgba(tl, 180, 40, 220, 255, 2));
        CHECK(near_rgba(br, 180, 40, 220, 255, 2));
        CHECK(near_rgba(border, 40, 40, 40, 255, 2));
      }
    }
    imp_tex->Release();
  }

  // Scenario 4: host_gpu3d 3D pass (depth test: near yellow occludes later wider far cyan) -> ShaderTarget -> ui::shader_view
  prev_applied = hs.max_applied;
  pixels_select(4, 0);
  if (pump_and_replay(&hs, 0, NULL)) {
    CHECK(pixels_last_ok() == 1);  // accepted, though its pipeline is still to be compiled
    CHECK((g3d_caps & IV_G3D_CAP_LATE_PIPELINES) != 0);
    ULONGLONG until = GetTickCount64() + 60000;
    while (consume_report(&hs), hs.ready == 0) {
      ULONGLONG now = GetTickCount64();
      if (now >= until || WaitForSingleObject(g_late_ended, (DWORD)(until - now)) != WAIT_OBJECT_0) break;
    }
    CHECK(hs.ready == 1);
    prev_applied = hs.max_applied;
    CHECK(pump_and_replay(&hs, 0, NULL));  // drawn in the next frame, the app calling nothing
    CHECK(hs.max_applied > prev_applied);
    std::vector<uint8_t> px;
    if (readback_bgra(dev, ctx, target, &px)) {
      const uint8_t *center = px_at(px, 40, 40);
      const uint8_t *far_top = px_at(px, 40, 18);
      const uint8_t *far_bot = px_at(px, 40, 60);
      const uint8_t *c_tl = px_at(px, 10, 10);
      const uint8_t *c_tr = px_at(px, 69, 10);
      const uint8_t *c_bl = px_at(px, 10, 69);
      const uint8_t *c_br = px_at(px, 69, 69);
      const uint8_t *border = px_at(px, 2, 2);
      printf("scenario4(Gpu3d): applied=%llu near=(%d,%d,%d,%d) farTop=(%d,%d,%d,%d) farBot=(%d,%d,%d,%d) "
             "corner=(%d,%d,%d,%d) border=(%d,%d,%d,%d)\n",
             (unsigned long long)hs.max_applied, center[2], center[1], center[0], center[3], far_top[2], far_top[1],
             far_top[0], far_top[3], far_bot[2], far_bot[1], far_bot[0], far_bot[3], c_tl[2], c_tl[1], c_tl[0],
             c_tl[3], border[2], border[1], border[0], border[3]);
      CHECK(near_rgba(center, 255, 230, 26, 255, 2));
      CHECK(near_rgba(far_top, 26, 230, 230, 255, 2));
      CHECK(near_rgba(far_bot, 26, 230, 230, 255, 2));
      CHECK(near_rgba(c_tl, 13, 26, 51, 255, 2));
      CHECK(near_rgba(c_tr, 13, 26, 51, 255, 2));
      CHECK(near_rgba(c_bl, 13, 26, 51, 255, 2));
      CHECK(near_rgba(c_br, 13, 26, 51, 255, 2));
      CHECK(near_rgba(border, 40, 40, 40, 255, 2));
    }
  }

  detach(wid);
  CHECK(iv_gpu_destroy(gpu) == IV_OK);
  ctx->ClearState();
  ctx->Flush();
  event_query->Release();
  target->Release();
  ctx->Release();
  dev->Release();
  FreeLibrary(mod);

  if (g_failed) {
    printf("remote_pixels_win: FAILED (%d/%d checks failed, driver=%s)\n", g_failed, g_checks, drv_name);
    return 1;
  }
  printf("remote_pixels_win: ok (driver=%s, checks=%d, packets=%d, wakes=%d, applied=%llu)\n", drv_name, g_checks,
         g_total_packets, g_wake_count.load(std::memory_order_relaxed), (unsigned long long)hs.max_applied);
  return 0;
}
