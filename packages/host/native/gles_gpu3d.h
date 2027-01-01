// Included by gles_render.h. Only the rendering thread owns these tables and GL names.
#include "gpu3d_exec.h"

static mb_gpu3d_exec gl3d;
static EGLContext gl3d_context;
static mb_gpu3d_id_map gl3d_mips, gl3d_warnings;
static int gl3d_top_count;
static int gl3d_batch_open, gl3d_batch_off;
static GLint gl3d_batch_fb, gl3d_batch_vp[4];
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
  if (l->top_down) gl3d_rows(l, 0);
  mb_gpu3d_exec_invalidate_layer(&gl3d, l->id);
}

static int gl3d_retired;

static void gl3d_retire_depth_layer(int id) {
  if (id <= 0) return;
  if (gl3d_batch_open) {
    for (size_t i = 0; i < gl3d.rt_len; i++) {
      if (gl3d.rts[i].layer_id == id) {
        gl3d.rts[i].layer_id = -id;
        gl3d_retired = 1;
      }
    }
    return;
  }
  mb_gpu3d_exec_invalidate_layer(&gl3d, id);
}

static void gl3d_layer_destroyed(int id) {
  gl3d_retire_depth_layer(id);
}

static void gl3d_dispose(MBOffLayer *l) {
  if (l->fb) glDeleteFramebuffers(1, &l->fb);
  if (l->tex) glDeleteTextures(1, &l->tex);
}

// A failed batch may have left old or partial pixels. Dropping the bridge's wrapper alone would still let
// the window sample them and a read back return them. Hide the layer immediately, even if the context is
// away. A negative id holds its names for deletion on that context only, without allocating on failure.
static void gl3d_remove_target(MBOffLayer *l, int id) {
  mb_gpu3d_exec_invalidate_layer(&gl3d, id);
  gl3d_dispose(l);
  *l = gl_layers[--gl_layers_n];
}

static void gl3d_batch_lost_layer(int id) {
  if (id <= 0) return;
  MBOffLayer *l = gl_layer_find(id);
  if (!l) {
    gl3d_retire_depth_layer(id);
    return;
  }
  gl3d_rows(l, 0);
  layer_changed(id);
  if (gl3d_batch_open) {
    l->id = -id;
    gl3d_retired = 1;
  } else {
    gl3d_remove_target(l, id);
  }
}

static void gl3d_collect_retired(int lost) {
  if (!gl3d_retired) return;
  for (int i = gl_layers_n - 1; i >= 0; --i) {
    MBOffLayer *l = &gl_layers[i];
    if (l->id >= 0) continue;
    if (lost) *l = gl_layers[--gl_layers_n];
    else gl3d_remove_target(l, -l->id);
  }
  if (!lost) {
    for (size_t i = gl3d.rt_len; i > 0; --i) {
      mb_gpu3d_rt_entry *e = &gl3d.rts[i - 1u];
      if (e->layer_id >= 0) continue;
      if (e->rt_handle > 0 && gl3d.api && gl3d.api->rt_destroy && gl3d.dev > 0)
        gl3d.api->rt_destroy(gl3d.dev, e->rt_handle);
      if (gl3d.rt_mem_bytes >= e->mem_bytes) gl3d.rt_mem_bytes -= e->mem_bytes;
      else gl3d.rt_mem_bytes = 0;
      gl3d.rts[i - 1u] = gl3d.rts[--gl3d.rt_len];
    }
  }
  gl3d_retired = 0;
}

static void gl3d_reset(int lost) {
  gl3d_collect_retired(lost);
  mb_gpu3d_exec_reset(&gl3d);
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
  gl3d_batch_open = gl3d_batch_off = 0;
}

// The bridge puts back whatever a pass changes, and to do so asks GL for it first: 129 questions a pass and 13 more
// for each texture it reads, each a wait for the driver. In a batch (its gles3_batch_begin) a pass asks none: the
// framebuffer and the viewport are read here before the first, and the renderer's state is set again after the last.
// No other GL call may be made in between: only a pass that needs none goes into one, and it is ended before the call
// from the app, or the drain of its queue, that opened it returns.
//
// What went wrong in a batch GL tells at its end alone, not of which pass. So one that fails is the last on this
// device: from then on each pass goes by itself, checked, as with a bridge that has no batches.
static void gl3d_batch_failed(const char *at, const char *err) {
  LOG("gles3_batch_%s failed, no more batches: %s", at, err ? err : "no reason given");
  gl3d_batch_off = 1;
}

