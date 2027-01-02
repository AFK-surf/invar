// Verifies precompiled Apple Metal shader embedding, hash integrity, INVAR_APPLE_NO_BAKED_SHADERS=1
// fallback, full-batch source retry on baked pipeline failure (no bad library cached, no nil pipe),
// real non-zero blur / Liquid Glass / adaptive / veil / hole / partial-damage execution,
// 3-way byte-for-byte offscreen parity (baked vs source vs full-dirty), and a negative control:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_baked_shaders_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_baked_shaders_test && target/apple_baked_shaders_test
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/CAMetalLayer.h>
#include <objc/runtime.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define MB_RENDER_TEST_HOOKS 1
#import "apple_render.m"
#pragma clang diagnostic pop

id<MTLTexture> mb_image_texture(int iid) {
  (void)iid;
  return nil;
}
id<MTLTexture> mb_stream_texture(int sid) {
  (void)sid;
  return nil;
}
int mb_views_take_moved(void) { return 0; }
int64_t mb_views_z(int32_t vid) { return vid > 0 ? (int64_t)vid : 0; }
int mb_views_frost(int n, const double *frosts) {
  (void)n;
  (void)frosts;
  return 0;
}
int mb_views_count(void) { return 0; }
void mb_views_draw_under(CGContextRef ctx, double scale) {
  (void)ctx;
  (void)scale;
}
void mb_text_set_scale(double scale) { (void)scale; }
void mb_text_flush_ahead(void) {}
void mb_host_gpu_failed(void) {}

static int failed;

#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed++;                                                       \
    }                                                                 \
  } while (0)

// Track actual pipeline bindings via swizzling to prove every shader path ran on the GPU.
static int g_saw_hpipe, g_saw_hopipe, g_saw_ppipe, g_saw_ppipe_deep;
static int g_saw_csub_bgra, g_saw_adpipe, g_saw_veilpipe;
static IMP g_orig_set_rps;
static int g_rps_hooked;

static void hook_set_rps(id self, SEL cmd, id<MTLRenderPipelineState> ps) {
  if (ps) {
    if (ps == hpipe) g_saw_hpipe++;
    if (ps == hopipe) g_saw_hopipe++;
    if (ps == ppipe) g_saw_ppipe++;
    if (ps == ppipe_deep) g_saw_ppipe_deep++;
    if (ps == csub_bgra) g_saw_csub_bgra++;
    if (ps == adpipe) g_saw_adpipe++;
    if (ps == veilpipe) g_saw_veilpipe++;
  }
  ((void (*)(id, SEL, id<MTLRenderPipelineState>))g_orig_set_rps)(self, cmd, ps);
}

