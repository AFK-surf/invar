// Standalone C11 unit & OS fault-injection test for `updater_sys`.
// Exercises exclusive locks, atomic durable writes, streaming SHA-256, rotating logs,
// process spawn/wait, and (on macOS) APFS RENAME_SWAP + bundle verification + quarantine strip.
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "updater_sys.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
typedef struct {
  const char *lock_path;
  const char *mutex_prefix;
  int64_t result;
} WinTryLockArg;

static DWORD WINAPI win_try_lock_thread(LPVOID p) {
  WinTryLockArg *a = (WinTryLockArg *)p;
  a->result = up_lock_try(a->lock_path, a->mutex_prefix);
  if (a->result > 0) up_lock_release(a->result);
  return 0;
}

typedef struct {
  wchar_t dir[MAX_PATH];
  HANDLE ready;
  DWORD hold_ms;
} WinHoldDirArg;

static DWORD WINAPI win_hold_dir_thread(LPVOID p) {
  WinHoldDirArg *a = (WinHoldDirArg *)p;
  HANDLE h = CreateFileW(a->dir, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE,
                         NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  SetEvent(a->ready);
  Sleep(a->hold_ms);
  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  return 0;
}

// One file written by several threads at once: how many of the writes failed.
typedef struct {
  const char *path;
  volatile LONG failed;
} WinWritesArg;

static DWORD WINAPI win_writes_thread(LPVOID p) {
  WinWritesArg *a = (WinWritesArg *)p;
  for (int i = 0; i < 25; i++)
    if (up_write_file_atomic(a->path, "same", 4, 10000) != 0) InterlockedIncrement(&a->failed);
  return 0;
}

static int64_t win_try_lock_elsewhere(const char *lock_path, const char *mutex_prefix) {
  WinTryLockArg a = { lock_path, mutex_prefix, -1 };
  HANDLE th = CreateThread(NULL, 0, win_try_lock_thread, &a, 0, NULL);
  if (!th) return -1;
  WaitForSingleObject(th, 5000);
  CloseHandle(th);
  return a.result;
}
#endif

static void check(int cond, const char *msg) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s\n", msg);
    exit(1);
  }
}

#ifdef __APPLE__
static void check_err(int cond, const char *msg, const char *err) {
  if (!cond) {
    fprintf(stderr, "FAIL: %s (err=%s)\n", msg, (err && err[0]) ? err : "<empty>");
    exit(1);
  }
}
#endif

#ifdef __APPLE__
// Opens an app of the program `source` (its page `open-case-mark` altered after it was signed where `broken`, which the
// kernel kills as it starts): it does not run, and `want_end` is how it was seen to end.
static void mac_open_case(const char *root, const char *name, const char *source, int broken, int64_t want_end) {
  char app[1024], cmd[4096], src[1100], plist[1100], text[1024];
  snprintf(app, sizeof app, "%s/%s.app", root, name);
  snprintf(cmd, sizeof cmd, "mkdir -p '%s/Contents/MacOS'", app);
  check(system(cmd) == 0, "open case: bundle made");
  snprintf(src, sizeof src, "%s/%s.c", root, name);
  check(up_write_file_atomic(src, source, (int64_t)strlen(source), 0) == 0, "open case: source written");
  snprintf(plist, sizeof plist, "%s/Contents/Info.plist", app);
  snprintf(text, sizeof text,
           "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<plist version=\"1.0\"><dict>"
           "<key>CFBundleIdentifier</key><string>dev.invar.opencase.%s</string>"
           "<key>CFBundleExecutable</key><string>x</string>"
           "<key>CFBundlePackageType</key><string>APPL</string></dict></plist>\n", name);
  check(up_write_file_atomic(plist, text, (int64_t)strlen(text), 0) == 0, "open case: plist written");
  snprintf(cmd, sizeof cmd,
           "cc '%s' -o '%s/Contents/MacOS/x' && codesign -f -s - '%s' 2>/dev/null%s", src, app, app,
           broken ? " && perl -pi -e 's/open-case-mark/open-case-mork/' \"$BIN\"" : "");
  char bin[1200];
  snprintf(bin, sizeof bin, "%s/Contents/MacOS/x", app);
  setenv("BIN", bin, 1);
  check(system(cmd) == 0, "open case: program built and signed");
  char err[256] = "";
  int64_t end = -2;
  int64_t pid = up_mac_open_app(app, "", 0, "", NULL, 20000, &end, err, sizeof err);
  if (end > 0) end &= ~(int64_t)0x80;  // (set where the machine keeps core dumps)
  if (pid >= 0 || end != want_end) {
    fprintf(stderr, "open case %s: pid=%lld end=%lld (wanted %lld) err=%s\n", name, (long long)pid, (long long)end,
            (long long)want_end, err);
  }
  check(pid < 0 && end == want_end, "open case: how the app ended is told");
  up_mac_ls_unregister(app);
}
#endif

