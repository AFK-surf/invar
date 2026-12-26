// The general pasteboard is one for every program of a user's: two tests of a run that clear it and read back what they
// put there clear each other's. Each takes this lock right before the first of that and lets go of it right after the
// last, well under a second later. An flock: one whose holder dies is let go of by the system.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <time.h>
#include <unistd.h>

// What pasteboard_unlock takes; or -1, and why is said: it could not be had, or was another test's for 30 s. The
// pasteboard is not the caller's then: it leaves it alone.
static int pasteboard_lock(void) {
  // (the user's own temporary directory, TMPDIR unless a run was given another: the pasteboard is the same one still.
  // The file stays: were it removed, one waiting on it and one making it anew would each have a lock)
  char path[PATH_MAX] = "";
  size_t n = confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof path);
  if (n <= 1 || n >= sizeof path || path[0] != '/' ||
      strlcat(path, "invar-test-pasteboard.lock", sizeof path) >= sizeof path) {
    // (none, cut short, or found from where each test runs: each could have a lock of its own)
    fprintf(stderr, "pasteboard lock: no directory for it: %zu bytes, '%.80s'\n", n, path);
    return -1;
  }
  uint64_t end = clock_gettime_nsec_np(CLOCK_MONOTONIC) + 30000000000ull;  // (ns)
  int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  while (fd < 0 || flock(fd, LOCK_EX | LOCK_NB)) {
    int waits = fd >= 0 && (errno == EWOULDBLOCK || errno == EINTR);
    if (!waits || clock_gettime_nsec_np(CLOCK_MONOTONIC) > end) {
      fprintf(stderr, "pasteboard lock %s: %s\n", path, waits ? "another test's for 30 s" : strerror(errno));
      if (fd >= 0) close(fd);
      return -1;
    }
    usleep(2000);
  }
  return fd;
}

static void pasteboard_unlock(int lock) {
  if (lock >= 0) close(lock);
}
