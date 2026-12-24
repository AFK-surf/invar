// Included by gles_render.h. Only the rendering thread owns these tables and GL names.
#include "gl_aside.h"
#include "gpu3d_exec.h"

static mb_gpu3d_exec gl3d;
static EGLContext gl3d_context;
static mb_gpu3d_id_map gl3d_mips, gl3d_warnings;
static int gl3d_top_count;
#ifdef MB_GL3D_ASYNC
// the pipelines started whose end the app's thread was not told yet
static int32_t *gl3d_started;
static size_t gl3d_started_n, gl3d_started_cap;
#endif
#ifndef MB_GL3D_WAKE
void mb_host_wake_now(void);
#define MB_GL3D_WAKE mb_host_wake_now
#endif
#ifdef MB_GL3D_SYNC
static atomic_int gl3d_cached_caps;
static pthread_mutex_t gl3d_pending_mu = PTHREAD_MUTEX_INITIALIZER;
#define GL3D_CLEAR_CAPS() atomic_store(&gl3d_cached_caps, 0)
#define GL3D_PEND_LOCK() pthread_mutex_lock(&gl3d_pending_mu)
#define GL3D_PEND_UNLOCK() pthread_mutex_unlock(&gl3d_pending_mu)
#else
#define GL3D_CLEAR_CAPS() ((void)0)
#define GL3D_PEND_LOCK() ((void)0)
#define GL3D_PEND_UNLOCK() ((void)0)
#endif
static _Thread_local int32_t gl3d_last_err;

static void gl3d_rows(MBOffLayer *l, int top) {
  if (l->top_down == top) return;
  int tid = MB_LAYER_TEX + l->id;
#ifdef MB_GL3D_SYNC
  // Frames taken before the first layer still have their original UVs.
  if (kept_layer_uvs_flipped)
#endif
  {
    if (fbuf && (kept_scan_flags & MB_SCAN_POS_TEX)) flip_layer_instances(fbuf, kept_count, tid);
  }
#ifdef MB_FLIP_OTHER_WINDOWS
  MB_FLIP_OTHER_WINDOWS(tid);
#endif
  gl3d_top_count += top - l->top_down;
  l->top_down = top;
}

static int gl_layer_flip(int tid) {
  if (tid <= MB_LAYER_TEX) return 0;
  if (!gl3d_top_count) return 1;
  MBOffLayer *l = gl_layer_find(tid - MB_LAYER_TEX);
  return !l || !l->top_down;
}

static void gl3d_layer_written_2d(MBOffLayer *l) {
  if (!l->top_down) return;
  gl3d_rows(l, 0);
  mb_gpu3d_exec_invalidate_layer(&gl3d, l->id);
}

// ---- Pipelines compiled aside ----
// One thread, in a context of its own that shares the objects of the one that draws, one batch after the other: some
// drivers compile for one context of a share group at a time anyway. Made with the first pipeline.

typedef struct gl3d_work {
  struct gl3d_work *next;
  void (*fn)(void *arg);
  void *arg;
  int64_t job;
} gl3d_work;

typedef struct {
  pthread_mutex_t mu;
  pthread_cond_t cv;
  // (under mu)
  gl3d_work *first, **last;
  int64_t running;
  int end;
  int up;  // 1: its context is current. -1: it cannot be, and the thread ends
  void (*drop)(int64_t job);
  EGLDisplay dpy;
  EGLContext ctx, share;
  EGLSurface surf;
} gl3d_worker;

static gl3d_worker *gl3d_aside;
static int gl3d_aside_tried;  // for this device

