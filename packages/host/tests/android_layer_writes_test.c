// What android_host.c does with 2D shader runs, mesh batches and shader drops while the app and the GL thread are two:
// the real submit, drain and gl_sync over a faked GL and Java's side. Built and run by scripts/check-android-host.sh,
// like android_image_test.c.
// Verifies:
// 1. A frame of them waits for the GL thread not once, asks for one frame at most, and is drawn in the order said, from
//    copies of what was passed, with the shader let go after its runs.
// 2. One that fails on the GL thread is told as its layer lost; the next write to that layer waits for its answer, and
//    is refused for as long as it fails, others still queued; once one succeeds it is queued again.
// 3. One too large to queue, or past the queue's limit, is waited for, after all queued before it.
// 4. A shader let go as the context is lost is still let go; a failure of the context before is forgotten.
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

// The GL a shader's run and a mesh's draw call. `did` says each draw: s<first uniform> or m<first vertex's x>.
static char did[400];
static size_t did_n;
static void say(char what, double v) {
  if (did_n + 16 < sizeof did) did_n += (size_t)snprintf(did + did_n, sizeof did - did_n, "%c%g ", what, v);
}
static int did_say(const char *want) {
  int same = !strcmp(did, want);
  if (!same) fprintf(stderr, "drawn: %s\n", did);
  did[did_n = 0] = 0;
  return same;
}
static int no_target, programs_deleted;
static GLuint names;
static float uniform0, vertex0;
static void make_names(GLsizei n, GLuint *out) {
  while (n-- > 0) *out++ = ++names;
}
void glGenTextures(GLsizei n, GLuint *out) { make_names(n, out); }
void glGenFramebuffers(GLsizei n, GLuint *out) { make_names(n, out); }
void glGenVertexArrays(GLsizei n, GLuint *out) { make_names(n, out); }
void glDeleteTextures(GLsizei n, const GLuint *t) {}
void glDeleteFramebuffers(GLsizei n, const GLuint *f) {}
void glDeleteProgram(GLuint p) { programs_deleted++; }
void glBindTexture(GLenum t, GLuint n) {}
void glBindFramebuffer(GLenum t, GLuint n) {}
void glBindVertexArray(GLuint n) {}
void glBindBuffer(GLenum t, GLuint n) {}
void glActiveTexture(GLenum t) {}
void glTexStorage2D(GLenum t, GLsizei l, GLenum f, GLsizei w, GLsizei h) {}
static GLenum storage_error;
void glTexStorage3D(GLenum t, GLsizei l, GLenum f, GLsizei w, GLsizei h, GLsizei d) {
  storage_error = w > 2048 ? GL_INVALID_VALUE : GL_OUT_OF_MEMORY;
}
void glTexParameteri(GLenum t, GLenum n, GLint v) {}
void glFramebufferTexture2D(GLenum t, GLenum a, GLenum tt, GLuint n, GLint l) {}
GLenum glCheckFramebufferStatus(GLenum t) { return no_target ? GL_FRAMEBUFFER_UNSUPPORTED : GL_FRAMEBUFFER_COMPLETE; }
GLenum glGetError(void) {
  GLenum error = storage_error;
  storage_error = GL_NO_ERROR;
  return error;
}
void glGetIntegerv(GLenum n, GLint *v) {
  memset(v, 0, (n == GL_VIEWPORT ? 4 : 1) * sizeof *v);
  if (n == GL_MAX_TEXTURE_SIZE) *v = 16384;
}
void glPixelStorei(GLenum p, GLint v) {}
void glTexSubImage2D(GLenum t, GLint l, GLint x, GLint y, GLsizei w, GLsizei h, GLenum f, GLenum ty, const void *px) {
  if (px && w > 0 && h > 0) say('u', ((const uint8_t *)px)[(size_t)(h - 1) * (size_t)w * 4u]);
}
void glGenerateMipmap(GLenum t) {}
void glViewport(GLint x, GLint y, GLsizei w, GLsizei h) {}
void glEnable(GLenum c) {}
void glDisable(GLenum c) {}
void glColorMask(GLboolean r, GLboolean g, GLboolean b, GLboolean a) {}
void glClearColor(GLfloat r, GLfloat g, GLfloat b, GLfloat a) {}
void glClear(GLbitfield m) {}
void glBlendEquationSeparate(GLenum c, GLenum a) {}
void glBlendFuncSeparate(GLenum a, GLenum b, GLenum c, GLenum d) {}
void glUseProgram(GLuint p) {}
void glUniform1i(GLint l, GLint v) {}
void glUniform2f(GLint l, GLfloat a, GLfloat b) {}
void glUniform4f(GLint l, GLfloat a, GLfloat b, GLfloat c, GLfloat d) {}
void glUniform4fv(GLint l, GLsizei n, const GLfloat *v) {
  if (n == 16) uniform0 = v[0];
}
void glBufferData(GLenum t, GLsizeiptr n, const void *d, GLenum u) {
  if (t == GL_ARRAY_BUFFER) vertex0 = *(const float *)d;
}
void glEnableVertexAttribArray(GLuint i) {}
void glVertexAttribPointer(GLuint i, GLint n, GLenum t, GLboolean k, GLsizei s, const void *p) {}
void glDrawArrays(GLenum m, GLint f, GLsizei n) { say('s', uniform0); }
void glDrawElements(GLenum m, GLsizei n, GLenum t, const void *p) { say('m', vertex0); }

