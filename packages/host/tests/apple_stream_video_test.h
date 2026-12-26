// Tests of an app's own pictures on a stream (`packages/host/native/apple_stream_video.h`), a part of
// `apple_stream_ack_test.m`, included there once: what `mb_host_stream_pixels` refuses and the sizes it says; the video
// layer's life in the stream's layer (made with the first picture, under the pointer, gone with a plain frame, the view and
// the stream, not with a JPEG; nothing it showed kept), when it shows each, its window held where one is of another shape,
// and where it puts one that is turned and mirrored, the last one's way kept till it is seen; what the canvas and a picture
// of the window get of the same picture, turned the same way, HDR brought down; what becomes of the frames that were handed
// over before it and are decoded after it; and that `mb_stream_external_pixels` says 1 on a layer alone.
#import <objc/runtime.h>

// Stream n's view is in window n + 20. The window held last, 0 none, and from when on it was to be: it is till 16 ms after
// that, but not at all while it is being sized.
int mb_views_stream_window(int sid) { return sid + 20; }
static int held_wid;
static double held_at;
static int window_sized;
double mb_render_hold(int wid, double at) {
  held_wid = wid;
  held_at = at;
  return window_sized ? 0 : at + 0.016;
}

enum { W = 64, H = 48 };

static NSDictionary *shown_attrs(void) {
  return @{(id)kCVPixelBufferIOSurfacePropertiesKey : @{}, (id)kCVPixelBufferMetalCompatibilityKey : @YES};
}

static void label(CVPixelBufferRef px, CFStringRef primaries, CFStringRef transfer, CFStringRef matrix) {
  CVBufferSetAttachment(px, kCVImageBufferColorPrimariesKey, primaries, kCVAttachmentMode_ShouldPropagate);
  CVBufferSetAttachment(px, kCVImageBufferTransferFunctionKey, transfer, kCVAttachmentMode_ShouldPropagate);
  if (matrix) CVBufferSetAttachment(px, kCVImageBufferYCbCrMatrixKey, matrix, kCVAttachmentMode_ShouldPropagate);
}

// Its quarters red, green (over) and blue, white (under): which way round it lies can be told from any of them.
static const uint8_t quarters[2][2][3] = {{{255, 0, 0}, {0, 255, 0}}, {{0, 0, 255}, {255, 255, 255}}};
static CVPixelBufferRef quartered(void) {
  CVPixelBufferRef px = NULL;
  CVPixelBufferCreate(NULL, W, H, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)shown_attrs(), &px);
  if (!px) return NULL;
  CVPixelBufferLockBaseAddress(px, 0);
  uint8_t *b = CVPixelBufferGetBaseAddress(px);
  size_t row = CVPixelBufferGetBytesPerRow(px);
  for (int y = 0; y < H; y++)
    for (int x = 0; x < W; x++) {
      const uint8_t *c = quarters[y >= H / 2][x >= W / 2];
      uint8_t *p = b + (size_t)y * row + 4 * x;
      p[0] = c[2], p[1] = c[1], p[2] = c[0], p[3] = 255;
    }
  CVPixelBufferUnlockBaseAddress(px, 0);
  label(px, kCVImageBufferColorPrimaries_ITU_R_709_2, kCVImageBufferTransferFunction_sRGB, NULL);
  return px;
}

// A grey of `nits` cd/m2, as a film of 10 bits in PQ and BT.2020 has it.
static CVPixelBufferRef hdr_grey(double nits) {
  CVPixelBufferRef px = NULL;
  CVPixelBufferCreate(NULL, W, H, kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange, (__bridge CFDictionaryRef)shown_attrs(), &px);
  if (!px) return NULL;
  double y = pow(nits / 10000.0, 0.1593017578125);
  double e = pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
  CVPixelBufferLockBaseAddress(px, 0);
  for (int plane = 0; plane < 2; plane++) {
    uint16_t v = (uint16_t)((int)lround(plane ? 512 : 64 + 876 * e) << 6);
    uint8_t *b = CVPixelBufferGetBaseAddressOfPlane(px, plane);
    size_t row = CVPixelBufferGetBytesPerRowOfPlane(px, plane);
    for (int r = 0; r < (plane ? H / 2 : H); r++)
      for (int x = 0; x < W; x++) ((uint16_t *)(b + (size_t)r * row))[x] = v;
  }
  CVPixelBufferUnlockBaseAddress(px, 0);
  label(px, kCVImageBufferColorPrimaries_ITU_R_2020, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ, kCVImageBufferYCbCrMatrix_ITU_R_2020);
  return px;
}

// Where a point of a picture (0..1 from its top left) is seen: mirrored left to right, then turned clockwise.
static void seen_at(int turn, int mirrored, double *u, double *v) {
  double a = mirrored ? 1 - *u : *u, b = *v;
  *u = turn == 90 ? 1 - b : turn == 180 ? 1 - a : turn == 270 ? b : a;
  *v = turn == 90 ? a : turn == 180 ? 1 - b : turn == 270 ? 1 - a : b;
}

