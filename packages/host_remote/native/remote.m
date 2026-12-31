#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#include <stdatomic.h>
#include "remote_common.h"
#include "remote_ops.h"
#include "../../host/remote/iv_layout.h"
#include "raw_premul.h"

// Own the retained rows here so binding and encoding see the same culled instances.
static inline int32_t mb_host_groups_here(void);
static inline void mb_host_group_drop(int32_t);
static inline void mb_host_group_set(int32_t, const float *, const double *, int32_t);
static inline int32_t mb_host_ways_here(void);
static inline void mb_host_group_way(int32_t, const double *, int32_t);
static inline void mb_host_self_drive(double, const float *, int32_t);
#include "../../host/native/groups.h"

void ivr_group_set(int id, const float *rows, const double *moves, int count) {
  mb_host_group_set(id, rows, moves, count);
}
void ivr_group_drop(int id) { mb_host_group_drop(id); }

extern int32_t mb_render_atlas_lost_bumps(void);
extern int32_t mb_text_generation_now(void);
// apple_text.m's refusals, kept for each surface (as apple.h's mb_text_refusals): one surface's refused glyphs ask
// for one frame, and another surface's frame drawn whole never clears them.
typedef struct {
  int in_frame, asked;
} mb_text_refusals;
extern void mb_text_window(mb_text_refusals *r);
extern void ivr_frame(int, double, double, double, double);
extern void ivr_pointer(int, int, double, double, int);
extern void ivr_wheel(int, double, double, double, double, int);
extern void ivr_key(int, int, int);
extern void ivr_text(int, int, const char *, int, int, int);
extern void ivr_outside(int, int, int);
extern void ivr_state(int);
extern void ivr_shader_sync(int);
extern void ivr_mesh_sync(int);
extern void ivr_gpu3d_sync(int);
extern void ivr_import_sync(int);

@class IVElement;
@interface IVSurface : NSObject {
 @public
  int wid, clear, focused, pending, full, dirty_told, force_present, need_full, has_submitted;
  uint64_t attach_token;
  float last_clear[4];
  uint32_t last_backdrop;
  uint32_t last_instance_count;
  uint64_t last_op_seq;
  uint64_t last_stream_gen;
  BOOL paused;
  iv_host *host;
  double layout_w, layout_h;
  iv_bounds target_bounds;
  iv_remote_slot_state frames;
  double ax_last_query_ms;
  // painted: a frame was laid out. ax_fresh: the elements are as the last one left them.
  // ax_telling: its changes are being posted.
  BOOL painted, ax_fresh, ax_refreshing, ax_telling;
  NSNumber *ax_selected;
  NSMutableDictionary<NSNumber *, NSNumber *> *bound_images;
  uint64_t image_frame_seq;
  uint64_t committed_scene_seq;
  unsigned present_depth;
  uint16_t extra_unbinds_since_submit;
  uint64_t head_max_clean_stream_gen;
  uint64_t head_max_clean_frame_gen;
  uint64_t head_max_clean_seq;
  uint32_t head_max_clean_deps;
  BOOL atlas_retry;
  BOOL *dragRequest;
  BOOL lastDownDragged;
  void *view;
  NSMutableDictionary<NSNumber *, NSNumber *> *held;
  NSMutableDictionary<NSNumber *, NSArray<NSString *> *> *nodes;
  NSMutableDictionary<NSNumber *, IVElement *> *elements;
  NSMutableArray<NSString *> *actions;
  NSArray *children;
  NSRect ax_bounds;
  id focus;
  mb_text_refusals text_refusals;
}
@end
@implementation IVSurface
@end

// iv_gpu_bind has 32 surface slots per device.
enum { MaxSurfaces = 32 };
static iv_remote_sink sink;
static uint32_t sink_caps;
static uint64_t sink_live_bytes = IV_GPU_LIVE_BYTES;
static uint64_t epoch, generation;
static NSMutableDictionary<NSNumber *, IVSurface *> *surfaces;
static _Atomic uint64_t surface_attach_tokens[MaxSurfaces + 1];
static _Atomic uint64_t config_gen;
static uint64_t next_attach_token;
static void invalidate_present_baseline(IVSurface *s) {
  s->has_submitted = 0;
  s->need_full = 1;
}
#ifdef IV_REMOTE_TEST_COOLDOWN
static void iv_remote_set_layer_cooldown_for_test(double base_ms, double max_ms, double now_ms) {
  ivo_g.layer_cooldown_base_ms = base_ms;
  ivo_g.layer_cooldown_max_ms = max_ms;
  ivo_g.clock_override_ms = now_ms;
  ivo_g.reset_cooldown_ms = base_ms;
  ivo_g.reset_cooldown_until_ms = 0;
  ivo_g.reset_last_sent_ms = 0;
  ivo_g.reset_delayed_at_ms = 0;
  ivo_g.reset_timer_target_ms = 0;
  ivo_g.reset_pending_tail = false;
  ++ivo_g.reset_timer_gen;
  ivo_g.layer_event_seq = 0;
  ivo_blocked_clear(&ivo_g.blocked_layers);
}
#endif
static int32_t last_frame_lost, last_frame_text_gen;
static uint32_t last_frame_atlas_gen;
static IVSurface *current, *drawing;
static iv_frame frame;
static int32_t frame_lost, frame_text_gen;
static iv_result result;
static BOOL ticking, scheduled_in_tick, scheduled_external;
static BOOL tick_attempted, tick_progress, tick_head_unresidable;
static uint64_t tick_head_stream_gen, tick_head_seq, tick_prev_sent_op_seq;
static int tick_retry_wids[MaxSurfaces];
static int tick_retry_count;
static double event_ms = -1;

// INVAR_MAC_FRAME_TRACE=1: one `invar.trace ...` line on stderr (ms) for each
// deferred/ticked/submitted/presented/retired frame. Unset, a cached atomic int alone.
static atomic_int remote_frame_trace = -1;
static int remote_frame_trace_on(void) {
  int on = atomic_load_explicit(&remote_frame_trace, memory_order_relaxed);
  if (on < 0) {
    const char *v = getenv("INVAR_MAC_FRAME_TRACE");
    on = v && v[0] == '1' && v[1] == 0;
    atomic_store_explicit(&remote_frame_trace, on, memory_order_relaxed);
  }
  return on;
}
void ivr_test_reset_frame_trace(void) {
  atomic_store_explicit(&remote_frame_trace, -1, memory_order_relaxed);
}

static void add_tick_retry_wid(int wid) {
  for (int i = 0; i < tick_retry_count; ++i)
    if (tick_retry_wids[i] == wid) return;
  if (tick_retry_count < MaxSurfaces) tick_retry_wids[tick_retry_count++] = wid;
}
static int modifiers;

double ivr_now(void) { return NSProcessInfo.processInfo.systemUptime * 1000; }
double ivr_wall(void) { return NSDate.date.timeIntervalSince1970 * 1000; }
double ivr_event_time(void) { return event_ms; }
int ivr_mods(void) { return modifiers; }
int ivr_current(void) { return current ? current->wid : 0; }
int ivr_window_state(int id) {
  IVSurface *s = surfaces[@(id)];
  return s ? 1 | (s->focused << 1) : 0;
}
int ivr_platform(void) { return 0; }

static iv_remote_diag_fn diagnostic_fn;
static void *diagnostic_context;
void iv_remote_set_diagnostic(iv_remote_diag_fn callback, void *context) {
  diagnostic_fn = callback;
  diagnostic_context = context;
}
static void diagnose(IVSurface *s, int kind, int detail, double elapsed) {
  if (diagnostic_fn) diagnostic_fn(diagnostic_context, s->wid, kind, detail, elapsed);
}

static unsigned available(IVSurface *s, double now) {
  unsigned slot;
  double elapsed = 0;
  int events = iv_remote_slots_available(&s->frames, now, &slot, &elapsed);
  // A demand-driven sink may never tick again until a lease returns.
  if ((events & IV_REMOTE_STARVE_BEGAN) && diagnostic_fn) {
    __weak IVSurface *weak = s;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
      IVSurface *surface = weak;
      if (surface && surface->host && surface->pending && !surface->paused && surface->frames.starved_since_ms == now)
        available(surface, ivr_now());
    });
  }
  if (events & IV_REMOTE_STARVE_DIAG) diagnose(s, IV_DIAG_SLOT_STARVATION, IV_SLOTS, elapsed);
  return slot;
}

static void schedule(IVSurface *s) {
  if (!s || !s->host) return;
  s->pending = 1;
  if (s->paused) return;
  if (available(s, ivr_now()) == IV_SLOTS) return;
  BOOL *flag = ticking ? &scheduled_in_tick : &scheduled_external;
  if (!*flag) {
    *flag = YES;
    sink.wake(sink.context);
  }
}

void ivr_request_all(void) { for (IVSurface *s in surfaces.allValues) schedule(s); }
void ivr_request_surface(int wid) {
  if (wid > 0) {
    schedule(surfaces[@(wid)]);
    return;
  }
  if (current) schedule(current);
  else ivr_request_all();
}
static void wake(void *unused) {
  dispatch_async(dispatch_get_main_queue(), ^{ ivr_request_all(); });
}
static void text_wake(void *unused) {
  (void)unused;
  if (drawing && NSThread.isMainThread) {
    schedule(drawing);
    return;
  }
  wake(NULL);
}
static void wake_now(void) { wake(NULL); }
void *ivr_wake_ptr(void) { return wake_now; }
static void wake_after_impl(int wid, double ms, BOOL shared) {
  double delay = isfinite(ms) ? fmin(fmax(ms, 0), 86400000) : 0;
  int64_t ns = (int64_t)(delay * NSEC_PER_MSEC);
  uint64_t gen = atomic_load_explicit(&config_gen, memory_order_acquire);
  if (wid > 0) {
    if (wid <= MaxSurfaces) {
      uint64_t tok = atomic_load_explicit(&surface_attach_tokens[wid], memory_order_acquire);
      if (tok) {
        int target_wid = wid;
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, ns), dispatch_get_main_queue(), ^{
          if (atomic_load_explicit(&config_gen, memory_order_acquire) != gen) return;
          IVSurface *live = surfaces[@(target_wid)];
          if (live && live->host && live->attach_token == tok) schedule(live);
          else if (shared) ivr_request_all();
        });
        return;
      }
    }
    if (shared) {
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, ns), dispatch_get_main_queue(), ^{
        if (atomic_load_explicit(&config_gen, memory_order_acquire) != gen) return;
        ivr_request_all();
      });
    }
    return;
  }
  IVSurface *origin = NSThread.isMainThread ? current : nil;
  if (origin) {
    uint64_t tok = origin->attach_token;
    int target_wid = origin->wid;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, ns), dispatch_get_main_queue(), ^{
      if (atomic_load_explicit(&config_gen, memory_order_acquire) != gen) return;
      IVSurface *live = surfaces[@(target_wid)];
      if (live && live->host && live->attach_token == tok) schedule(live);
      else if (shared) ivr_request_all();
    });
    return;
  }
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, ns), dispatch_get_main_queue(), ^{
    if (atomic_load_explicit(&config_gen, memory_order_acquire) != gen) return;
    ivr_request_all();
  });
}

