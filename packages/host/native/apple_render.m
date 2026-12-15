// Metal renderer: one instanced quad per scene instance (some drawn in strips: bands.h), by one shader made a pipeline
// for each kind it draws most (kind_pipe).
#import "apple.h"
#include "frame_snap_ids.h"
#include "corner_sl.h"
#include "contained.h"
#include "bands.h"
#include "groups.h"
#include "atlas_pages.h"
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#include <os/lock.h>
#include <pthread.h>
#include <stdatomic.h>
#include <zlib.h>

// the numbers of an instance (packages/ui/src/scene.pion)
#define MB_INST 64
#include "glass_damage.h"
#include "present_settle.h"

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;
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
// offscreen physical-pixel tile layers (MB_LAYER_TEX + id)
static NSMutableDictionary<NSNumber *, id<MTLTexture>> *layer_texs;
@interface MBCustomShader : NSObject {
 @public
  id<MTLFunction> vert;
  id<MTLFunction> frag;
  id<MTLRenderPipelineState> pipe_u8;
  id<MTLRenderPipelineState> pipe_f16;
}
@end
@implementation MBCustomShader
@end
static NSMutableDictionary<NSNumber *, MBCustomShader *> *custom_shaders;
// the words' glyphs (R8) and colour glyphs (RGBA), arrays of square pages (apple.h, atlas_pages.h); what stands in a
// texture2d slot nothing is bound to (an instance with no picture): 1 texel, clear; and in the colour glyphs' slot
// until the first colour glyph is put in (catlas made then, not before: most apps draw none), a page of 1 texel, clear
static id<MTLTexture> atlas, catlas, stand_tex, stand_catlas;
static id<MTLBuffer> bufs[3];
static size_t buf_cap[3];
static int buf_i;
static dispatch_semaphore_t inflight;
// What of a frame is said to differ from the frame before (partial redraw, below): told at all, all of it, or its parts.
#define MB_PARTS 8
// the captures of glass over native views a frame has at most (glass_through)
#define MB_THROUGH 16
typedef struct {
  int told, whole, n, glass_closure;
  double r[MB_PARTS][4];
} MBDirty;

// A frame's instances as floats, once made read only (keep_last): the window's last frame and each frame handed to be
// shown with them hold the one buffer, never a copy of it, and it goes back to the pool (pool_give) as the last of them
// lets go of it. Nothing writes into `inst` once it is here: the presenting queue reads it as the main thread compares
// the next frame with it.
@interface MBInstBuf : NSObject {
 @public
  float *inst;
  size_t cap;
}
@end

// A frame handed from the main thread to the presenting queue (present_q, below): its instances as floats (`buf`'s,
// the window's last frame's: `inst` reads them; a frame drawn on the main thread reads next_inst with no `buf`), its ground, the size it was made at and the drawable's then, what of it differs from the frame before,
// whether it has glass and which of its captures frost a native view (glass_through), the atlas's puts it needs
// (atlas_seq), the textures of its pictures and streams as they were when it was made (mb_image_texture and
// mb_stream_texture are the main thread's alone), and its frame of a latency run (mac_latency.h).
@interface MBFrame : NSObject {
 @public
  MBInstBuf *buf;
  const float *inst;
  int32_t count;
  double bg[3], w, h, scale;
  int tw, th, glass, has_veil, lat, clear;
  // (a settle step's frame, mb_render_adaptive_step's: the last frame drawn again for glass easing out, never one the
  // app built, so one that takes its place before it is drawn is no frame dropped)
  int is_settle;
  MBDirty parts;
  int through_n;
  float through_tid[MB_THROUGH];
  uint64_t atlas_seq;
  NSMutableDictionary<NSNumber *, id> *texs;
  // (how it was made, for what the screen does with it: present_settle.h. When it was handed over (the earliest of the
  // frames it took the place of), the display link's frame and the display's top rate as it was made, whether it
  // followed a frame that asked for the next (a motion going on), was paced on purpose, came from a timer standing in
  // for the display's link, came after frames let go as showing nothing new, and its window's continuity)
  double handed_at, period_s, top_hz;
  int follows, paced, fallback, after_quiet;
  int64_t ps_gen;
  // (the host's receipt this frame tells once it is presented, and its window's forget epoch as it was made: 0, none.
  // Its own, never one of a frame it takes the place of: mb_render_present_receipt)
  uint64_t receipt;
  unsigned receipt_fep;
}
@end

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
// Settling ended early once the state stops easing (ad_conv_serial): a slot's update read back (blitted into a ring of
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
  uint64_t settle_serial;  // the frame its settling began (ad_conv_serial at or past it: settled)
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
  size_t cap;
  double bg[3];
  double shown_w, shown_h, shown_scale;
  int win_shown_ok, shown_streams;
  MBDirty said;
  id<MTLTexture> cv;
  int cv_ok;
  MBFrame *pending;
  int queued;
  atomic_int missed;
  atomic_int gpu_failed;
  atomic_int gpu_fail_streak;
  atomic_int drop_streak;
  _Atomic uint64_t gpu_backoff_until_us;
  int clear;  // window drawn on transparent ground (mb_render_set_clear)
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
  // (each slot's last frame whose update left its state as it was: written as a command buffer completes)
  _Atomic uint64_t ad_conv_serial[MB_ADAPTIVE_MAX];
  id<MTLBuffer> ad_rb[MB_AD_RB_N];
  id<MTLTexture> ad_rb_tex[MB_AD_RB_N];
  atomic_int ad_rb_busy[MB_AD_RB_N];
  int ad_rb_i, ad_rb_cur;
  uint32_t ad_track_mask;
  int last_through_n;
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
  double ps_next_period_s, ps_top_hz;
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
#define mlayer (rw->layer)
#define vw (rw->w)
#define vh (rw->h)
#define vscale (rw->scale)
#define last_inst (rw->inst)
#define last_count (rw->count)
#define last_cap (rw->cap)
#define last_bg (rw->bg)
#define shown_w (rw->shown_w)
#define shown_h (rw->shown_h)
#define shown_scale (rw->shown_scale)
#define shown_ok (rw->win_shown_ok)
#define shown_streams (rw->shown_streams)
#define canvas (rw->cv)
#define canvas_ok (rw->cv_ok)
#define dirty (rw->said.r)
#define dirty_n (rw->said.n)
#define dirty_whole (rw->said.whole)
#define dirty_told (rw->said.told)

// The window of the run drawn now (mac_app.m's win_use): its layer, its size, its last frame and its canvas in place.
void mb_render_use(int wid) {
  if (wid >= 0 && wid < MB_WINS) rw = &render_wins[wid];
}

// Window `wid` drawn on transparent ground (its layer not opaque): drawn whole each frame.
void mb_render_set_clear(int wid, int on) {
  if (wid >= 0 && wid < MB_WINS) {
    int v = on != 0;
    if (render_wins[wid].clear != v) {
      render_wins[wid].clear = v;
      render_wins[wid].win_shown_ok = 0;
      render_wins[wid].said.told = 1;
      render_wins[wid].said.whole = 1;
    }
  }
}

// ---------------------------------------------------------------------------
// Presenting off the main thread. Waiting for a buffer of the ring (the GPU three frames behind), for a drawable (the
// display's swapchain full: a GPU slowed by its heat, a busy window server) and encoding a frame are done on a serial
// queue of their own (present_q), not on the main thread that takes input and builds the next frame: there such a wait
// held the touches, a glide and the next frame's layout for 16-50 ms. The main thread makes a frame's floats, compares
// it with the last, keeps it as the last and hands it over (MBFrame) as the window's one frame waiting (`pending`): a
// frame made while the one before still waits takes its place, what each said to differ joined (dirty_join), so a slow
// GPU draws the newest frame, never a queue of old ones behind the hand. What the main thread alone may touch stays
// there: the pictures' and streams' textures are looked up as the frame is made (frame_texs), the glyphs it puts in the
// atlases are kept in order and put in by the queue before the frame that needs them (atlas_puts). A frame presented
// with Core Animation's transaction (a window resized, shown first or turned; native views moved with it; the layer's
// opacity changed) or checked (MBUI_PARTIAL_CHECK) is drawn on the main thread as before, once the queue has drawn what
// it holds (present_drain); so is all that reads back or lets go of what drawing holds.
static dispatch_queue_t present_q;
static os_unfair_lock present_mu = OS_UNFAIR_LOCK_INIT;

// Everything handed to present_q drawn, its state the caller's (the main thread's) till it hands more.
static void present_drain(void) {
  if (present_q) dispatch_sync(present_q, ^{
                 });
}

// The buffers frames' floats are made into, given back as a frame is drawn or replaced: a few kept, the rest freed.
#define MB_POOL 3
static float *pool_bufs[MB_POOL];
static size_t pool_caps[MB_POOL];

// The largest buffer the pool keeps, taken out of it (its size in `*cap`); NULL (and 0) where it keeps none.
static float *pool_take_existing(size_t *cap) {
  int at = -1;
  os_unfair_lock_lock(&present_mu);
  for (int i = 0; i < MB_POOL; i++)
    if (pool_bufs[i] && (at < 0 || pool_caps[i] > pool_caps[at])) at = i;
  float *got = at >= 0 ? pool_bufs[at] : NULL;
  size_t got_cap = at >= 0 ? pool_caps[at] : 0;
  if (at >= 0) {
    pool_bufs[at] = NULL;
    pool_caps[at] = 0;
  }
  os_unfair_lock_unlock(&present_mu);
  *cap = got_cap;
  return got;
}

static void pool_give(float *b, size_t cap) {
  if (!b) return;
  os_unfair_lock_lock(&present_mu);
  for (int i = 0; i < MB_POOL; i++)
    if (!pool_bufs[i]) {
      pool_bufs[i] = b;
      pool_caps[i] = cap;
      b = NULL;
      break;
    }
  os_unfair_lock_unlock(&present_mu);
  free(b);
}

// (let go of outside present_mu: pool_give takes it)
@implementation MBInstBuf
- (void)dealloc {
  pool_give(inst, cap);
}
@end

@implementation MBFrame
@end

// Window `w`'s last frame `ib` (nil: none), the one it held let go of (given back to the pool if no frame holds it).
// Main thread, outside present_mu.
static void last_set(MBRenderWin *w, MBInstBuf *ib) {
  w->inst = ib ? ib->inst : NULL;
  w->cap = ib ? ib->cap : 0;
  w->last_buf = ib;
}

// Retry coalescing state kept outside `MBRenderWin` so `mb_render_forget()` can reset `*w` without ever
// touching an `os_unfair_lock` or racing against an in-flight Metal completion handler.
typedef struct {
  uint64_t due_us;
  uint32_t gen;
} MBGpuRetryState;
static os_unfair_lock gpu_retry_mu = OS_UNFAIR_LOCK_INIT;
static MBGpuRetryState gpu_retry_state[MB_WINS];
// Adaptive readback epoch kept outside `MBRenderWin` so `mb_render_forget()` can reset `*w` without ever
// non-atomically zeroing the epoch under an in-flight Metal completion handler.
static atomic_uint win_ad_rb_epoch[MB_WINS];
// Monotonic per-slot close generation incremented ONLY by mb_render_forget() so Metal completion handlers can
// distinguish a closed window slot from transient adaptive-readback resets (glass_free/memory_warning).
static atomic_uint win_forget_epoch[MB_WINS];

// The host's receipts of frames presented (mb_render_present_receipt): said by the frame's completed handler (its
// commands, the canvas's too, completed; a drawable had, the frame not degraded), told the main thread's hook
// (mac_app.m's) from a block of its own on the main queue, never from present_q or Metal's threads, and only while the
// window the frame was made for is still the one in its slot (win_forget_epoch: as the frame was made, as the handler
// runs, and again on the main queue).
static mb_render_presented_fn presented_hook;
// (a window's frame asked again after a failure, by the window: mb_host_gpu_failed asks the window in place's, which in
// an embedding host is not the one that failed; mac_app.m's asks it of the window whose receipt waits)
static void (*retry_hook)(int wid);

void mb_render_set_presented_hook(mb_render_presented_fn fn) { presented_hook = fn; }
void mb_render_set_retry_hook(void (*fn)(int wid)) { retry_hook = fn; }

static void presented_say(int wid, unsigned fep, uint64_t ticket) {
  if (wid <= 0 || wid >= MB_WINS || !ticket) return;
  dispatch_async(dispatch_get_main_queue(), ^{
    mb_render_presented_fn fn = presented_hook;
    if (fn && atomic_load(&win_forget_epoch[wid]) == fep) fn(wid, ticket);
  });
}

// The process's sums of what the screen did with the frames and of where the drawing side's time went
// (@hostapi.present_sample: present_settle.h's MBPresentAcc), taken whole by mb_host_present_sample.
static MBPresentAcc ps_acc;
// What the screen did with each window's frames, outside MBRenderWin as the epochs above are, so nothing that runs off
// the main thread ever reads a field the main thread resets whole (mb_render_forget's `*w = ...`) or an ARC pointer:
//   win_ps        the frames kept till the system says when they were shown: the presenting queue's alone (its tx
//                 frames, drawn on the main thread, are never kept), put back on it (dispatch_sync) as a window is let go
//                 of, trimmed or the app goes to the background
//   win_ps_said   what Metal's threads said of them (presented and completed handlers), each slot its own atomics
//   win_ps_seq    the frames' numbers, never begun again for a slot given to a new window: a completed handler late for
//                 a frame of the window before names a number no frame of the new one has
//   win_layer_id  each window's layer as an address alone (mb_render_init, 0 once let go of): a presented handler finds
//                 its window by it with an atomic read, never touching render_wins
static MBPresentTracker win_ps[MB_WINS];
static MBPresentSaid win_ps_said[MB_WINS];
static int64_t win_ps_seq[MB_WINS];
static _Atomic uintptr_t win_layer_id[MB_WINS];
// (fires 150 ms after the last frame drawn with frames still kept, on the presenting queue: what the system said of the
// last frames of a burst settled before the summary window is sealed, not only as the next frame is drawn). Armed only
// as frames are kept and it is not armed already; a frame drawn meanwhile only notes its time (ps_last_drawn), and the
// timer, firing before 150 ms have passed since, arms itself again for what is left. Setting a dispatch timer allocates
// (one malloc_type_calloc a call, measured with dtrace on macOS 27.0.1: 2007 in 2000 calls), so it is never set each
// frame: a burst of frames sets it about once every 150 ms, then once to settle. The presenting queue's alone.
static dispatch_source_t ps_settle_timer;
static int ps_timer_armed;
static double ps_last_drawn;
#ifdef MB_RENDER_TEST_HOOKS
// (the timer's settings and its settlings, counted for the tests)
static atomic_int ps_test_timer_sets, ps_test_settles;
#endif

// (the presenting queue) The settle timer set to fire `secs` from now, or never (secs < 0).
static void ps_timer_set(double secs) {
  ps_timer_armed = secs >= 0;
  dispatch_source_set_timer(ps_settle_timer,
                            secs >= 0 ? dispatch_time(DISPATCH_TIME_NOW, (int64_t)(secs * 1e9)) : DISPATCH_TIME_FOREVER,
                            DISPATCH_TIME_FOREVER, 20 * NSEC_PER_MSEC);
#ifdef MB_RENDER_TEST_HOOKS
  atomic_fetch_add(&ps_test_timer_sets, 1);
#endif
}

static inline int64_t ps_ns(double s) { return (int64_t)llround(s * 1e9); }

static atomic_int render_bg;

// (the presenting queue, ps_poll) Read a frame's display answer; if it is MB_PS_INVALID and render_bg has
// flipped to 1 concurrently, treat it as pending so mb_ps_poll stops cleanly (or retires silently if past
// MB_PS_RETIRE_NS) without miscounting a background-cancelled drawable as jank, leaving it for ps_wind_down().
static int ps_said_read_fg(void *ctx, int64_t fid, int64_t out[2]) {
  if (!mb_ps_said_read(ctx, fid, out)) return 0;
  if (out[1] == MB_PS_INVALID && atomic_load(&render_bg)) out[1] = MB_PS_PENDING;
  return 1;
}

// (the presenting queue) What window `wid`'s screen said of its frames since the last settled, added to the process's
// sums.
static void ps_poll(int wid, double now) {
  MBPresentTracker *t = &win_ps[wid];
  if (t->count == 0 && !t->changed) return;
  mb_ps_poll(t, ps_said_read_fg, &win_ps_said[wid], ps_ns(now));
  double d[MB_PS_FIELDS];
  if (mb_ps_take(t, d)) mb_ps_acc_settled(&ps_acc, d);
}

// (the presenting queue) Window `wid`'s continuity ended (the app to the background, the window trimmed or let go of):
// what the screen already said counted, the frames in flight let go of uncounted (mb_ps_wind_down), nothing after
// chained to them.
static void ps_wind_down(int wid, int unused) {
  (void)unused;
  MBPresentTracker *t = &win_ps[wid];
  mb_ps_wind_down(t, mb_ps_said_read, &win_ps_said[wid]);
  mb_ps_reset(t);
  double d[MB_PS_FIELDS];
  if (mb_ps_take(t, d)) mb_ps_acc_settled(&ps_acc, d);
}

// (the main thread) How window `w`'s next frame is made, as its tick said it, put back: taken by the frame it made, or by
// a tick that made none (the same frame as shown, no room, the app in the background, a window hidden), so a frame made
// later outside a tick (a resize's) never takes a stale link frame, pacing or timer of it. The display's top rate is
// kept: the window's own, for its frames made outside a tick.
static void ps_next_clear(MBRenderWin *w) {
  w->ps_next_period_s = 0;
  w->ps_next_follows = w->ps_next_paced = w->ps_next_fallback = 0;
}

#ifdef MB_RENDER_TEST_HOOKS
static void (*ps_test_before_poll)(void);
#endif

// (the presenting queue, ps_settle_timer) Every window's frames still kept settled as far as the system said, once 150 ms
// have passed since the last frame drawn; before then, the timer armed again for what is left.
static void ps_settle_all(void) {
  ps_timer_armed = 0;
  // App is entering background: let mb_render_background()'s ps_wind_down() settle in-flight frames without miscounting
  // system-cancelled (MB_PS_INVALID) drawables as jank, and do not re-arm the settle timer.
  if (atomic_load(&render_bg)) return;
  double now = CACurrentMediaTime(), left = 0.150 - (now - ps_last_drawn);
  if (left > 0.001) {
    ps_timer_set(left);
    return;
  }
#ifdef MB_RENDER_TEST_HOOKS
  atomic_fetch_add(&ps_test_settles, 1);
  if (ps_test_before_poll) ps_test_before_poll();
#endif
  for (int i = 0; i < MB_WINS; i++)
    if (win_ps[i].count > 0) ps_poll(i, now);
}

static void dirty_add(MBDirty *d, double x, double y, double w, double h) {
  d->told = 1;
  if (w < 0 || h < 0) {
    d->whole = 1;
  } else {
    mb_dirty_part_add(d->r, &d->n, MB_PARTS, x, y, w, h);
  }
}

// What a frame said to differ from the one before joined with what the frame it replaces (`was`, never drawn) said:
// all of it where either was drawn whole, else both's parts (what differs from the frame drawn last is in one or the
// other).
static void dirty_join(MBDirty *d, const MBDirty *was) {
  d->glass_closure |= was->glass_closure;
  if (!d->told || d->whole) return;
  if (!was->told || was->whole) {
    d->whole = 1;
    return;
  }
  for (int i = 0; i < was->n; i++) dirty_add(d, was->r[i][0], was->r[i][1], was->r[i][2], was->r[i][3]);
}