// Whether `rows` (BGRA, w x h) is the quartered picture turned and mirrored so.
static int is_quartered(const uint8_t *rows, int w, int h, int pitch, int turn, int mirrored) {
  int side = turn == 90 || turn == 270;
  if (!rows || w != (side ? H : W) || h != (side ? W : H)) return 0;
  for (int r = 0; r < 2; r++)
    for (int c = 0; c < 2; c++) {
      double u = 0.25 + 0.5 * c, v = 0.25 + 0.5 * r;
      seen_at(turn, mirrored, &u, &v);
      const uint8_t *p = rows + (size_t)(v * h) * (size_t)pitch + 4 * (size_t)(u * w);
      for (int i = 0; i < 3; i++)
        if (abs((int)p[2 - i] - (int)quarters[r][c][i]) > 3) return 0;
    }
  return 1;
}

typedef struct {
  dispatch_semaphore_t done;
  int w, h, pitch;
  uint8_t *rows;
} grabbed;
static void on_grab(void *arg, const unsigned char *rows, int w, int h, int pitch, double ts) {
  (void)ts;
  grabbed *g = arg;
  g->w = w, g->h = h, g->pitch = pitch;
  if (rows) {
    g->rows = malloc((size_t)pitch * (size_t)h);
    memcpy(g->rows, rows, (size_t)pitch * (size_t)h);
  }
  dispatch_semaphore_signal(g->done);
}
// What stream sid shows as an app's native code reads it (its rows the caller's).
static grabbed grab(int32_t sid) {
  grabbed g = {.done = dispatch_semaphore_create(0)};
  if (mb_stream_grab(sid, on_grab, &g)) {
    CHECK(dispatch_semaphore_wait(g.done, dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC)) == 0);
  }
  return g;
}

// Turns the main run loop until `is` holds, 3 s at most.
static int comes(int (^is)(void)) {
  for (int i = 0; i < 300; i++) {
    @autoreleasepool {
      if (is()) return 1;
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
    }
  }
  return is();
}

static AVSampleBufferDisplayLayer *video_in(CALayer *l) {
  AVSampleBufferDisplayLayer *found = nil;
  for (CALayer *k in l.sublayers)
    if ([k isKindOfClass:AVSampleBufferDisplayLayer.class]) {
      CHECK(!found);
      found = (AVSampleBufferDisplayLayer *)k;
    }
  return found;
}

// Picture `px` handed over, to be seen `in` ms from now, or at once.
enum { AT_ONCE = -1 };
static int64_t hand_for(int32_t sid, CVPixelBufferRef px, double ts, int turn, int mirrored, double in) {
  return mb_host_stream_pixels(sid, (int64_t)(intptr_t)px, ts, turn, mirrored, in == AT_ONCE ? -1 : CACurrentMediaTime() * 1000 + in);
}
static int64_t hand(int32_t sid, CVPixelBufferRef px, double ts, int turn, int mirrored) {
  return hand_for(sid, px, ts, turn, mirrored, AT_ONCE);
}
static int64_t size_of(int w, int h) { return (int64_t)w << 32 | h; }

// `px` as a JPEG's file.
static NSData *jpeg_of(CVPixelBufferRef px) {
  CGImageRef im = NULL;
  CHECK(VTCreateCGImageFromCVPixelBuffer(px, NULL, &im) == noErr);
  NSMutableData *file = [NSMutableData new];
  CGImageDestinationRef to = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)file, CFSTR("public.jpeg"), 1, NULL);
  CGImageDestinationAddImage(to, im, NULL);
  CHECK(CGImageDestinationFinalize(to));
  CFRelease(to);
  CGImageRelease(im);
  return file;
}

static void test_refused(void) {
  CVPixelBufferRef px = quartered(), plain = NULL;
  CVPixelBufferCreate(NULL, W, H, kCVPixelFormatType_32BGRA, NULL, &plain);
  // asked of no stream: the same answers, and nothing shown or kept of it
  CHECK(hand(0, px, 1, 0, 0) == size_of(W, H) && hand(0, px, 1, 90, 1) == size_of(H, W));
  CHECK(hand(0, NULL, 1, 0, 0) == 0 && hand(0, plain, 1, 0, 0) == 0 && hand(0, px, 1, 45, 0) == 0);
  CHECK(!stream_of(0) && CFGetRetainCount(px) == 1);
  int32_t sid = mb_host_stream_open();
  CHECK(hand(sid + 1, px, 1, 0, 0) == 0);
  CHECK(hand(sid, NULL, 1, 0, 0) == 0);
  CHECK(mb_host_stream_pixels(sid, (int64_t)(intptr_t)CFSTR("no picture"), 1, 0, 0, -1) == 0);
  CHECK(!CVPixelBufferGetIOSurface(plain) && hand(sid, plain, 1, 0, 0) == 0);
  const int none[] = {45, -90, 360, 1};
  for (int i = 0; i < 4; i++) CHECK(hand(sid, px, 1, none[i], 0) == 0);
  MBStream *s = stream_of(sid);
  CHECK(!s.displayed && !s.played && !s.lazy && s.displayedTs == 0);
  CHECK(hand(sid, px, 1, 0, 0) == size_of(W, H));
  CHECK(hand(sid, px, 2, 90, 0) == size_of(H, W));
  CHECK(hand(sid, px, 3, 180, 1) == size_of(W, H));
  CHECK(hand(sid, px, 4, 270, 0) == size_of(H, W));
  CHECK(s.displayedTs == 4 && s.displayed == px);
  mb_host_stream_close(sid);
  CHECK(hand(sid, px, 5, 0, 0) == 0);
  CVPixelBufferRelease(plain);
  CVPixelBufferRelease(px);
}

