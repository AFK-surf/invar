#include "iv_gpu.h"

// Only the geometry helpers are used here. Keep the retained-group API local
// when linking alongside the standalone host.
static inline int32_t mb_host_groups_here(void);
static inline void mb_host_group_drop(int32_t);
static inline void mb_host_group_set(int32_t, const float *, const double *, int32_t);
static inline int32_t mb_groups_floats(float *, const float *, int32_t);
static inline int32_t mb_host_ways_here(void);
static inline void mb_host_group_way(int32_t, const double *, int32_t);
static inline void mb_host_self_drive(double, const float *, int32_t);
#include "../native/groups.h"
#import "../native/apple.h"

static id<MTLTexture> intermediate(MTLTextureDescriptor *td);
static iv_result pass_error;

static inline id checked_encoder(id encoder) {
  if (!encoder && pass_error == IV_OK) pass_error = IV_NEED_FULL;
  return encoder;
}

#define MB_CORE_ENCODER(e) checked_encoder(e)
#define MB_REMOTE_UPLOAD 1
#define MB_CORE_TEXTURE(td) intermediate(td)
#import "../native/apple_metal_core.h"
#include "iv_g3d_late.h"

_Static_assert(IV_INSTANCE_FLOATS == MB_INST && MB_GROUP_INST == MB_INST, "instance layout");
_Static_assert(IV_LAYER_TEX_BASE == MB_LAYER_TEX, "layer texture base");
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
               IV_G3D_TARGET_MIPMAPS == MB_GPU3D_TARGET_MIPMAPS &&
               IV_G3D_TARGET_DEPTH_ONLY == MB_GPU3D_TARGET_DEPTH_ONLY,
               "wire 3D target flag bits must match gpu3d_exec.h");

static NSDictionary *at_layers;
static uint32_t at_backdrop_id;
static id<MTLTexture> at_backdrop_tex;

static id<MTLTexture> resolve_tex(int tid, NSDictionary *textures, NSDictionary *layers,
                                  uint32_t backdrop_id, id<MTLTexture> backdrop_tex) {
  if (backdrop_id && (uint32_t)tid == backdrop_id) return backdrop_tex;
  return tid > MB_LAYER_TEX ? layers[@(tid)] : textures[@(tid)];
}

static id<MTLTexture> tex_of(int tid) {
  return resolve_tex(tid, at_texs, at_layers, at_backdrop_id, at_backdrop_tex);
}

typedef NSMutableDictionary<NSNumber *, id<MTLTexture>> IVTextures;
typedef NSMutableDictionary<NSNumber *, IVCustomShader *> IVPrograms;
typedef NSHashTable<id<MTLResource>> IVUses;

@interface IVOpFailure : NSObject {
@public
  iv_op_fail_reason reason;
  uint32_t seq_lo;
  uint32_t layer_id;
  uint32_t aux;
}
@end
@implementation IVOpFailure
@end

@interface IVG3dStagingEntry : NSObject {
@public
  NSMutableData *data;
  uint32_t usage;
  uint32_t total_length;
}
@end
@implementation IVG3dStagingEntry
@end

@interface IVG3dStagingUndo : NSObject {
@public
  BOOL had_entry;
  IVG3dStagingEntry *old_entry;
  size_t old_received;
}
@end
@implementation IVG3dStagingUndo
@end

@interface IVG3dPipeDesc : NSObject {
@public
  int64_t handle;
  NSData *desc;
}
@end
@implementation IVG3dPipeDesc
@end

@interface IVG3dTx : NSObject {
@public
  BOOL has_snap;
  mb_gpu3d_tables_snapshot snap;
  NSMutableArray<NSNumber *> *created_bufs;
  NSMutableArray<NSNumber *> *created_samps;
  NSMutableArray<NSNumber *> *created_pipes;
  NSMutableArray<NSNumber *> *pending_destroy_bufs;
  NSMutableArray<NSNumber *> *pending_destroy_samps;
  NSMutableArray<NSNumber *> *pending_destroy_pipes;
  size_t pending_destroy_bytes;
  size_t undo_live_buf_bytes;
  NSMutableDictionary<NSNumber *, NSNumber *> *undo_buf_sizes;
  size_t undo_staging_bytes;
  NSMutableDictionary<NSNumber *, IVG3dStagingUndo *> *staging_undo;
  NSMutableArray<IVG3dStagingEntry *> *deferred_staging;
  NSMutableArray<NSNumber *> *touched_g3d_layers;
}
@end
@implementation IVG3dTx
@end

typedef struct {
  IVUses *uses;
  size_t bytes;
} IVPending;

typedef struct {
  id<MTLCommandBuffer> buffer;
  id<MTLTexture> target;
  id<MTLBuffer> instances;
  uint64_t serial;
  __weak id<MTLTexture> previous;
  IVUses *uses;
  int readback;
  unsigned readback_tok;
  BOOL has_op_undo;
  BOOL report_on_commit;
  IVTextures *undo_layers;
  IVPrograms *undo_programs;
  size_t undo_layer_bytes;
  uint64_t undo_ops_applied;
  uint64_t undo_redraw_gen;
  NSMutableArray<IVOpFailure *> *pending_fails;
  IVG3dTx *g3d_tx;
} IVSlot;

typedef struct {
  iv_base base;
  IVTextures *textures;
  IVSlot slot[IV_SLOTS];
  uint64_t last;
  uint64_t seen_redraw_gen;
  size_t bytes;
  float scale;
} IVSurface;

struct iv_gpu {
  id<MTLCommandQueue> queue;
  id<MTLTexture> blank;
  NSHashTable<id<MTLTexture>> *intermediates;
  uint64_t epoch, instance;
  uint32_t abi_version, capabilities, gpu3d_caps;
  uint64_t ops_applied, content_lost, redraw_gen, fail_total;
  uint64_t last_reported_ops, last_reported_lost;
  uint32_t last_reported_g3d_caps;
  BOOL report_dirty, report_overflow;
  NSMutableArray<IVOpFailure *> *report_fails;
  IVTextures *layers;
  IVPrograms *programs;
  size_t layer_bytes;
  size_t bytes, pending, live_bytes;
  NSMapTable<id<MTLResource>, NSNumber *> *leases;
  const mb_gpu3d_host_api *g3d_real_api;
  mb_gpu3d_host_api g3d_wrapped_api;
  mb_gpu3d_exec g3d_exec;
  BOOL g3d_ready;
  iv_late g3d_late;
  int64_t g3d_last_rc;
  IVG3dTx *g3d_active_tx;
  size_t g3d_live_buf_bytes;
  size_t g3d_staging_bytes;
  size_t g3d_pending_destroy_bytes;
  NSMutableDictionary<NSNumber *, NSNumber *> *g3d_buf_sizes;
  NSMutableDictionary<NSNumber *, NSNumber *> *g3d_handle_bytes;
  NSMutableDictionary<NSNumber *, IVG3dStagingEntry *> *g3d_staging;
  NSMutableDictionary<NSNumber *, IVG3dPipeDesc *> *g3d_pipe_descs;
  IVSurface surfaces[MB_WINS];
};

#ifdef IV_METAL_TEST_STATS
static BOOL test_force_retire_error;
static BOOL test_poison_fresh_mesh_dst;
static uint32_t test_quota_stops;
#endif

static iv_gpu *service;
static IVSurface *capture_owner;

static IVSurface *find_surface(iv_gpu *gpu, uint32_t surface) {
  if (!gpu || service != gpu || !surface) return NULL;
  for (int i = 0; i < MB_WINS; ++i)
    if (gpu->surfaces[i].base.surface == surface) return &gpu->surfaces[i];
  return NULL;
}

static MBRenderWin *state(IVSurface *s) { return &render_wins[s - service->surfaces]; }

static int busy(IVSurface *s) {
  for (int i = 0; i < IV_SLOTS; ++i)
    if (s->slot[i].buffer) return 1;
  return 0;
}

static void reset_surface(IVSurface *s) {
  MBRenderWin *w = state(s);
  ad_forget(w);
  w->ad_cur = w->veil_cur = 0;
  for (int i = 0; i < 2; ++i) w->ad_tex[i] = w->veil_tex[i] = nil;
  w->ad_peak_tex = nil;
  s->base.serial = 0;
  service->bytes -= s->bytes;
  s->bytes = 0;
  s->textures = nil;
  if (capture_owner == s) {
    slots_invalidate();
    capture_owner = NULL;
  }
}

static void clear_service_gpu_objects(iv_gpu *gpu) {
  if (!gpu) return;
  gpu->bytes -= gpu->layer_bytes;
  gpu->layer_bytes = 0;
  gpu->layers = nil;
  gpu->programs = nil;
  if (gpu->g3d_ready) {
    // All slots are retired before destroy; pending_destroy must be empty before closing device.
    assert(gpu->g3d_pending_destroy_bytes == 0);
    gpu->g3d_active_tx = nil;
    iv_late_clear(&gpu->g3d_late);
    mb_gpu3d_exec_clear(&gpu->g3d_exec);
    mb_gpu3d_exec_reset(&gpu->g3d_exec);
    gpu->g3d_ready = NO;
  }
  gpu->gpu3d_caps = 0;
  gpu->g3d_live_buf_bytes = 0;
  gpu->g3d_staging_bytes = 0;
  gpu->g3d_pending_destroy_bytes = 0;
  gpu->g3d_buf_sizes = nil;
  gpu->g3d_handle_bytes = nil;
  gpu->g3d_staging = nil;
  gpu->g3d_pipe_descs = nil;
  slots_invalidate();
}

static int64_t g3d_wrap_buffer_new(int64_t dev_h, int usage, const void *data, int64_t len, char **err) {
  int64_t h = service->g3d_real_api->buffer_new(dev_h, usage, data, len, err);
  if (h < 0) {
    service->g3d_last_rc = h;
  } else if (h > 0) {
    service->g3d_handle_bytes[@(h)] = @((uint64_t)len);
    if (service->g3d_active_tx) [service->g3d_active_tx->created_bufs addObject:@(h)];
  }
  return h;
}

static void g3d_wrap_buffer_destroy(int64_t dev_h, int64_t h) {
  if (h <= 0) return;
  if (service && service->g3d_active_tx) {
    [service->g3d_active_tx->pending_destroy_bufs addObject:@(h)];
    size_t sz = service->g3d_handle_bytes[@(h)].unsignedLongLongValue;
    service->g3d_active_tx->pending_destroy_bytes += sz;
    service->g3d_pending_destroy_bytes += sz;
  } else if (service && service->g3d_real_api) {
    service->g3d_real_api->buffer_destroy(dev_h, h);
    [service->g3d_handle_bytes removeObjectForKey:@(h)];
  }
}

static int64_t g3d_wrap_sampler_new(int64_t dev_h, int ws, int wt, int mag, int min, int cmp, char **err) {
  int64_t h = service->g3d_real_api->sampler_new(dev_h, ws, wt, mag, min, cmp, err);
  if (h < 0) {
    service->g3d_last_rc = h;
  } else if (h > 0 && service->g3d_active_tx) {
    [service->g3d_active_tx->created_samps addObject:@(h)];
  }
  return h;
}

static void g3d_wrap_sampler_destroy(int64_t dev_h, int64_t h) {
  if (h <= 0) return;
  if (service && service->g3d_active_tx) {
    [service->g3d_active_tx->pending_destroy_samps addObject:@(h)];
  } else if (service && service->g3d_real_api) {
    service->g3d_real_api->sampler_destroy(dev_h, h);
  }
}

static int64_t g3d_wrap_pipeline_new(int64_t dev_h, const void *desc, int64_t len, char **err) {
  int64_t h = service->g3d_real_api->pipeline_new(dev_h, desc, len, err);
  if (h < 0) {
    service->g3d_last_rc = h;
  } else if (h > 0 && service->g3d_active_tx) {
    [service->g3d_active_tx->created_pipes addObject:@(h)];
  }
  return h;
}

static void g3d_wrap_pipeline_destroy(int64_t dev_h, int64_t h) {
  if (h <= 0) return;
  if (service && service->g3d_active_tx) {
    [service->g3d_active_tx->pending_destroy_pipes addObject:@(h)];
  } else if (service && service->g3d_real_api) {
    service->g3d_real_api->pipeline_destroy(dev_h, h);
  }
}

static int64_t g3d_wrap_rt_wrap(int64_t dev_h, const mb_gpu3d_host_texture *color, int depth_fmt, int samples,
                                char **err) {
  int64_t h = service->g3d_real_api->rt_wrap(dev_h, color, depth_fmt, samples, err);
  if (h < 0) service->g3d_last_rc = h;
  return h;
}

static int64_t g3d_wrap_texture_wrap(int64_t dev_h, const mb_gpu3d_host_texture *tex, char **err) {
  int64_t h = service->g3d_real_api->texture_wrap(dev_h, tex, err);
  if (h < 0) service->g3d_last_rc = h;
  return h;
}

static int g3d_wrap_render_pass_host(int64_t dev_h, int64_t rt, const void *pass, int64_t len, void *cmd, char **err) {
  int rc = service->g3d_real_api->render_pass_host(dev_h, rt, pass, len, cmd, err);
  if (rc < 0) service->g3d_last_rc = rc;
  return rc;
}

static void g3d_tx_free_snap(IVG3dTx *tx) {
  if (!tx || !tx->has_snap) return;
  mb_gpu3d_map_free(&tx->snap.buffers);
  mb_gpu3d_map_free(&tx->snap.samplers);
  mb_gpu3d_map_free(&tx->snap.pipelines);
  memset(&tx->snap, 0, sizeof(tx->snap));
  tx->has_snap = NO;
}

