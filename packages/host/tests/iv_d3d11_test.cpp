// remote/iv_d3d11.cpp on a WARP device of its own, as an embedder drives it: packets made with iv_wire_encode and
// replayed into BGRA8 targets of the test's, read back. ClearType's three coverages in their channels, an image, a
// glyph from an R8 mask, frosted and liquid glass, a frame based on the one before drawn only where damaged (and whole
// on a target that never held it), two surfaces with the same image ID under the same glass, leases, aliasing and
// the budgets refused, a lost device (IV_DEVICE_LOST) said at every call that can say it and kept, the service
// destroyed over a lease in flight once lost, and the device's, context's and targets' references given back whole.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "iv_gpu.h"

// (iv_d3d11.cpp built with IV_D3D11_TEST)
struct iv_d3d11_test_stats {
  size_t live_bytes, bytes, pending, intermediates;
  int submitted, glass_blurs, encode_missing;
  long baked_hits, runtime_compiles, baked_miss;
};
extern "C" void iv_d3d11_test_stats_of(iv_gpu *g, iv_d3d11_test_stats *out);
extern "C" void iv_d3d11_test_set_live_bytes(iv_gpu *g, size_t bytes);
// (iv_d3d11.cpp's IV_D3D11_FAULT_*: the call at `at` answers `hr` instead of being made, or once it has been made
// `skip` times; 0 disarms)
enum { F_REMOVED = 1, F_RES_TEXTURE, F_RES_VIEW, F_PASS_TEXTURE, F_VBUF, F_MAP, F_RTV, F_BACKDROP, F_PASS_LOST, F_CORE };
extern "C" void iv_d3d11_test_fault(int at, long hr);
extern "C" void iv_d3d11_test_fault_after(int at, long hr, int skip);

static int failed;
static int checks;
#define CHECK(x)                                                         \
  do {                                                                   \
    checks++;                                                            \
    if (!(x)) {                                                          \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);       \
      failed++;                                                          \
    }                                                                    \
  } while (0)

enum { W = 128, H = 128, MOST = 16, INST = IV_INSTANCE_FLOATS, IMAGE = 7, EPOCH = 5, GEN = 7 };

static ID3D11Device *dev;
static ID3D11DeviceContext *ctx;
static iv_gpu *gpu;
static iv_frame fr;
static float scene[MOST * INST];
static uint8_t packet[IV_MAX_BYTES];
static uint8_t atlas_px[64 * 16 * 4], mask_px[16 * 16], magenta[4 * 4 * 4], green[4 * 4 * 4];
static uint64_t serials[3];

static ULONG refs_of(IUnknown *u) {
  u->AddRef();
  return u->Release();
}

static iv_d3d11_test_stats stats(void) {
  iv_d3d11_test_stats s;
  iv_d3d11_test_stats_of(gpu, &s);
  return s;
}

static bool make_device(ID3D11Device **d, ID3D11DeviceContext **c) {
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3,
                                 D3D11_SDK_VERSION, d, NULL, c);
  if (FAILED(hr) || !*d || !*c) {
    fprintf(stderr, "FAIL: WARP device: 0x%08lx\n", (unsigned long)hr);
    return false;
  }
  return true;
}

static ID3D11Texture2D *texture(ID3D11Device *d, DXGI_FORMAT format, UINT bind, UINT side = W) {
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = side;
  td.Height = side;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = format;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = bind;
  ID3D11Texture2D *t = NULL;
  if (FAILED(d->CreateTexture2D(&td, NULL, &t))) return NULL;
  return t;
}

