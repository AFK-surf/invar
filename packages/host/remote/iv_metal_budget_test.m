#import "iv_metal.m"
#include <assert.h>
#include <stdio.h>

enum { FULL = IV_FULL_FRAME | IV_FULL_RESOURCES };
static uint8_t packet[4096], pixel = 255;
static iv_update put = {IV_ATLAS_MASK, IV_R8, {0, 8192, 1, 1}, 1, &pixel};
static iv_update drop = {.id = IV_ATLAS_MASK, .format = IV_DROP};

static iv_result submit(iv_gpu *gpu, iv_frame *f, id<MTLCommandBuffer> cb, iv_gpu_lease *lease) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
      width:16 height:16 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> target = [dev newTextureWithDescriptor:td];
  iv_gpu_pass pass = {.struct_size = sizeof(pass), .backend = IV_GPU_METAL, .surface = 1, .slot = f->slot,
                      .native.metal = {(__bridge void *)cb, (__bridge void *)target, NULL}};
  size_t len;
  assert(iv_wire_encode(f, NULL, 0, packet, sizeof(packet), &len) == IV_OK);
  return iv_gpu_encode(gpu, &pass, packet, len, lease);
}

static void complete(id<MTLCommandBuffer> cb) {
  [cb commit];
  [cb waitUntilCompleted];
  assert(cb.status == MTLCommandBufferStatusCompleted);
}

static void test_pending(iv_gpu *gpu) {
  assert(iv_gpu_bind(gpu, 1, 1) == IV_OK);
  iv_frame f = {.struct_size = sizeof(f), .abi_version = IV_WIRE_V1, .epoch = gpu->epoch, .generation = 1, .serial = 1,
                .surface = 1, .flags = FULL, .atlas_generation = 1, .width = 16, .height = 16,
                .scale = 1, .logical_width = 16, .logical_height = 16, .update_count = 1};
  iv_gpu_lease a, b;
  f.updates[0] = put;
  size_t size;
  @autoreleasepool {
    id<MTLCommandBuffer> cb = [gpu->queue commandBuffer];
    assert(submit(gpu, &f, cb, &a) == IV_OK);
    complete(cb);
    size = find_surface(gpu, 1)->textures[@(IV_ATLAS_MASK)].allocatedSize;
    assert(size * 2 <= MAX_BYTES && size * 3 > MAX_BYTES);
    assert(iv_gpu_retire(gpu, &a) == IV_OK && !gpu->pending);
  }
  f.flags = IV_FULL_FRAME;
  ++f.serial;
  f.update_count = 6;
  for (int j = 0; j < 6; ++j) f.updates[j] = j % 2 ? drop : put;
  @autoreleasepool {
    assert(submit(gpu, &f, [gpu->queue commandBuffer], &a) == IV_LIMIT);
    assert(gpu->bytes == size && !gpu->pending && !gpu->leases.count);
  }
  f.update_count = 4;
  id<MTLCommandBuffer> cb = [gpu->queue commandBuffer];
  assert(submit(gpu, &f, cb, &a) == IV_OK);
  complete(cb);
  assert(!gpu->bytes && gpu->pending == 2 * size);
  ++f.serial;
  f.slot = 1;
  f.update_count = 1;
  assert(submit(gpu, &f, [gpu->queue commandBuffer], &b) == IV_LIMIT);
  assert(iv_gpu_retire(gpu, &a) == IV_OK && !gpu->pending);
  cb = [gpu->queue commandBuffer];
  assert(submit(gpu, &f, cb, &a) == IV_OK);
  complete(cb);
  printf("in-place update/drop: 3 x %zu rejected, 2 accepted, capacity recovered after retire\n", size);

  ++f.serial;
  f.slot = 0;
  f.update_count = 0;
  cb = [gpu->queue commandBuffer];
  assert(submit(gpu, &f, cb, &b) == IV_OK);
  complete(cb);
  assert(gpu->pending == size && gpu->leases.count == 1);
  assert(iv_gpu_retire(gpu, &a) == IV_OK && gpu->pending == size);
  ++f.serial;
  f.slot = 1;
  f.update_count = 1;
  f.updates[0] = drop;
  cb = [gpu->queue commandBuffer];
  assert(submit(gpu, &f, cb, &a) == IV_OK);
  complete(cb);
  assert(iv_gpu_retire(gpu, &a) == IV_OK && !gpu->bytes && gpu->pending == size);
  assert(iv_gpu_retire(gpu, &b) == IV_OK && !gpu->pending);

  ++f.serial;
  f.updates[0] = put;
  f.updates[0].rect.y = 0;
  cb = [gpu->queue commandBuffer];
  assert(submit(gpu, &f, cb, &a) == IV_OK);
  complete(cb);
  size_t source = gpu->bytes;
  assert(source && iv_gpu_retire(gpu, &a) == IV_OK);
  ++f.serial;
  f.updates[0] = put;
  cb = [gpu->queue commandBuffer];
  assert(submit(gpu, &f, cb, &a) == IV_OK);
  assert(gpu->bytes == size && gpu->pending == size + source);
  assert(iv_gpu_retire(gpu, &a) == IV_OK && !gpu->pending && !gpu->leases.count);
  assert(iv_gpu_unbind(gpu, 1, 1) == IV_OK && !gpu->bytes);
  puts("cross-slot read, last retirement, grow source and cancellation: ok");
}

void iv_test_budget(iv_gpu *gpu) {
  @autoreleasepool {
    test_pending(gpu);
    static uint8_t pixels[16 * 16384 * 4];
    iv_update u = {1, IV_BGRA8_PREMUL, {0, 0, 16, 16384}, sizeof(pixels), pixels};
    IVTextures *textures = [IVTextures new];
    id<MTLCommandBuffer> cb = [gpu->queue commandBuffer];
    id<MTLBlitCommandEncoder> blit = [cb blitCommandEncoder];
    size_t live = 0;
    IVPending pending = {[IVUses hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality], 0};
    assert(patch(textures, &u, &live, &pending, blit) == IV_OK);
    size_t size = textures[@1].allocatedSize;
    assert(size && live == size && pending.bytes == size);
    u.id = 2;
    live = MAX_BYTES - size + 1;
    assert(patch(textures, &u, &live, &pending, blit) == IV_LIMIT);
    --live;
    pending.bytes = live + 1;
    assert(patch(textures, &u, &live, &pending, blit) == IV_LIMIT);
    --pending.bytes;
    assert(patch(textures, &u, &live, &pending, blit) == IV_OK);
    assert(live == MAX_BYTES && pending.bytes == MAX_BYTES);
    u.format = IV_DROP;
    assert(patch(textures, &u, &live, &pending, blit) == IV_OK);
    assert(live == MAX_BYTES - size && pending.bytes == MAX_BYTES);
    [blit endEncoding];
    complete(cb);
    printf("logical=%zu allocated=%zu live/pending boundaries: ok\n", sizeof(pixels), size);

    ensure_blur_layer(0, 8192, 8192);
    assert(!bl_tex[0] && pass_error == IV_LIMIT);
    pass_error = IV_OK;
    @autoreleasepool {
      id<MTLTexture> a = level_tex(MTLPixelFormatRGBA16Float, 4096, 2048);
      assert(a && !level_tex(MTLPixelFormatBGRA8Unorm, 5120, 4096));
      assert(a.allocatedSize && pass_error == IV_LIMIT);
    }
    pass_error = IV_OK;
    assert(level_tex(MTLPixelFormatBGRA8Unorm, 4096, 4096));
    puts("oversize blur, aggregate scratch limit and release: ok");
  }
}