static void g3d_tx_commit(iv_gpu *gpu, IVG3dTx *tx) {
  if (!gpu || !tx) return;
  if (gpu->g3d_ready && gpu->g3d_real_api && gpu->g3d_exec.dev > 0) {
    int64_t dev_h = gpu->g3d_exec.dev;
    for (NSNumber *hn in tx->pending_destroy_bufs) {
      int64_t h = hn.longLongValue;
      gpu->g3d_real_api->buffer_destroy(dev_h, h);
      [gpu->g3d_handle_bytes removeObjectForKey:hn];
    }
    for (NSNumber *hn in tx->pending_destroy_samps) {
      gpu->g3d_real_api->sampler_destroy(dev_h, hn.longLongValue);
    }
    for (NSNumber *hn in tx->pending_destroy_pipes) {
      gpu->g3d_real_api->pipeline_destroy(dev_h, hn.longLongValue);
    }
  }
  if (gpu->g3d_pending_destroy_bytes >= tx->pending_destroy_bytes)
    gpu->g3d_pending_destroy_bytes -= tx->pending_destroy_bytes;
  else
    gpu->g3d_pending_destroy_bytes = 0;
  // Clear created_* WITHOUT destroying them (they remain live).
  [tx->created_bufs removeAllObjects];
  [tx->created_samps removeAllObjects];
  [tx->created_pipes removeAllObjects];
  [tx->pending_destroy_bufs removeAllObjects];
  [tx->pending_destroy_samps removeAllObjects];
  [tx->pending_destroy_pipes removeAllObjects];
  [tx->deferred_staging removeAllObjects];
  [tx->staging_undo removeAllObjects];
  g3d_tx_free_snap(tx);
}

static void g3d_tx_rollback(iv_gpu *gpu, IVG3dTx *tx) {
  if (!gpu || !tx) return;
  if (tx->has_snap) {
    mb_gpu3d_exec_tables_restore(&gpu->g3d_exec, &tx->snap);
    tx->has_snap = NO;
  }
  if (gpu->g3d_ready && gpu->g3d_real_api && gpu->g3d_exec.dev > 0) {
    int64_t dev_h = gpu->g3d_exec.dev;
    for (NSNumber *hn in tx->created_bufs) {
      int64_t h = hn.longLongValue;
      gpu->g3d_real_api->buffer_destroy(dev_h, h);
      [gpu->g3d_handle_bytes removeObjectForKey:hn];
    }
    for (NSNumber *hn in tx->created_samps) {
      gpu->g3d_real_api->sampler_destroy(dev_h, hn.longLongValue);
    }
    for (NSNumber *hn in tx->created_pipes) {
      gpu->g3d_real_api->pipeline_destroy(dev_h, hn.longLongValue);
    }
    for (NSNumber *lid in tx->touched_g3d_layers) {
      mb_gpu3d_exec_invalidate_layer(&gpu->g3d_exec, lid.intValue);
    }
  }
  if (gpu->g3d_pending_destroy_bytes >= tx->pending_destroy_bytes)
    gpu->g3d_pending_destroy_bytes -= tx->pending_destroy_bytes;
  else
    gpu->g3d_pending_destroy_bytes = 0;
  gpu->g3d_live_buf_bytes = tx->undo_live_buf_bytes;
  if (tx->undo_buf_sizes) gpu->g3d_buf_sizes = tx->undo_buf_sizes;
  gpu->g3d_staging_bytes = tx->undo_staging_bytes;
  for (NSNumber *id_key in tx->staging_undo) {
    IVG3dStagingUndo *u = tx->staging_undo[id_key];
    if (u->had_entry && u->old_entry) {
      u->old_entry->data.length = u->old_received;
      gpu->g3d_staging[id_key] = u->old_entry;
    } else {
      [gpu->g3d_staging removeObjectForKey:id_key];
    }
  }
  // Clear pending_destroy_* WITHOUT destroying them (restored tables still reference them).
  [tx->created_bufs removeAllObjects];
  [tx->created_samps removeAllObjects];
  [tx->created_pipes removeAllObjects];
  [tx->pending_destroy_bufs removeAllObjects];
  [tx->pending_destroy_samps removeAllObjects];
  [tx->pending_destroy_pipes removeAllObjects];
  [tx->deferred_staging removeAllObjects];
  [tx->staging_undo removeAllObjects];
}

static BOOL g3d_rc_is_content(int64_t rc) {
  // PION_GPU_E_INVALID_ARGUMENT (-4), SHADER_COMPILE (-5), PIPELINE_LINK (-6).
  return rc == -4 || rc == -5 || rc == -6;
}

iv_result iv_gpu_bind(iv_gpu *gpu, uint32_t surface, uint64_t generation) {
  if (iv_in_wake) return IV_BUSY;
  if (!gpu || gpu != service || !surface || !generation) return IV_INVALID;
  IVSurface *s = find_surface(gpu, surface);
  if (s) {
    if (generation == s->base.generation) return IV_OK;
    if (generation < s->base.generation) return IV_STALE;
    if (busy(s)) return IV_NO_SPACE;
    reset_surface(s);
    *s = (IVSurface){0};
    s->base = (iv_base){gpu->epoch, generation, 0, surface, 0, gpu->capabilities, gpu->abi_version};
    return IV_OK;
  }
  for (int i = 0; i < MB_WINS; ++i) {
    s = &gpu->surfaces[i];
    if (s->base.surface) continue;
    s->base = (iv_base){gpu->epoch, generation, 0, surface, 0, gpu->capabilities, gpu->abi_version};
    return IV_OK;
  }
  return IV_NO_SPACE;
}

iv_result iv_gpu_unbind(iv_gpu *gpu, uint32_t surface, uint64_t generation) {
  if (iv_in_wake) return IV_BUSY;
  IVSurface *s = find_surface(gpu, surface);
  if (!s || generation != s->base.generation) return IV_STALE;
  if (busy(s)) return IV_NO_SPACE;
  reset_surface(s);
  *s = (IVSurface){0};
  return IV_OK;
}

iv_result iv_gpu_destroy(iv_gpu *gpu) {
  if (iv_in_wake) return IV_BUSY;
  if (!gpu || gpu != service) return IV_INVALID;
  for (int i = 0; i < MB_WINS; ++i)
    if (busy(&gpu->surfaces[i])) return IV_NO_SPACE;
  iv_wake_end(gpu);
  for (int i = 0; i < MB_WINS; ++i) {
    reset_surface(&gpu->surfaces[i]);
    for (int j = 0; j < MB_AD_RB_N; ++j) {
      render_wins[i].ad_rb[j] = nil;
      render_wins[i].ad_rb_tex[j] = nil;
    }
  }
  clear_service_gpu_objects(gpu);
  glass_free_shared();
  free(donor_of_buf);
  donor_of_buf = NULL;
  donor_of_cap = 0;
  free(under_now);
  under_now = NULL;
  under_now_cap = under_now_n = 0;
  // Warmup jobs still use dev and publish into kpipe until the group drains.
  dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
  for (int i = 0; i < MB_KINDS; ++i) {
    kpipe[i] = nil;
    atomic_store(&kpipe_state[i], 0);
  }
  mpipe = rpipe_off = rpipe_rect = rpipe_rect_off = rpipe_ui = rpipe_ui_off = nil;
  hpipe = hopipe = fpipe = ppipe = ppipe_deep = cpipe = csub_bgra = csub_rgba = csub_deep = nil;
  csub_mask = adpipe = adpeakpipe = veilpipe = nil;
  apple_mesh_reset_pipes();
  atlas = catlas = stand_tex = stand_catlas = nil;
  kinds_made = nil;
  shader_lib = nil;
  dev = nil;
  *gpu = (iv_gpu){0};
  free(gpu);
  service = NULL;
  return IV_OK;
}

iv_result iv_gpu_create(const iv_gpu_device *d, iv_gpu **out) {
  if (iv_in_wake) return IV_BUSY;
  if (!d || !out || d->struct_size < offsetof(iv_gpu_device, gpu3d_api) || !d->epoch) return IV_INVALID;
  uint64_t live_bytes = IV_GPU_LIVE_BYTES;
  if (d->struct_size >= offsetof(iv_gpu_device, live_bytes) + sizeof(d->live_bytes) && d->live_bytes != 0) {
    if (d->live_bytes < (uint64_t)IV_GPU_LIVE_BYTES || d->live_bytes > (uint64_t)IV_GPU_LIVE_BYTES_MAX)
      return IV_INVALID;
    live_bytes = d->live_bytes;
  }
  if (d->backend != IV_GPU_METAL || (d->abi_version != IV_WIRE_V1 && d->abi_version != IV_WIRE_V2))
    return IV_UNSUPPORTED;
  uint32_t allowed_caps = d->abi_version == IV_WIRE_V2
                              ? (IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D | IV_CAP_IMPORT)
                              : IV_CAP_BACKDROP;
  if (d->capabilities & ~allowed_caps) return IV_UNSUPPORTED;
  if ((d->capabilities & (IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_IMPORT)) && !(d->capabilities & IV_CAP_SHADER))
    return IV_UNSUPPORTED;
  if ((d->capabilities & IV_CAP_GPU3D) &&
      (d->capabilities & (IV_CAP_SHADER | IV_CAP_LAYER)) != (IV_CAP_SHADER | IV_CAP_LAYER))
    return IV_UNSUPPORTED;
  if (service) return IV_NO_SPACE;
  id<MTLDevice> device = (__bridge id<MTLDevice>)d->native.metal.device;
  id<MTLCommandQueue> q = (__bridge id<MTLCommandQueue>)d->native.metal.queue;
  if (!device || q.device != device) return IV_INVALID;
  service = calloc(1, sizeof(*service));
  if (!service) return IV_NO_SPACE;
  dev = device;
  service->queue = q;
  service->epoch = d->epoch;
  arc4random_buf(&service->instance, sizeof(service->instance));
  if (!service->instance) service->instance = 1;
  service->abi_version = d->abi_version;
  service->capabilities = d->capabilities;
  service->live_bytes = (size_t)live_bytes;
  service->report_fails = [NSMutableArray new];
  kinds_made = dispatch_group_create();
  service->intermediates = [NSHashTable hashTableWithOptions:NSPointerFunctionsWeakMemory |
                                                            NSPointerFunctionsObjectPointerPersonality];
  service->leases = [NSMapTable mapTableWithKeyOptions:NSPointerFunctionsObjectPointerPersonality
                                         valueOptions:NSPointerFunctionsStrongMemory];
  if (!service->intermediates || !service->leases) {
    iv_gpu_destroy(service);
    return IV_NO_SPACE;
  }
  pass_error = IV_OK;
  if (!prepare_pipelines() || !mpipe || !hpipe || !hopipe || !fpipe || !ppipe || !ppipe_deep || !cpipe ||
      !kpipe[4] || !csub_mask || !csub_bgra || !csub_rgba || !csub_deep || !adpipe || !adpeakpipe || !veilpipe ||
      !atlas || !stand_tex || !stand_catlas) {
    iv_gpu_destroy(service);
    return IV_UNSUPPORTED;
  }
  service->blank = atlas;
  atlas = nil;
  service->g3d_buf_sizes = [NSMutableDictionary new];
  service->g3d_handle_bytes = [NSMutableDictionary new];
  service->g3d_staging = [NSMutableDictionary new];
  service->g3d_pipe_descs = [NSMutableDictionary new];
  if (d->capabilities & IV_CAP_GPU3D) {
    service->report_dirty = YES;
    const mb_gpu3d_host_api *raw_api =
        d->struct_size >= offsetof(iv_gpu_device, gpu3d_api) + sizeof(d->gpu3d_api)
            ? (const mb_gpu3d_host_api *)d->gpu3d_api : NULL;
    if (raw_api && mb_gpu3d_api_valid(raw_api)) {
      service->g3d_real_api = raw_api;
      mb_gpu3d_api_copy_without_jobs(&service->g3d_wrapped_api, raw_api);
      service->g3d_wrapped_api.buffer_new = g3d_wrap_buffer_new;
      service->g3d_wrapped_api.buffer_destroy = g3d_wrap_buffer_destroy;
      service->g3d_wrapped_api.sampler_new = g3d_wrap_sampler_new;
      service->g3d_wrapped_api.sampler_destroy = g3d_wrap_sampler_destroy;
      service->g3d_wrapped_api.pipeline_new = g3d_wrap_pipeline_new;
      service->g3d_wrapped_api.pipeline_destroy = g3d_wrap_pipeline_destroy;
      service->g3d_wrapped_api.rt_wrap = g3d_wrap_rt_wrap;
      service->g3d_wrapped_api.texture_wrap = g3d_wrap_texture_wrap;
      service->g3d_wrapped_api.render_pass_host = g3d_wrap_render_pass_host;
      if (mb_gpu3d_exec_init(&service->g3d_exec, &service->g3d_wrapped_api, MB_GPU3D_HOST_METAL,
                             (__bridge void *)device, NULL, MB_GPU3D_FMT_BGRA8_UNORM, MB_LAYER_TEX)) {
        service->g3d_ready = YES;
        uint32_t raw_caps = (uint32_t)mb_gpu3d_exec_caps_bits(&service->g3d_exec);
        // Report only capability bits proven end-to-end over the remote channel.
        // MB_GPU3D_CAP_DEPTH_SAMPLE and MB_GPU3D_CAP_DEPTH_RESOLVE_4X stay masked because
        // depth attachments are internal to the executor and not exposed as sampleable layers.
        service->gpu3d_caps = raw_caps & (uint32_t)(MB_GPU3D_CAP_SUPPORTED | MB_GPU3D_CAP_MSAA_4X |
                                                    MB_GPU3D_CAP_FLOAT_TARGETS | MB_GPU3D_CAP_FLOAT_MSAA |
                                                    MB_GPU3D_CAP_BGRA8_TARGETS);
        if ((service->gpu3d_caps & MB_GPU3D_CAP_SUPPORTED) &&
            iv_late_begin(&service->g3d_late, raw_api, &service->g3d_exec, apple_gpu3d_spawn)) {
          service->gpu3d_caps |= IV_G3D_CAP_LATE_PIPELINES;
          if (d->struct_size >= offsetof(iv_gpu_device, wake_ctx) + sizeof(d->wake_ctx) && d->wake)
            iv_wake_begin(service, d->wake, d->wake_ctx);
        }
      }
    }
  }
  // kind_pipe uses the general pipeline until each remaining specialization is ready.
  for (int i = 0; i < MB_KINDS; ++i) if (has_own_pipe(i)) kind_pipe_ask(i);
  *out = service;
  return IV_OK;
}