int main(int argc, char **argv) {
#ifdef _WIN32
  if (argc == 3 && strcmp(argv[1], "--win-sleep-event") == 0) {
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, argv[2]);
    if (ev) {
      WaitForSingleObject(ev, 20000);
      CloseHandle(ev);
    }
    return 0;
  }
  char tmp_base[MAX_PATH];
  GetTempPathA(MAX_PATH, tmp_base);
  char root[512];
  snprintf(root, sizeof root, "%supdater-sys-test-%lld", tmp_base, (long long)up_pid());
#else
  (void)argc;
  (void)argv;
  char root[512];
  snprintf(root, sizeof root, "/tmp/updater-sys-test-%lld", (long long)up_pid());
#endif
  check(up_rm_rf(root) == 0, "clean initial root");
  check(up_mkdir_p(root) == 0, "mkdir_p root");
  check(up_is_dir(root) == 1, "root is dir");

  // 1. Atomic write + read + streaming SHA-256
  char fpath[600];
  snprintf(fpath, sizeof fpath, "%s/sub/state.json", root);
  const char *payload = "{\"build\":12646}";
  check(up_write_file_atomic(fpath, payload, (int64_t)strlen(payload), 0) == 0, "write_file_atomic");
  int64_t rlen = 0;
  char *got = up_read_file(fpath, &rlen);
  check(got != NULL && rlen == (int64_t)strlen(payload) && strcmp(got, payload) == 0, "read_file matches");
  up_free(got);
  check(up_path_kind(root) == 2, "path_kind dir");
  check(up_path_kind(fpath) == 1, "path_kind file");
  {
    char missing[640];
    snprintf(missing, sizeof missing, "%s/no-such-entry", root);
    check(up_path_kind(missing) == 0, "path_kind missing");
  }

  // Known SHA-256 of "abc"
  char abc_path[600];
  snprintf(abc_path, sizeof abc_path, "%s/abc.txt", root);
  check(up_write_file_atomic(abc_path, "abc", 3, 0) == 0, "write abc");
  int64_t hlen = 0;
  char *hex = up_file_sha256(abc_path, &hlen);
  check(hex != NULL && hlen == 64 &&
            strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0,
        "streaming sha256 matches FIPS 180-4");
  up_free(hex);

  // 2. Cross-process / same-process exclusive lock contention
  char lpath[600];
  snprintf(lpath, sizeof lpath, "%s/updater.lock", root);
  int64_t lk1 = up_lock_try(lpath, NULL);
  check(lk1 > 0, "first lock acquired");
