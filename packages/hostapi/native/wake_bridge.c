// Lock-free, zero-RC, cross-OS-thread native bridges for invar/hostapi
// (runloop wake, host log, host-held picked file read/release, the system's idle seconds, and text shaped off the
// app's thread).
// Compatible with C11 (Clang/GCC on macOS, iOS, Linux, Android) and MSVC (Windows).
// (POSIX's clocks and threads named under a strict -std=c11, for the prewarm shaper thread below)
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
// (no header of another package, `invar audit` E027: pionc would then key this file's object by its absolute path, which
// holds Invar's commit where Invar is a git dependency, so an app that moves its pin would run every test again)

typedef void (*invar_hostapi_wake_fn)(void);
typedef void (*invar_hostapi_log_fn)(const char *s, int64_t len);
typedef int (*invar_hostapi_pk_read_fn)(
    int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len);
typedef void (*invar_hostapi_pk_release_fn)(int32_t file);
typedef int32_t (*invar_hostapi_kp_begin_fn)(
    const char *name, int64_t name_len, const char *mime, int64_t mime_len, int32_t way);
typedef int32_t (*invar_hostapi_kp_append_fn)(int32_t id, const uint8_t *data, int64_t len);
typedef void (*invar_hostapi_kp_finish_fn)(int32_t id);
typedef int32_t (*invar_hostapi_kp_state_fn)(int32_t id);
typedef char *(*invar_hostapi_kp_where_fn)(int32_t id, size_t *out_len);
typedef void (*invar_hostapi_kp_end_fn)(int32_t id);
typedef double (*invar_hostapi_idle_fn)(void);
// (text shaped off the app's thread, hostapi::shape_detached: UTF-8 in, clusters out, -1 for a generation gone)
typedef int32_t (*invar_hostapi_shape_fn)(const char *utf8, int64_t len, double size, int32_t weight, int32_t style,
                                          double *out, int32_t out_cap, int32_t expected_gen);

// (a reading of the seconds since the system's last input: a finite non-negative number, else -1)
static double idle_said(double s) { return (s == s && s >= 0.0 && s < 1e300) ? s : -1.0; }

#if defined(_MSC_VER) && !defined(__clang__)
#include <windows.h>

static void *volatile g_native_wake_fn = NULL;
static void *volatile g_native_log_fn = NULL;
static void *volatile g_native_pk_read_fn = NULL;
static void *volatile g_native_pk_release_fn = NULL;
static void *volatile g_native_kp_begin_fn = NULL;
static void *volatile g_native_kp_append_fn = NULL;
static void *volatile g_native_kp_finish_fn = NULL;
static void *volatile g_native_kp_state_fn = NULL;
static void *volatile g_native_kp_where_fn = NULL;
static void *volatile g_native_kp_end_fn = NULL;
static void *volatile g_native_idle_fn = NULL;
static void *volatile g_native_capture_prewarm_fn = NULL;
static void *volatile g_native_shape_fn = NULL;
static void *volatile g_native_glyph_ink_bbox_fn = NULL;
static volatile LONG g_test_shape_gen = 0;
static volatile LONG64 g_test_shape_hits = 0;
static int32_t test_shape_gen(void) { return (int32_t)InterlockedCompareExchange(&g_test_shape_gen, 0, 0); }
static void test_shape_gen_set(int32_t g) { InterlockedExchange(&g_test_shape_gen, (LONG)g); }
static void test_shape_hit(void) { InterlockedIncrement64(&g_test_shape_hits); }
static int64_t test_shape_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_shape_hits, 0, 0); }
static void test_shape_hits_reset(void) { InterlockedExchange64(&g_test_shape_hits, 0); }

static volatile LONG64 g_test_wake_hits = 0;
static volatile LONG64 g_test_capture_prewarm_hits = 0;
static volatile LONG64 g_test_log_hits = 0;
static volatile LONG64 g_test_log_bytes = 0;
static volatile LONG64 g_test_pk_read_hits = 0;
static volatile LONG64 g_test_pk_release_hits = 0;
static volatile LONG64 g_test_kp_begin_hits = 0;
static volatile LONG64 g_test_kp_append_bytes = 0;
static volatile LONG64 g_test_kp_finish_hits = 0;
static volatile LONG64 g_test_kp_end_hits = 0;
static __declspec(thread) int32_t g_render_wake_depth = 0;

void invar_hostapi_render_wake_enter(void) { g_render_wake_depth++; }
void invar_hostapi_render_wake_leave(void) {
  if (g_render_wake_depth > 0) g_render_wake_depth--;
}
int32_t invar_hostapi_in_render_wake(void) { return g_render_wake_depth > 0 ? 1 : 0; }

void invar_hostapi_set_native_wake(void *fn_ptr) {
  InterlockedExchangePointer(&g_native_wake_fn, fn_ptr);
}

void *invar_hostapi_get_native_wake(void) {
  return InterlockedCompareExchangePointer(&g_native_wake_fn, NULL, NULL);
}

void invar_hostapi_call_native_wake(void) {
  void *p = InterlockedCompareExchangePointer(&g_native_wake_fn, NULL, NULL);
  if (p) {
    invar_hostapi_wake_fn fn = (invar_hostapi_wake_fn)(uintptr_t)p;
    fn();
  }
}

void invar_hostapi_set_native_log(void *fn_ptr) {
  InterlockedExchangePointer(&g_native_log_fn, fn_ptr);
}

void *invar_hostapi_get_native_log(void) {
  return InterlockedCompareExchangePointer(&g_native_log_fn, NULL, NULL);
}

int32_t invar_hostapi_call_native_log(const char *s, int64_t len) {
  void *p = InterlockedCompareExchangePointer(&g_native_log_fn, NULL, NULL);
  if (!p) return 0;
  invar_hostapi_log_fn fn = (invar_hostapi_log_fn)(uintptr_t)p;
  fn(s, len);
  return 1;
}

void invar_hostapi_set_native_picked(void *read_fn, void *release_fn) {
  InterlockedExchangePointer(&g_native_pk_read_fn, read_fn);
  InterlockedExchangePointer(&g_native_pk_release_fn, release_fn);
}

void *invar_hostapi_get_native_pk_read(void) {
  return InterlockedCompareExchangePointer(&g_native_pk_read_fn, NULL, NULL);
}

void *invar_hostapi_get_native_pk_release(void) {
  return InterlockedCompareExchangePointer(&g_native_pk_release_fn, NULL, NULL);
}

void *invar_hostapi_call_native_pk_read(
    int32_t file, int64_t start, int64_t end, int32_t *out_meta) {
  if (out_meta) {
    out_meta[0] = 1;
    out_meta[1] = 0;
  }
  void *p = InterlockedCompareExchangePointer(&g_native_pk_read_fn, NULL, NULL);
  if (!p) return NULL;
  invar_hostapi_pk_read_fn fn = (invar_hostapi_pk_read_fn)(uintptr_t)p;
  uint8_t *buf = NULL;
  size_t len = 0;
  if (fn(file, start, end, &buf, &len) != 0 || len > (size_t)INT32_MAX) {
    free(buf);
    if (out_meta) {
      out_meta[0] = -1;
      out_meta[1] = 0;
    }
    return NULL;
  }
  if (len == 0) {
    free(buf);
    if (out_meta) {
      out_meta[0] = 0;
      out_meta[1] = 0;
    }
    return NULL;
  }
  if (!buf) {
    if (out_meta) {
      out_meta[0] = -1;
      out_meta[1] = 0;
    }
    return NULL;
  }
  if (out_meta) {
    out_meta[0] = 0;
    out_meta[1] = (int32_t)len;
  }
  return (void *)buf;
}

void invar_hostapi_free_buf(void *p) { free(p); }

int32_t invar_hostapi_call_native_pk_release(int32_t file) {
  void *p = InterlockedCompareExchangePointer(&g_native_pk_release_fn, NULL, NULL);
  if (!p) return 0;
  invar_hostapi_pk_release_fn fn = (invar_hostapi_pk_release_fn)(uintptr_t)p;
  fn(file);
  return 1;
}

void invar_hostapi_set_native_keep(
    void *begin_fn, void *append_fn, void *finish_fn,
    void *state_fn, void *where_fn, void *end_fn) {
  InterlockedExchangePointer(&g_native_kp_begin_fn, begin_fn);
  InterlockedExchangePointer(&g_native_kp_append_fn, append_fn);
  InterlockedExchangePointer(&g_native_kp_finish_fn, finish_fn);
  InterlockedExchangePointer(&g_native_kp_state_fn, state_fn);
  InterlockedExchangePointer(&g_native_kp_where_fn, where_fn);
  InterlockedExchangePointer(&g_native_kp_end_fn, end_fn);
}

void *invar_hostapi_get_native_kp_begin(void) { return InterlockedCompareExchangePointer(&g_native_kp_begin_fn, NULL, NULL); }
void *invar_hostapi_get_native_kp_append(void) { return InterlockedCompareExchangePointer(&g_native_kp_append_fn, NULL, NULL); }
void *invar_hostapi_get_native_kp_finish(void) { return InterlockedCompareExchangePointer(&g_native_kp_finish_fn, NULL, NULL); }
void *invar_hostapi_get_native_kp_state(void) { return InterlockedCompareExchangePointer(&g_native_kp_state_fn, NULL, NULL); }
void *invar_hostapi_get_native_kp_where(void) { return InterlockedCompareExchangePointer(&g_native_kp_where_fn, NULL, NULL); }
void *invar_hostapi_get_native_kp_end(void) { return InterlockedCompareExchangePointer(&g_native_kp_end_fn, NULL, NULL); }

