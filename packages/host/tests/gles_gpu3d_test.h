#include "gles_gpu3d_wire.h"

// Run Android's synchronous requests inline on this fixture's EGL thread, or (queued3) as it drains the app's queue
// there: into batches, each ended before anything that cannot go into one.
static int sync_count3, queued3;
static int sync3(int kind, int id, const void *request, ...) {
  (void)id;
  REQUIRE3(kind == 12);
  sync_count3++;
  if (!eglGetCurrentContext()) return 0;
  int ok = queued3 ? gl3d_run_queued(request, 1) : -1;
  if (ok >= 0) return ok;
  REQUIRE3(gl3d_batch_end());
  return gl3d_run(request);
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

// ---- Batches: the same frames drawn three ways, by the real bridge ----
//
// Each pass by itself, all it changes asked of GL first and put back; each in a batch of its own (gl3d_run); and as
// Android's GL thread drains the app's queue. Into the same layers, each frame's number in its colors: one left undrawn
// shows the frame before, one drawn with another pass's color or corners shows that.

enum { TINT3 = HALF3 + 1, OVER3, BEHIND3, FIRST3 = 11, LAYERS3 = 11, FRAMES3 = 8, PASSES3 = 12 };

static const mb_gpu3d_host_api *bridge3;
static int opened3, ended3, inside3, alone3;
static int begin3(int64_t dev, char **err) { return opened3++, bridge3->gles3_batch_begin(dev, err); }
static int end3(int64_t dev, char **err) { return ended3++, bridge3->gles3_batch_end(dev, err); }
static int render3(int64_t dev, int64_t rt, const void *pass, int64_t len, void *cmd, char **err) {
  ++*(gl3d_batch_open ? &inside3 : &alone3);
  return bridge3->render_pass_host(dev, rt, pass, len, cmd, err);
}

// A uniform's color: opaque; half over what is there, back faces cut; tested against depth but not written there.
static void tint_pipe3(int id) {
  int over = id == OVER3, depth = id == BEHIND3;
  Wire3 b = {0};
  str3(&b, "#version 300 es\nlayout(location=0) in vec2 pos; void main(){gl_Position=vec4(pos,0.,1.);}");
  str3(&b, "#version 300 es\nprecision highp float; layout(std140) uniform Tint{vec4 tint;}; out vec4 col;\n"
           "void main(){col=tint;}");
  INTS3(&b, 0,0,0, 1,0);
  str3(&b, "Tint");
  INTS3(&b, 0, 8,1,0,1,0, 0,depth,1,0, over ? 2 : 0,0, depth,0,2,
        over,over ? 4 : 1,over ? 5 : 0,0,1,over ? 5 : 0,over ? 4 : 0);
  REQUIRE3(mb_host_gpu3d_pipeline_create(id, b.bytes, b.n));
}

static void tint3(int frame, int pass) {
  float v[] = {(float)frame / 255, (float)pass / 255, (float)(255 - frame) / 255, pass == 2 ? .5f : 1};
  REQUIRE3(mb_host_gpu3d_buffer_update(2, 0, (const uint8_t *)v, sizeof v));
}

// All of the target right of so many of its columns.
static void right_of3(float *v, int columns) {
  float x = 2.f * (float)columns / SIDE3 - 1;
  float all[] = {x,-1, x+4,-1, x,3};
  memcpy(v, all, sizeof all);
}
static void corners3(int columns) {
  float v[6];
  right_of3(v, columns);
  REQUIRE3(mb_host_gpu3d_buffer_update(3, 0, (const uint8_t *)v, sizeof v));
}

static void tinted3(int layer, int pipe, int verts, int indices) {
  int depth = pipe == BEHIND3;
  Wire3 b = {0};
  INTS3(&b, pipe != OVER3,0,0,0,0,depth,0x3f800000,0,0,SIDE3,SIDE3,1);
  INTS3(&b, pipe,1,verts,indices,0,3,0,1, 1,0,2, 0, 0,0,0,0,0);
  REQUIRE3(mb_host_gpu3d_pass_run(layer, SIDE3, SIDE3, depth ? MB_GPU3D_TARGET_DEPTH : 0, b.bytes, b.n));
}

static void resources3(void) {
  float two[12], tint[4] = {0};
  uint16_t which[4] = {0};
  right_of3(two, 0);
  right_of3(two + 6, SIDE3 / 2);
  triangle3();
  REQUIRE3(mb_host_gpu3d_buffer_create(2, 3, (const uint8_t *)tint, sizeof tint));
  REQUIRE3(mb_host_gpu3d_buffer_create(3, 0, (const uint8_t *)two, 6 * sizeof *two));
  REQUIRE3(mb_host_gpu3d_buffer_create(4, 1, (const uint8_t *)which, sizeof which));
  REQUIRE3(mb_host_gpu3d_buffer_create(5, 0, (const uint8_t *)two, sizeof two));
  REQUIRE3(mb_host_gpu3d_sampler_create(1,0,0,0,0,0));
  for (int i = BANDS3; i <= HALF3; i++) pipe3(i);
  for (int i = TINT3; i <= BEHIND3; i++) tint_pipe3(i);
  REQUIRE3(gl_shader_create(9, "vec4 invar_frag(vec2 uv){return vec4(invar_u(0).x,step(uv.y,.25),1.-uv.x,1);}"));
}

// (what is written between two passes, or drawn by one for the next, must be there for it and not for the one before)
static void frame3(int f) {
  int asked = int_reads;
  tint3(f, 0);
  tinted3(11, TINT3, 1, 0);
  tint3(f, 1);
  tinted3(12, TINT3, 1, 0);
  corners3(f);
  tinted3(13, TINT3, 3, 0);
  tint3(f, 2);
  corners3(SIDE3 - 1 - f);
  tinted3(14, TINT3, 3, 0);
  tinted3(15, BEHIND3, 1, 0);
  tinted3(11, OVER3, 1, 0);
  pass3(16, COPY3, 11);
  pass3(16, GREEN3, 0);
  pass3(17, NEAR3, 0);
  // (nine passes and what is written between them, for the host's two questions; then a layer the 2D renderer draws,
  // its rows turned for the pass that reads it)
  if (gl3d_batch_open) REQUIRE3(inside3 == 9 && opened3 == 1 && int_reads - asked == 2);
  REQUIRE3(gl3d_batch_end());
  double red = f / 255.;
  REQUIRE3(gl_shader_run(9,20,SIDE3,SIDE3,&red,1,NULL,0,0));
  pass3(21, COPY3, 20);
  pass3(18, HALF3, 0);  // (its mip chain made by the host: never in a batch)
  uint16_t second = f & 1 ? 3 : 0, which[] = {second, (uint16_t)(second+1), (uint16_t)(second+2), 0};
  REQUIRE3(mb_host_gpu3d_buffer_update(4, 0, (const uint8_t *)which, sizeof which));  // (nor an index buffer's write)
  tint3(f, 3);
  tinted3(19, TINT3, 5, 4);
}

static int is_tint3(const uint8_t *pix, int column, int frame, int pass) {
  const uint8_t *p = pix + (size_t)(9 * SIDE3 + column) * 4;
  return p[0] == frame && p[1] == pass && p[2] == 255 - frame;
}

// A frame of the 2D renderer's, one of them in it.
static void show3(void) {
  float q[2 * MB_INST];
  rect_at(q, 0,0,SIDE3,SIDE3,4,1,1,1,MB_LAYER_TEX+16,SIDE3,SIDE3);
  q[12] = q[13] = 0;
  q[14] = q[15] = 1;
  rect_at(q + MB_INST, 3,3,SIDE3/2,SIDE3/3,0,0,.5,1,0,SIDE3,SIDE3);
  gl_present(q, 2, 0, 0, 0);
}

// Its layers, then what that shows.
static void picture3(uint8_t (*pix)[BYTES3], int f) {
  static const uint8_t none[4];
  for (int i = 0; i < LAYERS3; i++) REQUIRE3(gl_layer_read_rgba(FIRST3 + i, pix[i], BYTES3) == BYTES3);
  REQUIRE3(pix[9][0] == f && !memcmp(pix[9], pix[10], BYTES3));
  REQUIRE3(is_tint3(pix[1], 0, f, 1) && is_tint3(pix[8], SIDE3 - 1, f, 3) && is_tint3(pix[8], 0, f, 3) == !(f & 1));
  REQUIRE3(is_tint3(pix[2], f, f, 1) && (!f || !memcmp(pix[2] + (9 * SIDE3 + f - 1) * 4, none, 4)));
  REQUIRE3(is_tint3(pix[3], SIDE3 - 1 - f, f, 2) && !memcmp(pix[3] + (9 * SIDE3 + SIDE3 - 2 - f) * 4, none, 4));
  show3();
  uint8_t *shown = pixels_of_fb(target_fb);
  REQUIRE3(shown);
  memcpy(pix[LAYERS3], shown, BYTES3);
  free(shown);
}

// What the renderer takes GL's state to be between its draws: all else it sets before each use.
static void state3(GLint *s) {
  static const GLenum on[] = {GL_BLEND, GL_CULL_FACE, GL_DEPTH_TEST, GL_DITHER, GL_POLYGON_OFFSET_FILL,
                              GL_RASTERIZER_DISCARD, GL_SAMPLE_ALPHA_TO_COVERAGE, GL_SAMPLE_COVERAGE, GL_SCISSOR_TEST,
                              GL_STENCIL_TEST};
  static const GLenum is[] = {GL_ACTIVE_TEXTURE, GL_BLEND_SRC_RGB, GL_BLEND_SRC_ALPHA, GL_BLEND_DST_RGB,
                              GL_BLEND_DST_ALPHA, GL_BLEND_EQUATION_RGB, GL_BLEND_EQUATION_ALPHA, GL_DEPTH_WRITEMASK,
                              GL_FRONT_FACE, GL_DRAW_FRAMEBUFFER_BINDING, GL_READ_FRAMEBUFFER_BINDING,
                              GL_VERTEX_ARRAY_BINDING, GL_UNPACK_ALIGNMENT, GL_PIXEL_UNPACK_BUFFER_BINDING};
  for (size_t i = 0; i < sizeof on / sizeof *on; i++) *s++ = glIsEnabled(on[i]);
  for (size_t i = 0; i < sizeof is / sizeof *is; i++) glGetIntegerv(is[i], s++);
  glGetIntegerv(GL_VIEWPORT, s);
  glGetIntegerv(GL_COLOR_WRITEMASK, s + 4);
  for (int i = 0; i < 4; i++) {
    glActiveTexture(GL_TEXTURE0 + (GLenum)i);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, s + 8 + i);
    glGetIntegerv(GL_SAMPLER_BINDING, s + 12 + i);
  }
  glActiveTexture(GL_TEXTURE0);
}
enum { STATE3 = 10 + 14 + 16 };

