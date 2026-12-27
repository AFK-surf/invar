#include <jni.h>
#include <stdint.h>

#define MAX_VIEWS 64

static int g_tex[MAX_VIEWS];
static float g_part_top[MAX_VIEWS];
static float g_part_height[MAX_VIEWS];
static int g_tex_calls;
static int g_part_calls;
static int g_import_calls;
static int g_destroy_calls;
static int g_live_egl;
static jlong g_next_handle = 1000;
static jlong g_forced_handle = -2;

JNIEXPORT void JNICALL Java_dev_invar_NativeViewsStateTest_nativeReset(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    for (int i = 0; i < MAX_VIEWS; i++) {
        g_tex[i] = 0;
        g_part_top[i] = 0.0f;
        g_part_height[i] = 1.0f;
    }
    g_tex_calls = 0;
    g_part_calls = 0;
    g_import_calls = 0;
    g_destroy_calls = 0;
    g_live_egl = 0;
    g_next_handle = 1000;
    g_forced_handle = -2;
}

JNIEXPORT void JNICALL Java_dev_invar_NativeViewsStateTest_nativeSetForcedImport(JNIEnv *env, jclass cls, jlong val) {
    (void)env;
    (void)cls;
    g_forced_handle = val;
}

JNIEXPORT jint JNICALL Java_dev_invar_NativeViewsStateTest_nativeBoundTex(JNIEnv *env, jclass cls, jint id) {
    (void)env;
    (void)cls;
    return (id >= 0 && id < MAX_VIEWS) ? g_tex[id] : -1;
}

JNIEXPORT jfloat JNICALL Java_dev_invar_NativeViewsStateTest_nativePartTop(JNIEnv *env, jclass cls, jint id) {
    (void)env;
    (void)cls;
    return (id >= 0 && id < MAX_VIEWS) ? g_part_top[id] : -1.0f;
}

JNIEXPORT jint JNICALL Java_dev_invar_NativeViewsStateTest_nativeLiveEgl(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    return g_live_egl;
}

JNIEXPORT jint JNICALL Java_dev_invar_NativeViewsStateTest_nativeImportCalls(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    return g_import_calls;
}

JNIEXPORT jint JNICALL Java_dev_invar_NativeViewsStateTest_nativeDestroyCalls(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    return g_destroy_calls;
}

JNIEXPORT jint JNICALL Java_dev_invar_NativeViewsStateTest_nativeTexCalls(JNIEnv *env, jclass cls) {
    (void)env;
    (void)cls;
    return g_tex_calls;
}

JNIEXPORT void JNICALL Java_dev_invar_NativeViews_texture(JNIEnv *env, jclass cls, jint id, jint tex) {
    (void)env;
    (void)cls;
    g_tex_calls++;
    if (id >= 0 && id < MAX_VIEWS) g_tex[id] = tex;
}

JNIEXPORT void JNICALL Java_dev_invar_NativeViews_part(JNIEnv *env, jclass cls, jint id, jfloat top, jfloat height) {
    (void)env;
    (void)cls;
    g_part_calls++;
    if (id >= 0 && id < MAX_VIEWS) {
        g_part_top[id] = top;
        g_part_height[id] = height;
    }
}

JNIEXPORT jlong JNICALL Java_dev_invar_NativeViews_importHardwareBuffer(JNIEnv *env, jclass cls, jobject hb, jint ext) {
    (void)env;
    (void)cls;
    (void)hb;
    (void)ext;
    g_import_calls++;
    if (g_forced_handle != -2) return g_forced_handle;
    g_live_egl++;
    return g_next_handle++;
}

JNIEXPORT void JNICALL Java_dev_invar_NativeViews_destroyEglImage(JNIEnv *env, jclass cls, jlong img) {
    (void)env;
    (void)cls;
    g_destroy_calls++;
    if (img != 0 && img != -1) g_live_egl--;
}
