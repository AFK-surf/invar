#import "apple.h"
#include "offscreen_gamut_api.h"
#import "apple_stream_view.h"
#include "invar_env.h"
#if TARGET_OS_IOS
// (iOS draws a slide's frames alone, the app asleep: its drive kept here, below; ios_app.m's mb_host_ways_here)
#define MB_DRIVE_HOST
#endif
#include "groups.h"
#include "frame_snap_ids.h"
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include "present_settle.h"
#include "gpu3d_exec.h"
// Bounded timeouts (ms) for `inflight` semaphore waits so a wedged or saturated GPU never
// deadlocks `present_q` or triggers iOS SpringBoard Watchdog (`0x8badf00d`) on the main thread.
// Native tests define `MB_RENDER_TEST_HOOKS` to override timeouts/backoff and inject Metal OOM.
#ifdef MB_RENDER_TEST_HOOKS
#include <os/lock.h>
static int inflight_wait_frame_ms = 500;
static int inflight_wait_tx_ms = 150;
static int inflight_wait_drain_ms = 500;
static int inflight_wait_atlas_ms = 1500;
static int gpu_backoff_base_ms = 50;
static int gpu_backoff_max_ms = 1000;
static double tx_rest_s = 0.1;
static int tx_drawable_wait_ms = 50;
static atomic_int mb_test_fail_alloc;
// (command buffers that complete taken as failed, as a GPU error leaves them: counted down)
static atomic_int mb_test_cb_fail;
// (canvas command buffers that complete taken as failed before join: counted down)
static atomic_int mb_test_ccb_fail;
// (frames given no drawable, as nextDrawable's 1 s timeout leaves one on a loaded machine: counted down)
static atomic_int mb_test_no_drawable;
// (why each frame was asked again since `mb_test_why_n` was last 0, a line each: a test that finds one it did not expect
// prints them)
static os_unfair_lock mb_test_why_mu = OS_UNFAIR_LOCK_INIT;
static char mb_test_why[2048];
static int mb_test_why_n;
#define MB_TEST_WHY(...)                                                                                      \
  do {                                                                                                        \
    os_unfair_lock_lock(&mb_test_why_mu);                                                                     \
    int room = (int)sizeof mb_test_why - mb_test_why_n;                                                       \
    int put = snprintf(mb_test_why + mb_test_why_n, (size_t)room, __VA_ARGS__);                               \
    if (put > 0) mb_test_why_n += put < room ? put : room - 1;                                                \
    os_unfair_lock_unlock(&mb_test_why_mu);                                                                   \
  } while (0)
// (3D passes that complete taken as failed: counted down)
static atomic_int mb_test_gpu3d_fail;
// (3D passes committed and not over: the GPU done with each, and its failure, if it failed, told on the main thread)
static atomic_int mb_test_gpu3d_on_way;
// (layer pictures copied for frames made before a write: layer_keep_for_frames)
static int mb_test_layer_copies;
// (told on the queue as a frame is drawn: its textures read by commands not committed yet, or about to ask for its
// drawable)
enum { MB_TEST_READING, MB_TEST_DRAWABLE };
typedef void (*draw_gate_fn)(int at);
static _Atomic(draw_gate_fn) mb_test_draw_gate;
#define MB_TEST_AT(at)                                                       \
  do {                                                                       \
    draw_gate_fn gate = atomic_load_explicit(&mb_test_draw_gate, memory_order_acquire); \
    if (gate) gate(at);                                                      \
  } while (0)
// (a frame's completed handler held once it found its window in its slot, before it records the frame's outcome there,
// `done` 0; told again with `done` 1 once recorded where the call before returned 1)
// (published atomically: installed and cleared on the main thread, read on Metal's)
typedef int (*cb_gate_fn)(int wid, int done);
static _Atomic(cb_gate_fn) cb_record_test_gate;
// (optional hook invoked when a canvas command buffer completes; returning 1 defers calling `finish_ccb` until later)
typedef int (*ccb_defer_fn)(int wid, void (^finish_ccb)(void));
static _Atomic(ccb_defer_fn) mb_test_ccb_defer;
// (optional hook invoked after the paired presentation command buffer records its own completion into `MBFrameJoin`)
typedef void (*pcb_arrived_fn)(int wid);
static _Atomic(pcb_arrived_fn) mb_test_pcb_arrived;
// (optional hook replacing `[layer nextDrawable]` on `tx_drawable_q` for deterministic timeout/late-drop tests)
typedef id<CAMetalDrawable> (*tx_next_drawable_fn)(CAMetalLayer *layer, int wid);
typedef void (*tx_worker_start_fn)(int wid);
typedef void (*tx_after_dispatch_fn)(int wid);
typedef uint64_t (*tx_now_ns_fn)(void);
typedef void (*tx_present_hook_fn)(CAMetalLayer *layer, int wid);
static _Atomic(tx_next_drawable_fn) mb_test_tx_next_drawable;
static _Atomic(tx_worker_start_fn) mb_test_tx_worker_start;
static _Atomic(tx_after_dispatch_fn) mb_test_tx_after_dispatch;
static _Atomic(tx_now_ns_fn) mb_test_tx_now_ns;
static _Atomic(tx_present_hook_fn) mb_test_tx_present;
static atomic_int mb_test_drawable_calls;
static atomic_int mb_test_tx_late_dropped;
static atomic_int mb_test_pcb_nil;
#else
#define MB_TEST_AT(at) ((void)0)
#define MB_TEST_WHY(...) ((void)0)
static const int inflight_wait_frame_ms = 500;
static const int inflight_wait_tx_ms = 150;
static const int inflight_wait_drain_ms = 500;
static const int inflight_wait_atlas_ms = 1500;
static const int gpu_backoff_base_ms = 50;
static const int gpu_backoff_max_ms = 1000;
// (for how long after a frame of the main thread's transaction the next go with it too: mb_render_present_frame)
static const double tx_rest_s = 0.1;
// (bounded main-thread wait for a transaction frame's `nextDrawable` and `present_drain` before dropping the frame so
// a compositor holding drawables cannot stall the main thread for CAMetalLayer's 1 s timeout)
static const int tx_drawable_wait_ms = 50;
#endif

// Each occupied slot owns one retain (or NULL for a texture not decoded yet). Moving slots
// transfers ownership without touching the objects. A frame never moves after publication.
typedef struct {
  int key;
  int8_t gamut_p3;
  // (a layer's: which write its picture is of, layer_written)
  uint64_t rev;
  CFTypeRef value;
} MBTexEntry;

typedef struct {
  MBTexEntry inline_entries[8], *heap;
  size_t n, capacity;
} MBFrameTexTable;

#define MB_FRAME_TEX_TABLE 1
#import "apple_metal_core.h"

static id<MTLCommandQueue> queue;
// offscreen physical-pixel tile layers (MB_LAYER_TEX + id)
static MBFrameTexTable layer_texs;
static const mb_gpu3d_host_api *gpu3d_api;
static mb_gpu3d_exec gpu3d_exec;
// The 3D passes drawn into a layer, for telling the app of those the GPU fails (gpu3d_pass_lost). The main thread's.
@interface MBPassLayer : NSObject {
 @public
  // how many so far, and up to which of them a failure is nothing new: drawn over whole since, or told of already
  uint64_t passes, settled;
  // failed with the app in the background: told as it is back
  int owed;
}
@end
@implementation MBPassLayer
@end
// By the layer's id. Emptied as every 3D resource is let go of (mb_host_gpu3d_reset, another API): a pass before is
// nothing to the app.
static NSMutableDictionary<NSNumber *, MBPassLayer *> *pass_layers;
static void gpu3d_batch_flush(void);
static dispatch_semaphore_t gpu3d_slots;
static int gpu3d_timing_on;
static double gpu3d_last_cpu_ms;
static double gpu3d_last_gpu_ms;
// Destroy still invalidates slots after the last live layer has been removed.
static int layer_table_used;
static MBFrameTexTable custom_shaders;

static const MBTexEntry *tex_find(const MBFrameTexTable *t, int key) {
  const MBTexEntry *entries = t->heap ?: t->inline_entries;
  for (size_t i = 0; i < t->n; i++)
    if (entries[i].key == key) return &entries[i];
  return NULL;
}

static id tex_get(const MBFrameTexTable *t, int key) {
  const MBTexEntry *e = tex_find(t, key);
  return e ? (__bridge id)e->value : nil;
}

static int tex_append_gamut(MBFrameTexTable *t, int key, id value, int8_t gamut_p3) {
  size_t cap = t->heap ? t->capacity : sizeof t->inline_entries / sizeof t->inline_entries[0];
  if (t->n == cap) {
    if (cap > SIZE_MAX / 2 / sizeof(MBTexEntry)) return 0;
    int was_inline = !t->heap;
    MBTexEntry *grown = realloc(t->heap, 2 * cap * sizeof *grown);
    if (!grown) return 0;
    if (was_inline) memcpy(grown, t->inline_entries, sizeof t->inline_entries);
    t->heap = grown;
    t->capacity = 2 * cap;
  }
  MBTexEntry *entries = t->heap ?: t->inline_entries;
  entries[t->n++] = (MBTexEntry){.key = key, .gamut_p3 = gamut_p3, .value = CFBridgingRetain(value)};
  return 1;
}

static int tex_append(MBFrameTexTable *t, int key, id value) {
  return tex_append_gamut(t, key, value, 0);
}

// Live tables only. A nil write removes the slot, unlike a missing texture in a snapshot.
static int tex_set(MBFrameTexTable *t, int key, id value) {
  MBTexEntry *entries = t->heap ?: t->inline_entries;
  for (size_t i = 0; i < t->n; i++) {
    if (entries[i].key != key) continue;
    CFTypeRef old = entries[i].value;
    if (value) entries[i].value = CFBridgingRetain(value);
    else {
      entries[i] = entries[--t->n];
      if (!t->n && t->heap) {
        free(t->heap);
        t->heap = NULL;
        t->capacity = 0;
      }
    }
    if (old) CFRelease(old);
    return 1;
  }
  return !value || tex_append(t, key, value);
}

static id<MTLBuffer> bufs[3];
static size_t buf_cap[3];
static int buf_i;
static dispatch_semaphore_t inflight;
// Count of permits currently acquired by draw_frame() and not yet returned via dispatch_semaphore_signal(inflight).
// Incremented after acquire succeeds; decremented strictly AFTER dispatch_semaphore_signal so observing 0 guarantees
// all permits are already back in `inflight` without calling dispatch_semaphore_wait from the main thread.
static atomic_int inflight_out;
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

// A frame's textures: still to be drawn from; drawn from already, its canvas committed, unless its drawable is of another
// size than the canvas and it is drawn again; so too, and one of them written over since: it cannot be drawn again.
enum { MB_TEXS_NEEDED, MB_TEXS_DRAWN, MB_TEXS_GONE };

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
  int tw, th, glass, has_veil, lat, clear, gamut_p3;
  uint32_t scan_flags;
  // (a settle step's frame, mb_render_adaptive_step's: the last frame drawn again for glass easing out, never one the
  // app built, so one that takes its place before it is drawn is no frame dropped)
  int is_settle;
  // (under present_mu, of the frame drawn now: MB_TEXS_*, how its textures stand)
  int texs_state;
  MBDirty parts;
  int through_n;
  float through_tid[MB_THROUGH];
  uint64_t atlas_seq;
  MBFrameTexTable texs;
  // (how it was made, for what the screen does with it: present_settle.h. When it was handed over (the earliest of the
  // frames it took the place of), the display link's frame and the display's top rate as it was made, whether it
  // followed a frame that asked for the next (a motion going on), was paced on purpose, came from a timer standing in
  // for the display's link, came after frames let go as showing nothing new, and its window's continuity)
  double handed_at, period_s, top_hz;
  // till when none of its window's was to be seen as it was made, s; 0: it is as soon as it is drawn (mb_render_hold)
  double held_till;
  MBFrameLink link;
  int requested, following, paced, fallback, after_quiet, replaced;
  int64_t ps_gen;
  // (the host's receipt this frame tells once it is presented, and its window's forget epoch as it was made: 0, none.
  // Its own, never one of a frame it takes the place of: mb_render_present_receipt)
  uint64_t receipt;
  unsigned receipt_fep;
}
@end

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
int mb_render_wid(void) { return (int)(rw - render_wins); }

// A layer's pixels changed: no window's next frame is the one it shows, whatever its numbers. Windows share the layers,
// and the one that wrote need not be the only one showing it.
static void shown_forget_all(void) {
  for (int i = 0; i < MB_WINS; i++) render_wins[i].win_shown_ok = 0;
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
int mb_render_clear_of(int wid) { return wid >= 0 && wid < MB_WINS && render_wins[wid].clear; }

// How long after a frame is begun its canvas is on time on a busy Mac too, s. Of those that were to be seen 25 ms after it
// most came a refresh late there, of those 40 ms after it none.
#define FRAME_READY_S 0.035

double mb_render_hold(int wid, double at) {
  MBRenderWin *w = wid >= 0 && wid < MB_WINS ? &render_wins[wid] : NULL;
  if (!w || !w->layer || w->layer.presentsWithTransaction) return 0;
  double refresh = 1 / (w->ps_top_hz > 0 ? w->ps_top_hz : 60), late = CACurrentMediaTime() + FRAME_READY_S - at;
  if (late > 0) at += ceil(late / refresh) * refresh;
  return w->held_till = fmax(w->held_till, at);
}

double mb_render_held_till(int wid) {
  MBRenderWin *w = wid >= 0 && wid < MB_WINS ? &render_wins[wid] : NULL;
  return w && w->held_till > CACurrentMediaTime() && !w->layer.presentsWithTransaction ? w->held_till : 0;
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
// opacity changed) or checked (INVAR_PARTIAL_CHECK) is drawn on the main thread as before, once the queue has drawn what
// it holds (present_drain); so is all that reads back or lets go of what drawing holds.
static dispatch_queue_t present_q;
// Concurrent helper queue for bounded `[CAMetalLayer nextDrawable]` calls on main-thread transaction frames so a
// compositor withholding drawables (1 s semaphore timeout) never stalls AppKit or blocks other windows head-of-line.
static dispatch_queue_t tx_drawable_q;

// Per-window ref-counted gate kept outside `MBRenderWin` (like `win_forget_epoch`) so `mb_render_forget()` and layer
// replacement (`mb_render_init(fresh)`) swap in a new gate without touching memory owned by an in-flight worker block
// on `tx_drawable_q`.
@interface MBTxDrawableGate : NSObject {
 @public
  atomic_int busy;
  uintptr_t layer_id;
}
@end
@implementation MBTxDrawableGate
@end

@interface MBTxDrawableReq : NSObject {
 @public
  atomic_int state;  // 0 = pending, 1 = worker produced drawable, 2 = main timed out
  id<CAMetalDrawable> drawable;
  dispatch_semaphore_t wait_sem;
}
@end
@implementation MBTxDrawableReq
@end

static MBTxDrawableGate *tx_drawable_gates[MB_WINS];
// Per-window deferred resize and transaction-retry state kept outside `MBRenderWin`.
static CGSize win_want_drawable_size[MB_WINS];
static int win_drawable_size_pending[MB_WINS];
static int retry_with_tx[MB_WINS];
static int pending_drop_lat[MB_WINS];
static uint8_t pending_drop_lat_has[MB_WINS];
// Count of renderer blocks queued/running on `present_q` (`present_job`, `forget_wind_down`, `atlas_flush`) so
// `present_drain_bounded_until()` takes a zero-dispatch fast path when the queue is idle.
static atomic_int present_q_active;

static int present_frames_busy(void);
static int partial_checking(void);
static _Atomic uintptr_t win_layer_id[MB_WINS];
int mb_latency_built(void);
void mb_latency_merged(int from, int to);
void mb_latency_presenting(id<CAMetalDrawable> d, int k, double p0, double p1, double p2, double p3);

static uint64_t tx_now_ns(void) {
#ifdef MB_RENDER_TEST_HOOKS
  tx_now_ns_fn fn = atomic_load_explicit(&mb_test_tx_now_ns, memory_order_acquire);
  if (fn) return fn();
#endif
  return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static uint64_t tx_deadline_after_ms(int wait_ms) {
  return tx_now_ns() + (uint64_t)(wait_ms > 0 ? wait_ms : 0) * NSEC_PER_MSEC;
}

static void present_q_run_async(void (^block)(void)) {
  atomic_fetch_add_explicit(&present_q_active, 1, memory_order_acq_rel);
  dispatch_async(present_q, ^{
    @autoreleasepool {
      block();
    }
    atomic_fetch_sub_explicit(&present_q_active, 1, memory_order_release);
  });
}

static int drop_lat_take(int wid, int lat) {
  if (wid < 0 || wid >= MB_WINS || !pending_drop_lat_has[wid]) return lat;
  int prev = pending_drop_lat[wid];
  pending_drop_lat[wid] = -1;
  pending_drop_lat_has[wid] = 0;
  if (lat >= 0) {
    mb_latency_merged(prev, lat);
    return lat;
  }
  return prev;
}

static void drop_lat_save(int wid, int lat) {
  if (wid < 0 || wid >= MB_WINS || lat < 0) return;
  if (pending_drop_lat_has[wid]) mb_latency_merged(pending_drop_lat[wid], lat);
  pending_drop_lat[wid] = lat;
  pending_drop_lat_has[wid] = 1;
}

static MBTxDrawableGate *tx_gate_for_layer(int wid, uintptr_t layer_id) {
  if (wid < 0 || wid >= MB_WINS) return nil;
  uintptr_t cur_lid = layer_id ? layer_id : atomic_load_explicit(&win_layer_id[wid], memory_order_relaxed);
  __attribute__((objc_precise_lifetime)) MBTxDrawableGate *old = nil;
  os_unfair_lock_lock(&present_mu);
  MBTxDrawableGate *g = tx_drawable_gates[wid];
  if (!g) {
    g = [MBTxDrawableGate new];
    g->layer_id = cur_lid;
    tx_drawable_gates[wid] = g;
  } else if (cur_lid && !g->layer_id) {
    g->layer_id = cur_lid;
  } else if (cur_lid && g->layer_id != cur_lid) {
    old = g;
    g = [MBTxDrawableGate new];
    g->layer_id = cur_lid;
    tx_drawable_gates[wid] = g;
  }
  os_unfair_lock_unlock(&present_mu);
  old = nil;
  return g;
}

#ifdef MB_RENDER_TEST_HOOKS
__attribute__((unused)) static MBTxDrawableGate *tx_gate_for(int wid) {
  return tx_gate_for_layer(wid, 0);
}
#endif

static int tx_gate_busy(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  os_unfair_lock_lock(&present_mu);
  MBTxDrawableGate *g = tx_drawable_gates[wid];
  int busy = g ? atomic_load_explicit(&g->busy, memory_order_acquire) != 0 : 0;
  os_unfair_lock_unlock(&present_mu);
  return busy;
}

static int any_tx_gate_busy(void) {
  int busy = 0;
  os_unfair_lock_lock(&present_mu);
  for (int i = 0; i < MB_WINS; i++) {
    if (tx_drawable_gates[i] && atomic_load_explicit(&tx_drawable_gates[i]->busy, memory_order_acquire) != 0) {
      busy = 1;
      break;
    }
  }
  os_unfair_lock_unlock(&present_mu);
  return busy;
}

// Acquires a drawable for a main-thread transaction frame with a bounded wait up to `deadline_ns`.
// Ownership transfer uses a single release/acquire CAS on `req->state` (no secondary `DISPATCH_TIME_FOREVER` wait):
// - If worker wins `0 -> 1`, main owns `req->drawable` and clears `gate->busy = 0` before returning it.
// - If main wins `0 -> 2` (timeout), main returns nil immediately and worker discards any late drawable before
//   clearing `gate->busy = 0`.
static id<CAMetalDrawable> tx_acquire_drawable(MBRenderWin *w, int wid, uint64_t deadline_ns, int *out_timed_out) {
  *out_timed_out = 0;
  CAMetalLayer *layer = w ? w->layer : nil;
  if (!layer) return nil;
  if (!tx_drawable_q) {
#ifdef MB_RENDER_TEST_HOOKS
    atomic_fetch_add_explicit(&mb_test_drawable_calls, 1, memory_order_relaxed);
#endif
    return [layer nextDrawable];
  }
  MBTxDrawableGate *gate = tx_gate_for_layer(wid, (uintptr_t)(__bridge void *)layer);
  if (!gate) return nil;
  int expected = 0;
  if (!atomic_compare_exchange_strong_explicit(&gate->busy, &expected, 1, memory_order_acq_rel, memory_order_acquire)) {
    *out_timed_out = 1;
    return nil;
  }
  uint64_t now = tx_now_ns();
  if (now >= deadline_ns) {
    atomic_store_explicit(&gate->busy, 0, memory_order_release);
    *out_timed_out = 1;
    return nil;
  }
  dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(deadline_ns - now));
  MBTxDrawableReq *req = [MBTxDrawableReq new];
  req->wait_sem = dispatch_semaphore_create(0);
  dispatch_async(tx_drawable_q, ^{
    @autoreleasepool {
#ifdef MB_RENDER_TEST_HOOKS
      tx_worker_start_fn start_hook = atomic_load_explicit(&mb_test_tx_worker_start, memory_order_acquire);
      if (start_hook) start_hook(wid);
#endif
      if (atomic_load_explicit(&req->state, memory_order_acquire) != 0) {
        atomic_store_explicit(&gate->busy, 0, memory_order_release);
        return;
      }
      id<CAMetalDrawable> d = nil;
#ifdef MB_RENDER_TEST_HOOKS
      tx_next_drawable_fn hook = atomic_load_explicit(&mb_test_tx_next_drawable, memory_order_acquire);
      atomic_fetch_add_explicit(&mb_test_drawable_calls, 1, memory_order_relaxed);
      d = hook ? hook(layer, wid) : [layer nextDrawable];
#else
      d = [layer nextDrawable];
#endif
      req->drawable = d;
      int exp = 0;
      if (atomic_compare_exchange_strong_explicit(&req->state, &exp, 1, memory_order_release, memory_order_relaxed)) {
        // Ownership of `req->drawable` and clearing `gate->busy` transferred to main.
        dispatch_semaphore_signal(req->wait_sem);
      } else {
#ifdef MB_RENDER_TEST_HOOKS
        if (d) atomic_fetch_add_explicit(&mb_test_tx_late_dropped, 1, memory_order_relaxed);
#endif
        req->drawable = nil;
        d = nil;
        atomic_store_explicit(&gate->busy, 0, memory_order_release);
      }
    }
  });
#ifdef MB_RENDER_TEST_HOOKS
  tx_after_dispatch_fn dispatched = atomic_load_explicit(&mb_test_tx_after_dispatch, memory_order_acquire);
  if (dispatched) dispatched(wid);
#endif
  if (dispatch_semaphore_wait(req->wait_sem, dl) == 0) {
    id<CAMetalDrawable> d = req->drawable;
    req->drawable = nil;
    atomic_store_explicit(&gate->busy, 0, memory_order_release);
    return d;
  }
  int exp = 0;
  if (atomic_compare_exchange_strong_explicit(&req->state, &exp, 2, memory_order_acq_rel, memory_order_acquire)) {
    *out_timed_out = 1;
    return nil;
  }
  // Worker already committed `req->drawable` with release ordering before winning `0 -> 1`.
  id<CAMetalDrawable> d = req->drawable;
  req->drawable = nil;
  atomic_store_explicit(&gate->busy, 0, memory_order_release);
  return d;
}

// Everything handed to present_q drawn, its state the caller's (the main thread's) till it hands more.
static void present_drain(void) {
  gpu3d_batch_flush();
  if (present_q) dispatch_sync(present_q, ^{
                 });
}

// Bounded variant sharing a caller deadline. Takes a zero-dispatch fast path when `present_q` is idle.
static int present_drain_bounded_until(uint64_t deadline_ns) {
  if (!present_q) return 1;
  if (!present_frames_busy() && atomic_load_explicit(&present_q_active, memory_order_acquire) == 0) return 1;
  uint64_t now = tx_now_ns();
  if (now >= deadline_ns) return 0;
  dispatch_time_t dl = dispatch_time(DISPATCH_TIME_NOW, (int64_t)(deadline_ns - now));
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  dispatch_async(present_q, ^{
    dispatch_semaphore_signal(done);
  });
  return dispatch_semaphore_wait(done, dl) == 0 ? 1 : 0;
}

static int present_drain_bounded(int wait_ms) {
  if (!present_q) return 1;
  if (!present_frames_busy() && atomic_load_explicit(&present_q_active, memory_order_acquire) == 0) return 1;
  return present_drain_bounded_until(tx_deadline_after_ms(wait_ms));
}

// Cached Display P3 colorspace for opt-in wide-gamut layers and offscreen PNG exports.
static CGColorSpaceRef display_p3_cs(void) {
  static CGColorSpaceRef cs;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    cs = CGColorSpaceCreateWithName(kCGColorSpaceDisplayP3);
  });
  return cs;
}

