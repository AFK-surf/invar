#include <stdatomic.h>

@interface IVImage : NSObject {
 @public
  int state, w, h, ow, oh;
  NSMutableData *pixels;
}
@end
@implementation IVImage
@end

static NSMutableDictionary<NSNumber *, IVImage *> *images;
static int next_image;
static size_t queued_bytes;
static _Atomic size_t decoded_bytes;
enum { MaxImages = 2048, MaxDecodedBytes = 32 * IV_MAX_BYTES };
static dispatch_queue_t decode_queue;

static void swizzle(uint8_t *out, const uint8_t *src, size_t bytes) {
  for (size_t i = 0; i < bytes; i += 4) {
    uint8_t r = src[i];
    out[i] = src[i + 2];
    out[i + 1] = src[i + 1];
    out[i + 2] = r;
    out[i + 3] = src[i + 3];
  }
}

static IVImage *decode(NSData *data, int limit) {
  IVImage *im = [IVImage new];
  int w, h;
  if (mb_raw_premul_parse(data.bytes, data.length, &w, &h)) {
    im->ow = w;
    im->oh = h;
    mb_raw_premul_target_size(w, h, limit, IV_MAX_SIDE, &im->w, &im->h);
    size_t n = (size_t)im->w * im->h * 4;
    if (n >= IV_MAX_BYTES) return nil;
    im->pixels = [NSMutableData dataWithLength:n];
    const uint8_t *src = (const uint8_t *)data.bytes + MB_RAW_PREMUL_HEADER_BYTES;
    if (im->w == w && im->h == h) swizzle(im->pixels.mutableBytes, src, n);
    else {
      mb_raw_premul_downscale(src, w, h, im->pixels.mutableBytes, im->w, im->h);
      swizzle(im->pixels.mutableBytes, im->pixels.bytes, n);
    }
    return im;
  }
  CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL);
  if (!source) return nil;
  NSDictionary *props = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
  BOOL rotated = [props[(__bridge id)kCGImagePropertyOrientation] intValue] >= 5;
  w = [props[(__bridge id)kCGImagePropertyPixelWidth] intValue];
  h = [props[(__bridge id)kCGImagePropertyPixelHeight] intValue];
  im->ow = rotated ? h : w;
  im->oh = rotated ? w : h;
  int tw, th;
  mb_raw_premul_target_size(w, h, limit, IV_MAX_SIDE, &tw, &th);
  if (w <= 0 || h <= 0 || (size_t)tw * th * 4 >= IV_MAX_BYTES) { CFRelease(source); return nil; }
  NSDictionary *opts = @{(__bridge id)kCGImageSourceCreateThumbnailFromImageAlways: @YES,
                         (__bridge id)kCGImageSourceCreateThumbnailWithTransform: @YES,
                         (__bridge id)kCGImageSourceThumbnailMaxPixelSize: @(MAX(tw, th))};
  CGImageRef image = CGImageSourceCreateThumbnailAtIndex(source, 0, (__bridge CFDictionaryRef)opts);
  CFRelease(source);
  if (!image) return nil;
  im->w = (int)CGImageGetWidth(image);
  im->h = (int)CGImageGetHeight(image);
  size_t n = (size_t)im->w * im->h * 4;
  if (!n || n >= IV_MAX_BYTES) { CGImageRelease(image); return nil; }
  im->pixels = [NSMutableData dataWithLength:n];
  CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGContextRef ctx = CGBitmapContextCreate(im->pixels.mutableBytes, im->w, im->h, 8, 4 * im->w, space,
                                           kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  CGColorSpaceRelease(space);
  if (ctx) {
    CGContextDrawImage(ctx, CGRectMake(0, 0, im->w, im->h), image);
    CGContextRelease(ctx);
  }
  CGImageRelease(image);
  return ctx ? im : nil;
}

static inline uint64_t frame_idx_of(uint64_t age) { return age > 0 ? (age - 1) / 3 : 0; }

static iv_result unbind_image(IVSurface *s, NSNumber *key) {
  iv_host_res before, after;
  iv_host_resources(s->host, &before);
  iv_update u = {.id = (uint32_t)key.intValue, .format = IV_DROP};
  iv_result rc = iv_host_image(s->host, &u);
  if (rc == IV_OK) {
    [s->bound_images removeObjectForKey:key];
    iv_host_resources(s->host, &after);
    if (after.pending_drops <= before.pending_drops && s->extra_unbinds_since_submit < IV_MAX_UPDATES + 1)
      ++s->extra_unbinds_since_submit;
  }
  return rc;
}

static iv_result evict_image_parent_order(IVSurface *s, uint64_t cur_frame_idx, uint32_t *order_ids,
                                          uint32_t *order_count) {
  (void)order_ids;
  (void)order_count;
  NSNumber *victim = nil;
  uint64_t oldest_idx = cur_frame_idx;
  for (NSNumber *key in s->bound_images) {
    uint64_t fidx = frame_idx_of(s->bound_images[key].unsignedLongLongValue);
    if (fidx < oldest_idx) {
      oldest_idx = fidx;
      victim = key;
    }
  }
  return victim ? unbind_image(s, victim) : IV_LIMIT;
}

static iv_result evict_image_below(IVSurface *s, uint64_t limit_seq) {
  NSNumber *victim = nil;
  uint64_t oldest = limit_seq;
  for (NSNumber *key in s->bound_images) {
    uint64_t age = s->bound_images[key].unsignedLongLongValue;
    if (age < oldest) {
      oldest = age;
      victim = key;
    }
  }
  return victim ? unbind_image(s, victim) : IV_LIMIT;
}

