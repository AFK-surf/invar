// The HarmonyOS host's app: the ArkTS shell's XComponent (ohos/) gives the surface, the touches and the keys on the
// system's main thread; the app, its frames and its GL are all on one thread of its own (app_main), which that thread
// only hands events to. A frame is drawn as the display's next refresh is told, only while one is
// wanted. What this host does not have yet is in ohos_absent.c.
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <ace/xcomponent/native_interface_xcomponent.h>
#include <arkui/ui_input_event.h>
#include <database/pasteboard/oh_pasteboard.h>
#include <database/udmf/udmf.h>
#include <database/udmf/uds.h>
#include <inputmethod/inputmethod_controller_capi.h>
#include <math.h>
#include <napi/native_api.h>
#include <native_vsync/native_vsync.h>
#include "ohos_refresh.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include "linux.h"
#include "ohos.h"
#include "ohos_hardware.h"
#include "app_calls.h"
#include "invar_env.h"
#include "locale_parse.h"
#include "post.h"
#include "term.h"
#include "ohos_system.h"

// the app's own entry (pionc --entry-symbol invar_main): its main, on the app's thread, over only as the app ends
extern int invar_main(int argc, char **argv) __attribute__((weak));

mb_callbacks mb_cb;
static mb_outside_fn outside_cb;
static mb_back_fn back_cb;
static void (*state_cb)(int32_t);

double mb_now_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

// ---- strings and files (ohos.h) ----

uint8_t *mb_ohos_read_file(const char *path, size_t *len) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  uint8_t *d = NULL;
  long n = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
  if (n >= 0 && fseek(f, 0, SEEK_SET) == 0 && (d = malloc((size_t)n + 1)) != NULL) {
    *len = fread(d, 1, (size_t)n, f);
    if (*len != (size_t)n) {
      free(d);
      d = NULL;
    }
  }
  fclose(f);
  return d;
}

// ---- what the app's thread waits for ----

enum { EV_TOUCH, EV_MOUSE, EV_WHEEL, EV_STATE, EV_BACK, EV_KEY, EV_TEXT, EV_PASTE, EV_PREVIEW, EV_DELETE,
       EV_KEY_UP, EV_BRIDGE, EV_CLIP_READ, EV_CLIP_WRITTEN, EV_TOUCH_CANCEL_ALL };

typedef struct {
  int type;
  // touch: kind, finger | mouse: kind, button | wheel: phase, modifiers | key: code, modifiers, 1 where it
  // is let go of at once (a key up is an event of its own) | text: kind, a, b |
  // preview: the words it takes the place of, from a to b | delete: characters before the caret, after it | state: which
  int a, b, c;
  int tied, session;  // meant for the field of this session alone (mb_host_ime_field_session): dropped in another
  double x, y, t, dx, dy;
  uint16_t *s;  // a text's, malloc'd
  uint64_t token;  // a native call generation
  char *words;  // a paste's, malloc'd UTF-8
  int32_t len;
  MBStylusSample pen;
} event;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cond;      // for the app's thread (CLOCK_MONOTONIC)
static pthread_cond_t gone_cond; // for the main thread: the surface let go of
static event *events;
static int n_events, events_cap;
static int want_frame;     // a frame is wanted (any thread)
static int posted;         // a message is posted that the app was not told of
static int display_rate, shown = 1;
static uintptr_t vsync_tag;
static int vsync_asked;    // a refresh asked for and not told yet
static int64_t vsync_ns;   // the refresh told, its frame not begun: 0 none
static pthread_cond_t answer_cond = PTHREAD_COND_INITIALIZER;  // for who asks what the field holds (ime_settled)
static unsigned n_asked, n_answered;   // how often it was asked, and how much of that the app's thread has answered
static pthread_t app_thread;           // the one mb_host_run is on, once
static int app_runs;
static void *surface;      // the OHNativeWindow to draw in now (NULL: none), and
static int surface_gen;    // counted up as it comes, goes or changes its size
static int surface_held;   // the app's thread has an EGL surface on one
static int surface_w, surface_h;
static double density = 1.0;
static int app_started;
static OhosTilt tilt;
static int has_tilt, phone;
static double window_radius;

static void events_push(const event *e, int n) {
  pthread_mutex_lock(&mu);
  if (n_events + n > events_cap) {
    int cap = events_cap ? events_cap * 2 : 64;
    while (cap < n_events + n) cap *= 2;
    event *grown = realloc(events, (size_t)cap * sizeof *events);
    if (!grown) {
      pthread_mutex_unlock(&mu);
      for (int i = 0; i < n; i++) free(e[i].s), free(e[i].words);
      return;
    }
    events = grown, events_cap = cap;
  }
  memcpy(events + n_events, e, (size_t)n * sizeof *e);
  n_events += n;
  pthread_cond_signal(&cond);
  pthread_mutex_unlock(&mu);
}

void mb_ohos_clip_read(int id) {
  event e = {.type = EV_CLIP_READ, .a = id};
  events_push(&e, 1);
}

void mb_ohos_clip_written(int request, int ok) {
  event e = {.type = EV_CLIP_WRITTEN, .a = request, .b = ok};
  events_push(&e, 1);
}

static void bridge_event(int kind, int id, int state, uint64_t token) {
  event e = {.type = EV_BRIDGE, .a = kind, .b = id, .c = state, .token = token};
  events_push(&e, 1);
}

static int on_app_thread(void) {
  pthread_mutex_lock(&mu);
  int on = app_runs && pthread_equal(pthread_self(), app_thread);
  pthread_mutex_unlock(&mu);
  return on;
}

#include "ohos_bridge.h"

static void text_event(event e, const uint16_t *s, size_t len) {
  if (len) {
    e.s = malloc(len * sizeof *e.s);
    if (!e.s) return;
    memcpy(e.s, s, len * sizeof *e.s);
    e.len = (int32_t)len;
  }
  events_push(&e, 1);
}

static void text_push(int kind, const uint16_t *s, size_t len, int a, int b) {
  text_event((event){.type = EV_TEXT, .a = kind, .b = a, .c = b}, s, len);
}

static void key_push(int type, int code, int mods) {
  event e = {.type = type, .a = code, .b = mods};
  events_push(&e, 1);
}

static int ime_session;  // the field the app has focused, by its number (0: none), written by the app's thread
static int session_now(void) { return __atomic_load_n(&ime_session, __ATOMIC_RELAXED); }

void mb_app_wake(void) {
  pthread_mutex_lock(&mu);
  want_frame = 1;
  pthread_cond_signal(&cond);
  pthread_mutex_unlock(&mu);
}

void mb_app_outside_frame(void) { mb_app_wake(); }
void mb_host_request_frame(void) { mb_app_wake(); }
void mb_host_wake_now(void) { mb_app_wake(); }

static void mb_post_wake(void) {
  pthread_mutex_lock(&mu);
  posted = 1;
  pthread_cond_signal(&cond);
  pthread_mutex_unlock(&mu);
}

// (the app's thread) the soonest moment a frame was asked for; each frame asks again for what it still waits on
static double wake_at = INFINITY;
static double frame_began = -1.0;

void mb_host_wake_after(double ms) {
  if (!isfinite(ms)) return;
  double at = mb_now_ms() + (ms > 0.0 ? ms : 0.0);
  if (at < wake_at) wake_at = at;
}

static char *files_dir, *cache_dir, *languages, *version_name;  // (the shell's: js_start)

// ---- the window: EGL on the XComponent's surface, on the app's thread alone ----

static EGLDisplay dpy = EGL_NO_DISPLAY;
static EGLConfig config;
static EGLContext ctx = EGL_NO_CONTEXT;
static EGLSurface win_surf = EGL_NO_SURFACE, idle_surf = EGL_NO_SURFACE;
static mb_text_refusals refusals;
static int presented;  // the frame being built has been drawn
static int gl_made;    // the renderer has made what it draws with in this context
static int gl_ever, ctx_again, ctx_remade;  // (one was made before; a new one asked for, and made: mb_host_drive)

static int egl_context(void) {
  if (dpy == EGL_NO_DISPLAY) {
    dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
      dpy = EGL_NO_DISPLAY;
      LOG("no EGL display (0x%{public}x)", eglGetError());
      return 0;
    }
    static const EGLint want[] = {EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                  EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
                                  EGL_ALPHA_SIZE, 8, EGL_NONE};
    EGLint n = 0;
    if (!eglChooseConfig(dpy, want, &config, 1, &n) || n < 1) {
      LOG("no EGL config for a window (0x%{public}x)", eglGetError());
      dpy = EGL_NO_DISPLAY;  // (asked again at the next try)
      return 0;
    }
  }
  if (ctx != EGL_NO_CONTEXT) return 1;
  static const EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, attrs);
  if (ctx == EGL_NO_CONTEXT) {
    LOG("no OpenGL ES 3 context (0x%{public}x)", eglGetError());
    return 0;
  }
  // (what the context is current on while there is no window: its textures stay, and more are made)
  if (idle_surf == EGL_NO_SURFACE) {
    static const EGLint one[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    idle_surf = eglCreatePbufferSurface(dpy, config, one);
  }
  return 1;
}

int mb_app_gl_current(void) {
  if (ctx == EGL_NO_CONTEXT) return 0;
  EGLSurface s = win_surf != EGL_NO_SURFACE ? win_surf : idle_surf;
  if (eglGetCurrentContext() == ctx && eglGetCurrentSurface(EGL_DRAW) == s) return 1;
  return eglMakeCurrent(dpy, s, s, ctx) ? 1 : 0;
}

static void context_drop(void);

// This thread's hold on whatever is current, given up: what is current outlives its destruction. EGL's last word where
// it will not move off it otherwise.
static void unbind(void) {
  if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) eglReleaseThread();
}

static void window_drop(void) {
  if (win_surf == EGL_NO_SURFACE) return;
  if (!eglMakeCurrent(dpy, idle_surf, idle_surf, idle_surf == EGL_NO_SURFACE ? EGL_NO_CONTEXT : ctx)) {
    if (eglGetError() == EGL_CONTEXT_LOST) {
      context_drop();
      return;
    }
    unbind();
  }
  eglDestroySurface(dpy, win_surf);
  win_surf = EGL_NO_SURFACE;
}

// When the window is tried again (surface_follow; INFINITY: nothing to try), and how long the last wait for it was.
static double retry_at = INFINITY, retry_wait;

static void retry_later(void) {
  retry_wait = retry_wait > 0 ? fmin(retry_wait * 2, 4000.0) : 100.0;
  retry_at = mb_now_ms() + retry_wait;
}

