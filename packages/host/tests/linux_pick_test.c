// Native Linux unit test for desktop zero-copy file pick (`hold=true`, kind + 16) vs whole-file pick
// (`hold=false`) in `packages/host/native/linux_app.c`.
// Linked against the compiled Linux host objects (`linux_*.o` + `wake_bridge.o`) in `scripts/check-linux-host.sh`.
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <glib.h>
#include <gtk/gtk.h>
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
extern int mb_host_picked_read(int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len);
extern void mb_host_picked_release(int32_t file);
extern int32_t mb_linux_pick_stage_async_for_test(int32_t kind, GInputStream *in, const char *name, const char *uri,
                                                  uint64_t known_size);
extern int32_t mb_linux_pick_live_count_for_test(void);
extern int32_t mb_linux_held_live_count_for_test(void);
extern uint64_t mb_linux_held_total_bytes_for_test(void);
extern const char *mb_linux_held_dir_for_test(void);
extern int32_t mb_host_keep_begin(moonbit_string_t name, moonbit_string_t mime, int32_t way);
extern int32_t mb_host_keep_append(int32_t id, moonbit_bytes_t data);
extern void mb_host_keep_finish(int32_t id);
extern int32_t mb_host_keep_state(int32_t id);
extern moonbit_string_t mb_host_keep_where(int32_t id);
extern void mb_host_keep_end(int32_t id);
extern int32_t mb_linux_keep_save_asking_for_test(moonbit_string_t name);
extern void mb_linux_keep_save_answer_for_test(int32_t id, GFile *f, const GError *err);
extern int mb_linux_keep_save_has_cancel_for_test(int32_t id);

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

static void wait_pick_settled(int32_t pid) {
  for (int i = 0; i < 500 && mb_host_pick_state(pid) == 0; i++) {
    pump_glib();
    if (mb_host_pick_state(pid) == 0) g_usleep(2000);
  }
  pump_glib();
}

static int count_pid_entries(const char *path, unsigned long pid) {
  GDir *d = g_dir_open(path, 0, NULL);
  if (!d) return -1;
  char prefix[64];
  snprintf(prefix, sizeof prefix, "held-%lu-", pid);
  size_t plen = strlen(prefix);
  int n = 0;
  const char *name = NULL;
  while ((name = g_dir_read_name(d)) != NULL) {
    if (strncmp(name, prefix, plen) == 0) n++;
  }
  g_dir_close(d);
  return n;
}

// Way 4 (@hostapi.pick_save_path): only where to save. Scripted (INVAR_DOWNLOADS_DIR): the path at once, nothing made
// at it (a file there left as it was), no part file; append and finish refused. The dialog's answers: a local path
// picked, dismissed (called off), a place with no local path (GVFS: failed, closed), any other error failed; an answer
// after end told no one, end cancelling the dialog.
static moonbit_string_t mstr_from_utf8(const char *s) {
  glong n = 0;
  gunichar2 *u = g_utf8_to_utf16(s, -1, NULL, &n, NULL);
  moonbit_string_t out = moonbit_make_string_raw((int32_t)n);
  memcpy(out, u, (size_t)n * sizeof(uint16_t));
  g_free(u);
  return out;
}

static int count_entries(const char *path) {
  GDir *d = g_dir_open(path, 0, NULL);
  if (!d) return -1;
  int n = 0;
  while (g_dir_read_name(d)) n++;
  g_dir_close(d);
  return n;
}

