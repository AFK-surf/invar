// The Windows remote producer and the Direct3D 11 device service end to end, no window and no win_render.cpp: the
// producer (packages/host_remote/native/remote_win.cpp with DirectWrite text from win_text.cpp, WIC images, iv_host.c
// and the wire) encodes the app's frames into IV_WIRE_V1 packets through its sink, and the service
// (packages/host/remote/iv_d3d11.cpp, built with IV_D3D11_TEST) replays them into BGRA8 targets read back here.
// scripts/ci-win-build.ps1 builds it (iv_d3d11_e2e_test: the C core as C11, then this file, the producer, its text
// and the service with MSVC). On WARP always, and on a hardware adapter where there is one:
// 1. a DirectWrite glyph, a PNG decoded by WIC, rects and frosted glass over their seam, drawn whole and read back:
//    the glyph lit inside its box and nowhere else near it, the image's colour, the glass blurring both halves;
// 2. a second frame with damage (based on the first): only the damaged part drawn, every pixel outside the damage
//    as it was (byte for byte) and every one inside it green;
// 3. the device lost while slot 0's lease is in flight: IV_DEVICE_LOST, kept; the service destroyed with the lease
//    outstanding, the device's, context's and target's references back where they were; then a new device and
//    service under a newer epoch, the producer restarted (iv_remote_restart) and its replay drawn the same, the new
//    device's references back where they were once that service is destroyed.
// A run cut short lets go of all it opened (service, target, context, device, image, surface) before the next one.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#include <wincodec.h>
#include <d3d11.h>
#include <dxgi.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "moonbit.h"
#include "iv_remote.h"
#include "iv_gpu.h"

extern "C" {
// remote_win.cpp's side of remote.pion.
int ivr_attach(void *parent, int clear, int flags);
void ivr_detach(int id);
void ivr_present(const float *data, int count, double r, double g, double b);
void ivr_dirty(double x, double y, double w, double h);
double ivr_now(void);
int ivr_image_load(const uint8_t *data, int n, int limit);
void ivr_image_free(int id);
int ivr_shader_supported(void);
int ivr_layer_supported(void);
int ivr_layer_render_supported(void);
int ivr_mesh_supported(void);
int ivr_shader_create(int wid, int id, const char *src, int src_len);
void ivr_shader_destroy(int id);
int ivr_shader_run(int wid, int prog_id, int layer_id, int w, int h, const double *uniforms, int n_uniforms,
                   const int *tex_ids, int n_tex, int flags);
int ivr_layer_render(int wid, int layer_id, int pw, int ph, double scale, const float *inst, int count);
int ivr_mesh_draw_batch(int wid, int target_layer_id, int phys_w, int phys_h, int clear,
                        const float *verts, int n_verts,
                        const int32_t *indices, int n_indices,
                        const float *cmds, int n_cmds);
void ivr_layer_destroy(int wid, int layer_id);
// win_text.cpp's.
int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t style);
void mb_host_glyph(int32_t key, double *out);
void mb_host_glyph_put(int32_t key, int32_t x, int32_t y);
int32_t mb_host_atlas_generation(void);
// iv_d3d11.cpp's (IV_D3D11_TEST).
struct iv_d3d11_test_stats {
  size_t live_bytes, bytes, pending, intermediates;
  int submitted, glass_blurs, encode_missing;
  long baked_hits, runtime_compiles, baked_miss;
};
void iv_d3d11_test_stats_of(iv_gpu *g, iv_d3d11_test_stats *out);
void iv_d3d11_test_fault(int at, long hr);
int iv_d3d11_test_fault_hits(void);
void iv_d3d11_test_set_live_bytes(iv_gpu *g, size_t bytes);
int iv_d3d11_test_check_context_clean(iv_gpu *g);
int iv_d3d11_test_check_invariants(iv_gpu *g);
size_t iv_d3d11_test_layer_read_rgba(iv_gpu *g, uint32_t layer, uint8_t *dst, size_t cap);
// remote_win.cpp's (IV_REMOTE_WIN_TEST_HOOKS).
void iv_remote_win_set_layer_cooldown_for_test(double base_ms, double max_ms, double now_ms);
void iv_remote_win_set_clock_for_test(double now_ms);
}
enum { FAULT_REMOVED = 1, FAULT_RTV = 7 };  // iv_d3d11.cpp IV_D3D11_FAULT_*

static int failed, checks;
#define CHECK(x)                                                   \
  do {                                                             \
    checks++;                                                      \
    if (!(x)) {                                                    \
      printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x);          \
      failed++;                                                    \
    }                                                              \
  } while (0)

enum { W = 128, H = 128, INST = IV_INSTANCE_FLOATS, MOST = 8 };
// The image (BGRA, opaque) and where things are drawn, in points (scale 1: pixels).
static const uint8_t IMAGE_BGRA[4] = {0x30, 0xc0, 0x60, 0xff};
// (the damage far from the glass: its blur reach would grow the damage over the glass and all under it)
static const double PEN_X = 8, BASELINE = 40, IMAGE_BOX[4] = {80, 8, 24, 24}, DAMAGE[4] = {108, 4, 12, 12};
// The glass (24, 72, 80 x 48) over the red and blue halves' seam, and a pixel of the blue half beside it.
static const double GLASS[4] = {24, 72, 80, 48};
static const int BLUE_AT[2] = {116, 100};

// ---- The app's side: what remote.pion's callbacks would hand the producer ----

static int put_gen = -1, image_id, image_state, with_damage;
static int v2_mode, v2_show_layer2, v2_dirty_layer1, v2_dirty_layer2;
static int v2_mesh_mode, v2_mesh_show_layer;
static int outside_gpu_reset_count, outside_layer_lost_count;
static double glyph_m[7];  // mb_host_glyph: _, _, w, h, ox, oy, colour

