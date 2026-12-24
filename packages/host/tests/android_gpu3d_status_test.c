// What android_host.c answers for a 3D pipeline's status while the GL thread is still working through its queue: the
// real submit, drain and status functions over a faked GPU API. Built and run by scripts/check-android-host.sh, like
// android_image_test.c (EGL's current context faked here, no GL called).
// Verifies:
// 1. A pipeline is pending until its drain ends, then ready or failed, and that end asks for a frame.
// 2. One made while the drain of a GPU reset compiles others stays pending after that drain, then is ready.
// 3. After the context is lost, a pending pipeline stays pending until the app itself resets.
// 4. A result that comes after the app's reset does not bring the old pipeline back.
// And for those compiled aside (`*_start`), by a thread in a context of its own:
// 5. The GL thread goes on meanwhile; the end asks for a frame, and that frame's status for the GL thread's answer.
// 6. A pass that draws with one is refused until the app was told it is ready. A batch is ready or failed as a whole.
// 7. One released, reset or lost with its context while it compiles is let go of; a new context has a new thread.
// 8. Without a second context, or with one no other thread can use, they are compiled by the GL thread.
// 9. The process does not exit before the thread has left the driver, and takes none after.
#include <sys/resource.h>
#ifndef RUSAGE_THREAD
#define RUSAGE_THREAD 1  // (Linux's alone)
#endif
#include "android_host.c"
#include <unistd.h>

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed++;                                                       \
    }                                                                 \
  } while (0)

static atomic_int late_exits;
int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
  if (strstr(fmt, "exit waits")) atomic_fetch_add(&late_exits, 1);
  return 0;
}
const prop_info *__system_property_find(const char *name) { return NULL; }
int __system_property_read(const prop_info *pi, char *name, char *value) { return 0; }
int __system_property_get(const char *name, char *value) { return 0; }

static int an_object;
static int no_second;  // 1: no second context. 2: one that no other thread can make current
static pthread_t gl_thread;
static atomic_int contexts, contexts_gone;
EGLint eglGetError(void) { return EGL_BAD_ALLOC; }
EGLBoolean eglBindAPI(EGLenum api) { return EGL_TRUE; }
EGLBoolean eglReleaseThread(void) { return EGL_TRUE; }
EGLSurface eglGetCurrentSurface(EGLint which) { return EGL_NO_SURFACE; }
EGLBoolean eglQueryContext(EGLDisplay d, EGLContext c, EGLint what, EGLint *v) { return *v = 7, EGL_TRUE; }
EGLBoolean eglChooseConfig(EGLDisplay d, const EGLint *a, EGLConfig *c, EGLint cap, EGLint *n) {
  CHECK(a[1] == 7);
  return *c = (EGLConfig)&an_object, *n = 1, EGL_TRUE;
}
EGLContext eglCreateContext(EGLDisplay d, EGLConfig c, EGLContext share, const EGLint *a) {
  CHECK(share == (EGLContext)&an_object && c == (EGLConfig)&an_object);
  return no_second == 1 ? EGL_NO_CONTEXT : (EGLContext)(intptr_t)(1000 + atomic_fetch_add(&contexts, 1));
}
EGLBoolean eglMakeCurrent(EGLDisplay d, EGLSurface w, EGLSurface r, EGLContext c) {
  return no_second != 2 || c == EGL_NO_CONTEXT || pthread_equal(pthread_self(), gl_thread);
}
EGLBoolean eglDestroySurface(EGLDisplay d, EGLSurface s) { return EGL_TRUE; }
EGLSurface eglCreatePbufferSurface(EGLDisplay d, EGLConfig c, const EGLint *a) { return EGL_NO_SURFACE; }
EGLBoolean eglDestroyContext(EGLDisplay d, EGLContext c) { return atomic_fetch_add(&contexts_gone, 1), EGL_TRUE; }
EGLContext eglGetCurrentContext(void) { return (EGLContext)&an_object; }
EGLDisplay eglGetCurrentDisplay(void) { return (EGLDisplay)&an_object; }