static iv_result evict_image_no_ops(IVSurface *s, uint64_t scene_seq) {
  NSNumber *victim = nil;
  uint64_t oldest = scene_seq;
  for (NSNumber *key in s->bound_images) {
    uint64_t age = s->bound_images[key].unsignedLongLongValue;
    if (age >= scene_seq) continue;
    if (iv_host_image_needs_drop(s->host, (uint32_t)key.intValue)) continue;
    if (age < oldest) {
      oldest = age;
      victim = key;
    }
  }
  if (victim) return unbind_image(s, victim);
  return evict_image_below(s, scene_seq);
}

// A sent image can occupy its ID until the next successful encode.
// Drain tombstones privately, then cancel to force full replay.
// No intermediate frame or ticket is published to the consumer.
static iv_result drain_drops(IVSurface *s, uint8_t *packet, uint64_t cur_frame_idx, BOOL raw_mode, uint64_t raw_limit,
                             uint32_t *order_ids, uint32_t *order_count) {
  iv_frame empty = frame;
  empty.instance_count = empty.damage_count = 0;
  empty.op_count = 0;
  empty.ops_first_seq = 0;
  empty.ops = NULL;
  empty.ops_bytes = 0;
  empty.ops_wire = NULL;
  size_t length;
  iv_gpu_lease lease;
  iv_result rc;
  do {
    rc = iv_host_encode(s->host, &empty, NULL, 0, packet, IV_MAX_BYTES, &length, &lease);
  } while (rc == IV_LIMIT &&
           (raw_mode ? evict_image_below(s, raw_limit)
                     : evict_image_parent_order(s, cur_frame_idx, order_ids, order_count)) == IV_OK);
  if (rc != IV_OK) return rc;
  iv_host_retire(s->host, &lease, IV_CANCELED);
  iv_frame next;
  rc = iv_host_begin(s->host, lease.slot, &s->target_bounds, &next);
  if (rc != IV_OK) return rc;
  s->extra_unbinds_since_submit = 0;
  frame.serial = next.serial;
  frame.ticket = next.ticket;
  return IV_OK;
}

typedef struct {
  uint32_t ids[IV_MAX_UPDATES];
  uint32_t count;
  BOOL overflow;
} IVIdList;

static BOOL id_list_has(const IVIdList *list, uint32_t id) {
  for (uint32_t i = 0; i < list->count; ++i)
    if (list->ids[i] == id) return YES;
  return NO;
}

static void id_list_add(IVIdList *list, uint32_t id) {
  if (id_list_has(list, id)) return;
  if (list->count < IV_MAX_UPDATES) list->ids[list->count++] = id;
  else list->overflow = YES;
}

static void collect_instance_image_ids(const float *data, int count, float max_img, uint32_t backdrop,
                                       IVIdList *out) {
  for (int i = 0; i < count; i++, data += IV_INSTANCE_FLOATS) {
    float tid = mb_inst_tid(data);
    if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == backdrop) continue;
    id_list_add(out, (uint32_t)tid);
  }
}

// Collect exact distinct ready image IDs referenced by a single LAYER_RENDER op (preserving > IV_MAX_UPDATES overflow).
static void collect_op_ready_images(const iv_op *op, float max_img, uint32_t backdrop, IVIdList *out,
                                    uint32_t *total_distinct_out, size_t *total_bytes_out) {
  out->count = 0;
  out->overflow = NO;
  if (total_distinct_out) *total_distinct_out = 0;
  if (total_bytes_out) *total_bytes_out = 0;
  if (!op || op->kind != IV_OP_LAYER_RENDER || !op->u.layer_render.instance_count) return;
  NSMutableSet<NSNumber *> *seen = nil;
  const float *data = op->u.layer_render.instances;
  uint32_t n = op->u.layer_render.instance_count;
  uint32_t distinct = 0;
  size_t sum_bytes = 0;
  for (uint32_t i = 0; i < n; ++i, data += IV_INSTANCE_FLOATS) {
    float tid = mb_inst_tid(data);
    if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == backdrop) continue;
    uint32_t id = (uint32_t)tid;
    IVImage *im = images[@(id)];
    if (!im || im->state != 1) continue;
    if (out->count < IV_MAX_UPDATES) {
      if (id_list_has(out, id)) continue;
      out->ids[out->count++] = id;
      ++distinct;
      sum_bytes += im->pixels.length;
    } else {
      if (!seen) {
        seen = [NSMutableSet setWithCapacity:IV_MAX_UPDATES + 16];
        for (uint32_t k = 0; k < out->count; ++k) [seen addObject:@(out->ids[k])];
      }
      if ([seen containsObject:@(id)]) continue;
      [seen addObject:@(id)];
      out->overflow = YES;
      ++distinct;
      sum_bytes += im->pixels.length;
    }
  }
  if (total_distinct_out) *total_distinct_out = distinct;
  if (total_bytes_out) *total_bytes_out = sum_bytes;
}

