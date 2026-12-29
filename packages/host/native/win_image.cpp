// Images on Windows: WIC decodes on a small thread pool straight to the size
// asked for (a scaler over the frame, which the JPEG decoder serves by
// decoding at a reduced size), turned by the EXIF orientation, converted to
// premultiplied BGRA, into a Direct3D 11 texture made right there (device
// methods are free-threaded). http(s) goes through URLDownloadToCacheFile.
// PDFs' pages too (below): drawn by Windows' own (Windows.Data.Pdf) into a PNG
// in memory, which WIC decodes the same way.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <d2d1.h>
#include <dwrite.h>
#include <wincodec.h>
#include <urlmon.h>
#include <shlwapi.h>
#include <shcore.h>
#include <roapi.h>
#include <wrl.h>
#include <wrl/wrappers/corewrappers.h>
#include <windows.data.pdf.h>
#include <windows.storage.streams.h>
#include <windows.ui.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "raw_premul.h"
#include "invar_env.h"
#include "cr_mips.h"
#include "win.h"
#include "win_orient.h"
#include "mini_json.h"

// (the tests fail them on purpose: memory out)
#ifndef MB_IMAGE_REALLOC
#define MB_IMAGE_REALLOC(p, n) realloc((p), (n))
#endif
#ifndef MB_IMAGE_CALLOC
#define MB_IMAGE_CALLOC(n, sz) calloc((n), (sz))
#endif
#ifndef MB_IMAGE_MALLOC
#define MB_IMAGE_MALLOC(n) malloc((n))
#endif

#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "urlmon.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "shcore.lib")
#pragma comment(lib, "runtimeobject.lib")

struct Pdf;

struct Image {
  int state;  // 0 decoding, 1 ready, -1 failed or freed, -2 evicted on GPU device loss (re-upload from caller bytes)
  int w, h, ow, oh;
  ID3D11ShaderResourceView *srv;
  uint64_t dev_gen;  // D3D11 device generation on which `srv` was created
  int untold;  // decoded (or failed), not yet told to the app (mb_images_tell)
  int max_px;
  wchar_t *src;
  uint8_t *data;
  size_t len;
  Pdf *pdf;
  int page;
  int needs_reload;  // 1: re-decode in host on restore; 2: evicted (>2 MiB bytes), notify -2 on restore
  // 1: `data` is a >2 MiB job's own buffer parked (moved, not copied) while no device took it before its first
  // upload, moved back into the retry's job; 0: `data` (if any) is the <= 2 MiB copy kept for every reload.
  uint8_t transient_data;
  int freed;
  uint64_t reload_epoch;
};

struct Job {
  int id, max_px;
  wchar_t *src;  // or
  uint8_t *data;
  size_t len;
  Pdf *pdf;  // or a PDF's page (held while it is drawn)
  int page;
  uint64_t reload_epoch;
  uint64_t start_dev_gen;
};

static ID3D11ShaderResourceView *pdf_draw(IWICImagingFactory *wic, Pdf *p, int page, int max_px, int *w, int *h,
                                          int *ow, int *oh, uint64_t *dev_gen_out);
static void pdf_addref(Pdf *p);
static void pdf_let_go(Pdf *p);
static VOID CALLBACK work(PTP_CALLBACK_INSTANCE, void *arg);

// by id (ids are not reused); the UI thread grows it, workers fill entries in
static Image *imgs;
static int nimgs, img_cap;
// the ids of those finished and not told yet (mb_images_tell), under lock
static int *done_ids;
static int ndone, done_cap;
static CRITICAL_SECTION lock;
static PTP_POOL pool;
static TP_CALLBACK_ENVIRON pool_env;
static int log_times;
static volatile LONG64 g_image_gen = 0;
static volatile LONG64 g_image_free_gen = 0;

static void setup(void) {
  if (pool) return;
  InitializeCriticalSection(&lock);
  pool = CreateThreadpool(NULL);
  // a few at a time, so a grid scrolled fast doesn't keep every core busy
  // with pictures already off screen
  SetThreadpoolThreadMaximum(pool, 3);
  SetThreadpoolThreadMinimum(pool, 1);
  InitializeThreadpoolEnvironment(&pool_env);
  SetThreadpoolCallbackPool(&pool_env, pool);
  const char *b = invar_getenv("INVAR_BENCH");
  log_times = b && atoi(b) != 0;
}

// Image `id` told the app as done (under lock). Memory out: the list as it was, the id not told (the app asks of it by
// mb_host_image_info as it draws).
static void done_push_locked(int id) {
  if (ndone >= done_cap) {
    int cap = done_cap ? done_cap * 2 : 64;
    int *grown = (int *)MB_IMAGE_REALLOC(done_ids, (size_t)cap * sizeof *done_ids);
    if (!grown) return;
    done_ids = grown;
    done_cap = cap;
  }
  done_ids[ndone++] = id;
}

static Job *clone_reload_job_locked(int id, Image *im) {
  if (!im || im->freed || (!im->src && !im->data && !im->pdf)) return NULL;
  Job *j = (Job *)calloc(1, sizeof(Job));
  if (!j) return NULL;
  j->id = id;
  j->max_px = im->max_px;
  j->page = im->page;
  j->reload_epoch = ++im->reload_epoch;
  j->start_dev_gen = mb_render_device_gen();
  if (im->src) {
    size_t n = wcslen(im->src);
    j->src = (wchar_t *)malloc((n + 1) * sizeof(wchar_t));
    if (!j->src) {
      free(j);
      return NULL;
    }
    memcpy(j->src, im->src, (n + 1) * sizeof(wchar_t));
  } else if (im->data && im->transient_data) {
    // (parked >2 MiB bytes: moved into the job, never copied; once uploaded none is kept, a device lost evicts it)
    j->data = im->data;
    j->len = im->len;
    im->data = NULL;
    im->len = 0;
    im->transient_data = 0;
  } else if (im->data) {
    j->len = im->len;
    j->data = (uint8_t *)malloc(im->len ? im->len : 1);
    if (!j->data) {
      free(j);
      return NULL;
    }
    if (im->len) memcpy(j->data, im->data, im->len);
  } else if (im->pdf) {
    pdf_addref(im->pdf);
    j->pdf = im->pdf;
  }
  im->needs_reload = 0;
  im->state = 0;
  return j;
}

static void finish(int id, int state, int w, int h, int ow, int oh, ID3D11ShaderResourceView *srv, uint64_t dev_gen,
                   uint64_t job_epoch, uint64_t start_dev_gen);

// A job's end. `job_data` (the job's own bytes, `job_len` long; NULL: none to give) is taken (*job_data NULL) when no
// device took a byte image that keeps no copy (>2 MiB): parked in the image until a device is there to try it again.
static void finish_with_data(int id, int state, int w, int h, int ow, int oh, ID3D11ShaderResourceView *srv,
                             uint64_t dev_gen, uint64_t job_epoch, uint64_t start_dev_gen, uint8_t **job_data,
                             size_t job_len) {
  Job *retry = NULL;
  uint8_t *drop_data = NULL;
  int wake = 0;
  EnterCriticalSection(&lock);
  Image *im = (id > 0 && id < nimgs) ? &imgs[id] : NULL;
  if (im && !im->freed && im->reload_epoch == job_epoch && im->state == 0) {
    uint64_t cur_gen = mb_render_device_gen();
    ID3D11Device *live = NULL;
    int device_mismatch = 0;
    if (srv && dev_gen != cur_gen) {
      device_mismatch = 1;
    } else if (!srv) {
      uint64_t live_gen = cur_gen;
      live = (ID3D11Device *)mb_render_device_acquire(&live_gen);
      // Only defer/retry a failed decode if the device actually changed, published in between, or is currently unavailable.
      if (!live || cur_gen != start_dev_gen || live_gen != start_dev_gen) device_mismatch = 1;
    }
    if (device_mismatch && !im->src && !im->data && !im->pdf && job_data && *job_data) {
      im->data = *job_data;
      im->len = job_len;
      im->transient_data = 1;
      *job_data = NULL;
    }
    if (device_mismatch && (im->src || im->data || im->pdf)) {
      im->needs_reload = 1;
      if (!live && srv) live = (ID3D11Device *)mb_render_device_acquire(NULL);
      if (live) retry = clone_reload_job_locked(id, im);
    } else {
      im->state = state;
      im->w = w;
      im->h = h;
      im->ow = ow;
      im->oh = oh;
      im->srv = srv;
      im->dev_gen = dev_gen;
      im->untold = 1;
      im->needs_reload = 0;
      if (im->transient_data) {
        // (never left parked past the end: a buffer only a retry may use)
        drop_data = im->data;
        im->data = NULL;
        im->len = 0;
        im->transient_data = 0;
      }
      if (state == 1) InterlockedIncrement64(&g_image_gen);
      srv = NULL;
      done_push_locked(id);
      wake = 1;
    }
    if (live) live->Release();
  }
  LeaveCriticalSection(&lock);
  free(drop_data);
  if (srv) srv->Release();  // freed or superseded by device rebuild meanwhile
  if (retry) {
    if (!TrySubmitThreadpoolCallback(work, retry, &pool_env)) {
      uint64_t ep = retry->reload_epoch;
      uint64_t sgen = retry->start_dev_gen;
      int rid = retry->id;
      if (retry->pdf) pdf_let_go(retry->pdf);
      free(retry->src);
      free(retry->data);
      free(retry);
      finish(rid, -1, 0, 0, 0, 0, NULL, 0, ep, sgen);
    }
    return;
  }
  if (wake) mb_app_wake();
}

static void finish(int id, int state, int w, int h, int ow, int oh, ID3D11ShaderResourceView *srv, uint64_t dev_gen,
                   uint64_t job_epoch, uint64_t start_dev_gen) {
  finish_with_data(id, state, w, h, ow, oh, srv, dev_gen, job_epoch, start_dev_gen, NULL, 0);
}

struct CrMipBand {
  const uint8_t *prev;
  int mw, mh;
  uint8_t *dst;
  int y_start, y_end;
  uint8_t *ring4;
  int opaque;
};

static void CALLBACK cr_mip_band_cb(PTP_CALLBACK_INSTANCE, void *ctx, PTP_WORK) {
  CrMipBand *b = (CrMipBand *)ctx;
  mb_cr_mip_step_rows(b->prev, b->mw, b->mh, b->dst, b->y_start, b->y_end, b->ring4, b->opaque);
}

