// The Direct3D 11 renderer's passes over a frame's instances (win_render.cpp's, beside its core, win_d3d_core.h):
// the runs drawn in strips, glass's captures and their blur levels, the slots its blurs are kept in, adaptive glass's
// and bare words' state over time, donors, lenses, blur layers and the parts of a frame drawn again. Nothing of a
// window: no HWND, swap chain, composition or host state. A WinD3DPasses is a device's shared pass state (what it is
// drawn with is its host's: WinD3DPassEnv), a WinD3DSurfaceState a surface's own state over time (none: drawn without
// it, stateless); both are plain data, zeroed (win_d3d_passes_init) before their first use.
#ifndef INVAR_WIN_D3D_PASSES_H
#define INVAR_WIN_D3D_PASSES_H

#include "win_d3d_core.h"
#include <math.h>
#include "bands.h"
#include "glass_damage.h"
#include "groups.h"

// an instance's picture (slot 20): an image (1 .. MB_STREAM_TEX), a stream (MB_STREAM_TEX + id), a native view's hole
// (MB_VIEW_TEX + id), an offscreen layer (MB_LAYER_TEX + id); packages/hostapi/src/stream.pion
#ifndef MB_STREAM_TEX
#define MB_STREAM_TEX 4194304
#endif
#ifndef MB_VIEW_TEX
#define MB_VIEW_TEX 8388608
#endif
#ifndef MB_LAYER_TEX
#define MB_LAYER_TEX 12582912
#endif

// A texture glass draws into and from: its render target and shader views, w × h texels.
struct WinD3DLevel { ID3D11Texture2D *t; ID3D11RenderTargetView *rt; ID3D11ShaderResourceView *srv; int w, h; };
struct MBAdSlot {
  int active;
  float cx, cy, hx, hy;
  int is_dark;
  int is_inverting;
  int through;
  float tint_a;
  double settle_left;
  uint64_t updated_serial;
  uint64_t seen_serial;
  uint64_t under_hash;
  int under_valid;
};
// A bare adaptive word's state over time (packages/ui glass.pion bare_text_who; fveil): its slot's texel in veil_tex,
// which side of grey its one ink is on eased (tau 90 ms) as what is behind it changes, not flipped.
struct MBVeilSlot {
  float who;
  int is_new;
  uint64_t seen_serial, updated_serial;
  double settle_left;
  float cx, cy, hx, hy;
};

// A surface's adaptive glass and bare words' state over time (a window's, or any target drawn frame after frame): the
// slots' textures (each read the frame after it is written, so two), their peaks and what each slot follows.
struct WinD3DSurfaceState {
  WinD3DLevel ad_tex[2];
  WinD3DLevel ad_peak_tex;
  int ad_cur;
  MBAdSlot ad_slots[MB_ADAPTIVE_MAX];
  uint32_t ad_cur_mask;
  WinD3DLevel veil_tex[2];
  int veil_cur;
  MBVeilSlot veil_slots[MB_VEIL_MAX];
  double ad_last_time;
  uint64_t ad_frame_serial;
  int ad_settling;
};

#define MB_GRAB_STREAMS 4
struct GrabStreamHole {
  int sid;
  float rect[4];
  float clip[4];
  float rr[4];
  float uv[4];
};

// A capture of a run of glass (grab_of): where in the target it is copied from (px0, py0, w × h), how its blur is made
// (blur_grab) and what the glass is drawn with (show_blur). Made zeroed and compared whole (slot_same): nothing in it
// but what the capture is.
struct WinD3DGrab {
  int px0, py0, w, h;
  int k, sk, lw_sk, lh_sk, use_l4;  // the levels halved down to, the one the blur is read at and its size, lv[4]'s
  int contained, progressive, dual, dual_fused_v, prog;
  int prog_ease_on;
  float prog_ease[4];
  int vis_x, vis_y, vis_w, vis_h;
  float sp, sg_f, dual_w, dual_wsp;
  float pbox[4], prr[4];  // progressive blur's shape (slots 52..59)
  MBContained edge;       // contained frosted glass's edge (mb_contained_make_in), the pre-pass's
  GU g;                   // the glass's uniforms the capture says (gb, shape, rad, misc[0..1])
  int stream_hole_n;
  GrabStreamHole stream_holes[MB_GRAB_STREAMS];
};

#define MB_GLASS_SLOTS 32
// The slots' textures together kept under this many bytes (slots_evict_budget): past it the least lately shown are let
// go of, those of the frame being drawn kept until it is done; a blur much smaller than the level it was made in is
// copied into a texture of its own size (slot_fill) rather than taking the level's whole texture.
#define MB_GLASS_CACHE_MAX_BYTES ((size_t)64 * 1024 * 1024)
struct WinD3DGlassSlot {
  WinD3DLevel bt;
  float *under;
  size_t under_cap, under_n;
  int32_t picked;
  uint64_t copies;
  WinD3DGrab grab;
  double key[7];
  int32_t atlas_gen;
  uint64_t atlas_overwrite_seq;
  uint64_t image_free_seq;
  int has_image;
  int valid;
  int tid;
  unsigned used;
};

// Offscreen blur layers (kind == 14 PUSH_BLUR_LAYER / kind == 15 POP_BLUR_LAYER): lazily allocated
// B8G8R8A8_UNORM layer targets and blur pyramid (full 8-bit alpha for smooth premultiplied edges).
#define MB_BLUR_LAYERS 4

// Donors (pure progressive frosted glass, a scroll edge's): bare adaptive words drawn after a liquid capsule whose own
// capture they would otherwise widen to their whole box (grab_of_with_donors) take what is behind them from the capture
// of a donor drawn before that capsule, wholly unoccluded since, whose visible box holds both their rect and the box
// they sample (compute_donor_plan, once a frame: donor_of[i] the donor's capture id, 0 none); its slot kept pinned while
// they draw (donor_slot_mask) so captures after it do not take it.
#define MB_MAX_DONORS 16

// What a slot's blur is kept against besides its instances (the host's: the atlas's generation and overwrites, the
// images let go of), as it says them when asked (zeros: none).
struct WinD3DCacheGen {
  int32_t atlas_gen;
  uint64_t atlas_overwrite_seq;
  uint64_t image_free_seq;
};

// What the passes draw with and for, their host's: the device, its context and core, the atlas, the vertex buffer
// the frame's instances are in, the target's size in points (vw × vh, 0: its pixels over vscale), its scale and pixels,
// the frame's ground, the surface whose state it is (NULL: stateless) and what the host is asked through `user`. Every
// field may be left zero: a hook not given is as if it said no (no picture, no backdrop stream, nothing told), a texture
// is made on the device itself.
struct WinD3DPassEnv {
  ID3D11Device *dev;
  ID3D11DeviceContext *ctx;
  WinD3DCore *core;
  ID3D11ShaderResourceView *atlas_srv;
  int atlas_side;
  int atlas_height;
  float text_tuning;
  ID3D11Buffer *vbuf;
  double vw, vh, vscale;
  int fb_w, fb_h;
  float last_bg[3];
  float light_angle;
  // the ground left clear (a borderless composed window's); the target is a swap chain's buffer larger than the
  // frame (its margin cleared, the ground drawn over the frame alone); the surface is being sized (no slot kept, blur
  // layers grown, not made to fit); the fast path for plain rects off (INVAR_FAST_RECT=0)
  int clear_win;
  // whether the target surface itself is transparent (clear alpha < 0.999), distinct from internal offscreen layers
  int clear_surface;
  int overalloc_rtv;
  int resizing;
  int fast_rect_off;
  // (the tests: 1 liquid glass drawn by the single droplet's pixel shader, 2 by the general one, 3 by its kind's)
  int test_liquid_ps_mode;
  WinD3DSurfaceState *surface;
  void *user;
  // the view of picture `tid` (slot 20: an image, a stream or an offscreen layer), NULL none yet
  ID3D11ShaderResourceView *(*resolve_srv)(void *user, int tid);
  // the stream native view `vid` shows (0 none)
  int (*view_stream_of)(void *user, int vid);
  // whether picture `tid` of an instance of `kind` is a stream seen only through glass, drawn into its capture
  int (*is_host_backdrop)(void *user, int kind, int tid);
  void (*cache_gen)(void *user, WinD3DCacheGen *out);
  // the glyphs queued for the atlas put in, before anything draws from it
  void (*flush_atlas)(void *user);
  HRESULT (*create_tex2d)(void *user, const D3D11_TEXTURE2D_DESC *desc, const D3D11_SUBRESOURCE_DATA *init,
                          ID3D11Texture2D **out);
  // a donor's capture bound as the bare words it serves are drawn
  void (*on_donor_bound)(void *user, ID3D11ShaderResourceView *srv);
  // a part of the surface (points) to be drawn again: bare words' state still easing
  void (*on_dirty)(void *user, double x, double y, double w, double h);
  // the device removed or reset where a texture or buffer was made
  void (*on_device_lost)(void *user, HRESULT hr);
  // glass's textures let go of where a level cannot be had (NULL: the passes' shared ones and the surface's)
  void (*glass_free)(void *user);
};

// Unified transparent-surface alpha threshold for auto-enabling liquid glass through (< 0.999f).
static inline int win_d3d_clear_surface_alpha(float a) { return a < 0.999f; }

// glass (packages/ui/src/glass.pion): its passes, their constants, the copies they work in (level j 1/2^j of the largest
// capture yet, the glass and the blur's margin round it, not of the target: a composer's strip, not the window; [4] a
// Gaussian's first half), the glass's own constants, the blurred copy in view; the lenses' levels, the blur layers' and
// their pyramid; the slots; the frame's donors; the part being drawn (`cut`, while `cut_on`) and what the frame drawn
// last said (read by the tests). A device's, shared by every surface drawn on it.
struct WinD3DPasses {
  const WinD3DPassEnv *e;
  WinD3DLevel lv[5];
  MBContained post_edge;
  int lv_w, lv_h;
  WinD3DLevel lens_lv[4];
  int lens_w, lens_h;
  WinD3DLevel bl_lv[MB_BLUR_LAYERS];
  int bl_w, bl_h;
  WinD3DLevel bl_py[5];
  int bl_py_w, bl_py_h;
  ID3D11Buffer *bl_comp_vbuf;
  WinD3DGlassSlot gslots[MB_GLASS_SLOTS];
  unsigned gslots_clock;
  // (win_d3d_passes_encode_rects': the slots shown before the frame being drawn have `used` at most this)
  unsigned gslots_frame_clock;
  MBGlassDamagePins damage_pins;
  // what the capture now is of (under_take), as a slot keeps it
  float *under_now;
  size_t under_now_cap, under_now_n;
  int32_t under_picked;
  uint64_t under_copies;
  int under_has_image;
  int *donor_of_buf;
  size_t donor_of_cap;
  int donor_elig_tids[MB_MAX_DONORS];
  int donor_elig_n;
  int donor_delegated_count;
  int donor_plan_ready;
  int donor_plan_ok;
  int donor_occ_scans;
  uint32_t donor_slot_mask;
  int last_captured_slot;
  GU gu;
  ID3D11ShaderResourceView *gsrv;
  int cut_on;
  D3D11_RECT cut;
  // a picture the frame being drawn has none of yet
  int encode_missing;
  int encode_degraded;
  // counters of the last win_d3d_passes_encode_rects (and of segs uploads)
  int encode_inst_submitted;
  int encode_lens_drawn;
  // captures copied and blurred (blur_grab), not shown from a slot
  int glass_blurs;
  // frames in a row that drew no glass, and whether the frame drawing now reached glass (its host's to let go of
  // the levels once enough went by)
  int glass_idle_frames;
  int glass_drawn;
  // 1 = update, 0 = read-only, -1 = stateless
  int ad_mode;
  int ad_backdrop_changed;
  double ad_cur_dt;
};

// The view of picture `tid`, as the host says (NULL: none).
static inline ID3D11ShaderResourceView *pass_srv(WinD3DPasses *p, int tid) {
  return p->e->resolve_srv ? p->e->resolve_srv(p->e->user, tid) : NULL;
}

static inline bool is_backdrop_stream(WinD3DPasses *p, int kind, int tex) {
  return p->e->is_host_backdrop && p->e->is_host_backdrop(p->e->user, kind, tex) != 0;
}

static inline bool is_backdrop_stream_ready(WinD3DPasses *p, int kind, int tex) {
  return is_backdrop_stream(p, kind, tex) && pass_srv(p, tex) != NULL;
}

static inline WinD3DCacheGen pass_cache_gen(WinD3DPasses *p) {
  WinD3DCacheGen g = {};
  if (p->e->cache_gen) p->e->cache_gen(p->e->user, &g);
  return g;
}

static inline void pass_device_lost(WinD3DPasses *p, HRESULT hr) {
  if ((hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) && p->e->on_device_lost)
    p->e->on_device_lost(p->e->user, hr);
}

static inline float pass_inv_atlas(const WinD3DPassEnv *env) {
  return env->atlas_side > 0 ? 1.0f / (float)env->atlas_side : 0.0f;
}

static inline float pass_inv_atlas_y(const WinD3DPassEnv *env) {
  int h = env->atlas_height > 0 ? env->atlas_height : env->atlas_side;
  return h > 0 ? 1.0f / (float)h : 0.0f;
}

// Two numbers in [-1, 1] as one uint, snorm16 each, the first in the low half (GLSL's packSnorm2x16).
static inline uint32_t win_pack_snorm2x16(float a, float b) {
  if (!(a >= -1.0f)) a = -1.0f; else if (a > 1.0f) a = 1.0f;
  if (!(b >= -1.0f)) b = -1.0f; else if (b > 1.0f) b = 1.0f;
  int16_t lo = (int16_t)lroundf(a * 32767.0f);
  int16_t hi = (int16_t)lroundf(b * 32767.0f);
  return ((uint32_t)(uint16_t)lo) | (((uint32_t)(uint16_t)hi) << 16);
}

// `n` instances as the GPU reads them, into `dst` (`src` the same or apart): vs_4_0 takes 16 inputs, so how smooth
// the corners of the first rounded rect (28-31) and of the second (48-51) are go as one uint4 in 28-31, a snorm16
// pair each (vmain's unpack_rs / unpack_ors); all else as it is. Zeros pack to zeros.
static inline void win_pack_insts(float *dst, const float *src, size_t n) {
  if (n == 0) return;
  if (dst != src) memcpy(dst, src, n * MB_INST * sizeof(float));
  for (size_t k = 0; k < n; k++) {
    float *d = dst + k * MB_INST;
    for (int j = 0; j < 4; j++) {
      uint32_t packed = win_pack_snorm2x16(d[28 + j], d[48 + j]);
      memcpy(&d[28 + j], &packed, sizeof(uint32_t));
    }
  }
}

static inline int mb_rect_avoids_clip_corners(float x0, float y0, float x1, float y1,
                                       const float *c, const float *r, const float *s, float pad) {
  float r0 = r[0], r1 = r[1], r2 = r[2], r3 = r[3];
  if (r0 <= 0.0f && r1 <= 0.0f && r2 <= 0.0f && r3 <= 0.0f) return 1;
  if (x0 < c[0] + pad || y0 < c[1] + pad || x1 > c[2] - pad || y1 > c[3] - pad) return 0;
  if (r0 > 0.0f) {
    float l = r0 * (s[0] >= 1.0f ? 1.25f : 1.75f) + 1.0f;
    if (x0 < c[0] + l && y0 < c[1] + l) return 0;
  }
  if (r1 > 0.0f) {
    float l = r1 * (s[1] >= 1.0f ? 1.25f : 1.75f) + 1.0f;
    if (x1 > c[2] - l && y0 < c[1] + l) return 0;
  }
  if (r2 > 0.0f) {
    float l = r2 * (s[2] >= 1.0f ? 1.25f : 1.75f) + 1.0f;
    if (x1 > c[2] - l && y1 > c[3] - l) return 0;
  }
  if (r3 > 0.0f) {
    float l = r3 * (s[3] >= 1.0f ? 1.25f : 1.75f) + 1.0f;
    if (x0 < c[0] + l && y1 > c[3] - l) return 0;
  }
  return 1;
}

static inline int is_simple_rect(const float *f, int32_t i) {
  const float *b = f + (size_t)i * MB_INST;
  if (!((int)(b[5] + 0.5f) == 0 && b[2] >= 0.0f && b[3] >= 0.0f && b[6] <= 0.0f &&
        b[20] == 0.0f && b[21] == 0.0f && b[22] == 0.0f && b[23] == 0.0f &&
        b[32] == 0.0f && b[4] == 0.0f && b[36] == 0.0f && b[37] == 0.0f && b[38] == 0.0f && b[39] == 0.0f &&
        b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f)) return 0;
  if (b[44] < 0.0f || b[45] < 0.0f || b[46] < 0.0f || b[47] < 0.0f) return 0;
  float qx0 = b[0] - 1.0f, qy0 = b[1] - 1.0f, qx1 = b[0] + b[2] + 1.0f, qy1 = b[1] + b[3] + 1.0f;
  float pad = 4.5f;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 60, b + 24, b + 28, pad)) return 0;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 40, b + 44, b + 48, pad)) return 0;
  return 1;
}

static inline int is_redundant_clear_rect(const float *f, int32_t i, float w, float h, float cr, float cg, float cb) {
  if (w <= 0.0f || h <= 0.0f || !is_simple_rect(f, i)) return 0;
  const float *b = f + (size_t)i * MB_INST;
  return b[0] <= 0.0f && b[1] <= 0.0f && b[0] + b[2] >= w && b[1] + b[3] >= h &&
         b[16] <= 0.0f && b[17] <= 0.0f && b[18] >= w && b[19] >= h &&
         fabsf(b[11] - 1.0f) <= 1e-6f &&
         fabsf(b[8] - cr) <= 1e-6f && fabsf(b[9] - cg) <= 1e-6f && fabsf(b[10] - cb) <= 1e-6f;
}

// ---------------------------------------------------------------------------
// Glass: when the instances reach a run of glass (slot 20 negative: the capture it shares), what is drawn so far
// under it (its rects with room for the blur round them) is copied out, halved down to where the blur is a few texels
// wide (dual Kawase's downsample, at most 1/8), blurred there by a Gaussian of what deviation is left, and drawn
// through. Level 0, the copy, has 8 bits a channel as the target has; what the passes write keeps 10 (R10G10B10A2, in
// as many bytes): at 8 each pass rounds the frost's slow slopes into flat steps, a texel of the last level 8 pixels
// wide on the screen (a blur under 4 pixels, too narrow to halve, is written back into the copy: it leaves no slope
// that wide).


static inline void level_release(WinD3DLevel *l) {
  if (l->srv) l->srv->Release();
  if (l->rt) l->rt->Release();
  if (l->t) l->t->Release();
  *l = WinD3DLevel{};
}

// The one way a level gsrv may be on is let go of (the capture's own lv, the lens's lens_lv, the pyramid bl_py):
// gsrv goes with it where it is the level's, so main_state binds the stand-in after it, never a view that is gone.
// Nothing is drawn from what is let go: a level is let go of to be made larger, for a capture taken anew (a layer's
// edge has the next glass captured anew: glass_damage.h mb_glass_binding_boundary).
static inline void level_release_shown(WinD3DPasses *p, WinD3DLevel *l) {
  if (p->gsrv && p->gsrv == l->srv) p->gsrv = NULL;
  level_release(l);
}

static inline WinD3DLevel level_tex(WinD3DPasses *p, DXGI_FORMAT format, int w, int h) {
  ID3D11Device *dev = p->e->dev;
  if (!dev) return WinD3DLevel{};
  WinD3DLevel l = {NULL, NULL, NULL, w > 0 ? w : 1, h > 0 ? h : 1};
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = (UINT)l.w;
  td.Height = (UINT)l.h;
  td.MipLevels = td.ArraySize = 1;
  td.Format = format;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
  HRESULT hr = p->e->create_tex2d ? p->e->create_tex2d(p->e->user, &td, NULL, &l.t) : dev->CreateTexture2D(&td, NULL, &l.t);
  if (FAILED(hr) || !l.t) {
    p->encode_degraded = 1;
    pass_device_lost(p, hr);
    return WinD3DLevel{};
  }
  if (FAILED(dev->CreateRenderTargetView(l.t, NULL, &l.rt)) || !l.rt) {
    p->encode_degraded = 1;
    l.t->Release();
    return WinD3DLevel{};
  }
  if (FAILED(dev->CreateShaderResourceView(l.t, NULL, &l.srv)) || !l.srv) {
    p->encode_degraded = 1;
    l.rt->Release();
    l.t->Release();
    return WinD3DLevel{};
  }
  return l;
}

static inline void win_d3d_surface_state_release(WinD3DSurfaceState *s);
static inline void glass_free(WinD3DPasses *p);

static inline int ensure_lens_levels(WinD3DPasses *p, int w, int h) {
  const WinD3DPassEnv *env = p->e;
  if (p->lens_lv[0].t && p->lens_w >= w && p->lens_h >= h) return 1;
  for (int j = 0; j < 4; j++) level_release_shown(p, &p->lens_lv[j]);
  int nw = (w + 255) & ~255;
  int nh = (h + 255) & ~255;
  int max_w = env->fb_w > 2048 ? env->fb_w : 2048;
  int max_h = env->fb_h > 2048 ? env->fb_h : 2048;
  if (nw > max_w) nw = max_w;
  if (nh > max_h) nh = max_h;
  if (nw < w) nw = w;
  if (nh < h) nh = h;
  p->lens_w = nw > p->lens_w ? nw : p->lens_w;
  p->lens_h = nh > p->lens_h ? nh : p->lens_h;
  for (int j = 0; j < 4; j++) {
    int lw = j < 3 ? ((p->lens_w + (1 << j) - 1) >> j) : p->lens_w;
    int lh = j < 3 ? ((p->lens_h + (1 << j) - 1) >> j) : p->lens_h;
    p->lens_lv[j] = level_tex(p, DXGI_FORMAT_B8G8R8A8_UNORM, lw, lh);
    if (!p->lens_lv[j].t || !p->lens_lv[j].rt || !p->lens_lv[j].srv) {
      glass_free(p);
      return 0;
    }
  }
  return 1;
}

static inline int ensure_levels(WinD3DPasses *p, int w, int h, int rt_w, int rt_h) {
  if (p->lv[0].t && p->lv_w >= w && p->lv_h >= h) return 1;
  for (int j = 0; j < 5; j++) level_release_shown(p, &p->lv[j]);
  int nw = (w + 255) & ~255;
  int nh = (h + 255) & ~255;
  if (rt_w > 0 && nw > rt_w) nw = rt_w;
  if (rt_h > 0 && nh > rt_h) nh = rt_h;
  if (nw < w) nw = w;
  if (nh < h) nh = h;
  p->lv_w = nw > p->lv_w ? nw : p->lv_w;
  p->lv_h = nh > p->lv_h ? nh : p->lv_h;
  for (int j = 0; j < 4; j++) {
    p->lv[j] = level_tex(p, j == 0 ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_R10G10B10A2_UNORM, (p->lv_w + (1 << j) - 1) >> j,
                      (p->lv_h + (1 << j) - 1) >> j);
    if (!p->lv[j].t || !p->lv[j].rt || !p->lv[j].srv) {
      glass_free(p);
      return 0;
    }
  }
  p->lv[4] = level_tex(p, DXGI_FORMAT_R10G10B10A2_UNORM, p->lv_w, p->lv_h);
  if (!p->lv[4].t || !p->lv[4].rt || !p->lv[4].srv) {
    glass_free(p);
    return 0;
  }
  return 1;
}

