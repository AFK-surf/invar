// Manual 125k-strand instanced hair benchmark: standalone executor pass-only baseline.
// Measures single-process mb_gpu3d_exec_pass GPU time (3D pass + MSAA resolve only, no 2D composite).
// Run via: bash packages/host_remote/tests/bench_hair/run.sh [width height]
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "gpu3d_exec.h"
#include "pion_gpu_host.h"

static const char *kHairMSL =
    "#include <metal_stdlib>\n"
    "using namespace metal;\n"
    "struct Uniforms { float4 params; };\n"
    "struct VIn {\n"
    "  float2 seg_side [[attribute(0)]];\n"
    "  float4 root_len [[attribute(1)]];\n"
    "  float4 dir_phase [[attribute(2)]];\n"
    "};\n"
    "struct VOut {\n"
    "  float4 pos [[position]];\n"
    "  float t;\n"
    "  float shade;\n"
    "  float hue;\n"
    "};\n"
    "vertex VOut hair_vs(VIn in [[stage_in]], constant Uniforms &u [[buffer(0)]]) {\n"
    "  float t = in.seg_side.x;\n"
    "  float side = in.seg_side.y;\n"
    "  float3 root = in.root_len.xyz;\n"
    "  float len = in.root_len.w;\n"
    "  float3 dir = normalize(in.dir_phase.xyz);\n"
    "  float phase = in.dir_phase.w;\n"
    "  float time = u.params.x;\n"
    "  float aspect = u.params.y;\n"
    "  float bend = t * t;\n"
    "  float sway_x = sin(time * 2.4 + phase + root.x * 3.1) * 0.14 * bend;\n"
    "  float sway_y = cos(time * 1.9 + phase * 1.3 + root.z * 2.7) * 0.06 * bend;\n"
    "  float3 p = root + dir * (len * t) + float3(sway_x, sway_y - 0.18 * bend, 0.0);\n"
    "  float3 view_pos = p - float3(0.0, 0.0, 2.35);\n"
    "  float inv_z = 1.0 / max(0.35, -view_pos.z);\n"
    "  float2 ndc = float2(view_pos.x * 1.65 * inv_z / aspect, view_pos.y * 1.65 * inv_z);\n"
    "  float width = (0.0042 * (1.0 - 0.72 * t)) * inv_z;\n"
    "  float2 perp = normalize(float2(-dir.y, dir.x + 0.001));\n"
    "  ndc += perp * (side * width / float2(aspect, 1.0));\n"
    "  float depth = clamp((-view_pos.z - 0.5) / 4.0, 0.0, 1.0);\n"
    "  VOut o;\n"
    "  o.pos = float4(ndc, depth, 1.0);\n"
    "  o.t = t;\n"
    "  o.shade = clamp(0.45 + 0.55 * dot(normalize(dir + float3(0.2, 0.6, 0.8)), float3(0.3, 0.7, 0.65)), 0.15, 1.0);\n"
    "  o.hue = fract(phase * 0.15915494);\n"
    "  return o;\n"
    "}\n"
    "fragment float4 hair_fs(VOut in [[stage_in]]) {\n"
    "  float3 root_col = float3(0.16, 0.10, 0.07);\n"
    "  float3 tip_col = mix(float3(0.76, 0.50, 0.28), float3(0.92, 0.74, 0.48), in.hue);\n"
    "  float spec = pow(max(0.0, 1.0 - abs(in.t - 0.55) * 2.4), 3.0) * 0.28;\n"
    "  float3 c = mix(root_col, tip_col, in.t) * in.shade + float3(spec);\n"
    "  return float4(c, 1.0);\n"
    "}\n";

typedef struct {
  uint8_t buf[8192];
  size_t len;
} BinBuf;

static void b_i32(BinBuf *b, int32_t v) { memcpy(b->buf + b->len, &v, 4); b->len += 4; }
static void b_f32(BinBuf *b, float v) { memcpy(b->buf + b->len, &v, 4); b->len += 4; }
static void b_str(BinBuf *b, const char *s) {
  size_t n = strlen(s);
  b_i32(b, (int32_t)n);
  memcpy(b->buf + b->len, s, n);
  b->len += n;
}

static int cmp_double(const void *a, const void *b) {
  double da = *(const double *)a, db = *(const double *)b;
  return (da > db) - (da < db);
}
static double pct(const double *sorted, int n, double p) {
  double pos = (p / 100.0) * (double)(n - 1);
  int lo = (int)floor(pos), hi = (lo + 1 < n) ? lo + 1 : n - 1;
  double frac = pos - (double)lo;
  return sorted[lo] * (1.0 - frac) + sorted[hi] * frac;
}
static int no_tex_cb(void *ctx, int32_t tex_id, mb_gpu3d_host_texture *out) { return 0; }