static NSSet<NSNumber *> *pin_images_with_ops(IVSurface *s, const float *data, int count, BOOL collect,
                                              const iv_op *ops, uint32_t op_count,
                                              NSSet<NSNumber *> **op_missing_out) {
  s->image_frame_seq += 3;
  uint64_t scene_seq = s->image_frame_seq;
  uint64_t op_seq = scene_seq - 1;
  float max_img = (float)(ivo_shader_enabled() ? IV_LAYER_TEX_BASE : 0xffffffU);
  IVIdList scene_ids = {0};
  collect_instance_image_ids(data, count, max_img, frame.backdrop, &scene_ids);
  NSMutableSet<NSNumber *> *missing = nil;
  NSMutableSet<NSNumber *> *op_missing = nil;
  for (uint32_t i = 0; i < scene_ids.count; ++i) {
    NSNumber *key = @(scene_ids.ids[i]);
    if (s->bound_images[key]) {
      s->bound_images[key] = @(scene_seq);
    } else if (collect) {
      if (!missing) missing = [NSMutableSet new];
      [missing addObject:key];
    }
  }
  for (uint32_t i = 0; i < op_count; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    IVIdList op_ids = {0};
    collect_instance_image_ids(ops[i].u.layer_render.instances, (int)ops[i].u.layer_render.instance_count,
                               max_img, frame.backdrop, &op_ids);
    for (uint32_t j = 0; j < op_ids.count; ++j) {
      NSNumber *key = @(op_ids.ids[j]);
      if (s->bound_images[key]) {
        if (!id_list_has(&scene_ids, op_ids.ids[j])) s->bound_images[key] = @(op_seq);
      } else if (collect && ![missing containsObject:key]) {
        IVImage *im = images[key];
        if (!im || im->state != 1) continue;
        if (!op_missing) op_missing = [NSMutableSet new];
        [op_missing addObject:key];
      }
    }
  }
  if (op_missing_out) *op_missing_out = op_missing;
  return missing;
}

static NSSet<NSNumber *> *pin_images(IVSurface *s, const float *data, int count, BOOL collect) {
  return pin_images_with_ops(s, data, count, collect, NULL, 0, NULL);
}

static uint32_t host_count_new_phys(const iv_host *h, const uint32_t *ids, uint32_t count);
static iv_result host_bind_single_with_rule(IVSurface *s, uint32_t id, uint64_t stamp_seq, uint64_t cur_frame_idx,
                                            BOOL raw_mode, uint64_t raw_limit, uint32_t *order_ids,
                                            uint32_t *order_count, uint8_t *packet, BOOL stop_on_limit);

static iv_result bind_images(IVSurface *s, NSSet<NSNumber *> *missing, NSSet<NSNumber *> *op_missing,
                             uint8_t *packet) {
  (void)op_missing;
  uint64_t scene_seq = s->image_frame_seq;
  uint64_t cur_frame_idx = frame_idx_of(scene_seq);
  for (NSNumber *key in missing) {
    IVImage *im = images[key];
    if (!im || im->state != 1) return IV_INVALID;
  }
  if (missing.count > IV_MAX_UPDATES) return IV_LIMIT;
  uint32_t m_ids[IV_MAX_UPDATES];
  uint32_t m_cnt = 0;
  for (NSNumber *key in missing) m_ids[m_cnt++] = (uint32_t)key.intValue;
  iv_host_res rs;
  iv_host_resources(s->host, &rs);
  while (rs.live_images + m_cnt > IV_MAX_UPDATES) {
    iv_result rc = evict_image_below(s, scene_seq);
    if (rc != IV_OK) return rc;
    iv_host_resources(s->host, &rs);
  }
  uint32_t new_phys = host_count_new_phys(s->host, m_ids, m_cnt);
  if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
    iv_result rc = drain_drops(s, packet, cur_frame_idx, YES, scene_seq, NULL, NULL);
    if (rc != IV_OK) return rc;
  }
  for (uint32_t i = 0; i < m_cnt; ++i) {
    iv_result rc = host_bind_single_with_rule(s, m_ids[i], scene_seq, cur_frame_idx, YES, scene_seq, NULL, NULL,
                                              packet, NO);
    if (rc != IV_OK) return rc;
  }
  return IV_OK;
}

typedef struct {
  iv_host_sim host;
  uint32_t ids[IV_MAX_UPDATES];
  uint64_t ages[IV_MAX_UPDATES];
  uint32_t count;
} IVSimState;

static void sim_state_init(IVSimState *st, IVSurface *s, const uint32_t *order_ids, uint32_t order_count) {
  iv_host_sim_init(&st->host, s->host, s->extra_unbinds_since_submit);
  st->count = 0;
  for (uint32_t i = 0; i < order_count && st->count < IV_MAX_UPDATES; ++i) {
    uint32_t id = order_ids[i];
    NSNumber *age = s->bound_images[@(id)];
    if (!age) continue;
    st->ids[st->count] = id;
    st->ages[st->count] = age.unsignedLongLongValue;
    ++st->count;
  }
}

static int sim_find(const IVSimState *st, uint32_t id) {
  for (uint32_t i = 0; i < st->count; ++i)
    if (st->ids[i] == id) return (int)i;
  return -1;
}

static void sim_set_age(IVSimState *st, uint32_t id, uint64_t age) {
  int idx = sim_find(st, id);
  if (idx >= 0) {
    st->ages[idx] = age;
    return;
  }
  if (st->count < IV_MAX_UPDATES) {
    st->ids[st->count] = id;
    st->ages[st->count] = age;
    ++st->count;
  }
}

static iv_result sim_unbind_at(IVSimState *st, uint32_t idx) {
  uint32_t id = st->ids[idx];
  iv_result rc = iv_host_sim_drop(&st->host, id);
  if (rc == IV_OK) {
    if (idx + 1U < st->count) {
      memmove(&st->ids[idx], &st->ids[idx + 1U], (st->count - idx - 1U) * sizeof(uint32_t));
      memmove(&st->ages[idx], &st->ages[idx + 1U], (st->count - idx - 1U) * sizeof(uint64_t));
    }
    --st->count;
  }
  return rc;
}

static iv_result sim_evict_parent_dict(IVSimState *st, NSMutableDictionary<NSNumber *, NSNumber *> *sim_bound,
                                       uint64_t cur_frame_idx) {
  NSNumber *victim = nil;
  uint64_t oldest_idx = cur_frame_idx;
  for (NSNumber *key in sim_bound) {
    uint64_t fidx = frame_idx_of(sim_bound[key].unsignedLongLongValue);
    if (fidx < oldest_idx) {
      oldest_idx = fidx;
      victim = key;
    }
  }
  if (!victim) return IV_LIMIT;
  int idx = sim_find(st, (uint32_t)victim.unsignedIntValue);
  if (idx < 0) return IV_LIMIT;
  iv_result rc = sim_unbind_at(st, (uint32_t)idx);
  if (rc == IV_OK) [sim_bound removeObjectForKey:victim];
  return rc;
}

