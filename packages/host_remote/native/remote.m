#import <AppKit/AppKit.h>
#import <ImageIO/ImageIO.h>
#include "iv_remote.h"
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

#include "../../host/native/gpu3d_exec.h"

_Static_assert(IV_G3D_CAP_SUPPORTED == MB_GPU3D_CAP_SUPPORTED &&
               IV_G3D_CAP_MSAA_4X == MB_GPU3D_CAP_MSAA_4X &&
               IV_G3D_CAP_FLOAT_TARGETS == MB_GPU3D_CAP_FLOAT_TARGETS &&
               IV_G3D_CAP_FLOAT_MSAA == MB_GPU3D_CAP_FLOAT_MSAA &&
               IV_G3D_CAP_DEPTH_SAMPLE == MB_GPU3D_CAP_DEPTH_SAMPLE &&
               IV_G3D_CAP_DEPTH_RESOLVE_4X == MB_GPU3D_CAP_DEPTH_RESOLVE_4X &&
               IV_G3D_CAP_BGRA8_TARGETS == MB_GPU3D_CAP_BGRA8_TARGETS,
               "wire 3D cap bits must match gpu3d_exec.h");
_Static_assert(IV_G3D_TARGET_FLOAT16 == MB_GPU3D_TARGET_FLOAT16 &&
               IV_G3D_TARGET_DEPTH == MB_GPU3D_TARGET_DEPTH &&
               IV_G3D_TARGET_MSAA_4X == MB_GPU3D_TARGET_MSAA_4X &&
               IV_G3D_TARGET_MIPMAPS == MB_GPU3D_TARGET_MIPMAPS,
               "wire 3D target flag bits must match gpu3d_exec.h");

enum {
  MaxScanoutFrames = 64,
  MaxUnackedOps = 1024,
  MaxQueuedOpBytes = 16 * 1024 * 1024,
  MaxQueuedG3dUploadBytes = 12 * 1024 * 1024
};
@interface IVG3dBufferInfo : NSObject {
 @public
  uint32_t usage;
  uint32_t total_length;
  NSMutableData *shadow;
}
@end
@implementation IVG3dBufferInfo
@end
@interface IVQueuedOp : NSObject {
 @public
  uint64_t seq;
  iv_op op;
  NSData *source;
  size_t wire_bytes;
}
@end
@implementation IVQueuedOp
@end

// One entry per unacknowledged IV_OP_LAYER_IMPORT, oldest first. It leaves when its op is acknowledged or the
// device restarts. Destroying the layer only mutes it: the op is still queued, and counting muted entries keeps
// the import ops of one packet within what one pass can lend.
@interface IVImport : NSObject {
 @public
  int request;
  int state;
  uint64_t seq;
  uint32_t layer;
  BOOL muted;
}
@end
@implementation IVImport
@end

@class IVElement;
@interface IVSurface : NSObject {
 @public
  int wid, clear, focused, pending, full;
  BOOL paused;
  iv_host *host;
  double layout_w, layout_h;
  iv_bounds target_bounds;
  iv_gpu_lease slots[IV_SLOTS];
  double starved_since_ms, last_starved_diag_ms, ax_last_query_ms;
  NSMutableDictionary<NSNumber *, NSNumber *> *bound_images;
  uint64_t image_frame_seq;
  unsigned image_drops;
  BOOL atlas_retry;
  uint64_t wanted, due, slot_ticket[IV_SLOTS];
  iv_gpu_lease released[MaxScanoutFrames];
  unsigned release_index;
  BOOL discarded[IV_SLOTS];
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

@interface IVBlockedLayer : NSObject {
 @public
  BOOL persistent;
  BOOL owed_reset;
  BOOL deferred;  // its last LIMIT/BUDGET failure was left to a newer write in flight, and no write to it succeeded since
  double until_ms;
  double settle_at_ms;
  double cooldown_ms;
  double last_fail_ms;
  uint64_t blocked_at_seq;
}
@end
@implementation IVBlockedLayer
@end

// iv_gpu_bind has 32 surface slots per device.
enum { MaxSurfaces = 32 };
static iv_remote_sink sink;
static uint32_t sink_caps;
static uint64_t sink_live_bytes = IV_GPU_LIVE_BYTES;
static uint64_t epoch, generation;
static NSMutableDictionary<NSNumber *, IVSurface *> *surfaces;
static NSMutableDictionary<NSNumber *, NSData *> *shader_programs;
static NSMutableSet<NSNumber *> *enqueued_programs;
static NSMutableSet<NSNumber *> *failed_programs;
static NSMutableSet<NSNumber *> *layers_sent;
static NSMutableDictionary<NSNumber *, IVBlockedLayer *> *blocked_layers;
static NSMutableDictionary<NSNumber *, IVG3dBufferInfo *> *g3d_buffers;
static NSMutableSet<NSNumber *> *g3d_samplers;
static NSMutableSet<NSNumber *> *g3d_pipelines;
static NSMutableSet<NSNumber *> *g3d_failed_buffers;
static NSMutableSet<NSNumber *> *g3d_failed_samplers;
static NSMutableSet<NSNumber *> *g3d_failed_pipelines;
static size_t g3d_live_buffer_bytes;
static NSMutableDictionary<NSNumber *, NSNumber *> *g3d_layer_rt_bytes;
static NSMutableSet<NSNumber *> *g3d_layer_special_target;
static size_t g3d_live_rt_bytes;
static void g3d_clear_layer_rt_mirror(NSNumber *lkey);
static size_t unacked_g3d_upload_bytes;
static uint64_t g3d_reset_seq;
static uint32_t g3d_runtime_caps;
static NSMutableArray<IVQueuedOp *> *unacked_ops;
static NSMutableArray<IVImport *> *imports_pending;
// Results decided but not told yet, oldest first. The only place such an entry lives: whatever a listener does
// (restart, reconfigure, destroy a layer, import again) finds it here.
static NSMutableArray<IVImport *> *imports_settling;
static int import_next_request;  // never reset, so a late result cannot meet a newer request
static BOOL epoch_ops_sent;      // YES once any op has been sent in the current epoch
static uint64_t stream_gen;      // bumped whenever the op stream starts over (restart or configure)
static NSMutableSet<NSNumber *> *owed_surfaces;
static BOOL owed_timer_armed;
static uint64_t owed_timer_gen, owed_last_acked_seq, owed_timer_fires, owed_timer_stale_fires;
static uint32_t owed_idle_fires, owed_timer_inflight, owed_timer_last_delay_ms;
static double reset_cooldown_ms, reset_cooldown_until_ms, reset_last_sent_ms;
static double reset_delayed_at_ms, reset_timer_target_ms;
static BOOL reset_pending_tail;
static uint64_t reset_timer_gen;
static uint64_t layer_event_seq;
static double layer_cooldown_base_ms = 2000.0;
static double layer_cooldown_max_ms = 64000.0;
#ifdef IV_REMOTE_TEST_COOLDOWN
static double layer_test_now_ms = 0;
static void iv_remote_set_layer_cooldown_for_test(double base_ms, double max_ms, double now_ms) {
  layer_cooldown_base_ms = base_ms;
  layer_cooldown_max_ms = max_ms;
  layer_test_now_ms = now_ms;
  reset_cooldown_ms = base_ms;
  reset_cooldown_until_ms = 0;
  reset_last_sent_ms = 0;
  reset_delayed_at_ms = 0;
  reset_timer_target_ms = 0;
  reset_pending_tail = NO;
  ++reset_timer_gen;
  layer_event_seq = 0;
  [blocked_layers removeAllObjects];
}
#endif
static int32_t last_frame_lost, last_frame_text_gen;
static uint32_t last_frame_atlas_gen;
static size_t unacked_op_bytes;
static uint64_t next_op_seq, acked_op_seq, sent_op_seq;
static uint64_t dev_instance, dev_content_lost, dev_fail_total;
static IVSurface *current, *drawing;
static iv_frame frame;
static int32_t frame_lost, frame_text_gen;
static iv_result result;
static BOOL ticking, scheduled_in_tick, scheduled_external;
static double event_ms = -1;
static int modifiers;

double ivr_now(void) { return NSProcessInfo.processInfo.systemUptime * 1000; }
#ifdef IV_REMOTE_TEST_COOLDOWN
static double layer_now_ms(void) { return layer_test_now_ms > 0 ? layer_test_now_ms : ivr_now(); }
#else
static double layer_now_ms(void) { return ivr_now(); }
#endif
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
  for (unsigned i = 0; i < IV_SLOTS; i++) if (!s->slots[i].serial) {
    s->starved_since_ms = s->last_starved_diag_ms = 0;
    return i;
  }
  if (!s->starved_since_ms || now < s->starved_since_ms) {
    s->starved_since_ms = now;
    // A demand-driven sink may never tick again until a lease returns.
    if (diagnostic_fn) {
      __weak IVSurface *weak = s;
      dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
        IVSurface *surface = weak;
        if (surface && surface->host && surface->pending && !surface->paused && surface->starved_since_ms == now)
          available(surface, ivr_now());
      });
    }
  }
  double elapsed = now - s->starved_since_ms;
  if (elapsed >= 100 && (!s->last_starved_diag_ms || now - s->last_starved_diag_ms >= 1000)) {
    s->last_starved_diag_ms = now;
    diagnose(s, IV_DIAG_SLOT_STARVATION, IV_SLOTS, elapsed);
  }
  return IV_SLOTS;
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

static BOOL shader_enabled(void) {
  return sink.abi_version >= IV_WIRE_V2 && (sink_caps & IV_CAP_SHADER) != 0;
}

static BOOL layer_render_enabled(void) {
  return sink.abi_version >= IV_WIRE_V2 && (sink_caps & IV_CAP_SHADER) != 0 && (sink_caps & IV_CAP_LAYER) != 0;
}

static BOOL mesh_enabled(void) {
  return sink.abi_version >= IV_WIRE_V2 && (sink_caps & IV_CAP_SHADER) != 0 && (sink_caps & IV_CAP_MESH) != 0;
}

static BOOL gpu3d_enabled(void) {
  return sink.abi_version >= IV_WIRE_V2 &&
         (sink_caps & (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D)) ==
             (IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D);
}

static BOOL import_enabled(void) {
  return sink.abi_version >= IV_WIRE_V2 && (sink_caps & IV_CAP_SHADER) != 0 && (sink_caps & IV_CAP_IMPORT) != 0;
}

static uint32_t rd32_le(const uint8_t *p);

static BOOL is_layer_write_op(const iv_op *op, uint32_t *target_layer_out, BOOL *overwrites_out) {
  if (!op) return NO;
  uint32_t layer = 0;
  BOOL overwrites = YES;
  if (op->kind == IV_OP_SHADER_RUN) layer = op->u.shader_run.layer;
  else if (op->kind == IV_OP_LAYER_IMPORT) layer = op->u.layer_import.layer;
  else if (op->kind == IV_OP_LAYER_RENDER) layer = op->u.layer_render.layer;
  else if (op->kind == IV_OP_MESH_DRAW) {
    layer = op->u.mesh_draw.layer;
    overwrites = (op->u.mesh_draw.flags & IV_MESH_FLAG_CLEAR) != 0;
  } else if (op->kind == IV_OP_G3D_PASS) {
    layer = op->u.g3d_pass.layer;
    overwrites = (op->u.g3d_pass.data != NULL && op->u.g3d_pass.length >= 4U &&
                  rd32_le(op->u.g3d_pass.data) != 0);
  } else return NO;
  if (target_layer_out) *target_layer_out = layer;
  if (overwrites_out) *overwrites_out = overwrites;
  return YES;
}

static BOOL is_g3d_upload_op(uint32_t kind) {
  return kind == IV_OP_G3D_BUFFER || kind == IV_OP_G3D_PIPELINE;
}

static BOOL is_object_def_op(const iv_op *op, uint32_t *obj_id_out) {
  if (!op) return NO;
  if (op->kind == IV_OP_PROGRAM) {
    if (obj_id_out) *obj_id_out = op->u.program.id;
    return YES;
  }
  return NO;
}

static double layer_refusal_grace_ms(void) {
  return layer_cooldown_base_ms >= 250.0 ? 50.0 : fmin(50.0, 0.2 * layer_cooldown_base_ms);
}

