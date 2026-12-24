// Regression tests for Windows compositor-backed desktop backdrop mesh warp (`win_backdrop_warp.h`).
// Compiled with zero static GPU/DComp/WinRT imports (verified via `dumpbin /imports` in CI).
#define INVAR_WIN_BW_TESTING

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <map>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include "win_capture_owner.h"

struct TestHostWindow {
  HWND hwnd = nullptr;
  DWORD tid = 0;
};
static std::map<int32_t, TestHostWindow> g_test_windows;

static HWND mb_bw_host_window(int32_t wid, DWORD *out_tid) {
  if (out_tid) *out_tid = 0;
  auto it = g_test_windows.find(wid);
  if (it == g_test_windows.end() || !it->second.hwnd) return nullptr;
  if (!mb_win_capture_owner_still_valid(it->second.hwnd, it->second.tid)) return nullptr;
  if (out_tid) *out_tid = it->second.tid;
  return it->second.hwnd;
}

#include "win_backdrop_warp.h"

static int g_checks = 0;
static int g_failed = 0;

#define CHECK(expr)                                                               \
  do {                                                                            \
    g_checks++;                                                                   \
    if (!(expr)) {                                                                \
      g_failed++;                                                                 \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);             \
    }                                                                             \
  } while (0)

static void reset_test_hooks() {
  mb_win_bw::g_test.mock_worker = false;
  mb_win_bw::g_test.force_supported = false;
  mb_win_bw::g_test.fail_owner_excl = false;
  mb_win_bw::g_test.fail_affinity_query = false;
  mb_win_bw::g_test.fail_worker_init = false;
  mb_win_bw::g_test.mock_empty_frames_forever = false;
  mb_win_bw::g_test.inject_failure.store(mb_win_bw::TEST_FAIL_NONE, std::memory_order_release);
  mb_win_bw::g_test.first_frame_empty_polls.store(0, std::memory_order_release);
  mb_win_bw::g_test.first_frame_timeout_ms = 1500;
  mb_win_bw::g_test.mock_first_frame_delay_ms = 0;
  mb_win_bw::g_test.init_wait_ms = 2500;
  mb_win_bw::g_test.close_wait_ms = 5000;
  mb_win_bw::g_test.worker_exit_delay_ms = 0;
  mb_win_bw::g_test.mock_closed_ev.reset();
  mb_win_bw::g_test.mock_worker_exited_ev.reset();
}

static void register_test_window(int32_t wid, HWND hwnd) {
  DWORD tid = 0;
  if (hwnd && mb_win_capture_owner_validate(hwnd, &tid)) {
    g_test_windows[wid] = {hwnd, tid};
  } else {
    g_test_windows.erase(wid);
  }
}

static bool wait_for_live_slots(int target, DWORD timeout_ms) {
  ULONGLONG deadline = GetTickCount64() + timeout_ms;
  while (GetTickCount64() < deadline) {
    if (mb_win_bw::g_test.live_slots.load(std::memory_order_acquire) == target) return true;
    Sleep(5);
  }
  return mb_win_bw::g_test.live_slots.load(std::memory_order_acquire) == target;
}

