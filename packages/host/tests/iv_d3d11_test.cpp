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
struct iv_d3d11_test_ops_stats {
  long custom_compiles;
  uint32_t n_programs, n_layers;
  uint64_t ops_applied, fail_total, redraw_gen;
};
extern "C" void iv_d3d11_test_ops_stats_of(iv_gpu *g, iv_d3d11_test_ops_stats *out);
extern "C" void iv_d3d11_test_fill_programs(iv_gpu *g, uint32_t count);
extern "C" void iv_d3d11_test_fill_layers(iv_gpu *g, uint32_t count);
extern "C" int iv_d3d11_test_layer_desc(iv_gpu *g, uint32_t id, uint32_t *w, uint32_t *h, uint32_t *mip_levels,
                                        uint32_t *fmt, size_t *bytes);
extern "C" int iv_d3d11_test_mesh_ready(iv_gpu *g);
extern "C" void iv_d3d11_test_poison_next_mesh_dst(void);
extern "C" uintptr_t iv_d3d11_test_layer_ident(iv_gpu *g, uint32_t id);
extern "C" void iv_d3d11_test_mesh_buf_info(iv_gpu *g, uintptr_t *vb_id, size_t *vb_cap, uintptr_t *ib_id,
                                            size_t *ib_cap);
extern "C" size_t iv_d3d11_test_layer_read_rgba(iv_gpu *g, uint32_t layer, uint8_t *dst, size_t cap);
extern "C" int iv_d3d11_test_check_context_clean(iv_gpu *g);
extern "C" int iv_d3d11_test_check_context_unbound(iv_gpu *g);
extern "C" int iv_d3d11_test_surface_ad_info(iv_gpu *g, uint32_t surface, uint64_t *serial_out,
                                             uint32_t *active_slots_out);
extern "C" int iv_d3d11_test_check_invariants(iv_gpu *g);
// (iv_d3d11.cpp's IV_D3D11_FAULT_*: the call at `at` answers `hr` instead of being made, or once it has been made
// `skip` times; 0 disarms)
enum {
  F_REMOVED = 1,
  F_RES_TEXTURE,
  F_RES_VIEW,
  F_PASS_TEXTURE,
  F_VBUF,
  F_MAP,
  F_RTV,
  F_BACKDROP,
  F_PASS_LOST,
  F_CORE,
  F_LAYER_TEX,
  F_LAYER_RTV,
  F_LAYER_SRV,
  F_CUSTOM_CB,
  F_DUMMY_TEX,
  F_CUSTOM_COMPILE,
  F_LAYER_VBUF,
  F_LAYER_MAP,
  F_MESH_PIPE,
  F_MESH_BUF,
  F_MESH_MAP
};
extern "C" void iv_d3d11_test_fault(int at, long hr);
extern "C" void iv_d3d11_test_fault_after(int at, long hr, int skip);
extern "C" int iv_d3d11_test_fault_hits(void);
extern "C" int iv_d3d11_test_fault_calls(int at);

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
#define CHECK_RET(x)                                                     \
  do {                                                                   \
    checks++;                                                            \
    if (!(x)) {                                                          \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);       \
      failed++;                                                          \
      return;                                                            \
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
  const uint32_t refused[] = {IV_CAP_LAYER, IV_CAP_MESH, IV_CAP_LAYER | IV_CAP_MESH,
                              IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D, IV_CAP_SHADER | IV_CAP_IMPORT, 0x100};
  for (uint32_t caps : refused) {
    bad = d;
    bad.abi_version = IV_WIRE_V2;
    bad.capabilities = caps;
    CHECK(iv_gpu_create(&bad, &g) == IV_UNSUPPORTED);
  }
  const uint32_t v1_refused[] = {IV_CAP_SHADER, IV_CAP_LAYER, IV_CAP_MESH, IV_CAP_SHADER | IV_CAP_LAYER,
                                 IV_CAP_SHADER | IV_CAP_MESH};
  for (uint32_t caps : v1_refused) {
    bad = d;
    bad.abi_version = IV_WIRE_V1;
    bad.capabilities = caps;
    CHECK(iv_gpu_create(&bad, &g) == IV_UNSUPPORTED);
  }
  const uint32_t v2_accepted[] = {IV_CAP_SHADER, IV_CAP_SHADER | IV_CAP_LAYER, IV_CAP_SHADER | IV_CAP_MESH,
                                  IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER,
                                  IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH};
  for (uint32_t caps : v2_accepted) {
    iv_gpu_device okd = d;
    okd.abi_version = IV_WIRE_V2;
    okd.capabilities = caps;
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&okd, &vg) == IV_OK && vg != NULL);
    if (vg) {
      uint8_t rep[IV_REPORT_MAX];
      CHECK(iv_gpu_gpu3d_caps(vg) == 0);
      CHECK(iv_gpu_take_report(vg, rep, sizeof rep) == 0);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }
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

static uint32_t rd32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64_le(const uint8_t *p) { return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32); }

static iv_result submit_v2_ops(iv_gpu *vg, ID3D11Texture2D *t, uint32_t caps, uint64_t *ser, uint64_t first_seq,
                               const iv_op *ops, uint32_t n_ops, iv_gpu_lease *lease) {
  iv_frame f = {};
  f.struct_size = sizeof f;
  f.abi_version = IV_WIRE_V2;
  f.capabilities = caps;
  f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES;
  f.epoch = EPOCH;
  f.generation = GEN;
  f.serial = ++(*ser);
  f.base_serial = 0;
  f.surface = 1;
  f.slot = 0;
  f.atlas_generation = 1;
  f.width = W;
  f.height = H;
  f.scale = 1.0f;
  f.logical_width = (float)W;
  f.logical_height = (float)H;
  f.clear[3] = 1.0f;
  f.ops_first_seq = first_seq;
  f.op_count = n_ops;
  f.ops = ops;
  size_t size = 0;
  iv_result wire = iv_wire_encode(&f, NULL, 0, packet, sizeof packet, &size);
  CHECK(wire == IV_OK);
  if (wire != IV_OK) return wire;
  iv_gpu_pass pass = {};
  pass.struct_size = sizeof pass;
  pass.backend = IV_GPU_D3D11;
  pass.surface = 1;
  pass.slot = 0;
  pass.native.d3d11.context = ctx;
  pass.native.d3d11.target = t;
  return iv_gpu_encode(vg, &pass, packet, size, lease);
}

static iv_op make_prog_op(uint32_t id, uint32_t lang, const char *src, uint32_t len) {
  iv_op op = {};
  op.kind = IV_OP_PROGRAM;
  op.u.program.id = id;
  op.u.program.lang = lang;
  op.u.program.source = src;
  op.u.program.length = len;
  return op;
}

static void test_v2_programs_and_reports(ID3D11Texture2D *t) {
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V2;
  d.capabilities = caps;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;
  iv_gpu *vg = NULL;
  CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
  if (!vg) return;
  CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);

  const char *ok_hlsl = "float4 invar_frag(float2 uv) { return float4(1.0, 0.0, 0.0, 1.0); }";
  const char *ok_hlsl2 = "float4 invar_frag(float2 uv) { return float4(0.0, 1.0, 0.0, 1.0); }";
  const char *bad_hlsl = "float4 invar_frag(float2 uv) { return undefined_sym; }";
  const char *msl_src = "fragment float4 f() { return float4(1); }";
  const char bad_utf8[] = "float4 invar_frag(float2 uv) { /* \xA9 */ return float4(1,0,0,1); }";
  uint64_t ser = 0;
  iv_gpu_lease lease = {};
  uint8_t rep[IV_REPORT_MAX];
  iv_d3d11_test_ops_stats ost = {};

  // 1. Valid HLSL compiles once; header fields verified; capacity < 56 consumes nothing; empty take returns 0.
  iv_op op1 = make_prog_op(10, IV_SHADER_LANG_HLSL, ok_hlsl, (uint32_t)strlen(ok_hlsl));
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 1, &op1, 1, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.custom_compiles == 1 && ost.n_programs == 1 && ost.ops_applied == 1);
  CHECK(iv_gpu_take_report(vg, NULL, sizeof rep) == 0);
  CHECK(iv_gpu_take_report(vg, rep, 0) == 0);
  CHECK(iv_gpu_take_report(vg, rep, IV_REPORT_HEADER_BYTES - 1) == 0);
  size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES);
  uint64_t inst_id = rd64_le(rep + 24);
  CHECK(rd32_le(rep + 0) == IV_REPORT_V3 && rd32_le(rep + 4) == 0 && rd32_le(rep + 8) == 0 &&
        rd32_le(rep + 12) == 0 && rd64_le(rep + 16) == EPOCH && inst_id != 0 &&
        rd64_le(rep + 32) == 1 && rd64_le(rep + 40) == 0 && rd64_le(rep + 48) == 0);
  CHECK(iv_gpu_take_report(vg, rep, sizeof rep) == 0);

  // 2. Same id + identical source + new seq does not recompile.
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 2, &op1, 1, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.custom_compiles == 1 && ost.ops_applied == 2);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) == 2 && rd32_le(rep + 4) == 0);

  // 3. Re-sent already-applied op sets report_dirty and produces a report with ops_applied unchanged.
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 2, &op1, 1, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) == 2 && rd32_le(rep + 4) == 0);
  CHECK(iv_gpu_take_report(vg, rep, sizeof rep) == 0);

  // 4. Syntax error fails COMPILE, drops old program 10, consumes 1 compile slot.
  iv_op op_bad = make_prog_op(10, IV_SHADER_LANG_HLSL, bad_hlsl, (uint32_t)strlen(bad_hlsl));
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 3, &op_bad, 1, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.custom_compiles == 2 && ost.n_programs == 0 && ost.ops_applied == 3);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES);
  CHECK(rd32_le(rep + 4) == 1 && rd32_le(rep + 8) == 0 && rd64_le(rep + 32) == 3 && rd64_le(rep + 48) == 1);
  CHECK(rd32_le(rep + 56) == IV_OP_FAIL_COMPILE && rd32_le(rep + 60) == 3 &&
        rd32_le(rep + 64) == 0 && rd32_le(rep + 68) == 10);

  // 5. Non-HLSL (4 MSL) + 4 valid HLSL in one packet: MSL fails COMPILE without consuming quota, all 8 apply.
  iv_op batch8[8];
  for (int i = 0; i < 4; ++i)
    batch8[i] = make_prog_op((uint32_t)(20 + i), IV_SHADER_LANG_MSL, msl_src, (uint32_t)strlen(msl_src));
  for (int i = 0; i < 4; ++i)
    batch8[4 + i] = make_prog_op((uint32_t)(30 + i), IV_SHADER_LANG_HLSL, ok_hlsl, (uint32_t)strlen(ok_hlsl));
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 4, batch8, 8, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.custom_compiles == 6 && ost.n_programs == 4 && ost.ops_applied == 11);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + 4 * IV_REPORT_RECORD_BYTES);
  CHECK(rd32_le(rep + 4) == 4 && rd32_le(rep + 8) == 0 && rd64_le(rep + 32) == 11 && rd64_le(rep + 48) == 5);
  for (int i = 0; i < 4; ++i) {
    const uint8_t *rec = rep + IV_REPORT_HEADER_BYTES + (size_t)i * IV_REPORT_RECORD_BYTES;
    CHECK(rd32_le(rec + 0) == IV_OP_FAIL_COMPILE && rd32_le(rec + 4) == (uint32_t)(4 + i) &&
          rd32_le(rec + 8) == 0 && rd32_le(rec + 12) == (uint32_t)(20 + i));
  }

  // 6. Invalid UTF-8 fails COMPILE without consuming quota (1 invalid UTF-8 + 4 valid HLSL -> all 5 apply).
  iv_op batch5u[5];
  batch5u[0] = make_prog_op(39, IV_SHADER_LANG_HLSL, bad_utf8, (uint32_t)(sizeof(bad_utf8) - 1));
  for (int i = 0; i < 4; ++i)
    batch5u[1 + i] = make_prog_op((uint32_t)(40 + i), IV_SHADER_LANG_HLSL, ok_hlsl2, (uint32_t)strlen(ok_hlsl2));
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 12, batch5u, 5, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.custom_compiles == 10 && ost.ops_applied == 16);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
        rd32_le(rep + 56) == IV_OP_FAIL_COMPILE && rd32_le(rep + 60) == 12 && rd32_le(rep + 68) == 39);

  // 7. Compile quota: 5 new HLSL programs in one packet -> 4 apply and redraw_gen bumps; resend applies the 5th.
  iv_op batch5[5];
  for (int i = 0; i < 5; ++i)
    batch5[i] = make_prog_op((uint32_t)(50 + i), IV_SHADER_LANG_HLSL, ok_hlsl, (uint32_t)strlen(ok_hlsl));
  uint64_t rg_before = ost.redraw_gen;
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 17, batch5, 5, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.custom_compiles == 14 && ost.ops_applied == 20 && ost.redraw_gen == rg_before + 1);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) == 20);
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 17, batch5, 5, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.custom_compiles == 15 && ost.ops_applied == 21 && ost.redraw_gen == rg_before + 1);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) == 21);

  // 8. PROGRAM_DROP followed by SHADER_RUN -> IV_OP_FAIL_PROGRAM_MISSING.
  iv_op drop_and_run[2] = {};
  drop_and_run[0].kind = IV_OP_PROGRAM_DROP;
  drop_and_run[0].u.program_drop.id = 50;
  drop_and_run[1].kind = IV_OP_SHADER_RUN;
  drop_and_run[1].u.shader_run.program = 50;
  drop_and_run[1].u.shader_run.layer = 77;
  drop_and_run[1].u.shader_run.width = 16;
  drop_and_run[1].u.shader_run.height = 16;
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 22, drop_and_run, 2, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == 23);
  CHECK(rd32_le(rep + 56) == IV_OP_FAIL_PROGRAM_MISSING && rd32_le(rep + 60) == 23 &&
        rd32_le(rep + 64) == 77 && rd32_le(rep + 68) == 50);

  // 9. Table full -> IV_OP_FAIL_PROGRAM_LIMIT (no compile quota used).
  iv_d3d11_test_fill_programs(vg, IV_MAX_PROGRAMS);
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.n_programs == IV_MAX_PROGRAMS);
  long compiles_before = ost.custom_compiles;
  iv_op op_full = make_prog_op(999, IV_SHADER_LANG_HLSL, ok_hlsl, (uint32_t)strlen(ok_hlsl));
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 24, &op_full, 1, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.custom_compiles == compiles_before && ost.ops_applied == 24);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES &&
        rd32_le(rep + 56) == IV_OP_FAIL_PROGRAM_LIMIT && rd32_le(rep + 60) == 24 && rd32_le(rep + 68) == 999);

  // 10. Report capacity truncation sets OVERFLOW, clears backlog, and advances last_reported_ops.
  iv_op three_msl[3];
  for (int i = 0; i < 3; ++i)
    three_msl[i] = make_prog_op((uint32_t)(700 + i), IV_SHADER_LANG_MSL, msl_src, (uint32_t)strlen(msl_src));
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, 25, three_msl, 3, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  rlen = iv_gpu_take_report(vg, rep, IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES);
  CHECK(rd32_le(rep + 4) == 1 && (rd32_le(rep + 8) & IV_REPORT_FLAG_OVERFLOW) != 0 &&
        rd64_le(rep + 32) == 27 && rd64_le(rep + 48) == 11);
  CHECK(iv_gpu_take_report(vg, rep, sizeof rep) == 0);

  // 11. Backlog overflow (> IV_REPORT_MAX_RECORDS failures before take_report) sets OVERFLOW and keeps exact
  // fail_total.
  const uint32_t over_n = IV_REPORT_MAX_RECORDS + 3;
  uint64_t next_seq = 28;
  for (uint32_t sent = 0; sent < over_n;) {
    uint32_t chunk = over_n - sent;
    if (chunk > 200) chunk = 200;
    iv_op chunk_ops[200];
    for (uint32_t i = 0; i < chunk; ++i)
      chunk_ops[i] = make_prog_op(800 + sent + i, IV_SHADER_LANG_MSL, msl_src, (uint32_t)strlen(msl_src));
    CHECK_RET(submit_v2_ops(vg, t, caps, &ser, next_seq, chunk_ops, chunk, &lease) == IV_OK);
    CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
    next_seq += chunk;
    sent += chunk;
  }
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_MAX_RECORDS * IV_REPORT_RECORD_BYTES);
  CHECK(rd32_le(rep + 4) == IV_REPORT_MAX_RECORDS && (rd32_le(rep + 8) & IV_REPORT_FLAG_OVERFLOW) != 0 &&
        rd64_le(rep + 32) == 28 + over_n - 1 && rd64_le(rep + 48) == 11 + over_n);
  CHECK(iv_gpu_take_report(vg, rep, sizeof rep) == 0);

  // 12. Sequence gap does not execute ops, sets report_dirty, bumps redraw_gen.
  iv_d3d11_test_ops_stats_of(vg, &ost);
  rg_before = ost.redraw_gen;
  uint64_t applied_before = ost.ops_applied;
  iv_op gap_op = make_prog_op(901, IV_SHADER_LANG_MSL, msl_src, (uint32_t)strlen(msl_src));
  CHECK_RET(submit_v2_ops(vg, t, caps, &ser, applied_before + 2, &gap_op, 1, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.ops_applied == applied_before && ost.redraw_gen == rg_before + 1);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) == applied_before && rd32_le(rep + 4) == 0);

  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  CHECK(iv_gpu_destroy(vg) == IV_OK);
}

static iv_result submit_v2_frame(iv_gpu *vg, ID3D11DeviceContext *c, ID3D11Texture2D *t, uint32_t surface,
                                 uint32_t slot, uint32_t caps, uint64_t *ser, uint64_t base_ser, uint32_t flags,
                                 const float *insts, uint32_t n_insts, const iv_rect *dmg, uint32_t n_dmg,
                                 uint64_t first_seq, const iv_op *ops, uint32_t n_ops, iv_gpu_lease *lease,
                                 float clear_a = 1.0f) {
  iv_frame f = {};
  f.struct_size = sizeof f;
  f.abi_version = IV_WIRE_V2;
  f.capabilities = caps;
  f.flags = flags;
  f.epoch = EPOCH;
  f.generation = GEN;
  f.serial = ++(*ser);
  f.base_serial = base_ser;
  f.surface = surface;
  f.slot = slot;
  f.atlas_generation = 1;
  f.width = W;
  f.height = H;
  f.scale = 1.0f;
  f.logical_width = (float)W;
  f.logical_height = (float)H;
  f.clear[3] = clear_a;
  f.instance_count = n_insts;
  f.damage_count = n_dmg;
  for (uint32_t i = 0; i < n_dmg && i < IV_MAX_DAMAGE; ++i) f.damage[i] = dmg[i];
  f.ops_first_seq = first_seq;
  f.op_count = n_ops;
  f.ops = ops;
  size_t size = 0;
  iv_result wire = iv_wire_encode(&f, insts, (size_t)n_insts * INST, packet, sizeof packet, &size);
  CHECK(wire == IV_OK);
  if (wire != IV_OK) return wire;
  iv_gpu_pass pass = {};
  pass.struct_size = sizeof pass;
  pass.backend = IV_GPU_D3D11;
  pass.surface = surface;
  pass.slot = slot;
  pass.native.d3d11.context = c;
  pass.native.d3d11.target = t;
  return iv_gpu_encode(vg, &pass, packet, size, lease);
}

static void fill_rect_inst(float *p, float x, float y, float w, float h, float r, float g, float b, float a);

static void fill_layer_quad(float *p, float x, float y, float w, float h, uint32_t layer_id) {
  memset(p, 0, INST * sizeof(float));
  p[0] = x;
  p[1] = y;
  p[2] = w;
  p[3] = h;
  p[5] = 4.0f;
  p[8] = p[9] = p[10] = p[11] = 1.0f;
  p[14] = p[15] = 1.0f;
  p[16] = p[17] = -1e9f;
  p[18] = p[19] = 1e9f;
  p[20] = (float)(IV_LAYER_TEX_BASE + layer_id);
}

