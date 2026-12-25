// D3D11 WARP unit tests for packages/host/native/win_image.cpp:
//   cl /nologo /O2 /EHsc /W3 /WX /utf-8 /D_CRT_SECURE_NO_WARNINGS /Ipackages\host\native ^
//     packages\host\tests\win_image_test.cpp /Fe:win_image_test.exe ^
//     /link d3d11.lib d2d1.lib dwrite.lib windowscodecs.lib ole32.lib urlmon.lib shlwapi.lib shcore.lib runtimeobject.lib
//   win_image_test.exe
// Verifies:
// 1. MBRAWPRE uploads to DXGI_FORMAT_R8G8B8A8_UNORM and mb_host_image_pixels reads back exact premultiplied RGBA
//    (both unscaled asymmetric pixels and max_px downscaled).
// 2. Top-down 32-bit BI_RGB BMP uploads to DXGI_FORMAT_B8G8R8X8_UNORM and mb_host_image_pixels swaps R/B with alpha=255.
// 3. Regular PNG decoded via WIC uploads to DXGI_FORMAT_B8G8R8A8_UNORM and mb_host_image_pixels reads back premultiplied RGBA.
// 4. Malformed MBRAWPRE vectors fail directly with state == -1 without falling through to WIC, at once, told nothing.
// 8. A small MBRAWPRE image needing no downscale (<= MB_RAW_PREMUL_SYNC_MAX_PIXELS) is ready as its load returns
//    (mb_host_image_info 1 with no wait, exact pixels, the image generation moved on) and is never told
//    (mb_images_tell); bigger ones, ones to downscale, and any with no device yet go to the pool as before (told once).
// 9. >2 MiB bytes (no copy kept for reloads) loaded before the first device: parked (moved, not copied) by the pool's
//    try with no device and made once one is published (by a restore, or at once when published while it ran), told
//    once, keeping nothing after (a device lost still evicts it: -2); bad ones on a live device fail (-1), and one
//    freed while parked lets its buffer go.
// 7. mb_clipboard_image_prepare turns non-PNG pictures (BMP; JPEG with EXIF orientation, upright) into an exact-size
//    PNG and a bottom-up 32-bit CF_DIB, and gives nothing for bytes no decoder reads.
#define MB_NO_MOONBIT_H 1
#ifndef _CRT_SECURE_NO_WARNINGS
#define _CRT_SECURE_NO_WARNINGS
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static size_t test_mb_len = 0;
static int32_t Moonbit_array_length(const void *) { return (int32_t)test_mb_len; }
static uint8_t *moonbit_make_bytes(int32_t len, int32_t init) {
  size_t n = len > 0 ? (size_t)len : 1u;
  uint8_t *b = (uint8_t *)malloc(n);
  if (b && len > 0) memset(b, init & 0xFF, (size_t)len);
  return b;
}

static ID3D11Device *g_test_dev = NULL;
static ID3D11Device *g_publish_on_acquire_dev = NULL;
static ID3D11DeviceContext *g_test_ctx = NULL;
static uint64_t g_test_dev_gen = 1;

extern "C" {
void *mb_render_device(void) { return g_test_dev; }
void *mb_render_device_acquire(uint64_t *gen_out) {
  if (g_publish_on_acquire_dev) {
    g_test_dev = g_publish_on_acquire_dev;
    g_publish_on_acquire_dev = NULL;
    g_test_dev_gen++;
  }
  if (gen_out) *gen_out = g_test_dev_gen;
  if (g_test_dev) g_test_dev->AddRef();
  return g_test_dev;
}
uint64_t mb_render_device_gen(void) { return g_test_dev_gen; }
void *mb_render_context(void) { return g_test_ctx; }
void mb_app_wake(void) {}
}

// win_image.cpp's allocations failed on purpose (memory out) while test_image_oom is set
static int test_image_oom = 0;
#define MB_IMAGE_REALLOC(p, n) (test_image_oom ? NULL : realloc((p), (n)))
#define MB_IMAGE_CALLOC(n, sz) (test_image_oom ? NULL : calloc((n), (sz)))
#define MB_IMAGE_MALLOC(n) (test_image_oom ? NULL : malloc((n)))
#include "win_image.cpp"

static int failed = 0;
#define CHECK(c)                                                         \
  do {                                                                   \
    if (!(c)) {                                                          \
      printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c);             \
      fflush(stdout);                                                    \
      failed = 1;                                                        \
    }                                                                    \
  } while (0)

static void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8) & 0xFFu);
  p[2] = (uint8_t)((v >> 16) & 0xFFu);
  p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static int g_told_n = 0;
static int g_told_id = 0;
static int32_t g_told_state = 0;
static void told_cb(int32_t kind, int32_t id, int32_t state) {
  if (kind != MB_OUTSIDE_IMAGE) return;
  g_told_n++;
  g_told_id = id;
  g_told_state = state;
}

static int wait_image(int id, double out[4]) {
  for (int i = 0; i < 500; i++) {
    int st = mb_host_image_info(id, out);
    if (st != 0) return st;
    Sleep(1);
  }
  return 0;
}

// Image `id`'s pool try with no device done: its own >2 MiB buffer parked, waiting for a device.
static int wait_parked(int id) {
  for (int i = 0; i < 2000; i++) {
    EnterCriticalSection(&lock);
    int parked = imgs[id].needs_reload == 1 && imgs[id].data != NULL && imgs[id].transient_data == 1;
    LeaveCriticalSection(&lock);
    if (parked) return 1;
    Sleep(1);
  }
  return 0;
}

static uint8_t *make_raw_premul(uint32_t w, uint32_t h, size_t payload_len, size_t *total_len) {
  *total_len = 16u + payload_len;
  uint8_t *b = (uint8_t *)calloc(1, *total_len);
  memcpy(b, "MBRAWPRE", 8);
  put_le32(b + 8, w);
  put_le32(b + 12, h);
  return b;
}

// Build a valid top-down 32-bit BI_RGB BMP (BGRA bytes in memory, X byte set to 0 to verify alpha=255 readback).
static uint8_t *make_raw_bmp(int w, int h, uint8_t r, uint8_t g, uint8_t b, size_t *total_len) {
  size_t px_bytes = (size_t)w * (size_t)h * 4u;
  *total_len = 54u + px_bytes;
  uint8_t *buf = (uint8_t *)calloc(1, *total_len);
  buf[0] = 'B';
  buf[1] = 'M';
  put_le32(buf + 2, (uint32_t)*total_len);
  put_le32(buf + 10, 54u);
  put_le32(buf + 14, 40u);
  put_le32(buf + 18, (uint32_t)w);
  put_le32(buf + 22, (uint32_t)(-h));  // top-down
  buf[26] = 1;  // planes
  buf[28] = 32; // bpp
  for (int i = 0; i < w * h; i++) {
    buf[54 + i * 4 + 0] = b;
    buf[54 + i * 4 + 1] = g;
    buf[54 + i * 4 + 2] = r;
    buf[54 + i * 4 + 3] = 0;  // X channel intentionally 0
  }
  return buf;
}