static int an_object;
EGLContext eglGetCurrentContext(void) { return (EGLContext)&an_object; }
EGLDisplay eglGetCurrentDisplay(void) { return (EGLDisplay)&an_object; }

static int frames_asked, waits, lost_told, lost_id;
static void JNICALL call_void(JNIEnv *e, jclass c, jmethodID m, ...) {
  va_list ap;
  va_start(ap, m);
  if (m == m_request_frame) frames_asked++;
  if (m == m_tell) {
    int what = va_arg(ap, jint);
    int id = va_arg(ap, jint);
    if (what == MB_OUTSIDE_LAYER_LOST) {
      lost_told++;
      lost_id = id;
    }
  }
  va_end(ap);
}
// (MBView.glSyncJob: the GL thread does the job while the app waits)
static jint JNICALL call_int(JNIEnv *e, jclass c, jmethodID m, ...) {
  va_list ap;
  va_start(ap, m);
  jlong job = va_arg(ap, jlong);
  va_end(ap);
  waits++;
  Java_dev_invar_Native_glSyncBegan(e, c, job);
  Java_dev_invar_Native_glSyncRun(e, c, job, JNI_FALSE);
  Java_dev_invar_Native_glSyncFinish(e, c, job, 0);
  return 1;
}
static jboolean JNICALL thrown(JNIEnv *e) { return JNI_FALSE; }
static const struct JNINativeInterface_ table = {
    .CallStaticVoidMethod = call_void, .CallStaticIntMethod = call_int, .ExceptionCheck = thrown};
static JNIEnv env = &table;
static jint JNICALL get_env(JavaVM *v, void **out, jint version) {
  *out = &env;
  return JNI_OK;
}
static const struct JNIInvokeInterface_ vm_table = {.GetEnv = get_env};
static JavaVM a_vm = &vm_table;

static void shader(int id) {
  gl_shaders = realloc(gl_shaders, (size_t)(gl_shaders_n + 1) * sizeof *gl_shaders);
  gl_shaders_cap = gl_shaders_n + 1;
  gl_shaders[gl_shaders_n++] = (MBGlCustomShader){.id = id, .prog = 900 + (GLuint)id, .src = strdup("")};
}
// (what is passed is overwritten as soon as the call returns)
static int run(int id, int layer, double said) {
  double uniforms[2] = {said, 0};
  int32_t tex[1] = {MB_LAYER_TEX + 99};
  int ok = mb_host_shader_run(id, layer, 32, 16, uniforms, 2, tex, 1, 0);
  uniforms[0] = tex[0] = -1;
  return ok;
}
static int mesh(int layer, float said, int n_verts) {
  float *verts = calloc((size_t)n_verts * 4, sizeof *verts);
  int32_t indices[3] = {0, 1, 2};
  float cmds[24] = {0, 3, 0};
  verts[0] = said;
  int ok = mb_host_mesh_draw_batch(layer, 32, 16, 1, verts, n_verts, indices, 3, cmds, 1);
  verts[0] = cmds[1] = -1;
  free(verts);
  return ok;
}
static void frame(void) {
  Java_dev_invar_Native_publish(&env, NULL);
  Java_dev_invar_Native_take(&env, NULL, 1);
  drain_layer_ops_up_to(&env, taken_layer_seq(), LAYERS_FRAME);
}

