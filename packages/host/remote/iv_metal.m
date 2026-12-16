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

_Static_assert(IV_INSTANCE_FLOATS == MB_INST && MB_GROUP_INST == MB_INST, "instance layout");

static id<MTLTexture> tex_of(int tid) { return at_texs[@(tid)]; }

typedef NSMutableDictionary<NSNumber *, id<MTLTexture>> IVTextures;
typedef NSHashTable<id<MTLTexture>> IVUses;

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
} IVSlot;

typedef struct {
  iv_base base;
  IVTextures *textures;
  IVSlot slot[IV_SLOTS];
  uint64_t last;
  size_t bytes;
  float scale;
} IVSurface;

struct iv_gpu {
  id<MTLCommandQueue> queue;
  id<MTLTexture> blank;
  NSHashTable<id<MTLTexture>> *intermediates;
  uint64_t epoch;
  uint32_t capabilities;
  size_t bytes, pending;
  NSMapTable<id<MTLTexture>, NSNumber *> *leases;
  IVSurface surfaces[MB_WINS];
};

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

iv_result iv_gpu_bind(iv_gpu *gpu, uint32_t surface, uint64_t generation) {
  if (!gpu || gpu != service || !surface || !generation) return IV_INVALID;
  IVSurface *s = find_surface(gpu, surface);
  if (s) return generation == s->base.generation ? IV_OK : IV_STALE;
  for (int i = 0; i < MB_WINS; ++i) {
    s = &gpu->surfaces[i];
    if (s->base.surface) continue;
    s->base = (iv_base){gpu->epoch, generation, 0, surface, 0, gpu->capabilities};
    return IV_OK;
  }
  return IV_NO_SPACE;
}

iv_result iv_gpu_unbind(iv_gpu *gpu, uint32_t surface, uint64_t generation) {
  IVSurface *s = find_surface(gpu, surface);
  if (!s || generation != s->base.generation) return IV_STALE;
  if (busy(s)) return IV_NO_SPACE;
  reset_surface(s);
  *s = (IVSurface){0};
  return IV_OK;
}

iv_result iv_gpu_destroy(iv_gpu *gpu) {
  if (!gpu || gpu != service) return IV_INVALID;
  for (int i = 0; i < MB_WINS; ++i)
    if (busy(&gpu->surfaces[i])) return IV_NO_SPACE;
  for (int i = 0; i < MB_WINS; ++i) {
    reset_surface(&gpu->surfaces[i]);
    for (int j = 0; j < MB_AD_RB_N; ++j) {
      render_wins[i].ad_rb[j] = nil;
      render_wins[i].ad_rb_tex[j] = nil;
    }
  }
  glass_free_shared();
  free(donor_of_buf);
  donor_of_buf = NULL;
  donor_of_cap = 0;
  free(under_now);
  under_now = NULL;
  under_now_cap = under_now_n = 0;
  dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
  for (int i = 0; i < MB_KINDS; ++i) {
    kpipe[i] = nil;
    atomic_store(&kpipe_state[i], 0);
  }
  mpipe = rpipe_off = rpipe_rect = rpipe_rect_off = rpipe_ui = rpipe_ui_off = nil;
  hpipe = hopipe = fpipe = ppipe = ppipe_deep = cpipe = csub_bgra = csub_rgba = csub_deep = nil;
  csub_mask = adpipe = adpeakpipe = veilpipe = nil;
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
  if (!d || !out || d->struct_size < sizeof(*d) || !d->epoch) return IV_INVALID;
  if (d->backend != IV_GPU_METAL || d->abi_version != IV_WIRE_V1 ||
      (d->capabilities & ~(uint32_t)IV_CAP_BACKDROP)) return IV_UNSUPPORTED;
  if (service) return IV_NO_SPACE;
  id<MTLDevice> device = (__bridge id<MTLDevice>)d->native.metal.device;
  id<MTLCommandQueue> q = (__bridge id<MTLCommandQueue>)d->native.metal.queue;
  if (!device || q.device != device) return IV_INVALID;
  service = calloc(1, sizeof(*service));
  if (!service) return IV_NO_SPACE;
  dev = device;
  service->queue = q;
  service->epoch = d->epoch;
  service->capabilities = d->capabilities;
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
  prepare_pipelines();
  if (!mpipe || !hpipe || !hopipe || !fpipe || !ppipe || !ppipe_deep || !cpipe ||
      !csub_mask || !csub_bgra || !csub_rgba || !csub_deep || !adpipe || !adpeakpipe || !veilpipe ||
      !atlas || !stand_tex || !stand_catlas) {
    iv_gpu_destroy(service);
    return IV_UNSUPPORTED;
  }
  service->blank = atlas;
  atlas = nil;
  // Start with the same specialized sampling as offscreen reads, including after a restart.
  for (int i = 0; i < MB_KINDS; ++i) if (has_own_pipe(i)) kind_pipe_ask(i);
  dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
  for (int i = 0; i < MB_KINDS; ++i) {
    if (has_own_pipe(i) && !kpipe[i]) {
      iv_gpu_destroy(service);
      return IV_UNSUPPORTED;
    }
  }
  *out = service;
  return IV_OK;
}

