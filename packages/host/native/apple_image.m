// Images on macOS and iOS: ImageIO decodes on a background queue straight
// to the size asked for (its thumbnail path reads JPEG and HEIC at reduced
// resolution, and applies the EXIF orientation), into a premultiplied RGBA
// Metal texture the renderer draws.
#import "apple.h"
#include "raw_premul.h"
#include "cr_mips.h"
#import <ImageIO/ImageIO.h>
#import <CoreGraphics/CoreGraphics.h>
#include <TargetConditionals.h>
#if TARGET_OS_IPHONE
#import <UIKit/UIKit.h>
#endif

@interface MBImage : NSObject
@property int state; // 0 decoding, 1 ready, -1 failed
@property int w, h, ow, oh;
@property id<MTLTexture> tex;
@property BOOL mips_complete;
@end
@implementation MBImage
@end

static NSMutableDictionary<NSNumber *, MBImage *> *images;
static int next_id;
static dispatch_queue_t decode_q;
// at most this many decodes at once, so a grid scrolled fast doesn't start
// a hundred and keep every core busy with ones already off screen
static dispatch_semaphore_t decode_slots;

static void setup(void) {
  if (images) return;
  images = [NSMutableDictionary new];
  decode_q = dispatch_queue_create("invar.images", DISPATCH_QUEUE_CONCURRENT);
  decode_slots = dispatch_semaphore_create(3);
}

static void finish(int iid, int state, int w, int h, int ow, int oh, id<MTLTexture> tex, BOOL mips_complete) {
  dispatch_async(dispatch_get_main_queue(), ^{
    MBImage *im = images[@(iid)];
    if (!im) return; // freed meanwhile
    im.w = w; im.h = h; im.ow = ow; im.oh = oh;
    im.tex = tex;
    im.mips_complete = mips_complete;
    im.state = state;
    // Notify the app; tracked decodes wake a frame via their signal watchers, while untracked prefetches (e.g.
    // animated GIF next-frame lookahead) do not trigger redundant full on_frame wakeups.
    mb_host_outside(MB_OUTSIDE_IMAGE, iid, state);
  });
}

// Premultiplied sRGB8 -> Display P3 8-bit CPU conversion for raw byte uploads (MBRAWPRE / BMP)
// when the application opted into Display P3. Neutral grays (r == g == b) are invariant under D65
// and take a zero-math fast path.
static const float *image_srgb8_to_lin_lut(void) {
  static float tbl[256];
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    for (int i = 0; i < 256; i++) {
      double c = (double)i / 255.0;
      tbl[i] = (float)(c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4));
    }
  });
  return tbl;
}

static inline float image_lin_to_srgb_1(float v) {
  if (v <= 0.0f) return 0.0f;
  if (v >= 1.0f) return 1.0f;
  return v <= 0.0031308f ? v * 12.92f : 1.055f * powf(v, 1.0f / 2.4f) - 0.055f;
}