#ifdef _WIN32
  // Win32 named mutexes are reentrant on the owning thread; test contention from a second thread.
  check(win_try_lock_elsewhere(lpath, NULL) == 0, "second concurrent lock reports busy");
  check(win_try_lock_elsewhere(lpath, "") == 0, "an empty prefix is the default mutex");
  check(win_try_lock_elsewhere(lpath, UP_DEFAULT_MUTEX_PREFIX) == 0, "the default prefix spelled out is the same mutex");
  check(win_try_lock_elsewhere(lpath, "example-updater") > 0, "another prefix is another mutex");
  {
    // The name the desktop host opens (win_update.h `update_helper_lock_held`): unchanged for the default prefix.
    uint64_t h1 = 14695981039346656037ULL, h2 = 1099511628211ULL;
    for (const unsigned char *p = (const unsigned char *)lpath; *p; p++) {
      unsigned char c = (*p >= 'A' && *p <= 'Z') ? (unsigned char)(*p + 32) : *p;
      if (c == '/') c = '\\';
      h1 = (h1 ^ c) * 1099511628211ULL;
      h2 = (h2 ^ (uint64_t)(c + 17)) * 14695981039346656037ULL;
    }
    char mname[128];
    snprintf(mname, sizeof mname, "Local\\invar-updater-%016llx%016llx", (unsigned long long)h1, (unsigned long long)h2);
    HANDLE mh = OpenMutexA(SYNCHRONIZE, FALSE, mname);
    check(mh != NULL, "the default lock is the mutex the desktop host looks for");
    CloseHandle(mh);
  }
#else
  int64_t lk2 = up_lock_try(lpath, NULL);
  check(lk2 == 0, "second concurrent lock reports busy");
#endif
  check(up_lock_release(lk1) == 0, "first lock released");
  int64_t lk3 = up_lock_try(lpath, NULL);
  check(lk3 > 0, "lock re-acquired after release");
  check(up_lock_release(lk3) == 0, "third lock released");
  int64_t lk4 = up_lock_try(lpath, "example-updater");
  check(lk4 > 0, "lock acquired with a prefix of its own");
  check(up_lock_release(lk4) == 0, "fourth lock released");
  {
    char longest[65], too_long[66];
    memset(longest, 'a', 64);
    longest[64] = '\0';
    memset(too_long, 'a', 65);
    too_long[65] = '\0';
    int64_t lk5 = up_lock_try(lpath, longest);
    check(lk5 > 0 && up_lock_release(lk5) == 0, "a 64-byte prefix is taken");
    check(up_lock_try(lpath, too_long) < 0, "a longer prefix is an error, not a name cut short");
    check(up_lock_try(lpath, "a\\b") < 0 && up_lock_try(lpath, "a b") < 0, "a malformed mutex prefix is an error");
  }
  check(strcmp(up_env_prefix_or_default(NULL), "INVAR_UPDATER") == 0, "default env prefix");
  check(strcmp(up_mutex_prefix_or_default(""), "invar-updater") == 0, "default mutex prefix");
  check(!up_env_prefix_or_default("A-B") && !up_env_prefix_or_default("1A") && !up_env_prefix_or_default("A=B"),
        "malformed env prefixes refused");

  // 3. Persistent log append
  char logp[600];
  snprintf(logp, sizeof logp, "%s/logs/updater.log", root);
  check(up_log_append(logp, "test line 1", 11) == 0, "log_append 1");
  check(up_log_append(logp, "test line 2", 11) == 0, "log_append 2");
  check(up_file_size(logp) > 20, "log file non-empty");

  // 4. Random hex + OS version
  int64_t rhex_len = 0;
  char *rhex = up_random_hex(16, &rhex_len);
  check(rhex != NULL && rhex_len == 32, "random_hex 16 bytes -> 32 hex chars");
  up_free(rhex);
  int64_t vlen = 0;
  char *osv = up_os_version(&vlen);
  check(osv != NULL && vlen > 0, "os_version non-empty");
  up_free(osv);