static void gl3d_worker_run(void *arg) {
  gl3d_worker *w = (gl3d_worker *)arg;
  eglBindAPI(EGL_OPENGL_ES_API);
  int up = eglMakeCurrent(w->dpy, w->surf, w->surf, w->ctx);
  if (!up) LOG("3D pipelines: no context to compile in (0x%x)", eglGetError());
  pthread_mutex_lock(&w->mu);
  w->up = up ? 1 : -1;
  pthread_cond_signal(&w->cv);
  while (up) {
    while (!w->first && !w->end) pthread_cond_wait(&w->cv, &w->mu);
    gl3d_work *it = w->first;
    if (!it) break;
    // (every one is run, one dropped too: it returns at once, and lets go of what it holds)
    w->first = it->next;
    if (!w->first) w->last = &w->first;
    w->running = it->job;
    pthread_mutex_unlock(&w->mu);
    it->fn(it->arg);
    free(it);
    pthread_mutex_lock(&w->mu);
    w->running = 0;
  }
  pthread_mutex_unlock(&w->mu);
  eglMakeCurrent(w->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (w->surf != EGL_NO_SURFACE) eglDestroySurface(w->dpy, w->surf);
  eglDestroyContext(w->dpy, w->ctx);
  eglReleaseThread();
}

// (any thread) nothing more is wanted of it: the process exits
static void gl3d_worker_stop(void *arg) {
  gl3d_worker *w = (gl3d_worker *)arg;
  pthread_mutex_lock(&w->mu);
  w->end = 1;
  if (w->running) w->drop(w->running);
  for (gl3d_work *it = w->first; it; it = it->next) w->drop(it->job);
  pthread_cond_signal(&w->cv);
  pthread_mutex_unlock(&w->mu);
}

static int gl3d_spawn(void (*fn)(void *), void *arg) {
  gl3d_worker *w = gl3d_aside;
  gl3d_work *it = w ? (gl3d_work *)malloc(sizeof *it) : NULL;
  if (!it) return 0;
  *it = (gl3d_work){.fn = fn, .arg = arg, .job = ((const mb_gpu3d_run *)arg)->job};
  pthread_mutex_lock(&w->mu);
  int ok = !w->end;
  if (ok) {
    *w->last = it;
    w->last = &it->next;
    pthread_cond_signal(&w->cv);
  }
  pthread_mutex_unlock(&w->mu);
  if (!ok) free(it);
  return ok;
}

static void gl3d_say(const char *line) { LOG("%s", line); }

// The worker of a context that is gone, or going: it ends by itself, its jobs let go of already.
static void gl3d_worker_leave(void) {
  gl3d.ways = (mb_gpu3d_ways){0};
  gl3d_aside_tried = 0;
  gl3d_worker *w = gl3d_aside;
  gl3d_aside = NULL;
  if (!w) return;
  pthread_mutex_lock(&w->mu);
  w->end = 1;
  pthread_cond_signal(&w->cv);
  pthread_mutex_unlock(&w->mu);
}

// Makes the worker, in the context that draws. Where it has none (the driver makes no second context, or none that is
// current without a window or on another thread), pipelines are compiled by the calling thread, as they are for a picture
// (film).
static void gl3d_worker_make(void) {
  EGLContext share = eglGetCurrentContext();
  if (gl3d_aside && gl3d_aside->share != share) gl3d_worker_leave();
  if (gl3d_aside_tried) return;
  gl3d_aside_tried = 1;
  if (!mb_gpu3d_api_has_jobs(gl3d.api)) return;
  EGLDisplay dpy = eglGetCurrentDisplay();
  EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
  EGLConfig cfg = (EGLConfig)0;  // (a context made with no config: EGL_NO_CONFIG_KHR)
  EGLint config_id = 0, n = 0;
  if (eglQueryContext(dpy, share, EGL_CONFIG_ID, &config_id) && config_id) {
    const EGLint pick[] = {EGL_CONFIG_ID, config_id, EGL_NONE};
    if (!eglChooseConfig(dpy, pick, &cfg, 1, &n) || n < 1) cfg = (EGLConfig)0;
  }
  const EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  EGLContext ctx = eglCreateContext(dpy, cfg, share, attrs);
  EGLSurface surf = EGL_NO_SURFACE;
  int ok = ctx != EGL_NO_CONTEXT;
  // (tried here, where another way is still open: the thread that draws has its own back at once)
  if (ok && !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
    const EGLint one[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    surf = cfg ? eglCreatePbufferSurface(dpy, cfg, one) : EGL_NO_SURFACE;
    ok = surf != EGL_NO_SURFACE && eglMakeCurrent(dpy, surf, surf, ctx);
  }
  EGLint why = ok ? EGL_SUCCESS : eglGetError();
  if (eglGetCurrentContext() != share && !eglMakeCurrent(dpy, draw, read, share)) {
    LOG("Failed to restore EGL context after making another");
    ok = 0;
  }
  gl3d_worker *w = ok ? (gl3d_worker *)calloc(1, sizeof *w) : NULL;
  if (w) {
    pthread_mutex_init(&w->mu, NULL);
    pthread_cond_init(&w->cv, NULL);
    w->last = &w->first;
    w->drop = gl3d.api->pipeline_job_drop;
    w->dpy = dpy, w->ctx = ctx, w->share = share, w->surf = surf;
    if (gl_aside_start(gl3d_worker_run, gl3d_worker_stop, w)) {
      pthread_mutex_lock(&w->mu);
      while (!w->up) pthread_cond_wait(&w->cv, &w->mu);
      int up = w->up > 0;
      pthread_mutex_unlock(&w->mu);
      if (up) {
        gl3d_aside = w;
        gl3d.ways = (mb_gpu3d_ways){gl3d_spawn, MB_GL3D_WAKE, gl3d_say};
      } else {
        LOG("3D pipelines are compiled by the thread that draws");
      }
      return;  // (its thread lets go of the context)
    }
    free(w);
  }
  if (surf != EGL_NO_SURFACE) eglDestroySurface(dpy, surf);
  if (ctx != EGL_NO_CONTEXT) eglDestroyContext(dpy, ctx);
  LOG("3D pipelines are compiled by the thread that draws (0x%x)", why);
}

static void gl3d_reset(int lost) {
  mb_gpu3d_exec_reset(&gl3d);
  if (lost) gl3d_worker_leave();
  gl3d_aside_tried = gl3d_aside != NULL;
  if (!lost) {
    for (size_t i = 0; i < gl3d_mips.cap; i++) {
      if (gl3d_mips.slots[i].state != 1) continue;
      GLuint name = (GLuint)gl3d_mips.slots[i].val;
      glDeleteTextures(1, &name);
    }
  }
  mb_gpu3d_map_free(&gl3d_mips);
  mb_gpu3d_map_free(&gl3d_warnings);
  gl3d_context = EGL_NO_CONTEXT;
}

static void gl3d_lost(void) {
  GL3D_CLEAR_CAPS();
  gl3d_top_count = 0;
  if (!gl3d.dev) {
    gl3d_worker_leave();
    return;
  }
  // device_close releases CPU handles without issuing GL deletes on a different context.
  // If EGL recycled the context pointer, temporarily unbind it to force the same path.
  EGLContext ctx = eglGetCurrentContext();
  if (ctx != gl3d_context) {
    gl3d_reset(1);
    return;
  }
  EGLDisplay dpy = eglGetCurrentDisplay();
  EGLSurface draw = eglGetCurrentSurface(EGL_DRAW), read = eglGetCurrentSurface(EGL_READ);
  if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT)) {
    // Never let the stale device operate on the new namespace.
    gl3d.dev = 0;
    gl3d_reset(1);
    return;
  }
  gl3d_reset(1);
  if (!eglMakeCurrent(dpy, draw, read, ctx)) LOG("Failed to restore EGL context after loss");
}