static void convert_srgb_premul_to_p3(uint8_t *px, int w, int h, int is_bgra) {
  const float *lut = image_srgb8_to_lin_lut();
  size_t n = (size_t)w * (size_t)h;
  for (size_t i = 0; i < n; i++) {
    uint8_t *p = px + i * 4u;
    uint8_t a = p[3];
    if (a == 0) continue;
    uint8_t r8 = is_bgra ? p[2] : p[0];
    uint8_t g8 = p[1];
    uint8_t b8 = is_bgra ? p[0] : p[2];
    if (r8 == g8 && g8 == b8) continue;
    float lr, lg, lb;
    if (a == 255) {
      lr = lut[r8];
      lg = lut[g8];
      lb = lut[b8];
    } else {
      float inv_a = 1.0f / (float)a;
      float ur = fminf((float)r8 * inv_a, 1.0f);
      float ug = fminf((float)g8 * inv_a, 1.0f);
      float ub = fminf((float)b8 * inv_a, 1.0f);
      lr = ur <= 0.04045f ? ur / 12.92f : powf((ur + 0.055f) / 1.055f, 2.4f);
      lg = ug <= 0.04045f ? ug / 12.92f : powf((ug + 0.055f) / 1.055f, 2.4f);
      lb = ub <= 0.04045f ? ub / 12.92f : powf((ub + 0.055f) / 1.055f, 2.4f);
    }
    float pr = 0.8224619687f * lr + 0.1775380313f * lg;
    float pg = 0.0331941989f * lr + 0.9668058011f * lg;
    float pb = 0.0170826307f * lr + 0.0723974407f * lg + 0.9105199286f * lb;
    float scale = (float)a;
    int or8 = (int)(image_lin_to_srgb_1(pr) * scale + 0.5f);
    int og8 = (int)(image_lin_to_srgb_1(pg) * scale + 0.5f);
    int ob8 = (int)(image_lin_to_srgb_1(pb) * scale + 0.5f);
    if (or8 < 0) or8 = 0; else if (or8 > (int)a) or8 = (int)a;
    if (og8 < 0) og8 = 0; else if (og8 > (int)a) og8 = (int)a;
    if (ob8 < 0) ob8 = 0; else if (ob8 > (int)a) ob8 = (int)a;
    if (is_bgra) {
      p[2] = (uint8_t)or8;
      p[1] = (uint8_t)og8;
      p[0] = (uint8_t)ob8;
    } else {
      p[0] = (uint8_t)or8;
      p[1] = (uint8_t)og8;
      p[2] = (uint8_t)ob8;
    }
  }
}

// A premultiplied RGBA bitmap (sRGB, or Display P3 when wide-gamut opt-in is active) of w by h to draw an image
// into; its pixels in *px, for finish_rgba.
static CGContextRef rgba_context(int w, int h, void **px, int want_p3) {
  size_t bpr = (size_t)w * 4;
  *px = calloc(bpr, h);
  CGColorSpaceRef cs = CGColorSpaceCreateWithName(want_p3 ? kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
  CGContextRef ctx = CGBitmapContextCreate(*px, w, h, 8, bpr, cs,
      kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big);
  CGColorSpaceRelease(cs);
  return ctx;
}

// Upload level 0 and its separable Catmull-Rom mip chain into a mipmapped Metal texture.
static BOOL upload_mips_cr(id<MTLTexture> tex, const uint8_t *base, int w, int h, int opaque) {
  [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)w, (NSUInteger)h)
         mipmapLevel:0
           withBytes:base
         bytesPerRow:(NSUInteger)w * 4];
  NSUInteger levels = tex.mipmapLevelCount;
  if (levels <= 1) return NO;
  NSUInteger uploaded = 1;
  int mw = w, mh = h;
  int max_nt = ((size_t)w * (size_t)h >= 131072u && h >= 64) ? 4 : 1;
  size_t ring_stride = mb_cr_mip_ring_bytes(w);
  uint8_t *tmp = (uint8_t *)malloc(ring_stride * (size_t)max_nt);
  uint8_t *cur = NULL;
  const uint8_t *prev = base;
  if (tmp) {
    for (NSUInteger lv = 1; lv < levels; lv++) {
      int nw = mw > 1 ? (mw >> 1) : 1;
      int nh = mh > 1 ? (mh >> 1) : 1;
      uint8_t *dst = (uint8_t *)malloc((size_t)nw * (size_t)nh * 4u);
      if (!dst) break;
      if (max_nt > 1 && (size_t)mw * (size_t)mh >= 131072u && nh >= 32) {
        const uint8_t *lprev = prev;
        int lmw = mw, lmh = mh, lnh = nh;
        dispatch_apply((size_t)max_nt, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) {
          int y0 = (lnh * (int)i) / max_nt;
          int y1 = (lnh * (int)(i + 1)) / max_nt;
          mb_cr_mip_step_rows(lprev, lmw, lmh, dst, y0, y1, tmp + i * ring_stride, opaque);
        });
      } else {
        mb_cr_mip_step_rows(prev, mw, mh, dst, 0, nh, tmp, opaque);
      }
      [tex replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)nw, (NSUInteger)nh)
             mipmapLevel:lv
               withBytes:dst
             bytesPerRow:(NSUInteger)nw * 4];
      uploaded++;
      free(cur);
      cur = dst;
      prev = dst;
      mw = nw;
      mh = nh;
    }
  }
  free(cur);
  free(tmp);
  return uploaded == levels;
}

