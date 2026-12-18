// Standalone Metal reference-pixel recorder for packages/host/remote/iv_gpu3d_ref_pixels.h.
//
// Re-generate on baseline commit 718fd4373286d25768ab46bb92608279450cfd37 (before moving the
// gpu3d target-prep helper into apple_metal_core.h) or on HEAD to verify byte-exact parity:
//   GPU_REV=$(awk '/name = "gpu"/{f=1} f && /rev =/{gsub(/"/,"",$3); print $3; exit}' pion.lock)
//   GPU_DIR="${PION_CACHE_DIR:-$HOME/.cache/pion}/git/checkouts/$GPU_REV/packages/gpu/native"
//   cc -fobjc-arc -Wl,-dead_strip -Ipackages/host/native -Ipackages/host/compat -I"$GPU_DIR" \
//     packages/host/remote/record_gpu3d_ref_pixels.m packages/host/native/apple_render.m \
//     packages/host/native/apple_text.m "$GPU_DIR/pion_gpu.c" "$GPU_DIR/pion_gpu_metal.m" \
//     -framework AppKit -framework Foundation -framework Metal -framework QuartzCore \
//     -framework CoreGraphics -framework CoreText -framework ImageIO \
//     -o "$TMPDIR/record_gpu3d_ref_pixels" && "$TMPDIR/record_gpu3d_ref_pixels"
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "apple.h"
#include "pion_gpu_host.h"

id<MTLTexture> mb_image_texture(int iid) { (void)iid; return nil; }
id<MTLTexture> mb_stream_texture(int sid) { (void)sid; return nil; }
int mb_views_frost(int n, const double *frosts) { (void)n; (void)frosts; return 0; }
void mb_host_outside_event(int32_t kind, int32_t a, int32_t b) { (void)kind; (void)a; (void)b; }
void mb_host_gpu_failed(void) {}

extern int32_t mb_host_gpu3d_set_api(const void *api);
extern int32_t mb_host_shader_create(int32_t shader_id, const char *msl, const char *glsl, const char *hlsl);
extern int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t phys_w, int32_t phys_h,
                                  const double *uniforms, int32_t n_uniforms,
                                  const int32_t *tex_ids, int32_t n_tex, int32_t flags);
extern int32_t mb_host_gpu3d_buffer_create(int32_t id, int32_t usage, const uint8_t *data, int64_t len);
extern int32_t mb_host_gpu3d_sampler_create(int32_t id, int32_t wrap_s, int32_t wrap_t, int32_t mag_f, int32_t min_f,
                                            int32_t cmp_f);
extern int32_t mb_host_gpu3d_pipeline_create(int32_t id, const uint8_t *desc, int64_t len);
extern int32_t mb_host_gpu3d_pass_run(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t target_flags,
                                      const uint8_t *pass_bytes, int64_t pass_len);

typedef struct { uint8_t buf[4096]; size_t len; } Buf;
static void b_i32(Buf *b, int32_t v) {
  uint32_t u = (uint32_t)v;
  b->buf[b->len++] = (uint8_t)u;
  b->buf[b->len++] = (uint8_t)(u >> 8);
  b->buf[b->len++] = (uint8_t)(u >> 16);
  b->buf[b->len++] = (uint8_t)(u >> 24);
}
static void b_f32(Buf *b, float f) {
  uint32_t u = 0;
  memcpy(&u, &f, 4);
  b_i32(b, (int32_t)u);
}
static void b_str(Buf *b, const char *s) {
  size_t n = strlen(s);
  b_i32(b, (int32_t)n);
  memcpy(b->buf + b->len, s, n);
  b->len += n;
}

