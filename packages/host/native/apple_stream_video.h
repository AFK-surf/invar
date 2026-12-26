// An app's own pictures on the system's video layer (a part of apple_stream.m, included there once): CVPixelBuffers that
// a decoder of the app's left in the graphics card's memory, in whatever it decodes to (4:2:0 of 8 or 10 bits, PQ,
// HLG), handed over one by one (mb_host_stream_pixels, @ui's Stream::show_pixel_buffer). On the main thread, but for
// video_drawn.
//
// An AVSampleBufferDisplayLayer in the stream's own layer, under its pointer, shows each as it comes. It is the layer
// that shows HDR as the system's own player does, and brings it down to what the screen has room for: a plain layer
// given the same surface is off by up to 16 of 255 on a screen that has none. How a film is turned and mirrored is
// that layer's transform, so no picture is drawn again for it.
//
// Handed over in a frame, one is not shown at once but from a time on (`at`), one refresh after the frame's. The window
// server puts a refresh together some 5 ms after the one before, and the way through this layer takes about as long on a
// busy Mac: shown at once, 23 to 48 of some 620 pictures handed over in ten seconds came too late there and were never
// seen.
//
// One of another size than the last, or turned another way, comes with a frame for which the app lays the film out anew:
// its view, the hole in the canvas over it, what lies around both. A layer is seen elsewhere a refresh before the canvas's
// frame is, and before a picture handed to this layer: at each such change the last film was seen for one refresh in the
// place of the new one. So all of it is for one time, by which the canvas is drawn on a busy Mac too (mb_render_hold: a
// refresh later than `at`, at 60 a second): the window's frame, its views, which look till then as they did
// (apple_views.m), this layer, turned as it was, and the pictures handed over meanwhile, of which the last is seen then,
// the film where it would be anyway.
//
// Where the canvas draws the stream instead (round, faded, fitted, in a shot) and in a picture of the window, Core Image
// makes sRGB (or Display P3) of it, turned the same way, its HDR brought down to white as that layer does on a screen
// without room for more.

#include "apple_layer_look.h"
#include "apple_stream_view.h"

// Whether what is put in layer `l` counts down from its top as it is seen. (A Mac's layers count up from their foot
// unless flipped on the way down to this one: AppKit's flipped view places its own sublayers, not ours.)
static BOOL counts_down(CALayer *l) {
#if TARGET_OS_OSX
  BOOL down = NO;
  for (CALayer *k = l; k; k = k.superlayer) down ^= k.geometryFlipped;
  return down;
#else
  (void)l;
  return YES;
#endif
}

// A sample handed to a video layer: to its renderer where it has one, else to itself. `alone`: those that still wait in
// it for their time never shown.
static void video_feed(AVSampleBufferDisplayLayer *l, CMSampleBufferRef sample, BOOL alone) {
  // (one that failed, or whose decoding the system stopped, as iOS does in the background, takes nothing till flushed)
  if (@available(macOS 14.0, iOS 17.0, *)) {
    AVSampleBufferVideoRenderer *r = l.sampleBufferRenderer;
    if (alone || r.status == AVQueuedSampleBufferRenderingStatusFailed || r.requiresFlushToResumeDecoding) [r flush];
    [r enqueueSampleBuffer:sample];
    return;
  }
  if (alone || l.status == AVQueuedSampleBufferRenderingStatusFailed || l.requiresFlushToResumeDecoding) [l flush];
  [l enqueueSampleBuffer:sample];
}

