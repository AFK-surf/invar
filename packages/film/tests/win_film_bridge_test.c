// Verifies that packages/film/native/film_bridge.c compiles and links cleanly
// against packages/host/native/film_none.c on Windows (and POSIX), resolving
// every pion_film_* symbol declared by packages/film/src/film_native.pion and
// exercising _WIN32 directory/stat/file/pid helpers at runtime.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#define RMDIR _rmdir
#else
#include <unistd.h>
#define RMDIR rmdir
#endif

#include "film_bridge.h"
#include "moonbit.h"

// Minimal runtime string stubs matching packages/host/compat/moonbit.h layout.
moonbit_string_t moonbit_make_string_raw(int32_t size) {
  int32_t n = size > 0 ? size : 0;
  uint32_t *hdr = (uint32_t *)calloc(1, 2 * sizeof(uint32_t) + (size_t)(n + 1) * sizeof(uint16_t));
  if (!hdr) abort();
  hdr[0] = (uint32_t)n;
  hdr[1] = 1u;
  return (moonbit_string_t)(hdr + 2);
}

moonbit_string_t moonbit_make_string(int32_t size, uint16_t value) {
  moonbit_string_t s = moonbit_make_string_raw(size);
  for (int32_t i = 0; i < size; i++) s[i] = value;
  return s;
}

moonbit_string_t pion_mb_str_from_utf8(const char *utf8, int64_t byte_len) {
  int32_t n = (utf8 && byte_len > 0) ? (int32_t)byte_len : 0;
  moonbit_string_t s = moonbit_make_string_raw(n);
  for (int32_t i = 0; i < n; i++) s[i] = (uint8_t)utf8[i];
  return s;
}

void moonbit_decref(void *p) {
  if (!p) return;
  uint32_t *hdr = ((uint32_t *)p) - 2;
  free(hdr);
}

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

