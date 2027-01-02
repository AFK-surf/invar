// App-registered native call bridge and unsolicited push for macOS and iOS
// (packages/hostapi/src/native.pion, matching Android's dev.invar.Natives).
// Included once by apple_device.h (after post.h; mac_app.m and ios_app.m), and
// directly by standalone unit tests (packages/host/tests/apple_native_test.m).
//
// Contract:
// - When no handler is registered (no named entry and no default handler),
//   mb_host_native_call returns 0, mb_host_native_state returns -1,
//   mb_host_native_result returns "", and mb_host_native_end is a no-op.
// - Once any handler is registered, mb_host_native_call allocates a unique
//   positive id (> 0, skipping 0 on wrap) and non-zero monotonic 64-bit token,
//   records state 0 (pending), and invokes the exact named handler or the
//   default handler synchronously on the caller's thread with no lock held.
//   Names containing an embedded NUL (U+0000) fail immediately without calling
//   any named or default handler. If the registry is non-empty and no handler
//   matches `name`, the call fails immediately with "no native call <name> in
//   this app".
// - mb_host_native_reply(id, token, ok, payload_utf8) is thread-safe and
//   one-shot: only the first reply matching a live (id, token) slot takes
//   effect; duplicates, replies after mb_host_native_end(id), and stale tokens
//   after int32_t id wraparound are ignored without leaking. Replies arriving
//   while the handler invocation is still on the stack are recorded immediately
//   and their async main-queue mb_host_outside(MB_OUTSIDE_NATIVE, id, state)
//   notification is deferred until the handler returns (so nested run-loop
//   pumps cannot deliver early). If mb_host_native_end removes the slot before
//   the handler exits or before the main-queue block runs, no event fires.
// - mb_host_native_push delivers unsolicited events to ui::on_message on
//   channel "native:<name>" via mb_post_try from any thread, returning 1 only
//   when actually enqueued.
#pragma once

// Hosts with their own event loop provide mb_native_dispatch_outside.
#ifndef MB_NATIVE_CUSTOM_DISPATCH
#include <dispatch/dispatch.h>
#endif
#include <limits.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "apple_native_api.h"
#include "moonbit.h"
#include "post_api.h"
#include "utf8_sanitize.h"

_Static_assert(MB_OUTSIDE_NATIVE == 10, "MB_OUTSIDE_NATIVE must match ui outside_native (10)");

#define MB_NATIVE_SLOT_BUCKETS 64

typedef struct mb_native_handler_entry {
  char *name;
  mb_native_handler_fn fn;
  void *ctx;
  struct mb_native_handler_entry *next;
} mb_native_handler_entry;

typedef struct mb_native_call_slot {
  int32_t id;
  uint64_t gen;
  int32_t state;          // 0 pending, 1 ok, -1 fail
  int32_t replied;        // 0 waiting, 1 first reply accepted
  int32_t in_handler;     // 1 while handler invocation is on the stack
  int32_t notify_pending; // 1 if reply arrived while in_handler == 1
  char *result;                  // sanitized UTF-8 payload (may be NULL while pending, taken, or on OOM)
  size_t result_len;
  moonbit_string_t result_mstr;  // pre-built UTF-16 payload for zero-alloc mb_host_native_result
  struct mb_native_call_slot *next;
} mb_native_call_slot;

static pthread_mutex_t g_mb_native_lock = PTHREAD_MUTEX_INITIALIZER;
static mb_native_handler_entry *g_mb_native_handlers;
static mb_native_handler_fn g_mb_native_default;
static void *g_mb_native_default_ctx;
static mb_native_call_slot *g_mb_native_slots[MB_NATIVE_SLOT_BUCKETS];
static int32_t g_mb_native_next_id = 1;
static uint64_t g_mb_native_next_gen = 0;

static inline size_t mb_native_bucket(int32_t id) {
  return ((uint32_t)id) & (MB_NATIVE_SLOT_BUCKETS - 1);
}

static mb_native_call_slot *mb_native_find_slot_locked(int32_t id) {
  if (id <= 0) return NULL;
  for (mb_native_call_slot *s = g_mb_native_slots[mb_native_bucket(id)]; s; s = s->next) {
    if (s->id == id) return s;
  }
  return NULL;
}

