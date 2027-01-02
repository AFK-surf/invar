// Standalone Metal reference-pixel recorder for packages/host/remote/iv_mesh_ref_pixels.h.
//
// Re-generate on baseline commit 4b221e93265f01f6c2b345cf12e2c53ba0e75aa1 (before moving the
// mesh core into apple_metal_core.h) or on HEAD to verify byte-exact parity:
//   cc -fobjc-arc -Wl,-dead_strip -Ipackages/host/native -Ipackages/host/compat \
//     packages/host/remote/record_mesh_ref_pixels.m packages/host/native/apple_render.m \
//     packages/host/native/apple_text.m \
//     -framework AppKit -framework Foundation -framework Metal -framework QuartzCore \
//     -framework CoreGraphics -framework CoreText -framework ImageIO -lz \
//     -o "$TMPDIR/record_mesh_ref_pixels" && "$TMPDIR/record_mesh_ref_pixels"
#import <AppKit/AppKit.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "apple.h"

// Minimal stubs for symbols referenced by apple_render.m outside the mesh path.
id<MTLTexture> mb_image_texture(int iid) { (void)iid; return nil; }
id<MTLTexture> mb_stream_texture(int sid) { (void)sid; return nil; }
int64_t mb_views_z(int32_t vid) { return vid > 0 ? (int64_t)vid : 0; }
int mb_views_frost(int n, const double *frosts) { (void)n; (void)frosts; return 0; }
void mb_host_outside_event(int32_t kind, int32_t a, int32_t b) { (void)kind; (void)a; (void)b; }
void mb_host_gpu_failed(void) {}

extern int32_t mb_host_shader_create(int32_t shader_id, const char *msl, const char *glsl, const char *hlsl);
extern int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t phys_w, int32_t phys_h,
                                  const double *uniforms, int32_t n_uniforms,
                                  const int32_t *tex_ids, int32_t n_tex, int32_t flags);
extern int32_t mb_host_mesh_draw_batch(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t clear,
                                       const float *verts, int32_t n_verts,
                                       const int32_t *indices, int32_t n_indices,
                                       const float *cmds, int32_t n_cmds);

static void fill_cmd(float *c, int io, int ic, int bv, int t0, int t1, int bm, int sm, float alpha,
                     float s10, float s11, float s12, float s13,
                     float s20, float s21, float s22, float s23,
                     float tr, float tg, float tb) {
  memset(c, 0, 24 * sizeof(float));
  c[0] = (float)io; c[1] = (float)ic; c[2] = (float)bv;
  c[3] = (float)t0; c[4] = (float)t1; c[5] = (float)bm; c[6] = (float)sm;
  c[7] = alpha;
  c[8] = 8.0f; c[9] = 8.0f; c[10] = 1.0f / 8.0f; c[11] = 1.0f / 8.0f;
  c[12] = s10; c[13] = s11; c[14] = s12; c[15] = s13;
  c[16] = s20; c[17] = s21; c[18] = s22; c[19] = s23;
  c[20] = tr; c[21] = tg; c[22] = tb;
}

