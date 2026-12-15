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

static int upload(IVSurface *s, int image, IVImage *im) {
  iv_update u = {image, IV_BGRA8_PREMUL, {0, 0, im->w, im->h}, (uint32_t)im->pixels.length, im->pixels.bytes};
  return iv_host_image(s->host, &u) == IV_OK;
}

static int load_images(IVSurface *s) {
  for (NSNumber *key in images) {
    IVImage *im = images[key];
    if (im->state == 1 && !upload(s, key.intValue, im)) return 0;
  }
  return 1;
}

static void drop_image(int image) {
  iv_update u = {.id = image, .format = IV_DROP};
  for (IVSurface *s in surfaces.allValues) iv_host_image(s->host, &u);
}

int ivr_image_load(const uint8_t *data, int n, int limit) {
  if (!data || n <= 0 || !surfaces.count || images.count >= IV_MAX_UPDATES ||
      (size_t)n > 8 * IV_MAX_BYTES - queued_bytes) return 0;
  queued_bytes += n;
  if (!images) {
    images = [NSMutableDictionary new];
    decode_queue = dispatch_queue_create("invar.remote.decode", DISPATCH_QUEUE_SERIAL);
  }
  do { next_image = next_image % 0xffffff + 1; } while (images[@(next_image)]);
  int image = next_image;
  IVImage *pending = [IVImage new];
  images[@(image)] = pending;
  NSData *copy = [NSData dataWithBytes:data length:n];
  dispatch_async(decode_queue, ^{ @autoreleasepool {
    IVImage *im = decode(copy, limit);
    dispatch_async(dispatch_get_main_queue(), ^{
      queued_bytes -= n;
      if (images[@(image)] != pending) return;
      if (im) {
        im->state = 1;
        for (IVSurface *s in surfaces.allValues) if (!upload(s, image, im)) {
          drop_image(image);
          im->state = -1;
          im->pixels = nil;
          break;
        }
        images[@(image)] = im;
      } else pending->state = -1;
      ivr_outside(1, image, im ? im->state : -1);
      ivr_request_all();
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
    drop_image(id);
    ivr_request_all();
  }
}
