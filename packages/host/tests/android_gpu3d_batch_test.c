// How android_host.c puts the 3D passes and buffer writes of its queue into the bridge's GLES3 batches: the real submit
// and drain (and gles_gpu3d.h under them) over a faked GL and a faked bridge that holds the host to the batch's
// contract. Built and run by scripts/check-android-host.sh, like android_image_test.c.
// Verifies:
// 1. A frame's writes and passes go into one batch, in the order said, each once, for two questions of GL's own.
// 2. While one is open the host makes no GL call, uploads no picture, makes nothing and wraps no target; what would
//    need any of it ends the batch first and is done by itself, in its place.
// 3. Every batch opened is ended before the drain returns, whatever failed in it, and GL's state is then as the
//    renderer's other writers of layers leave it.
// 4. One that fails: each layer drawn in it told as lost once, each buffer written as failed, nothing drawn again, and
//    no more batches on that device. A pass refused in one is its own failure alone.
// 5. One whose context is gone stays open, told as failed, and is ended first thing when that context is back.
// 6. With a bridge that has no batches nothing changes, whichever table it gives. What is done, in what order and with
//    what result is the same with and without, for thousands of queues made up at random.
#include <sys/resource.h>
#ifndef RUSAGE_THREAD
#define RUSAGE_THREAD 1  // (Linux's alone)
#endif
#include "android_host.c"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed++;                                                       \
    }                                                                 \
  } while (0)

int __android_log_print(int prio, const char *tag, const char *fmt, ...) { return 0; }
const prop_info *__system_property_find(const char *name) { return NULL; }
int __system_property_read(const prop_info *pi, char *name, char *value) { return 0; }
int __system_property_get(const char *name, char *value) { return 0; }

// What was done, in order: [ ] a batch, p<n> a pass (its clear's red), u<n> a write (its first byte), w a target
// wrapped, n a texture made, t a layer's rows turned, m mipmaps, b a buffer made, x something of the bridge's let go,
// l a layer written by the 2D renderer, i the pictures uploaded.
static char did[600];
static size_t did_n;
static void say(const char *what, int n) {
  if (did_n + 16 >= sizeof did) return;
  did_n += (size_t)(n < 0 ? snprintf(did + did_n, sizeof did - did_n, "%s ", what)
                          : snprintf(did + did_n, sizeof did - did_n, "%s%d ", what, n));
}
static int did_say(const char *want) {
  int same = !strcmp(did, want);
  if (!same) fprintf(stderr, "wanted: %s\ndone:   %s\n", want, did);
  did[did_n = 0] = 0;
  return same;
}