// The glyphs put in the atlases (mb_atlas_upload, the main thread's), kept in order till the queue puts them in, each
// numbered: a frame is drawn after the puts made before it and none after (a glyph put for the next frame where an
// atlas started over could be where one of this frame's was).
typedef struct {
  uint64_t seq;
  int color, x, y, w, h;
  uint8_t *px;
  // (a PAGES op, px NULL: the atlas, `pages` pages from here on, `tex` made for it (CFBridgingRetain'd))
  int pages;
  void *tex;
  // (touches a previously occupied texel or shrinks pages: drain inflight GPU work and invalidate glass slots)
  int overwrite;
} AtlasPut;
// the PAGES ops kept and not yet done (under present_mu); how many pages each texture has, the most there are where
// pages failed to be made, and how many times they did (the thread that draws: atlas_pages_put)
static int atlas_ops_owed;
static atomic_int atlas_held[2] = {1, 1};
static atomic_int atlas_fail_most[2];
static atomic_int atlas_lost;
static void atlas_ops_kick(void);
static AtlasPut *atlas_puts;
static size_t atlas_puts_n, atlas_puts_cap, atlas_puts_head;
static uint64_t atlas_seq;
static _Atomic uint64_t atlas_overwrite_seq;
// (the atlases given back whole: what a spinner's picture drew of them may be put again elsewhere, apple_spin.h)
static _Atomic uint64_t spin_atlas_gone;
// each atlas's occupied texels per page: lazy 1-bit bitmap per 512x512 plot (32 KiB per touched plot),
// guarded by present_mu; atlas_reset_drain forces the first upload after mb_render_atlas_reset() to drain inflight GPU work once
static uint64_t **atlas_occ[2][MB_ATLAS_PAGES_MOST];
static int atlas_reset_drain;
// The 512 x 512 plots of each page a glyph was put into (atlas_flush), one bit each (a page's side over 512 squared:
// the words' 8 x 8, the colour glyphs' 2 x 2), so that a page grown copies those alone, never committing texels no
// glyph wrote (atlas_pages_put). The thread that draws only (or the main thread once the queue is drained); kept across
// mb_render_atlas_reset (more plots copied, never fewer), let go of with the texture.
static uint64_t atlas_written_plots[2][MB_ATLAS_PAGES_MOST];
// glass (packages/ui/src/glass.pion): the passes that blur what is under it (into the copy, 8 bits a channel, and into the rest,
// half floats), the copies they work in (level j is 1/2^j of the largest capture yet, the glass and the blur's margin
// round it, not of the target: a composer's strip, not the window; tmp for a Gaussian's first half), the GPU's time of
// the last frame done
static id<MTLRenderPipelineState> ppipe, ppipe_deep, cpipe, csub_bgra, csub_rgba, csub_deep, adpipe, adpeakpipe, veilpipe;
static id<MTLTexture> lv[4], ltmp;
static int lv_w, lv_h;
static _Atomic double last_gpu = -1.0;
static _Atomic uint64_t gpu_total_us;
static double ad_fixed_dt = 0.0;
// The size, in points, and the pixels a point of the frame being drawn (encode and what it draws by): its MBFrame's on
// present_q, the window's or a picture's own (read_of) on the main thread.
static double at_w = 800, at_h = 600, at_scale = 2;
// The textures of its pictures and streams as its MBFrame found them (frame_texs; NSNull none yet), or nil: looked up
// as it is drawn (the main thread's own drawing).
static NSDictionary<NSNumber *, id> *at_texs;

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
"struct U { float2 vp; float scale; float text_gamma; float2 origin; float2 _pad2; };\n"
"// glass: where a point's backdrop is in the blurred copy (uv = p * map.xy + map.zw, kept in uvc), a liquid group's\n"
"// bounds, shapes and corners, how many (misc.x); misc.y 1 where what it copied of a native view's hole is let through\n"
"// (glass_through)\n"
"struct G { float4 map; float4 uvc; float4 gb; float4 shape[8]; float4 rad[8]; float4 misc; float4 ad_box[16]; float4 ad_meta; };\n"
"struct VOut { float4 pos [[position]]; float2 rot_cs [[flat]]; float4 color [[flat]]; float2 pq; uint iid [[flat]]; uint clip_flags [[flat]]; float2 ad [[flat]]; };\n"
"static float4 backdrop4(texture2d<float> bd, constant G& g, float2 p) {\n"
"  constexpr sampler s(filter::linear, address::clamp_to_edge);\n"
"  float2 uv = clamp(p * g.map.xy + g.map.zw, g.uvc.xy, g.uvc.zw);\n"
"  return bd.sample(s, uv, level(0));\n"
"}\n"
"static float3 backdrop(texture2d<float> bd, constant G& g, float2 p) { return backdrop4(bd, g, p).rgb; }\n"
"static float luma(float3 c) { return dot(c, float3(0.2126, 0.7152, 0.0722)); }\n"
"// A glyph's cover of the words' atlas (bare: no font smoothing) as drawn in `rgb`: dark words (luma to 0.35) raised to\n"
"// `g` (< 1: its edge's partial pixels fuller, Skia's mask gamma for dark on light), eased to the bare cover by luma\n"
"// 0.65, light words on dark drawn with it as it is; a pixel it does not cover, or covers whole, as it is. fmain and\n"
"// ffast_ui both take it from here, so a glyph drawn by either is the same to the byte.\n"
"static float mb_text_cov(float ta, float3 rgb, float g) {\n"
"  if (g <= 0.0 || g == 1.0 || ta <= 0.0 || ta >= 1.0) return ta;\n"
"  float k = mix(g, 1.0, smoothstep(0.35, 0.65, luma(rgb)));\n"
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
"  bool tail_05 = (kind == 0 || kind == 5) && I.pad.w < -0.5 && I.pad.w > -2.5 && I.pad.y == 0.0 && I.pad.z == 0.0;\n"
"  float grow = kind == 2 ? I.p.w * 3.0 + 2.0 : (kind == 6 && I.pad.w <= 0.0) ? ((I.pad.w < -0.5) ? 9.0 : 2.0) : (tail_05 ? 9.0 : ((kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) ? 1.0 : 0.0));\n"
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
"  if ((one_kind < 0 || one_kind == 0 || one_kind == 6 || one_kind == 7 || one_kind == 10 || one_kind == 11 || one_kind == 13 || one_kind == 18) && (vid == 0u || vid == 3u)) {\n"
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
"    } else if ((one_kind < 0 || one_kind == 6 || one_kind == 13) && kind == 6 && I.c2.z < -0.5) {\n"
"      if (smoothstep(0.105, 0.305, col.a) > 0.0) {\n"
"        bool is_dark_v = (luma(col.rgb) < 0.35);\n"
"        bool single_v = (one_kind == 13) || (I.pad.w <= 0.0);\n"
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
"    float ep = 1.0 / max(u.scale, 0.25) + 0.5;\n"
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
"  for (int j = 0; j < 5; j++) {\n"
"    float4 row = float4(0.0);\n"
"    for (int i = 0; i < 5; i++)\n"
"      row += img.sample(si, float2(ux[i], uy[j]), level(lv)) * wx[i];\n"
"    c += row * wy[j];\n"
"  }\n"
"  c.a = saturate(c.a);\n"
"  c.rgb = clamp(c.rgb, float3(0.0), float3(c.a));\n"
"  return c;\n"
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
"  int kind = one_kind == 13 ? 6 : (one_kind >= 0 ? one_kind : int(I.p.y + 0.5));\n"
"  float2 at_p = in.pos.xy / u.scale + u.origin;\n"
"  float2 p = at_p, cp = at_p;\n"
"  if (kind != 17 && I.rot.x != 0.0) {\n"
"    float2 d = at_p - I.rot.yz;\n"
"    p = I.rot.yz + float2(in.rot_cs.x * d.x + in.rot_cs.y * d.y, -in.rot_cs.y * d.x + in.rot_cs.x * d.y);\n"
"    cp = I.rot.w > 0.5 ? at_p : p;\n"
"  }\n"
"  // cut to its square, hard; then to its rounded rect, covered as edges are\n"
"  float cover = 1.0;\n"
"  if (cp.x < I.clip.x || cp.y < I.clip.y || cp.x > I.clip.z || cp.y > I.clip.w) discard_fragment();\n"
"  if ((in.clip_flags & 1u) != 0u) {\n"
"    cover = clip_cover(cp, I.rclip, I.rc, I.rs, u.scale);\n"
"    if (cover <= 0.0) discard_fragment();\n"
"  }\n"
"  // and by the clip outside it, where it has one (positive orc: intersection; negative orc: rounded exclusion)\n"
"  if ((in.clip_flags & 2u) != 0u) {\n"
"    if (max(max(I.orc.x, I.orc.y), max(I.orc.z, I.orc.w)) > 0.0) {\n"
"      cover *= clip_cover(cp, I.oclip, I.orc, I.ors, u.scale);\n"
"      if (cover <= 0.0) discard_fragment();\n"
"    } else if (min(min(I.orc.x, I.orc.y), min(I.orc.z, I.orc.w)) < 0.0) {\n"
"      cover *= 1.0 - clip_cover(cp, I.oclip, -I.orc, I.ors, u.scale);\n"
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
"    float2 tex = exact ? floor(p * u.scale - r0i) + 0.5 : (p - I.rect.xy) / I.rect.zw * I.c2.zw;\n"
"    float2 uv = clamp(at + tex, at + 0.5, at + I.c2.zw - 0.5);\n"
"    // (a texel's centre, a power of two over: the same texel as its place in texels)\n"
"    float4 t = colour ? catlas.sample(s, uv / side, uint(layer)) : float4(atlas.sample(s, uv / side, uint(layer)).r);\n"
"    if (kind == 1 && I.p.x > 0.5) {\n"
"      float gt = clamp((p.x - I.rect.x) / max(I.rect.z, 1e-6), 0.0, 1.0);\n"
"      float4 c0 = float4(col.rgb * col.a, col.a);\n"
"      float4 c1 = float4(I.rr.rgb * I.rr.a, I.rr.a);\n"
"      float4 cm = mix(c0, c1, gt);\n"
"      float ta = colour ? t.a : mb_text_cov(t.a, cm.rgb / max(cm.a, 1e-4), u.text_gamma);\n"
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
"      float ta = colour ? t.a : mb_text_cov(t.a, col.rgb, u.text_gamma);\n"
"      return (float4(col.rgb, 1.0) * (ta * col.a)) * cover;\n"
"    }\n"
"    // (a shape's or halo's mask: its cover as it is)\n"
"    if (kind == 11) return (float4(col.rgb, 1.0) * (t.a * col.a)) * cover;\n"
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
"    bool single_liquid = (one_kind == 13) || (k <= 0.0);\n"
"    bool analytic_grad = false;\n"
"    float2 a_normal = float2(0.0, 0.0);\n"
"    if (single_liquid) {\n"
"      float2 hs = I.rect.zw * 0.5;\n"
"      halfMinor = min(hs.x, hs.y);\n"
"      float2 ct = I.rect.xy + hs;\n"
"      float2 ch = max(hs - float2(halfMinor, halfMinor), float2(0.0, 0.0));\n"
"      extSpineVec = p - clamp(p, ct - ch, ct + ch);\n"
"      if (k >= -0.5 && I.rect.z > 0.0 && I.rect.w > 0.0) {\n"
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
"          d = sd_liquid_single(p, I.rect, s_rr, k);\n"
"        }\n"
"      } else {\n"
"        d = sd_liquid_single(p, I.rect, s_rr, k);\n"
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
"    float regMix = smoothstep(0.105, 0.305, col.a);\n"
"    bool is_clear = (regMix <= 0.0);\n"
"    bool is_adaptive = I.c2.z < -0.5;\n"
"    float spot_raw = is_adaptive ? (-I.c2.z - 1.0) : I.c2.z;\n"
"    bool is_dark = (!is_clear && luma(col.rgb) < 0.35);\n"
"    float clearVeil = is_clear ? smoothstep(0.005, 0.102, col.a) : 0.0;\n"
"    float droplet = is_clear ? (1.0 - clearVeil) : 0.0;\n"
"    bool is_drop = (droplet > 0.001) && single_liquid;\n"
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
"              sd_liquid_single(p + float2(e, 0.0), I.rect, s_rr, k) - sd_liquid_single(p - float2(e, 0.0), I.rect, s_rr, k),\n"
"              sd_liquid_single(p + float2(0.0, e), I.rect, s_rr, k) - sd_liquid_single(p - float2(0.0, e), I.rect, s_rr, k)\n"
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
"    bool isTailBubble = (single_liquid && k < -0.5);\n"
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
"        float tailShort = (single_liquid && k < -0.5) ? shortening : 1.0;\n"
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
"    return float4(result * visA, clamp(visA * ga + extA, 0.0, 1.0)) * cover;\n"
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
"    // a line segment (p.z == 0) or analytic quadratic Bezier stroke (p.z > 0.5, control point in rr.xy)\n"
"    float2 lp = p - I.rect.xy;\n"
"    float d;\n"
"    if (I.p.z > 0.5) {\n"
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
"  float rad = mb_corner_of(p - c, I.rr);\n"
"  float d = mb_sd_box(p - c, hs, rad, band);\n"
"  bool tail_05 = (kind == 0 || kind == 5) && I.pad.w < -0.5 && I.pad.w > -2.5 && I.pad.y == 0.0 && I.pad.z == 0.0;\n"
"  float4 s_rr0 = max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) > 0.0 ? I.rr : float4(I.p.x);\n"
"  if (tail_05) {\n"
"    d = sd_bubble_shape(p, I.rect, s_rr0, I.pad.w);\n"
"  } else if ((kind == 0 && I.pad.w >= 0.0) || kind == 5) {\n"
"    d = notch_cut(d, p, I.rect, I.pad);\n"
"  }\n"
"  // a native view's hole: covered as a box's own edge (its smooth or circular corners, d above), erased by that\n"
"  // cover (hopipe: destination-out), so its edge meets the view under it without steps\n"
"  if (kind == 9) { float a = clamp(0.5 - d * u.scale, 0.0, 1.0); if (a <= 0.0) discard_fragment(); return float4(0.0, 0.0, 0.0, a) * cover; }\n"
"  if (kind == 4) {\n"
"    constexpr sampler si(filter::linear, mip_filter::linear, address::clamp_to_edge);\n"
"    float2 uv = I.c2.xy + clamp((p - I.rect.xy) / I.rect.zw, 0.0, 1.0) * I.c2.zw;\n"
"    float2 dudx = dfdx(p) / max(I.rect.zw, float2(1e-6)) * I.c2.zw;\n"
"    float2 dudy = dfdy(p) / max(I.rect.zw, float2(1e-6)) * I.c2.zw;\n"
"    float4 pic = (one_kind == 4)\n"
"      ? mb_sample_pic(img, si, clamp(uv, 0.0, 1.0), dudx, dudy)\n"
"      : img.sample(si, clamp(uv, 0.0, 1.0), gradient2d(dudx, dudy));\n"
"    float edge = clamp(0.5 - d * u.scale, 0.0, 1.0);\n"
"    if (I.pad.z > 0.5) {\n"
"      // Only picture edges inside the frame cut it; the frame's clip covers shared edges once.\n"
"      float2 size = I.rect.zw / I.c2.zw, lo = I.rect.xy - I.c2.xy * size, hi = lo + size;\n"
"      float2 a = lo - p, b = p - hi;\n"
"      if (I.c2.x >= 0.0) a.x = -1e9; if (I.c2.y >= 0.0) a.y = -1e9;\n"
"      if (I.c2.x + I.c2.z <= 1.0) b.x = -1e9; if (I.c2.y + I.c2.w <= 1.0) b.y = -1e9;\n"
"      float2 q = max(a, b);\n"
"      float pd = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0);\n"
"      pic *= I.pad.w * clamp(0.5 - pd * u.scale, 0.0, 1.0);\n"
"      pic += float4(col.rgb * I.pad.y, I.pad.y) * (1.0 - pic.a);\n"
"      if (I.rot.w < 0.5 && max(max(abs(I.rr.x), abs(I.rr.y)), max(abs(I.rr.z), abs(I.rr.w))) <= 0.0 &&\n"
"          max(max(I.rc.x, I.rc.y), max(I.rc.z, I.rc.w)) > 0.0 &&\n"
"          all(I.rclip.xy >= I.rect.xy) && all(I.rclip.zw <= I.rect.xy + I.rect.zw)) edge = 1.0;\n"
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
"    pic.rgb *= col.rgb;\n"
"    return (pic * (col.a * edge)) * cover;\n"
"  }\n"
"  if (kind == 2) {\n"
"    // inside its box alone (c2.x below 0, CSS's inset box-shadow): what lies outside the hole its edge makes (moved\n"
"    // by c2.yz, pulled in by c2.w, its corners less c2.w) inside the box, blurred by p.w (0: a sharp edge, the\n"
"    // box's cover less the hole's, so an edge the hole shares with the box leaves nothing)\n"
"    if (I.c2.x < -0.5) {\n"
"      float2 q = p - c - I.c2.yz;\n"
"      float2 hh = max(hs - float2(I.c2.w), float2(0.0));\n"
"      float r0 = mb_corner_of(q, I.rr); float hr_abs = max(abs(r0) - I.c2.w, 0.0); float hr = r0 < 0.0 ? -hr_abs : hr_abs;\n"
"      float inb = clamp(0.5 - d * u.scale, 0.0, 1.0);\n"
"      float sa = I.p.w > 0.0 ? inb * (1.0 - mb_shadow(q, hh, hr, I.p.w))\n"
"                             : max(inb - clamp(0.5 - mb_sd_box(q, hh, hr, band) * u.scale, 0.0, 1.0), 0.0);\n"
"      return (float4(col.rgb, 1.0) * col.a * sa) * cover;\n"
"    }\n"
"    // as Core Animation's: the shape blurred, sigma its radius (corner.sl mb_shadow)\n"
"    float a = mb_shadow(p - c, hs, rad, max(I.p.w, 0.25));\n"
"    // glass's: only outside its box (c2.y above it)\n"
"    if (I.c2.x > 0.5) {\n"
"      float2 q = p - c + float2(0.0, I.c2.y);\n"
"      float db = mb_sd_box(q, hs, mb_corner_of(q, I.rr), band);\n"
"      a *= clamp(0.5 + db * u.scale, 0.0, 1.0);\n"
"    }\n"
"    return (float4(col.rgb, 1.0) * col.a * a) * cover;\n"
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
"    float u_soft = smoothstep(0.0, 1.0, fade_r);\n"
"    float soft_w = pow(u_soft, 1.75);\n"
"    float ps = prog_glass ? soft_w : 1.0;\n"
"    float sat = prog_glass ? mix(1.0, I.p.z, ps) : I.p.z;\n"
"    float3 g3 = max(mix(float3(luma(b4.rgb)), b4.rgb, sat), 0.0);\n"
"    float ta = prog_glass ? (col.a * soft_w) : col.a;\n"
"    float ga = g.misc.y > 0.5 ? b4.a : 1.0;\n"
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
"    g3 += mb_dither(p * u.scale) * ps / 255.0;\n"
"    float edge_a = prog_glass ? smoothstep(0.0, 0.04, fade_r) : 1.0;\n"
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
"struct FastUIOut { float4 pos [[position]]; uint iid [[flat]]; uint kind [[flat]]; };\n"
"vertex FastUIOut vfast_ui(uint vid [[vertex_id]], uint iid [[instance_id]],\n"
"    const device Inst* inst [[buffer(0)]], constant U& u [[buffer(1)]]) {\n"
"  Inst I = inst[iid];\n"
"  uint kind = (int(I.p.y + 0.5) == 1) ? 1u : 0u;\n"
"  float grow = (kind == 0u) ? 1.0 : 0.0;\n"
"  FastUIOut o;\n"
"  o.iid = iid;\n"
"  o.kind = kind;\n"
"  float2 p0 = I.rect.xy - grow;\n"
"  float2 p1 = I.rect.xy + I.rect.zw + grow;\n"
"  float2 qlo = min(p0, p1);\n"
"  float2 qhi = max(p0, p1);\n"
"  float ep = 1.0 / max(u.scale, 0.25) + 0.5;\n"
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
"  float2 p = in.pos.xy / u.scale + u.origin;\n"
"  if (p.x < I.clip.x || p.y < I.clip.y || p.x > I.clip.z || p.y > I.clip.w) discard_fragment();\n"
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
"    float2 tex = exact ? floor(p * u.scale - r0i) + 0.5 : (p - I.rect.xy) / I.rect.zw * I.c2.zw;\n"
"    float2 uv = clamp(at + tex, at + 0.5, at + I.c2.zw - 0.5);\n"
"    float ta = mb_text_cov(atlas.sample(s, uv / side, uint(layer)).r, col.rgb, u.text_gamma);\n"
"    return float4(col.rgb, 1.0) * (ta * col.a);\n"
"  }\n"
"  float2 hs = I.rect.zw * 0.5;\n"
"  float2 c = p - (I.rect.xy + hs);\n"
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
"  float2 p = in.pos.xy / u.scale;\n"
"  if (p.x < I.clip.x || p.y < I.clip.y || p.x > I.clip.z || p.y > I.clip.w) discard_fragment();\n"
"  float2 hs = I.rect.zw * 0.5;\n"
"  float2 q = abs(p - (I.rect.xy + hs)) - hs;\n"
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
"    if (r >= 1.0) {\n"
"      int ki = int(kf + 0.5);\n"
"      if (ki <= 1) return lv1.sample(s, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw));\n"
"      if (ki == 2) return lv2.sample(s, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw));\n"
"      return lv3.sample(s, clamp(pos.xy * m3.xy, m3.xy * 4.0, m3.zw));\n"
"    }\n"
"    float sig1 = pow(sp, 1.0 / kf);\n"
"    float u_b = smoothstep(0.06, 1.0, r);\n"
"    float rs = u_b * u_b;\n"
"    float target_px = sp * rs;\n"
"    if (target_px <= sig1 || kf <= 1.05) {\n"
"      float2 uv0_min = m0.xy * 0.5, uv0_max = m0.zw;\n"
"      float2 c_uv = pos.xy * m0.xy;\n"
"      float4 g_small;\n"
"      if (target_px <= 0.01) {\n"
"        g_small = src.sample(s, clamp(c_uv, uv0_min, uv0_max));\n"
"      } else if (target_px <= 0.55) {\n"
"        // Exact separable 3x3 Gaussian via 2x2 bilinear taps (center weight 0.5 split across +-o1)\n"
"        float inv2 = -0.5 / (target_px * target_px);\n"
"        float w1 = exp(inv2);\n"
"        float o1 = w1 / (0.5 + w1);\n"
"        float2 ox = float2(o1, 0.0) * m0.xy;\n"
"        float2 oy = float2(0.0, o1) * m0.xy;\n"
"        g_small = (src.sample(s, clamp(c_uv - ox - oy, uv0_min, uv0_max)) +\n"
"                   src.sample(s, clamp(c_uv + ox - oy, uv0_min, uv0_max)) +\n"
"                   src.sample(s, clamp(c_uv - ox + oy, uv0_min, uv0_max)) +\n"
"                   src.sample(s, clamp(c_uv + ox + oy, uv0_min, uv0_max))) * 0.25;\n"
"      } else {\n"
"        // Exact separable 7x7 Gaussian via 4x4 bilinear taps (zero gaps, zero comb ghosting)\n"
"        float inv2 = -0.5 / (target_px * target_px);\n"
"        float w1 = exp(inv2);\n"
"        float w2 = exp(4.0 * inv2);\n"
"        float w3 = exp(9.0 * inv2);\n"
"        float W1 = 0.5 + w1;\n"
"        float W2 = w2 + w3;\n"
"        float o1 = w1 / W1;\n"
"        float o2 = (2.0 * w2 + 3.0 * w3) / max(W2, 1e-6);\n"
"        float inv_sum = 0.5 / (W1 + W2);\n"
"        float p1 = W1 * inv_sum;\n"
"        float p2 = W2 * inv_sum;\n"
"        float ox[4] = {-o2, -o1, o1, o2};\n"
"        float pw[4] = {p2, p1, p1, p2};\n"
"        g_small = float4(0.0);\n"
"        for (int iy = 0; iy < 4; iy++) {\n"
"          float4 row = float4(0.0);\n"
"          float uy = clamp(c_uv.y + ox[iy] * m0.y, uv0_min.y, uv0_max.y);\n"
"          for (int ix = 0; ix < 4; ix++) {\n"
"            float ux = clamp(c_uv.x + ox[ix] * m0.x, uv0_min.x, uv0_max.x);\n"
"            row += src.sample(s, float2(ux, uy)) * pw[ix];\n"
"          }\n"
"          g_small += row * pw[iy];\n"
"        }\n"
"      }\n"
"      float blend_lo = min(1.1, sig1 * 0.45);\n"
"      float bt = clamp((target_px - blend_lo) / max(sig1 - blend_lo, 1e-4), 0.0, 1.0);\n"
"      float blend1 = bt > 0.0 ? pow(bt, 1.8) : 0.0;\n"
"      if (blend1 > 0.0) {\n"
"        float4 c_lv1 = lv1.sample(s, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw));\n"
"        return mix(g_small, c_lv1, blend1);\n"
"      }\n"
"      return g_small;\n"
"    }\n"
"    float lv_u = clamp(1.0 + (kf - 1.0) * log(target_px / sig1) / max(log(sp / sig1), 1e-4), 1.0, kf);\n"
"    int idx = min(int(floor(lv_u)), int(kf + 0.5) - 1);\n"
"    if (idx < 0) idx = 0;\n"
"    float f = lv_u - float(idx);\n"
"    float4 c0, c1;\n"
"    if (idx == 0) {\n"
"      c0 = src.sample(s, clamp(pos.xy * m0.xy, m0.xy * 0.5, m0.zw));\n"
"      c1 = lv1.sample(s, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw));\n"
"    } else if (idx == 1) {\n"
"      c0 = lv1.sample(s, clamp(pos.xy * m1.xy, m1.xy * 1.0, m1.zw));\n"
"      c1 = lv2.sample(s, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw));\n"
"    } else {\n"
"      c0 = lv2.sample(s, clamp(pos.xy * m2.xy, m2.xy * 2.0, m2.zw));\n"
"      c1 = lv3.sample(s, clamp(pos.xy * m3.xy, m3.xy * 4.0, m3.zw));\n"
"    }\n"
"    return mix(c0, c1, f);\n"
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
  MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
  MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
  [cv setConstantValue:&kind type:MTLDataTypeInt atIndex:0];
  NSError *verr = nil;
  d.vertexFunction = [lib newFunctionWithName:@"vmain" constantValues:cv error:&verr];
  if (!d.vertexFunction) NSLog(@"vmain %d: %@", kind, verr);
  NSError *ferr = nil;
  d.fragmentFunction = [lib newFunctionWithName:frag constantValues:cv error:&ferr];
  if (!d.fragmentFunction) NSLog(@"%@ %d: %@", frag, kind, ferr);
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
// So a frame's GPU time on an M2 Max fell (2026-11-09, mbui-render's bench, after bands.h and what is covered left
// out: Home on Small 0.56 ms to 0.50, a chat on Large 0.43 to 0.37, a chat on Small 0.435 to 0.424), what it draws the
// same to the byte; the draws one for each run of a kind instead of each run of an image, which cost next to nothing
// (a hundred more, 0.01 ms). Rounded rects, glyphs,
// shadows, colour glyphs, images, lines, shapes' bands: what else there is (glass, a native view's hole) the pipeline
// for any kind draws. Each is made on its own (kinds_made) the first time a run of its kind is drawn, not before: a kind
// an app never draws costs no compile and no memory (some 50 to 270 KB of footprint each, 1 MB for all twelve: M5 Pro,
// 2026-12-14). Until it is made, the pipeline for any kind draws that kind (the same pixels, to a step: kind_pipe), so no
// frame waits for it.
#define MB_KIND_LIQUID_SINGLE 13
#define MB_KINDS 14
static int has_own_pipe(int kind) {
  return (kind >= 0 && kind <= 8) || kind == 10 || kind == 11 || kind == MB_KIND_LIQUID_SINGLE;
}
static id<MTLRenderPipelineState> kpipe[MB_KINDS];
// (each kind's: 0 not asked for, 1 being made, 2 made; kpipe[k] written before 2 is stored, read after it is loaded)
static _Atomic int kpipe_state[MB_KINDS];
static dispatch_group_t kinds_made;
// The shaders compiled, kept for the pipelines made as they are first needed (kind_pipe): some 240 KB of heap, no
// footprint of its own (M5 Pro, 2026-12-14).
static id<MTLLibrary> shader_lib;
static id<MTLRenderPipelineState> make_pipe(id<MTLLibrary> lib, MTLPixelFormat fmt, BOOL blend, NSString *frag, int kind);