static inline void win_d3d_ad_forget(WinD3DSurfaceState *w) {
  if (!w) return;
  memset(w->ad_slots, 0, sizeof w->ad_slots);
  memset(w->veil_slots, 0, sizeof w->veil_slots);
  w->ad_cur_mask = 0;
  w->ad_last_time = 0.0;
  w->ad_settling = 0;
}

static inline int ensure_ad_tex(WinD3DPasses *p, WinD3DSurfaceState *w) {
  ID3D11Device *dev = p->e->dev;
  if (!w || !dev) return 0;
  if (w->ad_tex[0].t && w->ad_tex[1].t) return 1;
  for (int i = 0; i < 2; i++) {
    if (!w->ad_tex[i].t) w->ad_tex[i] = level_tex(p, DXGI_FORMAT_R8G8B8A8_UNORM, MB_ADAPTIVE_MAX, 1);
    if (!w->ad_tex[i].t) {
      // (one of the two had and not the other: neither kept, so the next call never takes the pair for whole and
      // copies from or into a texture that is not there, ad_run_updates' CopyResource)
      for (int j = 0; j < 2; j++) level_release(&w->ad_tex[j]);
      return 0;
    }
  }
  w->ad_cur = 0;
  return 1;
}

static inline int ensure_ad_peak_tex(WinD3DPasses *p, WinD3DSurfaceState *w) {
  ID3D11Device *dev = p->e->dev;
  if (!w || !dev) return 0;
  if (w->ad_peak_tex.t) return 1;
  w->ad_peak_tex = level_tex(p, DXGI_FORMAT_R8G8B8A8_UNORM, MB_AD_PEAK_W, MB_ADAPTIVE_MAX);
  return w->ad_peak_tex.t != NULL;
}

static inline void ad_fill_gu(WinD3DPasses *p, WinD3DSurfaceState *w) {
  if (!w || p->ad_mode < 0) {
    p->gu.ad_meta[0] = 0.0f;
    p->gu.ad_meta[1] = 0.0f;
    return;
  }
  int max_active = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    if (w->ad_slots[i].active) {
      p->gu.ad_box[i][0] = w->ad_slots[i].cx;
      p->gu.ad_box[i][1] = w->ad_slots[i].cy;
      p->gu.ad_box[i][2] = w->ad_slots[i].hx;
      p->gu.ad_box[i][3] = w->ad_slots[i].hy;
      max_active = i + 1;
    } else {
      p->gu.ad_box[i][0] = -1e9f;
      p->gu.ad_box[i][1] = -1e9f;
      p->gu.ad_box[i][2] = -1e9f;
      p->gu.ad_box[i][3] = -1e9f;
    }
  }
  p->gu.ad_meta[0] = (float)max_active;
  p->gu.ad_meta[1] = (float)w->ad_cur_mask;
}

struct WinAdPend {
  int sid, is_new, is_dark, is_inverting, through;
  float cx, cy, hx, hy, tint_a;
};

static inline uint64_t fnv1a_bytes(uint64_t h, const void *p, size_t n) {
  const uint8_t *b = (const uint8_t *)p;
  for (size_t i = 0; i < n; i++) {
    h ^= (uint64_t)b[i];
    h *= 1099511628211ULL;
  }
  return h;
}

static inline int reaches(const float *f, int32_t i, int32_t run, const float g[4]);

// How far a glass's blur reaches past what it samples (points): its Gaussian's 3 sigma and 2 more (and, where dual-scale
// wide blur blends in the 1/8-scale pass, 3 sigma of the wide blur plus 8 pt for 1/8-scale tap padding).
static inline float ad_blur_reach(const float *a, float wide_blur) {
  int kind = (int)(a[5] + 0.5f);
  float raw_blur = (kind == 6 && a[7] < 0.0f) ? 0.0f : fabsf(a[7]);
  int is_clear_liq = (kind == 6 && a[7] >= -0.001f && a[7] <= 0.1f && a[11] < 0.12f);
  float blur = (is_clear_liq && a[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
  float r = 3.0f * blur + 2.0f;
  if (wide_blur > 0.0f) {
    float wr = 3.0f * wide_blur + 8.0f;
    if (wr > r) r = wr;
  }
  return r;
}

static inline int ad_collect_and_match(WinD3DPasses *p, WinD3DSurfaceState *w, const float *f, int32_t start, int32_t count, int backdrop_changed,
                                int under_missing, float wide_blur, double dt, uint64_t serial,
                                WinAdPend out[MB_ADAPTIVE_MAX]) {
  const WinD3DPassEnv *env = p->e;
  if (!w || p->ad_mode <= 0 || dt < 0.0) return 0;
  const float *a = f + (size_t)start * MB_INST;
  int kind = (int)(a[5] + 0.5f);
  if (kind != 6) return 0;
  int merged_liquid = a[23] > 0.0f;
  struct { float cx, cy, hx, hy; int is_dark; int is_inverting; float tint_a, reach; } items[MB_ADAPTIVE_MAX];
  int ni = 0;
  if (merged_liquid) {
    int is_clear = (a[7] <= 0.1f && a[11] < 0.12f);
    int is_adaptive = a[14] < -0.5f;
    if (is_adaptive && !is_clear) {
      float lum = 0.2126f * a[8] + 0.7152f * a[9] + 0.0722f * a[10];
      items[ni].cx = (p->gu.gb[0] + p->gu.gb[2]) * 0.5f;
      items[ni].cy = (p->gu.gb[1] + p->gu.gb[3]) * 0.5f;
      items[ni].hx = fmaxf((p->gu.gb[2] - p->gu.gb[0]) * 0.5f, 1.0f);
      items[ni].hy = fmaxf((p->gu.gb[3] - p->gu.gb[1]) * 0.5f, 1.0f);
      items[ni].is_dark = (a[11] >= 0.05f && lum < 0.35f) ? (a[11] > 0.42f ? 2 : 1) : 0;
      items[ni].is_inverting = (a[6] < 0.0f) ? 1 : 0;
      items[ni].tint_a = fminf(fmaxf(a[11], 0.0f), 1.0f);
      items[ni].reach = ad_blur_reach(a, wide_blur);
      ni++;
    }
  } else {
    float tid = mb_inst_tid(a);
    for (int32_t i = start; i < count && ni < MB_ADAPTIVE_MAX; i++) {
      const float *b = f + (size_t)i * MB_INST;
      if (mb_inst_tid(b) != tid) continue;
      if ((int)(b[5] + 0.5f) != 6 || b[23] > 0.0f) continue;
      int is_clear = (b[7] <= 0.1f && b[11] < 0.12f);
      int is_adaptive = b[14] < -0.5f;
      if (!is_adaptive || is_clear) continue;
      float lum = 0.2126f * b[8] + 0.7152f * b[9] + 0.0722f * b[10];
      items[ni].cx = b[0] + b[2] * 0.5f;
      items[ni].cy = b[1] + b[3] * 0.5f;
      items[ni].hx = fmaxf(b[2] * 0.5f, 1.0f);
      items[ni].hy = fmaxf(b[3] * 0.5f, 1.0f);
      items[ni].is_dark = (b[11] >= 0.05f && lum < 0.35f) ? (b[11] > 0.42f ? 2 : 1) : 0;
      items[ni].is_inverting = (b[6] < 0.0f) ? 1 : 0;
      items[ni].tint_a = fminf(fmaxf(b[11], 0.0f), 1.0f);
      items[ni].reach = ad_blur_reach(b, wide_blur);
      ni++;
    }
  }
  int cur_through = (p->gu.misc[1] > 0.5f) ? 1 : 0;
  int n_upd = 0;
  for (int k = 0; k < ni; k++) {
    int sid = -1, is_new = 0, mode_changed = 0;
    for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
      MBAdSlot *s = &w->ad_slots[i];
      if (s->active && s->seen_serial == serial && ((s->is_dark > 0) == (items[k].is_dark > 0)) &&
          hypotf(items[k].cx - s->cx, items[k].cy - s->cy) <= 2.0f) {
        sid = i;
        if (s->is_dark != items[k].is_dark || s->is_inverting != items[k].is_inverting ||
            fabsf(s->tint_a - items[k].tint_a) > 0.002f || s->through != cur_through) {
          s->is_dark = items[k].is_dark;
          s->is_inverting = items[k].is_inverting;
          s->tint_a = items[k].tint_a;
          s->through = cur_through;
          mode_changed = 1;
        }
        break;
      }
    }
    if (sid < 0) {
      float best_d = (float)MB_AD_MATCH_DIST + 1e-3f;
      for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
        MBAdSlot *s = &w->ad_slots[i];
        if (!s->active || s->seen_serial == serial || ((s->is_dark > 0) != (items[k].is_dark > 0))) continue;
        float d = hypotf(items[k].cx - s->cx, items[k].cy - s->cy);
        if (d <= best_d) { best_d = d; sid = i; }
      }
      if (sid < 0) {
        for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
          if (!w->ad_slots[i].active) { sid = i; break; }
        }
        if (sid < 0) {
          uint64_t oldest = UINT64_MAX;
          for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
            if (w->ad_slots[i].seen_serial != serial && w->ad_slots[i].seen_serial < oldest) {
              oldest = w->ad_slots[i].seen_serial;
              sid = i;
            }
          }
          if (sid < 0) sid = 0;
        }
        is_new = 1;
        memset(&w->ad_slots[sid], 0, sizeof w->ad_slots[sid]);
        w->ad_slots[sid].active = 1;
        w->ad_slots[sid].is_dark = items[k].is_dark;
        w->ad_slots[sid].is_inverting = items[k].is_inverting;
        w->ad_slots[sid].through = cur_through;
        w->ad_slots[sid].tint_a = items[k].tint_a;
      } else if (w->ad_slots[sid].is_dark != items[k].is_dark ||
                 w->ad_slots[sid].is_inverting != items[k].is_inverting ||
                 fabsf(w->ad_slots[sid].tint_a - items[k].tint_a) > 0.002f ||
                 w->ad_slots[sid].through != cur_through) {
        w->ad_slots[sid].is_dark = items[k].is_dark;
        w->ad_slots[sid].is_inverting = items[k].is_inverting;
        w->ad_slots[sid].through = cur_through;
        w->ad_slots[sid].tint_a = items[k].tint_a;
        mode_changed = 1;
      }
      w->ad_slots[sid].cx = items[k].cx;
      w->ad_slots[sid].cy = items[k].cy;
      w->ad_slots[sid].hx = items[k].hx;
      w->ad_slots[sid].hy = items[k].hy;
      w->ad_slots[sid].seen_serial = serial;
    }
    MBAdSlot *s = &w->ad_slots[sid];
    if (!is_new && !mode_changed && s->updated_serial == serial) continue;
    int item_changed = mode_changed;
    if (backdrop_changed) {
      // (what it samples: its box grown by what its glass's blur reaches, and every instance whose drawing reaches that)
      float r = items[k].reach;
      float g[4] = {s->cx - s->hx - r, s->cy - s->hy - r, s->cx + s->hx + r, s->cy + s->hy + r};
      uint64_t h = 14695981039346656037ULL;
      h = fnv1a_bytes(h, env->last_bg, sizeof env->last_bg);
      h = fnv1a_bytes(h, &env->fb_w, sizeof env->fb_w);
      h = fnv1a_bytes(h, &env->fb_h, sizeof env->fb_h);
      h = fnv1a_bytes(h, &env->vscale, sizeof env->vscale);
      int has_stream = under_missing ? 1 : 0;
      int32_t run = 0;
      for (int32_t i = 0; i < start; i++) {
        const float *b = f + (size_t)i * MB_INST;
        float tid = mb_inst_tid(b);
        if (i > 0 && tid != mb_inst_tid(f + (size_t)(i - 1) * MB_INST)) run = i;
        if (!reaches(f, i, run, g)) continue;
        if (tid > (float)MB_STREAM_TEX) has_stream = 1;
        h = fnv1a_bytes(h, b, (size_t)MB_INST * sizeof(float));
      }
      if (is_new || !s->under_valid || has_stream || h != s->under_hash) item_changed = 1;
      s->under_hash = h;
      s->under_valid = !has_stream;
    }
    int need = is_new || item_changed || s->settle_left > 0.0;
    if (need) {
      if (is_new || s->tint_a >= 0.88f) {
        s->settle_left = 0.0;
      } else if (item_changed) {
        s->settle_left = MB_AD_SETTLE_SEC;
      } else {
        s->settle_left -= dt;
        if (s->settle_left <= 0.0) s->settle_left = 0.0;
      }
      s->updated_serial = serial;
      out[n_upd++] = {sid, is_new, s->is_dark, s->is_inverting, s->through, s->cx, s->cy, s->hx, s->hy, s->tint_a};
    }
  }
  return n_upd;
}

static inline int ad_advance_cur_mask(WinD3DPasses *p, WinD3DSurfaceState *w, const float *f, int32_t start, int32_t end, const float gb[4],
                               uint64_t serial, int reset) {
  if (!w) return 0;
  uint32_t mask = reset ? 0u : w->ad_cur_mask;
  if (p->ad_mode >= 0 && start < end) {
    const float *a = f + (size_t)start * MB_INST;
    if ((int)(a[5] + 0.5f) == 6) {
      int merged_liquid = a[23] > 0.0f;
      int32_t lim = merged_liquid ? (start + 1) : end;
      for (int32_t i = start; i < lim; i++) {
        const float *b = f + (size_t)i * MB_INST;
        if ((int)(b[5] + 0.5f) != 6) continue;
        if (!merged_liquid && b[23] > 0.0f) continue;
        int is_clear = (b[7] <= 0.1f && b[11] < 0.12f);
        if (b[14] >= -0.5f || is_clear) continue;
        float lum = 0.2126f * b[8] + 0.7152f * b[9] + 0.0722f * b[10];
        int is_dark = (b[11] >= 0.05f && lum < 0.35f) ? (b[11] > 0.42f ? 2 : 1) : 0;
        float cx = merged_liquid ? (gb[0] + gb[2]) * 0.5f : (b[0] + b[2] * 0.5f);
        float cy = merged_liquid ? (gb[1] + gb[3]) * 0.5f : (b[1] + b[3] * 0.5f);
        int sid = -1;
        for (int s = 0; s < MB_ADAPTIVE_MAX; s++) {
          if (w->ad_slots[s].active && (p->ad_mode == 0 || w->ad_slots[s].seen_serial == serial) &&
              ((w->ad_slots[s].is_dark > 0) == (is_dark > 0)) &&
              hypotf(cx - w->ad_slots[s].cx, cy - w->ad_slots[s].cy) <= 2.0f) {
            sid = s;
            break;
          }
        }
        if (sid >= 0) {
          for (int q = 0; q < MB_ADAPTIVE_MAX; q++) {
            if ((mask & (1u << q)) && w->ad_slots[q].active &&
                hypotf(cx - w->ad_slots[q].cx, cy - w->ad_slots[q].cy) <= 2.0f) {
              mask &= ~(1u << q);
            }
          }
          mask |= (1u << sid);
        }
      }
    }
  }
  if (mask != w->ad_cur_mask) {
    w->ad_cur_mask = mask;
    return 1;
  }
  return 0;
}

static inline void ad_run_updates(WinD3DPasses *p, WinD3DSurfaceState *w, const WinAdPend *pend, int n_upd, double dt) {
  WinD3DCore *core = p->e->core;
  ID3D11DeviceContext *ctx = p->e->ctx;
  if (!w || n_upd <= 0 || !p->gsrv || !core->ad_ps || !core->ad_cb) return;
  if (!ensure_ad_tex(p, w)) return;
  int cur = w->ad_cur, nxt = 1 - cur;
  int has_dark = 0;
  for (int i = 0; i < n_upd; i++)
    if (pend[i].is_dark > 0) { has_dark = 1; break; }
  ID3D11ShaderResourceView *none7[7] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL};
  ctx->PSSetShaderResources(0, 7, none7);
  ctx->VSSetShaderResources(0, 7, none7);
  ctx->RSSetState(core->raster_cut);
  ctx->VSSetShader(core->pvs, NULL, 0);
  ctx->IASetInputLayout(NULL);
  ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
  ctx->PSSetConstantBuffers(0, 1, &core->ad_cb);
  ctx->PSSetSamplers(0, 1, &core->sampler);
  int peak_ok = 0;
  if (has_dark && core->ad_peak_ps && ensure_ad_peak_tex(p, w)) {
    ctx->OMSetRenderTargets(1, &w->ad_peak_tex.rt, NULL);
    D3D11_VIEWPORT pvp = {0, 0, (float)MB_AD_PEAK_W, (float)MB_ADAPTIVE_MAX, 0, 1};
    ctx->RSSetViewports(1, &pvp);
    ctx->PSSetShader(core->ad_peak_ps, NULL, 0);
    ctx->PSSetShaderResources(0, 1, &p->gsrv);
    for (int i = 0; i < n_upd; i++) {
      if (pend[i].is_dark <= 0) continue;
      D3D11_RECT sc = {0, pend[i].sid, MB_AD_PEAK_W, pend[i].sid + 1};
      ctx->RSSetScissorRects(1, &sc);
      struct { float map[4]; float uvc[4]; float box[4]; float param[4]; } u;
      memcpy(u.map, p->gu.map, sizeof u.map);
      memcpy(u.uvc, p->gu.uvc, sizeof u.uvc);
      u.box[0] = pend[i].cx; u.box[1] = pend[i].cy; u.box[2] = pend[i].hx; u.box[3] = pend[i].hy;
      u.param[0] = u.param[1] = u.param[2] = u.param[3] = 0.0f;
      ctx->UpdateSubresource(core->ad_cb, 0, NULL, &u, 0, 0);
      ctx->Draw(3, 0);
    }
    peak_ok = 1;
  }
  ctx->CopyResource(w->ad_tex[nxt].t, w->ad_tex[cur].t);
  ctx->OMSetRenderTargets(1, &w->ad_tex[nxt].rt, NULL);
  D3D11_VIEWPORT vp = {0, 0, (float)MB_ADAPTIVE_MAX, 1.0f, 0, 1};
  ctx->RSSetViewports(1, &vp);
  ctx->PSSetShader(core->ad_ps, NULL, 0);
  ID3D11ShaderResourceView *srvs[3] = {p->gsrv, w->ad_tex[cur].srv, peak_ok ? w->ad_peak_tex.srv : core->stand_srv};
  ctx->PSSetShaderResources(0, 3, srvs);
  for (int i = 0; i < n_upd; i++) {
    D3D11_RECT sc = {pend[i].sid, 0, pend[i].sid + 1, 1};
    ctx->RSSetScissorRects(1, &sc);
    struct { float map[4]; float uvc[4]; float box[4]; float param[4]; } u;
    memcpy(u.map, p->gu.map, sizeof u.map);
    memcpy(u.uvc, p->gu.uvc, sizeof u.uvc);
    u.box[0] = pend[i].cx; u.box[1] = pend[i].cy; u.box[2] = pend[i].hx; u.box[3] = pend[i].hy;
    u.param[0] = (pend[i].is_dark > 0) ? ((float)pend[i].is_dark + pend[i].tint_a) : -pend[i].tint_a;
    u.param[1] = (float)pend[i].is_new + (pend[i].through ? 2.0f : 0.0f) + (pend[i].is_inverting ? 4.0f : 0.0f);
    u.param[2] = (float)dt;
    u.param[3] = (float)pend[i].sid;
    ctx->UpdateSubresource(core->ad_cb, 0, NULL, &u, 0, 0);
    ctx->Draw(3, 0);
  }
  ctx->PSSetShaderResources(0, 3, none7);
  w->ad_cur = nxt;
}

static inline double win_d3d_ad_next_dt(WinD3DSurfaceState *w) {
  LARGE_INTEGER freq, now;
  QueryPerformanceFrequency(&freq);
  QueryPerformanceCounter(&now);
  double t = freq.QuadPart ? (double)now.QuadPart / (double)freq.QuadPart : 0.0;
  double dt = (w && w->ad_last_time > 0.0) ? (t - w->ad_last_time) : (1.0 / 60.0);
  if (w) w->ad_last_time = t;
  if (dt < 0.0) dt = 0.0;
  if (dt > 0.1) dt = 0.1;
  return dt;
}

static inline int ensure_veil_tex(WinD3DPasses *p, WinD3DSurfaceState *w) {
  ID3D11DeviceContext *ctx = p->e->ctx;
  ID3D11Device *dev = p->e->dev;
  if (!w || !dev) return 0;
  if (w->veil_tex[0].t) return 1;
  for (int i = 0; i < 2; i++) {
    w->veil_tex[i] = level_tex(p, DXGI_FORMAT_R8G8B8A8_UNORM, MB_VEIL_MAX, 1);
    if (!w->veil_tex[i].t) {
      // (one of the two had and not the other: neither kept, the words picked anew each frame till both can be had)
      for (int j = 0; j < 2; j++) {
        if (w->veil_tex[j].srv) w->veil_tex[j].srv->Release();
        if (w->veil_tex[j].rt) w->veil_tex[j].rt->Release();
        if (w->veil_tex[j].t) w->veil_tex[j].t->Release();
        w->veil_tex[j] = WinD3DLevel{};
      }
      return 0;
    }
    // (no state till a slot's pass: a = 0)
    const float none[4] = {0, 0, 0, 0};
    ctx->ClearRenderTargetView(w->veil_tex[i].rt, none);
  }
  w->veil_cur = 0;
  return 1;
}

// (each bare word's whose (slot 6, above 0) given its slot in its place, -(slot + 1), a slot new taking
// its state at once in its first pass; one given before marked seen)
static inline void veil_assign(WinD3DPasses *p, WinD3DSurfaceState *w, float *f, int32_t count, uint64_t serial) {
  WinD3DCore *core = p->e->core;
  if (!w || p->ad_mode < 0 || !core->veil_ps || !core->veil_cb) return;
  // (read only: each its slot where it has one, as the frame on screen drew it, none made, none marked seen)
  if (p->ad_mode == 0) {
    for (int32_t i = 0; i < count; i++) {
      float *a = f + (size_t)i * MB_INST;
      int kind = (int)(a[5] + 0.5f);
      if ((kind != 2 && kind != 7) || a[23] >= 0.0f || a[6] <= 0.0f) continue;
      for (int k = 0; k < MB_VEIL_MAX; k++)
        if (w->veil_slots[k].who == a[6]) {
          a[6] = -(float)(k + 1);
          break;
        }
    }
    return;
  }
  int any = 0;
  for (int32_t i = 0; i < count; i++) {
    float *a = f + (size_t)i * MB_INST;
    int kind = (int)(a[5] + 0.5f);
    if ((kind != 2 && kind != 7) || a[23] >= 0.0f || a[6] == 0.0f) continue;
    if (a[6] < 0.0f) {
      int sl = (int)(-a[6] + 0.5f) - 1;
      if (sl >= 0 && sl < MB_VEIL_MAX) w->veil_slots[sl].seen_serial = serial;
      continue;
    }
    any = 1;
    float who = a[6];
    int sl = -1;
    for (int k = 0; k < MB_VEIL_MAX; k++)
      if (w->veil_slots[k].who == who) { sl = k; break; }
    if (sl < 0) {
      uint64_t oldest = UINT64_MAX;
      for (int k = 0; k < MB_VEIL_MAX; k++) {
        if (w->veil_slots[k].who == 0.0f) { sl = k; break; }
        if (w->veil_slots[k].seen_serial != serial && w->veil_slots[k].seen_serial < oldest) {
          oldest = w->veil_slots[k].seen_serial;
          sl = k;
        }
      }
      if (sl < 0) continue;
      memset(&w->veil_slots[sl], 0, sizeof w->veil_slots[sl]);
      w->veil_slots[sl].who = who;
      w->veil_slots[sl].is_new = 1;
    }
    w->veil_slots[sl].seen_serial = serial;
    a[6] = -(float)(sl + 1);
  }
  if (any) ensure_veil_tex(p, w);
}

