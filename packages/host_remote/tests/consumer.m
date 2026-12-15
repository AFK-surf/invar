#import <Metal/Metal.h>
#include <CommonCrypto/CommonDigest.h>
#include <assert.h>
#include "../../host/remote/iv_gpu.h"

enum { W = 384, H = 256 };
static uint8_t packet[IV_MAX_BYTES], pixels[H][W][4];

int main(int argc, char **argv) {
  @autoreleasepool {
    assert(argc == 3);
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    id<MTLCommandQueue> queue = [device newCommandQueue];
    iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V1, .backend = IV_GPU_METAL,
      .epoch = strtoull(argv[1], NULL, 10), .native.metal = {(__bridge void *)device, (__bridge void *)queue}};
    iv_gpu *gpu;
    assert(iv_gpu_create(&d, &gpu) == IV_OK);
    assert(iv_gpu_bind(gpu, 1, strtoull(argv[2], NULL, 10)) == IV_OK);
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
        width:W height:H mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = [device newTextureWithDescriptor:desc];
    uint32_t n;
    int after_drop = 0;
    while (fread(&n, sizeof(n), 1, stdin)) @autoreleasepool {
      assert(n <= sizeof(packet) && fread(packet, 1, n, stdin) == n);
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      iv_gpu_pass pass = {.struct_size = sizeof(pass), .backend = IV_GPU_METAL, .surface = 1,
                          .native.metal = {(__bridge void *)cb, (__bridge void *)target, NULL}};
      iv_gpu_lease lease;
      iv_result rc = iv_gpu_encode(gpu, &pass, packet, n, &lease);
      if (rc != IV_OK) fprintf(stderr, "GPU encode rc=%d\n", rc);
      assert(rc == IV_OK);
      [cb commit];
      [cb waitUntilCompleted];
      assert(cb.status == MTLCommandBufferStatusCompleted);
      [target getBytes:pixels bytesPerRow:W * 4 fromRegion:MTLRegionMake2D(0, 0, W, H) mipmapLevel:0];
      int ink = 0;
      for (int y = 0; y < 88; y++) for (int x = 0; x < 240; x++)
        ink += pixels[y][x][0] > 64 && pixels[y][x][1] > 64 && pixels[y][x][2] > 64;
      fprintf(stderr, "pixels ink=%d red=%d green=%d blue=%d\n", ink, pixels[46][290][2],
              pixels[180][40][1], pixels[218][40][0]);
      fprintf(stderr, "glass red=%d outside clip green=%d\n", pixels[190][220][2], pixels[248][40][1]);
      int moved = after_drop;
      assert(ink > 80 && pixels[180][40][!moved] > 200 && pixels[218][40][moved] > 200);
      assert(pixels[190][220][2] > 20 && pixels[248][40][1] == 0);
      if (lease.epoch == 2 && pixels[46][290][2] == 0) after_drop = 1;
      uint8_t reply[33];
      CC_SHA256(pixels, sizeof(pixels), reply);
      reply[32] = pixels[46][290][2];
      assert(iv_gpu_retire(gpu, &lease) == IV_OK);
      assert(fwrite(reply, 1, sizeof(reply), stdout) == sizeof(reply));
      fflush(stdout);
    }
    assert(feof(stdin) && iv_gpu_destroy(gpu) == IV_OK);
  }
}