// 1. Offscreen D3D11 pixel verification of all 5 baked DXBC shaders (hardware or WARP fallback).
static void test_baked_shaders_offscreen() {
  CHECK(mb_win_bw::ensure_dyn_api());
  if (!mb_win_bw::g_dyn.D3D11CreateDevice) return;

  mb_win_bw::ComPtr<ID3D11Device> dev;
  mb_win_bw::ComPtr<ID3D11DeviceContext> ctx;
  D3D_FEATURE_LEVEL fls[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                             D3D_FEATURE_LEVEL_10_0};
  HRESULT hr = mb_win_bw::g_dyn.D3D11CreateDevice(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 4,
      D3D11_SDK_VERSION, &dev, nullptr, &ctx);
  if (FAILED(hr)) {
    hr = mb_win_bw::g_dyn.D3D11CreateDevice(
        nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fls, 4,
        D3D11_SDK_VERSION, &dev, nullptr, &ctx);
  }
  CHECK(SUCCEEDED(hr) && dev && ctx);
  if (FAILED(hr) || !dev || !ctx) return;

  mb_win_bw::ComPtr<ID3D11VertexShader> fs_vs, warp_vs;
  mb_win_bw::ComPtr<ID3D11PixelShader> copy_ps, blur_ps, warp_ps;
  mb_win_bw::ComPtr<ID3D11InputLayout> layout;
  D3D11_INPUT_ELEMENT_DESC ied[2] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
  };
  CHECK(SUCCEEDED(dev->CreateVertexShader(bw_fs_vs_dxbc, sizeof(bw_fs_vs_dxbc), nullptr, &fs_vs)));
  CHECK(SUCCEEDED(dev->CreatePixelShader(bw_copy_ps_dxbc, sizeof(bw_copy_ps_dxbc), nullptr, &copy_ps)));
  CHECK(SUCCEEDED(dev->CreatePixelShader(bw_blur_ps_dxbc, sizeof(bw_blur_ps_dxbc), nullptr, &blur_ps)));
  CHECK(SUCCEEDED(dev->CreateVertexShader(bw_warp_vs_dxbc, sizeof(bw_warp_vs_dxbc), nullptr, &warp_vs)));
  CHECK(SUCCEEDED(dev->CreatePixelShader(bw_warp_ps_dxbc, sizeof(bw_warp_ps_dxbc), nullptr, &warp_ps)));
  CHECK(SUCCEEDED(dev->CreateInputLayout(ied, 2, bw_warp_vs_dxbc, sizeof(bw_warp_vs_dxbc), &layout)));

  const int W = 64, H = 64;
  std::vector<float> src_px(static_cast<size_t>(W) * static_cast<size_t>(H) * 4, 0.0f);
  for (int y = 0; y < H; ++y) {
    for (int x = 0; x < W; ++x) {
      float *p = &src_px[(static_cast<size_t>(y) * static_cast<size_t>(W) + static_cast<size_t>(x)) * 4];
      if (x < W / 2) {
        p[0] = 3.45f;
        p[1] = 0.0f;
        p[2] = 0.0f;
        p[3] = 1.0f;
      } else {
        p[0] = 0.0f;
        p[1] = 0.0f;
        p[2] = 3.45f;
        p[3] = 1.0f;
      }
    }
  }
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init = {src_px.data(), static_cast<UINT>(W * 16), 0};
  mb_win_bw::ComPtr<ID3D11Texture2D> hdr_tex;
  mb_win_bw::ComPtr<ID3D11ShaderResourceView> hdr_srv;
  CHECK(SUCCEEDED(dev->CreateTexture2D(&td, &init, &hdr_tex)));
  CHECK(SUCCEEDED(dev->CreateShaderResourceView(hdr_tex.Get(), nullptr, &hdr_srv)));

  mb_win_bw::RtTex rt_copy, rt_blur, rt_out;
  CHECK(mb_win_bw::create_rt_tex(dev.Get(), W, H, rt_copy));
  CHECK(mb_win_bw::create_rt_tex(dev.Get(), W, H, rt_blur));
  CHECK(mb_win_bw::create_rt_tex(dev.Get(), W, H, rt_out));

  D3D11_SAMPLER_DESC sd = {};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  mb_win_bw::ComPtr<ID3D11SamplerState> samp;
  CHECK(SUCCEEDED(dev->CreateSamplerState(&sd, &samp)));

  D3D11_RASTERIZER_DESC rsd = {};
  rsd.FillMode = D3D11_FILL_SOLID;
  rsd.CullMode = D3D11_CULL_NONE;
  rsd.DepthClipEnable = TRUE;
  mb_win_bw::ComPtr<ID3D11RasterizerState> rs_none;
  CHECK(SUCCEEDED(dev->CreateRasterizerState(&rsd, &rs_none)));

  auto make_cb = [&](UINT sz, const void *data) {
    D3D11_BUFFER_DESC bd = {};
    bd.ByteWidth = sz;
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA d = {data, 0, 0};
    mb_win_bw::ComPtr<ID3D11Buffer> b;
    dev->CreateBuffer(&bd, &d, &b);
    return b;
  };

  float gain_cb[4] = {1.0f / 3.45f, 0, 0, 0};
  auto cb_copy = make_cb(16, gain_cb);
  D3D11_VIEWPORT vp = {0, 0, static_cast<float>(W), static_cast<float>(H), 0, 1};
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(rs_none.Get());
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->OMSetRenderTargets(1, rt_copy.rtv.GetAddressOf(), nullptr);
  ctx->VSSetShader(fs_vs.Get(), nullptr, 0);
  ctx->PSSetShader(copy_ps.Get(), nullptr, 0);
  ctx->PSSetSamplers(0, 1, samp.GetAddressOf());
  ctx->PSSetConstantBuffers(0, 1, cb_copy.GetAddressOf());
  ctx->PSSetShaderResources(0, 1, hdr_srv.GetAddressOf());
  ctx->Draw(3, 0);
  ID3D11ShaderResourceView *null_srv = nullptr;
  ctx->PSSetShaderResources(0, 1, &null_srv);

  mb_win_bw::BlurCB bcb;
  mb_win_bw::compute_gaussian_9tap(2.0f, &bcb, 1.0f / static_cast<float>(W), 0.0f);
  auto cb_blur = make_cb(sizeof(bcb), &bcb);
  ctx->OMSetRenderTargets(1, rt_blur.rtv.GetAddressOf(), nullptr);
  ctx->PSSetShader(blur_ps.Get(), nullptr, 0);
  ctx->PSSetConstantBuffers(0, 1, cb_blur.GetAddressOf());
  ctx->PSSetShaderResources(0, 1, rt_copy.srv.GetAddressOf());
  ctx->Draw(3, 0);
  ctx->PSSetShaderResources(0, 1, &null_srv);

  mb_win_bw::WarpVertex quad[6] = {
      {-1, 1, 1, 0}, {1, 1, 0, 0}, {-1, -1, 1, 1},
      {1, 1, 0, 0},  {1, -1, 0, 1}, {-1, -1, 1, 1},
  };
  D3D11_BUFFER_DESC vbd = {};
  vbd.ByteWidth = sizeof(quad);
  vbd.Usage = D3D11_USAGE_IMMUTABLE;
  vbd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA vinit = {quad, 0, 0};
  mb_win_bw::ComPtr<ID3D11Buffer> vb;
  CHECK(SUCCEEDED(dev->CreateBuffer(&vbd, &vinit, &vb)));
  mb_win_bw::WarpCB wcb = {};
  wcb.params[0] = 0.0f;
  wcb.params[1] = 0.5f;
  wcb.params[2] = 0.0f;
  wcb.rgb_b[2] = 0.5f / static_cast<float>(W);
  wcb.rgb_b[3] = 0.5f / static_cast<float>(H);
  auto cb_warp = make_cb(sizeof(wcb), &wcb);
  UINT stride = sizeof(mb_win_bw::WarpVertex), off = 0;
  ctx->OMSetRenderTargets(1, rt_out.rtv.GetAddressOf(), nullptr);
  ctx->IASetInputLayout(layout.Get());
  ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off);
  ctx->VSSetShader(warp_vs.Get(), nullptr, 0);
  ctx->PSSetShader(warp_ps.Get(), nullptr, 0);
  ctx->PSSetConstantBuffers(0, 1, cb_warp.GetAddressOf());
  ctx->PSSetShaderResources(0, 1, rt_blur.srv.GetAddressOf());
  ctx->Draw(6, 0);
  ctx->PSSetShaderResources(0, 1, &null_srv);

  D3D11_TEXTURE2D_DESC std_desc = {};
  std_desc.Width = W;
  std_desc.Height = H;
  std_desc.MipLevels = 1;
  std_desc.ArraySize = 1;
  std_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  std_desc.SampleDesc.Count = 1;
  std_desc.Usage = D3D11_USAGE_STAGING;
  std_desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  mb_win_bw::ComPtr<ID3D11Texture2D> stag;
  CHECK(SUCCEEDED(dev->CreateTexture2D(&std_desc, nullptr, &stag)));
  ctx->CopyResource(stag.Get(), rt_out.tex.Get());
  D3D11_MAPPED_SUBRESOURCE ms = {};
  CHECK(SUCCEEDED(ctx->Map(stag.Get(), 0, D3D11_MAP_READ, 0, &ms)));
  const uint8_t *rows = static_cast<const uint8_t *>(ms.pData);
  const uint8_t *pl = rows + 32 * ms.RowPitch + 8 * 4;
  const uint8_t *pr = rows + 32 * ms.RowPitch + 56 * 4;
  const uint8_t *pm = rows + 32 * ms.RowPitch + 32 * 4;
  CHECK(abs(static_cast<int>(pl[0]) - 128) <= 2 && pl[2] == 0 && abs(static_cast<int>(pl[3]) - 128) <= 2);
  CHECK(abs(static_cast<int>(pr[2]) - 128) <= 2 && pr[0] == 0 && abs(static_cast<int>(pr[3]) - 128) <= 2);
  CHECK(pm[0] > 20 && pm[2] > 20);
  ctx->Unmap(stag.Get(), 0);
}