static void test_keep_save_path(void) {
  char tmpl[] = "/tmp/invar_linux_save_path_XXXXXX";
  char *dir = mkdtemp(tmpl);
  assert(dir != NULL);
  char *taken = g_strdup_printf("%s/taken.txt", dir);
  assert(g_file_set_contents(taken, "kept as it was", 14, NULL));
  g_setenv("INVAR_DOWNLOADS_DIR", dir, TRUE);
  moonbit_string_t empty = moonbit_make_string_raw(0);

  int32_t id = mb_host_keep_begin(mstr_from_utf8("re/port.txt"), empty, 4);
  assert(id > 0);
  assert(mb_host_keep_state(id) == 1);
  char *where = mstr_to_utf8(mb_host_keep_where(id));
  char *want = g_strdup_printf("%s/re_port.txt", dir);
  assert(strcmp(where, want) == 0);
  assert(!g_file_test(want, G_FILE_TEST_EXISTS));
  assert(count_entries(dir) == 1);  // (taken.txt alone: no part file either)
  assert(mb_host_keep_append(id, moonbit_make_bytes(4, 'x')) == 0);
  mb_host_keep_finish(id);
  assert(mb_host_keep_state(id) == 1);
  assert(!g_file_test(want, G_FILE_TEST_EXISTS));
  assert(count_entries(dir) == 1);
  mb_host_keep_end(id);
  assert(mb_host_keep_state(id) == -1);
  g_free(where);
  g_free(want);

  int32_t tid = mb_host_keep_begin(mstr_from_utf8("taken.txt"), empty, 4);
  assert(mb_host_keep_state(tid) == 1);
  where = mstr_to_utf8(mb_host_keep_where(tid));
  assert(strcmp(where, taken) == 0);
  char *got = NULL;
  gsize got_n = 0;
  assert(g_file_get_contents(taken, &got, &got_n, NULL));
  assert(got_n == 14 && memcmp(got, "kept as it was", 14) == 0);
  g_free(got);
  g_free(where);
  mb_host_keep_end(tid);
  assert(count_entries(dir) == 1);
  g_unsetenv("INVAR_DOWNLOADS_DIR");

  // the dialog's answers
  char *picked_p = g_strdup_printf("%s/renamed.txt", dir);
  GFile *picked = g_file_new_for_path(picked_p);
  int32_t a = mb_linux_keep_save_asking_for_test(mstr_from_utf8("a.txt"));
  assert(mb_host_keep_state(a) == 0 && mb_linux_keep_save_has_cancel_for_test(a));
  mb_linux_keep_save_answer_for_test(a, picked, NULL);
  assert(mb_host_keep_state(a) == 1 && !mb_linux_keep_save_has_cancel_for_test(a));
  where = mstr_to_utf8(mb_host_keep_where(a));
  assert(strcmp(where, picked_p) == 0);
  assert(!g_file_test(picked_p, G_FILE_TEST_EXISTS));
  g_free(where);
  // (a later answer to the same, told no one)
  GError *dismissed = g_error_new_literal(GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_DISMISSED, "dismissed");
  mb_linux_keep_save_answer_for_test(a, NULL, dismissed);
  assert(mb_host_keep_state(a) == 1);
  mb_host_keep_end(a);

  int32_t b = mb_linux_keep_save_asking_for_test(mstr_from_utf8("b.txt"));
  mb_linux_keep_save_answer_for_test(b, NULL, dismissed);
  assert(mb_host_keep_state(b) == 2);
  where = mstr_to_utf8(mb_host_keep_where(b));
  assert(where[0] == 0);
  g_free(where);
  mb_host_keep_end(b);

  GFile *remote = g_file_new_for_uri("sftp://example.invalid/home/lin/c.txt");
  int32_t c = mb_linux_keep_save_asking_for_test(mstr_from_utf8("c.txt"));
  mb_linux_keep_save_answer_for_test(c, remote, NULL);
  assert(mb_host_keep_state(c) == -1);
  mb_host_keep_end(c);

  GError *failed = g_error_new_literal(GTK_DIALOG_ERROR, GTK_DIALOG_ERROR_FAILED, "failed");
  int32_t d = mb_linux_keep_save_asking_for_test(mstr_from_utf8("d.txt"));
  mb_linux_keep_save_answer_for_test(d, NULL, failed);
  assert(mb_host_keep_state(d) == -1);
  mb_host_keep_end(d);

  // let go of while asking: the dialog cancelled, its answer after told no one
  int32_t e = mb_linux_keep_save_asking_for_test(mstr_from_utf8("e.txt"));
  mb_host_keep_end(e);
  assert(!mb_linux_keep_save_has_cancel_for_test(e));
  mb_linux_keep_save_answer_for_test(e, picked, NULL);
  assert(mb_host_keep_state(e) == -1);
  where = mstr_to_utf8(mb_host_keep_where(e));
  assert(where[0] == 0);
  g_free(where);

  g_error_free(dismissed);
  g_error_free(failed);
  g_object_unref(picked);
  g_object_unref(remote);
  g_free(picked_p);
  unlink(taken);
  g_free(taken);
  assert(count_entries(dir) == 0);
  rmdir(dir);
}