// What a layer shows alone is shown: a device is not needed for that.
static void test_layer_alone(void) {
  CVPixelBufferRef px = quartered();
  int32_t sid = mb_host_stream_open();
  CHECK(!test_device && mb_stream_external_pixels(sid, px, 1) == 0);
  CALayer *layer = [CALayer layer];
  mb_stream_attach_layer(sid, layer);
  CHECK(mb_stream_external_pixels(sid, px, 2) == 1);
  CHECK(layer.contents != nil && !video_in(layer));
  mb_host_stream_close(sid);
  CVPixelBufferRelease(px);
}

static void test_life(void) {
  CVPixelBufferRef px = quartered();
  int32_t sid = mb_host_stream_open();
  @autoreleasepool {
    CALayer *layer = [CALayer layer], *other = [CALayer layer];
    MBStream *s = stream_of(sid);
    // before there is a layer: shown as soon as there is
    CHECK(hand(sid, px, 1, 0, 0) != 0 && !s.video);
    mb_stream_attach_layer(sid, layer);
    AVSampleBufferDisplayLayer *v = video_in(layer);
    CHECK(v && v == s.video && s.videoFormat);
    // under the pointer, whichever came first
    s.pointerImage = (__bridge_transfer id)mb_stream_copy_image(sid);
    CHECK(s.pointerImage != nil);
    s.pointerW = s.pointerH = 8;
    mb_host_stream_pointer_at(sid, 0.5, 0.5, 1);
    CHECK(s.pointer.superlayer == layer && s.pointer.zPosition > v.zPosition);
    // the same layer for all that follow, and no frame of the app's asked for any
    frames_asked = 0;
    for (int i = 0; i < 5; i++) CHECK(hand(sid, px, 2 + i, 0, 0) != 0);
    CHECK(video_in(layer) == v && frames_asked == 0 && layer.contents == nil);
    // a plain frame after them: on the layer itself, the video layer gone
    CHECK(mb_stream_external_pixels(sid, px, 10) == 1);
    CHECK(!video_in(layer) && !s.video && !s.played && !s.videoFormat && layer.contents != nil);
    CHECK(s.pointer.superlayer == layer);
    // and back
    CHECK(hand(sid, px, 11, 0, 0) != 0);
    CHECK(video_in(layer) && layer.contents == nil && s.onLayer.count == 0);
    // its view closed, and another opened: the last picture there at once
    mb_stream_attach_layer(sid, nil);
    CHECK(!video_in(layer) && !s.video && s.played);
    mb_stream_attach_layer(sid, other);
    CHECK(video_in(other) && !video_in(layer));
    // moved from one to the other
    mb_stream_attach_layer(sid, layer);
    CHECK(video_in(layer) && !video_in(other));
    // closed while one still waits for its time
    CHECK(hand_for(sid, px, 12, 0, 0, 200) != 0 && s.videoAt > 0);
    mb_host_stream_close(sid);
    CHECK(!video_in(layer) && !s.video && !s.played && !s.displayed && !s.videoFormat);
  }
  // nothing that showed it holds it any more
  CHECK(comes(^{ return CFGetRetainCount(px) == 1; }));
  CVPixelBufferRelease(px);
}

// However fast they come, each at once or `in` ms after it, and shown or not (no window here), only the last few are
// kept.
static void test_no_pile(double in) {
  int32_t sid = mb_host_stream_open();
  CALayer *layer = [CALayer layer];
  mb_stream_attach_layer(sid, layer);
  NSDictionary *a = @{(id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange),
                      (id)kCVPixelBufferWidthKey : @(W), (id)kCVPixelBufferHeightKey : @(H),
                      (id)kCVPixelBufferIOSurfacePropertiesKey : @{}, (id)kCVPixelBufferMetalCompatibilityKey : @YES};
  CVPixelBufferPoolRef pool = NULL;
  CVPixelBufferPoolCreate(NULL, NULL, (__bridge CFDictionaryRef)a, &pool);
  NSDictionary *most = @{(id)kCVPixelBufferPoolAllocationThresholdKey : @16};
  int handed = 0;
  for (int i = 0; pool && i < 200; i++) {
    @autoreleasepool {
      __block CVPixelBufferRef px = NULL;
      CHECK(comes(^{
        return (int)(CVPixelBufferPoolCreatePixelBufferWithAuxAttributes(NULL, pool, (__bridge CFDictionaryRef)most, &px) == kCVReturnSuccess);
      }));
      if (!px) break;
      handed += hand_for(sid, px, i, 0, 0, in) == size_of(W, H);
      CVPixelBufferRelease(px);
    }
  }
  CHECK(handed == 200);
  mb_host_stream_close(sid);
  CVPixelBufferPoolRelease(pool);
}

