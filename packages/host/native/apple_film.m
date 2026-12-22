// Invar's film on Apple's systems (src/film): a frame's instances drawn by the host's renderer offscreen and read back
// (src/host/apple_render.m, mb_render_read), written into an H.264 MP4 by AVFoundation's writer at the frame it is to
// be; and what a program run from the command line needs besides: its arguments, a line said, a file read or
// written, the main queue turned for what the host tells there (a picture decoded).
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "invar_env.h"
#include <string.h>
#include <stdatomic.h>
#include <unistd.h>
#include "moonbit.h"

int mb_render_init_offscreen(double w, double h, double scale);
void mb_render_set_size(double w, double h, double scale);
void mb_text_set_scale(double scale);
void mb_host_render_dirty(double x, double y, double w, double h);
uint8_t *mb_render_read(const float *inst, int32_t count, double r, double g, double b, int *w, int *h);
uint8_t *mb_render_read_step(int *w, int *h);
void mb_render_set_fixed_dt(double dt);
void mb_render_adaptive_reset(void);
int mb_render_adaptive_settling(void);
int mb_render_snapshot(const char *path);
int mb_render_snapshot_transparent(const char *path);
int mb_render_snapshot_drawn(const char *path);
uint8_t *mb_render_read_snapshot_inst(const float *inst, int32_t count, double r, double g, double b, int transparent,
                                      int *pw, int *ph);
int mb_render_snapshot_px(uint8_t *px, int w, int h, const char *path);
int mb_render_snapshot_plain(void);
int mb_png_write_bgra_fast(const uint8_t *px, int w, int h, const char *path);
int32_t mb_render_color_gamut_requested(void);
void mb_render_set_offscreen_gamut(int32_t mode);

static NSString *ns(moonbit_string_t s) {
  return [NSString stringWithCharacters:(const unichar *)s length:(NSUInteger)Moonbit_array_length(s)];
}

static moonbit_string_t mb(NSString *s) {
  NSUInteger n = s.length;
  moonbit_string_t out = moonbit_make_string((int32_t)n, 0);
  [s getCharacters:(unichar *)out range:NSMakeRange(0, n)];
  return out;
}

static AVAssetWriter *writer;
static AVAssetWriterInput *input;
static AVAssetWriterInputPixelBufferAdaptor *adaptor;
// Write beside the destination and replace it only after the whole run succeeds. A failed take must not destroy the
// previous good one or leave a partial video where the caller expects the finished film.
static NSURL *film_destination;
static NSURL *film_temporary;
// the picture drawn last, what the next frames written are
static CVPixelBufferRef shown;
static int32_t film_w, film_h, film_fps;
static int film_fresh;
static int film_p3;
static int film_frame_p3;
static int32_t film_last_k = -1;

// How long the writer may take to want the next frame, or to finish (s): what it has not done by then failed.
static const double writer_most = 60;

// A writer that could not be opened must not leave its temporary file or state behind.
static void mbf_discard_open(void) {
  mb_render_set_fixed_dt(0.0);
  if (writer.status == AVAssetWriterStatusWriting) [writer cancelWriting];
  if (film_temporary) [[NSFileManager defaultManager] removeItemAtURL:film_temporary error:nil];
  writer = nil;
  input = nil;
  adaptor = nil;
  film_temporary = nil;
  film_destination = nil;
  film_fresh = 0;
  film_p3 = 0;
  film_frame_p3 = 0;
  film_last_k = -1;
}

