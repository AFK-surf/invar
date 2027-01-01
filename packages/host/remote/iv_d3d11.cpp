// The remote device on Direct3D 11 (iv_gpu.h): a guest's packets replayed into a host's BGRA8 targets with the
// Windows renderer's own core and passes (win_d3d_core.h, win_d3d_passes.h), nothing of a window. Each surface keeps
// its replica of the guest's atlas and images, a lease holds what a frame drew from till the host retires it, and
// every texture the service makes is counted against live_bytes. Granted: IV_CAP_BACKDROP on wire v1, plus
// IV_CAP_SHADER (HLSL), IV_CAP_LAYER, IV_CAP_MESH, IV_CAP_GPU3D and IV_CAP_IMPORT on wire v2. A device removed or
// reset is IV_DEVICE_LOST, kept till the service is destroyed.
#include "iv_gpu.h"
// The retained groups' entry points (groups.h, through the passes) under names of their own, so the service links
// beside a producer that holds them (iv_host.c, remote_win.cpp); it never takes a group.
#define mb_host_groups_here iv_d3d11_groups_here
#define mb_host_group_drop iv_d3d11_group_drop
#define mb_host_group_set iv_d3d11_group_set
#define mb_host_ways_here iv_d3d11_ways_here
#define mb_host_group_way iv_d3d11_group_way
#define mb_host_self_drive iv_d3d11_self_drive
#include "../native/gpu3d_exec.h"
#include "../native/win_gpu3d_jobs.h"
#include "../native/win_d3d_core.h"
#include "../native/win_d3d_custom.h"
#include "../native/win_d3d_mesh.h"
#include "../native/win_d3d_passes.h"
#include "iv_g3d_late.h"
#undef mb_host_groups_here
#undef mb_host_group_drop
#undef mb_host_group_set
#undef mb_host_ways_here
#undef mb_host_group_way
#undef mb_host_self_drive
#include <stddef.h>

static_assert(IV_INSTANCE_FLOATS == MB_INST, "instance layout");
static_assert(IV_LAYER_TEX_BASE == MB_LAYER_TEX, "layer texture base");
static_assert(IV_G3D_CAP_SUPPORTED == MB_GPU3D_CAP_SUPPORTED &&
                  IV_G3D_CAP_MSAA_4X == MB_GPU3D_CAP_MSAA_4X &&
                  IV_G3D_CAP_FLOAT_TARGETS == MB_GPU3D_CAP_FLOAT_TARGETS &&
                  IV_G3D_CAP_FLOAT_MSAA == MB_GPU3D_CAP_FLOAT_MSAA &&
                  IV_G3D_CAP_DEPTH_SAMPLE == MB_GPU3D_CAP_DEPTH_SAMPLE &&
                  IV_G3D_CAP_DEPTH_RESOLVE_4X == MB_GPU3D_CAP_DEPTH_RESOLVE_4X &&
                  IV_G3D_CAP_BGRA8_TARGETS == MB_GPU3D_CAP_BGRA8_TARGETS,
              "wire 3D cap bits must match gpu3d_exec.h");
static_assert(IV_G3D_TARGET_FLOAT16 == MB_GPU3D_TARGET_FLOAT16 &&
                  IV_G3D_TARGET_DEPTH == MB_GPU3D_TARGET_DEPTH &&
                  IV_G3D_TARGET_MSAA_4X == MB_GPU3D_TARGET_MSAA_4X &&
                  IV_G3D_TARGET_MIPMAPS == MB_GPU3D_TARGET_MIPMAPS &&
                  IV_G3D_TARGET_DEPTH_ONLY == MB_GPU3D_TARGET_DEPTH_ONLY,
              "wire 3D target flag bits must match gpu3d_exec.h");

enum {
  IV_D3D11_SURFACES = 32,
  // The Windows producer's glyph page side (win_text.cpp mb_atlas_size): page p starts at y = p * IV_D3D11_ATLAS_SIDE.
  // One page starts at 1024 texels and doubles to what a patch reaches; two or more are this side each.
  IV_D3D11_ATLAS_SIDE = 4096,
  IV_D3D11_ATLAS_FIRST = 1024,
  IV_D3D11_ATLAS_FIRST_H = 256,
  IV_D3D11_ATLAS_PAGES = 32,  // atlas_pages.h MB_ATLAS_PAGES_MOST
  IV_D3D11_IMAGE_MAX_ID = 0xffffff,
  IV_D3D11_PARTS = 8,
  IV_D3D11_GLASS_IDLE = 180
};

// What a target was last drawn with by this service (its private data): a later frame based on that serial may
// draw only its damage over it.
static const GUID iv_d3d11_kept_guid = {0x6c1f0b8e, 0x3d2a, 0x4f61, {0x9b, 0x52, 0x1e, 0x7a, 0x40, 0xc3, 0x88, 0x15}};
struct IvKept {
  uint64_t nonce, generation, serial, redraw_gen;
  uint32_t surface;
  float scale;
};
static_assert(sizeof(IvKept) == 40, "IvKept has no padding");

// A replayed texture (an atlas, an image, or a service-wide layer): listed in a table and/or leased by slots.
struct IvRes {
  ID3D11Texture2D *t;
  ID3D11ShaderResourceView *srv;
  ID3D11RenderTargetView *rtv;
  size_t bytes;
  uint32_t w, h, pages, leases;
  int listed, f16, mips;
};
struct IvEntry {
  uint32_t id;
  IvRes *r;
};
struct IvLayer {
  uint32_t id;
  IvRes *r;
};
struct IvProgram {
  uint32_t id;
  ID3D11PixelShader *ps;
  char *src;
  uint32_t len;
};
struct IvOpFail {
  uint32_t reason, seq_lo, layer, aux;
};
// A surface's table as the packet leaves it: `r` what it holds now, `fresh` made anew (sized w × h × pages, `r`'s
// pages copied in), `pid` which entry an update wrote, `used` drawn from by the frame.
struct IvPlan {
  uint32_t id, w, h, pages, pid;
  IvRes *r, *made;
  int fresh, used;
};
struct IvSlot {
  int busy;
  uint64_t serial;
  ID3D11Texture2D *target;
  uint32_t n_uses;
  // (what the frame drew from, the old textures its grown atlas was copied from, and layers touched by ops/scene)
  IvRes *uses[2 * IV_MAX_TEXTURES + 2 * IV_MAX_LAYERS];
};
struct IvSurface {
  iv_base base;
  uint64_t last;
  uint32_t n;
  size_t bytes;
  IvEntry tex[IV_MAX_TEXTURES];
  IvSlot slot[IV_SLOTS];
  WinD3DSurfaceState state;
};
struct IvInter {
  ID3D11Texture2D *t;
  size_t bytes;
};
struct IvG3dBuf {
  uint32_t id;
  size_t bytes;
};
struct IvG3dStage {
  uint32_t id, usage, total, got;
  uint8_t *data;
};
struct IvG3dPipe {
  uint32_t id, len;
  int64_t handle;
  uint8_t *desc;
};

struct iv_gpu {
  ID3D11Device *dev;
  ID3D11DeviceContext *ctx;
  IUnknown *dev_id, *ctx_id;
  WinD3DCore core;
  WinD3DPassEnv env;
  WinD3DPasses passes;
  uint64_t epoch, nonce;
  uint32_t abi_version, capabilities;
  // live: the surfaces' tables; pending: what leases hold (each once); intermediates: the passes' own textures
  size_t live_bytes, bytes, pending;
  IvInter *inter;
  size_t n_inter, cap_inter;
  ID3D11Buffer *vbuf;
  size_t vbuf_cap;
  float *inst;
  size_t inst_cap;
  uint8_t *expand;
  size_t expand_cap;
  IvPlan plan[IV_MAX_TEXTURES];
  uint32_t n_plan;
  uint32_t upd_pid[IV_MAX_UPDATES];
  // the textures the packet copies from into grown ones, leased with its frame
  IvRes *copy_src[IV_MAX_TEXTURES];
  uint32_t n_copy;
  // service-wide shader programs, layers, and op/report state (V2 with IV_CAP_SHADER)
  IvLayer layers[IV_MAX_LAYERS];
  uint32_t n_layers;
  IvProgram programs[IV_MAX_PROGRAMS];
  uint32_t n_programs;
  ID3D11Buffer *custom_cb;
  ID3D11Texture2D *dummy_tex;
  ID3D11ShaderResourceView *dummy_srv;
  ID3D11Buffer *layer_vbuf;
  size_t layer_vbuf_cap;
  float *layer_inst;
  size_t layer_inst_cap;
  WinD3DMeshPipe mesh_pipe;
  int mesh_ready;
  ID3D11Buffer *mesh_vb, *mesh_ib;
  size_t mesh_vb_cap, mesh_ib_cap;
  uint32_t gpu3d_caps;
  const mb_gpu3d_host_api *g3d_real_api;
  mb_gpu3d_host_api g3d_api;
  mb_gpu3d_exec g3d_exec;
  int g3d_ready;
  iv_late g3d_late;
  int64_t g3d_last_rc;
  size_t g3d_live_buf_bytes, g3d_staging_bytes;
  IvG3dBuf g3d_bufs[IV_MAX_G3D_BUFFERS];
  uint32_t n_g3d_bufs;
  IvG3dStage g3d_stage[IV_MAX_G3D_BUFFERS];
  uint32_t n_g3d_stage;
  IvG3dPipe g3d_pipes[IV_MAX_G3D_PIPELINES];
  uint32_t n_g3d_pipes;
  uint64_t ops_applied, fail_total, redraw_gen, last_reported_ops;
  IvOpFail report_fails[IV_REPORT_MAX_RECORDS];
  uint32_t n_fails;
  int report_dirty, report_overflow;
  IvRes *track[2 * IV_MAX_LAYERS];
  uint32_t n_track;
  long custom_compiles;
  // the ground's alpha drawn last: kept blurs are of grounds at it
  float last_clear_a;
  // what the frame being drawn resolves through (the hooks') and what kept glass blurs are kept against
  IvSurface *cur;
  ID3D11ShaderResourceView *backdrop_srv;
  uint32_t backdrop_id;
  int32_t atlas_gen;
  uint64_t atlas_seq, image_seq;
  uint32_t last_surface;
  iv_result pass_error;
  int lost, glass_idle;
  IvSurface surfaces[IV_D3D11_SURFACES];
};

// Faults a test arms (IV_D3D11_TEST, iv_d3d11_test_fault and iv_d3d11_test_fault_after): the call at `at` answers
// the armed HRESULT instead of being made, from its first reach or once it has been reached `skip` times. Built
// without IV_D3D11_TEST there is nothing to arm: fault() is S_OK, a constant, and no hook is exported.
enum {
  IV_D3D11_FAULT_REMOVED = 1,  // GetDeviceRemovedReason
  IV_D3D11_FAULT_RES_TEXTURE,  // a replayed texture's CreateTexture2D (res_make)
  IV_D3D11_FAULT_RES_VIEW,     // its CreateShaderResourceView
  IV_D3D11_FAULT_PASS_TEXTURE, // a pass's own texture (hook_create_tex)
  IV_D3D11_FAULT_VBUF,         // the instance buffer's CreateBuffer (ensure_vbuf)
  IV_D3D11_FAULT_MAP,          // its Map
  IV_D3D11_FAULT_RTV,          // the target's CreateRenderTargetView
  IV_D3D11_FAULT_BACKDROP,     // the backdrop's CreateShaderResourceView
  IV_D3D11_FAULT_PASS_LOST,    // the passes told of a lost device (hook_device_lost) as they encode
  IV_D3D11_FAULT_CORE,         // win_d3d_core_init
  IV_D3D11_FAULT_LAYER_TEX,    // a layer's CreateTexture2D (layer_make)
  IV_D3D11_FAULT_LAYER_RTV,    // a layer's CreateRenderTargetView
  IV_D3D11_FAULT_LAYER_SRV,    // a layer's CreateShaderResourceView
  IV_D3D11_FAULT_CUSTOM_CB,    // custom shader constant buffer (ensure_custom_cb)
  IV_D3D11_FAULT_DUMMY_TEX,    // 1x1 transparent fallback texture/SRV (ensure_dummy_srv)
  IV_D3D11_FAULT_CUSTOM_COMPILE,  // custom shader compile (exec_ops IV_OP_PROGRAM)
  IV_D3D11_FAULT_LAYER_VBUF,   // offscreen layer instance buffer CreateBuffer (ensure_layer_vbuf)
  IV_D3D11_FAULT_LAYER_MAP,    // offscreen layer instance buffer Map
  IV_D3D11_FAULT_MESH_PIPE,    // mesh pipeline compile/create (exec_ops IV_OP_MESH_DRAW)
  IV_D3D11_FAULT_MESH_BUF,     // mesh dynamic vertex/index buffer CreateBuffer
  IV_D3D11_FAULT_MESH_MAP,     // mesh dynamic vertex/index buffer Map
  IV_D3D11_FAULT_G3D_STAGE,    // 3D buffer staging malloc/realloc (exec_ops IV_OP_G3D_BUFFER)
};
#ifdef IV_D3D11_TEST
static int fault_at, fault_skip, fault_hits;
static int fault_calls[32];
static HRESULT fault_hr;
static int poison_next_mesh_dst;
static unsigned lent_misc_next;
extern "C" void iv_d3d11_test_lent_misc_next(unsigned flags) { lent_misc_next = flags; }
static HRESULT fault(int at) {
  if (at > 0 && at < 32) ++fault_calls[at];
  if (fault_at != at) return S_OK;
  if (fault_skip > 0) {
    --fault_skip;
    return S_OK;
  }
  if (FAILED(fault_hr)) ++fault_hits;
  return fault_hr;
}
// (the first `skip` reaches of `at` made as usual, every later one answered `hr`)
extern "C" void iv_d3d11_test_fault_after(int at, long hr, int skip) {
  fault_at = at;
  fault_hr = (HRESULT)hr;
  fault_skip = skip > 0 ? skip : 0;
  if (at != 0) fault_hits = 0;
}
extern "C" void iv_d3d11_test_fault(int at, long hr) { iv_d3d11_test_fault_after(at, hr, 0); }
extern "C" int iv_d3d11_test_fault_hits(void) {
  int h = fault_hits;
  fault_hits = 0;
  return h;
}
extern "C" int iv_d3d11_test_fault_calls(int at) {
  if (at <= 0 || at >= 32) return 0;
  int c = fault_calls[at];
  fault_calls[at] = 0;
  return c;
}
#else
#define fault(at) S_OK
#endif

static int is_device_lost_hr(HRESULT hr) { return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET; }

static HRESULT removed_reason(ID3D11Device *dev) {
  HRESULT hr = fault(IV_D3D11_FAULT_REMOVED);
  return FAILED(hr) ? hr : dev->GetDeviceRemovedReason();
}

// What is left of `cap` once `used` is taken (0 when none is).
static size_t room(size_t cap, size_t used) { return used < cap ? cap - used : 0; }

// Whether the device is lost (said by a call or by the device), kept once it is.
static int device_removed(iv_gpu *g) {
  if (!g->lost && removed_reason(g->dev) != S_OK) g->lost = 1;
  return g->lost;
}

// A failed call's result taken in: lost when it or the device says so.
static int lost_by(iv_gpu *g, HRESULT hr) {
  if (is_device_lost_hr(hr)) g->lost = 1;
  return device_removed(g);
}

static IUnknown *ident(void *o) {
  IUnknown *u = NULL;
  if (o && SUCCEEDED(((IUnknown *)o)->QueryInterface(__uuidof(IUnknown), (void **)&u)) && u) u->Release();
  return u;
}

static ID3D11Texture2D *texture_of(void *o) {
  ID3D11Texture2D *t = NULL;
  if (o && FAILED(((IUnknown *)o)->QueryInterface(__uuidof(ID3D11Texture2D), (void **)&t))) t = NULL;
  return t;
}

static int on_device(iv_gpu *g, ID3D11DeviceChild *c) {
  ID3D11Device *d = NULL;
  c->GetDevice(&d);
  int same = d && ident(d) == g->dev_id;
  if (d) d->Release();
  return same;
}

static int ctx_on(ID3D11DeviceContext *ctx, ID3D11Device *dev) {
  ID3D11Device *d = NULL;
  ctx->GetDevice(&d);
  int same = d && ident(d) == ident(dev);
  if (d) d->Release();
  return same;
}

static IvSurface *find_surface(iv_gpu *g, uint32_t surface) {
  if (!g || !surface) return NULL;
  for (int i = 0; i < IV_D3D11_SURFACES; ++i)
    if (g->surfaces[i].base.surface == surface) return &g->surfaces[i];
  return NULL;
}

static int busy(const IvSurface *s) {
  for (int i = 0; i < IV_SLOTS; ++i)
    if (s->slot[i].busy) return 1;
  return 0;
}

static void res_maybe_free(IvRes *r) {
  if (!r || r->listed || r->leases) return;
  if (r->rtv) r->rtv->Release();
  if (r->srv) r->srv->Release();
  if (r->t) r->t->Release();
  free(r);
}

static IvRes *res_make(iv_gpu *g, uint32_t w, uint32_t h, uint32_t pages, int array) {
  IvRes *r = (IvRes *)calloc(1, sizeof *r);
  if (!r) return NULL;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = w;
  td.Height = h;
  td.MipLevels = 1;
  td.ArraySize = pages;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SHADER_RESOURCE_VIEW_DESC vd = {};
  vd.Format = td.Format;
  if (array) {
    vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
    vd.Texture2DArray.MipLevels = 1;
    vd.Texture2DArray.ArraySize = pages;
  } else {
    vd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    vd.Texture2D.MipLevels = 1;
  }
  HRESULT hr = fault(IV_D3D11_FAULT_RES_TEXTURE);
  if (SUCCEEDED(hr)) hr = g->dev->CreateTexture2D(&td, NULL, &r->t);
  if (SUCCEEDED(hr) && r->t) {
    hr = fault(IV_D3D11_FAULT_RES_VIEW);
    if (SUCCEEDED(hr)) hr = g->dev->CreateShaderResourceView(r->t, &vd, &r->srv);
  }
  if (FAILED(hr) || !r->t || !r->srv) {
    // (a lost device marked: the packet fails with IV_DEVICE_LOST, not IV_NO_SPACE)
    lost_by(g, hr);
    res_maybe_free(r);
    return NULL;
  }
  r->w = w;
  r->h = h;
  r->pages = pages;
  r->bytes = (size_t)w * h * pages * 4;
  return r;
}

static IvRes *table_find(const IvSurface *s, uint32_t id) {
  uint32_t lo = 0, hi = s ? s->n : 0;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if (s->tex[mid].id == id) return s->tex[mid].r;
    if (s->tex[mid].id < id) lo = mid + 1;
    else hi = mid;
  }
  return NULL;
}

static IvPlan *plan_find(iv_gpu *g, uint32_t id, uint32_t *at) {
  uint32_t lo = 0, hi = g->n_plan;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if (g->plan[mid].id == id) {
      if (at) *at = mid;
      return &g->plan[mid];
    }
    if (g->plan[mid].id < id) lo = mid + 1;
    else hi = mid;
  }
  if (at) *at = lo;
  return NULL;
}

// The surface's replica let go of (what leases hold kept till they retire): the next packet replays it whole.
static void reset_surface(iv_gpu *g, IvSurface *s) {
  for (uint32_t i = 0; i < s->n; ++i) {
    s->tex[i].r->listed = 0;
    res_maybe_free(s->tex[i].r);
  }
  s->n = 0;
  g->bytes -= s->bytes;
  s->bytes = 0;
  s->base.serial = 0;
  win_d3d_surface_state_release(&s->state);
  ++g->atlas_seq;
  ++g->image_seq;
}