static BOOL is_layer_blocked(int layer_id) {
  IVBlockedLayer *b = blocked_layers[@(layer_id)];
  if (!b || b->until_ms == 0) return NO;
  if (layer_now_ms() >= b->until_ms) {
    b->until_ms = 0;
    return NO;
  }
  return YES;
}

static BOOL flush_reset_tail(void);
static void request_reset(double not_before);

static void recompute_delayed_reset(void) {
  double earliest = 0;
  for (IVBlockedLayer *b in blocked_layers.allValues) {
    if (b->owed_reset && (earliest == 0 || b->settle_at_ms < earliest)) {
      earliest = b->settle_at_ms;
    }
  }
  reset_delayed_at_ms = earliest;
}

static void schedule_reset_timer(void) {
#ifdef IV_REMOTE_TEST_COOLDOWN
  if (layer_test_now_ms > 0) return;
#endif
  double due = reset_cooldown_until_ms;
  if (reset_delayed_at_ms > 0 && (due == 0 || reset_delayed_at_ms < due)) {
    due = reset_delayed_at_ms;
  }
  if (due == 0) {
    reset_timer_target_ms = 0;
    return;
  }
  if (reset_timer_target_ms > 0 && reset_timer_target_ms <= due) return;
  reset_timer_target_ms = due;
  uint64_t gen = ++reset_timer_gen;
  double delay_ms = due - layer_now_ms();
  int64_t delay_ns = (int64_t)(fmin(fmax(delay_ms, 1.0), 86400000.0) * NSEC_PER_MSEC);
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay_ns), dispatch_get_main_queue(), ^{
    if (gen != reset_timer_gen) return;
    reset_timer_target_ms = 0;
    flush_reset_tail();
  });
}

static BOOL emit_reset_now(double now, BOOL is_tail) {
  if (!shader_enabled()) return NO;
  if (is_tail) {
    reset_cooldown_ms = fmin(2.0 * reset_cooldown_ms, layer_cooldown_max_ms);
  } else if (reset_last_sent_ms == 0 || now - reset_last_sent_ms >= 2.0 * reset_cooldown_ms) {
    reset_cooldown_ms = layer_cooldown_base_ms;
  }
  reset_last_sent_ms = now;
  reset_cooldown_until_ms = now + reset_cooldown_ms;
  reset_pending_tail = NO;
  layer_event_seq = next_op_seq;
  if (next_op_seq > g3d_reset_seq) g3d_reset_seq = next_op_seq;
  ivr_outside(22, 0, 0);
  return YES;
}

static BOOL flush_reset_tail(void) {
  double now = layer_now_ms();
  // Expire any elapsed per-layer blocks first so redraws triggered by a reset below succeed.
  for (IVBlockedLayer *b in blocked_layers.allValues) {
    if (b->until_ms > 0 && now >= b->until_ms) b->until_ms = 0;
  }
  // Settle due owed resets before emitting so any write refused during the synchronous reset
  // re-marks owed_reset rather than being cleared afterwards; re-blocked targets keep owed_reset.
  BOOL any_delayed_ready = NO;
  for (IVBlockedLayer *b in blocked_layers.allValues) {
    if (b->owed_reset && now >= b->settle_at_ms) {
      if (b->until_ms > 0) {
        b->settle_at_ms = b->until_ms + layer_refusal_grace_ms();
      } else {
        b->owed_reset = NO;
        b->settle_at_ms = 0;
        any_delayed_ready = YES;
      }
    }
  }
  BOOL sent = NO;
  if (reset_cooldown_until_ms > 0 && now >= reset_cooldown_until_ms) {
    if (reset_pending_tail) {
      sent = emit_reset_now(now, YES);
    } else {
      reset_cooldown_until_ms = 0;
    }
  }
  if (any_delayed_ready && !sent) {
    if (reset_cooldown_until_ms == 0) {
      sent = emit_reset_now(now, NO);
    } else {
      reset_pending_tail = YES;
    }
  }
  recompute_delayed_reset();
  schedule_reset_timer();
  return sent;
}

static void request_reset(double not_before) {
  if (!shader_enabled()) return;
  double now = layer_now_ms();
  if (not_before > now) {
    if (reset_delayed_at_ms == 0 || not_before < reset_delayed_at_ms) {
      reset_delayed_at_ms = not_before;
    }
    schedule_reset_timer();
    return;
  }
  if (flush_reset_tail()) return;
  if (reset_cooldown_until_ms == 0) {
    emit_reset_now(now, NO);
  } else {
    reset_pending_tail = YES;
  }
  recompute_delayed_reset();
  schedule_reset_timer();
}

static IVBlockedLayer *layer_entry(uint32_t layer_id) {
  if (!blocked_layers) blocked_layers = [NSMutableDictionary new];
  NSNumber *lkey = @(layer_id);
  IVBlockedLayer *b = blocked_layers[lkey];
  if (!b) {
    b = [IVBlockedLayer new];
    b->cooldown_ms = layer_cooldown_base_ms;
    blocked_layers[lkey] = b;
  }
  return b;
}

static IVBlockedLayer *block_layer(uint32_t layer_id, BOOL persistent) {
  if (!layer_id) return nil;
  double now = layer_now_ms();
  IVBlockedLayer *b = layer_entry(layer_id);
  if (b->until_ms > now) {
    if (persistent) b->persistent = YES;
    return b;
  } else if (b->last_fail_ms > 0 && now - b->last_fail_ms >= 2.0 * b->cooldown_ms) {
    b->cooldown_ms = layer_cooldown_base_ms;
  }
  b->persistent = persistent;
  b->until_ms = now + b->cooldown_ms;
  b->cooldown_ms = fmin(2.0 * b->cooldown_ms, layer_cooldown_max_ms);
  b->last_fail_ms = now;
  b->blocked_at_seq = next_op_seq;
  return b;
}

static BOOL layer_refuses_write(int layer_id) {
  IVBlockedLayer *b = blocked_layers[@(layer_id)];
  if (!b) return NO;
  if (is_layer_blocked(layer_id)) {
    if (!b->owed_reset) {
      b->owed_reset = YES;
      b->settle_at_ms = b->until_ms + layer_refusal_grace_ms();
      request_reset(b->settle_at_ms);
    }
    return YES;
  }
  return NO;
}

static void clear_layer_owed_reset(int layer_id) {
  IVBlockedLayer *b = blocked_layers[@(layer_id)];
  if (b && b->owed_reset) {
    b->owed_reset = NO;
    b->settle_at_ms = 0;
    recompute_delayed_reset();
  }
}