static mb_native_call_slot *mb_native_find_slot_gen_locked(int32_t id, uint64_t token) {
  if (id <= 0 || token == 0) return NULL;
  mb_native_call_slot *s = mb_native_find_slot_locked(id);
  return (s && s->gen == token) ? s : NULL;
}

#ifndef MB_NATIVE_CUSTOM_DISPATCH
static void mb_native_dispatch_outside(int32_t id, uint64_t token, int32_t state) {
  dispatch_async(dispatch_get_main_queue(), ^{
    pthread_mutex_lock(&g_mb_native_lock);
    int live = (mb_native_find_slot_gen_locked(id, token) != NULL);
    pthread_mutex_unlock(&g_mb_native_lock);
    if (live) mb_host_outside(MB_OUTSIDE_NATIVE, id, state);
  });
}
#endif

static mb_native_handler_entry *mb_native_find_handler_locked(const char *name) {
  for (mb_native_handler_entry *e = g_mb_native_handlers; e; e = e->next) {
    if (strcmp(e->name, name) == 0) return e;
  }
  return NULL;
}

static char *mb_native_dup_bytes(const char *src, size_t len) {
  char *out = (char *)malloc(len + 1);
  if (!out) return NULL;
  if (len) memcpy(out, src, len);
  out[len] = '\0';
  return out;
}