static iv_result sim_evict_parent(IVSimState *st, uint64_t cur_frame_idx) {
  int victim = -1;
  uint64_t oldest_idx = cur_frame_idx;
  for (uint32_t i = 0; i < st->count; ++i) {
    uint64_t fidx = frame_idx_of(st->ages[i]);
    if (fidx < oldest_idx) {
      oldest_idx = fidx;
      victim = (int)i;
    }
  }
  return victim >= 0 ? sim_unbind_at(st, (uint32_t)victim) : IV_LIMIT;
}

static iv_result sim_evict_below(IVSimState *st, uint64_t limit_seq) {
  int victim = -1;
  uint64_t oldest = limit_seq;
  for (uint32_t i = 0; i < st->count; ++i) {
    if (st->ages[i] < oldest) {
      oldest = st->ages[i];
      victim = (int)i;
    }
  }
  return victim >= 0 ? sim_unbind_at(st, (uint32_t)victim) : IV_LIMIT;
}

static void sim_drain_drops(IVSimState *st) { iv_host_sim_drain_drops(&st->host); }

static uint32_t sim_count_new_phys(const iv_host_sim *h, const uint32_t *ids, uint32_t count) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < count; ++i)
    if (!iv_host_sim_has_tombstone(h, ids[i])) ++n;
  return n;
}

static uint32_t host_count_new_phys(const iv_host *h, const uint32_t *ids, uint32_t count) {
  uint32_t n = 0;
  for (uint32_t i = 0; i < count; ++i)
    if (!iv_host_image_has_tombstone(h, ids[i])) ++n;
  return n;
}

static iv_result host_bind_single_with_rule(IVSurface *s, uint32_t id, uint64_t stamp_seq, uint64_t cur_frame_idx,
                                            BOOL raw_mode, uint64_t raw_limit, uint32_t *order_ids,
                                            uint32_t *order_count, uint8_t *packet, BOOL stop_on_limit) {
  IVImage *im = images[@(id)];
  if (!im || im->state != 1) return IV_INVALID;
  iv_update u = {id, IV_BGRA8_PREMUL, {0, 0, (uint32_t)im->w, (uint32_t)im->h},
                 (uint32_t)im->pixels.length, im->pixels.bytes};
  iv_result rc = iv_host_image(s->host, &u);
  while (rc == IV_LIMIT) {
    iv_host_res rs;
    iv_host_resources(s->host, &rs);
    unsigned need_phys = iv_host_image_has_tombstone(s->host, id) ? 0U : 1U;
    if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
      rc = drain_drops(s, packet, cur_frame_idx, raw_mode, raw_limit, order_ids, order_count);
      if (rc != IV_OK) return rc;
    } else {
      rc = raw_mode ? evict_image_below(s, raw_limit)
                    : evict_image_parent_order(s, cur_frame_idx, order_ids, order_count);
      if (rc != IV_OK) return stop_on_limit ? IV_LIMIT : rc;
      iv_host_resources(s->host, &rs);
      need_phys = iv_host_image_has_tombstone(s->host, id) ? 0U : 1U;
      if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
        rc = drain_drops(s, packet, cur_frame_idx, raw_mode, raw_limit, order_ids, order_count);
        if (rc != IV_OK) return rc;
      }
    }
    rc = iv_host_image(s->host, &u);
  }
  if (rc == IV_OK) {
    s->bound_images[@(id)] = @(stamp_seq);
    if (order_ids && order_count) {
      BOOL found = NO;
      for (uint32_t k = 0; k < *order_count; ++k)
        if (order_ids[k] == id) { found = YES; break; }
      if (!found && *order_count < IV_MAX_UPDATES) order_ids[(*order_count)++] = id;
    }
  }
  return rc;
}

static BOOL sim_ops_prefix_lossless(const iv_host_sim *h, const iv_op *ops, uint32_t k, float max_img,
                                    uint32_t backdrop) {
  for (uint32_t i = 0; i < k; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    const float *d = ops[i].u.layer_render.instances;
    uint32_t n = ops[i].u.layer_render.instance_count;
    for (uint32_t j = 0; j < n; ++j, d += IV_INSTANCE_FLOATS) {
      float tid = mb_inst_tid(d);
      if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == backdrop) continue;
      uint32_t id = (uint32_t)tid;
      IVImage *im = images[@(id)];
      if (!im || im->state != 1) continue;
      if (!iv_host_sim_has_pixels(h, id)) return NO;
    }
  }
  return YES;
}

typedef enum {
  IV_PATH_P_OK = 0,
  IV_PATH_P_REPLACED = 1,
  IV_PATH_P_FAILED = 2,
} IVPathPOutcome;