static size_t op_wire_size(const iv_op *op) {
  if (op->kind == IV_OP_PROGRAM) return 8 + 12 + op->u.program.length;
  if (op->kind == IV_OP_PROGRAM_DROP) return 8 + 4;
  if (op->kind == IV_OP_LAYER_DROP) return 8 + 4;
  if (op->kind == IV_OP_SHADER_RUN) return 8 + 40 + 4 * op->u.shader_run.uniform_count;
  if (op->kind == IV_OP_LAYER_RENDER) return 8 + 24 + (size_t)op->u.layer_render.instance_count * 4U * IV_INSTANCE_FLOATS;
  if (op->kind == IV_OP_MESH_DRAW)
    return 8U + 28U + (size_t)op->u.mesh_draw.vertex_count * (4U * IV_MESH_VERT_FLOATS) +
           (size_t)op->u.mesh_draw.index_count * 4U +
           (size_t)op->u.mesh_draw.command_count * (4U * IV_MESH_CMD_FLOATS);
  if (op->kind == IV_OP_G3D_BUFFER) return 8U + 20U + op->u.g3d_buffer.length;
  if (op->kind == IV_OP_G3D_BUFFER_DROP) return 8U + 4U;
  if (op->kind == IV_OP_G3D_SAMPLER) return 8U + 24U;
  if (op->kind == IV_OP_G3D_SAMPLER_DROP) return 8U + 4U;
  if (op->kind == IV_OP_G3D_PIPELINE) return 8U + 8U + op->u.g3d_pipeline.length;
  if (op->kind == IV_OP_G3D_PIPELINE_DROP) return 8U + 4U;
  if (op->kind == IV_OP_G3D_PASS) return 8U + 20U + op->u.g3d_pass.length;
  if (op->kind == IV_OP_G3D_RESET) return 8U;
  if (op->kind == IV_OP_LAYER_IMPORT) return 8U + 20U;
  return 0;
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

static void schedule_any(int wid) {
  IVSurface *s = pick_surface(wid);
  if (s && s != drawing) schedule(s);
}

static BOOL queue_op(const iv_op *op, NSData *source) {
  if (iv_wire_op_check(op) != IV_OK) return NO;
  if (!unacked_ops) unacked_ops = [NSMutableArray new];
  size_t bytes = op_wire_size(op);
  if (!bytes) return NO;
  BOOL is_drop = (op->kind == IV_OP_PROGRAM_DROP || op->kind == IV_OP_LAYER_DROP ||
                  op->kind == IV_OP_G3D_BUFFER_DROP || op->kind == IV_OP_G3D_SAMPLER_DROP ||
                  op->kind == IV_OP_G3D_PIPELINE_DROP || op->kind == IV_OP_G3D_RESET);
  if (is_drop) {
    if (op->kind == IV_OP_G3D_RESET) {
      if (unacked_ops.count > 0 && unacked_ops.lastObject->op.kind == IV_OP_G3D_RESET)
        return YES;
    } else {
      for (NSInteger i = (NSInteger)unacked_ops.count - 1; i >= 0; --i) {
        IVQueuedOp *prev = unacked_ops[(NSUInteger)i];
        if (op->kind == IV_OP_PROGRAM_DROP) {
          if (prev->op.kind == IV_OP_PROGRAM_DROP && prev->op.u.program_drop.id == op->u.program_drop.id)
            return YES;
          if (prev->op.kind == IV_OP_PROGRAM && prev->op.u.program.id == op->u.program_drop.id)
            break;
        } else if (op->kind == IV_OP_LAYER_DROP) {
          if (prev->op.kind == IV_OP_LAYER_DROP && prev->op.u.layer_drop.layer == op->u.layer_drop.layer)
            return YES;
          uint32_t prev_target = 0;
          if (is_layer_write_op(&prev->op, &prev_target, NULL) && prev_target == op->u.layer_drop.layer)
            break;
        } else if (op->kind == IV_OP_G3D_BUFFER_DROP) {
          if (prev->op.kind == IV_OP_G3D_RESET) break;
          if (prev->op.kind == IV_OP_G3D_BUFFER_DROP &&
              prev->op.u.g3d_buffer_drop.id == op->u.g3d_buffer_drop.id)
            return YES;
          if (prev->op.kind == IV_OP_G3D_BUFFER &&
              prev->op.u.g3d_buffer.id == op->u.g3d_buffer_drop.id)
            break;
        } else if (op->kind == IV_OP_G3D_SAMPLER_DROP) {
          if (prev->op.kind == IV_OP_G3D_RESET) break;
          if (prev->op.kind == IV_OP_G3D_SAMPLER_DROP &&
              prev->op.u.g3d_sampler_drop.id == op->u.g3d_sampler_drop.id)
            return YES;
          if (prev->op.kind == IV_OP_G3D_SAMPLER &&
              prev->op.u.g3d_sampler.id == op->u.g3d_sampler_drop.id)
            break;
        } else if (op->kind == IV_OP_G3D_PIPELINE_DROP) {
          if (prev->op.kind == IV_OP_G3D_RESET) break;
          if (prev->op.kind == IV_OP_G3D_PIPELINE_DROP &&
              prev->op.u.g3d_pipeline_drop.id == op->u.g3d_pipeline_drop.id)
            return YES;
          if (prev->op.kind == IV_OP_G3D_PIPELINE &&
              prev->op.u.g3d_pipeline.id == op->u.g3d_pipeline_drop.id)
            break;
        }
      }
    }
  } else {
    if (unacked_ops.count >= MaxUnackedOps) return NO;
    if (unacked_op_bytes >= MaxQueuedOpBytes || bytes > MaxQueuedOpBytes - unacked_op_bytes) return NO;
    if (is_g3d_upload_op(op->kind) &&
        (unacked_g3d_upload_bytes >= MaxQueuedG3dUploadBytes ||
         bytes > MaxQueuedG3dUploadBytes - unacked_g3d_upload_bytes))
      return NO;
  }
  IVQueuedOp *item = [IVQueuedOp new];
  item->seq = ++next_op_seq;
  item->op = *op;
  item->source = source;
  if (op->kind == IV_OP_PROGRAM && source) item->op.u.program.source = source.bytes;
  if (op->kind == IV_OP_LAYER_RENDER && source) item->op.u.layer_render.instances = source.bytes;
  if (op->kind == IV_OP_MESH_DRAW && source) {
    const uint8_t *base = source.bytes;
    size_t vbytes = (size_t)op->u.mesh_draw.vertex_count * (4U * IV_MESH_VERT_FLOATS);
    size_t ibytes = (size_t)op->u.mesh_draw.index_count * 4U;
    item->op.u.mesh_draw.verts = (const float *)base;
    item->op.u.mesh_draw.indices = (const uint32_t *)(base + vbytes);
    item->op.u.mesh_draw.cmds = (const float *)(base + vbytes + ibytes);
  }
  if (op->kind == IV_OP_G3D_BUFFER && source) item->op.u.g3d_buffer.data = source.bytes;
  if (op->kind == IV_OP_G3D_PIPELINE && source) item->op.u.g3d_pipeline.data = source.bytes;
  if (op->kind == IV_OP_G3D_PASS && source) item->op.u.g3d_pass.data = source.bytes;
  item->wire_bytes = bytes;
  [unacked_ops addObject:item];
  unacked_op_bytes += bytes;
  if (is_g3d_upload_op(op->kind)) unacked_g3d_upload_bytes += bytes;
  return YES;
}

uint64_t iv_remote_owed_timer_fires_for_test(void) { return owed_timer_fires; }
uint64_t iv_remote_owed_timer_stale_fires_for_test(void) { return owed_timer_stale_fires; }
uint32_t iv_remote_owed_timer_delay_ms_for_test(void) { return owed_timer_last_delay_ms; }
uint32_t iv_remote_owed_timer_inflight_for_test(void) { return owed_timer_inflight; }

static BOOL has_active_owed_surface(void) {
  for (NSNumber *key in owed_surfaces) {
    IVSurface *s = surfaces[key];
    if (s && s->host && !s->paused) return YES;
  }
  return NO;
}

static void arm_owed_timer(void) {
  if (owed_timer_armed || !has_active_owed_surface()) return;
  owed_timer_armed = YES;
  ++owed_timer_inflight;
  uint64_t gen = owed_timer_gen;
  uint32_t shift = owed_idle_fires < 6 ? owed_idle_fires : 6;
  uint32_t delay_ms = 100U << shift;
  owed_timer_last_delay_ms = delay_ms;
  int64_t delay_ns = (int64_t)delay_ms * NSEC_PER_MSEC;
  dispatch_after(dispatch_time(DISPATCH_TIME_NOW, delay_ns), dispatch_get_main_queue(), ^{
    if (owed_timer_inflight > 0) --owed_timer_inflight;
    if (gen != owed_timer_gen) {
      ++owed_timer_stale_fires;
      return;
    }
    owed_timer_armed = NO;
    if (!has_active_owed_surface()) return;
    ++owed_timer_fires;
    if (acked_op_seq == owed_last_acked_seq) {
      if (owed_idle_fires < 6) ++owed_idle_fires;
    } else {
      owed_idle_fires = 0;
      owed_last_acked_seq = acked_op_seq;
    }
    for (NSNumber *key in owed_surfaces) {
      IVSurface *s = surfaces[key];
      if (s && s->host && !s->paused) schedule(s);
    }
    if (unacked_ops.count > 0) arm_owed_timer();
  });
}

// The op stream starts over: every import not told its result yet fails.
static void imports_fail_all(void) {
  if (!imports_settling) imports_settling = [NSMutableArray new];
  for (IVImport *e in imports_settling) e->state = 0;
  for (IVImport *e in imports_pending) {
    e->state = 0;
    [imports_settling addObject:e];
  }
  [imports_pending removeAllObjects];
}

// One at a time, taken out before it is told.
static void imports_tell(void) {
  while (imports_settling.count) {
    IVImport *e = imports_settling[0];
    [imports_settling removeObjectAtIndex:0];
    if (!e->muted) ivr_outside(28, e->request, e->state);
  }
}

static void handle_device_restart(uint64_t new_instance, uint64_t new_ops_applied,
                                  uint64_t new_content_lost, uint64_t new_fail_total,
                                  BOOL only_if_had_gpu) {
  ++stream_gen;
  imports_fail_all();
  BOOL had_gpu = enqueued_programs.count > 0 || layers_sent.count > 0 ||
                 blocked_layers.count > 0 || failed_programs.count > 0 ||
                 g3d_buffers.count > 0 || g3d_samplers.count > 0 || g3d_pipelines.count > 0 ||
                 unacked_ops.count > 0 || acked_op_seq > 0 || shader_programs.count > 0;
  [unacked_ops removeAllObjects];
  [owed_surfaces removeAllObjects];
  owed_timer_armed = NO;
  ++owed_timer_gen;
  owed_idle_fires = 0;
  owed_last_acked_seq = new_ops_applied;
  reset_cooldown_ms = layer_cooldown_base_ms;
  reset_cooldown_until_ms = 0;
  reset_last_sent_ms = 0;
  reset_delayed_at_ms = 0;
  reset_timer_target_ms = 0;
  reset_pending_tail = NO;
  ++reset_timer_gen;
  layer_event_seq = 0;
  g3d_reset_seq = new_ops_applied;
  unacked_op_bytes = 0;
  unacked_g3d_upload_bytes = 0;
  acked_op_seq = sent_op_seq = next_op_seq = new_ops_applied;
  dev_instance = new_instance;
  dev_content_lost = new_content_lost;
  dev_fail_total = new_fail_total;
  [enqueued_programs removeAllObjects];
  [failed_programs removeAllObjects];
  [layers_sent removeAllObjects];
  [blocked_layers removeAllObjects];
  [g3d_buffers removeAllObjects];
  g3d_live_buffer_bytes = 0;
  [g3d_layer_rt_bytes removeAllObjects];
  [g3d_layer_special_target removeAllObjects];
  g3d_live_rt_bytes = 0;
  [g3d_samplers removeAllObjects];
  [g3d_pipelines removeAllObjects];
  [g3d_failed_buffers removeAllObjects];
  [g3d_failed_samplers removeAllObjects];
  [g3d_failed_pipelines removeAllObjects];
  if (shader_enabled() && shader_programs.count) {
    NSArray<NSNumber *> *keys = [shader_programs.allKeys sortedArrayUsingSelector:@selector(compare:)];
    for (NSNumber *pkey in keys) {
      NSData *src = shader_programs[pkey];
      iv_op op = {.kind = IV_OP_PROGRAM,
                  .u.program = {.id = pkey.unsignedIntValue, .lang = IV_SHADER_LANG_MSL,
                                .length = (uint32_t)src.length, .source = src.bytes}};
      if (queue_op(&op, src)) [enqueued_programs addObject:pkey];
    }
  }
  if (shader_enabled() && (!only_if_had_gpu || had_gpu)) {
    // 22 = outside_gpu_reset in packages/ui/src/hostcall.pion (id 0 = full GPU reset)
    ivr_outside(22, 0, 0);
  }
  if (unacked_ops.count > 0) schedule_any(0);
  imports_tell();
}

#include "accessibility.h"
#include "input.h"
#include "images.h"

iv_result iv_remote_configure(const iv_remote_sink *config, uint64_t start) {
  if (surfaces.count || ticking) return IV_NO_SPACE;
  if (!config || config->struct_size < offsetof(iv_remote_sink, capabilities) ||
      !config->packet || !config->wake || !start) return IV_INVALID;
  if (config->abi_version != IV_WIRE_V1 && config->abi_version != IV_WIRE_V2) return IV_UNSUPPORTED;
  uint32_t caps = config->struct_size >= offsetof(iv_remote_sink, capabilities) + sizeof(uint32_t)
                      ? config->capabilities : 0;
  uint32_t init_g3d_caps = config->struct_size >= offsetof(iv_remote_sink, gpu3d_caps) + sizeof(uint32_t)
                               ? config->gpu3d_caps : 0;
  uint64_t live_bytes = IV_GPU_LIVE_BYTES;
  if (config->struct_size >= offsetof(iv_remote_sink, live_bytes) + sizeof(uint64_t) && config->live_bytes != 0) {
    if (config->live_bytes < (uint64_t)IV_GPU_LIVE_BYTES || config->live_bytes > (uint64_t)IV_GPU_LIVE_BYTES_MAX)
      return IV_INVALID;
    live_bytes = config->live_bytes;
  }
  uint32_t allowed = config->abi_version == IV_WIRE_V2
                         ? (IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT)
                         : IV_CAP_BACKDROP;
  if (caps & ~allowed) return IV_UNSUPPORTED;
  if ((caps & (IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_IMPORT)) && !(caps & IV_CAP_SHADER)) return IV_UNSUPPORTED;
  if ((caps & IV_CAP_GPU3D) &&
      (caps & (IV_CAP_SHADER | IV_CAP_LAYER)) != (IV_CAP_SHADER | IV_CAP_LAYER))
    return IV_UNSUPPORTED;
  if (start < epoch) return IV_STALE;
  if ((caps & IV_CAP_IMPORT) && start == epoch && epoch_ops_sent) return IV_STALE;
  if (start != epoch) epoch_ops_sent = NO;
  memset(&sink, 0, sizeof(sink));
  memcpy(&sink, config, config->struct_size < sizeof(sink) ? config->struct_size : sizeof(sink));
  sink_caps = caps;
  sink_live_bytes = live_bytes;
  g3d_runtime_caps = (caps & IV_CAP_GPU3D) ? init_g3d_caps : 0;
  epoch = start;
  surfaces = [NSMutableDictionary new];
  shader_programs = [NSMutableDictionary new];
  enqueued_programs = [NSMutableSet new];
  failed_programs = [NSMutableSet new];
  layers_sent = [NSMutableSet new];
  blocked_layers = [NSMutableDictionary new];
  g3d_buffers = [NSMutableDictionary new];
  g3d_samplers = [NSMutableSet new];
  g3d_pipelines = [NSMutableSet new];
  g3d_failed_buffers = [NSMutableSet new];
  g3d_failed_samplers = [NSMutableSet new];
  g3d_failed_pipelines = [NSMutableSet new];
  g3d_live_buffer_bytes = 0;
  g3d_layer_rt_bytes = [NSMutableDictionary new];
  g3d_layer_special_target = [NSMutableSet new];
  g3d_live_rt_bytes = 0;
  unacked_g3d_upload_bytes = 0;
  g3d_reset_seq = 0;
  unacked_ops = [NSMutableArray new];
  ++stream_gen;
  imports_fail_all();
  imports_pending = [NSMutableArray new];
  owed_surfaces = [NSMutableSet new];
  owed_timer_armed = NO;
  ++owed_timer_gen;
  owed_idle_fires = 0;
  owed_last_acked_seq = 0;
  reset_cooldown_ms = layer_cooldown_base_ms;
  reset_cooldown_until_ms = 0;
  reset_last_sent_ms = 0;
  reset_delayed_at_ms = 0;
  reset_timer_target_ms = 0;
  reset_pending_tail = NO;
  ++reset_timer_gen;
  layer_event_seq = 0;
  last_frame_lost = mb_render_atlas_lost_bumps();
  last_frame_text_gen = mb_text_generation_now();
  last_frame_atlas_gen = (uint32_t)(last_frame_text_gen + last_frame_lost);
  unacked_op_bytes = 0;
  next_op_seq = acked_op_seq = sent_op_seq = 0;
  dev_instance = dev_content_lost = dev_fail_total = 0;
  scheduled_in_tick = scheduled_external = NO;
  iv_mac_frame_callback(wake, NULL);
  ivr_shader_sync(shader_enabled() ? 1 : 0);
  ivr_mesh_sync(mesh_enabled() ? 1 : 0);
  ivr_gpu3d_sync(gpu3d_enabled() ? 1 : 0);
  ivr_import_sync(import_enabled() ? 1 : 0);
  imports_tell();
  return IV_OK;
}

int ivr_import_supported(void) {
  return import_enabled() ? 1 : 0;
}

int ivr_shader_supported(void) {
  return shader_enabled() ? 1 : 0;
}

int ivr_layer_supported(void) {
  return shader_enabled() ? 1 : 0;
}

int ivr_layer_render_supported(void) {
  return layer_render_enabled() ? 1 : 0;
}

int ivr_mesh_supported(void) {
  return mesh_enabled() ? 1 : 0;
}

int ivr_shader_create(int wid, int id, const char *msl, int msl_len) {
  if (!shader_enabled() || id <= 0 || !msl || msl_len <= 0 || msl_len > IV_MAX_SHADER_SOURCE) return 0;
  if (memchr(msl, 0, (size_t)msl_len) != NULL) return 0;
  NSString *utf8 = [[NSString alloc] initWithBytes:msl length:(size_t)msl_len encoding:NSUTF8StringEncoding];
  if (!utf8) return 0;
  if (!shader_programs) shader_programs = [NSMutableDictionary new];
  if (!enqueued_programs) enqueued_programs = [NSMutableSet new];
  if (!failed_programs) failed_programs = [NSMutableSet new];
  NSData *src = [NSData dataWithBytes:msl length:(size_t)msl_len];
  if (!src) return 0;
  NSNumber *pkey = @(id);
  if ([enqueued_programs containsObject:pkey] && ![failed_programs containsObject:pkey] &&
      [shader_programs[pkey] isEqualToData:src]) {
    return 1;
  }
  if (![enqueued_programs containsObject:pkey] && enqueued_programs.count >= IV_MAX_PROGRAMS) return 0;
  iv_op op = {.kind = IV_OP_PROGRAM,
              .u.program = {.id = (uint32_t)id, .lang = IV_SHADER_LANG_MSL,
                            .length = (uint32_t)msl_len, .source = src.bytes}};
  if (!queue_op(&op, src)) return 0;
  shader_programs[pkey] = src;
  [failed_programs removeObject:pkey];
  [enqueued_programs addObject:pkey];
  schedule_any(wid);
  return 1;
}

void ivr_shader_destroy(int id) {
  if (id <= 0) return;
  NSNumber *key = @(id);
  [shader_programs removeObjectForKey:key];
  [failed_programs removeObject:key];
  if (![enqueued_programs containsObject:key]) return;
  [enqueued_programs removeObject:key];
  iv_op op = {.kind = IV_OP_PROGRAM_DROP, .u.program_drop = {.id = (uint32_t)id}};
  if (queue_op(&op, nil)) schedule_any(0);
}

static BOOL is_layer_write_reason(iv_op_fail_reason reason) {
  return reason == IV_OP_FAIL_LAYER_LIMIT ||
         reason == IV_OP_FAIL_LAYER_BUDGET ||
         reason == IV_OP_FAIL_LAYER_PENDING ||
         reason == IV_OP_FAIL_LAYER_INTERNAL ||
         reason == IV_OP_FAIL_LAYER_CONTENT ||
         reason == IV_OP_FAIL_LAYER_INPUT_MISSING ||
         reason == IV_OP_FAIL_LAYER_IMPORT;
}

static uint32_t rd32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64_le(const uint8_t *p) { return (uint64_t)rd32_le(p) | ((uint64_t)rd32_le(p + 4) << 32); }

void iv_remote_ops_report(const uint8_t *bytes, size_t length) {
  if (!bytes || length < IV_REPORT_HEADER_BYTES || length > IV_REPORT_MAX) {
    flush_reset_tail();
    return;
  }
  uint32_t ver = rd32_le(bytes + 0);
  uint32_t count = rd32_le(bytes + 4);
  uint32_t rep_flags = rd32_le(bytes + 8);
  uint32_t rep_g3d_caps = rd32_le(bytes + 12);
  if (ver != IV_REPORT_V3 || (rep_flags & ~(uint32_t)IV_REPORT_FLAG_OVERFLOW) != 0 ||
      count > IV_REPORT_MAX_RECORDS ||
      length != IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)count) {
    flush_reset_tail();
    return;
  }
  uint64_t rep_epoch = rd64_le(bytes + 16);
  uint64_t rep_inst = rd64_le(bytes + 24);
  uint64_t rep_ops = rd64_le(bytes + 32);
  uint64_t rep_lost = rd64_le(bytes + 40);
  uint64_t rep_fail_total = rd64_le(bytes + 48);
  if (!rep_inst || rep_epoch != epoch) {
    flush_reset_tail();
    return;
  }
  // Update runtime gpu3d_caps BEFORE entry flush_reset_tail() so any synchronous tail reset
  // emitted at entry already exposes the new capabilities to UI.
  BOOL need_reset_event = NO;
  if (gpu3d_enabled() && rep_g3d_caps != g3d_runtime_caps) {
    g3d_runtime_caps = rep_g3d_caps;
    if (next_op_seq > g3d_reset_seq) g3d_reset_seq = next_op_seq;
    need_reset_event = YES;
  }
  uint64_t gen = stream_gen;
  BOOL tail_sent = flush_reset_tail();
  if (gen != stream_gen) return;
  uint64_t import_lost_base = (dev_instance && rep_inst == dev_instance) ? dev_content_lost : 0;
  if (!dev_instance || (rep_inst != dev_instance && acked_op_seq == 0)) {
    dev_instance = rep_inst;
    dev_content_lost = rep_lost;
    dev_fail_total = 0;
  } else if (rep_inst != dev_instance) {
    g3d_runtime_caps = gpu3d_enabled() ? rep_g3d_caps : 0;
    handle_device_restart(rep_inst, rep_ops, rep_lost, rep_fail_total, NO);
    return;
  }
  if (rep_ops > next_op_seq) {
    g3d_runtime_caps = gpu3d_enabled() ? rep_g3d_caps : 0;
    handle_device_restart(rep_inst, rep_ops, rep_lost, rep_fail_total, NO);
    return;
  }
  uint64_t prev_acked = acked_op_seq;
  NSMutableArray<IVQueuedOp *> *acked_batch = nil;
  if (rep_ops > acked_op_seq) {
    acked_op_seq = rep_ops;
    NSUInteger prune = 0;
    while (prune < unacked_ops.count && unacked_ops[prune]->seq <= acked_op_seq) {
      unacked_op_bytes -= unacked_ops[prune]->wire_bytes;
      if (is_g3d_upload_op(unacked_ops[prune]->op.kind)) {
        unacked_g3d_upload_bytes -= unacked_ops[prune]->wire_bytes;
      }
      ++prune;
    }
    if (prune) {
      acked_batch = [[unacked_ops subarrayWithRange:NSMakeRange(0, prune)] mutableCopy];
      [unacked_ops removeObjectsInRange:NSMakeRange(0, prune)];
    }
  }
  if (rep_lost > dev_content_lost) {
    dev_content_lost = rep_lost;
    need_reset_event = YES;
  }
  uint64_t fail_delta = rep_fail_total >= dev_fail_total ? (rep_fail_total - dev_fail_total) : 0;
  if (rep_fail_total > dev_fail_total) dev_fail_total = rep_fail_total;
  BOOL records_dropped = (rep_flags & IV_REPORT_FLAG_OVERFLOW) != 0 || fail_delta > (uint64_t)count;
  if (records_dropped) need_reset_event = YES;
  BOOL import_proven = !records_dropped && rep_lost <= import_lost_base;
  // Collect all failed/soft layer-write and 3D-object seq_lo values in this report for coverage checks.
  NSMutableSet<NSNumber *> *failed_write_seqs = nil;
  NSMutableSet<NSNumber *> *failed_g3d_seqs = nil;
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t *p = bytes + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)i;
    iv_op_fail_reason reason = (iv_op_fail_reason)rd32_le(p + 0);
    uint32_t seq_lo = rd32_le(p + 4);
    if (is_layer_write_reason(reason)) {
      if (!failed_write_seqs) failed_write_seqs = [NSMutableSet new];
      [failed_write_seqs addObject:@(seq_lo)];
    } else if (reason == IV_OP_FAIL_G3D_OBJECT_CONTENT || reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL) {
      if (!failed_g3d_seqs) failed_g3d_seqs = [NSMutableSet new];
      [failed_g3d_seqs addObject:@(seq_lo)];
    }
  }
  // A write the device applied ends the layer's deferral. Not when records were dropped: an acked write
  // without a record is then not known to have succeeded.
  if (acked_batch.count && blocked_layers.count && !records_dropped) {
    for (IVQueuedOp *it in acked_batch) {
      uint32_t tgt = 0;
      if (!is_layer_write_op(&it->op, &tgt, NULL)) continue;
      if (it->op.kind == IV_OP_LAYER_IMPORT && !import_proven) continue;
      if ([failed_write_seqs containsObject:@((uint32_t)it->seq)]) continue;
      IVBlockedLayer *d = blocked_layers[@(tgt)];
      if (d) d->deferred = NO;
    }
  }
  // A LAYER_DROP acknowledged for another layer, queued after a persistent block began,
  // unblocks that persistent layer early (without resetting cooldown) and promotes any
  // owed delayed reset by moving settle_at_ms to now (handled by flush_reset_tail so an
  // entry tail_sent cannot swallow it).
  BOOL any_promoted = NO;
  if (acked_batch.count && blocked_layers.count) {
    double now = layer_now_ms();
    BOOL any_unblocked = NO;
    for (NSNumber *lkey in blocked_layers) {
      IVBlockedLayer *b = blocked_layers[lkey];
      if (!b->persistent || b->until_ms <= 0) continue;
      uint32_t blid = lkey.unsignedIntValue;
      for (IVQueuedOp *it in acked_batch) {
        if (it->op.kind == IV_OP_LAYER_DROP && it->op.u.layer_drop.layer != blid &&
            it->seq > b->blocked_at_seq) {
          b->until_ms = 0;
          any_unblocked = YES;
          if (b->owed_reset) {
            b->settle_at_ms = now;
            any_promoted = YES;
          }
          break;
        }
      }
    }
    if (any_unblocked) recompute_delayed_reset();
  }
  NSMutableOrderedSet<NSNumber *> *lost_layers = nil;
  for (uint32_t i = 0; i < count; ++i) {
    const uint8_t *p = bytes + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)i;
    iv_op_fail_reason reason = (iv_op_fail_reason)rd32_le(p + 0);
    uint32_t seq_lo = rd32_le(p + 4);
    uint32_t rec_layer = rd32_le(p + 8);
    uint32_t aux = rd32_le(p + 12);
    if (reason == IV_OP_FAIL_COMPILE || reason == IV_OP_FAIL_PROGRAM_LIMIT ||
        reason == IV_OP_FAIL_PROGRAM_MISSING) {
      uint32_t obj_id = aux;
      if (!obj_id) {
        for (IVQueuedOp *it in acked_batch) {
          uint32_t oid = 0;
          if ((uint32_t)it->seq == seq_lo && is_object_def_op(&it->op, &oid)) {
            obj_id = oid;
            break;
          }
        }
      }
      if (obj_id) {
        if (!failed_programs) failed_programs = [NSMutableSet new];
        [failed_programs addObject:@(obj_id)];
      }
    } else if (is_layer_write_reason(reason)) {
      if (reason == IV_OP_FAIL_LAYER_IMPORT) continue;
      uint64_t fail_seq = 0;
      uint32_t target_layer = rec_layer;
      for (IVQueuedOp *it in acked_batch) {
        uint32_t tgt = 0;
        if ((uint32_t)it->seq == seq_lo && is_layer_write_op(&it->op, &tgt, NULL)) {
          fail_seq = it->seq;
          target_layer = tgt;
          break;
        }
      }
      if (!target_layer) continue;
      BOOL covered = NO;
      if (fail_seq) {
        for (IVQueuedOp *it in acked_batch) {
          if (it->seq <= fail_seq) continue;
          if (it->op.kind == IV_OP_LAYER_DROP && it->op.u.layer_drop.layer == target_layer) {
            covered = YES;
            break;
          }
          uint32_t tgt = 0;
          BOOL overwrites = NO;
          if (it->op.kind == IV_OP_LAYER_IMPORT && !import_proven) continue;
          if (is_layer_write_op(&it->op, &tgt, &overwrites) && overwrites && tgt == target_layer &&
              ![failed_write_seqs containsObject:@((uint32_t)it->seq)]) {
            covered = YES;
            break;
          }
        }
      }
      BOOL by_inflight_write = NO;
      for (IVQueuedOp *it in unacked_ops) {
        if (covered) break;
        if (fail_seq && it->seq <= fail_seq) continue;
        if (it->op.kind == IV_OP_LAYER_DROP && it->op.u.layer_drop.layer == target_layer) {
          covered = YES;
          by_inflight_write = NO;
          break;
        }
        uint32_t tgt = 0;
        BOOL overwrites = NO;
        if (it->op.kind != IV_OP_LAYER_IMPORT &&
            is_layer_write_op(&it->op, &tgt, &overwrites) && overwrites && tgt == target_layer) {
          by_inflight_write = YES;  // keep looking: a drop of the target queued after it settles the matter
        }
      }
      if (!covered && by_inflight_write) {
        // A newer write to this layer is in flight, and its own record decides. A LIMIT/BUDGET failure waits
        // for that once: a layer rewritten every frame that fails the same way each time always has one in flight.
        BOOL waits = YES;
        if (reason == IV_OP_FAIL_LAYER_LIMIT || reason == IV_OP_FAIL_LAYER_BUDGET) {
          IVBlockedLayer *d = layer_entry(target_layer);
          waits = !d->deferred;
          d->deferred = YES;
        }
        if (waits) continue;
      }
      if (covered) continue;
      if (reason != IV_OP_FAIL_LAYER_INPUT_MISSING) {
        BOOL persistent = (reason == IV_OP_FAIL_LAYER_LIMIT || reason == IV_OP_FAIL_LAYER_BUDGET);
        IVBlockedLayer *b = block_layer(target_layer, persistent);
        if (b && (!fail_seq || fail_seq > layer_event_seq)) {
          b->owed_reset = YES;
          b->settle_at_ms = b->until_ms + layer_refusal_grace_ms();
          request_reset(b->settle_at_ms);
          if (gen != stream_gen) return;
          if (!lost_layers) lost_layers = [NSMutableOrderedSet new];
          [lost_layers addObject:@(target_layer)];
        }
      } else if (!fail_seq || fail_seq > layer_event_seq) {
        need_reset_event = YES;
      }
    } else if (reason == IV_OP_FAIL_G3D_OBJECT_CONTENT || reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL) {
      uint32_t obj_kind = rec_layer;
      uint32_t obj_id = aux;
      if (!obj_id || (obj_kind != IV_G3D_OBJ_BUFFER && obj_kind != IV_G3D_OBJ_SAMPLER &&
                      obj_kind != IV_G3D_OBJ_PIPELINE))
        continue;
      uint32_t def_op_kind = obj_kind == IV_G3D_OBJ_BUFFER ? IV_OP_G3D_BUFFER :
                             obj_kind == IV_G3D_OBJ_SAMPLER ? IV_OP_G3D_SAMPLER : IV_OP_G3D_PIPELINE;
      uint32_t drop_op_kind = obj_kind == IV_G3D_OBJ_BUFFER ? IV_OP_G3D_BUFFER_DROP :
                              obj_kind == IV_G3D_OBJ_SAMPLER ? IV_OP_G3D_SAMPLER_DROP : IV_OP_G3D_PIPELINE_DROP;
      uint64_t fail_seq = 0;
      for (IVQueuedOp *it in acked_batch) {
        if ((uint32_t)it->seq == seq_lo && it->op.kind == def_op_kind) {
          uint32_t iid = def_op_kind == IV_OP_G3D_BUFFER ? it->op.u.g3d_buffer.id :
                         def_op_kind == IV_OP_G3D_SAMPLER ? it->op.u.g3d_sampler.id : it->op.u.g3d_pipeline.id;
          if (iid == obj_id) {
            fail_seq = it->seq;
            break;
          }
        }
      }
      if (fail_seq && fail_seq <= g3d_reset_seq) continue;
      BOOL live_now = (obj_kind == IV_G3D_OBJ_BUFFER && g3d_buffers[@(obj_id)] != nil) ||
                      (obj_kind == IV_G3D_OBJ_SAMPLER && [g3d_samplers containsObject:@(obj_id)]) ||
                      (obj_kind == IV_G3D_OBJ_PIPELINE && [g3d_pipelines containsObject:@(obj_id)]);
      if (!live_now) continue;
      BOOL covered = NO;
      if (fail_seq) {
        for (IVQueuedOp *it in acked_batch) {
          if (it->seq <= fail_seq) continue;
          if (it->op.kind == IV_OP_G3D_RESET) { covered = YES; break; }
          if (it->op.kind == drop_op_kind) {
            uint32_t did = drop_op_kind == IV_OP_G3D_BUFFER_DROP ? it->op.u.g3d_buffer_drop.id :
                           drop_op_kind == IV_OP_G3D_SAMPLER_DROP ? it->op.u.g3d_sampler_drop.id :
                           it->op.u.g3d_pipeline_drop.id;
            if (did == obj_id) { covered = YES; break; }
          } else if (it->op.kind == def_op_kind &&
                     ![failed_g3d_seqs containsObject:@((uint32_t)it->seq)]) {
            uint32_t did = def_op_kind == IV_OP_G3D_BUFFER ? it->op.u.g3d_buffer.id :
                           def_op_kind == IV_OP_G3D_SAMPLER ? it->op.u.g3d_sampler.id :
                           it->op.u.g3d_pipeline.id;
            // For multi-chunk buffer replacement, only the final chunk completes the replacement.
            BOOL completes = (def_op_kind != IV_OP_G3D_BUFFER) ||
                             (it->op.u.g3d_buffer.offset + it->op.u.g3d_buffer.length ==
                              it->op.u.g3d_buffer.total_length);
            if (did == obj_id && completes) { covered = YES; break; }
          }
        }
      }
      for (IVQueuedOp *it in unacked_ops) {
        if (covered) break;
        if (fail_seq && it->seq <= fail_seq) continue;
        if (it->op.kind == IV_OP_G3D_RESET) { covered = YES; break; }
        if (it->op.kind == drop_op_kind) {
          uint32_t did = drop_op_kind == IV_OP_G3D_BUFFER_DROP ? it->op.u.g3d_buffer_drop.id :
                         drop_op_kind == IV_OP_G3D_SAMPLER_DROP ? it->op.u.g3d_sampler_drop.id :
                         it->op.u.g3d_pipeline_drop.id;
          if (did == obj_id) { covered = YES; break; }
        } else if (it->op.kind == def_op_kind) {
          uint32_t did = def_op_kind == IV_OP_G3D_BUFFER ? it->op.u.g3d_buffer.id :
                         def_op_kind == IV_OP_G3D_SAMPLER ? it->op.u.g3d_sampler.id :
                         it->op.u.g3d_pipeline.id;
          if (did == obj_id) { covered = YES; break; }
        }
      }
      if (covered) continue;
      if (obj_kind == IV_G3D_OBJ_BUFFER) {
        if (!g3d_failed_buffers) g3d_failed_buffers = [NSMutableSet new];
        [g3d_failed_buffers addObject:@(obj_id)];
      } else if (obj_kind == IV_G3D_OBJ_SAMPLER) {
        if (!g3d_failed_samplers) g3d_failed_samplers = [NSMutableSet new];
        [g3d_failed_samplers addObject:@(obj_id)];
      } else {
        if (!g3d_failed_pipelines) g3d_failed_pipelines = [NSMutableSet new];
        [g3d_failed_pipelines addObject:@(obj_id)];
      }
      if (reason == IV_OP_FAIL_G3D_OBJECT_INTERNAL && (!fail_seq || fail_seq > g3d_reset_seq)) {
        need_reset_event = YES;
      }
    }
  }
  // Queue acknowledged imports into imports_settling with computed states; they are dispatched as
  // the final step of this function after outside_layer_lost / reset and owed-surface scheduling.
  if (imports_pending.count && acked_op_seq > 0) {
    NSUInteger settled_n = 0;
    while (settled_n < imports_pending.count && imports_pending[settled_n]->seq <= acked_op_seq) {
      ++settled_n;
    }
    if (settled_n > 0) {
      NSArray<IVImport *> *settled = [imports_pending subarrayWithRange:NSMakeRange(0, settled_n)];
      [imports_pending removeObjectsInRange:NSMakeRange(0, settled_n)];
      if (!imports_settling) imports_settling = [NSMutableArray new];
      for (IVImport *imp in settled) {
        if (imp->muted) continue;
        BOOL still_import = NO;
        for (IVQueuedOp *it in acked_batch) {
          if (it->seq == imp->seq) {
            still_import = (it->op.kind == IV_OP_LAYER_IMPORT);
            break;
          }
        }
        BOOL ok = import_proven &&
                  ![failed_write_seqs containsObject:@((uint32_t)imp->seq)] && still_import;
        imp->state = ok ? 1 : 0;
        [imports_settling addObject:imp];
      }
    }
  }
  // After every record: a listener may write at once. By now each layer this report blocks is blocked, and
  // what the listener queues is not read as a newer write that covers one of this report's failures.
  if (lost_layers && shader_enabled()) {
    for (NSNumber *lnum in lost_layers) {
      ivr_outside(27, (int)lnum.unsignedIntValue, 0);
      if (gen != stream_gen) return;
    }
  }
  if (need_reset_event && !tail_sent) {
    request_reset(0);
    if (gen != stream_gen) return;
  } else if (any_promoted) {
    flush_reset_tail();
    if (gen != stream_gen) return;
  }
  if (rep_ops > prev_acked && owed_surfaces.count > 0) {
    NSMutableArray<NSNumber *> *stale = nil;
    for (NSNumber *wkey in owed_surfaces) {
      IVSurface *s = surfaces[wkey];
      if (s && s->host) schedule(s);
      else {
        if (!stale) stale = [NSMutableArray new];
        [stale addObject:wkey];
      }
    }
    for (NSNumber *wkey in stale) [owed_surfaces removeObject:wkey];
    if (owed_surfaces.count > 0 && unacked_ops.count > 0) arm_owed_timer();
  } else if (owed_surfaces.count == 0 && unacked_ops.count > 0) {
    schedule_any(0);
  }
  imports_tell();
}