// The state of the bare words that come after the glass run [start, end) (till the next glass), seen through
// its capture (gsrv, as gu places it), eased by dt, each once a frame; their frames asked for while what is behind them
// moved lately (backdrop_changed) or they are new. 1 where it drew (the main state then set again).
static inline int veil_run_updates(WinD3DPasses *p, WinD3DSurfaceState *w, const float *f, int32_t start, int32_t end, int32_t count,
                            int backdrop_changed, double dt, uint64_t serial, const int *donor_of) {
  WinD3DCore *core = p->e->core;
  ID3D11DeviceContext *ctx = p->e->ctx;
  if (!w || p->ad_mode <= 0 || !p->gsrv || !core->veil_ps || !core->veil_cb || !w->veil_tex[0].t || !w->veil_tex[1].t) return 0;
  float tid = mb_inst_tid(f + (size_t)start * MB_INST);
  int ran = 0, past = 0;
  int cur = w->veil_cur, nxt = 1 - cur;
  for (int32_t i = end; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int bk = (int)(b[5] + 0.5f);
    float btid = mb_inst_tid(b);
    if ((bk == 5 || bk == 6) && btid < 0.0f && btid != tid) {
      // (past the next glass: only the words this capture serves as their donor, compute_donor_plan)
      if (!donor_of) break;
      past = 1;
      continue;
    }
    if (bk != 7 || b[23] >= 0.0f || b[6] >= 0.0f) continue;
    // (words a donor serves eased through its capture, as they are inked: not through the glass they follow, whose
    // capture leaves them out, grab_of_with_donors)
    int served = donor_of ? donor_of[i] : 0;
    if (past ? served != (int)tid : served < 0) continue;
    int sl = (int)(-b[6] + 0.5f) - 1;
    if (sl < 0 || sl >= MB_VEIL_MAX) continue;
    MBVeilSlot *v = &w->veil_slots[sl];
    if (v->updated_serial == serial) continue;
    if (!ran) {
      ID3D11ShaderResourceView *none8[8] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
      ctx->PSSetShaderResources(0, 8, none8);
      ctx->VSSetShaderResources(0, 8, none8);
      ctx->CopyResource(w->veil_tex[nxt].t, w->veil_tex[cur].t);
      ctx->OMSetRenderTargets(1, &w->veil_tex[nxt].rt, NULL);
      D3D11_VIEWPORT vp = {0, 0, (float)MB_VEIL_MAX, 1.0f, 0, 1};
      ctx->RSSetViewports(1, &vp);
      ctx->RSSetState(core->raster_cut);
      ctx->VSSetShader(core->pvs, NULL, 0);
      ctx->PSSetShader(core->veil_ps, NULL, 0);
      ctx->IASetInputLayout(NULL);
      ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
      ctx->UpdateSubresource(core->gbuf, 0, NULL, &p->gu, 0, 0);
      ID3D11Buffer *cbs[3] = {core->ubuf, core->gbuf, core->veil_cb};
      ctx->PSSetConstantBuffers(0, 3, cbs);
      ctx->PSSetShaderResources(2, 1, &p->gsrv);
      ctx->PSSetShaderResources(7, 1, &w->veil_tex[cur].srv);
      ctx->PSSetSamplers(0, 1, &core->sampler);
      ran = 1;
    }
    float cx, cy, hx, hy;
    mb_bare_text_boxf(b, &cx, &cy, &hx, &hy);
    struct { float box[4]; float ink[4]; float param[4]; } u = {
      {cx, cy, hx, hy}, {b[8], b[9], b[10], 1.0f}, {v->is_new ? 1.0f : 0.0f, (float)dt, (float)sl, (float)MB_VEIL_TAU}};
    D3D11_RECT sc = {sl, 0, sl + 1, 1};
    ctx->RSSetScissorRects(1, &sc);
    ctx->UpdateSubresource(core->veil_cb, 0, NULL, &u, 0, 0);
    ctx->Draw(3, 0);
    if (v->is_new) v->settle_left = 0.0;
    else if (backdrop_changed) v->settle_left = MB_VEIL_SETTLE_SEC;
    else v->settle_left = v->settle_left > dt ? v->settle_left - dt : 0.0;
    v->is_new = 0;
    v->updated_serial = serial;
    v->cx = cx; v->cy = cy; v->hx = hx; v->hy = hy;
  }
  if (ran) {
    ID3D11ShaderResourceView *none8[8] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 8, none8);
    w->veil_cur = nxt;
  }
  return ran;
}

// (bare adaptive words easing: their own box, told the host to draw again)
static inline void win_d3d_veil_settle_dirty(WinD3DPasses *p, WinD3DSurfaceState *w) {
  if (!w || !p->e->on_dirty) return;
  for (int k = 0; k < MB_VEIL_MAX; k++) {
    MBVeilSlot *v = &w->veil_slots[k];
    if (v->who != 0.0f && v->settle_left > 0.0)
      p->e->on_dirty(p->e->user, v->cx - v->hx - 2.0, v->cy - v->hy - 2.0, v->hx * 2.0 + 4.0, v->hy * 2.0 + 4.0);
  }
}

static inline void win_d3d_ad_finalize_frame(WinD3DSurfaceState *w, int whole_frame, uint64_t serial) {
  if (!w) return;
  int settling = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    MBAdSlot *s = &w->ad_slots[i];
    if (!s->active) continue;
    if (whole_frame && s->seen_serial != serial) {
      s->active = 0;
      s->settle_left = 0.0;
      continue;
    }
    if (s->settle_left > 0.0) settling = 1;
  }
  for (int k = 0; k < MB_VEIL_MAX; k++) {
    MBVeilSlot *v = &w->veil_slots[k];
    if (v->who == 0.0f) continue;
    if (whole_frame && v->seen_serial != serial) {
      memset(v, 0, sizeof *v);
      continue;
    }
    if (v->settle_left > 0.0) settling = 1;
  }
  w->ad_settling = settling;
}

static inline void win_d3d_passes_slots_free(WinD3DPasses *p);

static inline void win_d3d_passes_glass_free_shared(WinD3DPasses *p) {
  ID3D11DeviceContext *ctx = p->e->ctx;
  win_d3d_passes_slots_free(p);
  if (!ctx) return;
  ID3D11ShaderResourceView *none[7] = {NULL, NULL, NULL, NULL, NULL, NULL, NULL};
  ctx->PSSetShaderResources(0, 7, none);
  ctx->VSSetShaderResources(0, 7, none);
  p->gsrv = NULL;
  for (int j = 0; j < 5; j++) level_release(&p->lv[j]);
  p->lv_w = p->lv_h = 0;
  for (int j = 0; j < 4; j++) level_release(&p->lens_lv[j]);
  p->lens_w = p->lens_h = 0;
}


static inline void win_d3d_passes_blur_layers_release(WinD3DPasses *p) {
  ID3D11DeviceContext *ctx = p->e->ctx;
  if (ctx) {
    ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 3, none);
    ctx->VSSetShaderResources(0, 3, none);
  }
  for (int j = 0; j < MB_BLUR_LAYERS; j++) {
    if (p->bl_lv[j].srv) p->bl_lv[j].srv->Release();
    if (p->bl_lv[j].rt) p->bl_lv[j].rt->Release();
    if (p->bl_lv[j].t) p->bl_lv[j].t->Release();
    p->bl_lv[j] = WinD3DLevel{};
  }
  p->bl_w = p->bl_h = 0;
  for (int j = 0; j < 5; j++) level_release_shown(p, &p->bl_py[j]);
  p->bl_py_w = p->bl_py_h = 0;
}

// The blur pyramid alone let go of (bl_py), the layers (bl_lv) kept: a POP_BLUR_LAYER whose pyramid cannot be had
// (VRAM out) still has the layers under it on the stack (their targets the outer layers draw back into, L.prev_rtv).
static inline void blur_py_release(WinD3DPasses *p) {
  ID3D11DeviceContext *ctx = p->e->ctx;
  if (ctx) {
    ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 3, none);
    ctx->VSSetShaderResources(0, 3, none);
  }
  for (int j = 0; j < 5; j++) level_release_shown(p, &p->bl_py[j]);
  p->bl_py_w = p->bl_py_h = 0;
}

static inline int ensure_blur_layer(WinD3DPasses *p, int depth, int tw, int th) {
  ID3D11Device *dev = p->e->dev;
  if (!dev || depth < 0 || depth >= MB_BLUR_LAYERS || tw <= 0 || th <= 0) return 0;
  int win_resizing = p->e->resizing;
  int need_realloc = win_resizing ? (p->bl_w < tw || p->bl_h < th) : (p->bl_w != tw || p->bl_h != th);
  if (need_realloc) {
    for (int j = 0; j < MB_BLUR_LAYERS; j++) {
      if (p->bl_lv[j].srv) p->bl_lv[j].srv->Release();
      if (p->bl_lv[j].rt) p->bl_lv[j].rt->Release();
      if (p->bl_lv[j].t) p->bl_lv[j].t->Release();
      p->bl_lv[j] = WinD3DLevel{};
    }
    if (win_resizing) {
      int nw = tw > p->bl_w ? ((tw + 255) & ~255) : p->bl_w;
      int nh = th > p->bl_h ? ((th + 255) & ~255) : p->bl_h;
      if (nw > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) nw = tw;
      if (nh > D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION) nh = th;
      p->bl_w = nw;
      p->bl_h = nh;
    } else {
      p->bl_w = tw;
      p->bl_h = th;
    }
  }
  if (!p->bl_lv[depth].t) {
    p->bl_lv[depth] = level_tex(p, DXGI_FORMAT_B8G8R8A8_UNORM, p->bl_w, p->bl_h);
    if (!p->bl_lv[depth].t || !p->bl_lv[depth].rt || !p->bl_lv[depth].srv) {
      p->bl_lv[depth] = WinD3DLevel{};
      return 0;
    }
  }
  return 1;
}

static inline int ensure_blur_py(WinD3DPasses *p, int w, int h) {
  ID3D11Device *dev = p->e->dev;
  if (!dev || w <= 0 || h <= 0) return 0;
  if (p->bl_py[0].t && p->bl_py_w >= w && p->bl_py_h >= h) return 1;
  int was_w = p->bl_py_w, was_h = p->bl_py_h;
  for (int j = 0; j < 5; j++) level_release_shown(p, &p->bl_py[j]);
  p->bl_py_w = w > was_w ? w : was_w;
  p->bl_py_h = h > was_h ? h : was_h;
  for (int j = 0; j < 4; j++) {
    p->bl_py[j] = level_tex(p, DXGI_FORMAT_B8G8R8A8_UNORM, (p->bl_py_w + (1 << j) - 1) >> j,
                         (p->bl_py_h + (1 << j) - 1) >> j);
    if (!p->bl_py[j].t || !p->bl_py[j].rt || !p->bl_py[j].srv) {
      blur_py_release(p);
      return 0;
    }
  }
  p->bl_py[4] = level_tex(p, DXGI_FORMAT_B8G8R8A8_UNORM, p->bl_py_w, p->bl_py_h);
  if (!p->bl_py[4].t || !p->bl_py[4].rt || !p->bl_py[4].srv) {
    blur_py_release(p);
    return 0;
  }
  return 1;
}

