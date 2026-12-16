// A keep's part file on Linux (packages/host/native/keep_stage.h, linux_app.c mb_host_keep_begin): always a new file of
// its own. A regular file left at the first name tried, or a symbolic link planted there (to a file outside, or
// dangling), is never opened, truncated, followed, written or removed: the part file goes under another name, made
// and written there. A name taken every time gives no part file and no path (so a failed keep removes nothing), as
// does a directory that is not there.
#define _POSIX_C_SOURCE 200809L
#define _DARWIN_C_SOURCE  // (mkdtemp on macOS, where the test also runs)
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "keep_stage.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static void put_file(const char *path, const char *s) {
  FILE *f = fopen(path, "wb");
  if (!f) {
    perror(path);
    exit(2);
  }
  fputs(s, f);
  fclose(f);
}

// the file's bytes (at most `cap - 1`), "" where it cannot be read
static const char *read_file(const char *path, char *buf, size_t cap) {
  buf[0] = 0;
  FILE *f = fopen(path, "rb");
  if (!f) return buf;
  size_t n = fread(buf, 1, cap - 1, f);
  buf[n] = 0;
  fclose(f);
  return buf;
}

static int is_link(const char *path) {
  struct stat st;
  return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
}

static int exists(const char *path) {
  struct stat st;
  return lstat(path, &st) == 0;
}

int main(void) {
  char base[] = "/tmp/mb-keep-stage-XXXXXX";
  if (!mkdtemp(base)) {
    perror("mkdtemp");
    return 2;
  }
  // (the scratch paths kept short, so every name built under them fits in PATH_MAX)
  char dir[512], outside[512], first[PATH_MAX], path[PATH_MAX], buf[256];
  snprintf(dir, sizeof dir, "%s/keep", base);
  snprintf(outside, sizeof outside, "%s/outside.txt", base);
  CHECK(mkdir(dir, 0700) == 0);
  const int pid = 4242;

  // 1. Nothing at the first name: the part file is made there, written, and only ours (0600).
  {
    FILE *f = mb_keep_stage_open(dir, pid, 1, path, sizeof path);
    snprintf(first, sizeof first, "%s/.invar-keep-%d-%d.part", dir, pid, 1);
    CHECK(f != NULL);
    CHECK(strcmp(path, first) == 0);
    if (f) {
      CHECK(fputs("one", f) >= 0);
      CHECK(fclose(f) == 0);
    }
    CHECK(strcmp(read_file(path, buf, sizeof buf), "one") == 0);
    struct stat st;
    CHECK(stat(path, &st) == 0 && (st.st_mode & 0777) == 0600);
  }

  // 2. A regular file already at the first name (an earlier run's part file): kept byte for byte, never removed; the
  //    new part file goes under another name in the same directory.
  {
    snprintf(first, sizeof first, "%s/.invar-keep-%d-%d.part", dir, pid, 2);
    put_file(first, "left by another");
    FILE *f = mb_keep_stage_open(dir, pid, 2, path, sizeof path);
    CHECK(f != NULL);
    CHECK(path[0] != 0 && strcmp(path, first) != 0);
    CHECK(strncmp(path, dir, strlen(dir)) == 0 && path[strlen(dir)] == '/');
    if (f) {
      CHECK(fputs("two", f) >= 0);
      CHECK(fclose(f) == 0);
    }
    CHECK(strcmp(read_file(first, buf, sizeof buf), "left by another") == 0);
    CHECK(strcmp(read_file(path, buf, sizeof buf), "two") == 0);
  }

  // 3. A symbolic link planted at the first name, to a file outside: never followed (the file outside keeps its
  //    bytes), the link left as it was; the part file made elsewhere.
  {
    put_file(outside, "precious");
    snprintf(first, sizeof first, "%s/.invar-keep-%d-%d.part", dir, pid, 3);
    CHECK(symlink(outside, first) == 0);
    FILE *f = mb_keep_stage_open(dir, pid, 3, path, sizeof path);
    CHECK(f != NULL);
    CHECK(path[0] != 0 && strcmp(path, first) != 0);
    if (f) {
      CHECK(fputs("three", f) >= 0);
      CHECK(fclose(f) == 0);
    }
    CHECK(strcmp(read_file(outside, buf, sizeof buf), "precious") == 0);
    CHECK(is_link(first));
    CHECK(strcmp(read_file(path, buf, sizeof buf), "three") == 0);
    CHECK(!is_link(path));
  }

  // 4. A dangling link at the first name (to where a file would be made): nothing made through it.
  {
    char target[PATH_MAX];
    snprintf(target, sizeof target, "%s/would-be-made", base);
    snprintf(first, sizeof first, "%s/.invar-keep-%d-%d.part", dir, pid, 4);
    CHECK(symlink(target, first) == 0);
    FILE *f = mb_keep_stage_open(dir, pid, 4, path, sizeof path);
    CHECK(f != NULL);
    CHECK(strcmp(path, first) != 0);
    if (f) fclose(f);
    CHECK(!exists(target));
    CHECK(is_link(first));
  }

  // 5. Names taken as fast as they are tried (a path too short for any nonce name: only the first fits, and it is
  //    taken): no part file, no path, nothing touched.
  {
    snprintf(first, sizeof first, "%s/.invar-keep-%d-%d.part", dir, pid, 5);
    put_file(first, "taken");
    size_t cap = strlen(first) + 1;
    FILE *f = mb_keep_stage_open(dir, pid, 5, path, cap);
    CHECK(f == NULL);
    CHECK(path[0] == 0);
    CHECK(strcmp(read_file(first, buf, sizeof buf), "taken") == 0);
  }

  // 6. No such directory: no part file, no path.
  {
    char gone[PATH_MAX];
    snprintf(gone, sizeof gone, "%s/not-there", base);
    FILE *f = mb_keep_stage_open(gone, pid, 6, path, sizeof path);
    CHECK(f == NULL);
    CHECK(path[0] == 0);
    CHECK(mb_keep_stage_open(NULL, pid, 6, path, sizeof path) == NULL && path[0] == 0);
  }

  // 7. Two keeps with the same id meeting the same left-over file: each its own new name.
  {
    snprintf(first, sizeof first, "%s/.invar-keep-%d-%d.part", dir, pid, 7);
    put_file(first, "left");
    char a[PATH_MAX], b[PATH_MAX];
    FILE *fa = mb_keep_stage_open(dir, pid, 7, a, sizeof a);
    FILE *fb = mb_keep_stage_open(dir, pid, 7, b, sizeof b);
    CHECK(fa != NULL && fb != NULL);
    CHECK(strcmp(a, b) != 0 && strcmp(a, first) != 0 && strcmp(b, first) != 0);
    if (fa) fclose(fa);
    if (fb) fclose(fb);
    CHECK(strcmp(read_file(first, buf, sizeof buf), "left") == 0);
  }

  // (the scratch directory taken off)
  char cmd[PATH_MAX + 16];
  snprintf(cmd, sizeof cmd, "rm -rf '%s'", base);
  if (system(cmd) != 0) fprintf(stderr, "warning: could not remove %s\n", base);

  if (failed) return 1;
  printf("linux_keep_stage_test: ok\n");
  return 0;
}