// 2. Contract, owner exclusion refcounting, mid-animation stop, Closed invalidation, and timeout safety.
static void test_lifecycle_and_contracts(HWND anchor_hwnd, HWND below_hwnd, HWND topmost_hwnd) {
  reset_test_hooks();
  mb_win_bw::g_test.mock_worker = true;
  mb_win_bw::g_test.force_supported = true;

  g_test_windows.clear();
  register_test_window(1, anchor_hwnd);
  register_test_window(2, below_hwnd);
  register_test_window(3, topmost_hwnd);

  // 2a. Invalid grid / unregistered at_window / unregistered below_wid fail closed.
  CHECK(mb_backdrop_warp_open_fullscreen(1, 0, 8, -1, 0.5) == 0);
  CHECK(mb_backdrop_warp_open_fullscreen(1, 257, 8, -1, 0.5) == 0);
  CHECK(mb_backdrop_warp_open_fullscreen(99, 8, 6, -1, 0.5) == 0);
  CHECK(mb_backdrop_warp_open_fullscreen(1, 8, 6, 99, 0.5) == 0);
  CHECK(mb_win_bw::g_test.live_slots.load() == 0);

  // 2b. below_wid < 0 uses topmost without excluding anchor; below_wid >= 0 matches below's topmost bit.
  int32_t h_top = mb_backdrop_warp_open_fullscreen(1, 4, 4, -1, 0.5);
  CHECK(h_top > 0);
  {
    auto s = mb_win_bw::find_slot_copy(h_top);
    CHECK(s && s->want_topmost == true && s->below_hwnd == nullptr);
    CHECK(mb_win_bw::test_owner_excl_refcount(anchor_hwnd) == 0);
  }
  mb_backdrop_warp_close(h_top);
  CHECK(wait_for_live_slots(0, 1000));

  int32_t h_non_top = mb_backdrop_warp_open_fullscreen(1, 4, 4, 2, 0.5);
  CHECK(h_non_top > 0);
  {
    auto s = mb_win_bw::find_slot_copy(h_non_top);
    CHECK(s && s->want_topmost == false && s->below_hwnd == below_hwnd);
  }
  mb_backdrop_warp_close(h_non_top);
  CHECK(wait_for_live_slots(0, 1000));

  int32_t h_tm = mb_backdrop_warp_open_fullscreen(1, 4, 4, 3, 0.5);
  CHECK(h_tm > 0);
  {
    auto s = mb_win_bw::find_slot_copy(h_tm);
    CHECK(s && s->want_topmost == true && s->below_hwnd == topmost_hwnd);
  }
  mb_backdrop_warp_close(h_tm);
  CHECK(wait_for_live_slots(0, 1000));

  // 2c. Failed owner exclusion fails closed before launching worker.
  SetWindowDisplayAffinity(below_hwnd, WDA_NONE);
  mb_win_bw::g_test.fail_owner_excl = true;
  CHECK(mb_backdrop_warp_open_fullscreen(1, 4, 4, 2, 0.5) == 0);
  mb_win_bw::g_test.fail_owner_excl = false;
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
  CHECK(mb_win_bw::g_test.live_slots.load() == 0);

  // 2d. Dual-warp owner exclusion refcounting: closing A must NOT restore affinity while B is active.
  SetWindowDisplayAffinity(below_hwnd, WDA_NONE);
  int32_t ha = mb_backdrop_warp_open_fullscreen(1, 4, 4, 2, 0.5);
  int32_t hb = mb_backdrop_warp_open_fullscreen(1, 4, 4, 2, 0.5);
  CHECK(ha > 0 && hb > 0 && ha != hb);
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 2);
  DWORD aff = WDA_NONE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_EXCLUDEFROMCAPTURE);
  mb_backdrop_warp_close(ha);
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 1);
  aff = WDA_NONE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_EXCLUDEFROMCAPTURE);
  mb_backdrop_warp_close(hb);
  CHECK(wait_for_live_slots(0, 1000));
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
  aff = WDA_EXCLUDEFROMCAPTURE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_NONE);

  // 2e. Pre-existing WDA_EXCLUDEFROMCAPTURE is preserved on close.
  CHECK(SetWindowDisplayAffinity(below_hwnd, WDA_EXCLUDEFROMCAPTURE) != 0);
  int32_t hpre = mb_backdrop_warp_open_fullscreen(1, 4, 4, 2, 0.5);
  CHECK(hpre > 0);
  mb_backdrop_warp_close(hpre);
  CHECK(wait_for_live_slots(0, 1000));
  aff = WDA_NONE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_EXCLUDEFROMCAPTURE);
  SetWindowDisplayAffinity(below_hwnd, WDA_NONE);

  // 2f. External mid-stream affinity change (to WDA_MONITOR) is preserved on close.
  int32_t hext = mb_backdrop_warp_open_fullscreen(1, 4, 4, 2, 0.5);
  CHECK(hext > 0);
  CHECK(SetWindowDisplayAffinity(below_hwnd, WDA_MONITOR) != 0);
  mb_backdrop_warp_close(hext);
  CHECK(wait_for_live_slots(0, 1000));
  aff = WDA_NONE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_MONITOR);
  SetWindowDisplayAffinity(below_hwnd, WDA_NONE);

  // 2f2. Two-warp + mid-stream external affinity mutation: opening B after external WDA_MONITOR
  // updates prev_affinity so closing both A and B restores WDA_MONITOR (not stale WDA_NONE).
  int32_t hext_a = mb_backdrop_warp_open_fullscreen(1, 4, 4, 2, 0.5);
  CHECK(hext_a > 0);
  CHECK(SetWindowDisplayAffinity(below_hwnd, WDA_MONITOR) != 0);
  int32_t hext_b = mb_backdrop_warp_open_fullscreen(1, 4, 4, 2, 0.5);
  CHECK(hext_b > 0);
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 2);
  aff = WDA_NONE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_EXCLUDEFROMCAPTURE);
  mb_backdrop_warp_close(hext_a);
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 1);
  aff = WDA_NONE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_EXCLUDEFROMCAPTURE);
  mb_backdrop_warp_close(hext_b);
  CHECK(wait_for_live_slots(0, 1000));
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
  aff = WDA_NONE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_MONITOR);
  SetWindowDisplayAffinity(below_hwnd, WDA_NONE);

  // 2g. Failed GetWindowDisplayAffinity query on release still restores previous affinity (WDA_NONE).
  mb_win_bw::g_test.fail_affinity_query = true;
  int32_t hfq = mb_backdrop_warp_open_fullscreen(1, 4, 4, 2, 0.5);
  CHECK(hfq > 0);
  mb_backdrop_warp_close(hfq);
  mb_win_bw::g_test.fail_affinity_query = false;
  CHECK(wait_for_live_slots(0, 1000));
  aff = WDA_EXCLUDEFROMCAPTURE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_NONE);

  // 2h. Mid-animation stop() freezes current interpolated state (never snaps back to old static frame).
  int32_t hstop = mb_backdrop_warp_open_fullscreen(1, 2, 2, 2, 0.5);
  CHECK(hstop > 0);
  size_t n_uv = (2 + 1) * (2 + 1) * 2;
  std::vector<float> old_uv(n_uv, 0.0f);
  CHECK(mb_backdrop_warp_set_frame(hstop, 2, 2, old_uv.data(), 0.0, 0.0, 0.05) == 1);
  std::vector<float> anim_uv(n_uv * 2);
  for (size_t i = 0; i < n_uv; ++i) {
    anim_uv[i] = 0.2f;
    anim_uv[n_uv + i] = 0.8f;
  }
  double anim_bdo[6] = {2.0, 0.1, 0.2, 12.0, 0.9, 1.0};
  double anim_rgb[12] = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 10.0, 0.0, 0.0, 0.0, -10.0, 0.0};
  CHECK(mb_backdrop_warp_play_rgb(hstop, 2, 2, 2, anim_uv.data(), anim_bdo, anim_rgb, 300.0) == 1);
  // Wait for worker to start playback and advance partially through the 300 ms animation.
  {
    auto s = mb_win_bw::find_slot_copy(hstop);
    CHECK(s != nullptr);
    ULONGLONG dl = GetTickCount64() + 500;
    bool started = false;
    while (GetTickCount64() < dl) {
      AcquireSRWLockShared(&s->lock);
      started = s->play_started;
      ReleaseSRWLockShared(&s->lock);
      if (started) break;
      Sleep(5);
    }
    CHECK(started);
    Sleep(90);
    mb_backdrop_warp_stop(hstop);
    AcquireSRWLockShared(&s->lock);
    CHECK(!s->playing);
    CHECK(s->has_static_frame);
    CHECK(s->static_frame.uvs.size() == n_uv);
    CHECK(s->static_frame.uvs[0] > 0.22f && s->static_frame.uvs[0] < 0.78f);
    CHECK(s->static_frame.blur > 2.5 && s->static_frame.blur < 11.5);
    CHECK(s->static_frame.dim > 0.12 && s->static_frame.dim < 0.88);
    CHECK(s->static_frame.opacity > 0.22 && s->static_frame.opacity < 0.98);
    CHECK(s->static_frame.has_rgb && s->static_frame.rgb[0] > 0.5 && s->static_frame.rgb[0] < 9.5);
    ReleaseSRWLockShared(&s->lock);
  }
  mb_backdrop_warp_close(hstop);
  CHECK(wait_for_live_slots(0, 1000));

  // 2i. WGC Closed invalidates handle (subsequent set_frame/play return 0) and restores owner affinity.
  mb_win_bw::g_test.mock_closed_ev = std::make_shared<mb_win_bw::EventHandle>(true, false);
  mb_win_bw::g_test.mock_worker_exited_ev = std::make_shared<mb_win_bw::EventHandle>(true, false);
  int32_t hcl = mb_backdrop_warp_open_fullscreen(1, 2, 2, 2, 0.5);
  CHECK(hcl > 0);
  CHECK(mb_backdrop_warp_set_frame(hcl, 2, 2, old_uv.data(), 0.0, 0.0, 0.5) == 1);
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 1);
  mb_win_bw::g_test.mock_closed_ev->signal();
  CHECK(WaitForSingleObject(mb_win_bw::g_test.mock_worker_exited_ev->h, 1000) == WAIT_OBJECT_0);
  CHECK(wait_for_live_slots(0, 1000));
  CHECK(mb_backdrop_warp_set_frame(hcl, 2, 2, old_uv.data(), 0.0, 0.0, 0.5) == 0);
  CHECK(mb_backdrop_warp_play(hcl, 2, 2, 2, anim_uv.data(), anim_bdo, 100.0) == 0);
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
  aff = WDA_EXCLUDEFROMCAPTURE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_NONE);
  mb_backdrop_warp_close(hcl);
  mb_win_bw::g_test.mock_closed_ev.reset();
  mb_win_bw::g_test.mock_worker_exited_ev.reset();

  // 2j. P0: Thread wait timeout does NOT free Slot, close live events, or prematurely restore affinity.
  mb_win_bw::g_test.close_wait_ms = 20;
  mb_win_bw::g_test.worker_exit_delay_ms = 180;
  mb_win_bw::g_test.mock_worker_exited_ev = std::make_shared<mb_win_bw::EventHandle>(true, false);
  int32_t hto = mb_backdrop_warp_open_fullscreen(1, 2, 2, 2, 0.5);
  CHECK(hto > 0);
  CHECK(mb_win_bw::g_test.live_slots.load() == 1);
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 1);
  mb_backdrop_warp_close(hto);
  // Immediately after timeout: public handle is revoked, but worker still owns Slot and owner exclusion.
  CHECK(mb_backdrop_warp_set_frame(hto, 2, 2, old_uv.data(), 0.0, 0.0, 0.5) == 0);
  CHECK(mb_win_bw::g_test.live_slots.load() == 1);
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 1);
  aff = WDA_NONE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_EXCLUDEFROMCAPTURE);
  // Once worker finishes exit delay: Slot destroys and owner affinity restores cleanly.
  CHECK(WaitForSingleObject(mb_win_bw::g_test.mock_worker_exited_ev->h, 1500) == WAIT_OBJECT_0);
  CHECK(wait_for_live_slots(0, 1000));
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
  aff = WDA_EXCLUDEFROMCAPTURE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_NONE);
  reset_test_hooks();
  mb_win_bw::g_test.mock_worker = true;
  mb_win_bw::g_test.force_supported = true;

  // 2k. Worker init failure cleans up Slot and restores owner exclusion.
  mb_win_bw::g_test.fail_worker_init = true;
  CHECK(mb_backdrop_warp_open_fullscreen(1, 2, 2, 2, 0.5) == 0);
  mb_win_bw::g_test.fail_worker_init = false;
  CHECK(wait_for_live_slots(0, 1000));
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
  aff = WDA_EXCLUDEFROMCAPTURE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_NONE);

  // 2l. close_for_window(wid) closes warps referencing either at_window or below_wid.
  int32_t hw1 = mb_backdrop_warp_open_fullscreen(1, 2, 2, 2, 0.5);
  CHECK(hw1 > 0);
  mb_backdrop_warp_close_for_window(2);
  CHECK(wait_for_live_slots(0, 1000));
  CHECK(mb_backdrop_warp_set_frame(hw1, 2, 2, old_uv.data(), 0.0, 0.0, 0.5) == 0);
  CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);

  // 2m. Grid-mismatch rejects BEFORE reading src_uvs / bdo / rgb_offsets (zero OOB read).
  {
    int32_t hgm = mb_backdrop_warp_open_fullscreen(1, 2, 2, 2, 0.5);
    CHECK(hgm > 0);
    float tiny_uv[1] = {0.5f};
    double tiny_bdo[3] = {0.0, 0.0, 0.5};
    CHECK(mb_backdrop_warp_set_frame(hgm, 16, 16, tiny_uv, 0.0, 0.0, 0.5) == 0);
    CHECK(mb_backdrop_warp_set_frame_rgb(hgm, 3, 2, tiny_uv, 0.0, 0.0, 0.5, nullptr) == 0);
    CHECK(mb_backdrop_warp_play(hgm, 16, 16, 2, tiny_uv, tiny_bdo, 100.0) == 0);
    CHECK(mb_backdrop_warp_play_rgb(hgm, 2, 3, 2, tiny_uv, tiny_bdo, nullptr, 100.0) == 0);
    CHECK(mb_backdrop_warp_set_frame(99999, 16, 16, tiny_uv, 0.0, 0.0, 0.5) == 0);
    mb_backdrop_warp_close(hgm);
    CHECK(wait_for_live_slots(0, 1000));
  }

  // 2n. Shared failure cleanup path for TryGetNextFrame / size-change / Present errors.
  for (int kind = mb_win_bw::TEST_FAIL_TRY_GET_NEXT_FRAME; kind <= mb_win_bw::TEST_FAIL_PRESENT; ++kind) {
    mb_win_bw::g_test.mock_worker_exited_ev = std::make_shared<mb_win_bw::EventHandle>(true, false);
    int32_t hf = mb_backdrop_warp_open_fullscreen(1, 2, 2, 2, 0.5);
    CHECK(hf > 0);
    CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 1);
    mb_win_bw::g_test.inject_failure.store(kind, std::memory_order_release);
    {
      auto s = mb_win_bw::find_slot_copy(hf);
      if (s && s->wake_ev) s->wake_ev->signal();
    }
    CHECK(WaitForSingleObject(mb_win_bw::g_test.mock_worker_exited_ev->h, 1000) == WAIT_OBJECT_0);
    CHECK(wait_for_live_slots(0, 1000));
    CHECK(mb_backdrop_warp_set_frame(hf, 2, 2, old_uv.data(), 0.0, 0.0, 0.5) == 0);
    CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
    aff = WDA_EXCLUDEFROMCAPTURE;
    CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_NONE);
    mb_backdrop_warp_close(hf);
    mb_win_bw::g_test.mock_worker_exited_ev.reset();
  }

  // 2o. Destroying anchor HWND without detach invalidates the warp and restores below affinity.
  {
    HINSTANCE inst = GetModuleHandleW(nullptr);
    HWND temp_anchor = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
                                       L"InvarWinBackdropWarpTestHostCls", L"temp_anchor", WS_POPUP,
                                       30, 30, 120, 100, nullptr, nullptr, inst, nullptr);
    CHECK(temp_anchor != nullptr);
    if (temp_anchor) {
      register_test_window(4, temp_anchor);
      mb_win_bw::g_test.mock_worker_exited_ev = std::make_shared<mb_win_bw::EventHandle>(true, false);
      int32_t ha_dead = mb_backdrop_warp_open_fullscreen(4, 2, 2, 2, 0.5);
      CHECK(ha_dead > 0);
      CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 1);
      DestroyWindow(temp_anchor);
      CHECK(WaitForSingleObject(mb_win_bw::g_test.mock_worker_exited_ev->h, 1000) == WAIT_OBJECT_0);
      CHECK(wait_for_live_slots(0, 1000));
      CHECK(mb_backdrop_warp_set_frame(ha_dead, 2, 2, old_uv.data(), 0.0, 0.0, 0.5) == 0);
      CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
      aff = WDA_EXCLUDEFROMCAPTURE;
      CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_NONE);
      mb_backdrop_warp_close(ha_dead);
      g_test_windows.erase(4);
      mb_win_bw::g_test.mock_worker_exited_ev.reset();
    }
  }

  // 2p. P1: Delayed first frame (within first_frame_timeout_ms) waits and succeeds cleanly.
  {
    mb_win_bw::g_test.first_frame_timeout_ms = 500;
    mb_win_bw::g_test.mock_first_frame_delay_ms = 60;
    ULONGLONG t0 = GetTickCount64();
    int32_t hdel = mb_backdrop_warp_open_fullscreen(1, 2, 2, 2, 0.5);
    ULONGLONG dt = GetTickCount64() - t0;
    CHECK(hdel > 0);
    CHECK(dt >= 40);
    CHECK(mb_backdrop_warp_set_frame(hdel, 2, 2, old_uv.data(), 0.0, 0.0, 0.5) == 1);
    mb_backdrop_warp_close(hdel);
    CHECK(wait_for_live_slots(0, 1000));
    CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
    aff = WDA_EXCLUDEFROMCAPTURE;
    CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_NONE);
    mb_win_bw::g_test.mock_first_frame_delay_ms = 0;
  }

  // 2q. P1: Persistent empty frames fail closed on first_frame_timeout_ms without publishing
  //     a handle, and restore owner capture affinity.
  {
    mb_win_bw::g_test.first_frame_timeout_ms = 100;
    mb_win_bw::g_test.mock_empty_frames_forever = true;
    int32_t hempty = mb_backdrop_warp_open_fullscreen(1, 2, 2, 2, 0.5);
    CHECK(hempty == 0);
    CHECK(wait_for_live_slots(0, 1000));
    CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
    aff = WDA_EXCLUDEFROMCAPTURE;
    CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_NONE);
    mb_win_bw::g_test.mock_empty_frames_forever = false;
    mb_win_bw::g_test.first_frame_timeout_ms = 1500;
  }

  // 2r. P1: First frame slower than first_frame_timeout_ms fails closed and restores affinity.
  {
    mb_win_bw::g_test.first_frame_timeout_ms = 80;
    mb_win_bw::g_test.mock_first_frame_delay_ms = 350;
    int32_t hslow = mb_backdrop_warp_open_fullscreen(1, 2, 2, 2, 0.5);
    CHECK(hslow == 0);
    CHECK(wait_for_live_slots(0, 1000));
    CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
    aff = WDA_EXCLUDEFROMCAPTURE;
    CHECK(GetWindowDisplayAffinity(below_hwnd, &aff) && aff == WDA_NONE);
    mb_win_bw::g_test.mock_first_frame_delay_ms = 0;
    mb_win_bw::g_test.first_frame_timeout_ms = 1500;
  }

  reset_test_hooks();
}