static Buf make_color_pipeline(void) {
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
  Buf b = {0};
  b_str(&b, ""); b_str(&b, ""); b_str(&b, msl); b_str(&b, "vs_main"); b_str(&b, "fs_main");
  b_i32(&b, 1); b_i32(&b, 0); b_str(&b, "U");
  b_i32(&b, 0);
  b_i32(&b, 16); b_i32(&b, 2);
  b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 0);  // loc 0, Float2 (1), off 0
  b_i32(&b, 1); b_i32(&b, 1); b_i32(&b, 8);  // loc 1, Float2 (1), off 8
  b_i32(&b, 0);  // RGBA8_UNORM (auto-patched to BGRA8_UNORM on Metal)
  b_i32(&b, 0); b_i32(&b, 1);  // has_depth=0, sample_count=1
  b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0);  // Triangles, CullNone, CCW
  b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0);  // depth_test=0, depth_write=0, cmp=None
  b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 0); b_i32(&b, 0);
  return b;
}

static Buf make_tex_pipeline(void) {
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
  Buf b = {0};
  b_str(&b, ""); b_str(&b, ""); b_str(&b, msl); b_str(&b, "vs_main"); b_str(&b, "fs_main");
  b_i32(&b, 0);
  b_i32(&b, 1); b_i32(&b, 0); b_i32(&b, 0); b_str(&b, "t");
  b_i32(&b, 16); b_i32(&b, 2);
  b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 0);
  b_i32(&b, 1); b_i32(&b, 1); b_i32(&b, 8);
  b_i32(&b, 0);
  b_i32(&b, 0); b_i32(&b, 1);
  b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0);
  b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0);
  b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 1); b_i32(&b, 0); b_i32(&b, 0);
  return b;
}

static Buf make_pass(int has_cc, float cr, float cg, float cb, float ca,
                     int pipe_id, int vb_id, int ib_id, int count,
                     int ub_id, int tex_id, int samp_id) {
  Buf b = {0};
  b_i32(&b, has_cc); b_f32(&b, cr); b_f32(&b, cg); b_f32(&b, cb); b_f32(&b, ca);
  b_i32(&b, 0); b_f32(&b, 1.0f);
  b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 16); b_i32(&b, 16);
  b_i32(&b, 1);  // n_draws
  b_i32(&b, pipe_id);
  b_i32(&b, 1); b_i32(&b, vb_id);  // n_vb=1
  b_i32(&b, ib_id); b_i32(&b, 0); b_i32(&b, count); b_i32(&b, 0); b_i32(&b, 1);  // ib_u32=0 (u16), inst=1
  if (ub_id) { b_i32(&b, 1); b_i32(&b, 0); b_i32(&b, ub_id); } else { b_i32(&b, 0); }
  if (tex_id) { b_i32(&b, 1); b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, tex_id); b_i32(&b, samp_id); } else { b_i32(&b, 0); }
  b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0); b_i32(&b, 0);
  return b;
}

