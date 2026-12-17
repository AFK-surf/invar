#include "iv_gpu.h"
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
int mb_views_frost(int n, const double *frosts) { return 0; }
int mb_views_count(void) { return 0; }
void mb_views_draw_under(CGContextRef ctx, double scale) {}
void mb_text_set_scale(double scale) {}
void mb_text_flush_ahead(void) {}

static uint8_t glyph[16 * 16], image[32 * 32 * 4], packet[64 * 1024], pixels[BYTES], first[BYTES];
static float scene[20 * MB_INST];
static iv_gpu *gpu;
static id<MTLCommandQueue> injected;
static iv_frame f;

static id<MTLTexture> texture(int width, int height, const void *bytes) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
      width:width height:height mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModeShared;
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

static iv_result submit(id<MTLCommandBuffer> cb, id<MTLTexture> t, id<MTLTexture> bg, iv_gpu_lease *lease) {
  size_t size;
  assert(iv_wire_encode(&f, scene, sizeof(scene) / sizeof(float), packet, sizeof(packet), &size) == IV_OK);
  iv_gpu_pass pass = {.struct_size = sizeof(pass), .backend = IV_GPU_METAL, .surface = f.surface,
                      .slot = f.slot, .backdrop_id = f.backdrop,
                      .native.metal = {(__bridge void *)cb, (__bridge void *)t, (__bridge void *)bg}};
  iv_result result = iv_gpu_encode(gpu, &pass, packet, size, lease);
  assert(cb.status == MTLCommandBufferStatusNotEnqueued);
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
  [t getBytes:pixels bytesPerRow:4 * W fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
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

static void draw(const char *name, id<MTLTexture> t) {
  id<MTLCommandBuffer> cb = [injected commandBuffer];
  iv_gpu_lease lease;
  iv_result result = submit(cb, t, f.backdrop ? external : nil, &lease);
  if (result) fprintf(stderr, "%s encode failed: %d\n", name, result);
  assert(result == IV_OK);
  [cb commit];
  [cb waitUntilCompleted];
  assert(cb.status == MTLCommandBufferStatusCompleted);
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
  [t getBytes:px bytesPerRow:4 fromRegion:MTLRegionMake2D(W / 2, H / 2, 1, 1) mipmapLevel:0];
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
  [b waitUntilCompleted];
  assert(b.status == MTLCommandBufferStatusCompleted);
  expect_color(second, colors[1]);
  assert(iv_gpu_retire(gpu, &other) == IV_OK);
  for (int i = IV_SLOTS - 1; i >= 0; --i) {
    [buffers[i] waitUntilCompleted];
    assert(buffers[i].status == MTLCommandBufferStatusCompleted);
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
  [b commit];
  [b waitUntilCompleted];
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
  [b commit];
  [b waitUntilCompleted];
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
  [cb commit];
  [cb waitUntilCompleted];
  assert(cb.status == MTLCommandBufferStatusCompleted);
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
    [target getBytes:i ? pixels : first bytesPerRow:4 * W fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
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
      [cb commit];
      [cb waitUntilCompleted];
      assert(cb.status == MTLCommandBufferStatusCompleted);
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
    test_fast_restart();
    start(1);
    test_frames(texture(W, H, NULL));
    test_slots();
    test_clear();
    test_limits();
    iv_test_budget(gpu);
    assert(iv_gpu_destroy(gpu) == IV_OK);
    puts("iv_metal_test: ok");
  }
  return 0;
}