// The context gone, all in it with it: made anew as the window is tried again, at once.
static void context_drop(void) {
  unbind();
  if (win_surf != EGL_NO_SURFACE) eglDestroySurface(dpy, win_surf);
  if (idle_surf != EGL_NO_SURFACE) eglDestroySurface(dpy, idle_surf);
  if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
  win_surf = idle_surf = EGL_NO_SURFACE;
  ctx = EGL_NO_CONTEXT;
  gl_made = 0;
  retry_at = 0;
}

// What the renderer draws with, made once in each context; in one after the first, the app told that all it had put in
// the last is gone (its glyphs, its pictures, its layers), before it is asked for a frame.
static void context_setup(void) {
  if (gl_made) return;
  if (!gl_ever && cache_dir) mb_render_programs_kept_in(cache_dir);
  mb_render_setup();
  gl_made = 1;
  LOG("drawing with %{public}s", (const char *)glGetString(GL_RENDERER));
  if (gl_ever) {
    if (outside_cb) outside_cb(MB_OUTSIDE_GPU_RESET, 0, 0);
    ctx_remade = 1;
  }
  gl_ever = 1;
}

// What EGL says is no good any more (`e`) let go of, to be made anew: the context, or the window's surface alone, the
// window maybe still there.
static void lost_drop(EGLint e) {
  if (e == EGL_CONTEXT_LOST) context_drop();
  if (e == EGL_BAD_SURFACE || e == EGL_BAD_NATIVE_WINDOW) window_drop();
}

// The window's surface current, with what the renderer draws with there: 0 when it cannot be now, tried again later.
static int window_current(void) {
  if (mb_app_gl_current()) {
    context_setup();
    retry_wait = 0;
    return 1;
  }
  EGLint e = eglGetError();
  LOG("the window's EGL surface is not current (0x%{public}x)", e);
  lost_drop(e);
  retry_later();
  return 0;
}

// The surface as the main thread last said it: one gone let go of (which that thread waits for), one come drawn in.
static int seen_gen, frame_pw, frame_ph;
static double frame_scale = 1.0;

static void surface_follow(void) {
  static void *drawn_in;
  if (ctx_again) ctx_again = 0, context_drop();
  pthread_mutex_lock(&mu);
  int gen = surface_gen;
  void *w = surface;
  int pw = surface_w, ph = surface_h;
  double scale = density;
  pthread_mutex_unlock(&mu);
  if (gen == seen_gen && mb_now_ms() < retry_at) return;
  seen_gen = gen, retry_at = INFINITY;
  if (win_surf != EGL_NO_SURFACE && w != drawn_in) window_drop();
  if (!w) {
    pthread_mutex_lock(&mu);
    surface_held = 0;
    pthread_cond_broadcast(&gone_cond);
    pthread_mutex_unlock(&mu);
    drawn_in = NULL;
    return;
  }
  frame_pw = pw, frame_ph = ph, frame_scale = scale;
  if (win_surf == EGL_NO_SURFACE) {
    if (!egl_context()) {
      retry_later();
      return;
    }
    // (held from here: were it to go meanwhile, the main thread waits until this thread has seen it)
    pthread_mutex_lock(&mu);
    int still = surface == w;
    if (still) surface_held = 1;
    pthread_mutex_unlock(&mu);
    if (!still) return;
    win_surf = eglCreateWindowSurface(dpy, config, (EGLNativeWindowType)w, NULL);
    if (win_surf == EGL_NO_SURFACE) {
      LOG("no EGL surface on the window (0x%{public}x)", eglGetError());
      retry_later();
      return;
    }
    drawn_in = w;
  }
  if (window_current()) mb_app_wake();
}

static void swap(void) {
  if (eglSwapBuffers(dpy, win_surf)) return;
  EGLint e = eglGetError();
  LOG("a frame was not shown (0x%{public}x)", e);
  lost_drop(e);
  if (e != EGL_CONTEXT_LOST && win_surf == EGL_NO_SURFACE) retry_later();
}

double mb_app_scale(void) { return frame_scale; }

static int64_t solid_until;  // (gles_render.h: glass drawn solid for a while after the GPU ran out of memory)
static int64_t mono_ns(void) { return (int64_t)(mb_now_ms() * 1e6); }

static void gpu_errors(void) {
  int flags = mb_render_take_gpu_error();
  if (!flags) return;
  LOG("the GPU said it failed (%{public}d)", flags);
  int64_t now = mono_ns();
  int already = solid_until > now;
  solid_until = mb_render_solid_step(solid_until, now, flags);
  if (flags & 1) mb_render_trim();
  if (!already) mb_app_wake();
}

static void frame(double now, int app_wanted) {
  if (win_surf == EGL_NO_SURFACE || !window_current()) return;
  if (solid_until) {
    solid_until = mb_render_solid_step(solid_until, mono_ns(), 0);
    if (!solid_until) app_wanted = 1;
  }
  double w = frame_pw / frame_scale, h = frame_ph / frame_scale;
  glBindFramebuffer(GL_FRAMEBUFFER, 0);
  if (!app_wanted) {
    // (glass still easing to its new backdrop: drawn a step on, the app not asked)
    mb_render_target(frame_pw, frame_ph, w, h, frame_scale);
    if (mb_render_adaptive_step()) swap();
    gpu_errors();
    return;
  }
  // what was decoded meanwhile made textures, then told: the app finds them ready
  mb_images_upload();
  mb_images_tell(outside_cb);
  pthread_mutex_lock(&mu);
  int tell = tilt.dirty, state = tilt.state, seq = tilt.seq;
  tilt.dirty = 0;
  pthread_mutex_unlock(&mu);
  if (tell && outside_cb) outside_cb(MB_OUTSIDE_TILT, state, seq);
  mb_text_window(&refusals);
  mb_text_set_scale(frame_scale);
  mb_render_target(frame_pw, frame_ph, w, h, frame_scale);
  presented = 0;
  wake_at = INFINITY;
  if (mb_cb.frame) mb_cb.frame(0, w, h, frame_scale, now);
  if (presented && !refusals.upload_lost) swap();
  gpu_errors();
  mb_text_window(NULL);
}

void mb_host_present(float *buf, int32_t count, double r, double g, double b) {
  if (win_surf == EGL_NO_SURFACE) return;
  mb_render_present(buf, count, r, g, b);
  presented = 1;
}

// ---- the display's refreshes ----

static OH_NativeVSync *vsync;

static void on_vsync(long long at, void *data) {
  pthread_mutex_lock(&mu);
  if (!vsync_asked || (uintptr_t)data != vsync_tag) {
    pthread_mutex_unlock(&mu);
    return;
  }
  vsync_asked = 0;
  vsync_ns = at > 0 ? at : 1;
  pthread_cond_signal(&cond);
  pthread_mutex_unlock(&mu);
}

static void on_refresh(long long at, long long target, void *data) {
  (void)target;
  on_vsync(at, data);
}

double mb_host_display_hz(void) {
  // GetPeriod only updates on NativeVSync callbacks. Its last sample can
  // belong to a different display while DisplaySoloist drives the frames.
  pthread_mutex_lock(&mu);
  int hz = display_rate;
  pthread_mutex_unlock(&mu);
  if (hz > 0) return hz;
  long long period = 0;
  if (!vsync || OH_NativeVSync_GetPeriod(vsync, &period) != 0 || period <= 0) return 0.0;
  return 1e9 / (double)period;
}

void mb_host_frames_paced(double hz) {
  if (!oh_refresh_pace(frame_began, mb_host_display_hz(), hz, &wake_at)) mb_app_wake();
}

// ---- the app's thread ----

static double event_time = -1.0;
double mb_host_event_time(void) { return event_time; }

// (what an event being told was made with: 0 a mouse; -1 not said, the fingers a phone is held to be used with)
static int event_hand = -1;
int32_t mb_host_event_finger(void) { return event_hand; }
static _Thread_local const MBStylusSample *event_pen;
int32_t mb_host_event_stylus(double *out, int32_t len) {
  return mb_stylus_read(event_pen, out, len);
}

// (the app's thread) What the field held as it was asked last (ime_ask): how many its words are, what is picked of them,
// and the words its input method shows there and has not put in yet (`shown`, at `a`), with the caret in them.
static struct {
  int32_t n, a, b, at;
  uint16_t *shown;
  int32_t shown_n;
} field;

static void tell_text(int kind, const uint16_t *s, int32_t len, int a, int b) {
  if (!mb_cb.text) return;
  moonbit_string_t words = moonbit_make_string_raw(len);
  if (len) memcpy(words, s, (size_t)len * sizeof *s);
  mb_cb.text(0, kind, words, a, b);
}

static int ime_owed;  // (the app's thread) what the field holds may have changed since the system was told (ime_say)
static void ime_ask(void);
static void ime_say(void);
static void ime_answer(unsigned asked);
static int ime_put_in(int32_t keep);
static void ime_show_in(event *e);

// (the app's thread) Active touch contacts so on_surface_gone/on_blur can cancel every contact cleanly.
static struct {
  int id;
  double x, y;
} active_touches[OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER];
static int n_active_touches;

static void active_touch_set(int id, double x, double y) {
  for (int i = 0; i < n_active_touches; i++) {
    if (active_touches[i].id == id) {
      active_touches[i].x = x;
      active_touches[i].y = y;
      return;
    }
  }
  if (n_active_touches < OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER) {
    active_touches[n_active_touches].id = id;
    active_touches[n_active_touches].x = x;
    active_touches[n_active_touches].y = y;
    n_active_touches++;
  }
}

static void active_touch_remove(int id) {
  for (int i = 0; i < n_active_touches; i++) {
    if (active_touches[i].id == id) {
      n_active_touches--;
      active_touches[i] = active_touches[n_active_touches];
      return;
    }
  }
}