static float *row(float (*rows)[INST], int *n, double x, double y, double w, double h, int kind, double r, double g,
                  double b, double a, double tid) {
  float *p = rows[(*n)++];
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

extern "C" void ivr_frame(int, double, double, double, double) {
  if (v2_mesh_mode) {
    float rows[MOST][INST];
    int n = 0;
    if (v2_mesh_show_layer > 0) {
      float *q = row(rows, &n, 0, 0, 16, 16, 4, 1, 1, 1, 1, (double)(IV_LAYER_TEX_BASE + v2_mesh_show_layer));
      q[14] = q[15] = 1.0f;
    }
    ivr_present(&rows[0][0], n, 0, 0, 0);
    return;
  }
  if (v2_mode) {
    float rows[MOST][INST];
    int n = 0;
    float *q1 = row(rows, &n, 8, 8, 48, 48, 4, 1, 1, 1, 1, (double)(IV_LAYER_TEX_BASE + 1));
    q1[14] = q1[15] = 1.0f;
    if (v2_show_layer2) {
      float *q2 = row(rows, &n, 72, 8, 48, 48, 4, 1, 1, 1, 1, (double)(IV_LAYER_TEX_BASE + 2));
      q2[14] = q2[15] = 1.0f;
    }
    if (v2_dirty_layer1) ivr_dirty(8, 8, 48, 48);
    if (v2_dirty_layer2) ivr_dirty(72, 8, 48, 48);
    ivr_present(&rows[0][0], n, 0, 0, 0);
    return;
  }
  if (put_gen != mb_host_atlas_generation()) {  // (a new atlas: the glyph drawn and put again, at its top left)
    moonbit_string_t text = moonbit_make_string_raw(1);
    text[0] = L'W';
    int32_t key = mb_host_text_key(text, 28, 400, 0);
    moonbit_decref(text);
    mb_host_glyph(key, glyph_m);
    mb_host_glyph_put(key, 0, 0);
    put_gen = mb_host_atlas_generation();
  }
  float rows[MOST][INST];
  int n = 0;
  float *g = row(rows, &n, PEN_X + glyph_m[4], BASELINE + glyph_m[5], glyph_m[2], glyph_m[3], 1, 1, 1, 1, 1, 0);
  g[14] = (float)glyph_m[2];
  g[15] = (float)glyph_m[3];
  float *im = row(rows, &n, IMAGE_BOX[0], IMAGE_BOX[1], IMAGE_BOX[2], IMAGE_BOX[3], 4, 1, 1, 1, 1, image_id);
  im[14] = im[15] = 1.0f;
  row(rows, &n, 0, 64, 64, 64, 0, 0.9, 0.1, 0.1, 1, 0);
  row(rows, &n, 64, 64, 64, 64, 0, 0.1, 0.2, 0.9, 1, 0);
  if (with_damage) {
    row(rows, &n, DAMAGE[0], DAMAGE[1], DAMAGE[2], DAMAGE[3], 0, 0.1, 0.9, 0.1, 1, 0);
    ivr_dirty(DAMAGE[0], DAMAGE[1], DAMAGE[2], DAMAGE[3]);
  }
  float *glass = row(rows, &n, GLASS[0], GLASS[1], GLASS[2], GLASS[3], 5, 1, 1, 1, 0.3, -1);
  glass[4] = 12.0f;
  glass[6] = 1.0f;
  glass[7] = 6.0f;
  glass[15] = 1.0f;
  ivr_present(&rows[0][0], n, 0, 0, 0);
}
extern "C" void ivr_pointer(int, int, double, double, int) {}
extern "C" void ivr_wheel(int, double, double, double, double, int) {}
extern "C" void ivr_key(int, int, int) {}
extern "C" void ivr_text(int, int, const char *, int, int, int) {}
extern "C" void ivr_outside(int kind, int id, int state) {
  if (kind == 1 && id == image_id) image_state = state;
  if (kind == 22) outside_gpu_reset_count++;
  if (kind == 27) outside_layer_lost_count++;
}
extern "C" void ivr_state(int) {}
extern "C" void ivr_shader_sync(int) {}
extern "C" void ivr_mesh_sync(int) {}
extern "C" void ivr_gpu3d_sync(int) {}
extern "C" void ivr_import_sync(int) {}

// ---- The embedder's side: the sink, and a device service replaying what it is handed ----

struct Packet {
  iv_gpu_lease lease;
  std::vector<uint8_t> bytes;
};
static std::vector<Packet> packets;
static void on_wake(void *) {}
static int on_packet(void *, const iv_gpu_lease *lease, const uint8_t *p, size_t n) {
  packets.push_back({*lease, std::vector<uint8_t>(p, p + n)});
  return 1;
}
static int on_hit(void *, int, double, double) { return 1; }

// One tick: how many packets it handed over.
static int tick(void) {
  size_t had = packets.size();
  CHECK(iv_remote_tick(ivr_now()) == IV_OK);
  return (int)(packets.size() - had);
}
// Ticks (taking in the inbox) until `done` or five seconds pass.
template <class F> static int wait_for(F done) {
  for (int i = 0; i < 2500 && !done(); i++) {
    Sleep(2);
    iv_remote_tick(ivr_now());
  }
  return done();
}

// The packet decoded as a consumer would (its base moved on): what the wire carries.
static iv_base peek_base;
static float peek_inst[MOST * INST];
static iv_frame peek(const Packet &p) {
  iv_frame f = {};
  f.struct_size = sizeof f;
  if (p.lease.epoch != peek_base.epoch || p.lease.generation != peek_base.generation)
    peek_base = {p.lease.epoch, p.lease.generation, 0, p.lease.surface, 0, 0, IV_WIRE_V1};
  CHECK(iv_wire_decode(p.bytes.data(), p.bytes.size(), &peek_base, &f, peek_inst, MOST * INST) == IV_OK);
  peek_base.serial = f.serial;
  peek_base.atlas_generation = f.atlas_generation;
  return f;
}
static int carries(const iv_frame &f, uint32_t id) {
  for (uint32_t i = 0; i < f.update_count; i++)
    if (f.updates[i].id == id && f.updates[i].format != IV_DROP) return 1;
  return 0;
}

static std::vector<uint8_t> png_of(const uint8_t *bgra, UINT w, UINT h) {
  std::vector<uint8_t> out;
  IWICImagingFactory *wic = NULL;
  IStream *stream = NULL;
  IWICBitmapEncoder *enc = NULL;
  IWICBitmapFrameEncode *fr = NULL;
  WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
  if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) &&
      SUCCEEDED(CreateStreamOnHGlobal(NULL, TRUE, &stream)) &&
      SUCCEEDED(wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc)) &&
      SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)) && SUCCEEDED(enc->CreateNewFrame(&fr, NULL)) &&
      SUCCEEDED(fr->Initialize(NULL)) && SUCCEEDED(fr->SetSize(w, h)) && SUCCEEDED(fr->SetPixelFormat(&fmt)) &&
      IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA) &&
      SUCCEEDED(fr->WritePixels(h, w * 4, w * h * 4, (BYTE *)bgra)) && SUCCEEDED(fr->Commit()) &&
      SUCCEEDED(enc->Commit())) {
    STATSTG st;
    LARGE_INTEGER zero = {};
    if (SUCCEEDED(stream->Stat(&st, STATFLAG_NONAME)) && SUCCEEDED(stream->Seek(zero, STREAM_SEEK_SET, NULL))) {
      out.resize((size_t)st.cbSize.QuadPart);
      ULONG got = 0;
      stream->Read(out.data(), (ULONG)out.size(), &got);
      out.resize(got);
    }
  }
  if (fr) fr->Release();
  if (enc) enc->Release();
  if (stream) stream->Release();
  if (wic) wic->Release();
  return out;
}

static ULONG refs_of(IUnknown *u) {
  u->AddRef();
  return u->Release();
}

static HRESULT make_device(D3D_DRIVER_TYPE type, ID3D11Device **d, ID3D11DeviceContext **c) {
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  *d = NULL;
  *c = NULL;
  HRESULT hr = D3D11CreateDevice(NULL, type, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3, D3D11_SDK_VERSION, d,
                                 NULL, c);
  if (SUCCEEDED(hr) && (!*d || !*c)) hr = E_FAIL;
  return hr;
}

// A device, its immediate context, a service on them and a BGRA8 target the size of the frames.
struct Consumer {
  ID3D11Device *dev;
  ID3D11DeviceContext *ctx;
  ID3D11Texture2D *target;
  iv_gpu *gpu;
  uint32_t surface;
  uint64_t generation;
  ULONG dev_base, ctx_base, target_base;
};

static ULONG settled(Consumer &c, IUnknown *u) {
  c.ctx->ClearState();
  c.ctx->Flush();
  return refs_of(u);
}

static int consumer_open(Consumer &c, D3D_DRIVER_TYPE type, uint64_t epoch) {
  memset(&c, 0, sizeof c);
  HRESULT hr = make_device(type, &c.dev, &c.ctx);
  CHECK(SUCCEEDED(hr) && c.dev != NULL && c.ctx != NULL);
  if (FAILED(hr)) {
    printf("FAIL: device (driver type %d): hr=0x%08lx\n", (int)type, (unsigned long)hr);
    return 0;
  }
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  hr = c.dev->CreateTexture2D(&td, NULL, &c.target);
  CHECK(SUCCEEDED(hr) && c.target != NULL);
  if (FAILED(hr) || !c.target) return 0;
  c.dev_base = settled(c, c.dev);
  c.ctx_base = refs_of(c.ctx);
  c.target_base = refs_of(c.target);
  iv_gpu_device d = {};
  d.struct_size = sizeof d;
  d.abi_version = IV_WIRE_V1;
  d.capabilities = IV_CAP_BACKDROP;
  d.backend = IV_GPU_D3D11;
  d.epoch = epoch;
  d.native.d3d11.device = c.dev;
  d.native.d3d11.context = c.ctx;
  CHECK(iv_gpu_create(&d, &c.gpu) == IV_OK && c.gpu != NULL);
  return c.gpu != NULL;
}

// What the consumer still holds let go of, whatever step it was left at (a run cut short): its service destroyed
// (made lost first when a lease would keep it, so the lease goes with it), its target, context and device released.
static void consumer_close(Consumer &c) {
  if (c.gpu) {
    iv_result rc = iv_gpu_destroy(c.gpu);
    if (rc == IV_NO_SPACE) {
      iv_d3d11_test_fault(FAULT_REMOVED, (long)DXGI_ERROR_DEVICE_REMOVED);
      rc = iv_gpu_destroy(c.gpu);
      iv_d3d11_test_fault(0, 0);
    }
    CHECK(rc == IV_OK);
  }
  if (c.ctx) {
    c.ctx->ClearState();
    c.ctx->Flush();
  }
  if (c.target) c.target->Release();
  if (c.ctx) c.ctx->Release();
  if (c.dev) c.dev->Release();
  memset(&c, 0, sizeof c);
}

// The packet replayed into the target (the surface bound at its generation first).
static iv_result play(Consumer &c, const Packet &p, iv_gpu_lease *out) {
  if (c.surface != p.lease.surface || c.generation != p.lease.generation) {
    CHECK(iv_gpu_bind(c.gpu, p.lease.surface, p.lease.generation) == IV_OK);
    c.surface = p.lease.surface;
    c.generation = p.lease.generation;
  }
  iv_gpu_pass pass = {};
  pass.struct_size = sizeof pass;
  pass.backend = IV_GPU_D3D11;
  pass.surface = p.lease.surface;
  pass.slot = p.lease.slot;
  pass.native.d3d11.context = c.ctx;
  pass.native.d3d11.target = c.target;
  return iv_gpu_encode(c.gpu, &pass, p.bytes.data(), p.bytes.size(), out);
}

// Replayed, the GPU's lease and the producer's slot given back.
static int play_retired(Consumer &c, const Packet &p) {
  iv_gpu_lease lease;
  iv_result rc = play(c, p, &lease);
  CHECK(rc == IV_OK);
  if (rc != IV_OK) {
    printf("FAIL: replay: %d\n", (int)rc);
    iv_remote_retire(&p.lease, IV_CANCELED);
    return 0;
  }
  CHECK(iv_gpu_retire(c.gpu, &lease) == IV_OK);
  iv_remote_presented(&p.lease);
  iv_remote_retire(&p.lease, IV_RELEASED);
  return 1;
}