int main(void) {
  @autoreleasepool {
    mb_render_init(nil);
    if (!mb_host_gpu3d_set_api(pion_gpu_host_api_v1())) {
      fprintf(stderr, "mb_host_gpu3d_set_api failed\n");
      return 1;
    }
    const char *src0 = "float4 invar_frag(float2 uv) { return float4(uv.x * 0.9f, uv.y * 0.7f, 0.4f, 1.0f); }";
    if (!mb_host_shader_create(951, src0, "", "") ||
        !mb_host_shader_run(951, 4000401, 16, 16, NULL, 0, NULL, 0, 0) ||
        !mb_host_shader_run(951, 4000411, 16, 16, NULL, 0, NULL, 0, 0)) {
      fprintf(stderr, "shader setup failed\n");
      return 1;
    }

    const float verts[4 * 4] = {
        -0.75f,  0.75f, 0.0f, 0.0f,
         0.75f,  0.75f, 1.0f, 0.0f,
         0.75f, -0.75f, 1.0f, 1.0f,
        -0.75f, -0.75f, 0.0f, 1.0f,
    };
    const uint16_t idx[6] = {0, 1, 2, 0, 2, 3};
    const float tint[4] = {0.9f, 0.75f, 0.35f, 1.0f};
    if (!mb_host_gpu3d_buffer_create(1, 0, (const uint8_t *)verts, sizeof(verts)) ||
        !mb_host_gpu3d_buffer_create(2, 1, (const uint8_t *)idx, sizeof(idx)) ||
        !mb_host_gpu3d_buffer_create(3, 3, (const uint8_t *)tint, sizeof(tint)) ||
        !mb_host_gpu3d_sampler_create(1, 0, 0, 1, 1, 0)) {
      fprintf(stderr, "resource create failed\n");
      return 1;
    }
    Buf p1 = make_color_pipeline();
    Buf p2 = make_tex_pipeline();
    if (!mb_host_gpu3d_pipeline_create(1, p1.buf, (int64_t)p1.len) ||
        !mb_host_gpu3d_pipeline_create(2, p2.buf, (int64_t)p2.len)) {
      fprintf(stderr, "pipeline create failed\n");
      return 1;
    }

    Buf passes[3];
    passes[0] = make_pass(1, 0.1f, 0.2f, 0.3f, 1.0f, 1, 1, 2, 3, 3, 0, 0);
    passes[1] = make_pass(0, 0.0f, 0.0f, 0.0f, 0.0f, 1, 1, 2, 3, 3, 0, 0);
    passes[2] = make_pass(1, 0.05f, 0.1f, 0.15f, 1.0f, 2, 1, 2, 6, 0, MB_LAYER_TEX + 4000401, 1);
    const char *names[3] = {"clear_tri", "noclear_over_shader", "sampled_layer_input"};
    const int lids[3] = {4000410, 4000411, 4000412};

    printf("// Recorded on baseline standalone apple_render.m (commit 718fd4373286d25768ab46bb92608279450cfd37)\n");
    printf("// BEFORE extracting shared gpu3d helper to apple_metal_core.h, using packages/host/remote/record_gpu3d_ref_pixels.m.\n");
    printf("// 3 cases x 16x16 BGRA8 (1024 bytes each).\n");
    printf("#ifndef IV_GPU3D_REF_PIXELS_H\n");
    printf("#define IV_GPU3D_REF_PIXELS_H\n");
    printf("#include <stdint.h>\n");
    printf("enum { IV_GPU3D_REF_CASES = 3, IV_GPU3D_REF_W = 16, IV_GPU3D_REF_H = 16, IV_GPU3D_REF_BYTES = 16 * 16 * 4 };\n");
    printf("static const uint8_t iv_gpu3d_ref_pixels[IV_GPU3D_REF_CASES][IV_GPU3D_REF_BYTES] = {\n");

    uint8_t rgba[16 * 16 * 4];
    for (int ci = 0; ci < 3; ++ci) {
      if (!mb_host_gpu3d_pass_run(lids[ci], 16, 16, 0, passes[ci].buf, (int64_t)passes[ci].len)) {
        fprintf(stderr, "mb_host_gpu3d_pass_run failed case %d\n", ci);
        return 1;
      }
      if (mb_host_layer_read_rgba(lids[ci], rgba, sizeof(rgba)) != (int32_t)sizeof(rgba)) {
        fprintf(stderr, "mb_host_layer_read_rgba failed case %d\n", ci);
        return 1;
      }
      for (int i = 0; i < 16 * 16 * 4; i += 4) {
        uint8_t tmp = rgba[i + 0];
        rgba[i + 0] = rgba[i + 2];
        rgba[i + 2] = tmp;
      }
      printf("  /* %d: %s */ {\n", ci, names[ci]);
      for (int off = 0; off < 16 * 16 * 4; off += 16) {
        printf("    ");
        for (int k = 0; k < 16; ++k) printf("%3u,", (unsigned)rgba[off + k]);
        printf("\n");
      }
      printf("  },\n");
    }
    printf("};\n");
    printf("#endif\n");
  }
  return 0;
}