int main(void) {
  vm = &a_vm;
  one_thread = 0;
  host_cls = native_cls = mbview_cls = (jclass)&an_object;
  m_gl_sync_job = (jmethodID)&waits;
  m_request_frame = (jmethodID)&frames_asked;
  m_tell = (jmethodID)&lost_told;
  gl_mesh_prog = gl_mesh_vao = gl_mesh_vbo = gl_mesh_ibo = 800;
  shader(1);
  shader(2);

  CHECK(run(1, 10, 1) && mesh(11, 2, 3) && run(2, 10, 3) && run(1, 12, 4) && mesh(10, 5, 3));
  mb_host_shader_destroy(2);
  CHECK(waits == 0 && frames_asked == 1 && did_say(""));
  frame();
  CHECK(waits == 0 && did_say("s1 m2 s3 s4 m5 "));
  CHECK(programs_deleted == 1 && gl_shaders_n == 1 && lost_told == 0);
  frames_asked = 0;
  app_in_frame = 1;
  CHECK(run(1, 10, 6));
  app_in_frame = 0;
  CHECK(frames_asked == 0);
  // a frame handed over and never taken: what was in it is drawn with the next
  Java_dev_invar_Native_publish(&env, NULL);
  CHECK(run(1, 10, 7));
  frame();
  CHECK(waits == 0 && did_say("s6 s7 "));
  CHECK(!mb_host_shader_run(1, 10, 1 << 20, 16, NULL, 0, NULL, 0, 0) && waits == 0);

  no_target = 1;
  CHECK(run(1, 20, 1) && mesh(21, 2, 3) && waits == 0);
  frame();
  CHECK(lost_told == 2 && lost_id == 21 && did_say(""));
  for (int i = 0; i < 3; i++) CHECK(!run(1, 20, 3) && !mesh(21, 4, 3));
  CHECK(waits == 6 && lost_told == 2 && did_say(""));
  no_target = 0;
  CHECK(run(1, 10, 5) && waits == 6);
  CHECK(run(1, 20, 6) && waits == 7 && did_say("s5 s6 "));
  CHECK(run(1, 20, 7) && waits == 7);
  mb_host_layer_destroy(21);
  frame();
  CHECK(mesh(21, 8, 3) && waits == 7);
  frame();
  CHECK(did_say("s7 m8 "));

  waits = 0;
  CHECK(run(1, 10, 1) && mesh(10, 2, 2 * 1024 * 1024) && waits == 1 && did_say("s1 m2 "));
  for (unsigned i = 0; i < MB_LAYER_OP_MAX_QUEUE_OPS; i++) CHECK(run(1, 10, 3));
  CHECK(waits == 1);
  CHECK(run(1, 10, 4) && waits == 2 && layer_ops.n == 0);
  did[did_n = 0] = 0;

  no_target = 1;
  CHECK(run(1, 30, 1));
  frame();
  no_target = 0;
  waits = 0;
  shader(3);
  CHECK(run(1, 10, 1));
  mb_host_shader_destroy(3);
  discard_context_layer_ops();
  discard_context_layer_ops_keep_gen();
  CHECK(run(1, 30, 2) && waits == 0);
  frame();
  CHECK(did_say("s2 ") && gl_shaders_n == 1 && gl_shaders[0].id == 1);

  // Async layer RGBA upload: queued without gl_sync wait, deep-copied, ordered with shader runs,
  // falls back to gl_sync(11) when its layer's previous write failed or when queue is full.
  waits = 0;
  lost_told = 0;
  uint8_t px_a[16] = {7, 0, 0, 255};
  uint8_t px_b[16] = {8, 0, 0, 255};
  CHECK(mb_host_layer_upload_rgba(40, 2, 2, px_a, sizeof px_a) == 1);
  px_a[0] = 99;
  CHECK(mb_host_layer_upload_rgba(40, 2, 2, px_b, sizeof px_b) == 1);
  px_b[0] = 88;
  CHECK(waits == 0 && did_say(""));
  CHECK(run(1, 40, 9) && waits == 0);
  uint8_t px_c[16] = {10, 0, 0, 255};
  CHECK(mb_host_layer_upload_rgba(40, 2, 2, px_c, sizeof px_c) == 1 && waits == 0);
  frame();
  CHECK(waits == 0 && did_say("u8 s9 u10 "));
  // Failure records layer_write_fails -> next upload waits via gl_sync(11).
  no_target = 1;
  CHECK(mb_host_layer_upload_rgba(41, 2, 2, px_c, sizeof px_c) == 1 && waits == 0);
  frame();
  CHECK(lost_told == 1 && lost_id == 41);
  CHECK(mb_host_layer_upload_rgba(41, 2, 2, px_c, sizeof px_c) == 0 && waits == 1);
  no_target = 0;
  CHECK(mb_host_layer_upload_rgba(41, 2, 2, px_c, sizeof px_c) == 1 && waits == 2);
  did[did_n = 0] = 0;

  // glSyncRun only calls surface_forget() for kind == 1 (gles_drawn_pixels).
  int non_window_kinds[] = {2, 3, 6, 7, 8, 9, 10, 11, 12};
  for (size_t k = 0; k < sizeof non_window_kinds / sizeof non_window_kinds[0]; k++) {
    MBGlSyncJob *j = mb_glsync_job_new(non_window_kinds[k], 0, 0, 0, 0, 0, 1.0, 0, 0, 1, 1, NULL, NULL, 0);
    CHECK(j != NULL);
    surface_run.shown = 1;
    Java_dev_invar_Native_glSyncRun(&env, NULL, (jlong)(intptr_t)j, JNI_FALSE);
    CHECK(surface_run.shown == 1);
    mb_glsync_job_release(j);
    mb_glsync_job_release(j);
  }
  {
    MBGlSyncJob *j = mb_glsync_job_new(1, 0, 0, 0, 0, 0, 1.0, 0, 0, 1, 1, NULL, NULL, 4);
    CHECK(j != NULL);
    surface_run.shown = 1;
    Java_dev_invar_Native_glSyncRun(&env, NULL, (jlong)(intptr_t)j, JNI_FALSE);
    CHECK(surface_run.shown == 0);
    mb_glsync_job_release(j);
    mb_glsync_job_release(j);
  }

  // A static first frame, with a square already full at 2048. Failing to grow invalidates its coordinates.
  atlas = 1;
  gl_atlas_tex_side[0] = gl_max_3d = 2048;
  int losses = atomic_load(&atlas_lost);
  float *staged = fm_present(MB_INST, 1, 1, 0, 0, 2480 / 3.25, 2017 / 3.25, 3.25);
  CHECK(staged && Java_dev_invar_Native_publish(&env, NULL));
  CHECK(Java_dev_invar_Native_take(&env, NULL, JNI_TRUE) && gl_taken.f == staged && fbuf != staged);
  CHECK(!Java_dev_invar_Native_atlasPrepareUpload(&env, NULL, JNI_FALSE, 2200, 64, 16, 16));
  CHECK(gl_atlas_side_for(0) == 2048 && atomic_load(&atlas_lost) == losses + 1);
  CHECK(Java_dev_invar_Native_atlasLowered(&env, NULL, JNI_FALSE));
  CHECK(Java_dev_invar_Native_atlasLowered(&env, NULL, JNI_TRUE));
  CHECK(!Java_dev_invar_Native_atlasLowered(&env, NULL, JNI_TRUE));
  Java_dev_invar_Native_atlasFallback(&env, NULL, JNI_TRUE);
  CHECK(!gl_taken.has && !fm_shown_ok && fbuf != staged);
  CHECK(Java_dev_invar_Native_atlasPrepareUpload(&env, NULL, JNI_FALSE, 64, 64, 16, 16));
  CHECK(!Java_dev_invar_Native_atlasPages(&env, NULL, JNI_FALSE, 2));
  CHECK(atomic_load(&atlas_lost) == losses + 2 && gl_oom_trim_pending && !gl_oom_seen);
  CHECK(Java_dev_invar_Native_atlasLowered(&env, NULL, JNI_TRUE) && gl_atlas_most(0) == 1);
  CHECK(!Java_dev_invar_Native_atlasPages(&env, NULL, JNI_FALSE, 2));
  CHECK(!Java_dev_invar_Native_atlasLowered(&env, NULL, JNI_TRUE));
  // Rejected batches can still change the pages we report. They must not invalidate text
  // when FrameMail is already presenting what fits and has not requested another layout.
  atlas_told_sync();
  int bumps = atomic_load(&atlas_lost_bumps);
  Java_dev_invar_Native_atlasRetry(&env, NULL);
  bumps++;
  CHECK(atomic_load(&atlas_lost_bumps) == bumps);
  for (int i = 0; i < 5; i++) {
    CHECK(!Java_dev_invar_Native_atlasPages(&env, NULL, JNI_FALSE, 2));
    CHECK(!Java_dev_invar_Native_atlasLowered(&env, NULL, JNI_TRUE));
    atlas_told_sync();
    CHECK(atomic_load(&atlas_lost_bumps) == bumps);
  }
  Java_dev_invar_Native_atlasRetry(&env, NULL);
  CHECK(atomic_load(&atlas_lost_bumps) == bumps + 1);

  // A queued card is considered drawn by the app. Keep its ID through consecutive rejected
  // frames and intermediate syncs, then notify once even with no layer work on the accepted frame.
  lost_told = 0;
  for (int i = 0; i < 3; ++i) {
    CHECK(mb_host_layer_render(52, 8, 8, 1, NULL, 0));
    CHECK(fm_present(MB_INST, 1, 1, 0, 0, 320, 240, 1) != NULL);
    CHECK(Java_dev_invar_Native_publish(&env, NULL));
    CHECK(Java_dev_invar_Native_take(&env, NULL, JNI_TRUE));
    Java_dev_invar_Native_atlasFallback(&env, NULL, JNI_TRUE);
    CHECK(layer_ops.n == 0 && lost_told == 0);
  }
  drain_layer_ops_up_to(&env, UINT64_MAX, LAYERS_OTHER);
  CHECK(lost_told == 0);
  frame();
  CHECK(lost_told == 1 && lost_id == 52);
  frame();
  CHECK(lost_told == 1);

  // A new surface size cannot replay even a valid retained frame. Recreating the context
  // invalidates all the old layer IDs as well as the retained frame.
  gl_kept_valid = 1;
  one_thread = 1;
  Java_dev_invar_Native_resize(&env, NULL, 2480, 2017);
  one_thread = 0;
  CHECK(!gl_kept_valid);
  CHECK(mb_host_layer_render(53, 8, 8, 1, NULL, 0));
  CHECK(!drain_layer_ops_up_to(&env, UINT64_MAX, LAYERS_REJECTED));
  CHECK(dropped_n == 1);
  gl_kept_valid = atlas_lowered = 1;
  discard_context_layer_ops();
  CHECK(!gl_kept_valid && !dropped_n && !Java_dev_invar_Native_atlasLowered(&env, NULL, JNI_TRUE));
  frame();
  CHECK(lost_told == 1);

  if (failed) {
    fprintf(stderr, "android_layer_writes_test: %d checks failed\n", failed);
    return 1;
  }
  puts("android_layer_writes_test: ok");
  return 0;
}