// ---- GL: the state a pass changes, and that nothing but the bridge touches it in a batch ----
static int in_batch, in_the_way, asked;
static struct {
  int fb, program, vao, unit, tex[16], vp[4];
  int blend, dither, depth, cull, scissor, depth_mask, front, equation, src, dst;
} gl, home;
#define HOST_CALL() (in_the_way += in_batch)
static int *cap(GLenum c) {
  static int other;
  return c == GL_BLEND ? &gl.blend : c == GL_DITHER ? &gl.dither : c == GL_DEPTH_TEST ? &gl.depth
       : c == GL_CULL_FACE ? &gl.cull : c == GL_SCISSOR_TEST ? &gl.scissor : &other;
}
static GLuint names;
static int deleted_textures, read_calls;
static void make_names(GLsizei n, GLuint *out) {
  HOST_CALL();
  while (n-- > 0) *out++ = ++names;
}
void glGenTextures(GLsizei n, GLuint *out) { say("n", -1), make_names(n, out); }
void glGenFramebuffers(GLsizei n, GLuint *out) { make_names(n, out); }
void glDeleteTextures(GLsizei n, const GLuint *t) { HOST_CALL(), deleted_textures += n; }
void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum format, GLenum type, void *p) {
  HOST_CALL(), read_calls++;
  memset(p, 42, (size_t)w * h * 4);
}
void glPixelStorei(GLenum p, GLint v) { HOST_CALL(); }
void glBindBuffer(GLenum t, GLuint n) { HOST_CALL(); }
void glTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void *px) {
  HOST_CALL(), say("l", -1);
}
void glDeleteFramebuffers(GLsizei n, const GLuint *f) { HOST_CALL(); }
void glActiveTexture(GLenum t) { HOST_CALL(), gl.unit = (int)(t - GL_TEXTURE0); }
void glBindTexture(GLenum t, GLuint n) { HOST_CALL(), gl.tex[gl.unit] = (int)n; }
void glBindFramebuffer(GLenum t, GLuint n) { HOST_CALL(), gl.fb = (int)n; }
void glTexStorage2D(GLenum t, GLsizei l, GLenum f, GLsizei w, GLsizei h) { HOST_CALL(); }
void glTexParameteri(GLenum t, GLenum n, GLint v) { HOST_CALL(); }
void glFramebufferTexture2D(GLenum t, GLenum a, GLenum tt, GLuint n, GLint l) { HOST_CALL(); }
void glBlitFramebuffer(GLint a, GLint b, GLint c, GLint d, GLint e, GLint f, GLint g, GLint h, GLbitfield m, GLenum n) {
  HOST_CALL(), say("t", -1);
}
void glGenerateMipmap(GLenum t) { HOST_CALL(), say("m", -1); }
void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {
  HOST_CALL(), gl.vp[0] = x, gl.vp[1] = y, gl.vp[2] = w, gl.vp[3] = h;
}
void glEnable(GLenum c) { HOST_CALL(), *cap(c) = 1; }
void glDisable(GLenum c) { HOST_CALL(), *cap(c) = 0; }
void glDepthMask(GLboolean on) { HOST_CALL(), gl.depth_mask = on; }
void glFrontFace(GLenum f) { HOST_CALL(), gl.front = (int)f; }
void glBlendEquation(GLenum e) { HOST_CALL(), gl.equation = (int)e; }
void glBlendFunc(GLenum s, GLenum d) { HOST_CALL(), gl.src = (int)s, gl.dst = (int)d; }
void glUseProgram(GLuint p) { HOST_CALL(), gl.program = (int)p; }
GLenum glCheckFramebufferStatus(GLenum t) { return HOST_CALL(), asked++, GL_FRAMEBUFFER_COMPLETE; }
GLenum glGetError(void) { return HOST_CALL(), asked++, GL_NO_ERROR; }
GLboolean glIsEnabled(GLenum c) { return HOST_CALL(), asked++, (GLboolean)*cap(c); }
void glGetIntegerv(GLenum n, GLint *v) {
  HOST_CALL(), asked++;
  if (n == GL_VIEWPORT) memcpy(v, gl.vp, sizeof gl.vp);
  else *v = n == GL_FRAMEBUFFER_BINDING ? gl.fb : n == GL_TEXTURE_BINDING_2D ? gl.tex[gl.unit]
          : n == GL_MAX_TEXTURE_SIZE ? 4096 : 0;
}

// ---- EGL and Java's side ----
static int a_context, another;
static void *current = &a_context;
EGLContext eglGetCurrentContext(void) { return (EGLContext)current; }
EGLDisplay eglGetCurrentDisplay(void) { return (EGLDisplay)&a_context; }

static int lost_told;
static unsigned lost;  // (a bit for each layer)
static void JNICALL call_void(JNIEnv *e, jclass c, jmethodID m, ...) {
  va_list ap;
  va_start(ap, m);
  if (m == m_img_pump) HOST_CALL(), say("i", -1);
  if (m == m_tell) {
    int what = va_arg(ap, jint), id = va_arg(ap, jint);
    if (what == MB_OUTSIDE_LAYER_LOST) lost_told++, lost |= 1u << id;
  }
  va_end(ap);
}
static jboolean JNICALL thrown(JNIEnv *e) { return JNI_FALSE; }
static int32_t g3d_sync_calls;
static JNIEnv env;
static void *run_gl_sync_job_thread(void *arg) {
  jlong job_ptr = (jlong)(intptr_t)arg;
  Java_dev_invar_Native_glSyncBegan(&env, NULL, job_ptr);
  Java_dev_invar_Native_glSyncRun(&env, NULL, job_ptr, JNI_FALSE);
  Java_dev_invar_Native_glSyncFinish(&env, NULL, job_ptr, JNI_FALSE);
  return NULL;
}
static jint JNICALL call_int(JNIEnv *e, jclass c, jmethodID m, ...) {
  (void)e;
  (void)c;
  if (m != m_gl_sync_job) return 0;
  va_list ap;
  va_start(ap, m);
  jlong job_ptr = va_arg(ap, jlong);
  (void)va_arg(ap, jint);
  va_end(ap);
  g3d_sync_calls++;
  pthread_t th;
  if (pthread_create(&th, NULL, run_gl_sync_job_thread, (void *)(intptr_t)job_ptr) != 0) return GL_SYNC_REFUSED;
  pthread_join(th, NULL);
  return GL_SYNC_DONE;
}
static const struct JNINativeInterface_ table = {
    .CallStaticVoidMethod = call_void, .CallStaticIntMethod = call_int, .ExceptionCheck = thrown};