static uint8_t *pixels_from(ID3D11Device *d, ID3D11DeviceContext *c, ID3D11Texture2D *t) {
  D3D11_TEXTURE2D_DESC td;
  t->GetDesc(&td);
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *st = NULL;
  HRESULT made = d->CreateTexture2D(&td, NULL, &st);
  CHECK(SUCCEEDED(made) && st);
  if (FAILED(made) || !st) return NULL;
  c->CopyResource(st, t);
  uint8_t *out = (uint8_t *)malloc((size_t)W * H * 4);
  D3D11_MAPPED_SUBRESOURCE m;
  if (out && SUCCEEDED(c->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
    for (int y = 0; y < H; y++) memcpy(out + (size_t)y * W * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, W * 4);
    c->Unmap(st, 0);
  } else {
    free(out);
    out = NULL;
  }
  st->Release();
  CHECK(out != NULL);
  return out;
}

static uint32_t layer_tex_id(uint32_t layer_id) { return IV_LAYER_TEX_BASE + layer_id; }

static iv_op make_shader_run(uint32_t prog, uint32_t layer, uint32_t w, uint32_t h, uint32_t flags,
                             uint32_t in0, uint32_t in1, float r, float g, float b, float a) {
  iv_op op = {};
  op.kind = IV_OP_SHADER_RUN;
  op.u.shader_run.program = prog;
  op.u.shader_run.layer = layer;
  op.u.shader_run.width = w;
  op.u.shader_run.height = h;
  op.u.shader_run.flags = flags;
  op.u.shader_run.inputs[0] = in0;
  op.u.shader_run.inputs[1] = in1;
  op.u.shader_run.uniform_count = 4;
  op.u.shader_run.uniforms[0] = r;
  op.u.shader_run.uniforms[1] = g;
  op.u.shader_run.uniforms[2] = b;
  op.u.shader_run.uniforms[3] = a;
  CHECK(iv_wire_op_check(&op) == IV_OK);
  return op;
}

// Group 3: SHADER_RUN (solid uniform, A->B chain, missing input soft fail, F16, mipmaps + LOD>0, resize,
// PROGRAM_DROP preserves layer, LAYER_DROP + rebuild, LAYER_LIMIT, LAYER_BUDGET, fault injection, mid-op lost).
static void test_v2_shader_run(ID3D11Texture2D *t) {
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V2;
  d.capabilities = caps;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;
  iv_gpu *vg = NULL;
  CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
  if (!vg) return;
  CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);

  const char *hlsl_solid = "float4 invar_frag(float2 uv) { return invar_u(0); }";
  const char *hlsl_swap =
      "float4 invar_frag(float2 uv) { float4 c = invar_tex0(uv); return float4(c.b, c.g, c.r, c.a); }";
  const char *hlsl_miss =
      "float4 invar_frag(float2 uv) { float4 c = invar_tex0(uv); return c.a == 0.0 ? float4(0.0, 1.0, 0.0, 1.0) : c; }";
  const char *hlsl_split =
      "float4 invar_frag(float2 uv) { return uv.x < 0.5 ? float4(1.0, 0.0, 0.0, 1.0) : float4(0.0, 0.0, 1.0, 1.0); }";
  const char *hlsl_lod = "float4 invar_frag(float2 uv) { return invar_tex0_lod(float2(0.25, 0.5), 4.0); }";

  uint64_t ser = 0, seq = 1;
  iv_gpu_lease lease = {};
  uint8_t rep[IV_REPORT_MAX];
  float quads[2 * INST];

  // 1. Solid orange via uniform -> layer 1 (32x32) -> draw in scene -> read back.
  iv_op ops1[2] = {
      make_prog_op(1, IV_SHADER_LANG_HLSL, hlsl_solid, (uint32_t)strlen(hlsl_solid)),
      make_shader_run(1, 1, 32, 32, 0, 0, 0, 0.8f, 0.4f, 0.2f, 1.0f),
  };
  fill_layer_quad(quads, 10, 10, 32, 32, 1);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, quads, 1, NULL, 0, seq,
                        ops1, 2, &lease) == IV_OK);
  seq += 2;
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) == 2 && rd32_le(rep + 4) == 0);
  uint8_t *px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 26, 26);  // BGRA: B~51, G~102, R~204, A=255
    CHECK(c[0] >= 46 && c[0] <= 56 && c[1] >= 97 && c[1] <= 107 && c[2] >= 199 && c[2] <= 209 && c[3] == 255);
    free(px);
  }

  // 2. A -> B chain: layer 2 swaps R and B of layer 1.
  iv_op ops2[2] = {
      make_prog_op(2, IV_SHADER_LANG_HLSL, hlsl_swap, (uint32_t)strlen(hlsl_swap)),
      make_shader_run(2, 2, 32, 32, 0, layer_tex_id(1), 0, 0, 0, 0, 0),
  };
  fill_layer_quad(quads, 10, 10, 32, 32, 2);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, quads, 1, NULL, 0, seq, ops2, 2, &lease) ==
            IV_OK);
  seq += 2;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) == 4 && rd32_le(rep + 4) == 0);
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 26, 26);  // swapped: B~204, G~102, R~51, A=255
    CHECK(c[0] >= 199 && c[0] <= 209 && c[1] >= 97 && c[1] <= 107 && c[2] >= 46 && c[2] <= 56 && c[3] == 255);
    free(px);
  }

  // 3. Missing input layer -> 1x1 transparent dummy + soft failure IV_OP_FAIL_LAYER_INPUT_MISSING (target kept).
  iv_op ops3[2] = {
      make_prog_op(3, IV_SHADER_LANG_HLSL, hlsl_miss, (uint32_t)strlen(hlsl_miss)),
      make_shader_run(3, 3, 16, 16, 0, layer_tex_id(999), 0, 0, 0, 0, 0),
  };
  fill_layer_quad(quads, 10, 10, 16, 16, 3);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, quads, 1, NULL, 0, seq, ops3, 2, &lease) ==
            IV_OK);
  seq += 2;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == 6 && rd32_le(rep + 4) == 1 &&
        rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INPUT_MISSING && rd32_le(rep + 60) == 6 && rd32_le(rep + 64) == 3);
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 18, 18);  // green because dummy alpha == 0
    CHECK(c[0] == 0 && c[1] == 255 && c[2] == 0 && c[3] == 255);
    free(px);
  }

  // 4. Float16 target.
  iv_op op_f16 = make_shader_run(1, 4, 16, 16, IV_SHADER_FLAG_FLOAT16, 0, 0, 0.25f, 0.5f, 0.75f, 1.0f);
  fill_layer_quad(quads, 10, 10, 16, 16, 4);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, quads, 1, NULL, 0, seq, &op_f16, 1,
                            &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  uint32_t lw = 0, lh = 0, lmips = 0, lfmt = 0;
  size_t lbytes = 0;
  CHECK(iv_d3d11_test_layer_desc(vg, 4, &lw, &lh, &lmips, &lfmt, &lbytes) == 1);
  CHECK(lw == 16 && lh == 16 && lmips == 1 && lfmt == (uint32_t)DXGI_FORMAT_R16G16B16A16_FLOAT &&
        lbytes == (size_t)16 * 16 * 8);
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 18, 18);  // B~191, G~128, R~64
    CHECK(c[0] >= 186 && c[0] <= 196 && c[1] >= 123 && c[1] <= 133 && c[2] >= 59 && c[2] <= 69 && c[3] == 255);
    free(px);
  }

  // 5. Mipmaps: non-uniform split red/blue 16x16 with MIPS -> LOD 4 averages to purple (~128, 0, ~128).
  // Also 1x1 with MIPS normalized to 1 mip level (4 bytes).
  iv_op ops5[5] = {
      make_prog_op(4, IV_SHADER_LANG_HLSL, hlsl_split, (uint32_t)strlen(hlsl_split)),
      make_prog_op(5, IV_SHADER_LANG_HLSL, hlsl_lod, (uint32_t)strlen(hlsl_lod)),
      make_shader_run(4, 5, 16, 16, IV_SHADER_FLAG_MIPMAPS, 0, 0, 0, 0, 0, 0),
      make_shader_run(5, 6, 16, 16, 0, layer_tex_id(5), 0, 0, 0, 0, 0),
      make_shader_run(1, 7, 1, 1, IV_SHADER_FLAG_MIPMAPS, 0, 0, 1.0f, 1.0f, 1.0f, 1.0f),
  };
  fill_layer_quad(quads, 10, 10, 16, 16, 6);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, quads, 1, NULL, 0, seq, ops5, 5, &lease) ==
            IV_OK);
  seq += 5;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_layer_desc(vg, 5, &lw, &lh, &lmips, &lfmt, &lbytes) == 1);
  CHECK(lw == 16 && lh == 16 && lmips == 5 && lbytes == (size_t)(256 + 64 + 16 + 4 + 1) * 4);
  CHECK(iv_d3d11_test_layer_desc(vg, 7, &lw, &lh, &lmips, &lfmt, &lbytes) == 1);
  CHECK(lw == 1 && lh == 1 && lmips == 1 && lbytes == 4);
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 18, 18);  // averaged red+blue: B~128, G=0, R~128, A=255
    CHECK(c[0] >= 120 && c[0] <= 136 && c[1] <= 4 && c[2] >= 120 && c[2] <= 136 && c[3] == 255);
    free(px);
  }
  (void)iv_gpu_take_report(vg, rep, sizeof rep);

  // 6. Resize layer 1 (32x32 -> 64x32), PROGRAM_DROP keeps existing layer, LAYER_DROP removes & allows rebuild.
  iv_op op_resize = make_shader_run(1, 1, 64, 32, 0, 0, 0, 0.0f, 0.0f, 1.0f, 1.0f);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_resize, 1,
                            &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_layer_desc(vg, 1, &lw, &lh, &lmips, &lfmt, &lbytes) == 1 && lw == 64 && lh == 32 &&
        lbytes == 64 * 32 * 4);
  iv_op op_miss_keep = make_shader_run(777, 1, 64, 32, 0, 0, 0, 1, 0, 0, 1);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_miss_keep, 1,
                        &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_layer_desc(vg, 1, &lw, &lh, NULL, NULL, NULL) == 1 && lw == 64 && lh == 32);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 56) == IV_OP_FAIL_PROGRAM_MISSING);

  iv_op op_ldrop = {};
  op_ldrop.kind = IV_OP_LAYER_DROP;
  op_ldrop.u.layer_drop.layer = 1;
  fill_layer_quad(quads, 10, 10, 32, 32, 1);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, quads, 1, NULL, 0, seq, &op_ldrop, 1,
                            &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_layer_desc(vg, 1, NULL, NULL, NULL, NULL, NULL) == 0);
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 26, 26);  // dropped layer skipped -> black ground
    CHECK(c[0] == 0 && c[1] == 0 && c[2] == 0 && c[3] == 255);
    free(px);
  }
  (void)iv_gpu_take_report(vg, rep, sizeof rep);

  // Rebuild dropped layer 1 with a new size (24x24) and color (blue).
  iv_op op_lrebuild = make_shader_run(1, 1, 24, 24, 0, 0, 0, 0.1f, 0.2f, 0.9f, 1.0f);
  fill_layer_quad(quads, 10, 10, 24, 24, 1);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, quads, 1, NULL, 0, seq, &op_lrebuild, 1,
                        &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_layer_desc(vg, 1, &lw, &lh, NULL, NULL, NULL) == 1 && lw == 24 && lh == 24);
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 22, 22);
    CHECK(c[0] >= 220 && c[1] >= 42 && c[1] <= 60 && c[2] >= 18 && c[2] <= 34 && c[3] == 255);
    free(px);
  }
  (void)iv_gpu_take_report(vg, rep, sizeof rep);

  // 7. Fault injection on layer creation (F_LAYER_TEX, F_LAYER_RTV, F_LAYER_SRV) -> LAYER_INTERNAL & ops_applied
  // advances.
  int faults[3] = {F_LAYER_TEX, F_LAYER_RTV, F_LAYER_SRV};
  for (int fi = 0; fi < 3; ++fi) {
    iv_d3d11_test_fault(faults[fi], E_OUTOFMEMORY);
    iv_op op_f = make_shader_run(1, (uint32_t)(20 + fi), 16, 16, 0, 0, 0, 1, 0, 0, 1);
    CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_f, 1,
                              &lease) == IV_OK);
    iv_d3d11_test_fault(0, S_OK);
    CHECK(iv_d3d11_test_fault_hits() == 1);
    CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
    rlen = iv_gpu_take_report(vg, rep, sizeof rep);
    CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == seq &&
          rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INTERNAL && rd32_le(rep + 64) == (uint32_t)(20 + fi));
    seq += 1;
  }

  // 8. Budget exceeded -> LAYER_BUDGET.
  iv_d3d11_test_stats st_now = {};
  iv_d3d11_test_stats_of(vg, &st_now);
  iv_d3d11_test_set_live_bytes(vg, st_now.bytes + 64);
  iv_op op_big = make_shader_run(1, 30, 32, 32, 0, 0, 0, 1, 0, 0, 1);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_big, 1,
                            &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == seq &&
        rd32_le(rep + 56) == IV_OP_FAIL_LAYER_BUDGET && rd32_le(rep + 64) == 30);
  seq += 1;
  iv_d3d11_test_set_live_bytes(vg, IV_GPU_LIVE_BYTES);

  // 9. Table full -> LAYER_LIMIT.
  iv_d3d11_test_fill_layers(vg, IV_MAX_LAYERS);
  iv_d3d11_test_ops_stats ost = {};
  iv_d3d11_test_ops_stats_of(vg, &ost);
  CHECK(ost.n_layers == IV_MAX_LAYERS);
  iv_op op_lfull = make_shader_run(1, 900, 16, 16, 0, 0, 0, 1, 0, 0, 1);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_lfull, 1,
                            &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == seq &&
        rd32_le(rep + 56) == IV_OP_FAIL_LAYER_LIMIT && rd32_le(rep + 64) == 900);

  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  CHECK(iv_gpu_destroy(vg) == IV_OK);

  // 10. Mid-op device lost (Group 7b): op 1 succeeds, op 2 hits DXGI_ERROR_DEVICE_REMOVED -> ops_applied stops at 1.
  iv_gpu *glost = NULL;
  CHECK(iv_gpu_create(&d, &glost) == IV_OK && glost != NULL);
  if (glost) {
    CHECK(iv_gpu_bind(glost, 1, GEN) == IV_OK);
    uint64_t lser = 0;
    iv_op lost_ops[3] = {
        make_prog_op(1, IV_SHADER_LANG_HLSL, hlsl_solid, (uint32_t)strlen(hlsl_solid)),
        make_shader_run(1, 1, 16, 16, 0, 0, 0, 1, 0, 0, 1),
        make_shader_run(1, 2, 16, 16, 0, 0, 0, 0, 1, 0, 1),
    };
    // Skip first layer_make (layer 1 succeeds), fail second (layer 2) with DEVICE_REMOVED.
    iv_d3d11_test_fault_after(F_LAYER_TEX, DXGI_ERROR_DEVICE_REMOVED, 1);
    CHECK_RET(submit_v2_frame(glost, ctx, t, 1, 0, caps, &lser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0,
                              1, lost_ops, 3, &lease) == IV_DEVICE_LOST);
    iv_d3d11_test_fault(0, S_OK);
    CHECK(iv_d3d11_test_fault_hits() == 1);
    iv_d3d11_test_ops_stats_of(glost, &ost);
    CHECK(ost.ops_applied == 2);  // prog(1) + layer 1(2) applied; layer 2(3) did not advance ops_applied
    CHECK_RET(submit_v2_frame(glost, ctx, t, 1, 0, caps, &lser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 3, &lost_ops[2], 1,
                          &lease) == IV_DEVICE_LOST);
    CHECK(iv_gpu_destroy(glost) == IV_OK);
  }

  // 11. One-shot fault points on fresh services: F_CUSTOM_CB, F_DUMMY_TEX, F_CUSTOM_COMPILE.
  {
    int one_shots[3] = {F_CUSTOM_CB, F_DUMMY_TEX, F_CUSTOM_COMPILE};
    for (int fi = 0; fi < 3; ++fi) {
      iv_gpu *gf = NULL;
      CHECK(iv_gpu_create(&d, &gf) == IV_OK && gf != NULL);
      if (!gf) continue;
      CHECK(iv_gpu_bind(gf, 1, GEN) == IV_OK);
      uint64_t fser = 0;
      iv_op fops[2] = {
          make_prog_op(1, IV_SHADER_LANG_HLSL, hlsl_solid, (uint32_t)strlen(hlsl_solid)),
          make_shader_run(1, 1, 16, 16, 0, 0, 0, 1, 0, 0, 1),
      };
      uint32_t n_fops = one_shots[fi] == F_CUSTOM_COMPILE ? 1u : 2u;
      iv_d3d11_test_fault(one_shots[fi], E_OUTOFMEMORY);
      CHECK_RET(submit_v2_frame(gf, ctx, t, 1, 0, caps, &fser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0,
                                1, fops, n_fops, &lease) == IV_OK);
      iv_d3d11_test_fault(0, S_OK);
      CHECK(iv_d3d11_test_fault_hits() == 1);
      CHECK(iv_gpu_retire(gf, &lease) == IV_OK);
      rlen = iv_gpu_take_report(gf, rep, sizeof rep);
      uint32_t want_reason =
          one_shots[fi] == F_CUSTOM_COMPILE ? IV_OP_FAIL_COMPILE : IV_OP_FAIL_LAYER_INTERNAL;
      uint32_t want_layer = one_shots[fi] == F_CUSTOM_COMPILE ? 0u : 1u;
      uint32_t want_aux = one_shots[fi] == F_CUSTOM_COMPILE ? 1u : 0u;
      CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == (uint64_t)n_fops &&
            rd32_le(rep + 56) == want_reason && rd32_le(rep + 64) == want_layer && rd32_le(rep + 68) == want_aux);
      CHECK(iv_d3d11_test_layer_desc(gf, 1, NULL, NULL, NULL, NULL, NULL) == 0);
      CHECK(iv_d3d11_test_check_invariants(gf) == 1 && iv_d3d11_test_check_context_clean(gf) == 1);
      CHECK(iv_gpu_destroy(gf) == IV_OK);
    }
  }
}

