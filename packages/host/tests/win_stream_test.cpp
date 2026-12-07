// packages/host/native/win_stream.cpp while the renderer's device is torn down (a driver reset, TDR: between
// win_device_teardown and win_device_rebuild, mb_render_device() and mb_render_context() are NULL), on Windows (MSVC
// Developer Command Prompt, D3D11 WARP):
//   cl /nologo /O2 /EHsc /W3 /WX /utf-8 /D_CRT_SECURE_NO_WARNINGS /Ipackages\host\native /Ipackages\host\compat ^
//     packages\host\tests\win_stream_test.cpp /Fe:win_stream_test.exe /link d3d11.lib dxgi.lib dcomp.lib ole32.lib
//   win_stream_test.exe
// Verifies that a stream's system video layer (chain_ready, layer_present), its remote pointer (pointer_put) and
// mb_stream_grab back off without touching a NULL device or context, and pick up again once the device is back: the
// layer's swap chain made and presented, the pointer's surface made, the grab handed its rows.
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <dcomp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "moonbit.h"

extern "C" {
// A string with its length in the 8-byte header Moonbit_array_length reads.
moonbit_string_t moonbit_make_string_raw(int32_t len) {
  uint32_t *p = (uint32_t *)calloc(1, 8 + sizeof(uint16_t) * ((size_t)(len > 0 ? len : 0) + 1));
  if (!p) abort();
  p[0] = (uint32_t)len;
  p[1] = 1;
  return (moonbit_string_t)(p + 2);
}
}

// the renderer as a test makes it: its device and context (NULL: torn down), its composition
static ID3D11Device *g_dev = NULL;
static ID3D11DeviceContext *g_ctx = NULL;
static IDCompositionDevice *g_dcomp = NULL;
static int g_commits = 0;

extern "C" {
void *mb_render_device(void) { return g_dev; }
void *mb_render_context(void) { return g_ctx; }
void *mb_render_device_acquire(uint64_t *gen_out) {
  if (gen_out) *gen_out = 1;
  if (g_dev) g_dev->AddRef();
  return g_dev;
}
void *mb_render_device_and_context_acquire(void **ctx_out, uint64_t *gen_out) {
  if (gen_out) *gen_out = 1;
  if (ctx_out) *ctx_out = (g_dev && g_ctx) ? g_ctx : NULL;
  if (!g_dev || !g_ctx) return NULL;
  g_dev->AddRef();
  g_ctx->AddRef();
  return g_dev;
}
uint64_t mb_render_device_gen(void) { return 1; }
void *mb_render_dcomp(void) { return g_dcomp; }
void mb_render_commit_soon(void) { g_commits++; }
void mb_render_stream_presented(int) {}
void mb_app_wake(void) {}
void mb_app_streamed(int) {}
int mb_app_call(void (*)(void *), void *) { return 0; }
const wchar_t *mb_win_env(const wchar_t *) { return NULL; }
}

#include "win_stream.cpp"

static int failed = 0;
#define CHECK(c)                                                         \
  do {                                                                   \
    if (!(c)) {                                                          \
      printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c);             \
      fflush(stdout);                                                    \
      failed = 1;                                                        \
    }                                                                    \
  } while (0)

static ID3D11ShaderResourceView *bgra_srv(ID3D11Device *d, int w, int h) {
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)w;
  td.Height = (UINT)h;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  ID3D11Texture2D *t = NULL;
  ID3D11ShaderResourceView *srv = NULL;
  if (FAILED(d->CreateTexture2D(&td, NULL, &t)) || !t) return NULL;
  if (FAILED(d->CreateShaderResourceView(t, NULL, &srv))) srv = NULL;
  t->Release();
  return srv;
}

static volatile LONG grabbed = 0;
static volatile LONG grabbed_rows = 0;
static void on_grab(void *, const unsigned char *rows, int w, int h, int, double) {
  if (rows && w == 64 && h == 48) InterlockedExchange(&grabbed_rows, 1);
  InterlockedExchange(&grabbed, 1);
}