static int apply_window_gamut(MBRenderWin *w, int is_init) {
  if (!w) return 0;
  int eff = (atomic_load(&color_gamut_requested) == 1 && w->screen_p3) ? 1 : 0;
  int changed = (w->gamut_p3 != eff);
  int drained = 0;
  w->gamut_p3 = eff;
  CAMetalLayer *l = w->layer;
  if (l) {
    CGColorSpaceRef p3 = display_p3_cs();
    if (eff) {
      if (l.colorspace != p3) {
        if (!is_init && !drained) {
          present_drain();
          drained = 1;
        }
        l.colorspace = p3;
        changed = 1;
      }
    } else if (changed || (l.colorspace != NULL && CFEqual(l.colorspace, p3))) {
      // Only clear colorspace when reverting from Display P3; when P3 was never
      // enabled, leave the layer's default colorspace untouched (zero change,
      // zero present_drain on fresh windows).
      if (!is_init && !drained) {
        present_drain();
        drained = 1;
      }
      l.colorspace = NULL;
      changed = 1;
    }
  }
  if (changed && !is_init) {
    if (!drained) present_drain();
    w->cv_ok = 0;
    w->win_shown_ok = 0;
    w->said.told = 1;
    w->said.whole = 1;
  }
  return changed ? 1 : 0;
}

int mb_render_set_window_screen_p3(int wid, int screen_p3) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  int v = screen_p3 ? 1 : 0;
  if (render_wins[wid].screen_p3 == v &&
      render_wins[wid].gamut_p3 == ((atomic_load(&color_gamut_requested) == 1 && v) ? 1 : 0)) {
    return 0;
  }
  render_wins[wid].screen_p3 = v;
  return apply_window_gamut(&render_wins[wid], 0);
}

void mb_render_set_offscreen_gamut(int32_t mode) {
  int v = (mode < 0) ? -1 : (mode ? 1 : 0);
  atomic_store(&offscreen_gamut_mode, v);
}

int32_t mb_render_get_offscreen_gamut(void) {
  return atomic_load(&offscreen_gamut_mode);
}

int32_t mb_render_color_gamut_requested(void) {
  int ov = atomic_load(&offscreen_gamut_mode);
  if (ov >= 0) return ov;
  return atomic_load(&color_gamut_requested) == 1 ? 1 : 0;
}

int32_t mb_host_set_color_gamut(int32_t code) {
  if (code != 0 && code != 1) return 0;
  atomic_store(&color_gamut_requested, code);
  for (int i = 0; i < MB_WINS; i++) {
    apply_window_gamut(&render_wins[i], 0);
  }
  return 1;
}

int32_t mb_host_surface_gamut(void) {
  int ov = atomic_load(&offscreen_gamut_mode);
  if (ov >= 0) return ov;
  return rw ? rw->gamut_p3 : 0;
}
// The window whose frame present_q draws now (present_job, under present_mu), -1 none: the one window a window let go
// of (mb_render_forget) has to wait for the queue for, never another's frame waiting on a drawable.
static int present_drawing_wid = -1;
// That frame (under present_mu), nil once all it draws is committed: until then its textures are still to be drawn from.
static MBFrame *present_drawing_fr;
// Held by the presenting queue from where it begins to draw from a frame's textures (at_texs) to where those commands
// are committed, never as it waits for a drawable or a buffer of the ring; by the main thread as it gives frames
// another texture (layer_keep_for_frames). Taken before present_mu.
static os_unfair_lock frame_texs_mu = OS_UNFAIR_LOCK_INIT;
static void frame_texs_unlock(os_unfair_lock_t *held) {
  if (*held) os_unfair_lock_unlock(*held);
  *held = NULL;
}
// The windows let go of whose frames kept for what the screen did with them are still to be let go of on the queue
// (mb_render_forget; under present_mu): by the block it queued, or by a frame's job for the slot run before it, a job
// queued before the window was let go of drawing a frame of the window given the slot since. Either way before any
// frame of that window is drawn there.
static int win_wind_owed[MB_WINS];

// INVAR_MAC_FRAME_TRACE=1: one line on stderr for each window let go of, frame taken over before it was drawn and
// frame shown (`invar.trace ...`, ms), to see on a real display what closing a window costs and when frames are
// shown against the display link's target. Unset, a cached int alone.
static atomic_int frame_trace = -1;
static int frame_trace_on(void) {
  int on = atomic_load_explicit(&frame_trace, memory_order_relaxed);
  if (on < 0) {
    const char *v = invar_getenv("INVAR_MAC_FRAME_TRACE");
    on = v && v[0] == '1' && v[1] == 0;
    atomic_store_explicit(&frame_trace, on, memory_order_relaxed);
  }
  return on;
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
- (void)dealloc {
  MBTexEntry *entries = texs.heap ?: texs.inline_entries;
  for (size_t i = 0; i < texs.n; i++)
    if (entries[i].value) CFRelease(entries[i].value);
  free(texs.heap);
}
@end

// Window `w`'s last frame `ib` (nil: none), the one it held let go of (given back to the pool if no frame holds it).
// Main thread, outside present_mu.
static void last_set(MBRenderWin *w, MBInstBuf *ib) {
  w->inst = ib ? ib->inst : NULL;
  w->cap = ib ? ib->cap : 0;
  w->last_buf = ib;
  if (!ib) w->last_has_ext_tex = 0;
}

// Retry coalescing state kept outside `MBRenderWin` so `mb_render_forget()`'s reset of `*w` never splits it from a
// retry another thread schedules (gpu_retry_mu guards it).
typedef struct {
  uint64_t due_us;
  uint32_t gen;
} MBGpuRetryState;
static os_unfair_lock gpu_retry_mu = OS_UNFAIR_LOCK_INIT;
static MBGpuRetryState gpu_retry_state[MB_WINS];
// The windows asked a frame while the GPU is unhealthy as another's failure took their glass's state (glass_free_out_of_memory).
static _Atomic uint32_t glass_lost_asked;
_Static_assert(MB_WINS <= 32, "glass_lost_asked: a bit a window");

// The host's receipts of frames presented (mb_render_present_receipt): said by the frame's completed handler (its
// commands, the canvas's too, completed; a drawable had, the frame not degraded), told the main thread's hook
// (mac_app.m's) from a block of its own on the main queue, never from present_q or Metal's threads, and only while the
// window the frame was made for is still the one in its slot (win_forget_epoch: as the frame was made, as the handler
// runs, and again on the main queue).
static mb_render_presented_fn presented_hook;
// (a window's frame asked again after a failure, of that window alone: what the others show is still right. A host with
// one window sets none: mb_host_gpu_failed asks it)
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
// (@hostapi.present_sample: present_settle.h's MBPresentAcc), taken whole by mb_host_present_sample. The
// lock covers only adding or copying counts. Metal's callbacks write win_ps_said without taking it.
static MBPresentAcc ps_acc;
static os_unfair_lock ps_acc_mu = OS_UNFAIR_LOCK_INIT;
// What the screen did with each window's frames, outside MBRenderWin as the epochs above are, so nothing that runs off
// the main thread ever reads a field the main thread resets whole (mb_render_forget's `*w = ...`) or an ARC pointer:
//   win_ps        the frames kept till the system says when they were shown: the presenting queue's alone (its tx
//                 frames, drawn on the main thread, are never kept), put back on it (dispatch_sync) as a window is let go
//                 of, trimmed or the app goes to the background
//   win_ps_said   what Metal's threads said of them (presented and completed handlers), each slot its own atomics
//   win_ps_seq    the frames' numbers, never begun again for a slot given to a new window: a completed handler late for
//                 a frame of the window before names a number no frame of the new one has
//   win_layer_id  each window's layer as an address alone (defined above; mb_render_init, 0 once let go of): a presented
//                 handler finds its window by it with an atomic read, never touching render_wins
static MBPresentTracker win_ps[MB_WINS];
static MBPresentSaid win_ps_said[MB_WINS];
static int64_t win_ps_seq[MB_WINS];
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

// Time actually running, to tell a late draw from one held up waiting for a buffer or drawable.
static int64_t ps_cpu_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return -1;
  return ts.tv_sec * (int64_t)1000000000 + ts.tv_nsec;
}

static atomic_int render_bg;

// (the presenting queue, ps_poll) Read a frame's display answer; if it is MB_PS_INVALID and render_bg has
// flipped to 1 concurrently, treat it as pending so mb_ps_poll stops cleanly (or retires silently if past
// MB_PS_RETIRE_NS) without miscounting a background-cancelled drawable as jank, leaving it for ps_wind_down().
static int ps_said_read_fg(void *ctx, int64_t fid, int64_t out[2]) {
  if (!mb_ps_said_read(ctx, fid, out)) return 0;
  if (out[1] == MB_PS_INVALID && atomic_load(&render_bg)) out[1] = MB_PS_PENDING;
  return 1;
}

// The presenting queue owns each tracker. Share only the totals with the app sampling them.
static void ps_collect(MBPresentTracker *t) {
  double d[MB_PS_FIELDS];
  if (!mb_ps_take(t, d)) return;
  os_unfair_lock_lock(&ps_acc_mu);
  mb_ps_acc_settled(&ps_acc, d);
  os_unfair_lock_unlock(&ps_acc_mu);
}

// (the presenting queue) Settle the frames the display has answered for this window.
static void ps_poll(int wid, double now) {
  MBPresentTracker *t = &win_ps[wid];
  if (t->count == 0 && !t->changed) return;
  mb_ps_poll(t, ps_said_read_fg, &win_ps_said[wid], ps_ns(now));
  ps_collect(t);
}

// (the presenting queue) Window `wid`'s continuity ended (the app to the background, the window trimmed or let go of):
// what the screen already said counted, the frames in flight let go of uncounted (mb_ps_wind_down), nothing after
// chained to them.
static void ps_wind_down(int wid, int unused) {
  (void)unused;
  MBPresentTracker *t = &win_ps[wid];
  mb_ps_wind_down(t, mb_ps_said_read, &win_ps_said[wid]);
  mb_ps_reset(t);
  ps_collect(t);
}

// (the presenting queue) What the screen did with window `wid`'s frames let go of, the window let go of.
static void ps_forget_clear(int wid) {
  ps_wind_down(wid, 0);
  win_ps[wid].has_mode_hz = 0;  // (the slot's next window may be on another display: no change of mode)
  mb_ps_said_clear(&win_ps_said[wid]);
}

// (the presenting queue) The same, if a window let go of still owes it (mb_render_forget's block; present_job takes
// what is owed in the same hold of present_mu as the frame it draws).
static void forget_wind_down(int wid) {
  os_unfair_lock_lock(&present_mu);
  int owed = win_wind_owed[wid];
  win_wind_owed[wid] = 0;
  os_unfair_lock_unlock(&present_mu);
  if (owed) ps_forget_clear(wid);
}

// (the main thread) How window `w`'s next frame is made, as its tick said it, put back: taken by the frame it made, or by
// a tick that made none (the same frame as shown, no room, the app in the background, a window hidden), so a frame made
// later outside a tick (a resize's) never takes a stale link frame, pacing or timer of it. The display's top rate is
// kept: the window's own, for its frames made outside a tick.
static void ps_next_clear(MBRenderWin *w) {
  w->ps_next_period_s = 0;
  w->ps_next_link = (MBFrameLink){0};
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
static _Atomic double last_gpu = -1.0;
static _Atomic uint64_t gpu_total_us;
// The device, the shaders compiled and the pipelines made: what drawing needs whatever it draws into, on a queue of its
// own from as the program loads (prepare, below), so that compiling the shaders (most of a start's time before its
// window, as AppKit waited on Metal's compiler: 2026-10-27) goes on while the program starts and AppKit makes the app
// and its window; what is drawn into waits for it only as it is made (mb_render_init).
static dispatch_group_t prepared;

static void prepare_gpu(void) {
  dev = MTLCreateSystemDefaultDevice();
  queue = [dev newCommandQueue];
  if (!prepare_pipelines()) {
    dev = nil;
    queue = nil;
  }
}

static void ps_settle_all(void);

__attribute__((constructor)) static void prepare(void) {
  mb_ps_acc_init(&ps_acc);
  for (int i = 0; i < MB_WINS; i++) mb_ps_said_clear(&win_ps_said[i]);
  present_q = dispatch_queue_create("invar.present", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL,
                                                                                           QOS_CLASS_USER_INTERACTIVE, 0));
  tx_drawable_q = dispatch_queue_create(
      "invar.tx_drawable", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_CONCURRENT, QOS_CLASS_USER_INTERACTIVE, 0));
  ps_settle_timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, present_q);
  dispatch_source_set_event_handler(ps_settle_timer, ^{
    ps_settle_all();
  });
  dispatch_source_set_timer(ps_settle_timer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
  dispatch_resume(ps_settle_timer);
  inflight = dispatch_semaphore_create(3);
  gpu3d_slots = dispatch_semaphore_create(4);
  prepared = dispatch_group_create();
  kinds_made = dispatch_group_create();
  dispatch_group_async(prepared, dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{ prepare_gpu(); });
}

void mb_render_init(CAMetalLayer *layer) {
  gpu3d_batch_flush();
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  int wid = (int)(rw - render_wins);
  uintptr_t lid = (uintptr_t)(__bridge void *)layer;
  if (wid >= 0 && wid < MB_WINS) {
    uintptr_t prev_lid = atomic_load_explicit(&win_layer_id[wid], memory_order_relaxed);
    __attribute__((objc_precise_lifetime)) MBTxDrawableGate *old_gate = nil;
    os_unfair_lock_lock(&present_mu);
    MBTxDrawableGate *cur = tx_drawable_gates[wid];
    if (cur && cur->layer_id != lid) {
      old_gate = cur;
      tx_drawable_gates[wid] = nil;
    }
    os_unfair_lock_unlock(&present_mu);
    old_gate = nil;
    if (prev_lid != lid) {
      win_want_drawable_size[wid] = CGSizeZero;
      win_drawable_size_pending[wid] = 0;
      retry_with_tx[wid] = 0;
    }
  }
  mlayer = layer;
  atomic_store_explicit(&win_layer_id[wid], lid, memory_order_release);
  if (!layer) return;
  layer.device = dev;
  layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
  // frames are drawn into canvas (where glass copies out what is drawn so far) and copied into the drawable by a
  // render pass, so the drawable needs no shader read or blit and keeps lossless framebuffer compression
  layer.framebufferOnly = YES;
  // opaque while no native view's hole shows through the canvas (glass_through); cleared only on frames with holes
  layer.opaque = YES;
  apply_window_gamut(rw, 1);
}

id<MTLDevice> mb_render_device(void) {
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  return dev;
}