// Separable Catmull-Rom ([-1, 9, 9, -1] / 16) mip chain: keeps thin text and 1px UI lines sharp when scaled below 50%.
static UINT build_mips_cr(const uint8_t *base, UINT dw, UINT dh, D3D11_SUBRESOURCE_DATA inits[16],
                          uint8_t *mip_bufs[16], int opaque) {
  UINT mips = (UINT)mb_cr_mip_count((int)dw, (int)dh);
  inits[0] = {base, dw * 4, 0};
  UINT mw = dw, mh = dh;
  const uint8_t *prev = base;
  int max_nt = ((size_t)dw * (size_t)dh >= 131072u && dh >= 64) ? 4 : 1;
  if (max_nt > 1) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    int cpus = si.dwNumberOfProcessors > 1 ? (int)si.dwNumberOfProcessors : 1;
    if (cpus < max_nt) max_nt = cpus;
  }
  size_t ring_stride = mb_cr_mip_ring_bytes((int)dw);
  uint8_t *tmp = mips > 1 ? (uint8_t *)malloc(ring_stride * (size_t)max_nt) : NULL;
  for (UINT level = 1; level < mips; level++) {
    UINT nw = mw > 1 ? (mw >> 1) : 1;
    UINT nh = mh > 1 ? (mh >> 1) : 1;
    uint8_t *dst = (uint8_t *)malloc((size_t)nw * nh * 4u);
    if (!dst || !tmp) {
      free(dst);
      mips = level;
      break;
    }
    mip_bufs[level] = dst;
    if (max_nt > 1 && (size_t)mw * (size_t)mh >= 131072u && nh >= 32) {
      // Fan out on the OS default threadpool (never the 3-thread image decode pool) to avoid nested-wait deadlocks.
      CrMipBand bands[4];
      PTP_WORK works[4] = {};
      for (int i = 0; i < max_nt; i++) {
        int y0 = ((int)nh * i) / max_nt;
        int y1 = ((int)nh * (i + 1)) / max_nt;
        bands[i] = {prev, (int)mw, (int)mh, dst, y0, y1, tmp + (size_t)i * ring_stride, opaque};
        if (i > 0) {
          works[i] = CreateThreadpoolWork(cr_mip_band_cb, &bands[i], NULL);
          if (works[i]) SubmitThreadpoolWork(works[i]);
        }
      }
      mb_cr_mip_step_rows(bands[0].prev, bands[0].mw, bands[0].mh, bands[0].dst, bands[0].y_start, bands[0].y_end,
                          bands[0].ring4, bands[0].opaque);
      for (int i = 1; i < max_nt; i++) {
        if (works[i]) {
          WaitForThreadpoolWorkCallbacks(works[i], FALSE);
          CloseThreadpoolWork(works[i]);
        } else {
          mb_cr_mip_step_rows(bands[i].prev, bands[i].mw, bands[i].mh, bands[i].dst, bands[i].y_start, bands[i].y_end,
                              bands[i].ring4, bands[i].opaque);
        }
      }
    } else {
      mb_cr_mip_step_rows(prev, (int)mw, (int)mh, dst, 0, (int)nh, tmp, opaque);
    }
    inits[level] = {dst, nw * 4, 0};
    prev = dst;
    mw = nw;
    mh = nh;
  }
  free(tmp);
  return mips;
}

static ID3D11ShaderResourceView *decode(IWICImagingFactory *wic, IWICBitmapDecoder *dec, int max_px,
                                        int *w, int *h, int *ow, int *oh, uint64_t *dev_gen_out) {
  *dev_gen_out = 0;
  IWICBitmapFrameDecode *frame = NULL;
  IWICBitmapScaler *scaler = NULL;
  IWICFormatConverter *conv = NULL;
  IWICBitmapFlipRotator *turn = NULL;
  ID3D11Texture2D *tex = NULL;
  ID3D11ShaderResourceView *srv = NULL;
  uint8_t *px = NULL;
  UINT sw = 0, sh = 0;
  if (FAILED(dec->GetFrame(0, &frame)) || FAILED(frame->GetSize(&sw, &sh)) || !sw || !sh) goto done;
  {
    UINT16 o = orientation(frame);
    int turned = o >= 5;
    *ow = (int)(turned ? sh : sw);
    *oh = (int)(turned ? sw : sh);
    UINT big = sw > sh ? sw : sh;
    // Keep native pixels across adjacent power-of-2 buckets (up to 4096) so the GPU resampler scales once directly
    // instead of double-resampling through WIC and the GPU.
    double k = (big <= 4096 && max_px > 0 && big <= (UINT)max_px * 2) ? 1.0 : fmin(1.0, max_px / (double)big);
    UINT tw = (UINT)lround(sw * k), th = (UINT)lround(sh * k);
    if (!tw) tw = 1;
    if (!th) th = 1;
    IWICBitmapSource *src = frame;
    if (k < 1) {
      if (FAILED(wic->CreateBitmapScaler(&scaler)) ||
          FAILED(scaler->Initialize(frame, tw, th, WICBitmapInterpolationModeHighQualityCubic)))
        goto done;
      src = scaler;
    }
    if (FAILED(wic->CreateFormatConverter(&conv)) ||
        FAILED(conv->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, NULL, 0,
                                WICBitmapPaletteTypeCustom)))
      goto done;
    src = conv;
    if (o != 1) {
      if (FAILED(wic->CreateBitmapFlipRotator(&turn)) || FAILED(turn->Initialize(conv, upright(o))))
        goto done;
      src = turn;
    }
    UINT dw = 0, dh = 0;
    src->GetSize(&dw, &dh);
    UINT stride = dw * 4;
    px = (uint8_t *)malloc((size_t)stride * dh);
    if (!px || FAILED(src->CopyPixels(NULL, stride, stride * dh, px))) goto done;
    D3D11_SUBRESOURCE_DATA inits[16] = {};
    uint8_t *mip_bufs[16] = {};
    UINT mips = build_mips_cr(px, dw, dh, inits, mip_bufs, 0);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = dw;
    td.Height = dh;
    td.MipLevels = mips;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    ID3D11Device *dev = (ID3D11Device *)mb_render_device_acquire(dev_gen_out);
    if (!dev || FAILED(dev->CreateTexture2D(&td, inits, &tex)) ||
        FAILED(dev->CreateShaderResourceView(tex, NULL, &srv)))
      srv = NULL;
    if (dev) dev->Release();
    for (UINT level = 1; level < mips; level++) free(mip_bufs[level]);
    *w = (int)dw;
    *h = (int)dh;
  }
done:
  free(px);
  if (tex) tex->Release();
  if (turn) turn->Release();
  if (conv) conv->Release();
  if (scaler) scaler->Release();
  if (frame) frame->Release();
  return srv;
}

// The longest texture side `dev` makes.
static int raw_premul_device_max(ID3D11Device *dev) {
  return dev->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0 ? 16384 : 8192;
}

// Premultiplied RGBA8888 pixels `base` (w x h, tight rows) as an immutable R8G8B8A8_UNORM texture with its
// Catmull-Rom mips, made on `dev` (device methods are free-threaded): its view, NULL when not made.
static ID3D11ShaderResourceView *raw_premul_upload(ID3D11Device *dev, const uint8_t *base, int w, int h) {
  D3D11_SUBRESOURCE_DATA inits[16] = {};
  uint8_t *mip_bufs[16] = {};
  UINT mips = build_mips_cr(base, (UINT)w, (UINT)h, inits, mip_bufs, 0);
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)w;
  td.Height = (UINT)h;
  td.MipLevels = mips;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  ID3D11Texture2D *tex = NULL;
  ID3D11ShaderResourceView *srv = NULL;
  if (SUCCEEDED(dev->CreateTexture2D(&td, inits, &tex))) {
    if (FAILED(dev->CreateShaderResourceView(tex, NULL, &srv))) srv = NULL;
    tex->Release();
  }
  for (UINT level = 1; level < mips; level++) free(mip_bufs[level]);
  return srv;
}

// MBRAWPRE premultiplied RGBA8888: uploaded straight to a D3D11 R8G8B8A8_UNORM texture without COM/WIC.
// Sets *is_raw_premul = 1 whenever the 8-byte magic matches so malformed payloads never fall through to WIC.
static ID3D11ShaderResourceView *raw_premul(const uint8_t *d, size_t n, int max_px, int *w, int *h, int *ow, int *oh,
                                            int *is_raw_premul, uint64_t *dev_gen_out) {
  *dev_gen_out = 0;
  *is_raw_premul = mb_raw_premul_is(d, n);
  if (!*is_raw_premul) return NULL;
  int rw = 0, rh = 0;
  if (!mb_raw_premul_parse(d, n, &rw, &rh)) return NULL;
  ID3D11Device *dev = (ID3D11Device *)mb_render_device_acquire(dev_gen_out);
  if (!dev) return NULL;
  int tw = 0, th = 0;
  mb_raw_premul_target_size(rw, rh, max_px, raw_premul_device_max(dev), &tw, &th);
  uint8_t *scaled = NULL;
  const uint8_t *base = d + MB_RAW_PREMUL_HEADER_BYTES;
  if (tw != rw || th != rh) {
    scaled = (uint8_t *)malloc((size_t)tw * (size_t)th * 4u);
    if (!scaled) {
      dev->Release();
      return NULL;
    }
    mb_raw_premul_downscale(base, rw, rh, scaled, tw, th);
    base = scaled;
  }
  ID3D11ShaderResourceView *srv = raw_premul_upload(dev, base, tw, th);
  dev->Release();
  free(scaled);
  if (srv) {
    *w = tw;
    *h = th;
    *ow = rw;
    *oh = rh;
  }
  return srv;
}

// Uncompressed top-down 32-bit BI_RGB BMP: uploaded straight to a D3D11 texture without COM/WIC.
static ID3D11ShaderResourceView *raw_bmp(const uint8_t *d, size_t n, int max_px, int *w, int *h,
                                         uint64_t *dev_gen_out) {
  *dev_gen_out = 0;
  if (n < 54 || d[0] != 'B' || d[1] != 'M') return NULL;
  uint32_t off, hsize, comp;
  int32_t bw, bh;
  uint16_t bits;
  memcpy(&off, d + 10, 4);
  memcpy(&hsize, d + 14, 4);
  memcpy(&bw, d + 18, 4);
  memcpy(&bh, d + 22, 4);
  memcpy(&bits, d + 28, 2);
  memcpy(&comp, d + 30, 4);
  if (hsize < 40 || bits != 32 || comp != 0 || bw <= 0 || bh >= 0 || bh == INT32_MIN) return NULL;
  int rw = bw, rh = -bh;
  int rbig = rw > rh ? rw : rh;
  if ((max_px > 0 && max_px < rbig && (rbig > 4096 || rbig > max_px * 2)) || off > n || (size_t)rw * rh * 4 > n - off)
    return NULL;
  D3D11_SUBRESOURCE_DATA inits[16] = {};
  uint8_t *mip_bufs[16] = {};
  UINT mips = build_mips_cr(d + off, (UINT)rw, (UINT)rh, inits, mip_bufs, 1);
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)rw;
  td.Height = (UINT)rh;
  td.MipLevels = mips;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8X8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  ID3D11Device *dev = (ID3D11Device *)mb_render_device_acquire(dev_gen_out);
  ID3D11Texture2D *tex = NULL;
  ID3D11ShaderResourceView *srv = NULL;
  if (dev && SUCCEEDED(dev->CreateTexture2D(&td, inits, &tex))) {
    if (FAILED(dev->CreateShaderResourceView(tex, NULL, &srv))) srv = NULL;
    tex->Release();
  }
  if (dev) dev->Release();
  for (UINT level = 1; level < mips; level++) free(mip_bufs[level]);
  if (srv) *w = rw, *h = rh;
  return srv;
}

