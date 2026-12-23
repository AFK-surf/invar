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
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#include <wchar.h>
#define RMDIR _rmdir
static wchar_t *test_wpath(const char *utf8) {
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, NULL, 0);
  if (n <= 0) return NULL;
  wchar_t *w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
  if (!w) return NULL;
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8, -1, w, n) != n) {
    free(w);
    return NULL;
  }
  return w;
}
#else
#include <sys/wait.h>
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
  // 1. Verify stubbed film_none.c contract through film_bridge.c (all 23 pion_film_* externs).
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
  CHECK(pion_film_write_file(file_path, (int64_t)strlen(file_path), (const uint8_t *)payload, (int64_t)(sizeof payload - 1)) == 1);
  CHECK(pion_film_write_file(file_path, (int64_t)strlen(file_path), NULL, 1) == 0);
  CHECK(pion_film_write_file(file_path, (int64_t)strlen(file_path), (const uint8_t *)payload, -1) == 0);
  // Restore non-empty payload (above rejected calls must leave file intact).
  CHECK(pion_film_file_size(file_path, (int64_t)strlen(file_path)) == (int64_t)(sizeof payload - 1));

  CHECK(pion_film_file_size(file_path, (int64_t)strlen(file_path)) == (int64_t)(sizeof payload - 1));
  uint8_t buf[64];
  memset(buf, 0, sizeof buf);
  int64_t got = pion_film_read_file(file_path, (int64_t)strlen(file_path), buf, (int64_t)sizeof buf);
  CHECK(got == (int64_t)(sizeof payload - 1));
  CHECK(memcmp(buf, payload, sizeof payload - 1) == 0);
  // cap == 0 with NULL buffer returns 0; cap > 0 with NULL buffer is rejected cleanly.
  CHECK(pion_film_read_file(file_path, (int64_t)strlen(file_path), NULL, 0) == 0);
  CHECK(pion_film_read_file(file_path, (int64_t)strlen(file_path), NULL, 1) == -1);

  // Regular file as parent component must fail EEXIST stat directory check cleanly.
  CHECK(pion_film_ensure_parent_dir(conflict_path, (int64_t)strlen(conflict_path)) == 0);

  CHECK(pion_film_remove_file(file_path, (int64_t)strlen(file_path)) == 1);
  CHECK(pion_film_remove_file(file_path, (int64_t)strlen(file_path)) == 0);
  CHECK(pion_film_file_size(file_path, (int64_t)strlen(file_path)) == -1);

  CHECK(RMDIR(dir_b) == 0);
  CHECK(RMDIR(dir_a) == 0);
  CHECK(RMDIR(root_dir) == 0);

  // Embedded NUL bytes and non-positive lengths must be rejected safely across all helpers.
  const char nul_path[] = {'a', '\0', 'b'};
  CHECK(pion_film_file_size(nul_path, 3) == -1);
  CHECK(pion_film_read_file(nul_path, 3, buf, (int64_t)sizeof buf) == -1);
  CHECK(pion_film_remove_file(nul_path, 3) == 0);
  CHECK(pion_film_write_file(nul_path, 3, (const uint8_t *)payload, 4) == 0);
  CHECK(pion_film_ensure_parent_dir(nul_path, 3) == 0);
  CHECK(pion_film_file_size("", 0) == -1);
  CHECK(pion_film_read_file(file_path, (int64_t)strlen(file_path), buf, -1) == -1);

  // Non-ASCII UTF-8 nested directory & file roundtrip (exercises wide-char _wfopen/_wmkdir/_wstat64/_wremove on Windows).
  char u8_root[512];
  char u8_sub[512];
  char u8_file[512];
  snprintf(u8_root, sizeof u8_root, "%s/invar_film_u8_%d_\xE6\xB5\x8B\xE8\xAF\x95", tmp, (int)pid);
  snprintf(u8_sub, sizeof u8_sub, "%s/\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E_\xCE\xB1\xCE\xB2", u8_root);
  snprintf(u8_file, sizeof u8_file, "%s/\xE5\x9B\xBE_\xCE\xBB.bin", u8_sub);
  CHECK(pion_film_ensure_parent_dir(u8_file, (int64_t)strlen(u8_file)) == 1);
  CHECK(pion_film_ensure_parent_dir(u8_file, (int64_t)strlen(u8_file)) == 1);
