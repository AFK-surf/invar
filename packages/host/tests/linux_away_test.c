// No window of the run on the screen (linux_app.c's away_frame): what comes from outside has its frame built at once,
// nothing of it drawn, as win_app.c's outside_asked and the Mac's away_frame have it:
//   - a worker's wake (mb_host_wake_now, from another thread; a burst of them one frame), a native view's page's word
//     (mb_app_outside_frame; a dozen in one turn of the main loop one frame), a message posted whose telling asks a
//     frame (mb_post, ui's messages_between);
//   - the frame says it is put on no screen (hostapi::frame_unpresented, mb_host_windows' 11), and what it hands the
//     host (mb_host_present) draws nothing: no GL draw or clear call is made while it is built;
//   - what the app asks of itself (mb_host_request_frame: a motion; mb_host_wake_after: a timer, met with nothing built,
//     its frame kept for the window's frame clock) and a telling that asks nothing build no frame;
//   - a first window kept hidden from the start, no frame of it drawn yet: built too, at the size it is to have, what
//     its web pages say reaching the app before it is ever shown; one of no size builds none;
//   - a wake while such a frame turns a nested main loop builds no frame inside it, and that frame stays unpresented;
//   - a window of the run on the screen again: every window's frame asked at once (what was built out of sight owes
//     its paint); and then the frame is its frame clock's, none built here.
// The first window realized and never mapped (a window minimized or put away has no frame clock either), its canvas
// made as a run makes it (mb_linux_test_canvas). Linked against the Linux host objects (scripts/check-linux-host.sh),
// run under X (Xvfb) with Mesa's llvmpipe.
#define _POSIX_C_SOURCE 200809L
#include <epoxy/gl.h>
#include <gtk/gtk.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "moonbit.h"
#include "linux.h"
#include "post_api.h"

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

extern mb_callbacks mb_cb;
extern int32_t mb_host_set_outside(mb_outside_fn f);
extern int32_t mb_host_windows(int32_t op, int32_t wid, moonbit_string_t what);
extern void mb_host_present(float *buf, int32_t count, double r, double g, double b);
extern void mb_host_request_frame(void);
extern void mb_host_wake_now(void);
extern void mb_host_wake_after(double ms);
extern void mb_linux_test_wake_due(void);
extern void mb_linux_test_start_hidden(int hidden, int w, int h);
extern int32_t mb_linux_test_owed(int32_t wid);
extern void mb_linux_test_drop_owed(int32_t wid);
extern void mb_linux_test_bind_window_slot(int32_t wid, GtkWidget *win);
extern GtkWidget *mb_linux_test_canvas(int32_t wid, double w, double h);
extern int32_t mb_host_post_take(void);
extern moonbit_string_t mb_host_post_next(void);

static int g_failed = 0;
#define CHECK(cond)                                                   \
  do {                                                                \
    if (!(cond)) {                                                    \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
      g_failed = 1;                                                   \
    }                                                                 \
  } while (0)

// (every GL call that draws or clears, counted: none is made while a frame no window shows is built)
static int gl_draws;
static PFNGLDRAWARRAYSPROC real_draw_arrays;
static PFNGLDRAWARRAYSINSTANCEDPROC real_draw_arrays_instanced;
static PFNGLDRAWELEMENTSPROC real_draw_elements;
static PFNGLCLEARPROC real_clear;
static void GLAPIENTRY count_draw_arrays(GLenum m, GLint f, GLsizei n) {
  gl_draws++;
  real_draw_arrays(m, f, n);
}
static void GLAPIENTRY count_draw_arrays_instanced(GLenum m, GLint f, GLsizei n, GLsizei k) {
  gl_draws++;
  real_draw_arrays_instanced(m, f, n, k);
}
static void GLAPIENTRY count_draw_elements(GLenum m, GLsizei n, GLenum t, const void *at) {
  gl_draws++;
  real_draw_elements(m, n, t, at);
}
static void GLAPIENTRY count_clear(GLbitfield b) {
  gl_draws++;
  real_clear(b);
}

static int frames, unpresented, ask_own, ask_timer;
// (a frame that turns a nested main loop, as a system dialog it opens does, a wake coming meanwhile)
static int nest, depth, depth_most, unseen_after_nest = -1;
static void pump(int ms);
static double frame_w, frame_h;
static void frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid;
  (void)scale, (void)t;
  frames++;
  if (++depth > depth_most) depth_most = depth;
  if (nest) {
    nest = 0;
    mb_host_wake_now();
    pump(100);
    unseen_after_nest = mb_host_windows(11, 0, NULL);
  }
  frame_w = w, frame_h = h;
  if (mb_host_windows(11, 0, NULL)) unpresented++;
  // (what the frame drew handed to the host, as an app that does not read op 11 would: nothing of it drawn)
  float inst[60] = {0};
  mb_host_present(inst, 1, 0, 0, 0);
  // (a motion under way: it asks for the next frame itself)
  if (ask_own) mb_host_request_frame();
  // (a timer of its own: the next step of a cycle, a toast's end)
  if (ask_timer) mb_host_wake_after(30);
  depth--;
}

