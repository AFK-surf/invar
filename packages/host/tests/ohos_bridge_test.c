// cc -std=gnu11 -Wall -Wextra -Werror -pthread -Ipackages/host/compat -Ipackages/host/native \
//    packages/host/tests/ohos_bridge_test.c -o ohos_bridge_test
#include <assert.h>
#include <stdio.h>
#include <unistd.h>
#include "linux.h"
#include "post.h"

static void mb_post_wake(void) {}
static int app_thread;
static int on_app_thread(void) { return app_thread; }
static void mb_host_request_frame(void) {}
static int events, last_kind, last_id, last_state;
static uint64_t generation;

static void bridge_event(int kind, int id, int state, uint64_t token) {
  events++;
  last_kind = kind;
  last_id = id;
  last_state = state;
  generation = token;
}

#include "ohos_bridge.h"

static void *array(int len, size_t width) {
  uint32_t *p = calloc(1, 8 + (len + 1) * width);
  assert(p);
  p[0] = len;
  p[1] = 1;
  return p + 2;
}

moonbit_string_t moonbit_make_string_raw(int32_t len) { return array(len, 2); }
moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) { return memset(array(len, 1), fill, len); }
void moonbit_incref(void *p) { if (p) ++((uint32_t *)p)[-1]; }
void moonbit_decref(void *p) { if (p && !--((uint32_t *)p)[-1]) free((uint32_t *)p - 2); }
moonbit_string_t pion_mb_str_from_utf8(const char *s, int64_t n) {
  return mb_native_utf8_to_mstr_checked(s, n, NULL);
}
moonbit_bytes_t pion_mb_bytes_from_raw(const uint8_t *p, int64_t n) {
  moonbit_bytes_t b = moonbit_make_bytes(n, 0);
  if (n) memcpy(b, p, n);
  return b;
}

static void check_string(moonbit_string_t s, const char *expected) {
  char *got = mb_native_mstr_to_utf8(s);
  assert(got && !strcmp(got, expected));
  free(got);
  moonbit_decref(s);
}

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static int staged, awake;
static uint64_t token_sent;

static int bridge_send(const char *op, int id, int option, const char *name, const char *mime,
                       const char *path, const char *text) {
  (void)mime;
  if (!strcmp(op, "native")) {
    assert(!strcmp(name, "echo") && !strcmp(text, "{}"));
    token_sent = strtoull(path, NULL, 10);
  } else if (!strcmp(op, "awake")) {
    awake = option;
  } else if (!strcmp(op, "share") && !*path) {
    assert(!strcmp(text, "echo"));
  } else if (strcmp(op, "pick")) {
    assert(!strcmp(name, "data.bin") && (!strcmp(op, "share") || !strcmp(op, "keep")));
    assert((strstr(path, "/invar-share/invar-") != NULL) == !option);
    FILE *in = fopen(path, "rb");
    char bytes[8];
    assert(in && fread(bytes, 1, sizeof bytes, in) == 6 && !memcmp(bytes, "a\0ba\0b", 6));
    fclose(in);
    assert(!unlink(path));
    char *dir = strdup(path);
    *strrchr(dir, '/') = 0;
    assert(!rmdir(dir));
    free(dir);
    if (option) keep_done(id, option == 2 ? 2 : 1, "file://export");
    pthread_mutex_lock(&lock);
    staged = id;
    pthread_cond_signal(&ready);
    pthread_mutex_unlock(&lock);
  }
  return 1;
}

static void await_stage(int id) {
  pthread_mutex_lock(&lock);
  while (staged != id) pthread_cond_wait(&ready, &lock);
  pthread_mutex_unlock(&lock);
}

static void sync_reply(int32_t id, uint64_t token, const char *name, const char *params, void *ctx) {
  (void)ctx;
  assert(!strcmp(name, "echo") && !strcmp(params, "{}"));
  mb_host_native_reply(id, token, 1, "true");
  assert(!events);
}

static void *async_reply(void *arg) {
  int id = *(int *)arg;
  mb_host_native_reply(id, token_sent, 0, "failed");
  mb_host_native_reply(id, token_sent, 1, "true");
  return NULL;
}

