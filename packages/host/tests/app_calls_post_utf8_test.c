// Standalone C unit test for pure-UTF-8 `app_calls.h` (`invar_host_app_calls_utf8`)
// and `post.h` (`invar_host_post_next_utf8` / `invar_host_post_json_utf8`), including
// exact UTF-8 sanitization parity against legacy UTF-16 `post_string`.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(cond)                                                          \
  do {                                                                       \
    if (!(cond)) {                                                           \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);        \
      abort();                                                               \
    }                                                                        \
  } while (0)

#include "moonbit.h"

// Minimal MoonBit header allocator for standalone testing of app_calls.h + post.h.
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

#include "app_calls.h"
#include "post.h"
#include "utf8_sanitize.h"

static int g_legacy_said_hits = 0;
static int g_legacy_tell_hits = 0;
static moonbit_string_t legacy_said(moonbit_string_t name) {
  (void)name;
  g_legacy_said_hits++;
  moonbit_string_t r = moonbit_make_string_raw(3);
  r[0] = 'o';
  r[1] = 'l';
  r[2] = 'd';
  return r;
}
static void legacy_tell(moonbit_string_t name, moonbit_string_t arg) {
  (void)name;
  (void)arg;
  g_legacy_tell_hits++;
}

static char g_last_tell_name[128];
static char g_last_tell_arg[128];
static int g_utf8_tell_hits = 0;

static void utf8_said(
    const char *name,
    size_t name_len,
    invar_utf8_sink_fn reply,
    void *reply_ctx) {
  if (name_len == 4 && memcmp(name, "ping", 4) == 0) {
    const char *msg = "pong:\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x9A\x80"; // pong:中文🚀
    reply(reply_ctx, msg, strlen(msg));
  } else if (name_len == 5 && memcmp(name, "twice", 5) == 0) {
    reply(reply_ctx, "first", 5);
    reply(reply_ctx, "second", 6);
  } else if (name_len == 4 && memcmp(name, "null", 4) == 0) {
    reply(reply_ctx, NULL, 99);
  } else if (name_len == 4 && memcmp(name, "omit", 4) == 0) {
    // intentionally omit reply -> caller yields ""
  } else if (name_len == 8 && memcmp(name, "bad_utf8", 8) == 0) {
    const char raw[8] = {'a', (char)0x80, (char)0xED, (char)0xA0, (char)0x80, 'b', (char)0xF0, (char)0x9F};
    reply(reply_ctx, raw, sizeof(raw));
  }
}

static void utf8_tell(
    const char *name,
    size_t name_len,
    const char *arg,
    size_t arg_len) {
  g_utf8_tell_hits++;
  CHECK(name_len < sizeof(g_last_tell_name));
  CHECK(arg_len < sizeof(g_last_tell_arg));
  memcpy(g_last_tell_name, name, name_len);
  g_last_tell_name[name_len] = '\0';
  memcpy(g_last_tell_arg, arg, arg_len);
  g_last_tell_arg[arg_len] = '\0';
}