void mb_render_set_size(double w, double h, double scale) {
  vw = w;
  vh = h;
  vscale = scale;
  int wid = (int)(rw - render_wins);
  if (!mlayer) return;
  CGSize want = CGSizeMake(round(w * scale), round(h * scale));
  if (!CGSizeEqualToSize(mlayer.drawableSize, want)) {
    if (partial_checking()) {
      present_drain();
      mlayer.drawableSize = want;
      shown_ok = 0;
      if (wid >= 0 && wid < MB_WINS) win_drawable_size_pending[wid] = 0;
      return;
    }
    uint64_t dl = tx_deadline_after_ms(tx_drawable_wait_ms);
    if (!tx_gate_busy(wid) && present_drain_bounded_until(dl)) {
      mlayer.drawableSize = want;
      shown_ok = 0;
      if (wid >= 0 && wid < MB_WINS) win_drawable_size_pending[wid] = 0;
    } else if (wid >= 0 && wid < MB_WINS) {
      win_want_drawable_size[wid] = want;
      win_drawable_size_pending[wid] = 1;
      shown_ok = 0;
    }
  } else if (wid >= 0 && wid < MB_WINS && win_drawable_size_pending[wid]) {
    win_drawable_size_pending[wid] = 0;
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
static int atlas_grow_refused_side[2], atlas_grow_rearm;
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
static int through_n;
static float through_tid[MB_THROUGH];
static int is_through(float tid) { return in_through(through_tid, through_n, tid); }

// The frame's frosted and liquid glass over holes (kind 9) painted before it: its captures through, and every instance
// of them a backdrop placed over the highest-z intersecting preceding hole mounted in the window's views_root
// (mb_views_z, tracking both creation order and mb_host_view_tell raise reordering; first MB_HOLES cached in-register
// and any additional holes scanned in-place with exact intersection). Told to the views (which say whether they can
// frost: else none is through, the glass as before). Returns whether any hole shows in this frame.
static int glass_through(const float *f, int32_t count) {
  float holes[MB_HOLES][4];
  int nh = 0, has_hole = 0;
  int32_t overflow_from = -1;
  through_n = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *b = f + i * MB_INST;
    int kind = (int)(b[5] + 0.5f);
    float r[4];
    if (kind == 9) {
      if (shows_of(b, r)) {
        has_hole = 1;
        int32_t vid = (int32_t)mb_inst_tid(b) - MB_VIEW_TEX;
        if (vid > 0 && mb_views_z(vid) > 0) {
          if (nh < MB_HOLES) memcpy(holes[nh++], r, sizeof r);
          else if (overflow_from < 0) overflow_from = i;
        }
      }
      continue;
    }
    float tid = mb_inst_tid(b);
    if ((kind != 5 && kind != 6) || (kind == 5 && b[22] < -0.5f) || tid >= 0 || !nh ||
        through_n >= MB_THROUGH || is_through(tid) || !shows_of(b, r))
      continue;
    // (its blur and liquid refraction reach a hole near it too)
    float m = glass_reach_of(b);
    int hit = 0;
    for (int h = 0; h < nh; h++)
      if (holes[h][0] < r[2] + m && r[0] - m < holes[h][2] && holes[h][1] < r[3] + m && r[1] - m < holes[h][3]) {
        hit = 1;
        break;
      }
    if (!hit && overflow_from >= 0) {
      for (int32_t j = overflow_from; j < i; j++) {
        const float *fb = f + j * MB_INST;
        if ((int)(fb[5] + 0.5f) != 9) continue;
        float hr[4];
        if (!shows_of(fb, hr)) continue;
        if (hr[0] < r[2] + m && r[0] - m < hr[2] && hr[1] < r[3] + m && r[1] - m < hr[3]) {
          int32_t ov_vid = (int32_t)mb_inst_tid(fb) - MB_VIEW_TEX;
          if (ov_vid > 0 && mb_views_z(ov_vid) > 0) {
            hit = 1;
            break;
          }
        }
      }
    }
    if (hit) through_tid[through_n++] = tid;
  }
  double frosts[MB_FROSTS * MB_FROST_N];
  float frost_tid[MB_FROSTS];
  int n = 0;
  float hole_rects[MB_HOLES][4];
  int32_t hole_vids[MB_HOLES];
  int64_t hole_zs[MB_HOLES];
  int n_holes = 0;
  int32_t overflow_from2 = -1;
  int overflowed = 0;
  // Instances are in content points; the system views underneath are placed in window points (the layer's scale read
  // only where glass is through: none, no Core Animation asked).
  double zoom = 1.0;
  if (through_n && mlayer && mlayer.contentsScale > 0) zoom = vscale / mlayer.contentsScale;
  for (int32_t i = 0; i < count && through_n; i++) {
    const float *b = f + i * MB_INST;
    int kind = (int)(b[5] + 0.5f);
    float tid = mb_inst_tid(b);
    float r[4];
    if (kind == 9) {
      // b[20] >= MB_VIEW_TEX (2^23) has float32 ULP == 1.0, so adding 0.5f would round odd view IDs up to even!
      if (shows_of(b, r)) {
        int32_t vid = (int32_t)tid - MB_VIEW_TEX;
        int64_t hz = vid > 0 ? mb_views_z(vid) : 0;
        if (hz > 0) {
          if (n_holes < MB_HOLES) {
            memcpy(hole_rects[n_holes], r, sizeof r);
            hole_vids[n_holes] = vid;
            hole_zs[n_holes] = hz;
            n_holes++;
          } else if (overflow_from2 < 0) {
            overflow_from2 = i;
          }
        }
      }
      continue;
    }
    if ((kind != 5 && kind != 6) || (kind == 5 && b[22] < -0.5f) || !is_through(tid) ||
        !n_holes || !shows_of(b, r))
      continue;
    float m = glass_reach_of(b);
    int32_t under = 0;
    int64_t under_z = 0;
    for (int h = 0; h < n_holes; h++) {
      if (hole_rects[h][0] < r[2] + m && r[0] - m < hole_rects[h][2] &&
          hole_rects[h][1] < r[3] + m && r[1] - m < hole_rects[h][3]) {
        int64_t hz = hole_zs[h];
        if (hz > under_z || (hz == under_z && hole_vids[h] > under)) {
          under = hole_vids[h];
          under_z = hz;
        }
      }
    }
    if (overflow_from2 >= 0) {
      for (int32_t j = overflow_from2; j < i; j++) {
        const float *fb = f + j * MB_INST;
        if ((int)(fb[5] + 0.5f) != 9) continue;
        float hr[4];
        if (!shows_of(fb, hr)) continue;
        if (hr[0] < r[2] + m && r[0] - m < hr[2] && hr[1] < r[3] + m && r[1] - m < hr[3]) {
          int32_t ov_vid = (int32_t)mb_inst_tid(fb) - MB_VIEW_TEX;
          int64_t ov_z = ov_vid > 0 ? mb_views_z(ov_vid) : 0;
          if (ov_z > 0 && (ov_z > under_z || (ov_z == under_z && ov_vid > under))) {
            under = ov_vid;
            under_z = ov_z;
          }
        }
      }
    }
    if (under <= 0) continue;
    if (n >= MB_FROSTS) {
      // Drop any tid that could not fit all its instances within MB_FROSTS so it never renders transparent without a CABackdropLayer.
      for (int t = 0; t < through_n; t++) {
        if (through_tid[t] == tid) {
          through_tid[t] = through_tid[--through_n];
          overflowed = 1;
          break;
        }
      }
      continue;
    }
    frost_tid[n] = tid;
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

// (on the presenting queue too, as a frame of another window is drawn (glass_idle_tick, drop_frame): each window's part
// under present_mu, so a window let go of meanwhile (mb_render_forget, which does not wait for the queue) is never
// reset by both threads at once; its textures released after the lock)
static void glass_free(void) {
  glass_free_shared();
  for (int i = 0; i < MB_WINS; i++) {
    MBRenderWin *w = &render_wins[i];
    __attribute__((objc_precise_lifetime)) id<MTLTexture> gone[5];
    os_unfair_lock_lock(&present_mu);
    gone[0] = w->ad_tex[0];
    gone[1] = w->ad_tex[1];
    gone[2] = w->ad_peak_tex;
    gone[3] = w->veil_tex[0];
    gone[4] = w->veil_tex[1];
    w->ad_tex[0] = nil;
    w->ad_tex[1] = nil;
    w->ad_peak_tex = nil;
    w->veil_tex[0] = nil;
    w->veil_tex[1] = nil;
    ad_forget_locked(w);
    os_unfair_lock_unlock(&present_mu);
  }
  // (glass_free_shared invalidated the slots and every window's state is forgotten above: never glass_forget, which
  // reads the main thread's `rw`)
}

// Glass's textures (its levels as big as the largest capture yet, a copy a slot) let go of once this many frames in a
// row drew no glass (a sheet closed, the composer gone): held on, they are tens of MB at a window's size.
#define MB_GLASS_IDLE 180
static int glass_idle_frames;

static void glass_idle_tick(int glass) {
  if (glass) glass_idle_frames = 0;
  else if (glass_idle_frames < MB_GLASS_IDLE && ++glass_idle_frames == MB_GLASS_IDLE && lv_w > 0) glass_free();
}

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

static id<MTLTexture> layer_tex_of(int lid) {
  return lid > 0 ? tex_get(&layer_texs, lid) : nil;
}

static id<MTLTexture> live_tex(int tid) {
  return tid >= MB_LAYER_DEPTH_TEX ? nil
       : tid > MB_LAYER_TEX ? layer_tex_of(tid - MB_LAYER_TEX)
       : tid > MB_STREAM_TEX ? mb_stream_texture(tid - MB_STREAM_TEX)
       : mb_image_texture(tid);
}

// Tri-state texture gamut: 1 = Display P3 ("invar.p3"), 0 = sRGB ("invar.srgb", or nil for non-layer external
// textures), -1 = untagged passthrough (nil on offscreen layers written by custom shaders / 3D meshes, or nil tex).
static int8_t tex_gamut_state(int tid, id<MTLTexture> tex) {
  if (!tex || tid >= MB_LAYER_DEPTH_TEX) return -1;
  NSString *lbl = [tex respondsToSelector:@selector(label)] ? tex.label : nil;
  if ([lbl isEqualToString:@"invar.p3"]) return 1;
  if (tid > MB_LAYER_TEX) return [lbl isEqualToString:@"invar.srgb"] ? 0 : -1;
  return 0;
}

// Neither a missing entry nor a captured nil may consult the main thread's live textures.
static id<MTLTexture> tex_of(int tid) {
  if (tid <= 0) return nil;
  return at_texs ? tex_get(at_texs, tid) : live_tex(tid);
}

// -1 for none / untagged passthrough layer, 0 for sRGB texture/layer, 1 for Display P3 texture/layer.
static int tex_is_p3(int tid) {
  if (tid <= 0) return -1;
  if (at_texs) {
    const MBTexEntry *e = tex_find(at_texs, tid);
    return (e && e->value) ? (int)e->gamut_p3 : -1;
  }
  id<MTLTexture> tex = live_tex(tid);
  return (int)tex_gamut_state(tid, tex);
}

// 0 for no layer, and for one never written over (layer_written). The first the main thread's, the second whose frame
// is drawn.
static uint64_t live_rev(int tid) {
  const MBTexEntry *e = tid > MB_LAYER_TEX ? tex_find(&layer_texs, tid - MB_LAYER_TEX) : NULL;
  return e ? e->rev : 0;
}
static uint64_t tex_rev_of(int tid) {
  if (!at_texs) return live_rev(tid);
  const MBTexEntry *e = tex_find(at_texs, tid);
  return e ? e->rev : 0;
}

#ifdef MB_RENDER_TEST_HOOKS
static int test_frame_tex_scans;
#endif

// Snapshot once on the main thread. A plain frame leaves the table empty, with no allocation.
static void frame_texs(MBFrameTexTable *t, const float *f, int32_t count) {
#ifdef MB_RENDER_TEST_HOOKS
  test_frame_tex_scans++;
#endif
  int last = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    int tid = (int)mb_inst_tid(b);
    if (tid <= 0 || tid == last || (int)(b[5] + 0.5f) == 9) continue;
    last = tid;
    if (tex_find(t, tid)) continue;
    id<MTLTexture> tex = live_tex(tid);
    int8_t g = tex_gamut_state(tid, tex);
    // On allocation failure leave a nonempty snapshot. Missing entries draw as unavailable.
    if (!tex_append_gamut(t, tid, tex, g)) break;
    if (tid > MB_LAYER_TEX) (t->heap ?: t->inline_entries)[t->n - 1].rev = live_rev(tid);
  }
}

// How many of `t`'s entries are `tex`; each given `to` instead where there is one (its number and gamut kept: the same
// picture).
static int texs_swap(MBFrameTexTable *t, id<MTLTexture> tex, id<MTLTexture> to) {
  MBTexEntry *entries = t->heap ?: t->inline_entries;
  int n = 0;
  for (size_t i = 0; i < t->n; i++) {
    if (entries[i].value != (__bridge CFTypeRef)tex) continue;
    n++;
    if (!to) continue;
    entries[i].value = CFBridgingRetain(to);
    // (never the last hold of it: the layer's table has it)
    CFRelease((__bridge CFTypeRef)tex);
  }
  return n;
}

// The same over every frame handed over that is still to draw from them: each window's waiting and the one drawn. One
// drawn from them already is only marked.
static int frames_texs_swap(id<MTLTexture> tex, id<MTLTexture> to) {
  int n = 0;
  os_unfair_lock_lock(&present_mu);
  for (int i = 0; i < MB_WINS; i++)
    if (render_wins[i].pending) n += texs_swap(&render_wins[i].pending->texs, tex, to);
  MBFrame *fr = present_drawing_fr;
  if (fr && fr->texs_state == MB_TEXS_NEEDED) n += texs_swap(&fr->texs, tex, to);
  else if (fr && texs_swap(&fr->texs, tex, nil)) fr->texs_state = MB_TEXS_GONE;
  os_unfair_lock_unlock(&present_mu);
  return n;
}

// Called on the main thread before commands that write over layer texture `tex` are committed (`queue`): frames made
// before the write and not drawn yet show the picture as it was. The queue runs what is committed in order, so only
// those whose own commands are not committed yet would find the new one: they are given a copy, made on the GPU ahead
// of the write. None such (the steady state): nothing is copied or waited for. Else the main thread waits at most for
// the frame being encoded, never for a drawable, the ring or a frame still waiting. With no memory for the copy, those
// frames are drawn first (present_drain).
static void layer_keep_for_frames(id<MTLTexture> tex) {
  if (!tex || !frames_texs_swap(tex, nil)) return;
  gpu3d_batch_flush();
  os_unfair_lock_lock(&frame_texs_mu);
  // (looked at again: a frame encoded meanwhile is drawn from the texture itself)
  int needs = frames_texs_swap(tex, nil);
  if (needs) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:tex.pixelFormat
                                                                                  width:tex.width
                                                                                 height:tex.height
                                                                              mipmapped:tex.mipmapLevelCount > 1];
    td.usage = MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> copy = mb_new_tex(td);
    id<MTLCommandBuffer> cb = copy ? [queue commandBuffer] : nil;
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    if (blit) {
      [blit copyFromTexture:tex toTexture:copy];
      [blit endEncoding];
      [cb commit];
      frames_texs_swap(tex, copy);
      needs = 0;
#ifdef MB_RENDER_TEST_HOOKS
      mb_test_layer_copies++;
#endif
    }
  }
  os_unfair_lock_unlock(&frame_texs_mu);
  if (needs) present_drain();
}

// Layer `layer_id` written over (main thread): the frames made from now on show another picture under the same
// instances, so none is the one shown, and glass over it is blurred again (slot_same). Nothing of the presenting
// queue's is touched: a frame made before, drawn after, finds and keeps the blurs of its own picture.
static void layer_written(int32_t layer_id) {
  static uint64_t writes;
  MBTexEntry *entries = layer_texs.heap ?: layer_texs.inline_entries;
  for (size_t i = 0; i < layer_texs.n; i++)
    if (entries[i].key == layer_id) entries[i].rev = ++writes;
  shown_forget_all();
}

// Everything in layer `layer_id` is replaced (main thread): passes before that failed, or yet will, are nothing to it.
static void layer_replaced(int32_t layer_id) {
  MBPassLayer *l = pass_layers[@(layer_id)];
  if (!l) return;
  l->settled = l->passes;
  l->owed = 0;
}