static void CALLBACK work(PTP_CALLBACK_INSTANCE inst, void *arg) {
  Job *j = (Job *)arg;
  LARGE_INTEGER t0, t1, f;
  QueryPerformanceCounter(&t0);
  IWICImagingFactory *wic = NULL;
  IWICStream *stream = NULL;
  IWICBitmapDecoder *dec = NULL;
  ID3D11ShaderResourceView *srv = NULL;
  uint64_t dev_gen = 0;
  int w = 0, h = 0, ow = 0, oh = 0;
  wchar_t cached[MAX_PATH];
  const wchar_t *path = j->src;
  int is_raw_premul = 0;
  if (!j->pdf && j->data) {
    srv = raw_premul(j->data, j->len, j->max_px, &w, &h, &ow, &oh, &is_raw_premul, &dev_gen);
    if (!is_raw_premul && (srv = raw_bmp(j->data, j->len, j->max_px, &w, &h, &dev_gen)) != NULL) ow = w, oh = h;
  }
  HRESULT co = (srv || is_raw_premul) ? E_ABORT : CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (!srv && !is_raw_premul && path && (!wcsncmp(path, L"http://", 7) || !wcsncmp(path, L"https://", 8))) {
    path = SUCCEEDED(URLDownloadToCacheFileW(NULL, path, cached, MAX_PATH, 0, NULL)) ? cached : NULL;
  } else if (path && !wcsncmp(path, L"file://", 7)) {
    path += 7;
  }
  if (!srv && !is_raw_premul && SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                                                           __uuidof(IWICImagingFactory), (void **)&wic))) {
    HRESULT hr = E_FAIL;
    if (j->pdf) {
      srv = pdf_draw(wic, j->pdf, j->page, j->max_px, &w, &h, &ow, &oh, &dev_gen);
      hr = E_ABORT;  // (drawn: nothing more to decode)
    } else if (j->data) {
      if (SUCCEEDED(wic->CreateStream(&stream)) &&
          SUCCEEDED(stream->InitializeFromMemory(j->data, (DWORD)j->len)))
        hr = wic->CreateDecoderFromStream(stream, NULL, WICDecodeMetadataCacheOnDemand, &dec);
    } else if (path) {
      hr = wic->CreateDecoderFromFilename(path, NULL, GENERIC_READ, WICDecodeMetadataCacheOnDemand, &dec);
    }
    if (SUCCEEDED(hr)) srv = decode(wic, dec, j->max_px, &w, &h, &ow, &oh, &dev_gen);
  }
  if (dec) dec->Release();
  if (stream) stream->Release();
  if (wic) wic->Release();
  if (SUCCEEDED(co)) CoUninitialize();
  if (log_times) {
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    fprintf(stdout, "image %dx%d -> %dx%d in %.1f ms: %ls\n", ow, oh, w, h,
            (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart, j->src ? j->src : L"(bytes)");
    fflush(stdout);
  }
  finish_with_data(j->id, srv ? 1 : -1, w, h, ow, oh, srv, dev_gen, j->reload_epoch, j->start_dev_gen, &j->data,
                   j->len);
  if (j->pdf) pdf_let_go(j->pdf);
  free(j->src);
  free(j->data);
  free(j);
}

static void job_free(Job *j) {
  if (j->pdf) pdf_let_go(j->pdf);
  free(j->src);
  free(j->data);
  free(j);
}

// A new image's slot (under lock): its id, 0 when memory is out (every image before it as it was).
static int slot_take_locked(void) {
  if (nimgs == 0) nimgs = 1;  // 0 is no image
  if (nimgs >= img_cap) {
    int cap = img_cap ? img_cap * 2 : 256;
    Image *grown = (Image *)MB_IMAGE_REALLOC(imgs, (size_t)cap * sizeof *imgs);
    if (!grown) return 0;
    imgs = grown;
    img_cap = cap;
  }
  int id = nimgs++;
  imgs[id] = {};
  return id;
}

// A small MBRAWPRE image needing no downscale (raw_premul.h's mb_raw_premul_sync_ok) made here, on the UI thread,
// ready as the load returns, its bytes kept to make it again on a new device (as start keeps them): its id in *id.
// Bytes with the magic that do not parse fail here too (state -1 at once), never handed to WIC. Neither is told
// (mb_images_tell) nor wakes the app: it reads the state as it asks (mb_host_image_info), at once. 0: not one made
// here (no device yet, one lost meanwhile, too big, to downscale, its texture not made), left to the pool as before;
// 1 with *id 0: memory out (no image).
static int load_raw_premul_now(const uint8_t *d, size_t n, int max_px, int *id) {
  *id = 0;
  if (!mb_raw_premul_is(d, n)) return 0;
  int w = 0, h = 0;
  int ok = mb_raw_premul_parse(d, n, &w, &h);
  ID3D11ShaderResourceView *srv = NULL;
  uint64_t dev_gen = 0;
  uint8_t *saved = NULL;
  if (ok) {
    ID3D11Device *dev = (ID3D11Device *)mb_render_device_acquire(&dev_gen);
    if (!dev) return 0;
    int tw = 0, th = 0;
    mb_raw_premul_target_size(w, h, max_px, raw_premul_device_max(dev), &tw, &th);
    if (mb_raw_premul_sync_ok(w, h, tw, th)) srv = raw_premul_upload(dev, d + MB_RAW_PREMUL_HEADER_BYTES, w, h);
    dev->Release();
    if (!srv) return 0;
    // (not kept, memory out: a device lost evicts it (-2) and the app hands its bytes over again)
    saved = (uint8_t *)MB_IMAGE_MALLOC(n);
    if (saved) memcpy(saved, d, n);
  }
  setup();
  EnterCriticalSection(&lock);
  if (srv && dev_gen != mb_render_device_gen()) {
    // (the device lost since it was made: made on the new one by the pool, as start's)
    LeaveCriticalSection(&lock);
    srv->Release();
    free(saved);
    return 0;
  }
  int got = slot_take_locked();
  if (got) {
    Image *im = &imgs[got];
    im->max_px = max_px;
    im->reload_epoch = 1;
    if (srv) {
      im->state = 1;
      im->w = im->ow = w;
      im->h = im->oh = h;
      im->srv = srv;
      im->dev_gen = dev_gen;
      im->data = saved;
      im->len = saved ? n : 0;
      InterlockedIncrement64(&g_image_gen);
      srv = NULL;
      saved = NULL;
    } else {
      im->state = -1;
    }
  }
  LeaveCriticalSection(&lock);
  if (srv) srv->Release();
  free(saved);
  *id = got;
  return 1;
}

static int start(Job *j) {
  setup();
  wchar_t *saved_src = NULL;
  uint8_t *saved_data = NULL;
  size_t saved_len = 0;
  Pdf *saved_pdf = NULL;
  if (j->src) {
    size_t n = wcslen(j->src);
    saved_src = (wchar_t *)malloc((n + 1) * sizeof(wchar_t));
    if (saved_src) memcpy(saved_src, j->src, (n + 1) * sizeof(wchar_t));
  } else if (j->data && j->len <= (2u * 1024u * 1024u)) {
    // Retain encoded/small byte buffers (<= 2 MiB) for seamless TDR reload without doubling CPU RAM for huge raw
    // pixel uploads (e.g. 4K MBRAWPRE), which cleanly report -1 on TDR so the app can re-submit on demand.
    saved_len = j->len;
    saved_data = (uint8_t *)malloc(j->len ? j->len : 1);
    if (saved_data && j->len) memcpy(saved_data, j->data, j->len);
  } else if (j->pdf) {
    pdf_addref(j->pdf);
    saved_pdf = j->pdf;
  }
  EnterCriticalSection(&lock);
  int id = slot_take_locked();
  if (!id) {
    // (memory out: no image, 0, every image before it as it was)
    LeaveCriticalSection(&lock);
    free(saved_src);
    free(saved_data);
    if (saved_pdf) pdf_let_go(saved_pdf);
    job_free(j);
    return 0;
  }
  j->id = id;
  j->reload_epoch = 1;
  j->start_dev_gen = mb_render_device_gen();
  imgs[j->id].max_px = j->max_px;
  imgs[j->id].src = saved_src;
  imgs[j->id].data = saved_data;
  imgs[j->id].len = saved_len;
  imgs[j->id].pdf = saved_pdf;
  imgs[j->id].page = j->page;
  imgs[j->id].reload_epoch = 1;
  LeaveCriticalSection(&lock);
  if (!TrySubmitThreadpoolCallback(work, j, &pool_env)) {
    finish(j->id, -1, 0, 0, 0, 0, NULL, 0, j->reload_epoch, j->start_dev_gen);
    job_free(j);
    return id;
  }
  // (not j->id: the pool's thread may have let go of j already)
  return id;
}

extern "C" {

int32_t mb_host_image_load(moonbit_string_t s, int32_t max_px) {
  int n = Moonbit_array_length(s);
  Job *j = (Job *)MB_IMAGE_CALLOC(1, sizeof(Job));
  if (!j) return 0;  // (memory out: no image)
  j->max_px = max_px;
  j->src = (wchar_t *)MB_IMAGE_CALLOC((size_t)n + 1, sizeof(wchar_t));
  if (!j->src) {
    free(j);
    return 0;
  }
  memcpy(j->src, s, (size_t)n * sizeof(wchar_t));
  return start(j);
}

int32_t mb_host_image_load_raw_bytes(const uint8_t *data, size_t len, int32_t max_px) {
  int now = 0;
  if (data && len > 0 && load_raw_premul_now(data, len, max_px, &now)) return now;
  Job *j = (Job *)MB_IMAGE_CALLOC(1, sizeof(Job));
  if (!j) return 0;  // (memory out: no image)
  j->max_px = max_px;
  j->len = len;
  j->data = (uint8_t *)MB_IMAGE_MALLOC(j->len ? j->len : 1);
  if (!j->data) {
    free(j);
    return 0;
  }
  if (j->len && data) memcpy(j->data, data, j->len);
  return start(j);
}

int32_t mb_host_image_load_bytes(moonbit_bytes_t data, int32_t max_px) {
  return mb_host_image_load_raw_bytes(data, (size_t)Moonbit_array_length(data), max_px);
}

int32_t mb_host_image_info(int32_t id, double *out) {
  if (id <= 0 || id >= nimgs) return -1;
  EnterCriticalSection(&lock);
  Image im = imgs[id];
  LeaveCriticalSection(&lock);
  if (im.state == 1) {
    out[0] = im.w; out[1] = im.h; out[2] = im.ow; out[3] = im.oh;
  }
  return im.state;
}

uint64_t mb_image_generation(void) {
  return (uint64_t)InterlockedCompareExchange64(&g_image_gen, 0, 0);
}

uint64_t mb_image_free_generation(void) {
  return (uint64_t)InterlockedCompareExchange64(&g_image_free_gen, 0, 0);
}

void mb_host_image_free(int32_t id) {
  if (id <= 0 || id >= nimgs) return;
  EnterCriticalSection(&lock);
  ID3D11ShaderResourceView *srv = imgs[id].srv;
  wchar_t *src = imgs[id].src;
  uint8_t *data = imgs[id].data;
  Pdf *pdf = imgs[id].pdf;
  uint64_t next_ep = imgs[id].reload_epoch + 1;
  imgs[id] = {};
  imgs[id].state = -1;
  imgs[id].freed = 1;
  imgs[id].reload_epoch = next_ep;
  InterlockedIncrement64(&g_image_gen);
  InterlockedIncrement64(&g_image_free_gen);
  LeaveCriticalSection(&lock);
  if (srv) srv->Release();
  free(src);
  free(data);
  if (pdf) pdf_let_go(pdf);
}

// A ready image's pixels read back from its texture through a staging copy (premultiplied BGRA there: RGBA here),
// rows from the top.
int32_t mb_host_image_pixels(int32_t id, moonbit_bytes_t out) {
  if (id <= 0 || id >= nimgs) return 0;
  EnterCriticalSection(&lock);
  Image im = imgs[id];
  if (im.srv) im.srv->AddRef();
  LeaveCriticalSection(&lock);
  if (im.state != 1 || !im.srv || im.dev_gen != mb_render_device_gen()) {
    if (im.srv) im.srv->Release();
    return 0;
  }
  int ok = 0;
  ID3D11Resource *res = NULL;
  ID3D11Texture2D *staging = NULL;
  ID3D11DeviceContext *dc = (ID3D11DeviceContext *)mb_render_context();
  ID3D11Device *dev = (ID3D11Device *)mb_render_device();
  im.srv->GetResource(&res);
  if ((size_t)Moonbit_array_length(out) >= (size_t)im.w * im.h * 4 && res && dc && dev) {
    ID3D11Texture2D *src_tex = NULL;
    DXGI_FORMAT fmt = DXGI_FORMAT_B8G8R8A8_UNORM;
    if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&src_tex))) {
      D3D11_TEXTURE2D_DESC sd = {};
      src_tex->GetDesc(&sd);
      fmt = sd.Format;
      src_tex->Release();
    }
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = im.w;
    td.Height = im.h;
    td.MipLevels = td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(dev->CreateTexture2D(&td, NULL, &staging))) {
      dc->CopySubresourceRegion(staging, 0, 0, 0, 0, res, 0, NULL);
      if (SUCCEEDED(dc->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
        for (int y = 0; y < im.h; y++) {
          const uint8_t *row = (const uint8_t *)m.pData + (size_t)y * m.RowPitch;
          uint8_t *o = out + (size_t)y * im.w * 4;
          if (fmt == DXGI_FORMAT_R8G8B8A8_UNORM) {
            memcpy(o, row, (size_t)im.w * 4);
          } else if (fmt == DXGI_FORMAT_B8G8R8X8_UNORM) {
            for (int x = 0; x < im.w; x++) {
              o[x * 4] = row[x * 4 + 2];
              o[x * 4 + 1] = row[x * 4 + 1];
              o[x * 4 + 2] = row[x * 4];
              o[x * 4 + 3] = 255;
            }
          } else {
            for (int x = 0; x < im.w; x++) {
              o[x * 4] = row[x * 4 + 2];
              o[x * 4 + 1] = row[x * 4 + 1];
              o[x * 4 + 2] = row[x * 4];
              o[x * 4 + 3] = row[x * 4 + 3];
            }
          }
        }
        dc->Unmap(staging, 0);
        ok = 1;
      }
      staging->Release();
    }
  }
  if (res) res->Release();
  im.srv->Release();
  return ok;
}

