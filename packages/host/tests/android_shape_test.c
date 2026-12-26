// Exercise both JNI paths with one cluster per UTF-16 unit, as MBText shapes plain ASCII.
// The fake VM tracks array sizes and references. Only the last cluster is read back here.
#include <assert.h>
#include <sys/resource.h>
#ifndef RUSAGE_THREAD
#define RUSAGE_THREAD 1
#endif
#include "android_host.c"

static int units, kept = 4 * 8192, local, worker, made, refs, fail_alloc, fail_string, exception;
static jstring JNICALL string_of(JNIEnv *e, const jchar *s, jsize n) {
  if (fail_string) {
    exception = 1;
    return NULL;
  }
  units = n;
  refs++;
  return (jstring)&units;
}
static jdoubleArray JNICALL doubles(JNIEnv *e, jsize n) {
  if (fail_alloc) {
    exception = 1;
    return NULL;
  }
  refs++;
  made++;
  local = n;
  return (jdoubleArray)&local;
}
static jobject JNICALL keep(JNIEnv *e, jobject a) {
  assert(a == (jobject)&local && !worker);
  worker = local;
  return (jobject)&worker;
}
static void JNICALL drop(JNIEnv *e, jobject a) {
  assert(a == (jobject)&worker);
  worker = 0;
}
static void JNICALL release(JNIEnv *e, jobject a) {
  assert(a == (jobject)&local || a == (jobject)&units);
  refs--;
}
static jboolean JNICALL pending(JNIEnv *e) { return exception; }
static void JNICALL clear(JNIEnv *e) { exception = 0; }

static jint JNICALL shape_text(JNIEnv *e, jclass c, jmethodID m, ...) {
  va_list ap;
  va_start(ap, m);
  jstring s = va_arg(ap, jstring);
  (void)va_arg(ap, jdouble);
  (void)va_arg(ap, jint);
  (void)va_arg(ap, jint);
  jdoubleArray a = va_arg(ap, jdoubleArray);
  va_end(ap);
  assert(s == (jstring)&units && (m == m_shape || m == m_shape_detached));
  int cap = *(int *)a / 4;
  return units < cap ? units : cap;
}
static void JNICALL read_rows(JNIEnv *e, jdoubleArray a, jsize start, jsize n, jdouble *dst) {
  assert(!start && n >= 4 && n <= *(int *)a);
  dst[n - 4] = n / 4 - 1;
  dst[n - 3] = 1;
  dst[n - 2] = 8;
  dst[n - 1] = 90;
}
static const struct JNINativeInterface_ table = {
    .NewString = string_of, .NewDoubleArray = doubles, .NewGlobalRef = keep, .DeleteGlobalRef = drop,
    .DeleteLocalRef = release, .ExceptionCheck = pending, .ExceptionClear = clear,
    .CallStaticIntMethod = shape_text, .GetDoubleArrayRegion = read_rows};
static JNIEnv env = &table;
static jint JNICALL get_env(JavaVM *v, void **out, jint version) {
  *out = &env;
  return JNI_OK;
}
static const struct JNIInvokeInterface_ vm_table = {.GetEnv = get_env};
static JavaVM a_vm = &vm_table;

static void check_shape(int detached, int length, int cap) {
  static struct { uint32_t hdr[2]; uint16_t s[16384]; } text;
  static struct { uint32_t hdr[2]; double data[4 * 16384 + 1]; } out;
  text.hdr[0] = length;
  out.hdr[0] = cap * 4;
  out.data[cap * 4] = -1;
  int n = detached ? mb_host_shape_detached(text.s, 16, 400, 0, out.data, cap * 4, 0)
                   : mb_host_shape(text.s, 16, 400, 0, out.data);
  assert(!refs && !exception && out.data[cap * 4] == -1);
  if (fail_alloc || fail_string) {
    assert(n == (detached ? -1 : 0));
  } else {
    if (n != (length < cap ? length : cap))
      fprintf(stderr, "detached=%d units=%d cap=%d returned=%d\n", detached, length, cap, n);
    assert(n == (length < cap ? length : cap));
    if (n) assert(out.data[4 * n - 4] == n - 1 && out.data[4 * n - 2] == 8 && out.data[4 * n - 1] == 90);
  }
}

int main(void) {
  vm = &a_vm;
  text_cls = (jclass)&table;
  m_shape = (jmethodID)&kept;
  m_shape_detached = (jmethodID)&worker;
  shape_buf = (jdoubleArray)&kept;
  for (int detached = 0; detached <= 1; detached++) {
    check_shape(detached, 0, 12);
    check_shape(detached, 8192, 8192);
    int before = made;
    check_shape(detached, 12, 16384);
    check_shape(detached, 16384, 32);
    assert(made == before);
    check_shape(detached, 8193, 8193);
    check_shape(detached, 16384, 16384);
    assert(made == before + 2 && worker <= kept);
    fail_alloc = 1;
    check_shape(detached, 16384, 16384);
    fail_alloc = 0;
    fail_string = 1;
    check_shape(detached, 16384, 16384);
    fail_string = 0;
    check_shape(detached, 12, 12);
    assert(made == before + 3);
  }
  shape_buf_let_go(&env);
  assert(!worker);
  puts("android_shape_test passed");
}
