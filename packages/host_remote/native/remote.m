#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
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
  int wid, clear, focused, pending, full;
  BOOL paused;
  iv_host *host;
  double layout_w, layout_h;
  iv_bounds target_bounds;
  iv_remote_slot_state frames;
  double ax_last_query_ms;
  NSMutableDictionary<NSNumber *, NSNumber *> *bound_images;
  uint64_t image_frame_seq;
  unsigned image_drops;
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
static double event_ms = -1;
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
static void wake_now(void) { wake(NULL); }
void *ivr_wake_ptr(void) { return wake_now; }
void ivr_wake_after(double ms) {
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, (int64_t)(fmin(fmax(ms, 0), 86400000) * NSEC_PER_MSEC)),
                 dispatch_get_main_queue(), ^{ ivr_request_all(); });
}

static int host_surface_state(int wid) {
  IVSurface *s = surfaces[@(wid)];
  if (!s || !s->host) return IVO_SURFACE_NONE;
  return s->paused ? IVO_SURFACE_PAUSED : IVO_SURFACE_ACTIVE;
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
  ivo_configure(valid.sink.abi_version, IV_SHADER_LANG_MSL, valid.caps, valid.gpu3d_caps, valid.live_bytes,
                epoch_changed);
  last_frame_lost = mb_render_atlas_lost_bumps();
  last_frame_text_gen = mb_text_generation_now();
  last_frame_atlas_gen = (uint32_t)(last_frame_text_gen + last_frame_lost);
  scheduled_in_tick = scheduled_external = NO;
  iv_mac_frame_callback(wake, NULL);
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
  surfaces[@(wid)] = s;
  schedule(s);
  return wid;
}

void ivr_detach(int id) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return;
  if (drawing == s) drawing = nil;
  if (s->focused) modifiers = 0;
  ivo_surface_detached(id);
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
  BOOL owed = ivo_owed(id) ? YES : NO;
  if (s->pending || s->frames.wanted || s->frames.due || owed) schedule(s);
  if (owed) ivo_resume_owed();
}

void iv_remote_invalidate(int id) { schedule(surfaces[@(id)]); }

uint64_t iv_remote_request(int id) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return 0;
  uint64_t ticket = iv_host_request(s->host);
  iv_remote_slots_request(&s->frames, ticket);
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
  if (ticket) iv_host_cancel(s->host, ticket);
}
void iv_remote_retire(const iv_gpu_lease *l, int outcome) {
  if (!l) return;
  IVSurface *s = surfaces[@(l->surface)];
  int was_full;
  if (!s || !iv_remote_slots_retire(&s->frames, l, &outcome, &was_full)) return;
  iv_host_retire(s->host, l, outcome);
  if (outcome == IV_CANCELED || (s->pending && (was_full || (!scheduled_in_tick && !scheduled_external)))) schedule(s);
}
void iv_remote_abort(int id) {
  if (drawing && drawing->wid == id) {
    iv_host_abort(drawing->host);
    drawing = nil;
  }
}