static char *mb_native_mstr_to_utf8_ex(moonbit_string_t s, int *has_nul_out) {
  if (has_nul_out) *has_nul_out = 0;
  if (!s) return mb_native_dup_bytes("", 0);
  int32_t raw_len = Moonbit_array_length(s);
  if (raw_len <= 0) return mb_native_dup_bytes("", 0);
  size_t len = (size_t)raw_len;
  if (len > (SIZE_MAX - 1) / 3) return NULL;
  char *out = (char *)malloc(len * 3 + 1);
  if (!out) return NULL;
  size_t o = 0;
  for (size_t i = 0; i < len; i++) {
    uint32_t cp = s[i];
    if (cp == 0 && has_nul_out) *has_nul_out = 1;
    if (cp >= 0xD800 && cp <= 0xDBFF) {
      if (i + 1 < len && s[i + 1] >= 0xDC00 && s[i + 1] <= 0xDFFF) {
        cp = 0x10000 + (((cp - 0xD800) << 10) | (uint32_t)(s[i + 1] - 0xDC00));
        i++;
      } else {
        cp = 0xFFFD;
      }
    } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
      cp = 0xFFFD;
    }
    if (cp < 0x80) {
      out[o++] = (char)cp;
    } else if (cp < 0x800) {
      out[o++] = (char)(0xC0 | (cp >> 6));
      out[o++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      out[o++] = (char)(0xE0 | (cp >> 12));
      out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      out[o++] = (char)(0x80 | (cp & 0x3F));
    } else {
      out[o++] = (char)(0xF0 | (cp >> 18));
      out[o++] = (char)(0x80 | ((cp >> 12) & 0x3F));
      out[o++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      out[o++] = (char)(0x80 | (cp & 0x3F));
    }
  }
  out[o] = '\0';
  return out;
}

static char *mb_native_mstr_to_utf8(moonbit_string_t s) {
  return mb_native_mstr_to_utf8_ex(s, NULL);
}

static moonbit_string_t mb_native_utf8_to_mstr_checked(const char *p, size_t len, int *ok_out) {
  if (ok_out) *ok_out = 1;
  if (!p || len == 0) {
    moonbit_string_t empty = moonbit_make_string_raw(0);
    if (!empty && ok_out) *ok_out = 0;
    return empty;
  }
  if (len > (size_t)INT32_MAX / sizeof(uint16_t)) {
    if (ok_out) *ok_out = 0;
    return NULL;
  }
  const uint8_t *b = (const uint8_t *)p;
  uint16_t *tmp = (uint16_t *)malloc(len * sizeof(uint16_t));
  if (!tmp) {
    if (ok_out) *ok_out = 0;
    return NULL;
  }
  size_t n = 0;
  for (size_t i = 0; i < len;) {
    uint32_t c = b[i], cp = 0xFFFD;
    size_t k = 1;
    if (c < 0x80) {
      cp = c;
    } else if (c >= 0xC2 && c < 0xE0 && i + 1 < len && (b[i + 1] & 0xC0) == 0x80) {
      cp = ((c & 0x1F) << 6) | (b[i + 1] & 0x3F);
      k = 2;
    } else if (c >= 0xE0 && c < 0xF0 && i + 2 < len && (b[i + 1] & 0xC0) == 0x80 && (b[i + 2] & 0xC0) == 0x80) {
      cp = ((c & 0x0F) << 12) | ((b[i + 1] & 0x3F) << 6) | (b[i + 2] & 0x3F);
      k = 3;
      if (cp < 0x800 || (cp >= 0xD800 && cp < 0xE000)) cp = 0xFFFD;
    } else if (c >= 0xF0 && c < 0xF5 && i + 3 < len && (b[i + 1] & 0xC0) == 0x80 && (b[i + 2] & 0xC0) == 0x80 &&
               (b[i + 3] & 0xC0) == 0x80) {
      cp = ((c & 0x07) << 18) | ((b[i + 1] & 0x3F) << 12) | ((b[i + 2] & 0x3F) << 6) | (b[i + 3] & 0x3F);
      k = 4;
      if (cp < 0x10000 || cp > 0x10FFFF) cp = 0xFFFD;
    }
    if (cp >= 0x10000) {
      cp -= 0x10000;
      tmp[n++] = (uint16_t)(0xD800 + (cp >> 10));
      tmp[n++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
    } else {
      tmp[n++] = (uint16_t)cp;
    }
    i += k;
  }
  moonbit_string_t out = moonbit_make_string_raw((int32_t)n);
  if (!out) {
    free(tmp);
    if (ok_out) *ok_out = 0;
    return NULL;
  }
  if (n) memcpy(out, tmp, n * sizeof(uint16_t));
  free(tmp);
  return out;
}

void mb_host_native_unregister(const char *name) {
  if (!name || name[0] == '\0') return;
  mb_native_handler_entry *removed = NULL;
  pthread_mutex_lock(&g_mb_native_lock);
  for (mb_native_handler_entry **at = &g_mb_native_handlers; *at; at = &(*at)->next) {
    if (strcmp((*at)->name, name) == 0) {
      removed = *at;
      *at = removed->next;
      break;
    }
  }
  pthread_mutex_unlock(&g_mb_native_lock);
  if (removed) {
    free(removed->name);
    free(removed);
  }
}

void mb_host_native_register(const char *name, mb_native_handler_fn handler, void *ctx) {
  if (!name || name[0] == '\0') return;
  if (!handler) {
    mb_host_native_unregister(name);
    return;
  }
  char *name_copy = mb_native_dup_bytes(name, strlen(name));
  mb_native_handler_entry *fresh = (mb_native_handler_entry *)malloc(sizeof(*fresh));
  if (!name_copy || !fresh) {
    free(name_copy);
    free(fresh);
    return;
  }
  fresh->name = name_copy;
  fresh->fn = handler;
  fresh->ctx = ctx;
  fresh->next = NULL;

  pthread_mutex_lock(&g_mb_native_lock);
  mb_native_handler_entry *existing = mb_native_find_handler_locked(name);
  if (existing) {
    existing->fn = handler;
    existing->ctx = ctx;
    pthread_mutex_unlock(&g_mb_native_lock);
    free(name_copy);
    free(fresh);
    return;
  }
  fresh->next = g_mb_native_handlers;
  g_mb_native_handlers = fresh;
  pthread_mutex_unlock(&g_mb_native_lock);
}

void mb_host_native_register_default(mb_native_handler_fn handler, void *ctx) {
  pthread_mutex_lock(&g_mb_native_lock);
  g_mb_native_default = handler;
  g_mb_native_default_ctx = handler ? ctx : NULL;
  pthread_mutex_unlock(&g_mb_native_lock);
}

void mb_host_native_reply(int32_t id, uint64_t token, int32_t ok, const char *payload_utf8) {
  if (id <= 0 || token == 0) return;
  const char *src = payload_utf8 ? payload_utf8 : (ok ? "null" : "");
  size_t src_len = strlen(src);
  char *copy = invar_utf8_sanitize_dup(src, src_len);
  size_t copy_len = copy ? strlen(copy) : 0;
  int mstr_ok = 0;
  moonbit_string_t mstr = NULL;
  if (copy) mstr = mb_native_utf8_to_mstr_checked(copy, copy_len, &mstr_ok);
  int32_t state = (ok && copy != NULL && mstr_ok) ? 1 : -1;
  if (ok && state == -1) {
    free(copy);
    copy = NULL;
    copy_len = 0;
    moonbit_decref(mstr);
    mstr = NULL;
  }
  int dispatch_now = 0;

  pthread_mutex_lock(&g_mb_native_lock);
  mb_native_call_slot *slot = mb_native_find_slot_gen_locked(id, token);
  if (slot && !slot->replied) {
    slot->replied = 1;
    slot->state = state;
    slot->result = copy;
    slot->result_len = copy_len;
    slot->result_mstr = mstr;
    copy = NULL;
    mstr = NULL;
    if (slot->in_handler) {
      slot->notify_pending = 1;
    } else {
      dispatch_now = 1;
    }
  }
  pthread_mutex_unlock(&g_mb_native_lock);
  free(copy);
  moonbit_decref(mstr);

  if (dispatch_now) mb_native_dispatch_outside(id, token, state);
}

int32_t mb_host_native_push(const char *name, const char *json_utf8) {
  if (!name) return 0;
  size_t nlen = 0;
  while (nlen <= MB_NATIVE_PUSH_NAME_MAX && name[nlen] != '\0') nlen++;
  if (nlen == 0 || nlen > MB_NATIVE_PUSH_NAME_MAX) return 0;
  char channel[7 + MB_NATIVE_PUSH_NAME_MAX + 1];
  memcpy(channel, "native:", 7);
  memcpy(channel + 7, name, nlen);
  channel[7 + nlen] = '\0';
  const char *body = json_utf8 ? json_utf8 : "{}";
  return mb_post_try(channel, body, strlen(body), NULL, 0);
}

int32_t mb_host_native_call(moonbit_string_t name, moonbit_string_t params) {
  pthread_mutex_lock(&g_mb_native_lock);
  int empty = (g_mb_native_handlers == NULL && g_mb_native_default == NULL);
  pthread_mutex_unlock(&g_mb_native_lock);
  if (empty) return 0;

  int name_has_nul = 0;
  char *name_utf8 = mb_native_mstr_to_utf8_ex(name, &name_has_nul);
  char *params_utf8 = mb_native_mstr_to_utf8(params);
  mb_native_call_slot *slot = (mb_native_call_slot *)calloc(1, sizeof(*slot));
  if (!name_utf8 || !params_utf8 || !slot) {
    free(name_utf8);
    free(params_utf8);
    free(slot);
    return 0;
  }

  mb_native_handler_fn fn = NULL;
  void *ctx = NULL;
  int32_t id = 0;
  uint64_t token = 0;
  pthread_mutex_lock(&g_mb_native_lock);
  if (g_mb_native_handlers == NULL && g_mb_native_default == NULL) {
    pthread_mutex_unlock(&g_mb_native_lock);
    free(name_utf8);
    free(params_utf8);
    free(slot);
    return 0;
  }
  if (!name_has_nul) {
    mb_native_handler_entry *e = mb_native_find_handler_locked(name_utf8);
    if (e) {
      fn = e->fn;
      ctx = e->ctx;
    } else if (g_mb_native_default) {
      fn = g_mb_native_default;
      ctx = g_mb_native_default_ctx;
    }
  }
  for (;;) {
    int32_t cand = g_mb_native_next_id;
    if (cand <= 0) cand = 1;
    g_mb_native_next_id = (cand == INT32_MAX) ? 1 : (cand + 1);
    if (!mb_native_find_slot_locked(cand)) {
      id = cand;
      break;
    }
  }
  token = ++g_mb_native_next_gen;
  if (token == 0) token = ++g_mb_native_next_gen;
  slot->id = id;
  slot->gen = token;
  slot->in_handler = (fn != NULL);
  size_t b = mb_native_bucket(id);
  slot->next = g_mb_native_slots[b];
  g_mb_native_slots[b] = slot;
  pthread_mutex_unlock(&g_mb_native_lock);

  if (fn) {
    fn(id, token, name_utf8, params_utf8, ctx);
    int dispatch_now = 0;
    int32_t dispatch_state = -1;
    pthread_mutex_lock(&g_mb_native_lock);
    mb_native_call_slot *cur = mb_native_find_slot_gen_locked(id, token);
    if (cur) {
      cur->in_handler = 0;
      if (cur->notify_pending) {
        cur->notify_pending = 0;
        dispatch_state = cur->state;
        dispatch_now = 1;
      }
    }
    pthread_mutex_unlock(&g_mb_native_lock);
    if (dispatch_now) mb_native_dispatch_outside(id, token, dispatch_state);
  } else if (name_has_nul) {
    mb_host_native_reply(id, token, 0, "invalid native call name: contains NUL");
  } else {
    char stack_msg[256];
    int need = snprintf(stack_msg, sizeof(stack_msg), "no native call %s in this app", name_utf8);
    if (need >= 0 && (size_t)need < sizeof(stack_msg)) {
      mb_host_native_reply(id, token, 0, stack_msg);
    } else if (need > 0) {
      char *heap_msg = (char *)malloc((size_t)need + 1);
      if (heap_msg) {
        snprintf(heap_msg, (size_t)need + 1, "no native call %s in this app", name_utf8);
        mb_host_native_reply(id, token, 0, heap_msg);
        free(heap_msg);
      } else {
        mb_host_native_reply(id, token, 0, "no native call in this app");
      }
    } else {
      mb_host_native_reply(id, token, 0, "no native call in this app");
    }
  }

  free(name_utf8);
  free(params_utf8);
  return id;
}

int32_t mb_host_native_state(int32_t id) {
  if (id <= 0) return -1;
  pthread_mutex_lock(&g_mb_native_lock);
  mb_native_call_slot *slot = mb_native_find_slot_locked(id);
  int32_t state = slot ? slot->state : -1;
  pthread_mutex_unlock(&g_mb_native_lock);
  return state;
}

char *mb_host_native_take_result_utf8(int32_t id) {
  if (id <= 0) return NULL;
  char *out = NULL;
  pthread_mutex_lock(&g_mb_native_lock);
  mb_native_call_slot *slot = mb_native_find_slot_locked(id);
  if (slot && slot->result && slot->result_len > 0) {
    out = slot->result;
    slot->result = NULL;
    slot->result_len = 0;
  }
  pthread_mutex_unlock(&g_mb_native_lock);
  return out;
}

moonbit_string_t mb_host_native_result(int32_t id) {
  if (id <= 0) return moonbit_make_string_raw(0);
  moonbit_string_t out = NULL;
  pthread_mutex_lock(&g_mb_native_lock);
  mb_native_call_slot *slot = mb_native_find_slot_locked(id);
  if (slot && slot->result_mstr) {
    moonbit_incref(slot->result_mstr);
    out = slot->result_mstr;
  }
  pthread_mutex_unlock(&g_mb_native_lock);
  return out ? out : moonbit_make_string_raw(0);
}

void mb_host_native_end(int32_t id) {
  if (id <= 0) return;
  mb_native_call_slot *removed = NULL;
  pthread_mutex_lock(&g_mb_native_lock);
  size_t b = mb_native_bucket(id);
  for (mb_native_call_slot **at = &g_mb_native_slots[b]; *at; at = &(*at)->next) {
    if ((*at)->id == id) {
      removed = *at;
      *at = removed->next;
      break;
    }
  }
  pthread_mutex_unlock(&g_mb_native_lock);
  if (removed) {
    free(removed->result);
    moonbit_decref(removed->result_mstr);
    free(removed);
  }
}