// The bitmap drawn (rgba_context's pixels, freed here) as the image's
// texture: the image ready.
static void finish_rgba(int iid, void *px, int w, int h, int ow, int oh, int gamut_p3) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:YES];
  td.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> tex = [mb_render_device() newTextureWithDescriptor:td];
  if (!tex) {
    free(px);
    finish(iid, -1, 0, 0, 0, 0, nil, NO);
    return;
  }
  if (gamut_p3) tex.label = @"invar.p3";
  BOOL mips_complete = upload_mips_cr(tex, (const uint8_t *)px, w, h, 0);
  free(px);
  finish(iid, 1, w, h, ow, oh, tex, mips_complete);
}

static void decode(int iid, CGImageSourceRef src, int max_px) {
  if (!src) {
    finish(iid, -1, 0, 0, 0, 0, nil, NO);
    return;
  }
  int ow = 0, oh = 0;
  CFDictionaryRef props = CGImageSourceCopyPropertiesAtIndex(src, 0, NULL);
  if (props) {
    NSDictionary *p = (__bridge NSDictionary *)props;
    ow = [p[(id)kCGImagePropertyPixelWidth] intValue];
    oh = [p[(id)kCGImagePropertyPixelHeight] intValue];
    int orient = [p[(id)kCGImagePropertyOrientation] intValue];
    if (orient >= 5 && orient <= 8) { int t = ow; ow = oh; oh = t; }
    CFRelease(props);
  }
  int big = ow > oh ? ow : oh;
  int req_max = (big > 0 && big <= 4096 && max_px > 0 && big <= max_px * 2) ? big : max_px;
  NSDictionary *opt = @{
    (id)kCGImageSourceCreateThumbnailFromImageAlways : @YES,
    (id)kCGImageSourceCreateThumbnailWithTransform : @YES,
    (id)kCGImageSourceShouldCacheImmediately : @YES,
    (id)kCGImageSourceThumbnailMaxPixelSize : @(req_max),
  };
  CGImageRef img = CGImageSourceCreateThumbnailAtIndex(src, 0, (__bridge CFDictionaryRef)opt);
  CFRelease(src);
  if (!img) {
    finish(iid, -1, 0, 0, 0, 0, nil, NO);
    return;
  }
  int w = (int)CGImageGetWidth(img), h = (int)CGImageGetHeight(img);
  if (ow == 0) { ow = w; oh = h; }
  int want_p3 = mb_render_color_gamut_requested() ? 1 : 0;
  void *px;
  CGContextRef ctx = rgba_context(w, h, &px, want_p3);
  CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), img);
  CGContextRelease(ctx);
  CGImageRelease(img);
  finish_rgba(iid, px, w, h, ow, oh, want_p3);
}

