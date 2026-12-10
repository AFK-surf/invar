// Metal renderer: the hollow ring shadow (kind 2, c2 = (2, dy, width, inward): View::shadow_ring) against corner.sl's
// shadow worked out on the CPU, as gles_render_test's hollow_ring_shadow and win_render_test's V16b check theirs:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_render_shadow_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_render_shadow_test && target/apple_render_shadow_test
#include <stdio.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define MB_RENDER_TEST_HOOKS 1
#import "apple_render.m"
#pragma clang diagnostic pop

id<MTLTexture> mb_image_texture(int iid) { (void)iid; return nil; }
id<MTLTexture> mb_stream_texture(int sid) { (void)sid; return nil; }
int mb_views_take_moved(void) { return 0; }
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

// corner.sl's shadow (mb_erf, mb_shadow_row, mb_shadow) worked out on the CPU in float as the shaders do: what the
// hollow ring shadow (kind 2, c2 = (2, dy, width, inward): View::shadow_ring) is checked against
static float ref_erf(float x) {
  float sg = x < 0.0f ? -1.0f : (x > 0.0f ? 1.0f : 0.0f);
  float a = fabsf(x);
  float t = 1.0f + (0.278393f + (0.230389f + 0.078108f * (a * a)) * a) * a;
  t = t * t;
  return sg - sg / (t * t);
}
static float ref_shadow_row(float x, float y, float sigma, float r, float hx, float hy) {
  float delta = fminf(hy - r - fabsf(y), 0.0f);
  float curved = hx - r + sqrtf(fmaxf(0.0f, r * r - delta * delta));
  float k = 0.7071067811865476f / sigma;
  return 0.5f * (ref_erf((x + curved) * k) - ref_erf((x - curved) * k));
}
static float ref_shadow(float px, float py, float hx, float hy, float r, float sigma) {
  float rr = fminf(r, fminf(hx, hy));
  float lo = fminf(fmaxf(-3.0f * sigma, py - hy), py + hy);
  float hi = fminf(fmaxf(3.0f * sigma, py - hy), py + hy);
  float st = (hi - lo) / 4.0f;
  float y = lo + st * 0.5f;
  float v = 0.0f;
  for (int i = 0; i < 4; i++) {
    float g = expf(-(y * y) / (2.0f * sigma * sigma)) / (2.5066282746310002f * sigma);
    v += ref_shadow_row(px, py - y, sigma, rr, hx, hy) * g * st;
    y += st;
  }
  return v;
}
// The hollow ring before its outer cut, unclamped: the shape (half sides hx, hy, corners r) blurred less the shape
// pulled in by w blurred alike, at p from its middle.
static float ref_ring_raw(float px, float py, float hx, float hy, float r, float sigma, float w) {
  return ref_shadow(px, py, hx, hy, r, sigma) - ref_shadow(px, py, fmaxf(hx - w, 0.0f), fmaxf(hy - w, 0.0f), fmaxf(r - w, 0.0f), sigma);
}
// A capsule's signed distance (half sides hx >= hy, its ends round), at p from its middle.
static float ref_sd_capsule(float px, float py, float hx, float hy) {
  float qx = fmaxf(fabsf(px) - (hx - hy), 0.0f);
  return sqrtf(qx * qx + py * py) - hy;
}