int main(void) {
  ID3D11Device *dev = NULL;
  ID3D11DeviceContext *ctx = NULL;
  D3D_FEATURE_LEVEL fl;
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                                 D3D11_SDK_VERSION, &dev, &fl, &ctx);
  if (FAILED(hr) || !dev || !ctx) {
    printf("win_stream_test: skipped (no WARP device: %08lx)\n", (unsigned long)hr);
    return 0;
  }
  IDXGIDevice *xdev = NULL;
  CHECK(SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&xdev))) && xdev);
  if (xdev) DCompositionCreateDevice(xdev, IID_PPV_ARGS(&g_dcomp));
  CHECK(g_dcomp != NULL);
  if (!g_dcomp) return 1;

  // a stream shown on its layer, a BGRA frame (a JPEG's, a software decoder's) its picture
  int id = mb_host_stream_open();
  CHECK(id > 0);
  Stream *s = stream_of(id);
  CHECK(s != NULL);
  if (!s) return 1;
  CHECK(SUCCEEDED(g_dcomp->CreateVisual(&s->pic)) && SUCCEEDED(g_dcomp->CreateVisual(&s->ptr)));
  s->cur.srv = bgra_srv(dev, 64, 48);
  s->cur.w = 64;
  s->cur.h = 48;
  s->place_w = 64;
  s->place_h = 48;
  s->place_scale = 1;
  CHECK(s->cur.srv != NULL);
  static uint8_t ptr_px[8 * 8 * 4];
  memset(ptr_px, 255, sizeof ptr_px);
  s->ptr_px = (uint8_t *)malloc(sizeof ptr_px);
  memcpy(s->ptr_px, ptr_px, sizeof ptr_px);
  s->ptr_pw = s->ptr_ph = 8;
  s->ptr_w = s->ptr_h = 8;
  s->ptr_shown = 1;

  // 1. Device and context torn down: nothing made, nothing presented, nothing read, no NULL touched.
  g_dev = NULL;
  g_ctx = NULL;
  CHECK(chain_ready(s, 64, 48) == 0);
  CHECK(s->chain == NULL);
  layer_present(s);
  CHECK(s->chain == NULL && s->presented_w == 0);
  s->ptr_new = 1;
  pointer_put(s, 0);
  CHECK(s->ptr_new == 1 && s->ptr_surface == NULL);  // (its picture still to be made as the device comes back)
  CHECK(mb_stream_grab(id, on_grab, NULL) == 0);

  // 2. The device back, its context not yet (the chain may be made, nothing copied into it or presented).
  g_dev = dev;
  layer_present(s);
  CHECK(s->presented_w == 0);
  pointer_put(s, 0);
  CHECK(s->ptr_new == 1 && s->ptr_surface == NULL);

  // 3. Both back: the layer's chain made and its frame presented (or owed till the chain has room), the pointer's
  //    surface made, the grab handed its rows.
  g_ctx = ctx;
  layer_present(s);
  CHECK(s->chain != NULL);
  CHECK(s->presented_w == 64 || s->chain_owed);
  pointer_put(s, 0);
  CHECK(s->ptr_new == 0 && s->ptr_surface != NULL);
  CHECK(mb_stream_grab(id, on_grab, NULL) == 1);
  for (int i = 0; i < 2000 && !InterlockedCompareExchange(&grabbed, 0, 0); i++) Sleep(1);
  CHECK(grabbed == 1 && grabbed_rows == 1);

  // 4. Torn down again with a chain made: present backs off before touching the context.
  g_ctx = NULL;
  int was_w = s->presented_w;
  s->presented_w = 0;
  layer_present(s);
  CHECK(s->presented_w == 0);
  s->presented_w = was_w;
  g_ctx = ctx;

  chain_drop(s);
  if (s->ptr_surface) s->ptr_surface->Release();
  s->ptr_surface = NULL;
  if (s->pic) s->pic->Release();
  if (s->ptr) s->ptr->Release();
  s->pic = NULL;
  s->ptr = NULL;
  if (s->cur.srv) s->cur.srv->Release();
  s->cur.srv = NULL;
  g_dcomp->Release();
  if (xdev) xdev->Release();
  ctx->Release();
  dev->Release();
  if (failed) return 1;
  printf("win_stream_test: ok\n");
  return 0;
}
