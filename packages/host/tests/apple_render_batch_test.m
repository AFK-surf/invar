// Metal renderer: glass blurs written straight into their slot (blur_into, the same texels to the byte as the level
// they were left in), the glass groups a missed capture finds unchanged after it captured in the same break of the
// frame's pass (encode's lookahead: fewer passes and copies, the frame to the byte the same), adaptive glass's
// settling ended once its state is read back as left as it was (ad_conv_serial: the frames after it the same, fewer
// of them), and a settle step's frame taken over by the app's not counted as dropped:
//   cc -Wall -Werror -O2 -fobjc-arc -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_render_batch_test.m \
//     -framework Foundation -framework QuartzCore -framework Metal -framework CoreGraphics -framework ImageIO -lz \
//     -o target/apple_render_batch_test && target/apple_render_batch_test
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
    uint64_t was = atomic_load_explicit(&w->ad_conv_serial[s], memory_order_relaxed);
    while (was < ser &&
           !atomic_compare_exchange_weak_explicit(&w->ad_conv_serial[s], &was, ser, memory_order_release,
                                                  memory_order_relaxed)) {
    }
  }
}

id<MTLTexture> mb_image_texture(int iid) { (void)iid; return nil; }
id<MTLTexture> mb_stream_texture(int sid) { (void)sid; return nil; }
int mb_views_take_moved(void) { return 0; }
int mb_views_frost(int n, const double *frosts) { (void)n, (void)frosts; return 0; }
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
static long n_enc, n_blit;
static IMP orig_enc, orig_blit;
static id count_enc(id self, SEL cmd, MTLRenderPassDescriptor *d) {
  n_enc++;
  return ((id(*)(id, SEL, MTLRenderPassDescriptor *))orig_enc)(self, cmd, d);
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
      float target_px = powf(fmaxf(m->sp, 1.0f), (float)j / (float)k);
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
  CHECK(mb_render_adaptive_step(0) == 1);
  settle_frame(&s, 0.02, 60);
  mb_host_render_dirty(0, 190, 400, 40);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(mb_host_frames_dropped() == d0);
  settle_frame(&s, 0.02, 100);
  mb_host_render_dirty(0, 190, 400, 40);
  mb_render_present(s.d, s.n, 1, 1, 1);
  CHECK(mb_host_frames_dropped() == d0 + 1);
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
  double out[MB_PS_ALL];
  mb_host_present_sample(out);
  int sub0 = atomic_load(&ps_test_submitted);
  Scene s = {.W = 400, .H = 300};
  // a timer's tick (macOS 13), 120 Hz
  mb_render_frame_motion(0, 1.0 / 120.0, 120, 0, 0, 1);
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
  mb_render_frame_motion(0, 1.0 / 120.0, 120, 1, 0, 0);
  plain_frame(&s, 60);
  mb_host_render_dirty(0, 190, 400, 40);
  mb_render_present(s.d, s.n, 1, 1, 1);
  usleep(30000);
  dispatch_semaphore_signal(gate);
  present_drain();
  // the same frame again, its tick paced and a timer's: let go as showing nothing new, the tick's motion put back with it
  mb_render_frame_motion(0, 1.0 / 30.0, 120, 0, 1, 1);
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
    MBPresentTracker *t = &win_ps[0];
    int last = (t->head + t->count - 1) % MB_PS_SLOTS;
    CHECK(t->count > 0 && t->after_quiet[last] == 1 && t->period[last] == 8333333 && t->paced[last] == 0);
  }
  // a 60 Hz display: its frames' stages timed, none kept for their showing (no presented handler: Metal's own
  // allocation a frame not paid where frames are not missed)
  mb_render_frame_motion(0, 1.0 / 60.0, 60, 1, 0, 0);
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
  double out[MB_PS_ALL];
  mb_host_present_sample(out);
  Scene s = {.W = 400, .H = 300};
  double t0 = CACurrentMediaTime();
  for (int k = 0; k < 3; k++) {
    mb_render_frame_motion(0, 1.0 / 120.0, 120, k > 0, 0, 0);
    plain_frame(&s, 20 + 40 * k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
  }
  CHECK(win_ps[0].count == 3);
  int64_t at = ps_ns(t0) + 20 * 1000000LL;
  ps_test_say(0, 2, at);
  ps_test_say(0, 1, at + 8333333);
  ps_test_say(0, 0, MB_PS_INVALID);  // (let go of by the system as the app went to the background)
  mb_render_background();
  CHECK(win_ps[0].count == 0);
  CHECK(ps_timer_armed == 0);  // (the settle timer set never to fire)
  CHECK(mb_host_present_sample(out) == 1 && out[0] == 2 && out[1] == 0 && out[2] == 0 && out[4] == 0);
  mb_render_foreground();
  // the last frames of a burst: settled by the timer, no frame drawn after; during the burst the timer is set about
  // once (setting a dispatch timer allocates: never each frame), and after it settles exactly once
  mb_host_present_sample(out);
  int sets0 = atomic_load(&ps_test_timer_sets), settles0 = atomic_load(&ps_test_settles);
  double burst0 = CACurrentMediaTime();
  for (int k = 0; k < 12; k++) {
    mb_render_frame_motion(0, 1.0 / 120.0, 120, k > 0, 0, 0);
    plain_frame(&s, 200 + 10 * k);
    mb_host_render_dirty(0, 0, 400, 300);
    mb_render_present(s.d, s.n, 1, 1, 1);
    present_drain();
  }
  int sets_burst = atomic_load(&ps_test_timer_sets) - sets0;
  // (12 frames: one setting, and one more for each 150 ms the burst took, never one a frame)
  CHECK(sets_burst >= 1 && sets_burst <= 1 + (int)((CACurrentMediaTime() - burst0) / 0.150) && sets_burst < 12);
  printf("apple_render_batch_test: 12 frames in %.1f ms set the settle timer %d times\n",
         (CACurrentMediaTime() - burst0) * 1000.0, sets_burst);
  CHECK(atomic_load(&ps_test_settles) == settles0);
  for (int k = 11; k >= 0; k--) ps_test_say(0, k, ps_ns(CACurrentMediaTime()) - k * 8333333LL);
  usleep(400000);
  present_drain();
  CHECK(atomic_load(&ps_test_settles) - settles0 == 1);
  CHECK(win_ps[0].count == 0);
  CHECK(mb_host_present_sample(out) == 1 && out[0] == 12);
  // two windows: 0 on a 120 Hz display, 1 on a 60 Hz one; window 1's frame made outside a tick right after window 0's
  // tick keeps nothing (its own rate: none said, not 120)
  mb_render_use(1);
  mb_render_init(layer2);
  mb_render_set_size(400, 300, 2);
  int sub0 = atomic_load(&ps_test_submitted);
  mb_render_use(0);
  mb_render_frame_motion(0, 1.0 / 120.0, 120, 1, 0, 0);
  mb_render_use(1);
  plain_frame(&s, 120);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);  // (outside a tick, window 1 never ticked: no rate of its own, never window 0's)
  mb_render_frame_motion(1, 1.0 / 60.0, 60, 0, 0, 0);
  plain_frame(&s, 160);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);  // (its own tick at 60 Hz)
  plain_frame(&s, 200);
  mb_host_render_dirty(0, 0, 400, 300);
  mb_render_present(s.d, s.n, 1, 1, 1);  // (outside a tick after it: its own 60 Hz kept)
  present_drain();
  CHECK(atomic_load(&ps_test_submitted) == sub0 && win_ps[1].count == 0);
  CHECK(render_wins[0].ps_next_follows == 1 && render_wins[0].ps_top_hz == 120);  // (window 0's tick still its own)
  mb_render_use(0);
  ps_next_clear(rw);
  mb_render_forget(1);
  CHECK(atomic_load(&win_layer_id[1]) == 0);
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
    for (int spin = 0; spin < 200 && atomic_load(&rw->ad_rb_busy[0]) + atomic_load(&rw->ad_rb_busy[1]) +
                                         atomic_load(&rw->ad_rb_busy[2]) > 0; spin++)
      usleep(100);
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
    for (int spin = 0; spin < 200 && atomic_load(&rw->ad_rb_busy[0]) + atomic_load(&rw->ad_rb_busy[1]) +
                                         atomic_load(&rw->ad_rb_busy[2]) > 0; spin++)
      usleep(100);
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
    for (int spin = 0; spin < 200 && atomic_load(&rw->ad_rb_busy[0]) + atomic_load(&rw->ad_rb_busy[1]) +
                                         atomic_load(&rw->ad_rb_busy[2]) > 0; spin++)
      usleep(100);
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