static void test_app_calls_utf8(void) {
  // 1. Unregistered returns 0 (fall through to legacy).
  char *out = NULL;
  CHECK(invar_host_app_said_utf8("ping", 4, invar_utf8_sink_copy, &out) == 0);
  CHECK(out == NULL);
  CHECK(invar_host_app_tell_utf8("k", 1, "v", 1) == 0);

  // 2. Register both legacy and UTF-8: UTF-8 must take precedence and never invoke legacy.
  mb_host_app_calls(legacy_said, legacy_tell);
  invar_host_app_calls_utf8(utf8_said, utf8_tell);

  // Pass non-NUL-terminated slices ("pingXXXX" with len=4) to verify length-bounded reading.
  const char slice_ping[8] = {'p', 'i', 'n', 'g', 'X', 'X', 'X', 'X'};
  CHECK(invar_host_app_said_utf8(slice_ping, 4, invar_utf8_sink_copy, &out) == 1);
  CHECK(out != NULL);
  CHECK(strcmp(out, "pong:\xE4\xB8\xAD\xE6\x96\x87\xF0\x9F\x9A\x80") == 0);
  free(out);
  out = NULL;
  CHECK(g_legacy_said_hits == 0);

  // Double reply: last call wins without leaking earlier allocation.
  CHECK(invar_host_app_said_utf8("twice", 5, invar_utf8_sink_copy, &out) == 1);
  CHECK(out != NULL && strcmp(out, "second") == 0);
  free(out);
  out = NULL;

  // NULL buffer with nonzero length yields empty string safely.
  CHECK(invar_host_app_said_utf8("null", 4, invar_utf8_sink_copy, &out) == 1);
  CHECK(out != NULL && strcmp(out, "") == 0);
  free(out);
  out = NULL;

  // Omitted reply leaves slot NULL (bridge converts to "").
  CHECK(invar_host_app_said_utf8("omit", 4, invar_utf8_sink_copy, &out) == 1);
  CHECK(out == NULL);

  // Malformed UTF-8 in said reply is sanitized to U+FFFD via production invar_utf8_sink_copy.
  CHECK(invar_host_app_said_utf8("bad_utf8", 8, invar_utf8_sink_copy, &out) == 1);
  CHECK(out != NULL);
  CHECK(strcmp(out, "a\xEF\xBF\xBD\xEF\xBF\xBD" "b\xEF\xBF\xBD\xEF\xBF\xBD") == 0);
  free(out);
  out = NULL;

  // Non-NUL-terminated tell slices (including CJK/emoji).
  const char t_name[10] = {'a', 'c', 't', '_', '1', 'Z', 'Z', 'Z', 'Z', 'Z'};
  const char t_arg[] = "\xE7\x8A\xB6\xE6\x80\x81\xF0\x9F\x8E\xAFTRAILING"; // 状态🎯 + TRAILING
  CHECK(invar_host_app_tell_utf8(t_name, 5, t_arg, 10) == 1);
  CHECK(g_utf8_tell_hits == 1);
  CHECK(g_legacy_tell_hits == 0);
  CHECK(strcmp(g_last_tell_name, "act_1") == 0);
  CHECK(strcmp(g_last_tell_arg, "\xE7\x8A\xB6\xE6\x80\x81\xF0\x9F\x8E\xAF") == 0);

  // 3. Clearing UTF-8 callbacks restores legacy fallback cleanly.
  invar_host_app_calls_utf8(NULL, NULL);
  CHECK(invar_host_app_said_utf8("ping", 4, invar_utf8_sink_copy, &out) == 0);
  CHECK(invar_host_app_tell_utf8("k", 1, "v", 1) == 0);
  moonbit_string_t mname = moonbit_make_string_raw(1);
  mname[0] = 'x';
  moonbit_string_t lr = mb_host_app_said(mname);
  CHECK(Moonbit_array_length(lr) == 3 && lr[0] == 'o' && lr[1] == 'l' && lr[2] == 'd');
  CHECK(g_legacy_said_hits == 1);
  mb_host_app_tell(mname, lr);
  CHECK(g_legacy_tell_hits == 1);
  moonbit_decref(mname);
  moonbit_decref(lr);
  mb_host_app_calls(NULL, NULL);
}