// Encode a 2x2 BGRA PNG via WIC (GUID_WICPixelFormat32bppBGRA) so we test the real WIC -> B8G8R8A8_UNORM readback path.
static int make_wic_png_2x2(uint8_t **out_png, size_t *out_len) {
  *out_png = NULL;
  *out_len = 0;
  // 2x2 straight BGRA: pixel 0 = (B=50, G=100, R=200, A=128) -> premul RGBA ~(100, 50, 25, 128),
  //                    pixel 1 = (B=40, G=200, R=10,  A=255) -> premul RGBA  (10, 200, 40, 255).
  uint8_t bgra[2 * 2 * 4] = {
      50, 100, 200, 128,   40, 200,  10, 255,
      40, 200,  10, 255,   50, 100, 200, 128,
  };
  IWICImagingFactory *wic = NULL;
  IStream *stream = NULL;
  IWICBitmapEncoder *enc = NULL;
  IWICBitmapFrameEncode *frame = NULL;
  int ok = 0;
  WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
      SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &stream)) &&
      SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
      SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) &&
      SUCCEEDED(enc->CreateNewFrame(&frame, NULL)) &&
      SUCCEEDED(frame->Initialize(NULL)) &&
      SUCCEEDED(frame->SetSize(2, 2)) &&
      SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
      IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA) &&
      SUCCEEDED(frame->WritePixels(2, 2 * 4, (UINT)sizeof(bgra), bgra)) &&
      SUCCEEDED(frame->Commit()) &&
      SUCCEEDED(enc->Commit())) {
    HGLOBAL hg = NULL;
    STATSTG st = {};
    if (SUCCEEDED(GetHGlobalFromStream(stream, &hg)) && SUCCEEDED(stream->Stat(&st, STATFLAG_NONAME))) {
      size_t n = (size_t)st.cbSize.QuadPart;
      const void *p = GlobalLock(hg);
      *out_png = (uint8_t *)malloc(n ? n : 1);
      if (p && *out_png) {
        memcpy(*out_png, p, n);
        *out_len = n;
        ok = 1;
      }
      if (p) GlobalUnlock(hg);
    }
  }
  if (frame) frame->Release();
  if (enc) enc->Release();
  if (stream) stream->Release();
  if (wic) wic->Release();
  return ok;
}

// Encode a w × h BGRA picture via WIC as `container` (JPEG, PNG, ...), with EXIF orientation `orient` written into the
// frame's metadata when it is not 0 (JPEG: /app1/ifd/{ushort=274}).
static int make_wic_image(REFGUID container, const uint8_t *bgra, UINT w, UINT h, UINT16 orient, uint8_t **out,
                          size_t *out_len) {
  *out = NULL;
  *out_len = 0;
  IWICImagingFactory *wic = NULL;
  IStream *stream = NULL;
  IWICBitmapEncoder *enc = NULL;
  IWICBitmapFrameEncode *frame = NULL;
  IWICMetadataQueryWriter *meta = NULL;
  int ok = 0;
  WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
  int framed = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
               SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &stream)) &&
               SUCCEEDED(wic->CreateEncoder(container, NULL, &enc)) &&
               SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) &&
               SUCCEEDED(enc->CreateNewFrame(&frame, NULL)) && SUCCEEDED(frame->Initialize(NULL)) &&
               SUCCEEDED(frame->SetSize(w, h)) && SUCCEEDED(frame->SetPixelFormat(&fmt));
  if (framed && orient) {
    PROPVARIANT v;
    PropVariantInit(&v);
    v.vt = VT_UI2;
    v.uiVal = orient;
    framed = SUCCEEDED(frame->GetMetadataQueryWriter(&meta)) &&
             SUCCEEDED(meta->SetMetadataByName(L"/app1/ifd/{ushort=274}", &v));
  }
  if (framed) {
    // (a 24bpp encoder, JPEG's, given the format it takes: the pixels converted to it)
    IWICBitmap *bmp = NULL;
    if (SUCCEEDED(wic->CreateBitmapFromMemory(w, h, GUID_WICPixelFormat32bppBGRA, w * 4, w * h * 4, (BYTE *)bgra,
                                              &bmp)) &&
        SUCCEEDED(frame->WriteSource(bmp, NULL)) && SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit())) {
      HGLOBAL hg = NULL;
      STATSTG st = {};
      if (SUCCEEDED(GetHGlobalFromStream(stream, &hg)) && SUCCEEDED(stream->Stat(&st, STATFLAG_NONAME))) {
        size_t n = (size_t)st.cbSize.QuadPart;
        const void *p = GlobalLock(hg);
        *out = (uint8_t *)malloc(n ? n : 1);
        if (p && *out) {
          memcpy(*out, p, n);
          *out_len = n;
          ok = 1;
        }
        if (p) GlobalUnlock(hg);
      }
    }
    if (bmp) bmp->Release();
  }
  if (meta) meta->Release();
  if (frame) frame->Release();
  if (enc) enc->Release();
  if (stream) stream->Release();
  if (wic) wic->Release();
  return ok;
}

