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

static void complete_at(id<MTLCommandBuffer> cb, const char *file, int line) {
  [cb commit];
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

#define complete(cb) complete_at((cb), __FILE__, __LINE__)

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
    assert(size * 2 <= gpu->live_bytes && size * 3 > gpu->live_bytes);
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

static void test_slices(iv_gpu *gpu, int color) {
  IVTextures *textures = [IVTextures new];
  IVPending pending = {[IVUses hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality], 0};
  size_t live = 0;
  uint8_t data[2][12] = {{1, 7, 31, 63, 64, 77, 88, 99, 120, 160, 220, 255},
                         {2, 4, 6, 8, 23, 24, 25, 26, 40, 50, 60, 70}};
  unsigned stride = color ? 12 : 3;
  iv_update u = {color ? IV_ATLAS_COLOR : IV_ATLAS_MASK, color ? IV_BGRA8_PREMUL : IV_R8,
                 {7, 9, 3, 1}, stride, data[0]};
  id<MTLCommandBuffer> cb = [gpu->queue commandBuffer];
  assert(patch(textures, &u, &live, &pending, cb) == IV_OK);
  u.rect.y += color ? MB_ATLAS_COLOR_SIDE : MB_ATLAS_SIDE;
  u.pixels = data[1];
  assert(patch(textures, &u, &live, &pending, cb) == IV_OK);
  MTLTextureDescriptor *td = [MTLTextureDescriptor
      texture2DDescriptorWithPixelFormat:textures[@(u.id)].pixelFormat width:3 height:2 mipmapped:NO];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#if TARGET_OS_OSX
  td.storageMode = MTLStorageModeManaged;
#else
  td.storageMode = MTLStorageModeShared;
#endif
#pragma clang diagnostic pop
  td.usage = MTLTextureUsageRenderTarget;
  id<MTLTexture> result = [dev newTextureWithDescriptor:td];
  for (int i = 0; i < 2; ++i)
    assert(copy_rect_render(cb, slice2d(textures[@(u.id)], i), 7, 9, 3, 1, result, 0, i, NO, i == 0));
  sync_managed_target(cb, result);
  complete(cb);
  uint8_t rows[24];
  read_synced_region(result, rows, stride, MTLRegionMake2D(0, 0, 3, 2));
  assert(!memcmp(rows, data[0], stride) && !memcmp(rows + stride, data[1], stride));
}

void iv_test_budget(iv_gpu *gpu) {
  @autoreleasepool {
    test_slices(gpu, 0);
    test_slices(gpu, 1);
    puts("ordered mask and color patches across array growth: ok");
    test_pending(gpu);
    static uint8_t pixels[16 * 16384 * 4];
    iv_update u = {1, IV_BGRA8_PREMUL, {0, 0, 16, 16384}, sizeof(pixels), pixels};
    IVTextures *textures = [IVTextures new];
    id<MTLCommandBuffer> cb = [gpu->queue commandBuffer];
    size_t live = 0;
    IVPending pending = {[IVUses hashTableWithOptions:NSPointerFunctionsObjectPointerPersonality], 0};
    assert(patch(textures, &u, &live, &pending, cb) == IV_OK);
    size_t size = textures[@1].allocatedSize;
    assert(size && live == size && pending.bytes == size);
    u.id = 2;
    live = gpu->live_bytes - size + 1;
    assert(patch(textures, &u, &live, &pending, cb) == IV_LIMIT);
    --live;
    pending.bytes = live + 1;
    assert(patch(textures, &u, &live, &pending, cb) == IV_LIMIT);
    --pending.bytes;
    assert(patch(textures, &u, &live, &pending, cb) == IV_OK);
    assert(live == gpu->live_bytes && pending.bytes == gpu->live_bytes);
    u.format = IV_DROP;
    assert(patch(textures, &u, &live, &pending, cb) == IV_OK);
    assert(live == gpu->live_bytes - size && pending.bytes == gpu->live_bytes);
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
    @autoreleasepool {
      assert(level_tex(MTLPixelFormatBGRA8Unorm, 4096, 4096));
    }
    puts("oversize blur, aggregate scratch limit and release: ok");

    // Same-depth small-then-large group_alpha, growing animation with in-flight frames, and shrink-window release.
    {
      static float bl_inst[32][MB_INST];
      static uint8_t bl_pkt[65536];
      uint64_t bl_serial = 9000;
      const int BW = 3840, BH = 2160;
      const double LW = BW / 2.0, LH = BH / 2.0;
      assert(iv_gpu_bind(gpu, 41, 1) == IV_OK);
      id<MTLTexture> targets[IV_SLOTS];
      for (int s = 0; s < IV_SLOTS; s++) {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:BW height:BH mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        targets[s] = [dev newTextureWithDescriptor:td];
        assert(targets[s] != nil);
      }
      // (a) Still 3840x2160 under 128 MiB: small nested pair followed by full-window nested pair (0 refusals).
      for (int step = 0; step < 3; step++) @autoreleasepool {
        int n = 0;
        memset(bl_inst, 0, sizeof bl_inst);
        // background
        bl_inst[n][2] = (float)LW; bl_inst[n][3] = (float)LH; bl_inst[n][8] = bl_inst[n][9] = bl_inst[n][10] = 0.15f;
        bl_inst[n][11] = 1.0f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
        // small nested pair, then full-window nested pair
        const double boxes[2][4] = {{0.1 * LW, 0.1 * LH, 0.45 * LW, 0.45 * LH}, {0.0, 0.0, LW, LH}};
        for (int b = 0; b < 2; b++) {
          double x = boxes[b][0], y = boxes[b][1], w = boxes[b][2], h = boxes[b][3];
          double iw = w * 0.95, ih = h * 0.95;
          bl_inst[n][0] = (float)x; bl_inst[n][1] = (float)y; bl_inst[n][2] = (float)w; bl_inst[n][3] = (float)h;
          bl_inst[n][5] = 14.0f; bl_inst[n][6] = 1.0f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][1] = (float)y; bl_inst[n][2] = (float)w; bl_inst[n][3] = (float)h;
          bl_inst[n][4] = 12.0f; bl_inst[n][8] = 0.8f; bl_inst[n][9] = 0.5f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][1] = (float)y; bl_inst[n][2] = (float)iw; bl_inst[n][3] = (float)ih;
          bl_inst[n][5] = 14.0f; bl_inst[n][6] = 1.0f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][1] = (float)y; bl_inst[n][2] = (float)iw; bl_inst[n][3] = (float)ih;
          bl_inst[n][4] = 12.0f; bl_inst[n][8] = 0.8f; bl_inst[n][9] = 0.5f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][1] = (float)y; bl_inst[n][2] = (float)iw; bl_inst[n][3] = (float)ih;
          bl_inst[n][5] = 15.0f; bl_inst[n][6] = 1.0f; bl_inst[n][11] = 0.6f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][1] = (float)y; bl_inst[n][2] = (float)w; bl_inst[n][3] = (float)h;
          bl_inst[n][5] = 15.0f; bl_inst[n][6] = 1.0f; bl_inst[n][11] = 0.6f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
        }
        iv_frame fr = {.struct_size = sizeof fr, .abi_version = IV_WIRE_V1, .capabilities = IV_CAP_BACKDROP,
                       .flags = step == 0 ? FULL : IV_FULL_FRAME, .epoch = gpu->epoch, .surface = 41, .generation = 1,
                       .serial = ++bl_serial, .slot = (uint32_t)(step % IV_SLOTS), .atlas_generation = 1,
                       .width = BW, .height = BH, .scale = 2.0f, .logical_width = (float)LW, .logical_height = (float)LH,
                       .clear = {0, 0, 0, 1}, .instance_count = (uint32_t)n};
        size_t len = 0;
        assert(iv_wire_encode(&fr, bl_inst[0], (size_t)n * MB_INST, bl_pkt, sizeof bl_pkt, &len) == IV_OK);
        id<MTLCommandBuffer> cbuf = [gpu->queue commandBuffer];
        iv_gpu_pass pass = {.struct_size = sizeof pass, .backend = IV_GPU_METAL, .surface = 41, .slot = fr.slot,
                            .native.metal = {(__bridge void *)cbuf, (__bridge void *)targets[fr.slot], NULL}};
        iv_gpu_lease lease;
        assert(iv_gpu_encode(gpu, &pass, bl_pkt, len, &lease) == IV_OK);
        complete(cbuf);
        assert(iv_gpu_retire(gpu, &lease) == IV_OK);
      }
      // (b) Growing nested pair across 1/4 window area with 2 frames in flight (IV_SLOTS=3, 0 refusals).
      {
        id<MTLCommandBuffer> live_cb[IV_SLOTS] = {nil, nil, nil};
        iv_gpu_lease live_lease[IV_SLOTS];
        int live_used[IV_SLOTS] = {0, 0, 0};
        for (int t = 0; t < 12; t++) @autoreleasepool {
          int slot = t % IV_SLOTS;
          if (live_used[slot]) {
            [live_cb[slot] waitUntilCompleted];
            assert(live_cb[slot].status == MTLCommandBufferStatusCompleted);
            assert(iv_gpu_retire(gpu, &live_lease[slot]) == IV_OK);
            live_cb[slot] = nil;
            live_used[slot] = 0;
          }
          double p = 0.05 + 0.95 * (double)t / 11.0;
          double x = (1.0 - p) * LW, w = p * LW, iw = w * 0.95, ih = LH * 0.95;
          int n = 0;
          memset(bl_inst, 0, sizeof bl_inst);
          bl_inst[n][2] = (float)LW; bl_inst[n][3] = (float)LH; bl_inst[n][8] = bl_inst[n][9] = bl_inst[n][10] = 0.15f;
          bl_inst[n][11] = 1.0f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][2] = (float)w; bl_inst[n][3] = (float)LH;
          bl_inst[n][5] = 14.0f; bl_inst[n][6] = 1.0f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][2] = (float)w; bl_inst[n][3] = (float)LH;
          bl_inst[n][8] = 0.8f; bl_inst[n][9] = 0.5f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][2] = (float)iw; bl_inst[n][3] = (float)ih;
          bl_inst[n][5] = 14.0f; bl_inst[n][6] = 1.0f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][2] = (float)iw; bl_inst[n][3] = (float)ih;
          bl_inst[n][8] = 0.2f; bl_inst[n][9] = 0.7f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][2] = (float)iw; bl_inst[n][3] = (float)ih;
          bl_inst[n][5] = 15.0f; bl_inst[n][6] = 1.0f; bl_inst[n][11] = 0.6f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          bl_inst[n][0] = (float)x; bl_inst[n][2] = (float)w; bl_inst[n][3] = (float)LH;
          bl_inst[n][5] = 15.0f; bl_inst[n][6] = 1.0f; bl_inst[n][11] = 0.6f; bl_inst[n][18] = (float)LW; bl_inst[n][19] = (float)LH; n++;
          iv_frame fr = {.struct_size = sizeof fr, .abi_version = IV_WIRE_V1, .capabilities = IV_CAP_BACKDROP,
                         .flags = IV_FULL_FRAME, .epoch = gpu->epoch, .surface = 41, .generation = 1,
                         .serial = ++bl_serial, .slot = (uint32_t)slot, .atlas_generation = 1,
                         .width = BW, .height = BH, .scale = 2.0f, .logical_width = (float)LW, .logical_height = (float)LH,
                         .clear = {0, 0, 0, 1}, .instance_count = (uint32_t)n};
          size_t len = 0;
          assert(iv_wire_encode(&fr, bl_inst[0], (size_t)n * MB_INST, bl_pkt, sizeof bl_pkt, &len) == IV_OK);
          id<MTLCommandBuffer> cbuf = [gpu->queue commandBuffer];
          iv_gpu_pass pass = {.struct_size = sizeof pass, .backend = IV_GPU_METAL, .surface = 41, .slot = (uint32_t)slot,
                              .native.metal = {(__bridge void *)cbuf, (__bridge void *)targets[slot], NULL}};
          iv_result brc = iv_gpu_encode(gpu, &pass, bl_pkt, len, &live_lease[slot]);
          if (brc != IV_OK) {
            fprintf(stderr, "group_alpha grow t=%d slot=%d rc=%d\n", t, slot, (int)brc);
            assert(brc == IV_OK);
          }
          [cbuf commit];
          live_cb[slot] = cbuf;
          live_used[slot] = 1;
        }
        for (int s = 0; s < IV_SLOTS; s++) {
          if (live_used[s]) {
            [live_cb[s] waitUntilCompleted];
            assert(live_cb[s].status == MTLCommandBufferStatusCompleted);
            assert(iv_gpu_retire(gpu, &live_lease[s]) == IV_OK);
          }
        }
      }
      // (c) Window shrink releases all stale deeper layer textures (no 5K textures retained after shrinking to 1280x800).
      @autoreleasepool {
        MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
            width:1280 height:800 mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
        td.storageMode = MTLStorageModePrivate;
        id<MTLTexture> small_tgt = [dev newTextureWithDescriptor:td];
        int n = 0;
        memset(bl_inst, 0, sizeof bl_inst);
        bl_inst[n][2] = 640.0f; bl_inst[n][3] = 400.0f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = 640.0f; bl_inst[n][19] = 400.0f; n++;
        bl_inst[n][0] = 20.0f; bl_inst[n][1] = 20.0f; bl_inst[n][2] = 80.0f; bl_inst[n][3] = 40.0f;
        bl_inst[n][5] = 14.0f; bl_inst[n][6] = 1.0f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = 640.0f; bl_inst[n][19] = 400.0f; n++;
        bl_inst[n][0] = 20.0f; bl_inst[n][1] = 20.0f; bl_inst[n][2] = 80.0f; bl_inst[n][3] = 40.0f;
        bl_inst[n][8] = 0.8f; bl_inst[n][11] = 1.0f; bl_inst[n][18] = 640.0f; bl_inst[n][19] = 400.0f; n++;
        bl_inst[n][0] = 20.0f; bl_inst[n][1] = 20.0f; bl_inst[n][2] = 80.0f; bl_inst[n][3] = 40.0f;
        bl_inst[n][5] = 15.0f; bl_inst[n][6] = 1.0f; bl_inst[n][11] = 0.5f; bl_inst[n][18] = 640.0f; bl_inst[n][19] = 400.0f; n++;
        iv_frame fr = {.struct_size = sizeof fr, .abi_version = IV_WIRE_V1, .capabilities = IV_CAP_BACKDROP,
                       .flags = IV_FULL_FRAME, .epoch = gpu->epoch, .surface = 41, .generation = 1,
                       .serial = ++bl_serial, .slot = 0, .atlas_generation = 1,
                       .width = 1280, .height = 800, .scale = 2.0f, .logical_width = 640.0f, .logical_height = 400.0f,
                       .clear = {0, 0, 0, 1}, .instance_count = (uint32_t)n};
        size_t len = 0;
        assert(iv_wire_encode(&fr, bl_inst[0], (size_t)n * MB_INST, bl_pkt, sizeof bl_pkt, &len) == IV_OK);
        id<MTLCommandBuffer> cbuf = [gpu->queue commandBuffer];
        iv_gpu_pass pass = {.struct_size = sizeof pass, .backend = IV_GPU_METAL, .surface = 41, .slot = 0,
                            .native.metal = {(__bridge void *)cbuf, (__bridge void *)small_tgt, NULL}};
        iv_gpu_lease lease;
        assert(iv_gpu_encode(gpu, &pass, bl_pkt, len, &lease) == IV_OK);
        complete(cbuf);
        assert(iv_gpu_retire(gpu, &lease) == IV_OK);
        assert(bl_w == 1280 && bl_h == 800);
        assert(bl_tex[0] != nil && (int)bl_tex[0].width == 1280 && (int)bl_tex[0].height == 800);
        assert(bl_tex[1] == nil && bl_tex[2] == nil && bl_tex[3] == nil);
      }
      assert(iv_gpu_unbind(gpu, 41, 1) == IV_OK);
      for (int j = 0; j < MB_BLUR_LAYERS; ++j) bl_tex[j] = nil;
      bl_w = bl_h = 0;
      puts("group_alpha remote budget (same-depth, in-flight grow, window shrink): ok");
    }
  }
}