// `kind`'s own pipeline asked for: made on a queue of its own, once, whatever thread asks.
static void kind_pipe_ask(int kind) {
  int none = 0;
  if (!shader_lib || !atomic_compare_exchange_strong(&kpipe_state[kind], &none, 1)) return;
  id<MTLLibrary> lib = shader_lib;
  dispatch_group_async(kinds_made, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    kpipe[kind] = make_pipe(lib, MTLPixelFormatBGRA8Unorm, YES, @"fmain", kind);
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

// Bounded timeouts (ms) for `inflight` semaphore waits so a wedged or saturated GPU never
// deadlocks `present_q` or triggers iOS SpringBoard Watchdog (`0x8badf00d`) on the main thread.
// Native tests define `MB_RENDER_TEST_HOOKS` to override timeouts/backoff and inject Metal OOM.
#ifdef MB_RENDER_TEST_HOOKS
static int inflight_wait_frame_ms = 500;
static int inflight_wait_tx_ms = 150;
static int inflight_wait_drain_ms = 500;
static int inflight_wait_atlas_ms = 1500;
static int gpu_backoff_base_ms = 50;
static int gpu_backoff_max_ms = 1000;
static int mb_test_fail_alloc;
// (command buffers that complete taken as failed, as a GPU error leaves them: counted down)
static atomic_int mb_test_cb_fail;
// (frames given no drawable, as nextDrawable's 1 s timeout leaves one on a loaded machine: counted down)
static atomic_int mb_test_no_drawable;
#else
static const int inflight_wait_frame_ms = 500;
static const int inflight_wait_tx_ms = 150;
static const int inflight_wait_drain_ms = 500;
static const int inflight_wait_atlas_ms = 1500;
static const int gpu_backoff_base_ms = 50;
static const int gpu_backoff_max_ms = 1000;
#endif

static id<MTLTexture> mb_new_tex(MTLTextureDescriptor *td) {
  if (!dev || !td) return nil;
#ifdef MB_RENDER_TEST_HOOKS
  if (mb_test_fail_alloc != 0) {
    if (mb_test_fail_alloc > 0) mb_test_fail_alloc--;
    return nil;
  }
#endif
  return [dev newTextureWithDescriptor:td];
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

static id<MTLBuffer> mb_new_buf_bytes(const void *bytes, size_t len, MTLResourceOptions opts) {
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

// The device, the shaders compiled and the pipelines made: what drawing needs whatever it draws into, on a queue of its
// own from as the program loads (prepare, below), so that compiling the shaders (most of a start's time before its
// window, as AppKit waited on Metal's compiler: 2026-10-27) goes on while the program starts and AppKit makes the app
// and its window; what is drawn into waits for it only as it is made (mb_render_init).
static dispatch_group_t prepared;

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

static void prepare_gpu(void) {
  dev = MTLCreateSystemDefaultDevice();
  queue = [dev newCommandQueue];
  NSError *err = nil;
  id<MTLLibrary> lib = [dev newLibraryWithSource:shader_src options:nil error:&err];
  if (!lib) NSLog(@"shader: %@", err);
  shader_lib = lib;
  mpipe = make_pipe(lib, MTLPixelFormatBGRA8Unorm, YES, @"fmain", -1);
  hpipe = make_pipe(lib, MTLPixelFormatBGRA8Unorm, NO, @"fmain", -1);
  hopipe = make_pipe_src(lib, MTLPixelFormatBGRA8Unorm, YES, @"fmain", -1, MTLBlendFactorZero);
  fpipe = make_pipe(lib, MTLPixelFormatBGRA8Unorm, YES, @"fflat", -1);
  rpipe_rect = make_pipe(lib, MTLPixelFormatBGRA8Unorm, YES, @"frect", -1);
  rpipe_off = mpipe;
  rpipe_rect_off = rpipe_rect;
  rpipe_ui = make_fast_ui_pipe(lib, MTLPixelFormatBGRA8Unorm);
  rpipe_ui_off = rpipe_ui;
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = [lib newFunctionWithName:@"vpost"];
  pd.fragmentFunction = [lib newFunctionWithName:@"fpost"];
  pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
  ppipe = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!ppipe) NSLog(@"post pipeline: %@", err);
  pd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
  ppipe_deep = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!ppipe_deep) NSLog(@"post pipeline: %@", err);
  MTLRenderPipelineDescriptor *cd = [MTLRenderPipelineDescriptor new];
  cd.vertexFunction = [lib newFunctionWithName:@"vpost"];
  cd.fragmentFunction = [lib newFunctionWithName:@"fcopy"];
  cd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
  cpipe = [dev newRenderPipelineStateWithDescriptor:cd error:&err];
  if (!cpipe) NSLog(@"copy pipeline: %@", err);
  MTLRenderPipelineDescriptor *csd = [MTLRenderPipelineDescriptor new];
  csd.vertexFunction = [lib newFunctionWithName:@"vpost"];
  csd.fragmentFunction = [lib newFunctionWithName:@"fcopy_sub"];
  csd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
  csub_bgra = [dev newRenderPipelineStateWithDescriptor:csd error:&err];
  if (!csub_bgra) NSLog(@"copy sub bgra pipeline: %@", err);
  csd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  csub_rgba = [dev newRenderPipelineStateWithDescriptor:csd error:&err];
  if (!csub_rgba) NSLog(@"copy sub rgba pipeline: %@", err);
  csd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA16Float;
  csub_deep = [dev newRenderPipelineStateWithDescriptor:csd error:&err];
  if (!csub_deep) NSLog(@"copy sub deep pipeline: %@", err);
  MTLRenderPipelineDescriptor *ad = [MTLRenderPipelineDescriptor new];
  ad.vertexFunction = [lib newFunctionWithName:@"vpost"];
  ad.fragmentFunction = [lib newFunctionWithName:@"fad"];
  ad.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  adpipe = [dev newRenderPipelineStateWithDescriptor:ad error:&err];
  if (!adpipe) NSLog(@"adaptive pipeline: %@", err);
  MTLRenderPipelineDescriptor *apd = [MTLRenderPipelineDescriptor new];
  apd.vertexFunction = [lib newFunctionWithName:@"vpost"];
  apd.fragmentFunction = [lib newFunctionWithName:@"fad_peak"];
  apd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  adpeakpipe = [dev newRenderPipelineStateWithDescriptor:apd error:&err];
  if (!adpeakpipe) NSLog(@"adaptive peak pipeline: %@", err);
  MTLRenderPipelineDescriptor *vd = [MTLRenderPipelineDescriptor new];
  vd.vertexFunction = [lib newFunctionWithName:@"vpost"];
  vd.fragmentFunction = [lib newFunctionWithName:@"fveil"];
  vd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
  veilpipe = [dev newRenderPipelineStateWithDescriptor:vd error:&err];
  if (!veilpipe) NSLog(@"veil pipeline: %@", err);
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
}

static void ps_settle_all(void);

__attribute__((constructor)) static void prepare(void) {
  mb_ps_acc_init(&ps_acc);
  for (int i = 0; i < MB_WINS; i++) mb_ps_said_clear(&win_ps_said[i]);
  present_q = dispatch_queue_create("mbui.present", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                                                           QOS_CLASS_USER_INTERACTIVE, 0));
  ps_settle_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, present_q);
  dispatch_source_set_event_handler(ps_settle_timer, ^{
    ps_settle_all();
  });
  dispatch_source_set_timer(ps_settle_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
  dispatch_resume(ps_settle_timer);
  inflight = dispatch_semaphore_create(3);
  prepared = dispatch_group_create();
  kinds_made = dispatch_group_create();
  dispatch_group_async(prepared, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{ prepare_gpu(); });
}

void mb_render_init(CAMetalLayer *layer) {
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  mlayer = layer;
  atomic_store_explicit(&win_layer_id[rw - render_wins], (uintptr_t)(__bridge void *)layer, memory_order_release);
  layer.device = dev;
  layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
  // frames are drawn into canvas (where glass copies out what is drawn so far) and copied into the drawable by a
  // render pass, so the drawable needs no shader read or blit and keeps lossless framebuffer compression
  layer.framebufferOnly = YES;
  // opaque while no native view's hole shows through the canvas (glass_through); cleared only on frames with holes
  layer.opaque = YES;
}

id<MTLDevice> mb_render_device(void) {
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  return dev;
}

void mb_render_set_size(double w, double h, double scale) {
  vw = w;
  vh = h;
  vscale = scale;
  CGSize want = CGSizeMake(round(w * scale), round(h * scale));
  if (!CGSizeEqualToSize(mlayer.drawableSize, want)) {
    // (not while the queue may be asking the layer for a drawable)
    present_drain();
    mlayer.drawableSize = want;
    shown_ok = 0;
  }
}

static void slots_invalidate(void);

static int atlas_occ_side(int c) { return c ? MB_ATLAS_COLOR_SIDE : MB_ATLAS_SIDE; }

static void atlas_occ_free_page(int c, int p) {
  if (c < 0 || c > 1 || p < 0 || p >= MB_ATLAS_PAGES_MOST || !atlas_occ[c][p]) return;
  int grid = (atlas_occ_side(c) + 511) >> 9;
  int total = grid * grid;
  for (int i = 0; i < total; i++) free(atlas_occ[c][p][i]);
  free(atlas_occ[c][p]);
  atlas_occ[c][p] = NULL;
}

// Pages from `from` on gone: their texels are no longer occupied on the shrunk texture.
static void atlas_occ_drop_from(int c, int from) {
  for (int p = from < 0 ? 0 : from; p < MB_ATLAS_PAGES_MOST; p++) atlas_occ_free_page(c, p);
}

// Marks the texels x, y, w x h of atlas `color` occupied (caller holds present_mu). Fresh appends return 0; any
// overwrite of previously written texels (shelf/plot eviction or post-reset reuse of the same MTLTexture) returns 1.
static int atlas_occ_mark(int color, int x, int y, int w, int h) {
  int c = color ? 1 : 0;
  int side = atlas_occ_side(c);
  int grid = (side + 511) >> 9;
  if (w <= 0 || h <= 0 || x < 0 || y < 0 || side <= 0 || grid <= 0) return 1;
  int page = y / side;
  int py_in = y - page * side;
  if (page < 0 || page >= MB_ATLAS_PAGES_MOST || x + w > side || py_in + h > side) return 1;
  if (!atlas_occ[c][page]) {
    atlas_occ[c][page] = (uint64_t **)calloc((size_t)grid * (size_t)grid, sizeof(uint64_t *));
    if (!atlas_occ[c][page]) return 1;
  }
  uint64_t **plots = atlas_occ[c][page];
  int overlap = 0;
  int px0 = x >> 9, px1 = (x + w - 1) >> 9;
  int py0 = py_in >> 9, py1 = (py_in + h - 1) >> 9;
  for (int py = py0; py <= py1; py++) {
    int gy0 = py << 9;
    int ly0 = py_in > gy0 ? py_in - gy0 : 0;
    int ly1 = (py_in + h) < (gy0 + 512) ? (py_in + h - gy0) : 512;
    for (int px = px0; px <= px1; px++) {
      int idx = py * grid + px;
      uint64_t *bits = plots[idx];
      if (!bits) {
        bits = (uint64_t *)calloc(512 * 8, sizeof(uint64_t));
        if (!bits) return 1;
        plots[idx] = bits;
      }
      int gx0 = px << 9;
      int lx0 = x > gx0 ? x - gx0 : 0;
      int lx1 = (x + w) < (gx0 + 512) ? (x + w - gx0) : 512;
      int w0 = lx0 >> 6, w1 = (lx1 - 1) >> 6;
      for (int ly = ly0; ly < ly1; ly++) {
        uint64_t *row = bits + (size_t)ly * 8;
        for (int wi = w0; wi <= w1; wi++) {
          int b0 = (wi == w0) ? (lx0 & 63) : 0;
          int b1 = (wi == w1) ? (((lx1 - 1) & 63) + 1) : 64;
          uint64_t hi = (b1 == 64) ? ~0ULL : ((1ULL << b1) - 1ULL);
          uint64_t lo = (b0 == 0) ? 0ULL : ((1ULL << b0) - 1ULL);
          uint64_t mask = hi & ~lo;
          if (row[wi] & mask) overlap = 1;
          row[wi] |= mask;
        }
      }
    }
  }
  return overlap;
}

#if TARGET_OS_OSX
// Main thread: the side of the texture in place or queued before subsequent uploads (0: the initial side). A single
// page grows by doubling to the full side (mb_atlas_upload); explicit page changes always use the full size, even a shrink
// back to one page.
static int atlas_side_now[2];
static int atlas_side_at(int c) {
  return atlas_side_now[c] > 0 ? atlas_side_now[c] : atlas_initial_side(atlas_occ_side(c), 1);
}
// One bit per atlas. After a failed promotion refuse further growth until the next submission,
// and omit glyphs out of the current side until a full texture is queued.
static unsigned atlas_refused, atlas_blocked;
static int atlas_resize_side(int c, int n, int side);
#endif

// Called when apple_text.m bumps the atlas generation and restarts glyph placement from (0, 0) on the existing
// MTLTexture: clear occupied-texel tracking so fresh post-reset appends stay fast, bump atlas_overwrite_seq so cached
// frames/partial redraws refresh, and arm a single inflight GPU drain on the first post-reset upload.
void mb_render_atlas_reset(void) {
#if TARGET_OS_OSX
  atlas_blocked = 0;
#endif
  os_unfair_lock_lock(&present_mu);
  atlas_occ_drop_from(0, 0);
  atlas_occ_drop_from(1, 0);
  atlas_reset_drain = 1;
  atomic_fetch_add_explicit(&atlas_overwrite_seq, 1, memory_order_relaxed);
  os_unfair_lock_unlock(&present_mu);
}

// Room for one upload or page operation. Caller holds present_mu.
static int atlas_put_room(void) {
  if (atlas_puts_head > 0 && atlas_puts_head == atlas_puts_n) atlas_puts_head = atlas_puts_n = 0;
  if (atlas_puts_n == atlas_puts_cap) {
    if (atlas_puts_head > 0) {
      memmove(atlas_puts, atlas_puts + atlas_puts_head, (atlas_puts_n - atlas_puts_head) * sizeof *atlas_puts);
      atlas_puts_n -= atlas_puts_head;
      atlas_puts_head = 0;
    }
    if (atlas_puts_n == atlas_puts_cap) {
      size_t cap = atlas_puts_cap ? atlas_puts_cap * 2 : 64;
      AtlasPut *grown = realloc(atlas_puts, cap * sizeof *atlas_puts);
      if (!grown) return 0;
      atlas_puts = grown;
      atlas_puts_cap = cap;
    }
  }
  return 1;
}

// A glyph's pixels for an atlas, kept to be put in before the next frame drawn (atlas_puts, above). 1 when queued; 0,
// the glyph refused where there is no memory for the texture, the copy or the queue's room.
int mb_atlas_upload(int color, int x, int y, int w, int h, const void *px) {
  if (w <= 0 || h <= 0) return 0;
#if TARGET_OS_OSX
  int c = color ? 1 : 0;
  int side = atlas_side_at(c), full = atlas_occ_side(c);
  if (side < full && (x > side - w || y > side - h)) {
    if (atlas_blocked & (1u << c)) return 0;
    // (doubled till the glyph fits: 1024, 2048, 4096 for the words; only what the smaller one holds is copied)
    int grow = side;
    while (grow < full && (x > grow - w || y > grow - h)) grow *= 2;
    if (grow > full) grow = full;
    if (!atlas_resize_side(c, 1, grow)) {
      atlas_refused |= 1u << c;
      atlas_blocked |= 1u << c;
      return 0;
    }
  }
#endif
  size_t n = (size_t)w * h * (color ? 4 : 1);
  uint8_t *copy = malloc(n);
  if (!copy) return 0;
  memcpy(copy, px, n);
  os_unfair_lock_lock(&present_mu);
  if (!atlas_put_room()) {
    os_unfair_lock_unlock(&present_mu);
    free(copy);
    return 0;
  }
  int ow = atlas_occ_mark(color, x, y, w, h);
  if (atlas_reset_drain) {
    ow = 1;
    atlas_reset_drain = 0;
  }
  if (ow) atomic_fetch_add_explicit(&atlas_overwrite_seq, 1, memory_order_relaxed);
  atlas_puts[atlas_puts_n++] = (AtlasPut){++atlas_seq, color, x, y, w, h, copy, 0, NULL, ow};
  os_unfair_lock_unlock(&present_mu);
  return 1;
}

// The atlas `color` made texture `t`'s pages (a PAGES op, on the thread that draws): the pages both have copied into it,
// put in the old one's place. Copied on the CPU, as every glyph is put in (replaceRegion): the CPU's is what the atlas
// holds on any Mac, a blit's slices on the GPU were lost on a paravirtual one (GitHub's macOS runners), and nothing waits
// for the GPU. What the GPU still draws with the old one keeps it till done.
// Where there is no memory to copy through, the old texture stays, as many pages as it has are the most from now on
// and every glyph is drawn again (atlas_lost: the generation moves on, mb_render_atlas_lost_bumps).
static int atlas_plots_grid(int c) { return (c ? MB_ATLAS_COLOR_SIDE : MB_ATLAS_SIDE) >> 9; }

// The plots the texels x, y, w x h of page `page` of atlas `c` reach, written (the thread that draws).
static void atlas_plots_mark(int c, int page, int x, int y, int w, int h) {
  int grid = atlas_plots_grid(c);
  if (page < 0 || page >= MB_ATLAS_PAGES_MOST || w <= 0 || h <= 0 || x < 0 || y < 0 || grid <= 0 || grid > 8) return;
  int px1 = MIN((x + w - 1) >> 9, grid - 1), py1 = MIN((y + h - 1) >> 9, grid - 1);
  for (int py = y >> 9; py <= py1; py++)
    for (int px = x >> 9; px <= px1; px++) atlas_written_plots[c][page] |= 1ULL << (py * grid + px);
}

// Pages from `from` on of atlas `c` no longer written (their texture gone or shrunk).
static void atlas_plots_forget(int c, int from) {
  for (int p = from < 0 ? 0 : from; p < MB_ATLAS_PAGES_MOST; p++) atlas_written_plots[c][p] = 0;
}

static void atlas_pages_put(int color, id<MTLTexture> t) {
  id<MTLTexture> old = color ? catlas : atlas;
  int c = color ? 1 : 0, grid = atlas_plots_grid(c);
  NSUInteger keep = old ? MIN(old.arrayLength, t.arrayLength) : 0;
  NSUInteger side = MIN(old ? old.width : 0, t.width), texel = color ? 4 : 1;
  // (a plot's rows a strip at a time, 256 KiB: a words' plot in one)
#if TARGET_OS_OSX
  // Only the serial drawing thread copies pages. Allow no allocation failure after accepting a glyph
  // beyond the smaller texture: its old page count alone would not tell the host anything was lost.
  static uint8_t rows[256 * 1024];
#else
  int any = 0;
  for (NSUInteger i = 0; i < keep; i++) any |= atlas_written_plots[c][i] != 0;
  uint8_t *rows = any ? malloc(256 * 1024) : NULL;
  if (any && !rows) {
    atomic_store(&atlas_fail_most[color], (int)old.arrayLength);
    atomic_fetch_add(&atlas_lost, 1);
    return;
  }
#endif
  // (only the plots a glyph was put into: the rest of the old texture was never written, nor need its texels be
  // committed in the new one)
  for (NSUInteger i = 0; i < keep; i++) {
    uint64_t mask = atlas_written_plots[c][i];
    for (int b = 0; mask && b < grid * grid; b++) {
      if (!(mask & (1ULL << b))) continue;
      NSUInteger x0 = (NSUInteger)(b % grid) << 9, y0 = (NSUInteger)(b / grid) << 9;
      if (x0 >= side || y0 >= side) continue;
      NSUInteger w = MIN((NSUInteger)512, side - x0), hh = MIN((NSUInteger)512, side - y0), row = w * texel;
      NSUInteger strip = MAX((NSUInteger)1, MIN(hh, (NSUInteger)(256 * 1024) / row));
      for (NSUInteger y = 0; y < hh; y += strip) {
        MTLRegion r = MTLRegionMake2D(x0, y0 + y, w, MIN(strip, hh - y));
        [old getBytes:rows bytesPerRow:row bytesPerImage:0 fromRegion:r mipmapLevel:0 slice:i];
        [t replaceRegion:r mipmapLevel:0 slice:i withBytes:rows bytesPerRow:row bytesPerImage:0];
      }
    }
  }
#if !TARGET_OS_OSX
  free(rows);
#endif
  // (pages past the new texture's, or all of the old where there was none, hold nothing now)
  atlas_plots_forget(c, (int)keep);
  if (color) catlas = t;
  else atlas = t;
  atomic_store(&atlas_held[color], (int)t.arrayLength);
}

// The words' atlas given back (atlas_give_back: no window shown) made again as the first glyph is put in or drawn from
// it after: as many pages as it had, empty, the app placing its glyphs anew (the generation moved on:
// mb_render_atlas_lost_bumps). The colour glyphs' is made only as the first colour glyph is put in (catlas_ensure) or
// its pages are asked for (atlas_resize): drawn from before, the clear stand-in (stand_catlas) is, the same pixels as
// an empty page. The thread that draws, or the main thread once the queue has drawn what it holds.
static void atlas_ensure(void) {
  if (!atlas) atlas = atlas_initial(0);
}
static void catlas_ensure(void) {
  if (!catlas) catlas = atlas_initial(1);
}

// Acquire `need` permits from `inflight` within `timeout_ms` total wall time, then immediately signal
// back the exact number acquired. Returns 1 if all `need` permits were drained, 0 on timeout.
static int inflight_drain_bounded(int need, int timeout_ms) {
  if (!inflight || need <= 0) return 1;
  uint64_t deadline_ns = (uint64_t)(timeout_ms > 0 ? timeout_ms : 0) * NSEC_PER_MSEC;
  dispatch_time_t deadline = dispatch_time(DISPATCH_TIME_NOW, (int64_t)deadline_ns);
  int acquired = 0;
  for (int i = 0; i < need; i++) {
    if (dispatch_semaphore_wait(inflight, deadline) != 0) break;
    acquired++;
  }
  for (int i = 0; i < acquired; i++) dispatch_semaphore_signal(inflight);
  return acquired == need;
}

static uint64_t gpu_backoff_delay_ms(int streak) {
  if (streak <= 0) return 0;
  int shift = streak > 5 ? 5 : streak - 1;
  uint64_t base = (uint64_t)(gpu_backoff_base_ms > 0 ? gpu_backoff_base_ms : 1);
  uint64_t cap = (uint64_t)(gpu_backoff_max_ms > 0 ? gpu_backoff_max_ms : 1);
  uint64_t ms = base << shift;
  return ms > cap ? cap : ms;
}

// The glyphs kept put into the atlases, in order, those numbered up to `upto`.
// `held_permits`: how many permits of `inflight` the caller already holds (0 or 1). Before any upload that overwrites
// previously occupied atlas texels, wait (bounded to `wait_ms`) for the remaining in-flight GPU command buffers to
// finish sampling the old texels and invalidate cached glass slots. Returns 1 if flushed up to `upto`, 0 if an
// overwrite drain timed out (leaving the unconsumed op at `atlas_puts_head` for the next frame).
// Threading invariant: only serial `present_q` or the main thread after `present_drain()` may acquire `inflight`
// permits or call `atlas_flush`, so no two CPU threads can hold permits simultaneously and draining `3 - held_permits`
// is deadlock-free. Never call `atlas_flush` or wait on `inflight` from another thread.
static int atlas_flush_budget(uint64_t upto, int held_permits, int wait_ms) {
  int drained = 0;
  for (;;) {
    os_unfair_lock_lock(&present_mu);
    AtlasPut p = {0};
    int has = atlas_puts_head < atlas_puts_n && atlas_puts[atlas_puts_head].seq <= upto;
    if (has) p = atlas_puts[atlas_puts_head];
    if (has && (!p.overwrite || drained)) atlas_puts_head++;
#if TARGET_OS_OSX
    // Borrow the last growth this frame can see, never past a drain (including a shrink).
    // Only the texture escapes the lock: producers may move the queue as soon as we unlock.
    id<MTLTexture> larger = nil;
    if (p.tex && !p.overwrite && atlas_ops_owed > 1) {
      for (size_t i = atlas_puts_head; i < atlas_puts_n; i++) {
        const AtlasPut *q = &atlas_puts[i];
        if (q->seq > upto || q->overwrite) break;
        if (!q->tex || q->color != p.color) continue;
        id<MTLTexture> qt = (__bridge id<MTLTexture>)q->tex;
        id<MTLTexture> best = larger ? larger : (__bridge id<MTLTexture>)p.tex;
        if (qt.arrayLength > best.arrayLength || (qt.arrayLength == best.arrayLength && qt.width > best.width))
          larger = qt;
      }
    }
#endif
    os_unfair_lock_unlock(&present_mu);
    if (!has) return 1;
    if (p.overwrite && !drained) {
      if (!inflight_drain_bounded(3 - held_permits, wait_ms)) return 0;
      slots_invalidate();
      drained = 1;
      os_unfair_lock_lock(&present_mu);
      if (atlas_puts_head < atlas_puts_n && atlas_puts[atlas_puts_head].seq == p.seq) {
        p = atlas_puts[atlas_puts_head++];
      } else {
        os_unfair_lock_unlock(&present_mu);
        continue;
      }
      os_unfair_lock_unlock(&present_mu);
    }
    if (p.tex) {
      id<MTLTexture> target = (__bridge_transfer id<MTLTexture>)p.tex;
#if TARGET_OS_OSX
      if (larger) target = larger;
      id<MTLTexture> current = p.color ? catlas : atlas;
      // A previous growth may already have installed this texture. Each op is still
      // consumed once, with every upload between them executed in order.
      if (p.overwrite || current.width < target.width || current.arrayLength < target.arrayLength)
#endif
        atlas_pages_put(p.color, target);
      os_unfair_lock_lock(&present_mu);
      atlas_ops_owed--;
      os_unfair_lock_unlock(&present_mu);
      continue;
    }
    if (p.color) catlas_ensure();
    else atlas_ensure();
    id<MTLTexture> t = p.color ? catlas : atlas;
    int side = (int)t.height, page = side > 0 ? p.y / side : 0;
    if (t && page < (int)t.arrayLength && p.x + p.w <= (int)t.width && p.y - page * side + p.h <= side) {
      [t replaceRegion:MTLRegionMake2D(p.x, p.y - page * side, p.w, p.h) mipmapLevel:0 slice:(NSUInteger)page
             withBytes:p.px bytesPerRow:(NSUInteger)p.w * (p.color ? 4 : 1) bytesPerImage:0];
      atlas_plots_mark(p.color ? 1 : 0, page, p.x, p.y - page * side, p.w, p.h);
    }
    free(p.px);
  }
}

static int atlas_flush(uint64_t upto, int held_permits) {
  return atlas_flush_budget(upto, held_permits, inflight_wait_atlas_ms);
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
static void glass_forget(void);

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

// Offscreen blur layers (kind == 14 PUSH_BLUR_LAYER / kind == 15 POP_BLUR_LAYER): lazily allocated on first use.
#define MB_BLUR_LAYERS 4
typedef struct { int px0, py0, w, h, active; float sigma; } BlurFrame;
static id<MTLTexture> bl_tex[MB_BLUR_LAYERS];
static int bl_w, bl_h;

static void ensure_blur_layer(int depth, int tw, int th) {
  if (bl_w != tw || bl_h != th) {
    for (int j = 0; j < MB_BLUR_LAYERS; j++) bl_tex[j] = nil;
    bl_w = tw;
    bl_h = th;
  }
  if (!bl_tex[depth]) bl_tex[depth] = level_tex(MTLPixelFormatBGRA8Unorm, tw, th);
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
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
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
static int through_n;
static float through_tid[MB_THROUGH];
// (those of the frame being drawn: its MBFrame's, or the main thread's as it draws one itself; none read back)
static int at_through_n;
static float at_through_tid[MB_THROUGH];

static int in_through(const float *tids, int n, float tid) {
  for (int i = 0; i < n; i++)
    if (tids[i] == tid) return 1;
  return 0;
}

static int is_through(float tid) { return in_through(through_tid, through_n, tid); }

// what of instance b shows: its rect cut by its clip's (x0 y0 x1 y1); 0 when nothing does
static int shows_of(const float *b, float r[4]) {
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
static float glass_reach_of(const float *b) {
  int kind = (int)(b[5] + 0.5f);
  float blur = glass_blur_of(b);
  if (kind != 6) return 3.0f * blur;
  float clear_refract_scale = (fabsf(b[7]) < 0.01f && b[11] > 0.005f && b[11] < 0.31f) ? 2.20f : 1.0f;
  return 3.0f * blur + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + (b[23] < -0.5f ? 8.0f : 0.0f);
}

// The frame's frosted and liquid glass over holes (kind 9) painted before it: its captures through, and every instance
// of them a backdrop over the views whose holes were painted before it (the last of them: `under`), at that view's place
// among them. Told to the views (which say whether they can frost: else none is through, the glass as before).
// Returns whether any hole shows in this frame.
static int glass_through(const float *f, int32_t count) {
  float holes[MB_HOLES][4];
  int nh = 0, has_hole = 0;
  through_n = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *b = f + i * MB_INST;
    int kind = (int)(b[5] + 0.5f);
    float r[4];
    if (kind == 9) {
      if (shows_of(b, r)) {
        has_hole = 1;
        if (nh < MB_HOLES) memcpy(holes[nh++], r, sizeof r);
      }
      continue;
    }
    if ((kind != 5 && kind != 6) || (kind == 5 && b[22] < -0.5f) || b[20] >= 0 || !nh || through_n >= MB_THROUGH ||
        is_through(b[20]) || !shows_of(b, r))
      continue;
    // (its blur and liquid refraction reach a hole near it too)
    float m = glass_reach_of(b);
    for (int h = 0; h < nh; h++)
      if (holes[h][0] < r[2] + m && r[0] - m < holes[h][2] && holes[h][1] < r[3] + m && r[1] - m < holes[h][3]) {
        through_tid[through_n++] = b[20];
        break;
      }
  }
  double frosts[MB_FROSTS * MB_FROST_N];
  float frost_tid[MB_FROSTS];
  int n = 0;
  int32_t under = 0;
  int overflowed = 0;
  // Instances are in content points; the system views underneath are placed in window points (the layer's scale read
  // only where glass is through: none, no Core Animation asked).
  double zoom = 1.0;
  if (through_n && mlayer && mlayer.contentsScale > 0) zoom = vscale / mlayer.contentsScale;
  for (int32_t i = 0; i < count && through_n; i++) {
    const float *b = f + i * MB_INST;
    int kind = (int)(b[5] + 0.5f);
    float r[4];
    if (kind == 9) {
      // b[20] >= MB_VIEW_TEX (2^23) has float32 ULP == 1.0, so adding 0.5f would round odd view IDs up to even!
      if (shows_of(b, r)) under = (int32_t)b[20] - MB_VIEW_TEX;
      continue;
    }
    if ((kind != 5 && kind != 6) || (kind == 5 && b[22] < -0.5f) || !is_through(b[20]) || under <= 0 ||
        !shows_of(b, r))
      continue;
    if (n >= MB_FROSTS) {
      // Drop any tid that could not fit all its instances within MB_FROSTS so it never renders transparent without a CABackdropLayer.
      for (int t = 0; t < through_n; t++) {
        if (through_tid[t] == b[20]) {
          through_tid[t] = through_tid[--through_n];
          overflowed = 1;
          break;
        }
      }
      continue;
    }
    frost_tid[n] = b[20];
    double *e = frosts + n++ * MB_FROST_N;
    int has_rr = fmaxf(fmaxf(fabsf(b[36]), fabsf(b[37])), fmaxf(fabsf(b[38]), fabsf(b[39]))) > 0.0f;
    for (int k = 0; k < 4; k++) {
      e[k] = r[k] * zoom;
      e[4 + k] = b[k] * zoom;
      e[8 + k] = (has_rr ? b[36 + k] : b[4]) * zoom;
    }
    e[12] = glass_blur_of(b) * zoom;
    e[13] = b[6];
    e[14] = b[15];
    e[15] = under;
  }
  if (overflowed) {
    int kept = 0;
    for (int i = 0; i < n; i++) {
      if (is_through(frost_tid[i])) {
        if (kept != i) memcpy(frosts + kept * MB_FROST_N, frosts + i * MB_FROST_N, MB_FROST_N * sizeof(double));
        kept++;
      }
    }
    n = kept;
  }
  if (!mb_views_frost(n, frosts)) through_n = 0;
  if (rw) rw->had_frost = n > 0;
  return has_hole;
}

// What a capture of glass is of, worked out before any of the GPU's work: its rectangle in the target's pixels, how
// many times it is halved (k, at most 3) and the Gaussian left after (sg), and the glass's own numbers (gu's but map
// and uvc, which follow from these and the level's size). Zeroed whole first, so two of the same compare the same.
typedef struct {
  int px0, py0, w, h, k, contained, progressive, dual_scale;
  int vis_x, vis_y, vis_w, vis_h;
  float sg, sp, dual_w, dual_wsp;
  float fade[4], fadex[4];
  GU g;
  MBContained edge;
} Grab;

// The capture the run [start, end) of glass makes, of a target tw × th pixels; 0 when none of it shows.
// Frosted glass of the same capture further on (glass.pion shares_capture) is under it too.
static int grab_of_with_donors(Grab *m, const float *f, int32_t start, int32_t end, int32_t count, int tw, int th,
                               const int *donor_of) {
  memset(m, 0, sizeof *m);
  const float *a = f + start * MB_INST;
  // For frosted glass (kind 5), negative slot 7 is contained; for liquid glass (kind 6), negative slot 7 encodes clear-lens zoom.
  int kind = (int)(a[5] + 0.5f);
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
      float m23 = fmaxf(unmerged_liquid ? b[23] : a[23], 0.0f) + ((unmerged_liquid && b[23] < -0.5f) ? 8.0f : 0.0f);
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
    } else if (kind == 5 && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f && b[23] > -2.5f) {
      bx0 = fmaxf(b[0] - 8.0f, b[16]); by0 = fmaxf(b[1] - 8.0f, b[17]);
      bx1 = fminf(b[0] + b[2] + 8.0f, b[18]); by1 = fminf(b[1] + b[3] + 8.0f, b[19]);
    }
    x0 = fminf(x0, bx0); y0 = fminf(y0, by0); x1 = fmaxf(x1, bx1); y1 = fmaxf(y1, by1);
  }
  if (kind == 5 || unmerged_liquid) {
    for (int32_t i = end; i < count; i++) {
      const float *b = f + i * MB_INST;
      if (b[20] != a[20]) continue;
      if (unmerged_liquid) {
        float m23 = fmaxf(b[23], 0.0f) + (b[23] < -0.5f ? 8.0f : 0.0f);
        x0 = fminf(x0, b[0] - m23); y0 = fminf(y0, b[1] - m23);
        x1 = fmaxf(x1, b[0] + b[2] + m23); y1 = fmaxf(y1, b[1] + b[3] + m23);
        {
          float bm = 3.0f * blur + b[21] * clear_refract_scale * (1.0f + fabsf(b[22])) + fmaxf(b[23], 0.0f) + 2.0f;
          if (bm > margin) margin = bm;
        }
      } else {
        float t5 = (b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f && b[23] > -2.5f) ? 8.0f : 0.0f;
        x0 = fminf(x0, fmaxf(b[0] - t5, b[16])); y0 = fminf(y0, fmaxf(b[1] - t5, b[17]));
        x1 = fmaxf(x1, fminf(b[0] + b[2] + t5, b[18])); y1 = fmaxf(y1, fminf(b[1] + b[3] + t5, b[19]));
      }
    }
  }
  // (what bare adaptive words after it sample, behind their whole box (glass_damage.h mb_bare_text_box): in the capture
  // too, not clamped to its edge; but those a donor's capture serves, compute_donor_plan)
  float cap_x0 = x0, cap_y0 = y0, cap_x1 = x1, cap_y1 = y1;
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
    if ((bk == 5 || bk == 6) && b[20] < 0.0f && b[20] != a[20]) break;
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
  m->g.misc[1] = in_through(at_through_tid, at_through_n, a[20]) ? 1.0f : 0.0f;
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
  m->contained = is_contained ? mb_contained_make(&m->edge, a, px0 / sc, py0 / sc, 1.0f / sc, 1.0f / sc) : 0;
  m->progressive = is_progressive;
  m->dual_scale = is_dual;
  m->dual_w = dual_w;
  m->dual_wsp = is_dual ? 14.0f : 0.0f;
  if (is_progressive) {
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
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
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

static BOOL ad_rb_uses_shared_tex(void) {
#if TARGET_OS_OSX
  return dev && [dev supportsFamily:MTLGPUFamilyApple1];
#else
  return YES;
#endif
}

static int blur_into(id<MTLCommandBuffer> cb, id<MTLTexture> target, const Grab *m, id<MTLTexture> out) {
  if (!cb || !target || !out) return 0;
  blurs_made++;
  ensure_levels(m->w, m->h, (int)target.width, (int)target.height);
  int k = m->k;
  int raw_copy = !m->dual_scale && !m->progressive && !m->contained && k == 0 && m->sg <= 0.3f;
  if (!raw_copy && !lv[0]) return 0;
  if (!copy_rect_render(cb, target, m->px0, m->py0, m->w, m->h, raw_copy ? out : lv[0], 0, 0, NO, YES)) return 0;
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
    float prev_var = 0.0f;
    for (int j = 1; j <= k; j++) {
      post_pass(cb, lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, NULL);
      float target_px = powf(fmaxf(m->sp, 1.0f), (float)j / (float)k);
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
    prog.clip[0] = m->sp; prog.clip[1] = (float)k;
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
  Grab grab;
  double key[7];
  int valid;
  int tid;
  unsigned used;
  uint64_t gen;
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
static int32_t under_whole, under_picked;

static MBRenderWin *at_win;
static int at_frame_no_glass;
static int at_frame_no_veil;

static void ad_forget(MBRenderWin *w) {
  if (!w) return;
  int wid = (int)(w - render_wins);
  memset(w->ad_slots, 0, sizeof w->ad_slots);
  if (wid >= 0 && wid < MB_WINS) atomic_fetch_add(&win_ad_rb_epoch[wid], 1);
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) atomic_store(&w->ad_conv_serial[i], 0);
  w->ad_rb_cur = -1;
  w->ad_track_mask = 0;
  w->ad_cur_mask = 0;
  w->ad_last_time = 0.0;
  atomic_store(&w->ad_settling, 0);
  atomic_store(&w->ad_drawing, 0);
  atomic_store(&w->ad_has_adaptive, 0);
  os_unfair_lock_lock(&present_mu);
  w->ad_settle_dirty = (MBDirty){0};
  os_unfair_lock_unlock(&present_mu);
  memset(w->veil_slots, 0, sizeof w->veil_slots);
  w->veil_any_active = 0;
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
static int ad_rb_force_off = -1;  // MBUI_AD_READBACK=0: settled by time alone, as before (tests compare)
static int ad_rb_wanted(int is_new, int slot_changed, float tint_a, double settle_left, double dt) {
  if (ad_rb_force_off < 0) {
    const char *e = getenv("MBUI_AD_READBACK");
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
    const char *e = getenv("MBUI_AD_READBACK");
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
    float tid = a[20];
    for (int32_t i = start; i < count && ni < MB_ADAPTIVE_MAX; i++) {
      const float *b = f + (size_t)i * MB_INST;
      if (b[20] != tid) continue;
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
        atomic_load_explicit(&w->ad_conv_serial[sid], memory_order_acquire) >= s->settle_serial) {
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
      id<MTLRenderCommandEncoder> pe = [cb renderCommandEncoderWithDescriptor:prp];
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
      if (atomic_load(&w->ad_rb_busy[idx])) continue;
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
        atomic_store(&w->ad_rb_busy[idx], 1);
        copy_rect_render(cb, w->ad_tex[cur], 0, 0, MB_ADAPTIVE_MAX, 1, w->ad_rb_tex[idx], 0, 0, NO, YES);
      } else {
        if (!w->ad_rb[idx]) w->ad_rb[idx] = mb_new_buf(MB_ADAPTIVE_MAX * 4 * 2, MTLResourceStorageModeShared);
        if (!w->ad_rb[idx]) break;
        atomic_store(&w->ad_rb_busy[idx], 1);
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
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
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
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

// The frame's adaptive state read back where an update of it was asked to be (ad_run_updates_batch), its slots' after
// set beside before in the buffer and compared once `cb` (the frame's last command buffer, committed after every one its
// updates are in; `ccb` the other one, nil none) completes: a slot whose 16-bit state and latch are as they were has
// settled as of `serial` (ad_conv_serial, its settling ended at its next update or the frame's end). Nothing waits for
// it; the ring's buffer is the handler's till it is done.
#ifdef MB_RENDER_TEST_HOOKS
static _Atomic int ad_rb_test_hold;
static _Atomic uint32_t ad_rb_test_held_mask;
static _Atomic uint64_t ad_rb_test_held_serial;
static _Atomic int ad_rb_test_starts;
#endif

static void ad_rb_finish(id<MTLCommandBuffer> cb, id<MTLCommandBuffer> ccb, MBRenderWin *w, uint64_t serial) {
  if (!w || w->ad_rb_cur < 0) return;
  int idx = w->ad_rb_cur;
  uint32_t mask = w->ad_track_mask;
  w->ad_rb_cur = -1;
  w->ad_track_mask = 0;
  BOOL shared_tex = ad_rb_uses_shared_tex();
  id<MTLTexture> rb_tex = shared_tex ? w->ad_rb_tex[idx] : nil;
  id<MTLBuffer> rb = shared_tex ? nil : w->ad_rb[idx];
  if (!cb || !mask || (!rb_tex && !rb) || !w->ad_tex[w->ad_cur]) {
    atomic_store(&w->ad_rb_busy[idx], 0);
    return;
  }
#ifdef MB_RENDER_TEST_HOOKS
  atomic_fetch_add(&ad_rb_test_starts, 1);
#endif
  if (rb_tex) {
    copy_rect_render(cb, w->ad_tex[w->ad_cur], 0, 0, MB_ADAPTIVE_MAX, 1, rb_tex, 0, 1, NO, NO);
  } else {
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:w->ad_tex[w->ad_cur] sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(MB_ADAPTIVE_MAX, 1, 1) toBuffer:rb destinationOffset:MB_ADAPTIVE_MAX * 4
    destinationBytesPerRow:MB_ADAPTIVE_MAX * 4 destinationBytesPerImage:MB_ADAPTIVE_MAX * 4];
    [bl endEncoding];
  }
  w->ad_rb_i = (idx + 1) % MB_AD_RB_N;
  int wid = (int)(w - render_wins);
  unsigned epoch = (wid >= 0 && wid < MB_WINS) ? atomic_load(&win_ad_rb_epoch[wid]) : 0;
  [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
    // (the frame's other command buffer, the canvas's its updates may be in, completed too)
    if (done.status == MTLCommandBufferStatusCompleted && (!ccb || ccb.status == MTLCommandBufferStatusCompleted) &&
        wid >= 0 && wid < MB_WINS && atomic_load(&win_ad_rb_epoch[wid]) == epoch) {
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
      } else {
        prev = (const uint8_t *)rb.contents;
        next = prev + MB_ADAPTIVE_MAX * 4;
      }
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
        uint64_t was = atomic_load_explicit(&w->ad_conv_serial[s], memory_order_relaxed);
        while (was < serial &&
               !atomic_compare_exchange_weak_explicit(&w->ad_conv_serial[s], &was, serial, memory_order_release,
                                                      memory_order_relaxed)) {
        }
      }
    }
    atomic_store(&w->ad_rb_busy[idx], 0);
  }];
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
static void veil_find(MBRenderWin *w, float *f, int32_t count) {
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
    if ((bk == 5 || bk == 6) && b[20] < 0.0f && b[20] != tid) {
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
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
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
      if ((bk == 5 || bk == 6) && b[20] < 0.0f && b[20] != tid) {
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
    if (s->settle_left > 0.0 && atomic_load_explicit(&w->ad_conv_serial[i], memory_order_acquire) >= s->settle_serial)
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
// their settling began (ad_conv_serial) and its bare words' eased: their settling ended (present_q's, as the slots are).
static int ad_settled(MBRenderWin *w) {
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    MBAdSlot *s = &w->ad_slots[i];
    if (!s->active || s->settle_left <= 0.0) continue;
    if (atomic_load_explicit(&w->ad_conv_serial[i], memory_order_acquire) < s->settle_serial) return 0;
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
    if (s->under[(size_t)p * MB_INST + 20] == target) return 1;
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

static void slots_drop_textures(void) {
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

static void glass_free(void) {
  glass_free_shared();
  for (int i = 0; i < MB_WINS; i++) {
    render_wins[i].ad_tex[0] = nil;
    render_wins[i].ad_tex[1] = nil;
    render_wins[i].ad_peak_tex = nil;
    render_wins[i].veil_tex[0] = nil;
    render_wins[i].veil_tex[1] = nil;
    ad_forget(&render_wins[i]);
  }
  glass_forget();
}

// Glass's textures (its levels as big as the largest capture yet, a copy a slot) let go of once this many frames in a
// row drew no glass (a sheet closed, the composer gone): held on, they are tens of MB at a window's size.
#define MB_GLASS_IDLE 180
static int glass_idle_frames;

static void glass_idle_tick(int glass) {
  if (glass) glass_idle_frames = 0;
  else if (glass_idle_frames < MB_GLASS_IDLE && ++glass_idle_frames == MB_GLASS_IDLE && lv_w > 0) glass_free();
}

static void glass_forget(void) {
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
  float e = (kind == 2 || kind == 14 || kind == 15) ? fabsf(b[7]) * 3.0f + 2.0f : 1.0f;
  // (liquid: its group's bounds, each shape and the first's reach round it, 2 more: grab_of; bubble tails: +9pt)
  int tail_05 = (kind == 0 || kind == 5) && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f && b[23] > -2.5f;
  if (kind == 6) e = fmaxf(fmaxf(b[23], f[(size_t)run * MB_INST + 23]), 0.0f) + ((b[23] < -0.5f) ? 9.0f : 2.0f);
  else if (tail_05) e = 9.0f;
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
static id<MTLTexture> layer_tex_of(int lid);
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
      float tid = bi[20];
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
        while (run > 0 && f[(size_t)(run - 1) * MB_INST + 20] == tid) run--;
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
          if (f[(size_t)j * MB_INST + 20] == tid) { first_i = j; break; }
        }
        int32_t run_end = first_i + 1;
        while (run_end < count && f[(size_t)run_end * MB_INST + 20] == tid) {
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
  int32_t picked = 0, run = 0;
  for (int32_t i = 0; i < start; i++) {
    float tid = f[(size_t)i * MB_INST + 20];
    if (i > 0 && tid != f[(size_t)(i - 1) * MB_INST + 20]) run = i;
    int k = (int)(f[(size_t)i * MB_INST + 5] + 0.5f);
    if (k == 8) {
      int32_t cn = (int32_t)(f[(size_t)i * MB_INST + 12] + 0.5f);
      if (cn < 0) cn = 0;
      if (i + 1 + cn > start) cn = start - i - 1;
      if (blur_hit || reaches(f, i, run, dep)) {
        for (int32_t j = i; j <= i + cn; j++) {
          const float *bj = f + (size_t)j * MB_INST;
          int32_t jtid = (int32_t)bj[20];
          if (jtid > MB_LAYER_TEX) {
            if (!layer_tex_of(jtid - MB_LAYER_TEX)) return 0;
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
    int32_t itid = (int32_t)tid;
    if (itid > MB_LAYER_TEX) {
      if (!layer_tex_of(itid - MB_LAYER_TEX)) return 0;
    } else if (itid > MB_STREAM_TEX) return 0;
    memcpy(under_now + off, f + (size_t)i * MB_INST, MB_INST * sizeof(float));
    off += MB_INST;
    picked++;
  }
  (void)pieces;
  under_now_n = off;
  under_whole = 0;
  under_picked = picked;
  return 1;
}

// The slot whose blur is of what the capture now is (under_now), or -1.
static int slot_same(const Grab *m, const double key[7]) {
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    GlassSlot *s = &slots[i];
    if (s->valid && s->under_n == under_now_n && s->whole == under_whole && s->picked == under_picked &&
        memcmp(&s->grab, m, sizeof *m) == 0 && memcmp(s->key, key, sizeof s->key) == 0 &&
        memcmp(s->under, under_now, under_now_n * sizeof(float)) == 0)
      return i;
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
    int t = (int)pk[20];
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
    int tid = (int)p[20];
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
                  float tid_j = bj[20];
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
static int slot_blur(id<MTLCommandBuffer> cb, id<MTLTexture> target, const Grab *m, unsigned frame_clock,
                     uint32_t pinned, int tid) {
  blur_ready(m, (int)target.width, (int)target.height);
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
  if (!blur_into(cb, target, m, slot_bt[i])) {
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
  s->whole = under_whole;
  s->picked = under_picked;
  s->grab = *m;
  memcpy(s->key, key, sizeof s->key);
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

void mb_host_render_dirty(double x, double y, double w, double h) { dirty_add(&rw->said, x, y, w, h); }
void mb_host_render_scroll_shift(double cx, double cy, double cw, double ch, int32_t dx_px, int32_t dy_px) {
  (void)cx;
  (void)cy;
  (void)cw;
  (void)ch;
  // Metal does not implement scroll-blit yet: fail-open to a whole-frame redraw on any non-zero shift.
  if ((dx_px != 0 || dy_px != 0) && rw) dirty_add(&rw->said, 0.0, 0.0, -1.0, -1.0);
}
void mb_host_glass_light_angle(double rad) {
  float a = (float)rad;
  if (a != g_light_angle) { g_light_angle = a; if (rw) shown_ok = 0; }
}

// The parts of a target tw × th pixels a frame draws, from what was said of them (`d`, a frame nothing was said for
// drawn whole), into `r`: how many (0 none), -1 all of it. `kept`: the target holds the frame before.
static int take_parts(const MBDirty *d, int tw, int th, int kept, MTLScissorRect r[MB_PARTS]) {
  if (!d->told || d->whole || !kept || pictures_missing) return -1;
  int k = 0;
  for (int i = 0; i < d->n; i++) {
    // (whole pixels round it, and one more: the app's part reaches its pixels' antialiasing, not their rounding)
    const double *e = d->r[i];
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
  id<MTLRenderCommandEncoder> enc;
  id<MTLRenderPipelineState> pipe;
  id<MTLTexture> tex1;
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

// The exponent a dark glyph's partial cover is raised to (fmain, ffast_ui: mb_text_cov), as Skia's mask gamma does
// for dark words on light: its edge pixels a little fuller, none it does not cover; eased to 1 from luma 0.35 to 0.65,
// so light words on dark are drawn with their bare cover. 1 where the cover is smoothed already (MBUI_FONT_SMOOTHING
// set to anything but "0", as apple_text.m's mac_smooths_fonts), and on iOS.
#define MB_TEXT_DARK_GAMMA 0.88f
static inline float mb_text_dark_gamma(void) {
#if TARGET_OS_OSX
  const char *env = getenv("MBUI_FONT_SMOOTHING");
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
  id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
  rp.colorAttachments[0].texture = nil;
  if (vpw > 0 && vph > 0) {
    [enc setViewport:(MTLViewport){0, 0, (double)vpw, (double)vph, 0, 1}];
    [enc setScissorRect:(MTLScissorRect){0, 0, (NSUInteger)vpw, (NSUInteger)vph}];
  }
  // (text_gamma: dark words' cover's exponent, mb_text_cov)
  struct { float vp[2]; float scale; float text_gamma; float origin[2]; float pad2[2]; } u = {
    {vp_w, vp_h}, (float)at_scale, mb_text_dark_gamma(), {ox, oy}, {0, 0}};
  [enc setRenderPipelineState:p];
  [enc setVertexBuffer:buf offset:0 atIndex:0];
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
  return enc;
}

static id<MTLRenderCommandEncoder> begin_pass(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> p,
                                              id<MTLBuffer> buf, int clear, double r, double g, double b, double alpha,
                                              MBEncState *st) {
  return begin_pass_ex(cb, target, p, buf, clear, r, g, b, alpha, 0.0f, 0.0f, (float)at_w, (float)at_h, 1, 0, 0, st);
}

// Instances start to end drawn, each that pays for it in strips (bands.h), the rest as they come. The pass's pipeline
// is p when called, and p again when done.
static void draw_banded(MBEncState *es, id<MTLRenderPipelineState> p, const float *f, int32_t start,
                        int32_t end, int32_t count, int tw, int th) {
  MB_TEST_COUNT(mb_test_draw_banded_calls);
  id<MTLRenderCommandEncoder> enc = es->enc;
  MBStrip to = sc_on ? mb_strip((int)sc.x, (int)sc.y, (int)(sc.x + sc.width), (int)(sc.y + sc.height))
                     : mb_strip(0, 0, tw, th);
  MBStrip st[MB_STRIPS];
  int32_t s = start;
  for (int32_t i = start; i < end; i++) {
    if (!mb_band_kind(f, i)) continue;
    int n = mb_bands(f, i, count, (float)at_scale, to, st);
    if (n < 0) continue;
    if (i > s) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:i - s baseInstance:s];
    for (int k = 0; k < n; k++) {
      enc_pipe(es, st[k].flat ? fpipe : p);
      [enc setScissorRect:(MTLScissorRect){(NSUInteger)st[k].x0, (NSUInteger)st[k].y0, (NSUInteger)(st[k].x1 - st[k].x0),
                                           (NSUInteger)(st[k].y1 - st[k].y0)}];
      [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:1 baseInstance:i];
    }
    enc_pipe(es, p);
    [enc setScissorRect:sc_on ? sc : (MTLScissorRect){0, 0, (NSUInteger)tw, (NSUInteger)th}];
    s = i + 1;
  }
  if (end > s) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6 instanceCount:end - s baseInstance:s];
}

static int fast_rect_enabled = -1;

static int fast_rect_on(void) {
  if (fast_rect_enabled < 0) {
    const char *v = getenv("MBUI_FAST_RECT");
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

// (whether MBUI_FAST_RECT allows the fast pipeline at all, fast_rect_on, encode_rects asks once a frame)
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

static id<MTLTexture> layer_tex_of(int lid) {
  if (lid <= 0 || !layer_texs) return nil;
  return layer_texs[@(lid)];
}

// The texture of picture, stream, or offscreen layer `tid` (> 0) for the frame being drawn (at_texs), nil where it has none yet.
static id<MTLTexture> tex_of(int tid) {
  if (tid <= 0) return nil;
  if (at_texs) {
    id t = at_texs[@(tid)];
    return t == (id)NSNull.null ? nil : t;
  }
  return tid > MB_LAYER_TEX ? layer_tex_of(tid - MB_LAYER_TEX)
       : tid > MB_STREAM_TEX ? mb_stream_texture(tid - MB_STREAM_TEX)
       : mb_image_texture(tid);
}

// The textures of the pictures, streams, and layers `f` draws (`count` instances), looked up now (the main thread), for the
// queue to draw them by: a picture's not decoded yet NSNull (drawn without it, encode_missing). Returns nil when no
// instance references an external texture so plain rect/text/shadow frames allocate nothing.
static NSMutableDictionary<NSNumber *, id> *frame_texs(const float *f, int32_t count) {
  NSMutableDictionary<NSNumber *, id> *d = nil;
  int last = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int tid = (int)b[20];
    if (tid <= 0 || tid == last || (int)(b[5] + 0.5f) == 9) continue;
    last = tid;
    if (!d) d = [NSMutableDictionary new];
    NSNumber *k = @(tid);
    if (d[k]) continue;
    id<MTLTexture> t = tid > MB_LAYER_TEX ? layer_tex_of(tid - MB_LAYER_TEX)
                     : tid > MB_STREAM_TEX ? mb_stream_texture(tid - MB_STREAM_TEX)
                     : mb_image_texture(tid);
    d[k] = t ?: (id)NSNull.null;
  }
  return d;
}

// Single-pass scan over frame instances for glass, adaptive glass, live video streams, external textures, veil words
// and (where `out_has_hole` is given) a native view's hole (kind 9): it stops early only once every flag asked is found.
__attribute__((unused)) static void mb_scan_frame_insts_full(const float *f, int32_t count, int *out_glass, int *out_has_ad, int *out_streams,
                                     int *out_has_ext_tex, int *out_has_veil, int *out_has_hole) {
  int glass = 0, has_ad = 0, streams = 0, has_ext_tex = 0, has_veil = 0, has_hole = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int kind = (int)(b[5] + 0.5f);
    float t = b[20];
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

// What of the frame's pictures, streams and layers' textures (slot 20 above 0) the frame shows: only once its drawing
// out (mb_groups_floats_scan) said it has any (MB_SCAN_POS_TEX), so a list scrolled (none) never goes over it again.
static void mb_scan_frame_tex(const float *f, int32_t count, int *out_streams, int *out_has_ext_tex) {
  int streams = 0, has_ext_tex = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    float t = b[20];
    if (!(t > 0.0f)) continue;
    if (!streams && t > (float)MB_STREAM_TEX && t <= (float)MB_LAYER_TEX) streams = 1;
    if (!has_ext_tex && (int)t > 0 && (int)(b[5] + 0.5f) != 9) has_ext_tex = 1;
    if (streams && has_ext_tex) break;
  }
  *out_streams = streams;
  *out_has_ext_tex = has_ext_tex;
}

// The MB_SCAN_* flags of the frame's instances (groups.h mb_inst_scan_flags), all of them gone over: a frame whose
// floats changed after it was drawn out (omit_refused).
static uint32_t mb_scan_frame_flags(const float *f, int32_t count) {
  const uint32_t all = MB_SCAN_GLASS | MB_SCAN_POS_TEX | MB_SCAN_AD | MB_SCAN_VEIL | MB_SCAN_HOLE;
  uint32_t sf = 0;
  for (int32_t i = 0; i < count && sf != all; i++) sf |= mb_inst_scan_flags(f + (size_t)i * MB_INST);
  return sf;
}

// (the five alone, as the tests ask them: the frame's own present takes its flags as it is drawn out)
__attribute__((unused)) static void mb_scan_frame_insts(const float *f, int32_t count, int *out_glass,
                                                        int *out_has_ad, int *out_streams, int *out_has_ext_tex,
                                                        int *out_has_veil) {
  mb_scan_frame_insts_full(f, count, out_glass, out_has_ad, out_streams, out_has_ext_tex, out_has_veil, NULL);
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
    int stid = (int)f[s0 * MB_INST + 20];
    int skind = (int)(f[s0 * MB_INST + 5] + 0.5f);
    int32_t e0 = s0 + 1;
    if (stid < 0) {
      while (e0 < count && (int)f[e0 * MB_INST + 20] == stid) e0++;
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
        int px0 = (int)floorf((bl[0] - margin) * sc_f), py0 = (int)floorf((bl[1] - margin) * sc_f);
        int px1 = (int)ceilf((bl[0] + bl[2] + margin) * sc_f), py1 = (int)ceilf((bl[1] + bl[3] + margin) * sc_f);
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
    const char *e = getenv("MBUI_GLASS_LOOKAHEAD");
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
    int tid = (int)b[20];
    if (tid > 0 && kind != 9 && tid != last_tid) {
      last_tid = tid;
      if (tid <= MB_STREAM_TEX && !tex_of(tid)) return 0;
    }
    if (kind == 6 && b[23] > 0.0f) {
      // (merged liquid: one shape over its run's bounds, each grown by the merge)
      float rt = b[20];
      int32_t run_end = j + 1;
      while (run_end < count && f[(size_t)run_end * MB_INST + 20] == rt &&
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
    if (b[20] < 0.0f) {
      if (run_j < 0 || b[20] != run_tid || f[(size_t)(j - 1) * MB_INST + 20] != b[20]) {
        run_j = j;
        while (run_j > 0 && f[(size_t)(run_j - 1) * MB_INST + 20] == b[20]) run_j--;
        run_tid = b[20];
      }
    } else {
      run_j = -1;
    }
    if (reaches(f, j, b[20] < 0.0f ? run_j : j, box)) return 0;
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
          if (bi[20] != ga[20] || (int)(bi[5] + 0.5f) != 6 || bi[23] > 0.0f) continue;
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
  if (kind == 17 || b[32] != 0.0f) return 1;
  int tail_05 = (kind == 0 || kind == 5) && b[21] == 0.0f && b[22] == 0.0f && b[23] < -0.5f && b[23] > -2.5f;
  float grow = kind == 2 ? fabsf(b[7]) * 3.0f + 2.0f
             : (kind == 6 && b[23] <= 0.0f) ? ((b[23] < -0.5f) ? 9.0f : 2.0f)
             : tail_05 ? 9.0f
             : ((kind == 0 || kind == 4 || kind == 5 || kind == 8 || kind == 9 || kind == 16) ? 1.0f : 0.0f);
  float x0 = fminf(b[0], b[0] + b[2]) - grow;
  float x1 = fmaxf(b[0], b[0] + b[2]) + grow;
  float y0 = fminf(b[1], b[1] + b[3]) - grow;
  float y1 = fmaxf(b[1], b[1] + b[3]) + grow;
  if (b[16] > x0) x0 = b[16];
  if (b[17] > y0) y0 = b[17];
  if (b[18] < x1) x1 = b[18];
  if (b[19] < y1) y1 = b[19];
  mb_inst_round_box(b, &x0, &y0, &x1, &y1);
  if (b[44] > 0.0f || b[45] > 0.0f || b[46] > 0.0f || b[47] > 0.0f) {
    float ox0 = b[40] - 1.0f, oy0 = b[41] - 1.0f, ox1 = b[42] + 1.0f, oy1 = b[43] + 1.0f;
    if (ox0 > x0) x0 = ox0;
    if (oy0 > y0) y0 = oy0;
    if (ox1 < x1) x1 = ox1;
    if (oy1 < y1) y1 = oy1;
  }
  if (x1 <= x0 || y1 <= y0) return 0;
  float px0 = x0 * sx - 2.0f, py0 = y0 * sy - 2.0f;
  float px1 = x1 * sx + 2.0f, py1 = y1 * sy + 2.0f;
  return px1 > (float)rx0 && px0 < (float)rx1 && py1 > (float)ry0 && py0 < (float)ry1;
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
      if (pre_bd == 0 && (int)f[s0 * MB_INST + 20] < 0) { any_glass = 1; break; }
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
        int stid = (int)f[s0 * MB_INST + 20];
        int32_t e0 = s0 + 1;
        if (scan_bd == 0 && stid < 0) {
          while (e0 < count && (int)f[e0 * MB_INST + 20] == stid) {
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
      int stid = (int)f[s0 * MB_INST + 20];
      if (stid >= 0) {
        s0++;
        continue;
      }
      int hole = sk == 9;
      int32_t e0 = s0 + 1;
      while (e0 < count && (int)f[e0 * MB_INST + 20] == stid) {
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
    int tid = (int)f[start * MB_INST + 20];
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
      int px0 = (int)floorf((bl[0] - margin) * sc_f), py0 = (int)floorf((bl[1] - margin) * sc_f);
      int px1 = (int)ceilf((bl[0] + bl[2] + margin) * sc_f), py1 = (int)ceilf((bl[1] + bl[3] + margin) * sc_f);
      if (px0 < 0) px0 = 0;
      if (py0 < 0) py0 = 0;
      if (px1 > tw) px1 = tw;
      if (py1 > th) py1 = th;
      int bw = px1 - px0, bh = py1 - py0;
      if (bw <= 0 || bh <= 0 || (!passthrough && sigma <= 0.0f)) {
        bstack[bdepth++] = (BlurFrame){px0, py0, bw, bh, 0, passthrough ? -1.0f : sigma};
        start++;
        continue;
      }
      [enc endEncoding];
      ensure_blur_layer(bdepth, tw, th);
      if (!bl_tex[bdepth]) {
        encode_degraded = 1;
        bstack[bdepth++] = (BlurFrame){px0, py0, bw, bh, 0, passthrough ? -1.0f : sigma};
        enc = begin_pass(cb, cur_target, p, buf, 0, r, g, b, alpha, &es);
        start++;
        continue;
      }
      bstack[bdepth] = (BlurFrame){px0, py0, bw, bh, 1, passthrough ? -1.0f : sigma};
      cur_target = bl_tex[bdepth];
      bdepth++;
      sc_on = 1;
      sc = (MTLScissorRect){(NSUInteger)px0, (NSUInteger)py0, (NSUInteger)bw, (NSUInteger)bh};
      enc = begin_pass(cb, cur_target, p, buf, 1, 0, 0, 0, 0, &es);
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
        float sp = L.sigma * sc_f;
        while (k < 3 && sp / (float)(1 << (k + 1)) >= 2.0f) k++;
        if (!lv[0] || !lv[k]) {
          encode_degraded = 1;
          passthrough = 1;
        } else {
          float sk = sp / (float)(1 << k);
          float pre = k > 0 ? 0.75f * (1.0f - powf(0.25f, (float)k)) / 3.0f + 1.0f / 6.0f : 0.0f;
          float sg = sqrtf(fmaxf(sk * sk - pre, 0.0f));
          int lw[4], lh[4];
          lw[0] = L.w; lh[0] = L.h;
          for (int j = 1; j <= 3; j++) {
            lw[j] = (lw[j - 1] + 1) / 2;
            lh[j] = (lh[j - 1] + 1) / 2;
          }
          copy_rect_render(cb, bl_tex[bdepth], L.px0, L.py0, L.w, L.h, lv[0], 0, 0, YES, NO);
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
      int parent = bdepth - 1;
      while (parent >= 0 && !bstack[parent].active) parent--;
      cur_target = parent >= 0 ? bl_tex[parent] : target;
      if (parent >= 0) {
        BlurFrame P = bstack[parent];
        sc_on = 1;
        sc = (MTLScissorRect){(NSUInteger)P.px0, (NSUInteger)P.py0, (NSUInteger)P.w, (NSUInteger)P.h};
      } else {
        sc_on = orig_part != NULL;
        if (orig_part) sc = *orig_part;
      }
      enc = begin_pass(cb, cur_target, p, buf, 0, r, g, b, alpha, &es);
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
        comp[12] = (float)L.px0 / W;
        comp[13] = (float)L.py0 / H;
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
        if ((int)jb[20] < 0) break;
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
          int ctid = (int)f[ci * MB_INST + 20];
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
        int has_tail = (ck == 0 && cb_f[23] < -0.5f && cb_f[23] > -2.5f && cb_f[21] == 0.0f && cb_f[22] == 0.0f);
        float grow = (ck == 2) ? (fabsf(cb_f[7]) * 3.0f + 2.0f) : (has_tail ? 9.0f : 1.0f);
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
        enc = begin_pass(cb, cur_target, p, buf, 0, r, g, b, alpha, &es);
        start++;
        continue;
      }
      // Pass 1: render child subtree into lv[0] cleared to transparent
      MBEncState ls;
      id<MTLRenderCommandEncoder> lenc = begin_pass_ex(cb, lv[0], p, buf, 1, 0, 0, 0, 0,
                                                       ox, oy, (float)pw / sc_f, (float)ph / sc_f, 0, pw, ph, &ls);
      int32_t cs = start + 1, cend_all = start + 1 + child_n;
      while (cs < cend_all) {
        int ctid = (int)f[cs * MB_INST + 20];
        int ck = (int)(f[cs * MB_INST + 5] + 0.5f);
        if (ck == 5 || ck == 6 || ck == 8 || ck == 9 || ck == 12 || ck == 14 || ck == 15 || ctid < 0) {
          cs++;
          continue;
        }
        int cown = has_own_pipe(ck);
        int32_t ce = cs + 1;
        while (ce < cend_all && (int)f[ce * MB_INST + 20] == ctid) {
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
      enc = begin_pass(cb, cur_target, p, buf, 0, r, g, b, alpha, &es);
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
    int simple = (!fast_ui && tid == 0 && kind == 0 && rect_pipe) ? is_simple_rect(f, start) : 0;
    int32_t end = start + 1;
    if (fast_ui) {
      while (end < count && (int)f[end * MB_INST + 20] == 0 && !(donor_of && donor_of[end] != 0) &&
             !(sc_on && bdepth == 0 && !inst_in_px_rect(f + (size_t)end * MB_INST, sx, sy, rx0, ry0, rx1, ry1)) &&
             is_fast_ui_inst(f, end)) {
        if ((int)(f[end * MB_INST + 5] + 0.5f) == 0) fast_has_rect = 1;
        end++;
      }
    } else {
      while (end < count && (int)f[end * MB_INST + 20] == tid) {
        int k = (int)(f[end * MB_INST + 5] + 0.5f);
        if (k == 8 || k == 14 || k == 15) break;
        if ((k == 9) != hole || (own ? k != kind : tid >= 0 && has_own_pipe(k))) break;
        if (tid == 0 && kind == 0 && rect_pipe && is_simple_rect(f, end) != simple) break;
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
            enc = begin_pass(cb, cur_target, p, buf, 0, r, g, b, alpha, &es);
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
          slot = slot_blur(cb, cur_target, &m, frame_clock, 0, tid);
          if (slot < 0 || !slot_bt[slot]) {
            encode_degraded = 1;
            shows = 0;
            kept_ok = 0;
            gtex = stand_tex;
            ad_fill_gu(at_win);
            enc = begin_pass(cb, cur_target, p, buf, 0, r, g, b, alpha, &es);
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
            enc = begin_pass(cb, cur_target, p, buf, 0, r, g, b, alpha, &es);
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
        int gkind = kind == 5 ? 5 : (kind == 6 ? (merged_liquid ? 6 : MB_KIND_LIQUID_SINGLE) : -1);
        enc_pipe(&es, kind_pipe(p, gkind));
        [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6
                instanceCount:merged_liquid ? 1 : end - start baseInstance:start];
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
    if (!cull_run) {
      if (no_band) [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:6
                           instanceCount:end - start baseInstance:start];
      else draw_banded(&es, kp, f, start, end, count, tw, th);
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
        else draw_banded(&es, kp, f, lo, hi, count, tw, th);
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

static void encode(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> p,
                   id<MTLBuffer> buf, int32_t count, double r, double g, double b, double alpha,
                   const MTLScissorRect *part, double ad_dt, uint64_t ad_serial) {
  encode_rects(cb, target, p, buf, count, r, g, b, alpha, part, part ? 1 : -1, ad_dt, ad_serial);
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

// A refused glyph is asked for again (apple_text.m). Until then its instance may still reach us.
// Empty the whole instance in the renderer's copy: alpha alone would still sample the wrong slice.
// Leave the instance count intact for lens children and shape continuations.
// Whether it emptied any.
static int omit_refused(float *f, int32_t count, int submit) {
  int emptied = 0;
#if TARGET_OS_OSX
  if (!atlas_refused) return 0;
  if (submit) atlas_blocked = 0;
  for (int32_t i = 0; i < count; i++) {
    float *d = f + (size_t)i * MB_INST;
    int k = (int)(d[5] + 0.5f);
    if (k != 1 && k != 3 && k != 7 && k != 11) continue;
    int c = k != 11 && d[12] >= MB_ATLAS_COLOR_U;
    if (!(atlas_refused & (1u << c))) continue;
    int side = atlas_side_at(c);
    float x = d[12] - (c ? MB_ATLAS_COLOR_U : 0);
    if (x + d[14] > side || d[13] + d[15] > side) {
      memset(d, 0, MB_INST * sizeof(float));
      emptied = 1;
    }
  }
#else
  (void)f;
  (void)count;
  (void)submit;
#endif
  return emptied;
}

static int32_t frame_instances(float *f, const float *inst, int32_t count, int submit) {
  count = mb_groups_floats(f, inst, count);
  omit_refused(f, count, submit);
  return count;
}

// frame_instances with the MB_SCAN_* flags of what it made in `*sf`, found as its groups are drawn out (groups.h
// mb_groups_floats_scan); gone over again only where glyphs refused were emptied after.
static int32_t frame_instances_scan(float *f, const float *inst, int32_t count, int submit, uint32_t *sf) {
  count = mb_groups_floats_scan(f, inst, count, 1, sf);
  if (omit_refused(f, count, submit)) *sf = mb_scan_frame_flags(f, count);
  return count;
}

// The frame as floats as it comes (mb_groups_floats: a window's; as it is: one drawn offscreen), before it is the
// window's last (upload): each frame made here once, compared, put in the ring and kept from here.
static float *next_inst;
static size_t next_cap;

// (the tests fail it on purpose: memory out)
#ifndef MB_RENDER_NEXT_REALLOC
#define MB_RENDER_NEXT_REALLOC(p, n) realloc((p), (n))
#endif

// Room in next_inst for `count` instances; NULL where it cannot be had (memory out, or a count past what a size_t
// holds), next_inst and next_cap as they were: the caller draws nothing of the frame.
static float *next_room(int32_t count) {
  size_t n = (size_t)(count > 0 ? count : 1);
  if (n > SIZE_MAX / (MB_INST * sizeof(float))) return NULL;
  size_t need = n * MB_INST * sizeof(float);
  if (next_cap < need) {
    // (grown to twice what it held, 256 instances at least, a quarter more than asked where that is still short: a
    // frame a few instances longer than the last, frame after frame, reallocs now and then, not each time; one realloc
    // asked, failing as it did)
    size_t grow = 256 * MB_INST * sizeof(float);
    if (next_cap > 0) grow = next_cap <= SIZE_MAX / 2 ? next_cap * 2 : SIZE_MAX;
    if (grow < need) grow = (need / 4 <= SIZE_MAX - need) ? need + need / 4 : need;
    float *grown = MB_RENDER_NEXT_REALLOC(next_inst, grow);
    if (!grown) return NULL;
    next_inst = grown;
    next_cap = grow;
  }
  return next_inst;
}

// The frame in next_inst (`count` instances) kept as the window's last (for snapshots, and what the next is compared
// with), read only from here (MBInstBuf): next_inst handed over whole, nothing copied, and the largest buffer the pool
// keeps taken as the next (the last frame's before, once no frame waiting to be drawn holds it: two or three buffers
// going round, none made). Returns the last frame's buffer, for the frame handed to be shown to hold.
static MBInstBuf *keep_last(int32_t count, double r, double g, double b) {
  MBInstBuf *ib = nil;
  if (next_inst) {
    ib = [MBInstBuf new];
    ib->inst = next_inst;
    ib->cap = next_cap;
  }
  last_set(rw, ib);
  next_inst = pool_take_existing(&next_cap);
  last_count = count;
  last_bg[0] = r; last_bg[1] = g; last_bg[2] = b;
  return ib;
}

// Instances `f` (`count` of them) into the next buffer of the ring, and the frame's ground after them: a rect over all
// the frame (at_w × at_h), opaque, a part drawn again first.
static id<MTLBuffer> ring_put(const float *f, int32_t count, double r, double g, double b, float ga) {
  buf_i = (buf_i + 1) % 3;
  size_t need = (size_t)(count > 0 ? count : 1) * MB_INST * sizeof(float);
  size_t room = need + MB_INST * sizeof(float);
  if (!bufs[buf_i] || buf_cap[buf_i] < room) {
    size_t cap = room * 2;
    id<MTLBuffer> nb = mb_new_buf(cap, MTLResourceStorageModeShared);
    if (!nb) return nil;
    bufs[buf_i] = nb;
    buf_cap[buf_i] = cap;
  }
  float *d = (float *)bufs[buf_i].contents;
  if (!d) return nil;
  int32_t n = count * MB_INST;
  if (n > 0) memcpy(d, f, (size_t)n * sizeof(float));
  float *gr = d + n;
  memset(gr, 0, MB_INST * sizeof(float));
  gr[0] = -16.0f; gr[1] = -16.0f; gr[2] = (float)at_w + 32.0f; gr[3] = (float)at_h + 32.0f;
  gr[8] = (float)r * ga; gr[9] = (float)g * ga; gr[10] = (float)b * ga; gr[11] = ga;
  gr[16] = -1e9f; gr[17] = -1e9f; gr[18] = 1e9f; gr[19] = 1e9f;
  return bufs[buf_i];
}

// Whether a frame is the one last handed to be shown to the last number: then it draws nothing and takes no drawable
// (the app builds a frame for what it waits on, as a clock's next second, that may show nothing new). Not one a layer
// presents with its transaction (a resize's: mac_app.m drawWithWindow), which the window's change waits for.
// `tx`: the layer's presentsWithTransaction, as the caller read it.
static int same_as_shown_tx(const float *f, int32_t count, double r, double g, double b, BOOL tx) {
  if (atomic_load(&rw->ad_settling) || atomic_load(&rw->missed)) return 0;
  if (!shown_ok || shown_streams || tx || count != last_count) return 0;
  if (rw->shown_atlas_overwrite_seq != atomic_load_explicit(&atlas_overwrite_seq, memory_order_relaxed)) return 0;
  if (vw != shown_w || vh != shown_h || vscale != shown_scale || r != last_bg[0] || g != last_bg[1] || b != last_bg[2]) return 0;
  size_t n = (size_t)(count > 0 ? count : 0) * MB_INST;
  return n == 0 || (last_inst && memcmp(f, last_inst, n * sizeof(float)) == 0);
}

__attribute__((unused)) static int same_as_shown(const float *f, int32_t count, double r, double g, double b) {
  return same_as_shown_tx(f, count, r, g, b, mlayer.presentsWithTransaction);
}

// The canvas window `w`'s frames are drawn into (partial redraw, above), tw × th pixels: made again at another size,
// what it held lost.
static void ensure_canvas(MBRenderWin *w, int tw, int th) {
  if (w->cv && (int)w->cv.width == tw && (int)w->cv.height == th) return;
  w->cv = nil;
  w->cv_ok = 0;
  if (tw <= 0 || th <= 0) return;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:(NSUInteger)tw
                                                                               height:(NSUInteger)th
                                                                            mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModePrivate;
  w->cv = mb_new_tex(td);
}

// MBUI_PARTIAL_CHECK=1 (a device's run, by hand: slow): each frame drawn in part compared with itself drawn whole,
// a line on the log where they differ, once its commands (`cb`, committed) are done. Its frames are drawn on the main
// thread (mb_render_present), the window's last frame then the one just drawn.
static int partial_check = -1, partial_frames;

static int partial_checking(void) {
  if (partial_check < 0) {
    const char *v = getenv("MBUI_PARTIAL_CHECK");
    partial_check = v && v[0] == '1';
  }
  return partial_check;
}

static uint8_t *read_texture(id<MTLTexture> src, int *pw, int *ph);
#ifdef MB_RENDER_TEST_HOOKS
static int partial_check_failures;
static long partial_check_bytes;
#endif

// A full pass with the same inputs and adaptive state, but its own empty blur
// slots. Each slot owns both its comparison buffer and its writable texture.
static id<MTLTexture> check_reference(MBRenderWin *win, MBFrame *frame, id<MTLBuffer> buf) {
  id<MTLTexture> target = level_tex(win->cv.pixelFormat, (int)win->cv.width, (int)win->cv.height);
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  if (!target || !cb) return nil;

  GlassSlot saved[MB_GLASS_SLOTS];
  id<MTLTexture> textures[MB_GLASS_SLOTS];
  memcpy(saved, slots, sizeof saved);
  memset(slots, 0, sizeof slots);
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    textures[i] = slot_bt[i];
    slot_bt[i] = nil;
  }
  unsigned clock = slots_clock;
  uint64_t gen = slots_gen;
  int kept = kept_ok, blurred = blurs_made, ahead = lookahead_made;
  int missing = encode_missing, degraded = encode_degraded;
  uint32_t mask = win->ad_cur_mask;
  GU uniforms = gu;
  id<MTLTexture> glass = gtex;
  MTLScissorRect cut = sc;

  // draw_parts already resolved the donors for this exact instance buffer.
  donor_plan_ready = 1;
  at_win = win;
  const double clear[3] = {0, 0, 0};
  const double *bg = frame->clear ? clear : frame->bg;
  encode(cb, target, mpipe, buf, frame->count, bg[0], bg[1], bg[2], frame->clear ? 0 : 1, NULL, -1, 0);
  [cb commit];
  [cb waitUntilCompleted];
  at_win = NULL;
  donor_plan_ready = 0;
  win->ad_cur_mask = mask;
  gu = uniforms;
  gtex = glass;
  sc = cut;
  encode_missing = missing;
  encode_degraded = degraded;
  kept_ok = kept;
  blurs_made = blurred;
  lookahead_made = ahead;
  slots_clock = clock;
  slots_gen = gen;
  for (int i = 0; i < MB_GLASS_SLOTS; i++) {
    free(slots[i].under);
    slot_bt[i] = textures[i];
  }
  memcpy(slots, saved, sizeof saved);
  return cb.status == MTLCommandBufferStatusCompleted ? target : nil;
}

static void check_part(id<MTLCommandBuffer> cb, int parts, MBRenderWin *win, MBFrame *frame, id<MTLBuffer> buf) {
  if (!partial_checking()) return;
  [cb waitUntilCompleted];
  int w, h, fw, fh;
  uint8_t *drawn = read_texture(win->cv, &w, &h);
  uint8_t *whole = read_texture(check_reference(win, frame, buf), &fw, &fh);
  long apart = 0;
  int most = 0, ax = -1, ay = -1;
  if (drawn && whole && fw == w && fh == h) {
    for (long i = 0; i < (long)w * h * 4; i++) {
      int d = abs((int)drawn[i] - (int)whole[i]);
      if (d) {
        if (!apart) { ax = (int)(i / 4 % w); ay = (int)(i / 4 / w); }
        apart++;
        if (d > most) most = d;
      }
    }
  }
  partial_frames++;
  int differs = !drawn || !whole || apart || fw != w || fh != h;
#ifdef MB_RENDER_TEST_HOOKS
  partial_check_failures += differs;
  partial_check_bytes = apart;
#endif
  if (differs || partial_frames % 120 == 1)
    fprintf(stderr, "PARTIAL check %d: %d parts of %dx%d: %ld bytes apart (at most %d, first at %d,%d)\n",
            partial_frames, parts, w, h, apart, most, ax, ay);
  free(drawn);
  free(whole);
}

// MBUI_PROBE=1 (packages/ui/src/app.pion's probe): where a present's time goes, said every 240 of them: waiting for a buffer of
// the ring (the GPU three frames behind), the instances into it, waiting for a drawable (the display's), and the
// drawing encoded and committed (ms, on average), on the queue that presents (present_q) or the main thread. On the
// log, and into the performance record while it is kept (ios_app.m's mb_perf_note, any thread: none on a Mac, these
// defaults).
static int present_probing = -1, present_n;
static double present_ms[4];

__attribute__((weak)) int mb_perf_on(void) { return 0; }
__attribute__((weak)) void mb_perf_note(const char *line) { (void)line; }
#ifdef MB_RENDER_TEST_HOOKS
void mb_host_gpu_failed(void);
#else
__attribute__((weak)) void mb_host_gpu_failed(void) {}
#endif

// A latency run's frames (mac_latency.h, a run measuring input to the screen: none elsewhere, these defaults): one
// made on the main thread (its number, -1 none: the events handled before it are its), one that took the place of
// another before it was drawn (the other's events are its), and its drawable about to be presented, on whatever thread
// draws it: when the frame asked for a buffer of the ring (p0), had one (p1), asked for the drawable (p2) and had it
// (p3), CACurrentMediaTime's seconds.
__attribute__((weak)) int mb_latency_built(void) { return -1; }
__attribute__((weak)) void mb_latency_merged(int from, int to) { (void)from, (void)to; }
__attribute__((weak)) void mb_latency_presenting(id<CAMetalDrawable> d, int k, double p0, double p1, double p2,
                                                 double p3) {
  (void)d, (void)k, (void)p0, (void)p1, (void)p2, (void)p3;
}

static void present_probe(double ring, double upload_s, double drawable, double encode_s) {
  if (present_probing < 0) {
    const char *v = getenv("MBUI_PROBE");
    present_probing = v && v[0] == '1';
  }
  if (!present_probing && !mb_perf_on()) return;
  present_ms[0] += ring * 1000.0;
  present_ms[1] += upload_s * 1000.0;
  present_ms[2] += drawable * 1000.0;
  present_ms[3] += encode_s * 1000.0;
  if (++present_n < 240) return;
  char line[160];
  snprintf(line, sizeof line, "present avg: ring wait %.2f, upload %.2f, drawable wait %.2f, encode %.2f ms",
           present_ms[0] / present_n, present_ms[1] / present_n, present_ms[2] / present_n, present_ms[3] / present_n);
  if (present_probing) fprintf(stderr, "PROBE %s\n", line);
  mb_perf_note(line);
  present_n = 0;
  memset(present_ms, 0, sizeof present_ms);
}

// the texture the last frame is drawn again into for the CPU to read (read_last), kept while its size is
static id<MTLTexture> read_tex;

// The frame pools' buffers freed.
static void pool_drop(void) {
  os_unfair_lock_lock(&present_mu);
  for (int i = 0; i < MB_POOL; i++) {
    free(pool_bufs[i]);
    pool_bufs[i] = NULL;
    pool_caps[i] = 0;
  }
  os_unfair_lock_unlock(&present_mu);
}

// Releases transient GPU instance ring buffers, adaptive readback MTLBuffers, and CPU frame staging pools once
// present_drain() + inflight_drain_bounded() + glass_free() have run; all are lazily reallocated on the next frame.
static void trim_gpu_buffers(void) {
  for (int i = 0; i < 3; i++) {
    bufs[i] = nil;
    buf_cap[i] = 0;
  }
  for (int i = 0; i < MB_WINS; i++) {
    for (int j = 0; j < MB_AD_RB_N; j++) {
      render_wins[i].ad_rb[j] = nil;
      render_wins[i].ad_rb_tex[j] = nil;
    }
  }
  pool_drop();
}

// What window `wid` kept let go of, as it closes: drains `present_q` first so no queued frame can encode with the new
// epoch, then bumps monotonic `win_ad_rb_epoch[wid]` (stored outside MBRenderWin so `*w` reset never writes 0 under
// an in-flight completion handler) and cancels pending retry callbacks without blocking the main thread on GPU work.
void mb_render_forget(int wid) {
  if (wid <= 0 || wid >= MB_WINS) return;
  present_drain();
  atomic_fetch_add(&win_ad_rb_epoch[wid], 1);
  atomic_fetch_add(&win_forget_epoch[wid], 1);
  os_unfair_lock_lock(&gpu_retry_mu);
  gpu_retry_state[wid].due_us = 0;
  gpu_retry_state[wid].gen++;
  os_unfair_lock_unlock(&gpu_retry_mu);
  // (what the screen did with its frames let go of on the presenting queue, which alone keeps them; no handler late for
  // one of its drawables finds the window again, nor writes into the table of the window given its slot)
  atomic_store_explicit(&win_layer_id[wid], 0, memory_order_release);
  dispatch_sync(present_q, ^{
    ps_wind_down(wid, 0);
    mb_ps_said_clear(&win_ps_said[wid]);
  });
  MBRenderWin *w = &render_wins[wid];
  // (its last frame let go of first, given back to the pool once no frame holds it; the reset after releases the rest)
  last_set(w, nil);
  *w = (MBRenderWin){.w = 800, .h = 600, .scale = 2, .ad_rb_cur = -1};
}

// What drawing holds, given back as the window stops being shown (mac_app.m tell_state: the window covered,
// minimized, hidden or the Mac asleep): Core Animation keeps the layer's drawables (three or four, each
// the window's size in pixels: 22 MB at 3024 × 1890), and the glass its levels. The drawables shrink to a pixel, which
// frees all but the one shown (Core Animation shows it on), and the levels, ring buffers, and readback buffers go; a
// frame after makes what it needs again at full size (mb_render_set_size). (The driver's own memory, 30 to 100 MB of
// the footprint's "owned unmapped (graphics)", it gives back itself a second or two after the last frame: same_as_shown
// and the caret at rest are what stop the frames.)
// What windows share given back yet (glass levels and slots, the read back's texture, the ring, the frame pools)?
static int shared_trimmed(void) {
  os_unfair_lock_lock(&present_mu);
  int pools = 0;
  for (int i = 0; i < MB_POOL; i++) pools |= pool_bufs[i] != NULL;
  int puts = atlas_puts != NULL;
  os_unfair_lock_unlock(&present_mu);
  return lv_w == 0 && !ltmp && !gtex && bl_w == 0 && slots_total_bytes() == 0 && !read_tex && !bufs[0] && !bufs[1] &&
         !bufs[2] && !pools && !atlas && !catlas && !puts && !next_inst;
}

// How many times the atlases were given back (atlas_give_back): each a generation of its own (main thread's).
static int atlas_trims;

// The glyph atlases given back with what they hold (16 MiB a page of the words', 4 MiB of colour glyphs'), no window
// shown (mb_render_trim, the queue drained): the glyphs kept to be put in and the pages asked for let go of (the pages'
// count kept: as many are made again), the texels' occupancy forgotten, and the generation moved on, so the app places
// its glyphs anew as its first frame after starts (mb_host_atlas_generation); made again as they are put in or drawn
// from (atlas_ensure). Main thread, after present_drain: nothing on the queue may use them meanwhile.
static void atlas_give_back(void) {
  int gone = atlas != nil || catlas != nil;
  if (gone) atomic_fetch_add_explicit(&spin_atlas_gone, 1, memory_order_relaxed);
  os_unfair_lock_lock(&present_mu);
  for (size_t i = atlas_puts_head; i < atlas_puts_n; i++) {
    AtlasPut *p = &atlas_puts[i];
    if (p->tex) {
      atomic_store(&atlas_held[p->color ? 1 : 0], p->pages);
      CFRelease(p->tex);
      atlas_ops_owed--;
    }
    free(p->px);
    gone = 1;
  }
  free(atlas_puts);
  atlas_puts = NULL;
  atlas_puts_n = atlas_puts_cap = atlas_puts_head = 0;
  atlas_occ_drop_from(0, 0);
  atlas_occ_drop_from(1, 0);
  os_unfair_lock_unlock(&present_mu);
  atlas = nil;
  catlas = nil;
  atlas_plots_forget(0, 0);
  atlas_plots_forget(1, 0);
#if TARGET_OS_OSX
  atlas_refused = atlas_blocked = 0;
  // (as atlas_initial makes it again: the full side where it had pages, the initial one where a single page)
  for (int c = 0; c < 2; c++) atlas_side_now[c] = atomic_load(&atlas_held[c]) > 1 ? atlas_occ_side(c) : 0;
#endif
  if (gone) atlas_trims++;
}

void mb_render_trim(void) {
  if (!mlayer) return;
  // (the window's last frame, kept for snapshots and to compare the next with: the main thread's alone, each frame on
  // the queue drawn from a copy of its own; the next frame after is drawn whole, as the canvas is gone)
  // (its buffer given back to the pool where no frame holds it, emptied below with the rest)
  last_set(rw, nil);
  last_count = 0;
  // (the window itself may be trimmed already, by mb_render_trim_window as it was hidden last of all: what windows
  // share still given back then; the pool emptied first of the buffer the last frame just gave it)
  int layer_trimmed = CGSizeEqualToSize(mlayer.drawableSize, CGSizeMake(1, 1));
  if (layer_trimmed) {
    pool_drop();
    if (shared_trimmed()) return;
  }
  // (what the queue holds drawn first; wait bounded for in-flight GPU work so a wedged GPU never hangs the main thread,
  // while ARC/Metal command buffers retain any still-referenced textures until completion)
  present_drain();
  inflight_drain_bounded(3, inflight_wait_drain_ms);
  {
    int wid = (int)(rw - render_wins);
    dispatch_sync(present_q, ^{
      ps_wind_down(wid, 0);
    });
  }
  glass_free();
  glass_idle_frames = 0;
  // (and the read back's texture, the size of the last picture read: made again by the next read)
  read_tex = nil;
  trim_gpu_buffers();
  // (and the glyph atlases, and the room the next frame's floats are made in)
  atlas_give_back();
  free(next_inst);
  next_inst = NULL;
  next_cap = 0;
  // (and the canvas: the next frame drawn whole into one made again, not skipped as the same as before)
  canvas = nil;
  canvas_ok = 0;
  shown_ok = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  if (layer_trimmed) return;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  mlayer.drawableSize = CGSizeMake(1, 1);
  [CATransaction commit];
}

// What the window drawn now (mb_render_use) alone holds, given back as it alone is hidden while other windows stay
// shown: its canvas, its drawables (shrunk to a pixel), its own adaptive and veil textures, readback buffers and
// adaptive state. What windows share (the glass levels and slots, the instance ring, the frame pools) is left as it
// is: freeing it here (glass_free resets every window's adaptive state) would cut short the glass easing in a
// window still shown. All windows hidden, mb_render_trim gives back the shared part too.
void mb_render_trim_window(void) {
  if (!mlayer || CGSizeEqualToSize(mlayer.drawableSize, CGSizeMake(1, 1))) return;
  present_drain();
  inflight_drain_bounded(3, inflight_wait_drain_ms);
  {
    int wid = (int)(rw - render_wins);
    dispatch_sync(present_q, ^{
      ps_wind_down(wid, 0);
    });
  }
  rw->ad_tex[0] = nil;
  rw->ad_tex[1] = nil;
  rw->ad_peak_tex = nil;
  rw->veil_tex[0] = nil;
  rw->veil_tex[1] = nil;
  for (int j = 0; j < MB_AD_RB_N; j++) {
    rw->ad_rb[j] = nil;
    rw->ad_rb_tex[j] = nil;
  }
  ad_forget(rw);
  canvas = nil;
  canvas_ok = 0;
  shown_ok = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  mlayer.drawableSize = CGSizeMake(1, 1);
  [CATransaction commit];
  // Release shared glass/blur scratch pyramids and transient ring buffers when no remaining visible
  // window is actively using adaptive glass at this size (e.g. a full-window overlay hiding while a
  // narrower static sidebar stays shown at 0 Hz, where frame-based glass_idle_tick never advances).
  int cur_wid = (int)(rw - render_wins);
  int max_vis_w = 0, max_vis_h = 0, any_vis_adaptive = 0;
  for (int i = 0; i < MB_WINS; i++) {
    if (i == cur_wid) continue;
    CAMetalLayer *ol = render_wins[i].layer;
    if (!ol || CGSizeEqualToSize(ol.drawableSize, CGSizeMake(1, 1))) continue;
    int ow = (int)lround(ol.drawableSize.width);
    int oh = (int)lround(ol.drawableSize.height);
    if (ow > max_vis_w) max_vis_w = ow;
    if (oh > max_vis_h) max_vis_h = oh;
    if (atomic_load(&render_wins[i].ad_settling) || atomic_load(&render_wins[i].ad_has_adaptive))
      any_vis_adaptive = 1;
  }
  if (!any_vis_adaptive || lv_w > max_vis_w || lv_h > max_vis_h || bl_w > max_vis_w || bl_h > max_vis_h) {
    glass_free_shared();
    glass_idle_frames = 0;
    read_tex = nil;
    for (int j = 0; j < 3; j++) {
      bufs[j] = nil;
      buf_cap[j] = 0;
    }
    pool_drop();
  }
}

// iOS background entry: block new drawable acquisitions/command buffers immediately so no background-rejected command
// buffer can replace CAMetalLayer's front buffer with an unrendered (#FF00FF) IOSurface or poison glass cache slots,
// wait (bounded) for already-committed foreground GPU work so SpringBoard Watchdog (`0x8badf00d`) is never tripped under
// GPU contention, and release offscreen glass/canvas/ring/readback buffers while preserving drawableSize so SpringBoard
// keeps the last valid full-size App Switcher snapshot.
void mb_render_background(void) {
  if (atomic_exchange(&render_bg, 1)) return;
  // (what comes after the app is back is a continuity of its own: nothing chained across, present_settle.h; what the
  // screen said of the frames before it counted, those in flight let go of uncounted: ps_wind_down below)
  for (int i = 0; i < MB_WINS; i++) render_wins[i].ps_gen++;
  __attribute__((objc_precise_lifetime)) MBFrame *dropped[MB_WINS] = {nil};
  os_unfair_lock_lock(&present_mu);
  for (int i = 0; i < MB_WINS; i++) {
    if (render_wins[i].pending) {
      dropped[i] = render_wins[i].pending;
      render_wins[i].pending = nil;
      atomic_store(&render_wins[i].missed, 1);
    }
  }
  os_unfair_lock_unlock(&present_mu);
  for (int i = 0; i < MB_WINS; i++) dropped[i] = nil;
  present_drain();
  inflight_drain_bounded(3, inflight_wait_drain_ms);
  dispatch_sync(present_q, ^{
    for (int i = 0; i < MB_WINS; i++) ps_wind_down(i, 0);
    // (nothing kept left to settle: the timer set never to fire)
    if (ps_timer_armed) ps_timer_set(-1);
  });
  glass_free();
  glass_idle_frames = 0;
  read_tex = nil;
  trim_gpu_buffers();
  for (int i = 0; i < MB_WINS; i++) {
    render_wins[i].cv = nil;
    render_wins[i].cv_ok = 0;
    render_wins[i].win_shown_ok = 0;
    render_wins[i].said = (MBDirty){.told = 1, .whole = 1};
  }
}

void mb_render_memory_warning(void) {
  // Never block the foreground main thread waiting on in-flight GPU work during a memory warning: Metal's retained
  // command buffers keep any in-flight ring/readback MTLBuffers alive until completion while new draws reallocate lazily.
  present_drain();
  read_tex = nil;
  glass_free();
  glass_idle_frames = 0;
  trim_gpu_buffers();
}

#ifdef MB_RENDER_TEST_HOOKS
static uint64_t gpu_unhealthy_window_us = 15000000ULL;
#else
static const uint64_t gpu_unhealthy_window_us = 15000000ULL;
#endif
static _Atomic uint64_t gpu_unhealthy_until_us = 0;
static atomic_uint gpu_unhealthy_timer_gen = 0;

static void gpu_mark_unhealthy(void) {
  uint64_t now_us = (uint64_t)(CACurrentMediaTime() * 1e6);
  uint64_t until_us = now_us + gpu_unhealthy_window_us;
  uint64_t prev = atomic_load_explicit(&gpu_unhealthy_until_us, memory_order_relaxed);
  while (until_us > prev &&
         !atomic_compare_exchange_weak_explicit(&gpu_unhealthy_until_us, &prev, until_us, memory_order_relaxed,
                                                memory_order_relaxed)) {}
  unsigned tgen = atomic_fetch_add_explicit(&gpu_unhealthy_timer_gen, 1, memory_order_relaxed) + 1;
  uint64_t delay_ns = (gpu_unhealthy_window_us + 50000ULL) * 1000ULL;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)delay_ns), dispatch_get_main_queue(), ^{
    if (atomic_load_explicit(&gpu_unhealthy_timer_gen, memory_order_relaxed) != tgen) return;
    if (atomic_load(&render_bg)) return;
    uint64_t cur_us = (uint64_t)(CACurrentMediaTime() * 1e6);
    uint64_t exp_us = atomic_load_explicit(&gpu_unhealthy_until_us, memory_order_relaxed);
    if (exp_us > 0 && cur_us >= exp_us) {
      atomic_store_explicit(&gpu_unhealthy_until_us, 0, memory_order_relaxed);
      mb_host_gpu_failed();
    }
  });
}

int mb_render_gpu_unhealthy(void) {
  uint64_t until_us = atomic_load_explicit(&gpu_unhealthy_until_us, memory_order_relaxed);
  if (until_us == 0) return 0;
  uint64_t now_us = (uint64_t)(CACurrentMediaTime() * 1e6);
  return now_us < until_us ? 1 : 0;
}

void mb_render_foreground(void) {
  if (!atomic_exchange(&render_bg, 0)) return;
  present_drain();
  glass_forget();
  atomic_store_explicit(&gpu_unhealthy_until_us, 0, memory_order_relaxed);
  atomic_fetch_add_explicit(&gpu_unhealthy_timer_gen, 1, memory_order_relaxed);
  for (int i = 0; i < MB_WINS; i++) {
    atomic_store(&render_wins[i].gpu_fail_streak, 0);
    atomic_store(&render_wins[i].drop_streak, 0);
    atomic_store(&render_wins[i].gpu_backoff_until_us, 0);
    os_unfair_lock_lock(&gpu_retry_mu);
    gpu_retry_state[i].due_us = 0;
    gpu_retry_state[i].gen++;
    os_unfair_lock_unlock(&gpu_retry_mu);
    render_wins[i].cv_ok = 0;
    render_wins[i].win_shown_ok = 0;
    render_wins[i].said.told = 1;
    render_wins[i].said.whole = 1;
  }
}

// Schedule a host redraw on the main queue at or after `now + delay_ms`, clamped past any active backoff deadline.
// `gpu_retry_mu` guards both `due_us` and `gen` in `gpu_retry_state[wid]` together so concurrent callers on
// `present_q`, Metal completion handlers, and `mb_render_forget()` never split due-time and generation updates.
static void gpu_schedule_retry(MBRenderWin *win, uint64_t delay_ms) {
  if (!win || atomic_load(&render_bg)) return;
  ptrdiff_t wid = win - render_wins;
  if (wid < 0 || wid >= MB_WINS) return;
  uint64_t now_us = (uint64_t)(CACurrentMediaTime() * 1e6);
  uint64_t target_us = now_us + delay_ms * 1000ULL;
  uint64_t backoff_us = atomic_load(&win->gpu_backoff_until_us);
  if (backoff_us > 0 && backoff_us + 1000ULL > target_us) target_us = backoff_us + 1000ULL;
  os_unfair_lock_lock(&gpu_retry_mu);
  if (gpu_retry_state[wid].due_us != 0 && target_us <= gpu_retry_state[wid].due_us) {
    os_unfair_lock_unlock(&gpu_retry_mu);
    return;
  }
  gpu_retry_state[wid].due_us = target_us;
  uint32_t gen = ++gpu_retry_state[wid].gen;
  os_unfair_lock_unlock(&gpu_retry_mu);
  uint64_t wait_us = target_us > now_us ? target_us - now_us : 0;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(wait_us * NSEC_PER_USEC)),
                 dispatch_get_main_queue(), ^{
    os_unfair_lock_lock(&gpu_retry_mu);
    if (gpu_retry_state[wid].gen != gen) {
      os_unfair_lock_unlock(&gpu_retry_mu);
      return;
    }
    gpu_retry_state[wid].due_us = 0;
    os_unfair_lock_unlock(&gpu_retry_mu);
    if (atomic_load(&render_bg)) return;
    uint64_t cur_us = (uint64_t)(CACurrentMediaTime() * 1e6);
    uint64_t b_us = atomic_load(&win->gpu_backoff_until_us);
    if (b_us > cur_us) {
      uint64_t rem_ms = (b_us - cur_us + 1999ULL) / 1000ULL;
      gpu_schedule_retry(win, rem_ms);
      return;
    }
    mb_host_gpu_failed();
    if (retry_hook) retry_hook((int)wid);
  });
}

static void gpu_record_failure(MBRenderWin *win) {
  atomic_store(&win->gpu_failed, 1);
  atomic_store(&win->missed, 1);
  int streak = atomic_fetch_add(&win->gpu_fail_streak, 1) + 1;
  gpu_mark_unhealthy();
  uint64_t delay_ms = gpu_backoff_delay_ms(streak);
  uint64_t now_us = (uint64_t)(CACurrentMediaTime() * 1e6);
  uint64_t until_us = now_us + delay_ms * 1000ULL;
  uint64_t prev = atomic_load(&win->gpu_backoff_until_us);
  while (until_us > prev && !atomic_compare_exchange_weak(&win->gpu_backoff_until_us, &prev, until_us)) {}
  gpu_schedule_retry(win, delay_ms);
}

static void gpu_record_success(MBRenderWin *win) {
  // Keep gpu_unhealthy_until_us active until its bounded window expires naturally (avoiding 1-frame solid->glass->OOM
  // oscillation when a solid fallback frame succeeds only because glass textures were skipped).
  atomic_store(&win->gpu_fail_streak, 0);
  atomic_store(&win->gpu_backoff_until_us, 0);
}

// Copies `src` into `dst` (a drawable's texture) with a render pass so `mlayer.framebufferOnly` stays YES.
static void copy_to_drawable(id<MTLCommandBuffer> cb, id<MTLTexture> src, id<MTLTexture> dst) {
  MTLRenderPassDescriptor *rp = mb_reuse_rp();
  rp.colorAttachments[0].texture = dst;
  rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
  rp.colorAttachments[0].texture = nil;
  [e setRenderPipelineState:cpipe];
  [e setViewport:(MTLViewport){0, 0, (double)dst.width, (double)dst.height, 0, 1}];
  [e setFragmentTexture:src atIndex:0];
  [e drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
  [e endEncoding];
}

// How many frames were drawn and presented (scripts/apple_render_test.m: frames that took another's place are not).
static int present_drawn;
// How many frames handed to present_q were never drawn, each's place taken by a newer one as it waited
// or skipped under GPU contention/OOM (@hostapi.frames_dropped).
static atomic_int present_dropped;
// The same frames by class (@hostapi.present_classes, version 1; their sum is present_dropped): taken over by a newer
// one in the window's slot before they were drawn (benign), skipped as the drawing side was busy (its in-flight
// frames all held past their wait, an atlas flush past its budget, backing off after a failure), lost to a resource
// that could not be had (a ring buffer, a canvas, a command buffer).
static atomic_int present_replaced;
static atomic_int present_busy;
static atomic_int present_resource_failed;
enum { DROP_BUSY = 0, DROP_RESOURCE = 1 };

// Unified dropped-frame exit: invalidates the retained canvas so any dirty rects from the dropped frame cannot be lost
// on subsequent partial redraws, optionally frees transient caches on OOM, returns the held `inflight` permit when
// `release_permit` is set, and schedules a host redraw so even an idle app recovers automatically.
static int drop_frame(MBRenderWin *w, int release_permit, int oom, int why) {
  if (oom) {
    glass_free();
    glass_idle_frames = 0;
    read_tex = nil;
  }
  at_texs = nil;
  at_through_n = 0;
  at_win = NULL;
  at_frame_no_glass = 0;
  at_frame_no_veil = 0;
  w->cv_ok = 0;
  slots_invalidate();
  atomic_store(&w->missed, 1);
  atomic_fetch_add_explicit(why == DROP_BUSY ? &present_busy : &present_resource_failed, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&present_dropped, 1, memory_order_relaxed);
  if (release_permit && inflight) dispatch_semaphore_signal(inflight);
  int ds = atomic_fetch_add(&w->drop_streak, 1) + 1;
  if (oom) gpu_mark_unhealthy();
  gpu_schedule_retry(w, gpu_backoff_delay_ms(ds));
  return 0;
}

// Frame `fr` drawn for window `w` and presented: on present_q, or on the main thread once the queue is drained (`tx`:
// presented with the main thread's Core Animation transaction, once its commands are scheduled, as Core Animation
// asks; `check`: MBUI_PARTIAL_CHECK's comparison after). Returns whether it had a drawable.
// Upper bound (60s) for a single completed Metal GPU command buffer duration, matching
// `win_render.cpp` (`MB_WIN_GPU_MS_MAX`) and `packages/ui/src/hostcall.pion` (`gpu_ms_valid`).
static const double MB_APPLE_GPU_SEC_MAX = 60.0;

// Extracts a completed command buffer's GPU duration in seconds. Sets `*bad = 1` on corrupt
// timestamps (half-populated `GPUStartTime <= 0 && GPUEndTime > 0`, reversed, non-finite, or >60s);
// returns 0.0 with `*bad = 0` when `cb == nil` or both timestamps are 0 (timing unsupported).
static double apple_cb_gpu_sec(id<MTLCommandBuffer> cb, int *bad) {
  if (!cb) return 0.0;
  double s = cb.GPUStartTime;
  double e = cb.GPUEndTime;
  if (!isfinite(s) || !isfinite(e) || (s <= 0.0 && e > 0.0) || (s > 0.0 && e < s)) {
    *bad = 1;
    return 0.0;
  }
  if (s <= 0.0) return 0.0;
  double dt = e - s;
  if (!isfinite(dt) || dt < 0.0 || dt > MB_APPLE_GPU_SEC_MAX) {
    *bad = 1;
    return 0.0;
  }
  return dt;
}

// ---- what the screen did with the frames (present_settle.h) ----
// (the simulator's Metal tells no drawable's showing: no presentedTime, drawableID or presented handler there; its
// frames' stages are timed all the same)
#if TARGET_OS_SIMULATOR
#define MB_PS_SHOWN 0
#else
#define MB_PS_SHOWN 1
#endif
#if MB_PS_SHOWN
// A frame's drawable, shown (or not) by the display: its showing (presentedTime, CACurrentMediaTime's clock; 0: never
// shown) written into its window's table, the slot found by the drawable's address and id together. Called on Metal's
// thread for it; a block that captures nothing, so handing it to each drawable copies nothing of ours (a global block),
// and it takes no lock.
// Against the main thread, which sets a window's layer (mb_render_init) and lets a window go (mb_render_forget: its
// MBRenderWin put back to none, the slot given to the next window opened, whose drawable ids begin again): nothing here
// reads render_wins. The window is found by win_layer_id, an atomic address compared and never used as an object; its
// table is win_ps_said, outside MBRenderWin, each slot its own atomics. What is written is decided by the table: only a
// slot whose frame was put with this very drawable (its address and id: present_settle.h, MBPresentSaid) takes the
// answer, and this drawable, alive in its handler, is no other live drawable, so an answer for a window let go of never
// lands in the frames of the window given its slot (its table cleared as it was let go of, on the presenting queue). A
// write that matched just before the clear and lands after leaves marks no frame of the next window has, read as not
// said. Every window whose layer is the drawable's is tried, not the first alone.
static void (^const ps_shown)(id<MTLDrawable>) = ^(id<MTLDrawable> d) {
  uint64_t who = (uint64_t)(uintptr_t)(__bridge void *)d;
  uint64_t id_ = (uint64_t)d.drawableID;
  uintptr_t l = (uintptr_t)(__bridge void *)((id<CAMetalDrawable>)d).layer;
  if (!l) return;
  double at = d.presentedTime;
  int64_t ns = at > 0 ? (int64_t)llround(at * 1e9) : MB_PS_INVALID;
  for (int i = 0; i < MB_WINS; i++)
    if (atomic_load_explicit(&win_layer_id[i], memory_order_acquire) == l &&
        mb_ps_said_present(&win_ps_said[i], id_, who, ns))
      return;
};
#endif

#ifdef MB_RENDER_TEST_HOOKS
// (the frames timed and kept for their showing, counted for the tests; the presented handler left off, the tests saying
// what the display said themselves)
static atomic_int ps_test_submitted;
static int ps_test_no_handler;
static atomic_int mb_test_single_cb_partial_hits;
#endif

static int draw_frame(MBRenderWin *w, MBFrame *fr, int tx, int check) {
  // (a settle step's frame once all its glass has settled, read back as such since it was asked for: nothing of it
  // would differ from the frame on the screen, so nothing is drawn, the settling ended)
  if (fr->is_settle && w->cv_ok && !atomic_load(&w->gpu_failed) && !atomic_load(&w->missed) && ad_settled(w)) {
    ad_finalize_frame(w, 0, w->ad_frame_serial);
    return 1;
  }
  uint64_t backoff_until = atomic_load(&w->gpu_backoff_until_us);
  if (!tx && backoff_until > 0) {
    uint64_t now_us = (uint64_t)(CACurrentMediaTime() * 1e6);
    if (now_us < backoff_until) return drop_frame(w, 0, 0, DROP_BUSY);
  }
  double p0 = CACurrentMediaTime();
  // (what the screen said of the window's frames kept, settled: on the presenting queue alone, which keeps them)
  int ps_wid = (int)(w - render_wins);
  if (!tx && !atomic_load(&render_bg)) ps_poll(ps_wid, p0);
  int wait_ms = tx ? inflight_wait_tx_ms : inflight_wait_frame_ms;
  dispatch_time_t wait_dl = dispatch_time(DISPATCH_TIME_NOW, (int64_t)((uint64_t)(wait_ms > 0 ? wait_ms : 0) * NSEC_PER_MSEC));
  if (inflight && dispatch_semaphore_wait(inflight, wait_dl) != 0) return drop_frame(w, 0, 0, DROP_BUSY);
  if (atomic_load(&render_bg)) {
    if (inflight) dispatch_semaphore_signal(inflight);
    return 0;
  }
  if (atomic_exchange(&w->gpu_failed, 0)) {
    slots_invalidate();
    slots_drop_textures();
    ad_forget(w);
    w->cv_ok = 0;
    fr->parts.told = 1;
    fr->parts.whole = 1;
  }
  double p1 = CACurrentMediaTime();
  if (!atlas_flush_budget(fr->atlas_seq, 1, tx ? inflight_wait_tx_ms : inflight_wait_atlas_ms))
    return drop_frame(w, 1, 0, DROP_BUSY);
  at_w = fr->w;
  at_h = fr->h;
  at_scale = fr->scale;
  at_texs = fr->texs;
  at_through_n = fr->through_n;
  at_win = w;
  at_frame_no_glass = !fr->glass;
  at_frame_no_veil = !fr->has_veil && !w->veil_any_active;
  memcpy(at_through_tid, fr->through_tid, sizeof at_through_tid);
  double ad_dt = ad_next_dt(w);
  uint64_t ad_serial = ++w->ad_frame_serial;
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) {
    MBAdSlot *s = &w->ad_slots[i];
    if (!s->active || s->since_serial == ad_serial) continue;
    if (ad_dt > 0.0) s->since_change = fmin(s->since_change + ad_dt, 1.0);
    s->since_serial = ad_serial;
  }
  int32_t count = fr->count;
  double r = fr->bg[0], g = fr->bg[1], b = fr->bg[2];
  double ga = fr->clear ? 0 : 1;
  if (fr->clear) r = g = b = 0;
  id<MTLBuffer> buf = ring_put(fr->inst, count, r, g, b, (float)ga);
  if (!buf) return drop_frame(w, 1, 1, DROP_RESOURCE);
  double e0 = CACurrentMediaTime();
  // A frame drawn whole (nothing said of its parts, all of it said, a picture missing from the last) with no glass in
  // it is drawn straight into the drawable once it is had: the canvas would only be drawn whole and copied again, a
  // pass reading and writing every pixel twice more (30-45 MB a frame of a Retina window, as it scrolls), and the
  // drawable, framebufferOnly, is all such a frame needs. The canvas then holds no frame: the next drawn in part is
  // drawn whole into it first (canvas_ok). Glass copies what is under it out of what it is drawn into (blur), which a
  // drawable that is only a framebuffer cannot be read for: a frame with glass goes through the canvas, as do frames
  // drawn in part.
  int tw = fr->tw, th = fr->th;
  int direct = !fr->glass && tw > 0 && th > 0 && (fr->clear || !fr->parts.told || fr->parts.whole || pictures_missing);
  int single_cb_partial = !direct && !fr->glass && !tx && !check && tw > 0 && th > 0 && w->cv_ok && fr->parts.told &&
                          !fr->parts.whole;
  // drawn into the canvas and committed before asking for the drawable, so the GPU draws the canvas while nextDrawable
  // waits on the swapchain and the drawable is held only for the final copy; a drawable of another size than the
  // canvas (a resize between) redraws the canvas at that size before copying. Non-glass partial frames with a valid
  // canvas defer draw_parts into `pcb` after nextDrawable so the whole frame takes a single command buffer and commit.
  int checked = 0;
  int frame_degraded = 0;
  id<MTLCommandBuffer> cb = nil;
  // (the canvas's command buffer once committed: its failure is the frame's, though a resize draws the canvas again)
  id<MTLCommandBuffer> ccb = nil;
  if (direct) {
    w->cv_ok = 0;
  } else if (!single_cb_partial && tw > 0 && th > 0) {
    ensure_canvas(w, tw, th);
    if (!w->cv) {
      if (fr->glass) return drop_frame(w, 1, 1, DROP_RESOURCE);
      direct = 1;
      w->cv_ok = 0;
    } else {
      cb = [queue commandBuffer];
      if (!cb) {
        if (fr->glass) return drop_frame(w, 1, 0, DROP_RESOURCE);
        w->cv_ok = 0;
        direct = 1;
      } else {
        checked = draw_parts(cb, w->cv, buf, count, r, g, b, ga, w->cv_ok, &fr->parts, ad_dt, ad_serial);
        frame_degraded |= draw_parts_degraded;
        w->cv_ok = frame_degraded ? 0 : 1;
        if (checked != 0) {
          [cb commit];
          ccb = cb;
        }
      }
    }
  }
  double p2 = CACurrentMediaTime();
  id<CAMetalDrawable> drawable = [w->layer nextDrawable];
#ifdef MB_RENDER_TEST_HOOKS
  if (drawable && atomic_load(&mb_test_no_drawable) > 0 && atomic_fetch_sub(&mb_test_no_drawable, 1) > 0) drawable = nil;
#endif
  double p3 = CACurrentMediaTime();
  id<MTLCommandBuffer> pcb = [queue commandBuffer];
  if (!pcb) return drop_frame(w, 1, 0, DROP_RESOURCE);
  if (drawable && direct) {
    encode(pcb, drawable.texture, mpipe, buf, count, r, g, b, ga, NULL, ad_dt, ad_serial);
    pictures_missing = encode_missing;
    frame_degraded |= encode_degraded;
  } else if (drawable) {
    int dw = (int)drawable.texture.width, dh = (int)drawable.texture.height;
    if (dw != tw || dh != th || !w->cv || (int)w->cv.width != dw || (int)w->cv.height != dh) {
      ensure_canvas(w, dw, dh);
      if (w->cv) {
        encode(pcb, w->cv, mpipe, buf, count, r, g, b, ga, NULL, ad_dt, ad_serial);
        frame_degraded |= encode_degraded;
        w->cv_ok = 0;
        checked = 0;
      } else if (!fr->glass) {
        encode(pcb, drawable.texture, mpipe, buf, count, r, g, b, ga, NULL, ad_dt, ad_serial);
        frame_degraded |= encode_degraded;
        w->cv_ok = 0;
        checked = 0;
        direct = 1;
      } else {
        drawable = nil;
        w->cv_ok = 0;
        checked = 0;
      }
    } else if (single_cb_partial) {
      checked = draw_parts(pcb, w->cv, buf, count, r, g, b, ga, w->cv_ok, &fr->parts, ad_dt, ad_serial);
      frame_degraded |= draw_parts_degraded;
      w->cv_ok = frame_degraded ? 0 : 1;
#ifdef MB_RENDER_TEST_HOOKS
      atomic_fetch_add(&mb_test_single_cb_partial_hits, 1);
#endif
    }
    if (drawable && !direct && w->cv) copy_to_drawable(pcb, w->cv, drawable.texture);
  }
  if (frame_degraded) {
    w->cv_ok = 0;
    slots_invalidate();
    atomic_store(&w->missed, 1);
    int ds = atomic_fetch_add(&w->drop_streak, 1) + 1;
    gpu_mark_unhealthy();
    gpu_schedule_retry(w, gpu_backoff_delay_ms(ds));
  } else if (!drawable) {
    if (single_cb_partial) w->cv_ok = 0;
    slots_invalidate();
    atomic_store(&w->missed, 1);
    int ds = atomic_fetch_add(&w->drop_streak, 1) + 1;
    gpu_schedule_retry(w, gpu_backoff_delay_ms(ds));
  } else {
    atomic_store(&w->drop_streak, 0);
  }
  ad_finalize_frame(w, direct || checked < 0, ad_serial);
  // (the state's read back after all the frame draws: pcb is committed after cb)
  ad_rb_finish(pcb, ccb, w, ad_serial);
  at_win = NULL;
  at_frame_no_glass = 0;
  at_frame_no_veil = 0;
  __block dispatch_semaphore_t sem = inflight;
  MBRenderWin *win = w;
  // (the frame's number for what the screen does with it, its drawable put in the window's table before it is
  // presented: present_settle.h. Only on a display faster than 60 Hz, where frames are missed: Metal keeps each
  // presented handler in an allocation of its own (one malloc_type_malloc a call, measured with dtrace on macOS 27,
  // even for a block that captures nothing), which a 60 Hz window does not pay for)
  // (a frame drawn on the main thread in its transaction, tx, is not kept: what is kept is the presenting queue's alone)
  int64_t fid = MB_PS_SHOWN && !tx && drawable && fr->top_hz > 60.0 ? ++win_ps_seq[ps_wid] : -1;
#if MB_PS_SHOWN
  if (fid >= 0)
    mb_ps_said_put(&win_ps_said[ps_wid], fid, (uint64_t)drawable.drawableID,
                   (uint64_t)(uintptr_t)(__bridge void *)drawable);
#endif
  int cb_wid = (int)(w - render_wins);
  unsigned cb_fep = (cb_wid >= 0 && cb_wid < MB_WINS) ? atomic_load_explicit(&win_forget_epoch[cb_wid], memory_order_relaxed) : 0;
  // (the host's receipt of it: only a frame with a drawable, not degraded, made for the window still in its
  // slot (its epoch as the frame was made), and said only once its commands completed, the canvas's too; a failure
  // says nothing, the frame after it (gpu_record_failure's retry) carrying the receipt again)
  uint64_t rc_ticket = fr->receipt && drawable && !frame_degraded ? fr->receipt : 0;
  unsigned rc_fep = fr->receipt_fep;
  [pcb addCompletedHandler:^(id<MTLCommandBuffer> done) {
    int slot_alive = (cb_wid >= 0 && cb_wid < MB_WINS &&
                      atomic_load_explicit(&win_forget_epoch[cb_wid], memory_order_relaxed) == cb_fep);
    int cb_failed = done.status != MTLCommandBufferStatusCompleted ||
                    (ccb && ccb.status != MTLCommandBufferStatusCompleted);
#ifdef MB_RENDER_TEST_HOOKS
    if (!cb_failed && atomic_load(&mb_test_cb_fail) > 0) cb_failed = atomic_fetch_sub(&mb_test_cb_fail, 1) > 0;
#endif
    if (cb_failed) {
      if (slot_alive) gpu_record_failure(win);
    } else {
      if (slot_alive) gpu_record_success(win);
      if (slot_alive && rc_ticket) presented_say(cb_wid, rc_fep, rc_ticket);
      int bad = 0;
      double g_sec = apple_cb_gpu_sec(ccb, &bad) + apple_cb_gpu_sec(done, &bad);
      // (by the frame's number, never begun again for the slot: late for a window let go of, it names no frame kept)
      if (slot_alive && fid >= 0 && done.GPUEndTime > 0) mb_ps_said_gpu(&win_ps_said[cb_wid], fid, ps_ns(done.GPUEndTime));
      if (!bad && isfinite(g_sec) && g_sec >= 0.0 && g_sec <= MB_APPLE_GPU_SEC_MAX) {
        atomic_store_explicit(&last_gpu, g_sec * 1000.0, memory_order_relaxed);
        if (g_sec > 0.0) atomic_fetch_add_explicit(&gpu_total_us, (uint64_t)(g_sec * 1e6 + 0.5), memory_order_relaxed);
      }
    }
    if (sem) dispatch_semaphore_signal(sem);
  }];
  if (drawable) mb_latency_presenting(drawable, fr->lat, p0, p1, p2, p3);
#if MB_PS_SHOWN
#ifdef MB_RENDER_TEST_HOOKS
  if (ps_test_no_handler) {
  } else
#endif
  if (fid >= 0) [drawable addPresentedHandler:ps_shown];
#endif
  if (drawable && tx) {
    [pcb commit];
    [pcb waitUntilScheduled];
    [drawable present];
  } else {
    if (drawable) [pcb presentDrawable:drawable];
    [pcb commit];
  }
  glass_idle_tick(fr->glass);
  present_drawn++;
  double p4 = CACurrentMediaTime();
  present_probe(p1 - p0, e0 - p1, p3 - p2, (p2 - e0) + (p4 - p3));
  // what the screen does with it, kept till the system says (none for a frame with no drawable: it never reaches the
  // screen, its drawing counted below); where its drawing's time went, against the display's frame
  double period_s = fr->period_s > 0 ? fr->period_s : (fr->top_hz > 0 ? 1.0 / fr->top_hz : 0);
  if (fid >= 0) {
    mb_ps_submit(&win_ps[ps_wid], fid, ps_ns(p0), ps_ns(p4), -1, 0, ps_ns(period_s), (float)fr->top_hz, fr->ps_gen,
                 fr->paced || fr->is_settle, 0, fr->follows, 0, fr->follows, fr->after_quiet, ps_ns(p4));
#ifdef MB_RENDER_TEST_HOOKS
    atomic_fetch_add(&ps_test_submitted, 1);
#endif
  }
  // (frames still kept: settled 150 ms after the last drawn, if no frame drawn sooner settles them; the timer armed only
  // where it is not, the frame's time noted alone otherwise: ps_settle_timer)
  if (!tx && win_ps[ps_wid].count > 0) {
    ps_last_drawn = p4;
    if (!ps_timer_armed) ps_timer_set(0.150);
  }
  double ms[MB_PS_STAGES] = {
      !tx && fr->handed_at > 0 ? (p0 - fr->handed_at) * 1000.0 : -1.0,
      (p1 - p0) * 1000.0,
      (p3 - p2) * 1000.0,
      ((p2 - p1) + (p4 - p3)) * 1000.0,
      (p4 - p0) * 1000.0,
  };
  mb_ps_acc_stages(&ps_acc, ms, period_s * 1000.0, fr->period_s * 1000.0, fr->fallback);
  if (check && checked > 0) check_part(cb, checked, w, fr, buf);
  at_texs = nil;
  at_through_n = 0;
  return drawable != nil;
}

// The frame waiting for window `w` drawn (present_q): the newest the main thread handed over.
static void present_job(MBRenderWin *w) {
  @autoreleasepool {
    os_unfair_lock_lock(&present_mu);
    MBFrame *fr = w->pending;
    w->pending = nil;
    w->queued = 0;
    if (fr && w->layer) atomic_store(&w->ad_drawing, 1);
    os_unfair_lock_unlock(&present_mu);
    // (none had: the window let go of first)
    if (!fr || !w->layer) return;
    if (!draw_frame(w, fr, 0, 0)) atomic_store(&w->missed, 1);
    atomic_store(&w->ad_drawing, 0);
  }
}

void mb_render_skip_hidden(void) {
  if (rw) {
    ps_next_clear(rw);
    shown_ok = 0;
    rw->said.told = 1;
    rw->said.whole = 1;
  }
  through_n = 0;
  mb_text_flush_ahead();
}

void mb_render_present(const float *inst, int32_t count, double r, double g, double b) {
  (void)mb_render_present_receipt(inst, count, r, g, b, 0);
}

int mb_render_present_receipt(const float *inst, int32_t count, double r, double g, double b, uint64_t receipt) {
  if (atomic_load(&render_bg)) {
    mb_render_skip_hidden();
    return 0;
  }
  // a frame that put a native view elsewhere (apple_views.m: a page in a message, as the list scrolls) presented in
  // the transaction that puts it there (the frame's: mac_app.m drawFrame, ios_app.m tick), so the view and the hole it
  // shows through change on the same refresh. Presented by itself the drawable is shown once the GPU has drawn it,
  // apart from the view's move, which the frame's transaction takes to the screen: a refresh or two apart, the page
  // out of step with its hole as the list moved
  // (the views' frost of glass over them put where it shows now, with them: glass_through)
  // the frame as floats, its groups' headers drawn out (groups.h): made once, compared, handed over, kept
  float *f = next_room(count);
  if (!f) {
    ps_next_clear(rw);
    // (no room for the frame, memory out: nothing drawn of it, the next drawn whole, as a frame in the background)
    shown_ok = 0;
    rw->said.told = 1;
    rw->said.whole = 1;
    through_n = 0;
    mb_text_flush_ahead();
    // (a receipt's frame: nothing else may ask one of a static surface, so its frame asked again after the back-off a
    // failed frame has, gpu_schedule_retry, bounded as drops grow)
    if (receipt) gpu_schedule_retry(rw, gpu_backoff_delay_ms(atomic_fetch_add(&rw->drop_streak, 1) + 1));
    return 0;
  }
  // Glass (slot 20 negative), adaptive glass, veil words, holes and whether any texture is shown found as the groups
  // are drawn out (mb_groups_floats_scan), no pass over the frame after; its streams and pictures sorted out only where
  // it shows a texture at all. The views' frost worked out only for a frame with a hole, one without letting go of the
  // frosts the last had (nothing asked of the views or Core Animation otherwise)
  uint32_t sf = 0;
  count = frame_instances_scan(f, inst, count, 1, &sf);
  int glass = (sf & MB_SCAN_GLASS) != 0, has_ad = (sf & MB_SCAN_AD) != 0, has_veil = (sf & MB_SCAN_VEIL) != 0;
  int has_hole_inst = (sf & MB_SCAN_HOLE) != 0, streams = 0, has_ext_tex = 0;
  if (sf & MB_SCAN_POS_TEX) mb_scan_frame_tex(f, count, &streams, &has_ext_tex);
  // (the layer's state read once for this frame; with_views below flips presentsWithTransaction for its own drawing,
  // and what is drawn there reads it again)
  BOOL tx_now = mlayer.presentsWithTransaction;
  CGSize dsz = mlayer.drawableSize;
  int has_hole = 0;
  if (has_hole_inst) {
    has_hole = glass_through(f, count);
  } else {
    through_n = 0;
    if (rw->had_frost) {
      mb_views_frost(0, NULL);
      rw->had_frost = 0;
    }
  }
  BOOL want_opaque = !has_hole && !rw->clear;
  int opaque_changed = mlayer && mlayer.opaque != want_opaque;
  int with_views = (mb_views_take_moved() || opaque_changed) && !tx_now;
  // (the last frame handed over had no drawable: not the one shown)
  if (atomic_exchange(&rw->missed, 0)) shown_ok = 0;
  if (atomic_load(&rw->gpu_failed)) shown_ok = 0;
  uint64_t ow = atomic_load_explicit(&atlas_overwrite_seq, memory_order_relaxed);
  // (a receipt's frame is presented even if it is the one shown: what it tells is a present of its own)
  if (!opaque_changed && !receipt && same_as_shown_tx(f, count, r, g, b, tx_now)) {
    // (what was said of it, nothing changed, not left for the next)
    dirty_told = dirty_whole = dirty_n = 0;
    through_n = 0;
    mb_text_flush_ahead();
    // (pages given back with no frame drawn after: done on the queue, so their memory goes now)
    atlas_ops_kick();
    // (the screen stood still on purpose: the next frame shown is not chained to the one before it, present_settle.h)
    rw->ps_quiet = 1;
    ps_next_clear(rw);
    return 0;
  }
  if (rw->shown_atlas_overwrite_seq != ow) {
    rw->said.told = 1;
    rw->said.whole = 1;
  }
  MBFrame *fr = [MBFrame new];
  fr->count = count;
  fr->bg[0] = r; fr->bg[1] = g; fr->bg[2] = b;
  fr->w = vw; fr->h = vh; fr->scale = vscale;
  fr->receipt = receipt;
  if (receipt) fr->receipt_fep = atomic_load(&win_forget_epoch[rw - render_wins]);
  fr->clear = rw->clear;
  fr->tw = (int)dsz.width;
  fr->th = (int)dsz.height;
  // (how it was made, for what the screen does with it: the host's tick said it, mb_render_frame_motion; a new size
  // begins a continuity of its own)
  if (fr->tw != rw->ps_tw || fr->th != rw->ps_th) {
    rw->ps_tw = fr->tw;
    rw->ps_th = fr->th;
    rw->ps_gen++;
  }
  fr->handed_at = CACurrentMediaTime();
  fr->period_s = rw->ps_next_period_s;
  fr->top_hz = rw->ps_top_hz;
  fr->follows = rw->ps_next_follows;
  fr->paced = rw->ps_next_paced;
  fr->fallback = rw->ps_next_fallback;
  fr->after_quiet = rw->ps_quiet;
  fr->ps_gen = rw->ps_gen;
  rw->ps_quiet = 0;
  ps_next_clear(rw);
  fr->glass = glass;
  fr->has_veil = has_veil;
  if (has_ad) atomic_store(&rw->ad_has_adaptive, 1);
  if (atomic_load(&rw->ad_settling) && rw->said.told && !rw->said.whole) {
    os_unfair_lock_lock(&present_mu);
    MBDirty sd = rw->ad_settle_dirty;
    os_unfair_lock_unlock(&present_mu);
    dirty_join(&rw->said, &sd);
  }
  fr->parts = rw->said;
  rw->said = (MBDirty){0};
  fr->through_n = through_n;
  memcpy(fr->through_tid, through_tid, sizeof through_tid);
  rw->last_through_n = through_n;
  memcpy(rw->last_through_tid, through_tid, sizeof through_tid);
  fr->atlas_seq = atlas_seq;
  rw->last_atlas_seq = fr->atlas_seq;
  fr->lat = mb_latency_built();
  through_n = 0;
  int result = 0;
  if (tx_now || with_views || partial_checking()) {
    // drawn here, in the main thread's transaction, once the queue has drawn what it holds
    @autoreleasepool {
      present_drain();
      if (opaque_changed) mlayer.opaque = want_opaque;
      if (with_views) mlayer.presentsWithTransaction = YES;
      fr->inst = f;
      int had = draw_frame(rw, fr, mlayer.presentsWithTransaction, 1);
      fr->inst = NULL;
      if (with_views) mlayer.presentsWithTransaction = NO;
      keep_last(count, r, g, b);
      shown_ok = had;
      result = had;
    }
  } else {
    result = 1;
    fr->texs = has_ext_tex ? frame_texs(f, count) : nil;
    // (the frame's floats handed over as they are, the window's last frame's buffer, read only: nothing copied)
    fr->buf = keep_last(count, r, g, b);
    fr->inst = fr->buf ? fr->buf->inst : NULL;
    shown_ok = 1;
    MBRenderWin *w = rw;
    __attribute__((objc_precise_lifetime)) MBFrame *was = nil;
    int merged = -1, lat = fr->lat;
    os_unfair_lock_lock(&present_mu);
    was = w->pending;
    if (was) {
      // (it takes the place of one not drawn yet: what that said differs is still to be drawn, the events that one
      // showed this one shows; that one's receipt is not this one's (a receipt still asked as this one was built is
      // in it already, mb_receipt_frame_ticket), and goes with it)
      dirty_join(&fr->parts, &was->parts);
      if (fr->glass) fr->parts.glass_closure = 1;
      if (was->tw != fr->tw || was->th != fr->th || was->scale != fr->scale) fr->parts.whole = fr->parts.told = 1;
      if (was->lat >= 0 && lat >= 0) merged = was->lat;
      else if (was->lat >= 0) fr->lat = was->lat;
      // (waiting since the one it took the place of was handed over; let go after quiet frames if that one was)
      if (was->handed_at > 0) fr->handed_at = was->handed_at;
      fr->after_quiet |= was->after_quiet;
    }
    w->pending = fr;
    if (was && !was->is_settle) {
      atomic_fetch_add_explicit(&present_replaced, 1, memory_order_relaxed);
      atomic_fetch_add_explicit(&present_dropped, 1, memory_order_relaxed);
    }
    int go = !w->queued;
    w->queued = 1;
    os_unfair_lock_unlock(&present_mu);
    was = nil;
    if (merged >= 0) mb_latency_merged(merged, lat);
    if (go) dispatch_async(present_q, ^{
      present_job(w);
    });
  }
  shown_w = vw;
  shown_h = vh;
  shown_scale = vscale;
  shown_streams = streams;
  if (shown_ok) rw->shown_atlas_overwrite_seq = ow;
  mb_text_flush_ahead();
  return result;
}

void mb_render_set_fixed_dt(double dt) {
  present_drain();
  ad_fixed_dt = dt > 0.0 ? dt : 0.0;
}

void mb_render_adaptive_reset(void) {
  present_drain();
  ad_forget(rw);
}

int mb_render_adaptive_settling(void) {
  return rw ? atomic_load(&rw->ad_settling) : 0;
}

int mb_render_adaptive_settling_of(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  MBRenderWin *w = &render_wins[wid];
  if (atomic_load(&w->ad_settling)) return 1;
  if (atomic_load(&w->ad_has_adaptive)) {
    os_unfair_lock_lock(&present_mu);
    int q = w->queued;
    os_unfair_lock_unlock(&present_mu);
    if (q || atomic_load(&w->ad_drawing)) return 1;
  }
  return 0;
}

// (present_mu held) The glass's settling parts `sd` joined to the frame window w waits to draw where the app built
// it: 1, that frame kept (its latency's mark, its ground, its size: never taken by a settle step's); 0 where none
// such waits.
static int settle_join_pending(MBRenderWin *w, const MBDirty *sd) {
  MBFrame *p = w->pending;
  if (!p || p->is_settle) return 0;
  dirty_join(&p->parts, sd);
  if (p->glass) p->parts.glass_closure = 1;
  return 1;
}

int mb_render_adaptive_step(int wid) {
  @autoreleasepool {
    if (wid < 0 || wid >= MB_WINS || atomic_load(&render_bg)) return 0;
    MBRenderWin *w = &render_wins[wid];
    if (!w->inst || !w->layer) return 0;
    if (!atomic_load(&w->ad_settling)) {
      if (atomic_load(&w->ad_has_adaptive)) {
        os_unfair_lock_lock(&present_mu);
        int q = w->queued;
        os_unfair_lock_unlock(&present_mu);
        if (q || atomic_load(&w->ad_drawing)) return 1;
      }
      return 0;
    }
    os_unfair_lock_lock(&present_mu);
    MBDirty sd = w->ad_settle_dirty;
    // (a frame the app built waits to be drawn: the glass's parts drawn with it, that frame kept as it is (its
    // latency's mark, its ground, its size), nothing made)
    int joined = sd.told && settle_join_pending(w, &sd);
    os_unfair_lock_unlock(&present_mu);
    if (!sd.told) return 0;
    if (joined) return 1;
    MBFrame *fr = [MBFrame new];
    fr->count = w->count;
    fr->bg[0] = w->bg[0]; fr->bg[1] = w->bg[1]; fr->bg[2] = w->bg[2];
    fr->w = w->w; fr->h = w->h; fr->scale = w->scale;
    fr->tw = (int)w->layer.drawableSize.width;
    fr->th = (int)w->layer.drawableSize.height;
    fr->glass = 1;
    fr->has_veil = 1;
    fr->is_settle = 1;
    fr->handed_at = CACurrentMediaTime();
    fr->ps_gen = w->ps_gen;
    fr->parts = sd;
    fr->through_n = w->last_through_n;
    memcpy(fr->through_tid, w->last_through_tid, sizeof fr->through_tid);
    fr->atlas_seq = w->last_atlas_seq;
    fr->lat = -1;
    // (the last frame's buffer held, read only: nothing copied)
    fr->buf = w->last_buf;
    fr->inst = w->last_buf ? w->last_buf->inst : NULL;
    fr->texs = frame_texs(w->inst, w->count);
    __attribute__((objc_precise_lifetime)) MBFrame *was = nil;
    os_unfair_lock_lock(&present_mu);
    if (settle_join_pending(w, &sd)) {
      // (one the app built handed over meanwhile: this one let go of, after the lock)
      os_unfair_lock_unlock(&present_mu);
      fr = nil;
      return 1;
    }
    // (taking the place of a settle step's frame not drawn yet: only the glass's parts are in either)
    was = w->pending;
    if (was) dirty_join(&fr->parts, &was->parts);
    w->pending = fr;
    int go = !w->queued;
    w->queued = 1;
    os_unfair_lock_unlock(&present_mu);
    was = nil;
    if (go) dispatch_async(present_q, ^{
      present_job(w);
    });
    return 1;
  }
}

// MBUI_SAFE's bands (mac_app.m), in points, and their ground
static double band_top, band_bottom;
static uint32_t band_ground;

void mb_render_set_bands(double top, double bottom, uint32_t ground) {
  band_top = top;
  band_bottom = bottom;
  band_ground = ground;
}

// Instances `f` (`count` of them, as a frame's floats are) drawn on the ground `bg` into a texture the CPU reads, at
// `sw` × `sh` points, `scale` pixels a point, and its pixels: BGRA, premultiplied, rows from the top, *pw × *ph; the
// caller frees them. On the main thread, what present_q holds drawn first (its state is then the main thread's), every
// glyph kept put in, no native view's frost through it, the pictures' textures as they are now.
// ad_mode: 1 = update adaptive state (film/read), 0 = read-only (snapshot/drawn_pixels), -1 = stateless (pixels_of)
static uint8_t *read_of(const float *f, int32_t count, const double bg[3], double alpha, double sw, double sh,
                        double scale, int ad_mode, int *pw, int *ph) {
  if (pw) *pw = 0;
  if (ph) *ph = 0;
  present_drain();
  if (!atlas_flush(UINT64_MAX, 0)) return NULL;
  at_w = sw;
  at_h = sh;
  at_scale = scale;
  at_texs = nil;
  at_through_n = 0;
  at_win = ad_mode < 0 ? NULL : rw;
  double ad_dt = ad_mode > 0 ? ad_next_dt(at_win) : -1.0;
  uint64_t ad_serial = (ad_mode > 0 && at_win) ? ++at_win->ad_frame_serial : 0;
  int w = (int)round(sw * scale), h = (int)round(sh * scale);
  if (!read_tex || (int)read_tex.width != w || (int)read_tex.height != h) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
#if TARGET_OS_OSX
    // (an Apple GPU: the CPU reads what it drew where it drew it, no copy to sync; an Intel Mac's integrated GPU
    // shares memory too but keeps no texture shared, so it stays managed)
    td.storageMode = [dev supportsFamily:MTLGPUFamilyApple1] ? MTLStorageModeShared : MTLStorageModeManaged;
#else
    td.storageMode = MTLStorageModeShared;
#endif
    read_tex = mb_new_tex(td);
  }
  id<MTLTexture> tex = read_tex;
  if (!tex) {
    at_win = NULL;
    return NULL;
  }
  id<MTLBuffer> buf = mb_new_buf_bytes(f, (size_t)(count > 0 ? count : 1) * MB_INST * sizeof(float), MTLResourceStorageModeShared);
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  if (!buf || !cb) {
    at_win = NULL;
    return NULL;
  }
  atomic_store_explicit(&kinds_waited, 1, memory_order_relaxed);
  encode(cb, tex, rpipe_off, buf, count, bg[0], bg[1], bg[2], alpha, NULL, ad_dt, ad_serial);
  atomic_store_explicit(&kinds_waited, 0, memory_order_relaxed);
  if (ad_mode > 0 && at_win) ad_finalize_frame(at_win, 1, ad_serial);
  ad_rb_finish(cb, nil, at_win, ad_serial);
  at_win = NULL;
#if TARGET_OS_OSX
  if (tex.storageMode == MTLStorageModeManaged) {
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl synchronizeResource:tex];
    [bl endEncoding];
  }
#endif
  [cb commit];
  [cb waitUntilCompleted];
  size_t bpr = (size_t)w * 4;
  uint8_t *px = malloc(bpr * h);
  if (!px) return NULL;
  [tex getBytes:px bytesPerRow:bpr fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
  if (pw) *pw = w;
  if (ph) *ph = h;
  return px;
}

// What a texture the GPU keeps (a canvas: private) holds, once what is drawn into it is done, read back as read_of
// reads: the caller frees it.
static uint8_t *read_texture(id<MTLTexture> src, int *pw, int *ph) {
  if (pw) *pw = 0;
  if (ph) *ph = 0;
  if (!src) return NULL;
  present_drain();
  int w = (int)src.width, h = (int)src.height;
  uint8_t *px = malloc((size_t)w * h * 4);
  if (!px) return NULL;
  @autoreleasepool {
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:w height:h mipmapped:NO];
#if TARGET_OS_OSX
    td.storageMode = MTLStorageModeManaged;
#else
    td.storageMode = MTLStorageModeShared;
#endif
    id<MTLTexture> tex = mb_new_tex(td);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!tex || !cb) {
      free(px);
      return NULL;
    }
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(w, h, 1) toTexture:tex destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(0, 0, 0)];
#if TARGET_OS_OSX
    [bl synchronizeResource:tex];
#endif
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    [tex getBytes:px bytesPerRow:(size_t)w * 4 fromRegion:MTLRegionMake2D(0, 0, w, h) mipmapLevel:0];
  }
  *pw = w;
  *ph = h;
  return px;
}

// The window's last frame (keep_last's) drawn again at the size set (mb_render_set_size), read back as read_of reads.
static uint8_t *read_last(int *pw, int *ph) {
  return read_of(last_inst, last_count, last_bg, 1, vw, vh, vscale, 0, pw, ph);
}

// A frame drawn offscreen and read back (a film's, mbui/src/film): `inst` as mb_render_present takes them, kept as
// the last frame, and its pixels as read_of (updating adaptive state) gives them.
uint8_t *mb_render_read(const float *inst, int32_t count, double r, double g, double b, int *pw, int *ph) {
  @autoreleasepool {
    present_drain();
    float *f = next_room(count);
    if (!f) return NULL;  // (memory out: no pixels, the last frame as it was)
    count = frame_instances(f, inst, count, 1);
    keep_last(count, r, g, b);
    return read_of(last_inst, last_count, last_bg, 1, vw, vh, vscale, 1, pw, ph);
  }
}

// A picture's frame (`inst` as mb_render_present takes them, its groups' headers drawn out) kept as the last frame and
// drawn offscreen as mb_render_snapshot (or, `transparent`, mb_render_snapshot_transparent) draws the last frame: its
// pixels as read_of gives them (the caller frees them). What a present would hand to be shown is not made: offscreen
// there is no layer to show it, and the snapshot draws the frame again anyway.
uint8_t *mb_render_read_snapshot_inst(const float *inst, int32_t count, double r, double g, double b, int transparent,
                                      int *pw, int *ph) {
  @autoreleasepool {
    present_drain();
    float *f = next_room(count);
    if (!f) return NULL;  // (memory out: no pixels, the last frame as it was)
    count = frame_instances(f, inst, count, 1);
    keep_last(count, r, g, b);
    static const double clear[3] = {0, 0, 0};
    return read_of(last_inst, last_count, transparent ? clear : last_bg, transparent ? 0 : 1, vw, vh, vscale, 0, pw,
                   ph);
  }
}

uint8_t *mb_render_read_step(int *pw, int *ph) {
  @autoreleasepool {
    if (!last_inst) return NULL;
    return read_of(last_inst, last_count, last_bg, 1, vw, vh, vscale, 1, pw, ph);
  }
}

// The frame presented last drawn again (read_last), and its pixels in the rectangle x, y, w × h (from its top left)
// into `out` as RGBA, premultiplied, rows from the top (host_native.pion drawn_pixels): 1 when read, 0 where the
// rectangle is not all in the frame or none was presented.
int32_t mb_render_drawn_pixels(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t out) {
  if (!dev || !last_inst || w <= 0 || h <= 0 || x < 0 || y < 0) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)w * h * 4) return 0;
  @autoreleasepool {
    int fw = 0, fh = 0;
    uint8_t *px = read_last(&fw, &fh);
    if (!px || x + w > fw || y + h > fh) {
      free(px);
      return 0;
    }
    for (int r = 0; r < h; r++) {
      const uint8_t *s = px + ((size_t)(y + r) * fw + x) * 4;
      uint8_t *d = out + (size_t)r * w * 4;
      for (int k = 0; k < w; k++, s += 4, d += 4) {
        d[0] = s[2];
        d[1] = s[1];
        d[2] = s[0];
        d[3] = s[3];
      }
    }
    free(px);
  }
  return 1;
}

// Instances never presented (a shot's, packages/ui/src/shot.pion) drawn as a frame is, but `scale` pixels a point into a
// picture of their own w × h (their 0, 0 its top left), on the ground r, g, b, and its pixels into `out` as
// mb_render_drawn_pixels gives the frame's (the last frame kept as it was, the size frames are drawn at put back):
// 1 when read.
int32_t mb_render_pixels_of(const float *inst, int32_t count, double r, double g, double b, double scale, int32_t w,
                            int32_t h, moonbit_bytes_t out) {
  if (!dev || count < 0 || !(scale > 0) || w <= 0 || h <= 0) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)w * h * 4) return 0;
  int ok = 0;
  @autoreleasepool {
    size_t n = (size_t)count * MB_INST;
    float *f = malloc((n > 0 ? n : MB_INST) * sizeof(float));
    if (!f) return 0;
    if (n > 0) memcpy(f, inst, n * sizeof(float));
    omit_refused(f, count, 1);
    double bg[3] = {r, g, b};
    // (drawn as a frame of that size is)
    int fw = 0, fh = 0;
    uint8_t *px = read_of(f, count, bg, 1, w / scale, h / scale, scale, -1, &fw, &fh);
    free(f);
    if (px && fw == w && fh == h) {
      for (int k = 0; k < h; k++) {
        const uint8_t *s = px + (size_t)k * fw * 4;
        uint8_t *d = out + (size_t)k * w * 4;
        for (int j = 0; j < w; j++, s += 4, d += 4) {
          d[0] = s[2];
          d[1] = s[1];
          d[2] = s[0];
          d[3] = s[3];
        }
      }
      ok = 1;
    }
    free(px);
  }
  return ok;
}

static void png_be32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)(v >> 24);
  p[1] = (uint8_t)(v >> 16);
  p[2] = (uint8_t)(v >> 8);
  p[3] = (uint8_t)v;
}

static int png_chunk(FILE *f, const char *type, const uint8_t *data, size_t len) {
  uint8_t head[8];
  png_be32(head, (uint32_t)len);
  memcpy(head + 4, type, 4);
  uLong crc = crc32(0L, (const Bytef *)type, 4);
  if (len) crc = crc32(crc, data, (uInt)len);
  uint8_t tail[4];
  png_be32(tail, (uint32_t)crc);
  return fwrite(head, 1, 8, f) == 8 && (len == 0 || fwrite(data, 1, len, f) == len) && fwrite(tail, 1, 4, f) == 4;
}

// Pixels `px` (BGRA, premultiplied, w × h, rows from the top: read_of's) written to `path` as an 8-bit RGBA PNG whose
// pixels are those ImageIO writes of them (snapshot_of before: straight alpha, each colour (c * 255 + a / 2) / a, at most
// 255; 0 where a is 0; its sRGB and Exif size chunks too). Each row filtered by Sub and the rows deflated in strips at
// once (zlib, level 4), each strip ending on a byte (a sync flush) so the strips join into one stream; the strips
// fixed by the size alone, the file is the same for the same pixels. 1, or 0 when it could not be written.
int mb_png_write_bgra_fast(const uint8_t *px, int w, int h, const char *path) {
  if (!px || w <= 0 || h <= 0 || !path) return 0;
  size_t st = (size_t)w * 4, raw_row = st + 1;
  int n = h / 48;
  if (n < 1) n = 1;
  if (n > 64) n = 64;
  uint8_t **outs = calloc((size_t)n, sizeof *outs);
  size_t *lens = calloc((size_t)n, sizeof *lens), *raws = calloc((size_t)n, sizeof *raws);
  uLong *adlers = calloc((size_t)n, sizeof *adlers);
  atomic_int failed_box = 0, *failed = &failed_box;
  if (!outs || !lens || !raws || !adlers) {
    free(outs);
    free(lens);
    free(raws);
    free(adlers);
    return 0;
  }
  dispatch_apply((size_t)n, DISPATCH_APPLY_AUTO, ^(size_t k) {
    int y0 = (int)((int64_t)h * (int64_t)k / n), y1 = (int)((int64_t)h * (int64_t)(k + 1) / n);
    size_t raw = raw_row * (size_t)(y1 - y0);
    uint8_t *buf = malloc(raw), *rgba = malloc(st);
    if (!buf || !rgba) {
      free(buf);
      free(rgba);
      atomic_store(failed, 1);
      return;
    }
    for (int y = y0; y < y1; y++) {
      const uint8_t *s = px + (size_t)y * st;
      for (int x = 0; x < w; x++, s += 4) {
        uint8_t *d = rgba + (size_t)x * 4;
        unsigned a = s[3];
        if (a == 255) {
          d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255;
        } else if (a == 0) {
          d[0] = d[1] = d[2] = d[3] = 0;
        } else {
          unsigned half = a >> 1;
          unsigned rr = (s[2] * 255u + half) / a, gg = (s[1] * 255u + half) / a, bb = (s[0] * 255u + half) / a;
          d[0] = (uint8_t)(rr > 255 ? 255 : rr);
          d[1] = (uint8_t)(gg > 255 ? 255 : gg);
          d[2] = (uint8_t)(bb > 255 ? 255 : bb);
          d[3] = (uint8_t)a;
        }
      }
      uint8_t *r = buf + raw_row * (size_t)(y - y0);
      r[0] = 1;
      memcpy(r + 1, rgba, 4);
      for (size_t i = 4; i < st; i++) r[i + 1] = (uint8_t)(rgba[i] - rgba[i - 4]);
    }
    z_stream zs;
    memset(&zs, 0, sizeof zs);
    if (deflateInit2(&zs, 4, Z_DEFLATED, -15, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
      free(buf);
      free(rgba);
      atomic_store(failed, 1);
      return;
    }
    size_t cap = deflateBound(&zs, (uLong)raw) + 16;
    uint8_t *o = malloc(cap);
    int rc = Z_STREAM_ERROR;
    if (o) {
      zs.next_in = buf;
      zs.avail_in = (uInt)raw;
      zs.next_out = o;
      zs.avail_out = (uInt)cap;
      rc = deflate(&zs, k + 1 == (size_t)n ? Z_FINISH : Z_SYNC_FLUSH);
    }
    if (!o || (k + 1 == (size_t)n ? rc != Z_STREAM_END : rc != Z_OK) || zs.avail_in != 0 || zs.avail_out == 0) {
      free(o);
      atomic_store(failed, 1);
    } else {
      outs[k] = o;
      lens[k] = zs.total_out;
      raws[k] = raw;
      adlers[k] = adler32(1L, buf, (uInt)raw);
    }
    deflateEnd(&zs);
    free(buf);
    free(rgba);
  });
  int ok = !atomic_load(failed);
  FILE *f = ok ? fopen(path, "wb") : NULL;
  ok = f != NULL;
  if (ok) {
    static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    uint8_t ihdr[13];
    png_be32(ihdr, (uint32_t)w);
    png_be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;   // bit depth
    ihdr[9] = 6;   // RGBA
    ihdr[10] = 0;  // deflate
    ihdr[11] = 0;  // adaptive filtering
    ihdr[12] = 0;  // not interlaced
    static const uint8_t srgb[1] = {0};  // perceptual, as ImageIO writes a device RGB image
    // (ImageIO's Exif: big-endian TIFF, an Exif IFD with PixelXDimension and PixelYDimension)
    uint8_t exif[56] = {'M', 'M', 0, 42, 0, 0, 0, 8, 0, 1, 0x87, 0x69, 0, 4, 0, 0, 0, 1, 0, 0, 0, 26, 0, 0, 0, 0,
                        0, 2, 0xA0, 0x02, 0, 4, 0, 0, 0, 1, 0, 0, 0, 0, 0xA0, 0x03, 0, 4, 0, 0, 0, 1, 0, 0, 0, 0,
                        0, 0, 0, 0};
    png_be32(exif + 36, (uint32_t)w);
    png_be32(exif + 48, (uint32_t)h);
    static const uint8_t zhead[2] = {0x78, 0x5E};  // deflate, 32 KB window, level 4's
    uLong adler = adlers[0];
    for (int k = 1; k < n; k++) adler = adler32_combine(adler, adlers[k], (z_off_t)raws[k]);
    uint8_t ztail[4];
    png_be32(ztail, (uint32_t)adler);
    ok = fwrite(sig, 1, 8, f) == 8 && png_chunk(f, "IHDR", ihdr, 13) && png_chunk(f, "sRGB", srgb, 1) &&
         png_chunk(f, "eXIf", exif, sizeof exif) && png_chunk(f, "IDAT", zhead, 2);
    for (int k = 0; ok && k < n; k++) ok = png_chunk(f, "IDAT", outs[k], lens[k]);
    ok = ok && png_chunk(f, "IDAT", ztail, 4) && png_chunk(f, "IEND", NULL, 0);
    if (fclose(f) != 0) ok = 0;
  }
  for (int k = 0; k < n; k++) free(outs[k]);
  free(outs);
  free(lens);
  free(raws);
  free(adlers);
  return ok;
}

// Whether a snapshot is the frame's pixels alone (no native view under them, no bands round them): what
// mb_png_write_bgra_fast writes, off the main thread too.
int mb_render_snapshot_plain(void) {
  return mb_views_count() == 0 && !(band_top > 0 || band_bottom > 0);
}

// `img` written to `path` as a PNG by ImageIO: 1, or 0.
static int png_write_cgimage(CGImageRef img, const char *path) {
  CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
  if (!url) return 0;
  CGImageDestinationRef dst = CGImageDestinationCreateWithURL(url, CFSTR("public.png"), 1, NULL);
  int ok = 0;
  if (dst) {
    CGImageDestinationAddImage(dst, img, NULL);
    ok = CGImageDestinationFinalize(dst);
    CFRelease(dst);
  }
  CFRelease(url);
  return ok;
}

// Pixels `px` (read_of's, w × h, freed here) into a PNG at `path`, the native views under them and the bands round
// them as the window shows them.
static int snapshot_of(uint8_t *px, int w, int h, const char *path) {
  if (mb_render_snapshot_plain()) {
    int ok = mb_png_write_bgra_fast(px, w, h, path);
    free(px);
    return ok;
  }
  size_t bpr = (size_t)w * 4;
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGContextRef ctx = CGBitmapContextCreate(px, w, h, 8, bpr, cs,
      kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  CGImageRef img = CGBitmapContextCreateImage(ctx);
  if (mb_views_count() > 0) {
    // the native views' content under the canvas, seen through its holes
    CGContextRef under = CGBitmapContextCreate(NULL, w, h, 8, bpr, cs,
        kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    double view_scale = mlayer && mlayer.contentsScale > 0 ? mlayer.contentsScale : vscale;
    mb_views_draw_under(under, view_scale);
    CGContextDrawImage(under, CGRectMake(0, 0, w, h), img);
    CGImageRelease(img);
    img = CGBitmapContextCreateImage(under);
    CGContextRelease(under);
  }
  if (band_top > 0 || band_bottom > 0) {
    // the window as it shows: the bands above and under the app's view in their ground
    int bt = (int)round(band_top * vscale), bb = (int)round(band_bottom * vscale);
    int fh = h + bt + bb;
    CGContextRef whole = CGBitmapContextCreate(NULL, w, fh, 8, bpr, cs,
        kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
    CGContextSetRGBFillColor(whole, ((band_ground >> 16) & 0xFF) / 255.0, ((band_ground >> 8) & 0xFF) / 255.0,
                             (band_ground & 0xFF) / 255.0, 1);
    CGContextFillRect(whole, CGRectMake(0, 0, w, fh));
    // (a bitmap context's y up: the bottom band first)
    CGContextDrawImage(whole, CGRectMake(0, bb, w, h), img);
    CGImageRelease(img);
    img = CGBitmapContextCreateImage(whole);
    CGContextRelease(whole);
  }
  int ok = png_write_cgimage(img, path);
  CGImageRelease(img);
  CGContextRelease(ctx);
  CGColorSpaceRelease(cs);
  free(px);
  return ok;
}

// Pixels `px` (read_of's, w × h, not freed) written to `path` by ImageIO as snapshots wrote every picture before
// mb_png_write_bgra_fast (and still write one with views or bands): what the fast writer's pixels are checked against.
int mb_png_write_bgra_imageio(const uint8_t *px, int w, int h, const char *path) {
  if (!px || w <= 0 || h <= 0 || !path) return 0;
  CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
  CGContextRef ctx = CGBitmapContextCreate((void *)px, w, h, 8, (size_t)w * 4, cs,
      kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  CGImageRef img = ctx ? CGBitmapContextCreateImage(ctx) : NULL;
  int ok = img ? png_write_cgimage(img, path) : 0;
  if (img) CGImageRelease(img);
  if (ctx) CGContextRelease(ctx);
  CGColorSpaceRelease(cs);
  return ok;
}

// The last frame drawn again as mb_render_snapshot (`transparent`: mb_render_snapshot_transparent) draws it and
// written by ImageIO (mb_png_write_bgra_imageio): the reference a test holds a snapshot's PNG to. 1, or 0.
int mb_render_snapshot_reference(const char *path, int transparent) {
  if (!dev || !last_inst) return 0;
  @autoreleasepool {
    int w, h;
    static const double clear[3] = {0, 0, 0};
    uint8_t *px = read_of(last_inst, last_count, transparent ? clear : last_bg, transparent ? 0 : 1, vw, vh, vscale, 0,
                          &w, &h);
    int ok = mb_png_write_bgra_imageio(px, w, h, path);
    free(px);
    return ok;
  }
}

// Pixels `px` (read_of's, freed here) written to `path` as a snapshot writes them.
int mb_render_snapshot_px(uint8_t *px, int w, int h, const char *path) {
  if (!px) return 0;
  return snapshot_of(px, w, h, path);
}

int mb_render_snapshot(const char *path) {
  int w, h;
  uint8_t *px = read_last(&w, &h);
  return snapshot_of(px, w, h, path);
}

// The same last frame over a transparent ground, for an image used in another composition. Clear RGB to zero with
// alpha so the readback remains premultiplied; the window and video paths continue to clear opaque.
int mb_render_snapshot_transparent(const char *path) {
  int w, h;
  const double clear[3] = {0, 0, 0};
  uint8_t *px = read_of(last_inst, last_count, clear, 0, vw, vh, vscale, 0, &w, &h);
  return snapshot_of(px, w, h, path);
}

// Window `wid`'s last frame as mb_render_snapshot writes it, whichever window is being drawn now (win_render.cpp's
// mb_render_snap_win): a picture of a window beside the one whose frame asks for it.
int mb_render_snap_win(int wid, const char *path) {
  if (wid < 0 || wid >= MB_WINS || !path) return 0;
  MBRenderWin *back = rw;
  rw = &render_wins[wid];
  int ok = last_inst ? mb_render_snapshot(path) : 0;
  rw = back;
  return ok;
}

static id<MTLTexture> off_target;

// The offscreen target as its frames left it (not the last frame drawn again: what drawing only the parts that
// differ made of it, mbui-render's MBUI_DL_FROM), as a PNG.
int mb_render_snapshot_drawn(const char *path) {
  if (!off_target) return 0;
  int w, h;
  uint8_t *px = read_texture(off_target, &w, &h);
  return snapshot_of(px, w, h, path);
}

// Without a window (the bench, src/bench): the renderer with no layer, and
// frames drawn into a texture kept across frames, the size a window's
// drawable would be, as nanoui's hill-climb draws its own (off_target, above);
// whether it holds the frame drawn last (partial redraw: draw_parts).
static int off_ok;

int mb_render_init_offscreen(double w, double h, double scale) {
  mb_render_init(nil);
  if (!dev) return 0;
  // (with every kind's pipeline: what is drawn here is what a window draws once they are made)
  dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
  mb_render_set_size(w, h, scale);
  mb_text_set_scale(scale);
  NSUInteger pw = (NSUInteger)round(w * scale);
  NSUInteger ph = (NSUInteger)round(h * scale);
  if (pw == 0 || ph == 0) return 0;
  off_ok = 0;
  mb_render_adaptive_reset();
  slots_invalidate();
  if (off_target && off_target.width == pw && off_target.height == ph) {
    return 1;
  }
  MTLTextureDescriptor *td = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                   width:pw
                                  height:ph
                               mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModePrivate;
  off_target = mb_new_tex(td);
  return off_target ? 1 : 0;
}

// A benchmark's GPU diagnostics (bench_gpu --replay; gles_render.h gl_bench_diag_take's layout): Metal's frame GPU
// time is mb_render_draw_timed's out[1]; no stage, surface_part or lookahead counts here, so each said unknown (-1),
// [31] 0.
void mb_render_gpu_diag_enable(int32_t every) { (void)every; }

int32_t mb_render_gpu_diag_take(double *out, int32_t cap) {
  if (!out || cap < 32) return 0;
  for (int i = 0; i < 32; i++) out[i] = -1.0;
  out[31] = 0.0;
  return 0;
}

// Draws a frame into the offscreen texture as a window's frame is drawn
// (the ring of buffers, one command buffer), waits for it and times it:
// out[0] the CPU time of uploading and encoding it, out[1] its GPU time
// (the command buffer's timestamps), in ms.
void mb_render_draw_timed(const float *inst, int32_t count, double r, double g, double b, double *out) {
  @autoreleasepool {
    present_drain();
    dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, (int64_t)((uint64_t)(inflight_wait_atlas_ms > 0 ? inflight_wait_atlas_ms : 0) * NSEC_PER_MSEC));
    if (inflight && dispatch_semaphore_wait(inflight, dl) != 0) {
      out[0] = out[1] = 0.0;
      return;
    }
    double t0 = CACurrentMediaTime();
    float *f = next_room(count);
    if (!f) {
      out[0] = out[1] = 0.0;
      if (inflight) dispatch_semaphore_signal(inflight);
      return;
    }
    count = frame_instances(f, inst, count, 1);
    keep_last(count, r, g, b);
    uint64_t ow = atomic_load_explicit(&atlas_overwrite_seq, memory_order_relaxed);
    if (!atlas_flush(UINT64_MAX, 1)) {
      out[0] = out[1] = 0.0;
      dispatch_semaphore_signal(inflight);
      return;
    }
    at_w = vw;
    at_h = vh;
    at_scale = vscale;
    at_texs = nil;
    at_through_n = 0;
    at_win = rw;
    double ad_dt = ad_next_dt(rw);
    uint64_t ad_serial = ++rw->ad_frame_serial;
    id<MTLBuffer> buf = ring_put(last_inst, count, r, g, b, 1.0f);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!buf || !cb || !off_target) {
      at_win = NULL;
      out[0] = out[1] = 0.0;
      dispatch_semaphore_signal(inflight);
      return;
    }
    // (only the parts said to differ, as a window's canvas is drawn: the target is kept across frames too)
    MBDirty said = rw->said;
    rw->said = (MBDirty){0};
    if (rw->shown_atlas_overwrite_seq != ow) {
      said.told = 1;
      said.whole = 1;
      rw->shown_atlas_overwrite_seq = ow;
    }
    int parts_n = draw_parts(cb, off_target, buf, count, r, g, b, 1, off_ok, &said, ad_dt, ad_serial);
    ad_finalize_frame(rw, parts_n < 0, ad_serial);
    ad_rb_finish(cb, nil, rw, ad_serial);
    at_win = NULL;
    off_ok = 1;
    [cb commit];
    double t1 = CACurrentMediaTime();
    [cb waitUntilCompleted];
    out[0] = (t1 - t0) * 1000.0;
    int gpu_bad = (cb.status != MTLCommandBufferStatusCompleted || cb.GPUStartTime <= 0.0);
    double gpu_sec = gpu_bad ? -1.0 : apple_cb_gpu_sec(cb, &gpu_bad);
    out[1] = (!gpu_bad && gpu_sec >= 0.0) ? gpu_sec * 1000.0 : -1.0;
    dispatch_semaphore_signal(inflight);
  }
}

// The GPU's time for the last frame presented that it finished (ms).
double mb_host_gpu_ms(void) { return atomic_load_explicit(&last_gpu, memory_order_relaxed); }

uint64_t mb_host_gpu_total_us(void) { return atomic_load_explicit(&gpu_total_us, memory_order_relaxed); }

int32_t mb_host_frames_dropped(void) { return atomic_load_explicit(&present_dropped, memory_order_relaxed); }

// How window `wid`'s next frame is made (its tick, main thread, before it builds the frame): the display link's frame
// (s; 0 none: not a tick's), the display's top rate (Hz), whether it follows a frame that asked for the next at the
// refresh after it (a motion going on), whether it is paced on purpose (a rate below the display's asked for: never
// jank), whether the tick was a timer standing in for the display's link (macOS 13's MBFallbackDisplayLink).
void mb_render_frame_motion(int wid, double period_s, double top_hz, int follows, int paced, int fallback) {
  if (wid < 0 || wid >= MB_WINS) return;
  MBRenderWin *w = &render_wins[wid];
  w->ps_next_period_s = period_s > 0 && period_s < 1.0 ? period_s : 0;
  w->ps_top_hz = top_hz > 0 ? top_hz : 0;
  w->ps_next_follows = follows != 0;
  w->ps_next_paced = paced != 0;
  w->ps_next_fallback = fallback != 0;
}

// The run's windows and the screens there are (the host, as they change).
void mb_render_said_windows(int windows, int screens) { mb_ps_acc_said(&ps_acc, windows, screens); }

// (@hostapi.present_sample) What settled since the last taken into `out` (28: present_settle.h's MBPresentAcc, the
// first 12 as Android's), put back to none: 1, else 0 (nothing since). No lock: each slot taken by an atomic exchange.
int32_t mb_host_present_sample(double *out) {
  if (!out) return 0;
  return mb_ps_acc_take(&ps_acc, out);
}

// The frames' classes (@hostapi.present_classes, version 1): replaced, busy and resource failed measured here; lateness
// to the screen measured once the display said when it showed a frame (ps_acc's late_total: the frames settled as
// jank, as Android's present_late_total); the device lost not told (-1). Read with no lock: each count only grows.
int32_t mb_host_present_classes(double *out, int32_t n) {
  if (!out || n < 8) return 0;
  int64_t late = atomic_load_explicit(&ps_acc.late_total, memory_order_relaxed);
  out[0] = 1.0;
  out[1] = (double)(1 | 2 | 4 | (late >= 0 ? 16 : 0));
  out[2] = 0.0;
  out[3] = (double)atomic_load_explicit(&present_replaced, memory_order_relaxed);
  out[4] = (double)atomic_load_explicit(&present_busy, memory_order_relaxed);
  out[5] = (double)atomic_load_explicit(&present_resource_failed, memory_order_relaxed);
  out[6] = -1.0;
  out[7] = late >= 0 ? (double)late : -1.0;
  return 1;
}

int32_t mb_host_gpu_sample(double *out) {
  out[0] = mb_host_gpu_ms();
  out[1] = (double)mb_host_frames_dropped();
  out[2] = 2.0;
  return out[0] >= 0.0 ? 1 : 0;
}

int32_t mb_host_layer_supported(void) {
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  return dev != nil ? 1 : 0;
}

static id<MTLTexture> layer_bgra(int32_t layer, int w, int h, BOOL mips) {
  if (!layer_texs) layer_texs = [NSMutableDictionary new];
  NSNumber *key = @(layer);
  id<MTLTexture> tex = layer_texs[key];
  mips = mips && (w > 1 || h > 1);
  if (tex && (int)tex.width == w && (int)tex.height == h && tex.pixelFormat == MTLPixelFormatBGRA8Unorm &&
      (tex.mipmapLevelCount > 1) == mips) return tex;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                              width:w height:h mipmapped:mips];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModePrivate;
  tex = mb_new_tex(td);
  if (tex) layer_texs[key] = tex;
  return tex;
}

#if TARGET_OS_OSX
// Keep the capture pool independent of the displayed texture. The submitter
// retains the pixel buffer until this blit completes on the renderer's queue.
BOOL mb_render_capture_surface(int32_t layer, IOSurfaceRef surface, int w, int h, BOOL mips, void (^done)(BOOL)) {
  if (!surface || layer <= 0 || w <= 0 || h <= 0 || !done || !prepared ||
      dispatch_group_wait(prepared, DISPATCH_TIME_NOW) || !dev || !queue) return NO;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                              width:w height:h mipmapped:NO];
  td.storageMode = [dev supportsFamily:MTLGPUFamilyApple1] ? MTLStorageModeShared : MTLStorageModeManaged;
  td.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> src = [dev newTextureWithDescriptor:td iosurface:surface plane:0];
  if (!src) return NO;
  id<MTLTexture> dst = layer_bgra(layer, w, h, mips);
  if (!dst) return NO;
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
  if (!blit) return NO;
  [blit copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(w, h, 1) toTexture:dst destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(0, 0, 0)];
  if (dst.mipmapLevelCount > 1) [blit generateMipmapsForTexture:dst];
  [blit endEncoding];
  [cb addCompletedHandler:^(id<MTLCommandBuffer> buffer) { done(buffer.status == MTLCommandBufferStatusCompleted); }];
  [cb commit];
  slots_invalidate_layer(layer);
  if (rw) shown_ok = 0;
  return YES;
}
#endif

int32_t mb_host_layer_render(int32_t layer_id, int32_t phys_w, int32_t phys_h, double scale, const float *inst,
                             int32_t count) {
  if (layer_id <= 0 || phys_w <= 0 || phys_h <= 0 || !(scale > 0.0) || count < 0 || (count > 0 && !inst)) return 0;
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev || !queue || !rpipe_off) return 0;
  @autoreleasepool {
    present_drain();
    if (!atlas_flush(UINT64_MAX, 0)) return 0;
    id<MTLTexture> tex = layer_bgra(layer_id, phys_w, phys_h, NO);
    if (!tex) return 0;
    double saved_w = at_w, saved_h = at_h, saved_scale = at_scale;
    NSDictionary<NSNumber *, id> *saved_texs = at_texs;
    int saved_through_n = at_through_n;
    MBRenderWin *saved_win = at_win;
    at_w = (double)phys_w / scale;
    at_h = (double)phys_h / scale;
    at_scale = scale;
    at_texs = nil;
    at_through_n = 0;
    // (a picture of the window's frame shown, at its size and scale: its adaptive glass and bare words as the window's
    // state has them now, read only (encode's ad_dt -1, serial 0); any other layer stateless, a subtree's of the same
    // size too)
    int whole_window = rw && layer_id >= MB_FRAME_SNAP_ID_MIN && layer_id <= MB_FRAME_SNAP_ID_MAX &&
                       fabs((double)phys_w - rw->w * rw->scale) < 1.0 &&
                       fabs((double)phys_h - rw->h * rw->scale) < 1.0 && fabs(scale - rw->scale) < 1e-3;
    at_win = whole_window ? rw : NULL;

    size_t nfloats = (size_t)(count > 0 ? count : 1) * MB_INST;
    float *tmp = malloc(nfloats * sizeof(float));
    if (!tmp) {
      at_w = saved_w;
      at_h = saved_h;
      at_scale = saved_scale;
      at_texs = saved_texs;
      at_through_n = saved_through_n;
      at_win = saved_win;
      return 0;
    }
    if (count > 0) count = frame_instances(tmp, inst, count, 0);
    else memset(tmp, 0, nfloats * sizeof(float));
    if (whole_window) veil_find(rw, tmp, count);

    id<MTLBuffer> buf = mb_new_buf_bytes(tmp, nfloats * sizeof(float), MTLResourceStorageModeShared);
    free(tmp);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!buf || !cb) {
      at_w = saved_w;
      at_h = saved_h;
      at_scale = saved_scale;
      at_texs = saved_texs;
      at_through_n = saved_through_n;
      at_win = saved_win;
      return 0;
    }
    encode(cb, tex, rpipe_off, buf, count, 0.0, 0.0, 0.0, 0.0, NULL, -1.0, 0);
    [cb commit];

    at_w = saved_w;
    at_h = saved_h;
    at_scale = saved_scale;
    at_texs = saved_texs;
    at_through_n = saved_through_n;
    at_win = saved_win;
    slots_invalidate_layer(layer_id);
    if (rw) shown_ok = 0;
  }
  return 1;
}

// What the atlases hold, as a spinner's picture drew it (apple_spin.h): changed whenever a glyph's cell is put again,
// the atlases are reset or given back, so a picture drawn of glyphs or shapes before is drawn anew.
uint64_t mb_render_spin_atlas_epoch(void) {
  return atomic_load_explicit(&atlas_overwrite_seq, memory_order_relaxed) +
         atomic_load_explicit(&spin_atlas_gone, memory_order_relaxed);
}

// Whether `count` instances of `inst` can be drawn into a spinner's picture now (apple_spin.h): every picture's (kind 4)
// texture a decoded image's (not a stream's, a native view's or a layer's), there now, not let go of. 1, else 0: none
// drawn, nor a picture kept of them shown again (the mark showing it, or one found by its hash), the app drawing it till
// it is.
int32_t mb_render_spin_ready(const float *inst, int32_t count) {
  for (int32_t i = 0; i < count; i++) {
    const float *b = inst + (size_t)i * MB_INST;
    if (b[5] != 4.0f) continue;
    int tid = (int)b[20];
    if (tid <= 0 || tid >= MB_STREAM_TEX || !mb_image_texture(tid)) return 0;
  }
  return 1;
}

// A spinner's picture (apple_spin.h, @ui.cycle_spin): `count` instances drawn at `scale` into a `pw` by `ph` texture of
// its own, read back as premultiplied BGRA into `bgra` (pw * ph * 4 bytes, rows from the top), the texture let go of at
// once: none kept on the GPU for it, the compositor turning the picture. As mb_host_layer_render draws a layer (the
// same encode, the same atlas), the window's state untouched. 1, else 0 (nothing written that can be shown).
int32_t mb_render_spin_pixels(const float *inst, int32_t count, int32_t pw, int32_t ph, double scale, uint8_t *bgra) {
  if (!inst || !bgra || count <= 0 || pw <= 0 || ph <= 0 || pw > 1024 || ph > 1024 || !(scale > 0.0)) return 0;
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev || !queue || !rpipe_off) return 0;
  // (a picture's texture not decoded yet or let go of: none drawn, never an empty picture kept for it)
  if (!mb_render_spin_ready(inst, count)) return 0;
  int32_t ok = 0;
  @autoreleasepool {
    present_drain();
    if (!atlas_flush(UINT64_MAX, 0)) return 0;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:(NSUInteger)pw
                                                                               height:(NSUInteger)ph
                                                                            mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> tex = mb_new_tex(td);
    size_t bpr = (size_t)pw * 4u;
    id<MTLBuffer> out = mb_new_buf(bpr * (size_t)ph, MTLResourceStorageModeShared);
    float *tmp = malloc((size_t)count * MB_INST * sizeof(float));
    if (!tex || !out || !tmp) {
      free(tmp);
      return 0;
    }
    double saved_w = at_w, saved_h = at_h, saved_scale = at_scale;
    NSDictionary<NSNumber *, id> *saved_texs = at_texs;
    int saved_through_n = at_through_n;
    MBRenderWin *saved_win = at_win;
    at_w = (double)pw / scale;
    at_h = (double)ph / scale;
    at_scale = scale;
    at_texs = nil;
    at_through_n = 0;
    at_win = NULL;
    int n = frame_instances(tmp, inst, count, 0);
    id<MTLBuffer> buf = mb_new_buf_bytes(tmp, (size_t)(n > 0 ? n : 1) * MB_INST * sizeof(float),
                                         MTLResourceStorageModeShared);
    free(tmp);
    id<MTLCommandBuffer> cb = buf ? [queue commandBuffer] : nil;
    if (cb) {
      encode(cb, tex, rpipe_off, buf, n, 0.0, 0.0, 0.0, 0.0, NULL, -1.0, 0);
      id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
      if (bl) {
        [bl copyFromTexture:tex
                         sourceSlice:0
                         sourceLevel:0
                        sourceOrigin:MTLOriginMake(0, 0, 0)
                          sourceSize:MTLSizeMake((NSUInteger)pw, (NSUInteger)ph, 1)
                            toBuffer:out
                   destinationOffset:0
              destinationBytesPerRow:bpr
            destinationBytesPerImage:bpr * (size_t)ph];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status == MTLCommandBufferStatusCompleted) {
          memcpy(bgra, out.contents, bpr * (size_t)ph);
          ok = 1;
        }
      }
    }
    at_w = saved_w;
    at_h = saved_h;
    at_scale = saved_scale;
    at_texs = saved_texs;
    at_through_n = saved_through_n;
    at_win = saved_win;
    if (rw) shown_ok = 0;
  }
  return ok;
}

static uint8_t mb_half_to_u8(uint16_t h) {
  uint32_t sign = (uint32_t)(h >> 15);
  uint32_t exp = (uint32_t)((h >> 10) & 0x1Fu);
  uint32_t mant = (uint32_t)(h & 0x3FFu);
  if (exp == 0x1Fu) return (mant != 0 || sign) ? 0 : 255;
  if (sign || exp == 0) return 0;
  if (exp >= 15u) return 255;
  float v = ldexpf((float)(1024u + mant), (int)exp - 25);
  int iv = (int)(v * 255.0f + 0.5f);
  return (uint8_t)(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
}

static void (*layer_destroy_hook)(int32_t);

void mb_render_set_layer_destroy_hook(void (*fn)(int32_t)) {
  layer_destroy_hook = fn;
}

int32_t mb_render_layer_upload_bgra(int32_t layer_id, int32_t phys_w, int32_t phys_h, const uint8_t *bgra,
                                    int32_t row_bytes) {
  if (layer_id <= 0 || phys_w <= 0 || phys_h <= 0 || phys_w > 8192 || phys_h > 8192 || !bgra || row_bytes < phys_w * 4)
    return 0;
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev || !queue) return 0;
  @autoreleasepool {
    present_drain();
    id<MTLTexture> tex = layer_bgra(layer_id, phys_w, phys_h, NO);
    if (!tex) return 0;
    size_t dst_bpr = (size_t)phys_w * 4u;
    size_t total_bytes = dst_bpr * (size_t)phys_h;
    id<MTLBuffer> staging = nil;
    if ((size_t)row_bytes == dst_bpr) {
      staging = mb_new_buf_bytes(bgra, total_bytes, MTLResourceStorageModeShared);
    } else {
      staging = mb_new_buf(total_bytes, MTLResourceStorageModeShared);
      if (staging) {
        uint8_t *dst = (uint8_t *)staging.contents;
        for (int32_t y = 0; y < phys_h; y++) {
          memcpy(dst + (size_t)y * dst_bpr, bgra + (size_t)y * (size_t)row_bytes, dst_bpr);
        }
      }
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!staging || !cb) return 0;
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    if (!bl) return 0;
    [bl copyFromBuffer:staging
             sourceOffset:0
        sourceBytesPerRow:dst_bpr
      sourceBytesPerImage:total_bytes
               sourceSize:MTLSizeMake((NSUInteger)phys_w, (NSUInteger)phys_h, 1)
                toTexture:tex
         destinationSlice:0
         destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
    [bl endEncoding];
    [cb commit];
    slots_invalidate_layer(layer_id);
    if (rw) shown_ok = 0;
  }
  return 1;
}

void mb_host_layer_destroy(int32_t layer_id) {
  if (layer_id <= 0) return;
  if (layer_destroy_hook) layer_destroy_hook(layer_id);
  if (!layer_texs) return;
  present_drain();
  [layer_texs removeObjectForKey:@(layer_id)];
  slots_invalidate_layer(layer_id);
  if (rw) shown_ok = 0;
}

int32_t mb_host_layer_read_rgba(int32_t layer_id, uint8_t *out, int32_t max_len) {
  if (layer_id <= 0 || !out || max_len <= 0) return 0;
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev || !queue || !layer_texs) return 0;
  int32_t written = 0;
  @autoreleasepool {
    present_drain();
    id<MTLTexture> src = layer_texs[@(layer_id)];
    if (!src) return 0;
    int w = (int)src.width;
    int h = (int)src.height;
    if (w <= 0 || h <= 0) return 0;
    if ((size_t)w > (size_t)INT32_MAX / 4u / (size_t)h) return 0;
    size_t need = (size_t)w * (size_t)h * 4u;
    if ((size_t)max_len < need) return 0;

    MTLPixelFormat fmt = src.pixelFormat;
    int is_f16 = (fmt == MTLPixelFormatRGBA16Float);
    int is_bgra = (fmt == MTLPixelFormatBGRA8Unorm);
    int is_rgba = (fmt == MTLPixelFormatRGBA8Unorm);
    if (!is_f16 && !is_bgra && !is_rgba) return 0;

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                  width:(NSUInteger)w
                                                                                 height:(NSUInteger)h
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
#if TARGET_OS_OSX
    td.storageMode = [dev supportsFamily:MTLGPUFamilyApple1] ? MTLStorageModeShared : MTLStorageModeManaged;
#else
    td.storageMode = MTLStorageModeShared;
#endif
    id<MTLTexture> staging = mb_new_tex(td);
    if (!staging) return 0;

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) return 0;
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:src
              sourceSlice:0
              sourceLevel:0
             sourceOrigin:MTLOriginMake(0, 0, 0)
               sourceSize:MTLSizeMake((NSUInteger)w, (NSUInteger)h, 1)
                toTexture:staging
         destinationSlice:0
         destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
#if TARGET_OS_OSX
    if (staging.storageMode == MTLStorageModeManaged) {
      [bl synchronizeResource:staging];
    }
#endif
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status == MTLCommandBufferStatusError) return 0;

    if (is_f16) {
      size_t bpr = (size_t)w * 8u;
      uint16_t *tmp = (uint16_t *)malloc(bpr * (size_t)h);
      if (!tmp) return 0;
      [staging getBytes:tmp bytesPerRow:bpr fromRegion:MTLRegionMake2D(0, 0, (NSUInteger)w, (NSUInteger)h) mipmapLevel:0];
      for (size_t i = 0; i < need; i++) out[i] = mb_half_to_u8(tmp[i]);
      free(tmp);
    } else if (is_bgra) {
      size_t bpr = (size_t)w * 4u;
      uint8_t *tmp = (uint8_t *)malloc(need);
      if (!tmp) return 0;
      [staging getBytes:tmp bytesPerRow:bpr fromRegion:MTLRegionMake2D(0, 0, (NSUInteger)w, (NSUInteger)h) mipmapLevel:0];
      for (size_t i = 0; i < need; i += 4u) {
        out[i + 0] = tmp[i + 2];
        out[i + 1] = tmp[i + 1];
        out[i + 2] = tmp[i + 0];
        out[i + 3] = tmp[i + 3];
      }
      free(tmp);
    } else {
      [staging getBytes:out bytesPerRow:(size_t)w * 4u fromRegion:MTLRegionMake2D(0, 0, (NSUInteger)w, (NSUInteger)h) mipmapLevel:0];
    }
    written = (int32_t)need;
  }
  return written;
}

static id<MTLRenderPipelineState> custom_shader_pipe(MBCustomShader *sh, MTLPixelFormat fmt) {
  MTLRenderPipelineDescriptor *pd = [MTLRenderPipelineDescriptor new];
  pd.vertexFunction = sh->vert;
  pd.fragmentFunction = sh->frag;
  pd.colorAttachments[0].pixelFormat = fmt;
  pd.colorAttachments[0].blendingEnabled = NO;
  NSError *err = nil;
  id<MTLRenderPipelineState> p = [dev newRenderPipelineStateWithDescriptor:pd error:&err];
  if (!p) NSLog(@"custom shader pipeline: %@", err);
  return p;
}

int32_t mb_host_shader_create(int32_t shader_id, const char *msl, const char *glsl, const char *hlsl) {
  (void)glsl;
  (void)hlsl;
  if (shader_id <= 0 || !msl || !msl[0]) return 0;
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev) return 0;
  @autoreleasepool {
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
        @"  constant float4 *_u;\n"
        @"  texture2d<float> _t0;\n"
        @"  texture2d<float> _t1;\n"
        @"  texture2d<float> _t2;\n"
        @"  texture2d<float> _t3;\n"
        @"  sampler _s, _s_lod;\n"
        @"  float4 invar_u(int i) { return _u[clamp(i, 0, 15)]; }\n"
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
        @"  _InvarCtx _ctx { _iu.res.xy, _iu.u, _t0, _t1, _t2, _t3, _s, _s_lod };\n"
        @"  return _ctx.invar_frag(pos.xy / _iu.res.xy);\n"
        @"}\n";
    NSString *body = [NSString stringWithUTF8String:msl];
    if (!body) return 0;
    NSString *src = [NSString stringWithFormat:@"%@%@%@", kPrefix, body, kSuffix];
    NSError *err = nil;
    id<MTLLibrary> lib = [dev newLibraryWithSource:src options:nil error:&err];
    if (!lib) {
      NSLog(@"custom shader compile failed (id=%d): %@", shader_id, err);
      return 0;
    }
    id<MTLFunction> vf = [lib newFunctionWithName:@"_invar_vs"];
    id<MTLFunction> ff = [lib newFunctionWithName:@"_invar_fs"];
    if (!vf || !ff) return 0;
    MBCustomShader *sh = [MBCustomShader new];
    sh->vert = vf;
    sh->frag = ff;
    sh->pipe_u8 = custom_shader_pipe(sh, MTLPixelFormatBGRA8Unorm);
    if (!sh->pipe_u8) return 0;
    if (!custom_shaders) custom_shaders = [NSMutableDictionary new];
    present_drain();
    custom_shaders[@(shader_id)] = sh;
  }
  return 1;
}

void mb_host_shader_destroy(int32_t shader_id) {
  if (shader_id <= 0 || !custom_shaders) return;
  present_drain();
  [custom_shaders removeObjectForKey:@(shader_id)];
}

int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t phys_w, int32_t phys_h,
                           const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                           int32_t flags) {
  if (shader_id <= 0 || target_layer_id <= 0 || phys_w <= 0 || phys_h <= 0) return 0;
  if (n_uniforms < 0 || (n_uniforms > 0 && !uniforms)) return 0;
  if (n_tex < 0 || (n_tex > 0 && !tex_ids)) return 0;
  int32_t nt = n_tex > 4 ? 4 : n_tex;
  int32_t target_tid = MB_LAYER_TEX + target_layer_id;
  for (int32_t i = 0; i < nt; i++) {
    if (tex_ids[i] == target_tid) return 0;
  }
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev || !queue || !custom_shaders) return 0;
  @autoreleasepool {
    MBCustomShader *sh = custom_shaders[@(shader_id)];
    if (!sh) return 0;
    int want_f16 = (flags & 1) != 0;
    MTLPixelFormat fmt = want_f16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
    id<MTLRenderPipelineState> pipe = want_f16 ? sh->pipe_f16 : sh->pipe_u8;
    if (!pipe && want_f16) {
      sh->pipe_f16 = custom_shader_pipe(sh, MTLPixelFormatRGBA16Float);
      pipe = sh->pipe_f16;
    }
    if (!pipe) return 0;

    present_drain();
    if (!layer_texs) layer_texs = [NSMutableDictionary new];
    NSNumber *key = @(target_layer_id);
    id<MTLTexture> dst = layer_texs[key];
    BOOL mips = (flags & 2) && (phys_w > 1 || phys_h > 1);
    if (!dst || (int)dst.width != phys_w || (int)dst.height != phys_h || dst.pixelFormat != fmt ||
        (dst.mipmapLevelCount > 1) != mips) {
      MTLTextureDescriptor *td = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:fmt
                                       width:(NSUInteger)phys_w
                                      height:(NSUInteger)phys_h
                                   mipmapped:mips];
      td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
      td.storageMode = MTLStorageModePrivate;
      dst = mb_new_tex(td);
      if (!dst) return 0;
      layer_texs[key] = dst;
    }

    float ubuf[4 + 64];
    memset(ubuf, 0, sizeof ubuf);
    ubuf[0] = (float)phys_w;
    ubuf[1] = (float)phys_h;
    int32_t nu = n_uniforms > 64 ? 64 : n_uniforms;
    for (int32_t i = 0; i < nu; i++) ubuf[4 + i] = (float)uniforms[i];

    id<MTLTexture> in_tex[4] = {stand_tex, stand_tex, stand_tex, stand_tex};
    for (int32_t i = 0; i < nt; i++) {
      int32_t tid = tex_ids[i];
      if (tid <= 0) continue;
      id<MTLTexture> t = tid > MB_LAYER_TEX ? layer_tex_of(tid - MB_LAYER_TEX)
                       : tid > MB_STREAM_TEX ? mb_stream_texture(tid - MB_STREAM_TEX)
                       : mb_image_texture(tid);
      if (t) in_tex[i] = t;
    }

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = dst;
    rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) return 0;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setViewport:(MTLViewport){0.0, 0.0, (double)phys_w, (double)phys_h, 0.0, 1.0}];
    [enc setRenderPipelineState:pipe];
    [enc setFragmentBytes:ubuf length:sizeof ubuf atIndex:0];
    for (int i = 0; i < 4; i++) {
      [enc setFragmentTexture:in_tex[i] atIndex:(NSUInteger)i];
    }
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    if (mips) {
      id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
      if (!blit) return 0;
      [blit generateMipmapsForTexture:dst];
      [blit endEncoding];
    }
    [cb commit];
    slots_invalidate_layer(target_layer_id);
    if (rw) shown_ok = 0;
  }
  return 1;
}

static id<MTLRenderPipelineState> apple_mesh_pipes[7];
static int apple_mesh_ready = 0;

static int apple_mesh_ensure_pipes(void) {
  if (apple_mesh_ready) return 1;
  if (!dev) return 0;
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
    return 0;
  }
  id<MTLFunction> vf = [lib newFunctionWithName:@"_invar_mesh_vs"];
  id<MTLFunction> ff = [lib newFunctionWithName:@"_invar_mesh_fs"];
  if (!vf || !ff) return 0;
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
      return 0;
    }
  }
  apple_mesh_ready = 1;
  return 1;
}

static int apple_mesh_f32_exact_int(float f, int32_t *out) {
  if (!(f == f) || f < -16777216.0f || f > 16777216.0f) return 0;
  int32_t v = (int32_t)f;
  if ((float)v != f) return 0;
  *out = v;
  return 1;
}

int32_t mb_host_mesh_draw_batch(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t clear,
                                const float *verts, int32_t n_verts,
                                const int32_t *indices, int32_t n_indices,
                                const float *cmds, int32_t n_cmds) {
  if (target_layer_id <= 0 || phys_w <= 0 || phys_h <= 0) return 0;
  if (n_verts < 0 || n_indices < 0 || n_cmds < 0) return 0;
  if (n_verts > 0 && !verts) return 0;
  if (n_indices > 0 && !indices) return 0;
  if (n_cmds > 0 && !cmds) return 0;
  int32_t target_tid = MB_LAYER_TEX + target_layer_id;
  for (int32_t i = 0; i < n_cmds; i++) {
    const float *c = cmds + (size_t)i * 24;
    int32_t io = 0, ic = 0, bv = 0, t0 = 0, t1 = 0, bm = 0, sm = 0;
    if (!apple_mesh_f32_exact_int(c[0], &io) || !apple_mesh_f32_exact_int(c[1], &ic) ||
        !apple_mesh_f32_exact_int(c[2], &bv) || !apple_mesh_f32_exact_int(c[3], &t0) ||
        !apple_mesh_f32_exact_int(c[4], &t1) || !apple_mesh_f32_exact_int(c[5], &bm) ||
        !apple_mesh_f32_exact_int(c[6], &sm)) return 0;
    if (t0 == target_tid || t1 == target_tid) return 0;
    if (bm < 0 || bm > 6 || sm < 0 || sm > 2) return 0;
    if (ic < 3 || io < 0 || ic > n_indices - io || bv < 0 || bv >= n_verts) return 0;
    int32_t max_rel = n_verts - bv;
    for (int32_t k = 0; k < ic; k++) {
      int32_t idx = indices[io + k];
      if (idx < 0 || idx >= max_rel) return 0;
    }
  }
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev || !queue) return 0;
  @autoreleasepool {
    if (!apple_mesh_ensure_pipes()) return 0;
    present_drain();
    if (!layer_texs) layer_texs = [NSMutableDictionary new];
    NSNumber *key = @(target_layer_id);
    id<MTLTexture> dst = layer_texs[key];
    if (dst && dst.pixelFormat != MTLPixelFormatBGRA8Unorm) return 0;
    BOOL fresh = NO;
    if (!dst || (int)dst.width != phys_w || (int)dst.height != phys_h) {
      fresh = YES;
      MTLTextureDescriptor *td = [MTLTextureDescriptor
          texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                       width:(NSUInteger)phys_w
                                      height:(NSUInteger)phys_h
                                   mipmapped:NO];
      td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
      td.storageMode = MTLStorageModePrivate;
      dst = mb_new_tex(td);
      if (!dst) return 0;
      layer_texs[key] = dst;
    }

    id<MTLBuffer> vbuf = nil;
    id<MTLBuffer> ibuf = nil;
    if (n_cmds > 0 && n_verts > 0 && n_indices > 0) {
      vbuf = [dev newBufferWithBytes:verts
                              length:(NSUInteger)n_verts * 4 * sizeof(float)
                             options:MTLResourceStorageModeShared];
      ibuf = [dev newBufferWithBytes:indices
                              length:(NSUInteger)n_indices * sizeof(int32_t)
                             options:MTLResourceStorageModeShared];
      if (!vbuf || !ibuf) return 0;
    }

    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = dst;
    rp.colorAttachments[0].loadAction = (clear || fresh) ? MTLLoadActionClear : MTLLoadActionLoad;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 0.0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) return 0;
    id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
    [enc setViewport:(MTLViewport){0.0, 0.0, (double)phys_w, (double)phys_h, 0.0, 1.0}];
    [enc setCullMode:MTLCullModeNone];
    if (vbuf && ibuf) {
      [enc setVertexBuffer:vbuf offset:0 atIndex:0];
      int cur_bm = -1;
      for (int32_t i = 0; i < n_cmds; i++) {
        const float *c = cmds + (size_t)i * 24;
        int32_t io = (int32_t)c[0];
        int32_t ic = (int32_t)c[1];
        int32_t bv = (int32_t)c[2];
        if (ic < 3 || io < 0 || io + ic > n_indices || bv < 0 || bv >= n_verts) continue;
        int32_t t0 = (int32_t)c[3];
        int32_t t1 = (int32_t)c[4];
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
        id<MTLTexture> tex0 = stand_tex;
        if (t0 > 0) {
          id<MTLTexture> t = t0 > MB_LAYER_TEX ? layer_tex_of(t0 - MB_LAYER_TEX)
                           : t0 > MB_STREAM_TEX ? mb_stream_texture(t0 - MB_STREAM_TEX)
                           : mb_image_texture(t0);
          if (t) tex0 = t;
        }
        id<MTLTexture> tex1 = stand_tex;
        if (t1 > 0) {
          id<MTLTexture> t = t1 > MB_LAYER_TEX ? layer_tex_of(t1 - MB_LAYER_TEX)
                           : t1 > MB_STREAM_TEX ? mb_stream_texture(t1 - MB_STREAM_TEX)
                           : mb_image_texture(t1);
          if (t) tex1 = t;
        }
        [enc setFragmentTexture:tex0 atIndex:0];
        [enc setFragmentTexture:tex1 atIndex:1];
        [enc drawIndexedPrimitives:MTLPrimitiveTypeTriangle
                        indexCount:(NSUInteger)ic
                         indexType:MTLIndexTypeUInt32
                       indexBuffer:ibuf
                 indexBufferOffset:(NSUInteger)io * sizeof(int32_t)
                     instanceCount:1
                        baseVertex:(NSInteger)bv
                      baseInstance:0];
      }
    }
    [enc endEncoding];
    [cb commit];
    slots_invalidate_layer(target_layer_id);
    if (rw) shown_ok = 0;
  }
  return 1;
}