void ivr_wake_after_for(int wid, double ms) { wake_after_impl(wid, ms, NO); }
void ivr_wake_after_shared(int wid, double ms) { wake_after_impl(wid, ms, YES); }
void ivr_wake_after(double ms) { ivr_wake_after_for(0, ms); }

static int host_surface_state(int wid) {
  IVSurface *s = surfaces[@(wid)];
  if (!s || !s->host) return IVO_SURFACE_NONE;
  return s->paused ? IVO_SURFACE_PAUSED : IVO_SURFACE_ACTIVE;
}

static int host_next_surface(int after) {
  int next = 0;
  for (IVSurface *s in surfaces.allValues) {
    if (s->host && s->wid > after && (!next || s->wid < next)) next = s->wid;
  }
  return next;
}

static IVSurface *pick_surface(int wid) {
  IVSurface *s = current ?: (wid > 0 ? surfaces[@(wid)] : nil);
  // Global operations can ride any frame. Prefer a surface that can still tick.
  if (!s) for (IVSurface *candidate in surfaces.allValues) {
    s = candidate;
    if (!s->paused) break;
  }
  return (s && s->host) ? s : nil;
}

static void host_schedule_any(int wid) {
  IVSurface *s = pick_surface(wid);
  if (s && s != drawing) schedule(s);
}

static void host_schedule_surface(int wid) {
  schedule(surfaces[@(wid)]);
}

static void host_arm_timer(int which, double delay_ms, uint64_t gen) {
  int64_t delay_ns = (which == IVO_TIMER_OWED)
      ? (int64_t)(uint32_t)delay_ms * NSEC_PER_MSEC
      : (int64_t)(delay_ms * NSEC_PER_MSEC);
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay_ns), dispatch_get_main_queue(), ^{
    ivo_timer(which, gen);
  });
}

static uint64_t host_epoch(void) { return epoch; }

const ivo_host_fns ivo_host = {
    .now_ms = ivr_now,
    .epoch = host_epoch,
    .surface_state = host_surface_state,
    .next_surface = host_next_surface,
    .arm_timer = host_arm_timer,
    .schedule_any = host_schedule_any,
    .schedule_surface = host_schedule_surface,
    .outside = ivr_outside,
};

uint64_t iv_remote_owed_timer_fires_for_test(void) { return ivo_owed_timer_fires(); }
uint64_t iv_remote_owed_timer_stale_fires_for_test(void) { return ivo_owed_timer_stale_fires(); }
uint32_t iv_remote_owed_timer_delay_ms_for_test(void) { return ivo_owed_timer_delay_ms(); }
uint32_t iv_remote_owed_timer_inflight_for_test(void) { return ivo_owed_timer_inflight(); }

#include "accessibility.h"
#include "input.h"
#include "images.h"

iv_result iv_remote_configure(const iv_remote_sink *config, uint64_t start) {
  if (surfaces.count || ticking) return IV_NO_SPACE;
  iv_remote_sink_config valid;
  iv_result rc = iv_remote_validate_sink(config, start, epoch, ivo_g.epoch_ops_sent ? 1 : 0, &valid);
  if (rc != IV_OK) return rc;
  bool epoch_changed = (start != epoch);
  sink = valid.sink;
  sink_caps = valid.caps;
  sink_live_bytes = valid.live_bytes;
  epoch = start;
  surfaces = [NSMutableDictionary new];
  atomic_fetch_add_explicit(&config_gen, 1, memory_order_acq_rel);
  for (int i = 1; i <= MaxSurfaces; ++i) atomic_store_explicit(&surface_attach_tokens[i], 0, memory_order_release);
  ivo_configure(valid.sink.abi_version, IV_SHADER_LANG_MSL, valid.caps, valid.gpu3d_caps, valid.live_bytes,
                epoch_changed);
  last_frame_lost = mb_render_atlas_lost_bumps();
  last_frame_text_gen = mb_text_generation_now();
  last_frame_atlas_gen = (uint32_t)(last_frame_text_gen + last_frame_lost);
  scheduled_in_tick = scheduled_external = NO;
  iv_mac_frame_callback(text_wake, NULL);
  ivr_shader_sync(ivo_shader_enabled() ? 1 : 0);
  ivr_mesh_sync(ivo_mesh_enabled() ? 1 : 0);
  ivr_gpu3d_sync(ivo_gpu3d_enabled() ? 1 : 0);
  ivr_import_sync(ivo_import_enabled() ? 1 : 0);
  ivo_settle_imports();
  return IV_OK;
}

int ivr_import_supported(void) { return ivo_import_enabled() ? 1 : 0; }
int ivr_shader_supported(void) { return ivo_shader_enabled() ? 1 : 0; }
int ivr_layer_supported(void) { return ivo_shader_enabled() ? 1 : 0; }
int ivr_layer_render_supported(void) { return ivo_layer_render_enabled() ? 1 : 0; }
int ivr_mesh_supported(void) { return ivo_mesh_enabled() ? 1 : 0; }

int ivr_shader_create(int wid, int id, const char *msl, int msl_len) {
  if (!ivo_shader_enabled() || id <= 0 || !msl || msl_len <= 0 || msl_len > IV_MAX_SHADER_SOURCE) return 0;
  if (memchr(msl, 0, (size_t)msl_len) != NULL) return 0;
  NSString *utf8 = [[NSString alloc] initWithBytes:msl length:(size_t)msl_len encoding:NSUTF8StringEncoding];
  if (!utf8) return 0;
  return ivo_shader_create(wid, id, msl, msl_len);
}

void ivr_shader_destroy(int id) { ivo_shader_destroy(id); }

void iv_remote_ops_report(const uint8_t *bytes, size_t length) { ivo_report(bytes, length); }

int ivr_shader_run(int wid, int prog_id, int layer_id, int w, int h, const double *uniforms, int n_uniforms,
                   const int *tex_ids, int n_tex, int flags) {
  return ivo_shader_run(wid, prog_id, layer_id, w, h, uniforms, n_uniforms, tex_ids, n_tex, flags);
}

int ivr_layer_import(int wid, int frame, int layer_id, int w, int h, int flags) {
  return ivo_layer_import(wid, frame, layer_id, w, h, flags);
}

void ivr_layer_destroy(int wid, int layer_id) { ivo_layer_destroy(wid, layer_id); }

static iv_result rebind(IVSurface *s, uint64_t e) {
  iv_result rc = iv_host_bind(s->host, e, ++generation);
  if (rc == IV_OK) {
    s->has_submitted = 0;
    s->need_full = 0;
    s->extra_unbinds_since_submit = 0;
    iv_remote_slots_reset(&s->frames);
    schedule(s);
  }
  return rc;
}

iv_result iv_remote_restart(uint64_t next) {
  if (!epoch || next <= epoch) return IV_STALE;
  if (ticking || drawing) return IV_NO_SPACE;
  for (IVSurface *s in surfaces.allValues) {
    iv_result rc = rebind(s, next);
    if (rc != IV_OK) return rc;
    epoch = next; // iv_host_bind has already advanced the process epoch.
    s->frames.due = 0;
  }
  epoch = next;
  ivo_restart();
  return IV_OK;
}

iv_result iv_remote_resize(int id, double w, double h, double scale) {
  return iv_remote_resize_with_target(id, w, h, scale, NULL);
}

iv_result iv_remote_resize_with_target(int id, double w, double h, double scale, const iv_bounds *target) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return IV_STALE;
  if (ticking) return IV_NO_SPACE;
  iv_bounds b;
  double layout_w, layout_h;
  iv_result rc = iv_remote_compute_bounds(w, h, scale, target, &b, &layout_w, &layout_h);
  if (rc != IV_OK) return rc;
  rc = rebind(s, epoch);
  if (rc != IV_OK) return rc;
  s->target_bounds = b;
  s->layout_w = layout_w;
  s->layout_h = layout_h;
  [(__bridge NSView *)s->view setFrameSize:NSMakeSize(w, h)];
  return IV_OK;
}

int ivr_attach(void *parent, int clear, int flags) {
  if (!surfaces || !parent || drawing || surfaces.count >= MaxSurfaces) return -1;
  int wid = 1;
  while (surfaces[@(wid)]) ++wid;
  IVSurface *s = [IVSurface new];
  s->wid = wid;
  s->clear = clear;
  s->held = [NSMutableDictionary new];
  if (iv_host_create(epoch, wid, ++generation, &s->host) != IV_OK) return -1;
  if (sink.abi_version >= IV_WIRE_V2) {
    if (iv_host_set_abi(s->host, IV_WIRE_V2,
                        sink_caps & (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT)) != IV_OK) {
      iv_host_destroy(s->host);
      return -1;
    }
  }
  iv_mac_input input = {sizeof(input), IV_WIRE_V1, (__bridge void *)s, hit, event, text, focus,
                        ax_children, ax_focus, ax_hit};
  s->bound_images = [NSMutableDictionary new];
  if (iv_mac_attach(parent, &input, flags, &s->view) != IV_OK) {
    iv_host_destroy(s->host);
    return -1;
  }
  NSView *v = (__bridge NSView *)s->view;
  s->target_bounds = (iv_bounds){.width = v.bounds.size.width, .height = v.bounds.size.height,
                                 .scale = v.window.backingScaleFactor ?: 1};
  iv_extent e;
  if (iv_layout_extent(&s->target_bounds, &e) == IV_OK) {
    s->layout_w = e.width;
    s->layout_h = e.height;
  }
  uint64_t tok = ++next_attach_token;
  s->attach_token = tok;
  atomic_store_explicit(&surface_attach_tokens[wid], tok, memory_order_release);
  surfaces[@(wid)] = s;
  schedule(s);
  return wid;
}

