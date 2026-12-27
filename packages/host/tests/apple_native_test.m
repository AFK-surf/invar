// Standalone macOS unit test for apple_native.h (mb_host_native_* registry,
// generation tokens, embedded-NUL rejection, deferred in-handler notification,
// thread-safe one-shot reply, MB_OUTSIDE_NATIVE == 10 dispatch, wraparound,
// concurrent replies/pushes, and mb_host_native_push -> mb_host_post_take round-trip).
//   cc -Wall -Wextra -Werror -mmacosx-version-min=13.0 -fobjc-arc \
//     -Ipackages/host/compat -Ipackages/host/native \
//     packages/host/tests/apple_native_test.m -framework Foundation \
//     -o target/apple_native_test && target/apple_native_test
#import <Foundation/Foundation.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <unistd.h>

#include "moonbit.h"
#import "apple.h"
#include "apple_native_api.h"

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
      abort();                                                               \
    }                                                                        \
  } while (0)

moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len < 0) len = 0;
  uint32_t *hdr = (uint32_t *)malloc(8 + (size_t)len * sizeof(uint16_t));
  CHECK(hdr != NULL);
  hdr[0] = (uint32_t)len;
  hdr[1] = 1;
  return (moonbit_string_t)(hdr + 2);
}

moonbit_string_t moonbit_make_string(int32_t len, uint16_t fill) {
  moonbit_string_t s = moonbit_make_string_raw(len);
  for (int32_t i = 0; i < len; i++) s[i] = fill;
  return s;
}

moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  if (len < 0) len = 0;
  uint32_t *hdr = (uint32_t *)malloc(8 + (size_t)len);
  CHECK(hdr != NULL);
  hdr[0] = (uint32_t)len;
  hdr[1] = 1;
  uint8_t *p = (uint8_t *)(hdr + 2);
  if (len > 0) memset(p, fill, (size_t)len);
  return p;
}

void moonbit_incref(void *p) {
  if (!p) return;
  ((uint32_t *)p)[-1] += 1;
}

void moonbit_decref(void *p) {
  if (!p) return;
  uint32_t *hdr = ((uint32_t *)p) - 2;
  if (hdr[1] <= 1) free(hdr);
  else hdr[1] -= 1;
}

static int g_wake_count = 0;
static void mb_post_wake(void) { g_wake_count++; }

typedef struct {
  int32_t kind;
  int32_t id;
  int32_t state;
} OutsideEvent;

static OutsideEvent g_outside[64];
static int g_outside_count = 0;

void mb_host_outside(int32_t kind, int32_t id, int32_t state) {
  CHECK(NSThread.isMainThread);
  CHECK(g_outside_count < 64);
  g_outside[g_outside_count++] = (OutsideEvent){ kind, id, state };
}

#include "post.h"
#include "apple_native.h"

static moonbit_string_t mstr_from_bytes_len(const char *s, size_t len) {
  moonbit_string_t out = moonbit_make_string_raw((int32_t)len);
  for (size_t i = 0; i < len; i++) out[i] = (uint16_t)(uint8_t)s[i];
  return out;
}

static moonbit_string_t mstr_from_utf8(const char *s) {
  moonbit_string_t out = mb_native_utf8_to_mstr_checked(s, s ? strlen(s) : 0, NULL);
  CHECK(out != NULL);
  return out;
}

static char *utf8_from_mstr(moonbit_string_t s) {
  char *out = mb_native_mstr_to_utf8(s);
  CHECK(out != NULL);
  return out;
}

static void check_result_eq(int32_t id, const char *want) {
  moonbit_string_t r = mb_host_native_result(id);
  char *got = utf8_from_mstr(r);
  CHECK(strcmp(got, want) == 0);
  free(got);
  moonbit_decref(r);
}

static dispatch_time_t wait_deadline(void) {
  return dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC);
}

static void drain_main_queue(void) {
  __block BOOL sentinel_ran = NO;
  dispatch_async(dispatch_get_main_queue(), ^{
    sentinel_ran = YES;
  });
  CFAbsoluteTime deadline = CFAbsoluteTimeGetCurrent() + 5.0;
  while (!sentinel_ran && CFAbsoluteTimeGetCurrent() < deadline) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, true);
  }
  CHECK(sentinel_ran);
}

static void reset_outside(void) {
  g_outside_count = 0;
  memset(g_outside, 0, sizeof(g_outside));
}