// Pixel buffer `px` as a sample to be shown from `at` on (s, CACurrentMediaTime's clock), 0 at once (retained; NULL: not
// one a layer takes).
static CMSampleBufferRef video_sample(MBStream *s, CVPixelBufferRef px, double at) {
  if (!s.videoFormat || !CMVideoFormatDescriptionMatchesImageBuffer(s.videoFormat, px)) {
    if (s.videoFormat) CFRelease(s.videoFormat);
    s.videoFormat = NULL;
    CMVideoFormatDescriptionRef made = NULL;
    if (CMVideoFormatDescriptionCreateForImageBuffer(NULL, px, &made) != noErr) return NULL;
    s.videoFormat = made;
  }
  CMTime from = at > 0 ? CMTimeMakeWithSeconds(at, NSEC_PER_SEC) : CMClockGetTime(CMClockGetHostTimeClock());
  CMSampleTimingInfo when = {kCMTimeInvalid, from, kCMTimeInvalid};
  CMSampleBufferRef out = NULL;
  if (CMSampleBufferCreateReadyWithImageBuffer(NULL, px, s.videoFormat, &when, &out) != noErr || !out) return NULL;
  if (at > 0) return out;
  CFArrayRef all = CMSampleBufferGetSampleAttachmentsArray(out, true);
  if (all && CFArrayGetCount(all) > 0) {
    CFDictionarySetValue((CFMutableDictionaryRef)CFArrayGetValueAtIndex(all, 0), kCMSampleAttachmentKey_DisplayImmediately, kCFBooleanTrue);
  }
  return out;
}

// A picture's transform on layers that count `down`, or up: mirrored, then turned clockwise as it is seen.
static CATransform3D turned(int turn, BOOL mirrored, BOOL down) {
  double angle = turn * M_PI / 180 * (down ? 1 : -1);
  return CATransform3DConcat(CATransform3DMakeScale(mirrored ? -1 : 1, 1, 1), CATransform3DMakeRotation(angle, 0, 0, 1));
}

// The video layer over the whole of the stream's, its picture mirrored and turned as it is to be shown, never animated.
static void video_put(MBStream *s) {
  CALayer *display = s.display;
  MBStreamFrame *f = s.played;
  AVSampleBufferDisplayLayer *l = s.video;
  if (!display || !f || !l) return;
  CGRect b = display.bounds;
  if (s.placedW > 0 && s.placedH > 0) b = CGRectMake(0, 0, s.placedW, s.placedH);
  BOOL side = f.turn % 180 != 0, down = counts_down(display);
  double w = side ? b.size.height : b.size.width, h = side ? b.size.width : b.size.height;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  l.transform = turned(f.turn, f.mirrored, down);
  l.bounds = CGRectMake(0, 0, w, h);
  l.position = CGPointMake(CGRectGetMidX(b), CGRectGetMidY(b));
  // (over all of it till then too, its sides the other way round where it lay on its side and this one does not)
  CATransform3D look = turned(s.turnWas, s.mirroredWas, down);
  if ((s.turnWas % 180 != 0) != side && w > 0 && h > 0) look = CATransform3DConcat(CATransform3DMakeScale(h / w, w / h, 1), look);
  layer_looks_till(l, look, s.anewAt);
  // (the layers it has inside follow now, in this transaction, not animated in one of their own)
  [l layoutIfNeeded];
  [CATransaction commit];
}

// The video layer gone, and what it showed.
static void video_drop(MBStream *s) {
  AVSampleBufferDisplayLayer *l = s.video;
  if (s.videoFormat) CFRelease(s.videoFormat);
  s.videoFormat = NULL;
  s.videoAt = 0;
  if (!l) return;
  s.video = nil;
  if (@available(macOS 14.0, iOS 17.0, *)) {
    [l.sampleBufferRenderer flushWithRemovalOfDisplayedImage:YES completionHandler:nil];
  } else {
    [l flushAndRemoveImage];
  }
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  [l removeFromSuperlayer];
  [CATransaction commit];
}