void iv_test_budget_raised(iv_gpu *gpu) {
  assert(gpu && gpu == service && gpu->live_bytes == 256U * 1024U * 1024U);
  @autoreleasepool {
    pass_error = IV_OK;
    // Two 6016x3384 8-bit blur intermediates (~155 MiB total) exceed 128 MiB but fit in 256 MiB.
    @autoreleasepool {
      ensure_blur_layer(0, 6016, 3384);
      ensure_blur_layer(1, 6016, 3384);
      assert(bl_tex[0] && bl_tex[1] && pass_error == IV_OK);
      for (int j = 0; j < MB_BLUR_LAYERS; ++j) bl_tex[j] = nil;
      bl_w = bl_h = 0;
    }

    // Aggregate scratch intermediates: 64 MiB + 80 MiB = 144 MiB (> 128 MiB) succeeds under 256 MiB,
    // while adding another 128 MiB (272 MiB > 256 MiB) is rejected with IV_LIMIT.
    @autoreleasepool {
      id<MTLTexture> a = level_tex(MTLPixelFormatRGBA16Float, 4096, 2048);
      id<MTLTexture> b = level_tex(MTLPixelFormatBGRA8Unorm, 5120, 4096);
      assert(a && b && pass_error == IV_OK);
      assert(!level_tex(MTLPixelFormatRGBA16Float, 4096, 4096));
      assert(pass_error == IV_LIMIT);
    }
    pass_error = IV_OK;
    puts("raised live_bytes (256 MiB) 6K blur and aggregate intermediate cap: ok");
  }
}