static void slot_release(iv_gpu *g, IvSlot *slot) {
  for (uint32_t i = 0; i < slot->n_uses; ++i) {
    IvRes *r = slot->uses[i];
    if (--r->leases == 0) {
      g->pending -= r->bytes;
      res_maybe_free(r);
    }
  }
  if (slot->target) slot->target->Release();
  slot->target = NULL;
  slot->n_uses = 0;
  slot->busy = 0;
}

// What the host may have left on its context that the passes never set and would silently drop draws, copies or
// clears: geometry, hull and domain shaders, stream output and predication.
static void host_state_off(iv_gpu *g) {
  g->ctx->SetPredication(NULL, FALSE);
  g->ctx->GSSetShader(NULL, NULL, 0);
  g->ctx->HSSetShader(NULL, NULL, 0);
  g->ctx->DSSetShader(NULL, NULL, 0);
  g->ctx->SOSetTargets(0, NULL, NULL);
}

// The copy sources' temporary leases (taken before commit_plan so it frees none) given back.
static void copy_src_let_go(iv_gpu *g) {
  for (uint32_t i = 0; i < g->n_copy; ++i) {
    IvRes *r = g->copy_src[i];
    if (--r->leases == 0) {
      g->pending -= r->bytes;
      res_maybe_free(r);
    }
  }
  g->n_copy = 0;
}

static int track_layer(iv_gpu *g, IvRes *r, size_t reserve) {
  if (!r) return 1;
  for (uint32_t i = 0; i < g->n_track; ++i)
    if (g->track[i] == r) return 1;
  if (g->n_track >= 2 * IV_MAX_LAYERS) return 0;
  if (r->leases == 0) {
    if (r->bytes > room(g->live_bytes, g->pending + reserve)) return 0;
    g->pending += r->bytes;
  }
  r->leases++;
  g->track[g->n_track++] = r;
  return 1;
}

static void track_let_go(iv_gpu *g) {
  for (uint32_t i = 0; i < g->n_track; ++i) {
    IvRes *r = g->track[i];
    if (--r->leases == 0) {
      g->pending -= r->bytes;
      res_maybe_free(r);
    }
  }
  g->n_track = 0;
}

static int use_surface(iv_gpu *g, IvPlan *p, size_t *reserve) {
  if (!p || p->used) return 1;
  if (p->r->leases == 0) {
    if (p->r->bytes > room(g->live_bytes, g->pending + *reserve)) return 0;
    *reserve += p->r->bytes;
  }
  p->used = 1;
  return 1;
}

static IvLayer *layer_find(iv_gpu *g, uint32_t id, uint32_t *at);

// ---- the passes' hooks ----

static ID3D11ShaderResourceView *hook_srv(void *user, int tid) {
  iv_gpu *g = (iv_gpu *)user;
  if (g->backdrop_srv && tid > 0 && (uint32_t)tid == g->backdrop_id) return g->backdrop_srv;
  if (tid > MB_LAYER_TEX && (g->capabilities & IV_CAP_SHADER)) {
    IvLayer *l = layer_find(g, (uint32_t)tid - MB_LAYER_TEX, NULL);
    return l ? l->r->srv : NULL;
  }
  IvRes *r = tid > 0 ? table_find(g->cur, (uint32_t)tid) : NULL;
  return r ? r->srv : NULL;
}

static void hook_cache_gen(void *user, WinD3DCacheGen *out) {
  iv_gpu *g = (iv_gpu *)user;
  out->atlas_gen = g->atlas_gen;
  out->atlas_overwrite_seq = g->atlas_seq;
  out->image_free_seq = g->image_seq;
}

static size_t inter_live(iv_gpu *g) {
  size_t live = 0, kept = 0;
  for (size_t i = 0; i < g->n_inter; ++i) {
    IvInter it = g->inter[i];
    it.t->AddRef();
    if (it.t->Release() == 1) {
      it.t->Release();
      continue;
    }
    g->inter[kept++] = it;
    live += it.bytes;
  }
  g->n_inter = kept;
  return live;
}

// The passes' own textures (glass levels, kept blurs, adaptive state, blur layers), one reference kept here to count
// them till they let go of theirs; past live_bytes refused, the frame failed with IV_LIMIT.
static HRESULT hook_create_tex(void *user, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init,
                               ID3D11Texture2D **out) {
  iv_gpu *g = (iv_gpu *)user;
  *out = NULL;
  DXGI_FORMAT f = desc->Format;
  size_t bpp = f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R10G10B10A2_UNORM
                   ? 4 : 16;
  size_t bytes = (size_t)desc->Width * desc->Height * (desc->ArraySize ? desc->ArraySize : 1) * bpp *
                 (desc->MipLevels == 1 ? 1 : 2);
  size_t live = inter_live(g);
  if (!bytes || bytes > room(g->live_bytes, live)) {
    if (g->pass_error == IV_OK) g->pass_error = IV_LIMIT;
    return E_OUTOFMEMORY;
  }
  if (g->n_inter == g->cap_inter) {
    size_t cap = g->cap_inter ? g->cap_inter * 2 : 32;
    IvInter *grown = (IvInter *)realloc(g->inter, cap * sizeof *grown);
    if (!grown) {
      if (g->pass_error == IV_OK) g->pass_error = IV_NO_SPACE;
      return E_OUTOFMEMORY;
    }
    g->inter = grown;
    g->cap_inter = cap;
  }
  HRESULT hr = fault(IV_D3D11_FAULT_PASS_TEXTURE);
  if (SUCCEEDED(hr)) hr = g->dev->CreateTexture2D(desc, init, out);
  if (FAILED(hr) || !*out) {
    if (lost_by(g, hr)) g->pass_error = IV_DEVICE_LOST;
    else if (g->pass_error == IV_OK) g->pass_error = IV_NO_SPACE;
    return FAILED(hr) ? hr : E_FAIL;
  }
  (*out)->AddRef();
  g->inter[g->n_inter].t = *out;
  g->inter[g->n_inter++].bytes = bytes;
  return hr;
}

// (said first, over any other failure of the frame)
static void hook_device_lost(void *user, HRESULT) {
  iv_gpu *g = (iv_gpu *)user;
  g->lost = 1;
  g->pass_error = IV_DEVICE_LOST;
}

// ---- the service ----

// Serial per-call context for the 6 wrapped gpu3d_host_api creation/pass entry points.
static iv_gpu *g3d_cur = NULL;

struct G3dCurGuard {
  iv_gpu *prev;
  explicit G3dCurGuard(iv_gpu *g) : prev(g3d_cur) { g3d_cur = g; }
  ~G3dCurGuard() { g3d_cur = prev; }
};

static int64_t g3d_wrap_buffer_new(int64_t dev, int usage, const void *data, int64_t len, char **err) {
  if (!g3d_cur || !g3d_cur->g3d_real_api) return -7;
  int64_t rc = g3d_cur->g3d_real_api->buffer_new(dev, usage, data, len, err);
  if (rc < 0) g3d_cur->g3d_last_rc = rc;
  return rc;
}

static int64_t g3d_wrap_sampler_new(int64_t dev, int wrap_s, int wrap_t, int mag_f, int min_f, int cmp_f, char **err) {
  if (!g3d_cur || !g3d_cur->g3d_real_api) return -7;
  int64_t rc = g3d_cur->g3d_real_api->sampler_new(dev, wrap_s, wrap_t, mag_f, min_f, cmp_f, err);
  if (rc < 0) g3d_cur->g3d_last_rc = rc;
  return rc;
}

static int64_t g3d_wrap_pipeline_new(int64_t dev, const void *desc, int64_t len, char **err) {
  if (!g3d_cur || !g3d_cur->g3d_real_api) return -7;
  int64_t rc = g3d_cur->g3d_real_api->pipeline_new(dev, desc, len, err);
  if (rc < 0) g3d_cur->g3d_last_rc = rc;
  return rc;
}

static int64_t g3d_wrap_rt_wrap(int64_t dev, const mb_gpu3d_host_texture *color, int depth_fmt, int samples, char **err) {
  if (!g3d_cur || !g3d_cur->g3d_real_api) return -7;
  int64_t rc = g3d_cur->g3d_real_api->rt_wrap(dev, color, depth_fmt, samples, err);
  if (rc < 0) g3d_cur->g3d_last_rc = rc;
  return rc;
}

static int64_t g3d_wrap_texture_wrap(int64_t dev, const mb_gpu3d_host_texture *tex, char **err) {
  if (!g3d_cur || !g3d_cur->g3d_real_api) return -7;
  int64_t rc = g3d_cur->g3d_real_api->texture_wrap(dev, tex, err);
  if (rc < 0) g3d_cur->g3d_last_rc = rc;
  return rc;
}

static int g3d_wrap_render_pass_host(int64_t dev, int64_t rt, const void *pass, int64_t len, void *host_cmd,
                                     char **err) {
  if (!g3d_cur || !g3d_cur->g3d_real_api) return -7;
  int rc = g3d_cur->g3d_real_api->render_pass_host(dev, rt, pass, len, host_cmd, err);
  if (rc < 0) g3d_cur->g3d_last_rc = (int64_t)rc;
  return rc;
}

template <typename T>
static T *g3d_table_find(T *arr, uint32_t n, uint32_t id, uint32_t *at) {
  uint32_t lo = 0, hi = n;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if (arr[mid].id == id) {
      if (at) *at = mid;
      return &arr[mid];
    }
    if (arr[mid].id < id) lo = mid + 1;
    else hi = mid;
  }
  if (at) *at = lo;
  return NULL;
}

static void g3d_stage_drop(iv_gpu *g, uint32_t id) {
  uint32_t at = 0;
  IvG3dStage *st = g3d_table_find(g->g3d_stage, g->n_g3d_stage, id, &at);
  if (!st) return;
  g->g3d_staging_bytes -= (size_t)st->got;
  free(st->data);
  memmove(&g->g3d_stage[at], &g->g3d_stage[at + 1], (size_t)(--g->n_g3d_stage - at) * sizeof *st);
}

static void g3d_stage_clear_all(iv_gpu *g) {
  for (uint32_t i = 0; i < g->n_g3d_stage; ++i) free(g->g3d_stage[i].data);
  g->n_g3d_stage = 0;
  g->g3d_staging_bytes = 0;
}

static void g3d_buf_drop(iv_gpu *g, uint32_t id) {
  uint32_t at = 0;
  IvG3dBuf *b = g3d_table_find(g->g3d_bufs, g->n_g3d_bufs, id, &at);
  if (b) {
    g->g3d_live_buf_bytes -= b->bytes;
    memmove(&g->g3d_bufs[at], &g->g3d_bufs[at + 1], (size_t)(--g->n_g3d_bufs - at) * sizeof *b);
  }
  if (g->g3d_ready) mb_gpu3d_exec_buffer_destroy(&g->g3d_exec, (int32_t)id);
}

static void g3d_buf_set(iv_gpu *g, uint32_t id, size_t bytes) {
  uint32_t at = 0;
  IvG3dBuf *b = g3d_table_find(g->g3d_bufs, g->n_g3d_bufs, id, &at);
  if (b) {
    g->g3d_live_buf_bytes = g->g3d_live_buf_bytes - b->bytes + bytes;
    b->bytes = bytes;
  } else if (g->n_g3d_bufs < IV_MAX_G3D_BUFFERS) {
    g->g3d_live_buf_bytes += bytes;
    memmove(&g->g3d_bufs[at + 1], &g->g3d_bufs[at], (size_t)(g->n_g3d_bufs++ - at) * sizeof *b);
    g->g3d_bufs[at] = {id, bytes};
  }
}

static void g3d_pipe_drop_desc(iv_gpu *g, uint32_t id) {
  uint32_t at = 0;
  IvG3dPipe *p = g3d_table_find(g->g3d_pipes, g->n_g3d_pipes, id, &at);
  if (!p) return;
  free(p->desc);
  memmove(&g->g3d_pipes[at], &g->g3d_pipes[at + 1], (size_t)(--g->n_g3d_pipes - at) * sizeof *p);
}

static void g3d_pipes_clear_all(iv_gpu *g) {
  for (uint32_t i = 0; i < g->n_g3d_pipes; ++i) free(g->g3d_pipes[i].desc);
  g->n_g3d_pipes = 0;
}

static void g3d_pipe_store_desc(iv_gpu *g, uint32_t id, int64_t handle, const uint8_t *data, uint32_t len) {
  uint8_t *copy = (uint8_t *)malloc(len);
  if (!copy) {
    g3d_pipe_drop_desc(g, id);
    return;
  }
  memcpy(copy, data, len);
  uint32_t at = 0;
  IvG3dPipe *p = g3d_table_find(g->g3d_pipes, g->n_g3d_pipes, id, &at);
  if (p) {
    free(p->desc);
    p->len = len;
    p->handle = handle;
    p->desc = copy;
  } else if (g->n_g3d_pipes < IV_MAX_G3D_PIPELINES) {
    memmove(&g->g3d_pipes[at + 1], &g->g3d_pipes[at], (size_t)(g->n_g3d_pipes++ - at) * sizeof *p);
    g->g3d_pipes[at] = {id, len, handle, copy};
  } else {
    free(copy);
  }
}

static constexpr uint32_t IV_G3D_BUF_USAGE_UNIFORM = 3u;
static constexpr uint32_t IV_G3D_UNIFORM_MAX = D3D11_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16u;

static int g3d_rc_is_content(int64_t rc) { return rc == -4 || rc == -5 || rc == -6; }

static int g3d_rc_is_lost(iv_gpu *g) {
  if (g->g3d_last_rc == -2 || device_removed(g)) {
    g->lost = 1;
    return 1;
  }
  return 0;
}

extern "C" iv_result iv_gpu_create(const iv_gpu_device *d, iv_gpu **out) {
  if (iv_in_wake) return IV_BUSY;
  if (!d || !out || d->struct_size < offsetof(iv_gpu_device, gpu3d_api) || !d->epoch) return IV_INVALID;
  uint64_t live_bytes = IV_GPU_LIVE_BYTES;
  if (d->struct_size >= offsetof(iv_gpu_device, live_bytes) + sizeof(d->live_bytes) && d->live_bytes != 0) {
    if (d->live_bytes < (uint64_t)IV_GPU_LIVE_BYTES || d->live_bytes > (uint64_t)IV_GPU_LIVE_BYTES_MAX)
      return IV_INVALID;
    live_bytes = d->live_bytes;
  }
  if (d->backend != IV_GPU_D3D11 || (d->abi_version != IV_WIRE_V1 && d->abi_version != IV_WIRE_V2))
    return IV_UNSUPPORTED;
  if (d->abi_version == IV_WIRE_V1) {
    if (d->capabilities & ~(uint32_t)IV_CAP_BACKDROP) return IV_UNSUPPORTED;
  } else {
    uint32_t allowed = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT;
    if (d->capabilities & ~allowed) return IV_UNSUPPORTED;
    if ((d->capabilities & (IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_IMPORT)) && !(d->capabilities & IV_CAP_SHADER))
      return IV_UNSUPPORTED;
    if ((d->capabilities & IV_CAP_GPU3D) &&
        ((d->capabilities & (IV_CAP_SHADER | IV_CAP_LAYER)) != (IV_CAP_SHADER | IV_CAP_LAYER)))
      return IV_UNSUPPORTED;
  }
  ID3D11Device *dev = NULL;
  ID3D11DeviceContext *ctx = NULL;
  void *nd = d->native.d3d11.device, *nc = d->native.d3d11.context;
  if (!nd || !nc || FAILED(((IUnknown *)nd)->QueryInterface(__uuidof(ID3D11Device), (void **)&dev)) ||
      FAILED(((IUnknown *)nc)->QueryInterface(__uuidof(ID3D11DeviceContext), (void **)&ctx)) ||
      ctx->GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE || !ctx_on(ctx, dev)) {
    if (ctx) ctx->Release();
    if (dev) dev->Release();
    return IV_INVALID;
  }
  if (removed_reason(dev) != S_OK) {
    ctx->Release();
    dev->Release();
    return IV_DEVICE_LOST;
  }
  iv_gpu *g = (iv_gpu *)calloc(1, sizeof *g);
  if (!g) {
    ctx->Release();
    dev->Release();
    return IV_NO_SPACE;
  }
  g->dev = dev;
  g->ctx = ctx;
  g->dev_id = ident(dev);
  g->ctx_id = ident(ctx);
  g->epoch = d->epoch;
  LARGE_INTEGER qpc;
  QueryPerformanceCounter(&qpc);
  g->nonce = ((uint64_t)(uintptr_t)g * 0x9e3779b97f4a7c15ull) ^ (uint64_t)qpc.QuadPart ^ d->epoch;
  if (!g->nonce) g->nonce = 1;
  g->abi_version = d->abi_version;
  g->capabilities = d->capabilities;
  g->live_bytes = (size_t)live_bytes;
  g->last_clear_a = -1.0f;
  WinD3DCoreOpts o;
  win_d3d_core_opts_from_env(&o);
  o.cache_dir = L"";
  o.async_kinds = false;
  HRESULT core_hr = fault(IV_D3D11_FAULT_CORE);
  if (FAILED(core_hr) || !win_d3d_core_init(&g->core, dev, &o)) {
    // (the pipelines not made on a device lost while they were: the device's loss said, not a lack of support)
    iv_result why = is_device_lost_hr(core_hr) || removed_reason(dev) != S_OK ? IV_DEVICE_LOST : IV_UNSUPPORTED;
    ctx->Release();
    dev->Release();
    free(g);
    return why;
  }
  WinD3DPassEnv *e = &g->env;
  e->dev = dev;
  e->ctx = ctx;
  e->core = &g->core;
  e->user = g;
  e->resolve_srv = hook_srv;
  e->cache_gen = hook_cache_gen;
  e->create_tex2d = hook_create_tex;
  e->on_device_lost = hook_device_lost;
  win_d3d_passes_init(&g->passes, e);
  if (d->capabilities & IV_CAP_GPU3D) {
    g->report_dirty = 1;
    const mb_gpu3d_host_api *raw_api =
        d->struct_size >= offsetof(iv_gpu_device, gpu3d_api) + sizeof(d->gpu3d_api)
            ? (const mb_gpu3d_host_api *)d->gpu3d_api
            : NULL;
    if (raw_api && mb_gpu3d_api_valid(raw_api)) {
      g->g3d_real_api = raw_api;
      mb_gpu3d_api_copy_without_jobs(&g->g3d_api, raw_api);
      g->g3d_api.buffer_new = g3d_wrap_buffer_new;
      g->g3d_api.sampler_new = g3d_wrap_sampler_new;
      g->g3d_api.pipeline_new = g3d_wrap_pipeline_new;
      g->g3d_api.rt_wrap = g3d_wrap_rt_wrap;
      g->g3d_api.texture_wrap = g3d_wrap_texture_wrap;
      g->g3d_api.render_pass_host = g3d_wrap_render_pass_host;
      if (mb_gpu3d_exec_init(&g->g3d_exec, &g->g3d_api, MB_GPU3D_HOST_D3D11, (void *)dev, (void *)ctx,
                             MB_GPU3D_FMT_BGRA8_UNORM, MB_LAYER_TEX)) {
        g->g3d_ready = 1;
        uint32_t raw_caps = (uint32_t)mb_gpu3d_exec_caps_bits(&g->g3d_exec);
        uint32_t masked = raw_caps & (uint32_t)(MB_GPU3D_CAP_SUPPORTED | MB_GPU3D_CAP_MSAA_4X |
                                                MB_GPU3D_CAP_FLOAT_TARGETS | MB_GPU3D_CAP_FLOAT_MSAA |
                                                MB_GPU3D_CAP_BGRA8_TARGETS);
        UINT msaa_q = 0;
        if (FAILED(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, 4, &msaa_q)) || msaa_q == 0) {
          masked &= ~(uint32_t)MB_GPU3D_CAP_MSAA_4X;
        }
        if ((masked & MB_GPU3D_CAP_SUPPORTED) &&
            iv_late_begin(&g->g3d_late, raw_api, &g->g3d_exec, win_gpu3d_spawn)) {
          masked |= (uint32_t)IV_G3D_CAP_LATE_PIPELINES;
          if (d->struct_size >= offsetof(iv_gpu_device, wake_ctx) + sizeof(d->wake_ctx) && d->wake)
            iv_wake_begin(g, d->wake, d->wake_ctx);
        }
        g->gpu3d_caps = masked;
      }
    }
  }
  *out = g;
  return IV_OK;
}