void ivr_detach(int id) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return;
  if (drawing == s) {
    drawing = nil;
    mb_text_window(NULL);
  }
  if (s->focused) modifiers = 0;
  ivo_surface_detached(id);
  if (id > 0 && id <= MaxSurfaces) atomic_store_explicit(&surface_attach_tokens[id], 0, memory_order_release);
  [surfaces removeObjectForKey:@(id)];
  iv_mac_detach(s->view);
  s->view = NULL;
  iv_host_destroy(s->host);
  s->host = NULL;
  s->bound_images = nil;
  if (!surfaces.count) scheduled_in_tick = scheduled_external = NO;
}

void *iv_remote_view(int id) {
  IVSurface *s = surfaces[@(id)];
  return s ? s->view : NULL;
}
void iv_remote_set_unhandled_key(int id, iv_mac_unhandled_key_fn callback) {
  iv_mac_set_unhandled_key(iv_remote_view(id), id, callback);
}
void iv_remote_set_unhandled_key_handler(int id, iv_mac_unhandled_key_handler_fn callback, void *context) {
  iv_mac_set_unhandled_key_handler(iv_remote_view(id), id, callback, context);
}

void iv_remote_flags(int id, int bits) { iv_mac_flags(iv_remote_view(id), bits); }

void iv_remote_set_hit_rects(int id, const double *rects, int count) {
  iv_mac_set_hit_rects(iv_remote_view(id), rects, count);
}

void iv_remote_set_paused(int id, int paused) {
  IVSurface *s = surfaces[@(id)];
  if (!s || s->paused == (paused != 0)) return;
  s->paused = paused != 0;
  if (s->paused) {
    s->frames.starved_since_ms = s->frames.last_starved_diag_ms = 0;
    return;
  }
  BOOL owed = ivo_resume_owed(id) ? YES : NO;
  if (s->pending || s->frames.wanted || s->frames.due || owed) schedule(s);
}

void iv_remote_invalidate(int id) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return;
  s->force_present = 1;
  schedule(s);
}

uint64_t iv_remote_request(int id) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return 0;
  uint64_t ticket = iv_host_request(s->host);
  iv_remote_slots_request(&s->frames, ticket);
  s->force_present = 1;
  schedule(s);
  return ticket;
}
void iv_remote_cancel(int id, uint64_t ticket) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return;
  iv_remote_slots_cancel(&s->frames, ticket);
  iv_host_cancel(s->host, ticket);
}
uint64_t iv_remote_take(int id) {
  IVSurface *s = surfaces[@(id)];
  return s ? iv_remote_slots_take(&s->frames) : 0;
}
void iv_remote_presented(const iv_gpu_lease *l) {
  if (!l) return;
  IVSurface *s = surfaces[@(l->surface)];
  if (!s) return;
  uint64_t ticket = iv_remote_slots_presented(&s->frames, l);
  if (remote_frame_trace_on())
    fprintf(stderr, "invar.trace presented wid=%d slot=%u serial=%llu epoch=%llu now=%.3f\n", s->wid, l->slot,
            (unsigned long long)l->serial, (unsigned long long)l->epoch, CACurrentMediaTime() * 1000.0);
  if (ticket) iv_host_cancel(s->host, ticket);
}
void iv_remote_retire(const iv_gpu_lease *l, int outcome) {
  if (!l) return;
  IVSurface *s = surfaces[@(l->surface)];
  int was_full;
  if (!s || !iv_remote_slots_retire(&s->frames, l, &outcome, &was_full)) return;
  iv_host_retire(s->host, l, outcome);
  if (outcome == IV_CANCELED) {
    invalidate_present_baseline(s);
  }
  if (outcome != IV_RELEASED && remote_frame_trace_on())
    fprintf(stderr, "invar.trace retired wid=%d slot=%u serial=%llu epoch=%llu outcome=%d now=%.3f\n", s->wid, l->slot,
            (unsigned long long)l->serial, (unsigned long long)l->epoch, outcome, CACurrentMediaTime() * 1000.0);
  if (outcome == IV_CANCELED || (s->pending && (was_full || (!scheduled_in_tick && !scheduled_external)))) schedule(s);
}
void iv_remote_abort(int id) {
  if (drawing && drawing->wid == id) {
    invalidate_present_baseline(drawing);
    iv_host_abort(drawing->host);
    drawing = nil;
  }
}

void ivr_dirty(double x, double y, double w, double h) {
  if (drawing) {
    drawing->dirty_told = 1;
    iv_remote_dirty_rect(&frame, &drawing->full, x, y, w, h);
  }
}

static int host_has_pending_updates(const iv_host *h, uint16_t extra_unbinds) {
  iv_host_sim sim;
  iv_host_sim_init(&sim, h, extra_unbinds);
  if (sim.replay || sim.begun_full || sim.dirty_tile_count > 0) return 1;
  for (unsigned i = 0; i < IV_MAX_UPDATES; ++i) {
    if (!sim.images[i].id) continue;
    if (sim.images[i].drop || sim.images[i].dirty) return 1;
  }
  return 0;
}

static iv_result expand_rows(const float **rows, int *count, float **storage) {
  if (*count < 0 || *count > IV_MAX_INSTANCES) return IV_LIMIT;
  if (*count && !*rows) return IV_INVALID;
  BOOL groups = NO;
  // Match the host's checks before the group walker converts floats to integers.
  for (int i = 0; i < *count; i++) {
    const float *v = *rows + (size_t)i * IV_INSTANCE_FLOATS;
    if (!(v[5] >= 0 && v[5] <= 0x1p24f) || truncf(v[5]) != v[5]) return IV_INVALID;
    if (v[5] == 8 && !(fabsf(v[12]) <= 0x1p24f)) return IV_INVALID;
    if (v[5] != MB_GROUP_HEAD) continue;
    if (!(v[12] > 0 && v[12] <= 0x1p24f && v[13] >= 0 && v[13] <= 0x1p24f &&
          v[14] >= 1 && v[14] <= *count - i) ||
        truncf(v[12]) != v[12] || truncf(v[13]) != v[13] || truncf(v[14]) != v[14]) return IV_INVALID;
    i += (int)v[14] - 1;
    groups = YES;
  }
  if (groups) {
    *storage = malloc((size_t)*count * IV_INSTANCE_FLOATS * sizeof(float));
    if (!*storage) return IV_NO_SPACE;
    int expanded = mb_groups_floats(*storage, *rows, *count);
    if (expanded < 0 || expanded > *count) return IV_LIMIT;
    *count = expanded;
    *rows = *storage;
  }
  return IV_OK;
}

int ivr_layer_render(int wid, int layer_id, int pw, int ph, double scale, const float *inst, int count) {
  if (!ivo_layer_render_begin(layer_id, pw, ph, scale, inst, count)) return 0;
  if (iv_host_atlas_refused()) return 0;
  int32_t cur_lost = mb_render_atlas_lost_bumps();
  int32_t cur_text_gen = mb_text_generation_now();
  if (drawing ? (cur_lost != frame_lost || cur_text_gen != frame_text_gen)
              : (cur_lost != last_frame_lost || cur_text_gen != last_frame_text_gen))
    return 0;
  uint32_t op_atlas_gen = drawing ? frame.atlas_generation : last_frame_atlas_gen;
  if (!ivo_layer_render_admit(layer_id, pw, ph)) return 0;

  const float *rows = inst;
  int n = count;
  float *storage = NULL;
  if (n > 0) {
    if (expand_rows(&rows, &n, &storage) != IV_OK) {
      free(storage);
      return 0;
    }
  }
  ivo_blob *inst_data = NULL;
  bool copied = ivo_layer_render_copy(rows, n, &inst_data);
  free(storage);
  if (!copied) return 0;
  return ivo_layer_render_commit(wid, layer_id, pw, ph, scale, op_atlas_gen, n, inst_data);
}

int ivr_mesh_draw_batch(int wid, int target_layer_id, int phys_w, int phys_h, int clear,
                        const float *verts, int n_verts,
                        const int32_t *indices, int n_indices,
                        const float *cmds, int n_cmds) {
  return ivo_mesh_draw_batch(wid, target_layer_id, phys_w, phys_h, clear, verts, n_verts, indices, n_indices, cmds,
                             n_cmds);
}

int ivr_gpu3d_enabled(void) { return ivo_gpu3d_enabled() ? 1 : 0; }
int ivr_gpu3d_caps(void) { return ivo_gpu3d_caps(); }

int ivr_gpu3d_buffer_create(int wid, int id, int usage, const uint8_t *data, int len) {
  return ivo_gpu3d_buffer_create(wid, id, usage, data, len);
}
int ivr_gpu3d_buffer_update(int wid, int id, int offset, const uint8_t *data, int len) {
  return ivo_gpu3d_buffer_update(wid, id, offset, data, len);
}
void ivr_gpu3d_buffer_destroy(int wid, int id) { ivo_gpu3d_buffer_destroy(wid, id); }

int ivr_gpu3d_sampler_create(int wid, int id, int wrap_s, int wrap_t, int mag_f, int min_f, int cmp_f) {
  return ivo_gpu3d_sampler_create(wid, id, wrap_s, wrap_t, mag_f, min_f, cmp_f);
}
void ivr_gpu3d_sampler_destroy(int wid, int id) { ivo_gpu3d_sampler_destroy(wid, id); }

int ivr_gpu3d_pipeline_create(int wid, int id, const uint8_t *desc, int desc_len) {
  return ivo_gpu3d_pipeline_create(wid, id, desc, desc_len);
}
void ivr_gpu3d_pipeline_destroy(int wid, int id) { ivo_gpu3d_pipeline_destroy(wid, id); }
int ivr_gpu3d_pipeline_status(int id) { return ivo_gpu3d_pipeline_status(id); }

int ivr_gpu3d_pass_run(int wid, int target_layer_id, int phys_w, int phys_h, int flags,
                       const uint8_t *pass_bytes, int pass_len) {
  return ivo_gpu3d_pass_run(wid, target_layer_id, phys_w, phys_h, flags, pass_bytes, pass_len);
}
void ivr_gpu3d_reset(int wid) { ivo_gpu3d_reset(wid); }
int ivr_gpu3d_last_error(void) { return ivo_gpu3d_last_error(); }
void ivr_gpu3d_refused(void) { ivo_gpu3d_refused(); }

