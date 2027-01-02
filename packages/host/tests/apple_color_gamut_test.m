// Multi-window per-screen Display P3 gamut switching, sRGB-texture conversion under gamut_flags,
// and Display P3 ICC tagging on offscreen Metal snapshots:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_color_gamut_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_color_gamut_test && target/apple_color_gamut_test
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define MB_RENDER_TEST_HOOKS 1
#import "apple_render.m"
#import "apple_film.m"
#pragma clang diagnostic pop

moonbit_string_t moonbit_make_string(int32_t len, uint16_t fill) {
  (void)len;
  (void)fill;
  return NULL;
}

static id<MTLTexture> test_images[4];
id<MTLTexture> mb_image_texture(int iid) { return iid > 0 && iid < 4 ? test_images[iid] : nil; }
id<MTLTexture> mb_stream_texture(int sid) { (void)sid; return nil; }
int mb_views_take_moved(void) { return 0; }
int64_t mb_views_z(int32_t vid) { return vid > 0 ? (int64_t)vid : 0; }
int mb_views_frost(int n, const double *frosts) { (void)n, (void)frosts; return 0; }
int mb_views_count(void) { return 0; }
void mb_views_draw_under(CGContextRef ctx, double scale) { (void)ctx, (void)scale; }
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_flush_ahead(void) {}
void mb_host_gpu_failed(void) {}

static int failed;

#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed++;                                                       \
    }                                                                 \
  } while (0)

static id<MTLTexture> make_solid_tex(id<MTLDevice> d, int sz, uint8_t r, uint8_t g, uint8_t b, NSString *label) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:(NSUInteger)sz
                                                                               height:(NSUInteger)sz
                                                                            mipmapped:NO];
  td.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> t = [d newTextureWithDescriptor:td];
  if (t && label) t.label = label;
  uint8_t *px = (uint8_t *)malloc((size_t)sz * (size_t)sz * 4u);
  if (!t || !px) {
    free(px);
    return nil;
  }
  for (int i = 0; i < sz * sz; i++) {
    px[i * 4 + 0] = r;
    px[i * 4 + 1] = g;
    px[i * 4 + 2] = b;
    px[i * 4 + 3] = 255;
  }
  [t replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz)
       mipmapLevel:0
         withBytes:px
       bytesPerRow:(NSUInteger)sz * 4u];
  free(px);
  return t;
}

static void check_png_colorspace(const char *path, int expect_p3) {
  CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
  CHECK(url != NULL);
  CGImageSourceRef src = url ? CGImageSourceCreateWithURL(url, NULL) : NULL;
  CHECK(src != NULL);
  CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
  CHECK(img != NULL);
  if (img) {
    CGColorSpaceRef cs = CGImageGetColorSpace(img);
    CHECK(cs != NULL);
    if (cs) {
      CFStringRef name = CGColorSpaceGetName(cs);
      int is_p3 = (name && CFEqual(name, kCGColorSpaceDisplayP3)) ? 1 : 0;
      CHECK(is_p3 == expect_p3);
    }
    CGImageRelease(img);
  }
  if (src) CFRelease(src);
  if (url) CFRelease(url);
}

static int read_png_center_rgb(const char *path, int *out_r, int *out_g, int *out_b) {
  CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL, (const UInt8 *)path, strlen(path), false);
  CGImageSourceRef src = url ? CGImageSourceCreateWithURL(url, NULL) : NULL;
  CGImageRef img = src ? CGImageSourceCreateImageAtIndex(src, 0, NULL) : NULL;
  int ok = 0;
  if (img) {
    size_t w = CGImageGetWidth(img), h = CGImageGetHeight(img);
    uint8_t *buf = (uint8_t *)calloc(w * h, 4);
    CGColorSpaceRef cs = CGImageGetColorSpace(img);
    CGContextRef ctx = (buf && cs)
        ? CGBitmapContextCreate(buf, w, h, 8, w * 4, cs,
                                kCGImageAlphaPremultipliedLast | kCGBitmapByteOrder32Big)
        : NULL;
    if (ctx) {
      CGContextSetBlendMode(ctx, kCGBlendModeCopy);
      CGContextDrawImage(ctx, CGRectMake(0, 0, (CGFloat)w, (CGFloat)h), img);
      size_t off = ((h / 2) * w + (w / 2)) * 4;
      *out_r = buf[off + 0];
      *out_g = buf[off + 1];
      *out_b = buf[off + 2];
      ok = 1;
      CGContextRelease(ctx);
    }
    free(buf);
    CGImageRelease(img);
  }
  if (src) CFRelease(src);
  if (url) CFRelease(url);
  return ok;
}

static int read_mp4_frame_rgb(const char *path, int frame_idx, int *out_r, int *out_g, int *out_b) {
  NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path]];
  AVURLAsset *asset = [AVURLAsset URLAssetWithURL:url options:nil];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
  NSArray<AVAssetTrack *> *tracks = [asset tracksWithMediaType:AVMediaTypeVideo];
#pragma clang diagnostic pop
  if (tracks.count == 0) return 0;
  NSError *err = nil;
  AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:&err];
  if (!reader) return 0;
  NSDictionary *outSettings = @{
    (id)kCVPixelBufferPixelFormatTypeKey : @(kCVPixelFormatType_32BGRA),
  };
  AVAssetReaderTrackOutput *out = [AVAssetReaderTrackOutput assetReaderTrackOutputWithTrack:tracks[0]
                                                                             outputSettings:outSettings];
  out.alwaysCopiesSampleData = NO;
  if (![reader canAddOutput:out]) return 0;
  [reader addOutput:out];
  if (![reader startReading]) return 0;
  int idx = 0;
  int ok = 0;
  CMSampleBufferRef sb = NULL;
  while ((sb = [out copyNextSampleBuffer]) != NULL) {
    if (idx == frame_idx) {
      CVImageBufferRef img = CMSampleBufferGetImageBuffer(sb);
      if (img) {
        CVPixelBufferLockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        const uint8_t *base = (const uint8_t *)CVPixelBufferGetBaseAddress(img);
        size_t bpr = CVPixelBufferGetBytesPerRow(img);
        size_t w = CVPixelBufferGetWidth(img);
        size_t h = CVPixelBufferGetHeight(img);
        size_t off = (h / 2) * bpr + (w / 2) * 4;
        *out_b = base[off + 0];
        *out_g = base[off + 1];
        *out_r = base[off + 2];
        CVPixelBufferUnlockBaseAddress(img, kCVPixelBufferLock_ReadOnly);
        ok = 1;
      }
      CFRelease(sb);
      break;
    }
    CFRelease(sb);
    idx++;
  }
  [reader cancelReading];
  return ok;
}

