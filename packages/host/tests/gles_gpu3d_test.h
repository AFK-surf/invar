#include "gles_gpu3d_wire.h"

// Run Android's synchronous requests inline on this fixture's EGL thread.
static int sync_count3;
static int sync3(int kind, int id, const void *request, ...) {
  (void)id;
  REQUIRE3(kind == 12);
  sync_count3++;
  return eglGetCurrentContext() ? gl3d_run(request) : 0;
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
  mb_host_gpu3d_set_api(NULL);
  eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroyContext(dpy, next);
  puts("gles_gpu3d: depth/MSAA, HDR/mips, row order, 2D parity, lifetime and re-adoption passed");
  return failed != 0;
}
#undef REQUIRE3
#undef INTS3