// A film begun for `path`, `w` × `h` pixels (to even numbers, as H.264's 4:2:0 has them),
// `fps` frames a second: 1, or 0 with what went wrong said. (mbf_open_path: the same, the path an NSString; mbf_open, below, takes the app's
// UTF-16 string and calls it)
int32_t mbf_open_path(NSString *path, int32_t w, int32_t h, int32_t fps) {
  @autoreleasepool {
    NSURL *url = [NSURL fileURLWithPath:path];
    film_destination = url;
    NSString *temporary = [NSString stringWithFormat:@".%@.%@.tmp.mp4", url.lastPathComponent, NSUUID.UUID.UUIDString];
    film_temporary = [[url URLByDeletingLastPathComponent] URLByAppendingPathComponent:temporary];
    NSError *err = nil;
    writer = [[AVAssetWriter alloc] initWithURL:film_temporary fileType:AVFileTypeMPEG4 error:&err];
    if (!writer) {
      fprintf(stderr, "film: %s\n", err.localizedDescription.UTF8String);
      mbf_discard_open();
      return 0;
    }
    film_w = w & ~1;
    film_h = h & ~1;
    film_fps = fps;
    film_p3 = mb_render_color_gamut_requested() ? 1 : 0;
    film_frame_p3 = film_p3;
    // (the renderer's pixels as a screen's: BT.709 by default, or Display P3 when wide-gamut film is requested)
    NSDictionary *color = @{
      AVVideoColorPrimariesKey : film_p3 ? AVVideoColorPrimaries_P3_D65 : AVVideoColorPrimaries_ITU_R_709_2,
      AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
      AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2,
    };
    NSDictionary *settings = @{
      AVVideoCodecKey : AVVideoCodecTypeH264,
      AVVideoWidthKey : @(film_w),
      AVVideoHeightKey : @(film_h),
      AVVideoColorPropertiesKey : color,
      AVVideoCompressionPropertiesKey : @{
        AVVideoAverageBitRateKey : @(film_w * film_h * 6),
        AVVideoProfileLevelKey : AVVideoProfileLevelH264HighAutoLevel,
        AVVideoMaxKeyFrameIntervalKey : @(fps),
        AVVideoAllowFrameReorderingKey : @NO,
      },
    };
    input = [AVAssetWriterInput assetWriterInputWithMediaType:AVMediaTypeVideo outputSettings:settings];
    input.expectsMediaDataInRealTime = NO;
    NSDictionary *px = @{
      (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
      (id)kCVPixelBufferWidthKey : @(film_w),
      (id)kCVPixelBufferHeightKey : @(film_h),
    };
    adaptor = [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:input
                                                                               sourcePixelBufferAttributes:px];
    if (![writer canAddInput:input]) {
      fprintf(stderr, "film: the writer takes no H.264 of %d x %d\n", film_w, film_h);
      mbf_discard_open();
      return 0;
    }
    [writer addInput:input];
    if (![writer startWriting]) {
      fprintf(stderr, "film: %s\n", writer.error.localizedDescription.UTF8String);
      mbf_discard_open();
      return 0;
    }
    [writer startSessionAtSourceTime:kCMTimeZero];
    mb_render_set_fixed_dt(fps > 0 ? 1.0 / (double)fps : 0.0);
    mb_render_adaptive_reset();
    film_fresh = 0;
    film_last_k = -1;
    return 1;
  }
}

int32_t mbf_open(moonbit_string_t path, int32_t w, int32_t h, int32_t fps) {
  @autoreleasepool { return mbf_open_path(ns(path), w, h, fps); }
}

// Publish a completed take by an atomic rename, or discard an unsuccessful one. The old destination is untouched on
// failure. Both paths are in the same directory, so the rename does not cross filesystems.
int32_t mbf_finish(int32_t publish) {
  @autoreleasepool {
    if (!film_temporary || !film_destination) return 0;
    int ok = 1;
    if (publish && rename(film_temporary.fileSystemRepresentation, film_destination.fileSystemRepresentation) != 0) {
      perror("film: could not publish");
      ok = 0;
    }
    if (!publish || !ok) [[NSFileManager defaultManager] removeItemAtURL:film_temporary error:nil];
    film_temporary = nil;
    film_destination = nil;
    return ok;
  }
}

static int film_set_shown_px(uint8_t *px, int w, int h, int px_p3) {
  if (!px) return 0;
  CVPixelBufferRef pb = NULL;
  if (adaptor.pixelBufferPool) CVPixelBufferPoolCreatePixelBuffer(NULL, adaptor.pixelBufferPool, &pb);
  if (!pb) CVPixelBufferCreate(NULL, film_w, film_h, kCVPixelFormatType_32BGRA, NULL, &pb);
  if (!pb) {
    free(px);
    return 0;
  }
  CVPixelBufferLockBaseAddress(pb, 0);
  uint8_t *dst = CVPixelBufferGetBaseAddress(pb);
  size_t bpr = CVPixelBufferGetBytesPerRow(pb);
  int rows = film_h < h ? film_h : h, cols = film_w < w ? film_w : w;
  int ok_copy = 1;
  if (px_p3 == film_p3) {
    for (int y = 0; y < rows; y++) memcpy(dst + (size_t)y * bpr, px + (size_t)y * w * 4, (size_t)cols * 4);
  } else {
    CGColorSpaceRef src_cs = CGColorSpaceCreateWithName(px_p3 ? kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
    CGColorSpaceRef dst_cs = CGColorSpaceCreateWithName(film_p3 ? kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
    CGBitmapInfo info = kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little;
    CGContextRef src_ctx =
        src_cs ? CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)w * 4, src_cs, info) : NULL;
    CGImageRef src_img = src_ctx ? CGBitmapContextCreateImage(src_ctx) : NULL;
    CGImageRef draw_img = src_img;
    if (src_img && (cols != w || rows != h)) {
      draw_img = CGImageCreateWithImageInRect(src_img, CGRectMake(0, 0, cols, rows));
    }
    CGContextRef dst_ctx =
        dst_cs ? CGBitmapContextCreate(dst, (size_t)film_w, (size_t)film_h, 8, bpr, dst_cs, info) : NULL;
    if (dst_ctx && draw_img) {
      if (cols != film_w || rows != film_h) memset(dst, 0, (size_t)film_h * bpr);
      CGContextSetBlendMode(dst_ctx, kCGBlendModeCopy);
      CGContextDrawImage(dst_ctx, CGRectMake(0, film_h - rows, cols, rows), draw_img);
    } else {
      ok_copy = 0;
    }
    if (dst_ctx) CGContextRelease(dst_ctx);
    if (draw_img && draw_img != src_img) CGImageRelease(draw_img);
    if (src_img) CGImageRelease(src_img);
    if (src_ctx) CGContextRelease(src_ctx);
    if (dst_cs) CGColorSpaceRelease(dst_cs);
    if (src_cs) CGColorSpaceRelease(src_cs);
  }
  CVPixelBufferUnlockBaseAddress(pb, 0);
  if (!ok_copy) {
    CVPixelBufferRelease(pb);
    free(px);
    return 0;
  }
  if (film_p3) {
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_P3_D65,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB,
                          kCVAttachmentMode_ShouldPropagate);
  }
  free(px);
  if (shown) CVPixelBufferRelease(shown);
  shown = pb;
  return 1;
}

