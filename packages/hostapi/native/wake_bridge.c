// Lock-free, zero-RC, cross-OS-thread native bridges for invar/hostapi
// (runloop wake, host log, host-held picked file read/release, and the system's idle seconds).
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
typedef double (*invar_hostapi_idle_fn)(void);

// (a reading of the seconds since the system's last input: a finite non-negative number, else -1)
static double idle_said(double s) { return (s == s && s >= 0.0 && s < 1e300) ? s : -1.0; }

#if defined(_MSC_VER) && !defined(__clang__)
#include <windows.h>

static void *volatile g_native_wake_fn = NULL;
static void *volatile g_native_log_fn = NULL;
static void *volatile g_native_pk_read_fn = NULL;
static void *volatile g_native_pk_release_fn = NULL;
static void *volatile g_native_idle_fn = NULL;

static volatile LONG64 g_test_wake_hits = 0;
static volatile LONG64 g_test_log_hits = 0;
static volatile LONG64 g_test_log_bytes = 0;
static volatile LONG64 g_test_pk_read_hits = 0;
static volatile LONG64 g_test_pk_release_hits = 0;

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

#else
#include <stdatomic.h>

static _Atomic(uintptr_t) g_native_wake_fn = 0;
static _Atomic(uintptr_t) g_native_log_fn = 0;
static _Atomic(uintptr_t) g_native_pk_read_fn = 0;
static _Atomic(uintptr_t) g_native_pk_release_fn = 0;
static _Atomic(uintptr_t) g_native_idle_fn = 0;

static _Atomic(int64_t) g_test_wake_hits = 0;
static _Atomic(int64_t) g_test_log_hits = 0;
static _Atomic(int64_t) g_test_log_bytes = 0;
static _Atomic(int64_t) g_test_pk_read_hits = 0;
static _Atomic(int64_t) g_test_pk_release_hits = 0;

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
#endif

// (test readings for hostapi_test.pion: a host that reads 42.5 s, and one that reads a negative number)
static double invar_hostapi_test_idle_cb(void) { return 42.5; }
static double invar_hostapi_test_idle_bad_cb(void) { return -3.0; }
void *invar_hostapi_test_idle_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_idle_cb; }
void *invar_hostapi_test_idle_bad_cb_ptr(void) { return (void *)(uintptr_t)invar_hostapi_test_idle_bad_cb; }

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