static JNIEnv env = &table;
static jint JNICALL get_env(JavaVM *v, void **out, jint version) {
  *out = &env;
  return JNI_OK;
}
static const struct JNIInvokeInterface_ vm_table = {.GetEnv = get_env};
static JavaVM a_vm = &vm_table;

// ---- the bridge ----
static int64_t next_handle = 1, device, index_buffer;
static int begin_fails, end_fails, pass_fails, freed, a_said;  // (end_fails: which batch from now, pass_fails: which)
static void (*after_pass)(void);
static char *an_error(char **err) { return err ? *err = (char *)&a_said : NULL; }
static void free_said(void *p) { freed += p == &a_said; }
static int64_t made(const char *what) { return HOST_CALL(), say(what, -1), next_handle++; }
static int64_t adopt(const mb_gpu3d_host_device *host, char **err) { return device = next_handle++; }
static int caps(int64_t dev, mb_gpu3d_host_caps *out, char **err) {
  out->max_texture_dim = 4096;
  out->msaa_4x = out->float_targets = out->float_msaa = out->depth_resolve_4x = 1;
  return MB_GPU3D_OK;
}
static void close_device(int64_t dev) { device = in_batch = 0; }
static int batch_begin(int64_t dev, char **err) {
  CHECK(dev && dev == device && !in_batch && !gl.program && current == &a_context);
  if (begin_fails) return an_error(err), -9;
  say("[", -1);
  in_batch = 1;
  return MB_GPU3D_OK;
}
static int batch_end(int64_t dev, char **err) {
  CHECK(dev == device && in_batch && current == &a_context);
  say("]", -1);
  in_batch = gl.fb = 0;
  memset(gl.tex, 0, sizeof gl.tex);
  if (end_fails && !--end_fails) return an_error(err), -9;
  return MB_GPU3D_OK;
}
static int64_t buffer_new(int64_t dev, int usage, const void *data, int64_t len, char **err) {
  int64_t h = made("b");
  if (usage == 1) index_buffer = h;
  return h;
}
static int buffer_update(int64_t dev, int64_t b, int64_t at, const void *data, int64_t len, char **err) {
  if (in_batch && b == index_buffer) return an_error(err), -3;
  say("u", *(const uint8_t *)data);
  return MB_GPU3D_OK;
}
static int64_t texture_wrap(int64_t dev, const mb_gpu3d_host_texture *t, char **err) { return next_handle++; }
static int64_t sampler_new(int64_t dev, int s, int t, int mag, int min, int cmp, char **err) { return next_handle++; }
static int64_t pipeline_new(int64_t dev, const void *desc, int64_t len, char **err) { return next_handle++; }
static int64_t rt_wrap(int64_t dev, const mb_gpu3d_host_texture *t, int depth, int samples, char **err) {
  return made("w");
}
static int64_t rt_depth(int64_t dev, int64_t rt, char **err) { return next_handle++; }
static void destroy(int64_t dev, int64_t h) {}
static void drop(int64_t dev, int64_t h) { say("x", -1); }
static int render_pass(int64_t dev, int64_t rt, const void *pass, int64_t len, void *cmd, char **err) {
  float red;
  memcpy(&red, (const uint8_t *)pass + 4, sizeof red);
  if (red == (float)pass_fails) return an_error(err), -2;
  say("p", (int)red);
  if (in_batch) {
    // (as a pass leaves it when nobody puts it back)
    gl.fb = 77, gl.program = gl.vao = 0, gl.unit = 5;
    gl.blend = gl.dither = gl.depth_mask = 0, gl.depth = gl.cull = 1, gl.front = GL_CW;
    gl.equation = GL_MAX, gl.src = GL_DST_COLOR, gl.dst = GL_ZERO;
    for (int i = 0; i < 16; i++) gl.tex[i] = 700 + i;
    for (int i = 0; i < 4; i++) gl.vp[i] = -i;
  }
  if (after_pass) after_pass();
  return MB_GPU3D_OK;
}
static const char *backend_name(void) { return "GLES3"; }
static mb_gpu3d_host_api gpu = {
    .struct_size = sizeof gpu,
    .version = 1,
    .backend_name = backend_name,
    .free_fn = free_said,
    .device_adopt = adopt,
    .device_caps = caps,
    .device_close = close_device,
    .buffer_new = buffer_new,
    .buffer_update = buffer_update,
    .buffer_destroy = drop,
    .texture_wrap = texture_wrap,
    .texture_destroy = destroy,
    .sampler_new = sampler_new,
    .sampler_destroy = destroy,
    .rt_wrap = rt_wrap,
    .rt_depth_texture = rt_depth,
    .rt_destroy = destroy,
    .pipeline_new = pipeline_new,
    .pipeline_destroy = destroy,
    .render_pass_host = render_pass,
    .gles3_batch_begin = batch_begin,
    .gles3_batch_end = batch_end,
};