// From SDR to PQ, to HLG and back: one layer all along, and each picture described to it as it is.
static void test_formats(void) {
  const CFStringRef curves[4] = {kCVImageBufferTransferFunction_ITU_R_709_2, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ,
                                 kCVImageBufferTransferFunction_ITU_R_2100_HLG, kCVImageBufferTransferFunction_ITU_R_709_2};
  int32_t sid = mb_host_stream_open();
  CALayer *layer = [CALayer layer];
  mb_stream_attach_layer(sid, layer);
  MBStream *s = stream_of(sid);
  AVSampleBufferDisplayLayer *v = nil;
  for (int i = 0; i < 4; i++) {
    CVPixelBufferRef px = hdr_grey(203);
    if (i % 3 == 0) label(px, kCVImageBufferColorPrimaries_ITU_R_709_2, curves[i], kCVImageBufferYCbCrMatrix_ITU_R_709_2);
    else label(px, kCVImageBufferColorPrimaries_ITU_R_2020, curves[i], kCVImageBufferYCbCrMatrix_ITU_R_2020);
    CMVideoFormatDescriptionRef was = NULL;
    for (int k = 0; k < 2; k++) {
      CHECK(hand(sid, px, 2 * i + k, 0, 0) == size_of(W, H));
      CFTypeRef t = s.videoFormat ? CMFormatDescriptionGetExtension(s.videoFormat, kCMFormatDescriptionExtension_TransferFunction) : NULL;
      CHECK(t && CFEqual(t, curves[i]));
      CHECK(k == 0 || s.videoFormat == was);  // (made once for all that are alike)
      was = s.videoFormat;
    }
    if (!v) v = s.video;
    CHECK(v && video_in(layer) == v);
    CVPixelBufferRelease(px);
  }
  mb_host_stream_close(sid);
}

// The video layer's corners where a turned picture's are seen, `w` x `h` on `layer`, which counts `down` or up.
static void check_corners(CALayer *layer, int down, double w, double h, int turn, int mirrored) {
  AVSampleBufferDisplayLayer *v = video_in(layer);
  CHECK(v != nil);
  if (!v) return;
  CGSize own = v.bounds.size;
  for (int c = 0; c < 4; c++) {
    double u = c % 2, t = c / 2;
    CGPoint at = [v convertPoint:CGPointMake(u * own.width, (down ? t : 1 - t) * own.height) toLayer:layer];
    seen_at(turn, mirrored, &u, &t);
    CHECK(fabs(at.x - u * w) < 0.01 && fabs((down ? at.y : h - at.y) - t * h) < 0.01);
  }
}

// The same of what it looks like till `till` (s), and nothing else.
static void check_looks(CALayer *layer, int down, double w, double h, int turn, int mirrored, double till) {
  AVSampleBufferDisplayLayer *v = video_in(layer);
  CABasicAnimation *a = (CABasicAnimation *)[v animationForKey:@"invar.look"];
  CHECK(v.animationKeys.count == 1 && [a.keyPath isEqual:@"transform"] && [a.fromValue isEqual:a.toValue]);
  CHECK(a.beginTime < CACurrentMediaTime() && fabs(a.beginTime + a.duration - till) < 1e-6);
  if (!a) return;
  CATransform3D is = v.transform;
  v.transform = [a.toValue CATransform3DValue];
  check_corners(layer, down, w, h, turn, mirrored);
  v.transform = is;
}

// On layers that count up (a Mac's own) and down: turned with the picture that is, and when it is placed anew.
static void test_turned_layer(void) {
  CVPixelBufferRef px = quartered();
  for (int down = 0; down < 2; down++) {
    int32_t sid = mb_host_stream_open();
    CALayer *layer = [CALayer layer];
    layer.geometryFlipped = down != 0;
    mb_stream_attach_layer(sid, layer);
    double w = 300, h = 200;
    mb_stream_layout(sid, w, h);
    for (int k = 0; k < 8; k++) {
      int turn = k % 4 * 90, mirrored = k / 4;
      CHECK(hand(sid, px, k, turn, mirrored) != 0);
      check_corners(layer, down, w, h, turn, mirrored);
      CGSize own = video_in(layer).bounds.size;
      CHECK(turn % 180 == 0 ? own.width == w && own.height == h : own.width == h && own.height == w);
      w += 7, h -= 5;
      mb_stream_layout(sid, w, h);
      check_corners(layer, down, w, h, turn, mirrored);
      CHECK(!video_in(layer).animationKeys.count);
    }
    mb_host_stream_close(sid);
  }
  CVPixelBufferRelease(px);
}

// From each way a picture lies to each other: till its window is seen with the second the first is, over the whole of the
// layer, which the app may have placed anew for the second already. One that is shown at once ends that, and so does the
// time.
static void test_turned_till(void) {
  CVPixelBufferRef px = quartered();
  for (int k = 0; k < 2 * 8 * 8; k++) {
    int down = k / 64, was = k / 8 % 8, is = k % 8;
    int32_t sid = mb_host_stream_open();
    CALayer *layer = [CALayer layer];
    layer.geometryFlipped = down != 0;
    test_clock = 1000;
    mb_stream_attach_layer(sid, layer);
    mb_stream_layout(sid, 300, 200);
    CHECK(hand(sid, px, 1, was % 4 * 90, was / 4) != 0);
    CHECK(hand_for(sid, px, 2, is % 4 * 90, is / 4, 25) != 0);
    CHECK(is == was ? held_wid == 0 : held_wid == sid + 20 && held_at == 1000.025);
    held_wid = 0;
    for (int placed = 0; placed < 2; placed++) {
      double w = placed ? 160 : 300, h = placed ? 280 : 200;
      if (placed) mb_stream_layout(sid, w, h);
      check_corners(layer, down, w, h, is % 4 * 90, is / 4);
      if (is == was) CHECK(!video_in(layer).animationKeys.count);
      else check_looks(layer, down, w, h, was % 4 * 90, was / 4, 1000.041);
    }
    // (the next one, which lies as this one does, changes nothing of it)
    test_clock = 1000.016;
    CHECK(hand_for(sid, px, 3, is % 4 * 90, is / 4, 25) != 0 && held_wid == 0);
    CHECK(!video_in(layer).animationKeys.count == (is == was));
    test_clock = 1000.045;
    if (k % 2) mb_stream_layout(sid, 170, 280);
    else CHECK(hand(sid, px, 4, (is + 1) % 4 * 90, is / 4) != 0);
    CHECK(!video_in(layer).animationKeys.count);
    mb_host_stream_close(sid);
  }
  // on a layer that has no size yet
  int32_t sid = mb_host_stream_open();
  CALayer *layer = [CALayer layer];
  mb_stream_attach_layer(sid, layer);
  CHECK(hand(sid, px, 1, 0, 0) != 0 && hand_for(sid, px, 2, 90, 0, 25) != 0);
  CATransform3D look = [((CABasicAnimation *)[video_in(layer) animationForKey:@"invar.look"]).toValue CATransform3DValue];
  CHECK(look.m44 == 1 && isfinite(look.m11) && isfinite(look.m12) && isfinite(look.m21) && isfinite(look.m22));
  mb_host_stream_close(sid);
  test_clock = 0;
  CVPixelBufferRelease(px);
}