static inline int ensure_bl_comp_vbuf(WinD3DPasses *p) {
  ID3D11Device *dev = p->e->dev;
  if (p->bl_comp_vbuf) return 1;
  if (!dev) return 0;
  D3D11_BUFFER_DESC bd = {(UINT)(MB_INST * sizeof(float)), D3D11_USAGE_DYNAMIC,
                          D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
  HRESULT hr = dev->CreateBuffer(&bd, NULL, &p->bl_comp_vbuf);
  if (FAILED(hr) || !p->bl_comp_vbuf) {
    p->bl_comp_vbuf = NULL;
    p->encode_degraded = 1;
    pass_device_lost(p, hr);
    return 0;
  }
  return 1;
}


static inline void post_pass(WinD3DPasses *p, WinD3DLevel *src, int sw, int sh, WinD3DLevel *dst, int w, int h, int mode, float sg, float dx, float dy) {
  WinD3DCore *core = p->e->core;
  ID3D11DeviceContext *ctx = p->e->ctx;
  ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
  ctx->PSSetShaderResources(0, 3, none);
  ctx->VSSetShaderResources(0, 3, none);
  ctx->OMSetRenderTargets(1, &dst->rt, NULL);
  D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
  ctx->RSSetViewports(1, &vp);
  struct { float a[4], b[4]; MBContained edge; } u = {
    {1.0f / src->w, 1.0f / src->h, (float)mode, sg}, {(sw - 0.5f) / src->w, (sh - 0.5f) / src->h, dx, dy}, p->post_edge};
  ctx->UpdateSubresource(core->pbuf, 0, NULL, &u, 0, 0);
  ctx->PSSetConstantBuffers(0, 1, &core->pbuf);
  ctx->PSSetShaderResources(0, 1, &src->srv);
  ctx->Draw(3, 0);
}


static inline float win_glass_reach_of(const float *b) {
  int kind = (int)(b[5] + 0.5f);
  int is_contained = (kind == 5 && b[7] < 0.0f);
  int is_progressive = (kind == 5 && b[22] < -0.5f);
  if (is_contained || is_progressive) return 0.0f;
  float raw_blur = (kind == 6 && b[7] < 0.0f) ? 0.0f : fabsf(b[7]);
  int is_clear_liq = (kind == 6 && b[7] >= -0.001f && b[7] <= 0.1f && b[11] < 0.12f);
  float blur_r = (is_clear_liq && b[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
  float clear_refract_scale = (kind == 6 && fabsf(b[7]) < 0.01f && b[11] > 0.005f && b[11] < 0.31f) ? 2.20f : 1.0f;
  return 3.0f * blur_r + (kind == 6 ? b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) : 0.0f) + 2.0f;
}


// what the run [start, end) of glass sees (frosted glass of the same capture further on, glass.pion shares_capture,
// too): into m, from a target pw × ph; 0 when none of it shows. Nothing drawn.
static inline int grab_of_with_donors(WinD3DPasses *p, WinD3DGrab *m, const float *f, int32_t start, int32_t end, int32_t count, int pw, int ph,
                               const int *donor_of, int clear_surface) {
  const WinD3DPassEnv *env = p->e;
  WinD3DCore *core = p->e->core;
  memset(m, 0, sizeof *m);
  GU *g = &m->g;
  const float *a = f + start * MB_INST;
  // For frosted glass (kind 5), negative slot 7 is contained; for liquid glass (kind 6), negative slot 7 encodes clear-lens zoom.
  int kind = (int)(a[5] + 0.5f);
  float capture_tid = mb_inst_tid(a);
  int is_contained = (kind == 5 && a[7] < 0.0f);
  int is_progressive = (kind == 5 && a[22] < -0.5f);
  float raw_blur = (kind == 6 && a[7] < 0.0f) ? 0.0f : fabsf(a[7]);
  int is_clear_liq = (kind == 6 && a[7] >= -0.001f && a[7] <= 0.1f && a[11] < 0.12f);
  float col_ch = fmaxf(fmaxf(a[8], a[9]), a[10]) - fminf(fminf(a[8], a[9]), a[10]);
  float blur_r = (is_clear_liq && a[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
  float g_lo = fminf(fmaxf((a[11] - 0.02f) / 0.085f, 0.0f), 1.0f);
  g_lo = g_lo * g_lo * (3.0f - 2.0f * g_lo);
  float g_neu = fminf(fmaxf((a[11] - 0.405f) / 0.095f, 0.0f), 1.0f);
  g_neu = 1.0f - g_neu * g_neu * (3.0f - 2.0f * g_neu);
  float g_ch = fminf(fmaxf((col_ch - 0.08f) / 0.08f, 0.0f), 1.0f);
  g_ch = g_ch * g_ch * (3.0f - 2.0f * g_ch);
  float g_ta = fminf(fmaxf((a[11] - 0.72f) / 0.08f, 0.0f), 1.0f);
  g_ta = 1.0f - g_ta * g_ta * (3.0f - 2.0f * g_ta);
  float dual_b = fminf(fmaxf((blur_r - 0.2f) / 0.7f, 0.0f), 1.0f);
  dual_b = dual_b * dual_b * (3.0f - 2.0f * dual_b);
  float dual_hi = fminf(fmaxf((blur_r - 3.5f) / 1.0f, 0.0f), 1.0f);
  dual_hi = 1.0f - dual_hi * dual_hi * (3.0f - 2.0f * dual_hi);
  float dual_sz = fminf(fmaxf((fminf(a[2], a[3]) - 16.0f) / 12.0f, 0.0f), 1.0f);
  dual_sz = dual_sz * dual_sz * (3.0f - 2.0f * dual_sz);
  float min_dim = fminf(a[2], a[3]);
  float tall_t = fminf(fmaxf((min_dim - 44.0f) / 18.0f, 0.0f), 1.0f);
  tall_t = tall_t * tall_t * (3.0f - 2.0f * tall_t);
  float dual_base = 0.68f + 0.18f * tall_t;
  float dual_w = (kind == 6 && !is_clear_liq) ? (dual_base * dual_b * dual_hi * dual_sz * g_lo * fmaxf(g_neu, g_ch * g_ta)) : 0.0f;
  int is_dual = (dual_w > 0.005f);
  float dual_wsp = is_dual ? 14.0f : 0.0f;
  int merged_liquid = (kind == 6 && a[23] > 0.0f);
  int unmerged_liquid = (kind == 6 && !merged_liquid);
  float clear_refract_scale = (kind == 6 && fabsf(a[7]) < 0.01f && a[11] > 0.005f && a[11] < 0.31f) ? 2.20f : 1.0f;
  float margin = win_glass_reach_of(a);
  float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
  int n = 0;
  for (int32_t i = start; i < end; i++) {
    const float *b = f + i * MB_INST;
    float bx0 = b[0] > b[16] ? b[0] : b[16], by0 = b[1] > b[17] ? b[1] : b[17];
    float bx1 = b[0] + b[2] < b[18] ? b[0] + b[2] : b[18], by1 = b[1] + b[3] < b[19] ? b[1] + b[3] : b[19];
    if (kind == 6) {
      float m23 = fmaxf(unmerged_liquid ? b[23] : a[23], 0.0f) + ((unmerged_liquid && b[23] <= -2.5f) ? 13.0f : ((unmerged_liquid && b[23] < -0.5f) ? 8.0f : 0.0f));
      bx0 = b[0] - m23; by0 = b[1] - m23; bx1 = b[0] + b[2] + m23; by1 = b[1] + b[3] + m23;
      if (merged_liquid && n < 8) {
        for (int k = 0; k < 4; k++) g->shape[n][k] = b[k];
        if (fmaxf(fmaxf(fabsf(b[36]), fabsf(b[37])), fmaxf(fabsf(b[38]), fabsf(b[39]))) > 0.0f) {
          for (int k = 0; k < 4; k++) g->rad[n][k] = b[36 + k];
        } else {
          for (int k = 0; k < 4; k++) g->rad[n][k] = b[4];
        }
        n++;
      }
      if (unmerged_liquid) {
        float bm = 3.0f * blur_r + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + 2.0f;
        if (bm > margin) margin = bm;
      }
    } else if (kind == 5 && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f) {
      float tp = (b[23] <= -2.5f) ? 13.0f : 8.0f;
      bx0 = (b[0] - tp) > b[16] ? (b[0] - tp) : b[16];
      by0 = (b[1] - tp) > b[17] ? (b[1] - tp) : b[17];
      bx1 = (b[0] + b[2] + tp) < b[18] ? (b[0] + b[2] + tp) : b[18];
      by1 = (b[1] + b[3] + tp) < b[19] ? (b[1] + b[3] + tp) : b[19];
    }
    if (bx0 < x0) x0 = bx0;
    if (by0 < y0) y0 = by0;
    if (bx1 > x1) x1 = bx1;
    if (by1 > y1) y1 = by1;
  }
  for (int32_t i = end; (kind == 5 || unmerged_liquid) && i < count; i++) {
    const float *b = f + i * MB_INST;
    if (mb_inst_tid(b) != capture_tid) continue;
    float bx0, by0, bx1, by1;
    if (unmerged_liquid) {
      float m23 = fmaxf(b[23], 0.0f) + (b[23] <= -2.5f ? 13.0f : (b[23] < -0.5f ? 8.0f : 0.0f));
      bx0 = b[0] - m23; by0 = b[1] - m23; bx1 = b[0] + b[2] + m23; by1 = b[1] + b[3] + m23;
      {
        float bm = 3.0f * blur_r + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + 2.0f;
        if (bm > margin) margin = bm;
      }
    } else {
      float t5 = (b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f) ? (b[23] <= -2.5f ? 13.0f : 8.0f) : 0.0f;
      bx0 = (b[0] - t5) > b[16] ? (b[0] - t5) : b[16]; by0 = (b[1] - t5) > b[17] ? (b[1] - t5) : b[17];
      bx1 = (b[0] + b[2] + t5) < b[18] ? (b[0] + b[2] + t5) : b[18]; by1 = (b[1] + b[3] + t5) < b[19] ? (b[1] + b[3] + t5) : b[19];
    }
    if (bx0 < x0) x0 = bx0;
    if (by0 < y0) y0 = by0;
    if (bx1 > x1) x1 = bx1;
    if (by1 > y1) y1 = by1;
  }
  // (what bare adaptive words after it sample, behind their whole box (glass_damage.h mb_bare_text_box): in the capture
  // too, not clamped to its edge; but those a donor's capture serves, compute_donor_plan)
  float cap_x0 = x0, cap_y0 = y0, cap_x1 = x1, cap_y1 = y1;
  // (a progressive blur's capture past the edges it fades at, its halo's, from its own box before the bare words below
  // widen it, as glass_damage.h does: mb_prog_capture_reach)
  if (is_progressive) {
    double rx0 = cap_x0, ry0 = cap_y0, rx1 = cap_x1, ry1 = cap_y1;
    mb_prog_capture_reach(a, blur_r, &rx0, &ry0, &rx1, &ry1);
    cap_x0 = (float)rx0; cap_y0 = (float)ry0; cap_x1 = (float)rx1; cap_y1 = (float)ry1;
  }
  for (int32_t i = end; i < count; ) {
    const float *b = f + i * MB_INST;
    int bk = (int)(b[5] + 0.5f);
    if (bk == 8) {
      int32_t child_n = (int32_t)(b[12] + 0.5f);
      if (child_n < 0) child_n = 0;
      if (i + 1 + child_n > count) child_n = count - i - 1;
      i += 1 + child_n;
      continue;
    }
    float btid = mb_inst_tid(b);
    if ((bk == 5 || bk == 6) && btid < 0.0f && btid != capture_tid) break;
    if ((bk == 2 || bk == 7 || bk == 10 || bk == 11 || bk == 18) && b[23] < 0.0f && (!donor_of || donor_of[i] >= 0)) {
      float cx, cy, hx, hy;
      if (bk == 2 || bk == 7) {
        mb_bare_text_boxf(b, &cx, &cy, &hx, &hy);
      } else if (bk == 10) {
        cx = b[0] + b[2] * 0.5f; cy = b[1] + b[3] * 0.5f;
        hx = hy = fmaxf(-b[23] * 0.5f, 1.0f);
      } else {
        cx = b[0] + b[2] * 0.5f + b[6]; cy = b[1] + b[3] * 0.5f + b[7];
        hx = hy = fmaxf(-b[23] * 0.5f, 1.0f);
      }
      if (cx - hx < cap_x0) cap_x0 = cx - hx;
      if (cy - hy < cap_y0) cap_y0 = cy - hy;
      if (cx + hx > cap_x1) cap_x1 = cx + hx;
      if (cy + hy > cap_y1) cap_y1 = cy + hy;
    }
    i++;
  }
  g->misc[0] = (float)n;
  float through_hole = ((kind == 6 || is_progressive) && clear_surface) ? 1.0f : 0.0f;
  if (kind == 5 || kind == 6) {
    float gx0 = cap_x0 - margin, gy0 = cap_y0 - margin, gx1 = cap_x1 + margin, gy1 = cap_y1 + margin;
    for (int32_t hi = 0; hi < start; hi++) {
      const float *hb = f + (size_t)hi * MB_INST;
      if ((int)(hb[5] + 0.5f) != 9) continue;
      float hx0 = fmaxf(hb[0], hb[16]), hy0 = fmaxf(hb[1], hb[17]);
      float hx1 = fminf(hb[0] + hb[2], hb[18]), hy1 = fminf(hb[1] + hb[3], hb[19]);
      if (!(hx1 > hx0 && hy1 > hy0 && hx0 < gx1 && gx0 < hx1 && hy0 < gy1 && gy0 < hy1)) continue;
      float view_tid = mb_inst_tid(hb);
      int32_t vid = (view_tid > (float)MB_VIEW_TEX && view_tid < (float)MB_LAYER_TEX) ? (int32_t)view_tid - MB_VIEW_TEX : 0;
      int sid = (vid > 0 && p->e->view_stream_of) ? p->e->view_stream_of(p->e->user, vid) : 0;
      int has_srv = (sid > 0 && pass_srv(p, MB_STREAM_TEX + sid) != NULL) ? 1 : 0;
      if (core->under_ps && core->blend_under && has_srv && m->stream_hole_n < MB_GRAB_STREAMS) {
        GrabStreamHole *sh = &m->stream_holes[m->stream_hole_n++];
        sh->sid = sid;
        sh->rect[0] = hb[0]; sh->rect[1] = hb[1]; sh->rect[2] = hb[2]; sh->rect[3] = hb[3];
        sh->clip[0] = hx0; sh->clip[1] = hy0; sh->clip[2] = hx1; sh->clip[3] = hy1;
        for (int rk = 0; rk < 4; rk++) sh->rr[rk] = hb[36 + rk];
        if (hb[14] > 0.0f || hb[15] > 0.0f) {
          sh->uv[0] = hb[12]; sh->uv[1] = hb[13]; sh->uv[2] = hb[14]; sh->uv[3] = hb[15];
        } else {
          sh->uv[0] = 0.0f; sh->uv[1] = 0.0f; sh->uv[2] = 1.0f; sh->uv[3] = 1.0f;
        }
      } else if (kind == 6 || is_progressive) {
        // (a progressive frost too: a view's hole is nothing in the canvas, and frosted opaque it is a black band)
        through_hole = 1.0f;
      }
    }
  }
  g->misc[1] = through_hole;
  g->gb[0] = x0 - 2; g->gb[1] = y0 - 2; g->gb[2] = x1 + 2; g->gb[3] = y1 + 2;
  float sc = (float)env->vscale;
  int px0 = (int)floorf((cap_x0 - margin) * sc), py0 = (int)floorf((cap_y0 - margin) * sc);
  int px1 = (int)ceilf((cap_x1 + margin) * sc), py1 = (int)ceilf((cap_y1 + margin) * sc);
  if (px0 < 0) px0 = 0;
  if (py0 < 0) py0 = 0;
  if (px1 > pw) px1 = pw;
  if (py1 > ph) py1 = ph;
  if (px1 <= px0 || py1 <= py0 || x1 <= x0 || y1 <= y0) return 0;
  int w = px1 - px0, h = py1 - py0;
  int vis_x = 0, vis_y = 0, vis_w = w, vis_h = h;
  if (is_progressive) {
    int vx0 = (int)floorf(x0 * sc) - px0 - 2;
    int vy0 = (int)floorf(y0 * sc) - py0 - 2;
    int vx1 = (int)ceilf(x1 * sc) - px0 + 2;
    int vy1 = (int)ceilf(y1 * sc) - py0 + 2;
    if (vx0 < 0) vx0 = 0;
    if (vy0 < 0) vy0 = 0;
    if (vx1 > w) vx1 = w;
    if (vy1 > h) vy1 = h;
    if (vx1 <= vx0) { vx0 = 0; vx1 = w; }
    if (vy1 <= vy0) { vy0 = 0; vy1 = h; }
    vis_x = vx0; vis_y = vy0; vis_w = vx1 - vx0; vis_h = vy1 - vy0;
  }
  // (a progressive blur cut round contained too, its box its capture's: contained.h)
  const float cap_box[4] = {cap_x0, cap_y0, cap_x1, cap_y1};
  int contained = (is_contained || is_progressive) ? mb_contained_make_in(&m->edge, a, px0 / sc, py0 / sc, 1.0f / sc, 1.0f / sc, cap_box) : 0;
  float sharp_fade = fminf(fmaxf((blur_r - 1.5f) / 1.5f, 0.0f), 1.0f);
  sharp_fade = sharp_fade * sharp_fade * (3.0f - 2.0f * sharp_fade);
  float crisp = fminf(dual_w / 0.10f, 1.0f);
  float sp = blur_r * (1.0f - crisp * (1.0f - sharp_fade)) * sc;
  int k = 0;
  if (sp >= 2.4f) k = 1;
  while (k < 3 && sp / (float)(1 << (k + 1)) >= 2.0f) k++;
  if (is_dual && k == 0 && sc >= 2.0f) k = 1;
  if (is_progressive && k == 0 && sp > 0.5f) k = 1;
  if (is_progressive && sp >= 2.5f && k < 2) k = 2;
  if (k >= 3) { is_dual = 0; dual_w = 0.0f; dual_wsp = 0.0f; }
  int lw[4] = {w}, lh[4] = {h};
  for (int j = 1; j <= 3; j++) {
    lw[j] = (lw[j - 1] + 1) / 2;
    lh[j] = (lh[j - 1] + 1) / 2;
  }
  float sk_f = sp / (float)(1 << k);
  float pre_f = k > 0 ? 0.75f * (1.0f - powf(0.25f, (float)k)) / 3.0f + 1.0f / 6.0f : 0.0f;
  float sg_f = sqrtf(sk_f * sk_f - pre_f > 0 ? sk_f * sk_f - pre_f : 0);
  int prog = core->prog_ps != NULL;
  int dual_fused_v = 0;
  if (is_dual && prog) dual_fused_v = (sg_f > (k > 0 ? 0.55f : 0.3f));
  int sk = (is_progressive && prog) ? 0 : k;
  m->px0 = px0; m->py0 = py0; m->w = w; m->h = h;
  m->k = k; m->sk = sk; m->lw_sk = lw[sk]; m->lh_sk = lh[sk];
  m->use_l4 = (is_progressive && prog) || (is_dual && prog && !dual_fused_v) || (contained && k == 0);
  m->contained = contained; m->progressive = is_progressive; m->dual = is_dual; m->dual_fused_v = dual_fused_v;
  m->prog = prog;
  m->vis_x = vis_x; m->vis_y = vis_y; m->vis_w = vis_w; m->vis_h = vis_h;
  m->sp = sp; m->sg_f = sg_f; m->dual_w = dual_w; m->dual_wsp = dual_wsp;
  if (is_progressive) {
    if (a[22] < -1.5f) {
      float p1 = floorf(a[21] + 0.5f);
      float h1 = floorf(p1 / 2048.0f);
      float p2 = floorf(a[23] + 0.5f);
      float h2 = floorf(p2 / 2048.0f);
      m->prog_ease_on = 1;
      m->prog_ease[0] = h1 / 2047.0f;
      m->prog_ease[1] = (p1 - h1 * 2048.0f) / 2047.0f;
      m->prog_ease[2] = h2 / 2047.0f;
      m->prog_ease[3] = (p2 - h2 * 2048.0f) / 2047.0f;
    }
    for (int i = 0; i < 4; i++) { m->pbox[i] = a[52 + i]; m->prr[i] = a[56 + i]; }
  }
  return 1;
}

// The glass's uniforms a capture says (whether it shows or not: what the instances after it are drawn with).
static inline void glass_gu(WinD3DPasses *p, const WinD3DGrab *m) {
  memcpy(p->gu.gb, m->g.gb, sizeof p->gu.gb);
  memcpy(p->gu.shape, m->g.shape, sizeof p->gu.shape);
  memcpy(p->gu.rad, m->g.rad, sizeof p->gu.rad);
  p->gu.misc[0] = m->g.misc[0];
  p->gu.misc[1] = m->g.misc[1];
  p->gu.misc[2] = cosf(p->e->light_angle);
  p->gu.misc[3] = sinf(p->e->light_angle);
}

// What the glass is drawn with: the blur of capture m as level L holds it (its top left), and where.
static inline void show_blur(WinD3DPasses *p, const WinD3DGrab *m, const WinD3DLevel *L) {
  const WinD3DPassEnv *env = p->e;
  float sc = (float)env->vscale;
  float d = (float)(1 << m->sk);
  p->gsrv = L->srv;
  p->gu.map[0] = sc / d / L->w; p->gu.map[1] = sc / d / L->h;
  p->gu.map[2] = -(float)m->px0 / d / L->w; p->gu.map[3] = -(float)m->py0 / d / L->h;
  if (m->progressive && m->prog) {
    p->gu.uvc[0] = ((float)m->vis_x + 0.5f) / L->w; p->gu.uvc[1] = ((float)m->vis_y + 0.5f) / L->h;
    p->gu.uvc[2] = ((float)(m->vis_x + m->vis_w) - 0.5f) / L->w; p->gu.uvc[3] = ((float)(m->vis_y + m->vis_h) - 0.5f) / L->h;
  } else {
    p->gu.uvc[0] = 0.5f / L->w; p->gu.uvc[1] = 0.5f / L->h;
    p->gu.uvc[2] = (m->lw_sk - 0.5f) / L->w; p->gu.uvc[3] = (m->lh_sk - 0.5f) / L->h;
  }
}

static inline void main_state(WinD3DPasses *p, ID3D11RenderTargetView *target, int pw, int ph);

// Draw capture-only streams into the blur input. The viewport keeps their original
// scene coordinates, UVs and clips while addressing this capture's slice of the canvas.
static inline void draw_capture_streams(WinD3DPasses *p, const float *f, int first, int end, const WinD3DGrab *m, int pw, int ph) {
  const WinD3DPassEnv *env = p->e;
  WinD3DCore *core = p->e->core;
  ID3D11DeviceContext *ctx = p->e->ctx;
  main_state(p, p->lv[0].rt, pw, ph);
  const float sc = (float)env->vscale;
  D3D11_VIEWPORT vp = {0, 0, (float)m->w, (float)m->h, 0, 1};
  struct { float vp[2], scale, inv_atlas, origin[2], padding[2], blur_layer, gamut_flags, inv_atlas_y, pad; } u = {
    {(float)m->w / sc, (float)m->h / sc}, sc, pass_inv_atlas(env),
    {(float)m->px0 / sc, (float)m->py0 / sc}, {(float)env->atlas_side, env->text_tuning}, 0.0f, 0.0f, pass_inv_atlas_y(env), 0.0f};
  ctx->UpdateSubresource(core->ubuf, 0, NULL, &u, 0, 0);
  D3D11_RECT slice = {0, 0, m->w, m->h};
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(core->raster_cut);
  ctx->RSSetScissorRects(1, &slice);
  for (int i = first; i < end; ++i) {
    const float *b = f + (size_t)i * MB_INST;
    int tex = (int)mb_inst_tid(b);
    if (!is_backdrop_stream(p, (int)(b[5] + 0.5f), tex)) continue;
    ID3D11ShaderResourceView *srv = pass_srv(p, tex);
    if (!srv) continue;
    ctx->PSSetShaderResources(1, 1, &srv);
    ctx->PSSetShader(win_d3d_core_kind_ps(core, (int)(b[5] + 0.5f)), NULL, 0);
    ctx->DrawInstanced(6, 1, 0, (UINT)i);
  }
  ID3D11ShaderResourceView *none = NULL;
  ctx->PSSetShaderResources(1, 1, &none);
  ctx->OMSetRenderTargets(0, NULL, NULL);
  u.vp[0] = (float)env->vw; u.vp[1] = (float)env->vh;
  u.origin[0] = u.origin[1] = 0;
  ctx->UpdateSubresource(core->ubuf, 0, NULL, &u, 0, 0);
}

// Copy the target, composite stream inputs and blur the result in private GPU textures.
static inline WinD3DLevel *blur_grab(WinD3DPasses *p, ID3D11RenderTargetView *target, const WinD3DGrab *m, int pw, int ph,
                        const float *f, int first_stream, int end_stream) {
  const WinD3DPassEnv *env = p->e;
  WinD3DCore *core = p->e->core;
  ID3D11DeviceContext *ctx = p->e->ctx;
  p->glass_blurs++;
  int px0 = m->px0, py0 = m->py0, w = m->w, h = m->h, k = m->k;
  float sc = (float)env->vscale;
  if (m->progressive && m->g.misc[1] > 0.5f && !m->prog) return NULL;
  if (!ensure_levels(p, w, h, pw, ph)) return NULL;
  int use_rgba8_py = (m->progressive && m->prog && m->g.misc[1] > 0.5f);
  if (use_rgba8_py && !ensure_blur_py(p, w, h)) return NULL;
  ID3D11Resource *res = NULL;
  target->GetResource(&res);
  if (!res) return NULL;
  D3D11_BOX box = {(UINT)px0, (UINT)py0, 0, (UINT)(px0 + w), (UINT)(py0 + h), 1};
  ctx->CopySubresourceRegion(p->lv[0].t, 0, 0, 0, 0, res, 0, &box);
  res->Release();
  if (m->stream_hole_n > 0 && core->under_ps && core->blend_under) {
    ID3D11ShaderResourceView *ssrvs[MB_GRAB_STREAMS] = {};
    for (int si = 0; si < m->stream_hole_n; si++) {
      ssrvs[si] = pass_srv(p, MB_STREAM_TEX + m->stream_holes[si].sid);
    }
    ID3D11ShaderResourceView *none3[3] = {NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 3, none3);
    ctx->VSSetShaderResources(0, 3, none3);
    ctx->OMSetRenderTargets(1, &p->lv[0].rt, NULL);
    D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->VSSetShader(core->pvs, NULL, 0);
    ctx->PSSetShader(core->under_ps, NULL, 0);
    ctx->IASetInputLayout(NULL);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->OMSetBlendState(core->blend_under, NULL, 0xffffffff);
    ctx->RSSetState(core->raster_cut);
    ctx->PSSetSamplers(0, 1, &core->sampler);
    for (int si = m->stream_hole_n - 1; si >= 0; si--) {
      if (!ssrvs[si]) continue;
      const GrabStreamHole *sh = &m->stream_holes[si];
      int sx0 = (int)floorf(sh->clip[0] * sc) - px0;
      int sy0 = (int)floorf(sh->clip[1] * sc) - py0;
      int sx1 = (int)ceilf(sh->clip[2] * sc) - px0;
      int sy1 = (int)ceilf(sh->clip[3] * sc) - py0;
      if (sx0 < 0) sx0 = 0;
      if (sy0 < 0) sy0 = 0;
      if (sx1 > w) sx1 = w;
      if (sy1 > h) sy1 = h;
      if (sx1 <= sx0 || sy1 <= sy0) continue;
      struct { float a[4], b[4]; MBContained edge; } u = {};
      u.a[0] = (float)px0;
      u.a[1] = (float)py0;
      u.a[2] = sc;
      for (int rk = 0; rk < 4; rk++) {
        u.edge.map[rk] = sh->uv[rk];
        u.edge.box[rk] = sh->rect[rk];
        u.edge.rr[rk] = sh->rr[rk];
      }
      ctx->UpdateSubresource(core->pbuf, 0, NULL, &u, 0, 0);
      ctx->PSSetConstantBuffers(0, 1, &core->pbuf);
      ctx->PSSetShaderResources(0, 1, &ssrvs[si]);
      D3D11_RECT sc_r = {(LONG)sx0, (LONG)sy0, (LONG)sx1, (LONG)sy1};
      ctx->RSSetScissorRects(1, &sc_r);
      ctx->Draw(3, 0);
    }
    ctx->PSSetShaderResources(0, 1, &none3[0]);
    ctx->OMSetRenderTargets(0, NULL, NULL);
    ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
    ctx->RSSetState(core->raster);
  }
  if (first_stream >= 0) draw_capture_streams(p, f, first_stream, end_stream, m, pw, ph);
  ctx->VSSetShader(core->pvs, NULL, 0);
  ctx->PSSetShader(core->pps, NULL, 0);
  ctx->IASetInputLayout(NULL);
  ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
  // (the passes over the levels whole, not cut to the part)
  ctx->RSSetState(core->raster);
  int contained = m->contained;
  if (contained) p->post_edge = m->edge;
  int is_dual = m->dual, is_progressive = m->progressive;
  float sp = m->sp, sg_f = m->sg_f, dual_w = m->dual_w, dual_wsp = m->dual_wsp;
  int lw[4] = {w}, lh[4] = {h};
  for (int j = 1; j <= 3; j++) {
    lw[j] = (lw[j - 1] + 1) / 2;
    lh[j] = (lh[j - 1] + 1) / 2;
  }
  if (is_dual && m->prog) {
    for (int j = 1; j <= 3; j++) {
      post_pass(p, &p->lv[j - 1], lw[j - 1], lh[j - 1], &p->lv[j], lw[j], lh[j], 1, 0, 0, 0);
    }
    float wsp = (dual_wsp > 0.0f ? dual_wsp : 14.0f) * sc;
    float wsk = wsp / 8.0f;
    float wpre = 0.75f * (1.0f - 1.0f / 64.0f) / 3.0f + 1.0f / 6.0f;
    float wsg = sqrtf(fmaxf(wsk * wsk - wpre, 0.0f));
    if (wsg > 0.3f) {
      post_pass(p, &p->lv[3], lw[3], lh[3], &p->lv[4], lw[3], lh[3], 6, wsg, 1, 0);
      post_pass(p, &p->lv[4], lw[3], lh[3], &p->lv[3], lw[3], lh[3], 6, wsg, 0, 1);
    }
    int dual_fused_v = m->dual_fused_v;
    if (dual_fused_v) {
      post_pass(p, &p->lv[k], lw[k], lh[k], &p->lv[4], lw[k], lh[k], 2, sg_f, 1, 0);
    }
    memset(&p->post_edge, 0, sizeof p->post_edge);
    float d3 = (float)(1 << (3 - k));
    float tw3 = (float)p->lv[3].w, th3 = (float)p->lv[3].h;
    p->post_edge.rc[0] = ((float)lw[3] - 0.5f) / tw3;
    p->post_edge.rc[1] = ((float)lh[3] - 0.5f) / th3;
    p->post_edge.rc[2] = 1.0f - dual_w;
    p->post_edge.rc[3] = k > 0 ? 0.277f : 0.0f;
    p->post_edge.rs[0] = 1.0f / (d3 * tw3); p->post_edge.rs[1] = 1.0f / (d3 * th3);
    p->post_edge.rs[2] = 1.0f / tw3;        p->post_edge.rs[3] = 1.0f / th3;
    WinD3DLevel *src = dual_fused_v ? &p->lv[4] : &p->lv[k];
    WinD3DLevel *dst = dual_fused_v ? &p->lv[k] : &p->lv[4];
    ID3D11ShaderResourceView *none4[4] = {NULL, NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 4, none4);
    ctx->VSSetShaderResources(0, 4, none4);
    ctx->PSSetShader(core->prog_ps, NULL, 0);
    ctx->OMSetRenderTargets(1, &dst->rt, NULL);
    D3D11_VIEWPORT vp = {0, 0, (float)lw[k], (float)lh[k], 0, 1};
    ctx->RSSetViewports(1, &vp);
    struct { float a[4], b[4]; MBContained edge; } u = {
      {1.0f / src->w, 1.0f / src->h, 5.0f, dual_fused_v ? sg_f : 0.0f},
      {((float)lw[k] - 0.5f) / src->w, ((float)lh[k] - 0.5f) / src->h, 0.0f, dual_fused_v ? 1.0f : 0.0f},
      p->post_edge};
    ctx->UpdateSubresource(core->pbuf, 0, NULL, &u, 0, 0);
    ctx->PSSetConstantBuffers(0, 1, &core->pbuf);
    ID3D11ShaderResourceView *srvs[4] = {src->srv, NULL, NULL, p->lv[3].srv};
    ctx->PSSetShaderResources(0, 4, srvs);
    ctx->Draw(3, 0);
    ctx->PSSetShaderResources(0, 4, none4);
  } else if (is_progressive && m->prog) {
    WinD3DLevel *py = use_rgba8_py ? p->bl_py : p->lv;
    WinD3DLevel *lv0 = &p->lv[0];
    if (contained && core->edge_ps) {
      // (cut round, contained.h: the capture's pixels outside the cut taken from inside it first, mode 3, then back in
      // lv0, which the levels and mode 4 read; py[4] is mode 4's own. Back by a pass, not a copy: lv[4]'s format,
      // R10G10B10A2, is of another group than lv[0]'s B8G8R8A8, which CopySubresourceRegion cannot cross; a Gaussian
      // along no direction looks at the one point, the same texel, each 8-bit value back as it was)
      ctx->PSSetShader(core->edge_ps, NULL, 0);
      post_pass(p, lv0, w, h, &py[4], w, h, 3, 0, 0, 0);
      ctx->PSSetShader(core->pps, NULL, 0);
      post_pass(p, &py[4], w, h, lv0, w, h, 2, 0.25f, 0, 0);
    }
    float prev_var = 0.0f;
    for (int j = 1; j <= k; j++) {
      WinD3DLevel *src_prev = (j == 1) ? lv0 : &py[j - 1];
      post_pass(p, src_prev, lw[j - 1], lh[j - 1], &py[j], lw[j], lh[j], 1, 0, 0, 0);
      float target_px = mb_prog_level_px(sp, j, k);
      float have_var = prev_var + 0.75f * (float)(1 << (2 * j - 2));
      float need_var = fmaxf(target_px * target_px - have_var, 0.0f);
      float sg_j = sqrtf(need_var) / (float)(1 << j);
      if (sg_j > 0.3f) {
        post_pass(p, &py[j], lw[j], lh[j], &py[4], lw[j], lh[j], 2, sg_j, 1, 0);
        post_pass(p, &py[4], lw[j], lh[j], &py[j], lw[j], lh[j], 2, sg_j, 0, 1);
      }
      prev_var = fmaxf(have_var, target_px * target_px);
    }
    memset(&p->post_edge, 0, sizeof p->post_edge);
    p->post_edge.map[0] = (float)px0 / sc; p->post_edge.map[1] = (float)py0 / sc;
    p->post_edge.map[2] = 1.0f / sc; p->post_edge.map[3] = 1.0f / sc;
    for (int i = 0; i < 4; i++) { p->post_edge.box[i] = m->pbox[i]; p->post_edge.rr[i] = m->prr[i]; }
    p->post_edge.clip[0] = sp; p->post_edge.clip[1] = (float)k; p->post_edge.clip[2] = (float)m->prog_ease_on;
    for (int i = 0; i < 4; i++) p->post_edge.ors[i] = m->prog_ease[i];
    float *ms[4] = {p->post_edge.rc, p->post_edge.rs, p->post_edge.outer, p->post_edge.orc};
    for (int j = 0; j < 4; j++) {
      WinD3DLevel *lj = (j == 0) ? lv0 : &py[j];
      float dj = (float)(1 << j), tw = (float)lj->w, th = (float)lj->h;
      ms[j][0] = 1.0f / (dj * tw); ms[j][1] = 1.0f / (dj * th);
      ms[j][2] = ((float)lw[j] - 0.5f) / tw; ms[j][3] = ((float)lh[j] - 0.5f) / th;
    }
    ID3D11ShaderResourceView *none4[4] = {NULL, NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 4, none4);
    ctx->VSSetShaderResources(0, 4, none4);
    ctx->PSSetShader(core->prog_ps, NULL, 0);
    ctx->OMSetRenderTargets(1, &py[4].rt, NULL);
    D3D11_VIEWPORT vp = {0, 0, (float)w, (float)h, 0, 1};
    ctx->RSSetViewports(1, &vp);
    struct { float a[4], b[4]; MBContained edge; } u = {
      {1.0f / lv0->w, 1.0f / lv0->h, 4.0f, 0.0f}, {(w - 0.5f) / lv0->w, (h - 0.5f) / lv0->h, 0.0f, 0.0f}, p->post_edge};
    ctx->UpdateSubresource(core->pbuf, 0, NULL, &u, 0, 0);
    ctx->PSSetConstantBuffers(0, 1, &core->pbuf);
    ID3D11ShaderResourceView *srvs[4] = {lv0->srv, py[1].srv, py[2].srv, py[3].srv};
    ctx->PSSetShaderResources(0, 4, srvs);
    ctx->RSSetState(core->raster_cut);
    D3D11_RECT vsc = {m->vis_x, m->vis_y, m->vis_x + m->vis_w, m->vis_y + m->vis_h};
    ctx->RSSetScissorRects(1, &vsc);
    ctx->Draw(3, 0);
    ctx->RSSetState(core->raster);
    ctx->PSSetShaderResources(0, 4, none4);
    return &py[4];
  } else {
    if (contained) {
      ctx->PSSetShader(core->edge_ps, NULL, 0);
      post_pass(p, &p->lv[0], w, h, &p->lv[4], w, h, 3, 0, 0, 0);
      ctx->PSSetShader(core->pps, NULL, 0);
    }
    for (int j = 1; j <= k; j++)
      post_pass(p, j == 1 && contained ? &p->lv[4] : &p->lv[j - 1], lw[j - 1], lh[j - 1], &p->lv[j], lw[j], lh[j], 1, 0, 0, 0);
    // what is left of the deviation once the halvings' and the last look's (bilinear) spread are taken out
    if (sg_f > 0.3f) {
      WinD3DLevel *from = contained && k == 0 ? &p->lv[4] : &p->lv[k];
      WinD3DLevel *tmp = contained && k == 0 ? &p->lv[0] : &p->lv[4];
      post_pass(p, from, lw[k], lh[k], tmp, lw[k], lh[k], 2, sg_f, 1, 0);
      post_pass(p, tmp, lw[k], lh[k], from, lw[k], lh[k], 2, sg_f, 0, 1);
    }
    ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
    ctx->PSSetShaderResources(0, 3, none);
    ctx->VSSetShaderResources(0, 3, none);
  }
  return m->use_l4 ? &p->lv[4] : &p->lv[k];
}

// ---- glass slots ----
// A run of glass whose capture is what a slot's was of (the instances before it that reach into it, transitively
// through earlier glass and adaptive ink, the pieces of the frame's shapes, the ground, the atlas and images as they
// were, at the same target size and scale) is drawn with that slot's blur: no copy, no passes. A frame where something
// moved under one group of glass makes that group's blur again, the others' kept (a caret blinking in a composer over
// a chat at rest blurs nothing). Never kept: a capture with a stream or a native view's hole under
// it (its pictures change under the same instances), one inside a blur layer (its own target), one an image under it
// had no texture for yet (encode_missing). Offscreen layers (MB_LAYER_TEX + id) are kept and selectively invalidated
// per layer on write/destroy. As apple_render.m and gles_render.h keep theirs.

static inline DXGI_FORMAT level_format(const WinD3DLevel *l) {
  D3D11_TEXTURE2D_DESC td = {};
  if (l->t) l->t->GetDesc(&td);
  return td.Format;
}

static inline size_t level_bytes(const WinD3DLevel *l) { return l->t ? (size_t)l->w * (size_t)l->h * 4 : 0; }


static inline void win_d3d_passes_slots_free(WinD3DPasses *p) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    if (p->damage_pins.mask & (1u << i)) continue;
    level_release(&p->gslots[i].bt);
    free(p->gslots[i].under);
    p->gslots[i] = WinD3DGlassSlot{};
  }
  free(p->under_now);
  p->under_now = NULL;
  p->under_now_cap = p->under_now_n = 0;
}

static inline int slot_uses_tid(const WinD3DGlassSlot *s, int32_t target_tid) {
  if (!s->valid || !s->under || s->picked <= 0) return 0;
  float target = (float)target_tid;
  for (int32_t p = 0; p < s->picked; p++) {
    if (mb_inst_tid(s->under + (size_t)p * MB_INST) == target) return 1;
  }
  return 0;
}

static inline void win_d3d_passes_slots_invalidate_layer(WinD3DPasses *p, int32_t layer_id) {
  int32_t target_tid = MB_LAYER_TEX + layer_id;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    if (slot_uses_tid(&p->gslots[i], target_tid)) p->gslots[i].valid = 0;
  }
}

static inline void win_d3d_passes_slots_invalidate_all(WinD3DPasses *p) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) p->gslots[i].valid = 0;
}