#ifndef _WIN32
  // 5. Spawn + wait + exec-failure reporting + zombie reap + terminate_pid + setenv
  const char av[] = "/bin/sh\0-c\0exit 0\0";
  int32_t ec = -1;
  char err[256] = "";
  check(up_spawn_wait("/bin/sh", av, (int64_t)sizeof(av) - 1, root, 5000, &ec, err, sizeof err) == 0 && ec == 0,
        "spawn_wait exit 0");

  // setenv / getenv round-trip
  check(up_setenv("INVAR_TEST_VAR", "ok-42") == 0, "setenv succeeds");
  int64_t elen = 0;
  char *eval = up_getenv("INVAR_TEST_VAR", &elen);
  check(eval != NULL && elen == 5 && strcmp(eval, "ok-42") == 0, "getenv sees setenv value");
  up_free(eval);

  // Non-existent executable must fail immediately via CLOEXEC exec-error pipe
  const char bad_av[] = "/no/such/updater-bin-xyz\0";
  err[0] = '\0';
  check(up_spawn_detached("/no/such/updater-bin-xyz", bad_av, (int64_t)sizeof(bad_av) - 1, root, err, sizeof err) < 0,
        "spawn_detached reports exec failure immediately");

  // Zombie child must be reaped by up_pid_alive so immediate crash returns dead quickly
  const char fast_av[] = "/bin/sh\0-c\0exit 7\0";
  int64_t fast_pid = up_spawn_detached("/bin/sh", fast_av, (int64_t)sizeof(fast_av) - 1, root, err, sizeof err);
  check(fast_pid > 0, "spawn fast-exiting child");
  int reaped = 0;
  for (int i = 0; i < 40; i++) {
    if (up_pid_alive(fast_pid) == 0) { reaped = 1; break; }
    up_sleep_ms(25);
  }
  check(reaped == 1, "up_pid_alive reaps zombie child and reports dead");

  // Hung child terminated cleanly by up_terminate_pid
  const char hang_av[] = "/bin/sh\0-c\0sleep 30\0";
  int64_t hang_pid = up_spawn_detached("/bin/sh", hang_av, (int64_t)sizeof(hang_av) - 1, root, err, sizeof err);
  check(hang_pid > 0 && up_pid_alive(hang_pid) == 1, "spawn hung child");
  check(up_terminate_pid(hang_pid, 1000) == 1, "up_terminate_pid terminates hung child");
  check(up_pid_alive(hang_pid) == 0, "terminated child is no longer alive");

  // 6. Atomic directory exchange (APFS RENAME_SWAP on macOS; renameat2 RENAME_EXCHANGE on Linux)
  char dirA[600], dirB[600], fileA[650], fileB[650];
  snprintf(dirA, sizeof dirA, "%s/appA", root);
  snprintf(dirB, sizeof dirB, "%s/appB", root);
  snprintf(fileA, sizeof fileA, "%s/marker", dirA);
  snprintf(fileB, sizeof fileB, "%s/marker", dirB);
  check(up_write_file_atomic(fileA, "OLD", 3, 0) == 0, "write OLD marker");
  check(up_write_file_atomic(fileB, "NEW", 3, 0) == 0, "write NEW marker");
  check(up_same_volume(dirA, dirB) == 1, "same_volume true");
  err[0] = '\0';
  int32_t sw = up_atomic_swap(dirA, dirB, err, sizeof err);
  check(sw == 0, "atomic_swap succeeded");
  char *afterA = up_read_file(fileA, &rlen);
  char *afterB = up_read_file(fileB, &rlen);
  check(afterA && strcmp(afterA, "NEW") == 0, "dirA now contains NEW");
  check(afterB && strcmp(afterB, "OLD") == 0, "dirB now contains OLD");
  up_free(afterA);
  up_free(afterB);