static atomic_int frames_asked, ends_told;  // (`ends_told`: of those frames, by the thread that compiles)
static pthread_key_t of_thread;
static int layers_lost;
static void JNICALL call_void(JNIEnv *e, jclass c, jmethodID m, ...) {
  frames_asked += m == m_request_frame;
  if (m == m_request_frame && pthread_getspecific(of_thread)) atomic_fetch_add(&ends_told, 1);
  if (m != m_tell) return;
  va_list ap;
  va_start(ap, m);
  layers_lost += va_arg(ap, int) == MB_OUTSIDE_LAYER_LOST;
  va_end(ap);
}
static jboolean JNICALL thrown(JNIEnv *e) { return JNI_FALSE; }
static const struct JNINativeInterface_ table = {.CallStaticVoidMethod = call_void, .ExceptionCheck = thrown};
static JNIEnv env = &table;
static jint JNICALL get_env(JavaVM *v, void **out, jint version) {
  *out = &env;
  return JNI_OK;
}
static jint JNICALL attach(JavaVM *v, void **out, void *args) { return get_env(v, out, 0); }
static const struct JNIInvokeInterface_ vm_table = {
    .GetEnv = get_env, .AttachCurrentThread = attach, .AttachCurrentThreadAsDaemon = attach};
static JavaVM a_vm = &vm_table;

// What the app does while the GL thread is inside the next pipeline's compile.
static void (*meanwhile)(void);
static int compile_fails;
static int64_t next_handle = 1;
static int64_t adopt(const mb_gpu3d_host_device *host, char **err) { return 1; }
static int caps(int64_t dev, mb_gpu3d_host_caps *out, char **err) { return MB_GPU3D_OK; }
static void close_device(int64_t dev) {}
static int64_t pipeline_new(int64_t dev, const void *desc, int64_t len, char **err) {
  void (*app)(void) = meanwhile;
  meanwhile = NULL;
  if (app) app();
  return compile_fails ? 0 : next_handle++;
}
static void destroy(int64_t dev, int64_t h) {}
static int64_t buffer_new(int64_t dev, int usage, const void *data, int64_t len, char **err) { return 0; }
static int buffer_update(int64_t dev, int64_t b, int64_t at, const void *data, int64_t len, char **err) { return 0; }
static int64_t texture_wrap(int64_t dev, const mb_gpu3d_host_texture *t, char **err) { return 0; }
static int64_t sampler_new(int64_t dev, int s, int t, int mag, int min, int cmp, char **err) { return 0; }
static int64_t rt_wrap(int64_t dev, const mb_gpu3d_host_texture *t, int depth, int samples, char **err) { return 0; }
static int render_pass(int64_t dev, int64_t rt, const void *pass, int64_t len, void *cmd, char **err) { return 0; }
// Jobs: `job_run` stays in the driver's compiler until `gate` lets one through.
static pthread_mutex_t jobs_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cv = PTHREAD_COND_INITIALIZER;
static struct { int n, ran, dropped, bad; } jobs[512];
static int jobs_n, gate, inside, aside_fails;
static int64_t job_new(int64_t dev, const void *descs, int64_t len, char **err) {
  pthread_mutex_lock(&jobs_mu);
  jobs[++jobs_n].n = ((const int32_t *)descs)[0];
  jobs[jobs_n].bad = aside_fails;
  int64_t job = jobs_n;
  pthread_mutex_unlock(&jobs_mu);
  return job;
}
// (what a driver does as a thread of its own ends: slowly, after all the thread was asked to do)
static atomic_int threads, threads_gone;
static void thread_gone(void *arg) {
  usleep(20000);
  atomic_fetch_add(&threads_gone, 1);
}
static int job_run(int64_t job) {
  if (!pthread_getspecific(of_thread)) {
    pthread_setspecific(of_thread, &threads);
    atomic_fetch_add(&threads, 1);
  }
  pthread_mutex_lock(&jobs_mu);
  int rc = MB_GPU3D_OK;
  if (jobs[job].dropped) {
    rc = -1;
  } else {
    inside++;
    pthread_cond_broadcast(&jobs_cv);
    while (!gate) pthread_cond_wait(&jobs_cv, &jobs_mu);
    gate--;
    inside--;
    jobs[job].ran = 1;
    if (jobs[job].bad) rc = -1;
  }
  pthread_mutex_unlock(&jobs_mu);
  return rc;
}
static int job_finish(int64_t dev, int64_t job, int64_t *out, int64_t cap, int32_t *at, char **err) {
  pthread_mutex_lock(&jobs_mu);
  // (let go of by the exit, a GL thread that lives on may still ask for it)
  CHECK(jobs[job].ran && !jobs[job].dropped || gl_aside_ending);
  int n = jobs[job].bad || jobs[job].dropped ? -1 : jobs[job].n;
  pthread_mutex_unlock(&jobs_mu);
  for (int i = 0; i < n; i++) out[i] = next_handle++;
  return n;
}
static void job_drop(int64_t job) {
  pthread_mutex_lock(&jobs_mu);
  jobs[job].dropped = 1;
  pthread_mutex_unlock(&jobs_mu);
}
static void in_compiler(void) {
  alarm(20);  // (a thread that never comes fails the test, not hangs it)
  pthread_mutex_lock(&jobs_mu);
  while (!inside) pthread_cond_wait(&jobs_cv, &jobs_mu);
  pthread_mutex_unlock(&jobs_mu);
}
static void let_through(int n) {
  pthread_mutex_lock(&jobs_mu);
  gate += n;
  pthread_cond_broadcast(&jobs_cv);
  pthread_mutex_unlock(&jobs_mu);
}
// Until every job so far has asked for its frame. (Its end is known a little before, so an earlier one's may still come.)
static void all_told(void) {
  alarm(20);
  while (atomic_load(&ends_told) < jobs_n) usleep(1000);
}
static int dropped(int job) {
  pthread_mutex_lock(&jobs_mu);
  int d = jobs[job].dropped;
  pthread_mutex_unlock(&jobs_mu);
  return d;
}

