// Pure Foundation/CoreGraphics/CoreVideo/ImageIO: a video's frame as an sRGB picture, downscaled, and its JPEG, for
// apple_views.m (`copyFrame`, `grabShown:`) and apple_camera.h, runnable on a background queue and testable standalone on macOS.
#import <CoreGraphics/CoreGraphics.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <ImageIO/ImageIO.h>
#include <math.h>

// The colour space the RGB bytes of `pb` are in, retained: the one it carries, else the one its tags (primaries,
// transfer) say, else sRGB. A decoder leaves a video's frame in the video's own (BT.709, P3, PQ, HLG), as the player's
// layer shows it: read as sRGB it is darker than what is on the screen.
static inline CGColorSpaceRef mb_apple_frame_color_space(CVPixelBufferRef pb) {
  // (as an attachment: CVImageBufferGetColorSpace is the Mac's alone in older SDKs)
  CGColorSpaceRef cs = (CGColorSpaceRef)CVBufferCopyAttachment(pb, kCVImageBufferCGColorSpaceKey, NULL);
  if (!cs) {
    CFDictionaryRef tags = CVBufferCopyAttachments(pb, kCVAttachmentMode_ShouldPropagate);
    if (tags) {
      cs = CVImageBufferCreateColorSpaceFromAttachments(tags);
      CFRelease(tags);
    }
  }
  if (cs && CGColorSpaceGetModel(cs) != kCGColorSpaceModelRGB) {
    CGColorSpaceRelease(cs);
    cs = NULL;
  }
  return cs ? cs : CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
}

// The bytes of `pb` (32BGRA, locked by the caller for as long as the image is used) as an image in their own colour space;
// retained, or NULL.
static inline CGImageRef mb_apple_frame_image(CVPixelBufferRef pb) {
  size_t w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb), bpr = CVPixelBufferGetBytesPerRow(pb);
  void *base = CVPixelBufferGetBaseAddress(pb);
  if (w == 0 || h == 0 || !base || bpr < w * 4) return NULL;
  CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, base, bpr * h, NULL);
  if (!provider) return NULL;
  CGColorSpaceRef cs = mb_apple_frame_color_space(pb);
  CGImageRef img = CGImageCreate(w, h, 8, 32, bpr, cs, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little, provider,
                                 NULL, false, kCGRenderingIntentDefault);
  CGColorSpaceRelease(cs);
  CGDataProviderRelease(provider);
  return img;
}

// `img` (or, when `img` is NULL, 32BGRA `pb`) in sRGB, scaled so its longer side is at most `side` pixels (never
// upscaling; invalid `side <= 0` or non-finite falls back to 1:1); retained, or NULL. Locks and unlocks `pb` on the
// caller's thread.
static inline CGImageRef mb_apple_frame_picture(CGImageRef img, CVPixelBufferRef pb, double side) {
  if (!img && !pb) return NULL;
  CGImageRef src = img;
  if (!src) {
    if (CVPixelBufferGetPixelFormatType(pb) != kCVPixelFormatType_32BGRA || CVPixelBufferIsPlanar(pb)) return NULL;
    if (CVPixelBufferLockBaseAddress(pb, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) return NULL;
    src = mb_apple_frame_image(pb);
  }
  size_t w = src ? CGImageGetWidth(src) : 0, h = src ? CGImageGetHeight(src) : 0;
  CGImageRef out = NULL;
  if (w > 0 && h > 0) {
    double maxDim = fmax((double)w, (double)h);
    double k = (side > 0.0 && isfinite(side)) ? fmin(1.0, side / maxDim) : 1.0;
    size_t tw = (size_t)llround((double)w * k);
    size_t th = (size_t)llround((double)h * k);
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    CGColorSpaceRef srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGContextRef c = CGBitmapContextCreate(NULL, tw, th, 8, 0, srgb, kCGImageAlphaNoneSkipFirst | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(srgb);
    if (c) {
      CGContextSetInterpolationQuality(c, kCGInterpolationHigh);
      CGContextDrawImage(c, CGRectMake(0, 0, (CGFloat)tw, (CGFloat)th), src);
      out = CGBitmapContextCreateImage(c);
      CGContextRelease(c);
    }
  }
  if (!img) {
    CGImageRelease(src);
    CVPixelBufferUnlockBaseAddress(pb, kCVPixelBufferLock_ReadOnly);
  }
  return out;
}

// The picture above as a 0.9-quality JPEG.
static inline NSData *mb_apple_encode_frame_jpeg(CGImageRef img, CVPixelBufferRef pb, double side) {
  CGImageRef small = mb_apple_frame_picture(img, pb, side);
  if (!small) return nil;

  NSMutableData *jpeg = [NSMutableData new];
  CGImageDestinationRef dst =
      CGImageDestinationCreateWithData((__bridge CFMutableDataRef)jpeg, CFSTR("public.jpeg"), 1, NULL);
  if (dst) {
    CGImageDestinationAddImage(
        dst, small, (__bridge CFDictionaryRef) @{(__bridge NSString *)kCGImageDestinationLossyCompressionQuality : @0.9});
    if (!CGImageDestinationFinalize(dst)) jpeg = nil;
    CFRelease(dst);
  } else {
    jpeg = nil;
  }
  CGImageRelease(small);
  return jpeg;
}
