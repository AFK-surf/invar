// Shared pure-POSIX slot-to-launcher path resolution for Linux (`linux_life.h` and `linux_updater_test.c`).
#ifndef MB_LINUX_SLOT_PATH_H
#define MB_LINUX_SLOT_PATH_H

#include <stdio.h>
#include <string.h>
#include <unistd.h>

// Resolve the root compatibility wrapper (`<root>/app/<base>`) when running inside an immutable slot
// (`<root>/releases/<build>/<base>`) so login autostart enters via `*-updater launch-slot` and survives old-slot GC.
static int mb_linux_launcher_exec_path_from(const char *exe, char *out, size_t cap) {
  if (!exe || !*exe || !out || cap == 0) return 0;
  const char *leaf = strrchr(exe, '/');
  if (leaf) {
    char dir[1024];
    size_t dlen = (size_t)(leaf - exe);
    if (dlen > 0 && dlen < sizeof dir) {
      memcpy(dir, exe, dlen);
      dir[dlen] = 0;
      char *s1 = strrchr(dir, '/');
      if (s1) {
        *s1 = 0;
        char *s2 = strrchr(dir, '/');
        if (s2 && strcmp(s2 + 1, "releases") == 0) {
          *s2 = 0;
          char cand[1280];
          int r = snprintf(cand, sizeof cand, "%s/app/%s", dir, leaf + 1);
          if (r > 0 && (size_t)r < sizeof cand && access(cand, X_OK) == 0) {
            snprintf(out, cap, "%s", cand);
            return 1;
          }
        }
      }
    }
  }
  snprintf(out, cap, "%s", exe);
  return 1;
}

#endif