struct LiveProbeCtx {
  HMONITOR mon = nullptr;
  bool ok = false;
  const char *reason = "probe did not complete";
};

static DWORD WINAPI probe_live_wgc_thread(LPVOID param) {
  std::unique_ptr<std::shared_ptr<LiveProbeCtx>> arg(
      static_cast<std::shared_ptr<LiveProbeCtx> *>(param));
  std::shared_ptr<LiveProbeCtx> c = *arg;
  arg.reset();

  if (!mb_win_bw::ensure_dyn_api()) {
    c->reason = "dynamic D3D11/DComp/WinRT APIs unavailable";
    return 0;
  }
  mb_win_bw::RoApartmentGuard ro(true);
  if (!ro.ok) {
    c->reason = "RoInitialize failed";
    return 0;
  }
  // Match production feature levels in win_backdrop_warp.h (11_1, 11_0, 10_1, 10_0).
  const D3D_FEATURE_LEVEL levels[] = {
      D3D_FEATURE_LEVEL_11_1,
      D3D_FEATURE_LEVEL_11_0,
      D3D_FEATURE_LEVEL_10_1,
      D3D_FEATURE_LEVEL_10_0,
  };
  mb_win_bw::ComPtr<ID3D11Device> dev;
  mb_win_bw::ComPtr<ID3D11DeviceContext> ctx;
  if (FAILED(mb_win_bw::g_dyn.D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                                D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 4,
                                                D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
    c->reason = "no hardware D3D11 adapter (headless CI runner)";
    return 0;
  }
  mb_win_bw::ComPtr<IDXGIDevice> dxgi;
  mb_win_bw::ComPtr<IDCompositionDevice> dcomp;
  if (FAILED(dev->QueryInterface(mb_win_bw::BW_IID_IDXGIDevice,
                                 reinterpret_cast<void **>(dxgi.GetAddressOf()))) ||
      FAILED(mb_win_bw::g_dyn.DCompositionCreateDevice(
          dxgi.Get(), mb_win_bw::BW_IID_IDCompositionDevice,
          reinterpret_cast<void **>(dcomp.GetAddressOf())))) {
    c->reason = "DCompositionCreateDevice unavailable";
    return 0;
  }
  const wchar_t *item_cls = L"Windows.Graphics.Capture.GraphicsCaptureItem";
  HSTRING_HEADER hh = {};
  HSTRING hs = nullptr;
  mb_win_bw::ComPtr<mb_win_bw::IGraphicsCaptureItemInteropLocal> interop;
  mb_win_bw::ComPtr<mb_win_bw::IGraphicsCaptureItemLocal> item;
  if (FAILED(mb_win_bw::g_dyn.WindowsCreateStringReference(
          item_cls, static_cast<UINT32>(wcslen(item_cls)), &hh, &hs)) ||
      FAILED(mb_win_bw::g_dyn.RoGetActivationFactory(
          hs, mb_win_bw::BW_IID_IGraphicsCaptureItemInterop,
          reinterpret_cast<void **>(interop.GetAddressOf()))) ||
      FAILED(interop->CreateForMonitor(c->mon, mb_win_bw::BW_IID_IGraphicsCaptureItem,
                                       reinterpret_cast<void **>(item.GetAddressOf())))) {
    c->reason = "WGC CreateForMonitor unavailable on this session";
    return 0;
  }
  c->ok = true;
  c->reason = nullptr;
  return 0;
}

enum LiveProbeStatus { LIVE_PROBE_CAPABLE = 0, LIVE_PROBE_UNSUPPORTED = 1, LIVE_PROBE_ERROR = 2 };

// Explicit OS/hardware prerequisite probe (run on a dedicated MTA thread with shared_ptr
// ownership so timeout never touches a dead stack object and main UI thread COM apartment is untouched).
static LiveProbeStatus probe_live_wgc_prerequisites(HWND anchor_hwnd, const char **out_reason) {
  if (!mb_backdrop_warp_supported()) {
    *out_reason = "mb_backdrop_warp_supported() is false";
    return LIVE_PROBE_UNSUPPORTED;
  }
  HMONITOR mon = MonitorFromWindow(anchor_hwnd, MONITOR_DEFAULTTONEAREST);
  if (!mon) {
    *out_reason = "no monitor for anchor window";
    return LIVE_PROBE_UNSUPPORTED;
  }
  auto ctx = std::make_shared<LiveProbeCtx>();
  ctx->mon = mon;
  auto *arg = new (std::nothrow) std::shared_ptr<LiveProbeCtx>(ctx);
  if (!arg) {
    *out_reason = "out of memory allocating probe context";
    return LIVE_PROBE_ERROR;
  }
  HANDLE th = CreateThread(nullptr, 0, probe_live_wgc_thread, arg, 0, nullptr);
  if (!th) {
    delete arg;
    *out_reason = "CreateThread failed for live WGC probe";
    return LIVE_PROBE_ERROR;
  }
  DWORD wr = WaitForSingleObject(th, 15000);
  CloseHandle(th);
  if (wr != WAIT_OBJECT_0) {
    // Do not read `ctx` if the thread is still running; it owns its own shared_ptr copy.
    *out_reason = "live WGC probe thread timed out";
    return LIVE_PROBE_ERROR;
  }
  *out_reason = ctx->reason;
  return ctx->ok ? LIVE_PROBE_CAPABLE : LIVE_PROBE_UNSUPPORTED;
}

// 3. Real WGC + DComp smoke test when hardware desktop capture is available on this host.
static void test_live_wgc_if_available(HWND anchor_hwnd, HWND below_hwnd) {
  reset_test_hooks();
  g_test_windows.clear();
  register_test_window(1, anchor_hwnd);
  register_test_window(2, below_hwnd);

  const char *skip_reason = nullptr;
  LiveProbeStatus probe = probe_live_wgc_prerequisites(anchor_hwnd, &skip_reason);
  CHECK(probe != LIVE_PROBE_ERROR);
  if (probe == LIVE_PROBE_ERROR) {
    fprintf(stderr, "win_backdrop_warp_test: live WGC probe error: %s\n",
            skip_reason ? skip_reason : "unknown");
    return;
  }
  if (probe == LIVE_PROBE_UNSUPPORTED) {
    printf("win_backdrop_warp_test: live WGC skipped (%s)\n",
           skip_reason ? skip_reason : "unsupported");
    return;
  }

  // 3a. Real WGC worker fails closed on persistent empty frames without publishing a handle or leaking affinity.
  {
    mb_win_bw::g_test.first_frame_empty_polls.store(-1, std::memory_order_release);
    mb_win_bw::g_test.first_frame_timeout_ms = 120;
    int32_t h_empty = mb_backdrop_warp_open_fullscreen(1, 8, 6, 2, 0.5);
    CHECK(h_empty == 0);
    CHECK(wait_for_live_slots(0, 1000));
    CHECK(FindWindowW(L"InvarWinBackdropWarpWnd", nullptr) == nullptr);
    CHECK(mb_win_bw::test_owner_excl_refcount(below_hwnd) == 0);
    DWORD aff_after = WDA_EXCLUDEFROMCAPTURE;
    CHECK(GetWindowDisplayAffinity(below_hwnd, &aff_after) && aff_after == WDA_NONE);
    mb_win_bw::g_test.first_frame_empty_polls.store(0, std::memory_order_release);
    mb_win_bw::g_test.first_frame_timeout_ms = 1500;
  }

  // 3b. Real WGC worker succeeds after transient empty polls and requires open() to pass on capable hosts.
  mb_win_bw::g_test.first_frame_empty_polls.store(2, std::memory_order_release);
  int32_t h = mb_backdrop_warp_open_fullscreen(1, 8, 6, 2, 0.5);
  mb_win_bw::g_test.first_frame_empty_polls.store(0, std::memory_order_release);
  CHECK(h > 0);
  if (h <= 0) return;
  HWND w = FindWindowW(L"InvarWinBackdropWarpWnd", nullptr);
  CHECK(w != nullptr);
  if (w) {
    DWORD aff = WDA_NONE;
    CHECK(GetWindowDisplayAffinity(w, &aff) && aff == WDA_EXCLUDEFROMCAPTURE);
  }
  DWORD owner_aff = WDA_NONE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &owner_aff) && owner_aff == WDA_EXCLUDEFROMCAPTURE);

  std::vector<float> uvs((8 + 1) * (6 + 1) * 2, 0.5f);
  double rgb[6] = {1.0, 0.0, 0.0, 0.0, -1.0, 0.0};
  // Exercise a real visible Present(1, 0) in a tiny 16x16 rect at low opacity (>= HIDE_EPS) to verify
  // the full live WGC -> copy -> blur -> warp -> Present pipeline end-to-end.
  mb_backdrop_warp_set_rect(h, 0, 0, 16, 16);
  CHECK(mb_backdrop_warp_set_frame_rgb(h, 8, 6, uvs.data(), 2.0, 0.1, 0.02, rgb) == 1);
  {
    auto s = mb_win_bw::find_slot_copy(h);
    CHECK(s != nullptr);
    ULONGLONG dl = GetTickCount64() + 1000;
    while (s && GetTickCount64() < dl && s->present_count.load(std::memory_order_acquire) == 0) {
      Sleep(10);
    }
    CHECK(s && s->present_count.load(std::memory_order_acquire) >= 1);
  }
  CHECK(mb_backdrop_warp_set_frame(h, 9, 6, uvs.data(), 0.0, 0.0, 0.0) == 0);
  std::vector<float> frames(uvs.size() * 2, 0.5f);
  double bdo[6] = {0.0, 0.0, 0.0, 4.0, 0.1, 0.0};
  double rgbs[12] = {0};
  CHECK(mb_backdrop_warp_play_rgb(h, 8, 6, 2, frames.data(), bdo, rgbs, 120.0) == 1);
  Sleep(60);
  mb_backdrop_warp_stop(h);
  // Inject a live Present failure through the real WGC+DComp worker and verify full teardown & affinity restore.
  mb_win_bw::g_test.mock_worker_exited_ev = std::make_shared<mb_win_bw::EventHandle>(true, false);
  mb_win_bw::g_test.inject_failure.store(mb_win_bw::TEST_FAIL_PRESENT, std::memory_order_release);
  CHECK(mb_backdrop_warp_set_frame_rgb(h, 8, 6, uvs.data(), 0.0, 0.0, 0.02, nullptr) == 1);
  CHECK(WaitForSingleObject(mb_win_bw::g_test.mock_worker_exited_ev->h, 2000) == WAIT_OBJECT_0);
  CHECK(wait_for_live_slots(0, 1000));
  CHECK(mb_backdrop_warp_set_frame(h, 8, 6, uvs.data(), 0.0, 0.0, 0.0) == 0);
  CHECK(FindWindowW(L"InvarWinBackdropWarpWnd", nullptr) == nullptr);
  owner_aff = WDA_EXCLUDEFROMCAPTURE;
  CHECK(GetWindowDisplayAffinity(below_hwnd, &owner_aff) && owner_aff == WDA_NONE);
  mb_backdrop_warp_close(h);  // idempotent
  mb_win_bw::g_test.mock_worker_exited_ev.reset();
}

