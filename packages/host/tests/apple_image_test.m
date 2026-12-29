// apple_image.m's MBRAWPRE loads on a real Metal device:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native packages/host/tests/apple_image_test.m
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO
//     -framework CoreText -framework CoreVideo -o target/apple_image_test && target/apple_image_test
// Verifies:
// 1. A small MBRAWPRE image needing no downscale (32 x 32, 64 x 64, 256 x 256) is ready as its load returns (no turn
//    of the run loop): mb_host_image_info says 1 and [w, h, w, h], mb_host_image_pixels reads back its exact pixels,
//    and nothing is told by mb_host_outside, then or later.
// 2. One bigger than MB_RAW_PREMUL_SYNC_MAX_PIXELS (300 x 300, 257 x 256), or one to downscale (max_px below its
//    size), or any with no Metal device yet, is decoded on the queue as before: 0 at once, told once by
//    mb_host_outside, then ready (or failed, with no device).
// 3. Bytes with the magic that do not parse fail at once (-1), never handed to ImageIO, told nothing.
// 4. mb_host_image_free lets go of the image and its texture.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int fail_malloc_after = -1;
static void *image_test_malloc(size_t len) {
  if (fail_malloc_after == 0) return NULL;
  if (fail_malloc_after > 0) fail_malloc_after--;
  return malloc(len);
}
#define malloc image_test_malloc
#import "apple_image.m"
#undef malloc

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed++;                                                       \
    }                                                                 \
  } while (0)

static id<MTLDevice> g_dev;
static int g_no_device;
id<MTLDevice> mb_render_device(void) { return g_no_device ? nil : g_dev; }
int32_t mb_render_color_gamut_requested(void) { return 0; }
NSString *mb_ns_from_string(moonbit_string_t s) { (void)s; return @""; }

static int told, told_id, told_state;
void mb_host_outside(int32_t kind, int32_t id, int32_t state) {
  if (kind != MB_OUTSIDE_IMAGE) return;
  told++;
  told_id = id;
  told_state = state;
}

// the main queue's blocks run for up to `s` seconds, until `until` holds (finish's dispatch_async to the main queue)
static void spin(double s, BOOL (^until)(void)) {
  CFAbsoluteTime end = CFAbsoluteTimeGetCurrent() + s;
  while (CFAbsoluteTimeGetCurrent() < end && !(until && until())) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
  }
}

static void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

// an MBRAWPRE image of w by h (header and `payload` bytes), its pixels a premultiplied pattern of each one's place
static uint8_t *make_raw(uint32_t w, uint32_t h, size_t payload, size_t *len) {
  *len = 16u + payload;
  uint8_t *b = (uint8_t *)calloc(1, *len);
  memcpy(b, "MBRAWPRE", 8);
  put_le32(b + 8, w);
  put_le32(b + 12, h);
  if (payload == (size_t)w * h * 4u) {
    for (size_t i = 0; i < (size_t)w * h; i++) {
      uint8_t a = (uint8_t)(64u + (i * 7u) % 192u);
      uint8_t *p = b + 16 + i * 4;
      p[0] = (uint8_t)(i % 256u) > a ? a : (uint8_t)(i % 256u);
      p[1] = (uint8_t)((i / 3u) % 256u) > a ? a : (uint8_t)((i / 3u) % 256u);
      p[2] = (uint8_t)((i * 5u) % 256u) > a ? a : (uint8_t)((i * 5u) % 256u);
      p[3] = a;
    }
  }
  return b;
}

// a buffer as a moonbit_bytes_t is (its length in the word two before it: moonbit.h's Moonbit_array_length)
static uint8_t *mb_bytes(size_t n, uint32_t **block) {
  *block = (uint32_t *)calloc(1, 8 + n);
  (*block)[0] = (uint32_t)n;
  (*block)[1] = (uint32_t)n;
  return (uint8_t *)(*block + 2);
}

static void check_ready_at_once(uint32_t w, uint32_t h, int max_px) {
  size_t len = 0;
  uint8_t *raw = make_raw(w, h, (size_t)w * h * 4u, &len);
  int was_told = told;
  CFAbsoluteTime t0 = CFAbsoluteTimeGetCurrent();
  int iid = mb_host_image_load_raw_bytes(raw, len, max_px);
  double ms = (CFAbsoluteTimeGetCurrent() - t0) * 1000.0;
  double out[4] = {0, 0, 0, 0};
  int st = mb_host_image_info(iid, out);
  CHECK(iid > 0);
  CHECK(st == 1);
  CHECK(out[0] == w && out[1] == h && out[2] == w && out[3] == h);
  CHECK(mb_image_texture(iid) != nil);
  uint32_t *block;
  uint8_t *px = mb_bytes((size_t)w * h * 4u, &block);
  CHECK(mb_host_image_pixels(iid, px) == 1);
  CHECK(memcmp(px, raw + 16, (size_t)w * h * 4u) == 0);
  free(block);
  // (told nothing, then or as the queue's and the main queue's blocks run)
  spin(0.05, nil);
  CHECK(told == was_told);
  printf("apple_image_test: %ux%u MBRAWPRE ready at once in %.3f ms\n", w, h, ms);
  // let go of: the image gone, its texture with it
  __weak id<MTLTexture> weak_tex = nil;
  @autoreleasepool {
    weak_tex = mb_image_texture(iid);
    CHECK(weak_tex != nil);
    mb_host_image_free(iid);
  }
  CHECK(weak_tex == nil);
  CHECK(mb_host_image_info(iid, out) == -1);
  CHECK(mb_image_texture(iid) == nil);
  free(raw);
}