// Reference UTF-16 -> UTF-8 encoder for parity checking `post_utf8_sanitized` vs legacy `post_string`.
static char *utf16_to_utf8_ref(moonbit_string_t s) {
  int32_t n = Moonbit_array_length(s);
  char *buf = (char *)malloc((size_t)n * 4 + 1);
  CHECK(buf != NULL);
  size_t k = 0;
  for (int32_t i = 0; i < n; i++) {
    uint32_t cp = s[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < n) {
      uint32_t lo = s[i + 1];
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
        i++;
      }
    }
    if (cp < 0x80) {
      buf[k++] = (char)cp;
    } else if (cp < 0x800) {
      buf[k++] = (char)(0xC0 | (cp >> 6));
      buf[k++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      buf[k++] = (char)(0xE0 | (cp >> 12));
      buf[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      buf[k++] = (char)(0x80 | (cp & 0x3F));
    } else {
      buf[k++] = (char)(0xF0 | (cp >> 18));
      buf[k++] = (char)(0x80 | ((cp >> 12) & 0x3F));
      buf[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      buf[k++] = (char)(0x80 | (cp & 0x3F));
    }
  }
  buf[k] = '\0';
  return buf;
}

static void check_post_parity(const uint8_t *raw, size_t len, const char *label) {
  moonbit_string_t u16 = post_string((const char *)raw, len);
  char *ref = utf16_to_utf8_ref(u16);
  char *got = invar_utf8_sanitize_dup((const char *)raw, len);
  CHECK(got != NULL);
  if (strcmp(ref, got) != 0) {
    fprintf(stderr, "FAIL invar_utf8_sanitize_dup parity on %s\n", label);
    abort();
  }
  free(ref);
  free(got);
  moonbit_decref(u16);
}

static void test_post_utf8(void) {
  // 1. Byte-for-byte sanitization parity across valid & malformed UTF-8 cases.
  const uint8_t s_ascii[] = "{\"ok\":true,\"n\":42}";
  const uint8_t s_cjk_emoji[] = "\xE4\xB8\xAD\xE6\x96\x87+\xF0\x9F\x9A\x80+\xC3\xA9"; // 中文+🚀+é
  const uint8_t s_lone_cont[] = {'a', 0x80, 'b'};
  const uint8_t s_overlong2[] = {0xC0, 0xAF, '!'};
  const uint8_t s_overlong3[] = {0xE0, 0x80, 0xAF, '!'};
  const uint8_t s_surrogate[] = {0xED, 0xA0, 0x80, 'x'};
  const uint8_t s_overlong4[] = {0xF0, 0x80, 0x80, 0xAF};
  const uint8_t s_above_max[] = {0xF4, 0x90, 0x80, 0x80, 'z'};
  const uint8_t s_trunc2[] = {'A', 0xC2};
  const uint8_t s_trunc3[] = {'A', 0xE4, 0xB8};
  const uint8_t s_trunc4[] = {'A', 0xF0, 0x9F, 0x9A};

  check_post_parity((const uint8_t *)"", 0, "empty");
  check_post_parity(s_ascii, sizeof(s_ascii) - 1, "ascii");
  check_post_parity(s_cjk_emoji, sizeof(s_cjk_emoji) - 1, "cjk_emoji");
  check_post_parity(s_lone_cont, sizeof(s_lone_cont), "lone_cont");
  check_post_parity(s_overlong2, sizeof(s_overlong2), "overlong2");
  check_post_parity(s_overlong3, sizeof(s_overlong3), "overlong3");
  check_post_parity(s_surrogate, sizeof(s_surrogate), "surrogate");
  check_post_parity(s_overlong4, sizeof(s_overlong4), "overlong4");
  check_post_parity(s_above_max, sizeof(s_above_max), "above_max");
  check_post_parity(s_trunc2, sizeof(s_trunc2), "trunc2");
  check_post_parity(s_trunc3, sizeof(s_trunc3), "trunc3");
  check_post_parity(s_trunc4, sizeof(s_trunc4), "trunc4");

  // 2. End-to-end FIFO queue, wake coalescing, drop, and binary payload.
  g_wake_count = 0;
  const char *j1 = "{\"msg\":\"\xE4\xBD\xA0\xE5\xA5\xBD\xF0\x9F\x8C\x8D\"}";
  const uint8_t b1[3] = {0xDE, 0xAD, 0xBE};
  mb_post("core", j1, strlen(j1), b1, sizeof(b1));
  mb_post("dropme", "{\"x\":1}", 7, NULL, 0);
  mb_post("core", "{\"n\":2}", 7, NULL, 0);
  CHECK(g_wake_count == 1); // coalesced wake on first queued item

  mb_post_drop("dropme");
  CHECK(mb_host_post_take() == 2);

  char *c1 = invar_host_post_next_utf8();
  char *p1 = invar_host_post_json_utf8();
  moonbit_bytes_t mb1 = mb_host_post_bytes();
  CHECK(strcmp(c1, "core") == 0);
  CHECK(strcmp(p1, j1) == 0);
  CHECK(Moonbit_array_length(mb1) == 3 && mb1[0] == 0xDE && mb1[1] == 0xAD && mb1[2] == 0xBE);
  free(c1);
  free(p1);
  moonbit_decref(mb1);

  char *c2 = invar_host_post_next_utf8();
  char *p2 = invar_host_post_json_utf8();
  moonbit_bytes_t mb2 = mb_host_post_bytes();
  CHECK(strcmp(c2, "core") == 0);
  CHECK(strcmp(p2, "{\"n\":2}") == 0);
  CHECK(Moonbit_array_length(mb2) == 0);
  free(c2);
  free(p2);
  moonbit_decref(mb2);

  // Drained queue returns empty strings safely.
  char *c3 = invar_host_post_next_utf8();
  char *p3 = invar_host_post_json_utf8();
  CHECK(strcmp(c3, "") == 0 && strcmp(p3, "") == 0);
  CHECK(mb_host_post_peek_bytes() == -1);
  CHECK(mb_post_pending() == 0);
  free(c3);
  free(p3);

  // 3. O(1) splice with 1,000 items, partial popping, pre-copy peek_bytes, pending(), and UTF-8 drop.
  for (int i = 0; i < 1000; i++) {
    char buf[32];
    int n = snprintf(buf, sizeof(buf), "{\"i\":%d}", i);
    mb_post("core", buf, (size_t)n, NULL, 0);
  }
  CHECK(mb_post_pending() == 1);
  CHECK(mb_host_post_take() == 1000);
  // Pop 1 item at a time with repeated post_take() calls and interleaved arrivals.
  for (int i = 0; i < 1000; i++) {
    char expected[32];
    int en = snprintf(expected, sizeof(expected), "{\"i\":%d}", i);
    CHECK(mb_host_post_peek_bytes() == (int32_t)(4 + en));
    CHECK(mb_post_pending() == 1);
    char *ch = invar_host_post_next_utf8();
    char *js = invar_host_post_json_utf8();
    CHECK(strcmp(ch, "core") == 0);
    CHECK(strcmp(js, expected) == 0);
    free(ch);
    free(js);
    if (i == 500) {
      mb_post("side", "{\"s\":1}", 7, NULL, 0);
      CHECK(mb_host_post_take() == 500); // 499 remaining core + 1 side at tail
    }
  }
  // Remaining item is "side" in strict FIFO order.
  CHECK(mb_host_post_peek_bytes() == 4 + 7);
  CHECK(mb_post_pending() == 1);
  char *cs = invar_host_post_next_utf8();
  char *js = invar_host_post_json_utf8();
  CHECK(strcmp(cs, "side") == 0 && strcmp(js, "{\"s\":1}") == 0);
  free(cs);
  free(js);
  CHECK(mb_host_post_peek_bytes() == -1);
  CHECK(mb_post_pending() == 0);

  // 4. Pre-copy peek_bytes with 1 MB payload + invar_host_post_drop_utf8 across post_taken & post_head.
  const size_t big_len = 1024 * 1024;
  char *big = (char *)malloc(big_len);
  CHECK(big != NULL);
  memset(big, 'x', big_len);
  mb_post("core", "{\"small\":1}", 11, NULL, 0);
  mb_post("core", big, big_len, NULL, 0);
  mb_post("keep", "{\"k\":1}", 7, NULL, 0);
  CHECK(mb_host_post_take() == 3);
  mb_post("core", "{\"head\":2}", 10, NULL, 0); // stays in post_head
  // Pop small item, then verify peek_bytes reports 1 MB without copying/popping it.
  char *s_ch = invar_host_post_next_utf8();
  free(s_ch);
  CHECK(mb_host_post_peek_bytes() == (int32_t)(4 + big_len));
  // Drop "core" across both post_taken and post_head; "keep" survives intact.
  invar_host_post_drop_utf8("core", 4);
  CHECK(mb_host_post_take() == 1);
  CHECK(mb_host_post_peek_bytes() == 4 + 7);
  char *k_ch = invar_host_post_next_utf8();
  char *k_js = invar_host_post_json_utf8();
  CHECK(strcmp(k_ch, "keep") == 0 && strcmp(k_js, "{\"k\":1}") == 0);
  free(k_ch);
  free(k_js);
  CHECK(mb_host_post_peek_bytes() == -1);
  CHECK(mb_post_pending() == 0);
  free(big);
}

int main(void) {
  test_app_calls_utf8();
  test_post_utf8();
  printf("app_calls_post_utf8_test: all assertions passed\n");
  return 0;
}