int main() {
  HINSTANCE inst = GetModuleHandleW(nullptr);
  WNDCLASSW wc = {};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = inst;
  wc.lpszClassName = L"InvarWinBackdropWarpTestHostCls";
  RegisterClassW(&wc);

  HWND anchor = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"anchor", WS_POPUP,
                                20, 20, 160, 120, nullptr, nullptr, inst, nullptr);
  HWND below = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName, L"below", WS_POPUP,
                               40, 40, 160, 120, nullptr, nullptr, inst, nullptr);
  HWND topmost = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, wc.lpszClassName,
                                 L"topmost", WS_POPUP, 60, 60, 160, 120, nullptr, nullptr, inst, nullptr);
  CHECK(anchor != nullptr && below != nullptr && topmost != nullptr);
  if (!anchor || !below || !topmost) return 1;

  test_baked_shaders_offscreen();
  test_lifecycle_and_contracts(anchor, below, topmost);
  test_live_wgc_if_available(anchor, below);

  g_test_windows.clear();
  DestroyWindow(topmost);
  DestroyWindow(below);
  DestroyWindow(anchor);
  UnregisterClassW(wc.lpszClassName, inst);

  if (g_failed) {
    fprintf(stderr, "win_backdrop_warp_test: %d of %d checks failed\n", g_failed, g_checks);
    return 1;
  }
  printf("win_backdrop_warp_test: %d checks ok\n", g_checks);
  return 0;
}