static int told_asks, told;
static void outside(int32_t kind, int32_t id, int32_t state) {
  (void)id, (void)state;
  if (kind == MB_OUTSIDE_POSTED) {
    told++;
    // (what was posted taken, as ui's messages_between takes it: the next post wakes the app again)
    for (int32_t n = mb_host_post_take(); n > 0; n--) (void)mb_host_post_next();
    if (told_asks) mb_host_request_frame();
  }
}

static void pump(int ms) {
  gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;
  while (g_get_monotonic_time() < until) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    g_usleep(2000);
  }
}

static void *wake_burst(void *data) {
  int n = (int)(intptr_t)data;
  for (int i = 0; i < n; i++) mb_host_wake_now();
  return NULL;
}
static void wake_from_thread(int n) {
  pthread_t t;
  pthread_create(&t, NULL, wake_burst, (void *)(intptr_t)n);
  pthread_join(t, NULL);
}

#include <epoxy/egl.h>
#include "gpu3d_exec.h"
extern int mb_render_init_offscreen(double w, double h, double scale);
extern int32_t mb_host_layer_upload_rgba(int32_t id, int32_t pw, int32_t ph, const uint8_t *rgba, int32_t len);
extern int32_t mb_host_shader_create(int32_t id, const char *msl, const char *glsl, const char *hlsl);
int32_t mb_host_gpu3d_set_api(const void *api_ptr);
int32_t mb_host_gpu3d_caps(void);
int32_t mb_host_gpu3d_buffer_create(int32_t id, int32_t usage, const uint8_t *data, int64_t len);
int32_t mb_host_gpu3d_pipeline_create(int32_t id, const uint8_t *desc, int64_t len);
int32_t mb_host_gpu3d_pass_run(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t target_flags,
                               const uint8_t *pass_bytes, int64_t pass_len);
#include "gles_gpu3d_wire.h"

static EGLContext canvas3;
static GMainLoop *loop3;
static int phase3;

static void read3(void) {
  uint8_t pixels[BYTES3];
  REQUIRE3(mb_host_layer_read_rgba(1, pixels, sizeof pixels) == sizeof pixels);
  REQUIRE3(eglGetCurrentContext() == canvas3);
  REQUIRE3(pixels[(8*SIDE3+16)*4] > 250 && pixels[(24*SIDE3+16)*4+2] > 250);
}

// Switch behind GDK's back, as a foreign EGL client can do between frames.
static gboolean between3(gpointer data) {
  gtk_gl_area_make_current(GTK_GL_AREA(data));
  EGLDisplay d = eglGetCurrentDisplay();
  const EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  EGLContext other = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
  REQUIRE3(other && eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, other));
  REQUIRE3(mb_host_gpu3d_set_api(pion_gpu_host_api_v1()));
  REQUIRE3(mb_host_gpu3d_caps() && eglGetCurrentContext() == canvas3);
  triangle3();
  REQUIRE3(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, other));
  pipe3(BANDS3);
  REQUIRE3(eglGetCurrentContext() == canvas3);
  REQUIRE3(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, other));
  pass3(1, BANDS3, 0);
  REQUIRE3(eglGetCurrentContext() == canvas3);
  REQUIRE3(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, other));
  read3();
  eglDestroyContext(d, other);
  phase3 = 2;
  mb_host_request_frame();
  return G_SOURCE_REMOVE;
}

static GtkWidget *area3;
static void frame3(int32_t wid, double w, double h, double scale, double t) {
  if (!phase3) {
    phase3 = 1;
    g_timeout_add(10, between3, area3);
  } else if (phase3 == 2) {
    REQUIRE3(eglGetCurrentContext() == canvas3);
    pass3(1, BANDS3, 0);
    read3();
    phase3 = 3;
    g_main_loop_quit(loop3);
  }
  float inst[60] = {0};
  mb_host_present(inst, 1, 0, 0, 0);
}

static gboolean timeout3(gpointer data) {
  fprintf(stderr, "GTK GLES3 timed out in phase %d\n", phase3);
  exit(1);
}

