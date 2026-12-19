// Metal ARC lifetime test for `gpu3d_exec.h`: verifies that sampling a host MTLTexture in a 3D
// pass wraps it transiently and destroys the wrapper synchronously before `mb_gpu3d_exec_pass`
// returns, so releasing the host's strong reference and waiting for Metal to drop the command
// buffer deallocates the MTLTexture (`weak_in == nil`). Command-buffer release (`weak_cb`) is
// measured and printed for diagnostics only (not asserted).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include "gpu3d_exec.h"
#include "pion_gpu_host.h"
#include <assert.h>
#include <stdio.h>
#include <unistd.h>

// Compile-time ABI parity checks between `gpu3d_exec.h` mirrors and `pion_gpu_host.h`.
#define ABI_CHECK_FIELD(T1, F1, T2, F2) \
  _Static_assert(offsetof(T1, F1) == offsetof(T2, F2), #T1 "." #F1 " offset mismatch")

_Static_assert(sizeof(mb_gpu3d_host_device) == sizeof(pion_gpu_host_device), "host_device size");
ABI_CHECK_FIELD(mb_gpu3d_host_device, struct_size, pion_gpu_host_device, struct_size);
ABI_CHECK_FIELD(mb_gpu3d_host_device, backend, pion_gpu_host_device, backend);
ABI_CHECK_FIELD(mb_gpu3d_host_device, device, pion_gpu_host_device, device);
ABI_CHECK_FIELD(mb_gpu3d_host_device, context, pion_gpu_host_device, context);

_Static_assert(sizeof(mb_gpu3d_host_texture) == sizeof(pion_gpu_host_texture), "host_texture size");
ABI_CHECK_FIELD(mb_gpu3d_host_texture, struct_size, pion_gpu_host_texture, struct_size);
ABI_CHECK_FIELD(mb_gpu3d_host_texture, texture, pion_gpu_host_texture, texture);
ABI_CHECK_FIELD(mb_gpu3d_host_texture, w, pion_gpu_host_texture, w);
ABI_CHECK_FIELD(mb_gpu3d_host_texture, h, pion_gpu_host_texture, h);
ABI_CHECK_FIELD(mb_gpu3d_host_texture, fmt, pion_gpu_host_texture, fmt);
ABI_CHECK_FIELD(mb_gpu3d_host_texture, levels, pion_gpu_host_texture, levels);

_Static_assert(sizeof(mb_gpu3d_host_caps) == sizeof(pion_gpu_host_caps), "host_caps size");
ABI_CHECK_FIELD(mb_gpu3d_host_caps, struct_size, pion_gpu_host_caps, struct_size);
ABI_CHECK_FIELD(mb_gpu3d_host_caps, max_texture_dim, pion_gpu_host_caps, max_texture_dim);
ABI_CHECK_FIELD(mb_gpu3d_host_caps, msaa_4x, pion_gpu_host_caps, msaa_4x);
ABI_CHECK_FIELD(mb_gpu3d_host_caps, float_targets, pion_gpu_host_caps, float_targets);
ABI_CHECK_FIELD(mb_gpu3d_host_caps, float_msaa, pion_gpu_host_caps, float_msaa);
ABI_CHECK_FIELD(mb_gpu3d_host_caps, depth_resolve_4x, pion_gpu_host_caps, depth_resolve_4x);
ABI_CHECK_FIELD(mb_gpu3d_host_caps, bgra8_targets, pion_gpu_host_caps, bgra8_targets);

_Static_assert(sizeof(mb_gpu3d_host_api) == sizeof(pion_gpu_host_api), "host_api size");
ABI_CHECK_FIELD(mb_gpu3d_host_api, struct_size, pion_gpu_host_api, struct_size);
ABI_CHECK_FIELD(mb_gpu3d_host_api, version, pion_gpu_host_api, version);
ABI_CHECK_FIELD(mb_gpu3d_host_api, backend_name, pion_gpu_host_api, backend_name);
ABI_CHECK_FIELD(mb_gpu3d_host_api, free_fn, pion_gpu_host_api, free);
ABI_CHECK_FIELD(mb_gpu3d_host_api, device_adopt, pion_gpu_host_api, device_adopt);
ABI_CHECK_FIELD(mb_gpu3d_host_api, device_caps, pion_gpu_host_api, device_caps);
ABI_CHECK_FIELD(mb_gpu3d_host_api, device_close, pion_gpu_host_api, device_close);
ABI_CHECK_FIELD(mb_gpu3d_host_api, buffer_new, pion_gpu_host_api, buffer_new);
ABI_CHECK_FIELD(mb_gpu3d_host_api, buffer_update, pion_gpu_host_api, buffer_update);
ABI_CHECK_FIELD(mb_gpu3d_host_api, buffer_destroy, pion_gpu_host_api, buffer_destroy);
ABI_CHECK_FIELD(mb_gpu3d_host_api, texture_new, pion_gpu_host_api, texture_new);
ABI_CHECK_FIELD(mb_gpu3d_host_api, texture_wrap, pion_gpu_host_api, texture_wrap);
ABI_CHECK_FIELD(mb_gpu3d_host_api, texture_destroy, pion_gpu_host_api, texture_destroy);
ABI_CHECK_FIELD(mb_gpu3d_host_api, sampler_new, pion_gpu_host_api, sampler_new);
ABI_CHECK_FIELD(mb_gpu3d_host_api, sampler_destroy, pion_gpu_host_api, sampler_destroy);
ABI_CHECK_FIELD(mb_gpu3d_host_api, rt_new_ex, pion_gpu_host_api, rt_new_ex);
ABI_CHECK_FIELD(mb_gpu3d_host_api, rt_wrap, pion_gpu_host_api, rt_wrap);
ABI_CHECK_FIELD(mb_gpu3d_host_api, rt_texture, pion_gpu_host_api, rt_texture);
ABI_CHECK_FIELD(mb_gpu3d_host_api, rt_depth_texture, pion_gpu_host_api, rt_depth_texture);
ABI_CHECK_FIELD(mb_gpu3d_host_api, rt_size, pion_gpu_host_api, rt_size);
ABI_CHECK_FIELD(mb_gpu3d_host_api, rt_destroy, pion_gpu_host_api, rt_destroy);
ABI_CHECK_FIELD(mb_gpu3d_host_api, pipeline_new, pion_gpu_host_api, pipeline_new);
ABI_CHECK_FIELD(mb_gpu3d_host_api, pipelines_new, pion_gpu_host_api, pipelines_new);
ABI_CHECK_FIELD(mb_gpu3d_host_api, pipeline_destroy, pion_gpu_host_api, pipeline_destroy);
ABI_CHECK_FIELD(mb_gpu3d_host_api, render_pass_host, pion_gpu_host_api, render_pass_host);
#undef ABI_CHECK_FIELD

static id<MTLTexture> g_temp_in_tex = nil;

static int lookup_temp_tex(void *ctx, int32_t tid, mb_gpu3d_host_texture *out) {
  (void)ctx;
  if (tid == 42 && g_temp_in_tex) {
    out->struct_size = (uint32_t)sizeof(*out);
    out->texture = (__bridge void *)g_temp_in_tex;
    out->w = (int)g_temp_in_tex.width;
    out->h = (int)g_temp_in_tex.height;
    out->fmt = MB_GPU3D_FMT_BGRA8_UNORM;
    out->levels = (int)g_temp_in_tex.mipmapLevelCount;
    return 1;
  }
  return 0;
}

static void put_i32(uint8_t *buf, size_t *off, int32_t v) {
  memcpy(buf + *off, &v, 4);
  *off += 4;
}

static void put_str(uint8_t *buf, size_t *off, const char *s) {
  int32_t n = (int32_t)strlen(s);
  put_i32(buf, off, n);
  if (n > 0) {
    memcpy(buf + *off, s, (size_t)n);
    *off += (size_t)n;
  }
}

int main(void) {
  @autoreleasepool {
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
    if (!dev) {
      printf("gpu3d_tex_lifetime_test: skipped (no Metal device)\n");
      return 0;
    }
    id<MTLCommandQueue> q = [dev newCommandQueue];
    mb_gpu3d_exec ex;
    memset(&ex, 0, sizeof(ex));
    const mb_gpu3d_host_api *api = (const mb_gpu3d_host_api *)pion_gpu_host_api_v1();
    assert(mb_gpu3d_exec_init(&ex, api, MB_GPU3D_HOST_METAL, (__bridge void *)dev, NULL, MB_GPU3D_FMT_BGRA8_UNORM,
                              12582912) == 1);

    static const char *kMsl =
        "#include <metal_stdlib>\n"
        "using namespace metal;\n"
        "struct VIn { float2 p [[attribute(0)]]; };\n"
        "struct VOut { float4 pos [[position]]; float2 uv; };\n"
        "vertex VOut vs(VIn in [[stage_in]]) { VOut o; o.pos = float4(in.p, 0, 1); o.uv = in.p * 0.5 + 0.5; return o; }\n"
        "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
        "  return t.sample(s, in.uv);\n"
        "}\n";
    uint8_t pdesc[2048];
    size_t poff = 0;
    put_str(pdesc, &poff, "");
    put_str(pdesc, &poff, "");
    put_str(pdesc, &poff, kMsl);
    put_str(pdesc, &poff, "vs");
    put_str(pdesc, &poff, "fs");
    put_i32(pdesc, &poff, 0); // n_ub
    put_i32(pdesc, &poff, 1); // n_tb
    put_i32(pdesc, &poff, 0); put_i32(pdesc, &poff, 0); put_str(pdesc, &poff, "t");
    put_i32(pdesc, &poff, 8); // stride
    put_i32(pdesc, &poff, 1); // n_attrs
    put_i32(pdesc, &poff, 0); put_i32(pdesc, &poff, 1); put_i32(pdesc, &poff, 0); // loc=0 Float32x2 off=0
    put_i32(pdesc, &poff, MB_GPU3D_FMT_RGBA8_UNORM); // color_format (mapped to BGRA8)
    put_i32(pdesc, &poff, 0); // has_depth
    put_i32(pdesc, &poff, 1); // sample_count
    put_i32(pdesc, &poff, 0); // topo
    put_i32(pdesc, &poff, 0); // cull
    put_i32(pdesc, &poff, 0); // front
    put_i32(pdesc, &poff, 0); put_i32(pdesc, &poff, 0); put_i32(pdesc, &poff, 0); // depth
    put_i32(pdesc, &poff, 0); put_i32(pdesc, &poff, 1); put_i32(pdesc, &poff, 0); put_i32(pdesc, &poff, 0);
    put_i32(pdesc, &poff, 1); put_i32(pdesc, &poff, 0); put_i32(pdesc, &poff, 0); // blend

    float tri[6] = {-1.0f, -1.0f, 1.0f, -1.0f, 0.0f, 1.0f};
    assert(mb_gpu3d_exec_buffer_create(&ex, 1, 0, tri, sizeof(tri)) == 1);
    assert(mb_gpu3d_exec_sampler_create(&ex, 1, 0, 0, 0, 0, 0) == 1);
    assert(mb_gpu3d_exec_pipeline_create(&ex, 1, pdesc, (int64_t)poff) == 1);

    uint8_t pass[128];
    memset(pass, 0, sizeof(pass));
    size_t off = 0;
    put_i32(pass, &off, 1); off += 16; // clear_color
    put_i32(pass, &off, 0); off += 4;  // clear_depth
    put_i32(pass, &off, 0); put_i32(pass, &off, 0); put_i32(pass, &off, 16); put_i32(pass, &off, 16);
    put_i32(pass, &off, 1); // n_draws
    put_i32(pass, &off, 1); // pipe_id
    put_i32(pass, &off, 1); // n_vb
    put_i32(pass, &off, 1); // vb_id
    put_i32(pass, &off, 0); put_i32(pass, &off, 0); // ib
    put_i32(pass, &off, 3); put_i32(pass, &off, 0); put_i32(pass, &off, 1); // count, first, inst
    put_i32(pass, &off, 0); // n_u
    put_i32(pass, &off, 1); // n_t
    put_i32(pass, &off, 0); put_i32(pass, &off, 0); put_i32(pass, &off, 42); put_i32(pass, &off, 1);
    put_i32(pass, &off, 0); off += 16; // scissor

    __weak id<MTLTexture> weak_in = nil;
    __weak id<MTLCommandBuffer> weak_cb = nil;
    @autoreleasepool {
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:16
                                                                                   height:16
                                                                                mipmapped:NO];
      td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
      td.storageMode = MTLStorageModePrivate;
      id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
      g_temp_in_tex = [dev newTextureWithDescriptor:td];
      weak_in = g_temp_in_tex;

      mb_gpu3d_host_texture hdst = { (uint32_t)sizeof(hdst), (__bridge void *)dst, 16, 16, MB_GPU3D_FMT_BGRA8_UNORM, 1 };
      id<MTLCommandBuffer> cb = [q commandBuffer];
      weak_cb = cb;
      assert(mb_gpu3d_exec_pass(&ex, 1, &hdst, 1, MB_GPU3D_FMT_NONE, 1, pass, (int64_t)off, lookup_temp_tex, NULL,
                                (__bridge void *)cb) == 1);
      [cb commit];
      [cb waitUntilCompleted];
      g_temp_in_tex = nil;
    }

    // `waitUntilCompleted` can wake before Metal's internal completion queue releases its
    // reference to the command buffer (and the textures it retains via `retainedReferences`).
    // Wait with a bounded timeout and assert the texture deallocates; command-buffer release
    // is measured and printed for diagnostics only (not asserted).
    int waited_ms = 0;
    int tex_waited_ms = -1;
    int cb_waited_ms = -1;
    while (waited_ms < 2000) {
      if (tex_waited_ms < 0 && weak_in == nil) tex_waited_ms = waited_ms;
      if (cb_waited_ms < 0 && weak_cb == nil) cb_waited_ms = waited_ms;
      if (tex_waited_ms >= 0 && cb_waited_ms >= 0) break;
      usleep(1000);
      waited_ms++;
    }
    if (tex_waited_ms < 0 && weak_in == nil) tex_waited_ms = waited_ms;
    if (cb_waited_ms < 0 && weak_cb == nil) cb_waited_ms = waited_ms;
    printf("gpu3d_tex_lifetime_test: weak_in_nil=%d tex_waited_ms=%d weak_cb_nil=%d cb_waited_ms=%d\n",
           weak_in == nil ? 1 : 0, tex_waited_ms >= 0 ? tex_waited_ms : waited_ms,
           weak_cb == nil ? 1 : 0, cb_waited_ms >= 0 ? cb_waited_ms : waited_ms);
    assert(weak_in == nil);

    mb_gpu3d_exec_reset(&ex);
    printf("gpu3d_tex_lifetime_test: OK\n");
    return 0;
  }
}