// What of the frame's pictures, streams and layers' textures (slot 20 above 0) the frame shows: only once its drawing
// out (mb_groups_floats_scan) said it has any (MB_SCAN_POS_TEX), so a list scrolled (none) never goes over it again.
static void mb_scan_frame_tex(const float *f, int32_t count, int *out_streams, int *out_has_ext_tex) {
  int streams = 0, has_ext_tex = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    float t = mb_inst_tid(b);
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

static void encode(id<MTLCommandBuffer> cb, id<MTLTexture> target, id<MTLRenderPipelineState> p,
                   id<MTLBuffer> buf, int32_t count, double r, double g, double b, double alpha,
                   const MTLScissorRect *part, double ad_dt, uint64_t ad_serial) {
  encode_rects(cb, target, p, buf, count, r, g, b, alpha, part, part ? 1 : -1, ad_dt, ad_serial);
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

static int32_t frame_instances(float *f, const float *inst, int32_t count, int submit, double scale) {
  count = mb_groups_floats_as(f, inst, count, mb_groups_cull_at(scale), NULL);
  omit_refused(f, count, submit);
  return count;
}

// frame_instances with the MB_SCAN_* flags of what it made in `*sf`, found as its groups are drawn out (groups.h
// mb_groups_floats_scan); gone over again only where glyphs refused were emptied after.
static int32_t frame_instances_scan(float *f, const float *inst, int32_t count, int submit, uint32_t *sf, double scale) {
  count = mb_groups_floats_scan(f, inst, count, mb_groups_cull_at(scale), sf);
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
static MBInstBuf *keep_last(int32_t count, double r, double g, double b, int has_ext_tex, uint32_t sf) {
  MBInstBuf *ib = nil;
  if (next_inst) {
    ib = [MBInstBuf new];
    ib->inst = next_inst;
    ib->cap = next_cap;
  }
  last_set(rw, ib);
  next_inst = pool_take_existing(&next_cap);
  last_count = count;
  rw->last_scan_flags = sf;
  rw->last_has_ext_tex = ib && count > 0 && has_ext_tex;
  last_bg[0] = r; last_bg[1] = g; last_bg[2] = b;
  return ib;
}

// Offscreen reads also replace the window's last buffer and may be followed by a settle step.
static int32_t keep_offscreen(float *f, const float *inst, int32_t count, double r, double g, double b) {
  uint32_t sf = 0;
  count = frame_instances_scan(f, inst, count, 1, &sf, vscale);
  int streams = 0, has_ext_tex = 0;
  if (sf & MB_SCAN_POS_TEX) mb_scan_frame_tex(f, count, &streams, &has_ext_tex);
  keep_last(count, r, g, b, has_ext_tex, sf);
  return count;
}

#ifdef MB_RENDER_TEST_HOOKS
static atomic_int mb_test_partial_ring_hits, mb_test_partial_ring_kept;
#endif

static id<MTLBuffer> ring_reserve(int32_t count) {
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
  return bufs[buf_i];
}

// Instances `f` (`count` of them) into the next buffer of the ring, and the frame's ground after them: a rect over all
// the frame (at_w × at_h), opaque, a part drawn again first.
static id<MTLBuffer> ring_put(const float *f, int32_t count, double r, double g, double b, float ga) {
  id<MTLBuffer> buf = ring_reserve(count);
  float *d = buf.contents;
  if (!d) return nil;
  if (count) memcpy(d, f, (size_t)count * MB_INST * sizeof(float));
  write_ground(d + (size_t)count * MB_INST, r, g, b, ga);
  return buf;
}

// Keep painter order. Reserve the full slot so a late lens, segment row, layer boundary or texture
// can replace the prefix with the original list without consuming a second in-flight ring slot.
static id<MTLBuffer> ring_put_parts(const float *f, int32_t count, float sx, float sy, int x0, int y0, int x1, int y1,
                                    double r, double g, double b, float ga, int32_t *kept) {
  id<MTLBuffer> buf = ring_reserve(count);
  float *d = buf.contents;
  if (!d) return nil;
  int32_t k = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *row = f + (size_t)i * MB_INST;
    int kind = (int)(row[5] + 0.5f);
    if (kind == 8 || kind == 12 || kind == 14 || kind == 15 || mb_inst_tid(row) != 0.0f) {
      memcpy(d, f, (size_t)count * MB_INST * sizeof(float));
      k = count;
      break;
    }
    if (inst_in_px_rect(row, sx, sy, x0, y0, x1, y1))
      memcpy(d + (size_t)k++ * MB_INST, row, MB_INST * sizeof(float));
  }
  write_ground(d + (size_t)k * MB_INST, r, g, b, ga);
  *kept = k;
#ifdef MB_RENDER_TEST_HOOKS
  if (k < count) atomic_fetch_add(&mb_test_partial_ring_hits, 1);
  atomic_store(&mb_test_partial_ring_kept, k);
#endif
  return buf;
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

// INVAR_PARTIAL_CHECK=1 (a device's run, by hand: slow): each frame drawn in part compared with itself drawn whole,
// a line on the log where they differ, once its commands (`cb`, committed) are done. Its frames are drawn on the main
// thread (mb_render_present), the window's last frame then the one just drawn.
static int partial_check = -1, partial_frames;

static int partial_checking(void) {
  if (partial_check < 0) {
    const char *v = invar_getenv("INVAR_PARTIAL_CHECK");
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
  int saved_clear_bg = at_clear_bg;
  at_clear_bg = frame->clear ? 1 : 0;
  at_win = win;
  const double clear[3] = {0, 0, 0};
  const double *bg = frame->clear ? clear : frame->bg;
  encode(cb, target, mpipe, buf, frame->count, bg[0], bg[1], bg[2], frame->clear ? 0 : 1, NULL, -1, 0);
  [cb commit];
  [cb waitUntilCompleted];
  at_clear_bg = saved_clear_bg;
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

// INVAR_PROBE=1 (packages/ui/src/app.pion's probe): where a present's time goes, said every 240 of them: waiting for a buffer of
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
#ifndef MB_TEST_LATENCY_OVERRIDES
__attribute__((weak)) int mb_latency_built(void) { return -1; }
__attribute__((weak)) void mb_latency_merged(int from, int to) { (void)from, (void)to; }
__attribute__((weak)) void mb_latency_presenting(id<CAMetalDrawable> d, int k, double p0, double p1, double p2,
                                                 double p3) {
  (void)d, (void)k, (void)p0, (void)p1, (void)p2, (void)p3;
}
#endif

static void present_probe(double ring, double upload_s, double drawable, double encode_s) {
  if (present_probing < 0) {
    const char *v = invar_getenv("INVAR_PROBE");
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

// What window `wid` kept let go of, as it closes, without waiting for the presenting queue unless it is drawing this
// window's frame now (present_drawing_wid): another window's frame there may wait a refresh or two for a drawable, and
// the main thread waiting with it would make that window miss its next. The frame it handed over and not yet drawn is
// taken back (its job, still queued, then finds none); bumps monotonic `win_ad_rb_epoch[wid]` (stored outside
// MBRenderWin so `*w` reset never writes 0 under an in-flight completion handler) and cancels pending retry callbacks.
// What the screen did with its frames is let go of on the queue after (asynchronously, win_wind_owed): before any
// frame of a window given the slot next is drawn there, and a frame drawn on the main thread drains the queue first.
// The reset of `*w` is made under present_mu, as glass_free on the queue resets every window's glass state.
void mb_render_forget(int wid) {
  gpu3d_batch_flush();
  if (wid <= 0 || wid >= MB_WINS) return;
  int trace = frame_trace_on();
  double t0 = trace ? CACurrentMediaTime() : 0;
  MBRenderWin *w = &render_wins[wid];
  __attribute__((objc_precise_lifetime)) MBFrame *dropped = nil;
  os_unfair_lock_lock(&present_mu);
  dropped = w->pending;
  w->pending = nil;
  w->queued = 0;
  int need_drain = present_drawing_wid == wid;
  win_wind_owed[wid] = 1;
  os_unfair_lock_unlock(&present_mu);
  // (outside present_mu: its buffer's given back to the pool, which takes it)
  dropped = nil;
  if (need_drain) present_drain();
  atomic_fetch_add(&win_ad_rb_epoch[wid], 1);
  // (its read back ring slots free for the window given its place at once: a handler late for this one holds a token
  // no slot holds any more, and gives nothing back; nor are its slots' serials taken for the next window's)
  for (int i = 0; i < MB_AD_RB_N; i++) atomic_store(&win_ad_rb_busy[wid][i], 0);
  for (int i = 0; i < MB_ADAPTIVE_MAX; i++) atomic_store(&win_ad_conv_serial[wid][i], 0);
  // (before the reset of `*w` under present_mu and the retry's cancel under gpu_retry_mu: gpu_record_frame and
  // gpu_schedule_retry_for look at it under those locks)
  atomic_fetch_add(&win_forget_epoch[wid], 1);
  atomic_fetch_and(&glass_lost_asked, ~(1u << wid));
  os_unfair_lock_lock(&gpu_retry_mu);
  gpu_retry_state[wid].due_us = 0;
  gpu_retry_state[wid].gen++;
  os_unfair_lock_unlock(&gpu_retry_mu);
  // (what the screen did with its frames let go of on the presenting queue, which alone keeps them; no handler late for
  // one of its drawables finds the window again, nor writes into the table of the window given its slot)
  atomic_store_explicit(&win_layer_id[wid], 0, memory_order_release);
  win_want_drawable_size[wid] = CGSizeZero;
  win_drawable_size_pending[wid] = 0;
  retry_with_tx[wid] = 0;
  pending_drop_lat[wid] = -1;
  pending_drop_lat_has[wid] = 0;
  if (present_q) {
    present_q_run_async(^{
      forget_wind_down(wid);
    });
  }
  // (its last frame let go of first, given back to the pool once no frame holds it; the reset after releases the rest,
  // each of its objects held by `gone` till after the lock, so nothing is freed under it)
  last_set(w, nil);
  {
    enum { GONE_N = 4 + 2 + 1 + 2 * MB_AD_RB_N + 2 + 1 };
    __attribute__((objc_precise_lifetime)) id gone[GONE_N];
    int g = 0;
    os_unfair_lock_lock(&present_mu);
    gone[g++] = tx_drawable_gates[wid];
    tx_drawable_gates[wid] = nil;
    gone[g++] = w->layer;
    gone[g++] = w->cv;
    gone[g++] = w->pending;
    gone[g++] = w->last_buf;
    for (int i = 0; i < 2; i++) gone[g++] = w->ad_tex[i];
    gone[g++] = w->ad_peak_tex;
    for (int i = 0; i < MB_AD_RB_N; i++) {
      gone[g++] = w->ad_rb[i];
      gone[g++] = w->ad_rb_tex[i];
    }
    for (int i = 0; i < 2; i++) gone[g++] = w->veil_tex[i];
    // (its frames' serials go on: a read back late for this window, past its epoch check as the slot is let go of,
    // writes a serial below any frame of the next one's, never taken for its settling ended)
    *w = (MBRenderWin){.w = 800, .h = 600, .scale = 2, .ad_rb_cur = -1, .ad_frame_serial = w->ad_frame_serial};
    atomic_store_explicit(&w->waiting_drawable, 0, memory_order_release);
    os_unfair_lock_unlock(&present_mu);
    for (int i = 0; i < g; i++) gone[i] = nil;
  }
  if (trace) fprintf(stderr, "invar.trace forget wid=%d drained=%d ms=%.3f\n", wid, need_drain,
                     (CACurrentMediaTime() - t0) * 1000.0);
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
  atlas_grow_refused_side[0] = atlas_grow_refused_side[1] = 0;
  // (as atlas_initial makes it again: the full side where it had pages, the initial one where a single page)
  for (int c = 0; c < 2; c++) atlas_side_now[c] = atomic_load(&atlas_held[c]) > 1 ? atlas_occ_side(c) : 0;
#endif
  if (gone) atlas_trims++;
}

void mb_render_trim(void) {
  gpu3d_batch_flush();
  // (the window's last frame, kept for snapshots and to compare the next with: the main thread's alone, each frame on
  // the queue drawn from a copy of its own; the next frame after is drawn whole, as the canvas is gone)
  // (its buffer given back to the pool where no frame holds it, emptied below with the rest)
  last_set(rw, nil);
  last_count = 0;
  // (the window itself may be trimmed already, by mb_render_trim_window as it was hidden last of all: what windows
  // share still given back then; the pool emptied first of the buffer the last frame just gave it)
  // An embedded run's slot 0 has no layer. It still returns the shared resources after the last surface detaches.
  int layer_trimmed = !mlayer || CGSizeEqualToSize(mlayer.drawableSize, CGSizeMake(1, 1));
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
  int wid = (int)(rw - render_wins);
  if (wid >= 0 && wid < MB_WINS && tx_gate_busy(wid)) return;
  if (wid >= 0 && wid < MB_WINS) win_drawable_size_pending[wid] = 0;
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
  gpu3d_batch_flush();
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
  int trim_wid = (int)(rw - render_wins);
  if (trim_wid < 0 || trim_wid >= MB_WINS || !tx_gate_busy(trim_wid)) {
    if (trim_wid >= 0 && trim_wid < MB_WINS) win_drawable_size_pending[trim_wid] = 0;
    [CATransaction begin];
    [CATransaction setDisableActions:YES];
    mlayer.drawableSize = CGSizeMake(1, 1);
    [CATransaction commit];
  }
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

// Non-zero while any window has a frame queued for or actively drawing on present_q (under present_mu, matching
// present_job's single handoff from w->queued = 1 to present_drawing_wid = wid).
static int present_frames_busy(void) {
  int busy = 0;
  os_unfair_lock_lock(&present_mu);
  if (present_drawing_wid >= 0) {
    busy = 1;
  } else {
    for (int i = 0; i < MB_WINS; i++) {
      if (render_wins[i].queued) {
        busy = 1;
        break;
      }
    }
  }
  os_unfair_lock_unlock(&present_mu);
  return busy;
}

// Schedules cb(ctx) on the main queue after work already queued on present_q finishes. When present_q has no queued
// or drawing frames but a submitted GPU command buffer still holds an inflight permit, wait 16 ms before retrying to
// avoid spinning the main thread while waiting for Metal's completion handler.
void mb_render_after_present(void (*cb)(void *), void *ctx) {
  if (!cb) return;
  if (present_q) {
    if (!present_frames_busy() &&
        (atomic_load_explicit(&inflight_out, memory_order_acquire) > 0 || any_tx_gate_busy())) {
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 16 * NSEC_PER_MSEC), present_q, ^{
        dispatch_async(dispatch_get_main_queue(), ^{
          cb(ctx);
        });
      });
      return;
    }
    dispatch_async(present_q, ^{
      dispatch_async(dispatch_get_main_queue(), ^{
        cb(ctx);
      });
    });
    return;
  }
  dispatch_async(dispatch_get_main_queue(), ^{
    cb(ctx);
  });
}

// Trims the active window's own buffers without blocking on another window's in-flight frame or GPU permit.
// Returns 1 if trimmed (or already trimmed / no layer), 0 if present_q has a frame queued/drawing or a GPU permit is
// still out.
int mb_render_try_trim_window(void) {
  if (!mlayer || CGSizeEqualToSize(mlayer.drawableSize, CGSizeMake(1, 1))) return 1;
  if (tx_gate_busy((int)(rw - render_wins))) return 0;
  if (present_frames_busy()) return 0;
  if (atomic_load_explicit(&inflight_out, memory_order_acquire) > 0) return 0;
  mb_render_trim_window();
  return 1;
}

// iOS background entry: block new drawable acquisitions/command buffers immediately so no background-rejected command
// buffer can replace CAMetalLayer's front buffer with an unrendered (#FF00FF) IOSurface or poison glass cache slots,
// wait (bounded) for already-committed foreground GPU work so SpringBoard Watchdog (`0x8badf00d`) is never tripped under
// GPU contention, and release offscreen glass/canvas/ring/readback buffers while preserving drawableSize so SpringBoard
// keeps the last valid full-size App Switcher snapshot.
void mb_render_background(void) {
  gpu3d_batch_flush();
  if (atomic_exchange(&render_bg, 1)) return;
  mb_gpu3d_exec_jobs_hold(&gpu3d_exec);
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
      atomic_store(&glass_lost_asked, 0);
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

static void gpu3d_tell_owed(void);
void mb_render_foreground(void) {
  if (!atomic_exchange(&render_bg, 0)) return;
  mb_gpu3d_exec_jobs_resume(&gpu3d_exec);
  present_drain();
  glass_forget();
  // (after what the app is doing now: it may be in the middle of a frame)
  dispatch_async(dispatch_get_main_queue(), ^{ gpu3d_tell_owed(); });
  atomic_store_explicit(&gpu_unhealthy_until_us, 0, memory_order_relaxed);
  atomic_store(&glass_lost_asked, 0);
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
// Bound to the window that was in the slot at epoch `fep` (win_forget_epoch): mb_render_forget bumps the epoch before it
// bumps `gen` under gpu_retry_mu, so a caller late for a window let go of either finds the epoch moved here or has its
// retry cancelled by that bump; never one asked of the window given the slot since. `backoff_us` is the window's back-off
// as the caller read it where it may (under present_mu off the main thread and present_q: never `*win` here, which
// mb_render_forget may be resetting); `*win` is read only in the block on the main queue, after its gen and epoch.
static void gpu_schedule_retry_for(MBRenderWin *win, uint64_t delay_ms, uint64_t backoff_us, unsigned fep) {
  if (!win || atomic_load(&render_bg)) return;
  ptrdiff_t wid = win - render_wins;
  if (wid < 0 || wid >= MB_WINS) return;
  uint64_t now_us = (uint64_t)(CACurrentMediaTime() * 1e6);
  uint64_t target_us = now_us + delay_ms * 1000ULL;
  if (backoff_us > 0 && backoff_us + 1000ULL > target_us) target_us = backoff_us + 1000ULL;
  os_unfair_lock_lock(&gpu_retry_mu);
  if (atomic_load(&win_forget_epoch[wid]) != fep ||
      (gpu_retry_state[wid].due_us != 0 && target_us <= gpu_retry_state[wid].due_us)) {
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
    if (gpu_retry_state[wid].gen != gen || atomic_load(&win_forget_epoch[wid]) != fep) {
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
      gpu_schedule_retry_for(win, rem_ms, b_us, fep);
      return;
    }
    if (retry_hook) retry_hook((int)wid);
    else mb_host_gpu_failed();
  });
}

// (the window in the slot now: the presenting queue's and the main thread's frames, of the window they draw)
static void gpu_schedule_retry(MBRenderWin *win, uint64_t delay_ms) {
  ptrdiff_t wid = win ? win - render_wins : -1;
  if (wid < 0 || wid >= MB_WINS) return;
  gpu_schedule_retry_for(win, delay_ms, atomic_load(&win->gpu_backoff_until_us), atomic_load(&win_forget_epoch[wid]));
}

// A frame's outcome (its completed handler's, on Metal's thread) recorded on window `wid` only while the window it was
// made for (epoch `fep`) is still in its slot: the epoch looked at and the window's failure or back-off written in one
// hold of present_mu, which mb_render_forget's reset of the slot takes after it bumps the epoch, so the outcome of a
// window let go of is neither written over the reset nor carried into the window given the slot since. The unhealthy
// mark and the retry (dispatch_after, the host's hooks) are asked after, outside the lock, the retry bound to `fep`.
// Success keeps gpu_unhealthy_until_us active until its bounded window expires naturally (avoiding 1-frame
// solid->glass->OOM oscillation when a solid fallback frame succeeds only because glass textures were skipped).
static void gpu_record_frame(int wid, unsigned fep, int cb_failed) {
  if (wid < 0 || wid >= MB_WINS) return;
  MBRenderWin *win = &render_wins[wid];
  uint64_t delay_ms = 0, backoff_us = 0;
  os_unfair_lock_lock(&present_mu);
  int alive = atomic_load_explicit(&win_forget_epoch[wid], memory_order_relaxed) == fep;
  if (alive && cb_failed) {
    atomic_store(&win->gpu_failed, 1);
    atomic_store(&win->missed, 1);
    int streak = atomic_fetch_add(&win->gpu_fail_streak, 1) + 1;
    delay_ms = gpu_backoff_delay_ms(streak);
    uint64_t until_us = (uint64_t)(CACurrentMediaTime() * 1e6) + delay_ms * 1000ULL;
    uint64_t prev = atomic_load(&win->gpu_backoff_until_us);
    while (until_us > prev && !atomic_compare_exchange_weak(&win->gpu_backoff_until_us, &prev, until_us)) {}
    backoff_us = until_us > prev ? until_us : prev;
  } else if (alive) {
    atomic_store(&win->gpu_fail_streak, 0);
    atomic_store(&win->gpu_backoff_until_us, 0);
  }
  os_unfair_lock_unlock(&present_mu);
  if (!alive || !cb_failed) return;
  gpu_mark_unhealthy();
  gpu_schedule_retry_for(win, delay_ms, backoff_us, fep);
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

// glass_free, a frame of window `failed` out of memory. Another window whose glass was easing out loses its state part
// way, and nothing else would ask the frame that ends it: its next frame is drawn whole, never let go of as the one
// shown, and is asked for once while the GPU stays unhealthy (gpu_mark_unhealthy, moved on by each failure), so windows
// out of memory over and over never keep asking frames of each other. What eases and is lost again meanwhile is drawn
// as that ends, with every window's frame.
static void glass_free_out_of_memory(const MBRenderWin *failed) {
  unsigned fep[MB_WINS];
  uint32_t easing = 0;
  os_unfair_lock_lock(&present_mu);
  for (int i = 0; i < MB_WINS; i++) {
    fep[i] = atomic_load(&win_forget_epoch[i]);
    if (&render_wins[i] != failed && atomic_load(&render_wins[i].ad_settling)) easing |= 1u << i;
  }
  os_unfair_lock_unlock(&present_mu);
  glass_free();
  for (int i = 0; easing >> i; i++) {
    if (!(easing >> i & 1u)) continue;
    os_unfair_lock_lock(&present_mu);
    int alive = atomic_load(&win_forget_epoch[i]) == fep[i];
    if (alive) {
      render_wins[i].cv_ok = 0;
      atomic_store(&render_wins[i].missed, 1);
    }
    os_unfair_lock_unlock(&present_mu);
    if (alive && !(atomic_fetch_or(&glass_lost_asked, 1u << i) >> i & 1u))
      gpu_schedule_retry_for(&render_wins[i], gpu_backoff_delay_ms(1), 0, fep[i]);
  }
}

// Unified dropped-frame exit: invalidates the retained canvas so any dirty rects from the dropped frame cannot be lost
// on subsequent partial redraws, optionally frees transient caches on OOM, returns the held `inflight` permit when
// `release_permit` is set, and schedules a host redraw so even an idle app recovers automatically.
static int drop_frame(MBRenderWin *w, int release_permit, int oom, int why) {
  MB_TEST_WHY("  window %d: dropped, %s%s\n", (int)(w - render_wins), why == DROP_BUSY ? "busy" : "no resource",
              oom ? ", out of memory" : "");
  if (oom) {
    glass_free_out_of_memory(w);
    glass_idle_frames = 0;
    read_tex = nil;
  }
  at_texs = NULL;
  at_through_n = 0;
  at_clear_bg = 0;
  at_win = NULL;
  at_frame_no_glass = 0;
  at_frame_no_veil = 0;
  w->cv_ok = 0;
  slots_invalidate();
  atomic_store(&w->missed, 1);
  atomic_fetch_add_explicit(why == DROP_BUSY ? &present_busy : &present_resource_failed, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&present_dropped, 1, memory_order_relaxed);
  if (release_permit && inflight) {
    dispatch_semaphore_signal(inflight);
    atomic_fetch_sub_explicit(&inflight_out, 1, memory_order_release);
  }
  int ds = atomic_fetch_add(&w->drop_streak, 1) + 1;
  if (oom) gpu_mark_unhealthy();
  gpu_schedule_retry(w, gpu_backoff_delay_ms(ds));
  return 0;
}

// Main-thread fast-drop when `present_q` or `tx_drawable_q` is still busy: resets dirty/shown state so the retry
// frame draws whole instead of splicing stale canvas with newer `last_buf`. Leaves `cv_ok` untouched because an
// in-flight `present_job` on `present_q` may still be reading or writing it.
static int tx_busy_drop_frame(MBRenderWin *w) {
  MB_TEST_WHY("  window %d: dropped, tx busy\n", (int)(w - render_wins));
  w->win_shown_ok = 0;
  w->said.told = 1;
  w->said.whole = 1;
  atomic_store(&w->missed, 1);
  atomic_fetch_add_explicit(&present_busy, 1, memory_order_relaxed);
  atomic_fetch_add_explicit(&present_dropped, 1, memory_order_relaxed);
  int ds = atomic_fetch_add(&w->drop_streak, 1) + 1;
  gpu_schedule_retry(w, gpu_backoff_delay_ms(ds));
  return 0;
}

// Shared early-abort cleanup for `draw_frame_tx` after `draw_parts` may have armed `w->ad_rb_cur` / `ccb_join`.
// Detaches the readback slot synchronously and hands its busy token to `ccb_join` so the slot is released only after
// the already-committed canvas command buffer finishes (safe even if `mb_render_forget` clears the token first).
static int abort_frame_with_join(MBRenderWin *w, MBFrameJoin *ccb_join, NSString *err, int why, int oom) {
  atomic_uint *rb_busy = NULL;
  unsigned rb_tok = 0;
  if (w && w->ad_rb_cur >= 0) {
    rb_busy = ad_rb_busy_slot(w, w->ad_rb_cur);
    rb_tok = w->ad_rb_cur_tok;
    w->ad_rb_cur = -1;
    w->ad_rb_cur_tok = 0;
    w->ad_track_mask = 0;
  }
  if (ccb_join) {
    dispatch_semaphore_t sem = inflight;
    ccb_join->frame_done = ^(const MBFrameDone *fd) {
      (void)fd;
      if (rb_busy) ad_rb_give(rb_busy, rb_tok);
      if (sem) {
        dispatch_semaphore_signal(sem);
        atomic_fetch_sub_explicit(&inflight_out, 1, memory_order_release);
      }
    };
    mb_frame_join_record_pcb(ccb_join, MTLCommandBufferStatusError, err, 0.0, 0, 0.0);
    return drop_frame(w, 0, oom, why);
  }
  if (rb_busy) ad_rb_give(rb_busy, rb_tok);
  return drop_frame(w, 1, oom, why);
}

// Frame `fr` drawn for window `w` and presented: on present_q, or on the main thread once the queue is drained (`tx`:
// presented with the main thread's Core Animation transaction, once its commands are scheduled, as Core Animation
// asks; `check`: INVAR_PARTIAL_CHECK's comparison after). Returns whether it had a drawable.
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

// (INVAR_MAC_FRAME_TRACE) A frame's `presented` line, said as its drawable's presented handler is called (`told`, s):
// its showing (`at`, presentedTime) against the link's target it was made for (`target`, s; 0 when no display link
// target was given, e.g. external tick, embed mode or resize). A display that gives no presentedTime (a virtual one:
// a headless Mac's dummy screen, a remote desktop's; a screen locked) says 0 for every frame: the line still said,
// `presented=0`, never dropped, so a trace without a showing time is told apart from frames never presented.
#if MB_PS_SHOWN
#ifdef MB_RENDER_TEST_HOOKS
static atomic_int frame_trace_test_lines;
static char frame_trace_test_last[192];
static os_unfair_lock frame_trace_test_mu = OS_UNFAIR_LOCK_INIT;
#endif
static void frame_trace_presented(int wid, long long fid, double at, double told, double target) {
  char line[192] = {0};
  if (target > 0) {
    if (at > 0)
      snprintf(line, sizeof line, "invar.trace presented wid=%d fid=%lld presented=%.3f target=%.3f delta=%.3f\n", wid,
               fid, at * 1000.0, target * 1000.0, (at - target) * 1000.0);
    else
      snprintf(line, sizeof line,
               "invar.trace presented wid=%d fid=%lld presented=0 target=%.3f told=%.3f told_delta=%.3f\n", wid, fid,
               target * 1000.0, told * 1000.0, (told - target) * 1000.0);
  } else if (at > 0) {
    snprintf(line, sizeof line, "invar.trace presented wid=%d fid=%lld presented=%.3f target=0.000\n", wid, fid,
             at * 1000.0);
  } else {
    snprintf(line, sizeof line, "invar.trace presented wid=%d fid=%lld presented=0 target=0.000 told=%.3f\n", wid, fid,
             told * 1000.0);
  }
  fputs(line, stderr);
#ifdef MB_RENDER_TEST_HOOKS
  os_unfair_lock_lock(&frame_trace_test_mu);
  strlcpy(frame_trace_test_last, line, sizeof frame_trace_test_last);
  atomic_fetch_add(&frame_trace_test_lines, 1);
  os_unfair_lock_unlock(&frame_trace_test_mu);
#endif
}
#endif

#ifdef MB_RENDER_TEST_HOOKS
// (the frames timed and kept for their showing, counted for the tests; the presented handler left off, the tests saying
// what the display said themselves)
static atomic_int ps_test_submitted;
static int ps_test_no_handler;
static atomic_int mb_test_single_cb_partial_hits;
#endif

static void mb_frame_join_complete_ccb(MBFrameJoin *join, int wid, id<MTLCommandBuffer> done) {
  (void)wid;
  int st = (int)done.status;
  int bad = 0;
  double g_sec = (st == MTLCommandBufferStatusCompleted) ? apple_cb_gpu_sec(done, &bad) : 0.0;
  NSString *err = (st != MTLCommandBufferStatusCompleted) ? [done.error.localizedDescription copy] : nil;
#ifdef MB_RENDER_TEST_HOOKS
  if (st == MTLCommandBufferStatusCompleted && atomic_load(&mb_test_ccb_fail) > 0 &&
      atomic_fetch_sub(&mb_test_ccb_fail, 1) > 0) {
    st = MTLCommandBufferStatusError;
    err = @"simulated canvas command buffer failure";
    g_sec = 0.0;
    bad = 0;
  }
  ccb_defer_fn defer = atomic_load_explicit(&mb_test_ccb_defer, memory_order_acquire);
  if (defer) {
    int d_st = st, d_bad = bad;
    double d_gsec = g_sec;
    NSString *d_err = err;
    if (defer(wid, ^{ mb_frame_join_record_ccb(join, d_st, d_err, d_gsec, d_bad); })) return;
  }
#endif
  mb_frame_join_record_ccb(join, st, err, g_sec, bad);
}

static int draw_frame_tx(MBRenderWin *w, MBFrame *fr, int tx, int check, int set_opaque, uint64_t deadline_ns) {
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
  int track = MB_PS_SHOWN && !tx && fr->held_till <= 0 && fr->top_hz > 60.0;
  int64_t cpu0 = track ? ps_cpu_ns() : -1;
  int ps_wid = (int)(w - render_wins);
  if (!partial_checking() && tx_gate_busy(ps_wid)) return drop_frame(w, 0, 0, DROP_BUSY);
  // Poll earlier frames on the presenting queue even if this frame won't be tracked.
  if (!tx && !atomic_load(&render_bg)) ps_poll(ps_wid, p0);
  int wait_ms = tx ? inflight_wait_tx_ms : inflight_wait_frame_ms;
  dispatch_time_t wait_dl = dispatch_time(DISPATCH_TIME_NOW, (int64_t)((uint64_t)(wait_ms > 0 ? wait_ms : 0) * NSEC_PER_MSEC));
  if (inflight) {
    if (dispatch_semaphore_wait(inflight, wait_dl) != 0) return drop_frame(w, 0, 0, DROP_BUSY);
    atomic_fetch_add_explicit(&inflight_out, 1, memory_order_release);
  }
  if (atomic_load(&render_bg)) {
    if (inflight) {
      dispatch_semaphore_signal(inflight);
      atomic_fetch_sub_explicit(&inflight_out, 1, memory_order_release);
    }
    return 0;
  }
  double p1 = CACurrentMediaTime();
  if (!atlas_flush_budget(fr->atlas_seq, 1, tx ? inflight_wait_tx_ms : inflight_wait_atlas_ms))
    return drop_frame(w, 1, 0, DROP_BUSY);
  // Whether a frame before this one failed on the GPU: looked at after the waits above, as a frame they wait for may be
  // the one. This one, drawn whole, makes up for it, so both marks of it are taken back in one hold of present_mu, as
  // they were made (gpu_record_frame): `missed` left on would say that this frame was not shown.
  os_unfair_lock_lock(&present_mu);
  int failed_before = atomic_exchange(&w->gpu_failed, 0);
  if (failed_before) atomic_store(&w->missed, 0);
  os_unfair_lock_unlock(&present_mu);
  if (failed_before) {
    slots_invalidate();
    slots_drop_textures();
    ad_forget(w);
    w->cv_ok = 0;
    fr->parts.told = 1;
    fr->parts.whole = 1;
  }
  at_w = fr->w;
  at_h = fr->h;
  at_scale = fr->scale;
  at_texs = fr->texs.n ? &fr->texs : NULL;
  at_through_n = fr->through_n;
  at_clear_bg = fr->clear ? 1 : 0;
  at_win = w;
  at_gamut_p3 = fr->gamut_p3;
  at_frame_no_glass = !fr->glass;
  at_frame_no_veil = !fr->has_veil && !w->veil_any_active;
  memcpy(at_through_tid, fr->through_tid, sizeof at_through_tid);
  double ad_dt = ad_next_dt(w);
  uint64_t ad_serial = ++w->ad_frame_serial;
  ad_begin_frame(w, ad_dt, ad_serial);
  int32_t count = fr->count;
  double r = fr->bg[0], g = fr->bg[1], b = fr->bg[2];
  double ga = fr->clear ? 0 : 1;
  if (fr->clear) r = g = b = 0;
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
  int defer_ring = single_cb_partial && !MB_ENC_PLAIN && at_frame_no_veil &&
                   !(fr->scan_flags & (MB_SCAN_GLASS | MB_SCAN_POS_TEX | MB_SCAN_VEIL | MB_SCAN_BLUR_LAYER));
  id<MTLBuffer> buf = nil;
  if (!defer_ring) {
    buf = ring_put(fr->inst, count, r, g, b, (float)ga);
    if (!buf) return drop_frame(w, 1, 1, DROP_RESOURCE);
  }
  double e0 = CACurrentMediaTime(), late_upload = 0;
  // drawn into the canvas and committed before asking for the drawable, so the GPU draws the canvas while nextDrawable
  // waits on the swapchain and the drawable is held only for the final copy; a drawable of another size than the
  // canvas (a resize between) redraws the canvas at that size before copying. Non-glass partial frames with a valid
  // canvas defer draw_parts into `pcb` after nextDrawable so the whole frame takes a single command buffer and commit.
  int checked = 0;
  int frame_degraded = 0;
  // (held while the frame's textures are drawn from, let go of by each way out)
  __attribute__((cleanup(frame_texs_unlock))) os_unfair_lock_t texs_held = NULL;
  id<MTLCommandBuffer> cb = nil;
  // (shared completion join for the committed canvas command buffer; nil when the frame uses only `pcb`)
  MBFrameJoin *ccb_join = nil;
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
        if (at_texs) os_unfair_lock_lock(texs_held = &frame_texs_mu);
        checked = draw_parts(cb, w->cv, buf, count, r, g, b, ga, w->cv_ok, &fr->parts, ad_dt, ad_serial);
        frame_degraded |= draw_parts_degraded;
        w->cv_ok = frame_degraded ? 0 : 1;
        if (at_texs) MB_TEST_AT(MB_TEST_READING);
        if (checked != 0) {
          ccb_join = mb_frame_join_new();
          int ccb_wid = (int)(w - render_wins);
          [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
            mb_frame_join_complete_ccb(ccb_join, ccb_wid, done);
          }];
          [cb commit];
        }
        // (a layer written while the drawable is waited for costs no copy; where the drawable is known to be of another
        // size, the frame is still to be drawn again)
        CGSize ds = w->layer.drawableSize;
        if (texs_held && !check && (int)ds.width == tw && (int)ds.height == th) {
          os_unfair_lock_lock(&present_mu);
          if (present_drawing_fr == fr) fr->texs_state = MB_TEXS_DRAWN;
          os_unfair_lock_unlock(&present_mu);
        }
        frame_texs_unlock(&texs_held);
      }
    }
  }
  double p2 = CACurrentMediaTime();
  // (the presenting queue's wait on the swapchain told the main thread, which builds no frame that would only take
  // this one's place meanwhile: mb_render_present_busy_of. A frame drawn in the main thread's transaction is not)
  if (!tx) atomic_store_explicit(&w->waiting_drawable, 1, memory_order_release);
  MB_TEST_AT(MB_TEST_DRAWABLE);
  int tx_timed_out = 0;
  id<CAMetalDrawable> drawable = nil;
  if (!partial_checking()) {
    uint64_t dl = deadline_ns ? deadline_ns : tx_deadline_after_ms(tx_drawable_wait_ms);
    drawable = tx_acquire_drawable(w, ps_wid, dl, &tx_timed_out);
  } else {
#ifdef MB_RENDER_TEST_HOOKS
    atomic_fetch_add_explicit(&mb_test_drawable_calls, 1, memory_order_relaxed);
#endif
    drawable = [w->layer nextDrawable];
  }
  if (!tx) atomic_store_explicit(&w->waiting_drawable, 0, memory_order_release);
#ifdef MB_RENDER_TEST_HOOKS
  if (drawable && atomic_load(&mb_test_no_drawable) > 0 && atomic_fetch_sub(&mb_test_no_drawable, 1) > 0) drawable = nil;
#endif
  double p3 = CACurrentMediaTime();
  id<MTLCommandBuffer> pcb = [queue commandBuffer];
#ifdef MB_RENDER_TEST_HOOKS
  if (pcb && atomic_load(&mb_test_pcb_nil) > 0 && atomic_fetch_sub(&mb_test_pcb_nil, 1) > 0) pcb = nil;
#endif
  if (!pcb) return abort_frame_with_join(w, ccb_join, @"commandBuffer returned nil", DROP_RESOURCE, 0);
  if (at_texs) os_unfair_lock_lock(texs_held = &frame_texs_mu);
  if (drawable && direct) {
    encode(pcb, drawable.texture, mpipe, buf, count, r, g, b, ga, NULL, ad_dt, ad_serial);
    pictures_missing = encode_missing;
    frame_degraded |= encode_degraded;
  } else if (drawable) {
    int dw = (int)drawable.texture.width, dh = (int)drawable.texture.height;
    if (dw != tw || dh != th || !w->cv || (int)w->cv.width != dw || (int)w->cv.height != dh) {
      os_unfair_lock_lock(&present_mu);
      int gone = fr->texs_state == MB_TEXS_GONE;
      fr->texs_state = MB_TEXS_NEEDED;
      os_unfair_lock_unlock(&present_mu);
      // (resized in that very wait and a layer of it written: not shown with the newer picture, a new frame asked for)
      if (gone) return abort_frame_with_join(w, ccb_join, @"frame superseded during resize", DROP_BUSY, 0);
      if (defer_ring) {
        double start = CACurrentMediaTime();
        buf = ring_put(fr->inst, count, r, g, b, (float)ga);
        late_upload = CACurrentMediaTime() - start;
        if (!buf) return abort_frame_with_join(w, ccb_join, @"ring buffer allocation failed", DROP_RESOURCE, 1);
      }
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
      if (!defer_ring) {
        checked = draw_parts(pcb, w->cv, buf, count, r, g, b, ga, w->cv_ok, &fr->parts, ad_dt, ad_serial);
        frame_degraded |= draw_parts_degraded;
      } else {
        MBDirty expanded = fr->parts;
        mb_parts_cut_to(expanded.r, &expanded.n, tw / at_scale, th / at_scale);
        MTLScissorRect parts[MB_PARTS];
        checked = take_parts(&expanded, tw, th, w->cv_ok, parts);
        if (checked != 0) {
          int32_t kept = count;
          double start = CACurrentMediaTime();
          if (checked < 0) {
            buf = ring_put(fr->inst, count, r, g, b, (float)ga);
          } else {
            int x0 = tw, y0 = th, x1 = 0, y1 = 0;
            for (int i = 0; i < checked; i++) {
              MTLScissorRect p = parts[i];
              x0 = MIN(x0, (int)p.x);
              y0 = MIN(y0, (int)p.y);
              x1 = MAX(x1, (int)(p.x + p.width));
              y1 = MAX(y1, (int)(p.y + p.height));
            }
            float sx = at_w > 0 ? (float)tw / (float)at_w : (float)at_scale;
            float sy = at_h > 0 ? (float)th / (float)at_h : (float)at_scale;
            buf = ring_put_parts(fr->inst, count, sx, sy, x0, y0, x1, y1, r, g, b, (float)ga, &kept);
          }
          late_upload = CACurrentMediaTime() - start;
          if (!buf) return abort_frame_with_join(w, ccb_join, @"ring buffer allocation failed", DROP_RESOURCE, 1);
          donor_plan_ok = donor_elig_n = donor_delegated_count = 0;
          donor_plan_ready = 1;
          damage_pins.mask = 0;
          encode_rects(pcb, w->cv, mpipe, buf, kept, r, g, b, ga, checked < 0 ? NULL : parts, checked, ad_dt, ad_serial);
          damage_pins.mask = 0;
          donor_plan_ready = 0;
          pictures_missing = encode_missing;
          frame_degraded |= encode_degraded;
        }
      }
      w->cv_ok = frame_degraded ? 0 : 1;
#ifdef MB_RENDER_TEST_HOOKS
      atomic_fetch_add(&mb_test_single_cb_partial_hits, 1);
#endif
    }
    if (drawable && !direct && w->cv) copy_to_drawable(pcb, w->cv, drawable.texture);
  }
  if (frame_degraded) {
    MB_TEST_WHY("  window %d: drawn without some of its glass\n", (int)(w - render_wins));
    w->cv_ok = 0;
    slots_invalidate();
    atomic_store(&w->missed, 1);
    int ds = atomic_fetch_add(&w->drop_streak, 1) + 1;
    gpu_mark_unhealthy();
    gpu_schedule_retry(w, gpu_backoff_delay_ms(ds));
  } else if (!drawable) {
    MB_TEST_WHY("  window %d: no drawable after %.1f ms\n", (int)(w - render_wins), (p3 - p2) * 1e3);
    if (single_cb_partial || tx || tx_timed_out) w->cv_ok = 0;
    slots_invalidate();
    atomic_store(&w->missed, 1);
    int ds = atomic_fetch_add(&w->drop_streak, 1) + 1;
    gpu_schedule_retry(w, gpu_backoff_delay_ms(ds));
  } else {
    atomic_store(&w->drop_streak, 0);
  }
  ad_finalize_frame(w, direct || checked < 0, ad_serial);
  // (the state's read back after all the frame draws: joined with `ccb_join` when the canvas had its own command buffer)
  ad_rb_finish(pcb, ccb_join, w, ad_serial);
  at_win = NULL;
  at_frame_no_glass = 0;
  at_frame_no_veil = 0;
  dispatch_semaphore_t sem = inflight;
  // (the frame's number for what the screen does with it, its drawable put in the window's table before it is
  // presented: present_settle.h. Only on a display faster than 60 Hz, where frames are missed: Metal keeps each
  // presented handler in an allocation of its own (one malloc_type_malloc a call, measured with dtrace on macOS 27,
  // even for a block that captures nothing), which a 60 Hz window does not pay for)
  // (a frame drawn on the main thread in its transaction, tx, is not kept: what is kept is the presenting queue's alone)
  int64_t fid = track && drawable ? ++win_ps_seq[ps_wid] : -1;
#if MB_PS_SHOWN
  if (fid >= 0)
    mb_ps_said_put(&win_ps_said[ps_wid], fid, (uint64_t)drawable.drawableID,
                   (uint64_t)(uintptr_t)(__bridge void *)drawable);
#endif
  int cb_wid = (int)(w - render_wins);
  unsigned cb_fep = (cb_wid >= 0 && cb_wid < MB_WINS) ? atomic_load_explicit(&win_forget_epoch[cb_wid], memory_order_relaxed) : 0;
  // (the host's receipt of it: only a frame with a drawable, not degraded, made for the window still in its
  // slot (its epoch as the frame was made), and said only once its commands completed, the canvas's too; a failure
  // says nothing, the frame after it (gpu_record_frame's retry) carrying the receipt again)
  uint64_t rc_ticket = fr->receipt && drawable && !frame_degraded ? fr->receipt : 0;
  unsigned rc_fep = fr->receipt_fep;
  void (^frame_done)(const MBFrameDone *) = ^(const MBFrameDone *fd) {
    int slot_alive = (cb_wid >= 0 && cb_wid < MB_WINS &&
                      atomic_load_explicit(&win_forget_epoch[cb_wid], memory_order_relaxed) == cb_fep);
    int cb_failed = !fd->pcb_ok || (fd->has_ccb && !fd->ccb_ok);
#ifdef MB_RENDER_TEST_HOOKS
    int by_test = !cb_failed && atomic_load(&mb_test_cb_fail) > 0 && atomic_fetch_sub(&mb_test_cb_fail, 1) > 0;
    if (cb_failed || by_test)
      MB_TEST_WHY("  window %d: commands failed%s, status %d (%s), its canvas's %d (%s)\n", cb_wid,
                  by_test ? " as the test asked" : "", fd->pcb_status, fd->pcb_err ?: "-",
                  fd->has_ccb ? fd->ccb_status : -1, (fd->has_ccb && fd->ccb_err) ? fd->ccb_err : "-");
    cb_failed |= by_test;
#endif
#ifdef MB_RENDER_TEST_HOOKS
    cb_gate_fn test_gate = slot_alive ? atomic_load_explicit(&cb_record_test_gate, memory_order_acquire) : NULL;
    int test_held = test_gate && test_gate(cb_wid, 0);
#endif
    if (slot_alive) gpu_record_frame(cb_wid, cb_fep, cb_failed);
#ifdef MB_RENDER_TEST_HOOKS
    if (test_held) test_gate(cb_wid, 1);
#endif
    if (!cb_failed) {
      if (slot_alive && rc_ticket) presented_say(cb_wid, rc_fep, rc_ticket);
      int bad = fd->pcb_gpu_bad || (fd->has_ccb && fd->ccb_gpu_bad);
      double g_sec = (fd->has_ccb ? fd->ccb_gpu_sec : 0.0) + fd->pcb_gpu_sec;
      // (by the frame's number, never begun again for the slot: late for a window let go of, it names no frame kept)
      if (slot_alive && fid >= 0 && fd->pcb_gpu_end > 0) mb_ps_said_gpu(&win_ps_said[cb_wid], fid, ps_ns(fd->pcb_gpu_end));
      if (!bad && isfinite(g_sec) && g_sec >= 0.0 && g_sec <= MB_APPLE_GPU_SEC_MAX) {
        atomic_store_explicit(&last_gpu, g_sec * 1000.0, memory_order_relaxed);
        if (g_sec > 0.0) atomic_fetch_add_explicit(&gpu_total_us, (uint64_t)(g_sec * 1e6 + 0.5), memory_order_relaxed);
      }
    }
    if (sem) {
      dispatch_semaphore_signal(sem);
      atomic_fetch_sub_explicit(&inflight_out, 1, memory_order_release);
    }
  };
  if (ccb_join) {
    ccb_join->frame_done = frame_done;
    [pcb addCompletedHandler:^(id<MTLCommandBuffer> done) {
      int st = (int)done.status;
      int bad = 0;
      double g_sec = (st == MTLCommandBufferStatusCompleted) ? apple_cb_gpu_sec(done, &bad) : 0.0;
      double g_end = (st == MTLCommandBufferStatusCompleted) ? done.GPUEndTime : 0.0;
      NSString *err = (st != MTLCommandBufferStatusCompleted) ? [done.error.localizedDescription copy] : nil;
#ifdef MB_RENDER_TEST_HOOKS
      pcb_arrived_fn pcb_hook = atomic_load_explicit(&mb_test_pcb_arrived, memory_order_acquire);
      mb_frame_join_record_pcb(ccb_join, st, err, g_sec, bad, g_end);
      if (pcb_hook) pcb_hook(cb_wid);
#else
      mb_frame_join_record_pcb(ccb_join, st, err, g_sec, bad, g_end);
#endif
    }];
  } else {
    [pcb addCompletedHandler:^(id<MTLCommandBuffer> done) {
      int st = (int)done.status;
      int bad = 0;
      double g_sec = (st == MTLCommandBufferStatusCompleted) ? apple_cb_gpu_sec(done, &bad) : 0.0;
      double g_end = (st == MTLCommandBufferStatusCompleted) ? done.GPUEndTime : 0.0;
      NSString *err = (st != MTLCommandBufferStatusCompleted) ? [done.error.localizedDescription copy] : nil;
      MBFrameDone fd = {
          .pcb_status = st,
          .pcb_ok = (st == MTLCommandBufferStatusCompleted),
          .pcb_gpu_bad = bad,
          .pcb_gpu_sec = g_sec,
          .pcb_gpu_end = g_end,
          .pcb_err = err ? err.UTF8String : NULL,
      };
      frame_done(&fd);
    }];
  }
  if (drawable) mb_latency_presenting(drawable, fr->lat, p0, p1, p2, p3);
#if MB_PS_SHOWN
#ifdef MB_RENDER_TEST_HOOKS
  if (ps_test_no_handler) {
  } else
#endif
  if (fid >= 0) [drawable addPresentedHandler:ps_shown];
  if (drawable && frame_trace_on()) {
    static atomic_llong frame_trace_seq;
    int t_wid = ps_wid;
    long long t_seq = atomic_fetch_add_explicit(&frame_trace_seq, 1, memory_order_relaxed) + 1;
    double t_target = fr->link.target_s;
    [drawable addPresentedHandler:^(id<MTLDrawable> d) {
      frame_trace_presented(t_wid, t_seq, d.presentedTime, CACurrentMediaTime(), t_target);
    }];
  }
#endif
  if (texs_held) MB_TEST_AT(MB_TEST_READING);
  if (drawable && tx) {
    if (set_opaque >= 0) w->layer.opaque = (BOOL)set_opaque;
    [pcb commit];
    [pcb waitUntilScheduled];
#ifdef MB_RENDER_TEST_HOOKS
    tx_present_hook_fn ph = atomic_load_explicit(&mb_test_tx_present, memory_order_acquire);
    if (ph) ph(w->layer, ps_wid);
#endif
    [drawable present];
  } else {
    // (the first of those held till one time is presented for it, and the next wait behind it: of two for one time the
    // second might never be seen)
    BOOL timed = drawable && fr->held_till > w->presented_for;
    if (timed) w->presented_for = fr->held_till;
    if (timed) [pcb presentDrawable:drawable atTime:fr->held_till];
    else if (drawable) [pcb presentDrawable:drawable];
    [pcb commit];
  }
  if (texs_held) {
    // (all it draws is committed: a layer written from now on is written after it)
    os_unfair_lock_lock(&present_mu);
    present_drawing_fr = nil;
    os_unfair_lock_unlock(&present_mu);
    frame_texs_unlock(&texs_held);
  }
  glass_idle_tick(fr->glass);
  present_drawn++;
  double p4 = CACurrentMediaTime();
  int64_t cpu1 = fid >= 0 && cpu0 >= 0 ? ps_cpu_ns() : -1;
  present_probe(p1 - p0, e0 - p1 + late_upload, p3 - p2, (p2 - e0) + fmax(0, p4 - p3 - late_upload));
  // what the screen does with it, kept till the system says (none for a frame with no drawable: it never reaches the
  // screen, its drawing counted below); where its drawing's time went, against the display's frame
  double period_s = fr->period_s > 0 ? fr->period_s : (fr->top_hz > 0 ? 1.0 / fr->top_hz : 0);
  if (fid >= 0) {
    MBPresentTracker *t = &win_ps[ps_wid];
    // The app's request for another frame is known at the next tick. Its predecessor may already have settled.
    // Keep the chain even if the link skipped a beat, independently of adjacent vsyncs (following).
    if (t->count) t->asked_next[mb_ps_slot(t, t->count - 1)] = fr->requested;
    else t->prev_asked_next = fr->requested;
    // A timer can give the trace a target, but only a display link gives the frame a deadline.
    int64_t vsync = fr->fallback ? 0 : ps_ns(fr->link.vsync_s);
    int64_t deadline = vsync > 0 ? ps_ns(fr->link.target_s) : 0;
    int64_t period = ps_ns(period_s);
    float mode = (float)fr->link.mode_hz;
    // The target is when the work is due. This window may show it one or more refreshes later.
    int64_t shows = mb_ps_expected_show(t, deadline, period, mode, fr->ps_gen);
    int64_t cpu = cpu0 >= 0 && cpu1 >= cpu0 ? cpu1 - cpu0 : -1;
    mb_ps_submit_why(t, fid, ps_ns(p0), ps_ns(p4), cpu, shows, period, (float)fr->top_hz, fr->ps_gen,
                     fr->paced || fr->is_settle, 0, fr->requested, 0, fr->following, fr->after_quiet, ps_ns(p4),
                     mode, deadline, vsync, fr->replaced);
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
  os_unfair_lock_lock(&ps_acc_mu);
  mb_ps_acc_stages(&ps_acc, ms, period_s * 1000.0, fr->period_s * 1000.0, fr->fallback);
  os_unfair_lock_unlock(&ps_acc_mu);
  if (check && checked > 0) check_part(cb, checked, w, fr, buf);
  at_texs = NULL;
  at_through_n = 0;
  at_clear_bg = 0;
  return drawable != nil;
}

static int draw_frame(MBRenderWin *w, MBFrame *fr, int tx, int check) {
  return draw_frame_tx(w, fr, tx, check, -1, 0);
}

#ifdef MB_RENDER_TEST_HOOKS
// (called on the queue as a frame's job begins, before it takes what is owed and the frame: the tests hold it there)
static void (*present_job_test_gate)(int wid);
#endif

// The frame waiting for window `w` drawn (present_q): the newest the main thread handed over.
// While it draws, the window is present_drawing_wid: a window let go of meanwhile waits for it (mb_render_forget), any
// other is let go of without waiting, its frame not yet taken (pending) taken back, so this finds none.
static void present_job(MBRenderWin *w) {
  @autoreleasepool {
    int wid = (int)(w - render_wins);
#ifdef MB_RENDER_TEST_HOOKS
    if (present_job_test_gate) present_job_test_gate(wid);
#endif
    // (what a window let go of owes and the frame taken in one hold of the lock: a window given the slot meanwhile
    // has its frame drawn only after the frames of the one before are let go of)
    os_unfair_lock_lock(&present_mu);
    int owed = win_wind_owed[wid];
    win_wind_owed[wid] = 0;
    __attribute__((objc_precise_lifetime)) MBFrame *fr = w->pending;
    w->pending = nil;
    w->queued = 0;
    int go = fr && w->layer;
    if (go) {
      atomic_store(&w->ad_drawing, 1);
      present_drawing_wid = wid;
      present_drawing_fr = fr;
    }
    os_unfair_lock_unlock(&present_mu);
    if (owed) ps_forget_clear(wid);
    // (none had: the window let go of first)
    if (!go) return;
    if (!draw_frame(w, fr, 0, 0)) atomic_store(&w->missed, 1);
    atomic_store(&w->ad_drawing, 0);
    os_unfair_lock_lock(&present_mu);
    present_drawing_wid = -1;
    present_drawing_fr = nil;
    os_unfair_lock_unlock(&present_mu);
  }
}

void mb_render_skip_hidden(void) {
  gpu3d_batch_flush();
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
  return mb_render_present_frame(inst, count, r, g, b, receipt, 0);
}

int mb_render_present_frame(const float *inst, int32_t count, double r, double g, double b, uint64_t receipt,
                            int spin_changed) {
  gpu3d_batch_flush();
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
  count = frame_instances_scan(f, inst, count, 1, &sf, vscale);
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
  int moved = mb_views_take_moved();
  int raw_moved = moved;
  // Shortly after a frame shown with the main thread's transaction (the window sized, a native view of its moved) the
  // next ones are shown with it too, where a native view is seen through them. A frame presented by itself is shown
  // when the GPU has drawn it, not in order with the transactions before and after it: between two steps of a window
  // being sized (a progress bar moved over a film's layer) it came a refresh or two off them, the canvas of one size
  // stretched over a window and a view of another. A window that rests has its frames drawn by the queue, as ever, and
  // so has one that shows no native view, whatever other windows show.
  //
  // None made while the window is held (mb_render_hold) is shown with it for that: a transaction knows no time, and what
  // it puts elsewhere under the canvas looks till then as it did. The next ones are, which lets go of those that still
  // wait then: the layer shows one a refresh, so that they and all after them would be seen a refresh late.
  int wid = (int)(rw - render_wins);
  int bounded_tx = !partial_checking();
  uint64_t tx_deadline_ns = bounded_tx ? tx_deadline_after_ms(tx_drawable_wait_ms) : 0;
  double now = CACurrentMediaTime(), held_till = mb_render_held_till(wid);
  double prev_with_tx_at = rw->with_tx_at;
  int retry_tx_now = (wid >= 0 && wid < MB_WINS && retry_with_tx[wid]) ? 1 : 0;
  if (held_till > 0) moved = 0, rw->with_tx_at = held_till;
  else if (tx_now || moved) rw->with_tx_at = now;
  else if (has_hole && now - rw->with_tx_at < tx_rest_s) moved = 1;
  int with_views = (moved || opaque_changed || spin_changed || (retry_tx_now && held_till <= 0)) && !tx_now;
  // Apply any deferred `drawableSize` change before either the tx or async path draws; if the layer or queue is still
  // busy within the shared frame budget, fast-drop cleanly and never draw against a stale drawableSize.
  if (wid >= 0 && wid < MB_WINS && win_drawable_size_pending[wid]) {
    int ready = 0;
    if (!bounded_tx) {
      present_drain();
      ready = 1;
    } else if (!tx_gate_busy(wid) && present_drain_bounded_until(tx_deadline_ns)) {
      ready = 1;
    }
    if (ready) {
      mlayer.drawableSize = win_want_drawable_size[wid];
      dsz = mlayer.drawableSize;
      shown_ok = 0;
      win_drawable_size_pending[wid] = 0;
    } else {
      int cur_lat = drop_lat_take(wid, mb_latency_built());
      drop_lat_save(wid, cur_lat);
      if (tx_now || with_views || retry_tx_now) retry_with_tx[wid] = 1;
      rw->with_tx_at = prev_with_tx_at;
      tx_busy_drop_frame(rw);
      keep_last(count, r, g, b, has_ext_tex, sf);
      shown_ok = 0;
      shown_w = vw;
      shown_h = vh;
      shown_scale = vscale;
      shown_streams = streams;
      ps_next_clear(rw);
      through_n = 0;
      mb_text_flush_ahead();
      return 0;
    }
  }
  // (the last frame handed over had no drawable: not the one shown)
  if (atomic_exchange(&rw->missed, 0)) shown_ok = 0;
  if (atomic_load(&rw->gpu_failed)) shown_ok = 0;
  uint64_t ow = atomic_load_explicit(&atlas_overwrite_seq, memory_order_relaxed);
  // (a receipt's frame is presented even if it is the one shown: what it tells is a present of its own)
  if (!raw_moved && !spin_changed && !opaque_changed && !receipt && !retry_tx_now && same_as_shown_tx(f, count, r, g, b, tx_now)) {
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
  fr->gamut_p3 = rw->gamut_p3;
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
  fr->held_till = held_till;
  fr->period_s = rw->ps_next_period_s;
  fr->link = rw->ps_next_link;
  fr->top_hz = rw->ps_top_hz;
  fr->requested = rw->ps_next_follows;
  fr->paced = rw->ps_next_paced;
  fr->fallback = rw->ps_next_fallback;
  // Compare the app's frames here, before a pending one can be replaced. On the presenting queue the same two
  // submissions can be several refreshes apart (PresentTracker distinguishes replacement from a skipped tick).
  double vsync = fr->fallback ? 0 : fr->link.vsync_s;
  double apart = vsync - rw->ps_last_vsync_s;
  fr->following = fr->requested && rw->ps_last_vsync_s > 0 && apart > 0 && apart < fr->period_s * 1.5;
  rw->ps_last_vsync_s = vsync;
  fr->after_quiet = rw->ps_quiet;
  fr->ps_gen = rw->ps_gen;
  rw->ps_quiet = 0;
  ps_next_clear(rw);
  fr->glass = glass;
  fr->scan_flags = sf;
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
  fr->lat = drop_lat_take(wid, mb_latency_built());
  through_n = 0;
  int result = 0;
  if (tx_now || with_views || partial_checking()) {
    // drawn here, in the main thread's transaction, once the queue has drawn what it holds
    @autoreleasepool {
      if (bounded_tx && (tx_gate_busy(wid) || !present_drain_bounded_until(tx_deadline_ns))) {
        drop_lat_save(wid, fr->lat);
        if (wid >= 0 && wid < MB_WINS) retry_with_tx[wid] = 1;
        rw->with_tx_at = prev_with_tx_at;
        tx_busy_drop_frame(rw);
        keep_last(count, r, g, b, has_ext_tex, sf);
        shown_ok = 0;
        result = 0;
      } else {
        if (!bounded_tx) present_drain();
        if (with_views) mlayer.presentsWithTransaction = YES;
        fr->inst = f;
        int had = draw_frame_tx(rw, fr, mlayer.presentsWithTransaction, 1,
                                opaque_changed ? (want_opaque ? 1 : 0) : -1, tx_deadline_ns);
        fr->inst = NULL;
        if (with_views) mlayer.presentsWithTransaction = NO;
        keep_last(count, r, g, b, has_ext_tex, sf);
        if (!had) {
          drop_lat_save(wid, fr->lat);
          if (wid >= 0 && wid < MB_WINS) retry_with_tx[wid] = 1;
          rw->with_tx_at = prev_with_tx_at;
          rw->said.told = 1;
          rw->said.whole = 1;
        } else if (wid >= 0 && wid < MB_WINS) {
          if (retry_tx_now) rw->with_tx_at = fmax(rw->with_tx_at, CACurrentMediaTime());
          retry_with_tx[wid] = 0;
        }
        shown_ok = had;
        result = had;
      }
    }
  } else {
    if (wid >= 0 && wid < MB_WINS && retry_tx_now) retry_with_tx[wid] = 0;
    result = 1;
    if (has_ext_tex) frame_texs(&fr->texs, f, count);
    // (the frame's floats handed over as they are, the window's last frame's buffer, read only: nothing copied)
    fr->buf = keep_last(count, r, g, b, has_ext_tex, sf);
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
    int replaced = was && !was->is_settle;
    fr->replaced = replaced;
    if (replaced) {
      atomic_fetch_add_explicit(&present_replaced, 1, memory_order_relaxed);
      atomic_fetch_add_explicit(&present_dropped, 1, memory_order_relaxed);
    }
    int go = !w->queued;
    w->queued = 1;
    os_unfair_lock_unlock(&present_mu);
    if (replaced && frame_trace_on())
      fprintf(stderr, "invar.trace replaced wid=%d merged=%d\n", (int)(w - render_wins), merged);
    was = nil;
    if (merged >= 0) mb_latency_merged(merged, lat);
    if (go) present_q_run_async(^{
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

int mb_render_present_busy_of(int wid) {
  if (wid < 0 || wid >= MB_WINS) return 0;
  MBRenderWin *w = &render_wins[wid];
  if (atomic_load_explicit(&w->waiting_drawable, memory_order_acquire) != 0) return 1;
  os_unfair_lock_lock(&present_mu);
  // (a settle step's frame is the last frame drawn again for glass easing out: the app's next frame takes its place,
  // never held back for it; a timed-out nextDrawable worker still holds tx_drawable_gates[wid]->busy)
  MBTxDrawableGate *g = tx_drawable_gates[wid];
  int gate_busy = g ? atomic_load_explicit(&g->busy, memory_order_acquire) != 0 : 0;
  int busy = (gate_busy || (w->pending != nil && !w->pending->is_settle)) ? 1 : 0;
  os_unfair_lock_unlock(&present_mu);
  return busy;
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
  gpu3d_batch_flush();
  @autoreleasepool {
    if (wid < 0 || wid >= MB_WINS || atomic_load(&render_bg)) return 0;
    MBRenderWin *w = &render_wins[wid];
    if (!w->inst || !w->layer || !w->win_shown_ok || win_drawable_size_pending[wid]) return 0;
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
    fr->scan_flags = w->last_scan_flags;
    fr->has_veil = 1;
    fr->is_settle = 1;
    fr->handed_at = CACurrentMediaTime();
    fr->held_till = mb_render_held_till(wid);
    fr->ps_gen = w->ps_gen;
    fr->parts = sd;
    fr->through_n = w->last_through_n;
    memcpy(fr->through_tid, w->last_through_tid, sizeof fr->through_tid);
    fr->atlas_seq = w->last_atlas_seq;
    fr->lat = -1;
    // (the last frame's buffer held, read only: nothing copied)
    fr->buf = w->last_buf;
    fr->inst = w->last_buf ? w->last_buf->inst : NULL;
    if (w->last_has_ext_tex) frame_texs(&fr->texs, w->inst, w->count);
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
    if (go) present_q_run_async(^{
      present_job(w);
    });
    return 1;
  }
}

// INVAR_SAFE's bands (mac_app.m), in points, and their ground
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
static void mb_gpu_log(NSString *fmt, ...) NS_FORMAT_FUNCTION(1, 2);

static uint8_t *read_of(const float *f, int32_t count, const double bg[3], double alpha, double sw, double sh,
                        double scale, int ad_mode, int *pw, int *ph) {
  if (pw) *pw = 0;
  if (ph) *ph = 0;
  present_drain();
  if (!atlas_flush(UINT64_MAX, 0)) {
    mb_gpu_log(@"apple_render: read_of failed: atlas_flush timed out (count=%d size=%dx%d)", count,
               (int)round(sw * scale), (int)round(sh * scale));
    return NULL;
  }
  at_w = sw;
  at_h = sh;
  at_scale = scale;
  at_texs = NULL;
  at_through_n = 0;
  int saved_clear_bg = at_clear_bg;
  at_clear_bg = alpha < 0.999;
  at_win = ad_mode < 0 ? NULL : rw;
  int saved_gamut_p3 = at_gamut_p3;
  at_gamut_p3 = mb_host_surface_gamut();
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
    mb_gpu_log(@"apple_render: read_of failed: read_tex %dx%d nil (count=%d)", w, h, count);
    at_gamut_p3 = saved_gamut_p3;
    at_clear_bg = saved_clear_bg;
    at_win = NULL;
    return NULL;
  }
  id<MTLBuffer> buf = mb_new_buf_bytes(f, (size_t)(count > 0 ? count : 1) * MB_INST * sizeof(float), MTLResourceStorageModeShared);
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  if (!buf || !cb) {
    mb_gpu_log(@"apple_render: read_of failed: buf=%d cb=%d (count=%d size=%dx%d)", buf != nil, cb != nil, count, w, h);
    at_gamut_p3 = saved_gamut_p3;
    at_clear_bg = saved_clear_bg;
    at_win = NULL;
    return NULL;
  }
  atomic_store_explicit(&kinds_waited, 1, memory_order_relaxed);
  encode(cb, tex, rpipe_off, buf, count, bg[0], bg[1], bg[2], alpha, NULL, ad_dt, ad_serial);
  atomic_store_explicit(&kinds_waited, 0, memory_order_relaxed);
  if (ad_mode > 0 && at_win) ad_finalize_frame(at_win, 1, ad_serial);
  ad_rb_finish(cb, nil, at_win, ad_serial);
  at_gamut_p3 = saved_gamut_p3;
  at_clear_bg = saved_clear_bg;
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
  if (cb.status != MTLCommandBufferStatusCompleted) {
    mb_gpu_log(@"apple_render: read_of command buffer failed (status=%ld count=%d size=%dx%d): %@", (long)cb.status,
               count, w, h, cb.error ? cb.error.localizedDescription : @"unknown");
    return NULL;
  }
  size_t bpr = (size_t)w * 4;
  uint8_t *px = malloc(bpr * h);
  if (!px) {
    mb_gpu_log(@"apple_render: read_of failed: malloc(%zu) nil (size=%dx%d)", bpr * (size_t)h, w, h);
    return NULL;
  }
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
  present_drain();
  if (!src) return NULL;
  int w = (int)src.width, h = (int)src.height;
  uint8_t *px = malloc((size_t)w * h * 4);
  if (!px) {
    mb_gpu_log(@"apple_render: read_texture failed: malloc(%zu) nil (size=%dx%d)", (size_t)w * h * 4, w, h);
    return NULL;
  }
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
      mb_gpu_log(@"apple_render: read_texture failed: tex=%d cb=%d (size=%dx%d)", tex != nil, cb != nil, w, h);
      free(px);
      return NULL;
    }
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    if (!bl) {
      mb_gpu_log(@"apple_render: read_texture failed: blitCommandEncoder nil (size=%dx%d)", w, h);
      free(px);
      return NULL;
    }
    [bl copyFromTexture:src sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
             sourceSize:MTLSizeMake(w, h, 1) toTexture:tex destinationSlice:0 destinationLevel:0
      destinationOrigin:MTLOriginMake(0, 0, 0)];
#if TARGET_OS_OSX
    [bl synchronizeResource:tex];
#endif
    [bl endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
      mb_gpu_log(@"apple_render: read_texture command buffer failed (status=%ld size=%dx%d): %@", (long)cb.status,
                 w, h, cb.error ? cb.error.localizedDescription : @"unknown");
      free(px);
      return NULL;
    }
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

// A frame drawn offscreen and read back (a film's, packages/film): `inst` as mb_render_present takes them, kept as
// the last frame, and its pixels as read_of (updating adaptive state) gives them.
uint8_t *mb_render_read(const float *inst, int32_t count, double r, double g, double b, int *pw, int *ph) {
  @autoreleasepool {
    present_drain();
    float *f = next_room(count);
    if (!f) {
      mb_gpu_log(@"apple_render: mb_render_read failed: next_room(%d) nil", count);
      return NULL;  // (memory out: no pixels, the last frame as it was)
    }
    keep_offscreen(f, inst, count, r, g, b);
    return read_of(last_inst, last_count, last_bg, 1, vw, vh, vscale, 1, pw, ph);
  }
}

// Without a native view behind a hole, use the player's black backing for opaque snapshots.
// The canvas is premultiplied, so compositing over black leaves even a translucent overlay's RGB unchanged.
static void flatten_opaque_bgra(uint8_t *px, int w, int h) {
  if (!px || w <= 0 || h <= 0) return;
  for (size_t i = 0, end = (size_t)w * h * 4; i < end; i += 4) px[i + 3] = 255;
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
    if (!f) {
      mb_gpu_log(@"apple_render: mb_render_read_snapshot_inst failed: next_room(%d) nil", count);
      return NULL;  // (memory out: no pixels, the last frame as it was)
    }
    keep_offscreen(f, inst, count, r, g, b);
    static const double clear[3] = {0, 0, 0};
    uint8_t *px = read_of(last_inst, last_count, transparent ? clear : last_bg, transparent ? 0 : 1, vw, vh, vscale, 0,
                          pw, ph);
    if (px && !transparent && mb_views_count() == 0) flatten_opaque_bgra(px, *pw, *ph);
    return px;
  }
}

uint8_t *mb_render_read_step(int *pw, int *ph) {
  gpu3d_batch_flush();
  @autoreleasepool {
    if (!last_inst) return NULL;
    return read_of(last_inst, last_count, last_bg, 1, vw, vh, vscale, 1, pw, ph);
  }
}

// The frame presented last drawn again (read_last), and its pixels in the rectangle x, y, w × h (from its top left)
// into `out` as RGBA, premultiplied, rows from the top (host_native.pion drawn_pixels): 1 when read, 0 where the
// rectangle is not all in the frame or none was presented.
int32_t mb_render_drawn_pixels(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t out) {
  gpu3d_batch_flush();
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

static int snapshot_gamut_p3(void) {
  return mb_host_surface_gamut();
}

// Whether a snapshot is the frame's pixels alone (no native view under them, no bands round them): what
// mb_png_write_bgra_fast writes, off the main thread too. Display P3 snapshots route through ImageIO so the PNG
// carries the Display P3 ICC profile.
int mb_render_snapshot_plain(void) {
  return !snapshot_gamut_p3() && mb_views_count() == 0 && !(band_top > 0 || band_bottom > 0);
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
// them as the window shows them, tagged with `gamut_p3` (0 sRGB, 1 Display P3).
static int snapshot_of_gamut(uint8_t *px, int w, int h, const char *path, int gamut_p3) {
  if (!px || w <= 0 || h <= 0) {
    free(px);
    return 0;
  }
  if (!gamut_p3 && mb_views_count() == 0 && !(band_top > 0 || band_bottom > 0)) {
    int ok = mb_png_write_bgra_fast(px, w, h, path);
    free(px);
    return ok;
  }
  size_t bpr = (size_t)w * 4;
  CGColorSpaceRef cs = gamut_p3 ? CGColorSpaceRetain(display_p3_cs()) : CGColorSpaceCreateDeviceRGB();
  CGContextRef ctx = CGBitmapContextCreate(px, w, h, 8, bpr, cs,
      kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  CGImageRef img = CGBitmapContextCreateImage(ctx);
  if (mb_views_count() > 0) {
    // the window's native views' content under the canvas, seen through its holes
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

static int snapshot_of(uint8_t *px, int w, int h, const char *path) {
  return snapshot_of_gamut(px, w, h, path, snapshot_gamut_p3());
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
  gpu3d_batch_flush();
  if (!dev || !last_inst) return 0;
  @autoreleasepool {
    int w, h;
    static const double clear[3] = {0, 0, 0};
    uint8_t *px = read_of(last_inst, last_count, transparent ? clear : last_bg, transparent ? 0 : 1, vw, vh, vscale, 0,
                          &w, &h);
    if (!transparent && mb_views_count() == 0) flatten_opaque_bgra(px, w, h);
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
  if (mb_views_count() == 0) flatten_opaque_bgra(px, w, h);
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
  gpu3d_batch_flush();
  if (wid < 0 || wid >= MB_WINS || !path) return 0;
  MBRenderWin *back = rw;
  rw = &render_wins[wid];
  int ok = last_inst ? mb_render_snapshot(path) : 0;
  rw = back;
  return ok;
}

static id<MTLTexture> off_target;
static int off_ok;
static int off_gamut_p3;

// The offscreen target as its frames left it (not the last frame drawn again: what drawing only the parts that
// differ made of it, an offscreen render's INVAR_DL_FROM), as a PNG.
int mb_render_snapshot_drawn(const char *path) {
  gpu3d_batch_flush();
  if (!off_target) return 0;
  int w, h;
  uint8_t *px = read_texture(off_target, &w, &h);
  return snapshot_of_gamut(px, w, h, path, off_gamut_p3);
}

// Without a window (the bench, src/bench): the renderer with no layer, and
// frames drawn into a texture kept across frames, the size a window's
// drawable would be, as nanoui's hill-climb draws its own (off_target, above);
// whether it holds the frame drawn last (partial redraw: draw_parts).

int mb_render_init_offscreen(double w, double h, double scale) {
  mb_render_init(nil);
  if (!dev) return 0;
  // (with every kind's pipeline: what is drawn here is what a window draws once they are made)
  for (int k = 0; k < MB_KINDS; k++) {
    if (has_own_pipe(k)) kind_pipe_ask(k);
  }
  dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
  if (!(w > 0.0 && h > 0.0 && scale > 0.0 && isfinite(w) && isfinite(h) && isfinite(scale))) return 0;
  double dw = round(w * scale);
  double dh = round(h * scale);
  NSUInteger max_dim = 8192;
  if ([dev supportsFamily:(MTLGPUFamily)1010]) {
    max_dim = 32768;  // Apple10 (M5 / A19)
  } else if ([dev supportsFamily:MTLGPUFamilyApple3] || [dev supportsFamily:MTLGPUFamilyMac2]) {
    max_dim = 16384;
  }
  if (!(dw >= 1.0 && dh >= 1.0 && dw <= (double)max_dim && dh <= (double)max_dim)) {
    fprintf(stderr, "invar gpu: offscreen size %.0f x %.0f exceeds limit %lu\n", dw, dh, (unsigned long)max_dim);
    return 0;
  }
  NSUInteger pw = (NSUInteger)dw;
  NSUInteger ph = (NSUInteger)dh;
  mb_render_set_size(w, h, scale);
  mb_text_set_scale(scale);
  off_ok = 0;
  mb_render_adaptive_reset();
  slots_invalidate();
  if (off_target && off_target.width == pw && off_target.height == ph) {
    return 1;
  }
  off_gamut_p3 = 0;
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
    count = keep_offscreen(f, inst, count, r, g, b);
    uint64_t ow = atomic_load_explicit(&atlas_overwrite_seq, memory_order_relaxed);
    if (!atlas_flush(UINT64_MAX, 1)) {
      out[0] = out[1] = 0.0;
      dispatch_semaphore_signal(inflight);
      return;
    }
    at_w = vw;
    at_h = vh;
    at_scale = vscale;
    at_texs = NULL;
    at_through_n = 0;
    at_clear_bg = 0;
    at_win = rw;
    int saved_gamut_p3 = at_gamut_p3;
    at_gamut_p3 = mb_render_color_gamut_requested() ? 1 : 0;
    double ad_dt = ad_next_dt(rw);
    uint64_t ad_serial = ++rw->ad_frame_serial;
    id<MTLBuffer> buf = ring_put(last_inst, count, r, g, b, 1.0f);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!buf || !cb || !off_target) {
      at_gamut_p3 = saved_gamut_p3;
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
    if (off_ok && off_gamut_p3 != at_gamut_p3) {
      off_ok = 0;
      said.told = 1;
      said.whole = 1;
    }
    int parts_n = draw_parts(cb, off_target, buf, count, r, g, b, 1, off_ok, &said, ad_dt, ad_serial);
    ad_finalize_frame(rw, parts_n < 0, ad_serial);
    ad_rb_finish(cb, nil, rw, ad_serial);
    off_gamut_p3 = at_gamut_p3;
    at_gamut_p3 = saved_gamut_p3;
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
void mb_render_frame_motion(int wid, double period_s, double top_hz, int follows, int paced, int fallback,
                            MBFrameLink link) {
  if (wid < 0 || wid >= MB_WINS) return;
  MBRenderWin *w = &render_wins[wid];
  w->ps_next_period_s = period_s > 0 && period_s < 1.0 ? period_s : 0;
  w->ps_top_hz = top_hz > 0 ? top_hz : 0;
  w->ps_next_follows = follows != 0;
  w->ps_next_paced = paced != 0;
  w->ps_next_fallback = fallback != 0;
  if (!isfinite(link.target_s) || link.target_s <= 0) link.target_s = 0;
  if (!(link.vsync_s > 0 && link.target_s > link.vsync_s && link.target_s - link.vsync_s < 1.0)) link.vsync_s = 0;
  w->ps_next_link = link;
}

// The tick ended, even if it returned before handing a frame over.
void mb_render_frame_end(int wid) {
  gpu3d_batch_flush();
  if (wid >= 0 && wid < MB_WINS) ps_next_clear(&render_wins[wid]);
}

// The run's windows and the screens there are (the host, as they change).
void mb_render_said_windows(int windows, int screens) {
  os_unfair_lock_lock(&ps_acc_mu);
  mb_ps_acc_said(&ps_acc, windows, screens);
  os_unfair_lock_unlock(&ps_acc_mu);
}

// (@hostapi.present_sample) Take the counts and stages at 0..27, the frames' rate at 93..107 and any tracker delta's
// causes at 108..116 in one snapshot. The other slots keep the caller's -1. Nothing since the last take: 0.
int32_t mb_host_present_sample(double out[MB_PS_OUT_SLOTS]) {
  if (!out) return 0;
  os_unfair_lock_lock(&ps_acc_mu);
  int taken = mb_ps_acc_take(&ps_acc, out);
  os_unfair_lock_unlock(&ps_acc_mu);
  return taken;
}

// The frames' classes (@hostapi.present_classes, version 1): replaced, busy and resource failed measured here; lateness
// to the screen measured once the display said when it showed a frame (ps_acc's late_total: the frames settled as
// jank, as Android's present_late_total); the device lost not told (-1).
int32_t mb_host_present_classes(double *out, int32_t n) {
  if (!out || n < 8) return 0;
  os_unfair_lock_lock(&ps_acc_mu);
  int64_t late = ps_acc.late_total;
  os_unfair_lock_unlock(&ps_acc_mu);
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

// Layer `layer`'s texture where it is a BGRA one of this size, else a new one, not the layer's yet (layer_put).
static id<MTLTexture> layer_bgra(int32_t layer, int w, int h, BOOL mips) {
  id<MTLTexture> tex = layer_tex_of(layer);
  mips = mips && (w > 1 || h > 1);
  if (tex && (int)tex.width == w && (int)tex.height == h && tex.pixelFormat == MTLPixelFormatBGRA8Unorm &&
      (tex.mipmapLevelCount > 1) == mips) return tex;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                              width:w height:h mipmapped:mips];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModePrivate;
  return mb_new_tex(td);
}
static int layer_put(int32_t layer, id<MTLTexture> tex) {
  layer_table_used = 1;
  if (layer_tex_of(layer) == tex) return 1;
  mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, layer);
  return tex_set(&layer_texs, layer, tex);
}

#if TARGET_OS_OSX
// Keep the capture pool independent of the displayed texture. The submitter
// retains the pixel buffer until this blit completes on the renderer's queue.
BOOL mb_render_capture_surface(int32_t layer, IOSurfaceRef surface, int w, int h, BOOL mips, void (^done)(BOOL)) {
  gpu3d_batch_flush();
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
  // (all of it made: refused before here, the layer is as it was)
  if (!layer_put(layer, dst)) return NO;
  [cb addCompletedHandler:^(id<MTLCommandBuffer> buffer) { done(buffer.status == MTLCommandBufferStatusCompleted); }];
  mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, layer);
  layer_keep_for_frames(dst);
  dst.label = @"invar.srgb";
  [cb commit];
  layer_written(layer);
  layer_replaced(layer);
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
    if (!tex || !layer_put(layer_id, tex)) return 0;
    const MBFrameTexTable *saved_texs = at_texs;
    int saved_gamut_p3 = at_gamut_p3;
    at_texs = NULL;
    at_gamut_p3 = mb_host_surface_gamut();
    // (a picture of the window's frame shown, at its size and scale: its adaptive glass and bare words as the window's
    // state has them now, read only (encode's ad_dt -1, serial 0); any other layer stateless, a subtree's of the same
    // size too)
    int whole_window = rw && layer_id >= MB_FRAME_SNAP_ID_MIN && layer_id <= MB_FRAME_SNAP_ID_MAX &&
                       fabs((double)phys_w - rw->w * rw->scale) < 1.0 &&
                       fabs((double)phys_h - rw->h * rw->scale) < 1.0 && fabs(scale - rw->scale) < 1e-3;

    size_t nfloats = (size_t)(count > 0 ? count : 1) * MB_INST;
    float *tmp = malloc(nfloats * sizeof(float));
    if (!tmp) {
      at_gamut_p3 = saved_gamut_p3;
      at_texs = saved_texs;
      return 0;
    }
    if (count > 0) count = frame_instances(tmp, inst, count, 0, scale);
    else memset(tmp, 0, nfloats * sizeof(float));
    if (whole_window) veil_find(rw, tmp, count);

    id<MTLBuffer> buf = mb_new_buf_bytes(tmp, nfloats * sizeof(float), MTLResourceStorageModeShared);
    free(tmp);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!buf || !cb) {
      at_gamut_p3 = saved_gamut_p3;
      at_texs = saved_texs;
      return 0;
    }
    layer_render_encode(cb, tex, buf, count, phys_w, phys_h, scale, whole_window ? rw : NULL);
    tex.label = at_gamut_p3 ? @"invar.p3" : @"invar.srgb";
    mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, layer_id);
    [cb commit];

    at_gamut_p3 = saved_gamut_p3;
    at_texs = saved_texs;
    slots_invalidate_layer(layer_id);
    shown_forget_all();
    layer_replaced(layer_id);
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
    int tid = (int)mb_inst_tid(b);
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
    gpu3d_batch_flush();
    if (!partial_checking()) {
      if (!present_drain_bounded(tx_drawable_wait_ms)) return -1;
    } else {
      present_drain();
    }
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
    const MBFrameTexTable *saved_texs = at_texs;
    int saved_through_n = at_through_n;
    int saved_clear_bg = at_clear_bg;
    int saved_gamut_p3 = at_gamut_p3;
    MBRenderWin *saved_win = at_win;
    at_w = (double)pw / scale;
    at_h = (double)ph / scale;
    at_scale = scale;
    at_texs = NULL;
    at_through_n = 0;
    at_clear_bg = 0;
    at_gamut_p3 = mb_host_surface_gamut();
    at_win = NULL;
    int n = frame_instances(tmp, inst, count, 0, at_scale);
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
        } else {
          NSLog(@"invar gpu: spinner picture %d x %d not read back: command buffer status %lu: %@", pw, ph,
                (unsigned long)cb.status, cb.error);
        }
      }
    }
    at_w = saved_w;
    at_h = saved_h;
    at_scale = saved_scale;
    at_texs = saved_texs;
    at_through_n = saved_through_n;
    at_clear_bg = saved_clear_bg;
    at_gamut_p3 = saved_gamut_p3;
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

static void mb_gpu_log(NSString *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  NSString *msg = [[NSString alloc] initWithFormat:fmt arguments:ap];
  va_end(ap);
  NSLog(@"%@", msg);
  const char *path = invar_getenv("INVAR_GPU_LOG_FILE");
  if (!path || !path[0]) return;
  const char *utf8 = msg.UTF8String;
  if (!utf8) return;
  int fd = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
  if (fd < 0) return;
  size_t len = strlen(utf8);
  char buf[1024];
  if (len < sizeof(buf)) {
    memcpy(buf, utf8, len);
    buf[len] = '\n';
    size_t off = 0;
    while (off < len + 1) {
      ssize_t n = write(fd, buf + off, (len + 1) - off);
      if (n > 0) off += (size_t)n;
      else if (n < 0 && errno == EINTR) continue;
      else break;
    }
  } else {
    size_t off = 0;
    while (off < len) {
      ssize_t n = write(fd, utf8 + off, len - off);
      if (n > 0) off += (size_t)n;
      else if (n < 0 && errno == EINTR) continue;
      else break;
    }
    char nl = '\n';
    while (write(fd, &nl, 1) < 0 && errno == EINTR) {}
  }
  close(fd);
}

void mb_render_gpu_log_line(const char *msg) {
  if (!msg) return;
  mb_gpu_log(@"%s", msg);
}

// Copies `phys_w` x `phys_h` top-down 8-bit pixels (`row_bytes` apart) into layer `layer_id` as BGRA8, swapping
// channels 0 and 2 when `swap_rb` (RGBA in); alpha is copied as given. A float16 layer is refused when `keep_f16_out`.
// An 8-bit layer of the same size with a mip chain keeps it, made again from the pixels (`keep_mips`).
static int32_t layer_upload_px(int32_t layer_id, int32_t phys_w, int32_t phys_h, const uint8_t *px, int32_t row_bytes,
                               int swap_rb, int keep_mips, int keep_f16_out, NSString *label) {
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev || !queue) return 0;
  @autoreleasepool {
    present_drain();
    id<MTLTexture> cur = layer_table_used ? layer_tex_of(layer_id) : nil;
    if (keep_f16_out && cur && cur.pixelFormat == MTLPixelFormatRGBA16Float) return 0;
    BOOL mips = keep_mips && cur && (int)cur.width == phys_w && (int)cur.height == phys_h && cur.mipmapLevelCount > 1;
    mips = mips && (phys_w > 1 || phys_h > 1);
    // (the pixels, the texture and the command buffer are all made before the layer's table entry changes: a refused
    // one leaves the layer as it was)
    id<MTLTexture> tex = nil;
    BOOL made = NO;
    if (cur && (int)cur.width == phys_w && (int)cur.height == phys_h && cur.pixelFormat == MTLPixelFormatBGRA8Unorm &&
        (cur.mipmapLevelCount > 1) == mips) {
      tex = cur;
    } else {
      NSUInteger max_dim =
          ([dev supportsFamily:MTLGPUFamilyApple3] || [dev supportsFamily:MTLGPUFamilyMac2]) ? 16384 : 8192;
      if ((NSUInteger)phys_w > max_dim || (NSUInteger)phys_h > max_dim) return 0;
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:phys_w height:phys_h
                                                                              mipmapped:mips];
      td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
      td.storageMode = MTLStorageModePrivate;
      tex = mb_new_tex(td);
      made = YES;
    }
    if (!tex) {
      mb_gpu_log(@"invar gpu: layer %d upload failed: texture %d x %d nil", layer_id, phys_w, phys_h);
      return 0;
    }
    size_t dst_bpr = (size_t)phys_w * 4u;
    size_t total_bytes = dst_bpr * (size_t)phys_h;
    id<MTLBuffer> staging = nil;
    if ((size_t)row_bytes == dst_bpr && !swap_rb) {
      staging = mb_new_buf_bytes(px, total_bytes, MTLResourceStorageModeShared);
    } else {
      staging = mb_new_buf(total_bytes, MTLResourceStorageModeShared);
      if (staging) {
        uint8_t *dst = (uint8_t *)staging.contents;
        for (int32_t y = 0; y < phys_h; y++) {
          const uint8_t *s = px + (size_t)y * (size_t)row_bytes;
          uint8_t *d = dst + (size_t)y * dst_bpr;
          if (!swap_rb) {
            memcpy(d, s, dst_bpr);
            continue;
          }
          for (int32_t x = 0; x < phys_w; x++) {
            d[4 * x] = s[4 * x + 2];
            d[4 * x + 1] = s[4 * x + 1];
            d[4 * x + 2] = s[4 * x];
            d[4 * x + 3] = s[4 * x + 3];
          }
        }
      }
    }
    if (!staging) {
      mb_gpu_log(@"invar gpu: layer %d upload failed: staging buffer %zu bytes nil", layer_id, total_bytes);
      return 0;
    }
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
      mb_gpu_log(@"invar gpu: layer %d upload failed: command buffer nil", layer_id);
      return 0;
    }
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    if (!bl) {
      mb_gpu_log(@"invar gpu: layer %d upload failed: blitCommandEncoder nil", layer_id);
      return 0;
    }
    if (made) {
      layer_table_used = 1;
      if (!tex_set(&layer_texs, layer_id, tex)) {
        [bl endEncoding];
        return 0;
      }
    }
    [bl copyFromBuffer:staging
             sourceOffset:0
        sourceBytesPerRow:dst_bpr
      sourceBytesPerImage:total_bytes
               sourceSize:MTLSizeMake((NSUInteger)phys_w, (NSUInteger)phys_h, 1)
                toTexture:tex
         destinationSlice:0
         destinationLevel:0
        destinationOrigin:MTLOriginMake(0, 0, 0)];
    if (tex.mipmapLevelCount > 1) [bl generateMipmapsForTexture:tex];
    [bl endEncoding];
    tex.label = label;
    mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, layer_id);
    [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
      if (done.status != MTLCommandBufferStatusCompleted) {
        mb_gpu_log(@"invar gpu: layer %d upload failed: command buffer status %lu: %@", layer_id,
                   (unsigned long)done.status, done.error);
      }
    }];
    [cb commit];
    slots_invalidate_layer(layer_id);
    shown_forget_all();
    layer_replaced(layer_id);
  }
  return 1;
}

int32_t mb_render_layer_upload_bgra(int32_t layer_id, int32_t phys_w, int32_t phys_h, const uint8_t *bgra,
                                    int32_t row_bytes) {
  if (layer_id <= 0 || phys_w <= 0 || phys_h <= 0 || phys_w > 8192 || phys_h > 8192 || !bgra || row_bytes < phys_w * 4)
    return 0;
  return layer_upload_px(layer_id, phys_w, phys_h, bgra, row_bytes, 0, 0, 0, @"invar.srgb");
}

// Uploads `phys_w` x `phys_h` top-down, tightly packed RGBA8 pixels (premultiplied alpha, as layers are sampled and
// read back by mb_host_layer_read_rgba) into layer `layer_id`; a float16 layer is refused.
int32_t mb_host_layer_upload_rgba(int32_t layer_id, int32_t phys_w, int32_t phys_h, const uint8_t *rgba, int32_t len) {
  if (layer_id <= 0 || phys_w <= 0 || phys_h <= 0 || phys_w > 16384 || phys_h > 16384 || !rgba || len <= 0) return 0;
  if ((size_t)len < (size_t)phys_w * (size_t)phys_h * 4u) return 0;
  NSString *label = mb_host_surface_gamut() ? @"invar.p3" : @"invar.srgb";
  return layer_upload_px(layer_id, phys_w, phys_h, rgba, phys_w * 4, 1, 1, 1, label);
}

void mb_host_layer_destroy(int32_t layer_id) {
  gpu3d_batch_flush();
  if (layer_id <= 0) return;
  if (layer_destroy_hook) layer_destroy_hook(layer_id);
  [pass_layers removeObjectForKey:@(layer_id)];
  if (!layer_table_used) {
    if (gpu3d_exec.rt_len) mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, layer_id);
    return;
  }
  present_drain();
  mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, layer_id);
  tex_set(&layer_texs, layer_id, nil);
  slots_invalidate_layer(layer_id);
  shown_forget_all();
}

int32_t mb_host_layer_read_rgba(int32_t layer_id, uint8_t *out, int32_t max_len) {
  if (layer_id <= 0 || !out || max_len <= 0) return 0;
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev || !queue) return 0;
  int32_t written = 0;
  @autoreleasepool {
    present_drain();
    if (!layer_texs.n) return 0;
    id<MTLTexture> src = layer_tex_of(layer_id);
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
    if (!staging) {
      mb_gpu_log(@"invar gpu: layer %d not read back: staging texture %d x %d format %lu nil", layer_id, w, h,
                 (unsigned long)fmt);
      return 0;
    }

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) {
      mb_gpu_log(@"invar gpu: layer %d not read back: command buffer nil", layer_id);
      return 0;
    }
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    if (!bl) {
      mb_gpu_log(@"invar gpu: layer %d not read back: blitCommandEncoder nil", layer_id);
      return 0;
    }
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
    if (cb.status != MTLCommandBufferStatusCompleted) {
      mb_gpu_log(@"invar gpu: layer %d not read back: command buffer status %lu: %@", layer_id, (unsigned long)cb.status,
                 cb.error);
      return 0;
    }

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

int32_t mb_host_shader_create(int32_t shader_id, const char *msl, const char *glsl, const char *hlsl) {
  (void)glsl;
  (void)hlsl;
  if (shader_id <= 0 || !msl || !msl[0]) return 0;
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev) return 0;
  @autoreleasepool {
    NSError *err = nil;
    MBCustomShader *sh = custom_shader_compile(msl, strlen(msl), &err);
    if (!sh) {
      if (err) NSLog(@"custom shader compile failed (id=%d): %@", shader_id, err);
      return 0;
    }
    present_drain();
    if (!tex_set(&custom_shaders, shader_id, sh)) return 0;
  }
  return 1;
}

void mb_host_shader_destroy(int32_t shader_id) {
  if (shader_id <= 0 || !custom_shaders.n) return;
  present_drain();
  tex_set(&custom_shaders, shader_id, nil);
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
    if (tex_ids[i] == target_tid || tex_ids[i] >= MB_LAYER_DEPTH_TEX) return 0;
  }
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev || !queue || !custom_shaders.n) return 0;
  @autoreleasepool {
    MBCustomShader *sh = tex_get(&custom_shaders, shader_id);
    if (!sh) return 0;
    BOOL want_f16 = (flags & 1) != 0;
    MTLPixelFormat fmt = want_f16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
    if (want_f16 && !sh->pipe_f16) {
      NSError *err = nil;
      sh->pipe_f16 = custom_shader_pipe(sh, MTLPixelFormatRGBA16Float, &err);
      if (!sh->pipe_f16) {
        if (err) NSLog(@"custom shader pipeline: %@", err);
        return 0;
      }
    }

    present_drain();
    layer_table_used = 1;
    id<MTLTexture> dst = layer_tex_of(target_layer_id);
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
      if (!tex_set(&layer_texs, target_layer_id, dst)) return 0;
      mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, target_layer_id);
    }

    float ubuf[64];
    int32_t nu = n_uniforms > 64 ? 64 : n_uniforms;
    for (int32_t i = 0; i < nu; i++) ubuf[i] = (float)uniforms[i];

    id<MTLTexture> in_tex[4] = {stand_tex, stand_tex, stand_tex, stand_tex};
    for (int32_t i = 0; i < nt; i++) {
      int32_t tid = tex_ids[i];
      if (tid <= 0) continue;
      id<MTLTexture> t = tid >= MB_LAYER_DEPTH_TEX ? nil
                       : tid > MB_LAYER_TEX ? layer_tex_of(tid - MB_LAYER_TEX)
                       : tid > MB_STREAM_TEX ? mb_stream_texture(tid - MB_STREAM_TEX)
                       : mb_image_texture(tid);
      if (t) in_tex[i] = t;
    }

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) return 0;
    if (!custom_shader_encode(cb, sh, dst, phys_w, phys_h, ubuf, nu, in_tex, want_f16, mips)) return 0;
    dst.label = nil;
    mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, target_layer_id);
    [cb commit];
    slots_invalidate_layer(target_layer_id);
    shown_forget_all();
    layer_replaced(target_layer_id);
  }
  return 1;
}

