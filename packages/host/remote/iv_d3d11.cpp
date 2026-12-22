// The remote device on Direct3D 11 (iv_gpu.h): a guest's packets replayed into a host's BGRA8 targets with the
// Windows renderer's own core and passes (win_d3d_core.h, win_d3d_passes.h), nothing of a window. Each surface keeps
// its replica of the guest's atlas and images, a lease holds what a frame drew from till the host retires it, and
// every texture the service makes is counted against live_bytes. Wire v2 grants SHADER, LAYER, MESH, and GPU3D
// (service-scoped HLSL programs, target layers, 2D meshes, and 3D passes via gpu3d_exec.h) with Report v3 feedback.
// A device removed or reset is IV_DEVICE_LOST, kept till the service is destroyed.
#include "iv_gpu.h"
// The retained groups' entry points (groups.h, through the passes) under names of their own, so the service links
// beside a producer that holds them (iv_host.c, remote_win.cpp); it never takes a group.
#define mb_host_groups_here iv_d3d11_groups_here
#define mb_host_group_drop iv_d3d11_group_drop
#define mb_host_group_set iv_d3d11_group_set
#define mb_host_ways_here iv_d3d11_ways_here
#define mb_host_group_way iv_d3d11_group_way
#define mb_host_self_drive iv_d3d11_self_drive
#include "../native/win_d3d_core.h"
#include "../native/win_d3d_passes.h"
#undef mb_host_groups_here
#undef mb_host_group_drop
#undef mb_host_group_set
#undef mb_host_ways_here
#undef mb_host_group_way
#undef mb_host_self_drive
#include "../native/gpu3d_exec.h"
#include <stddef.h>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <vector>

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
              IV_G3D_TARGET_MIPMAPS == MB_GPU3D_TARGET_MIPMAPS,
              "wire 3D target flag bits must match gpu3d_exec.h");

enum {
  IV_D3D11_SURFACES = 32,
  // The Windows producer's glyph page side (win_text.cpp mb_atlas_size): page p starts at y = p * IV_D3D11_ATLAS_SIDE.
  // One page starts at 1024 texels and doubles to what a patch reaches; two or more are this side each.
  IV_D3D11_ATLAS_SIDE = 4096,
  IV_D3D11_ATLAS_FIRST = 1024,
  IV_D3D11_ATLAS_PAGES = 32,  // atlas_pages.h MB_ATLAS_PAGES_MOST
  IV_D3D11_IMAGE_MAX_ID = 0xffffff,
  IV_D3D11_PARTS = 8,
  IV_D3D11_GLASS_IDLE = 180
};

// What a target was last drawn with by this service (its private data): a later frame based on that serial may
// draw only its damage over it.
static const GUID iv_d3d11_kept_guid = {0x6c1f0b8e, 0x3d2a, 0x4f61, {0x9b, 0x52, 0x1e, 0x7a, 0x40, 0xc3, 0x88, 0x15}};
struct IvKept {
  uint64_t nonce, generation, serial;
  uint32_t surface;
  float scale;
};