#if TARGET_OS_IPHONE && INVAR_IOS_PHOTOS
// A photo of the library by its local identifier, at most max_px on its longer side, upright: drawn into the bitmap
// as UIKit draws it (its orientation applied); its size the photo's own.
static void photo_thumb(int iid, NSString *lid, int max_px) {
  PHAsset *a = [PHAsset fetchAssetsWithLocalIdentifiers:@[ lid ] options:nil].firstObject;
  if (!a) {
    finish(iid, -1, 0, 0, 0, 0, nil, NO);
    return;
  }
  PHImageRequestOptions *o = [PHImageRequestOptions new];
  o.synchronous = YES;
  o.networkAccessAllowed = YES;
  o.deliveryMode = PHImageRequestOptionsDeliveryModeHighQualityFormat;
  o.resizeMode = PHImageRequestOptionsResizeModeFast;
  __block UIImage *im = nil;
  [PHImageManager.defaultManager requestImageForAsset:a targetSize:CGSizeMake(max_px, max_px)
                                          contentMode:PHImageContentModeAspectFit options:o
                                        resultHandler:^(UIImage *r, NSDictionary *info) { im = r; }];
  if (!im) {
    finish(iid, -1, 0, 0, 0, 0, nil, NO);
    return;
  }
  double k = MIN(1.0, (double)max_px / MAX(im.size.width * im.scale, im.size.height * im.scale));
  int w = MAX(1, (int)lround(im.size.width * im.scale * k)), h = MAX(1, (int)lround(im.size.height * im.scale * k));
  int want_p3 = mb_render_color_gamut_requested() ? 1 : 0;
  void *px;
  CGContextRef ctx = rgba_context(w, h, &px, want_p3);
  CGContextTranslateCTM(ctx, 0, h);
  CGContextScaleCTM(ctx, 1, -1);
  UIGraphicsPushContext(ctx);
  [im drawInRect:CGRectMake(0, 0, w, h)];
  UIGraphicsPopContext();
  CGContextRelease(ctx);
  finish_rgba(iid, px, w, h, (int)a.pixelWidth, (int)a.pixelHeight, want_p3);
}
#endif

static int start(void (^load)(int iid)) {
  setup();
  int iid = ++next_id;
  MBImage *im = [MBImage new];
  images[@(iid)] = im;
  dispatch_async(decode_q, ^{
    dispatch_semaphore_wait(decode_slots, DISPATCH_TIME_FOREVER);
    @autoreleasepool { load(iid); }
    dispatch_semaphore_signal(decode_slots);
  });
  return iid;
}

int32_t mb_host_image_load(moonbit_string_t s, int32_t max_px) {
  NSString *src = mb_ns_from_string(s);
  if ([src hasPrefix:@"http://"] || [src hasPrefix:@"https://"]) {
    NSURL *url = [NSURL URLWithString:src];
    setup();
    int iid = ++next_id;
    images[@(iid)] = [MBImage new];
    [[[NSURLSession sharedSession] dataTaskWithURL:url
        completionHandler:^(NSData *data, NSURLResponse *r, NSError *e) {
          dispatch_async(decode_q, ^{
            dispatch_semaphore_wait(decode_slots, DISPATCH_TIME_FOREVER);
            @autoreleasepool {
              decode(iid, data ? CGImageSourceCreateWithData((__bridge CFDataRef)data, NULL) : NULL, max_px);
            }
            dispatch_semaphore_signal(decode_slots);
          });
        }] resume];
    return iid;
  }
#if TARGET_OS_IPHONE
  // a photo of the gallery (ios_app.m's gallery_read): the library's picture of it, as big as asked for (as Android's
  // content:// thumbnail); without the library a file that is not there
  if ([src hasPrefix:@"ph://"]) {
#if INVAR_IOS_PHOTOS
    NSString *lid = [src substringFromIndex:5];
    return start(^(int iid) { photo_thumb(iid, lid, max_px); });
#else
    mb_not_built_in(@"INVAR_IOS_PHOTOS");
#endif
  }
#endif
  NSURL *url = [src hasPrefix:@"file://"] ? [NSURL URLWithString:src] : [NSURL fileURLWithPath:src];
  return start(^(int iid) {
    decode(iid, CGImageSourceCreateWithURL((__bridge CFURLRef)url, NULL), max_px);
  });
}