static mb_gpu3d_host_texture gl3d_texture(GLuint name, int w, int h, int fmt, int levels) {
  return (mb_gpu3d_host_texture){sizeof(mb_gpu3d_host_texture), (void *)(uintptr_t)name, w, h, fmt, levels};
}

static mb_gpu3d_host_texture gl3d_color(const MBOffLayer *l) {
  return gl3d_texture(l->tex, l->pw, l->ph, l->is_f16 ? MB_GPU3D_FMT_RGBA16_FLOAT : MB_GPU3D_FMT_RGBA8_UNORM,
                      l->mipmaps ? mb_gpu3d_mip_count(l->pw, l->ph) : 1);
}

static void gl3d_dispose(MBOffLayer *l) {
  if (l->fb) glDeleteFramebuffers(1, &l->fb);
  if (l->tex) glDeleteTextures(1, &l->tex);
}

// Allocate before replacing. A row conversion blits in the same context and never maps pixels.
static int gl3d_alloc(MBOffLayer *dst, const MBOffLayer *src) {
  GLint read, draw, tex;
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &read);
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &draw);
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
  gl_drain_errors();
  int w = dst->pw, h = dst->ph;
  glGenTextures(1, &dst->tex);
  glGenFramebuffers(1, &dst->fb);
  if (!dst->tex || !dst->fb) goto fail;
  glBindTexture(GL_TEXTURE_2D, dst->tex);
  glTexStorage2D(GL_TEXTURE_2D, gl3d_color(dst).levels, dst->is_f16 ? GL_RGBA16F : GL_RGBA8, w, h);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, dst->mipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  gl_bind_fb(GL_DRAW_FRAMEBUFFER, dst->fb);
  glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, dst->tex, 0);
  int ok = glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  if (ok && src) {
    GLboolean scissor = glIsEnabled(GL_SCISSOR_TEST);
    glDisable(GL_SCISSOR_TEST);
    gl_bind_fb(GL_READ_FRAMEBUFFER, src->fb);
    glBlitFramebuffer(0, 0, w, h, 0, h, w, 0, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    if (dst->mipmaps) glGenerateMipmap(GL_TEXTURE_2D);
  }
  gl_bind_fb(GL_READ_FRAMEBUFFER, (GLuint)read);
  gl_bind_fb(GL_DRAW_FRAMEBUFFER, (GLuint)draw);
  glBindTexture(GL_TEXTURE_2D, (GLuint)tex);
  if (ok && glGetError() == GL_NO_ERROR) return 1;
fail:
  gl3d_dispose(dst);
  gl_drain_errors();
  return 0;
}

static void gl3d_commit(MBOffLayer *l, MBOffLayer next) {
  if (!l->id) l->id = next.id;
  gl3d_rows(l, next.top_down);
  gl3d_dispose(l);
  *l = next;
  layer_changed(l->id);
}

static int gl3d_orient(MBOffLayer *l, int top) {
  if (l->top_down == top) return 1;
  MBOffLayer next = *l;
  next.fb = next.tex = 0;
  next.top_down = top;
  if (!gl3d_alloc(&next, l)) return 0;
  mb_gpu3d_exec_invalidate_layer(&gl3d, l->id);
  gl3d_commit(l, next);
  return 1;
}

static int gl3d_lookup(void *ctx, int32_t tid, mb_gpu3d_host_texture *out) {
  (void)ctx;
  if (tid <= 0 || tid >= MB_LAYER_DEPTH_TEX) return 0;
  if (tid > MB_LAYER_TEX) {
    MBOffLayer *l = gl_layer_find(tid - MB_LAYER_TEX);
    if (!l || !l->tex || !gl3d_orient(l, 1)) return 0;
    *out = gl3d_color(l);
    return 1;
  }
#ifdef MB_GL3D_IMAGE_DIMS
  int iw = 0, ih = 0;
  if (tid >= MB_STREAM_TEX || !MB_GL3D_IMAGE_DIMS(tid, &iw, &ih)) return 0;
  GLuint name = image_tex(tid);
  if (!name) return 0;
  *out = gl3d_texture(name, iw, ih, MB_GPU3D_FMT_RGBA8_UNORM, image_mips(tid));
  return 1;
#elif defined(MB_GL3D_IMAGES)
  extern int32_t mb_host_image_info(int32_t, double *);
  double dims[4];
  if (tid >= MB_STREAM_TEX || mb_host_image_info(tid, dims) != 1) return 0;
  GLuint name = image_tex(tid);
  if (!name) return 0;
  *out = gl3d_texture(name, (int)dims[0], (int)dims[1], MB_GPU3D_FMT_RGBA8_UNORM, image_mips(tid));
  return 1;
#else
  return 0;
#endif
}

// Whether there is a texture `tid`, with nothing done to it as `gl3d_lookup` may.
static int gl3d_there(void *ctx, int32_t tid, mb_gpu3d_host_texture *out) {
  (void)ctx, (void)out;
  if (tid <= 0 || tid >= MB_LAYER_DEPTH_TEX) return 0;
  if (tid > MB_LAYER_TEX) {
    MBOffLayer *l = gl_layer_find(tid - MB_LAYER_TEX);
    return l && l->tex;
  }
#ifdef MB_GL3D_IMAGE_DIMS
  int iw = 0, ih = 0;
  return tid < MB_STREAM_TEX && MB_GL3D_IMAGE_DIMS(tid, &iw, &ih);
#elif defined(MB_GL3D_IMAGES)
  extern int32_t mb_host_image_info(int32_t, double *);
  double dims[4];
  return tid < MB_STREAM_TEX && mb_host_image_info(tid, dims) == 1;
#else
  return 0;
#endif
}

