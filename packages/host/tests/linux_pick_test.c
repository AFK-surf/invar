// Native Linux unit test for desktop zero-copy file pick (`hold=true`, kind + 16) vs whole-file pick
// (`hold=false`) in `packages/host/native/linux_app.c`.
// Linked against the compiled Linux host objects (`linux_*.o` + `wake_bridge.o`) in `scripts/check-linux-host.sh`.
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <glib.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "moonbit.h"

// Minimal MoonBit allocator stubs so we can link directly against `linux_*.o` without `libpionrt.a`.
moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + ((size_t)len + 1) * sizeof(uint16_t));
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  return (moonbit_string_t)(raw + 2);
}

moonbit_string_t moonbit_make_string(int32_t len, uint16_t fill) {
  moonbit_string_t s = moonbit_make_string_raw(len);
  for (int32_t i = 0; i < len; i++) s[i] = fill;
  return s;
}

moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + (size_t)len + 1);
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  uint8_t *p = (uint8_t *)(raw + 2);
  if (len > 0) memset(p, fill, (size_t)len);
  return p;
}

void moonbit_decref(void *p) { (void)p; }

typedef void (*mb_outside_fn)(int32_t kind, int32_t id, int32_t value);
extern int32_t mb_host_set_outside(mb_outside_fn f);
extern int32_t mb_host_pick_start(int32_t kind);
extern int32_t mb_host_pick_state(int32_t id);
extern int32_t mb_host_pick_count(int32_t id);
extern moonbit_string_t mb_host_pick_name(int32_t id, int32_t i);
extern moonbit_string_t mb_host_pick_info(int32_t id, int32_t i);
extern moonbit_bytes_t mb_host_pick_bytes(int32_t id, int32_t i);
extern void mb_host_pick_end(int32_t id);

static int32_t g_last_kind = 0, g_last_id = 0, g_last_val = 0;
static void on_outside(int32_t kind, int32_t id, int32_t val) {
  g_last_kind = kind;
  g_last_id = id;
  g_last_val = val;
}

static char *mstr_to_utf8(moonbit_string_t s) {
  if (!s) return g_strdup("");
  int32_t n = Moonbit_array_length(s);
  return g_utf16_to_utf8(s, n, NULL, NULL, NULL);
}

static void pump_glib(void) {
  for (int i = 0; i < 32 && g_main_context_iteration(NULL, FALSE); i++) {
  }
}