static void install_rps_hook(void) {
  if (g_rps_hooked || !off_target || !queue) return;
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = off_target;
  rp.colorAttachments[0].loadAction = MTLLoadActionDontCare;
  rp.colorAttachments[0].storeAction = MTLStoreActionDontCare;
  id<MTLRenderCommandEncoder> enc = [cb renderCommandEncoderWithDescriptor:rp];
  if (!enc) return;
  Method m = class_getInstanceMethod([enc class], @selector(setRenderPipelineState:));
  if (m) {
    g_orig_set_rps = method_setImplementation(m, (IMP)hook_set_rps);
    g_rps_hooked = 1;
  }
  [enc endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
}

static void reset_rps_counts(void) {
  g_saw_hpipe = g_saw_hopipe = g_saw_ppipe = g_saw_ppipe_deep = 0;
  g_saw_csub_bgra = g_saw_adpipe = g_saw_veilpipe = 0;
}

static void rect_at(float *a, float x, float y, float w, float h, int kind, float r, float g, float b, float rad) {
  memset(a, 0, sizeof(float) * MB_INST);
  a[0] = x;
  a[1] = y;
  a[2] = w;
  a[3] = h;
  a[5] = (float)kind;
  a[8] = r;
  a[9] = g;
  a[10] = b;
  a[11] = 1.0f;
  a[16] = 0.0f;
  a[17] = 0.0f;
  a[18] = 400.0f;
  a[19] = 300.0f;
  a[36] = a[37] = a[38] = a[39] = rad;
}

static void build_scene(float *sc, int frame2, int mutate_color) {
  enum { N = 8 };
  memset(sc, 0, sizeof(float) * N * MB_INST);

  // 0: Background dark/blue band (top half) so frosted glass, liquid glass, and adaptive veil sample contrast.
  rect_at(sc + 0 * MB_INST, 0, 0, 400, 120, 0, 0.14f, 0.24f, 0.42f, 0.0f);

  // 1: Smooth rounded rect covering logical (20..140, 140..220) -> physical (40..280, 280..440) @2x.
  // Contains physical pixel (160, 360): red in frame 1, green in frame 2.
  if (!frame2) {
    rect_at(sc + 1 * MB_INST, 20, 140, 120, 80, 0, 0.90f, 0.15f, 0.15f, 16.0f);
  } else if (mutate_color) {
    rect_at(sc + 1 * MB_INST, 20, 140, 120, 80, 0, 0.15f, 0.70f, 0.25f, 16.0f);
  } else {
    rect_at(sc + 1 * MB_INST, 20, 140, 120, 80, 0, 0.15f, 0.85f, 0.25f, 16.0f);
  }
  sc[1 * MB_INST + 28] = sc[1 * MB_INST + 29] = sc[1 * MB_INST + 30] = sc[1 * MB_INST + 31] = 0.6f;

  // 2: Soft shadow (kind 2)
  rect_at(sc + 2 * MB_INST, 180, 140, 140, 80, 2, 0.0f, 0.0f, 0.0f, 18.0f);
  sc[2 * MB_INST + 11] = 0.35f;
  sc[2 * MB_INST + 4] = 12.0f;

  // 3: Atlas text glyph (kind 7)
  rect_at(sc + 3 * MB_INST, 40, 240, 32, 32, 7, 0.10f, 0.10f, 0.12f, 0.0f);
  sc[3 * MB_INST + 12] = 0.0f;
  sc[3 * MB_INST + 13] = 0.0f;
  sc[3 * MB_INST + 14] = 16.0f;
  sc[3 * MB_INST + 15] = 16.0f;

  // 4: Real frosted glass capsule (slot 7 = non-zero blur 14.0, slot 15 = 1, matches batch_test frosted()).
  float *fr = sc + 4 * MB_INST;
  rect_at(fr, 40, 36, 200, 56, 5, 0.90f, 0.90f, 0.95f, 0.0f);
  fr[4] = 10.0f;
  fr[6] = 1.0f;
  fr[7] = 14.0f;
  fr[11] = 0.35f;
  fr[15] = 1.0f;
  fr[20] = -1.0f;

  // 5: Real Liquid Glass pill (slot 7 = non-zero blur 12.0, slot 14 = -1 adaptive, matches batch_test liquid()).
  float *lq = sc + 5 * MB_INST;
  rect_at(lq, 260, 24, 110, 64, 6, 1.0f, 1.0f, 1.0f, 0.0f);
  lq[4] = 32.0f;
  lq[6] = 1.0f;
  lq[7] = 12.0f;
  lq[11] = 0.35f;
  lq[14] = -1.0f;
  lq[15] = 1.0f;
  lq[20] = -2.0f;
  lq[21] = 4.0f;

  // 6: Bare adaptive text over dark band (exercises veilpipe).
  rect_at(sc + 6 * MB_INST, 280, 100, 24, 24, 7, 0.12f, 0.12f, 0.14f, 0.0f);
  sc[6 * MB_INST + 6] = 7.0f;
  sc[6 * MB_INST + 14] = 16.0f;
  sc[6 * MB_INST + 15] = 16.0f;
  sc[6 * MB_INST + 21] = 292.0f;
  sc[6 * MB_INST + 22] = 112.0f;
  sc[6 * MB_INST + 23] = -(12.0f * 4096.0f + 12.0f);

  // 7: Native hole (exercises hopipe).
  rect_at(sc + 7 * MB_INST, 220, 230, 80, 40, 9, 0.0f, 0.0f, 0.0f, 10.0f);
}

static void pixel_rgba(const uint8_t *px, int w, int x, int y, int out[4]) {
  const uint8_t *p = px + ((size_t)y * (size_t)w + (size_t)x) * 4u;
  // read_texture returns BGRA8 bytes on Metal off_target.
  out[0] = p[2];
  out[1] = p[1];
  out[2] = p[0];
  out[3] = p[3];
}

static uint8_t *render_parity_scene_ex(int do_init, int partial_frame2, int mutate_color, int *out_w, int *out_h) {
  const double W = 400.0, H = 300.0, S = 2.0;
  if (do_init) {
    CHECK(mb_render_init_offscreen(W, H, S) == 1);
    install_rps_hook();
    // Upload a deterministic synthetic glyph block into atlas slot (0,0,16,16).
    uint8_t glyph[16 * 16];
    for (int y = 0; y < 16; y++) {
      for (int x = 0; x < 16; x++) {
        int dx = x - 8, dy = y - 8;
        int d2 = dx * dx + dy * dy;
        glyph[y * 16 + x] = d2 <= 25 ? 255 : (d2 <= 49 ? 140 : 0);
      }
    }
    CHECK(mb_atlas_upload(0, 0, 0, 16, 16, glyph) == 1);
  }
  off_ok = 0;
  glass_free();
  mb_render_adaptive_reset();
  ad_rb_force_off = 1;
  ad_fixed_dt = 1.0 / 60.0;

  enum { N = 8 };
  float sc[N * MB_INST];
  double tm[2] = {0.0, 0.0};

  // Frame 1: full frame with red rounded rect + blur/liquid glass + veil + hole.
  reset_rps_counts();
  int blur0 = blurs_made;
  build_scene(sc, 0, 0);
  mb_host_render_dirty(0, 0, W, H);
  mb_render_draw_timed(sc, N, 0.96, 0.96, 0.97, tm);
  CHECK(tm[0] > 0.0);
  CHECK(blurs_made > blur0);
  CHECK(g_saw_ppipe > 0 || g_saw_ppipe_deep > 0);
  CHECK(g_saw_csub_bgra > 0);
  CHECK(g_saw_adpipe > 0);
  CHECK(g_saw_veilpipe > 0);
  CHECK(g_saw_hopipe > 0);
  CHECK(rw->ad_tex[0] != nil);
  CHECK(rw->veil_slots[0].who == 7.0f && rw->veil_tex[0] != nil);

  int w1 = 0, h1 = 0;
  uint8_t *px1 = read_texture(off_target, &w1, &h1);
  CHECK(px1 != NULL && w1 == (int)(W * S) && h1 == (int)(H * S));
  if (px1) {
    int c1[4];
    pixel_rgba(px1, w1, 160, 360, c1);
    // Frame 1 physical (160, 360) must be genuinely red (non-blank canvas).
    CHECK(c1[0] > 200 && c1[1] < 100 && c1[2] < 100);
    free(px1);
  }

  // Frame 2: change rounded rect at (20..140, 140..220) from red to green.
  reset_rps_counts();
  build_scene(sc, 1, mutate_color);
  if (partial_frame2) {
    mb_host_render_dirty(16, 136, 128, 88);
  } else {
    // True cold full-frame reference: clear off_ok and glass/veil textures while keeping the same ad_fixed_dt.
    off_ok = 0;
    glass_free();
    mb_host_render_dirty(0, 0, -1, -1);
  }
  tm[0] = tm[1] = 0.0;
  mb_render_draw_timed(sc, N, 0.96, 0.96, 0.97, tm);
  CHECK(tm[0] > 0.0);
  if (partial_frame2) {
    CHECK(g_saw_hpipe > 0);
  } else {
    CHECK(g_saw_hpipe == 0);
  }

  uint8_t *px2 = read_texture(off_target, out_w, out_h);
  CHECK(px2 != NULL && *out_w == (int)(W * S) && *out_h == (int)(H * S));
  if (px2) {
    int c2[4];
    pixel_rgba(px2, *out_w, 160, 360, c2);
    // Frame 2 physical (160, 360) must genuinely change to green.
    CHECK(c2[1] > 160 && c2[0] < 100);
  }

  ad_rb_force_off = -1;
  ad_fixed_dt = 0.0;
  return px2;
}

static uint8_t *render_parity_scene(int partial_frame2, int mutate_color, int *out_w, int *out_h) {
  return render_parity_scene_ex(1, partial_frame2, mutate_color, out_w, out_h);
}

static int write_pixels(const char *path, int w, int h, const uint8_t *px) {
  FILE *f = fopen(path, "wb");
  if (!f) return 0;
  size_t n = (size_t)w * (size_t)h * 4u;
  int ok = fwrite(&w, sizeof(w), 1, f) == 1 && fwrite(&h, sizeof(h), 1, f) == 1 && fwrite(px, 1, n, f) == n;
  fclose(f);
  return ok;
}

static uint8_t *read_all(const char *path, size_t *out_n) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (sz <= 0) {
    fclose(f);
    return NULL;
  }
  uint8_t *buf = (uint8_t *)malloc((size_t)sz);
  if (!buf || fread(buf, 1, (size_t)sz, f) != (size_t)sz) {
    free(buf);
    fclose(f);
    return NULL;
  }
  fclose(f);
  *out_n = (size_t)sz;
  return buf;
}