static ID3D11Texture2D *target(void) {
  return texture(dev, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
}

// The target read back, BGRA rows (freed by the caller).
static uint8_t *pixels(ID3D11Texture2D *t) {
  D3D11_TEXTURE2D_DESC td;
  t->GetDesc(&td);
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *st = NULL;
  HRESULT made = dev->CreateTexture2D(&td, NULL, &st);
  CHECK(SUCCEEDED(made) && st);
  if (FAILED(made) || !st) return NULL;
  ctx->CopyResource(st, t);
  uint8_t *out = (uint8_t *)malloc((size_t)W * H * 4);
  D3D11_MAPPED_SUBRESOURCE m;
  if (out && SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
    for (int y = 0; y < H; y++) memcpy(out + (size_t)y * W * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, W * 4);
    ctx->Unmap(st, 0);
  } else {
    free(out);
    out = NULL;
  }
  st->Release();
  CHECK(out != NULL);
  return out;
}

// pixel (x, y): B, G, R, A
static const uint8_t *at(const uint8_t *px, int x, int y) { return px + ((size_t)y * W + x) * 4; }

static int differing(const uint8_t *a, const uint8_t *b) {
  int n = 0;
  for (size_t i = 0; i < (size_t)W * H * 4; i++) n += a[i] != b[i];
  return n;
}

// A frame of `surface` in `slot`: whole with its resources (base 0) or based on frame `base`, black ground.
static void begin(uint32_t surface, uint32_t slot, uint64_t base, uint32_t flags) {
  memset(&fr, 0, sizeof fr);
  fr.struct_size = sizeof fr;
  fr.abi_version = IV_WIRE_V1;
  fr.capabilities = IV_CAP_BACKDROP;
  fr.flags = flags;
  fr.epoch = EPOCH;
  fr.generation = GEN;
  fr.serial = ++serials[surface];
  fr.base_serial = base;
  fr.surface = surface;
  fr.slot = slot;
  fr.atlas_generation = 1;
  fr.width = W;
  fr.height = H;
  fr.scale = 1.0f;
  fr.logical_width = (float)W;
  fr.logical_height = (float)H;
  fr.clear[3] = 1.0f;
}

static void update(uint32_t id, uint32_t format, uint32_t x, uint32_t y, uint32_t w, uint32_t h, const uint8_t *px) {
  iv_update *u = &fr.updates[fr.update_count++];
  u->id = id;
  u->format = format;
  u->rect = {x, y, w, h};
  u->length = format == IV_DROP ? 0 : w * h * (format == IV_R8 ? 1 : 4);
  u->pixels = format == IV_DROP ? NULL : px;
}

static float *inst(double x, double y, double w, double h, double kind, double r, double g, double b, double a,
                   double tid) {
  float *p = scene + (size_t)fr.instance_count++ * INST;
  memset(p, 0, INST * sizeof(float));
  p[0] = (float)x;
  p[1] = (float)y;
  p[2] = (float)w;
  p[3] = (float)h;
  p[5] = (float)kind;
  p[8] = (float)r;
  p[9] = (float)g;
  p[10] = (float)b;
  p[11] = (float)a;
  p[16] = p[17] = -1e9f;
  p[18] = p[19] = 1e9f;
  p[20] = (float)tid;
  return p;
}

static float *glyph(double x, double y, double u, double r, double g, double b) {
  float *p = inst(x, y, 16, 16, 1, r, g, b, 1.0, 0);
  p[12] = (float)u;
  p[14] = p[15] = 16.0f;
  return p;
}

// The frame (fr, scene) packed and handed to the device, into `t` (with `bg` behind it).
static iv_result submit(ID3D11Texture2D *t, ID3D11Texture2D *bg, iv_gpu_lease *lease, void *context = NULL,
                        uint32_t import_count = 0) {
  size_t size = 0;
  iv_result wire = iv_wire_encode(&fr, scene, MOST * INST, packet, sizeof packet, &size);
  CHECK(wire == IV_OK);
  if (wire != IV_OK) return wire;
  iv_gpu_pass pass = {};
  pass.struct_size = sizeof pass;
  pass.backend = IV_GPU_D3D11;
  pass.surface = fr.surface;
  pass.slot = fr.slot;
  pass.backdrop_id = fr.backdrop;
  pass.native.d3d11.context = context ? context : ctx;
  pass.native.d3d11.target = t;
  pass.native.d3d11.backdrop = bg;
  pass.import_count = import_count;
  return iv_gpu_encode(gpu, &pass, packet, size, lease);
}

static void fixtures(void) {
  // (atlas texels BGRA: [0, 16) red's coverage alone, [16, 32) blue's alone, [32, 48) all three)
  for (int y = 0; y < 16; y++)
    for (int x = 0; x < 48; x++) {
      uint8_t *p = atlas_px + ((size_t)y * 64 + x) * 4;
      p[0] = x >= 16 ? 255 : 0;
      p[1] = x >= 32 ? 255 : 0;
      p[2] = x < 16 || x >= 32 ? 255 : 0;
      p[3] = 255;
    }
  memset(mask_px, 255, sizeof mask_px);
  for (int i = 0; i < 16; i++) {
    uint8_t *m = magenta + i * 4, *g = green + i * 4;
    m[0] = 255, m[1] = 0, m[2] = 255, m[3] = 255;
    g[0] = 0, g[1] = 255, g[2] = 0, g[3] = 255;
  }
}

static void test_create(void) {
  iv_gpu *g = NULL;
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V1;
  d.capabilities = IV_CAP_BACKDROP;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;
  CHECK(iv_gpu_create(NULL, &g) == IV_INVALID);
  CHECK(iv_gpu_create(&d, NULL) == IV_INVALID);
  iv_gpu_device bad = d;
  bad.struct_size = (uint32_t)offsetof(iv_gpu_device, gpu3d_api) - 1;
  CHECK(iv_gpu_create(&bad, &g) == IV_INVALID);
  bad = d;
  bad.epoch = 0;
  CHECK(iv_gpu_create(&bad, &g) == IV_INVALID);
  bad = d;
  bad.backend = IV_GPU_METAL;
  CHECK(iv_gpu_create(&bad, &g) == IV_UNSUPPORTED);
  bad = d;
  bad.abi_version = 3;
  CHECK(iv_gpu_create(&bad, &g) == IV_UNSUPPORTED);
  const uint32_t refused[] = {IV_CAP_SHADER, IV_CAP_SHADER | IV_CAP_LAYER, IV_CAP_SHADER | IV_CAP_MESH,
                              IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D, IV_CAP_SHADER | IV_CAP_IMPORT, 0x100};
  for (uint32_t caps : refused) {
    bad = d;
    bad.abi_version = IV_WIRE_V2;
    bad.capabilities = caps;
    CHECK(iv_gpu_create(&bad, &g) == IV_UNSUPPORTED);
  }
  bad = d;
  bad.live_bytes = 1;
  CHECK(iv_gpu_create(&bad, &g) == IV_INVALID);
  bad.live_bytes = (uint64_t)IV_GPU_LIVE_BYTES_MAX + 1;
  CHECK(iv_gpu_create(&bad, &g) == IV_INVALID);
  bad = d;
  bad.native.d3d11.device = NULL;
  CHECK(iv_gpu_create(&bad, &g) == IV_INVALID);
  // (a context of another device)
  ID3D11Device *other = NULL;
  ID3D11DeviceContext *other_ctx = NULL;
  if (make_device(&other, &other_ctx)) {
    bad = d;
    bad.native.d3d11.context = other_ctx;
    CHECK(iv_gpu_create(&bad, &g) == IV_INVALID);
    other_ctx->Release();
    other->Release();
  }
  // (a deferred context of the same device)
  ID3D11DeviceContext *deferred = NULL;
  CHECK(SUCCEEDED(dev->CreateDeferredContext(0, &deferred)) && deferred);
  if (deferred) {
    bad = d;
    bad.native.d3d11.context = deferred;
    CHECK(iv_gpu_create(&bad, &g) == IV_INVALID);
    deferred->Release();
  }
  CHECK(g == NULL);
  // (an older embedder's descriptor, with no live_bytes, and capabilities 0)
  bad = d;
  bad.struct_size = (uint32_t)offsetof(iv_gpu_device, live_bytes);
  bad.capabilities = 0;
  CHECK(iv_gpu_create(&bad, &g) == IV_OK && g);
  if (g) {
    uint8_t report[IV_REPORT_MAX];
    CHECK(iv_gpu_gpu3d_caps(g) == 0);
    CHECK(iv_gpu_take_report(g, report, sizeof report) == 0);
    CHECK(iv_gpu_destroy(g) == IV_OK);
  }
}

// Rects, ClearType's three coverages, an image: drawn whole, read back.
static void test_draw(ID3D11Texture2D *t) {
  begin(1, 0, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
  update(IV_ATLAS_MASK, IV_BGRA8_PREMUL, 0, 0, 64, 16, atlas_px);
  update(IMAGE, IV_BGRA8_PREMUL, 0, 0, 4, 4, magenta);
  float *r = inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
  for (int k = 0; k < 4; k++) r[36 + k] = 6.0f;
  glyph(60, 8, 0, 1.0, 1.0, 1.0);
  glyph(60, 32, 16, 1.0, 1.0, 1.0);
  glyph(60, 56, 32, 0.1, 0.9, 0.1);
  float *im = inst(84, 8, 24, 24, 4, 1.0, 1.0, 1.0, 1.0, IMAGE);
  im[14] = im[15] = 1.0f;
  iv_gpu_lease lease;
  ULONG target_refs = refs_of(t);
  CHECK(submit(t, NULL, &lease) == IV_OK);
  CHECK(lease.serial == fr.serial && lease.surface == 1 && lease.slot == 0 && lease.epoch == EPOCH);
  CHECK(refs_of(t) == target_refs + 1);
  iv_d3d11_test_stats st = stats();
  CHECK(st.submitted >= 5 && st.encode_missing == 0);
  CHECK(st.bytes == (size_t)1024 * 1024 * 4 + 4 * 4 * 4 && st.pending == st.bytes);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  CHECK(refs_of(t) == target_refs);
  CHECK(stats().pending == 0);
  uint8_t *px = pixels(t);
  CHECK(px != NULL);
  if (!px) return;
  const uint8_t *red = at(px, 28, 20), *ground = at(px, 120, 120), *cr = at(px, 68, 16), *cb = at(px, 68, 40);
  const uint8_t *cg = at(px, 68, 64), *image = at(px, 96, 20);
  printf("iv_d3d11_test: red %d,%d,%d ground %d,%d,%d cleartype R %d,%d,%d B %d,%d,%d gray %d,%d,%d image %d,%d,%d\n",
         red[2], red[1], red[0], ground[2], ground[1], ground[0], cr[2], cr[1], cr[0], cb[2], cb[1], cb[0], cg[2],
         cg[1], cg[0], image[2], image[1], image[0]);
  CHECK(red[2] > 200 && red[1] < 60 && red[0] < 60);
  CHECK(ground[2] < 10 && ground[1] < 10 && ground[0] < 10 && ground[3] == 255);
  // (the red coverage alone lights red alone, the blue alone blue: the atlas's channels where they were sent)
  CHECK(cr[2] > 200 && cr[1] < 40 && cr[0] < 40);
  CHECK(cb[0] > 200 && cb[1] < 40 && cb[2] < 40);
  CHECK(cg[1] > 180 && cg[2] < 80 && cg[0] < 80);
  CHECK(image[2] > 200 && image[0] > 200 && image[1] < 60);
  free(px);
}

// A frame based on the one before, drawn only where it is damaged: what is outside kept from the frame before; on a
// target that never held that frame, drawn whole; the same frame whole, the same where damaged.
static void test_partial(ID3D11Texture2D *t) {
  uint64_t base = serials[1];
  begin(1, 1, base, 0);
  float *r = inst(8, 8, 40, 24, 0, 0.1, 0.9, 0.1, 1.0, 0);
  for (int k = 0; k < 4; k++) r[36 + k] = 6.0f;
  glyph(60, 8, 0, 1.0, 1.0, 1.0);
  glyph(60, 32, 16, 1.0, 1.0, 1.0);
  glyph(60, 56, 32, 0.1, 0.9, 0.1);
  float *im = inst(84, 8, 24, 24, 4, 1.0, 1.0, 1.0, 1.0, IMAGE);
  im[14] = im[15] = 1.0f;
  fr.damage_count = 1;
  fr.damage[0] = {10, 10, 12, 12};
  iv_gpu_lease lease;
  CHECK(submit(t, NULL, &lease) == IV_OK);
  int part = stats().submitted;
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  uint8_t *px = pixels(t);
  if (px) {
    const uint8_t *in = at(px, 15, 15), *out = at(px, 40, 25);
    printf("iv_d3d11_test: part drew %d; damaged %d,%d,%d kept %d,%d,%d\n", part, in[2], in[1], in[0], out[2], out[1],
           out[0]);
    CHECK(in[1] > 200 && in[2] < 60);
    CHECK(out[2] > 200 && out[1] < 60);
    CHECK(part < 5);
  }
  // (another target: it never held frame `base`, so all of it is drawn)
  ID3D11Texture2D *fresh = target();
  begin(1, 2, serials[1], 0);
  fr.instance_count = 5;
  fr.damage_count = 1;
  fr.damage[0] = {10, 10, 12, 12};
  CHECK(fresh && submit(fresh, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  uint8_t *whole = fresh ? pixels(fresh) : NULL;
  if (whole) {
    // (the damaged part as the frame drawn whole, the rest the frame before)
    int unlike = 0;
    for (int y = 10; y < 22; y++)
      for (int x = 10; x < 22; x++) unlike += px && memcmp(at(px, x, y), at(whole, x, y), 4) != 0;
    CHECK(px && unlike == 0);
    CHECK(at(whole, 40, 25)[1] > 200 && at(whole, 40, 25)[2] < 60);
    CHECK(at(whole, 96, 20)[2] > 200 && at(whole, 96, 20)[0] > 200);
  }
  // (the first target redrawn whole with the same frame: what the part left is the same outside the old rect's red)
  begin(1, 0, 0, IV_FULL_FRAME);
  fr.instance_count = 5;
  CHECK(submit(t, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  uint8_t *cold = pixels(t);
  if (cold && whole) CHECK(differing(cold, whole) == 0);
  free(px);
  free(whole);
  free(cold);
  if (fresh) fresh->Release();
}

// A red and a blue half with frosted (5) or liquid (6) glass across their seam (x = 64), or none.
static void halves(int kind) {
  inst(0, 0, 64, H, 0, 0.9, 0.1, 0.1, 1.0, 0);
  inst(64, 0, 64, H, 0, 0.1, 0.2, 0.9, 1.0, 0);
  if (kind == 5) {
    float *g = inst(24, 40, 80, 48, 5, 1.0, 1.0, 1.0, 0.3, -1);
    g[4] = 12.0f;
    g[6] = 1.0f;
    g[7] = 6.0f;
    g[15] = 1.0f;
  } else if (kind == 6) {
    float *g = inst(32, 40, 64, 32, 6, 1.0, 1.0, 1.0, 0.404, -602);
    g[4] = 10.0f;
    g[6] = 1.0f;
    g[7] = 2.0f;
    g[15] = 1.0f;
    g[21] = 3.0f;
  }
}

static void test_glass(ID3D11Texture2D *t) {
  iv_gpu_lease lease;
  uint8_t *drawn[3] = {};
  const int kinds[3] = {0, 5, 6};
  for (int i = 0; i < 3; i++) {
    begin(1, 0, 0, IV_FULL_FRAME);
    halves(kinds[i]);
    int blurs = stats().glass_blurs;
    CHECK(submit(t, NULL, &lease) == IV_OK);
    CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
    if (kinds[i] == 5) CHECK(stats().glass_blurs == blurs + 1);
    drawn[i] = pixels(t);
  }
  if (drawn[0] && drawn[1] && drawn[2]) {
    const uint8_t *plain = at(drawn[0], 62, 64), *frost = at(drawn[1], 62, 64), *liquid = at(drawn[2], 64, 56);
    const uint8_t *flat = at(drawn[0], 64, 56);
    printf("iv_d3d11_test: seam plain %d,%d,%d frosted %d,%d,%d liquid %d,%d,%d over %d,%d,%d\n", plain[2], plain[1],
           plain[0], frost[2], frost[1], frost[0], liquid[2], liquid[1], liquid[0], flat[2], flat[1], flat[0]);
    CHECK(frost[0] > plain[0] + 60);
    CHECK(abs(liquid[0] - flat[0]) + abs(liquid[1] - flat[1]) + abs(liquid[2] - flat[2]) > 24);
    CHECK(liquid[3] == 255);
    CHECK(differing(drawn[0], drawn[2]) > 200);
  }
  for (uint8_t *p : drawn) free(p);
}

// Image IMAGE is magenta on surface 1 and green on surface 2; the same glass over it on each: each sees its own.
// Two surfaces holding different pictures under the same IDs (an image; then the atlas's texels under a glyph), then
// the same frame, with no update, drawn on each in turn under the same glass: each blurs its own, never the other's
// kept blur.
static void test_surfaces(ID3D11Texture2D *t, ID3D11Texture2D *t2) {
  static uint8_t no_cover[64 * 16 * 4];
  iv_gpu_lease lease;
  for (int glyphs = 0; glyphs < 2; glyphs++) {
    for (uint32_t surface = 1; surface <= 2; surface++) {
      begin(surface, 0, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
      if (glyphs) update(IV_ATLAS_MASK, IV_BGRA8_PREMUL, 0, 0, 64, 16, surface == 1 ? atlas_px : no_cover);
      if (!glyphs || surface == 1) update(IMAGE, IV_BGRA8_PREMUL, 0, 0, 4, 4, surface == 1 ? magenta : green);
      CHECK(submit(surface == 1 ? t : t2, NULL, &lease) == IV_OK);
      CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
    }
    for (int round = 0; round < 2; round++)
      for (uint32_t surface = 1; surface <= 2; surface++) {
        begin(surface, 0, 0, IV_FULL_FRAME);
        if (glyphs) {
          float *p = inst(0, 0, W, H, 1, 1.0, 1.0, 1.0, 1.0, 0);
          p[12] = 32.0f;
          p[14] = p[15] = 16.0f;
        } else {
          float *im = inst(0, 0, W, H, 4, 1.0, 1.0, 1.0, 1.0, IMAGE);
          im[14] = im[15] = 1.0f;
        }
        float *g = inst(24, 40, 80, 48, 5, 1.0, 1.0, 1.0, 0.3, -1);
        g[4] = 12.0f;
        g[6] = 1.0f;
        g[7] = 6.0f;
        g[15] = 1.0f;
        int blurs = stats().glass_blurs;
        CHECK(submit(surface == 1 ? t : t2, NULL, &lease) == IV_OK);
        CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
        CHECK(stats().glass_blurs == blurs + 1);
        uint8_t *px = pixels(surface == 1 ? t : t2);
        if (px) {
          const uint8_t *c = at(px, 64, 64);
          printf("iv_d3d11_test: %s surface %u round %d under glass %d,%d,%d\n", glyphs ? "glyphs" : "image", surface,
                 round, c[2], c[1], c[0]);
          if (glyphs && surface == 1) CHECK(c[0] > 150 && c[1] > 150 && c[2] > 150);
          else if (glyphs) CHECK(c[0] < 120 && c[1] < 120 && c[2] < 120);
          else if (surface == 1) CHECK(c[2] > c[1] + 60 && c[0] > c[1] + 60);
          else CHECK(c[1] > c[2] + 60 && c[1] > c[0] + 60);
        }
        free(px);
      }
  }
  // (an R8 mask on surface 2: each texel's coverage in all four channels)
  begin(2, 1, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
  update(IV_ATLAS_MASK, IV_R8, 0, 0, 16, 16, mask_px);
  glyph(8, 8, 0, 0.1, 0.9, 0.1);
  CHECK(submit(t2, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  uint8_t *px = pixels(t2);
  if (px) CHECK(at(px, 16, 16)[1] > 180 && at(px, 16, 16)[2] < 80);
  free(px);
}

// A ground not opaque: premultiplied once (not twice), never taken for an opaque rect over it, and glass over it
// blurred anew when its alpha changes.
static void test_ground(void) {
  ID3D11Texture2D *t4 = target();
  CHECK(t4 != NULL);
  if (!t4) return;
  iv_gpu_lease lease;
  begin(1, 0, 0, IV_FULL_FRAME);
  fr.clear[0] = 1.0f;
  fr.clear[3] = 0.5f;
  CHECK(submit(t4, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  uint8_t *px = pixels(t4);
  if (px) {
    const uint8_t *c = at(px, 64, 64);
    printf("iv_d3d11_test: ground (1,0,0,0.5) drawn %d,%d,%d,%d\n", c[2], c[1], c[0], c[3]);
    CHECK(c[2] >= 120 && c[2] <= 136 && c[1] <= 2 && c[0] <= 2 && c[3] >= 120 && c[3] <= 136);
  }
  free(px);
  begin(1, 0, 0, IV_FULL_FRAME);
  fr.clear[3] = 0.5f;
  inst(0, 0, W, H, 0, 0.0, 0.0, 0.0, 1.0, 0);
  CHECK(submit(t4, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  px = pixels(t4);
  if (px) CHECK(at(px, 64, 64)[3] == 255 && at(px, 64, 64)[2] <= 2);
  free(px);
  uint8_t *drawn[2] = {};
  for (int i = 0; i < 2; i++) {
    begin(1, 0, 0, IV_FULL_FRAME);
    fr.clear[0] = 1.0f;
    fr.clear[3] = i ? 0.8f : 0.2f;
    float *g = inst(24, 40, 80, 48, 5, 1.0, 1.0, 1.0, 0.3, -1);
    g[4] = 12.0f;
    g[6] = 1.0f;
    g[7] = 6.0f;
    g[15] = 1.0f;
    int blurs = stats().glass_blurs;
    CHECK(submit(t4, NULL, &lease) == IV_OK);
    CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
    CHECK(stats().glass_blurs == blurs + 1);
    drawn[i] = pixels(t4);
  }
  if (drawn[0] && drawn[1]) {
    const uint8_t *a = at(drawn[0], 64, 64), *b = at(drawn[1], 64, 64);
    printf("iv_d3d11_test: glass over ground alpha 0.2 %d,%d,%d,%d, 0.8 %d,%d,%d,%d\n", a[2], a[1], a[0], a[3], b[2],
           b[1], b[0], b[3]);
    CHECK(abs(a[2] - b[2]) + abs(a[3] - b[3]) > 100);
  }
  free(drawn[0]);
  free(drawn[1]);
  t4->Release();
}

// A host's predication left on the context (an empty occlusion query: every draw and clear dropped) undone before
// the frame: drawn as without it.
static void test_host_state(void) {
  ID3D11Predicate *pred = NULL;
  D3D11_QUERY_DESC qd = {D3D11_QUERY_OCCLUSION_PREDICATE, 0};
  ID3D11Texture2D *t5 = target();
  CHECK(t5 && SUCCEEDED(dev->CreatePredicate(&qd, &pred)) && pred);
  if (!t5 || !pred) {
    if (t5) t5->Release();
    if (pred) pred->Release();
    return;
  }
  ctx->Begin(pred);
  ctx->End(pred);
  ctx->SetPredication(pred, FALSE);
  iv_gpu_lease lease;
  begin(1, 0, 0, IV_FULL_FRAME);
  inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
  CHECK(submit(t5, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  ctx->SetPredication(NULL, FALSE);
  uint8_t *px = pixels(t5);
  if (px) CHECK(at(px, 28, 20)[2] > 200 && at(px, 28, 20)[1] < 60 && at(px, 100, 100)[3] == 255);
  free(px);
  pred->Release();
  t5->Release();
}

static void test_refused(ID3D11Texture2D *t, ID3D11Texture2D *t2) {
  iv_gpu_lease lease, held;
  begin(1, 0, 0, IV_FULL_FRAME);
  inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
  CHECK(submit(t, NULL, &held) == IV_OK);
  // (the slot in flight, its target in flight on another surface, the device's state as it was)
  begin(1, 0, 0, IV_FULL_FRAME);
  inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
  CHECK(submit(t2, NULL, &lease) == IV_NO_SPACE);
  serials[1]--;
  begin(2, 0, 0, IV_FULL_FRAME);
  inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
  CHECK(submit(t, NULL, &lease) == IV_NO_SPACE);
  CHECK(iv_gpu_unbind(gpu, 1, GEN) == IV_NO_SPACE);
  CHECK(iv_gpu_destroy(gpu) == IV_NO_SPACE);
  iv_gpu_lease wrong = held;
  wrong.serial++;
  CHECK(iv_gpu_retire(gpu, &wrong) == IV_STALE);
  CHECK(iv_gpu_retire(gpu, &held) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &held) == IV_STALE);
  // (the packet just retired, again: stale)
  begin(1, 0, 0, IV_FULL_FRAME);
  fr.serial = serials[1] = held.serial;
  inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
  CHECK(submit(t, NULL, &lease) == IV_STALE);
  // (targets and passes it cannot take: refused before the packet is read)
  ID3D11Texture2D *rgba = texture(dev, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
  ID3D11Texture2D *no_srv = texture(dev, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET);
  ID3D11Device *other = NULL;
  ID3D11DeviceContext *other_ctx = NULL;
  ID3D11Texture2D *elsewhere = make_device(&other, &other_ctx)
                                   ? texture(other, DXGI_FORMAT_B8G8R8A8_UNORM,
                                             D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE)
                                   : NULL;
  ID3D11Texture2D *bad[] = {rgba, no_srv, elsewhere, NULL};
  for (ID3D11Texture2D *b : bad) CHECK(submit(b, NULL, &lease) == IV_INVALID);
  CHECK(submit(t, NULL, &lease, other_ctx) == IV_INVALID);
  CHECK(submit(t, NULL, &lease, NULL, 1) == IV_INVALID);
  // (a backdrop that is the target, one not said by the frame, a frame not the target's size)
  begin(1, 0, 0, IV_FULL_FRAME);
  inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
  fr.backdrop = 99;
  CHECK(submit(t, t, &lease) == IV_INVALID);
  fr.backdrop = 0;
  CHECK(submit(t, t2, &lease) == IV_INVALID);
  // (a frame not the target's size)
  fr.width = W / 2;
  fr.logical_width = (float)(W / 2);
  CHECK(submit(t, NULL, &lease) == IV_INVALID);
  IUnknown *made[] = {rgba, no_srv, elsewhere, other_ctx, other};
  for (IUnknown *u : made)
    if (u) u->Release();
  // (a backdrop drawn where the frame says: surface 2's last frame, its green glyph)
  begin(1, 0, 0, IV_FULL_FRAME);
  fr.backdrop = 99;
  float *b = inst(0, 0, W, H, 4, 1.0, 1.0, 1.0, 1.0, 99);
  b[14] = b[15] = 1.0f;
  CHECK(submit(t, t2, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  uint8_t *px = pixels(t);
  if (px) CHECK(at(px, 16, 16)[1] > 180 && at(px, 16, 16)[2] < 100 && at(px, 100, 100)[1] < 40);
  free(px);
}

static void test_budget(ID3D11Texture2D *t, ID3D11Texture2D *t2) {
  static uint8_t big[900 * 900 * 4];
  memset(big, 128, sizeof big);
  iv_gpu_lease lease, held;
  const size_t mib = 1024 * 1024;
  // live: a table grown past the budget refused, the replica left as it was and drawn from after
  size_t before = stats().bytes;
  iv_d3d11_test_set_live_bytes(gpu, before + mib);
  begin(1, 0, serials[1], 0);
  update(IMAGE + 1, IV_BGRA8_PREMUL, 0, 0, 800, 800, big);
  CHECK(submit(t, NULL, &lease) == IV_LIMIT);
  serials[1]--;
  CHECK(stats().bytes == before);
  begin(1, 0, serials[1], 0);
  float *im = inst(84, 8, 24, 24, 4, 1.0, 1.0, 1.0, 1.0, IMAGE);
  im[14] = im[15] = 1.0f;
  fr.damage_count = 1;
  fr.damage[0] = {80, 4, 32, 32};
  CHECK(submit(t, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  uint8_t *px = pixels(t);
  if (px) CHECK(at(px, 96, 20)[2] > 200 && at(px, 96, 20)[0] > 200 && at(px, 96, 20)[1] < 60);
  free(px);
  // pending: an image a lease holds and its replacement together past the budget (each alone within it), refused
  // till the lease retires
  begin(1, 0, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
  inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
  CHECK(submit(t, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  iv_d3d11_test_set_live_bytes(gpu, 5 * mib);
  begin(2, 0, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
  update(IMAGE, IV_BGRA8_PREMUL, 0, 0, 890, 890, big);
  im = inst(0, 0, W, H, 4, 1.0, 1.0, 1.0, 1.0, IMAGE);
  im[14] = im[15] = 1.0f;
  CHECK(submit(t2, NULL, &held) == IV_OK);
  begin(2, 1, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
  update(IMAGE, IV_BGRA8_PREMUL, 0, 0, 890, 890, big);
  im = inst(0, 0, W, H, 4, 1.0, 1.0, 1.0, 1.0, IMAGE);
  im[14] = im[15] = 1.0f;
  ID3D11Texture2D *t3 = target();
  CHECK(t3 && submit(t3, NULL, &lease) == IV_LIMIT);
  CHECK(stats().pending == (size_t)890 * 890 * 4);
  CHECK(iv_gpu_retire(gpu, &held) == IV_OK);
  CHECK(stats().pending == 0);
  CHECK(t3 && submit(t3, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  if (t3) t3->Release();
  // intermediates: glass's levels (grown past any made yet, on a target twice the side) past the budget, the frame
  // refused and the surface's replica let go of
  ID3D11Texture2D *wide = texture(dev, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE,
                                  2 * W);
  iv_d3d11_test_set_live_bytes(gpu, 16 * 1024);
  begin(2, 0, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
  fr.width = fr.height = 2 * W;
  fr.logical_width = fr.logical_height = (float)(2 * W);
  inst(0, 0, 2 * W, 2 * H, 0, 0.9, 0.1, 0.1, 1.0, 0);
  float *g = inst(8, 8, 2 * W - 16, 2 * H - 16, 5, 1.0, 1.0, 1.0, 0.3, -1);
  g[4] = 12.0f;
  g[6] = 1.0f;
  g[7] = 6.0f;
  g[15] = 1.0f;
  CHECK(wide && submit(wide, NULL, &lease) == IV_LIMIT);
  if (wide) wide->Release();
  begin(2, 0, serials[2] - 1, 0);
  halves(0);
  CHECK(submit(t2, NULL, &lease) == IV_NEED_FULL);
  iv_d3d11_test_set_live_bytes(gpu, IV_GPU_LIVE_BYTES);
  begin(2, 0, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
  halves(5);
  CHECK(submit(t2, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  iv_d3d11_test_stats st = stats();
  printf("iv_d3d11_test: live %zu pending %zu intermediates %zu bytes\n", st.bytes, st.pending, st.intermediates);
  CHECK(st.pending == 0 && st.intermediates > 0 && st.intermediates <= st.live_bytes);
}

// The atlas grown (1024 to 2048 a side): the old page copied from leased with the frame, counted pending beside the
// new one (over the budget refused, the table as it was), given back once the frame retires; the glyph drawn from
// the copy.
static void test_grow(ID3D11Texture2D *t) {
  const size_t mib = 1024 * 1024;
  iv_gpu_lease lease;
  iv_d3d11_test_set_live_bytes(gpu, 16 * mib);
  begin(1, 0, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
  update(IV_ATLAS_MASK, IV_BGRA8_PREMUL, 0, 0, 64, 16, atlas_px);
  glyph(60, 56, 32, 0.1, 0.9, 0.1);
  CHECK(submit(t, NULL, &lease) == IV_OK);
  CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
  CHECK(stats().bytes == 4 * mib && stats().pending == 0);
  for (int pass = 0; pass < 2; pass++) {
    begin(1, 0, 0, IV_FULL_FRAME);
    update(IV_ATLAS_MASK, IV_BGRA8_PREMUL, 1500, 0, 16, 16, atlas_px);
    glyph(60, 56, 32, 0.1, 0.9, 0.1);
    if (pass == 0) {
      CHECK(submit(t, NULL, &lease) == IV_LIMIT);
      serials[1]--;
      CHECK(stats().bytes == 4 * mib && stats().pending == 0);
      iv_d3d11_test_set_live_bytes(gpu, 20 * mib);
      continue;
    }
    CHECK(submit(t, NULL, &lease) == IV_OK);
    iv_d3d11_test_stats st = stats();
    printf("iv_d3d11_test: atlas grown: live %zu, pending %zu\n", st.bytes, st.pending);
    CHECK(st.bytes == 16 * mib && st.pending == 20 * mib);
    CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
    CHECK(stats().pending == 0);
  }
  uint8_t *px = pixels(t);
  if (px) CHECK(at(px, 68, 64)[1] > 180 && at(px, 68, 64)[2] < 80);
  free(px);
  iv_d3d11_test_set_live_bytes(gpu, IV_GPU_LIVE_BYTES);
}

static iv_gpu_device device_of(ID3D11Device *d, ID3D11DeviceContext *c) {
  iv_gpu_device dd = {};
  dd.struct_size = sizeof dd;
  dd.abi_version = IV_WIRE_V1;
  dd.capabilities = IV_CAP_BACKDROP;
  dd.backend = IV_GPU_D3D11;
  dd.epoch = EPOCH;
  dd.native.d3d11.device = d;
  dd.native.d3d11.context = c;
  return dd;
}

// A service of its own on the test's device, surfaces 1 and 2 bound (NULL when refused).
static iv_gpu *fresh_gpu(void) {
  iv_gpu_device dd = device_of(dev, ctx);
  iv_gpu *g = NULL;
  CHECK(iv_gpu_create(&dd, &g) == IV_OK && g != NULL);
  if (g) CHECK(iv_gpu_bind(g, 1, GEN) == IV_OK && iv_gpu_bind(g, 2, GEN) == IV_OK);
  return g;
}

// A frame that reaches every call a fault is armed at: a new image (res_make), the instance buffer, frosted glass
// (the passes' own textures) and, with `backdrop`, a backdrop drawn under it.
static void faulted_frame(uint32_t slot, int backdrop) {
  begin(1, slot, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
  update(IMAGE, IV_BGRA8_PREMUL, 0, 0, 4, 4, magenta);
  if (backdrop) {
    fr.backdrop = 99;
    float *b = inst(0, 0, W, H, 4, 1.0, 1.0, 1.0, 1.0, 99);
    b[14] = b[15] = 1.0f;
  }
  halves(5);
  float *im = inst(84, 8, 24, 24, 4, 1.0, 1.0, 1.0, 1.0, IMAGE);
  im[14] = im[15] = 1.0f;
}

static ULONG settled_refs(IUnknown *u) {
  ctx->ClearState();
  ctx->Flush();
  return refs_of(u);
}

// Leases in flight in slots 0 and 1 of surface 1 on targets `t` and `t2` of a fresh service: slot 0's frame drew a
// glyph from a 1024 atlas and an image; slot 1's grew the atlas to 2048 (the old one its copy source, now leased by
// both) and drew from it. False (the leases not both held) when a frame is refused.
static bool two_leases(ID3D11Texture2D *t, ID3D11Texture2D *t2, iv_gpu_lease *l0, iv_gpu_lease *l1) {
  const size_t mib = 1024 * 1024;
  ULONG t_base = refs_of(t), t2_base = refs_of(t2);
  begin(1, 0, 0, IV_FULL_FRAME | IV_FULL_RESOURCES);
  update(IV_ATLAS_MASK, IV_BGRA8_PREMUL, 0, 0, 64, 16, atlas_px);
  update(IMAGE, IV_BGRA8_PREMUL, 0, 0, 4, 4, magenta);
  glyph(60, 56, 32, 0.1, 0.9, 0.1);
  float *im = inst(84, 8, 24, 24, 4, 1.0, 1.0, 1.0, 1.0, IMAGE);
  im[14] = im[15] = 1.0f;
  iv_result r0 = submit(t, NULL, l0);
  CHECK(r0 == IV_OK);
  if (r0 != IV_OK) return false;
  CHECK(stats().bytes == 4 * mib + 64 && stats().pending == 4 * mib + 64);
  begin(1, 1, 0, IV_FULL_FRAME);
  update(IV_ATLAS_MASK, IV_BGRA8_PREMUL, 1500, 0, 16, 16, atlas_px);
  glyph(60, 56, 32, 0.1, 0.9, 0.1);
  iv_result r1 = submit(t2, NULL, l1);
  CHECK(r1 == IV_OK);
  if (r1 != IV_OK) {
    CHECK(iv_gpu_retire(gpu, l0) == IV_OK);
    return false;
  }
  iv_d3d11_test_stats st = stats();
  printf("iv_d3d11_test: two leases in flight over a grown atlas: live %zu, pending %zu, targets %lu/%lu and "
         "%lu/%lu references\n",
         st.bytes, st.pending, (unsigned long)refs_of(t), (unsigned long)t_base + 1, (unsigned long)refs_of(t2),
         (unsigned long)t2_base + 1);
  // (live: the grown atlas and the image; pending: the old atlas, the grown one and the image, each once)
  CHECK(st.bytes == 16 * mib + 64 && st.pending == 20 * mib + 64);
  CHECK(refs_of(t) == t_base + 1 && refs_of(t2) == t2_base + 1);
  return true;
}

// A device removed or reset: IV_DEVICE_LOST from iv_gpu_create and from every call of a frame that can say it,
// kept for every later frame; a call failing otherwise (out of memory) is IV_NO_SPACE and the next frame drawn. Once
// lost, iv_gpu_destroy lets go of a lease in flight with its target (IV_NO_SPACE before), every reference given back.
// The device found removed only part way through a frame (its first look at GetDeviceRemovedReason still S_OK), and
// leases in flight in two slots at once, one holding an atlas grown and the old one it was copied from, let go of
// whole. Run on services of its own, the main one destroyed.
static void test_device_lost(ID3D11Texture2D *t, ID3D11Texture2D *t2) {
  ULONG dev_base = settled_refs(dev), ctx_base = refs_of(ctx), t_base = refs_of(t), t2_base = refs_of(t2);
  iv_gpu_device dd = device_of(dev, ctx);
  iv_gpu *g = NULL;
  // created on a device already removed, or one lost as the pipelines are made; a pipeline failing otherwise
  iv_d3d11_test_fault(F_REMOVED, (long)DXGI_ERROR_DEVICE_REMOVED);
  CHECK(iv_gpu_create(&dd, &g) == IV_DEVICE_LOST && g == NULL);
  iv_d3d11_test_fault(F_CORE, (long)DXGI_ERROR_DEVICE_RESET);
  CHECK(iv_gpu_create(&dd, &g) == IV_DEVICE_LOST && g == NULL);
  iv_d3d11_test_fault(F_CORE, (long)E_FAIL);
  CHECK(iv_gpu_create(&dd, &g) == IV_UNSUPPORTED && g == NULL);
  iv_d3d11_test_fault(0, 0);
  CHECK(settled_refs(dev) == dev_base && refs_of(ctx) == ctx_base);
  // each call of a frame: lost when it says so, kept lost; out of memory there, refused and drawn after
  const int sites[] = {F_REMOVED, F_RES_TEXTURE, F_RES_VIEW, F_BACKDROP, F_VBUF, F_MAP, F_RTV, F_PASS_TEXTURE,
                       F_PASS_LOST};
  const char *names[] = {"removed", "res_texture", "res_view", "backdrop", "vbuf", "map", "rtv", "pass_texture",
                         "pass_lost"};
  iv_gpu *kept = gpu;
  iv_gpu_lease lease;
  int said = 0;
  for (int i = 0; i < (int)(sizeof sites / sizeof sites[0]); i++)
    for (int lost = 1; lost >= 0; lost--) {
      // (the device's own loss and the passes' report are losses whatever the result)
      if (!lost && (sites[i] == F_REMOVED || sites[i] == F_PASS_LOST)) continue;
      gpu = fresh_gpu();
      if (!gpu) break;
      HRESULT hr = !lost ? E_OUTOFMEMORY : i % 2 ? DXGI_ERROR_DEVICE_RESET : DXGI_ERROR_DEVICE_REMOVED;
      iv_d3d11_test_fault(sites[i], (long)hr);
      faulted_frame(0, 1);
      iv_result rc = submit(t, t2, &lease);
      iv_d3d11_test_fault(0, 0);
      if (rc != (lost ? IV_DEVICE_LOST : IV_NO_SPACE))
        fprintf(stderr, "FAIL: fault at %s (hr 0x%08lx): %d\n", names[i], (unsigned long)hr, (int)rc);
      CHECK(rc == (lost ? IV_DEVICE_LOST : IV_NO_SPACE));
      CHECK(stats().pending == 0);
      faulted_frame(1, 1);
      rc = submit(t, t2, &lease);
      CHECK(rc == (lost ? IV_DEVICE_LOST : IV_OK));
      if (rc == IV_OK) CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
      if (lost) {
        // (kept lost: an invalid packet, an unbound surface, the same answer)
        iv_gpu_pass none = {};
        none.struct_size = sizeof none;
        none.backend = IV_GPU_D3D11;
        none.surface = 9;
        CHECK(iv_gpu_encode(gpu, &none, packet, 4, &lease) == IV_DEVICE_LOST);
        said++;
      }
      CHECK(iv_gpu_destroy(gpu) == IV_OK);
    }
  printf("iv_d3d11_test: device lost said at %d calls and kept\n", said);
  CHECK(said == (int)(sizeof sites / sizeof sites[0]));
  // a lease in flight: kept from destroy till lost, then let go of with its target
  gpu = fresh_gpu();
  if (gpu) {
    iv_gpu_lease held;
    faulted_frame(0, 0);
    CHECK(submit(t, NULL, &held) == IV_OK);
    CHECK(refs_of(t) == t_base + 1 && stats().pending > 0);
    CHECK(iv_gpu_destroy(gpu) == IV_NO_SPACE);
    CHECK(iv_gpu_unbind(gpu, 1, GEN) == IV_NO_SPACE);
    iv_d3d11_test_fault(F_REMOVED, (long)DXGI_ERROR_DEVICE_REMOVED);
    begin(1, 1, 0, IV_FULL_FRAME);
    inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
    CHECK(submit(t2, NULL, &lease) == IV_DEVICE_LOST);
    iv_d3d11_test_fault(0, 0);
    begin(1, 2, 0, IV_FULL_FRAME);
    inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
    CHECK(submit(t2, NULL, &lease) == IV_DEVICE_LOST);
    begin(1, 0, 0, IV_FULL_FRAME);  // (its slot still held: lost said first)
    CHECK(submit(t, NULL, &lease) == IV_DEVICE_LOST);
    CHECK(refs_of(t) == t_base + 1);
    CHECK(iv_gpu_destroy(gpu) == IV_OK);
  }
  // removed part way: GetDeviceRemovedReason is asked as a frame starts (iv_gpu_encode) and once it is drawn
  // (draw); answered S_OK the first `skip` times, removed after. 0: refused before anything is drawn; 1: drawn, then
  // lost; 2: that frame drawn whole and leased, the next one lost as it starts.
  for (int skip = 0; skip <= 2; skip++) {
    gpu = fresh_gpu();
    if (!gpu) break;
    iv_d3d11_test_fault_after(F_REMOVED, (long)DXGI_ERROR_DEVICE_REMOVED, skip);
    faulted_frame(0, 0);
    iv_result rc = submit(t, NULL, &lease);
    iv_d3d11_test_stats st = stats();
    iv_result next = IV_OK;
    if (rc == IV_OK) {
      CHECK(iv_gpu_retire(gpu, &lease) == IV_OK);
      faulted_frame(1, 0);
      next = submit(t, NULL, &lease);
    }
    iv_d3d11_test_fault(0, 0);
    printf("iv_d3d11_test: removed after %d looks: %d (%d instances drawn), then %d\n", skip, (int)rc, st.submitted,
           (int)next);
    CHECK(rc == (skip < 2 ? IV_DEVICE_LOST : IV_OK));
    CHECK(skip == 0 ? st.submitted == 0 : st.submitted > 0);
    if (skip == 2) CHECK(next == IV_DEVICE_LOST);
    // (lost for good, though the device itself answers S_OK again; nothing pending)
    faulted_frame(0, 0);
    CHECK(submit(t, NULL, &lease) == IV_DEVICE_LOST);
    CHECK(stats().pending == 0 && refs_of(t) == t_base);
    CHECK(iv_gpu_destroy(gpu) == IV_OK);
  }
  // leases in flight in slots 0 and 1 of surface 1 on two targets (two_leases): retired one at a time, slot 0's
  // first: what slot 1 still holds (the old atlas, its copy source, and the grown one) stays pending, the image
  // (drawn by slot 0 alone) no longer; then slot 1's, nothing pending.
  gpu = fresh_gpu();
  if (gpu) {
    const size_t mib = 1024 * 1024;
    iv_gpu_lease l0, l1;
    if (two_leases(t, t2, &l0, &l1)) {
      CHECK(iv_gpu_retire(gpu, &l0) == IV_OK);
      iv_d3d11_test_stats st = stats();
      printf("iv_d3d11_test: slot 0 retired, slot 1 in flight: live %zu, pending %zu\n", st.bytes, st.pending);
      CHECK(st.bytes == 16 * mib + 64 && st.pending == 20 * mib);
      CHECK(refs_of(t) == t_base && refs_of(t2) == t2_base + 1);
      CHECK(iv_gpu_retire(gpu, &l1) == IV_OK);
      CHECK(stats().pending == 0 && refs_of(t2) == t2_base);
    }
    CHECK(iv_gpu_destroy(gpu) == IV_OK);
    CHECK(settled_refs(dev) == dev_base && refs_of(ctx) == ctx_base && refs_of(t) == t_base &&
          refs_of(t2) == t2_base);
  }
  // the same leases in flight, then lost, the service destroyed with both in flight: every texture let go of, every
  // reference given back.
  gpu = fresh_gpu();
  if (gpu) {
    iv_gpu_lease l0, l1;
    iv_result busy_rc = IV_NO_SPACE;
    bool held = two_leases(t, t2, &l0, &l1);
    if (held) {
      busy_rc = iv_gpu_destroy(gpu);
      CHECK(busy_rc == IV_NO_SPACE);
    }
    // (destroyed over the leases after all: the service is gone, nothing more asked of it)
    if (busy_rc != IV_OK) {
      // (the target made before the fault is armed: none, the leases retired instead, so destroy still lets go)
      ID3D11Texture2D *t3 = target();
      CHECK(t3 != NULL);
      if (t3) {
        iv_d3d11_test_fault(F_REMOVED, (long)DXGI_ERROR_DEVICE_REMOVED);
        begin(2, 0, 0, IV_FULL_FRAME);
        inst(8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
        CHECK(submit(t3, NULL, &lease) == IV_DEVICE_LOST);
        iv_d3d11_test_fault(0, 0);
        t3->Release();
      } else if (held) {
        CHECK(iv_gpu_retire(gpu, &l0) == IV_OK);
        CHECK(iv_gpu_retire(gpu, &l1) == IV_OK);
      }
      CHECK(iv_gpu_destroy(gpu) == IV_OK);
    }
    gpu = NULL;
    ULONG d_now = settled_refs(dev), c_now = refs_of(ctx), t_now = refs_of(t), t2_now = refs_of(t2);
    printf("iv_d3d11_test: lost with leases in slots 0 and 1 destroyed: device %lu/%lu, context %lu/%lu, targets "
           "%lu/%lu and %lu/%lu references\n",
           (unsigned long)d_now, (unsigned long)dev_base, (unsigned long)c_now, (unsigned long)ctx_base,
           (unsigned long)t_now, (unsigned long)t_base, (unsigned long)t2_now, (unsigned long)t2_base);
    CHECK(d_now == dev_base && c_now == ctx_base && t_now == t_base && t2_now == t2_base);
  }
  gpu = kept;
  ULONG dev_now = settled_refs(dev), ctx_now = refs_of(ctx), t_now = refs_of(t), t2_now = refs_of(t2);
  printf("iv_d3d11_test: lost with a lease in flight destroyed: device %lu/%lu, context %lu/%lu, target %lu/%lu, "
         "backdrop %lu/%lu references\n",
         (unsigned long)dev_now, (unsigned long)dev_base, (unsigned long)ctx_now, (unsigned long)ctx_base,
         (unsigned long)t_now, (unsigned long)t_base, (unsigned long)t2_now, (unsigned long)t2_base);
  CHECK(dev_now == dev_base && ctx_now == ctx_base && t_now == t_base && t2_now == t2_base);
}

int main(void) {
  if (!make_device(&dev, &ctx)) return 1;
  fixtures();
  ULONG dev_before = refs_of(dev), ctx_before = refs_of(ctx);
  test_create();
  CHECK(refs_of(dev) == dev_before && refs_of(ctx) == ctx_before);
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V1;
  d.capabilities = IV_CAP_BACKDROP;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;
  CHECK(iv_gpu_create(&d, &gpu) == IV_OK && gpu);
  ID3D11Texture2D *t = target(), *t2 = target();
  CHECK(t != NULL && t2 != NULL);
  if (gpu && t && t2) {
    CHECK(iv_gpu_bind(gpu, 0, GEN) == IV_INVALID);
    CHECK(iv_gpu_bind(gpu, 1, GEN) == IV_OK);
    CHECK(iv_gpu_bind(gpu, 1, GEN) == IV_OK);
    CHECK(iv_gpu_bind(gpu, 1, GEN - 1) == IV_STALE);
    CHECK(iv_gpu_bind(gpu, 2, GEN) == IV_OK);
    iv_d3d11_test_stats st = stats();
    CHECK(st.baked_miss == 0);
    printf("iv_d3d11_test: shaders baked %ld, compiled %ld\n", st.baked_hits, st.runtime_compiles);
    test_draw(t);
    test_partial(t);
    test_glass(t);
    test_ground();
    test_host_state();
    test_surfaces(t, t2);
    test_refused(t, t2);
    test_budget(t, t2);
    test_grow(t);
    CHECK(iv_gpu_settling(gpu, 1) == 0 || iv_gpu_settling(gpu, 1) == 1);
    CHECK(iv_gpu_settling(gpu, 99) == 0);
    CHECK(iv_gpu_unbind(gpu, 2, GEN + 1) == IV_STALE);
    CHECK(iv_gpu_unbind(gpu, 2, GEN) == IV_OK);
  }
  if (gpu) CHECK(iv_gpu_destroy(gpu) == IV_OK);
  gpu = NULL;
  if (t && t2) test_device_lost(t, t2);
  if (t) t->Release();
  if (t2) t2->Release();
  ctx->ClearState();
  ctx->Flush();
  ULONG dev_after = refs_of(dev), ctx_after = refs_of(ctx);
  printf("iv_d3d11_test: device references %lu before, %lu after; context %lu, %lu\n", (unsigned long)dev_before,
         (unsigned long)dev_after, (unsigned long)ctx_before, (unsigned long)ctx_after);
  CHECK(dev_after == dev_before && ctx_after == ctx_before);
  ctx->Release();
  dev->Release();
  if (failed) {
    fprintf(stderr, "iv_d3d11_test: %d of %d checks failed\n", failed, checks);
    return 1;
  }
  printf("iv_d3d11_test: ok (%d checks)\n", checks);
  return 0;
}
