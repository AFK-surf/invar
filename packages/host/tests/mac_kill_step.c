// DYLD_INSERTed into the updater a macOS update runs (scripts/check-mac-update-kill.sh): in the command KILL_CMD
// (`apply-mac`, `recover`, `commit-health`), each call that changes what is on the disk, starts a program or ends one is
// counted in the file KILL_COUNT, and the updater killed before the KILL_AT-th. Every updater's PID is written to
// HELPER_PIDS as it starts, by which mac_update_kill_test.m waits for it.
#include <crt_externs.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int counted;

static void step(void) {
  if (!counted) return;
  int fd = open(getenv("KILL_COUNT"), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (fd < 0) return;
  if (write(fd, ".", 1) == 1 && lseek(fd, 0, SEEK_END) == atol(getenv("KILL_AT"))) kill(getpid(), SIGKILL);
  close(fd);
}

__attribute__((constructor)) static void started(void) {
  char **argv = *_NSGetArgv(), line[64];
  const char *cmd = getenv("KILL_CMD"), *pids = getenv("HELPER_PIDS");
  // Not for what the updater starts: without SIP (a CI runner) the system's own programs take it too, and dyld ends
  // them, as this library is not arm64e.
  unsetenv("DYLD_INSERT_LIBRARIES");
  if (*_NSGetArgc() < 2 || !strcmp(argv[1], "--version")) return;
  int fd = pids ? open(pids, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600) : -1;
  if (fd >= 0) {
    int n = snprintf(line, sizeof line, "%d %s\n", getpid(), argv[1]);
    if (write(fd, line, (size_t)n) != n) abort();
    close(fd);
  }
  counted = cmd && getenv("KILL_AT") && getenv("KILL_COUNT") && !strcmp(argv[1], cmd);
}

static int there(int d, const char *a) {
  struct stat st;
  return fstatat(d, a, &st, AT_SYMLINK_NOFOLLOW) == 0;
}

// (calls from this library itself go to the system's)
#define INTERPOSE(name)                                             \
  __attribute__((used, section("__DATA,__interpose"))) static const \
      struct { const void *with, *what; } interpose_##name = {(const void *)step_##name, (const void *)name};
#define STEP(ret, name, params, args, changes) \
  static ret step_##name params {              \
    if (changes) step();                       \
    return name args;                          \
  }                                            \
  INTERPOSE(name)
STEP(int, rename, (const char *a, const char *b), (a, b), 1)
STEP(int, renameatx_np, (int d, const char *a, int e, const char *b, unsigned f), (d, a, e, b, f), 1)
STEP(int, unlink, (const char *a), (a), there(AT_FDCWD, a))
STEP(int, unlinkat, (int d, const char *a, int f), (d, a, f), there(d, a))
STEP(int, rmdir, (const char *a), (a), there(AT_FDCWD, a))
STEP(int, mkdir, (const char *a, mode_t m), (a, m), !there(AT_FDCWD, a))
STEP(int, chmod, (const char *a, mode_t m), (a, m), 1)
STEP(int, kill, (pid_t p, int s), (p, s), s != 0)
STEP(pid_t, fork, (void), (), 1)
STEP(int, posix_spawn,
     (pid_t *p, const char *a, const posix_spawn_file_actions_t *f, const posix_spawnattr_t *t, char *const v[],
      char *const e[]),
     (p, a, f, t, v, e), 1)

static int step_open(const char *a, int f, ...) {
  mode_t m = 0;
  if (f & O_CREAT) {
    va_list ap;
    va_start(ap, f);
    m = (mode_t)va_arg(ap, int);
    va_end(ap);
    if (!there(AT_FDCWD, a)) step();
  }
  return open(a, f, m);
}
INTERPOSE(open)

static FILE *step_fopen(const char *a, const char *how) {
  if (strpbrk(how, "wa") && !there(AT_FDCWD, a)) step();
  return fopen(a, how);
}
INTERPOSE(fopen)