// `waits`: set for a pass refused only because its pipelines are still compiling.
static int gl3d_pass(int id, int w, int h, int flags, const uint8_t *data, int64_t len, int *waits) {
  if (id <= 0 || id >= MB_LAYER_DEPTH_TEX - MB_LAYER_TEX || w <= 0 || h <= 0 ||
      w > gl3d.caps.max_texture_dim || h > gl3d.caps.max_texture_dim || (flags & ~15)) return 0;
  int depth = flags & MB_GPU3D_TARGET_DEPTH ? MB_GPU3D_FMT_DEPTH24_STENCIL8 : MB_GPU3D_FMT_NONE;
  int samples = flags & MB_GPU3D_TARGET_MSAA_4X ? 4 : 1;
  int st = mb_gpu3d_exec_pass_waits(&gl3d, data, len, w, h, depth, samples, MB_LAYER_TEX + id, gl3d_there, NULL);
  if (st) {
    *waits = st > 0;
    return 0;
  }
  int has_clear = 0;
  if (!mb_gpu3d_pass_scan(data, len, w, h, depth, samples, MB_LAYER_TEX + id, &has_clear, NULL, NULL)) return 0;
  int f16 = !!(flags & MB_GPU3D_TARGET_FLOAT16);
  int mips = (flags & MB_GPU3D_TARGET_MIPMAPS) && (w > 1 || h > 1);
  MBOffLayer *l = gl_layer_find(id);
  if (!l && gl_layers_n == gl_layers_cap) {
    int cap = gl_layers_cap ? gl_layers_cap * 2 : 16;
    MBOffLayer *grown = realloc(gl_layers, (size_t)cap * sizeof *grown);
    if (!grown) return 0;
    gl_layers = grown;
    gl_layers_cap = cap;
  }
  int fresh = !l || !l->fb || l->pw != w || l->ph != h || l->is_f16 != f16 || l->mipmaps != mips;
  MBOffLayer next = {.id=id, .pw=w, .ph=h, .is_f16=f16, .mipmaps=mips, .top_down=1};
  if (fresh) {
    if (!gl3d_alloc(&next, NULL)) return 0;
  } else if (!has_clear && !gl3d_orient(l, 1)) return 0;
  MBOffLayer *dst = fresh ? &next : l;
  mb_gpu3d_host_texture target = gl3d_color(dst);
  int ok = mb_gpu3d_exec_pass(&gl3d, id, &target, fresh, depth, samples, data, len, gl3d_lookup, NULL, NULL);
  if (ok && mips) {
    GLint prev;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &prev);
    glBindTexture(GL_TEXTURE_2D, dst->tex);
    glGenerateMipmap(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, (GLuint)prev);
    ok = glGetError() == GL_NO_ERROR;
  }
  if (!ok) {
    mb_gpu3d_exec_invalidate_layer(&gl3d, id);
    if (fresh) gl3d_dispose(&next);
    else layer_changed(id); // (drawn into in part perhaps)
    return 0;
  }
  if (fresh) {
    if (!l) {
      l = &gl_layers[gl_layers_n++];
      *l = (MBOffLayer){0};
    }
    gl3d_commit(l, next);
  } else {
    gl3d_rows(l, 1);
    layer_changed(id);
  }
  return 1;
}

static void gl3d_drop_mips(int id) {
  GLuint name = (GLuint)mb_gpu3d_map_del(&gl3d_mips, id);
  if (name) glDeleteTextures(1, &name);
}