static void force_next_id(int32_t id) {
  pthread_mutex_lock(&g_mb_native_lock);
  g_mb_native_next_id = id;
  pthread_mutex_unlock(&g_mb_native_lock);
}

typedef struct {
  int32_t last_id;
  uint64_t last_token;
  char last_name[64];
  char last_params[128];
  int calls;
} HandlerLog;

static void sync_ok_handler(int32_t id, uint64_t token, const char *name, const char *params, void *ctx) {
  HandlerLog *log = (HandlerLog *)ctx;
  log->last_id = id;
  log->last_token = token;
  log->calls++;
  snprintf(log->last_name, sizeof(log->last_name), "%s", name);
  snprintf(log->last_params, sizeof(log->last_params), "%s", params);
  // First reply wins; second reply must be ignored.
  mb_host_native_reply(id, token, 1, "{\"ok\":true,\"text\":\"\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x9A\x80\"}");
  mb_host_native_reply(id, token, 0, "ignored-duplicate");
}

static void sync_null_ok_handler(int32_t id, uint64_t token, const char *name, const char *params, void *ctx) {
  (void)name;
  (void)params;
  (void)ctx;
  mb_host_native_reply(id, token, 1, NULL);
}

static void sync_null_fail_handler(int32_t id, uint64_t token, const char *name, const char *params, void *ctx) {
  (void)name;
  (void)params;
  (void)ctx;
  mb_host_native_reply(id, token, 0, NULL);
}

static void default_handler(int32_t id, uint64_t token, const char *name, const char *params, void *ctx) {
  if (ctx) (*(int *)ctx)++;
  char buf[256];
  snprintf(buf, sizeof(buf), "{\"via\":\"default\",\"name\":\"%s\",\"params\":%s}", name, params);
  mb_host_native_reply(id, token, 1, buf);
}

typedef struct {
  int32_t id;
  uint64_t token;
  int32_t ok;
  const char *payload;
  int delay_ms;
  int done;
  pthread_mutex_t mu;
  pthread_cond_t cv;
} AsyncReplyArg;

static void *async_reply_thread(void *arg) {
  AsyncReplyArg *a = (AsyncReplyArg *)arg;
  if (a->delay_ms > 0) usleep((useconds_t)a->delay_ms * 1000u);
  mb_host_native_reply(a->id, a->token, a->ok, a->payload);
  mb_host_native_reply(a->id, a->token, !a->ok, "second-thread-ignored");
  pthread_mutex_lock(&a->mu);
  a->done = 1;
  pthread_cond_signal(&a->cv);
  pthread_mutex_unlock(&a->mu);
  return NULL;
}

static void wait_async_done(AsyncReplyArg *a) {
  struct timeval tv;
  gettimeofday(&tv, NULL);
  struct timespec ts = { .tv_sec = tv.tv_sec + 5, .tv_nsec = (long)tv.tv_usec * 1000L };
  pthread_mutex_lock(&a->mu);
  while (!a->done) {
    int rc = pthread_cond_timedwait(&a->cv, &a->mu, &ts);
    CHECK(rc == 0 || rc == EINTR);
  }
  pthread_mutex_unlock(&a->mu);
}

typedef struct {
  int32_t id;
  uint64_t token;
} HeldCall;

static void async_hold_handler(int32_t id, uint64_t token, const char *name, const char *params, void *ctx) {
  (void)name;
  (void)params;
  HeldCall *h = (HeldCall *)ctx;
  h->id = id;
  h->token = token;
}

typedef struct {
  int outside_during_pump;
  int end_before_return;
  int calls;
} NestedLog;

static void nested_pump_handler(int32_t id, uint64_t token, const char *name, const char *params, void *ctx) {
  (void)name;
  NestedLog *log = (NestedLog *)ctx;
  log->calls++;
  mb_host_native_reply(id, token, 1, params);
  mb_host_native_reply(id, token, 0, "dup-in-handler");
  if (log->end_before_return) mb_host_native_end(id);
  drain_main_queue();
  log->outside_during_pump = g_outside_count;
}