static void native_calls(void) {
  moonbit_string_t name = bridge_string("echo"), params = bridge_string("{}");
  assert(!mb_host_native_call(name, params));
  mb_host_native_register("echo", sync_reply, NULL);
  int id = mb_host_native_call(name, params);
  assert(events == 1 && last_kind == 10 && last_id == id && last_state == 1);
  assert(bridge_live(10, id, generation));
  check_string(mb_host_native_result(id), "true");
  mb_host_native_end(id);
  assert(!bridge_live(10, id, generation));
  mb_host_native_register("echo", bridge_native, NULL);
  id = mb_host_native_call(name, params);
  mb_host_native_reply(id, generation, 1, "stale");
  assert(!mb_host_native_state(id) && events == 1);
  pthread_t thread;
  assert(!pthread_create(&thread, NULL, async_reply, &id));
  assert(!pthread_join(thread, NULL));
  assert(events == 2 && last_state == -1 && mb_host_native_state(id) == -1);
  check_string(mb_host_native_result(id), "failed");
  mb_host_native_end(id);
  mb_host_native_unregister("echo");
  assert(mb_host_share(name, NULL, NULL, NULL));
  mb_host_keep_awake(1);
  assert(awake);
  mb_host_keep_awake(0);
  assert(!awake);
  moonbit_decref(name);
  moonbit_decref(params);
}

static void check_saved(const char *dir, const char *name) {
  char path[PATH_MAX];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  FILE *in = fopen(path, "rb");
  char bytes[4];
  assert(in && fread(bytes, 1, sizeof bytes, in) == 3 && !memcmp(bytes, "a\0b", 3));
  fclose(in);
  assert(!unlink(path));
}

static void save_files(moonbit_string_t name, moonbit_bytes_t data) {
  char over[PATH_MAX], sandbox[PATH_MAX], absent[PATH_MAX];
  snprintf(over, sizeof over, "%s/override", bridge_files);
  snprintf(sandbox, sizeof sandbox, "%s/Downloads", bridge_files);
  snprintf(absent, sizeof absent, "%s/missing/dir", bridge_files);
  assert(!mkdir(over, 0700));
  assert(!setenv("INVAR_DOWNLOADS_DIR", over, 1));
  app_thread = 1;
  assert(mb_host_save_file(name, data));
  assert(mb_host_save_file(name, data));
  assert(mb_host_save_file(name, data));
  check_saved(over, "data.bin");
  check_saved(over, "data (2).bin");
  check_saved(over, "data (3).bin");
  assert(!rmdir(over));
  assert(!setenv("INVAR_DOWNLOADS_DIR", absent, 1));
  assert(mb_host_save_file(name, data));
  check_saved(bridge_downloads, "data.bin");
  assert(!unsetenv("INVAR_DOWNLOADS_DIR"));
  bridge_downloads = absent;
  assert(mb_host_save_file(name, data));
  bridge_downloads = "";
  assert(mb_host_save_file(name, data));
  check_saved(sandbox, "data.bin");
  check_saved(sandbox, "data (2).bin");
  assert(!rmdir(sandbox));
  app_thread = 0;

  moonbit_string_t nul = bridge_string("data.bin:more");
  nul[8] = 0;
  assert(!mb_host_save_file(nul, data));
  assert(!mb_host_share_begin(nul, NULL) && !mb_host_keep_begin(nul, NULL, 1));
  moonbit_decref(nul);
  moonbit_string_t uri = bridge_string("file://media/Photo/1:more");
  uri[20] = 0;
  assert(!mb_host_pick_photo(uri));
  moonbit_decref(uri);
}

static void age_dir(const char *dir) {
  struct timespec old = {.tv_sec = time(NULL) - 90000};
  struct timespec times[] = {old, old};
  assert(!utimensat(AT_FDCWD, dir, times, 0));
}

static void stage_file(char *dir, char *path) {
  assert(stage_dir(dir, 0));
  snprintf(path, PATH_MAX, "%s/data", dir);
  int fd = open(path, O_WRONLY | O_CREAT | O_EXCL, 0600);
  assert(fd >= 0 && !close(fd));
}