int main(void) {
  @autoreleasepool {
    mb_render_init(nil);
    const char *src0 = "float4 invar_frag(float2 uv) { return float4(uv.x * 0.8f, uv.y * 0.8f, (1.0f - uv.x) * 0.6f, 0.8f); }";
    const char *src1 = "float4 invar_frag(float2 uv) { return float4(uv.x, 1.0f - uv.y, 0.5f, 0.25f + 0.75f * uv.y); }";
    if (!mb_host_shader_create(901, src0, "", "") || !mb_host_shader_create(902, src1, "", "")) {
      fprintf(stderr, "mb_host_shader_create failed\n");
      return 1;
    }
    if (!mb_host_shader_run(901, 4000301, 16, 16, NULL, 0, NULL, 0, 0) ||
        !mb_host_shader_run(902, 4000302, 16, 16, NULL, 0, NULL, 0, 0)) {
      fprintf(stderr, "mb_host_shader_run failed\n");
      return 1;
    }

    const float verts[8 * 4] = {
        0.0f,  0.0f,  0.0f, 0.0f,
        16.0f, 0.0f,  1.0f, 0.0f,
        16.0f, 16.0f, 1.0f, 1.0f,
        0.0f,  16.0f, 0.0f, 1.0f,
        1.0f,  2.0f,  0.05f, 0.1f,
        15.0f, 1.0f,  0.95f, 0.05f,
        14.0f, 15.0f, 0.9f,  0.95f,
        2.0f,  14.0f, 0.1f,  0.9f,
    };
    const int32_t indices[12] = {0, 1, 2, 0, 2, 3, 0, 1, 2, 0, 2, 3};
    int s0 = MB_LAYER_TEX + 4000301;
    int s1 = MB_LAYER_TEX + 4000302;
    int smiss = MB_LAYER_TEX + 4000399;
    struct {
      const char *name;
      int t0, t1, bm, sm;
      float alpha;
      float s1[4], s2[4], tint[3];
    } cases[10] = {
        {"bm0_sm0_tex0",        s0,    0,  0, 0, 0.85f, {0,0,0,0}, {0,0,0,0}, {0.9f, 0.8f, 1.0f}},
        {"bm0_sm0_dual",        s0,    s1, 0, 0, 0.9f,  {1,0,0,0}, {0,1,0,0}, {1.0f, 0.95f, 0.85f}},
        {"bm1_sm1_mul",         s0,    s1, 1, 1, 0.8f,  {0,0,1,0}, {0,0,0,0}, {0.9f, 0.85f, 0.8f}},
        {"bm2_sm0_add",         s0,    0,  2, 0, 0.7f,  {0,0,0,0}, {0,0,0,0}, {0.6f, 0.7f, 0.8f}},
        {"bm3_sm2_mask_r",      s0,    0,  3, 2, 0.9f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
        {"bm4_sm2_mask_g",      s0,    0,  4, 2, 0.8f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
        {"bm5_sm2_mask_b",      s0,    0,  5, 2, 0.7f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
        {"bm6_sm2_mask_a",      s0,    0,  6, 2, 0.95f, {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
        {"bm0_sm1_notex",       0,     0,  0, 1, 0.5f,  {0,0,0,0}, {0,0,0,0}, {0.8f, 0.4f, 0.2f}},
        {"bm0_sm1_missing_src", smiss, 0,  0, 1, 0.9f,  {0,0,0,0}, {0,0,0,0}, {1.0f, 1.0f, 1.0f}},
    };

    printf("// Recorded on baseline standalone apple_render.m (commit 4b221e93265f01f6c2b345cf12e2c53ba0e75aa1)\n");
    printf("// BEFORE moving mesh core to apple_metal_core.h, using packages/host/remote/record_mesh_ref_pixels.m.\n");
    printf("// 10 cases x 16x16 BGRA8 (1024 bytes each).\n");
    printf("#ifndef IV_MESH_REF_PIXELS_H\n");
    printf("#define IV_MESH_REF_PIXELS_H\n");
    printf("#include <stdint.h>\n");
    printf("enum { IV_MESH_REF_CASES = 10, IV_MESH_REF_W = 16, IV_MESH_REF_H = 16, IV_MESH_REF_BYTES = 16 * 16 * 4 };\n");
    printf("static const uint8_t iv_mesh_ref_pixels[IV_MESH_REF_CASES][IV_MESH_REF_BYTES] = {\n");

    uint8_t rgba[16 * 16 * 4];
    for (int ci = 0; ci < 10; ++ci) {
      float cmds[2 * 24];
      fill_cmd(cmds, 0, 6, 0, 0, 0, 0, 0, 0.5f, 0,0,0,0, 0,0,0,0, 0.4f, 0.5f, 0.6f);
      fill_cmd(cmds + 24, 6, 6, 4, cases[ci].t0, cases[ci].t1, cases[ci].bm, cases[ci].sm, cases[ci].alpha,
               cases[ci].s1[0], cases[ci].s1[1], cases[ci].s1[2], cases[ci].s1[3],
               cases[ci].s2[0], cases[ci].s2[1], cases[ci].s2[2], cases[ci].s2[3],
               cases[ci].tint[0], cases[ci].tint[1], cases[ci].tint[2]);
      int lid = 4000310 + ci;
      if (!mb_host_mesh_draw_batch(lid, 16, 16, 1, verts, 8, indices, 12, cmds, 2)) {
        fprintf(stderr, "mb_host_mesh_draw_batch failed case %d\n", ci);
        return 1;
      }
      if (mb_host_layer_read_rgba(lid, rgba, sizeof(rgba)) != (int32_t)sizeof(rgba)) {
        fprintf(stderr, "mb_host_layer_read_rgba failed case %d\n", ci);
        return 1;
      }
      // Convert RGBA8 -> BGRA8 to match MTLPixelFormatBGRA8Unorm raw bytes.
      for (int i = 0; i < 16 * 16 * 4; i += 4) {
        uint8_t tmp = rgba[i + 0];
        rgba[i + 0] = rgba[i + 2];
        rgba[i + 2] = tmp;
      }
      printf("  /* %d: %s */ {\n", ci, cases[ci].name);
      for (int off = 0; off < 16 * 16 * 4; off += 16) {
        printf("    ");
        for (int k = 0; k < 16; ++k) {
          printf("%3u,", (unsigned)rgba[off + k]);
        }
        printf("\n");
      }
      printf("  },\n");
    }
    printf("};\n");
    printf("#endif\n");
  }
  return 0;
}