void mb_images_tell(mb_outside_fn f) {
  if (!pool) return;  // no image asked for yet
  for (;;) {
    int id = 0, state = 0;
    EnterCriticalSection(&lock);
    while (ndone > 0 && !id) {
      int i = done_ids[--ndone];
      if (imgs[i].untold) {  // not freed meanwhile
        imgs[i].untold = 0;
        id = i;
        state = imgs[i].state;
      }
    }
    LeaveCriticalSection(&lock);
    if (!id) return;
    if (f) f(MB_OUTSIDE_IMAGE, id, state);
  }
}

// A bitmap the clipboard holds (CF_DIB, CF_DIBV5: its header, its colours, its pixels) as a PNG's bytes (malloc'd, into
// *png and *len): 1 when made. Read as a .bmp file is by WIC (the file's own header put before it), then written as
// a PNG. On any thread with COM (win_device.h's clipboard reads, on one of their own).
int mb_png_of_dib(const void *dib, size_t n, unsigned char **png, size_t *len) {
  *png = NULL;
  *len = 0;
  if (n < sizeof(BITMAPINFOHEADER)) return 0;
  const BITMAPINFOHEADER *h = (const BITMAPINFOHEADER *)dib;
  // where the pixels start: after the header, the three masks of a BITMAPINFOHEADER's BI_BITFIELDS, and its colours
  size_t colours = h->biClrUsed ? h->biClrUsed : (h->biBitCount <= 8 ? (1u << h->biBitCount) : 0);
  size_t masks = h->biSize == sizeof(BITMAPINFOHEADER) && h->biCompression == BI_BITFIELDS ? 12 : 0;
  size_t at = h->biSize + masks + colours * 4;
  if (at > n) return 0;
  size_t file = 14 + n;
  uint8_t *bmp = (uint8_t *)malloc(file);
  if (!bmp) return 0;
  bmp[0] = 'B';
  bmp[1] = 'M';
  uint32_t size = (uint32_t)file, zero = 0, off = (uint32_t)(14 + at);
  memcpy(bmp + 2, &size, 4);
  memcpy(bmp + 6, &zero, 4);
  memcpy(bmp + 10, &off, 4);
  memcpy(bmp + 14, dib, n);
  IWICImagingFactory *wic = NULL;
  IWICStream *in = NULL;
  IWICBitmapDecoder *dec = NULL;
  IWICBitmapFrameDecode *frame = NULL;
  IStream *out = NULL;
  IWICBitmapEncoder *enc = NULL;
  IWICBitmapFrameEncode *put = NULL;
  int ok = 0;
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
      SUCCEEDED(wic->CreateStream(&in)) && SUCCEEDED(in->InitializeFromMemory(bmp, (DWORD)file)) &&
      SUCCEEDED(wic->CreateDecoderFromStream(in, NULL, WICDecodeMetadataCacheOnDemand, &dec)) &&
      SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &out)) &&
      SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
      SUCCEEDED(enc->Initialize(out, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&put, NULL)) &&
      SUCCEEDED(put->Initialize(NULL)) && SUCCEEDED(put->WriteSource(frame, NULL)) && SUCCEEDED(put->Commit()) &&
      SUCCEEDED(enc->Commit())) {
    HGLOBAL g = NULL;
    STATSTG st;
    if (SUCCEEDED(GetHGlobalFromStream(out, &g)) && SUCCEEDED(out->Stat(&st, STATFLAG_NONAME))) {
      size_t m = (size_t)st.cbSize.QuadPart;
      const void *p = GlobalLock(g);
      *png = (unsigned char *)malloc(m ? m : 1);
      if (p && *png) {
        memcpy(*png, p, m);
        *len = m;
        ok = 1;
      }
      if (p) GlobalUnlock(g);
    }
  }
  if (put) put->Release();
  if (enc) enc->Release();
  if (out) out->Release();
  if (frame) frame->Release();
  if (dec) dec->Release();
  if (in) in->Release();
  if (wic) wic->Release();
  free(bmp);
  if (!ok) {
    free(*png);
    *png = NULL;
    *len = 0;
  }
  return ok;
}

// A 32bpp straight BGRA WIC source as a bottom-up CF_DIB in GMEM_MOVEABLE memory for SetClipboardData: NULL on failure.
static HGLOBAL dib_of_bgra(IWICBitmapSource *src) {
  UINT w = 0, h = 0;
  if (!src || FAILED(src->GetSize(&w, &h)) || w == 0 || h == 0 || w > 0x7fffffff / 4) return NULL;
  UINT stride = w * 4;
  size_t pixels = (size_t)stride * h;
  // (what a DWORD-sized buffer CopyPixels takes holds, at most)
  if (pixels > MAXDWORD - sizeof(BITMAPINFOHEADER)) return NULL;
  HGLOBAL g = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + pixels);
  uint8_t *p = g ? (uint8_t *)GlobalLock(g) : NULL;
  BYTE *row = p ? (BYTE *)malloc(stride) : NULL;
  int ok = 0;
  if (row) {
    BITMAPINFOHEADER *bh = (BITMAPINFOHEADER *)p;
    ZeroMemory(bh, sizeof *bh);
    bh->biSize = sizeof *bh;
    bh->biWidth = (LONG)w;
    bh->biHeight = (LONG)h;
    bh->biPlanes = 1;
    bh->biBitCount = 32;
    bh->biCompression = BI_RGB;
    bh->biSizeImage = (DWORD)pixels;
    uint8_t *bits = p + sizeof *bh;
    // (read from the top, then turned upside down: a DIB's rows from the bottom)
    if (SUCCEEDED(src->CopyPixels(NULL, stride, (UINT)pixels, bits))) {
      for (UINT y = 0; y < h / 2; y++) {
        memcpy(row, bits + (size_t)y * stride, stride);
        memcpy(bits + (size_t)y * stride, bits + (size_t)(h - 1 - y) * stride, stride);
        memcpy(bits + (size_t)(h - 1 - y) * stride, row, stride);
      }
      ok = 1;
    }
  }
  free(row);
  if (p) GlobalUnlock(g);
  if (!ok && g) {
    GlobalFree(g);
    g = NULL;
  }
  return g;
}

// A WIC source encoded as an exact-size PNG buffer in GMEM_MOVEABLE memory for SetClipboardData: NULL on failure.
static HGLOBAL png_of_source(IWICImagingFactory *wic, IWICBitmapSource *src) {
  if (!wic || !src) return NULL;
  IStream *out = NULL;
  IWICBitmapEncoder *enc = NULL;
  IWICBitmapFrameEncode *put = NULL;
  HGLOBAL res = NULL;
  if (SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &out)) &&
      SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
      SUCCEEDED(enc->Initialize(out, WICBitmapEncoderNoCache)) &&
      SUCCEEDED(enc->CreateNewFrame(&put, NULL)) &&
      SUCCEEDED(put->Initialize(NULL)) &&
      SUCCEEDED(put->WriteSource(src, NULL)) &&
      SUCCEEDED(put->Commit()) &&
      SUCCEEDED(enc->Commit())) {
    HGLOBAL g = NULL;
    STATSTG st = {};
    if (SUCCEEDED(GetHGlobalFromStream(out, &g)) && SUCCEEDED(out->Stat(&st, STATFLAG_NONAME))) {
      uint64_t m = st.cbSize.QuadPart;
      if (m > 0 && m <= (uint64_t)SIZE_MAX) {
        const void *p = GlobalLock(g);
        if (p) {
          res = GlobalAlloc(GMEM_MOVEABLE, (size_t)m);
          void *dst = res ? GlobalLock(res) : NULL;
          if (dst) {
            memcpy(dst, p, (size_t)m);
            GlobalUnlock(res);
          } else if (res) {
            GlobalFree(res);
            res = NULL;
          }
          GlobalUnlock(g);
        }
      }
    }
  }
  if (put) put->Release();
  if (enc) enc->Release();
  if (out) out->Release();
  return res;
}

// Any WIC-decodable image's bytes (JPEG, WebP, GIF, BMP, TIFF, PNG, ...) turned upright by EXIF orientation and
// encoded as clipboard blobs: exact-size PNG bytes (*out_png) and bottom-up 32-bit BGRA CF_DIB (*out_dib), each in
// GMEM_MOVEABLE memory. Returns 1 when at least one blob is made, 0 otherwise. On a thread with COM (the UI thread's,
// OleInitialize).
int mb_clipboard_image_prepare(const void *data, size_t n, HGLOBAL *out_png, HGLOBAL *out_dib) {
  if (out_png) *out_png = NULL;
  if (out_dib) *out_dib = NULL;
  if (!data || n == 0 || n > MAXDWORD) return 0;
  IWICImagingFactory *wic = NULL;
  IWICStream *in = NULL;
  IWICBitmapDecoder *dec = NULL;
  IWICBitmapFrameDecode *frame = NULL;
  IWICFormatConverter *bgra = NULL;
  IWICBitmapFlipRotator *turn = NULL;
  HGLOBAL png = NULL, dib = NULL;
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
      SUCCEEDED(wic->CreateStream(&in)) && SUCCEEDED(in->InitializeFromMemory((BYTE *)data, (DWORD)n)) &&
      SUCCEEDED(wic->CreateDecoderFromStream(in, NULL, WICDecodeMetadataCacheOnDemand, &dec)) &&
      SUCCEEDED(dec->GetFrame(0, &frame)) && SUCCEEDED(wic->CreateFormatConverter(&bgra)) &&
      SUCCEEDED(bgra->Initialize(frame, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0.0,
                                 WICBitmapPaletteTypeCustom))) {
    IWICBitmapSource *src = bgra;
    UINT16 o = orientation(frame);
    if (o != 1) {
      if (SUCCEEDED(wic->CreateBitmapFlipRotator(&turn)) && SUCCEEDED(turn->Initialize(bgra, upright(o)))) {
        src = turn;
      } else {
        src = NULL;
      }
    }
    if (src) {
      if (out_dib) dib = dib_of_bgra(src);
      if (out_png) png = png_of_source(wic, src);
    }
  }
  if (turn) turn->Release();
  if (bgra) bgra->Release();
  if (frame) frame->Release();
  if (dec) dec->Release();
  if (in) in->Release();
  if (wic) wic->Release();
  if (out_png) *out_png = png;
  if (out_dib) *out_dib = dib;
  return (png != NULL || dib != NULL) ? 1 : 0;
}