// ---- the glyph atlases' pages (atlas_pages.h) ----
int mb_atlas_pages_said;
void mb_render_set_atlas_max_pages(int n) { mb_atlas_pages_said = n > 0 ? n : 0; }

// how many pages each atlas has for what is put and drawn from now on (the main thread's: what the ops kept say)
static int atlas_pages_n[2] = {1, 1};

int32_t mb_host_atlas_pages_most(int32_t colour) {
  // (Metal's arrays take 2048 layers)
  int n = colour ? mb_atlas_pages_cap(MB_ATLAS_COLOR_SIDE, 4, 2048) : mb_atlas_pages_cap(MB_ATLAS_SIDE, 1, 2048);
  int fail = atomic_load(&atlas_fail_most[colour ? 1 : 0]);
  return fail > 0 && fail < n ? fail : n;
}

// (the main thread's, as the generation is read: apple_text.m) how many times pages failed to be made since it was
// first read, the pages said of each atlas put back to those its texture has
static int atlas_lost_seen, atlas_lost_bumps;
int32_t mb_render_atlas_lost_bumps(void) {
  int lost = atomic_load(&atlas_lost);
  if (lost != atlas_lost_seen) {
    atlas_lost_seen = lost;
    atlas_pages_n[0] = atomic_load(&atlas_held[0]);
    atlas_pages_n[1] = atomic_load(&atlas_held[1]);
    atlas_lost_bumps++;
  }
  // (and each time the atlases were given back: atlas_give_back)
  return atlas_lost_bumps + atlas_trims;
}