int main(void) {
  mb_host_set_outside(on_outside);

  char tmpl[] = "/tmp/invar_linux_pick_XXXXXX";
  char *dir = mkdtemp(tmpl);
  assert(dir != NULL);

  char *small_p = g_strdup_printf("%s/hello.txt", dir);
  char *tab_p = g_strdup_printf("%s/a\tb.bin", dir);
  char *sparse_p = g_strdup_printf("%s/sparse_1_5g.bin", dir);
  char *sub_dir = g_strdup_printf("%s/subdir", dir);
  char *noread_p = g_strdup_printf("%s/secret_000.bin", dir);
  char *missing_p = g_strdup_printf("%s/missing.bin", dir);

  assert(g_file_set_contents(small_p, "hello-linux-zc", 14, NULL));
  assert(g_file_set_contents(tab_p, "tab-data", 8, NULL));
  assert(mkdir(sub_dir, 0700) == 0);
  assert(g_file_set_contents(noread_p, "secret", 6, NULL));
  assert(chmod(noread_p, 0000) == 0);

  // 1.5 GiB sparse file (0 disk blocks): proves hold=true does ZERO file-content read into RAM.
  const off_t sparse_sz = (off_t)(1536ULL * 1024ULL * 1024ULL);
  int sfd = open(sparse_p, O_CREAT | O_RDWR | O_TRUNC, 0600);
  assert(sfd >= 0);
  assert(ftruncate(sfd, sparse_sz) == 0);
  close(sfd);

  char *canned = g_strdup_printf("%s|%s|%s|%s|%s|%s", small_p, tab_p, sparse_p, sub_dir, noread_p, missing_p);
  g_setenv("MBUI_PICK_FILES", canned, TRUE);

  // 1. by_path=true (Files=2 | 16 | 32 = 50 and Files=2 | 32 = 34): zero-copy metadata + path via pk_info, 0 bytes read.
  int32_t zc_kinds[2] = {2 + 16 + 32, 2 + 32};
  for (int k = 0; k < 2; k++) {
    int32_t pid = mb_host_pick_start(zc_kinds[k]);
    assert(pid > 0);
    pump_glib();
    assert(g_last_kind == 3 && g_last_id == pid && g_last_val == 1);
    assert(mb_host_pick_state(pid) == 1);
    int expect_n = (geteuid() == 0) ? 4 : 3;
    assert(mb_host_pick_count(pid) == expect_n);

    char *n0 = mstr_to_utf8(mb_host_pick_name(pid, 0));
    char *i0 = mstr_to_utf8(mb_host_pick_info(pid, 0));
    moonbit_bytes_t b0 = mb_host_pick_bytes(pid, 0);
    char *want_i0 = g_strdup_printf("0\t14\t%s", small_p);
    assert(strcmp(n0, "hello.txt") == 0);
    assert(Moonbit_array_length(b0) == 0);
    assert(strcmp(i0, want_i0) == 0);

    char *n1 = mstr_to_utf8(mb_host_pick_name(pid, 1));
    char *i1 = mstr_to_utf8(mb_host_pick_info(pid, 1));
    moonbit_bytes_t b1 = mb_host_pick_bytes(pid, 1);
    char *want_i1 = g_strdup_printf("0\t8\t%s", tab_p);
    assert(strcmp(n1, "a\tb.bin") == 0);
    assert(Moonbit_array_length(b1) == 0);
    assert(strcmp(i1, want_i1) == 0);

    char *n2 = mstr_to_utf8(mb_host_pick_name(pid, 2));
    char *i2 = mstr_to_utf8(mb_host_pick_info(pid, 2));
    moonbit_bytes_t b2 = mb_host_pick_bytes(pid, 2);
    char *want_i2 = g_strdup_printf("0\t%llu\t%s", (unsigned long long)sparse_sz, sparse_p);
    assert(strcmp(n2, "sparse_1_5g.bin") == 0);
    assert(Moonbit_array_length(b2) == 0);
    assert(strcmp(i2, want_i2) == 0);

    mb_host_pick_end(pid);
    assert(mb_host_pick_state(pid) == -1);
    assert(mb_host_pick_count(pid) == 0);

    g_free(n0);
    g_free(i0);
    g_free(want_i0);
    g_free(n1);
    g_free(i1);
    g_free(want_i1);
    g_free(n2);
    g_free(i2);
    g_free(want_i2);
  }

  // 2. by_path=false — BOTH hold=true (2+16=18) AND hold=false (2): backward-compatible whole-file read into
  //    bytes, empty pk_info, and >1 GiB sparse file rejected by the 1 GiB cap!
  int32_t whole_kinds[2] = {2 + 16, 2};
  for (int k = 0; k < 2; k++) {
    int32_t pid2 = mb_host_pick_start(whole_kinds[k]);
    assert(pid2 > 0);
    pump_glib();
    assert(mb_host_pick_state(pid2) == 1);
    int expect_whole = (geteuid() == 0) ? 3 : 2;  // small_p + tab_p (sparse 1.5 GiB skipped!)
    assert(mb_host_pick_count(pid2) == expect_whole);
    char *i2_0 = mstr_to_utf8(mb_host_pick_info(pid2, 0));
    moonbit_bytes_t b2_0 = mb_host_pick_bytes(pid2, 0);
    assert(strcmp(i2_0, "") == 0);
    assert(Moonbit_array_length(b2_0) == 14 && memcmp(b2_0, "hello-linux-zc", 14) == 0);
    mb_host_pick_end(pid2);
    g_free(i2_0);
  }

  g_unsetenv("MBUI_PICK_FILES");
  chmod(noread_p, 0600);
  unlink(small_p);
  unlink(tab_p);
  unlink(sparse_p);
  unlink(noread_p);
  rmdir(sub_dir);
  rmdir(dir);
  g_free(small_p);
  g_free(tab_p);
  g_free(sparse_p);
  g_free(sub_dir);
  g_free(noread_p);
  g_free(missing_p);
  g_free(canned);

  printf("linux_pick_test: ok\n");
  return 0;
}
