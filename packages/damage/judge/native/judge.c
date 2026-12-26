// The GLES renderer the Linux and Android hosts draw with (gles_render.h), on a canvas of its own without a window; what
// it drew read back and compared. Elsewhere than on Linux judge_open says there is none.
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
static int32_t none(void) { return fputs("damage_judge: skipped, no GLES 3 without a window here\n", stderr), 0; }
static int eq_ci(const char *a, const char *b) {
  while (*a && *b) {
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    a++;
    b++;
  }
  return *a == '\0' && *b == '\0';
}
static int32_t parse_require_gles(const char *v) {
  if (eq_ci(v, "1") || eq_ci(v, "true") || eq_ci(v, "yes") || eq_ci(v, "on")) return 1;
  if (eq_ci(v, "0") || eq_ci(v, "false") || eq_ci(v, "no") || eq_ci(v, "off")) return 0;
  char *end = NULL;
  long n = strtol(v, &end, 10);
  if (end != v && *end == '\0') return n != 0 ? 1 : 0;
  fprintf(stderr, "damage_judge: unrecognized INVAR_JUDGE_REQUIRE_GLES='%s', enforcing GLES\n", v);
  return 1;
}
int32_t judge_env(int32_t which, int32_t other) {
  if (which == 2) {
    const char *v = getenv("INVAR_JUDGE_REQUIRE_GLES");
    if (v && *v) return parse_require_gles(v) ? 1 : 0;
    const char *drv = getenv("GALLIUM_DRIVER");
    if (drv && strcmp(drv, "llvmpipe") == 0) return 2;
    return other;
  }
  const char *v = getenv(which ? "INVAR_JUDGE_COUNT" : "INVAR_JUDGE_FROM");
  return v && *v ? (int32_t)atoi(v) : other;
}
void judge_ok_note(int32_t nseeds, int32_t frames, int32_t by) {
  fprintf(stderr, "damage_judge: ok (%d seeds, %d frames compared, max diff <= %d/255)\n",
          (int)nseeds, (int)frames, (int)by);
  fflush(stderr);
}
void judge_fail_note(int32_t seed, int32_t frame, int32_t by) {
  fprintf(stderr, "damage_judge: FAIL seed %d frame %d (max diff %d/255); minimizing...\n",
          (int)seed, (int)frame, (int)by);
  fflush(stderr);
}
#ifndef __linux__
int32_t judge_open(double w, double h, double scale) { return none(); }
void judge_forget(void) {}
void judge_shift(double x, double y, double w, double h, int32_t dx, int32_t dy) {}
void judge_dirty(double x, double y, double w, double h) {}
int32_t judge_present(const float *a, int32_t n, int32_t slot) { return 0; }
int32_t judge_differ(int32_t a, int32_t b, int32_t by, int32_t *at) { return 0; }
#else
#include <epoxy/gl.h>
#include <epoxy/egl.h>
#include <math.h>
#include <string.h>
#include <time.h>
#include <zlib.h>
#include "moonbit.h"
#include "corner_sl.h"
#define LOG(...) (fprintf(stderr, "damage_judge: " __VA_ARGS__), fputc('\n', stderr))
#define MB_STREAM_TEX 4194304
#define MB_VIEW_TEX 8388608
#define MB_LAYER_TEX 12582912
static GLuint image_tex(int id) { return 0; }
static void view_parts_in(int tid, int32_t start, int32_t end) {}
#include "gles_render.h"

#define KEPT 32
static uint32_t *kept[KEPT];
static GLuint tex, fb;

static int setup(void) {
  static int made;
  if (made) return made > 0;
  made = -1;
  // (asked first: epoxy ends the program on a call no driver here has)
  const char *has = eglQueryString(EGL_NO_DISPLAY, EGL_EXTENSIONS);
  if (!has || !strstr(has, "EGL_EXT_platform_base") || !strstr(has, "EGL_MESA_platform_surfaceless")) return 0;
  EGLDisplay dpy = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
  if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) return 0;
  eglBindAPI(EGL_OPENGL_ES_API);
  static const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_NONE};
  EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
  if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) return 0;
  gl_setup();
  // (the words' atlas: noise)
  uint8_t *a = malloc(512 * 512);
  uint32_t s = 1;
  for (int i = 0; i < 512 * 512; i++) a[i] = (uint8_t)((s = s * 1664525u + 1013904223u) >> 24);
  gl_atlas_sub(0, 0, 0, 512, 512, a);
  free(a);
  gl_set_fixed_dt(1.0 / 120.0);
  return made = 1;
}