uint32_t iv_gpu_gpu3d_caps(const iv_gpu *gpu) {
  if (!gpu || gpu != service) return 0;
  return gpu->gpu3d_caps;
}

enum { MAX_TEXTURES = IV_MAX_TEXTURES, MAX_PROGRAMS = IV_MAX_PROGRAMS };

static size_t cost(id<MTLResource> r) {
  return r.allocatedSize;
}

// Count retired pool entries still held by a command buffer. Only allocations
// walk the weak table, never a hit in the shared capture or blur caches.
static id<MTLTexture> intermediate(MTLTextureDescriptor *td) {
  if (pass_error != IV_OK) return nil;
  size_t room = service->live_bytes;
  for (id<MTLTexture> t in service->intermediates) room -= cost(t);
  size_t bpp = td.pixelFormat == MTLPixelFormatRGBA16Float ? 8 : td.pixelFormat == MTLPixelFormatR8Unorm ? 1 : 4;
  if (td.width && td.height && td.arrayLength && td.width <= room / bpp / td.height / td.arrayLength) {
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    if (!t) {
      pass_error = IV_NO_SPACE;
      return nil;
    }
    if (cost(t) && cost(t) <= room) {
      [service->intermediates addObject:t];
      return t;
    }
  }
  pass_error = IV_LIMIT;
  return nil;
}

// Stage identities locally. Publish their lease counts only after every pass
// succeeds. Dropping a name never releases a command buffer's reference.
static int track(IVPending *p, id<MTLResource> t) {
  if (!t || [p->uses containsObject:t]) return 1;
  if (![service->leases objectForKey:t]) {
    size_t bytes = cost(t);
    if (!bytes || bytes > service->live_bytes - p->bytes) return 0;
    p->bytes += bytes;
  }
  [p->uses addObject:t];
  return 1;
}

// Same-format views keep the parent texture's tracked dependencies across encoders.
static id<MTLTexture> slice2d(id<MTLTexture> t, NSUInteger i) {
  if (t.textureType == MTLTextureType2D) return t;
  return [t newTextureViewWithPixelFormat:t.pixelFormat textureType:MTLTextureType2D
                                  levels:NSMakeRange(0, 1) slices:NSMakeRange(i, 1)];
}

static iv_result patch(IVTextures *textures, const iv_update *u, size_t *total,
                       IVPending *pending, id<MTLCommandBuffer> cb) {
  NSNumber *key = @(u->id);
  id<MTLTexture> t = textures[key];
  int color = u->id == IV_ATLAS_COLOR;
  int glyph = color || u->id == IV_ATLAS_MASK;
  if (!glyph && u->id > 0xffffff) return IV_INVALID;
  if (u->format == IV_DROP) {
    *total -= cost(t);
    [textures removeObjectForKey:key];
    return IV_OK;
  }
  if (u->format != (u->id == IV_ATLAS_MASK ? IV_R8 : IV_BGRA8_PREMUL)) return IV_INVALID;
  if (!t && textures.count >= MAX_TEXTURES) return IV_LIMIT;
  iv_rect r = u->rect;
  unsigned page = 0, width = r.width, height = r.height, pages = 1;
  if (glyph) {
    unsigned side = color ? MB_ATLAS_COLOR_SIDE : MB_ATLAS_SIDE;
    page = r.y / side;
    r.y %= side;
    if (page >= MB_ATLAS_PAGES_MOST || r.x + r.width > side || r.y + r.height > side) return IV_INVALID;
    pages = MAX(page + 1, (unsigned)t.arrayLength);
    width = MAX((unsigned)atlas_initial_side((int)side, (int)pages), (unsigned)t.width);
    while (r.x + r.width > width || r.y + r.height > width) width *= 2;
    height = width;
  } else if (t) {
    width = (unsigned)t.width;
    height = (unsigned)t.height;
  }
  if (r.x + r.width > width || r.y + r.height > height) return IV_INVALID;
  unsigned bpp = u->format == IV_R8 ? 1 : 4;
  if (!track(pending, t)) return IV_LIMIT;
  if (width != t.width || height != t.height || pages != t.arrayLength) {
    size_t bytes = (size_t)width * height * pages * bpp;
    // A drop cannot refund storage still retained by an encoded copy.
    size_t live = *total - cost(t);
    size_t room = service->live_bytes - MAX(pending->bytes, live);
    if (bytes > room) return IV_LIMIT;
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:bpp == 1 ? MTLPixelFormatR8Unorm : MTLPixelFormatBGRA8Unorm
                                     width:width height:height mipmapped:NO];
    if (glyph) td.textureType = MTLTextureType2DArray;
    td.arrayLength = pages;
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
    id<MTLTexture> next = [dev newTextureWithDescriptor:td];
    if (!next) return IV_NO_SPACE;
    bytes = cost(next);
    if (bytes > room || !track(pending, next)) return IV_LIMIT;
    *total = live + bytes;
    for (NSUInteger i = 0; i < t.arrayLength; ++i) {
      if (!copy_rect_render(cb, slice2d(t, i), 0, 0, (int)t.width, (int)t.height,
                            slice2d(next, i), 0, 0, YES, NO)) return IV_NO_SPACE;
    }
    textures[key] = t = next;
  }
  // Only the fresh staging texture is CPU-written. Earlier frames may still read the destination.
  MTLTextureDescriptor *stage = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:t.pixelFormat width:r.width height:r.height mipmapped:NO];
  stage.storageMode = MTLStorageModeShared;
  stage.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> src = intermediate(stage);
  if (!src) return pass_error;
  [src replaceRegion:MTLRegionMake2D(0, 0, r.width, r.height) mipmapLevel:0
           withBytes:u->pixels bytesPerRow:r.width * bpp];
  if (!copy_rect_render(cb, src, 0, 0, r.width, r.height, slice2d(t, page), r.x, r.y, NO, NO))
    return IV_NO_SPACE;
  return pass_error;
}

static int aliases(id<MTLTexture> a, id<MTLTexture> b) {
  if (!a || !b) return 0;
  while (a.parentTexture) a = a.parentTexture;
  while (b.parentTexture) b = b.parentTexture;
  if (a == b || (a.buffer && a.buffer == b.buffer)) return 1;
  return a.iosurface && a.iosurface == b.iosurface;
}

static int sampled(id<MTLTexture> t) {
  return t && t.device == dev && t.textureType == MTLTextureType2D && !t.framebufferOnly &&
         t.hazardTrackingMode != MTLHazardTrackingModeUntracked &&
         t.pixelFormat == MTLPixelFormatBGRA8Unorm && (!t.usage || (t.usage & MTLTextureUsageShaderRead));
}

static void record_op_failure(NSMutableArray<IVOpFailure *> *out, iv_op_fail_reason reason,
                              uint32_t seq_lo, uint32_t layer_id, uint32_t aux) {
  IVOpFailure *f = [IVOpFailure new];
  f->reason = reason;
  f->seq_lo = seq_lo;
  f->layer_id = layer_id;
  f->aux = aux;
  [out addObject:f];
}

static void report_record(iv_gpu *gpu, IVOpFailure *fail) {
  ++gpu->fail_total;
  if (gpu->report_fails.count < IV_REPORT_MAX_RECORDS) [gpu->report_fails addObject:fail];
  else gpu->report_overflow = YES;
}

static void flush_slot_report(iv_gpu *gpu, IVSlot *slot) {
  if (slot->pending_fails.count) {
    for (IVOpFailure *fail in slot->pending_fails) report_record(gpu, fail);
    slot->pending_fails = nil;
  }
  if (slot->report_on_commit) {
    gpu->report_dirty = YES;
    slot->report_on_commit = NO;
  }
}

static void drop_layer_entry(IVTextures *layers, uint32_t layer_id, size_t *total, size_t *layer_bytes,
                             NSMutableArray<NSNumber *> *touched_layers) {
  NSNumber *tkey = @(MB_LAYER_TEX + layer_id);
  id<MTLTexture> old = layers[tkey];
  if (old) {
    size_t c = cost(old);
    *total -= c;
    *layer_bytes -= c;
    [layers removeObjectForKey:tkey];
  }
  if (service && service->g3d_ready) {
    mb_gpu3d_exec_invalidate_layer(&service->g3d_exec, (int32_t)layer_id);
  }
  [touched_layers addObject:@(layer_id)];
}

static iv_result validate_layer_instances(const float *v, uint32_t n, uint32_t target_tid,
                                          uint32_t op_atlas_gen, uint32_t frame_atlas_gen,
                                          uint32_t backdrop_id, IVTextures *textures, IVTextures *layers) {
  for (uint32_t i = 0; i < n; ++i, v += MB_INST) {
    int kind = (int)v[5];
    float raw_tid = mb_inst_tid(v);
    int tid = (int)raw_tid;
    if (raw_tid != (float)tid) return IV_INVALID;
    if (tid > 0) {
      if ((uint32_t)tid == target_tid || (backdrop_id && (uint32_t)tid == backdrop_id)) return IV_INVALID;
      id<MTLTexture> image = tid > MB_LAYER_TEX ? layers[@(tid)] : textures[@(tid)];
      if (!image && tid <= MB_LAYER_TEX) return IV_INVALID;
    }
    if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {
      if (op_atlas_gen != frame_atlas_gen) return IV_INVALID;
      int color = kind != 11 && v[12] >= MB_ATLAS_COLOR_U;
      id<MTLTexture> t = textures[@(color ? IV_ATLAS_COLOR : IV_ATLAS_MASK)];
      float x = v[12] - (color ? MB_ATLAS_COLOR_U : 0);
      if (!t || x < 0 || v[13] < 0 || v[14] <= 0 || v[15] <= 0 ||
          x + v[14] > t.width || v[13] + v[15] > t.height * t.arrayLength ||
          fmodf(v[13], (float)t.height) + v[15] > t.height) return IV_INVALID;
    }
    if (kind == 6 && (fabsf(v[21]) > IV_MAX_SIDE || fabsf(v[22]) > 16)) return IV_INVALID;
  }
  return IV_OK;
}

static BOOL g3d_tx_ensure(IVG3dTx *tx) {
  if (!tx || !service || !service->g3d_ready) return NO;
  if (tx->has_snap) return YES;
  if (!mb_gpu3d_exec_tables_save(&service->g3d_exec, &tx->snap)) return NO;
  tx->has_snap = YES;
  tx->created_bufs = [NSMutableArray new];
  tx->created_samps = [NSMutableArray new];
  tx->created_pipes = [NSMutableArray new];
  tx->pending_destroy_bufs = [NSMutableArray new];
  tx->pending_destroy_samps = [NSMutableArray new];
  tx->pending_destroy_pipes = [NSMutableArray new];
  tx->undo_live_buf_bytes = service->g3d_live_buf_bytes;
  tx->undo_buf_sizes = [service->g3d_buf_sizes mutableCopy];
  tx->undo_staging_bytes = service->g3d_staging_bytes;
  tx->staging_undo = [NSMutableDictionary new];
  tx->deferred_staging = [NSMutableArray new];
  tx->touched_g3d_layers = [NSMutableArray new];
  service->g3d_active_tx = tx;
  return YES;
}

// What pipeline `id` was made from: the same again is not compiled again.
static void g3d_pipe_keep_desc(uint32_t id, int64_t handle, NSData *desc) {
  if (!desc) return;
  IVG3dPipeDesc *pd = [IVG3dPipeDesc new];
  pd->handle = handle;
  pd->desc = desc;
  service->g3d_pipe_descs[@(id)] = pd;
}

// Takes in the pipelines compiled since. Only while no frame waits for its commit: one given up on puts back the tables
// as they were before it, and an op of it is none of the guest's yet, so nothing may be said of it.
static void g3d_late_arrive(iv_gpu *gpu) {
  uint32_t at = 0;
  iv_late_result done;
  while (iv_late_next(&gpu->g3d_late, &at, gpu->ops_applied, &done)) {
    IVOpFailure *said = [IVOpFailure new];
    said->reason = g3d_rc_is_content(done.rc) ? IV_OP_FAIL_G3D_OBJECT_CONTENT : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
    said->seq_lo = (uint32_t)done.seq;
    said->layer_id = IV_G3D_OBJ_PIPELINE;
    said->aux = done.id;
    if (done.handle > 0) {
      if (mb_gpu3d_map_set(&gpu->g3d_exec.pipelines, (int32_t)done.id, done.handle, NULL)) {
        said->reason = IV_OP_G3D_PIPELINE_READY;
        g3d_pipe_keep_desc(done.id, done.handle, [NSData dataWithBytes:done.desc length:done.len]);
      } else {
        gpu->g3d_real_api->pipeline_destroy(gpu->g3d_exec.dev, done.handle);
      }
    }
    free(done.desc);
    report_record(gpu, said);
  }
}

static void g3d_staging_record_undo(IVG3dTx *tx, NSNumber *key) {
  if (!tx || tx->staging_undo[key]) return;
  IVG3dStagingEntry *cur = service->g3d_staging[key];
  IVG3dStagingUndo *u = [IVG3dStagingUndo new];
  u->had_entry = (cur != nil);
  u->old_entry = cur;
  u->old_received = cur ? cur->data.length : 0;
  tx->staging_undo[key] = u;
}

static void g3d_staging_drop_id(IVG3dTx *tx, uint32_t id) {
  NSNumber *key = @(id);
  IVG3dStagingEntry *cur = service->g3d_staging[key];
  if (!cur) return;
  g3d_staging_record_undo(tx, key);
  if (service->g3d_staging_bytes >= cur->data.length) service->g3d_staging_bytes -= cur->data.length;
  else service->g3d_staging_bytes = 0;
  [tx->deferred_staging addObject:cur];
  [service->g3d_staging removeObjectForKey:key];
}

