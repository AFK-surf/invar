// Invar's film on Apple's systems (src/film): a frame's instances drawn by the host's renderer offscreen and read back
// (src/host/apple_render.m, mb_render_read), written into an H.264 MP4 by AVFoundation's writer at the frame it is to
// be; and what a program run from the command line needs besides: its arguments, a line said, a file read or
// written, the main queue turned for what the host tells there (a picture decoded).
#import <AVFoundation/AVFoundation.h>
#import <CoreVideo/CoreVideo.h>
#import <Foundation/Foundation.h>
#import <QuartzCore/QuartzCore.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include "invar_env.h"
#include <string.h>
#include <stdatomic.h>
#include <unistd.h>
#import "apple.h"
#include "offscreen_gamut_api.h"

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
void mb_render_gpu_log_line(const char *msg);

static NSString *ns(moonbit_string_t s) {
  return [NSString stringWithCharacters:(const unichar *)s length:(NSUInteger)Moonbit_array_length(s)];
}

static moonbit_string_t mb(NSString *s) {
  NSUInteger n = s.length;
  moonbit_string_t out = moonbit_make_string((int32_t)n, 0);
  [s getCharacters:(unichar *)out range:NSMakeRange(0, n)];
  return out;
}

// Bounded per-step timeout (seconds) so a stalled VideoToolbox / XPC encoder can never wedge the caller forever.
static const int64_t film_step_timeout_s = 20;

@interface FilmSession : NSObject {
@public
  atomic_int _abandoned;
}
@property(nonatomic, strong) dispatch_queue_t q;
@property(nonatomic, strong) AVAssetWriter *writer;
@property(nonatomic, strong) AVAssetWriterInput *input;
@property(nonatomic, strong) AVAssetWriterInputPixelBufferAdaptor *adaptor;
@property(nonatomic, strong) NSURL *destination;
@property(nonatomic, strong) NSURL *temporary;
@property(nonatomic, assign) int32_t w;
@property(nonatomic, assign) int32_t h;
@property(nonatomic, assign) int32_t fps;
@property(nonatomic, assign) int p3;
@property(nonatomic, assign) int frame_p3;
@property(nonatomic, assign) int fresh;
@property(nonatomic, assign) int32_t last_k;
@property(nonatomic, assign) CVPixelBufferRef shown;
@end

@implementation FilmSession
- (void)dealloc {
  if (_shown) {
    CVPixelBufferRelease(_shown);
    _shown = NULL;
  }
}
@end

// Active writer session (only touched on caller thread; all AVFoundation calls run exclusively on `s.q`).
static FilmSession *cur_film;
// Published/discarded paths for the most recent opened take (caller-thread owned, decoupled from abandoned sessions).
static NSURL *film_destination;
static NSURL *film_temporary;

static void film_schedule_abandon_cleanup(FilmSession *s) {
  if (!s) return;
  atomic_store(&s->_abandoned, 1);
  if (s.temporary) {
    [[NSFileManager defaultManager] removeItemAtURL:s.temporary error:nil];
  }
  dispatch_queue_t q = s.q;
  if (!q) return;
  dispatch_async(q, ^{
    @autoreleasepool {
      if (s.writer) {
        if (s.writer.status == AVAssetWriterStatusWriting) {
          [s.writer cancelWriting];
        }
      }
      if (s.shown) {
        CVPixelBufferRelease(s.shown);
        s.shown = NULL;
      }
      s.adaptor = nil;
      s.input = nil;
      s.writer = nil;
      if (s.temporary) {
        [[NSFileManager defaultManager] removeItemAtURL:s.temporary error:nil];
      }
    }
  });
}

// Run `work` on `s.q`, waiting at most `film_step_timeout_s` seconds.
// On timeout, marks `s` abandoned, clears `cur_film`, removes any temp file, and never touches `s.writer` again
// from the caller thread (not even `.status` or `.error`). The queued cleanup block cancels and drops references
// once the blocked system call returns.
static int film_run_step(FilmSession *s, const char *step, void (^work)(void)) {
  if (!s || !s.q || atomic_load(&s->_abandoned)) return 0;
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  dispatch_async(s.q, ^{
    @autoreleasepool {
      if (!atomic_load(&s->_abandoned)) {
        work();
      }
      dispatch_semaphore_signal(done);
    }
  });
  long late = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, film_step_timeout_s * NSEC_PER_SEC));
  if (!late) return 1;
  fprintf(stderr, "film: writer timed out after %llds in %s\n", (long long)film_step_timeout_s, step);
  if (cur_film == s) cur_film = nil;
  if (film_temporary && s.temporary && [film_temporary isEqual:s.temporary]) {
    film_temporary = nil;
    film_destination = nil;
  }
  film_schedule_abandon_cleanup(s);
  return 0;
}