static void demote_op_seq_unreferenced(IVSurface *s, const iv_op *ops, uint32_t op_count, float max_img,
                                       uint32_t backdrop, uint64_t op_seq, uint64_t dropped_op_seq) {
  IVIdList keep = {0};
  for (uint32_t i = 0; i < op_count; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    collect_instance_image_ids(ops[i].u.layer_render.instances, (int)ops[i].u.layer_render.instance_count,
                               max_img, backdrop, &keep);
  }
  for (NSNumber *key in s->bound_images.allKeys) {
    if (s->bound_images[key].unsignedLongLongValue == op_seq && !id_list_has(&keep, (uint32_t)key.intValue)) {
      s->bound_images[key] = @(dropped_op_seq);
    }
  }
}

static iv_result host_bind_scene_l2(IVSurface *s, const IVIdList *scene_ids, uint64_t scene_seq, uint64_t cur_frame_idx,
                                    uint8_t *packet) {
  if (scene_ids->overflow) return IV_LIMIT;
  IVIdList scene_missing = {0};
  for (uint32_t i = 0; i < scene_ids->count; ++i) {
    uint32_t id = scene_ids->ids[i];
    if (s->bound_images[@(id)]) {
      s->bound_images[@(id)] = @(scene_seq);
    } else {
      IVImage *im = images[@(id)];
      if (!im || im->state != 1) return IV_INVALID;
      id_list_add(&scene_missing, id);
    }
  }
  if (scene_missing.count > 0) {
    iv_host_res rs;
    iv_host_resources(s->host, &rs);
    while (rs.live_images + scene_missing.count > IV_MAX_UPDATES) {
      iv_result rc = evict_image_below(s, scene_seq);
      if (rc != IV_OK) return rc;
      iv_host_resources(s->host, &rs);
    }
    uint32_t new_phys = host_count_new_phys(s->host, scene_missing.ids, scene_missing.count);
    if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
      iv_result rc = drain_drops(s, packet, cur_frame_idx, YES, scene_seq, NULL, NULL);
      if (rc != IV_OK) return rc;
    }
    for (uint32_t i = 0; i < scene_missing.count; ++i) {
      iv_result rc = host_bind_single_with_rule(s, scene_missing.ids[i], scene_seq, cur_frame_idx, YES, scene_seq,
                                                NULL, NULL, packet, NO);
      if (rc != IV_OK) return rc;
    }
  }
  return IV_OK;
}

static void record_nested_newly_bound(IVSurface *s, const IVIdList *entry_live, uint32_t *newly_bound,
                                      uint32_t *newly_count) {
  *newly_count = 0;
  for (NSNumber *key in s->bound_images) {
    uint32_t id = (uint32_t)key.intValue;
    if (!id_list_has(entry_live, id) && *newly_count < IV_MAX_UPDATES) newly_bound[(*newly_count)++] = id;
  }
}

