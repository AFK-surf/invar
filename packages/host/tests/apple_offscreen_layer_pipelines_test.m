// Offscreen initialization must prewarm all per-kind specialized Metal pipelines so every
// offscreen path (`mb_host_layer_render`, `mb_render_draw_timed`, `mb_render_spin_pixels`)
// renders deterministically from the first frame in a fresh process:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_offscreen_layer_pipelines_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_offscreen_layer_pipelines_test && target/apple_offscreen_layer_pipelines_test
//
// Precondition: no image (`kind == 4`) has been drawn in this process before `main()` runs
// (each native test binary executes as its own fresh OS process).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define MB_RENDER_TEST_HOOKS 1
#import "apple_render.m"
#pragma clang diagnostic pop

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

static id<MTLTexture> make_badge_texture(id<MTLDevice> d, int sz) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:(NSUInteger)sz
                                                                               height:(NSUInteger)sz
                                                                            mipmapped:NO];
  td.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> t = [d newTextureWithDescriptor:td];
  uint8_t *px = (uint8_t *)malloc((size_t)sz * (size_t)sz * 4u);
  if (!t || !px) {
    free(px);
    return nil;
  }
  for (int y = 0; y < sz; y++) {
    for (int x = 0; x < sz; x++) {
      int dx = x - sz / 2;
      int dy = y - sz / 2;
      size_t o = ((size_t)y * (size_t)sz + (size_t)x) * 4u;
      if (dx * dx + dy * dy <= 14 * 14) {
        px[o + 0] = 191;
        px[o + 1] = 219;
        px[o + 2] = 254;
      } else if (((x + y) / 8) % 2 == 0) {
        px[o + 0] = 59;
        px[o + 1] = 130;
        px[o + 2] = 246;
      } else {
        px[o + 0] = 44;
        px[o + 1] = 97;
        px[o + 2] = 184;
      }
      px[o + 3] = 255;
    }
  }
  [t replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)sz, (NSUInteger)sz)
       mipmapLevel:0
         withBytes:px
       bytesPerRow:(NSUInteger)sz * 4u];
  free(px);
  return t;
}

static void fill_image_inst(float *d, int tid, float x, float y, float w, float h, float radius) {
  memset(d, 0, MB_INST * sizeof(float));
  d[0] = x;
  d[1] = y;
  d[2] = w;
  d[3] = h;
  d[4] = radius;
  d[5] = 4.0f;  // kind 4: image
  d[8] = 1.0f;
  d[9] = 1.0f;
  d[10] = 1.0f;
  d[11] = 1.0f;
  d[14] = 1.0f;
  d[15] = 1.0f;
  d[16] = -1e9f;
  d[17] = -1e9f;
  d[18] = 1e9f;
  d[19] = 1e9f;
  d[20] = (float)tid;
}

static void compare_buffers(const char *label, const uint8_t *a, const uint8_t *b, int nbytes) {
  int nonzero = 0;
  int diff_bytes = 0;
  int max_ch = 0;
  for (int i = 0; i < nbytes; i++) {
    if (a[i] != 0) nonzero++;
    int d = (int)a[i] - (int)b[i];
    if (d < 0) d = -d;
    if (d > 0) {
      diff_bytes++;
      if (d > max_ch) max_ch = d;
    }
  }
  if (nonzero == 0) {
    fprintf(stderr, "apple_offscreen_layer_pipelines_test: %s produced empty output\n", label);
    failed++;
  }
  if (diff_bytes != 0) {
    fprintf(stderr,
            "apple_offscreen_layer_pipelines_test: %s first and second renders must be "
            "pixel-identical (diff_bytes=%d, max_ch=%d)\n",
            label, diff_bytes, max_ch);
    failed++;
  }
}