static void test_empty_registry(void) {
  moonbit_string_t n = mstr_from_utf8("ping");
  moonbit_string_t p = mstr_from_utf8("{}");
  CHECK(mb_host_native_call(n, p) == 0);
  CHECK(mb_host_native_call(NULL, NULL) == 0);
  CHECK(mb_host_native_state(0) == -1);
  CHECK(mb_host_native_state(1) == -1);
  CHECK(mb_host_native_state(-5) == -1);
  CHECK(mb_host_native_state(INT32_MIN) == -1);
  check_result_eq(0, "");
  check_result_eq(1, "");
  check_result_eq(INT32_MAX, "");
  mb_host_native_reply(INT32_MIN, 1, 1, NULL);
  mb_host_native_reply(1, 0, 1, "zero-token");
  mb_host_native_end(0);
  mb_host_native_end(1);
  mb_host_native_end(-5);
  mb_host_native_end(INT32_MAX);
  moonbit_decref(n);
  moonbit_decref(p);
}

static void test_sync_and_duplicate_reply(void) {
  reset_outside();
  HandlerLog log = { 0 };
  mb_host_native_register("echo", sync_ok_handler, &log);
  mb_host_native_register("null_ok", sync_null_ok_handler, NULL);
  mb_host_native_register("null_fail", sync_null_fail_handler, NULL);

  moonbit_string_t name = mstr_from_utf8("echo");
  moonbit_string_t params = mstr_from_utf8("{\"msg\":\"hi\xF0\x9F\x8E\xAF\"}");
  int32_t id = mb_host_native_call(name, params);
  CHECK(id > 0);
  CHECK(log.calls == 1);
  CHECK(log.last_id == id && log.last_token != 0);
  CHECK(strcmp(log.last_name, "echo") == 0);
  CHECK(strcmp(log.last_params, "{\"msg\":\"hi\xF0\x9F\x8E\xAF\"}") == 0);
  // Reply must dispatch asynchronously onto main queue, never synchronously inside call.
  CHECK(g_outside_count == 0);
  CHECK(mb_host_native_state(id) == 1);
  check_result_eq(id, "{\"ok\":true,\"text\":\"\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x9A\x80\"}");

  drain_main_queue();
  CHECK(g_outside_count == 1);
  CHECK(g_outside[0].kind == MB_OUTSIDE_NATIVE);
  CHECK(g_outside[0].kind == 10);
  CHECK(g_outside[0].id == id);
  CHECK(g_outside[0].state == 1);

  mb_host_native_end(id);
  // Idempotent second end and cleared state/result.
  mb_host_native_end(id);
  CHECK(mb_host_native_state(id) == -1);
  check_result_eq(id, "");

  // Duplicate reply after end is ignored.
  mb_host_native_reply(id, log.last_token, 0, "after-end");
  drain_main_queue();
  CHECK(g_outside_count == 1);

  // NULL payload parity with Android Natives.java: "null" on ok, "" on fail.
  moonbit_string_t nok = mstr_from_utf8("null_ok");
  moonbit_string_t nfail = mstr_from_utf8("null_fail");
  moonbit_string_t empty = mstr_from_utf8("{}");
  int32_t id_ok = mb_host_native_call(nok, empty);
  int32_t id_fail = mb_host_native_call(nfail, empty);
  CHECK(mb_host_native_state(id_ok) == 1);
  check_result_eq(id_ok, "null");
  CHECK(mb_host_native_state(id_fail) == -1);
  check_result_eq(id_fail, "");
  drain_main_queue();
  CHECK(g_outside_count == 3);
  CHECK(g_outside[1].kind == 10 && g_outside[1].id == id_ok && g_outside[1].state == 1);
  CHECK(g_outside[2].kind == 10 && g_outside[2].id == id_fail && g_outside[2].state == -1);
  mb_host_native_end(id_ok);
  mb_host_native_end(id_fail);

  // Unmatched name while registry is non-empty fails immediately.
  moonbit_string_t missing = mstr_from_utf8("nope");
  int32_t id_miss = mb_host_native_call(missing, empty);
  CHECK(id_miss > 0);
  CHECK(mb_host_native_state(id_miss) == -1);
  check_result_eq(id_miss, "no native call nope in this app");
  drain_main_queue();
  CHECK(g_outside_count == 4);
  CHECK(g_outside[3].kind == 10 && g_outside[3].id == id_miss && g_outside[3].state == -1);
  mb_host_native_end(id_miss);

  // Unmatched long name (> 256 bytes) uses heap error buffer cleanly.
  char long_name[300];
  memset(long_name, 'x', sizeof(long_name) - 1);
  long_name[sizeof(long_name) - 1] = '\0';
  char want_long[340];
  snprintf(want_long, sizeof(want_long), "no native call %s in this app", long_name);
  moonbit_string_t mlong = mstr_from_utf8(long_name);
  int32_t id_long = mb_host_native_call(mlong, empty);
  CHECK(id_long > 0);
  CHECK(mb_host_native_state(id_long) == -1);
  check_result_eq(id_long, want_long);
  drain_main_queue();
  CHECK(g_outside_count == 5);
  CHECK(g_outside[4].kind == 10 && g_outside[4].id == id_long && g_outside[4].state == -1);
  mb_host_native_end(id_long);

  mb_host_native_unregister("echo");
  mb_host_native_unregister("null_ok");
  mb_host_native_unregister("null_fail");
  moonbit_decref(name);
  moonbit_decref(params);
  moonbit_decref(nok);
  moonbit_decref(nfail);
  moonbit_decref(empty);
  moonbit_decref(missing);
  moonbit_decref(mlong);
}