// The canvas's picture, an app's native code's and the window's: each turned as the layer turns it.
static void test_turned_picture(void) {
  CVPixelBufferRef px = quartered();
  int32_t sid = mb_host_stream_open();
  for (int k = 0; k < 8; k++) {
    int turn = k % 4 * 90, mirrored = k / 4, side = turn % 180 != 0;
    CHECK(hand(sid, px, k, turn, mirrored) != 0);
    id<MTLTexture> t = mb_stream_texture(sid);
    CHECK(t && (int)t.width == (side ? H : W) && (int)t.height == (side ? W : H));
    CHECK(t == mb_stream_texture(sid));  // (made once)
    grabbed g = grab(sid);
    CHECK(is_quartered(g.rows, g.w, g.h, g.pitch, turn, mirrored));
    free(g.rows);
    if (t) {
      uint8_t *rows = calloc((size_t)t.height, (size_t)t.width * 4);
      [t getBytes:rows bytesPerRow:t.width * 4 fromRegion:MTLRegionMake2D(0, 0, t.width, t.height) mipmapLevel:0];
      CHECK(is_quartered(rows, (int)t.width, (int)t.height, (int)t.width * 4, turn, mirrored));
      free(rows);
    }
    CGImageRef im = mb_stream_copy_image(sid);
    CHECK(im != NULL);
    if (im) {
      int w = (int)CGImageGetWidth(im), h = (int)CGImageGetHeight(im);
      uint8_t *rows = calloc((size_t)h, (size_t)w * 4);
      CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
      CGContextRef c = CGBitmapContextCreate(rows, (size_t)w, (size_t)h, 8, (size_t)w * 4, cs,
                                             (CGBitmapInfo)kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
      CGContextDrawImage(c, CGRectMake(0, 0, w, h), im);
      CHECK(is_quartered(rows, w, h, w * 4, turn, mirrored));
      CGContextRelease(c);
      CGColorSpaceRelease(cs);
      CGImageRelease(im);
      free(rows);
    }
  }
  mb_host_stream_close(sid);
  CHECK(mb_stream_copy_image(sid) == NULL);
  CVPixelBufferRelease(px);
}

// HDR where the canvas draws it: as bright as the video layer makes it on a screen with no room above white (measured
// there: 0, 119, 182, 214, 255 of 255), at least where Core Image has a filter for it.
static void test_hdr(void) {
  static const double nits[5] = {0, 58, 203, 400, 1000};
  static const int layers[5] = {0, 119, 182, 214, 255};
  int off = 90;
  if (@available(macOS 15.0, *)) off = 18;
  int32_t sid = mb_host_stream_open();
  int last = -1;
  for (int i = 0; i < 5; i++) {
    CVPixelBufferRef px = hdr_grey(nits[i]);
    CHECK(hand(sid, px, i, 0, 0) == size_of(W, H));
    grabbed g = grab(sid);
    CHECK(g.rows != NULL);
    if (g.rows) {
      const uint8_t *p = g.rows + (H / 2) * g.pitch + 4 * (W / 2);
      if (abs(p[1] - layers[i]) > off || p[1] <= last || abs(p[0] - p[1]) > 2 || abs(p[2] - p[1]) > 2) {
        fprintf(stderr, "%g cd/m2: %d %d %d, not %d\n", nits[i], p[2], p[1], p[0], layers[i]);
        failed = 1;
      }
      last = p[1];
    }
    free(g.rows);
    CVPixelBufferRelease(px);
  }
  mb_host_stream_close(sid);
}

// A video layer and its renderer in one that writes down what it is told: `now` a picture shown at once, `+N` one to be
// shown N ms from now, `flush` those that wait let go of, `gone` the one it shows too.
@interface TestVideo : CALayer
@property(copy) AVLayerVideoGravity videoGravity;
@property AVQueuedSampleBufferRenderingStatus status;
@property BOOL requiresFlushToResumeDecoding;
@property NSMutableString *did;
@end
@implementation TestVideo
- (id)sampleBufferRenderer { return self; }
- (void)flush {
  [self.did appendString:@"flush "];
  self.status = AVQueuedSampleBufferRenderingStatusUnknown;
  self.requiresFlushToResumeDecoding = NO;
}
- (void)flushWithRemovalOfDisplayedImage:(BOOL)removed completionHandler:(void (^)(void))done {
  (void)done;
  [self.did appendString:removed ? @"gone " : @"flush "];
}
- (void)enqueueSampleBuffer:(CMSampleBufferRef)sample {
  CFArrayRef all = CMSampleBufferGetSampleAttachmentsArray(sample, false);
  BOOL now = all && CFDictionaryGetValue(CFArrayGetValueAtIndex(all, 0), kCMSampleAttachmentKey_DisplayImmediately) == kCFBooleanTrue;
  double in = (CMTimeGetSeconds(CMSampleBufferGetPresentationTimeStamp(sample)) - CACurrentMediaTime()) * 1000;
  [self.did appendString:now ? @"now " : [NSString stringWithFormat:@"%+.1f ", in]];
}
@end

// What a new video layer is while `tape` is there: one that writes there.
static NSMutableString *tape;
static id made_layer(id self, SEL _cmd) {
  (void)_cmd;
  if (!tape) return [[self alloc] init];
  TestVideo *v = [TestVideo new];
  v.did = tape;
  return v;
}

// A renderer that failed, or was stopped, is flushed before it is handed the next picture, and only then.
static void test_flushed(void) {
  CVPixelBufferRef px = quartered();
  int32_t sid = mb_host_stream_open();
  CMSampleBufferRef sample = video_sample(stream_of(sid), px, 0);
  CHECK(sample != NULL);
  TestVideo *r = [TestVideo new];
  r.did = [NSMutableString new];
  AVSampleBufferDisplayLayer *l = (AVSampleBufferDisplayLayer *)(id)r;
  video_feed(l, sample, NO);
  r.status = AVQueuedSampleBufferRenderingStatusFailed;
  video_feed(l, sample, NO);
  r.requiresFlushToResumeDecoding = YES;
  video_feed(l, sample, NO);
  video_feed(l, sample, NO);
  CHECK([r.did isEqualToString:@"now flush now flush now now "]);
  CFRelease(sample);
  mb_host_stream_close(sid);
  CVPixelBufferRelease(px);
}

// When each is shown: from the time it is handed over for, or at once where that is no time to wait for or the layer is
// made for it. For one that is turned another way or of another size the window is held (`held`, from when on, ms), and it is
// seen as long as that is, at once where it is not (`sized`); those after it are not seen before it. One that waits is never
// seen after one that came later. `by`: how far the clock is then, ms.
static void test_when_shown(void) {
  CVPixelBufferRef px = quartered(), other = NULL;
  CVPixelBufferCreate(NULL, H, H, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)shown_attrs(), &other);
  const struct {
    double in;
    int turn, mirrored, other;
    const char *did;
    double held;
    int sized;
    double by;
  } steps[] = {
      {25, 0, 0, 0, "now "},  // (the first on its layer)
      {25, 0, 0, 0, "+25.0 "},
      {41.7, 0, 0, 0, "+41.7 "},
      {41.7, 0, 0, 0, "+41.8 "},
      {30, 0, 0, 0, "flush +30.0 "},
      {29.5, 0, 0, 0, "+30.1 "},
      {AT_ONCE, 0, 0, 0, "flush now "},
      {AT_ONCE, 0, 0, 0, "now "},
      {0, 0, 0, 0, "now "},
      {-3, 0, 0, 0, "now "},
      {250, 0, 0, 0, "now "},
      {249, 0, 0, 0, "+249.0 "},
      {25, 90, 0, 0, "flush +41.0 ", 25},
      {25, 90, 0, 0, "+41.1 "},
      {AT_ONCE, 90, 0, 0, "+41.2 "},
      {42, 90, 0, 0, "+42.0 "},
      {42, 90, 1, 0, "+58.0 ", 42},
      {42, 90, 1, 1, "+74.0 ", 58},
      {42, 90, 1, 0, "flush now ", 74, 1},
      {75, 90, 1, 0, "+75.0 ", 0, 1},
      {25, 90, 1, 1, "flush +41.0 ", 25},
      {25, 90, 1, 1, "+25.0 ", 0, 0, 42},
      {25, 90, 1, 0, "+41.0 ", 25, 0, 42},
      {AT_ONCE, 90, 1, 1, "flush now ", 0, 0, 84},
      {251, 180, 1, 1, "now ", 0, 0, 84},
      {58, 270, 1, 1, "now ", 58, 1, 84},
      {58, 90, 1, 1, "+74.0 ", 58, 0, 84},
  };
  int32_t sid = mb_host_stream_open();
  CALayer *layer = [CALayer layer];
  test_clock = 1000;
  tape = [NSMutableString new];
  mb_stream_attach_layer(sid, layer);
#define DID(want)                                                                           \
  do {                                                                                      \
    if (![tape isEqualToString:@(want)]) {                                                  \
      fprintf(stderr, "%s:%d: failed: %s, not %s\n", __FILE__, __LINE__, tape.UTF8String, want); \
      failed = 1;                                                                           \
    }                                                                                       \
    [tape setString:@""];                                                                   \
  } while (0)
  for (int i = 0; i < (int)(sizeof steps / sizeof steps[0]); i++) {
    window_sized = steps[i].sized;
    test_clock = 1000 + steps[i].by / 1000;
    held_wid = 0;
    CHECK(hand_for(sid, steps[i].other ? other : px, i, steps[i].turn, steps[i].mirrored, steps[i].in) != 0);
    DID(steps[i].did);
    CHECK(steps[i].held > 0 ? held_wid == sid + 20 && fabs(held_at - test_clock - steps[i].held / 1000) < 1e-9 : held_wid == 0);
  }
  held_wid = window_sized = 0;
  // many for one time: each is seen within a millisecond of it
  MBStream *s = stream_of(sid);
  for (int i = 0; i < 800; i++) {
    CHECK(hand_for(sid, other, 100 + i, 90, 1, 210) != 0);
    double late = (s.videoAt - CACurrentMediaTime()) * 1000 - 210;
    CHECK(late > -0.001 && late < 1.001);
  }
  NSUInteger flushed = [tape componentsSeparatedByString:@"flush"].count - 1;
  CHECK(flushed > 0 && flushed <= 80);
  [tape setString:@""];
  // a layer that is there already said again, one gone, and a new one: what it shows last is there at once
  mb_stream_attach_layer(sid, layer);
  DID("flush now ");
  CHECK(held_wid == 0);
  CHECK(hand_for(sid, other, 19, 90, 1, 25) != 0);
  DID("+25.0 ");
  mb_stream_attach_layer(sid, nil);
  DID("gone ");
  CHECK(hand_for(sid, other, 20, 90, 1, 25) != 0);
  DID("");
  mb_stream_attach_layer(sid, [CALayer layer]);
  DID("now ");
  mb_host_stream_close(sid);
  tape = nil;
  test_clock = 0;
  CVPixelBufferRelease(other);
  CVPixelBufferRelease(px);
}

