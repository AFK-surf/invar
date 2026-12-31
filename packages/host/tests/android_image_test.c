// android_host.c's MBRAWPRE loads on a desktop, Java's side faked: JNI's function table answers what a load calls, and
// says which of Images' two ways was asked. Built and run by scripts/check-android-host.sh (JNI headers from the JDK,
// EGL's and GLES' from the NDK or the system; nothing of either is called, so what the rest of the host needs is left
// unresolved).
// Verifies:
// 1. A small MBRAWPRE image needing no downscale is ready as its load returns, at its own size, asked of Images.loadNow
//    (its texture before the next frame), and nothing is told as that is made.
// 2. One bigger than MB_RAW_PREMUL_SYNC_MAX_PIXELS, to downscale, longer than any GLES3 context is sure to take, or not
//    MBRAWPRE goes to Images.load: waiting, told once as it is uploaded.
// 3. Bytes with the magic that do not parse fail at once, no Java asked, nothing told.
// 4. One said ready whose texture then fails is told so, once; so is it in a new context (Native.imagesUntold).
// 5. No room in Java's heap: failed at once.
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
static int loads, loads_now, last_id, no_room;
static jbyteArray JNICALL new_bytes(JNIEnv *e, jsize n) { return no_room ? NULL : (jbyteArray)&an_object; }
static void JNICALL set_bytes(JNIEnv *e, jbyteArray a, jsize at, jsize n, const jbyte *b) {}
static jstring JNICALL new_string(JNIEnv *e, const char *s) { return (jstring)&an_object; }
static void JNICALL delete_ref(JNIEnv *e, jobject o) {}
static jboolean JNICALL thrown(JNIEnv *e) { return JNI_FALSE; }
static void JNICALL call_void(JNIEnv *e, jclass c, jmethodID m, ...) {
  va_list ap;
  va_start(ap, m);
  if (m == m_img_load || m == m_img_load_now) last_id = va_arg(ap, jint);
  va_end(ap);
  loads += m == m_img_load;
  loads_now += m == m_img_load_now;
}
static const struct JNINativeInterface_ table = {
    .NewByteArray = new_bytes,
    .SetByteArrayRegion = set_bytes,
    .NewStringUTF = new_string,
    .DeleteLocalRef = delete_ref,
    .ExceptionCheck = thrown,
    .CallStaticVoidMethod = call_void,
};
static JNIEnv env = &table;
static jint JNICALL get_env(JavaVM *v, void **out, jint version) {
  *out = &env;
  return JNI_OK;
}
static jint JNICALL attach(JavaVM *v, void **out, void *args) { return get_env(v, out, 0); }
static const struct JNIInvokeInterface_ vm_table = {
    .GetEnv = get_env, .AttachCurrentThread = attach, .AttachCurrentThreadAsDaemon = attach};
static JavaVM a_vm = &vm_table;

static int told, told_state;
static void tell(int32_t kind, int32_t id, int32_t state) {
  if (kind != MB_OUTSIDE_IMAGE) return;
  told++;
  told_state = state;
}

static int load(uint32_t w, uint32_t h, size_t payload, int max_px) {
  size_t n = 16 + payload;
  uint8_t *b = calloc(1, n);
  memcpy(b, "MBRAWPRE", 8);
  for (int i = 0; i < 4; i++) b[8 + i] = (uint8_t)(w >> 8 * i), b[12 + i] = (uint8_t)(h >> 8 * i);
  loads = loads_now = told = last_id = 0;
  int id = mb_host_image_load_raw_bytes(b, n, max_px);
  free(b);
  return id;
}

static void ready_at_once(uint32_t w, uint32_t h, int max_px) {
  int id = load(w, h, (size_t)w * h * 4, max_px);
  double out[4] = {0};
  CHECK(id > 0 && mb_host_image_info(id, out) == 1);
  CHECK(out[0] == w && out[1] == h && out[2] == w && out[3] == h);
  CHECK(loads_now == 1 && loads == 0 && last_id == id);
  CHECK(told == 0);
  // (its texture failed: the app is told, once, though it had read it ready)
  Java_dev_invar_Native_imageTold(&env, NULL, id, JNI_FALSE, 0, 0, w, h);
  CHECK(told == 1 && told_state == -1 && mb_host_image_info(id, out) == -1);
  Java_dev_invar_Native_imageTold(&env, NULL, id, JNI_FALSE, 0, 0, w, h);
  CHECK(told == 1);
}

static void left_to_the_pool(uint32_t w, uint32_t h, int max_px) {
  int id = load(w, h, (size_t)w * h * 4, max_px);
  double out[4] = {0};
  CHECK(id > 0 && mb_host_image_info(id, out) == 0);
  CHECK(loads == 1 && loads_now == 0 && last_id == id);
  Java_dev_invar_Native_imageTold(&env, NULL, id, JNI_TRUE, 16, 16, w, h);
  CHECK(told == 1 && told_state == 1 && mb_host_image_info(id, out) == 1);
  Java_dev_invar_Native_imageTold(&env, NULL, id, JNI_TRUE, 16, 16, w, h);
  CHECK(told == 1);
}