static void event_run(event *e) {
  if (e->type >= EV_KEY && e->type <= EV_DELETE) {
    ime_ask();
    ime_owed = 1;
  }
  // (typed or pasted for a field that has since lost the focus: not the next one's)
  if (e->tied && e->session != session_now()) {
    free(e->s);
    free(e->words);
    return;
  }
  // (while words are shown and not put in: a key that deletes does as the input method's deleting, Enter is the field's
  // to put them in by, sending nothing; before what else is done to the field's own words they are put in)
  int key = e->type == EV_KEY;
  if (key && field.shown_n && !(e->b & ~MB_KEY_REPEAT) && (e->a == 1 || e->a == 2)) {
    tell_text(17, NULL, 0, e->a == 1, e->a == 2);
    return;
  }
  int first = (key && e->a != 7) || e->type == EV_PASTE || (e->type == EV_TEXT && e->a == 3);
  if (first && field.shown_n && !ime_put_in(field.shown_n)) {
    free(e->s);
    free(e->words);
    return;
  }
  switch (e->type) {
    case EV_BRIDGE:
      if (outside_cb && bridge_live(e->a, e->b, e->token)) outside_cb(e->a, e->b, e->c);
      else mb_app_wake();
      break;
    case EV_TOUCH: {
      if (e->a == 10 || e->a == 11 || e->a == 14) active_touch_set(e->b, e->x, e->y);
      else if (e->a == 12 || e->a == 13) active_touch_remove(e->b);
      const MBStylusSample *previous = event_pen;
      double previous_time = event_time;
      event_pen = e->a == 13 ? NULL : &e->pen;
      event_time = e->t;
      if (mb_cb.pointer)
        mb_cb.pointer(0, e->a, e->x / frame_scale, e->y / frame_scale, e->b);
      event_time = previous_time;
      event_pen = previous;
      break;
    }
    case EV_TOUCH_CANCEL_ALL: {
      const MBStylusSample *previous = event_pen;
      double previous_time = event_time;
      event_pen = NULL;
      event_time = mb_now_ms();
      if (mb_cb.pointer) {
        for (int i = 0; i < n_active_touches; i++) {
          mb_cb.pointer(0, 13, active_touches[i].x / frame_scale, active_touches[i].y / frame_scale,
                        active_touches[i].id);
        }
      }
      n_active_touches = 0;
      event_time = previous_time;
      event_pen = previous;
      break;
    }
    case EV_MOUSE: {
      int inside = e->a != 3 && e->a != 7;  // (called off, or gone from the window: at no place)
      event_time = e->t, event_hand = 0;
      if (mb_cb.pointer)
        mb_cb.pointer(0, e->a, inside ? e->x / frame_scale : -1, inside ? e->y / frame_scale : -1, e->b);
      event_time = -1.0, event_hand = -1;
      break;
    }
    case EV_WHEEL: {
      // (a wheel's own steps are in points already, a touchpad's in pixels)
      double per = e->a == 4 ? 1.0 : frame_scale;
      event_time = e->t, event_hand = 0;
      if (mb_cb.wheel)
        mb_cb.wheel(0, e->x / frame_scale, e->y / frame_scale, e->dx / per, e->dy / per, e->a | (e->b << 4));
      event_time = -1.0, event_hand = -1;
      break;
    }
    case EV_KEY:
      if (mb_cb.key) mb_cb.key(0, e->a, e->b);
      if (e->c && outside_cb) outside_cb(MB_OUTSIDE_KEY_UP, e->a, e->b);
      break;
    case EV_KEY_UP:
      if (outside_cb) outside_cb(MB_OUTSIDE_KEY_UP, e->a, e->b);
      break;
    case EV_DELETE:
      // (characters, as the system's own fields count them, an emoji one: the field's to find, those shown first)
      tell_text(17, NULL, 0, e->a, e->b);
      break;
    case EV_TEXT:
      tell_text(e->a, e->s, e->len, e->b, e->c);
      break;
    case EV_PREVIEW:
      ime_show_in(e);
      break;
    case EV_CLIP_READ:
      if (outside_cb) outside_cb(MB_OUTSIDE_CLIP, e->a, 1);
      break;
    case EV_CLIP_WRITTEN:
      if (outside_cb) outside_cb(26, e->a, e->b);
      break;
    case EV_STATE:
      if (state_cb) state_cb(e->a);
      break;
    case EV_PASTE:
      if (mb_cb.text && e->words) mb_cb.text(0, 8, post_string(e->words, strlen(e->words)), 0, 0);
      break;
    case EV_BACK:
      if (back_cb) back_cb(0, 2, 0, 1, 0);
      break;
    default:
      break;
  }
  free(e->s);
  free(e->words);
}

// (the lock held) waits until something is to be done, or `until` (mb_now_ms; INFINITY: for ever)
static void wait_until(double until) {
  if (until == INFINITY) {
    pthread_cond_wait(&cond, &mu);
    return;
  }
  struct timespec t = {(time_t)(until / 1000.0), (long)(fmod(until, 1000.0) * 1e6)};
  pthread_cond_timedwait(&cond, &mu, &t);
}

void mb_host_run(moonbit_string_t title, mb_frame_fn frame_fn, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key,
                 mb_text_fn text) {
  (void)title;  // (the app's name is its bundle's)
  mb_cb = (mb_callbacks){frame_fn, pointer, wheel, key, text};
  static const char name[] = "invar";
  vsync = OH_NativeVSync_Create(name, sizeof name - 1);
  if (!vsync) LOG("no NativeVSync: one-shot frames by the clock");
  OhosRefresh refresh = {0};
  event *batch = NULL;
  int batch_cap = 0;
  pthread_mutex_lock(&mu);
  app_thread = pthread_self(), app_runs = 1;
  pthread_mutex_unlock(&mu);
  for (;;) {
    surface_follow();
    int settling = win_surf != EGL_NO_SURFACE && mb_render_adaptive_settling();
    pthread_mutex_lock(&mu);
    if (mb_now_ms() >= wake_at) want_frame = 1, wake_at = INFINITY;
    int visible = win_surf != EGL_NO_SURFACE;
    int drawing = visible && (want_frame || settling);
    int hz = oh_refresh_rate(display_rate, shown, drawing);
    if (refresh.running && refresh.running != hz) {
      vsync_asked = 0;
      pthread_mutex_unlock(&mu);
      oh_refresh_stop(&refresh);
      continue;
    }
    if (!drawing) refresh.failed = 0;
    if (drawing && !vsync_asked && !vsync_ns) {
      vsync_asked = 1;
      vsync_tag = oh_refresh_tag(&refresh, hz);
      pthread_mutex_unlock(&mu);
      // A stream only supplies ticks we have asked for. Fall back to the
      // original one-shot clock if this display cannot honor the range.
      if (vsync_tag && !oh_refresh_start(&refresh, hz, on_refresh)) {
        pthread_mutex_lock(&mu);
        vsync_tag = 0;
        pthread_mutex_unlock(&mu);
      }
      if (!vsync_tag && (!vsync || OH_NativeVSync_RequestFrame(vsync, on_vsync, NULL) != 0)) {
        usleep(16000);
        on_vsync(mono_ns(), NULL);
      }
      pthread_mutex_lock(&mu);
    }
    if (!n_events && !posted && n_asked == n_answered && !vsync_ns && surface_gen == seen_gen &&
        !(want_frame && visible && !vsync_asked))
      wait_until(fmin(wake_at, retry_at));
    int n = n_events;
    if (n > batch_cap) {
      event *grown = realloc(batch, (size_t)events_cap * sizeof *batch);
      if (grown) batch = grown, batch_cap = events_cap;
      else n = batch_cap;
    }
    if (n) memcpy(batch, events, (size_t)n * sizeof *batch);
    n_events -= n;
    if (n_events) memmove(events, events + n, (size_t)n_events * sizeof *events);
    int tell_posted = posted;
    posted = 0;
    // (what came before it was asked is in this batch, all of it; else the next pass answers)
    unsigned asked = n_events ? n_answered : n_asked;
    int same_surface = surface_gen == seen_gen;
    pthread_mutex_unlock(&mu);
    for (int i = 0; i < n; i++) event_run(&batch[i]);
    if (tell_posted) {
      if (outside_cb) outside_cb(MB_OUTSIDE_POSTED, 0, 0);
      else mb_app_wake();
    }
    ime_answer(asked);
    if (!same_surface) continue;
    // (what the events asked for is in the frame of this very refresh)
    pthread_mutex_lock(&mu);
    int64_t at = vsync_ns;
    int app_wanted = want_frame;
    if (at) vsync_ns = 0, want_frame = 0;
    pthread_mutex_unlock(&mu);
    if (!at) continue;
    double now = mb_now_ms(), told = (double)at / 1e6;
    // (a refresh told in another clock, or long ago: now)
    frame_began = fabs(now - told) < 100.0 ? told : now;
    frame(frame_began, app_wanted);
    frame_began = -1.0;
    ime_say();
  }
}

static void *app_main(void *arg) {
  (void)arg;
  static char *argv[] = {"invar", NULL};
  if (invar_main) invar_main(1, argv);
  else LOG("the app's library has no invar_main (build it with pionc --entry-symbol invar_main)");
  return NULL;
}

// ---- the shell (ohos/): what it says of itself and the device as it starts, and what it is asked for ----

static int system_dark;
static int device_told;  // under mu
static double font_scale = 1.0;  // under mu
static int back_wanted;  // under mu
static napi_threadsafe_function shell_fn;

typedef struct {
  char *what, *arg;
} shell_call;

// (the main thread) the shell's function called with what is asked and its words
static void shell_js(napi_env env, napi_value fn, void *context, void *data) {
  (void)context;
  shell_call *c = data;
  if (env && fn) {
    napi_value args[2], undefined, out;
    napi_get_undefined(env, &undefined);
    napi_create_string_utf8(env, c->what, NAPI_AUTO_LENGTH, &args[0]);
    napi_create_string_utf8(env, c->arg, NAPI_AUTO_LENGTH, &args[1]);
    napi_call_function(env, undefined, fn, 2, args, &out);
  }
  free(c->what);
  free(c->arg);
  free(c);
}

// The shell asked (any thread) for `what` it does for the app: 1 when it is told.
static int shell_ask(const char *what, const char *arg) {
  if (!shell_fn) return 0;
  shell_call *c = malloc(sizeof *c);
  if (!c) return 0;
  *c = (shell_call){strdup(what), strdup(arg ? arg : "")};
  if (c->what && c->arg && napi_call_threadsafe_function(shell_fn, c, napi_tsfn_nonblocking) == napi_ok) return 1;
  free(c->what);
  free(c->arg);
  free(c);
  return 0;
}

int mb_ohos_system_ask(const char *what, const char *arg) { return shell_ask(what, arg); }

int32_t mb_host_tilt_start(void) {
  pthread_mutex_lock(&mu);
  oh_tilt_reset(&tilt, has_tilt ? OH_TILT_STARTING : OH_TILT_UNAVAILABLE);
  char gen[16];
  snprintf(gen, sizeof gen, "%d", tilt.gen);
  int ok = has_tilt && shell_ask("tilt", gen);
  if (!ok) tilt.state = OH_TILT_UNAVAILABLE;
  pthread_mutex_unlock(&mu);
  return ok;
}

void mb_host_tilt_stop(void) {
  pthread_mutex_lock(&mu);
  oh_tilt_reset(&tilt, OH_TILT_OFF);
  shell_ask("tilt", "0");
  pthread_mutex_unlock(&mu);
}

int32_t mb_host_tilt_poll(double *out, int32_t len) {
  pthread_mutex_lock(&mu);
  int32_t n = oh_tilt_read(&tilt, out, len);
  pthread_mutex_unlock(&mu);
  return n;
}

void mb_host_haptic(int32_t kind) {
  if (kind < 0 || kind > 7) return;
  char arg[] = {(char)('0' + kind), 0};
  shell_ask("haptic", arg);
}

