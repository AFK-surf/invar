#include "gles_gpu3d_wire.h"

// Run Android's synchronous requests inline on this fixture's EGL thread.
static int sync_count3;
static int sync3(int kind, int id, const void *request, ...) {
  (void)id;
  REQUIRE3(kind == 12);
  sync_count3++;
  return eglGetCurrentContext() ? gl3d_run((GL3DRequest *)request) : 0;
}

static void bands3(int layer, int corner) {
  uint8_t pix[BYTES3];
  REQUIRE3(gl_layer_read_rgba(layer, pix, sizeof pix) == sizeof pix);
  REQUIRE3(pix[(8*SIDE3+16)*4] > 250 && pix[(24*SIDE3+16)*4+2] > 250);
  if (corner) REQUIRE3(pix[(SIDE3+1)*4+1] > 250);
}

static void mesh3(int layer, int source) {
  float s = source ? SIDE3 : 4;
  float verts[] = {0,0,0,0, s,0,1,0, s,s,1,1, 0,s,0,1};
  int32_t idx[] = {0,1,2,0,2,3};
  float cmd[24] = {0,6,0,source ? MB_LAYER_TEX+source : 0,0,0,0,1,16,16,1.f/16,1.f/16};
  cmd[20] = cmd[22] = source != 0;
  cmd[21] = 1;
  REQUIRE3(gl_mesh_draw_batch(layer, SIDE3, SIDE3, source != 0, verts, 4, idx, 6, cmd, 1));
  REQUIRE3(!gl_layer_find(layer)->top_down);
  bands3(layer, !source);
}

static GLuint failed_name3;
static int64_t reject3(int64_t dev, const mb_gpu3d_host_texture *t, char **err) {
  (void)dev;
  (void)err;
  failed_name3 = (GLuint)(uintptr_t)t->texture;
  return 0;
}

static GLuint mip3(void) {
  uint8_t data[32] = {0};
  REQUIRE3(mb_host_gpu3d_texture_create(1, 2, 2, 3, 1, data, sizeof data));
  GLuint name = (GLuint)mb_gpu3d_map_get(&gl3d_mips, 1);
  REQUIRE3(glIsTexture(name));
  return name;
}

// Take once as Android does. The pending list has not been flipped yet.
static void take3(int layer) {
  handed_frame got = {.count=1, .w=SIDE3, .h=SIDE3, .scale=1, .scan_flags=MB_SCAN_POS_TEX};
  got.f = fm_pool_take(gl_frame_floats(1), &got.cap);
  REQUIRE3(got.f);
  rect_at(got.f, 0,0,SIDE3,SIDE3,4,1,1,1,MB_LAYER_TEX+layer,SIDE3,SIDE3);
  got.f[12] = got.f[13] = 0;
  got.f[14] = got.f[15] = 1;
  kept_layer_uvs_flipped = gl_layers_n > 0;
  fm_keep(&got, 1);
}

static void redraw3(void) {
  draw_kept();
  uint8_t *pix = pixels_of_fb(target_fb);
  REQUIRE3(pix && pix[(23*SIDE3+16)*4] > 250 && pix[(7*SIDE3+16)*4+2] > 250);
  free(pix);
}