static IVPathPOutcome sim_run_path_p(IVSimState *st, NSMutableDictionary<NSNumber *, NSNumber *> *src_bound,
                                     const IVIdList *scene_ids, NSArray<NSNumber *> *scene_missing_ord,
                                     NSArray<NSNumber *> *op_missing_ord, const iv_op *ops, uint32_t op_count,
                                     const size_t *op_prefix_bytes, uint32_t eff_dmg, uint32_t inst_count,
                                     uint64_t scene_seq, uint64_t op_seq, uint64_t cur_frame_idx, float max_img,
                                     uint32_t backdrop, uint32_t *k_out, BOOL *parent_drain_reachable_out) {
  *k_out = 0;
  if (parent_drain_reachable_out) *parent_drain_reachable_out = NO;
  NSMutableDictionary<NSNumber *, NSNumber *> *sim_bound = [src_bound mutableCopy];

  // 1. Pin resident scene images; validate missing scene images.
  for (uint32_t i = 0; i < scene_ids->count; ++i) {
    uint32_t id = scene_ids->ids[i];
    if (sim_find(st, id) >= 0) {
      sim_set_age(st, id, scene_seq);
      sim_bound[@(id)] = @(scene_seq);
    } else {
      IVImage *im = images[@(id)];
      if (!im || im->state != 1) return IV_PATH_P_FAILED;
    }
  }
  if (scene_ids->overflow || scene_missing_ord.count > IV_MAX_UPDATES) return IV_PATH_P_FAILED;

  // 2. Pin resident op-only images.
  for (uint32_t i = 0; i < op_count; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    const float *d = ops[i].u.layer_render.instances;
    uint32_t n = ops[i].u.layer_render.instance_count;
    for (uint32_t j = 0; j < n; ++j, d += IV_INSTANCE_FLOATS) {
      float tid = mb_inst_tid(d);
      if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == backdrop) continue;
      uint32_t id = (uint32_t)tid;
      if (sim_find(st, id) >= 0 && !id_list_has(scene_ids, id)) {
        sim_set_age(st, id, op_seq);
        sim_bound[@(id)] = @(op_seq);
      }
    }
  }

  // 3. Bind missing scene images in frozen parent NSMutableSet enumeration order.
  uint32_t sm_count = (uint32_t)scene_missing_ord.count;
  if (sm_count > 0) {
    uint32_t sm_ids[IV_MAX_UPDATES];
    for (uint32_t i = 0; i < sm_count; ++i) sm_ids[i] = (uint32_t)scene_missing_ord[i].unsignedIntValue;
    iv_host_res rs;
    iv_host_sim_resources(&st->host, &rs);
    while (rs.live_images + sm_count > IV_MAX_UPDATES) {
      if (sim_evict_parent_dict(st, sim_bound, cur_frame_idx) != IV_OK) return IV_PATH_P_FAILED;
      iv_host_sim_resources(&st->host, &rs);
    }
    if (parent_drain_reachable_out && !st->host.replay) {
      unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
      if (parent_drops > 0 && rs.live_images + parent_drops + sm_count > IV_MAX_UPDATES)
        *parent_drain_reachable_out = YES;
    }
    uint32_t new_phys = sim_count_new_phys(&st->host, sm_ids, sm_count);
    if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
    for (uint32_t i = 0; i < sm_count; ++i) {
      uint32_t id = sm_ids[i];
      IVImage *im = images[@(id)];
      iv_result rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->pixels.length);
      while (rc == IV_LIMIT) {
        iv_host_sim_resources(&st->host, &rs);
        if (parent_drain_reachable_out && !st->host.replay) {
          unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
          if (parent_drops > 0 && rs.live_images + parent_drops >= IV_MAX_UPDATES) *parent_drain_reachable_out = YES;
        }
        unsigned need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
        if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
          sim_drain_drops(st);
        } else {
          if (sim_evict_parent_dict(st, sim_bound, cur_frame_idx) != IV_OK) return IV_PATH_P_FAILED;
          iv_host_sim_resources(&st->host, &rs);
          if (parent_drain_reachable_out && !st->host.replay) {
            unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
            if (parent_drops > 0 && rs.live_images + parent_drops >= IV_MAX_UPDATES) *parent_drain_reachable_out = YES;
          }
          need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
          if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
        }
        rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->pixels.length);
      }
      if (rc != IV_OK) return IV_PATH_P_FAILED;
      sim_set_age(st, id, scene_seq);
      sim_bound[@(id)] = @(scene_seq);
    }
  }

  // 4. Parent-exact op-only best-effort loop in frozen parent NSMutableSet enumeration order.
  for (NSNumber *op_num in op_missing_ord) {
    uint32_t id = (uint32_t)op_num.unsignedIntValue;
    if (sim_find(st, id) >= 0) continue;
    IVImage *im = images[@(id)];
    if (!im || im->state != 1) continue;
    iv_host_res rs;
    iv_host_sim_resources(&st->host, &rs);
    if (rs.live_images >= IV_MAX_UPDATES) {
      if (sim_evict_parent_dict(st, sim_bound, cur_frame_idx) != IV_OK) break;
      iv_host_sim_resources(&st->host, &rs);
    }
    if (parent_drain_reachable_out && !st->host.replay) {
      unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
      if (parent_drops > 0 && rs.live_images + parent_drops + 1U > IV_MAX_UPDATES) *parent_drain_reachable_out = YES;
    }
    unsigned need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
    if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
    iv_result rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->pixels.length);
    while (rc == IV_LIMIT) {
      iv_host_sim_resources(&st->host, &rs);
      if (parent_drain_reachable_out && !st->host.replay) {
        unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
        if (parent_drops > 0 && rs.live_images + parent_drops >= IV_MAX_UPDATES) *parent_drain_reachable_out = YES;
      }
      need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
      if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
        sim_drain_drops(st);
      } else {
        if (sim_evict_parent_dict(st, sim_bound, cur_frame_idx) != IV_OK) break;
        iv_host_sim_resources(&st->host, &rs);
        if (parent_drain_reachable_out && !st->host.replay) {
          unsigned parent_drops = rs.pending_drops + st->host.extra_unbinds;
          if (parent_drops > 0 && rs.live_images + parent_drops >= IV_MAX_UPDATES) *parent_drain_reachable_out = YES;
        }
        need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
        if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
      }
      rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->pixels.length);
    }
    if (rc == IV_OK) {
      sim_set_age(st, id, op_seq);
      sim_bound[@(id)] = @(op_seq);
    }
  }

  // 5. Parent-exact encode shrink loop (k = op_count, /=2, ..., 1 -> REPLACED check -> 0 + NO_OPS eviction).
  uint32_t op_n = op_count;
  for (;;) {
    iv_result rc = iv_host_sim_encode(&st->host, eff_dmg, inst_count, op_prefix_bytes[op_n]);
    if (rc == IV_OK) {
      *k_out = op_n;
      return IV_PATH_P_OK;
    }
    if (op_n == 1U && ivo_can_replace_head(eff_dmg, inst_count)) return IV_PATH_P_REPLACED;
    if (op_n > 0U) {
      op_n /= 2U;
      continue;
    }
    while (sim_evict_parent_dict(st, sim_bound, cur_frame_idx) == IV_OK) {
      if (iv_host_sim_encode(&st->host, eff_dmg, inst_count, 0U) == IV_OK) {
        *k_out = 0;
        return IV_PATH_P_OK;
      }
    }
    return IV_PATH_P_FAILED;
  }
}