// The target read back, BGRA rows (freed by the caller; NULL when it could not be).
static uint8_t *pixels(Consumer &c) {
  D3D11_TEXTURE2D_DESC td;
  c.target->GetDesc(&td);
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *st = NULL;
  HRESULT made = c.dev->CreateTexture2D(&td, NULL, &st);
  CHECK(SUCCEEDED(made) && st != NULL);
  if (FAILED(made) || !st) return NULL;
  c.ctx->CopyResource(st, c.target);
  uint8_t *out = (uint8_t *)malloc((size_t)W * H * 4);
  D3D11_MAPPED_SUBRESOURCE m;
  if (out && SUCCEEDED(c.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
    for (int y = 0; y < H; y++) memcpy(out + (size_t)y * W * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, W * 4);
    c.ctx->Unmap(st, 0);
  } else {
    free(out);
    out = NULL;
  }
  st->Release();
  CHECK(out != NULL);
  return out;
}

static const uint8_t *at(const uint8_t *px, int x, int y) { return px + ((size_t)y * W + x) * 4; }
static int lit(const uint8_t *p) { return p[0] > 96 || p[1] > 96 || p[2] > 96; }
static int close_to(int a, int b, int tol) { return abs(a - b) <= tol; }

// The scene as drawn: the glyph lit inside its box and nowhere else in the top left, the image's colour, the red half
// and the frosted glass over the seam (blue blurred into the red half); the damage's green rect when drawn.
static void check_scene(const uint8_t *px, const char *label, int green) {
  int x0 = (int)floor(PEN_X + glyph_m[4]), y0 = (int)floor(BASELINE + glyph_m[5]);
  int x1 = (int)ceil(PEN_X + glyph_m[4] + glyph_m[2]), y1 = (int)ceil(BASELINE + glyph_m[5] + glyph_m[3]);
  CHECK(glyph_m[2] >= 8 && glyph_m[3] >= 8 && x0 >= 0 && y0 >= 0 && x1 < 64 && y1 < 60);
  int inside = 0, outside = 0;
  for (int y = 0; y < 60; y++)
    for (int x = 0; x < 64; x++) {
      int in = x >= x0 - 1 && x < x1 + 1 && y >= y0 - 1 && y < y1 + 1;
      if (lit(at(px, x, y))) (in ? inside : outside)++;
    }
  const uint8_t *image = at(px, (int)(IMAGE_BOX[0] + IMAGE_BOX[2] / 2), (int)(IMAGE_BOX[1] + IMAGE_BOX[3] / 2));
  const uint8_t *red = at(px, 8, 100), *plain = at(px, 62, 68), *frost = at(px, 62, 96);
  // (the blue half away from the glass, x in [104, 128) beside it: drawn as is)
  const uint8_t *blue = at(px, BLUE_AT[0], BLUE_AT[1]);
  const uint8_t *g = at(px, (int)(DAMAGE[0] + DAMAGE[2] / 2), (int)(DAMAGE[1] + DAMAGE[3] / 2));
  printf("iv_d3d11_e2e_test: [%s] glyph %gx%g at (%d,%d): %d lit inside, %d outside; image %d,%d,%d; red %d,%d,%d; "
         "blue %d,%d,%d,%d; seam plain %d,%d,%d frosted %d,%d,%d; damage rect %d,%d,%d\n",
         label, glyph_m[2], glyph_m[3], x0, y0, inside, outside, image[2], image[1], image[0], red[2], red[1], red[0],
         blue[2], blue[1], blue[0], blue[3], plain[2], plain[1], plain[0], frost[2], frost[1], frost[0], g[2], g[1], g[0]);
  CHECK(inside >= 20 && outside == 0);
  CHECK(close_to(image[0], IMAGE_BGRA[0], 3) && close_to(image[1], IMAGE_BGRA[1], 3) &&
        close_to(image[2], IMAGE_BGRA[2], 3) &&
        image[3] == 255);
  CHECK(red[2] > 200 && red[1] < 60 && red[0] < 60 && red[3] == 255);
  CHECK(blue[0] > 200 && blue[1] < 80 && blue[2] < 60 && blue[3] == 255);
  CHECK(plain[2] > 200 && plain[0] < 60);
  CHECK(frost[0] > plain[0] + 60 && frost[3] == 255);
  if (green) CHECK(g[1] > 200 && g[2] < 60 && g[0] < 60);
  else CHECK(!lit(g));
}

// The run's steps on consumer `a` (open) and `b` (opened at the restart), surface `id` attached; any step may
// return early, run() letting go of what is left.
static void steps(Consumer &a, Consumer &b, D3D_DRIVER_TYPE type, const char *label, uint64_t epoch, int id) {
  // the image decoded (WIC, off the main thread) before the surface is sized: no frame till then
  std::vector<uint8_t> image(4 * 4 * 4);
  for (size_t i = 0; i < image.size(); i += 4) memcpy(&image[i], IMAGE_BGRA, 4);
  std::vector<uint8_t> png = png_of(image.data(), 4, 4);
  CHECK(!png.empty());
  image_state = 0;
  image_id = ivr_image_load(png.data(), (int)png.size(), 0);
  CHECK(image_id > 0);
  if (image_id <= 0) return;
  CHECK(wait_for([] { return image_state != 0; }) && image_state == 1);
  packets.clear();
  with_damage = 0;

  // 1. drawn whole: the glyph's tile and the image carried, replayed, read back
  CHECK(iv_remote_resize(id, W, H, 1) == IV_OK);
  iv_remote_invalidate(id);
  CHECK(tick() == 1);
  if (packets.empty()) return;
  Packet first = packets.back();
  iv_frame f = peek(first);
  CHECK(f.flags == (IV_FULL_FRAME | IV_FULL_RESOURCES) && f.width == W && f.height == H);
  CHECK(carries(f, IV_ATLAS_MASK) && carries(f, (uint32_t)image_id));
  CHECK(play_retired(a, first));
  iv_d3d11_test_stats st;
  iv_d3d11_test_stats_of(a.gpu, &st);
  int whole = st.submitted;
  uint8_t *px1 = pixels(a);
  char name[64];
  snprintf(name, sizeof name, "%s whole", label);
  if (px1) check_scene(px1, name, 0);

  // 2. damage: based on the first frame, only the green rect's part drawn
  with_damage = 1;
  iv_remote_invalidate(id);
  CHECK(tick() == 1);
  Packet second = packets.back();
  f = peek(second);
  CHECK(!(f.flags & IV_FULL_FRAME) && f.base_serial == first.lease.serial && f.damage_count == 1);
  CHECK(f.damage_count == 1 && f.damage[0].x == DAMAGE[0] && f.damage[0].y == DAMAGE[1] &&
        f.damage[0].width == DAMAGE[2] && f.damage[0].height == DAMAGE[3]);
  CHECK(play_retired(a, second));
  iv_d3d11_test_stats_of(a.gpu, &st);
  uint8_t *px2 = pixels(a);
  if (px2) {
    snprintf(name, sizeof name, "%s damaged", label);
    check_scene(px2, name, 1);
    // The damage is whole pixels at scale 1 and far from the glass (mb_glass_damage_plan leaves it as it is), so
    // iv_d3d11.cpp draw() scissors it to [x - 1, x + w + 1) x [y - 1, y + h + 1): a pixel's ring around it drawn
    // again over the same black ground. The green rect (kind 0, square corners, integer edges) covers its box and
    // nothing past it, so every pixel outside DAMAGE, that ring included, must be what the first frame left (none
    // skipped: W x H - 12 x 12 = 16240 compared), and every one inside it green.
    int dx0 = (int)DAMAGE[0], dy0 = (int)DAMAGE[1], dx1 = dx0 + (int)DAMAGE[2], dy1 = dy0 + (int)DAMAGE[3];
    int kept = 0, changed = 0, ring_kept = 0, green_in = 0, inside_n = 0;
    for (int y = 0; y < H; y++)
      for (int x = 0; x < W; x++) {
        if (x >= dx0 && x < dx1 && y >= dy0 && y < dy1) {
          const uint8_t *q = at(px2, x, y);
          inside_n++;
          green_in += q[1] > 200 && q[2] < 60 && q[0] < 60 && q[3] == 255;
          continue;
        }
        int same = px1 && memcmp(at(px1, x, y), at(px2, x, y), 4) == 0;
        (same ? kept : changed)++;
        if (same && x >= dx0 - 1 && x < dx1 + 1 && y >= dy0 - 1 && y < dy1 + 1) ring_kept++;
      }
    printf("iv_d3d11_e2e_test: [%s] damaged frame drew %d instances (whole %d): %d of %d pixels outside the damage "
           "kept (%d of 52 in the scissor's ring), %d changed; %d of %d inside green\n",
           label, st.submitted, whole, kept, W * H - inside_n, ring_kept, changed, green_in, inside_n);
    CHECK(px1 && changed == 0 && kept == W * H - 144);
    CHECK(green_in == 144);
    CHECK(st.submitted < whole);
  }
  free(px1);
  free(px2);

  // 3. lost with slot 0's lease in flight
  iv_remote_invalidate(id);
  CHECK(tick() == 1);
  Packet held = packets.back();
  CHECK(held.lease.slot == 0);
  iv_gpu_lease held_gpu;
  iv_result held_rc = play(a, held, &held_gpu);
  CHECK(held_rc == IV_OK);
  // (CHECK only counts: a step failed stops here, run() closing the consumers and giving back the producer's)
  if (held_rc != IV_OK) {
    iv_remote_retire(&held.lease, IV_CANCELED);
    return;
  }
  CHECK(refs_of(a.target) == a.target_base + 1);
  iv_result busy_rc = iv_gpu_destroy(a.gpu);
  CHECK(busy_rc == IV_NO_SPACE);  // (not lost: the lease kept)
  if (busy_rc == IV_OK) {
    a.gpu = NULL;
    iv_remote_retire(&held.lease, IV_CANCELED);
    return;
  }
  iv_remote_invalidate(id);
  CHECK(tick() == 1);
  Packet next = packets.back();
  CHECK(next.lease.slot != held.lease.slot);
  iv_gpu_lease ignored;
  iv_d3d11_test_fault(FAULT_REMOVED, (long)DXGI_ERROR_DEVICE_REMOVED);
  iv_result lost = play(a, next, &ignored);
  iv_d3d11_test_fault(0, 0);
  iv_result again = play(a, next, &ignored), held_again = play(a, held, &ignored);
  printf("iv_d3d11_e2e_test: [%s] device removed: %d, then %d and %d\n", label, (int)lost, (int)again,
         (int)held_again);
  CHECK(lost == IV_DEVICE_LOST && again == IV_DEVICE_LOST && held_again == IV_DEVICE_LOST);
  // (only a service destroyed is forgotten: one refused is consumer_close's to destroy)
  iv_result drc = iv_gpu_destroy(a.gpu);
  CHECK(drc == IV_OK);
  if (drc == IV_OK) a.gpu = NULL;
  iv_remote_retire(&held.lease, IV_CANCELED);
  iv_remote_retire(&next.lease, IV_CANCELED);
  ULONG dev_now = settled(a, a.dev), ctx_now = refs_of(a.ctx), target_now = refs_of(a.target);
  printf("iv_d3d11_e2e_test: [%s] lost service destroyed with a lease in flight: device %lu/%lu, context %lu/%lu, "
         "target %lu/%lu references\n",
         label, (unsigned long)dev_now, (unsigned long)a.dev_base, (unsigned long)ctx_now, (unsigned long)a.ctx_base,
         (unsigned long)target_now, (unsigned long)a.target_base);
  CHECK(dev_now == a.dev_base && ctx_now == a.ctx_base && target_now == a.target_base);
  consumer_close(a);

  // a new device and service under a newer epoch; the producer restarted, its replay drawn the same
  if (consumer_open(b, type, epoch + 1)) {
    CHECK(iv_remote_restart(epoch + 1) == IV_OK);
    packets.clear();
    CHECK(tick() == 1);
    if (!packets.empty()) {
      Packet replay = packets.back();
      f = peek(replay);
      CHECK(replay.lease.epoch == epoch + 1 && f.flags == (IV_FULL_FRAME | IV_FULL_RESOURCES));
      CHECK(carries(f, IV_ATLAS_MASK) && carries(f, (uint32_t)image_id));
      CHECK(play_retired(b, replay));
      uint8_t *px3 = pixels(b);
      snprintf(name, sizeof name, "%s restarted", label);
      if (px3) check_scene(px3, name, 1);
      free(px3);
    }
    iv_result brc = iv_gpu_destroy(b.gpu);
    CHECK(brc == IV_OK);
    if (brc == IV_OK) b.gpu = NULL;
    dev_now = settled(b, b.dev);
    ctx_now = refs_of(b.ctx);
    target_now = refs_of(b.target);
    printf("iv_d3d11_e2e_test: [%s] new device after restart: device %lu/%lu, context %lu/%lu, target %lu/%lu "
           "references\n",
           label, (unsigned long)dev_now, (unsigned long)b.dev_base, (unsigned long)ctx_now, (unsigned long)b.ctx_base,
           (unsigned long)target_now, (unsigned long)b.target_base);
    CHECK(dev_now == b.dev_base && ctx_now == b.ctx_base && target_now == b.target_base);
  }
}

// One run on a device of `type`: whatever step it stops at, the image and surface given back to the producer and
// both consumers closed, so the next run starts from nothing of this one's.
static void run(D3D_DRIVER_TYPE type, const char *label, uint64_t epoch) {
  iv_remote_sink sink = {};
  sink.struct_size = sizeof sink;
  sink.abi_version = IV_WIRE_V1;
  sink.wake = on_wake;
  sink.packet = on_packet;
  sink.hit = on_hit;
  CHECK(iv_remote_configure(&sink, epoch) == IV_OK);
  Consumer a = {}, b = {};
  int id = 0;
  image_id = 0;
  if (consumer_open(a, type, epoch)) {
    id = ivr_attach(NULL, 0, 0);
    CHECK(id > 0);
    if (id > 0) steps(a, b, type, label, epoch, id);
  }
  consumer_close(a);
  consumer_close(b);
  packets.clear();
  if (image_id > 0) ivr_image_free(image_id);
  image_id = 0;
  if (id > 0) ivr_detach(id);
}

static void run_v2(D3D_DRIVER_TYPE type, const char *label, uint64_t epoch) {
  const uint32_t v2_caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
  auto rd32_le = [](const uint8_t *p) -> uint32_t {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
  };
  auto rd64_le = [&](const uint8_t *p) -> uint64_t {
    return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32);
  };
  auto open_v2 = [&](Consumer &c, uint64_t ep) -> int {
    memset(&c, 0, sizeof c);
    HRESULT hr = make_device(type, &c.dev, &c.ctx);
    CHECK(SUCCEEDED(hr) && c.dev && c.ctx);
    if (FAILED(hr) || !c.dev || !c.ctx) return 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    hr = c.dev->CreateTexture2D(&td, NULL, &c.target);
    CHECK(SUCCEEDED(hr) && c.target);
    if (FAILED(hr) || !c.target) return 0;
    c.dev_base = settled(c, c.dev);
    c.ctx_base = refs_of(c.ctx);
    c.target_base = refs_of(c.target);
    iv_gpu_device gd = {};
    gd.struct_size = sizeof gd;
    gd.abi_version = IV_WIRE_V2;
    gd.capabilities = v2_caps;
    gd.backend = IV_GPU_D3D11;
    gd.epoch = ep;
    gd.native.d3d11.device = c.dev;
    gd.native.d3d11.context = c.ctx;
    CHECK(iv_gpu_create(&gd, &c.gpu) == IV_OK && c.gpu != NULL);
    return c.gpu != NULL;
  };

  iv_base pb2 = {};
  float pinst2[MOST * INST];
  auto peek_v2 = [&](const Packet &p) -> iv_frame {
    iv_frame f = {};
    f.struct_size = sizeof f;
    if (p.lease.epoch != pb2.epoch || p.lease.generation != pb2.generation) {
      pb2 = {};
      pb2.epoch = p.lease.epoch;
      pb2.generation = p.lease.generation;
      pb2.surface = p.lease.surface;
      pb2.abi_version = IV_WIRE_V2;
      pb2.capabilities = v2_caps;
    }
    CHECK(iv_wire_decode(p.bytes.data(), p.bytes.size(), &pb2, &f, pinst2, MOST * INST) == IV_OK);
    pb2.serial = f.serial;
    pb2.atlas_generation = f.atlas_generation;
    return f;
  };

  enum { EV_RETIRE_CANCELED = 1, EV_OPS_REPORT = 2, EV_TICK = 3, EV_RETIRE_RELEASED = 4 };
  std::vector<int> host_events;
  auto host_retire_canceled = [&](const iv_gpu_lease &l) {
    host_events.push_back(EV_RETIRE_CANCELED);
    iv_remote_retire(&l, IV_CANCELED);
  };
  auto host_retire_released = [&](const iv_gpu_lease &l) {
    host_events.push_back(EV_RETIRE_RELEASED);
    iv_remote_retire(&l, IV_RELEASED);
  };
  auto host_deliver_report = [&](const uint8_t *rep, size_t n) {
    host_events.push_back(EV_OPS_REPORT);
    iv_remote_ops_report(rep, n);
  };
  auto host_tick = [&]() -> int {
    host_events.push_back(EV_TICK);
    return tick();
  };
  auto host_play_retired = [&](Consumer &c, const Packet &p) -> int {
    if (pb2.epoch != p.lease.epoch || pb2.generation != p.lease.generation || pb2.serial < p.lease.serial) {
      (void)peek_v2(p);
    }
    iv_gpu_lease lease;
    iv_result rc = play(c, p, &lease);
    CHECK(rc == IV_OK);
    if (rc != IV_OK) {
      printf("FAIL: replay: %d\n", (int)rc);
      host_retire_canceled(p.lease);
      return 0;
    }
    CHECK(iv_gpu_retire(c.gpu, &lease) == IV_OK);
    iv_remote_presented(&p.lease);
    host_retire_released(p.lease);
    return 1;
  };

  // Pin the op-stream cooldown clock so slow machines cannot fire a wall-clock delayed reset mid-run.
  iv_remote_win_set_layer_cooldown_for_test(2000.0, 64000.0, 1000.0);

  iv_remote_sink sink = {};
  sink.struct_size = sizeof sink;
  sink.abi_version = IV_WIRE_V2;
  sink.capabilities = v2_caps;
  sink.wake = on_wake;
  sink.packet = on_packet;
  sink.hit = on_hit;
  CHECK(iv_remote_configure(&sink, epoch) == IV_OK);
  CHECK(ivr_shader_supported() == 1 && ivr_layer_supported() == 1 && ivr_layer_render_supported() == 1);

  Consumer a = {}, b = {};
  int id = 0;
  v2_mode = 1;
  v2_show_layer2 = 1;
  v2_dirty_layer1 = 0;
  v2_dirty_layer2 = 0;
  outside_gpu_reset_count = 0;
  outside_layer_lost_count = 0;
  packets.clear();

  const char *hlsl_solid = "float4 invar_frag(float2 uv){float4 u=invar_u(0);return float4(u.r,u.g,u.b,u.a);}";
  const char *hlsl_swap = "float4 invar_frag(float2 uv){float4 c=invar_tex0(uv);return float4(c.b,c.g,c.r,c.a);}";
  float cyan_inst[INST] = {};
  cyan_inst[2] = cyan_inst[3] = 32.0f;
  cyan_inst[9] = 0.90f;
  cyan_inst[10] = 0.95f;
  cyan_inst[11] = 1.0f;
  cyan_inst[16] = cyan_inst[17] = -1e9f;
  cyan_inst[18] = cyan_inst[19] = 1e9f;

  uint8_t rep[IV_REPORT_MAX];
  uint8_t old_epoch_rep[IV_REPORT_MAX];
  size_t old_epoch_rep_len = 0;

  if (open_v2(a, epoch)) {
    id = ivr_attach(NULL, 0, 0);
    CHECK(id > 0 && iv_remote_resize(id, W, H, 1) == IV_OK);
    if (id > 0) {
      // 1. Normal path: outside-frame ivr_layer_render is refused before the first frame of an epoch and accepted
      //    after it; emit frame 1 with shader_create + shader_run (layer 1 orange), then layer_render (layer 2 cyan).
      double orange[4] = {0.95, 0.45, 0.05, 1.0};
      CHECK(ivr_layer_render(id, 2, 32, 32, 1.0, cyan_inst, 1) == 0);
      CHECK(ivr_shader_create(id, 1, hlsl_solid, (int)strlen(hlsl_solid)) == 1);
      CHECK(ivr_shader_run(id, 1, 1, 32, 32, orange, 4, NULL, 0, 0) == 1);
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        Packet p = packets.back();
        CHECK(host_play_retired(a, p));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) >= 2);
        if (rlen) {
          memcpy(old_epoch_rep, rep, rlen);
          old_epoch_rep_len = rlen;
          host_deliver_report(rep, rlen);
        }
      }
      CHECK(ivr_layer_render(id, 2, 32, 32, 1.0, cyan_inst, 1) == 1);
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        Packet p = packets.back();
        CHECK(host_play_retired(a, p));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES && rd64_le(rep + 32) >= 3);
        if (rlen) host_deliver_report(rep, rlen);
        CHECK(iv_d3d11_test_check_context_clean(a.gpu) == 1 && iv_d3d11_test_check_invariants(a.gpu) == 1);
        uint8_t *px = pixels(a);
        if (px) {
          const uint8_t *p1 = at(px, 32, 32), *p2 = at(px, 96, 32);
          CHECK(p1[2] > 210 && p1[1] > 90 && p1[1] < 140 && p1[0] < 40 && p1[3] == 255);
          CHECK(p2[2] < 30 && p2[1] > 200 && p2[0] > 210 && p2[3] == 255);
          free(px);
        }
      }
      CHECK(outside_gpu_reset_count == 0);

      // 1b. Producer-driven shader input chain: program 3 reads layer 1 (IV_LAYER_TEX_BASE + 1) into layer 2
      //     swapping R and B -> layer 2 becomes blue-dominant (B > 210, R < 40) with zero report failures.
      CHECK(ivr_shader_create(id, 3, hlsl_swap, (int)strlen(hlsl_swap)) == 1);
      int in_tex[1] = {IV_LAYER_TEX_BASE + 1};
      CHECK(ivr_shader_run(id, 3, 2, 32, 32, NULL, 0, in_tex, 1, 0) == 1);
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        Packet p = packets.back();
        CHECK(host_play_retired(a, p));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES && rd32_le(rep + 4) == 0);
        if (rlen) host_deliver_report(rep, rlen);
        uint8_t *px = pixels(a);
        if (px) {
          const uint8_t *p2 = at(px, 96, 32);
          CHECK(p2[0] > 210 && p2[1] > 90 && p2[1] < 140 && p2[2] < 40 && p2[3] == 255);
          free(px);
        }
      }
      CHECK(outside_gpu_reset_count == 0);

      // 2. Destroying a displayed layer + partial damage: NOT full frame, only layer 2's rect cleared to ground.
      int resets_before = outside_gpu_reset_count;
      ivr_layer_destroy(id, 2);
      v2_show_layer2 = 0;
      v2_dirty_layer1 = 0;
      v2_dirty_layer2 = 1;
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        Packet p = packets.back();
        iv_frame f = peek_v2(p);
        CHECK(!(f.flags & IV_FULL_FRAME) && f.damage_count == 1);
        CHECK(host_play_retired(a, p));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        if (rlen) host_deliver_report(rep, rlen);
        uint8_t *px = pixels(a);
        if (px) {
          const uint8_t *p1 = at(px, 32, 32), *p2 = at(px, 96, 32);
          CHECK(p1[2] > 210 && p1[1] > 90 && p1[1] < 140 && p1[0] < 40);
          CHECK(!lit(p2));
          free(px);
        }
      }
      v2_dirty_layer2 = 0;
      CHECK(outside_gpu_reset_count == resets_before);

      // 3. Last frame fails (FAULT_RTV): immediate take_report, host contract ordering
      //    (retire(IV_CANCELED) -> ops_report -> tick, zero intervening tick), full-frame replay recovers.
      double green[4] = {0.05, 0.95, 0.10, 1.0};
      CHECK(ivr_shader_run(id, 1, 1, 32, 32, green, 4, NULL, 0, 0) == 1);
      v2_dirty_layer1 = 1;
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        Packet failed_pkt = packets.back();
        iv_frame ff = peek_v2(failed_pkt);
        CHECK(ff.op_count == 1);
        iv_gpu_lease unused_lease = {};
        iv_d3d11_test_fault(FAULT_RTV, E_OUTOFMEMORY);
        iv_result frc = play(a, failed_pkt, &unused_lease);
        iv_d3d11_test_fault(0, S_OK);
        CHECK(iv_d3d11_test_fault_hits() == 1);
        CHECK(frc == IV_NO_SPACE);
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES);
        size_t ev_mark = host_events.size();
        host_retire_canceled(failed_pkt.lease);
        if (rlen) host_deliver_report(rep, rlen);
        CHECK(host_tick() == 1);
        CHECK(host_events.size() == ev_mark + 3 && host_events[ev_mark + 0] == EV_RETIRE_CANCELED &&
              host_events[ev_mark + 1] == EV_OPS_REPORT && host_events[ev_mark + 2] == EV_TICK);
        Packet replay = packets.back();
        iv_frame rf = peek_v2(replay);
        CHECK((rf.flags & (IV_FULL_FRAME | IV_FULL_RESOURCES)) == (IV_FULL_FRAME | IV_FULL_RESOURCES));
        CHECK(rf.op_count == 0);
        CHECK(host_play_retired(a, replay));
        size_t rlen2 = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        if (rlen2) host_deliver_report(rep, rlen2);
        uint8_t *px = pixels(a);
        if (px) {
          const uint8_t *p1 = at(px, 32, 32);
          CHECK(p1[1] > 210 && p1[2] < 40 && p1[0] < 50 && p1[3] == 255);
          free(px);
        }
      }
      // Follow-up op after failed frame: producer still emits valid ops with no extra reset.
      double blue[4] = {0.05, 0.15, 0.95, 1.0};
      CHECK(ivr_shader_run(id, 1, 1, 32, 32, blue, 4, NULL, 0, 0) == 1);
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        CHECK(host_play_retired(a, packets.back()));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        if (rlen) host_deliver_report(rep, rlen);
        uint8_t *px = pixels(a);
        if (px) {
          const uint8_t *p1 = at(px, 32, 32);
          CHECK(p1[0] > 210 && p1[2] < 40 && p1[3] == 255);
          free(px);
        }
      }
      CHECK(outside_gpu_reset_count == resets_before);

      // 4. Persistent budget shortage on layer 3 -> IV_OP_FAIL_LAYER_BUDGET (layer_lost +1, reset unchanged);
      //    redrawing existing layer 1 succeeds; retrying blocked layer 3 is refused (== 0) and schedules a
      //    delayed reset; advancing the pinned clock past 3050 ms fires exactly one reset; after restoring
      //    budget, layer 3 succeeds.
      int resets_4 = outside_gpu_reset_count;
      int lost_4 = outside_layer_lost_count;
      iv_d3d11_test_set_live_bytes(a.gpu, 4096);
      CHECK(ivr_shader_run(id, 1, 3, 64, 64, orange, 4, NULL, 0, 0) == 1);
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        CHECK(host_play_retired(a, packets.back()));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES &&
              rd32_le(rep + IV_REPORT_HEADER_BYTES) == IV_OP_FAIL_LAYER_BUDGET);
        if (rlen) host_deliver_report(rep, rlen);
      }
      CHECK(outside_layer_lost_count == lost_4 + 1 && outside_gpu_reset_count == resets_4);
      double yellow[4] = {0.95, 0.90, 0.05, 1.0};
      CHECK(ivr_shader_run(id, 1, 1, 32, 32, yellow, 4, NULL, 0, 0) == 1);
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        CHECK(host_play_retired(a, packets.back()));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        if (rlen) host_deliver_report(rep, rlen);
        uint8_t *px = pixels(a);
        if (px) {
          const uint8_t *p1 = at(px, 32, 32);
          CHECK(p1[2] > 210 && p1[1] > 200 && p1[0] < 40 && p1[3] == 255);
          free(px);
        }
      }
      // Retry layer 3 while blocked (now=1000 < 3000): refused (== 0), owed delayed reset at 3050, reset count
      // unchanged.
      CHECK(ivr_shader_run(id, 1, 3, 64, 64, orange, 4, NULL, 0, 0) == 0);
      CHECK(outside_gpu_reset_count == resets_4);
      // Advance pinned clock past 3050 ms without clearing blocked state -> tick fires exactly one delayed reset.
      // The reset is a notice to the app (ivr_outside kind 22): the tick hands over no frame of its own.
      iv_remote_win_set_clock_for_test(3100.0);
      CHECK(host_tick() == 0);
      CHECK(outside_gpu_reset_count == resets_4 + 1);
      // Restore budget -> layer 3 is unblocked and succeeds with zero failure records.
      iv_d3d11_test_set_live_bytes(a.gpu, IV_GPU_LIVE_BYTES);
      CHECK(ivr_shader_run(id, 1, 3, 64, 64, orange, 4, NULL, 0, 0) == 1);
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        CHECK(host_play_retired(a, packets.back()));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES && rd32_le(rep + 4) == 0);
        if (rlen) host_deliver_report(rep, rlen);
      }
      CHECK(outside_gpu_reset_count == resets_4 + 1);

      // 5. capacity < 56 does not consume; full-size take_report afterwards delivers and producer continues cleanly.
      int resets_cap = outside_gpu_reset_count;
      double purple[4] = {0.80, 0.10, 0.90, 1.0};
      CHECK(ivr_shader_run(id, 1, 1, 32, 32, purple, 4, NULL, 0, 0) == 1);
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        CHECK(host_play_retired(a, packets.back()));
        CHECK(iv_gpu_take_report(a.gpu, rep, IV_REPORT_HEADER_BYTES - 1) == 0);
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES);
        if (rlen) host_deliver_report(rep, rlen);
        uint8_t *px = pixels(a);
        if (px) {
          const uint8_t *p1 = at(px, 32, 32);
          CHECK(p1[2] > 180 && p1[0] > 200 && p1[1] < 50 && p1[3] == 255);
          free(px);
        }
      }
      CHECK(outside_gpu_reset_count == resets_cap);

      // 6. Report record overflow (capacity == IV_REPORT_HEADER_BYTES with a pending failure record):
      //    advance past section 4's reset cooldown (until 5100 ms), then overflow emits exactly one GPU reset;
      //    drop bad program 2 before section 7's restart.
      iv_remote_win_set_clock_for_test(6000.0);
      int resets_6 = outside_gpu_reset_count;
      const char *bad_hlsl = "not valid hlsl {{{";
      CHECK(ivr_shader_create(id, 2, bad_hlsl, (int)strlen(bad_hlsl)) == 1);
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        CHECK(host_play_retired(a, packets.back()));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, IV_REPORT_HEADER_BYTES);
        CHECK(rlen == IV_REPORT_HEADER_BYTES && (rd32_le(rep + 8) & IV_REPORT_FLAG_OVERFLOW) != 0);
        if (rlen) host_deliver_report(rep, rlen);
      }
      CHECK(outside_gpu_reset_count == resets_6 + 1);
      ivr_shader_destroy(2);
      CHECK(ivr_shader_run(id, 1, 1, 32, 32, orange, 4, NULL, 0, 0) == 1);
      iv_remote_invalidate(id);
      CHECK(host_tick() == 1);
      if (!packets.empty()) {
        CHECK(host_play_retired(a, packets.back()));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES);
        if (rlen) host_deliver_report(rep, rlen);
        uint8_t *px = pixels(a);
        if (px) {
          const uint8_t *p1 = at(px, 32, 32);
          CHECK(p1[2] > 210 && p1[1] > 90 && p1[1] < 140 && p1[0] < 40 && p1[3] == 255);
          free(px);
        }
      }
      CHECK(outside_gpu_reset_count == resets_6 + 1);

      // 7. Device / epoch swap: destroy a (check COM refs without ClearState first), late old-epoch report discarded,
      //    re-create shader & layer_render on epoch + 1 -> pixels match and refs restored.
      CHECK(iv_d3d11_test_check_context_clean(a.gpu) == 1 && iv_d3d11_test_check_invariants(a.gpu) == 1);
      CHECK(iv_gpu_destroy(a.gpu) == IV_OK);
      a.gpu = NULL;
      CHECK(refs_of(a.ctx) == a.ctx_base && refs_of(a.target) == a.target_base);
      CHECK(settled(a, a.dev) == a.dev_base);
      consumer_close(a);

      if (open_v2(b, epoch + 1)) {
        CHECK(iv_remote_restart(epoch + 1) == IV_OK);
        int resets_re = outside_gpu_reset_count;
        if (old_epoch_rep_len) host_deliver_report(old_epoch_rep, old_epoch_rep_len);
        CHECK(outside_gpu_reset_count == resets_re);
        v2_show_layer2 = 1;
        v2_dirty_layer1 = 0;
        v2_dirty_layer2 = 0;
        CHECK(ivr_layer_render(id, 2, 32, 32, 1.0, cyan_inst, 1) == 0);
        CHECK(ivr_shader_create(id, 1, hlsl_solid, (int)strlen(hlsl_solid)) == 1);
        CHECK(ivr_shader_run(id, 1, 1, 32, 32, green, 4, NULL, 0, 0) == 1);
        packets.clear();
        iv_remote_invalidate(id);
        CHECK(host_tick() == 1);
        if (!packets.empty()) {
          Packet p = packets.back();
          CHECK(p.lease.epoch == epoch + 1);
          CHECK(host_play_retired(b, p));
          size_t rlen = iv_gpu_take_report(b.gpu, rep, sizeof rep);
          CHECK(rlen == IV_REPORT_HEADER_BYTES);
          if (rlen) host_deliver_report(rep, rlen);
        }
        CHECK(ivr_layer_render(id, 2, 32, 32, 1.0, cyan_inst, 1) == 1);
        iv_remote_invalidate(id);
        CHECK(host_tick() == 1);
        if (!packets.empty()) {
          Packet p = packets.back();
          CHECK(p.lease.epoch == epoch + 1);
          CHECK(host_play_retired(b, p));
          size_t rlen = iv_gpu_take_report(b.gpu, rep, sizeof rep);
          CHECK(rlen == IV_REPORT_HEADER_BYTES);
          if (rlen) host_deliver_report(rep, rlen);
          uint8_t *px = pixels(b);
          if (px) {
            const uint8_t *p1 = at(px, 32, 32), *p2 = at(px, 96, 32);
            CHECK(p1[1] > 210 && p1[2] < 40 && p1[0] < 50 && p1[3] == 255);
            CHECK(p2[2] < 30 && p2[1] > 200 && p2[0] > 210 && p2[3] == 255);
            free(px);
          }
        }
        CHECK(outside_gpu_reset_count == resets_re);
        CHECK(iv_d3d11_test_check_context_clean(b.gpu) == 1 && iv_d3d11_test_check_invariants(b.gpu) == 1);
        CHECK(iv_gpu_destroy(b.gpu) == IV_OK);
        b.gpu = NULL;
        CHECK(refs_of(b.ctx) == b.ctx_base && refs_of(b.target) == b.target_base);
        CHECK(settled(b, b.dev) == b.dev_base);
      }
      printf("iv_d3d11_e2e_test: [%s v2] shader+layer e2e ok\n", label);
    }
  }
  if (id > 0) {
    ivr_layer_destroy(id, 1);
    ivr_layer_destroy(id, 2);
    ivr_layer_destroy(id, 3);
    ivr_shader_destroy(1);
    ivr_shader_destroy(2);
    ivr_shader_destroy(3);
    ivr_detach(id);
  }
  iv_remote_win_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  v2_mode = 0;
  v2_show_layer2 = 0;
  v2_dirty_layer1 = 0;
  v2_dirty_layer2 = 0;
  packets.clear();
  consumer_close(a);
  consumer_close(b);
}