// A replayed texture (surface atlas/image or service-scoped target layer): listed in a table and/or leased by slots.
struct IvRes {
  ID3D11Texture2D *t;
  ID3D11RenderTargetView *rtv;
  ID3D11ShaderResourceView *srv;
  size_t bytes;
  uint32_t w, h, pages, leases;
  int listed, is_f16, mipmaps;
};
struct IvEntry {
  uint32_t id;
  IvRes *r;
};
struct IvProgram {
  std::string source;
  ID3D11PixelShader *ps;
  uint32_t refs;
};
struct IvOpFailure {
  iv_op_fail_reason reason;
  uint32_t seq_lo;
  uint32_t layer_id;
  uint32_t aux;
};
struct IvG3dStagingEntry {
  std::vector<uint8_t> data;
  uint32_t usage;
  uint32_t total_length;
};
struct IvG3dStagingUndo {
  bool had_entry;
  IvG3dStagingEntry *old_entry;
  size_t old_received;
};
struct IvG3dPipeDesc {
  int64_t handle;
  std::vector<uint8_t> desc;
};
struct IvG3dTx {
  bool has_snap;
  mb_gpu3d_tables_snapshot snap;
  std::vector<int64_t> created_bufs;
  std::vector<int64_t> created_samps;
  std::vector<int64_t> created_pipes;
  std::vector<int64_t> pending_destroy_bufs;
  std::vector<int64_t> pending_destroy_samps;
  std::vector<int64_t> pending_destroy_pipes;
  size_t pending_destroy_bytes;
  size_t undo_live_buf_bytes;
  std::map<uint32_t, size_t> undo_buf_sizes;
  std::map<uint32_t, IvG3dPipeDesc> undo_pipe_descs;
  size_t undo_staging_bytes;
  std::map<uint32_t, IvG3dStagingEntry *> undo_staging;
  std::map<uint32_t, IvG3dStagingUndo> staging_undo;
  std::vector<IvG3dStagingEntry *> deferred_staging;
  std::vector<uint32_t> touched_g3d_layers;
  IvG3dTx() : has_snap(false), pending_destroy_bytes(0), undo_live_buf_bytes(0), undo_staging_bytes(0) {
    memset(&snap, 0, sizeof(snap));
  }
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
  IvRes **uses;
  uint32_t n_uses, cap_uses;
  IvG3dTx *g3d_tx;
};
struct IvSurface {
  iv_base base;
  uint64_t last;
  uint64_t seen_redraw_gen;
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

struct IvV2State {
  std::map<uint32_t, IvRes *> layers;
  std::map<uint32_t, IvProgram *> programs;
  std::vector<IvOpFailure> report_fails;
  std::map<uint32_t, size_t> g3d_buf_sizes;
  std::map<int64_t, size_t> g3d_handle_bytes;
  std::map<uint32_t, IvG3dStagingEntry *> g3d_staging;
  std::map<uint32_t, IvG3dPipeDesc> g3d_pipe_descs;
};

struct iv_gpu {
  ID3D11Device *dev;
  ID3D11DeviceContext *ctx;
  IUnknown *dev_id, *ctx_id;
  WinD3DCore core;
  WinD3DPassEnv env;
  WinD3DPasses passes;
  uint64_t epoch, nonce;
  uint32_t abi_version, capabilities, gpu3d_caps;
  // live: the surfaces' tables + layers; pending: what leases hold (each once); intermediates: passes' textures
  size_t live_bytes, bytes, layer_bytes, pending;
  IvInter *inter;
  size_t n_inter, cap_inter;
  ID3D11Buffer *vbuf;
  size_t vbuf_cap;
  ID3D11Buffer *layer_vbuf;
  size_t layer_vbuf_cap;
  ID3D11Buffer *custom_cb;
  // Lazy 2D mesh pipeline (matches win_render.cpp)
  ID3D11VertexShader *mesh_vs;
  ID3D11PixelShader *mesh_ps;
  ID3D11InputLayout *mesh_il;
  ID3D11Buffer *mesh_cb, *mesh_vb, *mesh_ib;
  size_t mesh_vb_cap, mesh_ib_cap;
  ID3D11RasterizerState *mesh_rs;
  ID3D11BlendState *mesh_blend[7];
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
  // Wire v2 ops / report / 3D executor state
  IvV2State *v2;
  uint64_t ops_applied, content_lost, redraw_gen, fail_total;
  uint64_t last_reported_ops, last_reported_lost;
  uint32_t last_reported_g3d_caps;
  int report_dirty, report_overflow;
  const mb_gpu3d_host_api *g3d_real_api;
  mb_gpu3d_host_api g3d_wrapped_api;
  mb_gpu3d_exec g3d_exec;
  int g3d_ready;
  int64_t g3d_last_rc;
  IvG3dTx *g3d_active_tx;
  size_t g3d_live_buf_bytes;
  size_t g3d_staging_bytes;
  size_t g3d_pending_destroy_bytes;
  // the ground's alpha drawn last: kept blurs are of grounds at it
  float last_clear_a;
  // what the frame being drawn resolves through (the hooks') and what kept glass blurs are kept against
  IvSurface *cur;
  const std::map<uint32_t, IvRes *> *cur_layers;
  ID3D11ShaderResourceView *backdrop_srv;
  uint32_t backdrop_id;
  int32_t atlas_gen;
  uint64_t atlas_seq, image_seq;
  uint32_t last_surface;
  iv_result pass_error;
  int lost, glass_idle;
  IvSurface surfaces[IV_D3D11_SURFACES];
};

static thread_local iv_gpu *g_g3d_gpu = NULL;
struct G3dGpuScope {
  iv_gpu *prev;
  explicit G3dGpuScope(iv_gpu *g) : prev(g_g3d_gpu) { g_g3d_gpu = g; }
  ~G3dGpuScope() { g_g3d_gpu = prev; }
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
};
#ifdef IV_D3D11_TEST
static int fault_at, fault_skip;
static HRESULT fault_hr;
static HRESULT fault(int at) {
  if (fault_at != at) return S_OK;
  if (fault_skip > 0) {
    --fault_skip;
    return S_OK;
  }
  return fault_hr;
}
// (the first `skip` reaches of `at` made as usual, every later one answered `hr`)
extern "C" void iv_d3d11_test_fault_after(int at, long hr, int skip) {
  fault_at = at;
  fault_hr = (HRESULT)hr;
  fault_skip = skip > 0 ? skip : 0;
}
extern "C" void iv_d3d11_test_fault(int at, long hr) { iv_d3d11_test_fault_after(at, hr, 0); }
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

static int is_valid_utf8(const uint8_t *s, size_t n) {
  size_t i = 0;
  while (i < n) {
    uint8_t c = s[i];
    if (c < 0x80) {
      i += 1;
    } else if ((c & 0xe0) == 0xc0) {
      if (i + 1 >= n || (s[i + 1] & 0xc0) != 0x80) return 0;
      uint32_t cp = ((uint32_t)(c & 0x1f) << 6) | (uint32_t)(s[i + 1] & 0x3f);
      if (cp < 0x80) return 0;
      i += 2;
    } else if ((c & 0xf0) == 0xe0) {
      if (i + 2 >= n || (s[i + 1] & 0xc0) != 0x80 || (s[i + 2] & 0xc0) != 0x80) return 0;
      uint32_t cp = ((uint32_t)(c & 0x0f) << 12) | ((uint32_t)(s[i + 1] & 0x3f) << 6) | (uint32_t)(s[i + 2] & 0x3f);
      if (cp < 0x800 || (cp >= 0xd800 && cp <= 0xdfff)) return 0;
      i += 3;
    } else if ((c & 0xf8) == 0xf0) {
      if (i + 3 >= n || (s[i + 1] & 0xc0) != 0x80 || (s[i + 2] & 0xc0) != 0x80 || (s[i + 3] & 0xc0) != 0x80)
        return 0;
      uint32_t cp = ((uint32_t)(c & 0x07) << 18) | ((uint32_t)(s[i + 1] & 0x3f) << 12) |
                    ((uint32_t)(s[i + 2] & 0x3f) << 6) | (uint32_t)(s[i + 3] & 0x3f);
      if (cp < 0x10000 || cp > 0x10ffff) return 0;
      i += 4;
    } else {
      return 0;
    }
  }
  return 1;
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
  if (r->srv) r->srv->Release();
  if (r->rtv) r->rtv->Release();
  if (r->t) r->t->Release();
  free(r);
}

static void prog_release(IvProgram *p) {
  if (!p) return;
  if (--p->refs == 0) {
    if (p->ps) p->ps->Release();
    delete p;
  }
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

static size_t layer_tex_bytes(uint32_t w, uint32_t h, int is_f16, int mips) {
  size_t bpp = is_f16 ? 8u : 4u;
  size_t total = (size_t)w * (size_t)h * bpp;
  if (mips) {
    uint32_t mw = w, mh = h;
    while (mw > 1u || mh > 1u) {
      if (mw > 1u) mw >>= 1;
      if (mh > 1u) mh >>= 1;
      total += (size_t)mw * (size_t)mh * bpp;
    }
  }
  return total;
}

static IvRes *layer_res_make(iv_gpu *g, uint32_t w, uint32_t h, int is_f16, int mips) {
  IvRes *r = (IvRes *)calloc(1, sizeof *r);
  if (!r) return NULL;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = w;
  td.Height = h;
  td.ArraySize = 1;
  td.MipLevels = mips ? 0 : 1;
  if (mips) td.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
  td.Format = is_f16 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  HRESULT hr = fault(IV_D3D11_FAULT_RES_TEXTURE);
  if (SUCCEEDED(hr)) hr = g->dev->CreateTexture2D(&td, NULL, &r->t);
  if (SUCCEEDED(hr) && r->t) {
    hr = fault(IV_D3D11_FAULT_RTV);
    if (SUCCEEDED(hr)) hr = g->dev->CreateRenderTargetView(r->t, NULL, &r->rtv);
  }
  if (SUCCEEDED(hr) && r->rtv) {
    hr = fault(IV_D3D11_FAULT_RES_VIEW);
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
  r->is_f16 = is_f16;
  r->mipmaps = mips;
  r->bytes = layer_tex_bytes(w, h, is_f16, mips);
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

// ---- 3D executor wrapper & transactional lifecycle (mirrors iv_metal.m) ----

static int64_t g3d_wrap_buffer_new(int64_t dev_h, int usage, const void *data, int64_t len, char **err) {
  iv_gpu *g = g_g3d_gpu;
  int64_t h = g->g3d_real_api->buffer_new(dev_h, usage, data, len, err);
  if (h < 0) {
    g->g3d_last_rc = h;
  } else if (h > 0) {
    try {
      g->v2->g3d_handle_bytes[h] = (size_t)len;
      if (g->g3d_active_tx) g->g3d_active_tx->created_bufs.push_back(h);
    } catch (...) {
      g->g3d_real_api->buffer_destroy(dev_h, h);
      g->v2->g3d_handle_bytes.erase(h);
      throw;
    }
  }
  return h;
}

static void g3d_wrap_buffer_destroy(int64_t dev_h, int64_t h) {
  iv_gpu *g = g_g3d_gpu;
  if (h <= 0 || !g) return;
  if (g->g3d_active_tx) {
    g->g3d_active_tx->pending_destroy_bufs.push_back(h);
    auto it = g->v2->g3d_handle_bytes.find(h);
    size_t sz = it != g->v2->g3d_handle_bytes.end() ? it->second : 0;
    g->g3d_active_tx->pending_destroy_bytes += sz;
    g->g3d_pending_destroy_bytes += sz;
  } else if (g->g3d_real_api) {
    g->g3d_real_api->buffer_destroy(dev_h, h);
    g->v2->g3d_handle_bytes.erase(h);
  }
}

static int64_t g3d_wrap_sampler_new(int64_t dev_h, int ws, int wt, int mag, int min, int cmp, char **err) {
  iv_gpu *g = g_g3d_gpu;
  int64_t h = g->g3d_real_api->sampler_new(dev_h, ws, wt, mag, min, cmp, err);
  if (h < 0) {
    g->g3d_last_rc = h;
  } else if (h > 0 && g->g3d_active_tx) {
    try {
      g->g3d_active_tx->created_samps.push_back(h);
    } catch (...) {
      g->g3d_real_api->sampler_destroy(dev_h, h);
      throw;
    }
  }
  return h;
}

static void g3d_wrap_sampler_destroy(int64_t dev_h, int64_t h) {
  iv_gpu *g = g_g3d_gpu;
  if (h <= 0 || !g) return;
  if (g->g3d_active_tx) g->g3d_active_tx->pending_destroy_samps.push_back(h);
  else if (g->g3d_real_api) g->g3d_real_api->sampler_destroy(dev_h, h);
}

static int64_t g3d_wrap_pipeline_new(int64_t dev_h, const void *desc, int64_t len, char **err) {
  iv_gpu *g = g_g3d_gpu;
  int64_t h = g->g3d_real_api->pipeline_new(dev_h, desc, len, err);
  if (h < 0) {
    g->g3d_last_rc = h;
  } else if (h > 0 && g->g3d_active_tx) {
    try {
      g->g3d_active_tx->created_pipes.push_back(h);
    } catch (...) {
      g->g3d_real_api->pipeline_destroy(dev_h, h);
      throw;
    }
  }
  return h;
}

static void g3d_wrap_pipeline_destroy(int64_t dev_h, int64_t h) {
  iv_gpu *g = g_g3d_gpu;
  if (h <= 0 || !g) return;
  if (g->g3d_active_tx) g->g3d_active_tx->pending_destroy_pipes.push_back(h);
  else if (g->g3d_real_api) g->g3d_real_api->pipeline_destroy(dev_h, h);
}

static int64_t g3d_wrap_rt_wrap(int64_t dev_h, const mb_gpu3d_host_texture *color, int depth_fmt, int samples,
                                char **err) {
  iv_gpu *g = g_g3d_gpu;
  int64_t h = g->g3d_real_api->rt_wrap(dev_h, color, depth_fmt, samples, err);
  if (h < 0) g->g3d_last_rc = h;
  return h;
}

static int64_t g3d_wrap_texture_wrap(int64_t dev_h, const mb_gpu3d_host_texture *tex, char **err) {
  iv_gpu *g = g_g3d_gpu;
  int64_t h = g->g3d_real_api->texture_wrap(dev_h, tex, err);
  if (h < 0) g->g3d_last_rc = h;
  return h;
}

static int g3d_wrap_render_pass_host(int64_t dev_h, int64_t rt, const void *pass, int64_t len, void *cmd, char **err) {
  iv_gpu *g = g_g3d_gpu;
  int rc = g->g3d_real_api->render_pass_host(dev_h, rt, pass, len, cmd, err);
  if (rc < 0) g->g3d_last_rc = rc;
  return rc;
}

static void g3d_tx_free_snap(IvG3dTx *tx) {
  if (!tx || !tx->has_snap) return;
  mb_gpu3d_map_free(&tx->snap.buffers);
  mb_gpu3d_map_free(&tx->snap.samplers);
  mb_gpu3d_map_free(&tx->snap.pipelines);
  memset(&tx->snap, 0, sizeof(tx->snap));
  tx->has_snap = false;
}

static bool g3d_tx_commit_cpu(IvG3dTx *tx) {
  if (!tx) return false;
  for (IvG3dStagingEntry *e : tx->deferred_staging) delete e;
  tx->deferred_staging.clear();
  tx->staging_undo.clear();
  tx->undo_staging.clear();
  tx->undo_buf_sizes.clear();
  tx->undo_pipe_descs.clear();
  tx->created_bufs.clear();
  tx->created_samps.clear();
  tx->created_pipes.clear();
  tx->touched_g3d_layers.clear();
  g3d_tx_free_snap(tx);
  return !tx->pending_destroy_bufs.empty() || !tx->pending_destroy_samps.empty() ||
         !tx->pending_destroy_pipes.empty() || tx->pending_destroy_bytes > 0;
}

static void g3d_tx_commit(iv_gpu *g, IvG3dTx *tx) {
  if (!g || !tx) return;
  G3dGpuScope scope(g);
  if (g->g3d_ready && g->g3d_real_api && g->g3d_exec.dev > 0) {
    int64_t dev_h = g->g3d_exec.dev;
    for (int64_t h : tx->pending_destroy_bufs) {
      g->g3d_real_api->buffer_destroy(dev_h, h);
      g->v2->g3d_handle_bytes.erase(h);
    }
    for (int64_t h : tx->pending_destroy_samps) g->g3d_real_api->sampler_destroy(dev_h, h);
    for (int64_t h : tx->pending_destroy_pipes) g->g3d_real_api->pipeline_destroy(dev_h, h);
  }
  if (g->g3d_pending_destroy_bytes >= tx->pending_destroy_bytes)
    g->g3d_pending_destroy_bytes -= tx->pending_destroy_bytes;
  else
    g->g3d_pending_destroy_bytes = 0;
  tx->pending_destroy_bufs.clear();
  tx->pending_destroy_samps.clear();
  tx->pending_destroy_pipes.clear();
  tx->pending_destroy_bytes = 0;
  g3d_tx_commit_cpu(tx);
}

static void g3d_tx_rollback(iv_gpu *g, IvG3dTx *tx) {
  if (!g || !tx) return;
  G3dGpuScope scope(g);
  if (tx->has_snap) {
    mb_gpu3d_exec_tables_restore(&g->g3d_exec, &tx->snap);
    tx->has_snap = false;
  }
  if (g->g3d_ready && g->g3d_real_api && g->g3d_exec.dev > 0) {
    int64_t dev_h = g->g3d_exec.dev;
    for (int64_t h : tx->created_bufs) {
      g->g3d_real_api->buffer_destroy(dev_h, h);
      g->v2->g3d_handle_bytes.erase(h);
    }
    for (int64_t h : tx->created_samps) g->g3d_real_api->sampler_destroy(dev_h, h);
    for (int64_t h : tx->created_pipes) g->g3d_real_api->pipeline_destroy(dev_h, h);
    for (uint32_t lid : tx->touched_g3d_layers) mb_gpu3d_exec_invalidate_layer(&g->g3d_exec, (int32_t)lid);
  }
  if (g->g3d_pending_destroy_bytes >= tx->pending_destroy_bytes)
    g->g3d_pending_destroy_bytes -= tx->pending_destroy_bytes;
  else
    g->g3d_pending_destroy_bytes = 0;
  g->g3d_live_buf_bytes = tx->undo_live_buf_bytes;
  g->v2->g3d_buf_sizes = std::move(tx->undo_buf_sizes);
  g->v2->g3d_pipe_descs = std::move(tx->undo_pipe_descs);
  g->g3d_staging_bytes = tx->undo_staging_bytes;
  // Allocation-free staging restore: delete entries created during this tx, shrink modified pre-tx entries,
  // and move the pre-tx staging map back without allocating any map nodes.
  for (auto &kv : g->v2->g3d_staging) {
    auto uit = tx->undo_staging.find(kv.first);
    if (uit == tx->undo_staging.end() || uit->second != kv.second) delete kv.second;
  }
  for (auto &kv : tx->staging_undo) {
    const IvG3dStagingUndo &u = kv.second;
    if (u.had_entry && u.old_entry && u.old_entry->data.size() > u.old_received) {
      u.old_entry->data.resize(u.old_received);
    }
  }
  g->v2->g3d_staging = std::move(tx->undo_staging);
  for (IvG3dStagingEntry *e : tx->deferred_staging) {
    bool live = false;
    for (auto &kv : g->v2->g3d_staging) {
      if (kv.second == e) { live = true; break; }
    }
    if (!live) delete e;
  }
  tx->deferred_staging.clear();
  tx->staging_undo.clear();
  tx->undo_staging.clear();
  tx->created_bufs.clear();
  tx->created_samps.clear();
  tx->created_pipes.clear();
  tx->pending_destroy_bufs.clear();
  tx->pending_destroy_samps.clear();
  tx->pending_destroy_pipes.clear();
  tx->pending_destroy_bytes = 0;
}

static bool g3d_rc_is_content(int64_t rc) { return rc == -1 || rc == -4 || rc == -5 || rc == -6; }

static bool g3d_can_destroy_buf(iv_gpu *g, uint32_t bid) {
  auto bit = g->v2->g3d_buf_sizes.find(bid);
  return bit == g->v2->g3d_buf_sizes.end() ||
         bit->second <= room(IV_GPU3D_LIVE_BYTES, g->g3d_pending_destroy_bytes);
}

static bool g3d_tx_ensure(iv_gpu *g, IvG3dTx *tx) {
  if (!tx || !g || !g->g3d_ready) return false;
  if (tx->has_snap) return true;
  std::map<uint32_t, size_t> buf_sizes_copy = g->v2->g3d_buf_sizes;
  std::map<uint32_t, IvG3dPipeDesc> pipe_descs_copy = g->v2->g3d_pipe_descs;
  std::map<uint32_t, IvG3dStagingEntry *> staging_copy = g->v2->g3d_staging;
  mb_gpu3d_tables_snapshot snap = {};
  if (!mb_gpu3d_exec_tables_save(&g->g3d_exec, &snap)) return false;
  tx->snap = snap;
  tx->undo_live_buf_bytes = g->g3d_live_buf_bytes;
  tx->undo_buf_sizes = std::move(buf_sizes_copy);
  tx->undo_pipe_descs = std::move(pipe_descs_copy);
  tx->undo_staging = std::move(staging_copy);
  tx->undo_staging_bytes = g->g3d_staging_bytes;
  tx->has_snap = true;
  g->g3d_active_tx = tx;
  return true;
}

static void g3d_staging_record_undo(iv_gpu *g, IvG3dTx *tx, uint32_t bid) {
  if (!tx || tx->staging_undo.count(bid)) return;
  auto it = g->v2->g3d_staging.find(bid);
  IvG3dStagingUndo u = {};
  u.had_entry = (it != g->v2->g3d_staging.end());
  u.old_entry = u.had_entry ? it->second : NULL;
  u.old_received = u.old_entry ? u.old_entry->data.size() : 0;
  tx->staging_undo[bid] = u;
}

static void g3d_staging_drop_id(iv_gpu *g, IvG3dTx *tx, uint32_t bid) {
  auto it = g->v2->g3d_staging.find(bid);
  if (it == g->v2->g3d_staging.end()) return;
  IvG3dStagingEntry *cur = it->second;
  g3d_staging_record_undo(g, tx, bid);
  if (g->g3d_staging_bytes >= cur->data.size()) g->g3d_staging_bytes -= cur->data.size();
  else g->g3d_staging_bytes = 0;
  tx->deferred_staging.push_back(cur);
  g->v2->g3d_staging.erase(it);
}

static void g3d_staging_clear_all(iv_gpu *g, IvG3dTx *tx) {
  for (auto &kv : g->v2->g3d_staging) {
    g3d_staging_record_undo(g, tx, kv.first);
    tx->deferred_staging.push_back(kv.second);
  }
  g->v2->g3d_staging.clear();
  g->g3d_staging_bytes = 0;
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
  if (slot->g3d_tx) {
    g3d_tx_commit(g, slot->g3d_tx);
    delete slot->g3d_tx;
    slot->g3d_tx = NULL;
  }
  for (uint32_t i = 0; i < slot->n_uses; ++i) {
    IvRes *r = slot->uses[i];
    if (--r->leases == 0) {
      g->pending -= r->bytes;
      res_maybe_free(r);
    }
  }
  free(slot->uses);
  slot->uses = NULL;
  slot->n_uses = slot->cap_uses = 0;
  if (slot->target) slot->target->Release();
  slot->target = NULL;
  slot->busy = 0;
}

// What the host may have left on its context that the passes never set and would silently drop draws, copies or
// clears: geometry, hull and domain shaders, stream output, depth-stencil, and predication.
static void host_state_off(iv_gpu *g) {
  g->ctx->SetPredication(NULL, FALSE);
  g->ctx->GSSetShader(NULL, NULL, 0);
  g->ctx->HSSetShader(NULL, NULL, 0);
  g->ctx->DSSetShader(NULL, NULL, 0);
  g->ctx->SOSetTargets(0, NULL, NULL);
  g->ctx->OMSetDepthStencilState(NULL, 0);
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

// ---- the passes' hooks ----

static ID3D11ShaderResourceView *hook_srv(void *user, int tid) {
  iv_gpu *g = (iv_gpu *)user;
  if (g->backdrop_srv && tid > 0 && (uint32_t)tid == g->backdrop_id) return g->backdrop_srv;
  if (tid > MB_LAYER_TEX && g->cur_layers) {
    auto it = g->cur_layers->find((uint32_t)tid);
    return it != g->cur_layers->end() ? it->second->srv : NULL;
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

// ---- Wire v2 custom HLSL shader, 2D mesh pipeline, and 3D pass helpers ----

static ID3D11PixelShader *compile_custom_hlsl(iv_gpu *g, const char *src, size_t len) {
  static const char *kPre =
      "cbuffer _InvarU : register(b0) { float4 _invar_res; float4 _u[16]; };\n"
      "Texture2D _t0 : register(t0);\n"
      "Texture2D _t1 : register(t1);\n"
      "Texture2D _t2 : register(t2);\n"
      "Texture2D _t3 : register(t3);\n"
      "SamplerState _s : register(s0);\n"
      "#define invar_res (_invar_res.xy)\n"
      "float4 invar_u(int i) { return _u[clamp(i, 0, 15)]; }\n"
      "float4 invar_tex0(float2 uv) { return _t0.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex0_lod(float2 uv, float lod) { return _t0.SampleLevel(_s, uv, lod); }\n"
      "float4 invar_tex1(float2 uv) { return _t1.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex1_lod(float2 uv, float lod) { return _t1.SampleLevel(_s, uv, lod); }\n"
      "float4 invar_tex2(float2 uv) { return _t2.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex2_lod(float2 uv, float lod) { return _t2.SampleLevel(_s, uv, lod); }\n"
      "float4 invar_tex3(float2 uv) { return _t3.SampleLevel(_s, uv, 0); }\n"
      "float4 invar_tex3_lod(float2 uv, float lod) { return _t3.SampleLevel(_s, uv, lod); }\n"
      "float2 _iv_v2(float x) { return float2(x, x); }\n"
      "float2 _iv_v2(float x, float y) { return float2(x, y); }\n"
      "float2 _iv_v2(float2 v) { return v; }\n"
      "float3 _iv_v3(float x) { return float3(x, x, x); }\n"
      "float3 _iv_v3(float x, float y, float z) { return float3(x, y, z); }\n"
      "float3 _iv_v3(float2 v, float z) { return float3(v, z); }\n"
      "float3 _iv_v3(float x, float2 v) { return float3(x, v); }\n"
      "float3 _iv_v3(float3 v) { return v; }\n"
      "float4 _iv_v4(float x) { return float4(x, x, x, x); }\n"
      "float4 _iv_v4(float x, float y, float z, float w) { return float4(x, y, z, w); }\n"
      "float4 _iv_v4(float2 v, float z, float w) { return float4(v, z, w); }\n"
      "float4 _iv_v4(float x, float2 v, float w) { return float4(x, v, w); }\n"
      "float4 _iv_v4(float x, float y, float2 v) { return float4(x, y, v); }\n"
      "float4 _iv_v4(float2 a, float2 b) { return float4(a, b); }\n"
      "float4 _iv_v4(float3 v, float w) { return float4(v, w); }\n"
      "float4 _iv_v4(float x, float3 v) { return float4(x, v); }\n"
      "float4 _iv_v4(float4 v) { return v; }\n"
      "float mix(float a, float b, float t) { return lerp(a, b, t); }\n"
      "float2 mix(float2 a, float2 b, float t) { return lerp(a, b, t); }\n"
      "float2 mix(float2 a, float2 b, float2 t) { return lerp(a, b, t); }\n"
      "float3 mix(float3 a, float3 b, float t) { return lerp(a, b, t); }\n"
      "float3 mix(float3 a, float3 b, float3 t) { return lerp(a, b, t); }\n"
      "float4 mix(float4 a, float4 b, float t) { return lerp(a, b, t); }\n"
      "float4 mix(float4 a, float4 b, float4 t) { return lerp(a, b, t); }\n"
      "float fract(float x) { return frac(x); }\n"
      "float2 fract(float2 x) { return frac(x); }\n"
      "float3 fract(float3 x) { return frac(x); }\n"
      "float4 fract(float4 x) { return frac(x); }\n"
      "float invar_mod(float x, float y) { return x - y * floor(x / y); }\n"
      "float2 invar_mod(float2 x, float y) { return x - y * floor(x / y); }\n"
      "float2 invar_mod(float2 x, float2 y) { return x - y * floor(x / y); }\n"
      "float3 invar_mod(float3 x, float y) { return x - y * floor(x / y); }\n"
      "float3 invar_mod(float3 x, float3 y) { return x - y * floor(x / y); }\n"
      "float4 invar_mod(float4 x, float y) { return x - y * floor(x / y); }\n"
      "float4 invar_mod(float4 x, float4 y) { return x - y * floor(x / y); }\n";
  static const char *kSuf =
      "\nfloat4 _invar_fs(float4 pos : SV_Position) : SV_Target {\n"
      "  return invar_frag(pos.xy / invar_res);\n"
      "}\n";
  std::string full;
  full.reserve(strlen(kPre) + len + strlen(kSuf));
  full.append(kPre);
  full.append(src, len);
  full.append(kSuf);
  ID3DBlob *code = NULL, *err = NULL;
  HRESULT hr = D3DCompile(full.data(), full.size(), "invar_custom", NULL, NULL, "_invar_fs", "ps_4_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
  if (err) err->Release();
  if (FAILED(hr) || !code) {
    if (code) code->Release();
    return NULL;
  }
  ID3D11PixelShader *ps = NULL;
  hr = g->dev->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), NULL, &ps);
  code->Release();
  if (FAILED(hr) || !ps) {
    lost_by(g, hr);
    return NULL;
  }
  return ps;
}

static int ensure_mesh_pipeline(iv_gpu *g) {
  if (g->mesh_vs && g->mesh_ps && g->mesh_il && g->mesh_cb && g->mesh_rs &&
      g->mesh_blend[0] && g->mesh_blend[1] && g->mesh_blend[2] && g->mesh_blend[3] &&
      g->mesh_blend[4] && g->mesh_blend[5] && g->mesh_blend[6])
    return 1;
  static const char *kMeshHLSL =
      "cbuffer MeshU : register(b0) {\n"
      "  float4 u_view;\n"
      "  float4 u_sel1;\n"
      "  float4 u_sel2;\n"
      "  float4 u_tintAlpha;\n"
      "  float4 u_params;\n"
      "};\n"
      "Texture2D uTex : register(t0);\n"
      "Texture2D uMaskTex : register(t1);\n"
      "SamplerState uSampler : register(s0);\n"
      "struct VSIn { float2 pos : POSITION; float2 uv : TEXCOORD0; };\n"
      "struct VSOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; float2 scr : TEXCOORD1; };\n"
      "VSOut vs_main(VSIn inp) {\n"
      "  float2 p = float2((inp.pos.x - u_view.x) * u_view.z, -(inp.pos.y - u_view.y) * u_view.w);\n"
      "  VSOut o;\n"
      "  o.pos = float4(p, 0.0, 1.0);\n"
      "  o.uv = inp.uv;\n"
      "  o.scr = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);\n"
      "  return o;\n"
      "}\n"
      "float4 ps_main(VSOut inp) : SV_Target {\n"
      "  float4 c = u_params.y > 0.5 ? uTex.Sample(uSampler, inp.uv) : float4(1.0, 1.0, 1.0, 1.0);\n"
      "  c = float4(c.rgb * u_tintAlpha.rgb, c.a);\n"
      "  float mode = u_params.x;\n"
      "  float alpha = u_tintAlpha.a;\n"
      "  if (mode > 1.5) {\n"
      "    float a = c.a * alpha;\n"
      "    return float4(a, a, a, a);\n"
      "  }\n"
      "  float f = 1.0;\n"
      "  float s1 = dot(u_sel1, float4(1.0, 1.0, 1.0, 1.0));\n"
      "  float s2 = dot(u_sel2, float4(1.0, 1.0, 1.0, 1.0));\n"
      "  if (s1 > 0.5 || s2 > 0.5) {\n"
      "    float4 m = uMaskTex.Sample(uSampler, saturate(inp.scr));\n"
      "    if (s1 > 0.5) f *= dot(m, u_sel1);\n"
      "    if (s2 > 0.5) f *= dot(m, u_sel2);\n"
      "  }\n"
      "  c *= alpha * f;\n"
      "  if (mode > 0.5) {\n"
      "    return float4(float3(1.0 - c.a, 1.0 - c.a, 1.0 - c.a) + c.rgb, 1.0);\n"
      "  }\n"
      "  return c;\n"
      "}\n";
  ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
  ID3D11VertexShader *n_vs = NULL;
  ID3D11PixelShader *n_ps = NULL;
  ID3D11InputLayout *n_il = NULL;
  ID3D11Buffer *n_cb = NULL;
  ID3D11RasterizerState *n_rs = NULL;
  ID3D11BlendState *n_bl[7] = {};
  int ok = 0;
  HRESULT hr = D3DCompile(kMeshHLSL, strlen(kMeshHLSL), "invar_mesh", NULL, NULL, "vs_main", "vs_4_0",
                          D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &vsb, &err);
  if (err) { err->Release(); err = NULL; }
  if (FAILED(hr) || !vsb) goto fail;
  hr = D3DCompile(kMeshHLSL, strlen(kMeshHLSL), "invar_mesh", NULL, NULL, "ps_main", "ps_4_0",
                  D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &psb, &err);
  if (err) { err->Release(); err = NULL; }
  if (FAILED(hr) || !psb) goto fail;
  hr = g->dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), NULL, &n_vs);
  if (FAILED(hr) || !n_vs) { lost_by(g, hr); goto fail; }
  hr = g->dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), NULL, &n_ps);
  if (FAILED(hr) || !n_ps) { lost_by(g, hr); goto fail; }
  static const D3D11_INPUT_ELEMENT_DESC il_desc[2] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
  };
  hr = g->dev->CreateInputLayout(il_desc, 2, vsb->GetBufferPointer(), vsb->GetBufferSize(), &n_il);
  if (FAILED(hr) || !n_il) { lost_by(g, hr); goto fail; }
  {
    D3D11_BUFFER_DESC cbd = {};
    cbd.ByteWidth = 20 * sizeof(float);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    hr = g->dev->CreateBuffer(&cbd, NULL, &n_cb);
    if (FAILED(hr) || !n_cb) { lost_by(g, hr); goto fail; }
    D3D11_RASTERIZER_DESC rsd = {};
    rsd.FillMode = D3D11_FILL_SOLID;
    rsd.CullMode = D3D11_CULL_NONE;
    rsd.DepthClipEnable = TRUE;
    hr = g->dev->CreateRasterizerState(&rsd, &n_rs);
    if (FAILED(hr) || !n_rs) { lost_by(g, hr); goto fail; }
    static const uint8_t kMaskBits[4] = {
        D3D11_COLOR_WRITE_ENABLE_RED,
        D3D11_COLOR_WRITE_ENABLE_GREEN,
        D3D11_COLOR_WRITE_ENABLE_BLUE,
        D3D11_COLOR_WRITE_ENABLE_ALPHA,
    };
    for (int i = 0; i < 7; ++i) {
      D3D11_BLEND_DESC bd = {};
      D3D11_RENDER_TARGET_BLEND_DESC &b = bd.RenderTarget[0];
      b.BlendEnable = TRUE;
      b.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      if (i == 0) {
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
      } else if (i == 1) {
        b.SrcBlend = D3D11_BLEND_DEST_COLOR;
        b.DestBlend = D3D11_BLEND_ZERO;
        b.BlendOp = D3D11_BLEND_OP_ADD;
        b.SrcBlendAlpha = D3D11_BLEND_ZERO;
        b.DestBlendAlpha = D3D11_BLEND_ONE;
        b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
      } else if (i == 2) {
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_ONE;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_ADD;
      } else {
        b.SrcBlend = b.SrcBlendAlpha = D3D11_BLEND_ONE;
        b.DestBlend = b.DestBlendAlpha = D3D11_BLEND_ONE;
        b.BlendOp = b.BlendOpAlpha = D3D11_BLEND_OP_MAX;
        b.RenderTargetWriteMask = kMaskBits[i - 3];
      }
      hr = g->dev->CreateBlendState(&bd, &n_bl[i]);
      if (FAILED(hr) || !n_bl[i]) { lost_by(g, hr); goto fail; }
    }
  }
  ok = 1;
fail:
  if (vsb) vsb->Release();
  if (psb) psb->Release();
  if (!ok) {
    for (int i = 0; i < 7; ++i) if (n_bl[i]) n_bl[i]->Release();
    if (n_rs) n_rs->Release();
    if (n_cb) n_cb->Release();
    if (n_il) n_il->Release();
    if (n_ps) n_ps->Release();
    if (n_vs) n_vs->Release();
    return 0;
  }
  g->mesh_vs = n_vs; g->mesh_ps = n_ps; g->mesh_il = n_il; g->mesh_cb = n_cb; g->mesh_rs = n_rs;
  for (int i = 0; i < 7; ++i) g->mesh_blend[i] = n_bl[i];
  return 1;
}

static void release_mesh_pipeline(iv_gpu *g) {
  for (int i = 0; i < 7; ++i) {
    if (g->mesh_blend[i]) g->mesh_blend[i]->Release();
    g->mesh_blend[i] = NULL;
  }
  if (g->mesh_rs) g->mesh_rs->Release();
  if (g->mesh_cb) g->mesh_cb->Release();
  if (g->mesh_il) g->mesh_il->Release();
  if (g->mesh_ps) g->mesh_ps->Release();
  if (g->mesh_vs) g->mesh_vs->Release();
  if (g->mesh_vb) g->mesh_vb->Release();
  if (g->mesh_ib) g->mesh_ib->Release();
  g->mesh_rs = NULL; g->mesh_cb = NULL; g->mesh_il = NULL; g->mesh_ps = NULL; g->mesh_vs = NULL;
  g->mesh_vb = NULL; g->mesh_ib = NULL; g->mesh_vb_cap = g->mesh_ib_cap = 0;
}

static int win_gpu3d_fmt_from_dxgi(DXGI_FORMAT fmt) {
  switch (fmt) {
    case DXGI_FORMAT_B8G8R8A8_UNORM: return MB_GPU3D_FMT_BGRA8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM: return MB_GPU3D_FMT_RGBA8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: return MB_GPU3D_FMT_RGBA8_UNORM_SRGB;
    case DXGI_FORMAT_R16G16_FLOAT: return MB_GPU3D_FMT_RG16_FLOAT;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: return MB_GPU3D_FMT_RGBA16_FLOAT;
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return MB_GPU3D_FMT_RGBA32_FLOAT;
    default: return MB_GPU3D_FMT_NONE;
  }
}

static int fill_g3d_host_tex(ID3D11Texture2D *tex, mb_gpu3d_host_texture *out) {
  if (!tex || !out) return 0;
  D3D11_TEXTURE2D_DESC td = {};
  tex->GetDesc(&td);
  int fmt = win_gpu3d_fmt_from_dxgi(td.Format);
  if (fmt == MB_GPU3D_FMT_NONE || td.ArraySize != 1 || td.SampleDesc.Count != 1) return 0;
  memset(out, 0, sizeof(*out));
  out->struct_size = (uint32_t)sizeof(*out);
  out->texture = (void *)tex;
  out->w = (int)td.Width;
  out->h = (int)td.Height;
  out->fmt = fmt;
  out->levels = (int)td.MipLevels;
  return 1;
}

// ---- the service ----

extern "C" iv_result iv_gpu_create(const iv_gpu_device *d, iv_gpu **out) {
  if (!d || !out || d->struct_size < offsetof(iv_gpu_device, gpu3d_api) || !d->epoch) return IV_INVALID;
  uint64_t live_bytes = IV_GPU_LIVE_BYTES;
  if (d->struct_size >= sizeof(*d) && d->live_bytes != 0) {
    if (d->live_bytes < (uint64_t)IV_GPU_LIVE_BYTES || d->live_bytes > (uint64_t)IV_GPU_LIVE_BYTES_MAX)
      return IV_INVALID;
    live_bytes = d->live_bytes;
  }
  if (d->backend != IV_GPU_D3D11 || (d->abi_version != IV_WIRE_V1 && d->abi_version != IV_WIRE_V2))
    return IV_UNSUPPORTED;
  uint32_t allowed_caps = d->abi_version == IV_WIRE_V2
                              ? (IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D)
                              : IV_CAP_BACKDROP;
  if (d->capabilities & ~allowed_caps) return IV_UNSUPPORTED;
  if ((d->capabilities & (IV_CAP_LAYER | IV_CAP_MESH)) && !(d->capabilities & IV_CAP_SHADER))
    return IV_UNSUPPORTED;
  if ((d->capabilities & IV_CAP_GPU3D) &&
      (d->capabilities & (IV_CAP_SHADER | IV_CAP_LAYER)) != (IV_CAP_SHADER | IV_CAP_LAYER))
    return IV_UNSUPPORTED;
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
  g->v2 = new (std::nothrow) IvV2State();
  if (!g->v2) {
    ctx->Release();
    dev->Release();
    free(g);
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
    iv_result why = is_device_lost_hr(core_hr) || removed_reason(dev) != S_OK ? IV_DEVICE_LOST : IV_UNSUPPORTED;
    delete g->v2;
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
            ? (const mb_gpu3d_host_api *)d->gpu3d_api : NULL;
    if (raw_api && mb_gpu3d_api_valid(raw_api)) {
      g->g3d_real_api = raw_api;
      g->g3d_wrapped_api = *raw_api;
      g->g3d_wrapped_api.buffer_new = g3d_wrap_buffer_new;
      g->g3d_wrapped_api.buffer_destroy = g3d_wrap_buffer_destroy;
      g->g3d_wrapped_api.sampler_new = g3d_wrap_sampler_new;
      g->g3d_wrapped_api.sampler_destroy = g3d_wrap_sampler_destroy;
      g->g3d_wrapped_api.pipeline_new = g3d_wrap_pipeline_new;
      g->g3d_wrapped_api.pipeline_destroy = g3d_wrap_pipeline_destroy;
      g->g3d_wrapped_api.rt_wrap = g3d_wrap_rt_wrap;
      g->g3d_wrapped_api.texture_wrap = g3d_wrap_texture_wrap;
      g->g3d_wrapped_api.render_pass_host = g3d_wrap_render_pass_host;
      G3dGpuScope scope(g);
      if (mb_gpu3d_exec_init(&g->g3d_exec, &g->g3d_wrapped_api, MB_GPU3D_HOST_D3D11, (void *)dev, (void *)ctx,
                             MB_GPU3D_FMT_BGRA8_UNORM, MB_LAYER_TEX)) {
        g->g3d_ready = 1;
        uint32_t raw_caps = (uint32_t)mb_gpu3d_exec_caps_bits(&g->g3d_exec);
        if ((raw_caps & MB_GPU3D_CAP_MSAA_4X) != 0) {
          UINT q = 0;
          HRESULT hr = dev->CheckMultisampleQualityLevels(DXGI_FORMAT_B8G8R8A8_UNORM, 4, &q);
          if (FAILED(hr) || q == 0) raw_caps &= ~(uint32_t)MB_GPU3D_CAP_MSAA_4X;
        }
        g->gpu3d_caps = raw_caps & (uint32_t)(MB_GPU3D_CAP_SUPPORTED | MB_GPU3D_CAP_MSAA_4X |
                                              MB_GPU3D_CAP_FLOAT_TARGETS | MB_GPU3D_CAP_FLOAT_MSAA |
                                              MB_GPU3D_CAP_BGRA8_TARGETS);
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
  s->seen_redraw_gen = g->redraw_gen;
  return IV_OK;
}

extern "C" iv_result iv_gpu_unbind(iv_gpu *g, uint32_t surface, uint64_t generation) {
  IvSurface *s = find_surface(g, surface);
  if (!s || generation != s->base.generation) return IV_STALE;
  if (busy(s)) return IV_NO_SPACE;
  reset_surface(g, s);
  memset((void *)s, 0, sizeof *s);
  return IV_OK;
}

extern "C" iv_result iv_gpu_destroy(iv_gpu *g) {
  if (!g) return IV_INVALID;
  int lost = device_removed(g);
  for (int i = 0; i < IV_D3D11_SURFACES; ++i)
    for (int j = 0; j < IV_SLOTS; ++j) {
      IvSlot *slot = &g->surfaces[i].slot[j];
      if (!slot->busy) continue;
      if (!lost) return IV_NO_SPACE;
      slot_release(g, slot);
    }
  for (int i = 0; i < IV_D3D11_SURFACES; ++i) reset_surface(g, &g->surfaces[i]);
  if (g->g3d_ready) {
    G3dGpuScope scope(g);
    g->g3d_active_tx = NULL;
    mb_gpu3d_exec_clear(&g->g3d_exec);
    mb_gpu3d_exec_reset(&g->g3d_exec);
    g->g3d_ready = 0;
  }
  if (g->v2) {
    for (auto &kv : g->v2->layers) {
      kv.second->listed = 0;
      res_maybe_free(kv.second);
    }
    for (auto &kv : g->v2->programs) prog_release(kv.second);
    for (auto &kv : g->v2->g3d_staging) delete kv.second;
    delete g->v2;
    g->v2 = NULL;
  }
  release_mesh_pipeline(g);
  if (g->custom_cb) g->custom_cb->Release();
  if (g->layer_vbuf) g->layer_vbuf->Release();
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

// ---- Pending lease tracker for a frame (surface textures + layers + copy sources) ----
// Acquires temporary ownership immediately on first track so a layer replaced or dropped later in
// the same packet can never be freed while still referenced, and surface textures are never charged twice.

struct IvPending {
  iv_gpu *g;
  std::vector<IvRes *> uses;
};

static int pending_track(IvPending *p, IvRes *r) {
  if (!r) return 1;
  for (IvRes *u : p->uses)
    if (u == r) return 1;
  if (!r->leases) {
    if (!r->bytes || r->bytes > room(p->g->live_bytes, p->g->pending)) return 0;
  }
  p->uses.push_back(r);
  if (r->leases++ == 0) p->g->pending += r->bytes;
  return 1;
}

static void pending_adopt_leased(IvPending *p, IvRes *r) {
  if (!r) return;
  for (IvRes *u : p->uses) {
    if (u == r) {
      if (--r->leases == 0) {
        p->g->pending -= r->bytes;
        res_maybe_free(r);
      }
      return;
    }
  }
  p->uses.push_back(r);
}

static void pending_release_all(IvPending *p) {
  if (!p || !p->g) return;
  for (IvRes *r : p->uses) {
    if (--r->leases == 0) {
      p->g->pending -= r->bytes;
      res_maybe_free(r);
    }
  }
  p->uses.clear();
}

static void unbind_context_state(iv_gpu *g) {
  if (!g || !g->ctx) return;
  ID3D11ShaderResourceView *null_srvs[8] = {};
  ID3D11Buffer *null_cbs[4] = {};
  ID3D11SamplerState *null_samps[4] = {};
  ID3D11Buffer *null_vbs[2] = {};
  UINT z_strides[2] = {0, 0};
  UINT z_offsets[2] = {0, 0};
  g->ctx->OMSetRenderTargets(0, NULL, NULL);
  g->ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
  g->ctx->OMSetDepthStencilState(NULL, 0);
  g->ctx->RSSetState(NULL);
  g->ctx->IASetInputLayout(NULL);
  g->ctx->IASetVertexBuffers(0, 2, null_vbs, z_strides, z_offsets);
  g->ctx->IASetIndexBuffer(NULL, DXGI_FORMAT_R32_UINT, 0);
  g->ctx->VSSetShader(NULL, NULL, 0);
  g->ctx->PSSetShader(NULL, NULL, 0);
  g->ctx->VSSetConstantBuffers(0, 4, null_cbs);
  g->ctx->PSSetConstantBuffers(0, 4, null_cbs);
  g->ctx->VSSetShaderResources(0, 8, null_srvs);
  g->ctx->PSSetShaderResources(0, 8, null_srvs);
  g->ctx->VSSetSamplers(0, 4, null_samps);
  g->ctx->PSSetSamplers(0, 4, null_samps);
}

// ---- Surface texture updates & validation ----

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
      w = pages > 1 ? IV_D3D11_ATLAS_SIDE : IV_D3D11_ATLAS_FIRST;
      if (p && p->w > w) w = p->w;
      while (r.x + r.width > w || y + r.height > w) w *= 2;
      h = w;
    } else if (p) {
      w = p->w;
      h = p->h;
      if (r.x + r.width > w || r.y + r.height > h) return IV_INVALID;
    } else {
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
  size_t bytes = 0;
  int fresh = 0;
  for (uint32_t i = 0; i < g->n_plan; ++i) {
    bytes += (size_t)g->plan[i].w * g->plan[i].h * g->plan[i].pages * 4;
    fresh |= g->plan[i].fresh;
  }
  if (fresh && bytes > room(g->live_bytes, g->bytes - s->bytes)) return IV_LIMIT;
  return IV_OK;
}

static iv_result validate_draw(iv_gpu *g, const float *v, uint32_t n, uint32_t backdrop_id) {
  IvPlan *atlas = plan_find(g, IV_ATLAS_MASK, NULL);
  if (atlas) atlas->used = 1;
  for (uint32_t i = 0; i < n; ++i, v += MB_INST) {
    int kind = (int)v[5];
    int tid = (int)v[20];
    if (v[20] != (float)tid) return IV_INVALID;
    if (tid > 0 && (uint32_t)tid != backdrop_id) {
      if (tid > MB_LAYER_TEX) {
        if (!(g->capabilities & IV_CAP_SHADER)) return IV_INVALID;
      } else {
        IvPlan *p = plan_find(g, (uint32_t)tid, NULL);
        if (!p) return IV_INVALID;
        p->used = 1;
      }
    }
    if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {
      float side = atlas ? (float)atlas->w : 0.0f;
      if (!atlas || v[12] < 0 || v[13] < 0 || v[14] <= 0 || v[15] <= 0 || v[12] + v[14] > side ||
          v[13] + v[15] > side * (float)atlas->pages || fmodf(v[13], side) + v[15] > side)
        return IV_INVALID;
    }
    if (kind == 6 && (fabsf(v[21]) > (float)IV_MAX_SIDE || fabsf(v[22]) > 16.0f)) return IV_INVALID;
  }
  return IV_OK;
}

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
    for (uint32_t k = 0; k < keep; ++k)
      g->ctx->CopySubresourceRegion(p->made->t, D3D11CalcSubresource(0, k, 1), 0, 0, 0, p->r->t,
                                    D3D11CalcSubresource(0, k, 1), NULL);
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

static iv_result ensure_buf(iv_gpu *g, ID3D11Buffer **buf, size_t *cap_io, size_t bytes, size_t most, UINT bind) {
  if (*buf && *cap_io >= bytes) return IV_OK;
  size_t cap = *cap_io * 2 > bytes ? *cap_io * 2 : bytes;
  if (cap > most) cap = most;
  if (cap < bytes) return IV_NO_SPACE;
  if (*buf) (*buf)->Release();
  *buf = NULL;
  *cap_io = 0;
  D3D11_BUFFER_DESC bd = {(UINT)cap, D3D11_USAGE_DYNAMIC, bind, D3D11_CPU_ACCESS_WRITE, 0, 0};
  HRESULT hr = (buf == &g->vbuf) ? fault(IV_D3D11_FAULT_VBUF) : S_OK;
  if (SUCCEEDED(hr)) hr = g->dev->CreateBuffer(&bd, NULL, buf);
  if (FAILED(hr) || !*buf) return lost_by(g, hr) ? IV_DEVICE_LOST : IV_NO_SPACE;
  *cap_io = cap;
  return IV_OK;
}

static iv_result ensure_vbuf(iv_gpu *g, size_t bytes) {
  return ensure_buf(g, &g->vbuf, &g->vbuf_cap, bytes, (size_t)(IV_MAX_INSTANCES + 1) * MB_INST * sizeof(float),
                    D3D11_BIND_VERTEX_BUFFER);
}

// ---- Wire v2 op execution ----

static void record_op_failure(std::vector<IvOpFailure> &out, iv_op_fail_reason reason,
                              uint32_t seq_lo, uint32_t layer_id, uint32_t aux) {
  out.push_back({reason, seq_lo, layer_id, aux});
}

static bool is_prepacket_layer(const iv_gpu *g, uint32_t target_tid, const IvRes *dst) {
  if (!dst || !g || !g->v2) return false;
  auto it = g->v2->layers.find(target_tid);
  return it != g->v2->layers.end() && it->second == dst;
}

static void drop_layer_entry(iv_gpu *g, std::map<uint32_t, IvRes *> &layers, uint32_t layer_id,
                             size_t &total_bytes, size_t &layer_bytes, std::vector<uint32_t> &touched_layers) {
  uint32_t tkey = (uint32_t)MB_LAYER_TEX + layer_id;
  auto it = layers.find(tkey);
  if (it != layers.end()) {
    size_t c = it->second->bytes;
    total_bytes -= c;
    layer_bytes -= c;
    layers.erase(it);
  }
  if (g->g3d_ready) mb_gpu3d_exec_invalidate_layer(&g->g3d_exec, (int32_t)layer_id);
  win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)layer_id);
  touched_layers.push_back(layer_id);
}

static iv_result validate_layer_instances(const float *v, uint32_t n, uint32_t target_tid,
                                          uint32_t op_atlas_gen, uint32_t frame_atlas_gen,
                                          uint32_t backdrop_id, const IvSurface *s,
                                          const std::map<uint32_t, IvRes *> &layers) {
  IvRes *atlas = table_find(s, IV_ATLAS_MASK);
  for (uint32_t i = 0; i < n; ++i, v += MB_INST) {
    int kind = (int)v[5];
    int tid = (int)v[20];
    if (v[20] != (float)tid) return IV_INVALID;
    if (tid > 0) {
      if ((uint32_t)tid == target_tid || (backdrop_id && (uint32_t)tid == backdrop_id)) return IV_INVALID;
      if (tid <= MB_LAYER_TEX && !table_find(s, (uint32_t)tid)) return IV_INVALID;
    }
    if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {
      if (op_atlas_gen != frame_atlas_gen) return IV_INVALID;
      float side = atlas ? (float)atlas->w : 0.0f;
      if (!atlas || v[12] < 0 || v[13] < 0 || v[14] <= 0 || v[15] <= 0 || v[12] + v[14] > side ||
          v[13] + v[15] > side * (float)atlas->pages || fmodf(v[13], side) + v[15] > side)
        return IV_INVALID;
    }
    if (kind == 6 && (fabsf(v[21]) > (float)IV_MAX_SIDE || fabsf(v[22]) > 16.0f)) return IV_INVALID;
  }
  (void)layers;
  return IV_OK;
}

struct IvG3dPassLookupCtx {
  iv_gpu *g;
  mb_gpu3d_exec *ex;
  const std::map<uint32_t, IvRes *> *layers;
  IvPending *pending;
  bool missing_input;
  bool pending_ok;
};

static int g3d_pass_scan_dev_cb(void *ctx_ptr, int kind, int32_t res_id) {
  IvG3dPassLookupCtx *ctx = (IvG3dPassLookupCtx *)ctx_ptr;
  if (res_id <= 0) return 0;
  if (kind == MB_GPU3D_SCAN_PIPELINE) return mb_gpu3d_map_get(&ctx->ex->pipelines, res_id) > 0;
  if (kind == MB_GPU3D_SCAN_BUFFER) return mb_gpu3d_map_get(&ctx->ex->buffers, res_id) > 0;
  if (kind == MB_GPU3D_SCAN_SAMPLER) return mb_gpu3d_map_get(&ctx->ex->samplers, res_id) > 0;
  if (kind == MB_GPU3D_SCAN_TEXTURE) {
    if (res_id <= (int32_t)IV_LAYER_TEX_BASE || res_id > 0xffffff) return 0;
    auto it = ctx->layers->find((uint32_t)res_id);
    if (it != ctx->layers->end() && ctx->pending_ok && !pending_track(ctx->pending, it->second))
      ctx->pending_ok = false;
    return 1;
  }
  return 0;
}

static int g3d_remote_lookup_tex(void *ctx_ptr, int32_t tid, mb_gpu3d_host_texture *out) {
  IvG3dPassLookupCtx *ctx = (IvG3dPassLookupCtx *)ctx_ptr;
  if (!ctx || !out || tid <= (int32_t)IV_LAYER_TEX_BASE || tid > 0xffffff) return 0;
  auto it = ctx->layers->find((uint32_t)tid);
  if (it == ctx->layers->end()) {
    ctx->missing_input = true;
    return fill_g3d_host_tex(ctx->g->core.stand_tex, out);
  }
  return fill_g3d_host_tex(it->second->t, out);
}

static iv_result exec_ops(iv_gpu *g, IvSurface *s, const iv_frame *f,
                          std::map<uint32_t, IvRes *> &layers,
                          std::map<uint32_t, IvProgram *> &programs,
                          std::vector<IvRes *> &created_layers,
                          std::vector<IvProgram *> &created_progs,
                          size_t &total_bytes, size_t &layer_bytes, uint64_t &ops_applied,
                          IvPending *pending,
                          std::vector<IvOpFailure> &op_failures,
                          std::vector<uint32_t> &touched_layers,
                          bool &quota_stopped, bool &gap_seen, bool &layer_rendered_any,
                          IvG3dTx *g3d_tx) {
  G3dGpuScope scope(g);
  if (f->ops_first_seq > ops_applied + 1) {
    gap_seen = true;
    return IV_OK;
  }
  size_t off = 0;
  unsigned compiles = 0;
  iv_op op;
  for (uint32_t idx = 0; iv_wire_op_read(f->ops_wire, f->ops_bytes, &off, &op); ++idx) {
    uint64_t seq = f->ops_first_seq + idx;
    uint32_t seq_lo = (uint32_t)seq;
    if (seq <= ops_applied) continue;

    if (op.kind == IV_OP_PROGRAM) {
      uint32_t pid = op.u.program.id;
      if (op.u.program.lang != IV_SHADER_LANG_HLSL ||
          !is_valid_utf8((const uint8_t *)op.u.program.source, op.u.program.length)) {
        programs.erase(pid);
        record_op_failure(op_failures, IV_OP_FAIL_COMPILE, seq_lo, 0, pid);
        ops_applied = seq;
        continue;
      }
      auto it = programs.find(pid);
      if (it != programs.end() && it->second->source.size() == op.u.program.length &&
          memcmp(it->second->source.data(), op.u.program.source, op.u.program.length) == 0) {
        ops_applied = seq;
        continue;
      }
      if (compiles >= IV_MAX_COMPILE_PER_PACKET) {
        quota_stopped = true;
        break;
      }
      if (it == programs.end() && programs.size() >= IV_MAX_PROGRAMS) {
        record_op_failure(op_failures, IV_OP_FAIL_PROGRAM_LIMIT, seq_lo, 0, pid);
        ops_applied = seq;
        continue;
      }
      ++compiles;
      ID3D11PixelShader *ps = compile_custom_hlsl(g, op.u.program.source, op.u.program.length);
      if (g->lost) {
        if (ps) ps->Release();
        return IV_DEVICE_LOST;
      }
      if (ps) {
        std::unique_ptr<IvProgram> prog;
        try {
          prog.reset(new IvProgram());
          prog->ps = ps;
          prog->refs = 1;
          prog->source.assign(op.u.program.source, op.u.program.length);
          created_progs.push_back(prog.get());
        } catch (...) {
          if (prog) {
            if (!created_progs.empty() && created_progs.back() == prog.get()) created_progs.pop_back();
            if (prog->ps) prog->ps->Release();
            prog->ps = NULL;
          } else {
            ps->Release();
          }
          throw;
        }
        programs[pid] = prog.release();
      } else {
        programs.erase(pid);
        record_op_failure(op_failures, IV_OP_FAIL_COMPILE, seq_lo, 0, pid);
      }
      ops_applied = seq;

    } else if (op.kind == IV_OP_PROGRAM_DROP) {
      programs.erase(op.u.program_drop.id);
      ops_applied = seq;

    } else if (op.kind == IV_OP_LAYER_DROP) {
      drop_layer_entry(g, layers, op.u.layer_drop.layer, total_bytes, layer_bytes, touched_layers);
      ops_applied = seq;

    } else if (op.kind == IV_OP_SHADER_RUN) {
      uint32_t layer_id = op.u.shader_run.layer;
      uint32_t target_tid = (uint32_t)MB_LAYER_TEX + layer_id;
      auto pit = programs.find(op.u.shader_run.program);
      if (pit == programs.end()) {
        if (g->g3d_ready) mb_gpu3d_exec_invalidate_layer(&g->g3d_exec, (int32_t)layer_id);
        record_op_failure(op_failures, IV_OP_FAIL_PROGRAM_MISSING, seq_lo, layer_id, op.u.shader_run.program);
        ops_applied = seq;
        continue;
      }
      IvProgram *sh = pit->second;
      auto lit = layers.find(target_tid);
      IvRes *dst = lit != layers.end() ? lit->second : NULL;
      int want_f16 = (op.u.shader_run.flags & IV_SHADER_FLAG_FLOAT16) ? 1 : 0;
      int mips = ((op.u.shader_run.flags & IV_SHADER_FLAG_MIPMAPS) &&
                  (op.u.shader_run.width > 1 || op.u.shader_run.height > 1)) ? 1 : 0;
      size_t old_cost = dst ? dst->bytes : 0;
      bool need_alloc = !dst || dst->w != op.u.shader_run.width || dst->h != op.u.shader_run.height ||
                        dst->is_f16 != want_f16 || dst->mipmaps != mips ||
                        is_prepacket_layer(g, target_tid, dst);
      IvRes *next_dst = NULL;
      if (need_alloc) {
        if (!dst && layers.size() >= IV_MAX_LAYERS) {
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_LIMIT, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        size_t est = layer_tex_bytes(op.u.shader_run.width, op.u.shader_run.height, want_f16, mips);
        size_t live = total_bytes - old_cost;
        if (est > room(g->live_bytes, live)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        if (est > room(g->live_bytes, g->pending)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        next_dst = layer_res_make(g, op.u.shader_run.width, op.u.shader_run.height, want_f16, mips);
        if (g->lost) {
          if (next_dst) res_maybe_free(next_dst);
          return IV_DEVICE_LOST;
        }
        if (!next_dst) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        try { created_layers.push_back(next_dst); } catch (...) { res_maybe_free(next_dst); throw; }
        if (!pending_track(pending, next_dst)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
      } else if (!pending_track(pending, dst)) {
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }

      ID3D11ShaderResourceView *in_srv[4] = {g->core.stand_srv, g->core.stand_srv, g->core.stand_srv, g->core.stand_srv};
      bool inputs_ok = true, missing_input = false;
      for (int i = 0; i < IV_MAX_SHADER_INPUTS; ++i) {
        uint32_t tid = op.u.shader_run.inputs[i];
        if (!tid) continue;
        auto it = layers.find(tid);
        if (it != layers.end()) {
          if (!pending_track(pending, it->second)) { inputs_ok = false; break; }
          in_srv[i] = it->second->srv;
        } else {
          missing_input = true;
        }
      }
      if (!inputs_ok) {
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      if (!g->custom_cb) {
        D3D11_BUFFER_DESC bd = {};
        bd.ByteWidth = (4 + 64) * sizeof(float);
        bd.Usage = D3D11_USAGE_DEFAULT;
        bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        HRESULT hr = g->dev->CreateBuffer(&bd, NULL, &g->custom_cb);
        if (FAILED(hr) || !g->custom_cb) {
          if (lost_by(g, hr)) return IV_DEVICE_LOST;
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
      }
      if (next_dst) {
        total_bytes = total_bytes - old_cost + next_dst->bytes;
        layer_bytes = layer_bytes - old_cost + next_dst->bytes;
        layers[target_tid] = dst = next_dst;
        if (g->g3d_ready) mb_gpu3d_exec_invalidate_layer(&g->g3d_exec, (int32_t)layer_id);
      }
      float udata[4 + 64] = {};
      udata[0] = (float)op.u.shader_run.width;
      udata[1] = (float)op.u.shader_run.height;
      for (uint32_t i = 0; i < op.u.shader_run.uniform_count && i < 64; ++i) udata[4 + i] = op.u.shader_run.uniforms[i];
      g->ctx->UpdateSubresource(g->custom_cb, 0, NULL, udata, 0, 0);
      ID3D11ShaderResourceView *nulls[4] = {};
      D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)op.u.shader_run.width, (float)op.u.shader_run.height, 0.0f, 1.0f};
      g->ctx->PSSetShaderResources(0, 4, nulls);
      g->ctx->OMSetRenderTargets(1, &dst->rtv, NULL);
      g->ctx->RSSetViewports(1, &vp);
      g->ctx->RSSetState(g->core.raster);
      g->ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
      g->ctx->IASetInputLayout(NULL);
      g->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      g->ctx->VSSetShader(g->core.pvs, NULL, 0);
      g->ctx->PSSetShader(sh->ps, NULL, 0);
      g->ctx->PSSetConstantBuffers(0, 1, &g->custom_cb);
      g->ctx->PSSetSamplers(0, 1, &g->core.sampler);
      g->ctx->PSSetShaderResources(0, 4, in_srv);
      g->ctx->Draw(3, 0);
      unbind_context_state(g);
      if (mips) g->ctx->GenerateMips(dst->srv);
      if (device_removed(g)) return IV_DEVICE_LOST;
      if (missing_input) record_op_failure(op_failures, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, layer_id, 0);
      win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)layer_id);
      touched_layers.push_back(layer_id);
      ops_applied = seq;

    } else if (op.kind == IV_OP_LAYER_RENDER) {
      uint32_t layer_id = op.u.layer_render.layer;
      uint32_t icount = op.u.layer_render.instance_count;
      uint32_t target_tid = (uint32_t)MB_LAYER_TEX + layer_id;
      size_t inst_bytes = (size_t)(icount ? icount : 1) * MB_INST * sizeof(float);
      std::vector<float> linst((size_t)(icount ? icount : 1) * MB_INST, 0.0f);
      if (icount) memcpy(linst.data(), op.u.layer_render.instances_wire, (size_t)icount * MB_INST * sizeof(float));
      if (icount && validate_layer_instances(linst.data(), icount, target_tid,
                                             op.u.layer_render.atlas_generation, f->atlas_generation,
                                             f->backdrop, s, layers) != IV_OK) {
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_CONTENT, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      auto lit = layers.find(target_tid);
      IvRes *dst = lit != layers.end() ? lit->second : NULL;
      size_t old_cost = dst ? dst->bytes : 0;
      bool need_alloc = !dst || dst->w != op.u.layer_render.width || dst->h != op.u.layer_render.height ||
                        dst->is_f16 != 0 || dst->mipmaps != 0 ||
                        is_prepacket_layer(g, target_tid, dst);
      IvRes *next_dst = NULL;
      if (need_alloc) {
        if (!dst && layers.size() >= IV_MAX_LAYERS) {
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_LIMIT, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        size_t est = layer_tex_bytes(op.u.layer_render.width, op.u.layer_render.height, 0, 0);
        size_t live = total_bytes - old_cost;
        if (est > room(g->live_bytes, live)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        if (est > room(g->live_bytes, g->pending)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        next_dst = layer_res_make(g, op.u.layer_render.width, op.u.layer_render.height, 0, 0);
        if (g->lost) {
          if (next_dst) res_maybe_free(next_dst);
          return IV_DEVICE_LOST;
        }
        if (!next_dst) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        try { created_layers.push_back(next_dst); } catch (...) { res_maybe_free(next_dst); throw; }
        if (!pending_track(pending, next_dst)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
      } else if (!pending_track(pending, dst)) {
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      bool tracked_ok = true, missing_input = false;
      IvRes *atlas = table_find(s, IV_ATLAS_MASK);
      if (atlas && !pending_track(pending, atlas)) tracked_ok = false;
      for (uint32_t i = 0; i < icount && tracked_ok; ++i) {
        int tid = (int)linst[(size_t)i * MB_INST + 20];
        if (tid <= 0) continue;
        if (tid > MB_LAYER_TEX) {
          auto it = layers.find((uint32_t)tid);
          if (it != layers.end()) {
            if (!pending_track(pending, it->second)) tracked_ok = false;
          } else {
            missing_input = true;
          }
        } else {
          IvRes *tr = table_find(s, (uint32_t)tid);
          if (tr && !pending_track(pending, tr)) tracked_ok = false;
        }
      }
      if (!tracked_ok) {
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      iv_result brc = ensure_buf(g, &g->layer_vbuf, &g->layer_vbuf_cap, inst_bytes,
                                 (size_t)IV_MAX_LAYER_RENDER_INSTANCES * MB_INST * sizeof(float),
                                 D3D11_BIND_VERTEX_BUFFER);
      if (brc == IV_DEVICE_LOST) return IV_DEVICE_LOST;
      if (brc != IV_OK) {
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      D3D11_MAPPED_SUBRESOURCE ms = {};
      HRESULT hr = g->ctx->Map(g->layer_vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms);
      if (FAILED(hr)) {
        if (lost_by(g, hr)) return IV_DEVICE_LOST;
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      if (icount) win_pack_insts((float *)ms.pData, linst.data(), icount);
      else memset(ms.pData, 0, inst_bytes);
      g->ctx->Unmap(g->layer_vbuf, 0);
      if (next_dst) {
        total_bytes = total_bytes - old_cost + next_dst->bytes;
        layer_bytes = layer_bytes - old_cost + next_dst->bytes;
        layers[target_tid] = dst = next_dst;
        if (g->g3d_ready) mb_gpu3d_exec_invalidate_layer(&g->g3d_exec, (int32_t)layer_id);
      }
      WinD3DPassEnv saved_env = g->env;
      int saved_ad_mode = g->passes.ad_mode;
      int saved_donor_ready = g->passes.donor_plan_ready;
      IvSurface *saved_cur = g->cur;
      const std::map<uint32_t, IvRes *> *saved_layers = g->cur_layers;
      ID3D11ShaderResourceView *saved_bg_srv = g->backdrop_srv;
      uint32_t saved_bg_id = g->backdrop_id;
      int32_t saved_atlas_gen = g->atlas_gen;
      g->cur = s;
      g->cur_layers = &layers;
      g->backdrop_srv = NULL;
      g->backdrop_id = 0;
      g->atlas_gen = (int32_t)f->atlas_generation;
      g->env.vw = (double)op.u.layer_render.width / (double)op.u.layer_render.scale;
      g->env.vh = (double)op.u.layer_render.height / (double)op.u.layer_render.scale;
      g->env.vscale = (double)op.u.layer_render.scale;
      g->env.fb_w = (int)op.u.layer_render.width;
      g->env.fb_h = (int)op.u.layer_render.height;
      g->env.clear_win = 1;
      g->env.surface = NULL;
      g->env.atlas_srv = atlas ? atlas->srv : NULL;
      g->env.atlas_side = atlas ? (int)atlas->w : 0;
      g->env.vbuf = g->layer_vbuf;
      g->passes.ad_mode = -1;
      g->passes.donor_plan_ready = 0;
      g->pass_error = IV_OK;
      static const float zero_bg[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      win_d3d_passes_encode_rects(&g->passes, dst->rtv, (int)op.u.layer_render.width, (int)op.u.layer_render.height,
                                  (int32_t)icount, zero_bg, linst.data(), NULL, -1, 1);
      unbind_context_state(g);
      int miss = g->passes.encode_missing;
      iv_result perr = g->pass_error;
      g->env = saved_env;
      g->passes.ad_mode = saved_ad_mode;
      g->passes.donor_plan_ready = saved_donor_ready;
      g->cur = saved_cur;
      g->cur_layers = saved_layers;
      g->backdrop_srv = saved_bg_srv;
      g->backdrop_id = saved_bg_id;
      g->atlas_gen = saved_atlas_gen;
      if (perr == IV_DEVICE_LOST || device_removed(g)) return IV_DEVICE_LOST;
      if (perr != IV_OK || miss) {
        if (perr == IV_LIMIT) win_d3d_passes_glass_free_shared(&g->passes);
        iv_op_fail_reason reason = (perr == IV_LIMIT) ? IV_OP_FAIL_LAYER_PENDING
                                   : miss ? IV_OP_FAIL_LAYER_CONTENT : IV_OP_FAIL_LAYER_INTERNAL;
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, reason, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      if (missing_input) record_op_failure(op_failures, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, layer_id, 0);
      win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)layer_id);
      touched_layers.push_back(layer_id);
      layer_rendered_any = true;
      ops_applied = seq;

    } else if (op.kind == IV_OP_MESH_DRAW) {
      uint32_t layer_id = op.u.mesh_draw.layer;
      uint32_t w = op.u.mesh_draw.width, h = op.u.mesh_draw.height;
      uint32_t vc = op.u.mesh_draw.vertex_count;
      uint32_t ic = op.u.mesh_draw.index_count;
      uint32_t cc = op.u.mesh_draw.command_count;
      bool clear_flag = (op.u.mesh_draw.flags & IV_MESH_FLAG_CLEAR) != 0;
      uint32_t target_tid = (uint32_t)MB_LAYER_TEX + layer_id;
      if (!ensure_mesh_pipeline(g)) {
        if (g->lost) return IV_DEVICE_LOST;
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      size_t vbytes = (size_t)vc * IV_MESH_VERT_FLOATS * sizeof(float);
      size_t ibytes = (size_t)ic * sizeof(uint32_t);
      float cmds_local[IV_MAX_MESH_CMDS * IV_MESH_CMD_FLOATS];
      memcpy(cmds_local, op.u.mesh_draw.cmds_wire, (size_t)cc * IV_MESH_CMD_FLOATS * sizeof(float));
      auto lit = layers.find(target_tid);
      IvRes *dst = lit != layers.end() ? lit->second : NULL;
      size_t old_cost = dst ? dst->bytes : 0;
      IvRes *next_dst = NULL;
      IvRes *copy_from = NULL;
      bool dim_fmt_changed = !dst || dst->w != w || dst->h != h || dst->is_f16 != 0 || dst->mipmaps != 0;
      bool prepacket = !dim_fmt_changed && is_prepacket_layer(g, target_tid, dst);
      bool fresh = dim_fmt_changed;
      if (dim_fmt_changed || prepacket) {
        if (!dst && layers.size() >= IV_MAX_LAYERS) {
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_LIMIT, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        size_t est = layer_tex_bytes(w, h, 0, 0);
        size_t live = total_bytes - old_cost;
        if (est > room(g->live_bytes, live)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        if (prepacket && !clear_flag) {
          if (!pending_track(pending, dst)) {
            drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
            record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
            ops_applied = seq;
            continue;
          }
          copy_from = dst;
        }
        if (est > room(g->live_bytes, g->pending)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        next_dst = layer_res_make(g, w, h, 0, 0);
        if (g->lost) {
          if (next_dst) res_maybe_free(next_dst);
          return IV_DEVICE_LOST;
        }
        if (!next_dst) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        try { created_layers.push_back(next_dst); } catch (...) { res_maybe_free(next_dst); throw; }
        if (!pending_track(pending, next_dst)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
      } else if (!pending_track(pending, dst)) {
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      bool tracked_ok = true, missing_input = false;
      ID3D11ShaderResourceView *tex0s[IV_MAX_MESH_CMDS];
      ID3D11ShaderResourceView *tex1s[IV_MAX_MESH_CMDS];
      for (uint32_t i = 0; i < cc; ++i) {
        const float *c = cmds_local + (size_t)i * IV_MESH_CMD_FLOATS;
        uint32_t t0 = (uint32_t)c[3], t1 = (uint32_t)c[4];
        IvRes *r0 = t0 ? (layers.count(t0) ? layers[t0] : NULL) : NULL;
        if (t0 && !r0) missing_input = true;
        if (r0 && tracked_ok && !pending_track(pending, r0)) tracked_ok = false;
        tex0s[i] = r0 ? r0->srv : g->core.stand_srv;
        IvRes *r1 = t1 ? (layers.count(t1) ? layers[t1] : NULL) : NULL;
        if (t1 && !r1) missing_input = true;
        if (r1 && tracked_ok && !pending_track(pending, r1)) tracked_ok = false;
        tex1s[i] = r1 ? r1->srv : g->core.stand_srv;
      }
      if (!tracked_ok) {
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      iv_result vb_rc = ensure_buf(g, &g->mesh_vb, &g->mesh_vb_cap, vbytes, IV_MAX_MESH_DRAW_BYTES,
                                   D3D11_BIND_VERTEX_BUFFER);
      iv_result ib_rc = vb_rc == IV_OK ? ensure_buf(g, &g->mesh_ib, &g->mesh_ib_cap, ibytes, IV_MAX_MESH_DRAW_BYTES,
                                                    D3D11_BIND_INDEX_BUFFER) : vb_rc;
      if (ib_rc == IV_DEVICE_LOST) return IV_DEVICE_LOST;
      if (ib_rc != IV_OK) {
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      D3D11_MAPPED_SUBRESOURCE msv = {}, msi = {};
      HRESULT hrv = g->ctx->Map(g->mesh_vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &msv);
      if (FAILED(hrv)) {
        if (lost_by(g, hrv)) return IV_DEVICE_LOST;
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      memcpy(msv.pData, op.u.mesh_draw.verts_wire, vbytes);
      g->ctx->Unmap(g->mesh_vb, 0);
      HRESULT hri = g->ctx->Map(g->mesh_ib, 0, D3D11_MAP_WRITE_DISCARD, 0, &msi);
      if (FAILED(hri)) {
        if (lost_by(g, hri)) return IV_DEVICE_LOST;
        drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        ops_applied = seq;
        continue;
      }
      memcpy(msi.pData, op.u.mesh_draw.indices_wire, ibytes);
      g->ctx->Unmap(g->mesh_ib, 0);
      if (next_dst) {
        if (copy_from) g->ctx->CopyResource(next_dst->t, copy_from->t);
        total_bytes = total_bytes - old_cost + next_dst->bytes;
        layer_bytes = layer_bytes - old_cost + next_dst->bytes;
        layers[target_tid] = dst = next_dst;
        if (g->g3d_ready) mb_gpu3d_exec_invalidate_layer(&g->g3d_exec, (int32_t)layer_id);
      }
      ID3D11ShaderResourceView *nulls[4] = {};
      g->ctx->PSSetShaderResources(0, 4, nulls);
      D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
      g->ctx->OMSetRenderTargets(1, &dst->rtv, NULL);
      g->ctx->RSSetViewports(1, &vp);
      g->ctx->RSSetState(g->mesh_rs);
      if (clear_flag || fresh) {
        static const float z[4] = {0.0f, 0.0f, 0.0f, 0.0f};
        g->ctx->ClearRenderTargetView(dst->rtv, z);
      }
      UINT stride = 16, offset = 0;
      g->ctx->IASetInputLayout(g->mesh_il);
      g->ctx->IASetVertexBuffers(0, 1, &g->mesh_vb, &stride, &offset);
      g->ctx->IASetIndexBuffer(g->mesh_ib, DXGI_FORMAT_R32_UINT, 0);
      g->ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      g->ctx->VSSetShader(g->mesh_vs, NULL, 0);
      g->ctx->PSSetShader(g->mesh_ps, NULL, 0);
      g->ctx->VSSetConstantBuffers(0, 1, &g->mesh_cb);
      g->ctx->PSSetConstantBuffers(0, 1, &g->mesh_cb);
      g->ctx->PSSetSamplers(0, 1, &g->core.sampler);
      int cur_blend = -1;
      for (uint32_t i = 0; i < cc; ++i) {
        const float *c = cmds_local + (size_t)i * IV_MESH_CMD_FLOATS;
        int32_t io = (int32_t)c[0], icnt = (int32_t)c[1], bv = (int32_t)c[2];
        int32_t t0 = (int32_t)c[3], bm = (int32_t)c[5];
        if (bm < 0 || bm > 6) bm = 0;
        float u[20];
        u[0] = c[8];  u[1] = c[9];  u[2] = c[10]; u[3] = c[11];
        u[4] = c[12]; u[5] = c[13]; u[6] = c[14]; u[7] = c[15];
        u[8] = c[16]; u[9] = c[17]; u[10] = c[18]; u[11] = c[19];
        u[12] = c[20]; u[13] = c[21]; u[14] = c[22]; u[15] = c[7];
        u[16] = c[6]; u[17] = t0 > 0 ? 1.0f : 0.0f; u[18] = 0.0f; u[19] = 0.0f;
        g->ctx->UpdateSubresource(g->mesh_cb, 0, NULL, u, 0, 0);
        ID3D11ShaderResourceView *srvs[2] = {tex0s[i], tex1s[i]};
        g->ctx->PSSetShaderResources(0, 2, srvs);
        if (bm != cur_blend) {
          g->ctx->OMSetBlendState(g->mesh_blend[bm], NULL, 0xffffffff);
          cur_blend = bm;
        }
        g->ctx->DrawIndexed((UINT)icnt, (UINT)io, (INT)bv);
      }
      unbind_context_state(g);
      if (device_removed(g)) return IV_DEVICE_LOST;
      if (missing_input) record_op_failure(op_failures, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, layer_id, 0);
      win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)layer_id);
      touched_layers.push_back(layer_id);
      ops_applied = seq;

    } else if (op.kind >= IV_OP_G3D_BUFFER && op.kind <= IV_OP_G3D_RESET) {
      if (!g->g3d_ready) {
        if (op.kind == IV_OP_G3D_BUFFER)
          record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_BUFFER, op.u.g3d_buffer.id);
        else if (op.kind == IV_OP_G3D_SAMPLER)
          record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_SAMPLER, op.u.g3d_sampler.id);
        else if (op.kind == IV_OP_G3D_PIPELINE)
          record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_PIPELINE, op.u.g3d_pipeline.id);
        else if (op.kind == IV_OP_G3D_PASS) {
          drop_layer_entry(g, layers, op.u.g3d_pass.layer, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_CONTENT, seq_lo, op.u.g3d_pass.layer, 0);
        }
        ops_applied = seq;
        continue;
      }
      if (!g3d_tx_ensure(g, g3d_tx)) {
        quota_stopped = true;
        break;
      }
      if (op.kind == IV_OP_G3D_BUFFER) {
        uint32_t bid = op.u.g3d_buffer.id;
        uint32_t usage = op.u.g3d_buffer.usage;
        uint32_t total_len = op.u.g3d_buffer.total_length;
        uint32_t off_b = op.u.g3d_buffer.offset;
        uint32_t clen = op.u.g3d_buffer.length;
        bool is_last = (off_b + clen == total_len);
        // Any buffer upload (final replacement or failure path on non-final chunks) can defer-destroy an
        // existing buffer of the same id; check projected pending-destroy headroom before mutating state.
        if (!g3d_can_destroy_buf(g, bid)) {
          quota_stopped = true;
          break;
        }
        if (off_b == 0) {
          if (g->v2->g3d_staging.count(bid)) g3d_staging_drop_id(g, g3d_tx, bid);
          if (clen > room(IV_GPU3D_STAGING_BYTES, g->g3d_staging_bytes)) {
            auto bit = g->v2->g3d_buf_sizes.find(bid);
            if (bit != g->v2->g3d_buf_sizes.end()) {
              g->g3d_live_buf_bytes -= bit->second;
              g->v2->g3d_buf_sizes.erase(bit);
              mb_gpu3d_exec_buffer_destroy(&g->g3d_exec, (int32_t)bid);
            }
            record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_INTERNAL, seq_lo, IV_G3D_OBJ_BUFFER, bid);
            ops_applied = seq;
            continue;
          }
          g3d_staging_record_undo(g, g3d_tx, bid);
          std::unique_ptr<IvG3dStagingEntry> st(new IvG3dStagingEntry());
          st->data.assign(op.u.g3d_buffer.data_wire, op.u.g3d_buffer.data_wire + clen);
          st->usage = usage;
          st->total_length = total_len;
          IvG3dStagingEntry *raw = st.get();
          g->v2->g3d_staging[bid] = raw;
          st.release();
          g->g3d_staging_bytes += clen;
        } else {
          auto sit = g->v2->g3d_staging.find(bid);
          IvG3dStagingEntry *st = sit != g->v2->g3d_staging.end() ? sit->second : NULL;
          if (!st || st->usage != usage || st->total_length != total_len || st->data.size() != off_b) {
            g3d_staging_drop_id(g, g3d_tx, bid);
            auto bit = g->v2->g3d_buf_sizes.find(bid);
            if (bit != g->v2->g3d_buf_sizes.end()) {
              g->g3d_live_buf_bytes -= bit->second;
              g->v2->g3d_buf_sizes.erase(bit);
              mb_gpu3d_exec_buffer_destroy(&g->g3d_exec, (int32_t)bid);
            }
            record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_BUFFER, bid);
            ops_applied = seq;
            continue;
          }
          if (clen > room(IV_GPU3D_STAGING_BYTES, g->g3d_staging_bytes)) {
            g3d_staging_drop_id(g, g3d_tx, bid);
            auto bit = g->v2->g3d_buf_sizes.find(bid);
            if (bit != g->v2->g3d_buf_sizes.end()) {
              g->g3d_live_buf_bytes -= bit->second;
              g->v2->g3d_buf_sizes.erase(bit);
              mb_gpu3d_exec_buffer_destroy(&g->g3d_exec, (int32_t)bid);
            }
            record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_INTERNAL, seq_lo, IV_G3D_OBJ_BUFFER, bid);
            ops_applied = seq;
            continue;
          }
          g3d_staging_record_undo(g, g3d_tx, bid);
          st->data.insert(st->data.end(), op.u.g3d_buffer.data_wire, op.u.g3d_buffer.data_wire + clen);
          g->g3d_staging_bytes += clen;
        }
        if (is_last) {
          IvG3dStagingEntry *st = g->v2->g3d_staging[bid];
          auto bit = g->v2->g3d_buf_sizes.find(bid);
          bool exists = (bit != g->v2->g3d_buf_sizes.end());
          size_t old_sz = exists ? bit->second : 0;
          bool over_count = (!exists && g->g3d_exec.buffers.count >= IV_MAX_G3D_BUFFERS);
          size_t used_other = g->g3d_live_buf_bytes - old_sz;
          bool over_bytes = (used_other > (size_t)IV_GPU3D_LIVE_BYTES ||
                             (size_t)total_len > (size_t)IV_GPU3D_LIVE_BYTES - used_other);
          int ok = 0;
          g->g3d_last_rc = 0;
          if (!over_count && !over_bytes) {
            ok = mb_gpu3d_exec_buffer_create(&g->g3d_exec, (int32_t)bid, (int)usage,
                                             st->data.data(), (int64_t)total_len);
          }
          g3d_staging_drop_id(g, g3d_tx, bid);
          if (!ok && device_removed(g)) return IV_DEVICE_LOST;
          if (!ok) {
            if (exists) {
              g->g3d_live_buf_bytes -= old_sz;
              g->v2->g3d_buf_sizes.erase(bid);
              mb_gpu3d_exec_buffer_destroy(&g->g3d_exec, (int32_t)bid);
            }
            iv_op_fail_reason r = (!over_count && !over_bytes && g3d_rc_is_content(g->g3d_last_rc))
                                      ? IV_OP_FAIL_G3D_OBJECT_CONTENT : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
            record_op_failure(op_failures, r, seq_lo, IV_G3D_OBJ_BUFFER, bid);
          } else {
            g->g3d_live_buf_bytes = g->g3d_live_buf_bytes - old_sz + (size_t)total_len;
            g->v2->g3d_buf_sizes[bid] = (size_t)total_len;
          }
        }
        ops_applied = seq;

      } else if (op.kind == IV_OP_G3D_BUFFER_DROP) {
        uint32_t bid = op.u.g3d_buffer_drop.id;
        if (!g3d_can_destroy_buf(g, bid)) {
          quota_stopped = true;
          break;
        }
        g3d_staging_drop_id(g, g3d_tx, bid);
        auto bit = g->v2->g3d_buf_sizes.find(bid);
        if (bit != g->v2->g3d_buf_sizes.end()) {
          g->g3d_live_buf_bytes -= bit->second;
          g->v2->g3d_buf_sizes.erase(bit);
        }
        mb_gpu3d_exec_buffer_destroy(&g->g3d_exec, (int32_t)bid);
        ops_applied = seq;

      } else if (op.kind == IV_OP_G3D_SAMPLER) {
        uint32_t sid = op.u.g3d_sampler.id;
        bool exists = mb_gpu3d_map_get(&g->g3d_exec.samplers, (int32_t)sid) > 0;
        bool over_count = (!exists && g->g3d_exec.samplers.count >= IV_MAX_G3D_SAMPLERS);
        int ok = 0;
        g->g3d_last_rc = 0;
        if (!over_count) {
          ok = mb_gpu3d_exec_sampler_create(&g->g3d_exec, (int32_t)sid,
                                            (int)op.u.g3d_sampler.wrap_s, (int)op.u.g3d_sampler.wrap_t,
                                            (int)op.u.g3d_sampler.mag_f, (int)op.u.g3d_sampler.min_f,
                                            (int)op.u.g3d_sampler.cmp_f);
        }
        if (!ok && device_removed(g)) return IV_DEVICE_LOST;
        if (!ok) {
          if (exists) mb_gpu3d_exec_sampler_destroy(&g->g3d_exec, (int32_t)sid);
          iv_op_fail_reason r = (!over_count && g3d_rc_is_content(g->g3d_last_rc))
                                    ? IV_OP_FAIL_G3D_OBJECT_CONTENT : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
          record_op_failure(op_failures, r, seq_lo, IV_G3D_OBJ_SAMPLER, sid);
        }
        ops_applied = seq;

      } else if (op.kind == IV_OP_G3D_SAMPLER_DROP) {
        mb_gpu3d_exec_sampler_destroy(&g->g3d_exec, (int32_t)op.u.g3d_sampler_drop.id);
        ops_applied = seq;

      } else if (op.kind == IV_OP_G3D_PIPELINE) {
        uint32_t pid = op.u.g3d_pipeline.id;
        uint32_t plen = op.u.g3d_pipeline.length;
        const uint8_t *pdata = op.u.g3d_pipeline.data_wire;
        int64_t cur_h = mb_gpu3d_map_get(&g->g3d_exec.pipelines, (int32_t)pid);
        auto cit = g->v2->g3d_pipe_descs.find(pid);
        if (cur_h > 0 && cit != g->v2->g3d_pipe_descs.end() && cit->second.handle == cur_h &&
            cit->second.desc.size() == plen && memcmp(cit->second.desc.data(), pdata, plen) == 0) {
          ops_applied = seq;
          continue;
        }
        if (compiles + (unsigned)IV_G3D_PIPELINE_COMPILE_UNITS > IV_MAX_COMPILE_PER_PACKET) {
          quota_stopped = true;
          break;
        }
        bool exists = cur_h > 0;
        bool over_count = (!exists && g->g3d_exec.pipelines.count >= IV_MAX_G3D_PIPELINES);
        if (!over_count) compiles += (unsigned)IV_G3D_PIPELINE_COMPILE_UNITS;
        int ok = 0;
        g->g3d_last_rc = 0;
        if (!over_count) {
          ok = mb_gpu3d_exec_pipeline_create(&g->g3d_exec, (int32_t)pid, pdata, (int64_t)plen);
        }
        if (!ok && device_removed(g)) return IV_DEVICE_LOST;
        if (!ok) {
          if (exists) mb_gpu3d_exec_pipeline_destroy(&g->g3d_exec, (int32_t)pid);
          g->v2->g3d_pipe_descs.erase(pid);
          iv_op_fail_reason r = (!over_count && g3d_rc_is_content(g->g3d_last_rc))
                                    ? IV_OP_FAIL_G3D_OBJECT_CONTENT : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
          record_op_failure(op_failures, r, seq_lo, IV_G3D_OBJ_PIPELINE, pid);
        } else {
          int64_t new_h = mb_gpu3d_map_get(&g->g3d_exec.pipelines, (int32_t)pid);
          IvG3dPipeDesc pd;
          pd.handle = new_h;
          pd.desc.assign(pdata, pdata + plen);
          g->v2->g3d_pipe_descs[pid] = std::move(pd);
        }
        ops_applied = seq;

      } else if (op.kind == IV_OP_G3D_PIPELINE_DROP) {
        uint32_t pid = op.u.g3d_pipeline_drop.id;
        mb_gpu3d_exec_pipeline_destroy(&g->g3d_exec, (int32_t)pid);
        g->v2->g3d_pipe_descs.erase(pid);
        ops_applied = seq;

      } else if (op.kind == IV_OP_G3D_PASS) {
        uint32_t layer_id = op.u.g3d_pass.layer;
        uint32_t w = op.u.g3d_pass.width, h = op.u.g3d_pass.height;
        uint32_t flags = op.u.g3d_pass.flags;
        uint32_t plen = op.u.g3d_pass.length;
        const uint8_t *pdata = op.u.g3d_pass.data_wire;
        uint32_t target_tid = (uint32_t)MB_LAYER_TEX + layer_id;
        auto lit = layers.find(target_tid);
        IvRes *dst = lit != layers.end() ? lit->second : NULL;
        if (!dst && layers.size() >= IV_MAX_LAYERS) {
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_LIMIT, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        if (!iv_gpu3d_target_flags_allowed(flags, g->gpu3d_caps)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_CONTENT, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        int want_f16 = (flags & MB_GPU3D_TARGET_FLOAT16) ? 1 : 0;
        int has_depth = (flags & MB_GPU3D_TARGET_DEPTH) ? 1 : 0;
        int samples = (flags & MB_GPU3D_TARGET_MSAA_4X) ? 4 : 1;
        int mips = ((flags & MB_GPU3D_TARGET_MIPMAPS) && (w > 1 || h > 1)) ? 1 : 0;
        int exec_fmt = want_f16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM;
        int depth_fmt = has_depth ? MB_GPU3D_FMT_DEPTH24_STENCIL8 : MB_GPU3D_FMT_NONE;
        IvG3dPassLookupCtx lctx = {g, &g->g3d_exec, &layers, pending, false, true};
        int has_cc = 0;
        if (!mb_gpu3d_pass_scan(pdata, (int64_t)plen, (int)w, (int)h, depth_fmt, samples,
                                (int32_t)target_tid, &has_cc, g3d_pass_scan_dev_cb, &lctx)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_CONTENT, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        (void)has_cc;
        if (!lctx.pending_ok) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        uint64_t old_rt_mem = 0;
        for (size_t ri = 0; ri < g->g3d_exec.rt_len; ++ri) {
          if (g->g3d_exec.rts[ri].layer_id == (int32_t)layer_id) old_rt_mem += g->g3d_exec.rts[ri].mem_bytes;
        }
        uint64_t cur_rt_mem = mb_gpu3d_exec_rt_mem_bytes(&g->g3d_exec);
        uint64_t other_rt_mem = cur_rt_mem >= old_rt_mem ? (cur_rt_mem - old_rt_mem) : 0;
        uint64_t new_rt_mem = mb_gpu3d_calc_rt_mem((int)w, (int)h, exec_fmt, depth_fmt, samples,
                                                   g->g3d_exec.caps.depth_resolve_4x);
        if (other_rt_mem > (uint64_t)IV_GPU3D_RT_LIVE_BYTES ||
            new_rt_mem > (uint64_t)IV_GPU3D_RT_LIVE_BYTES - other_rt_mem) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        bool dim_fmt_changed = !dst || dst->w != w || dst->h != h || dst->is_f16 != want_f16 || dst->mipmaps != mips;
        bool prepacket = !dim_fmt_changed && is_prepacket_layer(g, target_tid, dst);
        bool fresh = dim_fmt_changed;
        IvRes *next_dst = NULL;
        IvRes *copy_from = NULL;
        size_t old_cost = dst ? dst->bytes : 0;
        if (dim_fmt_changed || prepacket) {
          size_t est = layer_tex_bytes(w, h, want_f16, mips);
          if (est > room(g->live_bytes, total_bytes - old_cost)) {
            drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
            record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
            ops_applied = seq;
            continue;
          }
          if (prepacket && !has_cc) {
            if (!pending_track(pending, dst)) {
              drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
              record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
              ops_applied = seq;
              continue;
            }
            copy_from = dst;
          }
          if (est > room(g->live_bytes, g->pending)) {
            drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
            record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
            ops_applied = seq;
            continue;
          }
          next_dst = layer_res_make(g, w, h, want_f16, mips);
          if (g->lost) {
            if (next_dst) res_maybe_free(next_dst);
            return IV_DEVICE_LOST;
          }
          if (!next_dst) {
            drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
            record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
            ops_applied = seq;
            continue;
          }
          try { created_layers.push_back(next_dst); } catch (...) { res_maybe_free(next_dst); throw; }
        }
        IvRes *run_dst = next_dst ? next_dst : dst;
        if (!pending_track(pending, run_dst)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        if (next_dst) {
          if (copy_from) g->ctx->CopyResource(next_dst->t, copy_from->t);
          total_bytes = total_bytes - old_cost + next_dst->bytes;
          layer_bytes = layer_bytes - old_cost + next_dst->bytes;
          layers[target_tid] = dst = next_dst;
          mb_gpu3d_exec_invalidate_layer(&g->g3d_exec, (int32_t)layer_id);
        }
        mb_gpu3d_host_texture target_htex;
        if (!fill_g3d_host_tex(dst->t, &target_htex)) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        ID3D11ShaderResourceView *none8[8] = {};
        g->ctx->OMSetRenderTargets(0, NULL, NULL);
        g->ctx->PSSetShaderResources(0, 8, none8);
        g->ctx->VSSetShaderResources(0, 8, none8);
        g->g3d_last_rc = 0;
        int ok = mb_gpu3d_exec_pass(&g->g3d_exec, (int32_t)layer_id, &target_htex, fresh ? 1 : 0, depth_fmt, samples,
                                    pdata, (int64_t)plen, g3d_remote_lookup_tex, &lctx, (void *)g->ctx);
        unbind_context_state(g);
        if (!ok && device_removed(g)) return IV_DEVICE_LOST;
        if (ok && mips) {
          g->ctx->GenerateMips(dst->srv);
          if (device_removed(g)) return IV_DEVICE_LOST;
        }
        if (!ok) {
          drop_layer_entry(g, layers, layer_id, total_bytes, layer_bytes, touched_layers);
          iv_op_fail_reason r = g3d_rc_is_content(g->g3d_last_rc)
                                    ? IV_OP_FAIL_LAYER_CONTENT : IV_OP_FAIL_LAYER_INTERNAL;
          record_op_failure(op_failures, r, seq_lo, layer_id, 0);
          ops_applied = seq;
          continue;
        }
        if (lctx.missing_input) record_op_failure(op_failures, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, layer_id, 0);
        win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)layer_id);
        g3d_tx->touched_g3d_layers.push_back(layer_id);
        touched_layers.push_back(layer_id);
        ops_applied = seq;

      } else if (op.kind == IV_OP_G3D_RESET) {
        if (g->g3d_live_buf_bytes > 0 &&
            g->g3d_live_buf_bytes > room(IV_GPU3D_LIVE_BYTES, g->g3d_pending_destroy_bytes)) {
          quota_stopped = true;
          break;
        }
        g3d_staging_clear_all(g, g3d_tx);
        mb_gpu3d_exec_clear(&g->g3d_exec);
        g->g3d_live_buf_bytes = 0;
        g->v2->g3d_buf_sizes.clear();
        g->v2->g3d_pipe_descs.clear();
        ops_applied = seq;
      }
    }
  }
  return IV_OK;
}

// ---- Frame draw ----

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
  e->clear_win = c[3] < 1.0f;
  e->surface = &s->state;
  IvRes *atlas = table_find(s, IV_ATLAS_MASK);
  e->atlas_srv = atlas ? atlas->srv : NULL;
  e->atlas_side = atlas ? (int)atlas->w : 0;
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
  unbind_context_state(g);
  rtv->Release();
  if (p->glass_drawn) g->glass_idle = 0;
  else if (++g->glass_idle == IV_D3D11_GLASS_IDLE && p->lv_w > 0) win_d3d_passes_glass_free_shared(p);
  if (g->pass_error == IV_LIMIT) win_d3d_passes_glass_free_shared(p);
  if (g->pass_error == IV_DEVICE_LOST || device_removed(g)) return IV_DEVICE_LOST;
  if (g->pass_error != IV_OK) return g->pass_error;
  return p->encode_missing ? IV_NEED_FULL : IV_OK;
}

static iv_result encode(iv_gpu *g, IvSurface *s, IvSlot *slot, const iv_gpu_pass *pass, const uint8_t *packet,
                        size_t length, ID3D11Texture2D *target, ID3D11Texture2D *bg, iv_gpu_lease *out) {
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
  if ((g->capabilities & IV_CAP_SHADER) && f.backdrop > IV_LAYER_TEX_BASE) return IV_INVALID;
  if (f.slot != pass->slot || f.width != td.Width || f.height != td.Height || f.backdrop != pass->backdrop_id ||
      (!!bg != !!f.backdrop) || f.backdrop > IV_D3D11_IMAGE_MAX_ID)
    return IV_INVALID;
  int atlas_changed = 0, images_changed = 0;
  result = plan_updates(g, s, &f, &atlas_changed, &images_changed);
  if (result != IV_OK) return result;
  if (f.backdrop && plan_find(g, f.backdrop, NULL)) return IV_INVALID;

  result = validate_draw(g, g->inst, f.instance_count, f.backdrop);
  if (result != IV_OK) return result;

  // Account for surface textures & copy sources against live_bytes pending headroom before mutating surface.
  size_t surface_more = 0;
  for (uint32_t i = 0; i < g->n_plan; ++i) {
    const IvPlan *p = &g->plan[i];
    if (p->used && (p->fresh || !p->r->leases)) surface_more += (size_t)p->w * p->h * p->pages * 4;
    if (p->fresh && p->r && !p->r->leases) surface_more += p->r->bytes;
  }
  if (surface_more > room(g->live_bytes, g->pending)) return IV_LIMIT;

  struct UnbindGuard {
    iv_gpu *g;
    ~UnbindGuard() { unbind_context_state(g); }
  } unbind_guard{g};

  host_state_off(g);
  result = apply_updates(g, &f);
  if (result != IV_OK) return result;

  // Keep temporary leases on copy sources so commit_plan does not free them before adoption into pending.
  g->n_copy = 0;
  for (uint32_t i = 0; i < g->n_plan; ++i) {
    IvRes *r = g->plan[i].r;
    if (!g->plan[i].made || !r) continue;
    g->copy_src[g->n_copy++] = r;
    if (r->leases++ == 0) g->pending += r->bytes;
  }
  commit_plan(g, s);

  IvPending pending = {g, {}};
  std::map<uint32_t, IvRes *> work_layers;
  std::map<uint32_t, IvProgram *> work_progs;
  std::vector<IvRes *> created_layers;
  std::vector<IvProgram *> created_progs;
  size_t work_total_bytes = g->bytes;
  size_t work_layer_bytes = g->layer_bytes;
  uint64_t next_ops_applied = g->ops_applied;
  std::vector<IvOpFailure> op_failures;
  std::vector<uint32_t> touched_layers;
  bool quota_stopped = false, gap_seen = false, layer_rendered_any = false;
  IvG3dTx *g3d_tx = NULL;

  auto rollback_ops = [&]() {
    g->g3d_active_tx = NULL;
    if (g3d_tx) {
      if (g3d_tx->has_snap) g3d_tx_rollback(g, g3d_tx);
      delete g3d_tx;
      g3d_tx = NULL;
    }
    for (IvRes *r : created_layers) r->listed = 1;
    pending_release_all(&pending);
    copy_src_let_go(g);
    for (IvRes *r : created_layers) {
      r->listed = 0;
      res_maybe_free(r);
    }
    created_layers.clear();
    for (IvProgram *p : created_progs) prog_release(p);
    created_progs.clear();
  };

  try {
    // Track surface textures and adopt copy_src leases into pending before running ops so LAYER_RENDER
    // never double-charges surface textures and rollback releases everything cleanly.
    for (uint32_t i = 0; i < g->n_plan; ++i) {
      if (g->plan[i].used && !pending_track(&pending, g->plan[i].r)) {
        rollback_ops();
        reset_surface(g, s);
        return IV_LIMIT;
      }
    }
    for (uint32_t i = 0; i < g->n_copy; ++i) pending_adopt_leased(&pending, g->copy_src[i]);
    g->n_copy = 0;

    // H9: Reserve pre-packet scene-referenced layers in `pending` BEFORE op execution (matching iv_metal.m)
    // so optional op CoW allocations cannot starve main-scene leases and trigger unrecoverable packet IV_LIMIT.
    for (uint32_t i = 0; i < f.instance_count; ++i) {
      int tid = (int)g->inst[(size_t)i * MB_INST + 20];
      if (tid > MB_LAYER_TEX) {
        auto it = g->v2->layers.find((uint32_t)tid);
        if (it != g->v2->layers.end() && !pending_track(&pending, it->second)) {
          rollback_ops();
          reset_surface(g, s);
          return IV_LIMIT;
        }
      }
    }

    // M15: Advance surface atlas/image generations before offscreen LAYER_RENDER ops run so glass caches
    // cannot match stale pre-update surface textures or atlases from another surface.
    int moved = g->last_surface != s->base.surface || f.clear[3] != g->last_clear_a;
    if (atlas_changed || moved) ++g->atlas_seq;
    if (images_changed || bg || moved) ++g->image_seq;

    if (f.op_count) {
      work_layers = g->v2->layers;
      work_progs = g->v2->programs;
      g3d_tx = new IvG3dTx();
      result = exec_ops(g, s, &f, work_layers, work_progs, created_layers, created_progs,
                        work_total_bytes, work_layer_bytes, next_ops_applied, &pending,
                        op_failures, touched_layers, quota_stopped, gap_seen, layer_rendered_any, g3d_tx);
      g->g3d_active_tx = NULL;
      if (result != IV_OK) {
        rollback_ops();
        reset_surface(g, s);
        return result;
      }
      if (!g3d_tx->has_snap) {
        delete g3d_tx;
        g3d_tx = NULL;
      }
    }

    const std::map<uint32_t, IvRes *> &active_layers = f.op_count ? work_layers : g->v2->layers;
    for (uint32_t i = 0; i < f.instance_count; ++i) {
      int tid = (int)g->inst[(size_t)i * MB_INST + 20];
      if (tid > MB_LAYER_TEX) {
        auto it = active_layers.find((uint32_t)tid);
        if (it != active_layers.end() && !pending_track(&pending, it->second)) {
          rollback_ops();
          reset_surface(g, s);
          return IV_LIMIT;
        }
      }
    }

    if (layer_rendered_any) ++g->image_seq;
    for (uint32_t lid : touched_layers) win_d3d_passes_slots_invalidate_layer(&g->passes, (int32_t)lid);
    g->last_surface = s->base.surface;
    g->last_clear_a = f.clear[3];
    if (f.flags & IV_FULL_RESOURCES) win_d3d_ad_forget(&s->state);

    bool any_layer_mutated = !touched_layers.empty();
    IvKept was = {}, now = {g->nonce, f.generation, f.base_serial, f.surface, f.scale};
    UINT was_size = (UINT)sizeof was;
    int kept = f.clear[3] == 1.0f && !(f.flags & IV_FULL_FRAME) && !bg && !any_layer_mutated &&
               s->seen_redraw_gen == g->redraw_gen &&
               SUCCEEDED(target->GetPrivateData(iv_d3d11_kept_guid, &was_size, &was)) && was_size == sizeof was &&
               !memcmp(&was, &now, sizeof was);
    target->SetPrivateData(iv_d3d11_kept_guid, 0, NULL);

    ID3D11ShaderResourceView *bsrv = NULL;
    if (bg) {
      HRESULT hr = fault(IV_D3D11_FAULT_BACKDROP);
      if (SUCCEEDED(hr)) hr = g->dev->CreateShaderResourceView(bg, NULL, &bsrv);
      if (FAILED(hr) || !bsrv) {
        rollback_ops();
        reset_surface(g, s);
        return lost_by(g, hr) ? IV_DEVICE_LOST : IV_NO_SPACE;
      }
    }
    g->cur = s;
    g->cur_layers = &active_layers;
    g->backdrop_srv = bsrv;
    g->backdrop_id = bg ? f.backdrop : 0;
    g->atlas_gen = (int32_t)f.atlas_generation;
    result = draw(g, s, &f, target, kept);
    g->cur = NULL;
    g->cur_layers = NULL;
    g->backdrop_srv = NULL;
    g->backdrop_id = 0;
    if (bsrv) bsrv->Release();
    if (result != IV_OK) {
      rollback_ops();
      reset_surface(g, s);
      return result;
    }

    // Reserve slot lease storage and report failure storage BEFORE committing any state.
    IvRes **slot_uses = NULL;
    if (!pending.uses.empty()) {
      slot_uses = (IvRes **)malloc(pending.uses.size() * sizeof(IvRes *));
      if (!slot_uses) {
        rollback_ops();
        reset_surface(g, s);
        return IV_NO_SPACE;
      }
    }
    if (!op_failures.empty() && g->v2->report_fails.size() < IV_REPORT_MAX_RECORDS) {
      size_t want_fails = g->v2->report_fails.size() + op_failures.size();
      if (want_fails > IV_REPORT_MAX_RECORDS) want_fails = IV_REPORT_MAX_RECORDS;
      try {
        g->v2->report_fails.reserve(want_fails);
      } catch (...) {
        free(slot_uses);
        rollback_ops();
        reset_surface(g, s);
        return IV_NO_SPACE;
      }
    }

    // Commit working layers & programs cleanly. Every referenced IvRes* already holds a lease in
    // pending.uses, so res_maybe_free() cannot free any in-use resource.
    if (f.op_count) {
      for (auto &kv : g->v2->layers) kv.second->listed = 0;
      for (auto &kv : work_layers) kv.second->listed = 1;
      for (auto &kv : g->v2->layers) res_maybe_free(kv.second);
      for (IvRes *r : created_layers) res_maybe_free(r);
      g->v2->layers = std::move(work_layers);
      g->layer_bytes = work_layer_bytes;
      g->bytes = work_total_bytes;

      for (auto &kv : work_progs) ++kv.second->refs;
      for (auto &kv : g->v2->programs) prog_release(kv.second);
      for (IvProgram *p : created_progs) prog_release(p);
      g->v2->programs = std::move(work_progs);

      if (f.op_count > 0 && (gap_seen || next_ops_applied == g->ops_applied)) g->report_dirty = 1;
      g->ops_applied = next_ops_applied;
      for (const IvOpFailure &fail : op_failures) {
        ++g->fail_total;
        if (g->v2->report_fails.size() < IV_REPORT_MAX_RECORDS) g->v2->report_fails.push_back(fail);
        else g->report_overflow = 1;
      }
      if (quota_stopped || gap_seen || !touched_layers.empty()) ++g->redraw_gen;
      if (!quota_stopped && !gap_seen) s->seen_redraw_gen = g->redraw_gen;
    } else {
      s->seen_redraw_gen = g->redraw_gen;
    }

    // Release rollback-only CPU staging/snapshots now that encode committed; keep only GPU deferred destroys.
    if (g3d_tx && !g3d_tx_commit_cpu(g3d_tx)) {
      delete g3d_tx;
      g3d_tx = NULL;
    }

    now.serial = f.serial;
    target->SetPrivateData(iv_d3d11_kept_guid, (UINT)sizeof now, &now);

    if (slot_uses) {
      memcpy(slot_uses, pending.uses.data(), pending.uses.size() * sizeof(IvRes *));
      slot->uses = slot_uses;
      slot->n_uses = slot->cap_uses = (uint32_t)pending.uses.size();
    } else {
      slot->uses = NULL;
      slot->n_uses = slot->cap_uses = 0;
    }
    pending.uses.clear();
    slot->g3d_tx = g3d_tx;
    target->AddRef();
    slot->target = target;
    slot->serial = f.serial;
    slot->busy = 1;
    s->last = s->base.serial = f.serial;
    s->base.atlas_generation = f.atlas_generation;
    *out = {f.epoch, f.generation, f.serial, f.surface, f.slot};
    return IV_OK;
  } catch (...) {
    rollback_ops();
    reset_surface(g, s);
    return IV_NO_SPACE;
  }
}

extern "C" iv_result iv_gpu_encode(iv_gpu *g, const iv_gpu_pass *pass, const uint8_t *packet, size_t length,
                                   iv_gpu_lease *out) {
  if (!g || !pass || pass->struct_size < offsetof(iv_gpu_pass, import_count) || !packet || !out ||
      pass->slot >= IV_SLOTS)
    return IV_INVALID;
  if (pass->backend != IV_GPU_D3D11) return IV_UNSUPPORTED;
  if (device_removed(g)) return IV_DEVICE_LOST;
  if (pass->struct_size >= sizeof(*pass) && pass->import_count) return IV_INVALID;
  IvSurface *s = find_surface(g, pass->surface);
  if (!s) return IV_STALE;
  if (length > IV_MAX_BYTES) return IV_LIMIT;
  IvSlot *slot = &s->slot[pass->slot];
  if (slot->busy) return IV_NO_SPACE;
  if (ident(pass->native.d3d11.context) != g->ctx_id || !g->ctx_id) return IV_INVALID;
  ID3D11Texture2D *target = texture_of(pass->native.d3d11.target);
  ID3D11Texture2D *bg = texture_of(pass->native.d3d11.backdrop);
  iv_result result = IV_NO_SPACE;
  try {
    result = pass->native.d3d11.backdrop && !bg
                 ? IV_INVALID
                 : encode(g, s, slot, pass, packet, length, target, bg, out);
  } catch (...) {
    result = IV_NO_SPACE;
  }
  if (bg) bg->Release();
  if (target) target->Release();
  return result;
}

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

extern "C" size_t iv_gpu_take_report(iv_gpu *g, uint8_t *dst, size_t capacity) {
  if (!g || !g->v2 || !dst || capacity < IV_REPORT_HEADER_BYTES) return 0;
  uint32_t count = (uint32_t)g->v2->report_fails.size();
  if (!g->report_dirty && !g->report_overflow && !count &&
      g->ops_applied == g->last_reported_ops &&
      g->content_lost == g->last_reported_lost &&
      g->gpu3d_caps == g->last_reported_g3d_caps) {
    return 0;
  }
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
  put64_le(dst + 40, g->content_lost);
  put64_le(dst + 48, g->fail_total);
  for (uint32_t i = 0; i < emit; ++i) {
    const IvOpFailure &fail = g->v2->report_fails[i];
    uint8_t *p = dst + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)i;
    put32_le(p + 0, (uint32_t)fail.reason);
    put32_le(p + 4, fail.seq_lo);
    put32_le(p + 8, fail.layer_id);
    put32_le(p + 12, fail.aux);
  }
  g->v2->report_fails.clear();
  g->report_overflow = 0;
  g->report_dirty = 0;
  g->last_reported_ops = g->ops_applied;
  g->last_reported_lost = g->content_lost;
  g->last_reported_g3d_caps = g->gpu3d_caps;
  return total;
}

extern "C" iv_result iv_gpu_retire(iv_gpu *g, const iv_gpu_lease *lease) {
  if (!lease || lease->slot >= IV_SLOTS) return IV_INVALID;
  IvSurface *s = find_surface(g, lease->surface);
  if (!s || g->epoch != lease->epoch || s->base.generation != lease->generation) return IV_STALE;
  IvSlot *slot = &s->slot[lease->slot];
  if (!slot->busy || slot->serial != lease->serial) return IV_STALE;
  slot_release(g, slot);
  return IV_OK;
}

extern "C" int iv_gpu_settling(iv_gpu *g, uint32_t surface) {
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
extern "C" void iv_d3d11_test_set_live_bytes(iv_gpu *g, size_t bytes) { g->live_bytes = bytes; }
struct iv_d3d11_test_v2_stats {
  uint32_t programs, layers, g3d_bufs, g3d_samps, g3d_pipes, g3d_rts;
  uint64_t layer_bytes, ops_applied, g3d_live_bytes, g3d_staging_bytes, g3d_pending_destroy_bytes;
};
extern "C" void iv_d3d11_test_v2_stats_of(iv_gpu *g, iv_d3d11_test_v2_stats *out) {
  memset(out, 0, sizeof(*out));
  if (!g || !g->v2) return;
  out->programs = (uint32_t)g->v2->programs.size();
  out->layers = (uint32_t)g->v2->layers.size();
  out->layer_bytes = (uint64_t)g->layer_bytes;
  out->ops_applied = g->ops_applied;
  if (g->g3d_ready) {
    mb_gpu3d_live_counts c = mb_gpu3d_exec_live_counts(&g->g3d_exec);
    out->g3d_bufs = (uint32_t)c.buffers;
    out->g3d_samps = (uint32_t)c.samplers;
    out->g3d_pipes = (uint32_t)c.pipelines;
    out->g3d_rts = (uint32_t)c.rts;
  }
  out->g3d_live_bytes = (uint64_t)g->g3d_live_buf_bytes;
  out->g3d_staging_bytes = (uint64_t)g->g3d_staging_bytes;
  out->g3d_pending_destroy_bytes = (uint64_t)g->g3d_pending_destroy_bytes;
}
#endif