static void by_value_wait_rb(void) {
  for (int spin = 0; spin < 2000 && atomic_load(&rw->ad_rb_busy[0]) + atomic_load(&rw->ad_rb_busy[1]) +
                                        atomic_load(&rw->ad_rb_busy[2]) > 0; spin++)
    usleep(100);
}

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
    r1[16] = 20; r1[17] = 10; r1[18] = 380; r1[19] = 310;
    r1[24] = r1[25] = r1[26] = r1[27] = 42;
    r1[28] = r1[29] = r1[30] = r1[31] = rs;
    CHECK(is_simple_rect(s_rc.d, 0) == 1);

    float *r2 = add(&s_sq, 100, 100, 200, 120, 0, 0.2, 0.45, 0.85, 0);
    r2[16] = 20; r2[17] = 10; r2[18] = 380; r2[19] = 310;

    // Off-clip rect strictly outside clip (should collapse cleanly with zero pixels written)
    float *off = add(&s_rc, 390, 100, 40, 40, 0, 0.9, 0.1, 0.1, 0);
    off[16] = 20; off[17] = 10; off[18] = 380; off[19] = 310;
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
    panel[16] = 20; panel[17] = 10; panel[18] = 380; panel[19] = 310;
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
    a[16] = 20; a[17] = 10; a[18] = 380; a[19] = 310;
    a[24] = a[25] = a[26] = a[27] = 42;
    a[28] = a[29] = a[30] = a[31] = 1.0f;
    // Use an offscreen negative orc (clip_out) on s_ref to bypass mb_pieces without affecting any viewport pixel.
    MBStrip st[MB_STRIPS];
    int nb = mb_bands(s_flat.d, 0, 1, 2.0f, mb_strip(0, 0, 800, 640), st);
    CHECK(nb > 0);
    float *b = add(&s_ref, 20, 10, 360, 300, 0, 0.25, 0.55, 0.85, 0);
    b[4] = 42; b[36] = b[37] = b[38] = b[39] = 42;
    b[16] = 20; b[17] = 10; b[18] = 380; b[19] = 310;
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
        a[16] = 20; a[17] = 10; a[18] = (float)(lw - 20.0); a[19] = (float)(lh - 10.0);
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
  float *was_last = last_inst;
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

