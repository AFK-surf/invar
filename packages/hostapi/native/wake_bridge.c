// Lock-free, zero-RC, cross-OS-thread native bridges for invar/hostapi
// (runloop wake, host log, host-held picked file read/release, the system's idle seconds, and text shaped off the
// app's thread).
// Compatible with C11 (Clang/GCC on macOS, iOS, Linux, Android) and MSVC (Windows).
#include <limits.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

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
static void *volatile g_native_shape_fn = NULL;
static volatile LONG g_test_shape_gen = 0;
static volatile LONG64 g_test_shape_hits = 0;
static int32_t test_shape_gen(void) { return (int32_t)InterlockedCompareExchange(&g_test_shape_gen, 0, 0); }
static void test_shape_gen_set(int32_t g) { InterlockedExchange(&g_test_shape_gen, (LONG)g); }
static void test_shape_hit(void) { InterlockedIncrement64(&g_test_shape_hits); }
static int64_t test_shape_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_shape_hits, 0, 0); }
static void test_shape_hits_reset(void) { InterlockedExchange64(&g_test_shape_hits, 0); }

static volatile LONG64 g_test_wake_hits = 0;
static volatile LONG64 g_test_log_hits = 0;
static volatile LONG64 g_test_log_bytes = 0;
static volatile LONG64 g_test_pk_read_hits = 0;
static volatile LONG64 g_test_pk_release_hits = 0;
static volatile LONG64 g_test_kp_begin_hits = 0;
static volatile LONG64 g_test_kp_append_bytes = 0;
static volatile LONG64 g_test_kp_finish_hits = 0;
static volatile LONG64 g_test_kp_end_hits = 0;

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

void invar_hostapi_test_wake_cb(void) { InterlockedIncrement64(&g_test_wake_hits); }
void *invar_hostapi_test_wake_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_wake_cb; }
int64_t invar_hostapi_test_wake_hits(void) { return (int64_t)InterlockedCompareExchange64(&g_test_wake_hits, 0, 0); }
void invar_hostapi_test_wake_reset(void) { InterlockedExchange64(&g_test_wake_hits, 0); }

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
static _Atomic(uintptr_t) g_native_shape_fn = 0;
static _Atomic(int32_t) g_test_shape_gen = 0;
static _Atomic(int64_t) g_test_shape_hits = 0;
static int32_t test_shape_gen(void) { return atomic_load_explicit(&g_test_shape_gen, memory_order_acquire); }
static void test_shape_gen_set(int32_t g) { atomic_store_explicit(&g_test_shape_gen, g, memory_order_release); }
static void test_shape_hit(void) { atomic_fetch_add_explicit(&g_test_shape_hits, 1, memory_order_acq_rel); }
static int64_t test_shape_hits(void) { return atomic_load_explicit(&g_test_shape_hits, memory_order_acquire); }
static void test_shape_hits_reset(void) { atomic_store_explicit(&g_test_shape_hits, 0, memory_order_release); }

static _Atomic(int64_t) g_test_wake_hits = 0;
static _Atomic(int64_t) g_test_log_hits = 0;
static _Atomic(int64_t) g_test_log_bytes = 0;
static _Atomic(int64_t) g_test_pk_read_hits = 0;
static _Atomic(int64_t) g_test_pk_release_hits = 0;
static _Atomic(int64_t) g_test_kp_begin_hits = 0;
static _Atomic(int64_t) g_test_kp_append_bytes = 0;
static _Atomic(int64_t) g_test_kp_finish_hits = 0;
static _Atomic(int64_t) g_test_kp_end_hits = 0;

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
void invar_hostapi_test_shape_set_gen(int32_t g) { test_shape_gen_set(g); }
int64_t invar_hostapi_test_shape_hits(void) { return test_shape_hits(); }
void invar_hostapi_test_shape_reset(void) {
  test_shape_hits_reset();
  test_shape_gen_set(0);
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
#if defined(_MSC_VER)
#pragma warning(suppress : 4996)
#endif
  const char *v = getenv(key);
  if (!v) return -1;
  size_t n = strlen(v);
  if ((int64_t)n <= cap && out && n > 0) memcpy(out, v, n);
  return (int64_t)n;
}