static void test_embedded_nul_rejected(void) {
  reset_outside();
  HandlerLog log = { 0 };
  int default_calls = 0;
  mb_host_native_register("echo", sync_ok_handler, &log);

  // Explicit length 11 preserves the embedded NUL instead of going through strlen.
  static const char nul_name_bytes[11] = { 'e', 'c', 'h', 'o', '\0', 's', 'u', 'f', 'f', 'i', 'x' };
  moonbit_string_t nul_name = mstr_from_bytes_len(nul_name_bytes, sizeof(nul_name_bytes));
  moonbit_string_t single_nul = mstr_from_bytes_len("\0", 1);
  moonbit_string_t trailing_nul = mstr_from_bytes_len("echo\0", 5);
  moonbit_string_t params = mstr_from_utf8("{}");

  int32_t id1 = mb_host_native_call(nul_name, params);
  CHECK(id1 > 0 && log.calls == 0);
  CHECK(mb_host_native_state(id1) == -1);
  check_result_eq(id1, "invalid native call name: contains NUL");
  drain_main_queue();
  CHECK(g_outside_count == 1 && g_outside[0].kind == 10 && g_outside[0].id == id1 && g_outside[0].state == -1);
  mb_host_native_end(id1);

  // Even with a default handler registered, embedded NUL must invoke neither named nor default handler.
  mb_host_native_register_default(default_handler, &default_calls);
  int32_t id2 = mb_host_native_call(nul_name, params);
  int32_t id3 = mb_host_native_call(single_nul, params);
  int32_t id4 = mb_host_native_call(trailing_nul, params);
  CHECK(id2 > 0 && id3 > 0 && id4 > 0);
  CHECK(log.calls == 0 && default_calls == 0);
  CHECK(mb_host_native_state(id2) == -1 && mb_host_native_state(id3) == -1 && mb_host_native_state(id4) == -1);
  check_result_eq(id2, "invalid native call name: contains NUL");
  check_result_eq(id3, "invalid native call name: contains NUL");
  check_result_eq(id4, "invalid native call name: contains NUL");
  drain_main_queue();
  CHECK(g_outside_count == 4);
  mb_host_native_end(id2);
  mb_host_native_end(id3);
  mb_host_native_end(id4);

  mb_host_native_register_default(NULL, NULL);
  mb_host_native_unregister("echo");
  moonbit_decref(nul_name);
  moonbit_decref(single_nul);
  moonbit_decref(trailing_nul);
  moonbit_decref(params);
}

static void test_nested_runloop_defers_notify(void) {
  reset_outside();
  NestedLog log = { 0 };
  mb_host_native_register("nest", nested_pump_handler, &log);
  moonbit_string_t n = mstr_from_utf8("nest");
  moonbit_string_t p = mstr_from_utf8("{\"nested\":1}");

  int32_t id1 = mb_host_native_call(n, p);
  CHECK(id1 > 0 && log.calls == 1);
  // Nested CFRunLoop pump inside handler must not deliver MB_OUTSIDE_NATIVE before handler returns.
  CHECK(log.outside_during_pump == 0);
  CHECK(g_outside_count == 0);
  CHECK(mb_host_native_state(id1) == 1);
  check_result_eq(id1, "{\"nested\":1}");
  drain_main_queue();
  CHECK(g_outside_count == 1 && g_outside[0].kind == 10 && g_outside[0].id == id1 && g_outside[0].state == 1);
  mb_host_native_end(id1);

  // Calling mb_host_native_end inside handler before return cancels deferred notification.
  reset_outside();
  log.end_before_return = 1;
  log.outside_during_pump = -1;
  int32_t id2 = mb_host_native_call(n, p);
  CHECK(id2 > 0 && log.calls == 2);
  CHECK(log.outside_during_pump == 0);
  drain_main_queue();
  CHECK(g_outside_count == 0);
  CHECK(mb_host_native_state(id2) == -1);

  mb_host_native_unregister("nest");
  moonbit_decref(n);
  moonbit_decref(p);
}