extern "C" uint32_t iv_gpu_gpu3d_caps(const iv_gpu *gpu) {
  return gpu ? gpu->gpu3d_caps : 0;
}

extern "C" iv_result iv_gpu_bind(iv_gpu *g, uint32_t surface, uint64_t generation) {
  if (iv_in_wake) return IV_BUSY;
  if (!g || !surface || !generation) return IV_INVALID;
  IvSurface *s = find_surface(g, surface);
  if (s) {
    if (generation == s->base.generation) return IV_OK;
    if (generation < s->base.generation) return IV_STALE;
    if (busy(s)) return IV_NO_SPACE;
    reset_surface(g, s);
  } else {
    for (int i = 0; i < IV_D3D11_SURFACES && !s; ++i)
      if (!g->surfaces[i].base.surface) s = &g->surfaces[i];
    if (!s) return IV_NO_SPACE;
  }
  memset((void *)s, 0, sizeof *s);
  s->base = {g->epoch, generation, 0, surface, 0, g->capabilities, g->abi_version};
  return IV_OK;
}

extern "C" iv_result iv_gpu_unbind(iv_gpu *g, uint32_t surface, uint64_t generation) {
  if (iv_in_wake) return IV_BUSY;
  IvSurface *s = find_surface(g, surface);
  if (!s || generation != s->base.generation) return IV_STALE;
  if (busy(s)) return IV_NO_SPACE;
  reset_surface(g, s);
  memset((void *)s, 0, sizeof *s);
  return IV_OK;
}

extern "C" iv_result iv_gpu_destroy(iv_gpu *g) {
  if (iv_in_wake) return IV_BUSY;
  if (!g) return IV_INVALID;
  // (on a lost device nothing it held is read again: the leases let go of with what they hold)
  int lost = device_removed(g);
  for (int i = 0; i < IV_D3D11_SURFACES; ++i)
    for (int j = 0; j < IV_SLOTS; ++j) {
      IvSlot *slot = &g->surfaces[i].slot[j];
      if (!slot->busy) continue;
      if (!lost) return IV_NO_SPACE;
      slot_release(g, slot);
    }
  iv_wake_end(g);
  for (int i = 0; i < IV_D3D11_SURFACES; ++i) reset_surface(g, &g->surfaces[i]);
  if (g->g3d_ready) {
    iv_late_clear(&g->g3d_late);
    mb_gpu3d_exec_clear(&g->g3d_exec);
    mb_gpu3d_exec_reset(&g->g3d_exec);
    g->g3d_ready = 0;
  }
  g3d_stage_clear_all(g);
  g3d_pipes_clear_all(g);
  g->n_g3d_bufs = 0;
  g->g3d_live_buf_bytes = 0;
  for (uint32_t i = 0; i < g->n_programs; ++i) {
    if (g->programs[i].ps) g->programs[i].ps->Release();
    free(g->programs[i].src);
  }
  g->n_programs = 0;
  for (uint32_t i = 0; i < g->n_layers; ++i) {
    IvRes *r = g->layers[i].r;
    g->bytes -= r->bytes;
    r->listed = 0;
    res_maybe_free(r);
  }
  g->n_layers = 0;
  if (g->custom_cb) g->custom_cb->Release();
  if (g->dummy_srv) g->dummy_srv->Release();
  if (g->dummy_tex) g->dummy_tex->Release();
  if (g->layer_vbuf) g->layer_vbuf->Release();
  free(g->layer_inst);
  win_d3d_mesh_pipe_release(&g->mesh_pipe);
  if (g->mesh_vb) g->mesh_vb->Release();
  if (g->mesh_ib) g->mesh_ib->Release();
  win_d3d_passes_release(&g->passes);
  for (size_t i = 0; i < g->n_inter; ++i) g->inter[i].t->Release();
  free(g->inter);
  win_d3d_core_release(&g->core);
  if (g->vbuf) g->vbuf->Release();
  free(g->inst);
  free(g->expand);
  g->ctx->Release();
  g->dev->Release();
  free(g);
  return IV_OK;
}

// The packet's updates laid over the surface's table (g->plan), nothing made yet: formats, extents, the count and
// the live budget checked, so a refused packet leaves the replica as it was.
static iv_result plan_updates(iv_gpu *g, IvSurface *s, const iv_frame *f, int *atlas_changed, int *images_changed) {
  uint32_t pid = 1;
  g->n_plan = 0;
  if (f->flags & IV_FULL_RESOURCES) {
    *atlas_changed = *images_changed = s->n != 0;
  } else {
    for (uint32_t i = 0; i < s->n; ++i) {
      IvRes *r = s->tex[i].r;
      g->plan[g->n_plan++] = {s->tex[i].id, r->w, r->h, r->pages, pid++, r, NULL, 0, 0};
    }
  }
  for (uint32_t k = 0; k < f->update_count; ++k) {
    const iv_update *u = &f->updates[k];
    int glyph = u->id == IV_ATLAS_MASK;
    g->upd_pid[k] = 0;
    if (u->id == IV_ATLAS_COLOR) return IV_UNSUPPORTED;
    if (!glyph && (!u->id || u->id > IV_D3D11_IMAGE_MAX_ID)) return IV_INVALID;
    *(glyph ? atlas_changed : images_changed) = 1;
    uint32_t at = 0;
    IvPlan *p = plan_find(g, u->id, &at);
    if (u->format == IV_DROP) {
      if (p) memmove(&g->plan[at], &g->plan[at + 1], (size_t)(--g->n_plan - at) * sizeof *p);
      continue;
    }
    if (u->format != IV_BGRA8_PREMUL && !(glyph && u->format == IV_R8)) return IV_INVALID;
    iv_rect r = u->rect;
    uint64_t bpp = u->format == IV_R8 ? 1 : 4;
    if (!r.width || !r.height || !u->pixels || u->length != (uint64_t)r.width * r.height * bpp) return IV_INVALID;
    uint32_t w, h, pages = 1;
    if (glyph) {
      uint32_t page = r.y / IV_D3D11_ATLAS_SIDE, y = r.y % IV_D3D11_ATLAS_SIDE;
      if (page >= IV_D3D11_ATLAS_PAGES || r.x + r.width > IV_D3D11_ATLAS_SIDE || y + r.height > IV_D3D11_ATLAS_SIDE)
        return IV_INVALID;
      pages = p && p->pages > page + 1 ? p->pages : page + 1;
      if (pages > 1) {
        w = IV_D3D11_ATLAS_SIDE;
        h = IV_D3D11_ATLAS_SIDE;
      } else {
        w = p && p->w > IV_D3D11_ATLAS_FIRST ? p->w : IV_D3D11_ATLAS_FIRST;
        while (r.x + r.width > w || y + r.height > w) w *= 2;
        h = p && p->h > IV_D3D11_ATLAS_FIRST_H ? p->h : IV_D3D11_ATLAS_FIRST_H;
        while (y + r.height > h) h *= 2;
        if (h > w) h = w;
      }
    } else if (p) {
      w = p->w;
      h = p->h;
      if (r.x + r.width > w || r.y + r.height > h) return IV_INVALID;
    } else {
      // (an image's first patch says its extent)
      if (r.x || r.y) return IV_INVALID;
      w = r.width;
      h = r.height;
    }
    if (!p) {
      if (g->n_plan >= IV_MAX_TEXTURES) return IV_LIMIT;
      memmove(&g->plan[at + 1], &g->plan[at], (size_t)(g->n_plan++ - at) * sizeof *p);
      p = &g->plan[at];
      *p = {u->id, w, h, pages, pid++, NULL, NULL, 1, 0};
    } else if (w != p->w || h != p->h || pages != p->pages) {
      p->w = w;
      p->h = h;
      p->pages = pages;
      p->fresh = 1;
    }
    g->upd_pid[k] = p->pid;
  }
  // (only what is made anew is refused: a table no larger than it was stays drawable)
  size_t bytes = 0;
  int fresh = 0;
  for (uint32_t i = 0; i < g->n_plan; ++i) {
    bytes += (size_t)g->plan[i].w * g->plan[i].h * g->plan[i].pages * 4;
    fresh |= g->plan[i].fresh;
  }
  if (fresh && bytes > room(g->live_bytes, g->bytes - s->bytes)) return IV_LIMIT;
  return IV_OK;
}

// The frame's instances checked against the table the packet leaves (iv_metal.m validate_draw): pictures it names
// held or the backdrop, glyphs inside the atlas; what it draws from marked used.
static iv_result validate_draw(iv_gpu *g, const float *v, uint32_t n, uint32_t backdrop_id) {
  IvPlan *atlas = plan_find(g, IV_ATLAS_MASK, NULL);
  if (atlas) atlas->used = 1;
  for (uint32_t i = 0; i < n; ++i, v += MB_INST) {
    int kind = (int)v[5];
    float raw_tid = mb_inst_tid(v);
    int tid = (int)raw_tid;
    if (raw_tid != (float)tid) return IV_INVALID;
    if (tid > 0 && (uint32_t)tid != backdrop_id) {
      if (tid > MB_LAYER_TEX && (g->capabilities & IV_CAP_SHADER)) {
        // Layer textures are service-wide; a missing layer simply skips drawing that instance.
      } else {
        IvPlan *p = tid <= MB_LAYER_TEX ? plan_find(g, (uint32_t)tid, NULL) : NULL;
        if (!p) return IV_INVALID;
        p->used = 1;
      }
    }
    if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {
      float side = atlas ? (float)atlas->w : 0.0f;
      float ah = atlas ? (float)atlas->h : 0.0f;
      int bad = !atlas || v[12] < 0 || v[13] < 0 || v[14] <= 0 || v[15] <= 0 || v[12] + v[14] > side;
      if (!bad) {
        if (atlas->pages == 1) bad = v[13] + v[15] > ah;
        else bad = v[13] + v[15] > side * (float)atlas->pages || fmodf(v[13], side) + v[15] > side;
      }
      if (bad) return IV_INVALID;
    }
    if (kind == 6 && (fabsf(v[21]) > (float)IV_MAX_SIDE || fabsf(v[22]) > 16.0f)) return IV_INVALID;
  }
  return IV_OK;
}

// Fresh textures made, their old pages copied in, then every update put in its place: on a refused texture
// nothing of the table has changed.
static iv_result apply_updates(iv_gpu *g, const iv_frame *f) {
  size_t need = 0;
  for (uint32_t k = 0; k < f->update_count; ++k)
    if (f->updates[k].format == IV_R8 && (size_t)f->updates[k].length * 4 > need) need = (size_t)f->updates[k].length * 4;
  if (need > g->expand_cap) {
    uint8_t *grown = (uint8_t *)realloc(g->expand, need);
    if (!grown) return IV_NO_SPACE;
    g->expand = grown;
    g->expand_cap = need;
  }
  for (uint32_t i = 0; i < g->n_plan; ++i) {
    IvPlan *p = &g->plan[i];
    if (!p->fresh) continue;
    p->made = res_make(g, p->w, p->h, p->pages, p->id == IV_ATLAS_MASK);
    if (!p->made) {
      for (uint32_t j = 0; j < i; ++j) {
        res_maybe_free(g->plan[j].made);
        g->plan[j].made = NULL;
      }
      return g->lost ? IV_DEVICE_LOST : IV_NO_SPACE;
    }
  }
  for (uint32_t i = 0; i < g->n_plan; ++i) {
    IvPlan *p = &g->plan[i];
    if (!p->made || !p->r) continue;
    uint32_t keep = p->r->pages < p->pages ? p->r->pages : p->pages;
    uint32_t cw = p->r->w < p->made->w ? p->r->w : p->made->w;
    uint32_t ch = p->r->h < p->made->h ? p->r->h : p->made->h;
    D3D11_BOX box = {0, 0, 0, cw, ch, 1};
    for (uint32_t k = 0; k < keep; ++k)
      g->ctx->CopySubresourceRegion(p->made->t, D3D11CalcSubresource(0, k, 1), 0, 0, 0, p->r->t,
                                    D3D11CalcSubresource(0, k, 1), &box);
  }
  for (uint32_t k = 0; k < f->update_count; ++k) {
    const iv_update *u = &f->updates[k];
    IvPlan *p = g->upd_pid[k] ? plan_find(g, u->id, NULL) : NULL;
    if (!p || p->pid != g->upd_pid[k]) continue;
    IvRes *res = p->made ? p->made : p->r;
    iv_rect r = u->rect;
    uint32_t page = p->id == IV_ATLAS_MASK ? r.y / IV_D3D11_ATLAS_SIDE : 0;
    uint32_t y = r.y - page * IV_D3D11_ATLAS_SIDE;
    const uint8_t *px = u->pixels;
    if (u->format == IV_R8) {
      for (size_t i = 0; i < (size_t)r.width * r.height; ++i) memset(g->expand + i * 4, u->pixels[i], 4);
      px = g->expand;
    }
    D3D11_BOX box = {r.x, y, 0, r.x + r.width, y + r.height, 1};
    g->ctx->UpdateSubresource(res->t, D3D11CalcSubresource(0, page, 1), &box, px, r.width * 4, 0);
  }
  return IV_OK;
}

// The table the packet leaves made the surface's; what it no longer lists let go of unless a lease holds it.
static void commit_plan(iv_gpu *g, IvSurface *s) {
  for (uint32_t i = 0; i < s->n; ++i) s->tex[i].r->listed = 0;
  size_t bytes = 0;
  for (uint32_t i = 0; i < g->n_plan; ++i) {
    IvPlan *p = &g->plan[i];
    if (p->made) p->r = p->made;
    p->made = NULL;
    p->r->listed = 1;
    bytes += p->r->bytes;
  }
  for (uint32_t i = 0; i < s->n; ++i) res_maybe_free(s->tex[i].r);
  for (uint32_t i = 0; i < g->n_plan; ++i) s->tex[i] = {g->plan[i].id, g->plan[i].r};
  s->n = g->n_plan;
  g->bytes = g->bytes - s->bytes + bytes;
  s->bytes = bytes;
}