static void g3d_staging_clear_all(IVG3dTx *tx) {
  NSArray<NSNumber *> *keys = service->g3d_staging.allKeys;
  for (NSNumber *key in keys) {
    IVG3dStagingEntry *cur = service->g3d_staging[key];
    g3d_staging_record_undo(tx, key);
    [tx->deferred_staging addObject:cur];
  }
  [service->g3d_staging removeAllObjects];
  service->g3d_staging_bytes = 0;
}

typedef struct {
  mb_gpu3d_exec *ex;
  IVTextures *layers;
  IVPending *pending;
  BOOL missing_input;
  BOOL pending_ok;
} IVG3dPassLookupCtx;

static int g3d_pass_scan_dev_cb(void *ctx_ptr, int kind, int32_t res_id) {
  IVG3dPassLookupCtx *ctx = (IVG3dPassLookupCtx *)ctx_ptr;
  if (res_id <= 0) return 0;
  if (kind == MB_GPU3D_SCAN_PIPELINE) return mb_gpu3d_map_get(&ctx->ex->pipelines, res_id) > 0;
  if (kind == MB_GPU3D_SCAN_BUFFER) return mb_gpu3d_map_get(&ctx->ex->buffers, res_id) > 0;
  if (kind == MB_GPU3D_SCAN_SAMPLER) return mb_gpu3d_map_get(&ctx->ex->samplers, res_id) > 0;
  if (kind == MB_GPU3D_SCAN_TEXTURE) {
    if (res_id <= (int32_t)IV_LAYER_TEX_BASE || res_id > 0xffffff) return 0;
    id<MTLTexture> t = ctx->layers[@((uint32_t)res_id)];
    if (t && ctx->pending_ok && !track(ctx->pending, t)) ctx->pending_ok = NO;
    return 1;
  }
  return 0;
}

static int g3d_remote_lookup_tex(void *ctx_ptr, int32_t tid, mb_gpu3d_host_texture *out) {
  IVG3dPassLookupCtx *ctx = (IVG3dPassLookupCtx *)ctx_ptr;
  if (!ctx || !out || tid <= (int32_t)IV_LAYER_TEX_BASE || tid > 0xffffff) return 0;
  id<MTLTexture> t = ctx->layers[@((uint32_t)tid)];
  if (!t) {
    ctx->missing_input = YES;
    return apple_gpu3d_fill_host_tex(stand_tex, out);
  }
  return apple_gpu3d_fill_host_tex(t, out);
}