// Group 5 (ping-pong non-idempotent resend + gap redraw) & Group 7 (per-op commit when carrying frame fails vs
// succeeds).
static void test_v2_seq_and_per_op_commit(ID3D11Texture2D *t, ID3D11Texture2D *t2) {
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V2;
  d.capabilities = caps;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;
  iv_gpu *vg = NULL;
  CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
  if (!vg) return;
  CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
  CHECK(iv_gpu_bind(vg, 2, GEN) == IV_OK);

  const char *hlsl_solid = "float4 invar_frag(float2 uv) { return invar_u(0); }";
  const char *hlsl_add =
      "float4 invar_frag(float2 uv) { float4 c = invar_tex0(uv); return float4(c.r + 0.125, c.g, c.b, 1.0); }";
  uint64_t ser1 = 0, ser2 = 0;
  iv_gpu_lease l1 = {}, l2 = {};
  uint8_t rep[IV_REPORT_MAX];
  float quads[2 * INST];

  // Ping-pong A(10) <-> B(11) without init in the resent prefix:
  // Frame 1 applies [1: prog1, 2: prog2, 3: A=0.125, 4: B=A+0.125=0.250, 5: A=B+0.125=0.375].
  // Frame 2 sends first_seq=4 [4, 5, 6: B=A+0.125]:
  //   - correct device skips 4..5 and runs only 6 -> A=0.375 (~96), B=0.500 (~128).
  //   - broken device re-running 4..5 produces B=0.500, A=0.625 (~159), B=0.750 (~191) (both outside
  //   [91..101],[123..133]).
  // Frame 3 resends [4, 5, 6] verbatim:
  //   - correct device skips all 3 -> A stays ~96, B stays ~128.
  //   - broken device re-running 4..6 produces A ~191/223, B ~223/255 (outside assertion range).
  iv_op pp[6] = {
      make_prog_op(1, IV_SHADER_LANG_HLSL, hlsl_solid, (uint32_t)strlen(hlsl_solid)),
      make_prog_op(2, IV_SHADER_LANG_HLSL, hlsl_add, (uint32_t)strlen(hlsl_add)),
      make_shader_run(1, 10, 16, 16, 0, 0, 0, 0.125f, 0.0f, 0.0f, 1.0f),
      make_shader_run(2, 11, 16, 16, 0, layer_tex_id(10), 0, 0, 0, 0, 0),
      make_shader_run(2, 10, 16, 16, 0, layer_tex_id(11), 0, 0, 0, 0, 0),
      make_shader_run(2, 11, 16, 16, 0, layer_tex_id(10), 0, 0, 0, 0, 0),
  };
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            pp, 5, &l1) == IV_OK);
  CHECK(iv_gpu_retire(vg, &l1) == IV_OK);
  fill_layer_quad(quads, 8, 8, 16, 16, 10);
  fill_layer_quad(quads + INST, 40, 8, 16, 16, 11);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, 0, IV_FULL_FRAME, quads, 2, NULL, 0, 4, &pp[3], 3, &l1) ==
            IV_OK);
  CHECK(iv_gpu_retire(vg, &l1) == IV_OK);
  uint8_t *px = pixels(t);
  if (px) {
    const uint8_t *ca = at(px, 16, 16), *cb = at(px, 48, 16);
    CHECK(ca[2] >= 91 && ca[2] <= 101 && ca[1] == 0 && ca[0] == 0 && ca[3] == 255);
    CHECK(cb[2] >= 123 && cb[2] <= 133 && cb[1] == 0 && cb[0] == 0 && cb[3] == 255);
    free(px);
  }
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, 0, IV_FULL_FRAME, quads, 2, NULL, 0, 4, &pp[3], 3, &l1) ==
            IV_OK);
  CHECK(iv_gpu_retire(vg, &l1) == IV_OK);
  px = pixels(t);
  if (px) {
    const uint8_t *ca = at(px, 16, 16), *cb = at(px, 48, 16);
    CHECK(ca[2] >= 91 && ca[2] <= 101 && ca[1] == 0 && ca[0] == 0 && ca[3] == 255);
    CHECK(cb[2] >= 123 && cb[2] <= 133 && cb[1] == 0 && cb[0] == 0 && cb[3] == 255);
    free(px);
  }
  (void)iv_gpu_take_report(vg, rep, sizeof rep);

  // Group 7: surface 1 draws layer 10 at (8,8) and (64,8) (both red).
  iv_op op_red = make_shader_run(1, 10, 16, 16, 0, 0, 0, 1.0f, 0.0f, 0.0f, 1.0f);
  fill_layer_quad(quads, 8, 8, 16, 16, 10);
  fill_layer_quad(quads + INST, 64, 8, 16, 16, 10);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, 0, IV_FULL_FRAME, quads, 2, NULL, 0, 7, &op_red, 1, &l1) ==
            IV_OK);
  CHECK(iv_gpu_retire(vg, &l1) == IV_OK);
  (void)iv_gpu_take_report(vg, rep, sizeof rep);

  // 7a. Carrying frame on surface 2 SUCCEEDS updating layer 10 to GREEN -> surface 1 with damage only on (8,8)
  // keeps (64,8) RED (redraw_gen did not bump).
  iv_op op_green = make_shader_run(1, 10, 16, 16, 0, 0, 0, 0.0f, 1.0f, 0.0f, 1.0f);
  CHECK_RET(submit_v2_frame(vg, ctx, t2, 2, 0, caps, &ser2, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 8,
                        &op_green, 1, &l2) == IV_OK);
  CHECK(iv_gpu_retire(vg, &l2) == IV_OK);
  (void)iv_gpu_take_report(vg, rep, sizeof rep);
  iv_rect dmg_left = {8, 8, 16, 16};
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, ser1, 0, quads, 2, &dmg_left, 1, 0, NULL, 0, &l1) == IV_OK);
  CHECK(iv_gpu_retire(vg, &l1) == IV_OK);
  px = pixels(t);
  if (px) {
    const uint8_t *left = at(px, 16, 16), *right = at(px, 72, 16);
    CHECK(left[1] == 255 && left[2] == 0);   // updated to green
    CHECK(right[2] == 255 && right[1] == 0); // kept red (partial damage)
    free(px);
  }

  // 7b. Carrying frame on surface 2 FAILS in draw() (F_RTV) AFTER op updates layer 10 to BLUE:
  // encode returns IV_NO_SPACE, context is clean, take_report shows ops_applied == 9, redraw_gen bumped,
  // and surface 1 next frame with damage ONLY on (8,8) redraws BOTH (8,8) and (64,8) to BLUE!
  iv_d3d11_test_ops_stats ost_before = {}, ost_after = {};
  iv_d3d11_test_ops_stats_of(vg, &ost_before);
  iv_op op_blue = make_shader_run(1, 10, 16, 16, 0, 0, 0, 0.0f, 0.0f, 1.0f, 1.0f);
  iv_d3d11_test_fault(F_RTV, E_OUTOFMEMORY);
  CHECK_RET(submit_v2_frame(vg, ctx, t2, 2, 0, caps, &ser2, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 9, &op_blue, 1, &l2) ==
        IV_NO_SPACE);
  iv_d3d11_test_fault(0, S_OK);
  CHECK(iv_d3d11_test_fault_hits() == 1);
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  iv_d3d11_test_ops_stats_of(vg, &ost_after);
  CHECK(ost_after.ops_applied == 9 && ost_after.redraw_gen == ost_before.redraw_gen + 1);
  size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) == 9 && rd32_le(rep + 4) == 0);
  // Surface 1 submits with partial damage only on (8,8) -> full redraw forced, both spots become BLUE.
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, ser1, 0, quads, 2, &dmg_left, 1, 0, NULL, 0, &l1) == IV_OK);
  CHECK(iv_gpu_retire(vg, &l1) == IV_OK);
  px = pixels(t);
  if (px) {
    const uint8_t *left = at(px, 16, 16), *right = at(px, 72, 16);
    CHECK(left[0] == 255 && left[1] == 0 && left[2] == 0);
    CHECK(right[0] == 255 && right[1] == 0 && right[2] == 0);
    free(px);
  }

  // Group 5b: sequence gap on surface 2 (first_seq == 15 > ops_applied + 1 == 10) executes nothing,
  // marks report dirty, bumps redraw_gen, and forces surface 1's next partial-damage frame to redraw whole:
  // changing (64,8) outside dmg_left to a green rect must appear on screen (would stay blue without gap bump).
  // Surface 2 was reset by 7b's failed encode, so its next frame needs both FULL flags (host contract item 2):
  // IV_FULL_FRAME alone is answered IV_NEED_FULL and changes nothing.
  iv_d3d11_test_ops_stats_of(vg, &ost_before);
  CHECK(submit_v2_frame(vg, ctx, t2, 2, 0, caps, &ser2, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 15, &op_red, 1, &l2) ==
        IV_NEED_FULL);
  CHECK_RET(submit_v2_frame(vg, ctx, t2, 2, 0, caps, &ser2, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 15,
                            &op_red, 1, &l2) == IV_OK);
  CHECK(iv_gpu_retire(vg, &l2) == IV_OK);
  iv_d3d11_test_ops_stats_of(vg, &ost_after);
  CHECK(ost_after.ops_applied == 9 && ost_after.redraw_gen == ost_before.redraw_gen + 1);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) == 9);
  float gap_quads[2 * INST];
  fill_layer_quad(gap_quads, 8, 8, 16, 16, 10);
  fill_rect_inst(gap_quads + INST, 64, 8, 16, 16, 0.0f, 1.0f, 0.0f, 1.0f);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, ser1, 0, gap_quads, 2, &dmg_left, 1, 0, NULL, 0, &l1) ==
            IV_OK);
  CHECK(iv_gpu_retire(vg, &l1) == IV_OK);
  px = pixels(t);
  if (px) {
    const uint8_t *left = at(px, 16, 16), *right = at(px, 72, 16);
    CHECK(left[0] == 255 && left[1] == 0 && left[2] == 0);   // layer 10 untouched (gap op skipped)
    CHECK(right[1] == 255 && right[0] == 0 && right[2] == 0); // redrawn green outside dmg_left
    free(px);
  }

  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  CHECK(iv_gpu_destroy(vg) == IV_OK);
}

// Group 8 (multigen layer leases & accounting), Group 9 (two services same/separate device), Group 10 (V1 compat).
static void test_v2_accounting_two_services_compat(ID3D11Texture2D *t, ID3D11Texture2D *t2) {
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V2;
  d.capabilities = caps;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;

  // Group 8: two generations of layer 1 leased across slots 0 and 1 simultaneously.
  iv_gpu *vg = NULL;
  CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
  if (vg) {
    CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
    const char *hlsl_solid = "float4 invar_frag(float2 uv) { return invar_u(0); }";
    uint64_t ser = 0;
    iv_gpu_lease l0 = {}, l1 = {};
    float quad[INST];
    fill_layer_quad(quad, 0, 0, 32, 32, 1);
    iv_op init_ops[2] = {
        make_prog_op(1, IV_SHADER_LANG_HLSL, hlsl_solid, (uint32_t)strlen(hlsl_solid)),
        make_shader_run(1, 1, 32, 32, 0, 0, 0, 1, 0, 0, 1),
    };
    CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, quad, 1, NULL, 0, 1,
                          init_ops, 2, &l0) == IV_OK);
    iv_d3d11_test_stats st = {};
    iv_d3d11_test_stats_of(vg, &st);
    CHECK(st.bytes == 32 * 32 * 4 && st.pending == 32 * 32 * 4 && iv_d3d11_test_check_invariants(vg) == 1);

    // Resize layer 1 to 64x32 on slot 1 while slot 0 is still busy.
    iv_op op_grow = make_shader_run(1, 1, 64, 32, 0, 0, 0, 0, 1, 0, 1);
    CHECK_RET(submit_v2_frame(vg, ctx, t2, 1, 1, caps, &ser, 0, IV_FULL_FRAME, quad, 1, NULL, 0, 3, &op_grow, 1, &l1) ==
              IV_OK);
    iv_d3d11_test_stats_of(vg, &st);
    CHECK(st.bytes == 64 * 32 * 4 && st.pending == (32 * 32 + 64 * 32) * 4 && iv_d3d11_test_check_invariants(vg) == 1);

    // Retire slot 1 -> gen 2 released from pending, gen 1 still held by slot 0.
    CHECK(iv_gpu_retire(vg, &l1) == IV_OK);
    iv_d3d11_test_stats_of(vg, &st);
    CHECK(st.bytes == 64 * 32 * 4 && st.pending == 32 * 32 * 4 && iv_d3d11_test_check_invariants(vg) == 1);
    // Retire slot 0 -> gen 1 freed, pending == 0.
    CHECK(iv_gpu_retire(vg, &l0) == IV_OK);
    iv_d3d11_test_stats_of(vg, &st);
    CHECK(st.bytes == 64 * 32 * 4 && st.pending == 0 && iv_d3d11_test_check_invariants(vg) == 1);

    // No-op frame referencing existing layer 1 from the scene alone must still lease layer 1.
    CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, quad, 1, NULL, 0, 0, NULL, 0, &l0) ==
              IV_OK);
    iv_d3d11_test_stats_of(vg, &st);
    CHECK(st.bytes == 64 * 32 * 4 && st.pending == 64 * 32 * 4 && iv_d3d11_test_check_invariants(vg) == 1);
    CHECK(iv_gpu_retire(vg, &l0) == IV_OK);
    iv_d3d11_test_stats_of(vg, &st);
    CHECK(st.pending == 0 && iv_d3d11_test_check_invariants(vg) == 1);

    // Group 10: V2 service with no-op packet, reduced caps packet, backdrop > IV_LAYER_TEX_BASE rejected,
    // and failed no-op draw does not bump redraw_gen.
    uint8_t rep[IV_REPORT_MAX];
    (void)iv_gpu_take_report(vg, rep, sizeof rep);
    CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, IV_CAP_BACKDROP, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 0, NULL, 0,
                          &l0) == IV_OK);
    CHECK(iv_gpu_retire(vg, &l0) == IV_OK);
    CHECK(iv_gpu_take_report(vg, rep, sizeof rep) == 0);
    {
      iv_frame bf = {};
      bf.struct_size = sizeof bf;
      bf.abi_version = IV_WIRE_V2;
      bf.capabilities = IV_CAP_BACKDROP;  // reduced caps: decode allows backdrop > IV_LAYER_TEX_BASE, device rejects
      bf.flags = IV_FULL_FRAME;
      bf.epoch = EPOCH;
      bf.generation = GEN;
      bf.serial = ++ser;
      bf.surface = 1;
      bf.slot = 0;
      bf.atlas_generation = 1;
      bf.width = W;
      bf.height = H;
      bf.scale = 1.0f;
      bf.logical_width = (float)W;
      bf.logical_height = (float)H;
      bf.clear[3] = 1.0f;
      bf.backdrop = IV_LAYER_TEX_BASE + 1;
      size_t bsz = 0;
      CHECK(iv_wire_encode(&bf, NULL, 0, packet, sizeof packet, &bsz) == IV_OK);
      iv_gpu_pass bpass = {};
      bpass.struct_size = sizeof bpass;
      bpass.backend = IV_GPU_D3D11;
      bpass.surface = 1;
      bpass.slot = 0;
      bpass.backdrop_id = bf.backdrop;
      bpass.native.d3d11.context = ctx;
      bpass.native.d3d11.target = t;
      bpass.native.d3d11.backdrop = t2;
      CHECK(iv_gpu_encode(vg, &bpass, packet, bsz, &l0) == IV_INVALID);
      // Control: backdrop == IV_LAYER_TEX_BASE (exact upper bound) is accepted.
      bf.serial = ++ser;
      bf.backdrop = IV_LAYER_TEX_BASE;
      bpass.backdrop_id = bf.backdrop;
      CHECK(iv_wire_encode(&bf, NULL, 0, packet, sizeof packet, &bsz) == IV_OK);
      CHECK(iv_gpu_encode(vg, &bpass, packet, bsz, &l0) == IV_OK);
      CHECK(iv_gpu_retire(vg, &l0) == IV_OK);
    }
    // Existing fault points on V2+SHADER service with 0 ops: each on a fresh service so ensure_vbuf
    // is reached for F_VBUF; re-sending the same frame afterwards succeeds (matching test_device_lost).
    float one_rect[INST];
    fill_rect_inst(one_rect, 0, 0, 16, 16, 1, 0, 0, 1);
    int compat_faults[3] = {F_VBUF, F_MAP, F_RTV};
    for (int fi = 0; fi < 3; ++fi) {
      iv_gpu *vc = NULL;
      CHECK(iv_gpu_create(&d, &vc) == IV_OK && vc != NULL);
      if (!vc) continue;
      CHECK(iv_gpu_bind(vc, 1, GEN) == IV_OK);
      uint64_t cser = 0;
      iv_d3d11_test_ops_stats ob = {}, oa = {};
      iv_d3d11_test_ops_stats_of(vc, &ob);
      iv_d3d11_test_fault(compat_faults[fi], E_OUTOFMEMORY);
      CHECK_RET(submit_v2_frame(vc, ctx, t, 1, 0, caps, &cser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, one_rect, 1, NULL,
                                0, 0, NULL, 0, &l0) == IV_NO_SPACE);
      iv_d3d11_test_fault(0, S_OK);
      CHECK(iv_d3d11_test_fault_hits() == 1);
      iv_d3d11_test_ops_stats_of(vc, &oa);
      CHECK(oa.redraw_gen == ob.redraw_gen && iv_d3d11_test_check_invariants(vc) == 1 &&
            iv_d3d11_test_check_context_clean(vc) == 1);
      CHECK_RET(submit_v2_frame(vc, ctx, t, 1, 0, caps, &cser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, one_rect, 1, NULL,
                                0, 0, NULL, 0, &l0) == IV_OK);
      CHECK(iv_gpu_retire(vc, &l0) == IV_OK);
      CHECK(iv_d3d11_test_check_invariants(vc) == 1 && iv_d3d11_test_check_context_clean(vc) == 1);
      CHECK(iv_gpu_destroy(vc) == IV_OK);
    }
    CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
    CHECK(iv_gpu_destroy(vg) == IV_OK);
  }

  // Group 9a: Two services on the SAME (dev, ctx) with identical program/layer ids (red vs blue).
  iv_gpu *ga = NULL, *gb = NULL;
  CHECK(iv_gpu_create(&d, &ga) == IV_OK && ga != NULL);
  CHECK(iv_gpu_create(&d, &gb) == IV_OK && gb != NULL);
  if (ga && gb) {
    CHECK(iv_gpu_bind(ga, 1, GEN) == IV_OK && iv_gpu_bind(gb, 1, GEN) == IV_OK);
    const char *hlsl_solid = "float4 invar_frag(float2 uv) { return invar_u(0); }";
    uint64_t sa = 0, sb = 0;
    iv_gpu_lease la = {}, lb = {};
    float quad[INST];
    fill_layer_quad(quad, 8, 8, 16, 16, 1);
    iv_op ops_a[2] = {make_prog_op(1, IV_SHADER_LANG_HLSL, hlsl_solid, (uint32_t)strlen(hlsl_solid)),
                      make_shader_run(1, 1, 16, 16, 0, 0, 0, 1, 0, 0, 1)};
    iv_op ops_b[2] = {make_prog_op(1, IV_SHADER_LANG_HLSL, hlsl_solid, (uint32_t)strlen(hlsl_solid)),
                      make_shader_run(1, 1, 16, 16, 0, 0, 0, 0, 0, 1, 1)};
    CHECK_RET(submit_v2_frame(ga, ctx, t, 1, 0, caps, &sa, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, quad, 1, NULL, 0, 1,
                              ops_a, 2, &la) == IV_OK);
    CHECK_RET(submit_v2_frame(gb, ctx, t2, 1, 0, caps, &sb, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, quad, 1, NULL, 0, 1,
                          ops_b, 2, &lb) == IV_OK);
    CHECK(iv_gpu_retire(ga, &la) == IV_OK && iv_gpu_retire(gb, &lb) == IV_OK);
    uint8_t *pxa = pixels(t), *pxb = pixels(t2);
    if (pxa && pxb) {
      CHECK(at(pxa, 16, 16)[2] == 255 && at(pxa, 16, 16)[0] == 0);
      CHECK(at(pxb, 16, 16)[0] == 255 && at(pxb, 16, 16)[2] == 0);
    }
    free(pxa);
    free(pxb);
    CHECK(iv_d3d11_test_check_invariants(ga) == 1 && iv_d3d11_test_check_invariants(gb) == 1);
    CHECK(iv_d3d11_test_check_context_clean(ga) == 1 && iv_d3d11_test_check_context_clean(gb) == 1);
  }
  if (ga) CHECK(iv_gpu_destroy(ga) == IV_OK);
  if (gb) CHECK(iv_gpu_destroy(gb) == IV_OK);

  // Group 9b: Independent service on its own WARP (dev2, ctx2) using the same ids (green).
  ID3D11Device *dev2 = NULL;
  ID3D11DeviceContext *ctx2 = NULL;
  if (make_device(&dev2, &ctx2)) {
    ULONG d2_base = refs_of(dev2), c2_base = refs_of(ctx2);
    ID3D11Texture2D *t_other =
        texture(dev2, DXGI_FORMAT_B8G8R8A8_UNORM, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    iv_gpu_device d2 = d;
    d2.native.d3d11.device = dev2;
    d2.native.d3d11.context = ctx2;
    iv_gpu *gc = NULL;
    CHECK(iv_gpu_create(&d2, &gc) == IV_OK && gc != NULL && t_other != NULL);
    if (gc && t_other) {
      CHECK(iv_gpu_bind(gc, 1, GEN) == IV_OK);
      const char *hlsl_solid = "float4 invar_frag(float2 uv) { return invar_u(0); }";
      uint64_t sc = 0;
      iv_gpu_lease lc = {};
      float quad[INST];
      fill_layer_quad(quad, 8, 8, 16, 16, 1);
      iv_op ops_c[2] = {make_prog_op(1, IV_SHADER_LANG_HLSL, hlsl_solid, (uint32_t)strlen(hlsl_solid)),
                        make_shader_run(1, 1, 16, 16, 0, 0, 0, 0, 1, 0, 1)};
      CHECK_RET(submit_v2_frame(gc, ctx2, t_other, 1, 0, caps, &sc, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, quad, 1, NULL,
                                0, 1, ops_c, 2, &lc) == IV_OK);
      CHECK(iv_gpu_retire(gc, &lc) == IV_OK);
      uint8_t *pxc = pixels_from(dev2, ctx2, t_other);
      if (pxc) {
        CHECK(at(pxc, 16, 16)[1] == 255 && at(pxc, 16, 16)[0] == 0 && at(pxc, 16, 16)[2] == 0);
        free(pxc);
      }
      CHECK(iv_d3d11_test_check_invariants(gc) == 1 && iv_d3d11_test_check_context_clean(gc) == 1);
      CHECK(iv_gpu_destroy(gc) == IV_OK);
    }
    if (t_other) t_other->Release();
    ctx2->ClearState();
    ctx2->Flush();
    CHECK(refs_of(dev2) == d2_base && refs_of(ctx2) == c2_base);
    ctx2->Release();
    dev2->Release();
  }
}

static void fill_rect_inst(float *p, float x, float y, float w, float h, float r, float g, float b, float a) {
  memset(p, 0, INST * sizeof(float));
  p[0] = x;
  p[1] = y;
  p[2] = w;
  p[3] = h;
  p[5] = 0.0f;
  p[8] = r;
  p[9] = g;
  p[10] = b;
  p[11] = a;
  p[16] = p[17] = -1e9f;
  p[18] = p[19] = 1e9f;
}

static void fill_image_inst(float *p, float x, float y, float w, float h, uint32_t img_id) {
  memset(p, 0, INST * sizeof(float));
  p[0] = x;
  p[1] = y;
  p[2] = w;
  p[3] = h;
  p[5] = 4.0f;
  p[8] = p[9] = p[10] = p[11] = 1.0f;
  p[14] = p[15] = 1.0f;
  p[16] = p[17] = -1e9f;
  p[18] = p[19] = 1e9f;
  p[20] = (float)img_id;
}

static void fill_glyph_inst(float *p, float x, float y, float u, float r, float g, float b) {
  memset(p, 0, INST * sizeof(float));
  p[0] = x;
  p[1] = y;
  p[2] = 16.0f;
  p[3] = 16.0f;
  p[5] = 1.0f;
  p[8] = r;
  p[9] = g;
  p[10] = b;
  p[11] = 1.0f;
  p[12] = u;
  p[14] = p[15] = 16.0f;
  p[16] = p[17] = -1e9f;
  p[18] = p[19] = 1e9f;
}