int32_t mb_host_set_turnable(int32_t on) {
  pthread_mutex_lock(&mu);
  int supported = phone;
  pthread_mutex_unlock(&mu);
  return shell_ask("turnable", on ? "1" : "0") && supported;
}

double mb_host_window_corner(void) {
  pthread_mutex_lock(&mu);
  double r = window_radius;
  pthread_mutex_unlock(&mu);
  return r;
}

double mb_host_window_corner_at(int k) {
  (void)k;  // one radius for the whole floating window, already in vp
  return mb_host_window_corner();
}

int32_t mb_host_open_url(moonbit_string_t url) {
  char *u = mb_ohos_utf8_of(url);
  int ok = u && shell_ask("openUrl", u);
  free(u);
  return ok;
}

void mb_host_set_dark(int32_t dark) { shell_ask("dark", dark ? "1" : "0"); }

void mb_host_back_enabled(int32_t on) {
  pthread_mutex_lock(&mu);
  back_wanted = on != 0;
  pthread_mutex_unlock(&mu);
}

void mb_host_back_enabled_for(int32_t wid, int32_t on) {
  if (wid == 0) mb_host_back_enabled(on);
}

int32_t mb_host_system_dark(void) { return __atomic_load_n(&system_dark, __ATOMIC_RELAXED); }
double mb_host_font_scale(void) {
  pthread_mutex_lock(&mu);
  double font = font_scale;
  pthread_mutex_unlock(&mu);
  return font;
}

char *mb_host_data_root(void) { return strdup(files_dir ? files_dir : ""); }
char *mb_host_app_version_string(void) { return strdup(version_name ? version_name : ""); }

char *mb_host_preferred_languages(void) {
  char list[MB_LOCALE_LIST_MOST] = "";
  if (languages) mb_locale_list_add_all(list, sizeof list, languages, ",");
  return strdup(list);
}

// ---- the main thread: the XComponent's callbacks ----

static void window_size(OH_NativeXComponent *c, void *w) {
  uint64_t pw = 0, ph = 0;
  if (OH_NativeXComponent_GetXComponentSize(c, w, &pw, &ph) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) return;
  surface_w = (int)pw, surface_h = (int)ph;
}

static void on_surface(OH_NativeXComponent *c, void *w) {
  pthread_mutex_lock(&mu);
  window_size(c, w);
  surface = surface_w > 0 && surface_h > 0 ? w : NULL;
  surface_gen++;
  int start = !app_started;
  app_started = 1;
  pthread_cond_signal(&cond);
  pthread_mutex_unlock(&mu);
  if (!start) return;
  pthread_t t;
  pthread_attr_t at;
  pthread_attr_init(&at);
  pthread_attr_setstacksize(&at, 8u << 20);
  if (pthread_create(&t, &at, app_main, NULL) == 0) pthread_detach(t);
  else LOG("no thread for the app");
  pthread_attr_destroy(&at);
}

// (the window may be freed as this returns: the app's thread has let go of it by then)
static void on_surface_gone(OH_NativeXComponent *c, void *w) {
  (void)c, (void)w;
  events_push(&(event){.type = EV_TOUCH_CANCEL_ALL}, 1);
  pthread_mutex_lock(&mu);
  surface = NULL;
  surface_gen++;
  pthread_cond_signal(&cond);
  while (surface_held && !surface) pthread_cond_wait(&gone_cond, &mu);
  pthread_mutex_unlock(&mu);
}

// an event's time (ns) as mb_now_ms has it; one of another clock is now
static double at_ms(int64_t ns) {
  double now = mb_now_ms(), t = (double)ns / 1e6;
  return fabs(now - t) < 5000.0 ? t : now;
}

static int pen_tool(OH_NativeXComponent_TouchPointToolType tool) {
  switch (tool) {
    case OH_NATIVEXCOMPONENT_TOOL_TYPE_RUBBER: return MB_STYLUS_ERASER;
    case OH_NATIVEXCOMPONENT_TOOL_TYPE_PEN:
    case OH_NATIVEXCOMPONENT_TOOL_TYPE_BRUSH:
    case OH_NATIVEXCOMPONENT_TOOL_TYPE_PENCIL:
    case OH_NATIVEXCOMPONENT_TOOL_TYPE_AIRBRUSH: return MB_STYLUS_TIP;
    default: return 0;
  }
}

static MBStylusSample touch_pen(OH_NativeXComponent *c, uint32_t index, float force) {
  OH_NativeXComponent_TouchPointToolType type;
  if (OH_NativeXComponent_GetTouchPointToolType(c, index, &type) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS ||
      !pen_tool(type)) return (MBStylusSample){0};
  float x, y;
  if (OH_NativeXComponent_GetTouchPointTiltX(c, index, &x) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS ||
      OH_NativeXComponent_GetTouchPointTiltY(c, index, &y) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS)
    return oh_pen(pen_tool(type), force, NAN, NAN);
  return oh_pen(pen_tool(type), force, x, y);
}

// Touches as @hostapi's kinds 10-14 (touches.pion): down, moved, up, called off, and moved with more of its batch after.
static void on_touch(OH_NativeXComponent *c, void *w) {
  OH_NativeXComponent_TouchEvent t;
  if (OH_NativeXComponent_GetTouchEvent(c, w, &t) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) return;
  // (a mouse's button the system makes a touch of besides: had as the mouse's, on_mouse)
  OH_NativeXComponent_EventSourceType by = OH_NATIVEXCOMPONENT_SOURCE_TYPE_UNKNOWN;
  if (OH_NativeXComponent_GetTouchEventSourceType(c, t.id, &by) == OH_NATIVEXCOMPONENT_RESULT_SUCCESS &&
      by == OH_NATIVEXCOMPONENT_SOURCE_TYPE_MOUSE)
    return;
  uint32_t points = t.numPoints;
  if (points > OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER) points = OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER;
  if (t.type == OH_NATIVEXCOMPONENT_MOVE) {
    event e[64 + OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER];
    int n = 0;
    int32_t past = 0;
    OH_NativeXComponent_HistoricalPoint *h = NULL;
    if (OH_NativeXComponent_GetHistoricalPoints(c, w, &past, &h) == OH_NATIVEXCOMPONENT_RESULT_SUCCESS && h) {
      for (int i = past > 64 ? past - 64 : 0; i < past; i++) {
        if (h[i].timeStamp >= t.timeStamp) continue;  // (the event's own point is among them on some versions)
        // Historical source tools use the same values as touch point tools.
        int tool = pen_tool((OH_NativeXComponent_TouchPointToolType)h[i].sourceTool);
        e[n++] = (event){.type = EV_TOUCH, .a = 14, .b = h[i].id, .x = h[i].x, .y = h[i].y,
                         .t = at_ms(h[i].timeStamp), .pen = oh_pen(tool, h[i].force, h[i].titlX, h[i].titlY)};
      }
    }
    for (uint32_t i = 0; i < points; i++) {
      const OH_NativeXComponent_TouchPoint *p = &t.touchPoints[i];
      if (!p->isPressed) continue;
      e[n++] = (event){.type = EV_TOUCH, .a = 11, .b = p->id, .x = p->x, .y = p->y,
                       .t = at_ms(t.timeStamp), .pen = touch_pen(c, i, p->force)};
    }
    // Mark intermediate points as batched moves so layout and pinch synthesis run once per frame.
    for (int i = 0; i + 1 < n; i++) e[i].a = 14;
    if (n) events_push(e, n);
    return;
  }
  int kind = t.type == OH_NATIVEXCOMPONENT_DOWN ? 10 : t.type == OH_NATIVEXCOMPONENT_UP ? 12
             : t.type == OH_NATIVEXCOMPONENT_CANCEL ? 13 : 0;
  if (!kind) return;
  event e = {.type = EV_TOUCH, .a = kind, .b = t.id, .x = t.x, .y = t.y, .t = at_ms(t.timeStamp)};
  for (uint32_t i = 0; kind != 13 && i < points; i++) {
    if (t.touchPoints[i].id != t.id) continue;
    e.pen = touch_pen(c, i, t.force);
    break;
  }
  events_push(&e, 1);
}

// A mouse as @hostapi's kinds 0-3 and 7: a button down, moved, up, called off, gone from the window.
static int mouse_down;  // the buttons told down (OH_NativeXComponent_MouseEventButton)

static void mouse_push(int kind, int button, const OH_NativeXComponent_MouseEvent *m) {
  event e = {.type = EV_MOUSE, .a = kind, .b = button, .t = mb_now_ms()};
  if (m) e.x = m->x, e.y = m->y, e.t = at_ms(m->timestamp);
  events_push(&e, 1);
}

static int mouse_button(int which) {
  return which == OH_NATIVEXCOMPONENT_RIGHT_BUTTON ? 2 : which == OH_NATIVEXCOMPONENT_MIDDLE_BUTTON ? 3 : 0;
}

static void mouse_off(void) {
  for (int b = OH_NATIVEXCOMPONENT_LEFT_BUTTON; b <= OH_NATIVEXCOMPONENT_MIDDLE_BUTTON; b <<= 1)
    if (mouse_down & b) mouse_push(3, mouse_button(b), NULL);
  mouse_down = 0;
}

static void on_mouse(OH_NativeXComponent *c, void *w) {
  OH_NativeXComponent_MouseEvent m;
  if (OH_NativeXComponent_GetMouseEvent(c, w, &m) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS) return;
  int b = (int)m.button;
  int known = b == OH_NATIVEXCOMPONENT_LEFT_BUTTON || b == OH_NATIVEXCOMPONENT_RIGHT_BUTTON ||
              b == OH_NATIVEXCOMPONENT_MIDDLE_BUTTON;
  if (m.action == OH_NATIVEXCOMPONENT_MOUSE_MOVE) {
    mouse_push(1, 0, &m);
  } else if (m.action == OH_NATIVEXCOMPONENT_MOUSE_PRESS && known) {
    mouse_down |= b;
    mouse_push(0, mouse_button(b), &m);
  } else if (m.action == OH_NATIVEXCOMPONENT_MOUSE_RELEASE && (mouse_down & b)) {
    mouse_down &= ~b;
    mouse_push(2, mouse_button(b), &m);
  } else if (m.action == OH_NATIVEXCOMPONENT_MOUSE_CANCEL) {
    mouse_off();
  }
}

static void on_hover(OH_NativeXComponent *c, bool inside) {
  (void)c;
  if (!inside && !mouse_down) mouse_push(7, 0, NULL);
}