static iv_result exec_ops(const iv_frame *f, IVTextures *textures, IVTextures *layers, IVPrograms *programs,
                          size_t *total, size_t *layer_bytes, uint64_t *ops_applied,
                          IVPending *pending, id<MTLCommandBuffer> cb,
                          id<MTLTexture> pass_target, id<MTLTexture> pass_backdrop,
                          const iv_gpu_import *imports, uint32_t import_count,
                          NSMutableArray<IVOpFailure *> *op_failures,
                          NSMutableArray<NSNumber *> *touched_layers,
                          BOOL *quota_stopped, BOOL *gap_seen, BOOL *layer_rendered_any,
                          IVG3dTx *g3d_tx) {
  if (f->ops_first_seq > *ops_applied + 1) {
    *gap_seen = YES;
    return IV_OK;
  }
  size_t off = 0;
  unsigned compiles = 0;
  iv_op op;
  for (uint32_t idx = 0; iv_wire_op_read(f->ops_wire, f->ops_bytes, &off, &op); ++idx) {
    uint64_t seq = f->ops_first_seq + idx;
    uint32_t seq_lo = (uint32_t)seq;
    if (seq <= *ops_applied) continue;
    if (op.kind == IV_OP_PROGRAM) {
      NSNumber *key = @(op.u.program.id);
      if (op.u.program.lang != IV_SHADER_LANG_MSL) {
        [programs removeObjectForKey:key];
        record_op_failure(op_failures, IV_OP_FAIL_COMPILE, seq_lo, 0, op.u.program.id);
        *ops_applied = seq;
        continue;
      }
      IVCustomShader *existing = programs[key];
      NSString *src_str = [[NSString alloc] initWithBytes:op.u.program.source
                                                   length:op.u.program.length
                                                 encoding:NSUTF8StringEncoding];
      if (!src_str) {
        [programs removeObjectForKey:key];
        record_op_failure(op_failures, IV_OP_FAIL_COMPILE, seq_lo, 0, op.u.program.id);
        *ops_applied = seq;
        continue;
      }
      if (existing && [existing->source isEqualToString:src_str]) {
        *ops_applied = seq;
        continue;
      }
      if (compiles >= IV_MAX_COMPILE_PER_PACKET) {
        *quota_stopped = YES;
        break;
      }
      if (!existing && programs.count >= MAX_PROGRAMS) {
        record_op_failure(op_failures, IV_OP_FAIL_PROGRAM_LIMIT, seq_lo, 0, op.u.program.id);
        *ops_applied = seq;
        continue;
      }
      ++compiles;
      NSError *err = nil;
      IVCustomShader *sh = custom_shader_compile(op.u.program.source, op.u.program.length, &err);
      if (sh) {
        programs[key] = sh;
      } else {
        [programs removeObjectForKey:key];
        record_op_failure(op_failures, IV_OP_FAIL_COMPILE, seq_lo, 0, op.u.program.id);
      }
      *ops_applied = seq;
    } else if (op.kind == IV_OP_PROGRAM_DROP) {
      [programs removeObjectForKey:@(op.u.program_drop.id)];
      *ops_applied = seq;
    } else if (op.kind == IV_OP_LAYER_DROP) {
      drop_layer_entry(layers, op.u.layer_drop.layer, total, layer_bytes, touched_layers);
      *ops_applied = seq;
    } else if (op.kind == IV_OP_SHADER_RUN) {
      uint32_t layer_id = op.u.shader_run.layer;
      uint32_t target_tid = MB_LAYER_TEX + layer_id;
      IVCustomShader *sh = programs[@(op.u.shader_run.program)];
      if (!sh) {
        // The guest drops its attachment mirror for this target when it enqueues an 8-bit write;
        // invalidating here keeps the device's 3D attachment ledger <= the guest's mirror.
        if (service->g3d_ready) mb_gpu3d_exec_invalidate_layer(&service->g3d_exec, (int32_t)layer_id);
        record_op_failure(op_failures, IV_OP_FAIL_PROGRAM_MISSING, seq_lo, layer_id, op.u.shader_run.program);
        *ops_applied = seq;
        continue;
      }
      NSNumber *tkey = @(target_tid);
      id<MTLTexture> dst = layers[tkey];
      BOOL want_f16 = (op.u.shader_run.flags & IV_SHADER_FLAG_FLOAT16) != 0;
      BOOL mips = (op.u.shader_run.flags & IV_SHADER_FLAG_MIPMAPS) &&
                  (op.u.shader_run.width > 1 || op.u.shader_run.height > 1);
      MTLPixelFormat fmt = want_f16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
      id<MTLTexture> next_dst = nil;
      size_t old_cost = cost(dst);
      size_t next_actual = 0;
      if (!dst || dst.width != op.u.shader_run.width || dst.height != op.u.shader_run.height ||
          dst.pixelFormat != fmt || (dst.mipmapLevelCount > 1) != mips) {
        if (!dst && layers.count >= IV_MAX_LAYERS) {
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_LIMIT, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        size_t bpp = want_f16 ? 8 : 4;
        size_t est = (size_t)op.u.shader_run.width * op.u.shader_run.height * bpp;
        size_t live = *total - old_cost;
        size_t used = MAX(pending->bytes, live);
        size_t room = service->live_bytes > used ? service->live_bytes - used : 0;
        if (est > room) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:fmt
                                         width:op.u.shader_run.width
                                        height:op.u.shader_run.height
                                     mipmapped:mips];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> next = [dev newTextureWithDescriptor:td];
        if (!next) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        next_actual = cost(next);
        if (!next_actual || next_actual > room) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        if (!track(pending, next)) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        next_dst = next;
      } else if (!track(pending, dst)) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      id<MTLTexture> in_tex[4] = {stand_tex, stand_tex, stand_tex, stand_tex};
      BOOL inputs_ok = YES;
      BOOL missing_input = NO;
      for (int i = 0; i < IV_MAX_SHADER_INPUTS; ++i) {
        uint32_t tid = op.u.shader_run.inputs[i];
        if (!tid) continue;
        id<MTLTexture> t = layers[@(tid)];
        if (t) {
          if (!track(pending, t)) {
            inputs_ok = NO;
            break;
          }
          in_tex[i] = t;
        } else {
          missing_input = YES;
        }
      }
      if (!inputs_ok) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      if (next_dst) {
        *total = *total - old_cost + next_actual;
        *layer_bytes = *layer_bytes - old_cost + next_actual;
        layers[tkey] = dst = next_dst;
        if (service->g3d_ready) mb_gpu3d_exec_invalidate_layer(&service->g3d_exec, (int32_t)layer_id);
      }
      pass_error = IV_OK;
      if (!custom_shader_encode(cb, sh, dst, (int)op.u.shader_run.width, (int)op.u.shader_run.height,
                                op.u.shader_run.uniforms, (int)op.u.shader_run.uniform_count,
                                in_tex, want_f16, mips)) {
        if (pass_error != IV_OK) return pass_error;
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      if (missing_input) {
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, layer_id, 0);
      }
      [touched_layers addObject:@(layer_id)];
      *ops_applied = seq;
    } else if (op.kind == IV_OP_LAYER_IMPORT) {
      uint32_t layer_id = op.u.layer_import.layer;
      uint32_t w = op.u.layer_import.width;
      uint32_t h = op.u.layer_import.height;
      NSNumber *tkey = @(MB_LAYER_TEX + layer_id);
      id<MTLTexture> dst = layers[tkey];
      id<MTLTexture> src = nil;
      for (uint32_t k = 0; k < import_count; ++k)
        if (imports[k].frame == op.u.layer_import.frame) {
          src = (__bridge id<MTLTexture>)imports[k].texture;
          break;
        }
      // Soft: nothing is written and the target keeps what it had.
      if (!src || !sampled(src) || src.width != w || src.height != h ||
          aliases(src, pass_target) || aliases(src, pass_backdrop) || aliases(src, dst)) {
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_IMPORT, seq_lo, layer_id, op.u.layer_import.frame);
        *ops_applied = seq;
        continue;
      }
      BOOL mips = (op.u.layer_import.flags & IV_IMPORT_FLAG_MIPMAPS) && (w > 1 || h > 1);
      MTLPixelFormat fmt = MTLPixelFormatBGRA8Unorm;
      id<MTLTexture> next_dst = nil;
      size_t old_cost = cost(dst);
      size_t next_actual = 0;
      if (!dst || dst.width != w || dst.height != h ||
          dst.pixelFormat != fmt || (dst.mipmapLevelCount > 1) != mips) {
        if (!dst && layers.count >= IV_MAX_LAYERS) {
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_LIMIT, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        size_t est = (size_t)w * h * 4U;
        size_t live = *total - old_cost;
        size_t used = MAX(pending->bytes, live);
        size_t room = service->live_bytes > used ? service->live_bytes - used : 0;
        if (est > room) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:mips];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> next = [dev newTextureWithDescriptor:td];
        if (!next) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        next_actual = cost(next);
        if (!next_actual || next_actual > room) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        if (!track(pending, next)) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        next_dst = next;
      } else if (!track(pending, dst)) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      if (next_dst) {
        *total = *total - old_cost + next_actual;
        *layer_bytes = *layer_bytes - old_cost + next_actual;
        layers[tkey] = dst = next_dst;
        if (service->g3d_ready) mb_gpu3d_exec_invalidate_layer(&service->g3d_exec, (int32_t)layer_id);
      }
      pass_error = IV_OK;
      int copied = copy_rect_render(cb, src, 0, 0, (int)w, (int)h, dst, 0, 0, NO, YES);
      if (pass_error != IV_OK) return pass_error;
      if (!copied) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      if (mips) {
        id<MTLBlitCommandEncoder> blit = MB_CORE_ENCODER([cb blitCommandEncoder]);
        if (pass_error != IV_OK) return pass_error;
        [blit generateMipmapsForTexture:dst];
        [blit endEncoding];
      }
      [touched_layers addObject:@(layer_id)];
      *ops_applied = seq;
    } else if (op.kind == IV_OP_LAYER_RENDER) {
      uint32_t layer_id = op.u.layer_render.layer;
      uint32_t icount = op.u.layer_render.instance_count;
      uint32_t target_tid = IV_LAYER_TEX_BASE + layer_id;
      NSNumber *tkey = @(target_tid);
      size_t buf_bytes = (size_t)(icount ? icount : 1) * MB_INST * sizeof(float);
      if (buf_bytes > service->live_bytes - pending->bytes) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      id<MTLBuffer> buf = mb_new_buf(buf_bytes, MTLResourceStorageModeShared);
      if (!buf || !buf.contents) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      if (icount) memcpy(buf.contents, op.u.layer_render.instances_wire, (size_t)icount * MB_INST * sizeof(float));
      else memset(buf.contents, 0, buf_bytes);

      if (icount && validate_layer_instances(buf.contents, icount, target_tid,
                                             op.u.layer_render.atlas_generation, f->atlas_generation,
                                             f->backdrop, textures, layers) != IV_OK) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_CONTENT, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }

      id<MTLTexture> dst = layers[tkey];
      size_t old_cost = cost(dst);
      id<MTLTexture> next_dst = nil;
      size_t next_actual = 0;
      if (!dst || dst.width != op.u.layer_render.width || dst.height != op.u.layer_render.height ||
          dst.pixelFormat != MTLPixelFormatBGRA8Unorm || dst.mipmapLevelCount > 1) {
        if (!dst && layers.count >= IV_MAX_LAYERS) {
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_LIMIT, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        size_t est = (size_t)op.u.layer_render.width * op.u.layer_render.height * 4;
        size_t live = *total - old_cost;
        size_t used = MAX(pending->bytes, live);
        size_t room = service->live_bytes > used ? service->live_bytes - used : 0;
        if (est > room) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                         width:op.u.layer_render.width
                                        height:op.u.layer_render.height
                                     mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> next = [dev newTextureWithDescriptor:td];
        if (!next) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        next_actual = cost(next);
        if (!next_actual || next_actual > room) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        if (!track(pending, next)) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        next_dst = next;
      } else if (!track(pending, dst)) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }

      BOOL tracked_ok = track(pending, buf) != 0;
      BOOL missing_input = NO;
      const float *iv = buf.contents;
      for (uint32_t i = 0; i < icount; ++i, iv += MB_INST) {
        int tid = (int)mb_inst_tid(iv);
        if (tid > 0) {
          id<MTLTexture> t = tid > MB_LAYER_TEX ? layers[@(tid)] : textures[@(tid)];
          if (t) {
            if (tracked_ok && !track(pending, t)) tracked_ok = NO;
          } else if (tid > MB_LAYER_TEX) {
            missing_input = YES;
          }
        }
      }
      if (!tracked_ok) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }

      if (next_dst) {
        *total = *total - old_cost + next_actual;
        *layer_bytes = *layer_bytes - old_cost + next_actual;
        layers[tkey] = dst = next_dst;
        if (service->g3d_ready) mb_gpu3d_exec_invalidate_layer(&service->g3d_exec, (int32_t)layer_id);
      }

      id<MTLTexture> saved_atlas = atlas, saved_catlas = catlas;
      NSDictionary *saved_texs = at_texs, *saved_layers = at_layers;
      uint32_t saved_bd_id = at_backdrop_id;
      id<MTLTexture> saved_bd_tex = at_backdrop_tex;
      MBRenderWin *saved_rw = rw;

      at_texs = textures;
      at_layers = layers;
      at_backdrop_id = 0;
      at_backdrop_tex = nil;
      atlas = textures[@(IV_ATLAS_MASK)] ?: service->blank;
      catlas = textures[@(IV_ATLAS_COLOR)];
      rw = NULL;
      pass_error = IV_OK;

      layer_render_encode(cb, dst, buf, (int32_t)icount, (int32_t)op.u.layer_render.width,
                          (int32_t)op.u.layer_render.height, (double)op.u.layer_render.scale, NULL);

      int deg = encode_degraded;
      int miss = encode_missing;
      iv_result perr = pass_error;

      atlas = saved_atlas;
      catlas = saved_catlas;
      at_texs = saved_texs;
      at_layers = saved_layers;
      at_backdrop_id = saved_bd_id;
      at_backdrop_tex = saved_bd_tex;
      rw = saved_rw;

      if (perr != IV_OK || deg || miss) {
        if (perr == IV_LIMIT) glass_free_shared();
        iv_op_fail_reason reason = (perr == IV_LIMIT) ? IV_OP_FAIL_LAYER_PENDING
                                   : miss ? IV_OP_FAIL_LAYER_CONTENT : IV_OP_FAIL_LAYER_INTERNAL;
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, reason, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      if (missing_input) {
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, layer_id, 0);
      }
      [touched_layers addObject:@(layer_id)];
      *layer_rendered_any = YES;
      *ops_applied = seq;
    } else if (op.kind == IV_OP_MESH_DRAW) {
      uint32_t layer_id = op.u.mesh_draw.layer;
      uint32_t w = op.u.mesh_draw.width, h = op.u.mesh_draw.height;
      uint32_t vc = op.u.mesh_draw.vertex_count;
      uint32_t ic = op.u.mesh_draw.index_count;
      uint32_t cc = op.u.mesh_draw.command_count;
      BOOL clear_flag = (op.u.mesh_draw.flags & IV_MESH_FLAG_CLEAR) != 0;
      uint32_t target_tid = MB_LAYER_TEX + layer_id;
      NSNumber *tkey = @(target_tid);
      if (!apple_mesh_ensure_pipes()) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      size_t vbytes = (size_t)vc * IV_MESH_VERT_FLOATS * sizeof(float);
      size_t ibytes = (size_t)ic * sizeof(uint32_t);
      if (vbytes > service->live_bytes - pending->bytes || ibytes > service->live_bytes - pending->bytes - vbytes) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      id<MTLBuffer> vbuf = [dev newBufferWithBytes:op.u.mesh_draw.verts_wire
                                            length:vbytes
                                           options:MTLResourceStorageModeShared];
      id<MTLBuffer> ibuf = [dev newBufferWithBytes:op.u.mesh_draw.indices_wire
                                            length:ibytes
                                           options:MTLResourceStorageModeShared];
      if (!vbuf || !ibuf) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      float cmds_local[IV_MAX_MESH_CMDS * IV_MESH_CMD_FLOATS];
      memcpy(cmds_local, op.u.mesh_draw.cmds_wire, (size_t)cc * IV_MESH_CMD_FLOATS * sizeof(float));

      id<MTLTexture> dst = layers[tkey];
      size_t old_cost = cost(dst);
      id<MTLTexture> next_dst = nil;
      size_t next_actual = 0;
      BOOL fresh = NO;
      if (!dst || dst.width != w || dst.height != h ||
          dst.pixelFormat != MTLPixelFormatBGRA8Unorm || dst.mipmapLevelCount > 1) {
        fresh = YES;
        if (!dst && layers.count >= IV_MAX_LAYERS) {
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_LIMIT, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        size_t est = (size_t)w * (size_t)h * 4U;
        size_t live = *total - old_cost;
        size_t used = MAX(pending->bytes, live);
        size_t room = service->live_bytes > used ? service->live_bytes - used : 0;
        if (est > room) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        MTLTextureDescriptor *td = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                         width:w
                                        height:h
                                     mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        id<MTLTexture> next = [dev newTextureWithDescriptor:td];
        if (!next) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        next_actual = cost(next);
        if (!next_actual || next_actual > room) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        if (!track(pending, next)) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        next_dst = next;
      } else if (!track(pending, dst)) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }

      BOOL tracked_ok = track(pending, vbuf) != 0 && track(pending, ibuf) != 0;
      BOOL missing_input = NO;
      __unsafe_unretained id<MTLTexture> tex0s[IV_MAX_MESH_CMDS];
      __unsafe_unretained id<MTLTexture> tex1s[IV_MAX_MESH_CMDS];
      for (uint32_t i = 0; i < cc; ++i) {
        const float *c = cmds_local + (size_t)i * IV_MESH_CMD_FLOATS;
        uint32_t t0 = (uint32_t)c[3];
        uint32_t t1 = (uint32_t)c[4];
        id<MTLTexture> tx0 = t0 ? layers[@(t0)] : nil;
        if (t0 && !tx0) missing_input = YES;
        if (tx0 && tracked_ok && !track(pending, tx0)) tracked_ok = NO;
        tex0s[i] = tx0 ?: stand_tex;
        id<MTLTexture> tx1 = t1 ? layers[@(t1)] : nil;
        if (t1 && !tx1) missing_input = YES;
        if (tx1 && tracked_ok && !track(pending, tx1)) tracked_ok = NO;
        tex1s[i] = tx1 ?: stand_tex;
      }
      if (!tracked_ok) {
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      if (next_dst) {
        *total = *total - old_cost + next_actual;
        *layer_bytes = *layer_bytes - old_cost + next_actual;
        layers[tkey] = dst = next_dst;
        if (service->g3d_ready) mb_gpu3d_exec_invalidate_layer(&service->g3d_exec, (int32_t)layer_id);
      }
#ifdef IV_METAL_TEST_STATS
      if (fresh && test_poison_fresh_mesh_dst) {
        test_poison_fresh_mesh_dst = NO;
        MTLRenderPassDescriptor *pd = [MTLRenderPassDescriptor renderPassDescriptor];
        pd.colorAttachments[0].texture = dst;
        pd.colorAttachments[0].loadAction = MTLLoadActionClear;
        pd.colorAttachments[0].storeAction = MTLStoreActionStore;
        pd.colorAttachments[0].clearColor = MTLClearColorMake(1.0, 0.0, 1.0, 1.0);
        id<MTLRenderCommandEncoder> pe = [cb renderCommandEncoderWithDescriptor:pd];
        [pe endEncoding];
      }
#endif
      pass_error = IV_OK;
      if (!mesh_batch_encode(cb, dst, (int)w, (int)h, (clear_flag || fresh),
                             vbuf, (int32_t)vc, ibuf, (int32_t)ic,
                             cmds_local, (int32_t)cc, tex0s, tex1s)) {
        if (pass_error != IV_OK) return pass_error;
        drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
        *ops_applied = seq;
        continue;
      }
      if (missing_input) {
        record_op_failure(op_failures, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, layer_id, 0);
      }
      [touched_layers addObject:@(layer_id)];
      *ops_applied = seq;
    } else if (iv_op_is_g3d(op.kind)) {
      if (!service->g3d_ready) {
        if (op.kind == IV_OP_G3D_BUFFER) {
          record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_BUFFER, op.u.g3d_buffer.id);
        } else if (op.kind == IV_OP_G3D_SAMPLER) {
          record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_SAMPLER, op.u.g3d_sampler.id);
        } else if (op.kind == IV_OP_G3D_PIPELINE || op.kind == IV_OP_G3D_PIPELINE_LATE) {
          record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_PIPELINE, op.u.g3d_pipeline.id);
        } else if (op.kind == IV_OP_G3D_PASS) {
          drop_layer_entry(layers, op.u.g3d_pass.layer, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_CONTENT, seq_lo, op.u.g3d_pass.layer, 0);
        }
        *ops_applied = seq;
        continue;
      }
      if (!g3d_tx_ensure(g3d_tx)) {
        *quota_stopped = YES;
        break;
      }
      if (op.kind == IV_OP_G3D_BUFFER) {
        uint32_t bid = op.u.g3d_buffer.id;
        uint32_t usage = op.u.g3d_buffer.usage;
        uint32_t total_len = op.u.g3d_buffer.total_length;
        uint32_t off_b = op.u.g3d_buffer.offset;
        uint32_t clen = op.u.g3d_buffer.length;
        NSNumber *bkey = @(bid);
        BOOL is_last = (off_b + clen == total_len);
        if (is_last && service->g3d_buf_sizes[bkey] != nil &&
            service->g3d_pending_destroy_bytes >= IV_GPU3D_LIVE_BYTES) {
          *quota_stopped = YES;
          break;
        }
        if (off_b == 0) {
          if (service->g3d_staging[bkey]) g3d_staging_drop_id(g3d_tx, bid);
          if (clen > IV_GPU3D_STAGING_BYTES - service->g3d_staging_bytes) {
            if (service->g3d_buf_sizes[bkey]) {
              size_t old_sz = service->g3d_buf_sizes[bkey].unsignedLongLongValue;
              service->g3d_live_buf_bytes -= old_sz;
              [service->g3d_buf_sizes removeObjectForKey:bkey];
              mb_gpu3d_exec_buffer_destroy(&service->g3d_exec, (int32_t)bid);
            }
            record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_INTERNAL, seq_lo, IV_G3D_OBJ_BUFFER, bid);
            *ops_applied = seq;
            continue;
          }
          g3d_staging_record_undo(g3d_tx, bkey);
          IVG3dStagingEntry *st = [IVG3dStagingEntry new];
          // Grow incrementally with received bytes; NEVER pre-allocate total_length.
          st->data = [NSMutableData dataWithBytes:op.u.g3d_buffer.data_wire length:clen];
          if (!st->data) {
            *quota_stopped = YES;
            break;
          }
          st->usage = usage;
          st->total_length = total_len;
          service->g3d_staging[bkey] = st;
          service->g3d_staging_bytes += clen;
        } else {
          IVG3dStagingEntry *st = service->g3d_staging[bkey];
          if (!st || st->usage != usage || st->total_length != total_len || st->data.length != off_b) {
            g3d_staging_drop_id(g3d_tx, bid);
            if (service->g3d_buf_sizes[bkey]) {
              size_t old_sz = service->g3d_buf_sizes[bkey].unsignedLongLongValue;
              service->g3d_live_buf_bytes -= old_sz;
              [service->g3d_buf_sizes removeObjectForKey:bkey];
              mb_gpu3d_exec_buffer_destroy(&service->g3d_exec, (int32_t)bid);
            }
            record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_CONTENT, seq_lo, IV_G3D_OBJ_BUFFER, bid);
            *ops_applied = seq;
            continue;
          }
          if (clen > IV_GPU3D_STAGING_BYTES - service->g3d_staging_bytes) {
            g3d_staging_drop_id(g3d_tx, bid);
            if (service->g3d_buf_sizes[bkey]) {
              size_t old_sz = service->g3d_buf_sizes[bkey].unsignedLongLongValue;
              service->g3d_live_buf_bytes -= old_sz;
              [service->g3d_buf_sizes removeObjectForKey:bkey];
              mb_gpu3d_exec_buffer_destroy(&service->g3d_exec, (int32_t)bid);
            }
            record_op_failure(op_failures, IV_OP_FAIL_G3D_OBJECT_INTERNAL, seq_lo, IV_G3D_OBJ_BUFFER, bid);
            *ops_applied = seq;
            continue;
          }
          g3d_staging_record_undo(g3d_tx, bkey);
          [st->data appendBytes:op.u.g3d_buffer.data_wire length:clen];
          service->g3d_staging_bytes += clen;
        }
        if (is_last) {
          IVG3dStagingEntry *st = service->g3d_staging[bkey];
          size_t old_sz = service->g3d_buf_sizes[bkey].unsignedLongLongValue;
          BOOL exists = (service->g3d_buf_sizes[bkey] != nil);
          BOOL over_count = (!exists && service->g3d_exec.buffers.count >= IV_MAX_G3D_BUFFERS);
          size_t used_other = service->g3d_live_buf_bytes - old_sz;
          BOOL over_bytes = (used_other > (size_t)IV_GPU3D_LIVE_BYTES ||
                             (size_t)total_len > (size_t)IV_GPU3D_LIVE_BYTES - used_other);
          int ok = 0;
          service->g3d_last_rc = 0;
          if (!over_count && !over_bytes) {
            ok = mb_gpu3d_exec_buffer_create(&service->g3d_exec, (int32_t)bid, (int)usage,
                                             st->data.bytes, (int64_t)total_len);
          }
          g3d_staging_drop_id(g3d_tx, bid);
          if (!ok) {
            if (exists) {
              service->g3d_live_buf_bytes -= old_sz;
              [service->g3d_buf_sizes removeObjectForKey:bkey];
              mb_gpu3d_exec_buffer_destroy(&service->g3d_exec, (int32_t)bid);
            }
            iv_op_fail_reason r = (!over_count && !over_bytes && g3d_rc_is_content(service->g3d_last_rc))
                                      ? IV_OP_FAIL_G3D_OBJECT_CONTENT : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
            record_op_failure(op_failures, r, seq_lo, IV_G3D_OBJ_BUFFER, bid);
          } else {
            service->g3d_live_buf_bytes = service->g3d_live_buf_bytes - old_sz + (size_t)total_len;
            service->g3d_buf_sizes[bkey] = @((uint64_t)total_len);
          }
        }
        *ops_applied = seq;
      } else if (op.kind == IV_OP_G3D_BUFFER_DROP) {
        uint32_t bid = op.u.g3d_buffer_drop.id;
        NSNumber *bkey = @(bid);
        if (service->g3d_buf_sizes[bkey] != nil &&
            service->g3d_pending_destroy_bytes >= IV_GPU3D_LIVE_BYTES) {
          *quota_stopped = YES;
          break;
        }
        g3d_staging_drop_id(g3d_tx, bid);
        if (service->g3d_buf_sizes[bkey]) {
          size_t old_sz = service->g3d_buf_sizes[bkey].unsignedLongLongValue;
          service->g3d_live_buf_bytes -= old_sz;
          [service->g3d_buf_sizes removeObjectForKey:bkey];
        }
        mb_gpu3d_exec_buffer_destroy(&service->g3d_exec, (int32_t)bid);
        *ops_applied = seq;
      } else if (op.kind == IV_OP_G3D_SAMPLER) {
        uint32_t sid = op.u.g3d_sampler.id;
        BOOL exists = mb_gpu3d_map_get(&service->g3d_exec.samplers, (int32_t)sid) > 0;
        BOOL over_count = (!exists && service->g3d_exec.samplers.count >= IV_MAX_G3D_SAMPLERS);
        int ok = 0;
        service->g3d_last_rc = 0;
        if (!over_count) {
          ok = mb_gpu3d_exec_sampler_create(&service->g3d_exec, (int32_t)sid,
                                            (int)op.u.g3d_sampler.wrap_s, (int)op.u.g3d_sampler.wrap_t,
                                            (int)op.u.g3d_sampler.mag_f, (int)op.u.g3d_sampler.min_f,
                                            (int)op.u.g3d_sampler.cmp_f);
        }
        if (!ok) {
          if (exists) mb_gpu3d_exec_sampler_destroy(&service->g3d_exec, (int32_t)sid);
          iv_op_fail_reason r = (!over_count && g3d_rc_is_content(service->g3d_last_rc))
                                    ? IV_OP_FAIL_G3D_OBJECT_CONTENT : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
          record_op_failure(op_failures, r, seq_lo, IV_G3D_OBJ_SAMPLER, sid);
        }
        *ops_applied = seq;
      } else if (op.kind == IV_OP_G3D_SAMPLER_DROP) {
        mb_gpu3d_exec_sampler_destroy(&service->g3d_exec, (int32_t)op.u.g3d_sampler_drop.id);
        *ops_applied = seq;
      } else if (op.kind == IV_OP_G3D_PIPELINE || op.kind == IV_OP_G3D_PIPELINE_LATE) {
        BOOL late = op.kind == IV_OP_G3D_PIPELINE_LATE;
        uint32_t pid = op.u.g3d_pipeline.id;
        uint32_t plen = op.u.g3d_pipeline.length;
        const uint8_t *pdata = op.u.g3d_pipeline.data_wire;
        NSNumber *pkey = @(pid);
        int64_t cur_h = mb_gpu3d_map_get(&service->g3d_exec.pipelines, (int32_t)pid);
        IVG3dPipeDesc *cached = service->g3d_pipe_descs[pkey];
        if (cur_h > 0 && cached && cached->handle == cur_h &&
            cached->desc.length == plen && memcmp(cached->desc.bytes, pdata, plen) == 0) {
          if (late) record_op_failure(op_failures, IV_OP_G3D_PIPELINE_READY, seq_lo, IV_G3D_OBJ_PIPELINE, pid);
          *ops_applied = seq;
          continue;
        }
        if (late) {
          mb_gpu3d_exec_pipeline_destroy(&service->g3d_exec, (int32_t)pid);
          [service->g3d_pipe_descs removeObjectForKey:pkey];
          int ok = 0;
          service->g3d_late.rc = 0;
          if (service->g3d_late.real && service->g3d_exec.pipelines.count + service->g3d_late.n -
                  (iv_late_find(&service->g3d_late, pid) != NULL) < IV_MAX_G3D_PIPELINES) {
            ok = iv_late_define(&service->g3d_late, pid, seq, pdata, plen);
          }
          if (!ok) {
            iv_late_drop(&service->g3d_late, pid);
            iv_op_fail_reason r = g3d_rc_is_content(service->g3d_late.rc) ? IV_OP_FAIL_G3D_OBJECT_CONTENT
                                                                          : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
            record_op_failure(op_failures, r, seq_lo, IV_G3D_OBJ_PIPELINE, pid);
          }
          *ops_applied = seq;
          continue;
        }
        iv_late_drop(&service->g3d_late, pid);
        if (compiles + (unsigned)IV_G3D_PIPELINE_COMPILE_UNITS > IV_MAX_COMPILE_PER_PACKET) {
          *quota_stopped = YES;
          break;
        }
        BOOL exists = cur_h > 0;
        BOOL over_count = (!exists && service->g3d_exec.pipelines.count >= IV_MAX_G3D_PIPELINES);
        if (!over_count) compiles += (unsigned)IV_G3D_PIPELINE_COMPILE_UNITS;
        int ok = 0;
        service->g3d_last_rc = 0;
        if (!over_count) {
          ok = mb_gpu3d_exec_pipeline_create(&service->g3d_exec, (int32_t)pid, pdata, (int64_t)plen);
        }
        if (!ok) {
          if (exists) mb_gpu3d_exec_pipeline_destroy(&service->g3d_exec, (int32_t)pid);
          [service->g3d_pipe_descs removeObjectForKey:pkey];
          iv_op_fail_reason r = (!over_count && g3d_rc_is_content(service->g3d_last_rc))
                                    ? IV_OP_FAIL_G3D_OBJECT_CONTENT : IV_OP_FAIL_G3D_OBJECT_INTERNAL;
          record_op_failure(op_failures, r, seq_lo, IV_G3D_OBJ_PIPELINE, pid);
        } else {
          int64_t new_h = mb_gpu3d_map_get(&service->g3d_exec.pipelines, (int32_t)pid);
          g3d_pipe_keep_desc(pid, new_h, [NSData dataWithBytes:pdata length:plen]);
        }
        *ops_applied = seq;
      } else if (op.kind == IV_OP_G3D_PIPELINE_DROP) {
        uint32_t pid = op.u.g3d_pipeline_drop.id;
        iv_late_drop(&service->g3d_late, pid);
        mb_gpu3d_exec_pipeline_destroy(&service->g3d_exec, (int32_t)pid);
        [service->g3d_pipe_descs removeObjectForKey:@(pid)];
        *ops_applied = seq;
      } else if (op.kind == IV_OP_G3D_PASS) {
        uint32_t layer_id = op.u.g3d_pass.layer;
        uint32_t w = op.u.g3d_pass.width, h = op.u.g3d_pass.height;
        uint32_t flags = op.u.g3d_pass.flags;
        uint32_t plen = op.u.g3d_pass.length;
        const uint8_t *pdata = op.u.g3d_pass.data_wire;
        NSNumber *tkey = @(MB_LAYER_TEX + layer_id);
        id<MTLTexture> dst = layers[tkey];
        BOOL exists = (dst != nil);
        if (!exists && layers.count >= IV_MAX_LAYERS) {
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_LIMIT, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        if (!iv_gpu3d_target_flags_allowed(flags, service->gpu3d_caps)) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_CONTENT, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        BOOL want_f16 = (flags & MB_GPU3D_TARGET_FLOAT16) != 0;
        BOOL has_depth = (flags & MB_GPU3D_TARGET_DEPTH) != 0;
        int samples = (flags & MB_GPU3D_TARGET_MSAA_4X) ? 4 : 1;
        BOOL mips = ((flags & MB_GPU3D_TARGET_MIPMAPS) != 0) && (w > 1 || h > 1);
        MTLPixelFormat mtl_fmt = want_f16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm;
        int exec_fmt = want_f16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM;
        int depth_fmt = has_depth ? MB_GPU3D_FMT_DEPTH32_FLOAT : MB_GPU3D_FMT_NONE;
        // Pre-scan structure, resource existence, layer-only texture inputs, and pending budget.
        IVG3dPassLookupCtx lctx = {&service->g3d_exec, layers, pending, NO, YES};
        int has_cc = 0;
        if (!mb_gpu3d_pass_scan(pdata, (int64_t)plen, (int)w, (int)h, depth_fmt, samples,
                                (int32_t)(MB_LAYER_TEX + layer_id), &has_cc, g3d_pass_scan_dev_cb, &lctx)) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_CONTENT, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        (void)has_cc;
        if (!lctx.pending_ok) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        // Separate attachment budget check (IV_GPU3D_RT_LIVE_BYTES = 1024 MiB, independent of
        // IV_GPU3D_LIVE_BYTES buffer ledger) using executor's pure mb_gpu3d_calc_rt_mem.
        uint64_t old_rt_mem = 0;
        for (size_t ri = 0; ri < service->g3d_exec.rt_len; ++ri) {
          if (service->g3d_exec.rts[ri].layer_id == (int32_t)layer_id) {
            old_rt_mem += service->g3d_exec.rts[ri].mem_bytes;
          }
        }
        uint64_t cur_rt_mem = mb_gpu3d_exec_rt_mem_bytes(&service->g3d_exec);
        uint64_t other_rt_mem = cur_rt_mem >= old_rt_mem ? (cur_rt_mem - old_rt_mem) : 0;
        uint64_t new_rt_mem = mb_gpu3d_calc_rt_mem((int)w, (int)h, exec_fmt, depth_fmt, samples,
                                                   service->g3d_exec.caps.depth_resolve_4x);
        if (other_rt_mem > (uint64_t)IV_GPU3D_RT_LIVE_BYTES ||
            new_rt_mem > (uint64_t)IV_GPU3D_RT_LIVE_BYTES - other_rt_mem) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        BOOL fresh = NO;
        id<MTLTexture> next_dst = nil;
        size_t old_cost = dst ? cost(dst) : 0;
        size_t next_actual = 0;
        if (!dst || dst.width != w || dst.height != h || dst.pixelFormat != mtl_fmt ||
            (dst.mipmapLevelCount > 1) != mips) {
          fresh = YES;
          size_t bpp = want_f16 ? 8U : 4U;
          size_t est_bytes = (size_t)w * (size_t)h * bpp;
          if (mips) est_bytes += (est_bytes + 2U) / 3U;
          if (est_bytes > service->live_bytes - (*total - old_cost)) {
            drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
            record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
            *ops_applied = seq;
            continue;
          }
          MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:mtl_fmt
                                                                                        width:w height:h mipmapped:mips];
          td.storageMode = MTLStorageModePrivate;
          td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
          next_dst = [dev newTextureWithDescriptor:td];
          if (!next_dst) {
            drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
            record_op_failure(op_failures, IV_OP_FAIL_LAYER_INTERNAL, seq_lo, layer_id, 0);
            *ops_applied = seq;
            continue;
          }
          next_actual = cost(next_dst);
          if (!next_actual || next_actual > service->live_bytes - (*total - old_cost)) {
            drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
            record_op_failure(op_failures, IV_OP_FAIL_LAYER_BUDGET, seq_lo, layer_id, 0);
            *ops_applied = seq;
            continue;
          }
        }
        id<MTLTexture> run_dst = next_dst ?: dst;
        if (!track(pending, run_dst)) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_PENDING, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        if (next_dst) {
          *total = *total - old_cost + next_actual;
          *layer_bytes = *layer_bytes - old_cost + next_actual;
          layers[tkey] = dst = next_dst;
          // Explicit invalidate for consistency with the 2D rebuild paths (do not rely solely
          // on the executor's implicit texture-identity eviction across repos).
          mb_gpu3d_exec_invalidate_layer(&service->g3d_exec, (int32_t)layer_id);
        }
        service->g3d_last_rc = 0;
        int32_t ok = apple_gpu3d_pass_encode(&service->g3d_exec, (int32_t)layer_id, dst, fresh ? 1 : 0,
                                             depth_fmt, samples, mips, pdata, (int64_t)plen,
                                             g3d_remote_lookup_tex, &lctx, cb);
        if (!ok) {
          drop_layer_entry(layers, layer_id, total, layer_bytes, touched_layers);
          iv_op_fail_reason r = g3d_rc_is_content(service->g3d_last_rc)
                                    ? IV_OP_FAIL_LAYER_CONTENT : IV_OP_FAIL_LAYER_INTERNAL;
          record_op_failure(op_failures, r, seq_lo, layer_id, 0);
          *ops_applied = seq;
          continue;
        }
        if (lctx.missing_input) {
          record_op_failure(op_failures, IV_OP_FAIL_LAYER_INPUT_MISSING, seq_lo, layer_id, 0);
        }
        [g3d_tx->touched_g3d_layers addObject:@(layer_id)];
        [touched_layers addObject:@(layer_id)];
        *ops_applied = seq;
      } else if (op.kind == IV_OP_G3D_RESET) {
        if (service->g3d_live_buf_bytes > 0 &&
            service->g3d_pending_destroy_bytes >= IV_GPU3D_LIVE_BYTES) {
          *quota_stopped = YES;
          break;
        }
        g3d_staging_clear_all(g3d_tx);
        iv_late_clear(&service->g3d_late);
        mb_gpu3d_exec_clear(&service->g3d_exec);
        service->g3d_live_buf_bytes = 0;
        [service->g3d_buf_sizes removeAllObjects];
        // Note: g3d_pipe_descs is intentionally not snapshotted/restored on rollback; if a
        // packet containing G3D_RESET rolls back, a subsequent identical-descriptor pipeline
        // simply compiles once more (no correctness impact).
        [service->g3d_pipe_descs removeAllObjects];
        *ops_applied = seq;
      }
    }
  }
  return IV_OK;
}

