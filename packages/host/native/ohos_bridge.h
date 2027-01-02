// Included once by ohos_app.c, after the event queue and post.h. A reply may
// come from any thread. Only the app thread calls the outside handler.
#pragma once
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "invar_env.h"
#include "apple_native_api.h"

static void mb_native_dispatch_outside(int32_t id, uint64_t token, int32_t state) {
  bridge_event(MB_OUTSIDE_NATIVE, id, state, token);
}

#define MB_NATIVE_CUSTOM_DISPATCH
#include "apple_native.h"
#undef MB_NATIVE_CUSTOM_DISPATCH

// Enqueues a copy for the ArkTS thread. No wait for that thread or the IME.
static int bridge_send(const char *op, int id, int option, const char *name, const char *mime,
                       const char *path, const char *text);

static void bridge_native(int32_t id, uint64_t token, const char *name, const char *params, void *ctx) {
  (void)ctx;
  char generation[24];
  snprintf(generation, sizeof generation, "%llu", (unsigned long long)token);
  if (!bridge_send("native", id, 0, name, "", generation, params))
    mb_host_native_reply(id, token, 0, "native bridge unavailable");
}

void mb_host_keep_awake(int32_t on) {
  bridge_send("awake", 0, !!on, "", "", "", "");
}

static pthread_mutex_t bridge_mu = PTHREAD_MUTEX_INITIALIZER;
static const char *bridge_cache, *bridge_downloads, *bridge_files;  // set once before the app starts
static int bridge_next;

// Never recycle a ticket: even a very late picker result cannot reach a later request.
static int bridge_id(void) {
  return bridge_next == INT32_MAX ? 0 : ++bridge_next;
}

typedef struct picked_item {
  char *name;
  uint8_t *bytes;
  int64_t size;
  int held, fd, taken;
  struct picked_item *next;
} picked_item;

typedef struct pick_request {
  int id, count, state;
  picked_item *items;
  struct pick_request *next;
} pick_request;

static pick_request *picks;
static picked_item *held_files;

static pick_request *pick_find(int id) {
  for (pick_request *p = picks; p; p = p->next) if (p->id == id) return p;
  return NULL;
}

static int bridge_live(int kind, int id, uint64_t token) {
  if (kind == MB_OUTSIDE_NATIVE) {
    pthread_mutex_lock(&g_mb_native_lock);
    int live = mb_native_find_slot_gen_locked(id, token) != NULL;
    pthread_mutex_unlock(&g_mb_native_lock);
    return live;
  }
  pthread_mutex_lock(&bridge_mu);
  int live = pick_find(id) != NULL;
  pthread_mutex_unlock(&bridge_mu);
  return live;
}

static int pick_open(int kind, const char *uri) {
  pick_request *p = calloc(1, sizeof *p);
  if (!p) return 0;
  pthread_mutex_lock(&bridge_mu);
  int id = p->id = bridge_id();
  if (id && bridge_send("pick", id, kind, "", "", uri, "")) {
    p->next = picks;
    picks = p;
  } else {
    free(p);
    id = 0;
  }
  pthread_mutex_unlock(&bridge_mu);
  return id;
}

int32_t mb_host_pick_start(int32_t kind) {
  int what = kind & 15;
  return what == 1 || what == 2 ? pick_open(kind, "") : 0;
}

int32_t mb_host_pick_photo(moonbit_string_t src) {
  int has_nul;
  char *uri = mb_native_mstr_to_utf8_ex(src, &has_nul);
  int id = !has_nul && uri && !strncmp(uri, "file://media/Photo/", 19) ? pick_open(1, uri) : 0;
  free(uri);
  return id;
}

static void pick_free(picked_item *f) {
  if (f->fd >= 0) close(f->fd);
  free(f->name);
  free(f->bytes);
  free(f);
}

// ArkTS closes its File after this call. Keep a separate descriptor only
// for a held file, otherwise copy the ArrayBuffer before returning.
static int pick_add(int id, const char *name, int fd, int64_t size, const void *data, size_t len) {
  pthread_mutex_lock(&bridge_mu);
  pick_request *current = pick_find(id);
  int active = current && !current->state;
  pthread_mutex_unlock(&bridge_mu);
  if (!active) return -1;
  if (!name || size < 0 || (fd < 0 && (len != (uint64_t)size || len > INT32_MAX || (len && !data)))) return 0;
  picked_item *f = calloc(1, sizeof *f);
  if (!f) return 0;
  f->name = strdup(name);
  f->size = size;
  f->fd = fd < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 0);
  if (fd < 0 && len) {
    f->bytes = malloc(len);
    if (f->bytes) memcpy(f->bytes, data, len);
  }
  pthread_mutex_lock(&bridge_mu);
  pick_request *p = pick_find(id);
  int ended = !p || p->state;
  int ok = !ended && f->name &&
           (fd < 0 ? !len || f->bytes != NULL : f->fd >= 0 && (f->held = bridge_id()) > 0);
  if (ok) {
    picked_item **at = &p->items;
    while (*at) at = &(*at)->next;
    *at = f;
    p->count++;
  }
  pthread_mutex_unlock(&bridge_mu);
  if (!ok) pick_free(f);
  return ended ? -1 : ok;
}