// A wheel: a step of it is 15 degrees for each of the lines the person has a step scroll (3 unless set otherwise), and
// goes as far as on Linux (linux_app.c, NOTCH: 53 points), eased in by the app (phase 4). A touchpad's fingers as they
// move (1) and lift (2), in pixels. Of both, down and right are more than 0, as the app has them.
static void on_axis(OH_NativeXComponent *c, ArkUI_UIInputEvent *e, ArkUI_UIInputEvent_Type type) {
  (void)c;
  if (type != ARKUI_UIINPUTEVENT_TYPE_AXIS) return;
  double dx = OH_ArkUI_AxisEvent_GetHorizontalAxisValue(e), dy = OH_ArkUI_AxisEvent_GetVerticalAxisValue(e);
  int action = OH_ArkUI_AxisEvent_GetAxisAction(e);
  int over = action == UI_AXIS_EVENT_ACTION_END || action == UI_AXIS_EVENT_ACTION_CANCEL;
  uint64_t held = 0;
  OH_ArkUI_UIInputEvent_GetModifierKeyStates(e, &held);
  int mods = (held & ARKUI_MODIFIER_KEY_SHIFT ? 1 : 0) | (held & ARKUI_MODIFIER_KEY_CTRL ? 2 : 0) |
             (held & ARKUI_MODIFIER_KEY_ALT ? 4 : 0);
  int phase = 4;
  if (OH_ArkUI_UIInputEvent_GetToolType(e) == UI_INPUT_EVENT_TOOL_TYPE_TOUCHPAD) {
    phase = over ? 2 : 1;
  } else {
    dx *= 53.333 / 45.0, dy *= 53.333 / 45.0;
    // (Shift turns a wheel sideways)
    if ((mods & 1) && dx == 0) dx = dy, dy = 0;
  }
  if (dx == 0 && dy == 0 && phase != 2) return;
  event out = {.type = EV_WHEEL, .a = phase, .b = mods, .x = OH_ArkUI_PointerEvent_GetX(e),
               .y = OH_ArkUI_PointerEvent_GetY(e), .dx = dx, .dy = dy,
               .t = at_ms(OH_ArkUI_UIInputEvent_GetEventTime(e))};
  events_push(&out, 1);
}

// The keys held that change what others do, each side's its own: followed as they go down and up (the system says them
// with a key only from API 20 on), let go of as the page loses the keys.
static int held_sides;  // a bit a key: Shift's two, Ctrl's, Alt's

static int mod_bit(int code) {
  switch (code) {
    case KEY_SHIFT_LEFT: return 1;
    case KEY_SHIFT_RIGHT: return 2;
    case KEY_CTRL_LEFT: return 4;
    case KEY_CTRL_RIGHT: return 8;
    case KEY_ALT_LEFT: return 16;
    case KEY_ALT_RIGHT: return 32;
    default: return 0;
  }
}

int32_t mb_host_mods_held(void) {
  int held = __atomic_load_n(&held_sides, __ATOMIC_RELAXED);
  return (held & 3 ? 1 : 0) | (held & 12 ? 2 : 0) | (held & 48 ? 4 : 0);
}

// (the main thread) The keys down that the app was told of, with the code each was told as: it is told the same as the
// key goes up, whatever else is held by then, or as the page loses the keys.
#define HELD_KEYS 16
static struct {
  int key, code;
} held_keys[HELD_KEYS];
static int n_held;

static int held_let_go(int key, int mods) {
  for (int i = 0; i < n_held; i++)
    if (held_keys[i].key == key) {
      int code = held_keys[i].code;
      held_keys[i] = held_keys[--n_held];
      key_push(EV_KEY_UP, code, mods);
      return 1;
    }
  return 0;
}

static void held_press(int key, int code, int mods) {
  int i = 0;
  while (i < n_held && held_keys[i].key != key) i++;
  if (i < n_held && held_keys[i].code != code) held_let_go(key, mods), i = n_held;
  key_push(EV_KEY, code, i < n_held ? mods | MB_KEY_REPEAT : mods);
  if (i < n_held) return;
  if (n_held < HELD_KEYS) held_keys[n_held].key = key, held_keys[n_held++].code = code;
  else key_push(EV_KEY_UP, code, mods);
}

static void on_blur(OH_NativeXComponent *c, void *w) {
  (void)c, (void)w;
  events_push(&(event){.type = EV_TOUCH_CANCEL_ALL}, 1);
  __atomic_store_n(&held_sides, 0, __ATOMIC_RELAXED);
  while (n_held) held_let_go(held_keys[n_held - 1].key, 0);
}

// the app's code of a key that has one of its own (0: none)
static int named_key(int code) {
  switch (code) {
    case KEY_DEL: return 1;
    case KEY_FORWARD_DEL: return 2;
    case KEY_DPAD_LEFT: return 3;
    case KEY_DPAD_RIGHT: return 4;
    case KEY_DPAD_UP: return 5;
    case KEY_DPAD_DOWN: return 6;
    case KEY_ENTER:
    case KEY_NUMPAD_ENTER: return 7;
    case KEY_MOVE_HOME: return 8;
    case KEY_MOVE_END: return 9;
    default: return 0;
  }
}

// A key catcher's focus (@hostapi.key_catch): it is given each key as a key, those of an edit (Ctrl+C) too. Its keys
// as the keyboard has them (the mode's key_catch_physical bit, 4) are not told here.
static int key_catching;

void mb_host_key_catch(int32_t on) {
  __atomic_store_n(&key_catching, (on & 3) != 0, __ATOMIC_RELAXED);
}

// the app's code of a key down with a key catcher's focus (0: none, the words it types are given)
static int caught_key(int code, int mods) {
  int own = named_key(code);
  if (own) return own;
  if (code >= KEY_F1 && code <= KEY_F12) return 42 + (code - KEY_F1);
  switch (code) {
    case KEY_PAGE_UP: return 15;
    case KEY_PAGE_DOWN: return 16;
    case KEY_ESCAPE: return 17;
    case KEY_TAB: return 18;
    case KEY_INSERT: return 41;
    case KEY_MENU: return 54;
    default: break;
  }
  if (!(mods & (2 | 4))) return 0;
  if (code >= KEY_A && code <= KEY_Z) return 1000 + 'a' + (code - KEY_A);
  if (code >= KEY_0 && code <= KEY_9) return 1000 + '0' + (code - KEY_0);
  switch (code) {
    case KEY_SPACE: return 1000 + ' ';
    case KEY_COMMA: return 1000 + ',';
    case KEY_PERIOD: return 1000 + '.';
    case KEY_GRAVE: return 1000 + '`';
    case KEY_MINUS: return 1000 + '-';
    case KEY_EQUALS: return 1000 + '=';
    case KEY_LEFT_BRACKET: return 1000 + '[';
    case KEY_RIGHT_BRACKET: return 1000 + ']';
    case KEY_BACKSLASH: return 1000 + '\\';
    case KEY_SEMICOLON: return 1000 + ';';
    case KEY_APOSTROPHE: return 1000 + '\'';
    case KEY_SLASH: return 1000 + '/';
    default: return 0;
  }
}

static void paste_begin(int session);

static bool on_key(OH_NativeXComponent *c, void *w) {
  (void)w;
  OH_NativeXComponent_KeyEvent *k = NULL;
  OH_NativeXComponent_KeyAction action = OH_NATIVEXCOMPONENT_KEY_ACTION_UNKNOWN;
  OH_NativeXComponent_KeyCode code = KEY_UNKNOWN;
  if (OH_NativeXComponent_GetKeyEvent(c, &k) != OH_NATIVEXCOMPONENT_RESULT_SUCCESS || !k) return false;
  OH_NativeXComponent_GetKeyEventAction(k, &action);
  OH_NativeXComponent_GetKeyEventCode(k, &code);
  int side = mod_bit((int)code);
  if (side && action == OH_NATIVEXCOMPONENT_KEY_ACTION_DOWN) __atomic_fetch_or(&held_sides, side, __ATOMIC_RELAXED);
  if (side && action == OH_NATIVEXCOMPONENT_KEY_ACTION_UP) __atomic_fetch_and(&held_sides, ~side, __ATOMIC_RELAXED);
  int mods = mb_host_mods_held();
  if (action == OH_NATIVEXCOMPONENT_KEY_ACTION_UP) return held_let_go((int)code, mods);
  if (action != OH_NATIVEXCOMPONENT_KEY_ACTION_DOWN) return false;
  int catching = __atomic_load_n(&key_catching, __ATOMIC_RELAXED);
  int own = catching ? caught_key((int)code, mods) : named_key((int)code);
  if (own) {
    held_press((int)code, own, mods);
    return true;
  }
  int ch = 0;
  if (code >= KEY_A && code <= KEY_Z) ch = 'a' + (int)(code - KEY_A);
  else if (code >= KEY_0 && code <= KEY_9) ch = '0' + (int)(code - KEY_0);
  else if (code == KEY_SPACE) ch = ' ';
  if (!ch) return false;
  if (mods == 2 && ch == 'v') {
    paste_begin(session_now());
    return true;
  }
  if (mods & 2) {
    held_press((int)code, ch == 'a' ? 12 : ch == 'c' ? 13 : ch == 'x' ? 14 : 1000 + ch, mods);
    return true;
  }
  if (mods & 4) return false;
  // (a key typed with no input method in between: its plain Latin letter)
  uint16_t u = (uint16_t)(ch >= 'a' && ch <= 'z' && (mods & 1) ? ch - 32 : ch);
  text_push(0, &u, 1, 0, 0);
  return true;
}

// ---- the input method: attached while the app has a field focused ----

static pthread_mutex_t ime_mu = PTHREAD_MUTEX_INITIALIZER;  // the field's words, asked for on the system's threads
static uint16_t *ime_words;            // those composed counted in, as in the system's own fields (a secret's: none kept)
static int32_t ime_len, ime_a, ime_b;
static int ime_of;                     // the session of the field they are
static int ime_kind;                   // what the field takes (@hostapi's ime_action)
static InputMethod_InputMethodProxy *ime_proxy;  // (the app's thread) attached,
static int ime_at_session, ime_at_kind;          // for this field, taking this

#define IME_SECRET 4

// What the input method is given to write with, another for each field it is attached to, so that what it still says of
// one it has left is told from what it says of the next. Used round and round, never freed: the system may hold on to
// the last ones.
#define IME_EDITORS 8
static struct {
  InputMethod_TextEditorProxy *p;
  int session, kind;
} ime_editors[IME_EDITORS];
static int ime_editor_at;

// (ime_mu held)
static int ime_session_in(const InputMethod_TextEditorProxy *p) {
  for (int i = 0; i < IME_EDITORS; i++)
    if (ime_editors[i].p == p) return ime_editors[i].session;
  return 0;
}
// (ime_mu held) the words kept are those of the field `p` was given for
static int ime_has(const InputMethod_TextEditorProxy *p) { return ime_session_in(p) == ime_of; }