int32_t invar_hostapi_call_native_kp_begin(
    const char *name, int64_t name_len, const char *mime, int64_t mime_len, int32_t way, int32_t *handled) {
  void *p = InterlockedCompareExchangePointer(&g_native_kp_begin_fn, NULL, NULL);
  if (!p) {
    if (handled) *handled = 0;
    return 0;
  }
  if (handled) *handled = 1;
  invar_hostapi_kp_begin_fn fn = (invar_hostapi_kp_begin_fn)(uintptr_t)p;
  return fn(name, name_len, mime, mime_len, way);
}

int32_t invar_hostapi_call_native_kp_append(int32_t id, const uint8_t *data, int64_t len, int32_t *handled) {
  void *p = InterlockedCompareExchangePointer(&g_native_kp_append_fn, NULL, NULL);
  if (!p) {
    if (handled) *handled = 0;
    return 0;
  }
  if (handled) *handled = 1;
  invar_hostapi_kp_append_fn fn = (invar_hostapi_kp_append_fn)(uintptr_t)p;
  return fn(id, data, len);
}

int32_t invar_hostapi_call_native_kp_finish(int32_t id) {
  void *p = InterlockedCompareExchangePointer(&g_native_kp_finish_fn, NULL, NULL);
  if (!p) return 0;
  invar_hostapi_kp_finish_fn fn = (invar_hostapi_kp_finish_fn)(uintptr_t)p;
  fn(id);
  return 1;
}

int32_t invar_hostapi_call_native_kp_state(int32_t id, int32_t *handled) {
  void *p = InterlockedCompareExchangePointer(&g_native_kp_state_fn, NULL, NULL);
  if (!p) {
    if (handled) *handled = 0;
    return -1;
  }
  if (handled) *handled = 1;
  invar_hostapi_kp_state_fn fn = (invar_hostapi_kp_state_fn)(uintptr_t)p;
  return fn(id);
}

void *invar_hostapi_call_native_kp_where(int32_t id, int32_t *out_meta) {
  if (out_meta) {
    out_meta[0] = 1;
    out_meta[1] = 0;
  }
  void *p = InterlockedCompareExchangePointer(&g_native_kp_where_fn, NULL, NULL);
  if (!p) return NULL;
  invar_hostapi_kp_where_fn fn = (invar_hostapi_kp_where_fn)(uintptr_t)p;
  size_t len = 0;
  char *buf = fn(id, &len);
  if (!buf || len == 0 || len > (size_t)INT32_MAX) {
    free(buf);
    if (out_meta) {
      out_meta[0] = 0;
      out_meta[1] = 0;
    }
    return NULL;
  }
  if (out_meta) {
    out_meta[0] = 0;
    out_meta[1] = (int32_t)len;
  }
  return (void *)buf;
}

int32_t invar_hostapi_call_native_kp_end(int32_t id) {
  void *p = InterlockedCompareExchangePointer(&g_native_kp_end_fn, NULL, NULL);
  if (!p) return 0;
  invar_hostapi_kp_end_fn fn = (invar_hostapi_kp_end_fn)(uintptr_t)p;
  fn(id);
  return 1;
}

void invar_hostapi_set_native_idle(void *fn_ptr) {
  InterlockedExchangePointer(&g_native_idle_fn, fn_ptr);
}

void *invar_hostapi_get_native_idle(void) {
  return InterlockedCompareExchangePointer(&g_native_idle_fn, NULL, NULL);
}

double invar_hostapi_call_native_idle(void) {
  void *p = InterlockedCompareExchangePointer(&g_native_idle_fn, NULL, NULL);
  if (!p) return -1.0;
  invar_hostapi_idle_fn fn = (invar_hostapi_idle_fn)(uintptr_t)p;
  return idle_said(fn());
}

void invar_hostapi_set_native_capture_prewarm(void *fn_ptr) {
  InterlockedExchangePointer(&g_native_capture_prewarm_fn, fn_ptr);
}

void *invar_hostapi_get_native_capture_prewarm(void) {
  return InterlockedCompareExchangePointer(&g_native_capture_prewarm_fn, NULL, NULL);
}

void invar_hostapi_call_native_capture_prewarm(void) {
  void *p = InterlockedCompareExchangePointer(&g_native_capture_prewarm_fn, NULL, NULL);
  if (!p) return;
  invar_hostapi_wake_fn fn = (invar_hostapi_wake_fn)(uintptr_t)p;
  fn();
}

void invar_hostapi_set_native_shape(void *fn_ptr) {
  InterlockedExchangePointer(&g_native_shape_fn, fn_ptr);
}

void *invar_hostapi_get_native_shape(void) {
  return InterlockedCompareExchangePointer(&g_native_shape_fn, NULL, NULL);
}

int32_t invar_hostapi_call_native_shape(const char *utf8, int64_t len, double size, int32_t weight, int32_t style,
                                        double *out, int32_t out_cap, int32_t expected_gen) {
  void *p = InterlockedCompareExchangePointer(&g_native_shape_fn, NULL, NULL);
  if (!p || !out || out_cap < 4) return -1;
  invar_hostapi_shape_fn fn = (invar_hostapi_shape_fn)(uintptr_t)p;
  return fn(utf8, len, size, weight, style, out, out_cap, expected_gen);
}

void invar_hostapi_set_native_glyph_ink_bbox(void *fn_ptr) {
  InterlockedExchangePointer(&g_native_glyph_ink_bbox_fn, fn_ptr);
}

void *invar_hostapi_get_native_glyph_ink_bbox(void) {
  return InterlockedCompareExchangePointer(&g_native_glyph_ink_bbox_fn, NULL, NULL);
}

int32_t invar_hostapi_call_native_glyph_ink_bbox(const char *utf8, int64_t len, double size, int32_t weight, int32_t style,
                                        double *out, int32_t out_cap, int32_t expected_gen) {
  void *p = InterlockedCompareExchangePointer(&g_native_glyph_ink_bbox_fn, NULL, NULL);
  if (!p || !out || out_cap < 7) return -1;
  invar_hostapi_shape_fn fn = (invar_hostapi_shape_fn)(uintptr_t)p;
  return fn(utf8, len, size, weight, style, out, out_cap, expected_gen);
}

void invar_hostapi_test_wake_cb(void) { InterlockedIncrement64(&g_test_wake_hits); }
void *invar_hostapi_test_wake_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_wake_cb; }
int64_t invar_hostapi_test_wake_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_wake_hits, 0, 0); }
void invar_hostapi_test_wake_reset(void) { InterlockedExchange64(&g_test_wake_hits, 0); }

void invar_hostapi_test_capture_prewarm_cb(void) { InterlockedIncrement64(&g_test_capture_prewarm_hits); }
void *invar_hostapi_test_capture_prewarm_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_capture_prewarm_cb; }
int64_t invar_hostapi_test_capture_prewarm_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_capture_prewarm_hits, 0, 0); }
void invar_hostapi_test_capture_prewarm_reset(void) { InterlockedExchange64(&g_test_capture_prewarm_hits, 0); }

void invar_hostapi_test_log_cb(const char *s, int64_t len) {
  (void)s;
  InterlockedIncrement64(&g_test_log_hits);
  if (len > 0) InterlockedExchangeAdd64(&g_test_log_bytes, (LONG64)len);
}
void *invar_hostapi_test_log_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_log_cb; }
int64_t invar_hostapi_test_log_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_log_hits, 0, 0); }
int64_t invar_hostapi_test_log_bytes(void) { return (int64_t)InterlockedCompareExchange64(&g_test_log_bytes, 0, 0); }
void invar_hostapi_test_log_reset(void) {
  InterlockedExchange64(&g_test_log_hits, 0);
  InterlockedExchange64(&g_test_log_bytes, 0);
}

int invar_hostapi_test_pk_read_cb(
    int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len) {
  static const char kPayload[] = "abcdefghij";
  InterlockedIncrement64(&g_test_pk_read_hits);
  if (file != 77 || start < 0 || end < start || !out || !out_len) return -1;
  int64_t n = 10;
  int64_t lo = start >= n ? n : start;
  int64_t hi = end > n ? n : end;
  size_t len = (size_t)(hi - lo);
  if (len == 0) {
    *out = NULL;
    *out_len = 0;
    return 0;
  }
  uint8_t *buf = (uint8_t *)malloc(len);
  if (!buf) return -1;
  memcpy(buf, kPayload + lo, len);
  *out = buf;
  *out_len = len;
  return 0;
}
void invar_hostapi_test_pk_release_cb(int32_t file) {
  if (file > 0) InterlockedIncrement64(&g_test_pk_release_hits);
}
void *invar_hostapi_test_pk_read_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_pk_read_cb; }
void *invar_hostapi_test_pk_release_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_pk_release_cb; }
int64_t invar_hostapi_test_pk_read_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_pk_read_hits, 0, 0); }
int64_t invar_hostapi_test_pk_release_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_pk_release_hits, 0, 0); }
void invar_hostapi_test_pk_reset(void) {
  InterlockedExchange64(&g_test_pk_read_hits, 0);
  InterlockedExchange64(&g_test_pk_release_hits, 0);
}