// The PNG in clipboard memory `h` decoded (its size and top-left and bottom-left BGRA pixels); 1 when it decodes and
// ends exactly at the memory's end (IEND last, nothing after it).
static int clip_png_info(HGLOBAL h, UINT *w, UINT *ht, uint8_t top[4], uint8_t bottom[4]) {
  SIZE_T n = GlobalSize(h);
  const uint8_t *p = (const uint8_t *)GlobalLock(h);
  int ok = 0;
  static const unsigned char sig[8] = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
  if (p && n > 20 && memcmp(p, sig, 8) == 0 && memcmp(p + n - 8, "IEND", 4) == 0) {
    IWICImagingFactory *wic = NULL;
    IWICStream *in = NULL;
    IWICBitmapDecoder *dec = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *conv = NULL;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(wic->CreateStream(&in)) && SUCCEEDED(in->InitializeFromMemory((BYTE *)p, (DWORD)n)) &&
        SUCCEEDED(wic->CreateDecoderFromStream(in, NULL, WICDecodeMetadataCacheOnDemand, &dec)) &&
        SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(wic->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0.0,
                                   WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(conv->GetSize(w, ht)) && *w > 0 && *ht > 0) {
      WICRect r0 = {0, 0, 1, 1};
      WICRect r1 = {0, (INT)*ht - 1, 1, 1};
      ok = SUCCEEDED(conv->CopyPixels(&r0, 4, 4, top)) && SUCCEEDED(conv->CopyPixels(&r1, 4, 4, bottom));
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (dec) dec->Release();
    if (in) in->Release();
    if (wic) wic->Release();
  }
  if (p) GlobalUnlock(h);
  return ok;
}

// A CF_DIB in clipboard memory `h`: its header's size, depth and compression, and the BGRA of its first row in memory
// (the picture's bottom row) and its last (the top row). 1 when it holds a 32-bit BI_RGB bottom-up DIB exactly.
static int clip_dib_info(HGLOBAL h, LONG *w, LONG *ht, uint8_t bottom[4], uint8_t top[4]) {
  SIZE_T n = GlobalSize(h);
  const uint8_t *p = (const uint8_t *)GlobalLock(h);
  int ok = 0;
  if (p && n >= sizeof(BITMAPINFOHEADER)) {
    const BITMAPINFOHEADER *bh = (const BITMAPINFOHEADER *)p;
    *w = bh->biWidth;
    *ht = bh->biHeight;
    size_t px = (size_t)bh->biWidth * 4u * (size_t)(bh->biHeight > 0 ? bh->biHeight : 0);
    if (bh->biSize == sizeof(BITMAPINFOHEADER) && bh->biBitCount == 32 && bh->biCompression == BI_RGB &&
        bh->biWidth > 0 && bh->biHeight > 0 && bh->biSizeImage == (DWORD)px && n >= sizeof *bh + px) {
      const uint8_t *bits = p + sizeof *bh;
      memcpy(bottom, bits, 4);
      memcpy(top, bits + (size_t)(bh->biHeight - 1) * (size_t)bh->biWidth * 4u, 4);
      ok = 1;
    }
  }
  if (p) GlobalUnlock(h);
  return ok;
}

#include "win_clipboard_files_test.h"

int main(void) {
  test_clipboard_files();
  test_clipboard_html();
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  CHECK(SUCCEEDED(co));

  D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, &fl, 1, D3D11_SDK_VERSION,
                                 &g_test_dev, NULL, &g_test_ctx);
  CHECK(SUCCEEDED(hr) && g_test_dev && g_test_ctx);
  if (!g_test_dev || !g_test_ctx) return 1;

  // 1a. MBRAWPRE unscaled -> DXGI_FORMAT_R8G8B8A8_UNORM + exact readback
  {
    size_t len = 0;
    uint8_t *buf = make_raw_premul(2, 1, 8, &len);
    buf[16] = 100; buf[17] = 50; buf[18] = 25; buf[19] = 128;
    buf[20] = 255; buf[21] = 0;  buf[22] = 10; buf[23] = 255;
    test_mb_len = len;
    int id = mb_host_image_load_bytes(buf, 64);
    free(buf);
    double info[4] = {};
    CHECK(wait_image(id, info) == 1);
    CHECK(info[0] == 2.0 && info[1] == 1.0 && info[2] == 2.0 && info[3] == 1.0);
    uint8_t out[8] = {};
    test_mb_len = sizeof(out);
    CHECK(mb_host_image_pixels(id, out) == 1);
    CHECK(out[0] == 100 && out[1] == 50 && out[2] == 25 && out[3] == 128);
    CHECK(out[4] == 255 && out[5] == 0  && out[6] == 10 && out[7] == 255);
    mb_host_image_free(id);
  }

  // 8. Small MBRAWPRE ready at once (no wait), told nothing; bigger / downscaled / no device: the pool's, told once
  {
    mb_images_tell(told_cb);  // (what came before told)
    const uint32_t sizes[][3] = {{32, 32, 32}, {64, 64, 64}, {64, 64, 0}, {17, 5, 64}, {256, 256, 256}};
    for (size_t si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
      uint32_t w = sizes[si][0], h = sizes[si][1];
      size_t len = 0;
      uint8_t *buf = make_raw_premul(w, h, (size_t)w * h * 4u, &len);
      for (size_t i = 0; i < (size_t)w * h; i++) {
        uint8_t a = (uint8_t)(64u + (i * 7u) % 192u);
        uint8_t r = (uint8_t)(i % 256u), g = (uint8_t)((i / 3u) % 256u), b = (uint8_t)((i * 5u) % 256u);
        buf[16 + i * 4 + 0] = r > a ? a : r;
        buf[16 + i * 4 + 1] = g > a ? a : g;
        buf[16 + i * 4 + 2] = b > a ? a : b;
        buf[16 + i * 4 + 3] = a;
      }
      uint64_t gen0 = mb_image_generation();
      g_told_n = 0;
      test_mb_len = len;
      int id = mb_host_image_load_bytes(buf, (int32_t)sizes[si][2]);
      double info[4] = {};
      CHECK(mb_host_image_info(id, info) == 1);
      CHECK(info[0] == w && info[1] == h && info[2] == w && info[3] == h);
      CHECK(mb_image_generation() > gen0);
      CHECK(mb_image_srv(id) != NULL);
      uint8_t *out = (uint8_t *)calloc(1, (size_t)w * h * 4u);
      test_mb_len = (size_t)w * h * 4u;
      CHECK(mb_host_image_pixels(id, out) == 1);
      CHECK(memcmp(out, buf + 16, (size_t)w * h * 4u) == 0);
      free(out);
      Sleep(20);
      mb_images_tell(told_cb);
      CHECK(g_told_n == 0);
      mb_host_image_free(id);
      CHECK(mb_host_image_info(id, info) == -1);
      CHECK(mb_image_srv(id) == NULL);
      free(buf);
    }
    const uint32_t pool_sizes[][5] = {{300, 300, 300, 300, 300}, {257, 256, 512, 257, 256}, {32, 32, 16, 16, 16}};
    for (size_t si = 0; si < sizeof(pool_sizes) / sizeof(pool_sizes[0]); si++) {
      uint32_t w = pool_sizes[si][0], h = pool_sizes[si][1];
      size_t len = 0;
      uint8_t *buf = make_raw_premul(w, h, (size_t)w * h * 4u, &len);
      g_told_n = 0;
      test_mb_len = len;
      int id = mb_host_image_load_bytes(buf, (int32_t)pool_sizes[si][2]);
      free(buf);
      double info[4] = {};
      CHECK(wait_image(id, info) == 1);
      CHECK(info[0] == pool_sizes[si][3] && info[1] == pool_sizes[si][4] && info[2] == w && info[3] == h);
      mb_images_tell(told_cb);
      CHECK(g_told_n == 1 && g_told_id == id && g_told_state == 1);
      mb_host_image_free(id);
    }
    // no device yet: not made at once, made by the pool once a device is there
    {
      size_t len = 0;
      uint8_t *buf = make_raw_premul(16, 16, 16u * 16u * 4u, &len);
      ID3D11Device *dev = g_test_dev;
      g_test_dev = NULL;
      test_mb_len = len;
      int id = mb_host_image_load_bytes(buf, 64);
      free(buf);
      double info[4] = {};
      CHECK(mb_host_image_info(id, info) == 0);
      // (the pool's try with no device done: waiting for one, its bytes kept)
      int waiting = 0;
      for (int i = 0; i < 500 && !waiting; i++) {
        EnterCriticalSection(&lock);
        waiting = imgs[id].needs_reload == 1;
        LeaveCriticalSection(&lock);
        if (!waiting) Sleep(1);
      }
      CHECK(waiting);
      CHECK(mb_host_image_info(id, info) == 0);
      g_test_dev = dev;
      g_test_dev_gen++;
      mb_image_device_restored();
      CHECK(wait_image(id, info) == 1);
      CHECK(info[0] == 16.0 && info[1] == 16.0);
      g_told_n = 0;
      mb_images_tell(told_cb);
      CHECK(g_told_n == 1 && g_told_id == id && g_told_state == 1);
      mb_host_image_free(id);
    }
    // device published between pool acquire(NULL) and finish(): bumped gen triggers retry instead of false failure
    {
      size_t len = 0;
      uint8_t *buf = make_raw_premul(16, 16, 16u * 16u * 4u, &len);
      ID3D11Device *dev = g_test_dev;
      g_test_dev = NULL;
      uint64_t pre_pub_gen = g_test_dev_gen;
      test_mb_len = len;
      int id = mb_host_image_load_bytes(buf, 64);
      free(buf);
      double info[4] = {};
      int waiting = 0;
      for (int i = 0; i < 500 && !waiting; i++) {
        EnterCriticalSection(&lock);
        waiting = imgs[id].needs_reload == 1;
        LeaveCriticalSection(&lock);
        if (!waiting) Sleep(1);
      }
      CHECK(waiting);
      uint64_t ep = 0;
      EnterCriticalSection(&lock);
      imgs[id].needs_reload = 0;
      ep = imgs[id].reload_epoch;
      LeaveCriticalSection(&lock);
      // Narrow race: win_device_publish() runs AFTER finish() reads mb_render_device_gen() == start_dev_gen
      // and BEFORE finish() calls mb_render_device_acquire(&live_gen). Only the live_gen != start_dev_gen
      // check catches this window and retries instead of failing with state == -1.
      g_publish_on_acquire_dev = dev;
      finish(id, -1, 0, 0, 0, 0, NULL, 0, ep, pre_pub_gen);
      CHECK(g_publish_on_acquire_dev == NULL);
      CHECK(g_test_dev == dev && g_test_dev_gen == pre_pub_gen + 1);
      CHECK(wait_image(id, info) == 1);
      CHECK(info[0] == 16.0 && info[1] == 16.0);
      g_told_n = 0;
      mb_images_tell(told_cb);
      CHECK(g_told_n == 1 && g_told_id == id && g_told_state == 1);
      mb_host_image_free(id);
    }
    printf("win_image_test: small MBRAWPRE ready at once ok\n");
  }

  // 9. >2 MiB bytes (no copy kept) before the first device: the pool's try with no device parks the job's own buffer
  //    (moved, not copied) and tries again once a device is there, keeping nothing once uploaded.
  {
    const uint32_t bw = 1024, bh = 1024;  // 4 MiB of pixels: above the 2 MiB copy kept for reloads
    mb_images_tell(told_cb);  // (what came before told)
    // A. no device at load: parked, then made on the first device, told once, nothing kept; a device lost evicts it
    {
      size_t len = 0;
      uint8_t *buf = make_raw_premul(bw, bh, (size_t)bw * bh * 4u, &len);
      for (size_t i = 0; i < (size_t)bw * bh; i++) buf[16 + i * 4 + 3] = 255;
      ID3D11Device *dev = g_test_dev;
      g_test_dev = NULL;
      test_mb_len = len;
      int id = mb_host_image_load_bytes(buf, 2048);
      free(buf);
      CHECK(wait_parked(id));
      double info[4] = {};
      CHECK(mb_host_image_info(id, info) == 0);
      g_told_n = 0;
      mb_images_tell(told_cb);
      CHECK(g_told_n == 0);
      g_test_dev = dev;
      g_test_dev_gen++;
      mb_image_device_restored();
      CHECK(wait_image(id, info) == 1);
      CHECK(info[0] == bw && info[1] == bh && info[2] == bw && info[3] == bh);
      g_told_n = 0;
      mb_images_tell(told_cb);
      CHECK(g_told_n == 1 && g_told_id == id && g_told_state == 1);
      EnterCriticalSection(&lock);
      CHECK(imgs[id].data == NULL && imgs[id].len == 0 && imgs[id].transient_data == 0);
      CHECK(imgs[id].needs_reload == 0);
      LeaveCriticalSection(&lock);
      // (uploaded once: no bytes kept, so a device lost evicts it as any other >2 MiB image)
      g_test_dev_gen++;
      mb_image_device_lost();
      CHECK(mb_host_image_info(id, info) == 0);
      g_test_dev_gen++;
      mb_image_device_restored();
      g_told_n = 0;
      mb_images_tell(told_cb);
      CHECK(g_told_n == 1 && g_told_id == id && g_told_state == -2);
      CHECK(mb_host_image_info(id, info) == -2);
      mb_host_image_free(id);
    }
    // B. the device published between the try's acquire (NULL) and its end: the job's buffer taken and tried again at
    //    once, no restore needed
    {
      size_t len = 0;
      uint8_t *buf = make_raw_premul(bw, bh, (size_t)bw * bh * 4u, &len);
      ID3D11Device *dev = g_test_dev;
      g_test_dev = NULL;
      test_mb_len = len;
      int id = mb_host_image_load_bytes(buf, 2048);
      free(buf);
      CHECK(wait_parked(id));
      // (the job's end replayed by hand, its buffer handed back to it as the worker held it)
      uint64_t pre_pub_gen = g_test_dev_gen;
      uint8_t *job_data = NULL;
      size_t job_len = 0;
      uint64_t ep = 0;
      EnterCriticalSection(&lock);
      job_data = imgs[id].data;
      job_len = imgs[id].len;
      imgs[id].data = NULL;
      imgs[id].len = 0;
      imgs[id].transient_data = 0;
      imgs[id].needs_reload = 0;
      ep = imgs[id].reload_epoch;
      LeaveCriticalSection(&lock);
      CHECK(job_data != NULL && job_len == len);
      g_told_n = 0;
      mb_images_tell(told_cb);
      g_publish_on_acquire_dev = dev;
      finish_with_data(id, -1, 0, 0, 0, 0, NULL, 0, ep, pre_pub_gen, &job_data, job_len);
      CHECK(job_data == NULL);  // (taken: the retry's now)
      free(job_data);
      CHECK(g_publish_on_acquire_dev == NULL);
      CHECK(g_test_dev == dev && g_test_dev_gen == pre_pub_gen + 1);
      double info[4] = {};
      CHECK(wait_image(id, info) == 1);
      CHECK(info[0] == bw && info[1] == bh);
      g_told_n = 0;
      mb_images_tell(told_cb);
      CHECK(g_told_n == 1 && g_told_id == id && g_told_state == 1);
      EnterCriticalSection(&lock);
      CHECK(imgs[id].data == NULL && imgs[id].transient_data == 0 && imgs[id].needs_reload == 0);
      LeaveCriticalSection(&lock);
      mb_host_image_free(id);
    }
    // C. bad >2 MiB bytes on a steady live device: failed (-1) by the pool, never parked, nothing kept
    {
      size_t len = 3u * 1024u * 1024u;
      uint8_t *junk = (uint8_t *)malloc(len);
      memset(junk, 0xAB, len);
      g_told_n = 0;
      test_mb_len = len;
      int id = mb_host_image_load_bytes(junk, 2048);
      free(junk);
      double info[4] = {};
      CHECK(wait_image(id, info) == -1);
      mb_images_tell(told_cb);
      CHECK(g_told_n == 1 && g_told_id == id && g_told_state == -1);
      EnterCriticalSection(&lock);
      CHECK(imgs[id].needs_reload == 0 && imgs[id].data == NULL && imgs[id].transient_data == 0);
      LeaveCriticalSection(&lock);
      mb_host_image_free(id);
    }
    // D. freed while parked: its buffer let go of, the restore after it skips it
    {
      size_t len = 0;
      uint8_t *buf = make_raw_premul(bw, bh, (size_t)bw * bh * 4u, &len);
      ID3D11Device *dev = g_test_dev;
      g_test_dev = NULL;
      test_mb_len = len;
      int id = mb_host_image_load_bytes(buf, 2048);
      free(buf);
      CHECK(wait_parked(id));
      mb_host_image_free(id);
      double info[4] = {};
      CHECK(mb_host_image_info(id, info) == -1);
      EnterCriticalSection(&lock);
      CHECK(imgs[id].freed == 1 && imgs[id].data == NULL && imgs[id].len == 0 && imgs[id].transient_data == 0);
      CHECK(imgs[id].needs_reload == 0);
      LeaveCriticalSection(&lock);
      g_test_dev = dev;
      g_test_dev_gen++;
      g_told_n = 0;
      mb_image_device_restored();
      Sleep(20);
      mb_images_tell(told_cb);
      CHECK(g_told_n == 0);
      CHECK(mb_host_image_info(id, info) == -1);
    }
    printf("win_image_test: >2 MiB bytes before the first device ok\n");
  }

  // 1b. MBRAWPRE downscaled (8x4 with max_px=4 -> 4x2, ow=8, oh=4)
  {
    size_t len = 0;
    uint8_t *buf = make_raw_premul(8, 4, 8u * 4u * 4u, &len);
    for (int i = 0; i < 8 * 4; i++) {
      buf[16 + i * 4 + 0] = 80;
      buf[16 + i * 4 + 1] = 40;
      buf[16 + i * 4 + 2] = 20;
      buf[16 + i * 4 + 3] = 128;
    }
    test_mb_len = len;
    int id = mb_host_image_load_bytes(buf, 4);
    free(buf);
    double info[4] = {};
    CHECK(wait_image(id, info) == 1);
    CHECK(info[0] == 4.0 && info[1] == 2.0 && info[2] == 8.0 && info[3] == 4.0);
    uint8_t out[4 * 2 * 4] = {};
    test_mb_len = sizeof(out);
    CHECK(mb_host_image_pixels(id, out) == 1);
    CHECK(out[0] == 80 && out[1] == 40 && out[2] == 20 && out[3] == 128);
    mb_host_image_free(id);
  }

  // 2. raw_bmp -> DXGI_FORMAT_B8G8R8X8_UNORM + RB swap and alpha=255
  {
    size_t len = 0;
    uint8_t *bmp = make_raw_bmp(2, 2, 210, 90, 30, &len);
    test_mb_len = len;
    int id = mb_host_image_load_bytes(bmp, 64);
    free(bmp);
    double info[4] = {};
    CHECK(wait_image(id, info) == 1);
    CHECK(info[0] == 2.0 && info[1] == 2.0);
    uint8_t out[2 * 2 * 4] = {};
    test_mb_len = sizeof(out);
    CHECK(mb_host_image_pixels(id, out) == 1);
    CHECK(out[0] == 210 && out[1] == 90 && out[2] == 30 && out[3] == 255);
    mb_host_image_free(id);
  }

  // 3. Regular PNG via WIC -> DXGI_FORMAT_B8G8R8A8_UNORM + premultiplied RGBA readback
  {
    uint8_t *png = NULL;
    size_t len = 0;
    CHECK(make_wic_png_2x2(&png, &len) == 1);
    if (png) {
      test_mb_len = len;
      int id = mb_host_image_load_bytes(png, 64);
      free(png);
      double info[4] = {};
      CHECK(wait_image(id, info) == 1);
      CHECK(info[0] == 2.0 && info[1] == 2.0);
      uint8_t out[2 * 2 * 4] = {};
      test_mb_len = sizeof(out);
      CHECK(mb_host_image_pixels(id, out) == 1);
      // Pixel 0: straight (200,100,50,128) -> premul ~(100,50,25,128)
      CHECK(out[0] >= 99 && out[0] <= 101);
      CHECK(out[1] >= 49 && out[1] <= 51);
      CHECK(out[2] >= 24 && out[2] <= 26);
      CHECK(out[3] == 128);
      // Pixel 1: opaque (10,200,40,255)
      CHECK(out[4] == 10 && out[5] == 200 && out[6] == 40 && out[7] == 255);
      mb_host_image_free(id);
    }
  }

  // 4. Malformed MBRAWPRE vectors fail with state == -1
  {
    mb_images_tell(told_cb);  // (what came before told)
    g_told_n = 0;
    const uint8_t trunc_hdr[12] = {'M', 'B', 'R', 'A', 'W', 'P', 'R', 'E', 1, 0, 0, 0};
    test_mb_len = sizeof(trunc_hdr);
    int id0 = mb_host_image_load_bytes((uint8_t *)trunc_hdr, 64);
    double info[4] = {};
    CHECK(mb_host_image_info(id0, info) == -1);  // (at once)
    mb_host_image_free(id0);

    struct { uint32_t w, h; size_t pay; } bads[] = {
        {2, 2, 12},
        {0, 2, 0},
        {2, 0, 0},
        {16385, 1, 0},
        {65536, 65536, 0},
        {1, 1, 5},
    };
    for (size_t i = 0; i < sizeof(bads) / sizeof(bads[0]); i++) {
      size_t len = 0;
      uint8_t *b = make_raw_premul(bads[i].w, bads[i].h, bads[i].pay, &len);
      test_mb_len = len;
      int id = mb_host_image_load_bytes(b, 64);
      free(b);
      CHECK(mb_host_image_info(id, info) == -1);  // (at once)
      mb_host_image_free(id);
    }
    mb_images_tell(told_cb);
    CHECK(g_told_n == 0);
  }

  // 5. Catmull-Rom mip chain (cr_mips.h): premul clamp, opaque alpha=255, sharpness, odd sizes
  {
    CHECK(mb_cr_mip_count(1, 1) == 1);
    CHECK(mb_cr_mip_count(64, 32) == 7);
    // Steep alpha step: left 4 cols transparent (0,0,0,0), right 4 cols opaque white (255,255,255,255)
    uint8_t src[8 * 4 * 4];
    for (int y = 0; y < 4; y++) {
      for (int x = 0; x < 8; x++) {
        uint8_t *p = src + (y * 8 + x) * 4;
        uint8_t v = x >= 4 ? 255 : 0;
        p[0] = v; p[1] = v; p[2] = v; p[3] = v;
      }
    }
    uint8_t tmp[8 * 4 * 4] = {};
    uint8_t dst_premul[4 * 2 * 4] = {};
    mb_cr_mip_step(src, 8, 4, dst_premul, tmp, 0);
    for (int i = 0; i < 4 * 2; i++) {
      uint8_t *p = dst_premul + i * 4;
      CHECK(p[0] <= p[3] && p[1] <= p[3] && p[2] <= p[3]);
    }
    uint8_t dst_opaque[4 * 2 * 4] = {};
    mb_cr_mip_step(src, 8, 4, dst_opaque, tmp, 1);
    for (int i = 0; i < 4 * 2; i++) CHECK(dst_opaque[i * 4 + 3] == 255);
    // Odd dimensions (5x3 -> 2x1) preserve constant color
    uint8_t odd_src[5 * 3 * 4];
    for (int i = 0; i < 5 * 3; i++) {
      odd_src[i * 4 + 0] = 60; odd_src[i * 4 + 1] = 90; odd_src[i * 4 + 2] = 120; odd_src[i * 4 + 3] = 200;
    }
    uint8_t odd_dst[2 * 1 * 4] = {};
    mb_cr_mip_step(odd_src, 5, 3, odd_dst, tmp, 0);
    for (int i = 0; i < 2; i++) {
      CHECK(odd_dst[i * 4 + 0] == 60 && odd_dst[i * 4 + 1] == 90 &&
            odd_dst[i * 4 + 2] == 120 && odd_dst[i * 4 + 3] == 200);
    }
    // Bit-exactness of SIMD + rolling ring buffer vs scalar 2-pass reference across odd/even/unaligned/banded sizes
    struct CrDim { int w, h; };
    const CrDim dims[] = {
        {1, 1}, {1, 2}, {2, 1}, {2, 2}, {3, 3}, {5, 3}, {7, 5}, {10, 10}, {11, 11}, {13, 9},
        {17, 1}, {1, 17}, {31, 33}, {64, 64}, {100, 75}, {257, 129},
    };
    uint32_t rng = 0x9E3779B9u;
    for (size_t di = 0; di < sizeof(dims) / sizeof(dims[0]); di++) {
      int w = dims[di].w, h = dims[di].h;
      int nw = w > 1 ? (w >> 1) : 1;
      int nh = h > 1 ? (h >> 1) : 1;
      uint8_t *raw = (uint8_t *)malloc((size_t)w * (size_t)h * 4u + 16u);
      uint8_t *in_px = raw + 2;  // 2-byte aligned like a 54-byte BMP header offset
      for (size_t bi = 0; bi < (size_t)w * (size_t)h * 4u; bi++) {
        rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5;
        in_px[bi] = (uint8_t)(rng & 0xFFu);
      }
      uint8_t *ref_tmp = (uint8_t *)malloc((size_t)nw * (size_t)h * 4u);
      uint8_t *ref_dst = (uint8_t *)malloc((size_t)nw * (size_t)nh * 4u);
      uint8_t *got_dst = (uint8_t *)malloc((size_t)nw * (size_t)nh * 4u);
      uint8_t *band_dst = (uint8_t *)malloc((size_t)nw * (size_t)nh * 4u);
      uint8_t *ring = (uint8_t *)malloc(mb_cr_mip_ring_bytes(w));
      uint8_t *tight_tmp = (uint8_t *)malloc((size_t)nw * (size_t)h * 4u);
      for (int opaque = 0; opaque <= 1; opaque++) {
        // Inline scalar 2-pass reference
        for (int y = 0; y < h; y++) {
          const uint8_t *r = in_px + (size_t)y * (size_t)w * 4u;
          uint8_t *out = ref_tmp + (size_t)y * (size_t)nw * 4u;
          if (w == 1) {
            memcpy(out, r, 4);
            if (opaque) out[3] = 255;
          } else {
            for (int x = 0; x < nw; x++) {
              int x0 = x * 2;
              int xm1 = x0 > 0 ? x0 - 1 : 0;
              int xp1 = x0 + 1 < w ? x0 + 1 : w - 1;
              int xp2 = x0 + 2 < w ? x0 + 2 : w - 1;
              mb_cr_pixel_scalar(r + (size_t)xm1 * 4u, r + (size_t)x0 * 4u, r + (size_t)xp1 * 4u,
                                 r + (size_t)xp2 * 4u, out + (size_t)x * 4u, opaque);
            }
          }
        }
        for (int y = 0; y < nh; y++) {
          uint8_t *out = ref_dst + (size_t)y * (size_t)nw * 4u;
          if (h == 1) {
            memcpy(out, ref_tmp, (size_t)nw * 4u);
          } else {
            int y0 = y * 2;
            int ym1 = y0 > 0 ? y0 - 1 : 0;
            int yp1 = y0 + 1 < h ? y0 + 1 : h - 1;
            int yp2 = y0 + 2 < h ? y0 + 2 : h - 1;
            const uint8_t *ra = ref_tmp + (size_t)ym1 * (size_t)nw * 4u;
            const uint8_t *rb = ref_tmp + (size_t)y0 * (size_t)nw * 4u;
            const uint8_t *rc = ref_tmp + (size_t)yp1 * (size_t)nw * 4u;
            const uint8_t *rd = ref_tmp + (size_t)yp2 * (size_t)nw * 4u;
            for (int x = 0; x < nw; x++) {
              mb_cr_pixel_scalar(ra + (size_t)x * 4u, rb + (size_t)x * 4u, rc + (size_t)x * 4u,
                                 rd + (size_t)x * 4u, out + (size_t)x * 4u, opaque);
            }
          }
        }
        memset(got_dst, 0xCC, (size_t)nw * (size_t)nh * 4u);
        mb_cr_mip_step(in_px, w, h, got_dst, tight_tmp, opaque);
        CHECK(memcmp(ref_dst, got_dst, (size_t)nw * (size_t)nh * 4u) == 0);

        memset(band_dst, 0xCC, (size_t)nw * (size_t)nh * 4u);
        int nb = nh >= 4 ? 4 : 1;
        for (int b = 0; b < nb; b++) {
          int y0 = (nh * b) / nb;
          int y1 = (nh * (b + 1)) / nb;
          mb_cr_mip_step_rows(in_px, w, h, band_dst, y0, y1, ring, opaque);
        }
        CHECK(memcmp(ref_dst, band_dst, (size_t)nw * (size_t)nh * 4u) == 0);
      }
      free(tight_tmp);
      free(ring);
      free(band_dst);
      free(got_dst);
      free(ref_dst);
      free(ref_tmp);
      free(raw);
    }
  }

  // 6. WIC decode keeps native pixels within 2x of max_px (avoids double-resampling across buckets)
  {
    uint8_t bgra16[16 * 16 * 4];
    for (int i = 0; i < 16 * 16; i++) {
      bgra16[i * 4 + 0] = 30; bgra16[i * 4 + 1] = 150; bgra16[i * 4 + 2] = 220; bgra16[i * 4 + 3] = 255;
    }
    IWICImagingFactory *wic = NULL;
    IStream *stream = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    uint8_t *png16 = NULL;
    size_t len16 = 0;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
        SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &stream)) &&
        SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
        SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) &&
        SUCCEEDED(enc->CreateNewFrame(&frame, NULL)) &&
        SUCCEEDED(frame->Initialize(NULL)) &&
        SUCCEEDED(frame->SetSize(16, 16)) &&
        SUCCEEDED(frame->SetPixelFormat(&fmt)) &&
        SUCCEEDED(frame->WritePixels(16, 16 * 4, (UINT)sizeof(bgra16), bgra16)) &&
        SUCCEEDED(frame->Commit()) &&
        SUCCEEDED(enc->Commit())) {
      HGLOBAL hg = NULL;
      STATSTG st = {};
      if (SUCCEEDED(GetHGlobalFromStream(stream, &hg)) && SUCCEEDED(stream->Stat(&st, STATFLAG_NONAME))) {
        len16 = (size_t)st.cbSize.QuadPart;
        const void *p = GlobalLock(hg);
        png16 = (uint8_t *)malloc(len16 ? len16 : 1);
        if (p && png16) memcpy(png16, p, len16);
        if (p) GlobalUnlock(hg);
      }
    }
    if (frame) frame->Release();
    if (enc) enc->Release();
    if (stream) stream->Release();
    if (wic) wic->Release();
    CHECK(png16 != NULL && len16 > 0);
    if (png16) {
      double info[4] = {};
      test_mb_len = len16;
      int id_keep = mb_host_image_load_bytes(png16, 8);
      CHECK(wait_image(id_keep, info) == 1);
      CHECK(info[0] == 16.0 && info[1] == 16.0 && info[2] == 16.0 && info[3] == 16.0);
      mb_host_image_free(id_keep);

      test_mb_len = len16;
      int id_scale = mb_host_image_load_bytes(png16, 4);
      CHECK(wait_image(id_scale, info) == 1);
      CHECK(info[0] == 4.0 && info[1] == 4.0 && info[2] == 16.0 && info[3] == 16.0);
      mb_host_image_free(id_scale);
      free(png16);
    }
  }

  // 7. mb_clipboard_image_prepare: a BMP (no PNG) made both a PNG ending exactly at its memory's end and a bottom-up
  //    32-bit CF_DIB of its pixels; a JPEG with EXIF orientation 6 turned upright first (16 × 8 stored, left red /
  //    right blue: 8 × 16 upright, red on top); bytes no decoder reads give nothing.
  {
    size_t len = 0;
    uint8_t *bmp = make_raw_bmp(3, 2, 200, 100, 50, &len);
    HGLOBAL png = NULL, dib = NULL;
    CHECK(mb_clipboard_image_prepare(bmp, len, &png, &dib) == 1);
    CHECK(png != NULL && dib != NULL);
    UINT pw = 0, ph = 0;
    uint8_t ptop[4] = {}, pbot[4] = {};
    if (png) {
      CHECK(clip_png_info(png, &pw, &ph, ptop, pbot) == 1);
      CHECK(pw == 3 && ph == 2);
      CHECK(ptop[0] == 50 && ptop[1] == 100 && ptop[2] == 200 && ptop[3] == 255);
      GlobalFree(png);
    }
    LONG dw = 0, dh = 0;
    uint8_t dbot[4] = {}, dtop[4] = {};
    if (dib) {
      CHECK(clip_dib_info(dib, &dw, &dh, dbot, dtop) == 1);
      CHECK(dw == 3 && dh == 2);
      CHECK(dtop[0] == 50 && dtop[1] == 100 && dtop[2] == 200 && dtop[3] == 255);
      GlobalFree(dib);
    }
    // (the DIB alone asked for, as mb_dib_of_png asks)
    HGLOBAL dib_only = NULL;
    CHECK(mb_clipboard_image_prepare(bmp, len, NULL, &dib_only) == 1 && dib_only != NULL);
    if (dib_only) GlobalFree(dib_only);
    free(bmp);

    const UINT JW = 16, JH = 8;
    uint8_t jbgra[16 * 8 * 4];
    for (UINT y = 0; y < JH; y++) {
      for (UINT x = 0; x < JW; x++) {
        uint8_t *c = jbgra + ((size_t)y * JW + x) * 4u;
        int red = x < JW / 2;
        c[0] = (uint8_t)(red ? 20 : 230);
        c[1] = 20;
        c[2] = (uint8_t)(red ? 230 : 20);
        c[3] = 255;
      }
    }
    uint8_t *jpg = NULL;
    size_t jlen = 0;
    CHECK(make_wic_image(GUID_ContainerFormatJpeg, jbgra, JW, JH, 6, &jpg, &jlen) == 1);
    if (jpg) {
      png = dib = NULL;
      CHECK(mb_clipboard_image_prepare(jpg, jlen, &png, &dib) == 1);
      CHECK(png != NULL && dib != NULL);
      if (png) {
        CHECK(clip_png_info(png, &pw, &ph, ptop, pbot) == 1);
        printf("win_image_test: jpeg exif6 png %ux%u top=(%u,%u,%u) bottom=(%u,%u,%u)\n", pw, ph, (unsigned)ptop[2],
               (unsigned)ptop[1], (unsigned)ptop[0], (unsigned)pbot[2], (unsigned)pbot[1], (unsigned)pbot[0]);
        CHECK(pw == JH && ph == JW);
        CHECK(ptop[2] > 180 && ptop[0] < 80);  // red on top
        CHECK(pbot[0] > 180 && pbot[2] < 80);  // blue at the bottom
        GlobalFree(png);
      }
      if (dib) {
        CHECK(clip_dib_info(dib, &dw, &dh, dbot, dtop) == 1);
        CHECK(dw == (LONG)JH && dh == (LONG)JW);
        CHECK(dtop[2] > 180 && dtop[0] < 80);
        CHECK(dbot[0] > 180 && dbot[2] < 80);
        GlobalFree(dib);
      }
      free(jpg);
    }

    static const uint8_t junk[32] = {'n', 'o', 't', ' ', 'a', 'n', ' ', 'i', 'm', 'a', 'g', 'e', 1, 2, 3, 4,
                                     5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20};
    png = dib = (HGLOBAL)1;
    CHECK(mb_clipboard_image_prepare(junk, sizeof junk, &png, &dib) == 0);
    CHECK(png == NULL && dib == NULL);
    CHECK(mb_clipboard_image_prepare(junk, 0, &png, &dib) == 0);
    CHECK(mb_clipboard_image_prepare(NULL, 8, &png, &dib) == 0);
  }

  // 4. Device-lost SRV invalidation & full reload recovery on device restore:
  //    mb_image_device_lost() drops old-device SRVs without permanently marking live images as failed (-1),
  //    and mb_image_device_restored() re-decodes them onto the new device generation (parity with Web host).
  {
    size_t rlen = 0;
    uint8_t *raw = make_raw_premul(4, 4, 4u * 4u * 4u, &rlen);
    for (int p = 0; p < 16; p++) {
      raw[16 + p * 4 + 0] = 200;
      raw[16 + p * 4 + 1] = 100;
      raw[16 + p * 4 + 2] = 50;
      raw[16 + p * 4 + 3] = 255;
    }
    test_mb_len = rlen;
    int rid = mb_host_image_load_bytes(raw, 64);
    free(raw);
    double rinfo[4] = {};
    CHECK(wait_image(rid, rinfo) == 1);
    CHECK(mb_image_srv(rid) != NULL);

    uint64_t gen0 = mb_image_generation();
    uint64_t fgen0 = mb_image_free_generation();
    g_test_dev_gen++;
    mb_image_device_lost();
    CHECK(mb_image_generation() > gen0);
    CHECK(mb_image_free_generation() > fgen0);
    for (int i = 1; i < nimgs; i++) {
      CHECK(mb_image_srv(i) == NULL);
    }
    // Live image stays reloadable (state == 0), NOT permanently failed (-1).
    CHECK(mb_host_image_info(rid, rinfo) == 0);

    // Restore device -> image re-decodes onto new generation and becomes ready (state == 1) again.
    g_test_dev_gen++;
    mb_image_device_restored();
    CHECK(wait_image(rid, rinfo) == 1);
    CHECK(mb_image_srv(rid) != NULL);
    CHECK(rinfo[0] == 4.0 && rinfo[1] == 4.0);

    // Corrupt bytes must fail immediately (-1) even on a live device (no infinite retry loop).
    static const uint8_t bad_bytes[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    test_mb_len = sizeof bad_bytes;
    int bid = mb_host_image_load_bytes((moonbit_bytes_t)bad_bytes, 64);
    CHECK(wait_image(bid, rinfo) == -1);
    mb_host_image_free(rid);
    mb_host_image_free(bid);

    // >2 MiB byte-backed image (unretained in C++): device loss keeps state == 0 while device is dead;
    // mb_image_device_restored() flips state to -2 and queues the eviction notice so Pion re-uploads onto the live device.
    const uint32_t bw = 1024, bh = 513;
    const size_t blen = 16 + (size_t)bw * bh * 4;
    uint8_t *big_raw = (uint8_t *)calloc(1, blen);
    CHECK(big_raw != NULL);
    memcpy(big_raw, "MBRAWPRE", 8);
    memcpy(big_raw + 8, &bw, 4);
    memcpy(big_raw + 12, &bh, 4);
    test_mb_len = blen;
    int big_id = mb_host_image_load_bytes(big_raw, 1024);
    free(big_raw);
    CHECK(wait_image(big_id, rinfo) == 1);
    CHECK(mb_image_srv(big_id) != NULL);
    static int g_evict_notified = 0;
    static int g_evict_target = 0;
    static int32_t g_evict_state = 0;
    g_evict_notified = 0;
    g_evict_target = big_id;
    g_evict_state = 0;
    mb_outside_fn evict_cb = +[](int32_t kind, int32_t id, int32_t state) {
      if (kind == MB_OUTSIDE_IMAGE && id == g_evict_target) {
        g_evict_notified++;
        g_evict_state = state;
      }
    };
    mb_images_tell(evict_cb);  // drain initial ready notice
    g_evict_notified = 0;
    g_evict_state = 0;
    g_test_dev_gen++;
    mb_image_device_lost();
    CHECK(mb_host_image_info(big_id, rinfo) == 0);  // stays pending while device is dead
    mb_images_tell(evict_cb);
    CHECK(g_evict_notified == 0);  // deferred until device is restored
    g_test_dev_gen++;
    mb_image_device_restored();
    mb_images_tell(evict_cb);
    CHECK(g_evict_notified == 1 && g_evict_state == -2);
    CHECK(mb_host_image_info(big_id, rinfo) == -2);
    mb_host_image_free(big_id);
  }

  // Memory out: no image (0) and no document (0), those had before as they were; then loaded as before.
  {
    int was_n = nimgs, was_cap = img_cap;
    Image *was_imgs = imgs;
    uint8_t one[4] = {1, 2, 3, 4};
    test_image_oom = 1;
    CHECK(mb_host_image_load_raw_bytes(one, sizeof one, 16) == 0);  // (its Job refused)
    CHECK(mb_host_pdf_page_load(0, 0, 16) == 0);
    test_image_oom = 0;
    CHECK(nimgs == was_n && imgs == was_imgs);
    // (the images' array made to grow, and refused: its Job let go of, the array as it was)
    img_cap = nimgs;
    test_image_oom = 1;
    Job *j = (Job *)calloc(1, sizeof(Job));
    j->data = (uint8_t *)malloc(4);
    memcpy(j->data, one, 4);
    j->len = 4;
    CHECK(start(j) == 0);
    test_image_oom = 0;
    img_cap = was_cap;
    CHECK(nimgs == was_n && imgs == was_imgs);
    // PDFs' array refused: no document, the Pdf let go of
    int was_pdfs = npdfs, was_pdf_cap = pdf_cap;
    pdf_cap = npdfs;
    test_mb_len = 4;
    test_image_oom = 1;
    CHECK(mb_host_pdf_open(one) == 0);
    test_image_oom = 0;
    pdf_cap = was_pdf_cap;
    CHECK(npdfs == (was_pdfs ? was_pdfs : 1));  // (0 is no document: the first id taken as none)
    printf("win_image_test: out-of-memory paths ok\n");
  }

  // 10. draw_marks on Windows (WIC + Direct2D + DirectWrite): box, arrow, pen, words (with halo), numbered pins,
  //     scaled coordinate space, determinism, EXIF orientation 6 JPEG, and error handling.
  {
    auto wait_marks = [](int32_t id) -> int32_t {
      for (int i = 0; i < 2000; i++) {
        int32_t st = mb_host_marks_state(id);
        if (st != 0) return st;
        Sleep(1);
      }
      return 0;
    };
    static int mk_told_n = 0, mk_told_id = 0, mk_told_st = 0;
    auto mk_cb = [](int32_t kind, int32_t id, int32_t state) {
      if (kind != MB_OUTSIDE_MARKS) return;
      mk_told_n++;
      mk_told_id = id;
      mk_told_st = state;
    };

    const UINT MW = 120, MH = 80;
    uint8_t *base_bgra = (uint8_t *)malloc((size_t)MW * MH * 4u);
    for (UINT i = 0; i < MW * MH; i++) {
      base_bgra[i * 4 + 0] = 32;  // B
      base_bgra[i * 4 + 1] = 32;  // G
      base_bgra[i * 4 + 2] = 32;  // R
      base_bgra[i * 4 + 3] = 255; // A
    }
    uint8_t *src_png = NULL;
    size_t src_len = 0;
    CHECK(make_wic_image(GUID_ContainerFormatPng, base_bgra, MW, MH, 0, &src_png, &src_len) == 1);
    free(base_bgra);

    const char *json =
        "{\"w\":60,\"h\":40,\"marks\":["
        "{\"kind\":\"box\",\"color\":4278190335,\"halo\":4294967295,\"w\":2,\"pts\":[5,5,25,20],\"n\":1},"
        "{\"kind\":\"arrow\",\"color\":16711935,\"halo\":4294967295,\"w\":2,\"pts\":[30,10,55,30],\"n\":2},"
        "{\"kind\":\"pen\",\"color\":65535,\"halo\":4294967295,\"w\":2,\"pts\":[4,32,12,26,20,34,28,28],\"n\":0},"
        "{\"kind\":\"words\",\"color\":4294902015,\"halo\":255,\"w\":8,\"pts\":[30,4],\"text\":\"Hi测试\",\"n\":0}"
        "]}";

    if (src_png) {
      mk_told_n = 0;
      int32_t j1 = mb_marks_start_raw(src_png, src_len, json, strlen(json));
      CHECK(j1 > 0);
      CHECK(wait_marks(j1) == 1);
      mb_marks_tell(mk_cb);
      CHECK(mk_told_n == 1 && mk_told_id == j1 && mk_told_st == 1);
      // Telling again should not double-notify
      mb_marks_tell(mk_cb);
      CHECK(mk_told_n == 1);

      uint8_t *out1 = NULL;
      size_t out1_len = 0;
      CHECK(mb_marks_take_png_raw(j1, &out1, &out1_len) == 1);
      CHECK(out1 != NULL && out1_len > 32);
      CHECK(out1_len >= 8 && out1[0] == 0x89 && out1[1] == 'P' && out1[2] == 'N' && out1[3] == 'G');
      // After taking, slot is cleared
      CHECK(mb_host_marks_state(j1) == -1);
      uint8_t *again = NULL;
      size_t again_len = 0;
      CHECK(mb_marks_take_png_raw(j1, &again, &again_len) == 0);

      // Decode output PNG via WIC and verify exact dimensions + modified pixels
      if (out1) {
        IWICImagingFactory *wic = NULL;
        IWICStream *st = NULL;
        IWICBitmapDecoder *dec = NULL;
        IWICBitmapFrameDecode *fr = NULL;
        IWICFormatConverter *cv = NULL;
        UINT ow = 0, oh = 0;
        if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
            SUCCEEDED(wic->CreateStream(&st)) && SUCCEEDED(st->InitializeFromMemory(out1, (DWORD)out1_len)) &&
            SUCCEEDED(wic->CreateDecoderFromStream(st, NULL, WICDecodeMetadataCacheOnDemand, &dec)) &&
            SUCCEEDED(dec->GetFrame(0, &fr)) && SUCCEEDED(fr->GetSize(&ow, &oh)) &&
            SUCCEEDED(wic->CreateFormatConverter(&cv)) &&
            SUCCEEDED(cv->Initialize(fr, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0.0,
                                     WICBitmapPaletteTypeCustom))) {
          CHECK(ow == MW && oh == MH);
          uint8_t *px = (uint8_t *)malloc((size_t)ow * oh * 4u);
          if (px && SUCCEEDED(cv->CopyPixels(NULL, ow * 4, ow * oh * 4, px))) {
            int changed = 0;
            for (UINT i = 0; i < ow * oh; i++) {
              if (px[i * 4 + 0] != 32 || px[i * 4 + 1] != 32 || px[i * 4 + 2] != 32) changed++;
            }
            CHECK(changed > 200);
            // Bottom-right corner (119, 79) untouched
            uint8_t *br = px + ((size_t)(oh - 1) * ow + (ow - 1)) * 4u;
            CHECK(br[0] == 32 && br[1] == 32 && br[2] == 32 && br[3] == 255);
          }
          free(px);
        } else {
          CHECK(0);
        }
        if (cv) cv->Release();
        if (fr) fr->Release();
        if (dec) dec->Release();
        if (st) st->Release();
        if (wic) wic->Release();
      }

      // Determinism: second run produces byte-identical PNG
      int32_t j2 = mb_marks_start_raw(src_png, src_len, json, strlen(json));
      CHECK(j2 > 0 && wait_marks(j2) == 1);
      uint8_t *out2 = NULL;
      size_t out2_len = 0;
      CHECK(mb_marks_take_png_raw(j2, &out2, &out2_len) == 1);
      CHECK(out1 && out2 && out1_len == out2_len && memcmp(out1, out2, out1_len) == 0);
      free(out1);
      free(out2);

      // EXIF orientation 6 JPEG (16x8 stored -> 8x16 upright)
      const UINT JW = 16, JH = 8;
      uint8_t jbgra[16 * 8 * 4];
      for (UINT i = 0; i < JW * JH; i++) {
        jbgra[i * 4 + 0] = 40; jbgra[i * 4 + 1] = 80; jbgra[i * 4 + 2] = 120; jbgra[i * 4 + 3] = 255;
      }
      uint8_t *jpg = NULL;
      size_t jlen = 0;
      CHECK(make_wic_image(GUID_ContainerFormatJpeg, jbgra, JW, JH, 6, &jpg, &jlen) == 1);
      if (jpg) {
        const char *empty_marks = "{\"w\":8,\"h\":16,\"marks\":[]}";
        int32_t je = mb_marks_start_raw(jpg, jlen, empty_marks, strlen(empty_marks));
        CHECK(je > 0 && wait_marks(je) == 1);
        uint8_t *epng = NULL;
        size_t elen = 0;
        CHECK(mb_marks_take_png_raw(je, &epng, &elen) == 1 && epng != NULL);
        if (epng) {
          HGLOBAL hg = GlobalAlloc(GMEM_MOVEABLE, elen);
          void *dst = hg ? GlobalLock(hg) : NULL;
          if (dst) {
            memcpy(dst, epng, elen);
            GlobalUnlock(hg);
          }
          UINT ew = 0, eh = 0;
          uint8_t t0[4] = {}, b0[4] = {};
          CHECK(hg && clip_png_info(hg, &ew, &eh, t0, b0) == 1);
          CHECK(ew == JH && eh == JW);
          if (hg) GlobalFree(hg);
          free(epng);
        }
        free(jpg);
      }

      // Error handling: invalid JSON and invalid image bytes
      mk_told_n = 0;
      int32_t jbad_json = mb_marks_start_raw(src_png, src_len, "{not json", 9);
      CHECK(jbad_json > 0 && wait_marks(jbad_json) == -1);
      mb_marks_tell(mk_cb);
      CHECK(mk_told_n == 1 && mk_told_id == jbad_json && mk_told_st == -1);
      uint8_t *bpng = NULL;
      size_t blen = 0;
      CHECK(mb_marks_take_png_raw(jbad_json, &bpng, &blen) == 0);

      static const uint8_t junk[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
      int32_t jbad_img = mb_marks_start_raw(junk, sizeof junk, "{\"marks\":[]}", 12);
      CHECK(jbad_img > 0 && wait_marks(jbad_img) == -1);
      CHECK(mb_marks_take_png_raw(jbad_img, &bpng, &blen) == 0);
      CHECK(mb_host_marks_state(0) == -1 && mb_host_marks_state(99999) == -1);

      free(src_png);
    }
    printf("win_image_test: draw_marks ok\n");
  }

  g_test_ctx->Release();
  g_test_dev->Release();
  if (SUCCEEDED(co)) CoUninitialize();
  if (failed) return 1;
  printf("win_image_test: OK\n");
  return 0;
}