static int gl3d_batches(void) { return !gl3d_batch_off && mb_gpu3d_api_has_gles3_batch(gl3d.api); }

static int gl3d_batch_begin(void) {
  if (gl3d_batch_open) return 1;
  if (!gl3d_batches()) return 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &gl3d_batch_fb);
  glGetIntegerv(GL_VIEWPORT, gl3d_batch_vp);
  gl_use(0);
  prog_now = 0;
  prog_cur = NULL;
  char *err = NULL;
  gl3d_batch_open = gl3d.api->gles3_batch_begin(gl3d.dev, &err) == MB_GPU3D_OK;
  if (!gl3d_batch_open) gl3d_batch_failed("begin", err);
  if (err && gl3d.api->free_fn) gl3d.api->free_fn(err);
  return gl3d_batch_open;
}

// 1: none is open any more, and all that went into it stands. 0: nothing drawn or written in it can be relied on.
static int gl3d_batch_end(void) {
  if (!gl3d_batch_open) return 1;
  // (ended on its own context alone: until that is current again it stays open)
  if (eglGetCurrentContext() != gl3d_context) return 0;
  gl3d_batch_open = 0;
  char *err = NULL;
  int ok = gl3d.api->gles3_batch_end(gl3d.dev, &err) == MB_GPU3D_OK;
  if (!ok) gl3d_batch_failed("end", err);
  if (err && gl3d.api->free_fn) gl3d.api->free_fn(err);
  // As gl_shader_run and gl_mesh_draw_batch leave it, and what the renderer never touches as GL has it at the start.
  glEnable(GL_DITHER);
  glDisable(GL_DEPTH_TEST);
  glDepthMask(GL_TRUE);
  glDisable(GL_CULL_FACE);
  glFrontFace(GL_CCW);
  glEnable(GL_BLEND);
  glBlendEquation(GL_FUNC_ADD);
  glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
  for (int i = 3; i >= 0; i--) {
    glActiveTexture(GL_TEXTURE0 + (GLenum)i);
    glBindTexture(GL_TEXTURE_2D, stand_tex);
  }
  glViewport(gl3d_batch_vp[0], gl3d_batch_vp[1], gl3d_batch_vp[2], gl3d_batch_vp[3]);
  gl_bind_fb(GL_FRAMEBUFFER, (GLuint)gl3d_batch_fb);
  gl3d_collect_retired(0);
  return ok;
}

