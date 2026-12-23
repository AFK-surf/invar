// native/win_d3d_passes.h on its own, as a host without a window draws with it: built with d3d11.lib and
// d3dcompiler.lib alone (no window, swap chain, composition or host linked), on a WARP device of its own, a
// WinD3DCore and the passes drawing into a BGRA8 texture of the test's. Rounded rects and a banded one, a glyph from
// an atlas the test gives, an image the test resolves (kind 4), frosted (5) and liquid (6) glass, adaptive glass with
// a surface's state and without one (stateless), a blur layer (14/15), a part drawn again the same as the frame drawn
// cold, glass's textures refused (E_OUTOFMEMORY) without a crash or a leak, release again and again, and the device's
// references given back whole.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <d3d11.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "win_d3d_passes.h"
#include "win_d3d_mesh.h"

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

enum { W = 128, H = 128, MOST = 16, IMAGE_TID = 7 };

// What a host of the passes holds: its device, core, passes and their env, a surface's state, the atlas, an image,
// the vertex buffer and the target; what its hooks were asked.
struct Host {
  ID3D11Device *dev;
  ID3D11DeviceContext *ctx;
  WinD3DCore core;
  WinD3DPassEnv env;
  WinD3DPasses passes;
  WinD3DSurfaceState surf;
  ID3D11Texture2D *atlas, *image, *target;
  ID3D11ShaderResourceView *atlas_srv, *image_srv;
  ID3D11RenderTargetView *rtv;
  ID3D11Buffer *vbuf;
  float drawn[MOST * MB_INST];
  int resolve_image;
  int refuse_textures;
  int refused, flushes;
};

static ULONG refs_of(IUnknown *u) {
  u->AddRef();
  return u->Release();
}

static ID3D11ShaderResourceView *host_srv(void *user, int tid) {
  Host *h = (Host *)user;
  return tid == IMAGE_TID && h->resolve_image ? h->image_srv : NULL;
}

static HRESULT host_tex(void *user, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init,
                        ID3D11Texture2D **out) {
  Host *h = (Host *)user;
  if (h->refuse_textures) {
    h->refused++;
    *out = NULL;
    return E_OUTOFMEMORY;
  }
  return h->dev->CreateTexture2D(desc, init, out);
}

static void host_flush(void *user) { ((Host *)user)->flushes++; }

static ID3D11Texture2D *texture(Host *h, int w, int hh, int pages, UINT bind, const uint8_t *bgra) {
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)w;
  td.Height = (UINT)hh;
  td.MipLevels = 1;
  td.ArraySize = (UINT)pages;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = bind;
  D3D11_SUBRESOURCE_DATA sd = {bgra, (UINT)w * 4u, 0};
  ID3D11Texture2D *t = NULL;
  if (FAILED(h->dev->CreateTexture2D(&td, bgra ? &sd : NULL, &t))) return NULL;
  return t;
}

static bool host_open(Host *h) {
  memset(h, 0, sizeof *h);
  D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3,
                                 D3D11_SDK_VERSION, &h->dev, NULL, &h->ctx);
  if (FAILED(hr) || !h->dev || !h->ctx) {
    fprintf(stderr, "FAIL: WARP device: 0x%08lx\n", (unsigned long)hr);
    return false;
  }
  return true;
}