static void pause3(EGLDisplay dpy) {
  REQUIRE3(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
  GL3D_CLEAR_CAPS();
  uint8_t data[16] = {0};
  REQUIRE3(!mb_host_gpu3d_caps());
  REQUIRE3(!mb_host_gpu3d_texture_create(2, 2, 2, 0, 1, data, sizeof data));
  mb_host_gpu3d_texture_destroy(1);
  REQUIRE3(gl3d_n_pending == 1);
}

static int layer_write_pass3(void) {
  pass3(LAYER_ID, BANDS3, 0);
  return 1;
}

// (its color drawn, its mip chain then refused)
static int layer_write_pass_refused3(void) {
  Wire3 b = {0};
  INTS3(&b, 1,0,0,0,0,0,0x3f800000,0,0,SIDE3,SIDE3,1);
  INTS3(&b, HALF3,1,1,0,0,3,0,1,0,0,0,0,0,4,4);
  sim_gl_err = GL_OUT_OF_MEMORY;
  int ok = mb_host_gpu3d_pass_run(LAYER_ID, SIDE3, SIDE3, MB_GPU3D_TARGET_FLOAT16 | MB_GPU3D_TARGET_MIPMAPS, b.bytes, b.n);
  REQUIRE3(sim_gl_err == GL_NO_ERROR);
  return ok;
}

// ---- Compiled aside, by a thread in a context of its own ----
// `hold3`: the thread is held as it begins a job, or as it has done all of it.
static pthread_mutex_t hold_mu3 = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t hold_cv3 = PTHREAD_COND_INITIALIZER;
static enum { FREE3, BEFORE3, AFTER3 } hold3;
static int held3;
static EGLContext aside_ctx3;
static const mb_gpu3d_host_api *real3;
static mb_gpu3d_host_api holding3;

static void hold_at3(int at) {
  pthread_mutex_lock(&hold_mu3);
  if ((int)hold3 == at) {
    held3 = 1;
    pthread_cond_broadcast(&hold_cv3);
    while ((int)hold3 == at) pthread_cond_wait(&hold_cv3, &hold_mu3);
    held3 = 0;
  }
  pthread_mutex_unlock(&hold_mu3);
}
static int run_held3(int64_t job) {
  aside_ctx3 = eglGetCurrentContext();
  hold_at3(BEFORE3);
  int rc = real3->pipeline_job_run(job);
  hold_at3(AFTER3);
  return rc;
}
static void set_hold3(int at) {
  pthread_mutex_lock(&hold_mu3);
  hold3 = at;
  pthread_cond_broadcast(&hold_cv3);
  pthread_mutex_unlock(&hold_mu3);
}
static void until_held3(void) {
  int held = 0;
  for (int i = 0; i < 30000 && !held; i++) {
    pthread_mutex_lock(&hold_mu3);
    held = held3;
    pthread_mutex_unlock(&hold_mu3);
    if (!held) usleep(1000);
  }
  REQUIRE3(held);
}
static int settled3(int id) {
  int st = 0;
  for (int i = 0; i < 30000 && !(st = mb_host_gpu3d_pipeline_status(id)); i++) usleep(1000);
  return st;
}
static void start3(int id) {
  Wire3 b = {0};
  desc3(&b, id);
  REQUIRE3(mb_host_gpu3d_pipeline_start(id, b.bytes, b.n));
}
static void start_batch3(int a, int b, int broken) {
  int32_t ids[] = {a, b};
  Wire3 all = {0};
  INTS3(&all, 2);
  for (int i = 0; i < 2; i++) {
    Wire3 one = {0};
    desc3(&one, ids[i]);
    // (a letter of the last shader's `void main`)
    if (broken && i) *(char *)memchr(one.bytes + one.n - 200, '{', 200) = '(';
    INTS3(&all, (int)one.n);
    words3(&all, one.bytes, one.n);
  }
  REQUIRE3(mb_host_gpu3d_pipelines_start(ids, 2, all.bytes, all.n));
}
static void hook3(void) {
  REQUIRE3(mb_host_gpu3d_caps());
  real3 = gl3d.api;
  holding3 = *real3;
  holding3.pipeline_job_run = run_held3;
  gl3d.api = &holding3;
}

static void aside3(EGLDisplay dpy, EGLConfig cfg, const EGLint *attrs) {
  EGLContext ctx = eglGetCurrentContext();
  for (int i = BANDS3; i <= HALF3; i++) mb_host_gpu3d_pipeline_destroy(i);
  pipe3(BANDS3);
  REQUIRE3(mb_host_gpu3d_sampler_create(1,0,0,0,0,0));
  hook3();

  // Not ready before the thread is through with it; the thread that draws goes on meanwhile, its state untouched.
  GLint fb, now;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
  for (int at = BEFORE3; at <= AFTER3; at++) {
    int id = at == BEFORE3 ? HALF3 : COPY3;
    set_hold3(at);
    int woken = atomic_load(&wakes3);
    start3(id);
    until_held3();
    REQUIRE3(aside_ctx3 != EGL_NO_CONTEXT && aside_ctx3 != ctx && eglGetCurrentContext() == ctx);
    REQUIRE3(mb_host_gpu3d_pipeline_status(id) == 0 && atomic_load(&wakes3) == woken);
    REQUIRE3(!try_pass3(2, id, id == COPY3 ? 1 : 0) && mb_host_gpu3d_last_error() == 0);
    if (id == COPY3) {
      // (a layer that is not there, the target's own: said while it compiles)
      REQUIRE3(!try_pass3(2, id, 77) && mb_host_gpu3d_last_error() == 2);
      REQUIRE3(!try_pass3(1, id, 1) && mb_host_gpu3d_last_error() == 2);
    }
    pass3(1, BANDS3, 0);
    bands3(1, 0);
    REQUIRE3(mb_host_gpu3d_pipeline_status(id) == 0);
    set_hold3(FREE3);
    for (int i = 0; i < 30000 && atomic_load(&wakes3) == woken; i++) usleep(1000);
    REQUIRE3(mb_host_gpu3d_pipeline_status(id) == 1);
    pass3(2, id, id == COPY3 ? 1 : 0);
    bands3(2, 0);
  }
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &now);
  REQUIRE3(now == fb && glGetError() == GL_NO_ERROR);

  // A batch is ready, or fails, as a whole.
  set_hold3(AFTER3);
  start_batch3(NEAR3, FAR3, 0);
  until_held3();
  REQUIRE3(!mb_host_gpu3d_pipeline_status(NEAR3) && !mb_host_gpu3d_pipeline_status(FAR3));
  set_hold3(FREE3);
  REQUIRE3(settled3(NEAR3) == 1 && mb_host_gpu3d_pipeline_status(FAR3) == 1);
  pass3(1, NEAR3, 0);
  bands3(1, 0);
  start_batch3(20 + BANDS3, 20 + HALF3, 1);
  REQUIRE3(settled3(20 + BANDS3) == -1 && mb_host_gpu3d_pipeline_status(20 + HALF3) == -1);

  // Released, and the app's reset, while it compiles.
  set_hold3(BEFORE3);
  start3(GREEN3);
  until_held3();
  mb_host_gpu3d_pipeline_destroy(GREEN3);
  REQUIRE3(mb_host_gpu3d_pipeline_status(GREEN3) == -1);
  start3(GREEN3);
  set_hold3(FREE3);
  REQUIRE3(settled3(GREEN3) == 1);
  set_hold3(BEFORE3);
  mb_host_gpu3d_pipeline_destroy(GREEN3);
  start3(GREEN3);
  until_held3();
  mb_host_gpu3d_reset();
  REQUIRE3(mb_host_gpu3d_pipeline_status(GREEN3) == -1);
  set_hold3(FREE3);
  start3(BANDS3);
  REQUIRE3(settled3(BANDS3) == 1);
  hook3();  // (the device made again has the host's own table)

  // The context gone while it compiles: nothing of it is left, and in the new one all works again.
  set_hold3(BEFORE3);
  start3(HALF3);
  until_held3();
  const gl3d_worker *was = gl3d_aside;
  REQUIRE3(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
  EGLContext next = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
  REQUIRE3(next && eglDestroyContext(dpy, ctx) && eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, next));
  gl_layers_lost();
  gl_setup();
  REQUIRE3(mb_host_gpu3d_pipeline_status(HALF3) == -1 && mb_host_gpu3d_pipeline_status(BANDS3) == -1);
  triangle3();
  gl3d.api = &holding3;
  start3(HALF3);
  REQUIRE3(gl3d_aside && gl3d_aside != was);
  set_hold3(FREE3);
  REQUIRE3(settled3(HALF3) == 1);
  pass3(2, HALF3, 0);
  bands3(2, 0);

  // No second context to be had (1), or none the other thread can use (2): compiled by the thread that draws, ready as
  // the call returns.
  for (int how = 1; how <= 2; how++) {
    REQUIRE3(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    ctx = next;
    next = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
    REQUIRE3(next && eglDestroyContext(dpy, ctx) && eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, next));
    gl_layers_lost();
    gl_setup();
    no_context3 = how;
    drawing3 = pthread_self();
    aside_ctx3 = EGL_NO_CONTEXT;
    triangle3();
    start3(BANDS3);
    REQUIRE3(mb_host_gpu3d_pipeline_status(BANDS3) == 1 && !aside_ctx3 && !gl3d_aside);
    REQUIRE3(eglGetCurrentContext() == next);
    no_context3 = 0;
    pass3(1, BANDS3, 0);
    bands3(1, 0);
  }
  puts("gles_gpu3d: compiled aside: ready when done, batch, release, reset, context loss, no context for it passed");
}