static iv_result validate_draw(const float *v, int n, IVTextures *textures, IVTextures *layers,
                               uint32_t backdrop_id, id<MTLTexture> backdrop_tex, IVPending *pending) {
  // Both atlases are bound by begin_pass, even for draws without glyphs.
  if (!track(pending, textures[@(IV_ATLAS_MASK)]) || !track(pending, textures[@(IV_ATLAS_COLOR)])) return IV_LIMIT;
  for (int i = 0; i < n; ++i, v += MB_INST) {
    int kind = (int)v[5];
    float raw_tid = mb_inst_tid(v);
    int tid = (int)raw_tid;
    if (raw_tid != (float)tid) return IV_INVALID;
    if (tid > 0 && (uint32_t)tid != backdrop_id) {
      id<MTLTexture> image = resolve_tex(tid, textures, layers, backdrop_id, backdrop_tex);
      if (image) {
        if (!track(pending, image)) return IV_LIMIT;
      } else if (tid <= MB_LAYER_TEX) {
        return IV_INVALID;
      }
      // A missing layer (tid > MB_LAYER_TEX) draws nothing: the core skips its run.
    }
    if (kind == 1 || kind == 3 || kind == 7 || kind == 11) {
      int color = kind != 11 && v[12] >= MB_ATLAS_COLOR_U;
      id<MTLTexture> t = textures[@(color ? IV_ATLAS_COLOR : IV_ATLAS_MASK)];
      float x = v[12] - (color ? MB_ATLAS_COLOR_U : 0);
      if (!t || x < 0 || v[13] < 0 || v[14] <= 0 || v[15] <= 0 ||
          x + v[14] > t.width || v[13] + v[15] > t.height * t.arrayLength ||
          fmodf(v[13], (float)t.height) + v[15] > t.height) return IV_INVALID;
    }
    if (kind == 6 && (fabsf(v[21]) > IV_MAX_SIDE || fabsf(v[22]) > 16)) return IV_INVALID;
  }
  return IV_OK;
}

