// What android_host.c answers for a 3D pipeline's status while the GL thread is still working through its queue: the
// real submit, drain and status functions over a faked GPU API. Built and run by scripts/check-android-host.sh, like
// android_image_test.c (EGL's current context faked here, no GL called).
// Verifies:
// 1. A pipeline is pending until its drain ends, then ready or failed, and that end asks for a frame.
// 2. One made while the drain of a GPU reset compiles others stays pending after that drain, then is ready.
// 3. After the context is lost, a pending pipeline stays pending until the app itself resets.
// 4. A result that comes after the app's reset does not bring the old pipeline back.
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

static int an_object;
EGLContext eglGetCurrentContext(void) { return (EGLContext)&an_object; }
EGLDisplay eglGetCurrentDisplay(void) { return (EGLDisplay)&an_object; }

static int frames_asked;
static void JNICALL call_void(JNIEnv *e, jclass c, jmethodID m, ...) { frames_asked += m == m_request_frame; }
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
    .pipeline_destroy = destroy,
    .render_pass_host = render_pass,
};

static void create(int id) {
  // five empty shader strings, no uniforms or textures, one 8-byte stride, one attribute, then the fixed state
  const int32_t desc[] = {0, 0, 0, 0, 0, 0, 0, 8, 1, 0, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 2, 0, 1, 0, 0, 1, 0, 0};
  CHECK(mb_host_gpu3d_pipeline_create(id, (const uint8_t *)desc, sizeof desc));
}
static void drain(void) { drain_layer_ops_up_to(&env, UINT64_MAX, 0); }
static int status(int id) { return mb_host_gpu3d_pipeline_status(id); }

static void create_12(void) { create(12); }
static void reset_and_create_32(void) {
  mb_host_gpu3d_reset();
  create(32);
}

int main(void) {
  vm = &a_vm;
  one_thread = 0;
  host_cls = (jclass)&an_object;
  m_request_frame = (jmethodID)&frames_asked;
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

  if (failed) {
    fprintf(stderr, "android_gpu3d_status_test: %d failed\n", failed);
    return 1;
  }
  printf("android_gpu3d_status_test: ok\n");
  return 0;
}