static int gtk_gpu3d(GtkWidget *win, GtkWidget *area) {
  canvas3 = eglGetCurrentContext();
  if (!canvas3) {
    puts("gtk_gpu3d: SKIP (GLX)");
    return 0;
  }
  printf("gtk_gpu3d: %s\n", G_OBJECT_TYPE_NAME(gtk_native_get_renderer(GTK_NATIVE(win))));
  area3 = area;
  mb_render_setup();
  mb_cb.frame = frame3;
  loop3 = g_main_loop_new(NULL, FALSE);
  gtk_window_present(GTK_WINDOW(win));
  g_timeout_add_seconds(8, timeout3, NULL);
  g_main_loop_run(loop3);
  puts("gtk_gpu3d: first use between frames and next canvas frame passed");
  return 0;
}

static int offscreen_gpu3d(void) {
  REQUIRE3(mb_render_init_offscreen(64.0, 64.0, 1.0));
  EGLDisplay d = eglGetCurrentDisplay();
  EGLContext off = eglGetCurrentContext();
  REQUIRE3(d != EGL_NO_DISPLAY && off != EGL_NO_CONTEXT);
  REQUIRE3(mb_host_gpu3d_set_api(pion_gpu_host_api_v1()));
  static const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
  EGLContext other = eglCreateContext(d, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
  if (other == EGL_NO_CONTEXT) {
    static const EGLint want[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
    EGLConfig cfg = NULL;
    EGLint n = 0;
    eglChooseConfig(d, want, &cfg, 1, &n);
    other = eglCreateContext(d, n > 0 ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
  }
  REQUIRE3(other != EGL_NO_CONTEXT && other != off);
  REQUIRE3(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, other));
  // First 3D/layer/shader calls while a foreign context is current must fail instead of adopting it.
  uint8_t px[16] = {0};
  REQUIRE3(mb_host_gpu3d_caps() == 0);
  REQUIRE3(mb_host_gpu3d_buffer_create(1, 0, px, sizeof px) == 0);
  REQUIRE3(mb_host_layer_upload_rgba(1, 2, 2, px, sizeof px) == 0);
  REQUIRE3(mb_host_shader_create(1, "", "vec4 invar_frag(vec2 uv){return vec4(1.0);}", "") == 0);
  REQUIRE3(eglGetCurrentContext() == other);
  // Once off_ctx is current again, 3D initializes on off_ctx and stays rejected on other.
  REQUIRE3(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, off));
  REQUIRE3(mb_host_gpu3d_caps() != 0);
  triangle3();
  pipe3(BANDS3);
  pass3(1, BANDS3, 0);
  REQUIRE3(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, other));
  REQUIRE3(mb_host_gpu3d_caps() == 0);
  REQUIRE3(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, off));
  REQUIRE3(mb_host_gpu3d_set_api(NULL));
  eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroyContext(d, other);
  puts("offscreen_gpu3d: foreign context rejected before first 3D init");
  return 0;
}