static int film_append_at(int32_t k) {
  // (the writer takes frames as its encoder has room: told on its own queue)
  double waited = 0;
  while (!input.readyForMoreMediaData && writer.status == AVAssetWriterStatusWriting && waited < writer_most) {
    usleep(1000);
    waited += 0.001;
  }
  if (!input.readyForMoreMediaData) {
    fprintf(stderr, "film: frame %d: the writer took no more (%s)\n", k,
            writer.error ? writer.error.localizedDescription.UTF8String : "no word why");
    return 0;
  }
  if (![adaptor appendPixelBuffer:shown withPresentationTime:CMTimeMake(k, film_fps)]) {
    fprintf(stderr, "film: frame %d: %s\n", k, writer.error.localizedDescription.UTF8String);
    return 0;
  }
  return 1;
}

// The instances drawn offscreen and read back into a picture of the film's (the picture the next frames written
// are): 1, or 0 when nothing could be drawn or kept.
int32_t mbf_draw(const float *inst, int32_t count, double r, double g, double b) {
  @autoreleasepool {
    if (!writer) return 0;
    int frame_p3 = mb_render_color_gamut_requested() ? 1 : 0;
    film_frame_p3 = frame_p3;
    int w = 0, h = 0;
    uint8_t *px = mb_render_read(inst, count, r, g, b, &w, &h);
    if (!film_set_shown_px(px, w, h, frame_p3)) return 0;
    film_fresh = 1;
    return 1;
  }
}