// Frosted glass matching halves() (kind 5, white tint alpha 0.3, blur in [7]): lets the backdrop show through.
static void fill_glass_inst(float *p, float x, float y, float w, float h, float blur, float tid) {
  memset(p, 0, INST * sizeof(float));
  p[0] = x;
  p[1] = y;
  p[2] = w;
  p[3] = h;
  p[4] = 12.0f;
  p[5] = 5.0f;
  p[6] = 1.0f;
  p[7] = blur;
  p[8] = p[9] = p[10] = 1.0f;
  p[11] = 0.3f;
  p[15] = 1.0f;
  p[16] = p[17] = -1e9f;
  p[18] = p[19] = 1e9f;
  p[20] = tid;
}

// Adaptive liquid glass (kind 6, [14] < -0.5, non-clear) that activates an adaptive slot when drawn on a surface.
static void fill_adaptive_glass_inst(float *p, float x, float y, float w, float h, float tid) {
  memset(p, 0, INST * sizeof(float));
  p[0] = x;
  p[1] = y;
  p[2] = w;
  p[3] = h;
  p[4] = 10.0f;
  p[5] = 6.0f;
  p[6] = 1.0f;
  p[7] = 2.0f;
  p[8] = p[9] = p[10] = 1.0f;
  p[11] = 0.404f;
  p[14] = -1.0f;
  p[15] = 1.0f;
  p[16] = p[17] = -1e9f;
  p[18] = p[19] = 1e9f;
  p[20] = tid;
  p[21] = 3.0f;
}

static iv_op make_layer_render(uint32_t layer, uint32_t w, uint32_t h, uint32_t atlas_gen, float scale,
                               const float *insts, uint32_t count) {
  iv_op op = {};
  op.kind = IV_OP_LAYER_RENDER;
  op.u.layer_render.layer = layer;
  op.u.layer_render.width = w;
  op.u.layer_render.height = h;
  op.u.layer_render.atlas_generation = atlas_gen;
  op.u.layer_render.scale = scale;
  op.u.layer_render.instance_count = count;
  op.u.layer_render.instances = insts;
  return op;
}

static iv_result submit_v2_updates(iv_gpu *vg, ID3D11Texture2D *t, uint32_t surface, uint32_t caps, uint64_t *ser,
                                   uint32_t flags, const iv_update *upds, uint32_t n_upds, const float *insts,
                                   uint32_t n_insts, uint64_t first_seq, const iv_op *ops, uint32_t n_ops,
                                   iv_gpu_lease *lease) {
  iv_frame f = {};
  f.struct_size = sizeof f;
  f.abi_version = IV_WIRE_V2;
  f.capabilities = caps;
  f.flags = flags;
  f.epoch = EPOCH;
  f.generation = GEN;
  f.serial = ++(*ser);
  f.surface = surface;
  f.slot = 0;
  f.atlas_generation = 1;
  f.width = W;
  f.height = H;
  f.scale = 1.0f;
  f.logical_width = (float)W;
  f.logical_height = (float)H;
  f.clear[3] = 1.0f;
  f.update_count = n_upds;
  for (uint32_t i = 0; i < n_upds && i < IV_MAX_UPDATES; ++i) f.updates[i] = upds[i];
  f.instance_count = n_insts;
  f.ops_first_seq = first_seq;
  f.op_count = n_ops;
  f.ops = ops;
  size_t size = 0;
  iv_result wire = iv_wire_encode(&f, insts, (size_t)n_insts * INST, packet, sizeof packet, &size);
  CHECK(wire == IV_OK);
  if (wire != IV_OK) return wire;
  iv_gpu_pass pass = {};
  pass.struct_size = sizeof pass;
  pass.backend = IV_GPU_D3D11;
  pass.surface = surface;
  pass.slot = 0;
  pass.native.d3d11.context = ctx;
  pass.native.d3d11.target = t;
  return iv_gpu_encode(vg, &pass, packet, size, lease);
}

// Group 4: LAYER_RENDER (1:1 opaque rects+image exact match, glyph on opaque ground exact match, empty clear,
// translucent & ClearType expected values, content validation errors, op-only image/atlas leasing, missing layer
// soft fail, fault injection & intermediate budget, surface adaptive state untouched).
static void test_v2_layer_render(ID3D11Texture2D *t, ID3D11Texture2D *t2) {
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V2;
  d.capabilities = caps;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;
  iv_gpu *vg = NULL;
  CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
  if (!vg) return;
  CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);

  uint64_t ser = 0, seq = 1;
  iv_gpu_lease lease = {};
  uint8_t rep[IV_REPORT_MAX];

  // Upload atlas (ClearType [0..48) + solid binary mask at x=48..64) and magenta image.
  iv_update upds[3] = {};
  upds[0].id = IV_ATLAS_MASK;
  upds[0].format = IV_BGRA8_PREMUL;
  upds[0].rect = {0, 0, 64, 16};
  upds[0].length = sizeof atlas_px;
  upds[0].pixels = atlas_px;
  upds[1].id = IV_ATLAS_MASK;
  upds[1].format = IV_R8;
  upds[1].rect = {48, 0, 16, 16};
  upds[1].length = sizeof mask_px;
  upds[1].pixels = mask_px;
  upds[2].id = IMAGE;
  upds[2].format = IV_BGRA8_PREMUL;
  upds[2].rect = {0, 0, 4, 4};
  upds[2].length = sizeof magenta;
  upds[2].pixels = magenta;

  // 1. Opaque rects + opaque image: direct vs LAYER_RENDER 1:1 -> pixel-for-pixel identical.
  float content[3 * INST];
  fill_rect_inst(content + 0 * INST, 8, 8, 40, 24, 0.9f, 0.2f, 0.1f, 1.0f);
  fill_rect_inst(content + 1 * INST, 24, 20, 40, 24, 0.1f, 0.8f, 0.3f, 1.0f);
  fill_image_inst(content + 2 * INST, 80, 12, 24, 24, IMAGE);
  CHECK_RET(submit_v2_updates(vg, t, 1, caps, &ser, IV_FULL_FRAME | IV_FULL_RESOURCES, upds, 3, content, 3, 0, NULL, 0,
                          &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  uint8_t *px_direct = pixels(t);

  iv_op op_lr = make_layer_render(10, W, H, 1, 1.0f, content, 3);
  float lquad[2 * INST];
  fill_layer_quad(lquad, 0, 0, (float)W, (float)H, 10);
  CHECK_RET(submit_v2_frame(vg, ctx, t2, 1, 0, caps, &ser, 0, IV_FULL_FRAME, lquad, 1, NULL, 0, seq, &op_lr, 1,
                            &lease) == IV_OK);
  seq += 1;
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  // Check op-only image & atlas leasing: IMAGE (64B) was not in scene, only in LAYER_RENDER -> still leased!
  iv_d3d11_test_stats st = {};
  iv_d3d11_test_stats_of(vg, &st);
  CHECK(st.pending == st.bytes && iv_d3d11_test_check_invariants(vg) == 1);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  uint8_t *px_layer = pixels(t2);
  if (px_direct && px_layer) CHECK(differing(px_direct, px_layer) == 0);
  free(px_direct);
  free(px_layer);
  (void)iv_gpu_take_report(vg, rep, sizeof rep);

  // 2. Glyph with binary mask on an opaque rect: direct vs LAYER_RENDER 1:1 -> pixel-for-pixel identical.
  float gcontent[2 * INST];
  fill_rect_inst(gcontent + 0 * INST, 16, 16, 32, 32, 0.1f, 0.2f, 0.6f, 1.0f);
  fill_glyph_inst(gcontent + 1 * INST, 24, 24, 48.0f, 1.0f, 1.0f, 1.0f);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, gcontent, 2, NULL, 0, 0, NULL, 0, &lease) ==
            IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  px_direct = pixels(t);
  iv_op op_lrg = make_layer_render(11, W, H, 1, 1.0f, gcontent, 2);
  fill_layer_quad(lquad, 0, 0, (float)W, (float)H, 11);
  CHECK_RET(submit_v2_frame(vg, ctx, t2, 1, 0, caps, &ser, 0, IV_FULL_FRAME, lquad, 1, NULL, 0, seq, &op_lrg, 1,
                            &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  px_layer = pixels(t2);
  if (px_direct && px_layer) CHECK(differing(px_direct, px_layer) == 0);
  free(px_direct);
  free(px_layer);

  // 3. Empty layer (0 instances) clears an already-populated target to transparent:
  //    first paint opaque blue into layer 12, confirm blue, then send an empty LAYER_RENDER at the same size.
  float blue_fill[INST];
  fill_rect_inst(blue_fill, 0, 0, 32, 32, 0.0f, 0.0f, 1.0f, 1.0f);
  iv_op op_nonempty = make_layer_render(12, 32, 32, 1, 1.0f, blue_fill, 1);
  fill_rect_inst(lquad + 0 * INST, 0, 0, 32, 32, 1.0f, 0.0f, 0.0f, 1.0f);
  fill_layer_quad(lquad + 1 * INST, 0, 0, 32, 32, 12);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, lquad, 2, NULL, 0, seq, &op_nonempty, 1,
                        &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  uint8_t *px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 16, 16);
    CHECK(c[0] == 255 && c[1] == 0 && c[2] == 0 && c[3] == 255);
    free(px);
  }
  iv_op op_empty = make_layer_render(12, 32, 32, 1, 1.0f, NULL, 0);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, lquad, 2, NULL, 0, seq, &op_empty, 1,
                            &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 16, 16);
    CHECK(c[0] == 0 && c[1] == 0 && c[2] == 255 && c[3] == 255);
    free(px);
  }

  // 4. Translucent rect + ClearType glyph in layer: separate expected-value assertions.
  float tcontent[2 * INST];
  fill_rect_inst(tcontent + 0 * INST, 8, 8, 32, 32, 0.0f, 1.0f, 0.0f, 0.5f);
  fill_glyph_inst(tcontent + 1 * INST, 60, 8, 0.0f, 1.0f, 1.0f, 1.0f);  // red-only coverage in [0, 16)
  iv_op op_trans = make_layer_render(13, W, H, 1, 1.0f, tcontent, 2);
  fill_layer_quad(lquad, 0, 0, (float)W, (float)H, 13);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, lquad, 1, NULL, 0, seq, &op_trans, 1,
                            &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  px = pixels(t);
  if (px) {
    const uint8_t *tr = at(px, 24, 24);
    CHECK(tr[1] >= 120 && tr[1] <= 136 && tr[0] <= 2 && tr[2] <= 2);
    const uint8_t *ct = at(px, 68, 16);
    CHECK(ct[2] >= 200 && ct[0] <= 4);
    free(px);
  }
  (void)iv_gpu_take_report(vg, rep, sizeof rep);

  // 5. Content validation errors -> IV_OP_FAIL_LAYER_CONTENT.
  float bad_inst[INST];
  // 5a: wrong atlas_generation with glyph
  fill_glyph_inst(bad_inst, 0, 0, 48.0f, 1, 1, 1);
  iv_op bad_ops[5] = {};
  bad_ops[0] = make_layer_render(15, 32, 32, 2, 1.0f, bad_inst, 1);
  // 5b: missing image id 99
  float bad_img[INST];
  fill_image_inst(bad_img, 0, 0, 16, 16, 99);
  bad_ops[1] = make_layer_render(16, 32, 32, 1, 1.0f, bad_img, 1);
  // 5c: self-reference (layer 17 referencing layer 17)
  float bad_self[INST];
  fill_layer_quad(bad_self, 0, 0, 16, 16, 17);
  bad_ops[2] = make_layer_render(17, 32, 32, 1, 1.0f, bad_self, 1);
  // 5d: non-integer tid
  float bad_tid[INST];
  fill_rect_inst(bad_tid, 0, 0, 16, 16, 1, 1, 1, 1);
  bad_tid[20] = 1.5f;
  bad_ops[3] = make_layer_render(18, 32, 32, 1, 1.0f, bad_tid, 1);
  // 5e: kind 6 out-of-range param
  float bad_k6[INST];
  fill_adaptive_glass_inst(bad_k6, 0, 0, 16, 16, -1.0f);
  bad_k6[22] = 20.0f;
  bad_ops[4] = make_layer_render(19, 32, 32, 1, 1.0f, bad_k6, 1);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, bad_ops, 5,
                            &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + 5 * IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 5 &&
        rd64_le(rep + 32) == seq + 4);
  for (int i = 0; i < 5; ++i) {
    const uint8_t *rec = rep + IV_REPORT_HEADER_BYTES + (size_t)i * IV_REPORT_RECORD_BYTES;
    CHECK(rd32_le(rec + 0) == IV_OP_FAIL_LAYER_CONTENT && rd32_le(rec + 8) == (uint32_t)(15 + i));
  }
  seq += 5;

  // 6. Missing referenced layer inside LAYER_RENDER -> target still created + LAYER_INPUT_MISSING soft fail.
  float miss_l[INST];
  fill_layer_quad(miss_l, 0, 0, 16, 16, 999);
  iv_op op_miss = make_layer_render(20, 32, 32, 1, 1.0f, miss_l, 1);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_miss, 1,
                            &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_layer_desc(vg, 20, NULL, NULL, NULL, NULL, NULL) == 1);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INPUT_MISSING);
  seq += 1;

  // 6b. Failed LAYER_RENDER on existing layer 20 drops the prior target and reports LAYER_CONTENT.
  iv_op op_bad_existing = make_layer_render(20, 32, 32, 1, 1.0f, bad_img, 1);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_bad_existing, 1,
                        &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_layer_desc(vg, 20, NULL, NULL, NULL, NULL, NULL) == 0);
  rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == seq &&
        rd32_le(rep + 56) == IV_OP_FAIL_LAYER_CONTENT && rd32_le(rep + 64) == 20);
  seq += 1;

  // 7. Fault injection on offscreen pass: F_LAYER_VBUF on a fresh service (ensure_layer_vbuf allocates),
  //    F_LAYER_MAP on vg -> LAYER_INTERNAL, each asserting fault_hits == 1.
  {
    iv_gpu *vf = NULL;
    CHECK(iv_gpu_create(&d, &vf) == IV_OK && vf != NULL);
    if (vf) {
      CHECK(iv_gpu_bind(vf, 1, GEN) == IV_OK);
      uint64_t fser = 0;
      float one_r[INST];
      fill_rect_inst(one_r, 0, 0, 16, 16, 1, 0, 0, 1);
      iv_op op_vb = make_layer_render(21, 32, 32, 1, 1.0f, one_r, 1);
      iv_d3d11_test_fault(F_LAYER_VBUF, E_OUTOFMEMORY);
      CHECK_RET(submit_v2_frame(vf, ctx, t, 1, 0, caps, &fser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0,
                                1, &op_vb, 1, &lease) == IV_OK);
      iv_d3d11_test_fault(0, S_OK);
      CHECK(iv_d3d11_test_fault_hits() == 1);
      CHECK(iv_gpu_retire(vf, &lease) == IV_OK);
      rlen = iv_gpu_take_report(vf, rep, sizeof rep);
      CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == 1 &&
            rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INTERNAL && rd32_le(rep + 64) == 21);
      CHECK(iv_d3d11_test_layer_desc(vf, 21, NULL, NULL, NULL, NULL, NULL) == 0);
      CHECK(iv_d3d11_test_check_invariants(vf) == 1 && iv_d3d11_test_check_context_clean(vf) == 1);
      CHECK(iv_gpu_destroy(vf) == IV_OK);
    }
  }
  {
    iv_d3d11_test_fault(F_LAYER_MAP, E_OUTOFMEMORY);
    iv_op op_lm = make_layer_render(22, 32, 32, 1, 1.0f, content, 1);
    CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_lm, 1,
                              &lease) == IV_OK);
    iv_d3d11_test_fault(0, S_OK);
    CHECK(iv_d3d11_test_fault_hits() == 1);
    CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
    rlen = iv_gpu_take_report(vg, rep, sizeof rep);
    CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == seq &&
          rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INTERNAL && rd32_le(rep + 64) == 22);
    seq += 1;
  }

  // 8. Glass inside LAYER_RENDER:
  //    (a) Positive control: frosted glass over red vs green shows each backdrop color through the glass.
  float glass_insts[2 * INST];
  fill_rect_inst(glass_insts + 0 * INST, 0, 0, 64, 64, 0.95f, 0.05f, 0.05f, 1.0f);
  fill_glass_inst(glass_insts + 1 * INST, 8, 8, 48, 48, 6.0f, -1.0f);
  iv_op op_gl_r = make_layer_render(24, 64, 64, 1, 1.0f, glass_insts, 2);
  fill_layer_quad(lquad, 0, 0, 64, 64, 24);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, lquad, 1, NULL, 0, seq, &op_gl_r, 1,
                            &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  seq += 1;
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 32, 32);
    CHECK(c[2] > c[1] + 60 && c[3] == 255);
    free(px);
  }
  fill_rect_inst(glass_insts + 0 * INST, 0, 0, 64, 64, 0.05f, 0.95f, 0.05f, 1.0f);
  iv_op op_gl_g = make_layer_render(24, 64, 64, 1, 1.0f, glass_insts, 2);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, lquad, 1, NULL, 0, seq, &op_gl_g, 1,
                            &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  seq += 1;
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 32, 32);
    CHECK(c[1] > c[2] + 60 && c[3] == 255);
    free(px);
  }
  (void)iv_gpu_take_report(vg, rep, sizeof rep);

  //    (b) Adaptive liquid glass inside LAYER_RENDER leaves surface 1's adaptive state untouched (ad_active == 0).
  //        The frame carrying the op keeps the target and redraws one corner, so its end does not sweep the
  //        adaptive slots it did not show: a slot the layer pass had activated would still be counted. The red
  //        rect outside the damage stays undrawn, which shows the frame was kept. Positive control: the exact
  //        same adaptive glass drawn directly in the scene activates ad_active > 0.
  uint64_t ad_ser_before = 0, ad_ser_after = 0, ad_ser_ctrl = 0;
  uint32_t ad_active = 99;
  CHECK(iv_d3d11_test_surface_ad_info(vg, 1, &ad_ser_before, &ad_active) == 1 && ad_active == 0);
  float ad_insts[2 * INST];
  fill_rect_inst(ad_insts + 0 * INST, 0, 0, 64, 64, 0.2f, 0.7f, 0.4f, 1.0f);
  fill_adaptive_glass_inst(ad_insts + 1 * INST, 8, 8, 48, 48, -602.0f);
  iv_op op_ad = make_layer_render(23, 64, 64, 1, 1.0f, ad_insts, 2);
  float ad_kept[2 * INST];
  fill_layer_quad(ad_kept + 0 * INST, 0, 0, 64, 64, 24);
  fill_rect_inst(ad_kept + 1 * INST, 96, 96, 16, 16, 1.0f, 0.0f, 0.0f, 1.0f);
  iv_rect ad_dmg = {0, 0, 8, 8};
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, ser, 0, ad_kept, 2, &ad_dmg, 1, seq, &op_ad, 1, &lease) ==
            IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_surface_ad_info(vg, 1, &ad_ser_after, &ad_active) == 1);
  CHECK(ad_ser_after == ad_ser_before + 1 && ad_active == 0);
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 104, 104);
    CHECK(c[2] == 0 && c[3] == 255);
    free(px);
  }
  seq += 1;
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, ad_insts, 2, NULL, 0, 0, NULL, 0, &lease) ==
            IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  CHECK(iv_d3d11_test_surface_ad_info(vg, 1, &ad_ser_ctrl, &ad_active) == 1 && ad_active > 0);
  (void)iv_gpu_take_report(vg, rep, sizeof rep);

  //    (c) Inject F_PASS_TEXTURE at every intermediate allocation (0 .. pass_tex_k - 1) on a cold 112x112
  //        LAYER_RENDER: ensure_levels allocates 5 levels and slot_fill one texture for the cache slot, so
  //        pass_tex_k must be >= 6. Even the last allocation (for the cache slot only) must fail the op with
  //        LAYER_INTERNAL and drop the layer, because later bare text in the same pass may borrow that capture
  //        as a donor.
  {
    float gl112[2 * INST];
    fill_rect_inst(gl112 + 0 * INST, 0, 0, 112, 112, 0.2f, 0.7f, 0.4f, 1.0f);
    fill_glass_inst(gl112 + 1 * INST, 12, 12, 88, 88, 6.0f, -1.0f);
    iv_op op_gl112 = make_layer_render(25, 112, 112, 1, 1.0f, gl112, 2);

    int pass_tex_k = 0;
    iv_gpu *vg_ref = NULL;
    CHECK(iv_gpu_create(&d, &vg_ref) == IV_OK && vg_ref != NULL);
    if (vg_ref) {
      CHECK(iv_gpu_bind(vg_ref, 1, GEN) == IV_OK);
      uint64_t ser_r = 0;
      (void)iv_d3d11_test_fault_calls(F_PASS_TEXTURE);
      CHECK_RET(submit_v2_frame(vg_ref, ctx, t, 1, 0, caps, &ser_r, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL,
                                0, 1, &op_gl112, 1, &lease) == IV_OK);
      pass_tex_k = iv_d3d11_test_fault_calls(F_PASS_TEXTURE);
      CHECK(pass_tex_k >= 6);
      CHECK(iv_gpu_retire(vg_ref, &lease) == IV_OK);
      CHECK(iv_gpu_destroy(vg_ref) == IV_OK);
    }

    for (int j = 0; j < pass_tex_k; j++) {
      iv_gpu *vg_req = NULL;
      CHECK(iv_gpu_create(&d, &vg_req) == IV_OK && vg_req != NULL);
      if (vg_req) {
        CHECK(iv_gpu_bind(vg_req, 1, GEN) == IV_OK);
        uint64_t ser_q = 0;
        iv_d3d11_test_fault_after(F_PASS_TEXTURE, E_OUTOFMEMORY, j);
        iv_result rc_q = submit_v2_frame(vg_req, ctx, t2, 1, 0, caps, &ser_q, 0, IV_FULL_FRAME | IV_FULL_RESOURCES,
                                         NULL, 0, NULL, 0, 1, &op_gl112, 1, &lease);
        iv_d3d11_test_fault(0, S_OK);
        CHECK_RET(rc_q == IV_OK);
        CHECK(iv_d3d11_test_fault_hits() == 1);
        CHECK(iv_gpu_retire(vg_req, &lease) == IV_OK);
        rlen = iv_gpu_take_report(vg_req, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == 1 &&
              rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INTERNAL && rd32_le(rep + 64) == 25);
        CHECK(iv_d3d11_test_layer_desc(vg_req, 25, NULL, NULL, NULL, NULL, NULL) == 0);
        CHECK(iv_d3d11_test_check_invariants(vg_req) == 1);
        CHECK(iv_d3d11_test_check_context_clean(vg_req) == 1);
        CHECK(iv_gpu_destroy(vg_req) == IV_OK);
      }
    }
  }

  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  CHECK(iv_gpu_destroy(vg) == IV_OK);

  // 9. Intermediate budget exceeded inside LAYER_RENDER -> IV_OP_FAIL_LAYER_PENDING + shared glass freed.
  iv_gpu *vg2 = NULL;
  CHECK(iv_gpu_create(&d, &vg2) == IV_OK && vg2 != NULL);
  if (vg2) {
    CHECK(iv_gpu_bind(vg2, 1, GEN) == IV_OK);
    iv_d3d11_test_set_live_bytes(vg2, 72u * 1024u);  // per ledger: the 64 KiB layer fits, glass intermediates do not
    uint64_t ser2 = 0;
    float gl128[2 * INST];
    fill_rect_inst(gl128 + 0 * INST, 0, 0, 128, 128, 0.2f, 0.7f, 0.4f, 1.0f);
    fill_glass_inst(gl128 + 1 * INST, 8, 8, 96, 96, 6.0f, -1.0f);
    iv_op op_pend = make_layer_render(26, 128, 128, 1, 1.0f, gl128, 2);
    CHECK_RET(submit_v2_frame(vg2, ctx, t, 1, 0, caps, &ser2, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                          &op_pend, 1, &lease) == IV_OK);
    CHECK(iv_gpu_retire(vg2, &lease) == IV_OK);
    rlen = iv_gpu_take_report(vg2, rep, sizeof rep);
    CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd64_le(rep + 32) == 1 &&
          rd32_le(rep + 56) == IV_OP_FAIL_LAYER_PENDING && rd32_le(rep + 64) == 26);
    CHECK(iv_d3d11_test_layer_desc(vg2, 26, NULL, NULL, NULL, NULL, NULL) == 0);
    iv_d3d11_test_stats st2 = {};
    iv_d3d11_test_stats_of(vg2, &st2);
    CHECK(st2.intermediates == 0 && iv_d3d11_test_check_invariants(vg2) == 1);
    CHECK(iv_d3d11_test_check_context_clean(vg2) == 1);
    CHECK(iv_gpu_destroy(vg2) == IV_OK);
  }
}