void ivr_present(const float *data, int count, double r, double g, double b) {
  IVSurface *s = drawing;
  if (!s || s != current) return;
  static uint8_t packet[IV_MAX_BYTES];
  size_t length = 0;
  iv_gpu_lease lease;
  float *storage = NULL;
  result = expand_rows(&data, &count, &storage);
  if (result != IV_OK) {
    if (s->present_depth == 0) invalidate_present_baseline(s);
    free(storage);
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }

  BOOL nested = (s->present_depth > 0);
  ++s->present_depth;

  // Save outer frame fields for nested failure rollback (only instance_count/clear/damage_count;
  // op fields are cleared in Step 1 only after taking ownership of frame.ops).
  uint32_t saved_inst_count = frame.instance_count;
  float saved_clear[4];
  memcpy(saved_clear, frame.clear, sizeof(saved_clear));
  uint32_t saved_damage_count = frame.damage_count;

  // Snapshot entry host live IDs & ages BEFORE any mutation (used for Path P witness, nested rollback,
  // and end-of-tick L0).
  uint32_t entry_order_ids[IV_MAX_UPDATES];
  uint64_t entry_order_ages[IV_MAX_UPDATES];
  uint32_t entry_order_count = 0;
  IVIdList entry_live_ids = {0};
  for (NSNumber *key in s->bound_images) {
    uint32_t id = (uint32_t)key.intValue;
    if (entry_order_count < IV_MAX_UPDATES) {
      entry_order_ids[entry_order_count] = id;
      entry_order_ages[entry_order_count] = s->bound_images[key].unsignedLongLongValue;
      ++entry_order_count;
    }
    if (iv_host_image_has_pixels(s->host, id)) id_list_add(&entry_live_ids, id);
  }
  iv_host_res entry_res;
  iv_host_resources(s->host, &entry_res);
  uint32_t entry_live_count = entry_res.live_images;

  float max_img = (float)(ivo_shader_enabled() ? IV_LAYER_TEX_BASE : 0xffffffU);
  uint64_t entry_stream_gen = ivo_g.stream_gen;
  uint64_t entry_prev_sent = ivo_g.sent_op_seq;
  uint64_t entry_frame_gen = frame.generation;
  uint64_t entry_head_seq = 0;
  IVIdList entry_head_ready_ids = {0};
  uint32_t entry_head_ready_distinct = 0;
  size_t entry_head_ready_bytes = 0;
  BOOL track_l0 = (!nested && ticking && ivo_shader_enabled() && ivo_g.unacked_ops.count > 0);
  if (track_l0) {
    const ivo_queued_op *head = &ivo_g.unacked_ops.items[0];
    entry_head_seq = head->seq;
    if (!tick_attempted || tick_head_seq == 0 || tick_head_stream_gen != entry_stream_gen ||
        tick_head_seq != entry_head_seq) {
      tick_head_stream_gen = entry_stream_gen;
      tick_head_seq = entry_head_seq;
      tick_prev_sent_op_seq = entry_prev_sent;
      tick_progress = NO;
      tick_head_unresidable = NO;
      tick_retry_count = 0;
    }
    collect_op_ready_images(&head->op, max_img, frame.backdrop, &entry_head_ready_ids,
                            &entry_head_ready_distinct, &entry_head_ready_bytes);
    if (entry_head_seq > entry_prev_sent && ivo_is_layer_write_op(&head->op, NULL)) {
      if (entry_head_ready_ids.overflow || entry_head_ready_distinct > IV_MAX_UPDATES ||
          168U + (size_t)entry_head_ready_distinct * 32U + entry_head_ready_bytes > (size_t)IV_MAX_BYTES) {
        tick_head_unresidable = YES;
      }
    }
    tick_attempted = YES;
  }

  BOOL lost = mb_render_atlas_lost_bumps() != frame_lost;
  ivo_present_batch batch;
  ivo_fill(&batch);

  IVIdList scene_ids = {0};
  collect_instance_image_ids(data, count, max_img, frame.backdrop, &scene_ids);

  {
    float cur_clear[4];
    if (!s->clear) {
      cur_clear[0] = (float)r;
      cur_clear[1] = (float)g;
      cur_clear[2] = (float)b;
      cur_clear[3] = 1.0f;
    } else {
      memcpy(cur_clear, frame.clear, sizeof(cur_clear));
    }
    int clear_same = cur_clear[0] == s->last_clear[0] && cur_clear[1] == s->last_clear[1] &&
                     cur_clear[2] == s->last_clear[2] && cur_clear[3] == s->last_clear[3];
    int ops_active = ivo_owed(s->wid) || batch.op_count > 0 || ivo_g.unacked_ops.count > 0 ||
                     ivo_g.g3d_late.count > 0 || ivo_g.imports_pending.count > 0 ||
                     ivo_g.imports_settling.count > 0 || ivo_g.reset_pending_tail ||
                     ivo_g.next_op_seq != s->last_op_seq || ivo_g.stream_gen != s->last_stream_gen;
    int atlas_refused = iv_host_atlas_refused() ? 1 : 0;
    int text_gen_changed = mb_text_generation_now() != frame_text_gen;
    iv_remote_skip_check skip = {
        .nested = nested ? 1 : 0,
        .has_submitted = s->has_submitted,
        .dirty_told = s->dirty_told,
        .full = (s->full || s->need_full) ? 1 : 0,
        .damage_count = frame.damage_count,
        .frame_flags = frame.flags,
        .force_present = s->force_present,
        .wanted_ticket = s->frames.wanted,
        .frame_ticket = frame.ticket,
        .atlas_retry = s->atlas_retry ? 1 : 0,
        .atlas_lost = lost ? 1 : 0,
        .atlas_refused = atlas_refused,
        .text_gen_changed = text_gen_changed,
        .extra_unbinds = s->extra_unbinds_since_submit,
        .host_dirty = 0,
        .ops_active = ops_active,
        .scene_images_unbound = 0,
        .clear_same = clear_same,
        .backdrop_same = frame.backdrop == s->last_backdrop,
        .instance_count_same = (uint32_t)count == s->last_instance_count,
    };
    if (iv_remote_can_skip_unchanged(&skip)) {
      int scene_unbound = scene_ids.overflow ? 1 : 0;
      for (uint32_t i = 0; !scene_unbound && i < scene_ids.count; ++i) {
        uint32_t id = scene_ids.ids[i];
        if (!s->bound_images[@(id)] || !iv_host_image_clean_sent(s->host, id)) scene_unbound = 1;
      }
      skip.scene_images_unbound = scene_unbound;
      if (!scene_unbound) skip.host_dirty = host_has_pending_updates(s->host, s->extra_unbinds_since_submit);
      if (iv_remote_can_skip_unchanged(&skip)) {
        ivo_fill_end(&batch);
        free(storage);
        iv_host_abort(s->host);
        drawing = nil;
        if (remote_frame_trace_on())
          fprintf(stderr, "invar.trace skipped wid=%d now=%.3f\n", s->wid, CACurrentMediaTime() * 1000.0);
        --s->present_depth;
        result = IV_OK;
        return;
      }
    }
  }

  frame.instance_count = (uint32_t)count;

  // Advance monotonic 3-tier frame sequence.
  s->image_frame_seq += 3;
  uint64_t scene_seq = s->image_frame_seq;
  uint64_t op_seq = scene_seq - 1;
  uint64_t dropped_op_seq = scene_seq - 2;
  uint64_t cur_frame_idx = frame_idx_of(scene_seq);

  if (lost) {
    // Only pin resident scene/op ages on non-nested atlas-refused frames so nested early return never mutates ages.
    if (!nested) {
      invalidate_present_baseline(s);
      for (uint32_t i = 0; i < scene_ids.count; ++i)
        if (s->bound_images[@(scene_ids.ids[i])]) s->bound_images[@(scene_ids.ids[i])] = @(scene_seq);
      uint32_t lost_op_count = (sink.abi_version >= IV_WIRE_V2) ? batch.op_count : 0U;
      for (uint32_t i = 0; i < lost_op_count; ++i) {
        if (batch.ops[i].kind != IV_OP_LAYER_RENDER || !batch.ops[i].u.layer_render.instance_count) continue;
        const float *d = batch.ops[i].u.layer_render.instances;
        uint32_t n_op = batch.ops[i].u.layer_render.instance_count;
        for (uint32_t j = 0; j < n_op; ++j, d += IV_INSTANCE_FLOATS) {
          float tid = mb_inst_tid(d);
          if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
          NSNumber *key = @((uint32_t)tid);
          NSNumber *cur = s->bound_images[key];
          if (cur && cur.unsignedLongLongValue < op_seq) s->bound_images[key] = @(op_seq);
        }
      }
      s->committed_scene_seq = scene_seq;
      if (track_l0) add_tick_retry_wid(s->wid);
    }
    ivo_fill_end(&batch);
    free(storage);
    if (nested) {
      frame.instance_count = saved_inst_count;
      memcpy(frame.clear, saved_clear, sizeof(saved_clear));
      frame.damage_count = saved_damage_count;
    }
    --s->present_depth;
    result = IV_LIMIT;
    return;
  }

  if (!s->clear) {
    frame.clear[0] = r;
    frame.clear[1] = g;
    frame.clear[2] = b;
    frame.clear[3] = 1;
  }
  if ((!nested && s->need_full) || ivo_owed(s->wid)) {
    s->full = 1;
    frame.damage_count = 0;
  }
  uint32_t eff_dmg = frame.damage_count;
  uint32_t allow_op_count = (sink.abi_version >= IV_WIRE_V2) ? batch.op_count : 0U;

  size_t op_prefix_bytes[IV_MAX_OPS + 1];
  op_prefix_bytes[0] = 0;
  for (uint32_t i = 0; i < allow_op_count; ++i)
    op_prefix_bytes[i + 1] = op_prefix_bytes[i] + ivo_op_wire_size(&batch.ops[i]);

  // Freeze parent NSMutableSet enumeration order once for both Path P sim and Path P commit.
  NSMutableSet<NSNumber *> *path_p_scene_miss_set = [NSMutableSet set];
  for (uint32_t i = 0; i < scene_ids.count; ++i) {
    uint32_t id = scene_ids.ids[i];
    if (!s->bound_images[@(id)]) [path_p_scene_miss_set addObject:@(id)];
  }
  NSMutableSet<NSNumber *> *path_p_op_miss_set = [NSMutableSet set];
  for (uint32_t i = 0; i < allow_op_count; ++i) {
    if (batch.ops[i].kind != IV_OP_LAYER_RENDER || !batch.ops[i].u.layer_render.instance_count) continue;
    const float *d = batch.ops[i].u.layer_render.instances;
    uint32_t n_op = batch.ops[i].u.layer_render.instance_count;
    for (uint32_t j = 0; j < n_op; ++j, d += IV_INSTANCE_FLOATS) {
      float tid = mb_inst_tid(d);
      if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
      uint32_t id = (uint32_t)tid;
      NSNumber *key = @(id);
      if (s->bound_images[key] || [path_p_scene_miss_set containsObject:key]) continue;
      IVImage *im = images[key];
      if (!im || im->state != 1) continue;
      [path_p_op_miss_set addObject:key];
    }
  }
  NSArray<NSNumber *> *path_p_scene_miss_ord = path_p_scene_miss_set.allObjects;
  NSArray<NSNumber *> *path_p_op_miss_ord = path_p_op_miss_set.allObjects;

  // --- Path P dry-run ---
  IVSimState sim_p;
  sim_state_init(&sim_p, s, entry_order_ids, entry_order_count);
  uint32_t k_parent = 0;
  BOOL parent_drain_reachable = NO;
  IVPathPOutcome p_out = sim_run_path_p(&sim_p, s->bound_images, &scene_ids, path_p_scene_miss_ord, path_p_op_miss_ord,
                                        batch.ops, allow_op_count, op_prefix_bytes, eff_dmg, (uint32_t)count,
                                        scene_seq, op_seq, cur_frame_idx, max_img, frame.backdrop, &k_parent,
                                        &parent_drain_reachable);

  BOOL use_path_f = NO;
  uint32_t path_p_target_k = k_parent;
  BOOL path_p_is_replaced = (p_out == IV_PATH_P_REPLACED);

  if (p_out == IV_PATH_P_FAILED) {
    use_path_f = YES;
  } else if (p_out == IV_PATH_P_OK) {
    BOOL p_lossless = sim_ops_prefix_lossless(&sim_p.host, batch.ops, k_parent, max_img, frame.backdrop);
    if (p_lossless) {
      // Case 1a: check k_parent == 0 && allow_op_count > 0 guard.
      if (k_parent == 0 && allow_op_count > 0) {
        IVSimState sim_f;
        sim_state_init(&sim_f, s, entry_order_ids, entry_order_count);
        IVPathFResult fres = sim_run_path_f(&sim_f, &scene_ids, batch.ops, allow_op_count, op_prefix_bytes, eff_dmg,
                                            (uint32_t)count, scene_seq, op_seq, dropped_op_seq, max_img,
                                            frame.backdrop);
        if (fres.ok) {
          IVIdList head_ready = {0};
          collect_op_ready_images(&batch.ops[0], max_img, frame.backdrop, &head_ready, NULL, NULL);
          BOOL preserves_head_clean = YES;
          uint32_t p_bound_missing = 0, f_bound_missing = 0;
          for (uint32_t i = 0; i < head_ready.count; ++i) {
            uint32_t id = head_ready.ids[i];
            if (iv_host_image_clean_sent(s->host, id) && !iv_host_sim_has_pixels(&sim_f.host, id))
              preserves_head_clean = NO;
            if (!id_list_has(&entry_live_ids, id)) {
              if (iv_host_sim_has_pixels(&sim_p.host, id)) ++p_bound_missing;
              if (iv_host_sim_has_pixels(&sim_f.host, id)) ++f_bound_missing;
            }
          }
          BOOL strictly_advances = (fres.k_f >= 1U) ||
                                   (preserves_head_clean && f_bound_missing > p_bound_missing) ||
                                   (p_bound_missing == 0 && fres.did_prep_evict);
          BOOL zero_extra_evict = YES;
          for (uint32_t i = 0; i < entry_live_ids.count; ++i) {
            uint32_t id = entry_live_ids.ids[i];
            if (iv_host_sim_has_pixels(&sim_p.host, id) && !iv_host_sim_has_pixels(&sim_f.host, id)) {
              zero_extra_evict = NO;
              break;
            }
          }
          BOOL retransmit = (batch.ops_first_seq <= ivo_g.sent_op_seq);
          if (strictly_advances && (zero_extra_evict || retransmit)) use_path_f = YES;
        }
      }
    } else {
      // Case 1b: Path P encoded k_parent >= 1 missing a ready image.
      if (!parent_drain_reachable) {
        use_path_f = YES;
      } else {
        IVSimState sim_full;
        sim_state_init(&sim_full, s, entry_order_ids, entry_order_count);
        sim_drain_drops(&sim_full);
        uint32_t k_full = 0;
        IVPathPOutcome full_out = sim_run_path_p(&sim_full, s->bound_images, &scene_ids, path_p_scene_miss_ord,
                                                 path_p_op_miss_ord, batch.ops, allow_op_count, op_prefix_bytes,
                                                 eff_dmg, (uint32_t)count, scene_seq, op_seq, cur_frame_idx, max_img,
                                                 frame.backdrop, &k_full, NULL);
        if (full_out != IV_PATH_P_OK ||
            !sim_ops_prefix_lossless(&sim_full.host, batch.ops, k_full, max_img, frame.backdrop)) {
          use_path_f = YES;
        } else {
          uint32_t k_lossless = 0;
          for (uint32_t k = k_parent; k > 0; --k) {
            uint32_t cand = k - 1;
            if (sim_ops_prefix_lossless(&sim_p.host, batch.ops, cand, max_img, frame.backdrop) &&
                iv_host_sim_encode(&sim_p.host, eff_dmg, (uint32_t)count, op_prefix_bytes[cand]) == IV_OK) {
              k_lossless = cand;
              break;
            }
          }
          IVSimState sim_f;
          sim_state_init(&sim_f, s, entry_order_ids, entry_order_count);
          IVPathFResult fres = sim_run_path_f(&sim_f, &scene_ids, batch.ops, allow_op_count, op_prefix_bytes, eff_dmg,
                                              (uint32_t)count, scene_seq, op_seq, dropped_op_seq, max_img,
                                              frame.backdrop);
          BOOL route_f = NO;
          if (fres.ok) {
            BOOL cond_i = YES;
            for (uint32_t i = 0; i < entry_live_ids.count; ++i) {
              uint32_t id = entry_live_ids.ids[i];
              if (iv_host_sim_has_pixels(&sim_full.host, id) && !iv_host_sim_has_pixels(&sim_f.host, id)) {
                cond_i = NO;
                break;
              }
            }
            BOOL cond_ii = NO;
            if (k_lossless == 0 && batch.ops_first_seq <= ivo_g.sent_op_seq) {
              if (fres.k_f >= 1U) {
                cond_ii = YES;
              } else {
                IVIdList head_ready = {0};
                collect_op_ready_images(&batch.ops[0], max_img, frame.backdrop, &head_ready, NULL, NULL);
                BOOL preserves_clean = YES;
                uint32_t f_bound_missing = 0;
                for (uint32_t i = 0; i < head_ready.count; ++i) {
                  uint32_t id = head_ready.ids[i];
                  if (iv_host_image_clean_sent(s->host, id) && !iv_host_sim_has_pixels(&sim_f.host, id))
                    preserves_clean = NO;
                  if (!id_list_has(&entry_live_ids, id) && iv_host_sim_has_pixels(&sim_f.host, id)) ++f_bound_missing;
                }
                if (preserves_clean &&
                    (f_bound_missing >= 1U || (fres.did_prep_evict && sim_f.host.image_count < entry_live_count)))
                  cond_ii = YES;
              }
            }
            if (cond_i || cond_ii) route_f = YES;
          }
          if (route_f) use_path_f = YES;
          else path_p_target_k = k_lossless;
        }
      }
    }
  }

  // --- Execute chosen path ---
  uint32_t order_ids[IV_MAX_UPDATES];
  uint32_t order_count = entry_order_count;
  memcpy(order_ids, entry_order_ids, entry_order_count * sizeof(uint32_t));
  BOOL head_preuploaded = NO;
  uint32_t initial_op_count = 0;
  iv_result bind_rc = IV_OK;

  if (!use_path_f) {
    // Path P commit (shared parent bind_images loop in frozen NSMutableSet enumeration order).
    for (uint32_t i = 0; i < scene_ids.count; ++i) {
      uint32_t id = scene_ids.ids[i];
      if (s->bound_images[@(id)]) {
        s->bound_images[@(id)] = @(scene_seq);
      } else {
        IVImage *im = images[@(id)];
        if (!im || im->state != 1) { bind_rc = IV_INVALID; break; }
      }
    }
    if (!nested) s->committed_scene_seq = scene_seq;
    if (bind_rc == IV_OK) {
      for (uint32_t i = 0; i < allow_op_count; ++i) {
        if (batch.ops[i].kind != IV_OP_LAYER_RENDER || !batch.ops[i].u.layer_render.instance_count) continue;
        const float *d = batch.ops[i].u.layer_render.instances;
        uint32_t n_op = batch.ops[i].u.layer_render.instance_count;
        for (uint32_t j = 0; j < n_op; ++j, d += IV_INSTANCE_FLOATS) {
          float tid = mb_inst_tid(d);
          if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
          uint32_t id = (uint32_t)tid;
          if (s->bound_images[@(id)] && !id_list_has(&scene_ids, id)) s->bound_images[@(id)] = @(op_seq);
        }
      }
      uint32_t sm_count = (uint32_t)path_p_scene_miss_ord.count;
      if (sm_count > 0) {
        uint32_t sm_ids[IV_MAX_UPDATES];
        for (uint32_t i = 0; i < sm_count; ++i) sm_ids[i] = (uint32_t)path_p_scene_miss_ord[i].unsignedIntValue;
        iv_host_res rs;
        iv_host_resources(s->host, &rs);
        while (rs.live_images + sm_count > IV_MAX_UPDATES) {
          bind_rc = evict_image_parent_order(s, cur_frame_idx, order_ids, &order_count);
          if (bind_rc != IV_OK) break;
          iv_host_resources(s->host, &rs);
        }
        if (bind_rc == IV_OK) {
          uint32_t new_phys = host_count_new_phys(s->host, sm_ids, sm_count);
          if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0)
            bind_rc = drain_drops(s, packet, cur_frame_idx, NO, 0, order_ids, &order_count);
        }
        for (uint32_t i = 0; bind_rc == IV_OK && i < sm_count; ++i) {
          bind_rc = host_bind_single_with_rule(s, sm_ids[i], scene_seq, cur_frame_idx, NO, 0, order_ids, &order_count,
                                               packet, NO);
        }
      }
      for (NSNumber *op_num in path_p_op_miss_ord) {
        if (bind_rc != IV_OK) break;
        uint32_t id = (uint32_t)op_num.unsignedIntValue;
        if (s->bound_images[@(id)]) continue;
        IVImage *im = images[@(id)];
        if (!im || im->state != 1) continue;
        iv_host_res rs;
        iv_host_resources(s->host, &rs);
        if (rs.live_images >= IV_MAX_UPDATES) {
          iv_result ev_rc = evict_image_parent_order(s, cur_frame_idx, order_ids, &order_count);
          if (ev_rc != IV_OK) {
            if (ev_rc != IV_LIMIT) bind_rc = ev_rc;
            break;
          }
        }
        iv_host_resources(s->host, &rs);
        unsigned need_phys = iv_host_image_has_tombstone(s->host, id) ? 0U : 1U;
        if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
          iv_result dr_rc = drain_drops(s, packet, cur_frame_idx, NO, 0, order_ids, &order_count);
          if (dr_rc != IV_OK) {
            bind_rc = dr_rc;
            break;
          }
        }
        iv_result op_rc = host_bind_single_with_rule(s, id, op_seq, cur_frame_idx, NO, 0, order_ids, &order_count,
                                                     packet, YES);
        if (op_rc != IV_OK && op_rc != IV_LIMIT) {
          bind_rc = op_rc;
          break;
        }
      }
    }
    initial_op_count = path_p_is_replaced ? 1U : path_p_target_k;
  } else {
    // Path F commit: L2 Scene First.
    for (uint32_t i = 0; i < allow_op_count; ++i) {
      if (batch.ops[i].kind != IV_OP_LAYER_RENDER || !batch.ops[i].u.layer_render.instance_count) continue;
      uint64_t stamp = (i == 0) ? op_seq : dropped_op_seq;
      const float *d = batch.ops[i].u.layer_render.instances;
      uint32_t n_op = batch.ops[i].u.layer_render.instance_count;
      for (uint32_t j = 0; j < n_op; ++j, d += IV_INSTANCE_FLOATS) {
        float tid = mb_inst_tid(d);
        if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
        NSNumber *key = @((uint32_t)tid);
        NSNumber *cur = s->bound_images[key];
        if (cur && cur.unsignedLongLongValue < stamp) s->bound_images[key] = @(stamp);
      }
    }
    bind_rc = host_bind_scene_l2(s, &scene_ids, scene_seq, cur_frame_idx, packet);
    if (!nested) s->committed_scene_seq = scene_seq;

    // L3: Zero-callback lossless op-prefix bind + largest-first pre-upload + V_joint prep-eviction.
    uint32_t bound_prefix = 0;
    if (bind_rc == IV_OK) {
      for (uint32_t i = 0; i < allow_op_count; ++i) {
        IVIdList all_ready = {0};
        collect_op_ready_images(&batch.ops[i], max_img, frame.backdrop, &all_ready, NULL, NULL);
        if (all_ready.overflow) break;
        IVIdList re_pin = {0};
        IVIdList need = {0};
        for (uint32_t k = 0; k < all_ready.count; ++k) {
          uint32_t id = all_ready.ids[k];
          NSNumber *cur = s->bound_images[@(id)];
          if (cur) {
            if (cur.unsignedLongLongValue < op_seq) id_list_add(&re_pin, id);
          } else {
            id_list_add(&need, id);
          }
        }
        // Snapshot current host state for exact L3 decision.
        uint32_t cur_order[IV_MAX_UPDATES];
        uint32_t cur_cnt = 0;
        for (NSNumber *key in s->bound_images)
          if (cur_cnt < IV_MAX_UPDATES) cur_order[cur_cnt++] = (uint32_t)key.intValue;
        IVSimState st_now;
        sim_state_init(&st_now, s, cur_order, cur_cnt);
        uint32_t victims[IV_MAX_UPDATES];
        uint32_t vcount = sim_build_ordered_victims(&st_now, op_seq, &re_pin, victims);
        IVSimState trial;
        uint32_t v_joint = 0;
        BOOL drained = NO;
        BOOL fits_ok = sim_l3_try_bind_set(&st_now, need.ids, need.count, victims, vcount, op_seq, &trial, &v_joint,
                                           &drained);
        size_t probe_bytes = (i == 0) ? 0U : op_prefix_bytes[i + 1];
        if (fits_ok && iv_host_sim_encode(&trial.host, eff_dmg, (uint32_t)count, probe_bytes) == IV_OK) {
          for (uint32_t v = 0; v < v_joint && bind_rc == IV_OK; ++v) bind_rc = unbind_image(s, @(victims[v]));
          if (bind_rc == IV_OK && drained) {
            iv_host_res rs;
            iv_host_resources(s->host, &rs);
            if (rs.tombstones > 0) bind_rc = drain_drops(s, packet, cur_frame_idx, YES, op_seq, NULL, NULL);
          }
          for (uint32_t k = 0; k < re_pin.count; ++k) s->bound_images[@(re_pin.ids[k])] = @(op_seq);
          for (uint32_t k = 0; bind_rc == IV_OK && k < need.count; ++k) {
            bind_rc = host_bind_single_with_rule(s, need.ids[k], op_seq, cur_frame_idx, YES, op_seq, NULL, NULL,
                                                 packet, NO);
          }
          if (bind_rc != IV_OK) break;
          bound_prefix = i + 1;
          continue;
        }
        if (i == 0 && fits_ok) {
          uint32_t sorted_need[IV_MAX_UPDATES];
          memcpy(sorted_need, need.ids, need.count * sizeof(uint32_t));
          sort_ids_desc_bytes_asc_id(sorted_need, need.count);
          uint32_t accepted[IV_MAX_UPDATES];
          uint32_t acc_count = 0;
          uint32_t best_evict = 0;
          BOOL best_drain = NO;
          for (uint32_t k = 0; k < need.count; ++k) {
            accepted[acc_count] = sorted_need[k];
            IVSimState cand;
            uint32_t ce = 0;
            BOOL cd = NO;
            if (sim_l3_try_bind_set(&st_now, accepted, acc_count + 1U, victims, vcount, op_seq, &cand, &ce, &cd) &&
                iv_host_sim_encode(&cand.host, eff_dmg, (uint32_t)count, 0U) == IV_OK) {
              best_evict = ce;
              best_drain = cd;
              ++acc_count;
            }
          }
          if (acc_count > 0) {
            for (uint32_t v = 0; v < best_evict && bind_rc == IV_OK; ++v) bind_rc = unbind_image(s, @(victims[v]));
            if (bind_rc == IV_OK && best_drain) {
              iv_host_res rs;
              iv_host_resources(s->host, &rs);
              if (rs.tombstones > 0) bind_rc = drain_drops(s, packet, cur_frame_idx, YES, op_seq, NULL, NULL);
            }
            for (uint32_t k = 0; k < re_pin.count; ++k) s->bound_images[@(re_pin.ids[k])] = @(op_seq);
            for (uint32_t k = 0; bind_rc == IV_OK && k < acc_count; ++k) {
              bind_rc = host_bind_single_with_rule(s, accepted[k], op_seq, cur_frame_idx, YES, op_seq, NULL, NULL,
                                                   packet, NO);
            }
            head_preuploaded = YES;
            break;
          }
          if (v_joint > 0) {
            IVSimState prep = st_now;
            uint32_t best_m = 0;
            for (uint32_t m = 1; m <= v_joint; ++m) {
              int idx = sim_find(&prep, victims[m - 1]);
              if (idx < 0 || sim_unbind_at(&prep, (uint32_t)idx) != IV_OK) break;
              if (iv_host_sim_encode_delta(&prep.host, eff_dmg, (uint32_t)count, 0U) == IV_OK) best_m = m;
            }
            if (best_m > 0) {
              for (uint32_t v = 0; v < best_m && bind_rc == IV_OK; ++v) bind_rc = unbind_image(s, @(victims[v]));
              for (uint32_t k = 0; k < re_pin.count; ++k) s->bound_images[@(re_pin.ids[k])] = @(op_seq);
              head_preuploaded = YES;
              break;
            }
          }
        }
        break;
      }
      if (bound_prefix == 0 && !head_preuploaded) {
        demote_op_seq_unreferenced(s, NULL, 0, max_img, frame.backdrop, op_seq, dropped_op_seq);
      }
    }
    initial_op_count = bound_prefix;
  }

  if (bind_rc != IV_OK) {
    result = bind_rc;
    ivo_fill_end(&batch);
    free(storage);
    if (nested) {
      uint32_t newly[IV_MAX_UPDATES];
      uint32_t newly_cnt = 0;
      record_nested_newly_bound(s, &entry_live_ids, newly, &newly_cnt);
      for (uint32_t i = 0; i < newly_cnt; ++i) unbind_image(s, @(newly[i]));
      for (uint32_t i = 0; i < entry_order_count; ++i)
        if (s->bound_images[@(entry_order_ids[i])]) s->bound_images[@(entry_order_ids[i])] = @(entry_order_ages[i]);
      frame.instance_count = saved_inst_count;
      memcpy(frame.clear, saved_clear, sizeof(saved_clear));
      frame.damage_count = saved_damage_count;
    } else {
      invalidate_present_baseline(s);
      if (track_l0) add_tick_retry_wid(s->wid);
    }
    --s->present_depth;
    diagnose(s, IV_DIAG_IMAGE_FAILED, result, 0);
    return;
  }

  // Real-host verification of executable op prefix: never emit a LAYER_RENDER with a missing ready image.
  // Preserve v29 Case 2 synchronous REPLACED when real host confirms both delta and FULL exceed IV_MAX_BYTES.
  BOOL force_sync_replace = NO;
  if (sink.abi_version >= IV_WIRE_V2 && initial_op_count > 0) {
    uint32_t verified = 0;
    for (uint32_t i = 0; i < initial_op_count; ++i) {
      BOOL ok = YES;
      if (batch.ops[i].kind == IV_OP_LAYER_RENDER && batch.ops[i].u.layer_render.instance_count) {
        const float *d = batch.ops[i].u.layer_render.instances;
        uint32_t n_op = batch.ops[i].u.layer_render.instance_count;
        for (uint32_t j = 0; j < n_op; ++j, d += IV_INSTANCE_FLOATS) {
          float tid = mb_inst_tid(d);
          if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
          uint32_t id = (uint32_t)tid;
          IVImage *im = images[@(id)];
          if (!im || im->state != 1) continue;
          if (!iv_host_image_has_pixels(s->host, id)) {
            ok = NO;
            break;
          }
        }
      }
      if (!ok) break;
      verified = i + 1;
    }
    if (verified < initial_op_count) {
      BOOL clear_ok = YES;
      for (int ci = 0; ci < 4; ++ci)
        if (!isfinite(frame.clear[ci]) || frame.clear[ci] < 0.0f || frame.clear[ci] > 1.0f) clear_ok = NO;
      if (clear_ok && !use_path_f && path_p_is_replaced && verified == 0 &&
          ivo_can_replace_head(frame.damage_count, (uint32_t)frame.instance_count)) {
        iv_host_sim real_sim;
        iv_host_sim_init(&real_sim, s->host, s->extra_unbinds_since_submit);
        if (iv_host_sim_encode(&real_sim, frame.damage_count, (uint32_t)frame.instance_count, op_prefix_bytes[1]) ==
            IV_LIMIT) {
          force_sync_replace = YES;
        }
      }
      if (!force_sync_replace) {
        initial_op_count = verified;
        demote_op_seq_unreferenced(s, initial_op_count ? batch.ops : NULL, initial_op_count, max_img, frame.backdrop,
                                   op_seq, dropped_op_seq);
      }
    }
  }

  // Take ownership of frame.ops (Step 1 clears these 5 fields on exit).
  if (sink.abi_version >= IV_WIRE_V2) {
    frame.op_count = initial_op_count;
    frame.ops_first_seq = initial_op_count ? batch.ops_first_seq : 0;
    frame.ops = initial_op_count ? batch.ops : NULL;
    frame.ops_bytes = 0;
    frame.ops_wire = NULL;
  } else {
    frame.op_count = 0;
    frame.ops_first_seq = 0;
    frame.ops = NULL;
    frame.ops_bytes = 0;
    frame.ops_wire = NULL;
  }

  uint64_t saved_stream_gen = ivo_g.stream_gen;
  size_t floats = (size_t)count * IV_INSTANCE_FLOATS;
  BOOL retrying = NO;
  BOOL replaced_continuation = NO;
  BOOL replaced_fallback_raw = NO;

  // --- L4 Encode Retry Loop ---
  for (;;) {
    if (force_sync_replace) {
      force_sync_replace = NO;
      result = IV_LIMIT;
    } else {
      if (frame.origin_x || frame.origin_y)
        result = iv_layout_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
      else
        result = iv_host_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
    }
    if (retrying && result == IV_STALE) {
      result = IV_LIMIT;
      break;
    }
    if (result != IV_LIMIT) break;

    if (frame.op_count > 1U) {
      frame.op_count /= 2U;
      demote_op_seq_unreferenced(s, batch.ops, frame.op_count, max_img, frame.backdrop, op_seq, dropped_op_seq);
      retrying = YES;
      continue;
    }
    if (frame.op_count == 1U) {
      if (ivo_can_replace_head(frame.damage_count, (uint32_t)frame.instance_count)) {
        saved_stream_gen = ivo_g.stream_gen;
        int shrink = ivo_shrink(&batch, 1U, frame.damage_count, (uint32_t)frame.instance_count);
        if (shrink == IVO_SHRINK_REPLACED) {
          retrying = YES;
          if (drawing != s || !iv_host_is_drawing(s->host)) {
            result = IV_LIMIT;
            break;
          }
          if (saved_stream_gen != ivo_g.stream_gen) {
            frame.op_count = 0;
            frame.ops_first_seq = 0;
            frame.ops = NULL;
            ivo_mark_owed(s->wid);
          }
          iv_result rebind_rc = host_bind_scene_l2(s, &scene_ids, scene_seq, cur_frame_idx, packet);
          if (rebind_rc != IV_OK) {
            result = rebind_rc;
            break;
          }
          // Refresh order_ids from current s->bound_images for parent-first continuation.
          order_count = 0;
          for (NSNumber *key in s->bound_images)
            if (order_count < IV_MAX_UPDATES) order_ids[order_count++] = (uint32_t)key.intValue;
          replaced_continuation = YES;
          replaced_fallback_raw = NO;
          continue;
        }
      }
      if (!use_path_f || replaced_continuation) {
        frame.op_count = 0;
        frame.ops_first_seq = 0;
        frame.ops = NULL;
        retrying = YES;
        continue;
      }
      // Path F (or replaced continuation) at op_count == 1: only evict < op_seq if sim confirms 1-op fits.
      uint32_t cur_order[IV_MAX_UPDATES];
      uint32_t cur_cnt = 0;
      for (NSNumber *key in s->bound_images)
        if (cur_cnt < IV_MAX_UPDATES) cur_order[cur_cnt++] = (uint32_t)key.intValue;
      IVSimState try1;
      sim_state_init(&try1, s, cur_order, cur_cnt);
      size_t one_op_bytes = frame.ops ? ivo_op_wire_size(&frame.ops[0]) : 0U;
      BOOL can_fit1 = NO;
      while (sim_evict_below(&try1, op_seq) == IV_OK) {
        if (iv_host_sim_encode(&try1.host, frame.damage_count, (uint32_t)frame.instance_count, one_op_bytes) == IV_OK) {
          can_fit1 = YES;
          break;
        }
      }
      if (can_fit1) {
        iv_result ev = evict_image_below(s, op_seq);
        if (ev == IV_OK) {
          retrying = YES;
          continue;
        }
      }
      frame.op_count = 0;
      frame.ops_first_seq = 0;
      frame.ops = NULL;
      demote_op_seq_unreferenced(s, NULL, 0, max_img, frame.backdrop, op_seq, dropped_op_seq);
      retrying = YES;
      continue;
    }

    // frame.op_count == 0 (NO_OPS).
    retrying = YES;
    iv_result eviction;
    if ((!use_path_f && !replaced_continuation) || (replaced_continuation && !replaced_fallback_raw)) {
      eviction = evict_image_parent_order(s, cur_frame_idx, order_ids, &order_count);
      if (eviction == IV_LIMIT && replaced_continuation) {
        replaced_fallback_raw = YES;
        demote_op_seq_unreferenced(s, NULL, 0, max_img, frame.backdrop, op_seq, dropped_op_seq);
        eviction = evict_image_no_ops(s, scene_seq);
      }
    } else {
      eviction = evict_image_no_ops(s, scene_seq);
    }
    if (eviction == IV_LIMIT) break;
    if (eviction != IV_OK) {
      diagnose(s, IV_DIAG_IMAGE_FAILED, eviction, 0);
      break;
    }
  }

  // --- Post Step 1: clear 5 op fields after taking ownership, free storage ---
  uint32_t sent_ops = frame.op_count;
  frame.ops = NULL;
  frame.op_count = 0;
  frame.ops_first_seq = 0;
  frame.ops_bytes = 0;
  frame.ops_wire = NULL;
  free(storage);

  if (result != IV_OK) {
    // --- Post Step 3: failure + nested rollback ---
    ivo_fill_end(&batch);
    if (nested) {
      uint32_t newly[IV_MAX_UPDATES];
      uint32_t newly_cnt = 0;
      record_nested_newly_bound(s, &entry_live_ids, newly, &newly_cnt);
      for (uint32_t i = 0; i < newly_cnt; ++i) unbind_image(s, @(newly[i]));
      for (uint32_t i = 0; i < entry_order_count; ++i)
        if (s->bound_images[@(entry_order_ids[i])]) s->bound_images[@(entry_order_ids[i])] = @(entry_order_ages[i]);
      frame.instance_count = saved_inst_count;
      memcpy(frame.clear, saved_clear, sizeof(saved_clear));
      frame.damage_count = saved_damage_count;
    } else {
      invalidate_present_baseline(s);
      if (track_l0) add_tick_retry_wid(s->wid);
    }
    --s->present_depth;
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }

  // --- Post Step 2: success ---
  if (nested) s->committed_scene_seq = scene_seq;
  s->extra_unbinds_since_submit = 0;
  int had_force = s->force_present;
  s->force_present = 0;
  drawing = nil;
  iv_remote_slots_assign(&s->frames, &lease, frame.ticket);
  if (!sink.packet(sink.context, &lease, packet, length)) {
    s->force_present = s->force_present || had_force;
    invalidate_present_baseline(s);
    ivo_fill_end(&batch);
    iv_remote_retire(&lease, IV_CANCELED);
    result = IV_NO_SPACE;
    if (track_l0) add_tick_retry_wid(s->wid);
    --s->present_depth;
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }
  s->has_submitted = 1;
  if (!nested) s->need_full = 0;
  memcpy(s->last_clear, frame.clear, sizeof(s->last_clear));
  s->last_backdrop = frame.backdrop;
  s->last_instance_count = (uint32_t)count;
  s->last_op_seq = ivo_g.next_op_seq;
  s->last_stream_gen = ivo_g.stream_gen;
  if (remote_frame_trace_on())
    fprintf(stderr, "invar.trace submitted wid=%d slot=%u serial=%llu epoch=%llu inst=%u now=%.3f\n", s->wid,
            lease.slot, (unsigned long long)lease.serial, (unsigned long long)lease.epoch, frame.instance_count,
            CACurrentMediaTime() * 1000.0);
  s->atlas_retry = NO;
  if (saved_stream_gen == ivo_g.stream_gen) {
    ivo_sent(&batch, sent_ops, s->wid);
    if (track_l0) {
      if (ivo_g.sent_op_seq > entry_prev_sent) tick_progress = YES;
      if (s->head_max_clean_stream_gen != entry_stream_gen ||
          s->head_max_clean_frame_gen != entry_frame_gen ||
          s->head_max_clean_seq != entry_head_seq) {
        s->head_max_clean_stream_gen = entry_stream_gen;
        s->head_max_clean_frame_gen = entry_frame_gen;
        s->head_max_clean_seq = entry_head_seq;
        s->head_max_clean_deps = 0;
      }
      uint32_t post_clean = 0;
      for (uint32_t i = 0; i < entry_head_ready_ids.count; ++i)
        if (iv_host_image_clean_sent(s->host, entry_head_ready_ids.ids[i])) ++post_clean;
      if (post_clean > s->head_max_clean_deps) {
        s->head_max_clean_deps = post_clean;
        tick_progress = YES;
      }
      if ((size_t)sent_ops < ivo_g.unacked_ops.count) add_tick_retry_wid(s->wid);
    }
  } else {
    ivo_fill_end(&batch);
    ivo_mark_owed(s->wid);
    if (track_l0) add_tick_retry_wid(s->wid);
  }
  // --- Post Step 4 ---
  --s->present_depth;
}

