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

// Deterministic 64x64 HEVC hvcC and H.264 avcC (the same bytes as linux_stream_test.c).
static const uint8_t TEST_HVCC[109] = {
    0x01, 0x01, 0x60, 0x00, 0x00, 0x00, 0x90, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e, 0xf0, 0x00, 0xfc,
    0xfd, 0xf8, 0xf8, 0x00, 0x00, 0x0f, 0x03, 0xa0, 0x00, 0x01, 0x00, 0x18, 0x40, 0x01, 0x0c, 0x01,
    0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00,
    0x1e, 0xba, 0x02, 0x40, 0xa1, 0x00, 0x01, 0x00, 0x28, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00,
    0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0x1e, 0xa0, 0x20, 0x81, 0x05, 0x96,
    0xea, 0x49, 0x32, 0xbc, 0x05, 0xa0, 0x20, 0x00, 0x00, 0x03, 0x00, 0x20, 0x00, 0x00, 0x03, 0x03,
    0x21, 0xa2, 0x00, 0x01, 0x00, 0x07, 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x22, 0x40
};
static const uint8_t TEST_AVCC[39] = {
    0x01, 0x42, 0xc0, 0x0a, 0xff, 0xe1, 0x00, 0x17, 0x67, 0x42, 0xc0, 0x0a, 0xd9, 0x04, 0x26, 0xc0,
    0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00, 0x03, 0x00, 0xc8, 0x3c, 0x48, 0x99, 0x20, 0x01,
    0x00, 0x05, 0x68, 0xcb, 0x83, 0xcb, 0x20
};
static const uint8_t START_CODE[4] = {0, 0, 0, 1};

// a head left by an earlier config, which a rejected one must let go
static void head_seed(H264 *d) {
  free(d->head);
  d->head = (uint8_t *)malloc(8);
  memset(d->head, 0xab, 8);
  d->nhead = 8;
}

static void avcc_rejects(H264 *d, const uint8_t *a, size_t n, int line) {
  head_seed(d);
  int got = avcc_read(d, a, n);
  if (got != 0 || d->head != NULL || d->nhead != 0) {
    printf("%s:%d: avcc_read accepted or kept its head (got %d)\n", __FILE__, line, got);
    failed = 1;
  }
}

static void hvcc_rejects(H264 *d, const uint8_t *a, size_t n, int line) {
  head_seed(d);
  int got = hvcc_read(d, a, n);
  if (got != 0 || d->head != NULL || d->nhead != 0) {
    printf("%s:%d: hvcc_read accepted or kept its head (got %d)\n", __FILE__, line, got);
    failed = 1;
  }
}