#ifdef _WIN32
  {
    wchar_t *wu8 = test_wpath(u8_file);
    wchar_t *wu8_sub = test_wpath(u8_sub);
    wchar_t *wu8_root = test_wpath(u8_root);
    CHECK(wu8 != NULL && wu8_sub != NULL && wu8_root != NULL);
    struct _stat64 wst;
    CHECK(wu8_sub && _wstat64(wu8_sub, &wst) == 0 && (wst.st_mode & _S_IFDIR) != 0);
    FILE *uf = wu8 ? _wfopen(wu8, L"wb") : NULL;
    CHECK(uf != NULL);
    if (uf) {
      CHECK(fwrite(payload, 1, sizeof payload - 1, uf) == sizeof payload - 1);
      fclose(uf);
    }
    CHECK(pion_film_file_size(u8_file, (int64_t)strlen(u8_file)) == (int64_t)(sizeof payload - 1));
    memset(buf, 0, sizeof buf);
    CHECK(pion_film_read_file(u8_file, (int64_t)strlen(u8_file), buf, (int64_t)sizeof buf) == (int64_t)(sizeof payload - 1));
    CHECK(memcmp(buf, payload, sizeof payload - 1) == 0);
    CHECK(pion_film_remove_file(u8_file, (int64_t)strlen(u8_file)) == 1);
    CHECK(pion_film_file_size(u8_file, (int64_t)strlen(u8_file)) == -1);
    CHECK(wu8_sub && _wrmdir(wu8_sub) == 0);
    CHECK(wu8_root && _wrmdir(wu8_root) == 0);
    free(wu8);
    free(wu8_sub);
    free(wu8_root);
  }
#else
  {
    FILE *uf = fopen(u8_file, "wb");
    CHECK(uf != NULL);
    if (uf) {
      CHECK(fwrite(payload, 1, sizeof payload - 1, uf) == sizeof payload - 1);
      fclose(uf);
    }
    CHECK(pion_film_file_size(u8_file, (int64_t)strlen(u8_file)) == (int64_t)(sizeof payload - 1));
    memset(buf, 0, sizeof buf);
    CHECK(pion_film_read_file(u8_file, (int64_t)strlen(u8_file), buf, (int64_t)sizeof buf) == (int64_t)(sizeof payload - 1));
    CHECK(memcmp(buf, payload, sizeof payload - 1) == 0);
    CHECK(pion_film_remove_file(u8_file, (int64_t)strlen(u8_file)) == 1);
    CHECK(RMDIR(u8_sub) == 0);
    CHECK(RMDIR(u8_root) == 0);
  }
