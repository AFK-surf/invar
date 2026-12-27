// What android_host.c says while the app's thread waits on the GL thread for a gl_sync, and after, and what becomes of
// one that has no result: the real JNI_OnLoad, gl_sync, glSyncBegan and glSyncRun, Java's side and one GL call faked.
// Built and run by scripts/check-android-host.sh, like android_image_test.c.
// Verifies:
// 1. While it waits, a report (mb_host_recent) and the system's log line name its kind, its id, how long, and whether
//    the GL thread has begun: not yet, at the work before it, at the job itself; both say nothing once it is over.
// 2. After a slow one, its time is told once, by kind, the time before the GL thread began apart.
// 3. One the GL thread never began (timed out) or that was never queued leaves nothing waiting, and all its time is
//    before the beginning.
// 4. One with no result says why, once for refusals in a row, and lets go of its job exactly: not a reference too many
//    or too few, whether it was given up, refused, thrown out of, or asked on a thread that is not Java's.
// 5. MBView's class and method are found as the library loads, never later, and their absence is only said.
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

static char logged[300], lost[300];
static int losses;
int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(logged, sizeof logged, fmt, ap);
  va_end(ap);
  if (!strncmp(logged, "gl_sync lost: ", 14)) {
    snprintf(lost, sizeof lost, "%s", logged);
    losses++;
  }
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

enum { SLOW, ABORTED, TIMED_OUT, NOT_QUEUED, THREW };
static int way, calls, pending, described;
static MBGlSyncJob *held;  // the job of the last call, kept by a reference of this test's own
static jint JNICALL call_int(JNIEnv *e, jclass c, jmethodID m, ...) {
  va_list ap;
  va_start(ap, m);
  jlong job = va_arg(ap, jlong);
  va_end(ap);
  calls++;
  CHECK(!pending && !strcmp((const char *)c, "dev/invar/MBView") && !strcmp((const char *)m, "glSyncJob"));
  held = (MBGlSyncJob *)(intptr_t)job;
  atomic_fetch_add(&held->refs, 1);
  CHECK(says("kind=6 (shader_create) id=41 ", "GL thread has not begun it"));
  if (way == NOT_QUEUED) return 0;
  if (way == THREW) {
    pending = 1;
    return 1;  // (whatever a call that threw answers means nothing)
  }
  usleep(30000);
  if (way == ABORTED || way == TIMED_OUT) {
    Java_dev_invar_Native_glSyncFinish(e, c, job, 0);
    return way == ABORTED ? 2 : 3;
  }
  Java_dev_invar_Native_glSyncBegan(e, c, job);
  CHECK(says("kind=6 (shader_create) id=41 ", "GL thread began: at the work queued before it"));
  usleep(10000);
  Java_dev_invar_Native_glSyncRun(e, c, job, JNI_FALSE);
  Java_dev_invar_Native_glSyncFinish(e, c, job, 0);
  return 1;
}
static jboolean JNICALL thrown(JNIEnv *e) { return pending != 0; }
static void JNICALL describe(JNIEnv *e) { described += pending; }
static void JNICALL clear(JNIEnv *e) { pending = 0; }

// Classes, methods and fields are their names. None may be looked up once the library is loaded, nor with an exception
// pending (the system ends the app for that).
static int loading;
static const char *missing;
static jclass JNICALL find_class(JNIEnv *e, const char *name) {
  CHECK(loading && !pending);
  if (missing && !strcmp(name, missing)) {
    pending = 1;
    return NULL;
  }
  return (jclass)name;
}
static jmethodID JNICALL static_method(JNIEnv *e, jclass c, const char *name, const char *sig) {
  CHECK(loading && !pending && c);
  if (missing && !strcmp(name, missing)) {
    pending = 1;
    return NULL;
  }
  return (jmethodID)name;
}
static jfieldID JNICALL field(JNIEnv *e, jclass c, const char *name, const char *sig) { return (jfieldID)name; }
static jobject JNICALL global_ref(JNIEnv *e, jobject o) { return o; }
static void JNICALL drop_ref(JNIEnv *e, jobject o) {}
static jdoubleArray JNICALL doubles(JNIEnv *e, jsize n) { return (jdoubleArray)&loading; }
static jintArray JNICALL ints(JNIEnv *e, jsize n) { return (jintArray)&loading; }
static const struct JNINativeInterface_ table = {
    .CallStaticIntMethod = call_int, .ExceptionCheck = thrown, .ExceptionDescribe = describe, .ExceptionClear = clear,
    .FindClass = find_class, .GetStaticMethodID = static_method, .GetFieldID = field, .NewGlobalRef = global_ref,
    .DeleteLocalRef = drop_ref, .NewDoubleArray = doubles, .NewIntArray = ints};