static size_t compare_pixels(const char *path_a, const char *path_b, int *out_w, int *out_h, int *out_max_diff) {
  size_t na = 0, nb = 0;
  uint8_t *ba = read_all(path_a, &na);
  uint8_t *bb = read_all(path_b, &nb);
  size_t diff_px = SIZE_MAX;
  if (ba && bb && na == nb && na > 8) {
    int wa = 0, ha = 0, wb = 0, hb = 0;
    memcpy(&wa, ba, 4);
    memcpy(&ha, ba + 4, 4);
    memcpy(&wb, bb, 4);
    memcpy(&hb, bb + 4, 4);
    if (wa == wb && ha == hb) {
      *out_w = wa;
      *out_h = ha;
      size_t nbytes = na - 8;
      diff_px = 0;
      int max_diff = 0;
      for (size_t i = 0; i + 3 < nbytes; i += 4) {
        int px_diff = 0;
        for (int c = 0; c < 4; c++) {
          int d = abs((int)ba[8 + i + c] - (int)bb[8 + i + c]);
          if (d > max_diff) max_diff = d;
          if (d > 0) px_diff = 1;
        }
        diff_px += (size_t)px_diff;
      }
      *out_max_diff = max_diff;
    }
  }
  free(ba);
  free(bb);
  return diff_px;
}