static int pick_done(int id) {
  pthread_mutex_lock(&bridge_mu);
  pick_request *p = pick_find(id);
  int state = 0;
  if (p && !p->state) state = p->state = p->count ? 1 : -1;
  pthread_mutex_unlock(&bridge_mu);
  if (state) bridge_event(MB_OUTSIDE_PICK, id, state, 0);
  return state != 0;
}

int32_t mb_host_pick_state(int32_t id) {
  pthread_mutex_lock(&bridge_mu);
  pick_request *p = pick_find(id);
  int state = p ? p->state : -1;
  pthread_mutex_unlock(&bridge_mu);
  return state;
}

int32_t mb_host_pick_count(int32_t id) {
  pthread_mutex_lock(&bridge_mu);
  pick_request *p = pick_find(id);
  int count = p && p->state == 1 ? p->count : 0;
  pthread_mutex_unlock(&bridge_mu);
  return count;
}

static picked_item *pick_at(int id, int i) {
  pick_request *p = pick_find(id);
  if (!p || p->state != 1 || i < 0 || i >= p->count) return NULL;
  picked_item *f = p->items;
  while (i--) f = f->next;
  return f;
}

static moonbit_string_t bridge_string(const char *s) {
  return s ? pion_mb_str_from_utf8(s, strlen(s)) : moonbit_make_string_raw(0);
}

moonbit_string_t mb_host_pick_name(int32_t id, int32_t i) {
  pthread_mutex_lock(&bridge_mu);
  picked_item *f = pick_at(id, i);
  moonbit_string_t out = bridge_string(f ? f->name : NULL);
  pthread_mutex_unlock(&bridge_mu);
  return out;
}

moonbit_string_t mb_host_pick_info(int32_t id, int32_t i) {
  char info[64] = "";
  pthread_mutex_lock(&bridge_mu);
  picked_item *f = pick_at(id, i);
  if (f) {
    snprintf(info, sizeof info, "%d\t%lld\t", f->held, (long long)f->size);
    f->taken = 1;
  }
  pthread_mutex_unlock(&bridge_mu);
  return bridge_string(info);
}

moonbit_bytes_t mb_host_pick_bytes(int32_t id, int32_t i) {
  pthread_mutex_lock(&bridge_mu);
  picked_item *f = pick_at(id, i);
  moonbit_bytes_t out = f && !f->held ? pion_mb_bytes_from_raw(f->bytes, f->size) : moonbit_make_bytes(0, 0);
  pthread_mutex_unlock(&bridge_mu);
  return out;
}

void mb_host_pick_end(int32_t id) {
  pthread_mutex_lock(&bridge_mu);
  pick_request **at = &picks;
  while (*at && (*at)->id != id) at = &(*at)->next;
  pick_request *p = *at;
  if (p) {
    *at = p->next;
    while (p->items) {
      picked_item *f = p->items;
      p->items = f->next;
      if (f->held && f->taken) {
        f->next = held_files;
        held_files = f;
      } else pick_free(f);
    }
    free(p);
  }
  pthread_mutex_unlock(&bridge_mu);
}

void mb_host_picked_release(int32_t file) {
  pthread_mutex_lock(&bridge_mu);
  picked_item **at = &held_files;
  while (*at && (*at)->held != file) at = &(*at)->next;
  picked_item *f = *at;
  if (f) *at = f->next;
  pthread_mutex_unlock(&bridge_mu);
  if (f) pick_free(f);
}