// ---- the app ----
enum { VERTICES = 1, UNIFORMS, INDICES };
static void resources(void) {
  static const uint8_t bytes[64];
  // five empty shader strings, no uniforms or textures, one 8-byte stride, one attribute, then the fixed state
  static const int32_t desc[] = {0, 0, 0, 0, 0, 0, 0, 8, 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 2, 0, 1, 0, 0, 1, 0, 0};
  CHECK(mb_host_gpu3d_buffer_create(VERTICES, 0, bytes, sizeof bytes));
  CHECK(mb_host_gpu3d_buffer_create(INDICES, 1, bytes, sizeof bytes));
  CHECK(mb_host_gpu3d_buffer_create(UNIFORMS, 2, bytes, sizeof bytes));
  CHECK(mb_host_gpu3d_sampler_create(1, 0, 0, 0, 0, 0));
  CHECK(mb_host_gpu3d_pipeline_create(1, (const uint8_t *)desc, sizeof desc));
}
static int write_to(int buffer, uint8_t said) { return mb_host_gpu3d_buffer_update(buffer, 0, &said, 1); }
static int pass_in(int layer, int said, int side, int flags, int clear, int reads) {
  int32_t b[64] = {0}, n = 0;
  float red = (float)said;
  b[n] = clear, memcpy(b + 1, &red, sizeof red), n = 5;
  b[n++] = !!(flags & MB_GPU3D_TARGET_DEPTH), b[n++] = 0x3f800000;
  n += 2, b[n++] = side, b[n++] = side, b[n++] = 1;
  b[n++] = 1, b[n++] = 1, b[n++] = VERTICES, b[n++] = INDICES, n++, b[n++] = 3, n++, b[n++] = 1;
  b[n++] = 1, n++, b[n++] = UNIFORMS;
  b[n++] = reads != 0;
  if (reads) n += 2, b[n++] = reads, b[n++] = 1;
  n += 5;
  return mb_host_gpu3d_pass_run(layer, side, side, flags, (const uint8_t *)b, n * 4);
}
static int pass(int layer, int said) { return pass_in(layer, said, 32, 0, 1, 0); }
static int drain(void) {
  gl = home;
  prog_now = gl_bound = (GLuint)home.program;
  asked = 0;
  int ok = drain_layer_ops_up_to(&env, UINT64_MAX, LAYERS_FRAME);
  if (current == &a_context) {
    CHECK(!in_batch && !gl3d_batch_open);
    CHECK(gl.program == (int)gl_bound && gl_bound == prog_now);  // (none after a batch, and the renderer knows)
    gl.program = home.program;
    for (int i = 4; i < 16; i++) gl.tex[i] = home.tex[i];  // (bound anew by each of the renderer's draws)
    CHECK(!memcmp(&gl, &home, sizeof gl));
  }
  CHECK(!in_the_way);
  in_the_way = 0;
  return ok;
}
// (how many writes were told as failed since the last asked, and the last one's buffer)
static int failures(int32_t *id) {
  int32_t pairs[16] = {0};
  int n = mb_host_gpu3d_take_failures(pairs, 8);
  *id = n > 0 ? pairs[2 * n - 1] : 0;
  return n;
}
// (no layer but 1 to 3, drawn in once, on a new device)
static void begin_again(void) {
  begin_fails = end_fails = pass_fails = 0;
  after_pass = NULL;
  for (int i = 1; i < 10; i++) mb_host_layer_destroy(i);
  mb_host_gpu3d_reset();
  resources();
  CHECK(pass(1, 1) && pass(2, 2) && pass(3, 3) && drain());
  lost_told = lost = freed = 0;
  did[did_n = 0] = 0;
}
static int upload(int layer, int side) {
  uint8_t px[16 * 16 * 4] = {0};
  return mb_host_layer_upload_rgba(layer, side, side, px, side * side * 4);
}
static void go_away(void) {
  current = &another;
  after_pass = NULL;
}