static int run_child(const char *exe, const char *mode, const char *out_path) {
  char *argv[] = {(char *)exe, (char *)mode, (char *)out_path, NULL};
  pid_t pid = 0;
  int rc = posix_spawn(&pid, exe, NULL, NULL, argv, environ);
  if (rc != 0) {
    fprintf(stderr, "posix_spawn failed: %d\n", rc);
    return -1;
  }
  int status = 0;
  if (waitpid(pid, &status, 0) < 0) return -1;
  if (!WIFEXITED(status)) return -1;
  return WEXITSTATUS(status);
}

static void check_expected_function_names(id<MTLLibrary> lib) {
  CHECK(lib != nil);
  if (!lib) return;
  NSSet<NSString *> *names = [NSSet setWithArray:lib.functionNames];
  static NSString *const kExpectedFunctions[] = {
      @"vmain", @"fmain", @"fflat", @"vfast_ui", @"ffast_ui", @"frect",
      @"vpost", @"fcopy", @"fcopy_sub", @"fpost", @"fad_peak", @"fad", @"fveil",
  };
  for (size_t i = 0; i < sizeof(kExpectedFunctions) / sizeof(kExpectedFunctions[0]); i++) {
    CHECK([names containsObject:kExpectedFunctions[i]]);
  }
}

@interface MBNullFuncLibraryProxy : NSProxy
@property(nonatomic, strong) id<MTLLibrary> real;
@property(nonatomic, copy) NSString *hideName;
- (instancetype)initWithLibrary:(id<MTLLibrary>)real hideName:(NSString *)hideName;
@end

@implementation MBNullFuncLibraryProxy
- (instancetype)initWithLibrary:(id<MTLLibrary>)real hideName:(NSString *)hideName {
  _real = real;
  _hideName = [hideName copy];
  return self;
}
- (id<MTLFunction>)newFunctionWithName:(NSString *)functionName {
  if ([functionName isEqualToString:_hideName]) return nil;
  return [_real newFunctionWithName:functionName];
}
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {
  return [(id)_real methodSignatureForSelector:sel];
}
- (void)forwardInvocation:(NSInvocation *)inv {
  [inv invokeWithTarget:_real];
}
@end

static id<MTLLibrary> wrap_hide_fcopy(id<MTLLibrary> real) {
  return (id<MTLLibrary>)[[MBNullFuncLibraryProxy alloc] initWithLibrary:real hideName:@"fcopy"];
}

static void reset_render_globals_for_test(void) {
  if (kinds_made) dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
  os_unfair_lock_lock(&pipe_cache_mu);
  pipe_cache = (MBPipeCache){0};
  os_unfair_lock_unlock(&pipe_cache_mu);
  for (int i = 0; i < MB_KINDS; ++i) {
    kpipe[i] = nil;
    atomic_store_explicit(&kpipe_state[i], 0, memory_order_release);
  }
  shader_lib = nil;
  mpipe = hpipe = hopipe = fpipe = rpipe_rect = rpipe_ui = nil;
  rpipe_off = rpipe_rect_off = rpipe_ui_off = nil;
  ppipe = ppipe_deep = cpipe = csub_bgra = csub_rgba = csub_deep = nil;
  adpipe = adpeakpipe = veilpipe = nil;
  atomic_store_explicit(&mb_shader_lib_from_baked, 0, memory_order_release);
  atomic_store_explicit(&mb_test_baked_retry_count, 0, memory_order_release);
  atomic_store_explicit(&mb_test_fail_baked_fpost16, 0, memory_order_release);
  atomic_store_explicit(&mb_test_fail_source_frect, 0, memory_order_release);
  atomic_store_explicit(&mb_test_fail_source_adpipe, 0, memory_order_release);
  atomic_store_explicit(&mb_test_fail_both_mpipe, 0, memory_order_release);
  mb_test_wrap_baked_lib = NULL;
}

