// Manual 125k-strand instanced hair benchmark: remote device process.
// Invoked by guest_bench via packages/host_remote/tests/bench_hair/run.sh (not run in CI).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "iv_gpu.h"
#include "pion_gpu_host.h"

#ifdef IV_METAL_TEST_STATS
extern uint64_t iv_gpu_test_g3d_rt_mem_bytes(iv_gpu *gpu);
#endif

static uint8_t packet[IV_MAX_BYTES];
static uint8_t report_buf[IV_REPORT_MAX];

static uint32_t rd32(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint64_t rd64(const uint8_t *p) {
  return (uint64_t)rd32(p) | ((uint64_t)rd32(p + 4) << 32);
}

typedef struct {
  double gpu_ms;
  double dev_encode_ms;
  uint64_t rt_mem_bytes;
  uint32_t center_bgra;
  uint32_t report_len;
} bench_reply_hdr;

static double now_ms(void) {
  return CACurrentMediaTime() * 1000.0;
}

int main(int argc, char **argv) {
  @autoreleasepool {
    assert(argc == 3 || argc == 5);
    uint64_t epoch = strtoull(argv[1], NULL, 10);
    uint64_t gen = strtoull(argv[2], NULL, 10);
    uint32_t width = argc == 5 ? (uint32_t)strtoul(argv[3], NULL, 10) : 1280;
    uint32_t height = argc == 5 ? (uint32_t)strtoul(argv[4], NULL, 10) : 720;
    assert(width > 0 && height > 0 && width <= IV_MAX_SIDE && height <= IV_MAX_SIDE);

    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    assert(device != nil);
    id<MTLCommandQueue> queue = [device newCommandQueue];
    assert(queue != nil);

    uint32_t caps = IV_CAP_SHADER | IV_CAP_LAYER | IV_CAP_GPU3D;
    iv_gpu_device d = {
        .struct_size = sizeof(d),
        .abi_version = IV_WIRE_V2,
        .capabilities = caps,
        .backend = IV_GPU_METAL,
        .epoch = epoch,
        .native.metal = {(__bridge void *)device, (__bridge void *)queue},
        .gpu3d_api = pion_gpu_host_api_v1(),
    };
    iv_gpu *gpu = NULL;
    assert(iv_gpu_create(&d, &gpu) == IV_OK);
    uint64_t bound_gen = gen;
    assert(iv_gpu_bind(gpu, 1, bound_gen) == IV_OK);

    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:width
                                                                                   height:height
                                                                                mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> target = [device newTextureWithDescriptor:desc];
    assert(target != nil);

    uint32_t n = 0;
    while (fread(&n, sizeof(n), 1, stdin) == 1) @autoreleasepool {
      assert(n <= sizeof(packet));
      assert(fread(packet, 1, n, stdin) == n);
      uint32_t surf = rd32(packet + 32);
      uint64_t pgen = rd64(packet + 40);
      uint32_t pw = rd32(packet + 76);
      uint32_t ph = rd32(packet + 80);
      assert(surf == 1 && pw == width && ph == height);
      if (bound_gen != pgen) {
        if (bound_gen) assert(iv_gpu_unbind(gpu, 1, bound_gen) == IV_OK);
        assert(iv_gpu_bind(gpu, 1, pgen) == IV_OK);
        bound_gen = pgen;
      }

      id<MTLCommandBuffer> cb = [queue commandBuffer];
      iv_gpu_pass pass = {
          .struct_size = sizeof(pass),
          .backend = IV_GPU_METAL,
          .surface = surf,
          .native.metal = {(__bridge void *)cb, (__bridge void *)target, NULL},
      };
      iv_gpu_lease lease;
      double t0 = now_ms();
      iv_result rc = iv_gpu_encode(gpu, &pass, packet, n, &lease);
      double t1 = now_ms();
      if (rc != IV_OK) {
        fprintf(stderr, "device_bench: iv_gpu_encode failed rc=%d\n", rc);
        return 1;
      }
      [cb commit];
      [cb waitUntilCompleted];
      assert(cb.status == MTLCommandBufferStatusCompleted);
      double gpu_ms = (cb.GPUEndTime > cb.GPUStartTime) ? (cb.GPUEndTime - cb.GPUStartTime) * 1000.0 : 0.0;

      uint32_t center_bgra = 0;
      [target getBytes:&center_bgra bytesPerRow:4 fromRegion:MTLRegionMake2D(width / 2, height / 2, 1, 1) mipmapLevel:0];

      assert(iv_gpu_retire(gpu, &lease) == IV_OK);
      uint32_t rep_len = (uint32_t)iv_gpu_take_report(gpu, report_buf, sizeof(report_buf));
      if (rep_len >= IV_REPORT_HEADER_BYTES) {
        uint32_t emit = 0;
        for (uint32_t i = 0, count = rd32(report_buf + 4); i < count; ++i)
          emit += rd32(report_buf + IV_REPORT_HEADER_BYTES + i * IV_REPORT_RECORD_BYTES) != IV_OP_G3D_PIPELINE_READY;
        if (emit != 0) {
          fprintf(stderr, "device_bench: unexpected %u op failures in report!\n", emit);
          return 2;
        }
      }
      uint64_t rt_mem = 0;
#ifdef IV_METAL_TEST_STATS
      rt_mem = iv_gpu_test_g3d_rt_mem_bytes(gpu);
#endif

      bench_reply_hdr hdr = {
          .gpu_ms = gpu_ms,
          .dev_encode_ms = t1 - t0,
          .rt_mem_bytes = rt_mem,
          .center_bgra = center_bgra,
          .report_len = rep_len,
      };
      assert(fwrite(&hdr, sizeof(hdr), 1, stdout) == 1);
      if (rep_len > 0) assert(fwrite(report_buf, 1, rep_len, stdout) == rep_len);
      fflush(stdout);
    }

    assert(iv_gpu_unbind(gpu, 1, bound_gen) == IV_OK);
    iv_gpu_destroy(gpu);
  }
  return 0;
}
