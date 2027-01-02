// Included by ohos_app.c after js_args. The shell is installed before the
// app starts, like shell_fn, and lives for the process.
#pragma once

static napi_threadsafe_function bridge_fn;

typedef struct {
  const char *op;
  int id, option;
  char *name, *mime, *path, *text;
} bridge_message;

static void bridge_free(bridge_message *m) {
  free(m->name);
  free(m->mime);
  free(m->path);
  free(m->text);
  free(m);
}

static void bridge_js(napi_env env, napi_value fn, void *ctx, void *data) {
  (void)ctx;
  bridge_message *m = data;
  napi_value args[7], receiver, out;
  int sent = env && fn && napi_get_undefined(env, &receiver) == napi_ok &&
      napi_create_string_utf8(env, m->op, NAPI_AUTO_LENGTH, &args[0]) == napi_ok &&
      napi_create_int32(env, m->id, &args[1]) == napi_ok &&
      napi_create_int32(env, m->option, &args[2]) == napi_ok &&
      napi_create_string_utf8(env, m->name, NAPI_AUTO_LENGTH, &args[3]) == napi_ok &&
      napi_create_string_utf8(env, m->mime, NAPI_AUTO_LENGTH, &args[4]) == napi_ok &&
      napi_create_string_utf8(env, m->path, NAPI_AUTO_LENGTH, &args[5]) == napi_ok &&
      napi_create_string_utf8(env, m->text, NAPI_AUTO_LENGTH, &args[6]) == napi_ok &&
      napi_call_function(env, receiver, fn, 7, args, &out) == napi_ok;
  if (!sent) {
    if (!strcmp(m->op, "native"))
      mb_host_native_reply(m->id, strtoull(m->path, NULL, 10), 0, "native dispatch failed");
    if (!strcmp(m->op, "pick")) pick_done(m->id);
    if (!strcmp(m->op, "keep")) keep_done(m->id, -1, NULL);
  }
  bridge_free(m);
}

static int bridge_send(const char *op, int id, int option, const char *name, const char *mime,
                       const char *path, const char *text) {
  if (!bridge_fn) return 0;
  bridge_message *m = malloc(sizeof *m);
  if (!m) return 0;
  *m = (bridge_message){op, id, option, strdup(name), strdup(mime), strdup(path), strdup(text)};
  if (m->name && m->mime && m->path && m->text &&
      napi_call_threadsafe_function(bridge_fn, m, napi_tsfn_nonblocking) == napi_ok) return 1;
  bridge_free(m);
  return 0;
}

static napi_value js_bridge(napi_env env, napi_callback_info info) {
  napi_value v[4], name;
  if (bridge_fn || !js_args(env, info, v, 4)) return NULL;
  char *cache = js_string(env, v[0]), *downloads = js_string(env, v[1]), *files = js_string(env, v[2]);
  if (cache && downloads && files) {
    bridge_cache = cache;
    bridge_downloads = downloads;
    bridge_files = files;
    // First install only, before any writer can start.
    char root[PATH_MAX];
    if (share_root(root)) share_sweep(root, 1);
    napi_threadsafe_function fn;
    if (napi_create_string_utf8(env, "invar.bridge", NAPI_AUTO_LENGTH, &name) == napi_ok &&
        napi_create_threadsafe_function(env, v[3], NULL, name, 0, 1, NULL, NULL, NULL, bridge_js, &fn) == napi_ok) {
      bridge_fn = fn;
      return NULL;
    }
    bridge_cache = bridge_downloads = bridge_files = NULL;
  }
  free(cache);
  free(downloads);
  free(files);
  return NULL;
}

static napi_value js_register(napi_env env, napi_callback_info info) {
  napi_value v[2];
  bool enabled;
  if (!js_args(env, info, v, 2) || napi_get_value_bool(env, v[1], &enabled) != napi_ok) return NULL;
  char *name = js_string(env, v[0]);
  if (name) mb_host_native_register(name, enabled ? bridge_native : NULL, NULL);
  free(name);
  return NULL;
}

static napi_value js_reply(napi_env env, napi_callback_info info) {
  napi_value v[4];
  int32_t id;
  bool ok;
  if (!js_args(env, info, v, 4) || napi_get_value_int32(env, v[0], &id) != napi_ok ||
      napi_get_value_bool(env, v[2], &ok) != napi_ok) return NULL;
  char *token = js_string(env, v[1]), *body = js_string(env, v[3]);
  if (token) mb_host_native_reply(id, strtoull(token, NULL, 10), ok && body, body);
  free(token);
  free(body);
  return NULL;
}

static napi_value js_picked(napi_env env, napi_callback_info info) {
  napi_value v[5], result;
  int32_t id, fd;
  int64_t size;
  size_t len;
  void *bytes;
  int ok = 0;
  if (js_args(env, info, v, 5) && napi_get_value_int32(env, v[0], &id) == napi_ok &&
      napi_get_value_int32(env, v[2], &fd) == napi_ok && napi_get_value_int64(env, v[3], &size) == napi_ok &&
      napi_get_arraybuffer_info(env, v[4], &bytes, &len) == napi_ok) {
    char *name = js_string(env, v[1]);
    ok = pick_add(id, name, fd, size, bytes, len);
    free(name);
  }
  napi_create_int32(env, ok, &result);
  return result;
}

static napi_value js_pick_done(napi_env env, napi_callback_info info) {
  napi_value v[1], result;
  int32_t id;
  int done = js_args(env, info, v, 1) && napi_get_value_int32(env, v[0], &id) == napi_ok && pick_done(id);
  napi_get_boolean(env, done, &result);
  return result;
}

static napi_value js_kept(napi_env env, napi_callback_info info) {
  napi_value v[3];
  int32_t id, state;
  if (!js_args(env, info, v, 3) || napi_get_value_int32(env, v[0], &id) != napi_ok ||
      napi_get_value_int32(env, v[1], &state) != napi_ok) return NULL;
  char *where = js_string(env, v[2]);
  keep_done(id, state, where);
  free(where);
  return NULL;
}

static napi_value js_post_bytes(napi_env env, napi_callback_info info) {
  napi_value v[3], result;
  void *bytes;
  size_t len;
  int ok = 0;
  if (js_args(env, info, v, 3) && napi_get_arraybuffer_info(env, v[2], &bytes, &len) == napi_ok) {
    char *channel = js_string(env, v[0]), *json = js_string(env, v[1]);
    if (channel && json) ok = mb_post_try(channel, json, strlen(json), bytes, len);
    free(channel);
    free(json);
  }
  napi_get_boolean(env, ok, &result);
  return result;
}

static void bridge_exports(napi_env env, napi_value exports) {
  static const napi_property_descriptor calls[] = {
      {"bridge", NULL, js_bridge, NULL, NULL, NULL, napi_default, NULL},
      {"registerNative", NULL, js_register, NULL, NULL, NULL, napi_default, NULL},
      {"reply", NULL, js_reply, NULL, NULL, NULL, napi_default, NULL},
      {"picked", NULL, js_picked, NULL, NULL, NULL, napi_default, NULL},
      {"pickDone", NULL, js_pick_done, NULL, NULL, NULL, napi_default, NULL},
      {"kept", NULL, js_kept, NULL, NULL, NULL, napi_default, NULL},
      {"postBytes", NULL, js_post_bytes, NULL, NULL, NULL, napi_default, NULL},
  };
  napi_define_properties(env, exports, sizeof calls / sizeof *calls, calls);
}