static int ime_session_of(const InputMethod_TextEditorProxy *p) {
  pthread_mutex_lock(&ime_mu);
  int session = ime_session_in(p);
  pthread_mutex_unlock(&ime_mu);
  return session;
}

static void ime_push(InputMethod_TextEditorProxy *p, int kind, const char16_t *s, size_t n, int a, int b) {
  text_event((event){.type = EV_TEXT, .a = kind, .b = a, .c = b, .tied = 1, .session = ime_session_of(p)},
             (const uint16_t *)s, n);
}
static void ime_key(InputMethod_TextEditorProxy *p, int code) {
  event e = {.type = EV_KEY, .a = code, .c = 1, .tied = 1, .session = ime_session_of(p)};
  events_push(&e, 1);
}

// How the keyboard is, by what the field takes (@hostapi's ime_action_*): none said, a search, an address, digits, a
// secret, an email's address, plain words, digits with a point, words with their look.
static void ime_config(InputMethod_TextEditorProxy *p, InputMethod_TextConfig *config) {
  static const InputMethod_TextInputType types[] = {
      IME_TEXT_INPUT_TYPE_TEXT, IME_TEXT_INPUT_TYPE_TEXT, IME_TEXT_INPUT_TYPE_URL, IME_TEXT_INPUT_TYPE_NUMBER,
      IME_TEXT_INPUT_TYPE_VISIBLE_PASSWORD, IME_TEXT_INPUT_TYPE_EMAIL_ADDRESS, IME_TEXT_INPUT_TYPE_TEXT,
      IME_TEXT_INPUT_TYPE_NUMBER_DECIMAL, IME_TEXT_INPUT_TYPE_TEXT};
  int kind = 0, a = 0, b = 0;
  pthread_mutex_lock(&ime_mu);
  for (int i = 0; i < IME_EDITORS; i++)
    if (ime_editors[i].p == p) kind = ime_editors[i].kind;
  if (ime_has(p)) a = ime_a, b = ime_b;
  pthread_mutex_unlock(&ime_mu);
  if (kind < 0 || kind >= (int)(sizeof types / sizeof *types)) kind = 0;
  OH_TextConfig_SetInputType(config, types[kind]);
  OH_TextConfig_SetEnterKeyType(config, kind == 1                ? IME_ENTER_KEY_SEARCH
                                        : kind == 2              ? IME_ENTER_KEY_GO
                                        : kind == 3 || kind == 7 ? IME_ENTER_KEY_DONE
                                                                 : IME_ENTER_KEY_UNSPECIFIED);
  OH_TextConfig_SetPreviewTextSupport(config, kind != IME_SECRET);
  OH_TextConfig_SetSelection(config, a, b);
}

static void ime_insert(InputMethod_TextEditorProxy *p, const char16_t *s, size_t n) {
  ime_push(p, 0, s, n, 0, 0);
}
static void ime_delete_some(InputMethod_TextEditorProxy *p, int before, int after) {
  if (before + after <= 0) return;
  event e = {.type = EV_DELETE, .a = before, .b = after, .tied = 1, .session = ime_session_of(p)};
  events_push(&e, 1);
}
static void ime_delete_after(InputMethod_TextEditorProxy *p, int32_t n) { ime_delete_some(p, 0, n); }
static void ime_delete_before(InputMethod_TextEditorProxy *p, int32_t n) { ime_delete_some(p, n, 0); }
static void ime_status(InputMethod_TextEditorProxy *p, InputMethod_KeyboardStatus s) {
  if (s == IME_KEYBOARD_STATUS_HIDE) ime_push(p, 7, NULL, 0, 0, 0);
}
static void ime_enter(InputMethod_TextEditorProxy *p, InputMethod_EnterKeyType k) {
  (void)k;
  ime_key(p, 7);
}
static void ime_move(InputMethod_TextEditorProxy *p, InputMethod_Direction d) {
  int code = d == IME_DIRECTION_LEFT ? 3 : d == IME_DIRECTION_RIGHT ? 4 : d == IME_DIRECTION_UP ? 5
             : d == IME_DIRECTION_DOWN ? 6 : 0;
  if (code) ime_key(p, code);
}
static void ime_select(InputMethod_TextEditorProxy *p, int32_t a, int32_t b) { ime_push(p, 3, NULL, 0, a, b); }
static void ime_extend(InputMethod_TextEditorProxy *p, InputMethod_ExtendAction a) {
  int code = a == IME_EXTEND_ACTION_SELECT_ALL ? 12 : a == IME_EXTEND_ACTION_COPY ? 13
             : a == IME_EXTEND_ACTION_CUT ? 14 : 0;
  if (code) ime_key(p, code);
}
// (a thread of the system's) What the field holds is answered as the system's own fields answer it (PostSyncTaskToUI in
// OpenHarmony's OnTextChangedListenerImpl): in the app's thread's turn, after all that came before, done and told, however
// long that takes. An answer from before it is a place in other words, and what is written there is written wrong. Only of
// a field the app has left is nothing more to come. The field `p` was given for as it was asked, which `p` may be given
// for no more once this returns.
static int ime_settled(const InputMethod_TextEditorProxy *p) {
  int session = ime_session_of(p);
  pthread_mutex_lock(&mu);
  if (app_runs && !pthread_equal(pthread_self(), app_thread)) {
    unsigned mine = ++n_asked;
    pthread_cond_signal(&cond);
    while ((int)(n_answered - mine) < 0 && session == session_now()) pthread_cond_wait(&answer_cond, &mu);
  }
  pthread_mutex_unlock(&mu);
  return session;
}
// (ime_mu held) the words kept are those of the field `p` was asked of, the app still at it
static int ime_still(const InputMethod_TextEditorProxy *p, int session) {
  return ime_has(p) && ime_of == session && session == session_now();
}

// The words beside the caret: of the field it was given for alone, none of a secret.
static void ime_beside(InputMethod_TextEditorProxy *p, int after, int32_t n, char16_t s[], size_t *len) {
  int session = ime_settled(p);
  pthread_mutex_lock(&ime_mu);
  int32_t from = after ? ime_b : ime_a > n ? ime_a - n : 0;
  int32_t k = after ? (ime_len - ime_b < n ? ime_len - ime_b : n) : ime_a - from;
  if (!ime_still(p, session) || !ime_words || k < 0) k = 0;
  if (k) memcpy(s, ime_words + from, (size_t)k * 2);
  pthread_mutex_unlock(&ime_mu);
  *len = (size_t)k;
}
static void ime_left(InputMethod_TextEditorProxy *p, int32_t n, char16_t s[], size_t *len) {
  ime_beside(p, 0, n, s, len);
}
static void ime_right(InputMethod_TextEditorProxy *p, int32_t n, char16_t s[], size_t *len) {
  ime_beside(p, 1, n, s, len);
}
static int32_t ime_index(InputMethod_TextEditorProxy *p) {
  int session = ime_settled(p);
  pthread_mutex_lock(&ime_mu);
  int32_t at = ime_still(p, session) ? ime_b : 0;
  pthread_mutex_unlock(&ime_mu);
  return at;
}
static int32_t ime_private(InputMethod_TextEditorProxy *p, InputMethod_PrivateCommand *c[], size_t n) {
  (void)p, (void)c, (void)n;
  return 0;
}
// The words being composed, shown in the field: in place of those shown before, or of the field's words from `a` to
// `b`, those shown counted in (-1: none said). What it comes to, the app's thread knows (ime_show_in).
static int32_t ime_preview(InputMethod_TextEditorProxy *p, const char16_t s[], size_t n, int32_t a, int32_t b) {
  text_event((event){.type = EV_PREVIEW, .a = a, .b = b, .tied = 1, .session = ime_session_of(p)},
             (const uint16_t *)s, n);
  return 0;
}
static void ime_preview_done(InputMethod_TextEditorProxy *p) {
  ime_push(p, 2, NULL, 0, 0, 0);
}

// (the app's thread) The field asked what it holds now, by its own account and not by what it was told: a press, the app
// and its most length change that too. It answers before this returns (mb_host_drive), its session first if it is
// another by now; no field holds nothing.
static void ime_ask(void) {
  field.n = field.a = field.b = field.at = field.shown_n = 0;
  tell_text(16, NULL, 0, 0, 0);
}

// (the answer: four numbers, each and a space, then the words shown)
static void ime_answered(moonbit_string_t text) {
  int32_t len = Moonbit_array_length(text), i = 0, v[4] = {0};
  for (int k = 0; k < 4; k++, i++)
    for (; i < len && text[i] != ' '; i++) v[k] = v[k] * 10 + (text[i] - '0');
  int32_t n = len > i ? len - i : 0;
  uint16_t *shown = realloc(field.shown, (size_t)n * 2 + 2);
  if (!shown) return;
  if (n) memcpy(shown, text + i, (size_t)n * 2);
  field.shown = shown, field.shown_n = n;
  field.n = v[0], field.a = v[1], field.b = v[2], field.at = v[3] < n ? v[3] : n;
}

// (the app's thread) The first `keep` of the words shown put in, the others gone, as one change of the field's words;
// what the app does by it, going to another field, heard of. 0 where it did: what was to follow is not for that one.
static int ime_put_in(int32_t keep) {
  int session = session_now();
  if (keep == field.shown_n) tell_text(2, NULL, 0, 0, 0);
  else if (keep) tell_text(0, field.shown, keep, 0, 0);
  else tell_text(1, NULL, 0, 0, 0);
  ime_ask();
  return session == session_now();
}

// (the app's thread) EV_PREVIEW, as the system's own fields take it: words for a range of the field's, those shown
// counted in, go there, the caret after them, and what is shown is then from there to the end of what was; the words
// before are put in. Without a range they go in place of what is shown, or picked.
static void ime_show_in(event *e) {
  int32_t a = e->a, b = e->b, n = field.shown_n, from = field.a, end = from + n;
  int ranged = a >= 0 && b >= a;
  int32_t rest = ranged && b >= from && b < end ? end - b : 0;
  uint16_t *words = malloc((size_t)(e->len + rest) * 2 + 2);
  if (!words) return;
  if (e->len) memcpy(words, e->s, (size_t)e->len * 2);
  if (rest) memcpy(words + e->len, field.shown + (n - rest), (size_t)rest * 2);
  if (ranged && !(n && a == from && b <= end)) {
    if (n) {
      // (put in: what is before the range, all of it where the range is elsewhere, none of the rest, which the field
      // would else hear of. The range is then said without what went)
      int32_t keep = b < from || a >= end ? n : a > from ? a - from : 0;
      if (!ime_put_in(keep)) goto over;
      if (b > end) b -= n - keep;
      else if (b > from + keep) b = from + keep;
    }
    tell_text(3, NULL, 0, a, b);
    ime_ask();
    if (e->session != session_now()) goto over;
  }
  // (what is picked goes first: a document else keeps it, what is shown beside it, until that is put in)
  if (field.a != field.b && (ranged || e->len)) {
    tell_text(0, NULL, 0, 0, 0);
    ime_ask();
    if (e->session != session_now() || !(e->len + rest)) goto over;
  }
  tell_text(1, words, e->len + rest, e->len, 0);
over:
  free(words);
}