int main(void) {
  // 1. Verify stubbed film_none.c contract through film_bridge.c (all 22 pion_film_* externs).
  CHECK(pion_film_supported() == 0);
  pion_film_set_view(640.0, 480.0, 2.0);
  pion_film_dirty(0.0, 0.0, 10.0, 10.0);
  CHECK(pion_film_now_ms() == 0.0);
  pion_film_spin(0.0);
  CHECK(pion_film_open("x.mp4", 5, 320, 240, 30) == 0);
  CHECK(pion_film_draw(NULL, 0, 0.0, 0.0, 0.0) == 0);
  CHECK(pion_film_put(0) == 0);
  CHECK(pion_film_close(0) == 0);
  CHECK(pion_film_finish(0) == 0);
  CHECK(pion_film_snapshot("x.png", 5, 0) == 0);
  CHECK(pion_film_snapshot("x.png", 5, 1) == 0);
  CHECK(pion_film_snapshot_inst(NULL, 0, 0.0, 0.0, 0.0, 0, 0, "x.png", 5) == 0);
  CHECK(pion_film_flush_snapshots() == 1);
  pion_film_say("film_bridge_smoke", 17);
#ifndef __APPLE__
  CHECK(pion_film_png_pair(NULL, 0, 0, "a.png", 5, "b.png", 5) == -1);
  CHECK(pion_film_snapshot_reference("a.png", 5, 0) == -1);
  CHECK(pion_film_png_verify_strict("a.png", 5) == -1);
#endif

  // 2. Verify pid, ensure_parent_dir (create + EEXIST stat check + file conflict), and file I/O helpers.
  int32_t pid = pion_film_pid();
  CHECK(pid > 0);

  const char *tmp = getenv("TEMP");
  if (!tmp || !tmp[0]) tmp = getenv("TMP");
  if (!tmp || !tmp[0]) tmp = "/tmp";

  char root_dir[512];
  char dir_a[512];
  char dir_b[512];
  char file_path[512];
  char conflict_path[512];
  snprintf(root_dir, sizeof root_dir, "%s/invar_film_bridge_test_%d", tmp, (int)pid);
  snprintf(dir_a, sizeof dir_a, "%s/sub_a", root_dir);
  snprintf(dir_b, sizeof dir_b, "%s/sub_b", dir_a);
  snprintf(file_path, sizeof file_path, "%s/out.bin", dir_b);
  snprintf(conflict_path, sizeof conflict_path, "%s/child.bin", file_path);

  CHECK(pion_film_ensure_parent_dir(file_path, (int64_t)strlen(file_path)) == 1);
  // Second call exercises the EEXIST -> stat/S_IFDIR branch.
  CHECK(pion_film_ensure_parent_dir(file_path, (int64_t)strlen(file_path)) == 1);

  const char payload[] = "invar-film-bridge-ok";
  FILE *f = fopen(file_path, "wb");
  CHECK(f != NULL);
  if (f) {
    CHECK(fwrite(payload, 1, sizeof payload - 1, f) == sizeof payload - 1);
    fclose(f);
  }

  CHECK(pion_film_file_size(file_path, (int64_t)strlen(file_path)) == (int64_t)(sizeof payload - 1));
  uint8_t buf[64];
  memset(buf, 0, sizeof buf);
  int64_t got = pion_film_read_file(file_path, (int64_t)strlen(file_path), buf, (int64_t)sizeof buf);
  CHECK(got == (int64_t)(sizeof payload - 1));
  CHECK(memcmp(buf, payload, sizeof payload - 1) == 0);

  // Regular file as parent component must fail EEXIST stat directory check cleanly.
  CHECK(pion_film_ensure_parent_dir(conflict_path, (int64_t)strlen(conflict_path)) == 0);

  CHECK(pion_film_remove_file(file_path, (int64_t)strlen(file_path)) == 1);
  CHECK(pion_film_remove_file(file_path, (int64_t)strlen(file_path)) == 0);
  CHECK(pion_film_file_size(file_path, (int64_t)strlen(file_path)) == -1);

  CHECK(RMDIR(dir_b) == 0);
  CHECK(RMDIR(dir_a) == 0);
  CHECK(RMDIR(root_dir) == 0);

#ifdef _WIN32
  // 3. Windows backslash-only multi-level path (two brand-new nested dirs under an uncreated root)
  // so both intermediate '\\' splitting and last_bsep selection are strictly verified on disk.
  char win_tmp[512];
  snprintf(win_tmp, sizeof win_tmp, "%s", tmp);
  for (char *p = win_tmp; *p; p++) {
    if (*p == '/') *p = '\\';
  }
  size_t wlen = strlen(win_tmp);
  while (wlen > 1 && win_tmp[wlen - 1] == '\\' && !(wlen == 3 && win_tmp[1] == ':')) {
    win_tmp[--wlen] = '\0';
  }

  char win_root[512];
  char win_dir_c[512];
  char win_dir_d[512];
  char win_file[512];
  snprintf(win_root, sizeof win_root, "%s\\invar_film_win_%d", win_tmp, (int)pid);
  snprintf(win_dir_c, sizeof win_dir_c, "%s\\win_c", win_root);
  snprintf(win_dir_d, sizeof win_dir_d, "%s\\win_d", win_dir_c);
  snprintf(win_file, sizeof win_file, "%s\\shot.bin", win_dir_d);

  CHECK(pion_film_ensure_parent_dir(win_file, (int64_t)strlen(win_file)) == 1);
  CHECK(pion_film_ensure_parent_dir(win_file, (int64_t)strlen(win_file)) == 1);

  struct _stat st;
  CHECK(_stat(win_dir_d, &st) == 0 && (st.st_mode & _S_IFDIR) != 0);

  FILE *wf = fopen(win_file, "wb");
  CHECK(wf != NULL);
  if (wf) {
    CHECK(fwrite(payload, 1, sizeof payload - 1, wf) == sizeof payload - 1);
    fclose(wf);
  }
  CHECK(pion_film_file_size(win_file, (int64_t)strlen(win_file)) == (int64_t)(sizeof payload - 1));
  CHECK(pion_film_remove_file(win_file, (int64_t)strlen(win_file)) == 1);
  CHECK(RMDIR(win_dir_d) == 0);
  CHECK(RMDIR(win_dir_c) == 0);
  CHECK(RMDIR(win_root) == 0);
#endif

  if (failed) return 1;
  printf("win_film_bridge_test: ok\n");
  return 0;
}