int main(void) {
  @autoreleasepool {
    if (!MTLCreateSystemDefaultDevice()) {
      printf("apple_render_shadow_test: skipped (no Metal device)\n");
      return 0;
    }
    CAMetalLayer *layer = [CAMetalLayer layer];
    mb_render_init(layer);
    layer.allowsNextDrawableTimeout = NO;
    inflight_wait_frame_ms = 10000;
    inflight_wait_tx_ms = 10000;
    inflight_wait_drain_ms = 10000;
    inflight_wait_atlas_ms = 10000;
    mb_render_set_size(160, 120, 2);
    mb_render_set_fixed_dt(1.0 / 120.0);
    // (x, y, w, h of the outline it is cast from; blur, dy, ring width, inward): a slider droplet's ring, a segmented
    // lens's (its cut pushed 0.5pt out), one let 2pt in, and c2.z == 0 (an outside shadow as before)
    const float rc[4][8] = {
      {30.0f, 25.0f, 90.0f, 38.0f, 2.5f, 7.25f, 6.5f, 0.8f},
      {30.0f, 25.0f, 90.0f, 30.0f, 3.0f, 7.6f, 3.6f, -0.5f},
      {30.0f, 25.0f, 90.0f, 38.0f, 2.5f, 7.0f, 6.3f, 2.0f},
      {30.0f, 25.0f, 90.0f, 38.0f, 2.5f, 7.0f, 0.0f, 0.0f},
    };
    int worst[4] = {0, 0, 0, 0}, leak[4] = {0, 0, 0, 0}, peak[4] = {0, 0, 0, 0}, kept[4] = {0, 0, 0, 0};
    for (int k = 0; k < 4; k++) {
      float ox = rc[k][0], oy = rc[k][1], ow = rc[k][2], oh = rc[k][3];
      float sg = rc[k][4], dy = rc[k][5], ring_w = rc[k][6], in = rc[k][7];
      float hx = ow * 0.5f, hy = oh * 0.5f;
      float d[MB_INST];
      memset(d, 0, sizeof d);
      d[0] = ox; d[1] = oy + dy; d[2] = ow; d[3] = oh; d[4] = hy; d[5] = 2; d[7] = sg;
      d[8] = d[9] = d[10] = d[11] = 1.0f;
      d[12] = ring_w > 0.0f ? 2.0f : 1.0f; d[13] = dy; d[14] = ring_w; d[15] = in;
      d[18] = 160.0f; d[19] = 120.0f;
      d[36] = d[37] = d[38] = d[39] = hy;
      glass_forget();
      mb_host_render_dirty(0, 0, 160, 120);
      mb_render_present(d, 1, 0.0, 0.0, 0.0);
      present_drain();
      int w = 0, h = 0;
      uint8_t *px = read_texture(canvas, &w, &h);
      CHECK(px != NULL && w == 320 && h == 240);
      if (!px) continue;
      for (int py = 0; py < h; py++) {
        for (int pxi = 0; pxi < w; pxi++) {
          float x = (pxi + 0.5f) / 2.0f, y = (py + 0.5f) / 2.0f;
          float cx = ox + hx, cy = oy + dy + hy;
          float db = ref_sd_capsule(x - cx, y - (cy - dy), hx, hy);
          int got = px[((size_t)py * (size_t)w + (size_t)pxi) * 4 + 2];
          if (got > peak[k]) peak[k] = got;
          if (db + in < -1.0f) {
            if (got > leak[k]) leak[k] = got;
          } else if (db + in > 1.0f) {
            float a = ring_w > 0.0f ? fmaxf(ref_ring_raw(x - cx, y - cy, hx, hy, hy, sg, ring_w), 0.0f) : ref_shadow(x - cx, y - cy, hx, hy, hy, sg);
            int want = (int)lroundf(a * 255.0f);
            int dd = abs(got - want);
            if (dd > worst[k]) worst[k] = dd;
            if (got > 0) kept[k]++;
          }
        }
      }
      free(px);
      CHECK(worst[k] <= 2 && leak[k] == 0 && kept[k] > 200 && peak[k] > 10);
    }
    CHECK(peak[1] < peak[0] && peak[0] <= peak[3]);
    printf("apple_render_shadow_test: hollow_ring_shadow %s (worst %d/%d/%d/%d, leak %d/%d/%d/%d, peak %d/%d/%d/%d, kept %d/%d/%d/%d)\n",
           failed ? "FAILED" : "ok", worst[0], worst[1], worst[2], worst[3], leak[0], leak[1], leak[2], leak[3],
           peak[0], peak[1], peak[2], peak[3], kept[0], kept[1], kept[2], kept[3]);
  }
  return failed ? 1 : 0;
}
