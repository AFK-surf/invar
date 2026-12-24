// An offscreen layer written while another window's frame is held (linux_render.c's RenderWin): the layer's texture is
// every window's, so a window put back after draws no part of its kept canvas over the layer as it was. Window B shows
// the layer, window A is put in place, the layer is written, then B draws a frame said to differ only far from the
// layer: its pixels are those of the same frame drawn whole. Every path that writes a layer, and each window as the
// one written from. Drawn as a window's frame is (a framebuffer bound, mb_render_target: the canvas kept beside it) on
// EGL's surfaceless platform. Linked against the Linux host objects (scripts/check-linux-host.sh).
#include <epoxy/egl.h>
#include <epoxy/gl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "moonbit.h"
#include "linux.h"

moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + ((size_t)len + 1) * sizeof(uint16_t));
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  return (moonbit_string_t)(raw + 2);
}

moonbit_string_t moonbit_make_string(int32_t len, uint16_t fill) {
  moonbit_string_t s = moonbit_make_string_raw(len);
  for (int32_t i = 0; i < len; i++) s[i] = fill;
  return s;
}

moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + (size_t)len + 1);
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  uint8_t *p = (uint8_t *)(raw + 2);
  if (len > 0) memset(p, fill, (size_t)len);
  return p;
}

void moonbit_decref(void *p) { (void)p; }

extern void mb_host_render_dirty(double x, double y, double w, double h);
extern int32_t mb_host_layer_render(int32_t id, int32_t pw, int32_t ph, double scale, const float *inst, int32_t count);
extern void mb_host_layer_destroy(int32_t id);
extern int32_t mb_host_layer_upload_rgba(int32_t id, int32_t pw, int32_t ph, const uint8_t *rgba, int32_t len);
extern int32_t mb_host_shader_create(int32_t id, const char *msl, const char *glsl, const char *hlsl);
extern void mb_host_shader_destroy(int32_t id);
extern int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                                  const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                                  int32_t flags);
extern int32_t mb_host_mesh_draw_batch(int32_t target_layer_id, int32_t pw, int32_t ph, int32_t clear,
                                       const float *verts, int32_t n_verts, const int32_t *indices, int32_t n_indices,
                                       const float *cmds, int32_t n_cmds);

static int failed;
#define CHECK(c)                                                          \
  do {                                                                    \
    if (!(c)) fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c), failed = 1; \
  } while (0)

enum { INST = 64, W = 120, H = 90, LAYER = 4242, LW = 40, LH = 30 };

static void rect_at(float *d, float x, float y, float w, float h, int kind, float r, float g, float b, float tid) {
  memset(d, 0, INST * sizeof *d);
  d[0] = x, d[1] = y, d[2] = w, d[3] = h;
  d[5] = (float)kind;
  d[8] = r, d[9] = g, d[10] = b, d[11] = 1;
  d[18] = W, d[19] = H;
  d[20] = tid;
}

// Frame `i`: the layer, and a small square away from it with a colour of its own each frame.
static void draw(GLuint fb, int i, int whole, uint8_t *out) {
  float sc[3 * INST];
  rect_at(sc, 0, 0, W, H, 0, 1, 1, 1, 0);
  rect_at(sc + INST, 10, 10, LW, LH, 4, 1, 1, 1, (float)(MB_LAYER_TEX + LAYER));
  rect_at(sc + 2 * INST, 100, 70, 8, 8, 0, 0.2f * (float)(i % 5), 0, 0, 0);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  mb_render_target(W, H, W, H, 1);
  if (whole) mb_host_render_dirty(0, 0, -1, -1);
  else mb_host_render_dirty(100, 70, 8, 8);
  mb_render_present(sc, 3, 1, 1, 1);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, out);
}