// Whether instance i (its run of glass starting at `run`) draws anything in g (x0, y0, x1, y1, points): its quad as
// the vertex shader makes it (grown round its rect, liquid glass over its group's bounds, rotated when turned).
static inline int reaches(const float *f, int32_t i, int32_t run, const float g[4]) {
  const float *b = f + (size_t)i * MB_INST;
  int kind = (int)(b[5] + 0.5f);
  if (b[32] != 0.0f && kind == 6 && (b[23] > 0.0f || f[(size_t)run * MB_INST + 23] > 0.0f)) return 1;
  float e = (kind == 2 || kind == 14 || kind == 15) ? fabsf(b[7]) * 3.0f + ((kind == 2 && b[20] <= -2.5f) ? 14.0f : 2.0f) : 1.0f;
  // (liquid: its group's bounds, each shape and the first's reach round it, 2 more: grab_of; bubble tails: +9pt)
  int tail_05 = (kind == 0 || kind == 5) && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f;
  if (kind == 6) e = fmaxf(fmaxf(b[23], f[(size_t)run * MB_INST + 23]), 0.0f) + ((b[23] <= -2.5f) ? 14.0f : ((b[23] < -0.5f) ? 9.0f : 2.0f));
  else if (tail_05) e = (b[23] <= -2.5f) ? 14.0f : 9.0f;
  else if (kind == 8) e = fmaxf(b[7], 0.0f) * 3.0f + fmaxf(b[14], 0.0f) + 4.0f;
  e += 1.0f;
  float rx0 = fminf(b[0], b[0] + b[2]) - e, rx1 = fmaxf(b[0], b[0] + b[2]) + e;
  float ry0 = fminf(b[1], b[1] + b[3]) - e, ry1 = fmaxf(b[1], b[1] + b[3]) + e;
  float x0 = rx0, x1 = rx1, y0 = ry0, y1 = ry1;
  if (kind != 17 && b[32] != 0.0f) {
    float c = cosf(b[32]), s = sinf(b[32]);
    float ox = b[33], oy = b[34];
    float px[4] = {rx0, rx1, rx0, rx1};
    float py[4] = {ry0, ry0, ry1, ry1};
    x0 = x1 = ox + c * (px[0] - ox) - s * (py[0] - oy);
    y0 = y1 = oy + s * (px[0] - ox) + c * (py[0] - oy);
    for (int k = 1; k < 4; k++) {
      float ax = ox + c * (px[k] - ox) - s * (py[k] - oy);
      float ay = oy + s * (px[k] - ox) + c * (py[k] - oy);
      if (ax < x0) x0 = ax;
      if (ax > x1) x1 = ax;
      if (ay < y0) y0 = ay;
      if (ay > y1) y1 = ay;
    }
    x0 -= 1.0f; x1 += 1.0f;
    y0 -= 1.0f; y1 += 1.0f;
  }
  if (kind != 14 && kind != 15 && (kind == 17 || b[32] == 0.0f || b[35] > 0.5f)) {
    const float *cb = (kind == 6 && (b[23] > 0.0f || f[(size_t)run * MB_INST + 23] > 0.0f))
                          ? (f + (size_t)run * MB_INST)
                          : b;
    if (cb[16] > x0) x0 = cb[16];
    if (cb[17] > y0) y0 = cb[17];
    if (cb[18] < x1) x1 = cb[18];
    if (cb[19] < y1) y1 = cb[19];
    mb_inst_round_box(cb, &x0, &y0, &x1, &y1);
    if (cb[44] > 0.0f || cb[45] > 0.0f || cb[46] > 0.0f || cb[47] > 0.0f) {
      if (cb[40] - 1.0f > x0) x0 = cb[40] - 1.0f;
      if (cb[41] - 1.0f > y0) y0 = cb[41] - 1.0f;
      if (cb[42] + 1.0f < x1) x1 = cb[42] + 1.0f;
      if (cb[43] + 1.0f < y1) y1 = cb[43] + 1.0f;
    }
    if (x1 <= x0 || y1 <= y0) return 0;
  }
  return x1 > g[0] && x0 < g[2] && y1 > g[1] && y0 < g[3];
}

// What capture m of the run at start is of (under_now): every instance before start whose pixels (directly, or
// transitively through an earlier glass capture or adaptive ink sample) reach into the capture's rectangle, a lens's
// children with it, a blur layer's whole content with it, and the frame's shapes' pieces (from `pieces` on) where a
// shape is among them. 0 when a stream, a native view's hole or an offscreen layer is among them.
static const int *active_donor_of(WinD3DPasses *p);
static inline int under_take(WinD3DPasses *p, const float *f, int32_t start, int32_t count, int32_t pieces, const WinD3DGrab *m, int pw, int ph, int clear_surface) {
  const WinD3DPassEnv *env = p->e;
  float sc = (float)env->vscale;
  float dep[4] = {(float)m->px0 / sc, (float)m->py0 / sc, (float)(m->px0 + m->w) / sc,
                  (float)(m->py0 + m->h) / sc};
  const int *donor_of = active_donor_of(p);
  float seen_tids[32];
  int seen_n = 0;
  int converged = 0;
  for (int pass = 0; pass < 32; pass++) {
    int grew = 0;
    int fwd = (pass & 1) != 0;
    for (int32_t i = fwd ? 0 : start - 1; fwd ? (i < start) : (i >= 0); i += fwd ? 1 : -1) {
      const float *bi = f + (size_t)i * MB_INST;
      float tid = mb_inst_tid(bi);
      int k = (int)(bi[5] + 0.5f);
      if (k == 8) {
        int32_t cn = (int32_t)(bi[12] + 0.5f);
        if (cn < 0) cn = 0;
        if (i + 1 + cn > start) cn = start - i - 1;
        if (reaches(f, i, i, dep)) {
          for (int32_t j = i + 1; j <= i + cn; j++) {
            const float *bj = f + (size_t)j * MB_INST;
            int kj = (int)(bj[5] + 0.5f);
            int jad = kj == 7 || ((kj == 10 || kj == 11 || kj == 18) && bj[23] > 0.0f);
            if (!jad) continue;
            float ex0, ey0, ex1, ey1;
            if (kj == 7 && bj[23] < 0.0f) {
              float cx, cy, hx, hy;
              mb_bare_text_boxf(bj, &cx, &cy, &hx, &hy);
              ex0 = cx - hx; ey0 = cy - hy; ex1 = cx + hx; ey1 = cy + hy;
            } else {
              float rad = bj[23] + 4.0f;
              ex0 = bj[21] - rad; ey0 = bj[22] - rad; ex1 = bj[21] + rad; ey1 = bj[22] + rad;
            }
            if (ex0 < dep[0]) { dep[0] = ex0; grew = 1; }
            if (ey0 < dep[1]) { dep[1] = ey0; grew = 1; }
            if (ex1 > dep[2]) { dep[2] = ex1; grew = 1; }
            if (ey1 > dep[3]) { dep[3] = ey1; grew = 1; }
          }
        }
        continue;
      }
      int is_glass = tid < 0.0f;
      int is_ad = k == 7 || ((k == 10 || k == 11 || k == 18) && bi[23] > 0.0f);
      if (!is_glass && !is_ad) continue;
      int32_t run = i;
      if (is_glass) {
        while (run > 0 && mb_inst_tid(f + (size_t)(run - 1) * MB_INST) == tid) run--;
      }
      if (!reaches(f, i, run, dep)) continue;
      if (is_glass) {
        int already = 0;
        for (int s = 0; s < seen_n; s++) {
          if (seen_tids[s] == tid) { already = 1; break; }
        }
        if (already) continue;
        if (seen_n >= 32) return 0;
        seen_tids[seen_n++] = tid;
        int32_t first_i = run;
        for (int32_t j = 0; j < run; j++) {
          if (mb_inst_tid(f + (size_t)j * MB_INST) == tid) { first_i = j; break; }
        }
        int32_t run_end = first_i + 1;
        while (run_end < count && mb_inst_tid(f + (size_t)run_end * MB_INST) == tid) {
          int ek = (int)(f[(size_t)run_end * MB_INST + 5] + 0.5f);
          if (ek == 8 || ek == 14 || ek == 15) break;
          run_end++;
        }
        WinD3DGrab gm;
        if (grab_of_with_donors(p, &gm, f, first_i, run_end, count, pw, ph, donor_of, clear_surface)) {
          float ex0 = (float)gm.px0 / sc, ey0 = (float)gm.py0 / sc;
          float ex1 = (float)(gm.px0 + gm.w) / sc, ey1 = (float)(gm.py0 + gm.h) / sc;
          if (ex0 < dep[0]) { dep[0] = ex0; grew = 1; }
          if (ey0 < dep[1]) { dep[1] = ey0; grew = 1; }
          if (ex1 > dep[2]) { dep[2] = ex1; grew = 1; }
          if (ey1 > dep[3]) { dep[3] = ey1; grew = 1; }
        }
      } else if (k == 7 && bi[23] < 0.0f) {
        float cx, cy, hx, hy;
        mb_bare_text_boxf(bi, &cx, &cy, &hx, &hy);
        if (cx - hx < dep[0]) { dep[0] = cx - hx; grew = 1; }
        if (cy - hy < dep[1]) { dep[1] = cy - hy; grew = 1; }
        if (cx + hx > dep[2]) { dep[2] = cx + hx; grew = 1; }
        if (cy + hy > dep[3]) { dep[3] = cy + hy; grew = 1; }
      } else {
        float rad = bi[23] + 4.0f;
        float ex0 = bi[21] - rad, ey0 = bi[22] - rad;
        float ex1 = bi[21] + rad, ey1 = bi[22] + rad;
        if (ex0 < dep[0]) { dep[0] = ex0; grew = 1; }
        if (ey0 < dep[1]) { dep[1] = ey0; grew = 1; }
        if (ex1 > dep[2]) { dep[2] = ex1; grew = 1; }
        if (ey1 > dep[3]) { dep[3] = ey1; grew = 1; }
      }
    }
    if (!grew) { converged = 1; break; }
  }
  if (!converged) return 0;
  size_t most = ((size_t)start + (size_t)(count > pieces ? count - pieces : 0)) * MB_INST;
  if (most == 0) most = MB_INST;
  if (p->under_now_cap < most) {
    float *grown = (float *)realloc(p->under_now, most * sizeof(float));
    if (!grown) return 0;
    p->under_now = grown;
    p->under_now_cap = most;
  }
  float *o = p->under_now;
  MBGlassCopies copies = {};
  int32_t picked = 0, run = 0;
  int has_shape = 0, has_img = 0;
  int in_blur = 0, blur_hit = 0;
  for (int32_t i = 0; i < start; i++) {
    const float *bi = f + (size_t)i * MB_INST;
    float tid = mb_inst_tid(bi);
    if (i > 0 && tid != mb_inst_tid(f + (size_t)(i - 1) * MB_INST)) run = i;
    int k = (int)(bi[5] + 0.5f);
    mb_glass_copy_step(&copies, k, tid, picked);
    if (is_backdrop_stream_ready(p, k, (int)tid)) mb_glass_copy_reset(&copies);
    // (a lens: its head and its children, drawn through it, taken together where any of them reaches)
    if (k == 8) {
      int32_t cn = (int32_t)(bi[12] + 0.5f);
      if (cn < 0) cn = 0;
      if (i + 1 + cn > start) cn = start - i - 1;
      int hit = blur_hit;
      for (int32_t j = i; !hit && j <= i + cn; j++) hit = reaches(f, j, j, dep);
      if (hit) {
        for (int32_t j = i; j <= i + cn; j++) {
          const float *bj = f + (size_t)j * MB_INST;
          float jt = mb_inst_tid(bj);
          int32_t jtid = (int32_t)jt;
          if (jtid > MB_LAYER_TEX) {
            if (!pass_srv(p, jtid)) return 0;
          } else if (jtid > MB_STREAM_TEX) return 0;
          if (jt > 0.0f) has_img = 1;
          memcpy(o, bj, MB_INST * sizeof(float));
          o += MB_INST;
          picked++;
        }
      }
      i += cn;
      run = i + 1;
      continue;
    }
    if (k == 14) {
      if (in_blur == 0) blur_hit = reaches(f, i, run, dep);
      in_blur++;
    }
    int hit = blur_hit || reaches(f, i, run, dep);
    if (k == 15 && in_blur > 0) {
      if (--in_blur == 0) blur_hit = 0;
    }
    if (!hit) continue;
    mb_glass_copy_taken(&copies, tid, picked);
    int32_t itid = (int32_t)tid;
    if (itid > MB_LAYER_TEX) {
      if (!pass_srv(p, itid)) return 0;
    } else if (itid > MB_STREAM_TEX) return 0;
    if (tid > 0.0f) has_img = 1;
    memcpy(o, bi, MB_INST * sizeof(float));
    o += MB_INST;
    picked++;
  }
  (void)pieces;
  (void)has_shape;
  p->under_now_n = (size_t)(o - p->under_now);
  p->under_picked = picked;
  p->under_copies = copies.said;
  p->under_has_image = has_img;
  return 1;
}

// The slot whose blur is of what the capture now is (under_now), or -1.
static inline int slot_same(WinD3DPasses *p, const WinD3DGrab *m, const double key[7]) {
  WinD3DCacheGen gen = pass_cache_gen(p);
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    WinD3DGlassSlot *s = &p->gslots[i];
    if (s->valid && s->bt.srv && s->under_n == p->under_now_n && s->picked == p->under_picked &&
        s->copies == p->under_copies &&
        s->atlas_gen == gen.atlas_gen && s->atlas_overwrite_seq == gen.atlas_overwrite_seq &&
        s->has_image == p->under_has_image && (!p->under_has_image || s->image_free_seq == gen.image_free_seq) &&
        memcmp(&s->grab, m, sizeof *m) == 0 && memcmp(s->key, key, sizeof s->key) == 0 &&
        (p->under_now_n == 0 || memcmp(s->under, p->under_now, p->under_now_n * sizeof(float)) == 0))
      return i;
  }
  return -1;
}

static inline size_t slots_total_bytes(WinD3DPasses *p) {
  size_t total = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) total += level_bytes(&p->gslots[i].bt);
  return total;
}


struct WinDonorCand {
  int32_t idx;
  int tid;
  float vx0, vy0, vx1, vy1;
};

struct WinDonorLive {
  int tid;
  int slot_idx;
  ID3D11ShaderResourceView *srv;
  float map[4];
  float uvc[4];
};


static const int *active_donor_of(WinD3DPasses *p) {
  return (p->donor_plan_ok && p->donor_delegated_count > 0) ? p->donor_of_buf : NULL;
}

static inline int is_donor_elig_tid(WinD3DPasses *p, int tid) {
  for (int i = 0; i < p->donor_elig_n; i++) {
    if (p->donor_elig_tids[i] == tid) return 1;
  }
  return 0;
}