// The Android request for a layer's pixels runs the queue first. A driver might still return bytes for
// a failed batch, so make sure the host does not try to read its target at all.
static int read_layer(int id) {
  uint8_t pixels[32 * 32 * 4] = {0};
  MBGlSyncJob *job = gl_sync_build_job(9, id, NULL, sizeof pixels, 0, 0, 0, 0, 0, 0, 0, 0, pixels);
  if (!job) return -1;
  Java_dev_invar_Native_glSyncRun(&env, NULL, (jlong)(intptr_t)job, JNI_FALSE);
  int n = job->result;
  gl_sync_copy_out(job, pixels);
  CHECK(pixels[0] == (n ? 42 : 0));
  Java_dev_invar_Native_glSyncFinish(&env, NULL, (jlong)(intptr_t)job, JNI_FALSE);
  mb_glsync_job_release(job);
  return n;
}

// One queue made up at random from `seed`; `told` is given what became of it: what was done but for the batches and
// the pictures' uploads, the layers lost and the writes failed.
static unsigned seed;
static int batches;
static int any(int n) { return (int)((seed = seed * 1103515245u + 12345u) >> 16) % n; }
static void made_up(char *told, size_t cap) {
  static const int flags[] = {0, 0, 0, MB_GPU3D_TARGET_MIPMAPS, MB_GPU3D_TARGET_DEPTH,
                              MB_GPU3D_TARGET_DEPTH | MB_GPU3D_TARGET_MSAA_4X};
  static const int reads[] = {0, 0, 0, 3, 4, 7, MB_LAYER_TEX + 1, MB_LAYER_TEX + 2, MB_LAYER_TEX + 3,
                              MB_LAYER_DEPTH_TEX + 4, MB_LAYER_DEPTH_TEX + 5};
  begin_again();
  size_t n = 0;
  for (int f = 0; f < 4; f++) {
    pass_fails = any(3) ? 0 : 1 + any(12);
    for (int i = any(12); i >= 0; i--) {
      int layer = 1 + any(5), what = any(24);
      if (what < 14) {
        int fl = layer > 3 ? flags[any(6)] : 0;
        pass_in(layer, 1 + i, any(8) ? 16 : 8, fl, fl || any(3), reads[any(11)]);
      } else if (what < 19) write_to(1 + any(3), (uint8_t)i);
      else if (what == 19) upload(layer, any(4) ? 16 : 8);
      else if (what == 20) mb_host_layer_destroy(layer);
      else if (what == 21) resources();
      else if (what == 22) mb_host_gpu3d_buffer_destroy(1 + any(3));
      else mb_host_gpu3d_sampler_create(1, 0, 0, 0, 0, 0);
    }
    lost_told = lost = 0;
    int ok = drain();
    int32_t id, fails = failures(&id);
    for (char *w = strtok(did, " "); w; w = strtok(NULL, " ")) {
      batches += *w == '[';
      if (!strchr("[]i", *w)) n += (size_t)snprintf(told + n, cap - n, "%s ", w);
    }
    n += (size_t)snprintf(told + n, cap - n, "| %d lost %d %x fails %d %d\n", ok, lost_told, lost, fails, id);
    CHECK(n < cap);
    did[did_n = 0] = 0;
  }
}