static int32_t invar_hostapi_test_kp_begin_cb(
    const char *name, int64_t name_len, const char *mime, int64_t mime_len, int32_t way) {
  (void)name; (void)mime; (void)mime_len; (void)way;
  if (name_len <= 0) return 0;
  return (int32_t)InterlockedIncrement64(&g_test_kp_begin_hits) + 100;
}
static int32_t invar_hostapi_test_kp_append_cb(int32_t id, const uint8_t *data, int64_t len) {
  (void)data;
  if (id <= 100 || len < 0) return 0;
  InterlockedExchangeAdd64(&g_test_kp_append_bytes, len);
  return 1;
}
static void invar_hostapi_test_kp_finish_cb(int32_t id) {
  if (id > 100) InterlockedIncrement64(&g_test_kp_finish_hits);
}
static int32_t invar_hostapi_test_kp_state_cb(int32_t id) { return id > 100 ? 1 : -1; }
static char *invar_hostapi_test_kp_where_cb(int32_t id, size_t *out_len) {
  static const char kWhere[] = "/tmp/kept-native.bin";
  if (id <= 100 || !out_len) return NULL;
  size_t n = sizeof(kWhere) - 1;
  char *buf = (char *)malloc(n);
  if (!buf) return NULL;
  memcpy(buf, kWhere, n);
  *out_len = n;
  return buf;
}
static void invar_hostapi_test_kp_end_cb(int32_t id) {
  if (id > 100) InterlockedIncrement64(&g_test_kp_end_hits);
}
void *invar_hostapi_test_kp_begin_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_begin_cb; }
void *invar_hostapi_test_kp_append_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_append_cb; }
void *invar_hostapi_test_kp_finish_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_finish_cb; }
void *invar_hostapi_test_kp_state_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_state_cb; }
void *invar_hostapi_test_kp_where_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_where_cb; }
void *invar_hostapi_test_kp_end_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_end_cb; }
int64_t invar_hostapi_test_kp_begin_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_kp_begin_hits, 0, 0); }
int64_t invar_hostapi_test_kp_append_bytes(void) { return (int64_t)InterlockedCompareExchange64(&g_test_kp_append_bytes, 0, 0); }
int64_t invar_hostapi_test_kp_finish_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_kp_finish_hits, 0, 0); }
int64_t invar_hostapi_test_kp_end_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_kp_end_hits, 0, 0); }
void invar_hostapi_test_kp_reset(void) {
  InterlockedExchange64(&g_test_kp_begin_hits, 0);
  InterlockedExchange64(&g_test_kp_append_bytes, 0);
  InterlockedExchange64(&g_test_kp_finish_hits, 0);
  InterlockedExchange64(&g_test_kp_end_hits, 0);
}

#else
#include <stdatomic.h>

static _Atomic(uintptr_t) g_native_wake_fn = 0;
static _Atomic(uintptr_t) g_native_log_fn = 0;
static _Atomic(uintptr_t) g_native_pk_read_fn = 0;
static _Atomic(uintptr_t) g_native_pk_release_fn = 0;
static _Atomic(uintptr_t) g_native_kp_begin_fn = 0;
static _Atomic(uintptr_t) g_native_kp_append_fn = 0;
static _Atomic(uintptr_t) g_native_kp_finish_fn = 0;
static _Atomic(uintptr_t) g_native_kp_state_fn = 0;
static _Atomic(uintptr_t) g_native_kp_where_fn = 0;
static _Atomic(uintptr_t) g_native_kp_end_fn = 0;
static _Atomic(uintptr_t) g_native_idle_fn = 0;
static _Atomic(uintptr_t) g_native_capture_prewarm_fn = 0;
static _Atomic(uintptr_t) g_native_shape_fn = 0;
static _Atomic(uintptr_t) g_native_glyph_ink_bbox_fn = 0;
static _Atomic(int32_t) g_test_shape_gen = 0;
static _Atomic(int64_t) g_test_shape_hits = 0;
static int32_t test_shape_gen(void) { return atomic_load_explicit(&g_test_shape_gen, memory_order_acquire); }
static void test_shape_gen_set(int32_t g) { atomic_store_explicit(&g_test_shape_gen, g, memory_order_release); }
static void test_shape_hit(void) { atomic_fetch_add_explicit(&g_test_shape_hits, 1, memory_order_acq_rel); }
static int64_t test_shape_hits(void) { return atomic_load_explicit(&g_test_shape_hits, memory_order_acquire); }
static void test_shape_hits_reset(void) { atomic_store_explicit(&g_test_shape_hits, 0, memory_order_release); }

static _Atomic(int64_t) g_test_wake_hits = 0;
static _Atomic(int64_t) g_test_capture_prewarm_hits = 0;
static _Atomic(int64_t) g_test_log_hits = 0;
static _Atomic(int64_t) g_test_log_bytes = 0;
static _Atomic(int64_t) g_test_pk_read_hits = 0;
static _Atomic(int64_t) g_test_pk_release_hits = 0;
static _Atomic(int64_t) g_test_kp_begin_hits = 0;
static _Atomic(int64_t) g_test_kp_append_bytes = 0;
static _Atomic(int64_t) g_test_kp_finish_hits = 0;
static _Atomic(int64_t) g_test_kp_end_hits = 0;
static _Thread_local int32_t g_render_wake_depth = 0;

void invar_hostapi_render_wake_enter(void) { g_render_wake_depth++; }
void invar_hostapi_render_wake_leave(void) {
  if (g_render_wake_depth > 0) g_render_wake_depth--;
}
int32_t invar_hostapi_in_render_wake(void) { return g_render_wake_depth > 0 ? 1 : 0; }

void invar_hostapi_set_native_wake(void *fn_ptr) {
  atomic_store_explicit(&g_native_wake_fn, (uintptr_t)fn_ptr, memory_order_release);
}

void *invar_hostapi_get_native_wake(void) {
  return (void *)atomic_load_explicit(&g_native_wake_fn, memory_order_acquire);
}

void invar_hostapi_call_native_wake(void) {
  uintptr_t p = atomic_load_explicit(&g_native_wake_fn, memory_order_acquire);
  if (p != 0) {
    invar_hostapi_wake_fn fn = (invar_hostapi_wake_fn)p;
    fn();
  }
}

void invar_hostapi_set_native_log(void *fn_ptr) {
  atomic_store_explicit(&g_native_log_fn, (uintptr_t)fn_ptr, memory_order_release);
}

void *invar_hostapi_get_native_log(void) {
  return (void *)atomic_load_explicit(&g_native_log_fn, memory_order_acquire);
}

int32_t invar_hostapi_call_native_log(const char *s, int64_t len) {
  uintptr_t p = atomic_load_explicit(&g_native_log_fn, memory_order_acquire);
  if (p == 0) return 0;
  invar_hostapi_log_fn fn = (invar_hostapi_log_fn)p;
  fn(s, len);
  return 1;
}

void invar_hostapi_set_native_picked(void *read_fn, void *release_fn) {
  atomic_store_explicit(&g_native_pk_read_fn, (uintptr_t)read_fn, memory_order_release);
  atomic_store_explicit(&g_native_pk_release_fn, (uintptr_t)release_fn, memory_order_release);
}

void *invar_hostapi_get_native_pk_read(void) {
  return (void *)atomic_load_explicit(&g_native_pk_read_fn, memory_order_acquire);
}

void *invar_hostapi_get_native_pk_release(void) {
  return (void *)atomic_load_explicit(&g_native_pk_release_fn, memory_order_acquire);
}

void *invar_hostapi_call_native_pk_read(
    int32_t file, int64_t start, int64_t end, int32_t *out_meta) {
  if (out_meta) {
    out_meta[0] = 1;
    out_meta[1] = 0;
  }
  uintptr_t p = atomic_load_explicit(&g_native_pk_read_fn, memory_order_acquire);
  if (p == 0) return NULL;
  invar_hostapi_pk_read_fn fn = (invar_hostapi_pk_read_fn)p;
  uint8_t *buf = NULL;
  size_t len = 0;
  if (fn(file, start, end, &buf, &len) != 0 || len > (size_t)INT32_MAX) {
    free(buf);
    if (out_meta) {
      out_meta[0] = -1;
      out_meta[1] = 0;
    }
    return NULL;
  }
  if (len == 0) {
    free(buf);
    if (out_meta) {
      out_meta[0] = 0;
      out_meta[1] = 0;
    }
    return NULL;
  }
  if (!buf) {
    if (out_meta) {
      out_meta[0] = -1;
      out_meta[1] = 0;
    }
    return NULL;
  }
  if (out_meta) {
    out_meta[0] = 0;
    out_meta[1] = (int32_t)len;
  }
  return (void *)buf;
}

void invar_hostapi_free_buf(void *p) { free(p); }

int32_t invar_hostapi_call_native_pk_release(int32_t file) {
  uintptr_t p = atomic_load_explicit(&g_native_pk_release_fn, memory_order_acquire);
  if (p == 0) return 0;
  invar_hostapi_pk_release_fn fn = (invar_hostapi_pk_release_fn)p;
  fn(file);
  return 1;
}