// Helper for Path F L3: try binding `need_ids[0..need_count-1]` using minimal prefix of `victims[0..victim_count-1]`.
static BOOL sim_l3_try_bind_set(const IVSimState *base, const uint32_t *need_ids, uint32_t need_count,
                                const uint32_t *victims, uint32_t victim_count, uint64_t op_seq,
                                IVSimState *out_state, uint32_t *out_evict_count, BOOL *out_drained) {
  IVSimState t = *base;
  uint32_t evicted = 0;
  BOOL drained = NO;
  if (need_count > 0) {
    iv_host_res rs;
    iv_host_sim_resources(&t.host, &rs);
    while (rs.live_images + need_count > IV_MAX_UPDATES) {
      if (evicted >= victim_count) return NO;
      int idx = sim_find(&t, victims[evicted++]);
      if (idx < 0 || sim_unbind_at(&t, (uint32_t)idx) != IV_OK) return NO;
      iv_host_sim_resources(&t.host, &rs);
    }
    uint32_t new_phys = sim_count_new_phys(&t.host, need_ids, need_count);
    if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
      sim_drain_drops(&t);
      drained = YES;
    }
    for (uint32_t i = 0; i < need_count; ++i) {
      uint32_t id = need_ids[i];
      IVImage *im = images[@(id)];
      if (!im || im->state != 1) return NO;
      iv_result rc = iv_host_sim_bind(&t.host, id, (uint32_t)im->pixels.length);
      while (rc == IV_LIMIT) {
        iv_host_sim_resources(&t.host, &rs);
        unsigned need_phys = iv_host_sim_has_tombstone(&t.host, id) ? 0U : 1U;
        if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
          sim_drain_drops(&t);
          drained = YES;
        } else {
          if (evicted >= victim_count) return NO;
          int idx = sim_find(&t, victims[evicted++]);
          if (idx < 0 || sim_unbind_at(&t, (uint32_t)idx) != IV_OK) return NO;
          iv_host_sim_resources(&t.host, &rs);
          need_phys = iv_host_sim_has_tombstone(&t.host, id) ? 0U : 1U;
          if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
            sim_drain_drops(&t);
            drained = YES;
          }
        }
        rc = iv_host_sim_bind(&t.host, id, (uint32_t)im->pixels.length);
      }
      if (rc != IV_OK) return NO;
      sim_set_age(&t, id, op_seq);
    }
  }
  if (out_state) *out_state = t;
  if (out_evict_count) *out_evict_count = evicted;
  if (out_drained) *out_drained = drained;
  return YES;
}

static uint32_t sim_build_ordered_victims(const IVSimState *st, uint64_t op_seq, const IVIdList *exclude,
                                          uint32_t *out_victims) {
  uint32_t idxs[IV_MAX_UPDATES];
  uint32_t n = 0;
  for (uint32_t i = 0; i < st->count; ++i) {
    if (st->ages[i] >= op_seq) continue;
    if (exclude && id_list_has(exclude, st->ids[i])) continue;
    idxs[n++] = i;
  }
  // Stable insertion sort by ascending raw age.
  for (uint32_t i = 1; i < n; ++i) {
    uint32_t cur = idxs[i];
    uint64_t age = st->ages[cur];
    uint32_t j = i;
    while (j > 0 && st->ages[idxs[j - 1]] > age) {
      idxs[j] = idxs[j - 1];
      --j;
    }
    idxs[j] = cur;
  }
  for (uint32_t i = 0; i < n; ++i) out_victims[i] = st->ids[idxs[i]];
  return n;
}

static void sort_ids_desc_bytes_asc_id(uint32_t *ids, uint32_t count) {
  for (uint32_t i = 1; i < count; ++i) {
    uint32_t cur = ids[i];
    size_t cb = images[@(cur)]->pixels.length;
    uint32_t j = i;
    while (j > 0) {
      uint32_t prev = ids[j - 1];
      size_t pb = images[@(prev)]->pixels.length;
      if (pb > cb || (pb == cb && prev < cur)) break;
      ids[j] = prev;
      --j;
    }
    ids[j] = cur;
  }
}

typedef struct {
  BOOL ok;
  uint32_t k_f;
  BOOL head_preuploaded;
  BOOL did_prep_evict;
} IVPathFResult;