#endif

  // 6b. Hardlink-or-copy, rename_retry, and exe_in_use primitives
  char link_src[650], link_dst[650], ren_src[650], ren_dst[650];
  snprintf(link_src, sizeof link_src, "%s/link_src.bin", root);
  snprintf(link_dst, sizeof link_dst, "%s/link_dst.bin", root);
  check(up_write_file_atomic(link_src, "hello-link", 10, 0) == 0, "write link_src");
  check(up_link_or_copy(link_src, link_dst) == 0, "up_link_or_copy succeeds");
  char *lread = up_read_file(link_dst, &rlen);
  check(lread != NULL && rlen == 10 && strcmp(lread, "hello-link") == 0, "linked file matches contents");
  up_free(lread);
#ifndef _WIN32
  {
    struct stat st_s, st_d;
    check(stat(link_src, &st_s) == 0 && stat(link_dst, &st_d) == 0 && st_s.st_ino == st_d.st_ino,
          "up_link_or_copy creates same-inode hardlink on POSIX");
  }
#endif
  snprintf(ren_src, sizeof ren_src, "%s/ren_dir_a", root);
  snprintf(ren_dst, sizeof ren_dst, "%s/ren_dir_b", root);
  check(up_mkdir_p(ren_src) == 0, "mkdir ren_dir_a");
  check(up_rename_retry(ren_src, ren_dst, 500) == 0, "up_rename_retry moves directory");
  check(!up_exists(ren_src) && up_is_dir(ren_dst), "ren_dir_b exists after rename_retry");
  check(up_exe_in_use(link_dst, NULL) == 0, "idle file reports exe_in_use == 0");
#ifndef _WIN32
  check(up_setenv("INVAR_UPDATER_TEST_IN_USE_PATH", link_dst) == 0, "setenv test busy path");
  check(up_exe_in_use(link_dst, NULL) == 1, "test busy path reports exe_in_use == 1");
  check(up_setenv("INVAR_UPDATER_TEST_IN_USE_PATH", "") == 0, "clear test busy path");
  check(up_exe_in_use(link_dst, NULL) == 0, "cleared test busy path reports exe_in_use == 0");
  check(up_setenv("EXAMPLE_TEST_IN_USE_PATH", link_dst) == 0, "setenv test busy path of another prefix");
  check(up_exe_in_use(link_dst, "EXAMPLE") == 1, "another env prefix reads its own variable");
  check(up_exe_in_use(link_dst, NULL) == 0, "the default env prefix does not read it");
  check(up_setenv("EXAMPLE_TEST_IN_USE_PATH", "") == 0, "clear test busy path of another prefix");