void invar_hostapi_set_native_keep(
    void *begin_fn, void *append_fn, void *finish_fn,
    void *state_fn, void *where_fn, void *end_fn) {
  atomic_store_explicit(&g_native_kp_begin_fn, (uintptr_t)begin_fn, memory_order_release);
  atomic_store_explicit(&g_native_kp_append_fn, (uintptr_t)append_fn, memory_order_release);
  atomic_store_explicit(&g_native_kp_finish_fn, (uintptr_t)finish_fn, memory_order_release);
  atomic_store_explicit(&g_native_kp_state_fn, (uintptr_t)state_fn, memory_order_release);
  atomic_store_explicit(&g_native_kp_where_fn, (uintptr_t)where_fn, memory_order_release);
  atomic_store_explicit(&g_native_kp_end_fn, (uintptr_t)end_fn, memory_order_release);
}

void *invar_hostapi_get_native_kp_begin(void) { return (void *)atomic_load_explicit(&g_native_kp_begin_fn, memory_order_acquire); }
void *invar_hostapi_get_native_kp_append(void) { return (void *)atomic_load_explicit(&g_native_kp_append_fn, memory_order_acquire); }
void *invar_hostapi_get_native_kp_finish(void) { return (void *)atomic_load_explicit(&g_native_kp_finish_fn, memory_order_acquire); }
void *invar_hostapi_get_native_kp_state(void) { return (void *)atomic_load_explicit(&g_native_kp_state_fn, memory_order_acquire); }
void *invar_hostapi_get_native_kp_where(void) { return (void *)atomic_load_explicit(&g_native_kp_where_fn, memory_order_acquire); }
void *invar_hostapi_get_native_kp_end(void) { return (void *)atomic_load_explicit(&g_native_kp_end_fn, memory_order_acquire); }

int32_t invar_hostapi_call_native_kp_begin(
    const char *name, int64_t name_len, const char *mime, int64_t mime_len, int32_t way, int32_t *handled) {
  uintptr_t p = atomic_load_explicit(&g_native_kp_begin_fn, memory_order_acquire);
  if (p == 0) {
    if (handled) *handled = 0;
    return 0;
  }
  if (handled) *handled = 1;
  invar_hostapi_kp_begin_fn fn = (invar_hostapi_kp_begin_fn)p;
  return fn(name, name_len, mime, mime_len, way);
}

int32_t invar_hostapi_call_native_kp_append(int32_t id, const uint8_t *data, int64_t len, int32_t *handled) {
  uintptr_t p = atomic_load_explicit(&g_native_kp_append_fn, memory_order_acquire);
  if (p == 0) {
    if (handled) *handled = 0;
    return 0;
  }
  if (handled) *handled = 1;
  invar_hostapi_kp_append_fn fn = (invar_hostapi_kp_append_fn)p;
  return fn(id, data, len);
}

int32_t invar_hostapi_call_native_kp_finish(int32_t id) {
  uintptr_t p = atomic_load_explicit(&g_native_kp_finish_fn, memory_order_acquire);
  if (p == 0) return 0;
  invar_hostapi_kp_finish_fn fn = (invar_hostapi_kp_finish_fn)p;
  fn(id);
  return 1;
}

int32_t invar_hostapi_call_native_kp_state(int32_t id, int32_t *handled) {
  uintptr_t p = atomic_load_explicit(&g_native_kp_state_fn, memory_order_acquire);
  if (p == 0) {
    if (handled) *handled = 0;
    return -1;
  }
  if (handled) *handled = 1;
  invar_hostapi_kp_state_fn fn = (invar_hostapi_kp_state_fn)p;
  return fn(id);
}

void *invar_hostapi_call_native_kp_where(int32_t id, int32_t *out_meta) {
  if (out_meta) {
    out_meta[0] = 1;
    out_meta[1] = 0;
  }
  uintptr_t p = atomic_load_explicit(&g_native_kp_where_fn, memory_order_acquire);
  if (p == 0) return NULL;
  invar_hostapi_kp_where_fn fn = (invar_hostapi_kp_where_fn)p;
  size_t len = 0;
  char *buf = fn(id, &len);
  if (!buf || len == 0 || len > (size_t)INT32_MAX) {
    free(buf);
    if (out_meta) {
      out_meta[0] = 0;
      out_meta[1] = 0;
    }
    return NULL;
  }
  if (out_meta) {
    out_meta[0] = 0;
    out_meta[1] = (int32_t)len;
  }
  return (void *)buf;
}

int32_t invar_hostapi_call_native_kp_end(int32_t id) {
  uintptr_t p = atomic_load_explicit(&g_native_kp_end_fn, memory_order_acquire);
  if (p == 0) return 0;
  invar_hostapi_kp_end_fn fn = (invar_hostapi_kp_end_fn)p;
  fn(id);
  return 1;
}

void invar_hostapi_set_native_idle(void *fn_ptr) {
  atomic_store_explicit(&g_native_idle_fn, (uintptr_t)fn_ptr, memory_order_release);
}

void *invar_hostapi_get_native_idle(void) {
  return (void *)atomic_load_explicit(&g_native_idle_fn, memory_order_acquire);
}

double invar_hostapi_call_native_idle(void) {
  uintptr_t p = atomic_load_explicit(&g_native_idle_fn, memory_order_acquire);
  if (p == 0) return -1.0;
  invar_hostapi_idle_fn fn = (invar_hostapi_idle_fn)p;
  return idle_said(fn());
}

void invar_hostapi_set_native_capture_prewarm(void *fn_ptr) {
  atomic_store_explicit(&g_native_capture_prewarm_fn, (uintptr_t)fn_ptr, memory_order_release);
}

void *invar_hostapi_get_native_capture_prewarm(void) {
  return (void *)atomic_load_explicit(&g_native_capture_prewarm_fn, memory_order_acquire);
}

void invar_hostapi_call_native_capture_prewarm(void) {
  uintptr_t p = atomic_load_explicit(&g_native_capture_prewarm_fn, memory_order_acquire);
  if (p == 0) return;
  invar_hostapi_wake_fn fn = (invar_hostapi_wake_fn)p;
  fn();
}

void invar_hostapi_set_native_shape(void *fn_ptr) {
  atomic_store_explicit(&g_native_shape_fn, (uintptr_t)fn_ptr, memory_order_release);
}

void *invar_hostapi_get_native_shape(void) {
  return (void *)atomic_load_explicit(&g_native_shape_fn, memory_order_acquire);
}

int32_t invar_hostapi_call_native_shape(const char *utf8, int64_t len, double size, int32_t weight, int32_t style,
                                        double *out, int32_t out_cap, int32_t expected_gen) {
  uintptr_t p = atomic_load_explicit(&g_native_shape_fn, memory_order_acquire);
  if (p == 0 || !out || out_cap < 4) return -1;
  invar_hostapi_shape_fn fn = (invar_hostapi_shape_fn)p;
  return fn(utf8, len, size, weight, style, out, out_cap, expected_gen);
}

void invar_hostapi_set_native_glyph_ink_bbox(void *fn_ptr) {
  atomic_store_explicit(&g_native_glyph_ink_bbox_fn, (uintptr_t)fn_ptr, memory_order_release);
}

void *invar_hostapi_get_native_glyph_ink_bbox(void) {
  return (void *)atomic_load_explicit(&g_native_glyph_ink_bbox_fn, memory_order_acquire);
}

int32_t invar_hostapi_call_native_glyph_ink_bbox(const char *utf8, int64_t len, double size, int32_t weight, int32_t style,
                                        double *out, int32_t out_cap, int32_t expected_gen) {
  uintptr_t p = atomic_load_explicit(&g_native_glyph_ink_bbox_fn, memory_order_acquire);
  if (p == 0 || !out || out_cap < 7) return -1;
  invar_hostapi_shape_fn fn = (invar_hostapi_shape_fn)p;
  return fn(utf8, len, size, weight, style, out, out_cap, expected_gen);
}

void invar_hostapi_test_wake_cb(void) {
  atomic_fetch_add_explicit(&g_test_wake_hits, 1, memory_order_acq_rel);
}
void *invar_hostapi_test_wake_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_wake_cb; }
int64_t invar_hostapi_test_wake_hits(void) {
  return atomic_load_explicit(&g_test_wake_hits, memory_order_acquire);
}
void invar_hostapi_test_wake_reset(void) {
  atomic_store_explicit(&g_test_wake_hits, 0, memory_order_release);
}

void invar_hostapi_test_capture_prewarm_cb(void) {
  atomic_fetch_add_explicit(&g_test_capture_prewarm_hits, 1, memory_order_acq_rel);
}
void *invar_hostapi_test_capture_prewarm_cb_ptr(void) {
  return (void *)(uintptr_t)invar_hostapi_test_capture_prewarm_cb;
}
int64_t invar_hostapi_test_capture_prewarm_hits(void) {
  return atomic_load_explicit(&g_test_capture_prewarm_hits, memory_order_acquire);
}
void invar_hostapi_test_capture_prewarm_reset(void) {
  atomic_store_explicit(&g_test_capture_prewarm_hits, 0, memory_order_release);
}