static void e2e_mesh_fill_cmd(float *c, int io, int ic, int bv, int t0, int t1, int bm, int sm, float alpha,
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

static void print_e2e_mesh_scene_line(const char *label, int idx, const char *name, const uint8_t px[1024]) {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (int k = 0; k < 1024; ++k) {
    h ^= (uint64_t)px[k];
    h *= 0x100000001b3ULL;
  }
  printf("iv_d3d11_e2e_test: e2e-%s-mesh-scene %d %s fnv1a64=%016llx rgba=", label, idx, name, (unsigned long long)h);
  for (int k = 0; k < 1024; ++k) printf("%02x", px[k]);
  printf("\n");
}

static void print_adapter_line(ID3D11Device *dev, const char *label) {
  char name[128] = "unknown";
  unsigned vendor = 0, device = 0;
  IDXGIDevice *ddev = NULL;
  if (dev && SUCCEEDED(dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&ddev)) && ddev) {
    IDXGIAdapter *ad = NULL;
    if (SUCCEEDED(ddev->GetAdapter(&ad)) && ad) {
      DXGI_ADAPTER_DESC desc = {};
      if (SUCCEEDED(ad->GetDesc(&desc))) {
        size_t o = 0;
        for (size_t i = 0; i < 127 && desc.Description[i]; ++i) {
          WCHAR ch = desc.Description[i];
          name[o++] = (ch >= 32 && ch < 127) ? (char)ch : '?';
        }
        name[o] = '\0';
        vendor = (unsigned)desc.VendorId;
        device = (unsigned)desc.DeviceId;
      }
      ad->Release();
    }
    ddev->Release();
  }
  printf("iv_d3d11_e2e_test: [%s mesh] adapter \"%s\" vendor=0x%04x device=0x%04x\n", label, name, vendor, device);
}