#include "apple_mesh_valid.h"

int32_t mb_host_mesh_draw_batch(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t clear,
                                const float *verts, int32_t n_verts,
                                const int32_t *indices, int32_t n_indices,
                                const float *cmds, int32_t n_cmds) {
  if (!apple_mesh_validate_standalone(MB_LAYER_TEX, target_layer_id, phys_w, phys_h,
                                      verts, n_verts, indices, n_indices, cmds, n_cmds))
    return 0;
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev || !queue) return 0;
  @autoreleasepool {
    if (!apple_mesh_ensure_pipes()) return 0;
    present_drain();
    layer_table_used = 1;
    id<MTLTexture> dst = layer_tex_of(target_layer_id);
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
      if (!tex_set(&layer_texs, target_layer_id, dst)) return 0;
      mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, target_layer_id);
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

    id<MTLTexture> keep_t0[64];
    id<MTLTexture> keep_t1[64];
    __unsafe_unretained id<MTLTexture> stack_t0[64];
    __unsafe_unretained id<MTLTexture> stack_t1[64];
    NSMutableArray<id<MTLTexture>> *heap_t0 = nil;
    NSMutableArray<id<MTLTexture>> *heap_t1 = nil;
    __unsafe_unretained id<MTLTexture> *raw_t0 = NULL;
    __unsafe_unretained id<MTLTexture> *raw_t1 = NULL;
    if (n_cmds > 0) {
      if (n_cmds > 64) {
        heap_t0 = [NSMutableArray arrayWithCapacity:(NSUInteger)n_cmds];
        heap_t1 = [NSMutableArray arrayWithCapacity:(NSUInteger)n_cmds];
        raw_t0 = (__unsafe_unretained id<MTLTexture> *)calloc((size_t)n_cmds, sizeof(id));
        raw_t1 = (__unsafe_unretained id<MTLTexture> *)calloc((size_t)n_cmds, sizeof(id));
        if (!raw_t0 || !raw_t1) { free(raw_t0); free(raw_t1); return 0; }
      }
      for (int32_t i = 0; i < n_cmds; i++) {
        const float *c = cmds + (size_t)i * 24;
        int32_t t0 = (int32_t)c[3];
        int32_t t1 = (int32_t)c[4];
        id<MTLTexture> tex0 = stand_tex;
        if (t0 > 0) {
          id<MTLTexture> t = t0 >= MB_LAYER_DEPTH_TEX ? nil
                           : t0 > MB_LAYER_TEX ? layer_tex_of(t0 - MB_LAYER_TEX)
                           : t0 > MB_STREAM_TEX ? mb_stream_texture(t0 - MB_STREAM_TEX)
                           : mb_image_texture(t0);
          if (t) tex0 = t;
        }
        id<MTLTexture> tex1 = stand_tex;
        if (t1 > 0) {
          id<MTLTexture> t = t1 >= MB_LAYER_DEPTH_TEX ? nil
                           : t1 > MB_LAYER_TEX ? layer_tex_of(t1 - MB_LAYER_TEX)
                           : t1 > MB_STREAM_TEX ? mb_stream_texture(t1 - MB_STREAM_TEX)
                           : mb_image_texture(t1);
          if (t) tex1 = t;
        }
        if (n_cmds <= 64) {
          keep_t0[i] = tex0;
          keep_t1[i] = tex1;
          stack_t0[i] = tex0;
          stack_t1[i] = tex1;
        } else {
          [heap_t0 addObject:tex0];
          [heap_t1 addObject:tex1];
          raw_t0[i] = tex0;
          raw_t1[i] = tex1;
        }
      }
    }

    id<MTLCommandBuffer> cb = [queue commandBuffer];
    if (!cb) { free(raw_t0); free(raw_t1); return 0; }
    BOOL ok = mesh_batch_encode(cb, dst, phys_w, phys_h, (clear || fresh),
                                vbuf, n_verts, ibuf, n_indices, cmds, n_cmds,
                                n_cmds <= 64 ? stack_t0 : raw_t0,
                                n_cmds <= 64 ? stack_t1 : raw_t1);
    free(raw_t0);
    free(raw_t1);
    if (!ok) return 0;
    dst.label = nil;
    mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, target_layer_id);
    [cb commit];
    slots_invalidate_layer(target_layer_id);
    shown_forget_all();
    if (clear || fresh) layer_replaced(target_layer_id);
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