#endif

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

  // 4. Extended-length \\?\X:\... Unicode path + root-only UNC \\server\share\file.bin + malformed UNC rejection.
  CHECK(wlen >= 2 && win_tmp[1] == ':');
  if (wlen >= 2 && win_tmp[1] == ':') {
    const char *sep = (win_tmp[wlen - 1] == '\\') ? "" : "\\";
    char ext_root[600];
    char ext_sub[600];
    char ext_file[600];
    snprintf(ext_root, sizeof ext_root, "\\\\?\\%s%sinvar_ext_%d_\xE6\xB5\x8B", win_tmp, sep, (int)pid);
    snprintf(ext_sub, sizeof ext_sub, "%s\\\xE5\xAD\x90", ext_root);
    snprintf(ext_file, sizeof ext_file, "%s\\\xE5\x9B\xBE.bin", ext_sub);
    CHECK(pion_film_ensure_parent_dir(ext_file, (int64_t)strlen(ext_file)) == 1);
    CHECK(pion_film_ensure_parent_dir(ext_file, (int64_t)strlen(ext_file)) == 1);
    wchar_t *wext_f = test_wpath(ext_file);
    wchar_t *wext_s = test_wpath(ext_sub);
    wchar_t *wext_r = test_wpath(ext_root);
    CHECK(wext_f != NULL && wext_s != NULL && wext_r != NULL);
    FILE *ef = wext_f ? _wfopen(wext_f, L"wb") : NULL;
    CHECK(ef != NULL);
    if (ef) {
      CHECK(fwrite(payload, 1, sizeof payload - 1, ef) == sizeof payload - 1);
      fclose(ef);
    }
    CHECK(pion_film_file_size(ext_file, (int64_t)strlen(ext_file)) == (int64_t)(sizeof payload - 1));
    CHECK(pion_film_remove_file(ext_file, (int64_t)strlen(ext_file)) == 1);
    CHECK(wext_s && _wrmdir(wext_s) == 0);
    CHECK(wext_r && _wrmdir(wext_r) == 0);
    free(wext_f);
    free(wext_s);
    free(wext_r);
    printf("win_film_bridge_test: extended-length Unicode path ok\n");
  }
  // Root-only UNC / extended-UNC paths must not attempt _wmkdir on \\server or \\server\share.
  const char *unc_root_file = "\\\\server\\share\\shot.png";
  const char *ext_unc_root_file = "\\\\?\\UNC\\server\\share\\shot.png";
  const char *bad_unc_no_share = "\\\\server\\shot.png";
  const char *bad_ext_unc_no_share = "\\\\?\\UNC\\server\\shot.png";
  CHECK(pion_film_ensure_parent_dir(unc_root_file, (int64_t)strlen(unc_root_file)) == 1);
  CHECK(pion_film_ensure_parent_dir(ext_unc_root_file, (int64_t)strlen(ext_unc_root_file)) == 1);
  // Malformed UNC / verbatim paths missing share or using '/' under \\?\ must be rejected cleanly.
  const char *bad_ext_unc_slash = "\\\\?\\UNC/server/share/shot.png";
  CHECK(pion_film_ensure_parent_dir(bad_unc_no_share, (int64_t)strlen(bad_unc_no_share)) == 0);
  CHECK(pion_film_ensure_parent_dir(bad_ext_unc_no_share, (int64_t)strlen(bad_ext_unc_no_share)) == 0);
  CHECK(pion_film_ensure_parent_dir(bad_ext_unc_slash, (int64_t)strlen(bad_ext_unc_slash)) == 0);
  // Invalid UTF-8 byte sequence must be rejected cleanly by MB_ERR_INVALID_CHARS.
  const char bad_utf8[] = {'C', ':', '\\', (char)0xFF, (char)0xFE, '\\', 'a', '.', 'b'};
  CHECK(pion_film_ensure_parent_dir(bad_utf8, (int64_t)sizeof bad_utf8) == 0);
  CHECK(pion_film_file_size(bad_utf8, (int64_t)sizeof bad_utf8) == -1);
#endif

  // 5. pion_film_run_dir: this run's own directory, its last part `invar_film_<pid>_` and a suffix of its own.
  char run_dir[4096];
  int64_t run_n = pion_film_run_dir(run_dir, (int64_t)sizeof run_dir - 1);
  if (run_n <= 0 || run_n >= (int64_t)sizeof run_dir) {
    fprintf(stderr, "win_film_bridge_test: pion_film_run_dir gave %lld\n", (long long)run_n);
    return 1;
  }
  run_dir[run_n] = '\0';
  CHECK(pion_film_run_dir(run_dir + run_n, 0) == run_n);  // (made once: the same, cap 0 writes nothing)
  {
    const char *leaf = run_dir;
    for (const char *p = run_dir; *p; p++) {
      if (*p == '/' || *p == '\\') leaf = p + 1;
    }
    char want[64];
    snprintf(want, sizeof want, "invar_film_%d_", (int)pid);
    CHECK(strncmp(leaf, want, strlen(want)) == 0 && strlen(leaf) > strlen(want));
  }
  char run_file[4200];
  snprintf(run_file, sizeof run_file, "%s/frame.txt", run_dir);
#ifdef _WIN32
  wchar_t *wrun = test_wpath(run_file);
  FILE *rf = wrun ? _wfopen(wrun, L"wb") : NULL;
  free(wrun);
#else
  FILE *rf = fopen(run_file, "wb");
#endif
  CHECK(rf != NULL);
  if (rf) {
    CHECK(fwrite(payload, 1, sizeof payload - 1, rf) == sizeof payload - 1);
    fclose(rf);
  }