// The picture drawn last written as frame `k` (k / fps s in): 1, or 0 with what went wrong said.
int32_t mbf_put(int32_t k) {
  @autoreleasepool {
    if (!writer || !shown) return 0;
    if (film_last_k >= 0 && k > film_last_k + 1 && mb_render_adaptive_settling()) {
      for (int32_t j = film_last_k + 1; j < k && mb_render_adaptive_settling(); j++) {
        mb_render_set_offscreen_gamut(film_frame_p3);
        int w = 0, h = 0;
        uint8_t *px = mb_render_read_step(&w, &h);
        if (!film_set_shown_px(px, w, h, film_frame_p3)) return 0;
        if (!film_append_at(j)) return 0;
      }
    }
    if (!film_fresh && mb_render_adaptive_settling()) {
      mb_render_set_offscreen_gamut(film_frame_p3);
      int w = 0, h = 0;
      uint8_t *px = mb_render_read_step(&w, &h);
      if (!film_set_shown_px(px, w, h, film_frame_p3)) return 0;
    }
    film_fresh = 0;
    if (!film_append_at(k)) return 0;
    film_last_k = k;
    return 1;
  }
}

// The film ended after `frames` frames and written out whole: 1, or 0 with what went wrong said.
int32_t mbf_close(int32_t frames) {
  @autoreleasepool {
    int ok_tail = 1;
    if (writer && shown && film_last_k >= 0 && film_last_k + 1 < frames && mb_render_adaptive_settling()) {
      for (int32_t j = film_last_k + 1; j < frames && mb_render_adaptive_settling(); j++) {
        mb_render_set_offscreen_gamut(film_frame_p3);
        int w = 0, h = 0;
        uint8_t *px = mb_render_read_step(&w, &h);
        if (!film_set_shown_px(px, w, h, film_frame_p3) || !film_append_at(j)) {
          ok_tail = 0;
          break;
        }
        film_last_k = j;
      }
    }
    mb_render_set_fixed_dt(0.0);
    if (!writer) return 0;
    [input markAsFinished];
    [writer endSessionAtSourceTime:CMTimeMake(frames, film_fps)];
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    [writer finishWritingWithCompletionHandler:^{
      dispatch_semaphore_signal(done);
    }];
    long late = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(writer_most * NSEC_PER_SEC)));
    int ok = ok_tail && !late && writer.status == AVAssetWriterStatusCompleted;
    if (!ok)
      fprintf(stderr, "film: not written out (%s)\n",
              writer.error ? writer.error.localizedDescription.UTF8String : "the writer took too long");
    if (shown) CVPixelBufferRelease(shown);
    shown = NULL;
    writer = nil;
    input = nil;
    adaptor = nil;
    film_fresh = 0;
    film_p3 = 0;
    film_frame_p3 = 0;
    film_last_k = -1;
    return ok;
  }
}

// The main run loop turned for `ms` (what the host tells on the main queue, a picture decoded, is handled).
void mbf_spin(double ms) { CFRunLoopRunInMode(kCFRunLoopDefaultMode, ms / 1000.0, false); }

// The process's environment variable `name` ("" when unset).
moonbit_string_t mbf_arg(moonbit_string_t name) {
  @autoreleasepool {
    const char *v = invar_getenv(ns(name).UTF8String);
    return mb(v ? [NSString stringWithUTF8String:v] ?: @"" : @"");
  }
}