static int check_init_state(int expect_baked) {
  if (!MTLCreateSystemDefaultDevice()) {
    printf("apple_baked_shaders_test: skipped (no Metal device)\n");
    return 77;
  }
  dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
  CHECK(shader_lib != nil);
  check_expected_function_names(shader_lib);
  CHECK(mpipe != nil && hpipe != nil && hopipe != nil && fpipe != nil);
  CHECK(rpipe_rect != nil && rpipe_ui != nil && cpipe != nil);
  CHECK(ppipe != nil && ppipe_deep != nil);
  CHECK(csub_bgra != nil && csub_rgba != nil && csub_deep != nil);
  CHECK(adpipe != nil && adpeakpipe != nil && veilpipe != nil);

#if MB_APPLE_SHADERS_BAKED_AVAILABLE
  const char *src_utf8 = [shader_src UTF8String];
  size_t src_len = src_utf8 ? strlen(src_utf8) : 0;
  CHECK(src_len == mb_apple_shader_src_len);
  CHECK(mb_apple_fnv1a64(src_utf8, src_len) == mb_apple_shader_src_hash);
  CHECK(atomic_load_explicit(&mb_shader_lib_from_baked, memory_order_acquire) == expect_baked);
#else
  (void)expect_baked;
  CHECK(atomic_load_explicit(&mb_shader_lib_from_baked, memory_order_acquire) == 0);
#endif
  return 0;
}

static int child_baked_mode(const char *p_baked, const char *p_full, const char *p_mut) {
  @autoreleasepool {
    int rc = check_init_state(1);
    if (rc == 77) return 77;

    // Run partial, cold full-frame, and mutated partial in a single initialized child process.
    int w = 0, h = 0;
    uint8_t *px = render_parity_scene_ex(1, 1, 0, &w, &h);
    CHECK(px != NULL && write_pixels(p_baked, w, h, px));
    free(px);

    px = render_parity_scene_ex(0, 0, 0, &w, &h);
    CHECK(px != NULL && write_pixels(p_full, w, h, px));
    free(px);

    px = render_parity_scene_ex(0, 1, 1, &w, &h);
    CHECK(px != NULL && write_pixels(p_mut, w, h, px));
    free(px);
    return failed ? 1 : 0;
  }
}

static int child_mode(int expect_baked, int partial_frame2, int mutate_color, const char *out_path) {
  @autoreleasepool {
    int rc = check_init_state(expect_baked);
    if (rc == 77) return 77;

    int w = 0, h = 0;
    uint8_t *px = render_parity_scene(partial_frame2, mutate_color, &w, &h);
    CHECK(px != NULL && write_pixels(out_path, w, h, px));
    free(px);
    return failed ? 1 : 0;
  }
}

