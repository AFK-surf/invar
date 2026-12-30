#import <Metal/Metal.h>
#include <assert.h>
#include "../../host/remote/iv_layout.h"

extern void mb_host_group_set(int32_t, const float *, const double *, int32_t);
extern void mb_host_group_drop(int32_t);
extern int mb_atlas_upload(int color, int x, int y, int w, int h, const void *pixels);

enum { W = 512, H = 384, X = 64, Y = 32, CW = 320, CH = 288, N = IV_INSTANCE_FLOATS };
static uint8_t bytes[IV_MAX_BYTES];
static float scene[24][N], decoded[24][N];
static id<MTLCommandQueue> queue;
static id<MTLTexture> backdrop;
static iv_gpu *gpu;

static id<MTLTexture> texture(int w, int h) {
  MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
      width:w height:h mipmapped:NO];
  d.storageMode = MTLStorageModeShared;
  d.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  return [queue.device newTextureWithDescriptor:d];
}

static float *rect(float *p, int kind, int x, int y, int w, int h) {
  memset(p, 0, N * sizeof(float));
  p[0] = x; p[1] = y; p[2] = w; p[3] = h; p[5] = kind;
  p[8] = p[9] = p[10] = p[11] = 1;
  p[16] = p[17] = -1e9f; p[18] = p[19] = 1e9f;
  return p;
}

static void check_slots(void) {
  iv_host *h;
  assert(iv_host_create(1, 3, 1, &h) == IV_OK);
  iv_bounds bounds = {.x = -4, .y = 8, .width = 90, .height = 32, .scale = 2};
  iv_frame f;
  assert(iv_host_begin(h, 0, &bounds, &f) == IV_OK);
  for (int i = 0; i <= 18; i++) {
    if (i == 13) continue;
    float *p = rect(scene[f.instance_count++], i, 11, 15, 9, 10);
    p[16] = 5;
    p[32] = 1; p[33] = 7; p[34] = 8;
    p[52] = p[54] = p[56] = p[58] = 22;
    p[53] = p[55] = p[57] = p[59] = -2;
    p[21] = 10; p[22] = 11;
    p[23] = i == 2 || i == 7 ? -4097 : 1;
  }
  scene[0][21] = scene[0][22] = 0;
  scene[0][23] = -1;
  memset(scene[1] + 16, 0, 4 * sizeof(float));
  size_t length;
  iv_gpu_lease l;
  assert(iv_layout_encode(h, &f, *scene, 24 * N, bytes, sizeof(bytes), &length, &l) == IV_OK);
  iv_base base = {1, 1, 0, 3, 0, 0};
  assert(iv_wire_decode(bytes, length, &base, &f, *decoded, 24 * N) == IV_OK);
  assert(f.instance_count == 18);
  for (unsigned j = 0; j < f.instance_count; j++) {
    float *p = decoded[j];
    int k = p[5];
    if (k == 12) { assert(!memcmp(p, scene[j], sizeof(scene[j]))); continue; }
    assert(p[0] == 15 && p[1] == 7 && !p[40] && !p[60]);
    if (k == 1) assert(!memcmp(p + 16, scene[j] + 16, 4 * sizeof(float)));
    else assert(p[16] == 9 && p[17] == -1e9f && p[18] == 1e9f && p[19] == 1e9f);
    if (k == 17) {
      for (int i = 32; i < 40; i++) assert(p[i] == scene[j][i] + (i % 2 ? -8 : 4));
      assert(!memcmp(p + 52, scene[j] + 52, 8 * sizeof(float)));
    } else {
      assert(p[33] == 11 && p[34] == 0 && p[52] == 14 && p[54] == 14 && p[56] == 26 && p[58] == 26);
    }
    if (k == 2 || k == 7 || k == 10 || k == 11 || k == 18) assert(p[21] == 14 && p[22] == 3);
    else assert(p[21] == scene[j][21] && p[22] == scene[j][22]);
  }
  iv_host_retire(h, &l, IV_HIDDEN);
  iv_host_destroy(h);
}