static int pipelines_new(int64_t dev, const void *descs, int64_t len, int64_t *out, int64_t cap, int32_t *at, char **err) {
  int n = ((const int32_t *)descs)[0];
  for (int i = 0; i < n; i++) {
    if (!(out[i] = pipeline_new(dev, NULL, 0, err))) return *at = i, -1;
  }
  return n;
}

static const mb_gpu3d_host_api gpu = {
    .struct_size = sizeof gpu,
    .version = 1,
    .device_adopt = adopt,
    .device_caps = caps,
    .device_close = close_device,
    .buffer_new = buffer_new,
    .buffer_update = buffer_update,
    .buffer_destroy = destroy,
    .texture_wrap = texture_wrap,
    .texture_destroy = destroy,
    .sampler_new = sampler_new,
    .sampler_destroy = destroy,
    .rt_wrap = rt_wrap,
    .rt_destroy = destroy,
    .pipeline_new = pipeline_new,
    .pipelines_new = pipelines_new,
    .pipeline_destroy = destroy,
    .render_pass_host = render_pass,
    .pipeline_job_new = job_new,
    .pipeline_job_run = job_run,
    .pipeline_job_finish = job_finish,
    .pipeline_job_drop = job_drop,
};

// five empty shader strings, no uniforms or textures, one 8-byte stride, one attribute, then the fixed state
static const int32_t desc[] = {0, 0, 0, 0, 0, 0, 0, 8, 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 2, 0, 1, 0, 0, 1, 0, 0};
static void create(int id) {
  CHECK(mb_host_gpu3d_pipeline_create(id, (const uint8_t *)desc, sizeof desc));
}
static void drain(void) { drain_layer_ops_up_to(&env, UINT64_MAX, 0); }
static int status(int id) { return mb_host_gpu3d_pipeline_status(id); }
static void start(int id) {
  CHECK(mb_host_gpu3d_pipeline_start(id, (const uint8_t *)desc, sizeof desc));
}
// (`more` bytes than it takes; `own`: out of its own target)
static int pass_of(int pipe, int more, int own) {
  const int32_t p[] = {1, 0, 0, 0, 0, 0, 0x3f800000, 0, 0, 32, 32, 1, pipe, 1, 1, 0, 0, 3, 0, 1, 0, 0, 0, 0, 0, 4, 4};
  const int32_t o[] = {1, 0, 0, 0, 0, 0, 0x3f800000, 0, 0, 32, 32, 1, pipe, 1, 1, 0, 0, 3, 0, 1, 0, 1,
                       0, 0, MB_LAYER_TEX + 5, 1, 0, 0, 0, 4, 4};
  return mb_host_gpu3d_pass_run(5, 32, 32, 0, (const uint8_t *)(own ? o : p), (own ? sizeof o : sizeof p) + more);
}
static int pass(int pipe) { return pass_of(pipe, 0, 0); }
// The frames the worker's end asks for, until `id` is no longer compiling as the app sees it.
static int settled(int id) {
  int st = 0;
  for (int i = 0; i < 5000 && !(st = status(id)); i++) {
    if (!layer_ops.n) usleep(1000);
    drain();
  }
  return st;
}
static void *let_go(void *asked) {
  while (!atomic_load(&late_exits)) usleep(1000);  // (`gl_aside_end` has waited long, and said so)
  let_through(1);
  return NULL;
}

