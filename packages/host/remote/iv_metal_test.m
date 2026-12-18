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

typedef struct {
  uint32_t version, count;
  uint64_t epoch, instance, ops_applied, content_lost;
  uint32_t reason[IV_MAX_OPS], prog[IV_MAX_OPS], layer[IV_MAX_OPS];
} ParsedReport;

static uint32_t r32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t r64_le(const uint8_t *p) { return (uint64_t)r32_le(p) | ((uint64_t)r32_le(p + 4) << 32); }

static int take_report(iv_gpu *g, ParsedReport *out) {
  uint8_t buf[IV_REPORT_MAX];
  size_t n = iv_gpu_take_report(g, buf, sizeof(buf));
  if (!n) return 0;
  assert(n >= 40 && n <= IV_REPORT_MAX);
  out->version = r32_le(buf);
  out->count = r32_le(buf + 4);
  out->epoch = r64_le(buf + 8);
  out->instance = r64_le(buf + 16);
  out->ops_applied = r64_le(buf + 24);
  out->content_lost = r64_le(buf + 32);
  assert(out->version == IV_REPORT_V1 && out->count <= IV_MAX_OPS && n == 40U + 12U * out->count);
  for (uint32_t i = 0; i < out->count; ++i) {
    const uint8_t *p = buf + 40U + 12U * i;
    out->reason[i] = r32_le(p);
    out->prog[i] = r32_le(p + 4);
    out->layer[i] = r32_le(p + 8);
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
  static const char msl_lod[] =
      "float4 invar_frag(float2 uv) {\n"
      "  return invar_tex0_lod(uv, 2.0);\n"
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
  assert(mb_host_shader_create(5, msl_lod, "", "") == 1);
  assert(mb_host_shader_run(4, 4000004, 64, 64, NULL, 0, NULL, 0, 2) == 1);
  const int32_t in_mip[1] = {MB_LAYER_TEX + 4000004};
  assert(mb_host_shader_run(5, 4000005, 64, 64, NULL, 0, in_mip, 1, 0) == 1);

  iv_op ops_nomip_first[3] = {
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 4, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl_checker) - 1), .source = msl_checker}},
      {.kind = IV_OP_PROGRAM,
       .u.program = {.id = 5, .lang = IV_SHADER_LANG_MSL, .length = (uint32_t)(sizeof(msl_lod) - 1), .source = msl_lod}},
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
  [pre_cb commit];
  [pre_cb waitUntilCompleted];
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
  assert(rep.reason[0] == IV_OP_FAIL_COMPILE && rep.prog[0] == 99);
  assert(rep.reason[1] == IV_OP_FAIL_COMPILE && rep.prog[1] == 98);
  assert(rep.reason[2] == IV_OP_FAIL_PROGRAM_MISSING && rep.prog[2] == 99 && rep.layer[2] == 4000006);
  assert(rep.reason[3] == IV_OP_FAIL_COMPILE && rep.prog[3] == 5);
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
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == 16 && rep.count == 1 &&
           rep.reason[0] == IV_OP_FAIL_PROGRAM_MISSING && rep.prog[0] == 5);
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
  static const char msl_q1[] = "float4 invar_frag(float2 uv) { return float4(0.1, 0.0, 0.0, 1.0); }";
  static const char msl_q2[] = "float4 invar_frag(float2 uv) { return float4(0.2, 0.0, 0.0, 1.0); }";
  static const char msl_q3[] = "float4 invar_frag(float2 uv) { return float4(0.3, 0.0, 0.0, 1.0); }";
  static const char msl_q4[] = "float4 invar_frag(float2 uv) { return float4(0.4, 0.0, 0.0, 1.0); }";
  static const char msl_q5[] = "float4 invar_frag(float2 uv) { return float4(0.5, 0.0, 0.0, 1.0); }";
  iv_op ops_quota[5] = {
      {.kind = IV_OP_PROGRAM, .u.program = {.id = 61, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_q1) - 1, .source = msl_q1}},
      {.kind = IV_OP_PROGRAM, .u.program = {.id = 62, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_q2) - 1, .source = msl_q2}},
      {.kind = IV_OP_PROGRAM, .u.program = {.id = 63, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_q3) - 1, .source = msl_q3}},
      {.kind = IV_OP_PROGRAM, .u.program = {.id = 64, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_q4) - 1, .source = msl_q4}},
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
    [qcb commit];
    [qcb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &ql) == IV_OK);
  }
  assert(take_report(gpu, &rep) && rep.ops_applied == quota_base + 3 && rep.count == 0);
  // Resending the same 5 ops (with ops_first_seq = quota_base): first 4 skipped by seq, 5th compiles cleanly.
  ++f.serial;
  {
    id<MTLCommandBuffer> qcb = [injected commandBuffer];
    iv_gpu_lease ql = {0};
    assert(submit(qcb, target, nil, &ql) == IV_OK);
    [qcb commit];
    [qcb waitUntilCompleted];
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
    [qcb commit];
    [qcb waitUntilCompleted];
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
    [qcb commit];
    [qcb waitUntilCompleted];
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
         .u.program = {.id = 51, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_q1) - 1, .source = msl_q1}},
        {.kind = IV_OP_SHADER_RUN,
         .u.shader_run = {.program = 51, .layer = 4000019, .width = 64, .height = 64}},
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
    [rcb commit];
    [rcb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &rl) == IV_OK);
    f.flags = IV_FULL_FRAME;
    check_invariants(gpu);
  }

  // 8c) (L) probe_v4 pending isolation: lease A holds ~96 MiB pending; packet B drops 11, runs 20 (~29.7 MiB),
  //     and draws existing layer 4 (~8 MiB) -> iv_gpu_encode == IV_OK, report has PENDING_BUDGET for layer 20!
  {
    iv_op mk4 = {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 61, .layer = 4000070, .width = 1448, .height = 1448}};
    ++f.serial;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &mk4;
    f.instance_count = 0;
    id<MTLCommandBuffer> cb = [injected commandBuffer];
    iv_gpu_lease l = {0};
    assert(submit(cb, target, nil, &l) == IV_OK);
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 0);

    iv_op big3[3];
    for (int i = 0; i < 3; ++i)
      big3[i] = (iv_op){.kind = IV_OP_SHADER_RUN,
                        .u.shader_run = {.program = 61, .layer = (uint32_t)(4000071 + i),
                                         .width = 2048, .height = 2048, .flags = IV_SHADER_FLAG_FLOAT16}};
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
    [cbA commit];
    [cbA waitUntilCompleted];  // NOT retired yet: ~96 MiB pending

    iv_op b_ops[2] = {
        {.kind = IV_OP_LAYER_DROP, .u.layer_drop = {.layer = 4000071}},
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 61, .layer = 4000075, .width = 2048, .height = 3800}},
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
    [cbB commit];
    [cbB waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &lB) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == next_seq - 1 && rep.count == 1 &&
           (rep.reason[0] == IV_OP_FAIL_PENDING_BUDGET || rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET) &&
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
    [cb commit];
    [cb waitUntilCompleted];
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
    // Initial full frame on surface 1 drawing layer 4000080 (msl_q1: R~0.1) at (10,10,32,32) and a red rect at (100,10,20,20).
    iv_op init80 = {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 61, .layer = 4000080, .width = 32, .height = 32}};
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
    [cb commit];
    [cb waitUntilCompleted];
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
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    uint8_t px_layer[4] = {0}, px_outside[4] = {0};
    [dtgt getBytes:px_layer bytesPerRow:4 fromRegion:MTLRegionMake2D(40, 40, 1, 1) mipmapLevel:0];
    [dtgt getBytes:px_outside bytesPerRow:4 fromRegion:MTLRegionMake2D(210, 30, 1, 1) mipmapLevel:0];
    // Layer updated to R~128, and pixel outside damage stayed RED (proving kept=1 did NOT degrade!).
    assert(px_layer[2] > 100 && px_outside[2] > 180 && px_outside[1] < 60);

    // (ii) Quota-delayed RUN: 4 new programs + 5th new program (blue) + RUN(5th -> 4000080).
    //      Packet 1 stops after 4 compiles; packet 2 compiles 5th and runs 4000080 with damage ONLY at (0,0,4,4).
    //      Forced full redraw must show BLUE at (40,40)!
    static const char msl_blue[] = "float4 invar_frag(float2 uv) { return float4(0.0, 0.0, 0.9, 1.0); }";
    iv_op qops[6] = {
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 71, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_q1) - 1, .source = msl_q1}},
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 72, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_q2) - 1, .source = msl_q2}},
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 73, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_q3) - 1, .source = msl_q3}},
        {.kind = IV_OP_PROGRAM, .u.program = {.id = 74, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_q4) - 1, .source = msl_q4}},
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
    [cb commit];
    [cb waitUntilCompleted];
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
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == qbase + 5);
    next_seq = qbase + 6;
    [dtgt getBytes:px_layer bytesPerRow:4 fromRegion:MTLRegionMake2D(40, 40, 1, 1) mipmapLevel:0];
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
      [cb2 commit];
      [cb2 waitUntilCompleted];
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
      [cb commit];
      [cb waitUntilCompleted];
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
      [cb2 commit];
      [cb2 waitUntilCompleted];
      assert(iv_gpu_retire(gpu, &l2) == IV_OK);
      uint8_t px_s2[4] = {0};
      [dtgt2 getBytes:px_s2 bytesPerRow:4 fromRegion:MTLRegionMake2D(210, 30, 1, 1) mipmapLevel:0];
      assert(px_s2[2] > 180 && px_s2[1] < 60);  // stayed RED (kept=1)!
      f = saved_f;
    }

    // (iv) B / P1-1: CI-guarded seq dedup with accumulator shader (+10/255 per execution):
    //      send the same RUN twice on surface 1 and once on surface 2 with the same seq ->
    //      pixel R must be incremented ONCE (~10), not 20 or 30 (kills O1 in check_metal.sh)!
    {
      static const char msl_zero[] = "float4 invar_frag(float2 uv) { return float4(0.0, 0.0, 0.0, 1.0); }";
      static const char msl_inc[] =
          "float4 invar_frag(float2 uv) {\n"
          "  float4 s = invar_tex0(uv);\n"
          "  return float4(s.r + 10.0 / 255.0, 0.0, 0.0, 1.0);\n"
          "}";
      iv_op setup_acc[4] = {
          {.kind = IV_OP_PROGRAM, .u.program = {.id = 81, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_zero) - 1, .source = msl_zero}},
          {.kind = IV_OP_PROGRAM, .u.program = {.id = 82, .lang = IV_SHADER_LANG_MSL, .length = sizeof(msl_inc) - 1, .source = msl_inc}},
          {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 81, .layer = 4000081, .width = 32, .height = 32}},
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
      [cb commit];
      [cb waitUntilCompleted];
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
        [cb commit];
        [cb waitUntilCompleted];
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
        [cb2 commit];
        [cb2 waitUntilCompleted];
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
      [cb commit];
      [cb waitUntilCompleted];
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      uint8_t px_acc[4] = {0};
      [dtgt getBytes:px_acc bytesPerRow:4 fromRegion:MTLRegionMake2D(40, 40, 1, 1) mipmapLevel:0];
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
      [cb commit];
      [cb waitUntilCompleted];
      iv_gpu_test_force_next_retire_error();
      assert(iv_gpu_retire(gpu, &l) == IV_OK);
      assert(take_report(gpu, &rep) && rep.content_lost == 1);
      // Replay surface 1 full frame after simulated GPU error reset.
      ++f.serial;
      f.flags = FULL;
      cb = [injected commandBuffer];
      assert(submit(cb, dtgt, nil, &l) == IV_OK);
      [cb commit];
      [cb waitUntilCompleted];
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
                                    .width = 2048, .height = 2048, .flags = IV_SHADER_FLAG_FLOAT16}};
      ++f.serial;
      f.op_count = 1;
      f.ops_first_seq = next_seq++;
      f.ops = &big;
      f.instance_count = 0;
      id<MTLCommandBuffer> bcb = [injected commandBuffer];
      iv_gpu_lease bl = {0};
      assert(submit(bcb, target, nil, &bl) == IV_OK);
      [bcb commit];
      [bcb waitUntilCompleted];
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
    [dcb commit];
    [dcb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &dl) == IV_OK);
    take_report(gpu, &rep);
    check_invariants(gpu);
  }

  // 10b) Input texture lease tracking: holding an unretired lease whose SHADER_RUN read two 32 MiB f16 layers
  //      keeps their allocatedSize in pending bytes even after IV_OP_LAYER_DROP until the lease retires.
  {
    iv_op mk[2] = {
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 61, .layer = 4000040, .width = 2048, .height = 2048, .flags = IV_SHADER_FLAG_FLOAT16}},
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 61, .layer = 4000041, .width = 2048, .height = 2048, .flags = IV_SHADER_FLAG_FLOAT16}},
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
    [cb0 commit];
    [cb0 waitUntilCompleted];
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
    [cb1 commit];
    [cb1 waitUntilCompleted];
    take_report(gpu, &rep);

    iv_op more[2] = {
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 61, .layer = 4000043, .width = 2048, .height = 2048, .flags = IV_SHADER_FLAG_FLOAT16}},
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 61, .layer = 4000044, .width = 2048, .height = 2048, .flags = IV_SHADER_FLAG_FLOAT16}},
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
    [cb2 commit];
    [cb2 waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l2) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count >= 1 &&
           (rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET || rep.reason[0] == IV_OP_FAIL_PENDING_BUDGET));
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
    [cb3 commit];
    [cb3 waitUntilCompleted];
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
                                           .width = 4, .height = 4}};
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
      [lcb commit];
      [lcb waitUntilCompleted];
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
      [lcb commit];
      [lcb waitUntilCompleted];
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
                                         .length = sizeof(msl_q1) - 1,
                                         .source = msl_q1}};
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
      [pcb commit];
      [pcb waitUntilCompleted];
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
      [pcb commit];
      [pcb waitUntilCompleted];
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
    [pcb commit];
    [pcb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &pl) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_PROGRAM_MISSING && rep.prog[0] == 1000);
    check_invariants(gpu);
  }

  // 12) Per-layer glass capture invalidation (kills BOTH D9 and D9b):
  //     glass over layer A stays valid when unrelated layer B updates, and invalidates when layer A updates.
  {
    iv_op init_ab[2] = {
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 61, .layer = 4000030, .width = 64, .height = 64}},
        {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 62, .layer = 4000031, .width = 64, .height = 64}},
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
    [gcb commit];
    [gcb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &gl) == IV_OK);
    take_report(gpu, &rep);
    // Verify glass slot over layer A (4000030) is cached.
    assert(iv_gpu_test_glass_valid_for_layer(4000030) >= 1);
    // Update unrelated layer B (4000031) with NO glass drawn in this frame -> glass slot over A must STAY valid (kills D9b)!
    iv_op upd_b = {.kind = IV_OP_SHADER_RUN, .u.shader_run = {.program = 63, .layer = 4000031, .width = 64, .height = 64}};
    ++f.serial;
    f.op_count = 1;
    f.ops_first_seq = next_seq++;
    f.ops = &upd_b;
    f.instance_count = 0;
    gcb = [injected commandBuffer];
    assert(submit(gcb, target, nil, &gl) == IV_OK);
    [gcb commit];
    [gcb waitUntilCompleted];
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
    [gcb commit];
    [gcb waitUntilCompleted];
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
    [cb commit];
    [cb waitUntilCompleted];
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
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.reason[0] == IV_OP_FAIL_LAYER_BUDGET);
    uint8_t px_after[4] = {0};
    [target getBytes:px_after bytesPerRow:4 fromRegion:MTLRegionMake2D(40, 40, 1, 1) mipmapLevel:0];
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
    [cb commit];
    [cb waitUntilCompleted];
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
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    uint8_t px_kept[4] = {0};
    [target getBytes:px_kept bytesPerRow:4 fromRegion:MTLRegionMake2D(40, 40, 1, 1) mipmapLevel:0];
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
  [a getBytes:pa bytesPerRow:4 * W fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
  [b getBytes:pb bytesPerRow:4 * W fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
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
  [cb commit];
  [cb waitUntilCompleted];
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
  [cb commit];
  [cb waitUntilCompleted];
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
  [cb commit];
  [cb waitUntilCompleted];
  assert(iv_gpu_retire(gpu, &l) == IV_OK);
  assert(take_report(gpu, &rep) && rep.ops_applied == 2 && rep.count == 0);
  compare_texs("remote-layer-render-vs-direct-img-glyph", target_direct, target);
  {
    // Verify non-empty rendered pixels: rect(4,4) reddish, image(24,24) bluish, glyph(80,32) greenish.
    uint8_t pr[4] = {0}, pi[4] = {0}, pg[4] = {0};
    [target getBytes:pr bytesPerRow:4 fromRegion:MTLRegionMake2D(4, 4, 1, 1) mipmapLevel:0];
    [target getBytes:pi bytesPerRow:4 fromRegion:MTLRegionMake2D(24, 24, 1, 1) mipmapLevel:0];
    [target getBytes:pg bytesPerRow:4 fromRegion:MTLRegionMake2D(80, 32, 1, 1) mipmapLevel:0];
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
  [cb commit];
  [cb waitUntilCompleted];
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
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.ops_applied == s0 + 5 && rep.count == 4);
    for (uint32_t k = 0; k < 4; ++k) {
      assert(rep.reason[k] == IV_OP_FAIL_LAYER_CONTENT);
      assert(rep.prog[k] == (uint32_t)(s0 + k));
    }
    assert(rep.layer[0] == 4000102);  // old layer 4000102 removed on failure
    uint8_t px5[4] = {0}, px6[4] = {0};
    [target getBytes:px5 bytesPerRow:4 fromRegion:MTLRegionMake2D(10, 10, 1, 1) mipmapLevel:0];
    [target getBytes:px6 bytesPerRow:4 fromRegion:MTLRegionMake2D(50, 10, 1, 1) mipmapLevel:0];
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
    [cb commit];
    [cb waitUntilCompleted];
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
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    uint8_t px_b[4] = {0};
    [target getBytes:px_b bytesPerRow:4 fromRegion:MTLRegionMake2D(10, 10, 1, 1) mipmapLevel:0];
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
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    assert(take_report(gpu, &rep) && rep.count == 1 && rep.layer[0] == 4000107 &&
           rep.reason[0] == IV_OP_FAIL_LAYER_RENDER_PENDING);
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
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    assert(iv_gpu_test_glass_valid_for_layer(4000109) >= 1);
    uint8_t px_red[4] = {0};
    [target getBytes:px_red bytesPerRow:4 fromRegion:MTLRegionMake2D(60, 60, 1, 1) mipmapLevel:0];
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
    [cb commit];
    [cb waitUntilCompleted];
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
    [cb commit];
    [cb waitUntilCompleted];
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
    [cb commit];
    [cb waitUntilCompleted];
    assert(iv_gpu_retire(gpu, &l) == IV_OK);
    take_report(gpu, &rep);
    uint8_t px_blue[4] = {0};
    [target getBytes:px_blue bytesPerRow:4 fromRegion:MTLRegionMake2D(60, 60, 1, 1) mipmapLevel:0];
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
    test_shaders_v2();
    test_layer_render_v2();
    puts("iv_metal_test: ok");
  }
  return 0;
}