static IVPathFResult sim_run_path_f(IVSimState *st, const IVIdList *scene_ids, const iv_op *ops, uint32_t op_count,
                                    const size_t *op_prefix_bytes, uint32_t eff_dmg, uint32_t inst_count,
                                    uint64_t scene_seq, uint64_t op_seq, uint64_t dropped_op_seq, float max_img,
                                    uint32_t backdrop) {
  IVPathFResult res = {NO, 0, NO, NO};
  if (scene_ids->overflow) return res;

  // L2: Pin scene to scene_seq, ops[0] resident to op_seq, ops[1..end] resident to dropped_op_seq.
  IVIdList scene_missing = {0};
  for (uint32_t i = 0; i < scene_ids->count; ++i) {
    uint32_t id = scene_ids->ids[i];
    if (sim_find(st, id) >= 0) {
      sim_set_age(st, id, scene_seq);
    } else {
      IVImage *im = images[@(id)];
      if (!im || im->state != 1) return res;
      id_list_add(&scene_missing, id);
    }
  }
  for (uint32_t i = 0; i < op_count; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    uint64_t stamp = (i == 0) ? op_seq : dropped_op_seq;
    const float *d = ops[i].u.layer_render.instances;
    uint32_t n = ops[i].u.layer_render.instance_count;
    for (uint32_t j = 0; j < n; ++j, d += IV_INSTANCE_FLOATS) {
      float tid = mb_inst_tid(d);
      if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == backdrop) continue;
      uint32_t id = (uint32_t)tid;
      int idx = sim_find(st, id);
      if (idx >= 0 && st->ages[idx] < stamp) st->ages[idx] = stamp;
    }
  }

  // Bind missing scene images via raw-age eviction < scene_seq.
  if (scene_missing.count > 0) {
    iv_host_res rs;
    iv_host_sim_resources(&st->host, &rs);
    while (rs.live_images + scene_missing.count > IV_MAX_UPDATES) {
      if (sim_evict_below(st, scene_seq) != IV_OK) return res;
      iv_host_sim_resources(&st->host, &rs);
    }
    uint32_t new_phys = sim_count_new_phys(&st->host, scene_missing.ids, scene_missing.count);
    if (rs.live_images + rs.tombstones + new_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
    for (uint32_t i = 0; i < scene_missing.count; ++i) {
      uint32_t id = scene_missing.ids[i];
      IVImage *im = images[@(id)];
      iv_result rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->pixels.length);
      while (rc == IV_LIMIT) {
        iv_host_sim_resources(&st->host, &rs);
        unsigned need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
        if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) {
          sim_drain_drops(st);
        } else {
          if (sim_evict_below(st, scene_seq) != IV_OK) return res;
          iv_host_sim_resources(&st->host, &rs);
          need_phys = iv_host_sim_has_tombstone(&st->host, id) ? 0U : 1U;
          if (rs.live_images + rs.tombstones + need_phys > IV_MAX_UPDATES && rs.tombstones > 0) sim_drain_drops(st);
        }
        rc = iv_host_sim_bind(&st->host, id, (uint32_t)im->pixels.length);
      }
      if (rc != IV_OK) return res;
      sim_set_age(st, id, scene_seq);
    }
  }

  // L3: Lossless op-prefix bind + largest-first pre-upload + V_joint prep-eviction.
  uint32_t bound_prefix = 0;
  for (uint32_t i = 0; i < op_count; ++i) {
    IVIdList all_ready = {0};
    uint32_t distinct = 0;
    size_t sum_bytes = 0;
    collect_op_ready_images(&ops[i], max_img, backdrop, &all_ready, &distinct, &sum_bytes);
    if (all_ready.overflow) break;
    IVIdList re_pin = {0};
    IVIdList need = {0};
    for (uint32_t k = 0; k < all_ready.count; ++k) {
      uint32_t id = all_ready.ids[k];
      int idx = sim_find(st, id);
      if (idx >= 0) {
        if (st->ages[idx] < op_seq) id_list_add(&re_pin, id);
      } else {
        id_list_add(&need, id);
      }
    }
    uint32_t victims[IV_MAX_UPDATES];
    uint32_t vcount = sim_build_ordered_victims(st, op_seq, &re_pin, victims);
    IVSimState trial;
    uint32_t v_joint = 0;
    BOOL drained = NO;
    BOOL fits_ok = sim_l3_try_bind_set(st, need.ids, need.count, victims, vcount, op_seq, &trial, &v_joint, &drained);
    size_t probe_bytes = (i == 0) ? 0U : op_prefix_bytes[i + 1];
    if (fits_ok && iv_host_sim_encode(&trial.host, eff_dmg, inst_count, probe_bytes) == IV_OK) {
      *st = trial;
      for (uint32_t k = 0; k < re_pin.count; ++k) sim_set_age(st, re_pin.ids[k], op_seq);
      bound_prefix = i + 1;
      continue;
    }
    if (i == 0 && fits_ok) {
      // Incremental pre-upload fallback (largest-first, ties ascending ID).
      uint32_t sorted_need[IV_MAX_UPDATES];
      memcpy(sorted_need, need.ids, need.count * sizeof(uint32_t));
      sort_ids_desc_bytes_asc_id(sorted_need, need.count);
      uint32_t accepted[IV_MAX_UPDATES];
      uint32_t acc_count = 0;
      IVSimState best_trial = *st;
      for (uint32_t k = 0; k < need.count; ++k) {
        accepted[acc_count] = sorted_need[k];
        IVSimState cand;
        uint32_t ce = 0;
        BOOL cd = NO;
        if (sim_l3_try_bind_set(st, accepted, acc_count + 1U, victims, vcount, op_seq, &cand, &ce, &cd) &&
            iv_host_sim_encode(&cand.host, eff_dmg, inst_count, 0U) == IV_OK) {
          best_trial = cand;
          ++acc_count;
        }
      }
      if (acc_count > 0) {
        *st = best_trial;
        for (uint32_t k = 0; k < re_pin.count; ++k) sim_set_age(st, re_pin.ids[k], op_seq);
        res.head_preuploaded = YES;
        break;
      }
      // Unified V_joint prep-eviction fallback.
      if (v_joint > 0) {
        IVSimState prep = *st;
        IVSimState best_prep = *st;
        uint32_t best_m = 0;
        for (uint32_t m = 1; m <= v_joint; ++m) {
          int idx = sim_find(&prep, victims[m - 1]);
          if (idx < 0 || sim_unbind_at(&prep, (uint32_t)idx) != IV_OK) break;
          if (iv_host_sim_encode_delta(&prep.host, eff_dmg, inst_count, 0U) == IV_OK) {
            best_m = m;
            best_prep = prep;
          }
        }
        if (best_m > 0) {
          *st = best_prep;
          for (uint32_t k = 0; k < re_pin.count; ++k) sim_set_age(st, re_pin.ids[k], op_seq);
          res.head_preuploaded = YES;
          res.did_prep_evict = YES;
          break;
        }
      }
    }
    break;
  }

  if (bound_prefix == 0 && !res.head_preuploaded) {
    for (uint32_t i = 0; i < st->count; ++i)
      if (st->ages[i] == op_seq) st->ages[i] = dropped_op_seq;
  }

  // L4 encode simulation on st.
  uint32_t op_n = bound_prefix;
  for (;;) {
    if (iv_host_sim_encode(&st->host, eff_dmg, inst_count, op_prefix_bytes[op_n]) == IV_OK) {
      res.ok = YES;
      res.k_f = op_n;
      return res;
    }
    if (op_n > 1U) {
      op_n /= 2U;
      continue;
    }
    if (op_n == 1U) {
      if (ivo_can_replace_head(eff_dmg, inst_count)) {
        res.ok = YES;
        res.k_f = 1U;
        return res;
      }
      IVSimState try1 = *st;
      BOOL fit1 = NO;
      while (sim_evict_below(&try1, op_seq) == IV_OK) {
        if (iv_host_sim_encode(&try1.host, eff_dmg, inst_count, op_prefix_bytes[1]) == IV_OK) {
          *st = try1;
          fit1 = YES;
          break;
        }
      }
      if (fit1) {
        res.ok = YES;
        res.k_f = 1U;
        return res;
      }
      op_n = 0;
      for (uint32_t i = 0; i < st->count; ++i)
        if (st->ages[i] == op_seq) st->ages[i] = dropped_op_seq;
      continue;
    }
    // op_n == 0: evict !needs_drop < scene_seq first, then < scene_seq.
    int victim = -1;
    uint64_t oldest = scene_seq;
    for (uint32_t i = 0; i < st->count; ++i) {
      if (st->ages[i] >= scene_seq || iv_host_sim_needs_drop(&st->host, st->ids[i])) continue;
      if (st->ages[i] < oldest) {
        oldest = st->ages[i];
        victim = (int)i;
      }
    }
    if (victim >= 0) {
      if (sim_unbind_at(st, (uint32_t)victim) != IV_OK) return res;
      continue;
    }
    if (sim_evict_below(st, scene_seq) != IV_OK) return res;
  }
}