static void aside(void) {
  // The GL thread goes on, a pass with the pipeline is refused, nothing of it queued.
  start(41);
  drain();
  in_compiler();
  drain();
  CHECK(status(41) == 0 && !layer_ops.n && atomic_load(&contexts) == 1);
  CHECK(!pass(41) && mb_host_gpu3d_last_error() == 0 && !layer_ops.n);
  // (its bytes cut short, or out of its own target: not to wait for, the GL thread refuses it as any other)
  for (int own = 0; own < 2; own++) {
    CHECK(pass_of(41, own ? 0 : -4, own) && layer_ops.n == 1);
    int lost = layers_lost;
    drain();
    CHECK(layers_lost == lost + 1);
  }
  CHECK(pass(32) && layer_ops.n == 1);
  drain();
  let_through(1);
  all_told();
  // (known to the GL thread alone until it was asked, once)
  CHECK(status(41) == 0 && layer_ops.n == 1 && status(41) == 0 && layer_ops.n == 1 && !pass(41));
  int asked = frames_asked;
  drain();
  CHECK(frames_asked == asked + 1 && status(41) == 1 && !layer_ops.n);
  CHECK(pass(41) && layer_ops.n == 1);
  drain();

  // Failed, and a batch: none before all.
  aside_fails = 1;
  start(42);
  let_through(1);
  CHECK(settled(42) == -1);
  aside_fails = 0;
  int32_t ids[] = {43, 44};
  int32_t frame[2 + 2 * (1 + sizeof desc / 4)];
  frame[0] = 2;
  for (int i = 0; i < 2; i++) {
    frame[1 + i * (1 + sizeof desc / 4)] = sizeof desc;
    memcpy(frame + 2 + i * (1 + sizeof desc / 4), desc, sizeof desc);
  }
  CHECK(mb_host_gpu3d_pipelines_start(ids, 2, (const uint8_t *)frame, 4 + 2 * (4 + sizeof desc)));
  drain();
  in_compiler();
  CHECK(status(43) == 0 && status(44) == 0);
  let_through(1);
  CHECK(settled(43) == 1 && status(44) == 1);

  // The queue full as the GL thread is to be asked: in the next frame.
  start(47);
  drain();
  in_compiler();  // (let through before, it may end within that drain, which then tells the app)
  let_through(1);
  all_told();
  while (mb_host_gpu3d_sampler_create(1, 0, 0, 0, 0, 0)) {
  }
  asked = frames_asked;
  CHECK(mb_host_gpu3d_last_error() == 1 && status(47) == 0 && frames_asked > asked);
  drain();
  CHECK(status(47) == 0 && layer_ops.n == 1);
  drain();
  CHECK(status(47) == 1);

  // Released while it compiles.
  start(45);
  start(46);
  drain();
  in_compiler();
  int job = jobs_n;
  mb_host_gpu3d_pipeline_destroy(45);
  drain();
  CHECK(dropped(job - 1) && !dropped(job) && status(45) == -1 && status(46) == 0);
  let_through(2);
  CHECK(settled(46) == 1 && status(45) == -1);
  CHECK(atomic_load(&contexts) == 1);

  // The app's own reset: the thread stays. The context lost: it goes, with its context, and the next has another.
  start(51);
  drain();
  in_compiler();
  job = jobs_n;
  mb_host_gpu3d_reset();
  start(52);
  drain();
  CHECK(dropped(job) && status(51) == -1 && status(52) == 0);
  let_through(2);
  CHECK(settled(52) == 1 && atomic_load(&contexts) == 1);
  start(53);
  drain();
  in_compiler();
  job = jobs_n;
  gl3d_lost();
  discard_context_layer_ops();
  CHECK(dropped(job) && status(53) == 0);
  mb_host_gpu3d_reset();
  start(54);
  drain();
  CHECK(status(53) == -1 && status(54) == 0 && atomic_load(&contexts) == 2);
  let_through(2);
  CHECK(settled(54) == 1);
  while (atomic_load(&contexts_gone) < 1) usleep(1000);

  // No second context, or none another thread can use: the GL thread compiles.
  gl_thread = pthread_self();
  for (int how = 1; how <= 2; how++) {
    gl3d_lost();
    discard_context_layer_ops();
    mb_host_gpu3d_reset();
    no_second = how;
    job = jobs_n;
    start(60 + how);
    CHECK(status(60 + how) == 0);
    drain();
    CHECK(status(60 + how) == 1 && jobs_n == job);
    no_second = 0;
  }

  // The exit: every job let go of at once, the one in the compiler waited for.
  gl3d_lost();
  discard_context_layer_ops();
  mb_host_gpu3d_reset();
  start(71);
  start(72);
  drain();
  in_compiler();
  job = jobs_n;
  pthread_t t;
  pthread_create(&t, NULL, let_go, NULL);
  gl_aside_end();
  CHECK(!inside && dropped(job) && dropped(job - 1) && !jobs[job].ran && jobs[job - 1].ran);
  CHECK(atomic_load(&contexts_gone) == atomic_load(&contexts));
  CHECK(atomic_load(&threads) > 1 && atomic_load(&threads_gone) == atomic_load(&threads));
  CHECK(atomic_load(&late_exits) == 1);
  pthread_join(t, NULL);
  gl_aside_end();
  // Asked for after it: no thread to compile it, so it fails in the end, never `Pending` for good. In another context
  // the thread that draws compiles it: no second one is made, and none left.
  start(73);
  for (int i = 0; i < 1000 && status(73) == 0; i++) drain();
  CHECK(status(73) == -1 && !inside);
  gl3d_lost();
  discard_context_layer_ops();
  mb_host_gpu3d_reset();
  job = jobs_n;
  start(74);
  drain();
  CHECK(status(74) == 1 && jobs_n == job && atomic_load(&contexts_gone) == atomic_load(&contexts));
}