// A JPEG after pictures on the layer: the canvas's to draw, and the video layer keeps what it shows, for as long as the
// canvas still has the hole it is seen through. The picture after it is laid out on the same layer, and at once.
static void test_jpeg_between(void) {
  CVPixelBufferRef px = quartered();
  int32_t sid = mb_host_stream_open();
  @autoreleasepool {
    CALayer *layer = [CALayer layer];
    layer.geometryFlipped = YES;
    MBStream *s = stream_of(sid);
    tape = [NSMutableString new];
    mb_stream_attach_layer(sid, layer);
    mb_stream_layout(sid, 300, 200);
    CHECK(hand(sid, px, 1, 0, 0) == size_of(W, H) && hand_for(sid, px, 2, 0, 0, 100) == size_of(W, H));
    [tape setString:@""];
    CALayer *v = s.video;
    NSData *file = jpeg_of(px);
    jpeg(s, file, 3, s.pictures);
    mb_host_stream_show(sid, 3);
    CHECK(s.displayedTs == 3 && !s.played && !s.displayed);
    id<MTLTexture> t = mb_stream_texture(sid);
    CHECK(t && t.width == W && t.height == H);
    CHECK((CALayer *)s.video == v && v.superlayer == layer);
    DID("");
    CHECK(hand(sid, px, 4, 90, 0) == size_of(H, W) && (CALayer *)s.video == v);
    DID("flush now ");
    CHECK(v.bounds.size.width == 200 && v.bounds.size.height == 300);
    // one that is decoded and not shown yet: let go of with the next picture, and shown by nobody after it
    jpeg(s, file, 5, s.pictures);
    CHECK(s.decoded.count == 1);
    CHECK(hand(sid, px, 6, 90, 0) == size_of(H, W) && s.decoded.count == 0);
    mb_host_stream_show(sid, 5);
    CHECK(s.displayedTs == 6 && s.played && s.displayed == px);
    mb_host_stream_close(sid);
    CHECK(!s.video && !v.superlayer);
    tape = nil;
  }
  CHECK(comes(^{ return CFGetRetainCount(px) == 1; }));
  CVPixelBufferRelease(px);
}