#else
  {
    // Verify real NTFS hardlink (same file index, link count == 2)
    HANDLE h1 = CreateFileA(link_src, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, 0, NULL);
    HANDLE h2 = CreateFileA(link_dst, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            NULL, OPEN_EXISTING, 0, NULL);
    check(h1 != INVALID_HANDLE_VALUE && h2 != INVALID_HANDLE_VALUE, "open hardlinked files");
    BY_HANDLE_FILE_INFORMATION i1, i2;
    check(GetFileInformationByHandle(h1, &i1) && GetFileInformationByHandle(h2, &i2), "GetFileInformationByHandle");
    CloseHandle(h1);
    CloseHandle(h2);
    check(i1.dwVolumeSerialNumber == i2.dwVolumeSerialNumber &&
              i1.nFileIndexHigh == i2.nFileIndexHigh &&
              i1.nFileIndexLow == i2.nFileIndexLow &&
              i1.nNumberOfLinks == 2,
          "up_link_or_copy creates real NTFS hardlink (links=2)");

    // Verify up_rename_retry succeeds across a transient 150ms directory handle lock
    char lock_src[650], lock_dst[650];
    snprintf(lock_src, sizeof lock_src, "%s\\lock_dir_a", root);
    snprintf(lock_dst, sizeof lock_dst, "%s\\lock_dir_b", root);
    check(up_mkdir_p(lock_src) == 0, "mkdir lock_dir_a");
    WinHoldDirArg ha;
    ha.hold_ms = 150;
    MultiByteToWideChar(CP_UTF8, 0, lock_src, -1, ha.dir, MAX_PATH);
    ha.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE th = CreateThread(NULL, 0, win_hold_dir_thread, &ha, 0, NULL);
    WaitForSingleObject(ha.ready, 2000);
    check(up_rename_retry(lock_src, lock_dst, 1500) == 0, "up_rename_retry waits out transient dir lock");
    WaitForSingleObject(th, 2000);
    CloseHandle(th);
    CloseHandle(ha.ready);
    check(!up_exists(lock_src) && up_is_dir(lock_dst), "lock_dir_b exists after retry rename");

    // up_write_file_atomic over a file another has open and shares for deleting, as the app reads the journal: replaced
    // at the first try, the reader going on with the old one
    char journal[650], was[8] = "";
    snprintf(journal, sizeof journal, "%s\\journal.json", root);
    check(up_write_file_atomic(journal, "old", 3, 0) == 0, "write journal.json");
    HANDLE reader = CreateFileA(journal, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, 0, NULL);
    check(reader != INVALID_HANDLE_VALUE, "journal.json opened by a reader");
    check(up_write_file_atomic(journal, "newer", 5, 0) == 0, "a file being read is replaced at the first try");
    DWORD was_n = 0;
    check(ReadFile(reader, was, 7, &was_n, NULL) && was_n == 3 && memcmp(was, "old", 3) == 0, "its reader reads the old one");
    CloseHandle(reader);
    char *jread = up_read_file(journal, &rlen);
    check(jread != NULL && rlen == 5 && memcmp(jread, "newer", 5) == 0, "journal.json has the new contents");
    up_free(jread);

    // One file written by four threads at once: each write has a file of its own to begin with
    WinWritesArg wa = {journal, 0};
    HANDLE wth[4];
    for (int i = 0; i < 4; i++) wth[i] = CreateThread(NULL, 0, win_writes_thread, &wa, 0, NULL);
    check(WaitForMultipleObjects(4, wth, TRUE, 60000) == WAIT_OBJECT_0, "the four writers end");
    for (int i = 0; i < 4; i++) CloseHandle(wth[i]);
    check(wa.failed == 0, "no write fails beside another of the same file");

    // up_write_file_atomic over a file held open for 1 s: fails at once by default, waits it out with retry_ms
    char held[650];
    snprintf(held, sizeof held, "%s\\held.json", root);
    check(up_write_file_atomic(held, "old", 3, 0) == 0, "write held.json");
    WinHoldDirArg hf;
    hf.hold_ms = 1000;
    MultiByteToWideChar(CP_UTF8, 0, held, -1, hf.dir, MAX_PATH);
    hf.ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    HANDLE hth = CreateThread(NULL, 0, win_hold_dir_thread, &hf, 0, NULL);
    WaitForSingleObject(hf.ready, 2000);
    check(up_write_file_atomic(held, "new", 3, 0) != 0, "a held target fails the default single try");
    check(up_write_file_atomic(held, "new", 3, INT64_MAX) == 0, "retry_ms, however long, waits out the held target");
    WaitForSingleObject(hth, 5000);
    CloseHandle(hth);
    CloseHandle(hf.ready);
    char *hread = up_read_file(held, &rlen);
    check(hread != NULL && rlen == 3 && memcmp(hread, "new", 3) == 0, "held.json has the new contents");
    up_free(hread);

    // Verify up_exe_in_use: missing=0, idle=0, running=1, readonly+running=1 (Toolhelp32), exited=0
    char missing[650], exe_copy[650], self[MAX_PATH];
    snprintf(missing, sizeof missing, "%s\\does_not_exist.exe", root);
    snprintf(exe_copy, sizeof exe_copy, "%s\\probe_in_use.exe", root);
    check(up_exe_in_use(missing, NULL) == 0, "missing exe reports 0");
    GetModuleFileNameA(NULL, self, MAX_PATH);
    check(CopyFileA(self, exe_copy, FALSE), "copy self as probe_in_use.exe");
    check(up_exe_in_use(exe_copy, NULL) == 0, "idle exe reports 0");
    char evname[128], cmdline[MAX_PATH * 2];
    snprintf(evname, sizeof evname, "Local\\updater-sys-test-ev-%lu", (unsigned long)GetCurrentProcessId());
    HANDLE ev = CreateEventA(NULL, TRUE, FALSE, evname);
    snprintf(cmdline, sizeof cmdline, "\"%s\" --win-sleep-event %s", exe_copy, evname);
    STARTUPINFOA si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    check(CreateProcessA(exe_copy, cmdline, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, root, &si, &pi),
          "spawn running probe_in_use.exe");
    Sleep(100);
    check(up_exe_in_use(exe_copy, NULL) == 1, "running exe reports 1");
    check(SetFileAttributesA(exe_copy, FILE_ATTRIBUTE_READONLY), "mark running exe read-only");
    check(up_exe_in_use(exe_copy, NULL) == 1, "read-only running exe reports 1 via Toolhelp32");
    SetEvent(ev);
    WaitForSingleObject(pi.hProcess, 5000);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    CloseHandle(ev);
    check(up_exe_in_use(exe_copy, NULL) == 0, "exited read-only exe reports 0 via Toolhelp32");
    SetFileAttributesA(exe_copy, FILE_ATTRIBUTE_NORMAL);
    check(up_exe_in_use(exe_copy, NULL) == 0, "exited normal exe reports 0");
  }