#ifndef _WIN32
  // 6. fork(): the child makes a directory of its own, and its exit removes that one, never its parent's.
  {
    int fds[2];
    if (pipe(fds) != 0) {
      fprintf(stderr, "win_film_bridge_test: pipe failed\n");
      return 1;
    }
    fflush(NULL);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
      close(fds[0]);
      char mine[4096];
      int64_t n = pion_film_run_dir(mine, (int64_t)sizeof mine - 1);
      if (n > 0 && n < (int64_t)sizeof mine) {
        mine[n] = '\0';
        if (write(fds[1], mine, (size_t)n) != (ssize_t)n) exit(4);
      }
      close(fds[1]);
      exit(n > 0 && strcmp(mine, run_dir) != 0 ? 0 : 3);
    }
    if (child > 0) {
      close(fds[1]);
      char got_dir[4096];
      ssize_t r = read(fds[0], got_dir, sizeof got_dir - 1);
      got_dir[r > 0 ? r : 0] = '\0';
      close(fds[0]);
      int status = 0;
      CHECK(waitpid(child, &status, 0) == child);
      CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
      struct stat cst;
      CHECK(stat(run_dir, &cst) == 0 && S_ISDIR(cst.st_mode));
      CHECK(pion_film_file_size(run_file, (int64_t)strlen(run_file)) == (int64_t)(sizeof payload - 1));
      CHECK(r > 0 && strcmp(got_dir, run_dir) != 0);
      CHECK(r > 0 && stat(got_dir, &cst) != 0);
    }
  }
  // 7. a relative TMPDIR: the directory is made from its absolute path, so the exit removes it after a chdir too.
  // (rel_root is made in this run's own directory, which no other run has: nothing here meets another's files)
  {
    char rel_root[4200];
    char rel_tmp[4300];
    snprintf(rel_root, sizeof rel_root, "%s/rel_root", run_dir);
    snprintf(rel_tmp, sizeof rel_tmp, "%s/rel", rel_root);
    if (mkdir(rel_root, 0700) != 0) {
      fprintf(stderr, "win_film_bridge_test: mkdir %s failed\n", rel_root);
      return 1;
    }
    if (mkdir(rel_tmp, 0700) != 0) {
      fprintf(stderr, "win_film_bridge_test: mkdir %s failed\n", rel_tmp);
      RMDIR(rel_root);
      return 1;
    }
    char rel_abs[4096];
    int fds[2];
    if (!realpath(rel_tmp, rel_abs) || pipe(fds) != 0) {
      fprintf(stderr, "win_film_bridge_test: realpath or pipe failed\n");
      RMDIR(rel_tmp);
      RMDIR(rel_root);
      return 1;
    }
    fflush(NULL);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
      close(fds[0]);
      if (chdir(rel_root) != 0 || setenv("TMPDIR", "rel", 1) != 0) exit(5);
      char mine[4096];
      int64_t n = pion_film_run_dir(mine, (int64_t)sizeof mine - 1);
      if (n <= 0 || n >= (int64_t)sizeof mine) exit(6);
      mine[n] = '\0';
      char nested[4200];
      snprintf(nested, sizeof nested, "%s/a/b/shot.bin", mine);
      if (!pion_film_ensure_parent_dir(nested, (int64_t)strlen(nested))) exit(7);
      FILE *nf = fopen(nested, "wb");
      if (!nf) exit(8);
      fclose(nf);
      if (write(fds[1], mine, (size_t)n) != (ssize_t)n) exit(9);
      close(fds[1]);
      if (chdir("/") != 0) exit(10);
      exit(0);
    }
    if (child > 0) {
      close(fds[1]);
      char got_dir[4096];
      ssize_t r = read(fds[0], got_dir, sizeof got_dir - 1);
      got_dir[r > 0 ? r : 0] = '\0';
      close(fds[0]);
      int status = 0;
      CHECK(waitpid(child, &status, 0) == child);
      CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
      CHECK(r > 0 && got_dir[0] == '/' && strncmp(got_dir, rel_abs, strlen(rel_abs)) == 0);
      struct stat cst;
      CHECK(r > 0 && stat(got_dir, &cst) != 0);
      CHECK(RMDIR(rel_tmp) == 0);
      CHECK(RMDIR(rel_root) == 0);
    }
  }
#endif

  if (failed) return 1;
  printf("win_film_bridge_test: ok\n");
  return 0;
}