static int child_fault_inject(void) {
  @autoreleasepool {
    if (!MTLCreateSystemDefaultDevice()) {
      printf("apple_baked_shaders_test: skipped (no Metal device)\n");
      return 77;
    }
    dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
#if MB_APPLE_SHADERS_BAKED_AVAILABLE
    // Case 1: baked fpost RGBA16Float pipeline returns nil -> full-batch source retry, no bad cache.
    reset_render_globals_for_test();
    atomic_store_explicit(&mb_test_fail_baked_fpost16, 1, memory_order_release);

    CHECK(prepare_pipelines() == YES);
    CHECK(atomic_load_explicit(&mb_test_baked_retry_count, memory_order_acquire) == 1);
    CHECK(atomic_load_explicit(&mb_shader_lib_from_baked, memory_order_acquire) == 0);
    CHECK(shader_lib != nil && ppipe_deep != nil && mpipe != nil && veilpipe != nil);

    os_unfair_lock_lock(&pipe_cache_mu);
    id<MTLLibrary> cached_lib = pipe_cache.lib;
    BOOL cached_from_baked = pipe_cache.from_baked;
    os_unfair_lock_unlock(&pipe_cache_mu);
    CHECK(cached_lib != nil && cached_lib == shader_lib && cached_from_baked == NO);

    // Second prepare_pipelines() on the same device must hit the valid source cache and never re-enter baked.
    CHECK(prepare_pipelines() == YES);
    CHECK(atomic_load_explicit(&mb_test_baked_retry_count, memory_order_acquire) == 1);
    CHECK(atomic_load_explicit(&mb_shader_lib_from_baked, memory_order_acquire) == 0);
    CHECK(ppipe_deep != nil && shader_lib == cached_lib);

    // Confirm rendering still succeeds end-to-end after fallback recovery.
    int w = 0, h = 0;
    uint8_t *px = render_parity_scene(1, 0, &w, &h);
    CHECK(px != NULL);
    free(px);

    // Case 2: baked library returns nil for fcopy -> make_post_pipe returns nil -> full-batch source retry.
    reset_render_globals_for_test();
    mb_test_wrap_baked_lib = wrap_hide_fcopy;
    CHECK(prepare_pipelines() == YES);
    mb_test_wrap_baked_lib = NULL;
    CHECK(atomic_load_explicit(&mb_test_baked_retry_count, memory_order_acquire) == 1);
    CHECK(atomic_load_explicit(&mb_shader_lib_from_baked, memory_order_acquire) == 0);
    CHECK(cpipe != nil && shader_lib != nil);
    os_unfair_lock_lock(&pipe_cache_mu);
    id<MTLLibrary> cached_lib2 = pipe_cache.lib;
    BOOL cached_from_baked2 = pipe_cache.from_baked;
    os_unfair_lock_unlock(&pipe_cache_mu);
    CHECK(cached_lib2 != nil && cached_lib2 == shader_lib && cached_from_baked2 == NO);
    CHECK(prepare_pipelines() == YES);
    CHECK(atomic_load_explicit(&mb_test_baked_retry_count, memory_order_acquire) == 1);
    CHECK(atomic_load_explicit(&mb_shader_lib_from_baked, memory_order_acquire) == 0);
    CHECK(shader_lib == cached_lib2 && cpipe != nil);

    // Case 3: source-only missing optional frect (rpipe_rect) -> still succeeds, renders, and skips caching.
    reset_render_globals_for_test();
    setenv("INVAR_APPLE_NO_BAKED_SHADERS", "1", 1);
    atomic_store_explicit(&mb_test_fail_source_frect, 1, memory_order_release);
    CHECK(prepare_pipelines() == YES);
    atomic_store_explicit(&mb_test_fail_source_frect, 0, memory_order_release);
    unsetenv("INVAR_APPLE_NO_BAKED_SHADERS");
    CHECK(mpipe != nil && rpipe_rect == nil && rpipe_rect_off == nil);
    CHECK(atomic_load_explicit(&mb_shader_lib_from_baked, memory_order_acquire) == 0);
    os_unfair_lock_lock(&pipe_cache_mu);
    id<MTLLibrary> cached_lib3 = pipe_cache.lib;
    os_unfair_lock_unlock(&pipe_cache_mu);
    CHECK(cached_lib3 == nil);
    px = render_parity_scene(1, 0, &w, &h);
    CHECK(px != NULL);
    free(px);

    // Case 4: both paths missing required mpipe -> prepare_pipelines returns NO, prepare_gpu clears dev/queue,
    // mb_render_init_offscreen returns 0, and cache remains empty.
    reset_render_globals_for_test();
    atomic_store_explicit(&mb_test_fail_both_mpipe, 1, memory_order_release);
    CHECK(prepare_pipelines() == NO);
    CHECK(shader_lib == nil && mpipe == nil);
    os_unfair_lock_lock(&pipe_cache_mu);
    id<MTLLibrary> cached_lib4 = pipe_cache.lib;
    os_unfair_lock_unlock(&pipe_cache_mu);
    CHECK(cached_lib4 == nil);
    prepare_gpu();
    atomic_store_explicit(&mb_test_fail_both_mpipe, 0, memory_order_release);
    CHECK(dev == nil && queue == nil && shader_lib == nil);
    CHECK(mb_render_init_offscreen(400.0, 300.0, 2.0) == 0);
    os_unfair_lock_lock(&pipe_cache_mu);
    CHECK(pipe_cache.lib == nil);
    os_unfair_lock_unlock(&pipe_cache_mu);

    // Case 5: source-only missing required adpipe (fad) -> prepare_pipelines returns NO, cache empty,
    // prepare_gpu clears dev/queue, mb_render_init_offscreen returns 0.
    reset_render_globals_for_test();
    setenv("INVAR_APPLE_NO_BAKED_SHADERS", "1", 1);
    atomic_store_explicit(&mb_test_fail_source_adpipe, 1, memory_order_release);
    dev = MTLCreateSystemDefaultDevice();
    queue = [dev newCommandQueue];
    CHECK(prepare_pipelines() == NO);
    CHECK(shader_lib == nil && adpipe == nil);
    os_unfair_lock_lock(&pipe_cache_mu);
    CHECK(pipe_cache.lib == nil);
    os_unfair_lock_unlock(&pipe_cache_mu);
    prepare_gpu();
    atomic_store_explicit(&mb_test_fail_source_adpipe, 0, memory_order_release);
    unsetenv("INVAR_APPLE_NO_BAKED_SHADERS");
    CHECK(dev == nil && queue == nil && shader_lib == nil);
    CHECK(mb_render_init_offscreen(400.0, 300.0, 2.0) == 0);
    os_unfair_lock_lock(&pipe_cache_mu);
    CHECK(pipe_cache.lib == nil);
    os_unfair_lock_unlock(&pipe_cache_mu);
#endif
    return failed ? 1 : 0;
  }
}