int main(int argc, char **argv) {
  @autoreleasepool {
    enum { kStrands = 125000, kSegs = 4, kFrames = 300 };
    int width = argc >= 3 ? atoi(argv[1]) : 1280;
    int height = argc >= 3 ? atoi(argv[2]) : 720;
    assert(width > 0 && height > 0);

    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    assert(dev != nil);
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    assert(queue != nil);

    mb_gpu3d_exec ex;
    memset(&ex, 0, sizeof(ex));
    assert(mb_gpu3d_exec_init(&ex, (const mb_gpu3d_host_api *)pion_gpu_host_api_v1(),
                              MB_GPU3D_HOST_METAL, (__bridge void *)dev, NULL,
                              MB_GPU3D_FMT_BGRA8_UNORM, 12582912));

    float rib[10 * 2];
    for (int s = 0; s <= kSegs; ++s) {
      float t = (float)s / (float)kSegs;
      rib[s * 4 + 0] = t; rib[s * 4 + 1] = -1.0f;
      rib[s * 4 + 2] = t; rib[s * 4 + 3] = 1.0f;
    }
    uint16_t idx[24];
    for (int s = 0; s < kSegs; ++s) {
      uint16_t v0 = (uint16_t)(s * 2), v1 = v0 + 1, v2 = v0 + 2, v3 = v0 + 3;
      idx[s * 6 + 0] = v0; idx[s * 6 + 1] = v1; idx[s * 6 + 2] = v2;
      idx[s * 6 + 3] = v2; idx[s * 6 + 4] = v1; idx[s * 6 + 5] = v3;
    }
    float *inst = (float *)malloc((size_t)kStrands * 8 * sizeof(float));
    assert(inst != NULL);
    int64_t seed = 0x123456789ABCDEF1LL;
    const double golden = 2.399963229728653;
    for (int i = 0; i < kStrands; ++i) {
      seed = (int64_t)((uint64_t)seed * 6364136223846793005ULL + 1442695040888963407ULL);
      double r1 = (double)((seed >> 33) & 0xFFFFLL) / 65535.0;
      seed = (int64_t)((uint64_t)seed * 6364136223846793005ULL + 1442695040888963407ULL);
      double r2 = (double)((seed >> 33) & 0xFFFFLL) / 65535.0;
      double u = ((double)i + 0.5) / (double)kStrands;
      double y = 1.0 - 1.65 * u;
      double rad = sqrt(1.0 - y * y);
      double theta = (double)i * golden;
      double nx = cos(theta) * rad, nz = sin(theta) * rad, ny = y;
      inst[i * 8 + 0] = (float)(nx * 0.62);
      inst[i * 8 + 1] = (float)(ny * 0.62 + 0.05);
      inst[i * 8 + 2] = (float)(nz * 0.62);
      inst[i * 8 + 3] = (float)(0.24 + 0.14 * r1);
      inst[i * 8 + 4] = (float)nx;
      inst[i * 8 + 5] = (float)ny;
      inst[i * 8 + 6] = (float)nz;
      inst[i * 8 + 7] = (float)(r2 * 6.2831853);
    }
    float ub[4] = {0.0f, (float)width / (float)height, 0.0f, 0.0f};
    assert(mb_gpu3d_exec_buffer_create(&ex, 1, 0, (const uint8_t *)rib, sizeof(rib)));
    assert(mb_gpu3d_exec_buffer_create(&ex, 2, 0, (const uint8_t *)inst, (int64_t)kStrands * 32));
    assert(mb_gpu3d_exec_buffer_create(&ex, 3, 1, (const uint8_t *)idx, sizeof(idx)));
    assert(mb_gpu3d_exec_buffer_create(&ex, 4, 3, (const uint8_t *)ub, sizeof(ub)));

    BinBuf pipe = {0};
    b_str(&pipe, ""); b_str(&pipe, ""); b_str(&pipe, kHairMSL);
    b_str(&pipe, "hair_vs"); b_str(&pipe, "hair_fs");
    b_i32(&pipe, 1); b_i32(&pipe, 0); b_str(&pipe, "Uniforms");
    b_i32(&pipe, 0);
    b_i32(&pipe, 8); b_i32(&pipe, 3);
    b_i32(&pipe, 0); b_i32(&pipe, 1); b_i32(&pipe, 0);
    b_i32(&pipe, 1); b_i32(&pipe, 3); b_i32(&pipe, 0);
    b_i32(&pipe, 2); b_i32(&pipe, 3); b_i32(&pipe, 16);
    b_i32(&pipe, 0); b_i32(&pipe, 1); b_i32(&pipe, 4);
    b_i32(&pipe, 0); b_i32(&pipe, 0); b_i32(&pipe, 0);
    b_i32(&pipe, 1); b_i32(&pipe, 1); b_i32(&pipe, 2);
    b_i32(&pipe, 0); b_i32(&pipe, 1); b_i32(&pipe, 0); b_i32(&pipe, 0); b_i32(&pipe, 1); b_i32(&pipe, 0); b_i32(&pipe, 0);
    b_i32(&pipe, 0); b_f32(&pipe, 0.0f); b_f32(&pipe, 0.0f);
    b_i32(&pipe, 2); b_i32(&pipe, 8); b_i32(&pipe, 0); b_i32(&pipe, 32); b_i32(&pipe, 1);
    b_i32(&pipe, 0); b_i32(&pipe, 1); b_i32(&pipe, 1);
    assert(mb_gpu3d_exec_pipeline_create(&ex, 1, pipe.buf, (int64_t)pipe.len));

    BinBuf pass = {0};
    b_i32(&pass, 1); b_f32(&pass, 0.06f); b_f32(&pass, 0.07f); b_f32(&pass, 0.10f); b_f32(&pass, 1.0f);
    b_i32(&pass, 1); b_f32(&pass, 1.0f);
    b_i32(&pass, 0); b_i32(&pass, 0); b_i32(&pass, width); b_i32(&pass, height);
    b_i32(&pass, 1); b_i32(&pass, 1);
    b_i32(&pass, 2); b_i32(&pass, 1); b_i32(&pass, 2);
    b_i32(&pass, 3); b_i32(&pass, 0); b_i32(&pass, kSegs * 2 * 3); b_i32(&pass, 0); b_i32(&pass, kStrands);
    b_i32(&pass, 1); b_i32(&pass, 0); b_i32(&pass, 4);
    b_i32(&pass, 0);
    b_i32(&pass, 0); b_i32(&pass, 0); b_i32(&pass, 0); b_i32(&pass, 0); b_i32(&pass, 0);

    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:(NSUInteger)width
                                                                                 height:(NSUInteger)height
                                                                              mipmapped:NO];
    td.storageMode = MTLStorageModePrivate;
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> color = [dev newTextureWithDescriptor:td];
    assert(color != nil);
    mb_gpu3d_host_texture hdst = {(uint32_t)sizeof(hdst), (__bridge void *)color, width, height,
                                  MB_GPU3D_FMT_BGRA8_UNORM, 1};

    double gpu_ms[kFrames], encode_ms[kFrames];
    for (int f = 0; f < 20 + kFrames; ++f) @autoreleasepool {
      ub[0] = (float)f / 60.0f;
      assert(mb_gpu3d_exec_buffer_update(&ex, 4, 0, (const uint8_t *)ub, sizeof(ub)));
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      double t0 = CACurrentMediaTime() * 1000.0;
      assert(mb_gpu3d_exec_pass(&ex, 1, &hdst, f == 0 ? 1 : 0, MB_GPU3D_FMT_DEPTH32_FLOAT, 4,
                                pass.buf, (int64_t)pass.len, no_tex_cb, NULL, (__bridge void *)cb));
      double t1 = CACurrentMediaTime() * 1000.0;
      [cb commit];
      [cb waitUntilCompleted];
      assert(cb.status == MTLCommandBufferStatusCompleted);
      if (f >= 20) {
        int idx_f = f - 20;
        gpu_ms[idx_f] = (cb.GPUEndTime > cb.GPUStartTime) ? (cb.GPUEndTime - cb.GPUStartTime) * 1000.0 : 0.0;
        encode_ms[idx_f] = t1 - t0;
      }
    }
    uint64_t rt_mem = mb_gpu3d_exec_rt_mem_bytes(&ex);
    mb_gpu3d_exec_reset(&ex);
    free(inst);

    qsort(gpu_ms, kFrames, sizeof(double), cmp_double);
    qsort(encode_ms, kFrames, sizeof(double), cmp_double);
    int under_16 = 0;
    for (int f = 0; f < kFrames; ++f) if (gpu_ms[f] <= 16.6667) ++under_16;
    printf("standalone_hair_bench: strands=%d segs=%d tris=%d res=%dx%d msaa=4x depth=true frames=%d\n",
           kStrands, kSegs, kStrands * kSegs * 2, width, height, kFrames);
    printf("standalone_hair_bench: pass_only_gpu_ms p50=%.3f p95=%.3f max=%.3f under_16.67ms=%d/%d\n",
           pct(gpu_ms, kFrames, 50.0), pct(gpu_ms, kFrames, 95.0), gpu_ms[kFrames - 1], under_16, kFrames);
    printf("standalone_hair_bench: pass_encode_ms p50=%.3f p95=%.3f max=%.3f\n",
           pct(encode_ms, kFrames, 50.0), pct(encode_ms, kFrames, 95.0), encode_ms[kFrames - 1]);
    printf("standalone_hair_bench: rt_mem_bytes=%llu\n", (unsigned long long)rt_mem);
  }
  return 0;
}