static iv_result render(IVSurface *s, IVSlot *slot, const iv_frame *f, id<MTLCommandBuffer> cb,
                        id<MTLTexture> target, id<MTLTexture> backdrop,
                        const iv_gpu_import *imports, uint32_t import_count) {
  BOOL full = (f->flags & IV_FULL_RESOURCES) != 0;
  IVPending pending = {[IVUses hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality], service->pending};
  if (!pending.uses) return IV_NO_SPACE;
  size_t other_surfaces = service->bytes - s->bytes - service->layer_bytes;
  size_t layer_bytes = service->layer_bytes;
  size_t bytes = (full ? other_surfaces : (other_surfaces + s->bytes)) + layer_bytes;
  IVTextures *textures = full ? [IVTextures new] : s->textures;
  if (!full && f->update_count)
    textures = textures ? [textures mutableCopy] : [IVTextures new];
  IVTextures *layers = service->layers;
  IVPrograms *programs = service->programs;
  if (f->op_count) {
    layers = layers ? [layers mutableCopy] : [IVTextures new];
    programs = programs ? [programs mutableCopy] : [IVPrograms new];
  }
  if (f->update_count) {
    pass_error = IV_OK;
    iv_result result = IV_OK;
    for (unsigned i = 0; i < f->update_count && result == IV_OK; ++i)
      result = patch(textures, &f->updates[i], &bytes, &pending, cb);
    if (result != IV_OK) {
      if (pass_error == IV_LIMIT) glass_free_shared();
      return result;
    }
  }
  if (backdrop) {
    if (f->backdrop > 0xffffff || textures[@(f->backdrop)]) return IV_INVALID;
  }
  // Account for scene-referenced existing textures (atlases, images, pre-existing layers)
  // in pending BEFORE running ops so ops can only consume remaining pending headroom.
  float *data = slot->instances.contents;
  int count = (int)f->instance_count;
  iv_result valid = validate_draw(data, count, textures, layers, f->backdrop, backdrop, &pending);
  if (valid != IV_OK) return valid;

  uint64_t next_ops_applied = service->ops_applied;
  NSMutableArray<IVOpFailure *> *op_failures = nil;
  NSMutableArray<NSNumber *> *touched_layers = nil;
  BOOL quota_stopped = NO;
  BOOL gap_seen = NO;
  BOOL layer_rendered_any = NO;
  IVG3dTx *g3d_tx = nil;
  if (f->op_count) {
    op_failures = [NSMutableArray new];
    touched_layers = [NSMutableArray new];
    g3d_tx = [IVG3dTx new];
    iv_result op_rc = exec_ops(f, textures, layers, programs, &bytes, &layer_bytes, &next_ops_applied,
                               &pending, cb, target, backdrop, imports, import_count,
                               op_failures, touched_layers, &quota_stopped, &gap_seen,
                               &layer_rendered_any, g3d_tx);
    service->g3d_active_tx = nil;
    if (op_rc != IV_OK) {
      if (g3d_tx->has_snap) g3d_tx_rollback(service, g3d_tx);
      if (pass_error == IV_LIMIT) glass_free_shared();
      return op_rc;
    }
    if (!g3d_tx->has_snap) g3d_tx = nil;
  }
  MBRenderWin *w = state(s);
  if (capture_owner != s || f->update_count || full || backdrop || layer_rendered_any) {
    slots_invalidate();
  } else if (touched_layers.count) {
    for (NSNumber *lid in touched_layers) slots_invalidate_layer(lid.intValue);
  }
  capture_owner = s;
  if (full) ad_forget(w);
  rw = at_win = w;
  at_w = f->logical_width;
  at_h = f->logical_height;
  at_scale = f->scale;
  at_texs = textures;
  at_layers = layers;
  at_backdrop_id = backdrop ? f->backdrop : 0;
  at_backdrop_tex = backdrop;
  atlas = textures[@(IV_ATLAS_MASK)] ?: service->blank;
  catlas = textures[@(IV_ATLAS_COLOR)];
  const float *c = f->clear;
  write_ground(data + count * MB_INST, c[0], c[1], c[2], c[3]);
  double dt = ad_next_dt(w);
  uint64_t serial = ++w->ad_frame_serial;
  ad_begin_frame(w, dt, serial);
  // The partial ground shader would multiply the premultiplied clear by alpha again.
  // Force full redraw when another packet/surface updated layers or stopped on compile quota.
  int kept = c[3] == 1 && slot->previous == target && slot->serial == f->base_serial && s->scale == f->scale &&
             !(f->flags & IV_FULL_FRAME) && !backdrop && s->seen_redraw_gen == service->redraw_gen;
  MBDirty d = {0};
  if (kept) {
    for (unsigned i = 0; i < f->damage_count; ++i) {
      iv_rect r = f->damage[i];
      dirty_add(&d, r.x / at_scale, r.y / at_scale, r.width / at_scale, r.height / at_scale);
    }
  }
  pass_error = IV_OK;
  at_clear_bg = mb_clear_surface_alpha(c[3]);
  int parts = draw_parts(cb, target, slot->instances, count, c[0], c[1], c[2], c[3], kept, &d, dt, serial);
  ad_finalize_frame(w, parts < 0, serial);
  int rb = w->ad_rb_cur;
  unsigned rb_tok = w->ad_rb_cur_tok;
  at_clear_bg = 0;
  at_win = NULL;
  at_texs = nil;
  at_layers = nil;
  at_backdrop_id = 0;
  at_backdrop_tex = nil;
  atlas = catlas = nil;
  if (!draw_parts_degraded && !pictures_missing && pass_error == IV_OK)
    ad_rb_finish(cb, nil, w, serial);
  if (draw_parts_degraded || pictures_missing || pass_error != IV_OK) {
    if (g3d_tx) g3d_tx_rollback(service, g3d_tx);
    if (rb >= 0) ad_rb_give(ad_rb_busy_slot(w, rb), rb_tok);
    reset_surface(s);
    if (pass_error == IV_LIMIT) glass_free_shared();
    return pass_error != IV_OK ? pass_error : IV_NEED_FULL;
  }
  BOOL ops_mutated = (next_ops_applied != service->ops_applied) || quota_stopped;
  slot->has_op_undo = ops_mutated;
  slot->g3d_tx = g3d_tx;
  slot->report_on_commit = f->op_count > 0 && (gap_seen || next_ops_applied == service->ops_applied);
  slot->pending_fails = op_failures.count ? op_failures : nil;
  if (ops_mutated) {
    slot->undo_layers = service->layers;
    slot->undo_programs = service->programs;
    slot->undo_layer_bytes = service->layer_bytes;
    slot->undo_ops_applied = service->ops_applied;
    slot->undo_redraw_gen = service->redraw_gen;
  } else {
    slot->undo_layers = nil;
    slot->undo_programs = nil;
    slot->undo_layer_bytes = 0;
    slot->undo_ops_applied = 0;
    slot->undo_redraw_gen = 0;
  }
  s->textures = textures;
  s->bytes = bytes - other_surfaces - layer_bytes;
  service->layers = layers;
  service->layer_bytes = layer_bytes;
  service->programs = programs;
  service->bytes = bytes;
  service->ops_applied = next_ops_applied;
  if (quota_stopped || gap_seen) {
    ++service->redraw_gen;
#ifdef IV_METAL_TEST_STATS
    if (quota_stopped) ++test_quota_stops;
#endif
    // Leave s->seen_redraw_gen behind so this surface's next frame does a full redraw.
  } else {
    s->seen_redraw_gen = service->redraw_gen;
  }
  slot->uses = pending.uses;
  for (id<MTLResource> t in slot->uses)
    [service->leases setObject:@([service->leases objectForKey:t].unsignedIntegerValue + 1) forKey:t];
  service->pending = pending.bytes;
  s->scale = f->scale;
  s->last = s->base.serial = slot->serial = f->serial;
  s->base.atlas_generation = f->atlas_generation;
  slot->target = slot->previous = target;
  slot->buffer = cb;
  slot->readback = rb;
  slot->readback_tok = rb_tok;
  return IV_OK;
}

