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
ABI_CHECK_FIELD(mb_gpu3d_host_api, pipeline_job_new, pion_gpu_host_api, pipeline_job_new);
ABI_CHECK_FIELD(mb_gpu3d_host_api, pipeline_job_run, pion_gpu_host_api, pipeline_job_run);
ABI_CHECK_FIELD(mb_gpu3d_host_api, pipeline_job_finish, pion_gpu_host_api, pipeline_job_finish);
ABI_CHECK_FIELD(mb_gpu3d_host_api, pipeline_job_drop, pion_gpu_host_api, pipeline_job_drop);
ABI_CHECK_FIELD(mb_gpu3d_host_api, gles3_batch_begin, pion_gpu_host_api, gles3_batch_begin);
ABI_CHECK_FIELD(mb_gpu3d_host_api, gles3_batch_end, pion_gpu_host_api, gles3_batch_end);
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

static size_t build_msl_pipe_desc(uint8_t *out, const char *msl, int32_t has_depth, int32_t samples,
                                  int32_t stride, int32_t vf, int32_t has_tex) {
  size_t o = 0;
  put_str(out, &o, "");
  put_str(out, &o, "");
  put_str(out, &o, msl);
  put_str(out, &o, "vs");
  put_str(out, &o, "fs");
  put_i32(out, &o, 0); // n_ub
  put_i32(out, &o, has_tex ? 1 : 0);
  if (has_tex) { put_i32(out, &o, 0); put_i32(out, &o, 0); put_str(out, &o, "d"); }
  put_i32(out, &o, stride);
  put_i32(out, &o, 1);
  put_i32(out, &o, 0); put_i32(out, &o, vf); put_i32(out, &o, 0);
  put_i32(out, &o, MB_GPU3D_FMT_RGBA8_UNORM);
  put_i32(out, &o, has_depth);
  put_i32(out, &o, samples);
  put_i32(out, &o, 0); put_i32(out, &o, 0); put_i32(out, &o, 0);
  put_i32(out, &o, has_depth ? 1 : 0);
  put_i32(out, &o, has_depth ? 1 : 0);
  put_i32(out, &o, has_depth ? 2 : 0); // LESS / NONE
  put_i32(out, &o, 0); put_i32(out, &o, 1); put_i32(out, &o, 0); put_i32(out, &o, 0);
  put_i32(out, &o, 1); put_i32(out, &o, 0); put_i32(out, &o, 0);
  return o;
}

typedef struct {
  __unsafe_unretained id<MTLTexture> a;
  __unsafe_unretained id<MTLTexture> a4;
} DsLookupCtx;

static int lookup_ds_tex(void *c, int32_t tid, mb_gpu3d_host_texture *out) {
  DsLookupCtx *sc = (DsLookupCtx *)c;
  id<MTLTexture> t = (tid == 12582912 + 1) ? sc->a : (tid == 12582912 + 2) ? sc->a4 : nil;
  if (!t) return 0;
  out->struct_size = (uint32_t)sizeof(*out);
  out->texture = (__bridge void *)t;
  out->w = (int)t.width;
  out->h = (int)t.height;
  out->fmt = MB_GPU3D_FMT_BGRA8_UNORM;
  out->levels = (int)t.mipmapLevelCount;
  return 1;
}

// Pipelines compiled aside: every worker waits at `aside_go` before it runs its job, and `aside_ended` counts the
// workers that let go of theirs, `aside_woken` the frames they asked for.
static dispatch_semaphore_t aside_go, aside_ended, aside_woken;
static char aside_said[1024];

static int aside_spawn(void (*fn)(void *arg), void *arg) {
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    dispatch_semaphore_wait(aside_go, DISPATCH_TIME_FOREVER);
    fn(arg);
    dispatch_semaphore_signal(aside_ended);
  });
  return 1;
}
static void aside_wake(void) { dispatch_semaphore_signal(aside_woken); }
static void aside_say(const char *line) { snprintf(aside_said, sizeof(aside_said), "%s", line); }