static void run_v2_mesh(D3D_DRIVER_TYPE type, const char *label, uint64_t epoch) {
  const uint32_t mesh_caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH;
  auto rd32_le = [](const uint8_t *p) -> uint32_t {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
  };
  auto open_mesh = [&](Consumer &c, uint64_t ep, uint32_t caps) -> int {
    memset(&c, 0, sizeof c);
    HRESULT hr = make_device(type, &c.dev, &c.ctx);
    CHECK(SUCCEEDED(hr) && c.dev && c.ctx);
    if (FAILED(hr) || !c.dev || !c.ctx) return 0;
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = W;
    td.Height = H;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    hr = c.dev->CreateTexture2D(&td, NULL, &c.target);
    CHECK(SUCCEEDED(hr) && c.target);
    if (FAILED(hr) || !c.target) return 0;
    c.dev_base = settled(c, c.dev);
    c.ctx_base = refs_of(c.ctx);
    c.target_base = refs_of(c.target);
    iv_gpu_device gd = {};
    gd.struct_size = sizeof gd;
    gd.abi_version = IV_WIRE_V2;
    gd.capabilities = caps;
    gd.backend = IV_GPU_D3D11;
    gd.epoch = ep;
    gd.native.d3d11.device = c.dev;
    gd.native.d3d11.context = c.ctx;
    CHECK(iv_gpu_create(&gd, &c.gpu) == IV_OK && c.gpu != NULL);
    return c.gpu != NULL;
  };

  iv_remote_win_set_layer_cooldown_for_test(2000.0, 64000.0, 1000.0);

  iv_remote_sink sink = {};
  sink.struct_size = sizeof sink;
  sink.abi_version = IV_WIRE_V2;
  sink.capabilities = mesh_caps;
  sink.wake = on_wake;
  sink.packet = on_packet;
  sink.hit = on_hit;
  CHECK(iv_remote_configure(&sink, epoch) == IV_OK);
  CHECK(ivr_mesh_supported() == 1);

  Consumer a = {};
  int id = 0;
  v2_mesh_mode = 1;
  v2_mesh_show_layer = 0;
  outside_gpu_reset_count = 0;
  outside_layer_lost_count = 0;
  packets.clear();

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
  static const int32_t indices[12] = {0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3};
  constexpr int sh0 = 11, sh1 = 12;
  constexpr int src_l0 = 51, src_l1 = 52, dst_base = 60, miss_l = 99, budget_l = 75, ok_after_miss_l = 76;
  const char *src0 = "float4 invar_frag(float2 uv) { return float4(uv.x * 0.8f, uv.y * 0.8f, (1.0f - uv.x) * 0.6f, 0.8f); }";
  const char *src1 = "float4 invar_frag(float2 uv) { return float4(uv.x, 1.0f - uv.y, 0.5f, 0.25f + 0.75f * uv.y); }";
  const int s0 = IV_LAYER_TEX_BASE + src_l0;
  const int s1 = IV_LAYER_TEX_BASE + src_l1;
  const int smiss = IV_LAYER_TEX_BASE + miss_l;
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

  uint8_t rep[IV_REPORT_MAX];
  uint8_t px[16 * 16 * 4];

  if (open_mesh(a, epoch, mesh_caps)) {
    print_adapter_line(a.dev, label);
    id = ivr_attach(NULL, 0, 0);
    CHECK(id > 0 && iv_remote_resize(id, W, H, 1) == IV_OK);
    if (id > 0) {
      // 1. Run 2 source shaders + 10 mesh scenes through the real Windows producer, replay, read back, and print.
      CHECK(ivr_shader_create(id, sh0, src0, (int)strlen(src0)) == 1);
      CHECK(ivr_shader_create(id, sh1, src1, (int)strlen(src1)) == 1);
      CHECK(ivr_shader_run(id, sh0, src_l0, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      CHECK(ivr_shader_run(id, sh1, src_l1, 16, 16, NULL, 0, NULL, 0, 0) == 1);
      for (int ci = 0; ci < 10; ++ci) {
        float cmds[2 * IV_MESH_CMD_FLOATS];
        e2e_mesh_fill_cmd(cmds, 0, 6, 0, 0, 0, 0, 0, 0.5f, 0, 0, 0, 0, 0, 0, 0, 0, 0.4f, 0.5f, 0.6f);
        e2e_mesh_fill_cmd(cmds + IV_MESH_CMD_FLOATS, 6, 6, 4, cases[ci].t0, cases[ci].t1, cases[ci].bm, cases[ci].sm,
                          cases[ci].alpha, cases[ci].s1[0], cases[ci].s1[1], cases[ci].s1[2], cases[ci].s1[3],
                          cases[ci].s2[0], cases[ci].s2[1], cases[ci].s2[2], cases[ci].s2[3], cases[ci].tint[0],
                          cases[ci].tint[1], cases[ci].tint[2]);
        CHECK(ivr_mesh_draw_batch(id, dst_base + ci, 16, 16, 1, verts, 8, indices, 12, cmds, 2) == 1);
      }
      // Also reference scene 1's mesh target in this frame and verify frame pixels.
      v2_mesh_show_layer = dst_base + 1;
      iv_remote_invalidate(id);
      CHECK(tick() == 1);
      if (!packets.empty()) {
        CHECK(play_retired(a, packets.back()));
        size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
        CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
              rd32_le(rep + 56) == IV_OP_FAIL_LAYER_INPUT_MISSING && rd32_le(rep + 64) == (uint32_t)(dst_base + 9));
        if (rlen) iv_remote_ops_report(rep, rlen);

        for (int ci = 0; ci < 10; ++ci) {
          memset(px, 0, sizeof px);
          size_t nb = iv_d3d11_test_layer_read_rgba(a.gpu, (uint32_t)(dst_base + ci), px, sizeof px);
          CHECK(nb == 1024);
          if (nb == 1024) {
            print_e2e_mesh_scene_line(label, ci, cases[ci].name, px);
            for (int c = 0; c < 4; ++c) {
              const uint8_t *p = px + (corners[c][1] * 16 + corners[c][0]) * 4;
              CHECK(close_to(p[0], 51, 2) && close_to(p[1], 64, 2) && close_to(p[2], 77, 2) && close_to(p[3], 128, 2));
            }
            const uint8_t *cm = px + (8 * 16 + 8) * 4;
            CHECK(close_to(cm[0], want_center[ci][0], 2) && close_to(cm[1], want_center[ci][1], 2) &&
                  close_to(cm[2], want_center[ci][2], 2) && close_to(cm[3], want_center[ci][3], 2));
          }
        }
        uint8_t *fpx = pixels(a);
        if (fpx) {
          const uint8_t *c0 = at(fpx, 0, 0);
          CHECK(close_to(c0[2], 51, 2) && close_to(c0[1], 64, 2) && close_to(c0[0], 77, 2) && c0[3] == 255);
          const uint8_t *cm = at(fpx, 8, 8);
          CHECK(close_to(cm[2], 67, 2) && close_to(cm[1], 75, 2) && close_to(cm[0], 75, 2) && cm[3] == 255);
          free(fpx);
        }
      }

      // 2. After missing-input soft failure report was delivered to producer, producer still emits valid mesh ops.
      {
        float cmd_ok[IV_MESH_CMD_FLOATS];
        e2e_mesh_fill_cmd(cmd_ok, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.2f, 0.8f, 0.4f);
        CHECK(ivr_mesh_draw_batch(id, ok_after_miss_l, 16, 16, 1, verts, 4, indices, 6, cmd_ok, 1) == 1);
        iv_remote_invalidate(id);
        CHECK(tick() == 1);
        if (!packets.empty()) {
          CHECK(play_retired(a, packets.back()));
          size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
          CHECK(rlen == IV_REPORT_HEADER_BYTES && rd32_le(rep + 4) == 0);
          if (rlen) iv_remote_ops_report(rep, rlen);
          memset(px, 0, sizeof px);
          CHECK(iv_d3d11_test_layer_read_rgba(a.gpu, ok_after_miss_l, px, sizeof px) == 1024);
          CHECK(close_to(px[0], 51, 2) && close_to(px[1], 204, 2) && close_to(px[2], 102, 2) && px[3] == 255);
        }
      }

      // 3. Budget shortage -> IV_OP_FAIL_LAYER_BUDGET -> blocked during cooldown -> advance clock & restore budget ->
      //    batch with CLEAR recovers.
      {
        int lost_b = outside_layer_lost_count;
        int resets_b = outside_gpu_reset_count;
        float cmd_b[IV_MESH_CMD_FLOATS];
        e2e_mesh_fill_cmd(cmd_b, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0.8f, 0.4f, 0.2f);
        iv_d3d11_test_set_live_bytes(a.gpu, 4096);
        CHECK(ivr_mesh_draw_batch(id, budget_l, 64, 64, 1, verts, 4, indices, 6, cmd_b, 1) == 1);
        iv_remote_invalidate(id);
        CHECK(tick() == 1);
        if (!packets.empty()) {
          CHECK(play_retired(a, packets.back()));
          size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
          CHECK(rlen == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES && rd32_le(rep + 4) == 1 &&
                rd32_le(rep + 56) == IV_OP_FAIL_LAYER_BUDGET && rd32_le(rep + 64) == (uint32_t)budget_l);
          if (rlen) iv_remote_ops_report(rep, rlen);
        }
        CHECK(outside_layer_lost_count == lost_b + 1 && outside_gpu_reset_count == resets_b);
        // Blocked while inside cooldown -> returns 0.
        CHECK(ivr_mesh_draw_batch(id, budget_l, 64, 64, 1, verts, 4, indices, 6, cmd_b, 1) == 0);
        // Advance virtual clock past cooldown and restore device live_bytes -> delayed reset fires, then CLEAR batch recovers.
        iv_remote_win_set_clock_for_test(3100.0);
        CHECK(tick() == 0);
        CHECK(outside_gpu_reset_count == resets_b + 1);
        iv_d3d11_test_set_live_bytes(a.gpu, IV_GPU_LIVE_BYTES);
        CHECK(ivr_mesh_draw_batch(id, budget_l, 16, 16, 1, verts, 4, indices, 6, cmd_b, 1) == 1);
        iv_remote_invalidate(id);
        CHECK(tick() == 1);
        if (!packets.empty()) {
          CHECK(play_retired(a, packets.back()));
          size_t rlen = iv_gpu_take_report(a.gpu, rep, sizeof rep);
          CHECK(rlen == IV_REPORT_HEADER_BYTES && rd32_le(rep + 4) == 0);
          if (rlen) iv_remote_ops_report(rep, rlen);
          memset(px, 0, sizeof px);
          CHECK(iv_d3d11_test_layer_read_rgba(a.gpu, budget_l, px, sizeof px) == 1024);
          CHECK(close_to(px[0], 204, 2) && close_to(px[1], 102, 2) && close_to(px[2], 51, 2) && px[3] == 255);
        }
      }

      CHECK(iv_d3d11_test_check_context_clean(a.gpu) == 1 && iv_d3d11_test_check_invariants(a.gpu) == 1);
      CHECK(iv_gpu_destroy(a.gpu) == IV_OK);
      a.gpu = NULL;
      CHECK(refs_of(a.ctx) == a.ctx_base && refs_of(a.target) == a.target_base);
      CHECK(settled(a, a.dev) == a.dev_base);
    }
  }

  // Clean up layers/shaders before reconfiguring without IV_CAP_MESH.
  if (id > 0) {
    for (int ci = 0; ci < 10; ++ci) ivr_layer_destroy(id, dst_base + ci);
    ivr_layer_destroy(id, src_l0);
    ivr_layer_destroy(id, src_l1);
    ivr_layer_destroy(id, budget_l);
    ivr_layer_destroy(id, ok_after_miss_l);
    ivr_shader_destroy(sh0);
    ivr_shader_destroy(sh1);
    ivr_detach(id);
    id = 0;
  }
  consumer_close(a);
  packets.clear();

  // 4. Without IV_CAP_MESH: ivr_mesh_supported() == 0, ivr_mesh_draw_batch() == 0, no op emitted.
  {
    const uint32_t nomesh_caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER;
    iv_remote_sink nsink = {};
    nsink.struct_size = sizeof nsink;
    nsink.abi_version = IV_WIRE_V2;
    nsink.capabilities = nomesh_caps;
    nsink.wake = on_wake;
    nsink.packet = on_packet;
    nsink.hit = on_hit;
    CHECK(iv_remote_configure(&nsink, epoch + 1) == IV_OK);
    CHECK(ivr_mesh_supported() == 0);
    id = ivr_attach(NULL, 0, 0);
    CHECK(id > 0 && iv_remote_resize(id, W, H, 1) == IV_OK);
    if (id > 0) {
      float cmd_no[IV_MESH_CMD_FLOATS];
      e2e_mesh_fill_cmd(cmd_no, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 1.0f, 1.0f, 1.0f);
      CHECK(ivr_mesh_draw_batch(id, dst_base, 16, 16, 1, verts, 4, indices, 6, cmd_no, 1) == 0);
      v2_mesh_show_layer = 0;
      iv_remote_invalidate(id);
      CHECK(tick() == 1);
      if (!packets.empty()) {
        iv_frame f = {};
        f.struct_size = sizeof f;
        CHECK(iv_wire_inspect(packets.back().bytes.data(), packets.back().bytes.size(), &f) == IV_OK);
        CHECK(f.op_count == 0);
        iv_remote_retire(&packets.back().lease, IV_CANCELED);
      }
      ivr_detach(id);
      id = 0;
    }
  }

  iv_remote_win_set_layer_cooldown_for_test(2000.0, 64000.0, 0.0);
  v2_mesh_mode = 0;
  v2_mesh_show_layer = 0;
  packets.clear();
  printf("iv_d3d11_e2e_test: [%s mesh] e2e ok\n", label);
}

// What D3D11CreateDevice answers when there is no hardware adapter (or none at the feature levels asked): skipped.
// Anything else (out of memory, an invalid call, a driver failing) is a failure.
static int no_hardware(HRESULT hr) {
  return hr == DXGI_ERROR_UNSUPPORTED || hr == DXGI_ERROR_NOT_FOUND || hr == E_NOTIMPL || hr == E_NOINTERFACE;
}

int main(void) {
  // (S_FALSE, already initialised on this thread, is balanced too; RPC_E_CHANGED_MODE is not ours to undo)
  HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  setvbuf(stdout, NULL, _IONBF, 0);
  // Producer rejects epochs smaller than the current one (IV_STALE), so keep epochs strictly increasing across runs.
  run(D3D_DRIVER_TYPE_WARP, "warp", 10);
  run_v2(D3D_DRIVER_TYPE_WARP, "warp", 14);
  run_v2_mesh(D3D_DRIVER_TYPE_WARP, "warp", 17);
  int warp_failed = failed;
  ID3D11Device *hw = NULL;
  ID3D11DeviceContext *hw_ctx = NULL;
  HRESULT hr = make_device(D3D_DRIVER_TYPE_HARDWARE, &hw, &hw_ctx);
  if (hw_ctx) hw_ctx->Release();
  if (hw) hw->Release();
  if (SUCCEEDED(hr)) {
    run(D3D_DRIVER_TYPE_HARDWARE, "hardware", 20);
    run_v2(D3D_DRIVER_TYPE_HARDWARE, "hardware", 24);
    run_v2_mesh(D3D_DRIVER_TYPE_HARDWARE, "hardware", 27);
  } else if (no_hardware(hr)) {
    printf("iv_d3d11_e2e_test: hardware D3D11 adapter unavailable (hr=0x%08lx), WARP e2e %s\n", (unsigned long)hr,
           warp_failed ? "FAILED" : "verified");
  } else {
    printf("FAIL: hardware D3D11 device: hr=0x%08lx\n", (unsigned long)hr);
    CHECK(SUCCEEDED(hr));
  }
  // (every COM object of the runs released by now: the consumers closed, the producer's image and surface freed)
  if (SUCCEEDED(co_hr)) CoUninitialize();
  if (failed) {
    printf("iv_d3d11_e2e_test: %d of %d checks failed\n", failed, checks);
    return 1;
  }
  printf("iv_d3d11_e2e_test: ok (%d checks)\n", checks);
  return 0;
}
