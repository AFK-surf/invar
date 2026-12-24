// LD_PRELOADed into everything an install runs (scripts/check-linux-update-kill.sh): each call that changes what is on
// the disk, or starts a program, counted in the file KILL_COUNT across all its processes, and the whole process group
// killed before the KILL_AT-th.
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

static void step(void) {
  const char *at = getenv("KILL_AT"), *count = getenv("KILL_COUNT");
  if (!at || !count) return;
  int fd = (int)syscall(SYS_openat, AT_FDCWD, count, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
  if (fd < 0) return;
  if (write(fd, ".", 1) == 1 && lseek(fd, 0, SEEK_END) == atol(at)) kill(0, SIGKILL);
  close(fd);
}

#define REAL(name) ((__typeof__(&name))dlsym(RTLD_NEXT, #name))
#define STEP(ret, name, params, args) \
  ret name params {                   \
    step();                           \
    return REAL(name) args;           \
  }
STEP(int, rename, (const char *a, const char *b), (a, b))
STEP(int, renameat, (int d, const char *a, int e, const char *b), (d, a, e, b))
STEP(int, renameat2, (int d, const char *a, int e, const char *b, unsigned f), (d, a, e, b, f))
STEP(int, unlink, (const char *a), (a))
STEP(int, unlinkat, (int d, const char *a, int f), (d, a, f))
STEP(int, rmdir, (const char *a), (a))
STEP(int, mkdir, (const char *a, mode_t m), (a, m))
STEP(int, mkdirat, (int d, const char *a, mode_t m), (d, a, m))
STEP(int, symlink, (const char *a, const char *b), (a, b))
STEP(int, link, (const char *a, const char *b), (a, b))
STEP(int, chmod, (const char *a, mode_t m), (a, m))
STEP(int, fchmodat, (int d, const char *a, mode_t m, int f), (d, a, m, f))
STEP(int, execve, (const char *a, char *const v[], char *const e[]), (a, v, e))
STEP(int, execvp, (const char *a, char *const v[]), (a, v))

#define OPEN(name, params, args)                  \
  int name params {                               \
    mode_t m = 0;                                 \
    if (f & O_CREAT) {                            \
      va_list ap;                                 \
      va_start(ap, f);                            \
      m = (mode_t)va_arg(ap, int);                \
      va_end(ap);                                 \
      step();                                     \
    }                                             \
    return REAL(name) args;                       \
  }
OPEN(open, (const char *a, int f, ...), (a, f, m))
OPEN(open64, (const char *a, int f, ...), (a, f, m))
OPEN(openat, (int d, const char *a, int f, ...), (d, a, f, m))
OPEN(openat64, (int d, const char *a, int f, ...), (d, a, f, m))

#define FOPEN(name)                               \
  FILE *name(const char *a, const char *how) {    \
    if (strpbrk(how, "wa")) step();               \
    return REAL(name)(a, how);                    \
  }
FOPEN(fopen)
FOPEN(fopen64)
