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

static iv_result unbind_image(IVSurface *s, NSNumber *key) {
  iv_update u = {.id = key.intValue, .format = IV_DROP};
  iv_result rc = iv_host_image(s->host, &u);
  if (rc == IV_OK) {
    [s->bound_images removeObjectForKey:key];
    s->image_drops++;
  }
  return rc;
}

static iv_result evict_image(IVSurface *s) {
  NSNumber *victim = nil;
  uint64_t oldest = s->image_frame_seq;
  for (NSNumber *key in s->bound_images) {
    uint64_t age = s->bound_images[key].unsignedLongLongValue;
    if (age < oldest) {
      oldest = age;
      victim = key;
    }
  }
  return victim ? unbind_image(s, victim) : IV_LIMIT;
}

// A sent image can occupy its ID until the next successful encode.
// Drain tombstones privately, then cancel to force full replay.
// No intermediate frame or ticket is published to the consumer.
static iv_result drain_drops(IVSurface *s, uint8_t *packet) {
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
  } while (rc == IV_LIMIT && evict_image(s) == IV_OK);
  if (rc != IV_OK) return rc;
  iv_host_retire(s->host, &lease, IV_CANCELED);
  iv_frame next;
  rc = iv_host_begin(s->host, lease.slot, &s->target_bounds, &next);
  if (rc != IV_OK) return rc;
  s->image_drops = 0;
  frame.serial = next.serial;
  frame.ticket = next.ticket;
  return IV_OK;
}

// Pin the whole working set before any eviction, including on frames
// refused during shaping. A backdrop belongs to the compositor.
static void scan_instance_images(IVSurface *s, const float *data, int count, NSNumber *seq, float max_img,
                                 BOOL collect, BOOL op_only, NSSet<NSNumber *> *strict_missing,
                                 NSMutableSet<NSNumber *> **missing) {
  for (int i = 0; i < count; i++, data += IV_INSTANCE_FLOATS) {
    float tid = data[20];
    if (!(tid > 0 && tid <= max_img && tid == truncf(tid)) || (uint32_t)tid == frame.backdrop) continue;
    NSNumber *key = @((int)tid);
    if (s->bound_images[key]) {
      s->bound_images[key] = seq;
    } else if (collect) {
      if (op_only) {
        if ([strict_missing containsObject:key]) continue;
        IVImage *im = images[key];
        if (!im || im->state != 1) continue;  // freed/unready op-only image: let device skip op & report LAYER_CONTENT
      }
      if (!*missing) *missing = [NSMutableSet new];
      [*missing addObject:key];
    }
  }
}

static NSSet<NSNumber *> *pin_images_with_ops(IVSurface *s, const float *data, int count, BOOL collect,
                                              const iv_op *ops, uint32_t op_count,
                                              NSSet<NSNumber *> **op_missing_out) {
  NSNumber *seq = @(++s->image_frame_seq);
  NSMutableSet<NSNumber *> *missing = nil;
  NSMutableSet<NSNumber *> *op_missing = nil;
  float max_img = (float)(ivo_shader_enabled() ? IV_LAYER_TEX_BASE : 0xffffffU);
  scan_instance_images(s, data, count, seq, max_img, collect, NO, nil, &missing);
  for (uint32_t i = 0; i < op_count; ++i) {
    if (ops[i].kind != IV_OP_LAYER_RENDER || !ops[i].u.layer_render.instance_count) continue;
    scan_instance_images(s, ops[i].u.layer_render.instances, (int)ops[i].u.layer_render.instance_count,
                         seq, max_img, collect, YES, missing, &op_missing);
  }
  if (op_missing_out) *op_missing_out = op_missing;
  return missing;
}

static NSSet<NSNumber *> *pin_images(IVSurface *s, const float *data, int count, BOOL collect) {
  return pin_images_with_ops(s, data, count, collect, NULL, 0, NULL);
}

static iv_result bind_images(IVSurface *s, NSSet<NSNumber *> *missing, NSSet<NSNumber *> *op_missing,
                             uint8_t *packet) {
  for (NSNumber *key in missing) {
    IVImage *im = images[key];
    if (!im || im->state != 1) return IV_INVALID;
  }
  // A full ID table needs one private drain for the entire replacement
  // batch. Reclaim all necessary slots before attempting any uploads.
  if (missing.count > IV_MAX_UPDATES) return IV_LIMIT;
  while (s->bound_images.count + missing.count > IV_MAX_UPDATES) {
    iv_result rc = evict_image(s);
    if (rc != IV_OK) return rc;
  }
  if (s->image_drops + s->bound_images.count + missing.count > IV_MAX_UPDATES) {
    iv_result rc = drain_drops(s, packet);
    if (rc != IV_OK) return rc;
  }
  for (NSNumber *key in missing) {
    IVImage *im = images[key];
    iv_update u = {key.intValue, IV_BGRA8_PREMUL, {0, 0, im->w, im->h},
                   (uint32_t)im->pixels.length, im->pixels.bytes};
    iv_result rc = iv_host_image(s->host, &u);
    while (rc == IV_LIMIT) {
      if (!s->image_drops || s->image_drops + s->bound_images.count < IV_MAX_UPDATES) {
        rc = evict_image(s);
        if (rc != IV_OK) return rc;
      }
      if (s->image_drops && s->image_drops + s->bound_images.count >= IV_MAX_UPDATES) {
        rc = drain_drops(s, packet);
        if (rc != IV_OK) return rc;
      }
      rc = iv_host_image(s->host, &u);
    }
    if (rc != IV_OK) return rc;
    s->bound_images[key] = @(s->image_frame_seq);
  }
  // Best-effort bind for op-only images: never fail the frame on IV_LIMIT or unready images.
  for (NSNumber *key in op_missing) {
    if (s->bound_images[key]) continue;
    IVImage *im = images[key];
    if (!im || im->state != 1) continue;
    if (s->bound_images.count >= IV_MAX_UPDATES && evict_image(s) != IV_OK) break;
    if (s->image_drops + s->bound_images.count + 1 > IV_MAX_UPDATES && drain_drops(s, packet) != IV_OK) break;
    iv_update u = {key.intValue, IV_BGRA8_PREMUL, {0, 0, im->w, im->h},
                   (uint32_t)im->pixels.length, im->pixels.bytes};
    iv_result rc = iv_host_image(s->host, &u);
    while (rc == IV_LIMIT) {
      if (!s->image_drops || s->image_drops + s->bound_images.count < IV_MAX_UPDATES) {
        if (evict_image(s) != IV_OK) break;
      }
      if (s->image_drops && s->image_drops + s->bound_images.count >= IV_MAX_UPDATES) {
        if (drain_drops(s, packet) != IV_OK) break;
      }
      rc = iv_host_image(s->host, &u);
    }
    if (rc == IV_OK) s->bound_images[key] = @(s->image_frame_seq);
  }
  return IV_OK;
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