static iv_result ensure_vbuf(iv_gpu *g, size_t bytes) {
  if (g->vbuf && g->vbuf_cap >= bytes) return IV_OK;
  size_t most = (size_t)(IV_MAX_INSTANCES + 1) * MB_INST * sizeof(float);
  size_t cap = g->vbuf_cap * 2 > bytes ? g->vbuf_cap * 2 : bytes;
  if (cap > most) cap = most;
  if (g->vbuf) g->vbuf->Release();
  g->vbuf = NULL;
  g->vbuf_cap = 0;
  D3D11_BUFFER_DESC bd = {(UINT)cap, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
  if (cap < bytes) return IV_NO_SPACE;
  HRESULT hr = fault(IV_D3D11_FAULT_VBUF);
  if (SUCCEEDED(hr)) hr = g->dev->CreateBuffer(&bd, NULL, &g->vbuf);
  if (FAILED(hr) || !g->vbuf) return lost_by(g, hr) ? IV_DEVICE_LOST : IV_NO_SPACE;
  g->vbuf_cap = cap;
  return IV_OK;
}

// The frame drawn with the passes as win_render.cpp submit draws a window's: its bare words' slots, its donors, its
// damage closed over the glass it reaches where the target holds the frame it is based on, else whole.
static iv_result draw(iv_gpu *g, IvSurface *s, const iv_frame *f, ID3D11Texture2D *target, int kept) {
  uint32_t count = f->instance_count;
  float *v = g->inst;
  const float *c = f->clear;
  WinD3DPassEnv *e = &g->env;
  e->vw = f->logical_width;
  e->vh = f->logical_height;
  e->vscale = f->scale;
  e->fb_w = (int)f->width;
  e->fb_h = (int)f->height;
  for (int i = 0; i < 3; ++i) e->last_bg[i] = c[i];
  // (a ground not opaque: never cleared opaque nor its first rect taken for it, is_redundant_clear_rect)
  e->clear_win = c[3] < 1.0f;
  e->clear_surface = win_d3d_clear_surface_alpha(c[3]);
  e->surface = &s->state;
  IvRes *atlas = table_find(s, IV_ATLAS_MASK);
  e->atlas_srv = atlas ? atlas->srv : NULL;
  e->atlas_side = atlas ? (int)atlas->w : 0;
  e->atlas_height = atlas ? (int)atlas->h : 0;
  WinD3DPasses *p = &g->passes;
  g->pass_error = IV_OK;
  p->glass_drawn = 0;
  p->ad_mode = 1;
  p->ad_backdrop_changed = 1;
  p->ad_cur_dt = win_d3d_ad_next_dt(&s->state);
  uint64_t serial = ++s->state.ad_frame_serial;
  veil_assign(p, &s->state, v, (int32_t)count, serial);
  compute_donor_plan(p, v, (int32_t)count, f->logical_width, f->logical_height, f->scale);
  p->donor_plan_ready = 1;
  p->damage_pins.mask = 0;
  D3D11_RECT parts[IV_D3D11_PARTS];
  int n_parts = -1;
  if (kept) {
    double rects[IV_D3D11_PARTS][4];
    int n = 0;
    double sc = f->scale;
    for (uint32_t i = 0; i < f->damage_count; ++i) {
      iv_rect r = f->damage[i];
      mb_dirty_part_add(rects, &n, IV_D3D11_PARTS, r.x / sc, r.y / sc, r.width / sc, r.height / sc);
    }
    if (mb_glass_damage_plan(v, (int32_t)count, rects, &n, f->width / sc, f->height / sc, sc, active_donor_of(p), NULL,
                             NULL, NULL)) {
      n_parts = 0;
      for (int i = 0; i < n; ++i) {
        int x0 = (int)floor(rects[i][0] * sc) - 1, y0 = (int)floor(rects[i][1] * sc) - 1;
        int x1 = (int)ceil((rects[i][0] + rects[i][2]) * sc) + 1, y1 = (int)ceil((rects[i][1] + rects[i][3]) * sc) + 1;
        if (x0 < 0) x0 = 0;
        if (y0 < 0) y0 = 0;
        if (x1 > (int)f->width) x1 = (int)f->width;
        if (y1 > (int)f->height) y1 = (int)f->height;
        if (x1 > x0 && y1 > y0) parts[n_parts++] = {x0, y0, x1, y1};
      }
    }
  } else if (c[3] > 0.0f && c[3] < 1.0f) {
    // (a translucent ground: the whole target one part, its premultiplied ground put over it, not cleared opaque)
    parts[0] = {0, 0, (LONG)f->width, (LONG)f->height};
    n_parts = 1;
  }
  size_t stride = MB_INST * sizeof(float);
  D3D11_MAPPED_SUBRESOURCE m;
  iv_result made = ensure_vbuf(g, ((size_t)count + 1) * stride);
  if (made == IV_OK) {
    HRESULT hr = fault(IV_D3D11_FAULT_MAP);
    if (SUCCEEDED(hr)) hr = g->ctx->Map(g->vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
    if (FAILED(hr)) made = lost_by(g, hr) ? IV_DEVICE_LOST : IV_NO_SPACE;
  }
  if (made != IV_OK) {
    p->donor_plan_ready = 0;
    return made;
  }
  float *dst = (float *)m.pData;
  win_pack_insts(dst, v, count);
  float *gr = dst + (size_t)count * MB_INST;
  memset(gr, 0, stride);
  gr[0] = gr[1] = -16.0f;
  gr[2] = f->logical_width + 32.0f;
  gr[3] = f->logical_height + 32.0f;
  // (straight: the shader premultiplies it once)
  for (int i = 0; i < 3; ++i) gr[8 + i] = c[i];
  gr[11] = c[3];
  gr[16] = gr[17] = -1e9f;
  gr[18] = gr[19] = 1e9f;
  g->ctx->Unmap(g->vbuf, 0);
  e->vbuf = g->vbuf;
  ID3D11RenderTargetView *rtv = NULL;
  HRESULT hr = fault(IV_D3D11_FAULT_RTV);
  if (SUCCEEDED(hr)) hr = g->dev->CreateRenderTargetView(target, NULL, &rtv);
  if (FAILED(hr) || !rtv) {
    p->donor_plan_ready = 0;
    return lost_by(g, hr) ? IV_DEVICE_LOST : IV_NO_SPACE;
  }
  win_d3d_passes_encode_rects(p, rtv, (int)f->width, (int)f->height, (int32_t)count, c, v,
                              n_parts < 0 ? NULL : parts, n_parts);
  hr = fault(IV_D3D11_FAULT_PASS_LOST);
  if (FAILED(hr)) hook_device_lost(g, hr);
  p->donor_plan_ready = 0;
  p->damage_pins.mask = 0;
  win_d3d_ad_finalize_frame(&s->state, n_parts < 0 || !kept, serial);
  ID3D11ShaderResourceView *none[8] = {};
  g->ctx->OMSetRenderTargets(0, NULL, NULL);
  g->ctx->PSSetShaderResources(0, 8, none);
  g->ctx->VSSetShaderResources(0, 8, none);
  rtv->Release();
  if (p->glass_drawn) g->glass_idle = 0;
  else if (++g->glass_idle == IV_D3D11_GLASS_IDLE && p->lv_w > 0) win_d3d_passes_glass_free_shared(p);
  if (g->pass_error == IV_LIMIT) win_d3d_passes_glass_free_shared(p);
  // (a device removed while the frame was encoded, whatever else the passes said)
  if (g->pass_error == IV_DEVICE_LOST || device_removed(g)) return IV_DEVICE_LOST;
  if (g->pass_error != IV_OK) return g->pass_error;
  return p->encode_missing ? IV_NEED_FULL : IV_OK;
}

// ---- service-wide programs, layers, ops, and reports (V2 with IV_CAP_SHADER) ----

static void put32_le(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

static void put64_le(uint8_t *p, uint64_t v) {
  put32_le(p, (uint32_t)v);
  put32_le(p + 4, (uint32_t)(v >> 32));
}

static void record_op_failure(iv_gpu *g, uint32_t reason, uint32_t seq_lo, uint32_t layer, uint32_t aux) {
  ++g->fail_total;
  if (g->n_fails < IV_REPORT_MAX_RECORDS) {
    g->report_fails[g->n_fails++] = {reason, seq_lo, layer, aux};
  } else {
    g->report_overflow = 1;
  }
}

static IvProgram *program_find(iv_gpu *g, uint32_t id, uint32_t *at) {
  uint32_t lo = 0, hi = g->n_programs;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if (g->programs[mid].id == id) {
      if (at) *at = mid;
      return &g->programs[mid];
    }
    if (g->programs[mid].id < id) lo = mid + 1;
    else hi = mid;
  }
  if (at) *at = lo;
  return NULL;
}

static void program_drop(iv_gpu *g, uint32_t id) {
  uint32_t at = 0;
  IvProgram *p = program_find(g, id, &at);
  if (!p) return;
  if (p->ps) p->ps->Release();
  free(p->src);
  memmove(&g->programs[at], &g->programs[at + 1], (size_t)(--g->n_programs - at) * sizeof *p);
}

static IvLayer *layer_find(iv_gpu *g, uint32_t id, uint32_t *at) {
  uint32_t lo = 0, hi = g->n_layers;
  while (lo < hi) {
    uint32_t mid = (lo + hi) / 2;
    if (g->layers[mid].id == id) {
      if (at) *at = mid;
      return &g->layers[mid];
    }
    if (g->layers[mid].id < id) lo = mid + 1;
    else hi = mid;
  }
  if (at) *at = lo;
  return NULL;
}

static int layer_drop(iv_gpu *g, uint32_t id) {
  uint32_t at = 0;
  IvLayer *l = layer_find(g, id, &at);
  if (!l) return 0;
  IvRes *r = l->r;
  g->bytes -= r->bytes;
  r->listed = 0;
  memmove(&g->layers[at], &g->layers[at + 1], (size_t)(--g->n_layers - at) * sizeof *l);
  win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)id);
  if (g->g3d_ready) mb_gpu3d_exec_invalidate_layer(&g->g3d_exec, (int32_t)id);
  res_maybe_free(r);
  return 1;
}

static size_t layer_mip_bytes(uint32_t w, uint32_t h, int f16, int mips) {
  size_t bpp = f16 ? 8 : 4;
  size_t total = (size_t)w * (size_t)h * bpp;
  if (!mips || (w <= 1 && h <= 1)) return total;
  uint32_t mw = w, mh = h;
  while (mw > 1 || mh > 1) {
    mw = mw > 1 ? mw / 2 : 1;
    mh = mh > 1 ? mh / 2 : 1;
    total += (size_t)mw * (size_t)mh * bpp;
  }
  return total;
}

static IvRes *layer_make(iv_gpu *g, uint32_t w, uint32_t h, int f16, int mips) {
  int eff_mips = mips && (w > 1 || h > 1) ? 1 : 0;
  IvRes *r = (IvRes *)calloc(1, sizeof *r);
  if (!r) return NULL;
  D3D11_TEXTURE2D_DESC td;
  win_d3d_custom_target_desc((int)w, (int)h, f16, eff_mips, &td);
  HRESULT hr = fault(IV_D3D11_FAULT_LAYER_TEX);
  if (SUCCEEDED(hr)) hr = g->dev->CreateTexture2D(&td, NULL, &r->t);
  if (SUCCEEDED(hr) && r->t) {
    hr = fault(IV_D3D11_FAULT_LAYER_RTV);
    if (SUCCEEDED(hr)) hr = g->dev->CreateRenderTargetView(r->t, NULL, &r->rtv);
  }
  if (SUCCEEDED(hr) && r->rtv) {
    hr = fault(IV_D3D11_FAULT_LAYER_SRV);
    if (SUCCEEDED(hr)) hr = g->dev->CreateShaderResourceView(r->t, NULL, &r->srv);
  }
  if (FAILED(hr) || !r->t || !r->rtv || !r->srv) {
    lost_by(g, hr);
    res_maybe_free(r);
    return NULL;
  }
  r->w = w;
  r->h = h;
  r->pages = 1;
  r->f16 = f16;
  r->mips = eff_mips;
  r->bytes = layer_mip_bytes(w, h, f16, eff_mips);
  return r;
}

static iv_result ensure_custom_cb(iv_gpu *g) {
  if (g->custom_cb) return IV_OK;
  HRESULT hr = fault(IV_D3D11_FAULT_CUSTOM_CB);
  if (SUCCEEDED(hr)) hr = win_d3d_custom_cb_create(g->dev, &g->custom_cb);
  if (FAILED(hr) || !g->custom_cb) return lost_by(g, hr) ? IV_DEVICE_LOST : IV_NO_SPACE;
  return IV_OK;
}

static iv_result ensure_dummy_srv(iv_gpu *g) {
  if (g->dummy_srv) return IV_OK;
  static const uint32_t zero_px = 0;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = 1;
  td.Height = 1;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init = {&zero_px, 4, 0};
  ID3D11Texture2D *t = NULL;
  ID3D11ShaderResourceView *srv = NULL;
  HRESULT hr = fault(IV_D3D11_FAULT_DUMMY_TEX);
  if (SUCCEEDED(hr)) hr = g->dev->CreateTexture2D(&td, &init, &t);
  if (SUCCEEDED(hr) && t) hr = g->dev->CreateShaderResourceView(t, NULL, &srv);
  if (FAILED(hr) || !t || !srv) {
    if (srv) srv->Release();
    if (t) t->Release();
    return lost_by(g, hr) ? IV_DEVICE_LOST : IV_NO_SPACE;
  }
  g->dummy_tex = t;
  g->dummy_srv = srv;
  return IV_OK;
}

static iv_result ensure_layer_vbuf(iv_gpu *g, size_t bytes) {
  if (g->layer_vbuf && g->layer_vbuf_cap >= bytes) return IV_OK;
  size_t most = (size_t)IV_MAX_LAYER_RENDER_BYTES + (size_t)MB_INST * sizeof(float);
  size_t cap = g->layer_vbuf_cap * 2 > bytes ? g->layer_vbuf_cap * 2 : bytes;
  if (cap > most) cap = most;
  if (g->layer_vbuf) g->layer_vbuf->Release();
  g->layer_vbuf = NULL;
  g->layer_vbuf_cap = 0;
  D3D11_BUFFER_DESC bd = {(UINT)cap, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
  if (cap < bytes) return IV_NO_SPACE;
  HRESULT hr = fault(IV_D3D11_FAULT_LAYER_VBUF);
  if (SUCCEEDED(hr)) hr = g->dev->CreateBuffer(&bd, NULL, &g->layer_vbuf);
  if (FAILED(hr) || !g->layer_vbuf) return lost_by(g, hr) ? IV_DEVICE_LOST : IV_NO_SPACE;
  g->layer_vbuf_cap = cap;
  return IV_OK;
}

static int ensure_layer_inst(iv_gpu *g, size_t floats) {
  if (g->layer_inst && g->layer_inst_cap >= floats) return 1;
  float *grown = (float *)realloc(g->layer_inst, floats * sizeof(float));
  if (!grown) return 0;
  g->layer_inst = grown;
  g->layer_inst_cap = floats;
  return 1;
}

static void layer_commit(iv_gpu *g, uint32_t id, IvLayer *existing, uint32_t lat, IvRes *target_res) {
  if (existing) {
    IvRes *old = existing->r;
    g->bytes = g->bytes - old->bytes + target_res->bytes;
    old->listed = 0;
    target_res->listed = 1;
    existing->r = target_res;
    if (g->g3d_ready) mb_gpu3d_exec_invalidate_layer(&g->g3d_exec, (int32_t)id);
    res_maybe_free(old);
  } else {
    target_res->listed = 1;
    g->bytes += target_res->bytes;
    memmove(&g->layers[lat + 1], &g->layers[lat], (size_t)(g->n_layers++ - lat) * sizeof(IvLayer));
    g->layers[lat] = {id, target_res};
  }
}

static void mesh_resolve_srv(void *user, int32_t cmd, int32_t t0, int32_t t1,
                             ID3D11ShaderResourceView *srvs[2]) {
  (void)t0;
  (void)t1;
  ID3D11ShaderResourceView *(*table)[2] = (ID3D11ShaderResourceView *(*)[2])user;
  srvs[0] = table[cmd][0];
  srvs[1] = table[cmd][1];
}

struct G3dPassCtx {
  iv_gpu *g;
  size_t reserve;
  int need_dummy;
  int missing_input;
  int pending_ok;
};

static int g3d_pass_scan_cb(void *ctx, int kind, int32_t id) {
  G3dPassCtx *p = (G3dPassCtx *)ctx;
  iv_gpu *g = p->g;
  if (kind == MB_GPU3D_SCAN_PIPELINE) return mb_gpu3d_map_get(&g->g3d_exec.pipelines, id) > 0;
  if (kind == MB_GPU3D_SCAN_BUFFER) return mb_gpu3d_map_get(&g->g3d_exec.buffers, id) > 0;
  if (kind == MB_GPU3D_SCAN_SAMPLER) return mb_gpu3d_map_get(&g->g3d_exec.samplers, id) > 0;
  if (kind == MB_GPU3D_SCAN_TEXTURE) {
    if (id <= (int32_t)IV_LAYER_TEX_BASE || id > 0xffffff) return 0;
    uint32_t lid = (uint32_t)id - IV_LAYER_TEX_BASE;
    IvLayer *l = layer_find(g, lid, NULL);
    if (!l) {
      p->need_dummy = 1;
      return 1;
    }
    if (!track_layer(g, l->r, p->reserve)) p->pending_ok = 0;
    return 1;
  }
  return 0;
}

static int g3d_lookup_tex(void *ctx, int32_t tid, mb_gpu3d_host_texture *out) {
  G3dPassCtx *p = (G3dPassCtx *)ctx;
  iv_gpu *g = p->g;
  if (tid <= (int32_t)IV_LAYER_TEX_BASE || tid > 0xffffff) return 0;
  uint32_t lid = (uint32_t)tid - IV_LAYER_TEX_BASE;
  IvLayer *l = layer_find(g, lid, NULL);
  if (l && l->r && l->r->t) {
    D3D11_TEXTURE2D_DESC td = {};
    l->r->t->GetDesc(&td);
    out->struct_size = (uint32_t)sizeof(*out);
    out->texture = l->r->t;
    out->w = (int)l->r->w;
    out->h = (int)l->r->h;
    out->fmt = l->r->f16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM;
    out->levels = (int)td.MipLevels;
    return 1;
  }
  p->missing_input = 1;
  if (!g->dummy_tex) return 0;
  out->struct_size = (uint32_t)sizeof(*out);
  out->texture = g->dummy_tex;
  out->w = 1;
  out->h = 1;
  out->fmt = MB_GPU3D_FMT_BGRA8_UNORM;
  out->levels = 1;
  return 1;
}

struct IvLent {
  const iv_gpu_import *list;
  uint32_t count;
  IUnknown *target_id, *backdrop_id;
};

static ID3D11Texture2D *lent_source(iv_gpu *g, const IvLent *lent, uint32_t frame, uint32_t w, uint32_t h,
                                    const IvRes *dst) {
  if (!lent || !lent->count || !lent->list) return NULL;
  void *raw = NULL;
  for (uint32_t i = 0; i < lent->count; ++i) {
    if (lent->list[i].frame == frame) {
      raw = lent->list[i].texture;
      break;
    }
  }
  if (!raw) return NULL;
  ID3D11Texture2D *t = texture_of(raw);
  if (!t) return NULL;
  if (!on_device(g, t)) {
    t->Release();
    return NULL;
  }
  D3D11_TEXTURE2D_DESC td;
  t->GetDesc(&td);
  UINT misc = td.MiscFlags;
#ifdef IV_D3D11_TEST
  if (lent_misc_next) {
    misc |= (UINT)lent_misc_next;
    lent_misc_next = 0;
  }
#endif
  if (misc & (D3D11_RESOURCE_MISC_GUARDED | D3D11_RESOURCE_MISC_RESTRICTED_CONTENT |
              D3D11_RESOURCE_MISC_HW_PROTECTED | D3D11_RESOURCE_MISC_TILED)) {
    t->Release();
    return NULL;
  }
  if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
    t->Release();
    return NULL;
  }
  if (td.SampleDesc.Count != 1) {
    t->Release();
    return NULL;
  }
  if (td.ArraySize != 1) {
    t->Release();
    return NULL;
  }
  if (td.Width != w || td.Height != h) {
    t->Release();
    return NULL;
  }
  IUnknown *id = ident(t);
  if (!id) {
    t->Release();
    return NULL;
  }
  if (id == lent->target_id) {
    t->Release();
    return NULL;
  }
  if (lent->backdrop_id && id == lent->backdrop_id) {
    t->Release();
    return NULL;
  }
  if (dst && dst->t && id == ident(dst->t)) {
    t->Release();
    return NULL;
  }
  return t;
}