#if TARGET_OS_IOS && !TARGET_OS_MACCATALYST
// Exercise both library paths in one process. A whitespace edit preserves the
// shader semantics and byte length while making the embedded hash stale.
static int ios_library_test(void) {
  @autoreleasepool {
    dispatch_group_wait(prepared, DISPATCH_TIME_FOREVER);
    if (!dev && !MTLCreateSystemDefaultDevice()) {
      printf("apple_baked_shaders_test: skipped (no Metal device)\n");
      return 0;
    }
    if (!dev || !mb_shader_lib_from_baked) {
      fprintf(stderr, "initial setup did not produce a device and a baked library\n");
      return 1;
    }
    NSString *original = shader_src;
    NSString *edited = [original stringByReplacingOccurrencesOfString:@"using namespace metal;"
                                                            withString:@"using\tnamespace metal;"];
    CHECK([edited length] == [original length] && ![edited isEqualToString:original]);
    uint8_t *reference = NULL;
    int width = 0, height = 0;
    for (int i = 0; i < 16; i++) {
      @autoreleasepool {
        BOOL baked = i % 4 == 0 || i % 4 == 3;
        reset_render_globals_for_test();
        shader_src = baked ? original : edited;
        double start = CACurrentMediaTime();
        if (!prepare_pipelines()) {
          fprintf(stderr, "prepare_pipelines failed at sample %d\n", i);
          failed++;
          break;
        }
        double ms = (CACurrentMediaTime() - start) * 1000.0;
        CHECK(mb_shader_lib_from_baked == baked);
        printf("prepare_pipelines sample=%d from_baked=%d ms=%.3f\n", i, (int)mb_shader_lib_from_baked, ms);
        if (i < 2) {
          int w = 0, h = 0;
          uint8_t *px = render_parity_scene(1, 0, &w, &h);
          if (!px) {
            fprintf(stderr, "parity scene returned no pixels at sample %d\n", i);
            failed++;
            break;
          }
          if (i == 0) {
            reference = px;
            width = w;
            height = h;
          } else {
            CHECK(width == w && height == h);
            if (width == w && height == h) {
              size_t diff = 0;
              for (size_t j = 0; j < (size_t)w * h; j++)
                diff += memcmp(px + 4*j, reference + 4*j, 4) != 0;
              printf("baked vs stale hash: %dx%d differing_pixels=%zu\n", w, h, diff);
              CHECK(diff == 0);
            }
            free(px);
          }
        }
      }
    }
    free(reference);
    shader_src = original;
    if (!failed) {
      reset_render_globals_for_test();
      CHECK(setenv("INVAR_APPLE_NO_BAKED_SHADERS", "1", 1) == 0);
      CHECK(prepare_pipelines() && shader_lib && !mb_shader_lib_from_baked);
      unsetenv("INVAR_APPLE_NO_BAKED_SHADERS");
      if (!failed) puts("iOS baked opt-out: source library loaded");
    }
    return failed ? 1 : 0;
  }
}
#endif