// The stream's picture (`played`) on its video layer, made with the first; `was` is the one it showed before, nil none. It
// is seen when it is to be (`at`), as long as that lies just ahead, and else at once, as the first is. One that is laid
// out `anew`, of another size than the one before or turned another way, waits only with its window, and none after it is
// seen before it.
static void video_show(MBStream *s, MBStreamFrame *was) {
  CALayer *display = s.display;
  MBStreamFrame *f = s.played;
  if (!display || !f) return;
  BOOL first = !s.video;
  BOOL anew = !was || was.turn != f.turn || was.mirrored != f.mirrored || was.w != f.w || was.h != f.h;
  double at = fmax(f.at, s.anewAt), now = CACurrentMediaTime();
  BOOL waits = was && at > now && at < now + 0.25;
  if (waits && anew) waits = (at = mb_render_hold(mb_views_stream_window(s.sid), at)) > 0;
  // Never before the last one: of two for one refresh the later is seen, its time a hair after the other's. Where that
  // would make it late (many for one time, a time before the last one's), those that still wait are let go instead: each
  // is older than it, and would come after it.
  double after = s.videoAt + 1e-4;
  BOOL alone = s.videoAt > 0 && (!waits || after > at + 1e-3);
  at = !waits ? 0 : alone ? at : MAX(at, after);
  CMSampleBufferRef sample = video_sample(s, f.pixels, at);
  if (!sample) return;
  if (first) {
    AVSampleBufferDisplayLayer *l = [AVSampleBufferDisplayLayer layer];
    l.videoGravity = AVLayerVideoGravityResize;  // (the stream's rect is the app's to give)
    s.video = l;
  }
  video_feed(s.video, sample, alone);
  s.videoAt = at;
  CFRelease(sample);
  if (!first && !anew) return;
  s.anewAt = at;
  s.turnWas = was.turn;
  s.mirroredWas = was.mirrored;
  [CATransaction begin];
  [CATransaction setDisableActions:YES];
  if (first) {
    [display insertSublayer:s.video atIndex:0];
    display.contents = nil;
    [s.onLayer removeAllObjects];
  }
  video_put(s);
  [CATransaction commit];
}

// ---- drawn by the canvas ----

static BOOL is_hdr(CVPixelBufferRef px) {
  CFTypeRef t = CVBufferCopyAttachment(px, kCVImageBufferTransferFunctionKey, NULL);
  BOOL is = t && (CFEqual(t, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ) || CFEqual(t, kCVImageBufferTransferFunction_ITU_R_2100_HLG));
  if (t) CFRelease(t);
  return is;
}

// What draws them, any thread's; made with the first.
static CIContext *video_context(void) {
  static CIContext *made;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    NSDictionary *o = @{kCIContextName : @"invar.stream", kCIContextCacheIntermediates : @NO};
    id<MTLDevice> gpu = mb_render_device();
    made = gpu ? [CIContext contextWithMTLDevice:gpu options:o] : [CIContext contextWithOptions:o];
  });
  return made;
}

// Frame f as it is seen: mirrored left to right, then turned clockwise.
static CIImage *video_image(MBStreamFrame *f) {
  static const CGImagePropertyOrientation ways[2][4] = {
      {kCGImagePropertyOrientationUp, kCGImagePropertyOrientationRight, kCGImagePropertyOrientationDown, kCGImagePropertyOrientationLeft},
      {kCGImagePropertyOrientationUpMirrored, kCGImagePropertyOrientationRightMirrored, kCGImagePropertyOrientationDownMirrored,
       kCGImagePropertyOrientationLeftMirrored}};
  CIImage *im = nil;
  if (is_hdr(f.pixels)) {
    // 1000 cd/m2 to white and what lies under it as the video layer has it (at most 16 of 255 off, 5 on average).
    // Core Image's own way, all there is before, is brighter by up to 62.
    if (@available(macOS 15.0, iOS 18.0, *)) {
      CIImage *all = [CIImage imageWithCVPixelBuffer:f.pixels options:@{kCIImageExpandToHDR : @YES}];
      CIFilter *tone = all ? [CIFilter filterWithName:@"CIToneMapHeadroom"] : nil;
      [tone setValue:all forKey:kCIInputImageKey];
      [tone setValue:@(1000.0 / 203) forKey:@"inputSourceHeadroom"];
      [tone setValue:@1 forKey:@"inputTargetHeadroom"];
      im = tone.outputImage;
    }
    if (!im) im = [CIImage imageWithCVPixelBuffer:f.pixels options:@{kCIImageToneMapHDRtoSDR : @YES}];
  } else {
    im = [CIImage imageWithCVPixelBuffer:f.pixels];
  }
  return [im imageByApplyingCGOrientation:ways[f.mirrored ? 1 : 0][(f.turn / 90) & 3]];
}

