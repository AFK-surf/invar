// Metal renderer: glass blurs written straight into their slot (blur_into, the same texels to the byte as the level
// they were left in), the glass groups a missed capture finds unchanged after it captured in the same break of the
// frame's pass (encode's lookahead: fewer passes and copies, the frame to the byte the same), adaptive glass's
// settling ended once its state is read back as left as it was (ad_conv_serial: the frames after it the same, fewer
// of them), and a settle step's frame taken over by the app's not counted as dropped:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_render_batch_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_render_batch_test && target/apple_render_batch_test
#import <IOSurface/IOSurfaceObjC.h>
#include <objc/runtime.h>
#include <stdio.h>
// next_room's realloc failed on purpose (memory out) while test_fail_next_room is set
static int test_fail_next_room;
static long test_next_room_reallocs;
static void *test_next_realloc(void *p, size_t n) {
  test_next_room_reallocs++;
  return test_fail_next_room ? NULL : realloc(p, n);
}
#define MB_RENDER_NEXT_REALLOC(p, n) test_next_realloc((p), (n))
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#define MB_RENDER_TEST_HOOKS 1
#import "apple_render.m"
#pragma clang diagnostic pop

static void ad_rb_test_release(MBRenderWin *w) {
  uint32_t m = atomic_exchange(&ad_rb_test_held_mask, 0);
  uint64_t ser = atomic_exchange(&ad_rb_test_held_serial, 0);
  if (!w || !m || !ser) return;
  for (int s = 0; s < MB_ADAPTIVE_MAX; s++) {
    if (!(m & (1u << s))) continue;
    uint64_t was = atomic_load_explicit(&ad_conv(w)[s], memory_order_relaxed);
    while (was < ser &&
           !atomic_compare_exchange_weak_explicit(&ad_conv(w)[s], &was, ser, memory_order_release,
                                                  memory_order_relaxed)) {
    }
  }
}

// (picture 42: one dark texel, (40, 44, 47), test_picture_takes_ring's)
static id<MTLTexture> test_dark_pic;
id<MTLTexture> mb_image_texture(int iid) { return iid == 42 ? test_dark_pic : nil; }
id<MTLTexture> mb_stream_texture(int sid) { (void)sid; return nil; }
int mb_views_take_moved(void) { return 0; }
// (what the frames tell the views of their frosts: counted, the last count and entries kept)
static int test_views_frost_calls, test_views_frost_last_n = -1, test_views_frost_able;
static double test_views_frost_last[MB_FROSTS * MB_FROST_N];
static int64_t test_views_z[128];
int64_t mb_views_z(int32_t vid) {
  if (vid <= 0) return 0;
  if (vid < 128 && test_views_z[vid] != 0) return test_views_z[vid] > 0 ? test_views_z[vid] : 0;
  return (int64_t)vid;
}
int mb_views_frost(int n, const double *frosts) {
  test_views_frost_calls++;
  test_views_frost_last_n = n;
  if (n > 0 && frosts) {
    int copy_n = n < MB_FROSTS ? n : MB_FROSTS;
    memcpy(test_views_frost_last, frosts, (size_t)copy_n * MB_FROST_N * sizeof(double));
  }
  return test_views_frost_able;
}
int mb_views_count(void) { return 0; }
void mb_views_draw_under(CGContextRef ctx, double scale) { (void)ctx, (void)scale; }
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

// (the encoders a frame makes, counted as the command buffers make them)
static long layer_clears, layer_copies, layer_posts;
static long n_enc, n_blit, n_inst;
static long n_enc_cv, n_enc_lv0_load, n_enc_lv0_dc, n_enc_adrb_load, n_enc_adrb_dc;
static id<MTLTexture> watch_cv;
static int watch_load_actions;
static IMP orig_enc, orig_blit, orig_draw_inst;
static int draw_inst_hooked;
static void count_draw_inst(id self, SEL cmd, MTLPrimitiveType pt, NSUInteger vs, NSUInteger vc, NSUInteger ic,
                            NSUInteger bi) {
  n_inst += (long)ic;
  ((void (*)(id, SEL, MTLPrimitiveType, NSUInteger, NSUInteger, NSUInteger, NSUInteger))orig_draw_inst)(
      self, cmd, pt, vs, vc, ic, bi);
}
static id count_enc(id self, SEL cmd, MTLRenderPassDescriptor *d) {
  n_enc++;
  if (watch_load_actions && d) {
    id<MTLTexture> tex = d.colorAttachments[0].texture;
    MTLLoadAction la = d.colorAttachments[0].loadAction;
    if (tex && la == MTLLoadActionClear) {
      if (tex == bl_tex[0] || tex == bl_tex[1]) layer_clears++;
      if (tex == lv[0]) layer_copies++;
      if (tex == lv[1] || tex == lv[2] || tex == lv[3] || tex == ltmp) layer_posts++;
    }
    if (watch_cv && tex == watch_cv) n_enc_cv++;
    if (lv[0] && tex == lv[0]) {
      if (la == MTLLoadActionLoad) n_enc_lv0_load++;
      else if (la == MTLLoadActionDontCare) n_enc_lv0_dc++;
    }
    if (rw && tex) {
      for (int i = 0; i < MB_AD_RB_N; i++) {
        if (rw->ad_rb_tex[i] && tex == rw->ad_rb_tex[i]) {
          if (la == MTLLoadActionLoad) n_enc_adrb_load++;
          else if (la == MTLLoadActionDontCare) n_enc_adrb_dc++;
          break;
        }
      }
    }
  }
  id enc = ((id(*)(id, SEL, MTLRenderPassDescriptor *))orig_enc)(self, cmd, d);
  if (enc && !draw_inst_hooked) {
    Method m = class_getInstanceMethod(
        object_getClass(enc), @selector(drawPrimitives:vertexStart:vertexCount:instanceCount:baseInstance:));
    if (m) {
      orig_draw_inst = method_setImplementation(m, (IMP)count_draw_inst);
      draw_inst_hooked = 1;
    }
  }
  return enc;
}
static id count_blit(id self, SEL cmd) {
  n_blit++;
  return ((id(*)(id, SEL))orig_blit)(self, cmd);
}
static void count_encoders(void) {
  Class c = object_getClass([queue commandBuffer]);
  orig_enc = method_setImplementation(class_getInstanceMethod(c, @selector(renderCommandEncoderWithDescriptor:)),
                                      (IMP)count_enc);
  orig_blit = method_setImplementation(class_getInstanceMethod(c, @selector(blitCommandEncoder)), (IMP)count_blit);
}

// (a private texture's top left w × h read back, bpp bytes a texel: the caller frees it)
static uint8_t *read_region(id<MTLTexture> t, int w, int h, int bpp) {
  id<MTLBuffer> b = [dev newBufferWithLength:(NSUInteger)w * h * bpp options:MTLResourceStorageModeShared];
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
  [bl copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, 1)
             toBuffer:b destinationOffset:0 destinationBytesPerRow:(NSUInteger)w * bpp
  destinationBytesPerImage:(NSUInteger)w * h * bpp];
  [bl endEncoding];
  [cb commit];
  [cb waitUntilCompleted];
  uint8_t *px = malloc((size_t)w * h * bpp);
  memcpy(px, b.contents, (size_t)w * h * bpp);
  return px;
}

// The blur as it was made before blur_into (each pass into the levels, left in grab_blurred): the reference.
static void blur_ref(id<MTLCommandBuffer> cb, id<MTLTexture> target, const Grab *m) {
  ensure_levels(m->w, m->h, (int)target.width, (int)target.height);
  id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
  [bl copyFromTexture:target sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(m->px0, m->py0, 0)
           sourceSize:MTLSizeMake(m->w, m->h, 1) toTexture:lv[0] destinationSlice:0 destinationLevel:0
    destinationOrigin:MTLOriginMake(0, 0, 0)];
  [bl endEncoding];
  int lw[4], lh[4];
  grab_levels(m, lw, lh);
  int k = m->k;
  if (m->dual_scale) {
    ensure_ltmp(lw[k], lh[k]);
    for (int j = 1; j <= 3; j++) {
      post_pass(cb, lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, NULL);
    }
    float wsp = (m->dual_wsp > 0.0f ? m->dual_wsp : 14.0f) * (float)at_scale;
    float wsk = wsp / 8.0f;
    float wpre = 0.75f * (1.0f - 1.0f / 64.0f) / 3.0f + 1.0f / 6.0f;
    float wsg = sqrtf(fmaxf(wsk * wsk - wpre, 0.0f));
    if (wsg > 0.3f) {
      post_pass(cb, lv[3], lw[3], lh[3], ltmp, lw[3], lh[3], 6, wsg, 1, 0, NULL);
      post_pass(cb, ltmp, lw[3], lh[3], lv[3], lw[3], lh[3], 6, wsg, 0, 1, NULL);
    }
    MBContained dual;
    memset(&dual, 0, sizeof dual);
    float d3 = (float)(1 << (3 - k));
    float tw3 = (float)lv[3].width, th3 = (float)lv[3].height;
    dual.rs[0] = 1.0f / (d3 * tw3); dual.rs[1] = 1.0f / (d3 * th3);
    dual.rs[2] = 1.0f / tw3;        dual.rs[3] = 1.0f / th3;
    dual.rc[0] = ((float)lw[3] - 0.5f) / tw3;
    dual.rc[1] = ((float)lh[3] - 0.5f) / th3;
    dual.rc[2] = 1.0f - m->dual_w;
    dual.rc[3] = k > 0 ? 0.277f : 0.0f;
    float dual_cut = k > 0 ? 0.55f : 0.3f;
    if (m->sg > dual_cut) {
      post_pass(cb, lv[k], lw[k], lh[k], ltmp, lw[k], lh[k], 2, m->sg, 1, 0, NULL);
      post_pass(cb, ltmp, lw[k], lh[k], lv[k], lw[k], lh[k], 5, m->sg, 0, 1, &dual);
    } else {
      post_pass(cb, lv[k], lw[k], lh[k], ltmp, lw[k], lh[k], 5, 0.0f, 0, 0, &dual);
    }
    return;
  }
  if (m->progressive) {
    ensure_ltmp(lw[0], lh[0]);
    float prev_var = 0.0f;
    for (int j = 1; j <= k; j++) {
      post_pass(cb, lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, NULL);
      float target_px = mb_prog_level_px(m->sp, j, k);
      float have_var = prev_var + 0.75f * (float)(1 << (2 * j - 2));
      float need_var = fmaxf(target_px * target_px - have_var, 0.0f);
      float sg_j = sqrtf(need_var) / (float)(1 << j);
      if (sg_j > 0.3f) {
        post_pass(cb, lv[j], lw[j], lh[j], ltmp, lw[j], lh[j], 2, sg_j, 1, 0, NULL);
        post_pass(cb, ltmp, lw[j], lh[j], lv[j], lw[j], lh[j], 2, sg_j, 0, 1, NULL);
      }
      prev_var = fmaxf(have_var, target_px * target_px);
    }
    float sc = (float)at_scale;
    MBContained prog;
    memset(&prog, 0, sizeof prog);
    prog.map[0] = (float)m->px0 / sc; prog.map[1] = (float)m->py0 / sc;
    prog.map[2] = 1.0f / sc; prog.map[3] = 1.0f / sc;
    for (int i = 0; i < 4; i++) { prog.box[i] = m->fade[i]; prog.rr[i] = m->fadex[i]; }
    prog.clip[0] = m->sp; prog.clip[1] = (float)k;
    float *ms[4] = {prog.rc, prog.rs, prog.outer, prog.orc};
    for (int j = 0; j < 4; j++) {
      float dj = (float)(1 << j), tw = (float)lv[j].width, th = (float)lv[j].height;
      ms[j][0] = 1.0f / (dj * tw); ms[j][1] = 1.0f / (dj * th);
      ms[j][2] = ((float)lw[j] - 0.5f) / tw; ms[j][3] = ((float)lh[j] - 0.5f) / th;
    }
    MTLScissorRect sc_vis = {(NSUInteger)m->vis_x, (NSUInteger)m->vis_y, (NSUInteger)m->vis_w, (NSUInteger)m->vis_h};
    post_pass_ex(cb, lv[0], lw[0], lh[0], ltmp, lw[0], lh[0], 4, 0, 0, 0, &prog, 0, &sc_vis);
    return;
  }
  if (m->contained) {
    ensure_ltmp(lw[0], lh[0]);
    post_pass(cb, lv[0], lw[0], lh[0], ltmp, lw[0], lh[0], 3, 0, 0, 0, &m->edge);
  }
  for (int j = 1; j <= k; j++) post_pass(cb, j == 1 && m->contained ? ltmp : lv[j - 1], lw[j - 1], lh[j - 1], lv[j], lw[j], lh[j], 1, 0, 0, 0, NULL);
  if (m->sg > 0.3f) {
    id<MTLTexture> from = grab_blurred(m);
    if (!(m->contained && k == 0)) ensure_ltmp(lw[k], lh[k]);
    id<MTLTexture> tmp = m->contained && k == 0 ? lv[0] : ltmp;
    post_pass(cb, from, lw[k], lh[k], tmp, lw[k], lh[k], 2, m->sg, 1, 0, NULL);
    post_pass(cb, tmp, lw[k], lh[k], from, lw[k], lh[k], 2, m->sg, 0, 1, NULL);
  }
}

typedef struct {
  float *d;
  int n, cap;
  double W, H;
} Scene;

static float *add(Scene *s, double x, double y, double w, double h, int kind, double r, double g, double b,
                   double tid) {
  if (s->n >= s->cap) {
    s->cap = s->cap ? s->cap * 2 : 128;
    s->d = realloc(s->d, (size_t)s->cap * MB_INST * sizeof(float));
  }
  float *d = s->d + (size_t)s->n++ * MB_INST;
  memset(d, 0, MB_INST * sizeof(float));
  d[0] = x; d[1] = y; d[2] = w; d[3] = h; d[5] = kind;
  d[8] = r; d[9] = g; d[10] = b; d[11] = 1.0;
  d[18] = s->W; d[19] = s->H;
  d[20] = tid;
  return d;
}

// a page of rounded marks scrolled by y
static void page(Scene *s, double y, double bg) {
  add(s, 0, 0, s->W, s->H, 0, bg, bg, bg, 0);
  for (int i = 0; i < 24; i++) {
    double yy = 8 + i * 34 - y;
    if (yy > s->H + 40 || yy < -40) continue;
    int me = i % 3 == 0;
    double bw = 90 + (i * 41) % (int)(s->W * 0.5);
    float *d = add(s, me ? s->W - bw - 10 : 10, yy, bw, 26, 0, me ? 0.1 : 0.85, me ? 0.45 : 0.85, me ? 0.95 : 0.9, 0);
    d[4] = 12;
  }
}

static float *liquid(Scene *s, double x, double y, double w, double h, double blur, double tint, double tid) {
  float *c = add(s, x, y, w, h, 6, 1, 1, 1, tid);
  c[4] = h * 0.5; c[6] = 1; c[7] = blur; c[11] = tint; c[14] = -1; c[15] = 1; c[21] = 4;
  return c;
}

static float *frosted(Scene *s, double x, double y, double w, double h, double blur, double tid) {
  float *c = add(s, x, y, w, h, 5, 0.9, 0.9, 0.95, tid);
  c[4] = 10; c[6] = 1; c[7] = blur; c[11] = 0.35; c[15] = 1;
  return c;
}

static void floats_of(const Scene *s, float *f) {
  memcpy(f, s->d, (size_t)s->n * MB_INST * sizeof(float));
}

// 1. Each kind of blur written straight into a texture of another size: the same bytes as the level it was left in.
static void test_blur_into(void) {
  int f0 = failed;
  const double sc = 3;
  mb_render_init_offscreen(400, 300, sc);
  Scene s = {.W = 400, .H = 300};
  page(&s, 0, 0.97);
  mb_host_render_dirty(0, 0, 400, 300);
  double tm[2];
  mb_render_draw_timed(s.d, s.n, 1, 1, 1, tm);
  int tw = (int)off_target.width, th = (int)off_target.height;
  at_w = 400; at_h = 300; at_scale = sc; at_through_n = 0;
  enum { DUAL_WIDE, DUAL_NARROW, PROGRESSIVE, CONTAINED_RAW, CONTAINED_BLUR, GAUSS_FULL, HALVED_ONLY, HALVED_GAUSS,
         RAW_COPY, N_MODES };
  int seen[N_MODES] = {0};
  const double blurs[] = {0.05, 0.1, 0.3, 0.5, 0.7, 1.0, 1.5, 2.0, 3.0, 4.0, 6.0, 10.0, 20.0};
  const double tints[] = {0.1, 0.25, 0.404, 0.6};
  int cases = 0;
  for (int scale_i = 1; scale_i <= 3; scale_i++) {
    at_scale = scale_i;
    for (int shape = 0; shape < 4; shape++)
      for (int bi = 0; bi < 13; bi++)
        for (int ti = 0; ti < (shape == 3 ? 4 : 1); ti++) {
          Scene g = {.W = 400, .H = 300};
          float *a = shape == 3 ? liquid(&g, 60, 40, 170, 60, blurs[bi], tints[ti], -1)
                                 : frosted(&g, 50, 60, 200, 120, blurs[bi], -1);
          if (shape == 1) a[7] = -blurs[bi];  // contained
          if (shape == 2) a[22] = -1;         // progressive
          float f[MB_INST];
          floats_of(&g, f);
          Grab m;
          if (!grab_of_with_donors(&m, f, 0, 1, 1, tw, th, NULL)) continue;
          int k = m.k, mode;
          float dual_cut = k > 0 ? 0.55f : 0.3f;
          if (m.dual_scale) mode = m.sg > dual_cut ? DUAL_WIDE : DUAL_NARROW;
          else if (m.progressive) mode = PROGRESSIVE;
          else if (m.contained) mode = (k == 0 && m.sg <= 0.3f) ? CONTAINED_RAW : CONTAINED_BLUR;
          else if (k == 0) mode = m.sg > 0.3f ? GAUSS_FULL : RAW_COPY;
          else mode = m.sg > 0.3f ? HALVED_GAUSS : HALVED_ONLY;
          seen[mode]++;
          id<MTLCommandBuffer> cb = [queue commandBuffer];
          blur_ref(cb, off_target, &m);
          [cb commit];
          [cb waitUntilCompleted];
          id<MTLTexture> L = grab_blurred(&m);
          int bpp = L.pixelFormat == MTLPixelFormatRGBA16Float ? 8 : 4;
          int lw[4], lh[4];
          grab_levels(&m, lw, lh);
          int sk = m.progressive ? 0 : k, gw = lw[sk], gh = lh[sk];
          uint8_t *ref = read_region(L, gw, gh, bpp);
          // (a texture of its own, of another size than the level: what is written in its top left the same)
          id<MTLTexture> out = level_tex(L.pixelFormat, gw + 37, gh + 5);
          cb = [queue commandBuffer];
          blur_into(cb, off_target, &m, out);
          [cb commit];
          [cb waitUntilCompleted];
          uint8_t *got = read_region(out, gw, gh, bpp);
          // (a progressive blur writes only where its glass shows: compared there)
          int x0 = m.progressive ? m.vis_x : 0, y0 = m.progressive ? m.vis_y : 0;
          int x1 = m.progressive ? m.vis_x + m.vis_w : gw, y1 = m.progressive ? m.vis_y + m.vis_h : gh;
          long diff = 0;
          for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++)
              diff += memcmp(ref + ((size_t)y * gw + x) * bpp, got + ((size_t)y * gw + x) * bpp, bpp) != 0;
          if (diff) fprintf(stderr, "blur_into: mode %d scale %d blur %.2f: %ld texels differ\n", mode, scale_i,
                            blurs[bi], diff);
          CHECK(diff == 0);
          free(ref);
          free(got);
          cases++;
          // (a blur halved and left with no Gaussian, which no glass of these makes: the last halving written into
          // `out`, plain and contained)
          if (!m.dual_scale && !m.progressive && k > 0 && m.sg > 0.3f) {
            Grab h = m;
            h.sg = 0.2f;
            seen[m.contained ? CONTAINED_BLUR : HALVED_ONLY]++;
            cb = [queue commandBuffer];
            blur_ref(cb, off_target, &h);
            [cb commit];
            [cb waitUntilCompleted];
            L = grab_blurred(&h);
            bpp = L.pixelFormat == MTLPixelFormatRGBA16Float ? 8 : 4;
            ref = read_region(L, gw, gh, bpp);
            out = level_tex(L.pixelFormat, gw + 11, gh + 29);
            cb = [queue commandBuffer];
            blur_into(cb, off_target, &h, out);
            [cb commit];
            [cb waitUntilCompleted];
            got = read_region(out, gw, gh, bpp);
            int same = memcmp(ref, got, (size_t)gw * gh * bpp) == 0;
            if (!same) fprintf(stderr, "blur_into: halved only, scale %d blur %.2f: differs\n", scale_i, blurs[bi]);
            CHECK(same);
            free(ref);
            free(got);
            cases++;
          }
        }
  }
  for (int i = 0; i < N_MODES; i++) {
    if (!seen[i]) fprintf(stderr, "blur_into: mode %d not covered\n", i);
    CHECK(seen[i] > 0);
  }
  free(s.d);
  if (failed == f0)
    printf("apple_render_batch_test: blur_into_parity ok (%d grabs, dual %d/%d prog %d contained %d/%d gauss %d "
           "halved %d/%d raw %d: 0 texels differ)\n",
           cases, seen[DUAL_WIDE], seen[DUAL_NARROW], seen[PROGRESSIVE], seen[CONTAINED_RAW], seen[CONTAINED_BLUR],
           seen[GAUSS_FULL], seen[HALVED_ONLY], seen[HALVED_GAUSS], seen[RAW_COPY]);
}

// a frame of the lookahead scenes: `variant` 0 a top bar, a capsule at its end, a composer and a sidebar apart;
// 1 a badge drawn after the top bar's glass over where the next group's capture reads; 2 a capsule over the top bar's
typedef struct {
  long enc, blit, made, blurs;
  uint8_t **px;
  int w, h;
} Run;

static void lookahead_frame(Scene *s, int variant, double y) {
  s->n = 0;
  page(s, y, 0.97);
  double W = s->W, H = s->H;
  liquid(s, 12, 14, 44, 44, 2.0, 0.404, -1);
  float *c = liquid(s, 64, 14, 44, 44, 2.0, 0.404, -1);
  (void)c;
  if (variant == 1) {
    float *b = add(s, W - 110, 20, 40, 30, 0, 0.9, 0.1, 0.4, 0);
    b[4] = 15;
  }
  if (variant == 2) liquid(s, 30, 24, 120, 30, 3.0, 0.3, -2);
  else liquid(s, W - 120, 14, 100, 44, 4.0, 0.25, -2);
  if (variant == 0) {
    liquid(s, 12, H - 60, W - 24, 46, 3.0, 0.3, -3);
    frosted(s, 0, H * 0.3, 70, H * 0.35, 6.0, -4);
  }
}

static Run lookahead_run(int on, int variant, int frames, double W, double H, double sc) {
  Run r = {0};
  r.px = calloc((size_t)frames, sizeof(uint8_t *));
  glass_free();
  mb_render_init_offscreen(W, H, sc);
  mb_render_adaptive_reset();
  lookahead_force_off = !on;
  // (the adaptive state's read back, made as command buffers complete, left out: the counts are the captures' alone)
  ad_rb_force_off = 1;
  long e0 = n_enc, b0 = n_blit, m0 = lookahead_made, bl0 = blurs_made;
  Scene s = {.W = W, .H = H};
  double y = 0;
  for (int f = 0; f < frames; f++) {
    y += f < frames - 4 ? 7.0 : 0.0;
    lookahead_frame(&s, variant, y);
    mb_host_render_dirty(0, 0, W, H);
    double tm[2];
    mb_render_draw_timed(s.d, s.n, 1, 1, 1, tm);
    r.px[f] = read_texture(off_target, &r.w, &r.h);
  }
  r.enc = n_enc - e0;
  r.blit = n_blit - b0 - frames;  // (read_texture's own copy each frame left out)
  r.made = lookahead_made - m0;
  r.blurs = blurs_made - bl0;
  lookahead_force_off = -1;
  ad_rb_force_off = -1;
  free(s.d);
  return r;
}

static long frames_differ(const Run *a, const Run *b, int frames) {
  long n = 0;
  for (int f = 0; f < frames; f++)
    n += !(a->w == b->w && a->h == b->h && memcmp(a->px[f], b->px[f], (size_t)a->w * a->h * 4) == 0);
  return n;
}

static void run_free(Run *r, int frames) {
  for (int f = 0; f < frames; f++) free(r->px[f]);
  free(r->px);
}

// 2. Captures made ahead: a frame's groups apart captured in one break (fewer passes and copies), the frame the same
// to the byte; a group something drawn since reaches, or glass drawn over, captured only when reached.
static void test_lookahead(void) {
  int f0 = failed;
  enum { F = 12 };
  struct { double W, H, sc; } dims[] = {{390, 844, 3}, {1280, 800, 2}};
  for (int di = 0; di < 2; di++) {
    Run off = lookahead_run(0, 0, F, dims[di].W, dims[di].H, dims[di].sc);
    Run on = lookahead_run(1, 0, F, dims[di].W, dims[di].H, dims[di].sc);
    long differ = frames_differ(&off, &on, F);
    CHECK(differ == 0);
    CHECK(off.made == 0 && on.made > 0);
    CHECK(on.blurs == off.blurs);
    CHECK(on.enc < off.enc);
    // (Apple GPUs: every per-frame copy is a render pass, no blit encoder at all; elsewhere fewer blits ahead)
    if ([mb_render_device() supportsFamily:MTLGPUFamilyApple1])
      CHECK(off.blit == 0 && on.blit == 0);
    else
      CHECK(on.blit < off.blit);
    printf("apple_render_batch_test: lookahead apart %.0fx%.0f@%.0fx: %d frames, enc %ld -> %ld, blit %ld -> %ld, "
           "made ahead %ld, %ld frames differ\n",
           dims[di].W, dims[di].H, dims[di].sc, F, off.enc, on.enc, off.blit, on.blit, on.made, differ);
    run_free(&off, F);
    run_free(&on, F);
  }
  for (int variant = 1; variant <= 2; variant++) {
    Run off = lookahead_run(0, variant, F, 390, 844, 3);
    Run on = lookahead_run(1, variant, F, 390, 844, 3);
    long differ = frames_differ(&off, &on, F);
    CHECK(differ == 0);
    CHECK(on.made == 0);
    CHECK(on.enc == off.enc && on.blit == off.blit);
    printf("apple_render_batch_test: lookahead %s: not captured ahead (made %ld), %ld frames differ\n",
           variant == 1 ? "behind a badge drawn since" : "under glass drawn since", on.made, differ);
    run_free(&off, F);
    run_free(&on, F);
  }
  if (failed == f0) printf("apple_render_batch_test: lookahead ok\n");
}

// an adaptive capsule over a band of grey `band`, on a page
static void settle_frame(Scene *s, double band, double mark_x) {
  s->n = 0;
  add(s, 0, 0, s->W, s->H, 0, 0.97, 0.97, 0.97, 0);
  add(s, 0, 0, s->W, 110, 0, band, band, band, 0);
  float *m = add(s, mark_x, 200, 20, 20, 0, 0.9, 0.1, 0.1, 0);
  m[4] = 4;
  liquid(s, 120, 30, 160, 48, 2.0, 0.404, -1);
}

// 3. A settle step's frame (the last frame drawn again for glass easing out) taken over by the app's before it is
// drawn: no frame dropped; the app's taken over by the app's: one.
static void test_settle_not_dropped(CAMetalLayer *layer) {
  int f0 = failed;
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  glass_free();
  mb_render_adaptive_reset();
  Scene s = {.W = 400, .H = 300};
  settle_frame(&s, 1.0, 20);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  settle_frame(&s, 0.02, 20);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  CHECK(mb_render_adaptive_settling());
  dispatch_semaphore_t gate = dispatch_semaphore_create(0);
  dispatch_async(present_q, ^{
    dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
  });
  int32_t d0 = mb_host_frames_dropped();
  int32_t r0 = atomic_load(&present_replaced), b0 = atomic_load(&present_busy);
  CHECK(mb_render_adaptive_step(0) == 1);
  settle_frame(&s, 0.02, 60);
  mb_host_render_dirty(0, 190, 400, 40);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(mb_host_frames_dropped() == d0);
  settle_frame(&s, 0.02, 100);
  mb_host_render_dirty(0, 190, 400, 40);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(mb_host_frames_dropped() == d0 + 1);
  // (the frame not drawn was taken over in the slot: replaced, never busy; version 1 tells them apart)
  CHECK(atomic_load(&present_replaced) == r0 + 1 && atomic_load(&present_busy) == b0);
  double pc[8] = {0};
  CHECK(mb_host_present_classes(pc, 8) == 1 && pc[0] == 1.0 && pc[3] == (double)(r0 + 1) && pc[6] == -1.0);
  CHECK(mb_host_present_classes(pc, 7) == 0);
  dispatch_semaphore_signal(gate);
  present_drain();
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: settle_frame_not_dropped ok\n");
}

// 3b. What the screen does with the frames and where the drawing's time goes (present_settle.h,
// @hostapi.present_sample): the presented handler is a block that captures nothing (handed to each drawable, it copies
// nothing: no allocation a frame); each frame's stages timed against the link's frame the host's tick said, a frame
// held waiting behind the queue counted over it; a tick's motion taken by its frame alone; a frame after ones let go
// as showing nothing new marked so; the sums taken whole, once.
static void plain_frame(Scene *s, double mark_x) {
  s->n = 0;
  add(s, 0, 0, s->W, s->H, 0, 0.97, 0.97, 0.97, 0);
  float *m = add(s, mark_x, 200, 20, 20, 0, 0.9, 0.1, 0.1, 0);
  m[4] = 4;
}

static int ps_test_count(int wid) {
  __block int count = 0;
  dispatch_sync(present_q, ^{ count = win_ps[wid].count; });
  return count;
}

static int ps_test_timer_armed(void) {
  __block int armed = 0;
  dispatch_sync(present_q, ^{ armed = ps_timer_armed; });
  return armed;
}

static void test_present_stages(CAMetalLayer *layer) {
  int f0 = failed;
#if MB_PS_SHOWN
  const char *cls = class_getName(object_getClass((id)ps_shown));
  CHECK(cls && strstr(cls, "GlobalBlock") != NULL);
#endif
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  // (no glass left settling from the tests before: a frame the same as the one shown is let go)
  glass_free();
  mb_render_adaptive_reset();
  present_drain();
  double out[MB_PS_OUT_SLOTS];
  mb_host_present_sample(out);
  // Hold ps_settle_timer off for 60 s (keeping ps_timer_armed == 1 so draw_frame's 150 ms arm does not shorten it)
  // while the 3-frame sequence runs, preventing VM scheduling jitter from settling MB_PS_INVALID before the check.
  dispatch_sync(present_q, ^{ ps_timer_set(60.0); });
  int sub0 = atomic_load(&ps_test_submitted);
  Scene s = {.W = 400, .H = 300};
  // a timer's tick (macOS 13), 120 Hz
  mb_render_frame_motion(0, 1.0 / 120.0, 120, 0, 0, 1, (MBFrameLink){0});
  plain_frame(&s, 20);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(rw->ps_next_period_s == 0 && rw->ps_next_fallback == 0 && rw->ps_top_hz == 120);
  present_drain();
  // the queue busy 30 ms with something else (another window's drawable): the next frame waits behind it
  dispatch_semaphore_t gate = dispatch_semaphore_create(0);
  dispatch_async(present_q, ^{
    dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
  });
  mb_render_frame_motion(0, 1.0 / 120.0, 120, 1, 0, 0, (MBFrameLink){0});
  plain_frame(&s, 60);
  mb_host_render_dirty(0, 190, 400, 40);
  mb_render_present(s.d, s.n, 1, 1, 1);
  usleep(30000);
  dispatch_semaphore_signal(gate);
  present_drain();
  // the same frame again, its tick paced and a timer's: let go as showing nothing new, the tick's motion put back with it
  mb_render_frame_motion(0, 1.0 / 30.0, 120, 0, 1, 1, (MBFrameLink){0});
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(rw->ps_quiet == 1);
  CHECK(rw->ps_next_period_s == 0 && rw->ps_next_paced == 0 && rw->ps_next_fallback == 0 && rw->ps_top_hz == 120);
  // the next frame made outside a tick (a resize's): no link frame, not paced, no timer's, after the quiet frame
  plain_frame(&s, 100);
  mb_host_render_dirty(0, 190, 400, 40);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(rw->ps_quiet == 0);
  present_drain();
  int drawn = atomic_load(&ps_test_submitted) - sub0;
  CHECK(drawn == 3);  // (every frame on the 120 Hz window had a drawable, each kept for its showing)
  {
    __block int ps_count = 0, ps_after_quiet = 0, ps_paced = -1;
    __block int64_t ps_period = 0;
    dispatch_sync(present_q, ^{
      MBPresentTracker *t = &win_ps[0];
      ps_count = t->count;
      if (ps_count > 0) {
        int last = (t->head + ps_count - 1) % MB_PS_SLOTS;
        ps_after_quiet = t->after_quiet[last];
        ps_period = t->period[last];
        ps_paced = t->paced[last];
      }
      ps_timer_set(-1);
    });
    CHECK(ps_count > 0 && ps_after_quiet == 1 && ps_period == 8333333 && ps_paced == 0);
  }
  // a 60 Hz display: its frames' stages timed, none kept for their showing (no presented handler: Metal's own
  // allocation a frame not paid where frames are not missed)
  mb_render_frame_motion(0, 1.0 / 60.0, 60, 1, 0, 0, (MBFrameLink){0});
  plain_frame(&s, 140);
  mb_host_render_dirty(0, 190, 400, 40);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  CHECK(atomic_load(&ps_test_submitted) - sub0 == drawn);
  CHECK(mb_host_present_sample(out) == 1);
  CHECK(out[MB_PS_STAGE_FRAMES] == 4);
  CHECK(out[13] >= 1 && out[14] >= 25.0);  // queue: the frame held behind the queue, over a 120 Hz frame
  CHECK(out[MB_PS_FALLBACK] == 1);         // (the timer's tick that made no frame counted nothing)
  CHECK(fabs(out[MB_PS_LINK_MIN] - 1000.0 / 120.0) < 1e-6 && fabs(out[MB_PS_LINK_MAX] - 1000.0 / 60.0) < 1e-6);
  CHECK(out[22] > 0);  // the whole drawing timed
  CHECK(mb_host_present_sample(out) == 0);
  // a display that never said a frame shown (this layer's: no window, presentedTime 0), as one at 60 Hz with no
  // handler: lateness to the screen not measured (-1, its bit off), the classes as before
  double pc[8] = {0};
  CHECK(mb_host_present_classes(pc, 8) == 1 && ((int)pc[1] & 16) == 0 && pc[7] == -1.0);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: present_stages ok\n");
}

// The display's answers said by the test (no presented handler): frame `k` of window `wid`'s table, the k-th kept from
// the last, shown at `ns` (MB_PS_INVALID never).
static void ps_test_say(int wid, int back, int64_t ns) {
  int64_t fid = win_ps_seq[wid] - back;
  int k = (int)(fid % MB_PS_SLOTS);
  uint64_t id_ = atomic_load(&win_ps_said[wid].drawable[k]) - 1, who = atomic_load(&win_ps_said[wid].who[k]);
  CHECK(atomic_load(&win_ps_said[wid].frame[k]) == fid && mb_ps_said_present(&win_ps_said[wid], id_, who, ns));
}

static dispatch_semaphore_t ps_toctou_entered;
static dispatch_semaphore_t ps_toctou_release;
static void ps_toctou_pause_before_poll(void) {
  dispatch_semaphore_signal(ps_toctou_entered);
  dispatch_semaphore_wait(ps_toctou_release, DISPATCH_TIME_FOREVER);
}

// Prevent ps_settle_timer (150 ms) and MB_PS_RETIRE_NS (500 ms) in ps_poll() from retiring
// synthetic in-flight frames while a 3-frame test setup runs under heavy CI load, without
// disarming ps_settle_timer (ps_timer_armed stays 1).
static void ps_test_hold_settle(int wid) {
  dispatch_sync(present_q, ^{
    double future = CACurrentMediaTime() + 60.0;
    ps_last_drawn = future;
    int64_t future_ns = ps_ns(future);
    MBPresentTracker *t = &win_ps[wid];
    for (int i = 0; i < t->count; i++) {
      int slot = (t->head + i) % MB_PS_SLOTS;
      t->submitted[slot] = future_ns;
    }
  });
}

// The app gone to the background with frames in flight (P1-2): what the display said before counted, the frames it let
// go of as it hid the app (told never shown) no jank, nothing left kept; the last frames of a burst settled 150 ms after
// it without a frame after (ps_settle_timer); two windows on displays of their own rates (P1-3): a frame of the 60 Hz
// window made outside a tick never takes the 120 Hz window's rate.
static void test_present_wind_down(CAMetalLayer *layer, CAMetalLayer *layer2) {
  int f0 = failed;
  ps_test_no_handler = 1;
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  glass_free();
  mb_render_adaptive_reset();
  present_drain();
  double out[MB_PS_OUT_SLOTS];
  mb_host_present_sample(out);
  Scene s = {.W = 400, .H = 300};
  double t0 = CACurrentMediaTime();
  for (int k = 0; k < 3; k++) {
    mb_render_frame_motion(0, 1.0 / 120.0, 120, k > 0, 0, 0, (MBFrameLink){0});
    plain_frame(&s, 20 + 40 * k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
    ps_test_hold_settle(0);
  }
  CHECK(ps_test_count(0) == 3);
  int64_t at = ps_ns(t0) + 20 * 1000000LL;
  ps_test_say(0, 2, at);
  ps_test_say(0, 1, at + 8333333);
  ps_test_say(0, 0, MB_PS_INVALID);  // (let go of by the system as the app went to the background)
  mb_render_background();
  CHECK(ps_test_count(0) == 0);
  CHECK(ps_test_timer_armed() == 0);  // (the settle timer set never to fire)
  int got_bg = mb_host_present_sample(out);
  if (!(got_bg == 1 && out[0] == 2 && out[1] == 0 && out[2] == 0 && out[4] == 0)) {
    fprintf(stderr, "apple_render_batch_test: bg wind_down mismatch got=%d out=[%.0f, %.0f, %.0f, %.0f, %.0f]\n",
            got_bg, out[0], out[1], out[2], out[3], out[4]);
  }
  CHECK(got_bg == 1 && out[0] == 2 && out[1] == 0 && out[2] == 0 && out[4] == 0);
  mb_render_foreground();
  // Deterministic regression for the background race: if render_bg is already 1 and ps_settle_timer fires (>150 ms
  // after ps_last_drawn) before mb_render_background()'s ps_wind_down() runs, ps_settle_all() must neither poll
  // (which would miscount MB_PS_INVALID as jank) nor re-arm the timer.
  mb_host_present_sample(out);
  double t1 = CACurrentMediaTime();
  for (int k = 0; k < 3; k++) {
    mb_render_frame_motion(0, 1.0 / 120.0, 120, k > 0, 0, 0, (MBFrameLink){0});
    plain_frame(&s, 60 + 40 * k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
    ps_test_hold_settle(0);
  }
  CHECK(ps_test_count(0) == 3);
  int64_t at2 = ps_ns(t1) + 20 * 1000000LL;
  ps_test_say(0, 2, at2);
  ps_test_say(0, 1, at2 + 8333333);
  ps_test_say(0, 0, MB_PS_INVALID);
  int bg_settles0 = atomic_load(&ps_test_settles);
  atomic_store(&render_bg, 1);
  dispatch_sync(present_q, ^{
    ps_last_drawn = CACurrentMediaTime() - 1.0;
    ps_settle_all();
  });
  CHECK(atomic_load(&ps_test_settles) == bg_settles0);
  CHECK(ps_test_count(0) == 3);
  CHECK(ps_test_timer_armed() == 0);
  dispatch_sync(present_q, ^{
    ps_wind_down(0, 0);
    ps_timer_set(-1);
  });
  CHECK(ps_test_count(0) == 0);
  CHECK(ps_test_timer_armed() == 0);
  int got_bg_race = mb_host_present_sample(out);
  if (!(got_bg_race == 1 && out[0] == 2 && out[1] == 0 && out[2] == 0 && out[4] == 0)) {
    fprintf(stderr, "apple_render_batch_test: bg race wind_down mismatch got=%d out=[%.0f, %.0f, %.0f, %.0f, %.0f]\n",
            got_bg_race, out[0], out[1], out[2], out[3], out[4]);
  }
  CHECK(got_bg_race == 1 && out[0] == 2 && out[1] == 0 && out[2] == 0 && out[4] == 0);
  mb_render_foreground();
  // Deterministic TOCTOU regression: ps_settle_all() passes the entry render_bg==0 check on present_q, then pauses
  // right before ps_poll(); real mb_render_background() flips render_bg=1 and blocks in present_drain(); MB_PS_INVALID
  // is then published and ps_settle_all() resumes into ps_poll(). ps_said_read_fg() must treat MB_PS_INVALID under
  // render_bg==1 as pending so ps_wind_down() settles with zero jank.
  mb_host_present_sample(out);
  double t2 = CACurrentMediaTime();
  for (int k = 0; k < 3; k++) {
    mb_render_frame_motion(0, 1.0 / 120.0, 120, k > 0, 0, 0, (MBFrameLink){0});
    plain_frame(&s, 80 + 40 * k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
    ps_test_hold_settle(0);
  }
  CHECK(ps_test_count(0) == 3);
  dispatch_sync(present_q, ^{ ps_timer_set(-1); });
  int64_t at3 = ps_ns(t2) + 20 * 1000000LL;
  ps_test_say(0, 2, at3);
  ps_test_say(0, 1, at3 + 8333333);
  // Frame 0 (back=0) intentionally remains MB_PS_PENDING while ps_settle_all() enters.
  ps_toctou_entered = dispatch_semaphore_create(0);
  ps_toctou_release = dispatch_semaphore_create(0);
  dispatch_semaphore_t bg_done = dispatch_semaphore_create(0);
  int toctou_settles0 = atomic_load(&ps_test_settles);
  ps_test_before_poll = ps_toctou_pause_before_poll;
  dispatch_async(present_q, ^{
    ps_last_drawn = CACurrentMediaTime() - 1.0;
    ps_settle_all();
  });
  dispatch_semaphore_wait(ps_toctou_entered, DISPATCH_TIME_FOREVER);
  dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
    mb_render_background();
    dispatch_semaphore_signal(bg_done);
  });
  while (!atomic_load(&render_bg)) usleep(100);
  ps_test_say(0, 0, MB_PS_INVALID);
  dispatch_semaphore_signal(ps_toctou_release);
  dispatch_semaphore_wait(bg_done, DISPATCH_TIME_FOREVER);
  ps_test_before_poll = NULL;
  ps_toctou_entered = nil;
  ps_toctou_release = nil;
  CHECK(atomic_load(&ps_test_settles) - toctou_settles0 == 1);
  CHECK(ps_test_count(0) == 0);
  CHECK(ps_test_timer_armed() == 0);
  int got_toctou = mb_host_present_sample(out);
  if (!(got_toctou == 1 && out[0] == 2 && out[1] == 0 && out[2] == 0 && out[4] == 0)) {
    fprintf(stderr, "apple_render_batch_test: bg TOCTOU mismatch got=%d out=[%.0f, %.0f, %.0f, %.0f, %.0f]\n",
            got_toctou, out[0], out[1], out[2], out[3], out[4]);
  }
  CHECK(got_toctou == 1 && out[0] == 2 && out[1] == 0 && out[2] == 0 && out[4] == 0);
  mb_render_foreground();
  // Foreground positive control: with render_bg==0, a real foreground MB_PS_INVALID must still be counted as jank.
  mb_host_present_sample(out);
  double t3 = CACurrentMediaTime();
  for (int k = 0; k < 3; k++) {
    mb_render_frame_motion(0, 1.0 / 120.0, 120, k > 0, 0, 0, (MBFrameLink){0});
    plain_frame(&s, 100 + 40 * k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
    ps_test_hold_settle(0);
  }
  CHECK(ps_test_count(0) == 3);
  dispatch_sync(present_q, ^{ ps_timer_set(-1); });
  int64_t at4 = ps_ns(t3) + 20 * 1000000LL;
  ps_test_say(0, 2, at4);
  ps_test_say(0, 1, at4 + 8333333);
  ps_test_say(0, 0, MB_PS_INVALID);
  dispatch_sync(present_q, ^{
    ps_poll(0, CACurrentMediaTime());
    ps_timer_set(-1);
  });
  CHECK(ps_test_count(0) == 0);
  int got_fg_inv = mb_host_present_sample(out);
  if (!(got_fg_inv == 1 && out[0] == 3 && out[1] == 1 && out[2] == 1 && out[4] == 1)) {
    fprintf(stderr, "apple_render_batch_test: fg MB_PS_INVALID control mismatch got=%d out=[%.0f, %.0f, %.0f, %.0f, %.0f]\n",
            got_fg_inv, out[0], out[1], out[2], out[3], out[4]);
  }
  CHECK(got_fg_inv == 1 && out[0] == 3 && out[1] == 1 && out[2] == 1 && out[4] == 1);
  CHECK(out[MB_PS_CAUSE_OUT_AT + MB_PS_NEVER_SHOWN] == 1);
  // the last frames of a burst: settled by the timer, no frame drawn after; during the burst the timer is set about
  // once (setting a dispatch timer allocates: never each frame), and after it settles exactly once
  mb_host_present_sample(out);
  int sets0 = atomic_load(&ps_test_timer_sets), settles0 = atomic_load(&ps_test_settles);
  double burst0 = CACurrentMediaTime();
  for (int k = 0; k < 12; k++) {
    mb_render_frame_motion(0, 1.0 / 120.0, 120, k > 0, 0, 0, (MBFrameLink){0});
    plain_frame(&s, 200 + 10 * k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
  }
  double burst_s = CACurrentMediaTime() - burst0;
  int kept = ps_test_count(0);
  int sets_burst = atomic_load(&ps_test_timer_sets) - sets0;
  // (12 frames: one setting, and one more for each 150 ms the burst took, never one a frame)
  CHECK(sets_burst >= 1 && sets_burst <= 1 + (int)(burst_s / 0.150) && sets_burst < 12);
  printf("apple_render_batch_test: 12 frames in %.1f ms (kept=%d) set the settle timer %d times\n",
         burst_s * 1000.0, kept, sets_burst);
  CHECK(atomic_load(&ps_test_settles) == settles0);
  if (burst_s < 0.45) {
    CHECK(kept == 12);
  } else {
    CHECK(kept >= 1 && kept <= 12);
  }
  for (int k = kept - 1; k >= 0; k--) ps_test_say(0, k, ps_ns(CACurrentMediaTime()) - k * 8333333LL);
  usleep(400000);
  present_drain();
  CHECK(atomic_load(&ps_test_settles) - settles0 == 1);
  CHECK(ps_test_count(0) == 0);
  int got_sample = mb_host_present_sample(out);
  if (!(got_sample == 1 && out[0] == kept)) {
    fprintf(stderr, "apple_render_batch_test: present_wind_down mismatch burst_s=%.3f kept=%d got_sample=%d out[0]=%.0f\n",
            burst_s, kept, got_sample, out[0]);
  }
  CHECK(got_sample == 1 && out[0] == kept);
  // two windows: 0 on a 120 Hz display, 1 on a 60 Hz one; window 1's frame made outside a tick right after window 0's
  // tick keeps nothing (its own rate: none said, not 120)
  mb_render_use(1);
  mb_render_init(layer2);
  mb_render_set_size(400, 300, 2);
  int sub0 = atomic_load(&ps_test_submitted);
  mb_render_use(0);
  mb_render_frame_motion(0, 1.0 / 120.0, 120, 1, 0, 0, (MBFrameLink){0});
  mb_render_use(1);
  plain_frame(&s, 120);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);  // (outside a tick, window 1 never ticked: no rate of its own, never window 0's)
  mb_render_frame_motion(1, 1.0 / 60.0, 60, 0, 0, 0, (MBFrameLink){0});
  plain_frame(&s, 160);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);  // (its own tick at 60 Hz)
  plain_frame(&s, 200);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);  // (outside a tick after it: its own 60 Hz kept)
  present_drain();
  CHECK(atomic_load(&ps_test_submitted) == sub0 && ps_test_count(1) == 0);
  CHECK(render_wins[0].ps_next_follows == 1 && render_wins[0].ps_top_hz == 120);  // (window 0's tick still its own)
  mb_render_use(0);
  ps_next_clear(rw);
  mb_render_forget(1);
  CHECK(atomic_load(&win_layer_id[1]) == 0);
  // (what the screen did with window 1's frames let go of on the queue after it, mb_render_forget not waiting for it)
  present_drain();
  CHECK(ps_test_count(1) == 0);
  ps_test_no_handler = 0;
  mb_host_present_sample(out);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: present_wind_down ok\n");
}

// frames drawn whole offscreen: a capsule's band turned from light to dark (at once: `ramp` 0; else over that many
// frames), then held; each frame's pixels and whether the glass still settles after it
// (`ramp` -1: a light backdrop other under it each of the first 12 frames, its luminance a little other each frame
// (none kept from before) but light all the while, so the glass's state stays where it is: a scroll over a page of one
// colour)
static int ad_rb_busy_sum(void) {
  int sum = 0;
  for (int i = 0; i < MB_AD_RB_N; i++) sum += atomic_load(ad_rb_busy_slot(rw, i)) != 0;
  return sum;
}

// (up to 8 s: a shared runner's GPU queue can hold a read back past 2 s; one that never ends still fails, and says how
// many were busy and for how long)
static void wait_ad_rb_idle(void) {
  double start = CACurrentMediaTime();
  double deadline = start + 8.0;
  while (ad_rb_busy_sum() > 0 && CACurrentMediaTime() < deadline) usleep(100);
  int busy = ad_rb_busy_sum();
  if (busy != 0) {
    printf("apple_render_batch_test: read backs still busy after %.0f ms: %d\n", (CACurrentMediaTime() - start) * 1000.0, busy);
  }
  CHECK(busy == 0);
}

// A read back's completion handler late for a window let go of (mb_render_forget) never gives back the ring slot the
// window given its place took since: it gives back only the token it was taken with. Window 1's ring slot `idx` is
// taken and its read back's command buffer held uncommitted (its handler not yet run); the window is let go of and its
// slot given to a new one, which takes the same ring slot; the old command buffer then completes. The new window's ring
// slot is still busy till its own read back completes. A read back given up before it is encoded, glass_free's reset
// and a token no longer held give back nothing but their own.
static void ad_rb_test_arm(MBRenderWin *w, int idx) {
  ensure_ad_tex(w);
  if (ad_rb_uses_shared_tex()) {
    MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                   width:MB_ADAPTIVE_MAX
                                                                                  height:2
                                                                               mipmapped:NO];
    rtd.usage = MTLTextureUsageRenderTarget;
    rtd.storageMode = MTLStorageModeShared;
    w->ad_rb_tex[idx] = mb_new_tex(rtd);
  } else {
    w->ad_rb[idx] = mb_new_buf(MB_ADAPTIVE_MAX * 4 * 2, MTLResourceStorageModeShared);
  }
  w->ad_rb_cur = idx;
  w->ad_rb_cur_tok = ad_rb_take(ad_rb_busy_slot(w, idx));
  w->ad_track_mask = 1;
}

// (commits `cb` and waits for its handlers: one added last runs after those added before it)
static void ad_rb_test_complete(id<MTLCommandBuffer> cb) {
  dispatch_semaphore_t done = dispatch_semaphore_create(0);
  [cb addCompletedHandler:^(id<MTLCommandBuffer> b) {
    (void)b;
    dispatch_semaphore_signal(done);
  }];
  [cb commit];
  CHECK(dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 8 * NSEC_PER_SEC)) == 0);
}

static void test_ad_rb_stale_completion(void) {
  int f0 = failed;
  const int wid = 2, idx = 1;
  MBRenderWin *w = &render_wins[wid];
  atomic_uint *busy = ad_rb_busy_slot(w, idx);
  // 1. the old window's read back encoded, its command buffer held
  ad_rb_test_arm(w, idx);
  unsigned old_tok = atomic_load(busy);
  CHECK(old_tok != 0);
  id<MTLCommandBuffer> old_cb = [queue commandBuffer];
  ad_rb_finish(old_cb, nil, w, 7);
  CHECK(w->ad_rb_cur == -1 && atomic_load(busy) == old_tok);
  uint64_t old_serial = w->ad_frame_serial = 40;
  // 2. let go of, the slot given to a new window that takes the same ring slot; its frames' serials go on
  mb_render_forget(wid);
  CHECK(atomic_load(busy) == 0);
  CHECK(w->ad_frame_serial == old_serial);
  ad_rb_test_arm(w, idx);
  unsigned new_tok = atomic_load(busy);
  CHECK(new_tok != 0 && new_tok != old_tok);
  // 3. the old read back completes: the new window's ring slot still busy, no serial of its slots written
  ad_rb_test_complete(old_cb);
  CHECK(atomic_load(busy) == new_tok);
  for (int s = 0; s < MB_ADAPTIVE_MAX; s++) CHECK(atomic_load(&ad_conv(w)[s]) == 0);
  // 4. glass_free's reset (ad_forget_locked) while the new window's read back is in flight leaves the ring slot to
  // its handler, which gives it back as its command buffer completes
  id<MTLCommandBuffer> new_cb = [queue commandBuffer];
  ad_rb_finish(new_cb, nil, w, ++w->ad_frame_serial);
  os_unfair_lock_lock(&present_mu);
  ad_forget_locked(w);
  os_unfair_lock_unlock(&present_mu);
  CHECK(atomic_load(busy) == new_tok);
  ad_rb_test_complete(new_cb);
  CHECK(atomic_load(busy) == 0);
  // 5. a read back given up before it is encoded (no command buffer) gives back its own ring slot at once
  ad_rb_test_arm(w, idx);
  CHECK(atomic_load(busy) != 0);
  ad_rb_finish(nil, nil, w, ++w->ad_frame_serial);
  CHECK(atomic_load(busy) == 0 && w->ad_rb_cur == -1);
  // 6. a token no longer held gives back nothing (iv_metal's degraded and never enqueued paths give theirs so too)
  unsigned a = ad_rb_take(busy);
  unsigned b = ad_rb_take(busy);
  ad_rb_give(busy, a);
  CHECK(atomic_load(busy) == b);
  ad_rb_give(busy, b);
  CHECK(atomic_load(busy) == 0);
  mb_render_forget(wid);
  if (failed == f0) printf("apple_render_batch_test: ad_rb_stale_completion ok\n");
}

static int settle_run(int readback, int ramp, int frames, uint8_t **px, int *settling, int *w, int *h) {
  ad_rb_force_off = !readback;
  glass_free();
  mb_render_init_offscreen(400, 300, 2);
  mb_render_set_fixed_dt(1.0 / 120.0);
  mb_render_adaptive_reset();
  Scene s = {.W = 400, .H = 300};
  int settled_at = -1;
  for (int f = 0; f < frames; f++) {
    double band = ramp < 0 ? (f < 12 ? 0.84 + 0.01 * f : 0.95)
                : f == 0     ? 1.0
                : ramp > 0 && f < ramp ? 1.0 - 0.98 * f / ramp
                             : 0.02;
    settle_frame(&s, band, 20);
    mb_host_render_dirty(0, 0, 400, 300);
    double tm[2];
    mb_render_draw_timed(s.d, s.n, 1, 1, 1, tm);
    // (the readback compared as the command buffer completed: its handler may run just after the wait)
    wait_ad_rb_idle();
    px[f] = read_texture(off_target, w, h);
    settling[f] = mb_render_adaptive_settling();
    if (f > 0 && settled_at < 0 && !settling[f]) settled_at = f;
  }
  if (settled_at < 0) settled_at = frames;
  ad_rb_force_off = -1;
  free(s.d);
  return settled_at;
}

// 4. Adaptive glass whose backdrop moves on but leaves its state where it is (a scroll over a page of one colour)
// settles as soon as its state is read back unchanged, not the whole 0.42 s after the last move, every frame the same
// to the byte as settling by time; one whose backdrop turns dark at once, or keeps changing, still eases as before,
// settling all the while.
static void test_ad_converge(void) {
  int f0 = failed;
  enum { F = 100 };
  uint8_t *a[F], *b[F];
  int sa[F], sb[F], w = 0, h = 0;
  const char *names[] = {"light backdrop moving", "backdrop turned dark", "backdrop darkening over 30 frames"};
  const int ramps[] = {-1, 0, 30};
  for (int c = 0; c < 3; c++) {
    int timed = settle_run(0, ramps[c], F, a, sa, &w, &h);
    int early = settle_run(1, ramps[c], F, b, sb, &w, &h);
    long differ = 0;
    for (int f = 0; f < F; f++) differ += memcmp(a[f], b[f], (size_t)w * h * 4) != 0;
    CHECK(differ == 0);
    int last_change = c == 0 ? 11 : c == 1 ? 1 : ramps[c] - 1;
    // (settling every frame the backdrop changed, and by time 0.42 s at 120 Hz after its last change)
    int held = 1;
    for (int f = 1; f <= last_change; f++) held &= sb[f] && sa[f];
    CHECK(held);
    CHECK(timed >= last_change + 45);
    CHECK(early > last_change && early <= timed);
    // (moving under it, its state where it was: settled once 60 ms held and read back, 7 frames, and one more)
    if (c == 0) CHECK(early <= last_change + 12);
    if (c == 2) {
      // (eased, not flipped: the capsule's pixels changed every frame of the ramp)
      int changes = 0;
      for (int f = 2; f < ramps[c]; f++) changes += memcmp(b[f], b[f - 1], (size_t)w * h * 4) != 0;
      CHECK(changes >= ramps[c] - 4);
    }
    printf("apple_render_batch_test: %s: settled %d frames after its last change read back (%d by time), %ld of %d "
           "frames differ\n", names[c], early - last_change, timed - last_change, differ, F);
    for (int f = 0; f < F; f++) { free(a[f]); free(b[f]); }
  }
  if (failed == f0) printf("apple_render_batch_test: ad_converge ok\n");
}

// 5. A backdrop it was over before come back, its blur kept (A, B, C, A again: the last a slot's kept blur, so nothing
// says the backdrop moved): its settling goes on as it would have, its state eased to A's, every frame the same to the
// byte as settling by time.
static int back_run(int readback, int frames, uint8_t **px, int *settling, int *w, int *h) {
  ad_rb_force_off = !readback;
  glass_free();
  mb_render_init_offscreen(400, 300, 1);
  mb_render_set_fixed_dt(1.0 / 120.0);
  mb_render_adaptive_reset();
  Scene s = {.W = 400, .H = 300};
  for (int f = 0; f < frames; f++) {
    double band = (f == 0 || f >= 99) ? 0.02 : f < 80 ? 0.94 : 0.95;
    settle_frame(&s, band, 20);
    mb_host_render_dirty(0, 0, 400, 300);
    double tm[2];
    mb_render_draw_timed(s.d, s.n, 1, 1, 1, tm);
    wait_ad_rb_idle();
    px[f] = read_texture(off_target, w, h);
    settling[f] = mb_render_adaptive_settling();
  }
  ad_rb_force_off = -1;
  free(s.d);
  return 0;
}

// (A, B over 79 frames, C, then a rest drawn only by settle steps while the glass settles, then A again at frame 159,
// read whole from there: each frame as shown, a frame not drawn the one before it)
static void long_back_run(int readback, int frames, uint8_t **px, int *settling, int *w, int *h) {
  ad_rb_force_off = !readback;
  glass_free();
  mb_render_init_offscreen(400, 300, 1);
  mb_render_set_fixed_dt(1.0 / 120.0);
  mb_render_adaptive_reset();
  Scene s = {.W = 400, .H = 300};
  for (int f = 0; f < frames; f++) {
    uint8_t *p = NULL;
    if (f <= 80 || f >= 159) {
      double band = (f == 0 || f >= 159) ? 0.02 : f < 80 ? 0.94 : 0.95;
      settle_frame(&s, band, 20);
      p = mb_render_read(s.d, s.n, 1, 1, 1, w, h);
    } else if (mb_render_adaptive_settling()) {
      p = mb_render_read_step(w, h);
    }
    wait_ad_rb_idle();
    if (!p) {
      p = malloc((size_t)*w * *h * 4);
      memcpy(p, px[f - 1], (size_t)*w * *h * 4);
    }
    px[f] = p;
    settling[f] = mb_render_adaptive_settling();
  }
  ad_rb_force_off = -1;
  free(s.d);
}

// Settling begun by a capture made again ends by value: where the slot's state eases to is where it is (a spinner in
// the capture but far from the slot), its read back taken at once ends it within two steps; where it is not (a strip
// under the slot turned dark), it eases as before; a read back not waited for (it comes as the GPU gives it) keeps it
// easing, nothing blocked, the frames it draws the same as the one it began on.
static void by_value_scene(Scene *s, double spin, double strip) {
  s->n = 0;
  add(s, 0, 0, s->W, s->H, 0, 0.9, 0.9, 0.9, 0);
  add(s, 70, 40, 10, 10, 0, spin, spin, spin, 0);
  add(s, 104, 32, 112, 36, 0, strip, strip, strip, 0);
  float *g = liquid(s, 100, 30, 120, 40, 2, 0.404, -1);
  g[21] = 40;  // (its capture grown 42 pt: the spinner 20 pt left of it is in it)
}

static void by_value_wait_rb(void) { wait_ad_rb_idle(); }

static void by_value_present(Scene *s, int wait_rb) {
  mb_host_render_dirty(0, 0, s->W, s->H);
  mb_render_present(s->d, s->n, 1, 1, 1);
  present_drain();
  if (wait_rb) by_value_wait_rb();
}

static void test_ad_settle_by_value(CAMetalLayer *layer) {
  int f0 = failed;
  ad_rb_force_off = 0;
  atomic_store(&ad_rb_test_hold, 0);
  atomic_store(&ad_rb_test_held_mask, 0);
  atomic_store(&ad_rb_test_held_serial, 0);
  glass_free();
  mb_render_init(layer);
  mb_render_set_size(400, 300, 1);
  mb_render_set_fixed_dt(1.0 / 60.0);
  mb_render_adaptive_reset();
  Scene s = {.W = 400, .H = 300};
  double spin = 0.1, strip = 0.85;
  int w = 0, h = 0;

  // Frame 0: initial snap
  by_value_scene(&s, spin, strip);
  by_value_present(&s, 1);
  CHECK(!mb_render_adaptive_settling());

  // 1. Spinner in capture but far from slot: readback completes, next adaptive_step drops without drawing
  spin = 0.7;
  by_value_scene(&s, spin, strip);
  by_value_present(&s, 1);
  int spin_drawn = 0;
  for (int k = 0; k < 40 && mb_render_adaptive_settling(); k++) {
    uint64_t ser0 = rw->ad_frame_serial;
    mb_render_adaptive_step(0);
    present_drain();
    by_value_wait_rb();
    if (rw->ad_frame_serial != ser0) spin_drawn++;
  }
  CHECK(!mb_render_adaptive_settling() && spin_drawn == 0);

  // 2. Dark strip under slot: eases via adaptive_step for > 2 drawn frames
  strip = 0.1;
  by_value_scene(&s, spin, strip);
  by_value_present(&s, 1);
  int strip_drawn = 0;
  for (int k = 0; k < 60 && mb_render_adaptive_settling(); k++) {
    uint64_t ser0 = rw->ad_frame_serial;
    mb_render_adaptive_step(0);
    present_drain();
    by_value_wait_rb();
    if (rw->ad_frame_serial != ser0) strip_drawn++;
  }
  CHECK(!mb_render_adaptive_settling() && strip_drawn > 2);

  // 3. Delayed readback: hold publication of conv_serial; while held, adaptive_step keeps drawing non-blocking with
  //    identical pixels; then a second backdrop change starts a new settling, and releasing the stale held serial must
  //    NOT prematurely end the new settling.
  atomic_store(&ad_rb_test_hold, 1);
  spin = 0.5;
  by_value_scene(&s, spin, strip);
  by_value_present(&s, 1);
  CHECK(atomic_load(&ad_rb_test_held_mask) != 0);
  uint8_t *first = read_texture(rw->cv, &w, &h);
  int held_drawn = 0;
  for (int k = 0; k < 3; k++) {
    uint64_t ser0 = rw->ad_frame_serial;
    CHECK(mb_render_adaptive_step(0) == 1);
    present_drain();
    by_value_wait_rb();
    if (rw->ad_frame_serial != ser0) held_drawn++;
  }
  uint8_t *held_px = read_texture(rw->cv, &w, &h);
  CHECK(held_drawn == 3 && mb_render_adaptive_settling());
  CHECK(first && held_px && memcmp(first, held_px, (size_t)w * h * 4) == 0);
  free(first);
  free(held_px);
  // Second backdrop change while old serial is still held, then release stale serial: must keep settling!
  strip = 0.85;
  by_value_scene(&s, spin, strip);
  by_value_present(&s, 1);
  ad_rb_test_release(rw);
  uint64_t ser_before = rw->ad_frame_serial;
  CHECK(mb_render_adaptive_step(0) == 1);
  present_drain();
  CHECK(rw->ad_frame_serial > ser_before && mb_render_adaptive_settling());
  atomic_store(&ad_rb_test_hold, 0);
  for (int k = 0; k < 60 && mb_render_adaptive_settling(); k++) {
    mb_render_adaptive_step(0);
    present_drain();
    by_value_wait_rb();
  }
  CHECK(!mb_render_adaptive_settling());

  // 4. Continuous animation (spinner changes every frame for 20 frames at 60 Hz, readback waited each frame):
  //    only the first change after a 60 ms rest starts a readback.
  for (int q = 0; q < 4; q++) by_value_present(&s, 1);
  atomic_store(&ad_rb_test_starts, 0);
  for (int f = 0; f < 20; f++) {
    spin = 0.1 + 0.04 * (double)(f % 10);
    by_value_scene(&s, spin, strip);
    by_value_present(&s, 1);
  }
  int cont_starts = atomic_load(&ad_rb_test_starts);
  CHECK(cont_starts == 1);
  printf("apple_render_batch_test: ad_settle_by_value: spinner %d drawn, strip %d, held %d, cont20 rb %d\n",
         spin_drawn, strip_drawn, held_drawn, cont_starts);
  ad_rb_force_off = -1;
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: ad_settle_by_value ok\n");
}

static void test_backdrop_back(void) {
  int f0 = failed;
  enum { F = 160 };
  uint8_t *a[F], *b[F];
  int sa[F], sb[F], w = 0, h = 0;
  back_run(0, F, a, sa, &w, &h);
  back_run(1, F, b, sb, &w, &h);
  long differ = 0;
  int first = -1;
  for (int f = 0; f < F; f++)
    if (memcmp(a[f], b[f], (size_t)w * h * 4) != 0) {
      differ++;
      if (first < 0) first = f;
    }
  CHECK(differ == 0);
  CHECK(sb[99] == 1 && sa[99] == 1);
  // (and it did turn back: frame 99 on is not frame 98)
  CHECK(memcmp(b[99], b[98], (size_t)w * h * 4) != 0);
  printf("apple_render_batch_test: backdrop come back (A, B, C, A kept): settling at its return %d, %ld of %d frames "
         "differ (first %d)\n", sb[99], differ, F, first);
  for (int f = 0; f < F; f++) { free(a[f]); free(b[f]); }
  // (the same come back after a long rest, drawn as a film draws: the frames read whole, then settle steps only while
  // the glass settles (none once it has), then the backdrop it was over first again, its blur kept)
  enum { L = 220 };
  uint8_t *la[L], *lb[L];
  int lsa[L], lsb[L];
  long_back_run(0, L, la, lsa, &w, &h);
  long_back_run(1, L, lb, lsb, &w, &h);
  differ = 0;
  first = -1;
  for (int f = 0; f < L; f++)
    if (memcmp(la[f], lb[f], (size_t)w * h * 4) != 0) {
      differ++;
      if (first < 0) first = f;
    }
  CHECK(differ == 0);
  CHECK(lsa[159] == 1 && lsb[159] == 1);
  // (eased back to A's: settled by the end, the last frames still, and not the frame it rested at)
  CHECK(!lsb[L - 1] && memcmp(lb[L - 1], lb[L - 2], (size_t)w * h * 4) == 0);
  CHECK(memcmp(lb[L - 1], lb[158], (size_t)w * h * 4) != 0);
  printf("apple_render_batch_test: backdrop come back after a long rest: settling at its return %d, %ld of %d frames "
         "differ (first %d)\n", lsb[159], differ, L, first);
  for (int f = 0; f < L; f++) { free(la[f]); free(lb[f]); }
  if (failed == f0) printf("apple_render_batch_test: backdrop_back ok\n");
}

// 6. A settle step while a frame the app built waits to be drawn: that frame kept as it is (the same frame, its
// latency's mark, its ground), the glass's parts joined to it, nothing made in its place.
static void test_settle_keeps_app_frame(CAMetalLayer *layer) {
  int f0 = failed;
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  mb_render_set_fixed_dt(1.0 / 120.0);
  // (no blur kept from before: the dark backdrop is one it was not over)
  glass_free();
  mb_render_adaptive_reset();
  Scene s = {.W = 400, .H = 300};
  settle_frame(&s, 1.0, 20);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  settle_frame(&s, 0.02, 20);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  CHECK(mb_render_adaptive_settling());
  dispatch_semaphore_t gate = dispatch_semaphore_create(0);
  dispatch_async(present_q, ^{
    dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
  });
  settle_frame(&s, 0.02, 60);
  mb_host_render_dirty(0, 190, 400, 40);
  mb_render_present(s.d, s.n, 1, 1, 1);
  os_unfair_lock_lock(&present_mu);
  MBFrame *app = rw->pending;
  int had = app != nil && !app->is_settle;
  int n0 = app ? app->parts.n : 0;
  MBDirty sd = rw->ad_settle_dirty;
  if (app) {
    app->lat = 7;
    app->clear = 1;
  }
  os_unfair_lock_unlock(&present_mu);
  CHECK(had && n0 == 2 && sd.told && !sd.whole && sd.n == 1);
  int32_t d0 = mb_host_frames_dropped();
  const double strip[4] = {0, 190, 400, 40};
  for (int step = 0; step < 2; step++) {
    CHECK(mb_render_adaptive_step(0) == 1);
    os_unfair_lock_lock(&present_mu);
    MBFrame *now = rw->pending;
    CHECK(now == app);
    CHECK(now && now->lat == 7 && now->clear == 1 && now->is_settle == 0);
    CHECK(now && now->parts.told && !now->parts.whole && now->parts.glass_closure);
    CHECK(now && now->parts.n == n0);
    if (now && now->parts.n == 2) {
      CHECK(memcmp(now->parts.r[0], strip, sizeof(strip)) == 0);
      CHECK(memcmp(now->parts.r[1], sd.r[0], sizeof(strip)) == 0);
    }
    if (app && step == 0) {
      // Present already included the glass. Remove it so the next step must add it back.
      app->parts.n = 1;
      app->parts.glass_closure = 0;
    } else if (app) {
      app->clear = 0;
    }
    os_unfair_lock_unlock(&present_mu);
    CHECK(mb_host_frames_dropped() == d0);
  }
  dispatch_semaphore_signal(gate);
  present_drain();
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: settle_keeps_app_frame ok\n");
}

// 7. A glass run of many instances (unmerged liquid, a capture of its own) before a group apart: captured ahead, the
// frame the same; one of its instances reaching the group's rectangle: not.
static void long_run_frame(Scene *s, int reach, double y) {
  s->n = 0;
  page(s, y, 0.97);
  for (int i = 0; i < 96; i++) {
    float *c = add(s, 10 + (i % 8) * 22, 120 + (i / 8) * 22, 18, 18, 6, 1, 1, 1, -1);
    c[4] = 9; c[6] = 1; c[7] = 2.0; c[11] = 0.25; c[15] = 1; c[21] = 3;
  }
  if (reach) {
    float *c = add(s, s->W - 100, s->H - 70, 18, 18, 6, 1, 1, 1, -1);
    c[4] = 9; c[6] = 1; c[7] = 2.0; c[11] = 0.25; c[15] = 1; c[21] = 3;
  }
  liquid(s, s->W - 150, s->H - 80, 130, 46, 3.0, 0.3, -2);
}

static Run long_run(int on, int reach, int frames) {
  Run r = {0};
  r.px = calloc((size_t)frames, sizeof(uint8_t *));
  glass_free();
  mb_render_init_offscreen(390, 844, 3);
  mb_render_adaptive_reset();
  lookahead_force_off = !on;
  ad_rb_force_off = 1;
  long m0 = lookahead_made;
  Scene s = {.W = 390, .H = 844};
  for (int f = 0; f < frames; f++) {
    long_run_frame(&s, reach, 6.0 * f);
    mb_host_render_dirty(0, 0, 390, 844);
    double tm[2];
    mb_render_draw_timed(s.d, s.n, 1, 1, 1, tm);
    r.px[f] = read_texture(off_target, &r.w, &r.h);
  }
  r.made = lookahead_made - m0;
  lookahead_force_off = -1;
  ad_rb_force_off = -1;
  free(s.d);
  return r;
}

static void test_long_run(void) {
  int f0 = failed;
  enum { F = 6 };
  for (int reach = 0; reach <= 1; reach++) {
    Run off = long_run(0, reach, F), on = long_run(1, reach, F);
    long differ = frames_differ(&off, &on, F);
    CHECK(differ == 0);
    CHECK(reach ? on.made == 0 : on.made > 0);
    printf("apple_render_batch_test: a run of %d glass instances %s: made ahead %ld, %ld frames differ\n",
           reach ? 97 : 96, reach ? "reaching the group after" : "apart from the group after", on.made, differ);
    run_free(&off, F);
    run_free(&on, F);
  }
  if (failed == f0) printf("apple_render_batch_test: long_run ok\n");
}

// 8. Wave 5B: parallel 32-lane dark AD_PEAK (zero alloc in light mode, wide capsule worst-phase lift in dark mode)
// and leading clear-color full-screen opaque rect elision (bit-exact opaque + non-elision on clear=1).
static void test_wave5b_dark_peak_and_clear_elision(void) {
  int f0 = failed;
  glass_free();
  mb_render_init_offscreen(400, 120, 2);
  mb_render_adaptive_reset();
  CHECK(rw->ad_peak_tex == nil);

  // Light-mode adaptive glass must NOT allocate ad_peak_tex
  {
    Scene s = {.W = 400, .H = 120};
    add(&s, 0, 0, 400, 120, 0, 0.96, 0.95, 0.94, 0);
    liquid(&s, 30, 40, 340, 40, 2.0, 0.404, -1);
    double tm[2];
    mb_render_draw_timed(s.d, s.n, 0.96, 0.95, 0.94, tm);
    CHECK(rw->ad_peak_tex == nil);
    free(s.d);
  }

  // Dark-mode wide capsule (hx=170) with 10x10 off-grid white patch: must allocate ad_peak_tex and lift gray ink >= 235
  {
    double ys[5] = {46.0, 50.0, 55.0, 60.0, 64.0};
    int min_luma = 255;
    for (int i = 0; i < 5; i++) {
      glass_free();
      mb_render_adaptive_reset();
      Scene s = {.W = 400, .H = 120};
      add(&s, 0, 0, 400, 120, 0, 0.01, 0.01, 0.01, 0);
      add(&s, 114.0, ys[i], 10.0, 10.0, 0, 1.0, 1.0, 1.0, 0);
      float *g = add(&s, 30.0, 40.0, 340.0, 40.0, 6, 0.125, 0.125, 0.125, -1);
      g[4] = 20.0; g[6] = 1.0; g[7] = 2.0; g[11] = 0.404; g[14] = -1.0; g[15] = 1.0; g[21] = 6.0;
      float *ic = add(&s, 310.0, 52.0, 16.0, 16.0, 10, 0.68, 0.68, 0.68, 0);
      ic[4] = 4.0; ic[12] = 0.0; ic[13] = 0.5; ic[14] = 1.0; ic[15] = 0.5;
      ic[21] = 200.0; ic[22] = 60.0; ic[23] = 340.0;
      double tm[2];
      mb_render_draw_timed(s.d, s.n, 0.01, 0.01, 0.01, tm);
      CHECK(rw->ad_peak_tex != nil);
      int w = 0, h = 0;
      uint8_t *px = read_texture(off_target, &w, &h);
      // Sample center of horizontal line at (318pt, 60pt) -> (636px, 120px) in BGRA
      size_t idx = ((size_t)120 * (size_t)w + 636u) * 4u;
      int lum = (px[idx + 2] * 2126 + px[idx + 1] * 7152 + px[idx + 0] * 722) / 10000;
      if (lum < min_luma) min_luma = lum;
      free(px);
      free(s.d);
    }
    CHECK(min_luma >= 235);
    printf("apple_render_batch_test: dark wide-capsule parallel peak min_luma=%d (>=235)\n", min_luma);
  }

  // Leading clear-color full-screen opaque rect elision: compare 3 elided full-screen rects against 2 NON-elided
  // half-screen clear rects rasterized by frect (proves load-clear == rasterized rect), plus transparent non-elision
  {
    double cr = 0.9607843137, cg = 0.9529411765, cb = 0.9372549020;
    Scene s3 = {.W = 400, .H = 120}, sd = {.W = 400, .H = 120};
    for (int k = 0; k < 3; k++) add(&s3, 0, 0, 400, 120, 0, cr, cg, cb, 0);
    add(&s3, 40, 30, 80, 50, 0, 0.2, 0.4, 0.8, 0);
    add(&sd, 0, 0, 200, 120, 0, cr, cg, cb, 0);
    add(&sd, 200, 0, 200, 120, 0, cr, cg, cb, 0);
    add(&sd, 40, 30, 80, 50, 0, 0.2, 0.4, 0.8, 0);
    double tm[2];
    mb_render_draw_timed(s3.d, s3.n, cr, cg, cb, tm);
    int w3 = 0, h3 = 0, wd = 0, hd = 0;
    uint8_t *p3 = read_texture(off_target, &w3, &h3);
    mb_render_draw_timed(sd.d, sd.n, cr, cg, cb, tm);
    uint8_t *pd = read_texture(off_target, &wd, &hd);
    CHECK(w3 == wd && h3 == hd && memcmp(p3, pd, (size_t)w3 * (size_t)h3 * 4u) == 0);
    free(p3); free(pd);
    // Transparent clear (rw->clear = 1): full-screen rect matching clear RGB MUST NOT be elided
    mb_render_set_clear(0, 1);
    mb_render_draw_timed(s3.d, s3.n, cr, cg, cb, tm);
    int wc = 0, hc = 0;
    uint8_t *pc = read_texture(off_target, &wc, &hc);
    CHECK(pc[3] == 255 && abs((int)pc[2] - 245) <= 1 && abs((int)pc[1] - 243) <= 1 && abs((int)pc[0] - 239) <= 1);
    free(pc);
    mb_render_set_clear(0, 0);
    free(s3.d); free(sd.d);
  }
  if (failed == f0) printf("apple_render_batch_test: wave5b_dark_peak_and_clear_elision ok\n");
}

// 9. Rounded clip corner culling + bands.h rounded-clip flat pieces + clip_out / inverted-clip / off-clip parity.
static void test_rounded_clip_culling_parity(void) {
  int f0 = failed;
  glass_free();
  mb_render_init_offscreen(400, 320, 2);
  mb_render_adaptive_reset();

  // (a) Interior sharp/rounded rects & glyphs inside rc=42 (both smooth s=1.0 and sharp s=0.0) must match rc=0
  //     bit-for-bit, and interior sharp rects must qualify for is_simple_rect().
  for (int sm = 0; sm < 2; sm++) {
    float rs = sm == 0 ? 1.0f : 0.0f;
    Scene s_rc = {.W = 400, .H = 320}, s_sq = {.W = 400, .H = 320};
    // Interior sharp rect (well inside [20, 10, 380, 310] with rc=42 -> avoids all 4 corners)
    float *r1 = add(&s_rc, 100, 100, 200, 120, 0, 0.2, 0.45, 0.85, 0);
    // (its square cut the rounded rect grown by a point, its rounded shape that rect whole: scene.pion's push_box_clip)
    r1[16] = 20 - 1; r1[17] = 10 - 1; r1[18] = 380 + 1; r1[19] = 310 + 1;
    r1[60] = 20; r1[61] = 10; r1[62] = 380; r1[63] = 310;
    r1[24] = r1[25] = r1[26] = r1[27] = 42;
    r1[28] = r1[29] = r1[30] = r1[31] = rs;
    CHECK(is_simple_rect(s_rc.d, 0) == 1);

    float *r2 = add(&s_sq, 100, 100, 200, 120, 0, 0.2, 0.45, 0.85, 0);
    r2[16] = 20; r2[17] = 10; r2[18] = 380; r2[19] = 310;

    // Off-clip rect strictly outside clip (should collapse cleanly with zero pixels written)
    float *off = add(&s_rc, 390, 100, 40, 40, 0, 0.9, 0.1, 0.1, 0);
    // (its square cut the rounded rect grown by a point, its rounded shape that rect whole: scene.pion's push_box_clip)
    off[16] = 20 - 1; off[17] = 10 - 1; off[18] = 380 + 1; off[19] = 310 + 1;
    off[60] = 20; off[61] = 10; off[62] = 380; off[63] = 310;
    off[24] = off[25] = off[26] = off[27] = 42;
    off[28] = off[29] = off[30] = off[31] = rs;

    double tm[2];
    mb_render_draw_timed(s_rc.d, s_rc.n, 0.95, 0.95, 0.96, tm);
    int w1 = 0, h1 = 0, w2 = 0, h2 = 0;
    uint8_t *p1 = read_texture(off_target, &w1, &h1);
    mb_render_draw_timed(s_sq.d, s_sq.n, 0.95, 0.95, 0.96, tm);
    uint8_t *p2 = read_texture(off_target, &w2, &h2);
    CHECK(w1 == w2 && h1 == h2 && memcmp(p1, p2, (size_t)w1 * (size_t)h1 * 4u) == 0);
    free(p1); free(p2); free(s_rc.d); free(s_sq.d);
  }

  // (b) Corner-touching rect + negative clip_out (orc < 0) MUST NOT hit is_simple_rect() and MUST keep cutout/corners.
  {
    Scene s = {.W = 400, .H = 320};
    float *panel = add(&s, 20, 10, 360, 300, 0, 0.15, 0.35, 0.75, 0);
    // (its square cut the rounded rect grown by a point, its rounded shape that rect whole: scene.pion's push_box_clip)
    panel[16] = 20 - 1; panel[17] = 10 - 1; panel[18] = 380 + 1; panel[19] = 310 + 1;
    panel[60] = 20; panel[61] = 10; panel[62] = 380; panel[63] = 310;
    panel[24] = panel[25] = panel[26] = panel[27] = 42;
    panel[28] = panel[29] = panel[30] = panel[31] = 1.0f;
    // Negative clip_out hole in the center of the panel
    panel[40] = 160; panel[41] = 120; panel[42] = 240; panel[43] = 200;
    panel[44] = panel[45] = panel[46] = panel[47] = -20.0f;
    panel[48] = panel[49] = panel[50] = panel[51] = 1.0f;
    CHECK(is_simple_rect(s.d, 0) == 0);

    double tm[2];
    mb_render_draw_timed(s.d, s.n, 1.0, 1.0, 1.0, tm);
    int w = 0, h = 0;
    uint8_t *px = read_texture(off_target, &w, &h);
    // Corner pixel (22pt, 12pt) -> (44px, 24px) must be clipped out to white clear color (255,255,255)
    size_t c_idx = ((size_t)24 * (size_t)w + 44u) * 4u;
    CHECK(px[c_idx + 0] == 255 && px[c_idx + 1] == 255 && px[c_idx + 2] == 255);
    // Center of clip_out hole (200pt, 160pt) -> (400px, 320px) must be excluded (white)
    size_t h_idx = ((size_t)320 * (size_t)w + 400u) * 4u;
    CHECK(px[h_idx + 0] == 255 && px[h_idx + 1] == 255 && px[h_idx + 2] == 255);
    // Interior outside cutout (100pt, 160pt) -> (200px, 320px) must be blue panel
    size_t i_idx = ((size_t)320 * (size_t)w + 200u) * 4u;
    CHECK(px[i_idx + 0] > 180 && px[i_idx + 2] < 60);
    free(px); free(s.d);
  }

  // (c) Full-panel rounded clip rendered with bands.h flat pieces matches an identical panel drawn with 1px
  //     border (non-piece path, zero alpha border) or shifted clip corners bit-for-bit on all interior + corner pixels.
  {
    Scene s_flat = {.W = 400, .H = 320}, s_ref = {.W = 400, .H = 320};
    float *a = add(&s_flat, 20, 10, 360, 300, 0, 0.25, 0.55, 0.85, 0);
    a[4] = 42; a[36] = a[37] = a[38] = a[39] = 42;
    // (its square cut the rounded rect grown by a point, its rounded shape that rect whole: scene.pion's push_box_clip)
    a[16] = 20 - 1; a[17] = 10 - 1; a[18] = 380 + 1; a[19] = 310 + 1;
    a[60] = 20; a[61] = 10; a[62] = 380; a[63] = 310;
    a[24] = a[25] = a[26] = a[27] = 42;
    a[28] = a[29] = a[30] = a[31] = 1.0f;
    // Use an offscreen negative orc (clip_out) on s_ref to bypass mb_pieces without affecting any viewport pixel.
    MBStrip st[MB_STRIPS];
    int nb = mb_bands(s_flat.d, 0, 1, 2.0f, mb_strip(0, 0, 800, 640), st);
    CHECK(nb > 0);
    float *b = add(&s_ref, 20, 10, 360, 300, 0, 0.25, 0.55, 0.85, 0);
    b[4] = 42; b[36] = b[37] = b[38] = b[39] = 42;
    // (its square cut the rounded rect grown by a point, its rounded shape that rect whole: scene.pion's push_box_clip)
    b[16] = 20 - 1; b[17] = 10 - 1; b[18] = 380 + 1; b[19] = 310 + 1;
    b[60] = 20; b[61] = 10; b[62] = 380; b[63] = 310;
    b[24] = b[25] = b[26] = b[27] = 42;
    b[28] = b[29] = b[30] = b[31] = 1.0f;
    b[40] = 900; b[41] = 900; b[42] = 920; b[43] = 920;
    b[44] = b[45] = b[46] = b[47] = -4.0f;
    CHECK(mb_bands(s_ref.d, 0, 1, 2.0f, mb_strip(0, 0, 800, 640), st) == -1);

    double tm[2];
    mb_render_draw_timed(s_flat.d, s_flat.n, 0.96, 0.95, 0.94, tm);
    int wf = 0, hf = 0, wr = 0, hr = 0;
    uint8_t *pf = read_texture(off_target, &wf, &hf);
    mb_render_draw_timed(s_ref.d, s_ref.n, 0.96, 0.95, 0.94, tm);
    uint8_t *pr = read_texture(off_target, &wr, &hr);
    CHECK(wf == wr && hf == hr && memcmp(pf, pr, (size_t)wf * (size_t)hf * 4u) == 0);
    free(pf); free(pr); free(s_flat.d); free(s_ref.d);
  }

  // (d) bands.h mb_pieces parity for filled+bordered rects (regular, translucent, cutout, thick) and tailed bubbles
  //     (including @3x, a[4]-only fallback, and ts=0.55 clamp).
  {
    struct {
      float bw, ba, pad_w, rr, rc, fill_a, scale;
      float w, h;
      int only_a4;
    } cases[8] = {
      {2.0f, 0.85f, 0.0f, 18.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {1.0f, -1.0f, 0.0f, 42.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {3.0f, 0.75f, 0.0f, 20.0f, 0.0f, 0.65f, 3.0f, 320.0f, 260.0f, 0},
      {10.0f, 1.0f, 0.0f, 20.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {0.0f, 0.0f, -1.0f, 18.0f, 36.0f, 1.0f, 2.0f, 320.0f, 260.0f, 0},
      {1.5f, 0.9f, -2.0f, 18.0f, 0.0f, 0.72f, 3.0f, 320.0f, 260.0f, 0},
      {0.0f, 0.0f, -1.0f, 16.0f, 0.0f, 1.0f, 2.0f, 320.0f, 260.0f, 1},
      {0.0f, 0.0f, -1.0f, 0.0f, 0.0f, 1.0f, 3.0f, 960.0f, 19.5f, 0},
    };
    for (int ci = 0; ci < 8; ci++) {
      double lw = cases[ci].w + 80.0, lh = cases[ci].h + 60.0, sc = (double)cases[ci].scale;
      mb_render_init_offscreen(lw, lh, sc);
      MBStrip to = mb_strip(0, 0, (int)(lw * sc + 0.5), (int)(lh * sc + 0.5));
      Scene sf = {.W = lw, .H = lh}, sr = {.W = lw, .H = lh};
      float *a = add(&sf, 30, 20, cases[ci].w, cases[ci].h, 0, 0.30, 0.62, 0.88, 0);
      a[11] = cases[ci].fill_a;
      a[4] = cases[ci].rr;
      if (!cases[ci].only_a4) { a[36] = a[37] = a[38] = a[39] = cases[ci].rr; }
      a[6] = cases[ci].bw;
      a[12] = 0.15f; a[13] = 0.25f; a[14] = 0.35f; a[15] = cases[ci].ba;
      a[23] = cases[ci].pad_w;
      if (cases[ci].rc > 0.0f) {
        // (its square cut the rounded rect grown by a point, its rounded shape that rect whole: scene.pion's push_box_clip)
        a[16] = 20 - 1; a[17] = 10 - 1; a[18] = (float)(lw - 20.0) + 1; a[19] = (float)(lh - 10.0) + 1;
        a[60] = 20; a[61] = 10; a[62] = (float)(lw - 20.0); a[63] = (float)(lh - 10.0);
        a[24] = a[25] = a[26] = a[27] = cases[ci].rc;
        a[28] = a[29] = a[30] = a[31] = 1.0f;
      }
      MBStrip st[MB_STRIPS];
      CHECK(mb_bands(sf.d, 0, 1, cases[ci].scale, to, st) > 0);
      float *b = add(&sr, 30, 20, cases[ci].w, cases[ci].h, 0, 0.30, 0.62, 0.88, 0);
      memcpy(b, a, MB_INST * sizeof(float));
      b[40] = (float)(lw + 500.0); b[41] = (float)(lh + 500.0);
      b[42] = (float)(lw + 520.0); b[43] = (float)(lh + 520.0);
      b[44] = b[45] = b[46] = b[47] = -4.0f;
      CHECK(mb_bands(sr.d, 0, 1, cases[ci].scale, to, st) == -1);
      double tm[2];
      mb_render_draw_timed(sf.d, sf.n, 0.96, 0.95, 0.94, tm);
      int wf = 0, hf = 0, wr = 0, hr = 0;
      uint8_t *pf = read_texture(off_target, &wf, &hf);
      mb_render_draw_timed(sr.d, sr.n, 0.96, 0.95, 0.94, tm);
      uint8_t *pr = read_texture(off_target, &wr, &hr);
      CHECK(wf == wr && hf == hr && memcmp(pf, pr, (size_t)wf * (size_t)hf * 4u) == 0);
      free(pf); free(pr); free(sf.d); free(sr.d);
    }
    mb_render_init_offscreen(400, 320, 2);
  }

  // (e) a card's shadow (kind 2 under it, blur 12) right before the card, opaque, its border not opaque (a cutout, 15
  //     below 0, or translucent): the shadow drawn in a ring round the card's inside less its border (bands.h), the
  //     same bytes as both drawn whole (an outer clip cut out far off the target on both: neither in strips).
  {
    struct {
      float bw, ba, scale;
    } cases[4] = {{1.0f, -1.0f, 2.0f}, {3.0f, 0.4f, 2.0f}, {1.0f, -1.0f, 3.0f}, {1.5f, 0.4f, 3.0f}};
    for (int ci = 0; ci < 4; ci++) {
      double lw = 420.0, lh = 360.0, sc = (double)cases[ci].scale;
      mb_render_init_offscreen(lw, lh, sc);
      MBStrip to = mb_strip(0, 0, (int)(lw * sc + 0.5), (int)(lh * sc + 0.5));
      Scene sf = {.W = lw, .H = lh}, sr = {.W = lw, .H = lh};
      float *sh = add(&sf, 50, 40, 320, 260, 2, 0.0, 0.0, 0.0, 0);
      sh[4] = 22; sh[36] = sh[37] = sh[38] = sh[39] = 22;
      sh[7] = 12; sh[11] = 0.3f; sh[12] = 0;
      float *card = add(&sf, 50, 40, 320, 260, 0, 0.98, 0.98, 0.97, 0);
      card[4] = 22; card[36] = card[37] = card[38] = card[39] = 22;
      card[6] = cases[ci].bw;
      card[12] = 0.2f; card[13] = 0.25f; card[14] = 0.3f; card[15] = cases[ci].ba;
      MBStrip st[MB_STRIPS];
      int ns = mb_bands(sf.d, 0, 2, cases[ci].scale, to, st);
      CHECK(ns > 0);
      long ring = 0;
      for (int k = 0; k < ns; k++) ring += mb_strip_area(st[k]);
      long whole = mb_strip_area(mb_whole(sf.d, 2, cases[ci].scale, to));
      CHECK(ring * 2 < whole);
      for (int j = 0; j < 2; j++) {
        float *q = add(&sr, 0, 0, 1, 1, 0, 0, 0, 0, 0);
        memcpy(q, sf.d + (size_t)j * MB_INST, MB_INST * sizeof(float));
        q[40] = (float)(lw + 500.0); q[41] = (float)(lh + 500.0);
        q[42] = (float)(lw + 520.0); q[43] = (float)(lh + 520.0);
        q[44] = q[45] = q[46] = q[47] = -4.0f;
      }
      CHECK(mb_bands(sr.d, 0, 2, cases[ci].scale, to, st) == -1);
      CHECK(mb_bands(sr.d, 1, 2, cases[ci].scale, to, st) == -1);
      double tm[2];
      mb_render_draw_timed(sf.d, sf.n, 0.95, 0.95, 0.96, tm);
      int wf = 0, hf = 0, wr = 0, hr = 0;
      uint8_t *pf = read_texture(off_target, &wf, &hf);
      mb_render_draw_timed(sr.d, sr.n, 0.95, 0.95, 0.96, tm);
      uint8_t *pr = read_texture(off_target, &wr, &hr);
      int md = 255;
      if (wf == wr && hf == hr) {
        md = 0;
        for (size_t i = 0; i < (size_t)wf * (size_t)hf * 4u; i++) {
          int d = abs((int)pf[i] - (int)pr[i]);
          if (d > md) md = d;
        }
      }
      CHECK(md == 0);
      printf("apple_render_batch_test: shadow under bordered card (bw %.1f, border alpha %.1f, %gx): max_diff %d, "
             "shadow shaded %ld of %ld px (-%.1f%%)\n",
             cases[ci].bw, cases[ci].ba, sc, md, ring, whole, 100.0 * (1.0 - (double)ring / (double)whole));
      free(pf); free(pr); free(sf.d); free(sr.d);
    }
    mb_render_init_offscreen(400, 320, 2);
  }

  // (f) Shadow under opaque card sharing a rounded clip (bands.h): centered in straight middle band, hugging
  //     rounded clip corner boxes (smooth and semi-smooth), overhanging outside the clip rect, and P1-1 clipped
  //     top/bottom corner-only slices where mTop/mBottom must stay within [hTop, hBottom].
  {
    struct {
      double lw, lh, sc;
      float bx, by, bw, bh, br[4], blur;
      float cx0, cy0, cx1, cy1, rc, rs;
      long max_shaded;
      const char *name;
    } cases[6] = {
      {692.0, 763.0, 2.25, 68.0f, 548.0f, 614.2f, 168.9f, {26, 26, 26, 26}, 1.0f,
       64.0f, 6.2f, 686.2f, 756.9f, 15.78f, 1.0f, 150000L, "rc_shadow_mid"},
      {692.0, 763.0, 2.25, 64.0f, 6.2f, 622.2f, 750.7f, {16, 16, 16, 16}, 8.0f,
       64.0f, 6.2f, 686.2f, 756.9f, 40.0f, 1.0f, 0L, "rc_shadow_corner_hug"},
      {692.0, 763.0, 2.0, 64.0f, 6.2f, 622.2f, 750.7f, {12, 12, 12, 12}, 8.0f,
       64.0f, 6.2f, 686.2f, 756.9f, 40.0f, 0.5f, 0L, "rc_shadow_semi_corner"},
      {692.0, 763.0, 2.25, 40.0f, 500.0f, 670.0f, 300.0f, {20, 20, 20, 20}, 8.0f,
       64.0f, 6.2f, 686.2f, 756.9f, 30.0f, 1.0f, 0L, "rc_shadow_overhang"},
      {1024.0, 440.0, 1.0, 0.0f, 0.0f, 1024.0f, 400.0f, {128, 128, 0, 0}, 4.0f,
       -20.0f, 300.0f, 1044.0f, 430.0f, 8.0f, 1.0f, 0L, "rc_shadow_p1_1_top_round"},
      {1024.0, 440.0, 1.0, 0.0f, 40.0f, 1024.0f, 400.0f, {0, 0, 128, 128}, 4.0f,
       -20.0f, 10.0f, 1044.0f, 140.0f, 8.0f, 1.0f, 0L, "rc_shadow_p1_1_bot_round"},
    };
    for (int ci = 0; ci < 6; ci++) {
      mb_render_init_offscreen(cases[ci].lw, cases[ci].lh, cases[ci].sc);
      MBStrip to = mb_strip(0, 0, (int)ceilf((float)(cases[ci].lw * cases[ci].sc)),
                            (int)ceilf((float)(cases[ci].lh * cases[ci].sc)));
      Scene sf = {.W = cases[ci].lw, .H = cases[ci].lh}, sr = {.W = cases[ci].lw, .H = cases[ci].lh};
      float *sh = add(&sf, cases[ci].bx, cases[ci].by, cases[ci].bw, cases[ci].bh, 2, 0.0, 0.0, 0.0, 0);
      for (int k = 0; k < 4; k++) sh[36 + k] = cases[ci].br[k];
      sh[7] = cases[ci].blur; sh[11] = 0.3f; sh[12] = 0.0f;
      sh[16] = cases[ci].cx0 - 1.0f; sh[17] = cases[ci].cy0 - 1.0f;
      sh[18] = cases[ci].cx1 + 1.0f; sh[19] = cases[ci].cy1 + 1.0f;
      sh[60] = cases[ci].cx0; sh[61] = cases[ci].cy0;
      sh[62] = cases[ci].cx1; sh[63] = cases[ci].cy1;
      sh[24] = sh[25] = sh[26] = sh[27] = cases[ci].rc;
      sh[28] = sh[29] = sh[30] = sh[31] = cases[ci].rs;
      float *card = add(&sf, cases[ci].bx, cases[ci].by, cases[ci].bw, cases[ci].bh, 0, 0.98, 0.98, 0.97, 0);
      for (int k = 0; k < 4; k++) card[36 + k] = cases[ci].br[k];
      card[16] = sh[16]; card[17] = sh[17]; card[18] = sh[18]; card[19] = sh[19];
      card[60] = sh[60]; card[61] = sh[61]; card[62] = sh[62]; card[63] = sh[63];
      for (int k = 24; k < 32; k++) card[k] = sh[k];

      MBStrip st[MB_STRIPS];
      int ns = mb_bands(sf.d, 0, 2, (float)cases[ci].sc, to, st);
      CHECK(ns > 0);
      for (int a = 0; a < ns; a++)
        for (int b = a + 1; b < ns; b++)
          CHECK(mb_strip_area(mb_strip_meet(st[a], st[b])) == 0);
      long shaded = 0;
      for (int k = 0; k < ns; k++) shaded += mb_strip_area(st[k]);
      long whole = mb_strip_area(mb_whole(sf.d, 2, (float)cases[ci].sc, to));
      if (cases[ci].max_shaded > 0) CHECK(shaded < cases[ci].max_shaded);

      for (int j = 0; j < 2; j++) {
        float *q = add(&sr, 0, 0, 1, 1, 0, 0, 0, 0, 0);
        memcpy(q, sf.d + (size_t)j * MB_INST, MB_INST * sizeof(float));
        q[40] = (float)(cases[ci].lw + 500.0); q[41] = (float)(cases[ci].lh + 500.0);
        q[42] = (float)(cases[ci].lw + 520.0); q[43] = (float)(cases[ci].lh + 520.0);
        q[44] = q[45] = q[46] = q[47] = -4.0f;
      }
      CHECK(mb_bands(sr.d, 0, 2, (float)cases[ci].sc, to, st) == -1);
      CHECK(mb_bands(sr.d, 1, 2, (float)cases[ci].sc, to, st) == -1);
      double tm_f[2] = {-1.0, -1.0}, tm_c[2] = {-1.0, -1.0}, tm_r[2] = {-1.0, -1.0};
      mb_render_draw_timed(sf.d, sf.n, 0.95, 0.95, 0.96, tm_f);
      int wf = 0, hf = 0, wr = 0, hr = 0;
      uint8_t *pf = read_texture(off_target, &wf, &hf);
      // Clear off_target to a distinct color so a silent early-return on sr cannot self-compare against pf.
      float dummy[MB_INST] = {0};
      mb_render_draw_timed(dummy, 0, 0.1, 0.9, 0.1, tm_c);
      mb_render_draw_timed(sr.d, sr.n, 0.95, 0.95, 0.96, tm_r);
      uint8_t *pr = read_texture(off_target, &wr, &hr);
      int has_contrast = 0;
      if (pf != NULL && wf > 0 && hf > 0) {
        for (size_t i = 4; i < (size_t)wf * (size_t)hf * 4u; i += 4) {
          if (pf[i] != pf[0] || pf[i + 1] != pf[1] || pf[i + 2] != pf[2] || pf[i + 3] != pf[3]) {
            has_contrast = 1;
            break;
          }
        }
      }
      int ok_buf = (pf != NULL && pr != NULL && wf > 0 && hf > 0 && wf == wr && hf == hr && has_contrast);
      int eq = ok_buf && memcmp(pf, pr, (size_t)wf * (size_t)hf * 4u) == 0;
      CHECK(tm_f[0] > 0.0 && tm_c[0] > 0.0 && tm_r[0] > 0.0 && eq);
      printf("apple_render_batch_test: %s (%.2gx): memcmp=%d, shaded %ld of %ld px\n",
             cases[ci].name, cases[ci].sc, eq ? 0 : 1, shaded, whole);
      free(pf); free(pr); free(sf.d); free(sr.d);
    }
    mb_render_init_offscreen(400, 320, 2);
  }

  // (g) Capsule and quasi-capsule (0 < s < 1) straight-middle parity on Metal: shadow+fill, hollow border,
  //     and solid fill across horizontal, vertical, and asymmetric corner geometries.
  {
    struct {
      float x, y, w, h, rr[4], bw;
      double sc;
      int mode; // 0: shadow+fill, 1: hollow border, 2: solid fill
      const char *name;
    } cases[11] = {
      {40.0f, 100.0f, 614.2f, 52.0f, {26, 26, 26, 26}, 0.0f, 2.25, 0, "cap_h_shadow"},
      {40.0f, 100.0f, 614.2f, 52.0f, {26, 26, 26, 26}, 0.89f, 2.25, 1, "cap_h_hollow"},
      {40.0f, 100.0f, 614.2f, 52.0f, {26, 26, 26, 26}, 0.0f, 2.25, 2, "cap_h_fill"},
      {100.0f, 40.0f, 52.0f, 614.2f, {26, 26, 26, 26}, 0.0f, 2.25, 0, "cap_v_shadow"},
      {100.0f, 40.0f, 52.0f, 614.2f, {26, 26, 26, 26}, 0.89f, 2.25, 1, "cap_v_hollow"},
      {100.0f, 40.0f, 52.0f, 614.2f, {26, 26, 26, 26}, 0.0f, 2.625, 2, "cap_v_fill"},
      {40.0f, 100.0f, 614.2f, 52.0f, {22, 22, 22, 22}, 0.0f, 2.25, 0, "qcap_h_shadow"},
      {40.0f, 100.0f, 614.2f, 52.0f, {22, 22, 22, 22}, 0.89f, 2.25, 1, "qcap_h_hollow"},
      {40.0f, 100.0f, 614.2f, 52.0f, {22, 22, 22, 22}, 0.0f, 2.25, 2, "qcap_h_fill"},
      {100.0f, 40.0f, 52.0f, 614.2f, {22, 22, 22, 22}, 0.0f, 2.25, 0, "qcap_v_shadow"},
      {40.0f, 100.0f, 614.2f, 52.0f, {26, 0, -20, 10}, 0.0f, 2.25, 0, "cap_h_asym_shadow"},
    };
    const double lw = 700.0, lh = 700.0;
    for (int ci = 0; ci < 11; ci++) {
      double sc = cases[ci].sc;
      mb_render_init_offscreen(lw, lh, sc);
      MBStrip to = mb_strip(0, 0, (int)ceilf((float)(lw * sc)), (int)ceilf((float)(lh * sc)));
      Scene sf = {.W = lw, .H = lh}, sr = {.W = lw, .H = lh};
      if (cases[ci].mode == 0) {
        float *sh = add(&sf, cases[ci].x, cases[ci].y, cases[ci].w, cases[ci].h, 2, 0.0, 0.0, 0.0, 0);
        sh[7] = 4.0f; sh[11] = 0.35f; sh[12] = 0.0f;
        for (int k = 0; k < 4; k++) sh[36 + k] = cases[ci].rr[k];
        float *card = add(&sf, cases[ci].x, cases[ci].y, cases[ci].w, cases[ci].h, 0, 0.25, 0.55, 0.85, 0);
        for (int k = 0; k < 4; k++) card[36 + k] = cases[ci].rr[k];
      } else if (cases[ci].mode == 1) {
        float *ring = add(&sf, cases[ci].x, cases[ci].y, cases[ci].w, cases[ci].h, 0, 0.20, 0.45, 0.75, 0);
        ring[11] = 0.0f; ring[6] = cases[ci].bw;
        ring[12] = 0.20f; ring[13] = 0.45f; ring[14] = 0.75f; ring[15] = 1.0f;
        for (int k = 0; k < 4; k++) ring[36 + k] = cases[ci].rr[k];
      } else {
        float *fill = add(&sf, cases[ci].x, cases[ci].y, cases[ci].w, cases[ci].h, 0, 0.25, 0.55, 0.85, 0);
        for (int k = 0; k < 4; k++) fill[36 + k] = cases[ci].rr[k];
      }
      MBStrip st[MB_STRIPS];
      int ns = mb_bands(sf.d, 0, sf.n, (float)sc, to, st);
      CHECK(ns > 0);
      for (int a = 0; a < ns; a++)
        for (int b = a + 1; b < ns; b++)
          CHECK(mb_strip_area(mb_strip_meet(st[a], st[b])) == 0);
      for (int j = 0; j < sf.n; j++) {
        float *q = add(&sr, 0, 0, 1, 1, 0, 0, 0, 0, 0);
        memcpy(q, sf.d + (size_t)j * MB_INST, MB_INST * sizeof(float));
        if (cases[ci].mode == 1) {
          // Hollow border bypasses outer-clip checks in mb_bands (zero inside its own hole); place a 0.001pt notch
          // 500pt above the box so max(d, b) == d bit-for-bit while mb_bands returns -1 via a[22] > 0.
          q[21] = -500.0f;
          q[22] = 0.001f;
        } else {
          q[40] = (float)(lw + 500.0); q[41] = (float)(lh + 500.0);
          q[42] = (float)(lw + 520.0); q[43] = (float)(lh + 520.0);
          q[44] = q[45] = q[46] = q[47] = -4.0f;
        }
      }
      for (int j = 0; j < sf.n; j++) {
        CHECK(mb_bands(sr.d, j, sf.n, (float)sc, to, st) == -1);
      }
      double tm_f[2] = {-1.0, -1.0}, tm_c[2] = {-1.0, -1.0}, tm_r[2] = {-1.0, -1.0};
      mb_render_draw_timed(sf.d, sf.n, 0.96, 0.95, 0.94, tm_f);
      int wf = 0, hf = 0, wr = 0, hr = 0;
      uint8_t *pf = read_texture(off_target, &wf, &hf);
      float dummy[MB_INST] = {0};
      mb_render_draw_timed(dummy, 0, 0.1, 0.9, 0.1, tm_c);
      mb_render_draw_timed(sr.d, sr.n, 0.96, 0.95, 0.94, tm_r);
      uint8_t *pr = read_texture(off_target, &wr, &hr);
      int has_contrast = 0;
      if (pf != NULL && wf > 0 && hf > 0) {
        for (size_t i = 4; i < (size_t)wf * (size_t)hf * 4u; i += 4) {
          if (pf[i] != pf[0] || pf[i + 1] != pf[1] || pf[i + 2] != pf[2] || pf[i + 3] != pf[3]) {
            has_contrast = 1;
            break;
          }
        }
      }
      int ok_buf = (pf != NULL && pr != NULL && wf > 0 && hf > 0 && wf == wr && hf == hr && has_contrast);
      int eq = ok_buf && memcmp(pf, pr, (size_t)wf * (size_t)hf * 4u) == 0;
      CHECK(tm_f[0] > 0.0 && tm_c[0] > 0.0 && tm_r[0] > 0.0 && eq);
      printf("apple_render_batch_test: %s (%.3gx): memcmp=%d, n=%d\n", cases[ci].name, sc, eq ? 0 : 1, ns);
      free(pf); free(pr); free(sf.d); free(sr.d);
    }
    mb_render_init_offscreen(400, 320, 2);
  }
  if (failed == f0) printf("apple_render_batch_test: rounded_clip_culling_parity ok\n");
}

// next_room that cannot grow (memory out): NULL, next_inst and next_cap as they were; mb_render_read /
// mb_render_read_snapshot_inst give no pixels and keep the last frame, mb_render_present draws nothing and asks the next
// frame whole, mb_render_draw_timed gives its permit back; the next frame with memory again is drawn as before, the same
// pixels to the byte.
static void test_next_room_oom(void) {
  int f0 = failed;
  glass_free();
  mb_render_init_offscreen(400, 300, 1);
  Scene s = {.W = 400, .H = 300};
  page(&s, 0, 0.95);
  frosted(&s, 40, 60, 200, 80, 12, -1);
  int w = 0, h = 0;
  uint8_t *before = mb_render_read(s.d, s.n, 1, 1, 1, &w, &h);
  CHECK(before != NULL && w == 400 && h == 300);
  const float *was_last = last_inst;
  int32_t was_count = last_count;
  // (room asked past what next_inst holds: grown, and that fails)
  float *was = next_inst;
  size_t was_cap = next_cap;
  int32_t more = (int32_t)(was_cap / (MB_INST * sizeof(float))) + 64;
  test_fail_next_room = 1;
  long r0 = test_next_room_reallocs;
  CHECK(next_room(more) == NULL);
  CHECK(test_next_room_reallocs == r0 + 1);
  CHECK(next_inst == was && next_cap == was_cap);
  // the callers, next_inst made to grow: each backs off
  next_cap = 0;
  int pw = -1, ph = -1;
  CHECK(mb_render_read(s.d, s.n, 1, 1, 1, &pw, &ph) == NULL);
  CHECK(last_inst == was_last && last_count == was_count);
  next_cap = 0;
  CHECK(mb_render_read_snapshot_inst(s.d, s.n, 1, 1, 1, 0, &pw, &ph) == NULL);
  CHECK(last_inst == was_last && last_count == was_count);
  next_cap = 0;
  rw->said.whole = 0;
  shown_ok = 1;
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(rw->said.whole == 1 && shown_ok == 0);
  CHECK(last_inst == was_last && last_count == was_count);
  // (more times than the ring has permits: one not given back each time would leave none for the frames after)
  for (int i = 0; i < 8; i++) {
    next_cap = 0;
    double out[2] = {-1, -1};
    mb_render_draw_timed(s.d, s.n, 1, 1, 1, out);
    CHECK(out[0] == 0.0 && out[1] == 0.0);
  }
  next_cap = was_cap;
  test_fail_next_room = 0;
  // memory again: the same frame, the same pixels; the permit given back (draw_timed does not wait its time out)
  for (int i = 0; i < 4; i++) {
    double t[2] = {-1, -1};
    mb_render_draw_timed(s.d, s.n, 1, 1, 1, t);
    CHECK(t[0] > 0.0);
  }
  int w2 = 0, h2 = 0;
  uint8_t *after = mb_render_read(s.d, s.n, 1, 1, 1, &w2, &h2);
  CHECK(after != NULL && w2 == w && h2 == h);
  if (before && after && w2 == w && h2 == h) CHECK(memcmp(before, after, (size_t)w * h * 4) == 0);
  free(before);
  free(after);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: next_room_oom ok\n");
}

// 10. Multi-rect partial redraw (`encode_rects`): single render pass across disjoint dirty rects, CPU scissor culling
// (`inst_in_px_rect`) + off-rect `kind == 8` foreground lens culling, 0-byte pixel parity with whole-frame redraw
// (including rotated rects, perspective quads `kind == 17`, `kind == 2` shadow blur reach, glass-group `pre_hits`
// isolation and `ad_cur_mask` reset across `ri`), and off-rect `encode_missing` preservation.
static void build_partial_scene(Scene *s, int tick, int with_missing_kind) {
  s->n = 0;
  double W = s->W, H = s->H;
  add(s, 0, 0, W, H, 0, 0.96, 0.96, 0.97, 0);
  // 80 bubbles + shadows + rounded-clip inner badges
  for (int i = 0; i < 80; i++) {
    double yy = 78.0 + i * 9.0;
    double bx = (i & 1) ? 190.0 : 16.0;
    double bw = 150.0;
    float *sh = add(s, bx, yy + 1.0, bw, 7.0, 2, 0, 0, 0, 0);
    sh[4] = 3.0f; sh[7] = 2.0f; sh[11] = 0.08f;
    float *r = add(s, bx, yy, bw, 7.0, 0, (i & 1) ? 0.15 : 0.85, 0.45, 0.9, 0);
    r[4] = 3.0f;
  }
  // Rotated rect (b[32] != 0) near dirty rect #2
  float *rot = add(s, W - 56.0, 122.0, 18.0, 10.0, 0, 0.85, 0.2, 0.25, 0);
  rot[32] = 0.55f;
  // Perspective quad (kind == 17) near dirty rect #3
  float *pq = add(s, 0, 0, 10, 10, 17, 0.2, 0.7, 0.35, 0);
  pq[32] = 22.0f; pq[33] = (float)(H * 0.45);
  pq[34] = 38.0f; pq[35] = (float)(H * 0.45 + 2.0);
  pq[36] = 36.0f; pq[37] = (float)(H * 0.45 + 12.0);
  pq[38] = 20.0f; pq[39] = (float)(H * 0.45 + 10.0);
  // Shadow (kind == 2) whose base rect is outside dirty rect #4 (x=214..240) but blur reach (sigma=5 -> 17pt) reaches inside!
  float *reach_sh = add(s, 198.0, H * 0.65, 10.0, 14.0, 2, 0.0, 0.0, 0.0, 0);
  reach_sh[4] = 4.0f; reach_sh[7] = 5.0f; reach_sh[11] = 0.45f;
  // A fifth indicator changes only its top curve. Draw it within dirty rect #2.
  float *fade = add(s, W - 47.0, 117.0, 18.0, 18.0, 0, 1, 1, 1, 0);
  fade[52] = 117.0f;
  fade[53] = (tick & 1) ? -18.0f : 18.0f;
  fade[56] = (float)W - 47.0f;
  fade[57] = -8.0f;
  // 4 small mutable indicators in disjoint dirty regions
  if (tick & 1) add(s, 30.0, H - 96.0, 3.0, 18.0, 0, 0.1, 0.45, 0.95, 0);
  add(s, W - 44.0, 120.0, 12.0, 12.0, 0, (tick & 1) ? 0.9 : 0.2, 0.3, 0.5, 0);
  add(s, 24.0, H * 0.45, 14.0, 10.0, 0, 0.2, (tick & 1) ? 0.85 : 0.35, 0.3, 0);
  add(s, 218.0, H * 0.65, 16.0, 12.0, 0, 0.5, 0.2, (tick & 1) ? 0.9 : 0.25, 0);
  // Optional off-rect missing image (tid=999 -> mb_image_texture returns nil)
  if (with_missing_kind == 1) {
    add(s, W - 60.0, H - 180.0, 20.0, 20.0, 4, 1, 1, 1, 999);
  }
  // Off-rect foreground refracting lens (kind == 8) at (W - 150, 200, 120, 48) with 8 children
  float *hl = add(s, W - 150.0, 200.0, 120.0, 48.0, 8, 1, 1, 1, 0);
  hl[4] = 24.0f; hl[7] = 2.0f; hl[11] = 1.0f; hl[12] = 8.0f; hl[14] = 5.0f;
  for (int c = 0; c < 8; c++) {
    double ctid = (with_missing_kind == 2 && c == 3) ? 999.0 : 0.0;
    float *ch = add(s, W - 142.0 + (c % 4) * 26.0, 208.0 + (c / 4) * 16.0, 20.0, 12.0, ctid > 0 ? 4 : 0, 0.2, 0.4, 0.8, ctid);
    ch[4] = 4.0f;
  }
  // 3 disjoint top-level glass groups (top-left, top-right, bottom composer)
  liquid(s, 12.0, 12.0, 52.0, 44.0, 2.0, 0.404, -1);
  liquid(s, W - 110.0, 12.0, 98.0, 44.0, 2.0, 0.404, -2);
  liquid(s, 12.0, H - 58.0, W - 24.0, 46.0, 3.0, 0.30, -3);
}

// Read both targets back, as the device partial-frame checker does. Rebuild the
// reference captures from scratch so a poisoned partial-frame slot cannot mask an error.
static void test_partial_check_current_frame(CAMetalLayer *layer, int poison) {
  mb_render_init(layer);
  mb_render_set_size(320, 230, 2);
  mb_render_adaptive_reset();
  slots_invalidate();
  int saved = partial_check;
  partial_check = 1;
  Scene s = {.W = 320, .H = 230};
  add(&s, 0, 0, s.W, s.H, 0, 0.9, 0.9, 0.9, 0);
  frosted(&s, 55, 145, 190, 40, 3, -1);
  float *cursor = add(&s, 90, 154, 2, 18, 0, 0.1, 0.2, 0.4, 0);
  mb_host_render_dirty(0, 0, -1, -1);
  mb_render_present(s.d, s.n, 1, 1, 1);
  int slot = -1;
  for (int i = 0; i < MB_GLASS_SLOTS; i++)
    if (slots[i].valid && slots[i].tid == -1 && slot_bt[i]) slot = i;
  CHECK(slot >= 0);
  if (slot < 0) {
    partial_check = saved;
    free(s.d);
    return;
  }
  id<MTLTexture> texture = slot_bt[slot];
  uint64_t gen = slots[slot].gen;
  if (poison) {
    // Replace only the pixels. The real key and generation still match.
    MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture = texture;
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;
    pass.colorAttachments[0].clearColor = MTLClearColorMake(1, 0, 0, 1);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    [[cb renderCommandEncoderWithDescriptor:pass] endEncoding];
    [cb commit]; [cb waitUntilCompleted];
    cursor[8] = 0.7f;
    mb_host_render_dirty(0, 0, -1, -1);
    mb_render_present(s.d, s.n, 1, 1, 1);
  }
  int before = partial_frames, failures = partial_check_failures;
  cursor[8] = 0.95f;
  mb_host_render_dirty(88, 152, 6, 22);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(partial_frames == before + 1 && partial_check_failures == failures + poison);
  CHECK(poison ? partial_check_bytes > 0 : partial_check_bytes == 0);
  CHECK(slots[slot].valid && slots[slot].gen == gen && slot_bt[slot] == texture);
  partial_check = 0;
  int blurs = blurs_made;
  unsigned last_used = slots[slot].used;
  cursor[8] = 0.3f;
  mb_host_render_dirty(88, 152, 6, 22);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  CHECK(slots[slot].used > last_used && blurs_made == blurs && sc.width == 14 && sc.height == 46);
  printf("partial checker %s: %ld bytes apart, following frame %d new blurs\n",
         poison ? "corrupt" : "warm", partial_check_bytes, blurs_made - blurs);
  partial_check = saved;
  if (poison) slots_invalidate();
  free(s.d);
}

static void test_shared_glass_binding(int kind) {
  const int W = 320, H = 230;
  mb_render_init_offscreen(W, H, 2);
  at_w = W; at_h = H; at_scale = 2;
  ensure_canvas(rw, W * 2, H * 2);
  slots_invalidate();
  __attribute__((objc_precise_lifetime)) MBFrame *snapshot = [MBFrame new];
  CHECK(tex_append(&snapshot->texs, 1, stand_tex));
  at_texs = &snapshot->texs;
  Scene s = {.W = W, .H = H};
  page(&s, 0, 0.96);
  frosted(&s, 55, 145, 190, 40, 3, -1);
  float *middle = add(&s, 50, 50, 2, 2, kind, 1, 1, 1, kind == 4 ? 1 : 0);
  if (kind == 8) {
    middle[12] = 1;
    add(&s, 50, 50, 2, 2, 0, 1, 1, 1, 0);
  } else if (kind == 14) {
    middle[6] = 1;
    add(&s, 50, 50, 2, 2, 15, 1, 1, 1, 0);
  }
  float *cursor = add(&s, 90, 154, 2, 18, 0, 0.1, 0.2, 0.4, 0);
  frosted(&s, 90, 155, 80, 20, 3, -1);
  MBDirty whole = {.told = 1, .whole = 1}, part = {.told = 1};
  dirty_add(&part, 88, 152, 6, 22);
  for (int partial = 0; partial <= 1; partial++) {
    if (partial) cursor[8] = 0.95f;
    id<MTLBuffer> buf = ring_put(s.d, s.n, 0.96, 0.96, 0.96, 1);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    int before = blurs_made;
    draw_parts(cb, rw->cv, buf, s.n, 0.96, 0.96, 0.96, 1, partial, partial ? &part : &whole, -1, 0);
    [cb commit]; [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
      fprintf(stderr, "apple_render_batch_test: command buffer failed at line %d: status=%ld error=%s\n",
              __LINE__, (long)cb.status, cb.error ? cb.error.description.UTF8String : "(null)");
    }
    CHECK(cb.status == MTLCommandBufferStatusCompleted);
    CHECK(blurs_made - before == (kind == 4 ? 1 : 2) - partial);
    if (partial) {
      printf("shared glass, kind %d: scissor %lux%lu, new blurs %d\n", kind,
             (unsigned long)sc.width, (unsigned long)sc.height, blurs_made - before);
      CHECK(sc.width == (kind == 4 ? 14 : 210) && sc.height == (kind == 4 ? 46 : 90));
    }
  }
  at_texs = NULL;
  free(s.d);
}

static void test_kept_blur_copy_boundaries(void) {
  const int W = 240, H = 160, scale = 1;
  mb_render_init_offscreen(W, H, scale);
  at_w = W; at_h = H; at_scale = scale; at_through_n = 0;
  ensure_canvas(rw, W * scale, H * scale);
  // A gradient before and a shadow after the first glass share its slot value. Only the second glass
  // widens the capture. The gradient under that second glass must be kept with its own t0 intact.
  {
    Scene s = {.W = W, .H = H};
    add(&s, 4, 60, 12, 12, 11, 1, 0, 0, -3);
    add(&s, 124, 60, 12, 12, 11, 0, 1, 0, MB_STREAM_TEX + 1);
    frosted(&s, 52, 56, 24, 20, 2, -3);
    add(&s, 206, 60, 12, 12, 2, 0, 0, 0, -3);
    frosted(&s, 120, 56, 24, 20, 2, -3);
    frosted(&s, 52, 56, 24, 20, 2, -4);
    Grab shared, outer;
    CHECK(grab_of_with_donors(&shared, s.d, 2, 3, s.n, W, H, NULL));
    CHECK(shared.g.gb[0] == 50 && shared.g.gb[2] == 146);
    CHECK(grab_of_with_donors(&outer, s.d, 5, 6, s.n, W, H, NULL));
    CHECK(under_take(s.d, 5, s.n, s.n, &outer, W, H));
    CHECK(under_picked == 3 && under_now_n == 3 * MB_INST &&
          !memcmp(under_now, s.d + MB_INST, 2 * MB_INST * sizeof(float)) &&
          !memcmp(under_now + 2 * MB_INST, s.d + 4 * MB_INST, MB_INST * sizeof(float)));
    free(s.d);
  }
  MBDirty whole = {.told = 1, .whole = 1};
  uint8_t *(^draw_one)(Scene *) = ^(Scene *s) {
    id<MTLBuffer> buf = ring_put(s->d, s->n, 0.96, 0.96, 0.96, 1);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    draw_parts(cb, rw->cv, buf, s->n, 0.96, 0.96, 0.96, 1, 0, &whole, -1, 0);
    [cb commit]; [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted);
    return read_region(rw->cv, W * scale, H * scale, 4);
  };
  // Case 1: i == 0 is a !hit glass with tid=-1; green rect at i==1; frosted tid=-1 at i==2; outer tid=-3 at i==3.
  // Without i==0, frosted tid=-1 captures AFTER the green rect, so outer tid=-3 sees green instead of background.
  for (int mode = 0; mode < 2; mode++) {
    Scene a = {.W = W, .H = H}, b = {.W = W, .H = H};
    if (mode == 0) {
      // i == 0 !hit glass
      frosted(&a, 180, 4, 24, 16, 2, -1);
    } else {
      // crossing k == 8 boundary whose child has tid == -1, followed by !hit glass with same tid == -1
      float *lens = add(&a, 180, 4, 16, 16, 8, 1, 1, 1, 0);
      lens[12] = 1;
      frosted(&a, 182, 6, 12, 12, 2, -1);
      frosted(&a, 180, 28, 24, 16, 2, -1);
      float *lens_b = add(&b, 180, 4, 16, 16, 8, 1, 1, 1, 0);
      lens_b[12] = 1;
      frosted(&b, 182, 6, 12, 12, 2, -1);
    }
    add(&a, 16, 64, 64, 48, 0, 0.9, 0.05, 0.05, 0);
    float *ga = frosted(&a, 32, 72, 64, 32, 2, -1); ga[11] = 0.1f;
    float *oa = frosted(&a, 40, 76, 40, 24, 2, -3); oa[11] = 0.1f;

    add(&b, 16, 64, 64, 48, 0, 0.9, 0.05, 0.05, 0);
    float *gb = frosted(&b, 32, 72, 64, 32, 2, -1); gb[11] = 0.1f;
    float *ob = frosted(&b, 40, 76, 40, 24, 2, -3); ob[11] = 0.1f;

    slots_invalidate();
    uint8_t *px_a = draw_one(&a);
    uint8_t *px_kept = draw_one(&b);
    slots_invalidate();
    uint8_t *px_cold = draw_one(&b);
    int most = 0;
    for (int i = 0; i < W * H * 4; i++) {
      int d = abs((int)px_kept[i] - (int)px_cold[i]);
      if (d > most) most = d;
    }
    int px_off = (88 * W + 60) * 4;
    int delta_ab = abs((int)px_a[px_off + 1] - (int)px_cold[px_off + 1]);
    printf("kept_blur_copy_boundaries mode %d: delta_ab=%d, kept_vs_cold=%d\n", mode, delta_ab, most);
    CHECK(delta_ab > 30);
    CHECK(most == 0);
    free(px_a); free(px_kept); free(px_cold);
    free(a.d); free(b.d);
  }
}

static void test_glass_overlay_damage(void) {
  const int W = 320, H = 230, scale = 2;
  mb_render_init_offscreen(W, H, scale);
  at_w = W; at_h = H; at_scale = scale; at_through_n = 0;
  ensure_canvas(rw, W * scale, H * scale);
  Scene s = {.W = W, .H = H};
  page(&s, 0, 0.96);
  float *band = frosted(&s, 0, 158, W, 60, 5, -31);
  band[22] = -1; band[52] = 158; band[53] = 60;
  liquid(&s, 55, 145, 190, 40, 3, 0.404, -32);
  float *cursor = add(&s, 90, 154, 2, 18, 0, 0.06, 0.18, 0.92, 0);
  MBDirty whole = { .told = 1, .whole = 1 };
  MBDirty part = { .told = 1 };
  dirty_add(&part, 88, 152, 6, 22);
  for (int mode = 0; mode < 3; mode++) {
    slots_invalidate();
    id<MTLBuffer> old = ring_put(s.d, s.n, 0.96, 0.96, 0.96, 1);
    id<MTLCommandBuffer> warm = [queue commandBuffer];
    draw_parts(warm, rw->cv, old, s.n, 0.96, 0.96, 0.96, 1, 0, &whole, -1, 0);
    [warm commit]; [warm waitUntilCompleted];
    if (mode == 1) slots_invalidate();
    if (mode == 2) {
      // A miss before a hit. Force allocation to prefer the later capture's
      // slot unless the damage planner has reserved it.
      for (int i = 0; i < MB_GLASS_SLOTS; i++) {
        if (slots[i].tid == -31) slots[i].valid = 0;
        slots[i].used = slots[i].tid == -32 ? 0 : slots_clock + 1;
      }
    }
    cursor[8] = 1.0f - cursor[8];
    id<MTLBuffer> buf = ring_put(s.d, s.n, 0.96, 0.96, 0.96, 1);
    long before = blurs_made;
    id<MTLCommandBuffer> partial = [queue commandBuffer];
    int np = draw_parts(partial, rw->cv, buf, s.n, 0.96, 0.96, 0.96, 1, 1, &part, -1, 0);
    [partial commit]; [partial waitUntilCompleted];
    MTLScissorRect drawn = sc;
    long blurred = blurs_made - before;
    CHECK(np == 1);
    CHECK(blurred == (mode == 0 ? 0 : mode == 1 ? 2 : 1));
    CHECK(mode == 0 ? sc.width == 14 && sc.height == 46 : sc.width == W * scale);
    int w = 0, h = 0, fw = 0, fh = 0;
    uint8_t *px = read_texture(rw->cv, &w, &h);
    slots_invalidate();
    id<MTLCommandBuffer> ref = [queue commandBuffer];
    draw_parts(ref, off_target, buf, s.n, 0.96, 0.96, 0.96, 1, 0, &whole, -1, 0);
    [ref commit]; [ref waitUntilCompleted];
    uint8_t *all = read_texture(off_target, &fw, &fh);
    CHECK(px && all && w == W * scale && h == H * scale && fw == w && fh == h);
    if (px && all && fw == w && fh == h) {
      int different = 0;
      for (int i = 0; i < w * h; i++) different += memcmp(px + 4 * i, all + 4 * i, 4) != 0;
      printf("glass overlay %s: scissor %lux%lu, blurs %ld, pixels different %d/%d\n",
             mode == 0 ? "hit" : mode == 1 ? "cold" : "mixed", (unsigned long)drawn.width,
             (unsigned long)drawn.height, blurred, different, w * h);
      CHECK(different == 0);
    }
    free(px); free(all);
  }
  free(s.d);
}

// Every active blur here has k >= 1, so a clear of lv[0] is the layer copy alone.
// Compare the old partial path, the culled partial path and a cold full frame.
static void test_partial_blur_layers(void) {
  float records[3][MB_INST] = {{0}};
  records[0][5] = 14;
  records[2][5] = 15;
  CHECK(plain_blur_layer_end(*records, 0, 2) == -1);
  for (int kind = 0; kind <= 18; kind++) {
    if (kind == 15) continue;
    records[1][5] = kind;
    CHECK(plain_blur_layer_end(*records, 0, 3) == (kind == 0 || kind == 2 ? 2 : -1));
  }
  records[1][5] = 2;
  records[1][23] = -1;
  CHECK(plain_blur_layer_end(*records, 0, 3) == -1);
  records[1][23] = 0;
  records[1][20] = -1;
  CHECK(plain_blur_layer_end(*records, 0, 3) == -1);
  records[1][20] = 0;
  records[2][40] = 1;
  CHECK(plain_blur_layer_end(*records, 0, 3) == -1);

  const int W = 320, H = 240;
  for (int scale = 1; scale <= 3; scale++) @autoreleasepool {
    mb_render_init_offscreen(W, H, scale);
    at_w = W; at_h = H; at_scale = scale; at_through_n = 0;
    ensure_canvas(rw, W * scale, H * scale);
    MTLScissorRect part = {220 * scale, 80 * scale, 40 * scale, 80 * scale};
    Scene s = {.W = W, .H = H};
    for (int mixed = 0; mixed <= 1; mixed++) {
      s.n = 0;
      // Two misses, including a two-pixel gap, and a passthrough.
      for (int i = 0; i < 3; i++) {
        double x = i == 1 ? 166 - 2.0 / scale : 12;
        double w = i == 1 ? 40 : 120;
        float *push = add(&s, x, 40, w, 130, 14, 0, 0, 0, 0);
        push[7] = i == 2 ? 0 : 4;
        push[6] = i == 2;
        add(&s, x, 40, w, 130, 0, 1, 0.2, 0.3, 0);
        float *pop = add(&s, x, 40, w, 130, 15, 1, 1, 1, 0);
        pop[11] = 0.65; pop[16] = x + 2;
      }
      if (mixed) {
        // One pixel away, crossing, glass inside, nested and inactive (children draw on parent).
        for (int i = 0; i < 5; i++) {
          double x = i == 0 ? 166 - 1.0 / scale : i == 1 ? 210 : i == 4 ? -100 : 38;
          add(&s, x, 96, 40, 48, 14, 0, 0, 0, 0)[7] = 4;
          if (i == 3) add(&s, x, 96, 40, 48, 14, 0, 0, 0, 0)[7] = 4;
          add(&s, i == 4 ? 238 : x, 96, 20, 48, 0, 0.3, 0.6, 1, 0);
          if (i == 2) frosted(&s, x, 96, 38, 40, 4, -1);
          if (i == 3) add(&s, x, 96, 40, 48, 15, 1, 1, 1, 0);
          add(&s, x, 96, 40, 48, 15, 1, 1, 1, 0);
        }
      }
      float *mark = add(&s, 228, 110, 8, 10, 0, 0, 0, 0, 0);
      uint8_t *px[3];
      int w, h;
      for (int mode = 0; mode < 3; mode++) {
        id<MTLTexture> dst = mode == 2 ? off_target : rw->cv;
        for (int warm = mode != 2; warm >= 0; warm--) {
          glass_free();
          mark[8] = warm ? 0 : 1;
          id<MTLBuffer> buf = ring_put(s.d, s.n, 1, 1, 1, 1);
          id<MTLCommandBuffer> cb = [queue commandBuffer];
          mb_test_enc_plain = mode == 0;
          watch_load_actions = 1;
          layer_clears = layer_copies = layer_posts = 0;
          int before = blurs_made;
          int partial = !warm && mode != 2;
          encode_rects(cb, dst, mpipe, buf, s.n, 1, 1, 1, 1, partial ? &part : NULL, partial ? 1 : -1, -1, 0);
          watch_load_actions = mb_test_enc_plain = 0;
          CHECK(blurs_made - before == mixed);
          [cb commit]; [cb waitUntilCompleted];
          if (cb.status != MTLCommandBufferStatusCompleted) {
            fprintf(stderr, "apple_render_batch_test: command buffer failed at line %d: status=%ld error=%s\n",
                    __LINE__, (long)cb.status, cb.error ? cb.error.description.UTF8String : "(null)");
          }
          CHECK(cb.status == MTLCommandBufferStatusCompleted && !encode_degraded && !encode_missing);
        }
        px[mode] = read_texture(dst, &w, &h);
        CHECK(w == W * scale && h == H * scale);
        int keep = mode != 1;
        CHECK(layer_clears == 3 * keep + 5 * mixed);
        CHECK(layer_copies == 2 * keep + 5 * mixed);
        CHECK(layer_posts == layer_copies * (scale == 1 ? 3 : 4));
        printf("blur layers @%dx mixed=%d mode=%d clear/copy/post=%ld/%ld/%ld\n",
               scale, mixed, mode, layer_clears, layer_copies, layer_posts);
      }
      for (int i = 0; i < 2; i++) CHECK(!memcmp(px[i], px[2], (size_t)w * h * 4));
      for (int i = 0; i < 3; i++) free(px[i]);
    }
    free(s.d);
  }
}

static void test_tight_blur_layer_offscreen(void) {
  int f0 = failed;
  // 1. Small overlay group_alpha uses full-window bl_tex[0] with tight renderTargetWidth/Height;
  // empty and offscreen group_alpha layers skip cleanly without allocating deeper depths.
  @autoreleasepool {
    const double W = 1440.0, H = 900.0, sc = 2.0;
    mb_render_init_offscreen(W, H, sc);
    at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
    glass_free();
    Scene s = {.W = W, .H = H};
    add(&s, 0, 0, W, H, 0, 0.96, 0.96, 0.97, 0);
    double xs[3] = {120.5, 680.0, 1280.25}, ys[3] = {84.5, 412.0, 790.75};
    for (int i = 0; i < 3; i++) {
      float *push = add(&s, xs[i], ys[i], 64, 28, 14, 0, 0, 0, 0);
      push[6] = 1.0f; push[7] = 0.0f;
      float *r = add(&s, xs[i], ys[i], 64, 28, 0, 0.15 + 0.2 * i, 0.45, 0.85, 0);
      r[4] = 8.0f;
      float *pop = add(&s, xs[i], ys[i], 64, 28, 15, 1, 1, 1, 0);
      pop[6] = 1.0f; pop[7] = 0.0f; pop[11] = 0.55f;
    }
    // Empty / completely offscreen group_alpha layers must skip cleanly without allocating deeper bl_tex.
    float *off_push = add(&s, -200, -100, 64, 28, 14, 0, 0, 0, 0);
    off_push[6] = 1.0f; off_push[7] = 0.0f;
    add(&s, -200, -100, 64, 28, 0, 1, 0, 0, 0);
    float *off_pop = add(&s, -200, -100, 64, 28, 15, 1, 1, 1, 0);
    off_pop[6] = 1.0f; off_pop[7] = 0.0f; off_pop[11] = 0.5f;
    float *empty_push = add(&s, 200, 200, 0, 20, 14, 0, 0, 0, 0);
    empty_push[6] = 1.0f; empty_push[7] = 0.0f;
    float *empty_pop = add(&s, 200, 200, 0, 20, 15, 1, 1, 1, 0);
    empty_pop[6] = 1.0f; empty_pop[7] = 0.0f; empty_pop[11] = 0.5f;

    id<MTLBuffer> buf = ring_put(s.d, s.n, 1, 1, 1, 1);
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    encode_rects(cb, off_target, mpipe, buf, s.n, 0.96, 0.96, 0.97, 1.0, NULL, -1, -1, 0);
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted) {
      fprintf(stderr, "apple_render_batch_test: tight_blur_layer cb failed: status=%ld err=%s\n",
              (long)cb.status, cb.error ? cb.error.description.UTF8String : "(null)");
    }
    CHECK(cb.status == MTLCommandBufferStatusCompleted && !encode_degraded && !encode_missing);
    CHECK(bl_tex[0] != nil);
    CHECK((int)bl_tex[0].width == (int)off_target.width && (int)bl_tex[0].height == (int)off_target.height);
    CHECK(bl_w == (int)off_target.width && bl_h == (int)off_target.height);
    CHECK(bl_tex[1] == nil);
    free(s.d);
  }
  // 2. Tight vs full-window byte-for-byte parity across banded rects, simple rects (frect guard),
  // foreground lens (kind 8), nested group_alpha, odd-pixel blur layer + frosted glass reuse, and DPRs.
  const double scales[] = {1.0, 1.25, 1.5, 2.0, 3.0, 3.25};
  for (int si = 0; si < 6; si++) @autoreleasepool {
    double sc = scales[si];
    const double W = 400.0, H = 300.0;
    mb_render_init_offscreen(W, H, sc);
    at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
    glass_free();

    Scene s = {.W = W, .H = H};
    add(&s, 0, 0, W, H, 0, 0.95, 0.95, 0.95, 0);
    // First: large bright red layer at depth 0 (non-zero origin) to populate bl_tex[0] beyond small boxes,
    // exercising draw_banded (wide rounded rect), simple sharp rect, foreground lens (kind 8), and nested depth 1.
    float *big_push = add(&s, 61.5, 21.5, 190, 170, 14, 0, 0, 0, 0);
    big_push[6] = 1.0f; big_push[7] = 0.0f;
    // Wide rounded rect triggering mb_bands / draw_banded at non-zero layer origin.
    float *br = add(&s, 61.5, 21.5, 190, 170, 0, 0.9, 0.1, 0.1, 0);
    br[4] = 12.0f;
    // Simple sharp borderless rect exercising the frect-in-layer guard when plain=1.
    add(&s, 72.0, 32.0, 44, 28, 0, 0.15, 0.25, 0.75, 0);
    // Foreground lens (kind 8) inside group_alpha followed by a sibling rect (exercises lens pass re-open).
    float *hl = add(&s, 130.0, 34.0, 72, 32, 8, 1, 1, 1, 0);
    hl[4] = 12.0f; hl[7] = 2.0f; hl[11] = 1.0f; hl[12] = 1.0f; hl[14] = 4.0f;
    float *hc = add(&s, 138.0, 40.0, 56, 20, 0, 0.95, 0.85, 0.2, 0);
    hc[4] = 4.0f;
    add(&s, 134.0, 74.0, 64, 18, 0, 0.2, 0.7, 0.85, 0);
    // Nested depth-1 small group_alpha inside the outer layer.
    float *in_push = add(&s, 81.5, 113.5, 64, 28, 14, 0, 0, 0, 0);
    in_push[6] = 1.0f; in_push[7] = 0.0f;
    float *ir = add(&s, 81.5, 113.5, 64, 28, 0, 0.1, 0.4, 0.9, 0);
    ir[4] = 6.0f;
    float *in_pop = add(&s, 81.5, 113.5, 64, 28, 15, 1, 1, 1, 0);
    in_pop[6] = 1.0f; in_pop[7] = 0.0f; in_pop[11] = 0.5f;
    float *big_pop = add(&s, 61.5, 21.5, 190, 170, 15, 1, 1, 1, 0);
    big_pop[6] = 1.0f; big_pop[7] = 0.0f; big_pop[11] = 0.7f;
    // Second: smaller blur layer on depth 0 at an odd pixel x/y (exercises tight clear, blur copy offset,
    // and frosted glass source crop against stale pixels from the larger layer above).
    float *sm_push = add(&s, 290.5, 140.5, 64, 40, 14, 0, 0, 0, 0);
    sm_push[6] = 0.0f; sm_push[7] = 3.0f;
    float *sr = add(&s, 290.5, 140.5, 64, 40, 0, 0.2, 0.7, 0.3, 0);
    sr[4] = 6.0f;
    frosted(&s, 296.5, 146.5, 48, 28, 4.0, -1);
    float *sm_pop = add(&s, 290.5, 140.5, 64, 40, 15, 1, 1, 1, 0);
    sm_pop[6] = 0.0f; sm_pop[7] = 3.0f; sm_pop[11] = 0.85f;

    int w = 0, h = 0;
    for (int plain = 0; plain <= 1; plain++) {
      uint8_t *px_tight = NULL, *px_full = NULL;
      for (int full = 0; full <= 1; full++) {
        glass_free();
        id<MTLBuffer> buf = ring_put(s.d, s.n, 1, 1, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        mb_test_enc_plain = plain;
        mb_test_blur_layer_full_window = full;
        encode_rects(cb, off_target, mpipe, buf, s.n, 0.95, 0.95, 0.95, 1.0, NULL, -1, -1, 0);
        mb_test_blur_layer_full_window = 0;
        mb_test_enc_plain = 0;
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted && !encode_degraded && !encode_missing);
        if (full) px_full = read_texture(off_target, &w, &h);
        else {
          CHECK(bl_tex[1] != nil);
          px_tight = read_texture(off_target, &w, &h);
        }
      }
      CHECK(px_tight && px_full && memcmp(px_tight, px_full, (size_t)w * (size_t)h * 4) == 0);
      free(px_tight);
      free(px_full);
    }
    free(s.d);
  }
  // 3. Single non-overlapping rect in group_alpha(0.5) must match direct alpha=0.5 placement pixel-for-pixel
  // (catches any composite UV offset bug such as a 1-px shift that would affect both tight and full-window modes).
  @autoreleasepool {
    const double W = 200.0, H = 120.0, sc = 2.0;
    mb_render_init_offscreen(W, H, sc);
    at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
    Scene s_layer = {.W = W, .H = H}, s_direct = {.W = W, .H = H};
    add(&s_layer, 0, 0, W, H, 0, 1, 1, 1, 0);
    add(&s_direct, 0, 0, W, H, 0, 1, 1, 1, 0);
    float *lp = add(&s_layer, 61.5, 25.5, 44, 24, 14, 0, 0, 0, 0);
    lp[6] = 1.0f; lp[7] = 0.0f;
    add(&s_layer, 61.5, 25.5, 44, 24, 0, 0.8, 0.2, 0.1, 0);
    float *lpop = add(&s_layer, 61.5, 25.5, 44, 24, 15, 1, 1, 1, 0);
    lpop[6] = 1.0f; lpop[7] = 0.0f; lpop[11] = 0.5f;
    float *dr = add(&s_direct, 61.5, 25.5, 44, 24, 0, 0.8, 0.2, 0.1, 0);
    dr[11] = 0.5f;

    uint8_t *px_l = NULL, *px_d = NULL;
    int w = 0, h = 0;
    for (int direct = 0; direct <= 1; direct++) {
      glass_free();
      Scene *cur = direct ? &s_direct : &s_layer;
      id<MTLBuffer> buf = ring_put(cur->d, cur->n, 1, 1, 1, 1);
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      encode_rects(cb, off_target, mpipe, buf, cur->n, 1, 1, 1, 1, NULL, -1, -1, 0);
      [cb commit];
      [cb waitUntilCompleted];
      CHECK(cb.status == MTLCommandBufferStatusCompleted && !encode_degraded && !encode_missing);
      if (direct) px_d = read_texture(off_target, &w, &h);
      else px_l = read_texture(off_target, &w, &h);
    }
    CHECK(px_l && px_d && memcmp(px_l, px_d, (size_t)w * (size_t)h * 4) == 0);
    free(px_l);
    free(px_d);
    free(s_layer.d);
    free(s_direct.d);
  }
  // 4. Frosted glass touching the edge of a passthrough group_alpha layer (no blur margin) after a larger
  // red layer populated bl_tex[0]: exercises src_blur right/bottom crop, transparent surround clear, and offset.
  @autoreleasepool {
    const double W = 400.0, H = 300.0, sc = 2.0;
    mb_render_init_offscreen(W, H, sc);
    at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
    Scene s = {.W = W, .H = H};
    add(&s, 0, 0, W, H, 0, 1, 1, 1, 0);
    // Populate bl_tex[0] with red across [20..320] x [20..240]
    add(&s, 20, 20, 300, 220, 14, 0, 0, 0, 0)[6] = 1.0f;
    add(&s, 20, 20, 300, 220, 0, 1, 0, 0, 0);
    add(&s, 20, 20, 300, 220, 15, 1, 1, 1, 0)[6] = 1.0f;
    add(&s, 0, 0, W, H, 0, 1, 1, 1, 0);
    // Smaller passthrough layer [61..161] x [61..141] with frosted glass touching both top-left and bottom-right edges
    add(&s, 61, 61, 100, 80, 14, 0, 0, 0, 0)[6] = 1.0f;
    add(&s, 61, 61, 100, 80, 0, 0, 0.6, 0, 0);
    add(&s, 71, 71, 60, 40, 0, 0, 0, 0.8, 0);
    frosted(&s, 111, 91, 50, 50, 8.0, -1);
    frosted(&s, 61, 61, 30, 30, 8.0, -2);
    // Also a glass wholly outside the layer bounds (empty intersection crop)
    frosted(&s, 260, 180, 60, 40, 8.0, -3);
    add(&s, 61, 61, 100, 80, 15, 1, 1, 1, 0)[6] = 1.0f;
    uint8_t *px_t = NULL, *px_f = NULL;
    int w = 0, h = 0;
    for (int full = 0; full <= 1; full++) {
      glass_free();
      id<MTLBuffer> buf = ring_put(s.d, s.n, 1, 1, 1, 1);
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      mb_test_blur_layer_full_window = full;
      encode_rects(cb, off_target, mpipe, buf, s.n, 1, 1, 1, 1, NULL, -1, -1, 0);
      mb_test_blur_layer_full_window = 0;
      [cb commit];
      [cb waitUntilCompleted];
      CHECK(cb.status == MTLCommandBufferStatusCompleted && !encode_degraded && !encode_missing);
      if (full) px_f = read_texture(off_target, &w, &h);
      else px_t = read_texture(off_target, &w, &h);
    }
    CHECK(px_t && px_f && memcmp(px_t, px_f, (size_t)w * (size_t)h * 4) == 0);
    free(px_t);
    free(px_f);
    free(s.d);
  }
  // 5. Edge-touching glass invariance: another glass elsewhere before it or empty padding around the layer must not change it.
  @autoreleasepool {
    const double W = 400.0, H = 300.0, sc = 2.0;
    mb_render_init_offscreen(W, H, sc);
    at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
    uint8_t *px[3] = {NULL, NULL, NULL};
    int w = 0, h = 0;
    for (int mode = 0; mode < 3; mode++) {
      double x = mode == 2 ? 21.0 : 61.0, y = mode == 2 ? 31.0 : 61.0;
      double bw = mode == 2 ? 169.0 : 100.0, bh = mode == 2 ? 169.0 : 80.0;
      Scene s = {.W = W, .H = H};
      add(&s, 0, 0, W, H, 0, 1, 1, 1, 0);
      add(&s, 200, 0, 200, 300, 0, 1, 0, 0, 0);
      if (mode == 1) frosted(&s, 260, 100, 100, 100, 8.0, -3);
      add(&s, x, y, bw, bh, 14, 0, 0, 0, 0)[6] = 1.0f;
      add(&s, 61, 61, 100, 80, 0, 0, 0.6, 0, 0);
      add(&s, 75, 61, 20, 80, 0, 0.9, 0.1, 0.1, 0);
      frosted(&s, 111, 91, 50, 50, 8.0, -1);
      frosted(&s, 61, 61, 30, 30, 8.0, -2);
      add(&s, x, y, bw, bh, 15, 1, 1, 1, 0)[6] = 1.0f;
      glass_free();
      id<MTLBuffer> buf = ring_put(s.d, s.n, 1, 1, 1, 1);
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      encode_rects(cb, off_target, mpipe, buf, s.n, 1, 1, 1, 1, NULL, -1, -1, 0);
      [cb commit];
      [cb waitUntilCompleted];
      CHECK(cb.status == MTLCommandBufferStatusCompleted && !encode_degraded && !encode_missing);
      px[mode] = read_texture(off_target, &w, &h);
      free(s.d);
    }
    for (int k = 1; k <= 2; k++) {
      int most = 0;
      for (int y = 0; y < h; y++) {
        for (int x = 0; x < 360; x++) {
          for (int c = 0; c < 4; c++) {
            int e = abs((int)px[0][((size_t)y * (size_t)w + (size_t)x) * 4 + c] -
                        (int)px[k][((size_t)y * (size_t)w + (size_t)x) * 4 + c]);
            if (e > most) most = e;
          }
        }
      }
      CHECK(most <= 1);
    }
    for (int k = 0; k < 3; k++) free(px[k]);
  }
  // 6. Fractional-pixel window dimensions (100.4x80.4 @ 1.25x, 161.7x93.4 @ 1.75x): tight vs full-window parity.
  {
    const double fw[2] = {100.4, 161.7}, fh[2] = {80.4, 93.4}, fsc[2] = {1.25, 1.75};
    for (int i = 0; i < 2; i++) @autoreleasepool {
      double W = fw[i], H = fh[i], sc = fsc[i];
      mb_render_init_offscreen(W, H, sc);
      at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
      Scene s = {.W = W, .H = H};
      add(&s, 0, 0, W, H, 0, 1, 1, 1, 0);
      double lx = i == 0 ? 62.4 : 121.4, ly = i == 0 ? 42.8 : 52.8;
      add(&s, lx, ly, 30, 30, 14, 0, 0, 0, 0)[6] = 1.0f;
      float *r1 = add(&s, lx, ly, 30, 30, 0, 0.1, 0.3, 0.9, 0); r1[4] = 9.0f;
      float *r2 = add(&s, lx + 7.8, ly + 7.8, 13.3, 11.7, 0, 1.0, 0.8, 0.0, 0); r2[4] = 3.0f;
      add(&s, lx, ly, 30, 30, 15, 1, 1, 1, 0)[6] = 1.0f;
      uint8_t *px_t = NULL, *px_f = NULL;
      int w = 0, h = 0;
      for (int full = 0; full <= 1; full++) {
        glass_free();
        id<MTLBuffer> buf = ring_put(s.d, s.n, 1, 1, 1, 1);
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        mb_test_blur_layer_full_window = full;
        encode_rects(cb, off_target, mpipe, buf, s.n, 1, 1, 1, 1, NULL, -1, -1, 0);
        mb_test_blur_layer_full_window = 0;
        [cb commit];
        [cb waitUntilCompleted];
        CHECK(cb.status == MTLCommandBufferStatusCompleted && !encode_degraded && !encode_missing);
        if (full) px_f = read_texture(off_target, &w, &h);
        else px_t = read_texture(off_target, &w, &h);
      }
      int most = 0;
      for (size_t k = 0; k < (size_t)w * (size_t)h * 4; k++) {
        int e = abs((int)px_t[k] - (int)px_f[k]);
        if (e > most) most = e;
      }
      CHECK(most <= 1);
      free(px_t);
      free(px_f);
      free(s.d);
    }
  }
  // 7. Nested parent target checks: 3-deep layers, glass after nested layer, and active layer inside offscreen outer layer.
  @autoreleasepool {
    const double W = 400.0, H = 300.0, sc = 2.0;
    mb_render_init_offscreen(W, H, sc);
    at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
    // (a) 3-deep nested layers: verify each depth's before/after draws land in the exact enclosing layer.
    {
      Scene s = {.W = W, .H = H};
      add(&s, 0, 0, W, H, 0, 1, 1, 1, 0);
      add(&s, 20, 20, 300, 200, 14, 0, 0, 0, 0)[6] = 1.0f;
      add(&s, 20, 20, 300, 200, 0, 0, 0, 1, 0);
      add(&s, 40, 40, 200, 150, 14, 0, 0, 0, 0)[6] = 1.0f;
      add(&s, 40, 40, 200, 150, 0, 0, 1, 0, 0);
      add(&s, 60, 60, 80, 60, 14, 0, 0, 0, 0)[6] = 1.0f;
      add(&s, 60, 60, 80, 60, 0, 1, 0, 0, 0);
      add(&s, 60, 60, 80, 60, 15, 1, 1, 1, 0)[6] = 1.0f;
      add(&s, 160, 60, 40, 40, 0, 1, 1, 0, 0);
      add(&s, 40, 40, 200, 150, 15, 1, 1, 1, 0)[6] = 1.0f;
      add(&s, 260, 60, 40, 40, 0, 0, 0, 0, 0);
      add(&s, 20, 20, 300, 200, 15, 1, 1, 1, 0)[6] = 1.0f;
      glass_free();
      id<MTLBuffer> buf = ring_put(s.d, s.n, 1, 1, 1, 1);
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      encode_rects(cb, off_target, mpipe, buf, s.n, 1, 1, 1, 1, NULL, -1, -1, 0);
      [cb commit];
      [cb waitUntilCompleted];
      CHECK(cb.status == MTLCommandBufferStatusCompleted && !encode_degraded && !encode_missing);
      int w = 0, h = 0;
      uint8_t *px = read_texture(off_target, &w, &h);
      const int pts[6][5] = {
        {10, 10, 255, 255, 255}, {30, 30, 0, 0, 255}, {50, 50, 0, 255, 0},
        {100, 90, 255, 0, 0}, {180, 80, 255, 255, 0}, {280, 80, 0, 0, 0},
      };
      for (int i = 0; i < 6; i++) {
        const uint8_t *p = px + ((size_t)(pts[i][1] * 2) * (size_t)w + (size_t)(pts[i][0] * 2)) * 4;
        CHECK(abs((int)p[2] - pts[i][2]) <= 2 && abs((int)p[1] - pts[i][3]) <= 2 && abs((int)p[0] - pts[i][4]) <= 2);
      }
      free(px);
      free(s.d);
    }
    // (b) Frosted glass after a nested layer must sample the enclosing red layer, not the white window.
    {
      Scene s = {.W = W, .H = H};
      add(&s, 0, 0, W, H, 0, 1, 1, 1, 0);
      add(&s, 20, 20, 300, 200, 14, 0, 0, 0, 0)[6] = 1.0f;
      add(&s, 20, 20, 300, 200, 0, 1, 0, 0, 0);
      add(&s, 40, 40, 50, 30, 14, 0, 0, 0, 0)[6] = 1.0f;
      add(&s, 40, 40, 50, 30, 0, 0, 0, 1, 0);
      add(&s, 40, 40, 50, 30, 15, 1, 1, 1, 0)[6] = 1.0f;
      frosted(&s, 150, 90, 80, 60, 6.0, -1);
      s.d[(size_t)(s.n - 1) * MB_INST + 11] = 0.0f;
      add(&s, 20, 20, 300, 200, 15, 1, 1, 1, 0)[6] = 1.0f;
      glass_free();
      id<MTLBuffer> buf = ring_put(s.d, s.n, 1, 1, 1, 1);
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      encode_rects(cb, off_target, mpipe, buf, s.n, 1, 1, 1, 1, NULL, -1, -1, 0);
      [cb commit];
      [cb waitUntilCompleted];
      CHECK(cb.status == MTLCommandBufferStatusCompleted && !encode_degraded && !encode_missing);
      int w = 0, h = 0;
      uint8_t *px = read_texture(off_target, &w, &h);
      const uint8_t *p = px + ((size_t)(120 * 2) * (size_t)w + (size_t)(190 * 2)) * 4;
      CHECK(p[2] >= 253 && p[1] <= 2 && p[0] <= 2);
      free(px);
      free(s.d);
    }
    // (c) Active layer nested inside an offscreen (inactive) outer layer must composite onto the window.
    {
      Scene s = {.W = W, .H = H};
      add(&s, 0, 0, W, H, 0, 1, 1, 1, 0);
      add(&s, -200, -200, 100, 100, 14, 0, 0, 0, 0)[6] = 1.0f;
      add(&s, -200, -200, 100, 100, 0, 1, 0, 0, 0);
      add(&s, 100, 100, 80, 60, 14, 0, 0, 0, 0)[6] = 1.0f;
      add(&s, 100, 100, 80, 60, 0, 0, 1, 0, 0);
      add(&s, 100, 100, 80, 60, 15, 1, 1, 1, 0)[6] = 1.0f;
      add(&s, 220, 100, 40, 40, 0, 0, 0, 1, 0);
      add(&s, -200, -200, 100, 100, 15, 1, 1, 1, 0)[6] = 1.0f;
      glass_free();
      id<MTLBuffer> buf = ring_put(s.d, s.n, 1, 1, 1, 1);
      id<MTLCommandBuffer> cb = [queue commandBuffer];
      encode_rects(cb, off_target, mpipe, buf, s.n, 1, 1, 1, 1, NULL, -1, -1, 0);
      [cb commit];
      [cb waitUntilCompleted];
      CHECK(cb.status == MTLCommandBufferStatusCompleted && !encode_degraded && !encode_missing);
      int w = 0, h = 0;
      uint8_t *px = read_texture(off_target, &w, &h);
      const uint8_t *p1 = px + ((size_t)(130 * 2) * (size_t)w + (size_t)(140 * 2)) * 4;
      const uint8_t *p2 = px + ((size_t)(120 * 2) * (size_t)w + (size_t)(240 * 2)) * 4;
      CHECK(p1[2] <= 2 && p1[1] >= 253 && p1[0] <= 2);
      CHECK(p2[2] <= 2 && p2[1] <= 2 && p2[0] >= 253);
      free(px);
      free(s.d);
    }
  }
  if (failed == f0) printf("apple_render_batch_test: tight_blur_layer_offscreen ok\n");
}

static void test_partial_encode_rects_cull_and_parity(void) {
  int f0 = failed;
  const double W = 390.0, H = 844.0, sc = 3.0;
  glass_free();
  mb_render_adaptive_reset();
  mb_render_init_offscreen(W, H, sc);
  ad_rb_force_off = 1;
  int tw = (int)off_target.width, th = (int)off_target.height;
  at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
  ensure_canvas(rw, tw, th);
  id<MTLTexture> cv = rw->cv;

  Scene s = {.W = W, .H = H};
  // Frame 0: prime canvas whole
  build_partial_scene(&s, 0, 0);
  {
    id<MTLBuffer> buf = ring_put(s.d, s.n, 0.96, 0.96, 0.97, 1.0f);
    MBDirty d = {0}; d.told = 1; d.whole = 1; d.glass_closure = 1;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    draw_parts(cb, cv, buf, s.n, 0.96, 0.96, 0.97, 1.0, 0, &d, 1.0 / 120.0, 1);
    [cb commit];
    [cb waitUntilCompleted];
  }

  // (a) 4 disjoint dirty rects, off-rect glass & off-rect kind==8 lens: 1 render pass, 0 blurs, heavy instance cull, 0-byte diff
  build_partial_scene(&s, 1, 0);
  {
    id<MTLBuffer> buf = ring_put(s.d, s.n, 0.96, 0.96, 0.97, 1.0f);
    MBDirty d = {0}; d.told = 1; d.glass_closure = 1;
    dirty_add(&d, 26.0, H - 100.0, 16.0, 26.0);
    dirty_add(&d, W - 48.0, 116.0, 20.0, 20.0);
    dirty_add(&d, 18.0, H * 0.45 - 4.0, 24.0, 18.0);
    dirty_add(&d, 214.0, H * 0.65 - 4.0, 24.0, 20.0);

    watch_cv = cv;
    watch_load_actions = 1;
    long enc0 = n_enc, cv0 = n_enc_cv, inst0 = n_inst, bl0 = blurs_made;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    int parts_drawn = draw_parts(cb, cv, buf, s.n, 0.96, 0.96, 0.97, 1.0, 1, &d, 1.0 / 120.0, 2);
    [cb commit];
    [cb waitUntilCompleted];
    long enc_d = n_enc - enc0, cv_d = n_enc_cv - cv0, inst_d = n_inst - inst0, bl_d = blurs_made - bl0;
    watch_load_actions = 0;
    watch_cv = nil;

    CHECK(parts_drawn == 4);
    CHECK(cv_d == 1);
    CHECK(enc_d == 1);
    CHECK(bl_d == 0);
    // Without culling, 4 parts * ~180 inst = ~720+ instances; with culling, well under 150.
    CHECK(inst_d < s.n);
    int pw = 0, ph = 0, ww = 0, wh = 0;
    uint8_t *p_px = read_texture(cv, &pw, &ph);
    MBDirty dw = {0}; dw.told = 1; dw.whole = 1; dw.glass_closure = 1;
    id<MTLCommandBuffer> cbw = [queue commandBuffer];
    draw_parts(cbw, off_target, buf, s.n, 0.96, 0.96, 0.97, 1.0, 0, &dw, 1.0 / 120.0, 3);
    [cbw commit];
    [cbw waitUntilCompleted];
    uint8_t *w_px = read_texture(off_target, &ww, &wh);
    CHECK(pw == ww && ph == wh && memcmp(p_px, w_px, (size_t)pw * ph * 4) == 0);
    printf("apple_render_batch_test: partial 4-rect+off-lens: parts=%d enc=%ld cv_enc=%ld blurs=%ld inst=%ld/%d diff=0\n",
           parts_drawn, enc_d, cv_d, bl_d, inst_d, s.n * 4);
    free(p_px);
    free(w_px);
  }

  // (b) 2 disjoint dirty rects intersecting two DIFFERENT glass groups (-1 and -2): verifies pre_hits per-ri
  //     filtering, ad_cur_mask reset between ri==0 and ri==1, single encoder when cache hits, and 0-byte parity.
  {
    MBRenderWin *saved_window = at_win;
    at_win = rw;
    Scene sg = {.W = W, .H = H};
    add(&sg, 0, 0, W, H, 0, 0.96, 0.96, 0.97, 0);
    add(&sg, 0, 0, W * 0.5, 68.0, 0, 0.04, 0.04, 0.05, 0);     // dark under glass -1
    add(&sg, W * 0.5, 0, W * 0.5, 68.0, 0, 0.95, 0.95, 0.96, 0); // light under glass -2
    // Subtle icon drawn over glass -1 and glass -2
    liquid(&sg, 12.0, 12.0, 80.0, 44.0, 2.0, 0.404, -1);
    float *ic1 = add(&sg, 36.0, 26.0, 16.0, 16.0, 10, 0.5, 0.5, 0.5, 0);
    ic1[4] = 3.0f; ic1[12] = 0.0f; ic1[13] = 0.5f; ic1[14] = 1.0f; ic1[15] = 0.5f;
    ic1[21] = 52.0f; ic1[22] = 34.0f; ic1[23] = 80.0f;
    liquid(&sg, W - 102.0, 12.0, 90.0, 44.0, 2.0, 0.404, -2);
    float *ic2 = add(&sg, W - 66.0, 26.0, 16.0, 16.0, 10, 0.5, 0.5, 0.5, 0);
    ic2[4] = 3.0f; ic2[12] = 0.0f; ic2[13] = 0.5f; ic2[14] = 1.0f; ic2[15] = 0.5f;
    ic2[21] = (float)(W - 57.0); ic2[22] = 34.0f; ic2[23] = 90.0f;

    // Warm glass slots + adaptive state on whole frame
    id<MTLBuffer> buf0 = ring_put(sg.d, sg.n, 0.96, 0.96, 0.97, 1.0f);
    MBDirty dw = {0}; dw.told = 1; dw.whole = 1; dw.glass_closure = 1;
    id<MTLCommandBuffer> cb0 = [queue commandBuffer];
    draw_parts(cb0, cv, buf0, sg.n, 0.96, 0.96, 0.97, 1.0, 0, &dw, 1.0 / 120.0, 10);
    [cb0 commit];
    [cb0 waitUntilCompleted];

    // Now mutate icons inside both glasses and redraw with 2 disjoint dirty rects (each hitting one glass group)
    ic1[8] = 0.7f; ic2[8] = 0.3f;
    id<MTLBuffer> buf1 = ring_put(sg.d, sg.n, 0.96, 0.96, 0.97, 1.0f);
    MBDirty dp = {0}; dp.told = 1;
    dirty_add(&dp, 32.0, 22.0, 24.0, 24.0);
    dirty_add(&dp, W - 70.0, 22.0, 24.0, 24.0);

    watch_cv = cv;
    watch_load_actions = 1;
    long cv0 = n_enc_cv, bl0 = blurs_made;
    id<MTLCommandBuffer> cbp = [queue commandBuffer];
    int pn = draw_parts(cbp, cv, buf1, sg.n, 0.96, 0.96, 0.97, 1.0, 1, &dp, 1.0 / 120.0, 11);
    [cbp commit];
    [cbp waitUntilCompleted];
    long cv_d = n_enc_cv - cv0, bl_d = blurs_made - bl0;
    watch_load_actions = 0;
    watch_cv = nil;

    CHECK(pn == 2);
    CHECK(cv_d == 1);
    CHECK(bl_d == 0);
    int pw = 0, ph = 0, ww = 0, wh = 0;
    uint8_t *p_px = read_texture(cv, &pw, &ph);
    // Reset adaptive state identically? Same ad_serial=11 already stepped adaptive; draw whole with dt=-1? No,
    // use same ad_serial=11 so adaptive slots already updated on serial 11 are reused identically!
    id<MTLCommandBuffer> cbw = [queue commandBuffer];
    draw_parts(cbw, off_target, buf1, sg.n, 0.96, 0.96, 0.97, 1.0, 0, &dw, 1.0 / 120.0, 11);
    [cbw commit];
    [cbw waitUntilCompleted];
    uint8_t *w_px = read_texture(off_target, &ww, &wh);
    CHECK(pw == ww && ph == wh && memcmp(p_px, w_px, (size_t)pw * ph * 4) == 0);
    free(p_px);
    free(w_px);
    free(sg.d);
    at_win = saved_window;
  }

  // (c) Off-rect missing image (both in a culled non-glass run and inside a culled kind==8 lens) MUST still set pictures_missing!
  for (int mk = 1; mk <= 2; mk++) {
    build_partial_scene(&s, 1, mk);
    id<MTLBuffer> buf = ring_put(s.d, s.n, 0.96, 0.96, 0.97, 1.0f);
    MBDirty d = {0}; d.told = 1; d.glass_closure = 1;
    dirty_add(&d, 26.0, H - 100.0, 16.0, 26.0);
    pictures_missing = 0;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    int pn = draw_parts(cb, cv, buf, s.n, 0.96, 0.96, 0.97, 1.0, 1, &d, 1.0 / 120.0, (uint64_t)(20 + mk));
    [cb commit];
    [cb waitUntilCompleted];
    CHECK(pn == 1);
    CHECK(pictures_missing == 1);
  }
  // (d) Off-rect kind==8 lens followed by in-rect adaptive ink (both b[23] > 0 and bare b[23] < 0) after glass -1:
  //     lens MUST NOT be culled because a drawn lens binds its own ltex/zeroed gu.ad_meta; partial == whole byte-for-byte.
  for (int bare = 0; bare <= 1; bare++) {
    Scene sl = {.W = W, .H = H};
    add(&sl, 0, 0, W, H, 0, 0.96, 0.96, 0.97, 0);
    liquid(&sl, 12.0, 12.0, 120.0, 44.0, 2.0, 0.404, -1);
    // Off-rect foreground lens at bottom-right (away from the top-left dirty rect)
    float *hl = add(&sl, W - 130.0, H - 140.0, 110.0, 48.0, 8, 1, 1, 1, 0);
    hl[4] = 20.0f; hl[7] = 2.0f; hl[11] = 1.0f; hl[12] = 2.0f; hl[14] = 4.0f;
    add(&sl, W - 120.0, H - 132.0, 40.0, 32.0, 0, 0.08, 0.12, 0.18, 0);
    add(&sl, W - 72.0, H - 132.0, 40.0, 32.0, 0, 0.12, 0.18, 0.24, 0);
    // Adaptive icon (kind 10, b[23] > 0 or bare b[23] < 0) inside glass -1's region, drawn AFTER the off-rect lens
    float *ic = add(&sl, 40.0, 24.0, 20.0, 20.0, 10, 0.55, 0.55, 0.55, 0);
    ic[4] = 4.0f; ic[12] = 0.0f; ic[13] = 0.5f; ic[14] = 1.0f; ic[15] = 0.5f;
    ic[21] = 72.0f; ic[22] = 34.0f; ic[23] = bare ? -30.0f : 120.0f;

    id<MTLBuffer> buf0 = ring_put(sl.d, sl.n, 0.96, 0.96, 0.97, 1.0f);
    MBDirty dw = {0}; dw.told = 1; dw.whole = 1; dw.glass_closure = 1;
    id<MTLCommandBuffer> cb0 = [queue commandBuffer];
    draw_parts(cb0, cv, buf0, sl.n, 0.96, 0.96, 0.97, 1.0, 0, &dw, 1.0 / 120.0, (uint64_t)(30 + bare * 2));
    [cb0 commit];
    [cb0 waitUntilCompleted];

    ic[8] = 0.62f; ic[9] = 0.62f; ic[10] = 0.62f;
    id<MTLBuffer> buf1 = ring_put(sl.d, sl.n, 0.96, 0.96, 0.97, 1.0f);
    MBDirty dp = {0}; dp.told = 1;
    dirty_add(&dp, 36.0, 20.0, 28.0, 28.0);
    id<MTLCommandBuffer> cbp = [queue commandBuffer];
    draw_parts(cbp, cv, buf1, sl.n, 0.96, 0.96, 0.97, 1.0, 1, &dp, 1.0 / 120.0, (uint64_t)(31 + bare * 2));
    [cbp commit];
    [cbp waitUntilCompleted];
    int pw = 0, ph = 0, ww = 0, wh = 0;
    uint8_t *p_px = read_texture(cv, &pw, &ph);

    id<MTLCommandBuffer> cbw = [queue commandBuffer];
    draw_parts(cbw, off_target, buf1, sl.n, 0.96, 0.96, 0.97, 1.0, 0, &dw, 1.0 / 120.0, (uint64_t)(31 + bare * 2));
    [cbw commit];
    [cbw waitUntilCompleted];
    uint8_t *w_px = read_texture(off_target, &ww, &wh);
    CHECK(pw == ww && ph == wh && memcmp(p_px, w_px, (size_t)pw * ph * 4) == 0);
    free(p_px);
    free(w_px);
    free(sl.d);
  }

  // (e) Unclosed inactive kind==14 (zero size, cur_target stays target): bdepth/bover MUST reset at ri==1 so culling
  //     remains active on subsequent dirty rects and pixel output matches whole-frame redraw.
  {
    Scene su = {.W = W, .H = H};
    add(&su, 0, 0, W, H, 0, 0.96, 0.96, 0.97, 0);
    for (int i = 0; i < 60; i++) add(&su, 10.0, 100.0 + i * 10.0, 80.0, 6.0, 0, 0.2, 0.4, 0.8, 0);
    // Unclosed inactive blur layer (sigma == 0, passthrough == 0 -> L.active == 0, cur_target stays target, bdepth++)
    float *bl = add(&su, 0, 0, 0, 0, 14, 0, 0, 0, 0);
    bl[6] = 0.0f; bl[7] = 0.0f;
    add(&su, 20.0, 20.0, 14.0, 14.0, 0, 0.9, 0.2, 0.2, 0);
    add(&su, W - 40.0, H - 40.0, 14.0, 14.0, 0, 0.2, 0.8, 0.3, 0);

    id<MTLBuffer> buf = ring_put(su.d, su.n, 0.96, 0.96, 0.97, 1.0f);
    MBDirty dw = {0}; dw.told = 1; dw.whole = 1; dw.glass_closure = 1;
    id<MTLCommandBuffer> cb0 = [queue commandBuffer];
    draw_parts(cb0, cv, buf, su.n, 0.96, 0.96, 0.97, 1.0, 0, &dw, 1.0 / 120.0, 40);
    [cb0 commit];
    [cb0 waitUntilCompleted];

    MBDirty dp = {0}; dp.told = 1; dp.glass_closure = 1;
    dirty_add(&dp, 18.0, 18.0, 18.0, 18.0);
    dirty_add(&dp, W - 42.0, H - 42.0, 18.0, 18.0);
    long inst0 = n_inst;
    id<MTLCommandBuffer> cbp = [queue commandBuffer];
    int pn = draw_parts(cbp, cv, buf, su.n, 0.96, 0.96, 0.97, 1.0, 1, &dp, 1.0 / 120.0, 41);
    [cbp commit];
    [cbp waitUntilCompleted];
    long inst_d = n_inst - inst0;
    CHECK(pn == 2);
    // Without bdepth reset at ri==1, all 60 off-rect bars would be drawn on ri==1 (inst_d >= 64).
    CHECK(inst_d < 20);
    int pw = 0, ph = 0, ww = 0, wh = 0;
    uint8_t *p_px = read_texture(cv, &pw, &ph);
    id<MTLCommandBuffer> cbw = [queue commandBuffer];
    draw_parts(cbw, off_target, buf, su.n, 0.96, 0.96, 0.97, 1.0, 0, &dw, 1.0 / 120.0, 41);
    [cbw commit];
    [cbw waitUntilCompleted];
    uint8_t *w_px = read_texture(off_target, &ww, &wh);
    CHECK(pw == ww && ph == wh && memcmp(p_px, w_px, (size_t)pw * ph * 4) == 0);
    free(p_px);
    free(w_px);
    free(su.d);
  }
  pictures_missing = 0;
  ad_rb_force_off = -1;
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: partial_encode_rects_cull_and_parity ok\n");
}

// 11. `copy_rect_render` loadAction discipline: scratch `lv[0]` copies in `blur_into` and `ad_rb_tex` row 0 use
// `MTLLoadActionDontCare` even when copying a smaller sub-rect (`m->h < lv[0].height`), while `ad_rb_finish` row 1
// preserves row 0 with `MTLLoadActionLoad`.
// 35 rows of a list (row, words, badge, words, divider): rects (kind 0) between glyph runs (kind 1), ~176 runs.
static void enc_rows(Scene *s) {
  s->n = 0;
  add(s, 0, 0, s->W, s->H, 0, 0.93, 0.94, 0.95, 0);
  for (int i = 0; i < 35; i++) {
    double y = 12 + i * 22;
    float *row = add(s, 8, y, s->W - 16, 20, 0, 0.99, 0.99, 1.0, 0);
    row[4] = 6;
    for (int j = 0; j < 8; j++) add(s, 18 + j * 9, y + 4, 7, 12, 1, 0.1, 0.1, 0.12, 0);
    float *badge = add(s, s->W - 70, y + 3, 30, 14, 0, 0.2, 0.5, 0.95, 0);
    badge[4] = 7;
    for (int j = 0; j < 3; j++) add(s, s->W - 66 + j * 8, y + 4, 6, 12, 1, 1, 1, 1, 0);
    add(s, 18, y + 20.5, s->W - 36, 0.5, 0, 0.8, 0.8, 0.82, 0);
  }
}

static float *enc_image(Scene *s, double x, double y, double w, double h, double tid) {
  float *d = add(s, x, y, w, h, 4, 1, 1, 1, tid);
  d[14] = 1; d[15] = 1;
  return d;
}

// The runs of a frame of no glass, lens or blur layer, as encode_rects makes them: all of them, and those of a kind
// drawn in strips (0, 2) or of no kind of their own.
static void enc_runs(const Scene *s, int *all, int *banded) {
  *all = *banded = 0;
  for (int i = 0; i < s->n;) {
    const float *b = s->d + (size_t)i * MB_INST;
    int kind = (int)(b[5] + 0.5f), tid = (int)b[20], simple = kind == 0 && tid == 0 && is_simple_rect(s->d, i);
    int own = has_own_pipe(kind), j = i + 1;
    while (j < s->n) {
      const float *e = s->d + (size_t)j * MB_INST;
      int k = (int)(e[5] + 0.5f);
      if ((int)e[20] != tid || (own ? k != kind : has_own_pipe(k))) break;
      if (kind == 0 && tid == 0 && is_simple_rect(s->d, j) != simple) break;
      j++;
    }
    (*all)++;
    if (kind != 9 && (!own || kind == 0 || kind == 2)) (*banded)++;
    i = j;
  }
}

typedef struct {
  long pipe, tex1, banded, scans, enc;
} EncCounts;

// One frame drawn by draw_parts into `target` (as it holds it: kept), its pixels read back (the caller frees them).
static uint8_t *enc_frame(const Scene *s, id<MTLTexture> target, int kept, const MBDirty *d, int plain, EncCounts *c) {
  mb_test_enc_plain = plain;
  mb_test_enc_counts_reset();
  long enc0 = n_enc;
  id<MTLBuffer> buf = ring_put(s->d, s->n, 0.96, 0.96, 0.97, 1.0f);
  id<MTLCommandBuffer> cb = [queue commandBuffer];
  draw_parts(cb, target, buf, s->n, 0.96, 0.96, 0.97, 1.0, kept, d, -1, 0);
  [cb commit];
  [cb waitUntilCompleted];
  if (cb.status != MTLCommandBufferStatusCompleted) {
    fprintf(stderr, "apple_render_batch_test: enc_frame command buffer failed: status=%ld error=%s\n",
            (long)cb.status, cb.error ? cb.error.description.UTF8String : "(null)");
  }
  CHECK(cb.status == MTLCommandBufferStatusCompleted);
  if (c) {
    c->pipe = atomic_load(&mb_test_enc_pipe_sets);
    c->tex1 = atomic_load(&mb_test_enc_tex1_sets);
    c->banded = atomic_load(&mb_test_draw_banded_calls);
    c->scans = atomic_load(&mb_test_glass_damage_scans);
    c->enc = n_enc - enc0;
  }
  mb_test_enc_plain = 0;
  int w = 0, h = 0;
  return read_texture(target, &w, &h);
}

// The frame drawn whole, then again in the parts `part` says (the canvas kept), with the encoder's state kept and as
// it was before (plain): the same bytes both ways, and the same as the frame drawn whole.
static int enc_parity(const Scene *before, const Scene *s, const MBDirty *part, EncCounts *kept_c, EncCounts *plain_c,
                      int tw, int th) {
  size_t bytes = (size_t)tw * th * 4;
  MBDirty whole = {.told = 1, .whole = 1};
  uint8_t *px[2];
  for (int plain = 0; plain <= 1; plain++) {
    free(enc_frame(before, rw->cv, 0, &whole, plain, NULL));
    MBDirty d = *part;
    px[plain] = enc_frame(s, rw->cv, 1, &d, plain, plain ? plain_c : kept_c);
  }
  uint8_t *ref = enc_frame(s, off_target, 0, &whole, 1, NULL);
  int same = memcmp(px[0], px[1], bytes) == 0 && memcmp(px[0], ref, bytes) == 0;
  free(px[0]);
  free(px[1]);
  free(ref);
  return same;
}

// 41. The encoder's pipeline and image slot set only when they change (MBEncState), runs of a kind never drawn in
// strips not looked over for them, a part of a frame of no glass bound again only where something changed since, and
// such a frame's damage cut to the target without a pass over it: the same bytes as each made as before.
static void test_enc_state_tracking(void) {
  int f0 = failed;
  const double W = 390.0, H = 844.0, sc = 2.0;
  glass_free();
  mb_render_adaptive_reset();
  mb_render_init_offscreen(W, H, sc);
  // (every kind's own pipeline asked for and made, as a frame drawing each would leave them: one not asked for yet
  // drawn by the pipeline for any kind meanwhile, as the frames before it are; kinds of none of their own never made)
  for (int k = 0; k < MB_KINDS; k++) {
    int st = atomic_load(&kpipe_state[k]);
    id<MTLRenderPipelineState> kp = kind_pipe(mpipe, k);
    if (!has_own_pipe(k)) CHECK(kp == mpipe && atomic_load(&kpipe_state[k]) == 0);
    else if (st == 0) CHECK(kp == mpipe && atomic_load(&kpipe_state[k]) >= 1);
  }
  dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
  for (int k = 0; k < MB_KINDS; k++)
    if (has_own_pipe(k))
      CHECK(atomic_load(&kpipe_state[k]) == 2 && kpipe[k] != nil && kind_pipe(mpipe, k) == kpipe[k] &&
            kind_pipe(fpipe, k) == fpipe);
  ad_rb_force_off = 1;
  int tw = (int)off_target.width, th = (int)off_target.height;
  at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
  ensure_canvas(rw, tw, th);
  size_t bytes = (size_t)tw * th * 4;
  int saved_no_glass = at_frame_no_glass, saved_no_veil = at_frame_no_veil;
  MBDirty whole = {.told = 1, .whole = 1};

  // (a) the list, whole: no image slot set past the pass's own, only rect runs looked over for strips, the same bytes
  Scene s = {.W = W, .H = H};
  enc_rows(&s);
  int runs = 0, banded_runs = 0;
  enc_runs(&s, &runs, &banded_runs);
  at_frame_no_glass = 1; at_frame_no_veil = 1;
  EncCounts kc, pc;
  uint8_t *kp = enc_frame(&s, off_target, 0, &whole, 0, &kc);
  uint8_t *pp = enc_frame(&s, off_target, 0, &whole, 1, &pc);
  CHECK(runs >= 170);
  CHECK(kc.tex1 == 0 && pc.tex1 == runs);
  // (the rects and words one run on rpipe_ui: looked over for strips once, not once a rect run)
  CHECK(banded_runs == 1 + 35 * 3 && pc.banded == runs);
  CHECK(kc.banded >= 1 && kc.banded < banded_runs);
  CHECK(kc.pipe < pc.pipe && kc.pipe <= 10);  // (rpipe_ui and the strips' flat one, not rect, glyph, rect in turn)
  CHECK(memcmp(kp, pp, bytes) == 0);
  printf("apple_render_batch_test: enc list: runs=%d tex1 %ld/%ld pipe %ld/%ld banded %ld/%ld (kept/plain) diff=0\n",
         runs, kc.tex1, pc.tex1, kc.pipe, pc.pipe, kc.banded, pc.banded);
  free(kp);
  free(pp);

  // (b) images in and out of the slot: a pipeline set once for runs of the same, the slot back to the clear stand-in
  // after an image (the tid 0 picture draws nothing over the page, never the picture before it)
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                width:4
                                                                               height:4
                                                                            mipmapped:NO];
  td.usage = MTLTextureUsageShaderRead;
  id<MTLTexture> red = [dev newTextureWithDescriptor:td], green = [dev newTextureWithDescriptor:td];
  uint32_t rpx[16], gpx[16];
  for (int i = 0; i < 16; i++) { rpx[i] = 0xff0000ffu; gpx[i] = 0xff00ff00u; }
  [red replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:rpx bytesPerRow:16];
  [green replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:gpx bytesPerRow:16];
  __attribute__((objc_precise_lifetime)) MBFrame *snapshot = [MBFrame new];
  CHECK(tex_append(&snapshot->texs, 1, red));
  CHECK(tex_append(&snapshot->texs, 2, green));
  at_texs = &snapshot->texs;
  Scene m = {.W = W, .H = H};
  add(&m, 0, 0, W, H, 0, 0.96, 0.96, 0.97, 0);  // (the clear colour, the page: left out, a redundant clear)
  for (int j = 0; j < 3; j++) add(&m, 20 + j * 9, 20, 7, 12, 1, 0.1, 0.1, 0.1, 0);
  enc_image(&m, 20, 40, 40, 40, 1);
  enc_image(&m, 70, 40, 40, 40, 1);
  enc_image(&m, 120, 40, 40, 40, 2);
  enc_image(&m, 170, 40, 40, 40, 0);
  for (int j = 0; j < 2; j++) add(&m, 20 + j * 9, 100, 7, 12, 1, 0.1, 0.1, 0.1, 0);
  kp = enc_frame(&m, off_target, 0, &whole, 0, &kc);
  pp = enc_frame(&m, off_target, 0, &whole, 1, &pc);
  CHECK(kc.pipe == 3 && kc.tex1 == 3 && kc.banded == 0);
  CHECK(pc.pipe == 5 && pc.tex1 == 5 && pc.banded == 5);
  CHECK(memcmp(kp, pp, bytes) == 0);
  {
    const uint8_t *at = kp + ((size_t)(60 * sc) * tw + (size_t)(190 * sc)) * 4;  // (the tid 0 picture's middle)
    const uint8_t *page_px = kp + ((size_t)(60 * sc) * tw + (size_t)(300 * sc)) * 4;
    const uint8_t *img2 = kp + ((size_t)(60 * sc) * tw + (size_t)(140 * sc)) * 4;
    CHECK(memcmp(at, page_px, 4) == 0);
    CHECK(img2[1] > 200 && img2[0] < 40 && img2[2] < 40);  // (BGRA: green)
  }
  printf("apple_render_batch_test: enc images: pipe %ld/%ld tex1 %ld/%ld banded %ld/%ld (kept/plain) diff=0\n",
         kc.pipe, pc.pipe, kc.tex1, pc.tex1, kc.banded, pc.banded);
  free(kp);
  free(pp);

  // (c) the list with pictures, a hole, a blur layer, a lens and kinds of their own (3, 7, 10, 11) in it, drawn in
  // three parts (one past the target's edge, one wholly off it, one empty): the same bytes kept and plain and whole,
  // the damage never planned over the frame, one encoder before the lens and the blur layer are reached
  Scene b = {.W = W, .H = H}, b0 = {.W = W, .H = H};
  for (int tick = 0; tick <= 1; tick++) {
    Scene *t = tick ? &b : &b0;
    enc_rows(t);
    enc_image(t, 300, 14, 16, 16, 1);
    for (int j = 0; j < 3; j++) add(t, 320 + j * 8, 16, 6, 12, 1, 0.1, 0.1, 0.1, 0);
    enc_image(t, 300, 36, 16, 16, 0);
    add(t, 20, 790, 60, 30, 9, 0, 0, 0, 0)[4] = 6;
    add(t, 100, 790, 20, 12, 3, 1, 1, 1, 0);
    add(t, 130, 790, 20, 12, 7, 0.2, 0.2, 0.2, 0);
    add(t, 160, 790, 20, 12, 10, 0.2, 0.2, 0.2, 0);
    add(t, 190, 790, 20, 12, 11, 0.2, 0.2, 0.2, 0);
    float *bl = add(t, 220, 780, 80, 40, 14, 0, 0, 0, 0);
    bl[7] = 3;
    add(t, 230, 790, 30, 14, 0, 0.9, 0.2, 0.2, 0)[4] = 4;
    enc_image(t, 265, 790, 14, 14, 2);
    add(t, 0, 0, 0, 0, 15, 0, 0, 0, 0);
    float *lens = add(t, 300, 780, 70, 40, 8, 1, 1, 1, 0);
    lens[4] = 20; lens[7] = 1; lens[11] = 1; lens[12] = 2; lens[14] = 3;
    enc_image(t, 306, 786, 20, 20, 1);
    add(t, 330, 790, 30, 12, 0, 0.2, 0.4, 0.8, 0)[4] = 4;
    // what changes: a badge in row 3, a word in row 20, the lens' word
    float *badge = t->d + (size_t)(1 + 3 * 14 + 9) * MB_INST;
    badge[8] = tick ? 0.95f : 0.2f;
    float *word = t->d + (size_t)(1 + 20 * 14 + 3) * MB_INST;
    word[8] = tick ? 0.9f : 0.1f;
    t->d[(size_t)(t->n - 1) * MB_INST + 9] = tick ? 0.9f : 0.4f;
  }
  MBDirty part = {.told = 1, .n = 5};
  double rects[5][4] = {{W - 70, 12 + 3 * 22 + 3, 30, 14},
                        {18 + 3 * 9 - 2, 12 + 20 * 22 + 2, 12, 16},
                        {300, 770, 200, 60},
                        {-30, -30, 10, 10},
                        {40, 40, 0, 10}};
  memcpy(part.r, rects, sizeof rects);
  CHECK(enc_parity(&b0, &b, &part, &kc, &pc, tw, th));
  CHECK(kc.scans == 0 && pc.scans == 1);
  CHECK(kc.tex1 < pc.tex1 && kc.banded < pc.banded && kc.pipe < pc.pipe);
  printf("apple_render_batch_test: enc mixed 3 parts: scans %ld/%ld tex1 %ld/%ld pipe %ld/%ld banded %ld/%ld enc %ld/%ld "
         "(kept/plain) diff=0\n",
         kc.scans, pc.scans, kc.tex1, pc.tex1, kc.pipe, pc.pipe, kc.banded, pc.banded, kc.enc, pc.enc);
  // (the same parts in the plain list: nothing past the scissor bound again between them, one encoder)
  {
    Scene a0 = {.W = W, .H = H}, a1 = {.W = W, .H = H};
    enc_rows(&a0);
    enc_rows(&a1);
    a1.d[(size_t)(1 + 3 * 14 + 9) * MB_INST + 8] = 0.95f;
    a1.d[(size_t)(1 + 20 * 14 + 3) * MB_INST + 8] = 0.9f;
    MBDirty two = {.told = 1, .n = 2};
    memcpy(two.r, rects, sizeof(double) * 8);
    CHECK(enc_parity(&a0, &a1, &two, &kc, &pc, tw, th));
    CHECK(kc.scans == 0 && kc.enc == 1 && pc.enc == 1 && kc.tex1 == 0);
    printf("apple_render_batch_test: enc list 2 parts: scans %ld/%ld tex1 %ld/%ld enc %ld/%ld (kept/plain) diff=0\n",
           kc.scans, pc.scans, kc.tex1, pc.tex1, kc.enc, pc.enc);
    free(a0.d);
    free(a1.d);
  }

  // (d) the parts cut as mb_glass_damage_plan cuts them where there is no glass: the same rectangles, and none
  {
    double cases[][4] = {{-10, -10, 30, 30}, {W - 5, H - 5, 20, 20}, {W + 1, 0, 5, 5}, {0, H, 5, 5},
                         {10, 10, 0, 5},     {10, 10, 5, -1},        {-50, 10, 20, 5}, {100, 200, 50, 60}};
    for (int n = 0; n <= 8; n++) {
      double a[MB_PARTS][4], c[MB_PARTS][4];
      memcpy(a, cases, sizeof(double) * 4 * (size_t)n);
      memcpy(c, cases, sizeof(double) * 4 * (size_t)n);
      int na = n, nc = n;
      CHECK(mb_glass_damage_plan(s.d, s.n, a, &na, W, H, sc, NULL, NULL, NULL, NULL));
      mb_parts_cut_to(c, &nc, W, H);
      CHECK(na == nc && memcmp(a, c, sizeof(double) * 4 * (size_t)na) == 0);
    }
    double one[1][4] = {{1, 1, 1, 1}};
    int zero = 0, minus = -2;
    mb_parts_cut_to(one, &zero, W, H);
    mb_parts_cut_to(one, &minus, W, H);
    CHECK(zero == 0 && minus == 0);
  }

  // (e) with glass, the damage planned over the frame as before, kept and plain the same bytes
  {
    at_frame_no_glass = 0; at_frame_no_veil = 0;
    Scene g0 = {.W = W, .H = H}, g1 = {.W = W, .H = H};
    for (int tick = 0; tick <= 1; tick++) {
      Scene *t = tick ? &g1 : &g0;
      enc_rows(t);
      t->d[(size_t)(1 + 3 * 14 + 9) * MB_INST + 8] = tick ? 0.95f : 0.2f;
      liquid(t, 12, 12, 120, 44, 2, 0.4, -1);
      frosted(t, 200, 700, 160, 50, 3, -2);
      enc_image(t, 210, 710, 20, 20, 1);
      add(t, 240, 712, 7, 12, 1, 0.1, 0.1, 0.1, 0);
    }
    slots_invalidate();
    MBDirty gp = {.told = 1, .n = 2};
    memcpy(gp.r, rects, sizeof(double) * 4);
    gp.r[1][0] = 205; gp.r[1][1] = 705; gp.r[1][2] = 40; gp.r[1][3] = 24;
    CHECK(enc_parity(&g0, &g1, &gp, &kc, &pc, tw, th));
    CHECK(kc.scans >= 1 && pc.scans >= 1 && kc.tex1 < pc.tex1);
    printf("apple_render_batch_test: enc glass 2 parts: scans %ld/%ld tex1 %ld/%ld pipe %ld/%ld (kept/plain) diff=0\n",
           kc.scans, pc.scans, kc.tex1, pc.tex1, kc.pipe, pc.pipe);
    free(g0.d);
    free(g1.d);
  }

  at_texs = NULL;
  at_frame_no_glass = saved_no_glass;
  at_frame_no_veil = saved_no_veil;
  free(s.d);
  free(m.d);
  free(b.d);
  free(b0.d);
  printf("apple_render_batch_test: enc_state_tracking %s\n", failed == f0 ? "ok" : "FAILED");
}

// 42. A list's rects (any corners, a border) and words of the words' atlas drawn in one run on rpipe_ui (is_fast_ui_inst):
// the same bytes as each drawn by its own kind's pipeline (the plain frame), at a scale its glyphs sit on pixels and
// one they do not; whatever it leaves to the kinds' own pipelines left to them; a part's instances that cannot reach
// its scissor left out before a run is cut, the same bytes; INVAR_FAST_RECT=0: none of it, the same bytes.
static id<MTLTexture> fui_atlas(int side) {
  MTLTextureDescriptor *td = [MTLTextureDescriptor new];
  td.textureType = MTLTextureType2DArray;
  td.pixelFormat = MTLPixelFormatR8Unorm;
  td.width = td.height = (NSUInteger)side;
  td.arrayLength = 2;
  td.usage = MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModeShared;
  id<MTLTexture> t = [dev newTextureWithDescriptor:td];
  uint8_t *px = malloc((size_t)side * side);
  for (int layer = 0; layer < 2; layer++) {
    for (int y = 0; y < side; y++)
      for (int x = 0; x < side; x++)
        px[(size_t)y * side + x] = (uint8_t)((x * 37 + y * 11 + layer * 97 + ((x ^ y) & 7) * 19) & 0xff);
    [t replaceRegion:MTLRegionMake3D(0, 0, 0, side, side, 1) mipmapLevel:0 slice:(NSUInteger)layer withBytes:px
         bytesPerRow:(NSUInteger)side bytesPerImage:(NSUInteger)side * side];
  }
  free(px);
  return t;
}

// a glyph of the words' atlas at (x, y), w x h points, its cell at (ax, ay) tw x th texels (ay past the side: page 1)
static float *fui_glyph(Scene *s, double x, double y, double w, double h, double ax, double ay, double tw, double th,
                        double v) {
  float *d = add(s, x, y, w, h, 1, v, v, v + 0.02, 0);
  d[12] = ax; d[13] = ay; d[14] = tw; d[15] = th;
  return d;
}

static float *fui_rr(float *d, double r) {
  d[36] = d[37] = d[38] = d[39] = r;
  return d;
}

// rows of every shape of rect rpipe_ui draws taking turns with words on both pages, the glyphs on pixels at `sc` (or
// not: `aligned` 0)
static void fui_rows(Scene *s, int rows, double sc, int aligned, int side) {
  s->n = 0;
  add(s, 0, 0, s->W, s->H, 0, 0.93, 0.94, 0.95, 0);
  double off = aligned ? 0.0 : 0.37;
  for (int i = 0; i < rows; i++) {
    double y = 10 + i * 26;
    fui_rr(add(s, 8, y, s->W - 16, 24, 0, 0.99, 0.99, 1.0, 0), 10);
    for (int j = 0; j < 4; j++) {
      double tw = 7 * sc, th = 12 * sc;
      fui_glyph(s, 18 + j * 9 + off, y + 6 + off, aligned ? 7 : 7.3, aligned ? 12 : 11.6, j * 20, 0, tw, th, 0.1);
    }
    fui_rr(add(s, 60, y + 5, 30, 14, 0, 0.2, 0.5, 0.95, 0), 7);  // (a capsule)
    for (int j = 0; j < 3; j++)
      fui_glyph(s, 64 + j * 8 + off, y + 6, 6, 12, j * 16, side + 10, 6 * sc, 12 * sc, 0.97);
    fui_rr(add(s, 100, y + 4, 26, 16, 0, 0.9, 0.3, 0.3, 0), -6);  // (circular corners)
    float *ring = fui_rr(add(s, 132, y + 4, 40, 16, 0, 0.98, 0.98, 0.98, 0), i % 2 ? 0 : 4);
    ring[6] = 1.5; ring[12] = 0.2; ring[13] = 0.3; ring[14] = 0.4; ring[15] = 0.8;  // (a border)
    for (int j = 0; j < 2; j++) fui_glyph(s, 180 + j * 8.5, y + 6 + off, 6.5, 12, 100 + j * 14, 40, 6.5 * sc, 12 * sc, 0.2);
    add(s, 18, y + 24.5, s->W - 36, 0.5, 0, 0.8, 0.8, 0.82, 0);  // (sharp: frect's in the plain frame)
  }
}

static void fui_setup(double W, double H, double sc, int *tw, int *th) {
  glass_free();
  mb_render_adaptive_reset();
  mb_render_init_offscreen(W, H, sc);
  dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
  *tw = (int)off_target.width;
  *th = (int)off_target.height;
  at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
  ensure_canvas(rw, *tw, *th);
}

// whole, kept and plain: the same bytes
static int fui_whole_same(const Scene *s, EncCounts *kc, EncCounts *pc, int tw, int th) {
  MBDirty whole = {.told = 1, .whole = 1};
  uint8_t *kp = enc_frame(s, off_target, 0, &whole, 0, kc);
  uint8_t *pp = enc_frame(s, off_target, 0, &whole, 1, pc);
  int same = memcmp(kp, pp, (size_t)tw * th * 4) == 0;
  free(kp);
  free(pp);
  return same;
}

static void test_fast_ui_coalesce_parity(void) {
  int f0 = failed;
  const double W = 390.0, H = 844.0;
  const int side = 256;
  int saved_no_glass = at_frame_no_glass, saved_no_veil = at_frame_no_veil;
  id<MTLTexture> saved_atlas = atlas;
  ad_rb_force_off = 1;
  at_frame_no_glass = 1; at_frame_no_veil = 1;
  int tw = 0, th = 0;
  EncCounts kc, pc;

  // 1. the list at 2 and 3 pixels a point, its glyphs on pixels and not: one run, the same bytes as the plain frame
  double scales[3] = {2.0, 3.0, 2.0};
  for (int v = 0; v < 3; v++) {
    double sc = scales[v];
    int aligned = v < 2;
    fui_setup(W, H, sc, &tw, &th);
    CHECK(rpipe_ui != nil && rpipe_ui_off == rpipe_ui);
    atlas = fui_atlas(side);
    Scene s = {.W = W, .H = H};
    fui_rows(&s, 30, sc, aligned, side);
    int fast = 0;
    for (int i = 0; i < s.n; i++) fast += is_fast_ui_inst(s.d, i);
    CHECK(fast == s.n);
    CHECK(fui_whole_same(&s, &kc, &pc, tw, th));
    CHECK(kc.tex1 == 0 && kc.pipe <= 10 && pc.pipe >= 40 && kc.banded >= 1 && kc.banded < pc.banded);
    printf("apple_render_batch_test: fast_ui list @%gx%s: n=%d pipe %ld/%ld tex1 %ld/%ld banded %ld/%ld (kept/plain) "
           "diff=0\n",
           sc, aligned ? "" : " unaligned", s.n, kc.pipe, pc.pipe, kc.tex1, pc.tex1, kc.banded, pc.banded);
    // (the glyphs alone: one run on rpipe_ui, not looked over for strips)
    Scene g = {.W = W, .H = H};
    add(&g, 0, 0, W, H, 0, 0.96, 0.96, 0.97, 0);  // (the clear colour: left out)
    for (int j = 0; j < 40; j++) fui_glyph(&g, 10 + (j % 20) * 9, 30 + (j / 20) * 16, 7, 12, j * 3, j % 2 ? side + 5 : 5, 7 * sc, 12 * sc, 0.1);
    CHECK(fui_whole_same(&g, &kc, &pc, tw, th));
    CHECK(kc.banded == 0 && kc.pipe <= 2);
    free(g.d);
    free(s.d);
  }

  // 2. what rpipe_ui does not draw the same: left to the kinds' own pipelines, the same bytes
  {
    double sc = 2.0;
    fui_setup(W, H, sc, &tw, &th);
    atlas = fui_atlas(side);
    const char *names[] = {"rim punch", "bubble tail", "notch", "turned", "edge fade", "edge fade x",
                           "gradient words", "colour glyph", "rounded clip corner", "orc cut out", "NaN orc",
                           "NaN width", "NaN cell", "NaN gradient", "NaN border alpha", "image", "kind 2"};
    int ncase = (int)(sizeof names / sizeof names[0]);
    catlas_ensure();
    for (int c = 0; c < ncase; c++) {
      Scene s = {.W = W, .H = H};
      fui_rows(&s, 6, sc, 1, side);
      float *d;
      double x = 60, y = 300;
      switch (c) {
        case 0: d = fui_rr(add(&s, x, y, 80, 30, 0, 0.9, 0.9, 0.9, 0), 8); d[6] = 3; d[12] = 1; d[13] = 1; d[14] = 1; d[15] = -0.6; break;
        case 1: d = fui_rr(add(&s, x, y, 80, 30, 0, 0.2, 0.6, 0.9, 0), 12); d[23] = -1.0; break;
        case 2: d = add(&s, x, y, 120, 40, 0, 0.3, 0.3, 0.3, 0); d[21] = 4; d[22] = 10; break;
        case 3: d = add(&s, x, y, 80, 30, 0, 0.5, 0.2, 0.7, 0); d[32] = 0.3f; d[33] = x + 40; d[34] = y + 15; break;
        case 4: d = add(&s, x, y, 80, 60, 0, 0.5, 0.7, 0.2, 0); d[52] = y; d[53] = 20; break;
        case 5: d = fui_glyph(&s, x, y, 7, 12, 4, 4, 14, 24, 0.1); d[56] = x; d[57] = 4; break;
        case 6: d = fui_glyph(&s, x, y, 7, 12, 4, 4, 14, 24, 0.1); d[4] = 1; d[36] = 0.9f; d[37] = 0.1f; d[38] = 0.1f; d[39] = 1; break;
        case 7: d = fui_glyph(&s, x, y, 7, 12, 16384 + 4, 4, 14, 24, 1.0); break;
        case 8:
          d = add(&s, x + 1, y + 1, 30, 20, 0, 0.1, 0.8, 0.4, 0);
          d[60] = x; d[61] = y; d[62] = x + 120; d[63] = y + 80;
          d[24] = d[25] = d[26] = d[27] = 16; d[28] = d[29] = d[30] = d[31] = 1;
          break;
        case 9:
          d = add(&s, x, y, 80, 40, 0, 0.8, 0.4, 0.1, 0);
          d[40] = x + 20; d[41] = y + 10; d[42] = x + 50; d[43] = y + 30;
          d[44] = d[45] = d[46] = d[47] = -6; d[48] = d[49] = d[50] = d[51] = 1;
          break;
        case 10: d = add(&s, x, y, 80, 40, 0, 0.8, 0.4, 0.1, 0); d[44] = NAN; break;
        case 11: d = add(&s, x, y, 80, 40, 0, 0.8, 0.4, 0.1, 0); d[2] = NAN; break;
        case 12: d = fui_glyph(&s, x, y, 7, 12, 4, 4, 14, 24, 0.1); d[12] = NAN; break;
        case 13: d = fui_glyph(&s, x, y, 7, 12, 4, 4, 14, 24, 0.1); d[4] = NAN; break;
        case 14: d = fui_rr(add(&s, x, y, 80, 30, 0, 0.9, 0.9, 0.9, 0), 8); d[6] = 2; d[15] = NAN; break;
        case 15: d = enc_image(&s, x, y, 40, 40, 1); break;
        default: d = add(&s, x, y, 80, 30, 2, 0, 0, 0, 0); d[7] = 4; d[11] = 0.3; break;
      }
      int at = (int)((d - s.d) / MB_INST);
      // (more of the list after it, so it falls between runs of rpipe_ui)
      fui_glyph(&s, x + 100, y, 7, 12, 4, 4, 14, 24, 0.1);
      fui_rr(add(&s, x + 110, y, 40, 20, 0, 0.3, 0.6, 0.3, 0), 6);
      CHECK(is_fast_ui_inst(s.d, at) == 0);
      CHECK(is_fast_ui_inst(s.d, s.n - 1) == 1 && is_fast_ui_inst(s.d, s.n - 2) == 1);
      CHECK(fui_whole_same(&s, &kc, &pc, tw, th));
      if (failed != f0) printf("apple_render_batch_test: fast_ui fallback %s FAILED\n", names[c]);
      free(s.d);
    }
    // (what does: a rounded clip's middle, an outer clip's, a border of alpha 0)
    Scene s = {.W = W, .H = H};
    fui_rows(&s, 6, sc, 1, side);
    float *d = add(&s, 100, 300, 30, 20, 0, 0.1, 0.8, 0.4, 0);
    d[60] = 60; d[61] = 260; d[62] = 220; d[63] = 380;
    d[24] = d[25] = d[26] = d[27] = 16; d[28] = d[29] = d[30] = d[31] = 1;
    int in_clip = (int)((d - s.d) / MB_INST);
    d = fui_glyph(&s, 110, 330, 7, 12, 4, 4, 14, 24, 0.1);
    d[40] = 60; d[41] = 260; d[42] = 220; d[43] = 380;
    d[44] = d[45] = d[46] = d[47] = 12; d[48] = d[49] = d[50] = d[51] = 0.5;
    int in_outer = (int)((d - s.d) / MB_INST);
    d = fui_rr(add(&s, 140, 300, 40, 20, 0, 0.9, 0.9, 0.9, 0), 6);
    d[6] = 1; d[12] = 0.5; d[15] = 0.0;
    int clear_border = (int)((d - s.d) / MB_INST);
    CHECK(is_fast_ui_inst(s.d, in_clip) && is_fast_ui_inst(s.d, in_outer) && is_fast_ui_inst(s.d, clear_border));
    CHECK(fui_whole_same(&s, &kc, &pc, tw, th));
    printf("apple_render_batch_test: fast_ui fallbacks: %d left to their own pipelines, 3 clipped kept on it, diff=0\n",
           ncase);
    free(s.d);
  }

  // 3. parts: instances that cannot reach a part's scissor left out first; runs met by several parts, by none, a blur
  // layer, a lens, a hole and pictures between them: the same bytes kept, plain and whole
  {
    double sc = 3.0;
    fui_setup(W, H, sc, &tw, &th);
    atlas = fui_atlas(side);
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                  width:4
                                                                                 height:4
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> red = [dev newTextureWithDescriptor:td];
    uint32_t rpx[16];
    for (int i = 0; i < 16; i++) rpx[i] = 0xff0000ffu;
    [red replaceRegion:MTLRegionMake2D(0, 0, 4, 4) mipmapLevel:0 withBytes:rpx bytesPerRow:16];
    __attribute__((objc_precise_lifetime)) MBFrame *snapshot = [MBFrame new];
    CHECK(tex_append(&snapshot->texs, 1, red));
    at_texs = &snapshot->texs;
    Scene b0 = {.W = W, .H = H}, b1 = {.W = W, .H = H};
    for (int tick = 0; tick <= 1; tick++) {
      Scene *t = tick ? &b1 : &b0;
      fui_rows(t, 28, sc, 1, side);
      enc_image(t, 300, 14, 16, 16, 1);
      fui_glyph(t, 320, 16, 7, 12, 4, 4, 21, 36, 0.1);
      add(t, 20, 760, 60, 30, 9, 0, 0, 0, 0)[4] = 6;
      float *bl = add(t, 220, 750, 80, 40, 14, 0, 0, 0, 0);
      bl[7] = 3;
      fui_rr(add(t, 230, 760, 30, 14, 0, 0.9, 0.2, 0.2, 0), 4);
      fui_glyph(t, 262, 760, 7, 12, 30, 4, 21, 36, 0.1);
      add(t, 0, 0, 0, 0, 15, 0, 0, 0, 0);
      float *lens = add(t, 300, 750, 70, 40, 8, 1, 1, 1, 0);
      lens[4] = 20; lens[7] = 1; lens[11] = 1; lens[12] = 2; lens[14] = 3;
      enc_image(t, 306, 756, 20, 20, 1);
      fui_rr(add(t, 330, 760, 30, 12, 0, 0.2, 0.4, 0.8, 0), 4);
      for (int j = 0; j < 6; j++) fui_glyph(t, 20 + j * 9, 800, 7, 12, j * 21, side + 2, 21, 36, 0.15);
      // what changes: a capsule in row 3, a glyph in row 12, a ring in row 20, the words at the foot
      t->d[(size_t)(1 + 3 * 14 + 5) * MB_INST + 8] = tick ? 0.95f : 0.2f;
      t->d[(size_t)(1 + 12 * 14 + 2) * MB_INST + 9] = tick ? 0.8f : 0.1f;
      t->d[(size_t)(1 + 20 * 14 + 10) * MB_INST + 12] = tick ? 0.9f : 0.2f;
      t->d[(size_t)(t->n - 1) * MB_INST + 8] = tick ? 0.7f : 0.15f;
    }
    for (int i = 0; i < b1.n; i++) CHECK(is_fast_ui_inst(b1.d, i) == is_fast_ui_inst(b0.d, i));
    MBDirty part = {.told = 1, .n = 6};
    double rects[6][4] = {{55, 10 + 3 * 26 + 2, 40, 20},  {10, 10 + 12 * 26, 380, 30}, {120, 10 + 20 * 26, 80, 30},
                          {0, 740, 390, 80},              {-40, -40, 10, 10},          {200, 300, 0, 10}};
    memcpy(part.r, rects, sizeof rects);
    CHECK(enc_parity(&b0, &b1, &part, &kc, &pc, tw, th));
    CHECK(kc.pipe < pc.pipe && kc.tex1 < pc.tex1);
    printf("apple_render_batch_test: fast_ui 6 parts: pipe %ld/%ld tex1 %ld/%ld banded %ld/%ld enc %ld/%ld (kept/plain) "
           "diff=0\n",
           kc.pipe, pc.pipe, kc.tex1, pc.tex1, kc.banded, pc.banded, kc.enc, pc.enc);
    // (one part across many rows of one run, the ring in row 20 changed in it alone; one that meets none of it)
    Scene r0 = {.W = W, .H = H, .n = b1.n, .cap = b1.n};
    r0.d = malloc((size_t)b1.n * MB_INST * sizeof(float));
    floats_of(&b1, r0.d);
    r0.d[(size_t)(1 + 20 * 14 + 10) * MB_INST + 12] = 0.2f;
    MBDirty two = {.told = 1, .n = 2};
    double r2[2][4] = {{125, 40, 55, 600}, {385, 5, 4, 4}};
    memcpy(two.r, r2, sizeof r2);
    CHECK(enc_parity(&r0, &b1, &two, &kc, &pc, tw, th));
    CHECK(kc.pipe < pc.pipe);
    printf("apple_render_batch_test: fast_ui 2 parts: pipe %ld/%ld banded %ld/%ld (kept/plain) diff=0\n", kc.pipe,
           pc.pipe, kc.banded, pc.banded);
    free(r0.d);
    at_texs = NULL;
    free(b0.d);
    free(b1.d);
  }

  // 4. INVAR_FAST_RECT=0: no rpipe_ui (nor frect), each kind on its own pipeline, the same bytes
  {
    double sc = 2.0;
    fui_setup(W, H, sc, &tw, &th);
    atlas = fui_atlas(side);
    Scene s = {.W = W, .H = H};
    fui_rows(&s, 20, sc, 1, side);
    EncCounts on_c;
    CHECK(fui_whole_same(&s, &on_c, &pc, tw, th));
    int saved = fast_rect_enabled;
    fast_rect_enabled = 0;
    CHECK(fui_whole_same(&s, &kc, &pc, tw, th));
    CHECK(kc.pipe > on_c.pipe && kc.pipe >= 40);
    MBDirty whole = {.told = 1, .whole = 1};
    uint8_t *off_px = enc_frame(&s, off_target, 0, &whole, 0, NULL);
    fast_rect_enabled = saved;
    uint8_t *on_px = enc_frame(&s, off_target, 0, &whole, 0, NULL);
    CHECK(memcmp(off_px, on_px, (size_t)tw * th * 4) == 0);
    printf("apple_render_batch_test: fast_ui off: pipe %ld (on %ld) diff=0\n", kc.pipe, on_c.pipe);
    free(off_px);
    free(on_px);
    free(s.d);
  }

  atlas = saved_atlas;
  at_frame_no_glass = saved_no_glass;
  at_frame_no_veil = saved_no_veil;
  printf("apple_render_batch_test: fast_ui_coalesce_parity %s\n", failed == f0 ? "ok" : "FAILED");
}

// Words' glyphs on the Mac drawn from their bare cover (apple_render.m mb_text_dark_gamma, the shader's mb_text_cov): a dark
// glyph's partial texels raised to MB_TEXT_DARK_GAMMA, its empty ones and full ones as they are; a light glyph on dark
// (luma 0.65 and over) to the byte as with no exponent (INVAR_FONT_SMOOTHING=1: the cover smoothed already, 1); the
// light pipeline (ffast_ui) to the byte as fmain; a colour glyph and a shape's mask (kind 11) left as they are; words
// in a dark gradient fuller too, in a light one not; a mid grey (luma 0.5) halfway along the ease; a gradient from a
// dark half-clear ink to a light whole one fuller at its dark end alone; words inked by what is under them (kind 7) as
// kind 1. The run's own INVAR_FONT_SMOOTHING put back after.
static uint8_t *tg_frame(const Scene *s, int smoothing, int plain) {
  if (smoothing) setenv("INVAR_FONT_SMOOTHING", "1", 1);
  else unsetenv("INVAR_FONT_SMOOTHING");
  MBDirty whole = {.told = 1, .whole = 1};
  return enc_frame(s, off_target, 0, &whole, plain, NULL);
}

// a glyph's partial texels (its cell's every cover, tg_cell) against pow(c, k) of the bare cover, ink fg on bg:
// how many drawn fuller than bare, how many off by more than 1.5/255, how many empty or full ones changed
static void tg_ramp(const uint8_t *fast, const uint8_t *bare, int tw, int gx, int gy, double fg, double bg, double k,
                    int *fuller, int *off, int *moved) {
  *fuller = *off = *moved = 0;
  for (int y = 0; y < 16; y++)
    for (int x = 0; x < 16; x++) {
      int v = y * 16 + x;
      int a = fast[((size_t)(gy + y) * tw + gx + x) * 4 + 1], b = bare[((size_t)(gy + y) * tw + gx + x) * 4 + 1];
      double c = pow(v / 255.0, k), want = (fg * c + bg * (1.0 - c)) * 255.0;
      if (v == 0 || v == 255) {
        if (a != b) (*moved)++;
      } else if (a < b) {
        (*fuller)++;
      }
      if (fabs(a - want) > 1.5) (*off)++;
    }
}

static void test_text_polarity_gamma(void) {
  int f0 = failed;
  const double W = 96.0, H = 32.0, sc = 2.0;
  const int side = 256;
  int saved_no_glass = at_frame_no_glass, saved_no_veil = at_frame_no_veil;
  id<MTLTexture> saved_atlas = atlas, saved_catlas = catlas;
  const char *was_env = getenv("INVAR_FONT_SMOOTHING");
  char *was = was_env ? strdup(was_env) : NULL;
  ad_rb_force_off = 1;
  at_frame_no_glass = 1; at_frame_no_veil = 1;
  int tw = 0, th = 0;
  fui_setup(W, H, sc, &tw, &th);
  // (a cell of 16 x 16 texels at the corner holding every cover 0..255 once, in both atlases)
  MTLTextureDescriptor *td = [MTLTextureDescriptor new];
  td.textureType = MTLTextureType2DArray;
  td.pixelFormat = MTLPixelFormatR8Unorm;
  td.width = td.height = (NSUInteger)side;
  td.arrayLength = 1;
  td.usage = MTLTextureUsageShaderRead;
  td.storageMode = MTLStorageModeShared;
  atlas = [dev newTextureWithDescriptor:td];
  td.pixelFormat = MTLPixelFormatRGBA8Unorm;
  catlas = [dev newTextureWithDescriptor:td];
  uint8_t *ramp = calloc((size_t)side * side * 4, 1), *cramp = calloc((size_t)side * side * 4, 1);
  for (int y = 0; y < 16; y++)
    for (int x = 0; x < 16; x++) {
      uint8_t v = (uint8_t)(y * 16 + x);
      ramp[y * side + x] = v;
      uint8_t *c = cramp + ((size_t)y * side + x) * 4;
      c[0] = (uint8_t)(v / 3), c[1] = (uint8_t)(v / 5), c[2] = (uint8_t)(v / 7), c[3] = v;
    }
  [atlas replaceRegion:MTLRegionMake3D(0, 0, 0, side, side, 1) mipmapLevel:0 slice:0 withBytes:ramp
           bytesPerRow:(NSUInteger)side bytesPerImage:(NSUInteger)side * side];
  [catlas replaceRegion:MTLRegionMake3D(0, 0, 0, side, side, 1) mipmapLevel:0 slice:0 withBytes:cramp
            bytesPerRow:(NSUInteger)side * 4 bytesPerImage:(NSUInteger)side * side * 4];
  free(ramp);
  free(cramp);
  // the glyph at (8, 8), 8 x 8 points: a pixel a texel (exact)
  const int gx = 16, gy = 16;
#define TG_G(px, x, y) ((px)[((size_t)(gy + (y)) * tw + gx + (x)) * 4 + 1])
  for (int light = 0; light <= 1; light++) {
    double bg = light ? 0.1 : 1.0, fg = light ? 0.93 : 0.1;
    Scene s = {.W = W, .H = H};
    add(&s, 0, 0, W, H, 0, bg, bg, bg, 0);
    float *g = add(&s, 8, 8, 8, 8, 1, fg, fg, fg, 0);
    g[12] = 0; g[13] = 0; g[14] = 16; g[15] = 16;
    CHECK(is_fast_ui_inst(s.d, 1));
    uint8_t *bare = tg_frame(&s, 1, 0), *fast = tg_frame(&s, 0, 0), *plain = tg_frame(&s, 0, 1);
    CHECK(memcmp(fast, plain, (size_t)tw * th * 4) == 0);
    if (light) {
      CHECK(memcmp(fast, bare, (size_t)tw * th * 4) == 0);
    } else {
      int fuller = 0, off = 0;
      for (int y = 0; y < 16; y++)
        for (int x = 0; x < 16; x++) {
          int v = y * 16 + x, a = TG_G(fast, x, y), b = TG_G(bare, x, y);
          double c = pow(v / 255.0, MB_TEXT_DARK_GAMMA), want = (fg * c + bg * (1.0 - c)) * 255.0;
          if (v == 0 || v == 255) {
            CHECK(a == b);
          } else {
            CHECK(a <= b);
            if (a < b) fuller++;
          }
          if (fabs(a - want) > 1.5) off++;
        }
      CHECK(TG_G(fast, 0, 0) == 255);
      CHECK(fuller >= 200 && off == 0);
      printf("apple_render_batch_test: text_polarity_gamma dark: %d of 254 partial texels fuller, 0 off pow(c, %.2f)\n",
             fuller, MB_TEXT_DARK_GAMMA);
    }
    free(bare);
    free(fast);
    free(plain);
    // words in a gradient (fmain alone): dark fuller, light the same
    g[4] = 1; g[36] = (float)fg; g[37] = (float)fg; g[38] = (float)fg; g[39] = 1;
    CHECK(!is_fast_ui_inst(s.d, 1));
    bare = tg_frame(&s, 1, 0), fast = tg_frame(&s, 0, 0);
    if (light) CHECK(memcmp(fast, bare, (size_t)tw * th * 4) == 0);
    else CHECK(memcmp(fast, bare, (size_t)tw * th * 4) != 0 && TG_G(fast, 8, 8) < TG_G(bare, 8, 8));
    free(bare);
    free(fast);
    // a colour glyph and a shape's mask: as they are
    g[4] = 0; g[36] = g[37] = g[38] = g[39] = 0;
    for (int k = 0; k < 2; k++) {
      g[5] = k ? 11 : 1;
      g[12] = k ? 0 : 16384;
      bare = tg_frame(&s, 1, 0), fast = tg_frame(&s, 0, 0);
      CHECK(memcmp(fast, bare, (size_t)tw * th * 4) == 0 && TG_G(fast, 8, 8) != (int)(bg * 255.0 + 0.5));
      free(bare);
      free(fast);
    }
    free(s.d);
  }
  // a mid grey (luma 0.5): halfway along the ease, pow(c, (MB_TEXT_DARK_GAMMA + 1) / 2)
  {
    Scene s = {.W = W, .H = H};
    add(&s, 0, 0, W, H, 0, 1.0, 1.0, 1.0, 0);
    float *g = add(&s, 8, 8, 8, 8, 1, 0.5, 0.5, 0.5, 0);
    g[12] = 0; g[13] = 0; g[14] = 16; g[15] = 16;
    uint8_t *bare = tg_frame(&s, 1, 0), *fast = tg_frame(&s, 0, 0), *plain = tg_frame(&s, 0, 1);
    int fuller, off, moved;
    double k = (MB_TEXT_DARK_GAMMA + 1.0) * 0.5;
    tg_ramp(fast, bare, tw, gx, gy, 0.5, 1.0, k, &fuller, &off, &moved);
    CHECK(fuller >= 150 && off == 0 && moved == 0);
    CHECK(memcmp(fast, plain, (size_t)tw * th * 4) == 0);
    printf("apple_render_batch_test: text_polarity_gamma mid grey: %d fuller, 0 off pow(c, %.2f)\n", fuller, k);
    free(bare);
    free(fast);
    free(plain);
    free(s.d);
  }
  // words in a gradient from a dark half-clear ink to a light whole one: each pixel's ink its own (premultiplied mix
  // undone): fuller at the dark end, at the light end the same to the byte as bare
  {
    Scene s = {.W = W, .H = H};
    add(&s, 0, 0, W, H, 0, 1.0, 1.0, 1.0, 0);
    float *g = add(&s, 8, 8, 8, 8, 1, 0.1, 0.1, 0.1, 0);
    g[11] = 0.5f;
    g[12] = 0; g[13] = 0; g[14] = 16; g[15] = 16;
    g[4] = 1; g[36] = 0.95f; g[37] = 0.95f; g[38] = 0.95f; g[39] = 1;
    uint8_t *bare = tg_frame(&s, 1, 0), *fast = tg_frame(&s, 0, 0);
    int left_fuller = 0, left_thinner = 0, right_unlike = 0;
    for (int y = 0; y < 16; y++)
      for (int x = 0; x < 16; x++) {
        int a = TG_G(fast, x, y), b = TG_G(bare, x, y);
        if (x <= 2) {
          if (a < b) left_fuller++;
          if (a > b) left_thinner++;
        }
        if (x >= 11 && a != b) right_unlike++;
      }
    CHECK(left_fuller >= 30 && left_thinner == 0 && right_unlike == 0);
    printf("apple_render_batch_test: text_polarity_gamma gradient: %d fuller at the dark end, light end the same\n",
           left_fuller);
    free(bare);
    free(fast);
    free(s.d);
  }
  // words inked by what is under them (kind 7): as kind 1, by the ink they are given
  for (int light = 0; light <= 1; light++) {
    double bg = light ? 0.1 : 1.0, fg = light ? 0.93 : 0.1;
    Scene s = {.W = W, .H = H};
    add(&s, 0, 0, W, H, 0, bg, bg, bg, 0);
    float *g = add(&s, 8, 8, 8, 8, 7, fg, fg, fg, 0);
    g[12] = 0; g[13] = 0; g[14] = 16; g[15] = 16;
    uint8_t *bare = tg_frame(&s, 1, 0), *fast = tg_frame(&s, 0, 0);
    int ink = TG_G(fast, 15, 15);
    if (light) {
      CHECK(ink > 200 && memcmp(fast, bare, (size_t)tw * th * 4) == 0);
    } else {
      int fuller, off, moved;
      tg_ramp(fast, bare, tw, gx, gy, ink / 255.0, bg, MB_TEXT_DARK_GAMMA, &fuller, &off, &moved);
      CHECK(ink < 60 && fuller >= 200 && off == 0 && moved == 0);
      printf("apple_render_batch_test: text_polarity_gamma kind 7: %d fuller dark, light the same\n", fuller);
    }
    free(bare);
    free(fast);
    free(s.d);
  }
#undef TG_G
  if (was) setenv("INVAR_FONT_SMOOTHING", was, 1);
  else unsetenv("INVAR_FONT_SMOOTHING");
  free(was);
  atlas = saved_atlas;
  catlas = saved_catlas;
  at_frame_no_glass = saved_no_glass;
  at_frame_no_veil = saved_no_veil;
  printf("apple_render_batch_test: text_polarity_gamma %s\n", failed == f0 ? "ok" : "FAILED");
}

static void test_copy_rect_render_discard_load_action(void) {
  int f0 = failed;
  glass_free();
  mb_render_adaptive_reset();
  mb_render_init_offscreen(400, 320, 2);
  mb_render_set_fixed_dt(1.0 / 120.0);
  ad_rb_force_off = 0;

  // Run 14 frames at 120Hz: f==0 warms tall frosted (200pt -> lv[0].height >= 400px) and short liquid (44pt);
  // f==1 flips backdrop light->dark so both glasses re-blur (short liquid copies strictly smaller than lv[0].height);
  // f==2..13 hold dark >60ms so adaptive readback runs both row 0 (DontCare) and ad_rb_finish row 1 (Load).
  Scene s = {.W = 400, .H = 320};
  n_enc_lv0_load = 0; n_enc_lv0_dc = 0;
  n_enc_adrb_load = 0; n_enc_adrb_dc = 0;
  for (int f = 0; f < 14; f++) {
    s.n = 0;
    add(&s, 0, 0, 400, 320, 0, 0.96, 0.96, 0.97, 0);
    add(&s, 0, 0, 400, 320, 0, f == 0 ? 0.95 : 0.05, 0.2, 0.2, 0);
    frosted(&s, 10, 10, 140, 200, 8.0, -1);
    liquid(&s, 180, 20, 160, 44, 2.0, 0.404, -2);
    mb_host_render_dirty(0, 0, 400, 320);

    if (f == 1) watch_load_actions = 1;
    double tm[2];
    mb_render_draw_timed(s.d, s.n, 1, 1, 1, tm);
    wait_ad_rb_idle();
  }
  watch_load_actions = 0;
  CHECK(n_enc_lv0_load == 0);
  CHECK(n_enc_lv0_dc >= 2);
  if (ad_rb_uses_shared_tex()) {
    CHECK(n_enc_adrb_dc >= 1);
    CHECK(n_enc_adrb_load >= 1);
  }
  printf("apple_render_batch_test: copy_rect_render loadAction: lv0 load=%ld dontcare=%ld, ad_rb load=%ld dontcare=%ld\n",
         n_enc_lv0_load, n_enc_lv0_dc, n_enc_adrb_load, n_enc_adrb_dc);
  ad_rb_force_off = -1;
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: copy_rect_render_discard_load_action ok\n");
}

// The host's receipt of a frame presented (mb_render_present_receipt): said on the main queue once the frame had a
// drawable, was not degraded and its commands completed, once per frame drawn; a frame the same as the one shown
// presented all the same when it carries one; a frame that takes the place of one not drawn yet never inherits its
// receipt (several replaced, one said: the one drawn, as its own); none said while in the background, one said by the
// frame after; none for a window let go of (mb_render_forget) before the main queue gets to it.
static int receipt_n, receipt_wid;
static uint64_t receipt_t;
static void receipt_hook(int wid, uint64_t t) {
  receipt_n++;
  receipt_wid = wid;
  receipt_t = t;
}
static int retry_hook_n, retry_hook_wid;
static void retry_hook_count(int wid) {
  retry_hook_n++;
  retry_hook_wid = wid;
}
static void main_queue_run(void) {
  // (the frames handed over drawn, their commands completed, and every addCompletedHandler finished releasing its
  // inflight permit and enqueueing its main-queue callback, then the main queue's blocks queued by now run: one of
  // ours queued after them comes back)
  present_drain();
  id<MTLCommandBuffer> last = [queue commandBuffer];
  [last commit];
  [last waitUntilCompleted];
  CHECK(inflight_drain_bounded(3, 3000) == 1);
  __block int back = 0;
  dispatch_async(dispatch_get_main_queue(), ^{ back = 1; });
  double end = CACurrentMediaTime() + 10.0;
  // Recheck the barrier after each source instead of waiting out the timer.
  while (!back && CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, true);
  CHECK(back);
}

// ps_shown finds the window by its drawable's layer. Give each slot its own real Metal layer without
// depending on a visible desktop. A callback with presentedTime zero still answers for that drawable.
static CAMetalLayer *ps_window_layer(int wid) {
  CAMetalLayer *layer = [CAMetalLayer layer];
  layer.allowsNextDrawableTimeout = NO;
  mb_render_use(wid);
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  CHECK(layer && render_wins[wid].layer == layer);
  CHECK(atomic_load(&win_layer_id[wid]) == (uintptr_t)(__bridge void *)layer);
  return layer;
}

static void ps_window_frame(Scene *s, int wid, int hz, double vsync, int requested, double x) {
  mb_render_use(wid);
  double period = 1.0 / hz;
  mb_render_frame_motion(wid, period, hz, requested, 0, 0, (MBFrameLink){vsync, vsync + period, hz});
  plain_frame(s, x);
  mb_host_render_dirty(0, 0, 400, 300);
  CHECK(mb_render_present_receipt(s->d, s->n, 1, 1, 1, 0));
  CHECK(rw->ps_next_link.vsync_s == 0 && rw->ps_next_link.target_s == 0 && rw->ps_next_link.mode_hz == 0);
  mb_render_frame_end(wid);
}

static int ps_answered(int wid) {
  int64_t times[2];
  return mb_ps_said_read(&win_ps_said[wid], win_ps_seq[wid], times) && times[1] != MB_PS_PENDING;
}

// The real display may report a zero timestamp for every drawable. The controlled samples must say all nine
// counts, including zeroes. Check both ends of the ABI and every unused slot, even for an empty second take.
static void ps_window_sample(int frames, int first, int second) {
  double storage[MB_PS_OUT_SLOTS + 2], *out = storage + 1;
  storage[0] = 1234;
  storage[MB_PS_OUT_SLOTS + 1] = 5678;
  for (int k = 0; k < MB_PS_OUT_SLOTS; k++) out[k] = -1;
  CHECK(mb_host_present_sample(out) == 1);
  if (frames >= 0) {
    int misses = (first >= 0) + (second >= 0);
    CHECK(out[0] == frames && out[1] == misses && out[2] == misses && out[4] == misses);
  }
  double sum = 0;
  for (int k = 0; k < MB_PS_CAUSES; k++) {
    double n = out[MB_PS_CAUSE_OUT_AT + k];
    if (frames >= 0) CHECK(n == (first == k) + (second == k));
    if (out[MB_PS_CAUSE_OUT_AT] >= 0) {
      CHECK(n >= 0);
      sum += n;
    } else {
      CHECK(n == -1 && out[0] == 0 && out[6] == 0);
    }
  }
  CHECK(sum == out[4]);
  CHECK(mb_host_present_sample(out) == 0);
  // The rate's slots are said with a frame the display showed; Android's own (97, 98, 101, 102) never are.
  const double *r = out + MB_PS_RATE_OUT_AT;
  int rate = r[0] >= 0, never = (first == MB_PS_NEVER_SHOWN) + (second == MB_PS_NEVER_SHOWN);
  for (int k = MB_PS_ALL; k < MB_PS_CAUSE_OUT_AT; k++) {
    int at = k - MB_PS_RATE_OUT_AT;
    if (rate && at >= 0 && at != 4 && at != 5 && at != 8 && at != 9) continue;
    CHECK(out[k] == -1);
  }
  if (frames >= 0) CHECK(rate == (frames > never));
  if (rate && frames >= 0) {  // (120 and 144 Hz alone, each window on a mode of its own rate)
    CHECK(r[0] == 0 && r[1] == 0 && r[2] == 0 && r[3] == 0 && r[7] == 0 && r[10] == 0 && r[11] == 0 && r[14] == 0);
    if (out[3] > never)
      CHECK((r[6] == 120 || r[6] == 144) && r[12] <= r[13] && r[12] > 6.9 && r[13] < 8.4);
    else  // (idle repaints alone: no active frame's period, and the mode may be left to the last active window's)
      CHECK((r[6] == -1 || r[6] == 120 || r[6] == 144) && r[12] == -1 && r[13] == -1);
  }
  for (int k = MB_PS_CAUSE_OUT_AT + MB_PS_CAUSES; k < MB_PS_OUT_SLOTS; k++) CHECK(out[k] == -1);
  CHECK(storage[0] == 1234 && storage[MB_PS_OUT_SLOTS + 1] == 5678);
}

// The queue and all GPU completions have drained. Check the timestamps the renderer submitted before supplying
// the display's answer. A controlled GPU timestamp, when given, goes through the completed handler's table too.
static void ps_window_answer(int wid, int hz, double vsync, int replaced, int predicted, int shown, int64_t gpu) {
  dispatch_sync(present_q, ^{
    MBPresentTracker *t = &win_ps[wid];
    CHECK(t->count == 1);
    int i = t->head;
    int64_t target = ps_ns(vsync + 1.0 / hz), period = ps_ns(1.0 / hz);
    CHECK(t->id[i] == win_ps_seq[wid] && t->mode_hz[i] == hz && t->vsync[i] == ps_ns(vsync));
    CHECK(t->deadline[i] == target && t->period[i] == period);
    CHECK(t->shows[i] == (predicted < 0 ? 0 : target + predicted * period));
    CHECK(t->replaced[i] == replaced && t->cpu_delta[i] >= 0);
    if (gpu) mb_ps_said_gpu(&win_ps_said[wid], t->id[i], gpu);
    ps_test_say(wid, 0, shown < 0 ? MB_PS_INVALID : ps_ns(vsync + (1.0 + shown) / hz));
    ps_poll(wid, CACurrentMediaTime());
    CHECK(t->count == 0);
  });
}

static double ps_late_total(void) {
  double pc[8] = {0};
  CHECK(mb_host_present_classes(pc, 8) == 1);
  return fmax(0, pc[7]);
}

// Exercise the renderer's locking at the real queue boundary. Every delta has one active miss and one cause.
static void ps_sample_while_settling(void) {
  enum { each = 1024 };
  double before = ps_late_total(), totals[MB_PS_CAUSES] = {0}, taken = 0;
  dispatch_group_t writers = dispatch_group_create();
  dispatch_group_async(writers, present_q, ^{
    MBPresentTracker t = {0};
    for (int k = 0; k < each * MB_PS_CAUSES; k++) {
      t.changed = t.present_frames = t.present_jank = t.present_missed = t.active_frames = t.active_jank = 1;
      t.causes[k % MB_PS_CAUSES] = 1;
      ps_collect(&t);
    }
  });
  int done;
  do {
    done = dispatch_group_wait(writers, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_USEC)) == 0;
    double out[MB_PS_OUT_SLOTS], sum = 0;
    if (!mb_host_present_sample(out)) continue;
    for (int k = 0; k < MB_PS_CAUSES; k++) {
      totals[k] += out[MB_PS_CAUSE_OUT_AT + k];
      sum += out[MB_PS_CAUSE_OUT_AT + k];
    }
    CHECK(out[0] == out[1] && out[1] == out[4] && out[4] == sum && sum > 0);
    taken += sum;
    CHECK(ps_late_total() >= before + taken);
  } while (!done);
  for (int k = 0; k < MB_PS_CAUSES; k++) CHECK(totals[k] == each);
  CHECK(ps_late_total() == before + each * MB_PS_CAUSES);
}

static void test_present_window_causes(void) {
  int f0 = failed;
  enum { A = 2, B = 3 };
  CAMetalLayer *a = ps_window_layer(A), *b = ps_window_layer(B);
  CHECK(a != b);
  main_queue_run();
  dispatch_sync(present_q, ^{ ps_timer_set(60); });
  double out[MB_PS_OUT_SLOTS];
  mb_host_present_sample(out);
  Scene s = {.W = 400, .H = 300};
  int64_t seq_a = win_ps_seq[A], seq_b = win_ps_seq[B];
  ps_window_frame(&s, A, 144, CACurrentMediaTime(), 1, 20);
  ps_window_frame(&s, B, 120, CACurrentMediaTime(), 1, 30);
  main_queue_run();
  // A frame accepted by the queue may have had no drawable. Only a tracked drawable can answer.
  int submitted = win_ps_seq[A] == seq_a + 1 && win_ps_seq[B] == seq_b + 1;
  double until = CACurrentMediaTime() + 10;
  while (submitted && (!ps_answered(A) || !ps_answered(B)) && CACurrentMediaTime() < until)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
  int answered_a = ps_answered(A), answered_b = ps_answered(B);
  if (!submitted || !answered_a || !answered_b)
    fprintf(stderr, "present causes: A seq %lld -> %lld answered=%d, B seq %lld -> %lld answered=%d\n",
            seq_a, win_ps_seq[A], answered_a, seq_b, win_ps_seq[B], answered_b);
  CHECK(submitted);
  CHECK(answered_a && answered_b);
  dispatch_sync(present_q, ^{
    ps_poll(A, CACurrentMediaTime());
    ps_poll(B, CACurrentMediaTime());
    ps_wind_down(A, 0);
    ps_wind_down(B, 0);
  });
  ps_window_sample(-1, -1, -1);

  ps_test_no_handler = 1;
  double p = 1.0 / 144, q = 1.0 / 120, start = CACurrentMediaTime() + 30;
  for (int lead = 0; lead <= 2; lead++) {
    int other = (lead + 1) % 3;
    double t = start + 2 * lead, u = t + 1, before = ps_late_total();
    // Three isolated repaints, learning from the first two. No ordinary latency charged as jank.
    for (int k = 0; k < 3; k++) {
      double v = t + (k - 2) * 24 * p;
      ps_window_frame(&s, A, 144, v, 0, 40 + 5 * k);
      main_queue_run();
      ps_window_answer(A, 144, v, 0, k < 2 ? -1 : lead, lead, 0);
      ps_window_sample(1, -1, -1);
    }
    CHECK(ps_late_total() == before);
    // A requested frame arrives two ticks on, then an intervening app frame is replaced in the queue.
    ps_window_frame(&s, A, 144, t + 2 * p, 1, 60);
    main_queue_run();
    ps_window_answer(A, 144, t + 2 * p, 0, lead, lead, 0);
    ps_window_sample(1, MB_PS_SKIPPED_BEAT, -1);
    dispatch_semaphore_t gate = dispatch_semaphore_create(0);
    dispatch_async(present_q, ^{ dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER); });
    ps_window_frame(&s, A, 144, t + 3 * p, 1, 80);
    ps_window_frame(&s, A, 144, t + 4 * p, 1, 100);
    dispatch_semaphore_signal(gate);
    main_queue_run();
    ps_window_answer(A, 144, t + 4 * p, 1, lead, lead, 0);
    ps_window_sample(1, MB_PS_CPU_LATE, -1);
    CHECK(ps_late_total() == before + 2);

    // B has never reported a showing, even though A has. Its GPU completion alone gives nine zeroes.
    ps_window_frame(&s, B, 120, u, 1, 120);
    main_queue_run();
    ps_window_answer(B, 120, u, 0, -1, MB_PS_INVALID, ps_ns(u + q));
    ps_window_sample(0, -1, -1);
    ps_window_frame(&s, B, 120, u + q, 0, 130);
    main_queue_run();
    ps_window_answer(B, 120, u + q, 0, -1, other, 0);
    ps_window_sample(1, -1, -1);
    // Settle B first. A's drawable remains pending and its never-shown answer belongs to the next sample alone.
    ps_window_frame(&s, A, 144, t + 5 * p, 1, 140);
    ps_window_frame(&s, B, 120, u + 2 * q, 0, 160);
    main_queue_run();
    ps_window_answer(B, 120, u + 2 * q, 0, -1, other, 0);
    CHECK(ps_test_count(A) == 1);
    ps_window_sample(1, -1, -1);
    ps_window_answer(A, 144, t + 5 * p, 0, lead, MB_PS_INVALID, 0);
    ps_window_sample(1, MB_PS_NEVER_SHOWN, -1);
    CHECK(ps_late_total() == before + 3);
    // Both late by one beat, on opposite sides of their own GPU deadlines, taken together.
    ps_window_frame(&s, A, 144, t + 6 * p, 1, 180);
    ps_window_frame(&s, B, 120, u + 3 * q, 1, 200);
    main_queue_run();
    ps_window_answer(A, 144, t + 6 * p, 0, lead, lead + 1, ps_ns(t + 7.25 * p));
    ps_window_answer(B, 120, u + 3 * q, 0, other, other + 1, ps_ns(u + 3.75 * q));
    ps_window_sample(2, MB_PS_GPU_LATE, MB_PS_SYSTEM_LATE);
    CHECK(ps_late_total() == before + 5);
    dispatch_sync(present_q, ^{
      ps_wind_down(A, 0);
      ps_wind_down(B, 0);
    });
  }
  ps_sample_while_settling();
  ps_test_no_handler = 0;
  dispatch_sync(present_q, ^{ ps_timer_set(-1); });
  mb_render_use(0);
  mb_render_forget(A);
  mb_render_forget(B);
  present_drain();
  CHECK(atomic_load(&win_layer_id[A]) == 0 && atomic_load(&win_layer_id[B]) == 0);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: single and dual window present causes ok\n");
}

// INVAR_MAC_FRAME_TRACE's `presented` line: said for every frame made for a link's target whose drawable's presented
// handler is called, a display that tells no showing (presentedTime 0: a virtual or locked screen's, this windowless
// layer's) included, the handler's call against the target then; never left out, which read as no frame presented.
// (the last `presented` line said, copied under its lock: said on Metal's threads)
static int frame_trace_said(const char *what) {
  char last[sizeof frame_trace_test_last];
  os_unfair_lock_lock(&frame_trace_test_mu);
  strlcpy(last, frame_trace_test_last, sizeof last);
  os_unfair_lock_unlock(&frame_trace_test_mu);
  return strstr(last, what) != NULL;
}

static void test_frame_trace_presented(CAMetalLayer *layer) {
  int f0 = failed;
  int trace_was = atomic_load(&frame_trace);
  atomic_store(&frame_trace, 1);
  mb_render_use(0);
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  Scene s = {.W = 400, .H = 300};
  int lines0 = atomic_load(&frame_trace_test_lines);
  for (int i = 0; i < 3; i++) {
    plain_frame(&s, 60 + 4 * i);
    double now = CACurrentMediaTime();
    mb_render_frame_motion(0, 1.0 / 60.0, 60, 0, 0, 0, (MBFrameLink){now, now + 1.0 / 60.0, 60});
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
  }
  // (a frame made with no link's target: still said with target=0.000)
  plain_frame(&s, 76);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  for (int i = 0; i < 2000 && atomic_load(&frame_trace_test_lines) - lines0 < 4; i++) {
    main_queue_run();
    usleep(1000);
  }
  usleep(50000);
  main_queue_run();
  int said = atomic_load(&frame_trace_test_lines) - lines0;
  CHECK(said == 4);
  CHECK(frame_trace_said("invar.trace presented wid=0 "));
  CHECK(frame_trace_said("target=0.000"));
  // a display that tells no showing: said all the same, by the handler's call
  frame_trace_presented(2, 7, 0, 1.020, 1.000);
  CHECK(atomic_load(&frame_trace_test_lines) - lines0 == 5);
  CHECK(frame_trace_said("wid=2 fid=7 presented=0 target=1000.000 told=1020.000 told_delta=20.000"));
  // one that does: its showing against the target, as before
  frame_trace_presented(2, 8, 1.010, 1.020, 1.000);
  CHECK(frame_trace_said("wid=2 fid=8 presented=1010.000 target=1000.000 delta=10.000"));
  // no display link target (target <= 0): still said, with target=0.000
  frame_trace_presented(2, 9, 0, 1.020, 0);
  CHECK(frame_trace_said("wid=2 fid=9 presented=0 target=0.000 told=1020.000"));
  frame_trace_presented(2, 10, 1.010, 1.020, 0);
  CHECK(frame_trace_said("wid=2 fid=10 presented=1010.000 target=0.000"));
  // trace off: no line said even with target=0
  atomic_store(&frame_trace, 0);
  int lines_off = atomic_load(&frame_trace_test_lines);
  plain_frame(&s, 80);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  usleep(50000);
  main_queue_run();
  CHECK(atomic_load(&frame_trace_test_lines) == lines_off);
  atomic_store(&frame_trace, trace_was);
  if (failed == f0) printf("apple_render_batch_test: frame trace presented ok\n");
}

static void test_presented_receipt(CAMetalLayer *layer, CAMetalLayer *layer2) {
  int f0 = failed;
  mb_render_use(0);
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  glass_free();
  mb_render_adaptive_reset();
  mb_render_set_presented_hook(receipt_hook);
  Scene s = {.W = 400, .H = 300};
  // (window 1, an embedded surface's slot: wid 0 never carries one)
  mb_render_use(1);
  mb_render_init(layer2);
  mb_render_set_size(400, 300, 2);
  // 1. presented: said once, with its window and ticket, on the main queue (never before it runs), once its commands
  // completed
  plain_frame(&s, 20);
  mb_render_present_receipt(s.d, s.n, 1, 1, 1, 11);
  present_drain();
  CHECK(receipt_n == 0);
  main_queue_run();
  CHECK(receipt_n == 1 && receipt_wid == 1 && receipt_t == 11);
  // 2. the same frame again: let go of as the one shown with none, presented and said with one (an unchanged first
  // frame after the ask)
  int drawn0 = present_drawn;
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  CHECK(present_drawn == drawn0);
  mb_render_present_receipt(s.d, s.n, 1, 1, 1, 12);
  present_drain();
  CHECK(present_drawn == drawn0 + 1);
  main_queue_run();
  CHECK(receipt_n == 2 && receipt_t == 12);
  // 2b. receipt frames drawn in part (the canvas: only the rect said changed drawn, the rest kept) are the frame: each
  // compared byte for byte with the same frame drawn cold and whole (read_last). One that changes a rect, then the same
  // frame again with a rect said changed but nothing changed (a receipt's frame is never let go of as the one shown).
  {
    receipt_n = 0;
    plain_frame(&s, 40);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
    plain_frame(&s, 44);
    mb_host_render_dirty(40, 200, 30, 20);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
    CHECK(rw->cv && rw->cv_ok);
    for (int k = 0; k < 2; k++) {
      if (k == 0) plain_frame(&s, 48);
      mb_host_render_dirty(44, 200, 30, 20);
      int partial0 = (int)rw->said.n, whole0 = rw->said.whole;
      mb_render_present_receipt(s.d, s.n, 1, 1, 1, 21 + k);
      present_drain();
      int cw = 0, ch = 0, lw = 0, lh = 0;
      uint8_t *drawn = read_texture(rw->cv, &cw, &ch);
      uint8_t *cold = read_last(&lw, &lh);
      int same = drawn && cold && cw == lw && ch == lh && memcmp(drawn, cold, (size_t)cw * ch * 4) == 0;
      if (!same)
        fprintf(stderr, "apple_render_batch_test: receipt partial frame %d differs from cold (%dx%d vs %dx%d)\n", k, cw,
                ch, lw, lh);
      CHECK(partial0 == 1 && !whole0 && rw->cv_ok && same);
      free(drawn);
      free(cold);
    }
    main_queue_run();
    CHECK(receipt_n == 2);
  }
  // 3. continuous frames handed over while the queue is held: each replaced before drawn, the one drawn said once
  receipt_n = 0;
  dispatch_semaphore_t gate = dispatch_semaphore_create(0);
  dispatch_async(present_q, ^{
    dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
  });
  for (int k = 0; k < 3; k++) {
    plain_frame(&s, 60 + 40 * k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present_receipt(s.d, s.n, 1, 1, 1, 13);
  }
  dispatch_semaphore_signal(gate);
  present_drain();
  main_queue_run();
  CHECK(receipt_n == 1 && receipt_t == 13);
  // 4. one with a receipt replaced by one without (built once it was withdrawn): none said
  receipt_n = 0;
  gate = dispatch_semaphore_create(0);
  dispatch_async(present_q, ^{
    dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
  });
  plain_frame(&s, 200);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present_receipt(s.d, s.n, 1, 1, 1, 14);
  plain_frame(&s, 240);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  dispatch_semaphore_signal(gate);
  present_drain();
  main_queue_run();
  CHECK(receipt_n == 0);
  // 5. in the background: nothing drawn, none said; the frame after, presented, says it
  mb_render_background();
  plain_frame(&s, 280);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present_receipt(s.d, s.n, 1, 1, 1, 15);
  present_drain();
  main_queue_run();
  CHECK(receipt_n == 0);
  mb_render_foreground();
  mb_render_use(1);
  plain_frame(&s, 300);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present_receipt(s.d, s.n, 1, 1, 1, 15);
  present_drain();
  main_queue_run();
  CHECK(receipt_n == 1 && receipt_t == 15);
  // 5b. its command buffer failed (a GPU error, as its completed handler finds it): none said; the frame drawn during
  // the failure's back-off is dropped (no drawable asked for): none said; the frame after the back-off says it.
  receipt_n = 0;
  int backoff_base = gpu_backoff_base_ms;
  gpu_backoff_base_ms = 1500;  // (long enough to draw a frame inside it on a loaded machine)
  atomic_store(&mb_test_cb_fail, 1);
  plain_frame(&s, 310);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present_receipt(s.d, s.n, 1, 1, 1, 17);
  main_queue_run();
  CHECK(receipt_n == 0 && atomic_load(&mb_test_cb_fail) == 0);
  CHECK(atomic_load(&rw->gpu_backoff_until_us) > (uint64_t)(CACurrentMediaTime() * 1e6));
  int dropped0 = (int)atomic_load(&present_dropped);
  plain_frame(&s, 311);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present_receipt(s.d, s.n, 1, 1, 1, 17);
  main_queue_run();
  CHECK((int)atomic_load(&present_dropped) > dropped0 && receipt_n == 0);
  while (atomic_load(&rw->gpu_backoff_until_us) > (uint64_t)(CACurrentMediaTime() * 1e6)) usleep(5000);
  plain_frame(&s, 312);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present_receipt(s.d, s.n, 1, 1, 1, 17);
  main_queue_run();
  CHECK(receipt_n == 1 && receipt_t == 17);
  gpu_backoff_base_ms = backoff_base;
  // 5c. no room for its floats (memory out): nothing drawn, none said; with a receipt (only then) its frame asked again
  // after a back-off (gpu_schedule_retry), told by window (the retry hook) as it comes due; that frame says it
  {
    double end = CACurrentMediaTime() + 5.0;
    while (gpu_retry_state[1].due_us != 0 && CACurrentMediaTime() < end)
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    CHECK(gpu_retry_state[1].due_us == 0);
    mb_render_set_retry_hook(retry_hook_count);
    retry_hook_n = 0;
    receipt_n = 0;
    test_fail_next_room = 1;
    next_cap = 0;
    plain_frame(&s, 316);
    mb_render_present(s.d, s.n, 1, 1, 1);
    CHECK(gpu_retry_state[1].due_us == 0);
    next_cap = 0;
    mb_render_present_receipt(s.d, s.n, 1, 1, 1, 19);
    test_fail_next_room = 0;
    CHECK(gpu_retry_state[1].due_us != 0);
    main_queue_run();
    CHECK(receipt_n == 0);
    end = CACurrentMediaTime() + 5.0;
    while (retry_hook_n == 0 && CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    CHECK(retry_hook_n == 1 && retry_hook_wid == 1);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present_receipt(s.d, s.n, 1, 1, 1, 19);
    main_queue_run();
    CHECK(receipt_n == 1 && receipt_t == 19);
    // 5d. no drawable (nextDrawable timed out, as on a loaded runner): its commands complete but none said; its frame
    // asked again after a back-off (gpu_schedule_retry), told by window as it comes due; that frame says it, once
    end = CACurrentMediaTime() + 5.0;
    while (gpu_retry_state[1].due_us != 0 && CACurrentMediaTime() < end)
      CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    CHECK(gpu_retry_state[1].due_us == 0);
    retry_hook_n = 0;
    receipt_n = 0;
    atomic_store(&mb_test_no_drawable, 1);
    plain_frame(&s, 318);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present_receipt(s.d, s.n, 1, 1, 1, 23);
    present_drain();
    CHECK(atomic_load(&mb_test_no_drawable) == 0 && gpu_retry_state[1].due_us != 0);
    main_queue_run();
    CHECK(receipt_n == 0);
    end = CACurrentMediaTime() + 5.0;
    while (retry_hook_n == 0 && CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
    CHECK(retry_hook_n == 1 && retry_hook_wid == 1);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present_receipt(s.d, s.n, 1, 1, 1, 23);
    main_queue_run();
    CHECK(receipt_n == 1 && receipt_t == 23);
    mb_render_set_retry_hook(NULL);
  }
  // 6. presented, its commands completed (its completed handler run, its word queued for the main queue), then the
  // window let go of before the main queue runs: none said (the epoch looked at again on the main queue)
  receipt_n = 0;
  plain_frame(&s, 320);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present_receipt(s.d, s.n, 1, 1, 1, 16);
  present_drain();
  {
    id<MTLCommandBuffer> last = [queue commandBuffer];
    [last commit];
    [last waitUntilCompleted];
    usleep(20000);
  }
  mb_render_forget(1);
  main_queue_run();
  CHECK(receipt_n == 0);
  mb_render_set_presented_hook(NULL);
  mb_render_use(0);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: presented_receipt ok\n");
}

// A window let go of (mb_render_forget) while the presenting queue is busy with another window's frame (one waiting
// for a drawable or encoding): it returns at once, never waiting for the queue; the frame it handed over and not yet
// drawn is taken back (its job, still queued, draws nothing of it); what the screen did with its frames is let go of
// on the queue after; and a window given its slot at once has its frames drawn and kept after that, never before.
static dispatch_semaphore_t forget_busy_entered, forget_busy_gate;
static atomic_int forget_busy_released;

// (window `wid`'s frame waiting and whether its job is queued, read as the main thread hands them: under present_mu)
static void pending_of(int wid, int *has, int *queued) {
  os_unfair_lock_lock(&present_mu);
  *has = render_wins[wid].pending != nil;
  *queued = render_wins[wid].queued;
  os_unfair_lock_unlock(&present_mu);
}

// Window 1 shown, a few frames at 120 Hz kept for what the screen does with them (none said: no handler).
static int forget_test_show_w1(CAMetalLayer *layer2, Scene *s, int frames, double x0) {
  mb_render_use(1);
  mb_render_init(layer2);
  mb_render_set_size(400, 300, 2);
  for (int k = 0; k < frames; k++) {
    mb_render_frame_motion(1, 1.0 / 120.0, 120, k > 0, 0, 0, (MBFrameLink){0});
    plain_frame(s, x0 + 10 * k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s->d, s->n, 1, 1, 1);
  }
  present_drain();
  return ps_test_count(1);
}

// The queue held by a frame of window `drawing` "waiting for a drawable" (present_drawing_wid, as present_job sets
// it): till forget_busy_gate is signalled (at most `hold_s`), or for `hold_s` alone where `timed` (no gate).
static void forget_test_hold_queue(int drawing, double hold_s, int timed) {
  forget_busy_entered = dispatch_semaphore_create(0);
  forget_busy_gate = dispatch_semaphore_create(0);
  atomic_store(&forget_busy_released, 0);
  dispatch_semaphore_t entered = forget_busy_entered, gate = forget_busy_gate;
  dispatch_async(present_q, ^{
    os_unfair_lock_lock(&present_mu);
    present_drawing_wid = drawing;
    os_unfair_lock_unlock(&present_mu);
    dispatch_semaphore_signal(entered);
    long timed_out = 0;
    if (timed) usleep((useconds_t)(hold_s * 1e6));
    else timed_out = dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(hold_s * NSEC_PER_SEC)));
    os_unfair_lock_lock(&present_mu);
    present_drawing_wid = -1;
    os_unfair_lock_unlock(&present_mu);
    atomic_store(&forget_busy_released, timed_out ? 2 : 1);
  });
  CHECK(dispatch_semaphore_wait(entered, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
}

static void test_forget_busy_queue(CAMetalLayer *layer, CAMetalLayer *layer2) {
  int f0 = failed;
  Scene s = {.W = 400, .H = 300};
  double out[MB_PS_OUT_SLOTS];
  int has = 0, queued = 0;
  ps_test_no_handler = 1;
  mb_render_use(0);
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  int kept_old = forget_test_show_w1(layer2, &s, 2, 20);
  if (kept_old < 1) fprintf(stderr, "forget_busy_queue: kept_old=%d\n", kept_old);
  CHECK(kept_old >= 1);
  // the queue held by window 0's frame (10 s at most: a forget that waited for the queue fails the test, never hangs
  // it; nothing the queue touches is read unless it is still held, or after it is let go and drained)
  forget_test_hold_queue(0, 10.0, 0);
  // window 1 hands a frame over: it waits behind window 0's
  int drawn0 = present_drawn;
  mb_render_frame_motion(1, 1.0 / 120.0, 120, 1, 0, 0, (MBFrameLink){0});
  plain_frame(&s, 60);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  pending_of(1, &has, &queued);
  CHECK(has && queued == 1);
  unsigned fep = atomic_load(&win_forget_epoch[1]);
  unsigned adep = atomic_load(&win_ad_rb_epoch[1]);
  // 1. let go of: at once, the queue still held
  double t0 = CACurrentMediaTime();
  mb_render_forget(1);
  double took = CACurrentMediaTime() - t0;
  int held = atomic_load(&forget_busy_released) == 0;
  CHECK(held);
  CHECK(took < 0.5);
  pending_of(1, &has, &queued);
  CHECK(!has && queued == 0 && render_wins[1].layer == nil);
  CHECK(render_wins[1].inst == NULL && render_wins[1].last_buf == nil);
  CHECK(atomic_load(&win_layer_id[1]) == 0);
  CHECK(atomic_load(&win_forget_epoch[1]) == fep + 1);
  CHECK(atomic_load(&win_ad_rb_epoch[1]) == adep + 1);
  // (what the screen did with its frames still kept: let go of on the queue, after what it holds)
  if (held) CHECK(win_ps[1].count == kept_old);
  // 2. the slot given to a new window at once, the queue still held: its frame handed over waits behind the letting go
  mb_render_use(1);
  mb_render_init(layer2);
  mb_render_set_size(400, 300, 2);
  mb_render_frame_motion(1, 1.0 / 120.0, 120, 0, 0, 0, (MBFrameLink){0});
  plain_frame(&s, 100);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(atomic_load(&forget_busy_released) == 0);
  // 3. the queue let go (always, then drained): the old window's frame never drawn (its job, still queued, takes the
  // new window's frame after the old frames are let go of), the new window's frame drawn once and alone kept
  dispatch_semaphore_signal(forget_busy_gate);
  present_drain();
  CHECK(atomic_load(&forget_busy_released) == 1);
  CHECK(present_drawn == drawn0 + 1);
  CHECK(ps_test_count(1) == 1);
  os_unfair_lock_lock(&present_mu);
  CHECK(present_drawing_wid == -1 && win_wind_owed[1] == 0);
  os_unfair_lock_unlock(&present_mu);
  // 4. a window let go of with nothing kept and the queue idle: its table cleared after
  mb_render_forget(1);
  present_drain();
  CHECK(ps_test_count(1) == 0);
  for (int k = 0; k < MB_PS_SLOTS; k++) CHECK(atomic_load(&win_ps_said[1].frame[k]) == -1);
  // 5. the queue drawing window 1's own frame (present_drawing_wid 1, for 200 ms): its letting go waits for it
  forget_test_show_w1(layer2, &s, 1, 140);
  forget_test_hold_queue(1, 0.2, 1);
  t0 = CACurrentMediaTime();
  mb_render_forget(1);
  took = CACurrentMediaTime() - t0;
  CHECK(atomic_load(&forget_busy_released) == 1);
  CHECK(took >= 0.1);
  present_drain();
  CHECK(ps_test_count(1) == 0);
  mb_render_use(0);
  ps_next_clear(&render_wins[0]);
  ps_test_no_handler = 0;
  mb_host_present_sample(out);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: forget_busy_queue ok\n");
}

// A job queued for window 1 before it was let go of, run after the slot was given to a new window whose frame waits:
// it takes what the window before owes and that frame in one hold of the lock, so the frames of the window before are
// let go of before the new frame is drawn and kept (never the new one wound down after it), drawn once.
static dispatch_semaphore_t job_gate_at, job_gate_go;
static atomic_int job_gate_armed;
static void job_gate(int wid) {
  if (wid != 1 || !atomic_exchange(&job_gate_armed, 0)) return;
  dispatch_semaphore_signal(job_gate_at);
  dispatch_semaphore_wait(job_gate_go, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
}

static void test_forget_stale_job(CAMetalLayer *layer, CAMetalLayer *layer2) {
  int f0 = failed;
  Scene s = {.W = 400, .H = 300};
  double out[MB_PS_OUT_SLOTS];
  ps_test_no_handler = 1;
  mb_render_use(0);
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  int kept_old = forget_test_show_w1(layer2, &s, 2, 30);
  CHECK(kept_old >= 1);
  job_gate_at = dispatch_semaphore_create(0);
  job_gate_go = dispatch_semaphore_create(0);
  atomic_store(&job_gate_armed, 1);
  present_job_test_gate = job_gate;
  // window 1's frame handed over: its job held as it begins, before it takes anything
  int drawn0 = present_drawn;
  mb_render_frame_motion(1, 1.0 / 120.0, 120, 1, 0, 0, (MBFrameLink){0});
  plain_frame(&s, 70);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(dispatch_semaphore_wait(job_gate_at, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
  // let go of (its frame not being drawn: no wait), the slot given at once to a new window that hands a frame over
  mb_render_forget(1);
  mb_render_use(1);
  mb_render_init(layer2);
  mb_render_set_size(400, 300, 2);
  mb_render_frame_motion(1, 1.0 / 120.0, 120, 0, 0, 0, (MBFrameLink){0});
  plain_frame(&s, 110);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  // (always let go, then drained, before anything the queue touches is read)
  dispatch_semaphore_signal(job_gate_go);
  present_drain();
  present_job_test_gate = NULL;
  atomic_store(&job_gate_armed, 0);
  // the old job drew the new window's frame, after the old frames were let go of: it alone kept, drawn once
  CHECK(present_drawn == drawn0 + 1);
  CHECK(ps_test_count(1) == 1);
  mb_render_forget(1);
  present_drain();
  CHECK(ps_test_count(1) == 0);
  mb_render_use(0);
  ps_next_clear(&render_wins[0]);
  ps_test_no_handler = 0;
  mb_host_present_sample(out);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: forget_stale_job ok\n");
}

static void test_texture_tables(void) {
  int f0 = failed;
  present_drain();
  const MBFrameTexTable *saved = at_texs;
  // An absent key and a captured nil stay missing even when both become available.
  const int base = 91000;
  float data[48 * MB_INST] = {0};
  for (int k = 0; k < 64; k++) {
    int n = k % 2 ? 24 : 8;
    __weak NSObject *weak = nil;
    @autoreleasepool {
      __attribute__((objc_precise_lifetime)) MBFrame *fr = [MBFrame new];
      NSObject *token = [NSObject new];
      weak = token;
      for (int i = 0; i < n; i++) {
        data[i * MB_INST + 5] = data[(i + n) * MB_INST + 5] = 4;
        data[i * MB_INST + 20] = data[(i + n) * MB_INST + 20] = MB_LAYER_TEX + base + i;
        if (i) CHECK(tex_set(&layer_texs, base + i, token));
      }
      frame_texs(&fr->texs, data, n * 2);
      CHECK(fr->texs.n == (size_t)n && !!fr->texs.heap == (n > 8));
      CHECK(tex_find(&fr->texs, MB_LAYER_TEX + base));
      CHECK(tex_set(&layer_texs, base, stand_tex));
      CHECK(tex_set(&layer_texs, base + n, stand_tex));
      CHECK(layer_tex_of(base) && layer_tex_of(base + n));
      at_texs = &fr->texs;
      CHECK(!tex_of(MB_LAYER_TEX + base) && !tex_of(MB_LAYER_TEX + base + n));
      for (int i = n; i >= 0; i--) tex_set(&layer_texs, base + i, nil);
      token = nil;
      CHECK(weak != nil);
      for (int i = 1; i < n; i++) CHECK((id)tex_of(MB_LAYER_TEX + base + i) == weak);
      at_texs = saved;
    }
    CHECK(weak == nil);
  }

  MBCustomShader *a = [MBCustomShader new], *b = [MBCustomShader new];
  for (int i = 0; i < 32; i++) {
    int key = INT_MAX - ((i * 13) % 32) * 1009;
    CHECK(tex_set(&layer_texs, key, stand_tex));
    CHECK(tex_set(&custom_shaders, key, a));
  }
  for (int i = 0; i < 32; i++) {
    int key = INT_MAX - ((i * 7) % 32) * 1009;
    CHECK(layer_tex_of(key) == stand_tex && tex_get(&custom_shaders, key) == a);
    CHECK(tex_set(&layer_texs, key, test_dark_pic));
    CHECK(tex_set(&custom_shaders, key, b));
    CHECK(layer_tex_of(key) == test_dark_pic && tex_get(&custom_shaders, key) == b);
    tex_set(&layer_texs, key, nil);
    tex_set(&custom_shaders, key, nil);
    CHECK(!layer_tex_of(key) && !tex_get(&custom_shaders, key));
  }
  if (failed == f0) printf("apple_render_batch_test: texture_tables ok\n");
}

static void test_frame_texs_and_scan_fast_paths(void) {
  int f0 = failed;
  // 1. Plain rect/text frame (all b[20] <= 0): frame_texs leaves an empty table (zero allocation) and tex_of(0/-1) returns nil.
  Scene s = {.W = 400, .H = 300};
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 20, 20, 120, 24, 1, 0.1, 0.1, 0.1, 0);
  __attribute__((objc_precise_lifetime)) MBFrame *snapshot = [MBFrame new];
  frame_texs(&snapshot->texs, s.d, s.n);
  CHECK(snapshot->texs.n == 0 && !snapshot->texs.heap);
  const MBFrameTexTable *saved_texs = at_texs;
  at_texs = NULL;
  CHECK(tex_of(0) == nil);
  CHECK(tex_of(-1) == nil);
  int glass = -1, has_ad = -1, streams = -1, has_ext_tex = -1, has_veil = -1;
  mb_scan_frame_insts(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil);
  CHECK(glass == 0 && has_ad == 0 && streams == 0 && has_ext_tex == 0 && has_veil == 0);

  // Gradient offsets and shadow arrows neither allocate a table nor request a capture.
  add(&s, 5, 5, 10, 10, 11, 1, 1, 1, MB_LAYER_TEX + 2);
  add(&s, 5, 5, 10, 10, 11, 1, 1, 1, -1);
  add(&s, 5, 5, 10, 10, 2, 1, 1, 1, -3);
  frame_texs(&snapshot->texs, s.d, s.n);
  CHECK(snapshot->texs.n == 0 && !snapshot->texs.heap);
  CHECK(mb_scan_frame_flags(s.d, s.n) == 0);

  // 2. Hole-only positive tid (kind == 9): skipped by frame_texs and has_ext_tex == 0.
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 10, 10, 100, 80, 9, 0, 0, 0, 99);
  frame_texs(&snapshot->texs, s.d, s.n);
  CHECK(snapshot->texs.n == 0 && !snapshot->texs.heap);
  mb_scan_frame_insts(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil);
  CHECK(glass == 0 && has_ad == 0 && streams == 0 && has_ext_tex == 0 && has_veil == 0);

  // 3. Mixed frame: image, video stream, offscreen layer, hole (ignored), and adaptive liquid glass.
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 10, 10, 80, 80, 4, 1, 1, 1, 7);
  add(&s, 100, 10, 80, 80, 4, 1, 1, 1, MB_STREAM_TEX + 3);
  add(&s, 200, 10, 80, 80, 4, 1, 1, 1, MB_LAYER_TEX + 2);
  add(&s, 290, 10, 80, 80, 9, 0, 0, 0, 99);
  liquid(&s, 20, 120, 160, 44, 2.0, 0.4, -1);
  mb_scan_frame_insts(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil);
  CHECK(glass == 1 && has_ad == 1 && streams == 1 && has_ext_tex == 1 && has_veil == 0);
  MBFrameTexTable *d = &snapshot->texs;
  frame_texs(d, s.d, s.n);
  CHECK(d != NULL);
  CHECK(d->n == 3 && !d->heap);
  CHECK(tex_find(d, 7));
  CHECK(tex_find(d, MB_STREAM_TEX + 3));
  CHECK(tex_find(d, MB_LAYER_TEX + 2));
  CHECK(!tex_find(d, 99));
  CHECK(!tex_find(d, -1));
  CHECK(!tex_find(d, 0));
  // With a snapshot, tex_of(0) and tex_of(-1) still short-circuit to nil.
  at_texs = d;
  CHECK(tex_of(0) == nil);
  CHECK(tex_of(-1) == nil);
  at_texs = saved_texs;

  // 4. Offscreen layer without video stream + non-adaptive frosted glass: streams == 0, has_ad == 0, glass == 1, has_ext_tex == 1.
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 10, 10, 80, 80, 4, 1, 1, 1, MB_LAYER_TEX + 5);
  frosted(&s, 100, 10, 100, 60, 4.0, -2);
  mb_scan_frame_insts(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil);
  CHECK(glass == 1 && has_ad == 0 && streams == 0 && has_ext_tex == 1 && has_veil == 0);

  // 5. Veil detection: matches veil_assign ((kind == 2 || kind == 7) && b[23] < 0 && b[6] != 0).
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  float *v0 = add(&s, 20, 20, 80, 20, 7, 1, 1, 1, 0);
  v0[6] = 0.0f;
  v0[23] = -1.0f;
  mb_scan_frame_insts(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil);
  CHECK(has_veil == 0);
  v0[6] = 1.0f;
  v0[23] = 0.0f;
  mb_scan_frame_insts(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil);
  CHECK(has_veil == 0);
  v0[23] = -1.0f;
  mb_scan_frame_insts(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil);
  CHECK(has_veil == 1);
  // kind == 2 with b[23] < 0 && b[6] != 0 also sets has_veil == 1.
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  float *v2 = add(&s, 20, 20, 80, 20, 2, 1, 1, 1, 0);
  v2[6] = 2.0f;
  v2[23] = -0.5f;
  mb_scan_frame_insts(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil);
  CHECK(has_veil == 1);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: frame_texs_and_scan_fast_paths ok\n");
}

// Wave 8: next_room grows geometrically (a frame a few instances longer than the last, frame after frame: one realloc,
// not one each), still asking one realloc only and leaving next_inst as it was where that fails.
static void test_next_room_geometric(void) {
  int f0 = failed;
  const size_t isz = MB_INST * sizeof(float);
  float *saved = next_inst;
  size_t saved_cap = next_cap;
  next_inst = NULL;
  next_cap = 0;
  // 100 → 250 instances, one more each frame: one realloc (256 instances at least)
  long r0 = test_next_room_reallocs;
  for (int32_t c = 100; c <= 250; c++) CHECK(next_room(c) != NULL);
  CHECK(test_next_room_reallocs - r0 <= 1);
  CHECK(test_next_room_reallocs - r0 == 1);
  CHECK(next_cap == 256 * isz);
  // past it: twice what it held, and the counts up to that none more
  size_t cap1 = next_cap;
  long r1 = test_next_room_reallocs;
  CHECK(next_room((int32_t)(cap1 / isz) + 1) != NULL);
  CHECK(test_next_room_reallocs == r1 + 1 && next_cap == cap1 * 2);
  for (int32_t c = (int32_t)(cap1 / isz) + 1; c <= (int32_t)(next_cap / isz); c++) CHECK(next_room(c) != NULL);
  CHECK(test_next_room_reallocs == r1 + 1);
  // a jump past twice as much: a quarter more than asked
  int32_t big = (int32_t)(next_cap / isz) * 3;
  size_t need = (size_t)big * isz;
  CHECK(next_room(big) != NULL);
  CHECK(test_next_room_reallocs == r1 + 2 && next_cap == need + need / 4);
  // memory out: one realloc asked, NULL, next_inst and next_cap as they were
  float *was = next_inst;
  size_t was_cap = next_cap;
  test_fail_next_room = 1;
  long r2 = test_next_room_reallocs;
  CHECK(next_room((int32_t)(was_cap / isz) + 1) == NULL);
  CHECK(test_next_room_reallocs == r2 + 1);
  CHECK(next_inst == was && next_cap == was_cap);
  test_fail_next_room = 0;
  // (what fits still given, nothing asked)
  CHECK(next_room((int32_t)(was_cap / isz)) == was && test_next_room_reallocs == r2 + 1);
  free(next_inst);
  next_inst = saved;
  next_cap = saved_cap;
  if (failed == f0) printf("apple_render_batch_test: next_room_geometric ok\n");
}

// Wave 8: the frame's one scan finds holes (kind 9) with the other flags, never stopping early on the five before a
// hole further on; the views' frosts worked out (glass_through) only for a frame with a hole, let go of once by the
// first frame without one, nothing asked of the views by frames without one after.
static void test_scan_holes_and_frost(CAMetalLayer *layer) {
  int f0 = failed;
  Scene s = {.W = 400, .H = 300};
  int glass = -1, has_ad = -1, streams = -1, has_ext_tex = -1, has_veil = -1, has_hole = -1;
  // 1. all five flags met by the instances before a hole, the hole last
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 10, 10, 80, 80, 4, 1, 1, 1, 7);
  add(&s, 100, 10, 80, 80, 4, 1, 1, 1, MB_STREAM_TEX + 3);
  liquid(&s, 20, 120, 160, 44, 2.0, 0.4, -1);
  float *v = add(&s, 20, 200, 80, 20, 7, 1, 1, 1, 0);
  v[6] = 1.0f;
  v[23] = -1.0f;
  add(&s, 290, 10, 80, 80, 9, 0, 0, 0, MB_VIEW_TEX + 3);
  mb_scan_frame_insts_full(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil, &has_hole);
  CHECK(glass == 1 && has_ad == 1 && streams == 1 && has_ext_tex == 1 && has_veil == 1 && has_hole == 1);
  // (the seven-argument scan the same five, stopping where it may)
  glass = has_ad = streams = has_ext_tex = has_veil = -1;
  mb_scan_frame_insts(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil);
  CHECK(glass == 1 && has_ad == 1 && streams == 1 && has_ext_tex == 1 && has_veil == 1);
  // 2. the same without its hole: none
  has_hole = -1;
  mb_scan_frame_insts_full(s.d, s.n - 1, &glass, &has_ad, &streams, &has_ext_tex, &has_veil, &has_hole);
  CHECK(glass == 1 && has_ad == 1 && streams == 1 && has_ext_tex == 1 && has_veil == 1 && has_hole == 0);
  // 3. a hole alone: a hole, no texture of its own, nothing else
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 10, 10, 100, 80, 9, 0, 0, 0, 99);
  mb_scan_frame_insts_full(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil, &has_hole);
  CHECK(glass == 0 && has_ad == 0 && streams == 0 && has_ext_tex == 0 && has_veil == 0 && has_hole == 1);
  // (no out_has_hole: the others as they are)
  mb_scan_frame_insts_full(s.d, s.n, &glass, &has_ad, &streams, &has_ext_tex, &has_veil, NULL);
  CHECK(glass == 0 && has_ad == 0 && streams == 0 && has_ext_tex == 0 && has_veil == 0);

  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  present_drain();
  // 4. frosted glass over a hole: the views told its frost, the window's frosts noted
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 40, 60, 200, 120, 9, 0, 0, 0, MB_VIEW_TEX + 3);
  frosted(&s, 60, 80, 120, 40, 8, -1);
  rw->had_frost = 0;
  int c0 = test_views_frost_calls;
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(test_views_frost_calls == c0 + 1 && test_views_frost_last_n == 1 && rw->had_frost == 1);
  // (no glass over it: the views told none, none noted)
  s.n = 2;
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(test_views_frost_calls == c0 + 2 && test_views_frost_last_n == 0 && rw->had_frost == 0);
  through_n = 0;
  // 4b. multiple holes out of vid order: full-window glass takes max intersecting vid,
  // local glass takes only the intersecting hole, non-intersecting glass emits no empty frost,
  // and > MB_HOLES overflow falls back conservatively to max overflow vid.
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 200, 0, 200, 300, 9, 0, 0, 0, MB_VIEW_TEX + 2);
  add(&s, 0, 0, 150, 300, 9, 0, 0, 0, MB_VIEW_TEX + 1);
  frosted(&s, 0, 0, 400, 300, 12, -1);
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(test_views_frost_last_n == 1 && (int32_t)test_views_frost_last[15] == 2);
  through_n = 0;

  // Local glass intersecting only vid=1 must pick vid=1 (not jump over vid=2).
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 200, 0, 200, 300, 9, 0, 0, 0, MB_VIEW_TEX + 2);
  add(&s, 0, 0, 150, 300, 9, 0, 0, 0, MB_VIEW_TEX + 1);
  frosted(&s, 10, 20, 120, 60, 4, -1);
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(test_views_frost_last_n == 1 && (int32_t)test_views_frost_last[15] == 1);
  through_n = 0;

  // Local glass intersecting only vid=2 must pick vid=2.
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 200, 0, 200, 300, 9, 0, 0, 0, MB_VIEW_TEX + 2);
  add(&s, 0, 0, 150, 300, 9, 0, 0, 0, MB_VIEW_TEX + 1);
  frosted(&s, 220, 20, 140, 60, 4, -1);
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(test_views_frost_last_n == 1 && (int32_t)test_views_frost_last[15] == 2);
  through_n = 0;

  // Two glass instances sharing the same tid: the non-intersecting one emits no empty frost.
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 0, 0, 100, 100, 9, 0, 0, 0, MB_VIEW_TEX + 1);
  frosted(&s, 10, 10, 60, 60, 4, -1);
  frosted(&s, 320, 220, 60, 60, 4, -1);
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(test_views_frost_last_n == 1 && (int32_t)test_views_frost_last[15] == 1);
  through_n = 0;

  // Overflow past MB_HOLES falls back conservatively to the max overflow vid.
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  for (int h = 0; h < MB_HOLES; h++) add(&s, 0, 0, 10, 10, 9, 0, 0, 0, MB_VIEW_TEX + h + 1);
  add(&s, 300, 0, 40, 40, 9, 0, 0, 0, MB_VIEW_TEX + 50);
  add(&s, 340, 0, 40, 40, 9, 0, 0, 0, MB_VIEW_TEX + 12);
  frosted(&s, 0, 0, 400, 300, 12, -1);
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(test_views_frost_last_n == 1 && (int32_t)test_views_frost_last[15] == 50);
  through_n = 0;

  // Non-positive view id holes do not mark glass through or emit frosts.
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 0, 0, 120, 120, 9, 0, 0, 0, 99);
  frosted(&s, 10, 10, 80, 80, 8, -1);
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(through_n == 0 && test_views_frost_last_n == 0);
  through_n = 0;

  // Raised smaller-vid view (VIEWSTACK: vid=3 painted first at z=3, vid=2 raised after it at z=4)
  // selects vid=2 (highest z) rather than vid=3 (highest vid), unmounted holes (z <= 0) are ignored,
  // and > MB_HOLES overflow checks exact intersection instead of marking distant glasses through.
  int prev_frost_able = test_views_frost_able;
  test_views_frost_able = 1;
  test_views_z[3] = 3;
  test_views_z[2] = 4;
  test_views_z[9] = -1;
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 40, 20, 320, 100, 9, 0, 0, 0, MB_VIEW_TEX + 3);
  add(&s, 40, 160, 320, 100, 9, 0, 0, 0, MB_VIEW_TEX + 2);
  add(&s, 0, 0, 400, 300, 9, 0, 0, 0, MB_VIEW_TEX + 9);
  frosted(&s, 0, 0, 400, 300, 12, -1);
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(through_n == 1 && is_through(-1) && test_views_frost_last_n == 1 && (int32_t)test_views_frost_last[15] == 2);
  through_n = 0;

  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 0, 0, 120, 120, 9, 0, 0, 0, MB_VIEW_TEX + 9);
  frosted(&s, 10, 10, 80, 80, 8, -1);
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(through_n == 0 && test_views_frost_last_n == 0);
  through_n = 0;

  // Past MB_HOLES (33 distant holes at top-left + 1 intersecting hole vid=60 at bottom-right + 1 unmounted intersecting hole vid=9):
  // 16 distant non-intersecting glasses (tid=-2) must emit zero frosts and never evict the real intersecting glass (tid=-1).
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  for (int h = 0; h < MB_HOLES + 1; h++) add(&s, 0, 0, 10, 10, 9, 0, 0, 0, MB_VIEW_TEX + 10 + h);
  add(&s, 300, 220, 60, 60, 9, 0, 0, 0, MB_VIEW_TEX + 60);
  add(&s, 120, 120, 80, 80, 9, 0, 0, 0, MB_VIEW_TEX + 9);
  for (int g = 0; g < MB_FROSTS; g++) frosted(&s, 130, 130, 40, 40, 4, -2);
  frosted(&s, 305, 225, 50, 50, 4, -1);
  CHECK(glass_through(s.d, s.n) == 1);
  CHECK(!is_through(-2) && is_through(-1) && through_n == 1);
  CHECK(test_views_frost_last_n == 1 && (int32_t)test_views_frost_last[15] == 60);
  test_views_frost_able = prev_frost_able;
  memset(test_views_z, 0, sizeof test_views_z);
  through_n = 0;
  // 5. frames with no hole: the frosts the last frame told let go of once, nothing asked after
  rw->had_frost = 1;
  int c1 = test_views_frost_calls;
  plain_frame(&s, 20);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(test_views_frost_calls == c1 + 1 && test_views_frost_last_n == 0 && rw->had_frost == 0);
  CHECK(through_n == 0);
  for (int i = 0; i < 3; i++) {
    plain_frame(&s, 40 + i * 20);
    mb_host_render_dirty(0, 190, 400, 40);
    mb_render_present(s.d, s.n, 1, 1, 1);
  }
  CHECK(test_views_frost_calls == c1 + 1 && rw->had_frost == 0 && through_n == 0);
  present_drain();

  // 6. non-progressive kind == 5 frosted glass with in_through == 1 over a hole: runs Pass 1 destination-out so sharp
  //    canvas overlays drawn over or near the hole are erased into the blur rather than ghosting sharp underneath,
  //    legalizes premultiplied alpha under saturation > 1, keeps empty transparent hole pixels strictly zero across
  //    positive and negative dither phases, and matches true sub-canvas partial-scissor redraw pixel-for-pixel.
  test_views_frost_able = 1;
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 1.0, 1.0, 1.0, 0);
  add(&s, 60, 50, 280, 200, 9, 0, 0, 0, MB_VIEW_TEX + 2);
  add(&s, 110, 180, 180, 36, 0, 1.0, 0.0, 0.0, 0);         // sharp red control bar over the hole
  float *veil = frosted(&s, 90, 60, 220, 180, 12, -1);     // sub-canvas clear frosted glass (ta == 0, sat == 1.5)
  veil[6] = 1.5f;
  veil[8] = veil[9] = veil[10] = 0.0f;
  veil[11] = 0.0f;
  veil[12] = veil[13] = veil[14] = 0.0f;
  glass_forget();
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  int cw = 0, ch = 0;
  uint8_t *whole = read_texture(canvas, &cw, &ch);
  CHECK(whole != NULL && cw == 800 && ch == 600);
  if (whole && cw == 800 && ch == 600) {
    // Deep inside empty hole (x=198..201pt, y=98..101pt -> px 396..403, 196..203, >36pt from borders and bar):
    // every dither phase stays exact premul zero.
    int empty_nonzero = 0;
    for (int py = 196; py < 204; py++) {
      for (int px = 396; px < 404; px++) {
        size_t at = ((size_t)py * (size_t)cw + (size_t)px) * 4;
        if (whole[at + 0] | whole[at + 1] | whole[at + 2] | whole[at + 3]) empty_nonzero++;
      }
    }
    CHECK(empty_nonzero == 0);
    // Across the red bar's former razor-sharp top edge (y=180pt -> py 359 vs 360 at px 400): destination-out erased
    // the sharp dst_0 edge (step <= 12 instead of > 100) and saturation=1.5 keeps premul R <= A (on baseline R=174 > A=125).
    size_t edge_above = ((size_t)359 * (size_t)cw + 400) * 4;
    size_t edge_below = ((size_t)360 * (size_t)cw + 400) * 4;
    int r_above = whole[edge_above + 2], a_above = whole[edge_above + 3];
    int r_below = whole[edge_below + 2], a_below = whole[edge_below + 3];
    CHECK(r_above <= a_above && r_below <= a_below);
    CHECK(r_below > 20 && abs(r_below - r_above) <= 12);
    // Perturb the bar, then partial-redraw back with a sub-canvas scissor and verify pixel-for-pixel equality.
    s.d[2 * MB_INST + 8] = 0.0f;
    s.d[2 * MB_INST + 9] = 1.0f;
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
    s.d[2 * MB_INST + 8] = 1.0f;
    s.d[2 * MB_INST + 9] = 0.0f;
    mb_host_render_dirty(105, 175, 190, 46);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
    CHECK(sc.width > 0 && sc.height > 0 && sc.width < (NSUInteger)cw && sc.height < (NSUInteger)ch);
    int pw = 0, ph = 0;
    uint8_t *parts = read_texture(canvas, &pw, &ph);
    CHECK(parts != NULL && pw == cw && ph == ch && memcmp(whole, parts, (size_t)cw * (size_t)ch * 4) == 0);
    free(parts);
  }
  free(whole);
  test_views_frost_able = 0;
  through_n = 0;
  rw->had_frost = 0;
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: scan_holes_and_frost ok\n");
}

@interface MockNilDrawableLayer : CAMetalLayer
@end
@implementation MockNilDrawableLayer
- (id<CAMetalDrawable>)nextDrawable {
  return nil;
}
@end

// A layer whose next nextDrawable, once armed, says it was entered and holds there till let go of (10 s at most), then
// hands out a real drawable: the presenting queue's wait for a drawable made to last as long as the test needs to look
// at it, never left to how soon a loaded machine's swapchain gives one back.
@interface MockBlockingDrawableLayer : CAMetalLayer {
@public
  atomic_int block_next;
  dispatch_semaphore_t entered;
  dispatch_semaphore_t let_go;
}
@end
@implementation MockBlockingDrawableLayer
- (id<CAMetalDrawable>)nextDrawable {
  if (atomic_exchange(&block_next, 0)) {
    if (entered) dispatch_semaphore_signal(entered);
    if (let_go) dispatch_semaphore_wait(let_go, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
  }
  return [super nextDrawable];
}
@end

// Start both canvases with the same retained pixels. Compare each update to the unfiltered
// upload and the normal damage planner, including instances that depend on adjacent rows.
static void test_partial_ring(id<MTLTexture> ref) {
  Scene s = {.W = 320, .H = 240};
  for (int i = 0; i < 1500; i++)
    add(&s, 6 * (i % 50), 8 * (i / 50), 5, 7, 0, 0.2, 0.4, 0.7, 0);
  MBFrame *fr = [MBFrame new];
  fr->w = 320; fr->h = 240; fr->scale = 2;
  fr->tw = 640; fr->th = 480;
  fr->bg[0] = fr->bg[1] = fr->bg[2] = 1;
  const int modes[] = {0, 1, 8, 12, 14, 2, 6};
  for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++) @autoreleasepool {
    int mode = modes[i];
    s.n = 1500;
    s.d[8] = (float)i * 0.1f;
    if (mode == 8 || mode == 12 || mode == 14)
      add(&s, 270, 200, 12, 12, mode, 0, 0, 0, 0);
    if (mode == 14) add(&s, 270, 200, 12, 12, 15, 0, 0, 0, 0);
    if (mode == 2) add(&s, 270, 200, 12, 12, 4, 1, 1, 1, 42);
    if (mode == 6) liquid(&s, 270, 200, 12, 12, 3, 0.3, -31);
    fr->inst = s.d;
    fr->count = s.n;
    fr->scan_flags = mb_scan_frame_flags(s.d, s.n);
    fr->glass = !!(fr->scan_flags & MB_SCAN_GLASS);
    fr->parts = (MBDirty){.told = 1, .n = mode == 1 ? 2 : 1, .r = {{0, 0, 16, 16}, {30, 24, 12, 12}}};
    pictures_missing = 0;
    at_frame_no_glass = !fr->glass;
    at_frame_no_veil = 1;
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLBlitCommandEncoder> bl = [cb blitCommandEncoder];
    [bl copyFromTexture:rw->cv toTexture:ref];
    [bl endEncoding];
    id<MTLBuffer> full = ring_put(s.d, s.n, 1, 1, 1, 1);
    draw_parts(cb, ref, full, s.n, 1, 1, 1, 1, 1, &fr->parts, -1, 0);
    [cb commit];
    [cb waitUntilCompleted];
    pictures_missing = 0;
    int hits = atomic_load(&mb_test_partial_ring_hits);
    int before = buf_i;
    CHECK(draw_frame(rw, fr, 0, 0));
    CHECK(buf_i == (before + 1) % 3);
    CHECK(atomic_load(&mb_test_partial_ring_hits) == hits + (mode <= 1));
    if (mode <= 1) {
      int kept = atomic_load(&mb_test_partial_ring_kept);
      CHECK(kept > 0 && kept < 100);
      printf("apple_render_batch_test: %d parts kept %d/1500\n", fr->parts.n, kept);
    } else {
      CHECK(memcmp(bufs[buf_i].contents, s.d, (size_t)s.n * MB_INST * sizeof(float)) == 0);
    }
    uint8_t *got = read_region(rw->cv, 640, 480, 4);
    uint8_t *want = read_region(ref, 640, 480, 4);
    CHECK(memcmp(got, want, 640 * 480 * 4) == 0);
    free(got);
    free(want);
  }
  pictures_missing = 0;
  fr->count = 1500;
  fr->glass = fr->scan_flags = 0;
  fr->parts.n = 0;
  int before = buf_i;
  CHECK(draw_frame(rw, fr, 0, 0));
  CHECK(buf_i == before && rw->cv_ok);
  fr->parts.n = 1;
  fr->tw--;
  CHECK(draw_frame(rw, fr, 0, 0));
  CHECK(buf_i == (before + 1) % 3 && !rw->cv_ok);
  CHECK(memcmp(bufs[buf_i].contents, s.d, 1500 * MB_INST * sizeof(float)) == 0);
  free(s.d);
}

static void test_single_cb_partial_and_rp_reuse(CAMetalLayer *layer) {
  int f0 = failed;
  // 1. mb_reuse_rp(): reused per thread (main vs present_q) and never retains target textures after pass creation.
  MTLRenderPassDescriptor *rp_main_a = mb_reuse_rp();
  MTLRenderPassDescriptor *rp_main_b = mb_reuse_rp();
  CHECK(rp_main_a != nil && rp_main_a == rp_main_b);
  __block MTLRenderPassDescriptor *rp_q = nil;
  if (present_q) {
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    dispatch_async(present_q, ^{
      rp_q = mb_reuse_rp();
      CHECK(rp_q != nil && rp_q == mb_reuse_rp());
      CHECK(rp_q.colorAttachments[0].texture == nil);
      dispatch_semaphore_signal(done);
    });
    dispatch_semaphore_wait(done, DISPATCH_TIME_FOREVER);
    CHECK(rp_q != nil && rp_q != rp_main_a);
  }

  mb_render_use(0);
  mb_render_init(layer);
  mb_render_set_size(320, 240, 2);
  mb_render_adaptive_reset();
  slots_invalidate();
  int tw = 640, th = 480;
  ensure_canvas(rw, tw, th);
  CHECK(rw->cv != nil);
  {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:(NSUInteger)tw
                                                                                 height:(NSUInteger)th
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModePrivate;
    id<MTLTexture> dst = [dev newTextureWithDescriptor:td];
    id<MTLBuffer> tmp_buf = [dev newBufferWithLength:MB_INST * sizeof(float) options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    at_w = 320;
    at_h = 240;
    at_scale = 2;
    MBEncState es;
    id<MTLRenderCommandEncoder> enc = begin_pass_ex(cb, rw->cv, mpipe, tmp_buf, 1, 0.2, 0.3, 0.4, 1.0,
                                                    0.0f, 0.0f, 320.0f, 240.0f, 0, 0, 0, &es);
    CHECK(enc != nil);
    CHECK(es.enc == enc && es.pipe == mpipe && es.tex1 == stand_tex);
    CHECK(mb_reuse_rp().colorAttachments[0].texture == nil);
    [enc endEncoding];
    copy_to_drawable(cb, rw->cv, dst);
    CHECK(mb_reuse_rp().colorAttachments[0].texture == nil);
    [cb commit];
    [cb waitUntilCompleted];
  }

  // 2. Two consecutive non-glass partial frames: first populates cv, second takes single_cb_partial path
  //    with byte-for-byte parity against a full-frame encode.
  Scene s = {.W = 320, .H = 240};
  add(&s, 0, 0, 320, 240, 0, 0.92, 0.93, 0.95, 0);
  add(&s, 20, 20, 120, 80, 0, 0.15, 0.45, 0.85, 0);
  float *patch = add(&s, 60, 120, 90, 50, 0, 0.20, 0.70, 0.30, 0);
  rw->cv_ok = 0;
  shown_ok = 0;
  pictures_missing = 0;
  atomic_store(&mb_test_single_cb_partial_hits, 0);
  mb_host_render_dirty(0, 0, 320, 240);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  CHECK(rw->cv_ok == 1);
  CHECK(atomic_load(&mb_test_single_cb_partial_hits) == 0);

  // Modify only the patch rect and submit partial dirty: must hit single_cb_partial.
  patch[8] = 0.85f;
  patch[9] = 0.25f;
  patch[10] = 0.15f;
  int drawn_before = present_drawn;
  mb_host_render_dirty(58, 118, 94, 54);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  CHECK(atomic_load(&mb_test_single_cb_partial_hits) == 1);
  CHECK(present_drawn == drawn_before + 1);
  CHECK(rw->cv_ok == 1);
  CHECK(at_frame_no_glass == 0 && at_frame_no_veil == 0);
  {
    id<MTLCommandBuffer> sync_cb = [queue commandBuffer];
    [sync_cb commit];
    [sync_cb waitUntilCompleted];
  }
  uint8_t *got = read_region(rw->cv, tw, th, 4);

  // Full-frame reference of the exact same scene.
  MTLTextureDescriptor *rtd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:(NSUInteger)tw
                                                                                height:(NSUInteger)th
                                                                             mipmapped:NO];
  rtd.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  rtd.storageMode = MTLStorageModePrivate;
  id<MTLTexture> ref_tex = [dev newTextureWithDescriptor:rtd];
  {
    id<MTLBuffer> rbuf = [dev newBufferWithBytes:s.d
                                          length:(NSUInteger)s.n * MB_INST * sizeof(float)
                                         options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> rcb = [queue commandBuffer];
    at_w = 320;
    at_h = 240;
    at_scale = 2;
    at_win = rw;
    encode(rcb, ref_tex, mpipe, rbuf, s.n, 1, 1, 1, 1, NULL, -1.0, 0);
    at_win = NULL;
    [rcb commit];
    [rcb waitUntilCompleted];
  }
  uint8_t *ref = read_region(ref_tex, tw, th, 4);
  CHECK(memcmp(got, ref, (size_t)tw * th * 4) == 0);
  free(got);
  free(ref);

  test_partial_ring(ref_tex);

  // 3. !drawable failure on single_cb_partial path must clear w->cv_ok so next frame never trusts stale canvas.
  MockNilDrawableLayer *nil_layer = [MockNilDrawableLayer layer];
  nil_layer.device = dev;
  nil_layer.pixelFormat = MTLPixelFormatBGRA8Unorm;
  nil_layer.drawableSize = CGSizeMake(tw, th);
  CAMetalLayer *saved_layer = rw->layer;
  rw->layer = nil_layer;
  rw->cv_ok = 1;
  MBFrame *fr = [MBFrame new];
  fr->buf = [MBInstBuf new];
  fr->buf->cap = (size_t)s.n * MB_INST * sizeof(float);
  fr->buf->inst = malloc(fr->buf->cap);
  memcpy(fr->buf->inst, s.d, fr->buf->cap);
  fr->inst = fr->buf->inst;
  fr->count = s.n;
  fr->bg[0] = 1; fr->bg[1] = 1; fr->bg[2] = 1;
  fr->w = 320; fr->h = 240; fr->scale = 2;
  fr->tw = tw; fr->th = th;
  fr->glass = 0; fr->has_veil = 0; fr->clear = 0;
  fr->parts.told = 1; fr->parts.whole = 0; fr->parts.n = 1;
  fr->parts.r[0][0] = 58; fr->parts.r[0][1] = 118; fr->parts.r[0][2] = 94; fr->parts.r[0][3] = 54;
  int before = buf_i;
  int ok = draw_frame(rw, fr, 0, 0);
  CHECK(buf_i == before);
  CHECK(ok == 0);
  CHECK(rw->cv_ok == 0);
  CHECK(at_frame_no_glass == 0 && at_frame_no_veil == 0);
  rw->layer = saved_layer;
  atomic_store(&rw->missed, 0);
  atomic_store(&rw->drop_streak, 0);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: single_cb_partial_and_rp_reuse ok\n");
}

// Wave 16: the present's flags found as its groups are drawn out (frame_instances_scan) the same as drawing out and the
// full scan after: each of glass, adaptive, streams, external textures, veil and holes, in groups and out.
static uint32_t fused_same(const float *inst, int32_t count) {
  size_t sz = (size_t)(count > 0 ? count : 1) * MB_INST * sizeof(float);
  float *a = malloc(sz), *b = malloc(sz);
  int32_t na = frame_instances(a, inst, count, 0, 1.0);
  uint32_t sf = 0;
  int32_t nb = frame_instances_scan(b, inst, count, 0, &sf, 1.0);
  CHECK(na == nb && memcmp(a, b, (size_t)na * MB_INST * sizeof(float)) == 0);
  int glass = -1, has_ad = -1, streams = -1, has_ext_tex = -1, has_veil = -1, has_hole = -1;
  mb_scan_frame_insts_full(a, na, &glass, &has_ad, &streams, &has_ext_tex, &has_veil, &has_hole);
  int streams2 = 0, ext2 = 0;
  if (sf & MB_SCAN_POS_TEX) mb_scan_frame_tex(b, nb, &streams2, &ext2);
  CHECK(glass == ((sf & MB_SCAN_GLASS) != 0) && has_ad == ((sf & MB_SCAN_AD) != 0));
  CHECK(has_veil == ((sf & MB_SCAN_VEIL) != 0) && has_hole == ((sf & MB_SCAN_HOLE) != 0));
  CHECK(streams == streams2 && has_ext_tex == ext2);
  CHECK(mb_scan_frame_flags(a, na) == sf);
  free(a);
  free(b);
  return sf;
}

static void test_fused_scan(void) {
  int f0 = failed;
  Scene s = {.W = 400, .H = 300};
  // a list's rows kept as groups: plain, then each flag on a row of its own
  Scene row = {.W = 400, .H = 300};
  double moves[8] = {0};
  for (int kind = 0; kind < 7; kind++) {
    row.n = 0;
    add(&row, 0, 0, 400, 30, 0, 1, 1, 1, 0);
    add(&row, 8, 6, 100, 18, 1, 0, 0, 0, 0);
    if (kind == 1) add(&row, 300, 4, 20, 20, 4, 1, 1, 1, 7);
    if (kind == 2) add(&row, 300, 4, 20, 20, 4, 1, 1, 1, MB_STREAM_TEX + 3);
    if (kind == 3) liquid(&row, 200, 2, 80, 26, 2.0, 0.4, -1);
    if (kind == 4) {
      float *v = add(&row, 120, 6, 60, 18, 7, 1, 1, 1, 0);
      v[6] = 1.0f;
      v[23] = -1.0f;
    }
    if (kind == 5) add(&row, 300, 4, 60, 20, 9, 0, 0, 0, MB_VIEW_TEX + 3);
    if (kind == 6) frosted(&row, 200, 2, 80, 26, 8, -1);
    mb_host_group_set(100 + kind, row.d, moves, row.n);
  }
  static const uint32_t want[7] = {0, MB_SCAN_POS_TEX, MB_SCAN_POS_TEX, MB_SCAN_GLASS | MB_SCAN_AD, MB_SCAN_VEIL,
                                   MB_SCAN_POS_TEX | MB_SCAN_HOLE, MB_SCAN_GLASS};
  for (int kind = 0; kind < 7; kind++) {
    s.n = 0;
    add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
    int at7 = -1;
    for (int r = 0; r < 12; r++) {
      if (r == 7) at7 = s.n;
      float *h = add(&s, 0, 0, 0, 0, 13, 0, 0, 0, 0);
      memset(h, 0, MB_INST * sizeof(float));
      h[0] = 0; h[1] = 30.0f * r - 60.0f; h[5] = 13.0f;
      h[12] = (float)(100 + (r == 7 ? kind : 0));
      h[13] = 0; h[14] = (float)mb_group_find(100 + (r == 7 ? kind : 0))->n;
      h[16] = 0; h[17] = 0; h[18] = 400; h[19] = 300;
      for (int k = 1; k < (int)h[14]; k++) add(&s, 0, 0, 0, 0, 0, 0, 0, 0, 0);
    }
    CHECK(fused_same(s.d, s.n) == want[kind]);
    // (the flagged row scrolled out past the clip: its cullable instances culled, its flagged ones kept, the flags
    // the same)
    float *h7 = s.d + (size_t)at7 * MB_INST;
    CHECK(h7[5] == 13.0f);
    h7[1] = 5000.0f;
    CHECK(fused_same(s.d, s.n) == want[kind]);
    // (sliced to its first two: its plain instances alone)
    h7[14] = 2.0f;
    CHECK(fused_same(s.d, s.n) == 0);
  }
  // instances of the frame's own with each flag
  s.n = 0;
  add(&s, 0, 0, 400, 300, 0, 0.95, 0.95, 0.95, 0);
  add(&s, 10, 10, 80, 80, 4, 1, 1, 1, 7);
  add(&s, 100, 10, 80, 80, 4, 1, 1, 1, MB_STREAM_TEX + 3);
  liquid(&s, 20, 120, 160, 44, 2.0, 0.4, -1);
  float *v = add(&s, 20, 200, 80, 20, 7, 1, 1, 1, 0);
  v[6] = 1.0f;
  v[23] = -1.0f;
  add(&s, 290, 10, 80, 80, 9, 0, 0, 0, MB_VIEW_TEX + 3);
  for (int n = 0; n <= s.n; n++) fused_same(s.d, n);
  CHECK(fused_same(s.d, s.n) == (MB_SCAN_GLASS | MB_SCAN_POS_TEX | MB_SCAN_AD | MB_SCAN_VEIL | MB_SCAN_HOLE));
  for (int kind = 0; kind < 7; kind++) mb_host_group_drop(100 + kind);
  free(row.d);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: fused_scan ok\n");
}

// Wave 16: a frame handed to be shown holds the window's last frame's buffer (MBInstBuf), never a copy; the buffers go
// round between next_inst and the pool (none made once there are enough, no realloc), a frame shown again is let go
// of with nothing kept, a settle step's frame holds the same buffer and never writes it, memory out leaves the last
// frame as it was, and every buffer goes back to the pool (then freed by trim) once nothing holds it.
static void test_inst_buf_zero_copy(CAMetalLayer *layer) {
  int f0 = failed;
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  present_drain();
  CHECK(inflight_drain_bounded(3, 3000) == 1);
  int wid = (int)(rw - render_wins);
  Scene s = {.W = 400, .H = 300};
  atomic_store(&rw->ad_settling, 0);
  atomic_store(&rw->missed, 0);

  // 1. handed over while the queue is held: the pending frame's floats are the last frame's, the same buffer
  dispatch_semaphore_t entered = dispatch_semaphore_create(0), gate = dispatch_semaphore_create(0);
  dispatch_async(present_q, ^{
    dispatch_semaphore_signal(entered);
    dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
  });
  dispatch_semaphore_wait(entered, DISPATCH_TIME_FOREVER);
  plain_frame(&s, 10);
  mb_host_render_dirty(0, 0, 400, 300);
  CHECK(mb_render_present_receipt(s.d, s.n, 1, 1, 1, 0) == 1);
  os_unfair_lock_lock(&present_mu);
  MBFrame *p1 = rw->pending;
  os_unfair_lock_unlock(&present_mu);
  CHECK(p1 && rw->last_buf && p1->buf == rw->last_buf && p1->inst == last_inst && last_inst == rw->last_buf->inst);
  CHECK(rw->cap == rw->last_buf->cap && last_count == s.n);
  CHECK(memcmp(last_inst, s.d, (size_t)s.n * MB_INST * sizeof(float)) == 0);
  CHECK(next_inst != last_inst);
  __weak MBInstBuf *first = rw->last_buf;
  const float *first_inst = last_inst;
  p1 = nil;
  // another frame takes its place before it is drawn: the one it replaced and its buffer let go of, back to the pool
  plain_frame(&s, 40);
  mb_host_render_dirty(0, 0, 400, 300);
  CHECK(mb_render_present_receipt(s.d, s.n, 1, 1, 1, 0) == 1);
  CHECK(rw->last_buf != first && first == nil);
  int in_pool = 0;
  os_unfair_lock_lock(&present_mu);
  for (int i = 0; i < MB_POOL; i++) in_pool |= pool_bufs[i] == first_inst;
  os_unfair_lock_unlock(&present_mu);
  CHECK(in_pool || next_inst == first_inst);
  dispatch_semaphore_signal(gate);
  present_drain();
  CHECK(inflight_drain_bounded(3, 3000) == 1);

  // 2. frames on: two or three buffers going round, none made, no realloc
  long r0 = 0;
  const float *seen[64];
  int nseen = 0;
  for (int i = 0; i < 40; i++) {
    plain_frame(&s, 60 + i * 3);
    mb_host_render_dirty(0, 0, 400, 300);
    CHECK(mb_render_present_receipt(s.d, s.n, 1, 1, 1, 0) == 1);
    present_drain();
    if (i == 3) r0 = test_next_room_reallocs;
    int k = 0;
    while (k < nseen && seen[k] != last_inst) k++;
    if (k == nseen && nseen < 64) seen[nseen++] = last_inst;
  }
  CHECK(inflight_drain_bounded(3, 3000) == 1);
  CHECK(test_next_room_reallocs == r0);
  CHECK(nseen >= 2 && nseen <= 3);

  // 3. the same frame again: nothing handed over, the last frame and next_inst as they were
  atomic_store(&rw->missed, 0);
  __weak MBInstBuf *held = rw->last_buf;
  const float *was_next = next_inst;
  int drawn = present_drawn;
  CHECK(mb_render_present_receipt(s.d, s.n, 1, 1, 1, 0) == 0);
  present_drain();
  CHECK(present_drawn == drawn && rw->last_buf == held && next_inst == was_next);
  // (and one that differs after it: shown, a buffer of its own)
  plain_frame(&s, 300);
  mb_host_render_dirty(0, 0, 400, 300);
  CHECK(mb_render_present_receipt(s.d, s.n, 1, 1, 1, 0) == 1);
  present_drain();
  CHECK(present_drawn == drawn + 1 && rw->last_buf != held && held == nil);
  CHECK(inflight_drain_bounded(3, 3000) == 1);

  // 4. a settle step's frame: the last frame's buffer held as it is, never written
  size_t bytes = (size_t)last_count * MB_INST * sizeof(float);
  float *copy = malloc(bytes);
  memcpy(copy, last_inst, bytes);
  dispatch_async(present_q, ^{
    dispatch_semaphore_signal(entered);
    dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
  });
  dispatch_semaphore_wait(entered, DISPATCH_TIME_FOREVER);
  atomic_store(&rw->ad_settling, 1);
  os_unfair_lock_lock(&present_mu);
  MBDirty was_sd = rw->ad_settle_dirty;
  rw->ad_settle_dirty = (MBDirty){.told = 1, .whole = 1};
  os_unfair_lock_unlock(&present_mu);
  CHECK(!rw->last_has_ext_tex);
  int scans = test_frame_tex_scans;
  CHECK(mb_render_adaptive_step(wid) == 1);
  os_unfair_lock_lock(&present_mu);
  MBFrame *st = rw->pending;
  os_unfair_lock_unlock(&present_mu);
  CHECK(st && st->is_settle && st->buf == rw->last_buf && st->inst == last_inst);
  CHECK(st && !st->texs.n && !st->texs.heap && test_frame_tex_scans == scans);
  st = nil;
  dispatch_semaphore_signal(gate);
  present_drain();
  CHECK(inflight_drain_bounded(3, 3000) == 1);
  atomic_store(&rw->ad_settling, 0);
  os_unfair_lock_lock(&present_mu);
  rw->ad_settle_dirty = was_sd;
  os_unfair_lock_unlock(&present_mu);
  CHECK(memcmp(copy, last_inst, bytes) == 0);
  free(copy);

  // The last buffer now has a picture. A settle frame must capture it again.
  add(&s, 20, 20, 24, 24, 4, 1, 1, 1, 42);
  mb_host_render_dirty(0, 0, 400, 300);
  CHECK(mb_render_present_receipt(s.d, s.n, 1, 1, 1, 0) == 1);
  present_drain();
  CHECK(rw->last_has_ext_tex && test_dark_pic);
  dispatch_async(present_q, ^{
    dispatch_semaphore_signal(entered);
    dispatch_semaphore_wait(gate, DISPATCH_TIME_FOREVER);
  });
  dispatch_semaphore_wait(entered, DISPATCH_TIME_FOREVER);
  atomic_store(&rw->ad_settling, 1);
  os_unfair_lock_lock(&present_mu);
  rw->ad_settle_dirty = (MBDirty){.told = 1, .whole = 1};
  os_unfair_lock_unlock(&present_mu);
  scans = test_frame_tex_scans;
  CHECK(mb_render_adaptive_step(wid) == 1);
  os_unfair_lock_lock(&present_mu);
  st = rw->pending;
  os_unfair_lock_unlock(&present_mu);
  CHECK(st && st->is_settle && test_frame_tex_scans == scans + 1);
  CHECK(st && st->texs.n == 1 && tex_get(&st->texs, 42) == test_dark_pic);
  st = nil;
  dispatch_semaphore_signal(gate);
  present_drain();
  CHECK(inflight_drain_bounded(3, 3000) == 1);
  atomic_store(&rw->ad_settling, 0);
  os_unfair_lock_lock(&present_mu);
  rw->ad_settle_dirty = was_sd;
  os_unfair_lock_unlock(&present_mu);

  // 5. memory out with no buffer to hand: nothing drawn, the last frame as it was; then drawn again
  free(next_inst);
  next_inst = NULL;
  next_cap = 0;
  pool_drop();
  __weak MBInstBuf *before_oom = rw->last_buf;
  const float *before_inst = last_inst;
  int32_t before_count = last_count;
  test_fail_next_room = 1;
  plain_frame(&s, 120);
  mb_host_render_dirty(0, 0, 400, 300);
  CHECK(mb_render_present_receipt(s.d, s.n, 1, 1, 1, 0) == 0);
  CHECK(rw->last_buf == before_oom && last_inst == before_inst && last_count == before_count && next_inst == NULL);
  test_fail_next_room = 0;
  mb_host_render_dirty(0, 0, 400, 300);
  CHECK(mb_render_present_receipt(s.d, s.n, 1, 1, 1, 0) == 1);
  present_drain();
  CHECK(inflight_drain_bounded(3, 3000) == 1);
  CHECK(rw->last_buf != before_oom && before_oom == nil);
  CHECK(memcmp(last_inst, s.d, (size_t)s.n * MB_INST * sizeof(float)) == 0);

  // 6. nothing holds the last frame once drawn: let go of, its buffer back to the pool; trimmed, all given back
  __weak MBInstBuf *last = rw->last_buf;
  const float *last_ptr = last_inst;
  last_set(rw, nil);
  CHECK(last == nil && last_inst == NULL && rw->cap == 0);
  CHECK(!rw->last_has_ext_tex);
  in_pool = 0;
  os_unfair_lock_lock(&present_mu);
  for (int i = 0; i < MB_POOL; i++) in_pool |= pool_bufs[i] == last_ptr;
  os_unfair_lock_unlock(&present_mu);
  CHECK(in_pool);
  plain_frame(&s, 150);
  mb_host_render_dirty(0, 0, 400, 300);
  CHECK(mb_render_present_receipt(s.d, s.n, 1, 1, 1, 0) == 1);
  present_drain();
  CHECK(inflight_drain_bounded(3, 3000) == 1);
  mb_render_trim();
  CHECK(last_inst == NULL && rw->last_buf == nil && next_inst == NULL && next_cap == 0);
  CHECK(shared_trimmed());
  // (trimmed again: nothing more to give back)
  mb_render_trim();
  CHECK(shared_trimmed());
  mb_render_set_size(400, 300, 2);
  plain_frame(&s, 160);
  mb_host_render_dirty(0, 0, 400, 300);
  CHECK(mb_render_present_receipt(s.d, s.n, 1, 1, 1, 0) == 1);
  present_drain();
  CHECK(inflight_drain_bounded(3, 3000) == 1);
  CHECK(last_inst != NULL && memcmp(last_inst, s.d, (size_t)s.n * MB_INST * sizeof(float)) == 0);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: inst_buf_zero_copy ok (%d buffers going round)\n", nseen);
}

// A native view's hole (kind 9) on an opaque white ground: its corners antialiased (alpha strictly between 0 and 255
// where the curve crosses a pixel, not a 1-bit step), cut by the very curve a box of its radius draws (mb_sd_box: the
// smooth corner, or a circular one where its radius is negative), every pixel of it erased by as much as a black box
// of that rect and radius covers it (hopipe: destination-out); none of it outside its rect, all of it inside.
// The signed distance (points) of p from a box of half sides (hx, hy) about its middle, its corners r at the full
// smoothness corner.sl gives a radius with room (mb_corner_shape at s = 1: superellipse polynomial fit).
static double sq_sd(double px, double py, double hx, double hy, double r) {
  double R = fmin(r * 1.25, fmin(hx, hy));
  double qx = fabs(px) - hx + R, qy = fabs(py) - hy + R;
  double mx = fmax(qx, 0), my = fmax(qy, 0), l = sqrt(mx * mx + my * my);
  if (fmin(mx, my) <= 0) return l + fmin(fmax(qx, qy), 0) - R;
  double hi = fmax(mx, my), t = fmin(mx, my) / hi;
  double A = 1.0000098 + t * (-0.00106380035 + t * (0.0390446602 + t * (1.21491043 + t * (-1.49650831 + t * (1.90947795 + t * (-2.77580972 + t * (2.11536546 + t * -0.591224537)))))));
  double B = 1.00001404 + t * (-0.00136262193 + t * (0.039570688 + t * (0.648050719 + t * (-0.725922772 + t * (0.327888394 + t * (-0.914717465 + t * (1.13728689 + t * -0.403984265)))))));
  return hi * A - R * B;
}

// A dark picture with a light 0.5pt edge it took in (view_host.pion picture_take_ring: p.z its width, col.rgb its
// colour, pad.y its alpha), on white, at 2x, 2.75x, 3x and 3.25x: drawn as one pass its 16pt squircle edge is cut once,
// nothing from the border's middle out darker than the border; the picture under a ring of its own (two passes of one
// edge: a (1 - a) of the picture left where they meet) shows the dark rim it takes away. Translucent: its middle the
// picture under the border's tint, nothing of the ground.
static void test_picture_takes_ring(void) {
  int f0 = failed;
  if (!test_dark_pic) {
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                                                   width:1 height:1 mipmapped:NO];
    test_dark_pic = [dev newTextureWithDescriptor:td];
    static const uint8_t dark_px[4] = {40, 44, 47, 255};
    [test_dark_pic replaceRegion:MTLRegionMake2D(0, 0, 1, 1) mipmapLevel:0 withBytes:dark_px bytesPerRow:4];
  }
  const double W = 200, H = 160, bx = 20, by = 20, bw = 160, bh = 120, rad = 16, ew = 0.5;
  const int floor_rgb[3] = {223, 224, 226};
  const double scales[4] = {2.0, 2.75, 3.0, 3.25};
  for (int si = 0; si < 4; si++) {
    double sc = scales[si];
    glass_free();
    mb_render_init_offscreen(W, H, sc);
    mb_render_adaptive_reset();
    for (int pass = 0; pass < 3; pass++) {
      Scene s = {.W = W, .H = H};
      add(&s, 0, 0, W, H, 0, 1, 1, 1, 0);
      float *pic = add(&s, bx, by, bw, bh, 4, 1, 1, 1, 42);
      pic[14] = pic[15] = 1.0f;
      pic[4] = pic[36] = pic[37] = pic[38] = pic[39] = (float)rad;
      if (pass == 0) {
        float *ring = add(&s, bx, by, bw, bh, 0, 0, 0, 0, 0);
        ring[11] = 0.0f;
        ring[4] = ring[36] = ring[37] = ring[38] = ring[39] = (float)rad;
        ring[6] = (float)ew;
        ring[12] = 223.0f / 255.0f; ring[13] = 224.0f / 255.0f; ring[14] = 226.0f / 255.0f; ring[15] = 1.0f;
      } else {
        pic = s.d + MB_INST;
        pic[6] = (float)ew;
        pic[8] = pass == 1 ? 223.0f / 255.0f : 26.0f / 255.0f;
        pic[9] = pass == 1 ? 224.0f / 255.0f : 27.0f / 255.0f;
        pic[10] = pass == 1 ? 226.0f / 255.0f : 29.0f / 255.0f;
        pic[21] = pass == 1 ? 1.0f : 38.0f / 255.0f;
      }
      double tm[2];
      mb_render_draw_timed(s.d, s.n, 1, 1, 1, tm);
      int pw = 0, ph = 0;
      uint8_t *px = read_texture(off_target, &pw, &ph);
      CHECK(px && pw == (int)lround(W * sc) && ph == (int)lround(H * sc));
      if (!px) {
        free(s.d);
        continue;
      }
      int dark = 0, lo = 255;
      for (int y = 0; y < ph; y++)
        for (int x = 0; x < pw; x++) {
          double sd = sq_sd((x + 0.5) / sc - (bx + bw * 0.5), (y + 0.5) / sc - (by + bh * 0.5), bw * 0.5, bh * 0.5, rad) * sc;
          if (sd < -ew * sc + 0.5 || sd > 2.0) continue;
          const uint8_t *p = px + ((size_t)y * pw + x) * 4;
          for (int ch = 0; ch < 3; ch++) {
            if (p[2 - ch] < lo) lo = p[2 - ch];
            if (pass != 2 && p[2 - ch] < floor_rgb[ch] - 1) dark++;
          }
        }
      const uint8_t *c = px + ((size_t)(ph / 2) * pw + pw / 2) * 4;
      printf("apple_render_batch_test: picture took its edge in %.2fx pass %d (%s): outer_dark=%d outer_min=%d "
             "centre=%d,%d,%d\n", sc, pass, pass == 0 ? "two passes" : pass == 1 ? "one pass" : "translucent", dark, lo,
             c[2], c[1], c[0]);
      CHECK(c[2] == 40 && c[1] == 44 && c[0] == 47);
      // (translucent: nothing there darker than the border over the picture, 26 at 0.149 over 40: 37.9)
      if (pass == 2) CHECK(lo >= 37);
      if (pass == 0) CHECK(dark > 0 && lo < 200);
      if (pass == 1) CHECK(dark == 0 && lo >= 222);
      free(px);
      free(s.d);
    }
  }
  if (failed == f0) printf("apple_render_batch_test: picture_takes_ring ok\n");
}

static void test_hole_corner_cover(void) {
  int f0 = failed;
  glass_free();
  mb_render_init_offscreen(200, 160, 3);
  mb_render_adaptive_reset();
  for (int circ = 0; circ < 2; circ++) {
    float r = circ ? -24.0f : 24.0f;
    uint8_t *px[2] = {NULL, NULL};
    int w[2] = {0, 0}, h[2] = {0, 0};
    for (int k = 0; k < 2; k++) {
      Scene s = {.W = 200, .H = 160};
      add(&s, 0, 0, 200, 160, 0, 1, 1, 1, 0);
      // (k 0: the hole; k 1: a black box of the same rect and corners)
      float *d = k == 0 ? add(&s, 30.3, 20.6, 130, 110, 9, 0, 0, 0, MB_VIEW_TEX + 3)
                        : add(&s, 30.3, 20.6, 130, 110, 0, 0, 0, 0, 0);
      d[4] = r;
      d[36] = d[37] = d[38] = d[39] = r;
      double tm[2];
      mb_render_draw_timed(s.d, s.n, 1, 1, 1, tm);
      px[k] = read_texture(off_target, &w[k], &h[k]);
      free(s.d);
    }
    CHECK(px[0] && px[1] && w[0] == 600 && h[0] == 480 && w[1] == w[0] && h[1] == h[0]);
    if (!px[0] || !px[1] || w[0] != w[1] || h[0] != h[1]) {
      free(px[0]);
      free(px[1]);
      continue;
    }
    int W = w[0];
    const uint8_t *hole = px[0], *box = px[1];
    // its middle erased whole, the white ground far from it untouched
    const uint8_t *mid = hole + ((size_t)(75 * 3) * W + (size_t)(95 * 3)) * 4;
    CHECK(mid[0] == 0 && mid[1] == 0 && mid[2] == 0 && mid[3] == 0);
    const uint8_t *far = hole + ((size_t)(5 * 3) * W + (size_t)(5 * 3)) * 4;
    CHECK(far[0] == 255 && far[1] == 255 && far[2] == 255 && far[3] == 255);
    int partial = 0, worst = 0;
    for (int y = 0; y < h[0]; y++) {
      for (int x = 0; x < W; x++) {
        const uint8_t *a = hole + ((size_t)y * W + x) * 4, *b = box + ((size_t)y * W + x) * 4;
        // (the box: black over white, so its cover is 255 less what is left of white; the hole: what alpha is left)
        int dd = abs((int)a[3] - (int)b[0]);
        if (dd > worst) worst = dd;
        // (premultiplied: what is left of white, as much as alpha left)
        int dc = abs((int)a[0] - (int)a[3]);
        if (dc > worst) worst = dc;
        // in the top left corner's square (24pt of radius, 1.25 of it for a smooth corner's reach: 90 pixels at 3x
        // from its edges at 90.9, 61.8), its straight edges' own pixels (the rect's fractional place) left out
        if (x >= 94 && x < 181 && y >= 65 && y < 152 && a[3] > 0 && a[3] < 255) partial++;
      }
    }
    // the corner's curve crosses some 70 pixels at 3x (its quarter turn about 113 px long): each partly covered
    CHECK(partial >= 40);
    CHECK(worst <= 2);
    printf("apple_render_batch_test: hole corner (%s) %d partly erased pixels in its corner, at most %d/255 off a "
           "box's cover\n", circ ? "circular" : "smooth", partial, worst);
    free(px[0]);
    free(px[1]);
  }
  if (failed == f0) printf("apple_render_batch_test: hole corner cover ok\n");
}

// A native view seen in part (slot 11: a fade on its way): its hole takes out as much of what is under it as the view is
// opaque, half of it at 0.5, by its own pipeline and by the one for any kind; as the fade goes on, the hole's part alone
// drawn again (the canvas kept) leaves the bytes a cold whole frame does.
static void test_hole_fades(void) {
  int f0 = failed;
  const double W = 200, H = 160, sc = 2;
  glass_free();
  mb_render_adaptive_reset();
  mb_render_init_offscreen(W, H, sc);
  int tw = (int)off_target.width, th = (int)off_target.height;
  at_w = W; at_h = H; at_scale = sc; at_through_n = 0;
  ensure_canvas(rw, tw, th);
  int saved_no_glass = at_frame_no_glass, saved_no_veil = at_frame_no_veil;
  at_frame_no_glass = 1; at_frame_no_veil = 1;
  MBDirty whole = {.told = 1, .whole = 1};
  MBDirty part = {.told = 1, .n = 1, .r = {{30, 20, 131, 111}}};
  Scene before = {.W = W, .H = H};
  const float alphas[] = {1.0f, 0.75f, 0.5f, 0.25f, 0.0f};
  for (int i = 0; i < 5; i++) {
    Scene s = {.W = W, .H = H};
    add(&s, 0, 0, W, H, 0, 1, 1, 1, 0);
    float *d = add(&s, 30, 20, 130, 110, 9, 1, 1, 1, MB_VIEW_TEX + 3);
    d[4] = d[36] = d[37] = d[38] = d[39] = 24;
    d[11] = alphas[i];
    // (a control over the view, as on a player's bar: drawn whole over the hole)
    add(&s, 40, 100, 20, 10, 0, 0.2, 0.4, 0.8, 0);
    int left = (int)lroundf(255.0f * (1.0f - alphas[i]));
    for (int plain = 0; plain <= 1; plain++) {
      id<MTLRenderPipelineState> own = kpipe[9];
      if (plain) kpipe[9] = mpipe;
      uint8_t *px = enc_frame(&s, off_target, 0, &whole, 0, NULL);
      if (plain) kpipe[9] = own;
      const uint8_t *mid = px + ((size_t)(70 * 2) * tw + 95 * 2) * 4, *far = px + ((size_t)(5 * 2) * tw + 5 * 2) * 4;
      const uint8_t *over = px + ((size_t)(105 * 2) * tw + 50 * 2) * 4;
      printf("apple_render_batch_test: hole at %.2f (%s): %d,%d,%d,%d left of white under it (expected %d)\n", alphas[i],
             plain ? "any kind's pipeline" : "its own", mid[0], mid[1], mid[2], mid[3], left);
      for (int c = 0; c < 4; c++) CHECK(abs((int)mid[c] - left) <= 1);
      CHECK(far[0] == 255 && far[1] == 255 && far[2] == 255 && far[3] == 255);
      CHECK(over[3] == 255);
      free(px);
    }
    if (i) CHECK(enc_parity(&before, &s, &part, NULL, NULL, tw, th));
    free(before.d);
    before = s;
  }
  free(before.d);
  at_frame_no_glass = saved_no_glass; at_frame_no_veil = saved_no_veil;
  if (failed == f0) printf("apple_render_batch_test: hole fades ok\n");
}

static void test_liquid_single_specialization_parity(void) {
  int f0 = failed;
  // 1) liquid_single_kind routing across regular, transition, clear veil, droplet, exact endpoints, adjacent float32, tail, and mixed runs.
  {
    float rows[11 * MB_INST];
    memset(rows, 0, sizeof rows);
    for (int i = 0; i < 11; i++) rows[i * MB_INST + 5] = 6.0f;
    rows[0 * MB_INST + 11] = 0.0f;                                  // clear droplet
    rows[1 * MB_INST + 11] = 0.102f;                                // clear veil
    rows[2 * MB_INST + 11] = 0.104f;                                // exact clear upper endpoint
    rows[3 * MB_INST + 11] = nextafterf(0.104f, 1.0f);              // just above 0.104 -> general
    rows[4 * MB_INST + 11] = 0.105f;                                // threshold midpoint -> general
    rows[5 * MB_INST + 11] = nextafterf(0.106f, 0.0f);              // just below 0.106 -> general
    rows[6 * MB_INST + 11] = 0.106f;                                // exact regular lower endpoint
    rows[7 * MB_INST + 11] = 0.20f;                                 // transition (0.106 < a < 0.305)
    rows[8 * MB_INST + 11] = 0.404f;                                // regular
    rows[9 * MB_INST + 11] = 0.404f; rows[9 * MB_INST + 23] = -1.0f; // bubble tail
    rows[10 * MB_INST + 11] = 0.0f;  rows[10 * MB_INST + 23] = -1.0f; // clear bubble tail
    CHECK(liquid_single_kind(rows, 0, 1) == MB_KIND_LIQUID_CLEAR);
    CHECK(liquid_single_kind(rows, 1, 2) == MB_KIND_LIQUID_CLEAR);
    CHECK(liquid_single_kind(rows, 2, 3) == MB_KIND_LIQUID_CLEAR);
    CHECK(liquid_single_kind(rows, 0, 3) == MB_KIND_LIQUID_CLEAR);
    CHECK(liquid_single_kind(rows, 3, 4) == MB_KIND_LIQUID_SINGLE);
    CHECK(liquid_single_kind(rows, 4, 5) == MB_KIND_LIQUID_SINGLE);
    CHECK(liquid_single_kind(rows, 5, 6) == MB_KIND_LIQUID_SINGLE);
    CHECK(liquid_single_kind(rows, 6, 7) == MB_KIND_LIQUID_REG);
    CHECK(liquid_single_kind(rows, 7, 8) == MB_KIND_LIQUID_REG);
    CHECK(liquid_single_kind(rows, 8, 9) == MB_KIND_LIQUID_REG);
    CHECK(liquid_single_kind(rows, 6, 9) == MB_KIND_LIQUID_REG);
    CHECK(liquid_single_kind(rows, 0, 9) == MB_KIND_LIQUID_SINGLE);
    CHECK(liquid_single_kind(rows, 9, 10) == MB_KIND_LIQUID_SINGLE);
    CHECK(liquid_single_kind(rows, 10, 11) == MB_KIND_LIQUID_SINGLE);
  }
  // 2) Bit-exact pixel parity between specialized kpipe[14]/kpipe[15] and general kpipe[13] / mpipe.
  const double W = 240.0, H = 200.0, sc = 2.0;
  glass_free();
  mb_render_adaptive_reset();
  mb_render_init_offscreen(W, H, sc);
  for (int k = 0; k < MB_KINDS; k++) if (has_own_pipe(k)) (void)kind_pipe(mpipe, k);
  dispatch_group_wait(kinds_made, DISPATCH_TIME_FOREVER);
  CHECK(kpipe[MB_KIND_LIQUID_SINGLE] != nil && kpipe[MB_KIND_LIQUID_REG] != nil && kpipe[MB_KIND_LIQUID_CLEAR] != nil);

  int tw = (int)off_target.width, th = (int)off_target.height;
  size_t bytes = (size_t)tw * th * 4;
  float insts[7 * MB_INST];
  memset(insts, 0, sizeof insts);
  int n = 0;
  // Background bands with strong chroma contrast so refraction/rim/tint differences show up immediately.
  float *r = insts + (size_t)n++ * MB_INST;
  r[0] = 0; r[1] = 0; r[2] = W; r[3] = H; r[5] = 0; r[8] = 0.96; r[9] = 0.96; r[10] = 0.98; r[11] = 1.0;
  r[18] = W; r[19] = H;
  r = insts + (size_t)n++ * MB_INST;
  r[0] = 0; r[1] = 10; r[2] = W; r[3] = 85; r[5] = 0; r[8] = 0.92; r[9] = 0.28; r[10] = 0.14; r[11] = 1.0;
  r[18] = W; r[19] = H;
  r = insts + (size_t)n++ * MB_INST;
  r[0] = 70; r[1] = 0; r[2] = 36; r[3] = H; r[5] = 0; r[8] = 0.12; r[9] = 0.30; r[10] = 0.85; r[11] = 1.0;
  r[18] = W; r[19] = H;
  // (a) Clear lifted tab droplet (a=0.0, blur=-18 -> isRoleTab modern droplet -> kpipe[15])
  r = insts + (size_t)n++ * MB_INST;
  r[0] = 12; r[1] = 16; r[2] = 96; r[3] = 54; r[4] = 27; r[5] = 6; r[6] = 1.0; r[7] = -18.0;
  r[8] = 1.0; r[9] = 1.0; r[10] = 1.0; r[11] = 0.0; r[12] = 0.7; r[13] = 10.0; r[15] = 1.0;
  r[18] = W; r[19] = H; r[20] = -101.0; r[22] = 0.18;
  // (b) Clear veil with negative adaptive+spotlight c2.z (a=0.102, spot at center (48,27) -> kpipe[15])
  r = insts + (size_t)n++ * MB_INST;
  r[0] = 124; r[1] = 16; r[2] = 96; r[3] = 54; r[4] = 20; r[5] = 6; r[6] = 1.0; r[7] = 2.0;
  r[8] = 1.0; r[9] = 1.0; r[10] = 1.0; r[11] = 0.102; r[12] = 0.6; r[13] = 8.0; r[14] = -2490936.0; r[15] = 1.0;
  r[18] = W; r[19] = H; r[20] = -102.0;
  // (c) Regular transition (0.106 < a=0.20 < 0.305 -> kpipe[14])
  r = insts + (size_t)n++ * MB_INST;
  r[0] = 12; r[1] = 96; r[2] = 96; r[3] = 54; r[4] = 20; r[5] = 6; r[6] = 1.0; r[7] = 4.0;
  r[8] = 1.0; r[9] = 1.0; r[10] = 1.0; r[11] = 0.20; r[12] = 0.6; r[13] = 8.0; r[15] = 1.0;
  r[18] = W; r[19] = H; r[20] = -103.0;
  // (d) Regular standard (a=0.404 -> kpipe[14])
  r = insts + (size_t)n++ * MB_INST;
  r[0] = 124; r[1] = 96; r[2] = 96; r[3] = 54; r[4] = 20; r[5] = 6; r[6] = 1.0; r[7] = 6.0;
  r[8] = 1.0; r[9] = 1.0; r[10] = 1.0; r[11] = 0.404; r[12] = 0.6; r[13] = 10.0; r[15] = 1.0;
  r[18] = W; r[19] = H; r[20] = -104.0;

  // Render once with kpipe[14]/kpipe[15] active, once with both temporarily pointed to kpipe[13], once to mpipe.
  id<MTLRenderPipelineState> saved14 = kpipe[MB_KIND_LIQUID_REG];
  id<MTLRenderPipelineState> saved15 = kpipe[MB_KIND_LIQUID_CLEAR];
  uint8_t *px_spec = NULL, *px_s13 = NULL, *px_mp = NULL;
  for (int pass = 0; pass < 3; pass++) {
    kpipe[MB_KIND_LIQUID_REG] = (pass == 0) ? saved14 : (pass == 1 ? kpipe[MB_KIND_LIQUID_SINGLE] : mpipe);
    kpipe[MB_KIND_LIQUID_CLEAR] = (pass == 0) ? saved15 : (pass == 1 ? kpipe[MB_KIND_LIQUID_SINGLE] : mpipe);
    glass_free();
    mb_render_adaptive_reset();
    mb_host_render_dirty(0, 0, W, H);
    double tm[2];
    mb_render_draw_timed(insts, n, 0.96, 0.96, 0.98, tm);
    int rw_w = 0, rw_h = 0;
    uint8_t *got = read_texture(off_target, &rw_w, &rw_h);
    CHECK(got != NULL && rw_w == tw && rw_h == th);
    if (pass == 0) px_spec = got;
    else if (pass == 1) px_s13 = got;
    else px_mp = got;
  }
  kpipe[MB_KIND_LIQUID_REG] = saved14;
  kpipe[MB_KIND_LIQUID_CLEAR] = saved15;
  CHECK(px_spec && px_s13 && px_mp);
  int max_d13 = 0, max_dmp = 0;
  if (px_spec && px_s13 && px_mp) {
    for (size_t i = 0; i < bytes; i++) {
      int d1 = abs((int)px_spec[i] - (int)px_s13[i]);
      int d2 = abs((int)px_spec[i] - (int)px_mp[i]);
      if (d1 > max_d13) max_d13 = d1;
      if (d2 > max_dmp) max_dmp = d2;
    }
    CHECK(max_d13 == 0 && memcmp(px_spec, px_s13, bytes) == 0);
    CHECK(max_dmp == 0 && memcmp(px_spec, px_mp, bytes) == 0);
  }
  free(px_spec);
  free(px_s13);
  free(px_mp);
  if (failed == f0) printf("apple_render_batch_test: liquid_single specialization parity ok (diff13=%d diffmp=%d)\n", max_d13, max_dmp);
}

// A frame's completed handler that found its window in its slot, then the window let go of (mb_render_forget) and
// the slot given to a new window before it records the frame's outcome: it records nothing there (no failure, back-off
// or retry of the window before carried into the new one, nor the new one's own back-off cleared by its success);
// a window not let go of meanwhile has its failure recorded and its frame asked again as before.
static dispatch_semaphore_t rec_gate_at, rec_gate_go, rec_gate_done;
static atomic_int rec_gate_armed;
static int rec_gate(int wid, int done) {
  if (done) {
    dispatch_semaphore_signal(rec_gate_done);
    return 0;
  }
  if (wid != 1 || !atomic_exchange(&rec_gate_armed, 0)) return 0;
  dispatch_semaphore_signal(rec_gate_at);
  if (dispatch_semaphore_wait(rec_gate_go, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)) != 0) {
    fprintf(stderr, "apple_render_batch_test: stale_gpu_record: gate go timed out\n");
    _exit(1);
  }
  return 1;
}

// (a gate not reached or not let go of in time: stopped here, so no handler late for it touches the next case's
// semaphores)
static void rec_wait(dispatch_semaphore_t sem, const char *what) {
  if (dispatch_semaphore_wait(sem, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0) return;
  fprintf(stderr, "apple_render_batch_test: stale_gpu_record: %s timed out\n", what);
  _exit(1);
}

static void rec_reopen(CAMetalLayer *layer2) {
  mb_render_forget(1);
  mb_render_use(1);
  mb_render_init(layer2);
  mb_render_set_size(400, 300, 2);
}

// (window 1's frame drawn, its completed handler held at the gate; `forget`: the window let go of there and the slot
// given to a new window, `new_streak` > 0 a back-off of its own; then let go on)
static void rec_frame(CAMetalLayer *layer2, Scene *s, int shade, int fail, int forget, int new_streak,
                      uint64_t new_until) {
  mb_render_use(1);
  // (every frame's completed handler before it run first: one late for a window before takes no failure meant for it)
  main_queue_run();
  atomic_store(&mb_test_cb_fail, fail);
  rec_gate_at = dispatch_semaphore_create(0);
  rec_gate_go = dispatch_semaphore_create(0);
  rec_gate_done = dispatch_semaphore_create(0);
  atomic_store(&rec_gate_armed, 1);
  plain_frame(s, shade);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s->d, s->n, 1, 1, 1);
  rec_wait(rec_gate_at, "gate reached");
  if (forget) {
    rec_reopen(layer2);
    if (new_streak > 0) {
      atomic_store(&render_wins[1].gpu_fail_streak, new_streak);
      atomic_store(&render_wins[1].gpu_backoff_until_us, new_until);
    }
  }
  dispatch_semaphore_signal(rec_gate_go);
  // (its outcome recorded, or not, before anything is looked at: however late Metal's thread wakes)
  rec_wait(rec_gate_done, "outcome recorded");
  main_queue_run();
  atomic_store(&rec_gate_armed, 0);
  atomic_store(&mb_test_cb_fail, 0);
}

static void rec_pump(double secs) {
  double end = CACurrentMediaTime() + secs;
  while (CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
}

static void test_stale_gpu_record(CAMetalLayer *layer, CAMetalLayer *layer2) {
  int f0 = failed;
  Scene s = {.W = 400, .H = 300};
  mb_render_use(0);
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  mb_render_use(1);
  rec_reopen(layer2);
  mb_render_set_retry_hook(retry_hook_count);
  atomic_store_explicit(&cb_record_test_gate, rec_gate, memory_order_release);
  MBRenderWin *w1 = &render_wins[1];
  // 1. not let go of: its failure recorded, its frame asked again of it after the back-off
  retry_hook_n = 0;
  rec_frame(layer2, &s, 40, 1, 0, 0, 0);
  CHECK(atomic_load(&w1->gpu_failed) == 1 && atomic_load(&w1->gpu_fail_streak) == 1);
  CHECK(atomic_load(&w1->gpu_backoff_until_us) > 0);
  {
    double end = CACurrentMediaTime() + 5.0;
    while (retry_hook_n == 0 && CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
  }
  CHECK(retry_hook_n == 1 && retry_hook_wid == 1);
  // 2. failed, the window let go of and the slot given to a new one before the failure is recorded: the new window
  // starts clean, and no retry of the window before is asked of it
  rec_reopen(layer2);
  rec_pump(0.1);
  retry_hook_n = 0;
  rec_frame(layer2, &s, 80, 1, 1, 0, 0);
  CHECK(atomic_load(&w1->gpu_failed) == 0 && atomic_load(&w1->missed) == 0);
  CHECK(atomic_load(&w1->gpu_fail_streak) == 0 && atomic_load(&w1->gpu_backoff_until_us) == 0);
  CHECK(gpu_retry_state[1].due_us == 0);
  rec_pump(0.25);
  CHECK(retry_hook_n == 0);
  // 3. completed, the slot given to a new window in back-off of its own before the success is recorded: its back-off
  // kept, not cleared by the window before's success
  uint64_t until = (uint64_t)(CACurrentMediaTime() * 1e6) + 10000000ULL;
  rec_frame(layer2, &s, 120, 0, 1, 2, until);
  CHECK(atomic_load(&w1->gpu_fail_streak) == 2 && atomic_load(&w1->gpu_backoff_until_us) == until);
  atomic_store_explicit(&cb_record_test_gate, NULL, memory_order_release);
  // 4. a retry asked of the window before, the slot given to a new window before it comes due: it never comes to the
  // new one, nor does one asked late for the window before (its epoch) take the new one's place; the new window's own
  // comes as asked
  rec_reopen(layer2);
  rec_pump(0.1);
  retry_hook_n = 0;
  unsigned old_fep = atomic_load(&win_forget_epoch[1]);
  gpu_schedule_retry(w1, 40);
  CHECK(gpu_retry_state[1].due_us != 0);
  rec_reopen(layer2);
  os_unfair_lock_lock(&gpu_retry_mu);
  uint64_t due0 = gpu_retry_state[1].due_us;
  uint32_t gen0 = gpu_retry_state[1].gen;
  os_unfair_lock_unlock(&gpu_retry_mu);
  CHECK(due0 == 0);
  gpu_schedule_retry_for(w1, 10, 0, old_fep);
  os_unfair_lock_lock(&gpu_retry_mu);
  CHECK(gpu_retry_state[1].due_us == due0 && gpu_retry_state[1].gen == gen0);
  os_unfair_lock_unlock(&gpu_retry_mu);
  rec_pump(0.15);
  CHECK(retry_hook_n == 0);
  gpu_schedule_retry(w1, 10);
  {
    double end = CACurrentMediaTime() + 5.0;
    while (retry_hook_n == 0 && CACurrentMediaTime() < end) CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.005, false);
  }
  CHECK(retry_hook_n == 1 && retry_hook_wid == 1);
  mb_render_set_retry_hook(NULL);
  rec_reopen(layer2);
  present_drain();
  mb_render_use(0);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: stale_gpu_record ok\n");
}

// ---- GPU 3D set_api (swap refusal + NULL uninstall) & post-pass composite-cache invalidation ----
static const char *g3d_t_bn(void) { return "test-mock"; }
static void g3d_t_free(void *p) { free(p); }
static int64_t g3d_t_adopt(const mb_gpu3d_host_device *h, char **e) {
  (void)h;
  (void)e;
  return 77;
}
static int g3d_t_caps(int64_t d, mb_gpu3d_host_caps *o, char **e) {
  (void)d;
  (void)e;
  o->max_texture_dim = 8192;
  o->msaa_4x = 1;
  o->float_targets = 1;
  o->float_msaa = 1;
  o->depth_resolve_4x = 1;
  o->bgra8_targets = 1;
  return 0;
}
static void g3d_t_close(int64_t d) { (void)d; }
static int64_t g3d_t_bnew(int64_t d, int u, const void *p, int64_t l, char **e) {
  (void)d;
  (void)u;
  (void)p;
  (void)l;
  (void)e;
  return 1;
}
static int g3d_t_bupd(int64_t d, int64_t b, int64_t o, const void *p, int64_t l, char **e) {
  (void)d;
  (void)b;
  (void)o;
  (void)p;
  (void)l;
  (void)e;
  return 0;
}
static void g3d_t_bdel(int64_t d, int64_t b) {
  (void)d;
  (void)b;
}
static int64_t g3d_t_twrap(int64_t d, const mb_gpu3d_host_texture *t, char **e) {
  (void)d;
  (void)t;
  (void)e;
  return 2;
}
static void g3d_t_tdel(int64_t d, int64_t t) {
  (void)d;
  (void)t;
}
static int64_t g3d_t_snew(int64_t d, int a, int b, int c, int f, int g, char **e) {
  (void)d;
  (void)a;
  (void)b;
  (void)c;
  (void)f;
  (void)g;
  (void)e;
  return 3;
}
static void g3d_t_sdel(int64_t d, int64_t s) {
  (void)d;
  (void)s;
}
static int64_t g3d_t_rwrap(int64_t d, const mb_gpu3d_host_texture *t, int df, int s, char **e) {
  (void)d;
  (void)t;
  (void)df;
  (void)s;
  (void)e;
  return 4;
}
static void g3d_t_rdel(int64_t d, int64_t r) {
  (void)d;
  (void)r;
}
static int64_t g3d_t_pnew(int64_t d, const void *p, int64_t l, char **e) {
  (void)d;
  (void)p;
  (void)l;
  (void)e;
  return 5;
}
static void g3d_t_pdel(int64_t d, int64_t p) {
  (void)d;
  (void)p;
}
static int g3d_t_pass(int64_t d, int64_t rt, const void *p, int64_t l, void *cmd, char **e) {
  (void)d;
  (void)rt;
  (void)p;
  (void)l;
  (void)cmd;
  (void)e;
  return 0;
}

static void test_gpu3d_set_api_and_slot_invalidation(void) {
  int f0 = failed;
  // Two distinct, 100% valid function tables (verifies N05: swapping tables is refused by guard,
  // not by mb_gpu3d_api_valid rejecting a zeroed struct).
  mb_gpu3d_host_api api_a = {
      .struct_size = sizeof(mb_gpu3d_host_api),
      .version = 1,
      .backend_name = g3d_t_bn,
      .free_fn = g3d_t_free,
      .device_adopt = g3d_t_adopt,
      .device_caps = g3d_t_caps,
      .device_close = g3d_t_close,
      .buffer_new = g3d_t_bnew,
      .buffer_update = g3d_t_bupd,
      .buffer_destroy = g3d_t_bdel,
      .texture_wrap = g3d_t_twrap,
      .texture_destroy = g3d_t_tdel,
      .sampler_new = g3d_t_snew,
      .sampler_destroy = g3d_t_sdel,
      .rt_wrap = g3d_t_rwrap,
      .rt_destroy = g3d_t_rdel,
      .pipeline_new = g3d_t_pnew,
      .pipeline_destroy = g3d_t_pdel,
      .render_pass_host = g3d_t_pass,
  };
  mb_gpu3d_host_api api_b = api_a;

  if (!mb_host_gpu3d_set_api(&api_a)) {
    fprintf(stderr, "gpu3d_set_api: initial install failed\n");
    failed++;
    return;
  }
  if (!mb_host_gpu3d_set_api(&api_a)) {
    fprintf(stderr, "gpu3d_set_api: idempotent install failed\n");
    failed++;
  }
  // Create a live buffer on api_a, then attempt to swap to valid api_b -> MUST be refused.
  uint8_t bdata[4] = {1, 2, 3, 4};
  if (!mb_host_gpu3d_buffer_create(1, 0, bdata, 4)) {
    fprintf(stderr, "gpu3d_set_api: buffer_create failed\n");
    failed++;
  }
  if (mb_host_gpu3d_set_api(&api_b) != 0) {
    fprintf(stderr, "gpu3d_set_api: swapping to a different valid table must be refused\n");
    failed++;
  }
  int32_t counts[5] = {0};
  mb_host_gpu3d_live_counts(counts);
  if (counts[0] != 1) {
    fprintf(stderr, "gpu3d_set_api: live buffer must remain after refused swap (got %d)\n", counts[0]);
    failed++;
  }

  // Verify A05: after a successful mb_host_gpu3d_pass_run a glass slot over target_layer_id is not shown again and
  // shown_ok is cleared; the slot itself is the presenting queue's, which lets go of it as it next looks (slot_same).
  int32_t test_lid = 4000099;
  float under_inst[MB_INST];
  memset(under_inst, 0, sizeof(under_inst));
  under_inst[20] = (float)(MB_LAYER_TEX + test_lid);
  GlassSlot saved_slot = slots[0];
  int saved_kept = kept_ok;
  int saved_shown = shown_ok;
  int saved_shown1 = render_wins[1].win_shown_ok;
  render_wins[1].win_shown_ok = 1;
  slots[0].valid = 1;
  slots[0].under = under_inst;
  slots[0].under_n = MB_INST;
  slots[0].picked = 1;
  slots[0].whole = 0;
  slots[0].rev = 0;
  slots[0].owner = slot_owner();
  slots[0].gamut_p3 = at_gamut_p3 ? 1 : 0;
  slots[0].grab = (Grab){0};
  memset(slots[0].key, 0, sizeof slots[0].key);
  kept_ok = 1;
  shown_ok = 1;

  // Minimal valid 0-draw pass blob (12 i32s = 48 bytes)
  int32_t pass_words[12] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 16, 16, 0};
  float f1 = 1.0f;
  memcpy(&pass_words[4], &f1, 4);
  memcpy(&pass_words[6], &f1, 4);
  int pass_ok = mb_host_gpu3d_pass_run(test_lid, 16, 16, 0, (const uint8_t *)pass_words, sizeof(pass_words));
  if (!pass_ok) {
    fprintf(stderr, "gpu3d_slot_inval: pass_run failed\n");
    failed++;
  }
  CHECK(slots[0].valid && (!rw || !shown_ok));
  {
    // (the capture the next frame makes: the same instances, their layer as it is now)
    float *saved_now = under_now;
    size_t saved_n = under_now_n;
    int32_t saved_picked = under_picked, saved_whole = under_whole;
    const double key0[7] = {0};
    under_now = under_inst;
    under_now_n = MB_INST;
    under_picked = 1;
    under_whole = 0;
    under_rev = 0;
    CHECK(slot_same(&(Grab){0}, key0) == 0);
    under_rev = tex_rev_of(MB_LAYER_TEX + test_lid);
    CHECK(under_rev > 0 && slot_same(&(Grab){0}, key0) == -1 && !slots[0].valid);
    under_now = saved_now;
    under_now_n = saved_n;
    under_picked = saved_picked;
    under_whole = saved_whole;
  }
  // (the windows share the layers: another one's frame of the same numbers is not the one it shows either)
  CHECK(render_wins[1].win_shown_ok == 0);
  slots[0] = saved_slot;
  kept_ok = saved_kept;
  shown_ok = saved_shown;
  render_wins[1].win_shown_ok = saved_shown1;
  mb_host_layer_destroy(test_lid);

  // NULL uninstall clears native tables and allows installing api_b cleanly.
  if (!mb_host_gpu3d_set_api(NULL)) {
    fprintf(stderr, "gpu3d_set_api: NULL uninstall failed\n");
    failed++;
  }
  mb_host_gpu3d_live_counts(counts);
  if (counts[0] != 0 || counts[3] != 0) {
    fprintf(stderr, "gpu3d_set_api: NULL uninstall left live objects (%d, %d)\n", counts[0], counts[3]);
    failed++;
  }
  if (!mb_host_gpu3d_set_api(&api_b)) {
    fprintf(stderr, "gpu3d_set_api: reinstall after NULL uninstall failed\n");
    failed++;
  }
  (void)mb_host_gpu3d_set_api(NULL);
  if (failed == f0) {
    printf("apple_render_batch_test: gpu3d_set_api_and_slot_invalidation ok\n");
  }
}

// Pipelines compiled aside. Each job waits in `run` until it is let go, or
// dropped: the bridge's own stop then too.
enum { G3D_J_MAX = 16 };
static dispatch_semaphore_t g3d_j_go[G3D_J_MAX], g3d_j_begun, g3d_j_ended, g3d_j_woken;
static atomic_int g3d_j_n, g3d_j_dropped, g3d_j_fails, g3d_j_finished;
static atomic_int g3d_j_draws, g3d_j_targets;

static int64_t g3d_j_new(int64_t d, const void *p, int64_t l, char **e) {
  (void)d;
  (void)p;
  (void)l;
  (void)e;
  int n = atomic_fetch_add(&g3d_j_n, 1);
  if (n >= G3D_J_MAX) abort();
  g3d_j_go[n] = dispatch_semaphore_create(0);
  return n + 1;
}
static int g3d_j_run(int64_t j) {
  dispatch_semaphore_signal(g3d_j_begun);
  dispatch_semaphore_wait(g3d_j_go[j - 1], DISPATCH_TIME_FOREVER);
  dispatch_semaphore_signal(g3d_j_ended);
  return 0;
}
static int g3d_j_finish(int64_t d, int64_t j, int64_t *out, int64_t cap, int32_t *failed_index, char **e) {
  (void)d;
  (void)j;
  atomic_fetch_add(&g3d_j_finished, 1);
  if (atomic_load(&g3d_j_fails)) {
    *failed_index = 0;
    *e = strdup("does not compile");
    return -1;
  }
  for (int64_t i = 0; i < cap; i++) out[i] = 100 + i;
  return (int)cap;
}
static void g3d_j_drop(int64_t j) {
  atomic_fetch_add(&g3d_j_dropped, 1);
  dispatch_semaphore_signal(g3d_j_go[j - 1]);
}
static int g3d_j_pnews(int64_t d, const void *p, int64_t l, int64_t *out, int64_t cap, int32_t *failed_index, char **e) {
  (void)d;
  (void)p;
  (void)l;
  (void)out;
  (void)cap;
  (void)failed_index;
  (void)e;
  // (never here: nothing is compiled by the thread that draws)
  abort();
}
static int64_t g3d_j_rwrap(int64_t d, const mb_gpu3d_host_texture *t, int df, int s, char **e) {
  atomic_fetch_add(&g3d_j_targets, 1);
  return g3d_t_rwrap(d, t, df, s, e);
}
static int g3d_j_pass(int64_t d, int64_t rt, const void *p, int64_t l, void *cmd, char **e) {
  atomic_fetch_add(&g3d_j_draws, 1);
  return g3d_t_pass(d, rt, p, l, cmd, e);
}
static void g3d_j_wake(void) { dispatch_semaphore_signal(g3d_j_woken); }
static int g3d_j_got(dispatch_semaphore_t s, double secs) {
  return dispatch_semaphore_wait(s, dispatch_time(DISPATCH_TIME_NOW, (int64_t)(secs * 1e9))) == 0;
}

static void g3d_j_i32(NSMutableData *d, int32_t v) { [d appendBytes:&v length:4]; }
static void g3d_j_str(NSMutableData *d, const char *s) {
  g3d_j_i32(d, (int32_t)strlen(s));
  [d appendBytes:s length:strlen(s)];
}
static NSData *g3d_j_desc(void) {
  NSMutableData *d = [NSMutableData data];
  const char *strs[] = {"", "", "m", "vs", "fs"};
  for (int i = 0; i < 5; i++) g3d_j_str(d, strs[i]);
  // no uniforms or textures, one Float32x2 of 8 bytes, 8-bit color, no depth, 1 sample, plain triangles, no blending
  const int32_t rest[] = {0, 0, 8, 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0};
  [d appendBytes:rest length:sizeof(rest)];
  return d;
}
static NSData *g3d_j_frame(int n) {
  NSMutableData *d = [NSMutableData data];
  NSData *desc = g3d_j_desc();
  g3d_j_i32(d, n);
  for (int i = 0; i < n; i++) {
    g3d_j_i32(d, (int32_t)desc.length);
    [d appendData:desc];
  }
  return d;
}
// Draws a triangle with pipeline `id` and buffer `vb` on a 16 x 16 layer, out of texture `tid` (0: none).
static int g3d_j_draw_of(int lid, int32_t id, int32_t vb, int32_t tid) {
  int32_t w[32] = {1, 0, 0, 0, 0, 0, 0, 0, 0, 16, 16, 1, id, 1, vb, 0, 0, 3, 0, 1, 0, tid ? 1 : 0};
  float one = 1.0f;
  memcpy(&w[4], &one, 4);
  memcpy(&w[6], &one, 4);
  if (tid) w[24] = tid, w[25] = 1;
  return mb_host_gpu3d_pass_run(lid, 16, 16, 0, (const uint8_t *)w, tid ? 31 * 4 : 27 * 4);
}
static int g3d_j_draw(int lid, int32_t id) { return g3d_j_draw_of(lid, id, 1, 0); }

static void test_gpu3d_pipelines_aside(CAMetalLayer *layer) {
  int f0 = failed;
  mb_render_use(0);
  mb_render_init(layer);
  mb_gpu3d_host_api api = {
      .struct_size = sizeof(mb_gpu3d_host_api),
      .version = 1,
      .backend_name = g3d_t_bn,
      .free_fn = g3d_t_free,
      .device_adopt = g3d_t_adopt,
      .device_caps = g3d_t_caps,
      .device_close = g3d_t_close,
      .buffer_new = g3d_t_bnew,
      .buffer_update = g3d_t_bupd,
      .buffer_destroy = g3d_t_bdel,
      .texture_wrap = g3d_t_twrap,
      .texture_destroy = g3d_t_tdel,
      .sampler_new = g3d_t_snew,
      .sampler_destroy = g3d_t_sdel,
      .rt_wrap = g3d_j_rwrap,
      .rt_destroy = g3d_t_rdel,
      .pipeline_new = g3d_t_pnew,
      .pipelines_new = g3d_j_pnews,
      .pipeline_destroy = g3d_t_pdel,
      .render_pass_host = g3d_j_pass,
      .pipeline_job_new = g3d_j_new,
      .pipeline_job_run = g3d_j_run,
      .pipeline_job_finish = g3d_j_finish,
      .pipeline_job_drop = g3d_j_drop,
  };
  const int lid = 4000101;
  g3d_j_begun = dispatch_semaphore_create(0);
  g3d_j_ended = dispatch_semaphore_create(0);
  g3d_j_woken = dispatch_semaphore_create(0);
  CHECK(mb_host_gpu3d_set_api(&api) == 1);
  uint8_t tri[24] = {0};
  CHECK(mb_host_gpu3d_buffer_create(1, 0, tri, sizeof tri) == 1);
  CHECK(gpu3d_exec.ways.spawn == apple_gpu3d_spawn && gpu3d_exec.ways.wake == mb_host_wake_now);
  gpu3d_exec.ways.wake = g3d_j_wake;

  // 1. until they are compiled a pass that draws with them is refused, with no target made for it and none given back
  const int32_t two[2] = {1, 2};
  NSData *f2 = g3d_j_frame(2), *f1 = g3d_j_frame(1), *one = g3d_j_desc();
  CHECK(mb_host_gpu3d_pipelines_start(two, 2, f2.bytes, (int64_t)f2.length) == 1);
  CHECK(mb_host_gpu3d_pipeline_status(1) == 0 && mb_host_gpu3d_pipeline_status(2) == 0);
  // (it waits: that is all there is against it)
  CHECK(g3d_j_draw(lid, 2) == 0 && mb_host_gpu3d_last_error() == MB_GPU3D_ERR_WAITS);
  CHECK(layer_tex_of(lid) == nil && atomic_load(&g3d_j_targets) == 0 && atomic_load(&g3d_j_draws) == 0);
  CHECK(!g3d_j_got(g3d_j_woken, 0));
  dispatch_semaphore_signal(g3d_j_go[0]);
  CHECK(g3d_j_got(g3d_j_woken, 30));
  CHECK(atomic_load(&g3d_j_finished) == 0);
  CHECK(mb_host_gpu3d_pipeline_status(1) == 1 && mb_host_gpu3d_pipeline_status(2) == 1);
  CHECK(atomic_load(&g3d_j_finished) == 1);
  CHECK(g3d_j_draw(lid, 99) == 0 && mb_host_gpu3d_last_error() == MB_GPU3D_ERR_INVALID);
  CHECK(g3d_j_draw(lid, 2) == 1 && mb_host_gpu3d_last_error() == MB_GPU3D_ERR_NONE);
  CHECK(layer_tex_of(lid) != nil && atomic_load(&g3d_j_draws) == 1);

  // 2. one that does not compile asks for a frame as well: whoever waits for it has to be told
  atomic_store(&g3d_j_fails, 1);
  CHECK(mb_host_gpu3d_pipeline_start(3, one.bytes, (int64_t)one.length) == 1);
  // (a refused pass leaves its target all it had made for it: the next one that is drawn wraps nothing again)
  CHECK(g3d_j_draw(lid, 3) == 0 && g3d_j_draw(lid, 2) == 1 && atomic_load(&g3d_j_targets) == 1);
  // (what else is against it is said while it compiles: a buffer or a layer that is not there, its own target)
  CHECK(mb_host_gpu3d_sampler_create(1, 0, 0, 0, 0, 0) == 1);
  const struct { int lid, vb, tid, err; } odd[] = {
      {lid + 1, 1, MB_LAYER_TEX + lid, MB_GPU3D_ERR_WAITS}, {lid + 1, 99, 0, MB_GPU3D_ERR_INVALID},
      {lid + 1, 1, MB_LAYER_TEX + lid + 2, MB_GPU3D_ERR_INVALID}, {lid, 1, MB_LAYER_TEX + lid, MB_GPU3D_ERR_INVALID},
      {0, 1, 0, MB_GPU3D_ERR_INVALID}};
  for (size_t i = 0; i < sizeof(odd) / sizeof(odd[0]); i++) {
    CHECK(g3d_j_draw_of(odd[i].lid, 3, odd[i].vb, odd[i].tid) == 0);
    if (mb_host_gpu3d_last_error() != odd[i].err) fprintf(stderr, "odd %zu: %d\n", i, mb_host_gpu3d_last_error());
    CHECK(mb_host_gpu3d_last_error() == odd[i].err);
  }
  dispatch_semaphore_signal(g3d_j_go[1]);
  CHECK(g3d_j_got(g3d_j_woken, 30));
  CHECK(mb_host_gpu3d_pipeline_status(3) == -1);
  atomic_store(&g3d_j_fails, 0);

  // 3. in the background the app may be stopped at any moment: the compile is let go of, and begun again in front
  CHECK(mb_host_gpu3d_pipelines_start((int32_t[]){4}, 1, f1.bytes, (int64_t)f1.length) == 1);
  int dropped = atomic_load(&g3d_j_dropped);
  mb_render_background();
  CHECK(atomic_load(&g3d_j_dropped) == dropped + 1 && atomic_load(&g3d_j_n) == 3);
  CHECK(mb_host_gpu3d_pipeline_status(4) == 0);
  CHECK(mb_host_gpu3d_pipeline_start(5, one.bytes, (int64_t)one.length) == 1);
  CHECK(mb_host_gpu3d_pipeline_status(5) == 0 && atomic_load(&g3d_j_n) == 3);
  mb_render_foreground();
  CHECK(atomic_load(&g3d_j_n) == 5);
  CHECK(mb_host_gpu3d_pipeline_status(4) == 0 && mb_host_gpu3d_pipeline_status(5) == 0);
  dispatch_semaphore_signal(g3d_j_go[3]);
  dispatch_semaphore_signal(g3d_j_go[4]);
  CHECK(g3d_j_got(g3d_j_woken, 30) && g3d_j_got(g3d_j_woken, 30));
  CHECK(mb_host_gpu3d_pipeline_status(4) == 1 && mb_host_gpu3d_pipeline_status(5) == 1);

  // 4. released, or everything reset, during the compile: the worker ends, nothing of it is taken, no frame asked for
  CHECK(mb_host_gpu3d_pipeline_start(6, one.bytes, (int64_t)one.length) == 1);
  CHECK(mb_host_gpu3d_pipeline_start(7, one.bytes, (int64_t)one.length) == 1);
  // (the two of them at once, as the five before them have begun)
  for (int i = 0; i < 7; i++) CHECK(g3d_j_got(g3d_j_begun, 30));
  int finished = atomic_load(&g3d_j_finished);
  mb_host_gpu3d_pipeline_destroy(6);
  CHECK(mb_host_gpu3d_pipeline_status(6) == -1 && mb_host_gpu3d_pipeline_status(7) == 0);
  mb_host_gpu3d_reset();
  CHECK(mb_host_gpu3d_pipeline_status(7) == -1 && mb_host_gpu3d_pipeline_status(1) == -1);
  for (int i = 0; i < 7; i++) CHECK(g3d_j_got(g3d_j_ended, 30));
  CHECK(!g3d_j_got(g3d_j_woken, 0.05) && atomic_load(&g3d_j_finished) == finished);

  CHECK(mb_host_gpu3d_set_api(NULL) == 1);
  mb_host_layer_destroy(lid);
  if (failed == f0) printf("apple_render_batch_test: gpu3d_pipelines_aside ok\n");
}

// Closed-loop presenting (mb_render_present_busy_of, asked by mac_app.m's tick before it builds a frame): a window is
// busy while a frame the app built waits to be drawn (never a settle step's) or the presenting queue waits on a
// drawable for it, each window alone; out of range or let go of, never. A tick that builds only when its window is not
// busy has no frame taken over (present_replaced) however long the queue is held; one that builds every tick has.
static void test_present_busy_of(CAMetalLayer *layer, CAMetalLayer *layer2) {
  int f0 = failed;
  Scene s = {.W = 400, .H = 300};
  int has = 0, queued = 0;
  ps_test_no_handler = 1;
  mb_render_use(0);
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  present_drain();
  // 1. out of range, idle
  CHECK(mb_render_present_busy_of(-1) == 0);
  CHECK(mb_render_present_busy_of(MB_WINS) == 0);
  CHECK(mb_render_present_busy_of(0) == 0);
  // 2. waiting on a drawable (the flag draw_frame holds around nextDrawable)
  atomic_store(&render_wins[0].waiting_drawable, 1);
  CHECK(mb_render_present_busy_of(0) == 1);
  atomic_store(&render_wins[0].waiting_drawable, 0);
  CHECK(mb_render_present_busy_of(0) == 0);
  // 3. a frame the app built waiting behind the held queue: busy; a settle step's frame waiting: not
  dispatch_semaphore_t gate = dispatch_semaphore_create(0);
  dispatch_async(present_q, ^{
    dispatch_semaphore_wait(gate, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
  });
  mb_render_frame_motion(0, 1.0 / 120.0, 120, 0, 0, 0, (MBFrameLink){0});
  plain_frame(&s, 30);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  pending_of(0, &has, &queued);
  CHECK(has && queued == 1);
  CHECK(mb_render_present_busy_of(0) == 1);
  os_unfair_lock_lock(&present_mu);
  render_wins[0].pending->is_settle = 1;
  os_unfair_lock_unlock(&present_mu);
  CHECK(mb_render_present_busy_of(0) == 0);
  os_unfair_lock_lock(&present_mu);
  render_wins[0].pending->is_settle = 0;
  MBFrame *a_pending = render_wins[0].pending;
  os_unfair_lock_unlock(&present_mu);
  // 4. windows apart: window 1 idle while window 0 is busy; its own frame handed over makes it busy, window 0's
  // waiting frame left as it was
  mb_render_use(1);
  mb_render_init(layer2);
  mb_render_set_size(400, 300, 2);
  CHECK(mb_render_present_busy_of(1) == 0);
  atomic_store(&render_wins[0].waiting_drawable, 1);
  CHECK(mb_render_present_busy_of(0) == 1 && mb_render_present_busy_of(1) == 0);
  atomic_store(&render_wins[0].waiting_drawable, 0);
  int32_t r0 = atomic_load(&present_replaced);
  mb_render_frame_motion(1, 1.0 / 120.0, 120, 0, 0, 0, (MBFrameLink){0});
  plain_frame(&s, 60);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(mb_render_present_busy_of(1) == 1 && mb_render_present_busy_of(0) == 1);
  os_unfair_lock_lock(&present_mu);
  CHECK(render_wins[0].pending == a_pending && render_wins[1].pending != a_pending);
  os_unfair_lock_unlock(&present_mu);
  CHECK(atomic_load(&present_replaced) == r0);
  a_pending = nil;
  // 5. let go of: never busy after, whatever it held (its frame taken back, the flag cleared)
  atomic_store(&render_wins[1].waiting_drawable, 1);
  mb_render_forget(1);
  CHECK(mb_render_present_busy_of(1) == 0);
  CHECK(atomic_load(&render_wins[1].waiting_drawable) == 0);
  mb_render_use(0);
  // 6. ticks against the held queue: one building only while not busy takes over no frame; one building every tick
  // takes over each before
  r0 = atomic_load(&present_replaced);
  int built = 0;
  for (int k = 0; k < 6; k++) {
    if (mb_render_present_busy_of(0)) continue;
    plain_frame(&s, 40 + k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    built++;
  }
  CHECK(built == 0 && atomic_load(&present_replaced) == r0);
  for (int k = 0; k < 3; k++) {
    plain_frame(&s, 50 + k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
  }
  CHECK(atomic_load(&present_replaced) == r0 + 3);
  dispatch_semaphore_signal(gate);
  present_drain();
  CHECK(mb_render_present_busy_of(0) == 0);
  // (the queue free: a tick asking before each frame builds every one, none taken over)
  r0 = atomic_load(&present_replaced);
  built = 0;
  for (int k = 0; k < 4; k++) {
    present_drain();
    if (mb_render_present_busy_of(0)) continue;
    plain_frame(&s, 70 + k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    built++;
  }
  present_drain();
  CHECK(built == 4 && atomic_load(&present_replaced) == r0);
  // 7. the presenting queue truly waiting on nextDrawable (a layer of its own that holds its next nextDrawable till
  // the test lets go: busy while it waits, a tick asking first builds nothing, and not busy after). The layer says
  // when the wait has begun, so nothing here depends on how soon a loaded machine starts the queue or gives a
  // drawable back; the window's own layer is put back after, untouched.
  @autoreleasepool {
    // (INVAR_PARTIAL_CHECK draws every frame on the main thread, in its transaction: nothing then waits on the queue,
    // and the layer is never armed, or the main thread would hold itself)
    int on_queue = !partial_checking();
    int sv_tx_wait = tx_drawable_wait_ms;
    tx_drawable_wait_ms = 5000;
    MockBlockingDrawableLayer *busy_layer = [MockBlockingDrawableLayer layer];
    mb_render_init(busy_layer);
    mb_render_set_size(400, 300, 2);
    present_drain();
    if (on_queue) {
      busy_layer->entered = dispatch_semaphore_create(0);
      busy_layer->let_go = dispatch_semaphore_create(0);
      atomic_store(&busy_layer->block_next, 1);
    }
    plain_frame(&s, 90);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    if (on_queue) {
      long got = dispatch_semaphore_wait(busy_layer->entered, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC));
      CHECK(got == 0);
      CHECK(atomic_load(&render_wins[0].waiting_drawable) == 1 && mb_render_present_busy_of(0) == 1);
      // (a tick asking first builds no frame while the queue waits, none taken over)
      r0 = atomic_load(&present_replaced);
      built = 0;
      for (int k = 0; k < 3; k++) {
        if (mb_render_present_busy_of(0)) continue;
        plain_frame(&s, 91 + k);
        mb_host_render_dirty(0, 0, 400, 300);
        mb_render_present(s.d, s.n, 1, 1, 1);
        built++;
      }
      CHECK(built == 0 && atomic_load(&present_replaced) == r0);
      // (always let go, even when the wait was never seen to begin)
      atomic_store(&busy_layer->block_next, 0);
      dispatch_semaphore_signal(busy_layer->let_go);
    }
    present_drain();
    CHECK(atomic_load(&render_wins[0].waiting_drawable) == 0 && mb_render_present_busy_of(0) == 0);
    tx_drawable_wait_ms = sv_tx_wait;
  }
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  present_drain();
  ps_next_clear(&render_wins[0]);
  ps_test_no_handler = 0;
  double out[MB_PS_OUT_SLOTS];
  mb_host_present_sample(out);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: present_busy_of ok\n");
}

// A layer two windows show, written while window 0 is the one drawn: window 1's next frame, its numbers the same as
// before and only the layer's box said to differ, is drawn, not let go of as the one shown, and what its canvas then
// holds is the same bytes as the frame drawn whole. With nothing written, that frame is still let go of.
static void layer_two_frame(Scene *s, int lid, double y) {
  s->n = 0;
  add(s, 0, 0, s->W, s->H, 0, 0.95, 0.95, 0.96, 0);
  for (int i = 0; i < 12; i++) add(s, 10, 6 + i * 24, 160, 18, 0, 0.2 + 0.05 * i, 0.5, 0.8, 0)[4] = 6;
  enc_image(s, 200, y, 60, 40, MB_LAYER_TEX + lid);
}

static int layer_two_show(int wid, const Scene *s, double y) {
  mb_render_use(wid);
  mb_host_render_dirty(200, y, 60, 40);
  return mb_render_present_receipt(s->d, s->n, 1, 1, 1, 0);
}

static void test_layer_write_two_windows(CAMetalLayer *layer, CAMetalLayer *layer2) {
  int f0 = failed;
  enum { LID = 4000101, PW = 120, PH = 80 };
  static uint8_t rgba[PW * PH * 4];
  static const char *const name[] = {"upload", "render", "shader", "mesh", "destroy"};
  CHECK(mb_host_shader_create(4000101, "float4 invar_frag(float2 uv) { return float4(uv.x, 0.1, uv.y, 1.0); }", NULL,
                              NULL) == 1);
  Scene s[2] = {{.W = 400, .H = 300}, {.W = 400, .H = 300}};
  for (int i = 0; i < 2; i++) {
    mb_render_use(i);
    mb_render_init(i ? layer2 : layer);
    mb_render_set_size(400, 300, 2);
    mlayer.drawableSize = CGSizeMake(800, 600);
    layer_two_frame(&s[i], LID, i ? 150 : 40);
  }
  for (int k = 0; k < 5; k++) {
    mb_render_use(0);
    for (int i = 0; i < PW * PH; i++) {
      rgba[i * 4] = 230; rgba[i * 4 + 1] = (uint8_t)(i % PW); rgba[i * 4 + 2] = 20; rgba[i * 4 + 3] = 255;
    }
    CHECK(mb_host_layer_upload_rgba(LID, PW, PH, rgba, sizeof rgba) == 1);
    for (int i = 0; i < 2; i++) {
      // (the first said whole; the second in part, so the canvas holds it)
      mb_render_use(i);
      mb_host_render_dirty(0, 0, -1, -1);
      mb_render_present(s[i].d, s[i].n, 1, 1, 1);
      present_drain();
      add(&s[i], 300, 10, 8, 8, 0, 0.1 * k, 0.9, 0.3, 0);
      mb_host_render_dirty(300, 10, 8, 8);
      CHECK(mb_render_present_receipt(s[i].d, s[i].n, 1, 1, 1, 0) == 1);
      present_drain();
      CHECK(rw->cv_ok && shown_ok);
      CHECK(layer_two_show(i, &s[i], i ? 150 : 40) == 0);
    }
    int w = 0, h = 0;
    uint8_t *before = read_texture(render_wins[1].cv, &w, &h);
    mb_render_use(0);
    float one[MB_INST] = {0};
    one[2] = 60; one[3] = 40; one[9] = 0.8f; one[11] = 1; one[18] = 60; one[19] = 40;
    if (k == 0) {
      for (int i = 0; i < PW * PH; i++) { rgba[i * 4] = 10; rgba[i * 4 + 2] = 240; }
      CHECK(mb_host_layer_upload_rgba(LID, PW, PH, rgba, sizeof rgba) == 1);
    } else if (k == 1) {
      CHECK(mb_host_layer_render(LID, PW, PH, 2, one, 1) == 1);
    } else if (k == 2) {
      CHECK(mb_host_shader_run(4000101, LID, PW, PH, NULL, 0, NULL, 0, 0) == 1);
    } else if (k == 3) {
      CHECK(mb_host_mesh_draw_batch(LID, PW, PH, 1, NULL, 0, NULL, 0, NULL, 0) == 1);
    } else {
      mb_host_layer_destroy(LID);
    }
    CHECK(render_wins[0].win_shown_ok == 0 && render_wins[1].win_shown_ok == 0);
    for (int i = 0; i < 2; i++) {
      int shown = layer_two_show(i, &s[i], i ? 150 : 40);
      present_drain();
      if (!shown) fprintf(stderr, "layer_write_two_windows: %s: window %d's frame let go of\n", name[k], i);
      CHECK(shown == 1);
    }
    if (k < 4) {
      uint8_t *part = read_texture(render_wins[1].cv, &w, &h);
      mb_render_use(1);
      MBDirty whole = {.told = 1, .whole = 1};
      uint8_t *ref = enc_frame(&s[1], render_wins[1].cv, 0, &whole, 0, NULL);
      size_t bytes = (size_t)w * h * 4;
      CHECK(before && part && ref && w == 800 && h == 600);
      if (before && part && ref) {
        CHECK(memcmp(before, part, bytes) != 0);
        long apart = 0;
        for (size_t i = 0; i < bytes; i++) apart += part[i] != ref[i];
        if (apart) fprintf(stderr, "layer_write_two_windows: %s: %ld bytes apart\n", name[k], apart);
        CHECK(apart == 0);
      }
      free(part);
      free(ref);
    }
    free(before);
    for (int i = 0; i < 2; i++) layer_two_frame(&s[i], LID, i ? 150 : 40);
  }
  mb_host_shader_destroy(4000101);
  mb_render_forget(1);
  mb_render_use(0);
  free(s[0].d);
  free(s[1].d);
  if (failed == f0) printf("apple_render_batch_test: layer_write_two_windows ok\n");
}

// ---- A 3D pass beside frames the presenting queue has not drawn yet ----
// A stand-in 3D API whose pass really clears its target, to g3d_c_color.
static id<MTLTexture> g3d_c_rts[256];
static int g3d_c_rts_n;
static MTLClearColor g3d_c_color;
static int64_t g3d_c_rwrap(int64_t d, const mb_gpu3d_host_texture *t, int df, int s, char **e) {
  (void)d, (void)df, (void)s, (void)e;
  if (g3d_c_rts_n == 256) return 0;
  g3d_c_rts[g3d_c_rts_n++] = (__bridge id<MTLTexture>)t->texture;
  return g3d_c_rts_n;
}
static void g3d_c_rdel(int64_t d, int64_t r) {
  (void)d;
  if (r > 0) g3d_c_rts[r - 1] = nil;
}
static int g3d_c_refuse;
static int64_t g3d_c_depth(int64_t d, int w, int h, int fmt, int df, int samples, int mips, char **e) {
  (void)d, (void)w, (void)h, (void)fmt, (void)df, (void)samples, (void)mips, (void)e;
  return g3d_c_rts_n < 256 ? ++g3d_c_rts_n : 0;
}
static int g3d_c_pass(int64_t d, int64_t rt, const void *p, int64_t l, void *cmd, char **e) {
  (void)d, (void)p, (void)l, (void)e;
  if (g3d_c_refuse) return MB_GPU3D_E_OUT_OF_MEMORY;
  if (!g3d_c_rts[rt - 1]) return 0;  // Depth-only stub.
  MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
  rp.colorAttachments[0].texture = g3d_c_rts[rt - 1];
  rp.colorAttachments[0].loadAction = MTLLoadActionClear;
  rp.colorAttachments[0].storeAction = MTLStoreActionStore;
  rp.colorAttachments[0].clearColor = g3d_c_color;
  [[(__bridge id<MTLCommandBuffer>)cmd renderCommandEncoderWithDescriptor:rp] endEncoding];
  return 0;
}
static mb_gpu3d_host_api g3d_c_api = {
    .struct_size = sizeof(mb_gpu3d_host_api),
    .version = 1,
    .backend_name = g3d_t_bn,
    .free_fn = g3d_t_free,
    .device_adopt = g3d_t_adopt,
    .device_caps = g3d_t_caps,
    .device_close = g3d_t_close,
    .buffer_new = g3d_t_bnew,
    .buffer_update = g3d_t_bupd,
    .buffer_destroy = g3d_t_bdel,
    .texture_wrap = g3d_t_twrap,
    .texture_destroy = g3d_t_tdel,
    .sampler_new = g3d_t_snew,
    .sampler_destroy = g3d_t_sdel,
    .rt_new_ex = g3d_c_depth,
    .rt_wrap = g3d_c_rwrap,
    .rt_destroy = g3d_c_rdel,
    .pipeline_new = g3d_t_pnew,
    .pipeline_destroy = g3d_t_pdel,
    .render_pass_host = g3d_c_pass,
};

// (the picture under it kept: g3d_c_over, as a pass with no clear colour says)
static int g3d_c_over;
static int g3d_c_draw(int lid, int w, int h, int flags, double r, double g, double b) {
  g3d_c_color = MTLClearColorMake(r, g, b, 1);
  int32_t words[12] = {!g3d_c_over, 0, 0, 0, 0, 0, 0, 0, 0, w, h, 0};
  float one = 1;
  memcpy(&words[4], &one, 4);
  memcpy(&words[6], &one, 4);
  return mb_host_gpu3d_pass_run(lid, w, h, flags, (const uint8_t *)words, sizeof words);
}

// The queue held as a window's job begins, its frame still waiting (HOLD_JOB), or once it took the frame, waiting for a
// buffer of the ring (HOLD_RING: no permit left). Never past hold_ms, so a main thread that waits fails, not hangs.
enum { HOLD_JOB, HOLD_RING, HOLD_N };
static dispatch_semaphore_t hold_gate;
static atomic_int hold_on, hold_timed_out;
static int hold_ms;
static void hold_job(int wid) {
  (void)wid;
  if (!atomic_load(&hold_on)) return;
  if (dispatch_semaphore_wait(hold_gate, dispatch_time(DISPATCH_TIME_NOW, hold_ms * NSEC_PER_MSEC)))
    atomic_store(&hold_timed_out, 1);
  atomic_store(&hold_on, 0);
}
static void hold_begin(int how, int ms) {
  hold_ms = ms;
  atomic_store(&hold_timed_out, 0);
  if (how == HOLD_JOB) {
    hold_gate = dispatch_semaphore_create(0);
    atomic_store(&hold_on, 1);
    present_job_test_gate = hold_job;
  } else {
    for (int i = 0; i < 3; i++) CHECK(dispatch_semaphore_wait(inflight, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
    inflight_wait_frame_ms = ms;
  }
}
// (the ring's hold: till the queue took the frame of window 0)
static void hold_reached(int how) {
  if (how != HOLD_RING) return;
  for (double end = CACurrentMediaTime() + 5; CACurrentMediaTime() < end; usleep(200)) {
    os_unfair_lock_lock(&present_mu);
    int in = present_drawing_fr != nil;
    os_unfair_lock_unlock(&present_mu);
    if (in) return;
  }
  CHECK(!"the frame was not taken");
}
static void hold_end(int how) {
  if (how == HOLD_JOB) dispatch_semaphore_signal(hold_gate);
  else for (int i = 0; i < 3; i++) dispatch_semaphore_signal(inflight);
  present_drain();
  present_job_test_gate = NULL;
  inflight_wait_frame_ms = 10000;
}

// The layer beside plain rects, glass over half of it where asked, and a mark that changes.
static void g3d_c_scene(Scene *s, int lid, int glass, int mark) {
  s->n = 0;
  add(s, 0, 0, s->W, s->H, 0, 0.95, 0.95, 0.96, 0);
  enc_image(s, 100, 40, 120, 80, MB_LAYER_TEX + lid);
  add(s, 300, 200, 20, 20, 0, 0.1 * mark, 0.4, 0.9, 0);
  if (glass) frosted(s, 160, 60, 140, 40, 4, -1);
}
static void g3d_c_show(int wid, const Scene *s) {
  mb_render_use(wid);
  mb_host_render_dirty(90, 30, 240, 200);
  CHECK(mb_render_present_receipt(s->d, s->n, 0.96, 0.96, 0.97, 0) == 1);
  CHECK(!gpu3d_cb);
}
// The scene drawn whole with nothing kept: what a frame of it made now is to be.
static uint8_t *g3d_c_cold(const Scene *s, id<MTLTexture> t) {
  MBDirty whole = {.told = 1, .whole = 1};
  present_drain();
  slots_invalidate();
  uint8_t *px = enc_frame(s, t, 0, &whole, 0, NULL);
  slots_invalidate();
  return px;
}
static long g3d_c_apart(int wid, const uint8_t *ref) {
  int w = 0, h = 0;
  uint8_t *px = read_texture(render_wins[wid].cv, &w, &h);
  if (!px || !ref || w != 800 || h != 600) return free(px), -1;
  long n = 0;
  for (size_t i = 0; i < (size_t)w * h * 4; i++) n += px[i] != ref[i];
  free(px);
  return n;
}

// Two windows' frames over a layer, handed over and not drawn yet as the layer is written twice more: each write
// returns with the queue still held, those frames show the picture they were made with, and the frames after the last
// one, to the byte as drawn cold (their glass included). One copy is made for both windows, none where the write takes
// another texture (a new size) or nothing waits.
static void test_gpu3d_beside_present(CAMetalLayer *layer, CAMetalLayer *layer2) {
  int f0 = failed;
  enum { LID = 4000201 };
  static const struct { const char *name; int flags, w1, capture; } cases[] = {
      {"same", 0, 120, 0},
      {"mips", MB_GPU3D_TARGET_MIPMAPS, 120, 0},
      {"float16", MB_GPU3D_TARGET_FLOAT16, 120, 0},
      {"resized", 0, 90, 0},
      {"captured", 0, 120, 1},
  };
  CHECK(mb_host_gpu3d_set_api(&g3d_c_api) == 1);
  Scene s = {.W = 400, .H = 300};
  for (int i = 0; i < 2; i++) {
    mb_render_use(i);
    mb_render_init(i ? layer2 : layer);
    mb_render_set_size(400, 300, 2);
    mlayer.drawableSize = CGSizeMake(800, 600);
    // (nothing kept of what the tests before drew)
    rw->cv_ok = 0;
  }
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:800 height:600 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> cold = [dev newTextureWithDescriptor:td];
  // (a surface of one colour, as a screen capture gives one)
  id surface = [[NSClassFromString(@"IOSurface") alloc] initWithProperties:@{
    @"IOSurfaceWidth" : @120, @"IOSurfaceHeight" : @80, @"IOSurfaceBytesPerElement" : @4,
    @"IOSurfacePixelFormat" : @((uint32_t)'BGRA')
  }];
  CHECK(surface != nil);
  [(IOSurface *)surface lockWithOptions:0 seed:NULL];
  memset([(IOSurface *)surface baseAddress], 0xc0, (size_t)[(IOSurface *)surface allocationSize]);
  [(IOSurface *)surface unlockWithOptions:0 seed:NULL];
  for (int c = 0; c < 5; c++)
    for (int glass = 0; glass < 2; glass++)
      for (int how = 0; how < HOLD_N; how++) {
        int fl = cases[c].flags, bad = failed;
        CHECK(g3d_c_draw(LID, 120, 80, fl, 1, 0, 0) == 1);
        // (each window's canvas holds a frame of it: the next is drawn in part)
        for (int k = 0; k < 2; k++)
          for (int i = 0; i < 2; i++) {
            g3d_c_scene(&s, LID, glass, k);
            g3d_c_show(i, &s);
            present_drain();
          }
        mb_test_layer_copies = 0;
        CHECK(g3d_c_draw(LID, 120, 80, fl, 0, 1, 0) == 1);
        CHECK(mb_test_layer_copies == 0);
        g3d_c_scene(&s, LID, glass, 3);
        uint8_t *green = g3d_c_cold(&s, cold);
        hold_begin(how, 4000);
        for (int i = 0; i < 2; i++) g3d_c_show(i, &s);
        hold_reached(how);
        double t0 = CACurrentMediaTime();
        for (int n = 0; n < 2; n++) {
          if (cases[c].capture)
            CHECK(mb_render_capture_surface(LID, (__bridge IOSurfaceRef)surface, 120, 80, NO, ^(BOOL ok) { (void)ok; }));
          else
            CHECK(g3d_c_draw(LID, cases[c].w1, 80, fl, n, 0, 1) == 1);
        }
        double ms = (CACurrentMediaTime() - t0) * 1000;
        // (still held: nothing here waited for it)
        int held = how == HOLD_JOB ? atomic_load(&hold_on) : present_drawing_fr != nil;
        CHECK(held && !atomic_load(&hold_timed_out));
        CHECK(mb_test_layer_copies == (cases[c].w1 == 120));
        hold_end(how);
        long a[4] = {g3d_c_apart(0, green), g3d_c_apart(1, green), 0, 0};
        // (the glass blurred of the old picture by those late frames is not the new frame's)
        for (int i = 0; i < 2; i++) g3d_c_show(i, &s);
        present_drain();
        uint8_t *late[2];
        int w = 0, h = 0;
        for (int i = 0; i < 2; i++) late[i] = read_texture(render_wins[i].cv, &w, &h);
        uint8_t *now = g3d_c_cold(&s, cold);
        for (int i = 0; i < 2; i++) {
          for (size_t j = 0; j < 800 * 600 * 4; j++) a[2 + i] += late[i][j] != now[j];
          free(late[i]);
        }
        CHECK(memcmp(green, now, 800 * 600 * 4) != 0);
        CHECK(a[0] == 0 && a[1] == 0 && a[2] == 0 && a[3] == 0);
        if (failed != bad)
          fprintf(stderr, "gpu3d_beside_present: %s glass %d hold %d: %.1f ms held %d copies %d, bytes apart: waiting "
                  "frames %ld %ld, the next %ld %ld\n", cases[c].name, glass, how, ms, held, mb_test_layer_copies, a[0],
                  a[1], a[2], a[3]);
        free(green);
        free(now);
      }
  // No memory for the copy: the waiting frames are drawn first, and show their own picture all the same.
  CHECK(g3d_c_draw(LID, 120, 80, 0, 0, 1, 0) == 1);
  g3d_c_scene(&s, LID, 1, 5);
  uint8_t *green = g3d_c_cold(&s, cold);
  mb_test_layer_copies = 0;
  hold_begin(HOLD_JOB, 50);
  for (int i = 0; i < 2; i++) g3d_c_show(i, &s);
  mb_test_fail_alloc = 1;
  CHECK(g3d_c_draw(LID, 120, 80, 0, 0, 0, 1) == 1);
  CHECK(mb_test_fail_alloc == 0 && mb_test_layer_copies == 0 && !atomic_load(&hold_on));
  hold_end(HOLD_JOB);
  CHECK(g3d_c_apart(0, green) == 0 && g3d_c_apart(1, green) == 0);
  free(green);
  mb_host_layer_destroy(LID);
  CHECK(mb_host_gpu3d_set_api(NULL) == 1);
  mb_render_forget(1);
  mb_render_use(0);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: gpu3d_beside_present ok\n");
}

// The queue held at a point of the frame it draws (MB_TEST_READING, MB_TEST_DRAWABLE), once, till at_release.
static dispatch_semaphore_t at_gate, at_there;
static atomic_int at_point, at_left;
static void at_hold(int at) {
  int want = at;
  if (!atomic_compare_exchange_strong(&at_point, &want, -1)) return;
  dispatch_semaphore_signal(at_there);
  CHECK(dispatch_semaphore_wait(at_gate, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
  atomic_store(&at_left, 1);
}
static void at_begin(int at) {
  at_gate = dispatch_semaphore_create(0);
  at_there = dispatch_semaphore_create(0);
  atomic_store(&at_left, 0);
  atomic_store(&at_point, at);
  atomic_store(&mb_test_draw_gate, at_hold);
}
static void at_reached(void) {
  CHECK(dispatch_semaphore_wait(at_there, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) == 0);
}
static void at_release(void) { dispatch_semaphore_signal(at_gate); }
static void at_end(void) {
  present_drain();
  atomic_store(&mb_test_draw_gate, NULL);
}

// The queue in the middle of drawing from a frame's layer, its commands not committed yet, as the layer is written: the
// write waits just that long and copies nothing, and the frame shows the picture it was made with.
static void test_gpu3d_beside_reading(CAMetalLayer *layer) {
  int f0 = failed;
  enum { LID = 4000203 };
  CHECK(mb_host_gpu3d_set_api(&g3d_c_api) == 1);
  Scene s = {.W = 400, .H = 300};
  mb_render_use(0);
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  mlayer.drawableSize = CGSizeMake(800, 600);
  rw->cv_ok = 0;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:800 height:600 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> cold = [dev newTextureWithDescriptor:td];
  for (int glass = 0; glass < 2; glass++) {
    CHECK(g3d_c_draw(LID, 120, 80, 0, 1, 0, 0) == 1);
    // (the canvas holds a frame of it: the next is drawn in part, with no glass in the drawable's own commands)
    for (int k = 0; k < 2; k++) {
      g3d_c_scene(&s, LID, glass, k);
      g3d_c_show(0, &s);
      present_drain();
    }
    CHECK(g3d_c_draw(LID, 120, 80, 0, 0, 1, 0) == 1);
    g3d_c_scene(&s, LID, glass, 3);
    uint8_t *green = g3d_c_cold(&s, cold);
    mb_test_layer_copies = 0;
    at_begin(MB_TEST_READING);
    g3d_c_show(0, &s);
    at_reached();
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC), dispatch_get_global_queue(0, 0), ^{ at_release(); });
    CHECK(g3d_c_draw(LID, 120, 80, 0, 0, 0, 1) == 1);
    int left = atomic_load(&at_left);
    at_end();
    long apart = g3d_c_apart(0, green);
    if (!left || mb_test_layer_copies || apart) {
      fprintf(stderr, "gpu3d_beside_reading: glass %d: waited %d, copies %d, bytes apart %ld\n", glass, left,
              mb_test_layer_copies, apart);
      failed++;
    }
    free(green);
  }
  mb_host_layer_destroy(LID);
  CHECK(mb_host_gpu3d_set_api(NULL) == 1);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: gpu3d_beside_reading ok\n");
}

// A frame with glass, its canvas committed, waiting for its drawable as a layer of it is written: nothing copied. Its
// window resized before the canvas was drawn: copied, and drawn again at the drawable's size as it was made. Resized in
// that very wait: drawn again too where nothing was written, else not shown, another frame asked for.
static void test_gpu3d_beside_drawable(CAMetalLayer *layer) {
  int f0 = failed;
  enum { LID = 4000204, PLAIN = 0, BEFORE, WITHIN, WITHIN_UNWRITTEN, CASES };
  static const char *const name[] = {"same size", "resized before", "resized within", "resized within, not written"};
  CHECK(mb_host_gpu3d_set_api(&g3d_c_api) == 1);
  Scene s = {.W = 400, .H = 300};
  mb_render_use(0);
  mb_render_init(layer);
  for (int k = 0; k < CASES; k++) {
    mb_render_set_size(400, 300, 2);
    mlayer.drawableSize = CGSizeMake(800, 600);
    rw->cv_ok = 0;
    int w = k == PLAIN ? 800 : 640, h = k == PLAIN ? 600 : 480;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:w height:h mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> cold = [dev newTextureWithDescriptor:td];
    CHECK(g3d_c_draw(LID, 120, 80, 0, 1, 0, 0) == 1);
    for (int i = 0; i < 2; i++) {
      g3d_c_scene(&s, LID, 1, i);
      g3d_c_show(0, &s);
      present_drain();
    }
    CHECK(g3d_c_draw(LID, 120, 80, 0, 0, 1, 0) == 1);
    g3d_c_scene(&s, LID, 1, 3);
    uint8_t *green = g3d_c_cold(&s, cold);
    mb_test_layer_copies = 0;
    int dropped = atomic_load(&present_dropped);
    hold_begin(HOLD_JOB, 4000);
    at_begin(MB_TEST_DRAWABLE);
    g3d_c_show(0, &s);
    if (k == BEFORE) mlayer.drawableSize = CGSizeMake(w, h);
    dispatch_semaphore_signal(hold_gate);
    at_reached();
    if (k == WITHIN || k == WITHIN_UNWRITTEN) mlayer.drawableSize = CGSizeMake(w, h);
    if (k != WITHIN_UNWRITTEN) CHECK(g3d_c_draw(LID, 120, 80, 0, 0, 0, 1) == 1);
    // (still held: the write did not wait)
    CHECK(!atomic_load(&at_left));
    at_release();
    at_end();
    present_job_test_gate = NULL;
    inflight_wait_frame_ms = 10000;
    int cw = 0, ch = 0;
    uint8_t *px = read_texture(rw->cv, &cw, &ch);
    int shown = px && cw == w && ch == h && memcmp(px, green, (size_t)w * h * 4) == 0;
    dropped = atomic_load(&present_dropped) - dropped;
    if (mb_test_layer_copies != (k == BEFORE) || shown != (k != WITHIN) || dropped != (k == WITHIN) ||
        atomic_load(&rw->missed) != (k == WITHIN)) {
      fprintf(stderr, "gpu3d_beside_drawable: %s: copies %d, its picture shown %d, dropped %d, missed %d\n", name[k],
              mb_test_layer_copies, shown, dropped, atomic_load(&rw->missed));
      failed++;
    }
    atomic_store(&rw->missed, 0);
    free(px);
    free(green);
  }
  mb_render_set_size(400, 300, 2);
  mlayer.drawableSize = CGSizeMake(800, 600);
  mb_host_layer_destroy(LID);
  CHECK(mb_host_gpu3d_set_api(NULL) == 1);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: gpu3d_beside_drawable ok\n");
}

// A layer shown far smaller than it is, from its lower levels: a frame made before a pass shows them as they were.
static void test_gpu3d_beside_mips(CAMetalLayer *layer) {
  int f0 = failed;
  enum { LID = 4000205, PW = 256, PH = 256 };
  CHECK(mb_host_gpu3d_set_api(&g3d_c_api) == 1);
  Scene s = {.W = 400, .H = 300};
  mb_render_use(0);
  mb_render_init(layer);
  mb_render_set_size(400, 300, 2);
  mlayer.drawableSize = CGSizeMake(800, 600);
  rw->cv_ok = 0;
  MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                width:800 height:600 mipmapped:NO];
  td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
  id<MTLTexture> cold = [dev newTextureWithDescriptor:td];
  // (noise: no level is like another)
  uint8_t *noise = malloc(PW * PH * 4);
  uint32_t v = 1;
  for (int i = 0; i < PW * PH; i++) {
    v = v * 1664525u + 1013904223u;
    for (int c = 0; c < 3; c++) noise[i * 4 + c] = v >> (8 * c + 8) & 128 ? 255 : 0;
    noise[i * 4 + 3] = 255;
  }
  CHECK(g3d_c_draw(LID, PW, PH, MB_GPU3D_TARGET_MIPMAPS, 1, 0, 0) == 1);
  CHECK(mb_host_layer_upload_rgba(LID, PW, PH, noise, PW * PH * 4) == 1);
  CHECK(layer_tex_of(LID).mipmapLevelCount > 1);
  add(&s, 0, 0, s.W, s.H, 0, 0.95, 0.95, 0.96, 0);
  enc_image(&s, 100, 40, 32, 32, MB_LAYER_TEX + LID);
  uint8_t *was = g3d_c_cold(&s, cold);
  mb_test_layer_copies = 0;
  hold_begin(HOLD_JOB, 4000);
  g3d_c_show(0, &s);
  CHECK(g3d_c_draw(LID, PW, PH, MB_GPU3D_TARGET_MIPMAPS, 0, 0, 1) == 1);
  CHECK(mb_test_layer_copies == 1);
  hold_end(HOLD_JOB);
  // (a whole frame is drawn straight into its drawable: its canvas is drawn by the one after, from the same picture)
  long apart = g3d_c_apart(0, was);
  if (apart) {
    fprintf(stderr, "gpu3d_beside_mips: %ld bytes apart\n", apart);
    failed++;
  }
  free(was);
  free(noise);
  mb_host_layer_destroy(LID);
  CHECK(mb_host_gpu3d_set_api(NULL) == 1);
  free(s.d);
  if (failed == f0) printf("apple_render_batch_test: gpu3d_beside_mips ok\n");
}

// The queue gives no commands: a capture into a layer is refused, the layer left as it was, or with none.
@interface NoCommands : NSObject
@end
@implementation NoCommands
- (id)commandBuffer { return nil; }
@end
static void test_capture_refused(void) {
  int f0 = failed;
  enum { LID = 4000206 };
  id surface = [[NSClassFromString(@"IOSurface") alloc] initWithProperties:@{
    @"IOSurfaceWidth" : @120, @"IOSurfaceHeight" : @80, @"IOSurfaceBytesPerElement" : @4,
    @"IOSurfacePixelFormat" : @((uint32_t)'BGRA')
  }];
  static uint8_t px[64 * 64 * 4];
  for (int had = 0; had < 2; had++) {
    if (had) CHECK(mb_host_layer_upload_rgba(LID, 64, 64, px, sizeof px) == 1);
    id<MTLTexture> before = layer_tex_of(LID);
    CHECK((before != nil) == had);
    id<MTLCommandQueue> real = queue;
    queue = (id)[NoCommands new];
    BOOL ok = mb_render_capture_surface(LID, (__bridge IOSurfaceRef)surface, 120, 80, NO, ^(BOOL done) { (void)done; });
    queue = real;
    if (ok || layer_tex_of(LID) != before) {
      fprintf(stderr, "capture_refused: had %d: taken %d, another texture %d\n", had, ok, layer_tex_of(LID) != before);
      failed++;
    }
  }
  mb_host_layer_destroy(LID);
  if (failed == f0) printf("apple_render_batch_test: capture_refused ok\n");
}

// (every pass begun so far done on the GPU and its handler called: what those left for the main thread is still to come)
static void lost_wait(void) {
  gpu3d_batch_flush();
  for (double end = CACurrentMediaTime() + 5; atomic_load(&mb_test_gpu3d_fail) > 0 && CACurrentMediaTime() < end;)
    usleep(500);
  CHECK(atomic_load(&mb_test_gpu3d_fail) <= 0);
  usleep(20000);
}

// Every pass so far over, a loss of one told: the main thread runs till then, however long a busy machine takes.
static void lost_told(void) {
  gpu3d_batch_flush();
  for (double end = CACurrentMediaTime() + 10; atomic_load(&mb_test_gpu3d_on_way) > 0 && CACurrentMediaTime() < end;)
    rec_pump(0.005);
  CHECK(atomic_load(&mb_test_gpu3d_on_way) == 0);
}

static void test_gpu3d_batch_boundaries(void) {
  int f0 = failed;
  enum { LID = 4000222, N = 16 };
  CHECK(mb_host_gpu3d_set_api(&g3d_c_api));

  // Even a second trim with nothing left to release ends the batch.
  mb_render_trim();
  void (*ends[])(void) = {mb_render_skip_hidden, mb_render_trim, mb_render_trim_window};
  for (size_t i = 0; i < sizeof ends / sizeof ends[0]; i++) {
    CHECK(g3d_c_draw(LID, N, N, 0, 1, 0, 0));
    id<MTLCommandBuffer> cb = gpu3d_cb;
    ends[i]();
    CHECK(cb && !gpu3d_cb && cb.status >= MTLCommandBufferStatusCommitted);
  }

  int w = 0, h = 0;
  CHECK(g3d_c_draw(LID, N, N, 0, 1, 0, 0));
  CHECK(!mb_render_read_step(&w, &h) && !gpu3d_cb);
  CHECK(g3d_c_draw(LID, N, N, 0, 1, 0, 0));
  CHECK(!mb_render_drawn_pixels(0, 0, 0, 0, NULL) && !gpu3d_cb);
  CHECK(g3d_c_draw(LID, N, N, 0, 1, 0, 0));
  CHECK(!mb_render_snapshot_reference(NULL, 0) && !gpu3d_cb);
  CHECK(g3d_c_draw(LID, N, N, 0, 1, 0, 0));
  CHECK(!mb_render_snap_win(-1, NULL) && !gpu3d_cb);
  CHECK(g3d_c_draw(LID, N, N, 0, 1, 0, 0));
  id<MTLTexture> saved = off_target;
  off_target = nil;
  CHECK(!mb_render_snapshot_drawn(NULL) && !gpu3d_cb);
  off_target = saved;

  // New handles can share a batch. Replacing any handle, including
  // the second pipeline of a pair, must submit the preceding pass.
  NSData *one = g3d_j_desc(), *two = g3d_j_frame(2);
  int (^create[])(int) = {
      ^int(int again) { return mb_host_gpu3d_buffer_create(1, 0, (uint8_t[4]){0}, 4); },
      ^int(int again) { return mb_host_gpu3d_sampler_create(1, 0, 0, 0, 0, 0); },
      ^int(int again) { return mb_host_gpu3d_pipeline_create(1, one.bytes, one.length); },
      ^int(int again) { return mb_host_gpu3d_pipeline_start(2, one.bytes, one.length); },
      ^int(int again) {
        int32_t ids[] = {again ? 7 : 3, 4};
        return mb_host_gpu3d_pipelines_create(ids, 2, two.bytes, two.length);
      },
      ^int(int again) {
        int32_t ids[] = {again ? 8 : 5, 6};
        return mb_host_gpu3d_pipelines_start(ids, 2, two.bytes, two.length);
      },
  };
  for (size_t i = 0; i < sizeof create / sizeof create[0]; i++) {
    CHECK(g3d_c_draw(LID, N, N, 0, 1, 0, 0));
    id<MTLCommandBuffer> cb = gpu3d_cb;
    CHECK(create[i](0) && cb && cb == gpu3d_cb);
    CHECK(create[i](1) && !gpu3d_cb && cb.status >= MTLCommandBufferStatusCommitted);
  }

  CHECK(g3d_c_draw(LID, N, N, MB_GPU3D_TARGET_MIPMAPS, 1, 0, 0));
  id<MTLCommandBuffer> first = gpu3d_cb;
  CHECK(g3d_c_draw(LID, N, N, MB_GPU3D_TARGET_MIPMAPS, 0, 1, 0));
  CHECK(first && first.status >= MTLCommandBufferStatusCommitted);
  CHECK(gpu3d_cb && gpu3d_cb != first && gpu3d_batch->count == 1);
  mb_host_layer_destroy(LID);
  CHECK(mb_host_gpu3d_set_api(NULL));
  lost_told();
  if (failed == f0) printf("apple_render_batch_test: gpu3d_batch_boundaries ok\n");
}

static void test_gpu3d_batch(void) {
  int f0 = failed;
  enum { A = 4000220, B = A + 1, N = 16 };
  uint8_t px[N * N * 4];
  CHECK(mb_host_gpu3d_set_api(&g3d_c_api));
  CHECK(g3d_c_draw(A, N, N, 0, 1, 0, 0));
  id<MTLCommandBuffer> first = gpu3d_cb;
  for (int i = 1; i < GPU3D_BATCH_LIMIT; i++) {
    CHECK(first && first == gpu3d_cb && first.status == MTLCommandBufferStatusNotEnqueued);
    CHECK(g3d_c_draw(A, N, N, 0, 0, 0, 1));
  }
  CHECK(!gpu3d_cb && first.status >= MTLCommandBufferStatusCommitted);
  CHECK(g3d_c_draw(A, N, N, 0, 1, 0, 0));
  first = gpu3d_cb;
  g3d_c_refuse = 1;
  CHECK(!g3d_c_draw(A, N, N, 0, 0, 1, 0));
  g3d_c_refuse = 0;
  CHECK(!gpu3d_cb && first.status >= MTLCommandBufferStatusCommitted);
  CHECK(mb_host_layer_read_rgba(A, px, sizeof px) == sizeof px);
  CHECK(px[0] == 255 && !px[1] && !px[2] && px[3] == 255);

  CHECK(g3d_c_draw(A, N, N, 0, 0, 1, 0));
  CHECK(mb_host_layer_read_rgba(A, px, sizeof px) == sizeof px);
  CHECK(!gpu3d_cb && !px[0] && px[1] == 255 && !px[2]);
  int w = 0, h = 0;
  CHECK(g3d_c_draw(A, N, N, 0, 0, 0, 1));
  uint8_t *raw = read_texture(layer_tex_of(A), &w, &h);
  CHECK(!gpu3d_cb && raw && w == N && h == N && raw[0] == 255 && !raw[1] && !raw[2]);
  free(raw);
  CHECK(g3d_c_draw(A, N, N, 0, 1, 0, 0));
  Scene s = {.W = N, .H = N};
  enc_image(&s, 0, 0, N, N, MB_LAYER_TEX + A);
  raw = read_of(s.d, s.n, (double[]){0, 0, 0}, 1, N, N, 1, -1, &w, &h);
  CHECK(!gpu3d_cb && raw && w == N && h == N && raw[(N * N / 2 + N / 2) * 4 + 2] > 0);
  free(raw);
  free(s.d);
  CHECK(g3d_c_draw(A, N, N, 0, 1, 0, 0));
  mb_host_gpu3d_texture_destroy(1);
  CHECK(!gpu3d_cb);
  CHECK(g3d_c_draw(B, N, N, 0, 0, 0, 1));
  present_drain();
  CHECK(!gpu3d_cb);
  lost_told();

  // One command buffer, two layers, the first cleared twice. Each must
  // be told once even though the first clear is already settled.
  mb_test_outside_n = 0;
  CHECK(g3d_c_draw(A, N, N, 0, 1, 0, 0));
  CHECK(g3d_c_draw(B, N, N, 0, 0, 1, 0));
  CHECK(g3d_c_draw(A, N, N, 0, 0, 0, 1));
  CHECK(gpu3d_batch && gpu3d_batch->count == 3);
  atomic_store(&mb_test_gpu3d_fail, 1);
  mb_render_frame_end(0);
  CHECK(!gpu3d_cb);
  lost_told();
  CHECK(mb_test_outside_n == 2 && gpu3d_exec.rt_len == 0);
  mb_test_outside_n = 0;

  CHECK(g3d_c_draw(A, N, N, 0, 1, 0, 0));
  first = gpu3d_cb;
  mb_host_gpu3d_set_timing(1);
  CHECK(!gpu3d_cb && first.status >= MTLCommandBufferStatusCommitted);
  gpu3d_last_gpu_ms = -1;
  CHECK(g3d_c_draw(A, N, N, 0, 0, 1, 0));
  CHECK(!gpu3d_cb && gpu3d_last_gpu_ms >= 0);
  mb_host_gpu3d_set_timing(0);

  CHECK(g3d_c_draw(A, N, N, 0, 1, 0, 0));
  first = gpu3d_cb;
  int32_t z[12] = {0, 0, 0, 0, 0, 1, 0, 0, 0, N, N, 0};
  CHECK(mb_host_gpu3d_pass_run(A, N, N, MB_GPU3D_TARGET_DEPTH_ONLY | MB_GPU3D_TARGET_DEPTH,
                               (const uint8_t *)z, sizeof z));
  CHECK(first.status >= MTLCommandBufferStatusCommitted && !layer_tex_of(A));
  mb_host_layer_destroy(A);
  CHECK(!gpu3d_cb);
  CHECK(g3d_c_draw(B, N, N, 0, 0, 1, 0));
  mb_host_gpu3d_reset();
  CHECK(!gpu3d_cb);
  mb_host_layer_destroy(B);
  CHECK(mb_host_gpu3d_set_api(NULL));
  lost_told();
  if (failed == f0) printf("apple_render_batch_test: gpu3d_batch ok\n");
}

// A pass the GPU fails after it was taken: its layer told as lost, once, on the main thread. Not for a pass that worked,
// nor where the layer was destroyed since, everything 3D reset, everything in the layer replaced, whatever wrote it, or
// the app is quitting; but where something was drawn over what the pass left.
static void test_gpu3d_pass_lost(void) {
  int f0 = failed;
  enum { LID = 4000202, N = 64 };
  enum { WORKS, FAILS, RESIZED, DESTROYED, MADE_AGAIN, RESET, CLEARED, UPLOADED, UPLOADED_BGRA, CAPTURED, PICTURE, SHADER,
         MESH, QUITTING, DRAWN_OVER, MESH_OVER, CASES };
  static const struct { const char *name; int told; } cases[CASES] = {
      [WORKS] = {"works", 0}, [FAILS] = {"fails", 1}, [RESIZED] = {"resized", 0}, [DESTROYED] = {"destroyed", 0},
      [MADE_AGAIN] = {"made again", 0}, [RESET] = {"reset", 0}, [CLEARED] = {"cleared and drawn", 0},
      [UPLOADED] = {"uploaded", 0}, [UPLOADED_BGRA] = {"uploaded, bgra", 0}, [CAPTURED] = {"captured", 0},
      [PICTURE] = {"2D picture", 0}, [SHADER] = {"shader", 0}, [MESH] = {"mesh, cleared", 0}, [QUITTING] = {"quitting", 0},
      [DRAWN_OVER] = {"drawn over", 1}, [MESH_OVER] = {"mesh drawn over", 1},
  };
  static uint8_t px[N * N * 4];
  Scene one = {.W = 32, .H = 32};
  add(&one, 0, 0, 32, 32, 0, 0.2, 0.4, 0.6, 0);
  id surface = [[NSClassFromString(@"IOSurface") alloc] initWithProperties:@{
    @"IOSurfaceWidth" : @(N), @"IOSurfaceHeight" : @(N), @"IOSurfaceBytesPerElement" : @4,
    @"IOSurfacePixelFormat" : @((uint32_t)'BGRA')
  }];
  CHECK(mb_host_shader_create(4000102, "float4 invar_frag(float2 uv) { return float4(uv.x, 0.1, uv.y, 1.0); }", NULL, NULL));
  CHECK(mb_host_gpu3d_set_api(&g3d_c_api) == 1);
  for (int k = 0; k < CASES; k++) {
    CHECK(g3d_c_draw(LID, N, N, 0, 1, 0, 0) == 1);
    lost_told();
    mb_test_outside_n = 0;
    atomic_store(&mb_test_gpu3d_fail, k != WORKS);
    CHECK(g3d_c_draw(LID, N, N, 0, 0, 1, 0) == 1);
    int32_t c[5];
    mb_host_gpu3d_live_counts(c);
    CHECK(c[3] == 1);
    lost_wait();
    CHECK(mb_test_outside_n == 0);
    if (k == RESIZED) CHECK(g3d_c_draw(LID, 32, N, 0, 0, 0, 1) == 1);
    if (k == DESTROYED || k == MADE_AGAIN) mb_host_layer_destroy(LID);
    if (k == MADE_AGAIN || k == CLEARED) CHECK(g3d_c_draw(LID, N, N, 0, 0, 0, 1) == 1);
    if (k == RESET) mb_host_gpu3d_reset();
    if (k == UPLOADED) CHECK(mb_host_layer_upload_rgba(LID, N, N, px, sizeof px) == 1);
    if (k == UPLOADED_BGRA) CHECK(mb_render_layer_upload_bgra(LID, N, N, px, N * 4) == 1);
    if (k == CAPTURED)
      CHECK(mb_render_capture_surface(LID, (__bridge IOSurfaceRef)surface, N, N, NO, ^(BOOL ok) { (void)ok; }));
    if (k == PICTURE) CHECK(mb_host_layer_render(LID, N, N, 2, one.d, one.n) == 1);
    if (k == SHADER) CHECK(mb_host_shader_run(4000102, LID, N, N, NULL, 0, NULL, 0, 0) == 1);
    if (k == MESH || k == MESH_OVER) CHECK(mb_host_mesh_draw_batch(LID, N, N, k == MESH, NULL, 0, NULL, 0, NULL, 0) == 1);
    if (k == DRAWN_OVER) {
      g3d_c_over = 1;
      CHECK(g3d_c_draw(LID, N, N, 0, 0, 0, 1) == 1);
      g3d_c_over = 0;
    }
    mb_test_quitting = k == QUITTING;
    lost_told();
    mb_test_quitting = 0;
    if (mb_test_outside_n != cases[k].told) {
      fprintf(stderr, "gpu3d_pass_lost: %s: told %d times, not %d\n", cases[k].name, mb_test_outside_n, cases[k].told);
      failed++;
    }
    if (cases[k].told) {
      CHECK(mb_test_outside_last[0] == MB_OUTSIDE_LAYER_LOST && mb_test_outside_last[1] == LID);
      // (its attachments let go of with it, made again by the next pass)
      mb_host_gpu3d_live_counts(c);
      CHECK(c[3] == 0);
    }
  }
  // Three on the way as the first fails, each drawn over the one before, all of them failed: one loss, told once. What the
  // app draws after it was told, failing too, is another.
  CHECK(g3d_c_draw(LID, N, N, 0, 1, 0, 0) == 1);
  lost_told();
  g3d_c_over = 1;
  for (int round = 0; round < 2; round++) {
    mb_test_outside_n = 0;
    atomic_store(&mb_test_gpu3d_fail, 3);
    for (int i = 0; i < 3; i++) CHECK(g3d_c_draw(LID, N, N, 0, 0, 1, 0) == 1);
    lost_wait();
    lost_told();
    if (mb_test_outside_n != 1) {
      fprintf(stderr, "gpu3d_pass_lost: three at once, round %d: told %d times, not 1\n", round, mb_test_outside_n);
      failed++;
    }
  }
  g3d_c_over = 0;
  atomic_store(&mb_test_gpu3d_fail, 0);
  mb_host_layer_destroy(LID);
  mb_host_shader_destroy(4000102);
  CHECK(mb_host_gpu3d_set_api(NULL) == 1);
  free(one.d);
  if (failed == f0) printf("apple_render_batch_test: gpu3d_pass_lost ok\n");
}

// The app in the background as passes on their way fail: nothing is told there, each layer once as it is back; not one
// replaced or destroyed meanwhile, nor where it only went away again. A pass asked for there is not taken, the app's to
// draw again (QueueFull), and its layer keeps what it had.
static void test_gpu3d_background(void) {
  int f0 = failed;
  enum { LID = 4000210, N = 64 };
  static uint8_t px[N * N * 4];
  CHECK(mb_host_gpu3d_set_api(&g3d_c_api) == 1);
  for (int i = 0; i < 3; i++) CHECK(g3d_c_draw(LID + i, N, N, 0, 1, 0, 0) == 1);
  lost_told();
  mb_test_outside_n = 0;
  atomic_store(&mb_test_gpu3d_fail, 4);
  g3d_c_over = 1;
  for (int i = 0; i < 4; i++) CHECK(g3d_c_draw(LID + i % 3, N, N, 0, 0, 1, 0) == 1);
  g3d_c_over = 0;
  CHECK(gpu3d_batch && gpu3d_batch->count == 4);
  mb_render_background();
  CHECK(!gpu3d_cb);
  lost_wait();
  lost_told();
  int away = mb_test_outside_n;
  id<MTLTexture> had = layer_tex_of(LID);
  uint64_t rev = live_rev(MB_LAYER_TEX + LID);
  int taken = g3d_c_draw(LID, N, N, 0, 0, 0, 1), err = mb_host_gpu3d_last_error();
  int taken_new = g3d_c_draw(LID, 32, 32, 0, 0, 0, 1);
  if (away || taken || taken_new || err != MB_GPU3D_ERR_FULL) {
    fprintf(stderr, "gpu3d_background: away: told %d times, a pass taken %d %d, error %d\n", away, taken, taken_new, err);
    failed++;
  }
  CHECK(layer_tex_of(LID) == had && live_rev(MB_LAYER_TEX + LID) == rev);
  CHECK(mb_host_layer_upload_rgba(LID + 1, N, N, px, sizeof px) == 1);
  mb_host_layer_destroy(LID + 2);
  mb_render_foreground();
  mb_render_background();
  rec_pump(0.05);
  CHECK(mb_test_outside_n == 0);
  for (int i = 0; i < 2; i++) {
    mb_render_foreground();
    rec_pump(0.05);
    if (mb_test_outside_n != 1 || mb_test_outside_last[0] != MB_OUTSIDE_LAYER_LOST || mb_test_outside_last[1] != LID) {
      fprintf(stderr, "gpu3d_background: back, time %d: told %d times, not once\n", i, mb_test_outside_n);
      failed++;
    }
    mb_render_background();
  }
  mb_render_foreground();
  CHECK(g3d_c_draw(LID, N, N, 0, 0, 0, 1) == 1 && mb_host_gpu3d_last_error() == MB_GPU3D_ERR_NONE);
  atomic_store(&mb_test_gpu3d_fail, 0);
  for (int i = 0; i < 2; i++) mb_host_layer_destroy(LID + i);
  CHECK(mb_host_gpu3d_set_api(NULL) == 1);
  if (failed == f0) printf("apple_render_batch_test: gpu3d_background ok\n");
}

static void test_low_power_effective_max_hz(CAMetalLayer *layer) {
  int f0 = failed;
  // 1. Boundary matrix for mb_apple_effective_max_hz: {0, -1, 48, 60, 120, 144} x {low_power=0, 1}.
  CHECK(mb_apple_effective_max_hz(-1, 0) == 0);
  CHECK(mb_apple_effective_max_hz(-1, 1) == 0);
  CHECK(mb_apple_effective_max_hz(0, 0) == 0);
  CHECK(mb_apple_effective_max_hz(0, 1) == 0);
  CHECK(mb_apple_effective_max_hz(48, 0) == 48);
  CHECK(mb_apple_effective_max_hz(48, 1) == 48);
  CHECK(mb_apple_effective_max_hz(60, 0) == 60);
  CHECK(mb_apple_effective_max_hz(60, 1) == 60);
  CHECK(mb_apple_effective_max_hz(120, 0) == 120);
  CHECK(mb_apple_effective_max_hz(120, 1) == 60);
  CHECK(mb_apple_effective_max_hz(144, 0) == 144);
  CHECK(mb_apple_effective_max_hz(144, 1) == 60);

  // 2. apple_render skips presentedHandler / mb_ps_submit_why when ProMotion is clamped to 60 Hz in Low Power Mode.
  mb_render_use(0);
  mb_render_set_size(400, 300, 1);
  layer.drawableSize = CGSizeMake(400, 300);
  present_drain();
  int sub0 = atomic_load(&ps_test_submitted);
  double eff_hz = (double)mb_apple_effective_max_hz(120, 1);
  CHECK(eff_hz == 60.0);
  Scene s = {.W = 400, .H = 300};
  plain_frame(&s, 24);
  mb_render_frame_motion(0, 1.0 / 60.0, eff_hz, 1, 0, 0, (MBFrameLink){0});
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  CHECK(atomic_load(&ps_test_submitted) == sub0);
  free(s.d);

  // 3. MBPresentTracker with top_hz=60 and 16.67ms frames reports missed_beats == 0 and active_low_hz == 0.
  const int64_t MS = 1000000LL;
  const int64_t P60 = 16666667LL;
  MBPresentTracker t = {0};
  int64_t base = 1000 * MS;
  for (int i = 0; i < 3; i++) {
    int64_t start = base + i * P60;
    int64_t end = start + 2 * MS;
    int64_t shows = start + P60;
    mb_ps_submit(&t, i + 1, start, end, 2 * MS, shows, P60, (float)eff_hz, 1, 0, 0, 1, 1, i > 0, 0, end);
    mb_ps_settle(&t, mb_ps_slot(&t, 0), shows, end);
    mb_ps_retire(&t, 0);
  }
  CHECK(t.present_frames == 3);
  CHECK(t.present_missed == 0);
  CHECK(t.present_jank == 0);
  CHECK(t.active_low_hz == 0);

  if (failed == f0) {
    printf("apple_render_batch_test: low_power_effective_max_hz ok\n");
  }
}

int main(int argc, char **argv) {
  int part = 0;
  if (argc == 1) {
    part = 0;
  } else if (argc == 3 && strcmp(argv[1], "--part") == 0 &&
             (strcmp(argv[2], "1") == 0 || strcmp(argv[2], "2") == 0 || strcmp(argv[2], "3") == 0)) {
    part = argv[2][0] - '0';
  } else {
    fprintf(stderr, "usage: apple_render_batch_test [--part 1|2|3]\n");
    return 2;
  }
  int ran = 0;
  @autoreleasepool {
    if (!MTLCreateSystemDefaultDevice()) {
      printf("apple_render_batch_test: skipped (no Metal device)\n");
      return 0;
    }
    CAMetalLayer *layer = [CAMetalLayer layer];
    mb_render_init(layer);
    // (no kind's own pipeline made before a frame draws a run of it: kind_pipe asks for each as it is first drawn)
    for (int k = 0; k < MB_KINDS; k++) CHECK(atomic_load(&kpipe_state[k]) == 0 && kpipe[k] == nil);
    CHECK(shader_lib != nil);
    // Keep drawable acquisition and in-flight frame waits deterministic without an attached window
    // under heavily loaded virtualized CI runners (production defaults remain 500ms / 150ms / 50ms / 1500ms).
    layer.allowsNextDrawableTimeout = NO;
    inflight_wait_frame_ms = 10000;
    inflight_wait_tx_ms = 10000;
    tx_drawable_wait_ms = 10000;
    inflight_wait_drain_ms = 10000;
    inflight_wait_atlas_ms = 10000;
    count_encoders();
    // Part 1 (17 of 58): timing, backoff, multi-window queue, adaptive settle, and lookahead checks.
    if (part == 0 || part == 1) {
      test_lookahead(); ran++;
      test_settle_not_dropped(layer); ran++;
      test_settle_keeps_app_frame(layer); ran++;
      test_present_stages(layer); ran++;
      {
        CAMetalLayer *layer2 = [CAMetalLayer layer];
        layer2.allowsNextDrawableTimeout = NO;
        test_present_wind_down(layer, layer2); ran++;
        test_presented_receipt(layer, layer2); ran++;
        test_frame_trace_presented(layer); ran++;
        test_forget_busy_queue(layer, layer2); ran++;
        test_forget_stale_job(layer, layer2); ran++;
        test_stale_gpu_record(layer, layer2); ran++;
        test_present_busy_of(layer, layer2); ran++;
        test_layer_write_two_windows(layer, layer2); ran++;
      }
      test_ad_rb_stale_completion(); ran++;
      test_ad_converge(); ran++;
      test_ad_settle_by_value(layer); ran++;
      test_low_power_effective_max_hz(layer); ran++;
      test_present_window_causes(); ran++;
    }
    // Part 2 (31 of 58): functional, pixel parity, clipping, text, glass, and backdrop checks.
    if (part == 0 || part == 2) {
      test_blur_into(); ran++;
      test_backdrop_back(); ran++;
      test_long_run(); ran++;
      test_wave5b_dark_peak_and_clear_elision(); ran++;
      test_rounded_clip_culling_parity(); ran++;
      test_hole_corner_cover(); ran++;
      test_hole_fades(); ran++;
      test_picture_takes_ring(); ran++;
      test_next_room_oom(); ran++;
      test_partial_check_current_frame(layer, 0); ran++;
      test_partial_check_current_frame(layer, 1); ran++;
      test_shared_glass_binding(4); ran++;
      test_shared_glass_binding(8); ran++;
      test_shared_glass_binding(14); ran++;
      test_kept_blur_copy_boundaries(); ran++;
      test_glass_overlay_damage(); ran++;
      test_partial_encode_rects_cull_and_parity(); ran++;
      test_partial_blur_layers(); ran++;
      test_tight_blur_layer_offscreen(); ran++;
      test_enc_state_tracking(); ran++;
      test_liquid_single_specialization_parity(); ran++;
      test_fast_ui_coalesce_parity(); ran++;
      test_text_polarity_gamma(); ran++;
      test_copy_rect_render_discard_load_action(); ran++;
      test_texture_tables(); ran++;
      test_frame_texs_and_scan_fast_paths(); ran++;
      test_next_room_geometric(); ran++;
      test_scan_holes_and_frost(layer); ran++;
      test_single_cb_partial_and_rp_reuse(layer); ran++;
      test_fused_scan(); ran++;
      test_inst_buf_zero_copy(layer); ran++;
    }
    // Part 3 (10 of 58): GPU3D and capture-refused checks (balanced with part 2 on GPU_JOBS=2).
    if (part == 0 || part == 3) {
      test_gpu3d_set_api_and_slot_invalidation(); ran++;
      test_gpu3d_pipelines_aside(layer); ran++;
      {
        CAMetalLayer *layer2 = [CAMetalLayer layer];
        layer2.allowsNextDrawableTimeout = NO;
        test_gpu3d_beside_present(layer, layer2); ran++;
      }
      test_gpu3d_beside_reading(layer); ran++;
      test_gpu3d_beside_drawable(layer); ran++;
      test_gpu3d_beside_mips(layer); ran++;
      test_capture_refused(); ran++;
      test_gpu3d_background(); ran++;
      test_gpu3d_pass_lost(); ran++;
      test_gpu3d_batch(); ran++;
      test_gpu3d_batch_boundaries(); ran++;
    }
  }
  if (failed) {
    fprintf(stderr, "apple_render_batch_test: %d failed\n", failed);
    return 1;
  }
  if (part == 0) {
    printf("apple_render_batch_test: OK (%d of 59)\n", ran);
  } else {
    printf("apple_render_batch_test: OK (%d of 59, part %d)\n", ran, part);
  }
  return 0;
}