// The atlas is process-wide. A different surface's cached images may
// have blocked this upload before the requesting surface even presented.
static void recover_atlas(IVSurface *s) {
  // Step 1: evict all unused images (age < committed_scene_seq - 1) across surfaces.
  BOOL evicted = NO;
  for (IVSurface *other in surfaces.allValues) {
    uint64_t cut = other->committed_scene_seq > 1 ? other->committed_scene_seq - 1 : 0;
    for (NSNumber *key in other->bound_images.allKeys) {
      if (other->bound_images[key].unsignedLongLongValue >= cut) continue;
      iv_result rc = unbind_image(other, key);
      if (rc == IV_OK) evicted = YES;
      else diagnose(other, IV_DIAG_IMAGE_FAILED, rc, 0);
    }
  }
  if (evicted) {
    s->atlas_retry = YES;
    schedule(s);
    return;
  }
  // Step 2: allow one reset retry even without an eviction.
  if (!s->atlas_retry) {
    s->atlas_retry = YES;
    schedule(s);
    return;
  }
  // Step 3: post-reset op-only yield, one image at a time on surfaces blocking the atlas.
  for (IVSurface *other in surfaces.allValues) {
    if (!other->host || !iv_host_atlas_blocked(other->host)) continue;
    while (iv_host_atlas_blocked(other->host)) {
      iv_result rc = evict_image_below(other, other->committed_scene_seq);
      if (rc == IV_OK) evicted = YES;
      else {
        if (rc != IV_LIMIT) diagnose(other, IV_DIAG_IMAGE_FAILED, rc, 0);
        break;
      }
    }
  }
  if (evicted) schedule(s);
  else diagnose(s, IV_DIAG_ENCODE_FAILED, IV_LIMIT, 0);
}