// A PNG's bytes as a bitmap the clipboard takes (CF_DIB: a BITMAPINFOHEADER, then 32 bits a pixel in BGRA, its rows
// from the bottom as most programs that paste one read it), in memory SetClipboardData takes (GMEM_MOVEABLE): NULL
// where it cannot be read. What a PNG alone under "PNG" is not pasted into (Paint, chat apps, the clipboard's history,
// Win+V) takes this. On a thread with COM (the UI thread's, OleInitialize).
HGLOBAL mb_dib_of_png(const void *png, size_t n) {
  HGLOBAL dib = NULL;
  mb_clipboard_image_prepare(png, n, NULL, &dib);
  return dib;
}

}  // extern "C"

// ---------------------------------------------------------------------------
// PDFs (host_native.pion's pdf_*): Windows' own (Windows.Data.Pdf). A document is opened from its bytes on a thread of
// its own in the multithreaded apartment, where its asynchronous calls are waited on (never the UI thread's, whose
// apartment they would call back into), its pages' sizes read there too; a page is drawn on the pool's thread at the
// size asked, on white, as a PNG into memory (RenderToStreamAsync), which WIC decodes into an image of the table
// above (image_info, image_free and the renderer's textures take it as any other). One page at a time of a document.

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;
using Microsoft::WRL::Wrappers::HStringReference;
namespace wf = ABI::Windows::Foundation;
namespace wpdf = ABI::Windows::Data::Pdf;
namespace wss = ABI::Windows::Storage::Streams;

struct Pdf {
  LONG refs;                     // the table's (till closed) and each job's drawing it
  wpdf::IPdfDocument *doc;       // NULL: the bytes were no PDF it could open
  int pages;
  double *sizes;                 // each page's width and height in points (its size in DIPs, 96 an inch, as 72)
  SRWLOCK draw;
  const uint8_t *data;           // (while it is opened)
  size_t len;
};

static Pdf **pdfs;
static int npdfs, pdf_cap;
static SRWLOCK pdfs_lock = SRWLOCK_INIT;

static void pdf_addref(Pdf *p) {
  if (p) InterlockedIncrement(&p->refs);
}

static void pdf_let_go(Pdf *p) {
  if (InterlockedDecrement(&p->refs) != 0) return;
  if (p->doc) p->doc->Release();
  free(p->sizes);
  free(p);
}

// an asynchronous call's end waited for (on a thread of the multithreaded apartment)
template <typename Op, typename Done>
static HRESULT pdf_wait(Op *op) {
  HANDLE ended = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!ended) return E_FAIL;
  HRESULT hr = op->put_Completed(Callback<Done>([ended](Op *, wf::AsyncStatus) -> HRESULT {
                                   SetEvent(ended);
                                   return S_OK;
                                 }).Get());
  if (SUCCEEDED(hr)) WaitForSingleObject(ended, INFINITE);
  CloseHandle(ended);
  return hr;
}

static DWORD WINAPI pdf_open_thread(void *arg) {
  Pdf *p = (Pdf *)arg;
  if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) return 0;
  {
    ComPtr<IStream> mem;
    mem.Attach(SHCreateMemStream(p->data, (UINT)p->len));
    ComPtr<wss::IRandomAccessStream> in;
    ComPtr<wpdf::IPdfDocumentStatics> statics;
    ComPtr<wf::IAsyncOperation<wpdf::PdfDocument *>> op;
    ComPtr<wpdf::IPdfDocument> doc;
    UINT32 n = 0;
    if (mem && SUCCEEDED(CreateRandomAccessStreamOverStream(mem.Get(), BSOS_DEFAULT, IID_PPV_ARGS(&in))) &&
        SUCCEEDED(wf::GetActivationFactory(HStringReference(RuntimeClass_Windows_Data_Pdf_PdfDocument).Get(), &statics)) &&
        SUCCEEDED(statics->LoadFromStreamAsync(in.Get(), &op)) &&
        SUCCEEDED((pdf_wait<wf::IAsyncOperation<wpdf::PdfDocument *>, wf::IAsyncOperationCompletedHandler<wpdf::PdfDocument *>>(op.Get()))) &&
        SUCCEEDED(op->GetResults(&doc)) && doc && SUCCEEDED(doc->get_PageCount(&n))) {
      p->sizes = (double *)calloc((size_t)(n ? n : 1) * 2, sizeof(double));
      for (UINT32 i = 0; p->sizes && i < n; i++) {
        ComPtr<wpdf::IPdfPage> page;
        wf::Size size = {};
        // (as the page is shown: its crop box, turned as it says)
        if (SUCCEEDED(doc->GetPage(i, &page)) && SUCCEEDED(page->get_Size(&size))) {
          p->sizes[2 * i] = size.Width * 72.0 / 96.0;
          p->sizes[2 * i + 1] = size.Height * 72.0 / 96.0;
        }
      }
      if (p->sizes) {
        p->doc = doc.Detach();
        p->pages = (int)n;
      }
    }
  }
  RoUninitialize();
  return 0;
}

// a page drawn at most `max_px` on its longer side (8192 at most, 1024 unsaid), on white (on the pool's thread)
static ID3D11ShaderResourceView *pdf_draw(IWICImagingFactory *wic, Pdf *p, int page, int max_px, int *w, int *h,
                                          int *ow, int *oh, uint64_t *dev_gen_out) {
  *dev_gen_out = 0;
  if (!p->doc || page < 0 || page >= p->pages) return NULL;
  double pw = p->sizes[2 * page], ph = p->sizes[2 * page + 1];
  if (pw <= 0 || ph <= 0) return NULL;
  int lim = max_px > 0 ? (max_px < 8192 ? max_px : 8192) : 1024;
  double k = lim / fmax(pw, ph);
  UINT32 dw = (UINT32)fmax(1, lround(pw * k)), dh = (UINT32)fmax(1, lround(ph * k));
  ID3D11ShaderResourceView *srv = NULL;
  if (FAILED(RoInitialize(RO_INIT_MULTITHREADED))) return NULL;
  AcquireSRWLockExclusive(&p->draw);
  {
    ComPtr<wpdf::IPdfPage> pg;
    ComPtr<IInspectable> made;
    ComPtr<wpdf::IPdfPageRenderOptions> opts;
    ComPtr<IStream> out;
    ComPtr<wss::IRandomAccessStream> to;
    ComPtr<wf::IAsyncAction> act;
    IWICBitmapDecoder *dec = NULL;
    ABI::Windows::UI::Color white = {255, 255, 255, 255};
    LARGE_INTEGER start = {};
    if (SUCCEEDED(p->doc->GetPage((UINT32)page, &pg)) &&
        SUCCEEDED(RoActivateInstance(HStringReference(RuntimeClass_Windows_Data_Pdf_PdfPageRenderOptions).Get(), &made)) &&
        SUCCEEDED(made.As(&opts)) && SUCCEEDED(opts->put_DestinationWidth(dw)) &&
        SUCCEEDED(opts->put_DestinationHeight(dh)) && SUCCEEDED(opts->put_BackgroundColor(white)) &&
        SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &out)) &&
        SUCCEEDED(CreateRandomAccessStreamOverStream(out.Get(), BSOS_DEFAULT, IID_PPV_ARGS(&to))) &&
        SUCCEEDED(pg->RenderWithOptionsToStreamAsync(to.Get(), opts.Get(), &act)) &&
        SUCCEEDED((pdf_wait<wf::IAsyncAction, wf::IAsyncActionCompletedHandler>(act.Get()))) &&
        SUCCEEDED(act->GetResults()) && SUCCEEDED(out->Seek(start, STREAM_SEEK_SET, NULL)) &&
        SUCCEEDED(wic->CreateDecoderFromStream(out.Get(), NULL, WICDecodeMetadataCacheOnDemand, &dec))) {
      srv = decode(wic, dec, lim, w, h, ow, oh, dev_gen_out);
    }
    if (dec) dec->Release();
  }
  ReleaseSRWLockExclusive(&p->draw);
  RoUninitialize();
  // (its size the page's, in points, as an image's own is)
  *ow = (int)lround(pw);
  *oh = (int)lround(ph);
  return srv;
}

static Pdf *pdf_of(int doc) {
  AcquireSRWLockShared(&pdfs_lock);
  Pdf *p = doc > 0 && doc < npdfs ? pdfs[doc] : NULL;
  ReleaseSRWLockShared(&pdfs_lock);
  return p;
}