// Group 12: Glass capture slot isolation between scene and LAYER_RENDER (both directions).
static void test_v2_glass_slot_isolation(ID3D11Texture2D *t, ID3D11Texture2D *t2) {
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V2;
  d.capabilities = caps;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;
  iv_gpu *vg = NULL;
  CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
  if (!vg) return;
  CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);

  uint64_t ser = 0, seq = 1;
  iv_gpu_lease lease = {};

  // 0. Positive control: frosted glass over red vs green shows each backdrop color through the glass.
  float ctrl[2 * INST];
  fill_rect_inst(ctrl + 0 * INST, 0, 0, (float)W, (float)H, 0.95f, 0.05f, 0.05f, 1.0f);
  fill_glass_inst(ctrl + 1 * INST, 16, 16, 64, 64, 6.0f, -1.0f);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, ctrl, 2, NULL, 0, 0,
                            NULL, 0, &lease) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  uint8_t *px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 48, 48);
    CHECK(c[2] > c[1] + 60 && c[3] == 255);
    free(px);
  }
  fill_rect_inst(ctrl + 0 * INST, 0, 0, (float)W, (float)H, 0.05f, 0.95f, 0.05f, 1.0f);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, ctrl, 2, NULL, 0, 0, NULL, 0, &lease) ==
            IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  px = pixels(t);
  if (px) {
    const uint8_t *c = at(px, 48, 48);
    CHECK(c[1] > c[2] + 60 && c[3] == 255);
    free(px);
  }

  // 1. Scene -> LAYER_RENDER (same key: W x H, scale 1, bg (0,0,0), clear_win=1, under_n=0, unchanged cache gens):
  //    Scene uses clear_a=0.99f (opaque-ish black ground) + bare glass, populating a slot.
  //    Next frame keeps clear_a=0.99f (so moved==0 and cache gens stay equal) and runs LAYER_RENDER(30, bare glass)
  //    whose target is transparent (alpha 0). Without pre-offscreen invalidation, LAYER_RENDER hits the scene's slot
  //    and does not blur again: the blur count tells. The two captures differ only in alpha, which the frosted
  //    fill hides (glass is opaque whatever is under it, test_ground), so the pixels only say what the layer
  //    holds: the glass's own fill where the glass is, nothing beside it (the green rect below shows).
  float bare_glass[INST];
  fill_glass_inst(bare_glass, 16, 16, 64, 64, 6.0f, -1.0f);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, bare_glass, 1, NULL, 0, 0, NULL, 0, &lease,
                        0.99f) == IV_OK);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_stats st_before = {}, st_after = {};
  iv_d3d11_test_stats_of(vg, &st_before);

  iv_op op_bare = make_layer_render(30, W, H, 1, 1.0f, bare_glass, 1);
  float comp[2 * INST];
  fill_rect_inst(comp + 0 * INST, 0, 0, (float)W, (float)H, 0.0f, 1.0f, 0.0f, 1.0f);
  fill_layer_quad(comp + 1 * INST, 0, 0, (float)W, (float)H, 30);
  CHECK_RET(submit_v2_frame(vg, ctx, t2, 1, 0, caps, &ser, 0, IV_FULL_FRAME, comp, 2, NULL, 0, seq, &op_bare, 1, &lease,
                        0.99f) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_stats_of(vg, &st_after);
  CHECK(st_after.glass_blurs == st_before.glass_blurs + 1);
  px = pixels(t2);
  if (px) {
    const uint8_t *in = at(px, 48, 48), *out = at(px, 4, 4);
    printf("iv_d3d11_test: layer glass over nothing %d,%d,%d,%d, beside it %d,%d,%d,%d\n", in[2], in[1], in[0], in[3],
           out[2], out[1], out[0], out[3]);
    CHECK(in[3] == 255 && in[1] >= 40 && in[1] <= 120 && abs(in[1] - in[2]) <= 8 && abs(in[1] - in[0]) <= 8);
    CHECK(out[1] > 200 && out[2] < 40 && out[0] < 40 && out[3] == 255);
    free(px);
  }

  // 2. LAYER_RENDER -> Scene (same packet, same key & under_n=0, unchanged cache gens):
  //    LAYER_RENDER(31, bare glass) populates a slot; immediately after, Scene draws bare glass with clear_a=0.99f.
  //    Without post-offscreen invalidation, Scene hits LAYER_RENDER's slot and glass_blurs increments by 1 instead of
  //    2.
  iv_d3d11_test_stats_of(vg, &st_before);
  iv_op op_bare2 = make_layer_render(31, W, H, 1, 1.0f, bare_glass, 1);
  CHECK_RET(submit_v2_frame(vg, ctx, t2, 1, 0, caps, &ser, 0, IV_FULL_FRAME, bare_glass, 1, NULL, 0, seq, &op_bare2, 1,
                        &lease, 0.99f) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  iv_d3d11_test_stats_of(vg, &st_after);
  CHECK(st_after.glass_blurs == st_before.glass_blurs + 2);

  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  CHECK(iv_gpu_destroy(vg) == IV_OK);
}

// Regressions: same-packet sample+resize+drop, same-packet layer rewrite + glass capture invalidation,
// and target/context COM refcount restoration without calling ClearState() first.
static void test_v2_regressions(ID3D11Texture2D *t, ID3D11Texture2D *t2) {
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
  ctx->ClearState();
  ctx->Flush();
  ULONG ctx_base = refs_of(ctx), t_base = refs_of(t), t2_base = refs_of(t2);

  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V2;
  d.capabilities = caps;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;
  iv_gpu *vg = NULL;
  CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
  if (!vg) return;
  CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);

  uint64_t ser = 0, seq = 1;
  iv_gpu_lease lease = {};

  // 1. Sample layer 50 into layer 51, then resize and drop layer 50 in the SAME packet -> layer 51 keeps green.
  const char *hlsl_u = "float4 invar_frag(float2 uv) { float4 u = invar_u(0); return float4(u.r, u.g, u.b, u.a); }";
  const char *hlsl_copy = "float4 invar_frag(float2 uv) { return invar_tex0(uv); }";
  iv_op ops[6] = {};
  ops[0] = make_prog_op(1, IV_SHADER_LANG_HLSL, hlsl_u, (uint32_t)strlen(hlsl_u));
  ops[1] = make_prog_op(50, IV_SHADER_LANG_HLSL, hlsl_copy, (uint32_t)strlen(hlsl_copy));
  ops[2] = make_shader_run(1, 50, 32, 32, 0, 0, 0, 0.05f, 0.90f, 0.10f, 1.0f);
  ops[3] = make_shader_run(50, 51, 32, 32, 0, layer_tex_id(50), 0, 0, 0, 0, 0);
  ops[4] = make_shader_run(1, 50, 64, 64, 0, 0, 0, 0.10f, 0.10f, 0.95f, 1.0f);
  ops[5].kind = IV_OP_LAYER_DROP;
  ops[5].u.layer_drop.layer = 50;
  float q51[INST];
  fill_layer_quad(q51, 16, 16, 48, 48, 51);
  CHECK_RET(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, q51, 1, NULL, 0, seq,
                            ops, 6, &lease) == IV_OK);
  seq += 6;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  uint8_t *px = pixels(t);
  if (px) {
    const uint8_t *p = at(px, 40, 40);
    CHECK(p[1] > 200 && p[2] < 40 && p[0] < 50 && p[3] == 255);
    free(px);
  }

  // 2. Same-packet source layer rewrite (red -> green) under scene frosted glass -> per-layer capture slot
  //    invalidation must prevent sampling stale red; read back both frames to verify glass shows the backdrop.
  float glass_inst[2 * INST];
  fill_layer_quad(glass_inst + 0 * INST, 0, 0, 64, 64, 54);
  fill_glass_inst(glass_inst + 1 * INST, 8, 8, 48, 48, 6.0f, -1.0f);
  iv_op h5_a = make_shader_run(1, 54, 64, 64, 0, 0, 0, 0.95f, 0.05f, 0.05f, 1.0f);
  CHECK_RET(submit_v2_frame(vg, ctx, t2, 1, 0, caps, &ser, 0, IV_FULL_FRAME, glass_inst, 2, NULL, 0, seq, &h5_a, 1,
                        &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  px = pixels(t2);
  if (px) {
    const uint8_t *p = at(px, 32, 32);
    CHECK(p[2] > p[1] + 60 && p[3] == 255);
    free(px);
  }

  iv_op h5_b = make_shader_run(1, 54, 64, 64, 0, 0, 0, 0.05f, 0.95f, 0.05f, 1.0f);
  CHECK_RET(submit_v2_frame(vg, ctx, t2, 1, 0, caps, &ser, 0, IV_FULL_FRAME, glass_inst, 2, NULL, 0, seq, &h5_b, 1,
                        &lease) == IV_OK);
  seq += 1;
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
  px = pixels(t2);
  if (px) {
    const uint8_t *p = at(px, 32, 32);
    CHECK(p[1] > p[2] + 60 && p[3] == 255);
    free(px);
  }

  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  CHECK(iv_gpu_destroy(vg) == IV_OK);

  // 3. Target and context COM refcounts back to baseline WITHOUT calling ClearState() first.
  CHECK(refs_of(ctx) == ctx_base && refs_of(t) == t_base && refs_of(t2) == t2_base);
}

// Device loss detected at the tail of SHADER_RUN (after GenerateMips) and empty LAYER_RENDER (after
// ClearRenderTargetView):
// op A settles (ops_applied == 1), op B's tail check sees DXGI_ERROR_DEVICE_REMOVED, returns IV_DEVICE_LOST, and does
// not
// advance ops_applied past op A.
static void test_v2_op_tail_device_lost(ID3D11Texture2D *t) {
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V2;
  d.capabilities = caps;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;

  // 1. SHADER_RUN with mipmaps: [PROGRAM(1), SHADER_RUN(1 -> layer 60, mips)]
  {
    const char *hlsl_red = "float4 invar_frag(float2 uv) { return float4(1.0, 0.0, 0.0, 1.0); }";
    iv_op ops[2] = {};
    ops[0] = make_prog_op(1, IV_SHADER_LANG_HLSL, hlsl_red, (uint32_t)strlen(hlsl_red));
    ops[1] = make_shader_run(1, 60, 16, 16, IV_SHADER_FLAG_MIPMAPS, 0, 0, 0, 0, 0, 0);

    int rem_calls = 0;
    iv_gpu *vg_dry = NULL;
    CHECK(iv_gpu_create(&d, &vg_dry) == IV_OK && vg_dry != NULL);
    if (vg_dry) {
      CHECK(iv_gpu_bind(vg_dry, 1, GEN) == IV_OK);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      (void)iv_d3d11_test_fault_calls(F_REMOVED);
      CHECK_RET(submit_v2_frame(vg_dry, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL,
                                0, 1, ops, 2, &lease) == IV_OK);
      rem_calls = iv_d3d11_test_fault_calls(F_REMOVED);
      CHECK(rem_calls >= 3);
      CHECK(iv_gpu_retire(vg_dry, &lease) == IV_OK);
      CHECK(iv_gpu_destroy(vg_dry) == IV_OK);
    }

    if (rem_calls >= 3) {
      iv_gpu *vg_lost = NULL;
      CHECK(iv_gpu_create(&d, &vg_lost) == IV_OK && vg_lost != NULL);
      if (vg_lost) {
        CHECK(iv_gpu_bind(vg_lost, 1, GEN) == IV_OK);
        uint64_t ser = 0;
        iv_gpu_lease lease = {};
        iv_d3d11_test_fault_after(F_REMOVED, DXGI_ERROR_DEVICE_REMOVED, rem_calls - 2);
        iv_result rc = submit_v2_frame(vg_lost, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0,
                                       NULL, 0, 1, ops, 2, &lease);
        iv_d3d11_test_fault(0, S_OK);
        CHECK(rc == IV_DEVICE_LOST);
        CHECK(iv_d3d11_test_fault_hits() == 1);
        iv_d3d11_test_ops_stats st = {};
        iv_d3d11_test_ops_stats_of(vg_lost, &st);
        CHECK(st.ops_applied == 1);
        CHECK(iv_gpu_destroy(vg_lost) == IV_OK);
      }
    }
  }

  // 2. Empty LAYER_RENDER: [LAYER_DROP(61), LAYER_RENDER(61, 0 instances)]
  {
    iv_op ops[2] = {};
    ops[0].kind = IV_OP_LAYER_DROP;
    ops[0].u.layer_drop.layer = 61;
    ops[1] = make_layer_render(61, 16, 16, 1, 1.0f, NULL, 0);

    int rem_calls = 0;
    iv_gpu *vg_dry = NULL;
    CHECK(iv_gpu_create(&d, &vg_dry) == IV_OK && vg_dry != NULL);
    if (vg_dry) {
      CHECK(iv_gpu_bind(vg_dry, 1, GEN) == IV_OK);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      (void)iv_d3d11_test_fault_calls(F_REMOVED);
      CHECK_RET(submit_v2_frame(vg_dry, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL,
                                0, 1, ops, 2, &lease) == IV_OK);
      rem_calls = iv_d3d11_test_fault_calls(F_REMOVED);
      CHECK(rem_calls >= 3);
      CHECK(iv_gpu_retire(vg_dry, &lease) == IV_OK);
      CHECK(iv_gpu_destroy(vg_dry) == IV_OK);
    }

    if (rem_calls >= 3) {
      iv_gpu *vg_lost = NULL;
      CHECK(iv_gpu_create(&d, &vg_lost) == IV_OK && vg_lost != NULL);
      if (vg_lost) {
        CHECK(iv_gpu_bind(vg_lost, 1, GEN) == IV_OK);
        uint64_t ser = 0;
        iv_gpu_lease lease = {};
        iv_d3d11_test_fault_after(F_REMOVED, DXGI_ERROR_DEVICE_REMOVED, rem_calls - 2);
        iv_result rc = submit_v2_frame(vg_lost, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0,
                                       NULL, 0, 1, ops, 2, &lease);
        iv_d3d11_test_fault(0, S_OK);
        CHECK(rc == IV_DEVICE_LOST);
        CHECK(iv_d3d11_test_fault_hits() == 1);
        iv_d3d11_test_ops_stats st = {};
        iv_d3d11_test_ops_stats_of(vg_lost, &st);
        CHECK(st.ops_applied == 1);
        CHECK(iv_gpu_destroy(vg_lost) == IV_OK);
      }
    }
  }
}

static void mesh_scene_fill_cmd(float *c, int io, int ic, int bv, int t0, int t1, int bm, int sm, float alpha,
                                float s1r, float s1g, float s1b, float s1a, float s2r, float s2g, float s2b, float s2a,
                                float tr, float tg, float tb) {
  memset(c, 0, IV_MESH_CMD_FLOATS * sizeof(float));
  c[0] = (float)io;
  c[1] = (float)ic;
  c[2] = (float)bv;
  c[3] = (float)t0;
  c[4] = (float)t1;
  c[5] = (float)bm;
  c[6] = (float)sm;
  c[7] = alpha;
  c[8] = 8.0f;
  c[9] = 8.0f;
  c[10] = 1.0f / 8.0f;
  c[11] = 1.0f / 8.0f;
  c[12] = s1r;
  c[13] = s1g;
  c[14] = s1b;
  c[15] = s1a;
  c[16] = s2r;
  c[17] = s2g;
  c[18] = s2b;
  c[19] = s2a;
  c[20] = tr;
  c[21] = tg;
  c[22] = tb;
  c[23] = 0.0f;
}

static iv_op make_mesh_draw(uint32_t layer, uint32_t w, uint32_t h, uint32_t flags, const float *verts, uint32_t vc,
                            const uint32_t *indices, uint32_t ic, const float *cmds, uint32_t cc) {
  iv_op op = {};
  op.kind = IV_OP_MESH_DRAW;
  op.u.mesh_draw.layer = layer;
  op.u.mesh_draw.width = w;
  op.u.mesh_draw.height = h;
  op.u.mesh_draw.flags = flags;
  op.u.mesh_draw.vertex_count = vc;
  op.u.mesh_draw.index_count = ic;
  op.u.mesh_draw.command_count = cc;
  op.u.mesh_draw.verts = verts;
  op.u.mesh_draw.indices = indices;
  op.u.mesh_draw.cmds = cmds;
  return op;
}

static void print_d3d11_mesh_scene_line(int idx, const char *name, const uint8_t px[1024]) {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (int k = 0; k < 1024; ++k) {
    h ^= (uint64_t)px[k];
    h *= 0x100000001b3ULL;
  }
  printf("iv_d3d11_test: d3d11-mesh-scene %d %s fnv1a64=%016llx rgba=", idx, name, (unsigned long long)h);
  for (int k = 0; k < 1024; ++k) printf("%02x", px[k]);
  printf("\n");
}

static int rgba_tol2_ok(const uint8_t p[4], int er, int eg, int eb, int ea) {
  return abs((int)p[0] - er) <= 2 && abs((int)p[1] - eg) <= 2 && abs((int)p[2] - eb) <= 2 && abs((int)p[3] - ea) <= 2;
}

static int flat_rgba_tol2_ok(const uint8_t px[1024], int er, int eg, int eb, int ea) {
  for (int k = 0; k < 256; ++k) {
    if (!rgba_tol2_ok(px + k * 4, er, eg, eb, ea)) return 0;
  }
  return 1;
}

#define check_rgba_tol2(p, er, eg, eb, ea) CHECK(rgba_tol2_ok((p), (er), (eg), (eb), (ea)))
#define check_flat_rgba_tol2(px, er, eg, eb, ea) CHECK(flat_rgba_tol2_ok((px), (er), (eg), (eb), (ea)))

// MESH capability gating (SHADER|MESH draws without LAYER; ungranted MESH rejects MESH_DRAW),
// 13 scenes matching win_render_test (0-9 + 10-12 buffer grow/reuse), scene compositing a mesh target,
// index-offset discrimination, context cleanliness, and COM refcount restoration.
static void test_v2_mesh_scenes(ID3D11Texture2D *t) {
  ctx->ClearState();
  ctx->Flush();
  ULONG ctx_base = refs_of(ctx), t_base = refs_of(t);

  static const float verts[8 * 4] = {
      0.0f,  0.0f,  0.0f,  0.0f,
      16.0f, 0.0f,  1.0f,  0.0f,
      16.0f, 16.0f, 1.0f,  1.0f,
      0.0f,  16.0f, 0.0f,  1.0f,
      1.0f,  2.0f,  0.05f, 0.1f,
      15.0f, 1.0f,  0.95f, 0.05f,
      14.0f, 15.0f, 0.9f,  0.95f,
      2.0f,  14.0f, 0.1f,  0.9f,
  };
  static const uint32_t indices[12] = {0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3};

  // 1a. Service with only SHADER | MESH (no LAYER, no BACKDROP) really draws a batch and reports.
  {
    const uint32_t caps = IV_CAP_SHADER | IV_CAP_MESH;
    iv_gpu_device d = {};
    d.struct_size = sizeof d;
    d.abi_version = IV_WIRE_V2;
    d.capabilities = caps;
    d.backend = IV_GPU_D3D11;
    d.epoch = EPOCH;
    d.native.d3d11.device = dev;
    d.native.d3d11.context = ctx;
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      CHECK(iv_d3d11_test_mesh_ready(vg) == 0);
      float cmd[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(cmd, 0, 6, 0, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0.4f, 0.5f, 0.6f);
      iv_op op = make_mesh_draw(200, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            &op, 1, &lease) == IV_OK);
      CHECK(iv_d3d11_test_mesh_ready(vg) == 1);
      CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_d3d11_test_check_invariants(vg) == 1);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      uint8_t rep[IV_REPORT_MAX];
      size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
      CHECK(rlen == IV_REPORT_HEADER_BYTES && rd32_le(rep + 4) == 0 && rd64_le(rep + 32) == 1 &&
            rd64_le(rep + 48) == 0);
      uint8_t px[16 * 16 * 4];
      memset(px, 0, sizeof px);
      CHECK(iv_d3d11_test_layer_read_rgba(vg, 200, px, sizeof px) == 1024);
      check_flat_rgba_tol2(px, 51, 64, 77, 128);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }
  }

  // 1b. Service without IV_CAP_MESH rejects a packet containing IV_OP_MESH_DRAW with IV_UNSUPPORTED.
  {
    const uint32_t dev_caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
    iv_gpu_device d = {};
    d.struct_size = sizeof d;
    d.abi_version = IV_WIRE_V2;
    d.capabilities = dev_caps;
    d.backend = IV_GPU_D3D11;
    d.epoch = EPOCH;
    d.native.d3d11.device = dev;
    d.native.d3d11.context = ctx;
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      float cmd[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(cmd, 0, 6, 0, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0.4f, 0.5f, 0.6f);
      iv_op op = make_mesh_draw(200, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      // Encode with SHADER | MESH so the packet itself is well-formed on the wire; device rejects via iv_wire_decode.
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, dev_caps | IV_CAP_MESH, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL,
                            0, NULL, 0, 1, &op, 1, &lease) == IV_UNSUPPORTED);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }
  }

  // 2. 13 scenes (0-9 + 10-12 buffer grow/reuse), compositing a mesh target into a frame, and index-offset check.
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH;
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V2;
  d.capabilities = caps;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;
  iv_gpu *vg = NULL;
  CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
  if (!vg) return;
  CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);

  constexpr uint32_t sh0 = 101, sh1 = 102;
  constexpr uint32_t src_l0 = 201, src_l1 = 202, dst_base = 210, miss_l = 299;
  constexpr uint32_t grow_l = 220, io_l = 221;
  const char *src0 = "float4 invar_frag(float2 uv) { return float4(uv.x * 0.8f, uv.y * 0.8f, (1.0f - uv.x) * 0.6f, 0.8f); }";
  const char *src1 = "float4 invar_frag(float2 uv) { return float4(uv.x, 1.0f - uv.y, 0.5f, 0.25f + 0.75f * uv.y); }";

  const int s0 = (int)(IV_LAYER_TEX_BASE + src_l0);
  const int s1 = (int)(IV_LAYER_TEX_BASE + src_l1);
  const int smiss = (int)(IV_LAYER_TEX_BASE + miss_l);
  const struct {
    const char *name;
    int t0, t1, bm, sm;
    float alpha;
    float s1[4], s2[4], tint[3];
  } cases[10] = {
      {"bm0_sm0_tex0",        s0,    0,  0, 0, 0.85f, {0,0,0,0}, {0,0,0,0}, {0.9f, 0.8f, 1.0f}},
      {"bm0_sm0_dual",        s0,    s1, 0, 0, 0.9f,  {1,0,0,0}, {0,1,0,0}, {1.0f, 0.95f, 0.85f}},
      {"bm1_sm1_mul",         s0,    s1, 1, 1, 0.8f,  {0,0,1,0}, {0,0,0,0}, {0.9f, 0.85f, 0.8f}},
      {"bm2_sm0_add",         s0,    0,  2, 0, 0.7f,  {0,0,0,0}, {0,0,0,0}, {0.6f, 0.7f, 0.8f}},
      {"bm3_sm2_mask_r",      s0,    0,  3, 2, 0.9f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm4_sm2_mask_g",      s0,    0,  4, 2, 0.8f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm5_sm2_mask_b",      s0,    0,  5, 2, 0.7f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm6_sm2_mask_a",      s0,    0,  6, 2, 0.95f, {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm0_sm1_notex",       0,     0,  0, 1, 0.5f,  {0,0,0,0}, {0,0,0,0}, {0.8f, 0.4f, 0.2f}},
      {"bm0_sm1_missing_src", smiss, 0,  0, 1, 0.9f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
  };
  static const int corners[4][2] = {{0, 0}, {15, 0}, {0, 15}, {15, 15}};
  static const int want_center[10][4] = {
      {100, 94,  84,  214},
      {67,  75,  75,  151},
      {43,  53,  58,  128},
      {97,  116, 116, 255},
      {184, 64,  76,  128},
      {51,  163, 76,  128},
      {51,  64,  143, 128},
      {51,  64,  76,  194},
      {230, 178, 153, 255},
      {255, 255, 255, 255},
  };

  float cmds_10[10][2 * IV_MESH_CMD_FLOATS];
  iv_op ops_p1[14] = {};
  ops_p1[0] = make_prog_op(sh0, IV_SHADER_LANG_HLSL, src0, (uint32_t)strlen(src0));
  ops_p1[1] = make_prog_op(sh1, IV_SHADER_LANG_HLSL, src1, (uint32_t)strlen(src1));
  ops_p1[2] = make_shader_run(sh0, src_l0, 16, 16, 0, 0, 0, 0, 0, 0, 0);
  ops_p1[3] = make_shader_run(sh1, src_l1, 16, 16, 0, 0, 0, 0, 0, 0, 0);
  for (int ci = 0; ci < 10; ++ci) {
    mesh_scene_fill_cmd(cmds_10[ci], 0, 6, 0, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0.4f, 0.5f, 0.6f);
    mesh_scene_fill_cmd(cmds_10[ci] + IV_MESH_CMD_FLOATS, 6, 6, 4, cases[ci].t0, cases[ci].t1, cases[ci].bm,
                        cases[ci].sm, cases[ci].alpha, cases[ci].s1[0], cases[ci].s1[1], cases[ci].s1[2],
                        cases[ci].s1[3], cases[ci].s2[0], cases[ci].s2[1], cases[ci].s2[2], cases[ci].s2[3],
                        cases[ci].tint[0], cases[ci].tint[1], cases[ci].tint[2]);
    ops_p1[4 + ci] =
        make_mesh_draw(dst_base + (uint32_t)ci, 16, 16, IV_MESH_FLAG_CLEAR, verts, 8, indices, 12, cmds_10[ci], 2);
  }

  uint64_t ser = 0, seq = 1;
  iv_gpu_lease lease = {};
  uint8_t rep[IV_REPORT_MAX];
  // Also composite scene 1's mesh target 1:1 into `t` in a subsequent frame.
  CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, seq,
                        ops_p1, 14, &lease) == IV_OK);
  seq += 14;
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  CHECK(iv_gpu_retire(vg, &lease) == IV_OK);

  size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
  CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 && rd64_le(rep + 32) == 14 &&
        rd64_le(rep + 48) == 1);
  if (rlen >= IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES) {
    CHECK(rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INPUT_MISSING && rd32_le(rep + 60) == 14 &&
          rd32_le(rep + 64) == dst_base + 9 && rd32_le(rep + 68) == 0);
  }

  uint8_t px[16 * 16 * 4];
  for (int ci = 0; ci < 10; ++ci) {
    memset(px, 0, sizeof px);
    size_t nb = iv_d3d11_test_layer_read_rgba(vg, dst_base + (uint32_t)ci, px, sizeof px);
    CHECK(nb == 1024);
    if (nb == 1024) {
      print_d3d11_mesh_scene_line(ci, cases[ci].name, px);
      for (int c = 0; c < 4; ++c) {
        const uint8_t *p = px + (corners[c][1] * 16 + corners[c][0]) * 4;
        check_rgba_tol2(p, 51, 64, 77, 128);
      }
      const uint8_t *center = px + (8 * 16 + 8) * 4;
      check_rgba_tol2(center, want_center[ci][0], want_center[ci][1], want_center[ci][2], want_center[ci][3]);
    }
  }

  // Scenes 10-12: dynamic VB/IB growth (> 65536 VB bytes, > 32768 IB bytes) and reuse.
  {
    float quad_cmd[IV_MESH_CMD_FLOATS];
    mesh_scene_fill_cmd(quad_cmd, 0, 6, 0, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0.4f, 0.5f, 0.6f);
    iv_op op10 = make_mesh_draw(grow_l, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, quad_cmd, 1);
    CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op10, 1, &lease) ==
          IV_OK);
    seq += 1;
    CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
    CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
    memset(px, 0, sizeof px);
    CHECK(iv_d3d11_test_layer_read_rgba(vg, grow_l, px, sizeof px) == 1024);
    print_d3d11_mesh_scene_line(10, "grow_small_a", px);
    check_flat_rgba_tol2(px, 51, 64, 77, 128);

    const uint32_t grid = 72;
    const uint32_t n_gv = (grid + 1) * (grid + 1);
    const uint32_t n_gi = grid * grid * 6;
    float *gverts = (float *)malloc((size_t)n_gv * 4 * sizeof(float));
    uint32_t *gidx = (uint32_t *)malloc((size_t)n_gi * sizeof(uint32_t));
    CHECK(gverts != NULL && gidx != NULL);
    if (gverts && gidx) {
      for (uint32_t gy = 0; gy <= grid; ++gy) {
        for (uint32_t gx = 0; gx <= grid; ++gx) {
          uint32_t vi = gy * (grid + 1) + gx;
          float u = (float)gx / (float)grid;
          float v = (float)gy / (float)grid;
          gverts[vi * 4 + 0] = u * 16.0f;
          gverts[vi * 4 + 1] = v * 16.0f;
          gverts[vi * 4 + 2] = u;
          gverts[vi * 4 + 3] = v;
        }
      }
      uint32_t ii = 0;
      for (uint32_t gy = 0; gy < grid; ++gy) {
        for (uint32_t gx = 0; gx < grid; ++gx) {
          uint32_t v00 = gy * (grid + 1) + gx;
          uint32_t v10 = v00 + 1;
          uint32_t v01 = v00 + (grid + 1);
          uint32_t v11 = v01 + 1;
          gidx[ii++] = v00;
          gidx[ii++] = v10;
          gidx[ii++] = v11;
          gidx[ii++] = v00;
          gidx[ii++] = v11;
          gidx[ii++] = v01;
        }
      }
      float large_cmd[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(large_cmd, 0, (int)n_gi, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.8f, 0.4f, 0.2f);
      iv_op op11 = make_mesh_draw(grow_l, 16, 16, IV_MESH_FLAG_CLEAR, gverts, n_gv, gidx, n_gi, large_cmd, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op11, 1, &lease) ==
            IV_OK);
      seq += 1;
      CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      memset(px, 0, sizeof px);
      CHECK(iv_d3d11_test_layer_read_rgba(vg, grow_l, px, sizeof px) == 1024);
      print_d3d11_mesh_scene_line(11, "grow_large", px);
      check_flat_rgba_tol2(px, 204, 102, 51, 255);
    }
    free(gverts);
    free(gidx);

    iv_op op12 = make_mesh_draw(grow_l, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, quad_cmd, 1);
    CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op12, 1, &lease) ==
          IV_OK);
    seq += 1;
    CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
    CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
    memset(px, 0, sizeof px);
    CHECK(iv_d3d11_test_layer_read_rgba(vg, grow_l, px, sizeof px) == 1024);
    print_d3d11_mesh_scene_line(12, "grow_small_b", px);
    check_flat_rgba_tol2(px, 51, 64, 77, 128);
  }

  // Frame compositing scene 1's mesh target 1:1 into `t` (opaque black ground -> premul RGB unchanged, A=255).
  {
    float lquad[INST];
    fill_layer_quad(lquad, 0, 0, 16, 16, dst_base + 1);
    CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, lquad, 1, NULL, 0, 0, NULL, 0, &lease) ==
          IV_OK);
    CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
    CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
    uint8_t *fpx = pixels(t);
    if (fpx) {
      const uint8_t *c0 = at(fpx, 0, 0);
      CHECK(abs((int)c0[2] - 51) <= 2 && abs((int)c0[1] - 64) <= 2 && abs((int)c0[0] - 77) <= 2 && c0[3] == 255);
      const uint8_t *cm = at(fpx, 8, 8);
      CHECK(abs((int)cm[2] - 67) <= 2 && abs((int)cm[1] - 75) <= 2 && abs((int)cm[0] - 75) <= 2 && cm[3] == 255);
      free(fpx);
    }
  }

  // Index-offset discrimination: indices[0..5] = full quad (0..3), indices[6..11] = inset quad (4..7).
  // Cmd 1 uses io=6, ic=6, bv=0; if DrawIndexed ignored io (passed 0), corners would be overwritten by cmd 1.
  {
    static const uint32_t io_indices[12] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    float io_cmds[2 * IV_MESH_CMD_FLOATS];
    mesh_scene_fill_cmd(io_cmds, 0, 6, 0, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0.4f, 0.5f, 0.6f);
    mesh_scene_fill_cmd(io_cmds + IV_MESH_CMD_FLOATS, 6, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.8f, 0.2f,
                        0.1f);
    iv_op op_io = make_mesh_draw(io_l, 16, 16, IV_MESH_FLAG_CLEAR, verts, 8, io_indices, 12, io_cmds, 2);
    CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_io, 1, &lease) ==
          IV_OK);
    seq += 1;
    CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
    CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
    memset(px, 0, sizeof px);
    CHECK(iv_d3d11_test_layer_read_rgba(vg, io_l, px, sizeof px) == 1024);
    for (int c = 0; c < 4; ++c) {
      const uint8_t *p = px + (corners[c][1] * 16 + corners[c][0]) * 4;
      check_rgba_tol2(p, 51, 64, 77, 128);
    }
    const uint8_t *center = px + (8 * 16 + 8) * 4;
    check_rgba_tol2(center, 204, 51, 26, 255);
  }

  CHECK(iv_d3d11_test_check_invariants(vg) == 1);
  CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
  CHECK(iv_gpu_destroy(vg) == IV_OK);
  ctx->ClearState();
  ctx->Flush();
  CHECK(refs_of(ctx) == ctx_base && refs_of(t) == t_base);
}

