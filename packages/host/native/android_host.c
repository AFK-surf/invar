// Android host: the C side of android/ (dev.invar.*). Java owns the
// Activity, the GLSurfaceView, input and the input method; this file owns the
// GLES3 renderer and forwards between Java and the app's callbacks. The
// app's frames, its input and what it is told run on the app's thread (MBView's
// logic thread; a ui::Worker's work on threads of its own), the GL context is the GL thread's (what draws
// and swaps): a frame is made on the one and handed to the other (the frame
// waiting, below), what the app asks of the GL context put on the GL thread's
// queue in its order among the frames (MBView.toRender), or done there while
// the app waits (gl_sync: a read back). A run to a declared moment and
// an offscreen render's (MBView.ONE) have both on the GL thread, as before. Built by
// scripts/android.sh.
#include "web_auth.h"
#include "stylus.h"
#include <sys/resource.h>
#include <dlfcn.h>
#include <EGL/egl.h>
#include <errno.h>
#include <fcntl.h>
#include <jni.h>
#include <limits.h>
#include <GLES3/gl3.h>
#include <android/log.h>
#if defined(__ANDROID__)
#include <EGL/eglext.h>
#include <GLES2/gl2ext.h>
typedef struct AHardwareBuffer AHardwareBuffer;
#define MB_HAVE_AHB_IMPORT 1
#else
#define MB_HAVE_AHB_IMPORT 0
#endif
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include "moonbit.h"
#include "invar_env.h"
#include "post.h"
#include "term.h"
#include "app_calls.h"  // the app's own calls
#include "done_watch.h"
#include "corner_sl.h"
#include "mic_dsp.h"
#include "egl_age.h"
#include "gpu_tier.h"
#include "layer_op_queue.h"
#include "android_glsync_job.h"
#include "android_corners.h"
#include "android_frame_times.h"
#include "android_sp_present.h"
#include "locale_parse.h"
#include "key_physical.h"  // the keys as the keyboard has them, for a key catcher that asks
#include "raw_premul.h"

#define LOG(...) __android_log_print(ANDROID_LOG_INFO, "invar", __VA_ARGS__)

typedef void (*mb_frame_fn)(int32_t, double, double, double, double);
typedef void (*mb_pointer_fn)(int32_t, int32_t, double, double, int32_t);
typedef void (*mb_wheel_fn)(int32_t, double, double, double, double, int32_t);
typedef void (*mb_key_fn)(int32_t, int32_t, int32_t);
typedef void (*mb_text_fn)(int32_t, int32_t, moonbit_string_t, int32_t, int32_t);
typedef void (*mb_back_fn)(int32_t, int32_t, double, double, int32_t);
typedef int32_t (*mb_window_key_fn)(int32_t, int32_t, int32_t);
typedef int32_t (*mb_browser_popup_fn)(int32_t, int32_t, const char *);
typedef int32_t (*mb_pinch_fn)(int32_t, int32_t, double, double, double, int32_t);

static struct {
  mb_frame_fn frame;
  mb_pointer_fn pointer;
  mb_wheel_fn wheel;
  mb_key_fn key;
  mb_text_fn text;
} cb;

static JavaVM *vm;
static jclass host_cls, text_cls, images_cls, login_cls, web_auth_cls, picks_cls, views_cls, pdfs_cls, notices_cls, native_cls,
    mbview_cls;
static jmethodID m_web_auth_open, m_web_auth_scheme, m_web_auth_take_pending;
static jmethodID m_tell;
static jmethodID m_gl_sync_job;
static jmethodID m_bbox, m_bbox_detached;
static jmethodID m_reduce_motion, m_increase_contrast;
static jmethodID m_set_system_bars_hidden;
static jmethodID m_text_menu;
static jmethodID m_text_menu_own;
static jmethodID m_posted;
// (Host.clipboardSetHtmlResult; NULL with an app's Host from before it: plain text only)
static jmethodID m_clipboard_html_result;
static jmethodID m_request_frame, m_wake_after, m_frames_paced, m_start_drive, m_set_ime, m_clipboard_result, m_log, m_bench,
    m_exit, m_metrics, m_metrics_base, m_cap_height, m_shape, m_shape_detached, m_glyph, m_glyph_put, m_glyph_picture, m_atlas_put, m_generation, m_img_load, m_img_load_now, m_img_free, m_img_reload, m_bl_start, m_bl_port,
    m_bl_open, m_bl_back, m_bl_end, m_back_enabled, m_pk_start, m_pk_state, m_pk_count, m_pk_name, m_pk_bytes, m_pk_info,
    m_pk_end, m_pk_read, m_pk_release, m_drive, m_ref_begin, m_ref_text, m_ref_end, m_ref_frame, m_text_key, m_v_open, m_v_site_name, m_v_drop_partition, m_v_browser_prewarm, m_v_place, m_v_close,
    m_v_control, m_v_info, m_v_read_next, m_v_read_answer, m_v_site_next, m_v_site_body, m_v_site_head,
    m_v_site_chunk, m_v_site_end, m_v_site_state, m_v_site_load, m_v_tell, m_pdf_open, m_pdf_pages, m_pdf_size, m_pdf_load, m_pdf_close,
    m_save, m_system_dark, m_font_scale, m_native_pointing, m_keyboard, m_a11y_tree, m_set_dark, m_nt_show, m_nt_cancel, m_nt_state, m_nt_text, m_set_sideways, m_set_turnable, m_word_at,
    m_open_url, m_open_tab, m_close_tab, m_hold_words, m_clipboard_secret_result, m_clipboard_secret_off, m_over_done, m_text_scale, m_img_hold, m_img_pump, m_display_hz;
static jclass updates_cls, shares_cls, keeps_cls, holds_cls;
static jclass gallery_cls, marks_cls;
static void device_init(JNIEnv *env);  // android_device.h
static jmethodID m_mk_start, m_mk_state, m_mk_png;
// what the app is and where it keeps its data (Host.java: dataRoot, preferredLanguages, webViewAvailable, versionName)
static jmethodID m_info_data_root, m_info_languages, m_locale_compare, m_info_web_view, m_info_version_name;
static jmethodID m_window_set_exclude_from_capture;
static jclass autofills_cls;
static jmethodID m_af_able, m_af_ask, m_af_take, m_af_end;
static jclass passkeys_cls;
static jmethodID m_wa_able, m_wa_get, m_wa_out, m_wa_end;
static jclass mic_cls;
static jmethodID m_mic_start, m_mic_stop;
static jclass tilt_cls;
static jmethodID m_tilt_start, m_tilt_stop;
static pthread_mutex_t g_mic_lock = PTHREAD_MUTEX_INITIALIZER;
static MBMicDSP g_mic_dsp;
static int32_t g_mic_gen = 0;
static void mb_mic_tell_android(void);
static pthread_mutex_t g_tilt_lock = PTHREAD_MUTEX_INITIALIZER;
static int32_t g_tilt_gen = 0;
static int32_t g_tilt_state = 0;
static int32_t g_tilt_seq = 0;
static double g_tilt_pitch = 0.0, g_tilt_roll = 0.0, g_tilt_yaw = 0.0;
static int g_tilt_dirty = 0;
static void mb_tilt_tell_android(void);
void mb_host_request_frame(void);
void mb_host_wake_now(void);
static jmethodID m_face_add, m_face_add_bytes, m_face_clear, m_face_set_ligatures, m_face_set_features, m_face_set_fallback, m_ahead, m_flush,
    m_atlas_pages;
static jmethodID m_cs_known, m_cs_decode;
static jmethodID m_v_text, m_v_still, m_v_luma, m_v_lost;
static jfieldID f_luma_width, f_luma_height, f_luma_data;
static jmethodID m_ga_access, m_ga_ask, m_ga_answers, m_ga_read, m_ga_state, m_ga_rows, m_ga_end, m_pk_photo;
static jmethodID m_kp_begin, m_kp_append, m_kp_finish, m_kp_state, m_kp_where, m_kp_end;
static jmethodID m_ip_begin, m_ip_append, m_ip_finish, m_ip_end;
static jmethodID m_sh_begin, m_sh_append, m_sh_finish, m_sh_end;
static jmethodID m_up_version, m_up_fetch, m_up_apply, m_up_state, m_up_package, m_sh_share, m_sh_in, m_sh_file;
static mb_back_fn back_cb;
enum { SHAPE_KEPT_DOUBLES = 4 * 8192 };
static jdoubleArray shape_buf, small_buf;
static jintArray ahead_buf;
static int want_frame;
// A run to a declared moment (MBView's shotFrame, Native.ownClock): the app's clock is its frames', the time the
// frame being drawn (or the last one) was given.
static int own_clock;
static double frame_now;
static atomic_int g_a11y_enabled = 0;

extern int invar_main(int argc, char **argv) __attribute__((weak));

// The process's VM, for the the app core's engine (android_core.c).
JavaVM *mb_android_vm(void) { return vm; }
JavaVM *invar_android_vm(void) { return vm; }


static JNIEnv *env_(void) {
  JNIEnv *env = NULL;
  (*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6);
  return env;
}

static void init_surface_part_ab(void);

JNIEXPORT jint JNI_OnLoad(JavaVM *v, void *reserved) {
  init_surface_part_ab();
  vm = v;
  JNIEnv *env = env_();
  host_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Host"));
  native_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Native"));
  m_tell = (*env)->GetStaticMethodID(env, native_cls, "tell", "(III)V");
  // (here, as the rest are, not as gl_sync first needs it: it may be any thread's, two at once, or one whose class
  // loader does not know the app's classes)
  jclass view = (*env)->FindClass(env, "dev/invar/MBView");
  if (view) {
    mbview_cls = (*env)->NewGlobalRef(env, view);
    m_gl_sync_job = (*env)->GetStaticMethodID(env, view, "glSyncJob", "(JI)I");
    (*env)->DeleteLocalRef(env, view);
  }
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  text_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/MBText"));
  images_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Images"));
  m_request_frame = (*env)->GetStaticMethodID(env, host_cls, "requestFrame", "()V");
  m_posted = (*env)->GetStaticMethodID(env, host_cls, "posted", "()V");
  m_wake_after = (*env)->GetStaticMethodID(env, host_cls, "wakeAfter", "(D)V");
  m_frames_paced = (*env)->GetStaticMethodID(env, host_cls, "framesPaced", "(D)Z");
  m_start_drive = (*env)->GetStaticMethodID(env, host_cls, "startDrive", "(J)Z");
  m_set_ime = (*env)->GetStaticMethodID(env, host_cls, "setIme", "(ZDDDDLjava/lang/String;II)V");
  m_clipboard_result = (*env)->GetStaticMethodID(env, host_cls, "clipboardSetResult", "(Ljava/lang/String;)Z");
  m_clipboard_html_result =
      (*env)->GetStaticMethodID(env, host_cls, "clipboardSetHtmlResult", "(Ljava/lang/String;Ljava/lang/String;)Z");
  if (!m_clipboard_html_result && (*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  m_text_menu = (*env)->GetStaticMethodID(env, host_cls, "textMenu", "(ZDDDDI)V");
  m_text_menu_own = (*env)->GetStaticMethodID(env, host_cls, "textMenuOwn", "(Ljava/lang/String;)V");
  m_info_data_root = (*env)->GetStaticMethodID(env, host_cls, "dataRoot", "()Ljava/lang/String;");
  m_locale_compare = (*env)->GetStaticMethodID(env, host_cls, "localeCompare", "([B[B[B)I");
  m_info_languages = (*env)->GetStaticMethodID(env, host_cls, "preferredLanguages", "()Ljava/lang/String;");
  m_info_web_view = (*env)->GetStaticMethodID(env, host_cls, "webViewAvailable", "()Z");
  m_info_version_name = (*env)->GetStaticMethodID(env, host_cls, "versionName", "()Ljava/lang/String;");
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  m_clipboard_secret_result = (*env)->GetStaticMethodID(env, host_cls, "clipboardSecretResult", "(Ljava/lang/String;D)Z");
  m_clipboard_secret_off = (*env)->GetStaticMethodID(env, host_cls, "clipboardSecretOff", "()V");
  m_log = (*env)->GetStaticMethodID(env, host_cls, "log", "(Ljava/lang/String;)V");
  m_bench = (*env)->GetStaticMethodID(env, host_cls, "benchMode", "()I");
  m_reduce_motion = (*env)->GetStaticMethodID(env, host_cls, "reduceMotion", "()I");
  m_increase_contrast = (*env)->GetStaticMethodID(env, host_cls, "increaseContrast", "()I");
  m_exit = (*env)->GetStaticMethodID(env, host_cls, "exit", "(I)V");
  m_back_enabled = (*env)->GetStaticMethodID(env, host_cls, "backEnabled", "(Z)V");
  m_drive = (*env)->GetStaticMethodID(env, host_cls, "drive", "(ILjava/lang/String;)I");
  m_system_dark = (*env)->GetStaticMethodID(env, host_cls, "systemDark", "()Z");
  m_font_scale = (*env)->GetStaticMethodID(env, host_cls, "fontScale", "()F");
  m_display_hz = (*env)->GetStaticMethodID(env, host_cls, "displayHz", "()D");
  m_native_pointing = (*env)->GetStaticMethodID(env, host_cls, "nativePointing", "()I");
  m_keyboard = (*env)->GetStaticMethodID(env, host_cls, "keyboard", "()I");
  m_a11y_tree = (*env)->GetStaticMethodID(env, host_cls, "a11yTree", "(Ljava/lang/String;)V");
  const char *a11y_env = invar_getenv("INVAR_A11Y");
  if (a11y_env && strcmp(a11y_env, "1") == 0) atomic_store_explicit(&g_a11y_enabled, 1, memory_order_release);
  m_set_dark = (*env)->GetStaticMethodID(env, host_cls, "setDark", "(Z)V");
  m_set_sideways = (*env)->GetStaticMethodID(env, host_cls, "setSideways", "(Z)V");
  m_set_system_bars_hidden = (*env)->GetStaticMethodID(env, host_cls, "setSystemBarsHidden", "(Z)V");
  if (!m_set_system_bars_hidden && (*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  m_set_turnable = (*env)->GetStaticMethodID(env, host_cls, "setTurnable", "(Z)Z");
  m_window_set_exclude_from_capture =
      (*env)->GetStaticMethodID(env, host_cls, "windowSetExcludeFromCapture", "(IZ)Z");
  if (!m_window_set_exclude_from_capture && (*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  m_word_at = (*env)->GetStaticMethodID(env, host_cls, "wordAt", "(Ljava/lang/String;I)D");
  m_open_url = (*env)->GetStaticMethodID(env, host_cls, "openUrl", "(Ljava/lang/String;)Z");
  m_over_done = (*env)->GetStaticMethodID(env, host_cls, "overDone", "(Z)V");
  updates_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Updates"));
  m_up_version = (*env)->GetStaticMethodID(env, updates_cls, "versionCode", "()I");
  m_up_fetch = (*env)->GetStaticMethodID(env, updates_cls, "fetch", "(Ljava/lang/String;Ljava/lang/String;DLjava/lang/String;ZLjava/lang/String;)V");
  m_up_apply = (*env)->GetStaticMethodID(env, updates_cls, "apply", "(Ljava/lang/String;)V");
  m_up_package = (*env)->GetStaticMethodID(env, updates_cls, "installPackage", "(Ljava/lang/String;[B)V");
  m_up_state = (*env)->GetStaticMethodID(env, updates_cls, "state", "()Ljava/lang/String;");
  shares_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Shares"));
  m_sh_share = (*env)->GetStaticMethodID(env, shares_cls, "share", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;[B)Z");
  m_ip_begin = (*env)->GetStaticMethodID(env, updates_cls, "installPackageBegin", "(Ljava/lang/String;)I");
  m_ip_append = (*env)->GetStaticMethodID(env, updates_cls, "installPackageAppend", "(I[B)Z");
  m_ip_finish = (*env)->GetStaticMethodID(env, updates_cls, "installPackageFinish", "(I)V");
  m_ip_end = (*env)->GetStaticMethodID(env, updates_cls, "installPackageEnd", "(I)V");
  m_sh_begin = (*env)->GetStaticMethodID(env, shares_cls, "shareBegin", "(Ljava/lang/String;Ljava/lang/String;)I");
  m_sh_append = (*env)->GetStaticMethodID(env, shares_cls, "shareAppend", "(I[B)Z");
  m_sh_finish = (*env)->GetStaticMethodID(env, shares_cls, "shareFinish", "(I)Z");
  m_sh_end = (*env)->GetStaticMethodID(env, shares_cls, "shareEnd", "(I)V");
  m_sh_in = (*env)->GetStaticMethodID(env, shares_cls, "sharedIn", "()Ljava/lang/String;");
  m_sh_file = (*env)->GetStaticMethodID(env, shares_cls, "sharedFile", "(I)[B");
  m_metrics = (*env)->GetStaticMethodID(env, text_cls, "fontMetrics", "(DII[D)V");
  // (an app's MBText from before it: none, mb_host_font_metrics_base answering fontMetrics')
  m_metrics_base = (*env)->GetStaticMethodID(env, text_cls, "fontMetricsBase", "(DII[D)V");
  if (!m_metrics_base && (*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  m_cap_height = (*env)->GetStaticMethodID(env, text_cls, "fontCapHeight", "(DII)D");
  m_shape = (*env)->GetStaticMethodID(env, text_cls, "shape", "(Ljava/lang/String;DII[D)I");
  m_bbox = (*env)->GetStaticMethodID(env, text_cls, "glyphInkBBox", "(Ljava/lang/String;DII[D)I");
  m_bbox_detached = (*env)->GetStaticMethodID(env, text_cls, "glyphInkBBoxDetached", "(Ljava/lang/String;DII[DI)I");
  m_shape_detached = (*env)->GetStaticMethodID(env, text_cls, "shapeDetached", "(Ljava/lang/String;DII[DI)I");
  m_glyph = (*env)->GetStaticMethodID(env, text_cls, "glyph", "(I[D)V");
  m_glyph_put = (*env)->GetStaticMethodID(env, text_cls, "glyphPut", "(III)V");
  m_glyph_picture = (*env)->GetStaticMethodID(env, text_cls, "glyphPicture", "(I[B)Z");
  m_atlas_put = (*env)->GetStaticMethodID(env, text_cls, "atlasPut", "(IIII[B)V");
  m_generation = (*env)->GetStaticMethodID(env, text_cls, "atlasGeneration", "()I");
  m_text_key = (*env)->GetStaticMethodID(env, text_cls, "textKey", "(Ljava/lang/String;DII)I");
  m_face_add = (*env)->GetStaticMethodID(env, text_cls, "faceAdd", "(ILjava/lang/String;I)Z");
  m_face_add_bytes = (*env)->GetStaticMethodID(env, text_cls, "faceAddBytes", "(I[BI)Z");
  m_face_clear = (*env)->GetStaticMethodID(env, text_cls, "faceClear", "(I)V");
  m_face_set_ligatures = (*env)->GetStaticMethodID(env, text_cls, "faceSetLigatures", "(IZ)V");
  m_face_set_features = (*env)->GetStaticMethodID(env, text_cls, "faceSetFeatures", "(IILjava/lang/String;)V");
  m_face_set_fallback = (*env)->GetStaticMethodID(env, text_cls, "faceSetFallback", "(II)V");
  m_ahead = (*env)->GetStaticMethodID(env, text_cls, "ahead", "([II)V");
  m_flush = (*env)->GetStaticMethodID(env, text_cls, "flush", "(Z)Z");
  m_atlas_pages = (*env)->GetStaticMethodID(env, text_cls, "atlasPages", "(ZIZ)V");
  m_ref_begin = (*env)->GetStaticMethodID(env, text_cls, "refBegin", "(DDDI)V");
  m_ref_text = (*env)->GetStaticMethodID(env, text_cls, "refText", "(Ljava/lang/String;DIIDDI[D)V");
  m_ref_end = (*env)->GetStaticMethodID(env, text_cls, "refEnd", "(Ljava/lang/String;)Z");
  m_ref_frame = (*env)->GetStaticMethodID(env, text_cls, "refFrame", "(Ljava/lang/String;)Z");
  m_img_load = (*env)->GetStaticMethodID(env, images_cls, "load", "(ILjava/lang/String;[BI)V");
  m_img_load_now = (*env)->GetStaticMethodID(env, images_cls, "loadNow", "(I[BI)V");
  m_img_free = (*env)->GetStaticMethodID(env, images_cls, "free", "(I)V");
  m_img_reload = (*env)->GetStaticMethodID(env, images_cls, "reload", "()V");
  m_img_hold = (*env)->GetStaticMethodID(env, images_cls, "hold", "()V");
  m_img_pump = (*env)->GetStaticMethodID(env, images_cls, "pump", "()V");
  m_text_scale = (*env)->GetStaticMethodID(env, text_cls, "setScale", "(F)V");
  jclass auth = (*env)->FindClass(env, "dev/invar/WebAuth");
  web_auth_cls = (*env)->NewGlobalRef(env, auth);
  (*env)->DeleteLocalRef(env, auth);
  m_web_auth_open = (*env)->GetStaticMethodID(env, web_auth_cls, "open", "(Ljava/lang/String;J)Z");
  m_web_auth_scheme = (*env)->GetStaticMethodID(env, web_auth_cls, "scheme", "()Ljava/lang/String;");
  m_web_auth_take_pending = (*env)->GetStaticMethodID(env, web_auth_cls, "takePending", "()Ljava/lang/String;");
  login_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/BrowserLogin"));
  m_bl_start = (*env)->GetStaticMethodID(env, login_cls, "start", "(Ljava/lang/String;Ljava/lang/String;)I");
  m_bl_port = (*env)->GetStaticMethodID(env, login_cls, "port", "(I)I");
  m_bl_open = (*env)->GetStaticMethodID(env, login_cls, "open", "(ILjava/lang/String;)I");
  m_bl_back = (*env)->GetStaticMethodID(env, login_cls, "back", "(I)Ljava/lang/String;");
  m_bl_end = (*env)->GetStaticMethodID(env, login_cls, "end", "(I)V");
  autofills_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Autofills"));
  m_af_able = (*env)->GetStaticMethodID(env, autofills_cls, "able", "()I");
  m_af_ask = (*env)->GetStaticMethodID(env, autofills_cls, "ask", "(Ljava/lang/String;)I");
  m_af_take = (*env)->GetStaticMethodID(env, autofills_cls, "take", "()Ljava/lang/String;");
  m_af_end = (*env)->GetStaticMethodID(env, autofills_cls, "end", "()V");
  passkeys_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Passkeys"));
  m_wa_able = (*env)->GetStaticMethodID(env, passkeys_cls, "able", "()I");
  m_wa_get = (*env)->GetStaticMethodID(env, passkeys_cls, "get", "(Ljava/lang/String;)I");
  m_wa_out = (*env)->GetStaticMethodID(env, passkeys_cls, "out", "(I)Ljava/lang/String;");
  m_wa_end = (*env)->GetStaticMethodID(env, passkeys_cls, "end", "(I)V");
  mic_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Mic"));
  m_mic_start = (*env)->GetStaticMethodID(env, mic_cls, "start", "(II)Z");
  m_mic_stop = (*env)->GetStaticMethodID(env, mic_cls, "stop", "()V");
  tilt_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Tilt"));
  m_tilt_start = (*env)->GetStaticMethodID(env, tilt_cls, "start", "(I)Z");
  m_tilt_stop = (*env)->GetStaticMethodID(env, tilt_cls, "stop", "()V");
  m_open_tab = (*env)->GetStaticMethodID(env, login_cls, "openTab", "(Ljava/lang/String;)Z");
  m_close_tab = (*env)->GetStaticMethodID(env, login_cls, "closeTab", "()V");
  holds_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/LoginService"));
  m_hold_words = (*env)->GetStaticMethodID(env, holds_cls, "words",
                                          "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;)V");
  picks_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Picks"));
  m_pk_start = (*env)->GetStaticMethodID(env, picks_cls, "start", "(I)I");
  m_pk_state = (*env)->GetStaticMethodID(env, picks_cls, "state", "(I)I");
  m_pk_count = (*env)->GetStaticMethodID(env, picks_cls, "count", "(I)I");
  m_pk_name = (*env)->GetStaticMethodID(env, picks_cls, "name", "(II)Ljava/lang/String;");
  m_pk_info = (*env)->GetStaticMethodID(env, picks_cls, "info", "(II)Ljava/lang/String;");
  m_pk_bytes = (*env)->GetStaticMethodID(env, picks_cls, "bytes", "(II)[B");
  m_pk_end = (*env)->GetStaticMethodID(env, picks_cls, "end", "(I)V");
  m_pk_read = (*env)->GetStaticMethodID(env, picks_cls, "read", "(IJJ)[B");
  m_pk_release = (*env)->GetStaticMethodID(env, picks_cls, "release", "(I)V");
  keeps_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Keeps"));
  m_kp_begin = (*env)->GetStaticMethodID(env, keeps_cls, "begin", "(Ljava/lang/String;Ljava/lang/String;I)I");
  m_kp_append = (*env)->GetStaticMethodID(env, keeps_cls, "append", "(I[B)I");
  m_kp_finish = (*env)->GetStaticMethodID(env, keeps_cls, "finish", "(I)V");
  m_kp_state = (*env)->GetStaticMethodID(env, keeps_cls, "state", "(I)I");
  m_kp_where = (*env)->GetStaticMethodID(env, keeps_cls, "where", "(I)Ljava/lang/String;");
  m_kp_end = (*env)->GetStaticMethodID(env, keeps_cls, "end", "(I)V");
  marks_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Marks"));
  m_mk_start = (*env)->GetStaticMethodID(env, marks_cls, "start", "([BLjava/lang/String;)I");
  m_mk_state = (*env)->GetStaticMethodID(env, marks_cls, "state", "(I)I");
  m_mk_png = (*env)->GetStaticMethodID(env, marks_cls, "png", "(I)[B");
  gallery_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Gallery"));
  m_ga_access = (*env)->GetStaticMethodID(env, gallery_cls, "access", "()I");
  m_ga_ask = (*env)->GetStaticMethodID(env, gallery_cls, "ask", "()V");
  m_ga_answers = (*env)->GetStaticMethodID(env, gallery_cls, "answers", "()I");
  m_ga_read = (*env)->GetStaticMethodID(env, gallery_cls, "read", "()I");
  m_ga_state = (*env)->GetStaticMethodID(env, gallery_cls, "readState", "(I)I");
  m_ga_rows = (*env)->GetStaticMethodID(env, gallery_cls, "readRows", "(I)Ljava/lang/String;");
  m_ga_end = (*env)->GetStaticMethodID(env, gallery_cls, "readEnd", "(I)V");
  m_pk_photo = (*env)->GetStaticMethodID(env, picks_cls, "photo", "(Ljava/lang/String;)I");
  views_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/NativeViews"));
  m_v_open = (*env)->GetStaticMethodID(env, views_cls, "open", "(ILjava/lang/String;)I");
  m_v_site_name = (*env)->GetStaticMethodID(env, views_cls, "siteName", "(Ljava/lang/String;)V");
  m_v_drop_partition = (*env)->GetStaticMethodID(env, views_cls, "dropPartition", "(Ljava/lang/String;)V");
  m_v_browser_prewarm = (*env)->GetStaticMethodID(env, views_cls, "browserPrewarm", "(Ljava/lang/String;Z)V");
  m_v_place = (*env)->GetStaticMethodID(env, views_cls, "place", "(IFFFFFFFFFFFFZ)V");
  m_v_close = (*env)->GetStaticMethodID(env, views_cls, "close", "(I)V");
  m_v_lost = (*env)->GetStaticMethodID(env, views_cls, "lost", "()V");
  m_v_control = (*env)->GetStaticMethodID(env, views_cls, "control", "(IID)V");
  m_v_info = (*env)->GetStaticMethodID(env, views_cls, "info", "(I[D)I");
  m_v_read_next = (*env)->GetStaticMethodID(env, views_cls, "readNext", "(I[D)I");
  m_v_read_answer = (*env)->GetStaticMethodID(env, views_cls, "readAnswer", "(II[BDZ)V");
  m_v_site_next = (*env)->GetStaticMethodID(env, views_cls, "siteNext", "(I)Ljava/lang/String;");
  m_v_site_body = (*env)->GetStaticMethodID(env, views_cls, "siteBody", "(II)[B");
  m_v_site_head = (*env)->GetStaticMethodID(env, views_cls, "siteHead", "(IIILjava/lang/String;)V");
  m_v_site_chunk = (*env)->GetStaticMethodID(env, views_cls, "siteChunk", "(II[B)V");
  m_v_site_end = (*env)->GetStaticMethodID(env, views_cls, "siteEnd", "(IILjava/lang/String;)V");
  m_v_site_state = (*env)->GetStaticMethodID(env, views_cls, "siteState", "(I)Ljava/lang/String;");
  m_v_site_load = (*env)->GetStaticMethodID(env, views_cls, "siteLoad", "(ILjava/lang/String;)V");
  m_v_tell = (*env)->GetStaticMethodID(env, views_cls, "tell", "(IILjava/lang/String;)V");
  m_save = (*env)->GetStaticMethodID(env, views_cls, "save", "(Ljava/lang/String;[B)Z");
  m_v_text = (*env)->GetStaticMethodID(env, views_cls, "text", "(II)Ljava/lang/String;");
  m_cs_known = (*env)->GetStaticMethodID(env, host_cls, "charsetKnown", "(Ljava/lang/String;)Z");
  m_cs_decode = (*env)->GetStaticMethodID(env, host_cls, "charsetDecode", "([BLjava/lang/String;)Ljava/lang/String;");
  m_v_still = (*env)->GetStaticMethodID(env, views_cls, "still", "(I)[B");
  m_v_luma = (*env)->GetStaticMethodID(env, views_cls, "luma", "(I)Ldev/invar/CameraLuma$Frame;");
  jclass luma_cls = (*env)->FindClass(env, "dev/invar/CameraLuma$Frame");
  f_luma_width = (*env)->GetFieldID(env, luma_cls, "width", "I");
  f_luma_height = (*env)->GetFieldID(env, luma_cls, "height", "I");
  f_luma_data = (*env)->GetFieldID(env, luma_cls, "data", "[B");
  (*env)->DeleteLocalRef(env, luma_cls);
  pdfs_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Pdfs"));
  m_pdf_open = (*env)->GetStaticMethodID(env, pdfs_cls, "open", "([B)I");
  m_pdf_pages = (*env)->GetStaticMethodID(env, pdfs_cls, "pages", "(I)I");
  m_pdf_size = (*env)->GetStaticMethodID(env, pdfs_cls, "pageSize", "(II[D)V");
  m_pdf_load = (*env)->GetStaticMethodID(env, pdfs_cls, "pageLoad", "(IIII)V");
  m_pdf_close = (*env)->GetStaticMethodID(env, pdfs_cls, "close", "(I)V");
  notices_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Notices"));
  m_nt_show = (*env)->GetStaticMethodID(env, notices_cls, "show",
                                        "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Z)V");
  m_nt_cancel = (*env)->GetStaticMethodID(env, notices_cls, "cancel", "(Ljava/lang/String;)V");
  m_nt_state = (*env)->GetStaticMethodID(env, notices_cls, "state", "(I)I");
  m_nt_text = (*env)->GetStaticMethodID(env, notices_cls, "text", "(I)Ljava/lang/String;");
  jdoubleArray shape = (*env)->NewDoubleArray(env, SHAPE_KEPT_DOUBLES);
  if (!shape) return JNI_ERR;
  shape_buf = (*env)->NewGlobalRef(env, shape);
  (*env)->DeleteLocalRef(env, shape);
  if (!shape_buf) return JNI_ERR;
  small_buf = (*env)->NewGlobalRef(env, (*env)->NewDoubleArray(env, 16));
  ahead_buf = (*env)->NewGlobalRef(env, (*env)->NewIntArray(env, 4096));
  device_init(env);
  return JNI_VERSION_1_6;
}

static jstring jstr(JNIEnv *env, moonbit_string_t s) {
  return (*env)->NewString(env, (const jchar *)s, Moonbit_array_length(s));
}

static jbyteArray jbytes(JNIEnv *env, moonbit_bytes_t data);

static moonbit_string_t mstr(JNIEnv *env, jstring s) {
  jsize n = (*env)->GetStringLength(env, s);
  moonbit_string_t out = moonbit_make_string_raw(n);
  (*env)->GetStringRegion(env, s, 0, n, (jchar *)out);
  return out;
}

// ---------------------------------------------------------------------------
// Images: dev.invar.Images decodes them on background threads and uploads
// them on the GL thread. What the app reads of them (imgs) is the app's
// thread's alone; their textures (img_texs) the GL thread's alone, an upload
// told to the app after it (Native.imageTold).

typedef struct {
  int state;  // 0 decoding, 1 ready, -1 failed
  int w, h, ow, oh;
  int told;   // its decode told to the app (outside_cb), once: not again when decoded anew for a new context
  int freed;  // let go by mb_host_image_free: later uploads are ignored (distinct from a recoverable -1 failure)
} mb_image;

// a stream's texture (Streams.java; its instances' image is MB_STREAM_TEX + its id: packages/hostapi/src/stream.pion), and a
// native view's picture (NativeViews.Picture; MB_VIEW_TEX + its id: packages/hostapi/src/host.pion view_tex_base), below
#define MB_STREAM_TEX 4194304
#define MB_VIEW_TEX 8388608

static mb_image *imgs;  // by id; ids are not reused (the app's thread)
static int nimgs, img_cap;
// (the GL thread) each image's texture, its mipmap levels (ImageMips.configure: 1 for level 0 alone), and whether
// it was freed (its texture let go as it comes, if after)
static GLuint *img_texs;
static int *img_mips;
static int *img_w;
static int *img_h;
static uint8_t *img_gone;
static int img_tex_cap;

// INVAR_IMAGE_LOG=1 (or debug.invar.image_log 1, the app started anew): where each image is on its way to the screen,
// on the log, to tell a slow decode, a long queue and a frame never asked for apart. Each image's stages (asked, queued:
// Images.java, uploaded, told, drawn: the first frame with it), and each frame's counts: as the app makes it (`made`:
// images drawn, still waiting, failed) and as the GL thread draws it (`shown`: images drawn, those with no texture).
// `ms` is CLOCK_MONOTONIC's. Asked once, as the first image is loaded or frame made.
static int image_log(void);
static double image_log_ms(void);
#define IMAGE_LOG(...)                 \
  do {                                 \
    if (image_log()) LOG(__VA_ARGS__); \
  } while (0)
static uint8_t *img_seen;  // (GL thread, the log alone) by id: drawn once already
static int img_seen_cap;

// whether image `id` has a slot (grown to hold it); none for an id that is no image's (above MB_STREAM_TEX: a
// stream's or a native view's picture) or out of memory: the arrays kept as they were
static int img_texs_hold(int id) {
  if (id <= 0 || id > MB_STREAM_TEX) return 0;
  if (id < img_tex_cap) return 1;
  int cap = img_tex_cap ? img_tex_cap : 256;
  while (cap <= id) {
    if (cap > INT_MAX / 2) return 0;
    cap *= 2;
  }
  // (never wrapped round where size_t is 32 bits)
  if ((size_t)cap > SIZE_MAX / sizeof *img_texs || (size_t)cap > SIZE_MAX / sizeof *img_mips ||
      (size_t)cap > SIZE_MAX / sizeof *img_w || (size_t)cap > SIZE_MAX / sizeof *img_h) return 0;
  GLuint *texs = realloc(img_texs, (size_t)cap * sizeof *img_texs);
  if (!texs) return 0;
  img_texs = texs;
  int *mips = realloc(img_mips, (size_t)cap * sizeof *img_mips);
  if (!mips) return 0;
  img_mips = mips;
  int *ws = realloc(img_w, (size_t)cap * sizeof *img_w);
  if (!ws) return 0;
  img_w = ws;
  int *hs = realloc(img_h, (size_t)cap * sizeof *img_h);
  if (!hs) return 0;
  img_h = hs;
  uint8_t *gone = realloc(img_gone, (size_t)cap);
  if (!gone) return 0;
  img_gone = gone;
  memset(img_texs + img_tex_cap, 0, (size_t)(cap - img_tex_cap) * sizeof *img_texs);
  memset(img_mips + img_tex_cap, 0, (size_t)(cap - img_tex_cap) * sizeof *img_mips);
  memset(img_w + img_tex_cap, 0, (size_t)(cap - img_tex_cap) * sizeof *img_w);
  memset(img_h + img_tex_cap, 0, (size_t)(cap - img_tex_cap) * sizeof *img_h);
  memset(img_gone + img_tex_cap, 0, (size_t)(cap - img_tex_cap));
  img_tex_cap = cap;
  return 1;
}

#define MB_LAYER_TEX 12582912
static GLuint stream_tex(int id);
static GLuint mb_layer_gl_tex(int id);
static void streams_lost(JNIEnv *env);
static GLuint view_tex(int id);
static void view_parts_in(int tid, int32_t start, int32_t end);
static void views_lost(JNIEnv *env);

// The native views kept under the canvas, not drawn in it: a stream's on its layer (kind 4, StreamLayer.java): where
// one shows, the canvas is taken away (gles_render.h: its picture one white texel, its coverage what is drawn), the
// layer under the surface seen there.
#define MB_VIEWS_UNDER 1
static uint8_t *views_under;  // by id (said on the app's thread, read on the GL thread's: under views_under_mu)
static int views_under_cap;
static pthread_mutex_t views_under_mu = PTHREAD_MUTEX_INITIALIZER;
static GLuint white_tex;  // in the context now; 0 once it is lost
static int view_under(int tid) {
  int id = tid - MB_VIEW_TEX;
  pthread_mutex_lock(&views_under_mu);
  int under = id > 0 && id < views_under_cap && views_under[id];
  pthread_mutex_unlock(&views_under_mu);
  return under;
}

JNIEXPORT void JNICALL Java_dev_invar_StreamLayer_under(JNIEnv *env, jclass c, jint id, jboolean on) {
  if (id <= 0) return;
  pthread_mutex_lock(&views_under_mu);
  if (id >= views_under_cap) {
    int cap = views_under_cap ? views_under_cap : 16;
    while (cap <= id) cap *= 2;
    views_under = realloc(views_under, (size_t)cap);
    memset(views_under + views_under_cap, 0, (size_t)(cap - views_under_cap));
    views_under_cap = cap;
  }
  views_under[id] = on ? 1 : 0;
  pthread_mutex_unlock(&views_under_mu);
}

static GLuint image_tex(int id) {
  if (id > MB_LAYER_TEX) return mb_layer_gl_tex(id - MB_LAYER_TEX);
  if (id > MB_VIEW_TEX && view_under(id)) {
    if (!white_tex) {
      static const uint8_t white[4] = {255, 255, 255, 255};
      glGenTextures(1, &white_tex);
      glBindTexture(GL_TEXTURE_2D, white_tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    return white_tex;
  }
  if (id > MB_VIEW_TEX) return view_tex(id - MB_VIEW_TEX);
  if (id > MB_STREAM_TEX) return stream_tex(id - MB_STREAM_TEX);
  return id > 0 && id < img_tex_cap ? img_texs[id] : 0;
}

// MBView's app thread makes the frames and the GL thread draws them (Native.twoThreads), or both are the GL thread's
// (MBView.ONE: a run to a declared moment, an offscreen render's)
static int one_thread = 1;

// a new context has none of the old textures (GL thread): forget them and decode again; each told the app again as it
// is uploaded anew (Native.imageTold: its `told` cleared first, Native.imagesUntold on the app's thread), so what
// draws it is drawn again then, not left as the frames drawn without it had it. With two threads the decoding again is
// asked on the app's thread right after the `told` are cleared (MBView.contextMade), so no upload's telling can come
// before that clearing there.
static int img_context;  // (GL thread) how many contexts were lost with the images' textures
JNIEXPORT jint JNICALL Java_dev_invar_Native_imagesContext(JNIEnv *env, jclass c) { return img_context; }

static int images_lost(JNIEnv *env) {
  static int first = 1;
  if (first) {
    first = 0;
    return 0;
  }
  if (img_tex_cap) {
    memset(img_texs, 0, (size_t)img_tex_cap * sizeof *img_texs);
    memset(img_mips, 0, (size_t)img_tex_cap * sizeof *img_mips);
    memset(img_w, 0, (size_t)img_tex_cap * sizeof *img_w);
    memset(img_h, 0, (size_t)img_tex_cap * sizeof *img_h);
  }
  img_context++;
  white_tex = 0;
  if (one_thread) (*env)->CallStaticVoidMethod(env, images_cls, m_img_reload);
  streams_lost(env);
  views_lost(env);
  return 1;
}

static void discard_context_layer_ops(void);
static void discard_context_layer_ops_keep_gen(void);
static void (*outside_cb)(int32_t, int32_t, int32_t);
enum { MB_OUTSIDE_IMAGE = 1, MB_OUTSIDE_VIEW = 2, MB_OUTSIDE_POSTED = 11, MB_OUTSIDE_STREAMED = 12, MB_OUTSIDE_MIC = 20, MB_OUTSIDE_TILT = 21, MB_OUTSIDE_GPU_RESET = 22, MB_OUTSIDE_LAYER_LOST = 27, MB_OUTSIDE_GPU3D_FAILED = 30 };

// (the app's thread) every image's decode to be told again as it is uploaded into the new context,
// and offscreen GPU surfaces (e.g. GpuCanvas) notified to re-render after EGL context loss.
JNIEXPORT void JNICALL Java_dev_invar_Native_imagesUntold(JNIEnv *env, jclass c) {
  // Drop work made against the old atlas before notifying the app to rebuild.
  // In two-thread mode the GL thread already bumped ctx_gen; do not bump it a second time here.
  if (one_thread) discard_context_layer_ops();
  else discard_context_layer_ops_keep_gen();
  for (int i = 1; i < nimgs; i++) {
    if (!imgs[i].freed) imgs[i].told = 0;
  }
  if (outside_cb) outside_cb(MB_OUTSIDE_GPU_RESET, 0, 0);
}

static int image_new(void) {
  if (nimgs == 0) nimgs = 1;  // 0 is no image
  if (nimgs >= img_cap) {
    img_cap = img_cap ? img_cap * 2 : 256;
    imgs = realloc(imgs, (size_t)img_cap * sizeof *imgs);
  }
  imgs[nimgs] = (mb_image){0};
  return nimgs++;
}

// ---------------------------------------------------------------------------
// Renderer: GLES 3's (gles_render.h, Linux's too), in the GLSurfaceView's context; the glyphs' atlases written by
// MBText (MBText.flush, as a frame is presented).

// the app on its own thread: what a frame says differs goes with it to the GL thread, a read back done there (the frame
// waiting, gl_sync, below)
#define MB_HOST_THREADS 1
// the programs the GL thread has none of made ahead on a thread of their own (progs_ahead_start below)
#define MB_PROGS_AHEAD 1
// Android draws a slide's frames alone on the GL thread while the app sleeps (@hostapi.self_drive, groups.h mb_drive)
#define MB_DRIVE_HOST
// the levels the renderer's 5x5 Catmull-Rom may pick from (u_img_mips) for picture `id`: an image's as uploaded, 1 for
// anything else (the white texel, a stream's or a native view's picture) or an image not uploaded
#define MB_IMAGE_MIPS_DEFINED 1
static int image_mips(int id) {
  return (id > 0 && id <= MB_STREAM_TEX && id < img_tex_cap && img_texs[id] && img_mips[id] > 0) ? img_mips[id] : 1;
}
static int image_gl_dims(int id, int *w, int *h) {
  if (id <= 0 || id >= img_tex_cap || !img_texs[id] || img_w[id] <= 0 || img_h[id] <= 0) return 0;
  *w = img_w[id];
  *h = img_h[id];
  return 1;
}

static _Thread_local int gl_sync_last_started;
static MBGlSyncWait gl_sync_wait;
static int32_t gl_sync(int kind, int id, const void *in, int32_t count, double r, double g, double b, double scale,
                       int32_t x, int32_t y, int32_t w, int32_t h, void *out);
static int32_t gl3d_async_submit(const void *req_ptr, int32_t *err_out);
static int32_t gl3d_async_take_failures(int32_t *out_pairs, int32_t max_pairs);
static int32_t gl3d_async_pipe_status(int32_t id);
static void gl3d_async_mark_pipes_ready(const void *req_ptr);
#define MB_GL3D_ASYNC 1
#define MB_GL3D_IS_ONE_THREAD() (one_thread)
#define MB_GL3D_ASYNC_SUBMIT gl3d_async_submit
#define MB_GL3D_ASYNC_TAKE_FAILS gl3d_async_take_failures
#define MB_GL3D_ASYNC_PIPE_STATUS gl3d_async_pipe_status
#define MB_GL3D_ASYNC_MARK_PIPES_READY gl3d_async_mark_pipes_ready
void mb_images_upload(void);
#define MB_GL3D_IMAGES 1
#define MB_GL3D_IMAGE_DIMS image_gl_dims
#define MB_GL3D_LAST_STARTED() (gl_sync_last_started)
#include "gles_render.h"
// (frame_mail.h's, below: whether the surface shows the frame kept whole, told as it is drawn, made or sized anew)
static void fm_shown(int ok);

// ---- The frames a slide drawn alone (@hostapi.self_drive, groups.h's mb_drive) ----
// Shared between the app thread (group_way, self_drive, present, group_set/drop) and the GL thread (drawDrive).
// Holding drive_mu while stopping acts as a barrier against any in-flight GL-thread group expansion.
static pthread_mutex_t drive_mu = PTHREAD_MUTEX_INITIALIZER;
static mb_drive drive;
static float *drive_out;
static int32_t drive_out_cap;
static double drive_r, drive_g, drive_b, drive_w, drive_h, drive_scale;
static int64_t drive_gen = 0;
static atomic_int drive_active = 0;
static atomic_llong drive_frames = 0;
void (*mb_render_drive_seen)(double at, const float *inst, int32_t n);

static void drive_stop_locked(void) {
  mb_drive_stop(&drive);
  drive_gen++;
  atomic_store_explicit(&drive_active, 0, memory_order_release);
}

static void drive_stop(void) {
  pthread_mutex_lock(&drive_mu);
  drive_stop_locked();
  pthread_mutex_unlock(&drive_mu);
}

static void mb_drive_group_said(void) { drive_stop(); }

#ifdef MB_PROGS_AHEAD
// Programs made ahead (gles_render.h gl_progs_ahead): a thread of their own, low in priority, in a context of its own
// that shares the GL thread's objects (made with the same config, current with no surface, else a pixel's pbuffer). EGL
// is GLSurfaceView's, in the process already: its calls looked up there, nothing linked for them (as latencyFrame's).
typedef struct {
  EGLDisplay (*current_display)(void);
  EGLContext (*current_context)(void);
  EGLBoolean (*query_context)(EGLDisplay, EGLContext, EGLint, EGLint *);
  EGLBoolean (*choose_config)(EGLDisplay, const EGLint *, EGLConfig *, EGLint, EGLint *);
  EGLContext (*create_context)(EGLDisplay, EGLConfig, EGLContext, const EGLint *);
  EGLSurface (*create_pbuffer)(EGLDisplay, EGLConfig, const EGLint *);
  EGLBoolean (*make_current)(EGLDisplay, EGLSurface, EGLSurface, EGLContext);
  EGLBoolean (*destroy_surface)(EGLDisplay, EGLSurface);
  EGLBoolean (*destroy_context)(EGLDisplay, EGLContext);
  EGLBoolean (*release_thread)(void);
  EGLint (*get_error)(void);
} ahead_egl;
static ahead_egl aegl;

typedef struct {
  EGLDisplay dpy;
  EGLContext share;
  EGLint config_id;
  unsigned gen;
} ahead_job;

static int ahead_egl_found(void) {
  static int found = -1;
  if (found >= 0) return found;
  found = 0;
  void *egl = dlopen("libEGL.so", RTLD_NOW);
  if (!egl) return 0;
  *(void **)&aegl.current_display = dlsym(egl, "eglGetCurrentDisplay");
  *(void **)&aegl.current_context = dlsym(egl, "eglGetCurrentContext");
  *(void **)&aegl.query_context = dlsym(egl, "eglQueryContext");
  *(void **)&aegl.choose_config = dlsym(egl, "eglChooseConfig");
  *(void **)&aegl.create_context = dlsym(egl, "eglCreateContext");
  *(void **)&aegl.create_pbuffer = dlsym(egl, "eglCreatePbufferSurface");
  *(void **)&aegl.make_current = dlsym(egl, "eglMakeCurrent");
  *(void **)&aegl.destroy_surface = dlsym(egl, "eglDestroySurface");
  *(void **)&aegl.destroy_context = dlsym(egl, "eglDestroyContext");
  *(void **)&aegl.release_thread = dlsym(egl, "eglReleaseThread");
  *(void **)&aegl.get_error = dlsym(egl, "eglGetError");
  void **fns = (void **)&aegl;
  for (size_t i = 0; i < sizeof aegl / sizeof(void *); i++)
    if (!fns[i]) return 0;
  found = 1;
  return 1;
}

static double ahead_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

static void *progs_ahead_run(void *arg) {
  ahead_job j = *(ahead_job *)arg;
  free(arg);
  // (the surface gone, or the context made anew, before this thread ran: no context made for programs not wanted, the
  // one it would share perhaps destroyed by now)
  if (!gl_progs_ahead_live(j.gen)) return NULL;
  // (behind the app's and the GL thread's: what it makes is wanted soon, not before the next frame)
  setpriority(PRIO_PROCESS, 0, 10);
  double t0 = ahead_ms();
  const EGLint pick[] = {EGL_CONFIG_ID, j.config_id, EGL_NONE};
  EGLConfig cfg;
  EGLint n = 0;
  if (!aegl.choose_config(j.dpy, pick, &cfg, 1, &n) || n < 1) {
    LOG("programs ahead: no config (0x%x)", aegl.get_error());
    return NULL;
  }
  const EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
  EGLContext ctx = aegl.create_context(j.dpy, cfg, j.share, attrs);
  if (ctx == EGL_NO_CONTEXT) {
    LOG("programs ahead: no context (0x%x)", aegl.get_error());
    return NULL;
  }
  EGLSurface surf = EGL_NO_SURFACE;
  if (!aegl.make_current(j.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
    const EGLint one[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};
    surf = aegl.create_pbuffer(j.dpy, cfg, one);
    if (surf == EGL_NO_SURFACE || !aegl.make_current(j.dpy, surf, surf, ctx)) {
      LOG("programs ahead: not current (0x%x)", aegl.get_error());
      if (surf != EGL_NO_SURFACE) aegl.destroy_surface(j.dpy, surf);
      aegl.destroy_context(j.dpy, ctx);
      aegl.release_thread();
      return NULL;
    }
  }
  int made = gl_progs_ahead(j.gen);
  aegl.make_current(j.dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  if (surf != EGL_NO_SURFACE) aegl.destroy_surface(j.dpy, surf);
  aegl.destroy_context(j.dpy, ctx);
  aegl.release_thread();
  LOG("programs ahead: %d made in %.0f ms", made, ahead_ms() - t0);
  return NULL;
}

// (GL thread, the surface's context current: its first frame drawn)
static void progs_ahead_start(unsigned gen) {
  if (!ahead_egl_found()) return;
  ahead_job *j = (ahead_job *)malloc(sizeof *j);
  if (!j) return;
  j->dpy = aegl.current_display();
  j->share = aegl.current_context();
  j->gen = gen;
  j->config_id = 0;
  if (j->dpy == EGL_NO_DISPLAY || j->share == EGL_NO_CONTEXT ||
      !aegl.query_context(j->dpy, j->share, EGL_CONFIG_ID, &j->config_id)) {
    free(j);
    return;
  }
  if (!ahead_thread_start(progs_ahead_run, j)) free(j);
}
#endif

// (UI thread, MBView.surfaceDestroyed) the programs being made ahead stopped (gles_render.h gl_progs_ahead_fence)
JNIEXPORT void JNICALL Java_dev_invar_Native_surfaceGone(JNIEnv *env, jclass c) {
  drive_stop();
#ifdef MB_PROGS_AHEAD
  gl_progs_ahead_fence();
#endif
}

// (GL thread) directory where compiled GLES program binaries are cached on disk (MBView.onSurfaceCreated)
JNIEXPORT void JNICALL Java_dev_invar_Native_setShaderCacheDir(JNIEnv *env, jclass c, jstring path) {
  if (!path) return;
  const char *s = (*env)->GetStringUTFChars(env, path, NULL);
  if (s) {
    gl_set_prog_cache_dir(s);
    (*env)->ReleaseStringUTFChars(env, path, s);
  }
}


// (GL thread) whether the context was made anew under a drawing set up before (its textures lost: the app's thread
// told by MBView, MBText.reset and Native.imagesUntold)
static int64_t solid_until_ns;
static int low_end_gpu_solid;
// (each GL thread its own, as window_egl: surfaceCreated, resize, trim, draw and redraw are all MBView's GL thread
// calls, and MainActivity's and an OverActivity's MBView can each have a GL thread at once, the old one not waited
// for as Host switches) the first 3 frames after its surface came back, one resume_frame line each
// (android_sp_present.h MBResumeLog, resume_frame_log)
static _Thread_local MBResumeLog resume_log;

// (EGL is GLSurfaceView's, in the process already: its eglGetProcAddress looked up there, as latencyFrame's)
static void *gs_proc(const char *name) {
  static void *(*proc)(const char *);
  if (!proc) {
    void *egl = dlopen("libEGL.so", RTLD_NOW);
    if (egl) proc = (void *(*)(const char *))dlsym(egl, "eglGetProcAddress");
  }
  return proc ? proc(name) : NULL;
}

// Publish and take the layer boundary with the frame under MBView's lock.
// Never hold layer_op_mu over JNI or GL work.
static pthread_mutex_t layer_op_mu = PTHREAD_MUTEX_INITIALIZER;
static MBLayerOpQueue layer_ops;
static MBGpu3dFailTable gpu3d_fails;
static MBGpu3dPipeTable gpu3d_pipes;
// Layers whose last queued shader or mesh failed on the GL thread. The next write to one waits for its answer
// (gl_sync), so the app hears "no" and takes its fallback instead of queueing it again for ever.
static MBGpu3dFailTable layer_write_fails;
static uint64_t fm_published_layer_seq, gl_taken_layer_seq;
static uint64_t app_ctx_gen = 1;
static int app_in_frame;
static int gl_ops_only_frame;
static int gl_kept_valid;  // the kept frame belongs to this surface at its current size
// GL thread, scoped to the context. Layer renders are acknowledged when queued, before any glyph
// upload. Report discarded IDs once a window frame is accepted, even if it has no layer ops.
static int32_t *dropped_layers;
static size_t dropped_n, dropped_cap;
static int atlas_lowered;
static int fm_last_pub_had_3d;
static atomic_int gl_max_tex_cached;

static int gl3d_op_to_layer_kind(GL3DOp op) {
  switch (op) {
    case G3_BUFFER: return MB_LAYER_OP_G3_BUFFER;
    case G3_UPDATE: return MB_LAYER_OP_G3_UPDATE;
    case G3_TEXTURE: return MB_LAYER_OP_G3_TEXTURE;
    case G3_SAMPLER: return MB_LAYER_OP_G3_SAMPLER;
    case G3_PIPE: return MB_LAYER_OP_G3_PIPE;
    case G3_BATCH: return MB_LAYER_OP_G3_BATCH;
    case G3_PASS: return MB_LAYER_OP_G3_PASS;
    case G3_DROP_BUFFER: return MB_LAYER_OP_G3_DROP_BUFFER;
    case G3_DROP_TEXTURE: return MB_LAYER_OP_G3_DROP_TEXTURE;
    case G3_DROP_SAMPLER: return MB_LAYER_OP_G3_DROP_SAMPLER;
    case G3_DROP_PIPE: return MB_LAYER_OP_G3_DROP_PIPE;
    case G3_RESET: return MB_LAYER_OP_G3_RESET;
    default: return -1;
  }
}

static int gl3d_layer_kind_to_op(int kind) {
  switch (kind) {
    case MB_LAYER_OP_G3_BUFFER: return G3_BUFFER;
    case MB_LAYER_OP_G3_UPDATE: return G3_UPDATE;
    case MB_LAYER_OP_G3_TEXTURE: return G3_TEXTURE;
    case MB_LAYER_OP_G3_SAMPLER: return G3_SAMPLER;
    case MB_LAYER_OP_G3_PIPE: return G3_PIPE;
    case MB_LAYER_OP_G3_BATCH: return G3_BATCH;
    case MB_LAYER_OP_G3_PASS: return G3_PASS;
    case MB_LAYER_OP_G3_DROP_BUFFER: return G3_DROP_BUFFER;
    case MB_LAYER_OP_G3_DROP_TEXTURE: return G3_DROP_TEXTURE;
    case MB_LAYER_OP_G3_DROP_SAMPLER: return G3_DROP_SAMPLER;
    case MB_LAYER_OP_G3_DROP_PIPE: return G3_DROP_PIPE;
    case MB_LAYER_OP_G3_RESET: return G3_RESET;
    default: return -1;
  }
}

static int32_t gl3d_async_submit(const void *req_ptr, int32_t *err_out) {
  const GL3DRequest *a = (const GL3DRequest *)req_ptr;
  if (!a) {
    if (err_out) *err_out = 2;
    return 0;
  }
  int kind = gl3d_op_to_layer_kind(a->op);
  if (kind < 0) {
    if (err_out) *err_out = 2;
    return 0;
  }
  MBG3dOpMeta meta = {
      .w = a->w,
      .h = a->h,
      .fmt = a->fmt,
      .mips = a->mips,
      .usage = a->usage,
      .flags = a->flags,
      .wrap_s = a->wrap_s,
      .wrap_t = a->wrap_t,
      .mag = a->mag,
      .min_filter = a->min_filter,
      .cmp = a->cmp,
      .offset = a->offset,
      .ids_bytes = 0,
      .data_bytes = 0,
  };
  const int32_t *ids = NULL;
  const uint8_t *data = NULL;
  uint8_t reads_layers = 0;
  switch (a->op) {
    case G3_BUFFER:
    case G3_UPDATE:
    case G3_TEXTURE:
    case G3_PIPE:
      if (a->len < 0 || (uint64_t)a->len > SIZE_MAX) {
        if (err_out) *err_out = 2;
        return 0;
      }
      meta.data_bytes = (size_t)a->len;
      data = a->data;
      break;
    case G3_PASS:
      if (a->len < 0 || (uint64_t)a->len > SIZE_MAX) {
        if (err_out) *err_out = 2;
        return 0;
      }
      meta.data_bytes = (size_t)a->len;
      data = a->data;
      reads_layers = 1;
      break;
    case G3_BATCH:
      if (a->w < 0 || a->len < 0 || (uint64_t)a->len > SIZE_MAX ||
          (size_t)a->w > SIZE_MAX / sizeof(int32_t)) {
        if (err_out) *err_out = 2;
        return 0;
      }
      meta.ids_bytes = (size_t)a->w * sizeof(int32_t);
      meta.data_bytes = (size_t)a->len;
      ids = a->ids;
      data = a->data;
      break;
    default:
      break;
  }
  int st;
  int need_wake = 0;
  pthread_mutex_lock(&layer_op_mu);
  if (a->op == G3_RESET) {
    // Adopt the current generation atomically here (after gpu3d_on_gpu_reset marked old handles
    // dead and before gpu_surface_epoch increments so app rebuilds immediately succeed).
    // Clear pipeline statuses here (not during GL drain or surfaceCreated) so pipelines queued
    // after this reset stay Pending and pre-reset pipelines stay Pending until the app handles reset.
    st = mb_layer_op_reset_adopt_gen(&layer_ops, &app_ctx_gen, fm_published_layer_seq);
    mb_gpu3d_pipe_clear(&gpu3d_pipes);
  } else {
    int is_work = mb_layer_op_is_3d_work(kind);
    int was_has_work = is_work ? mb_layer_op_has_work_after(&layer_ops, fm_published_layer_seq) : 1;
    uint64_t expect_gen = mb_layer_op_is_g3d_drop_or_reset(kind) ? 0 : app_ctx_gen;
    st = mb_layer_op_push_g3d(&layer_ops, kind, a->id, &meta, ids, data, reads_layers, expect_gen,
                              fm_published_layer_seq);
    if (st == MB_LAYER_OP_OK) {
      if (a->op == G3_PIPE) {
        mb_gpu3d_pipe_set(&gpu3d_pipes, a->id, app_ctx_gen, 0);
      } else if (a->op == G3_BATCH && ids) {
        for (int i = 0; i < a->w; ++i) {
          if (ids[i] > 0) mb_gpu3d_pipe_set(&gpu3d_pipes, ids[i], app_ctx_gen, 0);
        }
      }
    }
    if (is_work && !was_has_work && !app_in_frame && st == MB_LAYER_OP_OK) need_wake = 1;
  }
  pthread_mutex_unlock(&layer_op_mu);
  // Wake the loop both when new 3D work arrives on an idle queue and when QueueFull asks to retry.
  if (need_wake || st == MB_LAYER_OP_FULL) mb_host_request_frame();
  if (st == MB_LAYER_OP_OK) {
    if (err_out) *err_out = 0;
    return 1;
  }
  if (st == MB_LAYER_OP_FULL) {
    if (err_out) *err_out = 1;
    return 0;
  }
  if (st == MB_LAYER_OP_LOST) {
    if (err_out) *err_out = 3;
    return 0;
  }
  if (st == MB_LAYER_OP_TOO_LARGE) {
    // Signal gl3d_call to fall back to gl_sync (drains queue first) for creates/updates.
    int fallback_ok = (a->op == G3_BUFFER || a->op == G3_UPDATE || a->op == G3_TEXTURE ||
                       a->op == G3_PIPE || a->op == G3_BATCH);
    if (err_out) *err_out = fallback_ok ? -1 : 2;
    return 0;
  }
  if (err_out) *err_out = 2;
  return 0;
}

static int32_t gl3d_async_take_failures(int32_t *out_pairs, int32_t max_pairs) {
  pthread_mutex_lock(&layer_op_mu);
  int32_t n = mb_gpu3d_fail_take(&gpu3d_fails, app_ctx_gen, out_pairs, max_pairs);
  pthread_mutex_unlock(&layer_op_mu);
  return n;
}

static int32_t gl3d_async_pipe_status(int32_t id) {
  pthread_mutex_lock(&layer_op_mu);
  int32_t st = mb_gpu3d_pipe_get(&gpu3d_pipes, id, app_ctx_gen);
  pthread_mutex_unlock(&layer_op_mu);
  return st;
}

static void gl3d_async_mark_pipes_ready(const void *req_ptr) {
  const GL3DRequest *a = (const GL3DRequest *)req_ptr;
  if (!a) return;
  pthread_mutex_lock(&layer_op_mu);
  if (a->op == G3_PIPE) {
    mb_gpu3d_pipe_set(&gpu3d_pipes, a->id, app_ctx_gen, 1);
  } else if (a->op == G3_BATCH && a->ids) {
    for (int i = 0; i < a->w; ++i) {
      if (a->ids[i] > 0) mb_gpu3d_pipe_set(&gpu3d_pipes, a->ids[i], app_ctx_gen, 1);
    }
  }
  pthread_mutex_unlock(&layer_op_mu);
}

static void discard_context_layer_ops_keep_gen(void) {
  pthread_mutex_lock(&layer_op_mu);
  mb_layer_op_discard_stale(&layer_ops);
  mb_gpu3d_fail_clear(&gpu3d_fails);
  mb_gpu3d_fail_clear(&layer_write_fails);
  gl_taken_layer_seq = fm_published_layer_seq = layer_ops.next_seq;
  pthread_mutex_unlock(&layer_op_mu);
}

static void discard_context_layer_ops(void) {
  // The app rebuilds every layer for a new context. No ID from the old one is meaningful now.
  dropped_n = 0;
  atlas_lowered = 0;
  gl_kept_valid = 0;
  pthread_mutex_lock(&layer_op_mu);
  mb_layer_op_advance_ctx_gen(&layer_ops);
  mb_gpu3d_fail_clear(&gpu3d_fails);
  mb_gpu3d_fail_clear(&layer_write_fails);
  gl_taken_layer_seq = fm_published_layer_seq = layer_ops.next_seq;
  pthread_mutex_unlock(&layer_op_mu);
}

static uint64_t taken_layer_seq(void) {
  pthread_mutex_lock(&layer_op_mu);
  uint64_t seq = gl_taken_layer_seq;
  pthread_mutex_unlock(&layer_op_mu);
  return seq;
}

typedef struct {
  uint8_t op;    // 0=fail_record, 1=fail_remove, 2=clear_all, 3=pipe_set, 4=pipe_remove
  uint8_t kind;
  int8_t status;
  int32_t id;
  uint64_t ctx_gen;
} MBG3dFailEvt;

// (GL thread) a queued 2D shader or mesh into its layer. No Images.pump first, as gl_sync's: only an offscreen
// render's images wait for it, and that has one thread.
static int32_t run_layer_2d_write(const MBLayerOp *op) {
  const MBLayer2dMeta *d = &op->d2;
  const uint8_t *p = op->payload;
  if (op->kind == MB_LAYER_OP_UPLOAD_RGBA)
    return gl_layer_upload_rgba(op->id, op->pw, op->ph, p, (int32_t)op->payload_len);
  if (op->kind == MB_LAYER_OP_SHADER_RUN) {
    const double *uniforms = (const double *)p;
    const int32_t *tex_ids = d->n_tex ? (const int32_t *)(p + (size_t)d->n_uniforms * sizeof(double)) : NULL;
    return gl_shader_run(d->shader_id, op->id, op->pw, op->ph, uniforms, d->n_uniforms, tex_ids, d->n_tex, d->flags);
  }
  size_t vb = (size_t)d->n_verts * 4u * sizeof(float), ib = (size_t)d->n_indices * sizeof(int32_t);
  return gl_mesh_draw_batch(op->id, op->pw, op->ph, d->clear, (const float *)p, d->n_verts,
                            d->n_indices ? (const int32_t *)(p + vb) : NULL, d->n_indices,
                            d->n_cmds ? (const float *)(p + vb + ib) : NULL, d->n_cmds);
}

static void push_lost_layer(int32_t **ids, size_t *n, size_t *cap, int32_t id) {
  for (size_t i = 0; i < *n; ++i) {
    if ((*ids)[i] == id) return;
  }
  if (*n == *cap) {
    size_t nc = *cap ? *cap * 2 : 8;
    int32_t *g = (int32_t *)realloc(*ids, nc * sizeof *g);
    if (!g) return;
    *ids = g;
    *cap = nc;
  }
  (*ids)[(*n)++] = id;
}

// (GL thread) one drain of the queue: what its ops have to tell, told once all have run
typedef struct {
  int ok;  // 0: a layer is without what was to be drawn into it
  MBG3dFailEvt *evts;
  size_t evts_n, evts_cap;
  int32_t *lost;
  size_t lost_n, lost_cap;
  size_t batch;  // the first op of the batch that is open (gles_gpu3d.h gl3d_batch_begin)
} MBLayerDrain;

static void drain_tell(MBLayerDrain *d, MBG3dFailEvt ev) {
  if (d->evts_n == d->evts_cap) {
    size_t nc = d->evts_cap ? d->evts_cap * 2 : 16;
    MBG3dFailEvt *g = (MBG3dFailEvt *)realloc(d->evts, nc * sizeof *g);
    if (!g) return;
    d->evts = g;
    d->evts_cap = nc;
  }
  d->evts[d->evts_n++] = ev;
}

static void drain_lost(MBLayerDrain *d, int32_t id) {
  d->ok = 0;
  push_lost_layer(&d->lost, &d->lost_n, &d->lost_cap, id);
}

static void drain_3d_failed(MBLayerDrain *d, const MBLayerOp *op) {
  if (op->kind == MB_LAYER_OP_G3_PASS) {
    drain_lost(d, op->id);
    return;
  }
  uint8_t rk = (op->kind == MB_LAYER_OP_G3_BUFFER || op->kind == MB_LAYER_OP_G3_UPDATE) ? MB_GPU3D_RES_BUFFER
               : op->kind == MB_LAYER_OP_G3_SAMPLER ? MB_GPU3D_RES_SAMPLER
               : MB_GPU3D_RES_TEXTURE;
  drain_tell(d, (MBG3dFailEvt){.op = 0, .kind = rk, .id = op->id, .ctx_gen = op->ctx_gen});
}

// Before anything but the batch's own passes and writes runs on the context: the batch ended, if one is open, with
// the ops up to `to` in it. Of one that failed nothing says which op it was, so each is told as failed.
static void drain_batch_end(MBLayerDrain *d, const MBLayerOp *ops, size_t to) {
  if (!gl3d_batch_end()) {
    for (size_t i = d->batch; i < to; ++i) {
      if (ops[i].kind == MB_LAYER_OP_G3_PASS) gl3d_batch_lost_layer(ops[i].id);
      drain_3d_failed(d, &ops[i]);
    }
  }
  d->batch = to + 1;
}

enum layer_drain { LAYERS_FRAME, LAYERS_REJECTED, LAYERS_OTHER };
static int drain_layer_ops_up_to(JNIEnv *env, uint64_t max_seq, enum layer_drain mode) {
  MBLayerOp *ops;
  size_t n = 0, batch_cap = 0;
  pthread_mutex_lock(&layer_op_mu);
  MBLayerDrain d = {.ok = mb_layer_op_take_up_to_cap(&layer_ops, max_seq, &ops, &n, &batch_cap)};
  pthread_mutex_unlock(&layer_op_mu);
  int has_3d_fail = 0;
  int has_pipe_done = 0;
  // A prior drain lost the context and already reported its failed ops. Retry the close before using GL again.
  if (!gl3d_batch_end()) d.ok = 0;
  for (size_t i = 0; i < n; ++i) {
    MBLayerOp *op = &ops[i];
    if (!mb_layer_op_is_3d(op->kind)) drain_batch_end(&d, ops, i);
    if (op->kind == MB_LAYER_OP_DESTROY) {
      gl_layer_destroy(op->id);
      continue;
    }
    if (op->kind == MB_LAYER_OP_SHADER_DROP) {
      gl_shader_destroy(op->id);
      continue;
    }
    if (mb_layer_op_is_2d_write(op->kind)) {
      if (!run_layer_2d_write(op)) {
        op->failed = 1;
        drain_lost(&d, op->id);
      }
      continue;
    }
    if (mb_layer_op_is_3d(op->kind)) {
      int gop = gl3d_layer_kind_to_op(op->kind);
      if (gop < 0) continue;
      GL3DRequest req = {
          .op = (GL3DOp)gop,
          .id = op->id,
          .w = op->g3.w,
          .h = op->g3.h,
          .fmt = op->g3.fmt,
          .mips = op->g3.mips,
          .usage = op->g3.usage,
          .flags = op->g3.flags,
          .wrap_s = op->g3.wrap_s,
          .wrap_t = op->g3.wrap_t,
          .mag = op->g3.mag,
          .min_filter = op->g3.min_filter,
          .cmp = op->g3.cmp,
          .ids = NULL,
          .data = NULL,
          .offset = op->g3.offset,
          .len = (int64_t)op->g3.data_bytes,
          .out = NULL,
      };
      if (op->kind == MB_LAYER_OP_G3_BATCH) {
        req.w = (int)(op->g3.ids_bytes / sizeof(int32_t));
        req.ids = op->g3.ids_bytes ? (const int32_t *)op->payload : NULL;
        req.data = op->g3.data_bytes ? (op->payload + op->g3.ids_bytes) : NULL;
      } else if (op->g3.data_bytes) {
        req.data = op->payload;
      }
      int more = i + 1 < n && (ops[i + 1].kind == MB_LAYER_OP_G3_PASS || ops[i + 1].kind == MB_LAYER_OP_G3_UPDATE);
      if (!gl3d_batch_open) d.batch = i;
      int r = gl3d_run_queued(&req, more);
      if (r < 0) {
        drain_batch_end(&d, ops, i);
        r = gl3d_run(&req);
      }
      if (op->kind == MB_LAYER_OP_G3_RESET) {
        drain_tell(&d, (MBG3dFailEvt){.op = 2});
      } else if (op->kind == MB_LAYER_OP_G3_DROP_PIPE) {
        drain_tell(&d, (MBG3dFailEvt){.op = 4, .id = op->id, .ctx_gen = op->ctx_gen});
      } else if (mb_layer_op_is_g3d_drop_or_reset(op->kind)) {
        uint8_t rk = op->kind == MB_LAYER_OP_G3_DROP_BUFFER ? MB_GPU3D_RES_BUFFER
                     : op->kind == MB_LAYER_OP_G3_DROP_SAMPLER ? MB_GPU3D_RES_SAMPLER
                     : MB_GPU3D_RES_TEXTURE;
        drain_tell(&d, (MBG3dFailEvt){.op = 1, .kind = rk, .id = op->id, .ctx_gen = op->ctx_gen});
      } else if (op->kind == MB_LAYER_OP_G3_PIPE) {
        // Pipelines report exclusively via pipeline_status (-1 failed, 1 ready), never by that event.
        drain_tell(&d, (MBG3dFailEvt){.op = 3, .status = r ? 1 : -1, .id = op->id, .ctx_gen = op->ctx_gen});
      } else if (op->kind == MB_LAYER_OP_G3_BATCH) {
        for (int k = 0; req.ids && k < req.w; ++k) {
          if (req.ids[k] <= 0) continue;
          drain_tell(&d, (MBG3dFailEvt){.op = 3, .status = r ? 1 : -1, .id = req.ids[k], .ctx_gen = op->ctx_gen});
        }
      } else if (!r) {
        drain_3d_failed(&d, op);
      }
      continue;
    }
    // Layers using the frame's instances have the same atlas coordinates as the window.
    if (mode == LAYERS_REJECTED) {
      push_lost_layer(&dropped_layers, &dropped_n, &dropped_cap, op->id);
      d.ok = 0;
    } else if (!gl_layer_render(op->id, op->pw, op->ph, op->scale, op->inst_copy, op->count) || encode_missing) {
      d.ok = 0;
    }
  }
  drain_batch_end(&d, ops, n);
  pthread_mutex_lock(&layer_op_mu);
  uint64_t cur_gen = layer_ops.ctx_gen;
  if (d.evts_n) {
    for (size_t i = 0; i < d.evts_n; ++i) {
      MBG3dFailEvt *ev = &d.evts[i];
      if (ev->op == 2) {
        mb_gpu3d_fail_clear(&gpu3d_fails);
      } else if (ev->op == 1) {
        mb_gpu3d_fail_remove(&gpu3d_fails, ev->kind, ev->id);
      } else if (ev->op == 4) {
        mb_gpu3d_pipe_remove(&gpu3d_pipes, ev->id);
      } else if (ev->op == 3) {
        if (mb_gpu3d_pipe_finish(&gpu3d_pipes, ev->id, ev->ctx_gen ? ev->ctx_gen : cur_gen, ev->status)) {
          has_pipe_done = 1;
        }
      } else if (!ev->ctx_gen || ev->ctx_gen == cur_gen) {
        if (mb_gpu3d_fail_record(&gpu3d_fails, ev->kind, ev->id, ev->ctx_gen ? ev->ctx_gen : cur_gen)) {
          has_3d_fail = 1;
        }
      }
    }
  }
  for (size_t i = 0; i < n; ++i) {
    // (one of a context gone since: its failure says nothing of the one now)
    if (ops[i].failed && ops[i].ctx_gen == cur_gen) mb_gpu3d_fail_record(&layer_write_fails, 0, ops[i].id, cur_gen);
    else if (mb_layer_op_is_2d_write(ops[i].kind) || ops[i].kind == MB_LAYER_OP_DESTROY)
      mb_gpu3d_fail_remove(&layer_write_fails, 0, ops[i].id);
  }
  mb_layer_op_free_batch_q(&layer_ops, ops, n, batch_cap);
  pthread_mutex_unlock(&layer_op_mu);
  free(d.evts);
  // fm_keep skips the flip when the first layer is still waiting to be created.
  if (!kept_layer_uvs_flipped && gl_layers_n > 0 && fbuf && kept_count > 0 && (kept_scan_flags & MB_SCAN_POS_TEX)) {
    flip_layer_uvs(fbuf, kept_count);
    kept_layer_uvs_flipped = 1;
  }
  if (!d.ok) {
    encode_missing = 1;
    surface_forget();
  }
  if (env && host_cls && m_request_frame && has_pipe_done) {
    (*env)->CallStaticVoidMethod(env, host_cls, m_request_frame);
  }
  if (env && native_cls && m_tell) {
    if (has_3d_fail) {
      (*env)->CallStaticVoidMethod(env, native_cls, m_tell, MB_OUTSIDE_GPU3D_FAILED, 0, 0);
    }
    for (size_t i = 0; i < d.lost_n; ++i) {
      (*env)->CallStaticVoidMethod(env, native_cls, m_tell, MB_OUTSIDE_LAYER_LOST, d.lost[i], 0);
    }
    if (mode == LAYERS_FRAME) {
      for (size_t i = 0; i < dropped_n; ++i) {
        (*env)->CallStaticVoidMethod(env, native_cls, m_tell, MB_OUTSIDE_LAYER_LOST, dropped_layers[i], 0);
      }
      dropped_n = 0;
    }
  }
  free(d.lost);
  return d.ok;
}

JNIEXPORT jboolean JNICALL Java_dev_invar_Native_surfaceCreated(JNIEnv *env, jclass c) {
  mb_resume_log_arm(&resume_log, MB_RESUME_SURFACE_CREATED);
  __atomic_store_n(&solid_until_ns, 0, __ATOMIC_RELAXED);
  fm_shown(0);
  gl_setup();
  GLint max_tex = 0;
  glGetIntegerv(GL_MAX_TEXTURE_SIZE, &max_tex);
  atomic_store(&gl_max_tex_cached, max_tex);
  discard_context_layer_ops();
  gl3d_cache_caps_if_ready();
  const char *ren = (const char *)glGetString(GL_RENDERER);
  int low = mb_gles_renderer_is_low_end(ren) && !mb_glass_kept_on_low_end(invar_getenv("INVAR_GLASS"));
  __atomic_store_n(&low_end_gpu_solid, low, __ATOMIC_RELEASE);
  static int logged_low_end;
  if (low && !__atomic_exchange_n(&logged_low_end, 1, __ATOMIC_RELAXED)) {
    LOG("android: low-end GPU (%s): glass drawn solid (set INVAR_GLASS=liquid to override)", ren ? ren : "");
  }
  // (a frame drawn in sixteen timed by stage, gles_render.h gl_gpu_stages_*: @hostapi.present_sample's GPU stages; one
  // in sixteen as what a timer query costs a tiler's driver is not known: a few a second are enough to read)
  gl_gpu_stages_enable(16, gs_proc);
  gl_gpu_stages_swap_said(1);
  return images_lost(env) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jint JNICALL Java_dev_invar_Native_atlasTexture(JNIEnv *env, jclass c) { return (jint)atlas; }

JNIEXPORT jint JNICALL Java_dev_invar_Native_colourAtlasTexture(JNIEnv *env, jclass c) { return (jint)catlas; }

// Only the window GLSurfaceView has just sized can offer a back buffer. EGL is already loaded.
static struct {
  EGLDisplay (*display)(void);
  EGLContext (*context)(void);
  EGLSurface (*surface)(EGLint);
  const char *(*extensions)(EGLDisplay, EGLint);
  EGLBoolean (*query)(EGLDisplay, EGLSurface, EGLint, EGLint *);
  void *(*proc)(const char *);
  EGLBoolean (*set_damage)(EGLDisplay, EGLSurface, const EGLint *, EGLint);
} window_api;

static _Thread_local struct {
  EGLDisplay dpy;
  EGLContext ctx;
  EGLSurface draw;
  // (the display offers EGL_KHR_partial_update: a frame drawn in part tells the surface which parts first)
  int has_partial_update;
} window_egl;

static void window_api_load(void) {
  void *egl = dlopen("libEGL.so", RTLD_NOW);
  if (!egl) return;
  *(void **)&window_api.display = dlsym(egl, "eglGetCurrentDisplay");
  *(void **)&window_api.context = dlsym(egl, "eglGetCurrentContext");
  *(void **)&window_api.surface = dlsym(egl, "eglGetCurrentSurface");
  *(void **)&window_api.extensions = dlsym(egl, "eglQueryString");
  *(void **)&window_api.query = dlsym(egl, "eglQuerySurface");
  *(void **)&window_api.proc = dlsym(egl, "eglGetProcAddress");
  if (window_api.proc) *(void **)&window_api.set_damage = window_api.proc("eglSetDamageRegionKHR");
  if (!window_api.set_damage) *(void **)&window_api.set_damage = dlsym(egl, "eglSetDamageRegionKHR");
}

static void window_age_setup(void) {
  static pthread_once_t once = PTHREAD_ONCE_INIT;
  pthread_once(&once, window_api_load);
  window_egl.draw = EGL_NO_SURFACE;
  window_egl.has_partial_update = 0;
  if (!window_api.display || !window_api.context || !window_api.surface || !window_api.query || !window_api.extensions)
    return;
  window_egl.dpy = window_api.display();
  window_egl.ctx = window_api.context();
  if (!window_egl.dpy || !window_egl.ctx) return;
  const char *ext = window_api.extensions(window_egl.dpy, EGL_EXTENSIONS);
  EGLSurface draw = window_api.surface(EGL_DRAW);
  if (draw == EGL_NO_SURFACE) return;
  // (a damage region — and EGL_BUFFER_AGE_KHR when only EGL_KHR_partial_update is advertised — requires a surface
  // whose buffers are not preserved across swaps, EGL_BUFFER_DESTROYED; EGL_EXT_buffer_age alone works on preserved)
  EGLint swap = 0;
  int has_ext_age = mb_egl_has_ext(ext, "EGL_EXT_buffer_age");
  int has_khr_partial = mb_egl_has_ext(ext, "EGL_KHR_partial_update");
  int has_set_damage = window_api.set_damage != NULL;
  int is_destroyed = window_api.query(window_egl.dpy, draw, EGL_SWAP_BEHAVIOR, &swap) && swap == EGL_BUFFER_DESTROYED;
  int can_query_age = 0, can_partial_update = 0;
  mb_android_egl_age_caps(ext, has_set_damage, is_destroyed, &can_query_age, &can_partial_update);
  LOG("window_age_setup: ext_age=%d khr_partial=%d swap=0x%x destroyed=%d set_damage=%d can_age=%d can_partial=%d fb=%dx%d",
      has_ext_age, has_khr_partial, (unsigned)swap, is_destroyed, has_set_damage, can_query_age, can_partial_update,
      fb_w, fb_h);
  if (!can_query_age) return;
  window_egl.draw = draw;
  window_egl.has_partial_update = can_partial_update;
}

// Whether what is current is the surface window_age_setup found, at the size the renderer draws.
static int window_surface_ok(void) {
  EGLDisplay d = window_egl.dpy;
  EGLSurface s = window_egl.draw;
  EGLint w, h;
  return s && window_api.display() == d && window_api.context() == window_egl.ctx && window_api.surface(EGL_DRAW) == s &&
         window_api.query(d, s, EGL_WIDTH, &w) && w == fb_w && window_api.query(d, s, EGL_HEIGHT, &h) && h == fb_h;
}

// The back buffer's age (0: its contents unknown), -1 where it cannot be asked of the surface the run was drawn on.
static int window_age(void) {
  EGLint age;
  if (!window_surface_ok() ||
      !window_api.query(window_egl.dpy, window_egl.draw,
                        MB_EGL_BUFFER_AGE_ENUM /* 0x313D: EGL_BUFFER_AGE_EXT / EGL_BUFFER_AGE_KHR */, &age) ||
      age < 0)
    return -1;
  return age;
}

// (gl_present_surface, a frame drawn in part: after its buffer's age was asked, before anything is drawn onto it) the
// parts it repairs, the surface's pixels GL's way up within it, all of what differs from what the buffer holds.
static void window_set_damage(const int (*rects)[4], int n) {
  EGLDisplay d = window_egl.dpy;
  EGLSurface s = window_egl.draw;
  if (!window_egl.has_partial_update || !s || !rects || n <= 0 || n > MB_PARTS || window_api.display() != d ||
      window_api.context() != window_egl.ctx || window_api.surface(EGL_DRAW) != s)
    return;
  EGLint egl_rects[MB_PARTS * 4];
  for (int i = 0; i < n; i++)
    for (int j = 0; j < 4; j++) egl_rects[i * 4 + j] = rects[i][j];
  // (turned down: told no more on this surface, its frames drawn in part all the same)
  if (!window_api.set_damage(d, s, egl_rects, n)) window_egl.has_partial_update = 0;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_resize(JNIEnv *env, jclass c, jint w, jint h) {
  gl_kept_valid = 0;
  mb_resume_log_arm(&resume_log, MB_RESUME_RESIZE);
  drive_stop();
  fm_shown(0);
  canvas_invalidate();
  fb_w = w;
  fb_h = h;
  // (a surface made again or changed, the context kept: its framebuffer checked anew as the next frame is drawn)
  gl_surface_told();
  if (!one_thread) window_age_setup();
}

// Over another app (OverActivity: Native.overOther): what the app does not paint stays clear, the app under it shows.
JNIEXPORT void JNICALL Java_dev_invar_Native_overOther(JNIEnv *env, jclass c, jboolean on) {
  over_other = on ? 1 : 0;
  fm_shown(0);
}

// The device slowed for its heat (Host.thermal, told on the main thread: PowerManager's status moderate or worse, its
// thermal headroom high, or a high-refresh display held low while the app asks its highest rate),
// or recovering from an allocation or glass failure (GL thread sets a bounded monotonic deadline so the next
// frame switches glass to solid immediately without faking dropped frames), read as a frame begins
// (@hostapi.thermal_throttled: glass drawn solid).
static int thermal_cause_mask;

static int64_t android_monotonic_ns(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_thermal(JNIEnv *env, jclass c, jint cause) {
  __atomic_store_n(&thermal_cause_mask, cause, __ATOMIC_RELEASE);
}

int32_t mb_host_thermal_cause(void) {
  int64_t until = __atomic_load_n(&solid_until_ns, __ATOMIC_RELAXED);
  return (__atomic_load_n(&thermal_cause_mask, __ATOMIC_ACQUIRE) & 7) |
         (__atomic_load_n(&low_end_gpu_solid, __ATOMIC_ACQUIRE) ? 8 : 0) |
         ((until > 0 && android_monotonic_ns() < until) ? 8 : 0);
}

int32_t mb_host_thermal_throttled(void) { return mb_host_thermal_cause() != 0 ? 1 : 0; }

// Only the drawing thread changes GL state. Let an unchanged app frame reach it at expiry too.
static void android_retry_glass(void) {
  int64_t until = __atomic_load_n(&solid_until_ns, __ATOMIC_RELAXED);
  if (until && !gl_solid_step(until, android_monotonic_ns(), 0)) {
    __atomic_store_n(&solid_until_ns, 0, __ATOMIC_RELAXED);
  }
}

// ---------------------------------------------------------------------------
// The frame waiting (MBView's two threads: frame_mail.h). The app's thread makes a frame (mb_host_present: its floats,
// its groups' headers drawn out, in a buffer of the pool), handed over as the frame ends (Native.publish); the GL thread
// takes the newest as it draws (Native.take), or to read it back (glSync: taken unshown). MBView holds its lock round
// publish, take and dropPending, and hands the frame's glyphs (MBText) over with it. With both on one thread
// (MBView.ONE) a frame is drawn as it is presented, as before.
#include "frame_mail.h"
static handed_frame gl_taken;

JNIEXPORT void JNICALL Java_dev_invar_Native_twoThreads(JNIEnv *env, jclass c) { one_thread = 0; }

// The images (not a stream's, a native view's or a layer's picture) among `count` instances of `f`, and with `shown` (GL
// thread) those with no texture, each drawn for the first time said.
static int image_log_scan(const float *f, int32_t count, int *shown) {
  int n = 0;
  for (int32_t i = 0; i < count; i++) {
    const float *b = f + (size_t)i * MB_INST;
    if (b[5] != 4.0f) continue;
    float tid = mb_inst_tid(b);
    int id = tid > 0.0f && tid < (float)MB_STREAM_TEX ? (int)tid : 0;
    if (!id) continue;
    n++;
    if (!shown) continue;
    if (id >= img_tex_cap || !img_texs[id]) {
      ++*shown;
      continue;
    }
    if (id >= img_seen_cap) {
      uint8_t *seen = realloc(img_seen, (size_t)img_tex_cap);
      if (!seen) continue;
      memset(seen + img_seen_cap, 0, (size_t)(img_tex_cap - img_seen_cap));
      img_seen = seen;
      img_seen_cap = img_tex_cap;
    }
    if (!img_seen[id]) {
      img_seen[id] = 1;
      LOG("image_log: ms=%.2f image=%d drawn", image_log_ms(), id);
    }
  }
  return n;
}

// (the app's thread) the frame made, `count` instances of `f`
static void image_log_made(const float *f, int32_t count) {
  int waiting = 0, failed = 0;
  for (int i = 1; i < nimgs; i++) {
    waiting += !imgs[i].freed && imgs[i].state == 0;
    failed += !imgs[i].freed && imgs[i].state == -1 && imgs[i].told;
  }
  LOG("image_log: ms=%.2f made images=%d waiting=%d failed=%d", image_log_ms(), image_log_scan(f, count, NULL), waiting,
      failed);
}

// the size the app lays out at (Native.frame: the app's thread), handed over with the frame it makes
static double app_w, app_h, app_scale;

void mb_host_render_dirty(double x, double y, double w, double h) {
  if (one_thread) gl_dirty_add(x, y, w, h);
  else fm_said(x, y, w, h);
}

void mb_host_render_scroll_shift(double cx, double cy, double cw, double ch, int32_t dx_px, int32_t dy_px) {
  if (one_thread) gl_shift_set(cx, cy, cw, ch, dx_px, dy_px);
  else fm_said_shift(cx, cy, cw, ch, dx_px, dy_px);
}

void mb_host_glass_light_angle(double rad) {
  gl_set_glass_light_angle(rad);
}

// (the frame as the app gave it, its groups' headers drawn out as it is taken: groups.h)
void mb_host_present(float *buf, int32_t count, double r, double g, double b) {
  drive_stop();
  drive_r = r;
  drive_g = g;
  drive_b = b;
  drive_w = app_w;
  drive_h = app_h;
  drive_scale = app_scale;
  JNIEnv *env = env_();
  if (one_thread) {
    // the glyphs placed in the atlas as the frame was painted, uploaded before it is drawn (MBText.flush)
    if ((*env)->CallStaticBooleanMethod(env, text_cls, m_flush, JNI_TRUE)) {
      fm_reject(&gl_taken, 1, gl_kept_valid);
      return;
    }
    android_retry_glass();
    gl_present(buf, count, r, g, b);
    gl_kept_valid = 1;
    return;
  }
  if (image_log()) image_log_made(buf, count);
  float *f = fm_present(gl_frame_floats(count), count, r, g, b, app_w, app_h, app_scale);
  // (off-clip geometry compacted out: the frame handed over is as many as are drawn, groups.h)
  fm_made.count = mb_groups_floats_scan(f, buf, count, mb_groups_cull_at(app_scale), &fm_made.scan_flags);
}

// (the app's thread, under MBView's lock, as a frame ends) the frame made handed over: whether there was one
JNIEXPORT jboolean JNICALL Java_dev_invar_Native_publish(JNIEnv *env, jclass c) {
  int has_frame = fm_publish();
  pthread_mutex_lock(&layer_op_mu);
  int published = mb_layer_op_publish_step(&layer_ops, has_frame, &fm_published_layer_seq, &fm_last_pub_had_3d);
  pthread_mutex_unlock(&layer_op_mu);
  return published ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_dev_invar_Native_lastPublishedHad3d(JNIEnv *env, jclass c) {
  (void)env;
  (void)c;
  return fm_last_pub_had_3d ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jlong JNICALL Java_dev_invar_Native_glCtxGen(JNIEnv *env, jclass c) {
  (void)env;
  (void)c;
  pthread_mutex_lock(&layer_op_mu);
  mb_layer_op_ensure_ctx_gen(&layer_ops);
  uint64_t gen = layer_ops.ctx_gen;
  pthread_mutex_unlock(&layer_op_mu);
  return (jlong)gen;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_appCtxGen(JNIEnv *env, jclass c, jlong gen) {
  (void)env;
  (void)c;
  uint64_t g = (uint64_t)gen;
  if (g > app_ctx_gen) app_ctx_gen = g;
}

// (the app's thread, under MBView's lock, as a frame ends) whether the frame made shows nothing new (frame_mail.h
// fm_quiet): adaptive glass easing never is
JNIEXPORT jboolean JNICALL Java_dev_invar_Native_quiet(JNIEnv *env, jclass c) {
  int64_t until = __atomic_load_n(&solid_until_ns, __ATOMIC_RELAXED);
  if (until && android_monotonic_ns() >= until) return JNI_FALSE;
  pthread_mutex_lock(&layer_op_mu);
  int pending = mb_layer_op_has_after(&layer_ops, fm_published_layer_seq);
  pthread_mutex_unlock(&layer_op_mu);
  if (pending) return JNI_FALSE;
  return fm_quiet(gl_adaptive_settling) ? JNI_TRUE : JNI_FALSE;
}

// (the app's thread, under MBView's lock) the frame made let go, not handed over: nothing drawn, no swap
JNIEXPORT void JNICALL Java_dev_invar_Native_dropMade(JNIEnv *env, jclass c) { fm_drop_made(); }

// Take under MBView's lock, then wait for the glyph upload before replacing fbuf. GLSurfaceView swaps even when
// allocation fails, so the old instances must still be available to fill that back buffer.
JNIEXPORT jboolean JNICALL Java_dev_invar_Native_take(JNIEnv *env, jclass c, jboolean shown) {
  int has_frame = fm_take(&gl_taken);
  int ops_only = 0;
  pthread_mutex_lock(&layer_op_mu);
  int took = mb_layer_op_take_step(has_frame, shown ? 1 : 0, &gl_taken_layer_seq, fm_published_layer_seq, &ops_only);
  pthread_mutex_unlock(&layer_op_mu);
  gl_ops_only_frame = ops_only;
  return took ? JNI_TRUE : JNI_FALSE;
}

static void keep_taken(int shown) {
  if (!gl_taken.has) return;
  fm_keep(&gl_taken, shown);
  kept_layer_uvs_flipped = gl_layers_n > 0;
  gl_kept_valid = 1;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_atlasFallback(JNIEnv *env, jclass c, jboolean took) {
  fm_reject(&gl_taken, 1, gl_kept_valid);
  gl_ops_only_frame = 0;
  // Finish the rejected frame's layer operations only after replaying the layers the previous frame used.
  if (took) drain_layer_ops_up_to(env, taken_layer_seq(), LAYERS_REJECTED);
}

// (under MBView's lock) the frame pending let go undrawn: made before the GL context it would be drawn in (MBView
// contextMade), its glyphs' places in an atlas gone. Only surfaceCreated advances ctx_gen.
JNIEXPORT void JNICALL Java_dev_invar_Native_dropPending(JNIEnv *env, jclass c) {
  fm_drop_pending();
  discard_context_layer_ops_keep_gen();
}

// (GL thread) the frame taken drawn (gl_present_kept: straight onto the surface or through the canvas)
// (GL thread, MBView.finishSwap: right after the swap, the context current) a frame timed by stage has its swap stage
// ended (gles_render.h gl_gpu_stages_swapped)
JNIEXPORT void JNICALL Java_dev_invar_Native_gpuStagesSwapped(JNIEnv *env, jclass c) {
  surface_swapped();
  gl_gpu_stages_swapped();
}
JNIEXPORT jboolean JNICALL Java_dev_invar_Native_gpuStagesTimedLast(JNIEnv *env, jclass c) {
  return gl_gpu_stages_timed_last() ? JNI_TRUE : JNI_FALSE;
}

// surface_part's frames for @hostapi.present_sample (slots 53..92, 117, 118: android_sp_present.h),
// noted by the GL thread after each frame drawn and taken whole by mb_host_present_sample, under sp_present_mu; sp_diag's own counts are left as
// they are (INVAR_PROBE's surface_part line, mb_render_gpu_diag_take), read and reset under the same lock here.
static pthread_mutex_t sp_present_mu = PTHREAD_MUTEX_INITIALIZER;
static MBSpPresent sp_present;
// (INVAR_PROBE's surface_part line: its own span, noted, reset and taken under the same lock)
static MBSpLog sp_log;

// (the GL thread, after a frame drawn) what sp_diag gained since added to present_sample's span and the log's; the
// log's span into `log_out` (8) where it is due at `now_ns`: 1, else 0
static int sp_present_note(int64_t now_ns, double *log_out, MBResumeSpSnap *snap) {
  pthread_mutex_lock(&sp_present_mu);
  MBGlSurfacePartDiag sp;
  gl_surface_part_diag_take(&sp);
  if (snap) {
    snap->hits = sp.hits;
    snap->misses = sp.misses;
    snap->last_reason = sp.last_reason;
    snap->last_sub = sp.last_sub;
    snap->last_age = sp.last_age;
    snap->last_shown = sp.last_shown;
  }
  MBGlSurfacePartHit hit;
  gl_surface_part_diag_take_hit(&hit);
  const uint32_t area[6] = {sp.cur_area_shift, sp.cur_area_non_shift, sp.cur_area_buckets[0],
                            sp.cur_area_buckets[1], sp.cur_area_buckets[2], sp.cur_area_buckets[3]};
  mb_sp_present_note_ex(&sp_present, sp.hits, sp.misses, sp.last_reason, sp.last_sub, sp.last_age, sp.last_shown,
                        hit.sub, hit.age, hit.shown, sp.miss_by_reason, sp.pre_bits, area, gl_surface_part_ab_mask());
  mb_sp_present_note_layers(&sp_present, sp.miss_layer_written, sp.hits_with_layer);
  mb_sp_present_note(&sp_log.span, sp.hits, sp.misses, sp.last_reason, sp.last_sub, sp.last_age, sp.last_shown,
                     hit.sub, hit.age, hit.shown, sp.miss_by_reason);
  int due = mb_sp_log_due(&sp_log, now_ns, sp.main_floor_skipped, sp.red_start, log_out);
  pthread_mutex_unlock(&sp_present_mu);
  return due;
}

// sp_diag's counts put back to none (gl_surface_part_diag_reset) and what sp_present_note saw of them with them
static void sp_present_diag_reset(void) {
  pthread_mutex_lock(&sp_present_mu);
  gl_surface_part_diag_reset();
  mb_sp_present_reset_seen(&sp_present);
  mb_sp_log_reset(&sp_log);
  pthread_mutex_unlock(&sp_present_mu);
}

// Drain the sample's contiguous surface slots while holding the same lock as note and reset.
static int sp_present_take(double *out) {
  pthread_mutex_lock(&sp_present_mu);
  int had = mb_sp_present_take_diag(&sp_present, out + 53, out + 59, out + 69);
  if (had) mb_sp_present_take_layers(&sp_present, out + 117);
  pthread_mutex_unlock(&sp_present_mu);
  return had;
}

static int window_can_age(void) {
  // Another surface current, or this one at another size: draw whole.
  return !one_thread && window_egl.draw && !target_fb && !__atomic_load_n(&solid_until_ns, __ATOMIC_RELAXED) &&
         window_surface_ok();
}

// (`snap`: what this frame's note read of sp_diag, for resume_frame_log; NULL where not needed)
static void window_present_note(int can_age, MBResumeSpSnap *snap) {
  // (the log's own span: its hits and misses and its kept frame, the span's last miss, else its last hit)
  double lg[8];
  if (sp_present_note(android_monotonic_ns(), lg, snap))
    LOG("surface_part: hits=%u misses=%u last_reason=%d sub=0x%x age=%d shown=%d can_age=%d has_partial=%d ab=0x%x"
        " main_floor_skipped=%u red_start=%u",
        (uint32_t)lg[0], (uint32_t)lg[1], (int)lg[2], (uint32_t)lg[3], (int)lg[4], (int)lg[5], can_age,
        window_egl.has_partial_update, gl_surface_part_ab_mask(), (uint32_t)lg[6], (uint32_t)lg[7]);
}

// (resume_log's line: which way the frame was drawn and what it was drawn under. Read only, nothing taken from
// sp_diag again (`sp`: this frame's own note), no GPU wait.)
static void resume_frame_log(const char *path, int can_age, int layers_ok, int has_sp, const MBResumeSpSnap *sp) {
  int seq;
  unsigned cause;
  if (!mb_resume_log_step(&resume_log, &seq, &cause)) return;
  int with_sp = has_sp && sp;
  LOG("resume_frame: n=%d cause=0x%x path=%s fb=%dx%d fbuf=%d can_age=%d partial=%d layers_ok=%d enc_miss=%d"
      " low_end=%d solid=%d thermal=0x%x settling=%d sp_hits=%u sp_miss=%u reason=%d sub=0x%x age=%d shown=%d"
      " ab=0x%x",
      seq, cause, path, (int)fb_w, (int)fb_h, fbuf != NULL, can_age, window_egl.has_partial_update, layers_ok,
      (int)encode_missing, __atomic_load_n(&low_end_gpu_solid, __ATOMIC_RELAXED),
      __atomic_load_n(&solid_until_ns, __ATOMIC_RELAXED) != 0, (unsigned)mb_host_thermal_cause(),
      gl_adaptive_settling(), with_sp ? sp->hits : 0u, with_sp ? sp->misses : 0u,
      with_sp ? (int)sp->last_reason : -1, with_sp ? sp->last_sub : 0u, with_sp ? (int)sp->last_age : -1,
      with_sp ? (int)sp->last_shown : -1, gl_surface_part_ab_mask());
}

JNIEXPORT void JNICALL Java_dev_invar_Native_draw(JNIEnv *env, jclass c, jint view_gen) {
  keep_taken(1);
  int ops_only = gl_ops_only_frame;
  gl_ops_only_frame = 0;
  android_retry_glass();
  int layers_ok = drain_layer_ops_up_to(env, taken_layer_seq(), LAYERS_FRAME);
  if (ops_only) {
    if (!layers_ok) {
      encode_missing = 1;
      surface_forget();
    }
    if (!fbuf) {
      surface_forget();
      glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
      glDisable(GL_SCISSOR_TEST);
      glClearColor(0, 0, 0, 0);
      glClear(GL_COLOR_BUFFER_BIT);
      resume_frame_log("draw_ops_empty", 0, layers_ok, 0, NULL);
      fm_shown(0);
      return;
    }
    surface_forget();
    draw_kept();
    resume_frame_log("draw_ops_kept", 0, layers_ok, 0, NULL);
    fm_shown(!encode_missing);
    return;
  }
  int can_age = window_can_age();
  gl_present_window_damage(view_gen, can_age ? window_age : NULL,
                           can_age && window_egl.has_partial_update ? window_set_damage : NULL);
  MBResumeSpSnap snap;
  window_present_note(can_age, &snap);
  // (shown whole, no picture missing in it: the frames after it that show nothing new let go, fm_quiet)
  // The window encode resets encode_missing after the offscreen passes.
  if (!layers_ok) {
    encode_missing = 1;
    surface_forget();
  }
  if (image_log()) {
    int missing = 0;
    int n = image_log_scan(fbuf, kept_count, &missing);
    LOG("image_log: ms=%.2f shown images=%d missing=%d", image_log_ms(), n, missing);
  }
  resume_frame_log("draw", can_age, layers_ok, 1, &snap);
  fm_shown(!encode_missing);
}

// It draws a slide's frames alone (@hostapi.ways_here): only in normal two-thread mode, not on ownClock/ONE shots.
int32_t mb_host_ways_here(void) { return (!one_thread && !own_clock) ? 1 : 0; }

void mb_host_group_way(int32_t id, const double *way, int32_t n) {
  pthread_mutex_lock(&drive_mu);
  mb_drive_way(&drive, id, way, n);
  pthread_mutex_unlock(&drive_mu);
}

void mb_host_self_drive(double until, const float *inst, int32_t n) {
  JNIEnv *env = env_();
  int started = 0;
  int64_t gen = 0;
  if (!one_thread && !own_clock) {
    pthread_mutex_lock(&drive_mu);
    mb_drive_keep(&drive, inst, n);
    mb_drive_start(&drive, until);
    started = drive.on;
    if (started) gen = ++drive_gen;
    atomic_store_explicit(&drive_active, started, memory_order_release);
    pthread_mutex_unlock(&drive_mu);
  }
  if (!started || !(*env)->CallStaticBooleanMethod(env, host_cls, m_start_drive, (jlong)gen)) {
    pthread_mutex_lock(&drive_mu);
    if (!started || drive_gen == gen) drive_stop_locked();
    pthread_mutex_unlock(&drive_mu);
    mb_host_request_frame();
  }
}

JNIEXPORT jboolean JNICALL Java_dev_invar_Native_driveActive(JNIEnv *env, jclass c) {
  return atomic_load_explicit(&drive_active, memory_order_acquire) ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_driveStop(JNIEnv *env, jclass c) { drive_stop(); }

// Generation-scoped stop: only stops if `expected_gen` is still the active native generation (stale callbacks dropped).
JNIEXPORT void JNICALL Java_dev_invar_Native_driveStopGen(JNIEnv *env, jclass c, jlong expected_gen) {
  pthread_mutex_lock(&drive_mu);
  if (drive_gen == (int64_t)expected_gen) drive_stop_locked();
  pthread_mutex_unlock(&drive_mu);
}

JNIEXPORT jlong JNICALL Java_dev_invar_Native_driveFrames(JNIEnv *env, jclass c) {
  return (jlong)atomic_load_explicit(&drive_frames, memory_order_relaxed);
}

// (GL thread) draw one self-driven frame for `expected_gen` at `at_ms` without waking the app thread.
// Returns: 1 = drew frame, 0 = ended or OOM (wake app), -1 = stale generation (ignored, do not disturb active drive).
JNIEXPORT jint JNICALL Java_dev_invar_Native_drawDrive(JNIEnv *env, jclass c, jlong expected_gen, jdouble at_ms,
                                                      jint view_gen) {
  pthread_mutex_lock(&drive_mu);
  if (drive_gen != (int64_t)expected_gen) {
    pthread_mutex_unlock(&drive_mu);
    return -1;
  }
  if (!mb_drive_due(&drive, at_ms)) {
    drive_stop_locked();
    pthread_mutex_unlock(&drive_mu);
    return 0;
  }
  if (drive_out_cap < drive.n) {
    float *grown = (float *)realloc(drive_out, sizeof(float) * (size_t)drive.n * MB_GROUP_INST);
    if (!grown) {
      drive_stop_locked();
      pthread_mutex_unlock(&drive_mu);
      return 0;
    }
    drive_out = grown;
    drive_out_cap = drive.n;
  }
  int32_t n = mb_drive_frame(&drive, drive_out, at_ms);
  if (mb_render_drive_seen) mb_render_drive_seen(at_ms, drive_out, n);
  size_t need = gl_frame_floats(n);
  if (fcap < need) {
    fm_pool_give(fbuf, fcap);
    fbuf = fm_pool_take(need, &fcap);
    if (!fbuf) {
      fcap = 0;
      kept_count = 0;
      drive_stop_locked();
      pthread_mutex_unlock(&drive_mu);
      return 0;
    }
  }
  kept_count = mb_groups_floats_scan(fbuf, drive_out, n, mb_groups_cull_at(drive_scale), &kept_scan_flags);
  int had_layers = gl_layers_n > 0;
  if (kept_scan_flags & MB_SCAN_POS_TEX) flip_layer_uvs(fbuf, kept_count);
  kept_layer_uvs_flipped = had_layers;
  kept_r = drive_r;
  kept_g = drive_g;
  kept_b = drive_b;
  cur_w = drive_w;
  cur_h = drive_h;
  cur_scale = drive_scale;
  atomic_fetch_add_explicit(&drive_frames, 1, memory_order_relaxed);
  pthread_mutex_unlock(&drive_mu);

  gl_dirty_add(0.0, 0.0, -1.0, -1.0);
  android_retry_glass();
  int can_age = window_can_age();
  gl_present_window_damage(view_gen, can_age ? window_age : NULL,
                           can_age && window_egl.has_partial_update ? window_set_damage : NULL);
  window_present_note(can_age, NULL);
  fm_shown(!encode_missing);
  return 1;
}

void mb_render_adaptive_reset(void) { gl_adaptive_reset(); }

int mb_render_adaptive_settling(void) { return gl_adaptive_settling(); }

JNIEXPORT jboolean JNICALL Java_dev_invar_Native_adaptiveSettling(JNIEnv *env, jclass c) {
  return gl_adaptive_settling() ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_dev_invar_Native_pollAdaptiveSettling(JNIEnv *env, jclass c) {
  (void)env;
  (void)c;
  return gl_poll_adaptive_settling() ? JNI_TRUE : JNI_FALSE;
}

// (MBView.trim, GL thread, its context current: the view paused, the system short of memory)
JNIEXPORT void JNICALL Java_dev_invar_Native_trim(JNIEnv *env, jclass c) {
  mb_resume_log_arm(&resume_log, MB_RESUME_TRIM);
  drain_layer_ops_up_to(env, taken_layer_seq(), LAYERS_OTHER);
  mb_render_trim();
  fm_shown(0);
}

// Both drawing modes consume the renderer's sticky flags on the GL thread.
// JNI-only scheduling signal for FramePacer.SolidWake, outside the renderer's error bits.
enum { SOLID_WINDOW_STARTED = 4 };
JNIEXPORT jint JNICALL Java_dev_invar_Native_takeGpuError(JNIEnv *env, jclass c) {
  (void)env, (void)c;
  int err = mb_render_take_gpu_error();
  if (err) {
    int64_t until = __atomic_load_n(&solid_until_ns, __ATOMIC_RELAXED);
    int64_t next = gl_solid_step(until, android_monotonic_ns(), err);
    if (next != until) {
      __atomic_store_n(&solid_until_ns, next, __ATOMIC_RELAXED);
      err |= SOLID_WINDOW_STARTED;
      fm_shown(0);
    }
  }
  return (jint)err;
}

// (MBView.onDrawFrame, GL thread: only a native view's picture changed since the last frame, or nothing to draw but the
// surface to fill)
JNIEXPORT void JNICALL Java_dev_invar_Native_redraw(JNIEnv *env, jclass c, jint view_gen) {
  // (no frame of the app's yet, a new surface's first not come in a while: left clear, the window's ground under it)
  if (!fbuf) {
    surface_forget();
    glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    resume_frame_log("redraw_empty", 0, -1, 0, NULL);
    fm_shown(0);
    return;
  }
  android_retry_glass();
  int settling = gl_adaptive_settling();
  if (view_gen && settling && (gl_surface_part_ab_mask() & MB_SP_AB_KEEP_HISTORY)) {
    int can_age = window_can_age();
    gl_adaptive_step_window_damage(view_gen, can_age ? window_age : NULL,
                                   can_age && window_egl.has_partial_update ? window_set_damage : NULL);
    MBResumeSpSnap snap;
    window_present_note(can_age, &snap);
    resume_frame_log("redraw_part", can_age, -1, 1, &snap);
  } else {
    surface_forget();
    if (settling) gl_adaptive_step();
    else draw_kept();
    resume_frame_log(settling ? "redraw_settle" : "redraw_kept", 0, -1, 0, NULL);
  }
  fm_shown(!encode_missing);
}

// What the app's thread asks of the GL context and waits for (a read back or query), done there (Native.glSyncJob,
// from MBView.glSyncJob: the frame pending taken first, as the one presented last) with owned per-call input/output
// buffers so an aborted or timed-out waiter never aliases the GL thread, or inline with both on one thread.
static int32_t image_pixels_gl(int32_t id, int w, int h, moonbit_bytes_t out);

typedef struct {
  int32_t target_layer_id, pw, ph, n_uniforms, n_tex, flags;
  const double *uniforms;
  const int32_t *tex_ids;
} MBShaderRunArgs;

typedef struct {
  int32_t pw, ph, clear;
  int32_t n_verts, n_indices, n_cmds;
  const float *verts;
  const int32_t *indices;
  const float *cmds;
} MBMeshDrawArgs;

void mb_images_upload(void);

typedef struct {
  GL3DRequest req;
  int32_t *ids_copy;
  uint8_t *data_copy;
} MBGl3dOwnedReq;

static void gl3d_owned_req_free(void *ptr) {
  MBGl3dOwnedReq *o = (MBGl3dOwnedReq *)ptr;
  if (!o) return;
  free(o->ids_copy);
  free(o->data_copy);
  free(o);
}

static MBGl3dOwnedReq *gl3d_owned_req_clone(const GL3DRequest *src, size_t *out_len) {
  *out_len = 0;
  if (!src) return NULL;
  MBGl3dOwnedReq *o = (MBGl3dOwnedReq *)calloc(1, sizeof *o);
  if (!o) return NULL;
  o->req = *src;
  o->req.ids = NULL;
  o->req.data = NULL;
  o->req.out = NULL;
  switch (src->op) {
    case G3_NAME:
      if (src->w > 0 && src->out) *out_len = (size_t)src->w;
      break;
    case G3_MEMORY:
      if (src->out) *out_len = sizeof(uint64_t);
      break;
    case G3_COUNTS:
      if (src->out) *out_len = 5u * sizeof(int32_t);
      break;
    case G3_BUFFER:
    case G3_UPDATE:
    case G3_TEXTURE:
    case G3_PIPE:
    case G3_PASS:
      if (src->len < 0 || (src->len > 0 && (uint64_t)src->len > SIZE_MAX)) goto fail;
      if (src->len > 0 && src->data) {
        o->data_copy = (uint8_t *)mb_glsync_memdup(src->data, (size_t)src->len);
        if (!o->data_copy) goto fail;
        o->req.data = o->data_copy;
      }
      break;
    case G3_BATCH:
      if (src->w < 0 || src->len < 0 || (src->len > 0 && (uint64_t)src->len > SIZE_MAX)) goto fail;
      if (src->w > 0 && (size_t)src->w > SIZE_MAX / sizeof(int32_t)) goto fail;
      if (src->w > 0 && src->ids) {
        o->ids_copy = (int32_t *)mb_glsync_memdup(src->ids, (size_t)src->w * sizeof(int32_t));
        if (!o->ids_copy) goto fail;
        o->req.ids = o->ids_copy;
      }
      if (src->len > 0 && src->data) {
        o->data_copy = (uint8_t *)mb_glsync_memdup(src->data, (size_t)src->len);
        if (!o->data_copy) goto fail;
        o->req.data = o->data_copy;
      }
      break;
    default:
      break;
  }
  return o;
fail:
  gl3d_owned_req_free(o);
  return NULL;
}

static int32_t gl_sync_run_args(int kind, int id, const void *in, int32_t count,
                                int32_t w, int32_t h, int32_t x, int32_t y,
                                double r, double g, double b, double scale, void *out) {
  switch (kind) {
    case 12: return gl3d_run((const GL3DRequest *)in);
    case 1: return gles_drawn_pixels(x, y, w, h, out);
    case 2: {
      // Only inline one-thread mode calls MBText.flush() here; two-thread mode snapshots and
      // clears MBText.placed on the app thread before enqueuing so GL never races it.
      if (one_thread) {
        JNIEnv *env = env_();
        if ((*env)->CallStaticBooleanMethod(env, text_cls, m_flush, JNI_FALSE)) return 0;
      }
      return gles_pixels_of(in, count, r, g, b, scale, w, h, out);
    }
    case 3: return image_pixels_gl(id, w, h, out);
    case 6:
      return gl_shader_create(id, (const char *)in);
    case 7:
      gl_shader_destroy(id);
      return 1;
    case 8: {
      const MBShaderRunArgs *a = (const MBShaderRunArgs *)in;
      if (!a) return 0;
      if (a->n_tex > 0) mb_images_upload();
      return gl_shader_run(id, a->target_layer_id, a->pw, a->ph, a->uniforms, a->n_uniforms, a->tex_ids,
                           a->n_tex, a->flags);
    }
    case 9:
      return gl_layer_read_rgba(id, (uint8_t *)out, count);
    case 11:
      return gl_layer_upload_rgba(id, w, h, (const uint8_t *)in, count);
    case 10: {
      const MBMeshDrawArgs *a = (const MBMeshDrawArgs *)in;
      if (!a) return 0;
      if (a->n_cmds > 0) mb_images_upload();
      return gl_mesh_draw_batch(id, a->pw, a->ph, a->clear, a->verts, a->n_verts,
                                a->indices, a->n_indices, a->cmds, a->n_cmds);
    }
  }
  return 0;
}

static int32_t gl_sync_run_job(MBGlSyncJob *j) {
  switch (j->kind) {
    case 12: {
      MBGl3dOwnedReq *o = (MBGl3dOwnedReq *)j->owned_in;
      if (!o) return 0;
      o->req.out = j->owned_out;
      return gl3d_run(&o->req);
    }
    case 8: {
      const MBGlSyncShaderArgs *a = (const MBGlSyncShaderArgs *)j->owned_in;
      if (!a) return 0;
      if (a->n_tex > 0) mb_images_upload();
      return gl_shader_run(j->id, a->target_layer_id, a->pw, a->ph, a->uniforms, a->n_uniforms, a->tex_ids,
                           a->n_tex, a->flags);
    }
    case 10: {
      const MBGlSyncMeshArgs *a = (const MBGlSyncMeshArgs *)j->owned_in;
      if (!a) return 0;
      if (a->n_cmds > 0) mb_images_upload();
      return gl_mesh_draw_batch(j->id, a->pw, a->ph, a->clear, a->verts, a->n_verts,
                                a->indices, a->n_indices, a->cmds, a->n_cmds);
    }
    default:
      return gl_sync_run_args(j->kind, j->id, j->owned_in, j->count, j->w, j->h, j->x, j->y,
                              j->r, j->g, j->b, j->scale, j->owned_out);
  }
}

static MBGlSyncJob *gl_sync_build_job(int kind, int id, const void *in, int32_t count, double r, double g, double b,
                                      double scale, int32_t x, int32_t y, int32_t w, int32_t h, const void *caller_out) {
  void *owned_in = NULL;
  void (*free_in)(void *) = NULL;
  size_t out_len = 0;
  switch (kind) {
    case 1:
    case 3:
      if (!caller_out || w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 4u / (size_t)h) return NULL;
      out_len = (size_t)w * (size_t)h * 4u;
      break;
    case 2:
      if (!caller_out || count <= 0 || !in || w <= 0 || h <= 0 ||
          (size_t)count > SIZE_MAX / ((size_t)MB_INST * sizeof(float)) ||
          (size_t)w > SIZE_MAX / 4u / (size_t)h) return NULL;
      owned_in = mb_glsync_memdup(in, (size_t)count * (size_t)MB_INST * sizeof(float));
      if (!owned_in) return NULL;
      free_in = free;
      out_len = (size_t)w * (size_t)h * 4u;
      break;
    case 6:
      if (!in) return NULL;
      owned_in = mb_glsync_strdup((const char *)in);
      if (!owned_in) return NULL;
      free_in = free;
      break;
    case 7:
      break;
    case 8: {
      const MBShaderRunArgs *a = (const MBShaderRunArgs *)in;
      if (!a) return NULL;
      MBGlSyncShaderArgs *copy = mb_glsync_shader_args_clone(
          a->target_layer_id, a->pw, a->ph, a->uniforms, a->n_uniforms, a->tex_ids, a->n_tex, a->flags);
      if (!copy) return NULL;
      owned_in = copy;
      free_in = mb_glsync_shader_args_free;
      break;
    }
    case 9:
      if (!caller_out || count <= 0) return NULL;
      out_len = (size_t)count;
      break;
    case 10: {
      const MBMeshDrawArgs *a = (const MBMeshDrawArgs *)in;
      if (!a) return NULL;
      MBGlSyncMeshArgs *copy = mb_glsync_mesh_args_clone(
          a->pw, a->ph, a->clear, a->verts, a->n_verts, a->indices, a->n_indices, a->cmds, a->n_cmds);
      if (!copy) return NULL;
      owned_in = copy;
      free_in = mb_glsync_mesh_args_free;
      break;
    }
    case 11:
      if (count < 0 || (count > 0 && !in)) return NULL;
      if (count > 0) {
        owned_in = mb_glsync_memdup(in, (size_t)count);
        if (!owned_in) return NULL;
        free_in = free;
      }
      break;
    case 12: {
      MBGl3dOwnedReq *copy = gl3d_owned_req_clone((const GL3DRequest *)in, &out_len);
      if (!copy) return NULL;
      owned_in = copy;
      free_in = gl3d_owned_req_free;
      break;
    }
    default:
      return NULL;
  }
  return mb_glsync_job_new(kind, id, count, r, g, b, scale, x, y, w, h, owned_in, free_in, out_len);
}

// Note: layers written by aborted jobs (kinds 8, 10, 11) stay owned by the caller's ShaderTarget /
// layer_destroy lifecycle (and GPU reset); undo only deletes newly allocated handles from kinds 6 and 12.
static void gl_sync_undo_job(const MBGlSyncJob *j) {
  if (!j || !j->result) return;
  if (j->kind == 6) {
    gl_shader_destroy(j->id);
    return;
  }
  if (j->kind == 12) {
    const MBGl3dOwnedReq *o = (const MBGl3dOwnedReq *)j->owned_in;
    if (!o) return;
    switch (o->req.op) {
      case G3_BUFFER: gl3d_drop(G3_DROP_BUFFER, o->req.id); break;
      case G3_TEXTURE: gl3d_drop(G3_DROP_TEXTURE, o->req.id); break;
      case G3_SAMPLER: gl3d_drop(G3_DROP_SAMPLER, o->req.id); break;
      case G3_PIPE: gl3d_drop(G3_DROP_PIPE, o->req.id); break;
      case G3_BATCH:
        if (o->ids_copy && o->req.w > 0) {
          for (int i = 0; i < o->req.w; ++i) {
            if (o->ids_copy[i] > 0) gl3d_drop(G3_DROP_PIPE, o->ids_copy[i]);
          }
        }
        break;
      default: break;
    }
  }
}

static void gl_sync_copy_out(const MBGlSyncJob *j, void *caller_out) {
  if (j->kind == 9) {
    mb_glsync_job_copy_out(j, caller_out, 1, 0);
    return;
  }
  if (j->kind == 12) {
    const MBGl3dOwnedReq *o = (const MBGl3dOwnedReq *)j->owned_in;
    if (!o || !j->result) return;
    if (o->req.op == G3_NAME) {
      mb_glsync_job_copy_out(j, caller_out, 1, 1);
    } else if (o->req.op == G3_MEMORY || o->req.op == G3_COUNTS) {
      mb_glsync_job_copy_out(j, caller_out, 0, 0);
    }
    return;
  }
  mb_glsync_job_copy_out(j, caller_out, 0, 0);
}

// (GL thread) the job taken up, before anything done for it: the frame, glyphs and images that go first may be what hangs
JNIEXPORT void JNICALL Java_dev_invar_Native_glSyncBegan(JNIEnv *env, jclass c, jlong job_ptr) {
  (void)env;
  (void)c;
  MBGlSyncJob *j = (MBGlSyncJob *)(intptr_t)job_ptr;
  if (!j) return;
  atomic_store_explicit(&j->began_ns, android_monotonic_ns(), memory_order_release);
  mb_glsync_wait_phase(&gl_sync_wait, j, MB_GLSYNC_WAIT_BEGAN);
}

// (the waiting thread, still waiting after a while: GlSyncCoordinator) the wait under way said to the system's log,
// which a report of the app not responding carries: a wait that never ends says nothing after it
JNIEXPORT void JNICALL Java_dev_invar_Native_glSyncStillWaiting(JNIEnv *env, jclass c) {
  (void)env;
  (void)c;
  char line[200];
  if (mb_glsync_wait_line(&gl_sync_wait, android_monotonic_ns(), line, sizeof line)) LOG("%s", line);
}

JNIEXPORT void JNICALL Java_dev_invar_Native_glSyncRun(JNIEnv *env, jclass c, jlong job_ptr, jboolean rejected) {
  (void)c;
  int took = gl_taken.has;
  if (rejected) fm_reject(&gl_taken, 0, gl_kept_valid);
  else keep_taken(0);
  MBGlSyncJob *j = (MBGlSyncJob *)(intptr_t)job_ptr;
  if (!j) return;
  if (!mb_glsync_job_cancelled(j)) {
    if (j->kind == 1) surface_forget();
    // Never call MBText.flush() from the GL thread; MBView.glSyncJob queued glyphs via glyphsOnly.
    drain_layer_ops_up_to(env, UINT64_MAX, rejected ? LAYERS_REJECTED : took ? LAYERS_FRAME : LAYERS_OTHER);
    // Single CAS PENDING -> STARTED: cannot race with gl_sync's PENDING -> CANCELLED.
    if (mb_glsync_job_try_start(j)) {
      mb_glsync_wait_phase(&gl_sync_wait, j, MB_GLSYNC_WAIT_RUNNING);
      // A read of the window still sees its kept picture. An explicit instance list cannot be drawn on loss.
      j->result = rejected && j->kind == 2 ? 0 : gl_sync_run_job(j);
    }
  }
}

JNIEXPORT void JNICALL Java_dev_invar_Native_glSyncFinish(JNIEnv *env, jclass c, jlong job_ptr, jboolean undo) {
  (void)env;
  (void)c;
  MBGlSyncJob *j = (MBGlSyncJob *)(intptr_t)job_ptr;
  if (!j) return;
  if (undo && j->result) {
    gl_sync_undo_job(j);
  }
  mb_glsync_job_release(j);
}

// This thread's slow waits since it last asked, by kind: until the GL thread began, and from then on (ns). Its own
// thread asks (mb_host_gl_sync_took, as the journal takes a piece's parts).
#define MB_GLSYNC_KINDS 13
static _Thread_local int64_t gl_sync_took[MB_GLSYNC_KINDS][2];
static _Thread_local int gl_sync_took_any;

int32_t mb_host_gl_sync_took(double *out) {
  if (!gl_sync_took_any || !out) return 0;
  for (int k = 1; k < MB_GLSYNC_KINDS; k++) {
    int64_t *t = gl_sync_took[k];
    if (!t[0] && !t[1]) continue;
    out[0] = (double)t[0] / 1e6;
    out[1] = (double)t[1] / 1e6;
    t[0] = t[1] = 0;
    return k;
  }
  gl_sync_took_any = 0;
  return 0;
}

// What MBView.glSyncJob answers (GlSyncCoordinator's).
enum { GL_SYNC_REFUSED = 0, GL_SYNC_DONE = 1, GL_SYNC_ABORTED = 2, GL_SYNC_TIMED_OUT = 3 };

// A call that ends with nothing for its caller (0, as one that failed on the GL thread) said to the system's log with
// why, or what it was for (a layer's pixels, a shader) is missing with no trace. An app in the background may go on
// asking with no surface to draw on: of those refused in a row the first alone is said.
static void gl_sync_note(int kind, int id, int status, const char *why, int64_t t0) {
  static atomic_int refused;
  int was = atomic_exchange_explicit(&refused, status == GL_SYNC_REFUSED, memory_order_relaxed);
  if (status == GL_SYNC_DONE || (was && status == GL_SYNC_REFUSED)) return;
  if (!why) {
    why = status == GL_SYNC_REFUSED     ? "not queued: the view is paused or has no surface"
          : status == GL_SYNC_TIMED_OUT ? "given up: the GL thread did not take it up"
                                        : "given up: the view paused or lost its surface";
  }
  LOG("gl_sync lost: kind=%d (%s) id=%d ms=%.2f %s", kind, mb_glsync_kind_name(kind), id,
      (double)(android_monotonic_ns() - t0) / 1e6, why);
}

static int32_t gl_sync(int kind, int id, const void *in, int32_t count, double r, double g, double b, double scale,
                       int32_t x, int32_t y, int32_t w, int32_t h, void *out) {
  int64_t t0 = android_monotonic_ns();
  int64_t began = 0;
  int32_t res = 0;
  gl_sync_last_started = 0;
  if (one_thread) {
    gl_sync_last_started = 1;
    res = gl_sync_run_args(kind, id, in, count, w, h, x, y, r, g, b, scale, out);
  } else {
    MBGlSyncJob *job = gl_sync_build_job(kind, id, in, count, r, g, b, scale, x, y, w, h, out);
    if (!job) return 0;
    JNIEnv *env = env_();
    jint status = GL_SYNC_REFUSED;
    const char *why = NULL;
    if (!env || !mbview_cls || !m_gl_sync_job) {
      why = env ? "not queued: no MBView.glSyncJob" : "not queued: not a thread of Java's";
    } else {
      mb_glsync_wait_begin(&gl_sync_wait, job, t0);
      uint64_t wait = job->wait;
      status = (*env)->CallStaticIntMethod(env, mbview_cls, m_gl_sync_job, (jlong)(intptr_t)job, (jint)kind);
      mb_glsync_wait_end(&gl_sync_wait, wait);
      if ((*env)->ExceptionCheck(env)) {
        // (it throws nothing once the job is queued: GlSyncCoordinator.submit)
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
        status = GL_SYNC_REFUSED;
        why = "not queued: MBView.glSyncJob threw";
      }
    }
    // (this thread still holds its own reference here, whatever became of the job)
    began = atomic_load_explicit(&job->began_ns, memory_order_acquire);
    if (status == GL_SYNC_DONE) {
      gl_sync_last_started = mb_glsync_job_started(job);
      res = job->result;
      gl_sync_copy_out(job, out);
    } else {
      // Single CAS PENDING -> CANCELLED: what the GL thread has not started by now it never does.
      (void)mb_glsync_job_try_cancel(job);
      gl_sync_last_started = mb_glsync_job_started(job);
      // Never queued: the GL thread's reference is this one's to drop too.
      if (status == GL_SYNC_REFUSED) mb_glsync_job_release(job);
    }
    mb_glsync_job_release(job);
    gl_sync_note(kind, id, status, why, t0);
  }
  int64_t elapsed_ns = android_monotonic_ns() - t0;
  if (elapsed_ns > 4000000LL) {
    int64_t before = one_thread ? 0 : began ? began - t0 : elapsed_ns;
    LOG("gl_sync slow: kind=%d id=%d ms=%.2f until_begun=%.2f", kind, id, (double)elapsed_ns / 1000000.0,
        (double)before / 1000000.0);
    if (!one_thread && kind > 0 && kind < MB_GLSYNC_KINDS) {
      gl_sync_took[kind][0] += before;
      gl_sync_took[kind][1] += elapsed_ns - before;
      gl_sync_took_any = 1;
    }
  }
  return res;
}

int32_t mb_render_drawn_pixels(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t out) {
  if (!out || w <= 0 || h <= 0 || x < 0 || y < 0 || (size_t)w > SIZE_MAX / 4u / (size_t)h) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)w * (size_t)h * 4u) return 0;
  return gl_sync(1, 0, NULL, 0, 0, 0, 0, 0, x, y, w, h, out);
}

int32_t mb_render_pixels_of(const float *inst, int32_t count, double r, double g, double b, double scale, int32_t w,
                            int32_t h, moonbit_bytes_t out) {
  if (!out || count <= 0 || !(scale > 0) || w <= 0 || h <= 0 || (size_t)w > SIZE_MAX / 4u / (size_t)h) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)w * (size_t)h * 4u) return 0;
  return gl_sync(2, 0, inst, count, r, g, b, scale, 0, 0, w, h, out);
}

// Without the surface (an offscreen render: started as an app, on the GL thread with the surface's context
// current): gles_render.h's framebuffer of its own, the text at the list's scale (MBText.setScale, not the screen's
// density), the images' uploads done when it asks (Images.hold, mb_render_spin).
double mb_host_now(void);

int mb_render_init_offscreen(double w, double h, double scale) {
  JNIEnv *env = env_();
  if (!gl_offscreen(w, h, scale)) return 0;
  (*env)->CallStaticVoidMethod(env, text_cls, m_text_scale, (jfloat)scale);
  (*env)->CallStaticVoidMethod(env, images_cls, m_img_hold);
  return 1;
}

void mb_render_draw_timed(const float *inst, int32_t count, double r, double g, double b, double *out) {
  // the GPU's time where the driver measures it (GL_EXT_disjoint_timer_query's GL_TIME_ELAPSED_EXT)
  static int timer = -1;
  static GLuint q;
  if (timer < 0) {
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    timer = ext && strstr(ext, "GL_EXT_disjoint_timer_query") != NULL;
    if (timer) glGenQueries(1, &q);
  }
  // (the stages timed, gl_gpu_stages_*: their own GL_TIME_ELAPSED_EXT queries time the frames, none around them, as two
  // of that target are never open at once)
  int timed = timer && !__atomic_load_n(&gs.on, __ATOMIC_ACQUIRE);
  double t0 = mb_host_now();
  if (timed) glBeginQuery(0x88BF, q);
  mb_host_present((float *)inst, count, r, g, b);
  if (timed) glEndQuery(0x88BF);
  glFinish();
  out[0] = mb_host_now() - t0;
  // (the stages timed: the frame's GPU time theirs, summed, -1 where not known)
  out[1] = timed ? -1 : gl_gpu_stages_take_last_ms();
  if (timed) {
    GLuint ns = 0;
    glGetQueryObjectuiv(q, GL_QUERY_RESULT, &ns);
    GLint disjoint = 0;
    glGetIntegerv(0x8FBB, &disjoint);
    if (!disjoint) out[1] = ns / 1e6;
  }
}

// A benchmark's GPU diagnostics (bench_gpu --replay), as linux_render.c's: the frames' GPU time by stage, one frame in
// `every` (gles_render.h gl_gpu_stages_*, with gs_proc as the surface's), surface_part's and lookahead's counts, all put
// back to none as it begins; taken whole with mb_render_gpu_diag_take (gl_bench_diag_take's 32).
void mb_render_gpu_diag_enable(int32_t every) {
  gl_gpu_stages_enable(every > 0 ? every : 1, gs_proc);
  double dropped[22];
  gl_gpu_stages_take(dropped);
  sp_present_diag_reset();
  int discard[3];
  gl_lookahead_diag_take(discard);
}

int32_t mb_render_gpu_diag_take(double *out, int32_t cap) { return gl_bench_diag_take(out, cap); }

// the images decoded meanwhile uploaded here (Images.pump), then a while for more
void mb_render_spin(double ms) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, images_cls, m_img_pump);
  struct timespec t = {(time_t)(ms / 1000), (long)(fmod(ms, 1000) * 1e6)};
  nanosleep(&t, NULL);
}

// The offscreen frame as a PNG: 1 when written.
int mb_render_snapshot(const char *path) { return target_fb ? gl_png(path, target_fb) : 0; }


// ---------------------------------------------------------------------------
// Java -> the app

JNIEXPORT void JNICALL Java_dev_invar_Native_start(JNIEnv *env, jclass c) {
  // invar_main returns after starting worker threads whose PionWorld keeps argv.
  static char *argv[] = {"invar", NULL};
  if (invar_main) {
    invar_main(1, argv);
  } else {
    __android_log_print(
        ANDROID_LOG_ERROR, "invar",
        "invar_main symbol not exported from app library; UI will not start "
        "(build with pionc --entry-symbol invar_main)");
  }
}

// how late the frame before reached the screen, as MBView said with this one (mb_host_frame_late)
static double frame_late;

// Whether the app is to be told of what was posted and has not been yet (mb_post_wake): set as it is asked to be,
// cleared as it is told (Native.posted) and as a frame begins (which takes all posted: messages_arrive), each before
// what was posted is taken, so a post after the take finds it clear and asks again.
static atomic_int post_woken;

JNIEXPORT jboolean JNICALL Java_dev_invar_Native_frame(JNIEnv *env, jclass c, jfloat w, jfloat h,
                                                     jfloat scale, jdouble now, jdouble late) {
  drive_stop();
  frame_late = late;
  // (the size it is laid out at: the GL thread's to draw at as it takes the frame, its own with both on one thread)
  app_w = w;
  app_h = h;
  app_scale = scale;
  if (one_thread) {
    if (cur_w != w || cur_h != h || cur_scale != scale) gl_kept_valid = 0;
    cur_w = w;
    cur_h = h;
    cur_scale = scale;
  }
  want_frame = 0;
  frame_now = now;
  // (the frame takes all that was posted as it begins: what is posted after asks to be told again; Host.posted, which
  // tells nothing while there is no view, left none owed)
  atomic_store_explicit(&post_woken, 0, memory_order_release);
  mb_mic_tell_android();
  mb_tilt_tell_android();
  app_in_frame = 1;
  if (cb.frame) cb.frame(0, w, h, scale, now);
  app_in_frame = 0;
  return want_frame ? JNI_TRUE : JNI_FALSE;
}

// A touch at its own time (MotionEvent.getEventTime, or a historical sample's: uptime ms, CLOCK_MONOTONIC as
// mb_host_now), which the app asks for while handling it (mb_host_event_time).
static _Thread_local double event_time = -1;
static _Thread_local const MBStylusSample *event_pen;

static void drive_take_back(void) {
  if (!atomic_load_explicit(&drive_active, memory_order_acquire)) return;
  drive_stop();
  mb_host_request_frame();
}

static void send_pointer(jint kind, jint id, jfloat x, jfloat y, jdouble t, const MBStylusSample *pen) {
  drive_take_back();
  const MBStylusSample *was_pen = event_pen;
  double was_time = event_time;
  event_pen = kind == 13 ? NULL : pen;
  event_time = t;
  if (cb.pointer) cb.pointer(0, kind, x, y, id);
  event_time = was_time;
  event_pen = was_pen;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_pointer(JNIEnv *env, jclass c, jint kind, jfloat x,
                                                   jfloat y, jdouble t) {
  send_pointer(kind, 0, x, y, t, NULL);
}

// A touch screen's finger (kinds 10-14, touches.pion), by its pointer id (where a press's button goes), at its time.
JNIEXPORT void JNICALL Java_dev_invar_Native_touch(JNIEnv *env, jclass c, jint kind, jint id, jfloat x, jfloat y,
                                                 jdouble t) {
  send_pointer(kind, id, x, y, t, NULL);
}

JNIEXPORT void JNICALL Java_dev_invar_Native_stylus(JNIEnv *env, jclass c, jint kind, jint id, jfloat x, jfloat y,
                                                  jdouble t, jint tool, jfloat force, jfloat maximum,
                                                  jdouble altitude, jdouble azimuth, jint flags) {
  MBStylusSample pen = {tool, force, maximum, altitude, azimuth, 0, flags};
  send_pointer(kind, id, x, y, t, &pen);
}

int32_t mb_host_event_stylus(double *out, int32_t len) { return mb_stylus_read(event_pen, out, len); }
double mb_host_event_time(void) { return event_time; }

// What a pointer's event came from (@hostapi.event_finger): a finger, as this system's are; not said.
int32_t mb_host_event_finger(void) { return -1; }

double mb_host_frame_late(void) { return frame_late; }

int32_t mb_host_platform(void) { return 2; }

JNIEXPORT void JNICALL Java_dev_invar_Native_key(JNIEnv *env, jclass c, jint code, jint mods) {
  drive_take_back();
  if (cb.key) cb.key(0, code, mods);
}

JNIEXPORT void JNICALL Java_dev_invar_Native_keyPhysical(JNIEnv *env, jclass c, jint flags, jint scan, jint code,
                                                       jint mods, jint plain, jint typed) {
  (void)env, (void)c;
  if (!key_physical) return;
  drive_take_back();
  key_physical(0, MB_KEY_PHYS_ANDROID | flags, scan, code, mods, plain > 0 ? mb_key_phys_char((uint32_t)plain) : 0,
               typed > 0 ? mb_key_phys_char((uint32_t)typed) : typed);
}

JNIEXPORT void JNICALL Java_dev_invar_Native_text(JNIEnv *env, jclass c, jint kind, jstring s,
                                                jint a, jint b) {
  if (cb.text) cb.text(0, kind, mstr(env, s), a, b);
}

// The system's back (MainActivity: OnBackAnimationCallback, its predictive back gesture; on older systems
// onBackPressed): kind 0 started, 1 moved, 2 gone back, 3 called off; x in logical pixels, edge 0 left, 1 right.
// The app in front or not (@hostapi.set_app_state), as MainActivity tells it (Host.appState), on the app's thread.
static void (*state_cb)(int32_t);
void mb_host_set_app_state(void (*f)(int32_t)) { state_cb = f; }
JNIEXPORT void JNICALL Java_dev_invar_Native_appState(JNIEnv *env, jclass c, jint state) {
  if (state_cb) state_cb(state);
}

// What the system says between frames (MainActivity: the app back on screen after a while, the device's network
// changed, a link it was opened with), posted on its channel for the app's handler (packages/hostapi/src/system.pion): the JSON's
// UTF-8 as Java made it (Native.post), the channel's name ASCII.
JNIEXPORT void JNICALL Java_dev_invar_Native_postBytes(JNIEnv *env, jclass c, jstring channel, jbyteArray json) {
  if (!channel || !json) return;
  const char *ch = (*env)->GetStringUTFChars(env, channel, NULL);
  if (!ch) return;
  jsize n = (*env)->GetArrayLength(env, json);
  jbyte *j = (*env)->GetByteArrayElements(env, json, NULL);
  if (j) {
    mb_post(ch, (const char *)j, (size_t)n, NULL, 0);
    (*env)->ReleaseByteArrayElements(env, json, j, JNI_ABORT);
  }
  (*env)->ReleaseStringUTFChars(env, channel, ch);
}

JNIEXPORT void JNICALL Java_dev_invar_Native_postBytesWithData(JNIEnv *env, jclass c, jstring channel, jbyteArray json,
                                                               jbyteArray data) {
  if (!channel || !json) return;
  const char *ch = (*env)->GetStringUTFChars(env, channel, NULL);
  if (!ch) return;
  jsize n = (*env)->GetArrayLength(env, json);
  jbyte *j = (*env)->GetByteArrayElements(env, json, NULL);
  if (j) {
    if (data) {
      jsize dn = (*env)->GetArrayLength(env, data);
      jbyte *d = dn > 0 ? (*env)->GetByteArrayElements(env, data, NULL) : NULL;
      mb_post(ch, (const char *)j, (size_t)n, d ? (const uint8_t *)d : NULL, d ? (size_t)dn : 0);
      if (d) (*env)->ReleaseByteArrayElements(env, data, d, JNI_ABORT);
    } else {
      mb_post(ch, (const char *)j, (size_t)n, NULL, 0);
    }
    (*env)->ReleaseByteArrayElements(env, json, j, JNI_ABORT);
  }
  (*env)->ReleaseStringUTFChars(env, channel, ch);
}

JNIEXPORT void JNICALL Java_dev_invar_Native_back(JNIEnv *env, jclass c, jint kind, jfloat x, jfloat progress,
                                                jint edge) {
  drive_take_back();
  if (back_cb) back_cb(0, kind, x, progress, edge);
}

// ---------------------------------------------------------------------------
// The host API the app calls

void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer,
                 mb_wheel_fn wheel, mb_key_fn key, mb_text_fn text) {
  cb.frame = frame;
  cb.pointer = pointer;
  cb.wheel = wheel;
  cb.key = key;
  cb.text = text;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_ownClock(JNIEnv *env, jclass c) { own_clock = 1; }

double mb_host_now(void) {
  if (own_clock) return frame_now;
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

// The time of day (host_native.pion's wall_ms): a run to a declared moment's (own_clock) from a fixed day
// (@ui.tester_wall's), on with its frames' clock.
double mb_host_wall_ms(void) {
  if (own_clock) return 1790000000000.0 + frame_now;
  struct timespec t;
  clock_gettime(CLOCK_REALTIME, &t);
  return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}

// how far local time is ahead of UTC then, in minutes (@hostapi.utc_offset_min); a run on its own clock's UTC
int32_t mb_host_utc_offset_min(double at_ms) {
  if (own_clock) return 0;
  time_t s = (time_t)(at_ms / 1000.0);
  struct tm local;
  if (!localtime_r(&s, &local)) return 0;
  return (int32_t)(local.tm_gmtoff / 60);
}

void mb_host_request_frame(void) {
  want_frame = 1;
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, host_cls, m_request_frame);
}

// A thread the VM did not know that posts (a core's own, the shell's): attached once, as it first posts, and let go
// as it ends (a thread that ends attached aborts the process), not attached and let go at every post (a Java thread
// made and let go each time, under the VM's locks: 0.3-1.5 ms a post on a phone). One the VM knew stays as it was.
static pthread_key_t post_attached;
static pthread_once_t post_attached_once = PTHREAD_ONCE_INIT;
static void shape_buf_let_go(JNIEnv *env);
static void post_detach(void *unused) {
  (void)unused;
  JNIEnv *env = NULL;
  if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) shape_buf_let_go(env);
  (*vm)->DetachCurrentThread(vm);
}
static void post_attached_key(void) { pthread_key_create(&post_attached, post_detach); }

static JNIEnv *post_env(void) {
  JNIEnv *env = NULL;
  if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) return env;
  JavaVMAttachArgs args = {JNI_VERSION_1_6, "invar post", NULL};
  if ((*vm)->AttachCurrentThread(vm, &env, &args) != JNI_OK) return NULL;
  pthread_once(&post_attached_once, post_attached_key);
  pthread_setspecific(post_attached, (void *)1);
  return env;
}

// A message posted from outside the frames (post.h), on whatever thread: the app told on its thread, between frames
// (Host.posted: Native.posted, below), and it takes what changes only signals then (ui's messages_between), a frame
// asked for only where something is left for one. Asked once till it is told (post_woken).
static void mb_post_wake(void) {
  if (!vm || !host_cls) return;
  if (atomic_exchange_explicit(&post_woken, 1, memory_order_acq_rel)) return;
  JNIEnv *env = post_env();
  if (!env) {
    atomic_store_explicit(&post_woken, 0, memory_order_release);
    return;
  }
  (*env)->CallStaticVoidMethod(env, host_cls, m_posted);
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

// Whether the system is in night mode (@hostapi.system_dark), as MainActivity keeps it (Host.systemDark: the
// configuration's uiMode, a frame asked for when it changes).
int32_t mb_host_system_dark(void) {
  JNIEnv *env = env_();
  return (*env)->CallStaticBooleanMethod(env, host_cls, m_system_dark) ? 1 : 0;
}

// Whether a screen reader is on (@hostapi.a11y_on: cached in g_a11y_enabled by A11y.refresh via Native.a11yEnabled,
// zero JNI per frame), and what the app's widgets are now for it (@hostapi.a11y_tree: MBView's A11y, the view's virtual nodes).
JNIEXPORT void JNICALL Java_dev_invar_Native_a11yEnabled(JNIEnv *env, jclass c, jboolean enabled) {
  (void)env;
  (void)c;
  atomic_store_explicit(&g_a11y_enabled, enabled ? 1 : 0, memory_order_release);
}

int32_t mb_host_a11y_on(void) {
  return atomic_load_explicit(&g_a11y_enabled, memory_order_acquire);
}

int32_t mb_host_screen_reader_on(void) {
  return mb_host_a11y_on();
}

void mb_host_a11y_tree(moonbit_string_t s) {
  JNIEnv *env = env_();
  jstring j = jstr(env, s);
  (*env)->CallStaticVoidMethod(env, host_cls, m_a11y_tree, j);
  (*env)->DeleteLocalRef(env, j);
}

void mb_host_set_window_zoom(double zoom) { (void)zoom; }
void mb_host_set_window_key(mb_window_key_fn f) { (void)f; }
void mb_host_set_key_physical(mb_key_physical_fn f) { key_physical = f; }
void mb_host_set_pinch(mb_pinch_fn f) { (void)f; }

// How much bigger the system's words setting makes words (@hostapi.font_scale), as MainActivity keeps it (Host.fontScale:
// the configuration's fontScale, a frame asked for when it changes).
double mb_host_font_scale(void) {
  JNIEnv *env = env_();
  return (double)(*env)->CallStaticFloatMethod(env, host_cls, m_font_scale);
}

// What the app was started to be used with (@hostapi.native_pointing): Host.nativePointing (a mouse or a touchpad among
// the input devices: keyboard and mouse; else touch).
int32_t mb_host_native_pointing(void) {
  JNIEnv *env = env_();
  return (int32_t)(*env)->CallStaticIntMethod(env, host_cls, m_native_pointing);
}

// Whether a keyboard is at hand (@hostapi.keyboard): Host.keyboard (a physical keyboard of letters among the input
// devices; a frame asked for as one comes or goes).
int32_t mb_host_keyboard(void) {
  JNIEnv *env = env_();
  return (int32_t)(*env)->CallStaticIntMethod(env, host_cls, m_keyboard);
}

// The app drawn dark or light (@hostapi.set_dark): the status and navigation bars' icons light on it or dark (Host.setDark).
void mb_host_set_dark(int32_t dark) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, host_cls, m_set_dark, (jboolean)(dark != 0));
}

// Turned sideways for a film (@hostapi.set_sideways): landscape and the system bars away, or upright (Host.setSideways).
void mb_host_set_sideways(int32_t on) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, host_cls, m_set_sideways, (jboolean)(on != 0));
}

// A phone held upright let turn as held, or upright only again (@hostapi.set_turnable, Host.setTurnable): whether it
// is one held upright.
int32_t mb_host_set_turnable(int32_t on) {
  JNIEnv *env = env_();
  return (*env)->CallStaticBooleanMethod(env, host_cls, m_set_turnable, (jboolean)(on != 0)) ? 1 : 0;
}

// Hide system bars independently of landscape mode (@hostapi.set_system_bars_hidden).
void mb_host_set_system_bars_hidden(int32_t hidden) {
  if (!vm || !host_cls || !m_set_system_bars_hidden) return;
  JNIEnv *env = post_env();
  if (!env) return;
  (*env)->CallStaticVoidMethod(env, host_cls, m_set_system_bars_hidden, (jboolean)(hidden != 0));
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

// The word around an offset as ICU finds it (Host.wordAt, @hostapi.word_at): start × 2³² + end, or -1.
double mb_host_word_at(moonbit_string_t text, int32_t off) {
  JNIEnv *env = env_();
  jstring t = jstr(env, text);
  jdouble v = (*env)->CallStaticDoubleMethod(env, host_cls, m_word_at, t, (jint)off);
  (*env)->DeleteLocalRef(env, t);
  return v;
}

// A URL handed to the system (Host.openUrl, @hostapi.open_url): ACTION_VIEW.
int32_t mb_host_open_url(moonbit_string_t url) {
  JNIEnv *env = env_();
  jstring u = jstr(env, url);
  jboolean ok = (*env)->CallStaticBooleanMethod(env, host_cls, m_open_url, u);
  (*env)->DeleteLocalRef(env, u);
  return ok ? 1 : 0;
}

// The app over another app done (Host.overDone, @hostapi.over_done): back to it, or on into the app's own activity.
void mb_host_over_done(int32_t open_app) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, host_cls, m_over_done, open_app ? JNI_TRUE : JNI_FALSE);
}

// A page in a browser's tab over the app (BrowserLogin.openTab, @hostapi.open_tab): a Custom Tab, ACTION_VIEW where no
// browser takes one.
int32_t mb_host_open_tab(moonbit_string_t url) {
  JNIEnv *env = env_();
  jstring u = jstr(env, url);
  jboolean ok = (*env)->CallStaticBooleanMethod(env, login_cls, m_open_tab, u);
  (*env)->DeleteLocalRef(env, u);
  return ok ? 1 : 0;
}

// Closes an active Custom Tab opened by mb_host_open_tab (BrowserLogin.closeTab, @hostapi.close_tab).
// Uses post_env() so calls from detached native threads safely attach (auto-detached on thread exit)
// and never dereference a NULL JNIEnv.
void mb_host_close_tab(void) {
  if (!vm || !login_cls || !m_close_tab) return;
  JNIEnv *env = post_env();
  if (!env) return;
  (*env)->CallStaticVoidMethod(env, login_cls, m_close_tab);
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

// What the notice that holds the app up while it listens for a browser says (LoginService.words, @hostapi.hold_words).
void mb_host_hold_words(moonbit_string_t channel, moonbit_string_t title, moonbit_string_t body) {
  JNIEnv *env = env_();
  jstring c = jstr(env, channel), t = jstr(env, title), b = jstr(env, body);
  (*env)->CallStaticVoidMethod(env, holds_cls, m_hold_words, c, t, b);
  (*env)->DeleteLocalRef(env, c);
  (*env)->DeleteLocalRef(env, t);
  (*env)->DeleteLocalRef(env, b);
}

// Sharing (Shares.java): words or a file to the system's share sheet; what another app shared in.
static int stream_exception(JNIEnv *env) {
  if (!(*env)->ExceptionCheck(env)) return 0;
  (*env)->ExceptionClear(env);
  return 1;
}

static int32_t stream_append(jclass cls, jmethodID method, int32_t handle, moonbit_bytes_t data) {
  JNIEnv *env = env_();
  jsize n = Moonbit_array_length(data);
  jbyteArray chunk = (*env)->NewByteArray(env, n);
  jboolean ok = JNI_FALSE;
  if (!stream_exception(env) && chunk) {
    if (n) (*env)->SetByteArrayRegion(env, chunk, 0, n, (const jbyte *)data);
    if (!stream_exception(env)) ok = (*env)->CallStaticBooleanMethod(env, cls, method, handle, chunk);
  }
  if (chunk) (*env)->DeleteLocalRef(env, chunk);
  return !stream_exception(env) && ok;
}

static void stream_close(jclass cls, jmethodID method, int32_t handle) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, cls, method, handle);
  stream_exception(env);
}

int32_t mb_host_share_begin(moonbit_string_t name, moonbit_string_t mime) {
  JNIEnv *env = env_();
  jstring n = jstr(env, name), m = NULL;
  jint handle = 0;
  if (!stream_exception(env) && n) {
    m = jstr(env, mime);
    if (!stream_exception(env) && m) handle = (*env)->CallStaticIntMethod(env, shares_cls, m_sh_begin, n, m);
  }
  if (n) (*env)->DeleteLocalRef(env, n);
  if (m) (*env)->DeleteLocalRef(env, m);
  return stream_exception(env) ? 0 : handle;
}

int32_t mb_host_share_append(int32_t handle, moonbit_bytes_t data) {
  return stream_append(shares_cls, m_sh_append, handle, data);
}

int32_t mb_host_share_finish(int32_t handle) {
  JNIEnv *env = env_();
  jboolean ok = (*env)->CallStaticBooleanMethod(env, shares_cls, m_sh_finish, handle);
  return !stream_exception(env) && ok;
}

void mb_host_share_end(int32_t handle) { stream_close(shares_cls, m_sh_end, handle); }

int32_t mb_host_install_package_begin(moonbit_string_t name) {
  JNIEnv *env = env_();
  jstring n = jstr(env, name);
  int failed = stream_exception(env) || !n;
  jint handle = failed ? 0 : (*env)->CallStaticIntMethod(env, updates_cls, m_ip_begin, n);
  if (n) (*env)->DeleteLocalRef(env, n);
  if (!stream_exception(env) && !failed) return handle;
  // Java could not answer. Escape UTF-16 units directly, including quotes and surrogate pairs.
  size_t len = Moonbit_array_length(name);
  char *json = malloc(64 + 6 * len);
  if (json) {
    size_t off = (size_t)sprintf(json, "{\"install\":{\"name\":\"");
    for (size_t i = 0; i < len; ++i) off += (size_t)sprintf(json + off, "\\u%04x", (unsigned)name[i]);
    off += (size_t)sprintf(json + off, "\",\"error\":\"stage_failed\"}}");
    mb_post("system", json, off, NULL, 0);
    free(json);
  }
  return 0;
}

int32_t mb_host_install_package_append(int32_t handle, moonbit_bytes_t data) {
  return stream_append(updates_cls, m_ip_append, handle, data);
}

void mb_host_install_package_finish(int32_t handle) { stream_close(updates_cls, m_ip_finish, handle); }
void mb_host_install_package_end(int32_t handle) { stream_close(updates_cls, m_ip_end, handle); }

int32_t mb_host_share(moonbit_string_t text, moonbit_string_t name, moonbit_string_t mime, moonbit_bytes_t data) {
  JNIEnv *env = env_();
  jstring t = jstr(env, text), n = jstr(env, name), m = jstr(env, mime);
  jbyteArray b = jbytes(env, data);
  jboolean ok = (*env)->CallStaticBooleanMethod(env, shares_cls, m_sh_share, t, n, m, b);
  (*env)->DeleteLocalRef(env, t);
  (*env)->DeleteLocalRef(env, n);
  (*env)->DeleteLocalRef(env, m);
  (*env)->DeleteLocalRef(env, b);
  return ok ? 1 : 0;
}

moonbit_string_t mb_host_shared_in(void) {
  JNIEnv *env = env_();
  jstring j = (jstring)(*env)->CallStaticObjectMethod(env, shares_cls, m_sh_in);
  moonbit_string_t out = j ? mstr(env, j) : moonbit_make_string_raw(0);
  if (j) (*env)->DeleteLocalRef(env, j);
  return out;
}

moonbit_bytes_t mb_host_shared_in_file(int32_t i) {
  JNIEnv *env = env_();
  jbyteArray a = (jbyteArray)(*env)->CallStaticObjectMethod(env, shares_cls, m_sh_file, i);
  jsize n = a ? (*env)->GetArrayLength(env, a) : 0;
  moonbit_bytes_t out = moonbit_make_bytes(n, 0);
  if (n) (*env)->GetByteArrayRegion(env, a, 0, n, (jbyte *)out);
  if (a) (*env)->DeleteLocalRef(env, a);
  return out;
}

// Updates (Updates.java): this build's version code, a newer one made ready and put in place, how that goes.
int32_t mb_host_app_version(void) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, updates_cls, m_up_version);
}

// (`delta`: "" or the delta for this build, as JSON: Updates.fetch tries it before the whole package)
void mb_host_update_fetch(moonbit_string_t url, moonbit_string_t sha256, double size, moonbit_string_t name, int32_t now,
                          moonbit_string_t delta) {
  JNIEnv *env = env_();
  jstring u = jstr(env, url), h = jstr(env, sha256), n = jstr(env, name), d = jstr(env, delta);
  (*env)->CallStaticVoidMethod(env, updates_cls, m_up_fetch, u, h, size, n, (jboolean)(now != 0), d);
  (*env)->DeleteLocalRef(env, d);
  (*env)->DeleteLocalRef(env, u);
  (*env)->DeleteLocalRef(env, h);
  (*env)->DeleteLocalRef(env, n);
}

void mb_host_update_apply(moonbit_string_t said) {
  JNIEnv *env = env_();
  jstring s = jstr(env, said);
  (*env)->CallStaticVoidMethod(env, updates_cls, m_up_apply, s);
  (*env)->DeleteLocalRef(env, s);
}

// A package handed to the system's installer (Updates.installPackage, @hostapi.install_package); what comes of it is
// posted on the system channel (system.pion `install`).
void mb_host_install_package(moonbit_string_t name, moonbit_bytes_t data) {
  JNIEnv *env = env_();
  jstring n = jstr(env, name);
  jbyteArray b = jbytes(env, data);
  (*env)->CallStaticVoidMethod(env, updates_cls, m_up_package, n, b);
  (*env)->DeleteLocalRef(env, n);
  (*env)->DeleteLocalRef(env, b);
}

moonbit_string_t mb_host_update_state(void) {
  JNIEnv *env = env_();
  jstring j = (jstring)(*env)->CallStaticObjectMethod(env, updates_cls, m_up_state);
  moonbit_string_t out = j ? mstr(env, j) : moonbit_make_string_raw(0);
  if (j) (*env)->DeleteLocalRef(env, j);
  return out;
}

void mb_host_update_mark_ready(void) {}

void mb_host_wake_after(double ms) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, host_cls, m_wake_after, ms);
}

// A frame for what moves on by the clock that needs only `hz` frames a second (@hostapi.frames_paced, said in the
// frame): MBView's to wake for and to say of the display (Host.framesPaced); the next vsync's, as any frame asked for,
// where it paces none (the display's rate no more than it), in a run to a declared moment (its frames are its clock's:
// MBView's shotFrame) and where the frame asks for one besides.
void mb_host_frames_paced(double hz) {
  JNIEnv *env = env_();
  if (own_clock || want_frame || !(*env)->CallStaticBooleanMethod(env, host_cls, m_frames_paced, hz))
    mb_host_request_frame();
}

void mb_host_font_metrics(double size, int32_t weight, int32_t style, double *out) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, text_cls, m_metrics, size, weight, style, small_buf);
  (*env)->GetDoubleArrayRegion(env, small_buf, 0, 6, out);
}

// mb_host_font_metrics without the font Han is drawn in (MBText.fontMetricsBase): its ascent and descent -1.
void mb_host_font_metrics_base(double size, int32_t weight, int32_t style, double *out) {
  if (!m_metrics_base) {
    mb_host_font_metrics(size, weight, style, out);
    return;
  }
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, text_cls, m_metrics_base, size, weight, style, small_buf);
  (*env)->GetDoubleArrayRegion(env, small_buf, 0, 6, out);
}

// The font's cap height in points (MBText.fontCapHeight: an H's outline top over its baseline); -1 where it says none.
double mb_host_font_cap_height(double size, int32_t weight, int32_t style) {
  JNIEnv *env = env_();
  if (!env || !m_cap_height) return -1.0;
  double cap = (*env)->CallStaticDoubleMethod(env, text_cls, m_cap_height, size, weight, style);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    return -1.0;
  }
  return cap;
}

int32_t mb_host_shape_num_table_ok(double size, int32_t weight, int32_t style, const char *chars, int32_t len) {
  (void)size;
  (void)weight;
  (void)style;
  (void)chars;
  (void)len;
  return 0;
}

// (read by threads shaping off the app's, mb_host_shape_detached: the generation they were asked in is this plus MBText's)
static _Atomic int atlas_lost_bumps;

// Each thread's own buffer for text shaped off the app's thread (mb_host_shape_detached): never the app's shape_buf,
// let go of as the thread ends (or as post_detach lets it go of the VM, whichever is first).
typedef struct {
  jdoubleArray arr;
  jsize len;
} shape_buf_t;
static pthread_key_t shape_buf_key;
static pthread_once_t shape_buf_once = PTHREAD_ONCE_INIT;
static atomic_int shape_buf_made;

static void shape_buf_let_go(JNIEnv *env) {
  if (!atomic_load(&shape_buf_made)) return;
  shape_buf_t *b = pthread_getspecific(shape_buf_key);
  if (!b) return;
  pthread_setspecific(shape_buf_key, NULL);
  if (b->arr && env) (*env)->DeleteGlobalRef(env, b->arr);
  free(b);
}

static void shape_buf_end(void *p) {
  shape_buf_t *b = p;
  if (!b) return;
  JNIEnv *env = NULL;
  if (b->arr && vm) {
    if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) == JNI_OK) {
      (*env)->DeleteGlobalRef(env, b->arr);
    } else {
      JavaVMAttachArgs args = {JNI_VERSION_1_6, "invar shape end", NULL};
      if ((*vm)->AttachCurrentThread(vm, &env, &args) == JNI_OK) {
        (*env)->DeleteGlobalRef(env, b->arr);
        (*vm)->DetachCurrentThread(vm);
      }
    }
  }
  free(b);
}

static void shape_buf_make_key(void) {
  if (pthread_key_create(&shape_buf_key, shape_buf_end) == 0) atomic_store(&shape_buf_made, 1);
}

static jdoubleArray detached_shape_buf(JNIEnv *env, jsize want) {
  pthread_once(&shape_buf_once, shape_buf_make_key);
  if (!atomic_load(&shape_buf_made)) return NULL;
  shape_buf_t *b = pthread_getspecific(shape_buf_key);
  if (!b) {
    b = calloc(1, sizeof *b);
    if (!b) return NULL;
    if (pthread_setspecific(shape_buf_key, b) != 0) {
      free(b);
      return NULL;
    }
  }
  if (!b->arr || b->len < want) {
    if (b->arr) (*env)->DeleteGlobalRef(env, b->arr);
    b->arr = NULL;
    b->len = 0;
    jsize len = want < 1024 ? 1024 : want;
    jdoubleArray local = (*env)->NewDoubleArray(env, len);
    if (!local) return NULL;
    b->arr = (*env)->NewGlobalRef(env, local);
    (*env)->DeleteLocalRef(env, local);
    if (!b->arr) return NULL;
    b->len = len;
  }
  return b->arr;
}

// MBText writes one row per nonempty UTF-16 span. Use at most the caller's space, even
// when a segment is shorter than its paragraph. Long shapes borrow a local array on either thread.
static int32_t shape_android(moonbit_string_t text, double size, int32_t weight, int32_t style,
                             double *out, int32_t out_cap, int32_t expected_gen, int detached) {
  int32_t failure = detached ? -1 : 0;
  int32_t n16 = Moonbit_array_length(text);
  if (n16 == 0) return 0;
  if (!detached) out_cap = Moonbit_array_length(out);
  if (out_cap < 4) return failure;
  JNIEnv *env = detached ? post_env() : env_();
  if (!env) return failure;
  int bumps = detached ? atomic_load(&atlas_lost_bumps) : 0;
  jsize want = 4 * (n16 < out_cap / 4 ? n16 : out_cap / 4);
  int temporary = want > SHAPE_KEPT_DOUBLES;
  jdoubleArray buf = temporary ? (*env)->NewDoubleArray(env, want)
                               : detached ? detached_shape_buf(env, want) : shape_buf;
  jstring s = buf ? jstr(env, text) : NULL;
  jint n = failure;
  if (s) {
    n = detached ? (*env)->CallStaticIntMethod(env, text_cls, m_shape_detached, s, size, weight, style, buf,
                                               expected_gen - bumps)
                 : (*env)->CallStaticIntMethod(env, text_cls, m_shape, s, size, weight, style, buf);
    (*env)->DeleteLocalRef(env, s);
    if ((*env)->ExceptionCheck(env) || n < 0 || (detached && atomic_load(&atlas_lost_bumps) != bumps)) n = failure;
    if (n > want / 4) n = want / 4;
    if (n > 0) (*env)->GetDoubleArrayRegion(env, buf, 0, n * 4, out);
  }
  if (temporary && buf) (*env)->DeleteLocalRef(env, buf);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    return failure;
  }
  return n;
}

int32_t mb_host_shape(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out) {
  return shape_android(text, size, weight, style, out, 0, 0, 0);
}

// Whether text can be shaped off the app's thread (@hostapi.shape_detached_able): MBText's shapeDetached.
int32_t mb_host_shape_detached_able(void) { return 1; }

// Reject a stale glyph generation, including any atlas loss during shaping.
int32_t mb_host_shape_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                               int32_t out_cap, int32_t expected_gen) {
  if (!vm || !text_cls || !m_shape_detached || !out || out_cap < 4) return -1;
  return shape_android(text, size, weight, style, out, out_cap, expected_gen, 1);
}

static int32_t glyph_ink_bbox(JNIEnv *env, moonbit_string_t text, double size, int32_t weight, int32_t style,
                              double *out, int32_t cap, int32_t gen, int detached) {
  jmethodID method = detached ? m_bbox_detached : m_bbox;
  if (!env || !text_cls || !method || !out || cap < 7) return -1;
  int bumps = atomic_load(&atlas_lost_bumps);
  int n16 = text ? Moonbit_array_length(text) : 0;
  int rows = n16 < 1 ? 1 : n16;
  jsize len = (rows < cap / 7 ? rows : cap / 7) * 7;
  jstring s = text ? jstr(env, text) : (*env)->NewStringUTF(env, "");
  jdoubleArray buffer = s ? (*env)->NewDoubleArray(env, len) : NULL;
  jint count = -1;
  if (buffer) {
    count = detached ? (*env)->CallStaticIntMethod(env, text_cls, method, s, size, weight, style, buffer, gen - bumps)
                     : (*env)->CallStaticIntMethod(env, text_cls, method, s, size, weight, style, buffer);
    if ((*env)->ExceptionCheck(env) || count > len / 7) count = -1;
    if (count > 0) (*env)->GetDoubleArrayRegion(env, buffer, 0, count * 7, out);
    (*env)->DeleteLocalRef(env, buffer);
  }
  if (s) (*env)->DeleteLocalRef(env, s);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    return -1;
  }
  return !detached || bumps == atomic_load(&atlas_lost_bumps) ? count : -1;
}

int32_t mb_host_glyph_ink_bbox_detached_able(void) { return 1; }

int32_t mb_host_glyph_ink_bbox_detached(moonbit_string_t text, double size, int32_t weight, int32_t style,
                                        double *out, int32_t cap, int32_t gen) {
  return glyph_ink_bbox(post_env(), text, size, weight, style, out, cap, gen, 1);
}

int32_t mb_host_glyph_ink_bbox(moonbit_string_t text, double size, int32_t weight, int32_t style,
                               double *out, int32_t cap) {
  return glyph_ink_bbox(env_(), text, size, weight, style, out, cap, 0, 0);
}

int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t style) {
  JNIEnv *env = env_();
  jstring s = jstr(env, text);
  jint k = (*env)->CallStaticIntMethod(env, text_cls, m_text_key, s, size, weight, style);
  (*env)->DeleteLocalRef(env, s);
  return k;
}

// A face's file (style.pion; MBText.faceAdd): false when Android could not make a typeface of it.
int32_t mb_host_face_add(int32_t face, moonbit_string_t path, int32_t weight) {
  JNIEnv *env = env_();
  jstring s = jstr(env, path);
  jboolean ok = (*env)->CallStaticBooleanMethod(env, text_cls, m_face_add, face, s, weight);
  (*env)->DeleteLocalRef(env, s);
  return ok ? 1 : 0;
}

int32_t mb_host_face_add_bytes(int32_t face, moonbit_bytes_t data, int32_t weight) {
  JNIEnv *env = env_();
  jbyteArray b = jbytes(env, data);
  jboolean ok = (*env)->CallStaticBooleanMethod(env, text_cls, m_face_add_bytes, face, b, weight);
  (*env)->DeleteLocalRef(env, b);
  return ok ? 1 : 0;
}

void mb_host_face_clear(int32_t face) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, text_cls, m_face_clear, face);
}

void mb_host_face_set_ligatures(int32_t face, int32_t on) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, text_cls, m_face_set_ligatures, face, on ? JNI_TRUE : JNI_FALSE);
}

void mb_host_face_set_features(int32_t face, int32_t declared, moonbit_string_t spec) {
  JNIEnv *env = env_();
  jstring s = jstr(env, spec);
  (*env)->CallStaticVoidMethod(env, text_cls, m_face_set_features, face, declared, s);
  (*env)->DeleteLocalRef(env, s);
}

// What face `face` falls back to for a character it has none of (MBText.faceSetFallback): `fallback`, 0 none.
void mb_host_face_set_fallback(int32_t face, int32_t fallback) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, text_cls, m_face_set_fallback, face, fallback);
}

void mb_host_glyph(int32_t key, double *out) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, text_cls, m_glyph, key, small_buf);
  (*env)->GetDoubleArrayRegion(env, small_buf, 0, 7, out);
}

// The glyph drawn last put in the atlas at x, y (uploaded with the frame's others before it is drawn: MBText.flush).
void mb_host_glyph_put(int32_t key, int32_t x, int32_t y) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, text_cls, m_glyph_put, key, x, y);
}

// The picture of the glyph drawn last, as mb_host_glyph_put would put it, copied out as RGBA (a mask's colour its
// cover): what words' halo is blurred from (packages/ui/src/halo.pion; MBText.glyphPicture). 1 when given.
int32_t mb_host_glyph_picture(int32_t key, moonbit_bytes_t out) {
  JNIEnv *env = env_();
  int32_t n = Moonbit_array_length(out);
  if (n <= 0) return 0;
  jbyteArray b = (*env)->NewByteArray(env, n);
  if (!b) return 0;
  jboolean ok = (*env)->CallStaticBooleanMethod(env, text_cls, m_glyph_picture, key, b);
  if (ok) (*env)->GetByteArrayRegion(env, b, 0, n, (jbyte *)out);
  (*env)->DeleteLocalRef(env, b);
  return ok ? 1 : 0;
}

// (below) the pages the words' atlas has for what is put from now on
int32_t mb_host_atlas_pages_now(int32_t colour);

// Cover made by the app (a halo: a byte a pixel, A8) put in the words' atlas, its top left at x, y (y down the pages,
// a page's side each, as a glyph's), uploaded with the frame's glyphs in order (MBText.atlasPut). 1 when put; 0,
// nothing put, where it is outside the pages the atlas has or its bytes are short.
int32_t mb_host_atlas_put(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t px) {
  int side = gl_atlas_side_for(0);
  // (each bound taken apart before any sum, so a place or size near INT_MAX is refused, never wrapped round)
  if (side <= 0 || w <= 0 || h <= 0 || w > side || h > side || x < 0 || y < 0) return 0;
  int page = y / side, ly = y - page * side;
  if (page >= mb_host_atlas_pages_now(0) || x > side - w || ly > side - h) return 0;
  if ((size_t)Moonbit_array_length(px) < (size_t)w * h) return 0;
  JNIEnv *env = env_();
  jbyteArray b = (*env)->NewByteArray(env, w * h);
  if (!b) return 0;
  (*env)->SetByteArrayRegion(env, b, 0, w * h, (const jbyte *)px);
  (*env)->CallStaticVoidMethod(env, text_cls, m_atlas_put, x, y, w, h, b);
  (*env)->DeleteLocalRef(env, b);
  return 1;
}

// The side of the words' atlas, or of colour glyphs' (active GL_TEXTURE_2D_ARRAY side chosen by gl_setup).
int32_t mb_host_atlas_size(int32_t colour) { return gl_atlas_side_for(colour); }

// The glyphs shaped and not drawn yet (text.pion glyphs_ahead): MBText draws them on a thread of its own, for glyph to
// find drawn.
void mb_host_glyphs_ahead(int32_t *keys, int32_t n) {
  JNIEnv *env = env_();
  if (n > 4096) n = 4096;
  if (n <= 0) return;
  (*env)->SetIntArrayRegion(env, ahead_buf, 0, n, (const jint *)keys);
  (*env)->CallStaticVoidMethod(env, text_cls, m_ahead, ahead_buf, n);
}

static void atlas_told_sync(void);

int32_t mb_host_atlas_generation(void) {
  JNIEnv *env = env_();
  atlas_told_sync();
  return (*env)->CallStaticIntMethod(env, text_cls, m_generation) + atlas_lost_bumps;
}

// The platform's own text drawing beside Invar's (textref_native.pion, src/textdiff): MBText's StaticLayout into a
// bitmap, and the window's picture read back after the next frame.
void mb_host_ref_begin(double w, double h, double scale, int32_t bg) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, text_cls, m_ref_begin, w, h, scale, bg);
}

void mb_host_ref_text(moonbit_string_t text, double size, int32_t weight, int32_t style, double x, double base,
                      int32_t color, double *out) {
  JNIEnv *env = env_();
  jstring s = jstr(env, text);
  (*env)->CallStaticVoidMethod(env, text_cls, m_ref_text, s, size, weight, style, x, base, color, small_buf);
  (*env)->DeleteLocalRef(env, s);
  (*env)->GetDoubleArrayRegion(env, small_buf, 0, 5, out);
}

int32_t mb_host_ref_end(moonbit_string_t name) {
  JNIEnv *env = env_();
  jstring s = jstr(env, name);
  jboolean ok = (*env)->CallStaticBooleanMethod(env, text_cls, m_ref_end, s);
  (*env)->DeleteLocalRef(env, s);
  return ok;
}

int32_t mb_host_ref_frame(moonbit_string_t name) {
  JNIEnv *env = env_();
  jstring s = jstr(env, name);
  jboolean ok = (*env)->CallStaticBooleanMethod(env, text_cls, m_ref_frame, s);
  (*env)->DeleteLocalRef(env, s);
  return ok;
}

void mb_host_set_ime(int32_t active, double x, double y, double w, double h, moonbit_string_t text,
                     int32_t a, int32_t b) {
  JNIEnv *env = env_();
  jstring s = jstr(env, text);
  (*env)->CallStaticVoidMethod(env, host_cls, m_set_ime, (jboolean)(active != 0), x, y, w, h, s,
                               a, b);
  (*env)->DeleteLocalRef(env, s);
}

// The system's floating text menu over a field's words, or put away (Host.textMenu: ActionMode.TYPE_FLOATING).
// no menu bar of the app's here
void mb_host_edit_can(int32_t can) { (void)can; }
void mb_host_selected_text(moonbit_string_t text) { (void)text; }

void mb_host_text_menu(int32_t shown, double x, double y, double w, double h, int32_t can) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, host_cls, m_text_menu, shown ? JNI_TRUE : JNI_FALSE, x, y, w, h, can);
}

// The words of the app's own items of that menu, a line each (Host.textMenuOwn), offered where its `can` says 64.
void mb_host_text_menu_own(moonbit_string_t words) {
  JNIEnv *env = env_();
  jstring j = jstr(env, words);
  (*env)->CallStaticVoidMethod(env, host_cls, m_text_menu_own, j);
  (*env)->DeleteLocalRef(env, j);
}

int32_t mb_host_clipboard_files_supported(void) { return 0; }
int64_t mb_host_clipboard_gen(void) { return -1; }

// A picture on the clipboard (@hostapi.clipboard_set_image / clipboard_set_image_then): none here (Android's clipboard
// takes a picture only as a content URI another app can read), so never said to be put there: 0.
int32_t mb_host_clipboard_image_result(moonbit_bytes_t data) {
  (void)data;
  return 0;
}

void mb_host_clipboard_image(moonbit_bytes_t data) { (void)mb_host_clipboard_image_result(data); }

// Words on the clipboard, and whether the clipboard service took them (Host.clipboardSetResult,
// @hostapi.clipboard_set_then): 0 with no activity or service, or where it refused them.
int32_t mb_host_clipboard_set_result(moonbit_string_t s) {
  JNIEnv *env = env_();
  if (!env || !m_clipboard_result) return 0;
  jstring j = jstr(env, s);
  // (no string made, an OutOfMemoryError pending: nothing called with it)
  if (!j || (*env)->ExceptionCheck(env)) {
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (j) (*env)->DeleteLocalRef(env, j);
    return 0;
  }
  jboolean put = (*env)->CallStaticBooleanMethod(env, host_cls, m_clipboard_result, j);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    put = JNI_FALSE;
  }
  (*env)->DeleteLocalRef(env, j);
  return put ? 1 : 0;
}

// Words on the clipboard (@hostapi.clipboard_set): as clipboard_set_result, on the same thread, so a write after it
// with an answer asked is never overwritten by this one landing later.
void mb_host_clipboard_set(moonbit_string_t s) { (void)mb_host_clipboard_set_result(s); }

// Words on the clipboard with their HTML (Host.clipboardSetHtmlResult, @hostapi.clipboard_set_html /
// clipboard_set_html_then): one clip with the plain text and text/html (ClipData.newHtmlText); 1 taken, 0 not (both
// empty, no activity or service, or refused). With an app's Host from before it, the plain text alone (0 for HTML only).
int32_t mb_host_clipboard_set_html_result(moonbit_string_t text, moonbit_string_t html) {
  int32_t text_len = Moonbit_array_length(text), html_len = Moonbit_array_length(html);
  if (text_len == 0 && html_len == 0) return 0;
  JNIEnv *env = env_();
  if (!env) return 0;
  if (!m_clipboard_html_result) return text_len > 0 ? mb_host_clipboard_set_result(text) : 0;
  jstring jt = jstr(env, text);
  jstring jh = jt && !(*env)->ExceptionCheck(env) ? jstr(env, html) : NULL;
  // (a string not made, an OutOfMemoryError pending: nothing called with them)
  if (!jt || !jh || (*env)->ExceptionCheck(env)) {
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (jt) (*env)->DeleteLocalRef(env, jt);
    if (jh) (*env)->DeleteLocalRef(env, jh);
    return 0;
  }
  jboolean put = (*env)->CallStaticBooleanMethod(env, host_cls, m_clipboard_html_result, jt, jh);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    put = JNI_FALSE;
  }
  (*env)->DeleteLocalRef(env, jt);
  (*env)->DeleteLocalRef(env, jh);
  return put ? 1 : 0;
}

void mb_host_clipboard_set_html(moonbit_string_t text, moonbit_string_t html) {
  (void)mb_host_clipboard_set_html_result(text, html);
}

// A secret on the clipboard, and whether the clipboard service took it (Host.clipboardSecretResult,
// @hostapi.clipboard_set_secret_then): marked sensitive; taken off as the app asks. 0 with no activity or service, or
// where it refused it.
int32_t mb_host_clipboard_secret_result(moonbit_string_t s, double clear_ms) {
  JNIEnv *env = env_();
  if (!env || !m_clipboard_secret_result) return 0;
  jstring j = jstr(env, s);
  if (!j || (*env)->ExceptionCheck(env)) {
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    if (j) (*env)->DeleteLocalRef(env, j);
    return 0;
  }
  jboolean put = (*env)->CallStaticBooleanMethod(env, host_cls, m_clipboard_secret_result, j, clear_ms);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    put = JNI_FALSE;
  }
  (*env)->DeleteLocalRef(env, j);
  return put ? 1 : 0;
}

// A secret on the clipboard (Host.clipboardSecretResult): on the same thread as clipboard_secret_result so ordering
// against later copies is preserved.
void mb_host_clipboard_secret(moonbit_string_t s, double clear_ms) {
  (void)mb_host_clipboard_secret_result(s, clear_ms);
}

// The last secret copied taken off unless something else was copied since (Host.clipboardSecretOff).
void mb_host_clipboard_secret_off(void) {
  JNIEnv *env = env_();
  if (!env || !m_clipboard_secret_off) return;
  (*env)->CallStaticVoidMethod(env, host_cls, m_clipboard_secret_off);
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

// The last lines the program said that a crash's report says again (wasm_shell.c report_depth): its PERF lines and its
// HANG lines (packages/ui/src/journal.pion), each kept as it is said, the oldest let go
#define MB_RECENT 12
static char mb_recent[MB_RECENT][240];
static int mb_recent_at, mb_recent_n;
static pthread_mutex_t mb_recent_mu = PTHREAD_MUTEX_INITIALIZER;

void mb_host_recent(void (*each)(const char *line)) {
  char snap[MB_RECENT][240];
  int count = 0;
  pthread_mutex_lock(&mb_recent_mu);
  count = mb_recent_n;
  for (int k = 0; k < count; k++) {
    memcpy(snap[k], mb_recent[(mb_recent_at - mb_recent_n + k + MB_RECENT) % MB_RECENT], sizeof snap[k]);
  }
  pthread_mutex_unlock(&mb_recent_mu);
  for (int k = 0; k < count; k++) each(snap[k]);
  // (and what the app's thread waits on the GL thread for as this is asked: read without a lock)
  char now[200];
  if (mb_glsync_wait_line(&gl_sync_wait, android_monotonic_ns(), now, sizeof now)) each(now);
}

static void recent_keep(moonbit_string_t s) {
  int32_t n = Moonbit_array_length(s);
  if (n < 4) return;
  int perf = 0;
  for (int32_t k = 0; k + 3 < n && k < 16; k++)
    if ((s[k] == 'P' && s[k + 1] == 'E' && s[k + 2] == 'R' && s[k + 3] == 'F') ||
        (s[k] == 'H' && s[k + 1] == 'A' && s[k + 2] == 'N' && s[k + 3] == 'G'))
      perf = 1;
  if (!perf) return;
  pthread_mutex_lock(&mb_recent_mu);
  char *out = mb_recent[mb_recent_at];
  int32_t m = n < (int32_t)sizeof mb_recent[0] - 1 ? n : (int32_t)sizeof mb_recent[0] - 1;
  for (int32_t k = 0; k < m; k++) out[k] = s[k] < 128 ? (char)s[k] : '?';
  out[m] = 0;
  mb_recent_at = (mb_recent_at + 1) % MB_RECENT;
  if (mb_recent_n < MB_RECENT) mb_recent_n++;
  pthread_mutex_unlock(&mb_recent_mu);
}

void mb_host_log(moonbit_string_t s) {
  recent_keep(s);
  if (!vm || !host_cls || !m_log) return;
  JNIEnv *env = post_env();
  if (!env) return;
  jstring j = jstr(env, s);
  if (j) {
    (*env)->CallStaticVoidMethod(env, host_cls, m_log, j);
    (*env)->DeleteLocalRef(env, j);
  }
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

// Whether the run is on its own clock (host_native.pion's own_clock): a run to a declared moment's (Native.ownClock).
int32_t mb_host_own_clock(void) { return own_clock; }

int32_t mb_host_reduce_motion(void) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, host_cls, m_reduce_motion);
}

// What the host did for the app is done (host_native.pion's set_outside): kind 1 an image or a PDF's page decoded and
// uploaded (Native.imageDone, below), 2 a native view ready (NativeViews.NView.tell: a page loaded and drawn, a
// video's first frame shown, a sound that can play) or failed (state -1), or (a view, state 0: NView.askApp) waiting on
// the app now, a player's read or a site's request: the host's work for it stops until the app answers. Told on the
// app's thread between frames (MBView.onApp; with MBView.ONE the GL thread's, a queued event GLSurfaceView runs before
// the next onDrawFrame); ready or failed once per item, a ready one told again as a new context has it uploaded anew. Also
// (Native.tell) what the pickers gave, the gallery read, marks drawn, a video's frame grabbed, an update's progress: the
// kinds named as packages/ui/src/hostcall.pion's outside_* and Native.java's OUTSIDE_*.
int32_t mb_host_set_outside(void (*f)(int32_t, int32_t, int32_t)) {
  outside_cb = f;
  return 1;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_outside(JNIEnv *env, jclass c, jint kind, jint id, jint state) {
  if (outside_cb) outside_cb(kind, id, state);
}

// Something posted since (mb_post_wake, Host.posted: on the app's thread, between frames): the app told (MB_OUTSIDE_POSTED),
// or, before it has said where it is told, a frame asked for.
JNIEXPORT void JNICALL Java_dev_invar_Native_posted(JNIEnv *env, jclass c) {
  // (cleared before what was posted is taken: a post after the take asks again)
  atomic_store_explicit(&post_woken, 0, memory_order_release);
  if (outside_cb) outside_cb(MB_OUTSIDE_POSTED, 0, 0);
  else mb_host_request_frame();
}

// How many of the app's asks are not answered yet, and what they are, as the frame just built left it
// (host_native.pion's frame_awaiting): a run to a declared moment keeps its clock still while any is (MBView's
// shotFrame, Native.awaiting).
static int awaiting_n;
// (in a run to a declared moment, what it awaits said on the log as it changes: a picture whose clock stands still is
// told by what it stands for, not left to a timeout)
static char awaiting_said[512];
void mb_host_frame_awaiting(int32_t awaiting, moonbit_string_t what) {
  awaiting_n = awaiting;
  if (!own_clock) return;
  char now[512];
  int n = Moonbit_array_length(what), m = 0;
  for (int i = 0; i < n && m < (int)sizeof now - 1; i++) now[m++] = what[i] < 128 ? (char)what[i] : '?';
  now[m] = 0;
  if (strcmp(now, awaiting_said) == 0) return;
  memcpy(awaiting_said, now, (size_t)m + 1);
  LOG("shot: awaiting %d: %s", awaiting, now);
}
JNIEXPORT jint JNICALL Java_dev_invar_Native_awaiting(JNIEnv *env, jclass c) { return awaiting_n; }

int32_t mb_host_bench_mode(void) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, host_cls, m_bench);
}

void mb_host_exit(int32_t code) {
#ifdef MB_PROGS_AHEAD
  ahead_exit_with(code);
#endif
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, host_cls, m_exit, code);
}

void mb_host_set_back(mb_back_fn f) { back_cb = f; }

void mb_host_back_enabled(int32_t on) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, host_cls, m_back_enabled, (jboolean)(on != 0));
}

void mb_host_back_enabled_for(int32_t wid, int32_t on) {
  if (wid == 0) mb_host_back_enabled(on);
}

// A scripted run's input (packages/ui/src/drive.pion), as the system sends it (Host.drive: the view's InputConnection, a
// KEYCODE_PASTE); 0 for what it has no path for (the window's picture: adb's screencap takes it).
int32_t mb_host_drive(int32_t kind, moonbit_string_t text) {
  // the directory the run's runner says what it has done in, watched (done_watch.h)
  if (kind == 9) return mb_done_watch(text);
  JNIEnv *env = env_();
  jstring s = jstr(env, text);
  jint r = (*env)->CallStaticIntMethod(env, host_cls, m_drive, (jint)kind, s);
  (*env)->DeleteLocalRef(env, s);
  return r;
}

// Input to the screen measured (Latency.java), and what the screen did with each frame (PresentTracker.java): the frame
// the next swap presents, and what the system says of it (android_frame_times.h). EGL is GLSurfaceView's, in the
// process already: its calls looked up there, nothing linked for them. A frame with no id says why: -2 no EGL, -3 no
// such extension, -4 the surface keeps no timestamps, -5 the system gave no id.
static MBFrameTimes frame_times = {.n = -1};

JNIEXPORT jlong JNICALL Java_dev_invar_Native_latencyFrame(JNIEnv *env, jclass c) {
  MBFrameTimes *f = &frame_times;
  if (!f->next_id) {
    void *egl = dlopen("libEGL.so", RTLD_NOW);
    if (!egl) return -2;
    void *(*proc)(const char *) = (void *(*)(const char *))dlsym(egl, "eglGetProcAddress");
    f->display = (void *(*)(void))dlsym(egl, "eglGetCurrentDisplay");
    f->surface = (void *(*)(int))dlsym(egl, "eglGetCurrentSurface");
    f->attrib = (unsigned (*)(void *, void *, int, int))dlsym(egl, "eglSurfaceAttrib");
    f->query = (unsigned (*)(void *, void *, int, int *))dlsym(egl, "eglQuerySurface");
    if (!proc || !f->display || !f->surface || !f->attrib || !f->query) return -2;
    f->times = (unsigned (*)(void *, void *, unsigned long long, int, const int *, long long *))proc(
        "eglGetFrameTimestampsANDROID");
    f->supported = (unsigned (*)(void *, void *, int))proc("eglGetFrameTimestampSupportedANDROID");
    f->next_id = (unsigned (*)(void *, void *, unsigned long long *))proc("eglGetNextFrameIdANDROID");
    if (!f->times || !f->supported || !f->next_id) {
      f->next_id = NULL;
      return -3;
    }
  }
  return mb_frame_times_next(f);
}

JNIEXPORT jint JNICALL Java_dev_invar_Native_latencyTimes(JNIEnv *env, jclass c, jlong id, jlongArray out) {
  long long v[MB_FRAME_TIMES];
  if (!mb_frame_times_read(&frame_times, (unsigned long long)id, v)) return 0;
  (*env)->SetLongArrayRegion(env, out, 0, MB_FRAME_TIMES, (const jlong *)v);
  return 1;
}

#if __ANDROID_API__ >= 26
static void prop_value(void *out, const char *name, const char *value, uint32_t serial) {
  (void)name;
  (void)serial;
  snprintf((char *)out, PROP_VALUE_MAX, "%s", value);
}
#endif

// Property `name` into `out`: its length, or -1 where it is not set (__system_property_get says "" for both; the
// property's record, __system_property_find, tells one set empty from one never set).
static int prop_read(const char *name, char *out) {
  const prop_info *pi = __system_property_find(name);
  out[0] = 0;
  if (!pi) return -1;
#if __ANDROID_API__ >= 26
  __system_property_read_callback(pi, prop_value, out);
  return (int)strlen(out);
#else
  return __system_property_read(pi, NULL, out);
#endif
}

// Debug property `name` (debug.invar.<name>: invar_env.h's invar_prop_said) into `out`: whether it is set (set empty
// included).
static int switch_prop(const char *name, char out[PROP_VALUE_MAX]) { return invar_prop_said(name, out, prop_read); }

// MainActivity sets the intent's `env` extras as the process's environment before the app starts. A release build
// takes no intent's on a phone (MainActivity.testHooks): the frame probe's switches (INVAR_PROBE, INVAR_PROBE_DAMAGE:
// app.pion's slow_probe, on the log) are read from a debug property besides, `debug.invar.probe` and the like, which only
// adb sets (`adb shell setprop debug.invar.probe 1`, the app started anew): how fast a phone draws, asked of that phone.
moonbit_string_t mb_host_env(moonbit_string_t name) {
  int n = Moonbit_array_length(name);
  char k[256];
  if (n >= (int)sizeof k) n = sizeof k - 1;
  for (int i = 0; i < n; i++) k[i] = name[i] < 128 ? (char)name[i] : '?';
  k[n] = 0;
  const unsigned char *v = (const unsigned char *)invar_getenv(k);
  char prop[PROP_VALUE_MAX];
  if (!v && strncmp(k, "INVAR_PROBE", 11) == 0) {
    char pn[64] = INVAR_PROP_PREFIX;
    size_t at = strlen(pn);
    for (const char *c = k + INVAR_ENV_PREFIX_LEN; *c && at + 1 < sizeof pn; c++)
      pn[at++] = (*c >= 'A' && *c <= 'Z') ? (char)(*c - 'A' + 'a') : *c;
    pn[at] = 0;
    if (switch_prop(pn, prop)) v = (const unsigned char *)prop;
  }
  if (!v) return moonbit_make_string_raw(0);
  // UTF-8 to UTF-16
  size_t len = strlen((const char *)v);
  uint16_t *tmp = malloc((len + 1) * 2 * sizeof(uint16_t));
  int m = 0;
  for (size_t i = 0; i < len;) {
    uint32_t cp = v[i];
    int extra = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
    if (extra) cp &= (0x3F >> extra);
    i++;
    for (int j = 0; j < extra && i < len; j++, i++) cp = (cp << 6) | (v[i] & 0x3F);
    if (cp >= 0x10000) {
      cp -= 0x10000;
      tmp[m++] = (uint16_t)(0xD800 + (cp >> 10));
      tmp[m++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
    } else {
      tmp[m++] = (uint16_t)cp;
    }
  }
  moonbit_string_t out = moonbit_make_string_raw(m);
  memcpy(out, tmp, (size_t)m * 2);
  free(tmp);
  return out;
}

// Android has no setting asking for less transparency (INVAR_GLASS=solid stands in for it); the GPU's time is not
// measured here.
int32_t mb_host_reduce_transparency(void) { return 0; }
// The system's colour contrast at medium or high (Host.increaseContrast, from Android 14 on; high contrast text is the
// system's own, not told apps).
int32_t mb_host_increase_contrast(void) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, host_cls, m_increase_contrast);
}

// The performance record (@hostapi.perf_state): none kept here (iOS keeps one, ios_app.m).
int32_t mb_host_perf_state(void) { return -1; }
void mb_host_set_perf(int32_t on) { (void)on; }
void mb_host_perf_line(moonbit_string_t line) { (void)line; }
moonbit_string_t mb_host_perf_where(void) { return moonbit_make_string_raw(0); }
int32_t mb_host_perf_open(int32_t go) { (void)go; return 0; }
// A file shown in its folder (@hostapi.reveal_file): no file manager the app can point into here.
int32_t mb_host_reveal_file(moonbit_string_t s, int32_t go) { (void)s; (void)go; return 0; }
double mb_host_perf_size(void) { return 0; }
moonbit_bytes_t mb_host_perf_read(void) { return moonbit_make_bytes(0, 0); }

// The GL thread's work duration for the frame it drew last (in µs, -1 before any): for non-paced frames, full
// draw + eglSwapBuffers wall time (preserving real GPU backpressure); for paced frames, GL thread CPU time (or
// draw-end wall fallback) so intentional 20 Hz pacing sleep does not falsely trigger over_24ms/gpu_only hangs.
// `gl_drawn_mu` serializes multi-view GL writers and `mb_host_gpu_timing` snapshots (flags: bit 0 = paced,
// bit 1 = swap_measured), while `gl_drawn_us` stays atomic for lock-free hot-path reads in `mb_host_gpu_ms()`.
// `gl_dropped` counts frames handed over that were replaced before being drawn (FrameMail.takeDropped).
static pthread_mutex_t gl_drawn_mu = PTHREAD_MUTEX_INITIALIZER;
static int64_t gl_drawn_us = -1;
static int64_t gl_drawn_raw_wall_us = -1;
static int32_t gl_drawn_flags = 0;
static int32_t gl_dropped;

JNIEXPORT void JNICALL Java_dev_invar_MBView_glDrawn(
    JNIEnv *env, jclass c, jdouble ms, jdouble raw_wall_ms, jboolean paced, jboolean swap_measured, jint dropped) {
  (void)env, (void)c;
  int64_t work_us = (int64_t)(ms * 1000.0);
  int64_t raw_us = (int64_t)(raw_wall_ms * 1000.0);
  int32_t flags = (paced ? 1 : 0) | (swap_measured ? 2 : 0);
  pthread_mutex_lock(&gl_drawn_mu);
  if (dropped > 0) __atomic_add_fetch(&gl_dropped, (int32_t)dropped, __ATOMIC_RELAXED);
  gl_drawn_raw_wall_us = raw_us;
  gl_drawn_flags = flags;
  __atomic_store_n(&gl_drawn_us, work_us, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&gl_drawn_mu);
}

double mb_host_gpu_ms(void) {
  int64_t us = __atomic_load_n(&gl_drawn_us, __ATOMIC_ACQUIRE);
  return us < 0 ? -1 : (double)us / 1000.0;
}

// Coherent snapshot of the last drawn GL frame's (work_ms, raw_wall_ms, flags); returns 1 if valid, 0 before first frame.
int32_t mb_host_gpu_timing(double *work_ms, double *raw_wall_ms, int32_t *flags) {
  pthread_mutex_lock(&gl_drawn_mu);
  int64_t work_us = __atomic_load_n(&gl_drawn_us, __ATOMIC_RELAXED);
  int64_t raw_us = gl_drawn_raw_wall_us;
  int32_t f = gl_drawn_flags;
  pthread_mutex_unlock(&gl_drawn_mu);
  if (work_ms) *work_ms = work_us < 0 ? -1.0 : (double)work_us / 1000.0;
  if (raw_wall_ms) *raw_wall_ms = raw_us < 0 ? -1.0 : (double)raw_us / 1000.0;
  if (flags) *flags = f;
  return work_us >= 0 ? 1 : 0;
}

int32_t mb_host_frames_dropped(void) { return __atomic_load_n(&gl_dropped, __ATOMIC_RELAXED); }

// What the screen did with the frames the GL thread swapped (MBView's PresentTracker, EGL_ANDROID_get_frame_timestamps),
// as it settles: each delta MBView.glPresentDelta says added here under gl_drawn_mu (counts summed, worsts the most, the
// top rate the last said), taken whole and put back to none by the app's thread (@hostapi.present_sample), so a frame
// settled is counted once however the two threads' turns fall. The frames shown late (jank) also kept from the run's
// start for the frames' classes' `late` (present_late_total; -1 till a delta settles a frame's showing: a device that
// says none, or only GPU times, stays unknown).
// (the twelve, then the true GPU time summed, of the frames timed by stage summed, and how many: slots 50..52)
// The last four counters go to slots 93..96. Keep thermal, display-mode and surface-rate diag under the same lock.
// Then active frames by measured period (82..96 Hz, 65..82 Hz: summed), its fewest ms (the least said above 0) and most
// ms (the most), and those off the display's mode (summed): fields 19..23, slots 103..107. Then the active jank by cause
// (PresentTracker's nine, summed: always field 4 in all): fields 24..32, slots 108..116.
enum { PRESENT_FIELDS = 33 };
static int thermal_diag_flags = -1;
static double thermal_diag_peak = -1.0;
static double rate_diag_display_hz = -1.0;
static int32_t rate_diag_display_changes = 0;
static int32_t rate_diag_display_known = 0;
static double rate_diag_surface_hz = -1.0;
static int32_t rate_diag_surface_calls = 0;
static int32_t rate_diag_surface_known = 0;

JNIEXPORT void JNICALL Java_dev_invar_Native_thermalDiag(JNIEnv *env, jclass c, jint flags, jfloat peak) {
  (void)env; (void)c;
  pthread_mutex_lock(&gl_drawn_mu);
  thermal_diag_flags = flags;
  thermal_diag_peak = peak;
  pthread_mutex_unlock(&gl_drawn_mu);
}

JNIEXPORT void JNICALL Java_dev_invar_Native_displayModeDiag(JNIEnv *env, jclass c, jfloat hz, jboolean changed) {
  (void)env; (void)c;
  pthread_mutex_lock(&gl_drawn_mu);
  rate_diag_display_hz = (double)hz;
  if (changed) rate_diag_display_changes++;
  rate_diag_display_known = 1;
  pthread_mutex_unlock(&gl_drawn_mu);
}

JNIEXPORT void JNICALL Java_dev_invar_Native_surfaceRateDiag(JNIEnv *env, jclass c, jfloat rate) {
  (void)env; (void)c;
  pthread_mutex_lock(&gl_drawn_mu);
  rate_diag_surface_hz = (double)rate;
  rate_diag_surface_calls++;
  rate_diag_surface_known = 1;
  pthread_mutex_unlock(&gl_drawn_mu);
}

static double present_acc[PRESENT_FIELDS];
static int32_t present_has;
static double present_late_total = -1.0;

// The frames' classes (@hostapi.present_classes, version 1): every frame Android's GL thread never drew was replaced in
// FrameMail's slot by a newer one (gl_dropped), measured; lateness to the screen measured once the display said when
// it showed a frame (present_late_total: the frames MBView's PresentTracker settled as jank); busy, a resource failed
// and the device lost not told here (-1). Read under gl_drawn_mu as mb_host_gpu_sample reads gl_dropped.
int32_t mb_host_present_classes(double *out, int32_t n) {
  if (!out || n < 8) return 0;
  pthread_mutex_lock(&gl_drawn_mu);
  int32_t replaced = __atomic_load_n(&gl_dropped, __ATOMIC_RELAXED);
  double late = present_late_total;
  pthread_mutex_unlock(&gl_drawn_mu);
  out[0] = 1.0;
  out[1] = late >= 0 ? (double)(1 | 16) : 1.0;  // (replaced, and late once said)
  out[2] = 0.0;
  out[3] = (double)replaced;
  out[4] = -1.0;
  out[5] = -1.0;
  out[6] = -1.0;
  out[7] = late;
  return 1;
}

JNIEXPORT void JNICALL Java_dev_invar_MBView_glPresentDelta(JNIEnv *env, jclass c, jdoubleArray delta) {
  (void)c;
  if (!delta || (*env)->GetArrayLength(env, delta) < PRESENT_FIELDS) return;
  double d[PRESENT_FIELDS];
  (*env)->GetDoubleArrayRegion(env, delta, 0, PRESENT_FIELDS, d);
  pthread_mutex_lock(&gl_drawn_mu);
  for (int i = 0; i < 9; i++) present_acc[i] += d[i];
  for (int i = 12; i < 19; i++) present_acc[i] += d[i];
  present_acc[19] += d[19];
  present_acc[20] += d[20];
  present_acc[23] += d[23];
  for (int i = 24; i < PRESENT_FIELDS; i++) present_acc[i] += d[i];
  if (d[21] > 0 && (present_acc[21] <= 0 || d[21] < present_acc[21])) present_acc[21] = d[21];
  if (d[22] > present_acc[22]) present_acc[22] = d[22];
  if (d[9] > present_acc[9]) present_acc[9] = d[9];
  if (d[10] > present_acc[10]) present_acc[10] = d[10];
  if (d[11] > 0) present_acc[11] = d[11];
  present_has = 1;
  // (lateness to the screen known only once a frame's showing was told: GPU times or a rate alone say nothing of it)
  if (d[0] > 0) present_late_total = (present_late_total < 0 ? 0 : present_late_total) + d[1];
  pthread_mutex_unlock(&gl_drawn_mu);
}

// (@hostapi.present_sample) What settled since the last taken into `out` (12: present frames, jank, missed beats,
// active frames, active jank, active at a low rate, true GPU frames, over 8.3 ms, over 16.7 ms, the worst true GPU ms,
// the worst miss ms, the top rate Hz; Apple's stages, 12 to 27, not said: -1 as the app's side left them; then from 28
// the GPU's time by stage, gles_render.h gl_gpu_stages_take's 22, left alone where it times none; then from 50 the true
// GPU time summed, of the frames timed by stage summed and how many, left alone where none settled; then from 53
// surface_part's hits and misses since and its kept frame's reason, sub, age and shown (the span's last miss, else
// its last hit), slots 53..58, then from 59 its misses by reason (gles_render.h's MB_SP_PRECOND..
// MB_SP_UNION_AREA, 10), from 69 its precondition bits, from 86 its area split and at 92 its A/B mask,
// at 117 its misses for a layer written and at 118 its hits showing a layer (left alone where it drew none), put
// back to none: 1, else 0 (nothing settled, timed or drawn since). `out` holds @hostapi.present_sample_slots (119).
// Only a tracker delta fills rate diagnostics (93..107: the measured period's fewest and most ms -1 where no active
// frame was shown) and the active jank's causes (108..116).
int32_t mb_host_present_sample(double *out) {
  if (!out) return 0;
  pthread_mutex_lock(&gl_drawn_mu);
  int32_t had = present_has;
  if (had) {
    memcpy(out, present_acc, 12 * sizeof(double));
    memcpy(out + 50, present_acc + 12, 3 * sizeof(double));
    memcpy(out + 93, present_acc + 15, 4 * sizeof(double));
    out[97] = thermal_diag_flags;
    out[98] = thermal_diag_peak;
    out[99] = rate_diag_display_known ? rate_diag_display_hz : -1.0;
    out[100] = rate_diag_display_known ? (double)rate_diag_display_changes : -1.0;
    out[101] = rate_diag_surface_known ? rate_diag_surface_hz : -1.0;
    out[102] = rate_diag_surface_known ? (double)rate_diag_surface_calls : -1.0;
    out[103] = present_acc[19];
    out[104] = present_acc[20];
    out[105] = present_acc[21] > 0.0 ? present_acc[21] : -1.0;
    out[106] = present_acc[22] > 0.0 ? present_acc[22] : -1.0;
    out[107] = present_acc[23];
    memcpy(out + 108, present_acc + 24, 9 * sizeof(double));
    rate_diag_display_changes = 0;
    rate_diag_surface_calls = 0;
    memset(present_acc, 0, sizeof present_acc);
    present_has = 0;
  }
  pthread_mutex_unlock(&gl_drawn_mu);
  double gs_out[22];
  if (gl_gpu_stages_take(gs_out) && gs_out[0] > 0) {
    memcpy(out + 28, gs_out, sizeof gs_out);
    if (!had) memset(out, 0, 12 * sizeof(double));
    had = 1;
  }
  if (sp_present_take(out)) {
    if (!had) memset(out, 0, 12 * sizeof(double));
    had = 1;
  }
  return had;
}

// Coherent snapshot of (work_ms, dropped, flags) under gl_drawn_mu so the app thread cannot
// observe a stall's dropped-frame burst on one frame and its gpu_ms on the next.
int32_t mb_host_gpu_sample(double *out) {
  pthread_mutex_lock(&gl_drawn_mu);
  int64_t work_us = __atomic_load_n(&gl_drawn_us, __ATOMIC_RELAXED);
  int32_t dropped = __atomic_load_n(&gl_dropped, __ATOMIC_RELAXED);
  int32_t flags = gl_drawn_flags;
  pthread_mutex_unlock(&gl_drawn_mu);
  out[0] = work_us < 0 ? -1.0 : (double)work_us / 1000.0;
  out[1] = (double)dropped;
  out[2] = (double)flags;
  return work_us >= 0 ? 1 : 0;
}

// The CPU's time the whole process has had, every thread's (@hostapi.cpu_ms: INVAR_PROBE's share of a CPU), in ms.
double mb_host_cpu_ms(void) {
  struct rusage u;
  if (getrusage(RUSAGE_SELF, &u) != 0) return -1;
  return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1000.0 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1000.0;
}

// The CPU time of the calling thread (@hostapi.thread_cpu_ms), in ms (-1: unsupported or own_clock).
double mb_host_thread_cpu_ms(void) {
  if (own_clock) return -1.0;
  struct timespec ts;
  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
  return -1.0;
}

// The calling thread's voluntary and involuntary context switches and major page faults so far into out[0..2], and
// (when cap >= 4) minor page faults into out[3] (@hostapi.thread_rusage); 0: unsupported, invalid buffer, or own_clock.
int mb_host_thread_rusage_n(double *out, int32_t cap) {
  if (own_clock || !out || cap < 3) return 0;
  struct rusage u;
  if (getrusage(RUSAGE_THREAD, &u) != 0) return 0;
  out[0] = (double)u.ru_nvcsw;
  out[1] = (double)u.ru_nivcsw;
  out[2] = (double)u.ru_majflt;
  if (cap >= 4) out[3] = (double)u.ru_minflt;
  return 1;
}

// Legacy 3-slot C ABI wrapper (@hostapi.thread_rusage).
int mb_host_thread_rusage(double *out) { return mb_host_thread_rusage_n(out, 3); }

// The second field of /proc/<tid>/schedstat (Documentation/scheduler/sched-stats.rst: "<run_ns> <wait_ns>
// <timeslices>"), the time the thread has waited on a runqueue, into *out_ms; 0 where buf[0..n) is not that.
static int parse_schedstat_wait_ms(const char *buf, size_t n, double *out_ms) {
  size_t i = 0;
  while (i < n && (buf[i] == ' ' || buf[i] == '\t')) i++;
  size_t run_from = i;
  while (i < n && buf[i] >= '0' && buf[i] <= '9') i++;
  if (i == run_from) return 0;
  size_t gap_from = i;
  while (i < n && (buf[i] == ' ' || buf[i] == '\t')) i++;
  if (i == gap_from) return 0;
  size_t wait_from = i;
  uint64_t ns = 0;
  while (i < n && buf[i] >= '0' && buf[i] <= '9') {
    uint64_t d = (uint64_t)(buf[i] - '0');
    if (ns > (UINT64_MAX - d) / 10) return 0;
    ns = ns * 10 + d;
    i++;
  }
  if (i == wait_from) return 0;
  // (a separator must follow: a field cut by the buffer's end is not read short)
  if (i >= n || (buf[i] != ' ' && buf[i] != '\t' && buf[i] != '\n' && buf[i] != '\r')) return 0;
  *out_ms = (double)ns / 1e6;
  return 1;
}

// The calling thread's time waiting on a runqueue so far (@hostapi.thread_run_delay_ms), in ms (-1: unsupported
// or own_clock). A kernel without schedstats or a sandbox refusing the file is not asked again.
double mb_host_thread_run_delay_ms(void) {
  if (own_clock) return -1.0;
  static int schedstat_disabled = 0;
  if (__atomic_load_n(&schedstat_disabled, __ATOMIC_RELAXED)) return -1.0;
  int fd = -1;
  for (int tries = 0; tries < 4; tries++) {
    fd = open("/proc/thread-self/schedstat", O_RDONLY | O_CLOEXEC);
    if (fd >= 0 || errno != EINTR) break;
  }
  if (fd < 0) {
    if (errno == ENOENT || errno == EACCES || errno == EPERM) __atomic_store_n(&schedstat_disabled, 1, __ATOMIC_RELAXED);
    return -1.0;
  }
  // (at most 4 reads, EINTR's counted; procfs gives the whole line at once, so one read where it ends in '\n')
  char buf[128];
  size_t got = 0;
  for (int reads = 0; reads < 4 && got < sizeof(buf) - 1; reads++) {
    ssize_t r = read(fd, buf + got, sizeof(buf) - 1 - got);
    if (r < 0) {
      if (errno == EINTR) continue;
      close(fd);
      return -1.0;
    }
    if (r == 0) break;
    got += (size_t)r;
    if (memchr(buf, '\n', got) != NULL) break;
  }
  close(fd);
  buf[got] = '\0';
  double ms = -1.0;
  return parse_schedstat_wait_ms(buf, got, &ms) ? ms : -1.0;
}

// The display's refresh rate in Hz (@hostapi.display_hz; 0: unknown or own_clock).
double mb_host_display_hz(void) {
  if (own_clock) return 0.0;
  JNIEnv *env = env_();
  if (!env || !m_display_hz) return 0.0;
  return (double)(*env)->CallStaticDoubleMethod(env, host_cls, m_display_hz);
}

// (the system's idle seconds: none an Android app may read, so hostapi::system_idle_seconds is -1, never this app's
// own input passed off as the system's)
double mb_host_system_idle_seconds(void) { return -1.0; }

double mb_host_mem_bytes(void) {
  FILE *f = fopen("/proc/self/statm", "r");
  if (!f) return 0.0;
  long pages = 0, rss = 0;
  if (fscanf(f, "%ld %ld", &pages, &rss) != 2 || rss <= 0) rss = 0;
  fclose(f);
  long ps = sysconf(_SC_PAGESIZE);
  if (ps <= 0) ps = 4096;
  return (double)rss * (double)ps;
}

JNIEXPORT jboolean JNICALL Java_dev_invar_Native_snapshot(JNIEnv *env, jclass c, jstring path) {
  return JNI_FALSE;  // screenshots come from `adb exec-out screencap`
}

// ---- images ----

// An image whose load Java had no room for (its heap full: a NewByteArray or NewString of it NULL, or Images.load
// thrown, an OutOfMemoryError pending): the exception cleared, as the GL thread's next JNI call would abort on it
// (CheckJNI), and the image failed as a decode that gave nothing is (Native.imageDone), its id still freed by
// mb_host_image_free. Told nothing: the app reads it failed as it asks (mb_host_image_info), at once.
static int32_t image_unmade(JNIEnv *env, int id, const char *what) {
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  imgs[id] = (mb_image){-1, 0, 0, 0, 0, 1, 0};
  LOG("image %d: no room in Java's heap for %s", id, what);
  return id;
}

int32_t mb_host_image_load(moonbit_string_t src, int32_t max_px) {
  JNIEnv *env = env_();
  int id = image_new();
  IMAGE_LOG("image_log: ms=%.2f image=%d asked", image_log_ms(), id);
  jstring s = jstr(env, src);
  if (!s) return image_unmade(env, id, "its source");
  (*env)->CallStaticVoidMethod(env, images_cls, m_img_load, id, s, NULL, max_px);
  (*env)->DeleteLocalRef(env, s);
  if ((*env)->ExceptionCheck(env)) return image_unmade(env, id, "its load");
  return id;
}

// A small MBRAWPRE image needing no downscale (raw_premul.h's mb_raw_premul_sync_ok) is ready as the load returns: its
// texture is made on the GL thread before the frame that asked for it is drawn (Images.loadNow, MBView.toRender), so an
// icon shows with the words beside it, not a few a frame as pictures decoded are (ImageUploadQueue). Bytes with the
// magic that do not parse fail here too. Neither is told: the app reads the state as it asks (mb_host_image_info), at
// once. 0: not one made here (too big, to downscale), left to the pool. As linux_image.c's load_raw_premul_now.
static int image_ready_now(int id, const uint8_t *data, size_t len, int max_px) {
  if (!mb_raw_premul_is(data, len)) return 0;
  int w = 0, h = 0, tw = 0, th = 0;
  if (!mb_raw_premul_parse(data, len, &w, &h)) {
    imgs[id] = (mb_image){-1, 0, 0, 0, 0, 1, 0};
    return -1;
  }
  // (2048, the least any GLES3 context takes: the context's own is the GL thread's to know, and a size read now is
  // never shrunk as its texture is made)
  mb_raw_premul_target_size(w, h, max_px, 2048, &tw, &th);
  if (!mb_raw_premul_sync_ok(w, h, tw, th)) return 0;
  imgs[id] = (mb_image){1, w, h, w, h, 1, 0};
  return 1;
}

int32_t mb_host_image_load_raw_bytes(const uint8_t *data, size_t len, int32_t max_px) {
  JNIEnv *env = env_();
  int id = image_new();
  IMAGE_LOG("image_log: ms=%.2f image=%d asked bytes=%zu", image_log_ms(), id, len);
  if (len > (size_t)INT32_MAX) return image_unmade(env, id, "its bytes");
  int now = image_ready_now(id, data, len, max_px);
  if (now < 0) return id;
  jsize n = (jsize)len;
  jbyteArray b = (*env)->NewByteArray(env, n);
  if (!b) return image_unmade(env, id, "its bytes");
  if (n > 0 && data) (*env)->SetByteArrayRegion(env, b, 0, n, (const jbyte *)data);
  if (now) {
    (*env)->CallStaticVoidMethod(env, images_cls, m_img_load_now, id, b, max_px);
    (*env)->DeleteLocalRef(env, b);
    if ((*env)->ExceptionCheck(env)) return image_unmade(env, id, "its load");
    return id;
  }
  jstring s = (*env)->NewStringUTF(env, "(bytes)");
  if (!s) {
    (*env)->DeleteLocalRef(env, b);
    return image_unmade(env, id, "its name");
  }
  (*env)->CallStaticVoidMethod(env, images_cls, m_img_load, id, s, b, max_px);
  (*env)->DeleteLocalRef(env, s);
  (*env)->DeleteLocalRef(env, b);
  if ((*env)->ExceptionCheck(env)) return image_unmade(env, id, "its load");
  return id;
}

int32_t mb_host_image_load_bytes(moonbit_bytes_t data, int32_t max_px) {
  return mb_host_image_load_raw_bytes(data, (size_t)Moonbit_array_length(data), max_px);
}

int32_t mb_host_image_info(int32_t id, double *out) {
  if (id <= 0 || id >= nimgs) return -1;
  mb_image *im = &imgs[id];
  if (im->state == 1) {
    out[0] = im->w; out[1] = im->h; out[2] = im->ow; out[3] = im->oh;
  }
  return im->state;
}

// (its texture let go on the GL thread, after the frames handed over before it: Images.free, MBView.toRender)
void mb_host_image_free(int32_t id) {
  if (id <= 0 || id >= nimgs) return;
  imgs[id] = (mb_image){.state = -1, .freed = 1};
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, images_cls, m_img_free, id);
}

// (GL thread) image `id` freed: its texture let go, and one uploaded after let go as it comes
JNIEXPORT void JNICALL Java_dev_invar_Native_imageGone(JNIEnv *env, jclass c, jint id) {
  if (!img_texs_hold(id)) return;
  if (img_texs[id]) glDeleteTextures(1, &img_texs[id]);
  img_texs[id] = 0;
  img_mips[id] = 0;
  img_w[id] = 0;
  img_h[id] = 0;
  img_gone[id] = 1;
}

static int32_t gl_sync(int kind, int id, const void *in, int32_t count, double r, double g, double b, double scale,
                       int32_t x, int32_t y, int32_t w, int32_t h, void *out);

// A ready image's pixels read back from its texture through a framebuffer of its own (premultiplied RGBA, as
// uploaded), rows from the top (as the bitmap's were uploaded): on the GL thread, the app waiting (gl_sync).
static int32_t image_pixels_gl(int32_t id, int w, int h, moonbit_bytes_t out) {
  GLuint tex = id > 0 && id < img_tex_cap ? img_texs[id] : 0;
  if (!tex) return 0;
  GLint was = 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &was);
  GLuint fb = 0;
  glGenFramebuffers(1, &fb);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
  int ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  if (ok) {
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, out);
  }
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)was);
  glDeleteFramebuffers(1, &fb);
  return ok;
}

int32_t mb_host_image_pixels(int32_t id, moonbit_bytes_t out) {
  if (id <= 0 || id >= nimgs) return 0;
  mb_image *im = &imgs[id];
  if (im->state != 1) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)im->w * im->h * 4) return 0;
  return gl_sync(3, id, NULL, 0, 0, 0, 0, 0, 0, 0, im->w, im->h, out);
}

// (GL thread) image `id` uploaded as texture `tex` (0: it did not decode) with `mips` mipmap levels: kept for the
// frames to draw it, unless it was freed meanwhile. What the app is told (Native.imageTold, on its thread; ImageMips):
// 1 kept (ready, or failed with no texture), 0 freed meanwhile or no image (not told), -1 no room to keep it (`tex`
// let go, told as failed, so it never waits as decoding).
enum { MB_IMAGE_DONE_FAILED = -1, MB_IMAGE_DONE_GONE = 0, MB_IMAGE_DONE_KEPT = 1 };
JNIEXPORT jint JNICALL Java_dev_invar_Native_imageDone(JNIEnv *env, jclass c, jint id, jint tex, jint mips,
                                                        jint w, jint h) {
  GLuint t = (GLuint)tex;
  IMAGE_LOG("image_log: ms=%.2f image=%d uploaded ok=%d", image_log_ms(), id, t != 0);
  if (id <= 0) {
    if (t) glDeleteTextures(1, &t);
    return MB_IMAGE_DONE_GONE;
  }
  if (!img_texs_hold(id)) {
    if (t) glDeleteTextures(1, &t);
    return MB_IMAGE_DONE_FAILED;
  }
  if (img_gone[id]) {  // freed meanwhile
    if (t) glDeleteTextures(1, &t);
    return MB_IMAGE_DONE_GONE;
  }
  if (img_texs[id] && img_texs[id] != t) glDeleteTextures(1, &img_texs[id]);
  img_texs[id] = t;
  img_mips[id] = t ? (mips > 0 ? mips : 1) : 0;
  img_w[id] = (t && w > 0) ? (int)w : 0;
  img_h[id] = (t && h > 0) ? (int)h : 0;
  return MB_IMAGE_DONE_KEPT;
}

// (any thread) image `id` decoded, its upload queued for the GL thread: said alone (INVAR_IMAGE_LOG)
JNIEXPORT void JNICALL Java_dev_invar_Native_imageQueued(JNIEnv *env, jclass c, jint id) {
  IMAGE_LOG("image_log: ms=%.2f image=%d queued", image_log_ms(), id);
}

// (the app's thread) image `id`'s upload done: what it is, and the app told once (not again as it is decoded anew for
// a new context), but for one said ready before its texture was made (image_ready_now) that then failed: always told
JNIEXPORT void JNICALL Java_dev_invar_Native_imageTold(JNIEnv *env, jclass c, jint id, jboolean ok, jint w, jint h,
                                                     jint ow, jint oh) {
  if (id <= 0 || id >= nimgs || imgs[id].freed) return;  // freed meanwhile
  int told = imgs[id].told && !(imgs[id].state == 1 && !ok) && !(imgs[id].state == -1 && ok);
  imgs[id] = (mb_image){ok ? 1 : -1, w, h, ow, oh, 1, 0};
  if (told) return;
  IMAGE_LOG("image_log: ms=%.2f image=%d told ok=%d", image_log_ms(), id, ok ? 1 : 0);
  if (outside_cb) outside_cb(MB_OUTSIDE_IMAGE, id, ok ? 1 : -1);
}

// A sign-in in the browser that comes back here (host_native.pion `browser_login`): dev.invar.BrowserLogin, a loopback
// listener (dev.invar.Loopback) and a Custom Tab, the app brought back in front once the browser has come back.
int32_t mb_host_browser_login_start(moonbit_string_t path, moonbit_string_t done) {
  JNIEnv *env = env_();
  jstring p = jstr(env, path), d = jstr(env, done);
  jint id = (*env)->CallStaticIntMethod(env, login_cls, m_bl_start, p, d);
  (*env)->DeleteLocalRef(env, p);
  (*env)->DeleteLocalRef(env, d);
  return id;
}

int32_t mb_host_browser_login_port(int32_t id) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, login_cls, m_bl_port, id);
}

int32_t mb_host_browser_login_open(int32_t id, moonbit_string_t url) {
  JNIEnv *env = env_();
  jstring u = jstr(env, url);
  jint ok = (*env)->CallStaticIntMethod(env, login_cls, m_bl_open, id, u);
  (*env)->DeleteLocalRef(env, u);
  return ok;
}

moonbit_string_t mb_host_browser_login_back(int32_t id) {
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, login_cls, m_bl_back, id);
  moonbit_string_t out = s ? mstr(env, s) : moonbit_make_string_raw(0);
  if (s) (*env)->DeleteLocalRef(env, s);
  return out;
}

void mb_host_browser_login_end(int32_t id) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, login_cls, m_bl_end, id);
}

// The system's browser session (an app's engine's web_auth, the the app core's core_client.h): dev.invar.WebAuth, a
// Custom Tab the browser comes back from on the app's own scheme, its package's (mb_host_app_scheme), as an intent.
// A previous tab can reply on the UI thread before the next open reaches it.
// Claim only the matching callback, and never enter app code under the lock.
static pthread_mutex_t web_auth_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t web_auth_seq;
static mb_web_auth_done web_auth_done;
static void *web_auth_ctx;

static void web_auth_finish(uint64_t seq, const char *url, const char *error) {
  pthread_mutex_lock(&web_auth_lock);
  if (seq != web_auth_seq || !web_auth_done) {
    pthread_mutex_unlock(&web_auth_lock);
    return;
  }
  mb_web_auth_done done = web_auth_done;
  void *ctx = web_auth_ctx;
  web_auth_done = NULL;
  web_auth_ctx = NULL;
  pthread_mutex_unlock(&web_auth_lock);
  done(url, error, ctx);
}

void mb_host_web_auth(const char *url, const char *scheme, mb_web_auth_done done, void *ctx) {
  (void)scheme;  // the app's own (mb_host_app_scheme), as the core asked for its redirect
  JNIEnv *env = env_();
  moonbit_string_t page = pion_mb_str_from_utf8(url, url ? strlen(url) : 0);
  jstring u = jstr(env, page);
  moonbit_decref(page);
  pthread_mutex_lock(&web_auth_lock);
  mb_web_auth_done old_done = web_auth_done;
  void *old_ctx = web_auth_ctx;
  web_auth_done = done;
  web_auth_ctx = ctx;
  uint64_t seq = ++web_auth_seq;
  pthread_mutex_unlock(&web_auth_lock);
  if (old_done) old_done(NULL, "cancelled", old_ctx);
  jboolean opened = (*env)->CallStaticBooleanMethod(env, web_auth_cls, m_web_auth_open, u, (jlong)seq);
  (*env)->DeleteLocalRef(env, u);
  if (!opened) web_auth_finish(seq, NULL, "unavailable");
}

// The scheme the browser session comes back on: the app's package (UTF-8, kept); "" before the activity is there.
const char *mb_host_app_scheme(void) {
  static char kept[256];
  pthread_mutex_lock(&web_auth_lock);
  int ready = kept[0] != 0;
  pthread_mutex_unlock(&web_auth_lock);
  if (ready) return kept;
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, web_auth_cls, m_web_auth_scheme);
  if (!s) return "";
  const char *u = (*env)->GetStringUTFChars(env, s, NULL);
  pthread_mutex_lock(&web_auth_lock);
  if (!kept[0] && u && *u) snprintf(kept, sizeof kept, "%s", u);
  ready = kept[0] != 0;
  pthread_mutex_unlock(&web_auth_lock);
  if (u) (*env)->ReleaseStringUTFChars(env, s, u);
  (*env)->DeleteLocalRef(env, s);
  return ready ? kept : "";
}

// Consumes a buffered cold-start OAuth callback URL once (malloc'd UTF-8 string, caller frees; NULL when none).
char *mb_host_web_auth_take_pending(void) {
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, web_auth_cls, m_web_auth_take_pending);
  if (!s) return NULL;
  const char *u = (*env)->GetStringUTFChars(env, s, NULL);
  char *out = u ? strdup(u) : NULL;
  if (u) (*env)->ReleaseStringUTFChars(env, s, u);
  (*env)->DeleteLocalRef(env, s);
  return out;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_webAuthBack(JNIEnv *env, jclass c, jlong seq, jstring url, jstring error) {
  jstring s = url ? url : error;
  const char *text = s ? (*env)->GetStringUTFChars(env, s, NULL) : NULL;
  if (url && text) web_auth_finish((uint64_t)seq, text, NULL);
  else web_auth_finish((uint64_t)seq, NULL, text ? text : "failed");
  if (text) (*env)->ReleaseStringUTFChars(env, s, text);
}

// ---------------------------------------------------------------------------
// Files picked (pick.pion): dev.invar.Picks opens the system's pickers and reads what comes back.

int32_t mb_host_pick_start(int32_t kind) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, picks_cls, m_pk_start, kind);
}

int32_t mb_host_pick_state(int32_t id) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, picks_cls, m_pk_state, id);
}

int32_t mb_host_pick_count(int32_t id) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, picks_cls, m_pk_count, id);
}

moonbit_string_t mb_host_pick_name(int32_t id, int32_t i) {
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, picks_cls, m_pk_name, id, i);
  moonbit_string_t out = s ? mstr(env, s) : moonbit_make_string_raw(0);
  if (s) (*env)->DeleteLocalRef(env, s);
  return out;
}

// a file held (Picks.java: too big to read whole): its id, size and address, a tab between; "" for one read whole
moonbit_string_t mb_host_pick_info(int32_t id, int32_t i) {
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, picks_cls, m_pk_info, id, i);
  moonbit_string_t out = s ? mstr(env, s) : moonbit_make_string_raw(0);
  if (s) (*env)->DeleteLocalRef(env, s);
  return out;
}

moonbit_bytes_t mb_host_pick_bytes(int32_t id, int32_t i) {
  JNIEnv *env = env_();
  jbyteArray a = (jbyteArray)(*env)->CallStaticObjectMethod(env, picks_cls, m_pk_bytes, id, i);
  jsize n = a ? (*env)->GetArrayLength(env, a) : 0;
  moonbit_bytes_t out = moonbit_make_bytes(n, 0);
  if (n) (*env)->GetByteArrayRegion(env, a, 0, n, (jbyte *)out);
  if (a) (*env)->DeleteLocalRef(env, a);
  return out;
}

void mb_host_pick_end(int32_t id) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, picks_cls, m_pk_end, id);
}

int mb_host_picked_read(int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len) {
  if (!out || !out_len || file <= 0 || start < 0 || end < start) return -1;
  *out = NULL;
  *out_len = 0;
  if (!vm || !picks_cls || !m_pk_read) return -1;
  JNIEnv *env = post_env();
  if (!env) return -1;
  jbyteArray a = (jbyteArray)(*env)->CallStaticObjectMethod(env, picks_cls, m_pk_read, file, (jlong)start, (jlong)end);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    if (a) (*env)->DeleteLocalRef(env, a);
    return -1;
  }
  if (!a) return -1;
  jsize n = (*env)->GetArrayLength(env, a);
  if (n < 0) {
    (*env)->DeleteLocalRef(env, a);
    return -1;
  }
  if (n == 0) {
    (*env)->DeleteLocalRef(env, a);
    return 0;
  }
  uint8_t *buf = (uint8_t *)malloc((size_t)n);
  if (!buf) {
    (*env)->DeleteLocalRef(env, a);
    return -1;
  }
  (*env)->GetByteArrayRegion(env, a, 0, n, (jbyte *)buf);
  (*env)->DeleteLocalRef(env, a);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    free(buf);
    return -1;
  }
  *out = buf;
  *out_len = (size_t)n;
  return 0;
}

void mb_host_picked_release(int32_t file) {
  if (file <= 0 || !vm || !picks_cls || !m_pk_release) return;
  JNIEnv *env = post_env();
  if (!env) return;
  (*env)->CallStaticVoidMethod(env, picks_cls, m_pk_release, file);
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
}

// ---------------------------------------------------------------------------
// Native views in the canvas (host_native.pion `view_*`): dev.invar.NativeViews keeps them in a layer under the GL
// surface, a video player (Media3's ExoPlayer, its bytes read through the app) or a WebView, each drawing into a
// picture of its own (NativeViews.Picture), which the frame draws where the app paints the view (kind 9, its image
// MB_VIEW_TEX + its id: present). Called on the app's thread; NativeViews moves to the main thread what must run there,
// to the GL thread what is of its context (each picture's texture, said here by NativeViews.texture and part there).

static GLuint *view_texs;  // by id (GL thread)
// the part of its content each one's picture is, by id: its top and its height, of the content's (0 1: all of it)
static float *view_parts;
static int view_cap;

static GLuint view_tex(int id) { return id > 0 && id < view_cap ? view_texs[id] : 0; }

// room for view `id`'s (id > 0)
static void views_hold(int id) {
  if (id < view_cap) return;
  int cap = view_cap ? view_cap : 16;
  while (cap <= id) cap *= 2;
  view_texs = realloc(view_texs, (size_t)cap * sizeof *view_texs);
  memset(view_texs + view_cap, 0, (size_t)(cap - view_cap) * sizeof *view_texs);
  view_parts = realloc(view_parts, (size_t)cap * 2 * sizeof *view_parts);
  for (int i = view_cap; i < cap; i++) {
    view_parts[i * 2] = 0.0f;
    view_parts[i * 2 + 1] = 1.0f;
  }
  view_cap = cap;
}

// The run of instances [start, end) showing view picture `tid` (MB_VIEW_TEX + its id), as drawn (inst_patch_c2): where its
// picture is a part of its content (a tall page's, NativeViews.Page), each one's c2 (the part of the content where it
// shows) made the part of the picture there; the shader draws nothing where that is outside the picture.
static void view_parts_in(int tid, int32_t start, int32_t end) {
  int id = tid - MB_VIEW_TEX;
  if (id <= 0 || id >= view_cap) return;
  float top = view_parts[id * 2], height = view_parts[id * 2 + 1];
  if ((top == 0.0f && height == 1.0f) || height <= 0.0f) return;
  for (int32_t i = start; i < end; i++) {
    const float *c2 = fbuf + (size_t)i * MB_INST + 12;
    float in[4] = {c2[0], (c2[1] - top) / height, c2[2], c2[3] / height};
    inst_patch_c2(i, in);
  }
}

static void views_lost(JNIEnv *env) {
  for (int i = 0; i < view_cap; i++) view_texs[i] = 0;
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_lost);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionDescribe(env);
    (*env)->ExceptionClear(env);
  }
}

JNIEXPORT void JNICALL Java_dev_invar_NativeViews_texture(JNIEnv *env, jclass c, jint id, jint tex) {
  if (id <= 0) return;
  views_hold(id);
  view_texs[id] = (GLuint)tex;
}

JNIEXPORT void JNICALL Java_dev_invar_NativeViews_part(JNIEnv *env, jclass c, jint id, jfloat top, jfloat height) {
  if (id <= 0) return;
  views_hold(id);
  view_parts[id * 2] = top;
  view_parts[id * 2 + 1] = height;
}

#if MB_HAVE_AHB_IMPORT
typedef AHardwareBuffer *(*mb_ahb_from_hardware_buffer_fn)(JNIEnv *env, jobject hardwareBufferObj);
typedef EGLClientBuffer (*mb_egl_get_native_client_buffer_fn)(const AHardwareBuffer *buffer);
typedef EGLImageKHR (*mb_egl_create_image_khr_fn)(EGLDisplay dpy, EGLContext ctx, EGLenum target,
                                                  EGLClientBuffer buffer, const EGLint *attrib_list);
typedef EGLBoolean (*mb_egl_destroy_image_khr_fn)(EGLDisplay dpy, EGLImageKHR image);
typedef void (*mb_gl_egl_image_target_tex_2d_oes_fn)(GLenum target, GLeglImageOES image);

static pthread_mutex_t ahb_egl_mu = PTHREAD_MUTEX_INITIALIZER;
static int ahb_egl_loaded;
static mb_ahb_from_hardware_buffer_fn ahb_from_hb;
static mb_egl_get_native_client_buffer_fn ahb_get_client_buf;
static mb_egl_create_image_khr_fn ahb_create_image;
static mb_egl_destroy_image_khr_fn ahb_destroy_image;
static mb_gl_egl_image_target_tex_2d_oes_fn ahb_target_tex2d;
static EGLDisplay ahb_checked_dpy = EGL_NO_DISPLAY;
static EGLContext ahb_checked_ctx = EGL_NO_CONTEXT;
static int ahb_checked_gen = -1;
static int ahb_dpy_supported;

static int ahb_gl_has_ext(const char *name) {
  if (!name || !name[0]) return 0;
  GLint n = 0;
  glGetIntegerv(GL_NUM_EXTENSIONS, &n);
  if (n > 0) {
    for (GLint i = 0; i < n; i++) {
      const char *ext = (const char *)glGetStringi(GL_EXTENSIONS, (GLuint)i);
      if (ext && strcmp(ext, name) == 0) return 1;
    }
    return 0;
  }
  const char *exts = (const char *)glGetString(GL_EXTENSIONS);
  return mb_egl_has_ext(exts, name);
}

static int ahb_egl_ready(EGLDisplay dpy, EGLContext ctx) {
  if (dpy == EGL_NO_DISPLAY || ctx == EGL_NO_CONTEXT) return 0;
  pthread_mutex_lock(&ahb_egl_mu);
  if (!ahb_egl_loaded) {
    ahb_egl_loaded = 1;
    void *sym = dlsym(RTLD_DEFAULT, "AHardwareBuffer_fromHardwareBuffer");
    if (!sym) {
      void *libandroid = dlopen("libandroid.so", RTLD_LAZY | RTLD_NOLOAD);
      if (libandroid) {
        sym = dlsym(libandroid, "AHardwareBuffer_fromHardwareBuffer");
        if (!sym) dlclose(libandroid);
      }
    }
    *(void **)&ahb_from_hb = sym;
    void *egl = dlopen("libEGL.so", RTLD_NOW);
    if (egl) {
      void *(*proc)(const char *) = (void *(*)(const char *))dlsym(egl, "eglGetProcAddress");
      if (proc) {
        *(void **)&ahb_get_client_buf = proc("eglGetNativeClientBufferANDROID");
        *(void **)&ahb_create_image = proc("eglCreateImageKHR");
        *(void **)&ahb_destroy_image = proc("eglDestroyImageKHR");
        *(void **)&ahb_target_tex2d = proc("glEGLImageTargetTexture2DOES");
      }
    }
  }
  int gen = img_context;
  if (dpy != ahb_checked_dpy || ctx != ahb_checked_ctx || gen != ahb_checked_gen) {
    ahb_checked_dpy = dpy;
    ahb_checked_ctx = ctx;
    ahb_checked_gen = gen;
    const char *ext = eglQueryString(dpy, EGL_EXTENSIONS);
    ahb_dpy_supported = ahb_from_hb && ahb_get_client_buf && ahb_create_image && ahb_destroy_image &&
                        ahb_target_tex2d &&
                        mb_egl_has_ext(ext, "EGL_ANDROID_get_native_client_buffer") &&
                        mb_egl_has_ext(ext, "EGL_ANDROID_image_native_buffer") &&
                        (mb_egl_has_ext(ext, "EGL_KHR_image_base") || mb_egl_has_ext(ext, "EGL_KHR_image")) &&
                        ahb_gl_has_ext("GL_OES_EGL_image_external") &&
                        ahb_gl_has_ext("GL_OES_EGL_image_external_essl3");
  }
  int ok = ahb_dpy_supported;
  pthread_mutex_unlock(&ahb_egl_mu);
  return ok;
}
#endif

// Binds an ImageReader frame's HardwareBuffer to external texture `ext` via EGLImage without touching
// ConsumerBase::mMutex / GLConsumer::updateTexImage (avoids ANGLE-on-Vulkan AB-BA deadlock).
// Returns a non-zero handle other than -1 (may be negative on 64-bit systems with tagged pointers) to pass to
// destroyEglImage after blitting, 0 on per-buffer failure (including GL target binding errors), or -1 when
// EGL/GL/AHardwareBuffer import is unsupported on this build, display, or context (caller falls back to CPU planes).
JNIEXPORT jlong JNICALL Java_dev_invar_NativeViews_importHardwareBuffer(JNIEnv *env, jclass c, jobject hb, jint ext) {
  (void)c;
#if MB_HAVE_AHB_IMPORT
  if (!hb || ext <= 0) return 0;
  EGLDisplay dpy = eglGetCurrentDisplay();
  EGLContext ctx = eglGetCurrentContext();
  if (!ahb_egl_ready(dpy, ctx)) return -1;
  pthread_mutex_lock(&ahb_egl_mu);
  mb_ahb_from_hardware_buffer_fn from_hb = ahb_from_hb;
  mb_egl_get_native_client_buffer_fn get_client_buf = ahb_get_client_buf;
  mb_egl_create_image_khr_fn create_image = ahb_create_image;
  mb_egl_destroy_image_khr_fn destroy_image = ahb_destroy_image;
  mb_gl_egl_image_target_tex_2d_oes_fn target_tex2d = ahb_target_tex2d;
  pthread_mutex_unlock(&ahb_egl_mu);
  if (!from_hb || !get_client_buf || !create_image || !destroy_image || !target_tex2d) return -1;
  AHardwareBuffer *ahb = from_hb(env, hb);
  if (!ahb) return 0;
  EGLClientBuffer client_buf = get_client_buf(ahb);
  if (!client_buf) return 0;
  const EGLint attrs[] = {EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE};
  EGLImageKHR img = create_image(dpy, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client_buf, attrs);
  if (img == EGL_NO_IMAGE_KHR) return 0;
  // Drain up to 16 stale GL errors so unrelated earlier errors do not cause a false fallback.
  for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++) {}
  glActiveTexture(GL_TEXTURE3);
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, (GLuint)ext);
  target_tex2d(GL_TEXTURE_EXTERNAL_OES, (GLeglImageOES)img);
  GLenum err = glGetError();
  glBindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
  glActiveTexture(GL_TEXTURE0);
  if (err != GL_NO_ERROR) {
    destroy_image(dpy, img);
    return 0;
  }
  return (jlong)(uintptr_t)img;
#else
  (void)env;
  (void)hb;
  (void)ext;
  return -1;
#endif
}

JNIEXPORT void JNICALL Java_dev_invar_NativeViews_destroyEglImage(JNIEnv *env, jclass c, jlong image) {
  (void)env;
  (void)c;
#if MB_HAVE_AHB_IMPORT
  if (!image) return;
  EGLDisplay dpy = eglGetCurrentDisplay();
  if (dpy == EGL_NO_DISPLAY) return;
  pthread_mutex_lock(&ahb_egl_mu);
  mb_egl_destroy_image_khr_fn destroy = ahb_destroy_image;
  pthread_mutex_unlock(&ahb_egl_mu);
  if (!destroy) return;
  destroy(dpy, (EGLImageKHR)(uintptr_t)(uint64_t)image);
#else
  (void)image;
#endif
}

static jbyteArray jbytes(JNIEnv *env, moonbit_bytes_t data) {
  jsize n = Moonbit_array_length(data);
  jbyteArray b = (*env)->NewByteArray(env, n);
  if (n) (*env)->SetByteArrayRegion(env, b, 0, n, (const jbyte *)data);
  return b;
}

// The name the app's views are served under (@hostapi.set_site_name): NativeViews.siteName.
void mb_host_set_site_name(moonbit_string_t name) {
  JNIEnv *env = env_();
  jstring n = jstr(env, name);
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_site_name, n);
  (*env)->DeleteLocalRef(env, n);
}

// The browsers' data of a partition let go of (@hostapi.browser_drop_partition): NativeViews.dropPartition.
void mb_host_browser_drop_partition(moonbit_string_t partition) {
  JNIEnv *env = env_();
  jstring p = jstr(env, partition);
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_drop_partition, p);
  (*env)->DeleteLocalRef(env, p);
}

// Opt-in hint to prewarm the browser engine (@hostapi.browser_prewarm): NativeViews.browserPrewarm.
void mb_host_browser_prewarm(moonbit_string_t partition, int32_t persistent) {
  JNIEnv *env = env_();
  if (!env || !views_cls || !m_v_browser_prewarm) return;
  jstring p = jstr(env, partition);
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_browser_prewarm, p, persistent ? JNI_TRUE : JNI_FALSE);
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  (*env)->DeleteLocalRef(env, p);
}

int32_t mb_host_view_open(int32_t kind, moonbit_string_t arg) {
  JNIEnv *env = env_();
  jstring a = jstr(env, arg);
  jint id = (*env)->CallStaticIntMethod(env, views_cls, m_v_open, kind, a);
  (*env)->DeleteLocalRef(env, a);
  return id;
}

void mb_host_view_place(int32_t id, double x, double y, double w, double h, double cx0, double cy0, double cx1,
                        double cy1, double r0, double r1, double r2, double r3, int32_t shown) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_place, id, (jfloat)x, (jfloat)y, (jfloat)w, (jfloat)h,
                               (jfloat)cx0, (jfloat)cy0, (jfloat)cx1, (jfloat)cy1, (jfloat)r0, (jfloat)r1,
                               (jfloat)r2, (jfloat)r3, shown ? JNI_TRUE : JNI_FALSE);
}

void mb_host_view_close(int32_t id) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_close, id);
}

void mb_host_view_control(int32_t id, int32_t op, double value) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_control, id, op, value);
}

int32_t mb_host_view_info(int32_t id, double *out) {
  JNIEnv *env = env_();
  jint st = (*env)->CallStaticIntMethod(env, views_cls, m_v_info, id, small_buf);
  (*env)->GetDoubleArrayRegion(env, small_buf, 0, 10, out);
  return st;
}

int32_t mb_host_view_read_next(int32_t id, double *out) {
  JNIEnv *env = env_();
  jint req = (*env)->CallStaticIntMethod(env, views_cls, m_v_read_next, id, small_buf);
  if (req > 0) (*env)->GetDoubleArrayRegion(env, small_buf, 0, 2, out);
  return req;
}

// A site's (kind 3: NativeViews.Site): what it says, its requests answered, where its page is.
moonbit_string_t mb_host_view_site_next(int32_t id) {
  JNIEnv *env = env_();
  jstring j = (jstring)(*env)->CallStaticObjectMethod(env, views_cls, m_v_site_next, id);
  moonbit_string_t out = j ? mstr(env, j) : moonbit_make_string_raw(0);
  if (j) (*env)->DeleteLocalRef(env, j);
  return out;
}

moonbit_bytes_t mb_host_view_site_body(int32_t id, int32_t req) {
  JNIEnv *env = env_();
  jbyteArray a = (jbyteArray)(*env)->CallStaticObjectMethod(env, views_cls, m_v_site_body, id, req);
  jsize n = a ? (*env)->GetArrayLength(env, a) : 0;
  moonbit_bytes_t out = moonbit_make_bytes(n, 0);
  if (n) (*env)->GetByteArrayRegion(env, a, 0, n, (jbyte *)out);
  if (a) (*env)->DeleteLocalRef(env, a);
  return out;
}

void mb_host_view_site_head(int32_t id, int32_t req, int32_t status, moonbit_string_t headers) {
  JNIEnv *env = env_();
  jstring h = jstr(env, headers);
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_site_head, id, req, status, h);
  (*env)->DeleteLocalRef(env, h);
}

void mb_host_view_site_chunk(int32_t id, int32_t req, moonbit_bytes_t data) {
  JNIEnv *env = env_();
  jbyteArray b = jbytes(env, data);
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_site_chunk, id, req, b);
  (*env)->DeleteLocalRef(env, b);
}

void mb_host_view_site_end(int32_t id, int32_t req, moonbit_string_t error) {
  JNIEnv *env = env_();
  jstring e = jstr(env, error);
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_site_end, id, req, e);
  (*env)->DeleteLocalRef(env, e);
}

moonbit_string_t mb_host_view_site_state(int32_t id) {
  JNIEnv *env = env_();
  jstring j = (jstring)(*env)->CallStaticObjectMethod(env, views_cls, m_v_site_state, id);
  moonbit_string_t out = j ? mstr(env, j) : moonbit_make_string_raw(0);
  if (j) (*env)->DeleteLocalRef(env, j);
  return out;
}

void mb_host_view_site_load(int32_t id, moonbit_string_t path) {
  JNIEnv *env = env_();
  jstring p = jstr(env, path);
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_site_load, id, p);
  (*env)->DeleteLocalRef(env, p);
}

// What the app tells a view beyond its controls (host_native.pion view_tell: a script, who takes a finger, a site's
// settings): NativeViews.tell.
void mb_host_view_tell(int32_t id, int32_t what, moonbit_string_t text) {
  JNIEnv *env = env_();
  jstring t = jstr(env, text);
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_tell, id, what, t);
  (*env)->DeleteLocalRef(env, t);
}

void mb_host_view_read_answer(int32_t id, int32_t req, moonbit_bytes_t data, double total, int32_t more) {
  JNIEnv *env = env_();
  jbyteArray b = jbytes(env, data);
  (*env)->CallStaticVoidMethod(env, views_cls, m_v_read_answer, id, req, b, total, (jboolean)(more != 0));
  (*env)->DeleteLocalRef(env, b);
}

// Text in a legacy encoding (charset.pion): java.nio's Charset (Host.charsetDecode).

int32_t mb_host_charset_known(moonbit_string_t charset) {
  JNIEnv *env = env_();
  jstring c = jstr(env, charset);
  jboolean ok = (*env)->CallStaticBooleanMethod(env, host_cls, m_cs_known, c);
  (*env)->DeleteLocalRef(env, c);
  return ok ? 1 : 0;
}

moonbit_string_t mb_host_charset_decode(moonbit_bytes_t data, moonbit_string_t charset) {
  JNIEnv *env = env_();
  jstring c = jstr(env, charset);
  jbyteArray b = jbytes(env, data);
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, host_cls, m_cs_decode, b, c);
  moonbit_string_t out = s ? mstr(env, s) : moonbit_make_string_raw(0);
  if (s) (*env)->DeleteLocalRef(env, s);
  (*env)->DeleteLocalRef(env, b);
  (*env)->DeleteLocalRef(env, c);
  return out;
}

// A video's frames' times and a frame grabbed (native.pion `frames`, `grabbed`): NativeViews.Video.

moonbit_string_t mb_host_view_text(int32_t id, int32_t what) {
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, views_cls, m_v_text, id, what);
  moonbit_string_t out = s ? mstr(env, s) : moonbit_make_string_raw(0);
  if (s) (*env)->DeleteLocalRef(env, s);
  return out;
}

int32_t mb_host_view_text_known(int32_t id, int32_t what) {
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, views_cls, m_v_text, id, what);
  if (s) (*env)->DeleteLocalRef(env, s);
  return s ? 1 : 0;
}

moonbit_bytes_t mb_host_view_still(int32_t id) {
  JNIEnv *env = env_();
  jbyteArray a = (jbyteArray)(*env)->CallStaticObjectMethod(env, views_cls, m_v_still, id);
  jsize n = a ? (*env)->GetArrayLength(env, a) : 0;
  moonbit_bytes_t out = moonbit_make_bytes(n, 0);
  if (n) (*env)->GetByteArrayRegion(env, a, 0, n, (jbyte *)out);
  if (a) (*env)->DeleteLocalRef(env, a);
  return out;
}

// A camera's frame of brightness (@hostapi.view_luma), removed from the Java slot as a unit.
moonbit_bytes_t mb_host_view_luma(int32_t id, int32_t *out_dims) {
  if (out_dims) out_dims[0] = out_dims[1] = 0;
  JNIEnv *env = env_();
  jobject frame = (*env)->CallStaticObjectMethod(env, views_cls, m_v_luma, id);
  if (!frame) return moonbit_make_bytes(0, 0);
  jbyteArray data = (jbyteArray)(*env)->GetObjectField(env, frame, f_luma_data);
  jsize n = (*env)->GetArrayLength(env, data);
  moonbit_bytes_t out = moonbit_make_bytes(n, 0);
  if (n) {
    (*env)->GetByteArrayRegion(env, data, 0, n, (jbyte *)out);
    if (out_dims) {
      out_dims[0] = (*env)->GetIntField(env, frame, f_luma_width);
      out_dims[1] = (*env)->GetIntField(env, frame, f_luma_height);
    }
  }
  (*env)->DeleteLocalRef(env, data);
  (*env)->DeleteLocalRef(env, frame);
  return out;
}

int32_t mb_host_save_file(moonbit_string_t name, moonbit_bytes_t data) {
  JNIEnv *env = env_();
  jstring n = jstr(env, name);
  jbyteArray b = jbytes(env, data);
  jboolean ok = (*env)->CallStaticBooleanMethod(env, views_cls, m_save, n, b);
  (*env)->DeleteLocalRef(env, n);
  (*env)->DeleteLocalRef(env, b);
  return ok ? 1 : 0;
}

// Marks drawn onto an image (marks.pion): dev.invar.Marks.

int32_t mb_host_marks_start(moonbit_bytes_t image, moonbit_string_t marks) {
  JNIEnv *env = env_();
  jbyteArray b = jbytes(env, image);
  jstring m = jstr(env, marks);
  jint id = (*env)->CallStaticIntMethod(env, marks_cls, m_mk_start, b, m);
  (*env)->DeleteLocalRef(env, b);
  (*env)->DeleteLocalRef(env, m);
  return id;
}

int32_t mb_host_marks_state(int32_t id) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, marks_cls, m_mk_state, id);
}

moonbit_bytes_t mb_host_marks_png(int32_t id) {
  JNIEnv *env = env_();
  jbyteArray a = (jbyteArray)(*env)->CallStaticObjectMethod(env, marks_cls, m_mk_png, id);
  jsize n = a ? (*env)->GetArrayLength(env, a) : 0;
  moonbit_bytes_t out = moonbit_make_bytes(n, 0);
  if (n) (*env)->GetByteArrayRegion(env, a, 0, n, (jbyte *)out);
  if (a) (*env)->DeleteLocalRef(env, a);
  return out;
}

// The gallery (gallery.pion): dev.invar.Gallery; a photo of it picked by its address (Picks.photo).

int32_t mb_host_gallery_access(void) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, gallery_cls, m_ga_access);
}

void mb_host_gallery_ask(void) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, gallery_cls, m_ga_ask);
}

int32_t mb_host_gallery_answers(void) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, gallery_cls, m_ga_answers);
}

int32_t mb_host_gallery_read(void) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, gallery_cls, m_ga_read);
}

int32_t mb_host_gallery_read_state(int32_t id) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, gallery_cls, m_ga_state, id);
}

moonbit_string_t mb_host_gallery_read_rows(int32_t id) {
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, gallery_cls, m_ga_rows, id);
  moonbit_string_t out = s ? mstr(env, s) : moonbit_make_string_raw(0);
  if (s) (*env)->DeleteLocalRef(env, s);
  return out;
}

void mb_host_gallery_read_end(int32_t id) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, gallery_cls, m_ga_end, id);
}

int32_t mb_host_pick_photo(moonbit_string_t src) {
  JNIEnv *env = env_();
  jstring s = jstr(env, src);
  jint id = (*env)->CallStaticIntMethod(env, picks_cls, m_pk_photo, s);
  (*env)->DeleteLocalRef(env, s);
  return id;
}

// Files kept on the device (keep.pion): dev.invar.Keeps, MediaStore's Downloads or the documents UI's CreateDocument.
// Way 4 (@hostapi.pick_save_path, only where to save): none here (CreateDocument gives a content:// URI, no path), 0.

int32_t mb_host_keep_begin(moonbit_string_t name, moonbit_string_t mime, int32_t way) {
  if (way == 4) return 0;
  JNIEnv *env = post_env();
  if (!env || !keeps_cls) return 0;
  jstring n = jstr(env, name), m = jstr(env, mime);
  jint id = (*env)->CallStaticIntMethod(env, keeps_cls, m_kp_begin, n, m, way);
  (*env)->DeleteLocalRef(env, n);
  (*env)->DeleteLocalRef(env, m);
  return id;
}

int32_t mb_host_keep_append(int32_t id, moonbit_bytes_t data) {
  JNIEnv *env = post_env();
  if (!env || !keeps_cls) return 0;
  jbyteArray b = jbytes(env, data);
  jint ok = (*env)->CallStaticIntMethod(env, keeps_cls, m_kp_append, id, b);
  (*env)->DeleteLocalRef(env, b);
  return ok;
}

void mb_host_keep_finish(int32_t id) {
  JNIEnv *env = post_env();
  if (!env || !keeps_cls) return;
  (*env)->CallStaticVoidMethod(env, keeps_cls, m_kp_finish, id);
}

int32_t mb_host_keep_state(int32_t id) {
  JNIEnv *env = post_env();
  if (!env || !keeps_cls) return -1;
  return (*env)->CallStaticIntMethod(env, keeps_cls, m_kp_state, id);
}

moonbit_string_t mb_host_keep_where(int32_t id) {
  JNIEnv *env = post_env();
  if (!env || !keeps_cls) return moonbit_make_string_raw(0);
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, keeps_cls, m_kp_where, id);
  moonbit_string_t out = s ? mstr(env, s) : moonbit_make_string_raw(0);
  if (s) (*env)->DeleteLocalRef(env, s);
  return out;
}

void mb_host_keep_end(int32_t id) {
  JNIEnv *env = post_env();
  if (!env || !keeps_cls) return;
  (*env)->CallStaticVoidMethod(env, keeps_cls, m_kp_end, id);
}

// Notifications (notify.pion): dev.invar.Notices over the system's NotificationManager; the tap comes back to
// MainActivity, which keeps what it opens until the app asks (Notices.text 0).

void mb_host_notice_show(moonbit_string_t channel, moonbit_string_t tag, moonbit_string_t title, moonbit_string_t body,
                         moonbit_string_t opens, int32_t silent) {
  JNIEnv *env = env_();
  jstring c = jstr(env, channel), t = jstr(env, tag), h = jstr(env, title), b = jstr(env, body), o = jstr(env, opens);
  (*env)->CallStaticVoidMethod(env, notices_cls, m_nt_show, c, t, h, b, o, (jboolean)(silent != 0));
  (*env)->DeleteLocalRef(env, c);
  (*env)->DeleteLocalRef(env, t);
  (*env)->DeleteLocalRef(env, h);
  (*env)->DeleteLocalRef(env, b);
  (*env)->DeleteLocalRef(env, o);
}

// The system's own bars (@hostapi.nav_bar): none here, the app draws its own.
int32_t mb_host_nav_bar(moonbit_string_t spec) {
  (void)spec;
  return 0;
}

int32_t mb_host_nav_able(void) { return 0; }

void mb_host_notice_cancel(moonbit_string_t tag) {
  JNIEnv *env = env_();
  jstring t = jstr(env, tag);
  (*env)->CallStaticVoidMethod(env, notices_cls, m_nt_cancel, t);
  (*env)->DeleteLocalRef(env, t);
}

int32_t mb_host_notice_state(int32_t what) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, notices_cls, m_nt_state, what);
}

moonbit_string_t mb_host_notice_text(int32_t what) {
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, notices_cls, m_nt_text, what);
  moonbit_string_t out = s ? mstr(env, s) : moonbit_make_string_raw(0);
  if (s) (*env)->DeleteLocalRef(env, s);
  return out;
}

// PDFs (host_native.pion `pdf_*`): dev.invar.Pdfs over the system's PdfRenderer; a page drawn is an image of the table
// above, uploaded as a decoded image is (Images.upload).

int32_t mb_host_pdf_open(moonbit_bytes_t data) {
  JNIEnv *env = env_();
  jbyteArray b = jbytes(env, data);
  jint doc = (*env)->CallStaticIntMethod(env, pdfs_cls, m_pdf_open, b);
  (*env)->DeleteLocalRef(env, b);
  return doc;
}

int32_t mb_host_pdf_pages(int32_t doc) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, pdfs_cls, m_pdf_pages, doc);
}

void mb_host_pdf_page_size(int32_t doc, int32_t page, double *out) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, pdfs_cls, m_pdf_size, doc, page, small_buf);
  (*env)->GetDoubleArrayRegion(env, small_buf, 0, 2, out);
}

int32_t mb_host_pdf_page_load(int32_t doc, int32_t page, int32_t max_px) {
  JNIEnv *env = env_();
  int id = image_new();
  (*env)->CallStaticVoidMethod(env, pdfs_cls, m_pdf_load, doc, page, max_px, id);
  return id;
}

void mb_host_pdf_close(int32_t doc) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, pdfs_cls, m_pdf_close, doc);
}

// The desktop's window and pointer (@hostapi.window_setup, window_inset, window_drag, set_cursor): no window to size
// or move here, no pointer to shape.
// The window held till the app shows it (@hostapi.window_hold): the system shows the app's own here, as it opens.
void mb_host_window_hold(void) {}
void mb_host_window_show(void) {}

void mb_host_window_setup(double min_w, double min_h, double w, double h, int32_t inset) {
  (void)min_w; (void)min_h; (void)w; (void)h; (void)inset;
}
int32_t mb_host_window_inset(void) { return 0; }
// A window filling the screen (@hostapi.full_screen): not one of this host's.
int32_t mb_host_full_screen(void) { return 0; }
void mb_host_set_full_screen(int32_t on) { (void)on; }
void mb_host_window_buttons_down(double by, double ms) { (void)by; (void)ms; }
void mb_host_window_buttons_down_for(int32_t wid, double by, double ms) { (void)wid; (void)by; (void)ms; }
// How round the window's corners are (@hostapi.window_corner): the app fills the screen, whose own corners (40 and
// more) are rounder than anything by them could follow within the corner rule's ranges: said as none.
double mb_host_window_corner(void) { return 0; }
double mb_host_window_corner_at(int k) { (void)k; return 0; }

// How round the screen is at each corner the app's view reaches (@hostapi.display_corner_at), in dp: as MainActivity
// tells them from WindowInsets.getRoundedCorner (Android 12, API 31, and later; android_corners.h). Square (0) before
// Android 12, on a square screen, and at a corner the view does not reach (split screen, a free-form window, the
// system bars kept out of it). Each corner its own (0 top left, then round it).
static MBAndroidCorners display_corners;

// The screen's corners as the view reaches them (MainActivity, UI thread): kept, and a frame asked for where any
// changed, so what a frame built before read again.
JNIEXPORT void JNICALL Java_dev_invar_Native_windowCorners(JNIEnv *env, jclass c, jdouble tl, jdouble tr, jdouble br,
                                                         jdouble bl) {
  (void)env;
  (void)c;
  if (mb_android_corners_set(&display_corners, tl, tr, br, bl)) mb_host_wake_now();
}
double mb_host_display_corner_at(int k) { return mb_android_corners_at(&display_corners, k); }
int32_t mb_host_window_backdrop_supported(void) { return 0; }
int32_t mb_host_system_glass_supported(void) { return 0; }
int32_t mb_host_set_window_backdrop(int32_t kind) { return kind <= 0 ? 1 : 0; }
int32_t mb_host_set_window_backdrop_rect(double x, double y, double w, double h, double radius) {
  (void)radius;
  if (x - x != 0.0 || y - y != 0.0 || w - w != 0.0 || h - h != 0.0) return 0;
  return !(w > 0.0 && h > 0.0) ? 1 : 0;
}
int32_t mb_host_set_window_backdrop_appearance(int32_t code) {
  (void)code;
  return 0;
}
int32_t mb_host_set_window_backdrop_opacity(double opacity) {
  (void)opacity;
  return 0;
}
void mb_host_window_drag(void) {}
int32_t mb_host_start_file_drag(const uint8_t *paths_nul, int32_t paths_len, int32_t count,
                                const uint8_t *icon_png, int32_t icon_len) {
  (void)paths_nul; (void)paths_len; (void)count; (void)icon_png; (void)icon_len;
  return 0;
}

// The window's own buttons, the app's to draw where the system draws none (@hostapi.window_act, window_zoomed,
// window_snap, window_snap_state): Windows' alone; none here.
void mb_host_window_act(int32_t what) { (void)what; }
int32_t mb_host_window_zoomed(void) { return 0; }
void mb_host_window_snap(double x, double y, double w, double h) { (void)x, (void)y, (void)w, (void)h; }
int32_t mb_host_window_snap_state(void) { return 0; }
// A window of the app's own beside this one (@hostapi.window_opens, window_open): a desktop's; none here.
int32_t mb_host_window_opens(void) { return 0; }
int32_t mb_host_window_open(moonbit_string_t what) { (void)what; return 0; }
int32_t mb_host_window_front(moonbit_string_t what) { (void)what; return 0; }
// The windows of this run (@hostapi.windows_in_process and the rest: host_native.pion's `windows`): none but its own
// here.
int32_t mb_host_windows(int32_t op, int32_t wid, moonbit_string_t what) {
  (void)op, (void)wid, (void)what;
  return 0;
}
void mb_host_set_cursor(int32_t kind) { (void)kind; }
// The system's own hover tip (@hostapi.system_tip): none here. This host tells the app of no mouse resting over it (a
// mouse's or a stylus's hover is not handed on), so none is told here; nothing shown if one were.
void mb_host_system_tip(const char *text, int64_t len, double x, double y, double w, double h) {
  (void)text, (void)len, (void)x, (void)y, (void)w, (void)h;
}
void mb_host_set_badge(int32_t n) { (void)n; }
// The menu bar (@hostapi.menu_setup): none here.
void mb_host_menu_setup(moonbit_string_t json) { (void)json; }
int32_t mb_host_tray_update(const char *json, int64_t len) { (void)json; (void)len; return 0; }
moonbit_string_t mb_host_tray_place(void) { return moonbit_make_string_raw(0); }
int32_t mb_host_auto_launch(void) { return 0; }
int32_t mb_host_set_auto_launch(int32_t enabled) { (void)enabled; return 0; }
int32_t mb_host_hotkey_set(moonbit_string_t id, moonbit_string_t accel) { (void)id; (void)accel; return 0; }
void mb_host_hotkey_clear(moonbit_string_t id) { (void)id; }
// (the phone's faces are the files given: no family of the machine's, no list of them)
int32_t mb_host_face_add_family(int32_t face, moonbit_string_t family) { (void)face; (void)family; return 0; }
moonbit_string_t mb_host_local_font_families(void) { return moonbit_make_string_raw(0); }
void mb_host_set_host_autospace(int32_t on) { (void)on; }
// The keys held now (@hostapi.mods_held): none read here.
int32_t mb_host_mods_held(void) { return 0; }
int32_t mb_host_non_mod_keys_held(void) { return 0; }
int32_t mb_host_non_mod_key_down_seq(void) { return 0; }
// The pointer held by the window and game controllers (@hostapi.set_pointer_lock, gamepads): none here.
void mb_host_pointer_lock(int32_t on) { (void)on; }
int32_t mb_host_pointer_locked(void) { return 0; }
void mb_host_pointer_delta(double *out) { out[0] = 0; out[1] = 0; }
int32_t mb_host_gamepads(double *out) { (void)out; return 0; }

// ---------------------------------------------------------------------------
// Streams (packages/hostapi/src/stream.pion): dev.invar.Streams decodes (MediaCodec, BitmapFactory) and draws each frame the app
// shows into a texture of its own on the GL thread (what the app asks of a stream done there, in its order among the
// frames: Streams.java), told here (Streams.texture) for the renderer to draw the stream's instances with. What MediaCodec takes of H.264 is made by avc.h, the conversion the hosts share.

#include "avc.h"

static jclass streams_cls;
static jmethodID m_st_open, m_st_h264, m_st_frame, m_st_jpeg, m_st_next, m_st_show, m_st_close, m_st_here, m_st_lost, m_st_codec;
static GLuint *stream_texs;  // by id
static int stream_cap;

// (looked up as the first stream opens, on the app's thread under a call from Java: the app's class loader)
static JNIEnv *streams_env(void) {
  JNIEnv *env = env_();
  if (!streams_cls) {
    streams_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/Streams"));
    m_st_open = (*env)->GetStaticMethodID(env, streams_cls, "open", "()I");
    m_st_h264 = (*env)->GetStaticMethodID(env, streams_cls, "h264", "(I[BII)V");
    m_st_frame = (*env)->GetStaticMethodID(env, streams_cls, "frame", "(I[BZD)V");
    m_st_jpeg = (*env)->GetStaticMethodID(env, streams_cls, "jpeg", "(I[BD)V");
    m_st_next = (*env)->GetStaticMethodID(env, streams_cls, "next", "(I)Ljava/lang/String;");
    m_st_show = (*env)->GetStaticMethodID(env, streams_cls, "show", "(ID)V");
    m_st_close = (*env)->GetStaticMethodID(env, streams_cls, "close", "(I)V");
    m_st_here = (*env)->GetStaticMethodID(env, streams_cls, "h264Here", "()Z");
    m_st_lost = (*env)->GetStaticMethodID(env, streams_cls, "lost", "()V");
    m_st_codec = (*env)->GetStaticMethodID(env, streams_cls, "codec", "(ILjava/lang/String;[B)V");
  }
  return env;
}

static GLuint stream_tex(int id) { return id > 0 && id < stream_cap ? stream_texs[id] : 0; }
static void unroute(int32_t sid, int what);

// A Java exception out of a call into Streams: logged (its stack on logcat) and cleared, so the GL thread's next JNI
// call does not find it pending (CheckJNI aborts the process on that).
static int streams_threw(JNIEnv *env) {
  if (!(*env)->ExceptionCheck(env)) return 0;
  (*env)->ExceptionDescribe(env);
  (*env)->ExceptionClear(env);
  return 1;
}

static void streams_lost(JNIEnv *env) {
  if (!streams_cls) return;
  for (int i = 0; i < stream_cap; i++) stream_texs[i] = 0;
  (*env)->CallStaticVoidMethod(env, streams_cls, m_st_lost);
  streams_threw(env);
}

JNIEXPORT void JNICALL Java_dev_invar_Streams_texture(JNIEnv *env, jclass c, jint id, jint tex) {
  if (id <= 0) return;
  if (id >= stream_cap) {
    int cap = stream_cap ? stream_cap : 16;
    while (cap <= id) cap *= 2;
    stream_texs = realloc(stream_texs, (size_t)cap * sizeof *stream_texs);
    memset(stream_texs + stream_cap, 0, (size_t)(cap - stream_cap) * sizeof *stream_texs);
    stream_cap = cap;
  }
  stream_texs[id] = (GLuint)tex;
}

JNIEXPORT jint JNICALL Java_dev_invar_Streams_avcLengthSize(JNIEnv *env, jclass c, jbyteArray avcc) {
  if (!avcc) return -1;
  jsize n = (*env)->GetArrayLength(env, avcc);
  if (n < 7) return -1;
  jbyte *b = (*env)->GetByteArrayElements(env, avcc, NULL);
  if (!b) return -1;
  mb_avc_config cfg;
  int ok = mb_avc_parse((const uint8_t *)b, (size_t)n, &cfg);
  (*env)->ReleaseByteArrayElements(env, avcc, b, JNI_ABORT);
  return ok ? cfg.length_size : -1;
}

JNIEXPORT jbyteArray JNICALL Java_dev_invar_Streams_avcCsd(JNIEnv *env, jclass c, jbyteArray avcc, jint kind) {
  if (!avcc) return NULL;
  jsize n = (*env)->GetArrayLength(env, avcc);
  if (n < 7) return NULL;
  jbyte *b = (*env)->GetByteArrayElements(env, avcc, NULL);
  if (!b) return NULL;
  mb_avc_config cfg;
  jbyteArray out = NULL;
  if (mb_avc_parse((const uint8_t *)b, (size_t)n, &cfg)) {
    size_t size = mb_avc_csd(&cfg, kind, NULL, 0);
    if (size == 0) {
      // a sound avcC with no PPS: an empty set, not a failure
      out = (*env)->NewByteArray(env, 0);
    } else if (size <= (size_t)INT32_MAX) {
      uint8_t *tmp = malloc(size);
      if (tmp) {
        mb_avc_csd(&cfg, kind, tmp, size);
        out = (*env)->NewByteArray(env, (jsize)size);
        if (out) (*env)->SetByteArrayRegion(env, out, 0, (jsize)size, (const jbyte *)tmp);
        free(tmp);
      }
    }
  }
  (*env)->ReleaseByteArrayElements(env, avcc, b, JNI_ABORT);
  return out;
}

JNIEXPORT jbyteArray JNICALL Java_dev_invar_Streams_annexB(JNIEnv *env, jclass c, jbyteArray frame, jint length_size) {
  if (!frame) return NULL;
  jsize n = (*env)->GetArrayLength(env, frame);
  if (n <= 0) return NULL;
  jbyte *b = (*env)->GetByteArrayElements(env, frame, NULL);
  if (!b) return NULL;
  jbyteArray out = NULL;
  long size = mb_avc_annexb_size((const uint8_t *)b, (size_t)n, length_size);
  if (size >= 0 && size <= (long)INT32_MAX) {
    out = (*env)->NewByteArray(env, (jsize)size);
    if (out) {
      jbyte *o = (*env)->GetByteArrayElements(env, out, NULL);
      if (!o) {
        out = NULL;
      } else {
        mb_avc_annexb((const uint8_t *)b, (size_t)n, length_size, (uint8_t *)o, (size_t)size);
        (*env)->ReleaseByteArrayElements(env, out, o, 0);
      }
    }
  }
  (*env)->ReleaseByteArrayElements(env, frame, b, JNI_ABORT);
  return out;
}

int32_t mb_host_stream_open(void) {
  JNIEnv *env = streams_env();
  jint id = (*env)->CallStaticIntMethod(env, streams_cls, m_st_open);
  return streams_threw(env) ? 0 : id;
}

void mb_host_stream_h264(int32_t id, moonbit_bytes_t avcc, int32_t w, int32_t h) {
  JNIEnv *env = streams_env();
  jbyteArray b = jbytes(env, avcc);
  (*env)->CallStaticVoidMethod(env, streams_cls, m_st_h264, id, b, w, h);
  streams_threw(env);
  (*env)->DeleteLocalRef(env, b);
}

void mb_host_stream_frame(int32_t id, moonbit_bytes_t data, int32_t key, double ts) {
  JNIEnv *env = streams_env();
  jbyteArray b = jbytes(env, data);
  (*env)->CallStaticVoidMethod(env, streams_cls, m_st_frame, id, b, key ? JNI_TRUE : JNI_FALSE, ts);
  streams_threw(env);
  (*env)->DeleteLocalRef(env, b);
}

void mb_host_stream_jpeg(int32_t id, moonbit_bytes_t data, double ts) {
  JNIEnv *env = streams_env();
  jbyteArray b = jbytes(env, data);
  (*env)->CallStaticVoidMethod(env, streams_cls, m_st_jpeg, id, b, ts);
  streams_threw(env);
  (*env)->DeleteLocalRef(env, b);
}

moonbit_string_t mb_host_stream_next(int32_t id) {
  JNIEnv *env = streams_env();
  jstring s = (*env)->CallStaticObjectMethod(env, streams_cls, m_st_next, id);
  if (streams_threw(env) || !s) return moonbit_make_string_raw(0);
  moonbit_string_t out = mstr(env, s);
  (*env)->DeleteLocalRef(env, s);
  return out;
}

void mb_host_stream_show(int32_t id, double ts) {
  JNIEnv *env = streams_env();
  (*env)->CallStaticVoidMethod(env, streams_cls, m_st_show, id, ts);
  streams_threw(env);
}

void mb_host_stream_close(int32_t id) {
  unroute(id, 3);
  JNIEnv *env = streams_env();
  (*env)->CallStaticVoidMethod(env, streams_cls, m_st_close, id);
  streams_threw(env);
}

// (its H.264 decoder driven by the framework: what MediaCodec and the SurfaceTexture say goes up as events, what to do
// comes down here; @ui's stream_feed.pion)
int32_t mb_host_stream_feeds(void) { return 1; }

void mb_host_stream_codec(int32_t id, moonbit_string_t cmd, moonbit_bytes_t data) {
  JNIEnv *env = streams_env();
  jstring c = jstr(env, cmd);
  jbyteArray b = jbytes(env, data);
  (*env)->CallStaticVoidMethod(env, streams_cls, m_st_codec, id, c, b);
  streams_threw(env);
  (*env)->DeleteLocalRef(env, b);
  (*env)->DeleteLocalRef(env, c);
}

int32_t mb_host_h264_here(void) {
  JNIEnv *env = streams_env();
  jboolean here = (*env)->CallStaticBooleanMethod(env, streams_cls, m_st_here);
  return !streams_threw(env) && here ? 1 : 0;
}

// The device beyond the window (device.pion): a key catcher, the soft keyboard, the clipboard, awake, haptics.
#include "android_device.h"

// Whether a switch of a run's says no (INVAR_<NAME>=0, or the debug property adb sets, `debug.invar.<name>` 0: a phone's
// release build takes no environment of a run's): stream layers and H.265 turned off to compare, the app as before.
static int switched_off(const char *env, const char *prop) {
  const char *v = invar_getenv(env);
  char p[PROP_VALUE_MAX];
  if (!v && switch_prop(prop, p)) v = p;
  return v && strcmp(v, "0") == 0;
}

static int switched_on(const char *env, const char *prop) {
  const char *v = invar_getenv(env);
  char p[PROP_VALUE_MAX];
  if (!v && switch_prop(prop, p)) v = p;
  return v && strcmp(v, "1") == 0;
}

static int image_log(void) {
  static atomic_int on = -1;  // (asked on the app's thread or the GL thread, the same answer on either)
  int v = atomic_load_explicit(&on, memory_order_relaxed);
  if (v < 0) {
    v = switched_on("INVAR_IMAGE_LOG", "debug.invar.image_log");
    atomic_store_explicit(&on, v, memory_order_relaxed);
  }
  return v;
}

static double image_log_ms(void) { return (double)android_monotonic_ns() / 1e6; }

// Sample once before GL threads start. Mask 6 limits damage to 25%. For paired replays,
// INVAR_SP_AREA_45=1 or debug.invar.sp_area_45=1 raises it to 45%.
// Set the adaptive shift or history switch to 0 to disable that feature.
static void init_surface_part_ab(void) {
  uint32_t mask = MB_SP_AB_DEFAULT;
  if (switched_on("INVAR_SP_AREA_45", "debug.invar.sp_area_45")) mask |= MB_SP_AB_AREA_45;
  if (switched_off("INVAR_SP_ADAPTIVE_SHIFT", "debug.invar.sp_adaptive_shift")) mask &= ~MB_SP_AB_ADAPTIVE_SHIFT;
  if (switched_off("INVAR_SP_KEEP_HISTORY", "debug.invar.sp_keep_history")) mask &= ~MB_SP_AB_KEEP_HISTORY;
  gl_surface_part_set_ab(mask);
}

// A stream's sound: played by an AudioTrack of its own (Streams.Sound), the app's packets and its route's alike.
// Lock order: audio_deliver_lock -> routes_lock (never reversed) so an empty-flush unroute never races an in-flight
// routed PCM delivery on the core thread.
static pthread_mutex_t audio_deliver_lock = PTHREAD_MUTEX_INITIALIZER;
static jmethodID m_st_audio;
int32_t mb_host_stream_audio_here(void) { return switched_off("INVAR_STREAM_AUDIO", "debug.invar.stream_audio") ? 0 : 1; }
void mb_host_stream_audio(int32_t id, moonbit_bytes_t data) {
  JNIEnv *env = streams_env();
  if (!m_st_audio) m_st_audio = (*env)->GetStaticMethodID(env, streams_cls, "audio", "(I[B)V");
  // (stopped: what its route plays stops with it, until the app routes it again)
  int is_empty = Moonbit_array_length(data) == 0;
  if (is_empty) {
    pthread_mutex_lock(&audio_deliver_lock);
    unroute(id, 2);
  }
  jbyteArray b = jbytes(env, data);
  (*env)->CallStaticVoidMethod(env, streams_cls, m_st_audio, id, b);
  streams_threw(env);
  (*env)->DeleteLocalRef(env, b);
  if (is_empty) {
    pthread_mutex_unlock(&audio_deliver_lock);
  }
}

// ---- streams on a layer of the system's (StreamLayer.java: @hostapi.stream_layers, native views of kind 4) ----

static jclass layers_cls;
static jmethodID m_sl_here, m_sl_hevc_here, m_sl_pointer, m_sl_pointer_at, m_st_hevc, m_st_direct;
static JNIEnv *layers_env(void) {
  JNIEnv *env = streams_env();
  if (!layers_cls) {
    layers_cls = (*env)->NewGlobalRef(env, (*env)->FindClass(env, "dev/invar/StreamLayer"));
    m_sl_here = (*env)->GetStaticMethodID(env, layers_cls, "here", "()Z");
    m_sl_hevc_here = (*env)->GetStaticMethodID(env, layers_cls, "hevcHere", "()Z");
    m_sl_pointer = (*env)->GetStaticMethodID(env, layers_cls, "pointer", "(I[BFFFF)V");
    m_sl_pointer_at = (*env)->GetStaticMethodID(env, layers_cls, "pointerAt", "(IDDZ)V");
    m_st_hevc = (*env)->GetStaticMethodID(env, streams_cls, "hevc", "(I[BII)V");
    m_st_direct = (*env)->GetStaticMethodID(env, streams_cls, "direct", "(IJZD[B)V");
  }
  return env;
}

// A system video layer here where Android has what it takes (API 33: a SurfaceControl's crop, position and scale), an
// H.264 decoder and the switch is not off (debug.invar.stream_layers 0): a remote screen's frames decoded by MediaCodec
// straight onto a layer under the canvas, nothing of the app's built or drawn for them; else drawn by the app as before.
int32_t mb_host_stream_layers(void) {
  static int known = -1;
  if (known < 0) {
    if (switched_off("INVAR_STREAM_LAYERS", "debug.invar.stream_layers")) {
      known = 0;
    } else {
      JNIEnv *env = layers_env();
      jboolean here = (*env)->CallStaticBooleanMethod(env, layers_cls, m_sl_here);
      known = !streams_threw(env) && here ? 1 : 0;
    }
  }
  return known;
}

// The station's pointer over stream `id`'s picture on its layer: a layer of its own over it (StreamLayer.pointer).
void mb_host_stream_pointer(int32_t id, moonbit_bytes_t png, double w, double h, double hx, double hy) {
  if (!mb_host_stream_layers()) return;
  JNIEnv *env = layers_env();
  jbyteArray b = jbytes(env, png);
  (*env)->CallStaticVoidMethod(env, layers_cls, m_sl_pointer, id, b, (jfloat)w, (jfloat)h, (jfloat)hx, (jfloat)hy);
  streams_threw(env);
  (*env)->DeleteLocalRef(env, b);
}

void mb_host_stream_pointer_at(int32_t id, double x, double y, int32_t shown) {
  if (!mb_host_stream_layers()) return;
  JNIEnv *env = layers_env();
  (*env)->CallStaticVoidMethod(env, layers_cls, m_sl_pointer_at, id, x, y, shown ? JNI_TRUE : JNI_FALSE);
  streams_threw(env);
}

// (no CVPixelBuffer here: @hostapi.stream_pixels)
int64_t mb_host_stream_pixels(int32_t id, int64_t px, double ts, int32_t turn, int32_t mirrored, double at) {
  (void)id;
  (void)px;
  (void)ts;
  (void)turn;
  (void)mirrored;
  (void)at;
  return 0;
}

// H.265 where streams show on their layers (decoded there by the host's own MediaCodec, not the framework's feed) and
// the device decodes it in its hardware; the switch not off (debug.invar.h265 0).
int32_t mb_host_h265_here(void) {
  static int known = -1;
  if (known < 0) {
    if (!mb_host_stream_layers() || switched_off("INVAR_H265", "debug.invar.h265")) {
      known = 0;
    } else {
      JNIEnv *env = layers_env();
      jboolean here = (*env)->CallStaticBooleanMethod(env, layers_cls, m_sl_hevc_here);
      known = !streams_threw(env) && here ? 1 : 0;
    }
  }
  return known;
}

void mb_host_stream_hevc(int32_t id, moonbit_bytes_t hvcc, int32_t w, int32_t h) {
  JNIEnv *env = layers_env();
  jbyteArray b = jbytes(env, hvcc);
  (*env)->CallStaticVoidMethod(env, streams_cls, m_st_hevc, id, b, w, h);
  streams_threw(env);
  (*env)->DeleteLocalRef(env, b);
}

// AV1 not decoded here yet (Windows' alone: win_stream.cpp).
int32_t mb_host_av1_here(void) { return 0; }
void mb_host_stream_av1(int32_t id, moonbit_bytes_t av1c, int32_t w, int32_t h) { (void)id; (void)av1c; (void)w; (void)h; }

// ---- routes: a remote screen's frames straight from the app's engine (apple_stream.m's, the same) ----
//
// Where the app's engine reads a remote screen itself (the app's shell: mb_stream_route_take, handed over by the
// app's src/appcore/android_engine.c), the frames of the view the app routed to a stream (@hostapi.stream_direct) come
// here from the engine's threads, not through the app's queue: handed to the stream's own decoder (Streams.direct),
// each decoded one shown on its layer at once and acknowledged to its sender (mb_stream_route_acks), nothing of the
// app's run. A config stops the route until the app has taken it and routes it again.

typedef struct {
  uint64_t route, seq, used;
  int32_t video, audio;
} mb_route;
#define MB_ROUTES 8
static mb_route routes[MB_ROUTES];
static uint64_t routes_used;
static pthread_mutex_t routes_lock = PTHREAD_MUTEX_INITIALIZER;
static int (*route_ack)(double route, double ts);
static int (*route_ack_wait)(double route, double ts, uint32_t wait_us);

// (under routes_lock) route's entry; made where `make` (in a free one, else one routing nothing used least lately)
static mb_route *route_at(uint64_t route, int make) {
  mb_route *empty = NULL, *old = NULL;
  for (int i = 0; i < MB_ROUTES; i++) {
    mb_route *r = &routes[i];
    if (r->route == route && route) {
      r->used = ++routes_used;
      return r;
    }
    if (!r->route) {
      if (!empty) empty = r;
    } else if (!r->video && !r->audio && (!old || r->used < old->used)) {
      old = r;
    }
  }
  if (!make || !route) return NULL;
  mb_route *r = empty ? empty : old;
  if (r) *r = (mb_route){route, 0, ++routes_used, 0, 0};
  return r;
}

// Stream sid no longer where a route's frames (`what` 1) or sound (2) go.
static void unroute(int32_t sid, int what) {
  pthread_mutex_lock(&routes_lock);
  for (int i = 0; i < MB_ROUTES; i++) {
    if ((what & 1) && routes[i].video == sid) routes[i].video = 0;
    if ((what & 2) && routes[i].audio == sid) routes[i].audio = 0;
  }
  pthread_mutex_unlock(&routes_lock);
}

void mb_stream_route_acks(int (*ack)(double route, double ts)) { route_ack = ack; }
void mb_stream_route_acks_wait(int (*ack)(double route, double ts, uint32_t wait_us)) { route_ack_wait = ack; }

// (Streams' decoder thread) whether route's frames still go to stream sid, and frame ts of route acknowledged
JNIEXPORT jboolean JNICALL Java_dev_invar_Streams_routed(JNIEnv *env, jclass c, jlong route, jint sid) {
  pthread_mutex_lock(&routes_lock);
  mb_route *r = route_at((uint64_t)route, 0);
  int on = r && r->video == sid;
  pthread_mutex_unlock(&routes_lock);
  return on ? JNI_TRUE : JNI_FALSE;
}

JNIEXPORT void JNICALL Java_dev_invar_Streams_routeAck(JNIEnv *env, jclass c, jlong route, jdouble ts) {
  if (route_ack_wait) route_ack_wait((double)route, ts, 0);
  else if (route_ack) route_ack((double)route, ts);
}

JNIEXPORT void JNICALL Java_dev_invar_Streams_routeAckWait(JNIEnv *env, jclass c, jlong route, jdouble ts, jint wait_us) {
  uint32_t w = wait_us > 0 ? (uint32_t)wait_us : 0;
  if (route_ack_wait) route_ack_wait((double)route, ts, w);
  else if (route_ack) route_ack((double)route, ts);
}

// An engine's thread this attached to the VM is detached as it ends (a thread that ends attached aborts the process).
static pthread_key_t route_attached;
static pthread_once_t route_attached_once = PTHREAD_ONCE_INIT;
static void route_detach(void *unused) {
  (void)unused;
  (*vm)->DetachCurrentThread(vm);
}
static void route_attached_key(void) { pthread_key_create(&route_attached, route_detach); }

int mb_stream_route_take(uint64_t route, int kind, int key, uint64_t seq, uint64_t ts, const uint8_t *bytes, size_t len) {
  int32_t sid = 0;
  pthread_mutex_lock(&routes_lock);
  mb_route *r = route_at(route, 1);
  if (r) {
    r->seq = seq;
    // (a config: the app's to take, and what follows it, until it routes them again)
    if (kind == 1) r->video = 0;
    else if (kind == 5) r->audio = 0;
    else if (kind == 2) sid = r->video;
    else if (kind == 6 && len == 3840) sid = r->audio;
  }
  pthread_mutex_unlock(&routes_lock);
  if (!sid || !vm || !streams_cls || !m_st_direct || !m_st_audio || len > 0x7fffffff) return 0;
  JNIEnv *env = NULL;
  if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
    if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return 0;
    pthread_once(&route_attached_once, route_attached_key);
    pthread_setspecific(route_attached, (void *)1);
  }
  jbyteArray b = (*env)->NewByteArray(env, (jsize)len);
  if (!b) {
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    return 0;
  }
  (*env)->SetByteArrayRegion(env, b, 0, (jsize)len, (const jbyte *)bytes);
  if (kind == 6) {
    pthread_mutex_lock(&audio_deliver_lock);
    pthread_mutex_lock(&routes_lock);
    mb_route *r2 = route_at(route, 0);
    int still = r2 && r2->audio == sid;
    pthread_mutex_unlock(&routes_lock);
    if (still) {
      (*env)->CallStaticVoidMethod(env, streams_cls, m_st_audio, sid, b);
    }
    int took = still && !(*env)->ExceptionCheck(env);
    if (!took && (*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
    pthread_mutex_unlock(&audio_deliver_lock);
    (*env)->DeleteLocalRef(env, b);
    return took;
  }
  (*env)->CallStaticVoidMethod(env, streams_cls, m_st_direct, sid, (jlong)route, key ? JNI_TRUE : JNI_FALSE, (jdouble)ts, b);
  int took = !(*env)->ExceptionCheck(env);
  if (!took) (*env)->ExceptionClear(env);
  (*env)->DeleteLocalRef(env, b);
  return took;
}

// The app's (GL thread): stream sid takes route's frames (`what` 1) and sound (2) from now, where the last record
// offered by it is the `after`th (nothing of it left in the app's queue); those not asked no longer.
void mb_host_stream_direct(int32_t sid, double route, double after, int32_t what) {
  unroute(sid, ~what & 3);
  if (!(what & 3) || route < 1) return;
  // (the frames only to a stream decoded on its layer: Streams.Own)
  if (!mb_host_stream_layers()) what &= ~1;
  if (!(what & 3)) return;
  JNIEnv *env = layers_env();
  if (!m_st_audio) m_st_audio = (*env)->GetStaticMethodID(env, streams_cls, "audio", "(I[B)V");
  pthread_mutex_lock(&routes_lock);
  mb_route *r = route_at((uint64_t)route, 0);
  if (r && (double)r->seq == after) {
    if (what & 1) r->video = sid;
    if (what & 2) r->audio = sid;
  }
  pthread_mutex_unlock(&routes_lock);
}

// The system's autofill (host_native.pion `af_*`, packages/hostapi/src/autofill.pion): dev.invar.Autofills puts a login form of the
// site asked for before the autofill service, and keeps the login the person picks there until it is taken.
int32_t mb_host_autofill_able(void) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, autofills_cls, m_af_able);
}

int32_t mb_host_autofill_ask(moonbit_string_t host) {
  JNIEnv *env = env_();
  jstring h = jstr(env, host);
  jint ok = (*env)->CallStaticIntMethod(env, autofills_cls, m_af_ask, h);
  (*env)->DeleteLocalRef(env, h);
  return ok;
}

moonbit_string_t mb_host_autofill_take(void) {
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, autofills_cls, m_af_take);
  moonbit_string_t out = s ? mstr(env, s) : moonbit_make_string_raw(0);
  if (s) (*env)->DeleteLocalRef(env, s);
  return out;
}

void mb_host_autofill_end(void) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, autofills_cls, m_af_end);
}

// This device's password manager (host_native.pion `pw_*`): none here (apple_passwords.m, win_passwords.c).
int32_t mb_host_passwords_able(void) { return 0; }
int32_t mb_host_passwords_run(moonbit_string_t args) { (void)args; return 0; }
moonbit_string_t mb_host_passwords_out(int32_t id) { (void)id; return moonbit_make_string_raw(0); }
void mb_host_passwords_end(int32_t id) { (void)id; }

// This device's passkeys (host_native.pion `wa_*`, packages/hostapi/src/passkeys.pion): dev.invar.Passkeys asks Android 14+'s
// CredentialManager when a third-party passkey provider is enabled.
int32_t mb_host_passkeys_able(void) {
  JNIEnv *env = env_();
  return (*env)->CallStaticIntMethod(env, passkeys_cls, m_wa_able);
}

int32_t mb_host_passkeys_get(moonbit_string_t ask) {
  JNIEnv *env = env_();
  jstring a = jstr(env, ask);
  jint id = (*env)->CallStaticIntMethod(env, passkeys_cls, m_wa_get, a);
  (*env)->DeleteLocalRef(env, a);
  return id;
}

moonbit_string_t mb_host_passkeys_out(int32_t id) {
  JNIEnv *env = env_();
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, passkeys_cls, m_wa_out, (jint)id);
  moonbit_string_t out = s ? mstr(env, s) : moonbit_make_string_raw(0);
  if (s) (*env)->DeleteLocalRef(env, s);
  return out;
}

void mb_host_passkeys_end(int32_t id) {
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, passkeys_cls, m_wa_end, (jint)id);
}

// A frame not to be shown, a decoder emptied, the sound's clock, reserve and volume (@hostapi.stream_frame_shown,
// stream_flush, stream_audio_played, _queued, _wanted, _volume): win_stream.cpp's alone so far. Here a frame not to be
// shown is decoded as any (below); the rest nothing, or 0.
int32_t mb_host_stream_frame_shown(int32_t id, moonbit_bytes_t data, int32_t key, double ts, int32_t show) {
  // (no frame decoded unseen here: decoded as any, and its "f" taken as "d" by @ui.Stream, which never asks it shown;
  // the references the frames after it need are there, the path the frames shown take is as before)
  (void)show;
  mb_host_stream_frame(id, data, key, ts);
  return 1;
}
void mb_host_stream_flush(int32_t id, int32_t drain) { (void)id; (void)drain; }
double mb_host_stream_audio_played(int32_t id) { (void)id; return 0; }
double mb_host_stream_audio_queued(int32_t id) { (void)id; return 0; }
double mb_host_stream_audio_wanted(int32_t id) { (void)id; return 0; }
void mb_host_stream_audio_volume(int32_t id, double v) { (void)id; (void)v; }


// ---- Invar extensions: offscreen retained layers, lock-free wake, window stubs ----
int32_t mb_host_layer_supported(void) { return 1; }

int32_t mb_host_layer_render(int32_t id, int32_t pw, int32_t ph, double scale, const float *inst, int32_t count) {
  int max_tex = atomic_load(&gl_max_tex_cached);
  if (max_tex <= 0) max_tex = 16384;
  if (id <= 0 || pw <= 0 || ph <= 0 || pw > max_tex || ph > max_tex || !(scale > 0.0) || !isfinite(scale) ||
      count < 0 || (count && !inst) || (size_t)count > SIZE_MAX / MB_INST / sizeof(float)) return 0;
  if (one_thread) {
    JNIEnv *env = env_();
    if (env && text_cls && (*env)->CallStaticBooleanMethod(env, text_cls, m_flush, JNI_FALSE)) return 0;
    return gl_layer_render(id, pw, ph, scale, inst, count);
  }
  // Resolve mutable groups and detect possible layer reads in one pass
  // before locking. Hand heap buffer ownership to payload via mb_layer_op_push_render_owned.
  float *inst_copy = NULL;
  size_t inst_bytes = 0;
  int32_t out_count = 0;
  uint8_t reads_layers = 0;
  if (count) {
    inst_bytes = (size_t)count * MB_INST * sizeof(float);
    inst_copy = malloc(inst_bytes);
    if (!inst_copy) return 0;
    uint32_t sf = 0;
    out_count = mb_groups_floats_scan(inst_copy, inst, count, 0, &sf);
    reads_layers = (sf & MB_SCAN_POS_TEX) != 0;
  }
  pthread_mutex_lock(&layer_op_mu);
  int ok = mb_layer_op_push_render_owned(&layer_ops, id, pw, ph, scale, inst_copy, out_count, inst_bytes,
                                         reads_layers, fm_published_layer_seq);
  pthread_mutex_unlock(&layer_op_mu);
  return ok;
}

void mb_host_layer_destroy(int32_t id) {
  if (one_thread) {
    gl_layer_destroy(id);
    return;
  }
  pthread_mutex_lock(&layer_op_mu);
  int ok = mb_layer_op_push_destroy(&layer_ops, id, fm_published_layer_seq);
  pthread_mutex_unlock(&layer_op_mu);
  if (!ok) LOG("layer destroy queue allocation failed: id=%d", id);
}

int32_t mb_host_layer_read_rgba(int32_t id, uint8_t *out, int32_t max_len) {
  if (id <= 0 || !out || max_len <= 0) return 0;
  return gl_sync(9, id, NULL, max_len, 0, 0, 0, 0, 0, 0, 0, 0, out);
}

int32_t mb_host_shader_create(int32_t id, const char *msl, const char *glsl, const char *hlsl) {
  (void)msl;
  (void)hlsl;
  if (id <= 0 || !glsl || !glsl[0]) return 0;
  return gl_sync(6, id, glsl, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL);
}

void mb_host_shader_destroy(int32_t id) {
  if (id <= 0) return;
  if (!one_thread) {
    pthread_mutex_lock(&layer_op_mu);
    int st = mb_layer_op_push_shader_drop(&layer_ops, id, fm_published_layer_seq);
    pthread_mutex_unlock(&layer_op_mu);
    if (st == MB_LAYER_OP_OK) return;
  }
  (void)gl_sync(7, id, NULL, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL);
}

static int layer_write_fits(int32_t pw, int32_t ph) {
  int max_tex = atomic_load(&gl_max_tex_cached);
  if (max_tex <= 0) max_tex = 16384;
  return pw > 0 && ph > 0 && pw <= max_tex && ph <= max_tex;
}

// (the app's thread) A 2D shader's or mesh's write goes with the frame, between these two: `begin` takes the queue's
// lock and says whether the write may be queued; `end` lets it go and says whether it was. One that was not (the queue
// full, too large, or its layer's last write failed) is waited for by gl_sync, which does the queue's work first.
static int layer_write_begin(int32_t layer_id, int *was_work) {
  pthread_mutex_lock(&layer_op_mu);
  *was_work = mb_layer_op_has_work_after(&layer_ops, fm_published_layer_seq);
  return !mb_gpu3d_fail_has(&layer_write_fails, 0, layer_id);
}

static int layer_write_end(int st, int was_work) {
  pthread_mutex_unlock(&layer_op_mu);
  if (st != MB_LAYER_OP_OK) return 0;
  if (!was_work && !app_in_frame) mb_host_request_frame();
  return 1;
}

static int32_t layer_write_waited(int32_t layer_id, int32_t ok) {
  if (ok) {
    pthread_mutex_lock(&layer_op_mu);
    mb_gpu3d_fail_remove(&layer_write_fails, 0, layer_id);
    pthread_mutex_unlock(&layer_op_mu);
  }
  return ok;
}

int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                           const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                           int32_t flags) {
  if (shader_id <= 0 || target_layer_id <= 0 || !layer_write_fits(pw, ph)) return 0;
  MBShaderRunArgs args = {target_layer_id, pw, ph, n_uniforms, n_tex, flags, uniforms, tex_ids};
  if (one_thread) return gl_sync(8, shader_id, &args, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL);
  int was_work, st = MB_LAYER_OP_FULL;
  if (layer_write_begin(target_layer_id, &was_work))
    st = mb_layer_op_push_shader_run(&layer_ops, shader_id, target_layer_id, pw, ph, uniforms, n_uniforms, tex_ids,
                                     n_tex, flags, fm_published_layer_seq);
  if (layer_write_end(st, was_work)) return 1;
  return layer_write_waited(target_layer_id, gl_sync(8, shader_id, &args, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL));
}

int32_t mb_host_mesh_draw_batch(int32_t target_layer_id, int32_t pw, int32_t ph, int32_t clear,
                                const float *verts, int32_t n_verts,
                                const int32_t *indices, int32_t n_indices,
                                const float *cmds, int32_t n_cmds) {
  if (target_layer_id <= 0 || !layer_write_fits(pw, ph)) return 0;
  MBMeshDrawArgs args = {pw, ph, clear, n_verts, n_indices, n_cmds, verts, indices, cmds};
  if (one_thread) return gl_sync(10, target_layer_id, &args, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL);
  int was_work, st = MB_LAYER_OP_FULL;
  if (layer_write_begin(target_layer_id, &was_work))
    st = mb_layer_op_push_mesh(&layer_ops, target_layer_id, pw, ph, clear, verts, n_verts, indices, n_indices, cmds,
                               n_cmds, fm_published_layer_seq);
  if (layer_write_end(st, was_work)) return 1;
  return layer_write_waited(target_layer_id, gl_sync(10, target_layer_id, &args, 0, 0, 0, 0, 0, 0, 0, 0, 0, NULL));
}

int32_t mb_host_layer_upload_rgba(int32_t id, int32_t pw, int32_t ph, const uint8_t *rgba, int32_t len) {
  if (id <= 0 || !rgba || len <= 0 || !layer_write_fits(pw, ph) || pw > 16384 || ph > 16384) return 0;
  size_t need = (size_t)pw * 4u * (size_t)ph;
  if ((size_t)len < need) return 0;
  if (one_thread) return gl_sync(11, id, rgba, len, 0, 0, 0, 0, 0, 0, pw, ph, NULL);
  int was_work, st = MB_LAYER_OP_FULL;
  if (layer_write_begin(id, &was_work))
    st = mb_layer_op_push_upload_rgba(&layer_ops, id, pw, ph, rgba, len, fm_published_layer_seq);
  if (layer_write_end(st, was_work)) return 1;
  return layer_write_waited(id, gl_sync(11, id, rgba, len, 0, 0, 0, 0, 0, 0, pw, ph, NULL));
}

static double android_mic_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static void mb_mic_tell_android(void) {
  int32_t st = 0, seq = 0;
  pthread_mutex_lock(&g_mic_lock);
  int has = mb_mic_dsp_take_notify(&g_mic_dsp, &st, &seq);
  pthread_mutex_unlock(&g_mic_lock);
  if (has && outside_cb) outside_cb(MB_OUTSIDE_MIC, st, seq);
}

int32_t mb_host_mic_start(int32_t bands) {
  int32_t nb = mb_mic_clamp_bands(bands);
  pthread_mutex_lock(&g_mic_lock);
  g_mic_gen = (g_mic_gen >= 0x7FFFFFFE) ? 1 : (g_mic_gen + 1);
  int32_t gen = g_mic_gen;
  mb_mic_dsp_init(&g_mic_dsp, nb, 48000.0);
  mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_STARTING);
  pthread_mutex_unlock(&g_mic_lock);
  JNIEnv *env = env_();
  if (!env || !mic_cls || !m_mic_start) return 0;
  jboolean ok = (*env)->CallStaticBooleanMethod(env, mic_cls, m_mic_start, (jint)nb, (jint)gen);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    return 0;
  }
  return ok ? 1 : 0;
}

void mb_host_mic_stop(void) {
  pthread_mutex_lock(&g_mic_lock);
  g_mic_gen = (g_mic_gen >= 0x7FFFFFFE) ? 1 : (g_mic_gen + 1);
  mb_mic_dsp_set_state(&g_mic_dsp, MB_MIC_STATE_IDLE);
  g_mic_dsp.wake_pending = 0;
  pthread_mutex_unlock(&g_mic_lock);
  JNIEnv *env = env_();
  if (env && mic_cls && m_mic_stop) {
    (*env)->CallStaticVoidMethod(env, mic_cls, m_mic_stop);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  }
}

int32_t mb_host_mic_poll(double *out, int32_t max_len) {
  pthread_mutex_lock(&g_mic_lock);
  int32_t n = mb_mic_dsp_read(&g_mic_dsp, out, max_len);
  pthread_mutex_unlock(&g_mic_lock);
  return n;
}

int32_t mb_host_mic_read_pcm(uint8_t *out, int32_t max_len) {
  pthread_mutex_lock(&g_mic_lock);
  int32_t n = mb_mic_dsp_read_pcm16(&g_mic_dsp, out, max_len);
  pthread_mutex_unlock(&g_mic_lock);
  return n;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_micPcm(JNIEnv *env, jclass c, jshortArray samples, jint count,
                                                    jint sampleRate, jint gen) {
  (void)c;
  if (!samples || count <= 0) return;
  jsize arr_len = (*env)->GetArrayLength(env, samples);
  int32_t total = count < arr_len ? (int32_t)count : (int32_t)arr_len;
  double now = android_mic_now_ms();
  double sr = sampleRate > 0 ? (double)sampleRate : 48000.0;
  jshort tmp[512];
  int woke = 0;
  int32_t pos = 0;
  while (pos < total) {
    int32_t chunk = total - pos;
    if (chunk > 512) chunk = 512;
    (*env)->GetShortArrayRegion(env, samples, pos, chunk, tmp);
    if ((*env)->ExceptionCheck(env)) {
      (*env)->ExceptionClear(env);
      break;
    }
    pthread_mutex_lock(&g_mic_lock);
    if (gen == g_mic_gen && g_mic_dsp.state == MB_MIC_STATE_ACTIVE) {
      if (mb_mic_dsp_push_i16(&g_mic_dsp, (const int16_t *)tmp, chunk, 1, sr, now)) woke = 1;
    }
    pthread_mutex_unlock(&g_mic_lock);
    pos += chunk;
  }
  if (woke) mb_host_wake_now();
}

JNIEXPORT void JNICALL Java_dev_invar_Native_micState(JNIEnv *env, jclass c, jint state, jint gen) {
  (void)env;
  (void)c;
  int updated = 0;
  pthread_mutex_lock(&g_mic_lock);
  if (gen == g_mic_gen) {
    mb_mic_dsp_set_state(&g_mic_dsp, (int32_t)state);
    updated = 1;
  }
  pthread_mutex_unlock(&g_mic_lock);
  if (updated) mb_host_wake_now();
}

static void mb_tilt_tell_android(void) {
  int32_t st = 0, seq = 0;
  int has = 0;
  pthread_mutex_lock(&g_tilt_lock);
  if (g_tilt_dirty) {
    g_tilt_dirty = 0;
    st = g_tilt_state;
    seq = g_tilt_seq;
    has = 1;
  }
  pthread_mutex_unlock(&g_tilt_lock);
  if (has && outside_cb) outside_cb(MB_OUTSIDE_TILT, st, seq);
}

int32_t mb_host_tilt_start(void) {
  pthread_mutex_lock(&g_tilt_lock);
  g_tilt_gen = (g_tilt_gen >= 0x7FFFFFFE) ? 1 : (g_tilt_gen + 1);
  int32_t gen = g_tilt_gen;
  g_tilt_state = 1; // STARTING
  g_tilt_seq += 1;
  g_tilt_pitch = g_tilt_roll = g_tilt_yaw = 0.0;
  g_tilt_dirty = 0;
  pthread_mutex_unlock(&g_tilt_lock);
  JNIEnv *env = env_();
  if (!env || !tilt_cls || !m_tilt_start) {
    pthread_mutex_lock(&g_tilt_lock);
    if (gen == g_tilt_gen) {
      g_tilt_state = 4; // UNAVAILABLE
      g_tilt_seq += 1;
    }
    pthread_mutex_unlock(&g_tilt_lock);
    return 0;
  }
  jboolean ok = (*env)->CallStaticBooleanMethod(env, tilt_cls, m_tilt_start, (jint)gen);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    pthread_mutex_lock(&g_tilt_lock);
    if (gen == g_tilt_gen) {
      g_tilt_state = 4; // UNAVAILABLE
      g_tilt_seq += 1;
    }
    pthread_mutex_unlock(&g_tilt_lock);
    return 0;
  }
  return ok ? 1 : 0;
}

void mb_host_tilt_stop(void) {
  pthread_mutex_lock(&g_tilt_lock);
  g_tilt_gen = (g_tilt_gen >= 0x7FFFFFFE) ? 1 : (g_tilt_gen + 1);
  g_tilt_state = 0; // IDLE
  g_tilt_seq += 1;
  g_tilt_pitch = g_tilt_roll = g_tilt_yaw = 0.0;
  g_tilt_dirty = 0;
  pthread_mutex_unlock(&g_tilt_lock);
  JNIEnv *env = env_();
  if (env && tilt_cls && m_tilt_stop) {
    (*env)->CallStaticVoidMethod(env, tilt_cls, m_tilt_stop);
    if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  }
}

int32_t mb_host_tilt_poll(double *out, int32_t max_len) {
  if (!out || max_len < 5) return 0;
  pthread_mutex_lock(&g_tilt_lock);
  out[0] = (double)g_tilt_state;
  out[1] = (double)g_tilt_seq;
  out[2] = g_tilt_pitch;
  out[3] = g_tilt_roll;
  out[4] = g_tilt_yaw;
  pthread_mutex_unlock(&g_tilt_lock);
  return 5;
}

// MIDI 1.0 input: not offered on Android yet (no android.media.midi bridge); a clean Unavailable.
static int32_t g_midi_state = 0;  // MB_MIDI_STATE_IDLE
static int32_t g_midi_seq = 0;

int32_t mb_host_midi_start(void) {
  g_midi_state = 2;  // MB_MIDI_STATE_UNAVAILABLE
  return 0;
}

void mb_host_midi_stop(void) { g_midi_state = 0; }

char *mb_host_midi_inputs(void) {
  char *s = (char *)malloc(3);
  if (s) memcpy(s, "[]", 3);
  return s;
}

int32_t mb_host_midi_open(const char *id) {
  (void)id;
  return 0;
}

void mb_host_midi_close(int32_t handle) { (void)handle; }

int32_t mb_host_midi_poll(double *out, int32_t max_len) {
  if (!out || max_len < 4) return 0;
  out[0] = (double)g_midi_state;
  out[1] = (double)g_midi_seq;
  out[2] = 0.0;
  out[3] = 0.0;
  return 4;
}

JNIEXPORT void JNICALL Java_dev_invar_Native_tiltSample(JNIEnv *env, jclass c, jdouble pitch, jdouble roll, jdouble yaw,
                                                        jint gen) {
  (void)env;
  (void)c;
  int wake = 0;
  pthread_mutex_lock(&g_tilt_lock);
  if (gen == g_tilt_gen) {
    g_tilt_state = 2; // ACTIVE
    g_tilt_pitch = pitch;
    g_tilt_roll = roll;
    g_tilt_yaw = yaw;
    g_tilt_seq += 1;
    g_tilt_dirty = 1;
    wake = 1;
  }
  pthread_mutex_unlock(&g_tilt_lock);
  if (wake) mb_host_wake_now();
}

JNIEXPORT void JNICALL Java_dev_invar_Native_tiltState(JNIEnv *env, jclass c, jint state, jint gen) {
  (void)env;
  (void)c;
  int wake = 0;
  pthread_mutex_lock(&g_tilt_lock);
  if (gen == g_tilt_gen) {
    g_tilt_state = (int32_t)state;
    g_tilt_seq += 1;
    g_tilt_dirty = 1;
    wake = 1;
  }
  pthread_mutex_unlock(&g_tilt_lock);
  if (wake) mb_host_wake_now();
}

void mb_host_wake_now(void) {
  if (atomic_load_explicit(&drive_active, memory_order_acquire)) drive_stop();
  if (!vm || !host_cls || !m_request_frame) return;
  JNIEnv *env = NULL;
  int attached = 0;
  if ((*vm)->GetEnv(vm, (void **)&env, JNI_VERSION_1_6) != JNI_OK) {
    if ((*vm)->AttachCurrentThread(vm, &env, NULL) != JNI_OK) return;
    attached = 1;
  }
  (*env)->CallStaticVoidMethod(env, host_cls, m_request_frame);
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  if (attached) (*vm)->DetachCurrentThread(vm);
}

void mb_host_set_window_close(int32_t (*f)(int32_t)) { (void)f; }
void mb_host_set_before_quit(int32_t (*f)(void)) { (void)f; }
void mb_host_window_center(void) {}
void mb_host_window_hide(void) {}
void mb_host_window_set_frame(int32_t wid, double x, double y, double w, double h) {
  (void)wid; (void)x; (void)y; (void)w; (void)h;
}
void mb_host_window_set_visible(int32_t wid, int32_t visible) { (void)wid; (void)visible; }
int32_t mb_host_screen_work_area(int32_t wid, double *out4) {
  (void)wid; (void)out4;
  return 0;
}
int32_t mb_host_screen_full_bounds(int32_t wid, double *out4) {
  (void)wid; (void)out4;
  return 0;
}
void mb_host_window_set_level(int32_t wid, int32_t level) { (void)wid; (void)level; }
void mb_host_window_set_ignores_mouse(int32_t wid, int32_t ignores) { (void)wid; (void)ignores; }
// Excludes the primary Activity window (wid == 0) from screen capture and screenshots via FLAG_SECURE.
int32_t mb_host_window_set_exclude_from_capture(int32_t wid, int32_t exclude) {
  if (wid != 0) return 0;
  JNIEnv *env = vm && host_cls && m_window_set_exclude_from_capture ? post_env() : NULL;
  if (!env) return 0;
  jboolean ok = (*env)->CallStaticBooleanMethod(
      env, host_cls, m_window_set_exclude_from_capture, (jint)wid, exclude ? JNI_TRUE : JNI_FALSE);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    return 0;
  }
  return ok ? 1 : 0;
}

// What the app is and where it keeps its data (@hostapi.data_root, preferred_languages, web_view_available,
// app_version_string): Host.java's answers, strings handed on malloc'd, UTF-8 (host_native.pion frees them). Asked from
// any thread, a ui::Worker's among them: post_env attaches one the VM does not know (let go of as it ends).
static char *android_host_string(jmethodID m) {
  JNIEnv *env = vm && host_cls && m ? post_env() : NULL;
  if (!env) return strdup("");
  char *out = NULL;
  jstring s = (jstring)(*env)->CallStaticObjectMethod(env, host_cls, m);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    if (s) (*env)->DeleteLocalRef(env, s);
    s = NULL;
  }
  if (s) {
    const char *u = (*env)->GetStringUTFChars(env, s, NULL);
    out = u ? strdup(u) : NULL;
    if (u) (*env)->ReleaseStringUTFChars(env, s, u);
    (*env)->DeleteLocalRef(env, s);
  }
  return out ? out : strdup("");
}

// The app's files folder (Context.getFilesDir).
char *mb_host_data_root(void) { return android_host_string(m_info_data_root); }

// NewStringUTF takes modified UTF-8. Pass ordinary UTF-8 intact, including NUL and supplementary characters.
static jbyteArray collation_bytes(JNIEnv *env, const char *s, int64_t len) {
  if (len > INT32_MAX) return NULL;
  jbyteArray bytes = (*env)->NewByteArray(env, (jsize)len);
  if (bytes && len) (*env)->SetByteArrayRegion(env, bytes, 0, (jsize)len, (const jbyte *)s);
  return (*env)->ExceptionCheck(env) ? NULL : bytes;
}

int32_t mb_host_locale_compare(const char *a, int64_t al, const char *b, int64_t bl,
                               const char *locale, int64_t len) {
  JNIEnv *env = vm && host_cls && m_locale_compare ? post_env() : NULL;
  if (env && (*env)->PushLocalFrame(env, 3) == 0) {
    jbyteArray sa = collation_bytes(env, a, al);
    jbyteArray sb = sa ? collation_bytes(env, b, bl) : NULL;
    jbyteArray tag = sb ? collation_bytes(env, locale, len) : NULL;
    jint order = tag ? (*env)->CallStaticIntMethod(env, host_cls, m_locale_compare, sa, sb, tag) : 0;
    int ok = tag && !(*env)->ExceptionCheck(env);
    (*env)->PopLocalFrame(env, NULL);
    if (ok) return (order > 0) - (order < 0);
  }
  if (env && (*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  return mb_locale_bytes(a, al, b, bl);
}

// The person's languages (LocaleList's, as the system's settings have them), as BCP-47 tags one a line.
char *mb_host_preferred_languages(void) {
  char *said = android_host_string(m_info_languages);
  char list[MB_LOCALE_LIST_MOST] = "";
  if (said) mb_locale_list_add_all(list, sizeof list, said, ",");
  free(said);
  return strdup(list);
}

// A system WebView package there (WebView.getCurrentWebViewPackage), looked for once.
int32_t mb_host_web_view_available(void) {
  JNIEnv *env = vm && host_cls && m_info_web_view ? post_env() : NULL;
  if (!env) return 0;
  jboolean here = (*env)->CallStaticBooleanMethod(env, host_cls, m_info_web_view);
  if ((*env)->ExceptionCheck(env)) {
    (*env)->ExceptionClear(env);
    here = JNI_FALSE;
  }
  return here ? 1 : 0;
}

// The version people read (PackageInfo.versionName), "" where the package says none.
char *mb_host_app_version_string(void) { return android_host_string(m_info_version_name); }
void mb_host_window_set_hit_rects(int32_t wid, const double *rects, int32_t count) {
  (void)wid; (void)rects; (void)count;
}
int32_t mb_host_display_capture(int32_t wid, int32_t layer_id, int32_t max_dim) {
  (void)wid; (void)layer_id; (void)max_dim;
  return 0;
}
int32_t mb_host_screen_work_area_at_cursor(double *out4) {
  (void)out4;
  return 0;
}
int32_t mb_host_screen_full_bounds_at_cursor(double *out4) {
  (void)out4;
  return 0;
}
int32_t mb_host_display_capture_at_cursor(int32_t layer_id, int32_t max_dim) {
  (void)layer_id; (void)max_dim;
  return 0;
}
void mb_host_set_dock_visible(int32_t visible) { (void)visible; }
void mb_host_set_hide_to_tray(int32_t enabled) { (void)enabled; }
int32_t mb_host_permission_status(int32_t kind, moonbit_string_t target) {
  (void)kind;
  (void)target;
  return 0;
}
int32_t mb_host_permission_request(int32_t kind, moonbit_string_t target) {
  (void)kind;
  (void)target;
  return 0;
}
int32_t mb_host_permission_open_settings(int32_t kind) {
  (void)kind;
  return 0;
}
int32_t mb_host_browser_set_cookies(moonbit_string_t partition, int32_t persistent, moonbit_string_t json) {
  (void)partition;
  (void)persistent;
  (void)json;
  return 0;
}
int32_t mb_host_browser_caps(void) { return 128 | 256 | 512; }
void mb_host_set_browser_popup(mb_browser_popup_fn f) { (void)f; }  // (no popups here)
int32_t mb_host_browser_get_cookies(moonbit_string_t partition, int32_t persistent) {
  (void)partition;
  (void)persistent;
  return 0;
}
int32_t mb_host_browser_cookies_for_url_supported(void) { return 0; }
int32_t mb_host_browser_get_cookies_for_url(moonbit_string_t partition, int32_t persistent, moonbit_string_t url) {
  (void)partition;
  (void)persistent;
  (void)url;
  return 0;
}
int32_t mb_host_browser_delete_cookies(moonbit_string_t partition, int32_t persistent, moonbit_string_t json) {
  (void)partition;
  (void)persistent;
  (void)json;
  return 0;
}
int32_t mb_host_browser_set_cookies_async(moonbit_string_t partition, int32_t persistent, int32_t skip_existing, moonbit_string_t json) {
  (void)partition;
  (void)persistent;
  (void)skip_existing;
  (void)json;
  return 0;
}

void mb_images_upload(void) {
  JNIEnv *env = env_();
  if (env && images_cls && m_img_pump) (*env)->CallStaticVoidMethod(env, images_cls, m_img_pump);
}

void mb_render_present(float *buf, int32_t count, double r, double g, double b) {
  mb_host_present(buf, count, r, g, b);
}

// ---- the glyph atlases' pages (atlas_pages.h) ----
int mb_atlas_pages_said;
void mb_render_set_atlas_max_pages(int n) { mb_atlas_pages_said = n > 0 ? n : 0; }

// the pages each atlas has for what is put from now on (the app's thread's: MBText's ops say it to the GL thread), and
// pages the GL thread failed to make, as the app's thread last saw them
static int atlas_told[2] = {1, 1};
static atomic_int atlas_lost;
static int atlas_lost_seen;

// (the app's thread, MBText.reset: a GL context made anew, its atlases one page each; told now, before anything is put
// for it, so nothing the app's thread said of the old context stands)
JNIEXPORT void JNICALL Java_dev_invar_Native_atlasReset(JNIEnv *env, jclass c) {
  (void)env;
  (void)c;
  atlas_told[0] = atlas_told[1] = 1;
  atlas_lost_seen = atomic_load(&atlas_lost);
}

// Synchronize the page counts even for a failed batch that FrameMail accepts in degraded mode.
static void atlas_told_sync(void) {
  int lost = atomic_load(&atlas_lost);
  if (lost != atlas_lost_seen) {
    atlas_lost_seen = lost;
    atlas_told[0] = gl_atlas_have[0];
    atlas_told[1] = gl_atlas_have[1];
  }
}

// FrameMail spends one retry per failure, plus one for each new lower limit. Keep generation
// changes in step with those retries, not the number of failed uploads or app-thread polls.
JNIEXPORT void JNICALL Java_dev_invar_Native_atlasRetry(JNIEnv *env, jclass c) {
  (void)env;
  (void)c;
  atomic_fetch_add(&atlas_lost_bumps, 1);
}

int32_t mb_host_atlas_pages_most(int32_t colour) {
  atlas_told_sync();
  return gl_atlas_most(colour);
}

int32_t mb_host_atlas_pages_now(int32_t colour) {
  atlas_told_sync();
  return atlas_told[colour ? 1 : 0];
}

int32_t mb_host_atlas_initial_size(int32_t colour) { return gl_atlas_initial_side(colour); }

// The atlas `colour` made `n` pages for what is put after this: an op among the glyphs MBText keeps for the GL thread,
// in order with them (MBText.atlasPages: given back, handed over at once though no frame is drawn).
int32_t mb_host_atlas_pages(int32_t colour, int32_t n) {
  int c = colour ? 1 : 0;
  atlas_told_sync();
  if (n == atlas_told[c]) return 1;
  if (n < 1 || n > mb_host_atlas_pages_most(colour)) return 0;
  int fewer = n < atlas_told[c];
  atlas_told[c] = n;
  JNIEnv *env = env_();
  (*env)->CallStaticVoidMethod(env, text_cls, m_atlas_pages, c ? JNI_TRUE : JNI_FALSE, (jint)n,
                               fewer ? JNI_TRUE : JNI_FALSE);
  return 1;
}

// Keep the deferred trim and any earlier OOM. Text already asks once for a new frame, so don't also
// arm the solid-glass timer for an atlas that may never fit.
static jboolean atlas_upload_failed(int prior_oom, int lowered) {
  gl_oom_seen = prior_oom;
  atlas_lowered |= lowered;
  atomic_fetch_add(&atlas_lost, 1);
  return JNI_FALSE;
}

JNIEXPORT jboolean JNICALL Java_dev_invar_Native_atlasPrepareUpload(JNIEnv *env, jclass cls, jboolean colour,
                                                                    jint x, jint y, jint w, jint h) {
  (void)env;
  (void)cls;
  int prior_oom = gl_oom_seen, side = gl_atlas_side_for(colour);
  if (!gl_atlas_prepare_upload(colour, x, y, w, h))
    return atlas_upload_failed(prior_oom, gl_atlas_side_for(colour) < side);
  gl_atlas_plots_mark(!!colour, y / side, x, y % side, w, h);
  return JNI_TRUE;
}

// (GL thread, MBText.upload) the atlas made `n` pages: false where there was no memory for them.
JNIEXPORT jboolean JNICALL Java_dev_invar_Native_atlasPages(JNIEnv *env, jclass c, jboolean colour, jint n) {
  (void)env;
  (void)c;
  int prior_oom = gl_oom_seen, side = gl_atlas_side_for(colour), most = gl_atlas_most(colour);
  if (gl_atlas_pages(colour ? 1 : 0, n)) return JNI_TRUE;
  return atlas_upload_failed(prior_oom, gl_atlas_side_for(colour) < side || gl_atlas_most(colour) < most);
}

JNIEXPORT jboolean JNICALL Java_dev_invar_Native_atlasLowered(JNIEnv *env, jclass c, jboolean consume) {
  (void)env;
  (void)c;
  int lowered = atlas_lowered;
  if (consume) atlas_lowered = 0;
  return lowered ? JNI_TRUE : JNI_FALSE;
}

// (GL thread, MBText.upload) how many pages the atlas has: a glyph on a page past them is not put.
JNIEXPORT jint JNICALL Java_dev_invar_Native_atlasPagesHave(JNIEnv *env, jclass c, jboolean colour) {
  (void)env;
  (void)c;
  return gl_atlas_have[colour ? 1 : 0];
}

// (GL thread, MBText.upload) the active page side of the atlas texture array.
JNIEXPORT jint JNICALL Java_dev_invar_Native_atlasSide(JNIEnv *env, jclass c, jboolean colour) {
  (void)env;
  (void)c;
  return gl_atlas_side_for(colour ? 1 : 0);
}

// How many pages each atlas's texture has (for tests: what the GL thread's ops left).
int32_t mb_render_atlas_pages_held(int32_t colour) { return gl_atlas_have[colour ? 1 : 0]; }