extern "C" {

int32_t mb_host_pdf_open(moonbit_bytes_t data) {
  Pdf *p = (Pdf *)calloc(1, sizeof(Pdf));
  if (!p) return 0;
  p->refs = 1;
  InitializeSRWLock(&p->draw);
  p->data = (const uint8_t *)data;
  p->len = (size_t)Moonbit_array_length(data);
  // (opened on a thread of its own, waited for: the bytes are the app's till it returns)
  HANDLE t = CreateThread(NULL, 0, pdf_open_thread, p, 0, NULL);
  if (t) {
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
  }
  p->data = NULL;
  AcquireSRWLockExclusive(&pdfs_lock);
  if (npdfs == 0) npdfs = 1;  // 0 is no PDF
  if (npdfs >= pdf_cap) {
    int cap = pdf_cap ? pdf_cap * 2 : 16;
    Pdf **grown = (Pdf **)MB_IMAGE_REALLOC(pdfs, (size_t)cap * sizeof *pdfs);
    if (!grown) {
      // (memory out: no document, 0, those open before it as they were)
      ReleaseSRWLockExclusive(&pdfs_lock);
      pdf_let_go(p);
      return 0;
    }
    pdfs = grown;
    pdf_cap = cap;
  }
  int id = npdfs++;
  pdfs[id] = p;
  ReleaseSRWLockExclusive(&pdfs_lock);
  return id;
}

int32_t mb_host_pdf_pages(int32_t doc) {
  Pdf *p = pdf_of(doc);
  return p && p->doc ? p->pages : -1;
}

void mb_host_pdf_page_size(int32_t doc, int32_t page, double *out) {
  out[0] = out[1] = 0;
  Pdf *p = pdf_of(doc);
  if (!p || !p->doc || page < 0 || page >= p->pages) return;
  out[0] = p->sizes[2 * page];
  out[1] = p->sizes[2 * page + 1];
}

int32_t mb_host_pdf_page_load(int32_t doc, int32_t page, int32_t max_px) {
  Pdf *p = pdf_of(doc);
  Job *j = (Job *)MB_IMAGE_CALLOC(1, sizeof(Job));
  if (!j) return 0;  // (memory out: no image)
  j->max_px = max_px;
  j->page = page;
  if (p) {
    InterlockedIncrement(&p->refs);
    j->pdf = p;
  } else {
    // (none: a job that fails, its image failed as a bad one's)
    j->data = (uint8_t *)MB_IMAGE_MALLOC(1);
    j->len = 0;
    if (!j->data) {
      free(j);
      return 0;
    }
  }
  return start(j);
}

void mb_host_pdf_close(int32_t doc) {
  AcquireSRWLockExclusive(&pdfs_lock);
  Pdf *p = doc > 0 && doc < npdfs ? pdfs[doc] : NULL;
  if (p) pdfs[doc] = NULL;
  ReleaseSRWLockExclusive(&pdfs_lock);
  if (p) pdf_let_go(p);
}

void *mb_image_srv(int id) {
  if (id <= 0 || id >= nimgs) return NULL;
  uint64_t cur_gen = mb_render_device_gen();
  EnterCriticalSection(&lock);
  ID3D11ShaderResourceView *srv = (imgs[id].state == 1 && imgs[id].dev_gen == cur_gen) ? imgs[id].srv : NULL;
  LeaveCriticalSection(&lock);
  return srv;
}

int32_t mb_host_image_mipmap_status(int32_t id) {
  if (id <= 0 || id >= nimgs) return 0;
  uint64_t gen = mb_render_device_gen();
  int has_mips = 0;
  EnterCriticalSection(&lock);
  const Image &im = imgs[id];
  if (im.state == 1 && im.srv && im.dev_gen == gen) {
    D3D11_SHADER_RESOURCE_VIEW_DESC desc;
    im.srv->GetDesc(&desc);
    has_mips = desc.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && desc.Texture2D.MipLevels > 1 &&
               desc.Texture2D.MipLevels == (UINT)mb_cr_mip_count(im.w, im.h);
  }
  LeaveCriticalSection(&lock);
  return has_mips;
}

void mb_image_device_lost(void) {
  if (!pool) return;
  ID3D11ShaderResourceView **drop = NULL;
  int ndrop = 0, drop_cap = 0;
  EnterCriticalSection(&lock);
  for (int i = 1; i < nimgs; i++) {
    if (imgs[i].freed) continue;
    int had_srv = imgs[i].srv != NULL;
    if (imgs[i].srv) {
      if (ndrop >= drop_cap) {
        int cap = drop_cap ? drop_cap * 2 : 64;
        ID3D11ShaderResourceView **grown =
            (ID3D11ShaderResourceView **)MB_IMAGE_REALLOC(drop, (size_t)cap * sizeof *drop);
        // (its room grown only with the array: else released here, under the lock, as before)
        if (grown) drop = grown, drop_cap = cap;
      }
      if (drop && ndrop < drop_cap) drop[ndrop++] = imgs[i].srv;
      else imgs[i].srv->Release();
      imgs[i].srv = NULL;
      imgs[i].dev_gen = 0;
    }
    int can_reload = (imgs[i].src || imgs[i].data || imgs[i].pdf) ? 1 : 0;
    if ((had_srv || imgs[i].state == 0) && can_reload) {
      // Keep the slot reloadable instead of permanently failing it; mb_image_device_restored() re-decodes onto the
      // new D3D11 device and notifies the app once ready (matching Web host context-restore semantics).
      imgs[i].state = 0;
      imgs[i].needs_reload = 1;
      imgs[i].reload_epoch++;
    } else if (had_srv || imgs[i].state == 0) {
      // Unretained >2 MiB byte-backed image: keep state == 0 while the device is still dead, then transition to
      // evicted (-2) and notify inside mb_image_device_restored() so the caller re-uploads onto the live device.
      imgs[i].state = 0;
      imgs[i].needs_reload = 2;
      imgs[i].reload_epoch++;
    }
  }
  InterlockedIncrement64(&g_image_gen);
  InterlockedIncrement64(&g_image_free_gen);
  LeaveCriticalSection(&lock);
  for (int i = 0; i < ndrop; i++) drop[i]->Release();
  free(drop);
}

void mb_image_device_restored(void) {
  if (!pool) return;
  Job **jobs = NULL;
  int njobs = 0, job_cap = 0;
  EnterCriticalSection(&lock);
  for (int i = 1; i < nimgs; i++) {
    if (imgs[i].freed || !imgs[i].needs_reload) continue;
    if (imgs[i].needs_reload == 2) {
      imgs[i].state = -2;
      imgs[i].needs_reload = 0;
      imgs[i].untold = 1;
      done_push_locked(i);
      continue;
    }
    // (room first: a parked buffer moved into a job with nowhere to go would be lost; without room the image keeps
    // waiting, its bytes kept, for the next restore)
    if (njobs >= job_cap) {
      int cap = job_cap ? job_cap * 2 : 64;
      Job **grown = (Job **)MB_IMAGE_REALLOC(jobs, (size_t)cap * sizeof *jobs);
      if (grown) jobs = grown, job_cap = cap;
    }
    if (!jobs || njobs >= job_cap) continue;
    Job *j = clone_reload_job_locked(i, &imgs[i]);
    if (j) jobs[njobs++] = j;
  }
  LeaveCriticalSection(&lock);
  for (int i = 0; i < njobs; i++) {
    Job *j = jobs[i];
    if (!TrySubmitThreadpoolCallback(work, j, &pool_env)) {
      uint64_t ep = j->reload_epoch;
      uint64_t sgen = j->start_dev_gen;
      int id = j->id;
      if (j->pdf) pdf_let_go(j->pdf);
      free(j->src);
      free(j->data);
      free(j);
      finish(id, -1, 0, 0, 0, 0, NULL, 0, ep, sgen);
    }
  }
  free(jobs);
}

}  // extern "C"

// ---------------------------------------------------------------------------
// Marks drawn onto an image (marks.pion): WIC decode (with EXIF orientation) ->
// Direct2D + DirectWrite software WIC bitmap render target -> WIC PNG encode,
// running on the image thread pool so the UI/render thread never blocks.

namespace {

static inline D2D1_COLOR_F mk_color_u32(uint32_t c) {
  return D2D1::ColorF(((c >> 24) & 0xFFu) / 255.0f, ((c >> 16) & 0xFFu) / 255.0f,
                      ((c >> 8) & 0xFFu) / 255.0f, (c & 0xFFu) / 255.0f);
}

static inline D2D1_COLOR_F mk_color(const jv *m, const char *key) {
  double d = jnum(m, key, 0.0);
  uint32_t c = (d >= 0.0 && d <= 4294967295.0) ? (uint32_t)d : 0u;
  return mk_color_u32(c);
}

static inline double mk_pt(const jv *pts, int i) {
  if (!pts || pts->kind != 'a' || i < 0 || i >= pts->n || pts->at[i].kind != 'n') return 0.0;
  return strtod(pts->at[i].s, NULL);
}

// Custom DirectWrite renderer that strokes or fills glyph outlines via Direct2D path geometries,
// giving crisp round-joined halo outlines and pixel-aligned fills with full font fallback.
class MarksTextRenderer final : public IDWriteTextRenderer {
 public:
  ID2D1Factory *d2d;
  ID2D1RenderTarget *rt;
  ID2D1SolidColorBrush *brush;
  ID2D1StrokeStyle *stroke_style;
  FLOAT stroke_w;

  MarksTextRenderer(ID2D1Factory *d2d_, ID2D1RenderTarget *rt_, ID2D1SolidColorBrush *brush_,
                    ID2D1StrokeStyle *style_, FLOAT stroke_w_)
      : d2d(d2d_), rt(rt_), brush(brush_), stroke_style(style_), stroke_w(stroke_w_) {}

  STDMETHOD(QueryInterface)(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(IDWritePixelSnapping) ||
        riid == __uuidof(IDWriteTextRenderer)) {
      *ppv = static_cast<IDWriteTextRenderer *>(this);
      return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
  }
  STDMETHOD_(ULONG, AddRef)() override { return 1; }
  STDMETHOD_(ULONG, Release)() override { return 1; }

  STDMETHOD(IsPixelSnappingDisabled)(void *, BOOL *isDisabled) override {
    *isDisabled = TRUE;
    return S_OK;
  }
  STDMETHOD(GetCurrentTransform)(void *, DWRITE_MATRIX *transform) override {
    D2D1_MATRIX_3X2_F m;
    rt->GetTransform(&m);
    transform->m11 = m._11;
    transform->m12 = m._12;
    transform->m21 = m._21;
    transform->m22 = m._22;
    transform->dx = m._31;
    transform->dy = m._32;
    return S_OK;
  }
  STDMETHOD(GetPixelsPerDip)(void *, FLOAT *pixelsPerDip) override {
    *pixelsPerDip = 1.0f;
    return S_OK;
  }

  STDMETHOD(DrawGlyphRun)(void *, FLOAT baselineOriginX, FLOAT baselineOriginY,
                          DWRITE_MEASURING_MODE measuringMode, DWRITE_GLYPH_RUN const *glyphRun,
                          DWRITE_GLYPH_RUN_DESCRIPTION const *, IUnknown *) override {
    if (!glyphRun || glyphRun->glyphCount == 0 || !glyphRun->fontFace) return S_OK;
    ID2D1PathGeometry *geo = NULL;
    ID2D1GeometrySink *sink = NULL;
    HRESULT hr = d2d->CreatePathGeometry(&geo);
    if (SUCCEEDED(hr)) hr = geo->Open(&sink);
    if (SUCCEEDED(hr)) {
      hr = glyphRun->fontFace->GetGlyphRunOutline(
          glyphRun->fontEmSize, glyphRun->glyphIndices, glyphRun->glyphAdvances, glyphRun->glyphOffsets,
          glyphRun->glyphCount, glyphRun->isSideways, (glyphRun->bidiLevel % 2) != 0, sink);
      HRESULT close_hr = sink->Close();
      if (SUCCEEDED(hr)) hr = close_hr;
    }
    if (sink) sink->Release();
    if (SUCCEEDED(hr)) {
      D2D1_MATRIX_3X2_F prev;
      rt->GetTransform(&prev);
      rt->SetTransform(D2D1::Matrix3x2F::Translation(baselineOriginX, baselineOriginY) * prev);
      if (stroke_w > 0.0f) {
        rt->DrawGeometry(geo, brush, stroke_w, stroke_style);
      } else {
        rt->FillGeometry(geo, brush);
      }
      rt->SetTransform(prev);
    } else if (stroke_w <= 0.0f) {
      rt->DrawGlyphRun(D2D1::Point2F(baselineOriginX, baselineOriginY), glyphRun, brush, measuringMode);
    }
    if (geo) geo->Release();
    return S_OK;
  }