static void test_async_and_early_end(void) {
  reset_outside();
  HeldCall held = { 0 };
  mb_host_native_register("async", async_hold_handler, &held);

  moonbit_string_t name = mstr_from_utf8("async");
  moonbit_string_t params = mstr_from_utf8("{}");

  // 1. Background thread reply ok.
  int32_t id1 = mb_host_native_call(name, params);
  CHECK(id1 > 0 && held.id == id1 && held.token != 0);
  CHECK(mb_host_native_state(id1) == 0);
  check_result_eq(id1, "");

  AsyncReplyArg arg1 = {
    .id = id1,
    .token = held.token,
    .ok = 1,
    .payload = "{\"async\":1}",
    .delay_ms = 5,
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
  };
  pthread_t th1;
  CHECK(pthread_create(&th1, NULL, async_reply_thread, &arg1) == 0);
  wait_async_done(&arg1);
  pthread_join(th1, NULL);
  drain_main_queue();
  CHECK(g_outside_count == 1);
  CHECK(g_outside[0].kind == MB_OUTSIDE_NATIVE && g_outside[0].id == id1 && g_outside[0].state == 1);
  CHECK(mb_host_native_state(id1) == 1);
  check_result_eq(id1, "{\"async\":1}");
  mb_host_native_end(id1);

  // 2. Background thread reply fail with invalid UTF-8 sanitized to U+FFFD.
  int32_t id2 = mb_host_native_call(name, params);
  AsyncReplyArg arg2 = {
    .id = id2,
    .token = held.token,
    .ok = 0,
    .payload = "bad\x80!",
    .delay_ms = 5,
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
  };
  pthread_t th2;
  CHECK(pthread_create(&th2, NULL, async_reply_thread, &arg2) == 0);
  wait_async_done(&arg2);
  pthread_join(th2, NULL);
  drain_main_queue();
  CHECK(g_outside_count == 2);
  CHECK(g_outside[1].kind == 10 && g_outside[1].id == id2 && g_outside[1].state == -1);
  CHECK(mb_host_native_state(id2) == -1);
  check_result_eq(id2, "bad\xEF\xBF\xBD!");
  mb_host_native_end(id2);

  // 3. Early end before late background reply: no leak, no outside event.
  int32_t id3 = mb_host_native_call(name, params);
  uint64_t tok3 = held.token;
  mb_host_native_end(id3);
  AsyncReplyArg arg3 = {
    .id = id3,
    .token = tok3,
    .ok = 1,
    .payload = "{\"late\":true}",
    .delay_ms = 5,
    .mu = PTHREAD_MUTEX_INITIALIZER,
    .cv = PTHREAD_COND_INITIALIZER,
  };
  pthread_t th3;
  CHECK(pthread_create(&th3, NULL, async_reply_thread, &arg3) == 0);
  wait_async_done(&arg3);
  pthread_join(th3, NULL);
  drain_main_queue();
  CHECK(g_outside_count == 2);
  CHECK(mb_host_native_state(id3) == -1);

  // 4. End called right after reply before main queue drains: stale callback skipped.
  int32_t id4 = mb_host_native_call(name, params);
  mb_host_native_reply(id4, held.token, 1, "{\"raced\":true}");
  mb_host_native_end(id4);
  drain_main_queue();
  CHECK(g_outside_count == 2);

  mb_host_native_unregister("async");
  moonbit_decref(name);
  moonbit_decref(params);
}