int main(void) {
  if (getenv("INVAR_OFFSCREEN_GPU3D")) return offscreen_gpu3d();
  if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) {
    fprintf(stderr, "linux_away_test: SKIP (no display)\n");
    return 0;
  }
  gtk_init();
  GtkWidget *win = gtk_window_new();
  gtk_window_set_default_size(GTK_WINDOW(win), 320, 240);
  mb_linux_test_bind_window_slot(0, win);
  GtkWidget *area = mb_linux_test_canvas(0, 320, 240);
  gtk_window_set_child(GTK_WINDOW(win), area);
  // (realized, its GL context made, never mapped: on no screen, its frame clock still)
  gtk_widget_realize(win);
  gtk_widget_realize(area);
  CHECK(gtk_widget_get_realized(area));
  CHECK(!gtk_widget_get_mapped(win));
  gtk_gl_area_make_current(GTK_GL_AREA(area));
  if (gtk_gl_area_get_error(GTK_GL_AREA(area))) {
    fprintf(stderr, "linux_away_test: no GL context: %s\n", gtk_gl_area_get_error(GTK_GL_AREA(area))->message);
    return 1;
  }
  if (getenv("INVAR_GTK_GPU3D")) return gtk_gpu3d(win, area);
  // (each called once first, drawing nothing, so that libepoxy has put the driver's own in its pointer: one it has not
  // resolved yet resolves through that pointer, which would be the counter's)
  glClear(0);
  glDrawArrays(GL_TRIANGLES, 0, 0);
  glDrawArraysInstanced(GL_TRIANGLES, 0, 0, 0);
  glDrawElements(GL_TRIANGLES, 0, GL_UNSIGNED_INT, NULL);
  real_draw_arrays = epoxy_glDrawArrays, epoxy_glDrawArrays = count_draw_arrays;
  real_draw_arrays_instanced = epoxy_glDrawArraysInstanced, epoxy_glDrawArraysInstanced = count_draw_arrays_instanced;
  real_draw_elements = epoxy_glDrawElements, epoxy_glDrawElements = count_draw_elements;
  real_clear = epoxy_glClear, epoxy_glClear = count_clear;
  mb_cb.frame = frame;
  mb_host_set_outside(outside);
  pump(50);
  frames = unpresented = gl_draws = 0;

  // 0. kept hidden from the start, none drawn: with no size yet, nothing; with one, a page's word built for at it, once
  mb_linux_test_start_hidden(1, 0, 0);
  mb_app_outside_frame();
  pump(100);
  CHECK(frames == 0);
  mb_linux_test_start_hidden(1, 320, 240);
  pump(100);
  CHECK(frames == 0);
  mb_app_outside_frame();
  pump(100);
  CHECK(frames == 1);
  CHECK(unpresented == 1);
  CHECK(frame_w == 320 && frame_h == 240);
  CHECK(gl_draws == 0);
  mb_linux_test_start_hidden(0, 320, 240);
  frames = unpresented = gl_draws = 0;

  // 1. a worker's wake from its own thread: one frame, at the window's last size, put on no screen, nothing drawn
  wake_from_thread(1);
  pump(100);
  CHECK(frames == 1);
  CHECK(unpresented == 1);
  CHECK(frame_w == 320 && frame_h == 240);
  CHECK(gl_draws == 0);
  CHECK(mb_host_windows(11, 0, NULL) == 0);  // (said of that frame alone)
  // 2. a burst of wakes before the main loop takes them: one frame
  wake_from_thread(25);
  pump(100);
  CHECK(frames == 2);
  // 3. a page's words, a dozen in one turn of the main loop: one frame
  for (int i = 0; i < 12; i++) mb_app_outside_frame();
  pump(100);
  CHECK(frames == 3);
  // 4. a message posted, its telling asking a frame: one; one asking none: none
  told_asks = 1;
  mb_post("probe", "{}", 2, NULL, 0);
  pump(100);
  CHECK(told == 1);
  CHECK(frames == 4);
  told_asks = 0;
  mb_post("probe", "{}", 2, NULL, 0);
  pump(100);
  CHECK(told == 2);
  CHECK(frames == 4);
  // 4b. a timer the app asks for in a frame built out of sight: its time come and met as the run's loop meets it, nothing
  // built; the frame it asks for kept for the window's frame clock (asked, its tick asked), drawn as the window is shown
  ask_timer = 1;
  mb_host_wake_now();
  pump(100);
  ask_timer = 0;
  CHECK(frames == 5);
  CHECK((mb_linux_test_owed(0) & 1) == 0);
  g_usleep(60 * 1000);
  mb_linux_test_wake_due();
  pump(150);
  CHECK(frames == 5);
  CHECK(mb_linux_test_owed(0) == 3);
  // 5. what the app asks of itself: nothing built
  mb_host_request_frame();
  pump(100);
  CHECK(frames == 5);
  // 6. a motion under way as an outside frame is built: that frame alone, the next waits for the window
  ask_own = 1;
  mb_host_wake_now();
  pump(200);
  CHECK(frames == 6);
  ask_own = 0;
  CHECK(unpresented == 6);
  // 6b. a wake while a frame built out of sight turns a nested main loop: no frame built inside it, the frame still
  // put on no screen after it, the wake's frame built once it is done
  depth_most = 0;
  nest = 1;
  mb_host_wake_now();
  pump(400);
  CHECK(depth_most == 1);
  CHECK(unseen_after_nest == 1);
  CHECK(frames == 8);
  CHECK(unpresented == 8);
  CHECK(gl_draws == 0);
  // (the driver's own back: GTK draws the window shown below with them)
  epoxy_glDrawArrays = real_draw_arrays;
  epoxy_glDrawArraysInstanced = real_draw_arrays_instanced;
  epoxy_glDrawElements = real_draw_elements;
  epoxy_glClear = real_clear;
  // 7. a window of the run on the screen: the frame is its frame clock's, none built here
  // (and frames having been built out of sight, a window shown again asks every window's frame at once: the first's
  // draws what they owe, whatever said it is shown)
  mb_linux_test_drop_owed(0);
  CHECK((mb_linux_test_owed(0) & 1) == 0);
  GtkWidget *beside = gtk_window_new();
  gtk_window_set_default_size(GTK_WINDOW(beside), 120, 80);
  mb_linux_test_bind_window_slot(1, beside);
  gtk_window_present(GTK_WINDOW(beside));
  for (int i = 0; i < 200 && !gtk_widget_get_mapped(beside); i++) pump(10);
  CHECK(gtk_widget_get_mapped(beside));
  CHECK((mb_linux_test_owed(0) & 1) == 1);
  mb_host_wake_now();
  mb_app_outside_frame();
  pump(100);
  CHECK(frames == 8);

  if (g_failed) return 1;
  printf("linux_away_test: ok\n");
  return 0;
}