// The longest texture side `dev` makes.
static int device_max_side(id<MTLDevice> dev) {
  int device_max = 8192;
  if (@available(macOS 10.15, iOS 13.0, *)) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    if ([dev supportsFamily:MTLGPUFamilyApple3] || [dev supportsFamily:MTLGPUFamilyMac2]) {
      device_max = 16384;
    }
#pragma clang diagnostic pop
  }
  return device_max;
}

// A small MBRAWPRE image needing no downscale (raw_premul.h's mb_raw_premul_sync_ok) uploaded here, on the calling
// (main) thread, ready as the load returns: its id, or 0 where it is not one (left to decode_raw_premul on decode_q).
// Bytes with the magic that do not parse fail here too (state -1 at once), never handed to ImageIO. Neither is told by
// mb_host_outside: the app reads its state as it asks (mb_host_image_info), at once.
static int load_raw_premul_now(const uint8_t *d, size_t n, int max_px) {
  if (!mb_raw_premul_is(d, n)) return 0;
  int w = 0, h = 0;
  if (!mb_raw_premul_parse(d, n, &w, &h)) {
    setup();
    int iid = ++next_id;
    MBImage *im = [MBImage new];
    im.state = -1;
    images[@(iid)] = im;
    return iid;
  }
  id<MTLDevice> dev = mb_render_device();
  if (!dev) return 0;
  int tw = 0, th = 0;
  mb_raw_premul_target_size(w, h, max_px, device_max_side(dev), &tw, &th);
  if (!mb_raw_premul_sync_ok(w, h, tw, th)) return 0;
  MTLTextureDescriptor *td = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:(NSUInteger)w height:(NSUInteger)h mipmapped:YES];
  td.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
  if (!tex) return 0;
  int want_p3 = mb_render_color_gamut_requested() ? 1 : 0;
  BOOL mips_complete;
  if (want_p3) {
    size_t sz = (size_t)w * (size_t)h * 4u;
    uint8_t *px = (uint8_t *)malloc(sz);
    if (!px) return 0;
    memcpy(px, d + MB_RAW_PREMUL_HEADER_BYTES, sz);
    convert_srgb_premul_to_p3(px, w, h, 0);
    tex.label = @"invar.p3";
    mips_complete = upload_mips_cr(tex, px, w, h, 0);
    free(px);
  } else {
    mips_complete = upload_mips_cr(tex, d + MB_RAW_PREMUL_HEADER_BYTES, w, h, 0);
  }
  setup();
  int iid = ++next_id;
  MBImage *im = [MBImage new];
  im.w = w; im.h = h; im.ow = w; im.oh = h;
  im.tex = tex;
  im.mips_complete = mips_complete;
  im.state = 1;
  images[@(iid)] = im;
  return iid;
}

// Fast-path upload for MBRAWPRE premultiplied RGBA8888: zero PNG encode/decode and zero channel swizzle.
// Once the 8-byte magic matches, malformed payloads fail directly without falling through to ImageIO.
static BOOL decode_raw_premul(int iid, const uint8_t *d, size_t n, int max_px) {
  if (!mb_raw_premul_is(d, n)) return NO;
  int w = 0, h = 0;
  if (!mb_raw_premul_parse(d, n, &w, &h)) {
    finish(iid, -1, 0, 0, 0, 0, nil, NO);
    return YES;
  }
  id<MTLDevice> dev = mb_render_device();
  if (!dev) {
    finish(iid, -1, 0, 0, 0, 0, nil, NO);
    return YES;
  }
  int tw = 0, th = 0;
  mb_raw_premul_target_size(w, h, max_px, device_max_side(dev), &tw, &th);
  int want_p3 = mb_render_color_gamut_requested() ? 1 : 0;
  if (tw == w && th == h) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:(NSUInteger)w height:(NSUInteger)h mipmapped:YES];
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [dev newTextureWithDescriptor:td];
    if (!tex) {
      finish(iid, -1, 0, 0, 0, 0, nil, NO);
      return YES;
    }
    BOOL mips_complete;
    if (want_p3) {
      size_t sz = (size_t)w * (size_t)h * 4u;
      uint8_t *px = (uint8_t *)malloc(sz);
      if (!px) {
        finish(iid, -1, 0, 0, 0, 0, nil, NO);
        return YES;
      }
      memcpy(px, d + MB_RAW_PREMUL_HEADER_BYTES, sz);
      convert_srgb_premul_to_p3(px, w, h, 0);
      tex.label = @"invar.p3";
      mips_complete = upload_mips_cr(tex, px, w, h, 0);
      free(px);
    } else {
      mips_complete = upload_mips_cr(tex, d + MB_RAW_PREMUL_HEADER_BYTES, w, h, 0);
    }
    finish(iid, 1, w, h, w, h, tex, mips_complete);
    return YES;
  }
  uint8_t *px = (uint8_t *)malloc((size_t)tw * (size_t)th * 4);
  if (!px) {
    finish(iid, -1, 0, 0, 0, 0, nil, NO);
    return YES;
  }
  mb_raw_premul_downscale(d + MB_RAW_PREMUL_HEADER_BYTES, w, h, px, tw, th);
  if (want_p3) convert_srgb_premul_to_p3(px, tw, th, 0);
  finish_rgba(iid, px, tw, th, w, h, want_p3);
  return YES;
}