int main(void) {
  mb_host_set_outside(on_outside);
  test_keep_save_path();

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
  g_setenv("INVAR_PICK_FILES", canned, TRUE);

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
  assert(mb_linux_pick_live_count_for_test() == 0);

  // 3. Pick slot reclamation across repeated start/end cycles (no monotonic array growth, live count returns to 0).
  for (int r = 0; r < 64; r++) {
    int32_t rp = mb_host_pick_start(2 + 32);
    assert(rp > 0);
    pump_glib();
    assert(mb_host_pick_state(rp) == 1);
    mb_host_pick_end(rp);
    assert(mb_host_pick_state(rp) == -1);
    assert(mb_host_pick_count(rp) == 0);
  }
  assert(mb_linux_pick_live_count_for_test() == 0);

  // 4. Real async non-local GVFS staging (g_thread_new -> pick_stage_done) with hold=true, by_path=true:
  //    immediately unlinked fd under user cache dir (0 visible files on disk -> crash-safe!),
  //    readable via mb_host_picked_read (chunked + EOF + fail-closed), released via mb_host_picked_release.
  {
    const char *payload = "0123456789abcdef-remote-gvfs-payload";
    size_t plen = strlen(payload);
    GInputStream *in = g_memory_input_stream_new_from_data(payload, (gssize)plen, NULL);
    int32_t pid = mb_linux_pick_stage_async_for_test(2 + 16 + 32, in, "remote.bin", "sftp://host/remote.bin", plen);
    g_object_unref(in);
    assert(pid > 0);
    // Calling pk_info while state == 0 must NOT prematurely mark taken
    char *early_i = mstr_to_utf8(mb_host_pick_info(pid, 0));
    assert(strcmp(early_i, "") == 0);
    g_free(early_i);

    wait_pick_settled(pid);
    assert(mb_host_pick_state(pid) == 1);
    assert(mb_host_pick_count(pid) == 1);
    assert(mb_linux_held_live_count_for_test() == 1);
    assert(mb_linux_held_total_bytes_for_test() == (uint64_t)plen);
    // Unlinked immediately on open: zero residual files for this pid in staging dir even while held fd is live!
    const char *hdir = mb_linux_held_dir_for_test();
    assert(hdir != NULL && count_pid_entries(hdir, (unsigned long)getpid()) == 0);

    char *rn = mstr_to_utf8(mb_host_pick_name(pid, 0));
    char *ri = mstr_to_utf8(mb_host_pick_info(pid, 0));
    moonbit_bytes_t rb = mb_host_pick_bytes(pid, 0);
    assert(strcmp(rn, "remote.bin") == 0);
    assert(Moonbit_array_length(rb) == 0);
    int hid = 0;
    unsigned long long rsz = 0;
    char ruri[128] = {0};
    assert(sscanf(ri, "%d\t%llu\t%127s", &hid, &rsz, ruri) == 3);
    assert(hid > 0 && rsz == (unsigned long long)plen && strcmp(ruri, "sftp://host/remote.bin") == 0);
    // Ending pick after pk_info at state == 1 keeps held fd alive until mb_host_picked_release!
    mb_host_pick_end(pid);
    assert(mb_linux_pick_live_count_for_test() == 0);
    assert(mb_linux_held_live_count_for_test() == 1);

    uint8_t *out = NULL;
    size_t out_len = 0;
    assert(mb_host_picked_read(hid, 0, 10, &out, &out_len) == 0 && out_len == 10 && memcmp(out, "0123456789", 10) == 0);
    free(out);
    out = NULL;
    assert(mb_host_picked_read(hid, 10, 1000, &out, &out_len) == 0 && out_len == plen - 10 &&
           memcmp(out, payload + 10, plen - 10) == 0);
    free(out);
    out = NULL;
    // Valid EOF returns 0 with 0 bytes; invalid ranges return -1
    assert(mb_host_picked_read(hid, (int64_t)plen, (int64_t)plen + 16, &out, &out_len) == 0 && out_len == 0 && !out);
    assert(mb_host_picked_read(hid, -1, 4, &out, &out_len) == -1);
    assert(mb_host_picked_read(hid, 5, 4, &out, &out_len) == -1);

    mb_host_picked_release(hid);
    assert(mb_linux_held_live_count_for_test() == 0);
    assert(mb_linux_held_total_bytes_for_test() == 0);
    assert(mb_host_picked_read(hid, 0, 4, &out, &out_len) == -1);
    g_free(rn);
    g_free(ri);
  }

  // 5. Unconsumed async non-local pick + mid-flight cancellation via mb_host_pick_end (GCancellable):
  //    both cases must release held fds and return held_total_bytes to 0.
  {
    GInputStream *in = g_memory_input_stream_new_from_data("ephemeral", 9, NULL);
    int32_t pid = mb_linux_pick_stage_async_for_test(2 + 16 + 32, in, "ephemeral.bin", "smb://srv/ephemeral.bin", 9);
    g_object_unref(in);
    assert(pid > 0);
    wait_pick_settled(pid);
    assert(mb_linux_held_live_count_for_test() == 1);
    mb_host_pick_end(pid);
    assert(mb_linux_pick_live_count_for_test() == 0);
    assert(mb_linux_held_live_count_for_test() == 0);
    assert(mb_linux_held_total_bytes_for_test() == 0);

    // Mid-flight cancel: call mb_host_pick_end immediately before worker thread delivers pick_stage_done
    GInputStream *in2 = g_memory_input_stream_new_from_data("cancelled-in-flight", 19, NULL);
    int32_t pid_c = mb_linux_pick_stage_async_for_test(2 + 16 + 32, in2, "cancel.bin", "sftp://host/cancel.bin", 19);
    g_object_unref(in2);
    assert(pid_c > 0);
    mb_host_pick_end(pid_c);
    for (int i = 0;
         i < 1000 && (mb_linux_pick_live_count_for_test() != 0 || mb_linux_held_live_count_for_test() != 0 ||
                      mb_linux_held_total_bytes_for_test() != 0);
         i++) {
      pump_glib();
      if (mb_linux_pick_live_count_for_test() != 0 || mb_linux_held_live_count_for_test() != 0 ||
          mb_linux_held_total_bytes_for_test() != 0)
        g_usleep(2000);
    }
    pump_glib();
    assert(mb_linux_pick_live_count_for_test() == 0);
    assert(mb_linux_held_live_count_for_test() == 0);
    assert(mb_linux_held_total_bytes_for_test() == 0);
  }

  // 6. Async non-local GVFS stream with hold=false, by_path=true: <= 16 MiB falls back to bytes; > 16 MiB rejected.
  {
    GInputStream *in = g_memory_input_stream_new_from_data("small-remote", 12, NULL);
    int32_t pid = mb_linux_pick_stage_async_for_test(2 + 32, in, "small-remote.txt", "sftp://host/small.txt", 12);
    g_object_unref(in);
    assert(pid > 0);
    wait_pick_settled(pid);
    assert(mb_host_pick_state(pid) == 1 && mb_host_pick_count(pid) == 1);
    char *info = mstr_to_utf8(mb_host_pick_info(pid, 0));
    moonbit_bytes_t b = mb_host_pick_bytes(pid, 0);
    assert(strcmp(info, "0\t12\t") == 0);
    assert(Moonbit_array_length(b) == 12 && memcmp(b, "small-remote", 12) == 0);
    mb_host_pick_end(pid);
    g_free(info);

    GInputStream *big_in = g_memory_input_stream_new_from_data("x", 1, NULL);
    int32_t pid_big = mb_linux_pick_stage_async_for_test(2 + 32, big_in, "huge.bin", "sftp://host/huge.bin", 20ull << 20);
    g_object_unref(big_in);
    assert(pid_big > 0);
    wait_pick_settled(pid_big);
    assert(mb_host_pick_state(pid_big) == -1 && mb_host_pick_count(pid_big) == 0);
    mb_host_pick_end(pid_big);
    assert(mb_linux_pick_live_count_for_test() == 0 && mb_linux_held_live_count_for_test() == 0 &&
           mb_linux_held_total_bytes_for_test() == 0);
  }

  // 7. PickKind::Folder (4): ALWAYS returns O(1) directory metadata/path across all flag combinations
  //    (4, 4+16, 4+32, 4+16+32), never walking nested files into RAM and skipping regular files/unreadable dirs.
  {
    char *nested_p = g_strdup_printf("%s/nested.txt", sub_dir);
    char *locked_dir = g_strdup_printf("%s/locked_dir", dir);
    assert(g_file_set_contents(nested_p, "nested-linux", 12, NULL));
    assert(mkdir(locked_dir, 0700) == 0);
    assert(chmod(locked_dir, 0000) == 0);
    char *sub_trailing = g_strdup_printf("%s/", sub_dir);
    char *fcanned = g_strdup_printf("%s|%s|%s|%s", small_p, sub_trailing, locked_dir, missing_p);
    g_setenv("INVAR_PICK_FILES", fcanned, TRUE);

    int32_t f_kinds[4] = {4, 4 + 16, 4 + 32, 4 + 16 + 32};
    for (int k = 0; k < 4; k++) {
      int32_t fpid = mb_host_pick_start(f_kinds[k]);
      assert(fpid > 0);
      pump_glib();
      assert(mb_host_pick_state(fpid) == 1);
      int expect_dirs = (geteuid() == 0) ? 2 : 1;
      assert(mb_host_pick_count(fpid) == expect_dirs);
      char *fn0 = mstr_to_utf8(mb_host_pick_name(fpid, 0));
      char *fi0 = mstr_to_utf8(mb_host_pick_info(fpid, 0));
      moonbit_bytes_t fb0 = mb_host_pick_bytes(fpid, 0);
      char *want_fi0 = g_strdup_printf("0\t0\t%s", sub_dir);
      assert(strcmp(fn0, "subdir") == 0);
      assert(Moonbit_array_length(fb0) == 0);
      assert(strcmp(fi0, want_fi0) == 0);
      mb_host_pick_end(fpid);
      g_free(fn0);
      g_free(fi0);
      g_free(want_fi0);
    }
    assert(mb_linux_pick_live_count_for_test() == 0);

    chmod(locked_dir, 0700);
    rmdir(locked_dir);
    unlink(nested_p);
    g_free(nested_p);
    g_free(locked_dir);
    g_free(sub_trailing);
    g_free(fcanned);
  }

  g_unsetenv("INVAR_PICK_FILES");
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