static void gl3d_lost(void) {
  GL3D_CLEAR_CAPS();
  gl3d_top_count = 0;
  if (!gl3d.dev) return;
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

// (of a pass's scan: whether gl3d_lookup will find each picture and layer it reads without a GL call, there already and
// no layer's rows to be turned)
static int gl3d_reads_ready(void *ready, int kind, int32_t id) {
  if (kind != MB_GPU3D_SCAN_TEXTURE || id >= MB_LAYER_DEPTH_TEX) return 1;
  mb_gpu3d_host_texture t;
  MBOffLayer *l = id > MB_LAYER_TEX ? gl_layer_find(id - MB_LAYER_TEX) : NULL;
  if (id > MB_LAYER_TEX ? !l || !l->top_down : !gl3d_lookup(NULL, id, &t)) *(int *)ready = 0;
  return 1;
}

// A pass that needs no GL call but the bridge's goes into a batch: the one open, or, not `queued`, one of its own.
// `queued`: the caller ends the batch, and is told -1, with nothing done, of a pass that cannot go into one.
static int gl3d_pass(int id, int w, int h, int flags, const uint8_t *data, int64_t len, int queued) {
  if (id <= 0 || id >= MB_LAYER_DEPTH_TEX - MB_LAYER_TEX || w <= 0 || h <= 0 ||
      w > gl3d.caps.max_texture_dim || h > gl3d.caps.max_texture_dim || (flags & ~31)) return 0;
  int depth_only = !!(flags & MB_GPU3D_TARGET_DEPTH_ONLY);
  if (depth_only && flags != (MB_GPU3D_TARGET_DEPTH_ONLY | MB_GPU3D_TARGET_DEPTH)) return 0;
  int depth = depth_only ? MB_GPU3D_FMT_DEPTH32_FLOAT
                         : (flags & MB_GPU3D_TARGET_DEPTH ? MB_GPU3D_FMT_DEPTH24_STENCIL8 : MB_GPU3D_FMT_NONE);
  int samples = flags & MB_GPU3D_TARGET_MSAA_4X ? 4 : 1;
  int f16 = !!(flags & MB_GPU3D_TARGET_FLOAT16);
  int mips = (flags & MB_GPU3D_TARGET_MIPMAPS) && (w > 1 || h > 1);
  int has_clear = 0, batch = 1;
  if (!mb_gpu3d_pass_scan_ex(data, len, w, h, depth, samples, depth_only, MB_LAYER_TEX + id, &has_clear,
                             gl3d_reads_ready, &batch))
    return 0;
  if (depth_only) {
    MBOffLayer *old_l = gl_layer_find(id);
    batch = batch && !old_l && mb_gpu3d_exec_rt_depth_ready(&gl3d, id, w, h, depth) && gl3d_batch_begin();
    if (!batch && queued) return -1;
    mb_gpu3d_host_texture target = gl3d_texture(0, w, h, MB_GPU3D_FMT_NONE, 1);
    int ok = mb_gpu3d_exec_pass(&gl3d, id, &target, 0, depth, 1, data, len, gl3d_lookup, NULL, NULL);
    if (batch && !queued && !gl3d_batch_end()) {
      gl3d_retire_depth_layer(id);
      return 0;
    }
    if (!ok) {
      gl3d_retire_depth_layer(id);
      return 0;
    }
    old_l = gl_layer_find(id);
    if (old_l) {
      gl3d_rows(old_l, 0);
      gl3d_dispose(old_l);
      *old_l = gl_layers[--gl_layers_n];
      layer_changed(id);
    }
    return 1;
  }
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
  batch = batch && !fresh && l->top_down && !mips;
  if (batch) {
    mb_gpu3d_host_texture into = gl3d_color(l);
    batch = mb_gpu3d_exec_rt_wrapped(&gl3d, id, &into, depth, samples) && gl3d_batch_begin();
  }
  if (!batch) {
    if (queued) return -1;
    if (fresh) {
      if (!gl3d_alloc(&next, NULL)) return 0;
    } else if (!has_clear && !gl3d_orient(l, 1)) return 0;
  }
  MBOffLayer *dst = fresh ? &next : l;
  mb_gpu3d_host_texture target = gl3d_color(dst);
  int ok = mb_gpu3d_exec_pass(&gl3d, id, &target, fresh, depth, samples, data, len, gl3d_lookup, NULL, NULL);
  if (batch && !queued && !gl3d_batch_end()) {
    gl3d_batch_lost_layer(id);
    return 0;
  }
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
  G3_CAPS, G3_NAME, G3_BUFFER, G3_UPDATE, G3_TEXTURE, G3_SAMPLER, G3_PIPE, G3_BATCH, G3_PASS,
  G3_COUNTS, G3_MEMORY, G3_DROP_BUFFER, G3_DROP_TEXTURE, G3_DROP_SAMPLER, G3_DROP_PIPE, G3_RESET
} GL3DOp;

typedef struct {
  GL3DOp op;
  int id, w, h, fmt, mips, usage, flags;
  int wrap_s, wrap_t, mag, min_filter, cmp;
  const int32_t *ids;
  const uint8_t *data;
  int64_t offset, len;
  void *out;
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
  if (a->op == G3_PIPE) {
    if (mb_gpu3d_exec_pipeline_create(&gl3d, a->id, a->data, a->len)) return 1;
    if (a->data && a->len > 0) gl3d_missing_shader(a->data, (size_t)a->len);
    return 0;
  }
  if (mb_gpu3d_exec_pipelines_create_batch(&gl3d, a->ids, a->w, a->data, a->len)) return 1;
  if (!a->data || a->len < 4 || a->len > MB_GPU3D_MAX_BATCH_BYTES || a->w > MB_GPU3D_MAX_BATCH_PIPELINES) return 0;
  size_t pos = 4;
  for (int i = 0; i < a->w; i++) {
    size_t start = pos + 4;
    if (!mb_gpu3d_skip_str(a->data, (size_t)a->len, &pos)) break;
    gl3d_missing_shader(a->data + start, pos - start);
  }
  return 0;
}

// Before anything is done on the context that is current. 0: nothing can be.
static int gl3d_enter(void) {
  EGLContext ctx = eglGetCurrentContext();
  if (!ctx || (gl3d.dev && ctx != gl3d_context)) return 0;
  // A synchronous pass may have lost the context before it could end its batch.
  if (gl3d_batch_open && !gl3d_batch_end()) return 0;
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
  return 1;
}

static int gl3d_run(const GL3DRequest *a) {
  if (!gl3d_enter()) return 0;
  if (a->op >= G3_DROP_BUFFER) {
    gl3d_drop(a->op, a->id);
    return 1;
  }
  if (!gl3d.dev) {
    const mb_gpu3d_host_api *api = gl3d_api_load();
    EGLContext ctx = eglGetCurrentContext();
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
    case G3_BATCH: return gl3d_pipelines(a);
    case G3_PASS:
#ifdef MB_GL3D_IMAGES
      mb_images_upload();
#endif
      return gl3d_pass(a->id, a->w, a->h, a->flags, a->data, a->len, 0);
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

#if defined(MB_GL3D_ASYNC) || defined(MB_GLES_TEST_HOOKS)
// One of the ops of a queue, in the batch that is open or one opened for it. The caller ends it (gl3d_batch_end) before
// it does anything else on the context. 1: done, if the batch ends well. 0: failed. -1: not done, for gl3d_run once the
// batch is ended. `more`: a pass or a write to a buffer comes next.
static int gl3d_run_queued(const GL3DRequest *a, int more) {
  if ((a->op != G3_PASS && a->op != G3_UPDATE) || eglGetCurrentContext() != gl3d_context) return -1;
  if (!gl3d_batch_open) {
    // (a write alone asks GL less than a batch would; a reset that waited leaves no device)
    if (!gl3d_batches() || (a->op == G3_UPDATE && !more) || !gl3d_enter() || !gl3d.dev) return -1;
#ifdef MB_GL3D_IMAGES
    mb_images_upload();
#endif
  }
  if (a->op == G3_PASS) return gl3d_pass(a->id, a->w, a->h, a->flags, a->data, a->len, 1);
  // (one to an index buffer is refused in a batch, before any GL call)
  return gl3d_batch_begin() && mb_gpu3d_exec_buffer_update(&gl3d, a->id, a->offset, a->data, a->len) ? 1 : -1;
}
#endif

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
    int sync_ok = MB_GL3D_SYNC(12, 0, &a, 0, 0, 0, 0, 0, 0, 0, 0, 0, a.out);
    gl3d_last_err = sync_ok ? 0 : 2;
    if (sync_ok && (a.op == G3_PIPE || a.op == G3_BATCH)) {
      MB_GL3D_ASYNC_MARK_PIPES_READY(&a);
    }
    return sync_ok;
  }
#endif
  int ok = MB_GL3D_SYNC(12, 0, &a, 0, 0, 0, 0, 0, 0, 0, 0, 0, a.out);
  gl3d_last_err = ok ? 0 : (a.op == G3_CAPS ? 3 : 2);
  return ok;
#else
#ifdef MB_GL3D_IMAGES
  if (!render_current() || !canvas_ctx) {
    gl3d_last_err = 3;
    return 0;
  }
#endif
  int ok = gl3d_run(&a);
  gl3d_last_err = ok ? 0 : 2;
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
// (no thread of its own yet: made before these return, or by the GL thread before the passes queued after it)
int32_t mb_host_gpu3d_pipeline_start(int32_t id, const uint8_t *desc, int64_t len) {
  return mb_host_gpu3d_pipeline_create(id, desc, len);
}
int32_t mb_host_gpu3d_pipelines_start(const int32_t *ids, int32_t n, const uint8_t *frame, int64_t len) {
  return mb_host_gpu3d_pipelines_create(ids, n, frame, len);
}
int32_t mb_host_gpu3d_pass_run(int32_t id, int32_t w, int32_t h, int32_t flags, const uint8_t *pass, int64_t len) {
  if ((flags & MB_GPU3D_TARGET_DEPTH_ONLY) && flags != (MB_GPU3D_TARGET_DEPTH_ONLY | MB_GPU3D_TARGET_DEPTH)) {
    gl3d_last_err = MB_GPU3D_ERR_INVALID;
    return 0;
  }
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
  (void)id;
  return 1;
}