// The adopted backend borrows the complete mip chain. Use the same CPU filter as
// Metal and D3D11 so sRGB and half float textures work without filter extensions.
static int gl3d_upload(int id, int w, int h, int fmt, int mips, const uint8_t *data, int64_t len) {
  if (!mb_gpu3d_validate_texture_args(&gl3d, id, w, h, fmt, mips, data, len)) return 0;
  if (!mips) {
    if (!mb_gpu3d_exec_texture_create(&gl3d, id, w, h, fmt, 0, data, len)) return 0;
    gl3d_drop_mips(id);
    return 1;
  }
  GLenum internal, channels = GL_RGBA, type = GL_UNSIGNED_BYTE;
  switch (fmt) {
    case MB_GPU3D_FMT_RGBA8_UNORM: internal = GL_RGBA8; break;
    case MB_GPU3D_FMT_RGBA8_UNORM_SRGB: internal = GL_SRGB8_ALPHA8; break;
    case MB_GPU3D_FMT_RG16_FLOAT: internal = GL_RG16F; type = GL_HALF_FLOAT; channels = GL_RG; break;
    case MB_GPU3D_FMT_RGBA16_FLOAT: internal = GL_RGBA16F; type = GL_HALF_FLOAT; break;
    default: return 0;
  }
  GLint tex, pbo, unpack[4];
  const GLenum params[] = {GL_UNPACK_ALIGNMENT, GL_UNPACK_ROW_LENGTH, GL_UNPACK_SKIP_ROWS, GL_UNPACK_SKIP_PIXELS};
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
  glGetIntegerv(GL_PIXEL_UNPACK_BUFFER_BINDING, &pbo);
  for (int i = 0; i < 4; i++) {
    glGetIntegerv(params[i], &unpack[i]);
    glPixelStorei(params[i], i ? 0 : 1);
  }
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
  GLuint name = 0;
  gl_drain_errors();
  glGenTextures(1, &name);
  int levels = mb_gpu3d_mip_count(w, h);
  int ok = name != 0;
  if (ok) {
    glBindTexture(GL_TEXTURE_2D, name);
    glTexStorage2D(GL_TEXTURE_2D, levels, internal, w, h);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, channels, type, data);
    int cw = w, ch = h;
    uint8_t *prev = NULL;
    for (int lv = 1; lv < levels; lv++) {
      int dw = cw > 1 ? cw / 2 : 1, dh = ch > 1 ? ch / 2 : 1;
      uint8_t *next = malloc((size_t)dw * dh * mb_gpu3d_tex_fmt_bpp(fmt));
      ok = next && mb_gpu3d_downsample_mip(fmt, prev ? prev : data, cw, ch, next, dw, dh);
      free(prev);
      prev = next;
      if (!ok) break;
      glTexSubImage2D(GL_TEXTURE_2D, lv, 0, 0, dw, dh, channels, type, next);
      cw = dw;
      ch = dh;
    }
    free(prev);
  }
  glBindTexture(GL_TEXTURE_2D, (GLuint)tex);
  glBindBuffer(GL_PIXEL_UNPACK_BUFFER, (GLuint)pbo);
  for (int i = 0; i < 4; i++) glPixelStorei(params[i], unpack[i]);
  mb_gpu3d_host_texture desc = gl3d_texture(name, w, h, fmt, levels);
  int64_t old = 0;
  if (glGetError() != GL_NO_ERROR || !ok || !mb_gpu3d_map_set(&gl3d_mips, id, name, &old)) goto fail;
  if (!mb_gpu3d_exec_texture_wrap_owned(&gl3d, id, &desc)) {
    // An existing key cannot require another growth after the successful insertion above.
    if (old) mb_gpu3d_map_set(&gl3d_mips, id, old, NULL);
    else mb_gpu3d_map_del(&gl3d_mips, id);
    goto fail;
  }
  if (old) {
    GLuint retired = (GLuint)old;
    glDeleteTextures(1, &retired);
  }
  return 1;
fail:
  if (name) glDeleteTextures(1, &name);
  gl_drain_errors();
  return 0;
}

// Synchronous requests borrow caller memory only until gl_sync returns. Only
// destruction (kind and id, never pointers) can outlive a missing surface.
typedef enum {
  G3_CAPS, G3_NAME, G3_STATUS, G3_BUFFER, G3_UPDATE, G3_TEXTURE, G3_SAMPLER, G3_PIPE, G3_BATCH, G3_PASS,
  G3_COUNTS, G3_MEMORY, G3_DROP_BUFFER, G3_DROP_TEXTURE, G3_DROP_SAMPLER, G3_DROP_PIPE, G3_RESET
} GL3DOp;

typedef struct {
  GL3DOp op;
  int id, w, h, fmt, mips, usage;
  int flags;  // of a pass; 1 for G3_PIPE and G3_BATCH: compiled aside
  int wrap_s, wrap_t, mag, min_filter, cmp;
  const int32_t *ids;
  const uint8_t *data;
  int64_t offset, len;
  void *out;
  int waits;  // said of a pass: refused only for its pipelines, no error
} GL3DRequest;

static const mb_gpu3d_host_api *gl3d_api;
static const mb_gpu3d_host_api *gl3d_api_load(void) {
#ifdef MB_GL3D_SYNC
  return __atomic_load_n(&gl3d_api, __ATOMIC_ACQUIRE);
#else
  return gl3d_api;
#endif
}

static void gl3d_api_store(const mb_gpu3d_host_api *api) {
#ifdef MB_GL3D_SYNC
  __atomic_store_n(&gl3d_api, api, __ATOMIC_RELEASE);
#else
  gl3d_api = api;
#endif
}
static struct GL3DDrop { GL3DOp op; int id; } *gl3d_pending;
static size_t gl3d_n_pending;
static int gl3d_pending_reset;

static void gl3d_drop(GL3DOp op, int id) {
  switch (op) {
    case G3_DROP_BUFFER: mb_gpu3d_exec_buffer_destroy(&gl3d, id); break;
    case G3_DROP_SAMPLER: mb_gpu3d_exec_sampler_destroy(&gl3d, id); break;
    case G3_DROP_PIPE: mb_gpu3d_exec_pipeline_destroy(&gl3d, id); break;
    case G3_DROP_TEXTURE:
      mb_gpu3d_exec_texture_destroy(&gl3d, id);
      gl3d_drop_mips(id);
      break;
    case G3_RESET: gl3d_reset(0); break;
    default: break;
  }
}

// A retry gets a new resource ID. Deduplicate by descriptor for this device,
// and inspect the wire strings only after a failed creation.
static void gl3d_missing_shader(const uint8_t *desc, size_t len) {
  size_t pos = 0;
  if (!mb_gpu3d_skip_str(desc, len, &pos)) return;
  int vertex = pos == 4;
  size_t end = pos + 4;
  if (!mb_gpu3d_skip_str(desc, len, &pos)) return;
  int fragment = pos == end;
  if (!vertex && !fragment) return;
  uint32_t hash = 2166136261u;
  for (size_t i = 0; i < len; i++) hash = (hash ^ desc[i]) * 16777619u;
  int key = (int)(hash >> 1) | 1;
  if (mb_gpu3d_map_get(&gl3d_warnings, key)) return;
  mb_gpu3d_map_set(&gl3d_warnings, key, 1, NULL);
  LOG("gles3 pipeline missing %s", vertex && fragment ? "glsl_vertex and glsl_fragment" :
      vertex ? "glsl_vertex" : "glsl_fragment");
}