void mbf_say(moonbit_string_t s) {
  @autoreleasepool {
    fprintf(stderr, "%s\n", ns(s).UTF8String);
  }
}

// The file at `path` (UTF-8) as text ("" when it cannot be read).
moonbit_string_t mbf_read_text(moonbit_string_t path) {
  @autoreleasepool {
    NSString *s = [NSString stringWithContentsOfFile:ns(path) encoding:NSUTF8StringEncoding error:nil];
    return mb(s ?: @"");
  }
}

// `text` written to the file at `path` (UTF-8): 1, or 0 when it could not be.
int32_t mbf_write_text(moonbit_string_t path, moonbit_string_t text) {
  @autoreleasepool {
    return [ns(text) writeToFile:ns(path) atomically:YES encoding:NSUTF8StringEncoding error:nil] ? 1 : 0;
  }
}

// ---- pictures written behind (mbf_snapshot_inst's async_write) ----
// A picture's pixels are read on the main thread; its PNG is written on a serial queue (in the order they were taken,
// so the last picture of a path is the one left there), at most `snap_most` waiting at once (each 16 MB at 2560 ×
// 1600). A write that failed is told by mbf_flush_snapshots, which waits for them all; the process waits for them at
// exit, and a picture written now (mbf_snapshot, ...) after those before it.
static const long snap_most = 3;
static dispatch_queue_t snap_q;
static dispatch_group_t snap_group;
static dispatch_semaphore_t snap_room;
static atomic_int snap_failed;

static void snap_drain(void) {
  if (snap_group) dispatch_group_wait(snap_group, DISPATCH_TIME_FOREVER);
}

static void snap_ensure(void) {
  if (snap_q) return;
  snap_q = dispatch_queue_create("invar.film.png", DISPATCH_QUEUE_SERIAL);
  snap_group = dispatch_group_create();
  snap_room = dispatch_semaphore_create(snap_most);
  atexit(snap_drain);
}

// Write beside the destination, then rename only a complete PNG into place. A failed render or write leaves the old
// picture alone, including when this is used directly rather than through a shell wrapper.
static int32_t snapshot_to(moonbit_string_t path, int transparent) {
  snap_drain();
  NSURL *destination = [NSURL fileURLWithPath:ns(path)];
  NSString *name = [NSString stringWithFormat:@".%@.%@.tmp.png", destination.lastPathComponent, NSUUID.UUID.UUIDString];
  NSURL *temporary = [[destination URLByDeletingLastPathComponent] URLByAppendingPathComponent:name];
  const char *temp_path = temporary.fileSystemRepresentation;
  int ok = transparent ? mb_render_snapshot_transparent(temp_path) : mb_render_snapshot(temp_path);
  if (ok && rename(temp_path, destination.fileSystemRepresentation) != 0) ok = 0;
  if (!ok) [[NSFileManager defaultManager] removeItemAtURL:temporary error:nil];
  return ok;
}

// The frame drawn last as it was drawn (the renderer's own pixels, not the film's encoding of them) written to `path`
// as a PNG: 1, or 0.
int32_t mbf_snapshot(moonbit_string_t path) {
  @autoreleasepool { return snapshot_to(path, 0); }
}

// A picture for compositing: the last frame over a transparent ground.
int32_t mbf_snapshot_transparent(moonbit_string_t path) {
  @autoreleasepool { return snapshot_to(path, 1); }
}