// avcC / hvcC / av1C parsing: no device needed
static void test_codec_config_reads(void) {
  H264 d;
  memset(&d, 0, sizeof d);
  uint8_t buf[sizeof(TEST_HVCC) + 8];

  // avcC: its SPS (23 bytes at 8) and PPS (5 bytes at 34) in Annex B, 4-byte NAL lengths.
  head_seed(&d);
  CHECK(avcc_read(&d, TEST_AVCC, sizeof TEST_AVCC) == 1);
  CHECK(d.nal_len == 4 && d.nhead == 36 && d.head != NULL);
  if (d.head && d.nhead == 36) {
    CHECK(memcmp(d.head, START_CODE, 4) == 0 && memcmp(d.head + 4, TEST_AVCC + 8, 23) == 0);
    CHECK(memcmp(d.head + 27, START_CODE, 4) == 0 && memcmp(d.head + 31, TEST_AVCC + 34, 5) == 0);
  }
  // the high profiles' extension after the PPS is allowed, and kept out of the head
  memcpy(buf, TEST_AVCC, sizeof TEST_AVCC);
  buf[39] = 0xfc, buf[40] = 0xf8, buf[41] = 0xf8, buf[42] = 0x00;
  CHECK(avcc_read(&d, buf, sizeof TEST_AVCC + 4) == 1);
  CHECK(d.nal_len == 4 && d.nhead == 36);

  avcc_rejects(&d, NULL, 39, __LINE__);
  avcc_rejects(&d, TEST_AVCC, 6, __LINE__);
  memcpy(buf, TEST_AVCC, sizeof TEST_AVCC);
  buf[0] = 2;
  avcc_rejects(&d, buf, sizeof TEST_AVCC, __LINE__);
  memcpy(buf, TEST_AVCC, sizeof TEST_AVCC);
  buf[4] = (uint8_t)((buf[4] & ~3u) | 2u);  // lengthSizeMinusOne == 2
  avcc_rejects(&d, buf, sizeof TEST_AVCC, __LINE__);
  memcpy(buf, TEST_AVCC, sizeof TEST_AVCC);
  buf[5] = 0xe0;  // no SPS
  avcc_rejects(&d, buf, sizeof TEST_AVCC, __LINE__);
  memcpy(buf, TEST_AVCC, 5);
  buf[5] = 0xe0;  // no SPS, a whole PPS
  memcpy(buf + 6, TEST_AVCC + 31, 8);
  avcc_rejects(&d, buf, 14, __LINE__);
  avcc_rejects(&d, TEST_AVCC, 7, __LINE__);   // SPS length cut
  avcc_rejects(&d, TEST_AVCC, 31, __LINE__);  // PPS count missing
  avcc_rejects(&d, TEST_AVCC, 33, __LINE__);  // PPS length cut
  avcc_rejects(&d, TEST_AVCC, 38, __LINE__);  // PPS longer than what is left
  avcc_rejects(&d, TEST_AVCC, 30, __LINE__);  // SPS longer than what is left
  memcpy(buf, TEST_AVCC, sizeof TEST_AVCC);
  buf[32] = 0, buf[33] = 0;  // empty PPS
  avcc_rejects(&d, buf, sizeof TEST_AVCC, __LINE__);
  memcpy(buf, TEST_AVCC, sizeof TEST_AVCC);
  buf[6] = 0, buf[7] = 0;  // empty SPS
  avcc_rejects(&d, buf, sizeof TEST_AVCC, __LINE__);

  // hvcC: VPS (24 bytes at 28), SPS (40 at 57), PPS (7 at 102) in Annex B, 4-byte NAL lengths.
  head_seed(&d);
  CHECK(hvcc_read(&d, TEST_HVCC, sizeof TEST_HVCC) == 1);
  CHECK(d.nal_len == 4 && d.nhead == 83 && d.head != NULL);
  if (d.head && d.nhead == 83) {
    CHECK(memcmp(d.head, START_CODE, 4) == 0 && memcmp(d.head + 4, TEST_HVCC + 28, 24) == 0);
    CHECK(memcmp(d.head + 28, START_CODE, 4) == 0 && memcmp(d.head + 32, TEST_HVCC + 57, 40) == 0);
    CHECK(memcmp(d.head + 72, START_CODE, 4) == 0 && memcmp(d.head + 76, TEST_HVCC + 102, 7) == 0);
  }
  // array_completeness cleared (as FFmpeg writes it) is accepted
  const size_t array_offs[3] = {23, 52, 97};
  const size_t nalu_offs[3] = {28, 57, 102};
  memcpy(buf, TEST_HVCC, sizeof TEST_HVCC);
  for (int i = 0; i < 3; i++) buf[array_offs[i]] = (uint8_t)(buf[array_offs[i]] & 0x7fu);
  CHECK(hvcc_read(&d, buf, sizeof TEST_HVCC) == 1);
  CHECK(d.nal_len == 4 && d.nhead == 83);

  hvcc_rejects(&d, NULL, sizeof TEST_HVCC, __LINE__);
  hvcc_rejects(&d, TEST_HVCC, 22, __LINE__);
  memcpy(buf, TEST_HVCC, sizeof TEST_HVCC);
  buf[0] = 2;
  hvcc_rejects(&d, buf, sizeof TEST_HVCC, __LINE__);
  memcpy(buf, TEST_HVCC, sizeof TEST_HVCC);
  buf[21] = (uint8_t)((buf[21] & ~3u) | 2u);  // lengthSizeMinusOne == 2
  hvcc_rejects(&d, buf, sizeof TEST_HVCC, __LINE__);
  hvcc_rejects(&d, TEST_HVCC, sizeof TEST_HVCC - 1, __LINE__);  // cut
  memcpy(buf, TEST_HVCC, sizeof TEST_HVCC);
  buf[sizeof TEST_HVCC] = 0;
  hvcc_rejects(&d, buf, sizeof TEST_HVCC + 1, __LINE__);  // a byte after the last array
  for (int i = 0; i < 3; i++) {
    memcpy(buf, TEST_HVCC, sizeof TEST_HVCC);
    buf[array_offs[i]] = (uint8_t)(buf[array_offs[i]] | 0x40u);  // reserved bit
    hvcc_rejects(&d, buf, sizeof TEST_HVCC, __LINE__);
  }
  memcpy(buf, TEST_HVCC, sizeof TEST_HVCC);
  buf[28] = (uint8_t)(buf[28] | 0x80u);  // forbidden_zero_bit
  hvcc_rejects(&d, buf, sizeof TEST_HVCC, __LINE__);
  memcpy(buf, TEST_HVCC, sizeof TEST_HVCC);
  buf[28] = (uint8_t)((33u << 1) | (buf[28] & 1u));  // a VPS array holding an SPS
  hvcc_rejects(&d, buf, sizeof TEST_HVCC, __LINE__);
  for (int i = 0; i < 3; i++) {
    memcpy(buf, TEST_HVCC, sizeof TEST_HVCC);
    buf[nalu_offs[i] + 1] = (uint8_t)(buf[nalu_offs[i] + 1] & ~7u);  // nuh_temporal_id_plus1 == 0
    hvcc_rejects(&d, buf, sizeof TEST_HVCC, __LINE__);
  }
  // the PPS cut to 1 byte, then to its 2-byte header alone (VPS and SPS whole)
  for (size_t len = 1; len <= 2; len++) {
    memcpy(buf, TEST_HVCC, 97);
    buf[97] = 0xa2, buf[98] = 0, buf[99] = 1, buf[100] = 0, buf[101] = (uint8_t)len;
    buf[102] = 0x44, buf[103] = 0x01;
    hvcc_rejects(&d, buf, 102 + len, __LINE__);
  }
  // three VPS arrays, no SPS or PPS
  memcpy(buf, TEST_HVCC, 23);
  buf[22] = 3;
  for (int i = 0; i < 3; i++) memcpy(buf + 23 + 29 * i, TEST_HVCC + 23, 29);
  hvcc_rejects(&d, buf, 23 + 29 * 3, __LINE__);
  // no PPS, no VPS, no SPS
  memcpy(buf, TEST_HVCC, 97);
  buf[22] = 2;
  hvcc_rejects(&d, buf, 97, __LINE__);
  memcpy(buf, TEST_HVCC, 23);
  buf[22] = 2;
  memcpy(buf + 23, TEST_HVCC + 52, sizeof TEST_HVCC - 52);
  hvcc_rejects(&d, buf, 23 + sizeof TEST_HVCC - 52, __LINE__);
  memcpy(buf, TEST_HVCC, 52);
  buf[22] = 2;
  memcpy(buf + 52, TEST_HVCC + 97, sizeof TEST_HVCC - 97);
  hvcc_rejects(&d, buf, 52 + sizeof TEST_HVCC - 97, __LINE__);

  // av1C: no bytes behind a length is no config, and lets the head go
  head_seed(&d);
  CHECK(av1c_read(&d, NULL, 4) == 0);
  CHECK(d.head == NULL && d.nhead == 0);

  free(d.head);
  printf("win_stream_test: codec config reads ok\n");
}

int main(void) {
  test_codec_config_reads();
  if (failed) return 1;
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
