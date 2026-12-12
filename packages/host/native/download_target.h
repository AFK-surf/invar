// Shared wire format and destination rules. Include download_guard.h first.
#ifndef MB_DOWNLOAD_TARGET_H
#define MB_DOWNLOAD_TARGET_H
#include <limits.h>
#include <stdlib.h>
#include <stdio.h>

static inline const char *mb_dl_scheme(const char *url) {
  if (!url) return NULL;
  const char *schemes[] = {"blob", "data", "http", "https"};
  for (int i = 0; i < 4; ++i) {
    const char *s = schemes[i];
    size_t n = 0;
    while (s[n] && s[n] == mb_url_lower(url[n])) ++n;
    if (!s[n] && url[n] == ':' && url[n + 1] && (i < 2 || mb_download_url_ok(url))) return s;
  }
  return NULL;
}

// The id alone cancels. A save carries two more lines, checked on a worker.
static inline int mb_dl_answer(const char *text, const char **save) {
  int id = 0;
  *save = NULL;
  if (!text || *text < '1' || *text > '9') return 0;
  while (*text >= '0' && *text <= '9') {
    int digit = *text++ - '0';
    if (id > (INT_MAX - digit) / 10) return 0;
    id = id * 10 + digit;
  }
  if (*text == '\n') *save = text + 1;
  else if (*text) return 0;
  return id;
}

static inline const char *mb_dl_leaf(const char *save) {
  const char *p = save ? strchr(save, '\n') : NULL;
  if (!p || p == save || !*++p || strstr(p, "..") || strchr(save, '\r')) return NULL;
  char clean[MB_DOWNLOAD_NAME_MAX + 1];
  if (!mb_download_name_clean(p, clean, sizeof clean) || strcmp(p, clean)) return NULL;
  return p;
}

#ifndef _WIN32
#include <dirent.h>
#include <time.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <stdint.h>

// The browser writes only in a fresh, private child of the chosen directory.
// All filesystem work, including cleanup, is done off the UI thread.
typedef struct {
  int parent, stage;
  char dir[PATH_MAX], path[PATH_MAX], child[48], leaf[MB_DOWNLOAD_NAME_MAX + 1];
} MBDownloadTarget;

static inline int mb_dl_open_dir(const char *dir) {
  if (*dir != '/' || strlen(dir) >= PATH_MAX) return -1;
  char path[PATH_MAX];
  strcpy(path, dir);
  int flags = O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW | O_RDONLY;
  int fd = open("/", flags);
  char *ctx = NULL;
  for (char *p = strtok_r(path, "/", &ctx); fd >= 0 && p; p = strtok_r(NULL, "/", &ctx)) {
    int next = (!strcmp(p, ".") || !strcmp(p, "..")) ? -1 : openat(fd, p, flags);
    close(fd);
    fd = next;
  }
  return fd;
}

static inline int mb_dl_same(int a, int b) {
  struct stat x, y;
  return a >= 0 && b >= 0 && !fstat(a, &x) && !fstat(b, &y) && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

static inline int mb_dl_finish(MBDownloadTarget *t, int publish) {
  if (!t) return 0;
  int ok = 0;
  if (publish) {
    int dir = mb_dl_open_dir(t->dir);
    struct stat st;
    if (mb_dl_same(dir, t->parent) && !fstatat(t->stage, t->leaf, &st, AT_SYMLINK_NOFOLLOW) &&
        S_ISREG(st.st_mode) && st.st_nlink == 1)
      ok = !linkat(t->stage, t->leaf, t->parent, t->leaf, 0);
    if (dir >= 0) close(dir);
  }
  // The engine may still be removing or renaming a sidecar. Rescan the
  // pinned directory on the worker. closedir owns stage only on success.
  DIR *contents = fdopendir(t->stage);
  for (int attempt = 0; ; ++attempt) {
    unlinkat(t->stage, t->leaf, 0);
    if (contents) {
      if (attempt) rewinddir(contents);
      struct dirent *entry;
      while ((entry = readdir(contents))) {
        if (strcmp(entry->d_name, ".") && strcmp(entry->d_name, ".."))
          unlinkat(t->stage, entry->d_name, 0);
      }
    }
    if (!unlinkat(t->parent, t->child, AT_REMOVEDIR) || attempt == 25 ||
        (errno != EINTR && errno != ENOTEMPTY && errno != EBUSY)) break;
    const struct timespec delay = {0, 20000000};
    nanosleep(&delay, NULL);
  }
  if (contents) closedir(contents);
  else close(t->stage);
  close(t->parent);
  free(t);
  return ok;
}

static inline MBDownloadTarget *mb_dl_prepare(const char *save) {
  const char *leaf = mb_dl_leaf(save);
  if (!leaf || leaf - save >= PATH_MAX) return NULL;
  MBDownloadTarget *t = (MBDownloadTarget *)calloc(1, sizeof *t);
  if (!t) return NULL;
  memcpy(t->dir, save, (size_t)(leaf - save - 1));
  strcpy(t->leaf, leaf);
  t->parent = mb_dl_open_dir(t->dir);
  struct stat st;
  uint64_t nonce = 0;
  int random_fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (random_fd >= 0) {
    if (read(random_fd, &nonce, sizeof nonce) != sizeof nonce) nonce = 0;
    close(random_fd);
  }
  snprintf(t->child, sizeof t->child, ".invar-%016llx", (unsigned long long)nonce);
  int n = snprintf(t->path, sizeof t->path, "%s/%s/%s", t->dir, t->child, leaf);
  if (t->parent >= 0 && nonce && n > 0 && (size_t)n < sizeof t->path &&
      fstatat(t->parent, leaf, &st, AT_SYMLINK_NOFOLLOW) < 0 && errno == ENOENT &&
      !mkdirat(t->parent, t->child, 0700)) {
    t->stage = openat(t->parent, t->child, O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW | O_RDONLY);
    if (t->stage >= 0) return t;
    unlinkat(t->parent, t->child, AT_REMOVEDIR);
  }
  if (t->parent >= 0) close(t->parent);
  free(t);
  return NULL;
}
#endif
#endif