static void share_cache(void) {
  char root[PATH_MAX], old[PATH_MAX], pending[PATH_MAX], fresh[PATH_MAX], keep[PATH_MAX];
  char a[PATH_MAX], b[PATH_MAX], c[PATH_MAX];
  assert(share_root(root));
  assert(stage_dir(keep, 1));
  age_dir(keep);
  stage_file(old, a);
  assert(publish_share(old, a, "data"));
  stage_file(pending, b);
  age_dir(pending);
  age_dir(old);
  stage_file(fresh, c);
  assert(access(a, F_OK) && access(old, F_OK) && !access(b, F_OK));
  age_dir(fresh);
  assert(publish_share(fresh, c, "data"));
  share_sweep(root, 0);
  assert(!access(c, F_OK) && !access(b, F_OK));
  share_sweep(root, 1);
  assert(access(c, F_OK) && access(b, F_OK));
  assert(!rmdir(keep) && !rmdir(root));
}

static void files(void) {
  FILE *in = tmpfile();
  assert(in && fwrite("a\0b", 1, 3, in) == 3 && !fflush(in));
  int id = mb_host_pick_start(2 | 16);
  assert(id && !mb_host_pick_state(id));
  assert(pick_add(id, "invalid", -1, 4, "a\0b", 3) == 0);
  assert(pick_add(id, "inline", -1, 3, "a\0b", 3) == 1);
  assert(pick_add(id, "held", fileno(in), 3, NULL, 0));
  fclose(in);
  pick_done(id);
  assert(last_kind == 3 && last_state == 1 && last_id == id && mb_host_pick_count(id) == 2);
  assert(pick_add(id, "late", -1, 0, NULL, 0) == -1 && !pick_done(id));
  check_string(mb_host_pick_name(id, 0), "inline");
  check_string(mb_host_pick_info(id, 0), "0\t3\t");
  moonbit_bytes_t data = mb_host_pick_bytes(id, 0);
  assert(Moonbit_array_length(data) == 3 && !memcmp(data, "a\0b", 3));
  moonbit_string_t info = mb_host_pick_info(id, 1);
  char *line = mb_native_mstr_to_utf8(info);
  int file = atoi(line);
  assert(file > 0 && strstr(line, "\t3\t"));
  free(line);
  moonbit_decref(info);
  mb_host_pick_end(id);
  uint8_t *buf;
  size_t len;
  assert(!mb_host_picked_read(file, 1, 10, &buf, &len) && len == 2 && !memcmp(buf, "\0b", 2));
  free(buf);
  assert(!mb_host_picked_read(file, 3, 10, &buf, &len) && !len);
  mb_host_picked_release(file);
  assert(mb_host_picked_read(file, 0, 1, &buf, &len) == -1);
  id = mb_host_pick_start(1);
  pick_done(id);
  assert(mb_host_pick_state(id) == -1);
  mb_host_pick_end(id);
  id = mb_host_pick_start(2);
  mb_host_pick_end(id);
  assert(pick_add(id, "cancelled", -1, 0, NULL, 0) == -1 && !pick_done(id));
  moonbit_string_t name = bridge_string("data.bin"), bad = bridge_string("../data.bin");
  assert(!mb_host_share_begin(bad, NULL) && !mb_host_save_file(bad, data));
  assert(!mb_host_keep_begin(name, NULL, 4));
  save_files(name, data);
  for (int way = 1; way <= 3; way++) {
    id = mb_host_keep_begin(name, NULL, way);
    assert(id && mb_host_keep_append(id, data) && mb_host_keep_append(id, data));
    mb_host_keep_finish(id);
    assert(!mb_host_keep_append(id, data));
    await_stage(id);
    assert(mb_host_keep_state(id) == (way == 2 ? 2 : 1));
    check_string(mb_host_keep_where(id), way == 2 ? "" : "file://export");
    mb_host_keep_end(id);
    assert(mb_host_keep_state(id) == -1);
  }
  id = mb_host_share_begin(name, NULL);
  assert(id && mb_host_share_append(id, data) && mb_host_share_append(id, data));
  assert(mb_host_share_finish(id) && !mb_host_share_finish(id));
  await_stage(id);
  moonbit_decref(data);
  moonbit_decref(name);
  moonbit_decref(bad);
}

int main(void) {
  char root[] = "ohos-bridge-XXXXXX";
  assert(mkdtemp(root));
  bridge_files = bridge_downloads = bridge_cache = root;
  share_cache();
  native_calls();
  files();
  char shares[PATH_MAX];
  assert(share_root(shares) && !rmdir(shares));
  assert(!rmdir(root));
  puts("PASS native sync/async, stale and duplicate replies, picker bytes and held ranges, save fallback and collisions, NUL rejection, keep, share TTL, awake");
  return 0;
}