// Frame f drawn whole into `out`, BGRA of the size it is seen at, in sRGB's colours or (`p3`) Display P3's.
static BOOL video_drawn(MBStreamFrame *f, CVPixelBufferRef out, BOOL p3) {
  CIImage *im = video_image(f);
  CGColorSpaceRef colors = CGColorSpaceCreateWithName(p3 ? kCGColorSpaceDisplayP3 : kCGColorSpaceSRGB);
  if (im && colors) [video_context() render:im toCVPixelBuffer:out bounds:im.extent colorSpace:colors];
  if (colors) CGColorSpaceRelease(colors);
  return im && colors;
}

// The frame stream sid shows, as it is seen and in sRGB's colours, for a picture of the window (apple_views.m), its
// layer being none of the canvas's: the caller's to release; NULL none.
CGImageRef mb_stream_copy_image(int sid) {
  MBStream *s = stream_of(sid);
  if (!s || !s.displayed) return NULL;
  MBStreamFrame *f = s.played;
  if (!f) {
    f = [MBStreamFrame new];
    f.pixels = CVPixelBufferRetain(s.displayed);
  }
  CIImage *im = video_image(f);
  CGColorSpaceRef colors = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
  CGImageRef out = im && colors ? [video_context() createCGImage:im fromRect:im.extent format:kCIFormatBGRA8 colorSpace:colors] : NULL;
  if (colors) CGColorSpaceRelease(colors);
  return out;
}

// ---- handed over ----

// A picture of the app's own (@hostapi.stream_pixels): `px` a CVPixelBuffer's address, retained here for as long as it
// is shown, mirrored left to right (`mirrored`) and then turned clockwise by `turn` degrees (0, 90, 180, 270), and seen
// from `at` on (ms, mb_now_ms's clock; below 0 at once: video_show). The size it is seen at, width << 32 | height; 0
// refused, and nothing changed: no such stream, no pixel buffer, one that lies in no memory a layer can show, or a turn
// that is none. Of no stream (`sid` 0) the same answer, and nothing shown: whether a stream is worth opening for it.
//
// What the stream was handed before it comes too late to be shown: its route's frames are the app's again, and none is
// kept or said decoded, not one still in a decoder either (`pictures`).
int64_t mb_host_stream_pixels(int32_t sid, int64_t px, double ts, int32_t turn, int32_t mirrored, double at) {
  MBStream *s = stream_of(sid);
  CVPixelBufferRef p = (CVPixelBufferRef)(intptr_t)px;
  if (sid != 0 && (!s || s.closed)) return 0;
  if (!p || CFGetTypeID(p) != CVPixelBufferGetTypeID() || !CVPixelBufferGetIOSurface(p)) return 0;
  if (turn != 0 && turn != 90 && turn != 180 && turn != 270) return 0;
  int w = (int)CVPixelBufferGetWidth(p), h = (int)CVPixelBufferGetHeight(p);
  if (w <= 0 || h <= 0) return 0;
  BOOL side = turn == 90 || turn == 270;
  MBStreamFrame *f = [MBStreamFrame new];
  f.ts = ts;
  f.w = side ? h : w;
  f.h = side ? w : h;
  f.turn = turn;
  f.mirrored = mirrored != 0;
  f.video = YES;
  f.at = at / 1000;
  f.pixels = CVPixelBufferRetain(p);
  if (s) {
    unroute(sid, 1);
    @synchronized(s) {
      s.pictures += 1;
      [s.decoded removeAllObjects];
      for (NSUInteger i = 0; i < s.events.count; i++) {
        if ([s.events[i] hasPrefix:@"f "]) s.events[i] = [@"d " stringByAppendingString:[s.events[i] componentsSeparatedByString:@" "][1]];
      }
    }
    if (s.pacedQueue.count > 0) pace_clear(s, YES);
    s.directAt = -1;
    show_frame(s, f);
  }
  return (int64_t)f.w << 32 | f.h;
}