// Fast-path upload for top-down 32-bit BI_RGB BGRA BMP (matching win_image.cpp):
// skips ImageIO encode/decode and uploads straight into a BGRA8 Metal texture.
static BOOL decode_raw_bgra(int iid, const uint8_t *d, size_t n, int max_px) {
  if (n < 54 || d[0] != 'B' || d[1] != 'M') return NO;
  uint32_t off = 0, hsize = 0, comp = 0;
  int32_t bw = 0, bh = 0;
  uint16_t bits = 0;
  memcpy(&off, d + 10, 4);
  memcpy(&hsize, d + 14, 4);
  memcpy(&bw, d + 18, 4);
  memcpy(&bh, d + 22, 4);
  memcpy(&bits, d + 28, 2);
  memcpy(&comp, d + 30, 4);
  if (hsize < 40 || bits != 32 || comp != 0 || bw <= 0 || bh >= 0 || bh == INT32_MIN) return NO;
  int rw = bw, rh = -bh;
  int rbig = rw > rh ? rw : rh;
  if ((max_px > 0 && max_px < rbig && (rbig > 4096 || rbig > max_px * 2)) || off > n || (size_t)rw * rh * 4 > n - off)
    return NO;
  MTLTextureDescriptor *td = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:(NSUInteger)rw height:(NSUInteger)rh mipmapped:YES];
  td.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> tex = [mb_render_device() newTextureWithDescriptor:td];
  if (!tex) {
    finish(iid, -1, 0, 0, 0, 0, nil, NO);
    return YES;
  }
  int want_p3 = mb_render_color_gamut_requested() ? 1 : 0;
  BOOL mips_complete;
  if (want_p3) {
    size_t sz = (size_t)rw * (size_t)rh * 4u;
    uint8_t *px = (uint8_t *)malloc(sz);
    if (!px) {
      finish(iid, -1, 0, 0, 0, 0, nil, NO);
      return YES;
    }
    memcpy(px, d + off, sz);
    convert_srgb_premul_to_p3(px, rw, rh, 1);
    tex.label = @"invar.p3";
    mips_complete = upload_mips_cr(tex, px, rw, rh, 1);
    free(px);
  } else {
    mips_complete = upload_mips_cr(tex, d + off, rw, rh, 1);
  }
  finish(iid, 1, rw, rh, rw, rh, tex, mips_complete);
  return YES;
}