static void aside_wait(dispatch_semaphore_t s) {
  long late = dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, 60 * (int64_t)NSEC_PER_SEC));
  assert(late == 0);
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

    // ---- End-to-end Metal depth sampling (1x + 4x MSAA), invalidation, and batch pipelines ----
    // (twice: with pipelines made here, then with pipelines compiled aside)
    aside_go = dispatch_semaphore_create(0);
    aside_ended = dispatch_semaphore_create(0);
    aside_woken = dispatch_semaphore_create(0);
    for (int aside = 0; aside < 2; aside++) {
      memset(&ex, 0, sizeof(ex));
      if (aside) ex.ways = (mb_gpu3d_ways){aside_spawn, aside_wake, aside_say};
      assert(mb_gpu3d_exec_init(&ex, api, MB_GPU3D_HOST_METAL, (__bridge void *)dev, NULL,
                                MB_GPU3D_FMT_BGRA8_UNORM, 12582912) == 1);
      int32_t caps = mb_gpu3d_exec_caps_bits(&ex);
      assert((caps & MB_GPU3D_CAP_DEPTH_SAMPLE) != 0);

      static const char *kDepthWriteMsl =
          "#include <metal_stdlib>\n"
          "using namespace metal;\n"
          "struct VIn { float3 p [[attribute(0)]]; };\n"
          "struct VOut { float4 pos [[position]]; };\n"
          "vertex VOut vs(VIn in [[stage_in]]) { VOut o; o.pos = float4(in.p, 1.0); return o; }\n"
          "fragment float4 fs(VOut in [[stage_in]]) { return float4(1.0, 0.0, 0.0, 1.0); }\n";
      static const char *kDepthReadMsl =
          "#include <metal_stdlib>\n"
          "using namespace metal;\n"
          "struct VIn { float2 p [[attribute(0)]]; };\n"
          "struct VOut { float4 pos [[position]]; float2 uv; };\n"
          "vertex VOut vs(VIn in [[stage_in]]) {\n"
          "  VOut o; o.pos = float4(in.p, 0.0, 1.0); o.uv = float2(in.p.x * 0.5 + 0.5, 0.5 - in.p.y * 0.5); return o;\n"
          "}\n"
          "fragment float4 fs(VOut in [[stage_in]], depth2d<float> d [[texture(0)]], sampler s [[sampler(0)]]) {\n"
          "  float v = d.sample(s, in.uv);\n"
          "  return float4(v, v, v, 1.0);\n"
          "}\n";

      uint8_t d1[2048], d2[2048], d3[2048];
      size_t n1 = build_msl_pipe_desc(d1, kDepthWriteMsl, 1, 1, 12, 2 /* Float32x3 */, 0);
      size_t n2 = build_msl_pipe_desc(d2, kDepthWriteMsl, 1, 4, 12, 2 /* Float32x3 */, 0);
      size_t n3 = build_msl_pipe_desc(d3, kDepthReadMsl, 0, 1, 8, 1 /* Float32x2 */, 1);

      // Batch compile all 3 pipelines at once.
      uint8_t bframe[8192];
      size_t bf = 0;
      put_i32(bframe, &bf, 3);
      put_i32(bframe, &bf, (int32_t)n1); memcpy(bframe + bf, d1, n1); bf += n1;
      put_i32(bframe, &bf, (int32_t)n2); memcpy(bframe + bf, d2, n2); bf += n2;
      put_i32(bframe, &bf, (int32_t)n3); memcpy(bframe + bf, d3, n3); bf += n3;
      int32_t bids[3] = {10, 11, 12};
      if (!aside) {
        assert(mb_gpu3d_exec_pipelines_create_batch(&ex, bids, 3, bframe, (int64_t)bf) == 1);
      } else {
        // Released, or their device closed, before the compile began or while it may run: the worker ends by itself,
        // and what it made comes to nobody.
        assert(mb_gpu3d_exec_pipelines_start(&ex, bids, 3, bframe, (int64_t)bf) == 1);
        for (int i = 0; i < 3; i++) mb_gpu3d_exec_pipeline_destroy(&ex, bids[i]);
        for (int i = 0; i < 2; i++) {
          assert(mb_gpu3d_exec_pipelines_start(&ex, bids, 3, bframe, (int64_t)bf) == 1);
          if (i) {
            dispatch_semaphore_signal(aside_go);
            dispatch_semaphore_signal(aside_go);
            dispatch_semaphore_signal(aside_go);
          }
          mb_gpu3d_exec_reset(&ex);
          assert(mb_gpu3d_exec_pipeline_status(&ex, 10) == -1);
          assert(mb_gpu3d_exec_init(&ex, api, MB_GPU3D_HOST_METAL, (__bridge void *)dev, NULL,
                                    MB_GPU3D_FMT_BGRA8_UNORM, 12582912) == 1);
        }
        for (int i = 0; i < 3; i++) aside_wait(aside_ended);
        for (int i = 0; i < 3; i++) assert(mb_gpu3d_exec_pipeline_status(&ex, bids[i]) == -1);
        assert(ex.pipelines.count == 0 && ex.waiting.count == 0);
        // (the last may have ended before the reset)
        while (dispatch_semaphore_wait(aside_woken, DISPATCH_TIME_NOW) == 0) {
        }

        assert(mb_gpu3d_exec_pipelines_start(&ex, bids, 3, bframe, (int64_t)bf) == 1);
        for (int i = 0; i < 3; i++) assert(mb_gpu3d_exec_pipeline_status(&ex, bids[i]) == 0);
        dispatch_semaphore_signal(aside_go);
        aside_wait(aside_woken);
        aside_wait(aside_ended);
        for (int i = 0; i < 3; i++) assert(mb_gpu3d_exec_pipeline_status(&ex, bids[i]) == 1);
        assert(aside_said[0] == 0);
      }
      assert(ex.pipelines.count == 3);

      // Batch with a broken shader must fail cleanly with zero leaked pipelines.
      uint8_t dbad[2048];
      size_t nbad = build_msl_pipe_desc(dbad, "vertex void nope( { broken", 0, 1, 8, 1, 0);
      uint8_t bad_frame[8192];
      size_t bff = 0;
      put_i32(bad_frame, &bff, 2);
      put_i32(bad_frame, &bff, (int32_t)n1); memcpy(bad_frame + bff, d1, n1); bff += n1;
      put_i32(bad_frame, &bff, (int32_t)nbad); memcpy(bad_frame + bff, dbad, nbad); bff += nbad;
      int32_t bad_ids[2] = {20, 21};
      if (!aside) {
        assert(mb_gpu3d_exec_pipelines_create_batch(&ex, bad_ids, 2, bad_frame, (int64_t)bff) == 0);
      } else {
        // (a failure asks for a frame too, and says what the compiler said)
        assert(mb_gpu3d_exec_pipelines_start(&ex, bad_ids, 2, bad_frame, (int64_t)bff) == 1);
        assert(mb_gpu3d_exec_pipeline_status(&ex, 20) == 0);
        dispatch_semaphore_signal(aside_go);
        aside_wait(aside_woken);
        aside_wait(aside_ended);
        assert(mb_gpu3d_exec_pipeline_status(&ex, 20) == -1 && mb_gpu3d_exec_pipeline_status(&ex, 21) == -1);
        assert(strstr(aside_said, "3D pipeline 20: failed: ") == aside_said && strstr(aside_said, "nope"));
      }
      assert(ex.pipelines.count == 3);

      // Left half at z=0.25 (near), right half at z=0.75 (far).
      float verts_depth[36] = {
          -1.0f, -1.0f, 0.25f,  0.0f, -1.0f, 0.25f,  0.0f,  1.0f, 0.25f,
          -1.0f, -1.0f, 0.25f,  0.0f,  1.0f, 0.25f, -1.0f,  1.0f, 0.25f,
           0.0f, -1.0f, 0.75f,  1.0f, -1.0f, 0.75f,  1.0f,  1.0f, 0.75f,
           0.0f, -1.0f, 0.75f,  1.0f,  1.0f, 0.75f,  0.0f,  1.0f, 0.75f,
      };
      float quad_2d[12] = {-1.0f, -1.0f, 1.0f, -1.0f, 1.0f, 1.0f, -1.0f, -1.0f, 1.0f, 1.0f, -1.0f, 1.0f};
      assert(mb_gpu3d_exec_buffer_create(&ex, 1, 0, verts_depth, sizeof(verts_depth)) == 1);
      assert(mb_gpu3d_exec_buffer_create(&ex, 2, 0, quad_2d, sizeof(quad_2d)) == 1);
      assert(mb_gpu3d_exec_sampler_create(&ex, 1, 0, 0, 0, 0, 0) == 1);

      const int W = 32, H = 32;
      MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                    width:W
                                                                                   height:H
                                                                                mipmapped:NO];
      td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
      td.storageMode = MTLStorageModePrivate;
      id<MTLTexture> tex_a = [dev newTextureWithDescriptor:td];
      id<MTLTexture> tex_a4 = [dev newTextureWithDescriptor:td];
      id<MTLTexture> tex_out = [dev newTextureWithDescriptor:td];
      id<MTLTexture> tex_out4 = [dev newTextureWithDescriptor:td];

      __block DsLookupCtx ds_ctx = { tex_a, tex_a4 };
      mb_gpu3d_exec *exp = &ex;
      void (^run_readback_check)(id<MTLTexture>, int32_t, int32_t, int, id<MTLTexture>, int32_t, const char *) =
          ^(id<MTLTexture> src_t, int32_t src_lid, int32_t pipe_w, int samples,
            id<MTLTexture> dst_t, int32_t dst_lid, const char *label) {
        uint8_t p1[128], p2[128];
        memset(p1, 0, sizeof(p1));
        memset(p2, 0, sizeof(p2));
        size_t o1 = 0;
        put_i32(p1, &o1, 1); o1 += 16; // clear color 0
        put_i32(p1, &o1, 1); { float z = 1.0f; memcpy(p1 + o1, &z, 4); o1 += 4; }
        put_i32(p1, &o1, 0); put_i32(p1, &o1, 0); put_i32(p1, &o1, W); put_i32(p1, &o1, H);
        put_i32(p1, &o1, 1);
        put_i32(p1, &o1, pipe_w);
        put_i32(p1, &o1, 1); put_i32(p1, &o1, 1);
        put_i32(p1, &o1, 0); put_i32(p1, &o1, 0);
        put_i32(p1, &o1, 12); put_i32(p1, &o1, 0); put_i32(p1, &o1, 1);
        put_i32(p1, &o1, 0); put_i32(p1, &o1, 0);
        put_i32(p1, &o1, 0); o1 += 16;

        size_t o2 = 0;
        put_i32(p2, &o2, 1); o2 += 16;
        put_i32(p2, &o2, 0); o2 += 4;
        put_i32(p2, &o2, 0); put_i32(p2, &o2, 0); put_i32(p2, &o2, W); put_i32(p2, &o2, H);
        put_i32(p2, &o2, 1);
        put_i32(p2, &o2, 12);
        put_i32(p2, &o2, 1); put_i32(p2, &o2, 2);
        put_i32(p2, &o2, 0); put_i32(p2, &o2, 0);
        put_i32(p2, &o2, 6); put_i32(p2, &o2, 0); put_i32(p2, &o2, 1);
        put_i32(p2, &o2, 0);
        put_i32(p2, &o2, 1);
        put_i32(p2, &o2, 0); put_i32(p2, &o2, 0); put_i32(p2, &o2, 16777216 + src_lid); put_i32(p2, &o2, 1);
        put_i32(p2, &o2, 0); o2 += 16;

        mb_gpu3d_host_texture hs = {sizeof(hs), (__bridge void *)src_t, W, H, MB_GPU3D_FMT_BGRA8_UNORM, 1};
        mb_gpu3d_host_texture hd = {sizeof(hd), (__bridge void *)dst_t, W, H, MB_GPU3D_FMT_BGRA8_UNORM, 1};
        id<MTLCommandBuffer> cb = [q commandBuffer];
        assert(mb_gpu3d_exec_pass(exp, src_lid, &hs, 1, MB_GPU3D_FMT_DEPTH32_FLOAT, samples,
                                  p1, (int64_t)o1, lookup_ds_tex, &ds_ctx, (__bridge void *)cb) == 1);
        assert(mb_gpu3d_exec_pass(exp, dst_lid, &hd, 1, MB_GPU3D_FMT_NONE, 1,
                                  p2, (int64_t)o2, lookup_ds_tex, &ds_ctx, (__bridge void *)cb) == 1);
        id<MTLBuffer> rb = [dev newBufferWithLength:(NSUInteger)(W * H * 4) options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:dst_t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(W, H, 1) toBuffer:rb destinationOffset:0
           destinationBytesPerRow:(NSUInteger)(W * 4) destinationBytesPerImage:(NSUInteger)(W * H * 4)];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
          fprintf(stderr, "gpu3d_tex_lifetime_test: %s cb failed: status=%ld err=%s\n",
                  label, (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
          abort();
        }
        const uint8_t *px = (const uint8_t *)rb.contents;
        uint8_t left_v = px[(16 * W + 8) * 4];
        uint8_t right_v = px[(16 * W + 24) * 4];
        printf("gpu3d_tex_lifetime_test: %s left=%u right=%u\n", label, left_v, right_v);
        assert(left_v >= 58 && left_v <= 70);
        assert(right_v >= 185 && right_v <= 198);
        assert(left_v < right_v);
      };

      run_readback_check(tex_a, 1, 10, 1, tex_out, 3, "depth_sample_1x");
      if ((caps & MB_GPU3D_CAP_DEPTH_RESOLVE_4X) != 0) {
        run_readback_check(tex_a4, 2, 11, 4, tex_out4, 4, "depth_sample_4x_resolve");
      } else {
        printf("gpu3d_tex_lifetime_test: depth_sample_4x_resolve skipped (no cap)\n");
      }

      // Verify resize / overwrite / destroy invalidate depth sampling.
      uint8_t p_sample[128];
      memset(p_sample, 0, sizeof(p_sample));
      size_t os = 0;
      put_i32(p_sample, &os, 1); os += 16;
      put_i32(p_sample, &os, 0); os += 4;
      put_i32(p_sample, &os, 0); put_i32(p_sample, &os, 0); put_i32(p_sample, &os, W); put_i32(p_sample, &os, H);
      put_i32(p_sample, &os, 1);
      put_i32(p_sample, &os, 12);
      put_i32(p_sample, &os, 1); put_i32(p_sample, &os, 2);
      put_i32(p_sample, &os, 0); put_i32(p_sample, &os, 0);
      put_i32(p_sample, &os, 6); put_i32(p_sample, &os, 0); put_i32(p_sample, &os, 1);
      put_i32(p_sample, &os, 0);
      put_i32(p_sample, &os, 1);
      put_i32(p_sample, &os, 0); put_i32(p_sample, &os, 0); put_i32(p_sample, &os, 16777216 + 1); put_i32(p_sample, &os, 1);
      put_i32(p_sample, &os, 0); os += 16;
      mb_gpu3d_host_texture hdst3 = {sizeof(hdst3), (__bridge void *)tex_out, W, H, MB_GPU3D_FMT_BGRA8_UNORM, 1};

      // Switching layer 1 (same MTLTexture) from has_depth=true to has_depth=false rejects depth sampling.
      {
        uint8_t p_clear[64];
        memset(p_clear, 0, sizeof(p_clear));
        size_t oc = 0;
        put_i32(p_clear, &oc, 1); oc += 16; // clear_color
        put_i32(p_clear, &oc, 0); oc += 4;  // clear_depth
        put_i32(p_clear, &oc, 0); put_i32(p_clear, &oc, 0); put_i32(p_clear, &oc, W); put_i32(p_clear, &oc, H);
        put_i32(p_clear, &oc, 0); // n_draws = 0
        mb_gpu3d_host_texture ha = {sizeof(ha), (__bridge void *)tex_a, W, H, MB_GPU3D_FMT_BGRA8_UNORM, 1};
        id<MTLCommandBuffer> cb_nd = [q commandBuffer];
        assert(mb_gpu3d_exec_pass(&ex, 1, &ha, 0, MB_GPU3D_FMT_NONE, 1,
                                  p_clear, (int64_t)oc, lookup_ds_tex, &ds_ctx, (__bridge void *)cb_nd) == 1);
        [cb_nd commit];
        [cb_nd waitUntilCompleted];
        assert(cb_nd.status == MTLCommandBufferStatusCompleted);
        id<MTLCommandBuffer> cb_nd_rej = [q commandBuffer];
        assert(mb_gpu3d_exec_pass(&ex, 3, &hdst3, 0, MB_GPU3D_FMT_NONE, 1,
                                  p_sample, (int64_t)os, lookup_ds_tex, &ds_ctx, (__bridge void *)cb_nd_rej) == 0);
      }

      // Restore a live depth RT on layer 1 so the resize check below exercises metadata-mismatch eviction.
      run_readback_check(tex_a, 1, 10, 1, tex_out, 3, "depth_sample_1x_restored");

      // Simulate resize of layer 1 behind executor's back -> rejected & evicted.
      MTLTextureDescriptor *td_small = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:16 height:16 mipmapped:NO];
      td_small.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
      td_small.storageMode = MTLStorageModePrivate;
      id<MTLTexture> tex_small = [dev newTextureWithDescriptor:td_small];
      ds_ctx.a = tex_small;
      id<MTLCommandBuffer> cb_rej = [q commandBuffer];
      assert(mb_gpu3d_exec_pass(&ex, 3, &hdst3, 0, MB_GPU3D_FMT_NONE, 1,
                                p_sample, (int64_t)os, lookup_ds_tex, &ds_ctx, (__bridge void *)cb_rej) == 0);

      // Simulate upload_rgba / destroy invalidation of layer 2 -> rejected.
      if ((caps & MB_GPU3D_CAP_DEPTH_RESOLVE_4X) != 0) {
        mb_gpu3d_exec_invalidate_layer(&ex, 2);
        uint8_t p_s2[128];
        memcpy(p_s2, p_sample, os);
        int32_t d2 = 16777216 + 2;
        memcpy(p_s2 + os - 28, &d2, 4);
        assert(mb_gpu3d_exec_pass(&ex, 4, &hdst3, 0, MB_GPU3D_FMT_NONE, 1,
                                  p_s2, (int64_t)os, lookup_ds_tex, &ds_ctx, (__bridge void *)cb_rej) == 0);
      }
      mb_gpu3d_exec_reset(&ex);
    }

    // ---- Gap 1b: backend_name + standalone Gpu3dTexture (5 formats, CPU mipmaps, top-left, destroy/reset) ----
    {
      memset(&ex, 0, sizeof(ex));
      assert(mb_gpu3d_exec_init(&ex, api, MB_GPU3D_HOST_METAL, (__bridge void *)dev, NULL,
                                MB_GPU3D_FMT_BGRA8_UNORM, 12582912) == 1);
      char bname[32] = {0};
      int32_t bn = mb_gpu3d_exec_backend_name(&ex, bname, (int32_t)sizeof(bname));
      assert(bn == 5 && strcmp(bname, "metal") == 0);
      printf("gpu3d_tex_lifetime_test: backend_name=%s\n", bname);

      static const char *kTexSampleMsl =
          "#include <metal_stdlib>\n"
          "using namespace metal;\n"
          "struct VIn { float2 p [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
          "struct VOut { float4 pos [[position]]; float2 uv; };\n"
          "vertex VOut vs(VIn in [[stage_in]]) {\n"
          "  VOut o; o.pos = float4(in.p, 0.0, 1.0); o.uv = in.uv; return o;\n"
          "}\n"
          "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
          "  return t.sample(s, in.uv);\n"
          "}\n";
      static const char *kTexMip1Msl =
          "#include <metal_stdlib>\n"
          "using namespace metal;\n"
          "struct VIn { float2 p [[attribute(0)]]; float2 uv [[attribute(1)]]; };\n"
          "struct VOut { float4 pos [[position]]; float2 uv; };\n"
          "vertex VOut vs(VIn in [[stage_in]]) {\n"
          "  VOut o; o.pos = float4(in.p, 0.0, 1.0); o.uv = in.uv; return o;\n"
          "}\n"
          "fragment float4 fs(VOut in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) {\n"
          "  return t.sample(s, in.uv, level(1.0));\n"
          "}\n";

      mb_gpu3d_exec *ex_ptr = &ex;
      NSData *(^make_uv_pipe)(const char *) = ^NSData *(const char *msl) {
        uint8_t buf[2048];
        size_t o = 0;
        put_str(buf, &o, ""); put_str(buf, &o, "");
        put_str(buf, &o, msl); put_str(buf, &o, "vs"); put_str(buf, &o, "fs");
        put_i32(buf, &o, 0); // uniforms
        put_i32(buf, &o, 1); put_i32(buf, &o, 0); put_i32(buf, &o, 0); put_str(buf, &o, "t");
        put_i32(buf, &o, 16); // stride
        put_i32(buf, &o, 2);
        put_i32(buf, &o, 0); put_i32(buf, &o, 1 /* Float32x2 */); put_i32(buf, &o, 0);
        put_i32(buf, &o, 1); put_i32(buf, &o, 1 /* Float32x2 */); put_i32(buf, &o, 8);
        put_i32(buf, &o, MB_GPU3D_FMT_RGBA8_UNORM);
        put_i32(buf, &o, 0); // has_depth
        put_i32(buf, &o, 1); // samples
        put_i32(buf, &o, 0); put_i32(buf, &o, 0); put_i32(buf, &o, 0);
        put_i32(buf, &o, 0); put_i32(buf, &o, 0); put_i32(buf, &o, 0);
        put_i32(buf, &o, 0); put_i32(buf, &o, 1); put_i32(buf, &o, 0); put_i32(buf, &o, 0);
        put_i32(buf, &o, 1); put_i32(buf, &o, 0); put_i32(buf, &o, 0);
        return [NSData dataWithBytes:buf length:o];
      };
      NSData *pd0 = make_uv_pipe(kTexSampleMsl);
      NSData *pd1 = make_uv_pipe(kTexMip1Msl);
      assert(mb_gpu3d_exec_pipeline_create(&ex, 1, pd0.bytes, (int64_t)pd0.length) == 1);
      assert(mb_gpu3d_exec_pipeline_create(&ex, 2, pd1.bytes, (int64_t)pd1.length) == 1);

      // Fullscreen quad: top-left (-1,+1) -> uv(0,0), bottom-right (+1,-1) -> uv(1,1).
      float fsq[24] = {
          -1.0f,  1.0f, 0.0f, 0.0f,  -1.0f, -1.0f, 0.0f, 1.0f,   1.0f, -1.0f, 1.0f, 1.0f,
          -1.0f,  1.0f, 0.0f, 0.0f,   1.0f, -1.0f, 1.0f, 1.0f,   1.0f,  1.0f, 1.0f, 0.0f,
      };
      assert(mb_gpu3d_exec_buffer_create(&ex, 1, 0, fsq, sizeof(fsq)) == 1);
      assert(mb_gpu3d_exec_sampler_create(&ex, 1, 0, 0, 0 /* nearest */, 0 /* nearest */, 0) == 1);
      assert(mb_gpu3d_exec_sampler_create(&ex, 2, 0, 0, 1 /* linear */, 2 /* lin_mip_lin */, 0) == 1);

      // Helper matching apple_render.m mipmapped upload path.
      int (^create_tex_metal)(int32_t, int, int, int, int, const uint8_t *, int64_t) =
          ^int(int32_t tex_id, int w, int h, int fmt, int mipmaps, const uint8_t *data, int64_t len) {
        if (!mipmaps) return mb_gpu3d_exec_texture_create(ex_ptr, tex_id, w, h, fmt, 0, data, len);
        if (!mb_gpu3d_validate_texture_args(ex_ptr, tex_id, w, h, fmt, 1, data, len)) return 0;
        int levels = mb_gpu3d_mip_count(w, h);
        int bpp = mb_gpu3d_tex_fmt_bpp(fmt);
        MTLPixelFormat pf = fmt == 0 ? MTLPixelFormatRGBA8Unorm
                          : fmt == 1 ? MTLPixelFormatRGBA8Unorm_sRGB
                          : fmt == 2 ? MTLPixelFormatRG16Float
                          : fmt == 3 ? MTLPixelFormatRGBA16Float
                                     : MTLPixelFormatRGBA32Float;
        MTLTextureDescriptor *mtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf
                                                                                       width:(NSUInteger)w
                                                                                      height:(NSUInteger)h
                                                                                   mipmapped:YES];
        mtd.mipmapLevelCount = (NSUInteger)levels;
        mtd.usage = MTLTextureUsageShaderRead;
        mtd.storageMode = MTLStorageModeShared;
        id<MTLTexture> mt = [dev newTextureWithDescriptor:mtd];
        assert(mt != nil);
        [mt replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)w, (NSUInteger)h)
              mipmapLevel:0 withBytes:data bytesPerRow:(NSUInteger)(w * bpp)];
        int cw = w, ch = h;
        uint8_t *prev = NULL;
        for (int lv = 1; lv < levels; lv++) {
          int dw = cw > 1 ? cw / 2 : 1;
          int dh = ch > 1 ? ch / 2 : 1;
          uint8_t *cur = (uint8_t *)malloc((size_t)(dw * dh * bpp));
          assert(cur != NULL);
          assert(mb_gpu3d_downsample_mip(fmt, prev ? prev : data, cw, ch, cur, dw, dh) == 1);
          [mt replaceRegion:MTLRegionMake2D(0, 0, (NSUInteger)dw, (NSUInteger)dh)
                mipmapLevel:(NSUInteger)lv withBytes:cur bytesPerRow:(NSUInteger)(dw * bpp)];
          free(prev); prev = cur; cw = dw; ch = dh;
        }
        free(prev);
        mb_gpu3d_host_texture ht = {(uint32_t)sizeof(ht), (__bridge void *)mt, w, h, fmt, levels};
        return mb_gpu3d_exec_texture_wrap_owned(ex_ptr, tex_id, &ht);
      };

      const int TW = 32, TH = 32;
      MTLTextureDescriptor *out_td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                        width:TW height:TH mipmapped:NO];
      out_td.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
      out_td.storageMode = MTLStorageModePrivate;
      id<MTLTexture> out_tex = [dev newTextureWithDescriptor:out_td];
      mb_gpu3d_host_texture h_out = {(uint32_t)sizeof(h_out), (__bridge void *)out_tex, TW, TH, MB_GPU3D_FMT_BGRA8_UNORM, 1};

      void (^sample_px)(int32_t, int32_t, int32_t, int, int, uint8_t[4]) =
          ^(int32_t pipe_id, int32_t tex_id, int32_t samp_id, int px_x, int px_y, uint8_t rgba[4]) {
        uint8_t pass[128];
        memset(pass, 0, sizeof(pass));
        size_t o = 0;
        put_i32(pass, &o, 1); o += 16;
        put_i32(pass, &o, 0); o += 4;
        put_i32(pass, &o, 0); put_i32(pass, &o, 0); put_i32(pass, &o, TW); put_i32(pass, &o, TH);
        put_i32(pass, &o, 1);
        put_i32(pass, &o, pipe_id);
        put_i32(pass, &o, 1); put_i32(pass, &o, 1);
        put_i32(pass, &o, 0); put_i32(pass, &o, 0);
        put_i32(pass, &o, 6); put_i32(pass, &o, 0); put_i32(pass, &o, 1);
        put_i32(pass, &o, 0);
        put_i32(pass, &o, 1);
        put_i32(pass, &o, 0); put_i32(pass, &o, 0); put_i32(pass, &o, MB_GPU3D_TEX_BASE + tex_id); put_i32(pass, &o, samp_id);
        put_i32(pass, &o, 0); o += 16;
        id<MTLCommandBuffer> cb = [q commandBuffer];
        assert(mb_gpu3d_exec_pass(ex_ptr, 1, &h_out, 0, MB_GPU3D_FMT_NONE, 1, pass, (int64_t)o, NULL, NULL, (__bridge void *)cb) == 1);
        id<MTLBuffer> rb = [dev newBufferWithLength:(NSUInteger)(TW * TH * 4) options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
        [bl copyFromTexture:out_tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0)
                 sourceSize:MTLSizeMake(TW, TH, 1) toBuffer:rb destinationOffset:0
           destinationBytesPerRow:(NSUInteger)(TW * 4) destinationBytesPerImage:(NSUInteger)(TW * TH * 4)];
        [bl endEncoding];
        [cb commit];
        [cb waitUntilCompleted];
        if (cb.status != MTLCommandBufferStatusCompleted) {
          fprintf(stderr, "gpu3d_tex_lifetime_test: tex pass failed status=%ld err=%s\n",
                  (long)cb.status, cb.error ? cb.error.localizedDescription.UTF8String : "none");
          abort();
        }
        const uint8_t *bgra = (const uint8_t *)rb.contents + ((size_t)px_y * TW + (size_t)px_x) * 4;
        rgba[0] = bgra[2]; rgba[1] = bgra[1]; rgba[2] = bgra[0]; rgba[3] = bgra[3];
      };

      // 1) Top-left orientation: row 0 = red, row 1 = blue (2x2 RGBA8_UNORM).
      uint8_t tb[16] = {255, 0, 0, 255,  255, 0, 0, 255,  0, 0, 255, 255,  0, 0, 255, 255};
      assert(create_tex_metal(1, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 1, tb, sizeof(tb)) == 1);
      uint8_t top[4], bot[4], mid[4];
      sample_px(1, 1, 1, 16, 4, top);
      sample_px(1, 1, 1, 16, 28, bot);
      sample_px(2, 1, 2, 16, 16, mid);
      assert(top[0] >= 250 && top[2] <= 5 && bot[2] >= 250 && bot[0] <= 5);
      assert(mid[0] >= 122 && mid[0] <= 133 && mid[2] >= 122 && mid[2] <= 133);

      // 2) sRGB decode + sRGB-space mip level 1 (128 -> ~55 linear; 255 & 0 -> 0.5 linear ~128!).
      uint8_t srgb_gray[16] = {128, 128, 128, 255, 128, 128, 128, 255, 128, 128, 128, 255, 128, 128, 128, 255};
      assert(create_tex_metal(2, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM_SRGB, 0, srgb_gray, sizeof(srgb_gray)) == 1);
      uint8_t sg[4];
      sample_px(1, 2, 1, 16, 16, sg);
      assert(sg[0] >= 48 && sg[0] <= 62 && sg[3] == 255);
      uint8_t srgb_half[16] = {255, 0, 0, 255, 0, 0, 0, 255, 255, 0, 0, 255, 0, 0, 0, 255};
      assert(create_tex_metal(3, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM_SRGB, 1, srgb_half, sizeof(srgb_half)) == 1);
      uint8_t sm[4];
      sample_px(2, 3, 2, 16, 16, sm);
      assert(sm[0] >= 120 && sm[0] <= 136);

      // 3) RG16_FLOAT + mipmaps
      uint16_t h05 = mb_gpu3d_f32_to_f16(0.5f), h075 = mb_gpu3d_f32_to_f16(0.75f);
      uint16_t rg[8] = {h05, h075, h05, h075, h05, h075, h05, h075};
      assert(create_tex_metal(4, 2, 2, MB_GPU3D_FMT_RG16_FLOAT, 1, (const uint8_t *)rg, sizeof(rg)) == 1);
      uint8_t rgp[4];
      sample_px(1, 4, 2, 16, 16, rgp);
      assert(rgp[0] >= 122 && rgp[0] <= 133 && rgp[1] >= 186 && rgp[1] <= 196);

      // 4) RGBA16_FLOAT + mipmaps
      uint16_t h025 = mb_gpu3d_f32_to_f16(0.25f), h1 = mb_gpu3d_f32_to_f16(1.0f);
      uint16_t f16[16] = {h025, h05, h075, h1, h025, h05, h075, h1, h025, h05, h075, h1, h025, h05, h075, h1};
      assert(create_tex_metal(5, 2, 2, MB_GPU3D_FMT_RGBA16_FLOAT, 1, (const uint8_t *)f16, sizeof(f16)) == 1);
      uint8_t f16p[4];
      sample_px(1, 5, 2, 16, 16, f16p);
      assert(f16p[0] >= 59 && f16p[0] <= 69 && f16p[1] >= 122 && f16p[1] <= 133 && f16p[2] >= 186 && f16p[2] <= 196);

      // 5) RGBA32_FLOAT (mipmaps=0 + Nearest sampler; reject mipmaps=1 and Linear sampler!)
      float f32[16] = {0.2f, 0.4f, 0.6f, 1.0f, 0.2f, 0.4f, 0.6f, 1.0f,
                       0.2f, 0.4f, 0.6f, 1.0f, 0.2f, 0.4f, 0.6f, 1.0f};
      assert(create_tex_metal(6, 2, 2, MB_GPU3D_FMT_RGBA32_FLOAT, 1, (const uint8_t *)f32, sizeof(f32)) == 0);
      assert(create_tex_metal(6, 2, 2, MB_GPU3D_FMT_RGBA32_FLOAT, 0, (const uint8_t *)f32, sizeof(f32)) == 1);
      uint8_t f32p[4];
      sample_px(1, 6, 1 /* nearest */, 16, 16, f32p);
      assert(f32p[0] >= 46 && f32p[0] <= 56 && f32p[1] >= 97 && f32p[1] <= 107 && f32p[2] >= 148 && f32p[2] <= 158);
      {
        uint8_t pass_lin[128];
        memset(pass_lin, 0, sizeof(pass_lin));
        size_t o = 0;
        put_i32(pass_lin, &o, 1); o += 16;
        put_i32(pass_lin, &o, 0); o += 4;
        put_i32(pass_lin, &o, 0); put_i32(pass_lin, &o, 0); put_i32(pass_lin, &o, TW); put_i32(pass_lin, &o, TH);
        put_i32(pass_lin, &o, 1); put_i32(pass_lin, &o, 1);
        put_i32(pass_lin, &o, 1); put_i32(pass_lin, &o, 1);
        put_i32(pass_lin, &o, 0); put_i32(pass_lin, &o, 0);
        put_i32(pass_lin, &o, 6); put_i32(pass_lin, &o, 0); put_i32(pass_lin, &o, 1);
        put_i32(pass_lin, &o, 0);
        put_i32(pass_lin, &o, 1);
        put_i32(pass_lin, &o, 0); put_i32(pass_lin, &o, 0); put_i32(pass_lin, &o, MB_GPU3D_TEX_BASE + 6); put_i32(pass_lin, &o, 2 /* linear */);
        put_i32(pass_lin, &o, 0); o += 16;
        id<MTLCommandBuffer> cb_bad = [q commandBuffer];
        assert(mb_gpu3d_exec_pass(&ex, 1, &h_out, 0, MB_GPU3D_FMT_NONE, 1, pass_lin, (int64_t)o, NULL, NULL, (__bridge void *)cb_bad) == 0);
      }

      // Live counts + destroy fail-closed + reset clears textures.
      assert(mb_gpu3d_exec_live_counts(&ex).texs == 6);
      mb_gpu3d_exec_texture_destroy(&ex, 1);
      assert(mb_gpu3d_exec_live_counts(&ex).texs == 5);
      {
        uint8_t pass_dead[128];
        memset(pass_dead, 0, sizeof(pass_dead));
        size_t o = 0;
        put_i32(pass_dead, &o, 1); o += 16;
        put_i32(pass_dead, &o, 0); o += 4;
        put_i32(pass_dead, &o, 0); put_i32(pass_dead, &o, 0); put_i32(pass_dead, &o, TW); put_i32(pass_dead, &o, TH);
        put_i32(pass_dead, &o, 1); put_i32(pass_dead, &o, 1);
        put_i32(pass_dead, &o, 1); put_i32(pass_dead, &o, 1);
        put_i32(pass_dead, &o, 0); put_i32(pass_dead, &o, 0);
        put_i32(pass_dead, &o, 6); put_i32(pass_dead, &o, 0); put_i32(pass_dead, &o, 1);
        put_i32(pass_dead, &o, 0);
        put_i32(pass_dead, &o, 1);
        put_i32(pass_dead, &o, 0); put_i32(pass_dead, &o, 0); put_i32(pass_dead, &o, MB_GPU3D_TEX_BASE + 1); put_i32(pass_dead, &o, 1);
        put_i32(pass_dead, &o, 0); o += 16;
        id<MTLCommandBuffer> cb_dead = [q commandBuffer];
        assert(mb_gpu3d_exec_pass(&ex, 1, &h_out, 0, MB_GPU3D_FMT_NONE, 1, pass_dead, (int64_t)o, NULL, NULL, (__bridge void *)cb_dead) == 0);
      }
      mb_gpu3d_exec_reset(&ex);
      assert(mb_gpu3d_exec_live_counts(&ex).texs == 0);
      printf("gpu3d_tex_lifetime_test: gap1b_metal_textures OK (top=%u,%u,%u bot=%u,%u,%u srgb=%u srgb_m1=%u rg=%u,%u f16=%u,%u,%u f32=%u,%u,%u)\n",
             top[0], top[1], top[2], bot[0], bot[1], bot[2], sg[0], sm[0], rgp[0], rgp[1], f16p[0], f16p[1], f16p[2], f32p[0], f32p[1], f32p[2]);
    }

    printf("gpu3d_tex_lifetime_test: OK\n");
    return 0;
  }
}