int mb_host_picked_read(int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len) {
  if (!out || !out_len) return -1;
  *out = NULL;
  *out_len = 0;
  if (file <= 0 || start < 0 || end < start || on_app_thread()) return -1;
  pthread_mutex_lock(&bridge_mu);
  picked_item *f = held_files;
  while (f && f->held != file) f = f->next;
  int fd = f ? fcntl(f->fd, F_DUPFD_CLOEXEC, 0) : -1;
  if (f && end > f->size) end = f->size;
  pthread_mutex_unlock(&bridge_mu);
  if (fd < 0) return -1;
  if (end - start > (16 << 20)) end = start + (16 << 20);
  size_t len = end > start ? (size_t)(end - start) : 0;
  uint8_t *buf = len ? malloc(len) : NULL;
  size_t n = 0;
  while (buf && n < len) {
    ssize_t got = pread(fd, buf + n, len - n, start + (int64_t)n);
    if (got < 0 && errno == EINTR) continue;
    if (got <= 0) break;
    n += (size_t)got;
  }
  close(fd);
  if (n != len) {
    free(buf);
    return -1;
  }
  *out = buf;
  *out_len = n;
  return 0;
}

// A share or keep owns a private staging directory until ArkTS takes it.
// Writers wait for chunks, never the other way around. The list and writer
// each own one reference; neither removal nor cancellation joins a thread.
typedef struct file_chunk {
  struct file_chunk *next;
  size_t len;
  uint8_t bytes[];
} file_chunk;

typedef struct outgoing {
  struct outgoing *next;
  int id, way, state, finished, cancelled, refs;
  char *name, *mime, *text, *where;
  file_chunk *head, *tail;
  pthread_cond_t changed;
} outgoing;

static outgoing *outputs;

static outgoing *output_find(int id, int keep) {
  for (outgoing *o = outputs; o; o = o->next)
    if (o->id == id && !!o->way == keep) return o;
  return NULL;
}

static void output_drop(outgoing *o) {
  if (--o->refs) return;
  pthread_cond_destroy(&o->changed);
  free(o->name);
  free(o->mime);
  free(o->text);
  free(o->where);
  free(o);
}

static void output_remove(outgoing *o) {
  outgoing **at = &outputs;
  while (*at != o) at = &(*at)->next;
  *at = o->next;
  output_drop(o);
}

static void keep_done(int id, int state, const char *where) {
  pthread_mutex_lock(&bridge_mu);
  outgoing *o = output_find(id, 1);
  if (o && !o->state && o->finished) {
    if (state == 1 && where && *where) o->where = strdup(where);
    o->state = o->where ? 1 : state == 2 ? 2 : -1;
  }
  pthread_mutex_unlock(&bridge_mu);
  mb_host_request_frame();
}

static int safe_leaf(const char *s) {
  return s && *s && strcmp(s, ".") && strcmp(s, "..") && !strpbrk(s, "/\\");
}

static int write_all(int fd, const uint8_t *bytes, size_t len) {
  while (len) {
    ssize_t n = write(fd, bytes, len);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) return 0;
    bytes += n;
    len -= (size_t)n;
  }
  return 1;
}

// Return -1 for an inaccessible directory. Never retry a partial write elsewhere.
static int save_in(const char *dir, const char *leaf, moonbit_bytes_t data) {
  if (!dir || !*dir) return -1;
  const char *dot = strrchr(leaf, '.');
  if (!dot || dot == leaf) dot = leaf + strlen(leaf);
  for (int i = 1; i < 10000; ++i) {
    char path[PATH_MAX];
    int n = i == 1 ? snprintf(path, sizeof path, "%s/%s", dir, leaf) :
        snprintf(path, sizeof path, "%s/%.*s (%d)%s", dir, (int)(dot - leaf), leaf, i, dot);
    if (n < 0 || (size_t)n >= sizeof path) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
      if (errno == EEXIST) continue;
      return -1;
    }
    int ok = write_all(fd, data, Moonbit_array_length(data));
    if (close(fd)) ok = 0;
    if (!ok) unlink(path);
    return ok;
  }
  return 0;
}

// This ABI reports a completed local write. Interactive exports use keep.
int32_t mb_host_save_file(moonbit_string_t name, moonbit_bytes_t data) {
  if (!data) return 0;
  int has_nul;
  char *leaf = mb_native_mstr_to_utf8_ex(name, &has_nul);
  int ok = 0;
  if (!has_nul && safe_leaf(leaf)) {
    ok = save_in(invar_getenv("INVAR_DOWNLOADS_DIR"), leaf, data);
    if (ok < 0) ok = save_in(bridge_downloads, leaf, data);
    if (ok < 0 && bridge_files && *bridge_files) {
      char dir[PATH_MAX];
      int n = snprintf(dir, sizeof dir, "%s/Downloads", bridge_files);
      if (n > 0 && (size_t)n < sizeof dir && (!mkdir(dir, 0700) || errno == EEXIST))
        ok = save_in(dir, leaf, data);
    }
  }
  free(leaf);
  return ok > 0;
}