static int gl3d_pipelines(const GL3DRequest *a) {
  if (a->flags) gl3d_worker_make();
  if (a->op == G3_PIPE) {
    if (a->flags ? mb_gpu3d_exec_pipeline_start(&gl3d, a->id, a->data, a->len)
                 : mb_gpu3d_exec_pipeline_create(&gl3d, a->id, a->data, a->len)) return 1;
    if (a->data && a->len > 0) gl3d_missing_shader(a->data, (size_t)a->len);
    return 0;
  }
  if (a->flags ? mb_gpu3d_exec_pipelines_start(&gl3d, a->ids, a->w, a->data, a->len)
               : mb_gpu3d_exec_pipelines_create_batch(&gl3d, a->ids, a->w, a->data, a->len)) return 1;
  if (!a->data || a->len < 4 || a->len > MB_GPU3D_MAX_BATCH_BYTES || a->w > MB_GPU3D_MAX_BATCH_PIPELINES) return 0;
  size_t pos = 4;
  for (int i = 0; i < a->w; i++) {
    size_t start = pos + 4;
    if (!mb_gpu3d_skip_str(a->data, (size_t)a->len, &pos)) break;
    gl3d_missing_shader(a->data + start, pos - start);
  }
  return 0;
}

#ifdef MB_GL3D_ASYNC
// What the app's thread was told is compiling, told again once it is not.
static int gl3d_note_started(const GL3DRequest *a) {
  int n = a->op == G3_PIPE ? 1 : a->w;
  if (n <= 0 || MB_GL3D_IS_ONE_THREAD()) return 1;
  if (gl3d_started_n + (size_t)n > gl3d_started_cap) {
    size_t cap = (gl3d_started_n + (size_t)n) * 2;
    int32_t *more = (int32_t *)realloc(gl3d_started, cap * sizeof *more);
    if (!more) {
      // (never left waiting: gone, and failed)
      for (int i = 0; i < n; i++) mb_gpu3d_exec_pipeline_destroy(&gl3d, a->op == G3_PIPE ? a->id : a->ids[i]);
      return 0;
    }
    gl3d_started = more, gl3d_started_cap = cap;
  }
  for (int i = 0; i < n; i++) gl3d_started[gl3d_started_n++] = a->op == G3_PIPE ? a->id : a->ids[i];
  return 1;
}

// The next of them that is done with, and how; 0: none. `*at` begins at 0. (ui gives no pipeline an id used before: what
// is said of one is never taken for another.)
static int32_t gl3d_next_done(size_t *at, int8_t *status) {
  while (*at < gl3d_started_n) {
    int32_t id = gl3d_started[*at];
    int st = mb_gpu3d_exec_pipeline_status(&gl3d, id);
    if (!st) {
      (*at)++;
      continue;
    }
    gl3d_started_n--;
    memmove(gl3d_started + *at, gl3d_started + *at + 1, (gl3d_started_n - *at) * sizeof *gl3d_started);
    *status = (int8_t)st;
    return id;
  }
  return 0;
}
#endif

static int gl3d_run(GL3DRequest *a) {
  EGLContext ctx = eglGetCurrentContext();
  if (!ctx || (gl3d.dev && ctx != gl3d_context)) return 0;
  GL3D_PEND_LOCK();
  int do_reset = gl3d_pending_reset;
  struct GL3DDrop *pend = gl3d_pending;
  size_t npend = gl3d_n_pending;
  gl3d_pending_reset = 0;
  gl3d_pending = NULL;
  gl3d_n_pending = 0;
  GL3D_PEND_UNLOCK();
  if (do_reset) gl3d_reset(0);
  for (size_t i = 0; i < npend; i++) gl3d_drop(pend[i].op, pend[i].id);
  free(pend);
  if (a->op >= G3_DROP_BUFFER) {
    gl3d_drop(a->op, a->id);
    return 1;
  }
  // (as it is, and 2, for 0 is a call that was not made)
  if (a->op == G3_STATUS) return 2 + (gl3d.dev ? mb_gpu3d_exec_pipeline_status(&gl3d, a->id) : -1);
  if (!gl3d.dev) {
    const mb_gpu3d_host_api *api = gl3d_api_load();
    if (!api || !mb_gpu3d_exec_init(&gl3d, api, MB_GPU3D_HOST_GLES3, eglGetCurrentDisplay(),
                                    ctx, MB_GPU3D_FMT_RGBA8_UNORM, MB_LAYER_TEX)) return 0;
    gl3d_context = ctx;
  }
  switch (a->op) {
    case G3_CAPS: {
      int bits = mb_gpu3d_exec_caps_bits(&gl3d);
#ifdef MB_GL3D_SYNC
      atomic_store(&gl3d_cached_caps, bits);
#endif
      return bits;
    }
    case G3_NAME: return mb_gpu3d_exec_backend_name(&gl3d, a->out, a->w);
    case G3_BUFFER: return mb_gpu3d_exec_buffer_create(&gl3d, a->id, a->usage, a->data, a->len);
    case G3_UPDATE: return mb_gpu3d_exec_buffer_update(&gl3d, a->id, a->offset, a->data, a->len);
    case G3_TEXTURE: return gl3d_upload(a->id, a->w, a->h, a->fmt, a->mips, a->data, a->len);
    case G3_SAMPLER:
      return mb_gpu3d_exec_sampler_create(&gl3d, a->id, a->wrap_s, a->wrap_t, a->mag, a->min_filter, a->cmp);
    case G3_PIPE:
    case G3_BATCH: {
      int ok = gl3d_pipelines(a);
#ifdef MB_GL3D_ASYNC
      ok = ok && gl3d_note_started(a);
#endif
      return ok;
    }
    case G3_PASS:
#ifdef MB_GL3D_IMAGES
      mb_images_upload();
#endif
      return gl3d_pass(a->id, a->w, a->h, a->flags, a->data, a->len, &a->waits);
    case G3_MEMORY: *(uint64_t *)a->out = mb_gpu3d_exec_rt_mem_bytes(&gl3d); return 1;
    case G3_COUNTS: {
      mb_gpu3d_live_counts c = mb_gpu3d_exec_live_counts(&gl3d);
      int32_t values[] = {c.buffers, c.samplers, c.pipelines, c.rts, c.texs};
      memcpy(a->out, values, sizeof values);
      return 1;
    }
    default: return 0;
  }
}