int32_t mb_render_atlas_rearm_bumps(void) {
  int32_t base = mb_render_atlas_lost_bumps();
#if TARGET_OS_OSX
  return base + atlas_grow_rearm;
#else
  return base;
#endif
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
  if (owed > 0 && present_q) present_q_run_async(^{
    atlas_flush(upto, 0);
  });
}

// A texture `side` texels square (the full side where more than a page), queued before the uploads that need it. Its
// page count may stay the same.
static int atlas_resize_side(int c, int n, int side) {
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev) return 0;
  id<MTLTexture> t = atlas_texture(c, side, n);
  if (!t) {
#if TARGET_OS_OSX
    if (side > 0 && (!atlas_grow_refused_side[c] || side < atlas_grow_refused_side[c]))
      atlas_grow_refused_side[c] = side;
#endif
    return 0;
  }
  int fewer = n < atlas_pages_n[c];
  os_unfair_lock_lock(&present_mu);
  if (!atlas_put_room()) {
    os_unfair_lock_unlock(&present_mu);
#if TARGET_OS_OSX
    if (side > 0 && (!atlas_grow_refused_side[c] || side < atlas_grow_refused_side[c]))
      atlas_grow_refused_side[c] = side;
#endif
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
  if (atlas_grow_refused_side[c] && side >= atlas_grow_refused_side[c]) {
    atlas_grow_refused_side[c] = 0;
    atlas_grow_rearm++;
  }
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

// ---- 3D render pass into ShaderTarget via runtime-supplied `pion_gpu_host_api` v1 ----

static int apple_gpu3d_lookup_tex(void *ctx, int32_t tid, mb_gpu3d_host_texture *out) {
  (void)ctx;
  if (tid <= 0 || tid >= MB_LAYER_DEPTH_TEX || !out) return 0;
  id<MTLTexture> t = live_tex(tid);
  return apple_gpu3d_fill_host_tex(t, out);
}

// From any thread: a frame of every window (the app's: mac_app.m, ios_app.m).
__attribute__((weak)) void mb_host_wake_now(void) {}

static void apple_gpu3d_say(const char *line) { NSLog(@"%s", line); }

static int apple_gpu3d_ensure_ready(void) {
  if (!gpu3d_api) return 0;
  if (prepared) dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  if (!dev) return 0;
  if (gpu3d_exec.dev > 0) return 1;
  gpu3d_exec.ways = (mb_gpu3d_ways){apple_gpu3d_spawn, mb_host_wake_now, apple_gpu3d_say};
  return mb_gpu3d_exec_init(&gpu3d_exec, gpu3d_api, MB_GPU3D_HOST_METAL, (__bridge void *)dev, NULL,
                            MB_GPU3D_FMT_BGRA8_UNORM, MB_LAYER_TEX);
}

int32_t mb_host_gpu3d_set_api(const void *api_ptr) {
  if (!api_ptr) {
    present_drain();
    mb_gpu3d_exec_reset(&gpu3d_exec);
    [pass_layers removeAllObjects];
    gpu3d_api = NULL;
    return 1;
  }
  const mb_gpu3d_host_api *api = (const mb_gpu3d_host_api *)api_ptr;
  if (gpu3d_api == api) {
    if (dev && gpu3d_exec.dev <= 0) (void)apple_gpu3d_ensure_ready();
    return 1;
  }
  // Refuse swapping to a different function table while one is already installed: replacing it
  // silently would invalidate native resources without bumping `ui`'s GPU reset epoch. Callers
  // must explicitly uninstall (NULL + GPU reset) first.
  if (gpu3d_api != NULL) return 0;
  if (!mb_gpu3d_api_valid(api)) return 0;
  present_drain();
  mb_gpu3d_exec_reset(&gpu3d_exec);
  [pass_layers removeAllObjects];
  gpu3d_api = api;
  if (dev) (void)apple_gpu3d_ensure_ready();
  return 1;
}

int32_t mb_host_gpu3d_caps(void) {
  if (!apple_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_caps_bits(&gpu3d_exec);
}

int32_t mb_host_gpu3d_backend_name(char *buf, int32_t cap) {
  if (!apple_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_backend_name(&gpu3d_exec, buf, cap);
}

static MTLPixelFormat apple_gpu3d_mtl_fmt(int32_t fmt) {
  switch (fmt) {
    case MB_GPU3D_FMT_RGBA8_UNORM: return MTLPixelFormatRGBA8Unorm;
    case MB_GPU3D_FMT_RGBA8_UNORM_SRGB: return MTLPixelFormatRGBA8Unorm_sRGB;
    case MB_GPU3D_FMT_RG16_FLOAT: return MTLPixelFormatRG16Float;
    case MB_GPU3D_FMT_RGBA16_FLOAT: return MTLPixelFormatRGBA16Float;
    case MB_GPU3D_FMT_RGBA32_FLOAT: return MTLPixelFormatRGBA32Float;
    default: return MTLPixelFormatInvalid;
  }
}

int32_t mb_host_gpu3d_texture_create(int32_t tex_id, int32_t w, int32_t h, int32_t fmt, int32_t mipmaps,
                                     const uint8_t *data, int64_t len) {
  gpu3d_batch_flush();
  if (!apple_gpu3d_ensure_ready()) return 0;
  if (!mb_gpu3d_validate_texture_args(&gpu3d_exec, tex_id, w, h, fmt, mipmaps, data, len)) return 0;
  int levels = mipmaps ? mb_gpu3d_mip_count(w, h) : 1;
  if (levels <= 1) {
    // Adopted Metal devices reject `mipmaps != 0` in `texture_new`; a 1x1 texture only has 1 level.
    return mb_gpu3d_exec_texture_create(&gpu3d_exec, tex_id, w, h, fmt, 0, data, len);
  }
  MTLPixelFormat pf = apple_gpu3d_mtl_fmt(fmt);
  if (pf == MTLPixelFormatInvalid) return 0;
  int bpp = mb_gpu3d_tex_fmt_bpp(fmt);
  if (bpp <= 0) return 0;
  @autoreleasepool {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf
                                                                                  width:(NSUInteger)w
                                                                                 height:(NSUInteger)h
                                                                              mipmapped:YES];
    td.mipmapLevelCount = (NSUInteger)levels;
    td.usage = MTLTextureUsageShaderRead;
#if TARGET_OS_OSX
    td.storageMode = dev.hasUnifiedMemory ? MTLStorageModeShared : MTLStorageModeManaged;
#else
    td.storageMode = MTLStorageModeShared;
#endif
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    if (!tex) return 0;
    [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)w, (NSUInteger)h)
           mipmapLevel:0
             withBytes:data
           bytesPerRow:(NSUInteger)w * (NSUInteger)bpp];
    int cw = w, ch = h;
    uint8_t *prev = NULL;
    uint8_t *cur = NULL;
    for (int lv = 1; lv < levels; lv++) {
      int dw = cw > 1 ? cw / 2 : 1;
      int dh = ch > 1 ? ch / 2 : 1;
      size_t dbytes = (size_t)dw * (size_t)dh * (size_t)bpp;
      cur = (uint8_t *)malloc(dbytes);
      if (!cur || !mb_gpu3d_downsample_mip(fmt, prev ? prev : data, cw, ch, cur, dw, dh)) {
        free(cur);
        free(prev);
        return 0;
      }
      [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)dw, (NSUInteger)dh)
             mipmapLevel:(NSUInteger)lv
               withBytes:cur
             bytesPerRow:(NSUInteger)dw * (NSUInteger)bpp];
      free(prev);
      prev = cur;
      cur = NULL;
      cw = dw;
      ch = dh;
    }
    free(prev);
    mb_gpu3d_host_texture htex;
    memset(&htex, 0, sizeof(htex));
    htex.struct_size = (uint32_t)sizeof(htex);
    htex.texture = (__bridge void *)tex;
    htex.w = w;
    htex.h = h;
    htex.fmt = fmt;
    htex.levels = levels;
    return mb_gpu3d_exec_texture_wrap_owned(&gpu3d_exec, tex_id, &htex);
  }
}