// A layer's pixels into `out`: 1; else the run has failed, told with what the read gave, and 0: `out` holds no picture
// to compare.
static int read_layer(int32_t layer_id, uint8_t *out, int nbytes) {
  int32_t got = mb_host_layer_read_rgba(layer_id, out, nbytes);
  if (got == nbytes) return 1;
  fprintf(stderr, "apple_offscreen_layer_pipelines_test: layer %d: read %d bytes, expected %d\n", layer_id, got,
          nbytes);
  failed++;
  return 0;
}

int main(void) {
  @autoreleasepool {
    const double w = 160.0;
    const double h = 120.0;
    const double scale = 2.0;
    const int pw = (int)(w * scale);
    const int ph = (int)(h * scale);
    const int nbytes = pw * ph * 4;

    if (!mb_render_init_offscreen(w, h, scale)) {
      printf("apple_offscreen_layer_pipelines_test: skipped (no Metal device)\n");
      return 0;
    }
    CHECK(off_target != nil);

    // 1. Order-independent check: every own-pipe kind must already be compiled and ready
    // right after `mb_render_init_offscreen` returns.
    int not_ready = 0;
    for (int k = 0; k < MB_KINDS; k++) {
      if (!has_own_pipe(k)) continue;
      if (atomic_load_explicit(&kpipe_state[k], memory_order_acquire) != 2 || kpipe[k] == nil) {
        not_ready++;
      }
    }
    if (not_ready != 0) {
      fprintf(stderr,
              "apple_offscreen_layer_pipelines_test: %d own-pipe kinds not ready after mb_render_init_offscreen\n",
              not_ready);
      failed++;
    }

    test_images[1] = make_badge_texture(dev, 64);
    CHECK(test_images[1] != nil);

    // Draw the 64x64 image into 40x40 pt at 2x (80x80 px, non-1:1 upscale).
    float inst[MB_INST];
    fill_image_inst(inst, 1, 16.0f, 16.0f, 40.0f, 40.0f, 8.0f);

    // 2. First vs second `mb_host_layer_render` must be byte-for-byte identical.
    uint8_t *buf1 = (uint8_t *)calloc(1u, (size_t)nbytes);
    uint8_t *buf2 = (uint8_t *)calloc(1u, (size_t)nbytes);
    CHECK(buf1 != NULL && buf2 != NULL);

    CHECK(mb_host_layer_render(1, pw, ph, scale, inst, 1) == 1);
    int read1 = read_layer(1, buf1, nbytes);
    dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
    CHECK(mb_host_layer_render(1, pw, ph, scale, inst, 1) == 1);
    int read2 = read_layer(1, buf2, nbytes);
    if (read1 && read2) compare_buffers("layer_render", buf1, buf2, nbytes);

    mb_host_layer_destroy(1);
    free(buf1);
    free(buf2);

    // 3. First vs second `mb_render_draw_timed` into `off_target` must be byte-for-byte identical.
    double out1[2] = {0.0, 0.0};
    double out2[2] = {0.0, 0.0};
    off_ok = 0;
    mb_render_draw_timed(inst, 1, 0.08, 0.09, 0.11, out1);
    int tw1 = 0, th1 = 0;
    uint8_t *dt1 = read_texture(off_target, &tw1, &th1);
    CHECK(dt1 != NULL && tw1 == pw && th1 == ph);

    dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
    off_ok = 0;
    mb_render_draw_timed(inst, 1, 0.08, 0.09, 0.11, out2);
    int tw2 = 0, th2 = 0;
    uint8_t *dt2 = read_texture(off_target, &tw2, &th2);
    CHECK(dt2 != NULL && tw2 == pw && th2 == ph);

    if (dt1 && dt2 && tw1 == pw && th1 == ph && tw2 == pw && th2 == ph) {
      compare_buffers("draw_timed", dt1, dt2, nbytes);
    }
    free(dt1);
    free(dt2);

    test_images[1] = nil;
  }

  if (failed) {
    fprintf(stderr, "apple_offscreen_layer_pipelines_test: FAILED (%d)\n", failed);
    return 1;
  }
  printf("apple_offscreen_layer_pipelines_test: ok\n");
  return 0;
}