int ivr_image_load(const uint8_t *data, int n, int limit) {
  if (!data || n <= 0 || !surfaces.count || images.count >= MaxImages ||
      (size_t)n > 8 * IV_MAX_BYTES - queued_bytes) return 0;
  queued_bytes += n;
  if (!images) {
    images = [NSMutableDictionary new];
    decode_queue = dispatch_queue_create("invar.remote.decode", DISPATCH_QUEUE_SERIAL);
  }
  do { next_image = (int)iv_remote_next_image_id((uint32_t)next_image); } while (images[@(next_image)]);
  int image = next_image;
  IVImage *pending = [IVImage new];
  images[@(image)] = pending;
  NSData *copy = [NSData dataWithBytes:data length:n];
  dispatch_async(decode_queue, ^{ @autoreleasepool {
    IVImage *im = decode(copy, limit);
    // Count decoded buffers waiting on the main queue too. Only this serial
    // queue adds bytes, while the main thread can release them at any time.
    if (im && im->pixels.length > MaxDecodedBytes - atomic_load(&decoded_bytes)) im = nil;
    if (im) atomic_fetch_add(&decoded_bytes, im->pixels.length);
    dispatch_async(dispatch_get_main_queue(), ^{
      queued_bytes -= n;
      if (images[@(image)] != pending) {
        if (im) atomic_fetch_sub(&decoded_bytes, im->pixels.length);
        return;
      }
      if (im) {
        im->state = 1;
        images[@(image)] = im;
      } else pending->state = -1;
      ivr_outside(1, image, images[@(image)]->state);
    });
  }});
  return image;
}

int ivr_image_info(int id, double *out) {
  IVImage *im = images[@(id)];
  if (!im) return -1;
  if (im->state == 1) {
    out[0] = im->w;
    out[1] = im->h;
    out[2] = im->ow;
    out[3] = im->oh;
  }
  return im->state;
}

int ivr_image_pixels(int id, uint8_t *out, int n) {
  IVImage *im = images[@(id)];
  if (!im || im->state != 1 || n < 0 || (size_t)n < im->pixels.length) return 0;
  swizzle(out, im->pixels.bytes, im->pixels.length);
  return 1;
}

void ivr_image_free(int id) {
  IVImage *im = images[@(id)];
  if (!im) return;
  [images removeObjectForKey:@(id)];
  if (im->state == 1) {
    atomic_fetch_sub(&decoded_bytes, im->pixels.length);
    for (IVSurface *s in surfaces.allValues) if (s->bound_images[@(id)]) {
      iv_result rc = unbind_image(s, @(id));
      if (rc == IV_OK) schedule(s);
      else diagnose(s, IV_DIAG_IMAGE_FAILED, rc, 0);
    }
  }
}