void mb_host_gpu3d_texture_destroy(int32_t tex_id) {
  gpu3d_batch_flush();
  if (gpu3d_exec.dev <= 0) return;
  mb_gpu3d_exec_texture_destroy(&gpu3d_exec, tex_id);
}

int32_t mb_host_gpu3d_buffer_create(int32_t id, int32_t usage, const uint8_t *data, int64_t len) {
  if (!apple_gpu3d_ensure_ready()) return 0;
  if (mb_gpu3d_map_get(&gpu3d_exec.buffers, id) > 0) gpu3d_batch_flush();
  return mb_gpu3d_exec_buffer_create(&gpu3d_exec, id, usage, data, len);
}

int32_t mb_host_gpu3d_buffer_update(int32_t id, int64_t offset, const uint8_t *data, int64_t len) {
  gpu3d_batch_flush();
  if (!apple_gpu3d_ensure_ready()) return 0;
  return mb_gpu3d_exec_buffer_update(&gpu3d_exec, id, offset, data, len);
}

void mb_host_gpu3d_buffer_destroy(int32_t id) {
  gpu3d_batch_flush();
  if (gpu3d_exec.dev <= 0) return;
  mb_gpu3d_exec_buffer_destroy(&gpu3d_exec, id);
}

int32_t mb_host_gpu3d_sampler_create(int32_t id, int32_t wrap_s, int32_t wrap_t, int32_t mag_f, int32_t min_f,
                                     int32_t cmp_f) {
  if (!apple_gpu3d_ensure_ready()) return 0;
  if (mb_gpu3d_map_get(&gpu3d_exec.samplers, id) > 0) gpu3d_batch_flush();
  return mb_gpu3d_exec_sampler_create(&gpu3d_exec, id, wrap_s, wrap_t, mag_f, min_f, cmp_f);
}