// A window drawn on a transparent ground (mb_render_set_clear) checked part by part: the reference is drawn as
// draw_parts draws the parts, so a part drawn right is never told apart from it.
static void test_clear_window_partial_check(CAMetalLayer *layer) {
  mb_render_init(layer);
  mb_render_set_size(320, 230, 2);
  mb_render_adaptive_reset();
  slots_invalidate();
  mb_render_set_clear(0, 1);
  int saved = partial_check;
  partial_check = 1;
  Scene s = {.W = 320, .H = 230};
  // (no ground drawn: the window's own, transparent, shows where nothing is)
  frosted(&s, 55, 145, 190, 40, 3, -1);
  float *cursor = add(&s, 90, 154, 2, 18, 0, 0.1, 0.2, 0.4, 0);
  mb_host_render_dirty(0, 0, -1, -1);
  mb_render_present(s.d, s.n, 1, 1, 1);
  int before = partial_frames, failures = partial_check_failures;
  cursor[8] = 0.95f;
  mb_host_render_dirty(88, 152, 6, 22);
  mb_render_present(s.d, s.n, 1, 1, 1);
  present_drain();
  CHECK(partial_frames == before + 1 && partial_check_failures == failures && partial_check_bytes == 0);
  printf("partial checker, transparent ground: %ld bytes apart\n", partial_check_bytes);
  partial_check = saved;
  mb_render_set_clear(0, 0);
  slots_invalidate();
  free(s.d);
}

static void test_shared_glass_binding(int kind) {
  const int W = 320, H = 230;
  mb_render_init_offscreen(W, H, 2);
  at_w = W; at_h = H; at_scale = 2;
  ensure_canvas(rw, W * 2, H * 2);
  slots_invalidate();
  at_texs = @{@1: stand_tex};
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
    draw_parts(cb, rw->cv, buf, s.n, 0.96, 0.96, 0.96, partial, partial ? &part : &whole, -1, 0);
    [cb commit]; [cb waitUntilCompleted];
    CHECK(cb.status == MTLCommandBufferStatusCompleted);
    CHECK(blurs_made - before == (kind == 4 ? 1 : 2) - partial);
    if (partial) {
      printf("shared glass, kind %d: scissor %lux%lu, new blurs %d\n", kind,
             (unsigned long)sc.width, (unsigned long)sc.height, blurs_made - before);
      CHECK(sc.width == (kind == 4 ? 14 : 210) && sc.height == (kind == 4 ? 46 : 90));
    }
  }
  at_texs = nil;
  free(s.d);
}