static int build(int step) {
  float row[N];
  rect(row, 0, 0, 0, 48, 26);
  row[8] = row[10] = 0;
  for (int i = 0; i < 4; ++i) row[24 + i] = row[44 + i] = 6;
  row[60] = 46; row[61] = 28; row[62] = 91; row[63] = 53;
  row[40] = 49; row[41] = 26; row[42] = 93; row[43] = 51;
  double moves = 0;
  mb_host_group_set(3, row, &moves, 1);
  float *p = rect(scene[0], 13, 46, 26, 0, 0);
  p[8] = p[9] = p[10] = p[11] = 0; p[12] = 3; p[14] = 1;
  p[16] = 50; p[17] = 27; p[18] = 90; p[19] = 50;
  p = rect(scene[1], 0, 52, 65, 20, 12);
  p[8] = !step; p[9] = 0; p[10] = !!step;
  if (step < 2) return 2;
  rect(scene[2], 14, 105, 30, 58, 42)[7] = 2;
  rect(scene[3], 0, 117, 40, 30, 21)[9] = 0;
  rect(scene[4], 15, 105, 30, 58, 42)[7] = 2;
  p = rect(scene[5], 8, 54, 96, 44, 36);
  p[4] = 7; p[7] = 2; p[12] = 1; p[13] = 5; p[14] = 2;
  rect(scene[6], 0, 52, 95, 49, 42)[8] = 0;
  p = rect(scene[7], 4, 112, 90, 46, 40);
  p[14] = p[15] = 1; p[20] = 99;
  return 8;
}

static void compare(void) {
  static uint32_t full[H][W], crop[CH][CW];
  iv_host *hosts[2];
  iv_bounds bounds[] = {{.width = W / 2, .height = H / 2, .scale = 2},
                        {.x = X / 2, .y = Y / 2, .width = CW / 2, .height = CH / 2, .scale = 2}};
  id<MTLTexture> targets[] = {texture(W, H), texture(CW, CH)};
  for (int i = 0; i < 2; i++) {
    assert(iv_host_create(1, i + 1, 1, &hosts[i]) == IV_OK);
    assert(iv_gpu_bind(gpu, i + 1, 1) == IV_OK);
  }
  for (int step = 0; step < 3; ++step) {
    int count = build(step);
    for (int i = 0; i < 2; ++i) {
      iv_frame f;
      assert(iv_host_begin(hosts[i], 0, &bounds[i], &f) == IV_OK);
      f.instance_count = count;
      f.clear[3] = 1;
      if (step == 1 && i) {
        f.damage_count = 1;
        f.damage[0] = (iv_rect){100 - X, 126 - Y, 48, 32};
      }
      if (step == 2) f.backdrop = 99;
      size_t length;
      iv_gpu_lease l, g;
      assert(iv_layout_encode(hosts[i], &f, *scene, 24 * N, bytes, sizeof(bytes), &length, &l) == IV_OK);
      assert(scene[0][5] == 13 && scene[1][0] == 52);
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      iv_gpu_pass pass = {.struct_size = sizeof(pass), .backend = IV_GPU_METAL, .surface = i + 1,
          .backdrop_id = f.backdrop, .native.metal = {(__bridge void *)cb, (__bridge void *)targets[i],
              f.backdrop ? (__bridge void *)backdrop : NULL}};
      assert(iv_gpu_encode(gpu, &pass, bytes, length, &g) == IV_OK);
      [cb commit];
      [cb waitUntilCompleted];
      if (cb.status != MTLCommandBufferStatusCompleted)
        fprintf(stderr, "target step=%d surface=%d command buffer status %lu: %s\n", step, i + 1,
                (unsigned long)cb.status, cb.error ? cb.error.description.UTF8String : "(none)");
      assert(cb.status == MTLCommandBufferStatusCompleted);
      [targets[i] getBytes:i ? (void *)crop : (void *)full bytesPerRow:f.width * 4
                 fromRegion:MTLRegionMake2D(0, 0, f.width, f.height) mipmapLevel:0];
      assert(iv_gpu_retire(gpu, &g) == IV_OK);
      iv_host_retire(hosts[i], &l, IV_RELEASED);
    }
    int diff = 0;
    for (int y = 0; y < CH; ++y)
      for (int x = 0; x < CW; ++x) diff += crop[y][x] != full[y + Y][x + X];
    fprintf(stderr, "target step=%d different_pixels=%d/%d\n", step, diff, CW * CH);
    assert(!diff && full[74][130] == 0xff00ff00 && full[74][97] == 0xff000000);
    assert(full[140][120] == (step ? 0xff0000ff : 0xffff0000));
    if (step == 2) {
      assert(full[100][256] == 0xffff00ff && full[230][150] == 0xff00ffff);
      assert(full[224][256] != full[224][282]);
    }
  }
  mb_host_group_drop(3);
  for (int i = 0; i < 2; ++i) iv_host_destroy(hosts[i]);
}

