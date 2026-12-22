// Minimal Windows D3D11 WARP Pass 1 shader compiler and input dumper for CI baking.
// Links only d3d11.lib and d3dcompiler.lib (no win_render.cpp, win_render_test.cpp, or windowing host).
//
// Modes:
//   --dump-shader-inputs : writes the canonical shader input manifest to stdout in binary mode.
//   --pass1              : requires INVAR_IGNORE_BAKED=1 and INVAR_SHADERS=<dir>; compiles all 26
//                          core + per-kind shaders on WARP, writes <key>.cso files, and checks every
//                          shader object was created on the device.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <fcntl.h>
#include <io.h>
#include <stdio.h>
#include <string.h>
#include "win_d3d_core.h"

static bool made_on(ID3D11DeviceChild *child, ID3D11Device *dev) {
  if (!child) return false;
  ID3D11Device *of = NULL;
  child->GetDevice(&of);
  bool same = of == dev;
  if (of) of->Release();
  return same;
}

int main(int argc, char **argv) {
  if (argc == 2 && strcmp(argv[1], "--dump-shader-inputs") == 0) {
    _setmode(_fileno(stdout), _O_BINARY);
    win_d3d_core_dump_shader_inputs(stdout);
    fflush(stdout);
    return 0;
  }
  if (argc != 2 || strcmp(argv[1], "--pass1") != 0) {
    fprintf(stderr, "usage: win_bake_pass1 --pass1 | --dump-shader-inputs\n");
    return 2;
  }

  WinD3DCoreOpts opts = {};
  win_d3d_core_opts_from_env(&opts);
  opts.async_kinds = false;
  if (!opts.ignore_baked) {
    fprintf(stderr, "FAIL: --pass1 requires INVAR_IGNORE_BAKED to be set (non-zero)\n");
    return 1;
  }
  wchar_t dir[MAX_PATH * 2];
  DWORD dir_len = GetEnvironmentVariableW(L"INVAR_SHADERS", dir, MAX_PATH * 2);
  if (dir_len == 0 || dir_len >= MAX_PATH * 2) {
    fprintf(stderr, "FAIL: --pass1 requires a valid INVAR_SHADERS directory\n");
    return 1;
  }

  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  ID3D11Device *dev = NULL;
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3,
                                 D3D11_SDK_VERSION, &dev, NULL, NULL);
  if (FAILED(hr) || !dev) {
    fprintf(stderr, "FAIL: D3D11CreateDevice(WARP) failed: 0x%08lx\n", (unsigned long)hr);
    return 1;
  }

  WinD3DCore core = {};
  int ok = 1;
  if (!win_d3d_core_init(&core, dev, &opts)) {
    fprintf(stderr, "FAIL: win_d3d_core_init failed\n");
    dev->Release();
    return 1;
  }

  const int expected = CORE_SHADER_N + KIND_PS_N;
  LONG baked = InterlockedCompareExchange(&core.baked_hits, 0, 0);
  LONG disk = InterlockedCompareExchange(&core.disk_hits, 0, 0);
  LONG compiled = InterlockedCompareExchange(&core.runtime_compiles, 0, 0);
  LONG miss = InterlockedCompareExchange(&core.baked_miss, 0, 0);
  printf("win_bake_pass1: baked_hits=%ld disk_hits=%ld runtime_compiles=%ld baked_miss=%ld (expected=%d)\n",
         baked, disk, compiled, miss, expected);
  if (expected != 26 || baked != 0 || disk != 0 || compiled != expected || miss != 0) {
    fprintf(stderr, "FAIL: expected baked=0 disk=0 runtime_compiles=26 baked_miss=0\n");
    ok = 0;
  }

  ID3D11DeviceChild *core_shaders[12] = {core.vs, core.ps, core.ps_flat, core.rect_ps, core.pvs, core.pps,
                                         core.edge_ps, core.prog_ps, core.ad_ps, core.ad_peak_ps, core.veil_ps,
                                         core.under_ps};
  for (int i = 0; i < 12; i++) {
    if (!made_on(core_shaders[i], dev)) {
      fprintf(stderr, "FAIL: core shader[%d] was not created on WARP device\n", i);
      ok = 0;
    }
  }
  for (int i = 0; i < KIND_PS_N; i++) {
    int k = kind_ps_order[i];
    if (!made_on(core.kps[k], dev)) {
      fprintf(stderr, "FAIL: kind pixel shader[%d] was not created on WARP device\n", k);
      ok = 0;
    }
  }

  win_d3d_core_release(&core);
  dev->Release();
  if (!ok) return 1;
  printf("win_bake_pass1: ALL PASSED (%d shaders created on WARP)\n", expected);
  return 0;
}