int main(void) {
  vm = &a_vm;
  one_thread = 0;
  host_cls = native_cls = images_cls = (jclass)&a_context;
  m_img_pump = (jmethodID)&did;
  m_tell = (jmethodID)&lost_told;
  stand_tex = 5000;
  for (int i = 0; i < 16; i++) home.tex[i] = i < 4 ? (int)stand_tex : 40 + i;
  home.fb = 9, home.program = 8, home.vp[2] = 640, home.vp[3] = 480;
  home.blend = home.dither = home.depth_mask = 1, home.front = GL_CCW;
  home.equation = GL_FUNC_ADD, home.src = GL_ONE, home.dst = GL_ONE_MINUS_SRC_ALPHA;
  img_tex_cap = 8;
  img_texs = calloc(8, sizeof *img_texs);
  img_w = calloc(8, sizeof *img_w);
  img_h = calloc(8, sizeof *img_h);
  img_mips = calloc(8, sizeof *img_mips);
  for (int i = 3; i < 5; i++) img_texs[i] = 60 + (GLuint)i, img_w[i] = img_h[i] = 4, img_mips[i] = 1;
  CHECK(mb_host_gpu3d_set_api(&gpu) == 1);
  int32_t id = 0;

  // The first passes make their layers. From then on a frame is one batch.
  resources();
  CHECK(write_to(UNIFORMS, 1) && pass(1, 1) && pass(2, 2));
  CHECK(drain() && did_say("b b b i [ u1 ] i n w p1 i i n w p2 "));
  for (int f = 0; f < 3; f++) {
    CHECK(write_to(UNIFORMS, 5) && pass(1, 1) && write_to(VERTICES, 6) && pass_in(2, 2, 32, 0, 0, MB_LAYER_TEX + 1));
    CHECK(pass(1, 3));
    CHECK(drain() && asked == 2 && did_say("i [ u5 p1 u6 p2 p3 ] "));
  }
  CHECK(!lost_told && !failures(&id));
  CHECK(write_to(UNIFORMS, 5) && drain() && did_say("u5 "));  // (asks less alone)
  CHECK(write_to(UNIFORMS, 5) && write_to(UNIFORMS, 6) && drain() && did_say("i [ u5 u6 ] "));

  // What needs a GL call of the host's own, or is refused in a batch, in its place and by itself.
  begin_again();
  CHECK(pass(1, 1) && pass(4, 2) && pass(4, 3) && drain() && did_say("i [ p1 ] i n w p2 i [ p3 ] "));
  CHECK(pass(1, 1) && pass_in(1, 2, 64, 0, 1, 0) && pass_in(1, 3, 64, 0, 1, 0) && drain());
  CHECK(did_say("i [ p1 ] i n w p2 i [ p3 ] "));
  for (int f = 0; f < 2; f++)
    CHECK(pass(2, 1) && pass_in(5, 2, 32, MB_GPU3D_TARGET_MIPMAPS, 1, 0) && pass(2, 3) && drain());
  CHECK(did_say("i [ p1 ] i n w p2 m i [ p3 ] i [ p1 ] i p2 m i [ p3 ] "));
  const int msaa = MB_GPU3D_TARGET_DEPTH | MB_GPU3D_TARGET_MSAA_4X;
  for (int f = 0; f < 2; f++)
    CHECK(pass_in(6, 1, 32, msaa, 1, 0) && pass_in(2, 2, 32, 0, 1, MB_LAYER_DEPTH_TEX + 6) && drain());
  CHECK(did_say("i i n w p1 i [ p2 ] i [ p1 p2 ] "));
  CHECK(pass(2, 1) && write_to(INDICES, 7) && pass(2, 2) && drain() && did_say("i [ p1 ] u7 i [ p2 ] "));
  CHECK(pass(2, 1) && mb_host_gpu3d_buffer_create(9, 0, (uint8_t *)"9", 1) && pass(2, 2) && drain());
  CHECK(did_say("i [ p1 ] b i [ p2 ] "));
  CHECK(pass(2, 1));
  mb_host_gpu3d_buffer_destroy(9);
  CHECK(pass(2, 2) && drain() && did_say("i [ p1 ] x i [ p2 ] "));
  CHECK(pass(2, 1));
  mb_host_layer_destroy(6);
  CHECK(pass(2, 2) && drain() && did_say("i [ p1 ] i [ p2 ] "));
  // (a layer the 2D renderer wrote: read, its rows are turned first; drawn in, its target is wrapped anew)
  CHECK(pass(2, 1) && upload(3, 16) && pass_in(2, 2, 32, 0, 1, MB_LAYER_TEX + 3) && drain());
  CHECK(did_say("i [ p1 ] n l i i n t p2 "));
  CHECK(pass_in(2, 3, 32, 0, 1, MB_LAYER_TEX + 3) && drain() && did_say("i [ p3 ] "));
  CHECK(upload(2, 16) && pass_in(2, 1, 16, 0, 1, 0) && pass_in(2, 2, 16, 0, 1, 0) && drain());
  CHECK(did_say("n l i i w p1 i [ p2 ] "));
  // (a picture that is there, and one not uploaded yet)
  CHECK(pass_in(1, 1, 64, 0, 1, 3) && drain() && did_say("i [ p1 ] ") && !lost_told);
  CHECK(pass_in(1, 1, 64, 0, 1, 6) && !drain() && did_say("i i ") && lost_told == 1 && lost == 1u << 1);
  CHECK(pass_in(2, 1, 16, 0, 1, MB_LAYER_TEX + 9) && !drain() && did_say("i i ") && lost_told == 2);
  CHECK(!failures(&id));

  // A device made anew in the middle, and passes the app waits for: each a batch of its own.
  begin_again();
  CHECK(pass(1, 1));
  mb_host_gpu3d_reset();
  resources();
  CHECK(pass(1, 2) && pass(1, 3) && drain() && did_say("i [ p1 ] b b b i i w p2 i [ p3 ] "));
  // (a reset from while there was no context: a new device, of which no batch is opened before it is made)
  gl3d_pending_reset = 1;
  CHECK(write_to(UNIFORMS, 1) && write_to(VERTICES, 2) && drain() && did_say("") && failures(&id) == 2);
  begin_again();
  one_thread = 1;
  gl = home;
  prog_now = gl_bound = (GLuint)home.program;
  CHECK(pass(1, 1) && pass(1, 2) && write_to(UNIFORMS, 3) && did_say("i [ p1 ] i [ p2 ] u3 "));
  end_fails = 1;
  CHECK(!pass(1, 3) && freed == 1 && !mb_layer_gl_tex(1));
  CHECK(pass(1, 4) && did_say("i [ p3 ] i n w p4 "));
  CHECK(!in_batch && !in_the_way && !memcmp(gl.vp, home.vp, sizeof gl.vp) && gl.fb == home.fb);
  one_thread = 0;

  // A batch that fails at its end: of all in it, once each, and none after it on this device.
  begin_again();
  end_fails = 2;
  CHECK(pass(3, 1) && upload(4, 16));
  CHECK(write_to(UNIFORMS, 5) && pass(1, 1) && pass(2, 2) && pass(1, 3));
  CHECK(!drain() && did_say("i [ p1 ] n l i [ u5 p1 p2 p3 ] "));
  CHECK(lost_told == 2 && lost == (1u << 1 | 1u << 2) && failures(&id) == 1 && id == UNIFORMS && freed == 1);
  CHECK(write_to(UNIFORMS, 5) && pass(1, 1) && pass(2, 2) && pass(3, 3));
  CHECK(drain() && did_say("u5 i n w p1 i n w p2 i p3 ") && lost_told == 2 && !failures(&id));
  begin_again();
  end_fails = 1;
  CHECK(pass(1, 1) && mb_host_gpu3d_sampler_create(1, 0, 0, 0, 0, 0) && pass(2, 2));
  CHECK(!drain() && did_say("i [ p1 ] i p2 ") && lost_told == 1 && lost == 1u << 1);
  begin_again();
  begin_fails = 1;
  CHECK(pass(1, 1) && pass(2, 2) && drain() && did_say("i i p1 i p2 ") && !lost_told && freed == 1);
  begin_fails = 0;
  CHECK(pass(1, 1) && pass(2, 2) && drain() && did_say("i p1 i p2 "));

  // Failure at the end while a read back is waiting: neither a visible texture nor the previous pixels.
  begin_again();
  GLuint other = mb_layer_gl_tex(1), old = mb_layer_gl_tex(2);
  end_fails = 1;
  CHECK(old && other && pass(2, 8) && read_layer(2) == 0 && !read_calls && !mb_layer_gl_tex(2));
  CHECK(lost_told == 1 && lost == 1u << 2 && mb_layer_gl_tex(1) == other && did_say("i [ p8 ] "));
  CHECK(pass(2, 9) && read_layer(2) == 32 * 32 * 4 && read_calls == 1 && did_say("i n w p9 "));
  CHECK(mb_layer_gl_tex(2) && mb_layer_gl_tex(2) != old && lost_told == 1);

  // A pass refused in a batch.
  begin_again();
  pass_fails = 2;
  CHECK(pass(1, 1) && pass(2, 2) && pass(3, 3) && !drain());
  CHECK(did_say("i [ p1 p3 ] ") && lost_told == 1 && lost == 1u << 2);
  CHECK(pass(1, 1) && pass(2, 4) && pass(3, 3) && drain() && did_say("i [ p1 ] i w p4 i [ p3 ] ") && lost_told == 1);

  // The context gone in the middle of one, and back, or a new one made in its place.
  begin_again();
  int deleted = deleted_textures;
  after_pass = go_away;
  CHECK(pass(1, 1) && pass(2, 2) && !drain() && did_say("i [ p1 ") && lost_told == 2 && in_batch);
  CHECK(!mb_layer_gl_tex(1) && mb_layer_gl_tex(2) && deleted_textures == deleted);
  current = &a_context;
  CHECK(pass(3, 3) && drain() && did_say("] i [ p3 ] ") && lost_told == 2);
  CHECK(deleted_textures == deleted + 1 && !gl3d_retired);
  after_pass = go_away;
  CHECK(pass(3, 3) && !drain() && did_say("i [ p3 ") && in_batch);
  gl3d_lost();
  CHECK(!mb_layer_gl_tex(3) && !gl3d_retired && deleted_textures == deleted + 1);
  current = &a_context;
  resources();
  CHECK(pass(3, 3) && pass(3, 4) && drain() && did_say("b b b i i n w p3 i [ p4 ] "));

  // Closing on return to the original context can itself fail. The old loss was already reported.
  begin_again();
  after_pass = go_away;
  CHECK(pass(1, 1) && !drain() && did_say("i [ p1 ") && lost_told == 1 && in_batch);
  current = &a_context;
  end_fails = 1;
  CHECK(!drain() && did_say("] ") && lost_told == 1 && !in_batch && gl3d_batch_off && freed == 1);
  CHECK(pass(2, 2) && drain() && did_say("i p2 "));

  // A synchronous caller may have no queue to drain. Close before even the next buffer write.
  begin_again();
  one_thread = 1;
  gl = home;
  prog_now = gl_bound = (GLuint)home.program;
  after_pass = go_away;
  CHECK(!pass(1, 1) && did_say("i [ p1 ") && in_batch);
  current = &a_context;
  const uint8_t byte = 3;
  GL3DRequest update = {.op = G3_UPDATE, .id = UNIFORMS, .data = &byte, .len = 1};
  CHECK(gl3d_run(&update) && did_say("] u3 ") && !in_batch && !gl3d_batch_open);
  after_pass = go_away;
  CHECK(!pass(2, 2) && did_say("i [ p2 ") && in_batch);
  current = &a_context;
  end_fails = 1;
  CHECK(!gl3d_run(&update) && did_say("] ") && !in_batch && gl3d_batch_off && freed == 1);
  CHECK(gl3d_run(&update) && did_say("u3 "));
  one_thread = 0;

  // Two-thread MB_GL3D_SYNC output copy-out: G3_NAME, G3_MEMORY, and G3_COUNTS.
  begin_again();
  mbview_cls = (jclass)&a_context;
  m_gl_sync_job = (jmethodID)&g3d_sync_calls;
  g3d_sync_calls = 0;
  CHECK(pass_in(7, 1, 32, MB_GPU3D_TARGET_DEPTH, 1, 0) && drain());
  static const uint8_t tex_px[2 * 2 * 4] = {0};
  CHECK(mb_host_gpu3d_texture_create(1, 2, 2, MB_GPU3D_FMT_RGBA8_UNORM, 1, tex_px, sizeof tex_px));
  CHECK(drain());
  char bname[16];
  memset(bname, 'z', sizeof bname);
  CHECK(mb_host_gpu3d_backend_name(bname, (int32_t)sizeof bname) == 5);
  CHECK(memcmp(bname, "gles3", sizeof "gles3") == 0 && bname[6] == 'z');
  memset(bname, 'z', sizeof bname);
  CHECK(mb_host_gpu3d_backend_name(bname, 6) == 5);
  CHECK(memcmp(bname, "gles3", sizeof "gles3") == 0 && bname[6] == 'z');
  memset(bname, 'z', sizeof bname);
  CHECK(mb_host_gpu3d_backend_name(bname, 5) == 0 && bname[0] == 'z');
  CHECK(mb_host_gpu3d_backend_name(NULL, 16) == 0);
  CHECK(mb_host_gpu3d_backend_name(bname, 0) == 0);
  CHECK(mb_host_gpu3d_rt_mem_bytes() == (uint64_t)(32u * 32u * 4u));
  int32_t counts[5] = {-1, -1, -1, -1, -1};
  mb_host_gpu3d_live_counts(counts);
  CHECK(counts[0] == 3 && counts[1] == 1 && counts[2] == 1 && counts[3] == 4 && counts[4] == 1);
  CHECK(g3d_sync_calls == 7);
  mb_host_gpu3d_texture_destroy(1);
  mb_host_layer_destroy(7);
  CHECK(drain());
  mbview_cls = NULL;
  m_gl_sync_job = NULL;

  static char with[4000], without[4000];
  batches = 0;
  for (unsigned at = 1; at <= 3000 && !failed; at++) {
    const uint32_t sizes[] = {MB_GPU3D_HOST_API_MIN_SIZE, MB_GPU3D_HOST_API_JOBS_SIZE};
    seed = at;
    gpu.struct_size = sizes[at & 1];
    int before = batches;
    made_up(without, sizeof without);
    CHECK(batches == before);
    seed = at;
    gpu.struct_size = sizeof gpu;
    made_up(with, sizeof with);
    if (strcmp(with, without)) {
      fprintf(stderr, "queue %u without batches:\n%swith:\n%s", at, without, with);
      failed++;
    }
  }
  CHECK(failed || batches > 3000);

  if (failed) {
    fprintf(stderr, "android_gpu3d_batch_test: %d checks failed\n", failed);
    return 1;
  }
  puts("android_gpu3d_batch_test: ok");
  return 0;
}