static void fill_mono_glyph(float *p, int x, int y, int u, int v, float r, float g, float b) {
  rect(p, 1, x, y, 16, 16);
  p[8] = r; p[9] = g; p[10] = b; p[11] = 1;
  p[12] = u; p[13] = v; p[14] = p[15] = 16;
}

static uint32_t setup_glyph_scene(int i, int with_far, int *count) {
  int bits = i + 1;
  float r = (bits & 1) ? 1.0f : 0.0f, g = (bits & 2) ? 1.0f : 0.0f, bl = (bits & 4) ? 1.0f : 0.0f;
  fill_mono_glyph(scene[0], 8, 8, 0, 0, r, g, bl);
  if (with_far) {
    fill_mono_glyph(scene[1], 32, 8, 2048, 256, 0, 1, 0);
    fill_mono_glyph(scene[2], 56, 8, 2048, 0, 1, 0, 0);
    fill_mono_glyph(scene[3], 80, 8, 0, 256, 1, 0, 0);
  }
  *count = with_far ? 4 : 1;
  return 0xff000000u | ((bits & 1) ? 0x00ff0000u : 0) |
         ((bits & 2) ? 0x0000ff00u : 0) | ((bits & 4) ? 0x000000ffu : 0);
}

static iv_result render_atlas_frame(iv_gpu *g, iv_host *h, uint32_t sid, id<MTLTexture> target,
                                    const iv_bounds *b, int count, int upload_x, int upload_y,
                                    const uint8_t *px, uint32_t *out_px) {
  iv_frame f;
  assert(iv_host_begin(h, 0, b, &f) == IV_OK);
  if (px) assert(mb_atlas_upload(0, upload_x, upload_y, 16, 16, px));
  f.instance_count = count;
  f.clear[3] = 1;
  size_t length;
  iv_gpu_lease l, gl;
  assert(iv_layout_encode(h, &f, *scene, 24 * N, bytes, sizeof(bytes), &length, &l) == IV_OK);
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  iv_gpu_pass pass = {.struct_size = sizeof(pass), .backend = IV_GPU_METAL, .surface = sid,
      .native.metal = {(__bridge void *)cb, (__bridge void *)target, NULL}};
  iv_result rc = iv_gpu_encode(g, &pass, bytes, length, &gl);
  if (rc != IV_OK) {
    iv_host_retire(h, &l, IV_CANCELED);
    return rc;
  }
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted)
    fprintf(stderr, "target atlas surface=%u command buffer status %lu: %s\n", sid,
            (unsigned long)cb.status, cb.error ? cb.error.description.UTF8String : "(none)");
  assert(cb.status == MTLCommandBufferStatusCompleted);
  [target getBytes:out_px bytesPerRow:f.width * 4
        fromRegion:MTLRegionMake2D(0, 0, f.width, f.height) mipmapLevel:0];
  assert(iv_gpu_retire(g, &gl) == IV_OK);
  iv_host_retire(h, &l, IV_RELEASED);
  return IV_OK;
}

static void check_atlas_pixels(const uint32_t *px, int w, uint32_t own, int with_far) {
  assert(px[4 * w + 4] == 0xff000000u && px[16 * w + 16] == own);
  if (with_far)
    assert(px[16 * w + 40] == 0xff00ff00u && px[16 * w + 64] == 0xff000000u && px[16 * w + 88] == 0xff000000u);
}