enum { MAX_TEXTURES = 512, MAX_BYTES = 128 * 1024 * 1024 };

static size_t cost(id<MTLTexture> t) {
  return t.allocatedSize;
}

// Count retired pool entries still held by a command buffer. Only allocations
// walk the weak table, never a hit in the shared capture or blur caches.
static id<MTLTexture> intermediate(MTLTextureDescriptor *td) {
  if (pass_error != IV_OK) return nil;
  size_t room = MAX_BYTES;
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
static int track(IVPending *p, id<MTLTexture> t) {
  if (!t || [p->uses containsObject:t]) return 1;
  if (![service->leases objectForKey:t]) {
    size_t bytes = cost(t);
    if (!bytes || bytes > MAX_BYTES - p->bytes) return 0;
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
    size_t room = MAX_BYTES - MAX(pending->bytes, live);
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

static iv_result validate_draw(const float *v, int n, IVTextures *textures, uint32_t backdrop, IVPending *pending) {
  // Both atlases are bound by begin_pass, even for draws without glyphs.
  if (!track(pending, textures[@(IV_ATLAS_MASK)]) || !track(pending, textures[@(IV_ATLAS_COLOR)])) return IV_LIMIT;
  for (int i = 0; i < n; ++i, v += MB_INST) {
    int kind = (int)v[5];
    int tid = (int)v[20];
    if (v[20] != (float)tid) return IV_INVALID;
    if (tid > 0 && (uint32_t)tid != backdrop) {
      id<MTLTexture> image = textures[@(tid)];
      if (!image) return IV_INVALID;
      if (!track(pending, image)) return IV_LIMIT;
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
                        id<MTLTexture> target, id<MTLTexture> backdrop) {
  BOOL full = (f->flags & IV_FULL_RESOURCES) != 0;
  IVPending pending = {[IVUses hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality], service->pending};
  if (!pending.uses) return IV_NO_SPACE;
  size_t other = service->bytes - s->bytes;
  size_t bytes = full ? other : service->bytes;
  IVTextures *textures = full ? [IVTextures new] : s->textures;
  if (!full && (f->update_count || backdrop)) textures = [textures mutableCopy];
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
    if (textures[@(f->backdrop)] || f->backdrop > 0xffffff) return IV_INVALID;
    textures[@(f->backdrop)] = backdrop;
  }
  float *data = slot->instances.contents;
  int count = (int)f->instance_count;
  iv_result valid = validate_draw(data, count, textures, f->backdrop, &pending);
  if (valid != IV_OK) return valid;
  MBRenderWin *w = state(s);
  if (capture_owner != s || f->update_count || full || backdrop) slots_invalidate();
  capture_owner = s;
  if (full) ad_forget(w);
  rw = at_win = w;
  at_w = f->logical_width;
  at_h = f->logical_height;
  at_scale = f->scale;
  at_texs = textures;
  atlas = textures[@(IV_ATLAS_MASK)] ?: service->blank;
  catlas = textures[@(IV_ATLAS_COLOR)];
  const float *c = f->clear;
  write_ground(data + count * MB_INST, c[0], c[1], c[2], c[3]);
  double dt = ad_next_dt(w);
  uint64_t serial = ++w->ad_frame_serial;
  ad_begin_frame(w, dt, serial);
  // The partial ground shader would multiply the premultiplied clear by alpha again.
  int kept = c[3] == 1 && slot->previous == target && slot->serial == f->base_serial && s->scale == f->scale &&
             !(f->flags & IV_FULL_FRAME) && !backdrop;
  MBDirty d = {0};
  if (kept) {
    for (unsigned i = 0; i < f->damage_count; ++i) {
      iv_rect r = f->damage[i];
      dirty_add(&d, r.x / at_scale, r.y / at_scale, r.width / at_scale, r.height / at_scale);
    }
  }
  pass_error = IV_OK;
  int parts = draw_parts(cb, target, slot->instances, count, c[0], c[1], c[2], c[3], kept, &d, dt, serial);
  ad_finalize_frame(w, parts < 0, serial);
  int rb = w->ad_rb_cur;
  at_win = NULL;
  at_texs = nil;
  atlas = catlas = nil;
  if (!draw_parts_degraded && !pictures_missing && pass_error == IV_OK)
    ad_rb_finish(cb, nil, w, serial);
  if (draw_parts_degraded || pictures_missing || pass_error != IV_OK) {
    if (rb >= 0) atomic_store(&w->ad_rb_busy[rb], 0);
    reset_surface(s);
    if (pass_error == IV_LIMIT) glass_free_shared();
    return pass_error != IV_OK ? pass_error : IV_NEED_FULL;
  }
  if (backdrop) [textures removeObjectForKey:@(f->backdrop)];
  s->textures = textures;
  s->bytes = bytes - other;
  service->bytes = bytes;
  slot->uses = pending.uses;
  for (id<MTLTexture> t in slot->uses)
    [service->leases setObject:@([service->leases objectForKey:t].unsignedIntegerValue + 1) forKey:t];
  service->pending = pending.bytes;
  s->scale = f->scale;
  s->last = s->base.serial = slot->serial = f->serial;
  s->base.atlas_generation = f->atlas_generation;
  slot->target = slot->previous = target;
  slot->buffer = cb;
  slot->readback = rb;
  return IV_OK;
}

iv_result iv_gpu_encode(iv_gpu *gpu, const iv_gpu_pass *pass, const uint8_t *packet,
                        size_t length, iv_gpu_lease *out) {
  if (!pass || pass->struct_size < sizeof(*pass) || !packet || !out || pass->slot >= IV_SLOTS)
    return IV_INVALID;
  if (pass->backend != IV_GPU_METAL) return IV_UNSUPPORTED;
  IVSurface *s = find_surface(gpu, pass->surface);
  if (!s) return IV_STALE;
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
  // Pixel payloads can dwarf the instance data. Grow only when the decoder
  // needs more instance space. Reserve one extra record for the damage clear.
  const size_t stride = MB_INST * sizeof(float);
  iv_frame f = {.struct_size = sizeof(f)};
  iv_result result;
  for (;;) {
    size_t room = slot->instances.length;
    if (!room) {
      slot->instances = mb_new_buf(MIN(length, 16384) + stride, MTLResourceStorageModeShared);
      room = slot->instances.length;
    }
    if (!slot->instances.contents) return IV_NO_SPACE;
    result = iv_wire_decode(packet, length, &s->base, &f, slot->instances.contents, (room - stride) / sizeof(float));
    if (result != IV_NO_SPACE || room >= length + stride) break;
    slot->instances = mb_new_buf(MIN(room * 4, length + stride), MTLResourceStorageModeShared);
    if (!slot->instances) return IV_NO_SPACE;
  }
  if (result != IV_OK) return result;
  if (f.serial <= s->last) return IV_STALE;
  if (f.slot != pass->slot || f.width != target.width || f.height != target.height ||
      f.backdrop != pass->backdrop_id || (!!bg != !!f.backdrop)) return IV_INVALID;
  @autoreleasepool {
    result = render(s, slot, &f, cb, target, bg);
  }
  if (result == IV_OK) *out = (iv_gpu_lease){f.epoch, f.generation, f.serial, f.surface, f.slot};
  return result;
}

iv_result iv_gpu_retire(iv_gpu *gpu, const iv_gpu_lease *lease) {
  if (!lease || lease->slot >= IV_SLOTS) return IV_INVALID;
  IVSurface *s = find_surface(gpu, lease->surface);
  if (!s || gpu->epoch != lease->epoch || s->base.generation != lease->generation) return IV_STALE;
  IVSlot *slot = &s->slot[lease->slot];
  if (!slot->buffer || slot->serial != lease->serial) return IV_STALE;
  MTLCommandBufferStatus status = slot->buffer.status;
  if (status == MTLCommandBufferStatusNotEnqueued || status == MTLCommandBufferStatusError) {
    if (slot->readback >= 0 && status == MTLCommandBufferStatusNotEnqueued)
      atomic_store(&state(s)->ad_rb_busy[slot->readback], 0);
    reset_surface(s);
  } else if (status != MTLCommandBufferStatusCompleted) {
    return IV_NO_SPACE;
  }
  for (id<MTLTexture> t in slot->uses) {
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
  IVSurface *s = find_surface(gpu, surface);
  return s && !ad_settled(state(s));
}