static InputMethod_TextEditorProxy *ime_editor_next(void) {
  int i = ime_editor_at++ % IME_EDITORS;
  InputMethod_TextEditorProxy *p = ime_editors[i].p;
  if (!p) {
    p = OH_TextEditorProxy_Create();
    if (!p) return NULL;
    OH_TextEditorProxy_SetGetTextConfigFunc(p, ime_config);
    OH_TextEditorProxy_SetInsertTextFunc(p, ime_insert);
    OH_TextEditorProxy_SetDeleteForwardFunc(p, ime_delete_after);
    OH_TextEditorProxy_SetDeleteBackwardFunc(p, ime_delete_before);
    OH_TextEditorProxy_SetSendKeyboardStatusFunc(p, ime_status);
    OH_TextEditorProxy_SetSendEnterKeyFunc(p, ime_enter);
    OH_TextEditorProxy_SetMoveCursorFunc(p, ime_move);
    OH_TextEditorProxy_SetHandleSetSelectionFunc(p, ime_select);
    OH_TextEditorProxy_SetHandleExtendActionFunc(p, ime_extend);
    OH_TextEditorProxy_SetGetLeftTextOfCursorFunc(p, ime_left);
    OH_TextEditorProxy_SetGetRightTextOfCursorFunc(p, ime_right);
    OH_TextEditorProxy_SetGetTextIndexAtCursorFunc(p, ime_index);
    OH_TextEditorProxy_SetReceivePrivateCommandFunc(p, ime_private);
    OH_TextEditorProxy_SetSetPreviewTextFunc(p, ime_preview);
    OH_TextEditorProxy_SetFinishTextPreviewFunc(p, ime_preview_done);
  }
  pthread_mutex_lock(&ime_mu);
  ime_editors[i].p = p;
  ime_editors[i].session = session_now(), ime_editors[i].kind = ime_kind;
  pthread_mutex_unlock(&ime_mu);
  return p;
}

// (one attached already is let go of by the system as the next is, its keyboard staying up)
static void ime_attach(void) {
  InputMethod_TextEditorProxy *editor = ime_editor_next();
  if (!editor) return;
  InputMethod_AttachOptions *show = OH_AttachOptions_Create(true);
  int e = OH_InputMethodController_Attach(editor, show, &ime_proxy);
  if (e != IME_ERR_OK) {
    LOG("the input method was not attached (%{public}d)", e);
    ime_proxy = NULL;
  }
  ime_at_session = session_now(), ime_at_kind = ime_kind;
  OH_AttachOptions_Destroy(show);
}

static void ime_detach(void) {
  if (!ime_proxy) return;
  OH_InputMethodController_Detach(ime_proxy);
  ime_proxy = NULL;
}

// What the field takes, and which one it is: both said before mb_host_set_ime says its words, which then attaches anew.
void mb_host_ime_action(int32_t kind) {
  pthread_mutex_lock(&ime_mu);
  ime_kind = kind;
  pthread_mutex_unlock(&ime_mu);
}
void mb_host_ime_field_session(int32_t session) {
  pthread_mutex_lock(&mu);
  __atomic_store_n(&ime_session, session, __ATOMIC_RELAXED);
  // (who asks of the field left is not kept: ime_settled)
  pthread_cond_broadcast(&answer_cond);
  pthread_mutex_unlock(&mu);
}

// (the app's thread) The field's words without those composed, as the app told them last.
static struct {
  uint16_t *s;
  int32_t n, a, b;
} own;
static int ime_with_shown;  // (the app's thread) the system was told of words composed

// (the app's thread) What the system hears the field holds: its own words with those composed where they stand, and the
// caret in those; told so where that is not what it heard last.
static void ime_tell(int composed) {
  int secret = ime_kind == IME_SECRET;
  int32_t k = composed ? field.shown_n : 0, at = field.a < own.n ? field.a : own.n;
  int32_t n = own.n + k, lo = k ? at + field.at : own.a, hi = k ? lo : own.b;
  uint16_t *words = own.s && !secret ? malloc((size_t)n * 2 + 2) : NULL;
  if (words) {
    if (!k) at = own.n;
    memcpy(words, own.s, (size_t)at * 2);
    if (k) memcpy(words + at, field.shown, (size_t)k * 2);
    memcpy(words + at + k, own.s + at, (size_t)(own.n - at) * 2);
  }
  pthread_mutex_lock(&ime_mu);
  int same = words && ime_words && n == ime_len && lo == ime_a && hi == ime_b &&
             !memcmp(ime_words, words, (size_t)n * 2);
  uint16_t *was = ime_words;
  ime_words = words, ime_len = n, ime_a = lo, ime_b = hi;
  ime_of = session_now();
  pthread_mutex_unlock(&ime_mu);
  free(was);
  ime_with_shown = k > 0;
  // (`words` is freed by this thread alone)
  if (!same && words && ime_proxy && ime_at_session == session_now() && ime_at_kind == ime_kind)
    OH_InputMethodProxy_NotifySelectionChange(ime_proxy, (char16_t *)words, (size_t)n, lo, hi);
}

// (the app's thread, once what came is done) The field asked what it holds, and the system told, where that may have
// changed: by what came, by the app, or by a press while words are composed, which says nothing here where the field's
// own words stay the same.
static void ime_say(void) {
  if (!ime_owed && !ime_with_shown) return;
  ime_ask();
  ime_owed = 0;
  ime_tell(1);
}

// (the app's thread, what came done) The system told, and who asked up to `asked` answered by that.
static void ime_answer(unsigned asked) {
  int waited = asked != n_answered;  // (written by this thread alone)
  if (waited) ime_owed = 1;
  ime_say();
  if (!waited) return;
  pthread_mutex_lock(&mu);
  n_answered = asked;
  pthread_cond_broadcast(&answer_cond);
  pthread_mutex_unlock(&mu);
}

void mb_host_set_ime(int32_t active, double x, double y, double w, double h, moonbit_string_t text, int32_t a,
                     int32_t b) {
  (void)x, (void)y, (void)w, (void)h;
  int32_t n = active ? Moonbit_array_length(text) : 0;
  int32_t lo = a < b ? a : b, hi = a < b ? b : a;
  if (lo < 0) lo = 0;
  if (hi > n) hi = n;
  if (lo > hi) lo = hi;
  uint16_t *words = active && ime_kind != IME_SECRET ? malloc((size_t)n * 2 + 2) : NULL;
  if (words) memcpy(words, text, (size_t)n * 2);
  free(own.s);
  own.s = words, own.n = n, own.a = lo, own.b = hi;
  int another = !active || !ime_proxy || ime_at_session != session_now() || ime_at_kind != ime_kind;
  // (the same field's: told with what is composed in it, once the field has said that)
  ime_owed = 1;
  if (another) ime_tell(0);
  if (!active) ime_detach();
  else if (another) ime_attach();
}

void mb_host_ime_let_go(void) { ime_detach(); }

// ---- the clipboard: words put on it, and pasted ----

// Its words, as text pasted. The system gives them where the user pressed its own paste button (the shell's text menu
// has one) or the app holds ohos.permission.READ_PASTEBOARD, else nothing. `arg`: the session of the field they are for.
static void *paste_read(void *arg) {
  OH_Pasteboard *board = OH_Pasteboard_Create();
  OH_UdsPlainText *plain = OH_UdsPlainText_Create();
  int status = 0;
  OH_UdmfData *data = board && plain ? OH_Pasteboard_GetData(board, &status) : NULL;
  if (data && OH_UdmfData_GetPrimaryPlainText(data, plain) == 0) {
    const char *words = OH_UdsPlainText_GetContent(plain);
    event e = {.type = EV_PASTE, .tied = 1, .session = (int)(intptr_t)arg,
               .words = words && *words ? strdup(words) : NULL};
    if (e.words) events_push(&e, 1);
  } else {
    LOG("nothing pasted (%{public}d)", status);
  }
  if (data) OH_UdmfData_Destroy(data);
  if (plain) OH_UdsPlainText_Destroy(plain);
  if (board) OH_Pasteboard_Destroy(board);
  return NULL;
}

// (off the main thread: the words may be on their way from another device)
static void paste_begin(int session) {
  pthread_t t;
  if (pthread_create(&t, NULL, paste_read, (void *)(intptr_t)session) == 0) pthread_detach(t);
}

// The floating menu of a field's words is the shell's (Index.ets): told where they are, in pixels, what it offers, and
// what it says back with what is chosen (js_menu): the session of the field, and 1 where the words are no field's.
void mb_host_text_menu(int32_t shown, double x, double y, double w, double h, int32_t can) {
  char words[192] = "";
  int offers = can & 15;
  if (shown && offers)
    snprintf(words, sizeof words, "%.1f,%.1f,%.1f,%.1f,%d,%d,%d", x * frame_scale, y * frame_scale, w * frame_scale,
             h * frame_scale, offers, session_now(), can & 128 ? 1 : 0);
  shell_ask("menu", words);
}

// ---- what the app asks of the run and the machine ----

// (scripted runs: the GL context made anew, as when it is lost, 10; whether it has been since, 11)
int32_t mb_host_drive(int32_t kind, moonbit_string_t text) {
  if (kind == 15) {
    ime_answered(text);
    return 1;
  }
  if (kind == 10) {
    ctx_remade = 0, ctx_again = 1;
    mb_app_wake();
    return 1;
  }
  return kind == 11 ? ctx_remade : 0;
}

void mb_host_set_app_state(void (*f)(int32_t)) { state_cb = f; }
void mb_host_set_back(mb_back_fn f) { back_cb = f; }
int32_t mb_host_set_outside(void (*f)(int32_t, int32_t, int32_t)) {
  outside_cb = f;
  return 1;
}

// (keys as typed on a keyboard's own places: not told yet)
void mb_host_set_key_physical(void (*f)(int32_t, int32_t, int32_t, int32_t, int32_t, int32_t, int32_t)) { (void)f; }

// (a phone's ways, Android's: no platform of its own in @hostapi yet)
int32_t mb_host_platform(void) { return 2; }
double mb_host_now(void) { return mb_now_ms(); }

double mb_host_wall_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_REALTIME, &t);
  return (double)t.tv_sec * 1000.0 + (double)t.tv_nsec / 1e6;
}