// Shaders the driver has never seen, `lines` long: pipeline `id`.
static size_t unseen3(uint8_t *b, size_t cap, int id, int lines) {
  static char fs[60000];
  int n = snprintf(fs, sizeof fs, "#version 300 es\nprecision highp float; in vec2 uv; out vec4 col;\n"
                   "void main(){vec4 c=vec4(uv,%d.,%d.);\n", (int)getpid(), id);
  for (int i = 0; i < lines; i++) {
    n += snprintf(fs + n, sizeof fs - n, "c=sin(c.yzwx*%d.1+c)+cos(c.wxyz*c.x)*exp(c.zwxy);\n", i);
  }
  snprintf(fs + n, sizeof fs - n, "col=c;}");
  const char *vs = "#version 300 es\nlayout(location=0) in vec2 pos; out vec2 uv;\n"
                   "void main(){uv=pos;gl_Position=vec4(pos,.2,1.);}";
  const int32_t rest[] = {0,0,0, 0,0, 8,1,0,1,0, 0,0,1,0,0,0,0,0,2,0,1,0,0,1,0,0};
  size_t at = 0;
  const char *both[] = {vs, fs};
  for (int i = 0; i < 2; i++) {
    int32_t len = (int32_t)strlen(both[i]);
    REQUIRE3(at + 4 + len + sizeof rest <= cap);
    memcpy(b + at, &len, 4), memcpy(b + at + 4, both[i], len), at += 4 + len;
  }
  memcpy(b + at, rest, sizeof rest);
  return at + sizeof rest;
}