static inline int compute_donor_plan(WinD3DPasses *p, const float *f, int32_t count, float vp_w, float vp_h, float sc) {
  p->donor_plan_ok = 0;
  p->donor_elig_n = 0;
  p->donor_delegated_count = 0;
  p->donor_occ_scans = 0;
  if (count <= 0 || !f) return 0;
  if ((size_t)count > p->donor_of_cap) {
    int *nb = (int *)realloc(p->donor_of_buf, (size_t)count * sizeof(int));
    if (!nb) return 0;
    p->donor_of_buf = nb;
    p->donor_of_cap = (size_t)count;
  }
  if (!p->donor_of_buf) return 0;
  memset(p->donor_of_buf, 0, (size_t)count * sizeof(int));
  // Cap at 256 distinct negative tids; >256 safely falls back to no delegation (unlike Web's unbounded Map).
  int neg_tids[256];
  int neg_cnts[256];
  int neg_n = 0;
  int neg_overflow = 0;
  for (int32_t k = 0; k < count; ) {
    const float *pk = f + (size_t)k * MB_INST;
    int kk = (int)(pk[5] + 0.5f);
    if (kk == 8) {
      int32_t cn = (int32_t)(pk[12] + 0.5f);
      if (cn < 0) cn = 0;
      if (k + 1 + cn > count) cn = count - k - 1;
      k += 1 + cn;
      continue;
    }
    int t = (int)mb_inst_tid(pk);
    if (t < 0) {
      int found = 0;
      for (int u = 0; u < neg_n; u++) {
        if (neg_tids[u] == t) {
          neg_cnts[u]++;
          found = 1;
          break;
        }
      }
      if (!found) {
        if (neg_n < 256) {
          neg_tids[neg_n] = t;
          neg_cnts[neg_n] = 1;
          neg_n++;
        } else {
          neg_overflow = 1;
          break;
        }
      }
    }
    k++;
  }
  if (neg_overflow) return 0;
  WinDonorCand elig[MB_MAX_DONORS];
  int n_elig = 0;
  // Cache exact occlusion results per (donor idx, glass start, occ_sr): bare adaptive text glyphs share one box.
  struct DonorOccEntry {
    int32_t d_idx;
    int32_t glass_start;
    float occ_sr[4];
    int occluded;
  };
  DonorOccEntry occ_cache[16];
  int occ_cache_n = 0, occ_cache_next = 0;
  int32_t cur_glass_start = -1;
  int cur_glass_kind = 0, cur_glass_tid = 0;
  float cur_glass_margin = 0.0f;
  float pad = 1.0f / (sc > 0.0f ? sc : 1.0f);
  for (int32_t i = 0; i < count; ) {
    const float *pi = f + (size_t)i * MB_INST;
    int kind = (int)(pi[5] + 0.5f);
    if (kind == 8) {
      int32_t child_n = (int32_t)(pi[12] + 0.5f);
      if (child_n < 0) child_n = 0;
      if (i + 1 + child_n > count) child_n = count - i - 1;
      i += 1 + child_n;
      continue;
    }
    int tid = (int)mb_inst_tid(pi);
    if (tid < 0 && kind == 5 && pi[22] < -0.5f && n_elig < MB_MAX_DONORS &&
        pi[11] <= 0.001f && pi[15] >= 0.999f && fabsf(pi[6] - 1.0f) <= 0.001f &&
        pi[12] == 0.0f && pi[13] == 0.0f && pi[14] == 0.0f && pi[32] == 0.0f &&
        pi[24] == 0.0f && pi[25] == 0.0f && pi[26] == 0.0f && pi[27] == 0.0f &&
        pi[44] == 0.0f && pi[45] == 0.0f && pi[46] == 0.0f && pi[47] == 0.0f &&
        pi[4] == 0.0f && pi[36] == 0.0f && pi[37] == 0.0f && pi[38] == 0.0f && pi[39] == 0.0f) {
      float vx0 = fmaxf(pi[0], pi[16]), vy0 = fmaxf(pi[1], pi[17]);
      float vx1 = fminf(pi[0] + pi[2], pi[18]), vy1 = fminf(pi[1] + pi[3], pi[19]);
      if (vx1 > vx0 && vy1 > vy0) {
        int occ = 0;
        for (int u = 0; u < neg_n; u++) {
          if (neg_tids[u] == tid) { occ = neg_cnts[u]; break; }
        }
        if (occ == 1) {
          elig[n_elig].idx = i;
          elig[n_elig].tid = tid;
          elig[n_elig].vx0 = vx0;
          elig[n_elig].vy0 = vy0;
          elig[n_elig].vx1 = vx1;
          elig[n_elig].vy1 = vy1;
          p->donor_elig_tids[n_elig] = tid;
          n_elig++;
        }
      }
    }
    if ((kind == 5 || kind == 6) && tid < 0) {
      float g_margin = 0.0f;
      if (kind == 6) {
        float raw_blur = pi[7] < 0.0f ? 0.0f : fabsf(pi[7]);
        int is_clear_liq = (pi[7] >= -0.001f && pi[7] <= 0.1f && pi[11] < 0.12f);
        float blur = (is_clear_liq && pi[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
        float clear_rs = (fabsf(pi[7]) < 0.01f && pi[11] > 0.005f && pi[11] < 0.31f) ? 2.20f : 1.0f;
        g_margin = 3.0f * blur + pi[21] * clear_rs * (1.0f + fabsf(pi[22])) + fmaxf(pi[23], 0.0f) + 2.0f;
      }
      if (tid != cur_glass_tid) {
        cur_glass_start = i;
        cur_glass_kind = kind;
        cur_glass_tid = tid;
        cur_glass_margin = g_margin;
      } else if (kind == 6 && g_margin > cur_glass_margin) {
        cur_glass_margin = g_margin;
      }
    } else if ((kind == 2 || kind == 7 || kind == 10 || kind == 11 || kind == 18) && pi[23] < 0.0f && pi[32] == 0.0f &&
               cur_glass_kind == 6 && n_elig > 0) {
      float dr[4] = {fmaxf(pi[0], 0.0f), fmaxf(pi[1], 0.0f),
                     fminf(pi[0] + pi[2], vp_w), fminf(pi[1] + pi[3], vp_h)};
      if (dr[2] > dr[0] && dr[3] > dr[1]) {
        float cx, cy, hx, hy;
        if (kind == 2 || kind == 7) {
          mb_bare_text_boxf(pi, &cx, &cy, &hx, &hy);
        } else if (kind == 10) {
          cx = pi[0] + pi[2] * 0.5f; cy = pi[1] + pi[3] * 0.5f;
          hx = hy = fmaxf(-pi[23] * 0.5f, 1.0f);
        } else {
          cx = pi[0] + pi[2] * 0.5f + pi[6]; cy = pi[1] + pi[3] * 0.5f + pi[7];
          hx = hy = fmaxf(-pi[23] * 0.5f, 1.0f);
        }
        float sr[4] = {fmaxf(cx - 0.76f * hx - pad, 0.0f), fmaxf(cy - 0.60f * hy - pad, 0.0f),
                       fminf(cx + 0.76f * hx + pad, vp_w), fminf(cy + 0.60f * hy + pad, vp_h)};
        if (sr[2] > sr[0] && sr[3] > sr[1]) {
          float req[4] = {fminf(dr[0], sr[0]), fminf(dr[1], sr[1]),
                          fmaxf(dr[2], sr[2]), fmaxf(dr[3], sr[3])};
          float occ_sr[4] = {sr[0] - cur_glass_margin, sr[1] - cur_glass_margin,
                             sr[2] + cur_glass_margin, sr[3] + cur_glass_margin};
          for (int di = n_elig - 1; di >= 0; di--) {
            const WinDonorCand *d = &elig[di];
            if (d->idx >= cur_glass_start) continue;
            if (d->vx0 <= req[0] && d->vy0 <= req[1] && d->vx1 >= req[2] && d->vy1 >= req[3]) {
              int occluded = 0;
              int occ_hit = 0;
              for (int ci = 0; ci < occ_cache_n; ci++) {
                if (occ_cache[ci].d_idx == d->idx && occ_cache[ci].glass_start == cur_glass_start &&
                    occ_cache[ci].occ_sr[0] == occ_sr[0] && occ_cache[ci].occ_sr[1] == occ_sr[1] &&
                    occ_cache[ci].occ_sr[2] == occ_sr[2] && occ_cache[ci].occ_sr[3] == occ_sr[3]) {
                  occluded = occ_cache[ci].occluded;
                  occ_hit = 1;
                  break;
                }
              }
              if (!occ_hit) {
                p->donor_occ_scans++;
                int32_t run_j = d->idx + 1;
                float prev_tid_j = 0.0f;
                int has_prev_tid = 0;
                for (int32_t j = d->idx + 1; j < cur_glass_start; ) {
                  const float *bj = f + (size_t)j * MB_INST;
                  int kj = (int)(bj[5] + 0.5f);
                  if (kj == 12) { has_prev_tid = 0; j++; continue; }
                  if (kj == 8) {
                    int32_t cn = (int32_t)(bj[12] + 0.5f);
                    if (cn < 0) cn = 0;
                    if (j + 1 + cn > count) cn = count - j - 1;
                    if (bj[32] != 0.0f) { occluded = 1; break; }
                    float lm = fmaxf(bj[7], 0.0f) * 3.0f + fmaxf(bj[14], 0.0f) + 4.0f;
                    float lx0 = bj[0], ly0 = bj[1], lx1 = bj[0] + bj[2], ly1 = bj[1] + bj[3];
                    for (int32_t ci = j + 1; ci < j + 1 + cn; ci++) {
                      const float *cb = f + (size_t)ci * MB_INST;
                      int ck = (int)(cb[5] + 0.5f);
                      if (ck == 12 || cb[2] <= 0.0f || cb[3] <= 0.0f) continue;
                      if (cb[0] < lx0) lx0 = cb[0];
                      if (cb[1] < ly0) ly0 = cb[1];
                      if (cb[0] + cb[2] > lx1) lx1 = cb[0] + cb[2];
                      if (cb[1] + cb[3] > ly1) ly1 = cb[1] + cb[3];
                    }
                    if (lx1 + lm > occ_sr[0] && lx0 - lm < occ_sr[2] && ly1 + lm > occ_sr[1] && ly0 - lm < occ_sr[3]) {
                      occluded = 1;
                      break;
                    }
                    has_prev_tid = 0;
                    j += 1 + cn;
                    continue;
                  }
                  if (kj == 9) {
                    if (reaches(f, j, j, occ_sr)) { occluded = 1; break; }
                    has_prev_tid = 0;
                    j++;
                    continue;
                  }
                  float tid_j = mb_inst_tid(bj);
                  if (tid_j < 0.0f) {
                    if (!has_prev_tid || tid_j != prev_tid_j) {
                      run_j = j;
                      prev_tid_j = tid_j;
                      has_prev_tid = 1;
                    }
                  } else {
                    run_j = j;
                    has_prev_tid = 0;
                  }
                  if (reaches(f, j, run_j, occ_sr)) { occluded = 1; break; }
                  j++;
                }
                occ_cache[occ_cache_next].d_idx = d->idx;
                occ_cache[occ_cache_next].glass_start = cur_glass_start;
                memcpy(occ_cache[occ_cache_next].occ_sr, occ_sr, sizeof occ_sr);
                occ_cache[occ_cache_next].occluded = occluded;
                occ_cache_next = (occ_cache_next + 1) & 15;
                if (occ_cache_n < 16) occ_cache_n++;
              }
              if (!occluded) {
                p->donor_of_buf[i] = d->tid;
                p->donor_delegated_count++;
              }
              break;
            }
          }
        }
      }
    }
    i++;
  }
  p->donor_elig_n = n_elig;
  p->donor_plan_ok = 1;
  return p->donor_delegated_count;
}


// Slots' textures let go of, the least lately shown first (invalid ones before them), until all of them together are
// under MB_GLASS_CACHE_MAX_BYTES: never `keep_idx`, nor one shown in the frame being drawn.
static inline void slots_evict_budget(WinD3DPasses *p, int keep_idx) {
  while (slots_total_bytes(p) > MB_GLASS_CACHE_MAX_BYTES) {
    int victim = -1;
    for (int j = 0; j < MB_GLASS_SLOTS; j++) {
      if (j == keep_idx || !p->gslots[j].bt.t) continue;
      if ((p->damage_pins.mask | p->donor_slot_mask) & (1u << j)) continue;
      if (p->gslots[j].used > p->gslots_frame_clock) continue;
      if (victim < 0 || (!p->gslots[j].valid && p->gslots[victim].valid) ||
          (p->gslots[j].valid == p->gslots[victim].valid && p->gslots[j].used < p->gslots[victim].used)) {
        victim = j;
      }
    }
    if (victim < 0) break;
    level_release(&p->gslots[victim].bt);
    p->gslots[victim].valid = 0;
    p->gslots[victim].tid = 0;
  }
}

// The blur just made (in level *Lp, blur_grab) kept in the slot least lately shown (not one shown in the frame being
// drawn, unless all are): by swapping textures with the level (no copy) when the level is close to the blur's size, or
// by copying only the blur's top left (where blur_grab leaves it) into a texture of the slot's own, 64-px aligned, when
// the level is much larger. Either way show_blur reads the same texels through the slot's texture. Not yet said to be
// of anything (valid). -1 when no texture could be had for it.
static inline int slot_fill(WinD3DPasses *p, const WinD3DGrab *m, WinD3DLevel *Lp, int tid) {
  ID3D11DeviceContext *ctx = p->e->ctx;
  int gw = m->lw_sk > 0 ? m->lw_sk : 1;
  int gh = m->lh_sk > 0 ? m->lh_sk : 1;
  int Lw = Lp->w, Lh = Lp->h;
  DXGI_FORMAT fmt = level_format(Lp);
  int bw = (gw + 63) & ~63;
  int bh = (gh + 63) & ~63;
  if (bw > Lw) bw = Lw;
  if (bh > Lh) bh = Lh;
  if (bw < 1) bw = 1;
  if (bh < 1) bh = 1;
  size_t L_area = (size_t)Lw * (size_t)Lh;
  size_t b_area = (size_t)bw * (size_t)bh;
  int full_size = (bw >= Lw && bh >= Lh);
  int use_swap = full_size || (L_area <= 2 * b_area && level_bytes(Lp) <= MB_GLASS_CACHE_MAX_BYTES);
  int t0 = -1, t1 = -1, t2 = -1, t3 = -1, t4 = -1, fallback = -1;
  int t_same = -1, t_same_any = -1, same_tid_cnt = 0;
  for (int j = 0; j < MB_GLASS_SLOTS; j++) {
    const WinD3DLevel *bt = &p->gslots[j].bt;
    int has_bt = bt->t != NULL;
    if (tid != 0 && p->gslots[j].valid && has_bt && p->gslots[j].tid == tid) same_tid_cnt++;
    // (a donor's slot, the words it serves still to draw this pass: kept)
    if ((p->damage_pins.mask | p->donor_slot_mask) & (1u << j)) continue;
    if (fallback < 0 || p->gslots[j].used < p->gslots[fallback].used) fallback = j;
    if (p->gslots[j].used > p->gslots_frame_clock) continue;
    int reuse_tex = 0;
    if (has_bt && level_format(bt) == fmt) {
      reuse_tex = use_swap ? (bt->w == Lw && bt->h == Lh)
                           : (bt->w >= gw && bt->h >= gh && (size_t)bt->w * (size_t)bt->h <= 2 * b_area);
    }
    if (!p->gslots[j].valid) {
      if (reuse_tex) {
        if (t0 < 0) t0 = j;
      } else if (!has_bt) {
        if (t1 < 0) t1 = j;
      } else {
        if (t3 < 0) t3 = j;
      }
    } else {
      if (reuse_tex) {
        if (t2 < 0 || p->gslots[j].used < p->gslots[t2].used) t2 = j;
        if (tid != 0 && p->gslots[j].tid == tid && (t_same < 0 || p->gslots[j].used < p->gslots[t_same].used)) t_same = j;
      }
      if (tid != 0 && p->gslots[j].tid == tid && (t_same_any < 0 || p->gslots[j].used < p->gslots[t_same_any].used)) t_same_any = j;
    }
    if (t4 < 0 || p->gslots[j].used < p->gslots[t4].used) t4 = j;
  }
  size_t alloc_bytes = use_swap ? level_bytes(Lp) : (size_t)bw * (size_t)bh * 4u;
  int over_budget = slots_total_bytes(p) + alloc_bytes > MB_GLASS_CACHE_MAX_BYTES;
  int i = t0 >= 0 ? t0
        : (same_tid_cnt >= 3 && t_same >= 0) ? t_same
        : (over_budget && t2 >= 0) ? t2
        : (same_tid_cnt >= 3 && t_same_any >= 0) ? t_same_any
        : t1 >= 0 ? t1
        : t2 >= 0 ? t2
        : t3 >= 0 ? t3
        : t4 >= 0 ? t4
        : fallback;
  WinD3DGlassSlot *s = &p->gslots[i];
  s->valid = 0;
  s->tid = 0;
  if (use_swap) {
    if (s->bt.t && s->bt.w == Lw && s->bt.h == Lh && level_format(&s->bt) == fmt) {
      WinD3DLevel old = s->bt;
      s->bt = *Lp;
      *Lp = old;
    } else {
      WinD3DLevel fresh = level_tex(p, fmt, Lw, Lh);
      if (!fresh.t) return -1;
      level_release(&s->bt);
      s->bt = *Lp;
      *Lp = fresh;
    }
  } else {
    if (!(s->bt.t && level_format(&s->bt) == fmt && s->bt.w >= gw && s->bt.h >= gh &&
          (size_t)s->bt.w * (size_t)s->bt.h <= 2 * b_area)) {
      WinD3DLevel fresh = level_tex(p, fmt, bw, bh);
      if (!fresh.t) return -1;
      level_release(&s->bt);
      s->bt = fresh;
    }
    D3D11_BOX box = {0, 0, 0, (UINT)gw, (UINT)gh, 1};
    ctx->CopySubresourceRegion(s->bt.t, 0, 0, 0, 0, Lp->t, 0, &box);
  }
  s->tid = tid;
  slots_evict_budget(p, i);
  return i;
}

static inline void slot_show(WinD3DPasses *p, const WinD3DGrab *m, int i) {
  p->gslots[i].used = ++p->gslots_clock;
  show_blur(p, m, &p->gslots[i].bt);
}

static inline void slot_keep(WinD3DPasses *p, int i, const WinD3DGrab *m, const double key[7]) {
  WinD3DGlassSlot *s = &p->gslots[i];
  if (s->under_cap < p->under_now_n) {
    float *grown = (float *)realloc(s->under, p->under_now_n * sizeof(float));
    if (!grown) return;
    s->under = grown;
    s->under_cap = p->under_now_n;
  }
  if (p->under_now_n) memcpy(s->under, p->under_now, p->under_now_n * sizeof(float));
  s->under_n = p->under_now_n;
  s->picked = p->under_picked;
  s->copies = p->under_copies;
  s->grab = *m;
  memcpy(s->key, key, sizeof s->key);
  WinD3DCacheGen gen = pass_cache_gen(p);
  s->atlas_gen = gen.atlas_gen;
  s->atlas_overwrite_seq = gen.atlas_overwrite_seq;
  s->image_free_seq = gen.image_free_seq;
  s->has_image = p->under_has_image;
  s->valid = 1;
}

// what the run [start, end) of glass sees, from target (pw × ph) into gsrv and gu, frosted glass of the same capture
// further on (glass.pion shares_capture) too; 0 when none of it shows. `own_target`: target is the frame's (not a blur
// layer's), so its blur may be kept in a slot and shown again (`pieces`: where the frame's shapes' pieces start, `bg`
// and `clear` its ground).
static inline int capture(WinD3DPasses *p, ID3D11RenderTargetView *target, int pw, int ph, const float *f, int32_t start, int32_t end,
                   int32_t count, int own_target, int32_t pieces, const float *bg, int clear, int clear_surface, const int *donor_of, int first_stream) {
  const WinD3DPassEnv *env = p->e;
  WinD3DSurfaceState *sf = p->e->surface;
  WinD3DGrab m;
  p->last_captured_slot = -1;
  int shows = grab_of_with_donors(p, &m, f, start, end, count, pw, ph, donor_of, clear_surface);
  glass_gu(p, &m);
  if (!shows) return 0;
  // (a capture outside the part drawn: neither copied nor drawn. One that meets it is in it whole: @damage)
  if (p->cut_on && (m.px0 + m.w <= p->cut.left || p->cut.right <= m.px0 || m.py0 + m.h <= p->cut.top || p->cut.bottom <= m.py0))
    return 0;
  double key[7] = {(double)pw, (double)ph, env->vscale, (double)bg[0], (double)bg[1], (double)bg[2], (double)clear};
  // During interactive live resize of this window, (pw, ph) changes every frame so glass cache slots never hit;
  // skip under_take CPU scans and slot_fill CreateTexture2D/eviction churn until resize settles.
  int slot = own_target ? mb_damage_slot(&p->damage_pins, start) : -1;
  int known = slot < 0 && !p->e->resizing && own_target && under_take(p, f, start, count, pieces, &m, pw, ph, clear_surface);
  if (known) slot = slot_same(p, &m, key);
  int tid = (int)mb_inst_tid(f + start * MB_INST);
  int reblurred = slot < 0;
  if (slot >= 0) {
    if (tid != 0) p->gslots[slot].tid = tid;
    slot_show(p, &m, slot);
  } else {
    WinD3DLevel *L = blur_grab(p, target, &m, pw, ph, f, first_stream, start);
    if (!L) return 0;
    // (an image drawn under it that had no texture yet: it comes under the same instances, so this blur is not kept
    // to be shown again as theirs; nor one that cannot be known again, shown from its level as it is)
    slot = known && !p->encode_missing ? slot_fill(p, &m, L, tid) : -1;
    if (slot >= 0) {
      slot_keep(p, slot, &m, key);
      slot_show(p, &m, slot);
    } else {
      show_blur(p, &m, L);
    }
  }
  WinAdPend ad_pend[MB_ADAPTIVE_MAX];
  float ad_wide_blur = (m.dual && m.prog) ? (m.dual_wsp > 0.0f ? m.dual_wsp : 14.0f) : 0.0f;
  int ad_n_upd = ad_collect_and_match(p, sf, f, start, count, p->ad_backdrop_changed, p->encode_missing, ad_wide_blur, p->ad_cur_dt,
                                      sf ? sf->ad_frame_serial : 0, ad_pend);
  if (ad_n_upd > 0) ad_run_updates(p, sf, ad_pend, ad_n_upd, p->ad_cur_dt);
  // (the bare words after it whose state is not yet eased this frame, through what it sees: own_target's only)
  if (own_target)
    veil_run_updates(p, sf, f, start, end, count, reblurred, p->ad_cur_dt, sf ? sf->ad_frame_serial : 0, donor_of);
  p->last_captured_slot = own_target ? slot : -1;
  ad_fill_gu(p, sf);
  return 1;
}

// the main pipeline's state, at the start and after the passes
static inline void main_state(WinD3DPasses *p, ID3D11RenderTargetView *target, int pw, int ph) {
  const WinD3DPassEnv *env = p->e;
  WinD3DCore *core = p->e->core;
  ID3D11DeviceContext *ctx = p->e->ctx;
  WinD3DSurfaceState *sf = p->e->surface;
  D3D11_VIEWPORT vp = {0, 0, (float)pw, (float)ph, 0, 1};
  UINT stride = MB_INST * sizeof(float), off = 0;
  ctx->OMSetRenderTargets(1, &target, NULL);
  ctx->RSSetViewports(1, &vp);
  ctx->RSSetState(p->cut_on ? core->raster_cut : core->raster);
  if (p->cut_on) ctx->RSSetScissorRects(1, &p->cut);
  ctx->IASetInputLayout(core->layout);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->IASetVertexBuffers(0, 1, &env->vbuf, &stride, &off);
  ctx->UpdateSubresource(core->gbuf, 0, NULL, &p->gu, 0, 0);
  ID3D11Buffer *cbs[2] = {core->ubuf, core->gbuf};
  ctx->VSSetShader(core->vs, NULL, 0);
  ctx->VSSetConstantBuffers(0, 2, cbs);
  ctx->PSSetShader(core->ps, NULL, 0);
  ctx->PSSetConstantBuffers(0, 2, cbs);
  ctx->PSSetShaderResources(0, 1, &env->atlas_srv);
  ID3D11ShaderResourceView *bd_srv = p->gsrv ? p->gsrv : core->stand_srv;
  ctx->VSSetShaderResources(2, 1, &bd_srv);
  ctx->PSSetShaderResources(2, 1, &bd_srv);
  ID3D11ShaderResourceView *ad_srv = (sf && sf->ad_tex[sf->ad_cur].srv) ? sf->ad_tex[sf->ad_cur].srv : core->stand_srv;
  ctx->VSSetShaderResources(5, 1, &ad_srv);
  ctx->PSSetShaderResources(5, 1, &ad_srv);
  ID3D11ShaderResourceView *veil_srv =
      (sf && sf->veil_tex[sf->veil_cur].srv) ? sf->veil_tex[sf->veil_cur].srv : core->stand_srv;
  ctx->VSSetShaderResources(6, 1, &veil_srv);
  ctx->PSSetShaderResources(6, 1, &veil_srv);
  ctx->VSSetSamplers(0, 1, &core->sampler);
  ctx->PSSetSamplers(0, 1, &core->sampler);
  ctx->OMSetBlendState(core->blend, NULL, 0xffffffff);
}

// Instances start to end drawn by `run`, each that pays for it in strips (bands.h), the rest as they come.
static inline void draw_banded(WinD3DPasses *p, const float *f, int32_t start, int32_t end, int32_t count, int pw, int ph,
                        ID3D11PixelShader *run) {
  const WinD3DPassEnv *env = p->e;
  WinD3DCore *core = p->e->core;
  ID3D11DeviceContext *ctx = p->e->ctx;
  MBStrip to = p->cut_on ? mb_strip((int)p->cut.left, (int)p->cut.top, (int)p->cut.right, (int)p->cut.bottom) : mb_strip(0, 0, pw, ph);
  MBStrip st[MB_STRIPS];
  int32_t s = start;
  for (int32_t i = start; i < end; i++) {
    if (!mb_band_kind(f, i)) continue;
    int n = mb_bands(f, i, count, (float)env->vscale, to, st);
    if (n < 0) continue;
    if (i > s) ctx->DrawInstanced(6, (UINT)(i - s), 0, (UINT)s);
    ctx->RSSetState(core->raster_cut);
    for (int k = 0; k < n; k++) {
      if (k == 0 || st[k].flat != st[k - 1].flat) ctx->PSSetShader(st[k].flat ? core->ps_flat : run, NULL, 0);
      D3D11_RECT r = {st[k].x0, st[k].y0, st[k].x1, st[k].y1};
      ctx->RSSetScissorRects(1, &r);
      ctx->DrawInstanced(6, 1, 0, (UINT)i);
    }
    if (n > 0 && st[n - 1].flat) ctx->PSSetShader(run, NULL, 0);
    if (p->cut_on) ctx->RSSetScissorRects(1, &p->cut);
    else ctx->RSSetState(core->raster);
    s = i + 1;
  }
  if (end > s) ctx->DrawInstanced(6, (UINT)(end - s), 0, (UINT)s);
}

// Whether non-glass instance `b` can reach any pixel of the top-down pixel rect [rx0, ry0, rx1, ry1) of the target:
// its quad as the vertex shader grows it, cut to its clip (and outer clip) with a pixel of slack for rounded clips'
// edges and two for rasterization, or turned (rotation fields 32-35): always. Conservative: a false 1 only draws in vain.
#define MB_CULL_SPLIT_GAP 16
static inline int inst_in_px_rect(const float *b, float sx, float sy, int rx0, int ry0, int rx1, int ry1) {
  int kind = (int)(b[5] + 0.5f);
  if (kind == 12) return 0;
  // (a square clip turned inside out cuts all of it, on every host, before any edge is given room below)
  if (b[18] < b[16] || b[19] < b[17]) return 0;
  if (kind != 17 && b[32] != 0.0f) return 1;
  int tail_05 = (kind == 0 || kind == 5) && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f;
  float grow = kind == 2 ? (fabsf(b[7]) * 3.0f + (b[20] <= -2.5f ? 14.0f : 2.0f))
             : (kind == 6 && b[23] <= 0.0f) ? ((b[23] <= -2.5f) ? 14.0f : ((b[23] < -0.5f) ? 9.0f : 2.0f))
             : tail_05 ? ((b[23] <= -2.5f) ? 14.0f : 9.0f)
             : ((kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) ? 1.0f : 0.0f);
  float x0 = fminf(b[0], b[0] + b[2]) - grow;
  float x1 = fmaxf(b[0], b[0] + b[2]) + grow;
  float y0 = fminf(b[1], b[1] + b[3]) - grow;
  float y1 = fmaxf(b[1], b[1] + b[3]) + grow;
  if (b[16] > x0) x0 = b[16];
  if (b[17] > y0) y0 = b[17];
  if (b[18] < x1) x1 = b[18];
  if (b[19] < y1) y1 = b[19];
  // (a rounded clip's covered edge reaches half a pixel past it, and a 128th more quantized, mb_qpx: a point or more)
  const float rpad = fmaxf(1.0f, 0.5f / fmaxf(fminf(sx, sy), 1e-6f) + 1.0f / (64.0f * fmaxf(fminf(sx, sy), 1e-6f)));
  mb_inst_round_box_pad(b, &x0, &y0, &x1, &y1, rpad);
  if (b[44] > 0.0f || b[45] > 0.0f || b[46] > 0.0f || b[47] > 0.0f) {
    float ox0 = b[40] - rpad, oy0 = b[41] - rpad, ox1 = b[42] + rpad, oy1 = b[43] + rpad;
    if (ox0 > x0) x0 = ox0;
    if (oy0 > y0) y0 = oy0;
    if (ox1 < x1) x1 = ox1;
    if (oy1 < y1) y1 = oy1;
  }
  // (a clip's edge drawn quantized to a 64th of a pixel, mb_qpx: up to a 128th past where it is in points)
  if (x1 + 1.0f / (64.0f * sx) <= x0 || y1 + 1.0f / (64.0f * sy) <= y0) return 0;
  float px0 = x0 * sx - 2.0f, py0 = y0 * sy - 2.0f;
  float px1 = x1 * sx + 2.0f, py1 = y1 * sy + 2.0f;
  return px1 > (float)rx0 && px0 < (float)rx1 && py1 > (float)ry0 && py0 < (float)ry1;
}

// `parts` (n_parts > 0): only those parts of the target drawn again, over what it holds (the frame's ground first:
// the instance after the frame's in the vertex buffer, submit's), one after another with one segs upload for all of
// them, and the runs of instances that cannot reach the part being drawn (the scissor, `cut`) left out on the CPU
// (inst_in_px_rect, a lens by its head); NULL (or n_parts < 0): all of it, cleared to the ground.
static inline void win_d3d_passes_encode_rects(WinD3DPasses *p, ID3D11RenderTargetView *target, int pw, int ph, int32_t count, const float *bg,
                         const float *f, const D3D11_RECT *parts = NULL, int n_parts = -1, int transparent = -1) {
  const WinD3DPassEnv *env = p->e;
  WinD3DCore *core = p->e->core;
  ID3D11DeviceContext *ctx = p->e->ctx;
  WinD3DSurfaceState *sf = p->e->surface;
  int is_partial = parts != NULL && n_parts > 0;
  if (parts != NULL && n_parts == 0) return;
  int clear_win = transparent < 0 ? env->clear_win : transparent;
  // Explicit transparent >= 0 only controls clearing (e.g. in-process offscreen layers); auto-through belongs only to top-level surfaces.
  int clear_surface = (transparent < 0 && env->clear_surface) ? 1 : 0;
  float clear[4] = {clear_win ? 0.0f : bg[0], clear_win ? 0.0f : bg[1], clear_win ? 0.0f : bg[2],
                    clear_win ? 0.0f : 1.0f};
  p->encode_missing = 0;
  p->encode_degraded = 0;
  p->encode_inst_submitted = 0;
  p->encode_lens_drawn = 0;
  // (the glyphs queued for the atlas put in before anything draws from it)
  if (env->flush_atlas) env->flush_atlas(env->user);
  // (the slots shown before this frame: those shown in it kept from slot_fill and slots_evict_budget till it is done)
  p->gslots_frame_clock = p->gslots_clock;
  // where the pieces of the frame's shapes start (the instances of kind 12 after every one drawn)
  int32_t pieces = count;
  while (pieces > 0 && (int)(f[(size_t)(pieces - 1) * MB_INST + 5] + 0.5f) == 12) pieces--;
  // (the frame's donors, worked out once a frame: submit's, else now)
  if (!p->donor_plan_ready) {
    compute_donor_plan(p, f, count, (float)(env->vw > 0 ? env->vw : (double)pw / (env->vscale > 0.0 ? env->vscale : 1.0)),
                       (float)(env->vh > 0 ? env->vh : (double)ph / (env->vscale > 0.0 ? env->vscale : 1.0)), (float)env->vscale);
  }
  const int *donor_of = active_donor_of(p);
  ctx->OMSetRenderTargets(1, &target, NULL);
  int overalloc_rtv = !is_partial && env->overalloc_rtv;
  if (!is_partial) {
    p->cut_on = 0;
    if (overalloc_rtv) {
      static const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
      ctx->ClearRenderTargetView(target, zero);
    } else {
      ctx->ClearRenderTargetView(target, clear);
    }
    if (count <= 0 && (!overalloc_rtv || clear_win)) return;
  }
  struct { float vp[2]; float scale; float inv_atlas; float origin[2]; float pad2[2]; float blur_layer, gamut_flags, inv_atlas_y, pad; } u = {
    {(float)env->vw, (float)env->vh}, (float)env->vscale, pass_inv_atlas(env), {0, 0}, {(float)env->atlas_side, env->text_tuning}, 0.0f, 0.0f, pass_inv_atlas_y(env), 0.0f};
  ctx->UpdateSubresource(core->ubuf, 0, NULL, &u, 0, 0);
  if (count <= 0) {
    // over-allocated opaque swap chain with empty instance list: fill [0..pw, 0..ph] with ground, leave margin transparent
    memset(&p->gu, 0, sizeof p->gu);
    p->gsrv = NULL;
    main_state(p, target, pw, ph);
    ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
    ctx->DrawInstanced(6, 1, 0, 0);
    ctx->OMSetBlendState(core->blend, NULL, 0xffffffff);
    return;
  }
  // (atlas-sampled shapes: no trailing kind 12 segment upload)
  // (logical points to the target's pixels, as the vertex shader maps them: u.vp over pw × ph)
  float sx = env->vw > 0.0 ? (float)pw / (float)env->vw : (float)env->vscale;
  float sy = env->vh > 0.0 ? (float)ph / (float)env->vh : (float)env->vscale;
  struct BlurLayer {
    int px0, py0, w, h, active;
    float sigma;
    ID3D11RenderTargetView *prev_rtv;
    int prev_cut_on;
    D3D11_RECT prev_cut;
  };
  int pass_n = is_partial ? n_parts : 1;
  int missing_before = 0;  // (each part sees only its own missing pictures, as when drawn one encode at a time)
  for (int ri = 0; ri < pass_n; ri++) {
    missing_before |= p->encode_missing;
    p->encode_missing = 0;
    p->cut_on = is_partial;
    if (is_partial) p->cut = parts[ri];
    memset(&p->gu, 0, sizeof p->gu);
    if (sf) sf->ad_cur_mask = 0;
    ad_fill_gu(p, sf);
    p->gsrv = NULL;
    main_state(p, target, pw, ph);
    if (is_partial || (overalloc_rtv && !clear_win)) {
      ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
      ctx->DrawInstanced(6, 1, 0, (UINT)count);
      ctx->OMSetBlendState(core->blend, NULL, 0xffffffff);
    }
    // one draw per run of instances showing the same image (slot 20; 0: none, the atlas stands in) of one kind (its
    // pixel shader: kind_ps), or sharing one capture of glass (negative)
    BlurLayer bstack[MB_BLUR_LAYERS];
    int bdepth = 0, bover = 0;
    ID3D11RenderTargetView *cur_rtv = target;
    int32_t start = 0;
    if (!clear_win) {
      float cw = (float)env->vw, ch = (float)env->vh;
      while (start < pieces && is_redundant_clear_rect(f, start, cw, ch, bg[0], bg[1], bg[2])) start++;
    }
    int bound = 0, shows = 0;
    int first_backdrop_stream = -1;
    WinDonorLive donors[MB_MAX_DONORS];
    int n_donors = 0;
    p->donor_slot_mask = 0;
    while (start < count) {
      int tid = (int)mb_inst_tid(f + start * MB_INST);
      int kind0 = (int)(f[start * MB_INST + 5] + 0.5f);
      if (mb_glass_binding_boundary(kind0)) bound = 0;
      if (kind0 == 14 || kind0 == 15) first_backdrop_stream = -1;
      if (kind0 == 14) {
        if (bdepth >= MB_BLUR_LAYERS) {
          bover++;
          start++;
          continue;
        }
        const float *a = f + (size_t)start * MB_INST;
        float sc = (float)env->vscale;
        float sigma = fabsf(a[7]);
        int passthrough = (sigma <= 0.0f && a[6] > 0.5f);
        float margin = sigma > 0.0f ? ceilf(3.0f * sigma) + 2.0f : 0.0f;
        float x0 = a[0] * sc, y0 = a[1] * sc, mp = margin * sc;
        float wm = (a[2] + margin) * sc, hm = (a[3] + margin) * sc;
        int px0 = (int)floor((double)x0 - mp), px1 = (int)ceil((double)x0 + wm);
        int py0 = (int)floor((double)y0 - mp), py1 = (int)ceil((double)y0 + hm);
        if (px0 < 0) px0 = 0;
        if (py0 < 0) py0 = 0;
        if (px1 > pw) px1 = pw;
        if (py1 > ph) py1 = ph;
        int bw = px1 - px0, bh = py1 - py0;
        BlurLayer L = {px0, py0, bw, bh, 0, passthrough ? -1.0f : sigma, cur_rtv, p->cut_on, p->cut};
        if ((passthrough || sigma > 0.0f) && bw > 0 && bh > 0 && ensure_blur_layer(p, bdepth, pw, ph)) {
          static const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
          L.active = 1;
          ctx->ClearRenderTargetView(p->bl_lv[bdepth].rt, zero);
          cur_rtv = p->bl_lv[bdepth].rt;
          u.blur_layer = 1.0f;
          ctx->UpdateSubresource(core->ubuf, 0, NULL, &u, 0, 0);
          p->cut_on = 1;
          p->cut = {px0, py0, px1, py1};
          main_state(p, cur_rtv, pw, ph);
        } else {
          p->cut_on = 1;
          p->cut = {0, 0, 0, 0};
          ctx->RSSetState(core->raster_cut);
          ctx->RSSetScissorRects(1, &p->cut);
        }
        bstack[bdepth++] = L;
        start++;
        continue;
      }
      if (kind0 == 15) {
        if (bover > 0) {
          bover--;
          start++;
          continue;
        }
        if (bdepth <= 0) {
          start++;
          continue;
        }
        BlurLayer L = bstack[--bdepth];
        u.blur_layer = L.prev_rtv != target ? 1.0f : 0.0f;
        ctx->UpdateSubresource(core->ubuf, 0, NULL, &u, 0, 0);
        if (!L.active) {
          cur_rtv = L.prev_rtv;
          p->cut_on = L.prev_cut_on;
          p->cut = L.prev_cut;
          main_state(p, cur_rtv, pw, ph);
          start++;
          continue;
        }
        if (L.sigma < 0.0f && ensure_bl_comp_vbuf(p)) {
          ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
          ctx->PSSetShaderResources(0, 3, none);
          ctx->VSSetShaderResources(0, 3, none);
          cur_rtv = L.prev_rtv;
          p->cut_on = L.prev_cut_on;
          p->cut = L.prev_cut;
          main_state(p, cur_rtv, pw, ph);
          float sc = (float)env->vscale;
          float comp[MB_INST];
          memcpy(comp, f + (size_t)start * MB_INST, MB_INST * sizeof(float));
          comp[0] = (float)L.px0 / sc;
          comp[1] = (float)L.py0 / sc;
          comp[2] = (float)L.w / sc;
          comp[3] = (float)L.h / sc;
          comp[4] = 0.0f;
          comp[5] = 4.0f;
          comp[6] = 0.0f;
          comp[7] = 0.0f;
          comp[8] = 1.0f;
          comp[9] = 1.0f;
          comp[10] = 1.0f;
          float W = (float)p->bl_lv[bdepth].w, H = (float)p->bl_lv[bdepth].h;
          comp[12] = (float)L.px0 / W;
          comp[13] = (float)L.py0 / H;
          comp[14] = (float)L.w / W;
          comp[15] = (float)L.h / H;
          comp[20] = 0.0f; comp[21] = 0.0f; comp[22] = 0.0f; comp[23] = 0.0f;
          comp[32] = 0.0f; comp[33] = 0.0f; comp[34] = 0.0f; comp[35] = 0.0f;
          comp[36] = 0.0f; comp[37] = 0.0f; comp[38] = 0.0f; comp[39] = 0.0f;
          D3D11_MAPPED_SUBRESOURCE cm;
          if (SUCCEEDED(ctx->Map(p->bl_comp_vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
            win_pack_insts((float *)cm.pData, comp, 1);
            ctx->Unmap(p->bl_comp_vbuf, 0);
            UINT stride = MB_INST * sizeof(float), off = 0;
            ctx->IASetVertexBuffers(0, 1, &p->bl_comp_vbuf, &stride, &off);
            ctx->PSSetShaderResources(1, 1, &p->bl_lv[bdepth].srv);
            ctx->PSSetShader(win_d3d_core_kind_ps(core, 4), NULL, 0);
            ctx->DrawInstanced(6, 1, 0, 0);
            ctx->IASetVertexBuffers(0, 1, &env->vbuf, &stride, &off);
            ctx->PSSetShaderResources(1, 1, &core->stand_srv);
          } else {
            p->encode_degraded = 1;
          }
        } else if (L.sigma > 0.0f && ensure_blur_py(p, L.w, L.h) && ensure_bl_comp_vbuf(p)) {
          static const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
          ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
          ctx->PSSetShaderResources(0, 3, none);
          ctx->VSSetShaderResources(0, 3, none);
          ctx->ClearRenderTargetView(p->bl_py[0].rt, zero);
          D3D11_BOX box = {(UINT)L.px0, (UINT)L.py0, 0, (UINT)(L.px0 + L.w), (UINT)(L.py0 + L.h), 1};
          ctx->CopySubresourceRegion(p->bl_py[0].t, 0, 0, 0, 0, p->bl_lv[bdepth].t, 0, &box);
          ctx->VSSetShader(core->pvs, NULL, 0);
          ctx->PSSetShader(core->pps, NULL, 0);
          ctx->IASetInputLayout(NULL);
          ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
          ctx->RSSetState(core->raster);
          float sc = (float)env->vscale;
          float sp = L.sigma * sc;
          int k = 0;
          while (k < 3 && sp / (float)(1 << (k + 1)) >= 2.0f) k++;
          int lw[4] = {L.w, 0, 0, 0}, lh[4] = {L.h, 0, 0, 0};
          for (int j = 1; j <= k; j++) {
            lw[j] = (lw[j - 1] + 1) / 2;
            lh[j] = (lh[j - 1] + 1) / 2;
            ctx->ClearRenderTargetView(p->bl_py[j].rt, zero);
            post_pass(p, &p->bl_py[j - 1], lw[j - 1], lh[j - 1], &p->bl_py[j], lw[j], lh[j], 1, 0, 0, 0);
          }
          float sk = sp / (float)(1 << k);
          float pre = k > 0 ? 0.75f * (1.0f - powf(0.25f, (float)k)) / 3.0f + 1.0f / 6.0f : 0.0f;
          float sg = sqrtf(sk * sk - pre > 0.0f ? sk * sk - pre : 0.0f);
          if (sg > 0.3f) {
            ctx->ClearRenderTargetView(p->bl_py[4].rt, zero);
            post_pass(p, &p->bl_py[k], lw[k], lh[k], &p->bl_py[4], lw[k], lh[k], 2, sg, 1, 0);
            ctx->ClearRenderTargetView(p->bl_py[k].rt, zero);
            post_pass(p, &p->bl_py[4], lw[k], lh[k], &p->bl_py[k], lw[k], lh[k], 2, sg, 0, 1);
          }
          ctx->PSSetShaderResources(0, 3, none);
          ctx->VSSetShaderResources(0, 3, none);
          cur_rtv = L.prev_rtv;
          p->cut_on = L.prev_cut_on;
          p->cut = L.prev_cut;
          main_state(p, cur_rtv, pw, ph);
          float comp[MB_INST];
          memcpy(comp, f + (size_t)start * MB_INST, MB_INST * sizeof(float));
          float d = (float)(1 << k);
          comp[0] = (float)L.px0 / sc;
          comp[1] = (float)L.py0 / sc;
          comp[2] = (float)L.w / sc;
          comp[3] = (float)L.h / sc;
          comp[4] = 0.0f;
          comp[5] = 4.0f;
          comp[6] = 0.0f;
          comp[7] = 0.0f;
          comp[8] = 1.0f;
          comp[9] = 1.0f;
          comp[10] = 1.0f;
          comp[12] = 0.0f;
          comp[13] = 0.0f;
          comp[14] = (float)L.w / (d * (float)p->bl_py[k].w);
          comp[15] = (float)L.h / (d * (float)p->bl_py[k].h);
          comp[20] = 0.0f; comp[21] = 0.0f; comp[22] = 0.0f; comp[23] = 0.0f;
          comp[32] = 0.0f; comp[33] = 0.0f; comp[34] = 0.0f; comp[35] = 0.0f;
          comp[36] = 0.0f; comp[37] = 0.0f; comp[38] = 0.0f; comp[39] = 0.0f;
          D3D11_MAPPED_SUBRESOURCE cm;
          if (SUCCEEDED(ctx->Map(p->bl_comp_vbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &cm))) {
            win_pack_insts((float *)cm.pData, comp, 1);
            ctx->Unmap(p->bl_comp_vbuf, 0);
            UINT stride = MB_INST * sizeof(float), off = 0;
            ctx->IASetVertexBuffers(0, 1, &p->bl_comp_vbuf, &stride, &off);
            ctx->PSSetShaderResources(1, 1, &p->bl_py[k].srv);
            ctx->PSSetShader(win_d3d_core_kind_ps(core, 4), NULL, 0);
            ctx->DrawInstanced(6, 1, 0, 0);
            ctx->IASetVertexBuffers(0, 1, &env->vbuf, &stride, &off);
            ctx->PSSetShaderResources(1, 1, &core->stand_srv);
          } else {
            p->encode_degraded = 1;
          }
        } else {
          if (L.sigma != 0.0f) p->encode_degraded = 1;
          cur_rtv = L.prev_rtv;
          p->cut_on = L.prev_cut_on;
          p->cut = L.prev_cut;
          main_state(p, cur_rtv, pw, ph);
        }
        start++;
        continue;
      }
      int32_t end = start + 1;
      while (end < count && (int)mb_inst_tid(f + end * MB_INST) == tid) end++;
      if (tid < 0) {
        int new_capture = (tid != bound);
        p->glass_drawn = 1;
        if (tid != bound) {
          shows = capture(p, cur_rtv, pw, ph, f, start, end, count, cur_rtv == target, pieces, bg, clear_win, clear_surface, donor_of, first_backdrop_stream);
          first_backdrop_stream = -1;
          bound = tid;
          // (a donor's capture kept for the bare words it serves further on, its slot pinned till the pass is done)
          if (shows && p->last_captured_slot >= 0 && p->last_captured_slot < MB_GLASS_SLOTS && is_donor_elig_tid(p, tid) &&
              n_donors < MB_MAX_DONORS && p->gsrv) {
            p->donor_slot_mask |= (1u << p->last_captured_slot);
            donors[n_donors].tid = tid;
            donors[n_donors].slot_idx = p->last_captured_slot;
            donors[n_donors].srv = p->gsrv;
            // (held by the pass itself: a later capture or lens of this frame that cannot have its levels frees the
            // glass's textures, glass_free -> win_d3d_passes_slots_free, while a bare word further on still draws from this one)
            p->gsrv->AddRef();
            memcpy(donors[n_donors].map, p->gu.map, sizeof p->gu.map);
            memcpy(donors[n_donors].uvc, p->gu.uvc, sizeof p->gu.uvc);
            n_donors++;
          }
          main_state(p, cur_rtv, pw, ph);
        }
        // merged liquid (merge > 0): the group as one shape, drawn once; unmerged liquid and frosted: each instance
        int gkind_raw = (int)(f[start * MB_INST + 5] + 0.5f);
        int merged_liquid = gkind_raw == 6 && f[start * MB_INST + 23] > 0.0f;
        int gkind = gkind_raw == 5 ? 5 : (gkind_raw == 6 ? (merged_liquid ? 6 : liquid_single_kind(f, start, end)) : -1);
        if (gkind_raw == 6 && env->test_liquid_ps_mode == 1) gkind = merged_liquid ? -1 : MB_KIND_LIQUID_SINGLE;
        else if (gkind_raw == 6 && env->test_liquid_ps_mode == 2) gkind = -1;
        ctx->PSSetShader(win_d3d_core_kind_ps(core, gkind), NULL, 0);
        if (shows) {
          if (cur_rtv == target && sf && ad_advance_cur_mask(p, sf, f, start, end, p->gu.gb, sf->ad_frame_serial, new_capture)) {
            ad_fill_gu(p, sf);
            ctx->UpdateSubresource(core->gbuf, 0, NULL, &p->gu, 0, 0);
          }
          int is_prog = (gkind_raw == 5 && f[start * MB_INST + 22] < -0.5f);
          if ((gkind_raw == 6 || is_prog) && p->gu.misc[1] > 0.5f) {
            int32_t lim = merged_liquid ? start + 1 : end;
            float saved_through = p->gu.misc[1];
            for (int32_t j = start; j < lim; j++) {
              p->gu.misc[1] = 2.0f;
              ctx->UpdateSubresource(core->gbuf, 0, NULL, &p->gu, 0, 0);
              ctx->OMSetBlendState(core->blend_hole, NULL, 0xffffffff);
              ctx->DrawInstanced(6, 1, 0, (UINT)j);
              p->gu.misc[1] = saved_through;
              ctx->UpdateSubresource(core->gbuf, 0, NULL, &p->gu, 0, 0);
              ctx->OMSetBlendState(core->blend, NULL, 0xffffffff);
              ctx->DrawInstanced(6, 1, 0, (UINT)j);
              p->encode_inst_submitted++;
            }
          } else {
            ctx->DrawInstanced(6, merged_liquid ? 1 : (UINT)(end - start), 0, (UINT)start);
            p->encode_inst_submitted += merged_liquid ? 1 : (end - start);
          }
        }
        start = end;
        continue;
      }
      // holes for native views (kind 9) apart, blended destination-out (blend_hole): transparent there
      // (liquid outside a capture keeps the general ps: merged kps[6] compiles out single-droplet shading)
      int kind = kind0, hole = kind == 9, own = kind != 6 && has_own_ps(kind);
      if (kind == 8) {
        int32_t child_n = (int32_t)(f[start * MB_INST + 12] + 0.5f);
        if (child_n < 0) child_n = 0;
        if (start + 1 + child_n > count) child_n = count - start - 1;
        const float *hb = f + (size_t)start * MB_INST;
        if (child_n <= 0 || hb[11] <= 0.001f || hb[2] <= 0.0f || hb[3] <= 0.0f) {
          start += 1 + child_n;
          continue;
        }
        p->glass_drawn = 1;
        float sc_f = (float)env->vscale;
        float blur_pt = fmaxf(hb[7], 0.0f);
        float refr_pt = fmaxf(hb[14], 0.0f);
        float margin = blur_pt * 3.0f + refr_pt + 4.0f;
        float x0 = hb[0], y0 = hb[1], x1 = hb[0] + hb[2], y1 = hb[1] + hb[3];
        float cx0 = 1e9f, cy0 = 1e9f, cx1 = -1e9f, cy1 = -1e9f;
        int c_has_rot = 0, c_any = 0;
        for (int32_t ci = start + 1; ci < start + 1 + child_n; ci++) {
          const float *cb_f = f + (size_t)ci * MB_INST;
          int ck = (int)(cb_f[5] + 0.5f);
          if (ck == 12 || cb_f[2] <= 0.0f || cb_f[3] <= 0.0f) continue;
          if (cb_f[32] != 0.0f) c_has_rot = 1;
          int has_tail = (ck == 0 && cb_f[23] < -0.5f && cb_f[21] == 0.0f && cb_f[22] == 0.0f);
          float grow = (ck == 2) ? (fabsf(cb_f[7]) * 3.0f + (cb_f[20] <= -2.5f ? 14.0f : 2.0f)) : (has_tail ? (cb_f[23] <= -2.5f ? 14.0f : 9.0f) : 1.0f);
          float bx0 = cb_f[0] - grow, by0 = cb_f[1] - grow;
          float bx1 = cb_f[0] + cb_f[2] + grow, by1 = cb_f[1] + cb_f[3] + grow;
          if (bx0 < x0) x0 = bx0;
          if (by0 < y0) y0 = by0;
          if (bx1 > x1) x1 = bx1;
          if (by1 > y1) y1 = by1;
          if (bx0 < cx0) cx0 = bx0;
          if (by0 < cy0) cy0 = by0;
          if (bx1 > cx1) cx1 = bx1;
          if (by1 > cy1) cy1 = by1;
          c_any = 1;
        }
        if (!c_any) {
          start += 1 + child_n;
          continue;
        }
        float bx0_lim = hb[0] - margin, by0_lim = hb[1] - margin;
        float bx1_lim = hb[0] + hb[2] + margin, by1_lim = hb[1] + hb[3] + margin;
        if (!c_has_rot && hb[32] == 0.0f) {
          float bpad = blur_pt * 3.0f + 2.0f;
          bx0_lim = fmaxf(bx0_lim, cx0 - bpad);
          by0_lim = fmaxf(by0_lim, cy0 - bpad);
          bx1_lim = fminf(bx1_lim, cx1 + bpad);
          by1_lim = fminf(by1_lim, cy1 + bpad);
          if (bx1_lim <= bx0_lim || by1_lim <= by0_lim) {
            start += 1 + child_n;
            continue;
          }
        } else {
          bx0_lim = x0 - margin; by0_lim = y0 - margin;
          bx1_lim = x1 + margin; by1_lim = y1 + margin;
        }
        float ox = floorf(bx0_lim * sc_f) / sc_f;
        float oy = floorf(by0_lim * sc_f) / sc_f;
        int lpw = (int)ceilf((bx1_lim - ox) * sc_f);
        int lph = (int)ceilf((by1_lim - oy) * sc_f);
        int max_w = pw > 2048 ? pw : 2048;
        int max_h = ph > 2048 ? ph : 2048;
        if (lpw < 1) lpw = 1;
        if (lph < 1) lph = 1;
        if (lpw > max_w) lpw = max_w;
        if (lph > max_h) lph = max_h;
        // (a lens whose head, the one instance it draws onto the target, misses the part being drawn: neither its
        // children drawn nor it, unless adaptive ink after it, before the next glass or drawn lens, can reach the part
        // and would read the backdrop and state it leaves bound; past a blur layer's bounds, whose cut differs, any)
        int can_cull_lens = p->cut_on && !inst_in_px_rect(hb, sx, sy, (int)p->cut.left, (int)p->cut.top, (int)p->cut.right,
                                                       (int)p->cut.bottom);
        int cut_changed = 0;
        for (int32_t j = start + 1 + child_n; can_cull_lens && j < count; j++) {
          const float *jb = f + (size_t)j * MB_INST;
          int jk = (int)(jb[5] + 0.5f);
          if ((int)mb_inst_tid(jb) < 0) break;
          if (jk == 8) {
            int32_t cn = (int32_t)(jb[12] + 0.5f);
            if (cn < 0) cn = 0;
            if (j + 1 + cn > count) cn = count - j - 1;
            if (cn > 0 && jb[11] > 0.001f && jb[2] > 0.0f && jb[3] > 0.0f) break;
            j += cn;
            continue;
          }
          if (jk == 14 || jk == 15) {
            cut_changed = 1;
            continue;
          }
          if ((jk == 1 || jk == 3 || jk == 7 || jk == 10 || jk == 11 || jk == 18) && jb[23] > 0.0f &&
              (cut_changed || inst_in_px_rect(jb, sx, sy, (int)p->cut.left, (int)p->cut.top, (int)p->cut.right,
                                              (int)p->cut.bottom)))
            can_cull_lens = 0;
        }
        if (can_cull_lens) {
          start += 1 + child_n;
          continue;
        }
        if (!ensure_lens_levels(p, lpw, lph)) {
          p->encode_degraded = 1;
          // (glass_free unbound every slot, the atlas's too, and the capture: the pipeline bound again for what
          // follows, the next glass captured anew)
          main_state(p, cur_rtv, pw, ph);
          start += 1 + child_n;
          continue;
        }
        // Pass 1: render children into lens_lv[0]
        ID3D11ShaderResourceView *none[3] = {NULL, NULL, NULL};
        ctx->PSSetShaderResources(0, 3, none);
        ctx->VSSetShaderResources(0, 3, none);
        float zclear[4] = {0, 0, 0, 0};
        ctx->OMSetRenderTargets(1, &p->lens_lv[0].rt, NULL);
        ctx->ClearRenderTargetView(p->lens_lv[0].rt, zclear);
        D3D11_VIEWPORT lvp = {0, 0, (float)lpw, (float)lph, 0, 1};
        ctx->RSSetViewports(1, &lvp);
        ctx->RSSetState(core->raster);
        struct { float vp[2]; float scale; float inv_atlas; float origin[2]; float pad2[2]; float blur_layer, gamut_flags, inv_atlas_y, pad; } lu = {
          {(float)lpw / sc_f, (float)lph / sc_f}, sc_f, pass_inv_atlas(env), {ox, oy}, {(float)env->atlas_side, env->text_tuning}, 0.0f, 0.0f, pass_inv_atlas_y(env), 0.0f};
        ctx->UpdateSubresource(core->ubuf, 0, NULL, &lu, 0, 0);
        ctx->PSSetShaderResources(0, 1, &env->atlas_srv);
        ctx->VSSetShaderResources(2, 1, &core->stand_srv);
        ctx->PSSetShaderResources(2, 1, &core->stand_srv);
        int32_t cs = start + 1, cend_all = start + 1 + child_n;
        while (cs < cend_all) {
          int ctid = (int)mb_inst_tid(f + cs * MB_INST);
          int ck = (int)(f[cs * MB_INST + 5] + 0.5f);
          if (ck == 5 || ck == 6 || ck == 8 || ck == 9 || ck == 12 || ck == 14 || ck == 15 || ctid < 0) {
            cs++;
            continue;
          }
          int cown = has_own_ps(ck);
          int32_t ce = cs + 1;
          while (ce < cend_all && (int)mb_inst_tid(f + ce * MB_INST) == ctid) {
            int kk = (int)(f[ce * MB_INST + 5] + 0.5f);
            if (kk == 5 || kk == 6 || kk == 8 || kk == 9 || kk == 12 || kk == 14 || kk == 15) break;
            if (cown ? kk != ck : has_own_ps(kk)) break;
            ce++;
          }
          // (an offscreen layer is no lens's child: none)
          ID3D11ShaderResourceView *ct = ctid > MB_LAYER_TEX ? NULL : ctid ? pass_srv(p, ctid) : core->stand_srv;
          if (ctid > MB_STREAM_TEX && !ct) { cs = ce; continue; }
          if (ctid > 0 && ctid <= MB_STREAM_TEX && !ct) p->encode_missing = 1;
          ctx->PSSetShaderResources(1, 1, ct ? &ct : &core->stand_srv);
          ctx->PSSetShader(cown ? win_d3d_core_kind_ps(core, ck) : core->ps, NULL, 0);
          ctx->DrawInstanced(6, (UINT)(ce - cs), 0, (UINT)cs);
          cs = ce;
        }
        // Pass 2: optional downsample + separable Gaussian blur in BGRA8 (matching apple_render.m)
        int llw[3], llh[3];
        llw[0] = lpw; llh[0] = lph;
        for (int j = 1; j <= 2; j++) { llw[j] = (llw[j - 1] + 1) / 2; llh[j] = (llh[j - 1] + 1) / 2; }
        float sp = blur_pt * sc_f;
        int lk = 0;
        if (sp >= 2.4f) lk = 1;
        while (lk < 2 && sp / (float)(1 << (lk + 1)) >= 2.0f) lk++;
        float sk_f = sp / (float)(1 << lk);
        float pre = lk > 0 ? 0.75f * (1.0f - powf(0.25f, (float)lk)) / 3.0f + 1.0f / 6.0f : 0.0f;
        float sg = sqrtf(fmaxf(sk_f * sk_f - pre, 0.0f));
        if (sp > 0.25f) {
          ctx->OMSetBlendState(NULL, NULL, 0xffffffff);
          ctx->IASetInputLayout(NULL);
          ctx->VSSetShader(core->pvs, NULL, 0);
          ctx->PSSetShader(core->pps, NULL, 0);
          for (int j = 1; j <= lk; j++) {
            post_pass(p, &p->lens_lv[j - 1], llw[j - 1], llh[j - 1], &p->lens_lv[j], llw[j], llh[j], 1, 0.0f, 0.0f, 0.0f);
          }
          if (sg > 0.3f) {
            post_pass(p, &p->lens_lv[lk], llw[lk], llh[lk], &p->lens_lv[3], llw[lk], llh[lk], 2, sg, 1.0f, 0.0f);
            post_pass(p, &p->lens_lv[3], llw[lk], llh[lk], &p->lens_lv[lk], llw[lk], llh[lk], 2, sg, 0.0f, 1.0f);
          }
        } else {
          lk = 0;
        }
        // Pass 3: composite refracted & SDF-clipped foreground lens onto cur_rtv
        ctx->UpdateSubresource(core->ubuf, 0, NULL, &u, 0, 0);
        memset(&p->gu, 0, sizeof p->gu);
        float W = (float)p->lens_lv[lk].w, H = (float)p->lens_lv[lk].h, d_lv = (float)(1 << lk);
        p->gu.map[0] = sc_f / d_lv / W; p->gu.map[1] = sc_f / d_lv / H;
        p->gu.map[2] = -(ox * sc_f) / d_lv / W; p->gu.map[3] = -(oy * sc_f) / d_lv / H;
        p->gu.uvc[0] = 0.5f / W; p->gu.uvc[1] = 0.5f / H;
        p->gu.uvc[2] = ((float)llw[lk] - 0.5f) / W; p->gu.uvc[3] = ((float)llh[lk] - 0.5f) / H;
        p->gsrv = p->lens_lv[lk].srv;
        main_state(p, cur_rtv, pw, ph);
        ctx->PSSetShader(win_d3d_core_kind_ps(core, 8), NULL, 0);
        ctx->DrawInstanced(6, 1, 0, (UINT)start);
        p->encode_inst_submitted++;
        p->encode_lens_drawn++;
        start += 1 + child_n;
        continue;
      }
      int fast_rect = !hole && tid == 0 && kind == 0 && core->rect_ps && !env->fast_rect_off && is_simple_rect(f, start);
      // (kinds without their own pixel shader one run, as before; bare adaptive words a donor serves (donor_of below
      // 0) a run of their own, drawn over its capture)
      int run_donor = donor_of ? donor_of[start] : 0;
      end = start + 1;
      while (end < count && (int)mb_inst_tid(f + end * MB_INST) == tid) {
        int k = (int)(f[end * MB_INST + 5] + 0.5f);
        if (k == 8 || k == 14 || k == 15) break;
        if ((k == 9) != hole || (own ? k != kind : (k != 6 && has_own_ps(k)))) break;
        if (!hole && tid == 0 && kind == 0 && core->rect_ps && !env->fast_rect_off && is_simple_rect(f, end) != fast_rect) break;
        if ((donor_of ? donor_of[end] : 0) != run_donor) break;
        end++;
      }
      // (a hole's image is its view's, packages/hostapi/src/host.pion view_tex_base + its id: the view is under the canvas here)
      ID3D11ShaderResourceView *t = hole ? core->stand_srv
                                    : tid ? pass_srv(p, tid) : core->stand_srv;
      // (a stream or offscreen layer with no texture yet: nothing, not the atlas)
      if (!hole && tid > MB_STREAM_TEX && !t) {
        start = end;
        continue;
      }
      if (is_backdrop_stream_ready(p, kind, tid)) {
        if (first_backdrop_stream < 0) first_backdrop_stream = start;
        bound = 0;
        start = end;
        continue;
      }
      if (!hole && tid > 0 && tid <= MB_STREAM_TEX && !t) p->encode_missing = 1;
      ID3D11PixelShader *run = fast_rect ? core->rect_ps : own ? win_d3d_core_kind_ps(core, kind) : core->ps;
      if (kind == 6 && env->test_liquid_ps_mode == 2) run = core->ps;
      else if (kind == 6 && env->test_liquid_ps_mode == 3) run = win_d3d_core_kind_ps(core, 6);
      int swapped_donor = 0;
      float prev_map_d[4], prev_uvc_d[4];
      if (run_donor < 0) {
        for (int di = 0; di < n_donors; di++) {
          if (donors[di].tid != run_donor || !donors[di].srv) continue;
          memcpy(prev_map_d, p->gu.map, sizeof p->gu.map);
          memcpy(prev_uvc_d, p->gu.uvc, sizeof p->gu.uvc);
          memcpy(p->gu.map, donors[di].map, sizeof p->gu.map);
          memcpy(p->gu.uvc, donors[di].uvc, sizeof p->gu.uvc);
          ctx->UpdateSubresource(core->gbuf, 0, NULL, &p->gu, 0, 0);
          ID3D11ShaderResourceView *dsrv = donors[di].srv;
          if (env->on_donor_bound) env->on_donor_bound(env->user, dsrv);
          ctx->VSSetShaderResources(2, 1, &dsrv);
          ctx->PSSetShaderResources(2, 1, &dsrv);
          swapped_donor = 1;
          break;
        }
      }
      if (!p->cut_on) {
        ctx->PSSetShaderResources(1, 1, t ? &t : &core->stand_srv);
        ctx->PSSetShader(run, NULL, 0);
        if (hole) ctx->OMSetBlendState(core->blend_hole, NULL, 0xffffffff);
        if (hole) ctx->DrawInstanced(6, (UINT)(end - start), 0, (UINT)start);
        else draw_banded(p, f, start, end, count, pw, ph, run);
        p->encode_inst_submitted += end - start;
        if (hole) ctx->OMSetBlendState(core->blend, NULL, 0xffffffff);
      } else {
        // only the stretches of the run that can reach the cut, a gap of fewer than MB_CULL_SPLIT_GAP left out
        // instances kept in (one draw, not many small ones)
        int rx0 = (int)p->cut.left, ry0 = (int)p->cut.top, rx1 = (int)p->cut.right, ry1 = (int)p->cut.bottom;
        int bound_run = 0;
        int32_t cur = start;
        while (cur < end) {
          while (cur < end && !inst_in_px_rect(f + (size_t)cur * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) cur++;
          if (cur >= end) break;
          int32_t lo = cur, hi = cur + 1;
          int32_t j = hi;
          while (j < end) {
            if (inst_in_px_rect(f + (size_t)j * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) {
              hi = j + 1;
            } else if (j - hi + 1 >= MB_CULL_SPLIT_GAP) {
              break;
            }
            j++;
          }
          if (!bound_run) {
            ctx->PSSetShaderResources(1, 1, t ? &t : &core->stand_srv);
            ctx->PSSetShader(run, NULL, 0);
            if (hole) ctx->OMSetBlendState(core->blend_hole, NULL, 0xffffffff);
            bound_run = 1;
          }
          if (hole) ctx->DrawInstanced(6, (UINT)(hi - lo), 0, (UINT)lo);
          else draw_banded(p, f, lo, hi, count, pw, ph, run);
          p->encode_inst_submitted += hi - lo;
          cur = j + 1;
        }
        if (bound_run && hole) ctx->OMSetBlendState(core->blend, NULL, 0xffffffff);
      }
      if (swapped_donor) {
        memcpy(p->gu.map, prev_map_d, sizeof p->gu.map);
        memcpy(p->gu.uvc, prev_uvc_d, sizeof p->gu.uvc);
        ctx->UpdateSubresource(core->gbuf, 0, NULL, &p->gu, 0, 0);
        ID3D11ShaderResourceView *bsrv = p->gsrv ? p->gsrv : core->stand_srv;
        ctx->VSSetShaderResources(2, 1, &bsrv);
        ctx->PSSetShaderResources(2, 1, &bsrv);
      }
      start = end;
    }
    for (int di = 0; di < n_donors; di++) {
      if (donors[di].srv) donors[di].srv->Release();
      donors[di].srv = NULL;
    }
    n_donors = 0;
    p->donor_slot_mask = 0;
  }
  p->encode_missing |= missing_before;
  if (p->cut_on) ctx->RSSetState(core->raster);
  p->cut_on = 0;
}


// ---- what a host or another consumer calls ----

// A surface's state's textures let go of, and what each slot followed forgotten.
static inline void win_d3d_surface_state_release(WinD3DSurfaceState *s) {
  if (!s) return;
  for (int i = 0; i < 2; i++) {
    level_release(&s->ad_tex[i]);
    level_release(&s->veil_tex[i]);
  }
  level_release(&s->ad_peak_tex);
  win_d3d_ad_forget(s);
}

// Glass's own textures let go of where a level cannot be had (made again at the size the next capture needs, its blur
// the same to the byte; the slots' as they are next seen): as the host says (each of its surfaces'), else the shared
// ones and the surface's own. Unbound first where a pass or the glass's draw left them (t0-t2): the context holds what
// is bound till it is bound again.
static inline void glass_free(WinD3DPasses *p) {
  if (p->e->glass_free) {
    p->e->glass_free(p->e->user);
    return;
  }
  win_d3d_passes_glass_free_shared(p);
  if (p->e->ctx) win_d3d_surface_state_release(p->e->surface);
}

// Passes made ready to draw with `env` (kept, not copied: it outlives them and its host fills it before each call).
static inline void win_d3d_passes_init(WinD3DPasses *p, const WinD3DPassEnv *env) {
  memset(p, 0, sizeof *p);
  p->e = env;
  p->last_captured_slot = -1;
  p->ad_mode = 1;
  p->ad_backdrop_changed = 1;
}

// Everything the passes hold let go of (their textures, buffer and memory; unbound from the context first), what they
// say and are told kept: drawn with again, they make what they need anew. Again, nothing more.
static inline void win_d3d_passes_release(WinD3DPasses *p) {
  if (!p || !p->e) return;
  p->damage_pins.mask = 0;
  p->donor_slot_mask = 0;
  if (p->e->ctx) p->e->ctx->OMSetRenderTargets(0, NULL, NULL);
  win_d3d_passes_glass_free_shared(p);
  for (int j = 0; j < 5; j++) level_release(&p->lv[j]);
  for (int j = 0; j < 4; j++) level_release(&p->lens_lv[j]);
  p->lv_w = p->lv_h = p->lens_w = p->lens_h = 0;
  p->gsrv = NULL;
  win_d3d_passes_blur_layers_release(p);
  if (p->bl_comp_vbuf) p->bl_comp_vbuf->Release();
  p->bl_comp_vbuf = NULL;
  free(p->donor_of_buf);
  p->donor_of_buf = NULL;
  p->donor_of_cap = 0;
  p->donor_plan_ok = p->donor_plan_ready = p->donor_delegated_count = p->donor_elig_n = 0;
}

#endif  // INVAR_WIN_D3D_PASSES_H
