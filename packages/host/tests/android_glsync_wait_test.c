// What android_host.c says while the app's thread waits on the GL thread for a gl_sync, and after: the real gl_sync,
// glSyncBegan and glSyncRun, Java's side and one GL call faked. Built and run by scripts/check-android-host.sh, like
// android_image_test.c.
// Verifies:
// 1. While it waits, a report (mb_host_recent) and the system's log line name its kind, its id, how long, and whether
//    the GL thread has begun: not yet, at the work before it, at the job itself; both say nothing once it is over.
// 2. After a slow one, its time is told once, by kind, the time before the GL thread began apart.
// 3. One the GL thread never began (timed out) or that was never queued leaves nothing waiting, and all its time is
//    before the beginning.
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

static char logged[300];
int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(logged, sizeof logged, fmt, ap);
  va_end(ap);
  return 0;
}
const prop_info *__system_property_find(const char *name) { return NULL; }
int __system_property_read(const prop_info *pi, char *name, char *value) { return 0; }
int __system_property_get(const char *name, char *value) { return 0; }

static char reported[300];
static int lines;
static void each(const char *line) {
  lines++;
  snprintf(reported, sizeof reported, "%s", line);
}
static int says(const char *kind, const char *gl) {
  int64_t ms = -1;
  lines = 0;
  reported[0] = logged[0] = 0;
  mb_host_recent(each);
  Java_dev_invar_Native_glSyncStillWaiting(NULL, NULL);
  char *at = strstr(reported, " for ");
  if (at) ms = atoll(at + 5);
  return lines == 1 && strstr(reported, kind) && strstr(reported, gl) && strstr(logged, kind) && strstr(logged, gl) &&
         ms >= 0 && ms < 60000 && !strncmp(reported, "HANG ", 5);
}
static int silent(void) {
  lines = 0;
  logged[0] = 0;
  mb_host_recent(each);
  Java_dev_invar_Native_glSyncStillWaiting(NULL, NULL);
  return lines == 0 && !logged[0];
}

// (the one GL call a shader's making begins with: the job itself under way)
static int inside;
GLuint glCreateShader(GLenum type) {
  inside++;
  CHECK(says("kind=6 (shader_create) id=41 ", "GL thread began: running it"));
  return 0;
}

enum { SLOW, TIMED_OUT, NOT_QUEUED };
static int way;
static jint JNICALL call_int(JNIEnv *e, jclass c, jmethodID m, ...) {
  va_list ap;
  va_start(ap, m);
  jlong job = va_arg(ap, jlong);
  va_end(ap);
  CHECK(says("kind=6 (shader_create) id=41 ", "GL thread has not begun it"));
  if (way == NOT_QUEUED) return 0;
  usleep(30000);
  if (way == TIMED_OUT) {
    Java_dev_invar_Native_glSyncFinish(e, c, job, 0);
    return 2;
  }
  Java_dev_invar_Native_glSyncBegan(e, c, job);
  CHECK(says("kind=6 (shader_create) id=41 ", "GL thread began: at the work queued before it"));
  usleep(10000);
  Java_dev_invar_Native_glSyncRun(e, c, job, JNI_FALSE);
  Java_dev_invar_Native_glSyncFinish(e, c, job, 0);
  return 1;
}
static jboolean JNICALL thrown(JNIEnv *e) { return JNI_FALSE; }
static const struct JNINativeInterface_ table = {.CallStaticIntMethod = call_int, .ExceptionCheck = thrown};
static JNIEnv env = &table;
static jint JNICALL get_env(JavaVM *v, void **out, jint version) {
  *out = &env;
  return JNI_OK;
}
static const struct JNIInvokeInterface_ vm_table = {.GetEnv = get_env};
static JavaVM a_vm = &vm_table;

static void make(int how) {
  way = how;
  (void)gl_sync(6, 41, "void main(){}", 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL);
}

int main(void) {
  static int an_object;
  double ms[2];
  vm = &a_vm;
  one_thread = 0;
  mbview_cls = (jclass)&an_object;
  CHECK(silent());

  make(SLOW);
  CHECK(inside > 0);
  CHECK(strstr(logged, "gl_sync slow: kind=6 id=41 ") && strstr(logged, "until_begun="));
  CHECK(silent());
  CHECK(mb_host_gl_sync_took(ms) == 6 && ms[0] >= 30 && ms[1] >= 10 && ms[0] < 5000 && ms[1] < 5000);
  CHECK(mb_host_gl_sync_took(ms) == 0);

  make(TIMED_OUT);
  CHECK(silent());
  CHECK(mb_host_gl_sync_took(ms) == 6 && ms[0] >= 30 && ms[1] == 0);

  make(NOT_QUEUED);
  CHECK(silent());
  (void)mb_host_gl_sync_took(ms);
  if (failed) {
    fprintf(stderr, "android_glsync_wait_test: %d checks failed\n", failed);
    return 1;
  }
  puts("android_glsync_wait_test: ok");
  return 0;
}