// A process that exits `after` microseconds into the compile of six big ones.
static int exit3(int after) {
  REQUIRE3(mb_host_gpu3d_set_api(pion_gpu_host_api_v1()));
  static uint8_t b[62000];
  for (int p = 0; p < 6; p++) {
    size_t n = unseen3(b, sizeof b, 100 + p, 400);
    REQUIRE3(mb_host_gpu3d_pipeline_start(100 + p, b, (int64_t)n));
  }
  REQUIRE3(gl3d_aside);
  usleep(after);
  printf("gles_gpu3d: exits, %d of 6 pipelines made\n", atomic_load(&wakes3));
  fflush(stdout);
  return 0;
}

static double ms3(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}
static int cmp3(const void *a, const void *b) {
  double d = *(const double *)a - *(const double *)b;
  return (d > 0) - (d < 0);
}
static void say3(const char *what, double *t, int n) {
  REQUIRE3(n > 0);
  double sum = 0;
  for (int i = 0; i < n; i++) sum += t[i];
  qsort(t, n, sizeof *t, cmp3);
  printf("  %-42s n=%-5d median %8.3f  longest %8.3f  sum %9.1f ms\n", what, n, t[n / 2], t[n - 1], sum);
}
// What the thread that draws pays for new pipelines of `lines` lines, by hand (INVAR_TEST_GPU3D_COST): printed, nothing
// of it checked.
static int cost3(int lines) {
  enum { N3 = 16, DRAWS3 = 20000 };
  static uint8_t b[62000];
  static double draws[DRAWS3];
  double t[N3], t0;
  REQUIRE3(mb_host_gpu3d_set_api(pion_gpu_host_api_v1()));
  triangle3();
  pipe3(BANDS3);
  pass3(1, BANDS3, 0);
  bands3(1, 0);
  printf("gles_gpu3d: %d pipelines of %d lines, %s\n", N3, lines, glGetString(GL_RENDERER));
  for (int aside = 0; aside < 2; aside++) {
    int base = 100 + aside * N3, drawn = 0;
    double from = ms3();
    for (int i = 0; i < N3; i++) {
      size_t n = unseen3(b, sizeof b, base + i, lines);
      t0 = ms3();
      REQUIRE3((aside ? mb_host_gpu3d_pipeline_start : mb_host_gpu3d_pipeline_create)(base + i, b, (int64_t)n));
      t[i] = ms3() - t0;
    }
    say3(aside ? "asked for (after)" : "compiled in the call (before)", t, N3);
    for (int left = N3; aside && left && drawn < DRAWS3;) {
      t0 = ms3();
      pass3(1, BANDS3, 0);
      glFinish();
      draws[drawn++] = ms3() - t0;
      usleep(1000);  // (as between frames: some drivers let the thread that draws alone in otherwise)
      left = 0;
      for (int i = 0; i < N3; i++) left += mb_host_gpu3d_pipeline_status(base + i) == 0;
    }
    if (aside) {
      printf("  %-42s %.1f ms\n", "all ready after", ms3() - from);
      say3("another pass, while they compile", draws, drawn);
      for (int i = 0; i < drawn; i++) {
        t0 = ms3();
        pass3(1, BANDS3, 0);
        glFinish();
        draws[i] = ms3() - t0;
        usleep(1000);
      }
      say3("the same, nothing compiling", draws, drawn);
    }
    for (int k = 0; k < 2; k++) {
      for (int i = 0; i < N3; i++) {
        t0 = ms3();
        pass3(2, base + i, 0);
        glFinish();
        t[i] = ms3() - t0;
      }
      say3(k ? "their second draw" : "their first draw", t, N3);
    }
  }
  return failed != 0;
}