static int gl3d_op_is_async(GL3DOp op) {
  return op >= G3_BUFFER && op != G3_COUNTS && op != G3_MEMORY;
}

static int gl3d_call(GL3DRequest a) {
  if (!gl3d_api_load() && a.op != G3_RESET) {
    gl3d_last_err = 2;
    return 0;
  }
#ifdef MB_GL3D_SYNC
#ifdef MB_GL3D_ASYNC
  if (gl3d_op_is_async(a.op) && !MB_GL3D_IS_ONE_THREAD()) {
    int32_t ok = MB_GL3D_ASYNC_SUBMIT(&a, &gl3d_last_err);
    if (ok || gl3d_last_err != -1) return ok;
    // Oversized create/update (> MB_LAYER_OP_MAX_SINGLE_BYTES): fall back to gl_sync, which
    // drains the async queue first so FIFO order is preserved.
    int sync_ok = MB_GL3D_SYNC(12, 0, &a, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL);
    gl3d_last_err = sync_ok ? 0 : 2;
    if (sync_ok && (a.op == G3_PIPE || a.op == G3_BATCH)) {
      MB_GL3D_ASYNC_MARK_PIPES_STARTED(&a);
    }
    return sync_ok;
  }
#endif
  int ok = MB_GL3D_SYNC(12, 0, &a, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL);
  gl3d_last_err = ok || a.waits ? 0 : (a.op == G3_CAPS ? 3 : 2);
  return ok;
#else
#ifdef MB_GL3D_IMAGES
  if (!render_current() || !canvas_ctx) {
    gl3d_last_err = 3;
    return 0;
  }
#endif
  int ok = gl3d_run(&a);
  gl3d_last_err = ok || a.waits ? 0 : 2;
  return ok;
#endif
}

static void gl3d_release(GL3DOp op, int id) {
  if (!gl3d_api_load()) return;
#ifdef MB_GL3D_ASYNC
  if (!MB_GL3D_IS_ONE_THREAD()) {
    int32_t err = 0;
    GL3DRequest req = {.op=op, .id=id};
    (void)MB_GL3D_ASYNC_SUBMIT(&req, &err);
    return;
  }
#endif
  if (op == G3_RESET) GL3D_CLEAR_CAPS();
  if (gl3d_call((GL3DRequest){.op=op, .id=id})) return;
#ifdef MB_GL3D_LAST_STARTED
  // If the drop already began running on the GL thread before abort, do not enqueue it a second time.
  if (MB_GL3D_LAST_STARTED()) return;
#endif
  GL3D_PEND_LOCK();
  if (op == G3_RESET) {
    gl3d_pending_reset = 1;
    gl3d_n_pending = 0;
    free(gl3d_pending);
    gl3d_pending = NULL;
  } else if (!gl3d_pending_reset) {
    struct GL3DDrop *q = realloc(gl3d_pending, (gl3d_n_pending + 1) * sizeof *q);
    if (!q) {
      GL3D_PEND_UNLOCK();
      LOG("GPU resource release queue allocation failed");
      return;
    }
    GL3D_CLEAR_CAPS();
    gl3d_pending = q;
    q[gl3d_n_pending++] = (struct GL3DDrop){op, id};
  }
  GL3D_PEND_UNLOCK();
}

#ifdef MB_GL3D_SYNC
// Populates gl3d_cached_caps on the GL thread (surfaceCreated) so creates while paused or right
// after a context rebuild do not stall on a synchronous G3_CAPS round-trip.
static void gl3d_cache_caps_if_ready(void) {
  const mb_gpu3d_host_api *api = gl3d_api_load();
  if (!api) return;
  EGLContext ctx = eglGetCurrentContext();
  if (!ctx) return;
  if (gl3d.dev && ctx != gl3d_context) gl3d_lost();
  if (!gl3d.dev) {
    if (!mb_gpu3d_exec_init(&gl3d, api, MB_GPU3D_HOST_GLES3, eglGetCurrentDisplay(),
                            ctx, MB_GPU3D_FMT_RGBA8_UNORM, MB_LAYER_TEX)) return;
    gl3d_context = ctx;
  }
  atomic_store(&gl3d_cached_caps, mb_gpu3d_exec_caps_bits(&gl3d));
}
#endif