static void test_default_unregister_and_wraparound(void) {
  reset_outside();
  int default_calls = 0;
  mb_host_native_register_default(default_handler, &default_calls);

  moonbit_string_t n = mstr_from_utf8("any.op");
  moonbit_string_t p = mstr_from_utf8("42");
  int32_t id = mb_host_native_call(n, p);
  CHECK(id > 0 && default_calls == 1);
  CHECK(mb_host_native_state(id) == 1);
  check_result_eq(id, "{\"via\":\"default\",\"name\":\"any.op\",\"params\":42}");
  drain_main_queue();
  CHECK(g_outside_count == 1 && g_outside[0].id == id && g_outside[0].state == 1);
  mb_host_native_end(id);

  // ID wraparound skips 0, negatives, and live slots.
  force_next_id(INT32_MAX);
  int32_t id_max = mb_host_native_call(n, p);
  int32_t id_wrap = mb_host_native_call(n, p);
  CHECK(id_max == INT32_MAX);
  CHECK(id_wrap == 1);
  drain_main_queue();
  CHECK(g_outside_count == 3);
  mb_host_native_end(id_max);
  mb_host_native_end(id_wrap);

  // Clearing default restores empty registry (returns 0).
  mb_host_native_register_default(NULL, NULL);
  CHECK(mb_host_native_call(n, p) == 0);
  CHECK(mb_host_native_state(1) == -1);
  check_result_eq(1, "");

  // Stale token from an ended call must be rejected even after id wraparound reuses id == 1.
  reset_outside();
  HeldCall held = { 0 };
  moonbit_string_t hn = mstr_from_utf8("hold");
  mb_host_native_register("hold", async_hold_handler, &held);
  force_next_id(1);
  int32_t old_id = mb_host_native_call(hn, p);
  uint64_t old_token = held.token;
  CHECK(old_id == 1 && old_token != 0);
  mb_host_native_reply(old_id, old_token, 1, "\"old-queued\"");
  mb_host_native_end(old_id);

  force_next_id(INT32_MAX);
  int32_t top_id = mb_host_native_call(hn, p);
  int32_t new_id = mb_host_native_call(hn, p);
  uint64_t new_token = held.token;
  CHECK(top_id == INT32_MAX && new_id == old_id && new_token != old_token);

  force_next_id(INT32_MAX);
  int32_t skip_id = mb_host_native_call(hn, p);
  CHECK(skip_id == 2);

  drain_main_queue();
  CHECK(g_outside_count == 0 && mb_host_native_state(new_id) == 0);

  // Late reply carrying old_token must not hijack new_id.
  mb_host_native_reply(old_id, old_token, 0, "late-duplicate");
  drain_main_queue();
  CHECK(g_outside_count == 0 && mb_host_native_state(new_id) == 0);
  check_result_eq(new_id, "");

  mb_host_native_reply(new_id, new_token, 1, "\"fresh\"");
  drain_main_queue();
  CHECK(g_outside_count == 1);
  CHECK(g_outside[0].kind == MB_OUTSIDE_NATIVE && g_outside[0].id == new_id && g_outside[0].state == 1);
  CHECK(mb_host_native_state(new_id) == 1);
  check_result_eq(new_id, "\"fresh\"");

  mb_host_native_end(new_id);
  mb_host_native_end(top_id);
  mb_host_native_end(skip_id);
  mb_host_native_unregister("hold");
  moonbit_decref(hn);
  moonbit_decref(n);
  moonbit_decref(p);
}

static void test_concurrent_replies_and_registry(void) {
  reset_outside();
  HeldCall held = { 0 };
  mb_host_native_register("hold", async_hold_handler, &held);
  dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
  dispatch_group_t g = dispatch_group_create();
  moonbit_string_t n = mstr_from_utf8("hold");
  moonbit_string_t p = mstr_from_utf8("{}");

  for (int i = 0; i < 32; i++) {
    int32_t id = mb_host_native_call(n, p);
    uint64_t tok = held.token;
    CHECK(id > 0 && tok != 0);
    for (int j = 0; j < 12; j++) {
      int ok = j % 2;
      dispatch_group_async(g, q, ^{
        mb_host_native_reply(id, tok, ok, ok ? "1" : "fail");
      });
    }
    CHECK(dispatch_group_wait(g, wait_deadline()) == 0);
    drain_main_queue();
    CHECK(g_outside_count == 1 && g_outside[0].kind == 10 && g_outside[0].id == id);
    int32_t st = mb_host_native_state(id);
    CHECK((st == 1 || st == -1) && g_outside[0].state == st);
    check_result_eq(id, st == 1 ? "1" : "fail");
    mb_host_native_end(id);
    reset_outside();
  }
  mb_host_native_unregister("hold");
  moonbit_decref(n);
  moonbit_decref(p);
}