iv_result iv_gpu_encode(iv_gpu *gpu, const iv_gpu_pass *pass, const uint8_t *packet,
                        size_t length, iv_gpu_lease *out) {
  if (iv_in_wake) return IV_BUSY;
  if (!pass || pass->struct_size < offsetof(iv_gpu_pass, import_count) || !packet || !out || pass->slot >= IV_SLOTS)
    return IV_INVALID;
  if (pass->backend != IV_GPU_METAL) return IV_UNSUPPORTED;
  uint32_t import_count = 0;
  const iv_gpu_import *imports = NULL;
  if (pass->struct_size >= sizeof(*pass)) {
    import_count = pass->import_count;
    imports = pass->imports;
  }
  IVSurface *s = find_surface(gpu, pass->surface);
  if (!s) return IV_STALE;
  if (import_count > 0) {
    if (!(gpu->capabilities & IV_CAP_IMPORT) || import_count > IV_MAX_IMPORTS || !imports)
      return IV_INVALID;
    for (uint32_t k = 0; k < import_count; ++k) {
      if (!imports[k].frame || !imports[k].texture) return IV_INVALID;
      for (uint32_t j = 0; j < k; ++j)
        if (imports[j].frame == imports[k].frame) return IV_INVALID;
    }
  }
  if (length > IV_MAX_BYTES) return IV_LIMIT;
  IVSlot *slot = &s->slot[pass->slot];
  if (slot->buffer) return IV_NO_SPACE;
  id<MTLCommandBuffer> cb = (__bridge id<MTLCommandBuffer>)pass->native.metal.buffer;
  id<MTLTexture> target = (__bridge id<MTLTexture>)pass->native.metal.target;
  id<MTLTexture> bg = (__bridge id<MTLTexture>)pass->native.metal.backdrop;
  if (cb.commandQueue != gpu->queue || cb.status != MTLCommandBufferStatusNotEnqueued ||
      !cb.retainedReferences || !sampled(target) || (target.usage && !(target.usage & MTLTextureUsageRenderTarget)) ||
      (bg && (!sampled(bg) || aliases(bg, target)))) return IV_INVALID;
  for (int i = 0; i < MB_WINS; ++i) {
    IVSurface *owner = &gpu->surfaces[i];
    if (!owner->base.surface) continue;
    for (int j = 0; j < IV_SLOTS; ++j) {
      IVSlot *other = &owner->slot[j];
      if (other->buffer && (other->buffer.status == MTLCommandBufferStatusNotEnqueued ||
                            aliases(other->target, target))) return IV_NO_SPACE;
      if (other != slot && aliases(other->previous, target)) other->previous = nil;
    }
  }
  // Pixel payloads and shader sources can dwarf the instance data. Grow only when
  // the decoder needs more instance space. Reserve one extra record for the damage clear.
  const size_t stride = MB_INST * sizeof(float);
  const size_t max_inst_bytes = (size_t)IV_MAX_INSTANCES * stride;
  iv_frame f = {.struct_size = sizeof(f)};
  iv_result result;
  for (;;) {
    size_t room = slot->instances.length;
    if (!room) {
      slot->instances = mb_new_buf(MIN(MIN(length, max_inst_bytes), 16384) + stride, MTLResourceStorageModeShared);
      room = slot->instances.length;
    }
    if (!slot->instances.contents) return IV_NO_SPACE;
    result = iv_wire_decode(packet, length, &s->base, &f, slot->instances.contents, (room - stride) / sizeof(float));
    if (result != IV_NO_SPACE || room >= MIN(length, max_inst_bytes) + stride) break;
    slot->instances = mb_new_buf(MIN(room * 4, MIN(length, max_inst_bytes) + stride), MTLResourceStorageModeShared);
    if (!slot->instances) return IV_NO_SPACE;
  }
  if (result != IV_OK) return result;
  if (f.serial <= s->last) return IV_STALE;
  if (f.op_count && !(gpu->capabilities & IV_CAP_SHADER)) return IV_UNSUPPORTED;
  if ((gpu->capabilities & IV_CAP_SHADER) && f.backdrop > IV_LAYER_TEX_BASE) return IV_INVALID;
  if (f.slot != pass->slot || f.width != target.width || f.height != target.height ||
      f.backdrop != pass->backdrop_id || (!!bg != !!f.backdrop)) return IV_INVALID;
  @autoreleasepool {
    result = render(s, slot, &f, cb, target, bg, imports, import_count);
  }
  if (result == IV_OK) *out = (iv_gpu_lease){f.epoch, f.generation, f.serial, f.surface, f.slot};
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

size_t iv_gpu_take_report(iv_gpu *gpu, uint8_t *dst, size_t capacity) {
  if (iv_in_wake) return 0;
  if (!gpu || gpu != service || !dst || capacity < IV_REPORT_HEADER_BYTES) return 0;
  uint64_t committed_ops = gpu->ops_applied;
  BOOL uncommitted = NO;
  for (int i = 0; i < MB_WINS; ++i) {
    IVSurface *s = &gpu->surfaces[i];
    if (!s->base.surface) continue;
    for (int j = 0; j < IV_SLOTS; ++j) {
      IVSlot *slot = &s->slot[j];
      if (!slot->buffer) continue;
      if (slot->buffer.status == MTLCommandBufferStatusNotEnqueued) {
        uncommitted = YES;
        if (slot->has_op_undo) committed_ops = slot->undo_ops_applied;
      } else {
        flush_slot_report(gpu, slot);
      }
    }
  }
  if (!uncommitted) g3d_late_arrive(gpu);
  uint32_t count = (uint32_t)gpu->report_fails.count;
  if (!gpu->report_dirty && !gpu->report_overflow && !count &&
      committed_ops == gpu->last_reported_ops &&
      gpu->content_lost == gpu->last_reported_lost &&
      gpu->gpu3d_caps == gpu->last_reported_g3d_caps) {
    return 0;
  }
  size_t max_fit = (capacity - IV_REPORT_HEADER_BYTES) / IV_REPORT_RECORD_BYTES;
  if (max_fit > IV_REPORT_MAX_RECORDS) max_fit = IV_REPORT_MAX_RECORDS;
  uint32_t emit = count > (uint32_t)max_fit ? (uint32_t)max_fit : count;
  uint32_t flags = (gpu->report_overflow || emit < count) ? IV_REPORT_FLAG_OVERFLOW : 0;
  size_t total = IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)emit;
  put32_le(dst + 0, IV_REPORT_V3);
  put32_le(dst + 4, emit);
  put32_le(dst + 8, flags);
  put32_le(dst + 12, gpu->gpu3d_caps);
  put64_le(dst + 16, gpu->epoch);
  put64_le(dst + 24, gpu->instance);
  put64_le(dst + 32, committed_ops);
  put64_le(dst + 40, gpu->content_lost);
  put64_le(dst + 48, gpu->fail_total);
  for (uint32_t i = 0; i < emit; ++i) {
    IVOpFailure *fail = gpu->report_fails[i];
    uint8_t *p = dst + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * (size_t)i;
    put32_le(p + 0, (uint32_t)fail->reason);
    put32_le(p + 4, fail->seq_lo);
    put32_le(p + 8, fail->layer_id);
    put32_le(p + 12, fail->aux);
  }
  [gpu->report_fails removeAllObjects];
  gpu->report_overflow = NO;
  gpu->report_dirty = NO;
  gpu->last_reported_ops = committed_ops;
  gpu->last_reported_lost = gpu->content_lost;
  gpu->last_reported_g3d_caps = gpu->gpu3d_caps;
  return total;
}

iv_result iv_gpu_retire(iv_gpu *gpu, const iv_gpu_lease *lease) {
  if (iv_in_wake) return IV_BUSY;
  if (!lease || lease->slot >= IV_SLOTS) return IV_INVALID;
  IVSurface *s = find_surface(gpu, lease->surface);
  if (!s || gpu->epoch != lease->epoch || s->base.generation != lease->generation) return IV_STALE;
  IVSlot *slot = &s->slot[lease->slot];
  if (!slot->buffer || slot->serial != lease->serial) return IV_STALE;
  MTLCommandBufferStatus status = slot->buffer.status;
#ifdef IV_METAL_TEST_STATS
  if (test_force_retire_error) {
    test_force_retire_error = NO;
    status = MTLCommandBufferStatusError;
  }
#endif
  if (status == MTLCommandBufferStatusNotEnqueued || status == MTLCommandBufferStatusError) {
    if (slot->readback >= 0 && status == MTLCommandBufferStatusNotEnqueued)
      ad_rb_give(ad_rb_busy_slot(state(s), slot->readback), slot->readback_tok);
    reset_surface(s);
    if (status == MTLCommandBufferStatusNotEnqueued) {
      if (slot->has_op_undo) {
        gpu->bytes = gpu->bytes - gpu->layer_bytes + slot->undo_layer_bytes;
        gpu->layers = slot->undo_layers;
        gpu->programs = slot->undo_programs;
        gpu->layer_bytes = slot->undo_layer_bytes;
        gpu->ops_applied = slot->undo_ops_applied;
        gpu->redraw_gen = slot->undo_redraw_gen;
        slots_invalidate();
      }
      if (slot->g3d_tx) {
        g3d_tx_rollback(gpu, slot->g3d_tx);
        slot->g3d_tx = nil;
      }
      slot->pending_fails = nil;
      slot->report_on_commit = NO;
    } else {
      if (slot->g3d_tx) {
        g3d_tx_commit(gpu, slot->g3d_tx);
        slot->g3d_tx = nil;
      }
      flush_slot_report(gpu, slot);
      ++gpu->content_lost;
      gpu->report_dirty = YES;
    }
  } else if (status != MTLCommandBufferStatusCompleted) {
    return IV_NO_SPACE;
  } else {
    if (slot->g3d_tx) {
      g3d_tx_commit(gpu, slot->g3d_tx);
      slot->g3d_tx = nil;
    }
    flush_slot_report(gpu, slot);
  }
  slot->has_op_undo = NO;
  slot->undo_layers = nil;
  slot->undo_programs = nil;
  slot->undo_layer_bytes = 0;
  slot->undo_ops_applied = 0;
  slot->undo_redraw_gen = 0;
  for (id<MTLResource> t in slot->uses) {
    NSUInteger n = [gpu->leases objectForKey:t].unsignedIntegerValue;
    if (n > 1) [gpu->leases setObject:@(n - 1) forKey:t];
    else {
      [gpu->leases removeObjectForKey:t];
      gpu->pending -= cost(t);
    }
  }
  slot->uses = nil;
  slot->buffer = nil;
  slot->target = nil;
  return IV_OK;
}

int iv_gpu_settling(iv_gpu *gpu, uint32_t surface) {
  if (iv_in_wake) return 0;
  IVSurface *s = find_surface(gpu, surface);
  return s && !ad_settled(state(s));
}

#ifdef IV_METAL_TEST_STATS
void iv_gpu_test_shader_stats(iv_gpu *gpu, uint32_t *programs, uint32_t *layers, uint64_t *layer_bytes) {
  if (programs) *programs = gpu ? (uint32_t)gpu->programs.count : 0;
  if (layers) *layers = gpu ? (uint32_t)gpu->layers.count : 0;
  if (layer_bytes) *layer_bytes = gpu ? (uint64_t)gpu->layer_bytes : 0;
}

int iv_gpu_test_check_invariants(iv_gpu *gpu) {
  if (!gpu) return 0;
  size_t surf_sum = 0, tex_sum = 0, layer_sum = 0;
  for (int i = 0; i < MB_WINS; ++i) {
    surf_sum += gpu->surfaces[i].bytes;
    for (NSNumber *k in gpu->surfaces[i].textures) tex_sum += cost(gpu->surfaces[i].textures[k]);
  }
  for (NSNumber *k in gpu->layers) layer_sum += cost(gpu->layers[k]);
  return gpu->bytes == surf_sum + gpu->layer_bytes &&
         gpu->layer_bytes == layer_sum &&
         surf_sum == tex_sum &&
         gpu->bytes <= gpu->live_bytes;
}

uint64_t iv_gpu_test_ops_applied(iv_gpu *gpu) { return gpu ? gpu->ops_applied : 0; }
size_t iv_gpu_test_total_bytes(iv_gpu *gpu) { return gpu ? gpu->bytes : 0; }
int iv_gpu_test_has_program(iv_gpu *gpu, uint32_t id) { return gpu && gpu->programs[@(id)] != nil; }
int iv_gpu_test_has_layer(iv_gpu *gpu, uint32_t id) { return gpu && gpu->layers[@(MB_LAYER_TEX + id)] != nil; }
int iv_gpu_test_layer_info(iv_gpu *gpu, uint32_t layer_id, uint32_t *fmt_is_bgra8, uint32_t *mip_levels) {
  id<MTLTexture> t = gpu ? gpu->layers[@(MB_LAYER_TEX + layer_id)] : nil;
  if (!t) return 0;
  if (fmt_is_bgra8) *fmt_is_bgra8 = (t.pixelFormat == MTLPixelFormatBGRA8Unorm) ? 1 : 0;
  if (mip_levels) *mip_levels = (uint32_t)t.mipmapLevelCount;
  return 1;
}
int iv_gpu_test_mesh_ready(void) { return apple_mesh_ready; }
void iv_gpu_test_cache_stats(uint32_t *kpipe_hits, uint32_t *kpipe_misses,
                             uint32_t *mesh_hits, uint32_t *mesh_misses,
                             uint32_t *custom_hits, uint32_t *custom_misses) {
  if (kpipe_hits) *kpipe_hits = atomic_load_explicit(&mb_stat_kpipe_hits, memory_order_relaxed);
  if (kpipe_misses) *kpipe_misses = atomic_load_explicit(&mb_stat_kpipe_misses, memory_order_relaxed);
  if (mesh_hits) *mesh_hits = atomic_load_explicit(&mb_stat_mesh_hits, memory_order_relaxed);
  if (mesh_misses) *mesh_misses = atomic_load_explicit(&mb_stat_mesh_misses, memory_order_relaxed);
  if (custom_hits) *custom_hits = atomic_load_explicit(&mb_stat_custom_hits, memory_order_relaxed);
  if (custom_misses) *custom_misses = atomic_load_explicit(&mb_stat_custom_misses, memory_order_relaxed);
}
int iv_gpu_test_glass_valid_for_layer(uint32_t layer_id) {
  int count = 0;
  int32_t tid = (int32_t)(MB_LAYER_TEX + layer_id);
  for (int k = 0; k < MB_GLASS_SLOTS; ++k) {
    if (slots[k].valid && slot_uses_tid(&slots[k], tid)) ++count;
  }
  return count;
}
void iv_gpu_test_force_next_retire_error(void) { test_force_retire_error = YES; }
void iv_gpu_test_poison_next_mesh_dst(void) { test_poison_fresh_mesh_dst = YES; }
uint32_t iv_gpu_test_quota_stops(void) { return test_quota_stops; }
void iv_gpu_test_reset_quota_stops(void) { test_quota_stops = 0; }
void iv_gpu_test_g3d_stats(iv_gpu *gpu, uint32_t *bufs, uint32_t *samps, uint32_t *pipes,
                           uint32_t *rts, uint64_t *live_bytes, uint64_t *staging_bytes,
                           uint64_t *pending_destroy_bytes) {
  if (!gpu || !gpu->g3d_ready) {
    if (bufs) *bufs = 0;
    if (samps) *samps = 0;
    if (pipes) *pipes = 0;
    if (rts) *rts = 0;
    if (live_bytes) *live_bytes = 0;
    if (staging_bytes) *staging_bytes = 0;
    if (pending_destroy_bytes) *pending_destroy_bytes = 0;
    return;
  }
  mb_gpu3d_live_counts c = mb_gpu3d_exec_live_counts(&gpu->g3d_exec);
  if (bufs) *bufs = (uint32_t)c.buffers;
  if (samps) *samps = (uint32_t)c.samplers;
  if (pipes) *pipes = (uint32_t)c.pipelines;
  if (rts) *rts = (uint32_t)c.rts;
  if (live_bytes) *live_bytes = (uint64_t)gpu->g3d_live_buf_bytes;
  if (staging_bytes) *staging_bytes = (uint64_t)gpu->g3d_staging_bytes;
  if (pending_destroy_bytes) *pending_destroy_bytes = (uint64_t)gpu->g3d_pending_destroy_bytes;
}
uint64_t iv_gpu_test_g3d_rt_mem_bytes(iv_gpu *gpu) {
  return (gpu && gpu->g3d_ready) ? mb_gpu3d_exec_rt_mem_bytes(&gpu->g3d_exec) : 0;
}
void *iv_gpu_test_layer_texture(iv_gpu *gpu, uint32_t layer_id) {
  id<MTLTexture> t = gpu ? gpu->layers[@(MB_LAYER_TEX + layer_id)] : nil;
  return (__bridge void *)t;
}
size_t iv_gpu_test_set_live_bytes(iv_gpu *gpu, size_t bytes) {
  if (!gpu) return 0;
  size_t prev = gpu->live_bytes;
  gpu->live_bytes = bytes;
  return prev;
}
#endif