iv_result iv_remote_tick(double ms) {
  if (ticking || current) return IV_NO_SPACE;
  if (!surfaces || !isfinite(ms)) return IV_INVALID;
  ivo_tick();
  ticking = YES;
  scheduled_in_tick = NO;
  scheduled_external = NO;
  tick_attempted = NO;
  tick_progress = NO;
  tick_head_unresidable = NO;
  tick_retry_count = 0;
  tick_head_stream_gen = ivo_g.stream_gen;
  tick_head_seq = ivo_g.unacked_ops.count > 0 ? ivo_g.unacked_ops.items[0].seq : 0;
  tick_prev_sent_op_seq = ivo_g.sent_op_seq;
  iv_result rc = IV_OK;
  for (IVSurface *s in surfaces.allValues) @autoreleasepool {
    if (!s->host || !s->pending || s->paused) continue;
    unsigned slot = available(s, ms);
    if (slot == IV_SLOTS) {
      if (remote_frame_trace_on())
        fprintf(stderr, "invar.trace defer wid=%d reason=slot_busy ms=%.3f\n", s->wid, ms);
      continue;
    }
    mb_text_window(&s->text_refusals);
    result = iv_host_begin(s->host, slot, &s->target_bounds, &frame);
    if (result == IV_OK) {
      if (remote_frame_trace_on())
        fprintf(stderr, "invar.trace tick wid=%d slot=%u ms=%.3f now=%.3f\n", s->wid, slot, ms,
                CACurrentMediaTime() * 1000.0);
      current = drawing = s;
      s->full = s->dirty_told = s->pending = 0;
      frame_lost = mb_render_atlas_lost_bumps();
      frame_text_gen = mb_text_generation_now();
      last_frame_atlas_gen = frame.atlas_generation;
      last_frame_lost = frame_lost;
      last_frame_text_gen = frame_text_gen;
      ivr_frame(s->wid, s->layout_w, s->layout_h, frame.scale, ms);
      s->painted = YES;
      iv_remote_abort(s->wid);
      current = nil;
      mb_text_window(NULL);
      if (s->host && mb_render_atlas_lost_bumps() != frame_lost) {
        invalidate_present_baseline(s);
        result = IV_LIMIT;
        recover_atlas(s);
      }
    } else {
      mb_text_window(NULL);
    }
    if (result != IV_OK) rc = result;
  }

  // End-of-tick L0 settlement (drawing == NULL, current == NULL).
  BOOL need_reset = NO;
  double reset_at = 0.0;
  if (tick_head_unresidable && ivo_g.stream_gen == tick_head_stream_gen &&
      ivo_g.unacked_ops.count > 0 && ivo_g.unacked_ops.items[0].seq == tick_head_seq) {
    bool req = false;
    double sat = 0.0;
    if (ivo_settle_head_to_drop(tick_head_stream_gen, tick_head_seq, &req, &sat)) {
      for (int i = 0; i < tick_retry_count; ++i) {
        ivo_mark_owed(tick_retry_wids[i]);
        schedule(surfaces[@(tick_retry_wids[i])]);
      }
      if (req) { need_reset = YES; reset_at = sat; }
    }
  } else if (tick_attempted) {
    if (tick_progress || ivo_g.sent_op_seq > tick_prev_sent_op_seq) {
      ivo_g.head_stall_seq = 0;
      ivo_g.head_stall_ticks = 0;
    } else if (ivo_g.stream_gen == tick_head_stream_gen && ivo_g.unacked_ops.count > 0 &&
               ivo_g.unacked_ops.items[0].seq == tick_head_seq) {
      if (ivo_g.head_stall_seq != tick_head_seq) {
        ivo_g.head_stall_seq = tick_head_seq;
        ivo_g.head_stall_ticks = 1;
      } else {
        ++ivo_g.head_stall_ticks;
      }
      for (int i = 0; i < tick_retry_count; ++i) ivo_mark_owed(tick_retry_wids[i]);
      if (ivo_g.head_stall_ticks >= 4U) {
        bool req = false;
        double sat = 0.0;
        if (ivo_settle_head_to_drop(tick_head_stream_gen, tick_head_seq, &req, &sat)) {
          for (int i = 0; i < tick_retry_count; ++i) {
            ivo_mark_owed(tick_retry_wids[i]);
            schedule(surfaces[@(tick_retry_wids[i])]);
          }
          if (req) { need_reset = YES; reset_at = sat; }
        }
      }
    }
  }

  ticking = NO;
  if (need_reset) ivo_request_reset(reset_at);
  return rc;
}

static NSWindow *mb_bw_host_window(int32_t wid) {
  NSView *v = (__bridge NSView *)iv_remote_view(wid);
  return v ? v.window : nil;
}
#define MB_BW_CLASS_PREFIX MBRemote
#include "../../host/native/apple_backdrop_warp.h"