// Cancel and discard `s` on its own queue with bounded wait; clears `cur_film` and caller-owned temp paths.
static int32_t film_cancel_session(FilmSession *s) {
  mb_render_set_fixed_dt(0.0);
  if (cur_film == s) cur_film = nil;
  NSURL *tmp = film_temporary;
  film_temporary = nil;
  film_destination = nil;
  if (s) {
    if (!tmp) tmp = s.temporary;
    if (!film_run_step(s, "cancel", ^{
          if (s.writer && s.writer.status == AVAssetWriterStatusWriting) {
            [s.writer cancelWriting];
          }
          if (s.shown) {
            CVPixelBufferRelease(s.shown);
            s.shown = NULL;
          }
          s.adaptor = nil;
          s.input = nil;
          s.writer = nil;
          if (s.temporary) {
            [[NSFileManager defaultManager] removeItemAtURL:s.temporary error:nil];
          }
        })) {
      return 0;
    }
  }
  if (tmp) [[NSFileManager defaultManager] removeItemAtURL:tmp error:nil];
  return 1;
}

int32_t mbf_cancel(void) {
  @autoreleasepool {
    return film_cancel_session(cur_film);
  }
}

// A film begun for `path`, `w` × `h` pixels (to even numbers, as H.264's 4:2:0 has them),
// `fps` frames a second: 1, or 0 with what went wrong said.
int32_t mbf_open_path(NSString *path, int32_t w, int32_t h, int32_t fps) {
  @autoreleasepool {
    if (cur_film) {
      film_cancel_session(cur_film);
    }
    if (film_temporary) {
      [[NSFileManager defaultManager] removeItemAtURL:film_temporary error:nil];
      film_temporary = nil;
      film_destination = nil;
    }
    NSURL *url = [NSURL fileURLWithPath:path];
    NSString *temporary = [NSString stringWithFormat:@".%@.%@.tmp.mp4", url.lastPathComponent, NSUUID.UUID.UUIDString];
    NSURL *tmp_url = [[url URLByDeletingLastPathComponent] URLByAppendingPathComponent:temporary];
    FilmSession *s = [[FilmSession alloc] init];
    atomic_init(&s->_abandoned, 0);
    s.q = dispatch_queue_create("invar.film.writer", DISPATCH_QUEUE_SERIAL);
    s.destination = url;
    s.temporary = tmp_url;
    s.w = w & ~1;
    s.h = h & ~1;
    s.fps = fps;
    s.p3 = mb_render_color_gamut_requested() ? 1 : 0;
    s.frame_p3 = s.p3;
    s.fresh = 0;
    s.last_k = -1;
    cur_film = s;
    film_destination = url;
    film_temporary = tmp_url;

    __block int opened = 0;
    __block NSString *open_err = nil;
    int ran = film_run_step(s, "open/startWriting", ^{
      NSError *err = nil;
      AVAssetWriter *wr = [[AVAssetWriter alloc] initWithURL:s.temporary fileType:AVFileTypeMPEG4 error:&err];
      if (!wr) {
        open_err = err ? [err.localizedDescription copy] : @"could not create writer";
        return;
      }
      // (the renderer's pixels as a screen's: BT.709 by default, or Display P3 when wide-gamut film is requested)
      NSDictionary *color = @{
        AVVideoColorPrimariesKey : s.p3 ? AVVideoColorPrimaries_P3_D65 : AVVideoColorPrimaries_ITU_R_709_2,
        AVVideoTransferFunctionKey : AVVideoTransferFunction_ITU_R_709_2,
        AVVideoYCbCrMatrixKey : AVVideoYCbCrMatrix_ITU_R_709_2,
      };
      NSDictionary *settings = @{
        AVVideoCodecKey : AVVideoCodecTypeH264,
        AVVideoWidthKey : @(s.w),
        AVVideoHeightKey : @(s.h),
        AVVideoColorPropertiesKey : color,
        AVVideoCompressionPropertiesKey : @{
          AVVideoAverageBitRateKey : @(s.w * s.h * 6),
          AVVideoProfileLevelKey : AVVideoProfileLevelH264HighAutoLevel,
          AVVideoMaxKeyFrameIntervalKey : @(s.fps),
          AVVideoAllowFrameReorderingKey : @NO,
        },
      };
      AVAssetWriterInput *inp = [AVAssetWriterInput assetWriterInputWithMediaType:MB_MEDIA_VIDEO outputSettings:settings];
      inp.expectsMediaDataInRealTime = NO;
      NSDictionary *px = @{
        (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
        (id)kCVPixelBufferWidthKey : @(s.w),
        (id)kCVPixelBufferHeightKey : @(s.h),
      };
      AVAssetWriterInputPixelBufferAdaptor *adp =
          [AVAssetWriterInputPixelBufferAdaptor assetWriterInputPixelBufferAdaptorWithAssetWriterInput:inp
                                                                           sourcePixelBufferAttributes:px];
      s.writer = wr;
      s.input = inp;
      s.adaptor = adp;
      if (![wr canAddInput:inp]) {
        open_err = [NSString stringWithFormat:@"the writer takes no H.264 of %d x %d", s.w, s.h];
        return;
      }
      [wr addInput:inp];
      if (![wr startWriting]) {
        open_err = wr.error ? [wr.error.localizedDescription copy] : @"startWriting failed";
        return;
      }
      [wr startSessionAtSourceTime:kCMTimeZero];
      opened = 1;
    });
    if (!ran) {
      mb_render_set_fixed_dt(0.0);
      return 0;
    }
    if (!opened) {
      fprintf(stderr, "film: %s\n", (open_err ?: @"open failed").UTF8String);
      film_cancel_session(s);
      return 0;
    }
    mb_render_set_fixed_dt(fps > 0 ? 1.0 / (double)fps : 0.0);
    mb_render_adaptive_reset();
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

// Runs exclusively on `s.q`. Takes ownership of `px` (frees it).
static int film_set_shown_px_on_q(FilmSession *s, uint8_t *px, int w, int h, int px_p3) {
  if (!px) return 0;
  CVPixelBufferRef pb = NULL;
  if (s.adaptor && s.adaptor.pixelBufferPool) {
    CVPixelBufferPoolCreatePixelBuffer(NULL, s.adaptor.pixelBufferPool, &pb);
  }
  if (!pb) CVPixelBufferCreate(NULL, s.w, s.h, kCVPixelFormatType_32BGRA, NULL, &pb);
  if (!pb) {
    free(px);
    return 0;
  }
  CVPixelBufferLockBaseAddress(pb, 0);
  uint8_t *dst = CVPixelBufferGetBaseAddress(pb);
  size_t bpr = CVPixelBufferGetBytesPerRow(pb);
  int rows = s.h < h ? s.h : h, cols = s.w < w ? s.w : w;
  int ok_copy = 1;
  if (px_p3 == s.p3) {
    for (int y = 0; y < rows; y++) memcpy(dst + (size_t)y * bpr, px + (size_t)y * w * 4, (size_t)cols * 4);
  } else {
    CGColorSpaceRef src_cs = CGColorSpaceCreateWithName(px_p3 ? kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
    CGColorSpaceRef dst_cs = CGColorSpaceCreateWithName(s.p3 ? kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
    CGBitmapInfo info = kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little;
    CGContextRef src_ctx =
        src_cs ? CGBitmapContextCreate(px, (size_t)w, (size_t)h, 8, (size_t)w * 4, src_cs, info) : NULL;
    CGImageRef src_img = src_ctx ? CGBitmapContextCreateImage(src_ctx) : NULL;
    CGImageRef draw_img = src_img;
    if (src_img && (cols != w || rows != h)) {
      draw_img = CGImageCreateWithImageInRect(src_img, CGRectMake(0, 0, cols, rows));
    }
    CGContextRef dst_ctx =
        dst_cs ? CGBitmapContextCreate(dst, (size_t)s.w, (size_t)s.h, 8, bpr, dst_cs, info) : NULL;
    if (dst_ctx && draw_img) {
      if (cols != s.w || rows != s.h) memset(dst, 0, (size_t)s.h * bpr);
      CGContextSetBlendMode(dst_ctx, kCGBlendModeCopy);
      CGContextDrawImage(dst_ctx, CGRectMake(0, s.h - rows, cols, rows), draw_img);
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
  if (s.p3) {
    CVBufferSetAttachment(pb, kCVImageBufferColorPrimariesKey, kCVImageBufferColorPrimaries_P3_D65,
                          kCVAttachmentMode_ShouldPropagate);
    CVBufferSetAttachment(pb, kCVImageBufferTransferFunctionKey, kCVImageBufferTransferFunction_sRGB,
                          kCVAttachmentMode_ShouldPropagate);
  }
  free(px);
  if (s.shown) CVPixelBufferRelease(s.shown);
  s.shown = pb;
  return 1;
}

static int film_set_shown_px(FilmSession *s, uint8_t *px, int w, int h, int px_p3) {
  if (!s || !s.q || atomic_load(&s->_abandoned) || !px) {
    free(px);
    return 0;
  }
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  __block int ok = 0;
  uint8_t *owned_px = px;
  dispatch_async(s.q, ^{
    @autoreleasepool {
      if (!atomic_load(&s->_abandoned)) {
        ok = film_set_shown_px_on_q(s, owned_px, w, h, px_p3);
      } else {
        free(owned_px);
      }
      dispatch_semaphore_signal(done);
    }
  });
  long late = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, film_step_timeout_s * NSEC_PER_SEC));
  if (!late) return ok;
  fprintf(stderr, "film: writer timed out after %llds in draw/pixelBuffer\n", (long long)film_step_timeout_s);
  if (cur_film == s) cur_film = nil;
  if (film_temporary && s.temporary && [film_temporary isEqual:s.temporary]) {
    film_temporary = nil;
    film_destination = nil;
  }
  film_schedule_abandon_cleanup(s);
  mb_render_set_fixed_dt(0.0);
  return 0;
}

static int film_append_at(FilmSession *s, int32_t k) {
  if (!s) return 0;
  __block int ok = 0;
  __block NSString *err_msg = nil;
  int ran = film_run_step(s, "append", ^{
    if (!s.writer || !s.input || !s.adaptor || !s.shown) {
      err_msg = @"writer not ready";
      return;
    }
    double waited = 0;
    const double max_wait = (double)(film_step_timeout_s > 2 ? film_step_timeout_s - 2 : film_step_timeout_s);
    while (!s.input.readyForMoreMediaData && s.writer.status == AVAssetWriterStatusWriting &&
           !atomic_load(&s->_abandoned) && waited < max_wait) {
      usleep(1000);
      waited += 0.001;
    }
    if (atomic_load(&s->_abandoned)) return;
    if (!s.input.readyForMoreMediaData) {
      err_msg = s.writer.error ? [s.writer.error.localizedDescription copy] : @"the writer took no more";
      return;
    }
    if (![s.adaptor appendPixelBuffer:s.shown withPresentationTime:CMTimeMake(k, s.fps)]) {
      err_msg = s.writer.error ? [s.writer.error.localizedDescription copy] : @"appendPixelBuffer failed";
      return;
    }
    ok = 1;
  });
  if (!ran) {
    mb_render_set_fixed_dt(0.0);
    return 0;
  }
  if (!ok) {
    fprintf(stderr, "film: frame %d: %s\n", k, (err_msg ?: @"no word why").UTF8String);
  }
  return ok;
}

// The instances drawn offscreen and read back into a picture of the film's (the picture the next frames written
// are): 1, or 0 when nothing could be drawn or kept.
int32_t mbf_draw(const float *inst, int32_t count, double r, double g, double b) {
  @autoreleasepool {
    FilmSession *s = cur_film;
    if (!s) return 0;
    int frame_p3 = mb_render_color_gamut_requested() ? 1 : 0;
    s.frame_p3 = frame_p3;
    int w = 0, h = 0;
    uint8_t *px = mb_render_read(inst, count, r, g, b, &w, &h);
    if (!film_set_shown_px(s, px, w, h, frame_p3)) return 0;
    s.fresh = 1;
    return 1;
  }
}

// The picture drawn last written as frame `k` (k / fps s in): 1, or 0 with what went wrong said.
int32_t mbf_put(int32_t k) {
  @autoreleasepool {
    FilmSession *s = cur_film;
    if (!s) return 0;
    if (s.last_k >= 0 && k > s.last_k + 1 && mb_render_adaptive_settling()) {
      for (int32_t j = s.last_k + 1; j < k && mb_render_adaptive_settling(); j++) {
        mb_render_set_offscreen_gamut(s.frame_p3);
        int w = 0, h = 0;
        uint8_t *px = mb_render_read_step(&w, &h);
        if (!film_set_shown_px(s, px, w, h, s.frame_p3)) return 0;
        if (!film_append_at(s, j)) return 0;
      }
    }
    if (!s.fresh && mb_render_adaptive_settling()) {
      mb_render_set_offscreen_gamut(s.frame_p3);
      int w = 0, h = 0;
      uint8_t *px = mb_render_read_step(&w, &h);
      if (!film_set_shown_px(s, px, w, h, s.frame_p3)) return 0;
    }
    s.fresh = 0;
    if (!film_append_at(s, k)) return 0;
    s.last_k = k;
    return 1;
  }
}

// The film ended after `frames` frames and written out whole: 1, or 0 with what went wrong said.
int32_t mbf_close(int32_t frames) {
  @autoreleasepool {
    FilmSession *s = cur_film;
    int ok_tail = 1;
    if (s && s.last_k >= 0 && s.last_k + 1 < frames && mb_render_adaptive_settling()) {
      for (int32_t j = s.last_k + 1; j < frames && mb_render_adaptive_settling(); j++) {
        mb_render_set_offscreen_gamut(s.frame_p3);
        int w = 0, h = 0;
        uint8_t *px = mb_render_read_step(&w, &h);
        if (!film_set_shown_px(s, px, w, h, s.frame_p3) || !film_append_at(s, j)) {
          ok_tail = 0;
          break;
        }
        s.last_k = j;
        if (cur_film != s) {
          ok_tail = 0;
          break;
        }
      }
    }
    mb_render_set_fixed_dt(0.0);
    if (!s || cur_film != s) return 0;
    cur_film = nil;

    if (!film_run_step(s, "close/endSession", ^{
          if (s.input) [s.input markAsFinished];
          if (s.writer) [s.writer endSessionAtSourceTime:CMTimeMake(frames, s.fps)];
        })) {
      return 0;
    }

    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block BOOL finished_ok = NO;
    __block NSString *err_desc = nil;
    dispatch_async(s.q, ^{
      @autoreleasepool {
        AVAssetWriter *wr = s.writer;
        if (atomic_load(&s->_abandoned) || !wr) {
          dispatch_semaphore_signal(done);
          return;
        }
        [wr finishWritingWithCompletionHandler:^{
          @autoreleasepool {
            if (!atomic_load(&s->_abandoned)) {
              finished_ok = (wr.status == AVAssetWriterStatusCompleted);
              if (!finished_ok) {
                err_desc = wr.error ? [wr.error.localizedDescription copy] : nil;
              }
            }
            dispatch_semaphore_signal(done);
          }
        }];
      }
    });
    long late = dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, film_step_timeout_s * NSEC_PER_SEC));
    if (late) {
      fprintf(stderr, "film: writer timed out after %llds in close/finishWriting\n", (long long)film_step_timeout_s);
      if (film_temporary && s.temporary && [film_temporary isEqual:s.temporary]) {
        film_temporary = nil;
        film_destination = nil;
      }
      film_schedule_abandon_cleanup(s);
      return 0;
    }

    int ok = ok_tail && finished_ok;
    if (!ok) {
      fprintf(stderr, "film: not written out (%s)\n", (err_desc ?: @"finishWriting failed").UTF8String);
    }
    // Release encoder objects cleanly on `s.q` with bounded wait.
    film_run_step(s, "close/release", ^{
      if (s.shown) {
        CVPixelBufferRelease(s.shown);
        s.shown = NULL;
      }
      s.adaptor = nil;
      s.input = nil;
      s.writer = nil;
    });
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
static int32_t mbf_snapshot_inst_path(const float *inst, int32_t count, double r, double g, double b,
                                      int32_t transparent, int32_t async_write, NSString *path) {
  @autoreleasepool {
    NSURL *destination = [NSURL fileURLWithPath:path];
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
        char msg[1024];
        snprintf(msg, sizeof(msg), "film: mbf_snapshot_inst: strdup failed (%dx%d) for %s", w, h,
                 destination.fileSystemRepresentation);
        mb_render_gpu_log_line(msg);
        free(temp_path);
        free(dest_path);
        free(px);
        return 0;
      }
      dispatch_semaphore_wait(snap_room, DISPATCH_TIME_FOREVER);
      dispatch_group_async(snap_group, snap_q, ^{
        int ok = mb_png_write_bgra_fast(px, w, h, temp_path);
        free(px);
        if (!ok) {
          char msg[1024];
          snprintf(msg, sizeof(msg), "film: mbf_snapshot_inst: async png write failed (%dx%d) for %s", w, h, temp_path);
          mb_render_gpu_log_line(msg);
        } else if (rename(temp_path, dest_path) != 0) {
          int err = errno;
          char msg[1024];
          snprintf(msg, sizeof(msg), "film: mbf_snapshot_inst: async rename failed (errno=%d: %s) for %s", err,
                   strerror(err), dest_path);
          mb_render_gpu_log_line(msg);
          ok = 0;
        }
        if (!ok) {
          unlink(temp_path);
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
    if (!ok) {
      char msg[1024];
      snprintf(msg, sizeof(msg), "film: mbf_snapshot_inst: mb_render_snapshot_px failed (%dx%d) for %s", w, h,
               temp_path ? temp_path : "(null)");
      mb_render_gpu_log_line(msg);
    } else if (rename(temp_path, destination.fileSystemRepresentation) != 0) {
      int err = errno;
      char msg[1024];
      snprintf(msg, sizeof(msg), "film: mbf_snapshot_inst: rename failed (errno=%d: %s) for %s", err, strerror(err),
               destination.fileSystemRepresentation);
      mb_render_gpu_log_line(msg);
      ok = 0;
    }
    if (!ok) [[NSFileManager defaultManager] removeItemAtURL:temporary error:nil];
    return ok;
  }
}

int32_t mbf_snapshot_inst(const float *inst, int32_t count, double r, double g, double b, int32_t transparent,
                          int32_t async_write, moonbit_string_t path) {
  @autoreleasepool {
    return mbf_snapshot_inst_path(inst, count, r, g, b, transparent, async_write, ns(path));
  }
}

// Draw `inst` offscreen and write straight RGBA8 pixels (rows from the top) into `out`.
// When `transparent` is non-zero, clears to (0, 0, 0, 0) and unpremultiplies alpha identically to
// `mb_png_write_bgra_fast`; otherwise `mb_render_read_snapshot_inst` flattens opaque frames to alpha 255.
int32_t mbf_read_rgba_inst(const float *inst, int32_t count, double r, double g, double b, int32_t transparent,
                           uint8_t *out, int32_t out_len) {
  if (!out || out_len < 0 || count < 0 || (count > 0 && !inst)) return 0;
  @autoreleasepool {
    int w = 0, h = 0;
    uint8_t *px = mb_render_read_snapshot_inst(inst, count, r, g, b, transparent != 0, &w, &h);
    if (!px || w <= 0 || h <= 0) {
      free(px);
      return 0;
    }
    size_t n_px = (size_t)w * (size_t)h;
    if ((size_t)w > SIZE_MAX / 4u / (size_t)h || n_px > (size_t)out_len / 4u) {
      free(px);
      return 0;
    }
    for (size_t i = 0, end = n_px * 4u; i < end; i += 4u) {
      unsigned bb = px[i + 0], gg = px[i + 1], rr = px[i + 2], a = transparent ? px[i + 3] : 255u;
      if (a == 255u) {
        out[i + 0] = (uint8_t)rr;
        out[i + 1] = (uint8_t)gg;
        out[i + 2] = (uint8_t)bb;
        out[i + 3] = 255u;
      } else if (a == 0u) {
        out[i + 0] = out[i + 1] = out[i + 2] = out[i + 3] = 0u;
      } else {
        unsigned half = a >> 1;
        unsigned ur = (rr * 255u + half) / a;
        unsigned ug = (gg * 255u + half) / a;
        unsigned ub = (bb * 255u + half) / a;
        out[i + 0] = (uint8_t)(ur > 255u ? 255u : ur);
        out[i + 1] = (uint8_t)(ug > 255u ? 255u : ug);
        out[i + 2] = (uint8_t)(ub > 255u ? 255u : ub);
        out[i + 3] = (uint8_t)a;
      }
    }
    free(px);
    return 1;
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