void ivr_dirty(double x, double y, double w, double h) {
  if (drawing) iv_remote_dirty_rect(&frame, &drawing->full, x, y, w, h);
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

int ivr_gpu3d_pass_run(int wid, int target_layer_id, int phys_w, int phys_h, int flags,
                       const uint8_t *pass_bytes, int pass_len) {
  return ivo_gpu3d_pass_run(wid, target_layer_id, phys_w, phys_h, flags, pass_bytes, pass_len);
}
void ivr_gpu3d_reset(int wid) { ivo_gpu3d_reset(wid); }

void ivr_present(const float *data, int count, double r, double g, double b) {
  IVSurface *s = drawing;
  if (!s || s != current) return;
  static uint8_t packet[IV_MAX_BYTES];
  size_t length;
  iv_gpu_lease lease;
  float *storage = NULL;
  result = expand_rows(&data, &count, &storage);
  if (result != IV_OK) {
    free(storage);
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }
  frame.instance_count = count;
  BOOL lost = mb_render_atlas_lost_bumps() != frame_lost;
  ivo_present_batch batch;
  ivo_fill(&batch);
  NSSet<NSNumber *> *op_missing = nil;
  NSSet *missing = pin_images_with_ops(s, data, count, !lost, batch.ops, batch.op_count, &op_missing);
  if (lost) {
    ivo_fill_end(&batch);
    free(storage);
    result = IV_LIMIT;
    return;
  }
  result = bind_images(s, missing, op_missing, packet);
  if (result != IV_OK) {
    ivo_fill_end(&batch);
    free(storage);
    diagnose(s, IV_DIAG_IMAGE_FAILED, result, 0);
    return;
  }
  if (!s->clear) {
    frame.clear[0] = r;
    frame.clear[1] = g;
    frame.clear[2] = b;
    frame.clear[3] = 1;
  }
  if (ivo_owed(s->wid)) {
    frame.damage_count = 0;
  }
  if (sink.abi_version >= IV_WIRE_V2) {
    frame.op_count = batch.op_count;
    frame.ops_first_seq = batch.op_count ? batch.ops_first_seq : 0;
    frame.ops = batch.op_count ? batch.ops : NULL;
    frame.ops_bytes = 0;
    frame.ops_wire = NULL;
  }
  size_t floats = (size_t)count * IV_INSTANCE_FLOATS;
  // Resource admission cannot account for the instance payload yet.
  BOOL retrying = NO;
  do {
    if (frame.origin_x || frame.origin_y)
      result = iv_layout_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
    else
      result = iv_host_encode(s->host, &frame, data, floats, packet, sizeof(packet), &length, &lease);
    // A refused upload can close the underlying frame on the first call.
    if (retrying && result == IV_STALE) {
      result = IV_LIMIT;
      break;
    }
    if (result != IV_LIMIT) break;
    int shrink = ivo_shrink(&batch, frame.op_count, frame.damage_count, (uint32_t)frame.instance_count);
    if (shrink == IVO_SHRINK_REPLACED) {
      retrying = YES;
      continue;
    }
    if (shrink == IVO_SHRINK_HALVE) {
      frame.op_count /= 2;
      if (!frame.op_count) {
        frame.ops_first_seq = 0;
        frame.ops = NULL;
      }
      retrying = YES;
      continue;
    }
    retrying = YES;
    iv_result eviction = evict_image(s);
    if (eviction == IV_LIMIT) break;
    if (eviction != IV_OK) {
      diagnose(s, IV_DIAG_IMAGE_FAILED, eviction, 0);
      break;
    }
  } while (1);
  uint32_t sent_ops = frame.op_count;
  frame.ops = NULL;
  frame.op_count = 0;
  frame.ops_first_seq = 0;
  free(storage);
  if (result != IV_OK) {
    ivo_fill_end(&batch);
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }
  s->image_drops = 0;
  drawing = nil;
  iv_remote_slots_assign(&s->frames, &lease, frame.ticket);
  if (!sink.packet(sink.context, &lease, packet, length)) {
    ivo_fill_end(&batch);
    iv_remote_retire(&lease, IV_CANCELED);
    result = IV_NO_SPACE;
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
  } else {
    s->atlas_retry = NO;
    ivo_sent(&batch, sent_ops, s->wid);
  }
}

// The atlas is process-wide. A different surface's cached images may
// have blocked this upload before the requesting surface even presented.
static void recover_atlas(IVSurface *s) {
  BOOL evicted = NO;
  for (IVSurface *other in surfaces.allValues) {
    for (NSNumber *key in other->bound_images.allKeys) {
      if (other->bound_images[key].unsignedLongLongValue >= other->image_frame_seq) continue;
      iv_result rc = unbind_image(other, key);
      if (rc == IV_OK) evicted = YES;
      else diagnose(other, IV_DIAG_IMAGE_FAILED, rc, 0);
    }
  }
  // Allow one reset even without an eviction. A second refusal without
  // progress means the working set itself exceeds the replay budget.
  if (evicted || !s->atlas_retry) {
    s->atlas_retry = YES;
    schedule(s);
  } else diagnose(s, IV_DIAG_ENCODE_FAILED, IV_LIMIT, 0);
}

iv_result iv_remote_tick(double ms) {
  if (ticking || current) return IV_NO_SPACE;
  if (!surfaces || !isfinite(ms)) return IV_INVALID;
  ivo_tick();
  ticking = YES;
  scheduled_in_tick = NO;
  scheduled_external = NO;
  iv_result rc = IV_OK;
  for (IVSurface *s in surfaces.allValues) @autoreleasepool {
    if (!s->host || !s->pending || s->paused) continue;
    unsigned slot = available(s, ms);
    if (slot == IV_SLOTS) continue;
    result = iv_host_begin(s->host, slot, &s->target_bounds, &frame);
    if (result == IV_OK) {
      current = drawing = s;
      s->full = s->pending = 0;
      frame_lost = mb_render_atlas_lost_bumps();
      frame_text_gen = mb_text_generation_now();
      last_frame_atlas_gen = frame.atlas_generation;
      last_frame_lost = frame_lost;
      last_frame_text_gen = frame_text_gen;
      ivr_frame(s->wid, s->layout_w, s->layout_h, frame.scale, ms);
      iv_remote_abort(s->wid);
      current = nil;
      if (s->host && mb_render_atlas_lost_bumps() != frame_lost) {
        result = IV_LIMIT;
        recover_atlas(s);
      }
    }
    if (result != IV_OK) rc = result;
  }
  ticking = NO;
  return rc;
}

static NSWindow *mb_bw_host_window(int32_t wid) {
  NSView *v = (__bridge NSView *)iv_remote_view(wid);
  return v ? v.window : nil;
}
#define MB_BW_CLASS_PREFIX MBRemote
#include "../../host/native/apple_backdrop_warp.h"