static void check_multi_surface_atlas_budget(id<MTLDevice> device) {
  enum { AW = 128, AH = 48, BASE_N = 7, EXTRA_N = 2 };
  static uint32_t px[AH][AW];
  uint8_t glyph[16 * 16];
  memset(glyph, 255, sizeof(glyph));
  iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V1, .capabilities = IV_CAP_BACKDROP,
      .backend = IV_GPU_METAL, .epoch = 2, .live_bytes = 0,
      .native.metal = {(__bridge void *)device, (__bridge void *)queue}};
  iv_gpu *ag = NULL;
  assert(iv_gpu_create(&d, &ag) == IV_OK);
  iv_bounds b = {.width = AW, .height = AH, .scale = 1};
  iv_host *hosts[BASE_N] = {0}, *extra_hosts[EXTRA_N] = {0};
  id<MTLTexture> targets[BASE_N + EXTRA_N];
  for (int i = 0; i < BASE_N + EXTRA_N; ++i) targets[i] = texture(AW, AH);
  for (int i = 0; i < BASE_N; ++i) {
    assert(iv_host_create(2, (uint32_t)(i + 1), 1, &hosts[i]) == IV_OK);
    assert(iv_gpu_bind(ag, (uint32_t)(i + 1), 1) == IV_OK);
  }
  const int steps[3][2] = {{0, 0}, {1536, 0}, {2048, 256}};
  int count;
  for (int step = 0; step < 3; ++step) {
    for (int i = 0; i < BASE_N; ++i) {
      uint32_t own = setup_glyph_scene(i, step == 2, &count);
      assert(render_atlas_frame(ag, hosts[i], (uint32_t)(i + 1), targets[i], &b, count,
                                steps[step][0], steps[step][1], i == 0 ? glyph : NULL, *px) == IV_OK);
      check_atlas_pixels(*px, AW, own, step == 2);
    }
  }
  int extra_ok = 0, limit_sid = 0;
  for (int e = 0; e < EXTRA_N; ++e) {
    int idx = BASE_N + e;
    uint32_t sid = (uint32_t)(idx + 1), own = setup_glyph_scene(idx % BASE_N, 1, &count);
    assert(iv_host_create(2, sid, 1, &extra_hosts[e]) == IV_OK);
    assert(iv_gpu_bind(ag, sid, 1) == IV_OK);
    iv_result rc = render_atlas_frame(ag, extra_hosts[e], sid, targets[idx], &b, count, 0, 0, NULL, *px);
    if (rc == IV_OK) { check_atlas_pixels(*px, AW, own, 1); ++extra_ok; }
    else { assert(rc == IV_LIMIT); limit_sid = (int)sid; break; }
  }
  assert(limit_sid == 8 || limit_sid == 9);
  for (int i = 0; i < BASE_N; ++i) {
    uint32_t own = setup_glyph_scene(i, 1, &count);
    assert(render_atlas_frame(ag, hosts[i], (uint32_t)(i + 1), targets[i], &b, count, 0, 0, NULL, *px) == IV_OK);
    check_atlas_pixels(*px, AW, own, 1);
  }
  fprintf(stderr, "target multi_surface_atlas_budget: live_surfaces=%d limit_surface=%d status=ok\n",
          BASE_N + extra_ok, limit_sid);
  for (int i = 0; i < BASE_N; ++i) iv_host_destroy(hosts[i]);
  for (int e = 0; e < EXTRA_N; ++e) iv_host_destroy(extra_hosts[e]);
  assert(iv_gpu_destroy(ag) == IV_OK);
}

int main(void) {
  @autoreleasepool {
    check_slots();
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    queue = [device newCommandQueue];
    backdrop = texture(32, 32);
    uint32_t gradient[32][32];
    for (int y = 0; y < 32; y++)
      for (int x = 0; x < 32; x++) gradient[y][x] = 0xff000000 | (x << 19) | (y << 11);
    [backdrop replaceRegion:MTLRegionMake2D(0, 0, 32, 32) mipmapLevel:0 withBytes:gradient bytesPerRow:128];
    iv_gpu_device d = {.struct_size = sizeof(d), .abi_version = IV_WIRE_V1, .capabilities = IV_CAP_BACKDROP,
      .backend = IV_GPU_METAL, .epoch = 1, .native.metal = {(__bridge void *)device, (__bridge void *)queue}};
    assert(iv_gpu_create(&d, &gpu) == IV_OK);
    compare();
    assert(iv_gpu_destroy(gpu) == IV_OK);
    gpu = NULL;
    check_multi_surface_atlas_budget(device);
  }
}