// Bytes as the app hands them over, their length before them (the last ones made).
static moonbit_bytes_t bytes_of(NSData *d) {
  static uint32_t *made;
  made = realloc(made, 8 + d.length);
  made[0] = (uint32_t)d.length;
  memcpy(made + 2, d.bytes, d.length);
  return (moonbit_bytes_t)(made + 2);
}

// The oldest frame in the video decoder comes out of it as `px`.
static void comes_out(MBStream *s, CVPixelBufferRef px) {
  dispatch_sync(s.queue, ^{});
  CHECK(in_decoder.count > 0);
  if (in_decoder.count == 0) return;
  void *frame = in_decoder[0].pointerValue;
  [in_decoder removeObjectAtIndex:0];
  decoded((void *)(uintptr_t)((uint64_t)(uint32_t)s.sid << 32 | s.generation), frame, noErr, 0, px, kCMTimeInvalid, kCMTimeInvalid);
  dispatch_sync(s.queue, ^{});
}

// What the stream says, one after the other, taken.
static NSString *said(MBStream *s) {
  NSString *all = [s.events componentsJoinedByString:@", "];
  [s.events removeAllObjects];
  return all;
}

static NSMutableString *acks;
static int writes_ack(double route, double ts, uint32_t wait_us) {
  (void)wait_us;
  [acks appendFormat:@"%g of %g, ", ts, route];
  return 0;
}