// MESH_DRAW rules and failure matrix: same-packet LAYER_RENDER->MESH_DRAW, clear rules (with poison),
// target rebuild vs reuse (f16/mips/size/same), full failure table (limit, budget, layer_make 3 faults,
// target & input pending, missing t1 vs t1=0, pipeline fault + negative cache, VB/IB reserve/map faults +
// grow vs reuse + same-service recovery, device-lost at every fault point + tail device-lost), batch shapes
// (64 cmds, 2 MiB VB & IB grow + reuse), per-op commit with additive replay dedup & cross-surface visibility,
// in-flight lease target replacement with multi-command shared input, context unbound check, and glass capture
// slot invalidation on MESH_DRAW.
static void test_v2_mesh_rules(ID3D11Texture2D *t, ID3D11Texture2D *t2) {
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH;
  ctx->ClearState();
  ctx->Flush();
  ULONG ctx_base = refs_of(ctx), t_base = refs_of(t), t2_base = refs_of(t2);

  static const float verts[8 * 4] = {
      0.0f,  0.0f,  0.0f,  0.0f,
      16.0f, 0.0f,  1.0f,  0.0f,
      16.0f, 16.0f, 1.0f,  1.0f,
      0.0f,  16.0f, 0.0f,  1.0f,
      4.0f,  4.0f,  0.25f, 0.25f,
      12.0f, 4.0f,  0.75f, 0.25f,
      12.0f, 12.0f, 0.75f, 0.75f,
      4.0f,  12.0f, 0.25f, 0.75f,
  };
  static const uint32_t indices[12] = {0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3};

  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V2;
  d.capabilities = caps;
  d.backend = IV_GPU_D3D11;
  d.epoch = EPOCH;
  d.native.d3d11.device = dev;
  d.native.d3d11.context = ctx;

  // --- Same-packet LAYER_RENDER->MESH_DRAW, clear rules, rebuild vs reuse, t1 missing vs 0, glass invalidation ---
  {
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (!vg) return;
    CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
    uint64_t ser = 0, seq = 1;
    iv_gpu_lease lease = {};
    uint8_t rep[IV_REPORT_MAX];
    uint8_t px[16 * 16 * 4];

    // Same-packet LAYER_RENDER -> MESH_DRAW: layer 301 drawn by LAYER_RENDER, sampled by MESH_DRAW into 302.
    {
      float lr_inst[INST];
      fill_rect_inst(lr_inst, 0, 0, 16, 16, 0.0f, 1.0f, 0.0f, 1.0f);
      float cmd[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(cmd, 0, 6, 0, (int)(IV_LAYER_TEX_BASE + 301), 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f,
                          1.0f, 1.0f);
      iv_op ops[2] = {
          make_layer_render(301, 16, 16, 1, 1.0f, lr_inst, 1),
          make_mesh_draw(302, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1),
      };
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, seq,
                            ops, 2, &lease) == IV_OK);
      seq += 2;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
      CHECK(rlen == IV_REPORT_HEADER_BYTES && rd32_le(rep + 4) == 0 && rd64_le(rep + 32) == 2 &&
            rd64_le(rep + 48) == 0);
      memset(px, 0, sizeof px);
      CHECK(iv_d3d11_test_layer_read_rgba(vg, 302, px, sizeof px) == 1024);
      check_flat_rgba_tol2(px, 0, 255, 0, 255);
      CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
    }

    // Clear rules: reuse without CLEAR preserves; reuse with CLEAR clears; fresh without CLEAR clears poisoned dst.
    {
      float cmd_red[IV_MESH_CMD_FLOATS], cmd_blue[IV_MESH_CMD_FLOATS], cmd_green[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(cmd_red, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f, 0.0f, 0.0f);
      mesh_scene_fill_cmd(cmd_blue, 6, 6, 4, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.0f, 0.0f, 1.0f);
      mesh_scene_fill_cmd(cmd_green, 6, 6, 4, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.0f, 1.0f, 0.0f);

      iv_op op_init = make_mesh_draw(310, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd_red, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_init, 1,
                            &lease) == IV_OK);
      seq += 1;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);

      // Reuse without CLEAR -> corner keeps red, center becomes blue.
      iv_op op_noclear = make_mesh_draw(310, 16, 16, 0, verts, 8, indices, 12, cmd_blue, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_noclear, 1,
                            &lease) == IV_OK);
      seq += 1;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      memset(px, 0, sizeof px);
      CHECK(iv_d3d11_test_layer_read_rgba(vg, 310, px, sizeof px) == 1024);
      check_rgba_tol2(px, 255, 0, 0, 255);
      check_rgba_tol2(px + (8 * 16 + 8) * 4, 0, 0, 255, 255);

      // Reuse with CLEAR -> corner cleared to transparent, center green.
      iv_op op_clear = make_mesh_draw(310, 16, 16, IV_MESH_FLAG_CLEAR, verts, 8, indices, 12, cmd_green, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_clear, 1,
                            &lease) == IV_OK);
      seq += 1;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      memset(px, 0, sizeof px);
      CHECK(iv_d3d11_test_layer_read_rgba(vg, 310, px, sizeof px) == 1024);
      check_rgba_tol2(px, 0, 0, 0, 0);
      check_rgba_tol2(px + (8 * 16 + 8) * 4, 0, 255, 0, 255);

      // Fresh target without CLEAR + poisoned magenta -> must still clear to transparent at corner.
      iv_d3d11_test_poison_next_mesh_dst();
      iv_op op_fresh = make_mesh_draw(311, 16, 16, 0, verts, 8, indices, 12, cmd_green, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_fresh, 1,
                            &lease) == IV_OK);
      seq += 1;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      memset(px, 0, sizeof px);
      CHECK(iv_d3d11_test_layer_read_rgba(vg, 311, px, sizeof px) == 1024);
      check_rgba_tol2(px, 0, 0, 0, 0);
      check_rgba_tol2(px + (8 * 16 + 8) * 4, 0, 255, 0, 255);
      (void)iv_gpu_take_report(vg, rep, sizeof rep);
    }

    // Target rebuild vs reuse: f16, mipmapped, size mismatch rebuilt; matching BGRA8 non-mip reused.
    {
      const char *hlsl_red = "float4 invar_frag(float2 uv) { return float4(1.0, 0.0, 0.0, 1.0); }";
      iv_op prep[3] = {
          make_prog_op(301, IV_SHADER_LANG_HLSL, hlsl_red, (uint32_t)strlen(hlsl_red)),
          make_shader_run(301, 320, 16, 16, IV_SHADER_FLAG_FLOAT16, 0, 0, 0, 0, 0, 0),
          make_shader_run(301, 321, 16, 16, IV_SHADER_FLAG_MIPMAPS, 0, 0, 0, 0, 0, 0),
      };
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, prep, 3, &lease) ==
            IV_OK);
      seq += 3;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);

      uint32_t w = 0, h = 0, mips = 0, fmt = 0;
      size_t bytes = 0;
      CHECK(iv_d3d11_test_layer_desc(vg, 320, &w, &h, &mips, &fmt, &bytes) == 1 &&
            fmt == (uint32_t)DXGI_FORMAT_R16G16B16A16_FLOAT && mips == 1);
      CHECK(iv_d3d11_test_layer_desc(vg, 321, &w, &h, &mips, &fmt, &bytes) == 1 &&
            fmt == (uint32_t)DXGI_FORMAT_B8G8R8A8_UNORM && mips > 1);
      uintptr_t id_f16 = iv_d3d11_test_layer_ident(vg, 320);
      uintptr_t id_mip = iv_d3d11_test_layer_ident(vg, 321);
      CHECK(id_f16 != 0 && id_mip != 0);

      float cmd_g[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(cmd_g, 6, 6, 4, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.0f, 1.0f, 0.0f);
      iv_op reb[3] = {
          make_mesh_draw(320, 16, 16, 0, verts, 8, indices, 12, cmd_g, 1),
          make_mesh_draw(321, 16, 16, 0, verts, 8, indices, 12, cmd_g, 1),
          make_mesh_draw(322, 32, 16, IV_MESH_FLAG_CLEAR, verts, 8, indices, 12, cmd_g, 1),
      };
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, reb, 3, &lease) ==
            IV_OK);
      seq += 3;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);

      CHECK(iv_d3d11_test_layer_desc(vg, 320, &w, &h, &mips, &fmt, &bytes) == 1 && w == 16 && h == 16 && mips == 1 &&
            fmt == (uint32_t)DXGI_FORMAT_B8G8R8A8_UNORM && bytes == 1024);
      CHECK(iv_d3d11_test_layer_ident(vg, 320) != id_f16);
      CHECK(iv_d3d11_test_layer_desc(vg, 321, &w, &h, &mips, &fmt, &bytes) == 1 && w == 16 && h == 16 && mips == 1 &&
            fmt == (uint32_t)DXGI_FORMAT_B8G8R8A8_UNORM && bytes == 1024);
      CHECK(iv_d3d11_test_layer_ident(vg, 321) != id_mip);
      uintptr_t id_sz = iv_d3d11_test_layer_ident(vg, 322);
      CHECK(id_sz != 0);

      // Resize 322 (32x16 -> 16x16) -> rebuilt (new texture object).
      iv_op op_sz = make_mesh_draw(322, 16, 16, 0, verts, 8, indices, 12, cmd_g, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_sz, 1, &lease) ==
            IV_OK);
      seq += 1;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      CHECK(iv_d3d11_test_layer_desc(vg, 322, &w, &h, &mips, &fmt, &bytes) == 1 && w == 16 && h == 16 && mips == 1 &&
            fmt == (uint32_t)DXGI_FORMAT_B8G8R8A8_UNORM && bytes == 1024);
      uintptr_t id_same = iv_d3d11_test_layer_ident(vg, 322);
      CHECK(id_same != 0 && id_same != id_sz);

      // Same spec (16x16 BGRA8 non-mip) -> reused (same texture object).
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_sz, 1, &lease) ==
            IV_OK);
      seq += 1;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      CHECK(iv_d3d11_test_layer_ident(vg, 322) == id_same);
      (void)iv_gpu_take_report(vg, rep, sizeof rep);
    }

    // Missing t1 with selector enabled -> soft fail; t1 = 0 with selector enabled -> no fail.
    {
      float cmd_miss_t1[IV_MESH_CMD_FLOATS], cmd_zero_t1[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(cmd_miss_t1, 0, 6, 0, 0, (int)(IV_LAYER_TEX_BASE + 999), 0, 0, 1.0f, 1, 0, 0, 0, 0, 0, 0, 0,
                          1.0f, 1.0f, 1.0f);
      mesh_scene_fill_cmd(cmd_zero_t1, 0, 6, 0, 0, 0, 0, 0, 1.0f, 1, 0, 0, 0, 0, 0, 0, 0, 1.0f, 1.0f, 1.0f);
      iv_op ops[2] = {
          make_mesh_draw(343, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd_miss_t1, 1),
          make_mesh_draw(344, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd_zero_t1, 1),
      };
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, ops, 2, &lease) ==
            IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
      CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
            rd64_le(rep + 32) == seq + 1);
      if (rlen >= IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES) {
        CHECK(rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INPUT_MISSING && rd32_le(rep + 60) == (uint32_t)seq &&
              rd32_le(rep + 64) == 343 && rd32_le(rep + 68) == 0);
      }
      CHECK(iv_d3d11_test_layer_desc(vg, 343, NULL, NULL, NULL, NULL, NULL) == 1);
      CHECK(iv_d3d11_test_layer_desc(vg, 344, NULL, NULL, NULL, NULL, NULL) == 1);
      seq += 2;
    }

    // Glass capture slot invalidation on MESH_DRAW.
    {
      float cmd_r[IV_MESH_CMD_FLOATS], cmd_g[IV_MESH_CMD_FLOATS];
      float v64[4 * 4] = {0, 0, 0, 0, 64, 0, 1, 0, 64, 64, 1, 1, 0, 64, 0, 1};
      mesh_scene_fill_cmd(cmd_r, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.95f, 0.05f, 0.05f);
      cmd_r[8] = 32.0f; cmd_r[9] = 32.0f; cmd_r[10] = 1.0f / 32.0f; cmd_r[11] = 1.0f / 32.0f;
      mesh_scene_fill_cmd(cmd_g, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.05f, 0.95f, 0.05f);
      cmd_g[8] = 32.0f; cmd_g[9] = 32.0f; cmd_g[10] = 1.0f / 32.0f; cmd_g[11] = 1.0f / 32.0f;

      float glass_inst[2 * INST];
      fill_layer_quad(glass_inst + 0 * INST, 0, 0, 64, 64, 370);
      fill_glass_inst(glass_inst + 1 * INST, 8, 8, 48, 48, 6.0f, -1.0f);

      iv_op op_r = make_mesh_draw(370, 64, 64, IV_MESH_FLAG_CLEAR, v64, 4, indices, 6, cmd_r, 1);
      CHECK(submit_v2_frame(vg, ctx, t2, 1, 0, caps, &ser, 0, IV_FULL_FRAME, glass_inst, 2, NULL, 0, seq, &op_r, 1,
                            &lease) == IV_OK);
      seq += 1;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      uint8_t *fpx = pixels(t2);
      if (fpx) {
        const uint8_t *p = at(fpx, 32, 32);
        CHECK(p[2] > p[1] + 60 && p[3] == 255);
        free(fpx);
      }

      iv_op op_g = make_mesh_draw(370, 64, 64, IV_MESH_FLAG_CLEAR, v64, 4, indices, 6, cmd_g, 1);
      CHECK(submit_v2_frame(vg, ctx, t2, 1, 0, caps, &ser, 0, IV_FULL_FRAME, glass_inst, 2, NULL, 0, seq, &op_g, 1,
                            &lease) == IV_OK);
      seq += 1;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      fpx = pixels(t2);
      if (fpx) {
        const uint8_t *p = at(fpx, 32, 32);
        CHECK(p[1] > p[2] + 60 && p[3] == 255);
        free(fpx);
      }
      (void)iv_gpu_take_report(vg, rep, sizeof rep);
    }

    CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
    CHECK(iv_gpu_destroy(vg) == IV_OK);
  }

  // --- Layer table full -> LAYER_LIMIT (existing layers kept; existing ID rebuild still succeeds) ---
  {
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      iv_d3d11_test_fill_layers(vg, IV_MAX_LAYERS);
      float cmd[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(cmd, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.5f, 0.5f, 0.5f);
      iv_op ops[2] = {
          make_mesh_draw(300, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1),
          make_mesh_draw(1, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1),
      };
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      uint8_t rep[IV_REPORT_MAX];
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            ops, 2, &lease) == IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
      CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
            rd64_le(rep + 32) == 2 && rd32_le(rep + 56) == IV_OP_FAIL_LAYER_LIMIT && rd32_le(rep + 60) == 1 &&
            rd32_le(rep + 64) == 300 && rd32_le(rep + 68) == 0);
      iv_d3d11_test_ops_stats ost = {};
      iv_d3d11_test_ops_stats_of(vg, &ost);
      CHECK(ost.n_layers == IV_MAX_LAYERS);
      uint32_t w = 0, h = 0;
      CHECK(iv_d3d11_test_layer_desc(vg, 1, &w, &h, NULL, NULL, NULL) == 1 && w == 16 && h == 16);
      CHECK(iv_d3d11_test_layer_desc(vg, 300, NULL, NULL, NULL, NULL, NULL) == 0);
      CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }
  }

  // --- live_bytes exceeded -> LAYER_BUDGET & old target dropped ---
  {
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      float cmd[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(cmd, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.5f, 0.5f, 0.5f);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      uint8_t rep[IV_REPORT_MAX];
      iv_op op1 = make_mesh_draw(330, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            &op1, 1, &lease) == IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      (void)iv_gpu_take_report(vg, rep, sizeof rep);

      iv_d3d11_test_set_live_bytes(vg, 2048);
      iv_op op2 = make_mesh_draw(330, 32, 32, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 2, &op2, 1, &lease) ==
            IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
      CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
            rd64_le(rep + 32) == 2 && rd32_le(rep + 56) == IV_OP_FAIL_LAYER_BUDGET && rd32_le(rep + 64) == 330 &&
            rd32_le(rep + 68) == 0);
      CHECK(iv_d3d11_test_layer_desc(vg, 330, NULL, NULL, NULL, NULL, NULL) == 0);
      CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }
  }

  // --- layer_make 3 fault points (E_OUTOFMEMORY -> LAYER_INTERNAL, DEVICE_REMOVED -> IV_DEVICE_LOST) ---
  {
    const int lm_faults[3] = {F_LAYER_TEX, F_LAYER_RTV, F_LAYER_SRV};
    float cmd[IV_MESH_CMD_FLOATS];
    mesh_scene_fill_cmd(cmd, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.5f, 0.5f, 0.5f);
    for (int fi = 0; fi < 3; ++fi) {
      // Transient OOM
      iv_gpu *vg = NULL;
      CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
      if (vg) {
        CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
        uint64_t ser = 0;
        iv_gpu_lease lease = {};
        uint8_t rep[IV_REPORT_MAX];
        iv_op op1 = make_mesh_draw(331, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                              &op1, 1, &lease) == IV_OK);
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
        (void)iv_gpu_take_report(vg, rep, sizeof rep);

        iv_op op2 = make_mesh_draw(331, 32, 32, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);
        iv_d3d11_test_fault(lm_faults[fi], E_OUTOFMEMORY);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 2, &op2, 1, &lease) ==
              IV_OK);
        iv_d3d11_test_fault(0, S_OK);
        CHECK(iv_d3d11_test_fault_hits() == 1);
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
        size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
              rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INTERNAL && rd32_le(rep + 64) == 331);
        CHECK(iv_d3d11_test_layer_desc(vg, 331, NULL, NULL, NULL, NULL, NULL) == 0);
        CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
        CHECK(iv_gpu_destroy(vg) == IV_OK);
      }
      // Device lost
      vg = NULL;
      CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
      if (vg) {
        CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
        uint64_t ser = 0;
        iv_gpu_lease lease = {};
        iv_op op1 = make_mesh_draw(331, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);
        iv_d3d11_test_fault(lm_faults[fi], DXGI_ERROR_DEVICE_REMOVED);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                              &op1, 1, &lease) == IV_DEVICE_LOST);
        iv_d3d11_test_fault(0, S_OK);
        CHECK(iv_d3d11_test_fault_hits() == 1);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 0,
                              NULL, 0, &lease) == IV_DEVICE_LOST);
        CHECK(iv_gpu_destroy(vg) == IV_OK);
      }
    }
  }

  // --- Target pending budget exceeded & input pending budget exceeded -> LAYER_PENDING ---
  {
    float cmd[IV_MESH_CMD_FLOATS];
    mesh_scene_fill_cmd(cmd, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.5f, 0.5f, 0.5f);
    // Existing same-spec 64x64 target (16384B), unleased, live_bytes lowered to 8192 -> target lease exceeds pending budget.
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      uint8_t rep[IV_REPORT_MAX];
      iv_op op1 = make_mesh_draw(340, 64, 64, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            &op1, 1, &lease) == IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      (void)iv_gpu_take_report(vg, rep, sizeof rep);

      iv_d3d11_test_set_live_bytes(vg, 8192);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 2, &op1, 1, &lease) ==
            IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
      CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
            rd32_le(rep + 56) == IV_OP_FAIL_LAYER_PENDING && rd32_le(rep + 64) == 340);
      CHECK(iv_d3d11_test_layer_desc(vg, 340, NULL, NULL, NULL, NULL, NULL) == 0);
      CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }

    // Target 341 (16x16 = 1024B) fits pending, input 342 (64x64 = 16384B, not in scene) exceeds live_bytes 4096.
    vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      uint8_t rep[IV_REPORT_MAX];
      iv_op setup[2] = {
          make_mesh_draw(341, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1),
          make_mesh_draw(342, 64, 64, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1),
      };
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            setup, 2, &lease) == IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      (void)iv_gpu_take_report(vg, rep, sizeof rep);

      iv_d3d11_test_set_live_bytes(vg, 4096);
      float cmd_in[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(cmd_in, 0, 6, 0, (int)(IV_LAYER_TEX_BASE + 342), 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f,
                          1.0f, 1.0f);
      iv_op op_in = make_mesh_draw(341, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd_in, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 3, &op_in, 1, &lease) ==
            IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
      CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
            rd32_le(rep + 56) == IV_OP_FAIL_LAYER_PENDING && rd32_le(rep + 64) == 341);
      CHECK(iv_d3d11_test_layer_desc(vg, 341, NULL, NULL, NULL, NULL, NULL) == 0);
      CHECK(iv_d3d11_test_layer_desc(vg, 342, NULL, NULL, NULL, NULL, NULL) == 1);
      CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }
  }

  // --- Pipeline fault + negative cache + pipeline device lost ---
  {
    float cmd[IV_MESH_CMD_FLOATS];
    mesh_scene_fill_cmd(cmd, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.5f, 0.5f, 0.5f);
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      uint8_t rep[IV_REPORT_MAX];
      iv_op pre = make_layer_render(345, 16, 16, 1, 1.0f, NULL, 0);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            &pre, 1, &lease) == IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      (void)iv_gpu_take_report(vg, rep, sizeof rep);

      (void)iv_d3d11_test_fault_calls(F_MESH_PIPE);
      iv_d3d11_test_fault(F_MESH_PIPE, E_FAIL);
      iv_op ops[2] = {
          make_mesh_draw(345, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1),
          make_mesh_draw(346, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1),
      };
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 2, ops, 2, &lease) ==
            IV_OK);
      iv_d3d11_test_fault(0, S_OK);
      CHECK(iv_d3d11_test_fault_hits() == 1);
      CHECK(iv_d3d11_test_fault_calls(F_MESH_PIPE) == 1);
      CHECK(iv_d3d11_test_mesh_ready(vg) == -1);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
      CHECK(rlen == IV_REPORT_HEADER_BYTES + 2 * IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 2 &&
            rd64_le(rep + 32) == 3);
      CHECK(rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INTERNAL && rd32_le(rep + 64) == 345);
      CHECK(rd32_le(rep + 72) == IV_OP_FAIL_LAYER_INTERNAL && rd32_le(rep + 80) == 346);
      CHECK(iv_d3d11_test_layer_desc(vg, 345, NULL, NULL, NULL, NULL, NULL) == 0);
      CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }

    // Pipeline device lost
    vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      iv_op op = make_mesh_draw(345, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);
      iv_d3d11_test_fault(F_MESH_PIPE, DXGI_ERROR_DEVICE_REMOVED);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            &op, 1, &lease) == IV_DEVICE_LOST);
      iv_d3d11_test_fault(0, S_OK);
      CHECK(iv_d3d11_test_fault_hits() == 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 0,
                            NULL, 0, &lease) == IV_DEVICE_LOST);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }
  }

  // --- VB/IB CreateBuffer & Map faults (skip 0/1, grow vs reuse, same-service recovery, device lost) ---
  {
    float cmd[IV_MESH_CMD_FLOATS];
    mesh_scene_fill_cmd(cmd, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.5f, 0.5f, 0.5f);
    iv_op op_sm = make_mesh_draw(347, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);

    // OOM on F_MESH_BUF skip=0 (VB), skip=1 (IB); F_MESH_MAP skip=0 (VB), skip=1 (IB).
    const struct {
      int at;
      int skip;
    } buf_cases[4] = {
        {F_MESH_BUF, 0},
        {F_MESH_BUF, 1},
        {F_MESH_MAP, 0},
        {F_MESH_MAP, 1},
    };
    for (int ci = 0; ci < 4; ++ci) {
      // OOM -> LAYER_INTERNAL
      iv_gpu *vg = NULL;
      CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
      if (vg) {
        CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
        uint64_t ser = 0;
        iv_gpu_lease lease = {};
        uint8_t rep[IV_REPORT_MAX];
        iv_d3d11_test_fault_after(buf_cases[ci].at, E_OUTOFMEMORY, buf_cases[ci].skip);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                              &op_sm, 1, &lease) == IV_OK);
        iv_d3d11_test_fault(0, S_OK);
        CHECK(iv_d3d11_test_fault_hits() == 1);
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
        size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
              rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INTERNAL && rd32_le(rep + 64) == 347);
        CHECK(iv_d3d11_test_layer_desc(vg, 347, NULL, NULL, NULL, NULL, NULL) == 0);
        CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
        CHECK(iv_gpu_destroy(vg) == IV_OK);
      }
      // Device lost -> IV_DEVICE_LOST
      vg = NULL;
      CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
      if (vg) {
        CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
        uint64_t ser = 0;
        iv_gpu_lease lease = {};
        iv_d3d11_test_fault_after(buf_cases[ci].at, DXGI_ERROR_DEVICE_REMOVED, buf_cases[ci].skip);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                              &op_sm, 1, &lease) == IV_DEVICE_LOST);
        iv_d3d11_test_fault(0, S_OK);
        CHECK(iv_d3d11_test_fault_hits() == 1);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 0,
                              NULL, 0, &lease) == IV_DEVICE_LOST);
        CHECK(iv_gpu_destroy(vg) == IV_OK);
      }
    }

    // Separate reuse (0 F_MESH_BUF calls) vs grow (1 F_MESH_BUF call on VB grow).
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            &op_sm, 1, &lease) == IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);

      // Reuse: must NOT hit F_MESH_BUF.
      (void)iv_d3d11_test_fault_calls(F_MESH_BUF);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 2, &op_sm, 1, &lease) ==
            IV_OK);
      CHECK(iv_d3d11_test_fault_calls(F_MESH_BUF) == 0);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);

      // Grow VB (> 65536 bytes): must hit F_MESH_BUF once.
      const uint32_t vc_grow = 4200;  // 67200 bytes > 65536
      float *gv = (float *)calloc((size_t)vc_grow * 4, sizeof(float));
      CHECK(gv != NULL);
      if (gv) {
        memcpy(gv, verts, 16 * sizeof(float));
        iv_op op_grow = make_mesh_draw(347, 16, 16, IV_MESH_FLAG_CLEAR, gv, vc_grow, indices, 6, cmd, 1);
        iv_d3d11_test_fault(F_MESH_BUF, E_OUTOFMEMORY);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 3, &op_grow, 1,
                              &lease) == IV_OK);
        iv_d3d11_test_fault(0, S_OK);
        CHECK(iv_d3d11_test_fault_hits() == 1);
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
        size_t vb_cap = 999;
        uintptr_t vb_id = 1;
        iv_d3d11_test_mesh_buf_info(vg, &vb_id, &vb_cap, NULL, NULL);
        CHECK(vb_id == 0 && vb_cap == 0);
        free(gv);

        // Same service recovers after VB grow failure: next small MESH_DRAW succeeds and recreates VB at 65536.
        uint8_t rep[IV_REPORT_MAX];
        (void)iv_gpu_take_report(vg, rep, sizeof rep);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 4, &op_sm, 1, &lease) ==
              IV_OK);
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
        size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES && rd32_le(rep + 4) == 0 && rd64_le(rep + 32) == 4 &&
              rd64_le(rep + 48) == 1);
        CHECK(iv_d3d11_test_layer_desc(vg, 347, NULL, NULL, NULL, NULL, NULL) == 1);
        uint8_t px[16 * 16 * 4];
        memset(px, 0, sizeof px);
        CHECK(iv_d3d11_test_layer_read_rgba(vg, 347, px, sizeof px) == 1024);
        check_flat_rgba_tol2(px, 128, 128, 128, 255);
        iv_d3d11_test_mesh_buf_info(vg, &vb_id, &vb_cap, NULL, NULL);
        CHECK(vb_id != 0 && vb_cap == 65536);

        // Same service recovers after F_MESH_MAP failure: buffer identity & capacity stay intact, next op succeeds.
        uintptr_t vb_id_before = 0, ib_id_before = 0;
        size_t vb_cap_before = 0, ib_cap_before = 0;
        iv_d3d11_test_mesh_buf_info(vg, &vb_id_before, &vb_cap_before, &ib_id_before, &ib_cap_before);
        iv_d3d11_test_fault(F_MESH_MAP, E_OUTOFMEMORY);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 5, &op_sm, 1, &lease) ==
              IV_OK);
        iv_d3d11_test_fault(0, S_OK);
        CHECK(iv_d3d11_test_fault_hits() == 1);
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
        rlen = iv_gpu_take_report(vg, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
              rd64_le(rep + 32) == 5);
        if (rlen >= IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES) {
          CHECK(rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INTERNAL && rd32_le(rep + 64) == 347);
        }
        uintptr_t vb_id_after = 0, ib_id_after = 0;
        size_t vb_cap_after = 0, ib_cap_after = 0;
        iv_d3d11_test_mesh_buf_info(vg, &vb_id_after, &vb_cap_after, &ib_id_after, &ib_cap_after);
        CHECK(vb_id_after == vb_id_before && vb_cap_after == vb_cap_before && ib_id_after == ib_id_before &&
              ib_cap_after == ib_cap_before);

        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 6, &op_sm, 1, &lease) ==
              IV_OK);
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
        rlen = iv_gpu_take_report(vg, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES && rd32_le(rep + 4) == 0 && rd64_le(rep + 32) == 6 &&
              rd64_le(rep + 48) == 2);
        memset(px, 0, sizeof px);
        CHECK(iv_d3d11_test_layer_read_rgba(vg, 347, px, sizeof px) == 1024);
        check_flat_rgba_tol2(px, 128, 128, 128, 255);
        iv_d3d11_test_mesh_buf_info(vg, &vb_id_after, &vb_cap_after, &ib_id_after, &ib_cap_after);
        CHECK(vb_id_after == vb_id_before && vb_cap_after == vb_cap_before && ib_id_after == ib_id_before &&
              ib_cap_after == ib_cap_before);
      }
      CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }
  }

  // --- Tail device lost after win_d3d_mesh_draw (ops_applied stays at op 1) ---
  // On the success path for [LAYER_DROP, MESH_DRAW] with an empty scene, removed_reason is called 3 times:
  // (1) iv_gpu_encode entry, (2) post-win_d3d_mesh_draw in exec_ops, (3) draw_frame tail.
  {
    float cmd[IV_MESH_CMD_FLOATS];
    mesh_scene_fill_cmd(cmd, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.5f, 0.5f, 0.5f);
    iv_op ops[2] = {};
    ops[0].kind = IV_OP_LAYER_DROP;
    ops[0].u.layer_drop.layer = 349;
    ops[1] = make_mesh_draw(350, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd, 1);

    iv_gpu *vg_dry = NULL;
    CHECK(iv_gpu_create(&d, &vg_dry) == IV_OK && vg_dry != NULL);
    if (vg_dry) {
      CHECK(iv_gpu_bind(vg_dry, 1, GEN) == IV_OK);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      (void)iv_d3d11_test_fault_calls(F_REMOVED);
      CHECK(submit_v2_frame(vg_dry, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            ops, 2, &lease) == IV_OK);
      int rem_calls = iv_d3d11_test_fault_calls(F_REMOVED);
      CHECK(rem_calls == 3);
      CHECK(iv_gpu_retire(vg_dry, &lease) == IV_OK);
      CHECK(iv_gpu_destroy(vg_dry) == IV_OK);
    }

    iv_gpu *vg_lost = NULL;
    CHECK(iv_gpu_create(&d, &vg_lost) == IV_OK && vg_lost != NULL);
    if (vg_lost) {
      CHECK(iv_gpu_bind(vg_lost, 1, GEN) == IV_OK);
      uint64_t ser = 0;
      iv_gpu_lease lease = {};
      iv_d3d11_test_fault_after(F_REMOVED, DXGI_ERROR_DEVICE_REMOVED, 1);
      iv_result rc = submit_v2_frame(vg_lost, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0,
                                     NULL, 0, 1, ops, 2, &lease);
      iv_d3d11_test_fault(0, S_OK);
      CHECK(rc == IV_DEVICE_LOST);
      CHECK(iv_d3d11_test_fault_hits() == 1);
      iv_d3d11_test_ops_stats st = {};
      iv_d3d11_test_ops_stats_of(vg_lost, &st);
      CHECK(st.ops_applied == 1);
      CHECK(submit_v2_frame(vg_lost, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 0,
                            NULL, 0, &lease) == IV_DEVICE_LOST);
      CHECK(iv_gpu_destroy(vg_lost) == IV_OK);
    }
  }

  // --- Batch shapes: 64 commands with non-zero bv & io; 2 MiB VB & 2 MiB IB grow + reuse ---
  {
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      uint64_t ser = 0, seq = 1;
      iv_gpu_lease lease = {};
      uint8_t px[16 * 16 * 4];

      // 64 commands tiling 16x16 in 8x8 blocks of 2x2 pixels, each with bv = i*4 and io = i*6.
      float v64[IV_MAX_MESH_CMDS * 4 * 4];
      uint32_t i64[IV_MAX_MESH_CMDS * 6];
      float c64[IV_MAX_MESH_CMDS * IV_MESH_CMD_FLOATS];
      for (uint32_t ci = 0; ci < IV_MAX_MESH_CMDS; ++ci) {
        float x0 = (float)((ci % 8) * 2), y0 = (float)((ci / 8) * 2);
        float *vp = v64 + (size_t)ci * 16;
        vp[0] = x0;        vp[1] = y0;        vp[2] = 0; vp[3] = 0;
        vp[4] = x0 + 2.0f; vp[5] = y0;        vp[6] = 1; vp[7] = 0;
        vp[8] = x0 + 2.0f; vp[9] = y0 + 2.0f; vp[10] = 1; vp[11] = 1;
        vp[12] = x0;       vp[13] = y0 + 2.0f; vp[14] = 0; vp[15] = 1;
        uint32_t *ip = i64 + (size_t)ci * 6;
        ip[0] = 0; ip[1] = 1; ip[2] = 2; ip[3] = 0; ip[4] = 2; ip[5] = 3;
        float r = (ci == 63) ? 0.2f : 0.8f;
        float g = (ci == 63) ? 0.9f : 0.3f;
        mesh_scene_fill_cmd(c64 + (size_t)ci * IV_MESH_CMD_FLOATS, (int)(ci * 6), 6, (int)(ci * 4), 0, 0, 0, 0, 1.0f,
                            0, 0, 0, 0, 0, 0, 0, 0, r, g, 0.1f);
      }
      iv_op op64 = make_mesh_draw(355, 16, 16, IV_MESH_FLAG_CLEAR, v64, IV_MAX_MESH_CMDS * 4, i64,
                                  IV_MAX_MESH_CMDS * 6, c64, IV_MAX_MESH_CMDS);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, seq,
                            &op64, 1, &lease) == IV_OK);
      seq += 1;
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      memset(px, 0, sizeof px);
      CHECK(iv_d3d11_test_layer_read_rgba(vg, 355, px, sizeof px) == 1024);
      check_rgba_tol2(px, 204, 77, 26, 255);                       // tile 0 at (0, 0)
      check_rgba_tol2(px + (15 * 16 + 15) * 4, 51, 230, 26, 255);  // tile 63 at (15, 15)

      // Grow VB to 2 MiB and IB to 2 MiB in two legal ops, then reuse with a small batch.
      const uint32_t vc_2m = 100000;  // 1,600,000 bytes -> 2 MiB
      float *vb_big = (float *)calloc((size_t)vc_2m * 4, sizeof(float));
      const uint32_t ic_2m = 399999;  // 1,599,996 bytes -> 2 MiB (divisible by 3)
      uint32_t *ib_big = (uint32_t *)calloc((size_t)ic_2m, sizeof(uint32_t));
      CHECK(vb_big != NULL && ib_big != NULL);
      if (vb_big && ib_big) {
        memcpy(vb_big, verts, 16 * sizeof(float));
        for (uint32_t k = 0; k < 6; ++k) ib_big[k] = indices[k];
        float cmd_vb[IV_MESH_CMD_FLOATS], cmd_ib[IV_MESH_CMD_FLOATS];
        mesh_scene_fill_cmd(cmd_vb, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.8f, 0.2f, 0.2f);
        mesh_scene_fill_cmd(cmd_ib, 0, (int)ic_2m, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.2f, 0.8f, 0.2f);

        iv_op op_vb2m = make_mesh_draw(356, 16, 16, IV_MESH_FLAG_CLEAR, vb_big, vc_2m, indices, 6, cmd_vb, 1);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_vb2m, 1,
                              &lease) == IV_OK);
        seq += 1;
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);

        iv_op op_ib2m = make_mesh_draw(356, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, ib_big, ic_2m, cmd_ib, 1);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_ib2m, 1,
                              &lease) == IV_OK);
        seq += 1;
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);

        uintptr_t vb_id1 = 0, ib_id1 = 0, vb_id2 = 0, ib_id2 = 0;
        size_t vb_cap1 = 0, ib_cap1 = 0, vb_cap2 = 0, ib_cap2 = 0;
        iv_d3d11_test_mesh_buf_info(vg, &vb_id1, &vb_cap1, &ib_id1, &ib_cap1);
        CHECK(vb_id1 != 0 && ib_id1 != 0 && vb_cap1 == (size_t)IV_MAX_MESH_DRAW_BYTES &&
              ib_cap1 == (size_t)IV_MAX_MESH_DRAW_BYTES);

        (void)iv_d3d11_test_fault_calls(F_MESH_BUF);
        iv_op op_re = make_mesh_draw(356, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd_vb, 1);
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, seq, &op_re, 1,
                              &lease) == IV_OK);
        seq += 1;
        CHECK(iv_d3d11_test_fault_calls(F_MESH_BUF) == 0);
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
        iv_d3d11_test_mesh_buf_info(vg, &vb_id2, &vb_cap2, &ib_id2, &ib_cap2);
        CHECK(vb_id2 == vb_id1 && ib_id2 == ib_id1 && vb_cap2 == vb_cap1 && ib_cap2 == ib_cap1);
        memset(px, 0, sizeof px);
        CHECK(iv_d3d11_test_layer_read_rgba(vg, 356, px, sizeof px) == 1024);
        check_flat_rgba_tol2(px, 204, 51, 51, 255);
      }
      free(vb_big);
      free(ib_big);
      CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }
  }

  // --- Per-op commit when carrying draw fails (F_RTV), unbound check, additive replay dedup,
  //     redraw_gen bump, cross-surface visibility, and in-flight lease target replacement with shared input ---
  {
    iv_gpu *vg = NULL;
    CHECK(iv_gpu_create(&d, &vg) == IV_OK && vg != NULL);
    if (vg) {
      CHECK(iv_gpu_bind(vg, 1, GEN) == IV_OK);
      CHECK(iv_gpu_bind(vg, 2, GEN) == IV_OK);
      uint64_t ser1 = 0, ser2 = 0;
      iv_gpu_lease lease = {};
      uint8_t rep[IV_REPORT_MAX];
      uint8_t px[16 * 16 * 4];

      // Seed layer 360 with (51, 51, 51, 128).
      float cmd_base[IV_MESH_CMD_FLOATS], cmd_add[IV_MESH_CMD_FLOATS];
      mesh_scene_fill_cmd(cmd_base, 0, 6, 0, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0.4f, 0.4f, 0.4f);
      mesh_scene_fill_cmd(cmd_add, 0, 6, 0, 0, 0, 2, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0.4f, 0.4f, 0.4f);
      iv_op op1 = make_mesh_draw(360, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd_base, 1);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 1,
                            &op1, 1, &lease) == IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      (void)iv_gpu_take_report(vg, rep, sizeof rep);

      iv_d3d11_test_ops_stats ob = {}, oa = {};
      iv_d3d11_test_ops_stats_of(vg, &ob);

      // Additive MESH_DRAW (no CLEAR) on seq 2, carrying draw fails at F_RTV before scene pass.
      iv_op op2 = make_mesh_draw(360, 16, 16, 0, verts, 4, indices, 6, cmd_add, 1);
      iv_d3d11_test_fault(F_RTV, E_OUTOFMEMORY);
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 2, &op2, 1, &lease) ==
            IV_NO_SPACE);
      iv_d3d11_test_fault(0, S_OK);
      CHECK(iv_d3d11_test_fault_hits() == 1);

      // Both clean and strictly unbound right after MESH_DRAW + failed carrying draw.
      CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_d3d11_test_check_context_unbound(vg) == 1);
      CHECK(iv_d3d11_test_check_invariants(vg) == 1);

      iv_d3d11_test_ops_stats_of(vg, &oa);
      CHECK(oa.ops_applied == 2 && oa.redraw_gen == ob.redraw_gen + 1);
      size_t rlen = iv_gpu_take_report(vg, rep, sizeof rep);
      CHECK(rlen == IV_REPORT_HEADER_BYTES && rd32_le(rep + 4) == 0 && rd64_le(rep + 32) == 2 &&
            rd64_le(rep + 48) == 0);

      // Replay exact same additive op (seq 2) -> must be skipped (102, not 153).
      CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, NULL, 0, NULL, 0, 2,
                            &op2, 1, &lease) == IV_OK);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      memset(px, 0, sizeof px);
      CHECK(iv_d3d11_test_layer_read_rgba(vg, 360, px, sizeof px) == 1024);
      check_flat_rgba_tol2(px, 102, 102, 102, 255);

      // Surface 2 sees the committed layer 360 in its next frame.
      float lq[INST];
      fill_layer_quad(lq, 0, 0, 16, 16, 360);
      CHECK(submit_v2_frame(vg, ctx, t2, 2, 0, caps, &ser2, 0, IV_FULL_FRAME | IV_FULL_RESOURCES, lq, 1, NULL, 0, 0,
                            NULL, 0, &lease) == IV_OK);
      CHECK(iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
      uint8_t *fpx = pixels(t2);
      if (fpx) {
        const uint8_t *c = at(fpx, 8, 8);
        CHECK(abs((int)c[2] - 102) <= 2 && abs((int)c[1] - 102) <= 2 && abs((int)c[0] - 102) <= 2 && c[3] == 255);
        free(fpx);
      }

      // In-flight lease target replacement + same input layer sampled by 3 commands (pending counted once).
      {
        iv_op seed[2] = {
            make_mesh_draw(361, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd_base, 1),
            make_mesh_draw(362, 16, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices, 6, cmd_base, 1),
        };
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 3, seed, 2, &lease) ==
              IV_OK);
        CHECK(iv_gpu_retire(vg, &lease) == IV_OK);
        uintptr_t id_old = iv_d3d11_test_layer_ident(vg, 362);
        CHECK(id_old != 0);

        // Hold frame lease la referencing target 362 (16x16 = 1024 B) on surface 1 slot 0 without retiring.
        float lq_t[INST];
        fill_layer_quad(lq_t, 0, 0, 16, 16, 362);
        iv_gpu_lease la = {}, lb = {};
        CHECK(submit_v2_frame(vg, ctx, t, 1, 0, caps, &ser1, 0, IV_FULL_FRAME, lq_t, 1, NULL, 0, 0, NULL, 0, &la) ==
              IV_OK);
        iv_d3d11_test_stats st = {};
        iv_d3d11_test_stats_of(vg, &st);
        CHECK(st.pending == 16 * 16 * 4 && iv_d3d11_test_check_invariants(vg) == 1);

        // Rebuild target 362 to 32x16 (2048 B) on surface 1 slot 1 with 3 commands all sampling layer 361 (1024 B).
        static const uint32_t indices3[18] = {0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3};
        float cmds3[3 * IV_MESH_CMD_FLOATS];
        for (int k = 0; k < 3; ++k) {
          mesh_scene_fill_cmd(cmds3 + k * IV_MESH_CMD_FLOATS, k * 6, 6, 0, (int)(IV_LAYER_TEX_BASE + 361), 0, 0, 0,
                              1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f, 1.0f, 1.0f);
        }
        iv_op op_reb = make_mesh_draw(362, 32, 16, IV_MESH_FLAG_CLEAR, verts, 4, indices3, 18, cmds3, 3);
        CHECK(submit_v2_frame(vg, ctx, t2, 1, 1, caps, &ser1, 0, IV_FULL_FRAME, NULL, 0, NULL, 0, 5, &op_reb, 1, &lb) ==
              IV_OK);
        CHECK(iv_d3d11_test_layer_ident(vg, 362) != id_old);
        iv_d3d11_test_stats_of(vg, &st);
        // la holds old 362 (1024 B); lb holds new 362 (2048 B) + input 361 counted once (1024 B).
        CHECK(st.pending == (16 * 16 + 32 * 16 + 16 * 16) * 4 && iv_d3d11_test_check_invariants(vg) == 1);

        // Retire lb -> only old 362 held by la remains in pending.
        CHECK(iv_gpu_retire(vg, &lb) == IV_OK);
        iv_d3d11_test_stats_of(vg, &st);
        CHECK(st.pending == 16 * 16 * 4 && iv_d3d11_test_check_invariants(vg) == 1);
        // Retire la -> old 362 released, pending drops to 0.
        CHECK(iv_gpu_retire(vg, &la) == IV_OK);
        iv_d3d11_test_stats_of(vg, &st);
        CHECK(st.pending == 0 && iv_d3d11_test_check_invariants(vg) == 1);
      }

      CHECK(iv_d3d11_test_check_invariants(vg) == 1 && iv_d3d11_test_check_context_clean(vg) == 1);
      CHECK(iv_gpu_destroy(vg) == IV_OK);
    }
  }

  // COM refcounts restored without calling ClearState() first.
  CHECK(refs_of(ctx) == ctx_base && refs_of(t) == t_base && refs_of(t2) == t2_base);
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
  if (t) test_v2_programs_and_reports(t);
  if (t) test_v2_shader_run(t);
  if (t && t2) test_v2_seq_and_per_op_commit(t, t2);
  if (t && t2) test_v2_accounting_two_services_compat(t, t2);
  if (t && t2) test_v2_layer_render(t, t2);
  if (t && t2) test_v2_glass_slot_isolation(t, t2);
  if (t && t2) test_v2_regressions(t, t2);
  if (t) test_v2_op_tail_device_lost(t);
  if (t) test_v2_mesh_scenes(t);
  if (t && t2) test_v2_mesh_rules(t, t2);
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