// A canvas of `w` x `h` points at `scale`: how many pixels wide, 0 where there is no GLES 3 here, or -1 on FBO/allocation failure.
int32_t judge_open(double w, double h, double scale) {
  if (!setup()) return none();
  int pw = (int)floor(w * scale + 0.5), ph = (int)floor(h * scale + 0.5);
  if (fb) glDeleteFramebuffers(1, &fb), glDeleteTextures(1, &tex);
  glGenTextures(1, &tex);
  glBindTexture(GL_TEXTURE_2D, tex);
  glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, pw, ph);
  glGenFramebuffers(1, &fb);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
  if (status != GL_FRAMEBUFFER_COMPLETE) {
    LOG("offscreen framebuffer incomplete: 0x%x", (unsigned)status);
    glDeleteFramebuffers(1, &fb);
    glDeleteTextures(1, &tex);
    fb = 0;
    tex = 0;
    return -1;
  }
  for (int i = 0; i < KEPT; i++) {
    free(kept[i]);
    kept[i] = calloc((size_t)pw * ph, 4);
    if (!kept[i]) {
      LOG("failed to allocate readback buffer %d (%dx%d)", i, pw, ph);
      return -1;
    }
  }
  fb_w = pw;
  fb_h = vhp = ph;
  cur_w = w;
  cur_h = h;
  cur_scale = scale;
  vy0 = 0;
  offscreen = 1;
  target_fb = fb;
  gl_bind_fb(GL_FRAMEBUFFER, fb);
  return pw;
}
// As a host that has drawn nothing: the next frame is drawn whole.
void judge_forget(void) {
  canvas_invalidate();
  shift_has = 0;
  dirty_told = dirty_whole = dirty_n = 0;
  glass_forget();
  gl_adaptive_reset();
  pictures_missing = encode_missing = 0;
}
void judge_shift(double x, double y, double w, double h, int32_t dx, int32_t dy) { gl_shift_set(x, y, w, h, dx, dy); }
void judge_dirty(double x, double y, double w, double h) { gl_dirty_add(x, y, w, h); }
// `n` instances drawn, and what the canvas then has put in `slot`. 1 where the renderer drew in parts on the picture
// kept, 0 where whole; negative where the drawing or the readback left a GL error, or it could not draw all of the frame.
int32_t judge_present(const float *a, int32_t n, int32_t slot) {
  int in_parts = canvas_ok && dirty_told && !dirty_whole;
  gl_present(a, n, 0.93, 0.95, 0.97);
  gl_bind_fb(GL_FRAMEBUFFER, fb);
  glPixelStorei(GL_PACK_ALIGNMENT, 4);
  // (a healthy frame leaves none of these; after one with something missing the renderer draws whole, parts or not)
  int lost = mb_render_take_gpu_error();
  GLenum err = glGetError();
  if (err != GL_NO_ERROR || lost || pictures_missing) {
    LOG("drawing slot %d: GL error 0x%x, gpu error %d, something missing %d", (int)slot, (unsigned)err, lost, pictures_missing);
    return err != GL_NO_ERROR ? -(int32_t)err : -1;
  }
  glReadPixels(0, 0, fb_w, fb_h, GL_RGBA, GL_UNSIGNED_BYTE, kept[slot]);
  err = glGetError();
  if (err != GL_NO_ERROR) {
    LOG("glReadPixels failed for slot %d: 0x%x", (int)slot, (unsigned)err);
    return -(int32_t)err;
  }
  return in_parts;
}
// How many pixels of two slots are more than `by` apart in a channel; the most any is, and the box of them, in `at`.
int32_t judge_differ(int32_t a, int32_t b, int32_t by, int32_t *at) {
  int32_t n = 0;
  at[0] = 0, at[1] = at[2] = 1 << 30, at[3] = at[4] = -1;
  for (int i = 0; i < fb_w * fb_h; i++) {
    uint32_t p = kept[a][i], q = kept[b][i];
    if (p == q) continue;
    int most = 0;
    for (int c = 0; c < 32; c += 8) {
      int d = abs((int)((p >> c) & 255) - (int)((q >> c) & 255));
      if (d > most) most = d;
    }
    if (most <= by) continue;
    int x = i % fb_w, y = fb_h - 1 - i / fb_w;
    if (most > at[0]) at[0] = most;
    if (x < at[1]) at[1] = x;
    if (y < at[2]) at[2] = y;
    if (x > at[3]) at[3] = x;
    if (y > at[4]) at[4] = y;
    n++;
  }
  return n;
}
#endif