// Only shares live under this root. A writer uses a pending directory until
// close, even after share_finish has removed the ticket from outputs.
static int share_root(char *root) {
  if (!bridge_cache || !*bridge_cache) return 0;
  int n = snprintf(root, PATH_MAX, "%s/invar-share", bridge_cache);
  return n > 0 && n < PATH_MAX;
}

static void share_sweep(const char *root, int cold) {
  int fd = open(root, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return;
  DIR *top = fdopendir(fd);
  if (!top) {
    close(fd);
    return;
  }
  time_t now = time(NULL);
  struct dirent *entry;
  while ((entry = readdir(top))) {
    const char *name = entry->d_name;
    if (strncmp(name, "invar-", 6) && !(cold && !strncmp(name, "pending-", 8))) continue;
    struct stat st;
    if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW) || !S_ISDIR(st.st_mode)) continue;
    if (!cold && difftime(now, st.st_mtime) <= 86400) continue;
    int sub = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (sub < 0) continue;
    DIR *files = fdopendir(sub);
    if (!files) {
      close(sub);
      continue;
    }
    struct dirent *file;
    while ((file = readdir(files))) {
      if (safe_leaf(file->d_name)) unlinkat(sub, file->d_name, 0);
    }
    closedir(files);
    unlinkat(fd, name, AT_REMOVEDIR);
  }
  closedir(top);
}

static int stage_dir(char *dir, int keep) {
  char root[PATH_MAX];
  if (!keep) {
    if (!share_root(root) || (mkdir(root, 0700) && errno != EEXIST)) return 0;
    struct stat st;
    if (lstat(root, &st) || !S_ISDIR(st.st_mode)) return 0;
    share_sweep(root, 0);
  }
  int n = snprintf(dir, PATH_MAX, "%s/%s-XXXXXX", keep ? bridge_cache : root, keep ? "invar" : "pending");
  return n > 0 && n < PATH_MAX && mkdtemp(dir) != NULL;
}

// Begin the receiver's 24 hours at publication, even for a very slow writer.
static int publish_share(char *dir, char *path, const char *leaf) {
  char dest[PATH_MAX];
  char *base = strrchr(dir, '/') + 1;
  int n = snprintf(dest, sizeof dest, "%.*sinvar-%s", (int)(base - dir), dir, base + 8);
  if (n < 0 || (size_t)n >= sizeof dest || utimensat(AT_FDCWD, dir, NULL, 0) || rename(dir, dest)) return 0;
  strcpy(dir, dest);
  // The published prefix is shorter than the pending prefix.
  snprintf(path, PATH_MAX, "%s/%s", dir, leaf);
  return 1;
}

static void *output_write(void *arg) {
  outgoing *o = arg;
  char dir[PATH_MAX], path[PATH_MAX];
  int made = stage_dir(dir, o->way);
  int n = made ? snprintf(path, sizeof path, "%s/%s", dir, o->name) : -1;
  int fd = n > 0 && (size_t)n < sizeof path ?
      open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600) : -1;
  int ok = fd >= 0;
  pthread_mutex_lock(&bridge_mu);
  for (;;) {
    while (!o->head && !o->finished && !o->cancelled)
      pthread_cond_wait(&o->changed, &bridge_mu);
    if (!o->head) break;
    file_chunk *c = o->head;
    o->head = c->next;
    if (!o->head) o->tail = NULL;
    int write_it = ok && !o->cancelled && !o->state;
    pthread_mutex_unlock(&bridge_mu);
    if (write_it) ok = write_all(fd, c->bytes, c->len);
    free(c);
    pthread_mutex_lock(&bridge_mu);
  }
  int send = o->finished && !o->cancelled;
  ok = ok && !o->state;
  pthread_mutex_unlock(&bridge_mu);
  if (fd >= 0 && close(fd)) ok = 0;
  if (send && ok && !o->way) ok = publish_share(dir, path, o->name);
  int sent = send && ok && bridge_send(o->way ? "keep" : "share", o->id, o->way, o->name, o->mime, path, o->text);
  if (!sent) {
    if (fd >= 0) unlink(path);
    if (made) rmdir(dir);
    if (send && o->way) keep_done(o->id, -1, NULL);
    if (send && !o->way) bridge_send("failed", o->id, 0, o->name, "", "", "file write failed");
  }
  pthread_mutex_lock(&bridge_mu);
  output_drop(o);
  pthread_mutex_unlock(&bridge_mu);
  return NULL;
}