int ivr_shader_run(int wid, int prog_id, int layer_id, int w, int h, const double *uniforms, int n_uniforms,
                   const int *tex_ids, int n_tex, int flags) {
  if (!shader_enabled() || prog_id <= 0 || layer_id <= 0 ||
      layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) || w <= 0 || w > IV_MAX_SIDE || h <= 0 || h > IV_MAX_SIDE)
    return 0;
  if (flags & ~(IV_SHADER_FLAG_FLOAT16 | IV_SHADER_FLAG_MIPMAPS)) return 0;
  if (n_uniforms < 0 || (n_uniforms > 0 && !uniforms) || n_tex < 0 || (n_tex > 0 && !tex_ids)) return 0;
  NSNumber *pkey = @(prog_id);
  if ([failed_programs containsObject:pkey]) return 0;
  NSData *src = shader_programs[pkey];
  if (!src) return 0;
  NSNumber *lkey = @(layer_id);
  if (layer_refuses_write(layer_id)) return 0;

  // Hard limits without estimation: count and raw pixel bytes <= configured live_bytes.
  if (![layers_sent containsObject:lkey] && layers_sent.count >= IV_MAX_LAYERS) return 0;
  size_t bpp = (flags & IV_SHADER_FLAG_FLOAT16) ? 8U : 4U;
  if ((size_t)w * (size_t)h * bpp > (size_t)sink_live_bytes) return 0;

  iv_op run = {.kind = IV_OP_SHADER_RUN};
  run.u.shader_run.program = (uint32_t)prog_id;
  run.u.shader_run.layer = (uint32_t)layer_id;
  run.u.shader_run.width = (uint32_t)w;
  run.u.shader_run.height = (uint32_t)h;
  run.u.shader_run.flags = (uint32_t)flags;
  int nt = n_tex > IV_MAX_SHADER_INPUTS ? IV_MAX_SHADER_INPUTS : n_tex;
  uint32_t target_tid = (uint32_t)(IV_LAYER_TEX_BASE + layer_id);
  for (int i = 0; i < nt; ++i) {
    if (tex_ids[i] < 0) return 0;
    uint32_t tid = (uint32_t)tex_ids[i];
    // Shader inputs are restricted to 0 or target layers (> IV_LAYER_TEX_BASE) != target.
    if (tid != 0 && (tid <= IV_LAYER_TEX_BASE || tid > 0xffffffU || tid == target_tid)) return 0;
    run.u.shader_run.inputs[i] = tid;
  }
  int nu = n_uniforms > IV_MAX_SHADER_UNIFORMS ? IV_MAX_SHADER_UNIFORMS : n_uniforms;
  run.u.shader_run.uniform_count = (uint32_t)nu;
  for (int i = 0; i < nu; ++i) {
    float fv = (float)uniforms[i];
    if (!isfinite(fv)) return 0;
    run.u.shader_run.uniforms[i] = fv;
  }
  if (iv_wire_op_check(&run) != IV_OK) return 0;

  BOOL need_prog = ![enqueued_programs containsObject:pkey];
  if (need_prog && enqueued_programs.count >= IV_MAX_PROGRAMS) return 0;
  iv_op prog_op = {.kind = IV_OP_PROGRAM,
                   .u.program = {.id = (uint32_t)prog_id, .lang = IV_SHADER_LANG_MSL,
                                 .length = (uint32_t)src.length, .source = src.bytes}};
  if (need_prog && iv_wire_op_check(&prog_op) != IV_OK) return 0;
  size_t need_count = need_prog ? 2 : 1;
  size_t need_bytes = op_wire_size(&run) + (need_prog ? op_wire_size(&prog_op) : 0);
  if (unacked_ops.count >= MaxUnackedOps || need_count > MaxUnackedOps - unacked_ops.count ||
      unacked_op_bytes >= MaxQueuedOpBytes || need_bytes > MaxQueuedOpBytes - unacked_op_bytes)
    return 0;
  if (need_prog) {
    queue_op(&prog_op, src);
    [enqueued_programs addObject:pkey];
  }
  queue_op(&run, nil);
  if ([g3d_layer_special_target containsObject:lkey] && (flags & (IV_SHADER_FLAG_FLOAT16 | IV_SHADER_FLAG_MIPMAPS)) == 0) {
    g3d_clear_layer_rt_mirror(lkey);
  }
  clear_layer_owed_reset(layer_id);
  [layers_sent addObject:lkey];
  schedule_any(wid);
  return 1;
}