// The core, the test's atlas (64 × 64, one page: a glyph's 16 × 16 texels covered whole at its corner), its image
// (4 × 4 magenta), the vertex buffer, the target and the passes drawing with them.
static bool host_make(Host *h) {
  WinD3DCoreOpts o;
  win_d3d_core_opts_from_env(&o);
  o.cache_dir = L"";
  o.async_kinds = false;
  if (!win_d3d_core_init(&h->core, h->dev, &o)) return false;
  static uint8_t cover[64 * 64 * 4];
  memset(cover, 0, sizeof cover);
  for (int y = 0; y < 16; y++) memset(cover + (size_t)y * 64 * 4, 255, 16 * 4);
  h->atlas = texture(h, 64, 64, 1, D3D11_BIND_SHADER_RESOURCE, cover);
  D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
  vd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
  vd.Texture2DArray.MipLevels = 1;
  vd.Texture2DArray.ArraySize = 1;
  if (!h->atlas || FAILED(h->dev->CreateShaderResourceView(h->atlas, &vd, &h->atlas_srv))) return false;
  uint8_t magenta[4 * 4 * 4];
  for (int i = 0; i < 16; i++) magenta[i * 4] = 255, magenta[i * 4 + 1] = 0, magenta[i * 4 + 2] = 255, magenta[i * 4 + 3] = 255;
  h->image = texture(h, 4, 4, 1, D3D11_BIND_SHADER_RESOURCE, magenta);
  if (!h->image || FAILED(h->dev->CreateShaderResourceView(h->image, NULL, &h->image_srv))) return false;
  h->target = texture(h, W, H, 1, D3D11_BIND_RENDER_TARGET, NULL);
  if (!h->target || FAILED(h->dev->CreateRenderTargetView(h->target, NULL, &h->rtv))) return false;
  D3D11_BUFFER_DESC bd = {(UINT)((MOST + 1) * MB_INST * sizeof(float)), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER,
                          D3D11_CPU_ACCESS_WRITE, 0, 0};
  if (FAILED(h->dev->CreateBuffer(&bd, NULL, &h->vbuf))) return false;
  WinD3DPassEnv *e = &h->env;
  e->dev = h->dev;
  e->ctx = h->ctx;
  e->core = &h->core;
  e->atlas_srv = h->atlas_srv;
  e->atlas_side = 64;
  e->vbuf = h->vbuf;
  e->vw = W;
  e->vh = H;
  e->vscale = 1.0;
  e->fb_w = W;
  e->fb_h = H;
  e->surface = &h->surf;
  e->user = h;
  e->resolve_srv = host_srv;
  e->create_tex2d = host_tex;
  e->flush_atlas = host_flush;
  h->resolve_image = 1;
  win_d3d_passes_init(&h->passes, e);
  return true;
}

static void host_close(Host *h) {
  win_d3d_passes_release(&h->passes);
  win_d3d_surface_state_release(&h->surf);
  IUnknown *own[] = {h->rtv, h->target, h->image_srv, h->image, h->atlas_srv, h->atlas, h->vbuf};
  for (IUnknown *u : own)
    if (u) u->Release();
  win_d3d_core_release(&h->core);
  if (h->ctx) {
    h->ctx->ClearState();
    h->ctx->Flush();
  }
}

static void inst(float *p, double x, double y, double w, double h, double kind, double r, double g, double b,
                 double a, double tid) {
  memset(p, 0, MB_INST * sizeof(float));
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
}