static dispatch_semaphore_t g_entered;
static dispatch_semaphore_t g_proceed;
static _Atomic(int) g_phase;
static _Atomic(int) g_seen;
static int g_stable_ctx;

static void suspended_handler(int32_t id, uint64_t token, const char *name, const char *params, void *ctx) {
  (void)params;
  CHECK(strcmp(name, "swap") == 0 && ctx == &g_stable_ctx);
  dispatch_semaphore_signal(g_entered);
  CHECK(dispatch_semaphore_wait(g_proceed, wait_deadline()) == 0);
  atomic_store(&g_seen, atomic_load(&g_phase));
  mb_host_native_reply(id, token, 1, "true");
}

static void test_unregister_during_inflight(void) {
  reset_outside();
  g_entered = dispatch_semaphore_create(0);
  g_proceed = dispatch_semaphore_create(0);
  atomic_store(&g_phase, 0);
  atomic_store(&g_seen, 0);
  mb_host_native_register("swap", suspended_handler, &g_stable_ctx);
  dispatch_group_t g = dispatch_group_create();
  dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
    CHECK(dispatch_semaphore_wait(g_entered, wait_deadline()) == 0);
    mb_host_native_unregister("swap");
    mb_host_native_unregister("swap");
    mb_host_native_register("swap", sync_null_fail_handler, NULL);
    atomic_store(&g_phase, 1);
    dispatch_semaphore_signal(g_proceed);
  });
  moonbit_string_t n = mstr_from_utf8("swap");
  moonbit_string_t p = mstr_from_utf8("{}");
  int32_t id = mb_host_native_call(n, p);
  CHECK(dispatch_group_wait(g, wait_deadline()) == 0);
  CHECK(atomic_load(&g_seen) == 1);
  drain_main_queue();
  CHECK(g_outside_count == 1 && g_outside[0].id == id && g_outside[0].state == 1);
  CHECK(mb_host_native_state(id) == 1);
  check_result_eq(id, "true");
  mb_host_native_end(id);

  int32_t id2 = mb_host_native_call(n, p);
  drain_main_queue();
  CHECK(g_outside_count == 2 && g_outside[1].id == id2 && g_outside[1].state == -1);
  mb_host_native_end(id2);

  mb_host_native_register("swap", NULL, NULL);
  CHECK(mb_host_native_call(n, p) == 0);
  moonbit_decref(n);
  moonbit_decref(p);
}

static void test_native_push(void) {
  g_wake_count = 0;
  // Invalid names rejected.
  CHECK(mb_host_native_push(NULL, "{}") == 0);
  CHECK(mb_host_native_push("", "{}") == 0);
  char too_long[MB_NATIVE_PUSH_NAME_MAX + 2];
  memset(too_long, 'a', sizeof(too_long) - 1);
  too_long[sizeof(too_long) - 1] = '\0';
  CHECK(mb_host_native_push(too_long, "{}") == 0);
  CHECK(mb_host_post_take() == 0);

  // Exact boundary name accepted.
  char max_name[MB_NATIVE_PUSH_NAME_MAX + 1];
  memset(max_name, 'm', MB_NATIVE_PUSH_NAME_MAX);
  max_name[MB_NATIVE_PUSH_NAME_MAX] = '\0';
  char want_max_ch[7 + MB_NATIVE_PUSH_NAME_MAX + 1];
  snprintf(want_max_ch, sizeof(want_max_ch), "native:%s", max_name);

  CHECK(mb_host_native_push("foo", "{}") == 1);
  CHECK(mb_host_native_push("bar", NULL) == 1);
  CHECK(mb_host_native_push(max_name, "{\"n\":1}") == 1);
  CHECK(g_wake_count == 1);

  CHECK(mb_host_post_take() == 3);
  moonbit_string_t ch1 = mb_host_post_next();
  moonbit_string_t j1 = mb_host_post_json();
  char *c1 = utf8_from_mstr(ch1), *p1 = utf8_from_mstr(j1);
  CHECK(strcmp(c1, "native:foo") == 0 && strcmp(p1, "{}") == 0);
  free(c1);
  free(p1);
  moonbit_decref(ch1);
  moonbit_decref(j1);

  moonbit_string_t ch2 = mb_host_post_next();
  moonbit_string_t j2 = mb_host_post_json();
  char *c2 = utf8_from_mstr(ch2), *p2 = utf8_from_mstr(j2);
  CHECK(strcmp(c2, "native:bar") == 0 && strcmp(p2, "{}") == 0);
  free(c2);
  free(p2);
  moonbit_decref(ch2);
  moonbit_decref(j2);

  moonbit_string_t ch3 = mb_host_post_next();
  moonbit_string_t j3 = mb_host_post_json();
  char *c3 = utf8_from_mstr(ch3), *p3 = utf8_from_mstr(j3);
  CHECK(strcmp(c3, want_max_ch) == 0 && strcmp(p3, "{\"n\":1}") == 0);
  free(c3);
  free(p3);
  moonbit_decref(ch3);
  moonbit_decref(j3);

  // Concurrent background pushes: 64 distinct messages, single wake.
  g_wake_count = 0;
  dispatch_group_t g = dispatch_group_create();
  dispatch_queue_t q = dispatch_get_global_queue(QOS_CLASS_UTILITY, 0);
  for (int i = 0; i < 64; i++) {
    dispatch_group_async(g, q, ^{
      char data[32];
      snprintf(data, sizeof(data), "%d", i);
      CHECK(mb_host_native_push("events", data) == 1);
    });
  }
  CHECK(dispatch_group_wait(g, wait_deadline()) == 0);
  CHECK(mb_host_post_take() == 64 && g_wake_count == 1);
  int seen[64] = { 0 };
  for (int i = 0; i < 64; i++) {
    moonbit_string_t ch = mb_host_post_next();
    moonbit_string_t js = mb_host_post_json();
    char *cs = utf8_from_mstr(ch), *vs = utf8_from_mstr(js);
    CHECK(strcmp(cs, "native:events") == 0);
    int idx = atoi(vs);
    CHECK(idx >= 0 && idx < 64 && seen[idx]++ == 0);
    free(cs);
    free(vs);
    moonbit_decref(ch);
    moonbit_decref(js);
  }
}