void invar_hostapi_test_log_cb(const char *s, int64_t len) {
  (void)s;
  atomic_fetch_add_explicit(&g_test_log_hits, 1, memory_order_acq_rel);
  if (len > 0) atomic_fetch_add_explicit(&g_test_log_bytes, len, memory_order_acq_rel);
}
void *invar_hostapi_test_log_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_log_cb; }
int64_t invar_hostapi_test_log_hits(void) {
  return atomic_load_explicit(&g_test_log_hits, memory_order_acquire);
}
int64_t invar_hostapi_test_log_bytes(void) {
  return atomic_load_explicit(&g_test_log_bytes, memory_order_acquire);
}
void invar_hostapi_test_log_reset(void) {
  atomic_store_explicit(&g_test_log_hits, 0, memory_order_release);
  atomic_store_explicit(&g_test_log_bytes, 0, memory_order_release);
}

int invar_hostapi_test_pk_read_cb(
    int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len) {
  static const char kPayload[] = "abcdefghij";
  atomic_fetch_add_explicit(&g_test_pk_read_hits, 1, memory_order_acq_rel);
  if (file != 77 || start < 0 || end < start || !out || !out_len) return -1;
  int64_t n = 10;
  int64_t lo = start >= n ? n : start;
  int64_t hi = end > n ? n : end;
  size_t len = (size_t)(hi - lo);
  if (len == 0) {
    *out = NULL;
    *out_len = 0;
    return 0;
  }
  uint8_t *buf = (uint8_t *)malloc(len);
  if (!buf) return -1;
  memcpy(buf, kPayload + lo, len);
  *out = buf;
  *out_len = len;
  return 0;
}
void invar_hostapi_test_pk_release_cb(int32_t file) {
  if (file > 0) atomic_fetch_add_explicit(&g_test_pk_release_hits, 1, memory_order_acq_rel);
}
void *invar_hostapi_test_pk_read_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_pk_read_cb; }
void *invar_hostapi_test_pk_release_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_pk_release_cb; }
int64_t invar_hostapi_test_pk_read_hits(void) {
  return atomic_load_explicit(&g_test_pk_read_hits, memory_order_acquire);
}
int64_t invar_hostapi_test_pk_release_hits(void) {
  return atomic_load_explicit(&g_test_pk_release_hits, memory_order_acquire);
}
void invar_hostapi_test_pk_reset(void) {
  atomic_store_explicit(&g_test_pk_read_hits, 0, memory_order_release);
  atomic_store_explicit(&g_test_pk_release_hits, 0, memory_order_release);
}

static int32_t invar_hostapi_test_kp_begin_cb(
    const char *name, int64_t name_len, const char *mime, int64_t mime_len, int32_t way) {
  (void)name; (void)mime; (void)mime_len; (void)way;
  if (name_len <= 0) return 0;
  return (int32_t)atomic_fetch_add_explicit(&g_test_kp_begin_hits, 1, memory_order_acq_rel) + 101;
}
static int32_t invar_hostapi_test_kp_append_cb(int32_t id, const uint8_t *data, int64_t len) {
  (void)data;
  if (id <= 100 || len < 0) return 0;
  atomic_fetch_add_explicit(&g_test_kp_append_bytes, len, memory_order_acq_rel);
  return 1;
}
static void invar_hostapi_test_kp_finish_cb(int32_t id) {
  if (id > 100) atomic_fetch_add_explicit(&g_test_kp_finish_hits, 1, memory_order_acq_rel);
}
static int32_t invar_hostapi_test_kp_state_cb(int32_t id) { return id > 100 ? 1 : -1; }
static char *invar_hostapi_test_kp_where_cb(int32_t id, size_t *out_len) {
  static const char kWhere[] = "/tmp/kept-native.bin";
  if (id <= 100 || !out_len) return NULL;
  size_t n = sizeof(kWhere) - 1;
  char *buf = (char *)malloc(n);
  if (!buf) return NULL;
  memcpy(buf, kWhere, n);
  *out_len = n;
  return buf;
}
static void invar_hostapi_test_kp_end_cb(int32_t id) {
  if (id > 100) atomic_fetch_add_explicit(&g_test_kp_end_hits, 1, memory_order_acq_rel);
}
void *invar_hostapi_test_kp_begin_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_begin_cb; }
void *invar_hostapi_test_kp_append_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_append_cb; }
void *invar_hostapi_test_kp_finish_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_finish_cb; }
void *invar_hostapi_test_kp_state_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_state_cb; }
void *invar_hostapi_test_kp_where_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_where_cb; }
void *invar_hostapi_test_kp_end_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_kp_end_cb; }
int64_t invar_hostapi_test_kp_begin_hits(void) {
  return atomic_load_explicit(&g_test_kp_begin_hits, memory_order_acquire);
}
int64_t invar_hostapi_test_kp_append_bytes(void) {
  return atomic_load_explicit(&g_test_kp_append_bytes, memory_order_acquire);
}
int64_t invar_hostapi_test_kp_finish_hits(void) {
  return atomic_load_explicit(&g_test_kp_finish_hits, memory_order_acquire);
}
int64_t invar_hostapi_test_kp_end_hits(void) {
  return atomic_load_explicit(&g_test_kp_end_hits, memory_order_acquire);
}
void invar_hostapi_test_kp_reset(void) {
  atomic_store_explicit(&g_test_kp_begin_hits, 0, memory_order_release);
  atomic_store_explicit(&g_test_kp_append_bytes, 0, memory_order_release);
  atomic_store_explicit(&g_test_kp_finish_hits, 0, memory_order_release);
  atomic_store_explicit(&g_test_kp_end_hits, 0, memory_order_release);
}
#endif

// (test readings for hostapi_test.pion: a host that reads 42.5 s, and one that reads a negative number)
static double invar_hostapi_test_idle_cb(void) { return 42.5; }
static double invar_hostapi_test_idle_bad_cb(void) { return -3.0; }
void *invar_hostapi_test_idle_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_idle_cb; }
void *invar_hostapi_test_idle_bad_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_idle_bad_cb; }

// (a test shaper for hostapi_test.pion and threads' stress tests: a cluster a code point, its start and length in UTF-16
// units, half an em wide below U+2E80 and a whole em from there, a blank's or a line end's key -1, else its code
// point; -1 where `expected_gen` is not the generation the test set, as a host's glyphs moved on)
static int32_t invar_hostapi_test_shape_cb(const char *utf8, int64_t len, double size, int32_t weight, int32_t style,
                                           double *out, int32_t out_cap, int32_t expected_gen) {
  (void)weight;
  (void)style;
  test_shape_hit();
  if (expected_gen != test_shape_gen()) return -1;
  int32_t cap = out_cap / 4, k = 0, u16 = 0;
  int64_t i = 0;
  while (i < len && k < cap) {
    unsigned char c = (unsigned char)utf8[i];
    uint32_t cp;
    int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (i + n > len) n = (int)(len - i);
    cp = n == 1 ? c : n == 2 ? (c & 0x1Fu) : n == 3 ? (c & 0x0Fu) : (c & 0x07u);
    for (int j = 1; j < n; j++) cp = (cp << 6) | ((unsigned char)utf8[i + j] & 0x3Fu);
    int units = cp >= 0x10000 ? 2 : 1;
    out[k * 4] = (double)u16;
    out[k * 4 + 1] = (double)units;
    out[k * 4 + 2] = cp == 10 ? 0.0 : cp < 0x2E80 ? size * 0.5 : size;
    out[k * 4 + 3] = (cp == 10 || cp == 32) ? -1.0 : (double)cp;
    u16 += units;
    i += n;
    k++;
  }
  return k;
}
void *invar_hostapi_test_shape_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_shape_cb; }
static int32_t invar_hostapi_test_glyph_ink_bbox_cb(const char *utf8, int64_t len, double size, int32_t weight, int32_t style,
                                           double *out, int32_t out_cap, int32_t expected_gen) {
  (void)weight;
  (void)style;
  if (!out || out_cap < 7) return -1;
  if (expected_gen != test_shape_gen()) return -1;
  int32_t cap = out_cap / 7, k = 0, u16 = 0;
  int64_t i = 0;
  while (i < len) {
    if (k == cap) return -1;
    unsigned char c = (unsigned char)utf8[i];
    uint32_t cp;
    int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
    if (i + n > len) n = (int)(len - i);
    cp = n == 1 ? c : n == 2 ? (c & 0x1Fu) : n == 3 ? (c & 0x0Fu) : (c & 0x07u);
    for (int j = 1; j < n; j++) cp = (cp << 6) | ((unsigned char)utf8[i + j] & 0x3Fu);
    int units = cp >= 0x10000 ? 2 : 1;
    out[k * 7] = (double)u16;
    out[k * 7 + 1] = (double)units;
    out[k * 7 + 2] = cp == 10 ? 0.0 : cp < 0x2E80 ? size * 0.5 : size;
    int ink = cp > 32;
    out[k * 7 + 3] = 0;
    out[k * 7 + 4] = ink ? -size : 0;
    out[k * 7 + 5] = ink ? out[k * 7 + 2] : 0;
    out[k * 7 + 6] = 0;
    u16 += units;
    i += n;
    k++;
  }
  return expected_gen == test_shape_gen() ? k : -1;
}
void *invar_hostapi_test_glyph_ink_bbox_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_glyph_ink_bbox_cb; }
void invar_hostapi_test_shape_set_gen(int32_t g) { test_shape_gen_set(g); }
int64_t invar_hostapi_test_shape_hits(void) { return test_shape_hits(); }
void invar_hostapi_test_shape_reset(void) {
  test_shape_hits_reset();
  test_shape_gen_set(0);
}