int ivr_layer_import(int wid, int frame, int layer_id, int w, int h, int flags) {
  if (!import_enabled() || frame <= 0 || layer_id <= 0 ||
      layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) || w <= 0 || w > IV_MAX_SIDE || h <= 0 || h > IV_MAX_SIDE)
    return 0;
  if (flags & ~IV_IMPORT_FLAG_MIPMAPS) return 0;
  if (import_next_request == INT_MAX) return 0;
  if (!imports_pending) imports_pending = [NSMutableArray new];
  if (imports_pending.count >= IV_MAX_IMPORTS) return 0;
  for (IVImport *it in imports_pending) {
    if (!it->muted && it->layer == (uint32_t)layer_id) return 0;
  }
  NSNumber *lkey = @(layer_id);
  if ([g3d_layer_special_target containsObject:lkey]) return 0;
  if (layer_refuses_write(layer_id)) return 0;
  if (![layers_sent containsObject:lkey] && layers_sent.count >= IV_MAX_LAYERS) return 0;
  if ((size_t)w * (size_t)h * 4U > (size_t)sink_live_bytes) return 0;
  iv_op imp = {.kind = IV_OP_LAYER_IMPORT,
               .u.layer_import = {.layer = (uint32_t)layer_id, .frame = (uint32_t)frame,
                                  .width = (uint32_t)w, .height = (uint32_t)h, .flags = (uint32_t)flags}};
  if (iv_wire_op_check(&imp) != IV_OK) return 0;
  if (!queue_op(&imp, nil)) return 0;
  int req = ++import_next_request;
  IVImport *entry = [IVImport new];
  entry->request = req;
  entry->seq = next_op_seq;
  entry->layer = (uint32_t)layer_id;
  entry->muted = NO;
  [imports_pending addObject:entry];
  [layers_sent addObject:lkey];
  schedule_any(wid);
  return req;
}