// The frame `in` (count instances) drawn into the target as a host does: as the renderers take it (groups.h), packed
// into the vertex buffer with the ground's instance after it; whole, or only `parts` over what the target holds.
static int draw(Host *h, const float *in, int32_t count, const D3D11_RECT *parts = NULL, int n_parts = -1) {
  static const float bg[3] = {1.0f, 1.0f, 1.0f};
  count = mb_groups_floats_as(h->drawn, in, count, 1, NULL);
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(h->ctx->Map(h->vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return 0;
  float *f = (float *)m.pData;
  win_pack_insts(f, h->drawn, (size_t)count);
  float *gr = f + (size_t)count * MB_INST;
  memset(gr, 0, MB_INST * sizeof(float));
  gr[0] = gr[1] = -16.0f;
  gr[2] = (float)W + 32.0f;
  gr[3] = (float)H + 32.0f;
  gr[8] = bg[0], gr[9] = bg[1], gr[10] = bg[2], gr[11] = 1.0f;
  gr[16] = gr[17] = -1e9f;
  gr[18] = gr[19] = 1e9f;
  h->ctx->Unmap(h->vbuf, 0);
  memcpy(h->env.last_bg, bg, sizeof bg);
  if (h->env.surface) h->env.surface->ad_frame_serial++;
  h->passes.ad_cur_dt = 1.0 / 60.0;
  win_d3d_passes_encode_rects(&h->passes, h->rtv, W, H, count, bg, h->drawn, parts, n_parts);
  return count;
}

// The target read back, BGRA rows (freed by the caller).
static uint8_t *pixels(Host *h) {
  D3D11_TEXTURE2D_DESC td;
  h->target->GetDesc(&td);
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *st = NULL;
  if (FAILED(h->dev->CreateTexture2D(&td, NULL, &st))) return NULL;
  h->ctx->CopyResource(st, h->target);
  uint8_t *out = (uint8_t *)malloc((size_t)W * H * 4);
  D3D11_MAPPED_SUBRESOURCE m;
  if (out && SUCCEEDED(h->ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
    for (int y = 0; y < H; y++) memcpy(out + (size_t)y * W * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, W * 4);
    h->ctx->Unmap(st, 0);
  } else {
    free(out);
    out = NULL;
  }
  st->Release();
  return out;
}

// pixel (x, y): B, G, R, A
static const uint8_t *at(const uint8_t *px, int x, int y) { return px + ((size_t)y * W + x) * 4; }

static int differing(const uint8_t *a, const uint8_t *b) {
  int n = 0;
  for (size_t i = 0; i < (size_t)W * H * 4; i++) n += a[i] != b[i];
  return n;
}

// Rounded rects (their corners' radii, 36-39), one big enough to be drawn in strips (bands.h), a glyph and an image.
static int shapes(float *f, double glyph_r) {
  inst(f + 0 * MB_INST, 0, 0, W, H, 0, 1.0, 1.0, 1.0, 1.0, 0);
  inst(f + 1 * MB_INST, 8, 8, 40, 24, 0, 0.9, 0.1, 0.1, 1.0, 0);
  for (int k = 0; k < 4; k++) f[1 * MB_INST + 36 + k] = 8.0f;
  inst(f + 2 * MB_INST, 8, 64, 112, 56, 0, 0.1, 0.1, 0.9, 1.0, 0);
  for (int k = 0; k < 4; k++) f[2 * MB_INST + 36 + k] = 16.0f;
  inst(f + 3 * MB_INST, 60, 8, 16, 16, 1, glyph_r, 0.9, 0.1, 1.0, 0);
  f[3 * MB_INST + 14] = 16.0f;
  f[3 * MB_INST + 15] = 16.0f;
  inst(f + 4 * MB_INST, 84, 8, 24, 24, 4, 1.0, 1.0, 1.0, 1.0, IMAGE_TID);
  f[4 * MB_INST + 14] = 1.0f;
  f[4 * MB_INST + 15] = 1.0f;
  return 5;
}

// A red and a blue half under glass across their seam (x = 64): frosted (kind 5) or liquid (6, adaptive or not).
static int glass(float *f, int kind, int adaptive) {
  inst(f + 0 * MB_INST, 0, 0, 64, H, 0, 0.9, 0.1, 0.1, 1.0, 0);
  inst(f + 1 * MB_INST, 64, 0, 64, H, 0, 0.1, 0.2, 0.9, 1.0, 0);
  float *g = f + 2 * MB_INST;
  if (kind == 5) {
    inst(g, 24, 40, 80, 48, 5, 1.0, 1.0, 1.0, 0.3, -1);
    g[4] = 12.0f;
    g[7] = 6.0f;
  } else {
    inst(g, 32, 40, 64, 32, 6, 1.0, 1.0, 1.0, 0.404, -602);
    g[4] = 10.0f;
    g[7] = 2.0f;
    g[21] = 3.0f;
    if (adaptive) g[14] = -1.0f;
  }
  g[6] = 1.0f;
  g[15] = 1.0f;
  return 3;
}

static void test_shapes(Host *h) {
  float f[MOST * MB_INST];
  int n = shapes(f, 0.1);
  int flushes = h->flushes;
  CHECK(draw(h, f, n) == n);
  CHECK(h->flushes == flushes + 1);
  CHECK(h->passes.encode_missing == 0 && h->passes.encode_inst_submitted >= 4);
  uint8_t *px = pixels(h);
  CHECK(px != NULL);
  if (!px) return;
  const uint8_t *red = at(px, 28, 20), *corner = at(px, 8, 8), *band = at(px, 64, 92), *band_corner = at(px, 8, 64);
  const uint8_t *glyph = at(px, 68, 16), *image = at(px, 96, 20);
  printf("win_d3d_passes_test: red %d,%d,%d corner %d,%d,%d band %d,%d,%d glyph %d,%d,%d image %d,%d,%d\n", red[2],
         red[1], red[0], corner[2], corner[1], corner[0], band[2], band[1], band[0], glyph[2], glyph[1], glyph[0],
         image[2], image[1], image[0]);
  CHECK(red[2] > 200 && red[1] < 60 && red[0] < 60);
  CHECK(corner[2] > 200 && corner[1] > 200 && corner[0] > 200);
  CHECK(band[0] > 200 && band[2] < 60);
  CHECK(band_corner[2] > 200 && band_corner[1] > 200 && band_corner[0] > 200);
  CHECK(glyph[1] > 200 && glyph[2] < 60 && glyph[0] < 60);
  CHECK(image[2] > 200 && image[0] > 200 && image[1] < 60);
  free(px);
  // (an image the host has no view of yet: none drawn, the frame said to miss a picture)
  h->resolve_image = 0;
  draw(h, f, n);
  CHECK(h->passes.encode_missing == 1);
  px = pixels(h);
  if (px) CHECK(at(px, 96, 20)[1] > 200);
  free(px);
  h->resolve_image = 1;
}

// A part drawn again over the frame before: the same to the byte as the changed frame drawn cold, fewer drawn.
static void test_part_as_cold(Host *h) {
  float f[MOST * MB_INST];
  int n = shapes(f, 0.1);
  draw(h, f, n);
  int whole = h->passes.encode_inst_submitted;
  shapes(f, 0.8);
  D3D11_RECT part = {58, 6, 78, 26};
  draw(h, f, n, &part, 1);
  int in_part = h->passes.encode_inst_submitted;
  uint8_t *partial = pixels(h);
  draw(h, f, n);
  uint8_t *cold = pixels(h);
  CHECK(partial && cold);
  if (partial && cold) {
    int diff = differing(partial, cold);
    printf("win_d3d_passes_test: part drew %d of %d, %d bytes unlike cold\n", in_part, whole, diff);
    CHECK(diff == 0);
    CHECK(at(cold, 68, 16)[2] > 150);
  }
  CHECK(in_part < whole);
  free(partial);
  free(cold);
}

static void test_glass(Host *h) {
  float f[MOST * MB_INST];
  int n = glass(f, 5, 0);
  int blurs = h->passes.glass_blurs;
  draw(h, f, n);
  CHECK(h->passes.glass_blurs == blurs + 1 && h->passes.lv[0].t != NULL);
  uint8_t *first = pixels(h);
  // (the same frame again: its blur shown from its slot, not made again)
  draw(h, f, n);
  CHECK(h->passes.glass_blurs == blurs + 1);
  uint8_t *again = pixels(h);
  CHECK(first && again);
  if (first && again) {
    int under = at(first, 62, 64)[0], outside = at(first, 62, 20)[0];
    printf("win_d3d_passes_test: frosted seam B %d, outside %d\n", under, outside);
    CHECK(under > outside + 60);
    CHECK(differing(first, again) == 0);
  }
  free(first);
  free(again);

  // liquid glass, adaptive with the surface's state, then stateless (no surface)
  n = glass(f, 6, 1);
  draw(h, f, n);
  int active = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) active += h->surf.ad_slots[i].active;
  CHECK(active == 1 && h->surf.ad_tex[0].t != NULL && h->surf.ad_tex[1].t != NULL);
  CHECK(h->passes.encode_inst_submitted >= 3);
  uint8_t *stateful = pixels(h);
  WinD3DSurfaceState *was = h->env.surface;
  h->env.surface = NULL;
  draw(h, f, n);
  CHECK(h->passes.encode_inst_submitted >= 3);
  uint8_t *stateless = pixels(h);
  h->env.surface = was;
  CHECK(stateful && stateless);
  if (stateful && stateless) {
    const uint8_t *a = at(stateful, 64, 56), *b = at(stateless, 64, 56);
    printf("win_d3d_passes_test: liquid %d,%d,%d stateless %d,%d,%d\n", a[2], a[1], a[0], b[2], b[1], b[0]);
    CHECK(b[3] == 255 && at(stateless, 4, 4)[2] > 200);
  }
  free(stateful);
  free(stateless);
}

static void test_blur_layer(Host *h) {
  float f[MOST * MB_INST];
  inst(f + 0 * MB_INST, 0, 0, W, H, 0, 1.0, 1.0, 1.0, 1.0, 0);
  inst(f + 1 * MB_INST, 10, 10, 100, 100, 14, 0, 0, 0, 1.0, 0);
  f[1 * MB_INST + 7] = 3.0f;
  inst(f + 2 * MB_INST, 30, 30, 40, 40, 0, 0.9, 0.1, 0.1, 1.0, 0);
  inst(f + 3 * MB_INST, 0, 0, 0, 0, 15, 0, 0, 0, 1.0, 0);
  draw(h, f, 4);
  CHECK(h->passes.bl_lv[0].t != NULL && h->passes.bl_py[0].t != NULL);
  uint8_t *px = pixels(h);
  CHECK(px != NULL);
  if (px) {
    const uint8_t *mid = at(px, 50, 50), *edge = at(px, 30, 50);
    printf("win_d3d_passes_test: blur layer mid %d,%d,%d edge %d,%d,%d\n", mid[2], mid[1], mid[0], edge[2], edge[1],
           edge[0]);
    CHECK(mid[2] > 200 && mid[1] < 80);
    CHECK(edge[2] > 200 && edge[1] > 60 && edge[1] < 220);
  }
  free(px);
}

// Glass's textures refused (VRAM out): the glass left out, all else drawn, nothing held; given again, drawn.
static void test_refused(Host *h) {
  win_d3d_passes_release(&h->passes);
  win_d3d_surface_state_release(&h->surf);
  float f[MOST * MB_INST];
  int n = glass(f, 5, 0);
  h->refuse_textures = 1;
  h->refused = 0;
  draw(h, f, n);
  CHECK(h->refused > 0);
  CHECK(h->passes.lv[0].t == NULL && h->passes.lv_w == 0 && h->passes.gsrv == NULL);
  uint8_t *px = pixels(h);
  if (px) {
    printf("win_d3d_passes_test: refused: %d textures, seam B %d\n", h->refused, at(px, 62, 64)[0]);
    CHECK(at(px, 62, 64)[0] < 60 && at(px, 62, 64)[2] > 200);
  }
  free(px);
  h->refuse_textures = 0;
  draw(h, f, n);
  CHECK(h->passes.lv[0].t != NULL);
  px = pixels(h);
  if (px) CHECK(at(px, 62, 64)[0] > at(px, 62, 20)[0] + 60);
  free(px);
}

// Released again and again: nothing left, made anew as it draws.
static void test_release(Host *h) {
  win_d3d_passes_release(&h->passes);
  win_d3d_passes_release(&h->passes);
  win_d3d_surface_state_release(&h->surf);
  win_d3d_surface_state_release(&h->surf);
  win_d3d_surface_state_release(NULL);
  win_d3d_passes_release(NULL);
  const WinD3DPasses *p = &h->passes;
  CHECK(!p->lv[0].t && !p->lens_lv[0].t && !p->bl_lv[0].t && !p->bl_py[0].t && !p->bl_comp_vbuf && !p->under_now);
  for (int i = 0; i < MB_GLASS_SLOTS; i++) CHECK(!p->gslots[i].bt.t && !p->gslots[i].under);
  CHECK(!h->surf.ad_tex[0].t && !h->surf.ad_peak_tex.t && !h->surf.veil_tex[0].t);
  win_d3d_passes_init(&h->passes, &h->env);
  float f[MOST * MB_INST];
  draw(h, f, glass(f, 5, 0));
  CHECK(h->passes.lv[0].t != NULL);
}

struct MeshResolveLog {
  ID3D11ShaderResourceView *expect_stand;
  int calls;
  int32_t cmd[4];
  int32_t t0[4];
  int32_t t1[4];
  int stand_ok[4];
};

static void test_mesh_resolve_cb(void *user, int32_t cmd, int32_t t0, int32_t t1,
                                 ID3D11ShaderResourceView *srvs[2]) {
  MeshResolveLog *log = (MeshResolveLog *)user;
  if (log->calls < 4) {
    int k = log->calls;
    log->cmd[k] = cmd;
    log->t0[k] = t0;
    log->t1[k] = t1;
    log->stand_ok[k] = (srvs[0] == log->expect_stand && srvs[1] == log->expect_stand) ? 1 : 0;
  }
  log->calls++;
}

static void fill_mesh_cmd(float *c, int32_t io, int32_t ic, int32_t bv, int32_t t0, int32_t t1,
                          float alpha, float tr, float tg, float tb) {
  memset(c, 0, 24 * sizeof(float));
  c[0] = (float)io;
  c[1] = (float)ic;
  c[2] = (float)bv;
  c[3] = (float)t0;
  c[4] = (float)t1;
  c[5] = 0.0f;
  c[6] = 0.0f;
  c[7] = alpha;
  c[8] = 8.0f;
  c[9] = 8.0f;
  c[10] = 1.0f / 8.0f;
  c[11] = 1.0f / 8.0f;
  c[20] = tr;
  c[21] = tg;
  c[22] = tb;
}

static int read_tex_bgra(Host *h, ID3D11Texture2D *src, int w, int hh, uint8_t *out) {
  D3D11_TEXTURE2D_DESC td;
  src->GetDesc(&td);
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Texture2D *st = NULL;
  if (FAILED(h->dev->CreateTexture2D(&td, NULL, &st)) || !st) return 0;
  h->ctx->CopyResource(st, src);
  D3D11_MAPPED_SUBRESOURCE m;
  int ok = 0;
  if (SUCCEEDED(h->ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
    for (int y = 0; y < hh; y++) {
      memcpy(out + (size_t)y * (size_t)w * 4, (const uint8_t *)m.pData + (size_t)y * m.RowPitch, (size_t)w * 4);
    }
    h->ctx->Unmap(st, 0);
    ok = 1;
  }
  st->Release();
  return ok;
}

static int bgra_close(const uint8_t *p, int eb, int eg, int er, int ea) {
  return abs((int)p[0] - eb) <= 2 && abs((int)p[1] - eg) <= 2 &&
         abs((int)p[2] - er) <= 2 && abs((int)p[3] - ea) <= 2;
}

static void test_mesh_pass(Host *h) {
  // 1. Pipeline lifecycle: zeroed -> create -> ready -> release -> zeroed + idempotent release.
  WinD3DMeshPipe pipe;
  memset(&pipe, 0, sizeof(pipe));
  CHECK(!win_d3d_mesh_pipe_ready(&pipe));
  CHECK(SUCCEEDED(win_d3d_mesh_pipe_create(h->dev, &pipe)));
  CHECK(win_d3d_mesh_pipe_ready(&pipe));
  win_d3d_mesh_pipe_release(&pipe);
  CHECK(!win_d3d_mesh_pipe_ready(&pipe));
  CHECK(!pipe.vs && !pipe.ps && !pipe.il && !pipe.cb && !pipe.rs);
  for (int i = 0; i < 7; i++) CHECK(!pipe.blend[i]);
  win_d3d_mesh_pipe_release(&pipe);
  win_d3d_mesh_pipe_release(NULL);
  CHECK(SUCCEEDED(win_d3d_mesh_pipe_create(h->dev, &pipe)));
  CHECK(win_d3d_mesh_pipe_ready(&pipe));

  // 2. Buffer reserve (initial, grow, reuse) and write.
  ID3D11Buffer *vb = NULL, *ib = NULL;
  size_t vb_cap = 0, ib_cap = 0;
  CHECK(SUCCEEDED(win_d3d_mesh_buf_reserve(h->dev, &vb, &vb_cap, 65536, D3D11_BIND_VERTEX_BUFFER, 100)));
  CHECK(vb != NULL && vb_cap == 65536);
  if (vb) {
    D3D11_BUFFER_DESC bd;
    vb->GetDesc(&bd);
    CHECK(bd.ByteWidth == 65536 && bd.Usage == D3D11_USAGE_DYNAMIC &&
          bd.BindFlags == D3D11_BIND_VERTEX_BUFFER && bd.CPUAccessFlags == D3D11_CPU_ACCESS_WRITE);
  }
  CHECK(SUCCEEDED(win_d3d_mesh_buf_reserve(h->dev, &vb, &vb_cap, 65536, D3D11_BIND_VERTEX_BUFFER, 70000)));
  CHECK(vb != NULL && vb_cap == 131072);
  ID3D11Buffer *vb_kept = vb;
  CHECK(SUCCEEDED(win_d3d_mesh_buf_reserve(h->dev, &vb, &vb_cap, 65536, D3D11_BIND_VERTEX_BUFFER, 10)));
  CHECK(vb == vb_kept && vb_cap == 131072);

  const float verts[8 * 4] = {
      0.0f,  0.0f,  0.0f, 0.0f,
      16.0f, 0.0f,  1.0f, 0.0f,
      16.0f, 16.0f, 1.0f, 1.0f,
      0.0f,  16.0f, 0.0f, 1.0f,
      0.0f,  0.0f,  0.0f, 0.0f,
      8.0f,  0.0f,  0.5f, 0.0f,
      8.0f,  16.0f, 0.5f, 1.0f,
      0.0f,  16.0f, 0.0f, 1.0f,
  };
  const int32_t indices[6] = {0, 1, 2, 0, 2, 3};
  CHECK(SUCCEEDED(win_d3d_mesh_buf_reserve(h->dev, &ib, &ib_cap, 32768, D3D11_BIND_INDEX_BUFFER, sizeof(indices))));
  CHECK(ib != NULL && ib_cap == 32768);
  CHECK(SUCCEEDED(win_d3d_mesh_buf_write(h->ctx, vb, verts, sizeof(verts))));
  CHECK(SUCCEEDED(win_d3d_mesh_buf_write(h->ctx, ib, indices, sizeof(indices))));

  // 3. Draw + resolve callback contract (cmd 0 flat fill, cmd 1 stand_srv no-op, cmd 2 bad ic=0 skipped).
  ID3D11Texture2D *dst = texture(h, 16, 16, 1, D3D11_BIND_RENDER_TARGET, NULL);
  ID3D11RenderTargetView *dst_rtv = NULL;
  CHECK(dst != NULL && SUCCEEDED(h->dev->CreateRenderTargetView(dst, NULL, &dst_rtv)) && dst_rtv != NULL);
  if (dst && dst_rtv) {
    float cmds[3 * 24];
    fill_mesh_cmd(cmds + 0 * 24, 0, 6, 0, 0, 0, 0.5f, 0.4f, 0.5f, 0.6f);
    fill_mesh_cmd(cmds + 1 * 24, 0, 6, 0, 101, 202, 1.0f, 1.0f, 1.0f, 1.0f);
    fill_mesh_cmd(cmds + 2 * 24, 0, 0, 0, 303, 404, 1.0f, 1.0f, 1.0f, 1.0f);
    MeshResolveLog log;
    memset(&log, 0, sizeof(log));
    log.expect_stand = h->core.stand_srv;
    win_d3d_mesh_draw(h->ctx, &pipe, h->core.sampler, h->core.stand_srv, vb, ib, dst_rtv,
                      16, 16, 1, cmds, 3, 8, 6, test_mesh_resolve_cb, &log);
    CHECK(log.calls == 2);
    CHECK(log.cmd[0] == 0 && log.t0[0] == 0 && log.t1[0] == 0 && log.stand_ok[0] == 1);
    CHECK(log.cmd[1] == 1 && log.t0[1] == 101 && log.t1[1] == 202 && log.stand_ok[1] == 1);

    uint8_t px[16 * 16 * 4];
    memset(px, 0, sizeof(px));
    CHECK(read_tex_bgra(h, dst, 16, 16, px));
    CHECK(bgra_close(px + (8 * 16 + 2) * 4, 77, 64, 51, 128));
    CHECK(bgra_close(px + (8 * 16 + 12) * 4, 77, 64, 51, 128));

    // 4. clear == 0 preserves uncovered pixels; clear == 1 zeros uncovered pixels.
    float left_cmd[24];
    fill_mesh_cmd(left_cmd, 0, 6, 4, 0, 0, 1.0f, 0.8f, 0.4f, 0.2f);
    win_d3d_mesh_draw(h->ctx, &pipe, h->core.sampler, h->core.stand_srv, vb, ib, dst_rtv,
                      16, 16, 0, left_cmd, 1, 8, 6, NULL, NULL);
    CHECK(read_tex_bgra(h, dst, 16, 16, px));
    CHECK(bgra_close(px + (8 * 16 + 2) * 4, 51, 102, 204, 255));
    CHECK(bgra_close(px + (8 * 16 + 12) * 4, 77, 64, 51, 128));

    win_d3d_mesh_draw(h->ctx, &pipe, h->core.sampler, h->core.stand_srv, vb, ib, dst_rtv,
                      16, 16, 1, left_cmd, 1, 8, 6, NULL, NULL);
    CHECK(read_tex_bgra(h, dst, 16, 16, px));
    CHECK(bgra_close(px + (8 * 16 + 2) * 4, 51, 102, 204, 255));
    CHECK(bgra_close(px + (8 * 16 + 12) * 4, 0, 0, 0, 0));
  }

  ID3D11ShaderResourceView *nulls[2] = {NULL, NULL};
  h->ctx->PSSetShaderResources(0, 2, nulls);
  h->ctx->OMSetRenderTargets(0, NULL, NULL);
  h->ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
  h->ctx->RSSetState(h->core.raster);
  if (dst_rtv) dst_rtv->Release();
  if (dst) dst->Release();
  if (ib) ib->Release();
  if (vb) vb->Release();
  win_d3d_mesh_pipe_release(&pipe);
}

int main(void) {
  Host h;
  if (!host_open(&h)) return 1;
  ULONG before = refs_of(h.dev);
  CHECK(host_make(&h));
  if (!failed) {
    test_shapes(&h);
    test_part_as_cold(&h);
    test_glass(&h);
    test_blur_layer(&h);
    test_refused(&h);
    test_release(&h);
    test_mesh_pass(&h);
  }
  host_close(&h);
  ULONG after = refs_of(h.dev);
  printf("win_d3d_passes_test: device references %lu before, %lu after\n", (unsigned long)before,
         (unsigned long)after);
  CHECK(after == before);
  h.ctx->Release();
  h.dev->Release();
  if (failed) {
    fprintf(stderr, "win_d3d_passes_test: %d of %d checks failed\n", failed, checks);
    return 1;
  }
  printf("win_d3d_passes_test: ok (%d checks)\n", checks);
  return 0;
}