// Variable `name` of the environment, as packages/host/native/invar_env.h's invar_getenv reads it: on Linux the app's
// identity also under the name it had before.
// TODO(remove the old names together with invar_env.h's)
static const char *hostapi_getenv(const char *name) {
#if defined(_MSC_VER)
#pragma warning(suppress : 4996)
#endif
  const char *v = getenv(name);
#if defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)
  if (!v && strcmp(name, "INVAR_APP_ID") == 0) return getenv("MBUI_APP_ID");
  if (!v && strcmp(name, "INVAR_APP_NAME") == 0) return getenv("MBUI_APP_NAME");
#endif
  return v;
}

// hostapi::process_env: the program's own environment, read here rather than through the language runtime. The value's
// bytes go to out[0..cap) and its length is returned (more than cap: nothing written, ask again with that much);
// -1 when the name is unset, empty, too long or holds a NUL.
int64_t invar_hostapi_env_get(const char *name, int64_t name_len, char *out, int64_t cap) {
  char key[256];
  if (!name || name_len <= 0 || name_len >= (int64_t)sizeof key) return -1;
  memcpy(key, name, (size_t)name_len);
  key[name_len] = 0;
  if (memchr(key, 0, (size_t)name_len)) return -1;
  const char *v = hostapi_getenv(key);
  if (!v) return -1;
  size_t n = strlen(v);
  if ((int64_t)n <= cap && out && n > 0) memcpy(out, v, n);
  return (int64_t)n;
}

// ---------------------------------------------------------------------------------------------------------------------
// The host's own prewarm shaper thread (hostapi::prewarm_*, ui::RichPrewarmer::new): words shaped ahead off the frames'
// thread with no World, no scope and no Pion closure. One background thread for the whole process, started by the
// first batch submitted (none before: nothing to pay where nothing is shaped ahead) and asleep on a condition variable
// whenever no batch waits (no CPU). It only reads and writes the plain C queues below and calls the installed
// shaper (invar_hostapi_call_native_shape) into its own reused scratch; it wakes the frames
// (invar_hostapi_call_native_wake) once per handle until the frames' thread takes what it answered.
//
// Each RichPrewarmer owns a handle (open > 0). A batch is (seq, gen, n words): the words copied in at submit, the
// clusters copied out at take. cancel(h, floor) drops every batch numbered floor or less, waiting, being shaped (given
// up between two words) or answered; close(h) drops all of them and the handle (one being shaped is let go by the
// thread as it ends it). A handle holds at most PW_BYTES_MOST bytes, all it has allocated counted: words waiting or
// being shaped, each batch's answer counts, and the clusters answered as allocated. A submit past it is refused (the
// words are shaped on the frames' thread as ever); a word whose clusters would take it past it is answered -1. A batch
// accepted is always answered (its counts allocated as it is accepted), unless cancelled or closed. Answers are taken
// a bounded piece at a time (peek/take: at most so many words), so the frames' thread takes no more than it can afford.
// ---------------------------------------------------------------------------------------------------------------------

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
static INIT_ONCE g_pw_once = INIT_ONCE_STATIC_INIT;
static CRITICAL_SECTION g_pw_mu;
static CONDITION_VARIABLE g_pw_work;
static CONDITION_VARIABLE g_pw_idle;
static BOOL CALLBACK pw_init_cb(PINIT_ONCE once, PVOID param, PVOID *ctx) {
  (void)once;
  (void)param;
  (void)ctx;
  InitializeCriticalSection(&g_pw_mu);
  InitializeConditionVariable(&g_pw_work);
  InitializeConditionVariable(&g_pw_idle);
  return TRUE;
}
static void pw_lock(void) {
  InitOnceExecuteOnce(&g_pw_once, pw_init_cb, NULL, NULL);
  EnterCriticalSection(&g_pw_mu);
}
static void pw_unlock(void) { LeaveCriticalSection(&g_pw_mu); }
static void pw_wait_work(void) { SleepConditionVariableCS(&g_pw_work, &g_pw_mu, INFINITE); }
static void pw_signal_work(void) { WakeAllConditionVariable(&g_pw_work); }
static void pw_signal_idle(void) { WakeAllConditionVariable(&g_pw_idle); }
// (waits on the idle condition at most `ms`; returns 0 once the time is up)
static int pw_wait_idle_ms(int64_t ms) {
  return SleepConditionVariableCS(&g_pw_idle, &g_pw_mu, ms < 0 ? 0 : (DWORD)ms) ? 1 : 0;
}
static int64_t pw_now_ms(void) { return (int64_t)GetTickCount64(); }
static void pw_run(void);
static unsigned __stdcall pw_thread_main(void *arg) {
  (void)arg;
  pw_run();
  return 0;
}
static int pw_thread_start(void) {
  uintptr_t th = _beginthreadex(NULL, 0, pw_thread_main, NULL, 0, NULL);
  if (th == 0) return 0;
  CloseHandle((HANDLE)th);
  return 1;
}
#else
#include <errno.h>
#include <pthread.h>
#include <time.h>
static pthread_mutex_t g_pw_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_pw_work = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_pw_idle = PTHREAD_COND_INITIALIZER;
static void pw_lock(void) { pthread_mutex_lock(&g_pw_mu); }
static void pw_unlock(void) { pthread_mutex_unlock(&g_pw_mu); }
static void pw_wait_work(void) { pthread_cond_wait(&g_pw_work, &g_pw_mu); }
static void pw_signal_work(void) { pthread_cond_broadcast(&g_pw_work); }
static void pw_signal_idle(void) { pthread_cond_broadcast(&g_pw_idle); }
static int pw_wait_idle_ms(int64_t ms) {
  struct timespec ts;
  clock_gettime(CLOCK_REALTIME, &ts);
  if (ms < 0) ms = 0;
  ts.tv_sec += (time_t)(ms / 1000);
  ts.tv_nsec += (long)((ms % 1000) * 1000000L);
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec += 1;
    ts.tv_nsec -= 1000000000L;
  }
  return pthread_cond_timedwait(&g_pw_idle, &g_pw_mu, &ts) == ETIMEDOUT ? 0 : 1;
}
static int64_t pw_now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + (int64_t)(ts.tv_nsec / 1000000L);
}
static void pw_run(void);
static void *pw_thread_main(void *arg) {
  (void)arg;
  pw_run();
  return NULL;
}
static int pw_thread_start(void) {
  pthread_attr_t attr;
  pthread_t th;
  if (pthread_attr_init(&attr) != 0) return 0;
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  int ok = pthread_create(&th, &attr, pw_thread_main, NULL) == 0;
  pthread_attr_destroy(&attr);
  return ok;
}
#endif

// (what a handle may hold, all it has allocated counted)
#define PW_BYTES_MOST ((int64_t)64 * 1024 * 1024)
// (the most words in one batch, and in one word: as the Pion side asks, never more)
#define PW_BATCH_MOST (1 << 20)
#define PW_WORD_MOST (1 << 20)

typedef struct pw_req {
  int32_t off, len, weight, style;
  double size;
} pw_req;

typedef struct pw_batch {
  struct pw_batch *next;
  int32_t seq, gen, n;
  char *utf8;
  pw_req *reqs;
  // (the words' bytes as allocated: let go once shaped)
  int64_t in_bytes;
  // (all of it counted in its handle's bytes now)
  int64_t held;
  int32_t n_ans;
  int32_t *ns;
  double *data;
  int64_t n_doubles, data_cap;
  // (how far the frames' thread took it: words, doubles)
  int32_t take_at;
  int64_t take_d;
} pw_batch;

typedef struct pw_handle {
  struct pw_handle *next;
  int32_t id;
  int closed, busy, wake_pending;
  int32_t cancel_floor;
  pw_batch *pend_head, *pend_tail;
  pw_batch *done_head, *done_tail;
  int32_t pend_n, done_n;
  int64_t bytes;
} pw_handle;

static pw_handle *g_pw_handles = NULL;
static int32_t g_pw_next_id = 0;
static int g_pw_started = 0;
static int32_t g_pw_slots = 0;
static int64_t g_pw_wakes = 0;
static int64_t g_pw_shaped = 0;
static int g_pw_hold = 0, g_pw_held = 0;

static void pw_batch_free(pw_batch *b) {
  if (!b) return;
  free(b->utf8);
  free(b->reqs);
  free(b->ns);
  free(b->data);
  free(b);
}

// (batch `b` of `h` let go, what it held given back, under the lock)
static void pw_batch_let_go(pw_handle *h, pw_batch *b) {
  h->bytes -= b->held;
  pw_batch_free(b);
}

static pw_handle *pw_find(int32_t id) {
  if (id <= 0) return NULL;
  for (pw_handle *h = g_pw_handles; h; h = h->next) {
    if (h->id == id) return h;
  }
  return NULL;
}

static void pw_unlink(pw_handle *h) {
  pw_handle **p = &g_pw_handles;
  while (*p && *p != h) p = &(*p)->next;
  if (*p) *p = h->next;
  h->next = NULL;
}