static void create_12(void) { create(12); }
static void reset_and_create_32(void) {
  mb_host_gpu3d_reset();
  create(32);
}

int main(void) {
  vm = &a_vm;
  pthread_key_create(&of_thread, thread_gone);
  one_thread = 0;
  host_cls = (jclass)&an_object;
  m_request_frame = (jmethodID)&frames_asked;
  m_tell = (jmethodID)&layers_lost;
  native_cls = (jclass)&layers_lost;
  CHECK(mb_host_gpu3d_set_api(&gpu) == 1);

  create(1);
  CHECK(status(1) == 0);
  frames_asked = 0;
  drain();
  CHECK(status(1) == 1 && frames_asked == 1);
  compile_fails = 1;
  create(2);
  drain();
  compile_fails = 0;
  CHECK(status(2) == -1 && status(1) == 1 && frames_asked >= 2);

  // The GL thread is compiling 11, right after a reset in the same batch, as the app makes 12.
  mb_host_gpu3d_reset();
  CHECK(status(1) == -1);
  create(11);
  meanwhile = create_12;
  drain();
  CHECK(!meanwhile && status(11) == 1 && status(12) == 0);
  drain();
  CHECK(status(12) == 1);

  // Context lost with 21 queued: the app has not been told yet, so nothing has failed for good.
  create(21);
  discard_context_layer_ops();
  CHECK(status(21) == 0);
  discard_context_layer_ops_keep_gen();
  CHECK(status(21) == 0);
  mb_host_gpu3d_reset();
  CHECK(status(21) == -1);
  create(22);
  CHECK(status(22) == 0);
  drain();
  CHECK(status(22) == 1 && status(21) == -1);

  // The app resets while 31 compiles: its late result is dropped, 32 is made for the new device.
  create(31);
  meanwhile = reset_and_create_32;
  drain();
  CHECK(!meanwhile && status(31) == -1 && status(32) == 0);
  drain();
  CHECK(status(31) == -1 && status(32) == 1);

  aside();

  if (failed) {
    fprintf(stderr, "android_gpu3d_status_test: %d failed\n", failed);
    return 1;
  }
  printf("android_gpu3d_status_test: ok\n");
  return 0;
}