static void test_smooth_fades_partial(void) {
  const int W = 160, H = 120, scale = 2;
  mb_render_init_offscreen(W, H, scale);
  at_w = W; at_h = H; at_scale = scale; at_through_n = 0;
  ensure_canvas(rw, W * scale, H * scale);
  Scene s = {.W = W, .H = H};
  float *fade = add(&s, 0, 0, 80, 72, 0, 1, 1, 1, 0);
  fade[53] = fade[57] = 15.0f;
  MBDirty whole = { .told = 1, .whole = 1 };
  MBDirty part = { .told = 1 };
  dirty_add(&part, 0, 0, 80, 16);
  id<MTLBuffer> old = ring_put(s.d, s.n, 0, 0, 0, 1);
  id<MTLCommandBuffer> warm = [queue commandBuffer];
  draw_parts(warm, rw->cv, old, s.n, 0, 0, 0, 0, &whole, -1, 0);
  [warm commit]; [warm waitUntilCompleted];
  fade[53] = -15.0f;
  id<MTLBuffer> buf = ring_put(s.d, s.n, 0, 0, 0, 1);
  id<MTLCommandBuffer> partial = [queue commandBuffer];
  int np = draw_parts(partial, rw->cv, buf, s.n, 0, 0, 0, 1, &part, -1, 0);
  [partial commit]; [partial waitUntilCompleted];
  CHECK(np == 1 && sc.width > 0 && sc.width < W * scale && sc.height > 0 && sc.height < H * scale);
  int w = 0, h = 0, fw = 0, fh = 0;
  uint8_t *px = read_texture(rw->cv, &w, &h);
  id<MTLCommandBuffer> ref = [queue commandBuffer];
  draw_parts(ref, off_target, buf, s.n, 0, 0, 0, 0, &whole, -1, 0);
  [ref commit]; [ref waitUntilCompleted];
  uint8_t *all = read_texture(off_target, &fw, &fh);
  CHECK(px && all && w == W * scale && h == H * scale && fw == w && fh == h);
  if (px && all && fw == w && fh == h && w == W * scale && h == H * scale) {
    int different = 0;
    for (int i = 0; i < w * h; i++) different += memcmp(px + 4 * i, all + 4 * i, 4) != 0;
    printf("smooth fades: pixels different %d/%d\n", different, w * h);
    CHECK(different == 0 && abs(px[4 * (7 * w + 48)] - 40) <= 1);
  }
  free(px); free(all); free(s.d);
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
    draw_parts(warm, rw->cv, old, s.n, 0.96, 0.96, 0.96, 0, &whole, -1, 0);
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
    int np = draw_parts(partial, rw->cv, buf, s.n, 0.96, 0.96, 0.96, 1, &part, -1, 0);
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
    draw_parts(ref, off_target, buf, s.n, 0.96, 0.96, 0.96, 0, &whole, -1, 0);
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


int main(void) {
  @autoreleasepool {
    if (!MTLCreateSystemDefaultDevice()) {
      printf("apple_render_batch_test: skipped (no Metal device)\n");
      return 0;
    }
    CAMetalLayer *layer = [CAMetalLayer layer];
    mb_render_init(layer);
    count_encoders();
    test_blur_into();
    test_lookahead();
    test_settle_not_dropped(layer);
    test_settle_keeps_app_frame(layer);
    test_present_stages(layer);
    {
      CAMetalLayer *layer2 = [CAMetalLayer layer];
      layer2.allowsNextDrawableTimeout = NO;
      test_present_wind_down(layer, layer2);
    }
    test_ad_converge();
    test_backdrop_back();
    test_ad_settle_by_value(layer);
    test_long_run();
    test_wave5b_dark_peak_and_clear_elision();
    test_rounded_clip_culling_parity();
    test_next_room_oom();
    test_partial_check_current_frame(layer, 0);
    test_partial_check_current_frame(layer, 1);
    test_clear_window_partial_check(layer);
    test_shared_glass_binding(4);
    test_shared_glass_binding(8);
    test_shared_glass_binding(14);
    test_smooth_fades_partial();
    test_glass_overlay_damage();
  }
  if (failed) {
    fprintf(stderr, "apple_render_batch_test: %d failed\n", failed);
    return 1;
  }
  printf("apple_render_batch_test: OK\n");
  return 0;
}