// What a stream was handed before a picture and is decoded after it is let go of and said so, and never shown, whichever
// decoder has it and by whichever way it came. What it is handed after the picture is kept.
static void test_late(void) {
  CVPixelBufferRef px = quartered();
  int32_t sid = mb_host_stream_open();
  MBStream *s = stream_of(sid);
  const uint8_t key[] = {0, 0, 0, 1, 0x65};
  NSData *frame = [NSData dataWithBytes:key length:sizeof key], *file = jpeg_of(px);
  in_decoder = [NSMutableArray new];
  CMVideoFormatDescriptionRef format = NULL;
  CMVideoFormatDescriptionCreate(NULL, kCMVideoCodecType_H264, W, H, NULL, &format);
  s.format = format, s.lengthSize = sizeof key - 1, s.session = (VTDecompressionSessionRef)CFRetain(CFSTR("a decoder"));

  // as the picture comes one is in the decoder, and each decoder has more to do before it takes up the next
  mb_host_stream_frame(sid, bytes_of(frame), 1, 10);
  dispatch_sync(s.queue, ^{});
  dispatch_suspend(s.queue);
  dispatch_suspend(s.jpegQueue);
  mb_host_stream_frame_shown(sid, bytes_of(frame), 1, 11, 1);
  mb_host_stream_jpeg(sid, bytes_of(file), 20);
  CHECK(hand(sid, px, 30, 0, 0) == size_of(W, H));
  dispatch_resume(s.queue);
  comes_out(s, px);
  comes_out(s, px);
  dispatch_resume(s.jpegQueue);
  dispatch_sync(s.jpegQueue, ^{});
  NSString *of_them = said(s);
  CHECK([of_them isEqual:@"d 10, d 10, d 11, d 20"]);  // (the first counts as taken once two are inside)
  CHECK(s.decoded.count == 0 && s.displayedTs == 30);

  // after it: kept and said, whatever its time, till the next picture comes before they are shown
  mb_host_stream_frame(sid, bytes_of(frame), 1, 10);
  comes_out(s, px);
  mb_host_stream_frame_shown(sid, bytes_of(frame), 1, 11, 1);
  comes_out(s, px);
  mb_host_stream_jpeg(sid, bytes_of(file), 20);
  dispatch_sync(s.jpegQueue, ^{});
  CHECK(s.decoded.count == 3 && [[s.events componentsJoinedByString:@", "] isEqual:@"f 10 64 48, f 11 64 48, f 20 64 48"]);
  say(s, @"b");
  CHECK(hand(sid, px, 40, 0, 0) == size_of(W, H));
  of_them = said(s);
  CHECK([of_them isEqual:@"d 10, d 11, d 20, b"] && s.decoded.count == 0);

  // a route's, which its sender hears of: one waits for its refresh, one is in the decoder, and one comes after it
  enum { ROUTE = 7 };
  acks = [NSMutableString new];
  mb_stream_route_acks_wait(writes_ack);
  CHECK(mb_stream_route_take(ROUTE, 1, 0, 1, 0, NULL, 0) == 0);
  mb_host_stream_direct(sid, ROUTE, 1, 1);
  CHECK(mb_stream_route_take(ROUTE, 2, 1, 2, 52, key, sizeof key) == 1);
  MBStreamPaced *waits = [MBStreamPaced new];
  waits.route = ROUTE, waits.frame = [MBStreamFrame new];
  waits.frame.ts = 51, waits.frame.pixels = CVPixelBufferRetain(px);
  [s.pacedQueue addObject:waits];
  s.directAt = 50;
  CHECK(hand(sid, px, 60, 0, 0) == size_of(W, H));
  CHECK(s.pacedQueue.count == 0 && [acks isEqual:@"51 of 7, "]);
  CHECK(mb_stream_route_take(ROUTE, 2, 1, 3, 53, key, sizeof key) == 0);
  comes_out(s, px);
  CHECK(comes(^{ return (int)[acks isEqual:@"51 of 7, 52 of 7, "]; }));
  of_them = said(s);
  CHECK(of_them.length == 0 && s.decoded.count == 0 && s.displayedTs == 60);
  // routed again it shows what comes, and one of the app's own is shown though it is of an earlier time than the route's were
  mb_host_stream_direct(sid, ROUTE, 3, 1);
  CHECK(mb_stream_route_take(ROUTE, 2, 1, 4, 54, key, sizeof key) == 1);
  comes_out(s, px);
  CHECK(comes(^{ return (int)(s.displayedTs == 54); }) && s.directAt == 54);
  CHECK(hand(sid, px, 70, 0, 0) == size_of(W, H));
  mb_host_stream_jpeg(sid, bytes_of(file), 5);
  dispatch_sync(s.jpegQueue, ^{});
  mb_host_stream_show(sid, 5);
  CHECK(s.displayedTs == 5);

  mb_stream_route_acks_wait(NULL);
  dispatch_sync(s.queue, ^{
    CFRelease(s.session);
    s.session = NULL;
  });
  mb_host_stream_close(sid);
  CHECK(in_decoder.count == 0);
  CVPixelBufferRelease(px);
}

// All of them, before there was a device, and with none after them.
static void test_app_pictures(void) {
  class_replaceMethod(object_getClass(AVSampleBufferDisplayLayer.class), @selector(layer), (IMP)made_layer, "@@:");
  @autoreleasepool {
    test_layer_alone();
    test_device = MTLCreateSystemDefaultDevice();
    test_refused();
    test_flushed();
    test_when_shown();
    test_turned_layer();
    test_turned_till();
    test_no_pile(AT_ONCE);
    test_no_pile(12);
    test_formats();
    test_late();
    if (test_device) {
      test_life();
      test_jpeg_between();
      test_turned_picture();
      test_hdr();
    } else {
      printf("apple_stream_ack_test: what the canvas draws of an app's pictures skipped (no Metal device)\n");
    }
    test_device = nil;
  }
}