static int output_begin(moonbit_string_t name, moonbit_string_t mime, int way, moonbit_string_t text) {
  if (!bridge_cache || !*bridge_cache) return 0;
  outgoing *o = calloc(1, sizeof *o);
  if (!o) return 0;
  if (pthread_cond_init(&o->changed, NULL)) {
    free(o);
    return 0;
  }
  o->refs = 1;
  int has_nul;
  o->name = mb_native_mstr_to_utf8_ex(name, &has_nul);
  if (has_nul || !safe_leaf(o->name)) {
    output_drop(o);
    return 0;
  }
  o->mime = mb_native_mstr_to_utf8(mime);
  o->text = mb_native_mstr_to_utf8(text);
  o->way = way;
  pthread_mutex_lock(&bridge_mu);
  pthread_t writer;
  int id = o->id = bridge_id();
  if (!id || !o->mime || !o->text || pthread_create(&writer, NULL, output_write, o)) {
    output_drop(o);
    id = 0;
  } else {
    pthread_detach(writer);
    o->refs++;
    o->next = outputs;
    outputs = o;
  }
  pthread_mutex_unlock(&bridge_mu);
  return id;
}

static int output_append(int id, int keep, moonbit_bytes_t data) {
  size_t len = data ? (size_t)Moonbit_array_length(data) : 0;
  file_chunk *c = data ? malloc(sizeof *c + len) : NULL;
  if (c) {
    c->next = NULL;
    c->len = len;
    if (len) memcpy(c->bytes, data, len);
  }
  pthread_mutex_lock(&bridge_mu);
  outgoing *o = output_find(id, keep);
  int ok = o && !o->finished && !o->state;
  if (ok && c) {
    if (o->tail) o->tail->next = c;
    else o->head = c;
    o->tail = c;
    pthread_cond_signal(&o->changed);
  } else {
    if (ok) o->state = -1;
    free(c);
    ok = 0;
  }
  pthread_mutex_unlock(&bridge_mu);
  return ok;
}

static int output_close(int id, int keep, int finish) {
  pthread_mutex_lock(&bridge_mu);
  outgoing *o = output_find(id, keep);
  int ok = o && !o->finished && !o->state;
  if (o) {
    if (!o->finished) {
      o->finished = finish && ok;
      o->cancelled = !o->finished;
      pthread_cond_signal(&o->changed);
    }
    if (!finish || !keep) output_remove(o);
  }
  pthread_mutex_unlock(&bridge_mu);
  return ok;
}

int32_t mb_host_keep_begin(moonbit_string_t name, moonbit_string_t mime, int32_t way) {
  // The mobile picker grants a URI, not a path the caller can exclusively create (way 4).
  return way >= 1 && way <= 3 ? output_begin(name, mime, way, NULL) : 0;
}

int32_t mb_host_keep_append(int32_t id, moonbit_bytes_t data) { return output_append(id, 1, data); }
void mb_host_keep_finish(int32_t id) { output_close(id, 1, 1); }
void mb_host_keep_end(int32_t id) { output_close(id, 1, 0); }

int32_t mb_host_keep_state(int32_t id) {
  pthread_mutex_lock(&bridge_mu);
  outgoing *o = output_find(id, 1);
  int state = o ? o->state : -1;
  pthread_mutex_unlock(&bridge_mu);
  return state;
}

moonbit_string_t mb_host_keep_where(int32_t id) {
  pthread_mutex_lock(&bridge_mu);
  outgoing *o = output_find(id, 1);
  moonbit_string_t where = bridge_string(o ? o->where : NULL);
  pthread_mutex_unlock(&bridge_mu);
  return where;
}

int32_t mb_host_share_begin(moonbit_string_t name, moonbit_string_t mime) {
  return output_begin(name, mime, 0, NULL);
}

int32_t mb_host_share_append(int32_t id, moonbit_bytes_t data) { return output_append(id, 0, data); }
int32_t mb_host_share_finish(int32_t id) { return output_close(id, 0, 1); }
void mb_host_share_end(int32_t id) { output_close(id, 0, 0); }

int32_t mb_host_share(moonbit_string_t text, moonbit_string_t name, moonbit_string_t mime, moonbit_bytes_t data) {
  if (name && Moonbit_array_length(name)) {
    int id = output_begin(name, mime, 0, text);
    if (!id) return 0;
    if (mb_host_share_append(id, data)) return mb_host_share_finish(id);
    mb_host_share_end(id);
    return 0;
  }
  char *words = mb_native_mstr_to_utf8(text);
  int ok = words && *words && bridge_send("share", 0, 0, "", "text/plain", "", words);
  free(words);
  return ok;
}