static uint8_t px[LW * LH * 4];
static int upload(uint8_t r, uint8_t g) {
  for (int i = 0; i < LW * LH; i++) px[i * 4] = r, px[i * 4 + 1] = g, px[i * 4 + 3] = 255;
  return mb_host_layer_upload_rgba(LAYER, LW, LH, px, sizeof px);
}
static int write_upload(void) { return upload(0, 200); }
static int write_render(void) {
  float q[INST];
  rect_at(q, 0, 0, LW, LH, 0, 0, 0.8f, 0.1f, 0);
  return mb_host_layer_render(LAYER, LW, LH, 1, q, 1);
}
static int write_shader(void) { return mb_host_shader_run(LAYER, LAYER, LW, LH, NULL, 0, NULL, 0, 0); }
static int write_mesh(void) {
  const float verts[] = {0, 0, 0, 0, LW, 0, 1, 0, LW, LH, 1, 1, 0, LH, 0, 1};
  const int32_t idx[] = {0, 1, 2, 0, 2, 3};
  float cmd[24] = {0, 6, 0, 0, 0, 0, 0, 1, 16, 16, 1.0f / 16, 1.0f / 16};
  cmd[21] = 1;
  return mb_host_mesh_draw_batch(LAYER, LW, LH, 1, verts, 4, idx, 6, cmd, 1);
}
static int write_destroy(void) {
  mb_host_layer_destroy(LAYER);
  return 1;
}

int main(void) {
  EGLDisplay d = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
  if (d == EGL_NO_DISPLAY || !eglInitialize(d, NULL, NULL)) {
    fprintf(stderr, "linux_windows_layer_test: no surfaceless EGL\n");
    return 1;
  }
  eglBindAPI(EGL_OPENGL_ES_API);
  const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
  EGLContext ctx = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
  if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
    fprintf(stderr, "linux_windows_layer_test: no OpenGL ES 3 context\n");
    return 1;
  }
  mb_render_setup();
  GLuint fb[2], tex[2];
  glGenFramebuffers(2, fb);
  glGenTextures(2, tex);
  for (int k = 0; k < 2; k++) {
    glBindTexture(GL_TEXTURE_2D, tex[k]);
    glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, W, H);
    glBindFramebuffer(GL_FRAMEBUFFER, fb[k]);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex[k], 0);
  }
  CHECK(mb_host_shader_create(LAYER, NULL, "vec4 invar_frag(vec2 uv) { return vec4(uv, 0.5, 1.0); }", NULL));

  const struct {
    const char *name;
    int (*write)(void);
  } writes[] = {{"upload", write_upload},
                {"layer_render", write_render},
                {"shader_run", write_shader},
                {"mesh_draw_batch", write_mesh},
                {"destroy", write_destroy}};
  static uint8_t before[W * H * 4], part[W * H * 4], cold[W * H * 4];
  for (size_t c = 0; c < sizeof writes / sizeof *writes; c++)
    for (int shows = 0; shows < 2; shows++) {
      const int was = failed;
      CHECK(upload(200, 0));
      mb_render_use(shows);
      draw(fb[shows], 0, 1, before);
      // (drawn in part over its canvas, as it was kept)
      draw(fb[shows], 0, 0, part);
      CHECK(!memcmp(part, before, sizeof part));
      mb_render_use(!shows);
      draw(fb[!shows], 0, 1, part);
      CHECK(writes[c].write());
      mb_render_use(shows);
      draw(fb[shows], 1, 0, part);
      draw(fb[shows], 1, 1, cold);
      CHECK(!memcmp(part, cold, sizeof part));
      // (what was written shows, within the layer's place)
      const size_t mid = (size_t)((H - 1 - 25) * W + 40) * 4;
      CHECK(memcmp(before + mid, cold + mid, 4));
      CHECK(glGetError() == GL_NO_ERROR);
      if (failed && !was) fprintf(stderr, "linux_windows_layer_test: %s, shown in window %d\n", writes[c].name, shows);
    }
  mb_host_layer_destroy(LAYER);
  mb_host_shader_destroy(LAYER);
  mb_render_use(0);
  if (failed) return 1;
  printf("linux_windows_layer_test: OK\n");
  return 0;
}