static void g3d_clear_layer_rt_mirror(NSNumber *lkey) {
  NSNumber *old = g3d_layer_rt_bytes[lkey];
  if (old) {
    size_t ob = (size_t)old.unsignedLongLongValue;
    g3d_live_rt_bytes = g3d_live_rt_bytes >= ob ? (g3d_live_rt_bytes - ob) : 0;
    [g3d_layer_rt_bytes removeObjectForKey:lkey];
  }
  [g3d_layer_special_target removeObject:lkey];
}

void ivr_layer_destroy(int wid, int layer_id) {
  if (layer_id <= 0) return;
  for (IVImport *imp in imports_pending) {
    if (imp->layer == (uint32_t)layer_id) imp->muted = YES;
  }
  for (IVImport *imp in imports_settling) {
    if (imp->layer == (uint32_t)layer_id) imp->muted = YES;
  }
  NSNumber *lkey = @(layer_id);
  g3d_clear_layer_rt_mirror(lkey);
  [blocked_layers removeObjectForKey:lkey];
  recompute_delayed_reset();
  if (![layers_sent containsObject:lkey]) return;
  [layers_sent removeObject:lkey];
  iv_op drop = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = (uint32_t)layer_id}};
  if (queue_op(&drop, nil)) schedule_any(wid);
}

static iv_result rebind(IVSurface *s, uint64_t e) {
  iv_result rc = iv_host_bind(s->host, e, ++generation);
  if (rc == IV_OK) {
    memset(s->released, 0, sizeof(s->released));
    memset(s->slots, 0, sizeof(s->slots));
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
    s->due = 0;
  }
  epoch = next;
  epoch_ops_sent = NO;
  handle_device_restart(0, 0, 0, 0, YES);
  return IV_OK;
}

iv_result iv_remote_resize(int id, double w, double h, double scale) {
  return iv_remote_resize_with_target(id, w, h, scale, NULL);
}

iv_result iv_remote_resize_with_target(int id, double w, double h, double scale, const iv_bounds *target) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return IV_STALE;
  if (ticking) return IV_NO_SPACE;
  iv_bounds b = {.width = w, .height = h, .scale = scale};
  if (!(b.width > 0 && b.height > 0 && b.scale > 0 && b.scale <= 16 &&
        (double)b.width * b.scale <= IV_MAX_SIDE && (double)b.height * b.scale <= IV_MAX_SIDE &&
        b.width <= 0x1p24 && b.height <= 0x1p24)) return IV_INVALID;
  if (target) {
    if (target->scale && target->scale != b.scale) return IV_INVALID;
    b = *target;
    b.scale = scale;
  }
  iv_extent e;
  iv_result rc = iv_layout_extent(&b, &e);
  if (rc != IV_OK) return rc;
  rc = rebind(s, epoch);
  if (rc != IV_OK) return rc;
  s->target_bounds = b;
  s->layout_w = target ? w : e.width;
  s->layout_h = target ? h : e.height;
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
  [owed_surfaces removeObject:@(id)];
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
    s->starved_since_ms = s->last_starved_diag_ms = 0;
    return;
  }
  BOOL owed = [owed_surfaces containsObject:@(id)];
  if (s->pending || s->wanted || s->due || owed) schedule(s);
  if (owed && unacked_ops.count) arm_owed_timer();
}

void iv_remote_invalidate(int id) { schedule(surfaces[@(id)]); }

uint64_t iv_remote_request(int id) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return 0;
  uint64_t ticket = iv_host_request(s->host);
  s->wanted = ticket;
  s->due = 0;
  memset(s->released, 0, sizeof(s->released));
  schedule(s);
  return ticket;
}
void iv_remote_cancel(int id, uint64_t ticket) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return;
  if (s->wanted == ticket) s->wanted = 0;
  if (s->due == ticket) s->due = 0;
  iv_host_cancel(s->host, ticket);
}
uint64_t iv_remote_take(int id) {
  IVSurface *s = surfaces[@(id)];
  if (!s) return 0;
  uint64_t ticket = s->due;
  s->due = 0;
  return ticket;
}
void iv_remote_presented(const iv_gpu_lease *l) {
  if (!l) return;
  IVSurface *s = surfaces[@(l->surface)];
  if (!s || !s->wanted || !l->serial || l->slot >= IV_SLOTS) return;
  // The wire host forgets a ticket on retire. Retain only released leases
  // carrying the current request, and consume it exactly once on display.
  iv_gpu_lease slot = s->slots[l->slot];
  if (slot.epoch != l->epoch || slot.generation != l->generation) return;
  if (slot.serial == l->serial) {
    if (s->discarded[l->slot] || s->slot_ticket[l->slot] != s->wanted) return;
  } else {
    BOOL found = NO;
    for (unsigned i = 0; i < MaxScanoutFrames; i++)
      if (s->released[i].serial == l->serial && s->released[i].slot == l->slot) found = YES;
    if (!found) return;
  }
  s->due = s->wanted;
  iv_host_cancel(s->host, s->wanted);
  s->wanted = 0;
}
void iv_remote_retire(const iv_gpu_lease *l, int outcome) {
  if (!l || l->slot >= IV_SLOTS || outcome < IV_RELEASED || outcome > IV_CANCELED) return;
  IVSurface *s = surfaces[@(l->surface)];
  if (!s) return;
  iv_gpu_lease *slot = &s->slots[l->slot];
  if (!slot->serial || slot->epoch != l->epoch || slot->generation != l->generation || slot->serial != l->serial) return;
  if (outcome == IV_CANCELED && !s->discarded[l->slot]) {
    for (unsigned i = 0; i < MaxScanoutFrames; i++)
      if (s->released[i].serial > l->serial) s->released[i].serial = 0;
    // No later delta built on a discarded packet may earn a receipt.
    for (unsigned i = 0; i < IV_SLOTS; i++)
      if (s->slots[i].serial > l->serial) s->discarded[i] = YES;
  } else if (s->discarded[l->slot]) outcome = IV_HIDDEN;
  if (outcome == IV_RELEASED && s->wanted && s->slot_ticket[l->slot] == s->wanted)
    s->released[s->release_index++ % MaxScanoutFrames] = *l;
  BOOL was_full = YES;
  for (unsigned i = 0; i < IV_SLOTS; i++) if (!s->slots[i].serial) { was_full = NO; break; }
  iv_host_retire(s->host, l, outcome);
  s->starved_since_ms = s->last_starved_diag_ms = 0;
  slot->serial = 0;
  if (outcome == IV_CANCELED || (s->pending && (was_full || (!scheduled_in_tick && !scheduled_external)))) schedule(s);
}
void iv_remote_abort(int id) {
  if (drawing && drawing->wid == id) {
    iv_host_abort(drawing->host);
    drawing = nil;
  }
}

void ivr_dirty(double x, double y, double w, double h) {
  if (!drawing || drawing->full) return;
  if (w < 0 || frame.damage_count == IV_MAX_DAMAGE) {
    drawing->full = 1;
    frame.damage_count = 0;
    return;
  }
  x -= frame.origin_x;
  y -= frame.origin_y;
  double x0 = fmax(0, floor(x * frame.scale)), y0 = fmax(0, floor(y * frame.scale));
  double x1 = fmin(frame.width, ceil((x + w) * frame.scale)), y1 = fmin(frame.height, ceil((y + h) * frame.scale));
  if (x1 > x0 && y1 > y0)
    frame.damage[frame.damage_count++] = (iv_rect){x0, y0, x1 - x0, y1 - y0};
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
  if (!layer_render_enabled()) return 0;
  if (layer_id <= 0 || layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) ||
      pw <= 0 || pw > IV_MAX_SIDE || ph <= 0 || ph > IV_MAX_SIDE ||
      !isfinite(scale) || !(scale > 0.0 && scale <= 16.0) || count < 0 || count > IV_MAX_INSTANCES ||
      (count > 0 && !inst))
    return 0;
  if (layer_refuses_write(layer_id)) return 0;
  if (iv_host_atlas_refused()) return 0;
  int32_t cur_lost = mb_render_atlas_lost_bumps();
  int32_t cur_text_gen = mb_text_generation_now();
  if (drawing ? (cur_lost != frame_lost || cur_text_gen != frame_text_gen)
              : (cur_lost != last_frame_lost || cur_text_gen != last_frame_text_gen))
    return 0;
  uint32_t op_atlas_gen = drawing ? frame.atlas_generation : last_frame_atlas_gen;
  NSNumber *lkey = @(layer_id);
  if (![layers_sent containsObject:lkey] && layers_sent.count >= IV_MAX_LAYERS) return 0;
  if ((size_t)pw * (size_t)ph * 4U > (size_t)sink_live_bytes) return 0;

  const float *rows = inst;
  int n = count;
  float *storage = NULL;
  if (n > 0) {
    if (expand_rows(&rows, &n, &storage) != IV_OK) {
      free(storage);
      return 0;
    }
  }
  if (n > IV_MAX_LAYER_RENDER_INSTANCES) {
    free(storage);
    return 0;
  }
  size_t inst_bytes = (size_t)n * IV_INSTANCE_FLOATS * sizeof(float);
  if (8U + 24U + inst_bytes > (size_t)IV_MAX_LAYER_RENDER_BYTES) {
    free(storage);
    return 0;
  }
  NSData *inst_data = inst_bytes ? [NSData dataWithBytes:rows length:inst_bytes] : nil;
  free(storage);
  if (inst_bytes && !inst_data) return 0;

  iv_op op = {
      .kind = IV_OP_LAYER_RENDER,
      .u.layer_render = {
          .layer = (uint32_t)layer_id, .width = (uint32_t)pw, .height = (uint32_t)ph,
          .atlas_generation = op_atlas_gen, .instance_count = (uint32_t)n,
          .scale = (float)scale, .instances = inst_data ? inst_data.bytes : NULL,
      },
  };
  if (!queue_op(&op, inst_data)) return 0;
  if ([g3d_layer_special_target containsObject:lkey]) g3d_clear_layer_rt_mirror(lkey);
  clear_layer_owed_reset(layer_id);
  [layers_sent addObject:lkey];
  schedule_any(wid);
  return 1;
}