static JNIEnv env = &table;
static int detached;
static jint JNICALL get_env(JavaVM *v, void **out, jint version) {
  *out = detached ? NULL : &env;
  return detached ? JNI_EDETACHED : JNI_OK;
}
static const struct JNIInvokeInterface_ vm_table = {.GetEnv = get_env};
static JavaVM a_vm = &vm_table;

// Whether Java was called for it, and its job let go of by all but this test.
static int make(int how) {
  int before = calls;
  way = how;
  held = NULL;
  lost[0] = 0;
  losses = 0;
  (void)gl_sync(6, 41, "void main(){}", 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL);
  if (!held) return 0;
  int refs = atomic_load(&held->refs);
  if (refs == 1) mb_glsync_job_release(held);
  return calls == before + 1 && refs == 1;
}
static int lost_as(const char *why) {
  return losses == 1 && strstr(lost, "kind=6 (shader_create) id=41 ") && strstr(lost, why);
}
static void load(const char *without) {
  mbview_cls = NULL;
  m_gl_sync_job = NULL;
  missing = without;
  loading = 1;
  CHECK(JNI_OnLoad(&a_vm, NULL) == JNI_VERSION_1_6 && !pending);
  loading = 0;
}

int main(void) {
  double ms[2];
  load(NULL);
  one_thread = 0;
  CHECK(silent());

  CHECK(make(SLOW) && losses == 0);
  CHECK(inside > 0);
  CHECK(strstr(logged, "gl_sync slow: kind=6 id=41 ") && strstr(logged, "until_begun="));
  CHECK(silent());
  CHECK(mb_host_gl_sync_took(ms) == 6 && ms[0] >= 30 && ms[1] >= 10 && ms[0] < 5000 && ms[1] < 5000);
  CHECK(mb_host_gl_sync_took(ms) == 0);

  CHECK(make(TIMED_OUT) && lost_as("given up: the GL thread did not take it up"));
  CHECK(silent());
  CHECK(mb_host_gl_sync_took(ms) == 6 && ms[0] >= 30 && ms[1] == 0);
  CHECK(make(ABORTED) && lost_as("given up: the view paused or lost its surface"));
  CHECK(silent());

  CHECK(make(NOT_QUEUED) && lost_as("not queued: the view is paused or has no surface"));
  CHECK(silent());
  CHECK(make(NOT_QUEUED) && losses == 0);
  CHECK(make(SLOW) && losses == 0);
  CHECK(make(NOT_QUEUED) && losses == 1);
  CHECK(make(SLOW));

  CHECK(make(THREW) && lost_as("MBView.glSyncJob threw") && described == 1 && !pending);
  CHECK(silent());
  CHECK(make(SLOW));

  detached = 1;
  CHECK(!make(SLOW) && lost_as("not a thread of Java's"));
  CHECK(silent());
  detached = 0;
  CHECK(make(SLOW));
  load("dev/invar/MBView");
  CHECK(!make(SLOW) && lost_as("no MBView.glSyncJob"));
  load("glSyncJob");
  CHECK(!make(SLOW));
  CHECK(silent());
  load(NULL);
  CHECK(make(SLOW));
  if (failed) {
    fprintf(stderr, "android_glsync_wait_test: %d checks failed\n", failed);
    return 1;
  }
  puts("android_glsync_wait_test: ok");
  return 0;
}