static int test_gpu3d(EGLDisplay dpy, EGLConfig cfg, EGLContext ctx, const EGLint *attrs) {
  fb_w = fb_h = cur_w = cur_h = SIDE3;
  cur_scale = 1;
  GLuint tex;
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, SIDE3, SIDE3);
  glGenFramebuffers(1, &target_fb);
  glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  REQUIRE3(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
  float q[MB_INST];
  uint8_t *before[3];
  for (int round = 0; round < 2; round++) {
    for (int i = 0; i < 3; i++) {
      if (round) pass3(1, BANDS3, 0);
      rect_at(q, i, i, 25, 25, 0, i==0, i==1, i==2, 0, SIDE3, SIDE3);
      gl_present(q, 1, 0, 0, 0);
      uint8_t *p = pixels_of_fb(target_fb);
      REQUIRE3(p && p[(16*SIDE3+16)*4+i] > 250);
      if (!round) before[i] = p;
      else {
        REQUIRE3(!memcmp(p, before[i], BYTES3));
        free(p);
        free(before[i]);
      }
    }
    if (round) break;
    REQUIRE3(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    REQUIRE3(mb_host_gpu3d_set_api(pion_gpu_host_api_v1()));
    REQUIRE3(!mb_host_gpu3d_caps());
    REQUIRE3(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    REQUIRE3(mb_host_gpu3d_caps());
    int calls = sync_count3;
    REQUIRE3(mb_host_gpu3d_caps() && calls == sync_count3);
    // Missing GLSL is diagnosed once even when retried under a different ID in a batch.
    Wire3 missing = {0}, batch = {0};
    INTS3(&missing, 0,0,0,0,0,0,0, 8,1,0,1,0, 0,0,1,0,0,0,0,0,2,0,1,0,0,1,0,0);
    REQUIRE3(!mb_host_gpu3d_pipeline_create(70, missing.bytes, missing.n));
    INTS3(&batch, 1,(int)missing.n);
    words3(&batch, missing.bytes, missing.n);
    int32_t retry = 71;
    REQUIRE3(!mb_host_gpu3d_pipelines_create(&retry, 1, batch.bytes, batch.n));
    REQUIRE3(gl3d_warnings.count == 1);
    triangle3();
    REQUIRE3(mb_host_gpu3d_sampler_create(1,0,0,0,0,0));
    GLint program, fb;
    glGetIntegerv(GL_CURRENT_PROGRAM, &program);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &fb);
    GLuint cached = prog_now;
    kprog *cur = prog_cur;
    for (int i = BANDS3; i <= HALF3; i++) pipe3(i);
    pass3(1, NEAR3, 0);
    GLint actual;
    glGetIntegerv(GL_CURRENT_PROGRAM, &actual);
    REQUIRE3(actual == program && prog_now == cached && prog_cur == cur);
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &actual);
    REQUIRE3(actual == fb && glGetError() == GL_NO_ERROR);
    REQUIRE3(gl3d.rt_len == 1 && gl3d.rts[0].samples == 4);
    bands3(1, 0);
  }
  rect_at(q, 0,0,SIDE3,SIDE3,4,1,1,1,MB_LAYER_TEX+1,SIDE3,SIDE3);
  q[12] = q[13] = 0;
  q[14] = q[15] = 1;
  gl_present(q, 1, 0, 0, 0);
  uint8_t *p = pixels_of_fb(target_fb);
  REQUIRE3(p && p[(23*SIDE3+16)*4] > 250 && p[(7*SIDE3+16)*4+2] > 250);
  free(p);
  pass3(2, HALF3, 0);
  REQUIRE3(gl_layer_find(2)->is_f16 && gl_layer_find(2)->mipmaps);
  bands3(2, 0);
  int32_t hdr = MB_LAYER_TEX+2;
  REQUIRE3(gl_shader_create(2, "vec4 invar_frag(vec2 uv){return invar_tex0_lod(uv, 2.0);}"));
  REQUIRE3(gl_shader_run(2,5,SIDE3,SIDE3,NULL,0,&hdr,1,0));
  bands3(5, 0);
  pass3(3, BANDS3, 0);
  REQUIRE3(gl_shader_create(3, "vec4 invar_frag(vec2 uv){if(max(uv.x,uv.y)>.125)discard;return vec4(0,1,0,1);}"));
  REQUIRE3(gl_shader_run(3,3,SIDE3,SIDE3,NULL,0,NULL,0,0));
  bands3(3, 1);
  int32_t tid = MB_LAYER_TEX+1;
  REQUIRE3(gl_shader_create(1, "vec4 invar_frag(vec2 uv){return invar_tex0(uv);}"));
  REQUIRE3(gl_shader_run(1,3,SIDE3,SIDE3,NULL,0,&tid,1,0));
  REQUIRE3(!gl_layer_find(3)->top_down);
  bands3(3, 0);
  layer_write_test("gpu3d_pass_run", layer_write_pass3, 1);
  layer_write_test("gpu3d_pass_run, as large", layer_write_pass3, 1);
  pass3(LAYER_ID, HALF3, 0);
  layer_write_test("gpu3d_pass_run refused", layer_write_pass_refused3, 0);
  gl_layer_destroy(LAYER_ID);
  REQUIRE3(!failed);
  take3(3);
  pass3(4, COPY3, 3);
  redraw3();
  bands3(4, 0);
  mesh3(4, 1);
  pass3(4, GREEN3, 0);
  bands3(4, 1);
  mesh3(1, 0);
  uint8_t zeros[BYTES3] = {0};
  pass3(4, BANDS3, 0);
  REQUIRE3(gl_layer_upload_rgba(4,SIDE3,SIDE3,zeros,sizeof zeros));
  REQUIRE3(!gl_layer_find(4)->top_down);
  take3(3);
  REQUIRE3(gl_layer_render(3,SIDE3,SIDE3,1,q,1));
  redraw3();
  REQUIRE3(!gl_layer_find(3)->top_down);
  GLuint first = mip3(), second = mip3();
  REQUIRE3(!glIsTexture(first));
  const mb_gpu3d_host_api *api = gl3d.api;
  mb_gpu3d_host_api reject = *api;
  reject.texture_wrap = reject3;
  gl3d.api = &reject;
  REQUIRE3(!mb_host_gpu3d_texture_create(1,2,2,0,1,zeros,16));
  gl3d.api = api;
  REQUIRE3(failed_name3 && !glIsTexture(failed_name3) && glIsTexture(second));
  pause3(dpy);
  REQUIRE3(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
  REQUIRE3(mb_host_gpu3d_caps() && !glIsTexture(second));
  GLuint third = mip3();
  pass3(1, BANDS3, 0);
  bands3(1, 0);
  REQUIRE3(glIsTexture(third) && !gl3d_n_pending);
  mb_host_gpu3d_reset();
  REQUIRE3(!glIsTexture(third) && !atomic_load(&gl3d_cached_caps));
  GLuint stale = mip3();
  pause3(dpy);
  EGLContext next = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, attrs);
  REQUIRE3(next && eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, next));
  glBindTexture(GL_TEXTURE_2D, stale);
  gl_layers_lost();
  REQUIRE3(!gl3d.dev && glIsTexture(stale));
  gl_setup();
  GLuint replacement = mip3();
  REQUIRE3(!gl3d_n_pending && mb_host_gpu3d_caps());
  triangle3();
  pipe3(BANDS3);
  pass3(1, BANDS3, 0);
  bands3(1, 0);
  REQUIRE3(glIsTexture(stale) && glIsTexture(replacement));
  aside3(dpy, cfg, attrs);
  next = eglGetCurrentContext();
  mb_host_gpu3d_set_api(NULL);
  eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroyContext(dpy, next);
  puts("gles_gpu3d: depth/MSAA, HDR/mips, row order, 2D parity, lifetime and re-adoption passed");
  return failed != 0;
}
#undef REQUIRE3
#undef INTS3