int ivr_mesh_draw_batch(int wid, int target_layer_id, int phys_w, int phys_h, int clear,
                        const float *verts, int n_verts,
                        const int32_t *indices, int n_indices,
                        const float *cmds, int n_cmds) {
  if (!mesh_enabled()) return 0;
  if (target_layer_id <= 0 || target_layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) ||
      phys_w <= 0 || phys_w > IV_MAX_SIDE || phys_h <= 0 || phys_h > IV_MAX_SIDE)
    return 0;
  if (n_verts <= 0 || n_indices < 3 || n_cmds <= 0 || n_cmds > IV_MAX_MESH_CMDS ||
      !verts || !indices || !cmds)
    return 0;
  NSNumber *lkey = @(target_layer_id);
  if (layer_refuses_write(target_layer_id)) return 0;
  if (![layers_sent containsObject:lkey] && layers_sent.count >= IV_MAX_LAYERS) return 0;
  if ((size_t)phys_w * (size_t)phys_h * 4U > (size_t)sink_live_bytes) return 0;
  if ((uint32_t)n_verts > IV_MAX_MESH_DRAW_BYTES / (4U * IV_MESH_VERT_FLOATS) ||
      (uint32_t)n_indices > IV_MAX_MESH_DRAW_BYTES / 4U)
    return 0;
  size_t vbytes = (size_t)n_verts * (4U * IV_MESH_VERT_FLOATS);
  size_t ibytes = (size_t)n_indices * 4U;
  size_t cbytes = (size_t)n_cmds * (4U * IV_MESH_CMD_FLOATS);
  if (8U + 28U + vbytes + ibytes + cbytes > (size_t)IV_MAX_MESH_DRAW_BYTES) return 0;
  for (int i = 0; i < n_indices; ++i) {
    if (indices[i] < 0) return 0;
  }
  NSMutableData *packed = [NSMutableData dataWithLength:vbytes + ibytes + cbytes];
  if (!packed) return 0;
  uint8_t *dst = packed.mutableBytes;
  memcpy(dst, verts, vbytes);
  uint32_t *dst_i = (uint32_t *)(dst + vbytes);
  for (int i = 0; i < n_indices; ++i) dst_i[i] = (uint32_t)indices[i];
  memcpy(dst + vbytes + ibytes, cmds, cbytes);
  iv_op op = {
      .kind = IV_OP_MESH_DRAW,
      .u.mesh_draw = {
          .layer = (uint32_t)target_layer_id,
          .width = (uint32_t)phys_w,
          .height = (uint32_t)phys_h,
          .flags = clear ? IV_MESH_FLAG_CLEAR : 0,
          .vertex_count = (uint32_t)n_verts,
          .index_count = (uint32_t)n_indices,
          .command_count = (uint32_t)n_cmds,
          .verts = (const float *)dst,
          .indices = (const uint32_t *)(dst + vbytes),
          .cmds = (const float *)(dst + vbytes + ibytes),
      },
  };
  if (iv_wire_op_check(&op) != IV_OK) return 0;
  if (!queue_op(&op, packed)) return 0;
  if ([g3d_layer_special_target containsObject:lkey]) g3d_clear_layer_rt_mirror(lkey);
  if (clear) clear_layer_owed_reset(target_layer_id);
  [layers_sent addObject:lkey];
  schedule_any(wid);
  return 1;
}

static BOOL g3d_enqueue_buffer_chunks(uint32_t id, uint32_t usage, const uint8_t *data, uint32_t total_len) {
  size_t n_chunks = ((size_t)total_len + IV_G3D_CHUNK_MAX - 1U) / IV_G3D_CHUNK_MAX;
  size_t total_wire = n_chunks * (8U + 20U) + (size_t)total_len;
  if (!unacked_ops) unacked_ops = [NSMutableArray new];
  if (unacked_ops.count >= MaxUnackedOps || n_chunks > MaxUnackedOps - unacked_ops.count ||
      unacked_op_bytes >= MaxQueuedOpBytes || total_wire > MaxQueuedOpBytes - unacked_op_bytes ||
      unacked_g3d_upload_bytes >= MaxQueuedG3dUploadBytes ||
      total_wire > MaxQueuedG3dUploadBytes - unacked_g3d_upload_bytes)
    return NO;
  NSMutableArray<NSData *> *chunks = [NSMutableArray arrayWithCapacity:n_chunks];
  for (uint32_t off = 0; off < total_len; ) {
    uint32_t clen = total_len - off > IV_G3D_CHUNK_MAX ? IV_G3D_CHUNK_MAX : (total_len - off);
    NSData *cd = [NSData dataWithBytes:data + off length:clen];
    if (!cd) return NO;
    [chunks addObject:cd];
    off += clen;
  }
  // Capacity checks above mirror queue_op()'s limits for IV_OP_G3D_BUFFER (MaxUnackedOps,
  // MaxQueuedOpBytes, MaxQueuedG3dUploadBytes), and callers validate id/usage/total_len/chunk
  // bounds beforehand, so queue_op() cannot fail mid-loop and leave partial chunks in unacked_ops.
  uint32_t off = 0;
  for (NSData *cd in chunks) {
    uint32_t clen = (uint32_t)cd.length;
    iv_op op = {
        .kind = IV_OP_G3D_BUFFER,
        .u.g3d_buffer = {
            .id = id, .usage = usage, .total_length = total_len,
            .offset = off, .length = clen, .data = cd.bytes,
        },
    };
    if (!queue_op(&op, cd)) return NO;
    off += clen;
  }
  return YES;
}

int ivr_gpu3d_enabled(void) {
  return gpu3d_enabled() ? 1 : 0;
}

int ivr_gpu3d_caps(void) {
  return gpu3d_enabled() ? (int)g3d_runtime_caps : 0;
}

int ivr_gpu3d_buffer_create(int wid, int id, int usage, const uint8_t *data, int len) {
  if (!gpu3d_enabled() || id <= 0 || usage < 0 || usage > 3 || !data || len <= 0 || len > IV_G3D_BUFFER_MAX)
    return 0;
  if ((usage == 1 && (len % 2) != 0) || (usage == 2 && (len % 4) != 0)) return 0;
  if (!g3d_buffers) g3d_buffers = [NSMutableDictionary new];
  if (!g3d_failed_buffers) g3d_failed_buffers = [NSMutableSet new];
  NSNumber *key = @(id);
  IVG3dBufferInfo *old = g3d_buffers[key];
  if (!old && g3d_buffers.count >= IV_MAX_G3D_BUFFERS) return 0;
  size_t old_len = old ? old->total_length : 0;
  size_t used_other = g3d_live_buffer_bytes - old_len;
  if (used_other > (size_t)IV_GPU3D_LIVE_BYTES || (size_t)len > (size_t)IV_GPU3D_LIVE_BYTES - used_other) return 0;
  NSMutableData *shadow = nil;
  if (len <= IV_G3D_SHADOW_MAX) {
    shadow = [NSMutableData dataWithBytes:data length:(size_t)len];
    if (!shadow) return 0;
  }
  if (!g3d_enqueue_buffer_chunks((uint32_t)id, (uint32_t)usage, data, (uint32_t)len)) return 0;
  IVG3dBufferInfo *info = [IVG3dBufferInfo new];
  info->usage = (uint32_t)usage;
  info->total_length = (uint32_t)len;
  info->shadow = shadow;
  g3d_buffers[key] = info;
  g3d_live_buffer_bytes = g3d_live_buffer_bytes - old_len + (size_t)len;
  [g3d_failed_buffers removeObject:key];
  schedule_any(wid);
  return 1;
}

int ivr_gpu3d_buffer_update(int wid, int id, int offset, const uint8_t *data, int len) {
  if (!gpu3d_enabled() || id <= 0 || offset < 0 || !data || len <= 0) return 0;
  NSNumber *key = @(id);
  IVG3dBufferInfo *info = g3d_buffers[key];
  if (!info || !info->shadow) return 0;
  if ((size_t)offset > info->total_length || (size_t)len > info->total_length - (size_t)offset) return 0;
  size_t n_chunks = ((size_t)info->total_length + IV_G3D_CHUNK_MAX - 1U) / IV_G3D_CHUNK_MAX;
  size_t total_wire = n_chunks * (8U + 20U) + (size_t)info->total_length;
  if (!unacked_ops) unacked_ops = [NSMutableArray new];
  if (unacked_ops.count >= MaxUnackedOps || n_chunks > MaxUnackedOps - unacked_ops.count ||
      unacked_op_bytes >= MaxQueuedOpBytes || total_wire > MaxQueuedOpBytes - unacked_op_bytes ||
      unacked_g3d_upload_bytes >= MaxQueuedG3dUploadBytes ||
      total_wire > MaxQueuedG3dUploadBytes - unacked_g3d_upload_bytes)
    return 0;
  NSMutableData *next_shadow = [info->shadow mutableCopy];
  if (!next_shadow) return 0;
  memcpy((uint8_t *)next_shadow.mutableBytes + (size_t)offset, data, (size_t)len);
  if (!g3d_enqueue_buffer_chunks((uint32_t)id, info->usage, next_shadow.bytes, info->total_length))
    return 0;
  info->shadow = next_shadow;
  [g3d_failed_buffers removeObject:key];
  schedule_any(wid);
  return 1;
}

void ivr_gpu3d_buffer_destroy(int wid, int id) {
  if (id <= 0) return;
  NSNumber *key = @(id);
  [g3d_failed_buffers removeObject:key];
  IVG3dBufferInfo *info = g3d_buffers[key];
  if (!info) return;
  g3d_live_buffer_bytes -= info->total_length;
  [g3d_buffers removeObjectForKey:key];
  iv_op drop = {.kind = IV_OP_G3D_BUFFER_DROP, .u.g3d_buffer_drop = {.id = (uint32_t)id}};
  if (queue_op(&drop, nil)) schedule_any(wid);
}

int ivr_gpu3d_sampler_create(int wid, int id, int wrap_s, int wrap_t, int mag_f, int min_f, int cmp_f) {
  if (!gpu3d_enabled() || id <= 0 || wrap_s < 0 || wrap_s > 2 || wrap_t < 0 || wrap_t > 2 ||
      mag_f < 0 || mag_f > 5 || min_f < 0 || min_f > 5 || cmp_f < 0 || cmp_f > 8)
    return 0;
  if (!g3d_samplers) g3d_samplers = [NSMutableSet new];
  if (!g3d_failed_samplers) g3d_failed_samplers = [NSMutableSet new];
  NSNumber *key = @(id);
  if (![g3d_samplers containsObject:key] && g3d_samplers.count >= IV_MAX_G3D_SAMPLERS) return 0;
  iv_op op = {
      .kind = IV_OP_G3D_SAMPLER,
      .u.g3d_sampler = {
          .id = (uint32_t)id, .wrap_s = (uint32_t)wrap_s, .wrap_t = (uint32_t)wrap_t,
          .mag_f = (uint32_t)mag_f, .min_f = (uint32_t)min_f, .cmp_f = (uint32_t)cmp_f,
      },
  };
  if (!queue_op(&op, nil)) return 0;
  [g3d_samplers addObject:key];
  [g3d_failed_samplers removeObject:key];
  schedule_any(wid);
  return 1;
}