#endif

#ifdef __APPLE__
  // 7. macOS bundle verification tests (LSMinimumSystemVersion, missing exec, valid unsigned bundle)
  char appOld[600], appNew[600], plistOld[660], plistNew[660], exeOld[660], exeNew[660];
  snprintf(appOld, sizeof appOld, "%s/Old.app", root);
  snprintf(appNew, sizeof appNew, "%s/New.app", root);
  snprintf(plistOld, sizeof plistOld, "%s/Contents/Info.plist", appOld);
  snprintf(plistNew, sizeof plistNew, "%s/Contents/Info.plist", appNew);
  snprintf(exeOld, sizeof exeOld, "%s/Contents/MacOS/invar-app", appOld);
  snprintf(exeNew, sizeof exeNew, "%s/Contents/MacOS/invar-app", appNew);

  const char *p_old =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<plist version=\"1.0\"><dict>"
      "<key>CFBundleIdentifier</key><string>dev.invar.test</string>"
      "<key>CFBundleVersion</key><string>100</string>"
      "<key>CFBundleExecutable</key><string>invar-app</string>"
      "<key>LSMinimumSystemVersion</key><string>13.0</string>"
      "</dict></plist>\n";
  const char *p_bad_os =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<plist version=\"1.0\"><dict>"
      "<key>CFBundleIdentifier</key><string>dev.invar.test</string>"
      "<key>CFBundleVersion</key><string>101</string>"
      "<key>CFBundleExecutable</key><string>invar-app</string>"
      "<key>LSMinimumSystemVersion</key><string>99.0</string>"
      "</dict></plist>\n";
  const char *p_good =
      "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
      "<plist version=\"1.0\"><dict>"
      "<key>CFBundleIdentifier</key><string>dev.invar.test</string>"
      "<key>CFBundleVersion</key><string>101</string>"
      "<key>CFBundleExecutable</key><string>invar-app</string>"
      "<key>LSMinimumSystemVersion</key><string>13.0</string>"
      "</dict></plist>\n";

  check(up_write_file_atomic(plistOld, p_old, (int64_t)strlen(p_old), 0) == 0, "write old plist");
  check(up_write_file_atomic(exeOld, "#!/bin/sh\nexit 0\n", 17, 0) == 0, "write old exe");
  chmod(exeOld, 0755);

  // Reject LSMinimumSystemVersion > current macOS
  check(up_write_file_atomic(plistNew, p_bad_os, (int64_t)strlen(p_bad_os), 0) == 0, "write bad-os plist");
  check(up_write_file_atomic(exeNew, "#!/bin/sh\nexit 0\n", 17, 0) == 0, "write new exe");
  chmod(exeNew, 0755);
  check(up_mac_verify_bundle(appNew, appOld, 101, 100, 0, err, sizeof err) < 0,
        "LSMinimumSystemVersion 99.0 rejected");

  // Reject missing executable (+x deleted, simulating TemporaryItems partial purge!)
  check(up_write_file_atomic(plistNew, p_good, (int64_t)strlen(p_good), 0) == 0, "write good plist");
  unlink(exeNew);
  check(up_mac_verify_bundle(appNew, appOld, 101, 100, 0, err, sizeof err) < 0,
        "deleted CFBundleExecutable rejected before swap");

  // Restore +x -> passes unsigned verification and mac_bundle_build reads CFBundleVersion
  check(up_write_file_atomic(exeNew, "#!/bin/sh\nexit 0\n", 17, 0) == 0, "restore new exe");
  chmod(exeNew, 0755);
  check(up_mac_bundle_build(appOld) == 100, "mac_bundle_build reads CFBundleVersion 100");
  check(up_mac_bundle_build(appNew) == 101, "mac_bundle_build reads CFBundleVersion 101");
  err[0] = '\0';
  check(up_mac_verify_bundle(appNew, appOld, 101, 100, 0, err, sizeof err) == 0,
        "valid staged bundle passes verification");
  check(up_strip_quarantine(appNew) == 0, "strip_quarantine succeeds");

  // Real Security.framework codesign tests (require_signed=1) — never silently skipped!
  char sign_cmd[1600];
  snprintf(sign_cmd, sizeof sign_cmd, "codesign --force --deep -s - '%s' >/dev/null 2>&1 && codesign --force --deep -s - '%s' >/dev/null 2>&1", appOld, appNew);
  check(system(sign_cmd) == 0, "codesign ad-hoc test fixtures succeeded");
  // 1. Ad-hoc signed New.app passes strict + nested SecStaticCodeCheckValidity against its own signature
  err[0] = '\0';
  check_err(up_mac_verify_bundle(appNew, NULL, 101, 100, 1, err, sizeof err) == 0,
            "ad-hoc signed bundle passes SecStaticCodeCheckValidity (require_signed=1)", err);
  // 2. Different ad-hoc cdhash between Old.app and New.app MUST be rejected by target Designated Requirement check
  err[0] = '\0';
  check_err(up_mac_verify_bundle(appNew, appOld, 101, 100, 1, err, sizeof err) < 0,
            "mismatched target designated requirement rejects different ad-hoc signer", err);
  // 3. Tamper executable after signing -> Security.framework MUST reject!
  check(up_write_file_atomic(exeNew, "#!/bin/sh\n# tampered\nexit 0\n", 28, 0) == 0, "tamper signed exe");
  chmod(exeNew, 0755);
  err[0] = '\0';
  check_err(up_mac_verify_bundle(appNew, NULL, 101, 100, 1, err, sizeof err) < 0,
            "tampered signed bundle rejected by SecStaticCodeCheckValidity", err);

  // What became of an app asked for: LaunchServices says "no error, no process" alike of one that crashed as it started
  // and of one the kernel would not run, the wait status which.
  mac_open_case(root, "Abort", "#include <stdlib.h>\nint main(void){abort();}", 0, 6);
  mac_open_case(root, "Exit", "int main(void){return 3;}", 0, 3 << 8);
  mac_open_case(root, "Unsigned", "int main(void){return 0;}\nconst char mark[] = \"open-case-mark\";", 1, 9);
#endif

  check(up_rm_rf(root) == 0, "cleanup root");
  printf("updater_sys_test: ALL PASS\n");
  return 0;
}