int32_t mb_host_atlas_pages_now(int32_t colour) { return atlas_pages_n[colour ? 1 : 0]; }

int32_t mb_host_atlas_initial_size(int32_t colour) {
  return atlas_initial_side(colour ? MB_ATLAS_COLOR_SIDE : MB_ATLAS_SIDE, 1);
}

// How many pages each atlas's texture has, once the queue has done what it holds (for tests).
int32_t mb_render_atlas_pages_held(int32_t colour) {
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  __block int32_t n = 0;
  void (^look)(void) = ^{
    id<MTLTexture> t = colour ? catlas : atlas;
    n = t ? (int32_t)t.arrayLength : 0;
  };
  if (present_q) dispatch_sync(present_q, look);
  else look();
  return n;
}

// The PAGES ops kept done on the queue though no frame is to be drawn (one given back as the app rests): what it holds
// first, as any frame's.
static void atlas_ops_kick(void) {
  os_unfair_lock_lock(&present_mu);
  int owed = atlas_ops_owed;
  uint64_t upto = atlas_seq;
  os_unfair_lock_unlock(&present_mu);
  if (owed > 0 && present_q) dispatch_async(present_q, ^{
    @autoreleasepool {
      atlas_flush(upto, 0);
    }
  });
}

// A texture `side` texels square (the full side where more than a page), queued before the uploads that need it. Its
// page count may stay the same.
static int atlas_resize_side(int c, int n, int side) {
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev) return 0;
  id<MTLTexture> t = atlas_texture(c, side, n);
  if (!t) return 0;
  int fewer = n < atlas_pages_n[c];
  os_unfair_lock_lock(&present_mu);
  if (!atlas_put_room()) {
    os_unfair_lock_unlock(&present_mu);
    return 0;
  }
  if (fewer) {
    atlas_occ_drop_from(c, n);
    atomic_fetch_add_explicit(&atlas_overwrite_seq, 1, memory_order_relaxed);
  }
  atlas_puts[atlas_puts_n++] = (AtlasPut){++atlas_seq, c, 0, 0, 0, 0, NULL, n, (void *)CFBridgingRetain(t), fewer};
  atlas_ops_owed++;
  os_unfair_lock_unlock(&present_mu);
#if TARGET_OS_OSX
  atlas_side_now[c] = side;
  // (glyphs refused may still reach past a side not yet full: omit_refused keeps emptying those)
  if (side >= atlas_occ_side(c)) atlas_refused &= ~(1u << c);
  atlas_blocked &= ~(1u << c);
#endif
  atlas_pages_n[c] = n;
  if (fewer) atlas_ops_kick();
  return 1;
}

// A full-size texture of `n` pages.
static int atlas_resize(int c, int n) { return atlas_resize_side(c, n, atlas_occ_side(c)); }

int32_t mb_host_atlas_pages(int32_t colour, int32_t n) {
  int c = colour ? 1 : 0;
  if (n == atlas_pages_n[c]) return 1;
  if (n < 1 || n > mb_host_atlas_pages_most(colour)) return 0;
  return atlas_resize(c, n);
}
