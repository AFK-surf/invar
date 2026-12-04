// Verifies that packages/film/native/film_bridge.c compiles and links cleanly
// against packages/host/native/film_none.c on Windows (and POSIX), resolving
// every pion_film_* symbol declared by packages/film/src/film_native.pion and
// exercising _WIN32 directory/stat/file/pid helpers at runtime.
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <direct.h>
#define RMDIR _rmdir
#else
#include <unistd.h>
#define RMDIR rmdir
#endif

#include "moonbit.h"

// Minimal runtime string stubs matching packages/host/compat/moonbit.h layout.
moonbit_string_t moonbit_make_string_raw(int32_t size) {
  int32_t n = size > 0 ? size : 0;
  uint32_t *hdr = (uint32_t *)calloc(1, 2 * sizeof(uint32_t) + (size_t)(n + 1) * sizeof(uint16_t));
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

// All 22 extern "C" symbols referenced by packages/film/src/film_native.pion.
extern int32_t pion_film_supported(void);
extern void pion_film_set_view(double w, double h, double scale);
extern void pion_film_dirty(double x, double y, double w, double h);
extern double pion_film_now_ms(void);
extern void pion_film_spin(double ms);
extern int32_t pion_film_open(const char *path, int64_t path_len, int32_t w, int32_t h, int32_t fps);
extern int32_t pion_film_draw(const double *inst, int32_t count, double r, double g, double b);
extern int32_t pion_film_put(int32_t k);
extern int32_t pion_film_close(int32_t frames);
extern int32_t pion_film_finish(int32_t publish);
extern int32_t pion_film_snapshot(const char *path, int64_t path_len, int32_t transparent);
extern int32_t pion_film_snapshot_inst(const double *inst, int32_t count, double r, double g, double b,
                                       int32_t transparent, int32_t async_write, const char *path, int64_t path_len);
extern int32_t pion_film_flush_snapshots(void);
extern int32_t pion_film_png_pair(const uint8_t *bgra, int32_t w, int32_t h, const char *fast_path, int64_t fast_len,
                                  const char *ref_path, int64_t ref_len);
extern int32_t pion_film_snapshot_reference(const char *path, int64_t path_len, int32_t transparent);
extern int32_t pion_film_png_verify_strict(const char *path, int64_t path_len);
extern void pion_film_say(const char *msg, int64_t msg_len);
extern int64_t pion_film_file_size(const char *path, int64_t path_len);
extern int64_t pion_film_read_file(const char *path, int64_t path_len, uint8_t *out, int64_t cap);
extern int32_t pion_film_pid(void);
extern int32_t pion_film_remove_file(const char *path, int64_t path_len);
extern int32_t pion_film_ensure_parent_dir(const char *path, int64_t path_len);

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

int main(void) {
  // 1. Verify stubbed film_none.c contract through film_bridge.c.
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
  // Second call exercises the EEXIST -> _stat/_S_IFDIR branch.
  CHECK(pion_film_ensure_parent_dir(file_path, (int64_t)strlen(file_path)) == 1);

#ifdef _WIN32
  char win_dir_c[512];
  char win_file[512];
  snprintf(win_dir_c, sizeof win_dir_c, "%s\\win_c", root_dir);
  snprintf(win_file, sizeof win_file, "%s\\shot.bin", win_dir_c);
  CHECK(pion_film_ensure_parent_dir(win_file, (int64_t)strlen(win_file)) == 1);
  CHECK(pion_film_ensure_parent_dir(win_file, (int64_t)strlen(win_file)) == 1);
#endif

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

#ifdef _WIN32
  RMDIR(win_dir_c);
#endif
  RMDIR(dir_b);
  RMDIR(dir_a);
  RMDIR(root_dir);

  if (failed) return 1;
  printf("win_film_bridge_test: ok\n");
  return 0;
}