// (the handle's waiting and answered batches numbered `floor` or less let go, under the lock)
static void pw_drop_upto(pw_handle *h, int32_t floor) {
  pw_batch **p = &h->pend_head;
  pw_batch *last = NULL;
  while (*p) {
    pw_batch *b = *p;
    if (b->seq <= floor) {
      *p = b->next;
      h->pend_n -= 1;
      pw_batch_let_go(h, b);
    } else {
      last = b;
      p = &b->next;
    }
  }
  h->pend_tail = last;
  p = &h->done_head;
  last = NULL;
  while (*p) {
    pw_batch *b = *p;
    if (b->seq <= floor) {
      *p = b->next;
      h->done_n -= 1;
      pw_batch_let_go(h, b);
    } else {
      last = b;
      p = &b->next;
    }
  }
  h->done_tail = last;
  if (!h->done_head) h->wake_pending = 0;
}

// (the first handle with a batch waiting, moved to the end so handles take turns)
static pw_handle *pw_pick(void) {
  pw_handle **p = &g_pw_handles;
  while (*p && ((*p)->closed || !(*p)->pend_head)) p = &(*p)->next;
  pw_handle *h = *p;
  if (!h) return NULL;
  if (h->next) {
    *p = h->next;
    pw_handle **t = &g_pw_handles;
    while (*t) t = &(*t)->next;
    *t = h;
    h->next = NULL;
  }
  return h;
}

// (the thread's own scratch grown to `need` doubles)
static int pw_grow_scratch(double **buf, int64_t *cap, int64_t need) {
  if (need <= *cap) return 1;
  int64_t c = *cap < 256 ? 256 : *cap;
  while (c < need) c *= 2;
  double *nb = (double *)realloc(*buf, (size_t)c * sizeof(double));
  if (!nb) return 0;
  *buf = nb;
  *cap = c;
  return 1;
}

// (batch `b`'s answers grown to hold `need` doubles, the growth counted in its handle's bytes first: 0 where it would
// take the handle past PW_BYTES_MOST, the answers past INT32_MAX doubles, or memory ran out)
static int pw_reserve(pw_handle *h, pw_batch *b, int64_t need) {
  if (need <= b->data_cap) return 1;
  if (need > INT32_MAX) return 0;
  int64_t c = b->data_cap < 256 ? 256 : b->data_cap;
  while (c < need) c *= 2;
  if (c > INT32_MAX) c = INT32_MAX;
  pw_lock();
  // (doubled where that fits within what the handle may hold, else just what is needed)
  if (h->bytes + (c - b->data_cap) * (int64_t)sizeof(double) > PW_BYTES_MOST) c = need;
  int64_t delta = (c - b->data_cap) * (int64_t)sizeof(double);
  int ok = h->bytes + delta <= PW_BYTES_MOST;
  if (ok) {
    h->bytes += delta;
    b->held += delta;
  }
  pw_unlock();
  if (!ok) return 0;
  double *nb = (double *)realloc(b->data, (size_t)c * sizeof(double));
  if (!nb) {
    pw_lock();
    h->bytes -= delta;
    b->held -= delta;
    pw_unlock();
    return 0;
  }
  b->data = nb;
  b->data_cap = c;
  return 1;
}

static void pw_run(void) {
  double *scratch = NULL;
  int64_t scratch_cap = 0;
  pw_lock();
  for (;;) {
    pw_handle *h = pw_pick();
    if (!h) {
      pw_signal_idle();
      pw_wait_work();
      continue;
    }
    pw_batch *b = h->pend_head;
    h->pend_head = b->next;
    if (!h->pend_head) h->pend_tail = NULL;
    b->next = NULL;
    h->pend_n -= 1;
    h->busy = 1;
    pw_unlock();
    for (int32_t i = 0; i < b->n; i++) {
      pw_lock();
      while (g_pw_hold) {
        g_pw_held = 1;
        pw_signal_idle();
        pw_wait_work();
      }
      g_pw_held = 0;
      int stop = h->closed || b->seq <= h->cancel_floor;
      pw_unlock();
      if (stop) break;
      pw_req *q = &b->reqs[i];
      int64_t need = 4 * ((int64_t)q->len + 1);
      int32_t k = -1;
      if (pw_grow_scratch(&scratch, &scratch_cap, need)) {
        k = invar_hostapi_call_native_shape(b->utf8 + q->off, (int64_t)q->len, q->size, q->weight, q->style, scratch,
                                            (int32_t)need, b->gen);
        if (k < 0 || (int64_t)k * 4 > need) k = -1;
      }
      if (k > 0 && !pw_reserve(h, b, b->n_doubles + (int64_t)k * 4)) k = -1;
      if (k > 0) {
        memcpy(b->data + b->n_doubles, scratch, (size_t)k * 4 * sizeof(double));
        b->n_doubles += (int64_t)k * 4;
      }
      b->ns[i] = k;
      b->n_ans = i + 1;
    }
    free(b->utf8);
    b->utf8 = NULL;
    free(b->reqs);
    b->reqs = NULL;
    int wake = 0;
    pw_lock();
    g_pw_shaped += 1;
    h->bytes -= b->in_bytes;
    b->held -= b->in_bytes;
    b->in_bytes = 0;
    if (h->closed || b->seq <= h->cancel_floor) {
      pw_batch_let_go(h, b);
    } else {
      if (h->done_tail) {
        h->done_tail->next = b;
      } else {
        h->done_head = b;
      }
      h->done_tail = b;
      h->done_n += 1;
      if (!h->wake_pending) {
        h->wake_pending = 1;
        wake = 1;
        g_pw_wakes += 1;
      }
    }
    // (the wake given before the handle is at rest: waiting for it to rest is waiting for its wake too; never under
    // the lock)
    if (wake) {
      pw_unlock();
      invar_hostapi_call_native_wake();
      pw_lock();
    }
    h->busy = 0;
    if (h->closed) {
      pw_unlink(h);
      free(h);
      g_pw_slots -= 1;
    }
    pw_signal_idle();
  }
}

// A new handle (> 0); 0 where none can be made. No thread is started (the first submit starts it).
int32_t invar_hostapi_prewarm_open(void) {
  pw_handle *h = (pw_handle *)calloc(1, sizeof(pw_handle));
  if (!h) return 0;
  pw_lock();
  if (g_pw_next_id == INT32_MAX) {
    pw_unlock();
    free(h);
    return 0;
  }
  g_pw_next_id += 1;
  h->id = g_pw_next_id;
  h->cancel_floor = INT32_MIN;
  h->next = g_pw_handles;
  g_pw_handles = h;
  g_pw_slots += 1;
  pw_unlock();
  return h->id;
}

// Batch `seq` of handle `h`: `n` words, word i the bytes [meta[4i], meta[4i] + meta[4i+1]) of `utf8` in weight
// meta[4i+2], style meta[4i+3] and size sizes[i], shaped in glyph generation `gen`. All of it copied, and its answer
// counts allocated now: a batch accepted is answered. Returns 1 when queued; 0 for a handle unknown or closed, or a
// batch cancelled already; -1 where it is past what a handle may hold, the words are malformed, or memory or the
// thread could not be had.
int32_t invar_hostapi_prewarm_submit(int32_t hid, int32_t seq, int32_t gen, int32_t n, const char *utf8,
                                     int64_t utf8_len, const int32_t *meta, const double *sizes) {
  if (n <= 0 || n > PW_BATCH_MOST || utf8_len < 0 || utf8_len > PW_BYTES_MOST || !meta || !sizes ||
      (utf8_len > 0 && !utf8))
    return -1;
  for (int32_t i = 0; i < n; i++) {
    int64_t off = meta[4 * i], len = meta[4 * i + 1];
    if (off < 0 || len < 0 || len > PW_WORD_MOST || off + len > utf8_len) return -1;
  }
  int64_t in_bytes = (utf8_len > 0 ? utf8_len : 1) + (int64_t)n * (int64_t)sizeof(pw_req);
  // (the batch itself counted too: many small batches held to the same bound)
  int64_t held = in_bytes + (int64_t)n * (int64_t)sizeof(int32_t) + (int64_t)sizeof(pw_batch);
  if (held > PW_BYTES_MOST) return -1;
  pw_lock();
  pw_handle *h0 = pw_find(hid);
  int32_t early = (!h0 || h0->closed || seq <= h0->cancel_floor) ? 0 : (h0->bytes + held > PW_BYTES_MOST ? -1 : 1);
  pw_unlock();
  if (early != 1) return early;
  pw_batch *b = (pw_batch *)calloc(1, sizeof(pw_batch));
  if (!b) return -1;
  b->utf8 = (char *)malloc((size_t)(utf8_len > 0 ? utf8_len : 1));
  b->reqs = (pw_req *)malloc((size_t)n * sizeof(pw_req));
  b->ns = (int32_t *)calloc((size_t)n, sizeof(int32_t));
  if (!b->utf8 || !b->reqs || !b->ns) {
    pw_batch_free(b);
    return -1;
  }
  if (utf8_len > 0) memcpy(b->utf8, utf8, (size_t)utf8_len);
  for (int32_t i = 0; i < n; i++) {
    b->reqs[i].off = meta[4 * i];
    b->reqs[i].len = meta[4 * i + 1];
    b->reqs[i].weight = meta[4 * i + 2];
    b->reqs[i].style = meta[4 * i + 3];
    b->reqs[i].size = sizes[i];
  }
  b->seq = seq;
  b->gen = gen;
  b->n = n;
  b->in_bytes = in_bytes;
  pw_lock();
  pw_handle *h = pw_find(hid);
  if (!h || h->closed || seq <= h->cancel_floor) {
    pw_unlock();
    pw_batch_free(b);
    return 0;
  }
  if (h->bytes + held > PW_BYTES_MOST) {
    pw_unlock();
    pw_batch_free(b);
    return -1;
  }
  if (!g_pw_started) {
    if (!pw_thread_start()) {
      pw_unlock();
      pw_batch_free(b);
      return -1;
    }
    g_pw_started = 1;
  }
  b->held = held;
  h->bytes += held;
  if (h->pend_tail) {
    h->pend_tail->next = b;
  } else {
    h->pend_head = b;
  }
  h->pend_tail = b;
  h->pend_n += 1;
  pw_signal_work();
  pw_unlock();
  return 1;
}