static iv_result exec_ops(iv_gpu *g, IvSurface *s, const iv_frame *f, const IvLent *lent, size_t *reserve,
                          int *quota_stopped, int *gap_seen, int *layer_mutated) {
  G3dCurGuard g3d_guard(g);
  if (!f->op_count) return IV_OK;
  if (f->ops_first_seq > g->ops_applied && f->ops_first_seq - g->ops_applied > 1) {
    *gap_seen = 1;
    g->report_dirty = 1;
    return IV_OK;
  }
  size_t off = 0;
  unsigned compiles = 0;
  int applied_any = 0;
  iv_op op;
  for (uint32_t idx = 0; iv_wire_op_read(f->ops_wire, f->ops_bytes, &off, &op); ++idx) {
    uint64_t seq = f->ops_first_seq + idx;
    uint32_t seq_lo = (uint32_t)seq;
    if (seq <= g->ops_applied) continue;
    if (op.kind == IV_OP_PROGRAM) {
      uint32_t pid = op.u.program.id;
      if (op.u.program.lang != IV_SHADER_LANG_HLSL) {
        program_drop(g, pid);
        record_op_failure(g, IV_OP_FAIL_COMPILE, seq_lo, 0, pid);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      if (!iv_wire_utf8_valid(op.u.program.source, op.u.program.length)) {
        program_drop(g, pid);
        record_op_failure(g, IV_OP_FAIL_COMPILE, seq_lo, 0, pid);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      uint32_t at = 0;
      IvProgram *existing = program_find(g, pid, &at);
      if (existing && existing->len == op.u.program.length &&
          (op.u.program.length == 0 || memcmp(existing->src, op.u.program.source, op.u.program.length) == 0)) {
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      if (compiles >= IV_MAX_COMPILE_PER_PACKET) {
        *quota_stopped = 1;
        break;
      }
      if (!existing && g->n_programs >= IV_MAX_PROGRAMS) {
        record_op_failure(g, IV_OP_FAIL_PROGRAM_LIMIT, seq_lo, 0, pid);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      ++compiles;
      ++g->custom_compiles;
      ID3D11PixelShader *ps = NULL;
      ID3DBlob *err_blob = NULL;
      HRESULT hr = fault(IV_D3D11_FAULT_CUSTOM_COMPILE);
      WinD3DCustomCompileStatus st = WIN_D3D_CUSTOM_ERR_COMPILE;
      if (SUCCEEDED(hr)) {
        hr = S_OK;
        st = win_d3d_custom_compile_cached(&g->core, g->dev, op.u.program.source, op.u.program.length,
                                           &ps, &hr, &err_blob);
      }
      if (err_blob) err_blob->Release();
      if (st == WIN_D3D_CUSTOM_OK && ps) {
        char *src_copy = (char *)malloc(op.u.program.length ? op.u.program.length : 1);
        if (!src_copy) {
          ps->Release();
          program_drop(g, pid);
          record_op_failure(g, IV_OP_FAIL_COMPILE, seq_lo, 0, pid);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        if (op.u.program.length) memcpy(src_copy, op.u.program.source, op.u.program.length);
        if (existing) {
          if (existing->ps) existing->ps->Release();
          free(existing->src);
          existing->ps = ps;
          existing->src = src_copy;
          existing->len = op.u.program.length;
        } else {
          memmove(&g->programs[at + 1], &g->programs[at], (size_t)(g->n_programs++ - at) * sizeof(IvProgram));
          g->programs[at] = {pid, ps, src_copy, op.u.program.length};
        }
        g->ops_applied = seq;
        applied_any = 1;
      } else {
        if (ps) ps->Release();
        if (lost_by(g, hr)) return IV_DEVICE_LOST;
        program_drop(g, pid);
        record_op_failure(g, IV_OP_FAIL_COMPILE, seq_lo, 0, pid);
        g->ops_applied = seq;
        applied_any = 1;
      }
    } else if (op.kind == IV_OP_PROGRAM_DROP) {
      program_drop(g, op.u.program_drop.id);
      g->ops_applied = seq;
      applied_any = 1;
    } else if (op.kind == IV_OP_LAYER_DROP) {
      if (layer_drop(g, op.u.layer_drop.layer)) *layer_mutated = 1;
      g->ops_applied = seq;
      applied_any = 1;
    } else if (op.kind == IV_OP_LAYER_IMPORT) {
      const auto *li = &op.u.layer_import;
      uint32_t lat = 0;
      IvLayer *existing = layer_find(g, li->layer, &lat);
      int mips = (li->flags & IV_IMPORT_FLAG_MIPMAPS) && (li->width > 1 || li->height > 1) ? 1 : 0;
      ID3D11Texture2D *src = lent_source(g, lent, li->frame, li->width, li->height, existing ? existing->r : NULL);
      if (!src) {
        record_op_failure(g, IV_OP_FAIL_LAYER_IMPORT, seq_lo, li->layer, li->frame);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      IvRes *target_res = NULL;
      int target_new = 0;
      if (existing && existing->r->w == li->width && existing->r->h == li->height && existing->r->f16 == 0 &&
          existing->r->mips == mips) {
        target_res = existing->r;
      } else {
        if (!existing && g->n_layers >= IV_MAX_LAYERS) {
          src->Release();
          record_op_failure(g, IV_OP_FAIL_LAYER_LIMIT, seq_lo, li->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        size_t need = layer_mip_bytes(li->width, li->height, 0, mips);
        size_t old_bytes = existing ? existing->r->bytes : 0;
        size_t live_after = g->bytes - old_bytes;
        size_t pend_total = g->pending + *reserve;
        size_t high = pend_total > live_after ? pend_total : live_after;
        if (need > room(g->live_bytes, high)) {
          src->Release();
          if (existing && layer_drop(g, li->layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_BUDGET, seq_lo, li->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        target_res = layer_make(g, li->width, li->height, 0, mips);
        if (!target_res) {
          src->Release();
          if (g->lost) return IV_DEVICE_LOST;
          if (existing && layer_drop(g, li->layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, li->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        target_new = 1;
      }
      if (!track_layer(g, target_res, *reserve)) {
        src->Release();
        if (target_new) res_maybe_free(target_res);
        if (existing && layer_drop(g, li->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_PENDING, seq_lo, li->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      if (target_new) layer_commit(g, li->layer, existing, lat, target_res);
      win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)li->layer);
      *layer_mutated = 1;
      g->ctx->CopySubresourceRegion(target_res->t, 0, 0, 0, 0, src, 0, NULL);
      if (target_res->mips) g->ctx->GenerateMips(target_res->srv);
      src->Release();
      if (device_removed(g)) return IV_DEVICE_LOST;
      g->ops_applied = seq;
      applied_any = 1;
    } else if (op.kind == IV_OP_SHADER_RUN) {
      const auto *sr = &op.u.shader_run;
      IvProgram *sh = program_find(g, sr->program, NULL);
      if (!sh || !sh->ps) {
        if (g->g3d_ready) mb_gpu3d_exec_invalidate_layer(&g->g3d_exec, (int32_t)sr->layer);
        record_op_failure(g, IV_OP_FAIL_PROGRAM_MISSING, seq_lo, sr->layer, sr->program);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      int f16 = (sr->flags & IV_SHADER_FLAG_FLOAT16) ? 1 : 0;
      int mips = (sr->flags & IV_SHADER_FLAG_MIPMAPS) && (sr->width > 1 || sr->height > 1) ? 1 : 0;
      uint32_t lat = 0;
      IvLayer *existing = layer_find(g, sr->layer, &lat);
      IvRes *target_res = NULL;
      int target_new = 0;
      if (existing && existing->r->w == sr->width && existing->r->h == sr->height && existing->r->f16 == f16 &&
          existing->r->mips == mips) {
        target_res = existing->r;
      } else {
        if (!existing && g->n_layers >= IV_MAX_LAYERS) {
          record_op_failure(g, IV_OP_FAIL_LAYER_LIMIT, seq_lo, sr->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        size_t need = layer_mip_bytes(sr->width, sr->height, f16, mips);
        size_t old_bytes = existing ? existing->r->bytes : 0;
        size_t live_after = g->bytes - old_bytes;
        size_t pend_total = g->pending + *reserve;
        size_t high = pend_total > live_after ? pend_total : live_after;
        if (need > room(g->live_bytes, high)) {
          if (existing && layer_drop(g, sr->layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_BUDGET, seq_lo, sr->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        target_res = layer_make(g, sr->width, sr->height, f16, mips);
        if (!target_res) {
          if (g->lost) return IV_DEVICE_LOST;
          if (existing && layer_drop(g, sr->layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, sr->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        target_new = 1;
      }
      if (!track_layer(g, target_res, *reserve)) {
        if (target_new) res_maybe_free(target_res);
        if (existing && layer_drop(g, sr->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_PENDING, seq_lo, sr->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      // target_res is now in g->track; if target_new and a later step fails before table commit,
      // track_let_go / slot_release releases it once (do not call res_maybe_free here).
      ID3D11ShaderResourceView *in_srv[4] = {NULL, NULL, NULL, NULL};
      int missing_input = 0, input_pending_fail = 0, need_dummy = 0;
      for (int k = 0; k < 4; ++k) {
        uint32_t iid = sr->inputs[k];
        if (!iid) {
          need_dummy = 1;
          continue;
        }
        IvLayer *il = iid > MB_LAYER_TEX ? layer_find(g, iid - MB_LAYER_TEX, NULL) : NULL;
        if (!il) {
          missing_input = 1;
          need_dummy = 1;
          continue;
        }
        if (!track_layer(g, il->r, *reserve)) {
          input_pending_fail = 1;
          break;
        }
        in_srv[k] = il->r->srv;
      }
      if (input_pending_fail) {
        if (existing && layer_drop(g, sr->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_PENDING, seq_lo, sr->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      iv_result cb_rc = ensure_custom_cb(g);
      if (cb_rc != IV_OK) {
        if (cb_rc == IV_DEVICE_LOST) return IV_DEVICE_LOST;
        if (existing && layer_drop(g, sr->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, sr->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      if (need_dummy) {
        iv_result dm_rc = ensure_dummy_srv(g);
        if (dm_rc != IV_OK) {
          if (dm_rc == IV_DEVICE_LOST) return IV_DEVICE_LOST;
          if (existing && layer_drop(g, sr->layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, sr->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        for (int k = 0; k < 4; ++k)
          if (!in_srv[k]) in_srv[k] = g->dummy_srv;
      }
      if (target_new) layer_commit(g, sr->layer, existing, lat, target_res);
      win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)sr->layer);
      *layer_mutated = 1;
      ID3D11ShaderResourceView *null_srvs[8] = {};
      g->ctx->PSSetShaderResources(0, 8, null_srvs);
      win_d3d_custom_constants(g->ctx, g->custom_cb, (int)target_res->w, (int)target_res->h, sr->uniforms,
                               (int)sr->uniform_count);
      win_d3d_custom_draw(g->ctx, &g->core, g->custom_cb, sh->ps, target_res->rtv, (int)target_res->w,
                          (int)target_res->h, in_srv);
      ID3D11Buffer *null_cb = NULL;
      g->ctx->OMSetRenderTargets(0, NULL, NULL);
      g->ctx->PSSetShader(NULL, NULL, 0);
      g->ctx->PSSetConstantBuffers(0, 1, &null_cb);
      if (target_res->mips) g->ctx->GenerateMips(target_res->srv);
      if (device_removed(g)) return IV_DEVICE_LOST;
      if (missing_input) record_op_failure(g, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, sr->layer, 0);
      g->ops_applied = seq;
      applied_any = 1;
    } else if (op.kind == IV_OP_LAYER_RENDER) {
      const auto *lr = &op.u.layer_render;
      uint32_t lat = 0;
      IvLayer *existing = layer_find(g, lr->layer, &lat);
      size_t n_floats = (size_t)lr->instance_count * MB_INST;
      if (n_floats > 0) {
        if (!ensure_layer_inst(g, n_floats)) {
          if (existing && layer_drop(g, lr->layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, lr->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        memcpy(g->layer_inst, lr->instances_wire, n_floats * sizeof(float));
      }
      IvPlan *atlas_plan = plan_find(g, IV_ATLAS_MASK, NULL);
      int uses_glyph = 0, content_bad = 0;
      for (uint32_t i = 0; i < lr->instance_count; ++i) {
        const float *v = g->layer_inst + (size_t)i * MB_INST;
        int kind = (int)v[5];
        float raw_tid = mb_inst_tid(v);
        int tid = (int)raw_tid;
        if (raw_tid != (float)tid) {
          content_bad = 1;
          break;
        }
        if (tid > 0) {
          if (tid == (int)(MB_LAYER_TEX + lr->layer) || (f->backdrop && (uint32_t)tid == f->backdrop)) {
            content_bad = 1;
            break;
          }
          if (tid <= MB_LAYER_TEX && !plan_find(g, (uint32_t)tid, NULL)) {
            content_bad = 1;
            break;
          }
        }
        if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {
          uses_glyph = 1;
          float side = atlas_plan ? (float)atlas_plan->w : 0.0f;
          float ah = atlas_plan ? (float)atlas_plan->h : 0.0f;
          int bad = lr->atlas_generation != f->atlas_generation || !atlas_plan || v[12] < 0 || v[13] < 0 ||
                    v[14] <= 0 || v[15] <= 0 || v[12] + v[14] > side;
          if (!bad) {
            if (atlas_plan->pages == 1) bad = v[13] + v[15] > ah;
            else bad = v[13] + v[15] > side * (float)atlas_plan->pages || fmodf(v[13], side) + v[15] > side;
          }
          if (bad) {
            content_bad = 1;
            break;
          }
        }
        if (kind == 6 && (fabsf(v[21]) > (float)IV_MAX_SIDE || fabsf(v[22]) > 16.0f)) {
          content_bad = 1;
          break;
        }
      }
      if (content_bad) {
        if (existing && layer_drop(g, lr->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_CONTENT, seq_lo, lr->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      IvRes *target_res = NULL;
      int target_new = 0;
      if (existing && existing->r->w == lr->width && existing->r->h == lr->height && !existing->r->f16 &&
          !existing->r->mips) {
        target_res = existing->r;
      } else {
        if (!existing && g->n_layers >= IV_MAX_LAYERS) {
          record_op_failure(g, IV_OP_FAIL_LAYER_LIMIT, seq_lo, lr->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        size_t need = layer_mip_bytes(lr->width, lr->height, 0, 0);
        size_t old_bytes = existing ? existing->r->bytes : 0;
        size_t live_after = g->bytes - old_bytes;
        size_t pend_total = g->pending + *reserve;
        size_t high = pend_total > live_after ? pend_total : live_after;
        if (need > room(g->live_bytes, high)) {
          if (existing && layer_drop(g, lr->layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_BUDGET, seq_lo, lr->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        target_res = layer_make(g, lr->width, lr->height, 0, 0);
        if (!target_res) {
          if (g->lost) return IV_DEVICE_LOST;
          if (existing && layer_drop(g, lr->layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, lr->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        target_new = 1;
      }
      if (!track_layer(g, target_res, *reserve)) {
        if (target_new) res_maybe_free(target_res);
        if (existing && layer_drop(g, lr->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_PENDING, seq_lo, lr->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      int missing_input = 0, pending_fail = 0;
      if (uses_glyph && atlas_plan && !use_surface(g, atlas_plan, reserve)) pending_fail = 1;
      for (uint32_t i = 0; i < lr->instance_count && !pending_fail; ++i) {
        int tid = (int)mb_inst_tid(g->layer_inst + (size_t)i * MB_INST);
        if (tid > MB_LAYER_TEX) {
          IvLayer *il = layer_find(g, (uint32_t)tid - MB_LAYER_TEX, NULL);
          if (!il) {
            missing_input = 1;
          } else if (!track_layer(g, il->r, *reserve)) {
            pending_fail = 1;
          }
        } else if (tid > 0) {
          IvPlan *ip = plan_find(g, (uint32_t)tid, NULL);
          if (ip && !use_surface(g, ip, reserve)) pending_fail = 1;
        }
      }
      if (pending_fail) {
        if (existing && layer_drop(g, lr->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_PENDING, seq_lo, lr->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      static const float zero_clear[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      if (lr->instance_count == 0) {
        ID3D11ShaderResourceView *null_srvs[8] = {};
        g->ctx->PSSetShaderResources(0, 8, null_srvs);
        g->ctx->VSSetShaderResources(0, 8, null_srvs);
        g->ctx->ClearRenderTargetView(target_res->rtv, zero_clear);
        if (device_removed(g)) return IV_DEVICE_LOST;
        if (target_new) layer_commit(g, lr->layer, existing, lat, target_res);
        win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)lr->layer);
        *layer_mutated = 1;
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      size_t stride = MB_INST * sizeof(float);
      iv_result vb_rc = ensure_layer_vbuf(g, ((size_t)lr->instance_count + 1) * stride);
      D3D11_MAPPED_SUBRESOURCE lm;
      if (vb_rc == IV_OK) {
        HRESULT hr = fault(IV_D3D11_FAULT_LAYER_MAP);
        if (SUCCEEDED(hr)) hr = g->ctx->Map(g->layer_vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &lm);
        if (FAILED(hr)) vb_rc = lost_by(g, hr) ? IV_DEVICE_LOST : IV_NO_SPACE;
      }
      if (vb_rc != IV_OK) {
        if (vb_rc == IV_DEVICE_LOST) return IV_DEVICE_LOST;
        if (existing && layer_drop(g, lr->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, lr->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      float *ldst = (float *)lm.pData;
      win_pack_insts(ldst, g->layer_inst, lr->instance_count);
      float *lgr = ldst + (size_t)lr->instance_count * MB_INST;
      memset(lgr, 0, stride);
      lgr[0] = lgr[1] = -16.0f;
      lgr[2] = (float)((double)lr->width / (double)lr->scale + 32.0);
      lgr[3] = (float)((double)lr->height / (double)lr->scale + 32.0);
      lgr[16] = lgr[17] = -1e9f;
      lgr[18] = lgr[19] = 1e9f;
      g->ctx->Unmap(g->layer_vbuf, 0);

      // Explicit state handoff into WinD3DPasses with surface = NULL and glass capture slots isolated.
      WinD3DPassEnv saved_env = g->env;
      int saved_ad_mode = g->passes.ad_mode;
      int saved_donor_ready = g->passes.donor_plan_ready;
      uint32_t saved_damage_mask = g->passes.damage_pins.mask;
      IvSurface *saved_cur = g->cur;
      ID3D11ShaderResourceView *saved_bsrv = g->backdrop_srv;
      uint32_t saved_bid = g->backdrop_id;
      int32_t saved_agen = g->atlas_gen;

      win_d3d_passes_slots_invalidate_all(&g->passes);
      WinD3DPassEnv *e = &g->env;
      e->surface = NULL;
      e->vw = (double)lr->width / (double)lr->scale;
      e->vh = (double)lr->height / (double)lr->scale;
      e->vscale = lr->scale;
      e->fb_w = (int)lr->width;
      e->fb_h = (int)lr->height;
      e->clear_win = 1;
      e->clear_surface = 0;
      e->vbuf = g->layer_vbuf;
      IvRes *atlas_res = table_find(s, IV_ATLAS_MASK);
      e->atlas_srv = atlas_res ? atlas_res->srv : NULL;
      e->atlas_side = atlas_res ? (int)atlas_res->w : 0;
      e->atlas_height = atlas_res ? (int)atlas_res->h : 0;
      g->passes.ad_mode = -1;
      g->passes.donor_plan_ready = 0;
      g->passes.damage_pins.mask = 0;
      g->cur = s;
      g->backdrop_srv = NULL;
      g->backdrop_id = 0;
      g->atlas_gen = (int32_t)f->atlas_generation;
      g->pass_error = IV_OK;

      ID3D11ShaderResourceView *null_srvs[8] = {};
      g->ctx->PSSetShaderResources(0, 8, null_srvs);
      g->ctx->VSSetShaderResources(0, 8, null_srvs);
      win_d3d_passes_encode_rects(&g->passes, target_res->rtv, (int)lr->width, (int)lr->height,
                                  (int32_t)lr->instance_count, zero_clear, g->layer_inst, NULL, -1, 1);

      // Unified exit: unbind RTV, SRVs, and IA vertex buffer, invalidate capture slots, restore state.
      ID3D11Buffer *null_vb = NULL;
      UINT zero_u = 0;
      g->ctx->OMSetRenderTargets(0, NULL, NULL);
      g->ctx->PSSetShaderResources(0, 8, null_srvs);
      g->ctx->VSSetShaderResources(0, 8, null_srvs);
      g->ctx->IASetVertexBuffers(0, 1, &null_vb, &zero_u, &zero_u);
      win_d3d_passes_slots_invalidate_all(&g->passes);
      iv_result pe = g->pass_error;
      int em = g->passes.encode_missing;
      int ed = g->passes.encode_degraded;
      g->env = saved_env;
      g->passes.ad_mode = saved_ad_mode;
      g->passes.donor_plan_ready = saved_donor_ready;
      g->passes.damage_pins.mask = saved_damage_mask;
      g->cur = saved_cur;
      g->backdrop_srv = saved_bsrv;
      g->backdrop_id = saved_bid;
      g->atlas_gen = saved_agen;
      g->pass_error = IV_OK;

      if (pe == IV_DEVICE_LOST || device_removed(g)) return IV_DEVICE_LOST;
      if (pe == IV_LIMIT) {
        win_d3d_passes_glass_free_shared(&g->passes);
        if (existing && layer_drop(g, lr->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_PENDING, seq_lo, lr->layer, 0);
      } else if (em) {
        if (existing && layer_drop(g, lr->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_CONTENT, seq_lo, lr->layer, 0);
      } else if (ed || pe != IV_OK) {
        if (existing && layer_drop(g, lr->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, lr->layer, 0);
      } else {
        if (target_new) layer_commit(g, lr->layer, existing, lat, target_res);
        win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)lr->layer);
        *layer_mutated = 1;
        if (missing_input) record_op_failure(g, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, lr->layer, 0);
      }
      g->ops_applied = seq;
      applied_any = 1;
    } else if (op.kind == IV_OP_MESH_DRAW) {
      const auto *md = &op.u.mesh_draw;
      uint32_t lat = 0;
      IvLayer *existing = layer_find(g, md->layer, &lat);
      // 1. Pipeline (lazy create with per-service negative cache)
      if (g->mesh_ready == 0) {
        HRESULT hr = fault(IV_D3D11_FAULT_MESH_PIPE);
        if (SUCCEEDED(hr)) hr = win_d3d_mesh_pipe_create_cached(&g->core, g->dev, &g->mesh_pipe);
        if (SUCCEEDED(hr) && win_d3d_mesh_pipe_ready(&g->mesh_pipe)) {
          g->mesh_ready = 1;
        } else {
          win_d3d_mesh_pipe_release(&g->mesh_pipe);
          if (lost_by(g, hr)) return IV_DEVICE_LOST;
          g->mesh_ready = -1;
        }
      }
      if (g->mesh_ready < 0) {
        if (existing && layer_drop(g, md->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, md->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      // 2. Dynamic vertex & index buffers (reserve when creating/growing, then write)
      size_t vb_bytes = (size_t)md->vertex_count * IV_MESH_VERT_FLOATS * sizeof(float);
      size_t ib_bytes = (size_t)md->index_count * sizeof(uint32_t);
      HRESULT hr = S_OK;
      if (!g->mesh_vb || vb_bytes > g->mesh_vb_cap) {
        hr = fault(IV_D3D11_FAULT_MESH_BUF);
        if (SUCCEEDED(hr)) {
          hr = win_d3d_mesh_buf_reserve(g->dev, &g->mesh_vb, &g->mesh_vb_cap, 65536u,
                                        D3D11_BIND_VERTEX_BUFFER, vb_bytes);
        } else {
          if (g->mesh_vb) {
            g->mesh_vb->Release();
            g->mesh_vb = NULL;
          }
          g->mesh_vb_cap = 0;
        }
      }
      if (SUCCEEDED(hr)) {
        hr = fault(IV_D3D11_FAULT_MESH_MAP);
        if (SUCCEEDED(hr)) hr = win_d3d_mesh_buf_write(g->ctx, g->mesh_vb, md->verts_wire, vb_bytes);
      }
      if (SUCCEEDED(hr)) {
        if (!g->mesh_ib || ib_bytes > g->mesh_ib_cap) {
          hr = fault(IV_D3D11_FAULT_MESH_BUF);
          if (SUCCEEDED(hr)) {
            hr = win_d3d_mesh_buf_reserve(g->dev, &g->mesh_ib, &g->mesh_ib_cap, 32768u,
                                          D3D11_BIND_INDEX_BUFFER, ib_bytes);
          } else {
            if (g->mesh_ib) {
              g->mesh_ib->Release();
              g->mesh_ib = NULL;
            }
            g->mesh_ib_cap = 0;
          }
        }
      }
      if (SUCCEEDED(hr)) {
        hr = fault(IV_D3D11_FAULT_MESH_MAP);
        if (SUCCEEDED(hr)) hr = win_d3d_mesh_buf_write(g->ctx, g->mesh_ib, md->indices_wire, ib_bytes);
      }
      if (FAILED(hr)) {
        if (lost_by(g, hr)) return IV_DEVICE_LOST;
        if (existing && layer_drop(g, md->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, md->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      // 3. Target layer (reuse matching BGRA8 non-mip, else create)
      IvRes *target_res = NULL;
      int target_new = 0;
      if (existing && existing->r->w == md->width && existing->r->h == md->height && !existing->r->f16 &&
          !existing->r->mips) {
        target_res = existing->r;
      } else {
        if (!existing && g->n_layers >= IV_MAX_LAYERS) {
          record_op_failure(g, IV_OP_FAIL_LAYER_LIMIT, seq_lo, md->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        size_t need = layer_mip_bytes(md->width, md->height, 0, 0);
        size_t old_bytes = existing ? existing->r->bytes : 0;
        size_t live_after = g->bytes - old_bytes;
        size_t pend_total = g->pending + *reserve;
        size_t high = pend_total > live_after ? pend_total : live_after;
        if (need > room(g->live_bytes, high)) {
          if (existing && layer_drop(g, md->layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_BUDGET, seq_lo, md->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        target_res = layer_make(g, md->width, md->height, 0, 0);
        if (!target_res) {
          if (g->lost) return IV_DEVICE_LOST;
          if (existing && layer_drop(g, md->layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, md->layer, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        target_new = 1;
      }
      // 4. Track target lease
      if (!track_layer(g, target_res, *reserve)) {
        if (target_new) res_maybe_free(target_res);
        if (existing && layer_drop(g, md->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_PENDING, seq_lo, md->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      // 5. Copy commands to aligned stack buffer and resolve/track inputs
      float cmds[IV_MAX_MESH_CMDS * IV_MESH_CMD_FLOATS];
      memcpy(cmds, md->cmds_wire, (size_t)md->command_count * IV_MESH_CMD_FLOATS * sizeof(float));
      ID3D11ShaderResourceView *cmd_srvs[IV_MAX_MESH_CMDS][2];
      int missing_input = 0, input_pending_fail = 0;
      for (uint32_t ci = 0; ci < md->command_count && !input_pending_fail; ++ci) {
        const float *c = cmds + (size_t)ci * IV_MESH_CMD_FLOATS;
        int32_t tids[2] = {(int32_t)c[3], (int32_t)c[4]};
        for (int k = 0; k < 2; ++k) {
          if (tids[k] == 0) {
            cmd_srvs[ci][k] = g->core.stand_srv;
            continue;
          }
          IvLayer *il = tids[k] > MB_LAYER_TEX ? layer_find(g, (uint32_t)(tids[k] - MB_LAYER_TEX), NULL) : NULL;
          if (!il) {
            missing_input = 1;
            cmd_srvs[ci][k] = g->core.stand_srv;
            continue;
          }
          if (!track_layer(g, il->r, *reserve)) {
            input_pending_fail = 1;
            break;
          }
          cmd_srvs[ci][k] = il->r->srv;
        }
      }
      if (input_pending_fail) {
        if (existing && layer_drop(g, md->layer)) *layer_mutated = 1;
        record_op_failure(g, IV_OP_FAIL_LAYER_PENDING, seq_lo, md->layer, 0);
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      // 6. Commit new target and invalidate capture slots
      if (target_new) layer_commit(g, md->layer, existing, lat, target_res);
      win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)md->layer);
      *layer_mutated = 1;
      // 7. Draw
      ID3D11ShaderResourceView *null_srvs[8] = {};
      g->ctx->PSSetShaderResources(0, 8, null_srvs);
      g->ctx->VSSetShaderResources(0, 8, null_srvs);
#ifdef IV_D3D11_TEST
      if (target_new && poison_next_mesh_dst) {
        poison_next_mesh_dst = 0;
        const float magenta_px[4] = {1.0f, 0.0f, 1.0f, 1.0f};
        g->ctx->ClearRenderTargetView(target_res->rtv, magenta_px);
      }
#endif
      win_d3d_mesh_draw(g->ctx, &g->mesh_pipe, g->core.sampler, g->core.stand_srv, g->mesh_vb, g->mesh_ib,
                        target_res->rtv, (int32_t)md->width, (int32_t)md->height,
                        ((md->flags & IV_MESH_FLAG_CLEAR) || target_new) ? 1 : 0, cmds, (int32_t)md->command_count,
                        (int32_t)md->vertex_count, (int32_t)md->index_count, mesh_resolve_srv, cmd_srvs);
      // 8. Cleanup context state
      ID3D11Buffer *null_cb = NULL;
      g->ctx->PSSetShaderResources(0, 8, null_srvs);
      g->ctx->OMSetRenderTargets(0, NULL, NULL);
      g->ctx->IASetInputLayout(NULL);
      g->ctx->VSSetShader(NULL, NULL, 0);
      g->ctx->PSSetShader(NULL, NULL, 0);
      g->ctx->VSSetConstantBuffers(0, 1, &null_cb);
      g->ctx->PSSetConstantBuffers(0, 1, &null_cb);
      g->ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
      g->ctx->RSSetState(g->core.raster);
      // 9. Device loss check
      if (device_removed(g)) return IV_DEVICE_LOST;
      // 10. Soft failure and sequence advance
      if (missing_input) record_op_failure(g, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, md->layer, 0);
      g->ops_applied = seq;
      applied_any = 1;
    } else if (iv_op_is_g3d(op.kind)) {
      if (!g->g3d_ready) {
        if (op.kind == IV_OP_G3D_BUFFER) {
          record_op_failure(g, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_BUFFER, op.u.g3d_buffer.id);
        } else if (op.kind == IV_OP_G3D_SAMPLER) {
          record_op_failure(g, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_SAMPLER, op.u.g3d_sampler.id);
        } else if (op.kind == IV_OP_G3D_PIPELINE || op.kind == IV_OP_G3D_PIPELINE_LATE) {
          record_op_failure(g, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_PIPELINE, op.u.g3d_pipeline.id);
        } else if (op.kind == IV_OP_G3D_PASS) {
          if (layer_drop(g, op.u.g3d_pass.layer)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_CONTENT, seq_lo, op.u.g3d_pass.layer, 0);
        }
        g->ops_applied = seq;
        applied_any = 1;
        continue;
      }
      if (op.kind == IV_OP_G3D_BUFFER) {
        uint32_t bid = op.u.g3d_buffer.id;
        uint32_t usage = op.u.g3d_buffer.usage;
        uint32_t total_len = op.u.g3d_buffer.total_length;
        uint32_t off_b = op.u.g3d_buffer.offset;
        uint32_t clen = op.u.g3d_buffer.length;
        int is_last = (off_b + clen == total_len);
        if (off_b == 0) {
          g3d_stage_drop(g, bid);
          if (g->n_g3d_stage >= IV_MAX_G3D_BUFFERS || (size_t)clen > room(IV_GPU3D_STAGING_BYTES, g->g3d_staging_bytes)) {
            g3d_buf_drop(g, bid);
            record_op_failure(g, IV_OP_FAIL_G3D_OBJECT_INTERNAL, seq_lo, IV_G3D_OBJ_BUFFER, bid);
            g->ops_applied = seq;
            applied_any = 1;
            continue;
          }
          uint8_t *buf = SUCCEEDED(fault(IV_D3D11_FAULT_G3D_STAGE)) ? (uint8_t *)malloc(clen) : NULL;
          if (!buf) {
            *quota_stopped = 1;
            break;
          }
          memcpy(buf, op.u.g3d_buffer.data_wire, clen);
          uint32_t sat = 0;
          g3d_table_find(g->g3d_stage, g->n_g3d_stage, bid, &sat);
          memmove(&g->g3d_stage[sat + 1], &g->g3d_stage[sat], (size_t)(g->n_g3d_stage++ - sat) * sizeof(IvG3dStage));
          g->g3d_stage[sat] = {bid, usage, total_len, clen, buf};
          g->g3d_staging_bytes += (size_t)clen;
        } else {
          IvG3dStage *st = g3d_table_find(g->g3d_stage, g->n_g3d_stage, bid, NULL);
          if (!st || st->usage != usage || st->total != total_len || st->got != off_b) {
            g3d_stage_drop(g, bid);
            g3d_buf_drop(g, bid);
            record_op_failure(g, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_BUFFER, bid);
            g->ops_applied = seq;
            applied_any = 1;
            continue;
          }
          if ((size_t)clen > room(IV_GPU3D_STAGING_BYTES, g->g3d_staging_bytes)) {
            g3d_stage_drop(g, bid);
            g3d_buf_drop(g, bid);
            record_op_failure(g, IV_OP_FAIL_G3D_OBJECT_INTERNAL, seq_lo, IV_G3D_OBJ_BUFFER, bid);
            g->ops_applied = seq;
            applied_any = 1;
            continue;
          }
          uint8_t *grown =
              SUCCEEDED(fault(IV_D3D11_FAULT_G3D_STAGE)) ? (uint8_t *)realloc(st->data, (size_t)st->got + (size_t)clen) : NULL;
          if (!grown) {
            *quota_stopped = 1;
            break;
          }
          st->data = grown;
          memcpy(st->data + st->got, op.u.g3d_buffer.data_wire, clen);
          st->got += clen;
          g->g3d_staging_bytes += (size_t)clen;
        }
        if (is_last) {
          IvG3dStage *st = g3d_table_find(g->g3d_stage, g->n_g3d_stage, bid, NULL);
          IvG3dBuf *eb = g3d_table_find(g->g3d_bufs, g->n_g3d_bufs, bid, NULL);
          int exists = (eb != NULL);
          size_t old_sz = eb ? eb->bytes : 0;
          int over_uniform = (usage == IV_G3D_BUF_USAGE_UNIFORM && total_len > IV_G3D_UNIFORM_MAX);
          int over_count = (!exists && g->g3d_exec.buffers.count >= IV_MAX_G3D_BUFFERS);
          size_t used_other = g->g3d_live_buf_bytes - old_sz;
          int over_bytes = ((size_t)total_len > room(IV_GPU3D_LIVE_BYTES, used_other));
          int ok = 0;
          g->g3d_last_rc = 0;
          if (!over_uniform && !over_count && !over_bytes && st) {
            ok = mb_gpu3d_exec_buffer_create(&g->g3d_exec, (int32_t)bid, (int)usage, st->data, (int64_t)total_len);
          }
          g3d_stage_drop(g, bid);
          if (!ok) {
            if (!over_uniform && !over_count && !over_bytes && g3d_rc_is_lost(g)) return IV_DEVICE_LOST;
            if (exists) g3d_buf_drop(g, bid);
            iv_op_fail_reason r =
                over_uniform || (!over_count && !over_bytes && g3d_rc_is_content(g->g3d_last_rc))
                    ? IV_OP_FAIL_G3D_OBJECT_CONTENT
                    : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
            record_op_failure(g, r, seq_lo, IV_G3D_OBJ_BUFFER, bid);
          } else {
            g3d_buf_set(g, bid, (size_t)total_len);
          }
        }
        g->ops_applied = seq;
        applied_any = 1;
      } else if (op.kind == IV_OP_G3D_BUFFER_DROP) {
        uint32_t bid = op.u.g3d_buffer_drop.id;
        g3d_stage_drop(g, bid);
        g3d_buf_drop(g, bid);
        g->ops_applied = seq;
        applied_any = 1;
      } else if (op.kind == IV_OP_G3D_SAMPLER) {
        uint32_t sid = op.u.g3d_sampler.id;
        int exists = mb_gpu3d_map_get(&g->g3d_exec.samplers, (int32_t)sid) > 0;
        int over_count = (!exists && g->g3d_exec.samplers.count >= IV_MAX_G3D_SAMPLERS);
        int ok = 0;
        g->g3d_last_rc = 0;
        if (!over_count) {
          ok = mb_gpu3d_exec_sampler_create(&g->g3d_exec, (int32_t)sid, (int)op.u.g3d_sampler.wrap_s,
                                            (int)op.u.g3d_sampler.wrap_t, (int)op.u.g3d_sampler.mag_f,
                                            (int)op.u.g3d_sampler.min_f, (int)op.u.g3d_sampler.cmp_f);
        }
        if (!ok) {
          if (!over_count && g3d_rc_is_lost(g)) return IV_DEVICE_LOST;
          if (exists) mb_gpu3d_exec_sampler_destroy(&g->g3d_exec, (int32_t)sid);
          iv_op_fail_reason r = (!over_count && g3d_rc_is_content(g->g3d_last_rc))
                                    ? IV_OP_FAIL_G3D_OBJECT_CONTENT : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
          record_op_failure(g, r, seq_lo, IV_G3D_OBJ_SAMPLER, sid);
        }
        g->ops_applied = seq;
        applied_any = 1;
      } else if (op.kind == IV_OP_G3D_SAMPLER_DROP) {
        mb_gpu3d_exec_sampler_destroy(&g->g3d_exec, (int32_t)op.u.g3d_sampler_drop.id);
        g->ops_applied = seq;
        applied_any = 1;
      } else if (op.kind == IV_OP_G3D_PIPELINE || op.kind == IV_OP_G3D_PIPELINE_LATE) {
        const int late = op.kind == IV_OP_G3D_PIPELINE_LATE;
        uint32_t pid = op.u.g3d_pipeline.id;
        uint32_t plen = op.u.g3d_pipeline.length;
        const uint8_t *pdata = op.u.g3d_pipeline.data_wire;
        int64_t cur_h = mb_gpu3d_map_get(&g->g3d_exec.pipelines, (int32_t)pid);
        IvG3dPipe *cached = g3d_table_find(g->g3d_pipes, g->n_g3d_pipes, pid, NULL);
        if (cur_h > 0 && cached && cached->handle == cur_h && cached->len == plen &&
            memcmp(cached->desc, pdata, plen) == 0) {
          if (late) record_op_failure(g, IV_OP_G3D_PIPELINE_READY, seq_lo, IV_G3D_OBJ_PIPELINE, pid);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        if (late) {
          mb_gpu3d_exec_pipeline_destroy(&g->g3d_exec, (int32_t)pid);
          g3d_pipe_drop_desc(g, pid);
          int ok = 0;
          g->g3d_late.rc = 0;
          if (g->g3d_late.real && g->g3d_exec.pipelines.count + g->g3d_late.n -
                  (iv_late_find(&g->g3d_late, pid) != NULL) < IV_MAX_G3D_PIPELINES) {
            ok = iv_late_define(&g->g3d_late, pid, seq, pdata, plen);
          }
          if (!ok) {
            iv_late_drop(&g->g3d_late, pid);
            g->g3d_last_rc = g->g3d_late.rc;
            if (g3d_rc_is_lost(g)) return IV_DEVICE_LOST;
            record_op_failure(g, g3d_rc_is_content(g->g3d_late.rc) ? IV_OP_FAIL_G3D_OBJECT_CONTENT
                                                                   : IV_OP_FAIL_G3D_OBJECT_INTERNAL,
                              seq_lo, IV_G3D_OBJ_PIPELINE, pid);
          }
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        iv_late_drop(&g->g3d_late, pid);
        if (compiles + (unsigned)IV_G3D_PIPELINE_COMPILE_UNITS > IV_MAX_COMPILE_PER_PACKET) {
          *quota_stopped = 1;
          break;
        }
        int exists = cur_h > 0;
        int over_count = (!exists && g->g3d_exec.pipelines.count >= IV_MAX_G3D_PIPELINES);
        if (!over_count) compiles += (unsigned)IV_G3D_PIPELINE_COMPILE_UNITS;
        int ok = 0;
        g->g3d_last_rc = 0;
        if (!over_count) ok = mb_gpu3d_exec_pipeline_create(&g->g3d_exec, (int32_t)pid, pdata, (int64_t)plen);
        if (!ok) {
          if (!over_count && g3d_rc_is_lost(g)) return IV_DEVICE_LOST;
          if (exists) mb_gpu3d_exec_pipeline_destroy(&g->g3d_exec, (int32_t)pid);
          g3d_pipe_drop_desc(g, pid);
          iv_op_fail_reason r = (!over_count && g3d_rc_is_content(g->g3d_last_rc))
                                    ? IV_OP_FAIL_G3D_OBJECT_CONTENT : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
          record_op_failure(g, r, seq_lo, IV_G3D_OBJ_PIPELINE, pid);
        } else {
          int64_t new_h = mb_gpu3d_map_get(&g->g3d_exec.pipelines, (int32_t)pid);
          g3d_pipe_store_desc(g, pid, new_h, pdata, plen);
        }
        g->ops_applied = seq;
        applied_any = 1;
      } else if (op.kind == IV_OP_G3D_PIPELINE_DROP) {
        uint32_t pid = op.u.g3d_pipeline_drop.id;
        iv_late_drop(&g->g3d_late, pid);
        mb_gpu3d_exec_pipeline_destroy(&g->g3d_exec, (int32_t)pid);
        g3d_pipe_drop_desc(g, pid);
        g->ops_applied = seq;
        applied_any = 1;
      } else if (op.kind == IV_OP_G3D_PASS) {
        uint32_t lid = op.u.g3d_pass.layer;
        uint32_t w = op.u.g3d_pass.width, h = op.u.g3d_pass.height;
        uint32_t flags = op.u.g3d_pass.flags;
        uint32_t plen = op.u.g3d_pass.length;
        const uint8_t *pdata = op.u.g3d_pass.data_wire;
        uint32_t lat = 0;
        IvLayer *existing = layer_find(g, lid, &lat);
        // 1. Layer table limit
        if (!existing && g->n_layers >= IV_MAX_LAYERS) {
          record_op_failure(g, IV_OP_FAIL_LAYER_LIMIT, seq_lo, lid, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        // 2. Target flags capability gate
        if (!iv_gpu3d_target_flags_allowed(flags, g->gpu3d_caps)) {
          if (existing && layer_drop(g, lid)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_CONTENT, seq_lo, lid, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        // 3. Target parameters
        int f16 = (flags & IV_G3D_TARGET_FLOAT16) ? 1 : 0;
        int has_depth = (flags & IV_G3D_TARGET_DEPTH) ? 1 : 0;
        int samples = (flags & IV_G3D_TARGET_MSAA_4X) ? 4 : 1;
        int mips = ((flags & IV_G3D_TARGET_MIPMAPS) && (w > 1 || h > 1)) ? 1 : 0;
        int exec_fmt = f16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM;
        int depth_fmt = has_depth ? MB_GPU3D_FMT_DEPTH24_STENCIL8 : MB_GPU3D_FMT_NONE;
        // 4. Pre-scan structure, resource existence, layer-only inputs, and input pending leases
        G3dPassCtx lctx = {g, *reserve, 0, 0, 1};
        int has_cc = 0;
        if (!mb_gpu3d_pass_scan(pdata, (int64_t)plen, (int)w, (int)h, depth_fmt, samples,
                                (int32_t)(MB_LAYER_TEX + lid), &has_cc, g3d_pass_scan_cb, &lctx)) {
          if (existing && layer_drop(g, lid)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_CONTENT, seq_lo, lid, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        (void)has_cc;
        if (!lctx.pending_ok) {
          if (existing && layer_drop(g, lid)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_PENDING, seq_lo, lid, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        // 5. Attachment memory budget
        uint64_t old_rt_mem = 0;
        for (size_t ri = 0; ri < g->g3d_exec.rt_len; ++ri)
          if (g->g3d_exec.rts[ri].layer_id == (int32_t)lid) old_rt_mem += g->g3d_exec.rts[ri].mem_bytes;
        uint64_t cur_rt_mem = mb_gpu3d_exec_rt_mem_bytes(&g->g3d_exec);
        uint64_t other_rt_mem = cur_rt_mem >= old_rt_mem ? (cur_rt_mem - old_rt_mem) : 0;
        uint64_t new_rt_mem =
            mb_gpu3d_calc_rt_mem((int)w, (int)h, exec_fmt, depth_fmt, samples, g->g3d_exec.caps.depth_resolve_4x);
        if (other_rt_mem > (uint64_t)IV_GPU3D_RT_LIVE_BYTES ||
            new_rt_mem > (uint64_t)IV_GPU3D_RT_LIVE_BYTES - other_rt_mem) {
          if (existing && layer_drop(g, lid)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_BUDGET, seq_lo, lid, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        // 6. Target texture (reuse matching, else budget + layer_make)
        IvRes *target_res = NULL;
        int target_new = 0;
        if (existing && existing->r->w == w && existing->r->h == h && existing->r->f16 == f16 &&
            existing->r->mips == mips) {
          target_res = existing->r;
        } else {
          size_t need = layer_mip_bytes(w, h, f16, mips);
          size_t old_bytes = existing ? existing->r->bytes : 0;
          size_t live_after = g->bytes - old_bytes;
          size_t pend_total = g->pending + *reserve;
          size_t high = pend_total > live_after ? pend_total : live_after;
          if (need > room(g->live_bytes, high)) {
            if (existing && layer_drop(g, lid)) *layer_mutated = 1;
            record_op_failure(g, IV_OP_FAIL_LAYER_BUDGET, seq_lo, lid, 0);
            g->ops_applied = seq;
            applied_any = 1;
            continue;
          }
          target_res = layer_make(g, w, h, f16, mips);
          if (!target_res) {
            if (g->lost) return IV_DEVICE_LOST;
            if (existing && layer_drop(g, lid)) *layer_mutated = 1;
            record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, lid, 0);
            g->ops_applied = seq;
            applied_any = 1;
            continue;
          }
          target_new = 1;
        }
        // 7. Track target lease
        if (!track_layer(g, target_res, *reserve)) {
          if (target_new) res_maybe_free(target_res);
          if (existing && layer_drop(g, lid)) *layer_mutated = 1;
          record_op_failure(g, IV_OP_FAIL_LAYER_PENDING, seq_lo, lid, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        // 8. Ensure dummy SRV/texture when any input layer is missing
        if (lctx.need_dummy) {
          iv_result drc = ensure_dummy_srv(g);
          if (drc != IV_OK) {
            if (drc == IV_DEVICE_LOST) return IV_DEVICE_LOST;
            if (existing && layer_drop(g, lid)) *layer_mutated = 1;
            record_op_failure(g, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, lid, 0);
            g->ops_applied = seq;
            applied_any = 1;
            continue;
          }
        }
        // 9. Commit new target and invalidate capture slots
        if (target_new) layer_commit(g, lid, existing, lat, target_res);
        win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)lid);
        *layer_mutated = 1;
        // 10. Execute pass via shared executor
        D3D11_TEXTURE2D_DESC ttd = {};
        target_res->t->GetDesc(&ttd);
        mb_gpu3d_host_texture target_htex;
        memset(&target_htex, 0, sizeof target_htex);
        target_htex.struct_size = (uint32_t)sizeof target_htex;
        target_htex.texture = target_res->t;
        target_htex.w = (int)w;
        target_htex.h = (int)h;
        target_htex.fmt = exec_fmt;
        target_htex.levels = (int)ttd.MipLevels;
        g->g3d_last_rc = 0;
        int ok = mb_gpu3d_exec_pass(&g->g3d_exec, (int32_t)lid, &target_htex, target_new, depth_fmt, samples, pdata,
                                    (int64_t)plen, g3d_lookup_tex, &lctx, (void *)g->ctx);
        // 11. Failure handling
        if (!ok) {
          if (g3d_rc_is_lost(g)) return IV_DEVICE_LOST;
          if (layer_drop(g, lid)) *layer_mutated = 1;
          iv_op_fail_reason r =
              g3d_rc_is_content(g->g3d_last_rc) ? IV_OP_FAIL_LAYER_CONTENT : IV_OP_FAIL_LAYER_INTERNAL;
          record_op_failure(g, r, seq_lo, lid, 0);
          g->ops_applied = seq;
          applied_any = 1;
          continue;
        }
        // 12. Mipmaps, device-loss check, soft failure, sequence advance
        if (mips) g->ctx->GenerateMips(target_res->srv);
        if (device_removed(g)) return IV_DEVICE_LOST;
        if (lctx.missing_input) record_op_failure(g, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, lid, 0);
        g->ops_applied = seq;
        applied_any = 1;
      } else if (op.kind == IV_OP_G3D_RESET) {
        g3d_stage_clear_all(g);
        iv_late_clear(&g->g3d_late);
        mb_gpu3d_exec_clear(&g->g3d_exec);
        g->g3d_live_buf_bytes = 0;
        g->n_g3d_bufs = 0;
        g3d_pipes_clear_all(g);
        g->ops_applied = seq;
        applied_any = 1;
      }
    }
    // Every op kind that iv_wire_op_read can emit is handled above.
  }
  if (!applied_any) g->report_dirty = 1;
  return IV_OK;
}

static iv_result encode(iv_gpu *g, IvSurface *s, IvSlot *slot, const iv_gpu_pass *pass, const uint8_t *packet,
                        size_t length, ID3D11Texture2D *target, ID3D11Texture2D *bg, const iv_gpu_import *imports,
                        uint32_t import_count, iv_gpu_lease *out) {
  if (!target) return IV_INVALID;
  D3D11_TEXTURE2D_DESC td, bd;
  target->GetDesc(&td);
  UINT both = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  if (!on_device(g, target) || td.Format != DXGI_FORMAT_B8G8R8A8_UNORM || td.SampleDesc.Count != 1 ||
      td.ArraySize != 1 || (td.BindFlags & both) != both)
    return IV_INVALID;
  if (bg) {
    bg->GetDesc(&bd);
    if (!on_device(g, bg) || bd.Format != DXGI_FORMAT_B8G8R8A8_UNORM || bd.SampleDesc.Count != 1 ||
        bd.ArraySize != 1 || !(bd.BindFlags & D3D11_BIND_SHADER_RESOURCE) || ident(bg) == ident(target))
      return IV_INVALID;
  }
  IUnknown *target_id = ident(target);
  for (int i = 0; i < IV_D3D11_SURFACES; ++i)
    for (int j = 0; j < IV_SLOTS; ++j) {
      const IvSlot *o = &g->surfaces[i].slot[j];
      if (o->busy && ident(o->target) == target_id) return IV_NO_SPACE;
    }
  // (room for every instance the packet can hold and one more, the ground)
  size_t want = (length / sizeof(float) < (size_t)IV_MAX_INSTANCES * MB_INST ? length / sizeof(float)
                                                                             : (size_t)IV_MAX_INSTANCES * MB_INST) +
                MB_INST;
  if (g->inst_cap < want) {
    float *grown = (float *)realloc(g->inst, want * sizeof(float));
    if (!grown) return IV_NO_SPACE;
    g->inst = grown;
    g->inst_cap = want;
  }
  iv_frame f;
  memset(&f, 0, sizeof f);
  f.struct_size = sizeof f;
  iv_result result = iv_wire_decode(packet, length, &s->base, &f, g->inst, g->inst_cap - MB_INST);
  if (result != IV_OK) return result;
  if (f.serial <= s->last) return IV_STALE;
  if (f.op_count && !(g->capabilities & IV_CAP_SHADER)) return IV_UNSUPPORTED;
  if (f.slot != pass->slot || f.width != td.Width || f.height != td.Height || f.backdrop != pass->backdrop_id ||
      (!!bg != !!f.backdrop) || f.backdrop > IV_D3D11_IMAGE_MAX_ID ||
      ((g->capabilities & IV_CAP_SHADER) && f.backdrop > IV_LAYER_TEX_BASE))
    return IV_INVALID;
  int atlas_changed = 0, images_changed = 0;
  result = plan_updates(g, s, &f, &atlas_changed, &images_changed);
  if (result != IV_OK) return result;
  if (f.backdrop && plan_find(g, f.backdrop, NULL)) return IV_INVALID;
  result = validate_draw(g, g->inst, f.instance_count, f.backdrop);
  if (result != IV_OK) return result;
  // (what the frame draws from leased: each not leased yet counted once more against live_bytes)
  size_t more = 0;
  for (uint32_t i = 0; i < g->n_plan; ++i) {
    const IvPlan *p = &g->plan[i];
    if (p->used && (p->fresh || !p->r->leases)) more += (size_t)p->w * p->h * p->pages * 4;
    // (a grown texture's old one, copied from, held with the frame too)
    if (p->fresh && p->r && !p->r->leases) more += p->r->bytes;
  }
  IvRes *scene_layers[IV_MAX_LAYERS];
  uint32_t n_scene_layers = 0;
  if (g->capabilities & IV_CAP_SHADER) {
    const float *v = g->inst;
    for (uint32_t i = 0; i < f.instance_count; ++i, v += MB_INST) {
      int tid = (int)mb_inst_tid(v);
      if (tid <= MB_LAYER_TEX) continue;
      IvLayer *l = layer_find(g, (uint32_t)tid - MB_LAYER_TEX, NULL);
      if (!l) continue;
      int dup = 0;
      for (uint32_t j = 0; j < n_scene_layers; ++j)
        if (scene_layers[j] == l->r) {
          dup = 1;
          break;
        }
      if (!dup) {
        scene_layers[n_scene_layers++] = l->r;
        if (!l->r->leases) more += l->r->bytes;
      }
    }
  }
  if (more > room(g->live_bytes, g->pending)) return IV_LIMIT;
  host_state_off(g);
  result = apply_updates(g, &f);
  if (result != IV_OK) return result;
  g->n_copy = 0;
  for (uint32_t i = 0; i < g->n_plan; ++i) {
    IvRes *r = g->plan[i].r;
    if (!g->plan[i].made || !r) continue;
    g->copy_src[g->n_copy++] = r;
    if (r->leases++ == 0) g->pending += r->bytes;
  }
  commit_plan(g, s);
  // (kept blurs of another surface's atlas or images, or of another ground's alpha, never shown here)
  int moved = g->last_surface != s->base.surface || f.clear[3] != g->last_clear_a;
  if (atlas_changed || moved) ++g->atlas_seq;
  if (images_changed || bg || moved) ++g->image_seq;
  g->last_surface = s->base.surface;
  g->last_clear_a = f.clear[3];
  if (f.flags & IV_FULL_RESOURCES) win_d3d_ad_forget(&s->state);
  IvKept was, now;
  memset(&was, 0, sizeof was);
  memset(&now, 0, sizeof now);
  now.nonce = g->nonce;
  now.generation = f.generation;
  now.serial = f.base_serial;
  now.redraw_gen = g->redraw_gen;
  now.surface = f.surface;
  now.scale = f.scale;
  UINT was_size = (UINT)sizeof was;
  int kept = f.clear[3] == 1.0f && !(f.flags & IV_FULL_FRAME) && !bg &&
             SUCCEEDED(target->GetPrivateData(iv_d3d11_kept_guid, &was_size, &was)) && was_size == sizeof was &&
             !memcmp(&was, &now, sizeof was);
  target->SetPrivateData(iv_d3d11_kept_guid, 0, NULL);
  ID3D11ShaderResourceView *bsrv = NULL;
  if (bg) {
    HRESULT hr = fault(IV_D3D11_FAULT_BACKDROP);
    if (SUCCEEDED(hr)) hr = g->dev->CreateShaderResourceView(bg, NULL, &bsrv);
    if (FAILED(hr) || !bsrv) {
      copy_src_let_go(g);
      reset_surface(g, s);
      return lost_by(g, hr) ? IV_DEVICE_LOST : IV_NO_SPACE;
    }
  }
  size_t reserve = 0;
  g->n_track = 0;
  if (g->capabilities & IV_CAP_SHADER) {
    for (uint32_t i = 0; i < g->n_plan; ++i) {
      IvRes *r = g->plan[i].r;
      if (g->plan[i].used && r && !r->leases) reserve += r->bytes;
    }
    for (uint32_t i = 0; i < n_scene_layers; ++i) {
      if (!track_layer(g, scene_layers[i], reserve)) {
        track_let_go(g);
        if (bsrv) bsrv->Release();
        copy_src_let_go(g);
        reset_surface(g, s);
        return IV_LIMIT;
      }
    }
  }
  int quota_stopped = 0, gap_seen = 0, layer_mutated = 0;
  if ((g->capabilities & IV_CAP_SHADER) && f.op_count) {
    IvLent lent = {imports, import_count, target_id, bg ? ident(bg) : NULL};
    result = exec_ops(g, s, &f, &lent, &reserve, &quota_stopped, &gap_seen, &layer_mutated);
    if (result != IV_OK) {
      track_let_go(g);
      if (bsrv) bsrv->Release();
      copy_src_let_go(g);
      reset_surface(g, s);
      if (layer_mutated) ++g->redraw_gen;
      return result;
    }
  }
  g->cur = s;
  g->backdrop_srv = bsrv;
  g->backdrop_id = bg ? f.backdrop : 0;
  g->atlas_gen = (int32_t)f.atlas_generation;
  result = draw(g, s, &f, target, kept);
  g->cur = NULL;
  g->backdrop_srv = NULL;
  g->backdrop_id = 0;
  if (bsrv) bsrv->Release();
  if (result != IV_OK) {
    // Committed op writes on the immediate context remain safely held by the D3D11 runtime until execution
    // finishes; dropping track leases here releases the app's accounting without deferred reclamation.
    track_let_go(g);
    copy_src_let_go(g);
    reset_surface(g, s);
    if (layer_mutated) ++g->redraw_gen;
    return result;
  }
  now.serial = f.serial;
  target->SetPrivateData(iv_d3d11_kept_guid, (UINT)sizeof now, &now);
  if (quota_stopped || gap_seen) ++g->redraw_gen;
  slot->n_uses = 0;
  for (uint32_t i = 0; i < g->n_plan; ++i) {
    IvRes *r = g->plan[i].r;
    if (!g->plan[i].used) continue;
    slot->uses[slot->n_uses++] = r;
    if (r->leases++ == 0) g->pending += r->bytes;
  }
  // (the copy sources' leases, taken above, now the slot's)
  for (uint32_t i = 0; i < g->n_copy; ++i) slot->uses[slot->n_uses++] = g->copy_src[i];
  g->n_copy = 0;
  // (tracked layer leases, taken above, now the slot's)
  for (uint32_t i = 0; i < g->n_track; ++i) slot->uses[slot->n_uses++] = g->track[i];
  g->n_track = 0;
  target->AddRef();
  slot->target = target;
  slot->serial = f.serial;
  slot->busy = 1;
  s->last = s->base.serial = f.serial;
  s->base.atlas_generation = f.atlas_generation;
  *out = {f.epoch, f.generation, f.serial, f.surface, f.slot};
  return IV_OK;
}

extern "C" iv_result iv_gpu_encode(iv_gpu *g, const iv_gpu_pass *pass, const uint8_t *packet, size_t length,
                                   iv_gpu_lease *out) {
  if (iv_in_wake) return IV_BUSY;
  if (!g || !pass || pass->struct_size < offsetof(iv_gpu_pass, import_count) || !packet || !out ||
      pass->slot >= IV_SLOTS)
    return IV_INVALID;
  if (pass->backend != IV_GPU_D3D11) return IV_UNSUPPORTED;
  // (lost: said before anything else of the pass is looked at, every time)
  if (device_removed(g)) return IV_DEVICE_LOST;
  IvSurface *s = find_surface(g, pass->surface);
  if (!s) return IV_STALE;
  uint32_t import_count = 0;
  const iv_gpu_import *imports = NULL;
  if (pass->struct_size >= sizeof(*pass)) {
    import_count = pass->import_count;
    imports = pass->imports;
  }
  if (import_count > 0) {
    if (!(g->capabilities & IV_CAP_IMPORT)) return IV_INVALID;
    if (import_count > IV_MAX_IMPORTS) return IV_INVALID;
    if (!imports) return IV_INVALID;
    for (uint32_t i = 0; i < import_count; ++i) {
      if (imports[i].frame == 0) return IV_INVALID;
      if (!imports[i].texture) return IV_INVALID;
      for (uint32_t j = 0; j < i; ++j)
        if (imports[j].frame == imports[i].frame) return IV_INVALID;
    }
  }
  if (length > IV_MAX_BYTES) return IV_LIMIT;
  IvSlot *slot = &s->slot[pass->slot];
  if (slot->busy) return IV_NO_SPACE;
  if (ident(pass->native.d3d11.context) != g->ctx_id || !g->ctx_id) return IV_INVALID;
  ID3D11Texture2D *target = texture_of(pass->native.d3d11.target);
  ID3D11Texture2D *bg = texture_of(pass->native.d3d11.backdrop);
  iv_result result = pass->native.d3d11.backdrop && !bg
                         ? IV_INVALID
                         : encode(g, s, slot, pass, packet, length, target, bg, imports, import_count, out);
  if (bg) bg->Release();
  if (target) target->Release();
  return result;
}

// Takes in the pipelines compiled since.
static void g3d_late_arrive(iv_gpu *g) {
  uint32_t at = 0;
  iv_late_result done;
  while (!g->lost && iv_late_next(&g->g3d_late, &at, g->ops_applied, &done)) {
    uint32_t reason = g3d_rc_is_content(done.rc) ? IV_OP_FAIL_G3D_OBJECT_CONTENT : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
    if (done.handle > 0) {
      if (mb_gpu3d_map_set(&g->g3d_exec.pipelines, (int32_t)done.id, done.handle, NULL)) {
        reason = IV_OP_G3D_PIPELINE_READY;
        g3d_pipe_store_desc(g, done.id, done.handle, done.desc, done.len);
      } else {
        g->g3d_real_api->pipeline_destroy(g->g3d_exec.dev, done.handle);
      }
    }
    free(done.desc);
    // (the device lost, which the next iv_gpu_encode says: no failure of the pipeline)
    g->g3d_last_rc = done.rc;
    if (done.handle <= 0 && g3d_rc_is_lost(g)) return;
    record_op_failure(g, reason, (uint32_t)done.seq, IV_G3D_OBJ_PIPELINE, done.id);
  }
}

extern "C" size_t iv_gpu_take_report(iv_gpu *g, uint8_t *dst, size_t capacity) {
  if (iv_in_wake) return 0;
  if (!g || !dst || capacity < IV_REPORT_HEADER_BYTES) return 0;
  g3d_late_arrive(g);
  uint32_t count = g->n_fails;
  if (!g->report_dirty && !g->report_overflow && !count && g->ops_applied == g->last_reported_ops) return 0;
  size_t max_fit = (capacity - IV_REPORT_HEADER_BYTES) / IV_REPORT_RECORD_BYTES;
  if (max_fit > IV_REPORT_MAX_RECORDS) max_fit = IV_REPORT_MAX_RECORDS;
  uint32_t emit = count > (uint32_t)max_fit ? (uint32_t)max_fit : count;
  uint32_t flags = (g->report_overflow || emit < count) ? IV_REPORT_FLAG_OVERFLOW : 0;
  size_t total = IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)emit;
  put32_le(dst + 0, IV_REPORT_V3);
  put32_le(dst + 4, emit);
  put32_le(dst + 8, flags);
  put32_le(dst + 12, g->gpu3d_caps);
  put64_le(dst + 16, g->epoch);
  put64_le(dst + 24, g->nonce);
  put64_le(dst + 32, g->ops_applied);
  put64_le(dst + 40, 0);
  put64_le(dst + 48, g->fail_total);
  for (uint32_t i = 0; i < emit; ++i) {
    const IvOpFail *fail = &g->report_fails[i];
    uint8_t *p = dst + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)i;
    put32_le(p + 0, fail->reason);
    put32_le(p + 4, fail->seq_lo);
    put32_le(p + 8, fail->layer);
    put32_le(p + 12, fail->aux);
  }
  g->n_fails = 0;
  g->report_overflow = 0;
  g->report_dirty = 0;
  g->last_reported_ops = g->ops_applied;
  return total;
}

extern "C" iv_result iv_gpu_retire(iv_gpu *g, const iv_gpu_lease *lease) {
  if (iv_in_wake) return IV_BUSY;
  if (!lease || lease->slot >= IV_SLOTS) return IV_INVALID;
  IvSurface *s = find_surface(g, lease->surface);
  if (!s || g->epoch != lease->epoch || s->base.generation != lease->generation) return IV_STALE;
  IvSlot *slot = &s->slot[lease->slot];
  if (!slot->busy || slot->serial != lease->serial) return IV_STALE;
  slot_release(g, slot);
  return IV_OK;
}

extern "C" int iv_gpu_settling(iv_gpu *g, uint32_t surface) {
  if (iv_in_wake) return 0;
  IvSurface *s = find_surface(g, surface);
  return s && s->state.ad_settling ? 1 : 0;
}

#ifdef IV_D3D11_TEST
struct iv_d3d11_test_stats {
  size_t live_bytes, bytes, pending, intermediates;
  int submitted, glass_blurs, encode_missing;
  long baked_hits, runtime_compiles, baked_miss;
};
extern "C" void iv_d3d11_test_stats_of(iv_gpu *g, iv_d3d11_test_stats *out) {
  out->live_bytes = g->live_bytes;
  out->bytes = g->bytes;
  out->pending = g->pending;
  out->intermediates = inter_live(g);
  out->submitted = g->passes.encode_inst_submitted;
  out->glass_blurs = g->passes.glass_blurs;
  out->encode_missing = g->passes.encode_missing;
  out->baked_hits = g->core.baked_hits;
  out->runtime_compiles = g->core.runtime_compiles;
  out->baked_miss = g->core.baked_miss;
}
struct iv_d3d11_test_ops_stats {
  long custom_compiles;
  uint32_t n_programs, n_layers;
  uint64_t ops_applied, fail_total, redraw_gen;
};
extern "C" void iv_d3d11_test_ops_stats_of(iv_gpu *g, iv_d3d11_test_ops_stats *out) {
  out->custom_compiles = g->custom_compiles;
  out->n_programs = g->n_programs;
  out->n_layers = g->n_layers;
  out->ops_applied = g->ops_applied;
  out->fail_total = g->fail_total;
  out->redraw_gen = g->redraw_gen;
}
extern "C" void iv_d3d11_test_set_live_bytes(iv_gpu *g, size_t bytes) { g->live_bytes = bytes; }
extern "C" void iv_d3d11_test_fill_programs(iv_gpu *g, uint32_t count) {
  if (!g) return;
  if (count > IV_MAX_PROGRAMS) count = IV_MAX_PROGRAMS;
  for (uint32_t id = 1; g->n_programs < count; ++id) {
    uint32_t at = 0;
    if (program_find(g, id, &at)) continue;
    char *src = (char *)calloc(1, 1);
    if (!src) break;
    memmove(&g->programs[at + 1], &g->programs[at], (size_t)(g->n_programs++ - at) * sizeof(IvProgram));
    g->programs[at] = {id, NULL, src, 0};
  }
}
extern "C" void iv_d3d11_test_fill_layers(iv_gpu *g, uint32_t count) {
  if (!g) return;
  if (count > IV_MAX_LAYERS) count = IV_MAX_LAYERS;
  for (uint32_t id = 1; g->n_layers < count; ++id) {
    uint32_t at = 0;
    if (layer_find(g, id, &at)) continue;
    IvRes *r = layer_make(g, 1, 1, 0, 0);
    if (!r) break;
    r->listed = 1;
    g->bytes += r->bytes;
    memmove(&g->layers[at + 1], &g->layers[at], (size_t)(g->n_layers++ - at) * sizeof(IvLayer));
    g->layers[at] = {id, r};
  }
}
extern "C" int iv_d3d11_test_layer_desc(iv_gpu *g, uint32_t id, uint32_t *w, uint32_t *h, uint32_t *mip_levels,
                                        uint32_t *fmt, size_t *bytes) {
  if (!g) return 0;
  IvLayer *l = layer_find(g, id, NULL);
  if (!l || !l->r || !l->r->t) return 0;
  D3D11_TEXTURE2D_DESC td = {};
  l->r->t->GetDesc(&td);
  if (w) *w = td.Width;
  if (h) *h = td.Height;
  if (mip_levels) *mip_levels = td.MipLevels;
  if (fmt) *fmt = (uint32_t)td.Format;
  if (bytes) *bytes = l->r->bytes;
  return 1;
}
extern "C" int iv_d3d11_test_mesh_ready(iv_gpu *g) { return g ? g->mesh_ready : 0; }
extern "C" void iv_d3d11_test_poison_next_mesh_dst(void) { poison_next_mesh_dst = 1; }
extern "C" uintptr_t iv_d3d11_test_layer_ident(iv_gpu *g, uint32_t id) {
  if (!g) return 0;
  IvLayer *l = layer_find(g, id, NULL);
  return (l && l->r && l->r->t) ? (uintptr_t)ident(l->r->t) : 0;
}
extern "C" void iv_d3d11_test_mesh_buf_info(iv_gpu *g, uintptr_t *vb_id, size_t *vb_cap, uintptr_t *ib_id,
                                            size_t *ib_cap) {
  if (!g) return;
  if (vb_id) *vb_id = g->mesh_vb ? (uintptr_t)ident(g->mesh_vb) : 0;
  if (vb_cap) *vb_cap = g->mesh_vb_cap;
  if (ib_id) *ib_id = g->mesh_ib ? (uintptr_t)ident(g->mesh_ib) : 0;
  if (ib_cap) *ib_cap = g->mesh_ib_cap;
}
extern "C" int iv_d3d11_test_check_context_unbound(iv_gpu *g) {
  if (!g || !g->ctx) return 0;
  int unbound = 1;
  ID3D11ShaderResourceView *srvs[8] = {};
  g->ctx->PSGetShaderResources(0, 8, srvs);
  for (int s = 0; s < 8; ++s) {
    if (srvs[s]) {
      unbound = 0;
      srvs[s]->Release();
    }
  }
  ID3D11RenderTargetView *rtv = NULL;
  g->ctx->OMGetRenderTargets(1, &rtv, NULL);
  if (rtv) {
    unbound = 0;
    rtv->Release();
  }
  ID3D11InputLayout *il = NULL;
  g->ctx->IAGetInputLayout(&il);
  if (il) {
    unbound = 0;
    il->Release();
  }
  ID3D11Buffer *vb = NULL;
  UINT stride = 0, offset = 0;
  g->ctx->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
  if (vb) {
    unbound = 0;
    vb->Release();
  }
  ID3D11Buffer *ib = NULL;
  DXGI_FORMAT ifmt = DXGI_FORMAT_UNKNOWN;
  UINT ioff = 0;
  g->ctx->IAGetIndexBuffer(&ib, &ifmt, &ioff);
  if (ib) {
    unbound = 0;
    ib->Release();
  }
  ID3D11VertexShader *vs = NULL;
  g->ctx->VSGetShader(&vs, NULL, NULL);
  if (vs) {
    unbound = 0;
    vs->Release();
  }
  ID3D11PixelShader *ps = NULL;
  g->ctx->PSGetShader(&ps, NULL, NULL);
  if (ps) {
    unbound = 0;
    ps->Release();
  }
  ID3D11Buffer *vcb = NULL;
  g->ctx->VSGetConstantBuffers(0, 1, &vcb);
  if (vcb) {
    unbound = 0;
    vcb->Release();
  }
  ID3D11Buffer *pcb = NULL;
  g->ctx->PSGetConstantBuffers(0, 1, &pcb);
  if (pcb) {
    unbound = 0;
    pcb->Release();
  }
  ID3D11BlendState *bs = NULL;
  FLOAT bf[4] = {};
  UINT sm = 0;
  g->ctx->OMGetBlendState(&bs, bf, &sm);
  if (bs) {
    unbound = 0;
    bs->Release();
  }
  return unbound;
}
extern "C" size_t iv_d3d11_test_layer_read_rgba(iv_gpu *g, uint32_t layer, uint8_t *dst, size_t cap) {
  if (!g || !g->dev || !g->ctx || !dst) return 0;
  IvLayer *l = layer_find(g, layer, NULL);
  if (!l || !l->r || !l->r->t || l->r->f16) return 0;
  D3D11_TEXTURE2D_DESC td = {};
  l->r->t->GetDesc(&td);
  if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM) return 0;
  size_t need = (size_t)td.Width * (size_t)td.Height * 4u;
  if (!need || cap < need) return 0;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Usage = D3D11_USAGE_STAGING;
  td.BindFlags = 0;
  td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  td.MiscFlags = 0;
  ID3D11Texture2D *st = NULL;
  if (FAILED(g->dev->CreateTexture2D(&td, NULL, &st)) || !st) return 0;
  g->ctx->CopySubresourceRegion(st, 0, 0, 0, 0, l->r->t, 0, NULL);
  D3D11_MAPPED_SUBRESOURCE ms = {};
  size_t written = 0;
  if (SUCCEEDED(g->ctx->Map(st, 0, D3D11_MAP_READ, 0, &ms))) {
    for (UINT y = 0; y < td.Height; ++y) {
      const uint8_t *src = (const uint8_t *)ms.pData + (size_t)y * ms.RowPitch;
      uint8_t *row = dst + (size_t)y * td.Width * 4u;
      for (UINT x = 0; x < td.Width; ++x) {
        row[x * 4 + 0] = src[x * 4 + 2];
        row[x * 4 + 1] = src[x * 4 + 1];
        row[x * 4 + 2] = src[x * 4 + 0];
        row[x * 4 + 3] = src[x * 4 + 3];
      }
    }
    g->ctx->Unmap(st, 0);
    written = need;
  }
  st->Release();
  return written;
}
extern "C" int iv_d3d11_test_check_context_clean(iv_gpu *g) {
  if (!g || !g->ctx) return 0;
  int clean = 1;
  ID3D11PixelShader *ps = NULL;
  g->ctx->PSGetShader(&ps, NULL, NULL);
  if (ps) {
    IUnknown *id = ident(ps);
    for (uint32_t i = 0; i < g->n_programs; ++i)
      if (g->programs[i].ps && ident(g->programs[i].ps) == id) clean = 0;
    if (g->mesh_pipe.ps && ident(g->mesh_pipe.ps) == id) clean = 0;
    ps->Release();
  }
  ID3D11VertexShader *vs = NULL;
  g->ctx->VSGetShader(&vs, NULL, NULL);
  if (vs) {
    if (g->mesh_pipe.vs && ident(g->mesh_pipe.vs) == ident(vs)) clean = 0;
    vs->Release();
  }
  ID3D11InputLayout *il = NULL;
  g->ctx->IAGetInputLayout(&il);
  if (il) {
    if (g->mesh_pipe.il && ident(g->mesh_pipe.il) == ident(il)) clean = 0;
    il->Release();
  }
  ID3D11Buffer *cb = NULL;
  g->ctx->PSGetConstantBuffers(0, 1, &cb);
  if (cb) {
    IUnknown *id = ident(cb);
    if (g->custom_cb && ident(g->custom_cb) == id) clean = 0;
    if (g->mesh_pipe.cb && ident(g->mesh_pipe.cb) == id) clean = 0;
    cb->Release();
  }
  ID3D11Buffer *vcb = NULL;
  g->ctx->VSGetConstantBuffers(0, 1, &vcb);
  if (vcb) {
    if (g->mesh_pipe.cb && ident(g->mesh_pipe.cb) == ident(vcb)) clean = 0;
    vcb->Release();
  }
  ID3D11ShaderResourceView *srvs[8] = {};
  g->ctx->PSGetShaderResources(0, 8, srvs);
  for (int s = 0; s < 8; ++s) {
    if (!srvs[s]) continue;
    IUnknown *id = ident(srvs[s]);
    if (g->dummy_srv && ident(g->dummy_srv) == id) clean = 0;
    for (uint32_t i = 0; i < g->n_layers; ++i)
      if (g->layers[i].r->srv && ident(g->layers[i].r->srv) == id) clean = 0;
    srvs[s]->Release();
  }
  ID3D11RenderTargetView *rtv = NULL;
  g->ctx->OMGetRenderTargets(1, &rtv, NULL);
  if (rtv) {
    IUnknown *id = ident(rtv);
    for (uint32_t i = 0; i < g->n_layers; ++i)
      if (g->layers[i].r->rtv && ident(g->layers[i].r->rtv) == id) clean = 0;
    rtv->Release();
  }
  ID3D11Buffer *vb = NULL;
  UINT stride = 0, offset = 0;
  g->ctx->IAGetVertexBuffers(0, 1, &vb, &stride, &offset);
  if (vb) {
    IUnknown *id = ident(vb);
    if (g->layer_vbuf && ident(g->layer_vbuf) == id) clean = 0;
    if (g->mesh_vb && ident(g->mesh_vb) == id) clean = 0;
    vb->Release();
  }
  ID3D11Buffer *ib = NULL;
  DXGI_FORMAT ifmt = DXGI_FORMAT_UNKNOWN;
  UINT ioff = 0;
  g->ctx->IAGetIndexBuffer(&ib, &ifmt, &ioff);
  if (ib) {
    if (g->mesh_ib && ident(g->mesh_ib) == ident(ib)) clean = 0;
    ib->Release();
  }
  ID3D11BlendState *bs = NULL;
  FLOAT bf[4] = {};
  UINT sm = 0;
  g->ctx->OMGetBlendState(&bs, bf, &sm);
  if (bs) {
    IUnknown *id = ident(bs);
    for (int i = 0; i < 7; ++i)
      if (g->mesh_pipe.blend[i] && ident(g->mesh_pipe.blend[i]) == id) clean = 0;
    bs->Release();
  }
  ID3D11RasterizerState *rs = NULL;
  g->ctx->RSGetState(&rs);
  if (rs) {
    if (g->mesh_pipe.rs && ident(g->mesh_pipe.rs) != ident(g->core.raster) &&
        ident(g->mesh_pipe.rs) != ident(g->core.raster_cut) && ident(g->mesh_pipe.rs) == ident(rs))
      clean = 0;
    rs->Release();
  }
  return clean;
}
extern "C" int iv_d3d11_test_surface_ad_info(iv_gpu *g, uint32_t surface, uint64_t *serial_out,
                                             uint32_t *active_slots_out) {
  IvSurface *s = find_surface(g, surface);
  if (!s) return 0;
  if (serial_out) *serial_out = s->state.ad_frame_serial;
  if (active_slots_out) {
    uint32_t n = 0;
    for (int i = 0; i < MB_ADAPTIVE_MAX; ++i)
      if (s->state.ad_slots[i].active) ++n;
    *active_slots_out = n;
  }
  return 1;
}
extern "C" void iv_d3d11_test_g3d_stats(iv_gpu *g, uint32_t *bufs, uint32_t *samps, uint32_t *pipes, uint32_t *rts,
                                        uint64_t *live_buf_bytes, uint64_t *staging_bytes, uint64_t *rt_mem_bytes) {
  if (bufs) *bufs = (g && g->g3d_ready) ? (uint32_t)g->g3d_exec.buffers.count : 0u;
  if (samps) *samps = (g && g->g3d_ready) ? (uint32_t)g->g3d_exec.samplers.count : 0u;
  if (pipes) *pipes = (g && g->g3d_ready) ? (uint32_t)g->g3d_exec.pipelines.count : 0u;
  if (rts) *rts = (g && g->g3d_ready) ? (uint32_t)g->g3d_exec.rt_len : 0u;
  if (live_buf_bytes) *live_buf_bytes = g ? (uint64_t)g->g3d_live_buf_bytes : 0u;
  if (staging_bytes) *staging_bytes = g ? (uint64_t)g->g3d_staging_bytes : 0u;
  if (rt_mem_bytes) *rt_mem_bytes = (g && g->g3d_ready) ? mb_gpu3d_exec_rt_mem_bytes(&g->g3d_exec) : 0u;
}
extern "C" int iv_d3d11_test_check_invariants(iv_gpu *g) {
  if (!g) return 0;
  size_t sum_bytes = 0;
  for (int i = 0; i < IV_D3D11_SURFACES; ++i) sum_bytes += g->surfaces[i].bytes;
  for (uint32_t i = 0; i < g->n_layers; ++i) sum_bytes += g->layers[i].r->bytes;
  if (sum_bytes != g->bytes) return 0;
  size_t cap_seen = 64, n_seen = 0;
  IvRes **seen = (IvRes **)malloc(cap_seen * sizeof *seen);
  if (!seen) return 0;
  size_t sum_pending = 0;
  int ok = 1;
  for (int i = 0; i < IV_D3D11_SURFACES && ok; ++i) {
    for (int j = 0; j < IV_SLOTS && ok; ++j) {
      const IvSlot *slot = &g->surfaces[i].slot[j];
      if (!slot->busy) continue;
      for (uint32_t k = 0; k < slot->n_uses; ++k) {
        IvRes *r = slot->uses[k];
        if (!r || !r->leases) {
          ok = 0;
          break;
        }
        int dup = 0;
        for (size_t m = 0; m < n_seen; ++m)
          if (seen[m] == r) {
            dup = 1;
            break;
          }
        if (!dup) {
          if (n_seen == cap_seen) {
            cap_seen *= 2;
            IvRes **grown = (IvRes **)realloc(seen, cap_seen * sizeof *grown);
            if (!grown) {
              ok = 0;
              break;
            }
            seen = grown;
          }
          seen[n_seen++] = r;
          sum_pending += r->bytes;
        }
      }
    }
  }
  free(seen);
  return ok && sum_pending == g->pending ? 1 : 0;
}
#endif