int32_t mb_host_utc_offset_min(double at_ms_) {
  time_t s = (time_t)(at_ms_ / 1000.0);
  struct tm local;
  return localtime_r(&s, &local) ? (int32_t)(local.tm_gmtoff / 60) : 0;
}

static double usage_ms(int who) {
  struct rusage u;
  if (getrusage(who, &u) != 0) return -1.0;
  return (double)(u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000.0 +
         (double)(u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1000.0;
}
double mb_host_cpu_ms(void) { return usage_ms(RUSAGE_SELF); }
double mb_host_thread_cpu_ms(void) { return usage_ms(RUSAGE_THREAD); }

double mb_host_mem_bytes(void) {
  long pages = 0, resident = 0;
  FILE *f = fopen("/proc/self/statm", "r");
  if (!f) return 0;
  int n = fscanf(f, "%ld %ld", &pages, &resident);
  fclose(f);
  return n == 2 ? (double)resident * (double)sysconf(_SC_PAGESIZE) : 0;
}

void mb_host_log(moonbit_string_t s) {
  char *words = mb_ohos_utf8_of(s);
  if (words) LOG("%{public}s", words);
  free(words);
}

moonbit_string_t mb_host_env(moonbit_string_t name) {
  char *k = mb_ohos_utf8_of(name);
  const char *v = k ? invar_getenv(k) : NULL;
  free(k);
  return post_string(v ? v : "", v ? strlen(v) : 0);
}

void mb_host_exit(int32_t code) {
  if (!shell_ask("exit", "")) _exit(code);
}

// ---- the shell's module (`import invar from 'libinvar_app.so'`) ----

static char *js_string(napi_env env, napi_value v) {
  size_t n = 0;
  if (napi_get_value_string_utf8(env, v, NULL, 0, &n) != napi_ok) return NULL;
  char *s = malloc(n + 1);
  if (s && napi_get_value_string_utf8(env, v, s, n + 1, &n) != napi_ok) s[0] = 0;
  return s;
}

static int js_args(napi_env env, napi_callback_info info, napi_value *args, size_t want) {
  size_t n = want;
  return napi_get_cb_info(env, info, &n, args, NULL, NULL) == napi_ok && n >= want;
}

#include "ohos_bridge_napi.h"

// start(files, cache, languages, version, tell): once, before the page is loaded; `tell(what, words)` is what the
// shell does for the app
static napi_value js_start(napi_env env, napi_callback_info info) {
  napi_value v[5], name;
  if (shell_fn || !js_args(env, info, v, 5)) return NULL;
  files_dir = js_string(env, v[0]);
  cache_dir = js_string(env, v[1]);
  languages = js_string(env, v[2]);
  version_name = js_string(env, v[3]);
  if (files_dir) setenv("HOME", files_dir, 0);
  if (cache_dir) setenv("TMPDIR", cache_dir, 0);
  napi_create_string_utf8(env, "invar", NAPI_AUTO_LENGTH, &name);
  napi_create_threadsafe_function(env, v[4], NULL, name, 0, 1, NULL, NULL, NULL, shell_js, &shell_fn);
  return NULL;
}

// device(density, dark, fontScale, refreshRate): as it starts and as any of them changes
static napi_value js_device(napi_env env, napi_callback_info info) {
  napi_value v[4];
  size_t n = 4;
  if (napi_get_cb_info(env, info, &n, v, NULL, NULL) != napi_ok || n < 3) return NULL;
  int32_t hz = 0;
  if (n >= 4) napi_get_value_int32(env, v[3], &hz);
  double scale = 0, font = 0;
  bool dark = false;
  napi_get_value_double(env, v[0], &scale);
  napi_get_value_bool(env, v[1], &dark);
  napi_get_value_double(env, v[2], &font);
  pthread_mutex_lock(&mu);
  int rate = hz > 0 ? hz : 0;
  int rate_changed = display_rate != rate;
  display_rate = rate;
  OhosAppearance old = {density, font_scale, mb_host_system_dark()};
  OhosAppearance next = {scale > 0 ? scale : density, font > 0 ? font : font_scale, dark};
  int redraw = oh_device_redraw(device_told, old, next);
  device_told = 1;
  if (redraw) {
    __atomic_store_n(&system_dark, next.dark, __ATOMIC_RELAXED);
    if (density != next.density) density = next.density, surface_gen++;
    font_scale = next.font;
    want_frame = 1;
  }
  if (redraw || rate_changed) pthread_cond_signal(&cond);
  pthread_mutex_unlock(&mu);
  return NULL;
}

static napi_value js_hardware(napi_env env, napi_callback_info info) {
  napi_value v[3];
  bool sensor, upright;
  double radius;
  if (!js_args(env, info, v, 3) || napi_get_value_bool(env, v[0], &sensor) != napi_ok ||
      napi_get_value_bool(env, v[1], &upright) != napi_ok || napi_get_value_double(env, v[2], &radius) != napi_ok)
    return NULL;
  pthread_mutex_lock(&mu);
  has_tilt = sensor;
  if (!sensor && tilt.state != OH_TILT_OFF) oh_tilt_reset(&tilt, OH_TILT_OFF);
  phone = upright;
  double before = window_radius;
  window_radius = oh_window_radius(radius);
  int changed = window_radius != before;
  pthread_mutex_unlock(&mu);
  if (changed) mb_app_wake();
  return NULL;
}

static napi_value js_tilt(napi_env env, napi_callback_info info) {
  napi_value v[6];
  int32_t gen, state;
  double q[4];
  if (!js_args(env, info, v, 6) || napi_get_value_int32(env, v[0], &gen) != napi_ok ||
      napi_get_value_int32(env, v[1], &state) != napi_ok) return NULL;
  for (int i = 0; i < 4; i++)
    if (napi_get_value_double(env, v[i + 2], &q[i]) != napi_ok) return NULL;
  pthread_mutex_lock(&mu);
  int changed = oh_tilt_update(&tilt, gen, state, q[0], q[1], q[2], q[3]);
  pthread_mutex_unlock(&mu);
  if (changed) mb_app_wake();
  return NULL;
}

// state(n): the app in front or not (@hostapi.set_app_state's)
static napi_value js_state(napi_env env, napi_callback_info info) {
  napi_value v[1];
  int32_t n = 0;
  if (!js_args(env, info, v, 1)) return NULL;
  napi_get_value_int32(env, v[0], &n);
  pthread_mutex_lock(&mu);
  shown = n & 1;
  pthread_mutex_unlock(&mu);
  event e = {.type = EV_STATE, .a = n};
  events_push(&e, 1);
  return NULL;
}

// back(): the system's back; whether the app takes it (else the shell leaves the app)
static napi_value js_back(napi_env env, napi_callback_info info) {
  (void)info;
  pthread_mutex_lock(&mu);
  int takes = back_wanted;
  pthread_mutex_unlock(&mu);
  if (takes) {
    event e = {.type = EV_BACK};
    events_push(&e, 1);
  }
  napi_value out;
  napi_get_boolean(env, takes, &out);
  return out;
}

// post(channel, json): what the system says between frames, for the app's handler of that channel
static napi_value js_post(napi_env env, napi_callback_info info) {
  napi_value v[2];
  if (!js_args(env, info, v, 2)) return NULL;
  char *channel = js_string(env, v[0]), *json = js_string(env, v[1]);
  if (channel && json) mb_post(channel, json, strlen(json), NULL, 0);
  free(channel);
  free(json);
  return NULL;
}

// menu(what, session, plain): chosen in the text menu told with these last two: 0 paste, else the key it is (12 select
// all, 13 copy, 14 cut), of words that are no field's as text of kind 13. Nothing once another field has the focus.
static napi_value js_menu(napi_env env, napi_callback_info info) {
  napi_value v[3];
  int32_t what = 0, session = 0, plain = 0;
  if (!js_args(env, info, v, 3)) return NULL;
  napi_get_value_int32(env, v[0], &what);
  napi_get_value_int32(env, v[1], &session);
  napi_get_value_int32(env, v[2], &plain);
  if (!what) {
    paste_begin(session);
    return NULL;
  }
  event e = {.type = plain ? EV_TEXT : EV_KEY, .a = plain ? 13 : what, .b = plain ? what : 0,
             .tied = 1, .session = session};
  events_push(&e, 1);
  return NULL;
}

static napi_value module_init(napi_env env, napi_value exports) {
  static const napi_property_descriptor calls[] = {
      {"start", NULL, js_start, NULL, NULL, NULL, napi_default, NULL},
      {"hardware", NULL, js_hardware, NULL, NULL, NULL, napi_default, NULL},
      {"tilt", NULL, js_tilt, NULL, NULL, NULL, napi_default, NULL},
      {"device", NULL, js_device, NULL, NULL, NULL, napi_default, NULL},
      {"state", NULL, js_state, NULL, NULL, NULL, napi_default, NULL},
      {"back", NULL, js_back, NULL, NULL, NULL, napi_default, NULL},
      {"menu", NULL, js_menu, NULL, NULL, NULL, napi_default, NULL},
      {"post", NULL, js_post, NULL, NULL, NULL, napi_default, NULL},
  };
  bridge_exports(env, exports);
  napi_define_properties(env, exports, sizeof calls / sizeof *calls, calls);
  mb_ohos_system_init(env, exports);
  // (asked for again as the page's XComponent is made, which hands itself over here)
  napi_value held = NULL;
  OH_NativeXComponent *c = NULL;
  if (napi_get_named_property(env, exports, OH_NATIVE_XCOMPONENT_OBJ, &held) != napi_ok || !held ||
      napi_unwrap(env, held, (void **)&c) != napi_ok || !c)
    return exports;
  static OH_NativeXComponent_Callback on = {on_surface, on_surface, on_surface_gone, on_touch};
  OH_NativeXComponent_RegisterCallback(c, &on);
  OH_NativeXComponent_RegisterKeyEventCallbackWithResult(c, on_key);
  OH_NativeXComponent_RegisterBlurEventCallback(c, on_blur);
  static OH_NativeXComponent_MouseEvent_Callback mouse = {on_mouse, on_hover};
  OH_NativeXComponent_RegisterMouseEventCallback(c, &mouse);
  OH_NativeXComponent_RegisterUIInputEventCallback(c, on_axis, ARKUI_UIINPUTEVENT_TYPE_AXIS);
  return exports;
}

static napi_module module = {.nm_version = 1, .nm_register_func = module_init, .nm_modname = "invar_app"};

__attribute__((constructor)) static void module_register(void) {
  pthread_condattr_t at;
  pthread_condattr_init(&at);
  pthread_condattr_setclock(&at, CLOCK_MONOTONIC);
  pthread_cond_init(&cond, &at);
  pthread_condattr_destroy(&at);
  pthread_cond_init(&gone_cond, NULL);
  napi_module_register(&module);
}