int32_t mb_host_image_load_raw_bytes(const uint8_t *data, size_t len, int32_t max_px) {
  int now = (data && len > 0) ? load_raw_premul_now(data, len, max_px) : 0;
  if (now) return now;
  NSData *d = (data && len > 0) ? [NSData dataWithBytes:data length:len] : [NSData data];
  return start(^(int iid) {
    const uint8_t *bytes = (const uint8_t *)d.bytes;
    BOOL handled = decode_raw_premul(iid, bytes, len, max_px);
    if (!handled) {
      handled = decode_raw_bgra(iid, bytes, len, max_px);
    }
    if (!handled) {
      decode(iid, CGImageSourceCreateWithData((__bridge CFDataRef)d, NULL), max_px);
    }
  });
}

int32_t mb_host_image_load_bytes(moonbit_bytes_t data, int32_t max_px) {
  return mb_host_image_load_raw_bytes(data, (size_t)Moonbit_array_length(data), max_px);
}

int32_t mb_host_image_info(int32_t iid, double *out) {
  MBImage *im = images[@(iid)];
  if (!im) return -1;
  if (im.state == 1) {
    out[0] = im.w; out[1] = im.h; out[2] = im.ow; out[3] = im.oh;
  }
  return im.state;
}

int32_t mb_host_image_mipmap_status(int32_t iid) {
  MBImage *im = images[@(iid)];
  return im.state == 1 && im.mips_complete;
}

void mb_host_image_free(int32_t iid) { [images removeObjectForKey:@(iid)]; }

// A ready image's pixels read back from its texture (premultiplied RGBA, as drawn into it), rows from the top.
int32_t mb_host_image_pixels(int32_t iid, moonbit_bytes_t out) {
  MBImage *im = images[@(iid)];
  if (!im || im.state != 1 || !im.tex) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)im.w * im.h * 4) return 0;
  [im.tex getBytes:out bytesPerRow:(NSUInteger)im.w * 4 fromRegion:MTLRegionMake2D(0, 0, im.w, im.h) mipmapLevel:0];
  if (im.tex.pixelFormat == MTLPixelFormatBGRA8Unorm) {
    uint8_t *p = (uint8_t *)out;
    size_t n = (size_t)im.w * im.h;
    for (size_t i = 0; i < n; i++, p += 4) {
      uint8_t b = p[0];
      p[0] = p[2];
      p[2] = b;
    }
  }
  return 1;
}

id<MTLTexture> mb_image_texture(int iid) {
  MBImage *im = images[@(iid)];
  return im.state == 1 ? im.tex : nil;
}

// ---------------------------------------------------------------------------
// PDFs (host_native.pion's pdf_*): Core Graphics' CGPDF, a page drawn on white
// off the main thread into an image of the table above (image_info,
// image_free and the renderer's textures take it as any other).

@interface MBPdf : NSObject
@property(nonatomic) CGPDFDocumentRef doc; // NULL: the bytes were no PDF it could open
@end
@implementation MBPdf
- (void)dealloc {
  if (_doc) CGPDFDocumentRelease(_doc);
}
@end

static NSMutableDictionary<NSNumber *, MBPdf *> *pdfs;
static int next_pdf;

int32_t mb_host_pdf_open(moonbit_bytes_t data) {
  if (!pdfs) pdfs = [NSMutableDictionary new];
  NSData *d = [NSData dataWithBytes:data length:Moonbit_array_length(data)];
  CGDataProviderRef prov = CGDataProviderCreateWithCFData((__bridge CFDataRef)d);
  MBPdf *p = [MBPdf new];
  p.doc = prov ? CGPDFDocumentCreateWithProvider(prov) : NULL;
  if (prov) CGDataProviderRelease(prov);
  // encrypted with an empty password (only printing, copying forbidden): opened
  if (p.doc && CGPDFDocumentIsEncrypted(p.doc) && !CGPDFDocumentIsUnlocked(p.doc))
    CGPDFDocumentUnlockWithPassword(p.doc, "");
  if (p.doc && !CGPDFDocumentIsUnlocked(p.doc)) {
    CGPDFDocumentRelease(p.doc);
    p.doc = NULL;
  }
  int32_t id = ++next_pdf;
  pdfs[@(id)] = p;
  return id;
}