void mb_host_gpu3d_sampler_destroy(int32_t id) {
  gpu3d_batch_flush();
  if (gpu3d_exec.dev <= 0) return;
  mb_gpu3d_exec_sampler_destroy(&gpu3d_exec, id);
}

static void gpu3d_flush_replaced_pipelines(const int32_t *ids, int32_t count) {
  if (!ids || count > MB_GPU3D_MAX_BATCH_PIPELINES) return;
  for (int32_t i = 0; i < count; i++) {
    if (mb_gpu3d_map_get(&gpu3d_exec.pipelines, ids[i]) > 0) {
      gpu3d_batch_flush();
      return;
    }
  }
}

int32_t mb_host_gpu3d_pipeline_create(int32_t id, const uint8_t *desc, int64_t len) {
  if (!apple_gpu3d_ensure_ready()) return 0;
  gpu3d_flush_replaced_pipelines(&id, 1);
  return mb_gpu3d_exec_pipeline_create(&gpu3d_exec, id, desc, len);
}

int32_t mb_host_gpu3d_pipelines_create(const int32_t *ids, int32_t count, const uint8_t *descs_frame,
                                       int64_t frame_len) {
  if (!apple_gpu3d_ensure_ready()) return 0;
  gpu3d_flush_replaced_pipelines(ids, count);
  return mb_gpu3d_exec_pipelines_create_batch(&gpu3d_exec, ids, count, descs_frame, frame_len);
}

int32_t mb_host_gpu3d_pipeline_start(int32_t id, const uint8_t *desc, int64_t len) {
  if (!apple_gpu3d_ensure_ready()) return 0;
  gpu3d_flush_replaced_pipelines(&id, 1);
  return mb_gpu3d_exec_pipeline_start(&gpu3d_exec, id, desc, len);
}

int32_t mb_host_gpu3d_pipelines_start(const int32_t *ids, int32_t count, const uint8_t *descs_frame,
                                      int64_t frame_len) {
  if (!apple_gpu3d_ensure_ready()) return 0;
  gpu3d_flush_replaced_pipelines(ids, count);
  return mb_gpu3d_exec_pipelines_start(&gpu3d_exec, ids, count, descs_frame, frame_len);
}

int32_t mb_host_gpu3d_pipeline_status(int32_t id) { return mb_gpu3d_exec_pipeline_status(&gpu3d_exec, id); }

void mb_host_gpu3d_pipeline_destroy(int32_t id) {
  gpu3d_batch_flush();
  if (gpu3d_exec.dev <= 0) return;
  mb_gpu3d_exec_pipeline_destroy(&gpu3d_exec, id);
}

#ifdef MB_RENDER_TEST_HOOKS
static int mb_test_outside_n, mb_test_outside_last[3], mb_test_quitting;
#endif
// Told between frames (mac_app.m, ios_app.m).
__attribute__((weak)) void mb_host_outside(int32_t kind, int32_t id, int32_t state) {
#ifdef MB_RENDER_TEST_HOOKS
  mb_test_outside_n++;
  mb_test_outside_last[0] = kind, mb_test_outside_last[1] = id, mb_test_outside_last[2] = state;
#else
  (void)kind, (void)id, (void)state;
#endif
}

// Whether the app is quitting (mac_app.m, ios_app.m).
__attribute__((weak)) int mb_host_quitting(void) {
#ifdef MB_RENDER_TEST_HOOKS
  return mb_test_quitting;
#else
  return 0;
#endif
}

// Layer `layer_id` told as lost (@hostapi.outside_layer_lost): its picture is not what the app drew, which draws it
// again. Every pass so far is settled by it; one the app draws after, failing too, is told of anew. What the target's own
// depth and samples hold is let go of with it.
static void gpu3d_tell_lost(int32_t layer_id, MBPassLayer *l) {
  gpu3d_batch_flush();
  mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, layer_id);
  l->settled = l->passes;
  l->owed = atomic_load(&render_bg);
  if (!l->owed && !mb_host_quitting()) mb_host_outside(MB_OUTSIDE_LAYER_LOST, layer_id, 0);
}

// Pass `n` into layer `layer_id` failed on the GPU (main thread, after). Nothing where the layer was destroyed since or
// everything 3D reset (`l` no longer its), or everything in it replaced; a pass drawn over what this one left is no such
// thing.
static void gpu3d_pass_lost(int32_t layer_id, MBPassLayer *l, uint64_t n) {
  if (pass_layers[@(layer_id)] != l || n <= l->settled) return;
  gpu3d_tell_lost(layer_id, l);
}

// The layers lost with the app in the background, told once it is back.
static void gpu3d_tell_owed(void) {
  if (atomic_load(&render_bg)) return;
  // (the app told may destroy layers)
  for (NSNumber *k in pass_layers.allKeys) {
    MBPassLayer *l = pass_layers[k];
    if (l && l->owed) gpu3d_tell_lost(k.intValue, l);
  }
}

// of the last pass (MB_GPU3D_ERR_*)
static int32_t gpu3d_last_err;

// Only the main thread builds or submits a batch. Flush before handing a
// frame to present_q, never from that queue: it can be drawing an older frame
// while the main thread is encoding the next one. Keep the buffer out of the
// completion record so its handler cannot retain it.
// On iOS keep at most 64 passes in flight across four buffers. On macOS
// longer batches amortize submission without exceeding the same buffer cap.
enum { GPU3D_BATCH_LIMIT = TARGET_OS_IOS ? 16 : 64 };
@interface MBPassBatch : NSObject {
 @public
  int count;
  int32_t ids[GPU3D_BATCH_LIMIT];
  MBPassLayer *layers[GPU3D_BATCH_LIMIT];
  uint64_t serials[GPU3D_BATCH_LIMIT];
}
@end
@implementation MBPassBatch
@end
static MBPassBatch *gpu3d_batch;
static id<MTLCommandBuffer> gpu3d_cb;

static void gpu3d_batch_flush(void) {
  if (!gpu3d_cb) return;
  id<MTLCommandBuffer> cb = gpu3d_cb;
  MBPassBatch *b = gpu3d_batch;
  gpu3d_cb = nil;
  gpu3d_batch = nil;
  if (!b->count) {
    dispatch_semaphore_signal(gpu3d_slots);
    return;
  }
#ifdef MB_RENDER_TEST_HOOKS
  atomic_fetch_add(&mb_test_gpu3d_on_way, b->count);
#endif
  [cb addCompletedHandler:^(id<MTLCommandBuffer> done) {
    dispatch_semaphore_signal(gpu3d_slots);
    int failed = done.status != MTLCommandBufferStatusCompleted;
#ifdef MB_RENDER_TEST_HOOKS
    int left = atomic_load(&mb_test_gpu3d_fail);
    while (left > 0) {
      int next = left > b->count ? left - b->count : 0;
      if (atomic_compare_exchange_weak(&mb_test_gpu3d_fail, &left, next)) {
        failed = 1;
        break;
      }
    }
    if (!failed) atomic_fetch_sub(&mb_test_gpu3d_on_way, b->count);
#endif
    if (!failed) return;
    NSLog(@"invar gpu3d: batch of %d passes failed on the GPU: %@", b->count, done.error);
    dispatch_async(dispatch_get_main_queue(), ^{
      // A clear in the same batch may have settled an earlier pass.
      for (int i = 0; i < b->count; i++) gpu3d_pass_lost(b->ids[i], b->layers[i], b->serials[i]);
#ifdef MB_RENDER_TEST_HOOKS
      atomic_fetch_sub(&mb_test_gpu3d_on_way, b->count);
#endif
    });
  }];
  [cb commit];
}

int32_t mb_host_gpu3d_pass_run(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t target_flags,
                               const uint8_t *pass_bytes, int64_t pass_len) {
  gpu3d_last_err = MB_GPU3D_ERR_INVALID;
  if (target_layer_id <= 0 || target_layer_id >= (MB_LAYER_DEPTH_TEX - MB_LAYER_TEX) ||
      phys_w <= 0 || phys_h <= 0 || !pass_bytes || pass_len <= 0)
    return 0;
  if (!apple_gpu3d_ensure_ready() || !queue) return 0;
  // (iOS fails what is given to the GPU from the background: not taken, the app's to draw again in the next frame, which
  // comes once it is back)
  if (atomic_load(&render_bg)) {
    gpu3d_last_err = MB_GPU3D_ERR_FULL;
    return 0;
  }
  int32_t ok = 0;
  @autoreleasepool {
    int depth_only = (target_flags & MB_GPU3D_TARGET_DEPTH_ONLY) != 0;
    if (depth_only && target_flags != (MB_GPU3D_TARGET_DEPTH_ONLY | MB_GPU3D_TARGET_DEPTH)) return 0;
    int want_f16 = (target_flags & MB_GPU3D_TARGET_FLOAT16) != 0;
    int has_depth = (target_flags & MB_GPU3D_TARGET_DEPTH) != 0;
    int samples = (target_flags & MB_GPU3D_TARGET_MSAA_4X) ? 4 : 1;
    BOOL mips = ((target_flags & MB_GPU3D_TARGET_MIPMAPS) != 0) && (phys_w > 1 || phys_h > 1);
    MTLPixelFormat fmt = want_f16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
    int depth_fmt = has_depth ? MB_GPU3D_FMT_DEPTH32_FLOAT : MB_GPU3D_FMT_NONE;
    int waits = mb_gpu3d_exec_pass_waits_ex(&gpu3d_exec, pass_bytes, pass_len, phys_w, phys_h, depth_fmt, samples,
                                            depth_only, MB_LAYER_TEX + target_layer_id, apple_gpu3d_lookup_tex, NULL);
    if (waits) {
      if (waits > 0) gpu3d_last_err = MB_GPU3D_ERR_WAITS;
      return 0;
    }

    // (no wait for the presenting queue: the frames it still has to draw keep their picture, layer_keep_for_frames)
    id<MTLTexture> dst = nil;
    int allocated_new = 0;
    if (!depth_only) {
      dst = layer_tex_of(target_layer_id);
      if (!dst || (int)dst.width != phys_w || (int)dst.height != phys_h || dst.pixelFormat != fmt ||
          (dst.mipmapLevelCount > 1) != mips) {
        gpu3d_batch_flush();
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt
                                                                                      width:(NSUInteger)phys_w
                                                                                     height:(NSUInteger)phys_h
                                                                                  mipmapped:mips];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        dst = mb_new_tex(td);
        if (!dst) return 0;
        allocated_new = 1;
      }
    }

    // Preserve pending frames before adding this write. A copy (or a drain
    // on allocation failure) must never commit the write it protects.
    if (depth_only) {
      if (layer_tex_of(target_layer_id)) present_drain();
      if (!mb_gpu3d_exec_rt_depth_ready(&gpu3d_exec, target_layer_id, phys_w, phys_h, depth_fmt))
        gpu3d_batch_flush();
    } else if (!allocated_new) {
      layer_keep_for_frames(dst);
      // A different depth or sample count replaces the wrapped target.
      mb_gpu3d_host_texture target;
      if (gpu3d_cb &&
          (!apple_gpu3d_fill_host_tex(dst, &target) ||
           !mb_gpu3d_exec_rt_wrapped(&gpu3d_exec, target_layer_id, &target, depth_fmt, samples)))
        gpu3d_batch_flush();
    }

    // A failed mip blit must not commit its render along with earlier passes.
    if (mips && gpu3d_cb && gpu3d_batch->count > 0) gpu3d_batch_flush();
    if (!gpu3d_cb) {
      // A command queue limits buffers, not passes. Bound the resources
      // retained by submitted buffers even if encoding outruns the GPU.
      if (dispatch_semaphore_wait(gpu3d_slots, dispatch_time(DISPATCH_TIME_NOW, inflight_wait_frame_ms * NSEC_PER_MSEC))) {
        gpu3d_last_err = MB_GPU3D_ERR_FULL;
        return 0;
      }
      gpu3d_cb = [queue commandBuffer];
      if (!gpu3d_cb) {
        dispatch_semaphore_signal(gpu3d_slots);
        return 0;
      }
      gpu3d_batch = [MBPassBatch new];
    }
    id<MTLCommandBuffer> cb = gpu3d_cb;
    CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
    if (depth_only) {
      mb_gpu3d_host_texture target_htex;
      memset(&target_htex, 0, sizeof(target_htex));
      target_htex.struct_size = (uint32_t)sizeof(target_htex);
      target_htex.texture = NULL;
      target_htex.w = phys_w;
      target_htex.h = phys_h;
      target_htex.fmt = MB_GPU3D_FMT_NONE;
      target_htex.levels = 1;
      ok = mb_gpu3d_exec_pass(&gpu3d_exec, target_layer_id, &target_htex, 0, depth_fmt, 1,
                              pass_bytes, pass_len, apple_gpu3d_lookup_tex, NULL, (__bridge void *)cb);
    } else {
      ok = apple_gpu3d_pass_encode(&gpu3d_exec, target_layer_id, dst, allocated_new, depth_fmt, samples, mips,
                                   pass_bytes, pass_len, apple_gpu3d_lookup_tex, NULL, cb);
    }
    CFAbsoluteTime t1 = CFAbsoluteTimeGetCurrent();
    if (!ok) {
      gpu3d_batch_flush();  // Earlier passes have already returned success.
      mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, target_layer_id);
      return 0;
    }

    if (depth_only) {
      if (layer_tex_of(target_layer_id)) {
        tex_set(&layer_texs, target_layer_id, nil);
        slots_invalidate_layer(target_layer_id);
      }
      layer_replaced(target_layer_id);
    } else {
      if (allocated_new) {
        layer_table_used = 1;
        if (!tex_set(&layer_texs, target_layer_id, dst)) {
          gpu3d_batch_flush();
          mb_gpu3d_exec_invalidate_layer(&gpu3d_exec, target_layer_id);
          return 0;
        }
      }
      dst.label = nil;
      // (its first word: whether it clears the picture first; the pass was read whole above. Its depth it always clears: one
      // that does not is refused there)
      int32_t clears = 0;
      memcpy(&clears, pass_bytes, sizeof clears);
      if (allocated_new || clears) layer_replaced(target_layer_id);
    }
    if (!pass_layers) pass_layers = [NSMutableDictionary new];
    MBPassLayer *l = pass_layers[@(target_layer_id)];
    if (!l) pass_layers[@(target_layer_id)] = l = [MBPassLayer new];
    int i = gpu3d_batch->count++;
    gpu3d_batch->ids[i] = target_layer_id;
    gpu3d_batch->layers[i] = l;
    gpu3d_batch->serials[i] = ++l->passes;
    if (gpu3d_timing_on || gpu3d_batch->count == GPU3D_BATCH_LIMIT) gpu3d_batch_flush();
    gpu3d_last_cpu_ms = (t1 - t0) * 1000.0;
    if (gpu3d_timing_on) {
      [cb waitUntilCompleted];
      double gs = cb.GPUStartTime;
      double ge = cb.GPUEndTime;
      gpu3d_last_gpu_ms = (ge > gs && gs > 0.0) ? (ge - gs) * 1000.0 : 0.0;
    }
    layer_written(target_layer_id);
  }
  gpu3d_last_err = MB_GPU3D_ERR_NONE;
  return ok;
}

void mb_host_gpu3d_reset(void) {
  present_drain();
  mb_gpu3d_exec_reset(&gpu3d_exec);
  [pass_layers removeAllObjects];
}

int32_t mb_host_gpu3d_last_error(void) { return gpu3d_last_err; }
int32_t mb_host_gpu3d_take_failures(int32_t *out_pairs, int32_t max_pairs) {
  (void)out_pairs;
  (void)max_pairs;
  return 0;
}

uint64_t mb_host_gpu3d_rt_mem_bytes(void) {
  return mb_gpu3d_exec_rt_mem_bytes(&gpu3d_exec);
}

void mb_host_gpu3d_live_counts(int32_t *out5) {
  if (!out5) return;
  mb_gpu3d_live_counts c = mb_gpu3d_exec_live_counts(&gpu3d_exec);
  out5[0] = c.buffers;
  out5[1] = c.samplers;
  out5[2] = c.pipelines;
  out5[3] = c.rts;
  out5[4] = c.texs;
}

void mb_host_gpu3d_set_timing(int32_t on) {
  gpu3d_batch_flush();
  gpu3d_timing_on = on ? 1 : 0;
}

void mb_host_gpu3d_last_timing(double *out2) {
  if (!out2) return;
  out2[0] = gpu3d_last_cpu_ms;
  out2[1] = gpu3d_last_gpu_ms;
}

#if TARGET_OS_IOS
// ---- The frames a slide drawn alone (@hostapi.self_drive, groups.h's mb_drive): the one window's ----

static mb_drive drive;
static float *drive_out;
static int32_t drive_out_cap;
static int64_t drive_frames;
// (a test's: each frame drawn alone as it is drawn, its moment and its instances before they are drawn out)
void (*mb_render_drive_seen)(double at, const float *inst, int32_t n);

// (a group set by the app: it draws again, the frames it handed over ended: groups.h's mb_host_group_set)
static void mb_drive_group_said(void) { mb_drive_stop(&drive); }

void mb_render_drive_way(int32_t id, const double *way, int32_t n) { mb_drive_way(&drive, id, way, n); }

int mb_render_drive_start(double until, const float *inst, int32_t n) {
  mb_drive_keep(&drive, inst, n);
  mb_drive_start(&drive, until);
  return drive.on;
}

void mb_render_drive_stop(void) { mb_drive_stop(&drive); }

int mb_render_drive_on(void) { return drive.on; }

int64_t mb_render_drive_frames(void) { return drive_frames; }

int mb_render_drive_present(double at, double r, double g, double b) {
  if (!mb_drive_due(&drive, at)) return 0;
  if (drive_out_cap < drive.n) {
    float *grown = (float *)realloc(drive_out, sizeof(float) * (size_t)drive.n * MB_GROUP_INST);
    // (no room for it: the app draws it, as it would have)
    if (!grown) {
      mb_drive_stop(&drive);
      return 0;
    }
    drive_out = grown;
    drive_out_cap = drive.n;
  }
  int32_t n = mb_drive_frame(&drive, drive_out, at);
  if (mb_render_drive_seen) mb_render_drive_seen(at, drive_out, n);
  // (its headers moved: the whole window drawn again, as a frame the app says nothing of)
  if (rw) dirty_add(&rw->said, 0.0, 0.0, -1.0, -1.0);
  mb_render_present(drive_out, n, r, g, b);
  drive_frames++;
  return 1;
}
#endif