// Read back the retained offscreen canvas as drawn (no full-frame redraw) to `path` as a PNG: 1, or 0.
int32_t mbf_snapshot_drawn(moonbit_string_t path) {
  @autoreleasepool {
    snap_drain();
    NSURL *destination = [NSURL fileURLWithPath:ns(path)];
    NSString *name = [NSString stringWithFormat:@".%@.%@.tmp.png", destination.lastPathComponent, NSUUID.UUID.UUIDString];
    NSURL *temporary = [[destination URLByDeletingLastPathComponent] URLByAppendingPathComponent:name];
    const char *temp_path = temporary.fileSystemRepresentation;
    int ok = mb_render_snapshot_drawn(temp_path);
    if (ok && rename(temp_path, destination.fileSystemRepresentation) != 0) ok = 0;
    if (!ok) [[NSFileManager defaultManager] removeItemAtURL:temporary error:nil];
    return ok;
  }
}

// The frame `inst` (as mb_render_present takes them) drawn offscreen as a snapshot draws the last frame and written
// to `path` as a PNG (`transparent`: over a transparent ground), with no frame handed to be shown between. With
// `async_write` not 0 the pixels are read here and the PNG written behind (above): 1 then says it was taken,
// mbf_flush_snapshots whether it was written. 1, or 0.
int32_t mbf_snapshot_inst(const float *inst, int32_t count, double r, double g, double b, int32_t transparent,
                          int32_t async_write, moonbit_string_t path) {
  @autoreleasepool {
    NSURL *destination = [NSURL fileURLWithPath:ns(path)];
    NSString *name = [NSString stringWithFormat:@".%@.%@.tmp.png", destination.lastPathComponent, NSUUID.UUID.UUIDString];
    NSURL *temporary = [[destination URLByDeletingLastPathComponent] URLByAppendingPathComponent:name];
    int w = 0, h = 0;
    uint8_t *px = mb_render_read_snapshot_inst(inst, count, r, g, b, transparent != 0, &w, &h);
    if (!px) return 0;
    if (async_write != 0 && mb_render_snapshot_plain()) {
      snap_ensure();
      char *temp_path = strdup(temporary.fileSystemRepresentation);
      char *dest_path = strdup(destination.fileSystemRepresentation);
      if (!temp_path || !dest_path) {
        free(temp_path);
        free(dest_path);
        free(px);
        return 0;
      }
      dispatch_semaphore_wait(snap_room, DISPATCH_TIME_FOREVER);
      dispatch_group_async(snap_group, snap_q, ^{
        int ok = mb_png_write_bgra_fast(px, w, h, temp_path);
        free(px);
        if (ok && rename(temp_path, dest_path) != 0) ok = 0;
        if (!ok) {
          unlink(temp_path);
          fprintf(stderr, "film: could not write %s\n", dest_path);
          atomic_store(&snap_failed, 1);
        }
        free(temp_path);
        free(dest_path);
        dispatch_semaphore_signal(snap_room);
      });
      return 1;
    }
    snap_drain();
    const char *temp_path = temporary.fileSystemRepresentation;
    int ok = mb_render_snapshot_px(px, w, h, temp_path);
    if (ok && rename(temp_path, destination.fileSystemRepresentation) != 0) ok = 0;
    if (!ok) [[NSFileManager defaultManager] removeItemAtURL:temporary error:nil];
    return ok;
  }
}

// Every picture written behind written: 1 when all were since the last call, 0 when one was not (said as it failed).
int32_t mbf_flush_snapshots(void) {
  snap_drain();
  return atomic_exchange(&snap_failed, 0) ? 0 : 1;
}

// (film here: what it asks of the renderer through calls of its own, which src/host/film_none.c answers elsewhere)
int32_t mbf_supported(void) { return 1; }
void mbf_set_view(double w, double h, double scale) { mb_render_set_size(w, h, scale); }
void mbf_text_scale(double scale) { mb_text_set_scale(scale); }
void mbf_dirty(double x, double y, double w, double h) { mb_host_render_dirty(x, y, w, h); }

// The machine's clock (ms, monotonic): what a bench over a Tester times the frame's work by (src/film's bench; the
// run's own clock is the Tester's).
double mbf_now_ms(void) { return CACurrentMediaTime() * 1000.0; }

void mbf_exit(int32_t code) {
  fflush(stderr);
  exit(code);
}