int32_t mb_host_pdf_pages(int32_t doc) {
  MBPdf *p = pdfs[@(doc)];
  return p.doc ? (int32_t)CGPDFDocumentGetNumberOfPages(p.doc) : -1;
}

// the page's crop box and its rotation (0, 90, 180, 270: clockwise); NULL past the pages
static CGPDFPageRef pdf_page(MBPdf *p, int page, CGRect *box, int *rot) {
  if (!p.doc || page < 0 || page >= (int)CGPDFDocumentGetNumberOfPages(p.doc)) return NULL;
  CGPDFPageRef pg = CGPDFDocumentGetPage(p.doc, page + 1);
  if (!pg) return NULL;
  *box = CGPDFPageGetBoxRect(pg, kCGPDFCropBox);
  *rot = ((CGPDFPageGetRotationAngle(pg) % 360) + 360) % 360;
  return pg;
}

void mb_host_pdf_page_size(int32_t doc, int32_t page, double *out) {
  out[0] = 0;
  out[1] = 0;
  MBPdf *p = pdfs[@(doc)];
  CGRect box;
  int rot;
  @synchronized(p) {
    if (!pdf_page(p, page, &box, &rot)) return;
  }
  BOOL turned = rot == 90 || rot == 270;
  out[0] = turned ? box.size.height : box.size.width;
  out[1] = turned ? box.size.width : box.size.height;
}

int32_t mb_host_pdf_page_load(int32_t doc, int32_t page, int32_t max_px) {
  MBPdf *p = pdfs[@(doc)];
  int lim = max_px > 0 ? (max_px < 8192 ? max_px : 8192) : 1024;
  return start(^(int iid) {
    // one page at a time of a document (CGPDF is not drawn from two threads at once)
    @synchronized(p) {
      CGRect box;
      int rot;
      CGPDFPageRef pg = pdf_page(p, page, &box, &rot);
      if (!pg || box.size.width <= 0 || box.size.height <= 0) {
        finish(iid, -1, 0, 0, 0, 0, nil, NO);
        return;
      }
      BOOL turned = rot == 90 || rot == 270;
      double pw = turned ? box.size.height : box.size.width;
      double ph = turned ? box.size.width : box.size.height;
      double scale = lim / fmax(pw, ph);
      int w = (int)fmax(1, round(pw * scale)), h = (int)fmax(1, round(ph * scale));
      int want_p3 = mb_render_color_gamut_requested() ? 1 : 0;
      void *px;
      CGContextRef ctx = rgba_context(w, h, &px, want_p3);
      CGContextSetRGBFillColor(ctx, 1, 1, 1, 1);
      CGContextFillRect(ctx, CGRectMake(0, 0, w, h));
      CGContextScaleCTM(ctx, (double)w / pw, (double)h / ph);
      // the box turned as the page is shown (y up): (u, v) from its corner
      double bw = box.size.width, bh = box.size.height;
      CGAffineTransform t = rot == 90    ? CGAffineTransformMake(0, -1, 1, 0, 0, bw)
                            : rot == 180 ? CGAffineTransformMake(-1, 0, 0, -1, bw, bh)
                            : rot == 270 ? CGAffineTransformMake(0, 1, -1, 0, bh, 0)
                                         : CGAffineTransformIdentity;
      CGContextConcatCTM(ctx, t);
      CGContextTranslateCTM(ctx, -box.origin.x, -box.origin.y);
      CGContextClipToRect(ctx, box);
      CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
      CGContextSetRenderingIntent(ctx, kCGRenderingIntentDefault);
      CGContextDrawPDFPage(ctx, pg);
      CGContextRelease(ctx);
      finish_rgba(iid, px, w, h, (int)round(pw), (int)round(ph), want_p3);
    }
  });
}

void mb_host_pdf_close(int32_t doc) { [pdfs removeObjectForKey:@(doc)]; }