int32_t mb_host_gpu3d_set_api(const void *api) {
  const mb_gpu3d_host_api *cur = gl3d_api_load();
  if (!api) gl3d_release(G3_RESET, 0);
  else if ((cur && cur != api) || !mb_gpu3d_api_valid(api)) return 0;
  GL3D_CLEAR_CAPS();
  gl3d_api_store(api);
  return 1;
}
int32_t mb_host_gpu3d_caps(void) {
#ifdef MB_GL3D_SYNC
  int cached = atomic_load(&gl3d_cached_caps);
  if (cached) return cached;
#endif
  return gl3d_call((GL3DRequest){.op=G3_CAPS});
}
int32_t mb_host_gpu3d_backend_name(char *buf, int32_t cap) {
  return gl3d_call((GL3DRequest){.op=G3_NAME, .out=buf, .w=cap});
}
int32_t mb_host_gpu3d_buffer_create(int32_t id, int32_t usage, const uint8_t *data, int64_t len) {
  return gl3d_call((GL3DRequest){.op=G3_BUFFER, .id=id, .usage=usage, .data=data, .len=len});
}
int32_t mb_host_gpu3d_buffer_update(int32_t id, int64_t offset, const uint8_t *data, int64_t len) {
  return gl3d_call((GL3DRequest){.op=G3_UPDATE, .id=id, .offset=offset, .data=data, .len=len});
}
int32_t mb_host_gpu3d_texture_create(int32_t id, int32_t w, int32_t h, int32_t fmt, int32_t mips,
                                     const uint8_t *data, int64_t len) {
  return gl3d_call((GL3DRequest){.op=G3_TEXTURE, .id=id, .w=w, .h=h, .fmt=fmt, .mips=mips, .data=data, .len=len});
}
int32_t mb_host_gpu3d_sampler_create(int32_t id, int32_t s, int32_t t, int32_t mag, int32_t min_f, int32_t cmp) {
  return gl3d_call((GL3DRequest){.op=G3_SAMPLER, .id=id, .wrap_s=s, .wrap_t=t, .mag=mag, .min_filter=min_f, .cmp=cmp});
}
int32_t mb_host_gpu3d_pipeline_create(int32_t id, const uint8_t *desc, int64_t len) {
  return gl3d_call((GL3DRequest){.op=G3_PIPE, .id=id, .data=desc, .len=len});
}
int32_t mb_host_gpu3d_pipelines_create(const int32_t *ids, int32_t n, const uint8_t *frame, int64_t len) {
  return gl3d_call((GL3DRequest){.op=G3_BATCH, .ids=ids, .w=n, .data=frame, .len=len});
}
int32_t mb_host_gpu3d_pipeline_start(int32_t id, const uint8_t *desc, int64_t len) {
  return gl3d_call((GL3DRequest){.op=G3_PIPE, .id=id, .data=desc, .len=len, .flags=1});
}
int32_t mb_host_gpu3d_pipelines_start(const int32_t *ids, int32_t n, const uint8_t *frame, int64_t len) {
  return gl3d_call((GL3DRequest){.op=G3_BATCH, .ids=ids, .w=n, .data=frame, .len=len, .flags=1});
}
int32_t mb_host_gpu3d_pass_run(int32_t id, int32_t w, int32_t h, int32_t flags, const uint8_t *pass, int64_t len) {
  return gl3d_call((GL3DRequest){.op=G3_PASS, .id=id, .w=w, .h=h, .flags=flags, .data=pass, .len=len});
}
void mb_host_gpu3d_buffer_destroy(int32_t id) { gl3d_release(G3_DROP_BUFFER, id); }
void mb_host_gpu3d_texture_destroy(int32_t id) { gl3d_release(G3_DROP_TEXTURE, id); }
void mb_host_gpu3d_pipeline_destroy(int32_t id) { gl3d_release(G3_DROP_PIPE, id); }
void mb_host_gpu3d_sampler_destroy(int32_t id) { gl3d_release(G3_DROP_SAMPLER, id); }
void mb_host_gpu3d_reset(void) { gl3d_release(G3_RESET, 0); }
uint64_t mb_host_gpu3d_rt_mem_bytes(void) {
  uint64_t bytes = 0;
  gl3d_call((GL3DRequest){.op=G3_MEMORY, .out=&bytes});
  return bytes;
}
void mb_host_gpu3d_live_counts(int32_t *out) {
  if (out && !gl3d_call((GL3DRequest){.op=G3_COUNTS, .out=out})) memset(out, 0, 5 * sizeof *out);
}
void mb_host_gpu3d_set_timing(int32_t on) { (void)on; }
void mb_host_gpu3d_last_timing(double *out) { if (out) out[0] = out[1] = 0; }
int32_t mb_host_gpu3d_last_error(void) { return gl3d_last_err; }
int32_t mb_host_gpu3d_take_failures(int32_t *out_pairs, int32_t max_pairs) {
#ifdef MB_GL3D_ASYNC
  return MB_GL3D_ASYNC_TAKE_FAILS(out_pairs, max_pairs);
#else
  (void)out_pairs;
  (void)max_pairs;
  return 0;
#endif
}
int32_t mb_host_gpu3d_pipeline_status(int32_t id) {
#ifdef MB_GL3D_ASYNC
  if (!MB_GL3D_IS_ONE_THREAD()) return MB_GL3D_ASYNC_PIPE_STATUS(id);
#endif
  // (nothing the app drew: the error of its last call stays)
  int32_t err = gl3d_last_err;
  int st = gl3d_api_load() ? gl3d_call((GL3DRequest){.op=G3_STATUS, .id=id}) : 1;
  gl3d_last_err = err;
  // (asked again in the next frame where the context could not be had)
  return st ? st - 2 : 0;
}
