// EXPERIMENT (cdp probe, never for main): which of the probe's orders a view_tell 99 text is (win_views.cpp
// cdp_probe), apart from any WebView2 so it can be checked anywhere (tests/cdp_probe_ops_test.c). An absent key is
// absent: mini_json's jtext answers "" for one, which is not to be taken for a key that is there.
#pragma once
#include "mini_json.h"

enum {
  CDP_OP_UNKNOWN = 0,
  CDP_OP_CALL,
  CDP_OP_LISTEN,
  CDP_OP_INFO,
  CDP_OP_DEVTOOLS,
  CDP_OP_STATE,
  CDP_OP_OFFTHREAD,
  CDP_OP_ATTACH,
  CDP_OP_CREATE,
  CDP_OP_LATENCY,
  CDP_OP_WHERE,
  CDP_OP_STORAGE_CTX,
  CDP_OP_PREVIEW,
  CDP_OP_LOAD_RETRY,
  CDP_OP_XCTX,
};

// a key's text where the key is there and is text; else NULL
static const char *cdp_str(const jv *o, const char *key) {
  const jv *v = jget(o, key);
  return v && v->kind == 's' ? v->s : NULL;
}

static int cdp_op_of(const jv *o) {
  const char *s;
  if ((s = cdp_str(o, "call")) && *s) return CDP_OP_CALL;
  if ((s = cdp_str(o, "listen")) && *s) return CDP_OP_LISTEN;
  if (jget(o, "info")) return CDP_OP_INFO;
  if (jget(o, "devtools") && jget(o, "devtools")->kind == 'n') return CDP_OP_DEVTOOLS;
  if ((s = cdp_str(o, "state")) && *s) return CDP_OP_STATE;
  if ((s = cdp_str(o, "offthread")) && *s) return CDP_OP_OFFTHREAD;
  if (jget(o, "attach_other")) return CDP_OP_ATTACH;
  if (jget(o, "create_close")) return CDP_OP_CREATE;
  if (jget(o, "latency") && jget(o, "latency")->kind == 'n') return CDP_OP_LATENCY;
  if (jget(o, "where")) return CDP_OP_WHERE;
  if (jget(o, "storage_ctx")) return CDP_OP_STORAGE_CTX;
  if (jget(o, "preview")) return CDP_OP_PREVIEW;
  if (jget(o, "load_retry") && jget(o, "load_retry")->kind == 'n') return CDP_OP_LOAD_RETRY;
  if (jget(o, "xctx") && jget(o, "xctx")->kind == 'n') return CDP_OP_XCTX;
  return CDP_OP_UNKNOWN;
}

static const char *cdp_op_name(int op) {
  static const char *names[] = {"unknown", "call",   "listen", "info",    "devtools", "state",
                                "offthread", "attach", "create", "latency", "where", "storage_ctx", "preview", "load_retry", "xctx"};
  return op >= 0 && op <= CDP_OP_XCTX ? names[op] : "unknown";
}