  STDMETHOD(DrawUnderline)(void *, FLOAT, FLOAT, DWRITE_UNDERLINE const *, IUnknown *) override { return S_OK; }
  STDMETHOD(DrawStrikethrough)(void *, FLOAT, FLOAT, DWRITE_STRIKETHROUGH const *, IUnknown *) override { return S_OK; }
  STDMETHOD(DrawInlineObject)(void *, FLOAT, FLOAT, IDWriteInlineObject *, BOOL, BOOL, IUnknown *) override {
    return S_OK;
  }
};

static void mk_draw_text(ID2D1Factory *d2d, IDWriteFactory *dw, ID2D1RenderTarget *rt, ID2D1SolidColorBrush *brush,
                         ID2D1StrokeStyle *round_style, const char *text_utf8, double size, int weight,
                         D2D1_COLOR_F color, double x, double base, double stroke, int centred) {
  if (!text_utf8 || !text_utf8[0] || !(size > 0.0)) return;
  int wlen = MultiByteToWideChar(CP_UTF8, 0, text_utf8, -1, NULL, 0);
  if (wlen <= 1) return;
  wchar_t *wtext = (wchar_t *)malloc((size_t)wlen * sizeof(wchar_t));
  if (!wtext) return;
  MultiByteToWideChar(CP_UTF8, 0, text_utf8, -1, wtext, wlen);
  UINT32 nchars = (UINT32)(wlen - 1);

  IDWriteTextFormat *fmt = NULL;
  IDWriteTextLayout *layout = NULL;
  if (SUCCEEDED(dw->CreateTextFormat(L"Segoe UI", NULL, (DWRITE_FONT_WEIGHT)weight, DWRITE_FONT_STYLE_NORMAL,
                                     DWRITE_FONT_STRETCH_NORMAL, (FLOAT)size, L"", &fmt))) {
    fmt->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    if (SUCCEEDED(dw->CreateTextLayout(wtext, nchars, fmt, 1e6f, 1e6f, &layout))) {
      DWRITE_LINE_METRICS lm = {};
      UINT32 line_count = 0;
      FLOAT baseline = (FLOAT)(size * 0.8);
      if (SUCCEEDED(layout->GetLineMetrics(&lm, 1, &line_count)) && line_count > 0) baseline = lm.baseline;
      double ox = x;
      if (centred) {
        DWRITE_TEXT_METRICS tm = {};
        if (SUCCEEDED(layout->GetMetrics(&tm))) ox = x - (double)tm.width * 0.5;
      }
      brush->SetColor(color);
      MarksTextRenderer renderer(d2d, rt, brush, round_style, (FLOAT)(stroke > 0.0 ? stroke : 0.0));
      layout->Draw(NULL, &renderer, (FLOAT)ox, (FLOAT)(base - (double)baseline));
      layout->Release();
    }
    fmt->Release();
  }
  free(wtext);
}

static ID2D1PathGeometry *mk_pin_geometry(ID2D1Factory *d2d, double x, double y, double size, double inset, double r,
                                          double point) {
  double l = x + inset, t = y + inset, rr = x + size - inset, b = y + size - inset;
  double half = (rr - l) * 0.5;
  if (half <= 0.0) return NULL;
  if (r > half) r = half;
  if (r < 0.0) r = 0.0;
  if (point > half) point = half;
  if (point < 0.0) point = 0.0;

  ID2D1PathGeometry *geo = NULL;
  ID2D1GeometrySink *sink = NULL;
  if (FAILED(d2d->CreatePathGeometry(&geo))) return NULL;
  if (FAILED(geo->Open(&sink))) {
    geo->Release();
    return NULL;
  }
  sink->BeginFigure(D2D1::Point2F((FLOAT)(l + r), (FLOAT)t), D2D1_FIGURE_BEGIN_FILLED);
  sink->AddLine(D2D1::Point2F((FLOAT)(rr - r), (FLOAT)t));
  if (r > 0.0)
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F((FLOAT)rr, (FLOAT)(t + r)), D2D1::SizeF((FLOAT)r, (FLOAT)r), 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
  sink->AddLine(D2D1::Point2F((FLOAT)rr, (FLOAT)(b - r)));
  if (r > 0.0)
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F((FLOAT)(rr - r), (FLOAT)b), D2D1::SizeF((FLOAT)r, (FLOAT)r), 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
  sink->AddLine(D2D1::Point2F((FLOAT)(l + point), (FLOAT)b));
  if (point > 0.0)
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F((FLOAT)l, (FLOAT)(b - point)),
                                  D2D1::SizeF((FLOAT)point, (FLOAT)point), 0.0f, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                  D2D1_ARC_SIZE_SMALL));
  sink->AddLine(D2D1::Point2F((FLOAT)l, (FLOAT)(t + r)));
  if (r > 0.0)
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F((FLOAT)(l + r), (FLOAT)t), D2D1::SizeF((FLOAT)r, (FLOAT)r), 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE, D2D1_ARC_SIZE_SMALL));
  sink->EndFigure(D2D1_FIGURE_END_CLOSED);
  HRESULT hr = sink->Close();
  sink->Release();
  if (FAILED(hr)) {
    geo->Release();
    return NULL;
  }
  return geo;
}

static int mk_draw_windows(const uint8_t *img_bytes, size_t img_len, const char *json_utf8, uint8_t **out_png,
                           size_t *out_len) {
  *out_png = NULL;
  *out_len = 0;
  if (!img_bytes || img_len == 0 || img_len > MAXDWORD || !json_utf8) return 0;

  jv root = {};
  const char *jp = json_utf8;
  int j_ok = jparse(&jp, &root, 0);
  if (!j_ok || root.kind != 'o') {
    jv_free(&root);
    return 0;
  }

  IWICImagingFactory *wic = NULL;
  IWICStream *in = NULL;
  IWICBitmapDecoder *dec = NULL;
  IWICBitmapFrameDecode *frame = NULL;
  IWICBitmapFlipRotator *turn = NULL;
  IWICFormatConverter *pbgra = NULL;
  IWICBitmap *wic_bmp = NULL;
  ID2D1Factory *d2d = NULL;
  IDWriteFactory *dw = NULL;
  ID2D1RenderTarget *rt = NULL;
  ID2D1SolidColorBrush *brush = NULL;
  ID2D1StrokeStyle *round_style = NULL;
  IWICFormatConverter *bgra_out = NULL;
  IStream *out_stream = NULL;
  IWICBitmapEncoder *enc = NULL;
  IWICBitmapFrameEncode *put = NULL;
  int ok = 0;

  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
      SUCCEEDED(wic->CreateStream(&in)) &&
      SUCCEEDED(in->InitializeFromMemory((BYTE *)img_bytes, (DWORD)img_len)) &&
      SUCCEEDED(wic->CreateDecoderFromStream(in, NULL, WICDecodeMetadataCacheOnDemand, &dec)) &&
      SUCCEEDED(dec->GetFrame(0, &frame))) {
    IWICBitmapSource *src = frame;
    UINT16 o = orientation(frame);
    if (o != 1) {
      if (SUCCEEDED(wic->CreateBitmapFlipRotator(&turn)) && SUCCEEDED(turn->Initialize(frame, upright(o)))) {
        src = turn;
      } else {
        src = NULL;
      }
    }
    UINT W = 0, H = 0;
    if (src && SUCCEEDED(src->GetSize(&W, &H)) && W > 0 && H > 0 && W <= 32768 && H <= 32768 &&
        (uint64_t)W * (uint64_t)H <= 128ull * 1024ull * 1024ull &&
        SUCCEEDED(wic->CreateFormatConverter(&pbgra)) &&
        SUCCEEDED(pbgra->Initialize(src, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, NULL, 0.0,
                                    WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(wic->CreateBitmapFromSource(pbgra, WICBitmapCacheOnLoad, &wic_bmp)) &&
        SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d)) &&
        SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                      reinterpret_cast<IUnknown **>(&dw)))) {
      D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
          D2D1_RENDER_TARGET_TYPE_DEFAULT,
          D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), 96.0f, 96.0f);
      D2D1_STROKE_STYLE_PROPERTIES sp = D2D1::StrokeStyleProperties(
          D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_LINE_JOIN_ROUND);
      if (SUCCEEDED(d2d->CreateWicBitmapRenderTarget(wic_bmp, props, &rt)) &&
          SUCCEEDED(rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, 1), &brush)) &&
          SUCCEEDED(d2d->CreateStrokeStyle(&sp, NULL, 0, &round_style))) {
        double nw = jnum(&root, "w", 0.0);
        double nh = jnum(&root, "h", 0.0);
        if (!(nw > 0.0)) nw = (double)W;
        if (!(nh > 0.0)) nh = (double)H;

        rt->BeginDraw();
        rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        rt->SetTransform(D2D1::Matrix3x2F::Scale((FLOAT)((double)W / nw), (FLOAT)((double)H / nh)));

        const jv *marks = jget(&root, "marks");
        if (marks && marks->kind == 'a') {
          // Pass 1: shapes and words
          for (int i = 0; i < marks->n; i++) {
            const jv *m = &marks->at[i];
            if (m->kind != 'o') continue;
            const char *kind = jtext(m, "kind");
            double w = jnum(m, "w", 0.0);
            const jv *pts = jget(m, "pts");
            int pcount = (pts && pts->kind == 'a') ? pts->n : 0;
            D2D1_COLOR_F color = mk_color(m, "color");
            D2D1_COLOR_F halo = mk_color(m, "halo");

            if (!strcmp(kind, "words") && pcount >= 2) {
              const char *text = jtext(m, "text");
              double px = mk_pt(pts, 0);
              double base = mk_pt(pts, 1) + w * 0.98;
              mk_draw_text(d2d, dw, rt, brush, round_style, text, w, 600, halo, px, base, w * 0.22, 0);
              mk_draw_text(d2d, dw, rt, brush, round_style, text, w, 600, color, px, base, 0.0, 0);
            } else if (pcount >= 2 && w > 0.0) {
              brush->SetColor(color);
              if (!strcmp(kind, "box") && pcount >= 4) {
                double ax = mk_pt(pts, 0), ay = mk_pt(pts, 1);
                double bx = mk_pt(pts, 2), by = mk_pt(pts, 3);
                double rx = ax < bx ? ax : bx, ry = ay < by ? ay : by;
                double rw = fabs(bx - ax), rh = fabs(by - ay);
                double rad = fmin(w * 1.5, fmin(rw * 0.5, rh * 0.5));
                D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(
                    D2D1::RectF((FLOAT)rx, (FLOAT)ry, (FLOAT)(rx + rw), (FLOAT)(ry + rh)), (FLOAT)rad, (FLOAT)rad);
                rt->DrawRoundedRectangle(&rr, brush, (FLOAT)w, round_style);
              } else if (!strcmp(kind, "arrow") && pcount >= 4) {
                double ax = mk_pt(pts, 0), ay = mk_pt(pts, 1);
                double bx = mk_pt(pts, 2), by = mk_pt(pts, 3);
                double dx = bx - ax, dy = by - ay, len = hypot(dx, dy);
                if (len <= 0.0) len = 1.0;
                double ux = dx / len, uy = dy / len;
                double size = fmin(w * 5.0, len * 0.6), spread = 0.5;
                double backX = bx - ux * size, backY = by - uy * size;
                ID2D1PathGeometry *geo = NULL;
                ID2D1GeometrySink *sink = NULL;
                if (SUCCEEDED(d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
                  sink->BeginFigure(D2D1::Point2F((FLOAT)ax, (FLOAT)ay), D2D1_FIGURE_BEGIN_HOLLOW);
                  sink->AddLine(D2D1::Point2F((FLOAT)bx, (FLOAT)by));
                  sink->EndFigure(D2D1_FIGURE_END_OPEN);
                  sink->BeginFigure(
                      D2D1::Point2F((FLOAT)(backX - uy * size * spread), (FLOAT)(backY + ux * size * spread)),
                      D2D1_FIGURE_BEGIN_HOLLOW);
                  sink->AddLine(D2D1::Point2F((FLOAT)bx, (FLOAT)by));
                  sink->AddLine(
                      D2D1::Point2F((FLOAT)(backX + uy * size * spread), (FLOAT)(backY - ux * size * spread)));
                  sink->EndFigure(D2D1_FIGURE_END_OPEN);
                  if (SUCCEEDED(sink->Close())) rt->DrawGeometry(geo, brush, (FLOAT)w, round_style);
                }
                if (sink) sink->Release();
                if (geo) geo->Release();
              } else {
                int n = pcount / 2;
                ID2D1PathGeometry *geo = NULL;
                ID2D1GeometrySink *sink = NULL;
                if (n >= 1 && SUCCEEDED(d2d->CreatePathGeometry(&geo)) && SUCCEEDED(geo->Open(&sink))) {
                  sink->BeginFigure(D2D1::Point2F((FLOAT)mk_pt(pts, 0), (FLOAT)mk_pt(pts, 1)),
                                    D2D1_FIGURE_BEGIN_HOLLOW);
                  if (n < 3) {
                    for (int k = 1; k < n; k++)
                      sink->AddLine(D2D1::Point2F((FLOAT)mk_pt(pts, 2 * k), (FLOAT)mk_pt(pts, 2 * k + 1)));
                  } else {
                    for (int k = 1; k < n - 1; k++) {
                      double x = mk_pt(pts, 2 * k), y = mk_pt(pts, 2 * k + 1);
                      double nx = mk_pt(pts, 2 * k + 2), ny = mk_pt(pts, 2 * k + 3);
                      sink->AddQuadraticBezier(D2D1::QuadraticBezierSegment(
                          D2D1::Point2F((FLOAT)x, (FLOAT)y), D2D1::Point2F((FLOAT)((x + nx) * 0.5), (FLOAT)((y + ny) * 0.5))));
                    }
                    sink->AddLine(D2D1::Point2F((FLOAT)mk_pt(pts, 2 * n - 2), (FLOAT)mk_pt(pts, 2 * n - 1)));
                  }
                  sink->EndFigure(D2D1_FIGURE_END_OPEN);
                  if (SUCCEEDED(sink->Close())) rt->DrawGeometry(geo, brush, (FLOAT)w, round_style);
                }
                if (sink) sink->Release();
                if (geo) geo->Release();
              }
            }
          }

          // Pass 2: numbered pins over all marks
          for (int i = 0; i < marks->n; i++) {
            const jv *m = &marks->at[i];
            if (m->kind != 'o') continue;
            int n = (int)jnum(m, "n", 0.0);
            const jv *pts = jget(m, "pts");
            int pcount = (pts && pts->kind == 'a') ? pts->n : 0;
            if (n <= 0 || pcount < 2) continue;
            double k = jnum(m, "w", 0.0) / 3.0;
            if (!(k > 0.0)) continue;
            const char *kind = jtext(m, "kind");
            double px = mk_pt(pts, 0), py = mk_pt(pts, 1);
            if (!strcmp(kind, "box") && pcount >= 4) {
              double bx = mk_pt(pts, 2), by = mk_pt(pts, 3);
              if (bx < px) px = bx;
              if (by < py) py = by;
            }
            double max_px = nw - 22.0 * k;
            if (max_px < 2.0 * k) max_px = 2.0 * k;
            if (px > max_px) px = max_px;
            if (px < 2.0 * k) px = 2.0 * k;
            double max_py = nh - 2.0 * k;
            if (max_py < 22.0 * k) max_py = 22.0 * k;
            if (py > max_py) py = max_py;
            if (py < 22.0 * k) py = 22.0 * k;

            double x = px - 2.0 * k, y = py - 22.0 * k, size = 24.0 * k;
            D2D1_COLOR_F color = mk_color(m, "color");
            D2D1_COLOR_F halo = mk_color(m, "halo");

            // Soft drop shadow at (0, +2*k) with ~3*k spread (color 0x00000038)
            static const double sh_spread[4] = {1.5, 1.0, 0.5, 0.0};
            static const float sh_alpha[4] = {0.03f, 0.05f, 0.07f, 0.09f};
            for (int si = 0; si < 4; si++) {
              double ex = sh_spread[si] * k;
              ID2D1PathGeometry *sh =
                  mk_pin_geometry(d2d, x - ex, y + 2.0 * k - ex, size + 2.0 * ex, 0.0, 12.0 * k + ex, 3.0 * k + ex * 0.5);
              if (sh) {
                brush->SetColor(D2D1::ColorF(0.0f, 0.0f, 0.0f, sh_alpha[si]));
                rt->FillGeometry(sh, brush);
                sh->Release();
              }
            }

            ID2D1PathGeometry *outer = mk_pin_geometry(d2d, x, y, size, 0.0, 12.0 * k, 3.0 * k);
            if (outer) {
              brush->SetColor(halo);
              rt->FillGeometry(outer, brush);
              outer->Release();
            }
            ID2D1PathGeometry *inner = mk_pin_geometry(d2d, x, y, size, 2.0 * k, 10.0 * k, 1.5 * k);
            if (inner) {
              brush->SetColor(color);
              rt->FillGeometry(inner, brush);
              inner->Release();
            }
            char num[32];
            snprintf(num, sizeof num, "%d", n);
            mk_draw_text(d2d, dw, rt, brush, round_style, num, 11.0 * k, 650, halo, x + size * 0.5,
                         y + size * 0.5 + 11.0 * k * 0.36, 0.0, 1);
          }
        }

        if (SUCCEEDED(rt->EndDraw())) {
          // Convert premultiplied BGRA back to straight BGRA for standard PNG encoding
          if (SUCCEEDED(wic->CreateFormatConverter(&bgra_out)) &&
              SUCCEEDED(bgra_out->Initialize(wic_bmp, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, NULL, 0.0,
                                             WICBitmapPaletteTypeCustom)) &&
              SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &out_stream)) &&
              SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
              SUCCEEDED(enc->Initialize(out_stream, WICBitmapEncoderNoCache)) &&
              SUCCEEDED(enc->CreateNewFrame(&put, NULL)) && SUCCEEDED(put->Initialize(NULL)) &&
              SUCCEEDED(put->WriteSource(bgra_out, NULL)) && SUCCEEDED(put->Commit()) &&
              SUCCEEDED(enc->Commit())) {
            HGLOBAL g = NULL;
            STATSTG st = {};
            if (SUCCEEDED(GetHGlobalFromStream(out_stream, &g)) &&
                SUCCEEDED(out_stream->Stat(&st, STATFLAG_NONAME))) {
              uint64_t m = st.cbSize.QuadPart;
              if (m > 0 && m <= (uint64_t)0x7fffffff) {
                const void *p = GlobalLock(g);
                if (p) {
                  uint8_t *buf = (uint8_t *)malloc((size_t)m);
                  if (buf) {
                    memcpy(buf, p, (size_t)m);
                    *out_png = buf;
                    *out_len = (size_t)m;
                    ok = 1;
                  }
                  GlobalUnlock(g);
                }
              }
            }
          }
        }
      }
    }
  }

  if (put) put->Release();
  if (enc) enc->Release();
  if (out_stream) out_stream->Release();
  if (bgra_out) bgra_out->Release();
  if (round_style) round_style->Release();
  if (brush) brush->Release();
  if (rt) rt->Release();
  if (dw) dw->Release();
  if (d2d) d2d->Release();
  if (wic_bmp) wic_bmp->Release();
  if (pbgra) pbgra->Release();
  if (turn) turn->Release();
  if (frame) frame->Release();
  if (dec) dec->Release();
  if (in) in->Release();
  if (wic) wic->Release();
  jv_free(&root);
  return ok;
}