// decoded on the queue: 0 at once, told once, then `want` (1: ready w x h of ow x oh)
static void check_async(uint32_t ow, uint32_t oh, int max_px, int want, int w, int h) {
  size_t len = 0;
  uint8_t *raw = make_raw(ow, oh, (size_t)ow * oh * 4u, &len);
  told = 0;
  told_id = 0;
  int iid = mb_host_image_load_raw_bytes(raw, len, max_px);
  double out[4] = {0, 0, 0, 0};
  CHECK(mb_host_image_info(iid, out) == 0);
  spin(5.0, ^BOOL { return told > 0; });
  spin(0.05, nil);
  CHECK(told == 1 && told_id == iid && told_state == want);
  CHECK(mb_host_image_info(iid, out) == want);
  if (want == 1) CHECK(out[0] == w && out[1] == h && out[2] == ow && out[3] == oh);
  mb_host_image_free(iid);
  free(raw);
}

static void check_incomplete_mips(int successful_allocations) {
  size_t len = 0;
  uint8_t *raw = make_raw(32, 32, 32 * 32 * 4u, &len);
  fail_malloc_after = successful_allocations;
  int id = mb_host_image_load_raw_bytes(raw, len, 32);
  fail_malloc_after = -1;
  double info[4];
  CHECK(mb_host_image_info(id, info) == 1);
  CHECK(mb_image_texture(id).mipmapLevelCount > 1);
  CHECK(mb_host_image_mipmap_status(id) == 0);
  mb_host_image_free(id);
  free(raw);
}

int main(void) {
  @autoreleasepool {
    g_dev = MTLCreateSystemDefaultDevice();
    if (!g_dev) {
      printf("apple_image_test: SKIP (no Metal device)\n");
      return 0;
    }
    // 1. small, no downscale: ready at once
    check_ready_at_once(32, 32, 32);
    check_ready_at_once(64, 64, 64);
    check_ready_at_once(64, 64, 0);
    check_ready_at_once(17, 5, 64);
    check_ready_at_once(256, 256, 256);  // (MB_RAW_PREMUL_SYNC_MAX_PIXELS exactly)

    // The source pixel copy succeeds. Fail first at the filter workspace, then after uploading level 1.
    check_incomplete_mips(1);
    check_incomplete_mips(3);

    // 2. bigger, to downscale, or no device: on the queue as before
    check_async(300, 300, 300, 1, 300, 300);
    check_async(257, 256, 512, 1, 257, 256);
    check_async(32, 32, 16, 1, 16, 16);
    g_no_device = 1;
    check_async(32, 32, 32, -1, 0, 0);
    g_no_device = 0;

    // 3. the magic, not an MBRAWPRE image: failed at once, told nothing
    {
      told = 0;
      const uint8_t trunc_hdr[12] = {'M', 'B', 'R', 'A', 'W', 'P', 'R', 'E', 1, 0, 0, 0};
      double out[4] = {0, 0, 0, 0};
      int id0 = mb_host_image_load_raw_bytes(trunc_hdr, sizeof trunc_hdr, 64);
      CHECK(id0 > 0 && mb_host_image_info(id0, out) == -1);
      mb_host_image_free(id0);
      struct { uint32_t w, h; size_t pay; } bads[] = {
          {2, 2, 12}, {0, 2, 0}, {2, 0, 0}, {16385, 1, 0}, {65536, 65536, 0}, {1, 1, 5}, {32, 32, 32 * 32 * 4 - 1},
      };
      for (size_t i = 0; i < sizeof bads / sizeof bads[0]; i++) {
        size_t len = 0;
        uint8_t *b = make_raw(bads[i].w, bads[i].h, bads[i].pay, &len);
        int iid = mb_host_image_load_raw_bytes(b, len, 64);
        CHECK(iid > 0 && mb_host_image_info(iid, out) == -1);
        mb_host_image_free(iid);
        free(b);
      }
      spin(0.05, nil);
      CHECK(told == 0);
    }

    // 4. every image let go of: none left
    CHECK(images.count == 0);
  }
  if (failed) {
    fprintf(stderr, "apple_image_test: %d failed\n", failed);
    return 1;
  }
  printf("apple_image_test: OK\n");
  return 0;
}