static void refused(uint32_t w, uint32_t h, size_t payload) {
  int id = load(w, h, payload, 64);
  double out[4] = {0};
  CHECK(id > 0 && mb_host_image_info(id, out) == -1);
  CHECK(loads == 0 && loads_now == 0 && told == 0);
}

int main(void) {
  vm = &a_vm;
  outside_cb = tell;
  m_img_load = (jmethodID)&loads;
  m_img_load_now = (jmethodID)&loads_now;
  m_img_free = (jmethodID)&an_object;

  ready_at_once(24, 24, 64);
  ready_at_once(63, 17, 0);
  ready_at_once(256, 256, 256);  // MB_RAW_PREMUL_SYNC_MAX_PIXELS exactly
  ready_at_once(2048, 1, 0);

  left_to_the_pool(257, 256, 0);
  left_to_the_pool(64, 64, 32);
  left_to_the_pool(2049, 1, 0);
  {
    const uint8_t png[8] = {0x89, 'P', 'N', 'G'};
    loads = loads_now = 0;
    double out[4];
    int id = mb_host_image_load_raw_bytes(png, sizeof png, 64);
    CHECK(mb_host_image_info(id, out) == 0 && loads == 1 && loads_now == 0);
  }

  refused(2, 2, 12);
  refused(0, 2, 0);
  refused(16385, 1, 0);

  // a new context: still ready, and its texture failing there told
  {
    int id = load(24, 24, 24 * 24 * 4, 0);
    double out[4];
    for (int i = 0; i < nimgs; i++) imgs[i].told = 0;  // (Native.imagesUntold's)
    CHECK(mb_host_image_info(id, out) == 1);
    Java_dev_invar_Native_imageTold(&env, NULL, id, JNI_FALSE, 0, 0, 24, 24);
    CHECK(told == 1 && told_state == -1);
  }

  // a failed upload is distinct from a freed image: it recovers on a later context upload (with or without imagesUntold),
  // duplicate failures stay quiet, and a truly freed image ignores late uploads even after imagesUntold.
  {
    const uint8_t png[8] = {0x89, 'P', 'N', 'G'};
    double out[4] = {0};
    int id = mb_host_image_load_raw_bytes(png, sizeof png, 64);
    told = told_state = 0;
    Java_dev_invar_Native_imageTold(&env, NULL, id, JNI_FALSE, 0, 0, 80, 60);
    CHECK(told == 1 && told_state == -1 && mb_host_image_info(id, out) == -1 && !imgs[id].freed);
    Java_dev_invar_Native_imageTold(&env, NULL, id, JNI_FALSE, 0, 0, 80, 60);
    CHECK(told == 1);
    Java_dev_invar_Native_imagesUntold(&env, NULL);
    CHECK(!imgs[id].freed && imgs[id].told == 0);
    told = told_state = 0;
    Java_dev_invar_Native_imageTold(&env, NULL, id, JNI_TRUE, 40, 30, 80, 60);
    CHECK(told == 1 && told_state == 1 && mb_host_image_info(id, out) == 1);
    CHECK(out[0] == 40 && out[1] == 30 && out[2] == 80 && out[3] == 60);

    // recovery also notifies when told is still 1 (failure -> success transition without imagesUntold)
    told = told_state = 0;
    Java_dev_invar_Native_imageTold(&env, NULL, id, JNI_FALSE, 0, 0, 80, 60);
    CHECK(told == 1 && told_state == -1 && mb_host_image_info(id, out) == -1);
    told = told_state = 0;
    Java_dev_invar_Native_imageTold(&env, NULL, id, JNI_TRUE, 40, 30, 80, 60);
    CHECK(told == 1 && told_state == 1 && mb_host_image_info(id, out) == 1);

    // truly freed image ignores late uploads even after imagesUntold
    int freed_id = mb_host_image_load_raw_bytes(png, sizeof png, 64);
    mb_host_image_free(freed_id);
    CHECK(imgs[freed_id].freed == 1 && mb_host_image_info(freed_id, out) == -1);
    Java_dev_invar_Native_imagesUntold(&env, NULL);
    CHECK(imgs[freed_id].freed == 1);
    told = told_state = 0;
    Java_dev_invar_Native_imageTold(&env, NULL, freed_id, JNI_TRUE, 40, 30, 80, 60);
    CHECK(told == 0 && mb_host_image_info(freed_id, out) == -1 && imgs[freed_id].freed == 1);
    Java_dev_invar_Native_imageTold(&env, NULL, freed_id, JNI_FALSE, 0, 0, 80, 60);
    CHECK(told == 0 && mb_host_image_info(freed_id, out) == -1 && imgs[freed_id].freed == 1);
  }

  no_room = 1;
  {
    int id = load(24, 24, 24 * 24 * 4, 0);
    double out[4];
    CHECK(mb_host_image_info(id, out) == -1 && loads_now == 0 && told == 0);
  }

  if (failed) {
    fprintf(stderr, "android_image_test: %d failed\n", failed);
    return 1;
  }
  printf("android_image_test: ok\n");
  return 0;
}
