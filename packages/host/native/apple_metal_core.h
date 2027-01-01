// Metal renderer: one instanced quad per scene instance (some drawn in strips: bands.h), by one shader made a pipeline
// for each kind it draws most (kind_pipe).
#import "apple.h"
#include "invar_env.h"
#include "corner_sl.h"
#include "contained.h"
#include "bands.h"
#include "atlas_pages.h"
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <zlib.h>
#import "apple_shaders_baked.h"

// the numbers of an instance (packages/ui/src/scene.pion)
#define MB_INST 64
#include "glass_damage.h"

static id<MTLDevice> dev;
static id<MTLRenderPipelineState> mpipe;
static id<MTLRenderPipelineState> rpipe_off;
// fast path for simple axis-aligned, sharp-cornered, borderless rectangles (frect)
static id<MTLRenderPipelineState> rpipe_rect;
static id<MTLRenderPipelineState> rpipe_rect_off;
// a list's rects and words of the words' atlas taking turns, one pipeline for both (vfast_ui + ffast_ui,
// is_fast_ui_inst); nil where it did not compile: each drawn by its own kind's, as before
static id<MTLRenderPipelineState> rpipe_ui;
static id<MTLRenderPipelineState> rpipe_ui_off;
// the frame's ground in a part drawn again (ring_put's instance after the frame's): written, not blended
static id<MTLRenderPipelineState> hpipe;
// holes for native views (kind 9): destination-out, the hole's cover taken out of what is under it
static id<MTLRenderPipelineState> hopipe;
// a ground's flat middle (bands.h mb_pieces)
static id<MTLRenderPipelineState> fpipe;
// the words' glyphs (R8) and colour glyphs (RGBA), arrays of square pages (apple.h, atlas_pages.h); what stands in a
// texture2d slot nothing is bound to (an instance with no picture): 1 texel, clear; and in the colour glyphs' slot
// until the first colour glyph is put in (catlas made then, not before: most apps draw none), a page of 1 texel, clear
static id<MTLTexture> atlas, catlas, stand_tex, stand_catlas;
// What of a frame is said to differ from the frame before (partial redraw, below): told at all, all of it, or its parts.
#define MB_PARTS 8
// the captures of glass over native views a frame has at most (glass_through)
#define MB_THROUGH 16
typedef struct {
  int told, whole, n, glass_closure;
  double r[MB_PARTS][4];
} MBDirty;

@class MBFrame, MBInstBuf;
// What is a window's own (mac_app.m: the windows of one run, each its view and its layer; the device, the queue, the
// pipelines, the atlases and the ring of instance buffers are all the windows'). The main thread's: its layer and its
// size (mb_render_set_size's); the last frame, kept for snapshots and compared with the next (its instances and ground:
// keep_last's); the frame last handed to be shown: its size, and whether it shows a stream (whose pictures change under
// the same instances); what was said to differ since (`said`). The presenting queue's (present_q): the canvas its frames
// are drawn into, whether it holds the last drawn; the frame waiting to be drawn (`pending`, under present_mu) and
// whether a drawing of it is queued; whether a frame found no drawable (`missed`: the next is not skipped as shown). Put
// in place for a window by mb_render_use.
#define MB_ADAPTIVE_MAX 16
#define MB_AD_PEAK_W 32
#define MB_AD_TAU 0.070
#define MB_AD_SETTLE_SEC 0.42
#define MB_AD_MATCH_DIST 64.0
// Settling ended early once the state stops easing (ad_conv): a slot's update read back (blitted into a ring of
// small shared buffers, compared when its command buffer completes, no wait) only once what is behind it has held still
// this long (ad_rb_wanted), and with a frame's dt at least MB_AD_RB_MIN_DT (an easing step under that might round to
// no change in 16 bits before it is there: its texel then the same, taken for settled).
#define MB_AD_RB_N 3
#define MB_AD_RB_HOLD_SEC 0.06
#define MB_AD_RB_MIN_DT 0.004

typedef struct {
  int active;
  float cx, cy, hx, hy;
  int is_dark;
  int is_inverting;
  int through;
  float tint_a;
  double settle_left;
  double since_change;     // seconds elapsed since the slot's backdrop/mode last changed
  uint64_t since_serial;   // frame serial whose dt was last added to since_change
  uint64_t settle_serial;  // the frame its settling began (ad_conv at or past it: settled)
  uint64_t cap_gen;        // the blur it sampled last (slots' gen): another one, even one kept, is another backdrop
  uint64_t updated_serial;
  uint64_t seen_serial;
} MBAdSlot;

// A bare adaptive word's state over time (packages/ui glass.pion bare_text_who; fveil): its slot's texel in veil_tex,
// which side of grey its one ink is on eased (tau 90 ms) as what is behind it changes, not flipped.
#define MB_VEIL_MAX 32
#define MB_VEIL_TAU 0.09
#define MB_VEIL_SETTLE_SEC 0.5
typedef struct {
  float who;
  int is_new;
  uint64_t seen_serial, updated_serial;
  double settle_left;
  float cx, cy, hx, hy;
} MBVeilSlot;

typedef struct {
  CAMetalLayer *layer;
  double w, h, scale;
  // (the last frame: last_buf holds it, `inst` and `cap` its buffer's as it is set (last_set), read only; a frame handed
  // to be shown with it holds the same)
  MBInstBuf *last_buf;
  const float *inst;
  int32_t count;
  uint32_t last_scan_flags;
  size_t cap;
  double bg[3];
  double shown_w, shown_h, shown_scale;
  int win_shown_ok, shown_streams;
  MBDirty said;
  id<MTLTexture> cv;
  int cv_ok;
  MBFrame *pending;
  int queued;
  // (the presenting queue waiting on nextDrawable for the window's frame: draw_frame off the main thread alone; read
  // by mb_render_present_busy_of)
  atomic_int waiting_drawable;
  // when a frame of its was last shown with the main thread's transaction for its own sake, s (apple_render.m
  // tx_rest_s)
  double with_tx_at;
  // till when none of its frames is seen, s, 0 or past: each as soon as it is drawn (mb_render_hold); and the last such
  // time one was presented for (the presenting queue's)
  double held_till, presented_for;
  atomic_int missed;
  atomic_int gpu_failed;
  atomic_int gpu_fail_streak;
  atomic_int drop_streak;
  _Atomic uint64_t gpu_backoff_until_us;
  int clear;  // window drawn on transparent ground (mb_render_set_clear)
  int screen_p3;  // 1 when this window's display can represent Display P3
  int gamut_p3;  // 1 when Display P3 opt-in is active on this window's layer & shaders
  id<MTLTexture> ad_tex[2];
  id<MTLTexture> ad_peak_tex;
  int ad_cur;
  MBAdSlot ad_slots[MB_ADAPTIVE_MAX];
  uint32_t ad_cur_mask;
  double ad_last_time;
  uint64_t ad_frame_serial;
  atomic_int ad_settling;
  atomic_int ad_drawing;
  atomic_int ad_has_adaptive;
  MBDirty ad_settle_dirty;
  // (the read back ring's buffers; which are busy, and each slot's last frame whose update left its state as it was,
  // live outside the window: win_ad_rb_busy, win_ad_conv_serial)
  id<MTLBuffer> ad_rb[MB_AD_RB_N];
  id<MTLTexture> ad_rb_tex[MB_AD_RB_N];
  int ad_rb_i, ad_rb_cur;
  unsigned ad_rb_cur_tok;  // the token ad_rb_cur's ring slot was taken with (win_ad_rb_busy)
  uint32_t ad_track_mask;
  int last_through_n, last_has_ext_tex;
  float last_through_tid[MB_THROUGH];
  // whether its last frame with a hole told the views frosts (glass_through): a frame with no hole lets them go only then
  int had_frost;
  // How the window's frames are made, for what the screen does with them (present_settle.h; the main thread's): its
  // continuity, whether frames were let go as showing nothing new since the last handed over, the size it was drawn
  // at, how the next frame is made as its tick said it (mb_render_frame_motion: taken by that frame, or put back by a
  // tick that makes none: ps_next_clear) and the display's top rate as its last tick said it (kept for its frames made
  // outside a tick). What the presenting queue and Metal's threads touch lives outside it (win_ps, win_ps_said).
  int64_t ps_gen;
  int ps_quiet;
  int ps_tw, ps_th;
  double ps_next_period_s, ps_top_hz, ps_last_vsync_s;
  MBFrameLink ps_next_link;
  int ps_next_follows, ps_next_paced, ps_next_fallback;
  uint64_t last_atlas_seq;
  uint64_t shown_atlas_overwrite_seq;
  id<MTLTexture> veil_tex[2];
  int veil_cur;
  MBVeilSlot veil_slots[MB_VEIL_MAX];
  int veil_any_active;
} MBRenderWin;
static MBRenderWin render_wins[MB_WINS] = {[0 ... MB_WINS - 1] = {.w = 800, .h = 600, .scale = 2, .ad_rb_cur = -1}};
static MBRenderWin *rw = &render_wins[0];
static atomic_int color_gamut_requested = 0;  // 0 = sRGB (default), 1 = Display P3 opt-in
static int at_gamut_p3 = 0;
static atomic_int offscreen_gamut_mode = -1;
static os_unfair_lock present_mu = OS_UNFAIR_LOCK_INIT;

// Monotonic per-slot close generation incremented ONLY by mb_render_forget() so Metal completion handlers can
// distinguish a closed window slot from transient adaptive-readback resets (glass_free/memory_warning). Bumped before
// the slot's reset under present_mu, so a handler that finds it unchanged under present_mu (gpu_record_frame) writes
// before that reset, never after it.
static atomic_uint win_forget_epoch[MB_WINS];

// Adaptive readback epoch kept outside `MBRenderWin` so `mb_render_forget()` can reset `*w` without ever
// non-atomically zeroing the epoch under an in-flight Metal completion handler.
static atomic_uint win_ad_rb_epoch[MB_WINS];
// What a read back's completion handler writes, kept outside `MBRenderWin` for the same reason: the handler never
// touches `*w`, which `mb_render_forget()` resets (non-atomically) for the window given the slot next. A ring slot is
// busy while it holds the nonzero token it was taken with (ad_rb_take); the handler gives it back only if it still
// holds that token (ad_rb_give), so one late for a window let go of never frees the ring slot of the window given its
// place. Each adaptive slot's last frame whose update left its state as it was (written as a command buffer completes);
// a late write is never taken for the next window's, as its frames' serials go on from the last one's.
static atomic_uint win_ad_rb_busy[MB_WINS][MB_AD_RB_N];
static _Atomic uint64_t win_ad_conv_serial[MB_WINS][MB_ADAPTIVE_MAX];
static atomic_uint ad_rb_tok_seq;
static inline atomic_uint *ad_rb_busy_slot(const MBRenderWin *w, int idx) {
  return &win_ad_rb_busy[w - render_wins][idx];
}
static inline _Atomic uint64_t *ad_conv(const MBRenderWin *w) { return win_ad_conv_serial[w - render_wins]; }
static inline unsigned ad_rb_take(atomic_uint *slot) {
  unsigned tok;
  do tok = atomic_fetch_add_explicit(&ad_rb_tok_seq, 1, memory_order_relaxed) + 1;
  while (!tok);
  atomic_store(slot, tok);
  return tok;
}
static inline void ad_rb_give(atomic_uint *slot, unsigned tok) {
  if (tok) atomic_compare_exchange_strong(slot, &tok, 0);
}
static void dirty_add(MBDirty *d, double x, double y, double w, double h) {
  d->told = 1;
  if (w < 0 || h < 0) {
    d->whole = 1;
  } else {
    mb_dirty_part_add(d->r, &d->n, MB_PARTS, x, y, w, h);
  }
}

static atomic_int atlas_held[2] = {1, 1};
// glass (packages/ui/src/glass.pion): the passes that blur what is under it (into the copy, 8 bits a channel, and into the rest,
// half floats), the copies they work in (level j is 1/2^j of the largest capture yet, the glass and the blur's margin
// round it, not of the target: a composer's strip, not the window; tmp for a Gaussian's first half), the GPU's time of
// the last frame done
#ifdef MB_REMOTE_UPLOAD
static id<MTLRenderPipelineState> csub_mask;
#endif
static id<MTLRenderPipelineState> ppipe, ppipe_deep, cpipe, csub_bgra, csub_rgba, csub_deep, adpipe, adpeakpipe, veilpipe;
static id<MTLTexture> lv[4], ltmp;
static int lv_w, lv_h;
static double ad_fixed_dt = 0.0;
// The size, in points, and the pixels a point of the frame being drawn (encode and what it draws by): its MBFrame's on
// present_q, the window's or a picture's own (read_of) on the main thread.
static double at_w = 800, at_h = 600, at_scale = 2;
// The host borrows its frame's snapshot while drawing. The remote renderer supplies its own dictionary.
#ifdef MB_FRAME_TEX_TABLE
static const MBFrameTexTable *at_texs;
#else
static NSDictionary<NSNumber *, id> *at_texs;
#endif

static NSString *shader_src = @
"#include <metal_stdlib>\n"
"using namespace metal;\n"
"// the kind of what this pipeline draws, fixed (kind_pipe); -1 any, as the instance says\n"
"constant int one_kind [[function_constant(0)]];\n"
"// scene.pion's 64 numbers: clip the square it is cut to, hard (x0 y0 x1 y1); rclip, rc and rs the rounded rect it is\n"
"// cut to as well, whole (its rect, its corners' radii, how smooth they are; none where rc is 0); rot how it is turned\n"
"// (radians, about rot.yz; its clip where it is drawn when rot.w is 1); rr a box's corners' radii (top left, top\n"
"// right, bottom right, bottom left); oclip, orc, ors a second rounded rect it is cut to, as rclip, rc, rs (none where\n"
"// orc is 0; cut out of it where orc is below 0); fade where it fades out towards a cut\n"
"// (from its top: 0 at x, whole y below it; from its foot: 0 at z, whole w above it; none where y, w are 0), fadex\n"
"// the same across (from its left, from its right)\n"
"struct Inst { float4 rect; float4 p; float4 color; float4 c2; float4 clip; float4 pad; float4 rc; float4 rs; float4 rot; float4 rr; float4 oclip; float4 orc; float4 ors; float4 fade; float4 fadex; float4 rclip; };\n"
"// (text_gamma: mb_text_cov's exponent for dark words, mb_text_dark_gamma below; 1 leaves every cover bare)\n"
"// (gamut_flags bitmask: bit 0 = target Display P3 luma/dither, bit 1 = external tex P3->sRGB, bit 2 = external tex sRGB->P3)\n"
"struct U { float2 vp; float scale; float text_gamma; float2 origin; float blur_layer; float gamut_flags; };\n"
"// glass: where a point's backdrop is in the blurred copy (uv = p * map.xy + map.zw, kept in uvc), a liquid group's\n"
"// bounds, shapes and corners, how many (misc.x); misc.y 1 where what it copied of a native view's hole is let through\n"
"// (glass_through)\n"
"struct G { float4 map; float4 uvc; float4 gb; float4 shape[8]; float4 rad[8]; float4 misc; float4 ad_box[16]; float4 ad_meta; };\n"
"struct VOut { float4 pos [[position]]; float2 rot_cs [[flat]]; float4 color [[flat]]; float2 pq; float4 rect_px [[flat]]; float2 origin_px [[flat]]; uint iid [[flat]]; uint clip_flags [[flat]]; float2 ad [[flat]]; };\n"
"// A point c in pixels at scale s, quantized to a 64th of one (damage scroll_shift.pion shift_q64): moved whole pixels,\n"
"// it moves by exactly those, however c rounded in Float32, so a pixel is cut, covered and sampled the same. Left c * s\n"
"// where 64ths of it would leave Float32's whole numbers (past 200000 px) or s is out of reason (no clip's 1e9 bounds).\n"
"static float mb_qpx(float c, float s) {\n"
"  float p = c * s;\n"
"  if (!(s >= 1.0e-3 && s <= 1.0e4 && abs(p) <= 200000.0)) return p;\n"
"  return floor(p * 64.0 + 0.5) / 64.0;\n"
"}\n"
"static float4 mb_qpx4(float4 c, float s) { return float4(mb_qpx(c.x, s), mb_qpx(c.y, s), mb_qpx(c.z, s), mb_qpx(c.w, s)); }\n"
"// Whether a framed picture's rounded clip lies within its rect (then it takes no edge of its own): unturned, in pixels\n"
"// as its rect_px and the clip quantized (damage span_shift.pion span_pic_inside), the same moved whole pixels\n"
"static bool mb_pic_holds_clip(float4 rect, float4 rclip, float4 rect_px, float turn, float s) {\n"
"  if (turn != 0.0) return all(rclip.xy >= rect.xy) && all(rclip.zw <= rect.xy + rect.zw);\n"
"  float4 cq = mb_qpx4(rclip, s);\n"
"  return all(cq.xy >= rect_px.xy) && all(cq.zw - rect_px.xy <= rect_px.zw);\n"
"}\n"
"static float4 backdrop4(texture2d<float> bd, constant G& g, float2 p) {\n"
"  constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
"  float2 uv = clamp(p * g.map.xy + g.map.zw, g.uvc.xy, g.uvc.zw);\n"
"  return bd.sample(s, uv, level(0));\n"
"}\n"
"static float3 backdrop(texture2d<float> bd, constant G& g, float2 p) { return backdrop4(bd, g, p).rgb; }\n"
"static float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
"static float3 mb_luma_weights(float gamut_flags) {\n"
"  return (int(gamut_flags + 0.5) & 1) != 0 ? float3(0.2289746, 0.6917385, 0.0792869) : float3(0.2126, 0.7152, 0.0722);\n"
"}\n"
"static float mb_srgb_to_lin_1(float v) {\n"
"  return v <= 0.04045 ? v / 12.92 : pow(max((v + 0.055) / 1.055, 0.0), 2.4);\n"
"}\n"
"static float mb_lin_to_srgb_1(float v) {\n"
"  float x = clamp(v, 0.0, 1.0);\n"
"  return x <= 0.0031308 ? x * 12.92 : 1.055 * pow(x, 1.0 / 2.4) - 0.055;\n"
"}\n"
"static float3 mb_srgb_to_p3(float3 c) {\n"
"  float3 l = float3(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));\n"
"  float3 p = float3(\n"
"    0.8224619687 * l.r + 0.1775380313 * l.g,\n"
"    0.0331941989 * l.r + 0.9668058011 * l.g,\n"
"    0.0170826307 * l.r + 0.0723974407 * l.g + 0.9105199286 * l.b\n"
"  );\n"
"  return float3(mb_lin_to_srgb_1(p.r), mb_lin_to_srgb_1(p.g), mb_lin_to_srgb_1(p.b));\n"
"}\n"
"static float4 mb_srgb_premul_to_p3(float4 p) {\n"
"  if (p.a <= 1e-5) return p;\n"
"  float3 unp = clamp(p.rgb / p.a, 0.0, 1.0);\n"
"  return float4(mb_srgb_to_p3(unp) * p.a, p.a);\n"
"}\n"
"static float3 mb_p3_to_srgb(float3 c) {\n"
"  float3 l = float3(mb_srgb_to_lin_1(c.r), mb_srgb_to_lin_1(c.g), mb_srgb_to_lin_1(c.b));\n"
"  float3 s = float3(\n"
"    1.2249401763 * l.r - 0.2249401763 * l.g,\n"
"    -0.0420569547 * l.r + 1.0420569547 * l.g,\n"
"    -0.0196375546 * l.r - 0.0786360456 * l.g + 1.0982736002 * l.b\n"
"  );\n"
"  return float3(mb_lin_to_srgb_1(s.r), mb_lin_to_srgb_1(s.g), mb_lin_to_srgb_1(s.b));\n"
"}\n"
"static float4 mb_p3_premul_to_srgb(float4 p) {\n"
"  if (p.a <= 1e-5) return p;\n"
"  float3 unp = clamp(p.rgb / p.a, 0.0, 1.0);\n"
"  return float4(mb_p3_to_srgb(unp) * p.a, p.a);\n"
"}\n"
"// External texture / tagged layer gamut conversion only when source gamut mismatches the active surface\n"
"// (internal offscreen targets bl_tex / perspective scratch have tex_id == 0 and are never converted).\n"
"static float4 mb_convert_ext_tex(float4 pic, float tex_id, float gamut_flags) {\n"
"  int gf = int(gamut_flags + 0.5);\n"
"  if ((gf & 6) == 0 || tex_id <= 0.5) return pic;\n"
"  if ((gf & 2) != 0) return mb_p3_premul_to_srgb(pic);\n"
"  if ((gf & 4) != 0) return mb_srgb_premul_to_p3(pic);\n"
"  return pic;\n"
"}\n"
"// A glyph's cover of the words' atlas (bare: no font smoothing) as drawn in `rgb`: dark words (luma to 0.35) raised to\n"
"// `g` (< 1: its edge's partial pixels fuller, Skia's mask gamma for dark on light), eased to the bare cover by luma\n"
"// 0.65, light words on dark drawn with it as it is; a pixel it does not cover, or covers whole, as it is. fmain and\n"
"// ffast_ui both take it from here, so a glyph drawn by either is the same to the byte.\n"
"static float mb_text_cov(float ta, float3 rgb, float g, float gamut_flags) {\n"
"  if (g <= 0.0 || g == 1.0 || ta <= 0.0 || ta >= 1.0) return ta;\n"
"  float k = mix(g, 1.0, smoothstep(0.35, 0.65, dot(rgb, mb_luma_weights(gamut_flags))));\n"
"  return k == 1.0 ? ta : pow(ta, k);\n"
"}\n"
"static float mb_ink_luma(float3 c) { return dot(c * c, float3(0.2126, 0.7152, 0.0722)); }\n"
"static float mb_backdrop_luma_rect(texture2d<float> bd, constant G& g, float2 c, float2 h, float hole_y) {\n"
"  float sum = 0.0;\n"
"  float mx1 = -1.0, mx2 = -1.0;\n"
"  float mn1 = 2.0, mn2 = 2.0;\n"
"  for (int iy = -1; iy <= 1; iy++) {\n"
"    float py = c.y + float(iy) * (h.y * 0.60);\n"
"    for (int ix = -2; ix <= 2; ix++) {\n"
"      float px = c.x + float(ix) * (h.x * 0.38);\n"
"      float4 smp = backdrop4(bd, g, float2(px, py));\n"
"      float a = (g.misc.y > 0.5) ? clamp(smp.a, 0.0, 1.0) : 1.0;\n"
"      float y = mb_ink_luma(clamp(smp.rgb + float3((1.0 - a) * hole_y), 0.0, 1.0));\n"
"      sum += y;\n"
"      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n"
"      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n"
"    }\n"
"  }\n"
"  return (sum - mx1 - mx2 - mn1 - mn2) / 11.0;\n"
"}\n"
"static float mb_unpack16(float2 rg) {\n"
"  float hi = floor(clamp(rg.x, 0.0, 1.0) * 255.0 + 0.5);\n"
"  float lo = floor(clamp(rg.y, 0.0, 1.0) * 255.0 + 0.5);\n"
"  return (hi * 256.0 + lo) / 65535.0;\n"
"}\n"
"static float2 mb_pack16(float v) {\n"
"  float q = floor(clamp(v, 0.0, 1.0) * 65535.0 + 0.5);\n"
"  float hi = floor(q / 256.0);\n"
"  float lo = q - hi * 256.0;\n"
"  return float2(hi / 255.0, lo / 255.0);\n"
"}\n"
"static float2 ad_sample(texture2d<float> bd, texture2d<float> ad_tex, constant G& g, float2 ac, float fallback_r, bool is_dark_glass, float tint_a) {\n"
"  int ad_n = int(g.ad_meta.x + 0.5);\n"
"  if (ad_n > 0) {\n"
"    int best = -1;\n"
"    float best_d = 1e9;\n"
"    float4 best_px = float4(0.0);\n"
"    for (int i = 0; i < 16; i++) {\n"
"      if (i >= ad_n) break;\n"
"      float d = length(ac - g.ad_box[i].xy);\n"
"      if (d <= 2.0 && d < best_d) {\n"
"        float4 px = ad_tex.read(uint2(uint(i), 0));\n"
"        int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));\n"
"        bool slot_dark = (code >= 48 && code <= 95);\n"
"        if (slot_dark != is_dark_glass) continue;\n"
"        best = i; best_d = d; best_px = px;\n"
"      }\n"
"    }\n"
"    if (best < 0) {\n"
"      best_d = 1e9;\n"
"      for (int i = 0; i < 16; i++) {\n"
"        if (i >= ad_n) break;\n"
"        float2 diff = abs(ac - g.ad_box[i].xy);\n"
"        if (diff.x <= g.ad_box[i].z + 2.0 && diff.y <= g.ad_box[i].w + 2.0) {\n"
"          float d = length(diff);\n"
"          if (d < best_d) {\n"
"            float4 px = ad_tex.read(uint2(uint(i), 0));\n"
"            int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));\n"
"            bool slot_dark = (code >= 48 && code <= 95);\n"
"            if (slot_dark != is_dark_glass) continue;\n"
"            best = i; best_d = d; best_px = px;\n"
"          }\n"
"        }\n"
"      }\n"
"    }\n"
"    if (best >= 0) {\n"
"      return float2(mb_unpack16(best_px.rg), 1.0);\n"
"    }\n"
"  }\n"
"  float bgL = mb_backdrop_luma_rect(bd, g, ac, float2(max(fallback_r, 1.0)), is_dark_glass ? 0.0 : 1.0);\n"
"  float baseDens = mix(0.404, tint_a, smoothstep(0.405, 0.46, tint_a));\n"
"  float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
"  if (is_dark_glass) return float2(smoothstep(0.08, 0.42, bgL) * (1.0 - extra), 0.0);\n"
"  float c_eq = mix(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));\n"
"  float effBgL = c_eq * c_eq;\n"
"  return float2((1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra), 0.0);\n"
"}\n"
"static float4 ad_sample_ink(texture2d<float> bd, texture2d<float> ad_tex, constant G& g, float2 ac, float2 self_c, float fallback_r, bool prefer_dark) {\n"
"  int ad_n = int(g.ad_meta.x + 0.5);\n"
"  int ad_cur = int(g.ad_meta.y + 0.5);\n"
"  if (ad_n > 0) {\n"
"    int best = -1, best_score = -1;\n"
"    float best_d = 1e9;\n"
"    float4 best_px = float4(0.0);\n"
"    for (int i = 0; i < 16; i++) {\n"
"      if (i >= ad_n) break;\n"
"      float4 box = g.ad_box[i];\n"
"      float d = length(ac - box.xy);\n"
"      if (d <= 2.0) {\n"
"        float4 px = ad_tex.read(uint2(uint(i), 0));\n"
"        int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));\n"
"        bool slot_dark = (code >= 48 && code <= 95);\n"
"        bool in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);\n"
"        bool in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);\n"
"        bool in_cur = ((ad_cur & (1 << i)) != 0);\n"
"        int score = (in_strict ? 8 : (in_box ? 4 : 0)) + (in_cur ? 2 : 0) + (slot_dark == prefer_dark ? 1 : 0);\n"
"        if (score > best_score || (score == best_score && d < best_d)) {\n"
"          best = i; best_score = score; best_d = d; best_px = px;\n"
"        }\n"
"      }\n"
"    }\n"
"    if (best < 0) {\n"
"      best_score = -1;\n"
"      best_d = 1e9;\n"
"      for (int i = 0; i < 16; i++) {\n"
"        if (i >= ad_n) break;\n"
"        float4 box = g.ad_box[i];\n"
"        float2 diff = abs(ac - box.xy);\n"
"        if (diff.x <= box.z + 2.0 && diff.y <= box.w + 2.0) {\n"
"          float d = length(diff);\n"
"          float4 px = ad_tex.read(uint2(uint(i), 0));\n"
"          int code = int(floor(clamp(px.b, 0.0, 1.0) * 255.0 + 0.5));\n"
"          bool slot_dark = (code >= 48 && code <= 95);\n"
"          bool in_strict = (abs(self_c.x - box.x) <= box.z && abs(self_c.y - box.y) <= box.w);\n"
"          bool in_box = (abs(self_c.x - box.x) <= box.z + 2.0 && abs(self_c.y - box.y) <= box.w + 2.0);\n"
"          bool in_cur = ((ad_cur & (1 << i)) != 0);\n"
"          int score = (in_strict ? 8 : (in_box ? 4 : 0)) + (in_cur ? 2 : 0) + (slot_dark == prefer_dark ? 1 : 0);\n"
"          if (score > best_score || (score == best_score && d < best_d)) {\n"
"            best = i; best_score = score; best_d = d; best_px = px;\n"
"          }\n"
"        }\n"
"      }\n"
"    }\n"
"    if (best >= 0) {\n"
"      return float4(mb_unpack16(best_px.rg), best_px.a, best_px.b, 1.0);\n"
"    }\n"
"  }\n"
"  float bgL = mb_backdrop_luma_rect(bd, g, ac, float2(max(fallback_r, 1.0)), prefer_dark ? 0.0 : 1.0);\n"
"  float fbLatch = prefer_dark ? (64.0 / 255.0) : 0.0;\n"
"  return float4(1.0 - smoothstep(0.06, 0.34, bgL), bgL, fbLatch, 0.0);\n"
"}\n"
"static float3 mb_adaptive_ink_at(texture2d<float> bd, texture2d<float> ad_tex, constant G& g, float3 rgb, float2 ac, float fallback_r, float4 rect) {\n"
"  float ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);\n"
"  float origL = luma(rgb);\n"
"  if (ch > 0.08) return rgb;\n"
"  float4 cap = ad_sample_ink(bd, ad_tex, g, ac, rect.xy + rect.zw * 0.5, fallback_r, origL >= 0.5);\n"
"  float capsuleDarkT = cap.x;\n"
"  float capsuleBgL = cap.y;\n"
"  float capsuleLatch = cap.z;\n"
"  if (origL >= 0.5) {\n"
"    if (cap.w < 0.5) return rgb;\n"
"    int code = int(floor(clamp(capsuleLatch, 0.0, 1.0) * 255.0 + 0.5));\n"
"    if (code < 48 || code > 95) return rgb;\n"
"    float liftW = smoothstep(0.03, 0.08, capsuleBgL);\n"
"    return mix(rgb, max(rgb, float3(0.95)), liftW);\n"
"  }\n"
"  int code = int(floor(clamp(capsuleLatch, 0.0, 1.0) * 255.0 + 0.5));\n"
"  if (code >= 160) {\n"
"    float inkT = smoothstep(0.0, 1.0, capsuleDarkT);\n"
"    float lightL = clamp(1.06 - origL, 0.68, 0.98);\n"
"    return mix(rgb, float3(lightL), inkT);\n"
"  }\n"
"  if (origL > 0.16) {\n"
"    float darkT = smoothstep(0.0, 1.0, capsuleDarkT);\n"
"    return mix(rgb, min(rgb, float3(0.20)), darkT);\n"
"  }\n"
"  return rgb;\n"
"}\n"
"static float mb_srgb_to_lin(float c) {\n"
"  return c <= 0.04045 ? (c / 12.92) : pow(max((c + 0.055) / 1.055, 0.0), 2.4);\n"
"}\n"
"static float mb_wcag_luma(float3 c) {\n"
"  return 0.2126 * mb_srgb_to_lin(c.r) + 0.7152 * mb_srgb_to_lin(c.g) + 0.0722 * mb_srgb_to_lin(c.b);\n"
"}\n"
"// (the trimmed mean of what is behind box c ± h, and the least and most of it, each but the one most apart)\n"
"static float3 mb_backdrop_wcag_range(texture2d<float> bd, constant G& g, float2 c, float2 h) {\n"
"  float sum = 0.0;\n"
"  float mx1 = -1.0, mx2 = -1.0;\n"
"  float mn1 = 2.0, mn2 = 2.0;\n"
"  for (int iy = -1; iy <= 1; iy++) {\n"
"    float py = c.y + float(iy) * (h.y * 0.60);\n"
"    for (int ix = -2; ix <= 2; ix++) {\n"
"      float px = c.x + float(ix) * (h.x * 0.38);\n"
"      float y = mb_wcag_luma(backdrop(bd, g, float2(px, py)));\n"
"      sum += y;\n"
"      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n"
"      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n"
"    }\n"
"  }\n"
"  return float3((sum - mx1 - mx2 - mn1 - mn2) / 11.0, mn2, mx2);\n"
"}\n"
"static float mb_backdrop_wcag_luma_rect(texture2d<float> bd, constant G& g, float2 c, float2 h) {\n"
"  return mb_backdrop_wcag_range(bd, g, c, h).x;\n"
"}\n"
"static float mb_lin_to_srgb(float y) {\n"
"  y = clamp(y, 0.0, 1.0);\n"
"  return y <= 0.0031308 ? (12.92 * y) : (1.055 * pow(max(y, 0.0), 1.0 / 2.4) - 0.055);\n"
"}\n"
"static float2 mb_bare_half(float v) {\n"
"  float w = floor(v / 4096.0);\n"
"  return float2(w, v - w * 4096.0);\n"
"}\n"
"static float3 mb_bare_ink_for(float3 rgb, float Lbg) {\n"
"  float ch = max(max(rgb.r, rgb.g), rgb.b) - min(min(rgb.r, rgb.g), rgb.b);\n"
"  if (ch > 0.08) return rgb;\n"
"  float origL = luma(rgb);\n"
"  float origY = mb_wcag_luma(rgb);\n"
"  float target = 4.65;\n"
"  float out_c;\n"
"  if (Lbg >= 0.1792) {\n"
"    float pref = origL < 0.5 ? origL : clamp(1.0 - origL, 0.02, 0.45);\n"
"    float y_pref = origL < 0.5 ? origY : mb_srgb_to_lin(pref);\n"
"    float y_max = max(0.0, (Lbg + 0.05) / target - 0.05);\n"
"    if (origL < 0.5 && origY <= y_max) return rgb;\n"
"    out_c = mb_lin_to_srgb(min(y_pref, y_max));\n"
"  } else {\n"
"    float pref = origL >= 0.5 ? origL : clamp(1.06 - origL, 0.55, 0.98);\n"
"    float y_pref = origL >= 0.5 ? origY : mb_srgb_to_lin(pref);\n"
"    float y_min = min(1.0, target * (Lbg + 0.05) - 0.05);\n"
"    if (origL >= 0.5 && origY >= y_min) return rgb;\n"
"    out_c = mb_lin_to_srgb(max(y_pref, y_min));\n"
"  }\n"
"  return float3(out_c);\n"
"}\n"
"// (the ink bare words of ink rgb take over r, what is behind them: one ink by the trimmed mean r.x)\n"
"static float3 mb_bare_ink_pick(float3 rgb, float3 r) {\n"
"  return mb_bare_ink_for(rgb, r.x);\n"
"}\n"
"static float3 mb_bare_adaptive_ink_at(texture2d<float> bd, constant G& g, float3 rgb, float2 ac, float2 h) {\n"
"  return mb_bare_ink_pick(rgb, mb_backdrop_wcag_range(bd, g, ac, max(h, float2(1.0))));\n"
"}\n"
"// (what bare words of ink rgb in box ac ± hh want of their state: how far short of 4.5:1 the worst of what is\n"
"// behind them leaves them, from none there to all of it at 2:1; which side of grey they are, 1 dark)\n"
"static float2 mb_bare_want(texture2d<float> bd, constant G& g, float3 rgb, float2 ac, float2 hh) {\n"
"  float3 r = mb_backdrop_wcag_range(bd, g, ac, hh);\n"
"  float3 ink = mb_bare_ink_pick(rgb, r);\n"
"  float yi = mb_wcag_luma(ink);\n"
"  float cr = yi < r.x ? (r.y + 0.05) / (yi + 0.05) : (yi + 0.05) / (r.z + 0.05);\n"
"  return float2(1.0 - smoothstep(2.0, 4.5, cr), luma(ink) < 0.5 ? 1.0 : 0.0);\n"
"}\n"
"// (bare words' ink, their box ac ± h: between their ink on the light side of grey and on the dark side as their state\n"
"// says (st.g, eased over time: fveil), or picked now where they have none)\n"
"static float3 mb_bare_ink_held(texture2d<float> bd, constant G& g, float3 rgb, float2 ac, float2 h, float4 st) {\n"
"  if (st.a < 0.5) return mb_bare_adaptive_ink_at(bd, g, rgb, ac, h);\n"
"  float bg = mb_backdrop_wcag_luma_rect(bd, g, ac, max(h, float2(1.0)));\n"
"  return mix(mb_bare_ink_for(rgb, min(bg, 0.1791)), mb_bare_ink_for(rgb, max(bg, 0.1792)), st.g);\n"
"}\n"
"// (the state of bare words whose slot the host put in p.z, as -(slot + 1); none: a = 0)\n"
"static float4 mb_bare_state(texture2d<float> veil_tex, float pz) {\n"
"  return pz < 0.0 ? veil_tex.read(uint2(uint(-pz + 0.5) - 1u, 0u)) : float4(0.0);\n"
"}\n"
"vertex VOut vmain(uint vid [[vertex_id]], uint iid [[instance_id]],\n"
"    const device Inst* inst [[buffer(0)]], constant U& u [[buffer(1)]], constant G& g [[buffer(2)]],\n"
"    texture2d<float> bd [[texture(2)]], texture2d<float> ad_tex [[texture(4)]],\n"
"    texture2d<float> veil_tex [[texture(5)]]) {\n"
"  Inst I = inst[iid];\n"
"  float2 corner = float2((vid == 1 || vid == 4 || vid == 5) ? 1.0 : 0.0,\n"
"                         (vid == 2 || vid == 3 || vid == 5) ? 1.0 : 0.0);\n"
"  int kind = int(I.p.y + 0.5);\n"
"  bool merged_liquid = kind == 6 && I.pad.w > 0.0;\n"
"  bool tail_05 = (kind == 0 || kind == 5) && I.pad.w < -0.5 && I.pad.y == 0.0 && I.pad.z == 0.0;\n"
"  float grow = kind == 2 ? (I.p.w * 3.0 + (I.pad.x <= -2.5 ? 14.0 : 2.0)) : (kind == 6 && I.pad.w <= 0.0) ? ((I.pad.w <= -2.5) ? 14.0 : ((I.pad.w < -0.5) ? 9.0 : 2.0)) : (tail_05 ? ((I.pad.w <= -2.5) ? 14.0 : 9.0) : ((kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) ? 1.0 : 0.0));\n"
"  float2 pos = I.rect.xy - grow + corner * (I.rect.zw + 2.0 * grow);\n"
"  if (merged_liquid) pos = mix(g.gb.xy, g.gb.zw, corner);\n"
"  // turned (scene.pion 32-35): drawn turned about its point; fragment recovers exact p/cp from in.pos.xy\n"
"  float2 at = pos;\n"
"  float2 rot_cs = float2(1.0, 0.0);\n"
"  float pw = 1.0;\n"
"  float2 pq = float2(0.0, 0.0);\n"
"  if (kind == 17) {\n"
"    at = (vid == 0u) ? I.rot.xy : ((vid == 1u || vid == 4u) ? I.rot.zw : ((vid == 2u || vid == 3u) ? I.rr.xy : I.rr.zw));\n"
"    pw = max((vid == 0u) ? I.fade.x : ((vid == 1u || vid == 4u) ? I.fade.y : ((vid == 2u || vid == 3u) ? I.fade.z : I.fade.w)), 1e-4);\n"
"    float lpad = max(I.pad.y, 0.0);\n"
"    pq = float2(-lpad, -lpad) + corner * (I.p.zw + 2.0 * lpad);\n"
"  } else if (I.rot.x != 0.0) {\n"
"    float c = cos(I.rot.x), s = sin(I.rot.x);\n"
"    float2 d = pos - I.rot.yz;\n"
"    at = I.rot.yz + float2(c * d.x - s * d.y, s * d.x + c * d.y);\n"
"    rot_cs = float2(c, s);\n"
"  }\n"
"  float4 col = I.color;\n"
"  float2 ad_out = float2(0.0, 0.0);\n"
"  if ((one_kind < 0 || one_kind == 0 || one_kind == 6 || one_kind == 7 || one_kind == 10 || one_kind == 11 || one_kind == 13 || one_kind == 14 || one_kind == 18) && (vid == 0u || vid == 3u)) {\n"
"    if ((one_kind < 0 || one_kind == 7) && kind == 7) {\n"
"      // inked by how light what is under its glass is, looked at round the glass's middle and locally\n"
"      // (bare, slot 23 below 0: one ink for the whole text, from its own box, held over time as its state says)\n"
"      col.rgb = I.pad.w < 0.0 ? mb_bare_ink_held(bd, g, col.rgb, I.pad.yz, mb_bare_half(-I.pad.w), mb_bare_state(veil_tex, I.p.z))\n"
"                              : mb_adaptive_ink_at(bd, ad_tex, g, col.rgb, I.pad.yz, I.pad.w * 0.5, I.rect);\n"
"    } else if ((one_kind < 0 || one_kind == 10 || one_kind == 11 || one_kind == 18) && (kind == 10 || kind == 11 || kind == 18)) {\n"
"      // (bare: inked by what is behind the line's or the shape's own middle (a shape's offset in p.zw), one ink for all of it)\n"
"      if (I.pad.w > 0.0) col.rgb = mb_adaptive_ink_at(bd, ad_tex, g, col.rgb, I.pad.yz, I.pad.w * 0.5, I.rect);\n"
"      else if (I.pad.w < 0.0) col.rgb = mb_bare_adaptive_ink_at(bd, g, col.rgb, I.rect.xy + I.rect.zw * 0.5 + ((kind == 11 || kind == 18) ? I.p.zw : float2(0.0)), float2(max(-I.pad.w * 0.5, 1.0)));\n"
"    } else if ((one_kind < 0 || one_kind == 0) && kind == 0 && I.pad.w < 0.0 && !tail_05) {\n"
"      float ch = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);\n"
"      float4 cap = ad_sample_ink(bd, ad_tex, g, I.pad.yz, I.rect.xy + I.rect.zw * 0.5, -I.pad.w * 0.5, false);\n"
"      int code = int(floor(clamp(cap.z, 0.0, 1.0) * 255.0 + 0.5));\n"
"      float darkT = (code >= 160) ? cap.x : 0.0;\n"
"      if (ch <= 0.08 && luma(col.rgb) < 0.5) {\n"
"        col.rgb = mix(col.rgb, float3(1.0), darkT);\n"
"        col.a = mix(col.a, (col.a >= 0.75) ? col.a : min(col.a * 1.45, 0.28), darkT);\n"
"      } else if (ch > 0.08 && luma(col.rgb) < 0.35) {\n"
"        col.rgb = mix(col.rgb, min(col.rgb * 1.65 + float3(0.28, 0.20, 0.18), float3(1.0)), darkT);\n"
"        col.a = mix(col.a, (col.a >= 0.75) ? col.a : min(col.a * 1.45, 0.36), darkT);\n"
"      }\n"
"    } else if ((one_kind < 0 || one_kind == 6 || one_kind == 13 || one_kind == 14) && kind == 6 && I.c2.z < -0.5) {\n"
"      if (smoothstep(0.105, 0.305, col.a) > 0.0) {\n"
"        bool is_dark_v = (luma(col.rgb) < 0.35);\n"
"        bool single_v = (one_kind == 13 || one_kind == 14) || (I.pad.w <= 0.0);\n"
"        float2 ac = single_v ? (I.rect.xy + I.rect.zw * 0.5) : ((g.gb.xy + g.gb.zw) * 0.5);\n"
"        float ar = (single_v ? max(min(I.rect.z, I.rect.w) * 0.5, 1.0) : max(min(g.gb.z - g.gb.x, g.gb.w - g.gb.y) * 0.5, 1.0)) * 0.5;\n"
"        ad_out = ad_sample(bd, ad_tex, g, ac, ar, is_dark_v, col.a);\n"
"      }\n"
"    }\n"
"  }\n"
"  VOut o;\n"
"  float2 rel = at - u.origin;\n"
"  float2 ndc = float2(rel.x / u.vp.x * 2.0 - 1.0, 1.0 - rel.y / u.vp.y * 2.0);\n"
"  uint cflags = 0u;\n"
"  bool rc_pos = max(max(I.rc.x, I.rc.y), max(I.rc.z, I.rc.w)) > 0.0;\n"
"  bool orc_pos = max(max(I.orc.x, I.orc.y), max(I.orc.z, I.orc.w)) > 0.0;\n"
"  bool orc_neg = min(min(I.orc.x, I.orc.y), min(I.orc.z, I.orc.w)) < 0.0;\n"
"  bool off_clip = false;\n"
"  if (I.rot.x == 0.0 && kind != 17 && !merged_liquid) {\n"
"    float2 p0 = I.rect.xy - grow;\n"
"    float2 p1 = I.rect.xy + I.rect.zw + grow;\n"
"    float2 qlo = min(p0, p1);\n"
"    float2 qhi = max(p0, p1);\n"
"    // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 0.5 points at 1x and up)\n"
"    float ep = max(1.5, 0.5 * u.scale + 1.0) / max(u.scale, 1.0e-6);\n"
"    if (I.clip.z < I.clip.x || I.clip.w < I.clip.y ||\n"
"        qhi.x < I.clip.x - ep || qlo.x > I.clip.z + ep ||\n"
"        qhi.y < I.clip.y - ep || qlo.y > I.clip.w + ep) {\n"
"      off_clip = true;\n"
"    } else {\n"
"      if (rc_pos) {\n"
"        float2 r_hi = max(I.rclip.zw, I.rclip.xy);\n"
"        if (qhi.x < I.rclip.x - ep || qlo.x > r_hi.x + ep || qhi.y < I.rclip.y - ep || qlo.y > r_hi.y + ep) {\n"
"          off_clip = true;\n"
"        } else if (!(kind == 4 && I.pad.z > 0.5) &&\n"
"            qlo.x >= I.rclip.x + ep && qlo.y >= I.rclip.y + ep &&\n"
"            qhi.x <= I.rclip.z - ep && qhi.y <= I.rclip.w - ep) {\n"
"          float4 lim = I.rc * mix(float4(1.75), float4(1.25), step(float4(1.0), I.rs)) + 1.0;\n"
"          if ((I.rc.x > 0.0 && qlo.x < I.rclip.x + lim.x && qlo.y < I.rclip.y + lim.x) ||\n"
"              (I.rc.y > 0.0 && qhi.x > I.rclip.z - lim.y && qlo.y < I.rclip.y + lim.y) ||\n"
"              (I.rc.z > 0.0 && qhi.x > I.rclip.z - lim.z && qhi.y > I.rclip.w - lim.z) ||\n"
"              (I.rc.w > 0.0 && qlo.x < I.rclip.x + lim.w && qhi.y > I.rclip.w - lim.w)) cflags |= 1u;\n"
"        } else cflags |= 1u;\n"
"      }\n"
"      if (orc_neg) cflags |= 2u;\n"
"      else if (orc_pos) {\n"
"        if (qlo.x >= I.oclip.x + ep && qlo.y >= I.oclip.y + ep &&\n"
"            qhi.x <= I.oclip.z - ep && qhi.y <= I.oclip.w - ep) {\n"
"          float4 olim = I.orc * mix(float4(1.75), float4(1.25), step(float4(1.0), I.ors)) + 1.0;\n"
"          if ((I.orc.x > 0.0 && qlo.x < I.oclip.x + olim.x && qlo.y < I.oclip.y + olim.x) ||\n"
"              (I.orc.y > 0.0 && qhi.x > I.oclip.z - olim.y && qlo.y < I.oclip.y + olim.y) ||\n"
"              (I.orc.z > 0.0 && qhi.x > I.oclip.z - olim.z && qhi.y > I.oclip.w - olim.z) ||\n"
"              (I.orc.w > 0.0 && qlo.x < I.oclip.x + olim.w && qhi.y > I.oclip.w - olim.w)) cflags |= 2u;\n"
"        } else cflags |= 2u;\n"
"      }\n"
"    }\n"
"  } else {\n"
"    if (rc_pos) cflags |= 1u;\n"
"    if (orc_pos || orc_neg) cflags |= 2u;\n"
"  }\n"
"  o.pos = off_clip ? float4(2.0, 2.0, 2.0, 1.0) : float4(ndc * pw, 0.0, pw);\n"
"  o.rot_cs = rot_cs;\n"
"  o.color = col;\n"
"  o.pq = pq;\n"
"  o.iid = iid;\n"
"  o.rect_px = (I.rot.x == 0.0 && kind != 17 && !merged_liquid) ? float4(mb_qpx(I.rect.x, u.scale), mb_qpx(I.rect.y, u.scale), I.rect.zw * u.scale) : I.rect * u.scale;\n"
"  o.origin_px = u.blur_layer > 0.0 ? round(u.origin * u.scale) : u.origin * u.scale;\n"
"  o.clip_flags = cflags;\n"
"  o.ad = ad_out;\n"
"  return o;\n"
"}\n"
MB_CORNER_SL
"static float sd_rr(float2 p, float4 r, float4 rad) {\n"
"  float2 hs = r.zw * 0.5;\n"
"  return mb_sd_box(p - r.xy - hs, hs, mb_corner_of(p - r.xy - hs, rad), 1e9);\n"
"}\n"
"// a notch cut into the top edge (scene.pion 21-23): a circle about the top's middle (pad.y below it, pad.z its radius),\n"
"// met by the edge through fillets (pad.w): the rounded intersection with what is outside the circle\n"
"static float notch_cut(float d, float2 p, float4 r, float4 pad) {\n"
"  if (pad.z <= 0.0) return d;\n"
"  float b = pad.z - length(p - float2(r.x + r.z * 0.5, r.y + pad.y));\n"
"  float f = max(pad.w, 0.0);\n"
"  float2 u = max(float2(f + d, f + b), 0.0);\n"
"  return min(-f, max(d, b)) + length(u);\n"
"}\n"
"static float smin_k(float a, float b, float k) {\n"
"  if (k <= 0.0) return min(a, b);\n"
"  float h = max(k - abs(a - b), 0.0) / k;\n"
"  return min(a, b) - h * h * k * 0.25;\n"
"}\n"
"static float2 mb_cbez_dw(float2 q, float2 p0, float2 p1, float2 p2, float2 p3, int n) {\n"
"  float2 a = p0;\n"
"  float d2 = 1e20;\n"
"  float w = 0.0;\n"
"  float inv_n = 1.0 / float(n);\n"
"  for (int i = 1; i <= 12; i++) {\n"
"    if (i > n) break;\n"
"    float t = float(i) * inv_n;\n"
"    float m = 1.0 - t;\n"
"    float m2 = m * m, t2 = t * t;\n"
"    float2 b = (m2 * m) * p0 + (3.0 * m2 * t) * p1 + (3.0 * m * t2) * p2 + (t2 * t) * p3;\n"
"    float2 pa = q - a, ba = b - a;\n"
"    float h = clamp(dot(pa, ba) / max(dot(ba, ba), 1e-8), 0.0, 1.0);\n"
"    float2 diff = pa - ba * h;\n"
"    d2 = min(d2, dot(diff, diff));\n"
"    if ((a.y > q.y) != (b.y > q.y)) {\n"
"      if (q.x < a.x + (q.y - a.y) * (b.x - a.x) / (b.y - a.y)) w = 1.0 - w;\n"
"    }\n"
"    a = b;\n"
"  }\n"
"  return float2(d2, w);\n"
"}\n"
"static float sd_bubble_shape(float2 p, float4 r, float4 rad, float pad_w) {\n"
"  if (r.z <= 0.0 || r.w <= 0.0) return 1e6;\n"
"  if (pad_w > -0.5) return sd_rr(p, r, rad);\n"
"  if (pad_w <= -2.5) {\n"
"    float d_box = sd_rr(p, r, rad);\n"
"    float code = -pad_w - 3.0;\n"
"    int side = int(floor(code / 4096.0));\n"
"    float off = (code - float(side) * 4096.0) * 0.5;\n"
"    float edge_len = (side < 2) ? r.z : r.w;\n"
"    float cross_len = (side < 2) ? r.w : r.z;\n"
"    float r_a = (side == 0) ? rad.x : ((side == 1) ? rad.w : ((side == 2) ? rad.x : rad.y));\n"
"    float r_b = (side == 0) ? rad.y : ((side == 1) ? rad.z : ((side == 2) ? rad.w : rad.z));\n"
"    float min_off = min(edge_len * 0.5, max(abs(r_a), 4.0) + 14.0);\n"
"    float max_off = max(edge_len * 0.5, edge_len - max(abs(r_b), 4.0) - 14.0);\n"
"    off = clamp(off, min_off, max_off);\n"
"    float2 q;\n"
"    if (side == 0) q = float2(p.x - (r.x + off), p.y - r.y);\n"
"    else if (side == 1) q = float2(p.x - (r.x + off), (r.y + r.w) - p.y);\n"
"    else if (side == 2) q = float2(p.y - (r.y + off), p.x - r.x);\n"
"    else q = float2(p.y - (r.y + off), (r.x + r.z) - p.x);\n"
"    float edge_margin = min(off, edge_len - off);\n"
"    float base_y = min(min(22.0, cross_len * 0.5), max(2.0, edge_margin - 15.0));\n"
"    float apex_y = -7.5;\n"
"    float tip_r = 2.5;\n"
"    float half_b = base_y - apex_y;\n"
"    float2 u = float2(abs(q.x), q.y);\n"
"    float2 v = u - float2(0.0, apex_y);\n"
"    float2 e = float2(half_b, half_b);\n"
"    float t = clamp(dot(v, e) / max(dot(e, e), 1e-6), 0.0, 1.0);\n"
"    float2 w1 = v - e * t;\n"
"    float2 w2 = float2(max(u.x - half_b, 0.0), u.y - base_y);\n"
"    float d2 = min(dot(w1, w1), dot(w2, w2));\n"
"    float s_in = max((v.x - v.y) * 0.70710678, u.y - base_y);\n"
"    float d_tri = (s_in < 0.0 ? -sqrt(d2) : sqrt(d2)) - tip_r;\n"
"    float h_sm = max(4.0 - abs(d_box - d_tri), 0.0) * 0.25;\n"
"    return min(d_box, d_tri) - h_sm * h_sm;\n"
"  }\n"
"  float tail_side = (pad_w > -1.5) ? 1.0 : -1.0;\n"
"  float w = r.z, h = r.w;\n"
"  float2 lp = float2(tail_side > 0.0 ? (p.x - r.x) : (r.x + w - p.x), p.y - r.y);\n"
"  float tl = tail_side > 0.0 ? rad.x : rad.y;\n"
"  float tr = tail_side > 0.0 ? rad.y : rad.x;\n"
"  float bl = tail_side > 0.0 ? rad.w : rad.z;\n"
"  float2 hs = float2(w * 0.5, h * 0.5);\n"
"  float2 c = lp - hs;\n"
"  float r_quad = (c.x < 0.0 && c.y < 0.0) ? tl : ((c.x >= 0.0 && c.y < 0.0) ? tr : ((c.x < 0.0 && c.y >= 0.0) ? bl : 0.0));\n"
"  float d_smooth = mb_sd_box(c, hs, r_quad, 1e9);\n"
"  float ts = clamp(min(w, h) / 36.0, 0.55, 1.0);\n"
"  float2 q = (lp - float2(w, h)) / ts;\n"
"  if (q.x <= -18.0 && d_smooth > 0.0) return d_smooth;\n"
"  if (q.x <= -36.0 || q.y <= -30.0) return d_smooth;\n"
"  if (d_smooth <= 0.0 && max(-18.0 - q.x, -11.5 - q.y) * ts >= -d_smooth) return d_smooth;\n"
"  float2 r0 = mb_cbez_dw(q, float2(0.0, -11.5), float2(0.0, -5.6), float2(1.7, -2.2), float2(4.45, -1.65), 12);\n"
"  float2 r1 = mb_cbez_dw(q, float2(4.45, -1.65), float2(5.48, -1.48), float2(5.45, -0.15), float2(4.05, 0.0), 6);\n"
"  float2 r2 = mb_cbez_dw(q, float2(4.05, 0.0), float2(0.8, 0.0), float2(-4.2, -0.8), float2(-7.5, -3.5), 10);\n"
"  float2 r3 = mb_cbez_dw(q, float2(-7.5, -3.5), float2(-10.5, -1.2), float2(-13.8, 0.0), float2(-18.0, 0.0), 10);\n"
"  float ud_t = sqrt(min(min(r0.x, r1.x), min(r2.x, r3.x)));\n"
"  if (q.x > -18.0 && q.y > -11.5) {\n"
"    int wsum = int(r0.y + r1.y + r2.y + r3.y + 0.5);\n"
"    bool in_core = (wsum == 1 || wsum == 3);\n"
"    float d_tail = (in_core ? -ud_t : ud_t) * ts;\n"
"    return max(d_tail, max(-lp.y, -lp.x));\n"
"  }\n"
"  if (d_smooth <= 0.0) {\n"
"    return max(d_smooth, -ud_t * ts);\n"
"  }\n"
"  if (q.x > 0.0) {\n"
"    return min(d_smooth, ud_t * ts);\n"
"  }\n"
"  return d_smooth;\n"
"}\n"
"static float sd_liquid_single(float2 p, float4 r, float4 rad, float pad_w) {\n"
"  return sd_bubble_shape(p, r, rad, pad_w);\n"
"}\n"
"static float sd_group(float2 p, constant G& g, float k) {\n"
"  float d = 1e9;\n"
"  int n = int(g.misc.x + 0.5);\n"
"  for (int i = 0; i < 8; i++) {\n"
"    if (i >= n) break;\n"
"    d = smin_k(d, sd_rr(p, g.shape[i], g.rad[i]), k);\n"
"  }\n"
"  return d;\n"
"}\n"
"// Integral of linear ramp from 0 to w (contourOffset = 0, width w in device px)\n"
"static float mb_contour_int(float t, float w) {\n"
"  float u = clamp(t, 0.0, w);\n"
"  return u - u * u / (2.0 * w);\n"
"}\n"
"static float mb_para_int(float t, float w) {\n"
"  float u = clamp(t / max(w, 0.0001), 0.0, 1.0);\n"
"  return w * (2.0 * u * u - (4.0 / 3.0) * u * u * u);\n"
"}\n"
"static float mb_bevel_F(float t, float w0, float L) {\n"
"  if (t <= w0) return t;\n"
"  return w0 + L * (1.0 - exp(-(t - w0) / max(L, 0.0001)));\n"
"}\n"
"static float mb_bevel_cov(float sd_px, float sc, float w0_pt, float L_pt) {\n"
"  float invS = 1.0 / max(sc, 1.0);\n"
"  float s0 = max(sd_px - 0.5, 0.0) * invS;\n"
"  float s1 = max(sd_px + 0.5, 0.0) * invS;\n"
"  if (s1 <= s0) return 0.0;\n"
"  return max(sc * (mb_bevel_F(s1, w0_pt, L_pt) - mb_bevel_F(s0, w0_pt, L_pt)), 0.0);\n"
"}\n"
"static float mb_snell_intersect(float s, float ior, float H_opt) {\n"
"  float invLen = rsqrt(1.0 + s * s);\n"
"  float cosI = invLen;\n"
"  float sinI = abs(s) * invLen;\n"
"  float eta = 1.0 / ior;\n"
"  float sinT = sinI * eta;\n"
"  float cosT = sqrt(max(1.0 - sinT * sinT, 0.0001));\n"
"  float k = eta * cosI - cosT;\n"
"  float Tr = k * (s * invLen);\n"
"  float Tz = -eta + k * invLen;\n"
"  return H_opt * (Tr / max(-Tz, 0.0001));\n"
"}\n"
"static float2 mb_droplet_snell(float d, float rawAmount, float halfMinor, int role, float ior) {\n"
"  float hs = clamp(halfMinor / 19.2, 0.72, 1.25);\n"
"  float refScale = clamp(rawAmount / 9.0, 0.0, 2.0);\n"
"  float medialTaper = 1.0 - smoothstep(0.68 * halfMinor, 0.96 * halfMinor, d);\n"
"  float s_lip = 0.0;\n"
"  float s_cap = 0.0;\n"
"  float H_opt = 0.0;\n"
"  if (role == 1) {\n"
"    float r_lip = 5.0 * hs;\n"
"    float L_lip = 1.15 * hs;\n"
"    s_lip = 10.5 * exp(-d / L_lip) * (1.0 - smoothstep(0.55 * r_lip, r_lip, d)) * medialTaper;\n"
"    H_opt = 9.4 * hs * refScale;\n"
"  } else if (role == 2) {\n"
"    float r_lip = 3.8 * hs;\n"
"    float L_lip = 0.52 * hs;\n"
"    s_lip = 6.3 * exp(-d / L_lip) * (1.0 - smoothstep(0.55 * r_lip, r_lip, d)) * medialTaper;\n"
"    float u = max(d - 1.20 * hs, 0.0) / (2.80 * hs);\n"
"    s_cap = 1.28 * 1.847264 * u * u * exp(-u) * medialTaper;\n"
"    H_opt = 10.6 * hs * refScale;\n"
"  } else if (role == 3) {\n"
"    float r_lip = 2.15 * hs;\n"
"    float L_lip = 0.42 * hs;\n"
"    s_lip = 14.5 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;\n"
"    float u = max(d - 1.95 * hs, 0.0) / (1.80 * hs);\n"
"    float capCut = 1.0 - smoothstep(7.5 * hs, 10.5 * hs, d);\n"
"    s_cap = 1.16 * 1.847264 * u * u * exp(-u) * capCut * medialTaper;\n"
"    H_opt = 10.6 * hs * refScale;\n"
"  } else if (role == 5) {\n"
"    float r_lip = 12.0 * hs;\n"
"    float L_lip = 4.6 * hs;\n"
"    s_lip = 2.6 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;\n"
"    H_opt = 5.4 * hs * min(refScale, 1.5);\n"
"  } else {\n"
"    float r_lip = 4.4 * hs;\n"
"    float L_lip = 1.75 * hs;\n"
"    s_lip = 1.45 * exp(-d / L_lip) * (1.0 - smoothstep(0.45 * r_lip, r_lip, d)) * medialTaper;\n"
"    float u = max(d - 2.6 * hs, 0.0) / (2.4 * hs);\n"
"    float capCut = 1.0 - smoothstep(8.5 * hs, 12.0 * hs, d);\n"
"    s_cap = 0.55 * 1.847264 * u * u * exp(-u) * capCut * medialTaper;\n"
"    H_opt = 3.2 * hs * min(refScale, 1.5);\n"
"  }\n"
"  return float2(mb_snell_intersect(s_lip - s_cap, ior, H_opt), s_lip);\n"
"}\n"
"static float mb_sd_quad_bezier(float2 pos, float2 A, float2 B, float2 C) {\n"
"  float2 a = B - A;\n"
"  float2 b = A - 2.0 * B + C;\n"
"  float2 c = a * 2.0;\n"
"  float2 d = A - pos;\n"
"  float2 ac = C - A;\n"
"  float bb = dot(b, b);\n"
"  float t_lin = clamp(dot(pos - A, ac) / max(dot(ac, ac), 1e-12), 0.0, 1.0);\n"
"  // Collinear fallback for normalized [0,1] coords (residual <= ~1.25e-6 * chord length)\n"
"  if (bb <= 1e-10 * max(dot(a, a), 1e-8)) {\n"
"    return length(pos - A - ac * t_lin);\n"
"  }\n"
"  float2 vl = d + (c + b * t_lin) * t_lin;\n"
"  float bestT = t_lin;\n"
"  float res = dot(vl, vl);\n"
"  float kk = 1.0 / bb;\n"
"  float kx = kk * dot(a, b);\n"
"  float ky = kk * (2.0 * dot(a, a) + dot(d, b)) / 3.0;\n"
"  float kz = kk * dot(d, a);\n"
"  float p = ky - kx * kx;\n"
"  float p3 = p * p * p;\n"
"  float q = kx * (2.0 * kx * kx - 3.0 * ky) + kz;\n"
"  float h = q * q + 4.0 * p3;\n"
"  if (h >= 0.0) {\n"
"    float sh = sqrt(h);\n"
"    float2 x = (float2(sh, -sh) - q) * 0.5;\n"
"    float2 uv = sign(x) * pow(max(abs(x), float2(1e-20, 1e-20)), float2(1.0 / 3.0, 1.0 / 3.0));\n"
"    float t = clamp(uv.x + uv.y - kx, 0.0, 1.0);\n"
"    float2 v = d + (c + b * t) * t;\n"
"    float dd = dot(v, v);\n"
"    if (dd < res) { res = dd; bestT = t; }\n"
"  } else {\n"
"    float z = sqrt(-p);\n"
"    float denom = min(p * z * 2.0, -1e-12);\n"
"    float ang = acos(clamp(q / denom, -1.0, 1.0)) / 3.0;\n"
"    float m = cos(ang);\n"
"    float n = sin(ang) * 1.732050808;\n"
"    float t0 = clamp((m + m) * z - kx, 0.0, 1.0);\n"
"    float t1 = clamp((-n - m) * z - kx, 0.0, 1.0);\n"
"    float t2 = clamp((n - m) * z - kx, 0.0, 1.0);\n"
"    float2 v0 = d + (c + b * t0) * t0;\n"
"    float2 v1 = d + (c + b * t1) * t1;\n"
"    float2 v2 = d + (c + b * t2) * t2;\n"
"    float d0 = dot(v0, v0), d1 = dot(v1, v1), d2 = dot(v2, v2);\n"
"    if (d0 < res) { res = d0; bestT = t0; }\n"
"    if (d1 < res) { res = d1; bestT = t1; }\n"
"    if (d2 < res) { res = d2; bestT = t2; }\n"
"  }\n"
"  // 2 safeguarded Newton-Raphson steps eliminate float32 Cardano cancellation on shallow curves\n"
"  for (int ni = 0; ni < 2; ni++) {\n"
"    float2 vn = d + (c + b * bestT) * bestT;\n"
"    float2 dp = c + 2.0 * b * bestT;\n"
"    float fp = dot(dp, dp) + 2.0 * dot(vn, b);\n"
"    if (fp > 1e-12) {\n"
"      float nt = clamp(bestT - dot(vn, dp) / fp, 0.0, 1.0);\n"
"      float2 nv = d + (c + b * nt) * nt;\n"
"      float nd = dot(nv, nv);\n"
"      if (nd < res) { res = nd; bestT = nt; } else { break; }\n"
"    } else { break; }\n"
"  }\n"
"  return sqrt(res);\n"
"}\n"
"// how much of the pixel at p its rounded clip keeps (r: the corners' radii, top left, then clockwise; s: how smooth\n"
"// each is), its edge covered as a box's own (0.5 - d * scale), so what it cuts meets the ground of the box that cuts it\n"
"static float clip_cover(float2 p, float4 c, float4 r, float4 s, float scale) {\n"
"  float d = mb_sd_clip(p, c, r, s, 1.0 + 2.0 / scale);\n"
"  return clamp(0.5 - d * scale, 0.0, 1.0);\n"
"}\n"
"// clip_cover of the pixel whose middle is fp (pixels), the clip cq in pixels (mb_qpx4): worked out from fp - cq.xy, the\n"
"// same to the bit for a pixel and its clip moved whole pixels together\n"
"static float clip_cover_px(float2 fp, float4 cq, float4 r, float4 s, float scale) {\n"
"  return clip_cover((fp - cq.xy) / scale, float4(0.0, 0.0, (cq.zw - cq.xy) / scale), r, s, scale);\n"
"}\n"
"static float mb_cr(float x) {\n"
"  x = abs(x);\n"
"  if (x >= 2.0) return 0.0;\n"
"  if (x < 1.0) return (1.5 * x - 2.5) * x * x + 1.0;\n"
"  return ((-0.5 * x + 2.5) * x - 4.0) * x + 2.0;\n"
"}\n"
"static void mb_cr5(float tc, float inv_sz, float s, thread float *u, thread float *w) {\n"
"  float c = floor(tc), f = tc - c, is = 1.0 / s;\n"
"  float k0 = mb_cr((-3.0 - f) * is), k1 = mb_cr((-2.0 - f) * is);\n"
"  float k2 = mb_cr((-1.0 - f) * is), k3 = mb_cr(( 0.0 - f) * is);\n"
"  float k4 = mb_cr(( 1.0 - f) * is), k5 = mb_cr(( 2.0 - f) * is);\n"
"  float k6 = mb_cr(( 3.0 - f) * is), k7 = mb_cr(( 4.0 - f) * is);\n"
"  float wA = k0 + k1, wC = k3 + k4, wE = k6 + k7;\n"
"  float sum = wA + k2 + wC + k5 + wE;\n"
"  float norm = sum > 1e-6 ? 1.0 / sum : 1.0;\n"
"  u[0] = (c - 2.5 + (wA < -1e-6 ? k1 / wA : 0.0)) * inv_sz;\n"
"  u[1] = (c - 0.5) * inv_sz;\n"
"  u[2] = (c + 0.5 + (wC >  1e-6 ? k4 / wC : 0.0)) * inv_sz;\n"
"  u[3] = (c + 2.5) * inv_sz;\n"
"  u[4] = (c + 3.5 + (wE < -1e-6 ? k7 / wE : 0.0)) * inv_sz;\n"
"  w[0] = wA * norm; w[1] = k2 * norm; w[2] = wC * norm; w[3] = k5 * norm; w[4] = wE * norm;\n"
"}\n"
"static float4 mb_sample_pic(texture2d<float> img, sampler si, float2 uv, float2 dudx, float2 dudy) {\n"
"  uint tw = img.get_width(0), th = img.get_height(0), mips = img.get_num_mip_levels();\n"
"  float2 sz = float2(tw, th);\n"
"  float2 rate = float2(length(dudx * sz), length(dudy * sz));\n"
"  if (max(abs(rate.x - 1.0), abs(rate.y - 1.0)) < 0.005)\n"
"    return img.sample(si, uv, level(0.0));\n"
"  if (max(rate.x, rate.y) <= 1.005) {\n"
"    float2 pos = uv * sz - 0.5;\n"
"    float2 tc = floor(pos), f = pos - tc;\n"
"    float2 f2 = f * f, f3 = f2 * f;\n"
"    float2 w0 = -0.5 * f3 + f2 - 0.5 * f;\n"
"    float2 w1 =  1.5 * f3 - 2.5 * f2 + 1.0;\n"
"    float2 w2 = -1.5 * f3 + 2.0 * f2 + 0.5 * f;\n"
"    float2 w3 =  0.5 * f3 - 0.5 * f2;\n"
"    float2 w12 = w1 + w2;\n"
"    float2 t0 = (tc - 0.5) / sz;\n"
"    float2 t12 = (tc + 0.5 + w2 / w12) / sz;\n"
"    float2 t3 = (tc + 2.5) / sz;\n"
"    float4 c =\n"
"      (img.sample(si, float2(t0.x,  t0.y),  level(0.0)) * w0.x  +\n"
"       img.sample(si, float2(t12.x, t0.y),  level(0.0)) * w12.x +\n"
"       img.sample(si, float2(t3.x,  t0.y),  level(0.0)) * w3.x)  * w0.y +\n"
"      (img.sample(si, float2(t0.x,  t12.y), level(0.0)) * w0.x  +\n"
"       img.sample(si, float2(t12.x, t12.y), level(0.0)) * w12.x +\n"
"       img.sample(si, float2(t3.x,  t12.y), level(0.0)) * w3.x)  * w12.y +\n"
"      (img.sample(si, float2(t0.x,  t3.y),  level(0.0)) * w0.x  +\n"
"       img.sample(si, float2(t12.x, t3.y),  level(0.0)) * w12.x +\n"
"       img.sample(si, float2(t3.x,  t3.y),  level(0.0)) * w3.x)  * w3.y;\n"
"    c.a = saturate(c.a);\n"
"    c.rgb = clamp(c.rgb, float3(0.0), float3(c.a));\n"
"    return c;\n"
"  }\n"
"  float rmin = min(rate.x, rate.y);\n"
"  uint L = (mips > 1u && rmin > 2.0) ? min((uint)max(0.0, ceil(log2(rmin)) - 1.0), mips - 1u) : 0u;\n"
"  float2 msz = float2(img.get_width(L), img.get_height(L));\n"
"  float2 s = float2(length(dudx * msz), length(dudy * msz));\n"
"  if (max(s.x, s.y) > 2.05) return img.sample(si, uv, gradient2d(dudx, dudy));\n"
"  float ux[5], wx[5], uy[5], wy[5];\n"
"  mb_cr5(uv.x * msz.x - 0.5, 1.0 / msz.x, max(s.x, 1.0), ux, wx);\n"
"  mb_cr5(uv.y * msz.y - 0.5, 1.0 / msz.y, max(s.y, 1.0), uy, wy);\n"
"  float4 c = float4(0.0);\n"
"  float lv = float(L);\n"
// Keep the 25 samples looped to reduce transient driver allocations on Apple GPUs.
#ifdef MB_REMOTE_UPLOAD
"#pragma clang loop unroll(disable)\n"
#endif
"  for (int j = 0; j < 5; j++) {\n"
"    float4 row = float4(0.0);\n"
#ifdef MB_REMOTE_UPLOAD
"#pragma clang loop unroll(disable)\n"
#endif
"    for (int i = 0; i < 5; i++)\n"
"      row += img.sample(si, float2(ux[i], uy[j]), level(lv)) * wx[i];\n"
"    c += row * wy[j];\n"
"  }\n"
"  c.a = saturate(c.a);\n"
"  c.rgb = clamp(c.rgb, float3(0.0), float3(c.a));\n"
"  return c;\n"
"}\n"
"float2 mb_unpack_pair(float pv) {\n"
"  float p = floor(pv + 0.5);\n"
"  float hi = floor(p / 2048.0);\n"
"  return float2(hi / 2047.0, (p - hi * 2048.0) / 2047.0);\n"
"}\n"
"float mb_prog_bezier(float r, float4 cb) {\n"
"  float x = 1.0 - clamp(r, 0.0, 1.0);\n"
"  if (x <= 0.0) return 1.0;\n"
"  if (x >= 1.0) return 0.0;\n"
"  float ax = 3.0 * cb.x - 3.0 * cb.z + 1.0;\n"
"  float bx = 3.0 * cb.z - 6.0 * cb.x;\n"
"  float cx = 3.0 * cb.x;\n"
"  float lo = 0.0, hi = 1.0, t = x, step = 1.0;\n"
"  for (int i = 0; i < 24; i++) {\n"
"    float fx = ((ax * t + bx) * t + cx) * t - x;\n"
"    if (fx == 0.0) break;\n"
"    if (fx < 0.0) lo = t; else hi = t;\n"
"    if (hi - lo <= 2e-6) { t = 0.5 * (lo + hi); break; }\n"
"    float dx = (3.0 * ax * t + 2.0 * bx) * t + cx;\n"
"    if (dx > 1e-6 && abs(2.0 * fx) < step * dx) {\n"
"      float dt = fx / dx;\n"
"      float nt = t - dt;\n"
"      if (nt > lo && nt < hi) {\n"
"        if (abs(dt) <= 2e-6 && dx > 0.02) { t = nt; break; }\n"
"        step = abs(dt);\n"
"        t = nt;\n"
"        continue;\n"
"      }\n"
"    }\n"
"    step = 0.5 * (hi - lo);\n"
"    t = 0.5 * (lo + hi);\n"
"  }\n"
"  float u = 1.0 - t;\n"
"  float y = 3.0 * u * u * t * cb.y + 3.0 * u * t * t * cb.w + t * t * t;\n"
"  return clamp(1.0 - y, 0.0, 1.0);\n"
"}\n"
"float mb_fade_edge(float d, float len, bool progressive, thread bool& in_smooth) {\n"
"  float t = clamp(d / abs(len), 0.0, 1.0);\n"
"  if (len >= 0.0 || progressive) return t;\n"
"  if (t > 0.0 && t < 1.0) in_smooth = true;\n"
"  // 1 - u^3 (4 - 3u), u = 1 - t: flat to C2 where it leaves whole, steepest at t = 1/3, flat (C1) at the cut\n"
"  float u = 1.0 - t;\n"
"  return 1.0 - u * u * u * (4.0 - 3.0 * u);\n"
"}\n"
"fragment float4 fmain(VOut in [[stage_in]], const device Inst* inst [[buffer(0)]],\n"
"    constant U& u [[buffer(1)]], constant G& g [[buffer(2)]], texture2d_array<float> atlas [[texture(0)]],\n"
"    texture2d<float> img [[texture(1)]], texture2d<float> bd [[texture(2)]], texture2d_array<float> catlas [[texture(3)]],\n"
"    texture2d<float> ad_tex [[texture(4)]]) {\n"
"  Inst I = inst[in.iid];\n"
"  int kind = (one_kind == 13 || one_kind == 14 || one_kind == 15) ? 6 : (one_kind >= 0 ? one_kind : int(I.p.y + 0.5));\n"
"  float2 layer_px = u.blur_layer > 0.0 ? in.origin_px : float2(0.0);\n"
"  float2 at_p = (in.pos.xy + layer_px) / u.scale + (u.blur_layer > 0.0 ? float2(0.0) : u.origin);\n"
"  float2 p = at_p, cp = at_p;\n"
"  if (kind != 17 && I.rot.x != 0.0) {\n"
"    float2 d = at_p - I.rot.yz;\n"
"    p = I.rot.yz + float2(in.rot_cs.x * d.x + in.rot_cs.y * d.y, -in.rot_cs.y * d.x + in.rot_cs.x * d.y);\n"
"    cp = I.rot.w > 0.5 ? at_p : p;\n"
"  }\n"
"  // cut to its square, hard; then to its rounded rect, covered as edges are: where cp is the pixel itself, in pixels\n"
"  // against the clips' edges quantized (mb_qpx), so a pixel moved whole pixels with them is cut and covered the same\n"
"  float cover = 1.0;\n"
"  bool px_clip = kind == 17 || I.rot.x == 0.0 || I.rot.w > 0.5;\n"
"  float2 fpx = in.pos.xy + in.origin_px;\n"
"  if (px_clip) {\n"
"    float4 cq = mb_qpx4(I.clip, u.scale);\n"
"    if (fpx.x < cq.x || fpx.y < cq.y || fpx.x > cq.z || fpx.y > cq.w) discard_fragment();\n"
"  } else if (cp.x < I.clip.x || cp.y < I.clip.y || cp.x > I.clip.z || cp.y > I.clip.w) discard_fragment();\n"
"  if ((in.clip_flags & 1u) != 0u) {\n"
"    cover = px_clip ? clip_cover_px(fpx, mb_qpx4(I.rclip, u.scale), I.rc, I.rs, u.scale) : clip_cover(cp, I.rclip, I.rc, I.rs, u.scale);\n"
"    if (cover <= 0.0) discard_fragment();\n"
"  }\n"
"  // and by the clip outside it, where it has one (positive orc: intersection; negative orc: rounded exclusion)\n"
"  if ((in.clip_flags & 2u) != 0u) {\n"
"    if (max(max(I.orc.x, I.orc.y), max(I.orc.z, I.orc.w)) > 0.0) {\n"
"      cover *= px_clip ? clip_cover_px(fpx, mb_qpx4(I.oclip, u.scale), I.orc, I.ors, u.scale) : clip_cover(cp, I.oclip, I.orc, I.ors, u.scale);\n"
"      if (cover <= 0.0) discard_fragment();\n"
"    } else if (min(min(I.orc.x, I.orc.y), min(I.orc.z, I.orc.w)) < 0.0) {\n"
"      if ((one_kind < 0 || one_kind == 4) && I.ors.x < 0.0 && I.ors.x > -0.5) {\n"
"        float4 oq = mb_qpx4(I.oclip, u.scale);\n"
"        float2 from_c = px_clip ? (fpx - 0.5 * (oq.xy + oq.zw)) / u.scale : cp - 0.5 * (I.oclip.xy + I.oclip.zw);\n"
"        float core_r = -I.orc.x;\n"
"        float band_w = max(core_r * (-I.ors.x), 1.0 / u.scale);\n"
"        float t = clamp((length(from_c) - core_r) / band_w, 0.0, 1.0);\n"
"        float cov = t * t * (3.0 - 2.0 * t);\n"
"        if (t > 0.0 && t < 1.0) {\n"
"          float2 px = at_p * u.scale;\n"
"          float guard = min(2.0 * min(cov, 1.0 - cov), 2.0 / 255.0);\n"
"          cov += mb_dither(px + floor(px.yx * 0.5)) * guard;\n"
"        }\n"
"        cover *= cov;\n"
"      } else {\n"
"        cover *= 1.0 - (px_clip ? clip_cover_px(fpx, mb_qpx4(I.oclip, u.scale), -I.orc, I.ors, u.scale) : clip_cover(cp, I.oclip, -I.orc, I.ors, u.scale));\n"
"      }\n"
"      if (cover <= 0.0) discard_fragment();\n"
"    }\n"
"  }\n"
"  bool prog_glass = (kind == 5 && I.pad.z < -0.5);\n"
"  // and faded out towards a cut, each pixel by where it is (scene.pion 52-59)\n"
"  float fade_r = 1.0;\n"
"  if (kind != 17) {\n"
"    bool in_smooth = false;\n"
"    if (I.fade.y != 0.0) fade_r *= mb_fade_edge((cp.y - I.fade.x), I.fade.y, prog_glass, in_smooth);\n"
"    if (I.fade.w != 0.0) fade_r *= mb_fade_edge((I.fade.z - cp.y), I.fade.w, prog_glass, in_smooth);\n"
"    if (I.fadex.y != 0.0) fade_r *= mb_fade_edge((cp.x - I.fadex.x), I.fadex.y, prog_glass, in_smooth);\n"
"    if (I.fadex.w != 0.0) fade_r *= mb_fade_edge((I.fadex.z - cp.x), I.fadex.w, prog_glass, in_smooth);\n"
"    if (fade_r <= 0.0) discard_fragment();\n"
"    // Cross the Bayer phases so each 16px row and column has zero mean in window pixels.\n"
"    if ((kind == 0 || kind == 4) && in_smooth) {\n"
"      float2 px = at_p * u.scale;\n"
"      float guard = min(2.0 * min(fade_r, 1.0 - fade_r), 2.0 / 255.0);\n"
"      fade_r += mb_dither(px + floor(px.yx * 0.5)) * guard;\n"
"    }\n"
"    if (!prog_glass) {\n"
"      cover *= fade_r;\n"
"      if (cover <= 0.0) discard_fragment();\n"
"    }\n"
"  }\n"
"  float4 col = in.color;\n"
"  if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {\n"
"    constexpr sampler s(filter::linear);\n"
"    // within its own cell (c2: where in the atlas, in texels; a colour glyph's MB_ATLAS_COLOR_U across past its place\n"
"    // in theirs), however its rect is stretched or turned: a sample past the cell's edge texels would blend in what\n"
"    // lies beside it (another glyph, one left from before the atlas started over). The words' atlas has a glyph's\n"
"    // cover alone: white, premultiplied, as the colour one would have it.\n"
"    bool colour = kind != 11 && I.c2.x >= 16384.0;\n"
"    float2 at = float2(I.c2.x - (colour ? 16384.0 : 0.0), I.c2.y);\n"
"    // (its page, a page's side of its atlas down for each: atlas_pages.h)\n"
"    float side = colour ? float(catlas.get_height()) : float(atlas.get_height());\n"
"    float layer = max(floor(at.y / side), 0.0);\n"
"    at.y -= layer * side;\n"
"    // One drawn as big as its picture, not turned, its corner on a pixel: each pixel its texel's centre, as\n"
"    // win_render.cpp takes it (worked out of where it is across the rect, a float's division took a texel's\n"
"    // neighbour in where its rounding fell, at 3, 2.625 and 1.5 pixels a point and far across)\n"
"    float2 off = abs(I.rect.zw * u.scale - I.c2.zw);\n"
"    float2 r0 = I.rect.xy * u.scale, r0i = floor(r0 + 0.5);\n"
"    bool exact = I.rot.x == 0.0 && max(off.x, off.y) <= 0.05 && max(abs(r0.x - r0i.x), abs(r0.y - r0i.y)) <= 0.05;\n"
"    float2 tex = exact ? floor((u.blur_layer > 0.0 ? in.pos.xy + in.origin_px : p * u.scale) - r0i) + 0.5 : (u.blur_layer > 0.0 && (kind == 1 || kind == 3) && I.rot.x == 0.0 ? (in.pos.xy + in.origin_px - in.rect_px.xy) / in.rect_px.zw * I.c2.zw : (p - I.rect.xy) / I.rect.zw * I.c2.zw);\n"
"    float2 uv = clamp(at + tex, at + 0.5, at + I.c2.zw - 0.5);\n"
"    // (a texel's centre, a power of two over: the same texel as its place in texels)\n"
"    float4 t = colour ? catlas.sample(s, uv / side, uint(layer)) : float4(atlas.sample(s, uv / side, uint(layer)).r);\n"
"    if (colour && (int(u.gamut_flags + 0.5) & 1) != 0) t = mb_srgb_premul_to_p3(t);\n"
"    if (kind == 1 && I.p.x > 0.5) {\n"
"      float gt = clamp(u.blur_layer > 0.0 && I.rot.x == 0.0 ? (in.pos.x + in.origin_px.x - in.rect_px.x) / max(in.rect_px.z, 1e-6) : (p.x - I.rect.x) / max(I.rect.z, 1e-6), 0.0, 1.0);\n"
"      float4 c0 = float4(col.rgb * col.a, col.a);\n"
"      float4 c1 = float4(I.rr.rgb * I.rr.a, I.rr.a);\n"
"      float4 cm = mix(c0, c1, gt);\n"
"      float ta = colour ? t.a : mb_text_cov(t.a, cm.rgb / max(cm.a, 1e-4), u.text_gamma, u.gamut_flags);\n"
"      return (cm * ta) * cover;\n"
"    }\n"
"    if (kind == 11 && I.pad.w == 0.0 && (I.pad.y != 0.0 || I.pad.z != 0.0)) {\n"
"      float2 guv = (p - I.rect.xy) / max(I.rect.zw, float2(1e-6));\n"
"      float gt = clamp(I.pad.x + guv.x * I.pad.y + guv.y * I.pad.z, 0.0, 1.0);\n"
"      float4 c0 = float4(col.rgb * col.a, col.a);\n"
"      float4 c1 = float4(I.rr.rgb * I.rr.a, I.rr.a);\n"
"      float4 gf = mix(c0, c1, gt);\n"
"      gf.rgb = clamp(gf.rgb + float3(mb_dither(p * u.scale) * gf.a / 255.0), float3(0.0), float3(gf.a));\n"
"      return (gf * t.a) * cover;\n"
"    }\n"
"    if (kind == 1 || kind == 7) {\n"
"      float ta = colour ? t.a : mb_text_cov(t.a, col.rgb, u.text_gamma, u.gamut_flags);\n"
"      return (float4(col.rgb, 1.0) * (ta * col.a)) * cover;\n"
"    }\n"
"    // (a shape's or halo's mask: its cover as it is)\n"
"    if (kind == 11) return (float4(col.rgb, 1.0) * (t.a * col.a)) * cover;\n"
"    if (I.p.w > 0.0) t.rgb = mix(t.rgb, float3(dot(t.rgb, mb_luma_weights(u.gamut_flags))), I.p.w);\n"
"    return (t * col.a) * cover;\n"
"  }\n"
"  if (kind == 6) {\n"
"    // Copyright 2025, Tim Lehmann for whynotmake.it. Adapted from flutter_liquid_glass\n"
"    // liquid_glass_final_render_core.glsl, Apache-2.0.\n"
"    float k = I.pad.w;\n"
"    float4 s_rr = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : float4(I.p.x);\n"
"    float d;\n"
"    float halfMinor = 1e9;\n"
"    float2 extSpineVec = float2(0.0, 0.0);\n"
"    bool single_liquid = (one_kind == 13 || one_kind == 14 || one_kind == 15) || (k <= 0.0);\n"
"    bool no_tail_liquid = (one_kind == 14 || one_kind == 15);\n"
"    bool analytic_grad = false;\n"
"    float2 a_normal = float2(0.0, 0.0);\n"
"    if (single_liquid) {\n"
"      float2 hs = I.rect.zw * 0.5;\n"
"      halfMinor = min(hs.x, hs.y);\n"
"      float2 ct = I.rect.xy + hs;\n"
"      float2 ch = max(hs - float2(halfMinor, halfMinor), float2(0.0, 0.0));\n"
"      extSpineVec = p - clamp(p, ct - ch, ct + ch);\n"
"      if ((no_tail_liquid || k >= -0.5) && I.rect.z > 0.0 && I.rect.w > 0.0) {\n"
"        float rmax = min(max(max(s_rr.x, s_rr.y), max(s_rr.z, s_rr.w)), halfMinor);\n"
"        float reach = ((rmax <= 0.8 * halfMinor) ? (rmax * 1.25) : min(rmax * 1.75, halfMinor * 1.4)) + 0.51;\n"
"        float2 rel = p - ct;\n"
"        float2 ap = abs(rel);\n"
"        float dx = ap.x - hs.x;\n"
"        float dy = ap.y - hs.y;\n"
"        if (ap.x <= hs.x - reach && dy >= dx + 0.51 && ap.y >= 0.51) {\n"
"          d = dy;\n"
"          a_normal = float2(0.0, rel.y >= 0.0 ? 1.0 : -1.0);\n"
"          analytic_grad = true;\n"
"        } else if (ap.y <= hs.y - reach && dx >= dy + 0.51 && ap.x >= 0.51) {\n"
"          d = dx;\n"
"          a_normal = float2(rel.x >= 0.0 ? 1.0 : -1.0, 0.0);\n"
"          analytic_grad = true;\n"
"        } else if (ap.x <= hs.x - reach && ap.y <= hs.y - reach) {\n"
"          d = max(dx, dy);\n"
"        } else {\n"
"          d = no_tail_liquid ? sd_rr(p, I.rect, s_rr) : sd_liquid_single(p, I.rect, s_rr, k);\n"
"        }\n"
"      } else {\n"
"        d = no_tail_liquid ? sd_rr(p, I.rect, s_rr) : sd_liquid_single(p, I.rect, s_rr, k);\n"
"      }\n"
"    } else {\n"
"      d = 1e9;\n"
"      int n_sh = int(g.misc.x + 0.5);\n"
"      for (int i = 0; i < 8; i++) {\n"
"        if (i >= n_sh) break;\n"
"        float di = sd_rr(p, g.shape[i], g.rad[i]);\n"
"        float2 hsi = g.shape[i].zw * 0.5;\n"
"        float hi = min(hsi.x, hsi.y);\n"
"        float2 cti = g.shape[i].xy + hsi;\n"
"        float2 chi = max(hsi - float2(hi, hi), float2(0.0, 0.0));\n"
"        float2 vi = p - clamp(p, cti - chi, cti + chi);\n"
"        if (i == 0) {\n"
"          d = di;\n"
"          halfMinor = hi;\n"
"          extSpineVec = vi;\n"
"        } else {\n"
"          float h = max(k - abs(d - di), 0.0) / k;\n"
"          float w = d < di ? 0.5 * h : 1.0 - 0.5 * h;\n"
"          d = min(d, di) - h * h * k * 0.25;\n"
"          halfMinor = mix(halfMinor, hi, w);\n"
"          extSpineVec = mix(extSpineVec, vi, w);\n"
"        }\n"
"      }\n"
"    }\n"
"    halfMinor = max(halfMinor, 1.0);\n"
"    float sd_px = -d * u.scale;\n"
"    float materialAlpha = clamp(sd_px + 0.5, 0.0, 1.0);\n"
"    float edgeW = max(0.90 * u.scale, 2.6);\n"
"    float outward = -sd_px;\n"
"    float ext_cov = (outward > -0.5) ? (mb_contour_int(max(outward + 0.5, 0.0), edgeW)\n"
"                  - mb_contour_int(max(outward - 0.5, 0.0), edgeW)) : 0.0;\n"
"    if (materialAlpha < 0.01 && ext_cov < 0.01) discard_fragment();\n"
"    float regMix = (one_kind == 15) ? 0.0 : smoothstep(0.105, 0.305, col.a);\n"
"    bool is_clear = (one_kind == 15) ? true : ((one_kind == 14) ? false : (regMix <= 0.0));\n"
"    bool is_adaptive = (one_kind == 15) ? false : (I.c2.z < -0.5);\n"
"    float spot_raw = (I.c2.z < -0.5) ? (-I.c2.z - 1.0) : I.c2.z;\n"
"    bool is_dark = (one_kind == 15) ? false : (!is_clear && luma(col.rgb) < 0.35);\n"
"    float clearVeil = (one_kind == 14) ? 0.0 : (is_clear ? smoothstep(0.005, 0.102, col.a) : 0.0);\n"
"    float droplet = (one_kind == 14) ? 0.0 : (is_clear ? (1.0 - clearVeil) : 0.0);\n"
"    bool is_drop = (one_kind == 14) ? false : ((droplet > 0.001) && single_liquid);\n"
"    float inward = max(-d, 0.0);\n"
"    // Negative bezel opts into whole-aperture medial-spine convex-dome minification;\n"
"    // abs(I.c2.y) intentionally keeps |bezel| as the interior fog/bevel-shadow width.\n"
"    bool convexDome = (I.c2.y < 0.0);\n"
"    float rawBevel = abs(I.c2.y);\n"
"    float rawAmount = max(I.pad.y, 0.0);\n"
"    float colChroma = max(max(col.r, col.g), col.b) - min(min(col.r, col.g), col.b);\n"
"    float solidFade = 1.0 - smoothstep(0.88, 0.99, col.a);\n"
"    float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));\n"
"    float clearBevel = min(rawBevel * lensScale, halfMinor * 0.72);\n"
"    float clearAmount = min(rawAmount * lensScale, halfMinor * 0.58);\n"
"    float regBevel = min(rawBevel * 0.90, 0.58 * halfMinor);\n"
"    float regAmount = min(rawAmount * 0.96, 0.88 * halfMinor);\n"
"    float bevel = mix(clearBevel, regBevel, regMix);\n"
"    float amount = mix(clearAmount, regAmount, regMix);\n"
"    float2 surfaceNormal = float2(0.0, 0.0);\n"
"    float shortening = 0.0;\n"
"    float2 disp = float2(0.0, 0.0);\n"
"    bool need_grad = (inward < max(bevel, 23.0)) || (ext_cov > 0.0) || is_drop;\n"
"    if (need_grad) {\n"
"      if (analytic_grad) {\n"
"        surfaceNormal = a_normal;\n"
"        shortening = 1.0;\n"
"      } else {\n"
"        float e = 0.5;\n"
"        float2 grad = single_liquid\n"
"          ? float2(\n"
"              no_tail_liquid ? (sd_rr(p + float2(e, 0.0), I.rect, s_rr) - sd_rr(p - float2(e, 0.0), I.rect, s_rr)) : (sd_liquid_single(p + float2(e, 0.0), I.rect, s_rr, k) - sd_liquid_single(p - float2(e, 0.0), I.rect, s_rr, k)),\n"
"              no_tail_liquid ? (sd_rr(p + float2(0.0, e), I.rect, s_rr) - sd_rr(p - float2(0.0, e), I.rect, s_rr)) : (sd_liquid_single(p + float2(0.0, e), I.rect, s_rr, k) - sd_liquid_single(p - float2(0.0, e), I.rect, s_rr, k))\n"
"            ) / (2.0 * e)\n"
"          : float2(\n"
"              sd_group(p + float2(e, 0.0), g, k) - sd_group(p - float2(e, 0.0), g, k),\n"
"              sd_group(p + float2(0.0, e), g, k) - sd_group(p - float2(0.0, e), g, k)\n"
"            ) / (2.0 * e);\n"
"        float gradLen = length(grad);\n"
"        surfaceNormal = gradLen > 0.0001 ? grad / gradLen : float2(0.0, 0.0);\n"
"        shortening = sqrt(clamp(gradLen, 0.0, 1.0));\n"
"      }\n"
"      if (!convexDome && inward < bevel && bevel > 0.001 && amount > 0.0) {\n"
"        float bevelX = 1.0 - clamp(inward / bevel, 0.0, 1.0);\n"
"        // iOS 27.0 Glass::clear() inverted-refraction caustic spans ~73% of 14pt bevel (2.20x rawAmount).\n"
"        float clearVeilR = smoothstep(0.005, 0.102, col.a) * (1.0 - smoothstep(0.001, 0.008, abs(I.p.w))) * (1.0 - regMix);\n"
"        float clearBevelX = pow(bevelX, mix(1.0, 0.78, clearVeilR));\n"
"        float clearAmt = amount * mix(1.0, 2.20, clearVeilR);\n"
"        float clearMag = clearAmt * (1.0 - sqrt(max(1.0 - clearBevelX * clearBevelX, 0.0))) * shortening;\n"
"        float regMag = amount * (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0))) * shortening;\n"
"        float mag = mix(clearMag, regMag, regMix);\n"
"        disp = surfaceNormal * (-mag);\n"
"      }\n"
"    }\n"
"    if (convexDome && rawAmount > 0.0) {\n"
"      float domeR = max(halfMinor, 1.0);\n"
"      float sl = length(extSpineVec);\n"
"      float rFrac = clamp(sl / domeR, 0.0, 1.0);\n"
"      float2 domeDir = sl > 0.0001 ? (extSpineVec / sl) : float2(0.0, 0.0);\n"
"      disp = domeDir * min(rawAmount, domeR * 0.70) * (0.35 * rFrac + 0.65 * rFrac * rFrac);\n"
"    }\n"
"    int dropRole = (I.p.w <= -8.0) ? int(floor((-I.p.w + 4.0) / 16.0)) : 0;\n"
"    float rawZoomDelta = (I.p.w <= -8.0) ? ((-I.p.w) - float(dropRole) * 16.0) : ((I.p.w < 0.0) ? (-I.p.w) : 0.0);\n"
"    float lensZoom = clamp(1.0 + rawZoomDelta, 1.0, 3.0);\n"
"    bool isRoleSlid = (dropRole == 1);\n"
"    bool isRoleSw = (dropRole == 2);\n"
"    bool isRoleSeg = (dropRole == 3);\n"
"    bool isRoleTab = (dropRole == 4);\n"
"    bool isRoleLoupe = (dropRole == 5);\n"
"    bool isModernDrop = is_drop && (dropRole >= 1) && (dropRole <= 5);\n"
"    float snellSLip = 0.0;\n"
"    float snellDmag = 0.0;\n"
"    float2 sampleBase = p;\n"
"    if (lensZoom > 1.0001) {\n"
"      float2 zoomC = single_liquid ? (I.rect.xy + I.rect.zw * 0.5) : ((g.gb.xy + g.gb.zw) * 0.5);\n"
"      float zoomMask = (dropRole == 4) ? smoothstep(0.22, 0.52, inward / halfMinor) : 1.0;\n"
"      float invZoom = mix(1.0, 1.0 / lensZoom, zoomMask);\n"
"      sampleBase = zoomC + (p - zoomC) * invZoom;\n"
"    }\n"
"    float dropHairline = 0.0;\n"
"    float pressAmt = 0.0;\n"
"    float menAA = 0.0;\n"
"    float tabRimS = 0.0;\n"
"    if (is_drop) {\n"
"      pressAmt = clamp(I.c2.x, 0.0, 1.0);\n"
"      dropHairline = (1.0 - smoothstep(0.18, 0.62, inward)) * pressAmt;\n"
"      if (isModernDrop) {\n"
"        float2 sn = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, 1.52);\n"
"        snellSLip = sn.y;\n"
"        snellDmag = clamp(sn.x * shortening, -halfMinor, halfMinor);\n"
"        float2 dropDisp = surfaceNormal * snellDmag;\n"
"        if (isRoleSlid && snellSLip > 0.6 && pressAmt > 0.001) {\n"
"          menAA = 0.35 * smoothstep(0.6, 2.0, snellSLip) * pressAmt * droplet;\n"
"        }\n"
"        disp = mix(disp, dropDisp, droplet);\n"
"      } else {\n"
"        float bevelX = (bevel > 0.001) ? (1.0 - clamp(inward / bevel, 0.0, 1.0)) : 0.0;\n"
"        float2 paraxialDisp = -surfaceNormal * (bevelX * bevelX * 3.6 * pressAmt);\n"
"        float2 dropDisp = mix(paraxialDisp, surfaceNormal * 0.85, dropHairline);\n"
"        float dLen = length(dropDisp);\n"
"        if (dLen > halfMinor) dropDisp *= (halfMinor / dLen);\n"
"        disp = mix(disp, dropDisp, droplet);\n"
"      }\n"
"    }\n"
"    float3 refractColor;\n"
"    if (isModernDrop) {\n"
"      // Lifted tab-bar lens (role 4, chroma > 0.04), fitted directly to real iOS 27.0 _UILiquidLensView 3x captures:\n"
"      // - Backdrop pass uses pure isotropic zero-at-boundary strictly-monotonic bell magBell (0 at rimD=0 -> +5.3pt\n"
"      //   peak at rimD=7.8pt -> 0 at rimD=17.5pt; max slope < 1.0): guarantees C0 zero-gap upward/downward tab-bar\n"
"      //   border junction and exact 0.000pt flat crystal interior (rimD >= 17.5pt). Active icons sit above in their\n"
"      //   own content_lens (kind == 8) pass for pure outward contour magnification.\n"
"      // - Refined subtle chromatic dispersion: silky pastel prism on top/bottom lips, whisper-light on curved sides.\n"
"      float rimS = isRoleTab ? clamp((abs(I.pad.z) - 0.04) / 0.12, 0.0, 1.0) * droplet : 0.0;\n"
"      tabRimS = rimS;\n"
"      float rimW = (rimS > 0.0 && pressAmt > 0.001 && d < 0.25) ? 1.0 - smoothstep(-0.25, 0.25, d) : 0.0;\n"
"      if (rimW > 0.0) {\n"
"        float rimHs = halfMinor / 36.6;\n"
"        float rimD = inward / max(rimHs, 0.001);\n"
"        float2 rimLo = single_liquid ? I.rect.xy : g.gb.xy;\n"
"        float2 rimHi = single_liquid ? (I.rect.xy + I.rect.zw) : g.gb.zw;\n"
"        float2 rimOut = p - (rimLo + rimHi) * 0.5;\n"
"        float rimOutL = length(rimOut);\n"
"        float2 rimNv = rimOutL > 0.001 ? normalize(mix(surfaceNormal, rimOut / rimOutL, 0.3)) : surfaceNormal;\n"
"        float2 rimT = float2(rimNv.y, -rimNv.x);\n"
"        float uRim = clamp(rimD / 17.5, 0.0, 1.0);\n"
"        float magBell = (uRim > 0.0 && uRim < 1.0) ? (39.0 * pow(uRim, 1.30) * pow(1.0 - uRim, 1.60)) : 0.0;\n"
"        float2 rimDisp = rimNv * (magBell * rimHs * pressAmt);\n"
"        float rimM = clamp(0.115 * rimD - 0.08, 0.0, 1.0);\n"
"        float2 rimQ0 = p + rimDisp;\n"
"        float3 rimMid = backdrop(bd, g, mix(sampleBase + disp, rimQ0, rimS));\n"
"        refractColor = rimMid;\n"
"        if (rimM < 1.0) {\n"
"          float sideScale = 0.20 + 0.80 * rimNv.y * rimNv.y;\n"
"          float wR0 = 0.085; float wG0 = 0.380; float wB0 = 0.085;\n"
"          float3 rimAcc = rimMid * float3(wR0, wG0, wB0);\n"
"          float sumR = wR0; float sumG = wG0; float sumB = wB0;\n"
"          for (int rk = 1; rk <= 6; rk++) {\n"
"            float u = float(rk) / 6.0;\n"
"            float wO = 0.05 + 0.36 * u;\n"
"            float wG = max(0.0, 0.24 * (1.0 - u / 0.72));\n"
"            float tOff = u * 4.9 * sideScale * rimHs * pressAmt;\n"
"            float nOff = u * 0.42 * sideScale * rimHs * pressAmt;\n"
"            float2 qA = p + rimDisp + rimNv * nOff + rimT * tOff;\n"
"            float2 qB = p + rimDisp - rimNv * nOff - rimT * tOff;\n"
"            float3 cA = backdrop(bd, g, mix(sampleBase + disp, qA, rimS));\n"
"            float3 cB = backdrop(bd, g, mix(sampleBase + disp, qB, rimS));\n"
"            rimAcc += float3(cA.r * wO, (cA.g + cB.g) * wG, cB.b * wO);\n"
"            sumR += wO; sumG += 2.0 * wG; sumB += wO;\n"
"          }\n"
"          rimAcc /= float3(sumR, sumG, sumB);\n"
"          refractColor = mix(rimAcc, rimMid, rimM);\n"
"        }\n"
"        if (rimW < 1.0) refractColor = mix(backdrop(bd, g, sampleBase + disp), refractColor, rimW);\n"
"      } else if (abs(I.pad.z) > 0.001 && snellSLip > (isRoleLoupe ? 0.05 : 0.15) && pressAmt > 0.001) {\n"
"        float iorR = isRoleLoupe ? 1.38 : 1.47;\n"
"        float iorB = isRoleLoupe ? 1.70 : 1.58;\n"
"        float dispR = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorR).x * shortening;\n"
"        float dispB = mb_droplet_snell(inward, rawAmount, halfMinor, dropRole, iorB).x * shortening;\n"
"        float caW = (isRoleLoupe ? smoothstep(0.05, 0.40, snellSLip) : smoothstep(0.15, 1.20, snellSLip)) * clamp(abs(I.pad.z) / 0.04, 0.0, 1.0) * droplet;\n"
"        float dR = clamp(mix(snellDmag, dispR, caW), -halfMinor, halfMinor);\n"
"        float dB = clamp(mix(snellDmag, dispB, caW), -halfMinor, halfMinor);\n"
"        float2 dispR2 = mix(disp, surfaceNormal * dR, droplet);\n"
"        float2 dispB2 = mix(disp, surfaceNormal * dB, droplet);\n"
"        refractColor = float3(\n"
"          backdrop(bd, g, sampleBase + dispR2).r,\n"
"          backdrop(bd, g, sampleBase + disp).g,\n"
"          backdrop(bd, g, sampleBase + dispB2).b\n"
"        );\n"
"      } else {\n"
"        refractColor = backdrop(bd, g, sampleBase + disp);\n"
"      }\n"
"    } else if (inward >= bevel || abs(I.pad.z) * (1.0 - regMix) * amount * u.scale <= 0.25) {\n"
"      refractColor = backdrop(bd, g, sampleBase + disp);\n"
"    } else {\n"
"      float ds = I.pad.z * 0.5 * (1.0 - regMix);\n"
"      refractColor = float3(\n"
"        backdrop(bd, g, sampleBase + disp * (1.0 + ds)).r,\n"
"        backdrop(bd, g, sampleBase + disp).g,\n"
"        backdrop(bd, g, sampleBase + disp * (1.0 - ds)).b\n"
"      );\n"
"    }\n"
"    if (menAA > 0.01) {\n"
"      float aaOff = isModernDrop ? 0.25 : 0.35;\n"
"      float2 nOff = surfaceNormal * aaOff;\n"
"      float2 tOff = float2(-surfaceNormal.y, surfaceNormal.x) * aaOff;\n"
"      float2 mc = sampleBase + disp;\n"
"      float3 menAvg = (backdrop(bd, g, mc + nOff + tOff) + backdrop(bd, g, mc + nOff - tOff)\n"
"                     + backdrop(bd, g, mc - nOff + tOff) + backdrop(bd, g, mc - nOff - tOff)) * 0.25;\n"
"      refractColor = mix(refractColor, menAvg, menAA);\n"
"    }\n"
"    float bgA = (g.misc.y > 0.5) ? clamp(backdrop4(bd, g, sampleBase + disp).a, 0.0, 1.0) : 1.0;\n"
"    float3 emission;\n"
"    float transmittance;\n"
"    float lift;\n"
"    float chromaGain;\n"
"    float contourStr;\n"
"    float contourDirAmt;\n"
"    float bevelShadowStr;\n"
"    float glintLum;\n"
"    float glintFaceGain;\n"
"    float glintVib;\n"
"    float fogT = 0.0;\n"
"    float darkAdGlareW = 0.0;\n"
"    float darkMixSaved = 0.0;\n"
"    float brightTSaved = 0.0;\n"
"    float regExtra = 0.0;\n"
"    if (is_clear) {\n"
"      // iOS 27 clear liquid glass: col.a == 0.0 keeps crystal-clear zero-veil optical lens\n"
"      // (lifted tab-bar / toggle / slider thumb & loupe), while Glass::clear() (col.a ~ 0.102)\n"
"      // matches iOS 27.0 (+32/255 emission, 0.95 transmittance, 1.10 chroma, channel clamp).\n"
"      emission = float3(1.0, 1.0, 1.0) * (0.1255 * clearVeil);\n"
"      transmittance = mix(1.0, 0.95, clearVeil);\n"
"      lift = 0.0;\n"
"      chromaGain = mix(1.08, 1.06, clearVeil);\n"
"      contourStr = 0.0;\n"
"      contourDirAmt = mix(0.32, 0.77, clearVeil);\n"
"      bevelShadowStr = 0.0;\n"
"      glintLum = mix(1.85, 1.35, clearVeil);\n"
"      glintFaceGain = mix(0.14, 0.25, clearVeil);\n"
"      glintVib = mix(2.4, 1.5, clearVeil);\n"
"    } else if (is_adaptive) {\n"
"      bool is_inverting = (I.p.z < 0.0);\n"
"      float2 ad = in.ad;\n"
"      float val = ad.x;\n"
"      bool ad_slotted = (ad.y > 0.5);\n"
"      if (g.misc.y > 0.5) val *= bgA;\n"
"      float baseDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
"      if (is_dark) {\n"
"        float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
"        float denseT = val * solidFade;\n"
"        fogT = denseT * 0.65;\n"
"        brightTSaved = 0.0;\n"
"        regExtra = extra;\n"
"        float darkPow = pow(extra, 1.00);\n"
"        float darkCPow = pow(extra, 1.05);\n"
"        float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
"        float3 darkEm = mix(float3((34.0 + darkBump) / 255.0), col.rgb, pow(extra, 1.5));\n"
"        float darkTrans = mix(0.59, 0.0, darkPow);\n"
"        float darkLift = mix(0.55, 0.0, extra);\n"
"        float darkChroma = mix(1.05, 0.0, darkCPow);\n"
"        emission = darkEm;\n"
"        transmittance = mix(darkTrans, min(darkTrans, 0.24), denseT);\n"
"        lift = mix(darkLift, 0.10, denseT);\n"
"        chromaGain = mix(darkChroma, 0.55, denseT);\n"
"        darkAdGlareW = (1.0 - extra);\n"
"        contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;\n"
"        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
"      } else if (is_inverting && ad_slotted) {\n"
"        float darkMix = val * solidFade;\n"
"        fogT = 0.0;\n"
"        darkMixSaved = darkMix;\n"
"        float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
"        float lightPow = pow(extra, 1.35);\n"
"        float lightBaseDens = mix(0.525, 1.0, lightPow);\n"
"        float darkDens = baseDens;\n"
"        float darkExtra = clamp((darkDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
"        regExtra = mix(extra, darkExtra, darkMix);\n"
"        float darkPow = pow(darkExtra, 1.00);\n"
"        float darkCPow = pow(darkExtra, 1.05);\n"
"        float darkBump = 3.5 * smoothstep(0.0, 0.16, darkExtra) * (1.0 - smoothstep(0.22, 0.38, darkExtra));\n"
"        float3 lightEm = mix(float3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightBaseDens;\n"
"        float3 darkEm = mix(float3((34.0 + darkBump) / 255.0), float3(32.0 / 255.0), pow(darkExtra, 1.5));\n"
"        float lightLift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
"        emission = mix(lightEm, darkEm, darkMix);\n"
"        transmittance = mix(1.0 - lightBaseDens, mix(0.59, 0.0, darkPow), darkMix);\n"
"        lift = mix(lightLift, mix(0.55, 0.0, darkExtra), darkMix);\n"
"        chromaGain = mix(mix(1.00, 0.0, lightPow), mix(1.05, 0.0, darkCPow), darkMix);\n"
"        contourStr = mix(0.43, 0.88, darkMix);\n"
"        contourDirAmt = mix(0.77, 1.0, darkMix);\n"
"        bevelShadowStr = 0.036;\n"
"        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
"      } else {\n"
"        float denseT = val * solidFade;\n"
"        fogT = denseT * 0.60;\n"
"        darkMixSaved = 0.0;\n"
"        float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
"        regExtra = extra;\n"
"        float lightPow = pow(extra, 1.35);\n"
"        float lightBaseDens = mix(0.525, 1.0, lightPow);\n"
"        float lightDens = mix(lightBaseDens, max(lightBaseDens, 0.74), denseT);\n"
"        float lightLift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
"        emission = mix(float3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;\n"
"        transmittance = 1.0 - lightDens;\n"
"        lift = lightLift * (1.0 - 0.5 * denseT);\n"
"        chromaGain = mix(mix(1.00, 0.0, lightPow), 0.55, denseT);\n"
"        contourStr = 0.43;\n"
"        contourDirAmt = 0.77;\n"
"        bevelShadowStr = 0.036;\n"
"        glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
"      }\n"
"    } else if (is_dark) {\n"
"      float darkDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
"      float extra = clamp((darkDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
"      regExtra = extra;\n"
"      float darkPow = pow(extra, 1.00);\n"
"      float darkCPow = pow(extra, 1.05);\n"
"      float darkBump = 3.5 * smoothstep(0.0, 0.16, extra) * (1.0 - smoothstep(0.22, 0.38, extra));\n"
"      emission = mix(float3((34.0 + darkBump) / 255.0), col.rgb, pow(extra, 1.5));\n"
"      transmittance = mix(0.59, 0.0, darkPow);\n"
"      lift = mix(0.55, 0.0, extra);\n"
"      chromaGain = mix(1.05, 0.0, darkCPow);\n"
"      contourStr = 0.88; contourDirAmt = 1.0; bevelShadowStr = 0.036;\n"
"      glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
"    } else {\n"
"      float baseDens = mix(0.404, col.a, smoothstep(0.405, 0.46, col.a));\n"
"      float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
"      regExtra = extra;\n"
"      float lightPow = pow(extra, 1.35);\n"
"      float lightDens = mix(0.525, 1.0, lightPow);\n"
"      emission = mix(float3(253.0 / 255.0, 252.0 / 255.0, 253.0 / 255.0), col.rgb, extra) * lightDens;\n"
"      transmittance = 1.0 - lightDens;\n"
"      lift = mix(0.04, 0.14, smoothstep(0.0, 0.16, extra)) * (1.0 - smoothstep(0.40, 0.95, extra));\n"
"      chromaGain = mix(1.00, 0.0, lightPow);\n"
"      contourStr = 0.43; contourDirAmt = 0.77; bevelShadowStr = 0.036;\n"
"      glintLum = 1.6; glintFaceGain = 0.0; glintVib = 2.85;\n"
"    }\n"
"    if (regMix > 0.001 && fogT > 0.001) {\n"
"      float2 fc = sampleBase + disp;\n"
"      float rD = mix(3.2, 4.2, fogT);\n"
"      float3 s1 = backdrop(bd, g, fc + float2( rD,  rD));\n"
"      float3 s2 = backdrop(bd, g, fc + float2(-rD,  rD));\n"
"      float3 s3 = backdrop(bd, g, fc + float2( rD, -rD));\n"
"      float3 s4 = backdrop(bd, g, fc + float2(-rD, -rD));\n"
"      float3 lowC = (refractColor * 2.0 + s1 + s2 + s3 + s4) * (1.0 / 6.0);\n"
"      float interior = (bevel > 0.001) ? smoothstep(0.30 * bevel, 0.85 * bevel, inward) : 1.0;\n"
"      float dampW = interior * (fogT * 0.72) * regMix;\n"
"      refractColor = mix(refractColor, lowC, dampW);\n"
"    }\n"
"    if (regMix > 0.0 && regMix < 1.0) {\n"
"      emission = mix(float3(0.1255, 0.1255, 0.1255), emission, regMix);\n"
"      transmittance = mix(0.95, transmittance, regMix);\n"
"      lift = mix(0.0, lift, regMix);\n"
"      chromaGain = mix(1.06, chromaGain, regMix);\n"
"      contourStr = mix(0.0, contourStr, regMix);\n"
"      contourDirAmt = mix(0.77, contourDirAmt, regMix);\n"
"      bevelShadowStr = mix(0.0, bevelShadowStr, regMix);\n"
"      glintLum = mix(1.35, glintLum, regMix);\n"
"      glintFaceGain = mix(0.25, glintFaceGain, regMix);\n"
"      glintVib = mix(1.5, glintVib, regMix);\n"
"    }\n"
"    float3 rawRefractColor = refractColor;\n"
"    float3 extRimEnv = refractColor;\n"
"    float extRimValid = 0.0;\n"
"    float extBlurT = 0.0;\n"
"    float extDensFade = 1.0 - smoothstep(0.35, 0.85, regExtra);\n"
"    float extRadLen = length(extSpineVec);\n"
"    float2 extRadDir = extRadLen > 0.001 ? extSpineVec / extRadLen : float2(0.0, 1.0);\n"
"    if (regMix > 0.001 && solidFade > 0.001 && extDensFade > 0.001 && colChroma < 0.16 && inward < 76.0) {\n"
"      float extBlur = max(I.p.w, 0.0);\n"
"      float extRefrSigned = min(I.pad.y, I.pad.y * (1.0 + abs(I.pad.z)));\n"
"      float extRefrGate = smoothstep(-1.0, 0.0, I.pad.y);\n"
"      float extMaxReach = max(3.0 * extBlur + extRefrSigned - 2.0, 0.0) * extRefrGate;\n"
"      if (extMaxReach > 1.0) {\n"
"        extBlurT = smoothstep(2.0, 10.0, extBlur);\n"
"        float extBaseValid = smoothstep(1.0, 4.0, extMaxReach) * extDensFade * extRefrGate;\n"
"        float extTintGate = 1.0 - smoothstep(0.08, 0.16, colChroma);\n"
"        float diffTail = exp(-max(inward - 2.0, 0.0) / 30.0) * (1.0 - smoothstep(52.0, 76.0, inward));\n"
"        float radCenterGate = smoothstep(0.18, 0.55, extRadLen / max(halfMinor, 1.0));\n"
"        float wideGate = smoothstep(4.0, 10.0, extBlur) * smoothstep(24.0, 48.0, halfMinor) * diffTail * radCenterGate;\n"
"        if (wideGate > 0.001) {\n"
"          float2 rDir = extRadDir;\n"
"          float2 tDir = float2(-rDir.y, rDir.x);\n"
"          float dOutNear = inward + min(mix(10.0, 22.0, extBlurT), extMaxReach * 0.60);\n"
"          float dOutFar  = inward + min(mix(18.0, 40.0, extBlurT), extMaxReach * 0.88);\n"
"          float spread   = min(14.0 + 0.36 * inward, extMaxReach * 0.45);\n"
"          float dBack    = min(mix(10.0, 22.0, extBlurT), extMaxReach * 0.45);\n"
"          float3 wNear = backdrop(bd, g, p + rDir * dOutNear);\n"
"          float3 wFarL = backdrop(bd, g, p + rDir * dOutFar - tDir * spread);\n"
"          float3 wFarR = backdrop(bd, g, p + rDir * dOutFar + tDir * spread);\n"
"          float3 wBack = backdrop(bd, g, p - rDir * dBack);\n"
"          float3 wideAmb = wNear * 0.24 + (wFarL + wFarR) * 0.32 + wBack * 0.12;\n"
"          float ambDelta = smoothstep(0.008, 0.052, length(wideAmb - refractColor));\n"
"          float ambY = luma(wideAmb);\n"
"          float3 ambCh = wideAmb - float3(ambY);\n"
"          float ambChLen = length(ambCh);\n"
"          float refY = luma(refractColor);\n"
"          float refChLen = length(refractColor - float3(refY));\n"
"          float neutralRefGate = 1.0 - smoothstep(0.06, 0.16, refChLen);\n"
"          float regDarkAmb = is_dark ? (1.0 - brightTSaved) : darkMixSaved;\n"
"          float lightHeadroom = min(refY + 0.036 * diffTail * smoothstep(0.01, 0.08, ambChLen) * neutralRefGate, mix(0.995, 0.945, smoothstep(0.015, 0.08, ambChLen)));\n"
"          float lightAmbY = clamp(lightHeadroom, 0.0, 0.995);\n"
"          float3 lightAmbD = ambCh * mix(1.00, 1.48, diffTail * neutralRefGate);\n"
"          float sLA = 1.0;\n"
"          if (lightAmbD.r > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.r); else if (lightAmbD.r < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.r));\n"
"          if (lightAmbD.g > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.g); else if (lightAmbD.g < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.g));\n"
"          if (lightAmbD.b > 0.0001) sLA = min(sLA, (1.0 - lightAmbY) / lightAmbD.b); else if (lightAmbD.b < -0.0001) sLA = min(sLA, lightAmbY / (-lightAmbD.b));\n"
"          float3 lightAmbTarget = clamp(float3(lightAmbY) + lightAmbD * clamp(sLA, 0.0, 1.0), 0.0, 1.0);\n"
"          float darkAmbY = clamp(mix(refY, ambY, 0.65) + 0.024 * diffTail * smoothstep(0.01, 0.08, ambChLen), 0.0, 0.995);\n"
"          float3 darkAmbD = ambCh * mix(0.90, 1.12, diffTail);\n"
"          float sDA = 1.0;\n"
"          if (darkAmbD.r > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.r); else if (darkAmbD.r < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.r));\n"
"          if (darkAmbD.g > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.g); else if (darkAmbD.g < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.g));\n"
"          if (darkAmbD.b > 0.0001) sDA = min(sDA, (1.0 - darkAmbY) / darkAmbD.b); else if (darkAmbD.b < -0.0001) sDA = min(sDA, darkAmbY / (-darkAmbD.b));\n"
"          float3 darkAmbTarget = clamp(float3(darkAmbY) + darkAmbD * clamp(sDA, 0.0, 1.0), 0.0, 1.0);\n"
"          float3 ambTarget = mix(lightAmbTarget, darkAmbTarget, regDarkAmb);\n"
"          float ambStr = mix(0.48, 0.30, regDarkAmb) * neutralRefGate;\n"
"          float ambW = ambStr * wideGate * extBaseValid * extTintGate * solidFade * regMix * ambDelta * bgA;\n"
"          refractColor = mix(refractColor, ambTarget, ambW);\n"
"        }\n"
"        if (need_grad && inward < 1.3) {\n"
"          float2 rimDirRaw = mix(surfaceNormal, extRadDir, 0.36 * extBlurT);\n"
"          float rimDirLen = length(rimDirRaw);\n"
"          float2 rimDir = rimDirLen > 0.001 ? rimDirRaw / rimDirLen : surfaceNormal;\n"
"          float2 pEdge = p + surfaceNormal * inward;\n"
"          float dRimNear = min(mix(6.5, 18.0, extBlurT), extMaxReach);\n"
"          float dRimFar  = min(mix(10.0, 38.0, extBlurT), extMaxReach);\n"
"          float3 rNear = backdrop(bd, g, pEdge + rimDir * dRimNear);\n"
"          float3 rFar  = backdrop(bd, g, pEdge + rimDir * dRimFar);\n"
"          extRimEnv = mix(rNear, rFar, mix(0.42, 0.72, extBlurT));\n"
"          extRimValid = extBaseValid * shortening * bgA;\n"
"        }\n"
"      }\n"
"    }\n"
"    float tintDarkEnv = (1.0 - smoothstep(0.18, 0.55, luma(refractColor))) * bgA;\n"
"    float regDarkContour = tintDarkEnv * max(is_dark ? 1.0 : darkMixSaved, smoothstep(0.08, 0.16, colChroma));\n"
"    float regExtContour = mix(0.34, 0.85, regDarkContour) * solidFade;\n"
"    contourStr = mix(contourStr, regExtContour, regMix);\n"
"    float Y = luma(refractColor);\n"
"    float regDarkOpt = is_dark ? 1.0 : darkMixSaved;\n"
"    float transLum = clamp(Y * (1.0 + lift * (1.0 - Y)), 0.0, 1.0);\n"
"    float Lt = clamp(transLum * transmittance, 0.0, 1.0);\n"
"    // Symmetric monotonic p=4 gentle-knee for non-adaptive Regular overlays (extra > 0.09, e.g. 0x80 Menu/Alert, 0xCC Sheet/Drawer):\n"
"    // - Dark overlays (regDarkOpt=1): caps Lt at Lcap=0.295*(1-regExtra) (0x80 Lcap=0.247 -> pure white ~99/255, gray97 ~89/255 vs native 86) while softer chroma knee preserves vivid iOS 27.0 color bleed.\n"
"    // - Light overlays (regDarkOpt=0): floors darkness D=max(transmittance-Lt,0) at Dcap=0.205 -> pure black ~202/255 with continuous grayscale translucency.\n"
"    // Branchless C1 blend: strictly monotonic in Y and col.a, zero change to 0x67 controls (at frost=0, normal contrast) or adaptive glass.\n"
"    float overlayKnee = smoothstep(0.09, 0.16, regExtra) * regMix * (is_adaptive ? 0.0 : 1.0);\n"
"    float darkKneeW = overlayKnee * regDarkOpt;\n"
"    float baseLum = Lt;\n"
"    float kneeScale = 1.0;\n"
"    if (overlayKnee > 0.0) {\n"
"      float lightKneeW = overlayKnee * (1.0 - regDarkOpt) * bgA;\n"
"      float kt = transLum * 2.0;\n"
"      float kt2 = kt * kt;\n"
"      float kDenom = 1.0 + kt2 * kt2;\n"
"      float kInv = pow(kDenom, -0.25);\n"
"      float Lc = Lt * kInv;\n"
"      float D = max(transmittance - Lt, 0.0);\n"
"      float dt = D / 0.205;\n"
"      float dt2 = dt * dt;\n"
"      float dInv = pow(1.0 + dt2 * dt2, -0.25);\n"
"      float Dc = D * dInv;\n"
"      baseLum = Lt + (Lc - Lt) * darkKneeW + (max(transmittance - Dc, 0.0) - Lt) * lightKneeW;\n"
"      float darkKS = pow(kDenom, -0.075);\n"
"      kneeScale = 1.0 + (darkKS - 1.0) * darkKneeW + (dInv - 1.0) * lightKneeW;\n"
"    }\n"
"    float3 chromaVec = (refractColor - float3(Y)) * (chromaGain * abs(I.p.z) * kneeScale);\n"
"    if (darkAdGlareW > 0.001) {\n"
"      if (baseLum > 0.18) {\n"
"        float over = baseLum - 0.18;\n"
"        float capped = 0.18 + 0.115 * (over / (over + 0.115));\n"
"        float newLum = mix(baseLum, capped, darkAdGlareW);\n"
"        chromaVec *= (newLum / max(baseLum, 0.0001));\n"
"        baseLum = newLum;\n"
"      }\n"
"      float3 testRaw = emission + float3(baseLum) + chromaVec;\n"
"      float peak = max(testRaw.r, max(testRaw.g, testRaw.b));\n"
"      if (peak > 0.44) {\n"
"        float lum0 = luma(emission) + baseLum;\n"
"        float s = clamp((0.44 - lum0) / max(peak - lum0, 0.0001), 0.0, 1.0);\n"
"        chromaVec *= mix(1.0, s, darkAdGlareW);\n"
"      }\n"
"    }\n"
"    float3 transmittedColor = float3(baseLum) + chromaVec;\n"
"    float3 rawBase = emission + transmittedColor;\n"
"    // Exact Wave 3 legacy mapping for zero-veil lenses (col.a == 0); channel-clamped saturation for Clear glass\n"
"    float maxC = max(rawBase.r, max(rawBase.g, rawBase.b));\n"
"    float3 legacyBase = rawBase;\n"
"    if (maxC > 1.0) {\n"
"      float lumL = clamp(luma(emission) + baseLum, 0.0, 0.999);\n"
"      float sL = clamp((1.0 - lumL) / max(maxC - lumL, 0.0001), 0.0, 1.0);\n"
"      legacyBase = float3(lumL) + (rawBase - float3(lumL)) * sL;\n"
"    }\n"
"    legacyBase = clamp(legacyBase, 0.0, 1.0);\n"
"    float clearClampW = smoothstep(0.005, 0.102, col.a);\n"
"    float3 baseColor = mix(legacyBase, clamp(rawBase, float3(0.0), float3(1.0)), clearClampW);\n"
"    if (regMix > 0.001 && (maxC > 1.0 || min(rawBase.r, min(rawBase.g, rawBase.b)) < 0.0)) {\n"
"      float lumR = clamp(luma(emission) + baseLum, 0.001, 0.999);\n"
"      float3 dC = rawBase - float3(lumR);\n"
"      float s = 1.0;\n"
"      if (dC.r > 0.0001) s = min(s, (1.0 - lumR) / dC.r);\n"
"      else if (dC.r < -0.0001) s = min(s, lumR / (-dC.r));\n"
"      if (dC.g > 0.0001) s = min(s, (1.0 - lumR) / dC.g);\n"
"      else if (dC.g < -0.0001) s = min(s, lumR / (-dC.g));\n"
"      if (dC.b > 0.0001) s = min(s, (1.0 - lumR) / dC.b);\n"
"      else if (dC.b < -0.0001) s = min(s, lumR / (-dC.b));\n"
"      float3 regProjected = clamp(float3(lumR) + dC * clamp(s, 0.0, 1.0), 0.0, 1.0);\n"
"      float projMix = mix(0.25, mix(0.08, 0.35, regDarkOpt), smoothstep(0.08, 0.16, regExtra));\n"
"      float3 regMapped = mix(clamp(rawBase, float3(0.0), float3(1.0)), regProjected, projMix);\n"
"      baseColor = mix(baseColor, regMapped, regMix);\n"
"    }\n"
"    float holeTrans = is_dark ? min(transmittance, mix(0.295, 0.247, darkKneeW)) : transmittance;\n"
"    float ga = (g.misc.y > 0.5) ? (1.0 - (1.0 - bgA) * clamp(holeTrans, 0.0, 1.0)) : 1.0;\n"
"    // Honor explicit chromatic tints (non-neutral) if a caller requests colored liquid glass\n"
"    bool isTailBubble = no_tail_liquid ? false : (single_liquid && k < -0.5);\n"
"    float prominentT = smoothstep(0.81, 0.85, col.a);\n"
"    if (colChroma > 0.08 && col.a > 0.001) {\n"
"      float tintW = col.a <= 0.40\n"
"        ? col.a * 1.15\n"
"        : mix(0.46, 0.98, smoothstep(0.40, 0.58, col.a));\n"
"      float3 prominentBase = mix(baseColor, col.rgb, tintW);\n"
"      float prominentGa = mix(ga, 1.0, tintW);\n"
"      if (isTailBubble && prominentT < 0.999) {\n"
"        float tClear = 1.0 - smoothstep(0.54, 0.60, col.a);\n"
"        float3 refChroma = refractColor - float3(Y);\n"
"        float3 clearGlass = clamp(col.rgb * (0.635 + 0.375 * clamp(Y, 0.0, 1.0)) + refChroma * 0.24, float3(0.0), float3(1.0));\n"
"        float regTintW = (col.a <= 0.65)\n"
"          ? clamp(col.a * (0.67 / 0.65), 0.0, 0.67)\n"
"          : mix(0.67, 0.99, clamp((col.a - 0.65) / 0.15, 0.0, 1.0));\n"
"        float3 darkFrost = float3(34.0 / 255.0) + refractColor * 0.59;\n"
"        float3 lightFrost = float3(253.0 / 255.0) * 0.525 + refractColor * 0.475;\n"
"        float3 frostedBase = mix(darkFrost, lightFrost, smoothstep(0.20, 0.65, Y));\n"
"        float3 regGlass = clamp(mix(frostedBase, col.rgb, regTintW) + refChroma * mix(0.14, 0.06, clamp((col.a - 0.65) / 0.15, 0.0, 1.0)), float3(0.0), float3(1.0));\n"
"        float3 glassColor = mix(regGlass, clearGlass, tClear);\n"
"        float glassGa = mix(ga, 1.0, clamp(mix(regTintW, col.a * 1.40, tClear), 0.0, 1.0));\n"
"        baseColor = mix(glassColor, prominentBase, prominentT);\n"
"        ga = mix(glassGa, prominentGa, prominentT);\n"
"      } else {\n"
"        baseColor = prominentBase;\n"
"        ga = prominentGa;\n"
"      }\n"
"    }\n"
"    float spot = 0.0;\n"
"    if (spot_raw > 0.5) {\n"
"      float q = spot_raw - 1.0;\n"
"      float qx = floor(q * 0.000244140625);\n"
"      float qy = q - qx * 4096.0;\n"
"      float2 gp = I.rect.xy + float2(qx * 0.5 - 256.0, qy * 0.5 - 256.0);\n"
"      float gr = max(min(I.rect.z, I.rect.w) * 1.5, 64.0);\n"
"      spot = 1.0 - smoothstep(gr * 0.1, gr, length(p - gp));\n"
"      float spotGain = (isTailBubble && colChroma > 0.08 && prominentT < 0.999) ? 0.16 : 0.08;\n"
"      baseColor = clamp(baseColor + float3(spotGain * spot), 0.0, 1.0);\n"
"    }\n"
"    float2 rn = float2(0.0, 0.0);\n"
"    float tangency = 0.0;\n"
"    if (need_grad) {\n"
"      float2 la = g.misc.zw;\n"
"      rn = float2(\n"
"        surfaceNormal.x * la.x + surfaceNormal.y * la.y,\n"
"        -surfaceNormal.x * la.y + surfaceNormal.y * la.x\n"
"      );\n"
"      tangency = abs(rn.x);\n"
"    }\n"
"    float3 result = baseColor;\n"
"    // (a) Inner bevel shadow (subtracts only transmittedColor; lightFacing = -rn.y)\n"
"    if (bevelShadowStr >= 0.001 && inward < 23.0) {\n"
"      float lightFacing = -rn.y;\n"
"      float shadowShift = 6.0 * lightFacing;\n"
"      float penumbra = 2.0 * shadowShift;\n"
"      float bevelLeading = penumbra > 0.001 ? smoothstep(0.0, penumbra, inward) : 1.0;\n"
"      float bevelFalloff = 1.0 - smoothstep(0.0, 16.0, inward - shadowShift);\n"
"      float wrappedFacing = smoothstep(0.0, 1.0, lightFacing * 0.5 + 0.5);\n"
"      float bevelDir = mix(1.0, wrappedFacing, 0.5);\n"
"      float bevelShadow = clamp(bevelLeading * bevelFalloff * bevelDir * bevelShadowStr, 0.0, 1.0);\n"
"      result = max(result - transmittedColor * bevelShadow, float3(0.0));\n"
"    }\n"
"    // (b) Glint (clear glass top/bottom specular rim + unified bevel wall for Glass::clear)\n"
"    float clearVeilC = smoothstep(0.005, 0.102, col.a);\n"
"    if (I.c2.x > 0.01 && inward < 6.0 && regMix < 0.999) {\n"
"      float glintProfile = mix(\n"
"                         clamp(1.0 - inward / 1.2, 0.0, 1.0) + 0.21 * clamp(1.0 - inward / 4.8, 0.0, 1.0),\n"
"                         clamp(1.0 - inward / 1.35, 0.0, 1.0) + 0.24 * clamp(1.0 - inward / 5.5, 0.0, 1.0),\n"
"                         clearVeilC);\n"
"      float dirLobe = pow(max(1.0 - tangency, 0.0), mix(0.85, 1.35, clearVeilC));\n"
"      float lobe = mix(mix(0.30, 0.08, clearVeilC), 1.0, dirLobe);\n"
"      float tabRimAmt = droplet * (isRoleTab ? clamp((abs(I.pad.z) - 0.04) / 0.12, 0.0, 1.0) : 0.0);\n"
"      float glintGain = max(0.58 * clearVeilC, 0.44 * tabRimAmt);\n"
"      float glint = clamp(I.c2.x * glintGain * lobe * glintProfile + spot * 0.08 * glintProfile, 0.0, 1.0) * (1.0 - regMix);\n"
"      float resLum = luma(result);\n"
"      float3 glintTarget = float3(glintLum) + result * glintFaceGain + (result - float3(resLum)) * glintVib;\n"
"      result = clamp(mix(result, glintTarget, glint), 0.0, 1.0);\n"
"      ga = mix(ga, 1.0, glint);\n"
"    }\n"
"    float clrWallW = clearVeilC * (1.0 - regMix);\n"
"    if (clrWallW > 0.001 && inward < 4.0) {\n"
"      float clrAcross = pow(max(1.0 - rn.y * rn.y, 0.0), 1.8);\n"
"      float clrInvS = 1.0 / max(u.scale, 1.0);\n"
"      float clrW0 = mix(max(0.20, 0.50 * clrInvS), max(0.28, 0.75 * clrInvS), clrAcross);\n"
"      float clrL  = mix(0.06, 0.12, clrAcross);\n"
"      float clrCov = mb_bevel_cov(sd_px, u.scale, clrW0, clrL);\n"
"      float clrHair = clamp(clrCov / max(materialAlpha, 0.001), 0.0, 1.0) * clrAcross * clrWallW;\n"
"      if (clrHair > 0.001) {\n"
"        float3 clrEnv = backdrop(bd, g, p + surfaceNormal * 1.2);\n"
"        float clrBrightGate = smoothstep(0.55, 0.90, luma(clrEnv)) * 0.55;\n"
"        float3 clrWall = pow(max(clrEnv, float3(1e-6)), float3(1.75)) * 0.695;\n"
"        result = mix(result, clrWall, clrHair * clrBrightGate);\n"
"      }\n"
"    }\n"
"    if (regMix > 0.001) {\n"
"      float regDark = is_dark ? 1.0 : darkMixSaved;\n"
"      float regDarkRim = regDark * tintDarkEnv;\n"
"      float tintChroma = smoothstep(0.08, 0.16, colChroma);\n"
"      if (I.c2.x > 0.01 && inward < 12.0 && solidFade > 0.001) {\n"
"        float along = -rn.y;\n"
"        float lit = max(along, 0.0);\n"
"        float opp = max(-along, 0.0);\n"
"        float lit2 = lit * lit;\n"
"        float opp2 = opp * opp;\n"
"        float diagPos = max(rn.x * rn.y, 0.0) * 2.0;\n"
"        float diagNeg = max(-rn.x * rn.y, 0.0) * 2.0;\n"
"        float regLobe = 1.0 * (lit2 * lit2) + mix(0.96, 0.94, regDark) * (opp2 * opp2) + mix(0.22, 0.30, regDark) * (diagPos * diagPos) + mix(0.18, 0.24, regDark) * (diagNeg * diagNeg) + 0.06 * regDark;\n"
"        float regCore = exp(-max(0.0, inward - 0.15) / 0.55);\n"
"        float regTailLight = exp(-inward / 2.2);\n"
"        float regTailDark  = exp(-inward / 3.8);\n"
"        float regTail = mix(regTailLight, regTailDark, regDark);\n"
"        float resY = luma(result);\n"
"        float regEaseLight = 1.0 / max(1.0 - 0.75 * resY, 0.25);\n"
"        float regEase = mix(regEaseLight, pow(max(1.0 - resY, 0.0), 0.25), regDarkRim);\n"
"        float regRimGain = 1.0 * clamp(I.c2.x / 0.6, 0.0, 1.5);\n"
"        float regCoreW = mix(0.21, 0.24, regDark) * (1.0 - tintChroma);\n"
"        float regTailW = mix(0.030, 0.055, regDark) * (1.0 - tintChroma);\n"
"        float lipY = resY;\n"
"        if (inward < 3.0 && regDarkRim < 0.999 && tintChroma < 0.999) {\n"
"          float2 tang = float2(-surfaceNormal.y, surfaceNormal.x) * 3.0;\n"
"          float3 lt1 = backdrop(bd, g, sampleBase + disp + tang);\n"
"          float3 lt2 = backdrop(bd, g, sampleBase + disp - tang);\n"
"          float avgBgY = (Y + luma(lt1) + luma(lt2)) * (1.0 / 3.0);\n"
"          lipY = clamp(luma(emission) + clamp(avgBgY * (1.0 + lift * (1.0 - avgBgY)) * transmittance, 0.0, 1.0), 0.0, 1.0);\n"
"        }\n"
"        float brightLip = smoothstep(0.77, 0.92, lipY) * (1.0 - regDarkRim) * (1.0 - tintChroma);\n"
"        float lipProfile = exp(-max(0.0, inward - 0.70) / 0.55);\n"
"        float tailShort = no_tail_liquid ? 1.0 : ((single_liquid && k < -0.5) ? shortening : 1.0);\n"
"        float regRim = (regRimGain * regLobe * (regEase * (regCoreW * regCore + regTailW * regTail) + 0.72 * brightLip * lipProfile) + spot * 0.10 * regCore) * solidFade * regMix * tailShort;\n"
"        float regDarkEff = is_dark ? (1.0 - brightTSaved) : darkMixSaved;\n"
"        float extRimCoreMask = 1.0 - smoothstep(0.55, 0.95, inward);\n"
"        float3 rimSrc = mix(refractColor, extRimEnv, extRimValid * extRimCoreMask * (1.0 - tintChroma));\n"
"        float rimSrcY = luma(rimSrc);\n"
"        float3 rimSrcChroma = rimSrc - float3(rimSrcY);\n"
"        float rimPeak = max(0.0, max(rimSrcChroma.r, max(rimSrcChroma.g, rimSrcChroma.b)));\n"
"        float extRimW = extRimValid * extRimCoreMask * (1.0 - tintChroma);\n"
"        float3 rimTarget = clamp(float3(1.0 - rimPeak * 0.25 * extRimW) + rimSrcChroma * mix(1.0, mix(1.12, 1.40, regDarkEff), extRimW), 0.0, 1.0);\n"
"        float3 neutralRimRes = mix(result, rimTarget, clamp(regRim, 0.0, 1.0));\n"
"        float gaRim = mix(ga, 1.0, clamp(regRim, 0.0, 1.0));\n"
"        if (extRimValid > 0.001 && inward < 1.2 && tintChroma < 0.999) {\n"
"          float extRimGate = smoothstep(0.0, 0.6, I.c2.x);\n"
"          float extDiff = smoothstep(0.02, 0.18, length(extRimEnv - rawRefractColor));\n"
"          float extLip = exp(-inward / 0.28) * (1.0 - smoothstep(0.65, 1.05, inward));\n"
"          float extDir = mix(0.62, 1.0, min(abs(rn.y) * 1.15, 1.0));\n"
"          float extY = luma(extRimEnv);\n"
"          float3 extCh = extRimEnv - float3(extY);\n"
"          float lightLum = clamp(mix(0.985, extY, mix(0.24, 0.14, extBlurT)), 0.84, 0.985);\n"
"          float3 lightD = extCh * mix(0.95, 0.55, extBlurT);\n"
"          float sL = 1.0;\n"
"          if (lightD.r > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.r); else if (lightD.r < -0.0001) sL = min(sL, lightLum / (-lightD.r));\n"
"          if (lightD.g > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.g); else if (lightD.g < -0.0001) sL = min(sL, lightLum / (-lightD.g));\n"
"          if (lightD.b > 0.0001) sL = min(sL, (1.0 - lightLum) / lightD.b); else if (lightD.b < -0.0001) sL = min(sL, lightLum / (-lightD.b));\n"
"          float3 extReflLight = clamp(float3(lightLum) + lightD * clamp(sL, 0.0, 1.0), 0.0, 1.0);\n"
"          float darkLum = clamp(extY * 1.28 + 0.16, 0.0, 0.90);\n"
"          float3 darkD = extCh * mix(2.15, 2.75, extBlurT);\n"
"          float sD = 1.0;\n"
"          if (darkD.r > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.r); else if (darkD.r < -0.0001) sD = min(sD, darkLum / (-darkD.r));\n"
"          if (darkD.g > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.g); else if (darkD.g < -0.0001) sD = min(sD, darkLum / (-darkD.g));\n"
"          if (darkD.b > 0.0001) sD = min(sD, (1.0 - darkLum) / darkD.b); else if (darkD.b < -0.0001) sD = min(sD, darkLum / (-darkD.b));\n"
"          float3 extReflDark = clamp(float3(darkLum) + darkD * clamp(sD, 0.0, 1.0), 0.0, 1.0);\n"
"          float3 extRefl = mix(extReflLight, extReflDark, regDarkEff);\n"
"          float extMixW = clamp(mix(mix(0.65, 0.52, extBlurT), mix(0.88, 0.86, extBlurT), regDarkEff) * extRimGate * extDir * extLip * extDiff * extRimValid * solidFade * regMix * (1.0 - tintChroma), 0.0, 0.90);\n"
"          neutralRimRes = mix(neutralRimRes, extRefl, extMixW);\n"
"          gaRim = mix(gaRim, 1.0, extMixW);\n"
"        }\n"
"        if (tintChroma > 0.001) {\n"
"          float stainedT = isTailBubble ? (1.0 - smoothstep(0.81, 0.85, col.a)) : 0.0;\n"
"          float lightEnv = smoothstep(0.45, 0.85, Y) * stainedT;\n"
"          float tintCore = exp(-inward / 0.80);\n"
"          float tintTail = exp(-inward / 3.2);\n"
"          float lightRimMask = mix(1.0, smoothstep(0.38, 0.65, inward) * 0.40, lightEnv);\n"
"          float tintRimAmt = clamp(regRimGain * regLobe * (0.95 * tintCore + 0.12 * tintTail) * solidFade * regMix * tailShort * lightRimMask, 0.0, 1.0);\n"
"          float3 rLin = pow(max(result, float3(0.0)), float3(2.2));\n"
"          float brightTint = smoothstep(0.40, 0.70, resY);\n"
"          float3 tintLit = pow(clamp(rLin * (1.0 + mix(1.05, 0.65, brightTint) * tintRimAmt) + float3(mix(0.007, 0.002, brightTint) * tintRimAmt), float3(0.0), float3(1.0)), float3(1.0 / 2.2));\n"
"          if (stainedT > 0.001) {\n"
"            float tReg = smoothstep(0.54, 0.62, col.a);\n"
"            float outerDarkW = (1.0 - smoothstep(0.28, 0.58, inward)) * lightEnv * solidFade * regMix;\n"
"            tintLit *= mix(1.0, 0.86, outerDarkW);\n"
"            float tintPeak = smoothstep(0.38, 0.62, inward) * exp(-max(0.0, inward - 0.65) / 0.55);\n"
"            float tintEdge = exp(-inward / 0.55);\n"
"            float rimProfile = mix(tintEdge, tintPeak, lightEnv);\n"
"            float rimStrength = mix(1.0, 0.82, lightEnv);\n"
"            float rimAmt = clamp(regRimGain * (regLobe * 0.68 + 0.10) * rimProfile * rimStrength * solidFade * regMix * stainedT * tailShort, 0.0, 0.68);\n"
"            float3 specCol = clamp(col.rgb * mix(1.65, 1.45, tReg) + float3(mix(0.24, 0.12, tReg)), float3(0.0), float3(1.0));\n"
"            tintLit = mix(tintLit, specCol, rimAmt);\n"
"          }\n"
"          result = mix(neutralRimRes, tintLit, tintChroma);\n"
"          ga = mix(gaRim, mix(ga, 1.0, tintRimAmt), tintChroma);\n"
"        } else {\n"
"          result = neutralRimRes;\n"
"          ga = gaRim;\n"
"        }\n"
"      }\n"
"    }\n"
"    if (isModernDrop) {\n"
"      float backdropLuma = clamp(Y, 0.0, 1.0);\n"
"      float brightBg = smoothstep(0.35, 0.75, backdropLuma);\n"
"      float liftGain = isRoleLoupe ? 0.020 : (isRoleTab ? 0.025 : (isRoleSeg ? 0.014 : 0.098));\n"
"      float3 dropRes = clamp(refractColor + float3(liftGain * pressAmt * (1.0 - backdropLuma)), 0.0, 1.0);\n"
"      float domeScale = clamp(I.rect.w / 38.4, 0.80, 1.35);\n"
"      float sizeGate = smoothstep(28.0, 36.0, I.rect.w);\n"
"      float roleVol = isRoleLoupe ? 0.0 : (isRoleSeg ? 0.65 : (isRoleTab ? mix(0.32, 0.30, brightBg) : 1.0));\n"
"      float upperFace = smoothstep(-0.15, 0.85, -surfaceNormal.y);\n"
"      float qTop = (inward - 8.5 * domeScale) / (6.2 * domeScale);\n"
"      float topEnv = exp(-qTop * qTop) * upperFace * smoothstep(0.55, 1.80, inward);\n"
"      dropRes *= (1.0 - mix(0.20, 0.082, brightBg) * roleVol * sizeGate * pressAmt * topEnv);\n"
"      float sideArc = pow(max(abs(surfaceNormal.x), 0.0), 1.6);\n"
"      float sideEnv = exp(-max(inward - 1.5, 0.0) / 4.2) * smoothstep(0.25, 1.20, inward);\n"
"      dropRes *= (1.0 - mix(0.16, 0.065, brightBg) * (isRoleLoupe ? 0.0 : (isRoleSeg ? 0.55 : (isRoleTab ? mix(0.25, 0.28, brightBg) : 1.0))) * sizeGate * pressAmt * sideArc * sideEnv);\n"
"      float lowerFace = smoothstep(0.10, 0.85, surfaceNormal.y);\n"
"      float lowEnv = exp(-max(inward - 2.0, 0.0) / 5.5) * smoothstep(0.50, 1.60, inward);\n"
"      dropRes = clamp(dropRes + float3(mix(0.032, 0.025, brightBg) * lowerFace * lowEnv * (isRoleLoupe ? mix(0.65, 0.45, brightBg) : (isRoleSeg ? 0.45 : (isRoleTab ? mix(0.30, 0.60, brightBg) : 1.0))) * sizeGate * pressAmt), 0.0, 1.0);\n"
"      // iOS 27 3D crystal dome volume for lifted tab lens (1.4..13.5pt bevel wall + lower caustic; flat center >= 18pt)\n"
"      if (isRoleTab && tabRimS > 0.001 && pressAmt > 0.001 && inward < 14.0) {\n"
"        float wallBand = smoothstep(1.4, 4.2, inward) * (1.0 - smoothstep(8.2, 13.5, inward));\n"
"        float dirShade = mix(0.38, 1.0, smoothstep(-0.55, 0.75, -surfaceNormal.y) * 0.62 + 0.38 * abs(surfaceNormal.x));\n"
"        dropRes *= (1.0 - mix(0.14, 0.036, brightBg) * wallBand * dirShade * pressAmt * tabRimS);\n"
"        float botGlow = smoothstep(0.15, 0.90, surfaceNormal.y) * smoothstep(0.8, 2.6, inward) * (1.0 - smoothstep(5.0, 11.0, inward));\n"
"        dropRes = clamp(dropRes + float3(mix(0.044, 0.026, brightBg) * botGlow * pressAmt * tabRimS), 0.0, 1.0);\n"
"      }\n"
"      // Stage A: Razor-thin inner 3D crystal specular rim (0.9pt crisp white crescent)\n"
"      bool isThinLens = isRoleTab || isRoleLoupe;\n"
"      if (pressAmt > 0.001 && inward < 12.0) {\n"
"        float litTop = max(-surfaceNormal.y, 0.0);\n"
"        float litBot = max(surfaceNormal.y, 0.0);\n"
"        float lobeFloor = isRoleTab ? mix(0.10, 0.28, tabRimS) : (isRoleLoupe ? 0.14 : 0.05);\n"
"        float dirLobe = 0.96 * (litTop * litTop * litTop) + 1.00 * (litBot * litBot * litBot) + lobeFloor;\n"
"        float rimStart = isRoleSw ? 0.60 : 0.45;\n"
"        float rimPeak  = isRoleSw ? 0.95 : 0.75;\n"
"        float rimRise = smoothstep(rimStart, rimPeak, inward);\n"
"        float rimInset = max(inward - rimPeak, 0.0);\n"
"        float rimEnv = rimRise * (0.90 * exp(-rimInset / 0.36) + 0.12 * exp(-rimInset / 1.15));\n"
"        float tabRimBoost = isRoleTab ? mix(0.28, 0.52, tabRimS) : (isRoleLoupe ? 0.34 : 0.24);\n"
"        float tabRimBright = isRoleTab ? mix(0.34, 0.58, tabRimS) : (isRoleLoupe ? 0.34 : 0.14);\n"
"        float rimStr = mix(tabRimBoost, tabRimBright, brightBg) * dirLobe * rimEnv * pressAmt;\n"
"        dropRes = mix(dropRes, float3(1.0), clamp(rimStr, 0.0, 1.0));\n"
"      }\n"
"      // Stage B: Slim Apple-exact closed-form analytic 3D bevel wall (precision pearl-silver lip Y~214 on light)\n"
"      float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.35);\n"
"      float invS = 1.0 / max(u.scale, 1.0);\n"
"      float hsWall = clamp(halfMinor / 19.2, 0.72, 1.25);\n"
"      float w0_top = (isRoleSw ? 0.30 : (isThinLens ? mix(0.18, 0.20, brightBg) : 0.24)) * hsWall;\n"
"      float w0_side = isThinLens ? max(0.24 * hsWall, 0.95 * invS) : max(0.52 * hsWall, 1.55 * invS);\n"
"      float w0_eff = mix(w0_top, w0_side, across);\n"
"      float L_eff  = (isThinLens ? mix(mix(0.08, 0.13, across), mix(0.10, 0.13, across), brightBg) : mix(0.12, 0.42, across)) * hsWall;\n"
"      float wallCov = mb_bevel_cov(sd_px, u.scale, w0_eff, L_eff);\n"
"      float wallRaw = clamp(wallCov / max(materialAlpha, 0.001), 0.0, 1.0);\n"
"      float wallBlend = wallRaw * (isThinLens ? 0.82 : 0.94) * pressAmt;\n"
"      if (wallBlend > 0.001) {\n"
"        float3 envBg = backdrop(bd, g, p + surfaceNormal * 1.2);\n"
"        float envY = luma(envBg);\n"
"        float envChroma = max(envBg.r, max(envBg.g, envBg.b)) - min(envBg.r, min(envBg.g, envBg.b));\n"
"        float brightEnv = smoothstep(0.35, 0.75, envY);\n"
"        float satEnv = smoothstep(0.10, 0.35, envChroma);\n"
"        float wallMix = isThinLens ? (wallRaw * mix(mix(0.62, 0.56, tabRimS), mix(0.92, 0.76, tabRimS), brightEnv) * pressAmt) : wallBlend;\n"
"        float tabMulDark = mix(0.50, 0.62, tabRimS);\n"
"        float tabMulBright = mix(mix(0.79, 0.72, across), mix(0.84, 0.79, across), tabRimS);\n"
"        float neutralMul = isThinLens ? mix(tabMulDark, tabMulBright, brightEnv) : mix(0.26, mix(0.80, 0.72, across), brightEnv);\n"
"        float3 neutralTint = envBg * neutralMul;\n"
"        float3 satTint = pow(max(envBg, float3(0.0001)), float3(1.25)) * mix(0.72, 0.84, isRoleTab ? tabRimS : 0.0);\n"
"        dropRes = mix(dropRes, mix(neutralTint, satTint, satEnv), wallMix);\n"
"      }\n"
"      // Stage C: Segmented prismatic edge dispersion AFTER Stage B\n"
"      if (!isRoleLoupe && pressAmt > 0.001 && inward < 12.0 && abs(I.pad.z) > 0.005) {\n"
"        float chromaGate = smoothstep(0.005, 0.04, abs(I.pad.z));\n"
"        float pBand = smoothstep(0.45, 0.75, inward) * (1.0 - smoothstep(1.35, 2.20, inward)) * pressAmt * chromaGate * (1.0 - tabRimS);\n"
"        float hw = smoothstep(0.35, 0.85, abs(surfaceNormal.x));\n"
"        float3 pDark = mix(float3(-0.025, 0.015, 0.045), float3(0.048, 0.012, -0.032), hw);\n"
"        float3 pLight = mix(float3(-0.085, 0.0, 0.0), float3(-0.015, -0.075, -0.135), hw);\n"
"        float3 pAdd = mix(pDark, pLight, brightBg);\n"
"        dropRes = clamp(dropRes + pAdd * pBand, 0.0, 1.0);\n"
"      }\n"
"      result = mix(result, dropRes, droplet);\n"
"    } else if (is_drop) {\n"
"      float backdropLuma = clamp(Y, 0.0, 1.0);\n"
"      float brightBg = smoothstep(0.35, 0.75, backdropLuma);\n"
"      float liftGain = isRoleTab ? 0.025 : (isRoleSeg ? 0.008 : 0.101);\n"
"      float lensLift = liftGain * pressAmt * (1.0 - backdropLuma) * (1.0 - dropHairline);\n"
"      result = clamp(result + float3(lensLift), 0.0, 1.0);\n"
"      float domeScale = clamp(I.rect.w / 38.0, 0.85, 1.35);\n"
"      float sizeGate = smoothstep(28.0, 36.0, I.rect.w);\n"
"      float upperFace = smoothstep(0.0, 0.75, -surfaceNormal.y);\n"
"      float qDome = (inward - 9.2 * domeScale) / (5.6 * domeScale);\n"
"      float domeEnv = exp(-qDome * qDome) * upperFace * smoothstep(0.65, 1.85, inward);\n"
"      float domeStr = mix(0.196, 0.086, brightBg) * sizeGate;\n"
"      result *= (1.0 - domeStr * domeEnv * pressAmt);\n"
"      float lightSh = smoothstep(0.75, 1.80, inward) * (1.0 - smoothstep(4.5, 8.5, inward))\n"
"                    * upperFace * brightBg * sizeGate;\n"
"      result *= (1.0 - 0.032 * lightSh * pressAmt);\n"
"      if (pressAmt > 0.001 && inward < 12.0) {\n"
"        float along = surfaceNormal.y;\n"
"        float lit = max(along, 0.0);\n"
"        float opp = max(-along, 0.0);\n"
"        float lobe = 1.0 * (lit * lit * lit) + 1.0 * (opp * opp * opp) + 0.14;\n"
"        float insetPt = max(0.0, inward - 0.60);\n"
"        float core = exp(-insetPt / 0.48);\n"
"        float shoulder = exp(-insetPt / 1.8);\n"
"        float ease = pow(max(1.0 - clamp(luma(result), 0.0, 1.0), 0.0), 0.30);\n"
"        float rimGain = isRoleSeg ? 0.85 : (isRoleTab ? 0.75 : 1.0);\n"
"        float rimLight = pressAmt * rimGain * lobe * ease * (0.205 * core + 0.025 * shoulder) * (1.0 - dropHairline);\n"
"        result = mix(result, float3(1.0), clamp(rimLight, 0.0, 1.0));\n"
"      }\n"
"      if (isRoleSeg && pressAmt > 0.01) {\n"
"        float prismBand = smoothstep(0.40, 0.80, inward) * (1.0 - smoothstep(1.15, 1.85, inward))\n"
"                        * (1.0 - dropHairline) * pressAmt;\n"
"        if (prismBand > 0.001) {\n"
"          float hW = smoothstep(0.35, 0.85, abs(surfaceNormal.x));\n"
"          float3 rawD = mix(float3(-0.045, 0.015, 0.030), float3(0.075, -0.015, -0.060), hW);\n"
"          float3 darkPrism = (rawD - float3(luma(rawD))) * 0.60 * prismBand;\n"
"          float3 lightPrism = mix(float3(-0.068, 0.0, 0.0), float3(-0.055, -0.148, -0.188), hW) * prismBand;\n"
"          float3 pD = mix(darkPrism, lightPrism, brightBg);\n"
"          float sP = 1.0;\n"
"          if (pD.r > 0.0001) sP = min(sP, (1.0 - result.r) / pD.r); else if (pD.r < -0.0001) sP = min(sP, result.r / (-pD.r));\n"
"          if (pD.g > 0.0001) sP = min(sP, (1.0 - result.g) / pD.g); else if (pD.g < -0.0001) sP = min(sP, result.g / (-pD.g));\n"
"          if (pD.b > 0.0001) sP = min(sP, (1.0 - result.b) / pD.b); else if (pD.b < -0.0001) sP = min(sP, result.b / (-pD.b));\n"
"          result = clamp(result + pD * clamp(sP, 0.0, 1.0), 0.0, 1.0);\n"
"        }\n"
"      }\n"
"      if (dropHairline > 0.001) {\n"
"        float across = pow(max(1.0 - surfaceNormal.y * surfaceNormal.y, 0.0), 1.75);\n"
"        float shadeTB = mix(0.047, 0.161, brightBg);\n"
"        float shadeEnds = mix(0.063, 0.239, brightBg);\n"
"        float shade = mix(shadeTB, shadeEnds, across) * pressAmt;\n"
"        result = max(result - float3(shade * dropHairline), float3(0.0));\n"
"      }\n"
"    }\n"
"    result = clamp(result + mb_dither(p * u.scale) / 255.0, 0.0, 1.0);\n"
"    // (c) External dark contour (iOS 27.0: Regular controls place their bevel contour strictly outside the silhouette so circles keep full geometric width)\n"
"    float extUseCov = ext_cov;\n"
"    float contourDir = mix(1.0, tangency, contourDirAmt);\n"
"    if (outward > -0.5 && regMix > 0.001 && solidFade > 0.001) {\n"
"      float extAcross = pow(max(1.0 - rn.y * rn.y, 0.0), mix(1.6, 2.2, regDarkContour));\n"
"      float extRegDir = mix(mix(0.30, 1.0, extAcross), extAcross, regDarkContour);\n"
"      float extW0 = mix(0.28, 0.36, extAcross);\n"
"      float extL  = mix(0.08, 0.14, extAcross);\n"
"      float regExtCov = mb_bevel_cov(outward, u.scale, extW0, extL);\n"
"      extUseCov = mix(ext_cov, regExtCov, regMix);\n"
"      contourDir = mix(contourDir, extRegDir, regMix);\n"
"    }\n"
"    float extTintSuppress = isTailBubble ? mix(1.0 - smoothstep(0.08, 0.16, colChroma), 1.0, prominentT) : 1.0;\n"
"    float extA = extUseCov * contourStr * contourDir * extTintSuppress * I.c2.w;\n"
"    float visA = materialAlpha * I.c2.w;\n"
"    if (g.misc.y > 0.5) ga = max(ga, max(result.r, max(result.g, result.b)));\n"
"    float outA = clamp(visA * ga + extA, 0.0, 1.0) * cover;\n"
"    if (g.misc.y > 1.5) {\n"
"      float covA = clamp(visA + extA, 0.0, 1.0) * cover;\n"
"      float eraseK = (1.0 - outA > 1e-4) ? clamp((covA - outA) / (1.0 - outA), 0.0, 1.0) : 0.0;\n"
"      return float4(0.0, 0.0, 0.0, eraseK);\n"
"    }\n"
"    return float4(result * (visA * cover), outA);\n"
"  }\n"
"  if (kind == 8) {\n"
"    // Foreground optical lens (View::content_lens): offscreen blurred child subtree refracted through spherical bevel & SDF-clipped\n"
"    float4 s_rr = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : float4(I.p.x);\n"
"    float d = sd_rr(p, I.rect, s_rr);\n"
"    float materialAlpha = clamp(0.5 - d * u.scale, 0.0, 1.0);\n"
"    if (materialAlpha < 0.005) discard_fragment();\n"
"    float halfMinor = max(min(I.rect.z, I.rect.w) * 0.5, 1.0);\n"
"    float inward = max(-d, 0.0);\n"
"    float rawBevel = max(I.c2.y, 0.0);\n"
"    float rawAmount = max(I.c2.z, 0.0);\n"
"    float lensScale = min(1.0, halfMinor / max(rawBevel, 0.001));\n"
"    float bevel = rawBevel * lensScale;\n"
"    float amount = rawAmount * lensScale;\n"
"    float2 disp = float2(0.0, 0.0);\n"
"    if (inward < bevel && bevel > 0.001 && amount > 0.001) {\n"
"      float e = 0.5;\n"
"      float2 grad = float2(\n"
"        sd_rr(p + float2(e, 0.0), I.rect, s_rr) - sd_rr(p - float2(e, 0.0), I.rect, s_rr),\n"
"        sd_rr(p + float2(0.0, e), I.rect, s_rr) - sd_rr(p - float2(0.0, e), I.rect, s_rr)\n"
"      ) / (2.0 * e);\n"
"      float gradLen = length(grad);\n"
"      float2 surfaceNormal = gradLen > 0.0001 ? grad / gradLen : float2(0.0, 0.0);\n"
"      float shortening = sqrt(clamp(gradLen, 0.0, 1.0));\n"
"      float bevelX = 1.0 - clamp(inward / bevel, 0.0, 1.0);\n"
"      float curve = (I.p.w <= 0.05) ? (bevelX * bevelX) : (1.0 - sqrt(max(1.0 - bevelX * bevelX, 0.0)));\n"
"      float mag = amount * curve * shortening;\n"
"      disp = surfaceNormal * (-mag);\n"
"    }\n"
"    float2 uv = (p + disp) * g.map.xy + g.map.zw;\n"
"    float4 fg = float4(0.0);\n"
"    if (uv.x >= g.uvc.x && uv.x <= g.uvc.z && uv.y >= g.uvc.y && uv.y <= g.uvc.w) {\n"
"      constexpr sampler sb(filter::linear, address::clamp_to_edge);\n"
"      fg = bd.sample(sb, uv);\n"
"    }\n"
"    return fg * (materialAlpha * col.a) * cover;\n"
"  }\n"
"  if (kind == 10) {\n"
"    // stroke type in p.z: segment (0), quadratic Bezier (1), circular arc (2)\n"
"    float2 lp = p - I.rect.xy;\n"
"    float d;\n"
"    if (I.p.z > 1.5) {\n"
"      float2 q0 = lp - I.rr.xy;\n"
"      float2 q = float2(abs(-q0.x * I.c2.y + q0.y * I.c2.x), q0.x * I.c2.x + q0.y * I.c2.y);\n"
"      float2 sc = I.c2.zw;\n"
"      float ra = I.rr.z;\n"
"      bool cap = (sc.x <= 0.0 && sc.y > 0.0) || (sc.y * q.x > sc.x * q.y);\n"
"      d = (cap ? length(q - sc * ra) : abs(length(q) - ra)) - I.p.x;\n"
"    } else if (I.p.z > 0.5) {\n"
"      float s = max(max(I.rect.z, I.rect.w), 1.0);\n"
"      float2 sz = I.rect.zw / s;\n"
"      d = mb_sd_quad_bezier(lp / s, I.c2.xy * sz, I.rr.xy * sz, I.c2.zw * sz) * s - I.p.x;\n"
"    } else {\n"
"      float2 a = I.c2.xy * I.rect.zw, c = I.c2.zw * I.rect.zw;\n"
"      float2 ab = c - a;\n"
"      float h = clamp(dot(lp - a, ab) / max(dot(ab, ab), 1e-8), 0.0, 1.0);\n"
"      d = length(lp - a - ab * h) - I.p.x;\n"
"    }\n"
"    return (float4(col.rgb, 1.0) * col.a * clamp(0.5 - d * u.scale, 0.0, 1.0)) * cover;\n"
"  }\n"
"  if (kind == 18) {\n"
"    float2 lp = p - I.rect.xy;\n"
"    float a = mb_quad_cover(lp, I.c2.xy * I.rect.zw, I.c2.zw * I.rect.zw, I.rr.xy * I.rect.zw, I.rr.zw * I.rect.zw, int(I.p.x + 0.5), u.scale);\n"
"    return (float4(col.rgb, 1.0) * (col.a * a)) * cover;\n"
"  }\n"
"  float2 hs = I.rect.zw * 0.5;\n"
"  float2 c = I.rect.xy + hs;\n"
"  // worked out as near the curve as its cover, its edge or its blur reaches\n"
"  float band = 1.0 + 2.0 / u.scale + (kind == 2 ? max(I.p.w, 0.5) : max(I.p.z, 0.0));\n"
"  // (its corner by p: rr, each its own)\n"
"  float2 qlocal = (kind == 4 || (u.blur_layer > 0.0 && (kind == 0 || kind == 2))) && I.rot.x == 0.0\n"
"      ? (in.pos.xy + in.origin_px - in.rect_px.xy) / u.scale - hs : p - c;\n"
"  float rad = mb_corner_of(qlocal, I.rr);\n"
"  float d = mb_sd_box(qlocal, hs, rad, band);\n"
"  bool tail_05 = (kind == 0 || kind == 5) && I.pad.w < -0.5 && I.pad.y == 0.0 && I.pad.z == 0.0;\n"
"  float4 s_rr0 = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : float4(I.p.x);\n"
"  if (tail_05) {\n"
"    d = sd_bubble_shape(p, I.rect, s_rr0, I.pad.w);\n"
"  } else if ((kind == 0 && I.pad.w >= 0.0) || kind == 5) {\n"
"    d = notch_cut(d, p, I.rect, I.pad);\n"
"  }\n"
"  // a native view's hole: covered as a box's own edge (its smooth or circular corners, d above), erased by that\n"
"  // cover (hopipe: destination-out), so its edge meets the view under it without steps, by as much of it as the\n"
"  // view is opaque\n"
"  if (kind == 9) { float a = clamp(0.5 - d * u.scale, 0.0, 1.0); if (a <= 0.0) discard_fragment(); return float4(0.0, 0.0, 0.0, a * I.color.a) * cover; }\n"
"  if (kind == 4) {\n"
"    constexpr sampler si(filter::linear, mip_filter::linear, address::clamp_to_edge);\n"
"    float2 uv = I.c2.xy + clamp(I.rot.x == 0.0 ? (in.pos.xy + in.origin_px - in.rect_px.xy) / in.rect_px.zw : (p - I.rect.xy) / I.rect.zw, 0.0, 1.0) * I.c2.zw;\n"
"    float2 dudx = (I.rot.x == 0.0 ? dfdx(in.pos.xy) / max(in.rect_px.zw, float2(1e-6)) : dfdx(p) / max(I.rect.zw, float2(1e-6))) * I.c2.zw;\n"
"    float2 dudy = (I.rot.x == 0.0 ? dfdy(in.pos.xy) / max(in.rect_px.zw, float2(1e-6)) : dfdy(p) / max(I.rect.zw, float2(1e-6))) * I.c2.zw;\n"
"    float4 pic = (one_kind == 4)\n"
"      ? mb_sample_pic(img, si, clamp(uv, 0.0, 1.0), dudx, dudy)\n"
"      : img.sample(si, clamp(uv, 0.0, 1.0), gradient2d(dudx, dudy));\n"
"    if (I.pad.z >= -0.5) pic = mb_convert_ext_tex(pic, I.pad.x, u.gamut_flags);\n"
"    float edge = clamp(0.5 - d * u.scale, 0.0, 1.0);\n"
"    if (I.pad.z > 0.5) {\n"
"      // Only picture edges inside the frame cut it; the frame's clip covers shared edges once.\n"
"      float2 size = I.rect.zw / I.c2.zw, lo = I.rect.xy - I.c2.xy * size, hi = lo + size;\n"
"      float2 a = lo - p, b = p - hi;\n"
"      if (I.rot.x == 0.0) {\n"
"        float2 lp = (in.pos.xy + in.origin_px - in.rect_px.xy) / u.scale;\n"
"        a = -I.c2.xy * size - lp; b = lp - (1.0 - I.c2.xy) * size;\n"
"      }\n"
"      if (I.c2.x >= 0.0) a.x = -1e9; if (I.c2.y >= 0.0) a.y = -1e9;\n"
"      if (I.c2.x + I.c2.z <= 1.0) b.x = -1e9; if (I.c2.y + I.c2.w <= 1.0) b.y = -1e9;\n"
"      float2 q = max(a, b);\n"
"      float pd = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
"      pic *= I.pad.w * clamp(0.5 - pd * u.scale, 0.0, 1.0);\n"
"      pic += float4(col.rgb * I.pad.y, I.pad.y) * (1.0 - pic.a);\n"
"      if (I.rot.w < 0.5 && max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) <= 0.0 &&\n"
"          max(max(I.rc.x, I.rc.y), max(I.rc.z, I.rc.w)) > 0.0 &&\n"
"          mb_pic_holds_clip(I.rect, I.rclip, in.rect_px, I.rot.x, u.scale)) edge = 1.0;\n"
"    } else if (I.pad.z < -0.5) {\n"
"      // Template alpha-mask tint (matches pixels::tinted / SwiftUI .renderingMode(.template)).\n"
"      pic = float4(col.rgb * pic.a, pic.a);\n"
"    } else if (I.p.z > 0.0) {\n"
"      // the edge it took in (view_host.pion picture_take_ring: p.z its width, col.rgb its colour, pad.y its alpha):\n"
"      // over it inside its box, both cut once by its one outer edge below, no a (1 - a) of it left at that edge\n"
"      float inner = clamp(0.5 - (d + I.p.z) * u.scale, 0.0, 1.0);\n"
"      float4 bc = float4(col.rgb, 1.0) * I.pad.y;\n"
"      pic = mix(bc + pic * (1.0 - bc.a), pic, inner);\n"
"    } else {\n"
"      pic.rgb *= col.rgb;\n"
"    }\n"
"    if (I.p.w > 0.0) pic.rgb = mix(pic.rgb, float3(dot(pic.rgb, mb_luma_weights(u.gamut_flags))), I.p.w);\n"
"    return (pic * (col.a * edge)) * cover;\n"
"  }\n"
"  if (kind == 17) {\n"
"    constexpr sampler si(filter::linear, mip_filter::linear, address::clamp_to_edge);\n"
"    float2 lp = in.pq;\n"
"    float2 sz = max(I.p.zw, float2(1e-6));\n"
"    float2 lhs = sz * 0.5;\n"
"    float2 lq = lp - lhs;\n"
"    float4 r4 = max(max(abs(I.fadex.x), abs(I.fadex.y)), max(abs(I.fadex.z), abs(I.fadex.w))) > 0.0 ? I.fadex : float4(I.p.x);\n"
"    float kband = I.pad.z > 0.0 ? I.pad.z : 1e9;\n"
"    float ld = mb_sd_box(lq, lhs, mb_corner_of(lq, r4), kband);\n"
"    float fw = max(length(float2(dfdx(ld), dfdy(ld))), 1e-4);\n"
"    float edge = clamp(0.5 - ld / fw, 0.0, 1.0);\n"
"    float2 uv_raw = I.c2.xy + (lp / sz) * I.c2.zw;\n"
"    float2 uv = I.c2.xy + clamp(lp / sz, 0.0, 1.0) * I.c2.zw;\n"
"    float2 dudx = dfdx(uv_raw);\n"
"    float2 dudy = dfdy(uv_raw);\n"
"    float4 pic = img.sample(si, clamp(uv, 0.0, 1.0), gradient2d(dudx, dudy));\n"
"    pic = mb_convert_ext_tex(pic, I.pad.x, u.gamut_flags);\n"
"    pic.rgb *= col.rgb;\n"
"    return (pic * (col.a * edge)) * cover;\n"
"  }\n"
"  if (kind == 2) {\n"
"    bool p3_dither = (int(u.gamut_flags + 0.5) & 1) != 0;\n"
"    // inside its box alone (c2.x below 0, CSS's inset box-shadow): what lies outside the hole its edge makes (moved\n"
"    // by c2.yz, pulled in by c2.w, its corners less c2.w) inside the box, blurred by p.w (0: a sharp edge, the\n"
"    // box's cover less the hole's, so an edge the hole shares with the box leaves nothing)\n"
"    if (I.c2.x < -0.5) {\n"
"      float2 q = qlocal - I.c2.yz;\n"
"      float2 hh = max(hs - float2(I.c2.w), float2(0.0));\n"
"      float r0 = mb_corner_of(q, I.rr); float hr_abs = max(abs(r0) - I.c2.w, 0.0); float hr = r0 < 0.0 ? -hr_abs : hr_abs;\n"
"      float inb = clamp(0.5 - d * u.scale, 0.0, 1.0);\n"
"      float sa = I.p.w > 0.0 ? inb * (1.0 - mb_shadow(q, hh, hr, I.p.w))\n"
"                             : max(inb - clamp(0.5 - mb_sd_box(q, hh, hr, band) * u.scale, 0.0, 1.0), 0.0);\n"
"      float eff_a = col.a * sa;\n"
"      if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = clamp(eff_a + mb_dither(p * u.scale) / 255.0, 0.0, 1.0);\n"
"      return (float4(col.rgb, 1.0) * eff_a) * cover;\n"
"    }\n"
"    if (I.pad.x <= -2.5) {\n"
"      float d_sh = sd_bubble_shape(p, I.rect, s_rr0, I.pad.x);\n"
"      float sig = max(I.p.w, 0.25);\n"
"      float a = 0.5 * (1.0 - mb_erf(d_sh / (sig * 1.41421356)));\n"
"      if (I.c2.x > 0.5) {\n"
"        float db = sd_bubble_shape(p + float2(0.0, I.c2.y), I.rect, s_rr0, I.pad.x);\n"
"        a *= clamp(0.5 + db * u.scale, 0.0, 1.0);\n"
"      }\n"
"      float eff_a = col.a * a;\n"
"      if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = clamp(eff_a + mb_dither(p * u.scale) / 255.0, 0.0, 1.0);\n"
"      return (float4(col.rgb, 1.0) * eff_a) * cover;\n"
"    }\n"
"    // as Core Animation's: the shape blurred, sigma its radius (corner.sl mb_shadow)\n"
"    float a = mb_shadow(qlocal, hs, rad, max(I.p.w, 0.25));\n"
"    // glass's: only outside its box (c2.y above it)\n"
"    if (I.c2.x > 0.5) {\n"
"      float2 q = qlocal + float2(0.0, I.c2.y);\n"
"      float db = mb_sd_box(q, hs, mb_corner_of(q, I.rr), band);\n"
"      a *= clamp(0.5 + db * u.scale, 0.0, 1.0);\n"
"    }\n"
"    float eff_a = col.a * a;\n"
"    if (p3_dither && eff_a > 0.0 && eff_a < 1.0) eff_a = clamp(eff_a + mb_dither(p * u.scale) / 255.0, 0.0, 1.0);\n"
"    return (float4(col.rgb, 1.0) * eff_a) * cover;\n"
"  }\n"
"  float a = clamp(0.5 - d * u.scale, 0.0, 1.0);\n"
"  if (kind == 16) {\n"
"    // a linear gradient (CSS's): col at its start, c2 at its end, along pad.yz through its middle, as long as its\n"
"    // corners need; mixed premultiplied, dithered as it is written to 8 bits (corner.sl mb_dither)\n"
"    float2 gd = I.pad.yz / max(length(I.pad.yz), 1e-6);\n"
"    float gt = clamp(dot(p - c, gd) / max(abs(I.rect.z * gd.x) + abs(I.rect.w * gd.y), 1e-6) + 0.5, 0.0, 1.0);\n"
"    float4 gf = mix(float4(col.rgb, 1.0) * col.a, float4(I.c2.rgb, 1.0) * I.c2.a, gt);\n"
"    gf.rgb = clamp(gf.rgb + float3(mb_dither(p * u.scale) * gf.a / 255.0), float3(0.0), float3(gf.a));\n"
"    return (gf * a) * cover;\n"
"  }\n"
"  if (kind == 5) {\n"
"    // frosted: the blurred copy, saturated, the tint over it; the rim (a hairline inside the edge, the top left lit,\n"
"    // the foot and right less), 0.5 wide. Through (misc.y): as much of it as was a native view's hole left out (its\n"
"    // alpha), for the view's own frost under the canvas to show there\n"
"    float4 b4 = backdrop4(bd, g, p);\n"
"    // UIScrollEdgeEffect.soft's veil and saturation follow its mask, Core Animation's easeInEaseOut\n"
"    // (cubic-bezier(0.42, 0, 0.58, 1)) closed form within 1/255: 0.52 smoothstep + 0.48 smootherstep, to the 0.92\n"
"    float f_clamped = clamp(fade_r, 0.0, 1.0);\n"
"    float soft_w;\n"
"    if (prog_glass && I.pad.z < -1.5) {\n"
"      float2 p1 = mb_unpack_pair(I.pad.y);\n"
"      float2 p2 = mb_unpack_pair(I.pad.w);\n"
"      soft_w = mb_prog_bezier(f_clamped, float4(p1, p2));\n"
"    } else {\n"
"      float s3 = f_clamped * f_clamped * (3.0 - 2.0 * f_clamped);\n"
"      float s5 = f_clamped * f_clamped * f_clamped * (f_clamped * (f_clamped * 6.0 - 15.0) + 10.0);\n"
"      float m_soft = 0.52 * s3 + 0.48 * s5;\n"
"      soft_w = pow(max(m_soft, 0.0), 0.92);\n"
"    }\n"
"    float ps = prog_glass ? soft_w : 1.0;\n"
"    float sat = prog_glass ? mix(1.0, I.p.z, ps) : I.p.z;\n"
"    float3 g3 = max(mix(float3(luma(b4.rgb)), b4.rgb, sat), 0.0);\n"
"    float ta = prog_glass ? (col.a * soft_w) : col.a;\n"
"    float ga = g.misc.y > 0.5 ? b4.a : 1.0;\n"
"    if (prog_glass && g.misc.y > 0.5) {\n"
"      ga = min(max(ga, max(g3.r, max(g3.g, g3.b))), 1.0);\n"
"    }\n"
"    g3 = g3 * (1.0 - ta) + col.rgb * ta;\n"
"    ga = ga * (1.0 - ta) + ta;\n"
"    if (I.c2.x + I.c2.y + I.c2.z > 0.0) {\n"
"      float edge = clamp(0.5 + (d + 0.5) * u.scale, 0.0, 1.0);\n"
"      float lit = clamp(0.5 + (tail_05 ? sd_bubble_shape(p - 0.5, I.rect, s_rr0, I.pad.w) : notch_cut(sd_rr(p - 0.5, I.rect, I.rr), p - 0.5, I.rect, I.pad)) * u.scale, 0.0, 1.0);\n"
"      float back = clamp(0.5 + (tail_05 ? sd_bubble_shape(p + 0.5, I.rect, s_rr0, I.pad.w) : notch_cut(sd_rr(p + 0.5, I.rect, I.rr), p + 0.5, I.rect, I.pad)) * u.scale, 0.0, 1.0);\n"
"      float4 w4 = mix(float4(g3, ga), float4(1.0), I.c2.x * edge);\n"
"      w4 = mix(w4, float4(1.0), I.c2.y * lit);\n"
"      w4 = mix(w4, float4(1.0), I.c2.z * back);\n"
"      g3 = w4.rgb; ga = w4.a;\n"
"    }\n"
"    // dithered as it is written to 8 bits, so its slopes do not band (corner.sl mb_dither)\n"
"    if (prog_glass && g.misc.y > 0.5) {\n"
"      float dn = mb_dither(p * u.scale) * ps / 255.0;\n"
"      if (ga > 0.0 && ga < 1.0) ga = clamp(ga + dn, 0.0, 1.0);\n"
"      g3 = clamp(g3 + dn, float3(0.0), float3(ga));\n"
"    } else {\n"
"      g3 += mb_dither(p * u.scale) * ps / 255.0;\n"
"    }\n"
"    float edge_a = prog_glass ? smoothstep(0.0, 0.04, fade_r) : 1.0;\n"
"    if (prog_glass && g.misc.y > 1.5) {\n"
"      float visA = a * I.c2.w * edge_a;\n"
"      float outA = clamp(visA * ga, 0.0, 1.0) * cover;\n"
"      float covA = clamp(visA, 0.0, 1.0) * cover;\n"
"      float eraseK = (1.0 - outA > 1e-4) ? clamp((covA - outA) / (1.0 - outA), 0.0, 1.0) : 0.0;\n"
"      return float4(0.0, 0.0, 0.0, eraseK);\n"
"    }\n"
"    return (float4(g3, ga) * (a * I.c2.w * edge_a)) * cover;\n"
"  }\n"
"  float4 fill = float4(col.rgb, 1.0) * col.a;\n"
"  float bw = I.p.z;\n"
"  if (bw > 0.0) {\n"
"    float inner = clamp(0.5 - (d + bw) * u.scale, 0.0, 1.0);\n"
"    if (I.c2.a < 0.0) {\n"
"      float ra = min(-I.c2.a, 1.0);\n"
"      float denom = 1.0 - a * (1.0 - inner) * cover * ra;\n"
"      return (col.a > 0.0 && denom > 1e-4) ? fill * clamp((a * inner * cover) / denom, 0.0, 1.0) : float4(0.0);\n"
"    }\n"
"    float4 bc = float4(I.c2.rgb, 1.0) * I.c2.a;\n"
"    fill = mix(bc, fill, inner);\n"
"  }\n"
"  return (fill * a) * cover;\n"
"}\n"
"// the flat pipeline: a ground's colour where it is covered whole, cut by straight clips alone (bands.h mb_pieces): what\n"
"// fmain writes there, nothing worked out\n"
"fragment float4 fflat(VOut in [[stage_in]], const device Inst* inst [[buffer(0)]]) {\n"
"  float4 col = inst[in.iid].color;\n"
"  return float4(col.rgb, 1.0) * col.a;\n"
"}\n"
"// The light pipeline for a list's rects and words (rpipe_ui, is_fast_ui_inst says which): a rect (kind 0: any corners,\n"
"// any border) or a glyph of the words' atlas (kind 1), not turned, faded, cut by a rounded clip's corner or tinted by\n"
"// what is under it, each as fmain draws it, so runs of the two taking turns are one draw on one pipeline\n"
"struct FastUIOut { float4 pos [[position]]; float4 rect_px [[flat]]; float2 origin_px [[flat]]; uint iid [[flat]]; uint kind [[flat]]; };\n"
"vertex FastUIOut vfast_ui(uint vid [[vertex_id]], uint iid [[instance_id]],\n"
"    const device Inst* inst [[buffer(0)]], constant U& u [[buffer(1)]]) {\n"
"  Inst I = inst[iid];\n"
"  uint kind = (int(I.p.y + 0.5) == 1) ? 1u : 0u;\n"
"  float grow = (kind == 0u) ? 1.0 : 0.0;\n"
"  FastUIOut o;\n"
"  o.iid = iid;\n"
"  o.rect_px = float4(mb_qpx(I.rect.x, u.scale), mb_qpx(I.rect.y, u.scale), I.rect.zw * u.scale);\n"
"  o.origin_px = u.blur_layer > 0.0 ? round(u.origin * u.scale) : u.origin * u.scale;\n"
"  o.kind = kind;\n"
"  float2 p0 = I.rect.xy - grow;\n"
"  float2 p1 = I.rect.xy + I.rect.zw + grow;\n"
"  float2 qlo = min(p0, p1);\n"
"  float2 qhi = max(p0, p1);\n"
"  // (in pixels at least 1.5, past the 1/128 px mb_qpx moves a clip's edge at any scale; 1 / scale + 0.5 points at 1x and up)\n"
"  float ep = max(1.5, 0.5 * u.scale + 1.0) / max(u.scale, 1.0e-6);\n"
"  if (I.clip.z < I.clip.x || I.clip.w < I.clip.y ||\n"
"      qhi.x < I.clip.x - ep || qlo.x > I.clip.z + ep ||\n"
"      qhi.y < I.clip.y - ep || qlo.y > I.clip.w + ep) {\n"
"    o.pos = float4(2.0, 2.0, 2.0, 1.0);\n"
"    return o;\n"
"  }\n"
"  float2 corner = float2((vid == 1 || vid == 4 || vid == 5) ? 1.0 : 0.0,\n"
"                         (vid == 2 || vid == 3 || vid == 5) ? 1.0 : 0.0);\n"
"  // (where vmain puts it, to the bit: the same pixels covered)\n"
"  float2 rel = I.rect.xy - grow + corner * (I.rect.zw + 2.0 * grow) - u.origin;\n"
"  float2 ndc = float2(rel.x / u.vp.x * 2.0 - 1.0, 1.0 - rel.y / u.vp.y * 2.0);\n"
"  o.pos = float4(ndc, 0.0, 1.0);\n"
"  return o;\n"
"}\n"
"fragment float4 ffast_ui(FastUIOut in [[stage_in]], const device Inst* inst [[buffer(0)]],\n"
"    constant U& u [[buffer(1)]], texture2d_array<float> atlas [[texture(0)]]) {\n"
"  Inst I = inst[in.iid];\n"
"  float2 layer_px = u.blur_layer > 0.0 ? in.origin_px : float2(0.0);\n"
"  float2 p = (in.pos.xy + layer_px) / u.scale + (u.blur_layer > 0.0 ? float2(0.0) : u.origin);\n"
"  float2 fpx = in.pos.xy + in.origin_px;\n"
"  float4 cq = mb_qpx4(I.clip, u.scale);\n"
"  if (fpx.x < cq.x || fpx.y < cq.y || fpx.x > cq.z || fpx.y > cq.w) discard_fragment();\n"
"  float4 col = I.color;\n"
"  if (in.kind != 0u) {\n"
"    constexpr sampler s(filter::linear);\n"
"    float2 at = I.c2.xy;\n"
"    float side = float(atlas.get_height());\n"
"    float layer = max(floor(at.y / side), 0.0);\n"
"    at.y -= layer * side;\n"
"    float2 off = abs(I.rect.zw * u.scale - I.c2.zw);\n"
"    float2 r0 = I.rect.xy * u.scale, r0i = floor(r0 + 0.5);\n"
"    bool exact = max(off.x, off.y) <= 0.05 && max(abs(r0.x - r0i.x), abs(r0.y - r0i.y)) <= 0.05;\n"
"    float2 tex = exact ? floor((u.blur_layer > 0.0 ? in.pos.xy + in.origin_px : p * u.scale) - r0i) + 0.5 : u.blur_layer > 0.0 ? (in.pos.xy + in.origin_px - in.rect_px.xy) / in.rect_px.zw * I.c2.zw : (p - I.rect.xy) / I.rect.zw * I.c2.zw;\n"
"    float2 uv = clamp(at + tex, at + 0.5, at + I.c2.zw - 0.5);\n"
"    float ta = mb_text_cov(atlas.sample(s, uv / side, uint(layer)).r, col.rgb, u.text_gamma, u.gamut_flags);\n"
"    return float4(col.rgb, 1.0) * (ta * col.a);\n"
"  }\n"
"  float2 hs = I.rect.zw * 0.5;\n"
"  float2 c = u.blur_layer > 0.0 ? (in.pos.xy + in.origin_px - in.rect_px.xy) / u.scale - hs : p - (I.rect.xy + hs);\n"
"  float rad = mb_corner_of(c, I.rr);\n"
"  float d;\n"
"  if (rad == 0.0) {\n"
"    float2 q = abs(c) - hs;\n"
"    d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
"  } else {\n"
"    float band = 1.0 + 2.0 / u.scale + max(I.p.z, 0.0);\n"
"    d = mb_sd_box(c, hs, rad, band);\n"
"  }\n"
"  float a = clamp(0.5 - d * u.scale, 0.0, 1.0);\n"
"  float4 fill = float4(col.rgb, 1.0) * col.a;\n"
"  float bw = I.p.z;\n"
"  if (bw > 0.0) {\n"
"    float inner = clamp(0.5 - (d + bw) * u.scale, 0.0, 1.0);\n"
"    float4 bc = float4(I.c2.rgb, 1.0) * I.c2.a;\n"
"    fill = mix(bc, fill, inner);\n"
"  }\n"
"  return fill * a;\n"
"}\n"
"// fast path for simple axis-aligned, sharp-cornered, borderless rectangles (same AA as fmain)\n"
"fragment float4 frect(VOut in [[stage_in]], const device Inst* inst [[buffer(0)]], constant U& u [[buffer(1)]]) {\n"
"  Inst I = inst[in.iid];\n"
"  float2 p = precise::divide(in.pos.xy, u.scale);\n"
"  float4 cq = mb_qpx4(I.clip, u.scale);\n"
"  if (in.pos.x < cq.x || in.pos.y < cq.y || in.pos.x > cq.z || in.pos.y > cq.w) discard_fragment();\n"
"  float2 hs = I.rect.zw * 0.5;\n"
"  float2 q = abs(u.blur_layer > 0.0 ? (in.pos.xy - in.rect_px.xy) / u.scale - hs : p - (I.rect.xy + hs)) - hs;\n"
"  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
"  return (float4(I.color.rgb, 1.0) * I.color.a) * clamp(0.5 - d * u.scale, 0.0, 1.0);\n"
"}\n"
"// The backdrop's passes: a.xy the source's texel, a.z 1 halving (dual Kawase's down), 2 a Gaussian along b.zw of\n"
"// deviation a.w (texels); b.xy the last texel's centre of what the source holds\n"
"struct PU { float4 a; float4 b; float4 map, box, rr, clip, rc, rs, outer, orc, ors; };\n"
"vertex float4 vpost(uint vid [[vertex_id]]) {\n"
"  float2 c = float2(vid == 1 ? 3.0 : -1.0, vid == 2 ? 3.0 : -1.0);\n"
"  return float4(c, 0.0, 1.0);\n"
"}\n"
"fragment float4 fcopy(float4 pos [[position]], texture2d<float, access::read> src [[texture(0)]]) {\n"
"  return src.read(uint2(pos.xy));\n"
"}\n"
"fragment float4 fcopy_sub(float4 pos [[position]], texture2d<float, access::read> src [[texture(0)]],\n"
"    constant int2& off [[buffer(0)]]) {\n"
"  return src.read(uint2(int2(pos.xy) + off));\n"
"}\n"
"// A progressive blur's look at deviation target_px (whole-size pixels) from its levels: src whole size, lv1..lv3\n"
"// each Gaussian to sp^(j/k); under lv1's an exact 3x3 / 7x7 Gaussian of src going over to lv1, above it between\n"
"// the levels by the log of the deviation, at sp or more the top level itself\n"
"float4 mb_prog_pyr(texture2d<float> src, texture2d<float> lv1, texture2d<float> lv2, texture2d<float> lv3, sampler s,\n"
"    float2 pos, float4 m0, float4 m1, float4 m2, float4 m3, float sp, float kf, float target_px) {\n"
"  int ki = int(kf + 0.5);\n"
"  if (target_px >= sp) {\n"
"    if (ki <= 1) return lv1.sample(s, clamp(pos * m1.xy, m1.xy * 1.0, m1.zw));\n"
"    if (ki == 2) return lv2.sample(s, clamp(pos * m2.xy, m2.xy * 2.0, m2.zw));\n"
"    return lv3.sample(s, clamp(pos * m3.xy, m3.xy * 4.0, m3.zw));\n"
"  }\n"
"  float sig1 = pow(sp, 1.0 / kf);\n"
"  if (target_px <= sig1 || kf <= 1.05) {\n"
"    float2 uv0_min = m0.xy * 0.5, uv0_max = m0.zw;\n"
"    float2 c_uv = pos * m0.xy;\n"
"    float4 g_small;\n"
"    if (target_px <= 0.01) {\n"
"      g_small = src.sample(s, clamp(c_uv, uv0_min, uv0_max));\n"
"    } else if (target_px <= 0.55) {\n"
"      // Exact separable 3x3 Gaussian via 2x2 bilinear taps (center weight 0.5 split across +-o1)\n"
"      float inv2 = -0.5 / (target_px * target_px);\n"
"      float w1 = exp(inv2);\n"
"      float o1 = w1 / (0.5 + w1);\n"
"      float2 ox = float2(o1, 0.0) * m0.xy;\n"
"      float2 oy = float2(0.0, o1) * m0.xy;\n"
"      g_small = (src.sample(s, clamp(c_uv - ox - oy, uv0_min, uv0_max)) +\n"
"                 src.sample(s, clamp(c_uv + ox - oy, uv0_min, uv0_max)) +\n"
"                 src.sample(s, clamp(c_uv - ox + oy, uv0_min, uv0_max)) +\n"
"                 src.sample(s, clamp(c_uv + ox + oy, uv0_min, uv0_max))) * 0.25;\n"
"    } else {\n"
"      // Exact separable 7x7 Gaussian via 4x4 bilinear taps (zero gaps, zero comb ghosting)\n"
"      float inv2 = -0.5 / (target_px * target_px);\n"
"      float w1 = exp(inv2);\n"
"      float w2 = exp(4.0 * inv2);\n"
"      float w3 = exp(9.0 * inv2);\n"
"      float W1 = 0.5 + w1;\n"
"      float W2 = w2 + w3;\n"
"      float o1 = w1 / W1;\n"
"      float o2 = (2.0 * w2 + 3.0 * w3) / max(W2, 1e-6);\n"
"      float inv_sum = 0.5 / (W1 + W2);\n"
"      float p1 = W1 * inv_sum;\n"
"      float p2 = W2 * inv_sum;\n"
"      float ox[4] = {-o2, -o1, o1, o2};\n"
"      float pw[4] = {p2, p1, p1, p2};\n"
"      g_small = float4(0.0);\n"
"      for (int iy = 0; iy < 4; iy++) {\n"
"        float4 row = float4(0.0);\n"
"        float uy = clamp(c_uv.y + ox[iy] * m0.y, uv0_min.y, uv0_max.y);\n"
"        for (int ix = 0; ix < 4; ix++) {\n"
"          float ux = clamp(c_uv.x + ox[ix] * m0.x, uv0_min.x, uv0_max.x);\n"
"          row += src.sample(s, float2(ux, uy)) * pw[ix];\n"
"        }\n"
"        g_small += row * pw[iy];\n"
"      }\n"
"    }\n"
"    float blend_lo = min(1.1, sig1 * 0.45);\n"
"    float bt = clamp((target_px - blend_lo) / max(sig1 - blend_lo, 1e-4), 0.0, 1.0);\n"
"    float blend1 = bt > 0.0 ? pow(bt, 1.8) : 0.0;\n"
"    if (blend1 > 0.0) {\n"
"      float4 c_lv1 = lv1.sample(s, clamp(pos * m1.xy, m1.xy * 1.0, m1.zw));\n"
"      return mix(g_small, c_lv1, blend1);\n"
"    }\n"
"    return g_small;\n"
"  }\n"
"  // three levels (k 3): lv2 at the soft core, 3.25 of 32 (mb_prog_level_px), between lv1 and lv3 by the log of the\n"
"  // deviation, so a core of lv2 is a level itself, never lv1 mixed in\n"
"  if (kf > 2.5) {\n"
"    float sig2 = min(pow(sp, 2.0 / 3.0), max(sig1 * 1.35, sp * 0.1015625));\n"
"    if (target_px <= sig2) {\n"
"      return mix(lv1.sample(s, clamp(pos * m1.xy, m1.xy * 1.0, m1.zw)), lv2.sample(s, clamp(pos * m2.xy, m2.xy * 2.0, m2.zw)), clamp(log(target_px / sig1) / max(log(sig2 / sig1), 1e-4), 0.0, 1.0));\n"
"    }\n"
"    return mix(lv2.sample(s, clamp(pos * m2.xy, m2.xy * 2.0, m2.zw)), lv3.sample(s, clamp(pos * m3.xy, m3.xy * 4.0, m3.zw)), clamp(log(target_px / sig2) / max(log(sp / sig2), 1e-4), 0.0, 1.0));\n"
"  }\n"
"  float lv_u = clamp(1.0 + (kf - 1.0) * log(target_px / sig1) / max(log(sp / sig1), 1e-4), 1.0, kf);\n"
"  int idx = min(int(floor(lv_u)), ki - 1);\n"
"  if (idx < 0) idx = 0;\n"
"  float f = lv_u - float(idx);\n"
"  float4 c0, c1;\n"
"  if (idx == 0) {\n"
"    c0 = src.sample(s, clamp(pos * m0.xy, m0.xy * 0.5, m0.zw));\n"
"    c1 = lv1.sample(s, clamp(pos * m1.xy, m1.xy * 1.0, m1.zw));\n"
"  } else if (idx == 1) {\n"
"    c0 = lv1.sample(s, clamp(pos * m1.xy, m1.xy * 1.0, m1.zw));\n"
"    c1 = lv2.sample(s, clamp(pos * m2.xy, m2.xy * 2.0, m2.zw));\n"
"  } else {\n"
"    c0 = lv2.sample(s, clamp(pos * m2.xy, m2.xy * 2.0, m2.zw));\n"
"    c1 = lv3.sample(s, clamp(pos * m3.xy, m3.xy * 4.0, m3.zw));\n"
"  }\n"
"  return mix(c0, c1, f);\n"
"}\n"
"fragment float4 fpost(float4 pos [[position]], texture2d<float> src [[texture(0)]],\n"
"    texture2d<float> lv1 [[texture(1)]], texture2d<float> lv2 [[texture(2)]], texture2d<float> lv3 [[texture(3)]],\n"
"    constant PU& u [[buffer(0)]]) {\n"
"  constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
"  float2 ts = u.a.xy;\n"
"  float2 lo = ts * 0.5, hi = u.b.xy;\n"
"  if (u.a.z > 5.5) {\n"
"    float2 uv = pos.xy * ts;\n"
"    float2 dir = u.b.zw * ts;\n"
"    float sg = u.a.w;\n"
"    float k = -0.5 / (sg * sg);\n"
"    float4 c0 = src.sample(s, clamp(uv, lo, hi));\n"
"    float4 oS = c0;\n"
"    float3 oL = pow(max(c0.rgb, float3(0.0)), float3(2.2));\n"
"    float wsum = 1.0;\n"
"    int n = int(ceil(sg * 3.0));\n"
"    for (int i = 1; i <= 64; i += 2) {\n"
"      if (i > n) break;\n"
"      float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
"      float w = w1 + w2;\n"
"      float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
"      float4 cp = src.sample(s, clamp(uv + dir * off, lo, hi));\n"
"      float4 cm = src.sample(s, clamp(uv - dir * off, lo, hi));\n"
"      oS += (cp + cm) * w;\n"
"      oL += (pow(max(cp.rgb, float3(0.0)), float3(2.2)) + pow(max(cm.rgb, float3(0.0)), float3(2.2))) * w;\n"
"      wsum += 2.0 * w;\n"
"    }\n"
"    float4 outS = oS / wsum;\n"
"    // Separable H+V bright-gated linear-light wide blur: exact for axis-aligned features, mildly directional on diagonals.\n"
"    float3 outL = pow(max(oL / wsum, float3(0.0)), float3(1.0 / 2.2));\n"
"    float bw = smoothstep(0.55, 0.82, 0.2126 * outS.r + 0.7152 * outS.g + 0.0722 * outS.b);\n"
"    return float4(mix(outS.rgb, outL, bw), outS.a);\n"
"  }\n"
"  if (u.a.z > 4.5) {\n"
"    float4 cSharp;\n"
"    float sg = u.a.w;\n"
"    if (sg > 0.3) {\n"
"      float2 uv = pos.xy * ts;\n"
"      float2 dir = u.b.zw * ts;\n"
"      float k = -0.5 / (sg * sg);\n"
"      float4 o = src.sample(s, clamp(uv, lo, hi));\n"
"      float wsum = 1.0;\n"
"      int n = int(ceil(sg * 3.0));\n"
"      for (int i = 1; i <= 64; i += 2) {\n"
"        if (i > n) break;\n"
"        float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
"        float w = w1 + w2;\n"
"        float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
"        o += (src.sample(s, clamp(uv + dir * off, lo, hi)) + src.sample(s, clamp(uv - dir * off, lo, hi))) * w;\n"
"        wsum += 2.0 * w;\n"
"      }\n"
"      cSharp = o / wsum;\n"
"    } else if (u.rc.w > 0.001) {\n"
"      float2 uv = pos.xy * ts;\n"
"      float2 ox = float2(u.rc.w, 0.0) * ts;\n"
"      float2 oy = float2(0.0, u.rc.w) * ts;\n"
"      cSharp = (src.sample(s, clamp(uv - ox - oy, lo, hi)) +\n"
"                src.sample(s, clamp(uv + ox - oy, lo, hi)) +\n"
"                src.sample(s, clamp(uv - ox + oy, lo, hi)) +\n"
"                src.sample(s, clamp(uv + ox + oy, lo, hi))) * 0.25;\n"
"    } else {\n"
"      cSharp = src.sample(s, clamp(pos.xy * ts, lo, hi));\n"
"    }\n"
"    float4 cWide = lv3.sample(s, clamp(pos.xy * u.rs.xy, u.rs.zw * 0.5, u.rc.xy));\n"
"    return mix(cWide, cSharp, u.rc.z);\n"
"  }\n"
"  if (u.a.z > 3.5) {\n"
"    float2 p = u.map.xy + pos.xy * u.map.zw;\n"
"    float ramp = 1.0;\n"
"    if (u.box.y != 0.0) ramp *= clamp((p.y - u.box.x) / abs(u.box.y), 0.0, 1.0);\n"
"    if (u.box.w != 0.0) ramp *= clamp((u.box.z - p.y) / abs(u.box.w), 0.0, 1.0);\n"
"    if (u.rr.y != 0.0) ramp *= clamp((p.x - u.rr.x) / abs(u.rr.y), 0.0, 1.0);\n"
"    if (u.rr.w != 0.0) ramp *= clamp((u.rr.z - p.x) / abs(u.rr.w), 0.0, 1.0);\n"
"    float sp = max(u.clip.x, 1.0);\n"
"    float kf = u.clip.y;\n"
"    float4 m0 = u.rc, m1 = u.rs, m2 = u.outer, m3 = u.orc;\n"
"    if (kf < 0.5) return src.sample(s, clamp(pos.xy * m0.xy, m0.xy * 0.5, m0.zw));\n"
"    float r = clamp(ramp, 0.0, 1.0);\n"
"    if (r <= 0.0) return src.sample(s, clamp(pos.xy * m0.xy, m0.xy * 0.5, m0.zw));\n"
"    // UIScrollEdgeEffect.soft: the mask m, easeInEaseOut (0.52 smoothstep + 0.48 smootherstep, within 1/255), drives\n"
"    // two Gaussians from the same levels, a core of 3.25/32 of the deviation (lv2 whole) under the whole deviation (lv3;\n"
"    // with fewer levels sp sqrt(m)), the halo 0.60 m of it; whole (r 1) the core still shows: no seam where the ramp tops out\n"
"    float m;\n"
"    if (u.clip.z > 0.5) {\n"
"      m = mb_prog_bezier(r, u.ors);\n"
"    } else {\n"
"      float s3 = r * r * (3.0 - 2.0 * r);\n"
"      float s5 = r * r * r * (r * (r * 6.0 - 15.0) + 10.0);\n"
"      m = 0.52 * s3 + 0.48 * s5;\n"
"    }\n"
"    float core_px = sp * 0.1015625 * m;\n"
"    float w_halo = 0.60 * m;\n"
"    float2 fp = pos.xy;\n"
"    float4 c_core = mb_prog_pyr(src, lv1, lv2, lv3, s, fp, m0, m1, m2, m3, sp, kf, core_px);\n"
"    float4 c_halo = kf > 2.5 ? lv3.sample(s, clamp(fp * m3.xy, m3.xy * 4.0, m3.zw)) : mb_prog_pyr(src, lv1, lv2, lv3, s, fp, m0, m1, m2, m3, sp, kf, sp * sqrt(m));\n"
"    return mix(c_core, c_halo, w_halo);\n"
"  }\n"
"  if (u.a.z > 2.5) {\n"
"    float2 p = u.map.xy + pos.xy * u.map.zw;\n"
"    p = mb_contained_point(p, u.box, u.rr, u.clip, u.rc, u.rs, u.outer, u.orc, u.ors, u.map.z);\n"
"    return src.sample(s, clamp((p - u.map.xy) / u.map.zw * ts, lo, hi));\n"
"  }\n"
"  if (u.a.z < 1.5) {\n"
"    float2 uv = pos.xy * 2.0 * ts;\n"
"    float4 o = src.sample(s, clamp(uv, lo, hi)) * 4.0;\n"
"    o += src.sample(s, clamp(uv - ts, lo, hi));\n"
"    o += src.sample(s, clamp(uv + ts, lo, hi));\n"
"    o += src.sample(s, clamp(uv + float2(ts.x, -ts.y), lo, hi));\n"
"    o += src.sample(s, clamp(uv + float2(-ts.x, ts.y), lo, hi));\n"
"    return o / 8.0;\n"
"  }\n"
"  float2 uv = pos.xy * ts;\n"
"  float2 dir = u.b.zw * ts;\n"
"  float sg = u.a.w;\n"
"  float k = -0.5 / (sg * sg);\n"
"  float4 o = src.sample(s, clamp(uv, lo, hi));\n"
"  float wsum = 1.0;\n"
"  int n = int(ceil(sg * 3.0));\n"
"  for (int i = 1; i <= 64; i += 2) {\n"
"    if (i > n) break;\n"
"    float w1 = exp(float(i * i) * k), w2 = exp(float((i + 1) * (i + 1)) * k);\n"
"    float w = w1 + w2;\n"
"    float off = (float(i) * w1 + float(i + 1) * w2) / w;\n"
"    o += (src.sample(s, clamp(uv + dir * off, lo, hi)) + src.sample(s, clamp(uv - dir * off, lo, hi))) * w;\n"
"    wsum += 2.0 * w;\n"
"  }\n"
"  return o / wsum;\n"
"}\n"
"struct AdU { float4 map; float4 uvc; float4 box; float4 param; };\n"
"fragment float4 fad_peak(float4 pos [[position]], texture2d<float> bd [[texture(0)]],\n"
"    constant AdU& u [[buffer(0)]]) {\n"
"  constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
"  int lx = int(pos.x);\n"
"  float2 c = u.box.xy, h = u.box.zw;\n"
"  float peak = 0.0;\n"
"  if (u.uvc.z > u.uvc.x && u.uvc.w > u.uvc.y) {\n"
"    float rx = max(h.x - 4.0, 0.0);\n"
"    float ry = max(h.y - 4.0, 0.0);\n"
"    int nx = rx > 0.0 ? int(clamp(ceil(rx / 8.0), 1.0, 64.0)) : 0;\n"
"    int ny = ry > 0.0 ? int(clamp(ceil(ry / 8.0), 1.0, 8.0)) : 0;\n"
"    float sx = nx > 0 ? rx / float(nx) : 0.0;\n"
"    float sy = ny > 0 ? ry / float(ny) : 0.0;\n"
"    for (int iy = 0; iy <= 16; iy++) {\n"
"      if (iy > ny * 2) break;\n"
"      float py = c.y + float(iy - ny) * sy;\n"
"      for (int ix = lx; ix <= 128; ix += 32) {\n"
"        if (ix > nx * 2) break;\n"
"        float px = c.x + float(ix - nx) * sx;\n"
"        float2 guv = float2(px, py) * u.map.xy + u.map.zw;\n"
"        if (guv.x >= u.uvc.x && guv.x <= u.uvc.z && guv.y >= u.uvc.y && guv.y <= u.uvc.w) {\n"
"          float y = mb_ink_luma(clamp(bd.sample(s, guv).rgb, 0.0, 1.0));\n"
"          if (y > peak) {\n"
"            peak = y;\n"
"            if (peak >= 0.08) break;\n"
"          }\n"
"        }\n"
"      }\n"
"      if (peak >= 0.08) break;\n"
"    }\n"
"  }\n"
"  return float4(clamp(peak, 0.0, 1.0), 0.0, 0.0, 1.0);\n"
"}\n"
"fragment float4 fad(float4 pos [[position]], texture2d<float> bd [[texture(0)]],\n"
"    texture2d<float> prev_ad [[texture(1)]], texture2d<float> peak_ad [[texture(2)]],\n"
"    constant AdU& u [[buffer(0)]]) {\n"
"  constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
"  float is_dark = u.param.x;\n"
"  bool is_inverting = u.param.y > 3.5;\n"
"  float p1 = u.param.y - (is_inverting ? 4.0 : 0.0);\n"
"  bool is_through = p1 > 1.5;\n"
"  float is_new = p1 - (is_through ? 2.0 : 0.0);\n"
"  float dt = u.param.z;\n"
"  float hole_y = (is_dark > 0.5) ? 0.0 : 1.0;\n"
"  float2 c = u.box.xy, h = u.box.zw;\n"
"  float sum = 0.0, mx1 = -1.0, mx2 = -1.0, mn1 = 2.0, mn2 = 2.0;\n"
"  for (int iy = -1; iy <= 1; iy++) {\n"
"    float py = c.y + float(iy) * (h.y * 0.60);\n"
"    for (int ix = -2; ix <= 2; ix++) {\n"
"      float px = c.x + float(ix) * (h.x * 0.38);\n"
"      float2 uv = clamp(float2(px, py) * u.map.xy + u.map.zw, u.uvc.xy, u.uvc.zw);\n"
"      float4 smp = bd.sample(s, uv);\n"
"      float a = is_through ? clamp(smp.a, 0.0, 1.0) : 1.0;\n"
"      float y = mb_ink_luma(clamp(smp.rgb + float3((1.0 - a) * hole_y), 0.0, 1.0));\n"
"      sum += y;\n"
"      if (y > mx1) { mx2 = mx1; mx1 = y; } else if (y > mx2) { mx2 = y; }\n"
"      if (y < mn1) { mn2 = mn1; mn1 = y; } else if (y < mn2) { mn2 = y; }\n"
"    }\n"
"  }\n"
"  float bgL = (sum - mx1 - mx2 - mn1 - mn2) / 11.0;\n"
"  uint sid = uint(u.param.w + 0.5);\n"
"  float4 prev = prev_ad.read(uint2(sid, 0));\n"
"  float prevT = mb_unpack16(prev.rg);\n"
"  float latch, target;\n"
"  float slot_tint_a = (is_dark > 0.5) ? max(is_dark - (is_dark > 1.5 ? 2.0 : 1.0), 0.0) : max(-is_dark, 0.0);\n"
"  if (is_dark > 0.5) {\n"
"    float baseDens = mix(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));\n"
"    float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
"    target = smoothstep(0.08, 0.42, bgL) * (1.0 - extra);\n"
"    latch = 64.0 / 255.0;\n"
"  } else {\n"
"    float baseDens = mix(0.404, slot_tint_a, smoothstep(0.405, 0.46, slot_tint_a));\n"
"    float extra = clamp((baseDens - 0.404) / (1.0 - 0.404), 0.0, 1.0);\n"
"    float c_eq = mix(sqrt(max(bgL, 0.0)), 0.992, pow(extra, 1.35));\n"
"    float effBgL = c_eq * c_eq;\n"
"    float q = floor(extra * 46.0 + 0.5);\n"
"    if (is_inverting) {\n"
"      int pcode = int(floor(clamp(prev.b, 0.0, 1.0) * 255.0 + 0.5));\n"
"      bool prev_dark = (is_new <= 0.5) && (pcode > 208);\n"
"      bool on = prev_dark ? (effBgL <= 0.21) : (effBgL < 0.14);\n"
"      target = on ? 1.0 : 0.0;\n"
"      latch = on ? ((255.0 - q) / 255.0) : ((160.0 + q) / 255.0);\n"
"    } else {\n"
"      target = (1.0 - smoothstep(0.06, 0.34, effBgL)) * (1.0 - extra);\n"
"      latch = q / 255.0;\n"
"    }\n"
"  }\n"
"  float nextT;\n"
"  if (is_new > 0.5 || dt >= 1.0 || slot_tint_a >= 0.88) nextT = target;\n"
"  else if (dt <= 0.0) nextT = prevT;\n"
"  else {\n"
"    nextT = mix(prevT, target, 1.0 - exp(-dt / 0.070));\n"
"    if (abs(nextT - target) < 0.003) nextT = target;\n"
"  }\n"
"  float outBgL = bgL;\n"
"  if (is_dark > 0.5) {\n"
"    outBgL = max(bgL, mx1);\n"
"    if (outBgL < 0.08 && u.uvc.z > u.uvc.x && u.uvc.w > u.uvc.y && peak_ad.get_width() >= 32u && sid < peak_ad.get_height()) {\n"
"      for (uint lx = 0; lx < 32; lx++) {\n"
"        float y = peak_ad.read(uint2(lx, sid)).r;\n"
"        if (y > outBgL) {\n"
"          outBgL = y;\n"
"          if (outBgL >= 0.08) break;\n"
"        }\n"
"      }\n"
"    }\n"
"  }\n"
"  return float4(mb_pack16(nextT), latch, clamp(outBgL, 0.0, 1.0));\n"
"}\n"
"// The state of bare adaptive words over time (veil_run_updates): each slot's texel tracks which side of grey its\n"
"// words sit on (g: 1 dark), eased towards what is behind them now (mb_bare_want) over u.param.w seconds (a = 1: kept).\n"
"struct VeilU { float4 box; float4 ink; float4 param; };\n"
"fragment float4 fveil(float4 pos [[position]], texture2d<float> bd [[texture(0)]],\n"
"    texture2d<float> prev_veil [[texture(1)]], constant VeilU& u [[buffer(0)]], constant G& g [[buffer(1)]]) {\n"
"  float2 want = mb_bare_want(bd, g, u.ink.rgb, u.box.xy, max(u.box.zw, float2(1.0)));\n"
"  float4 prev = prev_veil.read(uint2(uint(u.param.z + 0.5), 0));\n"
"  float k = (u.param.x > 0.5 || prev.a < 0.5) ? 1.0 : (u.param.y <= 0.0 ? 0.0 : 1.0 - exp(-u.param.y / u.param.w));\n"
"  float2 now = mix(prev.rg, want, k);\n"
"  // (kept in 8 bits: a step under half of one is lost, so within three of where it goes it is there)\n"
"  if (abs(now.x - want.x) < 0.013) now.x = want.x;\n"
"  if (abs(now.y - want.y) < 0.013) now.y = want.y;\n"
"  return float4(now, 0.0, 1.0);\n"
"}\n";

// What draws by `frag` only instances of one kind (`kind`; -1 any).
// (src: what the source's colour and alpha are blended by; One premultiplied over, Zero destination-out)
static id<MTLRenderPipelineState> make_pipe_src(id<MTLLibrary> lib, MTLPixelFormat fmt, BOOL blend, NSString *frag,
                                                int kind, MTLBlendFactor src) {
  if (!lib) return nil;
  MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
  MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
  [cv setConstantValue:&kind type:MTLDataTypeInt atIndex:0];
  NSError *verr = nil;
  d.vertexFunction = [lib newFunctionWithName:@"vmain" constantValues:cv error:&verr];
  if (!d.vertexFunction) {
    NSLog(@"vmain %d: %@", kind, verr);
    return nil;
  }
  NSError *ferr = nil;
  d.fragmentFunction = [lib newFunctionWithName:frag constantValues:cv error:&ferr];
  if (!d.fragmentFunction) {
    NSLog(@"%@ %d: %@", frag, kind, ferr);
    return nil;
  }
  d.colorAttachments[0].pixelFormat = fmt;
  d.colorAttachments[0].blendingEnabled = blend;
  d.colorAttachments[0].sourceRGBBlendFactor = src;
  d.colorAttachments[0].sourceAlphaBlendFactor = src;
  d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  NSError *err = nil;
  id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&err];
  if (!p) NSLog(@"pipeline: %@", err);
  return p;
}
static id<MTLRenderPipelineState> make_pipe(id<MTLLibrary> lib, MTLPixelFormat fmt, BOOL blend, NSString *frag,
                                            int kind) {
  return make_pipe_src(lib, fmt, blend, frag, kind, MTLBlendFactorOne);
}

// What draws a list's rects and words alike (vfast_ui, ffast_ui: no kind fixed), blended as make_pipe's; nil, said, where
// either did not compile (encode_rects then draws each by its kind's own pipeline)
static id<MTLRenderPipelineState> make_fast_ui_pipe(id<MTLLibrary> lib, MTLPixelFormat fmt) {
  if (!lib) return nil;
  MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
  d.vertexFunction = [lib newFunctionWithName:@"vfast_ui"];
  d.fragmentFunction = [lib newFunctionWithName:@"ffast_ui"];
  if (!d.vertexFunction || !d.fragmentFunction) {
    NSLog(@"fast ui pipeline: vfast_ui %@, ffast_ui %@", d.vertexFunction, d.fragmentFunction);
    return nil;
  }
  d.colorAttachments[0].pixelFormat = fmt;
  d.colorAttachments[0].blendingEnabled = YES;
  d.colorAttachments[0].sourceRGBBlendFactor = MTLBlendFactorOne;
  d.colorAttachments[0].sourceAlphaBlendFactor = MTLBlendFactorOne;
  d.colorAttachments[0].destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  d.colorAttachments[0].destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
  NSError *err = nil;
  id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&err];
  if (!p) NSLog(@"fast ui pipeline: %@", err);
  return p;
}

// The kinds drawn by a pipeline of their own: the shader with its kind fixed (one_kind), so each is compiled to its
// kind's branch alone and a pixel of it is shaded with the registers that branch needs, not the most any kind's does.
// So a frame's GPU time on an M2 Max fell (2026-11-09, an offscreen render's bench, after bands.h and what is covered left
// out: Home on Small 0.56 ms to 0.50, a chat on Large 0.43 to 0.37, a chat on Small 0.435 to 0.424), what it draws the
// same to the byte; the draws one for each run of a kind instead of each run of an image, which cost next to nothing
// (a hundred more, 0.01 ms). Rounded rects, glyphs,
// shadows, colour glyphs, images, lines, shapes' bands: what else there is (glass, a native view's hole) the pipeline
// for any kind draws. Each is made on its own (kinds_made) the first time a run of its kind is drawn, not before: a kind
// an app never draws costs no compile and no memory (some 50 to 270 KB of footprint each, 1 MB for all twelve: M5 Pro,
// 2026-12-14). Until it is made, the pipeline for any kind draws that kind (the same pixels, to a step: kind_pipe), so no
// frame waits for it.
#define MB_KIND_LIQUID_SINGLE 13
#define MB_KIND_LIQUID_REG 14
#define MB_KIND_LIQUID_CLEAR 15
#define MB_KINDS 16
static int has_own_pipe(int kind) {
  return (kind >= 0 && kind <= 8) || kind == 10 || kind == 11 || kind == MB_KIND_LIQUID_SINGLE ||
         kind == MB_KIND_LIQUID_REG || kind == MB_KIND_LIQUID_CLEAR;
}
// Specialize non-merged single liquid glass runs into regular (col.a >= 0.106, no droplet/clear/tail)
// or clear/droplet (col.a <= 0.104, no regular/adaptive/tail) with a float32 safety band around 0.105.
static int liquid_single_kind(const float *f, int32_t start, int32_t end) {
  int all_reg = 1, all_clear = 1;
  for (int32_t j = start; j < end; j++) {
    const float *b = f + (size_t)j * MB_INST;
    if (b[23] < -0.5f) return MB_KIND_LIQUID_SINGLE;
    if (b[11] < 0.106f) all_reg = 0;
    if (b[11] > 0.104f) all_clear = 0;
    if (!all_reg && !all_clear) return MB_KIND_LIQUID_SINGLE;
  }
  return all_reg ? MB_KIND_LIQUID_REG : (all_clear ? MB_KIND_LIQUID_CLEAR : MB_KIND_LIQUID_SINGLE);
}
static id<MTLRenderPipelineState> kpipe[MB_KINDS];
// (each kind's: 0 not asked for, 1 being made, 2 made; kpipe[k] written before 2 is stored, read after it is loaded)
static _Atomic int kpipe_state[MB_KINDS];
static dispatch_group_t kinds_made;
// 1 when shader_lib was loaded from the embedded precompiled metallib, 0 when compiled from source.
static _Atomic int mb_shader_lib_from_baked;
#ifdef MB_RENDER_TEST_HOOKS
// Test-only hooks for deterministic baked-pipeline failure injection and retry counting.
static __attribute__((unused)) _Atomic int mb_test_fail_baked_fpost16;
static __attribute__((unused)) _Atomic int mb_test_fail_source_frect;
static __attribute__((unused)) _Atomic int mb_test_fail_source_adpipe;
static __attribute__((unused)) _Atomic int mb_test_fail_both_mpipe;
static __attribute__((unused)) _Atomic int mb_test_baked_retry_count;
static __attribute__((unused)) id<MTLLibrary> (*mb_test_wrap_baked_lib)(id<MTLLibrary>);
#endif
static BOOL mb_no_baked_shaders(void) {
#if !TARGET_OS_IPHONE
  const char *v = invar_getenv("INVAR_APPLE_NO_BAKED_SHADERS");
  return v && v[0] != '\0' && strcmp(v, "0") != 0;
#else
  return NO;
#endif
}
#if MB_APPLE_SHADERS_BAKED_AVAILABLE
static uint64_t mb_apple_fnv1a64(const char *s, size_t n) {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (size_t i = 0; i < n; i++) {
    h ^= (unsigned char)s[i];
    h *= 0x100000001b3ULL;
  }
  return h;
}
#endif
static id<MTLLibrary> load_baked_shader_lib(id<MTLDevice> d) {
  if (!d || mb_no_baked_shaders()) return nil;
#if MB_APPLE_SHADERS_BAKED_AVAILABLE
  const char *src_utf8 = [shader_src UTF8String];
  size_t src_len = src_utf8 ? strlen(src_utf8) : 0;
  if (src_len != mb_apple_shader_src_len || mb_apple_fnv1a64(src_utf8, src_len) != mb_apple_shader_src_hash) {
    NSLog(@"baked metal shader hash mismatch; falling back to source compile");
    return nil;
  }
  unsigned char *raw = (unsigned char *)malloc(mb_apple_metallib_raw_len);
  if (!raw) return nil;
  uLongf out_len = (uLongf)mb_apple_metallib_raw_len;
  int zrc = uncompress(raw, &out_len, mb_apple_metallib_z, (uLong)sizeof(mb_apple_metallib_z));
  if (zrc != Z_OK || out_len != (uLongf)mb_apple_metallib_raw_len) {
    free(raw);
    NSLog(@"baked metal shader inflate failed (%d); falling back to source compile", zrc);
    return nil;
  }
  dispatch_data_t data =
      dispatch_data_create(raw, out_len, dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ free(raw); });
  if (!data) {
    free(raw);
    return nil;
  }
  NSError *err = nil;
  id<MTLLibrary> lib = [d newLibraryWithData:data error:&err];
  if (!lib) {
    NSLog(@"baked metallib rejected (%@); falling back to source compile", err);
    return nil;
  }
#ifdef MB_RENDER_TEST_HOOKS
  if (mb_test_wrap_baked_lib) lib = mb_test_wrap_baked_lib(lib);
#endif
  return lib;
#else
  return nil;
#endif
}
// The shaders compiled, kept for the pipelines made as they are first needed (kind_pipe): some 240 KB of heap, no
// footprint of its own (M5 Pro, 2026-12-14).
static id<MTLLibrary> shader_lib;
static id<MTLRenderPipelineState> make_pipe(id<MTLLibrary> lib, MTLPixelFormat fmt, BOOL blend, NSString *frag, int kind);

static void pipe_cache_store_kpipe(id<MTLDevice> d, id<MTLLibrary> lib, int kind, id<MTLRenderPipelineState> p);
#ifdef IV_METAL_TEST_STATS
static _Atomic uint32_t mb_stat_kpipe_hits, mb_stat_kpipe_misses;
static _Atomic uint32_t mb_stat_mesh_hits, mb_stat_mesh_misses;
static _Atomic uint32_t mb_stat_custom_hits, mb_stat_custom_misses;
#endif

// `kind`'s own pipeline asked for: made on a queue of its own, once, whatever thread asks.
static void kind_pipe_ask(int kind) {
  int none = 0;
  if (!shader_lib || !atomic_compare_exchange_strong(&kpipe_state[kind], &none, 1)) return;
#ifdef IV_METAL_TEST_STATS
  atomic_fetch_add_explicit(&mb_stat_kpipe_misses, 1, memory_order_relaxed);
#endif
  id<MTLLibrary> lib = shader_lib;
  id<MTLDevice> d = dev;
  dispatch_group_async(kinds_made, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    id<MTLRenderPipelineState> p = make_pipe(lib, MTLPixelFormatBGRA8Unorm, YES, @"fmain", kind);
    kpipe[kind] = p;
    if (p && d) pipe_cache_store_kpipe(d, lib, kind, p);
    atomic_store_explicit(&kpipe_state[kind], 2, memory_order_release);
  });
}

// Whether what is drawn waits for each kind's own pipeline (read_of: a picture read back, drawn as a frame drawn once
// they are all made would be, whenever it is read; the main thread's, after present_drain). A frame never waits.
static atomic_int kinds_waited;

// The pipeline that draws a run of instances of `kind` where `p` would draw them all (`p` itself until `kind`'s own is
// made, which this asks for). The two may differ by a step of 1/255 in a channel at some pixels: compiled for one kind,
// the shader's arithmetic is not always ordered as for any (M5 Pro, 2026-12-14: images, kind 4, under a pressed lens),
// so a frame drawn while the kind's own is made is as close as one drawn before the kinds were made at start was.
static id<MTLRenderPipelineState> kind_pipe(id<MTLRenderPipelineState> p, int kind) {
  if (p != mpipe || !has_own_pipe(kind)) return p;
  int st = atomic_load_explicit(&kpipe_state[kind], memory_order_acquire);
  if (st == 2) return kpipe[kind] ? kpipe[kind] : p;
  if (st == 0) kind_pipe_ask(kind);
  if (!atomic_load_explicit(&kinds_waited, memory_order_relaxed)) return p;
  dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
  return atomic_load_explicit(&kpipe_state[kind], memory_order_acquire) == 2 && kpipe[kind] ? kpipe[kind] : p;
}


static id<MTLTexture> tex_of(int tid);
#ifdef MB_FRAME_TEX_TABLE
static int tex_is_p3(int tid);
#else
static inline int tex_is_p3(int tid) {
  if (tid <= 0) return -1;
  id<MTLTexture> tex = tex_of(tid);
  if (!tex) return -1;
  NSString *lbl = [tex respondsToSelector:@selector(label)] ? tex.label : nil;
  if ([lbl isEqualToString:@"invar.p3"]) return 1;
#ifdef MB_LAYER_DEPTH_TEX
  if (tid >= MB_LAYER_DEPTH_TEX) return -1;
#endif
  if (tid > MB_LAYER_TEX) return [lbl isEqualToString:@"invar.srgb"] ? 0 : -1;
  return 0;
}
#endif

#ifndef MB_CORE_ENCODER
#define MB_CORE_ENCODER(e) (e)
#endif

static id<MTLTexture> mb_new_tex(MTLTextureDescriptor *td) {
  if (!dev || !td) return nil;
#ifdef MB_RENDER_TEST_HOOKS
  if (mb_test_fail_alloc != 0) {
    if (mb_test_fail_alloc > 0) mb_test_fail_alloc--;
    return nil;
  }
#endif
#ifdef MB_CORE_TEXTURE
  return MB_CORE_TEXTURE(td);
#else
  return [dev newTextureWithDescriptor:td];
#endif
}

static id<MTLBuffer> mb_new_buf(size_t len, MTLResourceOptions opts) {
  if (!dev || len == 0) return nil;
#ifdef MB_RENDER_TEST_HOOKS
  if (mb_test_fail_alloc != 0) {
    if (mb_test_fail_alloc > 0) mb_test_fail_alloc--;
    return nil;
  }
#endif
  return [dev newBufferWithLength:len options:opts];
}

static inline id<MTLBuffer> mb_new_buf_bytes(const void *bytes, size_t len, MTLResourceOptions opts) {
  if (!dev || !bytes || len == 0) return nil;
#ifdef MB_RENDER_TEST_HOOKS
  if (mb_test_fail_alloc != 0) {
    if (mb_test_fail_alloc > 0) mb_test_fail_alloc--;
    return nil;
  }
#endif
  return [dev newBufferWithBytes:bytes length:len options:opts];
}

// An atlas of `pages` pages `side` texels square: the words' a byte a texel, colour glyphs' four. An array however
// many pages, as the shader takes it.
static id<MTLTexture> atlas_texture(int color, int side, int pages) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor new];
  td.textureType = MTLTextureType2DArray;
  td.pixelFormat = color ? MTLPixelFormatRGBA8Unorm : MTLPixelFormatR8Unorm;
  td.width = td.height = (NSUInteger)side;
  td.arrayLength = (NSUInteger)(pages > 0 ? pages : 1);
  td.mipmapLevelCount = 1;
  td.usage = MTLTextureUsageShaderRead;
  return mb_new_tex(td);
}

// A single page on macOS starts with its top left corner: the words' a sixteenth (1024 of 4096: 1 MiB, not 16), the
// colour glyphs' a quarter (512 of 1024), and grows by doubling as glyphs reach past it (mb_atlas_upload). The shader
// takes the side from the texture: until the first upload outside it, every glyph is on layer zero at the same texel
// either way.
static int atlas_initial_side(int side, int pages) {
#if TARGET_OS_OSX
  if (pages == 1) return side >= 4096 ? side / 4 : side / 2;
#endif
  return side;
}

static id<MTLTexture> atlas_initial(int color) {
  int pages = atomic_load(&atlas_held[color]);
  return atlas_texture(color, atlas_initial_side(color ? MB_ATLAS_COLOR_SIDE : MB_ATLAS_SIDE, pages), pages);
}

static id<MTLRenderPipelineState> make_post_pipe(id<MTLLibrary> lib, MTLPixelFormat fmt, NSString *frag) {
  if (!lib) return nil;
  MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
  d.vertexFunction = [lib newFunctionWithName:@"vpost"];
  d.fragmentFunction = [lib newFunctionWithName:frag];
  if (!d.vertexFunction || !d.fragmentFunction) {
    NSLog(@"%@ pipeline (format %lu): vpost %@, %@ %@", frag, (unsigned long)fmt, d.vertexFunction, frag,
          d.fragmentFunction);
    return nil;
  }
  d.colorAttachments[0].pixelFormat = fmt;
  NSError *err = nil;
  id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:d error:&err];
  if (!p) NSLog(@"%@ pipeline (format %lu): %@", frag, (unsigned long)fmt, err);
  return p;
}

enum { MB_CUSTOM_SHADER_CACHE_CAP = 64 };

typedef struct {
  id<MTLDevice> dev;
  id<MTLLibrary> lib;
  id<MTLRenderPipelineState> mpipe;
  id<MTLRenderPipelineState> hpipe;
  id<MTLRenderPipelineState> hopipe;
  id<MTLRenderPipelineState> fpipe;
  id<MTLRenderPipelineState> rpipe_rect;
  id<MTLRenderPipelineState> rpipe_ui;
  id<MTLRenderPipelineState> ppipe;
  id<MTLRenderPipelineState> ppipe_deep;
  id<MTLRenderPipelineState> cpipe;
  id<MTLRenderPipelineState> csub_bgra;
  id<MTLRenderPipelineState> csub_rgba;
  id<MTLRenderPipelineState> csub_deep;
  id<MTLRenderPipelineState> kpipe[MB_KINDS];
#ifdef MB_REMOTE_UPLOAD
  id<MTLRenderPipelineState> csub_mask;
#endif
  id<MTLRenderPipelineState> adpipe;
  id<MTLRenderPipelineState> adpeakpipe;
  id<MTLRenderPipelineState> veilpipe;
  BOOL from_baked;
  id<MTLDevice> mesh_dev;
  id<MTLRenderPipelineState> mesh_pipes[7];
  id<MTLDevice> custom_dev;
  NSMutableDictionary<NSString *, id> *custom_shaders;
  NSMutableArray<NSString *> *custom_order;
} MBPipeCache;

static os_unfair_lock pipe_cache_mu = OS_UNFAIR_LOCK_INIT;
static MBPipeCache pipe_cache;

static void pipe_cache_store_kpipe(id<MTLDevice> d, id<MTLLibrary> lib, int kind, id<MTLRenderPipelineState> p) {
  if (!d || !lib || !p || kind < 0 || kind >= MB_KINDS) return;
  os_unfair_lock_lock(&pipe_cache_mu);
  if (pipe_cache.dev == d && pipe_cache.lib == lib) {
    pipe_cache.kpipe[kind] = p;
  }
  os_unfair_lock_unlock(&pipe_cache_mu);
}

typedef struct {
  id<MTLRenderPipelineState> mpipe;
  id<MTLRenderPipelineState> hpipe;
  id<MTLRenderPipelineState> hopipe;
  id<MTLRenderPipelineState> fpipe;
  id<MTLRenderPipelineState> rpipe_rect;
  id<MTLRenderPipelineState> rpipe_ui;
  id<MTLRenderPipelineState> ppipe;
  id<MTLRenderPipelineState> ppipe_deep;
  id<MTLRenderPipelineState> cpipe;
  id<MTLRenderPipelineState> csub_bgra;
  id<MTLRenderPipelineState> csub_rgba;
  id<MTLRenderPipelineState> csub_deep;
#ifdef MB_REMOTE_UPLOAD
  id<MTLRenderPipelineState> kpipe4;
  id<MTLRenderPipelineState> csub_mask;
#endif
  id<MTLRenderPipelineState> adpipe;
  id<MTLRenderPipelineState> adpeakpipe;
  id<MTLRenderPipelineState> veilpipe;
} MBBasePipes;

static BOOL base_pipes_min_ok(const MBBasePipes *c) {
  return c && c->mpipe && c->hpipe && c->hopipe && c->fpipe && c->ppipe && c->ppipe_deep && c->cpipe &&
         c->csub_bgra && c->csub_rgba && c->csub_deep && c->adpipe
#ifdef MB_REMOTE_UPLOAD
         && c->kpipe4 && c->csub_mask
#endif
      ;
}

static BOOL base_pipes_complete(const MBBasePipes *c) {
  return base_pipes_min_ok(c) && c->rpipe_rect && c->rpipe_ui && c->adpeakpipe && c->veilpipe;
}

static BOOL build_base_pipelines_candidate(id<MTLLibrary> lib, BOOL from_baked, MBBasePipes *out) {
  if (!lib || !out) return NO;
  __block MBBasePipes c = {0};
  // Each job owns its descriptor and writes a separate candidate slot.
  // Nothing is published to renderer globals or pipe_cache until the batch passes validation.
  dispatch_block_t jobs[] = {
    ^{
#ifdef MB_RENDER_TEST_HOOKS
      if (atomic_load_explicit(&mb_test_fail_both_mpipe, memory_order_acquire)) {
        c.mpipe = nil;
        return;
      }
#endif
      c.mpipe = make_pipe(lib, MTLPixelFormatBGRA8Unorm, YES, @"fmain", -1);
    },
    ^{ c.hpipe = make_pipe(lib, MTLPixelFormatBGRA8Unorm, NO, @"fmain", -1); },
    ^{ c.hopipe = make_pipe_src(lib, MTLPixelFormatBGRA8Unorm, YES, @"fmain", -1, MTLBlendFactorZero); },
    ^{ c.fpipe = make_pipe(lib, MTLPixelFormatBGRA8Unorm, YES, @"fflat", -1); },
    ^{
#ifdef MB_RENDER_TEST_HOOKS
      if (!from_baked && atomic_load_explicit(&mb_test_fail_source_frect, memory_order_acquire)) {
        c.rpipe_rect = nil;
        return;
      }
#endif
      c.rpipe_rect = make_pipe(lib, MTLPixelFormatBGRA8Unorm, YES, @"frect", -1);
    },
    ^{ c.rpipe_ui = make_fast_ui_pipe(lib, MTLPixelFormatBGRA8Unorm); },
    ^{ c.ppipe = make_post_pipe(lib, MTLPixelFormatBGRA8Unorm, @"fpost"); },
    ^{
#ifdef MB_RENDER_TEST_HOOKS
      if (from_baked && atomic_load_explicit(&mb_test_fail_baked_fpost16, memory_order_acquire) > 0) {
        atomic_fetch_sub_explicit(&mb_test_fail_baked_fpost16, 1, memory_order_acq_rel);
        c.ppipe_deep = nil;
        return;
      }
#endif
      c.ppipe_deep = make_post_pipe(lib, MTLPixelFormatRGBA16Float, @"fpost");
    },
    ^{ c.cpipe = make_post_pipe(lib, MTLPixelFormatBGRA8Unorm, @"fcopy"); },
    ^{ c.csub_bgra = make_post_pipe(lib, MTLPixelFormatBGRA8Unorm, @"fcopy_sub"); },
    ^{ c.csub_rgba = make_post_pipe(lib, MTLPixelFormatRGBA8Unorm, @"fcopy_sub"); },
    ^{ c.csub_deep = make_post_pipe(lib, MTLPixelFormatRGBA16Float, @"fcopy_sub"); },
#ifdef MB_REMOTE_UPLOAD
    // The general shader samples images linearly. Remote frames need mb_sample_pic from the first draw.
    ^{ c.kpipe4 = make_pipe(lib, MTLPixelFormatBGRA8Unorm, YES, @"fmain", 4); },
    ^{ c.csub_mask = make_post_pipe(lib, MTLPixelFormatR8Unorm, @"fcopy_sub"); },
#endif
    ^{
#ifdef MB_RENDER_TEST_HOOKS
      if (!from_baked && atomic_load_explicit(&mb_test_fail_source_adpipe, memory_order_acquire)) {
        c.adpipe = nil;
        return;
      }
#endif
      c.adpipe = make_post_pipe(lib, MTLPixelFormatRGBA8Unorm, @"fad");
    },
    ^{ c.adpeakpipe = make_post_pipe(lib, MTLPixelFormatRGBA8Unorm, @"fad_peak"); },
    ^{ c.veilpipe = make_post_pipe(lib, MTLPixelFormatRGBA8Unorm, @"fveil"); },
  };
  dispatch_group_t base_group = dispatch_group_create();
  dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
  for (size_t i = 0; i < sizeof(jobs) / sizeof(jobs[0]); ++i)
    dispatch_group_async(base_group, q, jobs[i]);
  dispatch_group_wait(base_group, DISPATCH_TIME_FOREVER);

  *out = c;
  // Require every pipeline (including optional ones) before accepting a baked library; on the source
  // fallback path, preserve optional degradation for rpipe_rect, rpipe_ui, adpeakpipe, and veilpipe.
  return from_baked ? base_pipes_complete(&c) : base_pipes_min_ok(&c);
}

static BOOL prepare_pipelines(void) {
  // Cache immutable shader library and base/specialized pipelines per MTLDevice; mutable textures
  // (atlas, stand_tex, stand_catlas) are recreated per call because callers take ownership.
  // Strong dev ref prevents pointer ABA across destroy/recreate.
  // Callers are serialized (apple_render.m runs once in constructor; iv_metal.m guards service singleton),
  // and pipe_cache_mu guards cache state reads/writes against any concurrent caller or kpipe worker.
  BOOL no_baked = mb_no_baked_shaders();
  BOOL hit = NO;
  BOOL hit_from_baked = NO;
  uint32_t restored_kpipe_mask = 0;
  os_unfair_lock_lock(&pipe_cache_mu);
  if (dev && pipe_cache.dev == dev && pipe_cache.lib != nil && (!no_baked || !pipe_cache.from_baked)) {
    shader_lib = pipe_cache.lib;
    mpipe = pipe_cache.mpipe;
    hpipe = pipe_cache.hpipe;
    hopipe = pipe_cache.hopipe;
    fpipe = pipe_cache.fpipe;
    rpipe_rect = pipe_cache.rpipe_rect;
    rpipe_ui = pipe_cache.rpipe_ui;
    ppipe = pipe_cache.ppipe;
    ppipe_deep = pipe_cache.ppipe_deep;
    cpipe = pipe_cache.cpipe;
    csub_bgra = pipe_cache.csub_bgra;
    csub_rgba = pipe_cache.csub_rgba;
    csub_deep = pipe_cache.csub_deep;
    for (int i = 0; i < MB_KINDS; ++i) {
      if (pipe_cache.kpipe[i]) {
        kpipe[i] = pipe_cache.kpipe[i];
        restored_kpipe_mask |= (1u << i);
      }
    }
#ifdef MB_REMOTE_UPLOAD
    csub_mask = pipe_cache.csub_mask;
#endif
    adpipe = pipe_cache.adpipe;
    adpeakpipe = pipe_cache.adpeakpipe;
    veilpipe = pipe_cache.veilpipe;
    hit_from_baked = pipe_cache.from_baked;
    hit = YES;
  }
  os_unfair_lock_unlock(&pipe_cache_mu);

  if (hit) {
    atomic_store_explicit(&mb_shader_lib_from_baked, hit_from_baked ? 1 : 0, memory_order_release);
    for (int i = 0; i < MB_KINDS; ++i) {
      if (restored_kpipe_mask & (1u << i)) {
        atomic_store_explicit(&kpipe_state[i], 2, memory_order_release);
#ifdef IV_METAL_TEST_STATS
        atomic_fetch_add_explicit(&mb_stat_kpipe_hits, 1, memory_order_relaxed);
#endif
      }
    }
  } else {
    id<MTLLibrary> lib = load_baked_shader_lib(dev);
    BOOL from_baked = (lib != nil);
    MBBasePipes cand = {0};
    BOOL ok = NO;
    if (lib) {
      ok = build_base_pipelines_candidate(lib, YES, &cand);
      if (!ok) {
        NSLog(@"baked metallib pipeline build incomplete; retrying full batch from source");
#ifdef MB_RENDER_TEST_HOOKS
        atomic_fetch_add_explicit(&mb_test_baked_retry_count, 1, memory_order_relaxed);
#endif
        lib = nil;
        from_baked = NO;
        cand = (MBBasePipes){0};
      }
    }
    if (!lib) {
      NSError *err = nil;
      lib = [dev newLibraryWithSource:shader_src options:nil error:&err];
      if (!lib) {
        NSLog(@"shader: %@", err);
        shader_lib = nil;
        mpipe = hpipe = hopipe = fpipe = rpipe_rect = rpipe_ui = nil;
        rpipe_off = rpipe_rect_off = rpipe_ui_off = nil;
        ppipe = ppipe_deep = cpipe = csub_bgra = csub_rgba = csub_deep = nil;
        adpipe = adpeakpipe = veilpipe = nil;
#ifdef MB_REMOTE_UPLOAD
        kpipe[4] = nil;
        csub_mask = nil;
        atomic_store_explicit(&kpipe_state[4], 0, memory_order_release);
#endif
        atomic_store_explicit(&mb_shader_lib_from_baked, 0, memory_order_release);
        return NO;
      }
      ok = build_base_pipelines_candidate(lib, NO, &cand);
    }
    if (!ok) {
      NSLog(@"shader: required pipeline build failed; aborting GPU init");
      shader_lib = nil;
      mpipe = hpipe = hopipe = fpipe = rpipe_rect = rpipe_ui = nil;
      rpipe_off = rpipe_rect_off = rpipe_ui_off = nil;
      ppipe = ppipe_deep = cpipe = csub_bgra = csub_rgba = csub_deep = nil;
      adpipe = adpeakpipe = veilpipe = nil;
#ifdef MB_REMOTE_UPLOAD
      kpipe[4] = nil;
      csub_mask = nil;
      atomic_store_explicit(&kpipe_state[4], 0, memory_order_release);
#endif
      atomic_store_explicit(&mb_shader_lib_from_baked, 0, memory_order_release);
      return NO;
    }

    shader_lib = lib;
    mpipe = cand.mpipe;
    hpipe = cand.hpipe;
    hopipe = cand.hopipe;
    fpipe = cand.fpipe;
    rpipe_rect = cand.rpipe_rect;
    rpipe_ui = cand.rpipe_ui;
    ppipe = cand.ppipe;
    ppipe_deep = cand.ppipe_deep;
    cpipe = cand.cpipe;
    csub_bgra = cand.csub_bgra;
    csub_rgba = cand.csub_rgba;
    csub_deep = cand.csub_deep;
#ifdef MB_REMOTE_UPLOAD
    kpipe[4] = cand.kpipe4;
    csub_mask = cand.csub_mask;
#endif
    adpipe = cand.adpipe;
    adpeakpipe = cand.adpeakpipe;
    veilpipe = cand.veilpipe;
    atomic_store_explicit(&mb_shader_lib_from_baked, from_baked ? 1 : 0, memory_order_release);

    // Populate cache only when the library and every pipeline (including optional ones) succeeded.
    if (dev && base_pipes_complete(&cand)) {
      os_unfair_lock_lock(&pipe_cache_mu);
      if (pipe_cache.dev != dev || pipe_cache.lib != lib) {
        for (int i = 0; i < MB_KINDS; ++i) pipe_cache.kpipe[i] = nil;
      }
      pipe_cache.dev = dev;
      pipe_cache.lib = lib;
      pipe_cache.from_baked = from_baked;
      pipe_cache.mpipe = mpipe;
      pipe_cache.hpipe = hpipe;
      pipe_cache.hopipe = hopipe;
      pipe_cache.fpipe = fpipe;
      pipe_cache.rpipe_rect = rpipe_rect;
      pipe_cache.rpipe_ui = rpipe_ui;
      pipe_cache.ppipe = ppipe;
      pipe_cache.ppipe_deep = ppipe_deep;
      pipe_cache.cpipe = cpipe;
      pipe_cache.csub_bgra = csub_bgra;
      pipe_cache.csub_rgba = csub_rgba;
      pipe_cache.csub_deep = csub_deep;
#ifdef MB_REMOTE_UPLOAD
      pipe_cache.kpipe[4] = kpipe[4];
      pipe_cache.csub_mask = csub_mask;
#endif
      pipe_cache.adpipe = adpipe;
      pipe_cache.adpeakpipe = adpeakpipe;
      pipe_cache.veilpipe = veilpipe;
      os_unfair_lock_unlock(&pipe_cache_mu);
    }
  }
#ifdef MB_REMOTE_UPLOAD
  atomic_store_explicit(&kpipe_state[4], 2, memory_order_release);
#endif
  rpipe_off = mpipe;
  rpipe_rect_off = rpipe_rect;
  rpipe_ui_off = rpipe_ui;
  atlas = atlas_initial(0);
  MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:1
                                                                               height:1
                                                                            mipmapped:NO];
  sd.usage = MTLTextureUsageShaderRead;
  stand_tex = mb_new_tex(sd);
  static const uint32_t clear_texel = 0;
  if (stand_tex)
    [stand_tex replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:&clear_texel bytesPerRow:4];
  stand_catlas = atlas_texture(1, 1, 1);
  if (stand_catlas)
    [stand_catlas replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 slice:0 withBytes:&clear_texel bytesPerRow:4
                  bytesPerImage:0];
  return YES;
}

// The words' atlas given back (atlas_give_back: no window shown) made again as the first glyph is put in or drawn from
// it after: as many pages as it had, empty, the app placing its glyphs anew (the generation moved on:
// mb_render_atlas_lost_bumps). The colour glyphs' is made only as the first colour glyph is put in (catlas_ensure) or
// its pages are asked for (atlas_resize): drawn from before, the clear stand-in (stand_catlas) is, the same pixels as
// an empty page. The thread that draws, or the main thread once the queue has drawn what it holds.
static void atlas_ensure(void) {
  if (!atlas) atlas = atlas_initial(0);
}

// ---------------------------------------------------------------------------
// Glass: when the instances reach a run of glass (slot 20 negative: the capture it shares), what is drawn so far
// under it (its rects with room for the blur round them) is copied out, halved down to where the blur is a few texels
// wide (dual Kawase's downsample, at most 1/8), blurred there by a Gaussian of what deviation is left, and drawn
// through. Level 0, the copy, has 8 bits a channel as the target has; what the passes write keeps more (half floats,
// its alpha too: how much of it was a native view's hole, glass_through): at 8 each pass rounds the frost's slow
// slopes into flat steps, a texel of the last level 8 pixels wide on the screen (a blur under 4 pixels, too narrow to
// halve, is written back into the copy: it leaves no slope that wide).

typedef struct { float map[4]; float uvc[4]; float gb[4]; float shape[8][4]; float rad[8][4]; float misc[4]; float ad_box[MB_ADAPTIVE_MAX][4]; float ad_meta[4]; } GU;
static GU gu;
static id<MTLTexture> gtex;  // the blurred copy the glass in view shows

static id<MTLTexture> level_tex(MTLPixelFormat format, int w, int h) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:format width:(NSUInteger)(w > 0 ? w : 1)
                                  height:(NSUInteger)(h > 0 ? h : 1) mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModePrivate;
  return mb_new_tex(td);
}

// the last capture's blur is kept to be shown again (encode, below)
static int kept_ok;
static inline void glass_forget(void);

static void ensure_levels(int w, int h, int cap_w, int cap_h) {
  if (lv_w >= w && lv_h >= h && lv[0] && lv[1] && lv[2] && lv[3]) return;
  int prev_w = lv_w, prev_h = lv_h;
  // Reset obsolete dimensions when target shrinks or rotates (portrait <-> landscape) to avoid square bloat.
  if ((cap_w > 0 && prev_w > cap_w) || (cap_h > 0 && prev_h > cap_h)) {
    prev_w = 0;
    prev_h = 0;
  }
  int nw = (w + 255) & ~255;
  int nh = (h + 255) & ~255;
  int rt_w = (int)ceil(at_w * at_scale);
  int rt_h = (int)ceil(at_h * at_scale);
  if (rt_w > 0 && nw > rt_w) nw = rt_w;
  if (rt_h > 0 && nh > rt_h) nh = rt_h;
  if (cap_w > 0 && nw > cap_w) nw = cap_w;
  if (cap_h > 0 && nh > cap_h) nh = cap_h;
  if (nw < w) nw = w;
  if (nh < h) nh = h;
  int want_w = nw > prev_w ? nw : prev_w;
  int want_h = nh > prev_h ? nh : prev_h;
  id<MTLTexture> next_lv[4] = {nil, nil, nil, nil};
  int ok = 1;
  for (int j = 0; j < 4; j++) {
    next_lv[j] = level_tex(j == 0 ? MTLPixelFormatBGRA8Unorm : MTLPixelFormatRGBA16Float, (want_w + (1 << j) - 1) >> j,
                           (want_h + (1 << j) - 1) >> j);
    if (!next_lv[j]) {
      ok = 0;
      break;
    }
  }
  if (!ok) {
    for (int j = 0; j < 4; j++) lv[j] = nil;
    lv_w = lv_h = 0;
    ltmp = nil;
    return;
  }
  lv_w = want_w;
  lv_h = want_h;
  for (int j = 0; j < 4; j++) lv[j] = next_lv[j];
  ltmp = nil;
  // Each cached slot owns its own texture (`slot_bt[i]`) and `show_blur` reads `gtex.width`/`height` directly,
  // so growing the shared scratch pyramid must not invalidate cached glass slots.
}

static void ensure_ltmp(int w, int h) {
  if (ltmp && (int)ltmp.width >= w && (int)ltmp.height >= h) return;
  int prev_w = ltmp && (int)ltmp.width <= lv_w ? (int)ltmp.width : 0;
  int prev_h = ltmp && (int)ltmp.height <= lv_h ? (int)ltmp.height : 0;
  int nw = w > prev_w ? w : prev_w;
  int nh = h > prev_h ? h : prev_h;
  if (nw < 1) nw = 1;
  if (nh < 1) nh = 1;
  ltmp = level_tex(MTLPixelFormatRGBA16Float, nw, nh);
}

// Offscreen blur layers (kind == 14 PUSH_BLUR_LAYER / kind == 15 POP_BLUR_LAYER): lazily allocated on first use,
// one full-window texture per depth (released together on window resize), while each pass renders only to its tight
// pixel-aligned region via renderTargetWidth/Height.
#define MB_BLUR_LAYERS 4
typedef struct { int px0, py0, ox_px, oy_px, w, h, active; float sigma; } BlurFrame;
static id<MTLTexture> bl_tex[MB_BLUR_LAYERS];
static int bl_w, bl_h;

#ifdef MB_RENDER_TEST_HOOKS
static int mb_test_blur_layer_full_window;
#endif

static void ensure_blur_layer(int depth, int tw, int th) {
  if (bl_w != tw || bl_h != th) {
    for (int j = 0; j < MB_BLUR_LAYERS; j++) bl_tex[j] = nil;
    bl_w = tw;
    bl_h = th;
  }
  if (!bl_tex[depth]) bl_tex[depth] = level_tex(MTLPixelFormatBGRA8Unorm, tw, th);
}

static inline int active_blur_index(const BlurFrame *bstack, int bdepth) {
  for (int i = bdepth - 1; i >= 0; i--)
    if (bstack[i].active) return i;
  return -1;
}

// one pass of the blur: src into dst's top left (w × h); mode 1 halving, 2 a Gaussian of deviation sg along (dx, dy)
static void post_pass_ex(id<MTLCommandBuffer> cb, id<MTLTexture> src, int sw, int sh, id<MTLTexture> dst, int w, int h,
                         int mode, float sg, float dx, float dy, const MBContained *edge, int clear,
                         const MTLScissorRect *sc_rect) {
  if (!cb || !src || !dst) return;
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = dst;
  rp.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionDontCare;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  if (clear) rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
  id<MTLRenderCommandEncoder> e = MB_CORE_ENCODER([cb renderCommandEncoderWithDescriptor:rp]);
  [e setRenderPipelineState:dst.pixelFormat == MTLPixelFormatRGBA16Float ? ppipe_deep : ppipe];
  [e setViewport:(MTLViewport){0, 0, (double)w, (double)h, 0, 1}];
  [e setScissorRect:sc_rect ? *sc_rect : (MTLScissorRect){0, 0, (NSUInteger)w, (NSUInteger)h}];
  float tw = 1.0f / (float)src.width, th = 1.0f / (float)src.height;
  struct { float a[4]; float b[4]; MBContained edge; } u = {{tw, th, (float)mode, sg}, {((float)sw - 0.5f) * tw, ((float)sh - 0.5f) * th, dx, dy}, {0}};
  if (edge) u.edge = *edge;
  [e setFragmentBytes:&u length:sizeof u atIndex:0];
  [e setFragmentTexture:src atIndex:0];
  [e setFragmentTexture:(mode == 4 && lv[1] ? lv[1] : src) atIndex:1];
  [e setFragmentTexture:(mode == 4 && lv[2] ? lv[2] : src) atIndex:2];
  [e setFragmentTexture:((mode == 4 || mode == 5) && lv[3] ? lv[3] : src) atIndex:3];
  [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [e endEncoding];
}

static void post_pass(id<MTLCommandBuffer> cb, id<MTLTexture> src, int sw, int sh, id<MTLTexture> dst, int w, int h,
                      int mode, float sg, float dx, float dy, const MBContained *edge) {
  post_pass_ex(cb, src, sw, sh, dst, w, h, mode, sg, dx, dy, edge, 0, NULL);
}

static void post_pass_clear(id<MTLCommandBuffer> cb, id<MTLTexture> src, int sw, int sh, id<MTLTexture> dst, int w, int h,
                            int mode, float sg, float dx, float dy, const MBContained *edge) {
  post_pass_ex(cb, src, sw, sh, dst, w, h, mode, sg, dx, dy, edge, 1, NULL);
}

// Glass over a native view (a page, a video: under the canvas, seen through its hole) frosts what the view shows too.
// The canvas holds none of it (a hole is nothing in it), so that part of the frost is Core Animation's: a backdrop
// over the views, under the canvas (apple_views.m mb_views_frost), each the shape of a glass instance, blurred and
// saturated as the glass is; the canvas's glass leaves out as much of its frost as was the hole (its copy's alpha,
// gu.misc.y), for that to show there. The captures that do (their slot 20, through_tid), found as a frame is
// presented; none in a frame drawn otherwise (offscreen, read back, a snapshot: no views under it).
#define MB_HOLES 32
// (those of the frame being drawn: its MBFrame's, or the main thread's as it draws one itself; none read back)
static int at_through_n;
static int at_clear_bg;
static inline int mb_clear_surface_alpha(float a) { return a < 0.999f; }
static float at_through_tid[MB_THROUGH];

static int in_through(const float *tids, int n, float tid) {
  for (int i = 0; i < n; i++)
    if (tids[i] == tid) return 1;
  return 0;
}

// what of instance b shows: its rect cut by its clip's (x0 y0 x1 y1); 0 when nothing does
static inline int shows_of(const float *b, float r[4]) {
  r[0] = fmaxf(b[0], b[16]); r[1] = fmaxf(b[1], b[17]);
  r[2] = fminf(b[0] + b[2], b[18]); r[3] = fminf(b[1] + b[3], b[19]);
  return r[2] > r[0] && r[3] > r[1];
}

// Effective Gaussian blur radius (in points) for a glass instance (kind 5 or kind 6).
static float glass_blur_of(const float *b) {
  int kind = (int)(b[5] + 0.5f);
  float raw_blur = (kind == 6 && b[7] < 0.0f) ? 0.0f : fabsf(b[7]);
  int is_clear_liq = (kind == 6 && b[7] >= -0.001f && b[7] <= 0.1f && b[11] < 0.12f);
  return (is_clear_liq && b[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
}

// Effective backdrop sampling reach (in points) beyond a glass instance's bounds.
static inline float glass_reach_of(const float *b) {
  int kind = (int)(b[5] + 0.5f);
  float blur = glass_blur_of(b);
  if (kind != 6) return 3.0f * blur;
  float clear_refract_scale = (fabsf(b[7]) < 0.01f && b[11] > 0.005f && b[11] < 0.31f) ? 2.20f : 1.0f;
  return 3.0f * blur + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + (b[23] <= -2.5f ? 13.0f : (b[23] < -0.5f ? 8.0f : 0.0f));
}

// What a capture of glass is of, worked out before any of the GPU's work: its rectangle in the target's pixels, how
// many times it is halved (k, at most 3) and the Gaussian left after (sg), and the glass's own numbers (gu's but map
// and uvc, which follow from these and the level's size). Zeroed whole first, so two of the same compare the same.
typedef struct {
  int px0, py0, w, h, k, contained, progressive, dual_scale;
  int prog_ease_on;
  float prog_ease[4];
  int vis_x, vis_y, vis_w, vis_h;
  float sg, sp, dual_w, dual_wsp;
  float fade[4], fadex[4];
  GU g;
  MBContained edge;
} Grab;

// A different slot rules out a nonzero ID. An equal one can still be a shadow's arrow or a gradient's t0.
static inline int matches_capture(const float *b, float tid) {
  return (tid == 0.0f || b[20] == tid) && mb_inst_tid(b) == tid;
}

// The capture the run [start, end) of glass makes, of a target tw × th pixels; 0 when none of it shows.
// Frosted glass of the same capture further on (glass.pion shares_capture) is under it too.
static int grab_of_with_donors(Grab *m, const float *f, int32_t start, int32_t end, int32_t count, int tw, int th,
                               const int *donor_of) {
  memset(m, 0, sizeof *m);
  const float *a = f + start * MB_INST;
  // For frosted glass (kind 5), negative slot 7 is contained; for liquid glass (kind 6), negative slot 7 encodes clear-lens zoom.
  int kind = (int)(a[5] + 0.5f);
  float capture_tid = mb_inst_tid_f(kind, a[20]);
  int is_contained = (kind == 5 && a[7] < 0.0f);
  int is_progressive = (kind == 5 && a[22] < -0.5f);
  int is_clear_liq = (kind == 6 && a[7] >= -0.001f && a[7] <= 0.1f && a[11] < 0.12f);
  float col_ch = fmaxf(fmaxf(a[8], a[9]), a[10]) - fminf(fminf(a[8], a[9]), a[10]);
  // iOS 27 Clear glass (col.a ~ 0.102, non-droplet a[7] >= 0) uses a crisp 1.2pt Gaussian blur;
  // iOS 27 Regular controls use C1-continuous dual-scale blur (34% sharp optical refraction + 66% 14pt wide ambient frost).
  float blur = glass_blur_of(a);
  float g_lo = fminf(fmaxf((a[11] - 0.02f) / 0.085f, 0.0f), 1.0f);
  g_lo = g_lo * g_lo * (3.0f - 2.0f * g_lo);
  float g_neu = fminf(fmaxf((a[11] - 0.405f) / 0.095f, 0.0f), 1.0f);
  g_neu = 1.0f - g_neu * g_neu * (3.0f - 2.0f * g_neu);
  float g_ch = fminf(fmaxf((col_ch - 0.08f) / 0.08f, 0.0f), 1.0f);
  g_ch = g_ch * g_ch * (3.0f - 2.0f * g_ch);
  float g_ta = fminf(fmaxf((a[11] - 0.72f) / 0.08f, 0.0f), 1.0f);
  g_ta = 1.0f - g_ta * g_ta * (3.0f - 2.0f * g_ta);
  float dual_b = fminf(fmaxf((blur - 0.2f) / 0.7f, 0.0f), 1.0f);
  dual_b = dual_b * dual_b * (3.0f - 2.0f * dual_b);
  float dual_hi = fminf(fmaxf((blur - 3.5f) / 1.0f, 0.0f), 1.0f);
  dual_hi = 1.0f - dual_hi * dual_hi * (3.0f - 2.0f * dual_hi);
  float dual_sz = fminf(fmaxf((fminf(a[2], a[3]) - 16.0f) / 12.0f, 0.0f), 1.0f);
  dual_sz = dual_sz * dual_sz * (3.0f - 2.0f * dual_sz);
  float min_dim = fminf(a[2], a[3]);
  float tall_t = fminf(fmaxf((min_dim - 44.0f) / 18.0f, 0.0f), 1.0f);
  tall_t = tall_t * tall_t * (3.0f - 2.0f * tall_t);
  float dual_base = 0.68f + 0.18f * tall_t;
  float dual_w = (kind == 6 && !is_clear_liq) ? (dual_base * dual_b * dual_hi * dual_sz * g_lo * fmaxf(g_neu, g_ch * g_ta)) : 0.0f;
  int is_dual = (dual_w > 0.005f);
  int merged_liquid = (kind == 6 && a[23] > 0.0f);
  int unmerged_liquid = (kind == 6 && !merged_liquid);
  float clear_refract_scale = (kind == 6 && fabsf(a[7]) < 0.01f && a[11] > 0.005f && a[11] < 0.31f) ? 2.20f : 1.0f;
  float margin = (is_contained || is_progressive) ? 0.0f : 3.0f * blur + (kind == 6 ? a[21] * clear_refract_scale * (1.0f + fabsf(a[22])) + fmaxf(a[23], 0.0f) : 0.0f) + 2.0f;
  float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
  int n = 0;
  for (int32_t i = start; i < end; i++) {
    const float *b = f + i * MB_INST;
    // what of it shows: its clip
    float bx0 = fmaxf(b[0], b[16]), by0 = fmaxf(b[1], b[17]);
    float bx1 = fminf(b[0] + b[2], b[18]), by1 = fminf(b[1] + b[3], b[19]);
    if (kind == 6) {
      float m23 = fmaxf(unmerged_liquid ? b[23] : a[23], 0.0f) + ((unmerged_liquid && b[23] <= -2.5f) ? 13.0f : ((unmerged_liquid && b[23] < -0.5f) ? 8.0f : 0.0f));
      bx0 = b[0] - m23; by0 = b[1] - m23; bx1 = b[0] + b[2] + m23; by1 = b[1] + b[3] + m23;
      if (merged_liquid && n < 8) {
        for (int k = 0; k < 4; k++) m->g.shape[n][k] = b[k];
        if (fmaxf(fmaxf(fabsf(b[36]), fabsf(b[37])), fmaxf(fabsf(b[38]), fabsf(b[39]))) > 0.0f) {
          for (int k = 0; k < 4; k++) m->g.rad[n][k] = b[36 + k];
        } else {
          for (int k = 0; k < 4; k++) m->g.rad[n][k] = b[4];
        }
        n++;
      }
      if (unmerged_liquid) {
        float bm = 3.0f * blur + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + 2.0f;
        if (bm > margin) margin = bm;
      }
    } else if (kind == 5 && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f) {
      float tp = (b[23] <= -2.5f) ? 13.0f : 8.0f;
      bx0 = fmaxf(b[0] - tp, b[16]); by0 = fmaxf(b[1] - tp, b[17]);
      bx1 = fminf(b[0] + b[2] + tp, b[18]); by1 = fminf(b[1] + b[3] + tp, b[19]);
    }
    x0 = fminf(x0, bx0); y0 = fminf(y0, by0); x1 = fmaxf(x1, bx1); y1 = fmaxf(y1, by1);
  }
  if (kind == 5 || unmerged_liquid) {
    for (int32_t i = end; i < count; i++) {
      const float *b = f + i * MB_INST;
      if (!matches_capture(b, capture_tid)) continue;
      if (unmerged_liquid) {
        float m23 = fmaxf(b[23], 0.0f) + (b[23] <= -2.5f ? 13.0f : (b[23] < -0.5f ? 8.0f : 0.0f));
        x0 = fminf(x0, b[0] - m23); y0 = fminf(y0, b[1] - m23);
        x1 = fmaxf(x1, b[0] + b[2] + m23); y1 = fmaxf(y1, b[1] + b[3] + m23);
        {
          float bm = 3.0f * blur + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + 2.0f;
          if (bm > margin) margin = bm;
        }
      } else {
        float t5 = (b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f) ? (b[23] <= -2.5f ? 13.0f : 8.0f) : 0.0f;
        x0 = fminf(x0, fmaxf(b[0] - t5, b[16])); y0 = fminf(y0, fmaxf(b[1] - t5, b[17]));
        x1 = fmaxf(x1, fminf(b[0] + b[2] + t5, b[18])); y1 = fmaxf(y1, fminf(b[1] + b[3] + t5, b[19]));
      }
    }
  }
  // (what bare adaptive words after it sample, behind their whole box (glass_damage.h mb_bare_text_box): in the capture
  // too, not clamped to its edge; but those a donor's capture serves, compute_donor_plan)
  float cap_x0 = x0, cap_y0 = y0, cap_x1 = x1, cap_y1 = y1;
  // (a progressive blur's capture past the edges it fades at, its halo's, from its own box before the bare words below
  // widen it, as glass_damage.h does: mb_prog_capture_reach)
  if (is_progressive) {
    double rx0 = cap_x0, ry0 = cap_y0, rx1 = cap_x1, ry1 = cap_y1;
    mb_prog_capture_reach(a, blur, &rx0, &ry0, &rx1, &ry1);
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
    float btid = mb_inst_tid_f(bk, b[20]);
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
      cap_x0 = fminf(cap_x0, cx - hx); cap_y0 = fminf(cap_y0, cy - hy);
      cap_x1 = fmaxf(cap_x1, cx + hx); cap_y1 = fmaxf(cap_y1, cy + hy);
    }
    i++;
  }
  m->g.misc[0] = (float)n;
  m->g.misc[1] = (in_through(at_through_tid, at_through_n, capture_tid) || ((kind == 6 || is_progressive) && at_clear_bg)) ? 1.0f : 0.0f;
  // A progressive frost (a bar's scroll edge) over a view's hole goes through too, told by the hole itself, not by a
  // place in through_tid: no backdrop of Core Animation's is made for it, so the view shows sharp under its veil
  // whether the views can frost or not. Opaque, it would frost the hole's nothing: a black band over the view.
  if (is_progressive && m->g.misc[1] < 0.5f) {
    for (int32_t i = 0; i < start; i++) {
      const float *b = f + i * MB_INST;
      float r[4];
      if ((int)(b[5] + 0.5f) == 9 && shows_of(b, r) && r[0] < cap_x1 + margin && r[2] > cap_x0 - margin &&
          r[1] < cap_y1 + margin && r[3] > cap_y0 - margin) {
        m->g.misc[1] = 1.0f;
        break;
      }
    }
  }
  m->g.gb[0] = x0 - 2; m->g.gb[1] = y0 - 2; m->g.gb[2] = x1 + 2; m->g.gb[3] = y1 + 2;
  float sc = (float)at_scale;
  int px0 = (int)floorf((cap_x0 - margin) * sc), py0 = (int)floorf((cap_y0 - margin) * sc);
  int px1 = (int)ceilf((cap_x1 + margin) * sc), py1 = (int)ceilf((cap_y1 + margin) * sc);
  if (px0 < 0) px0 = 0;
  if (py0 < 0) py0 = 0;
  if (px1 > tw) px1 = tw;
  if (py1 > th) py1 = th;
  if (px1 <= px0 || py1 <= py0 || x1 <= x0 || y1 <= y0) return 0;
  m->px0 = px0; m->py0 = py0; m->w = px1 - px0; m->h = py1 - py0;
  // (a progressive blur cut round contained too, its box its capture's: contained.h)
  const float cap_box[4] = {cap_x0, cap_y0, cap_x1, cap_y1};
  m->contained = (is_contained || is_progressive) ? mb_contained_make_in(&m->edge, a, px0 / sc, py0 / sc, 1.0f / sc, 1.0f / sc, cap_box) : 0;
  m->progressive = is_progressive;
  m->dual_scale = is_dual;
  m->dual_w = dual_w;
  m->dual_wsp = is_dual ? 14.0f : 0.0f;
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
    for (int i = 0; i < 4; i++) {
      m->fade[i] = a[52 + i];
      m->fadex[i] = a[56 + i];
    }
    int vx0 = (int)floorf(x0 * sc) - px0 - 2;
    int vy0 = (int)floorf(y0 * sc) - py0 - 2;
    int vx1 = (int)ceilf(x1 * sc) - px0 + 2;
    int vy1 = (int)ceilf(y1 * sc) - py0 + 2;
    if (vx0 < 0) vx0 = 0;
    if (vy0 < 0) vy0 = 0;
    if (vx1 > m->w) vx1 = m->w;
    if (vy1 > m->h) vy1 = m->h;
    if (vx1 <= vx0) { vx0 = 0; vx1 = m->w; }
    if (vy1 <= vy0) { vy0 = 0; vy1 = m->h; }
    m->vis_x = vx0; m->vis_y = vy0; m->vis_w = vx1 - vx0; m->vis_h = vy1 - vy0;
  }
  // down to where the deviation is 2 texels or more, at most 1/8 (and >= 2.4px uses half-res k=1 for 4x lower fill/cache cost with exact Gaussian variance).
  // iOS 27.0 Regular controls (blur <= 1.5pt) use crisp zero-frost sharp sampling (half-res lv[1] at >=2x, full-res at 1x) + 14pt wide ambient glass color, smoothly restoring sharp blur across 1.5..3.0pt during menu morphs.
  float sharp_fade = fminf(fmaxf((blur - 1.5f) / 1.5f, 0.0f), 1.0f);
  sharp_fade = sharp_fade * sharp_fade * (3.0f - 2.0f * sharp_fade);
  float crisp = fminf(dual_w / 0.10f, 1.0f);
  float sp = blur * (1.0f - crisp * (1.0f - sharp_fade)) * sc;
  int k = 0;
  if (sp >= 2.4f) k = 1;
  while (k < 3 && sp / (float)(1 << (k + 1)) >= 2.0f) k++;
  if (is_dual && k == 0 && sc >= 2.0f) k = 1;
  m->sp = sp;
  if (is_progressive && k == 0 && sp > 0.5f) k = 1;
  if (is_progressive && sp >= 2.5f && k < 2) k = 2;
  // what is left of the deviation once the halvings' and the last look's (bilinear) spread are taken out
  float sk = sp / (float)(1 << k);
  float pre = k > 0 ? 0.75f * (1.0f - powf(0.25f, (float)k)) / 3.0f + 1.0f / 6.0f : 0.0f;
  m->k = k;
  if (k >= 3) { m->dual_scale = 0; m->dual_w = 0.0f; m->dual_wsp = 0.0f; }
  m->sg = sqrtf(fmaxf(sk * sk - pre, 0.0f));
  return 1;
}

// The size of a grab's level k (its passes write each level's top left)
static void grab_levels(const Grab *m, int lw[4], int lh[4]) {
  lw[0] = m->w; lh[0] = m->h;
  for (int j = 1; j <= 3; j++) {
    lw[j] = (lw[j - 1] + 1) / 2;
    lh[j] = (lh[j - 1] + 1) / 2;
  }
}

static float g_light_angle = 0.0f;

static void grab_map_uvc(const Grab *m, id<MTLTexture> bt, float map[4], float uvc[4]) {
  int lw[4], lh[4];
  grab_levels(m, lw, lh);
  int sk = m->progressive ? 0 : m->k;
  float sc = (float)at_scale;
  float W = (float)bt.width, H = (float)bt.height, d = (float)(1 << sk);
  map[0] = sc / d / W; map[1] = sc / d / H;
  map[2] = -(float)m->px0 / d / W; map[3] = -(float)m->py0 / d / H;
  if (m->progressive) {
    uvc[0] = ((float)m->vis_x + 0.5f) / W;
    uvc[1] = ((float)m->vis_y + 0.5f) / H;
    uvc[2] = ((float)(m->vis_x + m->vis_w) - 0.5f) / W;
    uvc[3] = ((float)(m->vis_y + m->vis_h) - 0.5f) / H;
  } else {
    uvc[0] = 0.5f / W; uvc[1] = 0.5f / H;
    uvc[2] = ((float)lw[sk] - 0.5f) / W; uvc[3] = ((float)lh[sk] - 0.5f) / H;
  }
}

// What the glass shows of a grab's blur in texture `bt` (level k's place in it): gtex and gu, its numbers with where
// in it it is.
static void show_blur(const Grab *m, id<MTLTexture> bt) {
  gu = m->g;
  gu.misc[2] = cosf(g_light_angle);
  gu.misc[3] = sinf(g_light_angle);
  gtex = bt;
  grab_map_uvc(m, gtex, gu.map, gu.uvc);
}

// The level a grab's blur would be left in: its pixel format the slot's (slot_blur), and the Gaussian's first pass read
// from it (blur_into).
static id<MTLTexture> __strong *grab_blurred_ref(const Grab *m) {
  float dual_cut = m->k > 0 ? 0.55f : 0.3f;
  return (m->progressive || (m->dual_scale && m->sg <= dual_cut) || (m->contained && m->k == 0)) ? &ltmp : &lv[m->k];
}
static id<MTLTexture> grab_blurred(const Grab *m) { return *grab_blurred_ref(m); }

// A grab of target blurred into the levels: what is drawn so far in its rectangle copied out, halved k times, the
// Gaussian left (passes of their own, the target's pass ended before; grab_blurred). The levels are shared by every
// capture: what is shown is what a slot keeps (below).
// (how many: scripts/apple_render_test.m, a blur shown again as kept is none)
static int blurs_made;

// The blur's last pass written straight into `out` (the slot's own texture, slot_blur: its top left as the level it
// would be left in, grab_blurred, holds it, the same texels to the byte), so no copy of it follows; a grab with no pass
// at all (not halved, no Gaussian left) copied into it from the target at once. Returns 1 when every pass ran, 0 if any
// transient texture allocation failed (leaving `out` incomplete so the caller must not mark its slot valid).
// Bit-exact integer-texel rectangle copy via a render pass instead of MTLBlitCommandEncoder: 1 when copied (an empty
// rectangle: nothing to copy), 0 when it could not be (no pipeline for `dst`'s format, no texture), `dst` left as it was.
// On Apple Silicon (AGX), activating a blit encoder in a frame allocates a separate ~124 MB driver
// channel in unmapped graphics footprint; using a render pass keeps all per-frame work on the
// already-active render/tiler channel with bit-identical texel output.
static int copy_rect_render(id<MTLCommandBuffer> cb, id<MTLTexture> src, int sx, int sy, int w, int h,
                            id<MTLTexture> dst, int dx, int dy, BOOL clear_first, BOOL discard_dst) {
  if (!cb || !src || !dst) return 0;
  if (w <= 0 || h <= 0) return 1;
  id<MTLRenderPipelineState> pipe =
#ifdef MB_REMOTE_UPLOAD
      dst.pixelFormat == MTLPixelFormatR8Unorm ? csub_mask :
#endif
      dst.pixelFormat == MTLPixelFormatRGBA8Unorm     ? csub_rgba
      : dst.pixelFormat == MTLPixelFormatRGBA16Float ? csub_deep
                                                     : csub_bgra;
  if (!pipe) return 0;
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = dst;
  if (clear_first) {
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
  } else if (discard_dst || (dx == 0 && dy == 0 && w == (int)dst.width && h == (int)dst.height)) {
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
  } else {
    rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
  }
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLRenderCommandEncoder> e = MB_CORE_ENCODER([cb renderCommandEncoderWithDescriptor:rp]);
  [e setRenderPipelineState:pipe];
  [e setViewport:(MTLViewport){(double)dx, (double)dy, (double)w, (double)h, 0, 1}];
  [e setScissorRect:(MTLScissorRect){(NSUInteger)dx, (NSUInteger)dy, (NSUInteger)w, (NSUInteger)h}];
  [e setFragmentTexture:src atIndex:0];
  int32_t off[2] = {sx - dx, sy - dy};
  [e setFragmentBytes:off length:sizeof off atIndex:0];
  [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [e endEncoding];
  return 1;
}

#ifdef MB_RENDER_TEST_HOOKS
static _Atomic int ad_rb_test_force_buffer;
static _Atomic int ad_rb_test_in_done;
#endif

static BOOL ad_rb_uses_shared_tex(void) {
#ifdef MB_RENDER_TEST_HOOKS
  if (atomic_load_explicit(&ad_rb_test_force_buffer, memory_order_relaxed)) return NO;
#endif
#if TARGET_OS_OSX
  return dev && [dev supportsFamily:MTLGPUFamilyApple1];
#elif TARGET_OS_SIMULATOR
  return NO;
#else
  return YES;
#endif
}

static int blur_into_ex(id<MTLCommandBuffer> cb, id<MTLTexture> target, const Grab *m, id<MTLTexture> out,
                        const BlurFrame *src_blur, int cap_w, int cap_h) {
  if (!cb || !target || !out) return 0;
  blurs_made++;
  ensure_levels(m->w, m->h, cap_w, cap_h);
  int k = m->k;
  int raw_copy = !m->dual_scale && !m->progressive && !m->contained && k == 0 && m->sg <= 0.3f;
  if (!raw_copy && !lv[0]) return 0;
  id<MTLTexture> copy_dst = raw_copy ? out : lv[0];
  if (src_blur) {
    int ix0 = m->px0 > src_blur->px0 ? m->px0 : src_blur->px0;
    int iy0 = m->py0 > src_blur->py0 ? m->py0 : src_blur->py0;
    int ix1 = (m->px0 + m->w) < (src_blur->px0 + src_blur->w) ? (m->px0 + m->w) : (src_blur->px0 + src_blur->w);
    int iy1 = (m->py0 + m->h) < (src_blur->py0 + src_blur->h) ? (m->py0 + m->h) : (src_blur->py0 + src_blur->h);
    int cw = ix1 - ix0, ch = iy1 - iy0;
    BOOL need_clear = (cw <= 0 || ch <= 0 || ix0 > m->px0 || iy0 > m->py0 ||
                       ix1 < m->px0 + m->w || iy1 < m->py0 + m->h);
    if (cw <= 0 || ch <= 0) {
      MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
      rp.colorAttachments[0].texture = copy_dst;
      rp.colorAttachments[0].loadAction = MTLLoadActionClear;
      rp.colorAttachments[0].storeAction = MTLStoreActionStore;
      rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
      if (m->w > 0 && m->h > 0 && m->w <= (int)copy_dst.width && m->h <= (int)copy_dst.height) {
        rp.renderTargetWidth = (NSUInteger)m->w;
        rp.renderTargetHeight = (NSUInteger)m->h;
      }
      id<MTLRenderCommandEncoder> ce = MB_CORE_ENCODER([cb renderCommandEncoderWithDescriptor:rp]);
      [ce endEncoding];
    } else if (!copy_rect_render(cb, target, ix0 - src_blur->ox_px, iy0 - src_blur->oy_px, cw, ch, copy_dst,
                                 ix0 - m->px0, iy0 - m->py0, need_clear, !need_clear)) {
      return 0;
    }
  } else if (!copy_rect_render(cb, target, m->px0, m->py0, m->w, m->h, copy_dst, 0, 0, NO, YES)) {
    return 0;
  }
  if (raw_copy) return 1;
  int lw[4], lh[4];
  grab_levels(m, lw, lh);
  if (m->dual_scale) {
    ensure_ltmp(lw[k], lh[k]);
    if (!ltmp || !lv[1] || !lv[2] || !lv[3]) return 0;
    for (int j = 1; j <= 3; j++) {
      post_pass(cb, lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, NULL);
    }
    float wsp = (m->dual_wsp > 0.0f ? m->dual_wsp : 14.0f) * (float)at_scale;
    float wsk = wsp / 8.0f;
    float wpre = 0.75f * (1.0f - 1.0f / 64.0f) / 3.0f + 1.0f / 6.0f;
    float wsg = sqrtf(fmaxf(wsk * wsk - wpre, 0.0f));
    if (wsg > 0.3f) {
      post_pass(cb, lv[3], lw[3], lh[3], ltmp, lw[3], lh[3], 6, wsg, 1, 0, NULL);
      post_pass(cb, ltmp, lw[3], lh[3], lv[3], lw[3], lh[3], 6, wsg, 0, 1, NULL);
    }
    MBContained dual;
    memset(&dual, 0, sizeof dual);
    float d3 = (float)(1 << (3 - k));
    float tw3 = (float)lv[3].width, th3 = (float)lv[3].height;
    dual.rs[0] = 1.0f / (d3 * tw3); dual.rs[1] = 1.0f / (d3 * th3);
    dual.rs[2] = 1.0f / tw3;        dual.rs[3] = 1.0f / th3;
    dual.rc[0] = ((float)lw[3] - 0.5f) / tw3;
    dual.rc[1] = ((float)lh[3] - 0.5f) / th3;
    dual.rc[2] = 1.0f - m->dual_w;
    dual.rc[3] = k > 0 ? 0.277f : 0.0f;
    float dual_cut = k > 0 ? 0.55f : 0.3f;
    if (m->sg > dual_cut) {
      post_pass(cb, lv[k], lw[k], lh[k], ltmp, lw[k], lh[k], 2, m->sg, 1, 0, NULL);
      post_pass(cb, ltmp, lw[k], lh[k], out, lw[k], lh[k], 5, m->sg, 0, 1, &dual);
    } else {
      post_pass(cb, lv[k], lw[k], lh[k], out, lw[k], lh[k], 5, 0.0f, 0, 0, &dual);
    }
    return 1;
  }
  if (m->progressive) {
    ensure_ltmp(lw[0], lh[0]);
    if (!ltmp || !lv[1] || !lv[2] || !lv[3]) return 0;
    if (m->contained) {
      // (cut round, contained.h: the capture's pixels outside the cut taken from inside it first, mode 3, then back in
      // lv[0], which the levels and mode 4 read; ltmp is the levels' scratch after)
      post_pass(cb, lv[0], lw[0], lh[0], ltmp, lw[0], lh[0], 3, 0, 0, 0, &m->edge);
      if (!copy_rect_render(cb, ltmp, 0, 0, lw[0], lh[0], lv[0], 0, 0, NO, YES)) return 0;
    }
    float prev_var = 0.0f;
    for (int j = 1; j <= k; j++) {
      post_pass(cb, lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, NULL);
      float target_px = mb_prog_level_px(m->sp, j, k);
      float have_var = prev_var + 0.75f * (float)(1 << (2 * j - 2));
      float need_var = fmaxf(target_px * target_px - have_var, 0.0f);
      float sg_j = sqrtf(need_var) / (float)(1 << j);
      if (sg_j > 0.3f) {
        post_pass(cb, lv[j], lw[j], lh[j], ltmp, lw[j], lh[j], 2, sg_j, 1, 0, NULL);
        post_pass(cb, ltmp, lw[j], lh[j], lv[j], lw[j], lh[j], 2, sg_j, 0, 1, NULL);
      }
      prev_var = fmaxf(have_var, target_px * target_px);
    }
    float sc = (float)at_scale;
    MBContained prog;
    memset(&prog, 0, sizeof prog);
    prog.map[0] = (float)m->px0 / sc; prog.map[1] = (float)m->py0 / sc;
    prog.map[2] = 1.0f / sc; prog.map[3] = 1.0f / sc;
    for (int i = 0; i < 4; i++) { prog.box[i] = m->fade[i]; prog.rr[i] = m->fadex[i]; }
    prog.clip[0] = m->sp; prog.clip[1] = (float)k; prog.clip[2] = (float)m->prog_ease_on;
    for (int i = 0; i < 4; i++) prog.ors[i] = m->prog_ease[i];
    float *ms[4] = {prog.rc, prog.rs, prog.outer, prog.orc};
    for (int j = 0; j < 4; j++) {
      float dj = (float)(1 << j), tw = (float)lv[j].width, th = (float)lv[j].height;
      ms[j][0] = 1.0f / (dj * tw); ms[j][1] = 1.0f / (dj * th);
      ms[j][2] = ((float)lw[j] - 0.5f) / tw; ms[j][3] = ((float)lh[j] - 0.5f) / th;
    }
    MTLScissorRect sc_vis = {(NSUInteger)m->vis_x, (NSUInteger)m->vis_y, (NSUInteger)m->vis_w, (NSUInteger)m->vis_h};
    post_pass_ex(cb, lv[0], lw[0], lh[0], out, lw[0], lh[0], 4, 0, 0, 0, &prog, 0, &sc_vis);
    return 1;
  }
  // (each pass into the level it always wrote; the last one's into `out`)
  int contained = m->contained;
  if (contained) {
    ensure_ltmp(lw[0], lh[0]);
    if (k == 0 && m->sg <= 0.3f) {
      post_pass(cb, lv[0], lw[0], lh[0], out, lw[0], lh[0], 3, 0, 0, 0, &m->edge);
      return 1;
    }
    if (!ltmp) return 0;
    post_pass(cb, lv[0], lw[0], lh[0], ltmp, lw[0], lh[0], 3, 0, 0, 0, &m->edge);
  }
  if (m->sg <= 0.3f) {
    // (k > 0 here: the last halving the last pass)
    for (int j = 1; j < k; j++)
      if (!lv[j]) return 0;
    if (k > 1 && !lv[k - 1]) return 0;
    for (int j = 1; j < k; j++)
      post_pass(cb, j == 1 && contained ? ltmp : lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, NULL);
    post_pass(cb, k == 1 && contained ? ltmp : lv[k - 1], lw[k - 1], lh[k - 1], out, lw[k], lh[k], 1, 0, 0, 0, NULL);
    return 1;
  }
  for (int j = 1; j <= k; j++)
    if (!lv[j]) return 0;
  for (int j = 1; j <= k; j++) post_pass(cb, j == 1 && contained ? ltmp : lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, NULL);
  id<MTLTexture> from = grab_blurred(m);
  if (!(contained && k == 0)) ensure_ltmp(lw[k], lh[k]);
  id<MTLTexture> tmp = contained && k == 0 ? lv[0] : ltmp;
  if (!from || !tmp) return 0;
  post_pass(cb, from, lw[k], lh[k], tmp, lw[k], lh[k], 2, m->sg, 1, 0, NULL);
  post_pass(cb, tmp, lw[k], lh[k], out, lw[k], lh[k], 2, m->sg, 0, 1, NULL);
  return 1;
}

static inline int blur_into(id<MTLCommandBuffer> cb, id<MTLTexture> target, const Grab *m, id<MTLTexture> out) {
  return blur_into_ex(cb, target, m, out, NULL, target ? (int)target.width : 0, target ? (int)target.height : 0);
}

// The blurs kept, a slot each, as many as a window has groups of glass at once (a bar at the top, a composer and its
// ground at the foot, a sheet's, a page sliding over another: 2 to 6), the one least lately shown taken for a new one
// (gles_render.h's, GLES's). A slot holds a capture's blur, its last pass written into a texture of the slot's own
// (blur_into: shown by grab_map_uvc of that texture, the same texels to the byte as the level it would be left in),
// and what it was of. What a capture copies is what the frame drew before it in the grab's rectangle (the instances up to the glass
// that reach into it, the pieces of the frame's shapes they are drawn by, the ground the frame cleared to) of a target
// of that size: a frame that draws all that the same under the same glass (a caret blinking in a composer over a chat
// at rest) shows the blur as it is, with no copy, no passes, and its pass not broken in two; one where something moved
// under one group of glass makes that group's blur again, the others' kept. A stream or a native view's hole drawn
// into it (its pictures change under the same instances) is blurred anew each frame, as is a frame an image under it
// had no texture for yet.
#define MB_GLASS_SLOTS 32
// The slots' textures together kept under this many bytes (slots_evict_budget): past it the least lately shown are let
// go of, those of the frame being drawn kept until it is done; a blur much smaller than the levels gets a texture of
// its own size (slot_blur) rather than one a level's size.
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
#define MB_GLASS_CACHE_MAX_BYTES ((size_t)32 * 1024 * 1024)
#else
#define MB_GLASS_CACHE_MAX_BYTES ((size_t)64 * 1024 * 1024)
#endif
typedef struct {
  float *under;
  size_t under_cap, under_n;
  int32_t whole, picked;
  uint64_t copies;
  Grab grab;
  double key[7];
  // the window it was made for (slot_owner)
  uint64_t owner;
  int gamut_p3;
  int valid;
  int tid;
  unsigned used;
  uint64_t gen;
  // (the newest write of the layers in `under`, tex_rev_of: 0 none)
  uint64_t rev;
} GlassSlot;
static GlassSlot slots[MB_GLASS_SLOTS];
static id<MTLTexture> slot_bt[MB_GLASS_SLOTS];
static unsigned slots_clock;
// (each blur a slot is given its own: 64 bits, never the same again; 0 none)
static uint64_t slots_gen;

static size_t glass_tex_bytes(id<MTLTexture> t) {
  if (!t) return 0;
  size_t bpp = t.pixelFormat == MTLPixelFormatRGBA16Float ? 8 : 4;
  return (size_t)t.width * (size_t)t.height * bpp;
}

static size_t slots_total_bytes(void) {
  size_t total = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) total += glass_tex_bytes(slot_bt[i]);
  return total;
}
// what the capture now is of (under_take), as a slot keeps it
static float *under_now;
static size_t under_now_cap, under_now_n;
static uint64_t under_rev;
static int32_t under_whole, under_picked;
static uint64_t under_copies;

static MBRenderWin *at_win;
static int at_frame_no_glass;
static int at_frame_no_veil;

// (present_mu held: mb_render_forget's reset of the window and glass_free's, which may run on the presenting queue for
// every window, never cross)
static void ad_forget_locked(MBRenderWin *w) {
  int wid = (int)(w - render_wins);
  memset(w->ad_slots, 0, sizeof w->ad_slots);
  if (wid >= 0 && wid < MB_WINS) atomic_fetch_add(&win_ad_rb_epoch[wid], 1);
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) atomic_store(&ad_conv(w)[i], 0);
  w->ad_rb_cur = -1;
  w->ad_rb_cur_tok = 0;
  w->ad_track_mask = 0;
  w->ad_cur_mask = 0;
  w->ad_last_time = 0.0;
  atomic_store(&w->ad_settling, 0);
  atomic_store(&w->ad_drawing, 0);
  atomic_store(&w->ad_has_adaptive, 0);
  w->ad_settle_dirty = (MBDirty){0};
  memset(w->veil_slots, 0, sizeof w->veil_slots);
  w->veil_any_active = 0;
}

static void ad_forget(MBRenderWin *w) {
  if (!w) return;
  os_unfair_lock_lock(&present_mu);
  ad_forget_locked(w);
  os_unfair_lock_unlock(&present_mu);
}

static int pictures_missing, encode_missing, encode_degraded, draw_parts_degraded;

static void ensure_ad_tex(MBRenderWin *w) {
  if (!w || (w->ad_tex[0] && w->ad_tex[1])) return;
  for (int i = 0; i < 2; i++) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:MB_ADAPTIVE_MAX
                                                                                 height:1
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    w->ad_tex[i] = mb_new_tex(td);
    if (!w->ad_tex[i]) {
      w->ad_tex[0] = w->ad_tex[1] = nil;
      return;
    }
  }
  w->ad_cur = 0;
}

static void ensure_ad_peak_tex(MBRenderWin *w) {
  if (!w || w->ad_peak_tex) return;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:MB_AD_PEAK_W
                                                                               height:MB_ADAPTIVE_MAX
                                                                            mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModePrivate;
  w->ad_peak_tex = mb_new_tex(td);
}

static void ad_fill_gu(MBRenderWin *w) {
  if (!w) {
    gu.ad_meta[0] = 0.0f;
    gu.ad_meta[1] = 0.0f;
    return;
  }
  int max_active = 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    if (w->ad_slots[i].active) {
      gu.ad_box[i][0] = w->ad_slots[i].cx;
      gu.ad_box[i][1] = w->ad_slots[i].cy;
      gu.ad_box[i][2] = w->ad_slots[i].hx;
      gu.ad_box[i][3] = w->ad_slots[i].hy;
      max_active = i + 1;
    } else {
      gu.ad_box[i][0] = -1e9f;
      gu.ad_box[i][1] = -1e9f;
      gu.ad_box[i][2] = -1e9f;
      gu.ad_box[i][3] = -1e9f;
    }
  }
  gu.ad_meta[0] = (float)max_active;
  gu.ad_meta[1] = (float)w->ad_cur_mask;
}

typedef struct {
  int sid;
  int is_new;
  int is_dark;
  int is_inverting;
  int through;
  float cx, cy, hx, hy;
  float tint_a;
  int track_rb;  // its update read back to see whether it has settled (ad_rb_wanted)
} AdPending;

// Whether a slot's update this frame is read back (ad_run_updates_batch, ad_rb_finish), to see whether its state has
// stopped easing and end its settling early: only once what is behind it has held still MB_AD_RB_HOLD_SEC (its
// settle_left after this frame's, counted down from MB_AD_SETTLE_SEC), never as it changes nor in the still frames
// between the moves of a scroll easing out, never a new slot or one too opaque to ease (tint_a 0.88 and past: settled
// at once), nor a frame shorter than MB_AD_RB_MIN_DT, nor one past which it is settled by time anyway (gles_render.h's).
static int ad_rb_force_off = -1;  // INVAR_AD_READBACK=0: settled by time alone, as before (tests compare)
static int ad_rb_wanted(int is_new, int slot_changed, float tint_a, double settle_left, double dt) {
  if (ad_rb_force_off < 0) {
    const char *e = invar_getenv("INVAR_AD_READBACK");
    ad_rb_force_off = (e && e[0] == '0') ? 1 : 0;
  }
  if (ad_rb_force_off || is_new || slot_changed || tint_a >= 0.88f || !(dt >= MB_AD_RB_MIN_DT)) return 0;
  return settle_left > 0.0 && settle_left <= MB_AD_SETTLE_SEC - MB_AD_RB_HOLD_SEC + 1e-9;
}

// Whether the update of a slot whose backdrop has just changed is read back too: where it eases to is then where it
// was (a spinner turning near it, the capture made again, the same blur under the slot), its settling ends as the
// read back comes, frames later, never waited for. Only a change after at least MB_AD_RB_HOLD_SEC since the slot last
// changed (`since_change`): a backdrop changing every frame or every few (a continuous animation, a scroll) resets
// `since_change` each time, even when a prior readback already ended settling, so its reads only fire once.
static int ad_rb_at_change(int is_new, int slot_changed, float tint_a, double dt, double since_change) {
  if (ad_rb_force_off < 0) {
    const char *e = invar_getenv("INVAR_AD_READBACK");
    ad_rb_force_off = (e && e[0] == '0') ? 1 : 0;
  }
  if (ad_rb_force_off || is_new || !slot_changed || tint_a >= 0.88f || !(dt >= MB_AD_RB_MIN_DT)) return 0;
  return since_change >= MB_AD_RB_HOLD_SEC - 1e-9;
}

static int ad_collect_and_match(MBRenderWin *w, const float *f, int32_t start, int32_t end, int32_t count,
                                const Grab *m, int backdrop_changed, uint64_t cap_gen, double dt, uint64_t serial,
                                AdPending out[MB_ADAPTIVE_MAX]) {
  (void)end;
  if (!w || dt < 0.0) return 0;
  const float *a = f + (size_t)start * MB_INST;
  int kind = (int)(a[5] + 0.5f);
  if (kind != 6) return 0;
  int merged_liquid = a[23] > 0.0f;
  struct { float cx, cy, hx, hy; int is_dark; int is_inverting; float tint_a; } items[MB_ADAPTIVE_MAX];
  int ni = 0;
  if (merged_liquid) {
    int is_clear = (a[7] <= 0.1f && a[11] < 0.12f);
    int is_adaptive = a[14] < -0.5f;
    if (is_adaptive && !is_clear) {
      float lum = 0.2126f * a[8] + 0.7152f * a[9] + 0.0722f * a[10];
      items[ni].cx = (m->g.gb[0] + m->g.gb[2]) * 0.5f;
      items[ni].cy = (m->g.gb[1] + m->g.gb[3]) * 0.5f;
      items[ni].hx = fmaxf((m->g.gb[2] - m->g.gb[0]) * 0.5f, 1.0f);
      items[ni].hy = fmaxf((m->g.gb[3] - m->g.gb[1]) * 0.5f, 1.0f);
      items[ni].is_dark = (a[11] >= 0.05f && lum < 0.35f) ? (a[11] > 0.42f ? 2 : 1) : 0;
      items[ni].is_inverting = (a[6] < 0.0f) ? 1 : 0;
      items[ni].tint_a = fminf(fmaxf(a[11], 0.0f), 1.0f);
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
      ni++;
    }
  }
  int cur_through = (m && m->g.misc[1] > 0.5f) ? 1 : 0;
  int n_upd = 0;
  for (int k = 0; k < ni; k++) {
    int sid = -1;
    int is_new = 0;
    int mode_changed = 0;
    // Check if already seen in an earlier dirty part of this same frame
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
        w->ad_slots[sid] = (MBAdSlot){0};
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
    if (is_new) {
      s->since_change = MB_AD_RB_HOLD_SEC;
      s->since_serial = serial;
    } else if (s->since_serial != serial) {
      if (dt > 0.0) s->since_change = fmin(s->since_change + dt, 1.0);
      s->since_serial = serial;
    }
    if (!is_new && !mode_changed && s->updated_serial == serial) continue;
    // (another blur under it than the one it sampled last, though one kept: a backdrop it was over before, come back,
    // is a backdrop changed as any other)
    int cap_changed = !is_new && cap_gen && s->cap_gen && s->cap_gen != cap_gen;
    if (cap_gen) s->cap_gen = cap_gen;
    int slot_changed = backdrop_changed || mode_changed || cap_changed;
    double since = s->since_change;
    if (!is_new && slot_changed) s->since_change = 0.0;
    // (its state read back as left as it was since its settling began: settled, no update more)
    if (!is_new && !slot_changed && s->settle_left > 0.0 &&
        atomic_load_explicit(&ad_conv(w)[sid], memory_order_acquire) >= s->settle_serial) {
      s->settle_left = 0.0;
    }
    int need = is_new || slot_changed || s->settle_left > 0.0;
    if (need) {
      if (is_new || s->tint_a >= 0.88f) {
        s->settle_left = 0.0;
        s->settle_serial = serial;
      } else if (slot_changed) {
        s->settle_left = MB_AD_SETTLE_SEC;
        s->settle_serial = serial;
      } else {
        s->settle_left -= dt;
        if (s->settle_left <= 0.0) s->settle_left = 0.0;
      }
      s->updated_serial = serial;
      int track_rb = ad_rb_wanted(is_new, slot_changed, s->tint_a, s->settle_left, dt) ||
                     ad_rb_at_change(is_new, slot_changed, s->tint_a, dt, since);
      out[n_upd++] = (AdPending){sid, is_new, s->is_dark, s->is_inverting, s->through, s->cx, s->cy, s->hx, s->hy,
                                 s->tint_a, track_rb};
    }
  }
  return n_upd;
}

static int ad_advance_cur_mask(MBRenderWin *w, const float *f, int32_t start, int32_t end, const float gb[4],
                               uint64_t serial, int reset) {
  if (!w) return 0;
  uint32_t mask = reset ? 0u : w->ad_cur_mask;
  if (start < end) {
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
          if (w->ad_slots[s].active && (serial == 0 || w->ad_slots[s].seen_serial == serial) &&
              ((w->ad_slots[s].is_dark > 0) == (is_dark > 0)) &&
              hypotf(cx - w->ad_slots[s].cx, cy - w->ad_slots[s].cy) <= 2.0f) {
            sid = s;
            break;
          }
        }
        if (sid >= 0) {
          for (int p = 0; p < MB_ADAPTIVE_MAX; p++) {
            if ((mask & (1u << p)) && w->ad_slots[p].active &&
                hypotf(cx - w->ad_slots[p].cx, cy - w->ad_slots[p].cy) <= 2.0f) {
              mask &= ~(1u << p);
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

typedef struct {
  AdPending p;
  __unsafe_unretained id<MTLTexture> tex;
  float map[4];
  float uvc[4];
} AdBatchItem;

static void ad_run_updates_batch(id<MTLCommandBuffer> cb, MBRenderWin *w, const AdBatchItem *items, int n_upd, double dt) {
  if (!w || n_upd <= 0) return;
  ensure_ad_tex(w);
  if (!w->ad_tex[0] || !w->ad_tex[1]) {
    encode_degraded = 1;
    return;
  }
  int cur = w->ad_cur, nxt = 1 - cur;
  uint32_t batch_mask = 0;
  int has_dark = 0;
  for (int i = 0; i < n_upd; i++) {
    if (items[i].p.track_rb && items[i].tex) batch_mask |= 1u << items[i].p.sid;
    if (items[i].tex && items[i].p.is_dark > 0) has_dark = 1;
  }
  if (has_dark && adpeakpipe) {
    ensure_ad_peak_tex(w);
    if (w->ad_peak_tex) {
      MTLRenderPassDescriptor *prp = [MTLRenderPassDescriptor renderPassDescriptor];
      prp.colorAttachments[0].texture = w->ad_peak_tex;
      prp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
      prp.colorAttachments[0].storeAction = MTLStoreActionStore;
      id<MTLRenderCommandEncoder> pe = MB_CORE_ENCODER([cb renderCommandEncoderWithDescriptor:prp]);
      [pe setRenderPipelineState:adpeakpipe];
      [pe setViewport:(MTLViewport){0, 0, (double)MB_AD_PEAK_W, (double)MB_ADAPTIVE_MAX, 0, 1}];
      for (int i = 0; i < n_upd; i++) {
        if (!items[i].tex || items[i].p.is_dark <= 0) continue;
        [pe setFragmentTexture:items[i].tex atIndex:0];
        [pe setScissorRect:(MTLScissorRect){0, (NSUInteger)items[i].p.sid, MB_AD_PEAK_W, 1}];
        struct { float map[4]; float uvc[4]; float box[4]; float param[4]; } u;
        memcpy(u.map, items[i].map, sizeof u.map);
        memcpy(u.uvc, items[i].uvc, sizeof u.uvc);
        u.box[0] = items[i].p.cx; u.box[1] = items[i].p.cy; u.box[2] = items[i].p.hx; u.box[3] = items[i].p.hy;
        u.param[0] = u.param[1] = u.param[2] = u.param[3] = 0.0f;
        [pe setFragmentBytes:&u length:sizeof u atIndex:0];
        [pe drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      }
      [pe endEncoding];
    }
  }
  copy_rect_render(cb, w->ad_tex[cur], 0, 0, MB_ADAPTIVE_MAX, 1, w->ad_tex[nxt], 0, 0, NO, YES);
  // (the state before the frame's first update read back is the slots' as the frame found them: each updated once)
  if (batch_mask && w->ad_rb_cur < 0) {
    BOOL shared_tex = ad_rb_uses_shared_tex();
    for (int k = 0; k < MB_AD_RB_N; k++) {
      int idx = (w->ad_rb_i + k) % MB_AD_RB_N;
      if (atomic_load(ad_rb_busy_slot(w, idx))) continue;
      if (shared_tex) {
        if (!w->ad_rb_tex[idx]) {
          MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                         width:MB_ADAPTIVE_MAX
                                                                                        height:2
                                                                                     mipmapped:NO];
          rtd.usage = MTLTextureUsageRenderTarget;
          rtd.storageMode = MTLStorageModeShared;
          w->ad_rb_tex[idx] = mb_new_tex(rtd);
        }
        if (!w->ad_rb_tex[idx]) break;
        w->ad_rb_cur_tok = ad_rb_take(ad_rb_busy_slot(w, idx));
        copy_rect_render(cb, w->ad_tex[cur], 0, 0, MB_ADAPTIVE_MAX, 1, w->ad_rb_tex[idx], 0, 0, NO, YES);
      } else {
        if (!w->ad_rb[idx]) w->ad_rb[idx] = mb_new_buf(MB_ADAPTIVE_MAX * 4 * 2, MTLResourceStorageModeShared);
        if (!w->ad_rb[idx]) break;
        w->ad_rb_cur_tok = ad_rb_take(ad_rb_busy_slot(w, idx));
        id<MTLBlitCommandEncoder> bl = MB_CORE_ENCODER([cb blitCommandEncoder]);
        [bl copyFromTexture:w->ad_tex[cur] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(MB_ADAPTIVE_MAX, 1, 1) toBuffer:w->ad_rb[idx] destinationOffset:0
        destinationBytesPerRow:MB_ADAPTIVE_MAX * 4 destinationBytesPerImage:MB_ADAPTIVE_MAX * 4];
        [bl endEncoding];
      }
      w->ad_rb_cur = idx;
      break;
    }
  }
  if (w->ad_rb_cur >= 0) w->ad_track_mask |= batch_mask;
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = w->ad_tex[nxt];
  rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLRenderCommandEncoder> e = MB_CORE_ENCODER([cb renderCommandEncoderWithDescriptor:rp]);
  [e setRenderPipelineState:adpipe];
  [e setViewport:(MTLViewport){0, 0, (double)MB_ADAPTIVE_MAX, 1.0, 0, 1}];
  [e setFragmentTexture:w->ad_tex[cur] atIndex:1];
  [e setFragmentTexture:((has_dark && w->ad_peak_tex) ? w->ad_peak_tex : stand_tex) atIndex:2];
  for (int i = 0; i < n_upd; i++) {
    if (!items[i].tex) continue;
    [e setFragmentTexture:items[i].tex atIndex:0];
    [e setScissorRect:(MTLScissorRect){(NSUInteger)items[i].p.sid, 0, 1, 1}];
    struct { float map[4]; float uvc[4]; float box[4]; float param[4]; } u;
    memcpy(u.map, items[i].map, sizeof u.map);
    memcpy(u.uvc, items[i].uvc, sizeof u.uvc);
    u.box[0] = items[i].p.cx; u.box[1] = items[i].p.cy; u.box[2] = items[i].p.hx; u.box[3] = items[i].p.hy;
    u.param[0] = (items[i].p.is_dark > 0) ? ((float)items[i].p.is_dark + items[i].p.tint_a) : -items[i].p.tint_a;
    u.param[1] = (float)items[i].p.is_new + (items[i].p.through ? 2.0f : 0.0f) + (items[i].p.is_inverting ? 4.0f : 0.0f);
    u.param[2] = (float)dt;
    u.param[3] = (float)items[i].p.sid;
    [e setFragmentBytes:&u length:sizeof u atIndex:0];
    [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  }
  [e endEncoding];
  w->ad_cur = nxt;
}

static void ad_run_updates(id<MTLCommandBuffer> cb, MBRenderWin *w, const AdPending *pend, int n_upd, double dt) {
  if (!w || n_upd <= 0 || !gtex) return;
  AdBatchItem items[MB_ADAPTIVE_MAX];
  int m = n_upd > MB_ADAPTIVE_MAX ? MB_ADAPTIVE_MAX : n_upd;
  for (int i = 0; i < m; i++) {
    items[i].p = pend[i];
    items[i].tex = gtex;
    memcpy(items[i].map, gu.map, sizeof items[i].map);
    memcpy(items[i].uvc, gu.uvc, sizeof items[i].uvc);
  }
  ad_run_updates_batch(cb, w, items, m, dt);
}

#ifdef MB_REMOTE_UPLOAD
#define MB_FRAME_JOIN IVFrameJoin
#else
#define MB_FRAME_JOIN MBFrameJoin
#endif

// Snapshot passed synchronously to `frame_done` once all command buffers of a frame have completed.
// String pointers are borrowed from the caller's stack or live `MB_FRAME_JOIN` for the duration of the call.
typedef struct {
  int has_ccb;
  int ccb_status;
  int pcb_status;
  int ccb_ok;
  int pcb_ok;
  int ccb_gpu_bad;
  int pcb_gpu_bad;
  double ccb_gpu_sec;
  double pcb_gpu_sec;
  double pcb_gpu_end;
  const char *ccb_err;
  const char *pcb_err;
} MBFrameDone;

// Shared completion state for a frame spanning two Metal command buffers (the canvas buffer `ccb` committed before
// nextDrawable and the presentation buffer `pcb` committed after). Metal only orders GPU execution on a queue, not
// when each buffer's CPU-side status/timestamps become visible in another buffer's completion handler. Each buffer
// writes only its own fields inside its own completion handler and atomically decrements `pending`; the handler that
// transitions `pending` from 1 to 0 runs `ad_done` and `frame_done` once.
@interface MB_FRAME_JOIN : NSObject {
 @public
  atomic_int pending;
  int has_ccb;
  int ccb_status;
  int pcb_status;
  int ccb_ok;
  int pcb_ok;
  int ccb_gpu_bad;
  int pcb_gpu_bad;
  double ccb_gpu_sec;
  double pcb_gpu_sec;
  double pcb_gpu_end;
  NSString *ccb_err;
  NSString *pcb_err;
  void (^ad_done)(int all_ok);
  void (^frame_done)(const MBFrameDone *d);
}
@end
@implementation MB_FRAME_JOIN
@end

static inline MB_FRAME_JOIN *mb_frame_join_new(void) {
  MB_FRAME_JOIN *j = [MB_FRAME_JOIN new];
  atomic_init(&j->pending, 2);
  j->has_ccb = 1;
  j->ccb_status = -1;
  j->pcb_status = -1;
  return j;
}

static inline void mb_frame_join_step(MB_FRAME_JOIN *j) {
  if (atomic_fetch_sub_explicit(&j->pending, 1, memory_order_acq_rel) != 1) return;
  int all_ok = j->pcb_ok && (!j->has_ccb || j->ccb_ok);
  void (^ad_done)(int) = j->ad_done;
  void (^frame_done)(const MBFrameDone *) = j->frame_done;
  j->ad_done = nil;
  j->frame_done = nil;
  if (ad_done) ad_done(all_ok);
  if (frame_done) {
    MBFrameDone out = {
        .has_ccb = j->has_ccb,
        .ccb_status = j->ccb_status,
        .pcb_status = j->pcb_status,
        .ccb_ok = j->ccb_ok,
        .pcb_ok = j->pcb_ok,
        .ccb_gpu_bad = j->ccb_gpu_bad,
        .pcb_gpu_bad = j->pcb_gpu_bad,
        .ccb_gpu_sec = j->ccb_gpu_sec,
        .pcb_gpu_sec = j->pcb_gpu_sec,
        .pcb_gpu_end = j->pcb_gpu_end,
        .ccb_err = j->ccb_err ? j->ccb_err.UTF8String : NULL,
        .pcb_err = j->pcb_err ? j->pcb_err.UTF8String : NULL,
    };
    frame_done(&out);
  }
}

static inline void mb_frame_join_record_ccb(MB_FRAME_JOIN *j, int status, NSString *err, double gpu_sec, int gpu_bad) {
  j->ccb_status = status;
  j->ccb_ok = (status == MTLCommandBufferStatusCompleted);
  j->ccb_err = err;
  j->ccb_gpu_sec = gpu_sec;
  j->ccb_gpu_bad = gpu_bad;
  mb_frame_join_step(j);
}

static inline void mb_frame_join_record_pcb(MB_FRAME_JOIN *j, int status, NSString *err, double gpu_sec, int gpu_bad,
                                            double gpu_end) {
  j->pcb_status = status;
  j->pcb_ok = (status == MTLCommandBufferStatusCompleted);
  j->pcb_err = err;
  j->pcb_gpu_sec = gpu_sec;
  j->pcb_gpu_bad = gpu_bad;
  j->pcb_gpu_end = gpu_end;
  mb_frame_join_step(j);
}

// The frame's adaptive state read back where an update of it was asked to be (ad_run_updates_batch), its slots' after
// set beside before in the buffer and compared once `cb` (and, when `join` is non-nil, the paired canvas command buffer
// tracked by `join`) completes: a slot whose 16-bit state and latch are as they were has settled as of `serial`
// (ad_conv, its settling ended at its next update or the frame's end). Nothing waits for it; the ring's buffer is the
// handler's till it is done.
#ifdef MB_RENDER_TEST_HOOKS
static _Atomic int ad_rb_test_hold;
static _Atomic uint32_t ad_rb_test_held_mask;
static _Atomic uint64_t ad_rb_test_held_serial;
static _Atomic int ad_rb_test_starts;
#endif

static void ad_rb_finish(id<MTLCommandBuffer> cb, MB_FRAME_JOIN *join, MBRenderWin *w, uint64_t serial) {
  if (!w || w->ad_rb_cur < 0) return;
  int idx = w->ad_rb_cur;
  uint32_t mask = w->ad_track_mask;
  // (the handler's: the ring slot as its token says, the slots' serials, never `*w`, which a window let go of resets)
  atomic_uint *busy = ad_rb_busy_slot(w, idx);
  unsigned tok = w->ad_rb_cur_tok;
  _Atomic uint64_t *conv = ad_conv(w);
  w->ad_rb_cur = -1;
  w->ad_rb_cur_tok = 0;
  w->ad_track_mask = 0;
  BOOL shared_tex = ad_rb_uses_shared_tex();
  id<MTLTexture> rb_tex = shared_tex ? w->ad_rb_tex[idx] : nil;
  id<MTLBuffer> rb = shared_tex ? nil : w->ad_rb[idx];
  // Extract the shared MTLBuffer CPU pointer on the encoding thread so ad_done sends zero ObjC/Metal messages on
  // the buffer path (important on iOS Simulator where addCompletedHandler: runs on a serial XPC reply queue).
  const uint8_t *rb_ptr = (!rb_tex && rb) ? (const uint8_t *)rb.contents : NULL;
  if (!cb || !mask || (!rb_tex && !rb_ptr) || !w->ad_tex[w->ad_cur]) {
    ad_rb_give(busy, tok);
    return;
  }
#ifdef MB_RENDER_TEST_HOOKS
  atomic_fetch_add(&ad_rb_test_starts, 1);
#endif
  if (rb_tex) {
    copy_rect_render(cb, w->ad_tex[w->ad_cur], 0, 0, MB_ADAPTIVE_MAX, 1, rb_tex, 0, 1, NO, NO);
  } else {
    id<MTLBlitCommandEncoder> bl = MB_CORE_ENCODER([cb blitCommandEncoder]);
    [bl copyFromTexture:w->ad_tex[w->ad_cur] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(MB_ADAPTIVE_MAX, 1, 1) toBuffer:rb destinationOffset:MB_ADAPTIVE_MAX * 4
    destinationBytesPerRow:MB_ADAPTIVE_MAX * 4 destinationBytesPerImage:MB_ADAPTIVE_MAX * 4];
    [bl endEncoding];
  }
  w->ad_rb_i = (idx + 1) % MB_AD_RB_N;
  int wid = (int)(w - render_wins);
  unsigned epoch = (wid >= 0 && wid < MB_WINS) ? atomic_load(&win_ad_rb_epoch[wid]) : 0;
  void (^ad_done)(int) = ^(int all_ok) {
#ifdef MB_RENDER_TEST_HOOKS
    atomic_fetch_add(&ad_rb_test_in_done, 1);
#endif
    if (all_ok && wid >= 0 && wid < MB_WINS && atomic_load(&win_ad_rb_epoch[wid]) == epoch) {
      uint8_t rows[MB_ADAPTIVE_MAX * 4 * 2];
      const uint8_t *prev = NULL;
      const uint8_t *next = NULL;
      if (rb_tex) {
        [rb_tex getBytes:rows
             bytesPerRow:MB_ADAPTIVE_MAX * 4
              fromRegion:MTLRegionMake2D(0, 0, MB_ADAPTIVE_MAX, 2)
             mipmapLevel:0];
        prev = rows;
        next = rows + MB_ADAPTIVE_MAX * 4;
      } else if (rb_ptr) {
        // Keep a strong reference to `rb` until the read finishes so `rb_ptr` stays valid.
        (void)rb;
        prev = rb_ptr;
        next = rb_ptr + MB_ADAPTIVE_MAX * 4;
      }
      if (prev && next) {
        uint32_t conv_m = 0;
        for (int s = 0; s < MB_ADAPTIVE_MAX; s++) {
          if (!(mask & (1u << s))) continue;
          int pt = prev[s * 4 + 0] * 256 + prev[s * 4 + 1], nt = next[s * 4 + 0] * 256 + next[s * 4 + 1];
          if (abs(nt - pt) > 1 || prev[s * 4 + 2] != next[s * 4 + 2]) continue;
          conv_m |= (1u << s);
        }
#ifdef MB_RENDER_TEST_HOOKS
        if (conv_m && atomic_load(&ad_rb_test_hold)) {
          atomic_fetch_or(&ad_rb_test_held_mask, conv_m);
          uint64_t hs = atomic_load(&ad_rb_test_held_serial);
          while (hs < serial && !atomic_compare_exchange_weak(&ad_rb_test_held_serial, &hs, serial)) {
          }
          conv_m = 0;
        }
#endif
        for (int s = 0; s < MB_ADAPTIVE_MAX; s++) {
          if (!(conv_m & (1u << s))) continue;
          uint64_t was = atomic_load_explicit(&conv[s], memory_order_relaxed);
          while (was < serial &&
                 !atomic_compare_exchange_weak_explicit(&conv[s], &was, serial, memory_order_release,
                                                        memory_order_relaxed)) {
          }
        }
      }
    }
#ifdef MB_RENDER_TEST_HOOKS
    atomic_fetch_sub(&ad_rb_test_in_done, 1);
#endif
    ad_rb_give(busy, tok);
  };
  if (join) {
    join->ad_done = ad_done;
  } else {
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
      ad_done(done.status == MTLCommandBufferStatusCompleted);
    }];
  }
}

static double ad_next_dt(MBRenderWin *w) {
  if (ad_fixed_dt > 0.0) return ad_fixed_dt;
  double now = CACurrentMediaTime();
  double dt = (w && w->ad_last_time > 0.0) ? (now - w->ad_last_time) : (1.0 / 60.0);
  if (w) w->ad_last_time = now;
  if (dt < 0.0) dt = 0.0;
  if (dt > 0.1) dt = 0.1;
  return dt;
}

static void ensure_veil_tex(MBRenderWin *w) {
  if (!w || (w->veil_tex[0] && w->veil_tex[1])) return;
  for (int i = 0; i < 2; i++) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:MB_VEIL_MAX
                                                                                 height:1
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    w->veil_tex[i] = mb_new_tex(td);
    if (!w->veil_tex[i]) {
      w->veil_tex[0] = w->veil_tex[1] = nil;
      return;
    }
    // (no state till a slot's pass: a = 0)
    uint8_t zero[MB_VEIL_MAX * 4] = {0};
    [w->veil_tex[i] replaceRegion:MTLRegionMake2D(0, 0, MB_VEIL_MAX, 1) mipmapLevel:0 withBytes:zero
                      bytesPerRow:MB_VEIL_MAX * 4];
  }
  w->veil_cur = 0;
}

// (each bare word's whose (slot 6, above 0) given its slot in its place, -(slot + 1), a slot new taking
// its state at once in its first pass; what is in it of a window's frame at another moment the same)
// The bare words of `f` each given its slot in `w` where it has one, read only (a picture of the frame shown drawn with
// the window's state: mb_host_layer_render): none made, none marked seen.
static inline void veil_find(MBRenderWin *w, float *f, int32_t count) {
  if (!w) return;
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
}

static void veil_assign(MBRenderWin *w, float *f, int32_t count, uint64_t serial) {
  if (!w || !veilpipe) return;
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
  if (any) ensure_veil_tex(w);
  int active = 0;
  for (int k = 0; k < MB_VEIL_MAX; k++) {
    if (w->veil_slots[k].who != 0.0f) { active = 1; break; }
  }
  w->veil_any_active = active;
}

// (how many bare words after the glass run [.., end) of capture `tid` (till the next glass) want their state eased now)
static int veil_wanted(MBRenderWin *w, const float *f, int32_t end, int32_t count, float tid, uint64_t serial,
                       const int *donor_of) {
  if (!w || !w->veil_tex[0] || !veilpipe) return 0;
  int n = 0, past = 0;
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
    if (sl >= 0 && sl < MB_VEIL_MAX && w->veil_slots[sl].updated_serial != serial) n++;
  }
  return n;
}

// (a group's bare words' state eased through its capture: veil_run_updates_items)
typedef struct {
  int32_t end;
  float tid;
  int rebl;
  __unsafe_unretained id<MTLTexture> tex;
  GU g;
} MBVeilItem;
// The state of the bare words that come after each of `n` glass runs (the run [.., end) of capture `tid`), seen through
// that run's capture (its texture, as its gu places it), eased by dt, each once a frame, in one pass (no render pass
// open on cb): each word's texel read from the state before the pass and written once, so the runs' words are the
// same eased together as each run's apart; their frames asked for while what is behind them moved lately (`rebl`) or
// they are new.
static void veil_run_updates_items(id<MTLCommandBuffer> cb, MBRenderWin *w, const float *f, int32_t count,
                                   const MBVeilItem *items, int n, double dt, uint64_t serial, const int *donor_of) {
  if (!w || !veilpipe) return;
  int any = 0;
  for (int it = 0; it < n && !any; it++)
    if (items[it].tex && veil_wanted(w, f, items[it].end, count, items[it].tid, serial, donor_of)) any = 1;
  if (!any) return;
  if (!w->veil_tex[0] || !w->veil_tex[1]) {
    encode_degraded = 1;
    return;
  }
  int cur = w->veil_cur, nxt = 1 - cur;
  copy_rect_render(cb, w->veil_tex[cur], 0, 0, MB_VEIL_MAX, 1, w->veil_tex[nxt], 0, 0, NO, YES);
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = w->veil_tex[nxt];
  rp.colorAttachments[0].loadAction = MTLLoadActionLoad;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLRenderCommandEncoder> e = MB_CORE_ENCODER([cb renderCommandEncoderWithDescriptor:rp]);
  [e setRenderPipelineState:veilpipe];
  [e setViewport:(MTLViewport){0, 0, (double)MB_VEIL_MAX, 1.0, 0, 1}];
  [e setFragmentTexture:w->veil_tex[cur] atIndex:1];
  for (int it = 0; it < n; it++) {
    if (!items[it].tex) continue;
    float tid = items[it].tid;
    int past = 0, bound = 0;
    for (int32_t i = items[it].end; i < count; i++) {
      const float *b = f + (size_t)i * MB_INST;
      int bk = (int)(b[5] + 0.5f);
      float btid = mb_inst_tid(b);
      if ((bk == 5 || bk == 6) && btid < 0.0f && btid != tid) {
        if (!donor_of) break;
        past = 1;
        continue;
      }
      if (bk != 7 || b[23] >= 0.0f || b[6] >= 0.0f) continue;
      int served = donor_of ? donor_of[i] : 0;
      if (past ? served != (int)tid : served < 0) continue;
      int sl = (int)(-b[6] + 0.5f) - 1;
      if (sl < 0 || sl >= MB_VEIL_MAX) continue;
      MBVeilSlot *v = &w->veil_slots[sl];
      if (v->updated_serial == serial) continue;
      if (!bound) {
        [e setFragmentTexture:items[it].tex atIndex:0];
        [e setFragmentBytes:&items[it].g length:sizeof items[it].g atIndex:1];
        bound = 1;
      }
      float cx, cy, hx, hy;
      mb_bare_text_boxf(b, &cx, &cy, &hx, &hy);
      struct { float box[4]; float ink[4]; float param[4]; } u = {
        {cx, cy, hx, hy}, {b[8], b[9], b[10], 1.0f}, {v->is_new ? 1.0f : 0.0f, (float)dt, (float)sl, (float)MB_VEIL_TAU}};
      [e setScissorRect:(MTLScissorRect){(NSUInteger)sl, 0, 1, 1}];
      [e setFragmentBytes:&u length:sizeof u atIndex:0];
      [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
      if (v->is_new) v->settle_left = 0.0;
      else if (items[it].rebl) v->settle_left = MB_VEIL_SETTLE_SEC;
      else v->settle_left = v->settle_left > dt ? v->settle_left - dt : 0.0;
      v->is_new = 0;
      v->updated_serial = serial;
      v->cx = cx; v->cy = cy; v->hx = hx; v->hy = hy;
    }
  }
  [e endEncoding];
  w->veil_cur = nxt;
}

static void veil_run_updates(id<MTLCommandBuffer> cb, MBRenderWin *w, const float *f, int32_t end, int32_t count,
                             float tid, int backdrop_changed, double dt, uint64_t serial, const int *donor_of) {
  if (!gtex) return;
  MBVeilItem it = {end, tid, backdrop_changed, gtex, gu};
  veil_run_updates_items(cb, w, f, count, &it, 1, dt, serial, donor_of);
}

// (a pass's encoder given the bare words' state, its vertex texture 5: the clear stand-in where there is none)
static void bind_veil(id<MTLRenderCommandEncoder> enc) {
  id<MTLTexture> vt = (at_win && at_win->veil_tex[at_win->veil_cur]) ? at_win->veil_tex[at_win->veil_cur] : stand_tex;
  [enc setVertexTexture:vt atIndex:5];
}

static void ad_finalize_frame(MBRenderWin *w, int whole_frame, uint64_t serial) {
  if (!w) return;
  int settling = 0, has_ad = 0;
  MBDirty sd = {0};
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    MBAdSlot *s = &w->ad_slots[i];
    if (!s->active) continue;
    if (whole_frame && s->seen_serial != serial) {
      s->active = 0;
      s->settle_left = 0.0;
      continue;
    }
    has_ad = 1;
    if (s->settle_left > 0.0 && atomic_load_explicit(&ad_conv(w)[i], memory_order_acquire) >= s->settle_serial)
      s->settle_left = 0.0;
    if (s->settle_left > 0.0) {
      settling = 1;
      dirty_add(&sd, s->cx - s->hx - 4.0, s->cy - s->hy - 4.0, s->hx * 2.0 + 8.0, s->hy * 2.0 + 8.0);
    }
  }
  int veil_active = 0;
  for (int k = 0; k < MB_VEIL_MAX; k++) {
    MBVeilSlot *v = &w->veil_slots[k];
    if (v->who == 0.0f) continue;
    if (whole_frame && v->seen_serial != serial) {
      memset(v, 0, sizeof *v);
      continue;
    }
    veil_active = 1;
    // (bare words alone keep the window's frames asked for as glass does: mb_render_adaptive_settling_of)
    has_ad = 1;
    // (bare adaptive words easing: their own box)
    if (v->settle_left > 0.0) {
      settling = 1;
      dirty_add(&sd, v->cx - v->hx - 2.0, v->cy - v->hy - 2.0, v->hx * 2.0 + 4.0, v->hy * 2.0 + 4.0);
    }
  }
  w->veil_any_active = veil_active;
  sd.glass_closure = settling;
  os_unfair_lock_lock(&present_mu);
  w->ad_settle_dirty = sd;
  os_unfair_lock_unlock(&present_mu);
  atomic_store(&w->ad_settling, settling);
  atomic_store(&w->ad_has_adaptive, has_ad);
}

// Whether nothing of window w's glass is settling any more, its adaptive slots' state read back as left as it was since
// their settling began (ad_conv) and its bare words' eased: their settling ended (present_q's, as the slots are).
static int ad_settled(MBRenderWin *w) {
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    MBAdSlot *s = &w->ad_slots[i];
    if (!s->active || s->settle_left <= 0.0) continue;
    if (atomic_load_explicit(&ad_conv(w)[i], memory_order_acquire) < s->settle_serial) return 0;
  }
  for (int k = 0; k < MB_VEIL_MAX; k++)
    if (w->veil_slots[k].who != 0.0f && w->veil_slots[k].settle_left > 0.0) return 0;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++)
    if (w->ad_slots[i].active) w->ad_slots[i].settle_left = 0.0;
  return 1;
}

static void slots_invalidate(void) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) slots[i].valid = 0;
  kept_ok = 0;
}

static int slot_uses_tid(const GlassSlot *s, int32_t target_tid) {
  if (!s->valid || !s->under || s->picked <= 0) return 0;
  float target = (float)target_tid;
  for (int32_t p = 0; p < s->picked; p++) {
    if (mb_inst_tid(s->under + (size_t)p * MB_INST) == target) return 1;
  }
  return 0;
}

static void slots_invalidate_layer(int32_t layer_id) {
  int32_t target_tid = MB_LAYER_TEX + layer_id;
  int any = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    if (slot_uses_tid(&slots[i], target_tid)) {
      slots[i].valid = 0;
      any = 1;
    }
  }
  if (any) kept_ok = 0;
}

static inline void slots_drop_textures(void) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    slot_bt[i] = nil;
    slots[i].tid = 0;
  }
}

static void glass_free_shared(void) {
  for (int j = 0; j < 4; j++) lv[j] = nil;
  ltmp = nil;
  gtex = nil;
  for (int j = 0; j < MB_BLUR_LAYERS; j++) bl_tex[j] = nil;
  bl_w = bl_h = 0;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    slot_bt[i] = nil;
    slots[i].tid = 0;
    free(slots[i].under);
    slots[i].under = NULL;
    slots[i].under_cap = slots[i].under_n = 0;
  }
  lv_w = lv_h = 0;
  slots_invalidate();
}

static inline void glass_forget(void) {
  slots_invalidate();
  ad_forget(rw);
  if (at_win && at_win != rw) ad_forget(at_win);
}

// Whether instance i (its run of glass starting at `run`) draws anything in g (x0, y0, x1, y1, points): its quad as
// the vertex shader makes it (vmain: grown round its rect, liquid glass over its group's bounds, rotated when turned).
static int reaches(const float *f, int32_t i, int32_t run, const float g[4]) {
  const float *b = f + (size_t)i * MB_INST;
  int kind = (int)(b[5] + 0.5f);
  if (b[32] != 0.0f && kind == 6 && (b[23] > 0.0f || f[(size_t)run * MB_INST + 23] > 0.0f)) return 1;
  float e = (kind == 2 || kind == 14 || kind == 15) ? (fabsf(b[7]) * 3.0f + (kind == 2 && b[20] <= -2.5f ? 14.0f : 2.0f)) : 1.0f;
  // (liquid: its group's bounds, each shape and the first's reach round it, 2 more: grab_of; bubble tails: +9pt; popover arrows: +14pt)
  int tail_05 = (kind == 0 || kind == 5) && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f;
  if (kind == 6) e = fmaxf(fmaxf(b[23], f[(size_t)run * MB_INST + 23]), 0.0f) + ((b[23] <= -2.5f) ? 14.0f : ((b[23] < -0.5f) ? 9.0f : 2.0f));
  else if (tail_05) e = (b[23] <= -2.5f) ? 14.0f : 9.0f;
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

// What the capture of the run at start is of (under_now): exact spatial dependency closure of every instance before
// start whose pixels (directly, or transitively through an earlier glass capture or adaptive ink sample) reach into
// the capture's rectangle, plus the frame's referenced shapes' pieces (from `pieces` on). 0 when a stream or a native
// view's hole is among them.
static const int *active_donor_of(void);
// (a layer's number, the renderer's, of its newest write that did not wait for the presenting queue: a 3D pass's or a
// captured surface's, above every number before, so of two frames over the same instances the newest number among their
// layers is the same only where none of them was written so between. The other writes, a 2D picture, an upload, a shader,
// a mesh batch, take none: they drain the queue and let go of the slots over the layer themselves,
// slots_invalidate_layer)
#ifdef MB_FRAME_TEX_TABLE
static uint64_t tex_rev_of(int tid);
#else
static uint64_t tex_rev_of(int tid) {
  (void)tid;
  return 0;
}
#endif
static int under_take(const float *f, int32_t start, int32_t count, int32_t pieces, const Grab *m, int tw, int th) {
  float sc = (float)at_scale;
  float dep[4] = {(float)m->px0 / sc, (float)m->py0 / sc, (float)(m->px0 + m->w) / sc,
                  (float)(m->py0 + m->h) / sc};
  const int *donor_of = active_donor_of();
  float seen_tids[32];
  int seen_n = 0;
  int converged = 0;
  for (int pass = 0; pass < 32; pass++) {
    int grew = 0;
    int fwd = (pass & 1) != 0;
    for (int32_t i = fwd ? 0 : start - 1; fwd ? (i < start) : (i >= 0); i += fwd ? 1 : -1) {
      const float *bi = f + (size_t)i * MB_INST;
      int k = (int)(bi[5] + 0.5f);
      // Kinds 0–3 can be under the glass, but never widen its dependencies.
      if (k < 4) continue;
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
      float tid = mb_inst_tid_f(k, bi[20]);
      int is_glass = tid < 0.0f;
      int is_ad = k == 7 || ((k == 10 || k == 11 || k == 18) && bi[23] > 0.0f);
      if (!is_glass && !is_ad) continue;
      int32_t run = i;
      if (is_glass) {
        while (run > 0 && matches_capture(f + (size_t)(run - 1) * MB_INST, tid)) run--;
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
          if (matches_capture(f + (size_t)j * MB_INST, tid)) { first_i = j; break; }
        }
        int32_t run_end = first_i + 1;
        while (run_end < count && matches_capture(f + (size_t)run_end * MB_INST, tid)) {
          int ek = (int)(f[(size_t)run_end * MB_INST + 5] + 0.5f);
          if (ek == 8 || ek == 14 || ek == 15) break;
          run_end++;
        }
        Grab gm;
        if (grab_of_with_donors(&gm, f, first_i, run_end, count, tw, th, donor_of)) {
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
  size_t base_need = (size_t)start * MB_INST;
  if (under_now_cap < base_need) {
    under_now_cap = base_need;
    under_now = realloc(under_now, under_now_cap * sizeof(float));
  }
  int in_blur = 0, blur_hit = 0;
  size_t off = 0;
  uint64_t rev = 0;
  MBGlassCopies copies = {0};
  int32_t picked = 0, run = 0;
  float prev_tid = 0.0f;
  for (int32_t i = 0; i < start; i++) {
    const float *bi = f + (size_t)i * MB_INST;
    int k = (int)(bi[5] + 0.5f);
    float tid = mb_inst_tid_f(k, bi[20]);
    if (tid != prev_tid) run = i;
    prev_tid = tid;
    mb_glass_copy_step(&copies, k, tid, picked);
    if (k == 8) {
      int32_t cn = (int32_t)(bi[12] + 0.5f);
      if (cn < 0) cn = 0;
      if (i + 1 + cn > start) cn = start - i - 1;
      if (blur_hit || reaches(f, i, run, dep)) {
        for (int32_t j = i; j <= i + cn; j++) {
          const float *bj = f + (size_t)j * MB_INST;
          int32_t jtid = (int32_t)mb_inst_tid(bj);
          if (jtid > MB_LAYER_TEX) {
            if (!tex_of(jtid)) return 0;
            rev = MAX(rev, tex_rev_of(jtid));
          } else if (jtid > MB_STREAM_TEX) return 0;
          memcpy(under_now + off, bj, MB_INST * sizeof(float));
          off += MB_INST;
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
      if (!tex_of(itid)) return 0;
      rev = MAX(rev, tex_rev_of(itid));
    } else if (itid > MB_STREAM_TEX) return 0;
    memcpy(under_now + off, bi, MB_INST * sizeof(float));
    off += MB_INST;
    picked++;
  }
  (void)pieces;
  under_now_n = off;
  under_rev = rev;
  under_whole = 0;
  under_picked = picked;
  under_copies = copies.said;
  return 1;
}

// Whose a blur made or looked for now is: the window drawn (a layer's or a picture's, drawn on the main thread: the one
// in place), as it was opened. A window shows only the blurs its own frames made, so one whose commands failed is never
// another window's, which would hear nothing of it.
static uint64_t slot_owner(void) {
  const MBRenderWin *w = at_win ? at_win : rw;
  if (!w) return UINT64_MAX;
  ptrdiff_t wid = w - render_wins;
  return (uint64_t)atomic_load_explicit(&win_forget_epoch[wid], memory_order_relaxed) << 8 | (uint64_t)wid;
}

// This window's slot whose blur is of what the capture now is (under_now), or -1. One of the same instances over an
// older picture of their layers (rev) is let go of: no frame made after shows it.
static int slot_same(const Grab *m, const double key[7]) {
  int cur_p3 = at_gamut_p3 ? 1 : 0;
  uint64_t owner = slot_owner();
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    GlassSlot *s = &slots[i];
    if (s->valid && s->owner == owner && s->gamut_p3 == cur_p3 && s->under_n == under_now_n && s->whole == under_whole &&
        s->picked == under_picked && s->copies == under_copies && memcmp(&s->grab, m, sizeof *m) == 0 &&
        memcmp(s->key, key, sizeof s->key) == 0 &&
        memcmp(s->under, under_now, under_now_n * sizeof(float)) == 0) {
      if (s->rev == under_rev) return i;
      if (s->rev < under_rev) s->valid = 0;
    }
  }
  return -1;
}

// Donors (pure progressive frosted glass, a scroll edge's): bare adaptive words drawn after a liquid capsule whose own
// capture they would otherwise widen to their whole box (grab_of_with_donors) take what is behind them from the capture
// of a donor drawn before that capsule, wholly unoccluded since, whose visible box holds both their rect and the box
// they sample (compute_donor_plan, once a frame: donor_of[i] the donor's capture id, 0 none); its slot kept pinned while
// they draw (donor_slot_mask) so captures after it do not take it.
#define MB_MAX_DONORS 16

typedef struct {
  int32_t idx;
  int tid;
  float vx0, vy0, vx1, vy1;
} MBDonorCand;

typedef struct {
  int tid;
  int slot_idx;
  __unsafe_unretained id<MTLTexture> tex;
  float map[4];
  float uvc[4];
} MBDonorLive;

static int *donor_of_buf;
static size_t donor_of_cap;
static int donor_elig_tids[MB_MAX_DONORS];
static int donor_elig_n;
static int donor_delegated_count;
static int donor_plan_ready;
static int donor_plan_ok;
static int donor_force_off;
static int donor_occ_scans;
static uint32_t donor_slot_mask;
static MBGlassDamagePins damage_pins;
// (the slots of captures made ahead of where the frame is drawn (encode's lookahead) or found kept for glass further on,
// kept till the frame is drawn to them: no capture made between takes them)
static uint32_t lookahead_slot_mask;

static const int *active_donor_of(void) {
  return (donor_plan_ok && donor_delegated_count > 0) ? donor_of_buf : NULL;
}

static int is_donor_elig_tid(int tid) {
  for (int i = 0; i < donor_elig_n; i++) {
    if (donor_elig_tids[i] == tid) return 1;
  }
  return 0;
}

static int compute_donor_plan(const float *f, int32_t count, float vp_w, float vp_h, float sc) {
  donor_plan_ok = 0;
  donor_elig_n = 0;
  donor_delegated_count = 0;
  donor_occ_scans = 0;
  if (count <= 0 || !f) return 0;
  if ((size_t)count > donor_of_cap) {
    int *nb = (int *)realloc(donor_of_buf, (size_t)count * sizeof(int));
    if (!nb) return 0;
    donor_of_buf = nb;
    donor_of_cap = (size_t)count;
  }
  if (!donor_of_buf) return 0;
  memset(donor_of_buf, 0, (size_t)count * sizeof(int));
  if (donor_force_off) return 0;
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
  MBDonorCand elig[MB_MAX_DONORS];
  int n_elig = 0;
  // Cache exact occlusion results per (donor idx, glass start, occ_sr): bare adaptive text glyphs share one box.
  struct {
    int32_t d_idx;
    int32_t glass_start;
    float occ_sr[4];
    int occluded;
  } occ_cache[16];
  int occ_cache_n = 0, occ_cache_next = 0;
  int32_t cur_glass_start = -1;
  int cur_glass_kind = 0, cur_glass_tid = 0;
  float cur_glass_margin = 0.0f;
  float pad = 1.0f / (sc > 0.0f ? sc : 1.0f);
  for (int32_t i = 0; i < count; ) {
    const float *p = f + (size_t)i * MB_INST;
    int kind = (int)(p[5] + 0.5f);
    if (kind == 8) {
      int32_t child_n = (int32_t)(p[12] + 0.5f);
      if (child_n < 0) child_n = 0;
      if (i + 1 + child_n > count) child_n = count - i - 1;
      i += 1 + child_n;
      continue;
    }
    int tid = (int)mb_inst_tid(p);
    if (tid < 0 && kind == 5 && p[22] < -0.5f && n_elig < MB_MAX_DONORS &&
        p[11] <= 0.001f && p[15] >= 0.999f && fabsf(p[6] - 1.0f) <= 0.001f &&
        p[12] == 0.0f && p[13] == 0.0f && p[14] == 0.0f && p[32] == 0.0f &&
        p[24] == 0.0f && p[25] == 0.0f && p[26] == 0.0f && p[27] == 0.0f &&
        p[44] == 0.0f && p[45] == 0.0f && p[46] == 0.0f && p[47] == 0.0f &&
        p[4] == 0.0f && p[36] == 0.0f && p[37] == 0.0f && p[38] == 0.0f && p[39] == 0.0f) {
      float vx0 = fmaxf(p[0], p[16]), vy0 = fmaxf(p[1], p[17]);
      float vx1 = fminf(p[0] + p[2], p[18]), vy1 = fminf(p[1] + p[3], p[19]);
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
          donor_elig_tids[n_elig] = tid;
          n_elig++;
        }
      }
    }
    if ((kind == 5 || kind == 6) && tid < 0) {
      float g_margin = 0.0f;
      if (kind == 6) {
        float raw_blur = p[7] < 0.0f ? 0.0f : fabsf(p[7]);
        int is_clear_liq = (p[7] >= -0.001f && p[7] <= 0.1f && p[11] < 0.12f);
        float blur = (is_clear_liq && p[11] > 0.01f && raw_blur < 0.1f) ? 1.2f : raw_blur;
        float clear_rs = (fabsf(p[7]) < 0.01f && p[11] > 0.005f && p[11] < 0.31f) ? 2.20f : 1.0f;
        g_margin = 3.0f * blur + p[21] * clear_rs * (1.0f + fabsf(p[22])) + fmaxf(p[23], 0.0f) + 2.0f;
      }
      if (tid != cur_glass_tid) {
        cur_glass_start = i;
        cur_glass_kind = kind;
        cur_glass_tid = tid;
        cur_glass_margin = g_margin;
      } else if (kind == 6 && g_margin > cur_glass_margin) {
        cur_glass_margin = g_margin;
      }
    } else if ((kind == 2 || kind == 7 || kind == 10 || kind == 11 || kind == 18) && p[23] < 0.0f && p[32] == 0.0f &&
               cur_glass_kind == 6 && n_elig > 0) {
      float dr[4] = {fmaxf(p[0], 0.0f), fmaxf(p[1], 0.0f),
                     fminf(p[0] + p[2], vp_w), fminf(p[1] + p[3], vp_h)};
      if (dr[2] > dr[0] && dr[3] > dr[1]) {
        float cx, cy, hx, hy;
        if (kind == 2 || kind == 7) {
          mb_bare_text_boxf(p, &cx, &cy, &hx, &hy);
        } else if (kind == 10) {
          cx = p[0] + p[2] * 0.5f; cy = p[1] + p[3] * 0.5f;
          hx = hy = fmaxf(-p[23] * 0.5f, 1.0f);
        } else {
          cx = p[0] + p[2] * 0.5f + p[6]; cy = p[1] + p[3] * 0.5f + p[7];
          hx = hy = fmaxf(-p[23] * 0.5f, 1.0f);
        }
        float sr[4] = {fmaxf(cx - 0.76f * hx - pad, 0.0f), fmaxf(cy - 0.60f * hy - pad, 0.0f),
                       fminf(cx + 0.76f * hx + pad, vp_w), fminf(cy + 0.60f * hy + pad, vp_h)};
        if (sr[2] > sr[0] && sr[3] > sr[1]) {
          float req[4] = {fminf(dr[0], sr[0]), fminf(dr[1], sr[1]),
                          fmaxf(dr[2], sr[2]), fmaxf(dr[3], sr[3])};
          float occ_sr[4] = {sr[0] - cur_glass_margin, sr[1] - cur_glass_margin,
                             sr[2] + cur_glass_margin, sr[3] + cur_glass_margin};
          for (int di = n_elig - 1; di >= 0; di--) {
            const MBDonorCand *d = &elig[di];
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
                donor_occ_scans++;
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
                donor_of_buf[i] = d->tid;
                donor_delegated_count++;
              }
              break;
            }
          }
        }
      }
    }
    i++;
  }
  donor_elig_n = n_elig;
  donor_plan_ok = 1;
  return donor_delegated_count;
}

// Slots' textures let go of, the least lately shown first (invalid ones before them), until all of them together are
// under MB_GLASS_CACHE_MAX_BYTES: never `keep_idx`, nor (unless `allow_frame_slots`) one shown in the frame being drawn.
static void slots_evict_budget(int keep_idx, unsigned frame_clock, int allow_frame_slots) {
  while (slots_total_bytes() > MB_GLASS_CACHE_MAX_BYTES) {
    int victim = -1;
    for (int j = 0; j < MB_GLASS_SLOTS; j++) {
      if (j == keep_idx || !slot_bt[j]) continue;
      if ((damage_pins.mask | donor_slot_mask | lookahead_slot_mask) & (1u << j)) continue;
      if (!allow_frame_slots && slots[j].used > frame_clock) continue;
      if (victim < 0 || (!slots[j].valid && slots[victim].valid) ||
          (slots[j].valid == slots[victim].valid && slots[j].used < slots[victim].used)) {
        victim = j;
      }
    }
    if (victim < 0) break;
    slot_bt[victim] = nil;
    slots[victim].valid = 0;
    slots[victim].tid = 0;
  }
}

// The scratch a grab's blur takes made ready (blur_into makes the same calls, in the same order: none of them then does
// anything), so the level it would be left in (grab_blurred) is at hand at its size before the blur is made.
static void blur_ready(const Grab *m, int tw, int th) {
  ensure_levels(m->w, m->h, tw, th);
  int lw[4], lh[4];
  grab_levels(m, lw, lh);
  int k = m->k;
  if (m->dual_scale) {
    ensure_ltmp(lw[k], lh[k]);
  } else if (m->progressive) {
    ensure_ltmp(lw[0], lh[0]);
  } else {
    if (m->contained) ensure_ltmp(lw[0], lh[0]);
    if (m->sg > 0.3f && !(m->contained && k == 0)) ensure_ltmp(lw[k], lh[k]);
  }
}

// The slot least lately shown (not one shown in the frame being drawn, a donor's, or one pinned, `pinned`) given a
// texture the size the blur would have left in a level: the level's own size where the level is close to the grab's,
// else the grab's 64-px-aligned (a slot's texture kept from a capture before where it fits), as slots always took them
// (the level's texture itself, or its region copied out), so what is shown samples a texture of the same size, to the
// byte the same; and the grab blurred straight into it (blur_into): no copy after, no level's texture given away.
// Its index.
static int slot_blur_ex(id<MTLCommandBuffer> cb, id<MTLTexture> target, const Grab *m, unsigned frame_clock,
                        uint32_t pinned, int tid, const BlurFrame *src_blur, int cap_w, int cap_h) {
  blur_ready(m, cap_w, cap_h);
  id<MTLTexture> L = grab_blurred(m);
  if (!L) return -1;
  int lw[4], lh[4];
  grab_levels(m, lw, lh);
  int sk = m->progressive ? 0 : m->k;
  int gw = lw[sk] > 0 ? lw[sk] : 1;
  int gh = lh[sk] > 0 ? lh[sk] : 1;
  int Lw = (int)L.width, Lh = (int)L.height;
  MTLPixelFormat fmt = L.pixelFormat;
  int bw = (gw + 63) & ~63;
  int bh = (gh + 63) & ~63;
  if (bw > Lw) bw = Lw;
  if (bh > Lh) bh = Lh;
  if (bw < 1) bw = 1;
  if (bh < 1) bh = 1;
  size_t L_area = (size_t)Lw * (size_t)Lh;
  size_t b_area = (size_t)bw * (size_t)bh;
  int full_size = (bw >= Lw && bh >= Lh);
  int level_size = full_size || (L_area <= 2 * b_area && glass_tex_bytes(L) <= MB_GLASS_CACHE_MAX_BYTES);
  pinned |= damage_pins.mask | donor_slot_mask;
  int t0 = -1, t1 = -1, t2 = -1, t3 = -1, t4 = -1, fallback = -1;
  int t_same = -1, t_same_any = -1, same_tid_cnt = 0;
  for (int j = 0; j < MB_GLASS_SLOTS; j++) {
    int has_bt = slot_bt[j] != nil;
    if (tid != 0 && slots[j].valid && has_bt && slots[j].tid == tid) same_tid_cnt++;
    // (a donor's slot, the words it serves still to draw this pass, or one pinned: kept)
    if (pinned & (1u << j)) continue;
    if (fallback < 0 || slots[j].used < slots[fallback].used) fallback = j;
    if (slots[j].used > frame_clock) continue;
    int reuse_tex = 0;
    if (level_size) {
      reuse_tex = has_bt && (int)slot_bt[j].width == Lw && (int)slot_bt[j].height == Lh && slot_bt[j].pixelFormat == fmt;
    } else {
      reuse_tex = has_bt && slot_bt[j].pixelFormat == fmt && (int)slot_bt[j].width >= gw &&
                  (int)slot_bt[j].height >= gh && (size_t)slot_bt[j].width * (size_t)slot_bt[j].height <= 2 * b_area;
    }
    if (!slots[j].valid) {
      if (reuse_tex) {
        if (t0 < 0) t0 = j;
      } else if (!has_bt) {
        if (t1 < 0) t1 = j;
      } else {
        if (t3 < 0) t3 = j;
      }
    } else {
      if (reuse_tex) {
        if (t2 < 0 || slots[j].used < slots[t2].used) t2 = j;
        if (tid != 0 && slots[j].tid == tid && (t_same < 0 || slots[j].used < slots[t_same].used)) t_same = j;
      }
      if (tid != 0 && slots[j].tid == tid && (t_same_any < 0 || slots[j].used < slots[t_same_any].used)) t_same_any = j;
    }
    if (t4 < 0 || slots[j].used < slots[t4].used) t4 = j;
  }
  size_t alloc_bytes = level_size ? glass_tex_bytes(L)
                                  : (size_t)bw * (size_t)bh * (fmt == MTLPixelFormatRGBA16Float ? 8u : 4u);
  int over_budget = slots_total_bytes() + alloc_bytes > MB_GLASS_CACHE_MAX_BYTES;
  int i = t0 >= 0 ? t0
        : (same_tid_cnt >= 3 && t_same >= 0) ? t_same
        : (over_budget && t2 >= 0) ? t2
        : (same_tid_cnt >= 3 && t_same_any >= 0) ? t_same_any
        : t1 >= 0 ? t1
        : t2 >= 0 ? t2
        : t3 >= 0 ? t3
        : t4 >= 0 ? t4
        : fallback;
  if (i < 0) {
    // (every slot pinned: unreachable under the lookahead's pin cap, MB_GLASS_SLOTS - MB_MAX_DONORS - 1; a donor's kept)
    for (int j = 0; j < MB_GLASS_SLOTS; j++) {
      if ((damage_pins.mask | donor_slot_mask) & (1u << j)) continue;
      if (i < 0 || slots[j].used < slots[i].used) i = j;
    }
    if (i < 0) i = 0;
  }
  slots[i].valid = 0;
  slots[i].gen = ++slots_gen;
  if (level_size) {
    if (!(slot_bt[i] != nil && (int)slot_bt[i].width == Lw && (int)slot_bt[i].height == Lh &&
          slot_bt[i].pixelFormat == fmt)) {
      slot_bt[i] = level_tex(fmt, Lw, Lh);
    }
  } else if (!(slot_bt[i] != nil && slot_bt[i].pixelFormat == fmt && (int)slot_bt[i].width >= gw &&
               (int)slot_bt[i].height >= gh && (size_t)slot_bt[i].width * (size_t)slot_bt[i].height <= 2 * b_area)) {
    slot_bt[i] = level_tex(fmt, bw, bh);
  }
  if (!slot_bt[i]) {
    slots[i].tid = 0;
    return -1;
  }
  slots[i].tid = tid;
  if (!blur_into_ex(cb, target, m, slot_bt[i], src_blur, cap_w, cap_h)) {
    slots[i].valid = 0;
    slots[i].tid = 0;
    return -1;
  }
  uint32_t was = lookahead_slot_mask;
  lookahead_slot_mask |= pinned;
  slots_evict_budget(i, frame_clock, 0);
  lookahead_slot_mask = was;
  return i;
}

static int slot_blur(id<MTLCommandBuffer> cb, id<MTLTexture> target, const Grab *m, unsigned frame_clock,
                     uint32_t pinned, int tid) {
  return slot_blur_ex(cb, target, m, frame_clock, pinned, tid, NULL,
                      target ? (int)target.width : 0, target ? (int)target.height : 0);
}

static void slot_show(const Grab *m, int i) {
  slots[i].used = ++slots_clock;
  show_blur(m, slot_bt[i]);
}

static void slot_keep(int i, const Grab *m, const double key[7]) {
  GlassSlot *s = &slots[i];
  if (s->under_cap < under_now_n) {
    s->under = realloc(s->under, under_now_n * sizeof(float));
    s->under_cap = under_now_n;
  }
  memcpy(s->under, under_now, under_now_n * sizeof(float));
  s->under_n = under_now_n;
  s->rev = under_rev;
  s->whole = under_whole;
  s->picked = under_picked;
  s->copies = under_copies;
  s->grab = *m;
  memcpy(s->key, key, sizeof s->key);
  s->gamut_p3 = at_gamut_p3 ? 1 : 0;
  s->owner = slot_owner();
  s->valid = 1;
}

// Partial redraw: a window's frame is drawn into a canvas of its own, kept across frames, and
// copied into the drawable; where the app says only some parts of it differ from the frame before
// (@hostapi.render_dirty), only those parts of the canvas are drawn again, a pass each: it loads what the canvas holds,
// cut to the part (the pass's scissor, `sc`, while `sc_on`), the frame's ground drawn over the part first (the
// instance after the frame's, upload's), then every instance (what falls outside is cut away).
// a picture the frame drawn last had none of yet (its texture not made: drawn without it): the next drawn whole, as
// what it shows changes under the same numbers
static int sc_on;
static MTLScissorRect sc;

// The parts of a target tw × th pixels a frame draws, from what was said of them (`d`, a frame nothing was said for
// drawn whole), into `r`: how many (0 none), -1 all of it. `kept`: the target holds the frame before.
static int take_parts(const MBDirty *d, int tw, int th, int kept, MTLScissorRect r[MB_PARTS]) {
  if (!d->told || d->whole || !kept || pictures_missing) return -1;
  int k = 0;
  for (int i = 0; i < d->n; i++) {
    // (whole pixels round it, and one more: the app's part reaches its pixels' antialiasing, not their rounding)
    const double *e = d->r[i];
    if (e[0] * at_scale >= tw || e[1] * at_scale >= th || (e[0] + e[2]) * at_scale <= 0.0 || (e[1] + e[3]) * at_scale <= 0.0) continue;
    int x0 = (int)floor(e[0] * at_scale) - 1, y0 = (int)floor(e[1] * at_scale) - 1;
    int x1 = (int)ceil((e[0] + e[2]) * at_scale) + 1, y1 = (int)ceil((e[1] + e[3]) * at_scale) + 1;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > tw) x1 = tw;
    if (y1 > th) y1 = th;
    if (x1 > x0 && y1 > y0) r[k++] = (MTLScissorRect){(NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0)};
  }
  return k;
}

// Whether a grab's rectangle meets the part drawn (all of it where the frame is drawn whole).
static int grab_in_part(const Grab *m) {
  if (!sc_on) return 1;
  return m->px0 < (int)(sc.x + sc.width) && (int)sc.x < m->px0 + m->w && m->py0 < (int)(sc.y + sc.height) &&
         (int)sc.y < m->py0 + m->h;
}

// Reused per-thread MTLRenderPassDescriptor (main thread vs serial present_q) to avoid per-pass alloc/dealloc.
// Callers MUST clear colorAttachments[0].texture = nil immediately after creating the render command encoder.
static MTLRenderPassDescriptor *mb_reuse_rp(void) {
  static MTLRenderPassDescriptor *rp_main;
  static MTLRenderPassDescriptor *rp_present;
  if (pthread_main_np()) {
    if (!rp_main) rp_main = [MTLRenderPassDescriptor renderPassDescriptor];
    return rp_main;
  }
  if (!rp_present) rp_present = [MTLRenderPassDescriptor renderPassDescriptor];
  return rp_present;
}

#ifdef MB_RENDER_TEST_HOOKS
// (encode_rects' pipelines and fragment textures 1 set, its runs looked over for strips and draw_parts' plans of
// glass damage, counted for the tests)
static atomic_long mb_test_enc_pipe_sets, mb_test_enc_tex1_sets, mb_test_draw_banded_calls, mb_test_glass_damage_scans;
__attribute__((unused)) static void mb_test_enc_counts_reset(void) {
  atomic_store(&mb_test_enc_pipe_sets, 0);
  atomic_store(&mb_test_enc_tex1_sets, 0);
  atomic_store(&mb_test_draw_banded_calls, 0);
  atomic_store(&mb_test_glass_damage_scans, 0);
}
#define MB_TEST_COUNT(c) atomic_fetch_add_explicit(&(c), 1, memory_order_relaxed)
// (set: every pipeline and image slot set as each run comes, every run looked over for strips, every part bound again
// and every damage planned over the frame, as before they were left out: the reference the tests compare against)
static int mb_test_enc_plain;
#define MB_ENC_PLAIN mb_test_enc_plain
#else
#define MB_TEST_COUNT(c) ((void)0)
#define MB_ENC_PLAIN 0
#endif

// A render pass's encoder and what it was last given: its pipeline and fragment texture 1 (the image a run shows),
// each set again only when it changes. Only begin_pass_ex makes one, and it fills this in as it binds them.
typedef struct {
  float vp[2];
  float scale;
  float text_gamma;
  float origin[2];
  float blur_layer;
  float gamut_flags;
} MBPassUniform;

typedef struct {
  id<MTLRenderCommandEncoder> enc;
  id<MTLRenderPipelineState> pipe;
  id<MTLTexture> tex1;
  MBPassUniform u;
} MBEncState;

static inline void enc_pipe(MBEncState *s, id<MTLRenderPipelineState> want) {
  if (want == s->pipe && !MB_ENC_PLAIN) return;
  [s->enc setRenderPipelineState:want];
  s->pipe = want;
  MB_TEST_COUNT(mb_test_enc_pipe_sets);
}

static inline void enc_tex1(MBEncState *s, id<MTLTexture> want) {
  if (want == s->tex1 && !MB_ENC_PLAIN) return;
  [s->enc setFragmentTexture:want atIndex:1];
  s->tex1 = want;
  MB_TEST_COUNT(mb_test_enc_tex1_sets);
}

static inline void enc_gamut(MBEncState *s, float want_gf) {
  if (want_gf == s->u.gamut_flags) return;
  s->u.gamut_flags = want_gf;
  [s->enc setFragmentBytes:&s->u length:sizeof(s->u) atIndex:1];
}

static inline float gamut_flags_for_tex(int tid, int hole) {
  int gf = at_gamut_p3 ? 1 : 0;
  if (!hole && tid > 0) {
    int tp3 = tex_is_p3(tid);
    if (tp3 == 1 && !at_gamut_p3) gf |= 2;
    else if (tp3 == 0 && at_gamut_p3) gf |= 4;
  }
  return (float)gf;
}

// The exponent a dark glyph's partial cover is raised to (fmain, ffast_ui: mb_text_cov), as Skia's mask gamma does
// for dark words on light: its edge pixels a little fuller, none it does not cover; eased to 1 from luma 0.35 to 0.65,
// so light words on dark are drawn with their bare cover. 1 where the cover is smoothed already (INVAR_FONT_SMOOTHING
// set to anything but "0", as apple_text.m's mac_smooths_fonts), and on iOS.
#define MB_TEXT_DARK_GAMMA 0.88f
static inline float mb_text_dark_gamma(void) {
#if TARGET_OS_OSX
  const char *env = invar_getenv("INVAR_FONT_SMOOTHING");
  return env && *env && strcmp(env, "0") != 0 ? 1.0f : MB_TEXT_DARK_GAMMA;
#else
  return 1.0f;
#endif
}

static id<MTLRenderCommandEncoder> begin_pass_ex(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> p,
                                                 id<MTLBuffer> buf, int clear, double r, double g, double b, double alpha,
                                                 float ox, float oy, float vp_w, float vp_h, int use_sc, int vpw, int vph,
                                                 MBEncState *st) {
  MTLRenderPassDescriptor *rp = mb_reuse_rp();
  rp.colorAttachments[0].texture = target;
  rp.colorAttachments[0].loadAction = clear ? MTLLoadActionClear : MTLLoadActionLoad;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  rp.colorAttachments[0].clearColor = MTLClearColorMake(r, g, b, alpha);
  if (vpw > 0 && vph > 0 && vpw <= (int)target.width && vph <= (int)target.height) {
    rp.renderTargetWidth = (NSUInteger)vpw;
    rp.renderTargetHeight = (NSUInteger)vph;
  } else {
    rp.renderTargetWidth = 0;
    rp.renderTargetHeight = 0;
  }
  id<MTLRenderCommandEncoder> enc = MB_CORE_ENCODER([cb renderCommandEncoderWithDescriptor:rp]);
  rp.colorAttachments[0].texture = nil;
  rp.renderTargetWidth = 0;
  rp.renderTargetHeight = 0;
  if (vpw > 0 && vph > 0) {
    [enc setViewport:(MTLViewport){0, 0, (double)vpw, (double)vph, 0, 1}];
    [enc setScissorRect:(MTLScissorRect){0, 0, (NSUInteger)vpw, (NSUInteger)vph}];
  }
  // (text_gamma: dark words' cover's exponent, mb_text_cov; gamut_flags: bit 0 = Display P3 target)
  MBPassUniform u = {
    {vp_w, vp_h}, (float)at_scale, mb_text_dark_gamma(), {ox, oy}, 0.0f, at_gamut_p3 ? 1.0f : 0.0f};
  [enc setRenderPipelineState:p];
  [enc setVertexBuffer:buf offset:0 atIndex:0];
  for (int i = 0; i < MB_BLUR_LAYERS; ++i) if (target == bl_tex[i]) u.blur_layer = 1.0f;
  [enc setVertexBytes:&u length:sizeof(u) atIndex:1];
  [enc setVertexBytes:&gu length:sizeof(gu) atIndex:2];
  [enc setFragmentBuffer:buf offset:0 atIndex:0];
  [enc setFragmentBytes:&u length:sizeof(u) atIndex:1];
  [enc setFragmentBytes:&gu length:sizeof(gu) atIndex:2];
  atlas_ensure();
  [enc setFragmentTexture:atlas atIndex:0];
  // (the image slot given the clear stand-in once a pass: a run of no image of its own, most, sets nothing)
  [enc setFragmentTexture:stand_tex atIndex:1];
  [enc setFragmentTexture:(catlas ?: stand_catlas) atIndex:3];
  [enc setVertexTexture:(gtex ?: stand_tex) atIndex:2];
  [enc setFragmentTexture:(gtex ?: stand_tex) atIndex:2];
  id<MTLTexture> adt = (at_win && at_win->ad_tex[at_win->ad_cur]) ? at_win->ad_tex[at_win->ad_cur] : stand_tex;
  [enc setVertexTexture:adt atIndex:4];
  [enc setFragmentTexture:adt atIndex:4];
  bind_veil(enc);
  if (use_sc && sc_on) [enc setScissorRect:sc];
  st->enc = enc;
  st->pipe = p;
  st->tex1 = stand_tex;
  st->u = u;
  return enc;
}

static id<MTLRenderCommandEncoder> begin_pass(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> p,
                                              id<MTLBuffer> buf, int clear, double r, double g, double b, double alpha,
                                              MBEncState *st) {
  return begin_pass_ex(cb, target, p, buf, clear, r, g, b, alpha, 0.0f, 0.0f, (float)at_w, (float)at_h, 1, 0, 0, st);
}

static id<MTLRenderCommandEncoder> begin_cur_pass(id<MTLCommandBuffer> cb, id<MTLTexture> target,
                                                  id<MTLRenderPipelineState> p, id<MTLBuffer> buf,
                                                  const BlurFrame *bstack, int bdepth,
                                                  int clear, double r, double g, double b, double alpha,
                                                  MBEncState *st) {
  int bi = active_blur_index(bstack, bdepth);
  if (bi < 0) return begin_pass(cb, target, p, buf, clear, r, g, b, alpha, st);
  BlurFrame F = bstack[bi];
  int rt_w = (F.px0 - F.ox_px) + F.w;
  int rt_h = (F.py0 - F.oy_px) + F.h;
#ifdef MB_RENDER_TEST_HOOKS
  if (mb_test_blur_layer_full_window) {
    rt_w = (int)target.width;
    rt_h = (int)target.height;
  }
#endif
  id<MTLRenderCommandEncoder> enc = begin_pass_ex(
      cb, bl_tex[bi], p, buf, clear, clear ? 0.0 : r, clear ? 0.0 : g, clear ? 0.0 : b, clear ? 0.0 : alpha,
      (float)((double)F.ox_px * at_w / (double)target.width), (float)((double)F.oy_px * at_h / (double)target.height),
      (float)((double)rt_w * at_w / (double)target.width), (float)((double)rt_h * at_h / (double)target.height), 0, rt_w, rt_h, st);
  if (F.px0 != F.ox_px || F.py0 != F.oy_px || rt_w != F.w || rt_h != F.h) {
    [enc setScissorRect:(MTLScissorRect){(NSUInteger)(F.px0 - F.ox_px), (NSUInteger)(F.py0 - F.oy_px),
                                         (NSUInteger)F.w, (NSUInteger)F.h}];
  }
  return enc;
}

// Instances start to end drawn, each that pays for it in strips (bands.h), the rest as they come. The pass's pipeline
// is p when called, and p again when done.
static void draw_banded(MBEncState *es, id<MTLRenderPipelineState> p, const float *f, int32_t start,
                        int32_t end, int32_t count, int tw, int th, int ox_px, int oy_px) {
  MB_TEST_COUNT(mb_test_draw_banded_calls);
  id<MTLRenderCommandEncoder> enc = es->enc;
  MBStrip to = sc_on ? mb_strip((int)sc.x, (int)sc.y, (int)(sc.x + sc.width), (int)(sc.y + sc.height))
                     : mb_strip(0, 0, tw, th);
  MTLScissorRect restore_sc = sc_on
      ? (MTLScissorRect){(NSUInteger)((int)sc.x - ox_px), (NSUInteger)((int)sc.y - oy_px), sc.width, sc.height}
      : (MTLScissorRect){0, 0, (NSUInteger)tw, (NSUInteger)th};
  MBStrip st[MB_STRIPS];
  int32_t s = start;
  for (int32_t i = start; i < end; i++) {
    if (!mb_band_kind(f, i)) continue;
    int n = mb_bands(f, i, count, (float)at_scale, to, st);
    if (n < 0) continue;
    if (i > s) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:i - s baseInstance:s];
    for (int k = 0; k < n; k++) {
      enc_pipe(es, st[k].flat ? fpipe : p);
      [enc setScissorRect:(MTLScissorRect){(NSUInteger)(st[k].x0 - ox_px), (NSUInteger)(st[k].y0 - oy_px),
                                           (NSUInteger)(st[k].x1 - st[k].x0), (NSUInteger)(st[k].y1 - st[k].y0)}];
      [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:i];
    }
    enc_pipe(es, p);
    [enc setScissorRect:restore_sc];
    s = i + 1;
  }
  if (end > s) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:end - s baseInstance:s];
}

static int fast_rect_enabled = -1;

static int fast_rect_on(void) {
  if (fast_rect_enabled < 0) {
    const char *v = invar_getenv("INVAR_FAST_RECT");
    fast_rect_enabled = !(v && v[0] == '0');
  }
  return fast_rect_enabled;
}

static int mb_rect_avoids_clip_corners(float x0, float y0, float x1, float y1,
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

// (whether INVAR_FAST_RECT allows the fast pipeline at all, fast_rect_on, encode_rects asks once a frame)
static int is_simple_rect(const float *f, int32_t i) {
  const float *b = f + (size_t)i * MB_INST;
  if (!((int)(b[5] + 0.5f) == 0 && b[2] >= 0.0f && b[3] >= 0.0f && b[6] <= 0.0f &&
        b[20] == 0.0f && b[21] == 0.0f && b[22] == 0.0f && b[23] == 0.0f &&
        b[32] == 0.0f && b[4] == 0.0f &&
        b[36] == 0.0f && b[37] == 0.0f && b[38] == 0.0f && b[39] == 0.0f &&
        b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f)) return 0;
  if (b[44] < 0.0f || b[45] < 0.0f || b[46] < 0.0f || b[47] < 0.0f) return 0;
  float qx0 = b[0] - 1.0f, qy0 = b[1] - 1.0f, qx1 = b[0] + b[2] + 1.0f, qy1 = b[1] + b[3] + 1.0f;
  float pad = 4.5f;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 60, b + 24, b + 28, pad)) return 0;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 40, b + 44, b + 48, pad)) return 0;
  return 1;
}

// Whether instance i is drawn the same by rpipe_ui as by its kind's own pipeline (and frect): a rect (kind 0) of any
// corners and border but no notch, bubble's tail, adaptive ink or rim cut out by its border (alpha below 0), or a glyph
// (kind 1) of the words' atlas, not a gradient's; of no image (20), not turned (32), faded (53, 55, 57, 59) or cut out
// by its outer clip (orc below 0), neither rounded clip's corner reaching it (as is_simple_rect); NaN anywhere it
// looks: not.
static int is_fast_ui_inst(const float *f, int32_t i) {
  const float *b = f + (size_t)i * MB_INST;
  if (b[20] != 0.0f) return 0;
  int k = (int)(b[5] + 0.5f);
  if (k != 0 && k != 1) return 0;
  if (!(b[2] >= 0.0f && b[3] >= 0.0f) || b[32] != 0.0f) return 0;
  if (b[53] != 0.0f || b[55] != 0.0f || b[57] != 0.0f || b[59] != 0.0f) return 0;
  if (!(b[44] >= 0.0f && b[45] >= 0.0f && b[46] >= 0.0f && b[47] >= 0.0f)) return 0;
  float grow;
  if (k == 0) {
    if (b[21] != 0.0f || b[22] != 0.0f || b[23] != 0.0f) return 0;
    if (b[6] > 0.0f && !(b[15] >= 0.0f)) return 0;
    grow = 1.0f;
  } else {
    if (!(b[4] <= 0.5f) || !(b[12] < 16384.0f)) return 0;
    grow = 0.0f;
  }
  float qx0 = b[0] - grow, qy0 = b[1] - grow, qx1 = b[0] + b[2] + grow, qy1 = b[1] + b[3] + grow;
  float pad = 4.5f;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 60, b + 24, b + 28, pad)) return 0;
  if (!mb_rect_avoids_clip_corners(qx0, qy0, qx1, qy1, b + 40, b + 44, b + 48, pad)) return 0;
  return 1;
}

static int is_redundant_clear_rect(const float *f, int32_t i, float w, float h, float cr, float cg, float cb) {
  if (w <= 0.0f || h <= 0.0f) return 0;
  const float *b = f + (size_t)i * MB_INST;
  return (int)(b[5] + 0.5f) == 0 && b[2] > 0.0f && b[3] > 0.0f && b[4] == 0.0f && b[6] <= 0.0f &&
         b[20] == 0.0f && b[21] == 0.0f && b[22] == 0.0f && b[23] == 0.0f &&
         b[24] <= 0.0f && b[25] <= 0.0f && b[26] <= 0.0f && b[27] <= 0.0f &&
         b[32] == 0.0f &&
         b[36] == 0.0f && b[37] == 0.0f && b[38] == 0.0f && b[39] == 0.0f &&
         b[44] == 0.0f && b[45] == 0.0f && b[46] == 0.0f && b[47] == 0.0f &&
         b[53] == 0.0f && b[55] == 0.0f && b[57] == 0.0f && b[59] == 0.0f &&
         b[0] <= 0.0f && b[1] <= 0.0f && b[0] + b[2] >= w && b[1] + b[3] >= h &&
         b[16] <= 0.0f && b[17] <= 0.0f && b[18] >= w && b[19] >= h &&
         fabsf(b[11] - 1.0f) <= 1e-6f &&
         fabsf(b[8] - cr) <= 1e-6f && fabsf(b[9] - cg) <= 1e-6f && fabsf(b[10] - cb) <= 1e-6f;
}

// Single-pass scan over frame instances for glass, adaptive glass, live video streams, external textures, veil words
// and (where `out_has_hole` is given) a native view's hole (kind 9): it stops early only once every flag asked is found.
__attribute__((unused)) static void mb_scan_frame_insts_full(const float *f, int32_t count, int *out_glass, int *out_has_ad, int *out_streams,
                                     int *out_has_ext_tex, int *out_has_veil, int *out_has_hole) {
  int glass = 0, has_ad = 0, streams = 0, has_ext_tex = 0, has_veil = 0, has_hole = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int kind = (int)(b[5] + 0.5f);
    float t = mb_inst_tid(b);
    if (t < 0.0f) glass = 1;
    else if (t > 0.0f) {
      if (!streams && t > (float)MB_STREAM_TEX && t <= (float)MB_LAYER_TEX) streams = 1;
      if (!has_ext_tex && (int)t > 0 && kind != 9) has_ext_tex = 1;
    }
    if (!has_ad && kind == 6 && b[14] < -0.5f && !(b[7] <= 0.1f && b[11] < 0.12f)) has_ad = 1;
    if (!has_veil && (kind == 2 || kind == 7) && b[23] < 0.0f && b[6] != 0.0f) has_veil = 1;
    if (!has_hole && kind == 9) has_hole = 1;
    if (glass && has_ad && streams && has_ext_tex && has_veil && (!out_has_hole || has_hole)) break;
  }
  if (out_glass) *out_glass = glass;
  if (out_has_ad) *out_has_ad = has_ad;
  if (out_streams) *out_streams = streams;
  if (out_has_ext_tex) *out_has_ext_tex = has_ext_tex;
  if (out_has_veil) *out_has_veil = has_veil;
  if (out_has_hole) *out_has_hole = has_hole;
}

// Whether a grab's rectangle meets any of `parts[0..n_parts)` (all of it where drawn whole).
static int grab_in_any_part(const Grab *m, const MTLScissorRect *parts, int n_parts) {
  if (!parts || n_parts < 0) return 1;
  for (int i = 0; i < n_parts; i++) {
    const MTLScissorRect *r = &parts[i];
    if (m->px0 < (int)(r->x + r->width) && (int)r->x < m->px0 + m->w && m->py0 < (int)(r->y + r->height) &&
        (int)r->y < m->py0 + m->h)
      return 1;
  }
  return 0;
}

static void size_levels_once(const float *f, int32_t from, int32_t count, int tw, int th,
                             const MTLScissorRect *parts, int n_parts) {
  int max_w = 0, max_h = 0, scan_bound = 0;
  float sc_f = (float)at_scale;
  for (int32_t s0 = from; s0 < count;) {
    int stid = (int)mb_inst_tid(f + s0 * MB_INST);
    int skind = (int)(f[s0 * MB_INST + 5] + 0.5f);
    int32_t e0 = s0 + 1;
    if (stid < 0) {
      while (e0 < count && (int)mb_inst_tid(f + e0 * MB_INST) == stid) e0++;
      if (stid != scan_bound) {
        scan_bound = stid;
        Grab gm;
        if (grab_of_with_donors(&gm, f, s0, e0, count, tw, th, active_donor_of()) &&
            grab_in_any_part(&gm, parts, n_parts)) {
          if (gm.w > max_w) max_w = gm.w;
          if (gm.h > max_h) max_h = gm.h;
        }
      }
    } else if (skind == 14) {
      const float *bl = f + (size_t)s0 * MB_INST;
      float sigma = fmaxf(bl[7], 0.0f);
      if (sigma > 0.0f) {
        float margin = ceilf(3.0f * sigma) + 2.0f;
        float x0 = bl[0] * sc_f, y0 = bl[1] * sc_f, mp = margin * sc_f;
        float wm = (bl[2] + margin) * sc_f, hm = (bl[3] + margin) * sc_f;
        int px0 = (int)floor((double)x0 - mp), py0 = (int)floor((double)y0 - mp);
        int px1 = (int)ceil((double)x0 + wm), py1 = (int)ceil((double)y0 + hm);
        if (px0 < 0) px0 = 0;
        if (py0 < 0) py0 = 0;
        if (px1 > tw) px1 = tw;
        if (py1 > th) py1 = th;
        int bw = px1 - px0, bh = py1 - py0;
        if (bw > max_w) max_w = bw;
        if (bh > max_h) max_h = bh;
      }
    }
    s0 = e0;
  }
  if (max_w > lv_w || max_h > lv_h) ensure_levels(max_w, max_h, tw, th);
}

// ---- captures made ahead (encode's lookahead) ----
// A capture missed at the top level of a frame ends its pass (the target resolved, its tiles stored, then loaded again
// for the pass after: the costliest thing a tile-based GPU does). The glass groups after it whose rectangle nothing
// drawn since has reached into (the instances from the missed capture's run up to theirs: region_untouched) see now
// what they would see when reached, so they are captured in the same break, their blurs, their adaptive glass's state
// (ad_run_updates_batch) and their bare words' (veil_run_updates_items) made together, and drawn on as kept when
// reached: one break for all of a frame's bars, not one each. Only groups reached in order, each as it would be: the
// first that cannot be (something drawn reaches it, a nested lens or a blur layer between, a picture not loaded yet)
// ends the lookahead, so the blurs are made in the frame's order, every scratch and slot as it would be then, the
// frame to the byte as it is drawn capture by capture.
#define MB_GLASS_GROUPS_MAX 32
#define MB_LOOKAHEAD_MAX 8
typedef struct {
  int32_t start, end;
  int tid, skind, has_grab, valid_gm;
  Grab gm;
} MBGlassGroup;
typedef struct {
  int32_t start;
  int slot;
  uint64_t gen;
  Grab grab;
} MBLookaheadHit;
static int lookahead_force_off = -1;
static int lookahead_made;  // captures made ahead, all frames (tests)

static int lookahead_on(void) {
  if (lookahead_force_off < 0) {
    const char *e = invar_getenv("INVAR_GLASS_LOOKAHEAD");
    lookahead_force_off = (e && e[0] == '0') ? 1 : 0;
  }
  return !lookahead_force_off;
}

static int popcount32(uint32_t x) {
  int n = 0;
  while (x) { x &= x - 1u; n++; }
  return n;
}

// Whether nothing drawn from instance `from` up to `to` writes a pixel inside `box` (points: x0, y0, x1, y1), each as
// the vertex shader grows it (reaches; merged liquid over its group's bounds), and nothing between is drawn otherwise
// than by the frame's own pass (a nested lens or a blur layer: kinds 8, 14, 15) or misses its picture (encode_missing):
// what a capture there copies now is what it would copy when drawn to.
static int region_untouched(const float *f, int32_t from, int32_t to, int32_t count, const float box[4]) {
  int last_tid = 0;
  // (the start of the glass run the instance at j is in: found once a run, walking on)
  int32_t run_j = -1;
  float run_tid = 0.0f;
  for (int32_t j = from; j < to;) {
    const float *b = f + (size_t)j * MB_INST;
    int kind = (int)(b[5] + 0.5f);
    if (kind == 12) { j++; continue; }
    if (kind == 8 || kind == 14 || kind == 15) return 0;
    float rt = mb_inst_tid(b);
    int tid = (int)rt;
    if (tid > 0 && kind != 9 && tid != last_tid) {
      last_tid = tid;
      if (tid <= MB_STREAM_TEX && !tex_of(tid)) return 0;
    }
    if (kind == 6 && b[23] > 0.0f) {
      // (merged liquid: one shape over its run's bounds, each grown by the merge)
      int32_t run_end = j + 1;
      while (run_end < count && mb_inst_tid(f + (size_t)run_end * MB_INST) == rt &&
             (int)(f[(size_t)run_end * MB_INST + 5] + 0.5f) == 6) run_end++;
      float m23 = fmaxf(b[23], 0.0f) + 3.0f;
      float ux0 = 1e9f, uy0 = 1e9f, ux1 = -1e9f, uy1 = -1e9f;
      for (int32_t k = j; k < run_end; k++) {
        const float *bk = f + (size_t)k * MB_INST;
        if (bk[32] != 0.0f) return 0;
        float bx0 = fminf(bk[0], bk[0] + bk[2]) - m23, bx1 = fmaxf(bk[0], bk[0] + bk[2]) + m23;
        float by0 = fminf(bk[1], bk[1] + bk[3]) - m23, by1 = fmaxf(bk[1], bk[1] + bk[3]) + m23;
        if (bx0 < ux0) ux0 = bx0;
        if (by0 < uy0) uy0 = by0;
        if (bx1 > ux1) ux1 = bx1;
        if (by1 > uy1) uy1 = by1;
      }
      if (b[16] > ux0) ux0 = b[16];
      if (b[17] > uy0) uy0 = b[17];
      if (b[18] < ux1) ux1 = b[18];
      if (b[19] < uy1) uy1 = b[19];
      mb_inst_round_box(b, &ux0, &uy0, &ux1, &uy1);
      if (b[44] > 0.0f || b[45] > 0.0f || b[46] > 0.0f || b[47] > 0.0f) {
        if (b[40] - 1.0f > ux0) ux0 = b[40] - 1.0f;
        if (b[41] - 1.0f > uy0) uy0 = b[41] - 1.0f;
        if (b[42] + 1.0f < ux1) ux1 = b[42] + 1.0f;
        if (b[43] + 1.0f < uy1) uy1 = b[43] + 1.0f;
      }
      if (ux1 > ux0 && uy1 > uy0 && ux1 > box[0] && ux0 < box[2] && uy1 > box[1] && uy0 < box[3]) return 0;
      j = run_end < to ? run_end : to;
      continue;
    }
    if (rt < 0.0f) {
      if (run_j < 0 || rt != run_tid || mb_inst_tid(f + (size_t)(j - 1) * MB_INST) != rt) {
        run_j = j;
        while (run_j > 0 && mb_inst_tid(f + (size_t)(run_j - 1) * MB_INST) == rt) run_j--;
        run_tid = rt;
      }
    } else {
      run_j = -1;
    }
    if (reaches(f, j, rt < 0.0f ? run_j : j, box)) return 0;
    j++;
  }
  return 1;
}

// What glass shows of grab `m` in texture `t` (show_blur's gu, without making it the one shown).
static void grab_gu(const Grab *m, id<MTLTexture> t, GU *g) {
  *g = m->g;
  g->misc[2] = cosf(g_light_angle);
  g->misc[3] = sinf(g_light_angle);
  grab_map_uvc(m, t, g->map, g->uvc);
}

typedef struct {
  int32_t start;
  int slot;
  uint64_t gen;
  Grab grab;
} MBPreHit;

// The capture of the top-level glass group `groups[g_idx]` (the run [start, end) of capture `tid`) just made, shown
// (gtex, gu) and its adaptive updates found (ad_pend): the groups after it that see now what they would see when
// reached captured in this same break of the frame's pass (la_hits, drawn on as kept when reached), and the adaptive
// glass's and bare words' state of all of them eased together, a pass each. Leaves gtex and gu this group's.
static void lookahead_capture(id<MTLCommandBuffer> cb, id<MTLTexture> target, const float *f, int32_t count,
                              int32_t start, int32_t end, int tid, int g_idx, const MBGlassGroup *groups, int groups_n,
                              const MBPreHit *pre_hits, int pre_hits_n, MBLookaheadHit *la_hits, int *la_hits_n,
                              const double key[7], unsigned frame_clock, int tw, int th, double eff_ad_dt,
                              uint64_t ad_serial, const int *donor_of, const AdPending *ad_pend, int ad_n_upd) {
  AdBatchItem ad_b[MB_ADAPTIVE_MAX];
  int ad_bn = 0;
  for (int i = 0; i < ad_n_upd && ad_bn < MB_ADAPTIVE_MAX; i++) {
    ad_b[ad_bn].p = ad_pend[i];
    ad_b[ad_bn].tex = gtex;
    memcpy(ad_b[ad_bn].map, gu.map, sizeof gu.map);
    memcpy(ad_b[ad_bn].uvc, gu.uvc, sizeof gu.uvc);
    ad_bn++;
  }
  MBVeilItem veils[MB_LOOKAHEAD_MAX + MB_GLASS_GROUPS_MAX + 1];
  int veil_n = 0;
  if (eff_ad_dt >= 0.0) {
    veils[veil_n].end = end;
    veils[veil_n].tid = (float)tid;
    veils[veil_n].rebl = 1;
    veils[veil_n].tex = gtex;
    veils[veil_n].g = gu;
    veil_n++;
  }
  // (the slots shown by the groups between, as they would be when the next is reached: none of them taken)
  uint32_t between = 0;
  int la_n = 0;
  for (int gj = g_idx + 1; gj < groups_n; gj++) {
    const MBGlassGroup *gg = &groups[gj];
    if (!gg->has_grab) continue;
    if (la_n >= MB_LOOKAHEAD_MAX || *la_hits_n >= MB_GLASS_GROUPS_MAX ||
        popcount32(damage_pins.mask | donor_slot_mask | lookahead_slot_mask | between) >= MB_GLASS_SLOTS - MB_MAX_DONORS - 1)
      break;
    float sc_g = (float)at_scale;
    float box[4] = {(float)gg->gm.px0 / sc_g, (float)gg->gm.py0 / sc_g,
                    (float)(gg->gm.px0 + gg->gm.w) / sc_g, (float)(gg->gm.py0 + gg->gm.h) / sc_g};
    // (a blur kept for it found before the pass (pre_hits, matched by its draw index): shown as
    // kept, its adaptive state eased then; its words' eased now)
    int ph = -1;
    for (int h = 0; h < pre_hits_n; h++)
      if (pre_hits[h].start == gg->start) { ph = h; break; }
    if (ph >= 0) {
      int hs = pre_hits[ph].slot;
      if (slots[hs].valid && slot_bt[hs] && slots[hs].gen == pre_hits[ph].gen) {
        between |= 1u << hs;
        if (eff_ad_dt >= 0.0) {
          veils[veil_n].end = gg->end;
          veils[veil_n].tid = (float)gg->tid;
          veils[veil_n].rebl = 0;
          veils[veil_n].tex = slot_bt[hs];
          grab_gu(&pre_hits[ph].grab, slot_bt[hs], &veils[veil_n].g);
          veil_n++;
        }
        continue;
      }
    }
    if (!region_untouched(f, start, gg->start, count, box)) break;
    // (its adaptive glass's slots, as many as there are room for this frame, else it waits to be reached)
    if (gg->skind == 6 && eff_ad_dt >= 0.0 && at_win) {
      int ad_used = 0, need = 0;
      for (int ai = 0; ai < MB_ADAPTIVE_MAX; ai++)
        if (at_win->ad_slots[ai].active && at_win->ad_slots[ai].seen_serial == ad_serial) ad_used++;
      const float *ga = f + (size_t)gg->start * MB_INST;
      if (ga[23] > 0.0f) {
        if (ga[14] < -0.5f && !(ga[7] <= 0.1f && ga[11] < 0.12f)) need = 1;
      } else {
        for (int32_t ii = gg->start; ii < count && need <= MB_ADAPTIVE_MAX; ii++) {
          const float *bi = f + (size_t)ii * MB_INST;
          if (mb_inst_tid(bi) != mb_inst_tid(ga) || (int)(bi[5] + 0.5f) != 6 || bi[23] > 0.0f) continue;
          if (bi[14] < -0.5f && !(bi[7] <= 0.1f && bi[11] < 0.12f)) need++;
        }
      }
      if (ad_used + need > MB_ADAPTIVE_MAX) break;
    }
    int known_j = under_take(f, gg->start, count, count, &gg->gm, tw, th);
    int sj = known_j ? slot_same(&gg->gm, key) : -1;
    int rebl = 0;
    if (sj < 0 || !slot_bt[sj]) {
      rebl = 1;
      sj = slot_blur(cb, target, &gg->gm, frame_clock, lookahead_slot_mask | between, gg->tid);
      if (sj < 0 || !slot_bt[sj]) break;
      if (known_j && !encode_missing) slot_keep(sj, &gg->gm, key);
      slots[sj].used = ++slots_clock;
      lookahead_made++;
    } else if (gg->tid != 0) {
      slots[sj].tid = gg->tid;
    }
    between |= 1u << sj;
    MBLookaheadHit *lh = &la_hits[(*la_hits_n)++];
    lh->start = gg->start;
    lh->slot = sj;
    lh->gen = slots[sj].gen;
    lh->grab = gg->gm;
    la_n++;
    float map_j[4], uvc_j[4];
    grab_map_uvc(&gg->gm, slot_bt[sj], map_j, uvc_j);
    AdPending tmp[MB_ADAPTIVE_MAX];
    int nu = ad_collect_and_match(at_win, f, gg->start, gg->end, count, &gg->gm, rebl, slots[sj].gen, eff_ad_dt,
                                  ad_serial, tmp);
    if (nu > 0) {
      int clash = ad_bn + nu > MB_ADAPTIVE_MAX;
      for (int k = 0; k < nu && !clash; k++)
        for (int q = 0; q < ad_bn; q++)
          if (ad_b[q].p.sid == tmp[k].sid) { clash = 1; break; }
      if (clash && ad_bn > 0) {
        ad_run_updates_batch(cb, at_win, ad_b, ad_bn, eff_ad_dt);
        ad_bn = 0;
      }
      for (int k = 0; k < nu && ad_bn < MB_ADAPTIVE_MAX; k++) {
        ad_b[ad_bn].p = tmp[k];
        ad_b[ad_bn].tex = slot_bt[sj];
        memcpy(ad_b[ad_bn].map, map_j, sizeof map_j);
        memcpy(ad_b[ad_bn].uvc, uvc_j, sizeof uvc_j);
        ad_bn++;
      }
    }
    if (eff_ad_dt >= 0.0) {
      veils[veil_n].end = gg->end;
      veils[veil_n].tid = (float)gg->tid;
      veils[veil_n].rebl = rebl;
      veils[veil_n].tex = slot_bt[sj];
      grab_gu(&gg->gm, slot_bt[sj], &veils[veil_n].g);
      veil_n++;
    }
  }
  lookahead_slot_mask |= between;
  if (ad_bn > 0) ad_run_updates_batch(cb, at_win, ad_b, ad_bn, eff_ad_dt);
  if (veil_n > 0)
    veil_run_updates_items(cb, at_win, f, count, veils, veil_n, eff_ad_dt, ad_serial, donor_of);
}

// Conservative CPU scissor test for non-glass instance `b` against top-down pixel rect [rx0, ry0, rx1, ry1): as far as
// the vertex shader grows it (kind 2 a shadow's blur, kinds 0/4/5/8/9/16 1pt of edge, a tail's or a droplet's reach),
// within its clip (16..19) and outer clip (40..43, where 44..47 say it has one), every rotated (32) or perspective
// quad (kind 17) kept, 2px spare. Conservative: a false 1 only draws in vain.
#define MB_CULL_SPLIT_GAP 16
static int inst_in_px_rect(const float *b, float sx, float sy, int rx0, int ry0, int rx1, int ry1) {
  int kind = (int)(b[5] + 0.5f);
  if (kind == 12) return 0;
  // (a square clip turned inside out cuts all of it, on every host, before any edge is given room below)
  if (b[18] < b[16] || b[19] < b[17]) return 0;
  if (kind == 17 || b[32] != 0.0f) return 1;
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

// Only ordinary rects and shadows, with no texture lookup, adaptive ink, donor or veil.
// Reject nested pushes and every other command, so the first pop must close this push.
static int32_t plain_blur_layer_end(const float *f, int32_t start, int32_t count) {
  if (f[(size_t)start * MB_INST + 5] != 14 || f[(size_t)start * MB_INST + 20] != 0) return -1;
  for (int32_t i = start + 1; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    if (b[20] != 0) return -1;
    if (b[5] == 15) {
      // The composite replaces the rect and rotation. Keep extended clip/fade records conservative.
      for (int j = 40; j < MB_INST; j++) if (b[j] != 0) return -1;
      return i;
    }
    if ((b[5] != 0 && b[5] != 2) || b[23] != 0) return -1;
  }
  return -1;
}

// Also used for culled layers: the vertical pass normalizes UVs by ltmp's allocation.
static int blur_layer_level(float sp, float *sg) {
  int k = 0;
  while (k < 3 && sp / (float)(1 << (k + 1)) >= 2.0f) k++;
  float sk = sp / (float)(1 << k);
  float pre = k > 0 ? 0.75f * (1.0f - powf(0.25f, (float)k)) / 3.0f + 1.0f / 6.0f : 0.0f;
  *sg = sqrtf(fmaxf(sk * sk - pre, 0.0f));
  return k;
}

// `parts` (n_parts > 0): only those parts of `target` drawn again, over what it holds (the frame's ground first:
// the instance after the frame's, ring_put's), all in one render pass (unless a glass miss/lens/blur-layer breaks it)
// with runs that cannot reach the scissor left out on the CPU (inst_in_px_rect); NULL (or n_parts < 0): all of it,
// cleared to the ground.
static void encode_rects(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> p,
                         id<MTLBuffer> buf, int32_t count, double r, double g, double b, double alpha,
                         const MTLScissorRect *parts, int n_parts, double ad_dt, uint64_t ad_serial) {
  int is_partial = parts != NULL && n_parts > 0;
  if (parts != NULL && n_parts == 0) {
    encode_missing = 0;
    encode_degraded = 0;
    return;
  }
  int pass_n = is_partial ? n_parts : 1;
  gtex = nil;
  memset(&gu, 0, sizeof gu);
  if (at_win) at_win->ad_cur_mask = 0;
  ad_fill_gu(at_win);
  encode_missing = 0;
  encode_degraded = 0;
  const float *f = (const float *)buf.contents;
  // (the frame's donors, worked out once a frame: draw_parts', else now)
  if (!donor_plan_ready) {
    if (at_frame_no_glass) {
      donor_plan_ok = 0;
      donor_elig_n = 0;
      donor_delegated_count = 0;
    } else {
      compute_donor_plan(f, count, (float)(at_w > 0.0 ? at_w : (double)target.width / (at_scale > 0.0 ? at_scale : 1.0)),
                         (float)(at_h > 0.0 ? at_h : (double)target.height / (at_scale > 0.0 ? at_scale : 1.0)),
                         (float)at_scale);
    }
  }
  const int *donor_of = active_donor_of();
  MBDonorLive donors[MB_MAX_DONORS];
  donor_slot_mask = 0;
  id<MTLTexture> cur_target = target;
  int tw = (int)target.width, th = (int)target.height;
  float sc_f = (float)at_scale;
  float sx = at_w > 0.0 ? (float)tw / (float)at_w : sc_f;
  float sy = at_h > 0.0 ? (float)th / (float)at_h : sc_f;
  BlurFrame bstack[MB_BLUR_LAYERS];
  int bdepth = 0, bover = 0;
  // Pre-scan top-level glass captures once across all dirty rects before opening the main render pass:
  // size blur levels once, cache slot hits (kind 5 & 6), and batch adaptive updates for hit kind-6 groups.
  int levels_sized = 0;
  MBPreHit pre_hits[16];
  int pre_hits_n = 0;
  if (!at_frame_no_glass) {
    int any_glass = 0, pre_bd = 0;
    for (int32_t s0 = 0; s0 < count; s0++) {
      int sk = (int)(f[s0 * MB_INST + 5] + 0.5f);
      if (sk == 14) { pre_bd++; continue; }
      if (sk == 15) { if (pre_bd > 0) pre_bd--; continue; }
      if (pre_bd == 0 && (int)mb_inst_tid(f + s0 * MB_INST) < 0) { any_glass = 1; break; }
    }
    if (any_glass) {
      levels_sized = 1;
      size_levels_once(f, 0, count, tw, th, parts, n_parts);
      AdBatchItem pre_batch[MB_ADAPTIVE_MAX];
      int pre_n = 0;
      double key[7] = {target.width, target.height, at_scale, r, g, b, alpha};
      int pre_bound = 0, scan_bd = 0;
      for (int32_t s0 = 0; s0 < count;) {
        int skind = (int)(f[s0 * MB_INST + 5] + 0.5f);
        if (skind == 14) { scan_bd++; s0++; continue; }
        if (skind == 15) { if (scan_bd > 0) scan_bd--; s0++; continue; }
        int stid = (int)mb_inst_tid(f + s0 * MB_INST);
        int32_t e0 = s0 + 1;
        if (scan_bd == 0 && stid < 0) {
          while (e0 < count && (int)mb_inst_tid(f + e0 * MB_INST) == stid) {
            int ek = (int)(f[e0 * MB_INST + 5] + 0.5f);
            if (ek == 14 || ek == 15) break;
            e0++;
          }
          if (stid != pre_bound) {
            pre_bound = stid;
            if (skind == 5 || skind == 6) {
              Grab gm;
              if (grab_of_with_donors(&gm, f, s0, e0, count, tw, th, donor_of) &&
                  grab_in_any_part(&gm, parts, n_parts) && under_take(f, s0, count, count, &gm, tw, th)) {
                int sl = slot_same(&gm, key);
                if (sl >= 0 && slot_bt[sl]) {
                  if (pre_hits_n < 16) {
                    pre_hits[pre_hits_n].start = s0;
                    pre_hits[pre_hits_n].slot = sl;
                    pre_hits[pre_hits_n].gen = slots[sl].gen;
                    pre_hits[pre_hits_n].grab = gm;
                    pre_hits_n++;
                  }
                  if (at_win && ad_dt >= 0.0 && skind == 6 && pre_n < MB_ADAPTIVE_MAX) {
                    AdPending tmp[MB_ADAPTIVE_MAX];
                    int nu = ad_collect_and_match(at_win, f, s0, e0, count, &gm, 0, slots[sl].gen, ad_dt, ad_serial, tmp);
                    if (nu > 0) {
                      float map[4], uvc[4];
                      grab_map_uvc(&gm, slot_bt[sl], map, uvc);
                      for (int i = 0; i < nu && pre_n < MB_ADAPTIVE_MAX; i++) {
                        pre_batch[pre_n].p = tmp[i];
                        pre_batch[pre_n].tex = slot_bt[sl];
                        memcpy(pre_batch[pre_n].map, map, sizeof map);
                        memcpy(pre_batch[pre_n].uvc, uvc, sizeof uvc);
                        pre_n++;
                      }
                    }
                  }
                }
              }
            }
          }
        }
        s0 = e0;
      }
      if (pre_n > 0) {
        ad_run_updates_batch(cb, at_win, pre_batch, pre_n, ad_dt);
        ad_fill_gu(at_win);
      }
    }
  }
  // the frame's top-level glass groups, each run that makes a capture of its own when reached (the main loop's: its
  // tid other than the glass before's, its run ended as there), for captures made ahead of where the frame is drawn
  MBGlassGroup groups[MB_GLASS_GROUPS_MAX];
  int groups_n = 0;
  MBLookaheadHit la_hits[MB_GLASS_GROUPS_MAX];
  int la_hits_n = 0;
  lookahead_slot_mask = 0;
  if (levels_sized && lookahead_on()) {
    int gbound = 0;
    for (int32_t s0 = 0; s0 < count && groups_n < MB_GLASS_GROUPS_MAX;) {
      int sk = (int)(f[s0 * MB_INST + 5] + 0.5f);
      // (past a lens or a blur layer no group is captured ahead: region_untouched; the list ends there)
      if (sk == 8 || sk == 14 || sk == 15) break;
      int stid = (int)mb_inst_tid(f + s0 * MB_INST);
      if (stid >= 0) {
        s0++;
        continue;
      }
      int hole = sk == 9;
      int32_t e0 = s0 + 1;
      while (e0 < count && (int)mb_inst_tid(f + e0 * MB_INST) == stid) {
        int ek = (int)(f[e0 * MB_INST + 5] + 0.5f);
        if (ek == 8 || ek == 14 || ek == 15 || (ek == 9) != hole) break;
        e0++;
      }
      if (stid != gbound) {
        gbound = stid;
        MBGlassGroup *gg = &groups[groups_n++];
        gg->start = s0;
        gg->end = e0;
        gg->tid = stid;
        gg->skind = sk;
        gg->valid_gm = grab_of_with_donors(&gg->gm, f, s0, e0, count, tw, th, donor_of) &&
                       grab_in_any_part(&gg->gm, parts, n_parts);
        gg->has_grab = gg->valid_gm;
      }
      s0 = e0;
    }
  }
  sc_on = is_partial;
  if (is_partial) sc = parts[0];
  // (the pass's encoder and its pipeline and image slot as last set: every new encoder is made by begin_pass, which
  // fills it in)
  MBEncState es;
  id<MTLRenderCommandEncoder> enc = begin_pass(cb, cur_target, p, buf, is_partial ? 0 : 1, r, g, b, alpha, &es);
  // (the fast rect pipeline, if on at all: the same for the whole frame)
  id<MTLRenderPipelineState> rect_pipe = fast_rect_on() ? ((p == rpipe_off) ? rpipe_rect_off : rpipe_rect) : nil;
  // (the list's rects and words on one pipeline, if on and made; never in the plain frame the tests compare against)
  id<MTLRenderPipelineState> ui_pipe = (fast_rect_on() && !MB_ENC_PLAIN) ? ((p == rpipe_off) ? rpipe_ui_off : rpipe_ui) : nil;
  // (whether the glass slot (2), its uniforms (gu), the adaptive (4) or the veil's (5) textures were given anything
  // since the pass was begun or last bound them as a part begins: a lens, glass or a donor's words)
  int aux_touched = 0;
  int32_t first_start = 0;
  if (alpha >= 1.0) {
    float cw = (float)at_w, ch = (float)at_h;
    float cr = (float)r, cg = (float)g, cb_c = (float)b;
    while (first_start < count && is_redundant_clear_rect(f, first_start, cw, ch, cr, cg, cb_c)) first_start++;
  }
  unsigned frame_clock = slots_clock;
  int missing_before = 0;
  for (int ri = 0; ri < pass_n; ri++) {
    missing_before |= encode_missing;
    encode_missing = 0;
    const MTLScissorRect *orig_part = is_partial ? &parts[ri] : NULL;
    sc_on = orig_part != NULL;
    if (orig_part) sc = *orig_part;
    if (ri > 0) {
      bdepth = 0;
      bover = 0;
      gtex = nil;
      memset(&gu, 0, sizeof gu);
      if (at_win) at_win->ad_cur_mask = 0;
      ad_fill_gu(at_win);
      if (cur_target != target) {
        [enc endEncoding];
        cur_target = target;
        enc = begin_pass(cb, cur_target, p, buf, 0, r, g, b, alpha, &es);
      } else if (at_frame_no_glass && at_frame_no_veil && !aux_touched && !MB_ENC_PLAIN) {
        // (nothing but the scissor to change: gu, slots 2, 4 and 5 hold what they would be bound again to)
        if (orig_part) [enc setScissorRect:sc];
      } else {
        if (orig_part) [enc setScissorRect:sc];
        [enc setVertexBytes:&gu length:sizeof gu atIndex:2];
        [enc setFragmentBytes:&gu length:sizeof gu atIndex:2];
        [enc setVertexTexture:stand_tex atIndex:2];
        [enc setFragmentTexture:stand_tex atIndex:2];
        id<MTLTexture> adt = (at_win && at_win->ad_tex[at_win->ad_cur]) ? at_win->ad_tex[at_win->ad_cur] : stand_tex;
        [enc setVertexTexture:adt atIndex:4];
        [enc setFragmentTexture:adt atIndex:4];
        bind_veil(enc);
      }
      aux_touched = 0;
    }
    if (orig_part) {
      enc_pipe(&es, hpipe);
      [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:count];
    }
    int n_donors = 0;
    donor_slot_mask = 0;
    la_hits_n = 0;
    lookahead_slot_mask = 0;
    for (int gi = 0; gi < groups_n; gi++) groups[gi].has_grab = groups[gi].valid_gm && grab_in_part(&groups[gi].gm);
    int rx0 = sc_on ? (int)sc.x : 0;
    int ry0 = sc_on ? (int)sc.y : 0;
    int rx1 = sc_on ? (int)(sc.x + sc.width) : tw;
    int ry1 = sc_on ? (int)(sc.y + sc.height) : th;
    // one draw per run of instances showing the same image (slot 20; 0:
    // none, the atlas stands in) of one kind (its pipeline: kind_pipe), or sharing one capture of glass (negative),
    // and holes for native views (kind 9) apart, destination-out. Glass over a hole
    // sees the hole (the canvas only, not the view under it).
    int32_t start = first_start;
    int bound = 0, shows = 0;
    while (start < count) {
    int tid = (int)mb_inst_tid(f + start * MB_INST);
    int kind = (int)(f[start * MB_INST + 5] + 0.5f), hole = kind == 9;
    if (mb_glass_binding_boundary(kind)) bound = 0;
    if (kind == 14) {
      if (bdepth >= MB_BLUR_LAYERS) {
        bover++;
        start++;
        continue;
      }
      const float *bl = f + (size_t)start * MB_INST;
      float sigma = fabsf(bl[7]);
      int passthrough = (sigma <= 0.0f && bl[6] > 0.5f);
      if (!passthrough && !levels_sized) {
        levels_sized = 1;
        size_levels_once(f, start, count, tw, th, parts, n_parts);
      }
      float margin = sigma > 0.0f ? ceilf(3.0f * sigma) + 2.0f : 0.0f;
      float x0 = bl[0] * sc_f, y0 = bl[1] * sc_f, mp = margin * sc_f;
      float wm = (bl[2] + margin) * sc_f, hm = (bl[3] + margin) * sc_f;
      int px0 = (int)floor((double)x0 - mp), py0 = (int)floor((double)y0 - mp);
      int px1 = (int)ceil((double)x0 + wm), py1 = (int)ceil((double)y0 + hm);
      if (px0 < 0) px0 = 0;
      if (py0 < 0) py0 = 0;
      if (px1 > tw) px1 = tw;
      if (py1 > th) py1 = th;
      int bw = px1 - px0, bh = py1 - py0;
      if (bw <= 0 || bh <= 0 || (!passthrough && sigma <= 0.0f)) {
        bstack[bdepth++] = (BlurFrame){px0, py0, px0, py0, bw, bh, 0, passthrough ? -1.0f : sigma};
        start++;
        continue;
      }
      // Both rectangles are top-down device pixels. Only active layers isolate their children.
      // A lens may still have a pyramid level bound for subsequent adaptive draws.
      if (orig_part && !bdepth && !MB_ENC_PLAIN &&
          (px1 + 2 <= rx0 || px0 >= rx1 + 2 || py1 + 2 <= ry0 || py0 >= ry1 + 2) &&
          (!gtex || (gtex != lv[0] && gtex != lv[1] && gtex != lv[2] && gtex != lv[3]))) {
        int32_t last = plain_blur_layer_end(f, start, count);
        if (last >= 0) {
          if (!passthrough) {
            // size_levels_once only counts positive sigmas. Mirror the pop even for negative ones.
            ensure_levels(bw, bh, tw, th);
            float sg;
            int k = blur_layer_level(sigma * sc_f, &sg);
            if (!lv[0] || !lv[k]) encode_degraded = 1;
            else if (sg > 0.3f) {
              ensure_ltmp(((bw - 1) >> k) + 1, ((bh - 1) >> k) + 1);
              if (!ltmp) encode_degraded = 1;
            }
          }
          start = last + 1;
          continue;
        }
      }
      // Align pixel origin to an even boundary so 2x2 derivative quad pairing stays consistent
      // with full-window rendering (notably for kind == 17 perspective quads).
      int ox_px = px0 & ~1, oy_px = py0 & ~1;
#ifdef MB_RENDER_TEST_HOOKS
      if (mb_test_blur_layer_full_window) {
        ox_px = 0;
        oy_px = 0;
      }
#endif
      [enc endEncoding];
      ensure_blur_layer(bdepth, tw, th);
      if (!bl_tex[bdepth]) {
        encode_degraded = 1;
        bstack[bdepth++] = (BlurFrame){px0, py0, ox_px, oy_px, bw, bh, 0, passthrough ? -1.0f : sigma};
        enc = begin_cur_pass(cb, target, p, buf, bstack, bdepth, 0, r, g, b, alpha, &es);
        start++;
        continue;
      }
      bstack[bdepth] = (BlurFrame){px0, py0, ox_px, oy_px, bw, bh, 1, passthrough ? -1.0f : sigma};
      cur_target = bl_tex[bdepth];
      bdepth++;
      sc_on = 1;
      sc = (MTLScissorRect){(NSUInteger)px0, (NSUInteger)py0, (NSUInteger)bw, (NSUInteger)bh};
      enc = begin_cur_pass(cb, target, p, buf, bstack, bdepth, 1, 0, 0, 0, 0, &es);
      start++;
      continue;
    }
    if (kind == 15) {
      if (bover > 0) {
        bover--;
        start++;
        continue;
      }
      if (bdepth <= 0) {
        start++;
        continue;
      }
      BlurFrame L = bstack[--bdepth];
      if (!L.active) {
        start++;
        continue;
      }
      [enc endEncoding];
      int passthrough = L.sigma < 0.0f;
      int k = 0;
      if (!passthrough) {
        ensure_levels(L.w, L.h, tw, th);
        float sg;
        k = blur_layer_level(L.sigma * sc_f, &sg);
        if (!lv[0] || !lv[k]) {
          encode_degraded = 1;
          passthrough = 1;
        } else {
          int lw[4], lh[4];
          lw[0] = L.w; lh[0] = L.h;
          for (int j = 1; j <= 3; j++) {
            lw[j] = (lw[j - 1] + 1) / 2;
            lh[j] = (lh[j - 1] + 1) / 2;
          }
          copy_rect_render(cb, bl_tex[bdepth], L.px0 - L.ox_px, L.py0 - L.oy_px, L.w, L.h, lv[0], 0, 0, YES, NO);
          for (int j = 1; j <= k; j++)
            post_pass_clear(cb, lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, NULL);
          if (sg > 0.3f) {
            ensure_ltmp(lw[k], lh[k]);
            if (ltmp) {
              post_pass_clear(cb, lv[k], lw[k], lh[k], ltmp, lw[k], lh[k], 2, sg, 1, 0, NULL);
              post_pass_clear(cb, ltmp, lw[k], lh[k], lv[k], lw[k], lh[k], 2, sg, 0, 1, NULL);
            } else {
              encode_degraded = 1;
            }
          }
        }
      }
      int parent = active_blur_index(bstack, bdepth);
      cur_target = parent >= 0 ? bl_tex[parent] : target;
      if (parent >= 0) {
        BlurFrame P = bstack[parent];
        sc_on = 1;
        sc = (MTLScissorRect){(NSUInteger)P.px0, (NSUInteger)P.py0, (NSUInteger)P.w, (NSUInteger)P.h};
      } else {
        sc_on = orig_part != NULL;
        if (orig_part) sc = *orig_part;
      }
      enc = begin_cur_pass(cb, target, p, buf, bstack, bdepth, 0, r, g, b, alpha, &es);
      float comp[MB_INST];
      memcpy(comp, f + (size_t)start * MB_INST, sizeof comp);
      comp[0] = (float)L.px0 / sc_f;
      comp[1] = (float)L.py0 / sc_f;
      comp[2] = (float)L.w / sc_f;
      comp[3] = (float)L.h / sc_f;
      comp[4] = 0.0f;
      comp[5] = 4.0f;
      comp[6] = 0.0f;
      comp[7] = 0.0f;
      comp[8] = 1.0f;
      comp[9] = 1.0f;
      comp[10] = 1.0f;
      id<MTLTexture> comp_tex = passthrough ? bl_tex[bdepth] : lv[k];
      if (passthrough) {
        float W = (float)comp_tex.width, H = (float)comp_tex.height;
        comp[12] = (float)(L.px0 - L.ox_px) / W;
        comp[13] = (float)(L.py0 - L.oy_px) / H;
        comp[14] = (float)L.w / W;
        comp[15] = (float)L.h / H;
      } else {
        float d = (float)(1 << k), W = (float)comp_tex.width, H = (float)comp_tex.height;
        comp[12] = 0.0f;
        comp[13] = 0.0f;
        comp[14] = (float)L.w / (d * W);
        comp[15] = (float)L.h / (d * H);
      }
      comp[20] = comp[21] = comp[22] = comp[23] = 0.0f;
      memset(comp + 32, 0, 8 * sizeof(float));
      enc_pipe(&es, kind_pipe(p, 4));
      enc_tex1(&es, comp_tex);
      enc_gamut(&es, at_gamut_p3 ? 1.0f : 0.0f);
      [enc setVertexBytes:comp length:sizeof comp atIndex:0];
      [enc setFragmentBytes:comp length:sizeof comp atIndex:0];
      [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:0];
      [enc setVertexBuffer:buf offset:0 atIndex:0];
      [enc setFragmentBuffer:buf offset:0 atIndex:0];
      start++;
      continue;
    }
    if (kind == 8) {
      int32_t child_n = (int32_t)(f[start * MB_INST + 12] + 0.5f);
      if (child_n < 0) child_n = 0;
      if (start + 1 + child_n > count) child_n = count - start - 1;
      const float *hb = f + (size_t)start * MB_INST;
      if (child_n <= 0 || hb[11] <= 0.001f || hb[2] <= 0.0f || hb[3] <= 0.0f) {
        start += 1 + child_n;
        continue;
      }
      // (a lens whose head misses the part being drawn: skip unless adaptive ink / bare adaptive words after it,
      // before the next glass, can reach the part and would read the gtex/gu state a drawn lens leaves bound;
      // past a blur layer whose scissor differs, keep conservatively)
      int can_cull_lens = sc_on && bdepth == 0 && !inst_in_px_rect(hb, sx, sy, rx0, ry0, rx1, ry1);
      int cut_changed = 0;
      for (int32_t j = start + 1 + child_n; can_cull_lens && j < count; j++) {
        const float *jb = f + (size_t)j * MB_INST;
        int jk = (int)(jb[5] + 0.5f);
        if ((int)mb_inst_tid(jb) < 0) break;
        if (jk == 8) {
          int32_t cn = (int32_t)(jb[12] + 0.5f);
          if (cn < 0) cn = 0;
          if (j + 1 + cn > count) cn = count - j - 1;
          j += cn;
          continue;
        }
        if (jk == 14 || jk == 15) {
          cut_changed = 1;
          continue;
        }
        if ((jk == 7 || ((jk == 0 || jk == 1 || jk == 3 || jk == 10 || jk == 11 || jk == 18) && jb[23] != 0.0f)) &&
            (cut_changed || inst_in_px_rect(jb, sx, sy, rx0, ry0, rx1, ry1)))
          can_cull_lens = 0;
      }
      if (can_cull_lens) {
        for (int32_t ci = start + 1; ci < start + 1 + child_n; ci++) {
          int ctid = (int)mb_inst_tid(f + ci * MB_INST);
          int ck = (int)(f[ci * MB_INST + 5] + 0.5f);
          if (ck == 5 || ck == 6 || ck == 8 || ck == 9 || ck == 12 || ck == 14 || ck == 15 || ctid <= 0 ||
              ctid > MB_STREAM_TEX)
            continue;
          if (!tex_of(ctid)) encode_missing = 1;
        }
        start += 1 + child_n;
        continue;
      }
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
      int pw = (int)ceilf((bx1_lim - ox) * sc_f);
      int ph = (int)ceilf((by1_lim - oy) * sc_f);
      int max_dim_w = tw > 2048 ? tw : 2048;
      int max_dim_h = th > 2048 ? th : 2048;
      if (pw < 1) pw = 1;
      if (ph < 1) ph = 1;
      if (pw > max_dim_w) pw = max_dim_w;
      if (ph > max_dim_h) ph = max_dim_h;
      [enc endEncoding];
      ensure_levels(pw, ph, max_dim_w, max_dim_h);
      if (!lv[0]) {
        encode_degraded = 1;
        enc = begin_cur_pass(cb, target, p, buf, bstack, bdepth, 0, r, g, b, alpha, &es);
        start++;
        continue;
      }
      // Pass 1: render child subtree into lv[0] cleared to transparent
      MBEncState ls;
      id<MTLRenderCommandEncoder> lenc = begin_pass_ex(cb, lv[0], p, buf, 1, 0, 0, 0, 0,
                                                       ox, oy, (float)pw / sc_f, (float)ph / sc_f, 0, pw, ph, &ls);
      int32_t cs = start + 1, cend_all = start + 1 + child_n;
      while (cs < cend_all) {
        int ctid = (int)mb_inst_tid(f + cs * MB_INST);
        int ck = (int)(f[cs * MB_INST + 5] + 0.5f);
        if (ck == 5 || ck == 6 || ck == 8 || ck == 9 || ck == 12 || ck == 14 || ck == 15 || ctid < 0) {
          cs++;
          continue;
        }
        int cown = has_own_pipe(ck);
        int32_t ce = cs + 1;
        while (ce < cend_all && (int)mb_inst_tid(f + ce * MB_INST) == ctid) {
          int kk = (int)(f[ce * MB_INST + 5] + 0.5f);
          if (kk == 5 || kk == 6 || kk == 8 || kk == 9 || kk == 12 || kk == 14 || kk == 15) break;
          if (cown ? kk != ck : has_own_pipe(kk)) break;
          ce++;
        }
        id<MTLTexture> ct = tex_of(ctid);
        if (ctid > MB_STREAM_TEX && !ct) { cs = ce; continue; }
        if (ctid > 0 && ctid <= MB_STREAM_TEX && !ct) encode_missing = 1;
        enc_pipe(&ls, cown ? kind_pipe(p, ck) : p);
        enc_tex1(&ls, ct ?: stand_tex);
        enc_gamut(&ls, gamut_flags_for_tex(ctid, 0));
        [lenc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:ce - cs baseInstance:cs];
        cs = ce;
      }
      [lenc endEncoding];
      // Pass 2: optional downsample + separable Gaussian blur
      int lw[4], lh[4];
      lw[0] = pw; lh[0] = ph;
      for (int j = 1; j <= 3; j++) { lw[j] = (lw[j - 1] + 1) / 2; lh[j] = (lh[j - 1] + 1) / 2; }
      float sp = blur_pt * sc_f;
      int lk = 0;
      if (sp >= 2.4f) lk = 1;
      while (lk < 3 && sp / (float)(1 << (lk + 1)) >= 2.0f) lk++;
      float sk_f = sp / (float)(1 << lk);
      float pre = lk > 0 ? 0.75f * (1.0f - powf(0.25f, (float)lk)) / 3.0f + 1.0f / 6.0f : 0.0f;
      float sg = sqrtf(fmaxf(sk_f * sk_f - pre, 0.0f));
      if (sp > 0.25f) {
        for (int j = 1; j <= lk; j++) {
          post_pass_ex(cb, lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, NULL, 0, NULL);
        }
        if (sg > 0.3f) {
          ensure_ltmp(lw[lk], lh[lk]);
          if (ltmp) {
            post_pass_ex(cb, lv[lk], lw[lk], lh[lk], ltmp, lw[lk], lh[lk], 2, sg, 1, 0, NULL, 0, NULL);
            post_pass_ex(cb, ltmp, lw[lk], lh[lk], lv[lk], lw[lk], lh[lk], 2, sg, 0, 1, NULL, 0, NULL);
          } else {
            encode_degraded = 1;
          }
        }
      } else {
        lk = 0;
      }
      // Pass 3: composite refracted & SDF-clipped foreground lens onto cur_target
      id<MTLTexture> ltex = lv[lk];
      gtex = ltex;
      aux_touched = 1;
      memset(&gu, 0, sizeof gu);
      float W = (float)ltex.width, H = (float)ltex.height, d_lv = (float)(1 << lk);
      gu.map[0] = sc_f / d_lv / W; gu.map[1] = sc_f / d_lv / H;
      gu.map[2] = -(ox * sc_f) / d_lv / W; gu.map[3] = -(oy * sc_f) / d_lv / H;
      gu.uvc[0] = 0.5f / W; gu.uvc[1] = 0.5f / H;
      gu.uvc[2] = ((float)lw[lk] - 0.5f) / W; gu.uvc[3] = ((float)lh[lk] - 0.5f) / H;
      enc = begin_cur_pass(cb, target, p, buf, bstack, bdepth, 0, r, g, b, alpha, &es);
      enc_pipe(&es, kind_pipe(p, 8));
      [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:start];
      start += 1 + child_n;
      continue;
    }
    // (a part's instance of no image that cannot reach its scissor left out before anything else is asked of it, so
    // a run starts at one that can; what each is drawn by is the same either way, those left out drawn by none)
    if (sc_on && bdepth == 0 && tid == 0 && !hole && !MB_ENC_PLAIN &&
        !inst_in_px_rect(f + (size_t)start * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) {
      start++;
      continue;
    }
    // (kinds without their own pipeline one run, as before)
    int own = tid >= 0 && has_own_pipe(kind);
    // (bare adaptive words a donor serves (donor_of below 0) a run of their own, drawn over its capture)
    int run_donor = (donor_of && tid >= 0) ? donor_of[start] : 0;
    // (a list's rects and words one run on rpipe_ui, as long as each is drawn by it the same: is_fast_ui_inst)
    int fast_ui = (tid == 0 && run_donor == 0 && ui_pipe && (kind == 0 || kind == 1)) ? is_fast_ui_inst(f, start) : 0;
    int fast_has_rect = fast_ui && kind == 0;
    int simple = (!fast_ui && cur_target == target && tid == 0 && kind == 0 && rect_pipe) ? is_simple_rect(f, start) : 0;
    int32_t end = start + 1;
    if (fast_ui) {
      while (end < count && (int)mb_inst_tid(f + end * MB_INST) == 0 && !(donor_of && donor_of[end] != 0) &&
             !(sc_on && bdepth == 0 && !inst_in_px_rect(f + (size_t)end * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) &&
             is_fast_ui_inst(f, end)) {
        if ((int)(f[end * MB_INST + 5] + 0.5f) == 0) fast_has_rect = 1;
        end++;
      }
    } else {
      while (end < count && (int)mb_inst_tid(f + end * MB_INST) == tid) {
        int k = (int)(f[end * MB_INST + 5] + 0.5f);
        if (k == 8 || k == 14 || k == 15) break;
        if ((k == 9) != hole || (own ? k != kind : tid >= 0 && has_own_pipe(k))) break;
        if (cur_target == target && tid == 0 && kind == 0 && rect_pipe && is_simple_rect(f, end) != simple) break;
        if (tid >= 0 && (donor_of ? donor_of[end] : 0) != run_donor) break;
        end++;
      }
    }
    if (tid < 0) {
      int new_capture = (tid != bound);
      aux_touched = 1;
      if (!levels_sized) {
        levels_sized = 1;
        size_levels_once(f, start, count, tw, th, parts, n_parts);
      }
      if (tid != bound) {
        Grab m;
        double key[7] = {target.width, target.height, at_scale, r, g, b, alpha};
        int known = 0, slot = -1, pre_outside = 0;
        if (cur_target == target) {
          for (int h = 0; h < pre_hits_n; h++) {
            if (pre_hits[h].start == start) {
              if (!grab_in_part(&pre_hits[h].grab)) {
                pre_outside = 1;
                shows = 0;
              } else {
                int hs = pre_hits[h].slot;
                if (slots[hs].valid && slot_bt[hs] && slots[hs].gen == pre_hits[h].gen) {
                  m = pre_hits[h].grab;
                  shows = 1;
                  known = 1;
                  slot = hs;
                }
              }
              break;
            }
          }
        }
        if (slot < 0 && !pre_outside && cur_target == target) {
          for (int h = 0; h < la_hits_n; h++) {
            if (la_hits[h].start == start) {
              int hs = la_hits[h].slot;
              if (slot_bt[hs] && slots[hs].gen == la_hits[h].gen) {
                m = la_hits[h].grab;
                shows = 1;
                known = 1;
                slot = hs;
              }
              break;
            }
          }
        }
        if (slot < 0 && !pre_outside) {
          shows = grab_of_with_donors(&m, f, start, end, count, tw, th, donor_of);
          // (a capture outside the part drawn: neither copied nor drawn, the blur kept as it was. One that meets it is
          // in it whole: the app's part takes in all a capture it reaches copies, @damage)
          shows = shows && grab_in_part(&m);
          if (shows && cur_target == target) {
            slot = mb_damage_slot(&damage_pins, start);
            if (slot < 0) {
              known = under_take(f, start, count, count, &m, tw, th);
              slot = known ? slot_same(&m, key) : -1;
            }
          }
        }
        AdPending ad_pend[MB_ADAPTIVE_MAX];
        int ad_n_upd = 0;
        double eff_ad_dt = (cur_target == target) ? ad_dt : -1.0;
        if (slot >= 0) {
          // what it sees is what a slot holds: shown on in this pass unless an adaptive slot needs a settle step
          if (tid != 0) slots[slot].tid = tid;
          kept_ok = 1;
          slot_show(&m, slot);
          ad_n_upd = ad_collect_and_match(at_win, f, start, end, count, &m, 0, slots[slot].gen, eff_ad_dt, ad_serial,
                                          ad_pend);
          // (the bare words after it whose state is not yet eased this frame: in a pass of their own too)
          int veil_n = eff_ad_dt >= 0.0 ? veil_wanted(at_win, f, end, count, (float)tid, ad_serial, donor_of) : 0;
          if (ad_n_upd > 0 || veil_n > 0) {
            [enc endEncoding];
            if (ad_n_upd > 0) ad_run_updates(cb, at_win, ad_pend, ad_n_upd, eff_ad_dt);
            if (veil_n > 0) veil_run_updates(cb, at_win, f, end, count, (float)tid, 0, eff_ad_dt, ad_serial, donor_of);
            ad_fill_gu(at_win);
            enc = begin_cur_pass(cb, target, p, buf, bstack, bdepth, 0, r, g, b, alpha, &es);
          } else {
            ad_fill_gu(at_win);
            [enc setVertexBytes:&gu length:sizeof gu atIndex:2];
            [enc setFragmentBytes:&gu length:sizeof gu atIndex:2];
            [enc setVertexTexture:gtex atIndex:2];
            [enc setFragmentTexture:gtex atIndex:2];
            id<MTLTexture> adt = (at_win && at_win->ad_tex[at_win->ad_cur]) ? at_win->ad_tex[at_win->ad_cur] : stand_tex;
            [enc setVertexTexture:adt atIndex:4];
            [enc setFragmentTexture:adt atIndex:4];
            bind_veil(enc);
          }
        } else if (shows) {
          [enc endEncoding];
          int bi_g = active_blur_index(bstack, bdepth);
          slot = slot_blur_ex(cb, cur_target, &m, frame_clock, 0, tid, bi_g >= 0 ? &bstack[bi_g] : NULL, tw, th);
          if (slot < 0 || !slot_bt[slot]) {
            encode_degraded = 1;
            shows = 0;
            kept_ok = 0;
            gtex = stand_tex;
            ad_fill_gu(at_win);
            enc = begin_cur_pass(cb, target, p, buf, bstack, bdepth, 0, r, g, b, alpha, &es);
          } else {
            // (an image drawn under it that had no texture yet: it comes under the same instances, so this blur is not
            // kept to be shown again as theirs)
            if (known && !encode_missing) slot_keep(slot, &m, key);
            kept_ok = slots[slot].valid;
            slot_show(&m, slot);
            ad_n_upd = ad_collect_and_match(at_win, f, start, end, count, &m, 1, slots[slot].gen, eff_ad_dt, ad_serial,
                                            ad_pend);
            int g_idx = -1;
            if (cur_target == target)
              for (int gi = 0; gi < groups_n; gi++)
                if (groups[gi].start == start) { g_idx = gi; break; }
            if (g_idx < 0) {
              if (ad_n_upd > 0) ad_run_updates(cb, at_win, ad_pend, ad_n_upd, eff_ad_dt);
              if (eff_ad_dt >= 0.0)
                veil_run_updates(cb, at_win, f, end, count, (float)tid, 1, eff_ad_dt, ad_serial, donor_of);
            } else {
              lookahead_capture(cb, cur_target, f, count, start, end, tid, g_idx, groups, groups_n, pre_hits, pre_hits_n,
                                la_hits, &la_hits_n, key, frame_clock, tw, th, eff_ad_dt, ad_serial, donor_of, ad_pend,
                                ad_n_upd);
            }
            ad_fill_gu(at_win);
            enc = begin_cur_pass(cb, target, p, buf, bstack, bdepth, 0, r, g, b, alpha, &es);
          }
        }
        bound = tid;
        // (a donor's capture kept for the bare words it serves further on, its slot pinned till the pass is done)
        if (shows && cur_target == target && slot >= 0 && slot < MB_GLASS_SLOTS && is_donor_elig_tid(tid) &&
            n_donors < MB_MAX_DONORS) {
          donor_slot_mask |= (1u << slot);
          donors[n_donors].tid = tid;
          donors[n_donors].slot_idx = slot;
          donors[n_donors].tex = slot_bt[slot];
          memcpy(donors[n_donors].map, gu.map, sizeof gu.map);
          memcpy(donors[n_donors].uvc, gu.uvc, sizeof gu.uvc);
          n_donors++;
        }
      }
      // merged liquid (merge > 0): the group as one shape, drawn once; unmerged liquid and frosted: each instance
      if (shows) {
        if (at_win && cur_target == target &&
            ad_advance_cur_mask(at_win, f, start, end, gu.gb, ad_serial, new_capture)) {
          ad_fill_gu(at_win);
          [enc setVertexBytes:&gu length:sizeof gu atIndex:2];
          [enc setFragmentBytes:&gu length:sizeof gu atIndex:2];
        }
        int merged_liquid = kind == 6 && f[start * MB_INST + 23] > 0.0f;
        int gkind = kind == 5 ? 5 : (kind == 6 ? (merged_liquid ? 6 : liquid_single_kind(f, start, end)) : -1);
        id<MTLRenderPipelineState> kp = kind_pipe(p, gkind);
        int is_prog = (kind == 5 && f[start * MB_INST + 22] < -0.5f);
        if ((kind == 6 || is_prog) && gu.misc[1] > 0.5f) {
          int32_t lim = merged_liquid ? start + 1 : end;
          float saved_through = gu.misc[1];
          for (int32_t j = start; j < lim; j++) {
            gu.misc[1] = 2.0f;
            [enc setVertexBytes:&gu length:sizeof gu atIndex:2];
            [enc setFragmentBytes:&gu length:sizeof gu atIndex:2];
            enc_pipe(&es, hopipe);
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:j];
            gu.misc[1] = saved_through;
            [enc setVertexBytes:&gu length:sizeof gu atIndex:2];
            [enc setFragmentBytes:&gu length:sizeof gu atIndex:2];
            enc_pipe(&es, kp);
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:j];
          }
        } else {
          enc_pipe(&es, kp);
          [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6
                  instanceCount:merged_liquid ? 1 : end - start baseInstance:start];
        }
      }
      start = end;
      continue;
    }
    // (a hole's image is its view's, packages/hostapi/src/host.pion view_tex_base + its id: the view is under the canvas here)
    id<MTLTexture> t = hole ? nil : tex_of(tid);
    // (a stream with no frame of its own yet, or lost: nothing, not the atlas)
    if (!hole && tid > MB_STREAM_TEX && !t) {
      start = end;
      continue;
    }
    if (!hole && tid > 0 && tid <= MB_STREAM_TEX && !t) encode_missing = 1;
    int cull_run = sc_on && bdepth == 0;
    int32_t first_hit = start;
    if (cull_run) {
      while (first_hit < end && !inst_in_px_rect(f + (size_t)first_hit * MB_INST, sx, sy, rx0, ry0, rx1, ry1))
        first_hit++;
      if (first_hit >= end) {
        start = end;
        continue;
      }
    }
    id<MTLRenderPipelineState> kp = fast_ui ? ui_pipe : (simple ? rect_pipe : (own ? kind_pipe(p, kind) : p));
    enc_pipe(&es, hole ? hopipe : kp);
    // (a run of one kind of its own other than rects (0) and shadows (2) has nothing drawn in strips: bands.h
    // mb_band_kind; a hole neither, nor a run of rpipe_ui's of words alone)
    int no_band = hole || (fast_ui && !fast_has_rect) || (own && kind != 0 && kind != 2 && !MB_ENC_PLAIN);
    // (bare words a donor serves: drawn over its capture, the one shown put back after)
    int swapped_donor = 0;
    float prev_map_d[4], prev_uvc_d[4];
    if (run_donor < 0) {
      for (int di = 0; di < n_donors; di++) {
        if (donors[di].tid != run_donor || !donors[di].tex) continue;
        memcpy(prev_map_d, gu.map, sizeof gu.map);
        memcpy(prev_uvc_d, gu.uvc, sizeof gu.uvc);
        memcpy(gu.map, donors[di].map, sizeof gu.map);
        memcpy(gu.uvc, donors[di].uvc, sizeof gu.uvc);
        [enc setVertexBytes:&gu length:sizeof gu atIndex:2];
        [enc setFragmentBytes:&gu length:sizeof gu atIndex:2];
        [enc setVertexTexture:donors[di].tex atIndex:2];
        [enc setFragmentTexture:donors[di].tex atIndex:2];
        swapped_donor = 1;
        aux_touched = 1;
        break;
      }
    }
    enc_tex1(&es, t ?: stand_tex);
    enc_gamut(&es, gamut_flags_for_tex(tid, hole));
    int bi_draw = active_blur_index(bstack, bdepth);
    int draw_ox = bi_draw >= 0 ? bstack[bi_draw].ox_px : 0;
    int draw_oy = bi_draw >= 0 ? bstack[bi_draw].oy_px : 0;
    if (!cull_run) {
      if (no_band) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6
                           instanceCount:end - start baseInstance:start];
      else draw_banded(&es, kp, f, start, end, count, tw, th, draw_ox, draw_oy);
    } else {
      // only the stretches of the run that can reach the scissor, a gap of fewer than MB_CULL_SPLIT_GAP left out
      int32_t cur = first_hit;
      while (cur < end) {
        int32_t lo = cur, hi = cur + 1;
        for (int32_t j = cur + 1; j < end; j++) {
          if (inst_in_px_rect(f + (size_t)j * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) {
            hi = j + 1;
          } else if (j - hi + 1 >= MB_CULL_SPLIT_GAP) {
            break;
          }
        }
        if (no_band) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6
                             instanceCount:hi - lo baseInstance:lo];
        else draw_banded(&es, kp, f, lo, hi, count, tw, th, draw_ox, draw_oy);
        cur = hi;
        while (cur < end && !inst_in_px_rect(f + (size_t)cur * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) cur++;
      }
    }
    if (swapped_donor) {
      memcpy(gu.map, prev_map_d, sizeof gu.map);
      memcpy(gu.uvc, prev_uvc_d, sizeof gu.uvc);
      [enc setVertexBytes:&gu length:sizeof gu atIndex:2];
      [enc setFragmentBytes:&gu length:sizeof gu atIndex:2];
      [enc setVertexTexture:(gtex ?: stand_tex) atIndex:2];
      [enc setFragmentTexture:(gtex ?: stand_tex) atIndex:2];
    }
    start = end;
  }
  }
  encode_missing |= missing_before;
  donor_slot_mask = 0;
  lookahead_slot_mask = 0;
  [enc endEncoding];
  // (the slots shown in this frame too, now that it is encoded: the command buffer holds what it draws with)
  if (levels_sized && slots_total_bytes() > MB_GLASS_CACHE_MAX_BYTES) slots_evict_budget(-1, frame_clock, 1);
  sc_on = 0;
}

static int damage_capture(const float *f, int32_t start, int32_t end, int32_t count, int32_t pieces,
                            const double *key, double *bounds) {
  Grab m;
  int tw = (int)key[0], th = (int)key[1];
  if (!grab_of_with_donors(&m, f, start, end, count, tw, th, active_donor_of())) return 0;
  if (bounds) {
    bounds[0] = m.px0 / at_scale; bounds[1] = m.py0 / at_scale;
    bounds[2] = (m.px0 + m.w) / at_scale; bounds[3] = (m.py0 + m.h) / at_scale;
    return 1;
  }
  if (!under_take(f, start, count, pieces, &m, tw, th)) return 0;
  int slot = slot_same(&m, key);
  return slot >= 0 && slot_bt[slot] && mb_damage_pin(&damage_pins, start, slot, MB_GLASS_SLOTS - MB_MAX_DONORS - 1);
}

// Rectangles (x, y, width, height in points) cut to [0, width] x [0, height], those left empty taken out: as
// glass_damage.h mb_glass_damage_plan_in does before it looks for glass.
static void mb_parts_cut_to(double rects[][4], int *pn, double width, double height) {
  int n = *pn;
  if (n <= 0) {
    *pn = 0;
    return;
  }
  int kept = 0;
  for (int i = 0; i < n; i++) {
    double x0 = fmax(0.0, rects[i][0]), y0 = fmax(0.0, rects[i][1]);
    double x1 = fmin(width, rects[i][0] + rects[i][2]);
    double y1 = fmin(height, rects[i][1] + rects[i][3]);
    if (x1 <= x0 || y1 <= y0) continue;
    rects[kept][0] = x0; rects[kept][1] = y0;
    rects[kept][2] = x1 - x0; rects[kept][3] = y1 - y0;
    kept++;
  }
  *pn = kept;
}

// The frame in `buf` drawn into `target`, only its parts said to differ (`d`, take_parts) where it holds the frame
// before (`kept`), all in one pass (encode_rects), else whole: how many parts (-1 whole, 0 none).
static int draw_parts(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLBuffer> buf, int32_t count, double r,
                      double g, double b, double alpha, int kept, const MBDirty *d, double ad_dt, uint64_t ad_serial) {
  MBDirty expanded = *d;
  float *fb = (float *)buf.contents;
  // (the bare words' slots in their place, in the frame's own buffer (shared, read once this is committed), and the
  // frame's donors, once a frame: the damage closed over them below and every part's pass use the same)
  if (at_win && ad_dt >= 0.0 && !at_frame_no_veil) veil_assign(at_win, fb, count, ad_serial);
  if (at_frame_no_glass) {
    donor_plan_ok = 0;
    donor_elig_n = 0;
    donor_delegated_count = 0;
  } else {
    compute_donor_plan(fb, count, (float)(at_w > 0.0 ? at_w : (double)target.width / (at_scale > 0.0 ? at_scale : 1.0)),
                       (float)(at_h > 0.0 ? at_h : (double)target.height / (at_scale > 0.0 ? at_scale : 1.0)),
                       (float)at_scale);
  }
  donor_plan_ready = 1;
  double key[7] = {target.width, target.height, at_scale, r, g, b, alpha};
  damage_pins.mask = 0;
  if (expanded.told && !expanded.whole && kept && !pictures_missing) {
    if (at_frame_no_glass && !MB_ENC_PLAIN) {
      // (no glass in the frame, slot 20 below 0 nowhere: what mb_glass_damage_plan comes to then, the parts cut to
      // the target and the empty left out, without its pass over every instance)
      mb_parts_cut_to(expanded.r, &expanded.n, target.width / at_scale, target.height / at_scale);
    } else {
      MB_TEST_COUNT(mb_test_glass_damage_scans);
      if (!mb_glass_damage_plan(fb, count, expanded.r, &expanded.n, target.width / at_scale, target.height / at_scale,
                                at_scale, active_donor_of(), expanded.glass_closure ? NULL : damage_capture, key, NULL))
        expanded.whole = 1;
    }
  }
  MTLScissorRect parts[MB_PARTS];
  int n = take_parts(&expanded, (int)target.width, (int)target.height, kept, parts);
  draw_parts_degraded = 0;
  if (n != 0) {
    encode_rects(cb, target, mpipe, buf, count, r, g, b, alpha, n < 0 ? NULL : parts, n, ad_dt, ad_serial);
    pictures_missing = encode_missing;
    draw_parts_degraded = encode_degraded;
  }
  damage_pins.mask = 0;
  donor_plan_ready = 0;
  return n;
}

static void write_ground(float *gr, double r, double g, double b, float ga) {
  memset(gr, 0, MB_INST * sizeof(float));
  gr[0] = -16.0f; gr[1] = -16.0f; gr[2] = (float)at_w + 32.0f; gr[3] = (float)at_h + 32.0f;
  gr[8] = (float)r * ga; gr[9] = (float)g * ga; gr[10] = (float)b * ga; gr[11] = ga;
  gr[16] = -1e9f; gr[17] = -1e9f; gr[18] = 1e9f; gr[19] = 1e9f;
}

static void ad_begin_frame(MBRenderWin *w, double ad_dt, uint64_t ad_serial) {
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    MBAdSlot *s = &w->ad_slots[i];
    if (!s->active || s->since_serial == ad_serial) continue;
    if (ad_dt > 0.0) s->since_change = fmin(s->since_change + ad_dt, 1.0);
    s->since_serial = ad_serial;
  }
}

// Shared custom fragment shader compilation and encoding (used by standalone apple_render.m
// and remote iv_metal.m). Distinct ObjC class names keep both units linkable in tests.
#ifdef MB_REMOTE_UPLOAD
#define MB_CUSTOM_SHADER IVCustomShader
#else
#define MB_CUSTOM_SHADER MBCustomShader
#endif

@interface MB_CUSTOM_SHADER : NSObject {
 @public
  id<MTLFunction> vert;
  id<MTLFunction> frag;
  id<MTLRenderPipelineState> pipe_u8;
  id<MTLRenderPipelineState> pipe_f16;
  NSString *source;
}
@end
@implementation MB_CUSTOM_SHADER
@end

static id<MTLRenderPipelineState> custom_shader_pipe(MB_CUSTOM_SHADER *sh, MTLPixelFormat fmt, NSError **err_out) {
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = sh->vert;
  pd.fragmentFunction = sh->frag;
  pd.colorAttachments[0].pixelFormat = fmt;
  pd.colorAttachments[0].blendingEnabled = NO;
  NSError *err = nil;
  id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!p && err_out) *err_out = err;
  return p;
}

static MB_CUSTOM_SHADER *custom_shader_compile(const char *msl, size_t msl_len, NSError **err_out) {
  if (!dev || !msl || !msl_len) return nil;
  static NSString *const kPrefix =
      @"#include <metal_stdlib>\n"
      @"using namespace metal;\n"
      @"struct _InvarU { float4 res; float4 u[16]; };\n"
      @"vertex float4 _invar_vs(uint vid [[vertex_id]]) {\n"
      @"  float2 c = float2(vid == 1 ? 3.0 : -1.0, vid == 2 ? 3.0 : -1.0);\n"
      @"  return float4(c, 0.0, 1.0);\n"
      @"}\n"
      @"struct _InvarCtx {\n"
      @"  float2 invar_res;\n"
      @"  _InvarU _iu_val;\n"
      @"  texture2d<float> _t0;\n"
      @"  texture2d<float> _t1;\n"
      @"  texture2d<float> _t2;\n"
      @"  texture2d<float> _t3;\n"
      @"  sampler _s, _s_lod;\n"
      @"  float4 invar_u(int i) { return _iu_val.u[clamp(i, 0, 15)]; }\n"
      @"  float4 invar_tex0(float2 uv) { return _t0.sample(_s, uv, level(0.0)); }\n"
      @"  float4 invar_tex0_lod(float2 uv, float lod) { return _t0.sample(_s_lod, uv, level(lod)); }\n"
      @"  float4 invar_tex1(float2 uv) { return _t1.sample(_s, uv, level(0.0)); }\n"
      @"  float4 invar_tex1_lod(float2 uv, float lod) { return _t1.sample(_s_lod, uv, level(lod)); }\n"
      @"  float4 invar_tex2(float2 uv) { return _t2.sample(_s, uv, level(0.0)); }\n"
      @"  float4 invar_tex2_lod(float2 uv, float lod) { return _t2.sample(_s_lod, uv, level(lod)); }\n"
      @"  float4 invar_tex3(float2 uv) { return _t3.sample(_s, uv, level(0.0)); }\n"
      @"  float4 invar_tex3_lod(float2 uv, float lod) { return _t3.sample(_s_lod, uv, level(lod)); }\n"
      @"  float invar_mod(float x, float y) { return x - y * floor(x / y); }\n"
      @"  float2 invar_mod(float2 x, float y) { return x - y * floor(x / y); }\n"
      @"  float2 invar_mod(float2 x, float2 y) { return x - y * floor(x / y); }\n"
      @"  float3 invar_mod(float3 x, float y) { return x - y * floor(x / y); }\n"
      @"  float3 invar_mod(float3 x, float3 y) { return x - y * floor(x / y); }\n"
      @"  float4 invar_mod(float4 x, float y) { return x - y * floor(x / y); }\n"
      @"  float4 invar_mod(float4 x, float4 y) { return x - y * floor(x / y); }\n";
  static NSString *const kSuffix =
      @"\n};\n"
      @"fragment float4 _invar_fs(float4 pos [[position]],\n"
      @"    constant _InvarU &_iu [[buffer(0)]],\n"
      @"    texture2d<float> _t0 [[texture(0)]],\n"
      @"    texture2d<float> _t1 [[texture(1)]],\n"
      @"    texture2d<float> _t2 [[texture(2)]],\n"
      @"    texture2d<float> _t3 [[texture(3)]]) {\n"
      @"  constexpr sampler _s(filter::linear, address::clamp_to_edge);\n"
      @"  constexpr sampler _s_lod(filter::linear, mip_filter::linear, address::clamp_to_edge);\n"
      @"  _InvarCtx _ctx { _iu.res.xy, _iu, _t0, _t1, _t2, _t3, _s, _s_lod };\n"
      @"  return _ctx.invar_frag(pos.xy / _iu.res.xy);\n"
      @"}\n";
  NSString *body = [[NSString alloc] initWithBytes:msl length:msl_len encoding:NSUTF8StringEncoding];
  if (!body) return nil;
  // All inputs affecting (vert, frag, pipe_u8) are (dev, body): kPrefix/kSuffix, entry points
  // (_invar_vs/_invar_fs), BGRA8Unorm, blendingEnabled=NO, sampleCount=1, and options=nil are fixed.
  id<MTLDevice> d = dev;
  MB_CUSTOM_SHADER *cached = nil;
  os_unfair_lock_lock(&pipe_cache_mu);
  if (d && pipe_cache.custom_dev == d && pipe_cache.custom_shaders) {
    cached = (MB_CUSTOM_SHADER *)pipe_cache.custom_shaders[body];
    if (cached && pipe_cache.custom_order) {
      [pipe_cache.custom_order removeObject:body];
      [pipe_cache.custom_order addObject:body];
    }
  }
  os_unfair_lock_unlock(&pipe_cache_mu);
  if (cached) {
#ifdef IV_METAL_TEST_STATS
    atomic_fetch_add_explicit(&mb_stat_custom_hits, 1, memory_order_relaxed);
#endif
    MB_CUSTOM_SHADER *sh = [MB_CUSTOM_SHADER new];
    sh->vert = cached->vert;
    sh->frag = cached->frag;
    sh->pipe_u8 = cached->pipe_u8;
    sh->source = cached->source;
    // Leave pipe_f16 per-wrapper (nil) so concurrent callers never race on lazy float16 creation.
    return sh;
  }
#ifdef IV_METAL_TEST_STATS
  atomic_fetch_add_explicit(&mb_stat_custom_misses, 1, memory_order_relaxed);
#endif
  NSString *src = [NSString stringWithFormat:@"%@%@%@", kPrefix, body, kSuffix];
  NSError *err = nil;
  id<MTLLibrary> lib = [d newLibraryWithSource:src options:nil error:&err];
  if (!lib) {
    if (err_out) *err_out = err;
    return nil;
  }
  id<MTLFunction> vf = [lib newFunctionWithName:@"_invar_vs"];
  id<MTLFunction> ff = [lib newFunctionWithName:@"_invar_fs"];
  if (!vf || !ff) return nil;
  MB_CUSTOM_SHADER *sh = [MB_CUSTOM_SHADER new];
  sh->vert = vf;
  sh->frag = ff;
  sh->source = body;
  sh->pipe_u8 = custom_shader_pipe(sh, MTLPixelFormatBGRA8Unorm, err_out);
  if (!sh->pipe_u8) return nil;
  MB_CUSTOM_SHADER *tpl = [MB_CUSTOM_SHADER new];
  tpl->vert = vf;
  tpl->frag = ff;
  tpl->pipe_u8 = sh->pipe_u8;
  tpl->source = body;
  os_unfair_lock_lock(&pipe_cache_mu);
  if (pipe_cache.custom_dev != d || !pipe_cache.custom_shaders || !pipe_cache.custom_order) {
    pipe_cache.custom_dev = d;
    pipe_cache.custom_shaders = [NSMutableDictionary new];
    pipe_cache.custom_order = [NSMutableArray new];
  }
  if (pipe_cache.custom_shaders[body]) {
    [pipe_cache.custom_order removeObject:body];
  } else if (pipe_cache.custom_order.count >= MB_CUSTOM_SHADER_CACHE_CAP) {
    NSString *evict = pipe_cache.custom_order[0];
    [pipe_cache.custom_order removeObjectAtIndex:0];
    [pipe_cache.custom_shaders removeObjectForKey:evict];
  }
  pipe_cache.custom_shaders[body] = tpl;
  [pipe_cache.custom_order addObject:body];
  os_unfair_lock_unlock(&pipe_cache_mu);
  return sh;
}

static BOOL custom_shader_encode(id<MTLCommandBuffer> cb, MB_CUSTOM_SHADER *sh, id<MTLTexture> dst,
                                 int phys_w, int phys_h, const float *uniforms, int n_uniforms,
                                 id<MTLTexture> const in_tex[4], BOOL want_f16, BOOL mips) {
  if (!cb || !sh || !dst || phys_w <= 0 || phys_h <= 0) return NO;
  id<MTLRenderPipelineState> pipe = want_f16 ? sh->pipe_f16 : sh->pipe_u8;
  if (!pipe && want_f16) {
    sh->pipe_f16 = custom_shader_pipe(sh, MTLPixelFormatRGBA16Float, NULL);
    pipe = sh->pipe_f16;
  }
  if (!pipe) return NO;
  float ubuf[4 + 64];
  memset(ubuf, 0, sizeof ubuf);
  ubuf[0] = (float)phys_w;
  ubuf[1] = (float)phys_h;
  int nu = n_uniforms > 64 ? 64 : (n_uniforms < 0 ? 0 : n_uniforms);
  if (nu > 0 && uniforms) memcpy(ubuf + 4, uniforms, (size_t)nu * sizeof(float));

  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = dst;
  rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;

  id<MTLRenderCommandEncoder> enc = MB_CORE_ENCODER([cb renderCommandEncoderWithDescriptor:rp]);
  if (!enc) return NO;
  [enc setViewport:(MTLViewport){0.0, 0.0, (double)phys_w, (double)phys_h, 0.0, 1.0}];
  [enc setRenderPipelineState:pipe];
  [enc setFragmentBytes:ubuf length:sizeof ubuf atIndex:0];
  for (int i = 0; i < 4; i++) {
    [enc setFragmentTexture:(in_tex && in_tex[i]) ? in_tex[i] : stand_tex atIndex:(NSUInteger)i];
  }
  [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [enc endEncoding];
  if (mips) {
    id<MTLBlitCommandEncoder> blit = MB_CORE_ENCODER([cb blitCommandEncoder]);
    if (!blit) return NO;
    [blit generateMipmapsForTexture:dst];
    [blit endEncoding];
  }
  return YES;
}

static id<MTLRenderPipelineState> apple_mesh_pipes[7];
static int apple_mesh_ready = 0;  // 0 = untried, 1 = ready, -1 = compile failed

static void apple_mesh_reset_pipes(void) {
  for (int i = 0; i < 7; i++) apple_mesh_pipes[i] = nil;
  apple_mesh_ready = 0;
}

static int apple_mesh_ensure_pipes(void) {
  if (apple_mesh_ready > 0) return 1;
  if (apple_mesh_ready < 0) return 0;
  if (!dev) return 0;
  // All inputs affecting kMeshMSL and apple_mesh_pipes[0..6] are (dev, static constants).
  id<MTLDevice> mesh_dev = dev;
  BOOL mesh_hit = NO;
  os_unfair_lock_lock(&pipe_cache_mu);
  if (pipe_cache.mesh_dev == mesh_dev && pipe_cache.mesh_pipes[0] != nil) {
    for (int i = 0; i < 7; i++) apple_mesh_pipes[i] = pipe_cache.mesh_pipes[i];
    mesh_hit = YES;
  }
  os_unfair_lock_unlock(&pipe_cache_mu);
  if (mesh_hit) {
#ifdef IV_METAL_TEST_STATS
    atomic_fetch_add_explicit(&mb_stat_mesh_hits, 1, memory_order_relaxed);
#endif
    apple_mesh_ready = 1;
    return 1;
  }
#ifdef IV_METAL_TEST_STATS
  atomic_fetch_add_explicit(&mb_stat_mesh_misses, 1, memory_order_relaxed);
#endif
  static NSString *const kMeshMSL =
      @"#include <metal_stdlib>\n"
      @"using namespace metal;\n"
      @"struct MeshV { packed_float2 pos; packed_float2 uv; };\n"
      @"struct MeshU { float4 view; float4 sel1; float4 sel2; float4 tintAlpha; float4 params; };\n"
      @"struct MeshOut { float4 pos [[position]]; float2 uv; float2 scr; };\n"
      @"vertex MeshOut _invar_mesh_vs(uint vid [[vertex_id]],\n"
      @"    const device MeshV *verts [[buffer(0)]],\n"
      @"    constant MeshU &u [[buffer(1)]]) {\n"
      @"  MeshV v = verts[vid];\n"
      @"  float2 p = float2((v.pos.x - u.view.x) * u.view.z, -(v.pos.y - u.view.y) * u.view.w);\n"
      @"  MeshOut o;\n"
      @"  o.pos = float4(p, 0.0, 1.0);\n"
      @"  o.uv = v.uv;\n"
      @"  o.scr = float2(p.x * 0.5 + 0.5, 0.5 - p.y * 0.5);\n"
      @"  return o;\n"
      @"}\n"
      @"fragment float4 _invar_mesh_fs(MeshOut in [[stage_in]],\n"
      @"    constant MeshU &u [[buffer(0)]],\n"
      @"    texture2d<float> t0 [[texture(0)]],\n"
      @"    texture2d<float> t1 [[texture(1)]]) {\n"
      @"  constexpr sampler s(filter::linear, mip_filter::linear, address::clamp_to_edge);\n"
      @"  float4 c = u.params.y > 0.5 ? t0.sample(s, in.uv) : float4(1.0);\n"
      @"  c = float4(c.rgb * u.tintAlpha.rgb, c.a);\n"
      @"  float mode = u.params.x;\n"
      @"  float alpha = u.tintAlpha.a;\n"
      @"  if (mode > 1.5) {\n"
      @"    float a = c.a * alpha;\n"
      @"    return float4(a, a, a, a);\n"
      @"  }\n"
      @"  float f = 1.0;\n"
      @"  float s1 = dot(u.sel1, float4(1.0));\n"
      @"  float s2 = dot(u.sel2, float4(1.0));\n"
      @"  if (s1 > 0.5 || s2 > 0.5) {\n"
      @"    float4 m = t1.sample(s, clamp(in.scr, float2(0.0), float2(1.0)));\n"
      @"    if (s1 > 0.5) f *= dot(m, u.sel1);\n"
      @"    if (s2 > 0.5) f *= dot(m, u.sel2);\n"
      @"  }\n"
      @"  c *= alpha * f;\n"
      @"  if (mode > 0.5) {\n"
      @"    return float4(float3(1.0 - c.a) + c.rgb, 1.0);\n"
      @"  }\n"
      @"  return c;\n"
      @"}\n";
  NSError *err = nil;
  id<MTLLibrary> lib = [dev newLibraryWithSource:kMeshMSL options:nil error:&err];
  if (!lib) {
    NSLog(@"mesh shader compile failed: %@", err);
    apple_mesh_ready = -1;
    return 0;
  }
  id<MTLFunction> vf = [lib newFunctionWithName:@"_invar_mesh_vs"];
  id<MTLFunction> ff = [lib newFunctionWithName:@"_invar_mesh_fs"];
  if (!vf || !ff) {
    apple_mesh_ready = -1;
    return 0;
  }
  static const MTLColorWriteMask kMasks[4] = {
      MTLColorWriteMaskRed,
      MTLColorWriteMaskGreen,
      MTLColorWriteMaskBlue,
      MTLColorWriteMaskAlpha,
  };
  for (int i = 0; i < 7; i++) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = vf;
    d.fragmentFunction = ff;
    MTLRenderPipelineColorAttachmentDescriptor *ca = d.colorAttachments[0];
    ca.pixelFormat = MTLPixelFormatBGRA8Unorm;
    ca.blendingEnabled = YES;
    ca.writeMask = MTLColorWriteMaskAll;
    if (i == 0) {
      ca.sourceRGBBlendFactor = MTLBlendFactorOne;
      ca.destinationRGBBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
      ca.rgbBlendOperation = MTLBlendOperationAdd;
      ca.sourceAlphaBlendFactor = MTLBlendFactorOne;
      ca.destinationAlphaBlendFactor = MTLBlendFactorOneMinusSourceAlpha;
      ca.alphaBlendOperation = MTLBlendOperationAdd;
    } else if (i == 1) {
      ca.sourceRGBBlendFactor = MTLBlendFactorDestinationColor;
      ca.destinationRGBBlendFactor = MTLBlendFactorZero;
      ca.rgbBlendOperation = MTLBlendOperationAdd;
      ca.sourceAlphaBlendFactor = MTLBlendFactorZero;
      ca.destinationAlphaBlendFactor = MTLBlendFactorOne;
      ca.alphaBlendOperation = MTLBlendOperationAdd;
    } else if (i == 2) {
      ca.sourceRGBBlendFactor = MTLBlendFactorOne;
      ca.destinationRGBBlendFactor = MTLBlendFactorOne;
      ca.rgbBlendOperation = MTLBlendOperationAdd;
      ca.sourceAlphaBlendFactor = MTLBlendFactorOne;
      ca.destinationAlphaBlendFactor = MTLBlendFactorOne;
      ca.alphaBlendOperation = MTLBlendOperationAdd;
    } else {
      ca.sourceRGBBlendFactor = MTLBlendFactorOne;
      ca.destinationRGBBlendFactor = MTLBlendFactorOne;
      ca.rgbBlendOperation = MTLBlendOperationMax;
      ca.sourceAlphaBlendFactor = MTLBlendFactorOne;
      ca.destinationAlphaBlendFactor = MTLBlendFactorOne;
      ca.alphaBlendOperation = MTLBlendOperationMax;
      ca.writeMask = kMasks[i - 3];
    }
    apple_mesh_pipes[i] = [dev newRenderPipelineStateWithDescriptor:d error:&err];
    if (!apple_mesh_pipes[i]) {
      NSLog(@"mesh pipeline %d failed: %@", i, err);
      apple_mesh_reset_pipes();
      apple_mesh_ready = -1;
      return 0;
    }
  }
  os_unfair_lock_lock(&pipe_cache_mu);
  pipe_cache.mesh_dev = mesh_dev;
  for (int i = 0; i < 7; i++) pipe_cache.mesh_pipes[i] = apple_mesh_pipes[i];
  os_unfair_lock_unlock(&pipe_cache_mu);
  apple_mesh_ready = 1;
  return 1;
}

static BOOL mesh_batch_encode(id<MTLCommandBuffer> cb, id<MTLTexture> dst,
                              int phys_w, int phys_h, BOOL clear_dst,
                              id<MTLBuffer> vbuf, int32_t n_verts,
                              id<MTLBuffer> ibuf, int32_t n_indices,
                              const float *cmds, int32_t n_cmds,
                              __unsafe_unretained id<MTLTexture> const *tex0s,
                              __unsafe_unretained id<MTLTexture> const *tex1s) {
  if (!cb || !dst || phys_w <= 0 || phys_h <= 0) return NO;
  if (n_cmds > 0 && !apple_mesh_ensure_pipes()) return NO;
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = dst;
  rp.colorAttachments[0].loadAction = clear_dst ? MTLLoadActionClear : MTLLoadActionLoad;
  rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;

  id<MTLRenderCommandEncoder> enc = MB_CORE_ENCODER([cb renderCommandEncoderWithDescriptor:rp]);
  if (!enc) return NO;
  [enc setViewport:(MTLViewport){0.0, 0.0, (double)phys_w, (double)phys_h, 0.0, 1.0}];
  [enc setCullMode:MTLCullModeNone];
  if (vbuf && ibuf && cmds && n_cmds > 0) {
    [enc setVertexBuffer:vbuf offset:0 atIndex:0];
    int cur_bm = -1;
    for (int32_t i = 0; i < n_cmds; i++) {
      const float *c = cmds + (size_t)i * 24;
      int32_t io = (int32_t)c[0];
      int32_t ic = (int32_t)c[1];
      int32_t bv = (int32_t)c[2];
      if (ic < 3 || io < 0 || ic > n_indices - io || bv < 0 || bv >= n_verts) continue;
      int32_t t0 = (int32_t)c[3];
      int32_t bm = (int32_t)c[5];
      if (bm < 0 || bm > 6) bm = 0;
      if (bm != cur_bm) {
        [enc setRenderPipelineState:apple_mesh_pipes[bm]];
        cur_bm = bm;
      }
      float u[20];
      u[0] = c[8];  u[1] = c[9];  u[2] = c[10]; u[3] = c[11];
      u[4] = c[12]; u[5] = c[13]; u[6] = c[14]; u[7] = c[15];
      u[8] = c[16]; u[9] = c[17]; u[10] = c[18]; u[11] = c[19];
      u[12] = c[20]; u[13] = c[21]; u[14] = c[22]; u[15] = c[7];
      u[16] = c[6]; u[17] = t0 > 0 ? 1.0f : 0.0f; u[18] = 0.0f; u[19] = 0.0f;
      [enc setVertexBytes:u length:sizeof u atIndex:1];
      [enc setFragmentBytes:u length:sizeof u atIndex:0];
      id<MTLTexture> tex0 = (tex0s && tex0s[i]) ? tex0s[i] : stand_tex;
      id<MTLTexture> tex1 = (tex1s && tex1s[i]) ? tex1s[i] : stand_tex;
      [enc setFragmentTexture:tex0 atIndex:0];
      [enc setFragmentTexture:tex1 atIndex:1];
      [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                      indexCount:(NSUInteger)ic
                       indexType:MTLIndexTypeUInt32
                     indexBuffer:ibuf
               indexBufferOffset:(NSUInteger)io * sizeof(uint32_t)
                   instanceCount:1
                      baseVertex:(NSInteger)bv
                    baseInstance:0];
    }
  }
  [enc endEncoding];
  return YES;
}

static void layer_render_encode(id<MTLCommandBuffer> cb, id<MTLTexture> tex, id<MTLBuffer> buf,
                                int32_t count, int32_t phys_w, int32_t phys_h, double scale,
                                MBRenderWin *win) {
  double saved_w = at_w, saved_h = at_h, saved_scale = at_scale;
  int saved_through_n = at_through_n;
  int saved_clear_bg = at_clear_bg;
  MBRenderWin *saved_win = at_win;
  at_w = (double)phys_w / scale;
  at_h = (double)phys_h / scale;
  at_scale = scale;
  at_through_n = 0;
  at_clear_bg = 0;
  at_win = win;
  encode_rects(cb, tex, rpipe_off, buf, count, 0.0, 0.0, 0.0, 0.0, NULL, -1, -1.0, 0);
  at_w = saved_w;
  at_h = saved_h;
  at_scale = saved_scale;
  at_through_n = saved_through_n;
  at_clear_bg = saved_clear_bg;
  at_win = saved_win;
}

#include "gpu3d_exec.h"

// As many pipeline jobs at once as there are cores: each waits on the system's compiler, and one apiece on a global
// queue would take the threads other work of the app waits for.
static int apple_gpu3d_spawn(void (*fn)(void *arg), void *arg) {
  static NSOperationQueue *jobs;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    jobs = [NSOperationQueue new];
    jobs.name = @"invar.gpu3d.pipelines";
    jobs.qualityOfService = NSQualityOfServiceUserInitiated;
    jobs.maxConcurrentOperationCount = MAX(2, (NSInteger)NSProcessInfo.processInfo.activeProcessorCount);
  });
  [jobs addOperationWithBlock:^{ fn(arg); }];
  return 1;
}

static int apple_gpu3d_fmt_from_mtl(MTLPixelFormat fmt) {
  switch (fmt) {
    case MTLPixelFormatRGBA8Unorm: return MB_GPU3D_FMT_RGBA8_UNORM;
    case MTLPixelFormatRGBA8Unorm_sRGB: return MB_GPU3D_FMT_RGBA8_UNORM_SRGB;
    case MTLPixelFormatRG16Float: return MB_GPU3D_FMT_RG16_FLOAT;
    case MTLPixelFormatRGBA16Float: return MB_GPU3D_FMT_RGBA16_FLOAT;
    case MTLPixelFormatRGBA32Float: return MB_GPU3D_FMT_RGBA32_FLOAT;
    case MTLPixelFormatBGRA8Unorm: return MB_GPU3D_FMT_BGRA8_UNORM;
    default: return MB_GPU3D_FMT_NONE;
  }
}

static int apple_gpu3d_fill_host_tex(id<MTLTexture> t, mb_gpu3d_host_texture *out) {
  if (!t || !out) return 0;
  int fmt = apple_gpu3d_fmt_from_mtl(t.pixelFormat);
  if (fmt == MB_GPU3D_FMT_NONE) return 0;
  memset(out, 0, sizeof(*out));
  out->struct_size = (uint32_t)sizeof(*out);
  out->texture = (__bridge void *)t;
  out->w = (int)t.width;
  out->h = (int)t.height;
  out->fmt = fmt;
  out->levels = (int)t.mipmapLevelCount;
  return 1;
}

static int32_t apple_gpu3d_pass_encode(mb_gpu3d_exec *ex, int32_t target_layer_id, id<MTLTexture> dst,
                                       int target_is_new, int depth_fmt, int samples, BOOL mips,
                                       const uint8_t *pass_bytes, int64_t pass_len,
                                       mb_gpu3d_lookup_tex_fn lookup, void *lookup_ctx,
                                       id<MTLCommandBuffer> cb) {
  if (!ex || !dst || !cb || !pass_bytes || pass_len <= 0) return 0;
  mb_gpu3d_host_texture target_htex;
  if (!apple_gpu3d_fill_host_tex(dst, &target_htex)) return 0;
  int32_t ok = mb_gpu3d_exec_pass(ex, target_layer_id, &target_htex, target_is_new, depth_fmt, samples,
                                  pass_bytes, pass_len, lookup, lookup_ctx, (__bridge void *)cb);
  if (ok && mips) {
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    if (!blit) {
      mb_gpu3d_exec_invalidate_layer(ex, target_layer_id);
      return 0;
    }
    [blit generateMipmapsForTexture:dst];
    [blit endEncoding];
  }
  return ok;
}