static void test_take_result_utf8_and_mstr_reuse(void) {
  reset_outside();
  CHECK(mb_host_native_take_result_utf8(0) == NULL);
  CHECK(mb_host_native_take_result_utf8(999) == NULL);

  HeldCall held = { 0 };
  mb_host_native_register("hold", async_hold_handler, &held);
  moonbit_string_t n = mstr_from_utf8("hold");
  moonbit_string_t p = mstr_from_utf8("{}");

  int32_t id = mb_host_native_call(n, p);
  CHECK(id > 0 && mb_host_native_take_result_utf8(id) == NULL);

  mb_host_native_reply(id, held.token, 1, "{\"msg\":\"hi\"}");
  drain_main_queue();
  CHECK(mb_host_native_state(id) == 1);

  char *taken = mb_host_native_take_result_utf8(id);
  CHECK(taken != NULL && strcmp(taken, "{\"msg\":\"hi\"}") == 0);
  free(taken);
  CHECK(mb_host_native_take_result_utf8(id) == NULL);

  // Pre-built UTF-16 result remains readable across repeated calls even after UTF-8 transfer.
  check_result_eq(id, "{\"msg\":\"hi\"}");
  check_result_eq(id, "{\"msg\":\"hi\"}");
  mb_host_native_end(id);

  // Empty successful reply transfers as NULL (empty in take_c_str) without failing.
  int32_t id_empty = mb_host_native_call(n, p);
  mb_host_native_reply(id_empty, held.token, 1, "");
  drain_main_queue();
  CHECK(mb_host_native_state(id_empty) == 1);
  CHECK(mb_host_native_take_result_utf8(id_empty) == NULL);
  check_result_eq(id_empty, "");
  mb_host_native_end(id_empty);

  mb_host_native_unregister("hold");
  moonbit_decref(n);
  moonbit_decref(p);
}

int main(void) {
  @autoreleasepool {
    test_empty_registry();
    test_sync_and_duplicate_reply();
    test_embedded_nul_rejected();
    test_nested_runloop_defers_notify();
    test_async_and_early_end();
    test_default_unregister_and_wraparound();
    test_concurrent_replies_and_registry();
    test_unregister_during_inflight();
    test_native_push();
    test_take_result_utf8_and_mstr_reuse();
    CHECK(!g_mb_native_handlers && !g_mb_native_default);
    for (int b = 0; b < MB_NATIVE_SLOT_BUCKETS; b++) CHECK(!g_mb_native_slots[b]);
  }
  printf("apple_native_test: OK\n");
  return 0;
}
