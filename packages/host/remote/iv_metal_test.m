#include "iv_gpu.h"
#include "iv_mesh_ref_pixels.h"
#include "iv_gpu3d_ref_pixels.h"
#include "pion_gpu_host.h"
#include <CommonCrypto/CommonDigest.h>
#include <assert.h>
#include <stdio.h>

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#import "apple_render.m"
#pragma clang diagnostic pop

enum { W = 384, H = 256, BYTES = W * H * 4, FULL = IV_FULL_RESOURCES | IV_FULL_FRAME };
static id<MTLTexture> photo, external;
id<MTLTexture> mb_image_texture(int iid) { return iid == 99 ? external : photo; }
id<MTLTexture> mb_stream_texture(int sid) { return nil; }
int mb_views_take_moved(void) { return 0; }
int64_t mb_views_z(int32_t vid) { return vid > 0 ? (int64_t)vid : 0; }
int mb_views_frost(int n, const double *frosts) { return 0; }
int mb_views_count(void) { return 0; }
void mb_views_draw_under(CGContextRef ctx, double scale) {}
void mb_text_set_scale(double scale) {}
void mb_text_flush_ahead(void) {}

static uint8_t glyph[16 * 16], image[32 * 32 * 4], packet[IV_MAX_BYTES], pixels[BYTES], first[BYTES];
static float scene[20 * MB_INST];
static iv_gpu *gpu;
static id<MTLCommandQueue> injected;
static iv_frame f;
static const char k_msl_const[] = "float4 invar_frag(float2 uv) { return invar_u(0); }";
static const char k_msl_lod[] =
    "float4 invar_frag(float2 uv) {\n"
    "  return invar_tex0_lod(uv, 2.0);\n"
    "}";

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
static void sync_managed_target(id<MTLCommandBuffer> cb, id<MTLTexture> t) {
#if TARGET_OS_OSX
  if (t && t.storageMode == MTLStorageModeManaged) {
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    assert(bl);
    [bl synchronizeResource:t];
    [bl endEncoding];
  }
#else
  (void)cb;
  (void)t;
#endif
}

static void read_synced_region(id<MTLTexture> t, void *dst, NSUInteger bytes_per_row, MTLRegion region) {
#if TARGET_OS_OSX
  assert(t.storageMode == MTLStorageModeManaged);
#endif
  [t getBytes:dst bytesPerRow:bytes_per_row fromRegion:region mipmapLevel:0];
}
#pragma clang diagnostic pop

static id<MTLTexture> texture(int width, int height, const void *bytes) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
      width:width height:height mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#if TARGET_OS_OSX
  td.storageMode = MTLStorageModeManaged;
#else
  td.storageMode = MTLStorageModeShared;
#endif
#pragma clang diagnostic pop
  id<MTLTexture> t = [dev newTextureWithDescriptor:td];
  assert(t);
  if (bytes) [t replaceRegion:MTLRegionMake2D(0, 0, width, height) mipmapLevel:0 withBytes:bytes bytesPerRow:4 * width];
  return t;
}

static float *quad(int kind, int x, int y, int width, int height, float r, float g, float b) {
  float *p = scene + MB_INST * f.instance_count++;
  memset(p, 0, MB_INST * sizeof(float));
  p[0] = x; p[1] = y; p[2] = width; p[3] = height;
  p[5] = kind; p[8] = r; p[9] = g; p[10] = b; p[11] = 1;
  p[18] = W / 2; p[19] = H / 2;
  return p;
}

static void start(uint64_t epoch) {
  iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V1, .capabilities = IV_CAP_BACKDROP,
                     .backend = IV_GPU_METAL, .epoch = epoch,
                     .native.metal = {(__bridge void *)dev, (__bridge void *)injected}};
  assert(iv_gpu_create(&d, &gpu) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, 7) == IV_OK);
  assert(iv_gpu_bind(gpu, 2, 7) == IV_OK);
}

extern size_t iv_gpu_test_total_bytes(iv_gpu *gpu);

static iv_result submit(id<MTLCommandBuffer> cb, id<MTLTexture> t, id<MTLTexture> bg, iv_gpu_lease *lease) {
  size_t size;
  assert(iv_wire_encode(&f, scene, sizeof(scene) / sizeof(float), packet, sizeof(packet), &size) == IV_OK);
  iv_gpu_pass pass = {.struct_size = sizeof(pass), .backend = IV_GPU_METAL, .surface = f.surface,
                      .slot = f.slot, .backdrop_id = f.backdrop,
                      .native.metal = {(__bridge void *)cb, (__bridge void *)t, (__bridge void *)bg}};
  iv_result result = iv_gpu_encode(gpu, &pass, packet, size, lease);
  if (result != IV_OK) {
    fprintf(stderr,
            "submit: encode returned %d (surface=%u slot=%u serial=%llu flags=0x%x ops=%u metal_alloc=%llu total_bytes=%zu)\n",
            (int)result, f.surface, f.slot, (unsigned long long)f.serial, f.flags, f.op_count,
            (unsigned long long)(dev ? dev.currentAllocatedSize : 0),
            iv_gpu_test_total_bytes(gpu));
    fflush(stderr);
  }
  assert(cb.status == MTLCommandBufferStatusNotEnqueued);
  if (result == IV_OK) sync_managed_target(cb, t);
  return result;
}

static void compare(const char *name, id<MTLTexture> t, FILE *log) {
  if (f.flags & IV_FULL_RESOURCES) {
    mb_render_adaptive_reset();
    slots_invalidate();
  }
  double times[16] = {0};
  // Only the offscreen reference needs deterministic specialization.
  atomic_store(&kinds_waited, 1);
  mb_render_draw_timed(scene, f.instance_count, f.clear[0], f.clear[1], f.clear[2], times);
  atomic_store(&kinds_waited, 0);
  int w = 0, h = 0;
  uint8_t *reference = read_texture(off_target, &w, &h);
  assert(reference && w == W && h == H);
  read_synced_region(t, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  unsigned char sha[CC_SHA256_DIGEST_LENGTH];
  CC_SHA256(pixels, BYTES, sha);
  fprintf(log, "%s ", name);
  for (int i = 0; i < sizeof(sha); ++i) fprintf(log, "%02x", sha[i]);
  int different = 0, worst = 0;
  for (int i = 0; i < BYTES; ++i) {
    int delta = abs(pixels[i] - reference[i]);
    if (delta) ++different;
    if (delta > worst) worst = delta;
  }
  fprintf(log, " different_bytes=%d max_error=%d\n", different, worst);
  free(reference);
  assert(!different);
}

static void wait_completed_at(id<MTLCommandBuffer> cb, const char *file, int line) {
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) {
    NSError *err = cb.error;
    NSString *info = (err && err.userInfo) ? err.userInfo.description : nil;
    fprintf(stderr, "%s:%d: MTLCommandBuffer failed: status=%lu domain=%s code=%ld desc=%s userInfo=%s\n",
            file, line, (unsigned long)cb.status,
            (err && err.domain) ? err.domain.UTF8String : "(nil)",
            err ? (long)err.code : 0L,
            (err && err.localizedDescription) ? err.localizedDescription.UTF8String : "(nil)",
            info ? info.UTF8String : "(nil)");
    fflush(stderr);
    assert(cb.status == MTLCommandBufferStatusCompleted);
  }
}

static void commit_and_wait_at(id<MTLCommandBuffer> cb, const char *file, int line) {
  [cb commit];
  wait_completed_at(cb, file, line);
}

#define wait_completed(cb) wait_completed_at((cb), __FILE__, __LINE__)
#define commit_and_wait(cb) commit_and_wait_at((cb), __FILE__, __LINE__)

static void draw(const char *name, id<MTLTexture> t) {
  id<MTLCommandBuffer> cb = [injected commandBuffer];
  iv_gpu_lease lease;
  iv_result result = submit(cb, t, f.backdrop ? external : nil, &lease);
  if (result) fprintf(stderr, "%s encode failed: %d\n", name, result);
  assert(result == IV_OK);
  commit_and_wait(cb);
  compare(name, t, stdout);
  assert(iv_gpu_retire(gpu, &lease) == IV_OK);
  assert(iv_gpu_retire(gpu, &lease) == IV_STALE);
}

static void test_frames(id<MTLTexture> t) {
  f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V1, .flags = FULL,
      .epoch = 1, .surface = 1, .generation = 7, .serial = 1, .atlas_generation = 1, .ticket = 11,
      .width = W, .height = H, .logical_width = W / 2, .logical_height = H / 2, .scale = 2,
      .clear = {0.125f, 0.25f, 0.5f, 1}};
  quad(0, 4, 5, 38, 18, 1, 0, 0);
  float *p = quad(2, 65, 17, 70, 38, 0, 0, 0);
  p[4] = 12; p[7] = 4; p[11] = 0.6f;
  p = quad(0, 62, 14, 70, 38, 0.3f, 0.8f, 0.6f);
  p[4] = 12; p[16] = 72;
  draw("rect-round-shadow-clip", t);
  memcpy(first, pixels, BYTES);
  f.flags = 0; f.base_serial = f.serial++; f.damage_count = 1;
  f.damage[0] = (iv_rect){6, 8, 80, 40};
  scene[8] = 0; scene[9] = 1;
  draw("damage", t);
  assert(memcmp(pixels, first, BYTES));
  f.flags = FULL; f.base_serial = f.damage_count = 0; ++f.serial;
  for (int i = 0; i < sizeof(glyph); ++i)
    glyph[i] = (i % 16 == 3 || i / 16 == 2 || i / 16 == 8) ? 255 : 0;
  for (int i = 0; i < sizeof(image); ++i) image[i] = (i % 4 == 3) ? 255 : (uint8_t)(i * 31);
  photo = texture(32, 32, image);
  assert(mb_atlas_upload(0, 0, 0, 16, 16, glyph));
  f.updates[0] = (iv_update){IV_ATLAS_MASK, IV_R8, {0, 0, 16, 16}, sizeof(glyph), glyph};
  f.updates[1] = (iv_update){42, IV_BGRA8_PREMUL, {0, 0, 32, 32}, sizeof(image), image};
  f.update_count = 2;
  p = quad(1, 13, 32, 8, 8, 1, 1, 1);
  p[14] = p[15] = 16;
  p = quad(4, 18, 52, 48, 48, 1, 1, 1);
  p[14] = p[15] = 1; p[20] = 42;
  iv_gpu_lease unused;
  assert(submit([queue commandBuffer], t, nil, &unused) == IV_INVALID);
  f.updates[1].rect.x = 1;
  assert(submit([injected commandBuffer], t, nil, &unused) == IV_INVALID);
  f.updates[1].rect.x = 0;
  draw("glyph-image", t);
  ++f.serial;
  p[2] = p[3] = 11;
  draw("image-downsample", t);
  p[2] = p[3] = 48;
  ++f.serial;
  draw("image-restore", t);
  memcpy(first, pixels, BYTES);
  uint8_t strip[16]; memset(strip, 255, sizeof(strip));
  assert(mb_atlas_upload(0, 0, 0, 16, 1, strip));
  memcpy(glyph, strip, 16);
  memcpy(image + 4 * 32, strip, 16);
  [photo replaceRegion:MTLRegionMake2D(0, 1, 4, 1) mipmapLevel:0 withBytes:strip bytesPerRow:16];
  f.flags = IV_FULL_FRAME; ++f.serial;
  f.updates[0] = (iv_update){IV_ATLAS_MASK, IV_R8, {0, 0, 16, 1}, 16, strip};
  f.updates[1] = (iv_update){42, IV_BGRA8_PREMUL, {0, 1, 4, 1}, 16, strip};
  iv_update patch = f.updates[1];
  f.updates[1] = (iv_update){.id = 42, .format = IV_DROP};
  assert(submit([injected commandBuffer], t, nil, &unused) == IV_INVALID);
  f.updates[1] = patch;
  draw("patch", t);
  assert(memcmp(first, pixels, BYTES));
  ++f.serial; f.update_count = 0;
  p = quad(14, 80, 60, 88, 60, 0, 0, 0); p[7] = 3;
  quad(0, 98, 70, 45, 24, 1, 0.4f, 0);
  p = quad(15, 80, 60, 88, 60, 0, 0, 0); p[7] = 3;
  draw("blur-layer", t);
  ++f.serial;
  f.flags = FULL; f.update_count = 2;
  f.updates[0] = (iv_update){IV_ATLAS_MASK, IV_R8, {0, 0, 16, 16}, sizeof(glyph), glyph};
  f.updates[1] = (iv_update){42, IV_BGRA8_PREMUL, {0, 0, 32, 32}, sizeof(image), image};
  p = quad(6, 24, 34, 112, 38, 0.05f, 0.05f, 0.06f);
  p[4] = 18; p[6] = 1; p[7] = 5; p[11] = 0.32f; p[14] = -1; p[15] = 1; p[20] = -1; p[21] = 4;
  p = quad(7, 76, 46, 8, 8, 0.68f, 0.68f, 0.68f);
  p[6] = 7; p[14] = p[15] = 16; p[21] = 80; p[22] = 50; p[23] = -(4 * 4096 + 4);
  int before = blurs_made;
  draw("adaptive-liquid-veil", t);
  assert(blurs_made > before && rw->ad_slots[0].active && rw->veil_slots[0].who == 7);
  external = texture(32, 32, image);
  memmove(scene + MB_INST, scene, f.instance_count * MB_INST * sizeof(float));
  ++f.instance_count; ++f.serial;
  p = scene;
  memset(p, 0, MB_INST * sizeof(float));
  p[2] = p[18] = W / 2; p[3] = p[19] = H / 2; p[5] = 4;
  p[8] = p[9] = p[10] = p[11] = p[14] = p[15] = 1; p[20] = 99;
  f.capabilities = IV_CAP_BACKDROP; f.backdrop = 99;
  iv_gpu_lease ignored;
  assert(submit([injected commandBuffer], t, t, &ignored) == IV_INVALID);
  assert(submit([injected commandBuffer], t, nil, &ignored) == IV_INVALID);
  draw("external-backdrop", t);
  memcpy(first, pixels, BYTES);
  assert(iv_gpu_destroy(gpu) == IV_OK);
  start(2);
  assert(submit([injected commandBuffer], t, external, &ignored) == IV_STALE);
  ++f.epoch; ++f.atlas_generation; ++f.serial;
  f.flags = IV_FULL_FRAME;
  assert(submit([injected commandBuffer], t, external, &ignored) == IV_NEED_FULL);
  f.flags = FULL;
  draw("restart", t);
  assert(!memcmp(first, pixels, BYTES));
}

static void expect_color(id<MTLTexture> t, const uint8_t color[4]) {
  uint8_t px[4];
  read_synced_region(t, px, 4, MTLRegionMake2D(W / 2, H / 2, 1, 1));
  assert(!memcmp(px, color, 4));
}

static void test_slots(void) {
  static const uint8_t colors[3][4] = {{255, 0, 0, 255}, {0, 255, 0, 255}, {0, 0, 255, 255}};
  f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V1, .flags = FULL,
      .epoch = 2, .surface = 1, .generation = 7, .serial = 20, .atlas_generation = 2,
      .width = W, .height = H, .logical_width = W / 2, .logical_height = H / 2, .scale = 2,
      .clear = {0, 0, 0, 1}, .update_count = 1, .ticket = 123};
  float *p = quad(4, 0, 0, W / 2, H / 2, 1, 1, 1);
  p[14] = p[15] = 1; p[20] = 42;
  iv_gpu_lease leases[IV_SLOTS], other, ignored;
  id<MTLTexture> targets[IV_SLOTS], second = texture(W, H, NULL);
  id<MTLCommandBuffer> buffers[IV_SLOTS], b = [injected commandBuffer];
  id<MTLSharedEvent> gate = [dev newSharedEvent];
  assert(gate);
  for (int i = 0; i < IV_SLOTS; ++i) {
    targets[i] = texture(W, H, NULL);
    buffers[i] = [injected commandBuffer];
    if (!i) [buffers[i] encodeWaitForEvent:gate value:1];
    f.surface = 1;
    f.slot = i;
    f.serial = 20 + i;
    f.flags = !i ? FULL : IV_FULL_FRAME;
    f.updates[0] = (iv_update){42, IV_BGRA8_PREMUL, {0, 0, 1, 1}, 4, colors[i]};
    assert(submit(buffers[i], targets[i], nil, &leases[i]) == IV_OK);
    [buffers[i] commit];
    if (!i) {
      f.surface = 2;
      f.updates[0].pixels = colors[1];
      assert(submit(b, targets[i], nil, &ignored) == IV_NO_SPACE);
      assert(submit(b, second, nil, &other) == IV_OK);
      [b commit];
    }
  }
  assert(iv_gpu_destroy(gpu) == IV_NO_SPACE);
  assert(iv_gpu_unbind(gpu, 1, 7) == IV_NO_SPACE);
  for (int i = 0; i < IV_SLOTS; ++i) {
    assert(iv_gpu_retire(gpu, &leases[i]) == IV_NO_SPACE);
    f.slot = i;
    assert(submit([injected commandBuffer], targets[i], nil, &ignored) == IV_NO_SPACE);
  }
  iv_gpu_lease stale = leases[1];
  --stale.epoch;
  assert(iv_gpu_retire(gpu, &stale) == IV_STALE);
  stale = leases[1]; --stale.generation;
  assert(iv_gpu_retire(gpu, &stale) == IV_STALE);
  stale = leases[1]; --stale.serial;
  assert(iv_gpu_retire(gpu, &stale) == IV_STALE);
  gate.signaledValue = 1;
  wait_completed(b);
  expect_color(second, colors[1]);
  assert(iv_gpu_retire(gpu, &other) == IV_OK);
  for (int i = IV_SLOTS - 1; i >= 0; --i) {
    wait_completed(buffers[i]);
    expect_color(targets[i], colors[i]);
    assert(iv_gpu_retire(gpu, &leases[i]) == IV_OK);
    assert(iv_gpu_retire(gpu, &leases[i]) == IV_STALE);
  }

  f.surface = 2;
  f.slot = 0;
  f.serial = 21;
  f.update_count = 0;
  b = [injected commandBuffer];
  assert(submit(b, second, nil, &other) == IV_OK);
  commit_and_wait(b);
  expect_color(second, colors[1]);
  assert(iv_gpu_retire(gpu, &other) == IV_OK);
  puts("three pending frames, two surfaces, shared image ID, reverse retirement: ok");

  f.surface = 1;
  f.serial = 23;
  f.update_count = 1;
  b = [injected commandBuffer];
  assert(submit(b, targets[0], nil, &other) == IV_OK);
  assert(iv_gpu_retire(gpu, &leases[0]) == IV_STALE);
  assert(iv_gpu_retire(gpu, &other) == IV_OK);
  assert(b.status == MTLCommandBufferStatusNotEnqueued);
  ++f.serial;
  assert(submit([injected commandBuffer], targets[0], nil, &ignored) == IV_NEED_FULL);
  f.flags = FULL;
  f.updates[0].pixels = colors[0];
  b = [injected commandBuffer];
  assert(submit(b, targets[0], nil, &other) == IV_OK);
  commit_and_wait(b);
  expect_color(targets[0], colors[0]);
  assert(iv_gpu_retire(gpu, &other) == IV_OK);
  assert(iv_gpu_unbind(gpu, 1, 7) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, 8) == IV_OK);
  assert(iv_gpu_unbind(gpu, 1, 7) == IV_STALE);
  assert(submit([injected commandBuffer], targets[0], nil, &ignored) == IV_STALE);
  ++f.generation;
  b = [injected commandBuffer];
  assert(submit(b, targets[0], nil, &ignored) == IV_OK);
  assert(iv_gpu_retire(gpu, &other) == IV_STALE);
  assert(iv_gpu_retire(gpu, &ignored) == IV_OK);
  ++f.serial;
  f.instance_count = 0;
  f.update_count = 2;
  f.updates[0] = (iv_update){IV_ATLAS_MASK, IV_R8, {0, 0, 1, 1}, 1, glyph};
  f.updates[1] = (iv_update){IV_ATLAS_MASK, IV_R8, {4095, 0, 2, 1}, 2, glyph};
  assert(submit([injected commandBuffer], targets[0], nil, &ignored) == IV_INVALID);
  assert(iv_gpu_unbind(gpu, 1, 8) == IV_OK);
  assert(iv_gpu_unbind(gpu, 2, 7) == IV_OK);
  puts("cancel, replay, stale epoch/generation/serial, slot reuse: ok");
}

static void frame_done(id<MTLCommandBuffer> cb, iv_gpu_lease lease) {
  commit_and_wait(cb);
  assert(iv_gpu_retire(gpu, &lease) == IV_OK);
}

static void test_fast_restart(void) {
  id<MTLTexture> target = texture(W, H, NULL);
  for (int i = 0; i < 4; ++i) @autoreleasepool {
    f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V1, .flags = FULL,
        .epoch = 10 + i, .surface = 1, .generation = 7, .serial = 1, .atlas_generation = 1,
        .width = W, .height = H, .logical_width = W / 2, .logical_height = H / 2, .scale = 2,
        .clear = {0, 0, 0, 1}};
    // Rounded corners exercise kind 0 even when a fast rectangle pipeline is available.
    float *p = quad(0, 8, 8, W / 2 - 16, H / 2 - 16, 1, i & 1, 0);
    p[4] = 6;
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease lease;
    start(f.epoch);
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    assert(iv_gpu_destroy(gpu) == IV_OK);
    expect_color(target, (uint8_t[]){0, (i & 1) ? 255 : 0, 255, 255});
  }
}

static void test_clear(void) {
  assert(iv_gpu_bind(gpu, 3, 1) == IV_OK);
  id<MTLTexture> target = texture(W, H, NULL);
  f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V1, .flags = FULL,
      .epoch = 2, .surface = 3, .generation = 1, .serial = 1, .atlas_generation = 1,
      .width = W, .height = H, .logical_width = W, .logical_height = H, .scale = 1,
      .clear = {0.5f, 0, 0, 0.5f}};
  for (int i = 0; i < 2; ++i) {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease lease;
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, i ? pixels : first, 4 * W, MTLRegionMake2D(0, 0, W, H));
    f.flags = 0;
    f.base_serial = f.serial++;
    f.damage_count = 1;
    f.damage[0] = (iv_rect){30, 30, 20, 20};
  }
  int p = (40 * W + 40) * 4;
  printf("translucent clear R/A %u/%u -> %u/%u\n", first[p + 2], first[p + 3], pixels[p + 2], pixels[p + 3]);
  assert(first[p + 2] == 128 && first[p + 3] == 128 && !memcmp(first, pixels, BYTES));
  assert(iv_gpu_unbind(gpu, 3, 1) == IV_OK);
}

static void fill_test_liquid_glass(float *p, float x, float y, float w, float h, float cr, float cg, float cb, float ca,
                                   float blur, float rim, float bezel, float refract, float chroma, float tid,
                                   int adaptive) {
  memset(p, 0, MB_INST * sizeof(float));
  p[0] = x; p[1] = y; p[2] = w; p[3] = h;
  p[4] = h * 0.5f;
  p[5] = 6.0f;
  p[6] = 1.0f;
  p[7] = blur;
  p[8] = cr; p[9] = cg; p[10] = cb; p[11] = ca;
  p[12] = rim; p[13] = bezel; p[14] = adaptive ? -1.0f : 0.0f; p[15] = 1.0f;
  p[16] = 0.0f; p[17] = 0.0f; p[18] = (float)W; p[19] = (float)H;
  p[20] = tid;
  p[21] = refract; p[22] = chroma; p[23] = 0.0f;
}

static void test_clear_liquid_glass(void) {
  assert(iv_gpu_bind(gpu, 4, 1) == IV_OK);
  id<MTLTexture> target = texture(W, H, NULL);
  iv_gpu_lease lease;
  uint32_t serial = 1;

  // 1) Light kind==6 on opaque clear[3]==1.0 -> center alpha == 255
  f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V1, .flags = FULL,
      .epoch = 2, .surface = 4, .generation = 1, .serial = serial++, .atlas_generation = 1,
      .width = W, .height = H, .logical_width = W, .logical_height = H, .scale = 1,
      .clear = {0.2f, 0.2f, 0.2f, 1.0f}};
  fill_test_liquid_glass(scene, 64, 64, 96, 48, 253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.404f,
                         1.2f, 0.6f, 14.0f, 18.0f, 0.06f, -602.0f, 0);
  f.instance_count = 1;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int cp = (88 * W + 112) * 4;
  printf("clear_glass light opaque RGBA=(%u,%u,%u,%u)\n",
         pixels[cp + 2], pixels[cp + 1], pixels[cp + 0], pixels[cp + 3]);
  assert(pixels[cp + 3] == 255);

  // 2) Light kind==6 on transparent clear[3]==0.0 -> center alpha < 255 && > 0, valid premul
  f.flags = FULL; f.serial = serial++;
  f.clear[0] = 0.0f; f.clear[1] = 0.0f; f.clear[2] = 0.0f; f.clear[3] = 0.0f;
  fill_test_liquid_glass(scene, 64, 64, 96, 48, 253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.404f,
                         1.2f, 0.6f, 14.0f, 18.0f, 0.06f, -602.0f, 0);
  f.instance_count = 1;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  printf("clear_glass light transparent RGBA=(%u,%u,%u,%u)\n",
         pixels[cp + 2], pixels[cp + 1], pixels[cp + 0], pixels[cp + 3]);
  assert(pixels[cp + 3] > 0 && pixels[cp + 3] < 255);
  assert(pixels[cp + 2] <= pixels[cp + 3] && pixels[cp + 1] <= pixels[cp + 3] && pixels[cp + 0] <= pixels[cp + 3]);

  // 3) Dark kind==6 on transparent clear[3]==0.0 -> center alpha < 255 && > 0, valid premul
  f.flags = FULL; f.serial = serial++;
  fill_test_liquid_glass(scene, 64, 64, 96, 48, 32.0f / 255.0f, 32.0f / 255.0f, 32.0f / 255.0f, 0.404f,
                         1.2f, 0.6f, 14.0f, 18.0f, 0.06f, -603.0f, 0);
  f.instance_count = 1;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  printf("clear_glass dark transparent RGBA=(%u,%u,%u,%u)\n",
         pixels[cp + 2], pixels[cp + 1], pixels[cp + 0], pixels[cp + 3]);
  assert(pixels[cp + 3] > 0 && pixels[cp + 3] < 255);
  assert(pixels[cp + 2] <= pixels[cp + 3] && pixels[cp + 1] <= pixels[cp + 3] && pixels[cp + 0] <= pixels[cp + 3]);

  // 4) Transparent surface with opaque rect under left half -> left half alpha == 255, right half alpha < 255
  f.flags = FULL; f.serial = serial++;
  f.instance_count = 0;
  float *bg = quad(0, 48, 48, 64, 80, 0.8f, 0.2f, 0.2f);
  bg[16] = 0.0f; bg[17] = 0.0f; bg[18] = (float)W; bg[19] = (float)H;
  fill_test_liquid_glass(scene + MB_INST * f.instance_count++, 64, 64, 96, 48,
                         253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.404f,
                         1.2f, 0.6f, 14.0f, 18.0f, 0.06f, -604.0f, 0);
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int lp = (88 * W + 86) * 4;
  int rp = (88 * W + 140) * 4;
  printf("clear_glass split opaque_left RGBA=(%u,%u,%u,%u) clear_right RGBA=(%u,%u,%u,%u)\n",
         pixels[lp + 2], pixels[lp + 1], pixels[lp + 0], pixels[lp + 3],
         pixels[rp + 2], pixels[rp + 1], pixels[rp + 0], pixels[rp + 3]);
  assert(pixels[lp + 3] == 255);
  assert(pixels[rp + 3] > 0 && pixels[rp + 3] < 255);

  // 5) Frosted kind==5 on transparent clear[3]==0.0 -> MUST stay alpha == 255 (no auto-through on kind 5)
  f.flags = FULL; f.serial = serial++;
  f.instance_count = 1;
  memset(scene, 0, MB_INST * sizeof(float));
  scene[0] = 64; scene[1] = 64; scene[2] = 96; scene[3] = 48;
  scene[4] = 12; scene[5] = 5; scene[6] = 1; scene[7] = 6;
  scene[8] = scene[9] = scene[10] = 1; scene[11] = 0.3f; scene[15] = 1;
  scene[16] = 0; scene[17] = 0; scene[18] = W; scene[19] = H; scene[20] = -501;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  printf("clear_glass frosted kind5 transparent RGBA=(%u,%u,%u,%u)\n",
         pixels[cp + 2], pixels[cp + 1], pixels[cp + 0], pixels[cp + 3]);
  assert(pixels[cp + 3] == 255);

  // 6) Threshold boundary check:
  //    - Direct production helper assertion across 0.0 / 0.998 / 0.999 / 0.9995 / 1.0.
  //    - Note on 8-bit BGRA8 SourceOver: clear[3]==0.998f quantizes to bgA=254/255, and compositing
  //      ga = 1 - (1 - bgA) * holeTrans over dstA = bgA yields outA = 1 - (1 - bgA)^2 * holeTrans ~= 254.996/255
  //      which rounds to 255 (and 0.9995f itself quantizes to 255). Pair clear[3]==0.5f as a live translucent
  //      non-zero-alpha Metal pixel witness, and also record 0.998f vs 0.9995f directly.
  assert(mb_clear_surface_alpha(0.0f) == 1);
  assert(mb_clear_surface_alpha(0.998f) == 1);
  assert(mb_clear_surface_alpha(0.999f) == 0);
  assert(mb_clear_surface_alpha(0.9995f) == 0);
  assert(mb_clear_surface_alpha(1.0f) == 0);

  f.flags = FULL; f.serial = serial++;
  f.clear[0] = 0.0f; f.clear[1] = 0.0f; f.clear[2] = 0.0f; f.clear[3] = 0.5f;
  fill_test_liquid_glass(scene, 64, 64, 96, 48, 253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.0f,
                         1.2f, 0.6f, 14.0f, 18.0f, 0.06f, -609.0f, 0);
  f.instance_count = 1;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  printf("clear_glass alpha=0.5 RGBA=(%u,%u,%u,%u)\n",
         pixels[cp + 2], pixels[cp + 1], pixels[cp + 0], pixels[cp + 3]);
  assert(pixels[cp + 3] > 0 && pixels[cp + 3] < 255);
  assert(pixels[cp + 2] <= pixels[cp + 3] && pixels[cp + 1] <= pixels[cp + 3] && pixels[cp + 0] <= pixels[cp + 3]);

  f.flags = FULL; f.serial = serial++;
  f.clear[0] = 0.2f; f.clear[1] = 0.2f; f.clear[2] = 0.2f; f.clear[3] = 0.998f;
  fill_test_liquid_glass(scene, 64, 64, 96, 48, 253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.0f,
                         1.2f, 0.6f, 14.0f, 18.0f, 0.06f, -605.0f, 0);
  f.instance_count = 1;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  printf("clear_glass alpha=0.998 bgA=%u center_RGBA=(%u,%u,%u,%u)\n",
         pixels[3], pixels[cp + 2], pixels[cp + 1], pixels[cp + 0], pixels[cp + 3]);
  assert(pixels[3] == 254);

  f.flags = FULL; f.serial = serial++;
  f.clear[0] = 0.2f; f.clear[1] = 0.2f; f.clear[2] = 0.2f; f.clear[3] = 0.9995f;
  fill_test_liquid_glass(scene, 64, 64, 96, 48, 253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.0f,
                         1.2f, 0.6f, 14.0f, 18.0f, 0.06f, -608.0f, 0);
  f.instance_count = 1;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  printf("clear_glass alpha=0.9995 bgA=%u center_RGBA=(%u,%u,%u,%u)\n",
         pixels[3], pixels[cp + 2], pixels[cp + 1], pixels[cp + 0], pixels[cp + 3]);
  assert(pixels[3] == 255 && pixels[cp + 3] == 255);

  // 7) Anti-ghosting and zero-seam AA edge on transparent surface (R3):
  //    - Frame A: crisp alpha=1.0 and alpha=0.5 black bars behind regular kind==6 and arrow/tail kind==6 (pad_w=-99).
  //    - Frame B: full-canvas opaque white backing on transparent surface behind rounded kind==6 -> every pixel
  //      including rounded AA corners must stay alpha==255 (zero 1px dark seam).
  f.flags = FULL; f.serial = serial++;
  f.clear[0] = 0.0f; f.clear[1] = 0.0f; f.clear[2] = 0.0f; f.clear[3] = 0.0f;
  f.instance_count = 0;
  float *bar_solid = quad(0, 48, 86, 128, 2, 0.0f, 0.0f, 0.0f);
  bar_solid[16] = 0.0f; bar_solid[17] = 0.0f; bar_solid[18] = (float)W; bar_solid[19] = (float)H;
  float *bar_half = quad(0, 48, 102, 128, 2, 0.0f, 0.0f, 0.0f);
  bar_half[11] = 0.5f;
  bar_half[16] = 0.0f; bar_half[17] = 0.0f; bar_half[18] = (float)W; bar_half[19] = (float)H;
  float *bar_arrow = quad(0, 48, 184, 128, 2, 0.0f, 0.0f, 0.0f);
  bar_arrow[11] = 0.5f;
  bar_arrow[16] = 0.0f; bar_arrow[17] = 0.0f; bar_arrow[18] = (float)W; bar_arrow[19] = (float)H;
  float *g_card = scene + MB_INST * f.instance_count++;
  fill_test_liquid_glass(g_card, 64, 64, 96, 72, 253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.404f,
                         10.0f, 0.55f, 18.0f, 16.0f, 0.06f, -610.0f, 0);
  g_card[4] = 20.0f;
  float *g_arrow = scene + MB_INST * f.instance_count++;
  fill_test_liquid_glass(g_arrow, 64, 158, 96, 56, 253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.404f,
                         10.0f, 0.55f, 18.0f, 16.0f, 0.06f, -611.0f, 0);
  g_arrow[4] = 16.0f; g_arrow[23] = -99.0f;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int max_step_half = 0, max_step_solid = 0, max_step_arrow = 0;
  for (int y = 98; y < 108; ++y) {
    int p0 = (y * W + 112) * 4, p1 = ((y + 1) * W + 112) * 4;
    int da = abs((int)pixels[p1 + 3] - (int)pixels[p0 + 3]);
    int dr = abs((int)pixels[p1 + 2] - (int)pixels[p0 + 2]);
    if (da > max_step_half) max_step_half = da;
    if (dr > max_step_half) max_step_half = dr;
  }
  for (int y = 82; y < 92; ++y) {
    int p0 = (y * W + 112) * 4, p1 = ((y + 1) * W + 112) * 4;
    int da = abs((int)pixels[p1 + 3] - (int)pixels[p0 + 3]);
    int dr = abs((int)pixels[p1 + 2] - (int)pixels[p0 + 2]);
    if (da > max_step_solid) max_step_solid = da;
    if (dr > max_step_solid) max_step_solid = dr;
  }
  for (int y = 180; y < 190; ++y) {
    int p0 = (y * W + 112) * 4, p1 = ((y + 1) * W + 112) * 4;
    int da = abs((int)pixels[p1 + 3] - (int)pixels[p0 + 3]);
    int dr = abs((int)pixels[p1 + 2] - (int)pixels[p0 + 2]);
    if (da > max_step_arrow) max_step_arrow = da;
    if (dr > max_step_arrow) max_step_arrow = dr;
  }
  int empty_p = (72 * W + 112) * 4;
  int empty_r = pixels[empty_p + 2], empty_g = pixels[empty_p + 1], empty_b = pixels[empty_p + 0], empty_a = pixels[empty_p + 3];

  f.flags = FULL; f.serial = serial++;
  f.clear[0] = 0.0f; f.clear[1] = 0.0f; f.clear[2] = 0.0f; f.clear[3] = 0.0f;
  f.instance_count = 0;
  float *white_bg = quad(0, 0, 0, (float)W, (float)H, 1.0f, 1.0f, 1.0f);
  white_bg[16] = 0.0f; white_bg[17] = 0.0f; white_bg[18] = (float)W; white_bg[19] = (float)H;
  float *g_seam = scene + MB_INST * f.instance_count++;
  fill_test_liquid_glass(g_seam, 144, 92, 96, 72, 253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.404f,
                         10.0f, 0.55f, 18.0f, 16.0f, 0.06f, -612.0f, 0);
  g_seam[4] = 20.0f;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int min_white_a = 255;
  for (int y = 88; y <= 168; ++y) {
    for (int x = 140; x <= 244; ++x) {
      int a = pixels[(y * W + x) * 4 + 3];
      if (a < min_white_a) min_white_a = a;
    }
  }
  printf("clear_glass no_ghost: step_half=%d step_solid=%d step_arrow=%d empty_RGBA=(%u,%u,%u,%u) min_white_a=%d\n",
         max_step_half, max_step_solid, max_step_arrow,
         empty_r, empty_g, empty_b, empty_a, min_white_a);
  assert(max_step_half <= 12);
  assert(max_step_arrow <= 12);
  assert(empty_a > 0 && empty_a < 200);
  assert(empty_r <= empty_a && empty_g <= empty_a && empty_b <= empty_a);
  assert(min_white_a == 255);

  assert(iv_gpu_unbind(gpu, 4, 1) == IV_OK);
}

static void test_clear_liquid_glass_layer_v2(void) {
  // Transparent parent frame (clear alpha = 0) with both:
  // - left half: internal offscreen layer (IV_OP_LAYER_RENDER clears alpha=0) holding kind==6, composited over pure green;
  //   must stay opaque (alpha == 255, no green bleed).
  // - right half: top-level kind==6 directly on the transparent parent background;
  //   must stay translucent (0 < alpha < 255, valid premul), proving saved_clear_bg == 1 was restored after layer_render_encode.
  iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V2,
                     .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER,
                     .backend = IV_GPU_METAL, .epoch = 109,
                     .native.metal = {(__bridge void *)dev, (__bridge void *)injected}};
  assert(iv_gpu_create(&d, &gpu) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
  id<MTLTexture> target = texture(W, H, NULL);
  float layer_inst[MB_INST];
  fill_test_liquid_glass(layer_inst, 48, 64, 96, 48, 253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.404f,
                         1.2f, 0.6f, 14.0f, 18.0f, 0.06f, -606.0f, 0);
  layer_inst[18] = 192.0f; layer_inst[19] = (float)H;
  iv_op lr_op = {
      .kind = IV_OP_LAYER_RENDER,
      .u.layer_render = {.layer = 4000199, .width = 192, .height = H, .scale = 1.0f,
                         .atlas_generation = 1, .instance_count = 1, .instances = layer_inst},
  };
  f = (iv_frame){
      .struct_size = sizeof(f), .abi_version = IV_WIRE_V2,
      .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER,
      .flags = FULL, .epoch = 109, .surface = 1, .generation = 1, .serial = 1, .atlas_generation = 1,
      .width = W, .height = H, .logical_width = W, .logical_height = H, .scale = 1,
      .clear = {0.0f, 0.0f, 0.0f, 0.0f}, .op_count = 1, .ops_first_seq = 1, .ops = &lr_op,
  };
  f.instance_count = 0;
  float *green = quad(0, 0, 0, 192.0f, (float)H, 0.0f, 1.0f, 0.0f);
  green[16] = 0.0f; green[17] = 0.0f; green[18] = (float)W; green[19] = (float)H;
  float *lay = quad(4, 0, 0, 192.0f, (float)H, 1.0f, 1.0f, 1.0f);
  lay[12] = 0.0f; lay[13] = 0.0f; lay[14] = 1.0f; lay[15] = 1.0f;
  lay[16] = 0.0f; lay[17] = 0.0f; lay[18] = (float)W; lay[19] = (float)H;
  lay[20] = (float)MB_LAYER_TEX + 4000199.0f;
  fill_test_liquid_glass(scene + MB_INST * f.instance_count++, 240, 64, 96, 48,
                         253.0f / 255.0f, 252.0f / 255.0f, 253.0f / 255.0f, 0.404f,
                         1.2f, 0.6f, 14.0f, 18.0f, 0.06f, -607.0f, 0);
  iv_gpu_lease lease;
  id<MTLCommandBuffer> cb = [injected commandBuffer];
  assert(submit(cb, target, nil, &lease) == IV_OK);
  frame_done(cb, lease);
  read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  int lp = (88 * W + 96) * 4;
  int rp = (88 * W + 288) * 4;
  printf("clear_glass transparent parent: internal layer over green RGBA=(%u,%u,%u,%u), top-level clear RGBA=(%u,%u,%u,%u)\n",
         pixels[lp + 2], pixels[lp + 1], pixels[lp + 0], pixels[lp + 3],
         pixels[rp + 2], pixels[rp + 1], pixels[rp + 0], pixels[rp + 3]);
  assert(pixels[lp + 3] == 255);
  assert(abs((int)pixels[lp + 1] - (int)pixels[lp + 2]) <= 4);
  assert(pixels[rp + 3] > 0 && pixels[rp + 3] < 255);
  assert(pixels[rp + 2] <= pixels[rp + 3] && pixels[rp + 1] <= pixels[rp + 3] && pixels[rp + 0] <= pixels[rp + 3]);
  assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
  assert(iv_gpu_destroy(gpu) == IV_OK);
  gpu = NULL;
}

static void fill_test_prog_frost(float *p, float x, float y, float w, float h, float r_tl, float r_tr,
                                 float cr, float cg, float cb, float ca, float blur, float sat, float tid) {
  memset(p, 0, MB_INST * sizeof(float));
  p[0] = x; p[1] = y; p[2] = w; p[3] = h;
  p[4] = 0.0f;
  p[5] = 5.0f;
  p[6] = sat;
  p[7] = blur;
  p[8] = cr; p[9] = cg; p[10] = cb; p[11] = ca;
  p[15] = 1.0f;
  p[16] = 0.0f; p[17] = 0.0f; p[18] = (float)W; p[19] = (float)H;
  p[20] = tid;
  p[22] = -1.0f; // progressive kind 5
  p[36] = r_tl; p[37] = r_tr; p[38] = 0.0f; p[39] = 0.0f;
  p[54] = y + h; p[55] = h; // bottom fade over full height h
}

static void test_clear_progressive_frost(void) {
  assert(iv_gpu_bind(gpu, 5, 1) == IV_OK);
  id<MTLTexture> target = texture(W, H, NULL);
  id<MTLTexture> ref_target = texture(W, H, NULL);
  uint8_t *ref_pixels = calloc(4 * W * H, 1);
  assert(ref_pixels != NULL);
  iv_gpu_lease lease;
  uint32_t serial = 1;

  // 1) Empty transparent surface under progressive kind==5 -> RGBA=(0,0,0,0) across entire band
  f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V1, .flags = FULL,
      .epoch = 2, .surface = 5, .generation = 1, .serial = serial++, .atlas_generation = 1,
      .width = W, .height = H, .logical_width = W, .logical_height = H, .scale = 1,
      .clear = {0.0f, 0.0f, 0.0f, 0.0f}};
  f.instance_count = 1;
  fill_test_prog_frost(scene, 0, 0, (float)W, 80, 20, 20, 0, 0, 0, 0, 16.0f, 1.0f, -701.0f);
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int bad_empty = 0;
  for (int y = 0; y < 80; ++y) {
    for (int x = 0; x < W; ++x) {
      int p = (y * W + x) * 4;
      if (pixels[p] || pixels[p + 1] || pixels[p + 2] || pixels[p + 3]) bad_empty++;
    }
  }
  printf("clear_prog_frost empty bad_px=%d sample_RGBA=(%u,%u,%u,%u)\n",
         bad_empty, pixels[(20 * W + 100) * 4 + 2], pixels[(20 * W + 100) * 4 + 1],
         pixels[(20 * W + 100) * 4 + 0], pixels[(20 * W + 100) * 4 + 3]);
  assert(bad_empty == 0);

  // 1a) Top-level transparent replace check: 50%-opaque block under progressive kind==5 must keep
  //     interior alpha near 128 (replace compositing), not ~191 (missing erase pass) or 0 (missing draw / swapped order).
  //     Also check non-progressive kind==5 on transparent surface keeps opaque alpha==255.
  f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
  f.instance_count = 0;
  float *hblk = quad(0, 80, 0, 224, 80, 1.0f, 0.4f, 0.2f);
  hblk[11] = 0.5f;
  hblk[16] = 0; hblk[17] = 0; hblk[18] = (float)W; hblk[19] = (float)H;
  float *hf = scene + MB_INST * f.instance_count++;
  fill_test_prog_frost(hf, 0, 0, (float)W, 80, 0, 0, 0, 0, 0, 0, 8.0f, 1.0f, -705.0f);
  hf[54] = 80.0f; hf[55] = 40.0f;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int top_half_a = pixels[(16 * W + 192) * 4 + 3];
  printf("clear_prog_frost top_replace half_a=%d\n", top_half_a);
  assert(top_half_a >= 124 && top_half_a <= 132);

  f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
  f.instance_count = 0;
  float *npf = scene + MB_INST * f.instance_count++;
  fill_test_prog_frost(npf, 0, 0, (float)W, 80, 0, 0, 0, 0, 0, 0, 12.0f, 1.0f, -706.0f);
  npf[22] = 0.0f; // non-progressive kind 5
  npf[54] = 0.0f; npf[55] = 0.0f;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int nonprog_a = pixels[(24 * W + 192) * 4 + 3];
  printf("clear_prog_frost nonprog_clear_a=%d\n", nonprog_a);
  assert(nonprog_a == 255);

  // 1b) Raw premultiplied BGRA8 validity (r,g,b <= a, zero tolerance) for 3 configs:
  //     zero tint, tint 0xFFFFFF80, and zero tint with saturation=1.3.
  //     Also verifies alpha elevation under saturation=1.3 (a_sat13 > a_plain at blurred red edge)
  //     and opaque white block overlapping top-right rounded corner + fade region (catches dropped upper clamp).
  struct { const char *name; float tr, tg, tb, ta, sat; } premul_cfgs[3] = {
      {"zero_tint", 0.0f, 0.0f, 0.0f, 0.0f, 1.0f},
      {"half_white_tint", 1.0f, 1.0f, 1.0f, 128.0f / 255.0f, 1.0f},
      {"sat_1_3", 0.0f, 0.0f, 0.0f, 0.0f, 1.3f},
  };
  int a_plain = -1, a_sat13 = -1;
  for (int ci = 0; ci < 3; ++ci) {
    f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
    f.instance_count = 0;
    float *r1 = quad(0, 0, 0, 112, 80, 1.0f, 0.0f, 0.0f);
    r1[11] = 0.85f;
    r1[16] = 0; r1[17] = 0; r1[18] = (float)W; r1[19] = (float)H;
    float *r2 = quad(0, 148, 16, 80, 40, 1.0f, 1.0f, 1.0f);
    r2[11] = 160.0f / 255.0f;
    r2[16] = 0; r2[17] = 0; r2[18] = (float)W; r2[19] = (float)H;
    // Opaque white block overlapping top-right rounded corner (r=20) and full vertical fade
    float *r3 = quad(0, (float)(W - 36), 0, 36, 80, 1.0f, 1.0f, 1.0f);
    r3[16] = 0; r3[17] = 0; r3[18] = (float)W; r3[19] = (float)H;
    fill_test_prog_frost(scene + MB_INST * f.instance_count++, 0, 0, (float)W, 80, 20, 20,
                         premul_cfgs[ci].tr, premul_cfgs[ci].tg, premul_cfgs[ci].tb, premul_cfgs[ci].ta,
                         16.0f, premul_cfgs[ci].sat, -710.0f - (float)ci);
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }
    int bad_premul = 0, max_over = 0;
    for (int y = 0; y < 80; ++y) {
      for (int x = 0; x < W; ++x) {
        int p = (y * W + x) * 4;
        int b = pixels[p + 0], gch = pixels[p + 1], r = pixels[p + 2], a = pixels[p + 3];
        int m = r > gch ? (r > b ? r : b) : (gch > b ? gch : b);
        if (m > a) {
          bad_premul++;
          if (m - a > max_over) max_over = m - a;
        }
      }
    }
    int edge_a = pixels[(24 * W + 114) * 4 + 3];
    if (ci == 0) a_plain = edge_a;
    if (ci == 2) a_sat13 = edge_a;
    printf("clear_prog_frost premul %s bad_premul=%d max_over=%d edge_a(114,24)=%d\n",
           premul_cfgs[ci].name, bad_premul, max_over, edge_a);
    assert(bad_premul == 0);
  }
  printf("clear_prog_frost premul sat_alpha_lift a_plain=%d a_sat13=%d\n", a_plain, a_sat13);
  assert(a_sat13 > a_plain);

  // 1c) Sync-dither regression check (raw BGRA8): on the semi-transparent blurred tail of an opaque
  //     white block, synchronized dither on ga and g3 must keep r == g == b == a at every tail pixel.
  f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
  f.instance_count = 0;
  float *wblk = quad(0, 120, 16, 80, 40, 1.0f, 1.0f, 1.0f);
  wblk[16] = 0; wblk[17] = 0; wblk[18] = (float)W; wblk[19] = (float)H;
  fill_test_prog_frost(scene + MB_INST * f.instance_count++, 0, 0, (float)W, 80, 20, 20,
                       0.0f, 0.0f, 0.0f, 0.0f, 16.0f, 1.0f, -715.0f);
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int tail_px = 0, bad_white_tail = 0;
  for (int y = 0; y < 80; ++y) {
    for (int x = 0; x < W; ++x) {
      int p = (y * W + x) * 4;
      int b = pixels[p + 0], gch = pixels[p + 1], r = pixels[p + 2], a = pixels[p + 3];
      if (a > 0 && a < 255) {
        tail_px++;
        if (r != a || gch != a || b != a) bad_white_tail++;
      }
    }
  }
  printf("clear_prog_frost sync_dither white_tail tail_px=%d bad=%d\n", tail_px, bad_white_tail);
  assert(tail_px > 100);
  assert(bad_white_tail == 0);

  // 1d) Flat-region dither proof: empty transparent surface + progressive kind==5 with bottom fade
  //     only on y=40..80 (so fade_r == 1.0, soft_w == 1.0, ps == 1.0 on y=0..40) and flat white tint
  //     ta = 128.5 / 255.0. Exact pre-dither value is ga = g3 = 128.5/255 (midpoint between 8-bit 128 and 129).
  //     With Bayer dither dn in [-63/128, +63/128]/255 active, both 128 and 129 must appear with balanced shares
  //     and zero pixels outside {128, 129}; setting dn = 0 collapses all pixels to one value and fails.
  f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
  f.instance_count = 0;
  float *df = scene + MB_INST * f.instance_count++;
  fill_test_prog_frost(df, 0, 0, (float)W, 80, 0, 0,
                       1.0f, 1.0f, 1.0f, 128.5f / 255.0f, 16.0f, 1.0f, -716.0f);
  df[54] = 80.0f; df[55] = 40.0f; // fade only on bottom half y=40..80 -> top y=0..40 has fade_r=1.0
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int cnt128 = 0, cnt129 = 0, cnt_other = 0, total_flat = 0;
  for (int y = 4; y < 36; ++y) {
    for (int x = 32; x < W - 32; ++x) {
      int p = (y * W + x) * 4;
      int a = pixels[p + 3], r = pixels[p + 2], gch = pixels[p + 1], b = pixels[p + 0];
      total_flat++;
      assert(r == a && gch == a && b == a);
      if (a == 128) cnt128++;
      else if (a == 129) cnt129++;
      else cnt_other++;
    }
  }
  printf("clear_prog_frost flat_dither total=%d cnt128=%d (%.1f%%) cnt129=%d (%.1f%%) other=%d\n",
         total_flat, cnt128, 100.0 * cnt128 / total_flat, cnt129, 100.0 * cnt129 / total_flat, cnt_other);
  assert(cnt_other == 0);
  assert(cnt128 * 100 >= total_flat * 35 && cnt129 * 100 >= total_flat * 35);

  // 2) Transparent partial-request fallback: on clear.a < 1, iv_metal.m forces kept=0 (full redraw);
  //    verify a partial-damage request falls back cleanly and matches a cold full frame pixel-for-pixel,
  //    including a sentinel rect mutated outside damage (fails if partial redraw is mistakenly kept).
  f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
  f.instance_count = 0;
  float *bar1 = quad(0, 40, 24, 240, 4, 0.1f, 0.2f, 0.9f);
  bar1[16] = 0; bar1[17] = 0; bar1[18] = (float)W; bar1[19] = (float)H;
  float *bar2 = quad(0, 40, 42, 240, 4, 0.9f, 0.1f, 0.1f);
  bar2[11] = 0.5f;
  bar2[16] = 0; bar2[17] = 0; bar2[18] = (float)W; bar2[19] = (float)H;
  float *sent = quad(0, 40, 180, 64, 32, 0.2f, 0.8f, 0.2f);
  sent[16] = 0; sent[17] = 0; sent[18] = (float)W; sent[19] = (float)H;
  fill_test_prog_frost(scene + MB_INST * f.instance_count++, 0, 0, (float)W, 80, 20, 20, 0, 0, 0, 0, 16.0f, 1.0f, -702.0f);
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
  }
  // Mutate bar2 inside damage and sentinel outside damage; submit a partial frame covering only the top band
  uint32_t prev_serial = f.serial;
  f.flags = 0; f.base_serial = prev_serial; f.serial = serial++;
  f.damage_count = 1;
  f.damage[0] = (iv_rect){32, 0, 256, 96};
  f.instance_count = 0;
  bar1 = quad(0, 40, 24, 240, 4, 0.1f, 0.2f, 0.9f);
  bar1[16] = 0; bar1[17] = 0; bar1[18] = (float)W; bar1[19] = (float)H;
  bar2 = quad(0, 40, 46, 240, 4, 0.2f, 0.8f, 0.3f);
  bar2[11] = 0.6f;
  bar2[16] = 0; bar2[17] = 0; bar2[18] = (float)W; bar2[19] = (float)H;
  sent = quad(0, 40, 180, 64, 32, 0.9f, 0.1f, 0.8f);
  sent[16] = 0; sent[17] = 0; sent[18] = (float)W; sent[19] = (float)H;
  fill_test_prog_frost(scene + MB_INST * f.instance_count++, 0, 0, (float)W, 80, 20, 20, 0, 0, 0, 0, 16.0f, 1.0f, -702.0f);
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  // Cold full frame of the same scene into ref_target
  f.flags = FULL; f.base_serial = 0; f.damage_count = 0; f.serial = serial++;
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, ref_target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(ref_target, ref_pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int diff_px = 0;
  for (int i = 0; i < W * H; ++i) {
    if (memcmp(pixels + i * 4, ref_pixels + i * 4, 4) != 0) diff_px++;
  }
  printf("clear_prog_frost clear_partial_fallback_vs_cold diff_px=%d\n", diff_px);
  assert(diff_px == 0);

  // 3) In-frame blur/composition layers (kind 14 -> 50%-opaque block -> progressive kind 5 -> kind 15) on a
  //    transparent surface. Both sigma == 0 (slot 6 = 1 composition layer) and sigma > 0 (blur layer) follow
  //    the transparent-frame replace rule:
  //    - Untinted pass: green half matches outside green byte-for-byte, empty gap stays RGBA=(0,0,0,0),
  //      50%-opaque block interior keeps alpha near 128 (replace, not ~191 double-composite), and its sharp
  //      vertical edge blurs across +-1 pt.
  //    - Tinted pass vs no-glass baseline (separates "glass drew" from "glass skipped" even when sigma > 0 blurs
  //      the block edge by itself): block premul RGBA is (0.5, 0.2, 0.1, 0.5) => baseline B - G = -0.1 (-25/255).
  //      Pure blue tint (0, 0, 1, ta=0.5) at fade_r=1 (soft_w=1, sat=1) gives g3 = b4.rgb*(1-ta) + col*ta =
  //      (0.25, 0.10, 0.55) => B - G = +0.45 (~115/255, delta ~140/255 over baseline), and empty gap ga = 0.5 (~128).
  float sigmas[2] = {0.0f, 4.0f};
  for (int si = 0; si < 2; ++si) {
    f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
    f.instance_count = 0;
    // Left opaque green backing (x=0..120, y=0..H)
    float *bg_g = quad(0, 0, 0, 120.0f, (float)H, 0.1f, 0.8f, 0.2f);
    bg_g[16] = 0; bg_g[17] = 0; bg_g[18] = (float)W; bg_g[19] = (float)H;
    // kind 14 layer covering full width, y=0..80
    float *l14 = quad(14, 0, 0, (float)W, 80, 0, 0, 0);
    l14[6] = 1.0f;
    l14[7] = sigmas[si];
    l14[11] = 1.0f;
    l14[16] = 0; l14[17] = 0; l14[18] = (float)W; l14[19] = (float)H;
    // 50%-opaque sharp-edged block inside the layer (x=216..340, y=0..80)
    float *lb = quad(0, 216.0f, 0.0f, 124.0f, 80.0f, 1.0f, 0.4f, 0.2f);
    lb[11] = 0.5f;
    lb[16] = 0; lb[17] = 0; lb[18] = (float)W; lb[19] = (float)H;
    // progressive kind 5 inside the layer (independent negative tid, slot 22 = -1, no tint/rim, full strength on y=0..40)
    float *lg = scene + MB_INST * f.instance_count++;
    fill_test_prog_frost(lg, 0, 0, (float)W, 80, 0, 0,
                         0, 0, 0, 0, 8.0f, 1.0f, -730.0f - (float)si);
    lg[54] = 80.0f; lg[55] = 40.0f;
    // kind 15 pop (opacity 1)
    float *l15 = quad(15, 0, 0, (float)W, 80, 0, 0, 0);
    l15[7] = sigmas[si];
    l15[11] = 1.0f;
    l15[16] = 0; l15[17] = 0; l15[18] = (float)W; l15[19] = (float)H;
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }
    int out_g = ((H - 16) * W + 48) * 4;
    int in_g = (20 * W + 48) * 4;
    int in_e = (20 * W + 164) * 4;
    int half_p = (20 * W + 278) * 4;
    int half_a = pixels[half_p + 3];
    int edge_out_a = pixels[(20 * W + 215) * 4 + 3];
    int edge_in_a = pixels[(20 * W + 217) * 4 + 3];

    // Pass 2: same layer & sigma with pure blue tint (0, 0, 1, alpha 0.5)
    f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
    f.instance_count = 0;
    bg_g = quad(0, 0, 0, 120.0f, (float)H, 0.1f, 0.8f, 0.2f);
    bg_g[16] = 0; bg_g[17] = 0; bg_g[18] = (float)W; bg_g[19] = (float)H;
    l14 = quad(14, 0, 0, (float)W, 80, 0, 0, 0);
    l14[6] = 1.0f; l14[7] = sigmas[si]; l14[11] = 1.0f;
    l14[16] = 0; l14[17] = 0; l14[18] = (float)W; l14[19] = (float)H;
    lb = quad(0, 216.0f, 0.0f, 124.0f, 80.0f, 1.0f, 0.4f, 0.2f);
    lb[11] = 0.5f;
    lb[16] = 0; lb[17] = 0; lb[18] = (float)W; lb[19] = (float)H;
    lg = scene + MB_INST * f.instance_count++;
    fill_test_prog_frost(lg, 0, 0, (float)W, 80, 0, 0,
                         0.0f, 0.0f, 1.0f, 0.5f, 8.0f, 1.0f, -734.0f - (float)si);
    lg[54] = 80.0f; lg[55] = 40.0f;
    l15 = quad(15, 0, 0, (float)W, 80, 0, 0, 0);
    l15[7] = sigmas[si]; l15[11] = 1.0f;
    l15[16] = 0; l15[17] = 0; l15[18] = (float)W; l15[19] = (float)H;
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, ref_target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(ref_target, ref_pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }
    int tint_bg = (int)ref_pixels[half_p + 0] - (int)ref_pixels[half_p + 1];
    int tint_empty_a = ref_pixels[in_e + 3];

    // Pass 3: same layer & sigma with progressive glass omitted (no-glass baseline)
    f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
    f.instance_count = 0;
    bg_g = quad(0, 0, 0, 120.0f, (float)H, 0.1f, 0.8f, 0.2f);
    bg_g[16] = 0; bg_g[17] = 0; bg_g[18] = (float)W; bg_g[19] = (float)H;
    l14 = quad(14, 0, 0, (float)W, 80, 0, 0, 0);
    l14[6] = 1.0f; l14[7] = sigmas[si]; l14[11] = 1.0f;
    l14[16] = 0; l14[17] = 0; l14[18] = (float)W; l14[19] = (float)H;
    lb = quad(0, 216.0f, 0.0f, 124.0f, 80.0f, 1.0f, 0.4f, 0.2f);
    lb[11] = 0.5f;
    lb[16] = 0; lb[17] = 0; lb[18] = (float)W; lb[19] = (float)H;
    l15 = quad(15, 0, 0, (float)W, 80, 0, 0, 0);
    l15[7] = sigmas[si]; l15[11] = 1.0f;
    l15[16] = 0; l15[17] = 0; l15[18] = (float)W; l15[19] = (float)H;
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, ref_target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(ref_target, ref_pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }
    int base_bg = (int)ref_pixels[half_p + 0] - (int)ref_pixels[half_p + 1];
    int tint_delta = tint_bg - base_bg;

    printf("clear_prog_frost inframe_layer sigma=%.0f out_green=(%u,%u,%u,%u) in_green=(%u,%u,%u,%u) in_empty=(%u,%u,%u,%u) half_a=%d edge=(%d,%d) tint_bg=%d base_bg=%d delta=%d tint_empty_a=%d base_empty=(%u,%u,%u,%u)\n",
           sigmas[si],
           pixels[out_g + 2], pixels[out_g + 1], pixels[out_g + 0], pixels[out_g + 3],
           pixels[in_g + 2], pixels[in_g + 1], pixels[in_g + 0], pixels[in_g + 3],
           pixels[in_e + 2], pixels[in_e + 1], pixels[in_e + 0], pixels[in_e + 3],
           half_a, edge_out_a, edge_in_a,
           tint_bg, base_bg, tint_delta, tint_empty_a,
           ref_pixels[in_e + 2], ref_pixels[in_e + 1], ref_pixels[in_e + 0], ref_pixels[in_e + 3]);
    assert(memcmp(pixels + in_g, pixels + out_g, 4) == 0);
    assert(pixels[in_e + 0] == 0 && pixels[in_e + 1] == 0 && pixels[in_e + 2] == 0 && pixels[in_e + 3] == 0);
    assert(half_a >= 124 && half_a <= 132);
    assert(edge_out_a >= 8 && edge_in_a <= 120);
    assert(base_bg <= 4);
    assert(tint_delta >= 70);
    assert(tint_empty_a > 0);
    assert(ref_pixels[in_e + 0] == 0 && ref_pixels[in_e + 1] == 0 && ref_pixels[in_e + 2] == 0 && ref_pixels[in_e + 3] == 0);
  }

  // 4) Opaque-vs-transparent equivalence with tint + rim + saturation=1.3 over full opaque solid backing:
  //    rim at the fade foot keeps the opaque path's edge_a fade (this change does not alter rim math).
  //    Also verifies rim actively lifts pixels near the foot (rim=0 differs by >= 20/255) and that an opaque
  //    surface keeps progressive kind==5 on the non-through path (empty in-frame layer renders opaque black).
  {
    // Pass A: opaque surface (clear.a == 1)
    f.clear[0] = 0.12f; f.clear[1] = 0.22f; f.clear[2] = 0.42f; f.clear[3] = 1.0f;
    f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
    f.instance_count = 0;
    float *bg_op = quad(0, 0, 0, (float)W, (float)H, 0.12f, 0.22f, 0.42f);
    bg_op[16] = 0; bg_op[17] = 0; bg_op[18] = (float)W; bg_op[19] = (float)H;
    float *gp_op = scene + MB_INST * f.instance_count++;
    fill_test_prog_frost(gp_op, 0, 0, (float)W, 80, 0, 0, 0.95f, 0.97f, 1.0f, 0.55f, 16.0f, 1.3f, -740.0f);
    gp_op[12] = 0.25f; gp_op[13] = 0.45f; gp_op[14] = 0.25f;
    gp_op[54] = 80.0f; gp_op[55] = 20.0f;
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, ref_target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(ref_target, ref_pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }

    // Pass B: transparent surface (clear.a == 0) with identical opaque backing + tint + rim + saturation
    f.clear[0] = 0.0f; f.clear[1] = 0.0f; f.clear[2] = 0.0f; f.clear[3] = 0.0f;
    f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
    f.instance_count = 0;
    float *bg_tr = quad(0, 0, 0, (float)W, (float)H, 0.12f, 0.22f, 0.42f);
    bg_tr[16] = 0; bg_tr[17] = 0; bg_tr[18] = (float)W; bg_tr[19] = (float)H;
    float *gp_tr = scene + MB_INST * f.instance_count++;
    fill_test_prog_frost(gp_tr, 0, 0, (float)W, 80, 0, 0, 0.95f, 0.97f, 1.0f, 0.55f, 16.0f, 1.3f, -741.0f);
    gp_tr[12] = 0.25f; gp_tr[13] = 0.45f; gp_tr[14] = 0.25f;
    gp_tr[54] = 80.0f; gp_tr[55] = 20.0f;
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }
    int equiv_max_diff = 0;
    int mid_x = W / 2;
    for (int y = 0; y <= 80; ++y) {
      int p = (y * W + mid_x) * 4;
      for (int c = 0; c < 4; ++c) {
        int d = abs((int)pixels[p + c] - (int)ref_pixels[p + c]);
        if (d > equiv_max_diff) equiv_max_diff = d;
      }
    }

    // Pass C: transparent surface with rim = 0 to prove rim actively lifts near the foot
    uint8_t *norim_pixels = calloc(4 * W * H, 1);
    assert(norim_pixels != NULL);
    f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
    f.instance_count = 0;
    float *bg_nr = quad(0, 0, 0, (float)W, (float)H, 0.12f, 0.22f, 0.42f);
    bg_nr[16] = 0; bg_nr[17] = 0; bg_nr[18] = (float)W; bg_nr[19] = (float)H;
    float *gp_nr = scene + MB_INST * f.instance_count++;
    fill_test_prog_frost(gp_nr, 0, 0, (float)W, 80, 0, 0, 0.95f, 0.97f, 1.0f, 0.55f, 16.0f, 1.3f, -742.0f);
    gp_nr[54] = 80.0f; gp_nr[55] = 20.0f;
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(target, norim_pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }
    int rim_foot_diff = 0;
    for (int y = 76; y < 80; ++y) {
      int p = (y * W + mid_x) * 4;
      for (int c = 0; c < 3; ++c) {
        int d = abs((int)pixels[p + c] - (int)norim_pixels[p + c]);
        if (d > rim_foot_diff) rim_foot_diff = d;
      }
    }
    free(norim_pixels);
    printf("clear_prog_frost opaque_vs_clear_equiv max_diff=%d rim_foot_diff=%d\n",
           equiv_max_diff, rim_foot_diff);
    assert(equiv_max_diff <= 3);
    assert(rim_foot_diff >= 20);

    // Pass D: opaque surface with empty in-frame layer -> progressive kind==5 must NOT take through path
    //         (renders opaque black over green surface, not transparent).
    f.clear[0] = 0.1f; f.clear[1] = 0.8f; f.clear[2] = 0.2f; f.clear[3] = 1.0f;
    f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
    f.instance_count = 0;
    float *ol14 = quad(14, 0, 0, (float)W, 80, 0, 0, 0);
    ol14[6] = 1.0f; ol14[7] = 0.0f; ol14[11] = 1.0f;
    ol14[16] = 0; ol14[17] = 0; ol14[18] = (float)W; ol14[19] = (float)H;
    fill_test_prog_frost(scene + MB_INST * f.instance_count++, 0, 0, (float)W, 80, 0, 0,
                         0, 0, 0, 0, 12.0f, 1.0f, -743.0f);
    float *ol15 = quad(15, 0, 0, (float)W, 80, 0, 0, 0);
    ol15[7] = 0.0f; ol15[11] = 1.0f;
    ol15[16] = 0; ol15[17] = 0; ol15[18] = (float)W; ol15[19] = (float)H;
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }
    int op_p = (24 * W + 192) * 4;
    printf("clear_prog_frost opaque_layer_no_through RGBA=(%u,%u,%u,%u)\n",
           pixels[op_p + 2], pixels[op_p + 1], pixels[op_p + 0], pixels[op_p + 3]);
    assert(pixels[op_p + 3] == 255 && pixels[op_p + 1] <= 4);
  }

  // 5) Opaque surface with a native view's hole (kind 9) in its right half, under a half white progressive band: over the
  //    hole the band's veil alone stays in the canvas, falling to none at its foot, so the view shows under it (opaque, the
  //    hole's nothing was a black band). Beside the hole the canvas stays opaque white. More holes' frosts than
  //    MB_THROUGH in the frame all go through: none takes a place there from other glass.
  //    Unchanged: a hole painted after the band, a hole away from it, and glass that is not progressive (the views
  //    frost none here), each opaque.
  {
    enum { HOLE_BEFORE, HOLE_AFTER, HOLE_AWAY, NOT_PROGRESSIVE, MANY, MANY_BANDS = 18 /* MB_THROUGH + 2 */ };
    const int hx = W * 3 / 4, wx = W / 8;
    for (int pass = HOLE_BEFORE; pass <= MANY; ++pass) {
      f.clear[0] = f.clear[1] = f.clear[2] = f.clear[3] = 1.0f;
      f.flags = FULL; f.serial = serial++; f.base_serial = 0; f.damage_count = 0;
      f.instance_count = 0;
      float *bg = quad(0, 0, 0, W, H, 1.0f, 1.0f, 1.0f);
      bg[16] = 0; bg[17] = 0; bg[18] = (float)W; bg[19] = (float)H;
      const int bands = pass == MANY ? MANY_BANDS : 1;
      const float band_h = pass == MANY ? 8.0f : 80.0f;
      for (int step = 0; step < 2; ++step) {
        if (step == (pass == HOLE_AFTER)) {
          const int hy = pass == HOLE_AWAY ? H - 8 : 0;
          float *hole = quad(9, W / 2, hy, W / 2, H - hy, 1.0f, 1.0f, 1.0f);
          hole[16] = 0; hole[17] = 0; hole[18] = (float)W; hole[19] = (float)H;
        } else {
          for (int k = 0; k < bands; ++k) {
            float *g = scene + MB_INST * f.instance_count++;
            fill_test_prog_frost(g, 0, k * band_h, (float)W, band_h, 0, 0, 1.0f, 1.0f, 1.0f, 0.5f,
                                 pass == MANY ? 1.0f : 8.0f, 1.0f, -750.0f - (float)(pass * 32 + k));
            if (pass == NOT_PROGRESSIVE) g[22] = g[54] = g[55] = 0.0f;
          }
        }
      }
      {
        id<MTLCommandBuffer> cb = [injected commandBuffer];
        assert(submit(cb, target, nil, &lease) == IV_OK);
        frame_done(cb, lease);
        read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
      }
      int top_a = pixels[(0 * W + hx) * 4 + 3], foot_a = pixels[(79 * W + hx) * 4 + 3];
      int beside_a = pixels[(20 * W + wx) * 4 + 3], beside_g = pixels[(20 * W + wx) * 4 + 1];
      printf("prog_frost over a view's hole pass=%d top_a=%d foot_a=%d beside=(%d,%d)\n",
             pass, top_a, foot_a, beside_g, beside_a);
      assert(beside_a == 255 && beside_g >= 254);
      if (pass == HOLE_BEFORE) {
        assert(top_a >= 120 && top_a <= 136 && foot_a <= 4);
        for (int y = 1; y < 80; ++y) {
          const uint8_t *q = pixels + (y * W + hx) * 4;
          assert(q[3] <= q[3 - 4 * W] + 1);
          assert(q[0] <= q[3] && q[1] <= q[3] && q[2] <= q[3]);
        }
      } else if (pass == MANY) {
        for (int k = 0; k < bands; ++k) assert(pixels[((int)(k * band_h) * W + hx) * 4 + 3] <= 136);
      } else if (pass == HOLE_AFTER) {
        assert(top_a == 0);
      } else {
        assert(top_a == 255);
      }
    }
  }

  free(ref_pixels);
  assert(iv_gpu_unbind(gpu, 5, 1) == IV_OK);
}

static float pack_prog_pair(float a, float b) {
  int qa = (int)floorf(fminf(fmaxf(a, 0.0f), 1.0f) * 2047.0f + 0.5f);
  int qb = (int)floorf(fminf(fmaxf(b, 0.0f), 1.0f) * 2047.0f + 0.5f);
  return (float)(qa * 2048 + qb);
}

static void test_progressive_blur_easing(void) {
  // White veil (alpha=1.0, blur=16) over black background: pixel RGB directly measures soft_w * 255.
  // Test Soft (slot 22 = -1.0), EaseOut (0, 0, 0.58, 1), Linear (0, 0, 1, 1), EaseInOut (0.42, 0, 0.58, 1),
  // and verify two different easings in the same frame do not collide in Grab cache.
  assert(iv_gpu_bind(gpu, 5, 1) == IV_OK);
  id<MTLTexture> target = texture(W, H, NULL);
  uint8_t *px = calloc(4 * W * H, 1);
  assert(px != NULL);
  iv_gpu_lease lease = {0};
  uint64_t ser = 900;

  f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V1, .flags = FULL,
      .epoch = 2, .surface = 5, .generation = 1, .serial = ser++, .atlas_generation = 1,
      .width = W, .height = H, .logical_width = W, .logical_height = H, .scale = 1,
      .clear = {0.0f, 0.0f, 0.0f, 1.0f}};
  f.instance_count = 0;
  float *bg = quad(0, 0, 0, (float)W, (float)H, 0.0f, 0.0f, 0.0f);
  bg[16] = 0; bg[17] = 0; bg[18] = (float)W; bg[19] = (float)H;
  // 4 equal columns: Soft, EaseOut, Linear, EaseInOut
  float bw = (float)W / 4.0f;
  float bh = 128.0f;
  float *s0 = scene + MB_INST * f.instance_count++;
  fill_test_prog_frost(s0, 0, 0, bw, bh, 0, 0, 1, 1, 1, 1, 16.0f, 1.0f, -801.0f);
  float *s1 = scene + MB_INST * f.instance_count++;
  fill_test_prog_frost(s1, bw, 0, bw, bh, 0, 0, 1, 1, 1, 1, 16.0f, 1.0f, -802.0f);
  s1[21] = pack_prog_pair(0.0f, 0.0f);
  s1[22] = -2.0f;
  s1[23] = pack_prog_pair(0.58f, 1.0f);
  float *s2 = scene + MB_INST * f.instance_count++;
  fill_test_prog_frost(s2, bw * 2.0f, 0, bw, bh, 0, 0, 1, 1, 1, 1, 16.0f, 1.0f, -803.0f);
  s2[21] = pack_prog_pair(0.0f, 0.0f);
  s2[22] = -2.0f;
  s2[23] = pack_prog_pair(1.0f, 1.0f);
  float *s3 = scene + MB_INST * f.instance_count++;
  fill_test_prog_frost(s3, bw * 3.0f, 0, bw, bh, 0, 0, 1, 1, 1, 1, 16.0f, 1.0f, -804.0f);
  s3[21] = pack_prog_pair(0.42f, 0.0f);
  s3[22] = -2.0f;
  s3[23] = pack_prog_pair(0.58f, 1.0f);

  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, px, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }

  // Sample midpoint r=0.5 (y = 64 -> fade_r = (128 - 64.5) / 128 = 0.4961)
  int my = 64;
  int ibw = (int)bw;
  int r_soft = px[(my * W + ibw / 2) * 4 + 2];
  int r_eout = px[(my * W + ibw + ibw / 2) * 4 + 2];
  int r_lin  = px[(my * W + ibw * 2 + ibw / 2) * 4 + 2];
  int r_eio  = px[(my * W + ibw * 3 + ibw / 2) * 4 + 2];
  printf("prog_easing midpoint (y=%d): soft=%d ease_out=%d linear=%d ease_in_out=%d\n", my, r_soft, r_eout, r_lin, r_eio);
  // Soft: pow(0.5, 0.92)*255 ≈ 134; EaseOut: 0.315*255 ≈ 80; Linear: 0.496*255 ≈ 126; EaseInOut: 0.494*255 ≈ 126
  assert(abs(r_soft - 134) <= 6);
  assert(abs(r_eout - 80) <= 6);
  assert(abs(r_lin - 126) <= 6);
  assert(abs(r_eio - 126) <= 6);
  assert(r_eout + 30 < r_soft);

  // Cache isolation: draw EaseOut at (0,0) right after Soft at (0,0) in same slot position -> must produce EaseOut!
  f.flags = FULL; f.serial = ser++; f.base_serial = 0; f.damage_count = 0;
  f.instance_count = 0;
  bg = quad(0, 0, 0, (float)W, (float)H, 0.0f, 0.0f, 0.0f);
  bg[16] = 0; bg[17] = 0; bg[18] = (float)W; bg[19] = (float)H;
  float *iso = scene + MB_INST * f.instance_count++;
  fill_test_prog_frost(iso, 0, 0, bw, bh, 0, 0, 1, 1, 1, 1, 16.0f, 1.0f, -801.0f);
  iso[21] = pack_prog_pair(0.0f, 0.0f);
  iso[22] = -2.0f;
  iso[23] = pack_prog_pair(0.58f, 1.0f);
  uint8_t *px2 = calloc(4 * W * H, 1);
  assert(px2 != NULL);
  {
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    read_synced_region(target, px2, 4 * W, MTLRegionMake2D(0, 0, W, H));
  }
  int r_iso = px2[(my * W + ibw / 2) * 4 + 2];
  printf("prog_easing cache_isolation: r_iso=%d r_eout=%d\n", r_iso, r_eout);
  assert(abs(r_iso - r_eout) <= 2);

  // Mutation-resistant pure-blur test: high-contrast stripes + transparent tint (alpha=0, sat=1.0),
  // same-coord same-tid HOT frame (NO IV_FULL_RESOURCES so old Grab slot stays live!) vs cold rebuild.
  {
    uint8_t *p_soft = calloc(4 * W * H, 1);
    uint8_t *p_hot  = calloc(4 * W * H, 1);
    uint8_t *p_cold = calloc(4 * W * H, 1);
    assert(p_soft && p_hot && p_cold);

    // Build stripes + transparent pure-blur progressive band (tid = -820)
    auto void (^fill_stripes)(int, float, float, float) = ^(int custom, float x1, float x2, float y2) {
      f.instance_count = 0;
      float *bk = quad(0, 0, 0, (float)W, (float)H, 1.0f, 1.0f, 1.0f);
      bk[16] = 0; bk[17] = 0; bk[18] = (float)W; bk[19] = (float)H;
      for (int y = 0; y < H && f.instance_count < 19; y += 8) {
        float *st = quad(0, 0, (float)y, (float)W, 4.0f, (y / 8) % 2 ? 0.95f : 0.05f, (y / 8) % 2 ? 0.2f : 0.1f, (y / 8) % 2 ? 0.1f : 0.95f);
        st[16] = 0; st[17] = 0; st[18] = (float)W; st[19] = (float)H;
      }
      float *pb = scene + MB_INST * f.instance_count++;
      fill_test_prog_frost(pb, 0, 0, (float)W, (float)H, 0, 0, 0, 0, 0, 0, 18.0f, 1.0f, -820.0f);
      pb[18] = (float)W; pb[19] = (float)H;
      if (custom) {
        pb[21] = pack_prog_pair(x1, 0.0f);
        pb[22] = -2.0f;
        pb[23] = pack_prog_pair(x2, y2);
      }
    };

    // 1) Cold Soft
    f.flags = FULL; f.serial = ser++; f.base_serial = 0; f.damage_count = 0;
    fill_stripes(0, 0.0f, 0.0f, 0.0f);
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(target, p_soft, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }

    // 2) Hot EaseOut (same tid, same box, NO IV_FULL_RESOURCES -> keeps Grab cache!)
    f.flags = 0; f.base_serial = f.serial; f.serial = ser++; f.damage_count = 1;
    f.damage[0] = (iv_rect){0, 0, W, H};
    fill_stripes(1, 0.0f, 0.58f, 1.0f);
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(target, p_hot, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }

    // 3) Cold EaseOut
    f.flags = FULL; f.serial = ser++; f.base_serial = 0; f.damage_count = 0;
    fill_stripes(1, 0.0f, 0.58f, 1.0f);
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(target, p_cold, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }

    int max_hot_diff = 0;
    int soft_vs_eout_px = 0;
    for (int i = 0; i < W * H; i++) {
      int o = i * 4;
      int dh = abs((int)p_hot[o + 2] - (int)p_cold[o + 2]);
      int dhg = abs((int)p_hot[o + 1] - (int)p_cold[o + 1]);
      int dhb = abs((int)p_hot[o + 0] - (int)p_cold[o + 0]);
      if (dh > max_hot_diff) max_hot_diff = dh;
      if (dhg > max_hot_diff) max_hot_diff = dhg;
      if (dhb > max_hot_diff) max_hot_diff = dhb;
      if (abs((int)p_soft[o + 2] - (int)p_cold[o + 2]) > 2 ||
          abs((int)p_soft[o + 1] - (int)p_cold[o + 1]) > 2 ||
          abs((int)p_soft[o + 0] - (int)p_cold[o + 0]) > 2) {
        soft_vs_eout_px++;
      }
    }
    printf("prog_easing pure_blur: max_hot_vs_cold=%d soft_vs_eout_px=%d\n", max_hot_diff, soft_vs_eout_px);
    assert(max_hot_diff <= 1);
    assert(soft_vs_eout_px > 1000);

    // 4) Single-coord hot cache mutation kill: pre-warm Linear (0,0,1,1), then mutate one coord at a time
    //    (x1: 0->1, y1: 0->1, x2: 1->0, y2: 1->0) without clearing Grab slot.
    auto void (^fill_stripes_cb)(float, float, float, float) = ^(float x1, float y1, float x2, float y2) {
      f.instance_count = 0;
      float *bk = quad(0, 0, 0, (float)W, (float)H, 1.0f, 1.0f, 1.0f);
      bk[16] = 0; bk[17] = 0; bk[18] = (float)W; bk[19] = (float)H;
      for (int y = 0; y < H && f.instance_count < 19; y += 8) {
        float *st = quad(0, 0, (float)y, (float)W, 4.0f, (y / 8) % 2 ? 0.95f : 0.05f, (y / 8) % 2 ? 0.2f : 0.1f, (y / 8) % 2 ? 0.1f : 0.95f);
        st[16] = 0; st[17] = 0; st[18] = (float)W; st[19] = (float)H;
      }
      float *pb = scene + MB_INST * f.instance_count++;
      fill_test_prog_frost(pb, 0, 0, (float)W, (float)H, 0, 0, 0, 0, 0, 0, 18.0f, 1.0f, -820.0f);
      pb[18] = (float)W; pb[19] = (float)H;
      pb[21] = pack_prog_pair(x1, y1);
      pb[22] = -2.0f;
      pb[23] = pack_prog_pair(x2, y2);
    };
    const float single_cb[4][4] = {
      {1.0f, 0.0f, 1.0f, 1.0f},
      {0.0f, 1.0f, 1.0f, 1.0f},
      {0.0f, 0.0f, 0.0f, 1.0f},
      {0.0f, 0.0f, 1.0f, 0.0f},
    };
    const char *single_lbl[4] = {"x1", "y1", "x2", "y2"};
    uint8_t *p_lin = calloc(4 * W * H, 1);
    assert(p_lin != NULL);
    f.flags = FULL; f.serial = ser++; f.base_serial = 0; f.damage_count = 0;
    fill_stripes_cb(0.0f, 0.0f, 1.0f, 1.0f);
    {
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      frame_done(cb, lease);
      read_synced_region(target, p_lin, 4 * W, MTLRegionMake2D(0, 0, W, H));
    }
    for (int k = 0; k < 4; k++) {
      // Reset cache to Linear, then hot-switch to single_cb[k]
      f.flags = FULL; f.serial = ser++; f.base_serial = 0; f.damage_count = 0;
      fill_stripes_cb(0.0f, 0.0f, 1.0f, 1.0f);
      {
        id<MTLCommandBuffer> cb = [injected commandBuffer];
        assert(submit(cb, target, nil, &lease) == IV_OK);
        frame_done(cb, lease);
      }
      f.flags = 0; f.base_serial = f.serial; f.serial = ser++; f.damage_count = 1;
      f.damage[0] = (iv_rect){0, 0, W, H};
      fill_stripes_cb(single_cb[k][0], single_cb[k][1], single_cb[k][2], single_cb[k][3]);
      {
        id<MTLCommandBuffer> cb = [injected commandBuffer];
        assert(submit(cb, target, nil, &lease) == IV_OK);
        frame_done(cb, lease);
        read_synced_region(target, p_hot, 4 * W, MTLRegionMake2D(0, 0, W, H));
      }
      f.flags = FULL; f.serial = ser++; f.base_serial = 0; f.damage_count = 0;
      fill_stripes_cb(single_cb[k][0], single_cb[k][1], single_cb[k][2], single_cb[k][3]);
      {
        id<MTLCommandBuffer> cb = [injected commandBuffer];
        assert(submit(cb, target, nil, &lease) == IV_OK);
        frame_done(cb, lease);
        read_synced_region(target, p_cold, 4 * W, MTLRegionMake2D(0, 0, W, H));
      }
      int mdiff = 0, lin_diff_px = 0;
      for (int i = 0; i < W * H; i++) {
        int o = i * 4;
        for (int ch = 0; ch < 3; ch++) {
          int d = abs((int)p_hot[o + ch] - (int)p_cold[o + ch]);
          if (d > mdiff) mdiff = d;
        }
        if (abs((int)p_lin[o + 2] - (int)p_cold[o + 2]) > 2 ||
            abs((int)p_lin[o + 1] - (int)p_cold[o + 1]) > 2 ||
            abs((int)p_lin[o + 0] - (int)p_cold[o + 0]) > 2) {
          lin_diff_px++;
        }
      }
      printf("prog_easing single_coord[%s]: max_hot_vs_cold=%d lin_diff_px=%d\n", single_lbl[k], mdiff, lin_diff_px);
      assert(mdiff <= 1);
      assert(lin_diff_px > 200);
    }
    free(p_lin);
    free(p_soft); free(p_hot); free(p_cold);
  }

  free(px);
  free(px2);
}

static void test_clear_progressive_frost_layer_v2(void) {
  // Standalone offscreen layer path: iv_metal.m executes IV_OP_LAYER_RENDER before setting top-level at_clear_bg,
  // so the left half proves standalone rendered offscreen layers keep progressive kind==5 opaque (alpha==255),
  // while the right half proves top-level progressive kind==5 on transparent clear stays RGBA=(0,0,0,0).
  // (This does not directly guard at_clear_bg reset when already 1 inside apple_render.m's layer_render_encode.)
  iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V2,
                     .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER,
                     .backend = IV_GPU_METAL, .epoch = 110,
                     .native.metal = {(__bridge void *)dev, (__bridge void *)injected}};
  assert(iv_gpu_create(&d, &gpu) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
  id<MTLTexture> target = texture(W, H, NULL);
  float layer_inst[MB_INST];
  fill_test_prog_frost(layer_inst, 0, 0, 192, 80, 0, 0, 0, 0, 0, 0, 16.0f, 1.0f, -703.0f);
  layer_inst[18] = 192.0f; layer_inst[19] = (float)H;
  iv_op lr_op = {
      .kind = IV_OP_LAYER_RENDER,
      .u.layer_render = {.layer = 4000201, .width = 192, .height = H, .scale = 1.0f,
                         .atlas_generation = 1, .instance_count = 1, .instances = layer_inst},
  };
  f = (iv_frame){
      .struct_size = sizeof(f), .abi_version = IV_WIRE_V2,
      .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER,
      .flags = FULL, .epoch = 110, .surface = 1, .generation = 1, .serial = 1, .atlas_generation = 1,
      .width = W, .height = H, .logical_width = W, .logical_height = H, .scale = 1,
      .clear = {0.0f, 0.0f, 0.0f, 0.0f}, .op_count = 1, .ops_first_seq = 1, .ops = &lr_op,
  };
  f.instance_count = 0;
  float *green = quad(0, 0, 0, 192.0f, (float)H, 0.0f, 1.0f, 0.0f);
  green[16] = 0.0f; green[17] = 0.0f; green[18] = (float)W; green[19] = (float)H;
  float *lay = quad(4, 0, 0, 192.0f, (float)H, 1.0f, 1.0f, 1.0f);
  lay[12] = 0.0f; lay[13] = 0.0f; lay[14] = 1.0f; lay[15] = 1.0f;
  lay[16] = 0.0f; lay[17] = 0.0f; lay[18] = (float)W; lay[19] = (float)H;
  lay[20] = (float)MB_LAYER_TEX + 4000201.0f;
  fill_test_prog_frost(scene + MB_INST * f.instance_count++, 200, 0, 180, 80, 0, 0, 0, 0, 0, 0, 16.0f, 1.0f, -704.0f);
  iv_gpu_lease lease;
  id<MTLCommandBuffer> cb = [injected commandBuffer];
  assert(submit(cb, target, nil, &lease) == IV_OK);
  frame_done(cb, lease);
  read_synced_region(target, pixels, 4 * W, MTLRegionMake2D(0, 0, W, H));
  int lp = (20 * W + 96) * 4;
  int rp = (20 * W + 280) * 4;
  printf("clear_prog_frost standalone_layer over green RGBA=(%u,%u,%u,%u), top-level clear RGBA=(%u,%u,%u,%u)\n",
         pixels[lp + 2], pixels[lp + 1], pixels[lp + 0], pixels[lp + 3],
         pixels[rp + 2], pixels[rp + 1], pixels[rp + 0], pixels[rp + 3]);
  // Internal layer stays opaque (baseline behavior: black opaque alpha==255, no green bleed)
  assert(pixels[lp + 3] == 255);
  assert(pixels[lp + 1] <= 4);
  // Top-level progressive frost on transparent parent stays RGBA=(0,0,0,0)
  assert(pixels[rp + 0] == 0 && pixels[rp + 1] == 0 && pixels[rp + 2] == 0 && pixels[rp + 3] == 0);
  assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
  assert(iv_gpu_destroy(gpu) == IV_OK);
  gpu = NULL;
}

@interface IVNoEncoder : NSObject
@end
@implementation IVNoEncoder
- (id<MTLCommandQueue>)commandQueue { return injected; }
- (MTLCommandBufferStatus)status { return MTLCommandBufferStatusNotEnqueued; }
- (BOOL)retainedReferences { return YES; }
- (id<MTLRenderCommandEncoder>)renderCommandEncoderWithDescriptor:(MTLRenderPassDescriptor *)desc { return nil; }
@end

static void test_limits(void) {
  assert(iv_gpu_bind(gpu, 3, 2) == IV_OK);
  id<MTLTexture> target = texture(W, H, NULL);
  f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V1, .flags = FULL,
      .epoch = 2, .surface = 3, .generation = 2, .serial = 1, .atlas_generation = 1,
      .width = W, .height = H, .logical_width = W, .logical_height = H, .scale = 1,
      .clear = {0, 0, 0, 1}};
  iv_gpu_lease lease = {0};
  assert(submit((id)[IVNoEncoder new], target, nil, &lease) == IV_NEED_FULL);
  assert(!lease.serial);
  f.update_count = 1;
  f.updates[0] = (iv_update){IV_ATLAS_MASK, IV_R8, {0, 0, 1, 1}, 1, glyph};
  assert(submit((id)[IVNoEncoder new], target, nil, &lease) == IV_NEED_FULL);
  assert(!lease.serial);
  f.update_count = 256;
  for (int j = 0; j < 2; ++j) {
    for (int i = 0; i < 256; ++i)
      f.updates[i] = (iv_update){1 + 256 * j + i, IV_BGRA8_PREMUL, {0, 0, 1, 1}, 4, image};
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    frame_done(cb, lease);
    f.flags = IV_FULL_FRAME;
    ++f.serial;
  }
  f.update_count = 1;
  f.updates[0].id = 513;
  assert(submit([injected commandBuffer], target, nil, &lease) == IV_LIMIT);
  f.update_count = 2;
  f.updates[1] = f.updates[0];
  f.updates[0] = (iv_update){.id = 1, .format = IV_DROP};
  id<MTLCommandBuffer> cb = [injected commandBuffer];
  assert(submit(cb, target, nil, &lease) == IV_OK);
  frame_done(cb, lease);
  assert(iv_gpu_unbind(gpu, 3, 2) == IV_OK);
  puts("nil encoder, same serial retry, 512/513 resources and drop: ok");
}

void iv_test_budget(iv_gpu *gpu);

static void consume(unsigned epoch) {
  start(epoch);
  assert(iv_gpu_unbind(gpu, 1, 7) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, epoch) == IV_OK);
  iv_base base = {epoch, epoch, 0, 1, 0, 0};
  id<MTLTexture> target = texture(W, H, NULL);
  uint32_t length;
  while (fread(&length, sizeof(length), 1, stdin)) @autoreleasepool {
    assert(length <= sizeof(packet) && fread(packet, 1, length, stdin) == length);
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_pass pass = {.struct_size = sizeof(pass), .backend = IV_GPU_METAL, .surface = 1,
        .native.metal = {(__bridge void *)cb, (__bridge void *)target, NULL}};
    iv_gpu_lease l;
    assert(iv_gpu_encode(gpu, &pass, packet, length, &l) == IV_OK);
    assert(cb.status == MTLCommandBufferStatusNotEnqueued);
    uint8_t hash[CC_SHA256_DIGEST_LENGTH] = {0};
    if (epoch != 1 || l.serial != 3) {
      sync_managed_target(cb, target);
      commit_and_wait(cb);
      f.struct_size = sizeof(f);
      assert(iv_wire_decode(packet, length, &base, &f, scene, sizeof(scene) / sizeof(float)) == IV_OK);
      base.serial = f.serial;
      base.atlas_generation = f.atlas_generation;
      for (unsigned j = 0; j < f.update_count; ++j) {
        iv_update u = f.updates[j];
        iv_rect r = u.rect;
        if (u.id == IV_ATLAS_MASK) {
          assert(mb_atlas_upload(0, r.x, r.y, r.width, r.height, u.pixels));
        } else {
          assert(u.id == 42 && u.format == IV_BGRA8_PREMUL);
          if (f.flags & IV_FULL_RESOURCES) photo = texture(r.width, r.height, u.pixels);
          else [photo replaceRegion:MTLRegionMake2D(r.x, r.y, r.width, r.height) mipmapLevel:0
                          withBytes:u.pixels bytesPerRow:4 * r.width];
        }
      }
      compare("host", target, stderr);
      int ink[2] = {0};
      for (int y = 0; y < H; ++y)
        for (int x = 0; x < 110; ++x) ink[x >= 54] += pixels[(W * y + x) * 4 + 1] > 64;
      int initial = epoch == 1 && l.serial == 1;
      assert(ink[0] > 8 && (initial ? !ink[1] : ink[1] > 8));
      assert(pixels[(W * 56 + 164) * 4 + (initial ? 2 : 0)] > 128);
      CC_SHA256(pixels, BYTES, hash);
    }
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(iv_gpu_retire(gpu, &l) == IV_STALE);
    assert(fwrite(hash, 1, sizeof(hash), stdout) == sizeof(hash));
  }
  assert(feof(stdin) && iv_gpu_destroy(gpu) == IV_OK);
}

typedef struct {
  uint32_t version, count, flags, gpu3d_caps;
  uint64_t epoch, instance, ops_applied, content_lost, fail_total;
  uint32_t reason[IV_REPORT_MAX_RECORDS], seq[IV_REPORT_MAX_RECORDS],
           layer[IV_REPORT_MAX_RECORDS], aux[IV_REPORT_MAX_RECORDS];
} ParsedReport;

static uint32_t r32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t r64_le(const uint8_t *p) { return (uint64_t)r32_le(p) | ((uint64_t)r32_le(p + 4) << 32); }

static int take_report(iv_gpu *g, ParsedReport *out) {
  uint8_t buf[IV_REPORT_MAX];
  size_t n = iv_gpu_take_report(g, buf, sizeof(buf));
  if (!n) return 0;
  assert(n >= IV_REPORT_HEADER_BYTES && n <= IV_REPORT_MAX);
  out->version = r32_le(buf + 0);
  out->count = r32_le(buf + 4);
  out->flags = r32_le(buf + 8);
  out->gpu3d_caps = r32_le(buf + 12);
  out->epoch = r64_le(buf + 16);
  out->instance = r64_le(buf + 24);
  out->ops_applied = r64_le(buf + 32);
  out->content_lost = r64_le(buf + 40);
  out->fail_total = r64_le(buf + 48);
  assert(out->version == IV_REPORT_V3 && out->count <= IV_REPORT_MAX_RECORDS &&
         n == IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * out->count);
  for (uint32_t i = 0; i < out->count; ++i) {
    const uint8_t *p = buf + IV_REPORT_HEADER_BYTES + IV_REPORT_RECORD_BYTES * i;
    out->reason[i] = r32_le(p + 0);
    out->seq[i] = r32_le(p + 4);
    out->layer[i] = r32_le(p + 8);
    out->aux[i] = r32_le(p + 12);
  }
  return 1;
}

extern int iv_gpu_test_check_invariants(iv_gpu *gpu);
extern uint64_t iv_gpu_test_ops_applied(iv_gpu *gpu);
extern size_t iv_gpu_test_total_bytes(iv_gpu *gpu);
extern int iv_gpu_test_has_program(iv_gpu *gpu, uint32_t id);
extern int iv_gpu_test_has_layer(iv_gpu *gpu, uint32_t id);
extern int iv_gpu_test_glass_valid_for_layer(uint32_t layer_id);
extern void iv_gpu_test_force_next_retire_error(void);
extern uint32_t iv_gpu_test_quota_stops(void);
extern void iv_gpu_test_reset_quota_stops(void);
extern void iv_gpu_test_g3d_stats(iv_gpu *gpu, uint32_t *bufs, uint32_t *samps, uint32_t *pipes,
                                  uint32_t *rts, uint64_t *live_bytes, uint64_t *staging_bytes,
                                  uint64_t *pending_destroy_bytes);
extern void iv_test_budget_raised(iv_gpu *gpu);

static void check_invariants(iv_gpu *g) {
  assert(iv_gpu_test_check_invariants(g));
}

static void test_shaders_v2(void) {
  iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V2,
                     .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER,
                     .backend = IV_GPU_METAL, .epoch = 100,
                     .native.metal = {(__bridge void *)dev, (__bridge void *)injected}};
  assert(iv_gpu_create(&d, &gpu) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
  check_invariants(gpu);

  static const char msl_u8[] =
      "float4 invar_frag(float2 uv) {\n"
      "  float4 u0 = invar_u(0);\n"
      "  return float4(saturate(uv.x * u0.x + 0.1), saturate(uv.y * u0.z), u0.y, 1.0);\n"
      "}";
  static const char msl_f16_write[] =
      "float4 invar_frag(float2 uv) {\n"
      "  return float4(uv.x * 2.0 - 0.5, uv.y * 1.5 - 0.25, 0.25, 1.0);\n"
      "}";
  static const char msl_f16_read[] =
      "float4 invar_frag(float2 uv) {\n"
      "  float4 s = invar_tex0(uv);\n"
      "  return float4(saturate(s.r * 0.5 + 0.25), saturate(s.g * 0.5 + 0.25), s.b, 1.0);\n"
      "}";
  static const char msl_checker[] =
      "float4 invar_frag(float2 uv) {\n"
      "  int cx = int(floor(uv.x * 32.0));\n"
      "  int cy = int(floor(uv.y * 32.0));\n"
      "  float c = ((cx + cy) & 1) ? 1.0 : 0.0;\n"
      "  return float4(c, 1.0 - c, 0.5, 1.0);\n"
      "}";
  static const char msl_bad[] = "float4 invar_frag(float2 uv) { return THIS_DOES_NOT_COMPILE; }";

  for (int i = 0; i < (int)sizeof(image); ++i) image[i] = (i % 4 == 3) ? 255 : (uint8_t)(i * 19 + 7);
  photo = texture(32, 32, image);
  id<MTLTexture> target = texture(W, H, NULL);
  uint64_t next_seq = 1;
  ParsedReport rep = {0};

  // 1) Remote BGRA8 shader + uniforms vs standalone mb_host_shader_run (pixel-exact).
  const double u_d[3] = {0.6, 0.4, 0.9};
  assert(mb_host_shader_create(1, msl_u8, "", "") == 1);
  assert(mb_host_shader_run(1, 4000001, 128, 96, u_d, 3, NULL, 0, 0) == 1);

  iv_op ops_u8[2] = {
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 1, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl_u8) - 1), .source = msl_u8}},
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 1, .layer = 4000001, .width = 128, .height = 96, .flags = 0,
                        .uniform_count = 3, .uniforms = {0.6f, 0.4f, 0.9f}}},
  };
  f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V2,
                 .capabilities = IV_CAP_SHADER, .flags = FULL,
                 .epoch = 100, .surface = 1, .generation = 1, .serial = 1, .atlas_generation = 1,
                 .width = W, .height = H, .logical_width = W / 2, .logical_height = H / 2, .scale = 2,
                 .clear = {0.1f, 0.1f, 0.1f, 1}, .update_count = 1,
                 .updates = {{42, IV_BGRA8_PREMUL, {0, 0, 32, 32}, sizeof(image), image}},
                 .op_count = 2, .ops_first_seq = next_seq, .ops = ops_u8};
  next_seq += 2;
  float *p = quad(4, 10, 10, 64, 48, 1, 1, 1);
  p[14] = p[15] = 1;
  p[20] = (float)(MB_LAYER_TEX + 4000001);
  draw("remote-shader-u8", target);
  assert(take_report(gpu, &rep) && rep.ops_applied == 2 && rep.count == 0 && rep.instance != 0);
  uint64_t dev_instance = rep.instance;
  (void)dev_instance;
  assert(!take_report(gpu, &rep));
  check_invariants(gpu);

  // 2) Float16 intermediate target (negative/HDR values preserved) vs standalone.
  assert(mb_host_shader_create(2, msl_f16_write, "", "") == 1);
  assert(mb_host_shader_create(3, msl_f16_read, "", "") == 1);
  assert(mb_host_shader_run(2, 4000002, 64, 64, NULL, 0, NULL, 0, 1) == 1);
  const int32_t in_f16[1] = {MB_LAYER_TEX + 4000002};
  assert(mb_host_shader_run(3, 4000003, 64, 64, NULL, 0, in_f16, 1, 0) == 1);

  iv_op ops_f16[4] = {
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 2, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl_f16_write) - 1), .source = msl_f16_write}},
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 3, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl_f16_read) - 1), .source = msl_f16_read}},
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 2, .layer = 4000002, .width = 64, .height = 64, .flags = IV_SHADER_FLAG_FLOAT16}},
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 3, .layer = 4000003, .width = 64, .height = 64, .flags = 0,
                        .inputs = {MB_LAYER_TEX + 4000002, 0, 0, 0}}},
  };
  f.flags = IV_FULL_FRAME;
  ++f.serial;
  f.update_count = 0;
  f.op_count = 4;
  f.ops_first_seq = next_seq;
  next_seq += 4;
  f.ops = ops_f16;
  f.instance_count = 0;
  p = quad(4, 20, 20, 64, 64, 1, 1, 1);
  p[14] = p[15] = 1;
  p[20] = (float)(MB_LAYER_TEX + 4000003);
  draw("remote-shader-f16", target);
  assert(take_report(gpu, &rep) && rep.ops_applied == 6 && rep.count == 0);
  check_invariants(gpu);

  // 3) Mipmaps target sampled at LOD 2.0 vs standalone (first create without mipmaps to verify mipmap-mismatch rebuild).
  assert(mb_host_shader_create(4, msl_checker, "", "") == 1);
  assert(mb_host_shader_create(5, k_msl_lod, "", "") == 1);
  assert(mb_host_shader_run(4, 4000004, 64, 64, NULL, 0, NULL, 0, 2) == 1);
  const int32_t in_mip[1] = {MB_LAYER_TEX + 4000004};
  assert(mb_host_shader_run(5, 4000005, 64, 64, NULL, 0, in_mip, 1, 0) == 1);

  iv_op ops_nomip_first[3] = {
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 4, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl_checker) - 1), .source = msl_checker}},
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 5, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(k_msl_lod) - 1), .source = k_msl_lod}},
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 4, .layer = 4000004, .width = 64, .height = 64, .flags = 0}},
  };
  ++f.serial;
  f.op_count = 3;
  f.ops_first_seq = next_seq;
  next_seq += 3;
  f.ops = ops_nomip_first;
  f.instance_count = 0;
  iv_gpu_lease pre_mip = {0};
  id<MTLCommandBuffer> pre_cb = [injected commandBuffer];
  assert(submit(pre_cb, target, nil, &pre_mip) == IV_OK);
  commit_and_wait(pre_cb);
  assert(iv_gpu_retire(gpu, &pre_mip) == IV_OK);
  assert(take_report(gpu, &rep) && rep.ops_applied == 9 && rep.count == 0);
  check_invariants(gpu);

  iv_op ops_mips[2] = {
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 4, .layer = 4000004, .width = 64, .height = 64, .flags = IV_SHADER_FLAG_MIPMAPS}},
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 5, .layer = 4000005, .width = 64, .height = 64, .flags = 0,
                        .inputs = {MB_LAYER_TEX + 4000004, 0, 0, 0}}},
  };
  ++f.serial;
  f.op_count = 2;
  f.ops_first_seq = next_seq;
  next_seq += 2;
  f.ops = ops_mips;
  f.instance_count = 0;
  p = quad(4, 30, 30, 64, 64, 1, 1, 1);
  p[14] = p[15] = 1;
  p[20] = (float)(MB_LAYER_TEX + 4000005);
  draw("remote-shader-mips", target);
  assert(take_report(gpu, &rep) && rep.ops_applied == 11 && rep.count == 0);
  check_invariants(gpu);

  // 4) Compile failure (including invalid UTF-8 and replacing an existing program) does not fail packet;
  //    old program is removed (kills D15); report records failures; missing layer draws nothing.
  static const char msl_bad_utf8[] = "\xff\xfe\xfd";
  iv_op ops_bad[4] = {
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 99, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl_bad) - 1), .source = msl_bad}},
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 98, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl_bad_utf8) - 1), .source = msl_bad_utf8}},
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 99, .layer = 4000006, .width = 32, .height = 32}},
      // Replace existing valid program 5 with bad source -> must remove program 5!
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 5, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl_bad) - 1), .source = msl_bad}},
  };
  ++f.serial;
  f.op_count = 4;
  f.ops_first_seq = next_seq;
  next_seq += 4;
  f.ops = ops_bad;
  f.instance_count = 0;
  p = quad(4, 10, 10, 32, 32, 1, 1, 1);
  p[14] = p[15] = 1;
  p[20] = (float)(MB_LAYER_TEX + 4000006);
  draw("remote-shader-compile-fail", target);
  assert(take_report(gpu, &rep) && rep.ops_applied == 15 && rep.count == 4);
  assert(rep.reason[0] == IV_OP_FAIL_COMPILE && rep.aux[0] == 99 && rep.seq[0] == 12);
  assert(rep.reason[1] == IV_OP_FAIL_COMPILE && rep.aux[1] == 98 && rep.seq[1] == 13);
  assert(rep.reason[2] == IV_OP_FAIL_PROGRAM_MISSING && rep.aux[2] == 99 && rep.layer[2] == 4000006 && rep.seq[2] == 14);
  assert(rep.reason[3] == IV_OP_FAIL_COMPILE && rep.aux[3] == 5 && rep.seq[3] == 15);
  // Running program 5 now must report PROGRAM_MISSING (proving old program 5 was removed).
  {
    iv_op run5 = {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 5, .layer = 4000006, .width = 16, .height = 16}};
    ++f.serial;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &run5;
    f.instance_count = 0;
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease l = {0};
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == 16 && rep.count == 1 &&
           rep.reason[0] == IV_OP_FAIL_PROGRAM_MISSING && rep.aux[0] == 5 && rep.seq[0] == 16);
  }
  check_invariants(gpu);

  // 5) Failed packet does not pollute program/layer tables OR advance ops_applied (kills D6 & D6b).
  iv_op ops_pollute[2] = {
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 50, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl_u8) - 1), .source = msl_u8}},
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 50, .layer = 4000001, .width = 32, .height = 32,
                        .uniform_count = 3, .uniforms = {0.0f, 0.0f, 0.0f}}},
  };
  ++f.serial;
  f.op_count = 2;
  f.ops_first_seq = next_seq;
  f.ops = ops_pollute;
  f.instance_count = 0;
  p = quad(4, 10, 10, 32, 32, 1, 1, 1);
  p[14] = p[15] = 1;
  p[20] = 999;  // non-existent image -> validate_draw returns IV_INVALID
  iv_gpu_lease ignored = {0};
  assert(submit([injected commandBuffer], target, nil, &ignored) == IV_INVALID);
  assert(iv_gpu_test_ops_applied(gpu) == next_seq - 1 && !iv_gpu_test_has_program(gpu, 50));
  check_invariants(gpu);
  // Sample layer 4000001 with 0 ops: if pollution occurred, layer 4000001 would be black/32x32.
  f.op_count = 0;
  f.ops_first_seq = 0;
  f.ops = NULL;
  f.instance_count = 0;
  p = quad(4, 10, 10, 64, 48, 1, 1, 1);
  p[14] = p[15] = 1;
  p[20] = (float)(MB_LAYER_TEX + 4000001);
  draw("remote-shader-unpolluted", target);

  // 6) Service-scoped persistence: IV_FULL_RESOURCES keeps layer 4000001 intact with 0 ops,
  //    and a second bound surface (surface 2) can sample layer 4000001 directly.
  ++f.serial;
  f.flags = FULL;
  f.update_count = 1;
  f.updates[0] = (iv_update){42, IV_BGRA8_PREMUL, {0, 0, 32, 32}, sizeof(image), image};
  f.op_count = 0;
  f.ops_first_seq = 0;
  f.ops = NULL;
  draw("remote-shader-full-persists", target);
  check_invariants(gpu);

  assert(iv_gpu_bind(gpu, 2, 1) == IV_OK);
  {
    iv_frame saved_f = f;
    f.surface = 2;
    f.serial = 1;
    f.flags = FULL;
    f.update_count = 0;
    f.op_count = 0;
    f.ops_first_seq = 0;
    f.ops = NULL;
    draw("remote-shader-cross-surface", target);
    f = saved_f;
  }
  check_invariants(gpu);

  // 7) Ordered IV_OP_LAYER_DROP: read layer 4000001 into 4000007 then drop 4000001 in the same packet.
  iv_op ops_read_then_drop[2] = {
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 3, .layer = 4000007, .width = 128, .height = 96, .flags = 0,
                        .inputs = {MB_LAYER_TEX + 4000001, 0, 0, 0}}},
      {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000001}},
  };
  const int32_t in_4001[1] = {MB_LAYER_TEX + 4000001};
  assert(mb_host_shader_run(3, 4000007, 128, 96, NULL, 0, in_4001, 1, 0) == 1);
  ++f.serial;
  f.flags = IV_FULL_FRAME;
  f.update_count = 0;
  f.op_count = 2;
  f.ops_first_seq = next_seq;
  next_seq += 2;
  f.ops = ops_read_then_drop;
  f.instance_count = 0;
  p = quad(4, 10, 10, 64, 48, 1, 1, 1);
  p[14] = p[15] = 1;
  p[20] = (float)(MB_LAYER_TEX + 4000007);
  draw("remote-shader-read-then-drop", target);
  assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
  check_invariants(gpu);
  mb_host_layer_destroy(4000007);

  // 8) Per-packet compile quota (IV_MAX_COMPILE_PER_PACKET = 4): flow-control stop at 5th new program
  //    (0 failures, ops_applied stops after 4th); resending the same batch resumes at 5th cleanly.
  static const char msl_q5[] = "float4 invar_frag(float2 uv) { return float4(0.5, 0.0, 0.0, 1.0); }";
  iv_op ops_quota[5] = {
      {.kind = IV_OP_PROGRAM, .u.program = {.id = 61, .lang = IV_SHADER_LANG_MSL, .length = sizeof(k_msl_const) - 1, .source = k_msl_const}},
      {.kind = IV_OP_PROGRAM, .u.program = {.id = 62, .lang = IV_SHADER_LANG_MSL, .length = sizeof(k_msl_const) - 1, .source = k_msl_const}},
      {.kind = IV_OP_PROGRAM, .u.program = {.id = 63, .lang = IV_SHADER_LANG_MSL, .length = sizeof(k_msl_const) - 1, .source = k_msl_const}},
      {.kind = IV_OP_PROGRAM, .u.program = {.id = 64, .lang = IV_SHADER_LANG_MSL, .length = sizeof(k_msl_const) - 1, .source = k_msl_const}},
      {.kind = IV_OP_PROGRAM, .u.program = {.id = 65, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_q5) - 1, .source = msl_q5}},
  };
  uint64_t quota_base = next_seq;
  ++f.serial;
  f.op_count = 5;
  f.ops_first_seq = quota_base;
  f.ops = ops_quota;
  f.instance_count = 0;
  {
    id<MTLCommandBuffer> qcb = [injected commandBuffer];
    iv_gpu_lease ql = {0};
    assert(submit(qcb, target, nil, &ql) == IV_OK);
    commit_and_wait(qcb);
    assert(iv_gpu_retire(gpu, &ql) == IV_OK);
  }
  assert(take_report(gpu, &rep) && rep.ops_applied == quota_base + 3 && rep.count == 0);
  // Resending the same 5 ops (with ops_first_seq = quota_base): first 4 skipped by seq, 5th compiles cleanly.
  ++f.serial;
  {
    id<MTLCommandBuffer> qcb = [injected commandBuffer];
    iv_gpu_lease ql = {0};
    assert(submit(qcb, target, nil, &ql) == IV_OK);
    commit_and_wait(qcb);
    assert(iv_gpu_retire(gpu, &ql) == IV_OK);
  }
  assert(take_report(gpu, &rep) && rep.ops_applied == quota_base + 4 && rep.count == 0);
  next_seq = quota_base + 5;
  // Duplicate packet (all seq <= ops_applied) is skipped without re-executing and still emits report.
  ++f.serial;
  {
    id<MTLCommandBuffer> qcb = [injected commandBuffer];
    iv_gpu_lease ql = {0};
    assert(submit(qcb, target, nil, &ql) == IV_OK);
    commit_and_wait(qcb);
    assert(iv_gpu_retire(gpu, &ql) == IV_OK);
  }
  assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
  // Gap packet (ops_first_seq > ops_applied + 1): whole section skipped, frame draws, report emits current ops_applied.
  ++f.serial;
  f.op_count = 1;
  f.ops_first_seq = next_seq + 10;
  f.ops = &ops_quota[0];
  {
    id<MTLCommandBuffer> qcb = [injected commandBuffer];
    iv_gpu_lease ql = {0};
    assert(submit(qcb, target, nil, &ql) == IV_OK);
    commit_and_wait(qcb);
    assert(iv_gpu_retire(gpu, &ql) == IV_OK);
  }
  assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
  check_invariants(gpu);

  // 8b) (O) Encode-then-cancel (NotEnqueued): rolls back layers/programs/bytes/ops_applied (also kills D6b);
  //     take_report before cancel does NOT include uncommitted ops; at most one unsubmitted buffer (IV_NO_SPACE).
  {
    uint64_t before_ops = iv_gpu_test_ops_applied(gpu);
    size_t before_bytes = iv_gpu_test_total_bytes(gpu);
    iv_op cancel_ops[2] = {
        {.kind = IV_OP_PROGRAM,
         .u.program = {.id = 51, .lang = IV_SHADER_LANG_MSL, .length = sizeof(k_msl_const) - 1, .source = k_msl_const}},
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 51, .layer = 4000019, .width = 64, .height = 64,
                          .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}},
    };
    ++f.serial;
    f.op_count = 2;
    f.ops_first_seq = next_seq;
    f.ops = cancel_ops;
    f.instance_count = 0;
    id<MTLCommandBuffer> unsub_cb = [injected commandBuffer];
    iv_gpu_lease unsub_l = {0};
    assert(submit(unsub_cb, target, nil, &unsub_l) == IV_OK);
    // While unsub_cb is NotEnqueued: report must NOT include next_seq!
    assert(!take_report(gpu, &rep));
    // Another encode on surface 2 must be rejected with IV_NO_SPACE (at most one unsubmitted buffer).
    {
      iv_frame saved_f = f;
      f.surface = 2;
      f.serial = 2;
      f.slot = 1;
      f.op_count = 0;
      f.ops_first_seq = 0;
      f.ops = NULL;
      iv_gpu_lease other_l = {0};
      assert(submit([injected commandBuffer], texture(W, H, NULL), nil, &other_l) == IV_NO_SPACE);
      f = saved_f;
    }
    // Cancel by retiring the unsubmitted buffer: exact rollback of layers, programs, bytes, ops_applied!
    assert(iv_gpu_retire(gpu, &unsub_l) == IV_OK);
    assert(iv_gpu_test_ops_applied(gpu) == before_ops);
    assert(!iv_gpu_test_has_layer(gpu, 4000019));
    assert(!iv_gpu_test_has_program(gpu, 51));
    assert(iv_gpu_test_total_bytes(gpu) <= before_bytes);  // surface 1 was reset too
    assert(!take_report(gpu, &rep));
    check_invariants(gpu);
    // Replay surface 1 full frame cleanly.
    ++f.serial;
    f.flags = FULL;
    f.op_count = 0;
    f.ops_first_seq = 0;
    f.ops = NULL;
    id<MTLCommandBuffer> rcb = [injected commandBuffer];
    iv_gpu_lease rl = {0};
    assert(submit(rcb, target, nil, &rl) == IV_OK);
    commit_and_wait(rcb);
    assert(iv_gpu_retire(gpu, &rl) == IV_OK);
    f.flags = IV_FULL_FRAME;
    check_invariants(gpu);
  }

  // Encode-then-cancel of a packet whose op fails, then replay: the canceled attempt's
  // record must not survive, so the guest sees exactly one record (and one fail_total step).
  {
    iv_op miss = {.kind = IV_OP_SHADER_RUN,
                  .u.shader_run = {.program = 9999, .layer = 4000029, .width = 8, .height = 8}};
    uint64_t seq = next_seq++;
    ++f.serial;
    f.flags = FULL;
    f.op_count = 1;
    f.ops_first_seq = seq;
    f.ops = &miss;
    f.instance_count = 0;
    id<MTLCommandBuffer> ucb = [injected commandBuffer];
    iv_gpu_lease ul = {0};
    assert(submit(ucb, target, nil, &ul) == IV_OK);
    assert(iv_gpu_retire(gpu, &ul) == IV_OK);  // never committed: rolled back
    assert(iv_gpu_test_ops_applied(gpu) == seq - 1);
    ++f.serial;
    f.flags = FULL;
    id<MTLCommandBuffer> rcb2 = [injected commandBuffer];
    iv_gpu_lease rl2 = {0};
    assert(submit(rcb2, target, nil, &rl2) == IV_OK);
    commit_and_wait(rcb2);
    assert(iv_gpu_retire(gpu, &rl2) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.ops_applied == seq &&
           rep.reason[0] == IV_OP_FAIL_PROGRAM_MISSING && rep.seq[0] == (uint32_t)seq);
    assert(!take_report(gpu, &rep));
    f.flags = IV_FULL_FRAME;
    f.op_count = 0;
    f.ops_first_seq = 0;
    f.ops = NULL;
    check_invariants(gpu);
  }

  // 8c) (L) probe_v4 pending isolation: lease A holds ~96 MiB pending; packet B drops 11, runs 20 (~29.7 MiB),
  //     and draws existing layer 4 (~8 MiB) -> iv_gpu_encode == IV_OK, report has PENDING_BUDGET for layer 20!
  {
    iv_op mk4 = {.kind = IV_OP_SHADER_RUN,
                 .u.shader_run = {.program = 61, .layer = 4000070, .width = 1448, .height = 1448,
                                  .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}};
    ++f.serial;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &mk4;
    f.instance_count = 0;
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease l = {0};
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 0);

    iv_op big3[3];
    for (int i = 0; i < 3; ++i)
      big3[i] = (iv_op){.kind = IV_OP_SHADER_RUN,
                        .u.shader_run = {.program = 61, .layer = (uint32_t)(4000071 + i),
                                         .width = 2048, .height = 2048, .flags = IV_SHADER_FLAG_FLOAT16,
                                         .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}};
    ++f.serial;
    f.slot = 0;
    f.op_count = 3;
    f.ops_first_seq = next_seq;
    next_seq += 3;
    f.ops = big3;
    f.instance_count = 0;
    id<MTLCommandBuffer> cbA = [injected commandBuffer];
    iv_gpu_lease lA = {0};
    assert(submit(cbA, target, nil, &lA) == IV_OK);
    commit_and_wait(cbA);  // NOT retired yet: ~96 MiB pending

    iv_op b_ops[2] = {
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000071}},
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 61, .layer = 4000075, .width = 2048, .height = 3800,
                          .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}},
    };
    id<MTLTexture> tB = texture(W, H, NULL);
    ++f.serial;
    f.slot = 1;
    f.op_count = 2;
    f.ops_first_seq = next_seq;
    next_seq += 2;
    f.ops = b_ops;
    f.instance_count = 0;
    p = quad(4, 10, 10, 32, 32, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000070);
    id<MTLCommandBuffer> cbB = [injected commandBuffer];
    iv_gpu_lease lB = {0};
    assert(submit(cbB, tB, nil, &lB) == IV_OK);
    commit_and_wait(cbB);
    assert(iv_gpu_retire(gpu, &lB) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 1 &&
           (rep.reason[0] == IV_OP_FAIL_LAYER_PENDING || rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET) &&
           rep.layer[0] == 4000075);
    assert(iv_gpu_retire(gpu, &lA) == IV_OK);
    f.slot = 0;
    iv_op drop_v4[4] = {
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000070}},
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000072}},
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000073}},
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000075}},
    };
    ++f.serial;
    f.op_count = 4;
    f.ops_first_seq = next_seq;
    next_seq += 4;
    f.ops = drop_v4;
    f.instance_count = 0;
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    check_invariants(gpu);
  }

  // 8d) (D) Display freshness:
  //     (i) Normal path: RUN + damage in the SAME packet stays kept (does not degrade to full redraw).
  //     (ii) Quota-delayed RUN: packet 1 stops at quota before RUN; packet 2 runs it with unrelated damage ->
  //          forced full redraw shows the new color!
  {
    id<MTLTexture> dtgt = texture(W, H, NULL);
    // Initial full frame on surface 1 drawing layer 4000080 (R~0.1) at (10,10,32,32) and a red rect at (100,10,20,20).
    iv_op init80 = {.kind = IV_OP_SHADER_RUN,
                    .u.shader_run = {.program = 61, .layer = 4000080, .width = 32, .height = 32,
                                     .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}};
    ++f.serial;
    f.flags = IV_FULL_FRAME;
    f.damage_count = 0;
    f.base_serial = 0;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &init80;
    f.instance_count = 0;
    p = quad(4, 10, 10, 32, 32, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000080);
    quad(0, 100, 10, 20, 20, 0.9f, 0.1f, 0.1f);
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease l = {0};
    assert(submit(cb, dtgt, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);

    // (i) Normal path: update layer 4000080 (msl_q5: R~0.5) AND change rect at (100,10) to green,
    //     but damage ONLY covers (10,10,32,32) (in pixels: 20,20,64,64). If kept=1, (100,10) stays RED!
    iv_op upd80 = {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 65, .layer = 4000080, .width = 32, .height = 32}};
    f.base_serial = f.serial;
    ++f.serial;
    f.flags = 0;
    f.damage_count = 1;
    f.damage[0] = (iv_rect){20, 20, 64, 64};
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &upd80;
    f.instance_count = 0;
    p = quad(4, 10, 10, 32, 32, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000080);
    quad(0, 100, 10, 20, 20, 0.1f, 0.9f, 0.1f);  // changed to green outside damage!
    cb = [injected commandBuffer];
    assert(submit(cb, dtgt, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    uint8_t px_layer[4] = {0}, px_outside[4] = {0};
    read_synced_region(dtgt, px_layer, 4, MTLRegionMake2D(40, 40, 1, 1));
    read_synced_region(dtgt, px_outside, 4, MTLRegionMake2D(210, 30, 1, 1));
    // Layer updated to R~128, and pixel outside damage stayed RED (proving kept=1 did NOT degrade!).
    assert(px_layer[2] > 100 && px_outside[2] > 180 && px_outside[1] < 60);

    // (ii) Quota-delayed RUN: 4 new programs + 5th new program (blue) + RUN(5th -> 4000080).
    //      Packet 1 stops after 4 compiles; packet 2 compiles 5th and runs 4000080 with damage ONLY at (0,0,4,4).
    //      Forced full redraw must show BLUE at (40,40)!
    static const char msl_blue[] = "float4 invar_frag(float2 uv) { return float4(0.0, 0.0, 0.9, 1.0); }";
    iv_op qops[6] = {
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 71, .lang = IV_SHADER_LANG_MSL, .length = sizeof(k_msl_const) - 1, .source = k_msl_const}},
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 72, .lang = IV_SHADER_LANG_MSL, .length = sizeof(k_msl_const) - 1, .source = k_msl_const}},
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 73, .lang = IV_SHADER_LANG_MSL, .length = sizeof(k_msl_const) - 1, .source = k_msl_const}},
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 74, .lang = IV_SHADER_LANG_MSL, .length = sizeof(k_msl_const) - 1, .source = k_msl_const}},
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 75, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_blue) - 1, .source = msl_blue}},
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 75, .layer = 4000080, .width = 32, .height = 32}},
    };
    uint64_t qbase = next_seq;
    f.base_serial = f.serial;
    ++f.serial;
    f.flags = 0;
    f.damage_count = 1;
    f.damage[0] = (iv_rect){0, 0, 4, 4};
    f.op_count = 6;
    f.ops_first_seq = qbase;
    f.ops = qops;
    cb = [injected commandBuffer];
    assert(submit(cb, dtgt, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == qbase + 3);
    // Packet 2 resumes from qbase + 4 with unrelated damage (0,0,4,4) -> forced full redraw!
    f.base_serial = f.serial;
    ++f.serial;
    f.op_count = 2;
    f.ops_first_seq = qbase + 4;
    f.ops = &qops[4];
    cb = [injected commandBuffer];
    assert(submit(cb, dtgt, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == qbase + 5);
    next_seq = qbase + 6;
    read_synced_region(dtgt, px_layer, 4, MTLRegionMake2D(40, 40, 1, 1));
    assert(px_layer[0] > 200 && px_layer[2] < 30);  // BLUE!
    f.flags = IV_FULL_FRAME;
    f.damage_count = 0;
    f.base_serial = 0;

    // (iii) A1 / P2-2: surface 1 executes a RUN (no quota stop); surface 2 (which does NOT display that layer
    //       and only has an unrelated tiny damage rect) MUST stay kept=1 (pixel outside damage stays old color!).
    {
      id<MTLTexture> dtgt2 = texture(W, H, NULL);
      iv_frame saved_f = f;
      // Establish surface 2 baseline with a RED rect at (100, 10, 20, 20).
      f.surface = 2;
      f.generation = 1;
      f.serial = 2;
      f.flags = FULL;
      f.damage_count = 0;
      f.base_serial = 0;
      f.op_count = 0;
      f.ops_first_seq = 0;
      f.ops = NULL;
      f.instance_count = 0;
      quad(0, 100, 10, 20, 20, 0.9f, 0.1f, 0.1f);
      id<MTLCommandBuffer> cb2 = [injected commandBuffer];
      iv_gpu_lease l2 = {0};
      assert(submit(cb2, dtgt2, nil, &l2) == IV_OK);
      commit_and_wait(cb2);
      assert(iv_gpu_retire(gpu, &l2) == IV_OK);
      uint64_t s2_ser = f.serial;
      f = saved_f;

      // Now surface 1 runs a normal SHADER_RUN (no quota stop).
      iv_op run_s1 = {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 65, .layer = 4000080, .width = 32, .height = 32}};
      ++f.serial;
      f.flags = IV_FULL_FRAME;
      f.op_count = 1;
      f.ops_first_seq = next_seq++;
      f.ops = &run_s1;
      f.instance_count = 0;
      cb = [injected commandBuffer];
      assert(submit(cb, dtgt, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      take_report(gpu, &rep);

      // Now surface 2 draws a delta frame changing (100,10) to GREEN, with damage ONLY at (0,0,4,4).
      // Because surface 1's normal RUN must NOT force surface 2 out of kept=1, (100,10) MUST stay RED!
      saved_f = f;
      f.surface = 2;
      f.generation = 1;
      f.base_serial = s2_ser;
      f.serial = s2_ser + 1;
      f.flags = 0;
      f.damage_count = 1;
      f.damage[0] = (iv_rect){0, 0, 4, 4};
      f.op_count = 0;
      f.ops_first_seq = 0;
      f.ops = NULL;
      f.instance_count = 0;
      quad(0, 100, 10, 20, 20, 0.1f, 0.9f, 0.1f);
      cb2 = [injected commandBuffer];
      assert(submit(cb2, dtgt2, nil, &l2) == IV_OK);
      commit_and_wait(cb2);
      assert(iv_gpu_retire(gpu, &l2) == IV_OK);
      uint8_t px_s2[4] = {0};
      read_synced_region(dtgt2, px_s2, 4, MTLRegionMake2D(210, 30, 1, 1));
      assert(px_s2[2] > 180 && px_s2[1] < 60);  // stayed RED (kept=1)!
      f = saved_f;
    }

    // (iv) B / P1-1: CI-guarded seq dedup with accumulator shader (+10/255 per execution):
    //      send the same RUN twice on surface 1 and once on surface 2 with the same seq ->
    //      pixel R must be incremented ONCE (~10), not 20 or 30 (kills O1 in check_metal.sh)!
    {
      static const char msl_inc[] =
          "float4 invar_frag(float2 uv) {\n"
          "  float4 s = invar_tex0(uv);\n"
          "  return float4(s.r + 10.0 / 255.0, 0.0, 0.0, 1.0);\n"
          "}";
      iv_op setup_acc[4] = {
          {.kind = IV_OP_PROGRAM, .u.program = {.id = 81, .lang = IV_SHADER_LANG_MSL, .length = sizeof(k_msl_const) - 1, .source = k_msl_const}},
          {.kind = IV_OP_PROGRAM, .u.program = {.id = 82, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_inc) - 1, .source = msl_inc}},
          {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 81, .layer = 4000081, .width = 32, .height = 32,
                                                      .uniform_count = 4, .uniforms = {0.0f, 0.0f, 0.0f, 1.0f}}},
          {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 82, .layer = 4000082, .width = 32, .height = 32,
                                                      .inputs = {MB_LAYER_TEX + 4000081, 0, 0, 0}}},
      };
      uint64_t acc_base = next_seq;
      ++f.serial;
      f.flags = IV_FULL_FRAME;
      f.op_count = 4;
      f.ops_first_seq = acc_base;
      f.ops = setup_acc;
      f.instance_count = 0;
      p = quad(4, 10, 10, 32, 32, 1, 1, 1);
      p[14] = p[15] = 1;
      p[20] = (float)(MB_LAYER_TEX + 4000082);
      cb = [injected commandBuffer];
      assert(submit(cb, dtgt, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      assert(take_report(gpu, &rep) && rep.ops_applied == acc_base + 3);
      next_seq = acc_base + 4;

      // Now run a 2-op ping-pong increment batch [4000081 = 4000082 + 10/255,
      // 4000082 = 4000081 + 10/255] (adds +20/255 total -> R becomes 30/255),
      // and replay the EXACT same 2-op batch on surface 1 again, then on surface 2.
      // If dedup is broken, replaying the 2-op batch twice makes R=70 instead of 30!
      iv_op dup_inc[2] = {
          {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 82, .layer = 4000081, .width = 32, .height = 32,
                                                      .inputs = {MB_LAYER_TEX + 4000082, 0, 0, 0}}},
          {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 82, .layer = 4000082, .width = 32, .height = 32,
                                                      .inputs = {MB_LAYER_TEX + 4000081, 0, 0, 0}}},
      };
      uint64_t dup_seq = next_seq;
      next_seq += 2;
      for (int rep_i = 0; rep_i < 2; ++rep_i) {
        ++f.serial;
        f.op_count = 2;
        f.ops_first_seq = dup_seq;
        f.ops = dup_inc;
        cb = [injected commandBuffer];
        assert(submit(cb, dtgt, nil, &l) == IV_OK);
        commit_and_wait(cb);
        assert(iv_gpu_retire(gpu, &l) == IV_OK);
        assert(take_report(gpu, &rep) && rep.ops_applied == dup_seq + 1);
      }
      // Also send the exact same seq on surface 2!
      {
        iv_frame saved_f = f;
        f.surface = 2;
        f.generation = 1;
        f.serial = 4;
        f.flags = IV_FULL_FRAME;
        f.damage_count = 0;
        f.base_serial = 0;
        f.op_count = 2;
        f.ops_first_seq = dup_seq;
        f.ops = dup_inc;
        id<MTLCommandBuffer> cb2 = [injected commandBuffer];
        iv_gpu_lease l2 = {0};
        assert(submit(cb2, texture(W, H, NULL), nil, &l2) == IV_OK);
        commit_and_wait(cb2);
        assert(iv_gpu_retire(gpu, &l2) == IV_OK);
        assert(take_report(gpu, &rep) && rep.ops_applied == dup_seq + 1);
        f = saved_f;
      }
      // Redraw layer 4000082 on surface 1 and verify R == 30 (exact-once: 10 + 20 = 30, NOT 50 or 70!).
      ++f.serial;
      f.op_count = 0;
      f.ops_first_seq = 0;
      f.ops = NULL;
      cb = [injected commandBuffer];
      assert(submit(cb, dtgt, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      uint8_t px_acc[4] = {0};
      read_synced_region(dtgt, px_acc, 4, MTLRegionMake2D(40, 40, 1, 1));
      assert(abs((int)px_acc[2] - 30) <= 2);
    }

    // (v) C / P1-2: GPU Error on retire increments content_lost and reports it (kills O6 in check_metal.sh)!
    {
      ++f.serial;
      f.flags = IV_FULL_FRAME;
      f.op_count = 0;
      f.ops_first_seq = 0;
      f.ops = NULL;
      cb = [injected commandBuffer];
      assert(submit(cb, dtgt, nil, &l) == IV_OK);
      commit_and_wait(cb);
      iv_gpu_test_force_next_retire_error();
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      assert(take_report(gpu, &rep) && rep.content_lost == 1);
      // Replay surface 1 full frame after simulated GPU error reset.
      ++f.serial;
      f.flags = FULL;
      cb = [injected commandBuffer];
      assert(submit(cb, dtgt, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      f.flags = IV_FULL_FRAME;
    }
    check_invariants(gpu);
  }

  // 9) Backdrop > IV_LAYER_TEX_BASE when IV_CAP_SHADER is enabled must be rejected with IV_INVALID.
  {
    ++f.serial;
    f.capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER;
    f.backdrop = MB_LAYER_TEX + 5;
    f.op_count = 0;
    f.ops_first_seq = 0;
    f.ops = NULL;
    f.instance_count = 0;
    size_t sz = 0;
    assert(iv_wire_encode(&f, scene, sizeof(scene) / sizeof(float), packet, sizeof(packet), &sz) == IV_INVALID);
    // Also verify wire-tampered packet (encoded without IV_CAP_SHADER, then bit flipped) is rejected by iv_gpu_encode.
    f.capabilities = IV_CAP_BACKDROP;
    assert(iv_wire_encode(&f, scene, sizeof(scene) / sizeof(float), packet, sizeof(packet), &sz) == IV_OK);
    packet[12] |= IV_CAP_SHADER;
    id<MTLTexture> bd = texture(32, 32, image);
    id<MTLCommandBuffer> bcb = [injected commandBuffer];
    iv_gpu_pass pass = {.struct_size = sizeof(pass), .backend = IV_GPU_METAL, .surface = f.surface,
                        .slot = f.slot, .backdrop_id = f.backdrop,
                        .native.metal = {(__bridge void *)bcb, (__bridge void *)target, (__bridge void *)bd}};
    assert(iv_gpu_encode(gpu, &pass, packet, sz, &ignored) == IV_INVALID);
    f.backdrop = 0;
    f.capabilities = IV_CAP_SHADER;
  }

  // 10) (A3) Live byte budget across separate retired packets (not pending-limited):
  //     six 32 MiB f16 layers in separate retired packets -> 4th+ hits IV_OP_FAIL_LAYER_BUDGET, live <= 128 MiB!
  {
    int budget_fails = 0;
    for (int i = 0; i < 6; ++i) {
      iv_op big = {.kind = IV_OP_SHADER_RUN,
                   .u.shader_run = {.program = 61, .layer = (uint32_t)(4000020 + i),
                                    .width = 2048, .height = 2048, .flags = IV_SHADER_FLAG_FLOAT16,
                                    .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}};
      ++f.serial;
      f.op_count = 1;
      f.ops_first_seq = next_seq++;
      f.ops = &big;
      f.instance_count = 0;
      id<MTLCommandBuffer> bcb = [injected commandBuffer];
      iv_gpu_lease bl = {0};
      assert(submit(bcb, target, nil, &bl) == IV_OK);
      commit_and_wait(bcb);
      assert(iv_gpu_retire(gpu, &bl) == IV_OK);
      if (take_report(gpu, &rep)) {
        for (uint32_t k = 0; k < rep.count; ++k)
          if (rep.reason[k] == IV_OP_FAIL_LAYER_BUDGET) ++budget_fails;
      }
      check_invariants(gpu);
    }
    assert(budget_fails >= 2);
    iv_op drops[6];
    for (int i = 0; i < 6; ++i) drops[i] = (iv_op){.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = (uint32_t)(4000020 + i)}};
    ++f.serial;
    f.op_count = 6;
    f.ops_first_seq = next_seq;
    next_seq += 6;
    f.ops = drops;
    id<MTLCommandBuffer> dcb = [injected commandBuffer];
    iv_gpu_lease dl = {0};
    assert(submit(dcb, target, nil, &dl) == IV_OK);
    commit_and_wait(dcb);
    assert(iv_gpu_retire(gpu, &dl) == IV_OK);
    take_report(gpu, &rep);
    check_invariants(gpu);
  }

  // 10b) Input texture lease tracking: holding an unretired lease whose SHADER_RUN read two 32 MiB f16 layers
  //      keeps their allocatedSize in pending bytes even after IV_OP_LAYER_DROP until the lease retires.
  {
    iv_op mk[2] = {
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 61, .layer = 4000040, .width = 2048, .height = 2048,
                          .flags = IV_SHADER_FLAG_FLOAT16,
                          .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}},
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 61, .layer = 4000041, .width = 2048, .height = 2048,
                          .flags = IV_SHADER_FLAG_FLOAT16,
                          .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}},
    };
    ++f.serial;
    f.op_count = 2;
    f.ops_first_seq = next_seq;
    next_seq += 2;
    f.ops = mk;
    f.instance_count = 0;
    id<MTLCommandBuffer> cb0 = [injected commandBuffer];
    iv_gpu_lease l0 = {0};
    assert(submit(cb0, target, nil, &l0) == IV_OK);
    commit_and_wait(cb0);
    assert(iv_gpu_retire(gpu, &l0) == IV_OK);
    take_report(gpu, &rep);

    iv_op read_drop[3] = {
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 3, .layer = 4000042, .width = 16, .height = 16,
                                                    .inputs = {MB_LAYER_TEX + 4000040, MB_LAYER_TEX + 4000041, 0, 0}}},
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000040}},
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000041}},
    };
    ++f.serial;
    f.op_count = 3;
    f.ops_first_seq = next_seq;
    next_seq += 3;
    f.ops = read_drop;
    id<MTLCommandBuffer> cb1 = [injected commandBuffer];
    iv_gpu_lease l1 = {0};
    assert(submit(cb1, target, nil, &l1) == IV_OK);
    commit_and_wait(cb1);
    take_report(gpu, &rep);

    iv_op more[2] = {
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 61, .layer = 4000043, .width = 2048, .height = 2048,
                          .flags = IV_SHADER_FLAG_FLOAT16,
                          .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}},
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 61, .layer = 4000044, .width = 2048, .height = 2048,
                          .flags = IV_SHADER_FLAG_FLOAT16,
                          .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}},
    };
    id<MTLTexture> target2 = texture(W, H, NULL);
    ++f.serial;
    f.slot = 1;
    f.op_count = 2;
    f.ops_first_seq = next_seq;
    next_seq += 2;
    f.ops = more;
    id<MTLCommandBuffer> cb2 = [injected commandBuffer];
    iv_gpu_lease l2 = {0};
    assert(submit(cb2, target2, nil, &l2) == IV_OK);
    commit_and_wait(cb2);
    assert(iv_gpu_retire(gpu, &l2) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count >= 1 &&
           (rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET || rep.reason[0] == IV_OP_FAIL_LAYER_PENDING));
    f.slot = 0;

    assert(iv_gpu_retire(gpu, &l1) == IV_OK);
    iv_op clean[3] = {
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000042}},
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000043}},
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000044}},
    };
    ++f.serial;
    f.op_count = 3;
    f.ops_first_seq = next_seq;
    next_seq += 3;
    f.ops = clean;
    id<MTLCommandBuffer> cb3 = [injected commandBuffer];
    iv_gpu_lease l3 = {0};
    assert(submit(cb3, target, nil, &l3) == IV_OK);
    commit_and_wait(cb3);
    assert(iv_gpu_retire(gpu, &l3) == IV_OK);
    take_report(gpu, &rep);
    check_invariants(gpu);
  }

  // 11) Layer count cap (IV_MAX_LAYERS = 256): allocating past 256 skips with LAYER_LIMIT, packet stays IV_OK.
  {
    iv_op runs[64];
    int got_layer_limit = 0;
    for (int batch = 0; batch < 5; ++batch) {
      int cnt = batch < 4 ? 64 : 8;
      for (int j = 0; j < cnt; ++j) {
        runs[j] = (iv_op){.kind = IV_OP_SHADER_RUN,
                          .u.shader_run = {.program = 61, .layer = (uint32_t)(4001000 + batch * 64 + j),
                                           .width = 4, .height = 4,
                                           .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}};
      }
      ++f.serial;
      f.op_count = (uint32_t)cnt;
      f.ops_first_seq = next_seq;
      next_seq += (uint64_t)cnt;
      f.ops = runs;
      f.instance_count = 0;
      id<MTLCommandBuffer> lcb = [injected commandBuffer];
      iv_gpu_lease ll = {0};
      assert(submit(lcb, target, nil, &ll) == IV_OK);
      commit_and_wait(lcb);
      assert(iv_gpu_retire(gpu, &ll) == IV_OK);
      if (take_report(gpu, &rep))
        for (uint32_t k = 0; k < rep.count; ++k)
          if (rep.reason[k] == IV_OP_FAIL_LAYER_LIMIT) ++got_layer_limit;
    }
    assert(got_layer_limit >= 1);
    for (int batch = 0; batch < 5; ++batch) {
      int cnt = batch < 4 ? 64 : 8;
      for (int j = 0; j < cnt; ++j)
        runs[j] = (iv_op){.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = (uint32_t)(4001000 + batch * 64 + j)}};
      ++f.serial;
      f.op_count = (uint32_t)cnt;
      f.ops_first_seq = next_seq;
      next_seq += (uint64_t)cnt;
      f.ops = runs;
      id<MTLCommandBuffer> lcb = [injected commandBuffer];
      iv_gpu_lease ll = {0};
      assert(submit(lcb, target, nil, &ll) == IV_OK);
      commit_and_wait(lcb);
      assert(iv_gpu_retire(gpu, &ll) == IV_OK);
      take_report(gpu, &rep);
    }
    check_invariants(gpu);
  }

  // 11b) Program count cap (IV_MAX_PROGRAMS = 256) + PROGRAM_DROP actually removes program (kills D18).
  {
    iv_op progs[IV_MAX_COMPILE_PER_PACKET];
    int got_prog_limit = 0;
    for (int batch = 0; batch < 65; ++batch) {
      for (int j = 0; j < IV_MAX_COMPILE_PER_PACKET; ++j) {
        progs[j] = (iv_op){.kind = IV_OP_PROGRAM,
                           .u.program = {.id = (uint32_t)(1000 + batch * IV_MAX_COMPILE_PER_PACKET + j),
                                         .lang = IV_SHADER_LANG_MSL,
                                         .length = sizeof(k_msl_const) - 1,
                                         .source = k_msl_const}};
      }
      ++f.serial;
      f.op_count = IV_MAX_COMPILE_PER_PACKET;
      f.ops_first_seq = next_seq;
      next_seq += IV_MAX_COMPILE_PER_PACKET;
      f.ops = progs;
      f.instance_count = 0;
      id<MTLCommandBuffer> pcb = [injected commandBuffer];
      iv_gpu_lease pl = {0};
      assert(submit(pcb, target, nil, &pl) == IV_OK);
      commit_and_wait(pcb);
      assert(iv_gpu_retire(gpu, &pl) == IV_OK);
      if (take_report(gpu, &rep))
        for (uint32_t k = 0; k < rep.count; ++k)
          if (rep.reason[k] == IV_OP_FAIL_PROGRAM_LIMIT) ++got_prog_limit;
    }
    assert(got_prog_limit >= 1);
    iv_op pdrops[64];
    for (int batch = 0; batch < 5; ++batch) {
      int cnt = batch < 4 ? 64 : 4;
      for (int j = 0; j < cnt; ++j)
        pdrops[j] = (iv_op){.kind = IV_OP_PROGRAM_DROP, .u.program_drop = {.id = (uint32_t)(1000 + batch * 64 + j)}};
      ++f.serial;
      f.op_count = (uint32_t)cnt;
      f.ops_first_seq = next_seq;
      next_seq += (uint64_t)cnt;
      f.ops = pdrops;
      id<MTLCommandBuffer> pcb = [injected commandBuffer];
      iv_gpu_lease pl = {0};
      assert(submit(pcb, target, nil, &pl) == IV_OK);
      commit_and_wait(pcb);
      assert(iv_gpu_retire(gpu, &pl) == IV_OK);
      take_report(gpu, &rep);
    }
    // Running dropped program 1000 must report PROGRAM_MISSING (kills D18).
    iv_op run_dropped = {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 1000, .layer = 4000090, .width = 16, .height = 16}};
    ++f.serial;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &run_dropped;
    id<MTLCommandBuffer> pcb = [injected commandBuffer];
    iv_gpu_lease pl = {0};
    assert(submit(pcb, target, nil, &pl) == IV_OK);
    commit_and_wait(pcb);
    assert(iv_gpu_retire(gpu, &pl) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_PROGRAM_MISSING && rep.aux[0] == 1000);
    check_invariants(gpu);
  }

  // 12) Per-layer glass capture invalidation (kills BOTH D9 and D9b):
  //     glass over layer A stays valid when unrelated layer B updates, and invalidates when layer A updates.
  {
    iv_op init_ab[2] = {
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 61, .layer = 4000030, .width = 64, .height = 64,
                                                    .uniform_count = 4, .uniforms = {0.1f, 0.0f, 0.0f, 1.0f}}},
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 62, .layer = 4000031, .width = 64, .height = 64,
                                                    .uniform_count = 4, .uniforms = {0.2f, 0.0f, 0.0f, 1.0f}}},
    };
    ++f.serial;
    f.flags = IV_FULL_FRAME;
    f.update_count = 0;
    f.op_count = 2;
    f.ops_first_seq = next_seq;
    next_seq += 2;
    f.ops = init_ab;
    f.instance_count = 0;
    p = quad(4, 10, 10, 64, 64, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000030);
    float *g = quad(5, 14, 14, 48, 48, 1, 1, 1);
    g[11] = 0.25f; g[20] = -1; g[21] = 3;
    id<MTLCommandBuffer> gcb = [injected commandBuffer];
    iv_gpu_lease gl = {0};
    assert(submit(gcb, target, nil, &gl) == IV_OK);
    commit_and_wait(gcb);
    assert(iv_gpu_retire(gpu, &gl) == IV_OK);
    take_report(gpu, &rep);
    // Verify glass slot over layer A (4000030) is cached.
    assert(iv_gpu_test_glass_valid_for_layer(4000030) >= 1);
    // Update unrelated layer B (4000031) with NO glass drawn in this frame -> glass slot over A must STAY valid (kills D9b)!
    iv_op upd_b = {.kind = IV_OP_SHADER_RUN,
                   .u.shader_run = {.program = 63, .layer = 4000031, .width = 64, .height = 64,
                                    .uniform_count = 4, .uniforms = {0.3f, 0.0f, 0.0f, 1.0f}}};
    ++f.serial;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &upd_b;
    f.instance_count = 0;
    gcb = [injected commandBuffer];
    assert(submit(gcb, target, nil, &gl) == IV_OK);
    commit_and_wait(gcb);
    assert(iv_gpu_retire(gpu, &gl) == IV_OK);
    take_report(gpu, &rep);
    assert(iv_gpu_test_glass_valid_for_layer(4000030) >= 1);
    // Now update layer A (4000030) with NO glass drawn -> glass slot over A MUST be invalidated (kills D9)!
    iv_op upd_a_inv = {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 65, .layer = 4000030, .width = 64, .height = 64}};
    ++f.serial;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &upd_a_inv;
    gcb = [injected commandBuffer];
    assert(submit(gcb, target, nil, &gl) == IV_OK);
    commit_and_wait(gcb);
    assert(iv_gpu_retire(gpu, &gl) == IV_OK);
    take_report(gpu, &rep);
    assert(iv_gpu_test_glass_valid_for_layer(4000030) == 0);
    // Redraw glass over updated layer A and compare pixel-exact against standalone.
    assert(mb_host_shader_create(65, msl_q5, "", "") == 1);
    assert(mb_host_shader_run(65, 4000030, 64, 64, NULL, 0, NULL, 0, 0) == 1);
    ++f.serial;
    f.op_count = 0;
    f.ops_first_seq = 0;
    f.ops = NULL;
    f.instance_count = 0;
    p = quad(4, 10, 10, 64, 64, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000030);
    g = quad(5, 14, 14, 48, 48, 1, 1, 1);
    g[11] = 0.25f; g[20] = -1; g[21] = 3;
    draw("remote-shader-glass-invalidate", target);
    take_report(gpu, &rep);
    mb_host_shader_destroy(65);
    mb_host_layer_destroy(4000030);
    check_invariants(gpu);
  }

  // 13) Missing layer texture in v[20] must not bypass kind 1/3/7/11 atlas bounds or kind 6 limits.
  ++f.serial;
  f.flags = IV_FULL_FRAME;
  f.update_count = 0;
  f.op_count = 0;
  f.ops_first_seq = 0;
  f.ops = NULL;
  f.instance_count = 0;
  p = quad(1, 10, 10, 8, 8, 1, 1, 1);
  p[12] = 0; p[13] = 0; p[14] = 99999; p[15] = 16;  // out-of-bounds atlas rect
  p[20] = (float)(MB_LAYER_TEX + 4000099);          // missing layer id
  assert(submit([injected commandBuffer], target, nil, &ignored) == IV_INVALID);
  f.instance_count = 0;
  p = quad(6, 10, 10, 40, 20, 0.1f, 0.1f, 0.1f);
  p[20] = (float)(MB_LAYER_TEX + 4000099);          // missing layer id
  p[22] = 17;                                       // exceeds kind 6 limit (<= 16)
  assert(submit([injected commandBuffer], target, nil, &ignored) == IV_INVALID);

  // 14) Existing layer rejected on budget limit is removed from the device (not left stale).
  {
    iv_op mk_small = {.kind = IV_OP_SHADER_RUN,
                      .u.shader_run = {.program = 65, .layer = 4000060, .width = 32, .height = 32}};
    ++f.serial;
    f.flags = IV_FULL_FRAME;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &mk_small;
    f.instance_count = 0;
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease l = {0};
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    iv_op resize_huge = {.kind = IV_OP_SHADER_RUN,
                         .u.shader_run = {.program = 65, .layer = 4000060, .width = 8192, .height = 8192,
                                          .flags = IV_SHADER_FLAG_FLOAT16}};
    ++f.serial;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &resize_huge;
    f.instance_count = 0;
    p = quad(4, 10, 10, 32, 32, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000060);
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET);
    uint8_t px_after[4] = {0};
    read_synced_region(target, px_after, 4, MTLRegionMake2D(40, 40, 1, 1));
    assert(px_after[2] < 50);
    check_invariants(gpu);
  }

  // 15) In-place rebind (kills D12 & D13) + old-style unbind/bind on sole surface both preserve service pool.
  {
    assert(iv_gpu_unbind(gpu, 2, 1) == IV_OK);
    iv_op mk_keep = {.kind = IV_OP_SHADER_RUN,
                     .u.shader_run = {.program = 65, .layer = 4000061, .width = 32, .height = 32}};
    ++f.serial;
    f.flags = IV_FULL_FRAME;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &mk_keep;
    f.instance_count = 0;
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease l = {0};
    assert(submit(cb, target, nil, &l) == IV_OK);
    // In-place rebind while busy MUST return IV_NO_SPACE (kills D12)!
    assert(iv_gpu_bind(gpu, 1, 2) == IV_NO_SPACE);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    // In-place rebind with newer generation succeeds (kills D13); older returns IV_STALE.
    assert(iv_gpu_bind(gpu, 1, 2) == IV_OK);
    assert(iv_gpu_bind(gpu, 1, 1) == IV_STALE);
    check_invariants(gpu);
    // Also test sole-surface unbind + bind.
    assert(iv_gpu_unbind(gpu, 1, 2) == IV_OK);
    assert(iv_gpu_bind(gpu, 1, 3) == IV_OK);
    f.generation = 3;
    f.serial = 1;
    f.flags = FULL;
    f.op_count = 0;
    f.ops_first_seq = 0;
    f.ops = NULL;
    f.instance_count = 0;
    p = quad(4, 10, 10, 32, 32, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000061);
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    uint8_t px_kept[4] = {0};
    read_synced_region(target, px_kept, 4, MTLRegionMake2D(40, 40, 1, 1));
    assert(px_kept[2] > 100);
    assert(iv_gpu_unbind(gpu, 1, 3) == IV_OK);
    check_invariants(gpu);
  }

  for (int i = 1; i <= 5; ++i) mb_host_shader_destroy(i);
  for (int l = 4000001; l <= 4000005; ++l) mb_host_layer_destroy(l);
  assert(iv_gpu_destroy(gpu) == IV_OK);
  puts("remote shaders v2 (u8, f16, mipmaps, seq-ack, rollback, pending-iso, freshness, budget, invariants): ok");
}

static void compare_texs(const char *name, id<MTLTexture> a, id<MTLTexture> b) {
  static uint8_t pa[BYTES], pb[BYTES];
  read_synced_region(a, pa, 4 * W, MTLRegionMake2D(0, 0, W, H));
  read_synced_region(b, pb, 4 * W, MTLRegionMake2D(0, 0, W, H));
  int diff = 0, worst = 0;
  for (int i = 0; i < BYTES; ++i) {
    int d = abs((int)pa[i] - (int)pb[i]);
    if (d) ++diff;
    if (d > worst) worst = d;
  }
  printf("%s different_bytes=%d max_error=%d\n", name, diff, worst);
  assert(diff == 0);
}

static void test_layer_render_v2(void) {
  // IV_CAP_LAYER without IV_CAP_SHADER must be rejected by iv_gpu_create.
  {
    iv_gpu_device bad_dev = {
        .struct_size = sizeof(bad_dev), .backend = IV_GPU_METAL, .abi_version = IV_WIRE_V2,
        .capabilities = IV_CAP_LAYER, .epoch = 100,
        .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
    };
    iv_gpu *tmp_gpu = NULL;
    assert(iv_gpu_create(&bad_dev, &tmp_gpu) == IV_UNSUPPORTED && tmp_gpu == NULL);
  }

  iv_gpu_device d = {
      .struct_size = sizeof(d), .backend = IV_GPU_METAL, .abi_version = IV_WIRE_V2,
      .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER, .epoch = 101,
      .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
  };
  assert(iv_gpu_create(&d, &gpu) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
  assert(iv_gpu_bind(gpu, 2, 1) == IV_OK);

  id<MTLTexture> target = texture(W, H, NULL);
  id<MTLTexture> target_direct = texture(W, H, NULL);
  id<MTLTexture> target2 = texture(W, H, NULL);

  // Build an 8x8 BGRA image (id=77) and a 16x16 R8 glyph mask atlas patch.
  uint8_t img_px[8 * 8 * 4];
  for (int i = 0; i < 8 * 8; ++i) {
    img_px[4 * i + 0] = 220;  // B
    img_px[4 * i + 1] = 80;   // G
    img_px[4 * i + 2] = 40;   // R
    img_px[4 * i + 3] = 255;  // A
  }
  uint8_t mask_px[16 * 16];
  memset(mask_px, 255, sizeof(mask_px));

  // Batch of 3 instances (rect + image + glyph) in 128x96@2x (logical 64x48):
  float batch[3 * MB_INST];
  memset(batch, 0, sizeof(batch));
  // 0: solid rect (0,0,64,48) reddish
  batch[0] = 0; batch[1] = 0; batch[2] = 64; batch[3] = 48; batch[5] = 0;
  batch[8] = 0.8f; batch[9] = 0.2f; batch[10] = 0.1f; batch[11] = 1.0f;
  batch[18] = 64; batch[19] = 48;
  // 1: image id=77 at (8,8,20,20)
  float *b1 = batch + MB_INST;
  b1[0] = 8; b1[1] = 8; b1[2] = 20; b1[3] = 20; b1[5] = 4;
  b1[8] = 1; b1[9] = 1; b1[10] = 1; b1[11] = 1;
  b1[14] = 1; b1[15] = 1; b1[18] = 64; b1[19] = 48; b1[20] = 77;
  // 2: mask glyph at (36,12,16,16) sampling (0,0,16,16) in R8 atlas, bright green
  float *b2 = batch + 2 * MB_INST;
  b2[0] = 36; b2[1] = 12; b2[2] = 16; b2[3] = 16; b2[5] = 1;
  b2[8] = 0.1f; b2[9] = 0.9f; b2[10] = 0.2f; b2[11] = 1.0f;
  b2[12] = 0; b2[13] = 0; b2[14] = 16; b2[15] = 16; b2[18] = 64; b2[19] = 48;

  // Upload the same image & mask atlas to standalone host for byte-exact parity check.
  uint8_t img_rgba[8 * 8 * 4];
  for (int i = 0; i < 8 * 8; ++i) {
    img_rgba[4 * i + 0] = 40;   // R
    img_rgba[4 * i + 1] = 80;   // G
    img_rgba[4 * i + 2] = 220;  // B
    img_rgba[4 * i + 3] = 255;  // A
  }
  // Prepare standalone layer (rect only + image-free parity, and full batch direct vs remote parity).
  float batch_no_img[2 * MB_INST];
  memcpy(batch_no_img, batch, MB_INST * sizeof(float));
  // 2nd instance: rounded rect at (10,10,30,24) blue
  float *bn1 = batch_no_img + MB_INST;
  memset(bn1, 0, MB_INST * sizeof(float));
  bn1[0] = 10; bn1[1] = 10; bn1[2] = 30; bn1[3] = 24; bn1[4] = 6; bn1[5] = 0;
  bn1[8] = 0.15f; bn1[9] = 0.45f; bn1[10] = 0.9f; bn1[11] = 1.0f;
  bn1[18] = 64; bn1[19] = 48;

  // (1) Standalone mb_host_layer_render vs remote IV_OP_LAYER_RENDER byte-exact parity.
  assert(mb_host_layer_render(4000101, 128, 96, 2.0, batch_no_img, 2) == 1);
  f = (iv_frame){
      .struct_size = sizeof(f), .abi_version = IV_WIRE_V2,
      .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER,
      .flags = FULL, .epoch = 101, .generation = 1, .serial = 1, .surface = 1, .slot = 0,
      .atlas_generation = 1, .width = W, .height = H, .scale = 2,
      .logical_width = W / 2.0f, .logical_height = H / 2.0f, .clear = {0, 0, 0, 1},
  };
  uint64_t next_seq = 1;
  iv_op lr_parity = {
      .kind = IV_OP_LAYER_RENDER,
      .u.layer_render = {.layer = 4000101, .width = 128, .height = 96, .scale = 2.0f,
                         .atlas_generation = 1, .instance_count = 2, .instances = batch_no_img},
  };
  f.op_count = 1;
  f.ops_first_seq = next_seq++;
  f.ops = &lr_parity;
  f.instance_count = 0;
  float *p = quad(4, 0, 0, 64, 48, 1, 1, 1);
  p[14] = p[15] = 1;
  p[20] = (float)(MB_LAYER_TEX + 4000101);
  id<MTLCommandBuffer> cb = [injected commandBuffer];
  iv_gpu_lease l = {0};
  assert(submit(cb, target, nil, &l) == IV_OK);
  commit_and_wait(cb);
  assert(iv_gpu_retire(gpu, &l) == IV_OK);
  ParsedReport rep = {0};
  assert(take_report(gpu, &rep) && rep.ops_applied == 1 && rep.count == 0);
  compare("remote-layer-render-vs-standalone", target, stdout);
  check_invariants(gpu);

  // (2) Direct draw vs IV_OP_LAYER_RENDER (with rect + image + glyph) pixel-exact parity!
  // First draw directly into target_direct on surface 1 (with image 77 + mask atlas).
  f.serial = 2;
  f.flags = FULL;
  f.update_count = 2;
  f.updates[0] = (iv_update){.id = IV_ATLAS_MASK, .format = IV_R8, .rect = {0, 0, 16, 16},
                             .length = sizeof(mask_px), .pixels = mask_px};
  f.updates[1] = (iv_update){.id = 77, .format = IV_BGRA8_PREMUL, .rect = {0, 0, 8, 8},
                             .length = sizeof(img_px), .pixels = img_px};
  f.op_count = 0;
  f.ops_first_seq = 0;
  f.ops = NULL;
  memcpy(scene, batch, sizeof(batch));
  f.instance_count = 3;
  cb = [injected commandBuffer];
  assert(submit(cb, target_direct, nil, &l) == IV_OK);
  commit_and_wait(cb);
  assert(iv_gpu_retire(gpu, &l) == IV_OK);

  // Now render the exact same 3-instance batch via IV_OP_LAYER_RENDER into layer 4000102
  // and sample it with a single kind=4 quad at (0,0,64,48) -> must be pixel-exact vs target_direct!
  f.serial = 3;
  f.flags = IV_FULL_FRAME;
  f.base_serial = 0;
  f.update_count = 0;
  iv_op lr_full = {
      .kind = IV_OP_LAYER_RENDER,
      .u.layer_render = {.layer = 4000102, .width = 128, .height = 96, .scale = 2.0f,
                         .atlas_generation = 1, .instance_count = 3, .instances = batch},
  };
  f.op_count = 1;
  f.ops_first_seq = next_seq++;
  f.ops = &lr_full;
  f.instance_count = 0;
  p = quad(4, 0, 0, 64, 48, 1, 1, 1);
  p[14] = p[15] = 1;
  p[20] = (float)(MB_LAYER_TEX + 4000102);
  cb = [injected commandBuffer];
  assert(submit(cb, target, nil, &l) == IV_OK);
  commit_and_wait(cb);
  assert(iv_gpu_retire(gpu, &l) == IV_OK);
  assert(take_report(gpu, &rep) && rep.ops_applied == 2 && rep.count == 0);
  compare_texs("remote-layer-render-vs-direct-img-glyph", target_direct, target);
  {
    // Verify non-empty rendered pixels: rect(4,4) reddish, image(24,24) bluish, glyph(80,32) greenish.
    uint8_t pr[4] = {0}, pi[4] = {0}, pg[4] = {0};
    read_synced_region(target, pr, 4, MTLRegionMake2D(4, 4, 1, 1));
    read_synced_region(target, pi, 4, MTLRegionMake2D(24, 24, 1, 1));
    read_synced_region(target, pg, 4, MTLRegionMake2D(80, 32, 1, 1));
    assert(pr[2] > 180 && pi[0] > 180 && pg[1] > 180);
  }
  check_invariants(gpu);

  // (3) Carried by surface 2 (with surface 2's own textures) -> pixel-exact!
  iv_frame f2 = f;
  f2.surface = 2;
  f2.serial = 1;
  f2.flags = FULL;
  f2.update_count = 2;
  f2.updates[0] = (iv_update){.id = IV_ATLAS_MASK, .format = IV_R8, .rect = {0, 0, 16, 16},
                              .length = sizeof(mask_px), .pixels = mask_px};
  f2.updates[1] = (iv_update){.id = 77, .format = IV_BGRA8_PREMUL, .rect = {0, 0, 8, 8},
                              .length = sizeof(img_px), .pixels = img_px};
  iv_op lr_s2 = lr_full;
  lr_s2.u.layer_render.layer = 4000103;
  f2.op_count = 1;
  f2.ops_first_seq = next_seq++;
  f2.ops = &lr_s2;
  f2.instance_count = 0;
  iv_frame saved_f = f;
  f = f2;
  p = quad(4, 0, 0, 64, 48, 1, 1, 1);
  p[14] = p[15] = 1;
  p[20] = (float)(MB_LAYER_TEX + 4000103);
  cb = [injected commandBuffer];
  assert(submit(cb, target2, nil, &l) == IV_OK);
  commit_and_wait(cb);
  assert(iv_gpu_retire(gpu, &l) == IV_OK);
  assert(take_report(gpu, &rep) && rep.ops_applied == 3 && rep.count == 0);
  compare_texs("remote-layer-render-carrier-surface2", target_direct, target2);
  f = saved_f;
  check_invariants(gpu);

  // (4) Validation failures (missing image, OOB atlas rect, self-reference, backdrop ref,
  //     glyph with mismatched atlas_generation) -> packet stays IV_OK, op skipped & reported
  //     with IV_OP_FAIL_LAYER_CONTENT + program_id==(u32)seq, subsequent op executes!
  {
    float bad_img[MB_INST] = {0};
    bad_img[2] = 16; bad_img[3] = 16; bad_img[5] = 4; bad_img[11] = 1; bad_img[20] = 999;  // missing img
    float bad_atlas[MB_INST] = {0};
    bad_atlas[2] = 16; bad_atlas[3] = 16; bad_atlas[5] = 1; bad_atlas[11] = 1;
    bad_atlas[12] = 4000; bad_atlas[13] = 0; bad_atlas[14] = 16; bad_atlas[15] = 16;  // OOB
    float bad_self[MB_INST] = {0};
    bad_self[2] = 16; bad_self[3] = 16; bad_self[5] = 4; bad_self[11] = 1;
    bad_self[20] = (float)(MB_LAYER_TEX + 4000104);  // self-reference
    float glyph_only[MB_INST];
    memcpy(glyph_only, b2, sizeof(glyph_only));
    float rect_only[MB_INST];
    memcpy(rect_only, batch, sizeof(rect_only));

    uint64_t s0 = next_seq;
    iv_op mix[6] = {
        {.kind = IV_OP_LAYER_RENDER, .u.layer_render = {.layer = 4000102, .width = 32, .height = 32, .scale = 2.0f, .atlas_generation = 1, .instance_count = 1, .instances = bad_img}},
        {.kind = IV_OP_LAYER_RENDER, .u.layer_render = {.layer = 4000104, .width = 32, .height = 32, .scale = 2.0f, .atlas_generation = 1, .instance_count = 1, .instances = bad_atlas}},
        {.kind = IV_OP_LAYER_RENDER, .u.layer_render = {.layer = 4000104, .width = 32, .height = 32, .scale = 2.0f, .atlas_generation = 1, .instance_count = 1, .instances = bad_self}},
        {.kind = IV_OP_LAYER_RENDER, .u.layer_render = {.layer = 4000104, .width = 32, .height = 32, .scale = 2.0f, .atlas_generation = 99, .instance_count = 1, .instances = glyph_only}},
        // Non-glyph op with mismatched atlas_generation (99 != 1) MUST SUCCEED!
        {.kind = IV_OP_LAYER_RENDER, .u.layer_render = {.layer = 4000105, .width = 32, .height = 32, .scale = 2.0f, .atlas_generation = 99, .instance_count = 1, .instances = rect_only}},
        // Valid rect op after all failures MUST STILL EXECUTE!
        {.kind = IV_OP_LAYER_RENDER, .u.layer_render = {.layer = 4000106, .width = 32, .height = 32, .scale = 2.0f, .atlas_generation = 1, .instance_count = 1, .instances = rect_only}},
    };
    next_seq += 6;
    f.serial = 4;
    f.flags = IV_FULL_FRAME;
    f.update_count = 0;
    f.op_count = 6;
    f.ops_first_seq = s0;
    f.ops = mix;
    f.instance_count = 0;
    p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000105);
    p = quad(4, 20, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000106);
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == s0 + 5 && rep.count == 4);
    for (uint32_t k = 0; k < 4; ++k) {
      assert(rep.reason[k] == IV_OP_FAIL_LAYER_CONTENT);
      assert(rep.seq[k] == (uint32_t)(s0 + k));
    }
    assert(rep.layer[0] == 4000102);  // old layer 4000102 removed on failure
    uint8_t px5[4] = {0}, px6[4] = {0};
    read_synced_region(target, px5, 4, MTLRegionMake2D(10, 10, 1, 1));
    read_synced_region(target, px6, 4, MTLRegionMake2D(50, 10, 1, 1));
    assert(px5[2] > 180 && px6[2] > 180);  // both trailing ops rendered reddish rect!
    check_invariants(gpu);
  }

  // (5) Exact-once dedup on LAYER_RENDER: render red into 4000106 at seq_a, overwrite with blue
  //     at seq_b, then replay seq_a -> must stay blue (seq_a skipped)!
  {
    float blue_rect[MB_INST] = {0};
    blue_rect[2] = 32; blue_rect[3] = 32; blue_rect[5] = 0;
    blue_rect[8] = 0.0f; blue_rect[9] = 0.1f; blue_rect[10] = 0.9f; blue_rect[11] = 1.0f;
    blue_rect[18] = 32; blue_rect[19] = 32;
    uint64_t seq_red = next_seq - 1;  // 4000106 was rendered red at seq_red
    iv_op make_blue = {
        .kind = IV_OP_LAYER_RENDER,
        .u.layer_render = {.layer = 4000106, .width = 32, .height = 32, .scale = 2.0f,
                           .atlas_generation = 1, .instance_count = 1, .instances = blue_rect},
    };
    f.serial = 5;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &make_blue;
    f.instance_count = 0;
    p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000106);
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);

    // Now replay seq_red (which had red rect) -> must be skipped by dedup, staying blue!
    float red_rect[MB_INST] = {0};
    red_rect[2] = 32; red_rect[3] = 32; red_rect[5] = 0;
    red_rect[8] = 0.9f; red_rect[9] = 0.0f; red_rect[10] = 0.0f; red_rect[11] = 1.0f;
    red_rect[18] = 32; red_rect[19] = 32;
    iv_op dup_red = {
        .kind = IV_OP_LAYER_RENDER,
        .u.layer_render = {.layer = 4000106, .width = 32, .height = 32, .scale = 2.0f,
                           .atlas_generation = 1, .instance_count = 1, .instances = red_rect},
    };
    f.serial = 6;
    f.op_count = 1;
    f.ops_first_seq = seq_red;
    f.ops = &dup_red;
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    uint8_t px_b[4] = {0};
    read_synced_region(target, px_b, 4, MTLRegionMake2D(10, 10, 1, 1));
    assert(px_b[0] > 200 && px_b[2] < 30);  // still blue!
    check_invariants(gpu);
  }

  // (6) Oversize blur layer inside LAYER_RENDER hits intermediate() -> pass_error = IV_LIMIT:
  //     must skip ONLY that op (report IV_OP_FAIL_PENDING_BUDGET), clear pass_error/flags
  //     so a trailing LAYER_RENDER in the same packet succeeds, and keep the packet IV_OK!
  {
    // Frosted glass (kind 6, tid=-1) on a 5120x5120 layer (100 MiB dst fits in 128 MiB live,
    // while glass capture + blur intermediates exceed 128 MiB scratch -> pass_error = IV_LIMIT).
    float huge_glass[MB_INST] = {0};
    huge_glass[2] = 5120; huge_glass[3] = 5120; huge_glass[5] = 6;
    huge_glass[11] = 1; huge_glass[18] = 5120; huge_glass[19] = 5120;
    huge_glass[20] = -1; huge_glass[21] = 20; huge_glass[22] = 1;
    float ok_rect[MB_INST] = {0};
    ok_rect[2] = 16; ok_rect[3] = 16; ok_rect[5] = 0; ok_rect[9] = 1; ok_rect[11] = 1;
    ok_rect[18] = 16; ok_rect[19] = 16;
    iv_op lr_pair[2] = {
        {.kind = IV_OP_LAYER_RENDER,
         .u.layer_render = {.layer = 4000107, .width = 5120, .height = 5120, .scale = 1.0f,
                            .atlas_generation = 1, .instance_count = 1, .instances = huge_glass}},
        {.kind = IV_OP_LAYER_RENDER,
         .u.layer_render = {.layer = 4000108, .width = 32, .height = 32, .scale = 2.0f,
                            .atlas_generation = 1, .instance_count = 1, .instances = ok_rect}},
    };
    f.serial = 7;
    f.flags = IV_FULL_FRAME;
    f.op_count = 2;
    f.ops_first_seq = next_seq;
    next_seq += 2;
    f.ops = lr_pair;
    f.instance_count = 0;
    quad(0, 0, 0, 16, 16, 0.2f, 0.8f, 0.2f);
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);  // packet MUST stay IV_OK!
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.layer[0] == 4000107 &&
           rep.reason[0] == IV_OP_FAIL_LAYER_PENDING);
    check_invariants(gpu);
  }

  // (7) Glass capture slot invalidation after LAYER_RENDER (kills K4):
  //     (a) glass cached over layer 4000109 (red) is invalidated when another LAYER_RENDER runs;
  //     (b) on a kept frame redrawing layer 4000109 from red to blue, scene glass over 4000109
  //         must NOT reuse the stale red glass capture (pixel must turn blue).
  {
    float red_fill[MB_INST] = {0};
    red_fill[2] = 64; red_fill[3] = 64; red_fill[5] = 0;
    red_fill[8] = 0.95f; red_fill[9] = 0.05f; red_fill[10] = 0.05f; red_fill[11] = 1.0f;
    red_fill[18] = 64; red_fill[19] = 64;
    float blue_fill[MB_INST] = {0};
    blue_fill[2] = 64; blue_fill[3] = 64; blue_fill[5] = 0;
    blue_fill[8] = 0.05f; blue_fill[9] = 0.05f; blue_fill[10] = 0.95f; blue_fill[11] = 1.0f;
    blue_fill[18] = 64; blue_fill[19] = 64;

    // 7a: populate layer 4000109 (red) + scene glass over 4000109.
    iv_op lr_red = {.kind = IV_OP_LAYER_RENDER,
                    .u.layer_render = {.layer = 4000109, .width = 64, .height = 64, .scale = 1.0f,
                                       .atlas_generation = 1, .instance_count = 1, .instances = red_fill}};
    f.serial = 8;
    f.flags = IV_FULL_FRAME;
    f.base_serial = 0;
    f.damage_count = 0;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &lr_red;
    f.instance_count = 0;
    p = quad(4, 10, 10, 64, 64, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000109);
    float *g = quad(5, 14, 14, 48, 48, 1, 1, 1);
    g[11] = 0.25f; g[20] = -1; g[21] = 3;
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    assert(iv_gpu_test_glass_valid_for_layer(4000109) >= 1);
    uint8_t px_red[4] = {0};
    read_synced_region(target, px_red, 4, MTLRegionMake2D(60, 60, 1, 1));
    assert(px_red[2] > px_red[0] + 60);  // BGRA: R > B

    // 7b: unrelated LAYER_RENDER with empty scene must invalidate shared glass slots.
    iv_op lr_other = {.kind = IV_OP_LAYER_RENDER,
                      .u.layer_render = {.layer = 4000110, .width = 16, .height = 16, .scale = 1.0f,
                                         .atlas_generation = 1, .instance_count = 1, .instances = blue_fill}};
    f.serial = 9;
    f.flags = IV_FULL_FRAME;
    f.base_serial = 0;
    f.damage_count = 0;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &lr_other;
    f.instance_count = 0;
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    assert(iv_gpu_test_glass_valid_for_layer(4000109) == 0);

    // 7c: re-populate glass slot over red layer 4000109.
    f.serial = 10;
    f.flags = IV_FULL_FRAME;
    f.base_serial = 0;
    f.damage_count = 0;
    f.op_count = 0;
    f.ops_first_seq = 0;
    f.ops = NULL;
    f.instance_count = 0;
    p = quad(4, 10, 10, 64, 64, 1, 1, 1);
    p[14] = p[15] = 1;
    p[20] = (float)(MB_LAYER_TEX + 4000109);
    g = quad(5, 14, 14, 48, 48, 1, 1, 1);
    g[11] = 0.25f; g[20] = -1; g[21] = 3;
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(iv_gpu_test_glass_valid_for_layer(4000109) >= 1);

    // 7d: kept frame (flags=0, partial damage over the glass) redrawing layer 4000109 to BLUE:
    //     glass must re-capture the updated blue layer instead of reusing the stale red slot!
    iv_op lr_blue = {.kind = IV_OP_LAYER_RENDER,
                     .u.layer_render = {.layer = 4000109, .width = 64, .height = 64, .scale = 1.0f,
                                        .atlas_generation = 1, .instance_count = 1, .instances = blue_fill}};
    f.serial = 11;
    f.flags = 0;
    f.base_serial = 10;
    f.damage_count = 1;
    f.damage[0] = (iv_rect){20, 20, 128, 128};
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &lr_blue;
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    uint8_t px_blue[4] = {0};
    read_synced_region(target, px_blue, 4, MTLRegionMake2D(60, 60, 1, 1));
    assert(px_blue[0] > px_blue[2] + 60);  // BGRA: B > R (not stale red!)
    f.damage_count = 0;
    check_invariants(gpu);
  }

  mb_host_layer_destroy(4000101);
  assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
  assert(iv_gpu_unbind(gpu, 2, 1) == IV_OK);
  assert(iv_gpu_destroy(gpu) == IV_OK);
  puts("remote layer_render v2 (parity, carrier-s2, content-fail, atlas-gen, dedup, invariants): ok");
}

extern int iv_gpu_test_layer_info(iv_gpu *gpu, uint32_t id, uint32_t *fmt_is_bgra8, uint32_t *mip_levels);
extern uint64_t iv_gpu_test_g3d_rt_mem_bytes(iv_gpu *gpu);
extern void *iv_gpu_test_layer_texture(iv_gpu *gpu, uint32_t id);
extern size_t iv_gpu_test_set_live_bytes(iv_gpu *gpu, size_t bytes);
extern void iv_gpu_test_poison_next_mesh_dst(void);
extern void iv_gpu_test_shader_stats(iv_gpu *gpu, uint32_t *programs, uint32_t *layers, uint64_t *layer_bytes);
extern int iv_gpu_test_mesh_ready(void);

static void mesh_fill_cmd(float *c, int io, int ic, int bv, int t0, int t1, int bm, int sm, float alpha,
                          float s1r, float s1g, float s1b, float s1a,
                          float s2r, float s2g, float s2b, float s2a,
                          float tr, float tg, float tb) {
  memset(c, 0, 24 * sizeof(float));
  c[0] = (float)io; c[1] = (float)ic; c[2] = (float)bv;
  c[3] = (float)t0; c[4] = (float)t1; c[5] = (float)bm; c[6] = (float)sm; c[7] = alpha;
  c[8] = 8.0f; c[9] = 8.0f; c[10] = 1.0f / 8.0f; c[11] = 1.0f / 8.0f;
  c[12] = s1r; c[13] = s1g; c[14] = s1b; c[15] = s1a;
  c[16] = s2r; c[17] = s2g; c[18] = s2b; c[19] = s2a;
  c[20] = tr;  c[21] = tg;  c[22] = tb;  c[23] = 0.0f;
}

static void test_mesh_draw_v2(void) {
  // (0) IV_CAP_MESH without IV_CAP_SHADER must be rejected by iv_gpu_create.
  {
    iv_gpu_device bad_dev = {
        .struct_size = sizeof(bad_dev), .backend = IV_GPU_METAL, .abi_version = IV_WIRE_V2,
        .capabilities = IV_CAP_MESH, .epoch = 200,
        .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
    };
    iv_gpu *tmp_gpu = NULL;
    assert(iv_gpu_create(&bad_dev, &tmp_gpu) == IV_UNSUPPORTED && tmp_gpu == NULL);
  }

  iv_gpu_device d = {
      .struct_size = sizeof(d), .backend = IV_GPU_METAL, .abi_version = IV_WIRE_V2,
      .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH, .epoch = 201,
      .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
  };
  assert(iv_gpu_create(&d, &gpu) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);

  id<MTLTexture> target16 = texture(16, 16, NULL);
  id<MTLTexture> target16_b = texture(16, 16, NULL);
  const char *src0 = "float4 invar_frag(float2 uv) { return float4(uv.x * 0.8f, uv.y * 0.8f, (1.0f - uv.x) * 0.6f, 0.8f); }";
  const char *src1 = "float4 invar_frag(float2 uv) { return float4(uv.x, 1.0f - uv.y, 0.5f, 0.25f + 0.75f * uv.y); }";
  const float verts[8 * 4] = {
      0.0f,  0.0f,  0.0f, 0.0f,
      16.0f, 0.0f,  1.0f, 0.0f,
      16.0f, 16.0f, 1.0f, 1.0f,
      0.0f,  16.0f, 0.0f, 1.0f,
      1.0f,  2.0f,  0.05f, 0.1f,
      15.0f, 1.0f,  0.95f, 0.05f,
      14.0f, 15.0f, 0.9f,  0.95f,
      2.0f,  14.0f, 0.1f,  0.9f,
  };
  const uint32_t indices[12] = {0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3};
  int s0 = MB_LAYER_TEX + 4000301;
  int s1 = MB_LAYER_TEX + 4000302;
  int smiss = MB_LAYER_TEX + 4000399;
  struct {
    const char *name;
    int t0, t1, bm, sm;
    float alpha;
    float s1[4], s2[4], tint[3];
  } cases[IV_MESH_REF_CASES] = {
      {"bm0_sm0_tex0",        s0,    0,  0, 0, 0.85f, {0,0,0,0}, {0,0,0,0}, {0.9f, 0.8f, 1.0f}},
      {"bm0_sm0_dual",        s0,    s1, 0, 0, 0.9f,  {1,0,0,0}, {0,1,0,0}, {1.0f, 0.95f, 0.85f}},
      {"bm1_sm1_mul",         s0,    s1, 1, 1, 0.8f,  {0,0,1,0}, {0,0,0,0}, {0.9f, 0.85f, 0.8f}},
      {"bm2_sm0_add",         s0,    0,  2, 0, 0.7f,  {0,0,0,0}, {0,0,0,0}, {0.6f, 0.7f, 0.8f}},
      {"bm3_sm2_mask_r",      s0,    0,  3, 2, 0.9f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm4_sm2_mask_g",      s0,    0,  4, 2, 0.8f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm5_sm2_mask_b",      s0,    0,  5, 2, 0.7f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm6_sm2_mask_a",      s0,    0,  6, 2, 0.95f, {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
      {"bm0_sm1_notex",       0,     0,  0, 1, 0.5f,  {0,0,0,0}, {0,0,0,0}, {0.8f, 0.4f, 0.2f}},
      {"bm0_sm1_missing_src", smiss, 0,  0, 1, 0.9f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
  };

  // (1) Same-packet SHADER_RUN -> 10 MESH_DRAW ops compared byte-for-byte against
  //     pre-refactor standalone reference pixels (iv_mesh_ref_pixels.h).
  float all_cmds[IV_MESH_REF_CASES][2 * 24];
  iv_op ops[4 + IV_MESH_REF_CASES];
  memset(ops, 0, sizeof(ops));
  ops[0] = (iv_op){.kind = IV_OP_PROGRAM,
                   .u.program = {.id = 901, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)strlen(src0), .source = src0}};
  ops[1] = (iv_op){.kind = IV_OP_PROGRAM,
                   .u.program = {.id = 902, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)strlen(src1), .source = src1}};
  ops[2] = (iv_op){.kind = IV_OP_SHADER_RUN,
                   .u.shader_run = {.program = 901, .layer = 4000301, .width = 16, .height = 16}};
  ops[3] = (iv_op){.kind = IV_OP_SHADER_RUN,
                   .u.shader_run = {.program = 902, .layer = 4000302, .width = 16, .height = 16}};
  for (int ci = 0; ci < IV_MESH_REF_CASES; ++ci) {
    mesh_fill_cmd(all_cmds[ci], 0, 6, 0, 0, 0, 0, 0, 0.5f, 0,0,0,0, 0,0,0,0, 0.4f, 0.5f, 0.6f);
    mesh_fill_cmd(all_cmds[ci] + 24, 6, 6, 4, cases[ci].t0, cases[ci].t1, cases[ci].bm, cases[ci].sm, cases[ci].alpha,
                  cases[ci].s1[0], cases[ci].s1[1], cases[ci].s1[2], cases[ci].s1[3],
                  cases[ci].s2[0], cases[ci].s2[1], cases[ci].s2[2], cases[ci].s2[3],
                  cases[ci].tint[0], cases[ci].tint[1], cases[ci].tint[2]);
    ops[4 + ci] = (iv_op){
        .kind = IV_OP_MESH_DRAW,
        .u.mesh_draw = {
            .layer = (uint32_t)(4000310 + ci), .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
            .vertex_count = 8, .index_count = 12, .command_count = 2,
            .verts = verts, .indices = indices, .cmds = all_cmds[ci],
        },
    };
  }
  uint64_t next_seq = 1;
  uint64_t serial = 1;
  f = (iv_frame){
      .struct_size = sizeof(f), .abi_version = IV_WIRE_V2,
      .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH,
      .flags = FULL, .epoch = 201, .generation = 1, .serial = serial++, .surface = 1, .slot = 0,
      .atlas_generation = 1, .width = 16, .height = 16, .scale = 1,
      .logical_width = 16, .logical_height = 16, .clear = {0, 0, 0, 0},
      .op_count = 4 + IV_MESH_REF_CASES, .ops_first_seq = next_seq, .ops = ops,
  };
  next_seq += 4 + IV_MESH_REF_CASES;
  f.instance_count = 0;
  id<MTLCommandBuffer> cb = [injected commandBuffer];
  iv_gpu_lease l = {0};
  assert(submit(cb, target16, nil, &l) == IV_OK);
  commit_and_wait(cb);
  assert(iv_gpu_retire(gpu, &l) == IV_OK);
  ParsedReport rep = {0};
  assert(take_report(gpu, &rep) && rep.ops_applied == 4 + IV_MESH_REF_CASES && rep.count == 1);
  assert(rep.reason[0] == IV_OP_FAIL_LAYER_INPUT_MISSING && rep.layer[0] == 4000319 &&
         rep.seq[0] == (uint32_t)(4 + IV_MESH_REF_CASES) && rep.aux[0] == 0 && rep.fail_total == 1);
  check_invariants(gpu);

  // Sample each rendered target layer 1:1 into target16 and compare byte-for-byte with pre-refactor ref pixels!
  uint8_t got[IV_MESH_REF_BYTES];
  for (int ci = 0; ci < IV_MESH_REF_CASES; ++ci) {
    f.serial = serial++;
    f.flags = IV_FULL_FRAME;
    f.base_serial = 0;
    f.op_count = 0;
    f.ops_first_seq = 0;
    f.ops = NULL;
    f.instance_count = 0;
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1;
    p[18] = 16; p[19] = 16;
    p[20] = (float)(MB_LAYER_TEX + 4000310 + ci);
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    int diff = 0;
    for (int i = 0; i < IV_MESH_REF_BYTES; ++i)
      if (got[i] != iv_mesh_ref_pixels[ci][i]) ++diff;
    if (diff) fprintf(stderr, "mesh ref mismatch case %d (%s): diff=%d\n", ci, cases[ci].name, diff);
    assert(diff == 0);
  }
  puts("remote mesh_draw ref-pixel parity (10 cases, all 7 blend modes + 3 shader modes + missing src): ok");

  // (2) Same-packet LAYER_RENDER -> MESH_DRAW source resolution (packet-local layers).
  {
    float lr_green[MB_INST] = {0};
    lr_green[2] = 16; lr_green[3] = 16; lr_green[5] = 0;
    lr_green[9] = 1.0f; lr_green[11] = 1.0f; lr_green[18] = 16; lr_green[19] = 16;
    float cmd_lr[24];
    mesh_fill_cmd(cmd_lr, 0, 6, 0, MB_LAYER_TEX + 4000330, 0, 0, 0, 1.0f,
                  0,0,0,0, 0,0,0,0, 1.0f, 1.0f, 1.0f);
    iv_op chain[2] = {
        {.kind = IV_OP_LAYER_RENDER,
         .u.layer_render = {.layer = 4000330, .width = 16, .height = 16, .scale = 1.0f,
                            .atlas_generation = 1, .instance_count = 1, .instances = lr_green}},
        {.kind = IV_OP_MESH_DRAW,
         .u.mesh_draw = {.layer = 4000331, .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
                         .vertex_count = 4, .index_count = 6, .command_count = 1,
                         .verts = verts, .indices = indices, .cmds = cmd_lr}},
    };
    f.serial = serial++;
    f.flags = IV_FULL_FRAME;
    f.op_count = 2;
    f.ops_first_seq = next_seq;
    next_seq += 2;
    f.ops = chain;
    f.instance_count = 0;
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 4000331);
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 0);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    uint8_t *mid = got + (8 * 16 + 8) * 4;
    assert(mid[0] == 0 && mid[1] == 255 && mid[2] == 0 && mid[3] == 255);  // BGRA green!
  }

  // (3) Sequence deduplication with clear==false additive blend + clear==false on fresh target.
  {
    float cmd_add[24];
    mesh_fill_cmd(cmd_add, 0, 6, 0, 0, 0, 2 /* add */, 0, 0.2f,
                  0,0,0,0, 0,0,0,0, 1.0f, 1.0f, 1.0f);
    // Fresh target 4000340 with clear=0 (must clear uninitialized VRAM first, then add 0.2 -> 51).
    iv_op m1 = {.kind = IV_OP_MESH_DRAW,
                .u.mesh_draw = {.layer = 4000340, .width = 16, .height = 16, .flags = 0,
                                .vertex_count = 4, .index_count = 6, .command_count = 1,
                                .verts = verts, .indices = indices, .cmds = cmd_add}};
    uint64_t seq1 = next_seq++;
    f.serial = serial++;
    f.flags = IV_FULL_FRAME;
    f.op_count = 1; f.ops_first_seq = seq1; f.ops = &m1;
    f.instance_count = 0;
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 4000340);
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(got[0] == 51 && got[1] == 51 && got[2] == 51 && got[3] == 51);

    // Second op (seq2) with clear=0 adds another 0.2 -> 102.
    uint64_t seq2 = next_seq++;
    f.serial = serial++;
    f.op_count = 1; f.ops_first_seq = seq2; f.ops = &m1;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(got[0] == 102 && got[3] == 102);

    // Replay seq2 again: must be deduplicated, pixel stays 102 (not 153)!
    f.serial = serial++;
    f.op_count = 1; f.ops_first_seq = seq2; f.ops = &m1;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(got[0] == 102 && got[3] == 102);

    // Now clear=1 must reset to 51 (catches "ignore clear" mutation!).
    iv_op m_clr = m1;
    m_clr.u.mesh_draw.flags = IV_MESH_FLAG_CLEAR;
    f.serial = serial++;
    f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &m_clr;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(got[0] == 51 && got[3] == 51);
  }

  // (4) SHADER_RUN(MIPMAPS) then MESH_DRAW(clear=0) on same layer -> rebuilt as BGRA8, 1 mip, cleared!
  {
    const float small_verts[4 * 4] = {
        0.0f, 0.0f, 0.0f, 0.0f,
        4.0f, 0.0f, 1.0f, 0.0f,
        4.0f, 4.0f, 1.0f, 1.0f,
        0.0f, 4.0f, 0.0f, 1.0f,
    };
    float cmd_small[24];
    mesh_fill_cmd(cmd_small, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0,0,0,0, 0,0,0,0, 0.0f, 1.0f, 0.0f);
    iv_op seq_rebuild[3] = {
        {.kind = IV_OP_PROGRAM,
         .u.program = {.id = 903, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(k_msl_const) - 1), .source = k_msl_const}},
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 903, .layer = 4000350, .width = 16, .height = 16,
                          .flags = IV_SHADER_FLAG_MIPMAPS,
                          .uniform_count = 4, .uniforms = {1.0f, 0.0f, 0.0f, 1.0f}}},
        {.kind = IV_OP_MESH_DRAW,
         .u.mesh_draw = {.layer = 4000350, .width = 16, .height = 16, .flags = 0 /* clear=0 */,
                         .vertex_count = 4, .index_count = 6, .command_count = 1,
                         .verts = small_verts, .indices = indices, .cmds = cmd_small}},
    };
    f.serial = serial++;
    f.flags = IV_FULL_FRAME;
    f.op_count = 3; f.ops_first_seq = next_seq; next_seq += 3; f.ops = seq_rebuild;
    f.instance_count = 0;
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 4000350);
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 0);
    uint32_t is_bgra = 0, mips = 0;
    assert(iv_gpu_test_layer_info(gpu, 4000350, &is_bgra, &mips) == 1);
    assert(is_bgra == 1 && mips == 1);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    // (1,1) is green from small_verts; (12,12) MUST be transparent black (cleared on rebuild, not stale red!).
    uint8_t *tl = got + (1 * 16 + 1) * 4;
    uint8_t *br = got + (12 * 16 + 12) * 4;
    assert(tl[1] == 255 && tl[2] == 0 && br[0] == 0 && br[1] == 0 && br[2] == 0 && br[3] == 0);
  }

  // (5) Budget failure does NOT fail packet, removes existing target, subsequent op still executes;
  //     and vbuf/ibuf pending budget test.
  {
    // 5a: huge target 8192x8192 (256 MiB > 128 MiB live budget) -> IV_OP_FAIL_MESH_BUDGET,
    //     removes existing layer 4000340, next op on 4000341 still succeeds!
    float cmd_ok[24];
    mesh_fill_cmd(cmd_ok, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0,0,0,0, 0,0,0,0, 0.0f, 0.0f, 1.0f);
    iv_op pair[2] = {
        {.kind = IV_OP_MESH_DRAW,
         .u.mesh_draw = {.layer = 4000340, .width = 8192, .height = 8192, .flags = IV_MESH_FLAG_CLEAR,
                         .vertex_count = 4, .index_count = 6, .command_count = 1,
                         .verts = verts, .indices = indices, .cmds = cmd_ok}},
        {.kind = IV_OP_MESH_DRAW,
         .u.mesh_draw = {.layer = 4000341, .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
                         .vertex_count = 4, .index_count = 6, .command_count = 1,
                         .verts = verts, .indices = indices, .cmds = cmd_ok}},
    };
    f.serial = serial++;
    f.flags = IV_FULL_FRAME;
    uint64_t s_fail = next_seq;
    f.op_count = 2; f.ops_first_seq = next_seq; next_seq += 2; f.ops = pair;
    f.instance_count = 0;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 1);
    assert(rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET && rep.seq[0] == (uint32_t)s_fail &&
           rep.layer[0] == 4000340 && rep.aux[0] == 0);
    assert(!iv_gpu_test_has_layer(gpu, 4000340));
    assert(iv_gpu_test_has_layer(gpu, 4000341));
    check_invariants(gpu);

    // 5b: Fill pending to within ~1 MiB of MAX_BYTES (128 MiB) using f16 layers in slot 0 (unretired),
    //     drop them in slot 1 (so live drops to ~0 while pending stays ~127 MiB), then run MESH_DRAW
    //     on existing tiny 16x16 layer 4000341 with ~1.9 MiB vbuf -> MUST report IV_OP_FAIL_MESH_PENDING!
    iv_op fill_ops[32];
    int n_fill = 0;
    for (int i = 0; i < 3; ++i) {
      fill_ops[n_fill++] = (iv_op){.kind = IV_OP_SHADER_RUN,
                                   .u.shader_run = {.program = 903, .layer = (uint32_t)(4000360 + i),
                                                    .width = 2048, .height = 2048, .flags = IV_SHADER_FLAG_FLOAT16,
                                                    .uniform_count = 4, .uniforms = {1.0f, 0.0f, 0.0f, 1.0f}}};
    }
    f.serial = serial++;
    f.flags = IV_FULL_FRAME;
    f.slot = 0;
    f.op_count = (uint32_t)n_fill; f.ops_first_seq = next_seq; next_seq += (uint64_t)n_fill; f.ops = fill_ops;
    f.instance_count = 0;
    cb = [injected commandBuffer];
    iv_gpu_lease held_lease0 = {0};
    assert(submit(cb, target16, nil, &held_lease0) == IV_OK);
    commit_and_wait(cb);
    assert(take_report(gpu, &rep) && rep.count == 0);
    // Top up in 1 MiB steps (512x256 f16) on slot 1 until headroom is in [256 KiB, 1.5 MiB].
    int top_n = 0;
    while (IV_GPU_LIVE_BYTES - iv_gpu_test_total_bytes(gpu) > 1500000U && top_n < 40) {
      iv_op step = {.kind = IV_OP_SHADER_RUN,
                    .u.shader_run = {.program = 903, .layer = (uint32_t)(4000370 + top_n),
                                     .width = 512, .height = 256, .flags = IV_SHADER_FLAG_FLOAT16,
                                     .uniform_count = 4, .uniforms = {1.0f, 0.0f, 0.0f, 1.0f}}};
      f.serial = serial++;
      f.slot = 1;
      f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &step;
      cb = [injected commandBuffer];
      assert(submit(cb, target16_b, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      assert(take_report(gpu, &rep) && rep.count == 0);
      ++top_n;
    }
    // Pin all topped-up layers in slot 1 (unretired) by sampling them? Even simpler: keep them live
    // AND keep held_lease0 unretired! Wait: live is ~127 MiB, so let's pin the topped-up layers in slot 1
    // by running one shader pass reading 4 at a time? No — just create all of them in a single packet on slot 1!
    // Drop them first, retire held_lease0, then create 3x32MiB + top_n x 1MiB in ONE packet on slot 0!
    {
      iv_op drops[44];
      for (int i = 0; i < 3; ++i)
        drops[i] = (iv_op){.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = (uint32_t)(4000360 + i)}};
      for (int i = 0; i < top_n; ++i)
        drops[3 + i] = (iv_op){.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = (uint32_t)(4000370 + i)}};
      f.serial = serial++; f.slot = 1;
      f.op_count = (uint32_t)(3 + top_n); f.ops_first_seq = next_seq; next_seq += (uint64_t)(3 + top_n); f.ops = drops;
      cb = [injected commandBuffer];
      assert(submit(cb, target16_b, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      assert(iv_gpu_retire(gpu, &held_lease0) == IV_OK);
      take_report(gpu, &rep);
    }
    // Now allocate all (3 + top_n) layers in ONE packet on slot 0 so ALL ~127 MiB are pinned in pending!
    iv_op pin_all[44];
    for (int i = 0; i < 3; ++i)
      pin_all[i] = (iv_op){.kind = IV_OP_SHADER_RUN,
                           .u.shader_run = {.program = 903, .layer = (uint32_t)(4000360 + i),
                                            .width = 2048, .height = 2048, .flags = IV_SHADER_FLAG_FLOAT16,
                                            .uniform_count = 4, .uniforms = {1.0f, 0.0f, 0.0f, 1.0f}}};
    for (int i = 0; i < top_n; ++i)
      pin_all[3 + i] = (iv_op){.kind = IV_OP_SHADER_RUN,
                               .u.shader_run = {.program = 903, .layer = (uint32_t)(4000370 + i),
                                                .width = 512, .height = 256, .flags = IV_SHADER_FLAG_FLOAT16,
                                                .uniform_count = 4, .uniforms = {1.0f, 0.0f, 0.0f, 1.0f}}};
    f.serial = serial++; f.slot = 0;
    f.op_count = (uint32_t)(3 + top_n); f.ops_first_seq = next_seq; next_seq += (uint64_t)(3 + top_n); f.ops = pin_all;
    cb = [injected commandBuffer];
    iv_gpu_lease held_lease = {0};
    assert(submit(cb, target16, nil, &held_lease) == IV_OK);
    commit_and_wait(cb);
    assert(take_report(gpu, &rep) && rep.count == 0);
    // Drop them all on slot 1 -> live drops to ~0, while pending stays ~127 MiB (headroom < 1.5 MiB)!
    {
      iv_op drops[44];
      for (int i = 0; i < 3; ++i)
        drops[i] = (iv_op){.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = (uint32_t)(4000360 + i)}};
      for (int i = 0; i < top_n; ++i)
        drops[3 + i] = (iv_op){.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = (uint32_t)(4000370 + i)}};
      f.serial = serial++; f.slot = 1;
      f.op_count = (uint32_t)(3 + top_n); f.ops_first_seq = next_seq; next_seq += (uint64_t)(3 + top_n); f.ops = drops;
      cb = [injected commandBuffer];
      assert(submit(cb, target16_b, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      take_report(gpu, &rep);
    }

    // Now live is tiny, pending is ~126 MiB (headroom < 2 MiB), and we submit a MESH_DRAW on an
    // existing tiny 16x16 layer (4000341) with ~1.9 MiB vbuf so dst needs 0 new bytes but vbuf pushes pending > 128 MiB!
    const uint32_t big_vc = 120000;  // 120000 * 16 = 1.92 MB
    float *big_v = calloc(big_vc * 4, sizeof(float));
    assert(big_v);
    iv_op big_mesh = {
        .kind = IV_OP_MESH_DRAW,
        .u.mesh_draw = {.layer = 4000341, .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
                        .vertex_count = big_vc, .index_count = 6, .command_count = 1,
                        .verts = big_v, .indices = indices, .cmds = cmd_ok},
    };
    uint8_t *big_pkt = malloc(IV_MAX_BYTES);
    assert(big_pkt);
    f.serial = serial++;
    f.slot = 1;
    f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &big_mesh;
    size_t big_sz = 0;
    assert(iv_wire_encode(&f, scene, 0, big_pkt, IV_MAX_BYTES, &big_sz) == IV_OK);
    cb = [injected commandBuffer];
    iv_gpu_pass bpass = {.struct_size = sizeof(bpass), .backend = IV_GPU_METAL, .surface = 1, .slot = 1,
                         .native.metal = {(__bridge void *)cb, (__bridge void *)target16_b, NULL}};
    assert(iv_gpu_encode(gpu, &bpass, big_pkt, big_sz, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 1);
    assert(rep.reason[0] == IV_OP_FAIL_LAYER_PENDING && rep.seq[0] == (uint32_t)(next_seq - 1) &&
           rep.layer[0] == 4000341 && rep.aux[0] == 0);
    assert(!iv_gpu_test_has_layer(gpu, 4000341));

    // (5c) Source-texture pending tracking + target removal on !tracked_ok:
    //      Create a 4 MiB source layer (4000342) and a tiny existing target layer (4000343) while
    //      held_lease holds ~126 MiB pending -> a tiny MESH_DRAW sampling 4000342 into 4000343
    //      passes the vbuf/ibuf precheck, fails track(pending, tx0), removes 4000343, and reports PENDING.
    {
      iv_op mk_src = {.kind = IV_OP_SHADER_RUN,
                      .u.shader_run = {.program = 901, .layer = 4000342, .width = 2560, .height = 2560}};
      iv_op mk_dst = {.kind = IV_OP_SHADER_RUN,
                      .u.shader_run = {.program = 901, .layer = 4000343, .width = 16, .height = 16}};
      iv_op mk_pair[2] = {mk_src, mk_dst};
      assert(iv_gpu_retire(gpu, &held_lease) == IV_OK);
      f.serial = serial++; f.slot = 0;
      f.op_count = 2; f.ops_first_seq = next_seq; next_seq += 2; f.ops = mk_pair;
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      take_report(gpu, &rep);
      assert(iv_gpu_test_has_layer(gpu, 4000342) && iv_gpu_test_has_layer(gpu, 4000343));
      // Hold ~72 MiB in held_lease (slot 0), drop them, then hold another ~26 MiB in held_lease2 (slot 1)
      // and drop it -> live ~46 MiB, pending ~118 MiB (~10 MiB headroom < 26 MiB source 4000342).
      iv_op hold_ops[2] = {
          {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 901, .layer = 4000350, .width = 3200, .height = 3200}},
          {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 901, .layer = 4000351, .width = 3200, .height = 3200}},
      };
      f.serial = serial++; f.slot = 0;
      f.op_count = 2; f.ops_first_seq = next_seq; next_seq += 2; f.ops = hold_ops;
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &held_lease) == IV_OK);
      commit_and_wait(cb);
      iv_op drop_hold[2] = {
          {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000350}},
          {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000351}},
      };
      f.serial = serial++; f.slot = 1;
      f.op_count = 2; f.ops_first_seq = next_seq; next_seq += 2; f.ops = drop_hold;
      cb = [injected commandBuffer];
      assert(submit(cb, target16_b, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      take_report(gpu, &rep);
      iv_op hold2 = {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 901, .layer = 4000352, .width = 3200, .height = 3200}};
      iv_gpu_lease held_lease2 = {0};
      f.serial = serial++; f.slot = 1;
      f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &hold2;
      cb = [injected commandBuffer];
      assert(submit(cb, target16_b, nil, &held_lease2) == IV_OK);
      commit_and_wait(cb);
      id<MTLTexture> target16_c = texture(16, 16, NULL);
      iv_op drop2 = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000352}};
      f.serial = serial++; f.slot = 2;
      f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &drop2;
      cb = [injected commandBuffer];
      assert(submit(cb, target16_c, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      take_report(gpu, &rep);
      // Now submit tiny MESH_DRAW into existing 4000343 sampling 26 MiB source 4000342 -> track(pending, tx0) fails!
      float cmd_tx0[24];
      mesh_fill_cmd(cmd_tx0, 0, 6, 0, MB_LAYER_TEX + 4000342, 0, 0, 0, 1.0f, 0,0,0,0, 0,0,0,0, 1,1,1);
      iv_op m_tx0 = {.kind = IV_OP_MESH_DRAW,
                     .u.mesh_draw = {.layer = 4000343, .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
                                     .vertex_count = 4, .index_count = 6, .command_count = 1,
                                     .verts = verts, .indices = indices, .cmds = cmd_tx0}};
      f.serial = serial++; f.slot = 2;
      f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &m_tx0;
      cb = [injected commandBuffer];
      assert(submit(cb, target16_c, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_LAYER_PENDING &&
             rep.layer[0] == 4000343);
      assert(!iv_gpu_test_has_layer(gpu, 4000343));  // failed write removed existing target
      assert(iv_gpu_retire(gpu, &held_lease2) == IV_OK);
      assert(iv_gpu_retire(gpu, &held_lease) == IV_OK);
      iv_op drop_s = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000342}};
      f.serial = serial++; f.slot = 0; f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &drop_s;
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      take_report(gpu, &rep);
    }
    free(big_v);
    free(big_pkt);
    f.slot = 0;
    check_invariants(gpu);
  }

  // (5d) Fresh-target clear with flags=0, float16->BGRA8 rebuild,
  //      touched_layers glass invalidation, and IV_MAX_LAYERS limit boundary.
  {
    // Poison newly allocated mesh target to magenta, draw tiny triangle at [8..15] with flags=0
    //      -> (clear_flag || fresh) must clear pixel (0,0) to (0,0,0,0)!
    const float sub_verts[4 * 4] = {
        8.0f, 8.0f, 0, 0,  15.0f, 8.0f, 1, 0,  15.0f, 15.0f, 1, 1,  8.0f, 15.0f, 0, 1,
    };
    float cmd_noclr[24];
    mesh_fill_cmd(cmd_noclr, 0, 6, 0, 0, 0, 0, 1, 1.0f, 0,0,0,0, 0,0,0,0, 0.2f, 0.9f, 0.2f);
    iv_op m_fresh = {.kind = IV_OP_MESH_DRAW,
                     .u.mesh_draw = {.layer = 4000375, .width = 16, .height = 16, .flags = 0,
                                     .vertex_count = 4, .index_count = 6, .command_count = 1,
                                     .verts = sub_verts, .indices = indices, .cmds = cmd_noclr}};
    iv_gpu_test_poison_next_mesh_dst();
    f.serial = serial++; f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &m_fresh; f.instance_count = 0;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    // Sample 4000375 into target16 and verify pixel (0,0) is (0,0,0,0), not poisoned magenta (255,0,255,255).
    f.serial = serial++; f.op_count = 0; f.ops_first_seq = 0; f.ops = NULL; f.instance_count = 0;
    float *q0 = quad(4, 0, 0, 16, 16, 1, 1, 1);
    q0[14] = q0[15] = 1; q0[18] = 16; q0[19] = 16; q0[20] = (float)(MB_LAYER_TEX + 4000375);
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    uint8_t px0[4] = {99, 99, 99, 99};
    read_synced_region(target16, px0, 4, MTLRegionMake2D(0, 0, 1, 1));
    assert(px0[0] == 0 && px0[1] == 0 && px0[2] == 0 && px0[3] == 0);

    // Existing RGBA16Float layer rebuilt as BGRA8Unorm on MESH_DRAW.
    iv_op mk_f16 = {.kind = IV_OP_SHADER_RUN,
                    .u.shader_run = {.program = 901, .layer = 4000376, .width = 16, .height = 16,
                                     .flags = IV_SHADER_FLAG_FLOAT16}};
    f.serial = serial++; f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &mk_f16; f.instance_count = 0;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    uint32_t is_bgra8 = 99, mips = 99;
    assert(iv_gpu_test_layer_info(gpu, 4000376, &is_bgra8, &mips) == 1 && is_bgra8 == 0);
    iv_op m_f16 = {.kind = IV_OP_MESH_DRAW,
                   .u.mesh_draw = {.layer = 4000376, .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
                                   .vertex_count = 4, .index_count = 6, .command_count = 1,
                                   .verts = verts, .indices = indices, .cmds = cmd_noclr}};
    f.serial = serial++; f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &m_f16; f.instance_count = 0;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 0);
    assert(iv_gpu_test_layer_info(gpu, 4000376, &is_bgra8, &mips) == 1 && is_bgra8 == 1 && mips == 1);

    // Glass drawn over layer 4000376 is invalidated when MESH_DRAW rewrites 4000376.
    f.serial = serial++; f.op_count = 0; f.ops_first_seq = 0; f.ops = NULL; f.instance_count = 0;
    float *bg = quad(4, 0, 0, 16, 16, 1, 1, 1);
    bg[14] = bg[15] = 1; bg[18] = 16; bg[19] = 16; bg[20] = (float)(MB_LAYER_TEX + 4000376);
    float *gl = quad(5, 2, 2, 12, 12, 1, 1, 1);
    gl[11] = 0.25f; gl[20] = -1; gl[21] = 3; gl[18] = 16; gl[19] = 16;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(iv_gpu_test_glass_valid_for_layer(4000376) > 0);
    f.serial = serial++; f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &m_f16; f.instance_count = 0;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    assert(iv_gpu_test_glass_valid_for_layer(4000376) == 0);

    // Fill up to IV_MAX_LAYERS (256) tiny layers, then 257th MESH_DRAW must fail with IV_OP_FAIL_LAYER_LIMIT.
    uint32_t cur_progs = 0, cur_layers = 0;
    uint64_t cur_lbytes = 0;
    iv_gpu_test_shader_stats(gpu, &cur_progs, &cur_layers, &cur_lbytes);
    uint32_t need = IV_MAX_LAYERS > cur_layers ? (IV_MAX_LAYERS - cur_layers) : 0;
    for (uint32_t off = 0; off < need; ) {
      uint32_t batch = need - off > IV_MAX_OPS ? IV_MAX_OPS : (need - off);
      iv_op fill_ops[IV_MAX_OPS];
      for (uint32_t i = 0; i < batch; ++i) {
        fill_ops[i] = (iv_op){.kind = IV_OP_SHADER_RUN,
                              .u.shader_run = {.program = 901, .layer = 4000600 + off + i, .width = 1, .height = 1}};
      }
      f.serial = serial++; f.op_count = batch; f.ops_first_seq = next_seq; next_seq += batch; f.ops = fill_ops; f.instance_count = 0;
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      take_report(gpu, &rep);
      off += batch;
    }
    iv_gpu_test_shader_stats(gpu, &cur_progs, &cur_layers, &cur_lbytes);
    assert(cur_layers == IV_MAX_LAYERS);
    iv_op m_over = {.kind = IV_OP_MESH_DRAW,
                    .u.mesh_draw = {.layer = 4000997, .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
                                    .vertex_count = 4, .index_count = 6, .command_count = 1,
                                    .verts = verts, .indices = indices, .cmds = cmd_noclr}};
    f.serial = serial++; f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &m_over; f.instance_count = 0;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_LAYER_LIMIT &&
           rep.layer[0] == 4000997 && !iv_gpu_test_has_layer(gpu, 4000997));
    check_invariants(gpu);
  }

  // (6) iv_gpu_destroy resets mesh pipeline cache; recreate and run MESH_DRAW cleanly.
  assert(iv_gpu_test_mesh_ready() == 1);
  assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
  assert(iv_gpu_destroy(gpu) == IV_OK);
  assert(iv_gpu_test_mesh_ready() == 0);
  {
    iv_gpu_device d2 = d;
    d2.epoch = 202;
    assert(iv_gpu_create(&d2, &gpu) == IV_OK);
    assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
    float cmd_recreate[24];
    mesh_fill_cmd(cmd_recreate, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0,0,0,0, 0,0,0,0, 0.2f, 0.4f, 0.8f);
    iv_op m_recreate = {.kind = IV_OP_MESH_DRAW,
                        .u.mesh_draw = {.layer = 4000370, .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
                                        .vertex_count = 4, .index_count = 6, .command_count = 1,
                                        .verts = verts, .indices = indices, .cmds = cmd_recreate}};
    f.epoch = 202; f.serial = 1; f.flags = FULL; f.slot = 0;
    f.op_count = 1; f.ops_first_seq = 1; f.ops = &m_recreate;
    f.instance_count = 0;
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 4000370);
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == 1 && rep.count == 0);
    assert(iv_gpu_test_mesh_ready() == 1);
    check_invariants(gpu);
    assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
    assert(iv_gpu_destroy(gpu) == IV_OK);
    assert(iv_gpu_test_mesh_ready() == 0);
  }
  puts("remote mesh_draw v2 (ref-parity, lr-chain, dedup, mip-rebuild, budget/pending, destroy-reset): ok");
}

static void test_report_v2_and_missing_input(void) {
  iv_gpu_device d = {
      .struct_size = sizeof(d), .backend = IV_GPU_METAL, .abi_version = IV_WIRE_V2,
      .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH, .epoch = 301,
      .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
  };
  assert(iv_gpu_create(&d, &gpu) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
  id<MTLTexture> target16 = texture(16, 16, NULL);
  const char *src = "float4 invar_frag(float2 uv) { return invar_tex0(uv); }";
  const float verts[16] = {0,0,0,0, 16,0,1,0, 16,16,1,1, 0,16,0,1};
  const uint32_t idx[6] = {0,1,2,0,2,3};
  float cmd[24];
  mesh_fill_cmd(cmd, 0, 6, 0, MB_LAYER_TEX + 4000999, 0, 0, 0, 1.0f, 0,0,0,0, 0,0,0,0, 1,1,1);
  float lr_miss[MB_INST] = {0};
  lr_miss[2] = 16; lr_miss[3] = 16; lr_miss[5] = 4; lr_miss[11] = 1;
  lr_miss[14] = 1; lr_miss[15] = 1; lr_miss[18] = 16; lr_miss[19] = 16;
  lr_miss[20] = (float)(MB_LAYER_TEX + 4000999);

  // (1) All 3 layer writes reading missing layer 4000999 succeed, keep target, and emit
  //     soft IV_OP_FAIL_LAYER_INPUT_MISSING with exact seq_lo and target layer_id.
  iv_op ops[4] = {
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 950, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)strlen(src), .source = src}},
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 950, .layer = 4000501, .width = 16, .height = 16,
                        .inputs = {MB_LAYER_TEX + 4000999, 0, 0, 0}}},
      {.kind = IV_OP_LAYER_RENDER,
       .u.layer_render = {.layer = 4000502, .width = 16, .height = 16, .scale = 1.0f,
                          .atlas_generation = 1, .instance_count = 1, .instances = lr_miss}},
      {.kind = IV_OP_MESH_DRAW,
       .u.mesh_draw = {.layer = 4000503, .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
                       .vertex_count = 4, .index_count = 6, .command_count = 1,
                       .verts = verts, .indices = idx, .cmds = cmd}},
  };
  uint64_t next_seq = 1, serial = 1;
  f = (iv_frame){
      .struct_size = sizeof(f), .abi_version = IV_WIRE_V2,
      .capabilities = d.capabilities, .flags = FULL, .epoch = 301, .generation = 1,
      .serial = serial++, .surface = 1, .slot = 0, .atlas_generation = 1,
      .width = 16, .height = 16, .scale = 1, .logical_width = 16, .logical_height = 16,
      .op_count = 4, .ops_first_seq = next_seq, .ops = ops,
  };
  next_seq += 4;
  f.instance_count = 0;
  id<MTLCommandBuffer> cb = [injected commandBuffer];
  iv_gpu_lease l = {0};
  assert(submit(cb, target16, nil, &l) == IV_OK);
  commit_and_wait(cb);
  assert(iv_gpu_retire(gpu, &l) == IV_OK);
  ParsedReport rep = {0};
  assert(take_report(gpu, &rep) && rep.count == 3 && rep.fail_total == 3 && rep.flags == 0);
  for (int i = 0; i < 3; ++i) {
    assert(rep.reason[i] == IV_OP_FAIL_LAYER_INPUT_MISSING);
    assert(rep.seq[i] == (uint32_t)(2 + i));
    assert(rep.layer[i] == (uint32_t)(4000501 + i));
    assert(rep.aux[i] == 0);
    assert(iv_gpu_test_has_layer(gpu, (uint32_t)(4000501 + i)));
  }

  // (2) 257 failures accumulated before take_report + old 4096-byte buffer capacity:
  //     must fit 252 records, set IV_REPORT_FLAG_OVERFLOW, advance ops_applied & fail_total, and NOT stall!
  iv_op many[IV_MAX_OPS];
  for (int i = 0; i < IV_MAX_OPS; ++i) {
    many[i] = (iv_op){.kind = IV_OP_SHADER_RUN,
                      .u.shader_run = {.program = 950, .layer = 4000510, .width = 8192, .height = 8192}};
  }
  f.serial = serial++; f.flags = IV_FULL_FRAME;
  f.op_count = IV_MAX_OPS; f.ops_first_seq = next_seq; next_seq += IV_MAX_OPS; f.ops = many;
  cb = [injected commandBuffer];
  assert(submit(cb, target16, nil, &l) == IV_OK);
  commit_and_wait(cb);
  assert(iv_gpu_retire(gpu, &l) == IV_OK);
  // 1 more failure -> 257 pending records total!
  f.serial = serial++;
  f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = many;
  cb = [injected commandBuffer];
  assert(submit(cb, target16, nil, &l) == IV_OK);
  commit_and_wait(cb);
  assert(iv_gpu_retire(gpu, &l) == IV_OK);

  uint8_t old_buf[4096];
  size_t n_old = iv_gpu_take_report(gpu, old_buf, sizeof(old_buf));
  assert(n_old == IV_REPORT_HEADER_BYTES + 252U * IV_REPORT_RECORD_BYTES);
  assert(r32_le(old_buf + 0) == IV_REPORT_V3);
  assert(r32_le(old_buf + 4) == 252U);
  assert((r32_le(old_buf + 8) & IV_REPORT_FLAG_OVERFLOW) != 0);
  assert(r64_le(old_buf + 32) == next_seq - 1);   // ops_applied advanced!
  assert(r64_le(old_buf + 48) == 3 + 257);        // fail_total == 260!
  // Backlog cleared so next take_report returns 0 (does not wedge).
  assert(iv_gpu_take_report(gpu, old_buf, sizeof(old_buf)) == 0);

  // (3) Accumulate > IV_REPORT_MAX_RECORDS (510 > 508) failures before take_report:
  //     records are capped at 508 with OVERFLOW, while fail_total still counts ALL 510!
  for (int b = 0; b < 2; ++b) {
    f.serial = serial++; f.flags = IV_FULL_FRAME;
    f.op_count = 255; f.ops_first_seq = next_seq; next_seq += 255; f.ops = many;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
  }
  assert(take_report(gpu, &rep));
  assert(rep.count == IV_REPORT_MAX_RECORDS);
  assert((rep.flags & IV_REPORT_FLAG_OVERFLOW) != 0);
  assert(rep.fail_total == 3 + 257 + 510);

  assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
  assert(iv_gpu_destroy(gpu) == IV_OK);
  puts("remote report v2 (seq_lo, missing-input soft records, 257+ overflow w/ 4096 buf): ok");
}

typedef struct { uint8_t buf[4096]; size_t len; } G3dBuf;
static void g3d_b_i32(G3dBuf *b, int32_t v) {
  uint32_t u = (uint32_t)v;
  b->buf[b->len++] = (uint8_t)u;
  b->buf[b->len++] = (uint8_t)(u >> 8);
  b->buf[b->len++] = (uint8_t)(u >> 16);
  b->buf[b->len++] = (uint8_t)(u >> 24);
}
static void g3d_b_f32(G3dBuf *b, float f) {
  uint32_t u = 0;
  memcpy(&u, &f, 4);
  g3d_b_i32(b, (int32_t)u);
}
static void g3d_b_str(G3dBuf *b, const char *s) {
  size_t n = strlen(s);
  g3d_b_i32(b, (int32_t)n);
  memcpy(b->buf + b->len, s, n);
  b->len += n;
}

static G3dBuf g3d_make_color_pipeline(void) {
  static const char *msl =
      "#include <metal_stdlib>\n"
      "using namespace metal;\n"
      "struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
      "struct VOut { float4 pos [[position]]; float2 uv; };\n"
      "struct U { float4 tint; };\n"
      "vertex VOut vs_main(VIn in [[stage_in]]) {\n"
      "  VOut o; o.pos = float4(in.pos, 0.0, 1.0); o.uv = in.uv; return o;\n"
      "}\n"
      "fragment float4 fs_main(VOut in [[stage_in]], constant U& u [[buffer(0)]]) {\n"
      "  return float4(in.uv.x * u.tint.r, in.uv.y * u.tint.g, u.tint.b, u.tint.a);\n"
      "}\n";
  G3dBuf b = {0};
  g3d_b_str(&b, ""); g3d_b_str(&b, ""); g3d_b_str(&b, msl); g3d_b_str(&b, "vs_main"); g3d_b_str(&b, "fs_main");
  g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_str(&b, "U");
  g3d_b_i32(&b, 0);
  g3d_b_i32(&b, 16); g3d_b_i32(&b, 2);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0);
  g3d_b_i32(&b, 1); g3d_b_i32(&b, 1); g3d_b_i32(&b, 8);
  g3d_b_i32(&b, 0);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 1);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
  return b;
}

static G3dBuf g3d_make_tex_pipeline(void) {
  static const char *msl =
      "#include <metal_stdlib>\n"
      "using namespace metal;\n"
      "struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
      "struct VOut { float4 pos [[position]]; float2 uv; };\n"
      "vertex VOut vs_main(VIn in [[stage_in]]) {\n"
      "  VOut o; o.pos = float4(in.pos, 0.0, 1.0); o.uv = in.uv; return o;\n"
      "}\n"
      "fragment float4 fs_main(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
      "  float4 c = t.sample(s, in.uv);\n"
      "  return float4(c.b, c.g, c.r, c.a);\n"
      "}\n";
  G3dBuf b = {0};
  g3d_b_str(&b, ""); g3d_b_str(&b, ""); g3d_b_str(&b, msl); g3d_b_str(&b, "vs_main"); g3d_b_str(&b, "fs_main");
  g3d_b_i32(&b, 0);
  g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_str(&b, "t");
  g3d_b_i32(&b, 16); g3d_b_i32(&b, 2);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0);
  g3d_b_i32(&b, 1); g3d_b_i32(&b, 1); g3d_b_i32(&b, 8);
  g3d_b_i32(&b, 0);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 1);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
  return b;
}

static G3dBuf g3d_make_pass(int has_cc, float cr, float cg, float cb, float ca,
                            int pipe_id, int vb_id, int ib_id, int count,
                            int ub_id, int tex_id, int samp_id) {
  G3dBuf b = {0};
  g3d_b_i32(&b, has_cc); g3d_b_f32(&b, cr); g3d_b_f32(&b, cg); g3d_b_f32(&b, cb); g3d_b_f32(&b, ca);
  g3d_b_i32(&b, 0); g3d_b_f32(&b, 1.0f);
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 16); g3d_b_i32(&b, 16);
  g3d_b_i32(&b, 1);
  g3d_b_i32(&b, pipe_id);
  g3d_b_i32(&b, 1); g3d_b_i32(&b, vb_id);
  g3d_b_i32(&b, ib_id); g3d_b_i32(&b, 0); g3d_b_i32(&b, count); g3d_b_i32(&b, 0); g3d_b_i32(&b, 1);
  if (ub_id) { g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, ub_id); } else { g3d_b_i32(&b, 0); }
  if (tex_id) { g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, tex_id); g3d_b_i32(&b, samp_id); } else { g3d_b_i32(&b, 0); }
  g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
  return b;
}

// Fake mb_gpu3d_host_api for exact handle-accounting, rollback, quota, and error-classification tests.
enum { FAKE_MAX_H = 4096 };
static struct {
  int64_t next_h;
  uint8_t state[FAKE_MAX_H];  // 0=unused, 1=live, 2=destroyed
  int kind[FAKE_MAX_H];       // 1=buf, 2=samp, 3=pipe, 4=rt, 5=tex
  uint8_t pipe_tag[FAKE_MAX_H];
  int dev_adopts, dev_closes;
  int buf_news, buf_destroys, samp_news, samp_destroys, pipe_news, pipe_destroys;
  int rt_wraps, rt_destroys, pass_calls;
  int64_t fail_buf_rc, fail_pipe_rc;
  int fail_pass_rc;
  int last_pass_has_cc;
  int last_pass_pipe_tag;
  int no_float_msaa;
} fake_g3d;

static void fake_g3d_reset(void) {
  memset(&fake_g3d, 0, sizeof(fake_g3d));
  fake_g3d.next_h = 1;
}
static int64_t fake_alloc_h(int k) {
  assert(fake_g3d.next_h < FAKE_MAX_H);
  int64_t h = fake_g3d.next_h++;
  fake_g3d.state[h] = 1;
  fake_g3d.kind[h] = k;
  return h;
}
static void fake_free_h(int64_t h, int k) {
  assert(h > 0 && h < fake_g3d.next_h);
  assert(fake_g3d.kind[h] == k);
  assert(fake_g3d.state[h] == 1);  // catches double-free!
  fake_g3d.state[h] = 2;
}
static int fake_live_count(int k) {
  int n = 0;
  for (int64_t h = 1; h < fake_g3d.next_h; ++h)
    if (fake_g3d.kind[h] == k && fake_g3d.state[h] == 1) ++n;
  return n;
}
static const char *fake_backend_name(void) { return "fake"; }
static int64_t fake_adopt(const mb_gpu3d_host_device *host, char **e) {
  (void)host; (void)e;
  ++fake_g3d.dev_adopts;
  return 100;
}
static void fake_close(int64_t d) { (void)d; ++fake_g3d.dev_closes; }
static int fake_caps(int64_t d, mb_gpu3d_host_caps *o, char **e) {
  (void)d; (void)e;
  memset(o, 0, sizeof(*o));
  o->struct_size = (uint32_t)sizeof(*o);
  o->msaa_4x = 1;
  o->float_targets = 1;
  o->float_msaa = fake_g3d.no_float_msaa ? 0 : 1;
  o->depth_resolve_4x = 1;
  o->bgra8_targets = 1;
  o->max_texture_dim = 4096;
  return 0;
}
static int64_t fake_buf_new(int64_t d, int u, const void *p, int64_t l, char **e) {
  (void)d; (void)u; (void)p; (void)l; (void)e;
  if (fake_g3d.fail_buf_rc < 0) return fake_g3d.fail_buf_rc;
  ++fake_g3d.buf_news;
  return fake_alloc_h(1);
}
static int fake_buf_upd(int64_t d, int64_t h, int64_t o, const void *p, int64_t l, char **e) {
  (void)d; (void)h; (void)o; (void)p; (void)l; (void)e;
  assert(0 && "remote device must never call buffer_update");
  return 0;
}
static void fake_buf_del(int64_t d, int64_t h) { (void)d; ++fake_g3d.buf_destroys; fake_free_h(h, 1); }
static int64_t fake_samp_new(int64_t d, int a, int b, int c, int m, int cmp, char **e) {
  (void)d; (void)a; (void)b; (void)c; (void)m; (void)cmp; (void)e;
  ++fake_g3d.samp_news;
  return fake_alloc_h(2);
}
static void fake_samp_del(int64_t d, int64_t h) { (void)d; ++fake_g3d.samp_destroys; fake_free_h(h, 2); }
static int64_t fake_pipe_new(int64_t d, const void *p, int64_t l, char **e) {
  (void)d; (void)e;
  if (fake_g3d.fail_pipe_rc < 0) return fake_g3d.fail_pipe_rc;
  ++fake_g3d.pipe_news;
  int64_t h = fake_alloc_h(3);
  fake_g3d.pipe_tag[h] = (p && l >= 4) ? ((const uint8_t *)p)[l - 4] : 0;
  return h;
}
static void fake_pipe_del(int64_t d, int64_t h) { (void)d; ++fake_g3d.pipe_destroys; fake_free_h(h, 3); }
static int64_t fake_rt_wrap(int64_t d, const mb_gpu3d_host_texture *c, int df, int s, char **e) {
  (void)d; (void)c; (void)df; (void)s; (void)e;
  ++fake_g3d.rt_wraps;
  return fake_alloc_h(4);
}
static void fake_rt_del(int64_t d, int64_t h) { (void)d; ++fake_g3d.rt_destroys; fake_free_h(h, 4); }
static int64_t fake_tex_wrap(int64_t d, const mb_gpu3d_host_texture *t, char **e) {
  (void)d; (void)t; (void)e;
  return fake_alloc_h(5);
}
static void fake_tex_del(int64_t d, int64_t h) { (void)d; fake_free_h(h, 5); }
static int fake_pass(int64_t d, int64_t rt, const void *p, int64_t l, void *cmd, char **e) {
  (void)d; (void)rt; (void)cmd; (void)e;
  if (fake_g3d.fail_pass_rc < 0) return fake_g3d.fail_pass_rc;
  assert(p && l >= 4);
  memcpy(&fake_g3d.last_pass_has_cc, p, 4);
  fake_g3d.last_pass_pipe_tag = -1;
  if (l >= 56) {
    int32_t n_draws = 0;
    memcpy(&n_draws, (const uint8_t *)p + 44, 4);
    if (n_draws > 0) {
      int64_t ph = 0;
      memcpy(&ph, (const uint8_t *)p + 48, 8);
      if (ph > 0 && ph < fake_g3d.next_h) fake_g3d.last_pass_pipe_tag = (int)fake_g3d.pipe_tag[ph];
    }
  }
  ++fake_g3d.pass_calls;
  return 0;
}
static void fake_free(void *p) { free(p); }

static const mb_gpu3d_host_api fake_g3d_api = {
    .struct_size = sizeof(mb_gpu3d_host_api),
    .version = 1,
    .backend_name = fake_backend_name,
    .device_adopt = fake_adopt,
    .device_close = fake_close,
    .device_caps = fake_caps,
    .buffer_new = fake_buf_new,
    .buffer_update = fake_buf_upd,
    .buffer_destroy = fake_buf_del,
    .sampler_new = fake_samp_new,
    .sampler_destroy = fake_samp_del,
    .pipeline_new = fake_pipe_new,
    .pipeline_destroy = fake_pipe_del,
    .rt_wrap = fake_rt_wrap,
    .rt_destroy = fake_rt_del,
    .texture_wrap = fake_tex_wrap,
    .texture_destroy = fake_tex_del,
    .render_pass_host = fake_pass,
    .free_fn = fake_free,
};

static int sa_lookup_tex_cb(void *ctx, int32_t tid, mb_gpu3d_host_texture *out) {
  NSDictionary<NSNumber *, id<MTLTexture>> *dict = (__bridge NSDictionary *)ctx;
  id<MTLTexture> t = dict[@(tid)];
  if (!t || !out) return 0;
  int fmt = (t.pixelFormat == MTLPixelFormatRGBA16Float) ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM;
  memset(out, 0, sizeof(*out));
  out->struct_size = (uint32_t)sizeof(*out);
  out->texture = (__bridge void *)t;
  out->w = (int)t.width;
  out->h = (int)t.height;
  out->fmt = fmt;
  out->levels = (int)t.mipmapLevelCount;
  return 1;
}

static void test_gpu3d_v2(void) {
  uint32_t g3d_caps_mask = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D;
  id<MTLTexture> target16 = texture(16, 16, NULL);
  uint8_t blank_mask[16] = {0};

  // (A1) Backward compatibility: old iv_gpu_device struct_size without gpu3d_api -> IV_OK, caps 0.
  {
    iv_gpu_device old_d = {.struct_size = (uint32_t)offsetof(iv_gpu_device, gpu3d_api),
                           .abi_version = IV_WIRE_V2, .capabilities = IV_CAP_SHADER | IV_CAP_LAYER,
                           .backend = IV_GPU_METAL, .epoch = 101,
                           .native.metal = {(__bridge void *)dev, (__bridge void *)injected}};
    iv_gpu *g = NULL;
    assert(iv_gpu_create(&old_d, &g) == IV_OK && g != NULL);
    assert(iv_gpu_gpu3d_caps(g) == 0);
    assert(iv_gpu_destroy(g) == IV_OK);
  }

  // (A2) IV_CAP_GPU3D without gpu3d_api -> IV_OK, caps == 0, 3D ops skipped with content failure records.
  {
    iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V2,
                       .capabilities = g3d_caps_mask, .backend = IV_GPU_METAL, .epoch = 102,
                       .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
                       .gpu3d_api = NULL};
    assert(iv_gpu_create(&d, &gpu) == IV_OK);
    assert(iv_gpu_gpu3d_caps(gpu) == 0);
    assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
    uint8_t bdata[16] = {1};
    iv_op ops[2] = {
        {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}},
        {.kind = IV_OP_G3D_SAMPLER, .u.g3d_sampler = {.id = 1}},
    };
    f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V2, .capabilities = g3d_caps_mask,
                   .flags = IV_FULL_FRAME | IV_FULL_RESOURCES, .epoch = 102, .generation = 1, .serial = 1,
                   .surface = 1, .slot = 0, .atlas_generation = 1, .width = 16, .height = 16,
                   .logical_width = 16, .logical_height = 16, .scale = 1, .clear = {0, 0, 0, 1},
                   .update_count = 1, .updates = {{IV_ATLAS_MASK, IV_R8, {0, 0, 4, 4}, sizeof(blank_mask), blank_mask}},
                   .op_count = 2, .ops_first_seq = 1, .ops = ops};
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease l;
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    ParsedReport rep;
    assert(take_report(gpu, &rep));
    assert(rep.gpu3d_caps == 0 && rep.ops_applied == 2 && rep.count == 2);
    assert(rep.reason[0] == IV_OP_FAIL_G3D_OBJECT_CONTENT && rep.layer[0] == IV_G3D_OBJ_BUFFER && rep.aux[0] == 1);
    assert(rep.reason[1] == IV_OP_FAIL_G3D_OBJECT_CONTENT && rep.layer[1] == IV_G3D_OBJ_SAMPLER && rep.aux[1] == 1);
    assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK && iv_gpu_destroy(gpu) == IV_OK);
  }

  // (A3) Fake API: runtime caps masking, rollback, staging, compile quota, chunk OOO, replace-fail,
  //      G3D_RESET without device_close, drop_layer invalidating RT, zero leaks.
  {
    fake_g3d_reset();
    iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V2,
                       .capabilities = g3d_caps_mask, .backend = IV_GPU_METAL, .epoch = 103,
                       .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
                       .gpu3d_api = &fake_g3d_api};
    assert(iv_gpu_create(&d, &gpu) == IV_OK);
    uint32_t expected_caps = (uint32_t)(MB_GPU3D_CAP_SUPPORTED | MB_GPU3D_CAP_MSAA_4X |
                                        MB_GPU3D_CAP_FLOAT_TARGETS | MB_GPU3D_CAP_FLOAT_MSAA |
                                        MB_GPU3D_CAP_BGRA8_TARGETS);
    assert(iv_gpu_gpu3d_caps(gpu) == expected_caps);
    assert((expected_caps & (MB_GPU3D_CAP_DEPTH_SAMPLE | MB_GPU3D_CAP_DEPTH_RESOLVE_4X)) == 0);
    assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);

    uint64_t serial = 1, next_seq = 1;
    uint8_t bdata[16] = {1, 2, 3, 4};
    G3dBuf pipe_desc = g3d_make_color_pipeline();
    G3dBuf pass_b = g3d_make_pass(1, 0, 0, 0, 1, 1, 1, 0, 3, 0, 0, 0);

    iv_op init_ops[3] = {
        {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}},
        {.kind = IV_OP_G3D_SAMPLER, .u.g3d_sampler = {.id = 1}},
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 1, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}},
    };
    f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V2, .capabilities = g3d_caps_mask,
                   .flags = IV_FULL_FRAME | IV_FULL_RESOURCES, .epoch = 103, .generation = 1, .serial = serial++,
                   .surface = 1, .slot = 0, .atlas_generation = 1, .width = 16, .height = 16,
                   .logical_width = 16, .logical_height = 16, .scale = 1, .clear = {0, 0, 0, 1},
                   .update_count = 1, .updates = {{IV_ATLAS_MASK, IV_R8, {0, 0, 4, 4}, sizeof(blank_mask), blank_mask}},
                   .op_count = 3, .ops_first_seq = next_seq, .ops = init_ops};
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease l;
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 3;
    ParsedReport rep;
    assert(take_report(gpu, &rep) && rep.gpu3d_caps == expected_caps && rep.count == 0 && rep.ops_applied == 3);
    assert(fake_live_count(1) == 1 && fake_live_count(2) == 1 && fake_live_count(3) == 1);

    // Rollback (NotEnqueued): [PASS using b1, DROP b1, REPLACE pipe 1, CREATE pipe 2]
    int bn_before = fake_g3d.buf_news, bd_before = fake_g3d.buf_destroys;
    int pn_before = fake_g3d.pipe_news, pd_before = fake_g3d.pipe_destroys;
    G3dBuf pipe_desc2 = pipe_desc;
    pipe_desc2.buf[pipe_desc2.len - 4] = 1;
    iv_op rb_ops[4] = {
        {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 10, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_b.len, .data = pass_b.buf}},
        {.kind = IV_OP_G3D_BUFFER_DROP, .u.g3d_buffer_drop = {.id = 1}},
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 1, .length = (uint32_t)pipe_desc2.len, .data = pipe_desc2.buf}},
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 2, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}},
    };
    f.serial = serial++; f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES;
    f.op_count = 4; f.ops_first_seq = next_seq; f.ops = rb_ops;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(fake_g3d.buf_news == bn_before && fake_g3d.buf_destroys == bd_before);
    assert(fake_g3d.pipe_news == pn_before + 2 && fake_g3d.pipe_destroys == pd_before + 2);
    assert(fake_live_count(1) == 1 && fake_live_count(3) == 1);
    assert(iv_gpu_test_ops_applied(gpu) == 3);
    f.serial = serial++; f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 4;
    assert(take_report(gpu, &rep) && rep.count == 0 && rep.ops_applied == 7);
    assert(fake_live_count(1) == 0 && fake_live_count(3) == 2);
    // [d3 / §10.8 #2] Replaying the rolled-back REPLACE of pipe 1 with pipe_desc2 MUST recompile
    // pipe 1 (not skip via stale g3d_pipe_descs entry whose handle differs from restored cur_h)
    // and destroy the old pipe 1 handle on commit-retire: +2 compiles (pipe 1 + pipe 2), +1 destroy.
    assert(fake_g3d.pipe_news == pn_before + 4 && fake_g3d.pipe_destroys == pd_before + 3);
    // [d4] Verify pipe 1 is actually bound to the new pipe_desc2 handle (tag=1) after rollback replay,
    // and also bound to pipe_desc (tag=0) after a normal (non-rollback) replace.
    {
      iv_op chk_ops[2] = {
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 10, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_b.len, .data = pass_b.buf}},
      };
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.update_count = 0;
      f.op_count = 2; f.ops_first_seq = next_seq; f.ops = chk_ops;
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 2;
      assert(fake_g3d.last_pass_pipe_tag == 1);  // rollback-replayed REPLACE bound pipe 1 to pipe_desc2!
      assert(take_report(gpu, &rep) && rep.count == 0);

      iv_op rep_back[3] = {
          {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 1, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 10, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_b.len, .data = pass_b.buf}},
          {.kind = IV_OP_G3D_BUFFER_DROP, .u.g3d_buffer_drop = {.id = 1}},
      };
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 3; f.ops_first_seq = next_seq; f.ops = rep_back;
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 3;
      assert(fake_g3d.last_pass_pipe_tag == 0);  // normal REPLACE bound pipe 1 to pipe_desc!
      assert(take_report(gpu, &rep) && rep.count == 0);
    }

    // Same-id identical-descriptor pipeline skips recompile and charges 0 compile units.
    int pn_skip = fake_g3d.pipe_news;
    iv_op dup_pipe[3] = {
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 2, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}},
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 2, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}},
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 2, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}},
    };
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.update_count = 0;
    f.op_count = 3; f.ops_first_seq = next_seq; f.ops = dup_pipe;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 3;
    assert(fake_g3d.pipe_news == pn_skip);
    assert(take_report(gpu, &rep) && rep.count == 0 && rep.ops_applied == next_seq - 1);

    // Compile quota: 3 new pipelines -> stops after 2nd (4 units), 3rd runs in next packet.
    iv_gpu_test_reset_quota_stops();
    iv_op q_pipes[3] = {
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 3, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}},
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 4, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}},
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 5, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}},
    };
    f.serial = serial++; f.flags = IV_FULL_FRAME;
    f.op_count = 3; f.ops_first_seq = next_seq; f.ops = q_pipes;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(iv_gpu_test_quota_stops() == 1);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq + 1 && rep.count == 0);
    f.serial = serial++; f.flags = IV_FULL_FRAME;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 3;
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);

    // Cross-packet chunked staging rollback (§10.8 #1) + non-preallocating staging check.
    iv_op ch0 = {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 10, .usage = 0, .total_length = 32, .offset = 0, .length = 16, .data = bdata}};
    iv_op ch1 = {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 10, .usage = 0, .total_length = 32, .offset = 16, .length = 16, .data = bdata}};
    f.serial = serial++; f.flags = IV_FULL_FRAME;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &ch0;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    uint64_t live_b = 0, stag_b = 0, pend_b = 0;
    iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
    assert(stag_b == 16 && live_b == 0);
    assert(take_report(gpu, &rep) && rep.count == 0);

    f.serial = serial++; f.flags = IV_FULL_FRAME;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &ch1;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);  // NotEnqueued rollback!
    iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
    assert(stag_b == 16 && live_b == 0);

    f.serial = serial++; f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES;
    f.update_count = 1;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
    assert(stag_b == 0 && live_b == 32);
    assert(take_report(gpu, &rep) && rep.count == 0);

    // Chunk out-of-order -> IV_OP_FAIL_G3D_OBJECT_CONTENT AND removes old buffer 10!
    iv_op bad_ch = {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 10, .usage = 0, .total_length = 32, .offset = 16, .length = 16, .data = bdata}};
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.update_count = 0;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &bad_ch;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_G3D_OBJECT_CONTENT &&
           rep.layer[0] == IV_G3D_OBJ_BUFFER && rep.aux[0] == 10);
    iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
    assert(live_b == 0 && stag_b == 0);

    // Replace failure removes old pipeline: -5 -> CONTENT, -7 -> INTERNAL.
    fake_g3d.fail_pipe_rc = -5;
    iv_op fail_p = {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 2, .length = (uint32_t)pipe_desc2.len, .data = pipe_desc2.buf}};
    f.serial = serial++; f.flags = IV_FULL_FRAME;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &fail_p;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    fake_g3d.fail_pipe_rc = 0;
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_G3D_OBJECT_CONTENT &&
           rep.layer[0] == IV_G3D_OBJ_PIPELINE && rep.aux[0] == 2);
    uint32_t npipes = 0;
    iv_gpu_test_g3d_stats(gpu, NULL, NULL, &npipes, NULL, NULL, NULL, NULL);
    assert(npipes == 4);

    fake_g3d.fail_pipe_rc = -7;
    fail_p.u.g3d_pipeline.id = 3;
    f.serial = serial++; f.flags = IV_FULL_FRAME;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &fail_p;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    fake_g3d.fail_pipe_rc = 0;
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_G3D_OBJECT_INTERNAL &&
           rep.layer[0] == IV_G3D_OBJ_PIPELINE && rep.aux[0] == 3);

    // Non-preallocating staging: 8 MiB total_length with 16 B chunk -> staging_bytes == 16; DROP clears to 0.
    iv_op big_hdr = {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 20, .usage = 0, .total_length = IV_G3D_BUFFER_MAX, .offset = 0, .length = 16, .data = bdata}};
    iv_op big_drp = {.kind = IV_OP_G3D_BUFFER_DROP, .u.g3d_buffer_drop = {.id = 20}};
    f.serial = serial++; f.flags = IV_FULL_FRAME;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &big_hdr;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
    assert(stag_b == 16);
    assert(take_report(gpu, &rep) && rep.count == 0);
    f.serial = serial++; f.flags = IV_FULL_FRAME;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &big_drp;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
    assert(stag_b == 0);
    assert(take_report(gpu, &rep) && rep.count == 0);

    // G3D_RESET rollback + commit: device_close MUST remain 0.
    int closes_before = fake_g3d.dev_closes;
    iv_op rst = {.kind = IV_OP_G3D_RESET};
    f.serial = serial++; f.flags = IV_FULL_FRAME;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &rst;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);  // NotEnqueued rollback!
    iv_gpu_test_g3d_stats(gpu, NULL, NULL, &npipes, NULL, NULL, NULL, NULL);
    assert(npipes == 3);
    f.serial = serial++; f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES; f.update_count = 1;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    assert(fake_g3d.dev_closes == closes_before);
    iv_gpu_test_g3d_stats(gpu, NULL, NULL, &npipes, NULL, &live_b, &stag_b, &pend_b);
    assert(npipes == 0 && live_b == 0 && stag_b == 0 && pend_b == 0);
    assert(fake_live_count(1) == 0 && fake_live_count(2) == 0 && fake_live_count(3) == 0);
    assert(take_report(gpu, &rep) && rep.count == 0);

    // drop_layer_entry invalidates RT cache; fresh target with has_cc=0 forces clear (target_is_new=1).
    int rt_del_before = fake_g3d.rt_destroys;
    G3dBuf pass_nocc_b = g3d_make_pass(0, 0, 0, 0, 1, 1, 1, 0, 3, 0, 0, 0);
    iv_op reinit[3] = {
        {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}},
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 1, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}},
        {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 11, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_nocc_b.len, .data = pass_nocc_b.buf}},
    };
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.update_count = 0;
    f.op_count = 3; f.ops_first_seq = next_seq; f.ops = reinit;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(fake_g3d.last_pass_has_cc == 1);  // target_is_new=1 forced clear on fresh target!
    next_seq += 3;
    iv_op ldrop = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 11}};
    f.serial = serial++; f.flags = IV_FULL_FRAME;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &ldrop;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    assert(fake_g3d.rt_destroys > rt_del_before);
    assert(take_report(gpu, &rep) && rep.count == 0);

    // d1) Render error AFTER exec_ops (IVNoEncoder) rolls back 3D tx (id tables, created, pending-destroy,
    //     staging), and a subsequent packet commits & retires cleanly without pending-destroy stalling.
    {
      uint8_t b32[32] = {0};
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(live_b == 16 && stag_b == 0 && pend_b == 0 && fake_live_count(1) == 1);
      iv_op err_ops[3] = {
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .usage = 0, .total_length = 32, .offset = 0, .length = 32, .data = b32}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 2, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 3, .usage = 0, .total_length = 32, .offset = 0, .length = 16, .data = bdata}},
      };
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.update_count = 0;
      f.op_count = 3; f.ops_first_seq = next_seq; f.ops = err_ops;
      iv_gpu_lease fail_l = {0};
      assert(submit((id)[IVNoEncoder new], target16, nil, &fail_l) != IV_OK);
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(fake_live_count(1) == 1 && live_b == 16 && stag_b == 0 && pend_b == 0);
      // Subsequent normal packet commits & retires cleanly (pending-destroy not wedged).
      f.serial = serial++; f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES; f.update_count = 1;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &err_ops[0];  // replace id=1 -> 32 B
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1;
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(fake_live_count(1) == 1 && live_b == 32 && pend_b == 0);
      assert(take_report(gpu, &rep) && rep.count == 0);
    }

    // d2) Rollback restores per-buffer size map (g3d_buf_sizes): after rolling back a 32->64 B replace,
    //     a committed 32->16 B replace leaves live_b == 16 (not 32 - 64 + 16).
    {
      uint8_t b64[64] = {0};
      iv_op rep64 = {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .usage = 0, .total_length = 64, .offset = 0, .length = 64, .data = b64}};
      iv_op rep16 = {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}};
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.update_count = 0;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &rep64;
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &l) == IV_OK);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);  // NotEnqueued rollback!
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(live_b == 32);
      f.serial = serial++; f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES; f.update_count = 1;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &rep16;
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1;
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(live_b == 16 && pend_b == 0);
      assert(take_report(gpu, &rep) && rep.count == 0);
    }

    // Multi-slot in-flight: A committed (not yet retired), B uncommitted rolled back.
    // B snapshots after A; B rollback truncates staging to B's start (keeping A's append) and preserves
    // A's live & pending-destroy objects; A's retirement then destroys only A's pending-destroy.
    {
      iv_op s0 = {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 30, .usage = 0, .total_length = 64, .offset = 0, .length = 16, .data = bdata}};
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.update_count = 0;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &s0;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(live_b == 16 && stag_b == 16 && fake_live_count(1) == 1);

      // Slot A: replace id=1 (16 B) + append chunk 1 to id=30 (stag 16 -> 32). Commit but do NOT retire yet.
      iv_op a_ops[2] = {
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 30, .usage = 0, .total_length = 64, .offset = 16, .length = 16, .data = bdata}},
      };
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 2; f.ops_first_seq = next_seq; f.ops = a_ops;
      id<MTLCommandBuffer> cbA = [injected commandBuffer];
      iv_gpu_lease lA = {0};
      assert(submit(cbA, target16, nil, &lA) == IV_OK);
      [cbA commit];
      assert(fake_live_count(1) == 2);  // old id=1 pending in A + new id=1 live
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(stag_b == 32 && pend_b == 16);

      // Slot B (while A is in-flight & unretired): use slot 1 and a separate render target so
      // aliases(other->target, target) does not reject it; append chunk 2 to id=30 (32 -> 48),
      // create id=31, drop id=1.
      id<MTLTexture> target16b = texture(16, 16, NULL);
      iv_op b_ops[3] = {
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 30, .usage = 0, .total_length = 64, .offset = 32, .length = 16, .data = bdata}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 31, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}},
          {.kind = IV_OP_G3D_BUFFER_DROP, .u.g3d_buffer_drop = {.id = 1}},
      };
      f.slot = 1; f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 3; f.ops_first_seq = next_seq + 2; f.ops = b_ops;
      id<MTLCommandBuffer> cbB = [injected commandBuffer];
      iv_gpu_lease lB = {0};
      assert(submit(cbB, target16b, nil, &lB) == IV_OK);
      f.slot = 0;
      assert(iv_gpu_retire(gpu, &lB) == IV_OK);  // B NotEnqueued -> rollback!
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(stag_b == 32 && live_b == 16 && pend_b == 16 && fake_live_count(1) == 2);

      // Now retire A: destroys A's old id=1, keeps A's new id=1 and staging=32.
      wait_completed(cbA);
      assert(iv_gpu_retire(gpu, &lA) == IV_OK);
      next_seq += 2;
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(stag_b == 32 && live_b == 16 && pend_b == 0 && fake_live_count(1) == 1);
      assert(take_report(gpu, &rep) && rep.count == 0);
    }

    // 10b) Target flags (FLOAT16, DEPTH, MSAA_4X, MIPMAPS), attachment budget parity with
    //      mb_gpu3d_calc_rt_mem, rebuild invalidation, mixing rules, and rollback with flags.
    {
      G3dBuf pass_dm = {0};
      g3d_b_i32(&pass_dm, 1); g3d_b_f32(&pass_dm, 0); g3d_b_f32(&pass_dm, 0); g3d_b_f32(&pass_dm, 0); g3d_b_f32(&pass_dm, 1);
      g3d_b_i32(&pass_dm, 1); g3d_b_f32(&pass_dm, 1.0f);  // has_cd=1, cd=1.0
      g3d_b_i32(&pass_dm, 0); g3d_b_i32(&pass_dm, 0); g3d_b_i32(&pass_dm, 64); g3d_b_i32(&pass_dm, 64);
      g3d_b_i32(&pass_dm, 1);
      g3d_b_i32(&pass_dm, 1); g3d_b_i32(&pass_dm, 1); g3d_b_i32(&pass_dm, 1);
      g3d_b_i32(&pass_dm, 0); g3d_b_i32(&pass_dm, 0); g3d_b_i32(&pass_dm, 3); g3d_b_i32(&pass_dm, 0); g3d_b_i32(&pass_dm, 1);
      g3d_b_i32(&pass_dm, 0); g3d_b_i32(&pass_dm, 0);
      g3d_b_i32(&pass_dm, 0); g3d_b_i32(&pass_dm, 0); g3d_b_i32(&pass_dm, 0); g3d_b_i32(&pass_dm, 0); g3d_b_i32(&pass_dm, 0);

      iv_op p_dm = {.kind = IV_OP_G3D_PASS,
                    .u.g3d_pass = {.layer = 50, .width = 64, .height = 64,
                                   .flags = MB_GPU3D_TARGET_DEPTH | MB_GPU3D_TARGET_MSAA_4X,
                                   .length = (uint32_t)pass_dm.len, .data = pass_dm.buf}};
      f.serial = serial++; f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES; f.update_count = 1;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &p_dm;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      f.update_count = 0;
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);
      uint32_t is_bgra8 = 99; uint32_t mips_cnt = 0;
      assert(iv_gpu_test_layer_info(gpu, 50, &is_bgra8, &mips_cnt) && is_bgra8 == 1 && mips_cnt == 1);
      uint64_t exp_dm = mb_gpu3d_calc_rt_mem(64, 64, MB_GPU3D_FMT_BGRA8_UNORM, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
      assert(iv_gpu_test_g3d_rt_mem_bytes(gpu) == exp_dm && exp_dm > 0);

      // Rebuild layer 50 as FLOAT16 | MIPMAPS | DEPTH | MSAA_4X -> RGBA16F, mips > 1, old RT invalidated.
      int rtd0 = fake_g3d.rt_destroys;
      iv_op p_all = p_dm;
      p_all.u.g3d_pass.flags = IV_G3D_TARGET_FLOAT16 | IV_G3D_TARGET_DEPTH |
                               IV_G3D_TARGET_MSAA_4X | IV_G3D_TARGET_MIPMAPS;
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &p_all;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);
      assert(fake_g3d.rt_destroys > rtd0);
      assert(iv_gpu_test_layer_info(gpu, 50, &is_bgra8, &mips_cnt) && is_bgra8 == 0 && mips_cnt > 1);
      uint64_t exp_all = mb_gpu3d_calc_rt_mem(64, 64, MB_GPU3D_FMT_RGBA16_FLOAT, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
      assert(iv_gpu_test_g3d_rt_mem_bytes(gpu) == exp_all && exp_all > exp_dm);

      // Rollback (NotEnqueued) of a flagged pass on layer 51 invalidates layer 51's cached RT.
      iv_op p_rb51 = p_all;
      p_rb51.u.g3d_pass.layer = 51;
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &p_rb51;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);  // rollback!
      assert(iv_gpu_test_g3d_rt_mem_bytes(gpu) == exp_all);

      // [t01] SHADER_RUN (8-bit) whose program is missing on the device, aimed at the
      // FLOAT16|MIPMAPS|DEPTH|MSAA_4X layer 50. The guest drops its attachment mirror for layer 50
      // when it enqueues this write (remote.m ivr_shader_run), so the device must also invalidate
      // layer 50's cached attachments to keep device attachment bytes <= guest mirror.
      iv_op miss_run = {.kind = IV_OP_SHADER_RUN,
                        .u.shader_run = {.program = 4242, .layer = 50, .width = 64, .height = 64, .flags = 0}};
      f.serial = serial++; f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES; f.update_count = 1;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &miss_run;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      f.update_count = 0;
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1;
      assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_PROGRAM_MISSING);
      assert(iv_gpu_test_g3d_rt_mem_bytes(gpu) == 0);

      // Re-populate layer 50's cached 3D attachments before MESH_DRAW rebuild test so T06b is pinned.
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &p_all;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);
      assert(iv_gpu_test_g3d_rt_mem_bytes(gpu) == exp_all);

      // Mixing rule: MESH_DRAW writing to FLOAT16|MIPMAPS layer 50 rebuilds to 8-bit BGRA8 non-mip
      // and invalidates 3D attachments (rt_mem_bytes -> 0).
      static const float mv[4 * 4] = {0, 0, 0, 0, 16, 0, 1, 0, 16, 16, 1, 1, 0, 16, 0, 1};
      static const uint32_t mi[6] = {0, 1, 2, 0, 2, 3};
      float mc[24];
      mesh_fill_cmd(mc, 0, 6, 0, 0, 0, 0, 0, 1.0f, 0,0,0,0, 0,0,0,0, 1.0f, 0.0f, 0.0f);
      iv_op mix_mesh = {.kind = IV_OP_MESH_DRAW,
                        .u.mesh_draw = {.layer = 50, .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
                                        .vertex_count = 4, .index_count = 6, .command_count = 1,
                                        .verts = mv, .indices = mi, .cmds = mc}};
      f.serial = serial++; f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES; f.update_count = 1;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &mix_mesh;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      f.update_count = 0;
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);
      assert(iv_gpu_test_layer_info(gpu, 50, &is_bgra8, &mips_cnt) && is_bgra8 == 1 && mips_cnt == 1);
      assert(iv_gpu_test_g3d_rt_mem_bytes(gpu) == 0);

      // Mixing rule reverse: FLOAT16 G3D_PASS writing to 8-bit layer 50 rebuilds to RGBA16F.
      iv_op mix_f16 = {.kind = IV_OP_G3D_PASS,
                       .u.g3d_pass = {.layer = 50, .width = 16, .height = 16,
                                      .flags = MB_GPU3D_TARGET_FLOAT16,
                                      .length = (uint32_t)pass_b.len, .data = pass_b.buf}};
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &mix_f16;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);
      assert(iv_gpu_test_layer_info(gpu, 50, &is_bgra8, &mips_cnt) && is_bgra8 == 0 && mips_cnt == 1);

      // [m08 killer] Same-size 8-bit non-mip layer 52 written by a MIPMAPS-only G3D_PASS must rebuild to mipmapped.
      iv_op base8_52 = {.kind = IV_OP_G3D_PASS,
                        .u.g3d_pass = {.layer = 52, .width = 16, .height = 16, .flags = 0,
                                       .length = (uint32_t)pass_b.len, .data = pass_b.buf}};
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &base8_52;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);
      assert(iv_gpu_test_layer_info(gpu, 52, &is_bgra8, &mips_cnt) && is_bgra8 == 1 && mips_cnt == 1);
      iv_op mip8_52 = base8_52;
      mip8_52.u.g3d_pass.flags = IV_G3D_TARGET_MIPMAPS;
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &mip8_52;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);
      assert(iv_gpu_test_layer_info(gpu, 52, &is_bgra8, &mips_cnt) && is_bgra8 == 1 && mips_cnt > 1);
      iv_op d52 = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 52}};
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &d52;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);

      iv_op d50 = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 50}};
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &d50;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);
    }

    // 11) Live budget 124 MiB + 8 MiB replace succeeds (staging does NOT count toward live budget, §10.8 #6)
    //     and pending-destroy >= 128 MiB pauses via quota_stopped rather than failing (§10.8 #3).
    {
      static uint8_t chunk256k[IV_G3D_CHUNK_MAX];
      iv_op r_rst = {.kind = IV_OP_G3D_RESET};
      f.serial = serial++; f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES; f.update_count = 1; f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &r_rst;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      f.update_count = 0;
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1; assert(take_report(gpu, &rep) && rep.count == 0);

      // Upload 15 x 8 MiB (120 MiB) + 1 x 4 MiB = 124 MiB live.
      // Each 8 MiB buffer = 32 chunks of 256 KiB. Send 16 chunks (4 MiB) per packet (fits in 8 MiB packet!).
      for (uint32_t bi = 0; bi < 16; ++bi) {
        uint32_t total_sz = (bi < 15) ? IV_G3D_BUFFER_MAX : (4U * 1024U * 1024U);
        for (uint32_t off = 0; off < total_sz; ) {
          iv_op cops[16];
          uint32_t nc = 0;
          while (nc < 16 && off < total_sz) {
            cops[nc] = (iv_op){.kind = IV_OP_G3D_BUFFER,
                               .u.g3d_buffer = {.id = 100 + bi, .usage = 0, .total_length = total_sz,
                                                .offset = off, .length = IV_G3D_CHUNK_MAX, .data = chunk256k}};
            off += IV_G3D_CHUNK_MAX;
            ++nc;
          }
          f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = nc; f.ops_first_seq = next_seq; f.ops = cops;
          cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
          commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
          next_seq += nc; assert(take_report(gpu, &rep) && rep.count == 0);
        }
      }
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(live_b == 124ULL * 1024ULL * 1024ULL && stag_b == 0 && pend_b == 0);

      // Replace 8 MiB buffer id=100 while live=124 MiB -> 124 - 8 + 8 = 124 <= 128 MiB -> SUCCEEDS!
      for (uint32_t off = 0; off < IV_G3D_BUFFER_MAX; ) {
        iv_op cops[16];
        uint32_t nc = 0;
        while (nc < 16 && off < IV_G3D_BUFFER_MAX) {
          cops[nc] = (iv_op){.kind = IV_OP_G3D_BUFFER,
                             .u.g3d_buffer = {.id = 100, .usage = 0, .total_length = IV_G3D_BUFFER_MAX,
                                              .offset = off, .length = IV_G3D_CHUNK_MAX, .data = chunk256k}};
          off += IV_G3D_CHUNK_MAX;
          ++nc;
        }
        f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = nc; f.ops_first_seq = next_seq; f.ops = cops;
        cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
        commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
        next_seq += nc; assert(take_report(gpu, &rep) && rep.count == 0);
      }
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(live_b == 124ULL * 1024ULL * 1024ULL && stag_b == 0 && pend_b == 0);

      // Add 1 more 4 MiB buffer -> live = 128 MiB; then G3D_RESET + create small buf + replace small buf in SAME packet ->
      // G3D_RESET puts 128 MiB in pending_destroy -> replace pauses via quota_stopped (0 failures)!
      {
        iv_op cops[16];
        for (uint32_t k = 0; k < 16; ++k) {
          cops[k] = (iv_op){.kind = IV_OP_G3D_BUFFER,
                            .u.g3d_buffer = {.id = 116, .usage = 0, .total_length = 4U * 1024U * 1024U,
                                             .offset = k * IV_G3D_CHUNK_MAX, .length = IV_G3D_CHUNK_MAX, .data = chunk256k}};
        }
        f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 16; f.ops_first_seq = next_seq; f.ops = cops;
        cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
        commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
        next_seq += 16; assert(take_report(gpu, &rep) && rep.count == 0);
      }
      iv_gpu_test_reset_quota_stops();
      iv_op pd_ops[3] = {
          {.kind = IV_OP_G3D_RESET},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 200, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 200, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}},
      };
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 3; f.ops_first_seq = next_seq; f.ops = pd_ops;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      assert(iv_gpu_test_quota_stops() == 1);
      assert(take_report(gpu, &rep) && rep.count == 0 && rep.ops_applied == next_seq + 1);
      // After retire, pending_destroy_bytes == 0 -> resending resumes and finishes op 3 cleanly!
      f.serial = serial++; f.flags = IV_FULL_FRAME;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 3;
      assert(take_report(gpu, &rep) && rep.count == 0 && rep.ops_applied == next_seq - 1);
    }

    // 12) Separate 3D ledgers: IV_GPU3D_LIVE_BYTES (128 MiB buffers) and IV_GPU3D_RT_LIVE_BYTES
    //     (1024 MiB executor RT attachments). Test:
    //     (a) adapted t02: same layer repeated pass > 512 MiB (4096x4096 BGRA8|DEPTH|MSAA_4X = 576 MiB)
    //         replaces own old attachments rather than double-counting (kills m01);
    //     (b) exact RT ledger boundary: just fits <= 1024 MiB vs just exceeds -> LAYER_BUDGET;
    //     (c) ledger independence: RT near 1024 MiB does NOT block 128 MiB buffers (and 128 MiB + 16 B
    //         buffer still fails), and 128 MiB buffers do NOT block a 576 MiB RT pass.
    {
      G3dBuf pass_big = {0};
      g3d_b_i32(&pass_big, 1); g3d_b_f32(&pass_big, 0); g3d_b_f32(&pass_big, 0); g3d_b_f32(&pass_big, 0); g3d_b_f32(&pass_big, 1);
      g3d_b_i32(&pass_big, 1); g3d_b_f32(&pass_big, 1.0f);
      g3d_b_i32(&pass_big, 0); g3d_b_i32(&pass_big, 0); g3d_b_i32(&pass_big, 4096); g3d_b_i32(&pass_big, 4096);
      g3d_b_i32(&pass_big, 1);
      g3d_b_i32(&pass_big, 1); g3d_b_i32(&pass_big, 1); g3d_b_i32(&pass_big, 100);
      g3d_b_i32(&pass_big, 0); g3d_b_i32(&pass_big, 0); g3d_b_i32(&pass_big, 3); g3d_b_i32(&pass_big, 0); g3d_b_i32(&pass_big, 1);
      g3d_b_i32(&pass_big, 0); g3d_b_i32(&pass_big, 0);
      g3d_b_i32(&pass_big, 0); g3d_b_i32(&pass_big, 0); g3d_b_i32(&pass_big, 0); g3d_b_i32(&pass_big, 0); g3d_b_i32(&pass_big, 0);
      iv_op p_buf100 = {.kind = IV_OP_G3D_BUFFER,
                        .u.g3d_buffer = {.id = 100, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}};
      iv_op p_pipe1 = {.kind = IV_OP_G3D_PIPELINE,
                       .u.g3d_pipeline = {.id = 1, .length = (uint32_t)pipe_desc.len, .data = pipe_desc.buf}};
      uint32_t dm_flags = IV_G3D_TARGET_DEPTH | IV_G3D_TARGET_MSAA_4X;
      uint64_t exp_56 = mb_gpu3d_calc_rt_mem(4096, 4096, MB_GPU3D_FMT_BGRA8_UNORM, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
      assert(exp_56 > (uint64_t)IV_GPU3D_RT_LIVE_BYTES / 2 && exp_56 < (uint64_t)IV_GPU3D_RT_LIVE_BYTES);
      iv_op p56 = {.kind = IV_OP_G3D_PASS,
                   .u.g3d_pass = {.layer = 56, .width = 4096, .height = 4096, .flags = dm_flags,
                                  .length = (uint32_t)pass_big.len, .data = pass_big.buf}};
      iv_op init_ops[3] = {p_buf100, p_pipe1, p56};
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.update_count = 0;
      f.op_count = 3; f.ops_first_seq = next_seq; f.ops = init_ops;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 3;
      assert(take_report(gpu, &rep) && rep.count == 0);
      assert(iv_gpu_test_g3d_rt_mem_bytes(gpu) == exp_56);

      // (a) Repeat same >512 MiB pass on layer 56 -> must replace own old attachments (kills m01).
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &p56;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1;
      assert(take_report(gpu, &rep) && rep.count == 0);
      assert(iv_gpu_test_g3d_rt_mem_bytes(gpu) == exp_56);

      // (b) Exact RT ledger boundary: layer 57 (4096x3185 = 469,647,360 B) + layer 58 (64x49 = 112,896 B)
      //     -> total 1,073,740,032 B <= 1024 MiB (FITS); layer 59 (64x2 = 4,608 B) -> 1,073,744,640 B > 1024 MiB (LAYER_BUDGET).
      G3dBuf pass_57 = pass_big;
      int32_t h57 = 3185; memcpy(pass_57.buf + 40, &h57, 4);
      iv_op p57 = {.kind = IV_OP_G3D_PASS,
                   .u.g3d_pass = {.layer = 57, .width = 4096, .height = 3185, .flags = dm_flags,
                                  .length = (uint32_t)pass_57.len, .data = pass_57.buf}};
      G3dBuf pass_58 = pass_big;
      int32_t w58 = 64, h58 = 49; memcpy(pass_58.buf + 36, &w58, 4); memcpy(pass_58.buf + 40, &h58, 4);
      iv_op p58 = {.kind = IV_OP_G3D_PASS,
                   .u.g3d_pass = {.layer = 58, .width = 64, .height = 49, .flags = dm_flags,
                                  .length = (uint32_t)pass_58.len, .data = pass_58.buf}};
      G3dBuf pass_59 = pass_big;
      int32_t w59 = 64, h59 = 2; memcpy(pass_59.buf + 36, &w59, 4); memcpy(pass_59.buf + 40, &h59, 4);
      iv_op p59 = {.kind = IV_OP_G3D_PASS,
                   .u.g3d_pass = {.layer = 59, .width = 64, .height = 2, .flags = dm_flags,
                                  .length = (uint32_t)pass_59.len, .data = pass_59.buf}};
      uint64_t exp_57 = mb_gpu3d_calc_rt_mem(4096, 3185, MB_GPU3D_FMT_BGRA8_UNORM, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
      uint64_t exp_58 = mb_gpu3d_calc_rt_mem(64, 49, MB_GPU3D_FMT_BGRA8_UNORM, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
      uint64_t exp_59 = mb_gpu3d_calc_rt_mem(64, 2, MB_GPU3D_FMT_BGRA8_UNORM, MB_GPU3D_FMT_DEPTH32_FLOAT, 4, 1);
      assert(exp_56 + exp_57 + exp_58 <= (uint64_t)IV_GPU3D_RT_LIVE_BYTES &&
             exp_56 + exp_57 + exp_58 + exp_59 > (uint64_t)IV_GPU3D_RT_LIVE_BYTES);
      iv_op fit_ops[2] = {p57, p58};
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 2; f.ops_first_seq = next_seq; f.ops = fit_ops;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 2;
      assert(take_report(gpu, &rep) && rep.count == 0);
      assert(iv_gpu_test_g3d_rt_mem_bytes(gpu) == exp_56 + exp_57 + exp_58);

      f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &p59;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1;
      assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET &&
             rep.layer[0] == 59);

      // (c) Independence: while RT attachments are at 1,073,740,032 B (~1024 MiB), buffer ledger still
      //     accepts full 128 MiB (15 x 8 MiB + 1 x (8 MiB - 32 B) alongside existing 32 B buffers 200+100)
      //     and rejects 16 B over 128 MiB; then with buffers at 128 MiB, RT pass of 576 MiB still succeeds!
      static uint8_t bchunk[IV_G3D_CHUNK_MAX];
      iv_op drop100_200[2] = {
          {.kind = IV_OP_G3D_BUFFER_DROP, .u.g3d_buffer_drop = {.id = 200}},
          {.kind = IV_OP_G3D_BUFFER_DROP, .u.g3d_buffer_drop = {.id = 100}},
      };
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 2; f.ops_first_seq = next_seq; f.ops = drop100_200;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 2; assert(take_report(gpu, &rep) && rep.count == 0);
      for (uint32_t bi = 0; bi < 16; ++bi) {
        for (uint32_t off = 0; off < IV_G3D_BUFFER_MAX; ) {
          iv_op cops[16];
          uint32_t nc = 0;
          while (nc < 16 && off < IV_G3D_BUFFER_MAX) {
            cops[nc] = (iv_op){.kind = IV_OP_G3D_BUFFER,
                               .u.g3d_buffer = {.id = 300 + bi, .usage = 0, .total_length = IV_G3D_BUFFER_MAX,
                                                .offset = off, .length = IV_G3D_CHUNK_MAX, .data = bchunk}};
            off += IV_G3D_CHUNK_MAX;
            ++nc;
          }
          f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = nc; f.ops_first_seq = next_seq; f.ops = cops;
          cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
          commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
          next_seq += nc; assert(take_report(gpu, &rep) && rep.count == 0);
        }
      }
      iv_gpu_test_g3d_stats(gpu, NULL, NULL, NULL, NULL, &live_b, &stag_b, &pend_b);
      assert(live_b == (uint64_t)IV_GPU3D_LIVE_BYTES);
      // 16 B over 128 MiB buffer cap -> rejected as G3D_OBJECT_INTERNAL.
      iv_op over_buf = {.kind = IV_OP_G3D_BUFFER,
                        .u.g3d_buffer = {.id = 399, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}};
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &over_buf;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 1;
      assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_G3D_OBJECT_INTERNAL);
      // With buffers at 128 MiB (100% full), drop layers 56..58 and run 576 MiB RT pass on layer 56 -> SUCCEEDS!
      // (Use buffer 300 in pass_big since buffer 100 was dropped.)
      int32_t vb300 = 300; memcpy(pass_big.buf + 56, &vb300, 4);
      iv_op drop_and_run[4] = {
          {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 56}},
          {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 57}},
          {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 58}},
          p56,
      };
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 4; f.ops_first_seq = next_seq; f.ops = drop_and_run;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 4;
      assert(take_report(gpu, &rep) && rep.count == 0);
      assert(iv_gpu_test_g3d_rt_mem_bytes(gpu) == exp_56);
    }

    assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
    assert(iv_gpu_destroy(gpu) == IV_OK);
    assert(fake_g3d.dev_closes == 1);
    assert(fake_live_count(1) == 0 && fake_live_count(2) == 0 && fake_live_count(3) == 0 &&
           fake_live_count(4) == 0 && fake_live_count(5) == 0);

    // (A4) Fake API with float_msaa=0: supply a valid FLOAT16|MSAA_4X pipeline + buffer so ONLY
    //      device-side iv_gpu3d_target_flags_allowed rejects FLOAT16|MSAA_4X as LAYER_CONTENT (kills m09).
    {
      fake_g3d_reset();
      fake_g3d.no_float_msaa = 1;
      iv_gpu_device d4 = {.struct_size = sizeof(d4), .abi_version = IV_WIRE_V2,
                          .capabilities = g3d_caps_mask, .backend = IV_GPU_METAL, .epoch = 1035,
                          .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
                          .gpu3d_api = &fake_g3d_api};
      assert(iv_gpu_create(&d4, &gpu) == IV_OK);
      assert((iv_gpu_gpu3d_caps(gpu) & MB_GPU3D_CAP_FLOAT_MSAA) == 0);
      assert((iv_gpu_gpu3d_caps(gpu) & MB_GPU3D_CAP_FLOAT_TARGETS) != 0);
      assert((iv_gpu_gpu3d_caps(gpu) & MB_GPU3D_CAP_MSAA_4X) != 0);
      assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
      G3dBuf pipe_fm = {0};
      g3d_b_str(&pipe_fm, ""); g3d_b_str(&pipe_fm, ""); g3d_b_str(&pipe_fm, "msl");
      g3d_b_str(&pipe_fm, "vs_main"); g3d_b_str(&pipe_fm, "fs_main");
      g3d_b_i32(&pipe_fm, 0); g3d_b_i32(&pipe_fm, 0);
      g3d_b_i32(&pipe_fm, 16); g3d_b_i32(&pipe_fm, 1);
      g3d_b_i32(&pipe_fm, 0); g3d_b_i32(&pipe_fm, 1); g3d_b_i32(&pipe_fm, 0);
      g3d_b_i32(&pipe_fm, MB_GPU3D_FMT_RGBA16_FLOAT);  // color_format = RGBA16F
      g3d_b_i32(&pipe_fm, 0); g3d_b_i32(&pipe_fm, 4);  // has_depth = 0, sample_count = 4
      g3d_b_i32(&pipe_fm, 0); g3d_b_i32(&pipe_fm, 0); g3d_b_i32(&pipe_fm, 0);
      g3d_b_i32(&pipe_fm, 0); g3d_b_i32(&pipe_fm, 0); g3d_b_i32(&pipe_fm, 0);
      g3d_b_i32(&pipe_fm, 0); g3d_b_i32(&pipe_fm, 1); g3d_b_i32(&pipe_fm, 0); g3d_b_i32(&pipe_fm, 0);
      g3d_b_i32(&pipe_fm, 1); g3d_b_i32(&pipe_fm, 0); g3d_b_i32(&pipe_fm, 0);
      iv_op a4_ops[3] = {
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .usage = 0, .total_length = 16, .offset = 0, .length = 16, .data = bdata}},
          {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 1, .length = (uint32_t)pipe_fm.len, .data = pipe_fm.buf}},
          {.kind = IV_OP_G3D_PASS,
           .u.g3d_pass = {.layer = 60, .width = 16, .height = 16,
                          .flags = IV_G3D_TARGET_FLOAT16 | IV_G3D_TARGET_MSAA_4X,
                          .length = (uint32_t)pass_b.len, .data = pass_b.buf}},
      };
      f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V2, .capabilities = g3d_caps_mask,
                     .flags = IV_FULL_FRAME | IV_FULL_RESOURCES, .epoch = 1035, .generation = 1, .serial = 1,
                     .surface = 1, .slot = 0, .atlas_generation = 1, .width = 16, .height = 16,
                     .logical_width = 16, .logical_height = 16, .scale = 1, .clear = {0, 0, 0, 1},
                     .update_count = 1, .updates = {{IV_ATLAS_MASK, IV_R8, {0, 0, 4, 4}, sizeof(blank_mask), blank_mask}},
                     .op_count = 3, .ops_first_seq = 1, .ops = a4_ops};
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_LAYER_CONTENT &&
             rep.layer[0] == 60);
      assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK && iv_gpu_destroy(gpu) == IV_OK);
    }
  }

  // (B) Real pion_gpu_host_api_v1() Metal backend: ref-pixel parity, same-packet replace, missing input.
  {
    iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V2,
                       .capabilities = g3d_caps_mask, .backend = IV_GPU_METAL, .epoch = 104,
                       .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
                       .gpu3d_api = pion_gpu_host_api_v1()};
    assert(iv_gpu_create(&d, &gpu) == IV_OK);
    uint32_t expected_caps = (uint32_t)(MB_GPU3D_CAP_SUPPORTED | MB_GPU3D_CAP_MSAA_4X |
                                        MB_GPU3D_CAP_FLOAT_TARGETS | MB_GPU3D_CAP_FLOAT_MSAA |
                                        MB_GPU3D_CAP_BGRA8_TARGETS);
    expected_caps |= IV_G3D_CAP_LATE_PIPELINES;
    assert(iv_gpu_gpu3d_caps(gpu) == expected_caps);
    assert((expected_caps & (MB_GPU3D_CAP_DEPTH_SAMPLE | MB_GPU3D_CAP_DEPTH_RESOLVE_4X)) == 0);
    assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);

    const char *src0 = "float4 invar_frag(float2 uv) { return float4(uv.x * 0.9f, uv.y * 0.7f, 0.4f, 1.0f); }";
    const float verts[4 * 4] = {
        -0.75f,  0.75f, 0.0f, 0.0f,
         0.75f,  0.75f, 1.0f, 0.0f,
         0.75f, -0.75f, 1.0f, 1.0f,
        -0.75f, -0.75f, 0.0f, 1.0f,
    };
    const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
    const float tint[4] = {0.9f, 0.75f, 0.35f, 1.0f};
    G3dBuf p1 = g3d_make_color_pipeline();
    G3dBuf p2 = g3d_make_tex_pipeline();
    G3dBuf pass0 = g3d_make_pass(1, 0.1f, 0.2f, 0.3f, 1.0f, 1, 1, 2, 3, 3, 0, 0);
    G3dBuf pass1 = g3d_make_pass(0, 0.0f, 0.0f, 0.0f, 0.0f, 1, 1, 2, 3, 3, 0, 0);
    G3dBuf pass2 = g3d_make_pass(1, 0.05f, 0.1f, 0.15f, 1.0f, 2, 1, 2, 6, 0, IV_LAYER_TEX_BASE + 4000401, 1);

    uint64_t serial = 1, next_seq = 1;
    iv_op setup_ops[12] = {
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 951, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)strlen(src0), .source = src0}},
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 951, .layer = 4000401, .width = 16, .height = 16}},
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 951, .layer = 4000411, .width = 16, .height = 16}},
        {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .usage = 0, .total_length = sizeof(verts), .offset = 0, .length = sizeof(verts), .data = (const uint8_t *)verts}},
        {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 2, .usage = 1, .total_length = sizeof(idx), .offset = 0, .length = sizeof(idx), .data = (const uint8_t *)idx}},
        {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 3, .usage = 3, .total_length = sizeof(tint), .offset = 0, .length = sizeof(tint), .data = (const uint8_t *)tint}},
        {.kind = IV_OP_G3D_SAMPLER, .u.g3d_sampler = {.id = 1, .wrap_s = 0, .wrap_t = 0, .mag_f = 1, .min_f = 1, .cmp_f = 0}},
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 1, .length = (uint32_t)p1.len, .data = p1.buf}},
        {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 2, .length = (uint32_t)p2.len, .data = p2.buf}},
        {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000410, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass0.len, .data = pass0.buf}},
        {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000411, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass1.len, .data = pass1.buf}},
        {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000412, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass2.len, .data = pass2.buf}},
    };
    f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V2, .capabilities = g3d_caps_mask,
                   .flags = IV_FULL_FRAME | IV_FULL_RESOURCES, .epoch = 104, .generation = 1, .serial = serial++,
                   .surface = 1, .slot = 0, .atlas_generation = 1, .width = 16, .height = 16,
                   .logical_width = 16, .logical_height = 16, .scale = 1, .clear = {0, 0, 0, 1},
                   .update_count = 1, .updates = {{IV_ATLAS_MASK, IV_R8, {0, 0, 4, 4}, sizeof(blank_mask), blank_mask}},
                   .op_count = 8, .ops_first_seq = next_seq, .ops = setup_ops};
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease l;
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 8;
    ParsedReport rep;
    assert(take_report(gpu, &rep) && rep.count == 0 && rep.ops_applied == 8);

    f.serial = serial++; f.flags = IV_FULL_FRAME; f.update_count = 0;
    f.op_count = 4; f.ops_first_seq = next_seq; f.ops = setup_ops + 8;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 4;
    assert(take_report(gpu, &rep) && rep.count == 0 && rep.ops_applied == 12);

    const uint32_t lids[3] = {4000410, 4000411, 4000412};
    for (int ci = 0; ci < 3; ++ci) {
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.base_serial = 0;
      f.op_count = 0; f.ops_first_seq = 0; f.ops = NULL; f.instance_count = 0;
      float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
      p[14] = p[15] = 1; p[18] = 16; p[19] = 16;
      p[20] = (float)(IV_LAYER_TEX_BASE + lids[ci]);
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      uint8_t got[IV_GPU3D_REF_BYTES];
      read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
      int diff = 0;
      for (size_t k = 0; k < IV_GPU3D_REF_BYTES; ++k) if (got[k] != iv_gpu3d_ref_pixels[ci][k]) ++diff;
      assert(diff == 0);
    }

    // Same-packet [CREATE ub=red, PASS->L1, REPLACE ub=blue, PASS->L2]: L1 must be red, L2 must be blue!
    const float red_u[4] = {1.0f, 0.0f, 0.0f, 1.0f};
    const float blue_u[4] = {0.0f, 0.0f, 1.0f, 1.0f};
    G3dBuf pass_full = g3d_make_pass(1, 0, 0, 0, 1, 1, 1, 2, 6, 3, 0, 0);
    iv_op same_pkt[4] = {
        {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 3, .usage = 3, .total_length = sizeof(red_u), .offset = 0, .length = sizeof(red_u), .data = (const uint8_t *)red_u}},
        {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000420, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_full.len, .data = pass_full.buf}},
        {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 3, .usage = 3, .total_length = sizeof(blue_u), .offset = 0, .length = sizeof(blue_u), .data = (const uint8_t *)blue_u}},
        {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000421, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_full.len, .data = pass_full.buf}},
    };
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.instance_count = 0;
    f.op_count = 4; f.ops_first_seq = next_seq; f.ops = same_pkt;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 4;
    assert(take_report(gpu, &rep) && rep.count == 0);
    uint8_t px1[4] = {0}, px2[4] = {0};
    const uint32_t pair[2] = {4000420, 4000421};
    for (int pi = 0; pi < 2; ++pi) {
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.base_serial = 0;
      f.op_count = 0; f.ops_first_seq = 0; f.ops = NULL; f.instance_count = 0;
      float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
      p[14] = p[15] = 1; p[18] = 16; p[19] = 16;
      p[20] = (float)(IV_LAYER_TEX_BASE + pair[pi]);
      cb = [injected commandBuffer];
      assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      uint8_t got[16 * 16 * 4];
      read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
      memcpy(pi == 0 ? px1 : px2, got + (8 * 16 + 8) * 4, 4);
    }
    assert(px1[2] > 100 && px1[0] == 0);
    assert(px2[0] == 255 && px2[2] == 0);

    // Missing input layer -> soft IV_OP_FAIL_LAYER_INPUT_MISSING, target retained!
    G3dBuf pass_miss = g3d_make_pass(1, 0, 0, 0, 1, 2, 1, 2, 6, 0, IV_LAYER_TEX_BASE + 4000999, 1);
    iv_op miss_op = {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000422, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_miss.len, .data = pass_miss.buf}};
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.instance_count = 0;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &miss_op;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_LAYER_INPUT_MISSING &&
           rep.layer[0] == 4000422);
    assert(iv_gpu_test_has_layer(gpu, 4000422));

    // Non-layer texture input (id 42) -> rejected with IV_OP_FAIL_LAYER_CONTENT and target removed!
    G3dBuf pass_badtex = g3d_make_pass(1, 0, 0, 0, 1, 2, 1, 2, 6, 0, 42, 1);
    iv_op badtex_op = {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000422, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_badtex.len, .data = pass_badtex.buf}};
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.instance_count = 0;
    f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &badtex_op;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 1;
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_LAYER_CONTENT &&
           rep.layer[0] == 4000422);
    assert(!iv_gpu_test_has_layer(gpu, 4000422));

    // Same-packet [SHADER_RUN -> 4000430, G3D_PASS sampling 4000430 -> 4000431]: lookup_tex must see packet-local layer!
    G3dBuf pass_same_in = g3d_make_pass(1, 0.05f, 0.1f, 0.15f, 1.0f, 2, 1, 2, 6, 0, IV_LAYER_TEX_BASE + 4000430, 1);
    iv_op same_in_ops[2] = {
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 951, .layer = 4000430, .width = 16, .height = 16}},
        {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000431, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_same_in.len, .data = pass_same_in.buf}},
    };
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.instance_count = 0;
    f.op_count = 2; f.ops_first_seq = next_seq; f.ops = same_in_ops;
    cb = [injected commandBuffer];
    assert(submit(cb, target16, nil, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    next_seq += 2;
    assert(take_report(gpu, &rep) && rep.count == 0);
    assert(iv_gpu_test_has_layer(gpu, 4000431));

    // (B2) Real-Metal target flags pixel verification + byte-for-byte parity vs standalone executor:
    //      Covers DEPTH, MSAA_4X, FLOAT16 (>1.0 HDR preserved), FLOAT16|MSAA_4X, and MIPMAPS.
    {
      G3dBuf (^make_solid_pipe)(int, int, int) = ^(int color_fmt, int has_depth, int samples) {
        static const char *solid_msl =
            "#include <metal_stdlib>\n"
            "using namespace metal;\n"
            "struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
            "struct VOut { float4 pos [[position]]; float2 uv; };\n"
            "struct U { float4 color; float4 zpad; };\n"
            "vertex VOut vs_main(VIn in [[stage_in]], constant U& u [[buffer(0)]]) {\n"
            "  VOut o; o.pos = float4(in.pos, u.zpad.x, 1.0); o.uv = in.uv; return o;\n"
            "}\n"
            "fragment float4 fs_main(VOut in [[stage_in]], constant U& u [[buffer(0)]]) {\n"
            "  return u.color;\n"
            "}\n";
        G3dBuf b = {0};
        g3d_b_str(&b, ""); g3d_b_str(&b, ""); g3d_b_str(&b, solid_msl); g3d_b_str(&b, "vs_main"); g3d_b_str(&b, "fs_main");
        g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_str(&b, "U");
        g3d_b_i32(&b, 0);
        g3d_b_i32(&b, 16); g3d_b_i32(&b, 2);
        g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0);
        g3d_b_i32(&b, 1); g3d_b_i32(&b, 1); g3d_b_i32(&b, 8);
        g3d_b_i32(&b, color_fmt);
        g3d_b_i32(&b, has_depth); g3d_b_i32(&b, samples);
        g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
        g3d_b_i32(&b, has_depth ? 1 : 0); g3d_b_i32(&b, has_depth ? 1 : 0); g3d_b_i32(&b, has_depth ? 2 : 0);
        g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
        return b;
      };
      G3dBuf (^make_sample_pipe)(const char *) = ^(const char *fs_body) {
        G3dBuf b = {0};
        g3d_b_str(&b, ""); g3d_b_str(&b, ""); g3d_b_str(&b, fs_body); g3d_b_str(&b, "vs_main"); g3d_b_str(&b, "fs_main");
        g3d_b_i32(&b, 0);
        g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_str(&b, "t");
        g3d_b_i32(&b, 16); g3d_b_i32(&b, 2);
        g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0);
        g3d_b_i32(&b, 1); g3d_b_i32(&b, 1); g3d_b_i32(&b, 8);
        g3d_b_i32(&b, 0);
        g3d_b_i32(&b, 0); g3d_b_i32(&b, 1);
        g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
        g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
        g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0); g3d_b_i32(&b, 1); g3d_b_i32(&b, 0); g3d_b_i32(&b, 0);
        return b;
      };
      static const char *half_msl =
          "#include <metal_stdlib>\n"
          "using namespace metal;\n"
          "struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
          "struct VOut { float4 pos [[position]]; float2 uv; };\n"
          "vertex VOut vs_main(VIn in [[stage_in]]) {\n"
          "  VOut o; o.pos = float4(in.pos, 0.0, 1.0); o.uv = in.uv; return o;\n"
          "}\n"
          "fragment float4 fs_main(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
          "  float4 c = t.sample(s, in.uv);\n"
          "  return float4(c.rgb * 0.5f, 1.0f);\n"
          "}\n";
      static const char *mip4_msl =
          "#include <metal_stdlib>\n"
          "using namespace metal;\n"
          "struct VIn { float2 pos [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
          "struct VOut { float4 pos [[position]]; float2 uv; };\n"
          "vertex VOut vs_main(VIn in [[stage_in]]) {\n"
          "  VOut o; o.pos = float4(in.pos, 0.0, 1.0); o.uv = in.uv; return o;\n"
          "}\n"
          "fragment float4 fs_main(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
          "  float4 c = t.sample(s, in.uv, level(4.0f));\n"
          "  return float4(c.rgb, 1.0f);\n"
          "}\n";

      // Geometry buffers: full quad (id=10), diagonal triangle (id=11), left/right halves (id=12, 13).
      const float q_full[4 * 4] = {-1, 1, 0, 0,  1, 1, 1, 0,  1, -1, 1, 1,  -1, -1, 0, 1};
      const float q_diag[3 * 4] = {-1, -1, 0, 1,  1, -1, 1, 1,  1, 1, 1, 0};
      const float q_left[4 * 4] = {-1, 1, 0, 0,  0, 1, 0.5f, 0,  0, -1, 0.5f, 1,  -1, -1, 0, 1};
      const float q_right[4 * 4] = {0, 1, 0.5f, 0,  1, 1, 1, 0,  1, -1, 1, 1,  0, -1, 0.5f, 1};
      const float u_near_g[8] = {0, 1, 0, 1,  0.2f, 0, 0, 0};
      const float u_far_r[8]  = {1, 0, 0, 1,  0.8f, 0, 0, 0};
      const float u_white[8]  = {1, 1, 1, 1,  0.0f, 0, 0, 0};
      const float u_hdr[8]    = {2.0f, 0.5f, 0.0f, 1.0f,  0.0f, 0, 0, 0};
      const float u_red[8]    = {1, 0, 0, 1,  0.0f, 0, 0, 0};
      const float u_blue[8]   = {0, 0, 1, 1,  0.0f, 0, 0, 0};

      G3dBuf p_depth = make_solid_pipe(0, 1, 1);
      G3dBuf p_msaa = make_solid_pipe(0, 0, 4);
      G3dBuf p_f16 = make_solid_pipe(MB_GPU3D_FMT_RGBA16_FLOAT, 0, 1);
      G3dBuf p_f16_msaa = make_solid_pipe(MB_GPU3D_FMT_RGBA16_FLOAT, 0, 4);
      G3dBuf p_bgra = make_solid_pipe(0, 0, 1);
      G3dBuf p_half = make_sample_pipe(half_msl);
      G3dBuf p_mip4 = make_sample_pipe(mip4_msl);
      G3dBuf p_depth_msaa = make_solid_pipe(0, 1, 4);

      // Upload buffers + pipelines (2 pipelines per packet for compile quota).
      iv_op buf_ops[10] = {
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 10, .usage = 0, .total_length = sizeof(q_full), .offset = 0, .length = sizeof(q_full), .data = (const uint8_t *)q_full}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 11, .usage = 0, .total_length = sizeof(q_diag), .offset = 0, .length = sizeof(q_diag), .data = (const uint8_t *)q_diag}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 12, .usage = 0, .total_length = sizeof(q_left), .offset = 0, .length = sizeof(q_left), .data = (const uint8_t *)q_left}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 13, .usage = 0, .total_length = sizeof(q_right), .offset = 0, .length = sizeof(q_right), .data = (const uint8_t *)q_right}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 14, .usage = 3, .total_length = sizeof(u_near_g), .offset = 0, .length = sizeof(u_near_g), .data = (const uint8_t *)u_near_g}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 15, .usage = 3, .total_length = sizeof(u_far_r), .offset = 0, .length = sizeof(u_far_r), .data = (const uint8_t *)u_far_r}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 16, .usage = 3, .total_length = sizeof(u_white), .offset = 0, .length = sizeof(u_white), .data = (const uint8_t *)u_white}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 17, .usage = 3, .total_length = sizeof(u_hdr), .offset = 0, .length = sizeof(u_hdr), .data = (const uint8_t *)u_hdr}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 18, .usage = 3, .total_length = sizeof(u_red), .offset = 0, .length = sizeof(u_red), .data = (const uint8_t *)u_red}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 19, .usage = 3, .total_length = sizeof(u_blue), .offset = 0, .length = sizeof(u_blue), .data = (const uint8_t *)u_blue}},
      };
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.instance_count = 0;
      f.op_count = 10; f.ops_first_seq = next_seq; f.ops = buf_ops;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 10; assert(take_report(gpu, &rep) && rep.count == 0);

      iv_op pipe_ops[9] = {
          {.kind = IV_OP_G3D_SAMPLER, .u.g3d_sampler = {.id = 2, .wrap_s = 0, .wrap_t = 0, .mag_f = 1, .min_f = 5, .cmp_f = 0}},
          {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 10, .length = (uint32_t)p_depth.len, .data = p_depth.buf}},
          {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 11, .length = (uint32_t)p_msaa.len, .data = p_msaa.buf}},
          {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 12, .length = (uint32_t)p_f16.len, .data = p_f16.buf}},
          {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 13, .length = (uint32_t)p_f16_msaa.len, .data = p_f16_msaa.buf}},
          {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 14, .length = (uint32_t)p_bgra.len, .data = p_bgra.buf}},
          {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 15, .length = (uint32_t)p_half.len, .data = p_half.buf}},
          {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 16, .length = (uint32_t)p_mip4.len, .data = p_mip4.buf}},
          {.kind = IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 17, .length = (uint32_t)p_depth_msaa.len, .data = p_depth_msaa.buf}},
      };
      for (int pi = 0; pi < 9; pi += 2) {
        uint32_t cnt = (pi + 2 <= 9) ? 2 : 1;
        f.serial = serial++; f.flags = IV_FULL_FRAME; f.instance_count = 0;
        f.op_count = cnt; f.ops_first_seq = next_seq; f.ops = pipe_ops + pi;
        cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
        commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
        next_seq += cnt; assert(take_report(gpu, &rep) && rep.count == 0);
      }

      // Build the 5 feature passes + readout passes:
      // 1) DEPTH: draw near green (z=0.2) FIRST, far red (z=0.8) SECOND -> center MUST be green!
      G3dBuf pass_depth = {0};
      g3d_b_i32(&pass_depth, 1); g3d_b_f32(&pass_depth, 0); g3d_b_f32(&pass_depth, 0); g3d_b_f32(&pass_depth, 0); g3d_b_f32(&pass_depth, 1);
      g3d_b_i32(&pass_depth, 1); g3d_b_f32(&pass_depth, 1.0f);
      g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 16); g3d_b_i32(&pass_depth, 16);
      g3d_b_i32(&pass_depth, 2);
      // Draw 0: near green (ub=14)
      g3d_b_i32(&pass_depth, 10); g3d_b_i32(&pass_depth, 1); g3d_b_i32(&pass_depth, 10);
      g3d_b_i32(&pass_depth, 2); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 6); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 1);
      g3d_b_i32(&pass_depth, 1); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 14);
      g3d_b_i32(&pass_depth, 0);
      g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 0);
      // Draw 1: far red (ub=15)
      g3d_b_i32(&pass_depth, 10); g3d_b_i32(&pass_depth, 1); g3d_b_i32(&pass_depth, 10);
      g3d_b_i32(&pass_depth, 2); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 6); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 1);
      g3d_b_i32(&pass_depth, 1); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 15);
      g3d_b_i32(&pass_depth, 0);
      g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 0); g3d_b_i32(&pass_depth, 0);

      // 2) MSAA_4X: diagonal white triangle (vb=11, ib=0, count=3, ub=16)
      G3dBuf pass_msaa = g3d_make_pass(1, 0, 0, 0, 1, 11, 11, 0, 3, 16, 0, 0);
      // 3) FLOAT16: HDR (2.0, 0.5, 0, 1) -> layer 4000442, then half-scale readout -> 4000443
      G3dBuf pass_f16 = g3d_make_pass(1, 0, 0, 0, 1, 12, 10, 2, 6, 17, 0, 0);
      G3dBuf pass_f16_read = g3d_make_pass(1, 0, 0, 0, 1, 15, 10, 2, 6, 0, IV_LAYER_TEX_BASE + 4000442, 1);
      // 4) FLOAT16 | MSAA_4X: HDR diagonal triangle -> layer 4000444, then half-scale readout -> 4000445
      G3dBuf pass_f16m = g3d_make_pass(1, 0, 0, 0, 1, 13, 11, 0, 3, 17, 0, 0);
      G3dBuf pass_f16m_read = g3d_make_pass(1, 0, 0, 0, 1, 15, 10, 2, 6, 0, IV_LAYER_TEX_BASE + 4000444, 1);
      // 5) MIPMAPS: left-half red + right-half blue -> layer 4000446, then level(4.0) readout -> 4000447
      G3dBuf pass_mip = {0};
      g3d_b_i32(&pass_mip, 1); g3d_b_f32(&pass_mip, 0); g3d_b_f32(&pass_mip, 0); g3d_b_f32(&pass_mip, 0); g3d_b_f32(&pass_mip, 1);
      g3d_b_i32(&pass_mip, 0); g3d_b_f32(&pass_mip, 1.0f);
      g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 16); g3d_b_i32(&pass_mip, 16);
      g3d_b_i32(&pass_mip, 2);
      g3d_b_i32(&pass_mip, 14); g3d_b_i32(&pass_mip, 1); g3d_b_i32(&pass_mip, 12);
      g3d_b_i32(&pass_mip, 2); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 6); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 1);
      g3d_b_i32(&pass_mip, 1); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 18);
      g3d_b_i32(&pass_mip, 0);
      g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 0);
      g3d_b_i32(&pass_mip, 14); g3d_b_i32(&pass_mip, 1); g3d_b_i32(&pass_mip, 13);
      g3d_b_i32(&pass_mip, 2); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 6); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 1);
      g3d_b_i32(&pass_mip, 1); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 19);
      g3d_b_i32(&pass_mip, 0);
      g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 0); g3d_b_i32(&pass_mip, 0);
      G3dBuf pass_mip_read = g3d_make_pass(1, 0, 0, 0, 1, 16, 10, 2, 6, 0, IV_LAYER_TEX_BASE + 4000446, 2);
      // 6) DEPTH | MSAA_4X (hair benchmark combo): near green diagonal triangle (z=0.2) FIRST,
      //    far red full quad (z=0.8) SECOND -> depth keeps green in front, 4x MSAA blends edge!
      G3dBuf pass_depth_msaa = {0};
      g3d_b_i32(&pass_depth_msaa, 1); g3d_b_f32(&pass_depth_msaa, 0); g3d_b_f32(&pass_depth_msaa, 0); g3d_b_f32(&pass_depth_msaa, 0); g3d_b_f32(&pass_depth_msaa, 1);
      g3d_b_i32(&pass_depth_msaa, 1); g3d_b_f32(&pass_depth_msaa, 1.0f);
      g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 16); g3d_b_i32(&pass_depth_msaa, 16);
      g3d_b_i32(&pass_depth_msaa, 2);
      // Draw 0: near green diagonal triangle (vb=11, ib=0, count=3, ub=14)
      g3d_b_i32(&pass_depth_msaa, 17); g3d_b_i32(&pass_depth_msaa, 1); g3d_b_i32(&pass_depth_msaa, 11);
      g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 3); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 1);
      g3d_b_i32(&pass_depth_msaa, 1); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 14);
      g3d_b_i32(&pass_depth_msaa, 0);
      g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 0);
      // Draw 1: far red full quad (vb=10, ib=2, count=6, ub=15)
      g3d_b_i32(&pass_depth_msaa, 17); g3d_b_i32(&pass_depth_msaa, 1); g3d_b_i32(&pass_depth_msaa, 10);
      g3d_b_i32(&pass_depth_msaa, 2); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 6); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 1);
      g3d_b_i32(&pass_depth_msaa, 1); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 15);
      g3d_b_i32(&pass_depth_msaa, 0);
      g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 0); g3d_b_i32(&pass_depth_msaa, 0);

      iv_op feat_ops[9] = {
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000440, .width = 16, .height = 16, .flags = MB_GPU3D_TARGET_DEPTH, .length = (uint32_t)pass_depth.len, .data = pass_depth.buf}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000441, .width = 16, .height = 16, .flags = MB_GPU3D_TARGET_MSAA_4X, .length = (uint32_t)pass_msaa.len, .data = pass_msaa.buf}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000442, .width = 16, .height = 16, .flags = MB_GPU3D_TARGET_FLOAT16, .length = (uint32_t)pass_f16.len, .data = pass_f16.buf}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000443, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_f16_read.len, .data = pass_f16_read.buf}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000444, .width = 16, .height = 16, .flags = MB_GPU3D_TARGET_FLOAT16 | MB_GPU3D_TARGET_MSAA_4X, .length = (uint32_t)pass_f16m.len, .data = pass_f16m.buf}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000445, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_f16m_read.len, .data = pass_f16m_read.buf}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000446, .width = 16, .height = 16, .flags = MB_GPU3D_TARGET_MIPMAPS, .length = (uint32_t)pass_mip.len, .data = pass_mip.buf}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000447, .width = 16, .height = 16, .flags = 0, .length = (uint32_t)pass_mip_read.len, .data = pass_mip_read.buf}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 4000448, .width = 16, .height = 16, .flags = MB_GPU3D_TARGET_DEPTH | MB_GPU3D_TARGET_MSAA_4X, .length = (uint32_t)pass_depth_msaa.len, .data = pass_depth_msaa.buf}},
      };
      f.serial = serial++; f.flags = IV_FULL_FRAME; f.instance_count = 0;
      f.op_count = 9; f.ops_first_seq = next_seq; f.ops = feat_ops;
      cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
      commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
      next_seq += 9; assert(take_report(gpu, &rep) && rep.count == 0);

      // Read back the 6 remote output layers (BGRA8) via 2D composite to target16:
      const uint32_t out_lids[6] = {4000440, 4000441, 4000443, 4000445, 4000447, 4000448};
      uint8_t rem_px[6][16 * 16 * 4];
      for (int fi = 0; fi < 6; ++fi) {
        f.serial = serial++; f.flags = IV_FULL_FRAME; f.base_serial = 0;
        f.op_count = 0; f.ops_first_seq = 0; f.ops = NULL; f.instance_count = 0;
        float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
        p[14] = p[15] = 1; p[18] = 16; p[19] = 16;
        p[20] = (float)(IV_LAYER_TEX_BASE + out_lids[fi]);
        cb = [injected commandBuffer]; assert(submit(cb, target16, nil, &l) == IV_OK);
        commit_and_wait(cb); assert(iv_gpu_retire(gpu, &l) == IV_OK);
        read_synced_region(target16, rem_px[fi], 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
      }
      // Semantic pixel assertions (BGRA8 layout: [0]=B, [1]=G, [2]=R, [3]=A):
      // 1) DEPTH: center (8,8) is green (0, 255, 0, 255), NOT far red!
      const uint8_t *c_depth = rem_px[0] + (8 * 16 + 8) * 4;
      assert(c_depth[1] == 255 && c_depth[2] == 0 && c_depth[0] == 0);
      // 2) MSAA_4X: diagonal edge has intermediate anti-aliased gray pixel (0 < R < 255)!
      int msaa_mid = 0;
      for (int i = 0; i < 16 * 16; ++i) {
        uint8_t r = rem_px[1][i * 4 + 2];
        if (r > 0 && r < 255) ++msaa_mid;
      }
      assert(msaa_mid > 0);
      // 3) FLOAT16: 2.0 * 0.5 -> R >= 250 (not clamped at 1.0 -> 128!), 0.5 * 0.5 -> G ~ 64!
      const uint8_t *c_f16 = rem_px[2] + (8 * 16 + 8) * 4;
      assert(c_f16[2] >= 250 && c_f16[1] >= 55 && c_f16[1] <= 75 && c_f16[0] == 0);
      // 4) FLOAT16 | MSAA_4X: interior has HDR R >= 250 AND edge has intermediate 0 < R < 250!
      int f16m_hdr = 0, f16m_mid = 0;
      for (int i = 0; i < 16 * 16; ++i) {
        uint8_t r = rem_px[3][i * 4 + 2];
        if (r >= 250) ++f16m_hdr;
        else if (r > 0 && r < 250) ++f16m_mid;
      }
      assert(f16m_hdr > 0 && f16m_mid > 0);
      // 5) MIPMAPS: level(4.0) 1x1 mip of half-red / half-blue is purple average (~128, 0, ~128)!
      const uint8_t *c_mip = rem_px[4] + (8 * 16 + 8) * 4;
      assert(c_mip[2] >= 110 && c_mip[2] <= 145 && c_mip[1] == 0 && c_mip[0] >= 110 && c_mip[0] <= 145);
      // 6) DEPTH | MSAA_4X: near green triangle occludes far red quad on bottom-right, far red shows
      //    on top-left, and diagonal edge has 4x MSAA blended pixels (0 < R < 255 && 0 < G < 255)!
      const uint8_t *dm_red = rem_px[5] + (2 * 16 + 2) * 4;
      const uint8_t *dm_grn = rem_px[5] + (13 * 16 + 13) * 4;
      assert(dm_red[2] == 255 && dm_red[1] == 0 && dm_red[0] == 0);
      assert(dm_grn[1] == 255 && dm_grn[2] == 0 && dm_grn[0] == 0);
      int dm_blend = 0;
      for (int i = 0; i < 16 * 16; ++i) {
        uint8_t g = rem_px[5][i * 4 + 1], r = rem_px[5][i * 4 + 2];
        if (r > 0 && r < 255 && g > 0 && g < 255) ++dm_blend;
      }
      assert(dm_blend > 0);

      // Byte-for-byte parity vs standalone executor (same resources, same passes, same Metal device):
      mb_gpu3d_exec sa_ex;
      memset(&sa_ex, 0, sizeof(sa_ex));
      assert(mb_gpu3d_exec_init(&sa_ex, (const mb_gpu3d_host_api *)pion_gpu_host_api_v1(), MB_GPU3D_HOST_METAL,
                                (__bridge void *)dev, NULL, MB_GPU3D_FMT_BGRA8_UNORM, MB_LAYER_TEX));
      assert(mb_gpu3d_exec_buffer_create(&sa_ex, 2, 1, idx, sizeof(idx)));
      assert(mb_gpu3d_exec_sampler_create(&sa_ex, 1, 0, 0, 1, 1, 0));
      assert(mb_gpu3d_exec_sampler_create(&sa_ex, 2, 0, 0, 1, 5, 0));
      for (int bi = 0; bi < 10; ++bi) {
        assert(mb_gpu3d_exec_buffer_create(&sa_ex, (int32_t)buf_ops[bi].u.g3d_buffer.id,
                                           (int)buf_ops[bi].u.g3d_buffer.usage,
                                           buf_ops[bi].u.g3d_buffer.data,
                                           (int64_t)buf_ops[bi].u.g3d_buffer.total_length));
      }
      for (int pi = 1; pi < 9; ++pi) {
        assert(mb_gpu3d_exec_pipeline_create(&sa_ex, (int32_t)pipe_ops[pi].u.g3d_pipeline.id,
                                             pipe_ops[pi].u.g3d_pipeline.data,
                                             (int64_t)pipe_ops[pi].u.g3d_pipeline.length));
      }
      NSMutableDictionary<NSNumber *, id<MTLTexture>> *sa_layers = [NSMutableDictionary new];
      id<MTLCommandBuffer> sa_cb = [injected commandBuffer];
      const uint32_t sa_lids[9] = {4000440, 4000441, 4000442, 4000443, 4000444, 4000445, 4000446, 4000447, 4000448};
      for (int si = 0; si < 9; ++si) {
        uint32_t fl = feat_ops[si].u.g3d_pass.flags;
        BOOL wf16 = (fl & MB_GPU3D_TARGET_FLOAT16) != 0;
        BOOL wdep = (fl & MB_GPU3D_TARGET_DEPTH) != 0;
        int wsmp = (fl & MB_GPU3D_TARGET_MSAA_4X) ? 4 : 1;
        BOOL wmip = (fl & MB_GPU3D_TARGET_MIPMAPS) != 0;
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(wf16 ? MTLPixelFormatRGBA16Float : MTLPixelFormatBGRA8Unorm)
                                                                                      width:16 height:16 mipmapped:wmip];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#if TARGET_OS_OSX
        td.storageMode = MTLStorageModeManaged;
#else
        td.storageMode = MTLStorageModeShared;
#endif
#pragma clang diagnostic pop
        id<MTLTexture> st = [dev newTextureWithDescriptor:td];
        assert(st != nil);
        sa_layers[@(MB_LAYER_TEX + sa_lids[si])] = st;
        mb_gpu3d_host_texture hdst = {(uint32_t)sizeof(hdst), (__bridge void *)st, 16, 16,
                                      wf16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_BGRA8_UNORM,
                                      (int)st.mipmapLevelCount};
        assert(mb_gpu3d_exec_pass(&sa_ex, (int32_t)sa_lids[si], &hdst, 1,
                                  wdep ? MB_GPU3D_FMT_DEPTH32_FLOAT : MB_GPU3D_FMT_NONE,
                                  wsmp, feat_ops[si].u.g3d_pass.data,
                                  (int64_t)feat_ops[si].u.g3d_pass.length,
                                  sa_lookup_tex_cb, (__bridge void *)sa_layers, (__bridge void *)sa_cb));
        if (wmip) {
          id<MTLBlitCommandEncoder> bl = [sa_cb blitCommandEncoder];
          assert(bl != nil);
          [bl generateMipmapsForTexture:st];
          [bl endEncoding];
        }
      }
#if TARGET_OS_OSX
      {
        id<MTLBlitCommandEncoder> bl = [sa_cb blitCommandEncoder];
        assert(bl != nil);
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        for (int fi = 0; fi < 6; ++fi) {
          id<MTLTexture> st = sa_layers[@(MB_LAYER_TEX + out_lids[fi])];
          assert(st != nil);
          [bl synchronizeResource:st];
        }
#pragma clang diagnostic pop
        [bl endEncoding];
      }
#endif
      commit_and_wait(sa_cb);
      for (int fi = 0; fi < 6; ++fi) {
        id<MTLTexture> st = sa_layers[@(MB_LAYER_TEX + out_lids[fi])];
        uint8_t sa_px[16 * 16 * 4];
        read_synced_region(st, sa_px, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
        assert(memcmp(rem_px[fi], sa_px, sizeof(sa_px)) == 0);
      }
      mb_gpu3d_exec_reset(&sa_ex);
      puts("remote gpu3d target-flags parity (DEPTH, MSAA_4X, FLOAT16, FLOAT16|MSAA_4X, MIPMAPS, DEPTH|MSAA_4X): 0 differing bytes ok");
    }

    assert(iv_gpu_test_check_invariants(gpu));
    assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
    assert(iv_gpu_destroy(gpu) == IV_OK);
  }
  puts("remote gpu3d v2 (compat, fake-api tx/rollback/staging/quota/budget, real-metal ref-parity & same-pkt replace): ok");
}

static void test_configurable_live_bytes(void) {
  const uint32_t caps = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH;
  id<MTLTexture> target = texture(W, H, NULL);

  // 1) Out-of-range live_bytes rejected fail-closed with IV_INVALID (both below 128 MiB and above 1 GiB).
  {
    const uint64_t bad_vals[] = {
        256ULL,                                // MiB-vs-bytes mixup
        64ULL * 1024 * 1024,                   // 64 MiB (< 128 MiB)
        (uint64_t)IV_GPU_LIVE_BYTES - 1ULL,    // just below lower bound
        (uint64_t)IV_GPU_LIVE_BYTES_MAX + 1ULL,// just above upper bound
        2ULL * 1024 * 1024 * 1024,             // 2 GiB (> 1 GiB)
    };
    for (size_t i = 0; i < sizeof(bad_vals) / sizeof(bad_vals[0]); ++i) {
      iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V2, .capabilities = caps,
                         .backend = IV_GPU_METAL, .epoch = 600 + i,
                         .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
                         .live_bytes = bad_vals[i]};
      iv_gpu *g = NULL;
      assert(iv_gpu_create(&d, &g) == IV_INVALID && g == NULL);
    }
  }

  // 2) Legacy struct_size (omitting gpu3d_api or live_bytes, even with out-of-range garbage in live_bytes)
  //    and full struct_size with live_bytes == 0 all return IV_OK and default to 128 MiB.
  {
    const struct {
      uint32_t sz;
      uint64_t val;
    } legacy_cases[3] = {
        {(uint32_t)offsetof(iv_gpu_device, gpu3d_api), 256ULL},
        {(uint32_t)offsetof(iv_gpu_device, live_bytes), 2ULL * 1024 * 1024 * 1024},
        {(uint32_t)sizeof(iv_gpu_device), 0ULL},
    };
    for (size_t si = 0; si < 3; ++si) {
      iv_gpu_device d = {.struct_size = legacy_cases[si].sz, .abi_version = IV_WIRE_V2, .capabilities = caps,
                         .backend = IV_GPU_METAL, .epoch = 610 + si,
                         .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
                         .live_bytes = legacy_cases[si].val};
      iv_gpu *g = NULL;
      assert(iv_gpu_create(&d, &g) == IV_OK && g != NULL);
      assert(iv_gpu_bind(g, 1, 1) == IV_OK);
      // On an empty 128 MiB device: a single 6016x3384 RGBA16F op (~155 MiB, as sent by a 256 MiB
      // guest mismatch) exceeds the 128 MiB cap on its own and is rejected with IV_OP_FAIL_LAYER_BUDGET.
      iv_op single_ops[2] = {
          {.kind = IV_OP_PROGRAM,
           .u.program = {.id = 1, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(k_msl_const) - 1), .source = k_msl_const}},
          {.kind = IV_OP_SHADER_RUN,
           .u.shader_run = {.program = 1, .layer = 4000903, .width = 6016, .height = 3384,
                            .flags = IV_SHADER_FLAG_FLOAT16,
                            .uniform_count = 4, .uniforms = {0.2f, 0.4f, 0.8f, 1.0f}}},
      };
      f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V2, .capabilities = caps, .flags = FULL,
                     .epoch = 610 + si, .surface = 1, .generation = 1, .serial = 1, .atlas_generation = 1,
                     .width = W, .height = H, .logical_width = W / 2, .logical_height = H / 2, .scale = 2,
                     .op_count = 2, .ops_first_seq = 1, .ops = single_ops};
      gpu = g;
      iv_gpu_lease lease = {0};
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(g, &lease) == IV_OK);
      ParsedReport rep = {0};
      assert(take_report(g, &rep));
      assert(rep.ops_applied == 2 && rep.count == 1);
      assert(rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET && rep.layer[0] == 4000903);
      assert(!iv_gpu_test_has_layer(g, 4000903) && iv_gpu_test_total_bytes(g) == 0);
      check_invariants(g);

      // Two 6016x3384 8-bit layers (~155 MiB aggregate): 1st fits in 128 MiB, 2nd fails BUDGET.
      iv_op pair_ops[2] = {
          {.kind = IV_OP_LAYER_RENDER, .u.layer_render = {.layer = 4000901, .width = 6016, .height = 3384, .atlas_generation = 1, .scale = 2.0f}},
          {.kind = IV_OP_LAYER_RENDER, .u.layer_render = {.layer = 4000902, .width = 6016, .height = 3384, .atlas_generation = 1, .scale = 2.0f}},
      };
      f.serial = 2; f.flags = IV_FULL_FRAME; f.op_count = 2; f.ops_first_seq = 3; f.ops = pair_ops;
      cb = [injected commandBuffer];
      assert(submit(cb, target, nil, &lease) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(g, &lease) == IV_OK);
      assert(take_report(g, &rep));
      assert(rep.ops_applied == 4 && rep.count == 1);
      assert(rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET && rep.layer[0] == 4000902);
      assert(iv_gpu_test_has_layer(g, 4000901) && !iv_gpu_test_has_layer(g, 4000902));
      check_invariants(g);
      assert(iv_gpu_unbind(g, 1, 1) == IV_OK);
      assert(iv_gpu_destroy(g) == IV_OK);
      gpu = NULL;
    }
  }

  // 3) Upper bound IV_GPU_LIVE_BYTES_MAX (1 GiB) accepted.
  {
    iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V2, .capabilities = caps,
                       .backend = IV_GPU_METAL, .epoch = 620,
                       .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
                       .live_bytes = IV_GPU_LIVE_BYTES_MAX};
    iv_gpu *g = NULL;
    assert(iv_gpu_create(&d, &g) == IV_OK && g != NULL);
    assert(iv_gpu_destroy(g) == IV_OK);
  }

  // 4) Raised budget (256 MiB): real 6K (6016x3384) layers across LAYER_RENDER, MESH_DRAW,
  //    SHADER_RUN (after two 6K layers AND standalone 6K float16), G3D_PASS (6K float16), and
  //    6K intermediates all succeed; 4th 6K layer (~311 MiB > 256 MiB) fails IV_OP_FAIL_LAYER_BUDGET.
  {
    const uint32_t caps_g3d = caps | IV_CAP_GPU3D;
    iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V2, .capabilities = caps_g3d,
                       .backend = IV_GPU_METAL, .epoch = 630,
                       .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
                       .gpu3d_api = pion_gpu_host_api_v1(),
                       .live_bytes = 256ULL * 1024 * 1024};
    iv_gpu *g = NULL;
    assert(iv_gpu_create(&d, &g) == IV_OK && g != NULL);
    assert(iv_gpu_bind(g, 1, 1) == IV_OK);
    iv_test_budget_raised(g);

    float m_verts[3 * IV_MESH_VERT_FLOATS] = {0, 0, 0, 0,  6016, 0, 1, 0,  0, 3384, 0, 1};
    uint32_t m_idx[3] = {0, 1, 2};
    float m_cmd[IV_MESH_CMD_FLOATS] = {0};
    mesh_fill_cmd(m_cmd, 0, 3, 0, 0, 0, 0, 1, 1.0f, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);

    // Packet 1: SHADER_RUN -> LAYER_RENDER (~155 MiB, pins LAYER_RENDER room) -> MESH_DRAW
    //           (~233 MiB, pins MESH_DRAW room) -> 4th 6K layer (~311 MiB > 256 MiB) rejected BUDGET.
    iv_op ops[5] = {
        {.kind = IV_OP_PROGRAM,
         .u.program = {.id = 1, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(k_msl_const) - 1), .source = k_msl_const}},
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 1, .layer = 4000911, .width = 6016, .height = 3384, .flags = 0,
                          .uniform_count = 4, .uniforms = {0.2f, 0.4f, 0.8f, 1.0f}}},
        {.kind = IV_OP_LAYER_RENDER, .u.layer_render = {.layer = 4000912, .width = 6016, .height = 3384, .atlas_generation = 1, .scale = 2.0f}},
        {.kind = IV_OP_MESH_DRAW,
         .u.mesh_draw = {.layer = 4000913, .width = 6016, .height = 3384, .flags = IV_MESH_FLAG_CLEAR,
                         .vertex_count = 3, .index_count = 3, .command_count = 1,
                         .verts = m_verts, .indices = m_idx, .cmds = m_cmd}},
        {.kind = IV_OP_LAYER_RENDER, .u.layer_render = {.layer = 4000914, .width = 6016, .height = 3384, .atlas_generation = 1, .scale = 2.0f}},
    };
    f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V2, .capabilities = caps_g3d, .flags = FULL,
                   .epoch = 630, .surface = 1, .generation = 1, .serial = 1, .atlas_generation = 1,
                   .width = W, .height = H, .logical_width = W / 2, .logical_height = H / 2, .scale = 2,
                   .op_count = 5, .ops_first_seq = 1, .ops = ops};
    gpu = g;
    iv_gpu_lease lease = {0};
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(g, &lease) == IV_OK);
    ParsedReport rep = {0};
    assert(take_report(g, &rep));
    assert(rep.ops_applied == 5 && rep.count == 1);
    assert(rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET && rep.layer[0] == 4000914);
    assert(iv_gpu_test_has_layer(g, 4000911) && iv_gpu_test_has_layer(g, 4000912) &&
           iv_gpu_test_has_layer(g, 4000913) && !iv_gpu_test_has_layer(g, 4000914));
    assert(iv_gpu_test_total_bytes(g) > (size_t)IV_GPU_LIVE_BYTES);
    check_invariants(g);

    // Packet 2: drop the 3 8-bit 6K layers, then run standalone 6K float16 SHADER_RUN (~155 MiB > 128 MiB).
    iv_op drop3[3] = {
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000911}},
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000912}},
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000913}},
    };
    f.serial = 2; f.flags = IV_FULL_FRAME; f.op_count = 3; f.ops_first_seq = 6; f.ops = drop3;
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(g, &lease) == IV_OK);
    assert(take_report(g, &rep) && rep.ops_applied == 8 && rep.count == 0);
    assert(iv_gpu_test_total_bytes(g) == 0);

    iv_op f16_sh = {.kind = IV_OP_SHADER_RUN,
                    .u.shader_run = {.program = 1, .layer = 4000915, .width = 6016, .height = 3384,
                                     .flags = IV_SHADER_FLAG_FLOAT16,
                                     .uniform_count = 4, .uniforms = {0.2f, 0.4f, 0.8f, 1.0f}}};
    f.serial = 3; f.op_count = 1; f.ops_first_seq = 9; f.ops = &f16_sh;
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(g, &lease) == IV_OK);
    assert(take_report(g, &rep) && rep.ops_applied == 9 && rep.count == 0);
    assert(iv_gpu_test_has_layer(g, 4000915) && iv_gpu_test_total_bytes(g) > (size_t)IV_GPU_LIVE_BYTES);
    check_invariants(g);

    // Packet 3: drop 4000915, then run standalone 6K float16 G3D_PASS (~155 MiB > 128 MiB),
    //           pinning both the estimated and actual-allocatedSize G3D_PASS budget checks.
    iv_op drop_sh = {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000915}};
    f.serial = 4; f.op_count = 1; f.ops_first_seq = 10; f.ops = &drop_sh;
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(g, &lease) == IV_OK);
    assert(take_report(g, &rep) && rep.ops_applied == 10 && rep.count == 0);

    G3dBuf pass_6k_f16 = {0};
    g3d_b_i32(&pass_6k_f16, 1); g3d_b_f32(&pass_6k_f16, 0.1f); g3d_b_f32(&pass_6k_f16, 0.2f);
    g3d_b_f32(&pass_6k_f16, 0.3f); g3d_b_f32(&pass_6k_f16, 1.0f);
    g3d_b_i32(&pass_6k_f16, 0); g3d_b_f32(&pass_6k_f16, 1.0f);
    g3d_b_i32(&pass_6k_f16, 0); g3d_b_i32(&pass_6k_f16, 0); g3d_b_i32(&pass_6k_f16, 6016); g3d_b_i32(&pass_6k_f16, 3384);
    g3d_b_i32(&pass_6k_f16, 0);
    iv_op g3d_6k = {.kind = IV_OP_G3D_PASS,
                    .u.g3d_pass = {.layer = 4000916, .width = 6016, .height = 3384,
                                   .flags = MB_GPU3D_TARGET_FLOAT16,
                                   .length = (uint32_t)pass_6k_f16.len, .data = pass_6k_f16.buf}};
    f.serial = 5; f.op_count = 1; f.ops_first_seq = 11; f.ops = &g3d_6k;
    cb = [injected commandBuffer];
    assert(submit(cb, target, nil, &lease) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(g, &lease) == IV_OK);
    assert(take_report(g, &rep) && rep.ops_applied == 11 && rep.count == 0);
    assert(iv_gpu_test_has_layer(g, 4000916) && iv_gpu_test_total_bytes(g) > (size_t)IV_GPU_LIVE_BYTES);
    check_invariants(g);

    assert(iv_gpu_unbind(g, 1, 1) == IV_OK);
    assert(iv_gpu_destroy(g) == IV_OK);
    gpu = NULL;
  }
  puts("configurable live_bytes (legacy/0 default, range fail-closed, 6K layers+f16-shader+f16-g3d+intermediates, budget overflow): ok");
}

static iv_result submit_imports(id<MTLCommandBuffer> cb, id<MTLTexture> t, id<MTLTexture> bg,
                                const iv_gpu_import *imports, uint32_t import_count,
                                uint32_t pass_size, iv_gpu_lease *lease) {
  size_t size = 0;
  assert(iv_wire_encode(&f, scene, sizeof(scene) / sizeof(float), packet, sizeof(packet), &size) == IV_OK);
  iv_gpu_pass pass = {
      .struct_size = pass_size ? pass_size : (uint32_t)sizeof(pass),
      .backend = IV_GPU_METAL, .surface = f.surface, .slot = f.slot, .backdrop_id = f.backdrop,
      .native.metal = {(__bridge void *)cb, (__bridge void *)t, (__bridge void *)bg},
      .import_count = import_count, .imports = imports,
  };
  iv_result result = iv_gpu_encode(gpu, &pass, packet, size, lease);
  assert(cb.status == MTLCommandBufferStatusNotEnqueued);
  if (result == IV_OK) sync_managed_target(cb, t);
  return result;
}

static void test_layer_import_v2(void) {
  // IV_CAP_IMPORT without IV_CAP_SHADER must be rejected by iv_gpu_create.
  {
    iv_gpu_device bad = {
        .struct_size = sizeof(bad), .backend = IV_GPU_METAL, .abi_version = IV_WIRE_V2,
        .capabilities = IV_CAP_IMPORT, .epoch = 500,
        .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
    };
    iv_gpu *tmp = NULL;
    assert(iv_gpu_create(&bad, &tmp) == IV_UNSUPPORTED && tmp == NULL);
  }

  // Without IV_CAP_IMPORT granted, import_count > 0 returns IV_INVALID.
  {
    iv_gpu_device d0 = {
        .struct_size = sizeof(d0), .backend = IV_GPU_METAL, .abi_version = IV_WIRE_V2,
        .capabilities = IV_CAP_SHADER, .epoch = 501,
        .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
    };
    assert(iv_gpu_create(&d0, &gpu) == IV_OK);
    assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
    id<MTLTexture> tgt = texture(16, 16, NULL);
    id<MTLTexture> src = texture(16, 16, NULL);
    f = (iv_frame){
        .struct_size = sizeof(f), .abi_version = IV_WIRE_V2, .capabilities = IV_CAP_SHADER,
        .flags = FULL, .epoch = 501, .generation = 1, .serial = 1, .surface = 1, .slot = 0,
        .atlas_generation = 1, .width = 16, .height = 16, .scale = 1,
        .logical_width = 16, .logical_height = 16, .clear = {0, 0, 0, 1},
    };
    iv_gpu_import one = {.frame = 1, .texture = (__bridge void *)src};
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease l = {0};
    assert(submit_imports(cb, tgt, nil, &one, 1, 0, &l) == IV_INVALID);
    assert(iv_gpu_destroy(gpu) == IV_OK);
    gpu = NULL;
  }

  iv_gpu_device d = {
      .struct_size = sizeof(d), .backend = IV_GPU_METAL, .abi_version = IV_WIRE_V2,
      .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_MESH | IV_CAP_IMPORT, .epoch = 502,
      .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
  };
  assert(iv_gpu_create(&d, &gpu) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);

  id<MTLTexture> target16 = texture(16, 16, NULL);
  id<MTLTexture> backdrop16 = texture(16, 16, NULL);
  uint8_t pat_a[16 * 16 * 4], pat_b[16 * 16 * 4], got[16 * 16 * 4];
  for (int y = 0; y < 16; ++y) {
    for (int x = 0; x < 16; ++x) {
      int o = (y * 16 + x) * 4;
      pat_a[o + 0] = (uint8_t)(x * 16);
      pat_a[o + 1] = (uint8_t)(y * 16);
      pat_a[o + 2] = (uint8_t)((x + y) * 8);
      pat_a[o + 3] = 255;
      // Semi-transparent premultiplied alpha gradient (b, g, r <= a) to catch alpha-forcing or blending bugs.
      uint8_t a = (uint8_t)((x + y) * 8 + 15);
      pat_b[o + 0] = (uint8_t)((200 * (int)a) / 255);
      pat_b[o + 1] = (uint8_t)((x * 16 * (int)a) / 255);
      pat_b[o + 2] = (uint8_t)((y * 16 * (int)a) / 255);
      pat_b[o + 3] = a;
    }
  }
  id<MTLTexture> tex_a = texture(16, 16, pat_a);
  id<MTLTexture> tex_b = texture(16, 16, pat_b);

  uint64_t next_seq = 1, serial = 1;
  ParsedReport rep = {0};
  iv_gpu_lease l = {0};

  // (1) Known pattern -> import -> sample to target16 -> pixel-for-pixel identical.
  {
    iv_op op = {.kind = IV_OP_LAYER_IMPORT,
                .u.layer_import = {.layer = 601, .frame = 10, .width = 16, .height = 16, .flags = 0}};
    f = (iv_frame){
        .struct_size = sizeof(f), .abi_version = IV_WIRE_V2,
        .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_MESH | IV_CAP_IMPORT,
        .flags = FULL, .epoch = 502, .generation = 1, .serial = serial++, .surface = 1, .slot = 0,
        .atlas_generation = 1, .width = 16, .height = 16, .scale = 1,
        .logical_width = 16, .logical_height = 16, .clear = {0, 0, 0, 0},
        .op_count = 1, .ops_first_seq = next_seq++, .ops = &op,
    };
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 601);
    iv_gpu_import imp = {.frame = 10, .texture = (__bridge void *)tex_a};
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, &imp, 1, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(memcmp(got, pat_a, sizeof(pat_a)) == 0);
    check_invariants(gpu);
  }

  // (2) Soft failures: missing frame, size mismatch, wrong pixel format, aliases target,
  //     aliases backdrop, aliases dst. Each emits exactly one IV_OP_FAIL_LAYER_IMPORT with aux=frame
  //     and leaves layer 601 with pat_a intact (even when the failing op requests a different size!).
  {
    MTLTextureDescriptor *bad_fmt_td = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:16 height:16 mipmapped:NO];
    bad_fmt_td.storageMode = MTLStorageModePrivate;
    bad_fmt_td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> bad_fmt_tex = [dev newTextureWithDescriptor:bad_fmt_td];
    assert(bad_fmt_tex);
    id<MTLTexture> wrong_size_tex = texture(8, 8, NULL);
    void *dst_601 = iv_gpu_test_layer_texture(gpu, 601);
    assert(dst_601 != NULL);

    struct {
      uint32_t frame;
      uint32_t w, h;
      void *tex;
      BOOL pass_tex;
      BOOL with_bg;
    } soft_cases[] = {
        {99, 32, 32, NULL, NO, NO},                              // missing frame (and different size to catch early target prep)
        {11, 16, 16, (__bridge void *)wrong_size_tex, YES, NO},  // size mismatch
        {12, 16, 16, (__bridge void *)bad_fmt_tex, YES, NO},     // wrong pixel format
        {13, 16, 16, (__bridge void *)target16, YES, NO},        // aliases pass target
        {14, 16, 16, (__bridge void *)backdrop16, YES, YES},     // aliases pass backdrop
        {15, 16, 16, dst_601, YES, NO},                          // aliases dst layer
    };
    for (size_t i = 0; i < sizeof(soft_cases) / sizeof(soft_cases[0]); ++i) {
      iv_op op = {.kind = IV_OP_LAYER_IMPORT,
                  .u.layer_import = {.layer = 601, .frame = soft_cases[i].frame,
                                     .width = soft_cases[i].w, .height = soft_cases[i].h, .flags = 0}};
      f.serial = serial++;
      f.flags = IV_FULL_FRAME;
      f.backdrop = soft_cases[i].with_bg ? 77 : 0;
      f.op_count = 1;
      f.ops_first_seq = next_seq++;
      f.ops = &op;
      f.instance_count = 0;
      float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
      p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 601);
      iv_gpu_import imp = {.frame = soft_cases[i].frame, .texture = soft_cases[i].tex};
      id<MTLCommandBuffer> cb = [injected commandBuffer];
      assert(submit_imports(cb, target16, soft_cases[i].with_bg ? backdrop16 : nil,
                            soft_cases[i].pass_tex ? &imp : NULL, soft_cases[i].pass_tex ? 1 : 0, 0, &l) == IV_OK);
      commit_and_wait(cb);
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 1);
      assert(rep.reason[0] == IV_OP_FAIL_LAYER_IMPORT && rep.layer[0] == 601 &&
             rep.aux[0] == soft_cases[i].frame && rep.seq[0] == (uint32_t)(next_seq - 1));
      read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
      assert(memcmp(got, pat_a, sizeof(pat_a)) == 0);
      assert(iv_gpu_test_layer_texture(gpu, 601) == dst_601);
    }
    f.backdrop = 0;
  }

  // (3) Two frames in one pass, two ops copying each to its own layer.
  {
    iv_op ops2[2] = {
        {.kind = IV_OP_LAYER_IMPORT, .u.layer_import = {.layer = 602, .frame = 20, .width = 16, .height = 16}},
        {.kind = IV_OP_LAYER_IMPORT, .u.layer_import = {.layer = 603, .frame = 21, .width = 16, .height = 16}},
    };
    iv_gpu_import imps2[2] = {
        {.frame = 20, .texture = (__bridge void *)tex_a},
        {.frame = 21, .texture = (__bridge void *)tex_b},
    };
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 2; f.ops_first_seq = next_seq; next_seq += 2;
    f.ops = ops2; f.instance_count = 0;
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 603);
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, imps2, 2, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(memcmp(got, pat_b, sizeof(pat_b)) == 0);

    // Re-import a new frame (tex_b) into existing same-shape layer 602: must reuse the same MTLTexture object.
    void *tex_602_before = iv_gpu_test_layer_texture(gpu, 602);
    assert(tex_602_before != NULL);
    iv_op reimp = {.kind = IV_OP_LAYER_IMPORT,
                   .u.layer_import = {.layer = 602, .frame = 29, .width = 16, .height = 16}};
    iv_gpu_import imp_re = {.frame = 29, .texture = (__bridge void *)tex_b};
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 1; f.ops_first_seq = next_seq++;
    f.ops = &reimp; f.instance_count = 0;
    p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 602);
    cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, &imp_re, 1, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
    assert(iv_gpu_test_layer_texture(gpu, 602) == tex_602_before);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(memcmp(got, pat_b, sizeof(pat_b)) == 0);

    // Restore layer 602 back to pat_a for (4)'s MESH_DRAW verification.
    iv_op restore602 = {.kind = IV_OP_LAYER_IMPORT,
                        .u.layer_import = {.layer = 602, .frame = 30, .width = 16, .height = 16}};
    iv_gpu_import imp_r602 = {.frame = 30, .texture = (__bridge void *)tex_a};
    f.serial = serial++; f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &restore602; f.instance_count = 0;
    cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, &imp_r602, 1, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
    assert(iv_gpu_test_layer_texture(gpu, 602) == tex_602_before);
  }

  // (4) SHADER_RUN samples imported layer 603, MESH_DRAW uses imported layer 602, and mipmap flag + lod 2.0 content.
  {
    uint8_t solid_px[16 * 16 * 4];
    for (int i = 0; i < 16 * 16; ++i) {
      solid_px[i * 4 + 0] = 40;
      solid_px[i * 4 + 1] = 120;
      solid_px[i * 4 + 2] = 200;
      solid_px[i * 4 + 3] = 255;
    }
    id<MTLTexture> tex_solid = texture(16, 16, solid_px);
    const char *sh_src = "float4 invar_frag(float2 uv) { return invar_tex0(uv); }";
    const float verts[4 * 4] = {0, 0, 0, 0, 16, 0, 1, 0, 16, 16, 1, 1, 0, 16, 0, 1};
    const uint32_t indices[6] = {0, 1, 2, 0, 2, 3};
    float cmd[24];
    mesh_fill_cmd(cmd, 0, 6, 0, MB_LAYER_TEX + 602, 0, 0, 0, 1.0f, 0,0,0,0, 0,0,0,0, 1,1,1);
    iv_op chain[6] = {
        {.kind = IV_OP_PROGRAM,
         .u.program = {.id = 610, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)strlen(sh_src), .source = sh_src}},
        {.kind = IV_OP_PROGRAM,
         .u.program = {.id = 611, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(k_msl_lod) - 1), .source = k_msl_lod}},
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 610, .layer = 604, .width = 16, .height = 16,
                          .inputs = {MB_LAYER_TEX + 603, 0, 0, 0}}},
        {.kind = IV_OP_MESH_DRAW,
         .u.mesh_draw = {.layer = 605, .width = 16, .height = 16, .flags = IV_MESH_FLAG_CLEAR,
                         .vertex_count = 4, .index_count = 6, .command_count = 1,
                         .verts = verts, .indices = indices, .cmds = cmd}},
        {.kind = IV_OP_LAYER_IMPORT,
         .u.layer_import = {.layer = 606, .frame = 22, .width = 16, .height = 16, .flags = IV_IMPORT_FLAG_MIPMAPS}},
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 611, .layer = 609, .width = 16, .height = 16,
                          .inputs = {MB_LAYER_TEX + 606, 0, 0, 0}}},
    };
    iv_gpu_import imp = {.frame = 22, .texture = (__bridge void *)tex_solid};
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 6; f.ops_first_seq = next_seq; next_seq += 6;
    f.ops = chain; f.instance_count = 0;
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 604);
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, &imp, 1, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(memcmp(got, pat_b, sizeof(pat_b)) == 0);
    uint32_t is_bgra8 = 0, mip_levels = 0;
    assert(iv_gpu_test_layer_info(gpu, 606, &is_bgra8, &mip_levels) && is_bgra8 == 1 && mip_levels > 1);

    // Verify lod 2.0 sampled from mipmapped layer 606 (into layer 609) matches solid_px.
    f.serial = serial++; f.op_count = 0; f.ops_first_seq = 0; f.ops = NULL; f.instance_count = 0;
    p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 609);
    cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, NULL, 0, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(memcmp(got, solid_px, sizeof(solid_px)) == 0);

    // Verify MESH_DRAW layer 605 also matches pat_a.
    f.serial = serial++; f.op_count = 0; f.ops_first_seq = 0; f.ops = NULL; f.instance_count = 0;
    p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 605);
    cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, NULL, 0, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(memcmp(got, pat_a, sizeof(pat_a)) == 0);
  }

  // (5) Over budget -> hard failure IV_OP_FAIL_LAYER_BUDGET and existing target removed.
  {
    assert(iv_gpu_test_has_layer(gpu, 606));
    id<MTLTexture> tex32 = texture(32, 32, NULL);
    size_t saved_budget = iv_gpu_test_set_live_bytes(gpu, 1024);
    iv_op op = {.kind = IV_OP_LAYER_IMPORT,
                .u.layer_import = {.layer = 606, .frame = 23, .width = 32, .height = 32}};
    iv_gpu_import imp = {.frame = 23, .texture = (__bridge void *)tex32};
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &op;
    f.instance_count = 0;
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, &imp, 1, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    iv_gpu_test_set_live_bytes(gpu, saved_budget);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 1);
    assert(rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET && rep.layer[0] == 606 && rep.aux[0] == 0);
    assert(!iv_gpu_test_has_layer(gpu, 606));
    check_invariants(gpu);
  }

  // (6) Uncommitted command buffer rollback -> layer table & ops_applied restored; resend executes and succeeds.
  {
    uint64_t before_ops = iv_gpu_test_ops_applied(gpu);
    iv_op op = {.kind = IV_OP_LAYER_IMPORT,
                .u.layer_import = {.layer = 607, .frame = 24, .width = 16, .height = 16}};
    iv_gpu_import imp = {.frame = 24, .texture = (__bridge void *)tex_b};
    f.serial = serial++; f.flags = FULL; f.op_count = 1; f.ops_first_seq = next_seq; f.ops = &op;
    f.instance_count = 0;
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, &imp, 1, 0, &l) == IV_OK);
    // Retire WITHOUT committing: must roll back.
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(iv_gpu_test_ops_applied(gpu) == before_ops);
    assert(!iv_gpu_test_has_layer(gpu, 607));

    // Resend same seq and commit: succeeds.
    f.serial = serial++; f.flags = FULL; f.op_count = 1; f.ops_first_seq = next_seq++; f.ops = &op;
    f.instance_count = 0;
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 607);
    cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, &imp, 1, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
    assert(iv_gpu_test_has_layer(gpu, 607));
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(memcmp(got, pat_b, sizeof(pat_b)) == 0);
  }

  // (7) Already-applied op resent with empty imports -> no failure, target unchanged.
  {
    uint64_t applied_seq = next_seq - 1;
    iv_op op = {.kind = IV_OP_LAYER_IMPORT,
                .u.layer_import = {.layer = 607, .frame = 24, .width = 16, .height = 16}};
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 1; f.ops_first_seq = applied_seq; f.ops = &op;
    f.instance_count = 0;
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 607);
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, NULL, 0, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == applied_seq && rep.count == 0);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(memcmp(got, pat_b, sizeof(pat_b)) == 0);
  }

  // (8) Already-applied A + new B in same packet; A's lent texture aliases pass target -> B still succeeds!
  {
    uint64_t seq_a = next_seq - 1;
    iv_op ab[2] = {
        {.kind = IV_OP_LAYER_IMPORT, .u.layer_import = {.layer = 607, .frame = 24, .width = 16, .height = 16}},
        {.kind = IV_OP_LAYER_IMPORT, .u.layer_import = {.layer = 608, .frame = 25, .width = 16, .height = 16}},
    };
    iv_gpu_import imps_ab[2] = {
        {.frame = 24, .texture = (__bridge void *)target16},  // aliases pass target, but A is already applied!
        {.frame = 25, .texture = (__bridge void *)tex_a},
    };
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 2; f.ops_first_seq = seq_a; next_seq++;
    f.ops = ab; f.instance_count = 0;
    float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
    p[14] = p[15] = 1; p[18] = 16; p[19] = 16; p[20] = (float)(MB_LAYER_TEX + 608);
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, imps_ab, 2, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
    read_synced_region(target16, got, 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
    assert(memcmp(got, pat_a, sizeof(pat_a)) == 0);
  }

  // (9) Five structural import-list errors -> whole pass IV_INVALID (no-cap was tested above).
  {
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 0; f.ops_first_seq = 0; f.ops = NULL; f.instance_count = 0;
    iv_gpu_import too_many[IV_MAX_IMPORTS + 1];
    for (int i = 0; i <= IV_MAX_IMPORTS; ++i)
      too_many[i] = (iv_gpu_import){.frame = (uint32_t)(100 + i), .texture = (__bridge void *)tex_a};
    iv_gpu_import zero_frame = {.frame = 0, .texture = (__bridge void *)tex_a};
    iv_gpu_import null_tex = {.frame = 50, .texture = NULL};
    iv_gpu_import dup_frames[2] = {
        {.frame = 51, .texture = (__bridge void *)tex_a},
        {.frame = 51, .texture = (__bridge void *)tex_b},
    };
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, too_many, IV_MAX_IMPORTS + 1, 0, &l) == IV_INVALID);
    assert(submit_imports(cb, target16, nil, NULL, 1, 0, &l) == IV_INVALID);
    assert(submit_imports(cb, target16, nil, &zero_frame, 1, 0, &l) == IV_INVALID);
    assert(submit_imports(cb, target16, nil, &null_tex, 1, 0, &l) == IV_INVALID);
    assert(submit_imports(cb, target16, nil, dup_frames, 2, 0, &l) == IV_INVALID);

    // Boundary positive case: exactly IV_MAX_IMPORTS distinct entries with no ops referencing them -> IV_OK.
    assert(submit_imports(cb, target16, nil, too_many, IV_MAX_IMPORTS, 0, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);

    // Stale/bogus gpu handle with an import list must return IV_STALE (find_surface before reading gpu->capabilities).
    static uint8_t bogus_gpu[64];
    cb = [injected commandBuffer];
    size_t bogus_n = 0;
    assert(iv_wire_encode(&f, NULL, 0, packet, sizeof(packet), &bogus_n) == IV_OK);
    iv_gpu_pass bp = {
        .struct_size = sizeof(bp), .backend = IV_GPU_METAL, .surface = 1, .slot = 0,
        .native.metal = {(__bridge void *)cb, (__bridge void *)target16, NULL},
        .import_count = 1, .imports = too_many,
    };
    assert(iv_gpu_encode((iv_gpu *)bogus_gpu, &bp, packet, bogus_n, &l) == IV_STALE);
  }

  // (10) struct_size three tiers: < old -> IV_INVALID; old / between old and new -> ignored imports; new -> read.
  {
    uint32_t old_sz = (uint32_t)offsetof(iv_gpu_pass, import_count);
    uint32_t mid_sz = old_sz + (uint32_t)sizeof(uint32_t);
    assert(mid_sz < sizeof(iv_gpu_pass));
    iv_gpu_import bad_imp = {.frame = 0, .texture = NULL};
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    assert(submit_imports(cb, target16, nil, NULL, 0, old_sz - 1, &l) == IV_INVALID);

    // Old size ignores import_count/imports (even if fields contain invalid values).
    f.serial = serial++; f.flags = IV_FULL_FRAME; f.op_count = 0; f.ops_first_seq = 0; f.ops = NULL; f.instance_count = 0;
    assert(submit_imports(cb, target16, nil, &bad_imp, 1, old_sz, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);

    // Between old and new size also treats as no imports.
    cb = [injected commandBuffer];
    f.serial = serial++;
    assert(submit_imports(cb, target16, nil, &bad_imp, 1, mid_sz, &l) == IV_OK);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
  }

  assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
  assert(iv_gpu_destroy(gpu) == IV_OK);
  gpu = NULL;
  puts("remote layer_import_v2 (pixels, soft fails, multi, shader/mesh/mips, budget, rollback, replay, struct_size): ok");
}

static void test_non_msl_program_rejected_v2(void) {
  iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V2,
                     .capabilities = IV_CAP_BACKDROP | IV_CAP_SHADER,
                     .backend = IV_GPU_METAL, .epoch = 109,
                     .native.metal = {(__bridge void *)dev, (__bridge void *)injected}};
  assert(iv_gpu_create(&d, &gpu) == IV_OK);
  assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
  check_invariants(gpu);

  id<MTLTexture> target = texture(W, H, NULL);
  uint64_t next_seq = 1;
  uint64_t serial = 1;
  ParsedReport rep = {0};

  // 1) Install MSL program 500 and run it: succeeds cleanly.
  iv_op ops1[2] = {
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 500, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(k_msl_const) - 1), .source = k_msl_const}},
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 500, .layer = 10, .width = 16, .height = 16,
                        .uniform_count = 4, .uniforms = {1.0f, 0.0f, 0.0f, 1.0f}}},
  };
  f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V2,
                 .capabilities = IV_CAP_SHADER, .flags = FULL,
                 .epoch = 109, .surface = 1, .generation = 1, .serial = serial++, .atlas_generation = 1,
                 .width = W, .height = H, .logical_width = W / 2, .logical_height = H / 2, .scale = 2,
                 .clear = {0, 0, 0, 1}, .op_count = 2, .ops_first_seq = next_seq, .ops = ops1};
  next_seq += 2;
  draw("non-msl-step1-msl", target);
  assert(take_report(gpu, &rep) && rep.ops_applied == 2 && rep.count == 0);
  assert(iv_gpu_test_has_program(gpu, 500));
  assert(iv_gpu_test_has_layer(gpu, 10));

  // 2) Same id 500, identical source bytes, but lang = HLSL, followed in the same packet by
  //    IV_MAX_COMPILE_PER_PACKET new-id valid MSL programs (501..504) and their SHADER_RUN ops (layers 11..14).
  //    Old program 500 must be removed (not deduplicated), IV_OP_FAIL_COMPILE recorded for 500,
  //    no compile quota consumed by the rejected HLSL op, and all 4 new MSL programs + layers must execute.
  uint64_t hlsl_seq = next_seq;
  iv_op ops2[1 + 2 * IV_MAX_COMPILE_PER_PACKET];
  uint32_t n2 = 0;
  ops2[n2++] = (iv_op){.kind = IV_OP_PROGRAM,
                       .u.program = {.id = 500, .lang = IV_SHADER_LANG_HLSL,
                                     .length = (uint32_t)(sizeof(k_msl_const) - 1), .source = k_msl_const}};
  for (uint32_t k = 0; k < IV_MAX_COMPILE_PER_PACKET; ++k) {
    ops2[n2++] = (iv_op){.kind = IV_OP_PROGRAM,
                         .u.program = {.id = 501U + k, .lang = IV_SHADER_LANG_MSL,
                                       .length = (uint32_t)(sizeof(k_msl_const) - 1), .source = k_msl_const}};
    ops2[n2++] = (iv_op){.kind = IV_OP_SHADER_RUN,
                         .u.shader_run = {.program = 501U + k, .layer = 11U + k, .width = 16, .height = 16,
                                          .uniform_count = 4, .uniforms = {0.0f, 1.0f, 0.0f, 1.0f}}};
  }
  f.serial = serial++;
  f.flags = IV_FULL_FRAME;
  f.op_count = n2;
  f.ops_first_seq = next_seq;
  f.ops = ops2;
  next_seq += n2;
  draw("non-msl-step2-hlsl-and-next-op", target);
  assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 1);
  assert(rep.reason[0] == IV_OP_FAIL_COMPILE && rep.seq[0] == (uint32_t)hlsl_seq &&
         rep.layer[0] == 0 && rep.aux[0] == 500);
  assert(!iv_gpu_test_has_program(gpu, 500));
  for (uint32_t k = 0; k < IV_MAX_COMPILE_PER_PACKET; ++k) {
    assert(iv_gpu_test_has_program(gpu, 501U + k));
    assert(iv_gpu_test_has_layer(gpu, 11U + k));
  }

  // 3) Running program 500 now fails with IV_OP_FAIL_PROGRAM_MISSING, same as an absent program.
  uint64_t run_missing_seq = next_seq;
  iv_op ops3[1] = {
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 500, .layer = 20, .width = 16, .height = 16}},
  };
  f.serial = serial++;
  f.op_count = 1;
  f.ops_first_seq = next_seq++;
  f.ops = ops3;
  draw("non-msl-step3-missing", target);
  assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 1);
  assert(rep.reason[0] == IV_OP_FAIL_PROGRAM_MISSING && rep.seq[0] == (uint32_t)run_missing_seq &&
         rep.layer[0] == 20 && rep.aux[0] == 500);

  // 4) Subsequent MSL-only frame continues to run normally with zero failures.
  iv_op ops4[1] = {
      {.kind = IV_OP_SHADER_RUN,
       .u.shader_run = {.program = 501, .layer = 21, .width = 16, .height = 16,
                        .uniform_count = 4, .uniforms = {0.0f, 1.0f, 0.0f, 1.0f}}},
  };
  f.serial = serial++;
  f.op_count = 1;
  f.ops_first_seq = next_seq++;
  f.ops = ops4;
  draw("non-msl-step4-msl-ok", target);
  assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 0);
  assert(iv_gpu_test_has_layer(gpu, 21));
  check_invariants(gpu);

  assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
  assert(iv_gpu_destroy(gpu) == IV_OK);
  gpu = NULL;
  puts("remote non-msl program rejection: ok");
}

// ---- IV_OP_G3D_PIPELINE_LATE ----
//
// The fake bridge with pipeline jobs: each waits in its `run`, on the thread the service gave it, until it is let go (or
// dropped: the bridge's own stops then too). So what is asserted while one waits holds however long a compile takes.
enum { LATE_JOBS = 1024 };
typedef struct {
  dispatch_semaphore_t go;
  uint8_t tag;     // as fake_g3d.pipe_tag: the last field but none of the descriptor
  int rc;          // what `finish` answers with, if < 0
  int dropped, finished;
} late_job;
static late_job late_jobs[LATE_JOBS];
static int late_n, late_new_rc, late_next_rc;
static atomic_int late_ended, late_wakes;
static dispatch_semaphore_t late_ran, late_woken;
static pthread_t late_caller;

static int64_t late_job_new(int64_t d, const void *p, int64_t l, char **e) {
  (void)d; (void)e;
  assert(pthread_equal(pthread_self(), late_caller));
  if (late_new_rc < 0) return late_new_rc;
  assert(late_n < LATE_JOBS && l >= 12);
  // (a batch of one: a count and a length before it)
  int32_t n = 0, len = 0;
  memcpy(&n, p, 4);
  memcpy(&len, (const uint8_t *)p + 4, 4);
  assert(n == 1 && len == l - 8);
  late_jobs[late_n] = (late_job){.go = dispatch_semaphore_create(0), .tag = ((const uint8_t *)p)[l - 4], .rc = late_next_rc};
  return ++late_n;
}
static int late_job_run(int64_t j) {
  assert(!pthread_equal(pthread_self(), late_caller));  // never on the thread that encodes
  dispatch_semaphore_wait(late_jobs[j - 1].go, DISPATCH_TIME_FOREVER);
  dispatch_semaphore_signal(late_ran);
  atomic_fetch_add(&late_ended, 1);
  return 0;
}
static int late_job_finish(int64_t d, int64_t j, int64_t *out, int64_t cap, int32_t *failed_index, char **e) {
  (void)d; (void)e;
  assert(pthread_equal(pthread_self(), late_caller));
  late_job *job = &late_jobs[j - 1];
  assert(cap == 1 && !job->dropped && !job->finished);
  job->finished = 1;
  if (job->rc < 0) {
    *failed_index = 0;
    return job->rc;
  }
  out[0] = fake_alloc_h(3);
  fake_g3d.pipe_tag[out[0]] = job->tag;
  return 1;
}
static void late_job_drop(int64_t j) {
  late_job *job = &late_jobs[j - 1];
  assert(!job->dropped);
  if (!job->finished) dispatch_semaphore_signal(job->go);
  job->dropped = 1;
}
static int late_pipes_new(int64_t d, const void *p, int64_t l, int64_t *out, int64_t cap, int32_t *failed_index, char **e) {
  (void)d; (void)p; (void)l; (void)out; (void)cap; (void)failed_index; (void)e;
  assert(0 && "compiled by the thread that encodes");
  return -1;
}
static mb_gpu3d_host_api late_api(void) {
  mb_gpu3d_host_api api = fake_g3d_api;
  api.pipelines_new = late_pipes_new;
  api.pipeline_job_new = late_job_new;
  api.pipeline_job_run = late_job_run;
  api.pipeline_job_finish = late_job_finish;
  api.pipeline_job_drop = late_job_drop;
  return api;
}

static void late_wake(void *ctx) {
  atomic_fetch_add((atomic_int *)ctx, 1);
  dispatch_semaphore_signal(late_woken);
}
// Lets job `j` (from 1) end and waits for the embedder to be told.
static void late_let_go(int j) {
  dispatch_semaphore_signal(late_jobs[j - 1].go);
  dispatch_semaphore_wait(late_woken, DISPATCH_TIME_FOREVER);
}

static const uint32_t late_mask = IV_CAP_BACKDROP | IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_MESH | IV_CAP_GPU3D;
static id<MTLTexture> late_target;
static uint64_t late_seq;
static uint8_t late_blank[16];

static iv_gpu_device late_device(uint64_t epoch, const mb_gpu3d_host_api *api) {
  return (iv_gpu_device){.struct_size = sizeof(iv_gpu_device), .abi_version = IV_WIRE_V2, .capabilities = late_mask,
                         .backend = IV_GPU_METAL, .epoch = epoch,
                         .native.metal = {(__bridge void *)dev, (__bridge void *)injected},
                         .gpu3d_api = api, .wake = late_wake, .wake_ctx = &late_wakes};
}
static void late_begin(const iv_gpu_device *d) {
  fake_g3d_reset();
  late_n = late_new_rc = late_next_rc = 0;
  atomic_store(&late_ended, 0);
  atomic_store(&late_wakes, 0);
  if (!late_ran) late_ran = dispatch_semaphore_create(0), late_woken = dispatch_semaphore_create(0);
  while (dispatch_semaphore_wait(late_ran, DISPATCH_TIME_NOW) == 0) {}
  while (dispatch_semaphore_wait(late_woken, DISPATCH_TIME_NOW) == 0) {}
  late_caller = pthread_self();
  late_target = texture(16, 16, NULL);
  late_seq = 1;
  assert(iv_gpu_create(d, &gpu) == IV_OK && iv_gpu_bind(gpu, 1, 1) == IV_OK);
  f = (iv_frame){.struct_size = sizeof(f), .abi_version = IV_WIRE_V2, .capabilities = late_mask,
                 .flags = IV_FULL_FRAME | IV_FULL_RESOURCES, .epoch = d->epoch, .generation = 1, .surface = 1,
                 .atlas_generation = 1, .width = 16, .height = 16, .logical_width = 16, .logical_height = 16, .scale = 1,
                 .clear = {0, 0, 0, 1}, .update_count = 1,
                 .updates = {{IV_ATLAS_MASK, IV_R8, {0, 0, 4, 4}, sizeof(late_blank), late_blank}}};
}
// A frame with `n` ops, the first of them op `first`: encoded, not committed.
static id<MTLCommandBuffer> late_encode(const iv_op *ops, uint32_t n, uint64_t first, iv_gpu_lease *l) {
  ++f.serial;
  f.flags = IV_FULL_FRAME | IV_FULL_RESOURCES;
  f.op_count = n;
  f.ops_first_seq = n ? first : 0;
  f.ops = n ? ops : NULL;
  id<MTLCommandBuffer> cb = [injected commandBuffer];
  assert(submit(cb, late_target, nil, l) == IV_OK);
  return cb;
}
// A whole frame with the next `n` ops.
static void late_frame(const iv_op *ops, uint32_t n) {
  iv_gpu_lease l;
  id<MTLCommandBuffer> cb = late_encode(ops, n, late_seq, &l);
  late_seq += n;
  commit_and_wait(cb);
  assert(iv_gpu_retire(gpu, &l) == IV_OK);
}
// Every job the service was given has run, also the dropped ones (each has its `run`, however late).
static void late_all_ran(void) {
  while (atomic_load(&late_ended) < late_n) usleep(200);
}
static void late_end(void) {
  int wakes = atomic_load(&late_wakes);
  assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK && iv_gpu_destroy(gpu) == IV_OK);
  gpu = NULL;
  for (int k = 1; k <= 5; ++k) assert(fake_live_count(k) == 0);
  for (int j = 0; j < late_n; ++j) assert(late_jobs[j].finished || late_jobs[j].dropped);
  // Those that were still compiling end after the service did, and nobody is told.
  late_all_ran();
  assert(atomic_load(&late_wakes) == wakes);
}

static G3dBuf late_descs[8];  // the same but for the tag
static iv_op late_op(uint32_t kind, uint32_t id, int tag) {
  late_descs[tag] = g3d_make_color_pipeline();
  late_descs[tag].buf[late_descs[tag].len - 4] = (uint8_t)tag;
  return (iv_op){.kind = kind, .u.g3d_pipeline = {.id = id, .length = (uint32_t)late_descs[tag].len, .data = late_descs[tag].buf}};
}
static iv_op late_drop(uint32_t id) { return (iv_op){.kind = IV_OP_G3D_PIPELINE_DROP, .u.g3d_pipeline_drop = {.id = id}}; }
static const uint8_t late_vertices[16] = {1, 2, 3, 4};
static const iv_op late_buffer = {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .total_length = 16, .length = 16,
                                                                             .data = late_vertices}};
// Draws with pipeline `id`: the tag of what it was drawn with.
static int late_draws_with(uint32_t id) {
  G3dBuf b = g3d_make_pass(1, 0, 0, 0, 1, (int)id, 1, 0, 3, 0, 0, 0);
  iv_op op = {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 10, .width = 16, .height = 16, .length = (uint32_t)b.len, .data = b.buf}};
  int calls = fake_g3d.pass_calls;
  late_frame(&op, 1);
  return fake_g3d.pass_calls == calls + 1 ? fake_g3d.last_pass_pipe_tag : -1;
}
static uint64_t late_fails;
// The next report: exactly one record, of pipeline `id` as op `seq` defined it.
static void late_expect(uint32_t reason, uint64_t seq, uint32_t id) {
  ParsedReport rep;
  assert(take_report(gpu, &rep) && rep.count == 1);
  assert(rep.reason[0] == reason && rep.seq[0] == (uint32_t)seq && rep.layer[0] == IV_G3D_OBJ_PIPELINE && rep.aux[0] == id);
  assert(rep.fail_total == ++late_fails);
}
// The next report, if there is one, has no record; 0 if there is none.
static int late_expect_none(void) {
  ParsedReport rep;
  if (!take_report(gpu, &rep)) return 0;
  if (rep.count || rep.fail_total != late_fails || rep.ops_applied != late_seq - 1U)
    fprintf(stderr, "report: %u records (%u of %u by op %u), %llu in all, op %llu of %llu\n", rep.count, rep.reason[0], rep.aux[0], rep.seq[0],
            rep.fail_total, rep.ops_applied, late_seq - 1U);
  assert(rep.count == 0 && rep.fail_total == late_fails && rep.ops_applied == late_seq - 1U);
  return 1;
}

static dispatch_semaphore_t late_in_wake, late_wake_go;
static iv_result late_wake_got[6];
static size_t late_wake_report;
static int late_wake_settling;
// What an embedder must not do.
static void late_wake_calls_back(void *ctx) {
  static uint8_t bytes[IV_REPORT_MAX];
  iv_gpu_device d = late_device(999, NULL);
  iv_gpu *other = NULL;
  iv_gpu_lease l = {0};
  iv_gpu_pass pass = {.struct_size = sizeof(pass), .backend = IV_GPU_METAL, .surface = 1};
  late_wake_got[0] = iv_gpu_create(&d, &other);
  late_wake_got[1] = iv_gpu_bind(gpu, 2, 1);
  late_wake_got[2] = iv_gpu_unbind(gpu, 1, 1);
  late_wake_got[3] = iv_gpu_encode(gpu, &pass, bytes, sizeof(bytes), &l);
  late_wake_got[4] = iv_gpu_retire(gpu, &l);
  late_wake_got[5] = iv_gpu_destroy(gpu);
  late_wake_report = iv_gpu_take_report(gpu, bytes, sizeof(bytes));
  late_wake_settling = iv_gpu_settling(gpu, 1);
  late_wake(ctx);
}
static void late_wake_waits(void *ctx) {
  dispatch_semaphore_signal(late_in_wake);
  dispatch_semaphore_wait(late_wake_go, DISPATCH_TIME_FOREVER);
  late_wake(ctx);
}
// Holds the thread that encodes, within iv_gpu_encode, until the embedder is told.
static int64_t late_buf_new_waits(int64_t d, int u, const void *p, int64_t l, char **e) {
  late_let_go(late_n);
  return fake_buf_new(d, u, p, l, e);
}

static void test_gpu3d_late(void) {
  const uint32_t READY = IV_OP_G3D_PIPELINE_READY, CONTENT = IV_OP_FAIL_G3D_OBJECT_CONTENT,
                 INTERNAL = IV_OP_FAIL_G3D_OBJECT_INTERNAL, LATE = IV_OP_G3D_PIPELINE_LATE;
  mb_gpu3d_host_api api = late_api();
  iv_gpu_device d = late_device(201, &api);
  iv_gpu_lease l;
  id<MTLCommandBuffer> cb;

  // 1. While none has compiled, frames go on, with whatever else is asked for: more pipelines in one packet than are
  //    compiled there at once, buffers, drops, a pass with another pipeline. Then each is told of once it is there.
  {
    late_begin(&d);
    late_fails = 0;
    assert(iv_gpu_gpu3d_caps(gpu) & IV_G3D_CAP_LATE_PIPELINES);
    iv_gpu_test_reset_quota_stops();
    iv_op ops[7] = {late_op(IV_OP_G3D_PIPELINE, 9, 7), late_buffer, late_op(LATE, 1, 1), late_op(LATE, 2, 2),
                    late_op(LATE, 3, 3), late_op(LATE, 4, 4), late_op(LATE, 5, 5)};
    late_frame(ops, 7);
    assert(late_expect_none() && iv_gpu_test_quota_stops() == 0 && late_n == 5);
    for (int i = 0; i < 20; ++i) {
      late_frame(i % 2 ? &late_buffer : NULL, i % 2 ? 1 : 0);
      (void)late_expect_none();
    }
    assert(late_draws_with(9) == 7 && late_expect_none());
    assert(late_draws_with(1) == -1);  // (a guest never sends that)
    ParsedReport rep;
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_LAYER_CONTENT);
    late_fails = rep.fail_total;
    iv_op drop = late_drop(3);
    late_frame(&drop, 1);
    assert(late_expect_none() && late_jobs[2].dropped);

    late_let_go(2);  // no frame is needed to hear of it
    late_expect(READY, 4, 2);
    assert(late_draws_with(2) == 2 && late_expect_none());
    late_jobs[0].rc = -5;
    late_let_go(1);
    late_expect(CONTENT, 3, 1);
    late_jobs[3].rc = -7;
    late_let_go(4);
    late_expect(INTERNAL, 6, 4);
    assert(!late_expect_none());
    assert(fake_live_count(3) == 2 && fake_g3d.pipe_news == 1);
    late_end();  // 5 is still compiling
  }

  // 2. Defined again. The same: not compiled again, and it is the last op's. Another: only that is told of. The same id
  //    by the other op: whichever came last is what is drawn with.
  {
    late_begin(&d);
    late_fails = 0;
    iv_op ops[2] = {late_buffer, late_op(LATE, 1, 1)};
    late_frame(ops, 2);
    late_frame(&ops[1], 1);
    assert(late_n == 1 && late_expect_none());
    late_let_go(1);
    late_expect(READY, 3, 1);
    late_frame(&ops[1], 1);  // there already
    late_expect(READY, 4, 1);
    assert(late_n == 1 && late_draws_with(1) == 1 && late_expect_none());

    iv_op two = late_op(LATE, 1, 2), three = late_op(LATE, 1, 3);
    late_frame(&two, 1);
    assert(fake_live_count(3) == 0 && late_expect_none());  // (what it was is gone at once)
    late_frame(&three, 1);
    assert(late_n == 3 && late_jobs[1].dropped);
    late_let_go(3);
    late_expect(READY, late_seq - 1U, 1);
    assert(late_draws_with(1) == 3 && late_expect_none());

    late_frame(&two, 1);
    iv_op now = late_op(IV_OP_G3D_PIPELINE, 1, 4);
    late_frame(&now, 1);
    assert(late_jobs[3].dropped && late_expect_none());
    assert(late_draws_with(1) == 4 && late_expect_none() && fake_live_count(3) == 1);
    late_end();
  }

  // 3. A frame given up on before it was committed: its ops come again with the same numbers. Nothing compiles twice, and
  //    nothing is said of an op before the guest is told it was applied.
  {
    late_begin(&d);
    late_fails = 0;
    iv_op ops[3] = {late_op(LATE, 1, 1), late_op(LATE, 2, 2), late_buffer};
    late_frame(ops, 1);
    assert(late_expect_none());
    iv_op next[3] = {late_drop(1), ops[1], ops[2]};
    cb = late_encode(next, 3, late_seq, &l);
    late_let_go(2);
    assert(!late_expect_none());
    assert(iv_gpu_retire(gpu, &l) == IV_OK);  // given up on
    assert(!late_expect_none());
    late_frame(next, 3);
    late_expect(READY, 3, 2);
    assert(late_n == 2 && late_draws_with(2) == 2 && late_expect_none());

    // One done while a frame waits for its commit is told of after it, with the frame before it given up on or not.
    iv_op three = late_op(LATE, 3, 3), four = late_op(LATE, 4, 4), reset = {.kind = IV_OP_G3D_RESET};
    late_frame(&three, 1);
    assert(late_expect_none());
    cb = late_encode(NULL, 0, 0, &l);
    late_let_go(3);
    assert(!late_expect_none());
    commit_and_wait(cb);
    late_expect(READY, late_seq - 1U, 3);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);

    // A reset, given up on and come again: what compiled is gone, and what the packet defines after it compiles once.
    iv_op again[2] = {reset, four};
    int live = fake_live_count(3);
    cb = late_encode(again, 2, late_seq, &l);
    assert(iv_gpu_retire(gpu, &l) == IV_OK && fake_live_count(3) == live);
    late_frame(again, 2);
    assert(late_expect_none() && fake_live_count(3) == 0 && late_n == 5 && late_jobs[3].dropped);
    late_let_go(5);
    late_expect(READY, late_seq - 1U, 4);

    // The GPU fails after the commit: the frame is gone, the pipelines are not.
    iv_op five = late_op(LATE, 5, 5);
    cb = late_encode(&five, 1, late_seq++, &l);
    commit_and_wait(cb);
    iv_gpu_test_force_next_retire_error();
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    ParsedReport rep;
    assert(take_report(gpu, &rep) && rep.content_lost == 1 && rep.count == 0);
    late_let_go(6);
    late_expect(READY, late_seq - 1U, 5);
    late_frame(&late_buffer, 1);
    assert(late_draws_with(5) == 5);
    late_end();
  }

  // 4. Refused before it compiles, by the bridge or for want of room: said in the report that acknowledges it.
  {
    late_begin(&d);
    late_fails = 0;
    iv_op one = late_op(LATE, 1, 1);
    late_new_rc = -4;
    late_frame(&one, 1);
    late_expect(CONTENT, 1, 1);
    late_new_rc = -1;
    late_frame(&one, 1);
    late_expect(INTERNAL, 2, 1);
    late_new_rc = 0;
    static iv_op many[IV_MAX_G3D_PIPELINES];
    iv_op sync = late_op(IV_OP_G3D_PIPELINE, 1000, 6);
    late_frame(&sync, 1);
    for (int i = 0; i < IV_MAX_G3D_PIPELINES; ++i) many[i] = late_op(LATE, (uint32_t)i + 1U, 1);
    late_frame(many, IV_MAX_OPS < IV_MAX_G3D_PIPELINES ? IV_MAX_OPS : IV_MAX_G3D_PIPELINES);
    if (late_seq < 4U + IV_MAX_G3D_PIPELINES) {
      uint32_t sent = (uint32_t)late_seq - 4U;
      late_frame(many + sent, IV_MAX_G3D_PIPELINES - sent);
    }
    late_expect(INTERNAL, late_seq - 1U, IV_MAX_G3D_PIPELINES);
    assert(late_n == IV_MAX_G3D_PIPELINES - 1);
    late_frame(&many[7], 1);  // (one there is room for: it has it)
    assert(late_expect_none());
    late_end();
  }

  // 4b. The bridge has room for one job. The end of the first asks for the second one's, which is refused again (-7):
  //     each fails for its own reason. The third has no room at first, then its job is refused for good.
  {
    late_begin(&d);
    late_fails = 0;
    iv_op one = late_op(LATE, 1, 1), two = late_op(LATE, 2, 2), three = late_op(LATE, 3, 3);
    late_frame(&one, 1);
    late_new_rc = -7;
    late_frame(&two, 1);
    late_jobs[0].rc = -5;
    late_let_go(1);
    late_expect(CONTENT, 1, 1);
    late_new_rc = 0;
    late_next_rc = -5;
    (void)late_expect_none();
    assert(late_n == 2);
    while (dispatch_semaphore_wait(late_woken, DISPATCH_TIME_NOW) == 0) {}  // (told of the wait for room)
    late_let_go(2);
    late_expect(CONTENT, 2, 2);
    late_new_rc = -7;
    late_frame(&three, 1);
    late_new_rc = -4;
    late_expect(CONTENT, 3, 3);
    late_end();
  }

  // 5. The embedder is told on another thread, also while this one is in iv_gpu_encode, and what it asks of the service
  //    there is refused.
  {
    iv_gpu_device back = d;
    back.wake = late_wake_calls_back;
    mb_gpu3d_host_api waits = api;
    waits.buffer_new = late_buf_new_waits;
    back.gpu3d_api = &waits;
    late_begin(&back);
    late_fails = 0;
    memset(late_wake_got, 0, sizeof(late_wake_got));
    late_wake_report = 1;
    late_wake_settling = 1;
    iv_op ops[2] = {late_op(LATE, 1, 1), late_buffer};
    cb = late_encode(ops, 2, late_seq, &l);
    late_seq += 2;
    assert(atomic_load(&late_wakes) == 1);
    for (int i = 0; i < 6; ++i) assert(late_wake_got[i] == IV_BUSY);
    assert(late_wake_report == 0 && late_wake_settling == 0);
    commit_and_wait(cb);
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    late_expect(READY, 1, 1);
    assert(late_draws_with(1) == 1);
    late_end();
  }

  // 6. iv_gpu_destroy waits for a call under way, and none comes after it.
  {
    iv_gpu_device slow = d;
    slow.wake = late_wake_waits;
    late_in_wake = dispatch_semaphore_create(0);
    late_wake_go = dispatch_semaphore_create(0);
    late_begin(&slow);
    iv_op ops[2] = {late_op(LATE, 1, 1), late_op(LATE, 2, 2)};
    late_frame(ops, 2);
    dispatch_semaphore_signal(late_jobs[0].go);
    dispatch_semaphore_wait(late_in_wake, DISPATCH_TIME_FOREVER);
    assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK);
    __block atomic_int destroyed = 0;
    dispatch_semaphore_t gone = dispatch_semaphore_create(0);
    iv_gpu *old = gpu;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
      assert(iv_gpu_destroy(old) == IV_OK);
      assert(atomic_load(&late_wakes) == 1);
      atomic_store(&destroyed, 1);
      dispatch_semaphore_signal(gone);
    });
    // (the only wait of a fixed length here: too short, and a service that did not wait might pass, never the reverse)
    assert(dispatch_semaphore_wait(gone, dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC)) != 0);
    assert(!atomic_load(&destroyed));
    dispatch_semaphore_signal(late_wake_go);
    dispatch_semaphore_wait(gone, DISPATCH_TIME_FOREVER);
    gpu = NULL;
    late_all_ran();
    assert(atomic_load(&late_wakes) == 1 && fake_live_count(3) == 0);
  }

  // 7. An embedder built before `wake`, whose struct ends sooner (what comes after it in memory is not its): never called,
  //    and it hears with the next report. One that gives none, likewise.
  for (int given = 0; given < 2; ++given) {
    iv_gpu_device old = d;
    if (given) old.wake = NULL;
    else old.struct_size = (uint32_t)offsetof(iv_gpu_device, wake);
    old.live_bytes = IV_GPU_LIVE_BYTES * 2U;
    late_begin(&old);
    late_fails = 0;
    assert(iv_gpu_test_set_live_bytes(gpu, IV_GPU_LIVE_BYTES * 2U) == IV_GPU_LIVE_BYTES * 2U);  // (was read)
    iv_op one = late_op(LATE, 1, 1);
    late_frame(&one, 1);
    assert(late_expect_none());
    dispatch_semaphore_signal(late_jobs[0].go);
    dispatch_semaphore_wait(late_ran, DISPATCH_TIME_FOREVER);
    ParsedReport rep;
    while (!take_report(gpu, &rep)) late_frame(NULL, 0);
    assert(rep.count == 1 && rep.reason[0] == READY && rep.aux[0] == 1);
    assert(atomic_load(&late_wakes) == 0);
    late_end();
  }

  // 8. A bridge without jobs: no bit, and everything as before.
  {
    iv_gpu_device plain = d;
    plain.gpu3d_api = &fake_g3d_api;
    late_begin(&plain);
    assert(!(iv_gpu_gpu3d_caps(gpu) & IV_G3D_CAP_LATE_PIPELINES));
    iv_op ops[2] = {late_buffer, late_op(IV_OP_G3D_PIPELINE, 1, 1)};
    late_frame(ops, 2);
    late_fails = 0;
    assert(late_expect_none() && late_draws_with(1) == 1);
    late_end();
  }

  // 9. The real bridge: the same pixels as a pipeline compiled as it is taken in.
  {
    const float verts[16] = {-0.75f, 0.75f, 0, 0, 0.75f, 0.75f, 1, 0, 0.75f, -0.75f, 1, 1, -0.75f, -0.75f, 0, 1};
    const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
    const float tint[4] = {0.9f, 0.75f, 0.35f, 1.0f};
    static uint8_t got[2][16 * 16 * 4];
    for (int late = 0; late < 2; ++late) {
      iv_gpu_device real = d;
      real.gpu3d_api = pion_gpu_host_api_v1();
      late_begin(&real);
      late_fails = 0;
      G3dBuf desc = g3d_make_color_pipeline();
      G3dBuf pass = g3d_make_pass(1, 0.1f, 0.2f, 0.3f, 1.0f, 1, 1, 2, 6, 3, 0, 0);
      iv_op ops[5] = {
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 1, .total_length = sizeof(verts), .length = sizeof(verts), .data = (const uint8_t *)verts}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 2, .usage = 1, .total_length = sizeof(idx), .length = sizeof(idx), .data = (const uint8_t *)idx}},
          {.kind = IV_OP_G3D_BUFFER, .u.g3d_buffer = {.id = 3, .usage = 3, .total_length = sizeof(tint), .length = sizeof(tint), .data = (const uint8_t *)tint}},
          {.kind = late ? LATE : IV_OP_G3D_PIPELINE, .u.g3d_pipeline = {.id = 1, .length = (uint32_t)desc.len, .data = desc.buf}},
          {.kind = IV_OP_G3D_PASS, .u.g3d_pass = {.layer = 10, .width = 16, .height = 16, .length = (uint32_t)pass.len, .data = pass.buf}},
      };
      late_frame(ops, 4);
      if (late) {
        dispatch_semaphore_wait(late_woken, DISPATCH_TIME_FOREVER);
        late_expect(READY, 4, 1);
        // and one that does not compile, by its shader
        G3dBuf bad = desc;
        char *at = memmem(bad.buf, bad.len, "return", 6);
        assert(at);
        memcpy(at, "retuxn", 6);
        iv_op wrong = {.kind = LATE, .u.g3d_pipeline = {.id = 2, .length = (uint32_t)bad.len, .data = bad.buf}};
        late_frame(&wrong, 1);
        dispatch_semaphore_wait(late_woken, DISPATCH_TIME_FOREVER);
        late_expect(CONTENT, 5, 2);
      }
      late_frame(&ops[4], 1);
      assert(late_expect_none());
      float *p = quad(4, 0, 0, 16, 16, 1, 1, 1);
      p[14] = p[15] = 1; p[18] = 16; p[19] = 16;
      p[20] = (float)(IV_LAYER_TEX_BASE + 10);
      f.instance_count = 1;
      late_frame(NULL, 0);
      f.instance_count = 0;
      read_synced_region(late_target, got[late], 16 * 4, MTLRegionMake2D(0, 0, 16, 16));
      late_end();
    }
    assert(memcmp(got[0], got[1], sizeof(got[0])) == 0);
    assert(memcmp(got[0], got[0] + 4 * (16 * 8 + 8), 4) != 0);  // (a picture, not one color)
  }
  puts("remote gpu3d pipelines compiled late (frames go on, redefined, given up on, refused, wake, old embedder, pixels): ok");
}

int main(int argc, char **argv) {
  @autoreleasepool {
    setbuf(stdout, NULL);
    assert(mb_render_init_offscreen(W / 2, H / 2, 2));
    injected = [dev newCommandQueue];
    if (argc == 2) {
      consume(atoi(argv[1]));
      return 0;
    }
    printf("device: %s\n", dev.name.UTF8String);
    // Drain each suite's autoreleased command buffers and textures before the next suite starts.
    @autoreleasepool { test_fast_restart(); }
    @autoreleasepool {
      start(1);
      test_frames(texture(W, H, NULL));
      test_slots();
      test_clear();
      test_clear_liquid_glass();
      test_clear_progressive_frost();
      test_progressive_blur_easing();
      test_limits();
      iv_test_budget(gpu);
      assert(iv_gpu_destroy(gpu) == IV_OK);
    }
    @autoreleasepool { test_shaders_v2(); }
    @autoreleasepool { test_layer_render_v2(); }
    @autoreleasepool { test_clear_liquid_glass_layer_v2(); }
    @autoreleasepool { test_clear_progressive_frost_layer_v2(); }
    @autoreleasepool { test_mesh_draw_v2(); }
    @autoreleasepool { test_report_v2_and_missing_input(); }
    @autoreleasepool { test_gpu3d_v2(); }
    @autoreleasepool { test_gpu3d_late(); }
    @autoreleasepool { test_configurable_live_bytes(); }
    @autoreleasepool { test_layer_import_v2(); }
    @autoreleasepool { test_non_msl_program_rejected_v2(); }
    puts("iv_metal_test: ok");
  }
  return 0;
}