int main(int argc, char **argv) {
#if TARGET_OS_IOS && !TARGET_OS_MACCATALYST
  return ios_library_test();
#endif
  if (argc == 5 && strcmp(argv[1], "--child-baked") == 0) return child_baked_mode(argv[2], argv[3], argv[4]);
  if (argc == 3 && strcmp(argv[1], "--child-source") == 0) return child_mode(0, 1, 0, argv[2]);
  if (argc == 2 && strcmp(argv[1], "--child-fault-inject") == 0) return child_fault_inject();

  @autoreleasepool {
    if (!MTLCreateSystemDefaultDevice()) {
      printf("apple_baked_shaders_test: skipped (no Metal device)\n");
      return 0;
    }
    const char *tmp = getenv("TMPDIR");
    if (!tmp || !tmp[0]) tmp = "/tmp";
    char p_baked[1024], p_src[1024], p_full[1024], p_mut[1024];
    snprintf(p_baked, sizeof(p_baked), "%s/invar-baked-XXXXXX", tmp);
    snprintf(p_src, sizeof(p_src), "%s/invar-src-XXXXXX", tmp);
    snprintf(p_full, sizeof(p_full), "%s/invar-full-XXXXXX", tmp);
    snprintf(p_mut, sizeof(p_mut), "%s/invar-mut-XXXXXX", tmp);
    int fd_a = mkstemp(p_baked), fd_b = mkstemp(p_src), fd_c = mkstemp(p_full), fd_d = mkstemp(p_mut);
    CHECK(fd_a >= 0 && fd_b >= 0 && fd_c >= 0 && fd_d >= 0);
    if (fd_a >= 0) close(fd_a);
    if (fd_b >= 0) close(fd_b);
    if (fd_c >= 0) close(fd_c);
    if (fd_d >= 0) close(fd_d);

    unsetenv("INVAR_APPLE_NO_BAKED_SHADERS");
    char *baked_argv[] = {argv[0], "--child-baked", p_baked, p_full, p_mut, NULL};
    pid_t baked_pid = 0;
    int rc_a = -1;
    if (posix_spawn(&baked_pid, argv[0], NULL, NULL, baked_argv, environ) == 0) {
      int baked_status = 0;
      if (waitpid(baked_pid, &baked_status, 0) > 0 && WIFEXITED(baked_status)) rc_a = WEXITSTATUS(baked_status);
    }
    if (rc_a == 77) {
      unlink(p_baked);
      unlink(p_src);
      unlink(p_full);
      unlink(p_mut);
      return 0;
    }
    CHECK(rc_a == 0);

    setenv("INVAR_APPLE_NO_BAKED_SHADERS", "1", 1);
    CHECK(run_child(argv[0], "--child-source", p_src) == 0);
    unsetenv("INVAR_APPLE_NO_BAKED_SHADERS");

    char *fi_argv[] = {argv[0], "--child-fault-inject", NULL};
    pid_t fi_pid = 0;
    CHECK(posix_spawn(&fi_pid, argv[0], NULL, NULL, fi_argv, environ) == 0);
    int fi_status = 0;
    CHECK(waitpid(fi_pid, &fi_status, 0) > 0 && WIFEXITED(fi_status) && WEXITSTATUS(fi_status) == 0);

    int w = 0, h = 0, max_diff = 0;
    size_t diff_bs = compare_pixels(p_baked, p_src, &w, &h, &max_diff);
    CHECK(diff_bs == 0);
    if (diff_bs != 0)
      fprintf(stderr, "baked vs source mismatch: %zu px (max_diff=%d)\n", diff_bs, max_diff);

    int wf = 0, hf = 0, max_diff_f = 0;
    size_t diff_bf = compare_pixels(p_baked, p_full, &wf, &hf, &max_diff_f);
    CHECK(diff_bf == 0);
    if (diff_bf != 0)
      fprintf(stderr, "baked partial vs full mismatch: %zu px (max_diff=%d)\n", diff_bf, max_diff_f);

    int wm = 0, hm = 0, max_diff_m = 0;
    size_t diff_bm = compare_pixels(p_baked, p_mut, &wm, &hm, &max_diff_m);
    CHECK(diff_bm > 0 && diff_bm != SIZE_MAX);

    unlink(p_baked);
    unlink(p_src);
    unlink(p_full);
    unlink(p_mut);

    if (!failed) {
      printf("apple_baked_shaders_test: OK (baked=%d, %dx%d, bs=%zu, bf=%zu, neg=%zu, fault_inject=ok)\n",
             MB_APPLE_SHADERS_BAKED_AVAILABLE, w, h, diff_bs, diff_bf, diff_bm);
    }
    return failed ? 1 : 0;
  }
}