struct MarksSlot {
  int state;   // 0 drawing, 1 done, -1 failed or taken
  int untold;  // finished, not yet reported by mb_marks_tell
  uint8_t *png;
  size_t len;
};

struct MarksWork {
  int id;
  uint8_t *img;
  size_t img_len;
  char *json;
};

static MarksSlot *marks_slots = NULL;
static int nmarks_slots = 0, marks_cap = 0;

static void CALLBACK marks_work_cb(PTP_CALLBACK_INSTANCE, void *ctx) {
  MarksWork *w = (MarksWork *)ctx;
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  uint8_t *png = NULL;
  size_t png_len = 0;
  int ok = mk_draw_windows(w->img, w->img_len, w->json, &png, &png_len);
  if (SUCCEEDED(co)) CoUninitialize();
  EnterCriticalSection(&lock);
  if (w->id > 0 && w->id < nmarks_slots) {
    marks_slots[w->id].png = ok ? png : NULL;
    marks_slots[w->id].len = ok ? png_len : 0;
    marks_slots[w->id].state = ok ? 1 : -1;
    marks_slots[w->id].untold = 1;
    png = NULL;
  }
  LeaveCriticalSection(&lock);
  free(png);
  free(w->img);
  free(w->json);
  free(w);
  mb_app_wake();
}

}  // namespace

static int32_t mb_marks_start_raw(const uint8_t *img, size_t img_len, const char *json_utf8, size_t json_len) {
  setup();
  MarksWork *w = (MarksWork *)MB_IMAGE_CALLOC(1, sizeof(MarksWork));
  if (!w) return 0;
  w->img = (uint8_t *)MB_IMAGE_MALLOC(img_len ? img_len : 1);
  w->json = (char *)MB_IMAGE_MALLOC(json_len + 1);
  if (!w->img || !w->json) {
    free(w->img);
    free(w->json);
    free(w);
    return 0;
  }
  if (img && img_len) memcpy(w->img, img, img_len);
  w->img_len = img_len;
  if (json_utf8 && json_len) memcpy(w->json, json_utf8, json_len);
  w->json[json_len] = 0;

  EnterCriticalSection(&lock);
  if (nmarks_slots == 0) nmarks_slots = 1;  // 0 is none
  if (nmarks_slots >= marks_cap) {
    int cap = marks_cap ? marks_cap * 2 : 16;
    MarksSlot *grown = (MarksSlot *)MB_IMAGE_REALLOC(marks_slots, (size_t)cap * sizeof *marks_slots);
    if (!grown) {
      LeaveCriticalSection(&lock);
      free(w->img);
      free(w->json);
      free(w);
      return 0;
    }
    marks_slots = grown;
    marks_cap = cap;
  }
  int id = nmarks_slots++;
  marks_slots[id] = {};
  w->id = id;
  LeaveCriticalSection(&lock);

  if (!TrySubmitThreadpoolCallback(marks_work_cb, w, &pool_env)) {
    EnterCriticalSection(&lock);
    marks_slots[id].state = -1;
    marks_slots[id].untold = 1;
    LeaveCriticalSection(&lock);
    free(w->img);
    free(w->json);
    free(w);
    mb_app_wake();
  }
  return id;
}

static int mb_marks_take_png_raw(int32_t id, uint8_t **out_data, size_t *out_len) {
  *out_data = NULL;
  *out_len = 0;
  if (!pool) return 0;
  EnterCriticalSection(&lock);
  int ok = 0;
  if (id > 0 && id < nmarks_slots) {
    MarksSlot *s = &marks_slots[id];
    if (s->state == 1) {
      if (s->png && s->len > 0) {
        *out_data = s->png;
        *out_len = s->len;
        ok = 1;
      } else {
        free(s->png);
      }
      s->png = NULL;
      s->len = 0;
      s->state = -1;
      s->untold = 0;
    }
  }
  LeaveCriticalSection(&lock);
  return ok;
}

extern "C" {

void mb_marks_tell(mb_outside_fn f) {
  if (!pool) return;
  EnterCriticalSection(&lock);
  int n = nmarks_slots;
  LeaveCriticalSection(&lock);
  for (int id = 1; id < n; id++) {
    EnterCriticalSection(&lock);
    int tell = id < nmarks_slots && marks_slots[id].untold && marks_slots[id].state != 0;
    int state = tell ? marks_slots[id].state : 0;
    if (tell) marks_slots[id].untold = 0;
    LeaveCriticalSection(&lock);
    if (tell && f) f(MB_OUTSIDE_MARKS, id, state);
  }
}

int32_t mb_host_marks_start(moonbit_bytes_t image, moonbit_string_t marks) {
  int32_t img_len = Moonbit_array_length(image);
  int32_t u16_len = Moonbit_array_length(marks);
  char *utf8 = NULL;
  size_t utf8_len = 0;
  if (u16_len > 0) {
    int n = WideCharToMultiByte(CP_UTF8, 0, (const wchar_t *)marks, u16_len, NULL, 0, NULL, NULL);
    if (n > 0) {
      utf8 = (char *)MB_IMAGE_MALLOC((size_t)n + 1);
      if (!utf8) return 0;
      WideCharToMultiByte(CP_UTF8, 0, (const wchar_t *)marks, u16_len, utf8, n, NULL, NULL);
      utf8[n] = 0;
      utf8_len = (size_t)n;
    }
  }
  int32_t id = mb_marks_start_raw((const uint8_t *)image, img_len > 0 ? (size_t)img_len : 0, utf8 ? utf8 : "", utf8_len);
  free(utf8);
  return id;
}

int32_t mb_host_marks_state(int32_t id) {
  if (!pool) return -1;
  EnterCriticalSection(&lock);
  int st = (id > 0 && id < nmarks_slots) ? marks_slots[id].state : -1;
  LeaveCriticalSection(&lock);
  return st;
}

moonbit_bytes_t mb_host_marks_png(int32_t id) {
  uint8_t *data = NULL;
  size_t len = 0;
  int ok = mb_marks_take_png_raw(id, &data, &len);
  moonbit_bytes_t out = moonbit_make_bytes(ok ? (int32_t)len : 0, 0);
  if (ok && data && len > 0) memcpy(out, data, len);
  free(data);
  return out;
}

}  // extern "C"