void ivr_gpu3d_sampler_destroy(int wid, int id) {
  if (id <= 0) return;
  NSNumber *key = @(id);
  [g3d_failed_samplers removeObject:key];
  if (![g3d_samplers containsObject:key]) return;
  [g3d_samplers removeObject:key];
  iv_op drop = {.kind = IV_OP_G3D_SAMPLER_DROP, .u.g3d_sampler_drop = {.id = (uint32_t)id}};
  if (queue_op(&drop, nil)) schedule_any(wid);
}

int ivr_gpu3d_pipeline_create(int wid, int id, const uint8_t *desc, int desc_len) {
  if (!gpu3d_enabled() || id <= 0 || !desc || desc_len <= 0 || desc_len > IV_G3D_PIPELINE_MAX) return 0;
  if (!g3d_pipelines) g3d_pipelines = [NSMutableSet new];
  if (!g3d_failed_pipelines) g3d_failed_pipelines = [NSMutableSet new];
  NSNumber *key = @(id);
  if (![g3d_pipelines containsObject:key] && g3d_pipelines.count >= IV_MAX_G3D_PIPELINES) return 0;
  NSData *blob = [NSData dataWithBytes:desc length:(size_t)desc_len];
  if (!blob) return 0;
  iv_op op = {
      .kind = IV_OP_G3D_PIPELINE,
      .u.g3d_pipeline = {.id = (uint32_t)id, .length = (uint32_t)desc_len, .data = blob.bytes},
  };
  if (!queue_op(&op, blob)) return 0;
  [g3d_pipelines addObject:key];
  [g3d_failed_pipelines removeObject:key];
  schedule_any(wid);
  return 1;
}

void ivr_gpu3d_pipeline_destroy(int wid, int id) {
  if (id <= 0) return;
  NSNumber *key = @(id);
  [g3d_failed_pipelines removeObject:key];
  if (![g3d_pipelines containsObject:key]) return;
  [g3d_pipelines removeObject:key];
  iv_op drop = {.kind = IV_OP_G3D_PIPELINE_DROP, .u.g3d_pipeline_drop = {.id = (uint32_t)id}};
  if (queue_op(&drop, nil)) schedule_any(wid);
}

static int guest_g3d_pass_scan_cb(void *ctx, int kind, int32_t id) {
  (void)ctx;
  if (id <= 0) return 0;
  NSNumber *key = @(id);
  if (kind == MB_GPU3D_SCAN_PIPELINE) {
    return [g3d_pipelines containsObject:key] && ![g3d_failed_pipelines containsObject:key];
  }
  if (kind == MB_GPU3D_SCAN_BUFFER) {
    return g3d_buffers[key] != nil && ![g3d_failed_buffers containsObject:key];
  }
  if (kind == MB_GPU3D_SCAN_SAMPLER) {
    return [g3d_samplers containsObject:key] && ![g3d_failed_samplers containsObject:key];
  }
  if (kind == MB_GPU3D_SCAN_TEXTURE) {
    return id > (int32_t)IV_LAYER_TEX_BASE && id <= 0xffffff;
  }
  return 0;
}

int ivr_gpu3d_pass_run(int wid, int target_layer_id, int phys_w, int phys_h, int flags,
                       const uint8_t *pass_bytes, int pass_len) {
  if (!gpu3d_enabled() || target_layer_id <= 0 || target_layer_id > (int)(0xffffffU - IV_LAYER_TEX_BASE) ||
      phys_w <= 0 || phys_w > IV_MAX_SIDE || phys_h <= 0 || phys_h > IV_MAX_SIDE ||
      !pass_bytes || pass_len <= 0 || pass_len > IV_G3D_PASS_MAX)
    return 0;
  if (!iv_gpu3d_target_flags_allowed((uint32_t)flags, g3d_runtime_caps)) return 0;
  if (layer_refuses_write(target_layer_id)) return 0;
  NSNumber *lkey = @(target_layer_id);
  if (![layers_sent containsObject:lkey] && layers_sent.count >= IV_MAX_LAYERS) return 0;
  BOOL want_f16 = (flags & MB_GPU3D_TARGET_FLOAT16) != 0;
  BOOL has_depth = (flags & MB_GPU3D_TARGET_DEPTH) != 0;
  int samples = (flags & MB_GPU3D_TARGET_MSAA_4X) ? 4 : 1;
  BOOL mips = ((flags & MB_GPU3D_TARGET_MIPMAPS) != 0) && (phys_w > 1 || phys_h > 1);
  int exec_fmt = want_f16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM;
  int depth_fmt = has_depth ? MB_GPU3D_FMT_DEPTH32_FLOAT : MB_GPU3D_FMT_NONE;
  size_t bpp = want_f16 ? 8U : 4U;
  size_t est_target = (size_t)phys_w * (size_t)phys_h * bpp;
  if (mips) est_target += (est_target + 2U) / 3U;
  if (est_target > (size_t)sink_live_bytes) return 0;
  if (!g3d_layer_rt_bytes) g3d_layer_rt_bytes = [NSMutableDictionary new];
  if (!g3d_layer_special_target) g3d_layer_special_target = [NSMutableSet new];
  size_t old_rt = g3d_layer_rt_bytes[lkey] ? (size_t)g3d_layer_rt_bytes[lkey].unsignedLongLongValue : 0;
  uint64_t new_rt = mb_gpu3d_calc_rt_mem(phys_w, phys_h, exec_fmt, depth_fmt, samples, 1);
  size_t other_rt = g3d_live_rt_bytes >= old_rt ? (g3d_live_rt_bytes - old_rt) : 0;
  if (other_rt > (size_t)IV_GPU3D_RT_LIVE_BYTES || new_rt > (uint64_t)((size_t)IV_GPU3D_RT_LIVE_BYTES - other_rt))
    return 0;
  int has_cc = 0;
  if (!mb_gpu3d_pass_scan(pass_bytes, (int64_t)pass_len, phys_w, phys_h,
                          depth_fmt, samples, (int32_t)(IV_LAYER_TEX_BASE + target_layer_id),
                          &has_cc, guest_g3d_pass_scan_cb, NULL))
    return 0;
  NSData *blob = [NSData dataWithBytes:pass_bytes length:(size_t)pass_len];
  if (!blob) return 0;
  iv_op op = {
      .kind = IV_OP_G3D_PASS,
      .u.g3d_pass = {
          .layer = (uint32_t)target_layer_id, .width = (uint32_t)phys_w, .height = (uint32_t)phys_h,
          .flags = (uint32_t)flags, .length = (uint32_t)pass_len, .data = blob.bytes,
      },
  };
  if (!queue_op(&op, blob)) return 0;
  g3d_live_rt_bytes = (g3d_live_rt_bytes >= old_rt ? (g3d_live_rt_bytes - old_rt) : 0) + (size_t)new_rt;
  if (new_rt > 0) g3d_layer_rt_bytes[lkey] = @(new_rt);
  else [g3d_layer_rt_bytes removeObjectForKey:lkey];
  if (want_f16 || mips) [g3d_layer_special_target addObject:lkey];
  else [g3d_layer_special_target removeObject:lkey];
  if (has_cc) clear_layer_owed_reset(target_layer_id);
  [layers_sent addObject:lkey];
  schedule_any(wid);
  return 1;
}

void ivr_gpu3d_reset(int wid) {
  if (!gpu3d_enabled()) return;
  [g3d_buffers removeAllObjects];
  g3d_live_buffer_bytes = 0;
  [g3d_layer_rt_bytes removeAllObjects];
  [g3d_layer_special_target removeAllObjects];
  g3d_live_rt_bytes = 0;
  [g3d_samplers removeAllObjects];
  [g3d_pipelines removeAllObjects];
  [g3d_failed_buffers removeAllObjects];
  [g3d_failed_samplers removeAllObjects];
  [g3d_failed_pipelines removeAllObjects];
  iv_op op = {.kind = IV_OP_G3D_RESET};
  if (queue_op(&op, nil)) {
    if (next_op_seq > g3d_reset_seq) g3d_reset_seq = next_op_seq;
    schedule_any(wid);
  }
}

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
  iv_op ops_buf[IV_MAX_OPS];
  uint32_t op_count = 0;
  uint64_t ops_first_seq = 0;
  if (shader_enabled() && unacked_ops.count) {
    unsigned compile_units = 0;
    ops_first_seq = unacked_ops[0]->seq;
    for (IVQueuedOp *item in unacked_ops) {
      if (op_count >= IV_MAX_OPS) break;
      unsigned units = (item->op.kind == IV_OP_PROGRAM) ? 1U :
                       (item->op.kind == IV_OP_G3D_PIPELINE) ? (unsigned)IV_G3D_PIPELINE_COMPILE_UNITS : 0U;
      if (units && compile_units + units > IV_MAX_COMPILE_PER_PACKET) break;
      compile_units += units;
      ops_buf[op_count++] = item->op;
    }
  }
  NSSet<NSNumber *> *op_missing = nil;
  NSSet *missing = pin_images_with_ops(s, data, count, !lost, ops_buf, op_count, &op_missing);
  if (lost) {
    free(storage);
    result = IV_LIMIT;
    return;
  }
  result = bind_images(s, missing, op_missing, packet);
  if (result != IV_OK) {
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
  if ([owed_surfaces containsObject:@(s->wid)]) {
    frame.damage_count = 0;
  }
  if (sink.abi_version >= IV_WIRE_V2) {
    frame.op_count = op_count;
    frame.ops_first_seq = op_count ? ops_first_seq : 0;
    frame.ops = op_count ? ops_buf : NULL;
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
    if (frame.op_count > 0) {
      if (frame.op_count == 1 && unacked_ops.count > 0) {
        IVQueuedOp *head = unacked_ops[0];
        uint32_t hol_layer = 0;
        size_t head_scene_bytes = 168U + (size_t)frame.damage_count * 16U +
                                  (size_t)frame.instance_count * IV_INSTANCE_FLOATS * 4U +
                                  head->wire_bytes;
        if (head_scene_bytes > (size_t)IV_MAX_BYTES &&
            head->seq > sent_op_seq && is_layer_write_op(&head->op, &hol_layer, NULL)) {
          iv_op drop = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = hol_layer}};
          size_t dbytes = op_wire_size(&drop);
          unacked_op_bytes = unacked_op_bytes - head->wire_bytes + dbytes;
          head->op = drop;
          head->source = nil;
          head->wire_bytes = dbytes;
          ops_buf[0] = drop;
          IVBlockedLayer *b = block_layer(hol_layer, NO);
          if (b && head->seq > layer_event_seq) {
            b->owed_reset = YES;
            b->settle_at_ms = b->until_ms + layer_refusal_grace_ms();
            request_reset(b->settle_at_ms);
          }
          retrying = YES;
          continue;
        }
      }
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
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
    return;
  }
  s->image_drops = 0;
  drawing = nil;
  s->slots[lease.slot] = lease;
  s->slot_ticket[lease.slot] = frame.ticket;
  s->discarded[lease.slot] = NO;
  if (!sink.packet(sink.context, &lease, packet, length)) {
    iv_remote_retire(&lease, IV_CANCELED);
    result = IV_NO_SPACE;
    diagnose(s, IV_DIAG_ENCODE_FAILED, result, 0);
  } else {
    s->atlas_retry = NO;
    if (sent_ops > 0 && unacked_ops.count >= sent_ops) {
      uint64_t last_sent = unacked_ops[sent_ops - 1]->seq;
      if (last_sent > sent_op_seq) sent_op_seq = last_sent;
      epoch_ops_sent = YES;
    }
    if (sent_ops < unacked_ops.count) {
      NSNumber *wkey = @(s->wid);
      BOOL newly_owed = ![owed_surfaces containsObject:wkey];
      [owed_surfaces addObject:wkey];
      if (newly_owed) {
        owed_idle_fires = 0;
        owed_last_acked_seq = acked_op_seq;
        owed_timer_armed = NO;
        ++owed_timer_gen;
      }
      arm_owed_timer();
    } else {
      [owed_surfaces removeObject:@(s->wid)];
    }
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
  flush_reset_tail();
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