static int layer_is_p3(CAMetalLayer *l) {
  CGColorSpaceRef cs = l.colorspace;
  if (!cs) return 0;
  CFStringRef name = CGColorSpaceGetName(cs);
  return (name && CFEqual(name, kCGColorSpaceDisplayP3)) ? 1 : 0;
}

int main(void) {
  @autoreleasepool {
    CHECK(mb_render_init_offscreen(64.0, 64.0, 1.0) == 1);
    id<MTLDevice> d = mb_render_device();
    CHECK(d != nil);

    // 0. [P0-1] Pre-window / sRGB-only-window opt-in must succeed (return 1) and auto-activate when a window moves to P3.
    CHECK(mb_host_set_color_gamut(1) == 1);
    CAMetalLayer *l_pre = [CAMetalLayer layer];
    mb_render_use(2);
    mb_render_init(l_pre);
    mb_render_set_window_screen_p3(2, 0);
    CHECK(mb_host_surface_gamut() == 0);
    CHECK(!layer_is_p3(l_pre));
    mb_render_set_window_screen_p3(2, 1);
    CHECK(mb_host_surface_gamut() == 1);
    CHECK(layer_is_p3(l_pre));
    CHECK(mb_host_set_color_gamut(0) == 1);
    CHECK(mb_host_surface_gamut() == 0);
    CHECK(!layer_is_p3(l_pre));
    mb_render_forget(2);

    // 1. Default OFF: two windows (win 0 on P3 display, win 1 on sRGB display) keep untouched default colorspace.
    CAMetalLayer *l_ref = [CAMetalLayer layer];
    l_ref.device = d;
    l_ref.pixelFormat = MTLPixelFormatBGRA8Unorm;
    CAMetalLayer *l0 = [CAMetalLayer layer];
    CAMetalLayer *l1 = [CAMetalLayer layer];
    mb_render_use(0);
    mb_render_init(l0);
    mb_render_set_window_screen_p3(0, 1);
    mb_render_use(1);
    mb_render_init(l1);
    mb_render_set_window_screen_p3(1, 0);

    mb_render_use(0);
    CHECK(mb_host_surface_gamut() == 0);
    CHECK(l0.colorspace == l_ref.colorspace && !layer_is_p3(l0));
    mb_render_use(1);
    CHECK(mb_host_surface_gamut() == 0);
    CHECK(l1.colorspace == l_ref.colorspace && !layer_is_p3(l1));

    // 2. Opt in to Display P3: window 0 (P3 screen) becomes Display P3, window 1 (sRGB screen) stays sRGB.
    CHECK(mb_host_set_color_gamut(1) == 1);
    mb_render_use(0);
    CHECK(mb_host_surface_gamut() == 1);
    CHECK(layer_is_p3(l0));
    mb_render_use(1);
    CHECK(mb_host_surface_gamut() == 0);
    CHECK(!layer_is_p3(l1));

    // 3. Move window 1 onto a P3 screen and window 0 onto an sRGB screen (must report changed == 1; repeat == 0).
    CHECK(mb_render_set_window_screen_p3(1, 1) == 1);
    CHECK(mb_render_set_window_screen_p3(1, 1) == 0);
    CHECK(mb_render_set_window_screen_p3(0, 0) == 1);
    CHECK(mb_render_set_window_screen_p3(0, 0) == 0);
    mb_render_use(1);
    CHECK(mb_host_surface_gamut() == 1);
    CHECK(layer_is_p3(l1));
    mb_render_use(0);
    CHECK(mb_host_surface_gamut() == 0);
    CHECK(!layer_is_p3(l0));

    // 4. Opt back out to sRGB: both windows revert to non-P3 colorspace and surface_gamut() == 0.
    CHECK(mb_host_set_color_gamut(0) == 1);
    mb_render_use(0);
    CHECK(mb_host_surface_gamut() == 0);
    CHECK(!layer_is_p3(l0));
    mb_render_use(1);
    CHECK(mb_host_surface_gamut() == 0);
    CHECK(!layer_is_p3(l1));

    // 5. External texture gamut handling across all 4 (tex_gamut, surface_gamut) pairs + offscreen blur layer zero double-convert.
    mb_render_use(0);
    mb_render_set_size(32.0, 32.0, 1.0);
    test_images[1] = make_solid_tex(d, 16, 255, 0, 0, nil);           // legacy sRGB red
    test_images[2] = make_solid_tex(d, 16, 255, 0, 0, @"invar.p3");   // pure Display P3 red
    test_images[3] = make_solid_tex(d, 16, 234, 51, 35, @"invar.p3"); // sRGB red decoded into Display P3
    CHECK(test_images[1] != nil && test_images[2] != nil && test_images[3] != nil);
    float inst[MB_INST];
    memset(inst, 0, sizeof(inst));
    inst[0] = 0.0f;
    inst[1] = 0.0f;
    inst[2] = 32.0f;
    inst[3] = 32.0f;
    inst[5] = 4.0f;   // kind 4: picture
    inst[8] = 1.0f;
    inst[9] = 1.0f;
    inst[10] = 1.0f;
    inst[11] = 1.0f;
    inst[12] = 0.0f;
    inst[13] = 0.0f;
    inst[14] = 1.0f;
    inst[15] = 1.0f;
    inst[16] = 0.0f;
    inst[17] = 0.0f;
    inst[18] = 1.0e9f;
    inst[19] = 1.0e9f;
    inst[20] = 1.0f;  // test_images[1]

    int w = 0, h = 0;
    size_t mid = ((size_t)16 * 32u + 16u) * 4u;
    // (A) sRGB texture on sRGB surface -> unchanged (255, 0, 0)
    mb_render_set_offscreen_gamut(0);
    uint8_t *px_srgb = mb_render_read_snapshot_inst(inst, 1, 0.0, 0.0, 0.0, 0, &w, &h);
    CHECK(px_srgb != NULL && w == 32 && h == 32);
    if (px_srgb) {
      CHECK(px_srgb[mid + 2] == 255 && px_srgb[mid + 1] == 0 && px_srgb[mid + 0] == 0);
    }

    // (B) Legacy sRGB texture on Display P3 surface -> bit 2 converts sRGB -> P3 (~234, 51, 35)
    mb_render_set_offscreen_gamut(1);
    uint8_t *px_p3 = mb_render_read_snapshot_inst(inst, 1, 0.0, 0.0, 0.0, 0, &w, &h);
    CHECK(px_p3 != NULL && w == 32 && h == 32);
    if (px_p3) {
      int r = px_p3[mid + 2], g = px_p3[mid + 1], b = px_p3[mid + 0];
      CHECK(abs(r - 234) <= 2 && abs(g - 51) <= 2 && abs(b - 35) <= 2);
    }

    // (C) Display P3 texture on Display P3 surface -> zero conversion, pure P3 red stays (255, 0, 0)!
    inst[20] = 2.0f;
    mb_render_set_offscreen_gamut(1);
    uint8_t *px_p3_native = mb_render_read_snapshot_inst(inst, 1, 0.0, 0.0, 0.0, 0, &w, &h);
    CHECK(px_p3_native != NULL);
    if (px_p3_native) {
      CHECK(px_p3_native[mid + 2] == 255 && px_p3_native[mid + 1] == 0 && px_p3_native[mid + 0] == 0);
      free(px_p3_native);
    }

    // (D) Display P3 texture (holding sRGB red in P3) on sRGB surface (mixed-screen multi-window) -> bit 1 converts P3 -> sRGB (~255, 0, 0)!
    inst[20] = 3.0f;
    mb_render_set_offscreen_gamut(0);
    uint8_t *px_p3_on_srgb = mb_render_read_snapshot_inst(inst, 1, 0.0, 0.0, 0.0, 0, &w, &h);
    CHECK(px_p3_on_srgb != NULL);
    if (px_p3_on_srgb) {
      int r = px_p3_on_srgb[mid + 2], g = px_p3_on_srgb[mid + 1], b = px_p3_on_srgb[mid + 0];
      CHECK(abs(r - 255) <= 2 && abs(g - 0) <= 2 && abs(b - 0) <= 2);
      free(px_p3_on_srgb);
    }

    // (E) Offscreen effect_layer (kind 14 -> rect -> kind 15) on Display P3 surface must NOT double-convert bl_tex!
    float el_inst[3 * MB_INST];
    memset(el_inst, 0, sizeof(el_inst));
    // Instance 0: kind 14 (begin effect_layer, sigma = -1 passthrough)
    el_inst[0] = 0.0f; el_inst[1] = 0.0f; el_inst[2] = 32.0f; el_inst[3] = 32.0f;
    el_inst[5] = 14.0f; el_inst[7] = -1.0f;
    el_inst[16] = 0.0f; el_inst[17] = 0.0f; el_inst[18] = 1.0e9f; el_inst[19] = 1.0e9f;
    // Instance 1: kind 0 solid pure P3 red rect inside effect_layer
    float *r1 = el_inst + MB_INST;
    r1[0] = 0.0f; r1[1] = 0.0f; r1[2] = 32.0f; r1[3] = 32.0f;
    r1[5] = 0.0f; r1[8] = 1.0f; r1[9] = 0.0f; r1[10] = 0.0f; r1[11] = 1.0f;
    r1[16] = 0.0f; r1[17] = 0.0f; r1[18] = 1.0e9f; r1[19] = 1.0e9f;
    // Instance 2: kind 15 (end effect_layer)
    float *r2 = el_inst + 2 * MB_INST;
    r2[0] = 0.0f; r2[1] = 0.0f; r2[2] = 32.0f; r2[3] = 32.0f;
    r2[5] = 15.0f; r2[11] = 1.0f;
    r2[16] = 0.0f; r2[17] = 0.0f; r2[18] = 1.0e9f; r2[19] = 1.0e9f;
    mb_render_set_offscreen_gamut(1);
    uint8_t *px_el = mb_render_read_snapshot_inst(el_inst, 3, 0.0, 0.0, 0.0, 0, &w, &h);
    CHECK(px_el != NULL);
    if (px_el) {
      CHECK(px_el[mid + 2] == 255 && px_el[mid + 1] == 0 && px_el[mid + 0] == 0);
      free(px_el);
    }

    // 6. Snapshot PNG carries Display P3 ICC profile when gamut ON and sRGB when OFF.
    char tmp_p3[] = "/tmp/invar_p3_test_XXXXXX.png";
    char tmp_srgb[] = "/tmp/invar_srgb_test_XXXXXX.png";
    int fd_p3 = mkstemps(tmp_p3, 4);
    int fd_srgb = mkstemps(tmp_srgb, 4);
    CHECK(fd_p3 >= 0 && fd_srgb >= 0);
    if (fd_p3 >= 0) close(fd_p3);
    if (fd_srgb >= 0) close(fd_srgb);

    mb_render_set_offscreen_gamut(1);
    CHECK(mb_render_snapshot_px(px_p3, w, h, tmp_p3) == 1);  // takes ownership & frees px_p3
    px_p3 = NULL;
    check_png_colorspace(tmp_p3, 1);

    mb_render_set_offscreen_gamut(0);
    CHECK(mb_render_snapshot_px(px_srgb, w, h, tmp_srgb) == 1);  // takes ownership & frees px_srgb
    px_srgb = NULL;
    check_png_colorspace(tmp_srgb, 0);

    // 7. [P1] Tri-state offscreen_gamut_mode: while live window 0 is actively Display P3,
    //    mb_render_set_offscreen_gamut(0) MUST force sRGB readback + non-P3 PNG (never leak live P3),
    //    and mb_render_set_offscreen_gamut(-1) restores live window P3.
    mb_render_set_offscreen_gamut(-1);
    mb_render_use(0);
    mb_render_set_window_screen_p3(0, 1);
    CHECK(mb_host_set_color_gamut(1) == 1);
    CHECK(mb_host_surface_gamut() == 1);
    CHECK(mb_render_color_gamut_requested() == 1);

    mb_render_set_offscreen_gamut(0);
    CHECK(mb_host_surface_gamut() == 0);
    CHECK(mb_render_color_gamut_requested() == 0);
    inst[20] = 1.0f;  // sRGB red texture must stay (255, 0, 0) in forced-sRGB offscreen, NOT ~(234,51,35)
    uint8_t *px_forced_srgb = mb_render_read_snapshot_inst(inst, 1, 0.0, 0.0, 0.0, 0, &w, &h);
    CHECK(px_forced_srgb != NULL);
    if (px_forced_srgb) {
      CHECK(px_forced_srgb[mid + 2] == 255 && px_forced_srgb[mid + 1] == 0 && px_forced_srgb[mid + 0] == 0);
      CHECK(mb_render_snapshot_px(px_forced_srgb, w, h, tmp_srgb) == 1);  // takes ownership & frees px_forced_srgb
      px_forced_srgb = NULL;
      check_png_colorspace(tmp_srgb, 0);
    }

    mb_render_set_offscreen_gamut(-1);
    CHECK(mb_host_surface_gamut() == 1);
    CHECK(mb_render_color_gamut_requested() == 1);
    CHECK(mb_host_set_color_gamut(0) == 1);
    CHECK(mb_host_surface_gamut() == 0);

    // 8. Persistent offscreen layers (> MB_LAYER_TEX) unified tri-state gamut model:
    //    - P3 layer on P3 surface: zero conversion (pure P3 red stays (255,0,0));
    //    - P3 layer on sRGB surface: converts P3 -> sRGB (sRGB-red-in-P3 (234,51,35) -> ~(255,0,0));
    //    - sRGB layer on P3 surface: converts sRGB -> P3 ((255,0,0) -> ~(234,51,35));
    //    - Reusing the same layer slot with custom shader clears label to nil -> passthrough (no conversion).
    {
      float rect[MB_INST];
      memset(rect, 0, sizeof(rect));
      rect[0] = 0.0f; rect[1] = 0.0f; rect[2] = 32.0f; rect[3] = 32.0f;
      rect[5] = 0.0f; rect[11] = 1.0f;
      rect[16] = 0.0f; rect[17] = 0.0f; rect[18] = 1.0e9f; rect[19] = 1.0e9f;

      // (a) Pure P3 red rendered into layer 7 while in P3 gamut
      rect[8] = 1.0f; rect[9] = 0.0f; rect[10] = 0.0f;
      mb_render_set_offscreen_gamut(1);
      CHECK(mb_host_layer_render(7, 32, 32, 1.0, rect, 1) == 1);
      inst[20] = (float)(MB_LAYER_TEX + 7);
      uint8_t *px_lp3_on_p3 = mb_render_read_snapshot_inst(inst, 1, 0.0, 0.0, 0.0, 0, &w, &h);
      CHECK(px_lp3_on_p3 != NULL);
      if (px_lp3_on_p3) {
        CHECK(px_lp3_on_p3[mid + 2] == 255 && px_lp3_on_p3[mid + 1] == 0 && px_lp3_on_p3[mid + 0] == 0);
        free(px_lp3_on_p3);
      }

      // (b) P3 layer holding sRGB-red-in-P3 (~234,51,35) in layer 8 -> drawn on sRGB surface converts P3->sRGB (~255,0,0)
      rect[8] = 234.0f / 255.0f; rect[9] = 51.0f / 255.0f; rect[10] = 35.0f / 255.0f;
      mb_render_set_offscreen_gamut(1);
      CHECK(mb_host_layer_render(8, 32, 32, 1.0, rect, 1) == 1);
      inst[20] = (float)(MB_LAYER_TEX + 8);
      mb_render_set_offscreen_gamut(0);
      uint8_t *px_lp3_on_srgb = mb_render_read_snapshot_inst(inst, 1, 0.0, 0.0, 0.0, 0, &w, &h);
      CHECK(px_lp3_on_srgb != NULL);
      if (px_lp3_on_srgb) {
        int r = px_lp3_on_srgb[mid + 2], g = px_lp3_on_srgb[mid + 1], b = px_lp3_on_srgb[mid + 0];
        CHECK(abs(r - 255) <= 2 && abs(g - 0) <= 2 && abs(b - 0) <= 2);
        free(px_lp3_on_srgb);
      }

      // (c) sRGB layer rendered in sRGB gamut (layer 9) -> drawn on P3 surface converts sRGB->P3 (~234,51,35)
      rect[8] = 1.0f; rect[9] = 0.0f; rect[10] = 0.0f;
      mb_render_set_offscreen_gamut(0);
      CHECK(mb_host_layer_render(9, 32, 32, 1.0, rect, 1) == 1);
      inst[20] = (float)(MB_LAYER_TEX + 9);
      mb_render_set_offscreen_gamut(1);
      uint8_t *px_lsrgb_on_p3 = mb_render_read_snapshot_inst(inst, 1, 0.0, 0.0, 0.0, 0, &w, &h);
      CHECK(px_lsrgb_on_p3 != NULL);
      if (px_lsrgb_on_p3) {
        int r = px_lsrgb_on_p3[mid + 2], g = px_lsrgb_on_p3[mid + 1], b = px_lsrgb_on_p3[mid + 0];
        CHECK(abs(r - 234) <= 2 && abs(g - 51) <= 2 && abs(b - 35) <= 2);
        free(px_lsrgb_on_p3);
      }

      // (d) Reuse same-size slot 8 (previously tagged "invar.p3") with custom shader -> label cleared to nil,
      //     so sampling on sRGB surface is passthrough (~(234,51,35), NOT converted to (255,0,0)).
      const char *msl =
          "float4 invar_frag(float2 uv) { (void)uv; return float4(234.0/255.0, 51.0/255.0, 35.0/255.0, 1.0); }";
      CHECK(mb_host_shader_create(77, msl, NULL, NULL) == 1);
      CHECK(mb_host_shader_run(77, 8, 32, 32, NULL, 0, NULL, 0, 0) == 1);
      CHECK(layer_tex_of(8).label == nil);
      inst[20] = (float)(MB_LAYER_TEX + 8);
      mb_render_set_offscreen_gamut(0);
      uint8_t *px_shader_pass = mb_render_read_snapshot_inst(inst, 1, 0.0, 0.0, 0.0, 0, &w, &h);
      CHECK(px_shader_pass != NULL);
      if (px_shader_pass) {
        int r = px_shader_pass[mid + 2], g = px_shader_pass[mid + 1], b = px_shader_pass[mid + 0];
        CHECK(abs(r - 234) <= 2 && abs(g - 51) <= 2 && abs(b - 35) <= 2);
        free(px_shader_pass);
      }

      // (e) Display backdrop BGRA upload (kCGColorSpaceSRGB source) under P3 gamut must tag "invar.srgb"
      //     and convert sRGB red (255,0,0) -> Display P3 ~(234,51,35), never oversaturate as (255,0,0).
      {
        uint8_t bgra[4 * 4 * 4];
        for (int i = 0; i < 16; i++) {
          bgra[i * 4 + 0] = 0;    // B
          bgra[i * 4 + 1] = 0;    // G
          bgra[i * 4 + 2] = 255;  // R
          bgra[i * 4 + 3] = 255;  // A
        }
        mb_render_set_offscreen_gamut(1);
        CHECK(mb_render_layer_upload_bgra(10, 4, 4, bgra, 16) == 1);
        CHECK([layer_tex_of(10).label isEqualToString:@"invar.srgb"]);
        inst[20] = (float)(MB_LAYER_TEX + 10);
        uint8_t *px_bgra_on_p3 = mb_render_read_snapshot_inst(inst, 1, 0.0, 0.0, 0.0, 0, &w, &h);
        CHECK(px_bgra_on_p3 != NULL);
        if (px_bgra_on_p3) {
          int r = px_bgra_on_p3[mid + 2], g = px_bgra_on_p3[mid + 1], b = px_bgra_on_p3[mid + 0];
          CHECK(abs(r - 234) <= 2 && abs(g - 51) <= 2 && abs(b - 35) <= 2);
          free(px_bgra_on_p3);
        }
        mb_host_layer_destroy(10);
      }

      mb_host_shader_destroy(77);
      mb_host_layer_destroy(7);
      mb_host_layer_destroy(8);
      mb_host_layer_destroy(9);
      mb_render_set_offscreen_gamut(-1);
    }

    // 9. [P1-1] Metal GlassSlot must isolate cached frosted-glass backdrop blurs by gamut_p3 across
    //    same-size/same-scale sRGB (win 0) and Display P3 (win 1) windows.
    {
      CHECK(mb_host_set_color_gamut(1) == 1);
      mb_render_set_offscreen_gamut(-1);
      mb_render_use(0);
      mb_render_set_size(64.0, 64.0, 1.0);
      mb_render_set_window_screen_p3(0, 0);
      mb_render_use(1);
      mb_render_set_size(64.0, 64.0, 1.0);
      mb_render_set_window_screen_p3(1, 1);

      float glass_scene[2 * MB_INST];
      memset(glass_scene, 0, sizeof(glass_scene));
      // Instance 0: untagged sRGB red image (test_images[1])
      glass_scene[0] = 0.0f; glass_scene[1] = 0.0f; glass_scene[2] = 64.0f; glass_scene[3] = 64.0f;
      glass_scene[5] = 4.0f;
      glass_scene[8] = 1.0f; glass_scene[9] = 1.0f; glass_scene[10] = 1.0f; glass_scene[11] = 1.0f;
      glass_scene[14] = 1.0f; glass_scene[15] = 1.0f;
      glass_scene[18] = 1.0e9f; glass_scene[19] = 1.0e9f;
      glass_scene[20] = 1.0f;
      // Instance 1: kind 5 frosted glass blur over the image (transparent tint so blurred backdrop shows through)
      float *ginst = glass_scene + MB_INST;
      ginst[0] = 8.0f; ginst[1] = 8.0f; ginst[2] = 48.0f; ginst[3] = 48.0f;
      ginst[5] = 5.0f;
      ginst[6] = 1.0f;   // saturation = 1
      ginst[7] = 6.0f;   // blur sigma = 6
      ginst[11] = 0.0f;  // tint alpha = 0
      ginst[15] = 1.0f;  // alpha = 1
      ginst[18] = 1.0e9f; ginst[19] = 1.0e9f;
      ginst[20] = -1.0f; // capture trigger

      int w = 0, h = 0;
      size_t mid64 = (32u * 64u + 32u) * 4u;
      // Cold-cache baselines
      slots_invalidate();
      mb_render_use(0);
      uint8_t *cold_srgb = mb_render_read_snapshot_inst(glass_scene, 2, 0.0, 0.0, 0.0, 0, &w, &h);
      CHECK(cold_srgb != NULL && w == 64 && h == 64);
      int cr0 = cold_srgb ? cold_srgb[mid64 + 2] : -1;
      int cg0 = cold_srgb ? cold_srgb[mid64 + 1] : -1;
      int cb0 = cold_srgb ? cold_srgb[mid64 + 0] : -1;
      free(cold_srgb);

      slots_invalidate();
      mb_render_use(1);
      uint8_t *cold_p3 = mb_render_read_snapshot_inst(glass_scene, 2, 0.0, 0.0, 0.0, 0, &w, &h);
      CHECK(cold_p3 != NULL && w == 64 && h == 64);
      int cr1 = cold_p3 ? cold_p3[mid64 + 2] : -1;
      int cg1 = cold_p3 ? cold_p3[mid64 + 1] : -1;
      int cb1 = cold_p3 ? cold_p3[mid64 + 0] : -1;
      free(cold_p3);

      // Verify baselines are genuinely distinct (sRGB ~(255,0,0) vs P3 ~(234,51,35))
      CHECK(abs(cr0 - 255) <= 2 && abs(cg0 - 0) <= 2 && abs(cb0 - 0) <= 2);
      CHECK(abs(cr1 - 234) <= 2 && abs(cg1 - 51) <= 2 && abs(cb1 - 35) <= 2);

      // Hot-cache alternating win 0 -> win 1 -> win 0 without invalidating slots: must match cold baselines 0 LSB
      slots_invalidate();
      mb_render_use(0);
      uint8_t *hot_a = mb_render_read_snapshot_inst(glass_scene, 2, 0.0, 0.0, 0.0, 0, &w, &h);
      CHECK(hot_a != NULL);
      if (hot_a) {
        CHECK(hot_a[mid64 + 2] == cr0 && hot_a[mid64 + 1] == cg0 && hot_a[mid64 + 0] == cb0);
        free(hot_a);
      }
      mb_render_use(1);
      uint8_t *hot_b = mb_render_read_snapshot_inst(glass_scene, 2, 0.0, 0.0, 0.0, 0, &w, &h);
      CHECK(hot_b != NULL);
      if (hot_b) {
        CHECK(hot_b[mid64 + 2] == cr1 && hot_b[mid64 + 1] == cg1 && hot_b[mid64 + 0] == cb1);
        free(hot_b);
      }
      mb_render_use(0);
      uint8_t *hot_c = mb_render_read_snapshot_inst(glass_scene, 2, 0.0, 0.0, 0.0, 0, &w, &h);
      CHECK(hot_c != NULL);
      if (hot_c) {
        CHECK(hot_c[mid64 + 2] == cr0 && hot_c[mid64 + 1] == cg0 && hot_c[mid64 + 0] == cb0);
        free(hot_c);
      }
    }

    // 10. [P1-2] apple_film.m mid-film gamut switches (P3->sRGB and sRGB->P3) convert frames into the
    //     fixed track color space so AVAssetReader decodes consistent sRGB-red pixels in non-overlapping
    //     track value ranges: P3 track ~(234,51,35), sRGB track ~(255,0,0), with <= 4 LSB frame delta.
    {
      CHECK(mb_render_init_offscreen(64.0, 64.0, 1.0) == 1);
      float r_p3[MB_INST], r_srgb[MB_INST];
      memset(r_p3, 0, sizeof(r_p3));
      memset(r_srgb, 0, sizeof(r_srgb));
      r_p3[2] = 64.0f; r_p3[3] = 64.0f;
      r_p3[8] = 234.0f / 255.0f; r_p3[9] = 51.0f / 255.0f; r_p3[10] = 35.0f / 255.0f; r_p3[11] = 1.0f;
      r_p3[18] = 1.0e9f; r_p3[19] = 1.0e9f;
      r_srgb[2] = 64.0f; r_srgb[3] = 64.0f;
      r_srgb[8] = 1.0f; r_srgb[9] = 0.0f; r_srgb[10] = 0.0f; r_srgb[11] = 1.0f;
      r_srgb[18] = 1.0e9f; r_srgb[19] = 1.0e9f;

      char mp4_p3_sw[256], mp4_srgb_sw[256];
      snprintf(mp4_p3_sw, sizeof(mp4_p3_sw), "/tmp/invar_gamut_film_p3_sw_%d.mp4", (int)getpid());
      snprintf(mp4_srgb_sw, sizeof(mp4_srgb_sw), "/tmp/invar_gamut_film_srgb_sw_%d.mp4", (int)getpid());

      // (a) P3 track switching mid-film to sRGB: both frames stay in P3 track encoding ~(234,51,35)
      mb_render_set_offscreen_gamut(1);
      CHECK(mbf_open_path([NSString stringWithUTF8String:mp4_p3_sw], 64, 64, 30) == 1);
      CHECK(cur_film != nil && cur_film.p3 == 1);
      CHECK(mbf_draw(r_p3, 1, 0.0, 0.0, 0.0) == 1);
      CHECK(mbf_put(0) == 1);
      mb_render_set_offscreen_gamut(0);
      CHECK(mbf_draw(r_srgb, 1, 0.0, 0.0, 0.0) == 1);
      CHECK(mbf_put(1) == 1);
      CHECK(mbf_close(2) == 1);
      CHECK(mbf_finish(1) == 1);
      int fr0 = 0, fg0 = 0, fb0 = 0, fr1 = 0, fg1 = 0, fb1 = 0;
      CHECK(read_mp4_frame_rgb(mp4_p3_sw, 0, &fr0, &fg0, &fb0) == 1);
      CHECK(read_mp4_frame_rgb(mp4_p3_sw, 1, &fr1, &fg1, &fb1) == 1);
      if (!(abs(fr0 - 234) <= 10 && abs(fg0 - 51) <= 10 && abs(fb0 - 35) <= 10))
        fprintf(stderr, "apple_color_gamut_test: test10 fr0=(%d,%d,%d) expected~(234,51,35)\n", fr0, fg0, fb0);
      CHECK(abs(fr0 - 234) <= 10 && abs(fg0 - 51) <= 10 && abs(fb0 - 35) <= 10);
      if (!(abs(fr1 - 234) <= 10 && abs(fg1 - 51) <= 10 && abs(fb1 - 35) <= 10))
        fprintf(stderr, "apple_color_gamut_test: test10 fr1=(%d,%d,%d) expected~(234,51,35)\n", fr1, fg1, fb1);
      CHECK(abs(fr1 - 234) <= 10 && abs(fg1 - 51) <= 10 && abs(fb1 - 35) <= 10);
      if (!(abs(fr0 - fr1) <= 4 && abs(fg0 - fg1) <= 4 && abs(fb0 - fb1) <= 4))
        fprintf(stderr, "apple_color_gamut_test: test10 fr0=(%d,%d,%d) fr1=(%d,%d,%d) delta=(%d,%d,%d)\n",
                fr0, fg0, fb0, fr1, fg1, fb1, abs(fr0 - fr1), abs(fg0 - fg1), abs(fb0 - fb1));
      CHECK(abs(fr0 - fr1) <= 4 && abs(fg0 - fg1) <= 4 && abs(fb0 - fb1) <= 4);

      // (b) sRGB track switching mid-film to P3: both frames stay in sRGB track encoding ~(255,0,0)
      mb_render_set_offscreen_gamut(0);
      CHECK(mbf_open_path([NSString stringWithUTF8String:mp4_srgb_sw], 64, 64, 30) == 1);
      CHECK(cur_film != nil && cur_film.p3 == 0);
      CHECK(mbf_draw(r_srgb, 1, 0.0, 0.0, 0.0) == 1);
      CHECK(mbf_put(0) == 1);
      mb_render_set_offscreen_gamut(1);
      CHECK(mbf_draw(r_p3, 1, 0.0, 0.0, 0.0) == 1);
      CHECK(mbf_put(1) == 1);
      CHECK(mbf_close(2) == 1);
      CHECK(mbf_finish(1) == 1);
      int sr0 = 0, sg0 = 0, sb0 = 0, sr1 = 0, sg1 = 0, sb1 = 0;
      CHECK(read_mp4_frame_rgb(mp4_srgb_sw, 0, &sr0, &sg0, &sb0) == 1);
      CHECK(read_mp4_frame_rgb(mp4_srgb_sw, 1, &sr1, &sg1, &sb1) == 1);
      if (!(abs(sr0 - 255) <= 10 && abs(sg0 - 0) <= 10 && abs(sb0 - 0) <= 10))
        fprintf(stderr, "apple_color_gamut_test: test10 sr0=(%d,%d,%d) expected~(255,0,0)\n", sr0, sg0, sb0);
      CHECK(abs(sr0 - 255) <= 10 && abs(sg0 - 0) <= 10 && abs(sb0 - 0) <= 10);
      if (!(abs(sr1 - 255) <= 10 && abs(sg1 - 0) <= 10 && abs(sb1 - 0) <= 10))
        fprintf(stderr, "apple_color_gamut_test: test10 sr1=(%d,%d,%d) expected~(255,0,0)\n", sr1, sg1, sb1);
      CHECK(abs(sr1 - 255) <= 10 && abs(sg1 - 0) <= 10 && abs(sb1 - 0) <= 10);
      if (!(abs(sr0 - sr1) <= 4 && abs(sg0 - sg1) <= 4 && abs(sb0 - sb1) <= 4))
        fprintf(stderr, "apple_color_gamut_test: test10 sr0=(%d,%d,%d) sr1=(%d,%d,%d) delta=(%d,%d,%d)\n",
                sr0, sg0, sb0, sr1, sg1, sb1, abs(sr0 - sr1), abs(sg0 - sg1), abs(sb0 - sb1));
      CHECK(abs(sr0 - sr1) <= 4 && abs(sg0 - sg1) <= 4 && abs(sb0 - sb1) <= 4);

      unlink(mp4_p3_sw);
      unlink(mp4_srgb_sw);
      mb_render_set_offscreen_gamut(-1);
    }

    // 11. [P2] mb_render_draw_timed tracks off_gamut_p3: forces full redraw across gamut switch despite
    //     tiny dirty rect, and mb_render_snapshot_drawn tags PNG by off_gamut_p3 (not live global toggle).
    {
      CHECK(mb_render_init_offscreen(32.0, 32.0, 1.0) == 1);
      float img_inst[MB_INST];
      memset(img_inst, 0, sizeof(img_inst));
      img_inst[0] = 0.0f; img_inst[1] = 0.0f; img_inst[2] = 32.0f; img_inst[3] = 32.0f;
      img_inst[5] = 4.0f;
      img_inst[8] = 1.0f; img_inst[9] = 1.0f; img_inst[10] = 1.0f; img_inst[11] = 1.0f;
      img_inst[14] = 1.0f; img_inst[15] = 1.0f;
      img_inst[18] = 1.0e9f; img_inst[19] = 1.0e9f;
      img_inst[20] = 1.0f;  // untagged sRGB red image

      double times[2] = {0, 0};
      char tmp_timed_p3[256], tmp_timed_reinit[256], tmp_timed_srgb[256], tmp_timed_resize[256];
      snprintf(tmp_timed_p3, sizeof(tmp_timed_p3), "/tmp/invar_timed_p3_%d.png", (int)getpid());
      snprintf(tmp_timed_reinit, sizeof(tmp_timed_reinit), "/tmp/invar_timed_reinit_%d.png", (int)getpid());
      snprintf(tmp_timed_srgb, sizeof(tmp_timed_srgb), "/tmp/invar_timed_srgb_%d.png", (int)getpid());
      snprintf(tmp_timed_resize, sizeof(tmp_timed_resize), "/tmp/invar_timed_resize_%d.png", (int)getpid());

      // Draw in P3 mode -> off_gamut_p3 becomes 1, center pixel ~(234,51,35)
      mb_render_set_offscreen_gamut(1);
      mb_render_draw_timed(img_inst, 1, 0.0, 0.0, 0.0, times);
      // Toggle global gamut OFF before snapshotting: snapshot_drawn MUST still tag P3 from off_gamut_p3!
      mb_render_set_offscreen_gamut(0);
      CHECK(mb_render_snapshot_drawn(tmp_timed_p3) == 1);
      check_png_colorspace(tmp_timed_p3, 1);
      int tr0 = 0, tg0 = 0, tb0 = 0;
      CHECK(read_png_center_rgb(tmp_timed_p3, &tr0, &tg0, &tb0) == 1);
      if (!(abs(tr0 - 234) <= 2 && abs(tg0 - 51) <= 2 && abs(tb0 - 35) <= 2))
        fprintf(stderr, "apple_color_gamut_test: test11 tr0=(%d,%d,%d) expected~(234,51,35) gpu_ms=%.3f\n",
                tr0, tg0, tb0, times[1]);
      CHECK(abs(tr0 - 234) <= 2 && abs(tg0 - 51) <= 2 && abs(tb0 - 35) <= 2);

      // Set a tiny dirty rect NOT covering center (16,16), draw again under sRGB -> must force full redraw!
      mb_host_render_dirty(0.0, 0.0, 2.0, 2.0);
      mb_render_draw_timed(img_inst, 1, 0.0, 0.0, 0.0, times);
      // Toggle global gamut ON before snapshotting: snapshot_drawn MUST still tag sRGB from off_gamut_p3!
      mb_render_set_offscreen_gamut(1);
      CHECK(mb_render_snapshot_drawn(tmp_timed_srgb) == 1);
      check_png_colorspace(tmp_timed_srgb, 0);
      int tr1 = 0, tg1 = 0, tb1 = 0;
      CHECK(read_png_center_rgb(tmp_timed_srgb, &tr1, &tg1, &tb1) == 1);
      if (!(abs(tr1 - 255) <= 2 && abs(tg1 - 0) <= 2 && abs(tb1 - 0) <= 2))
        fprintf(stderr, "apple_color_gamut_test: test11 tr1=(%d,%d,%d) expected~(255,0,0) gpu_ms=%.3f\n",
                tr1, tg1, tb1, times[1]);
      CHECK(abs(tr1 - 255) <= 2 && abs(tg1 - 0) <= 2 && abs(tb1 - 0) <= 2);

      // Draw in P3 again, then re-init offscreen at the SAME size: off_target is retained so off_ok resets to 0
      // while off_gamut_p3 stays 1. Toggle global offscreen gamut OFF before snapshot_drawn to prove the retained
      // off_gamut_p3 (not the live global toggle) drives Display P3 tagging of the retained texture.
      mb_render_set_offscreen_gamut(1);
      mb_render_draw_timed(img_inst, 1, 0.0, 0.0, 0.0, times);
      CHECK(off_ok == 1 && off_gamut_p3 == 1);
      CHECK(mb_render_init_offscreen(32.0, 32.0, 1.0) == 1);
      CHECK(off_ok == 0 && off_gamut_p3 == 1);
      mb_render_set_offscreen_gamut(0);
      CHECK(mb_render_snapshot_drawn(tmp_timed_reinit) == 1);
      check_png_colorspace(tmp_timed_reinit, 1);
      int tr_re = 0, tg_re = 0, tb_re = 0;
      CHECK(read_png_center_rgb(tmp_timed_reinit, &tr_re, &tg_re, &tb_re) == 1);
      if (!(abs(tr_re - 234) <= 2 && abs(tg_re - 51) <= 2 && abs(tb_re - 35) <= 2))
        fprintf(stderr, "apple_color_gamut_test: test11 tr_re=(%d,%d,%d) expected~(234,51,35) gpu_ms=%.3f\n",
                tr_re, tg_re, tb_re, times[1]);
      CHECK(abs(tr_re - 234) <= 2 && abs(tg_re - 51) <= 2 && abs(tb_re - 35) <= 2);

      // Re-init at a DIFFERENT size -> allocates new off_target and resets off_gamut_p3 to 0.
      CHECK(mb_render_init_offscreen(40.0, 40.0, 1.0) == 1);
      CHECK(off_ok == 0 && off_gamut_p3 == 0);
      CHECK(mb_render_snapshot_drawn(tmp_timed_resize) == 1);
      check_png_colorspace(tmp_timed_resize, 0);

      unlink(tmp_timed_p3);
      unlink(tmp_timed_reinit);
      unlink(tmp_timed_srgb);
      unlink(tmp_timed_resize);
      mb_render_set_offscreen_gamut(-1);
    }

    // 12. mbf_snapshot_inst writes nothing to INVAR_GPU_LOG_FILE on success and logs errno on rename failure.
    {
      NSFileManager *fm = NSFileManager.defaultManager;
      NSString *tmp_dir = [NSTemporaryDirectory() stringByAppendingPathComponent:
          [NSString stringWithFormat:@"invar_snap_log_%@", NSUUID.UUID.UUIDString]];
      NSString *log_path = [tmp_dir stringByAppendingPathComponent:@"gpu.log"];
      NSString *ok_png = [tmp_dir stringByAppendingPathComponent:@"ok.png"];
      NSString *existing_dir = [tmp_dir stringByAppendingPathComponent:@"dest_is_dir"];
      CHECK([fm createDirectoryAtPath:existing_dir withIntermediateDirectories:YES attributes:nil error:NULL]);
      const char *prev_env = getenv("INVAR_GPU_LOG_FILE");
      NSString *saved_env = prev_env ? [NSString stringWithUTF8String:prev_env] : nil;
      setenv("INVAR_GPU_LOG_FILE", log_path.fileSystemRepresentation, 1);

      CHECK(mb_render_init_offscreen(32.0, 32.0, 1.0) == 1);
      float rect[MB_INST];
      memset(rect, 0, sizeof(rect));
      rect[0] = 0; rect[1] = 0; rect[2] = 32; rect[3] = 32; rect[5] = 0;
      rect[8] = 1; rect[9] = 0; rect[10] = 0; rect[11] = 1;
      rect[18] = 32; rect[19] = 32;

      CHECK(mbf_snapshot_inst_path(rect, 1, 1.0, 1.0, 1.0, 0, 0, ok_png) == 1);
      CHECK(![fm fileExistsAtPath:log_path]);

      CHECK(mbf_snapshot_inst_path(rect, 1, 1.0, 1.0, 1.0, 0, 0, existing_dir) == 0);
      NSString *logged = [NSString stringWithContentsOfFile:log_path encoding:NSUTF8StringEncoding error:NULL];
      CHECK(logged != nil &&
            [logged rangeOfString:@"film: mbf_snapshot_inst: rename failed (errno="].location != NSNotFound);

      // P3 snapshot_of_gamut guard and read_texture failure must return 0 without creating a file.
      NSString *p3_fail_png = [tmp_dir stringByAppendingPathComponent:@"p3_fail.png"];
      CHECK(snapshot_of_gamut(NULL, 0, 0, p3_fail_png.fileSystemRepresentation, 1) == 0);
      CHECK(![fm fileExistsAtPath:p3_fail_png]);
      int saved_off_gamut = off_gamut_p3;
      off_gamut_p3 = 1;
      atomic_store(&mb_test_fail_alloc, 1);
      CHECK(mb_render_snapshot_drawn(p3_fail_png.fileSystemRepresentation) == 0);
      atomic_store(&mb_test_fail_alloc, 0);
      off_gamut_p3 = saved_off_gamut;
      CHECK(![fm fileExistsAtPath:p3_fail_png]);
      NSString *logged_p3 = [NSString stringWithContentsOfFile:log_path encoding:NSUTF8StringEncoding error:NULL];
      CHECK(logged_p3 != nil && [logged_p3 rangeOfString:@"apple_render: read_texture failed:"].location != NSNotFound);

      [fm removeItemAtPath:tmp_dir error:NULL];
      if (saved_env) setenv("INVAR_GPU_LOG_FILE", saved_env.UTF8String, 1);
      else unsetenv("INVAR_GPU_LOG_FILE");
    }

    unlink(tmp_p3);
    unlink(tmp_srgb);
    test_images[1] = nil;
    test_images[2] = nil;
    test_images[3] = nil;
    mb_render_forget(1);
    mb_render_forget(0);
  }
  if (failed) {
    fprintf(stderr, "apple_color_gamut_test: %d failure(s)\n", failed);
    return 1;
  }
  printf("apple_color_gamut_test: PASS\n");
  return 0;
}