// Every batch of handle `h` numbered `floor` or less dropped: waiting, being shaped (given up before its next word) or
// answered and not taken (wholly or in part).
void invar_hostapi_prewarm_cancel(int32_t hid, int32_t floor) {
  pw_lock();
  pw_handle *h = pw_find(hid);
  if (h && !h->closed) {
    if (floor > h->cancel_floor) h->cancel_floor = floor;
    pw_drop_upto(h, h->cancel_floor);
  }
  pw_unlock();
}

// Handle `h` closed: every batch of it let go, and the handle (at once, or by the thread as it ends the batch of it
// it is shaping). A handle unknown or closed already: nothing.
void invar_hostapi_prewarm_close(int32_t hid) {
  pw_lock();
  pw_handle *h = pw_find(hid);
  if (h && !h->closed) {
    h->closed = 1;
    pw_drop_upto(h, INT32_MAX);
    h->wake_pending = 0;
    if (!h->busy) {
      pw_unlink(h);
      free(h);
      g_pw_slots -= 1;
    }
  }
  pw_signal_idle();
  pw_unlock();
}

// How many batches of handle `h` are answered and not wholly taken.
int32_t invar_hostapi_prewarm_ready(int32_t hid) {
  pw_lock();
  pw_handle *h = pw_find(hid);
  int32_t n = (h && !h->closed) ? h->done_n : 0;
  pw_unlock();
  return n;
}

// (the doubles the answers of words [at, at + m) of `b` take)
static int64_t pw_piece_doubles(const pw_batch *b, int32_t at, int32_t m) {
  int64_t d = 0;
  for (int32_t i = at; i < at + m; i++) {
    if (b->ns[i] > 0) d += (int64_t)b->ns[i] * 4;
  }
  return d;
}

// The next piece of the first batch of handle `h` answered and not wholly taken, of at most `max_words` words and
// `max_doubles` doubles of clusters (one word at least, however long): out[0] its number, out[1] its generation, out[2] the first word of the piece, out[3] the piece's words,
// out[4] their clusters' doubles, out[5] the batch's answers in all (fewer than its words: given up as it was shaped).
// Returns 1, or 0 where none is.
int32_t invar_hostapi_prewarm_peek(int32_t hid, int32_t max_words, int32_t max_doubles, int32_t *out) {
  if (!out) return 0;
  if (max_words < 1) max_words = 1;
  pw_lock();
  pw_handle *h = pw_find(hid);
  pw_batch *b = (h && !h->closed) ? h->done_head : NULL;
  if (b) {
    int32_t left = b->n_ans - b->take_at;
    int32_t m = 0;
    int64_t d = 0;
    while (m < left && m < max_words) {
      int32_t k = b->ns[b->take_at + m];
      int64_t wd = k > 0 ? (int64_t)k * 4 : 0;
      if (m > 0 && d + wd > max_doubles) break;
      d += wd;
      m += 1;
    }
    out[0] = b->seq;
    out[1] = b->gen;
    out[2] = b->take_at;
    out[3] = m;
    out[4] = (int32_t)d;
    out[5] = b->n_ans;
  }
  pw_unlock();
  return b ? 1 : 0;
}

// The piece peek told of taken: words [at, at + m) of the first batch of handle `h` (it must be batch `seq`, taken as
// far as `at`): each word's clusters' count (-1: none) to `ns`, their clusters one after another to `data` (room for
// `data_cap`). The batch let go once its last piece is taken, and the frames' wake with it once nothing answered is
// left, so the next answer wakes them again. Returns the words taken, or -1 (nothing taken).
int32_t invar_hostapi_prewarm_take(int32_t hid, int32_t seq, int32_t at, int32_t m, int32_t *ns, double *data,
                                   int32_t data_cap) {
  pw_lock();
  pw_handle *h = pw_find(hid);
  pw_batch *b = (h && !h->closed) ? h->done_head : NULL;
  if (!b || b->seq != seq || b->take_at != at || at < 0 || at > b->n_ans || m < 0 || m > b->n_ans - at ||
      (m > 0 && !ns)) {
    pw_unlock();
    return -1;
  }
  int64_t d = pw_piece_doubles(b, at, m);
  if (d > data_cap || (d > 0 && !data)) {
    pw_unlock();
    return -1;
  }
  if (m > 0) memcpy(ns, b->ns + at, (size_t)m * sizeof(int32_t));
  if (d > 0) memcpy(data, b->data + b->take_d, (size_t)d * sizeof(double));
  b->take_at += m;
  b->take_d += d;
  if (b->take_at >= b->n_ans) {
    h->done_head = b->next;
    if (!h->done_head) {
      h->done_tail = NULL;
      h->wake_pending = 0;
    }
    h->done_n -= 1;
    pw_batch_let_go(h, b);
  }
  pw_unlock();
  return m;
}

// The first batch of handle `h` answered (batch `seq`) let go untaken (its paragraphs gone). Returns 1, or 0 where it
// is not the first.
int32_t invar_hostapi_prewarm_skip(int32_t hid, int32_t seq) {
  pw_lock();
  pw_handle *h = pw_find(hid);
  pw_batch *b = (h && !h->closed) ? h->done_head : NULL;
  int32_t ok = b && b->seq == seq;
  if (ok) {
    h->done_head = b->next;
    if (!h->done_head) {
      h->done_tail = NULL;
      h->wake_pending = 0;
    }
    h->done_n -= 1;
    pw_batch_let_go(h, b);
  }
  pw_unlock();
  return ok;
}

// The bytes handle `h` holds: all it allocated (words waiting or being shaped, answers not taken).
int64_t invar_hostapi_prewarm_bytes(int32_t hid) {
  pw_lock();
  pw_handle *h = pw_find(hid);
  int64_t n = h ? h->bytes : 0;
  pw_unlock();
  return n;
}

// How many times the thread woke the frames (in all, hostapi::wake_count adds it), and that count put back to 0.
int64_t invar_hostapi_prewarm_wakes(void) {
  pw_lock();
  int64_t n = g_pw_wakes;
  pw_unlock();
  return n;
}
void invar_hostapi_prewarm_wakes_reset(void) {
  pw_lock();
  g_pw_wakes = 0;
  pw_unlock();
}

// Whether the thread was started (1), and how many handles are held (open, or closed and being let go of).
int32_t invar_hostapi_prewarm_started(void) {
  pw_lock();
  int32_t n = g_pw_started;
  pw_unlock();
  return n;
}
int32_t invar_hostapi_prewarm_slots(void) {
  pw_lock();
  int32_t n = g_pw_slots;
  pw_unlock();
  return n;
}
// How many batches the thread went through (shaped, given up or let go of), in all.
int64_t invar_hostapi_prewarm_shaped(void) {
  pw_lock();
  int64_t n = g_pw_shaped;
  pw_unlock();
  return n;
}

// Waits at most `ms` till handle `h` has no batch waiting or being shaped, its wake given (h <= 0: no handle has);
// returns 1 once so.
int32_t invar_hostapi_prewarm_wait_idle(int32_t hid, int64_t ms) {
  int64_t end = pw_now_ms() + ms;
  pw_lock();
  for (;;) {
    int idle;
    if (hid > 0) {
      pw_handle *h = pw_find(hid);
      idle = !h || (!h->pend_head && !h->busy);
    } else {
      idle = 1;
      for (pw_handle *h = g_pw_handles; h; h = h->next) {
        if (h->pend_head || h->busy) idle = 0;
      }
    }
    if (idle) {
      pw_unlock();
      return 1;
    }
    int64_t left = end - pw_now_ms();
    if (left <= 0) {
      pw_unlock();
      return 0;
    }
    pw_wait_idle_ms(left);
  }
}

// (tests: the thread held before each word while `on`, and a wait of at most `ms` till it is held so)
void invar_hostapi_prewarm_test_hold(int32_t on) {
  pw_lock();
  g_pw_hold = on ? 1 : 0;
  if (!g_pw_hold) g_pw_held = 0;
  pw_signal_work();
  pw_unlock();
}
int32_t invar_hostapi_prewarm_test_wait_held(int64_t ms) {
  int64_t end = pw_now_ms() + ms;
  pw_lock();
  while (!g_pw_held) {
    int64_t left = end - pw_now_ms();
    if (left <= 0) break;
    pw_wait_idle_ms(left);
  }
  int32_t held = g_pw_held;
  pw_unlock();
  return held;
}