static int as_left3(const GLint *want) {
  GLint is[STATE3], program;
  state3(is);
  for (int i = 0; i < STATE3; i++)
    if (is[i] != want[i]) return fprintf(stderr, "state %d: %d, not %d\n", i, is[i], want[i]), 0;
  glGetIntegerv(GL_CURRENT_PROGRAM, &program);
  return (GLuint)program == prog_now && glGetError() == GL_NO_ERROR;
}

// GL between two draws of the renderer's own, its program of a frame still bound or, after a shader's run, none; a
// viewport set that no pass has.
static void rest3(int after_frame) {
  if (after_frame) show3();
  else REQUIRE3(gl_shader_run(9,20,SIDE3,SIDE3,NULL,0,NULL,0,0));
  REQUIRE3(!prog_now == !after_frame);
  gl_bind_fb(GL_FRAMEBUFFER, target_fb);
  glViewport(3, 5, SIDE3 + 7, SIDE3 - 7);
}

static void batches3(void) {
  static uint8_t want[FRAMES3][LAYERS3 + 1][BYTES3], got[LAYERS3 + 1][BYTES3];
  static mb_gpu3d_host_api counted;
  bridge3 = gl3d_api_load();
  counted = *bridge3;
  counted.gles3_batch_begin = begin3;
  counted.gles3_batch_end = end3;
  counted.render_pass_host = render3;
  mb_host_gpu3d_reset();
  gl3d_api_store(&counted);
  REQUIRE3(mb_host_gpu3d_caps() && gl3d_batches());
  resources3();
  GLint left[STATE3];
  for (int way = 0; way < 3; way++) {
    gl3d_batch_off = !way;
    queued3 = way == 2;
    for (int f = 0; f < FRAMES3; f++) {
      opened3 = ended3 = inside3 = alone3 = 0;
      frame3(f);
      REQUIRE3(gl3d_batch_end() && opened3 == ended3 && inside3 + alone3 == PASSES3);
      // (queued: the frame's first nine, the index buffer's write, which cannot go into the one it opens, the last)
      if (!way) REQUIRE3(!opened3);
      else REQUIRE3(alone3 == 2 && opened3 == (way == 1 ? PASSES3 - 2 : 3));
      picture3(way ? got : want[f], f);
      if (way) REQUIRE3(!memcmp(got, want[f], sizeof got));
    }
    if (way) continue;
    rest3(0);  // (before any batch: what one left otherwise would stay so)
    state3(left);
  }
  // After a batch, whatever its last pass was, GL is as a shader's run leaves it.
  for (int i = BANDS3; i <= BEHIND3; i++) {
    if (i == FAR3 || i == HALF3) continue;
    rest3(1);
    opened3 = inside3 = 0;
    if (i >= TINT3) tinted3(i == BEHIND3 ? 15 : 11, i, 1, 0);
    else pass3(i == NEAR3 ? 17 : 16, i, i == COPY3 ? 11 : 0);
    REQUIRE3(opened3 == 1 && inside3 == 1 && gl3d_batch_open && gl3d_batch_end() && as_left3(left));
  }
  // One whose end fails is off, and the last on this device: the frames after it are drawn all the same.
  rest3(1);
  tinted3(11, OVER3, 1, 0);
  epoxy_glEnable(0xdead);
  REQUIRE3(gl3d_batch_open && !gl3d_batch_end() && gl3d_batch_off && as_left3(left));
  gl3d_batch_lost_layer(11);
  REQUIRE3(!mb_layer_gl_tex(11) && !gl_layer_read_rgba(11, got[0], BYTES3) && mb_layer_gl_tex(12));
  for (int again = 0; again < 2; again++) {
    opened3 = inside3 = alone3 = 0;
    frame3(5);
    REQUIRE3(gl3d_batch_end() && (again ? opened3 == 3 && alone3 == 2 : !opened3 && alone3 == PASSES3));
    picture3(got, 5);
    REQUIRE3(!memcmp(got, want[5], sizeof got));
    if (again) break;
    mb_host_gpu3d_reset();
    REQUIRE3(mb_host_gpu3d_caps() && gl3d_batches());
    resources3();
    queued3 = 0;
    frame3(4);  // (a target is wrapped by its first pass on a device, by itself)
    queued3 = 1;
  }
  queued3 = 0;
  mb_host_gpu3d_reset();
  gl3d_api_store(bridge3);
  puts("gles_gpu3d: batches ok");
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
  batches3();
  mb_host_gpu3d_set_api(NULL);
  eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroyContext(dpy, next);
  puts("gles_gpu3d: depth/MSAA, HDR/mips, row order, 2D parity, lifetime and re-adoption passed");
  return failed != 0;
}
#undef REQUIRE3
#undef INTS3
