// keep_stage.h: the part file a keep's bytes go to while they come (linux_app.c / win_app.c mb_host_keep_begin),
// always a new file of this process's own: created exclusively (O_CREAT | O_EXCL | O_NOFOLLOW; CREATE_NEW), never
// opened over, truncating or following a file or link already at its name. A name taken (a part file left by an
// earlier run, or a file or link planted there) is tried again under a name with a fresh nonce, at most
// MB_KEEP_STAGE_TRIES times; nothing found is ever written or removed. Self-contained (libc / Win32 only) so the
// native tests compile it alone (tests/linux_keep_stage_test.c, tests/win_keep_stage_test.c).
#ifndef MB_KEEP_STAGE_H
#define MB_KEEP_STAGE_H

#include <stddef.h>
#include <stdint.h>

#define MB_KEEP_STAGE_TRIES 64

// a nonce for the next name tried: differs call to call within a process (the counter) and run to run (the clock)
static uint32_t mb_keep_stage_mix(uint64_t x) {
  x ^= x >> 33;
  x *= 0xff51afd7ed558ccdULL;
  x ^= x >> 33;
  x *= 0xc4ceb9fe1a85ec53ULL;
  x ^= x >> 33;
  return (uint32_t)x;
}

#ifdef _WIN32

#include <windows.h>
#include <wchar.h>

static uint32_t mb_keep_stage_nonce(void) {
  static volatile LONG counter = 0;
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return mb_keep_stage_mix((uint64_t)t.QuadPart ^ ((uint64_t)(uint32_t)InterlockedIncrement(&counter) << 40));
}

// A new part file in `dir` (ending in a backslash, as GetTempPathW gives it) for keep `id`: its handle (opened for
// writing, FILE_ATTRIBUTE_TEMPORARY) and its path in `out` (`cap` wide chars); INVALID_HANDLE_VALUE and `out` empty
// where none could be made (every name tried taken, the directory not writable, the path too long).
static HANDLE mb_keep_stage_open_w(const wchar_t *dir, unsigned long pid, int id, wchar_t *out, size_t cap) {
  if (!out || cap == 0) return INVALID_HANDLE_VALUE;
  out[0] = 0;
  if (!dir) return INVALID_HANDLE_VALUE;
  for (int attempt = 0; attempt < MB_KEEP_STAGE_TRIES; attempt++) {
    int n = attempt == 0
                ? _snwprintf(out, cap, L"%lsinvar-keep-%lu-%d.part", dir, pid, id)
                : _snwprintf(out, cap, L"%lsinvar-keep-%lu-%d-%d-%08lx.part", dir, pid, id, attempt,
                             (unsigned long)mb_keep_stage_nonce());
    if (n < 0 || (size_t)n >= cap) break;
    HANDLE f = CreateFileW(out, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (f != INVALID_HANDLE_VALUE) return f;
    DWORD e = GetLastError();
    if (e != ERROR_FILE_EXISTS && e != ERROR_ALREADY_EXISTS) break;
  }
  out[0] = 0;
  return INVALID_HANDLE_VALUE;
}

#else

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

#ifndef O_CLOEXEC
#define O_CLOEXEC 0
#endif
#ifndef O_NOFOLLOW
#define O_NOFOLLOW 0
#endif

static uint32_t mb_keep_stage_nonce(void) {
  static uint64_t counter = 0;
  struct timespec t = {0, 0};
  clock_gettime(CLOCK_MONOTONIC, &t);
  counter++;
  return mb_keep_stage_mix(((uint64_t)t.tv_sec * 1000000000ULL + (uint64_t)t.tv_nsec) ^ (counter << 40) ^
                           (uint64_t)(uintptr_t)&counter);
}

// A new part file in `dir` for keep `id`: opened for writing ("wb"), its path in `out` (`cap` bytes); NULL and `out`
// empty where none could be made (every name tried taken, the directory not writable, the path too long).
static FILE *mb_keep_stage_open(const char *dir, int pid, int id, char *out, size_t cap) {
  if (!out || cap == 0) return NULL;
  out[0] = 0;
  if (!dir) return NULL;
  for (int attempt = 0; attempt < MB_KEEP_STAGE_TRIES; attempt++) {
    int n = attempt == 0 ? snprintf(out, cap, "%s/.invar-keep-%d-%d.part", dir, pid, id)
                         : snprintf(out, cap, "%s/.invar-keep-%d-%d-%d-%08x.part", dir, pid, id, attempt,
                                    (unsigned)mb_keep_stage_nonce());
    if (n < 0 || (size_t)n >= cap) break;
    int fd = open(out, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd >= 0) {
      FILE *f = fdopen(fd, "wb");
      if (f) return f;
      // (ours, just made, empty: taken off again)
      close(fd);
      unlink(out);
      break;
    }
    if (errno != EEXIST) break;
  }
  out[0] = 0;
  return NULL;
}

#endif

#endif
