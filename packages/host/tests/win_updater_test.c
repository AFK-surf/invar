// Native unit test for Windows slot-trial updater host hooks (`win_update.h`).
// Compiled and run on Windows CI (`win-shaders.yml`); also acts as its own mock `*-updater.exe` child
// when invoked with `commit-health` so `CreateProcessW` + env inheritance are tested end-to-end.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <objbase.h>
#include <winver.h>
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mini_json.h"
#include "win_auto_launch.h"

typedef uint16_t *moonbit_string_t;
typedef void (*mb_outside_fn)(int32_t kind, int32_t id, int32_t value);
enum { WM_MB_QUIT = WM_APP + 10 };

static moonbit_string_t moonbit_make_string_raw(int32_t len) {
  return (uint16_t *)calloc((size_t)(len + 1), sizeof(uint16_t));
}
static int32_t Moonbit_array_length(moonbit_string_t s) {
  if (!s) return 0;
  int32_t n = 0;
  while (s[n]) n++;
  return n;
}

static HWND hwnd = NULL;
static WCHAR test_app_id[128] = L"dev.invar.win_updater_test";
static WCHAR test_updater_bin[MAX_PATH * 2] = L"";
static int test_is_child_window = 0;
static volatile LONG test_wake_calls = 0;
static volatile LONG test_quit_posts = 0;
static volatile LONG test_leaving = 0;

static const WCHAR *app_id(void) { return test_app_id; }
static const WCHAR *app_name(const WCHAR *fallback) { return (fallback && *fallback) ? fallback : L"InvarTest"; }
static const WCHAR *own_env_get(const WCHAR *key) {
  if (wcscmp(key, L"INVAR_BUILD") == 0) return L"70000";
  return NULL;
}
static const WCHAR *app_env(const WCHAR *key) {
  if (wcscmp(key, L"INVAR_UPDATER_BIN") == 0) return test_updater_bin;
  const WCHAR *v = _wgetenv(key);
  return v ? v : own_env_get(key);
}
static int window_run(void) { return test_is_child_window; }
// (win_life.h's, for an app opened while its update is put in place)
static int test_window_there = 0, test_many_instances = 0;
static int win_is_embedded_dll(void) { return 0; }
static int single_instance_disabled(void) { return test_many_instances; }
static int life_window_there(void) { return test_window_there; }
static int launcher_exe_path(WCHAR *out, size_t cap) {
  DWORD n = GetModuleFileNameW(NULL, out, (DWORD)cap);
  return n && n < cap;
}
// (how long a start waits for an update: far more than an update here takes even on a busy machine, but in the cases that
// wait it out. Unsigned and yet an int in what is computed of it, as the number win_update.h has.)
static USHORT test_start_wait_ms = 5000;
#define UPDATE_START_WAIT_MS test_start_wait_ms
#define UPDATE_START_GRACE_MS 300
// the app's data folder as win_life.h's data_root finds it without INVAR_DATA_DIR (the test's id changes as it runs)
static const WCHAR *data_root(void) {
  static WCHAR root[MAX_PATH * 2];
  root[0] = 0;
  PWSTR local = NULL;
  if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, 0, NULL, &local)) && local)
    _snwprintf(root, MAX_PATH * 2, L"%ls\\%ls", local, test_app_id);
  root[MAX_PATH * 2 - 1] = 0;
  CoTaskMemFree(local);
  return root;
}
static void mb_app_wake(void) { InterlockedIncrement(&test_wake_calls); }
// (the app quitting, or its quit put off: win_life.h win_leaving)
static int win_leaving(void) { return InterlockedCompareExchange(&test_leaving, 0, 0) != 0; }
// (what win_update.h posts to the app: win_app.c post_app, posted to the window as it is here)
static int post_app(UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_MB_QUIT) InterlockedIncrement(&test_quit_posts);
  return hwnd ? (PostMessageW(hwnd, msg, wp, lp) != 0) : 1;
}
static size_t json_put(char *b, size_t o, size_t cap, const WCHAR *s, int n) {
  for (int i = 0; i < n && o + 1 < cap; i++) b[o++] = (char)(s[i] < 128 ? s[i] : '?');
  b[o] = 0;
  return o;
}

static volatile LONG said_retrying = 0;
static void write_utf8_file(const WCHAR *path, const char *text);
#define UPDATE_SAID(phase) (strcmp((phase), "retrying") ? (void)0 : (void)InterlockedIncrement(&said_retrying))

// An apply's slow parts, each held here for `ms` or till `gate` is set (`at` set as it is come to), and its thread.
typedef struct {
  volatile LONG calls;
  DWORD ms;
  HANDLE at, gate;
} test_hold;
static test_hold hold_hash, hold_start;
static int test_no_thread = 0, test_die_started = 0;
static int test_no_job = 0, test_job_refused = 0;  // (no job made; a start in one refused)
static volatile LONG test_threads = 0;
static HANDLE test_worker = NULL;
static void test_held(test_hold *h) {
  InterlockedIncrement(&h->calls);
  if (h->at) SetEvent(h->at);
  if (h->ms) Sleep(h->ms);
  if (h->gate) WaitForSingleObject(h->gate, 20000);
}
static void file_sha256(const WCHAR *path, char out[65]);
static void test_apply_sha256(const WCHAR *path, char out[65]) {
  test_held(&hold_hash);
  file_sha256(path, out);
}
static BOOL test_create_process(const WCHAR *exe, WCHAR *cmd, SECURITY_ATTRIBUTES *pa, SECURITY_ATTRIBUTES *ta, BOOL inherit,
                                DWORD flags, void *env, const WCHAR *cwd, STARTUPINFOW *si, PROCESS_INFORMATION *pi) {
  test_held(&hold_start);
  if (test_job_refused && (flags & EXTENDED_STARTUPINFO_PRESENT)) {
    SetLastError(ERROR_ACCESS_DENIED);
    return FALSE;
  }
  BOOL ok = CreateProcessW(exe, cmd, pa, ta, inherit, flags, env, cwd, si, pi);
  // (this process gone the moment the other is made, before the apply hears of it)
  if (test_die_started) TerminateProcess(GetCurrentProcess(), ok ? 77 : 78);
  return ok;
}
static HANDLE test_create_job(void) { return test_no_job ? NULL : CreateJobObjectW(NULL, NULL); }
static HANDLE test_apply_thread(LPTHREAD_START_ROUTINE work, void *arg) {
  if (test_no_thread) return NULL;
  InterlockedIncrement(&test_threads);
  HANDLE t = CreateThread(NULL, 0, work, arg, 0, NULL);
  if (t) DuplicateHandle(GetCurrentProcess(), t, GetCurrentProcess(), &test_worker, 0, FALSE, DUPLICATE_SAME_ACCESS);
  return t;
}
#define UPDATE_APPLY_SHA256 test_apply_sha256
#define UPDATE_CREATE_PROCESS test_create_process
#define UPDATE_CREATE_JOB test_create_job
#define UPDATE_APPLY_THREAD test_apply_thread
static int test_no_hold = 0;  // (the package cannot be opened so that nobody else changes it)
static HANDLE test_hold_open(const WCHAR *path) {
  if (test_no_hold) {
    SetLastError(ERROR_ACCESS_DENIED);
    return INVALID_HANDLE_VALUE;
  }
  return CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
}
#define UPDATE_HOLD_OPEN test_hold_open

// The updater of a build being tried, as far as it can get while this process looks for its lock: the PID written down
// and the lock let go by then (test_tried_journal: what it writes, once).
static const WCHAR *test_tried_path = NULL;
static const char *test_tried_journal = NULL;
static HANDLE test_open_mutex(DWORD access, BOOL inherit, const WCHAR *name) {
  const char *text = test_tried_journal;
  test_tried_journal = NULL;
  if (text) write_utf8_file(test_tried_path, text);
  return OpenMutexW(access, inherit, name);
}
#define OpenMutexW test_open_mutex
#include "win_update.h"
#undef OpenMutexW

static void test_apply_join(void) {
  if (!test_worker) return;
  assert(WaitForSingleObject(test_worker, 30000) == WAIT_OBJECT_0);
  CloseHandle(test_worker);
  test_worker = NULL;
}
static void test_apply(void) {
  mb_host_update_apply(NULL);
  test_apply_join();
}
static int phase_is(const char *phase) {
  AcquireSRWLockShared(&update_lock);
  int is = !strcmp(update_phase, phase);
  ReleaseSRWLockShared(&update_lock);
  return is;
}
// (what went wrong begins so: the system's own number of an error may end it)
static int error_is(const WCHAR *error) {
  AcquireSRWLockShared(&update_lock);
  int is = !wcsncmp(update_error, error, wcslen(error));
  ReleaseSRWLockShared(&update_lock);
  return is;
}
static int applying(void) { return InterlockedCompareExchange(&update_applying_now, 0, 0) != 0; }

// A server on 127.0.0.1 answering each request in turn with one of `answers` (status line and headers, then the body),
// each request's head kept: what the updater asks and how (Range, no-cache).
typedef struct {
  SOCKET listen;
  int port, count;
  const char *answers[4];
  char asked[4][2048];
} test_server;

static DWORD WINAPI test_serve(LPVOID arg) {
  test_server *t = (test_server *)arg;
  for (int i = 0; i < t->count; i++) {
    SOCKET c = accept(t->listen, NULL, NULL);
    if (c == INVALID_SOCKET) break;
    int got = 0;
    while (got < (int)sizeof t->asked[i] - 1) {
      int n = recv(c, t->asked[i] + got, (int)sizeof t->asked[i] - 1 - got, 0);
      if (n <= 0) break;
      got += n;
      t->asked[i][got] = 0;
      if (strstr(t->asked[i], "\r\n\r\n")) break;
    }
    send(c, t->answers[i], (int)strlen(t->answers[i]), 0);
    shutdown(c, SD_SEND);
    closesocket(c);
  }
  return 0;
}

static HANDLE test_server_start(test_server *t) {
  t->listen = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(t->listen != INVALID_SOCKET);
  struct sockaddr_in a;
  memset(&a, 0, sizeof a);
  a.sin_family = AF_INET;
  a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  assert(bind(t->listen, (struct sockaddr *)&a, sizeof a) == 0);
  assert(listen(t->listen, 4) == 0);
  int len = sizeof a;
  assert(getsockname(t->listen, (struct sockaddr *)&a, &len) == 0);
  t->port = ntohs(a.sin_port);
  HANDLE th = CreateThread(NULL, 0, test_serve, t, 0, NULL);
  assert(th != NULL);
  return th;
}

// FB-138: a data center kept the first of two installers put under one name and answered it (4 bytes longer) against a
// feed naming the second's size and SHA-256. Bytes that are not the feed's are asked once more whole, past caches, then
// given up as "mismatch": never "retrying" (「网络中断，正在继续下载」), never five downloads of the whole file.
static void test_not_the_feeds_file(const WCHAR *dir) {
  WCHAR file[MAX_PATH * 2], part[MAX_PATH * 2], url[256], why[300];
  assert(update_fmt_path(file, MAX_PATH * 2, L"%ls\\app-0.1.7-x64-win.exe", dir));
  assert(update_fmt_path(part, MAX_PATH * 2, L"%ls.part", file));
  char want[65];
  write_utf8_file(file, "0123456789abcdef");
  file_sha256(file, want);
  DeleteFileW(file);

  // 1. a cache's longer copy (its Content-Length says so), then the origin's own bytes asked past it: taken.
  {
    test_server t = {.count = 2,
                     .answers = {"HTTP/1.1 200 OK\r\nContent-Length: 20\r\nConnection: close\r\n\r\n0123456789abcdefXXXX",
                                 "HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\n0123456789abcdef"}};
    HANDLE th = test_server_start(&t);
    _snwprintf(url, 256, L"http://127.0.0.1:%d/releases/app-0.1.7-x64-win.exe", t.port);
    said_retrying = 0;
    why[0] = 0;
    assert(update_get(url, 16, want, file, why) == 1);
    assert(WaitForSingleObject(th, 10000) == WAIT_OBJECT_0);
    CloseHandle(th);
    closesocket(t.listen);
    assert(said_retrying == 0);
    assert(strstr(t.asked[0], "Range:") == NULL);
    assert(strstr(t.asked[1], "Cache-Control: no-cache") != NULL && strstr(t.asked[1], "Pragma: no-cache") != NULL);
    assert(strstr(t.asked[1], "Range:") == NULL);
    char got[65];
    file_sha256(file, got);
    assert(!_stricmp(got, want));
    DeleteFileW(file);
  }

  // 2. longer every time, its length unsaid (more bytes than the feed's size came): two asks, then "mismatch".
  {
    test_server t = {.count = 2,
                     .answers = {"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n0123456789abcdefXXXX",
                                 "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n0123456789abcdefXXXX"}};
    HANDLE th = test_server_start(&t);
    _snwprintf(url, 256, L"http://127.0.0.1:%d/releases/app-0.1.7-x64-win.exe", t.port);
    said_retrying = 0;
    why[0] = 0;
    assert(update_get(url, 16, want, file, why) == 0);
    assert(WaitForSingleObject(th, 10000) == WAIT_OBJECT_0);
    CloseHandle(th);
    closesocket(t.listen);
    assert(said_retrying == 0);
    assert(!wcscmp(why, L"mismatch"));
    assert(GetFileAttributesW(part) == INVALID_FILE_ATTRIBUTES);
    assert(GetFileAttributesW(file) == INVALID_FILE_ATTRIBUTES);
  }

  // 3. the right size, other bytes, twice (a 206's total the feed's): "mismatch" after one ask past caches.
  {
    test_server t = {.count = 2,
                     .answers = {"HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\nfedcba9876543210",
                                 "HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\nfedcba9876543210"}};
    HANDLE th = test_server_start(&t);
    _snwprintf(url, 256, L"http://127.0.0.1:%d/releases/app-0.1.7-x64-win.exe", t.port);
    said_retrying = 0;
    why[0] = 0;
    assert(update_get(url, 16, want, file, why) == 0);
    assert(WaitForSingleObject(th, 10000) == WAIT_OBJECT_0);
    CloseHandle(th);
    closesocket(t.listen);
    assert(said_retrying == 0);
    assert(!wcscmp(why, L"mismatch"));
  }

  // 4. a resumed download whose 206 says another total: no bytes appended to the part, asked again whole.
  {
    write_utf8_file(part, "01234567");
    test_server t = {.count = 2,
                     .answers = {"HTTP/1.1 206 Partial Content\r\nContent-Range: bytes 8-19/20\r\nContent-Length: 12\r\nConnection: close\r\n\r\n89abcdefXXXX",
                                 "HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\n0123456789abcdef"}};
    HANDLE th = test_server_start(&t);
    _snwprintf(url, 256, L"http://127.0.0.1:%d/releases/app-0.1.7-x64-win.exe", t.port);
    said_retrying = 0;
    why[0] = 0;
    assert(update_get(url, 16, want, file, why) == 1);
    assert(WaitForSingleObject(th, 10000) == WAIT_OBJECT_0);
    CloseHandle(th);
    closesocket(t.listen);
    assert(said_retrying == 0);
    assert(strstr(t.asked[0], "Range: bytes=8-") != NULL);
    assert(strstr(t.asked[1], "Range:") == NULL && strstr(t.asked[1], "Cache-Control: no-cache") != NULL);
    DeleteFileW(file);
  }
}

static void write_utf8_file(const WCHAR *path, const char *text) {
  WCHAR tmp[MAX_PATH * 2];
  assert(update_fmt_path(tmp, MAX_PATH * 2, L"%ls.tmp-%lu-%lu", path, (unsigned long)GetCurrentProcessId(),
                         (unsigned long)GetCurrentThreadId()));
  FILE *f = _wfopen(tmp, L"wb");
  assert(f != NULL);
  size_t n = strlen(text);
  assert(n == 0 || fwrite(text, 1, n, f) == n);
  assert(fclose(f) == 0);
  // Concurrent readers or AV scanners can briefly fail legacy FileRenameInformation even with FILE_SHARE_DELETE.
  ULONGLONG start = GetTickCount64();
  for (;;) {
    if (MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING)) return;
    DWORD err = GetLastError();
    if ((err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION && err != ERROR_LOCK_VIOLATION) ||
        GetTickCount64() - start >= 500) {
      DeleteFileW(tmp);
      fprintf(stderr, "write_utf8_file: MoveFileExW failed (%lu)\n", (unsigned long)err);
      assert(0);
    }
    Sleep(10);
  }
}

static void remove_dir_files(const WCHAR *dir) {
  WCHAR pat[MAX_PATH * 2], path[MAX_PATH * 2];
  if (!update_fmt_path(pat, MAX_PATH * 2, L"%ls\\*", dir)) return;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat, &fd);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
      if (update_fmt_path(path, MAX_PATH * 2, L"%ls\\%ls", dir, fd.cFileName)) {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) remove_dir_files(path);
        else DeleteFileW(path);
      }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir);
}

static int run_mock_helper(int argc, wchar_t **argv) {
  const WCHAR *state_dir = NULL;
  const WCHAR *accept_file = NULL;
  for (int i = 2; i + 1 < argc; i++) {
    if (wcscmp(argv[i], L"--state-dir") == 0) state_dir = argv[i + 1];
    else if (wcscmp(argv[i], L"--accept-file") == 0) accept_file = argv[i + 1];
  }
  if (!state_dir) return 2;
  WCHAR log_path[MAX_PATH * 2];
  if (!update_fmt_path(log_path, MAX_PATH * 2, L"%ls\\helper.log", state_dir)) return 3;
  FILE *f = _wfopen(log_path, L"ab");
  if (!f) return 4;
  const WCHAR *nonce = _wgetenv(L"TEST_UPDATER_NONCE");
  for (int i = 1; i < argc; i++) {
    fprintf(f, "%s%ls", i > 1 ? "|" : "", argv[i]);
  }
  fprintf(f, "|%ls\n", nonce ? nonce : L"");
  fclose(f);
  if (accept_file) {
    const WCHAR *reject = _wgetenv(L"TEST_HELPER_REJECT");
    if (reject && wcscmp(reject, L"1") == 0) return 7;
    if (_wgetenv(L"TEST_HELPER_SLOW")) Sleep(5000);
    FILE *af = _wfopen(accept_file, L"wb");
    if (!af) return 5;
    fprintf(af, "accepted\n");
    fclose(af);
  }
  return 0;
}

// Run from `<root>\current` (the fixed layout), or from any other folder (`root` itself or a legacy `<root>\releases\*`
// slot): the install root it finds, and what it has the updater do there. 0: as it must be.
static int run_installed_in_expect(const WCHAR *root, int want_fixed) {
  WCHAR self[MAX_PATH * 2], self_dir[MAX_PATH * 2], got[MAX_PATH * 2], cmd[MAX_PATH * 10], want[MAX_PATH * 3];
  int fixed = -1;
  GetModuleFileNameW(NULL, self, MAX_PATH * 2);
  lstrcpynW(self_dir, self, MAX_PATH * 2);
  WCHAR *leaf = wcsrchr(self_dir, L'\\');
  if (!leaf) return 20;
  *leaf = 0;
  if (!update_install_root(got, MAX_PATH * 2, &fixed) || _wcsicmp(got, root) || fixed != want_fixed) return 21;
  if (!update_apply_command(cmd, MAX_PATH * 10, L"C:\\h.exe", L"C:\\state", got, fixed, L"App.exe", L"C:\\a.zip", "ab", 70010,
                            L"C:\\ok"))
    return 22;
  if (!update_fmt_path(want, MAX_PATH * 3, L" %ls \"%ls\" --exe-name \"App.exe\" ", want_fixed ? L"--root" : L"--install-dir",
                       root))
    return 23;
  if (!wcsstr(cmd, want) || wcsstr(cmd, want_fixed ? L"--install-dir" : L"--root") || wcsstr(cmd, L"--health-timeout-ms"))
    return 24;
  // The files beside the folder the program is in are found, for a delta: the installer's own lie in the root.
  size_t size = 0;
  unsigned char *b = update_old_file(self_dir, "Uninstall.txt", &size);
  int found = b && size == 4 && !memcmp(b, "root", 4);
  free(b);
  return found ? 0 : 25;
}

static int run_installed_in(const WCHAR *root) {
  WCHAR self[MAX_PATH * 2], current[MAX_PATH * 2];
  GetModuleFileNameW(NULL, self, MAX_PATH * 2);
  if (!update_fmt_path(current, MAX_PATH * 2, L"%ls\\current\\", root)) return 20;
  return run_installed_in_expect(root, !_wcsnicmp(self, current, wcslen(current)));
}

// This program copied to `dir` and run there as run_installed_in_expect: what it ended with.
static int installed_in_expect(const WCHAR *dir, const WCHAR *root, int want_fixed) {
  WCHAR self[MAX_PATH * 2], exe[MAX_PATH * 2], cmd[MAX_PATH * 5];
  GetModuleFileNameW(NULL, self, MAX_PATH * 2);
  SHCreateDirectoryExW(NULL, dir, NULL);
  assert(update_fmt_path(exe, MAX_PATH * 2, L"%ls\\App.exe", dir));
  assert(CopyFileW(self, exe, FALSE));
  if (want_fixed >= 0) {
    assert(update_fmt_path(cmd, MAX_PATH * 5, L"\"%ls\" installed-in \"%ls\" %d", exe, root, want_fixed ? 1 : 0));
  } else {
    assert(update_fmt_path(cmd, MAX_PATH * 5, L"\"%ls\" installed-in \"%ls\"", exe, root));
  }
  STARTUPINFOW si = {0};
  si.cb = sizeof si;
  PROCESS_INFORMATION pi = {0};
  assert(CreateProcessW(exe, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi));
  DWORD code = 99;
  assert(WaitForSingleObject(pi.hProcess, 20000) == WAIT_OBJECT_0);
  assert(GetExitCodeProcess(pi.hProcess, &code));
  CloseHandle(pi.hThread), CloseHandle(pi.hProcess);
  DeleteFileW(exe);
  return (int)code;
}

static int installed_in(const WCHAR *dir, const WCHAR *root) { return installed_in_expect(dir, root, -1); }

static int run_mock_exe_installer(int argc, wchar_t **argv) {
  const WCHAR *log_path = _wgetenv(L"TEST_EXE_INSTALLER_LOG");
  if (log_path && *log_path) {
    FILE *f = _wfopen(log_path, L"ab");
    if (f) {
      for (int i = 1; i < argc; i++) fprintf(f, "%s%ls", i > 1 ? "|" : "", argv[i]);
      // (an installer reads what it installs from its own file)
      HANDLE own = CreateFileW(argv[0], GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
      char mz[2] = "";
      DWORD n = 0;
      if (own != INVALID_HANDLE_VALUE && ReadFile(own, mz, 2, &n, NULL) && n == 2 && mz[0] == 'M' && mz[1] == 'Z')
        fprintf(f, "|read itself");
      if (own != INVALID_HANDLE_VALUE) CloseHandle(own);
      fprintf(f, "\n");
      fclose(f);
    }
  }
  // (as the real one: the app waited for till it is gone, then opened again, this one gone right after)
  if (_wgetenv(L"TEST_REOPEN")) {
    for (int i = 1; i + 1 < argc; i++) {
      if (wcscmp(argv[i], L"--wait-pid") != 0) continue;
      HANDLE app = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)_wtoi(argv[i + 1]));
      if (app) {
        WaitForSingleObject(app, 10000);
        CloseHandle(app);
      }
    }
    WCHAR cmd[MAX_PATH * 3];
    _snwprintf(cmd, MAX_PATH * 3, L"\"%ls\" reopened", argv[0]);
    cmd[MAX_PATH * 3 - 1] = 0;
    STARTUPINFOW si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    PROCESS_INFORMATION pi;
    if (!CreateProcessW(argv[0], cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) return 1;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
  }
  return 0;
}

// The app opened again: says it lives on a while after the app before it and the installer are both gone.
static int run_mock_reopened(void) {
  Sleep(1500);
  const WCHAR *log_path = _wgetenv(L"TEST_EXE_INSTALLER_LOG");
  FILE *f = log_path ? _wfopen(log_path, L"ab") : NULL;
  if (!f) return 1;
  fprintf(f, "reopened, alive\n");
  fclose(f);
  return 0;
}

static void test_auto_launch_repair(void) {
  const WCHAR *quoted = L" \t\"C:\\Old App\\App.exe\" \t--arg \"x y\"";
  const WCHAR *resolved = L"D:\\Install\\App.exe";
  WCHAR exe[MAX_PATH], cmd[MAX_PATH];
  const WCHAR *args;
  assert(mb_win_auto_launch_parse_cmd_w(quoted, exe, _countof(exe), &args));
  assert(!wcscmp(exe, L"C:\\Old App\\App.exe"));
  assert(mb_win_auto_launch_build_cmd_w(resolved, args, cmd, _countof(cmd)));
  assert(!wcscmp(cmd, L"\"D:\\Install\\App.exe\" \t--arg \"x y\""));
  assert(mb_win_auto_launch_build_cmd_w(resolved, L" \t", cmd, _countof(cmd)));
  assert(!wcscmp(cmd, L"\"D:\\Install\\App.exe\""));
  assert(!mb_win_auto_launch_build_cmd_w(resolved, NULL, cmd, 4));
  assert(mb_win_auto_launch_parse_cmd_w(L"C:\\App.exe", exe, _countof(exe), &args));
  assert(!wcscmp(exe, L"C:\\App.exe") && !*args);
  assert(!mb_win_auto_launch_parse_cmd_w(quoted, exe, 4, &args) && !exe[0] && !args);
  const WCHAR *invalid[] = {L"", L"\"\"", L"\"unterminated", L"\"a.exe\"foo", L"C:\\a\"b.exe",
                            L"C:\\Old App\\launcher --flag", L"C:\\Program Files\\My App\\App.ExE --flag",
                            L"C:\\dir.exe.old\\My App.exe", L"C:\\Tools\\runner inputs\\App.exe --quiet",
                            L"C:\\Tools\\runner C:\\Inputs\\App.exe --quiet"};
  for (size_t i = 0; i < _countof(invalid); i++) {
    assert(!mb_win_auto_launch_parse_cmd_w(invalid[i], exe, _countof(exe), &args) && !exe[0] && !args);
  }
  assert(contains_releases_segment_w(L"C:\\App\\Releases/42\\App.exe"));
  assert(!contains_releases_segment_w(L"C:\\App\\releases-old\\App.exe"));
  assert(mb_win_auto_launch_should_heal_w(L"\"D:/Install/releases/42/App.exe\" --quiet", resolved, 0));
  assert(mb_win_auto_launch_should_heal_w(L"d:\\INSTALL\\Releases/42\\app.exe", resolved, 0));
  const WCHAR *archive = L"\"C:\\Archive\\releases\\App.exe\" --keep";
  assert(!mb_win_auto_launch_should_heal_w(archive, resolved, 0));
  assert(mb_win_auto_launch_should_heal_w(archive, resolved, 1));
  const WCHAR *other[] = {L"D:\\Install\\releases\\App.exe", L"D:\\Install\\releases\\42\\sub\\App.exe",
                          L"D:\\Other\\releases\\42\\App.exe", L"D:\\Install\\releases\\..\\App.exe",
                          L"D:\\Install\\releases\\.\\App.exe", L"D:\\Install\\releases\\\\App.exe"};
  for (size_t i = 0; i < _countof(other); i++) {
    assert(!mb_win_auto_launch_should_heal_w(other[i], resolved, 0));
  }
  assert(mb_win_auto_launch_should_heal_w(quoted, resolved, 1));
  assert(!mb_win_auto_launch_should_heal_w(quoted, resolved, 0));
  assert(!mb_win_auto_launch_should_heal_w(L"\"C:\\App.exe\" --dir C:\\releases\\logs", resolved, 0));
  assert(!mb_win_auto_launch_should_heal_w(L"d:/install/app.exe", resolved, 1));
  assert(!mb_win_auto_launch_should_heal_w(L"App.exe", resolved, 1));
  assert(!mb_win_auto_launch_should_heal_w(L".\\App.exe", resolved, 1));
  assert(!mb_win_auto_launch_should_heal_w(L"\\\\server\\share\\App.exe", resolved, 1));
  assert(!mb_win_auto_launch_should_heal_w(L"C:\\releases\\42\\Other.exe", resolved, 1));
  assert(!mb_win_auto_launch_should_heal_w(quoted, L"App.exe", 1));
}

// Compare the raw type and command, including unexpanded environment variables for untouched values.
static int check_run_repair_as(HKEY run, const WCHAR *resolved, DWORD type, const WCHAR *value, const WCHAR *new_args,
                               DWORD new_type) {
  if (RegSetValueExW(run, L"App", 0, type, (const BYTE *)value,
                     (DWORD)((wcslen(value) + 1) * sizeof(WCHAR))) != ERROR_SUCCESS) return 0;
  if (mb_win_auto_launch_heal_key(run, L"App", resolved) != (new_args != NULL)) return 0;
  WCHAR actual[2048], expected[2048];
  DWORD actual_type, size = sizeof actual;
  if (RegQueryValueExW(run, L"App", NULL, &actual_type, (BYTE *)actual, &size) != ERROR_SUCCESS) return 0;
  if (new_args) {
    swprintf(expected, _countof(expected), L"\"%ls\"%ls", resolved, new_args);
    value = expected;
    type = new_type;
  }
  return actual_type == type && size == (wcslen(value) + 1) * sizeof(WCHAR) && !memcmp(value, actual, size);
}

static int check_run_repair(HKEY run, const WCHAR *resolved, DWORD type, const WCHAR *value, const WCHAR *new_args) {
  return check_run_repair_as(run, resolved, type, value, new_args, REG_SZ);
}

static void test_auto_launch_heal_registry(void) {
  WCHAR path[128], temp[MAX_PATH], dir[MAX_PATH * 2], live[MAX_PATH * 2], resolved[MAX_PATH * 2], val[2048];
  DWORD pid = GetCurrentProcessId(), disposition = 0;
  HKEY parent = NULL, run = NULL, approval = NULL;
  BYTE disabled[12] = {3}, actual[12];
  DWORD size = sizeof actual, type = 0;
  int failed = 0;
  size_t made_dirs = 0, made_files = 0;
  const WCHAR *suffixes[] = {L"", L"\\new", L"\\releases", L"\\new\\releases", L"\\new\\releases\\42"};
  WCHAR dirs[_countof(suffixes)][MAX_PATH * 2], slot[MAX_PATH * 2], archive[MAX_PATH * 2];
  const WCHAR *files[] = {live, resolved, slot, archive};
  WCHAR root[4] = {0, L':', L'\\', 0};
  swprintf(path, _countof(path), L"Software\\InvarTest\\AutoLaunch_%lu", (unsigned long)pid);
#define RUN_CHECK(expr) do { if (!(expr)) { failed = __LINE__; goto cleanup; } } while (0)
  DWORD len = GetEnvironmentVariableW(L"TEMP", temp, _countof(temp));
  RUN_CHECK(len && len < _countof(temp) && mb_win_is_drive_abs_path_w(temp));
  root[0] = temp[0];
  RUN_CHECK(GetDriveTypeW(root) == DRIVE_FIXED);
  swprintf(dir, _countof(dir), L"%ls\\InvarLogin_%lu", temp, (unsigned long)pid);
  for (; made_dirs < _countof(dirs); made_dirs++) {
    swprintf(dirs[made_dirs], _countof(dirs[0]), L"%ls%ls", dir, suffixes[made_dirs]);
    RUN_CHECK(CreateDirectoryW(dirs[made_dirs], NULL));
  }
  swprintf(live, _countof(live), L"%ls\\App.exe", dir);
  swprintf(resolved, _countof(resolved), L"%ls\\new\\App.exe", dir);
  swprintf(slot, _countof(slot), L"%ls\\new\\releases\\42\\App.exe", dir);
  swprintf(archive, _countof(archive), L"%ls\\releases\\App.exe", dir);
  for (; made_files < _countof(files); made_files++) {
    HANDLE file = CreateFileW(files[made_files], GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    RUN_CHECK(file != INVALID_HANDLE_VALUE);
    CloseHandle(file);
  }
  RUN_CHECK(RegCreateKeyExW(HKEY_CURRENT_USER, path, 0, NULL, 0, KEY_ALL_ACCESS, NULL, &parent, &disposition) == ERROR_SUCCESS);
  RUN_CHECK(disposition == REG_CREATED_NEW_KEY);
  RUN_CHECK(RegCreateKeyExW(parent, L"Run", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &run, NULL) == ERROR_SUCCESS);
  RUN_CHECK(RegCreateKeyExW(parent, L"StartupApproved", 0, NULL, 0, KEY_ALL_ACCESS, NULL, &approval, NULL) == ERROR_SUCCESS);
  RUN_CHECK(RegSetValueExW(approval, L"App", 0, REG_BINARY, disabled, sizeof disabled) == ERROR_SUCCESS);

  swprintf(val, _countof(val), L"\"%ls\" --dir C:\\releases\\logs", live);
  RUN_CHECK(check_run_repair(run, resolved, REG_SZ, val, NULL));
  swprintf(val, _countof(val), L"\"%ls\" --quiet", slot);
  RUN_CHECK(check_run_repair(run, resolved, REG_SZ, val, L" --quiet"));
  swprintf(val, _countof(val), L"\"%ls\" --keep", archive);
  RUN_CHECK(check_run_repair(run, resolved, REG_SZ, val, NULL));
  RUN_CHECK(check_run_repair(run, resolved, REG_SZ, L"C:\\Tools\\runner inputs\\App.exe --quiet", NULL));
  RUN_CHECK(check_run_repair(run, resolved, REG_SZ, L"C:\\Tools\\runner C:\\Inputs\\App.exe --quiet", NULL));
  swprintf(val, _countof(val), L"\"%ls\\old\\App.exe\" --minimized", dir);
  RUN_CHECK(check_run_repair(run, resolved, REG_SZ, val, L" --minimized"));
  swprintf(val, _countof(val), L"\"%%TEMP%%\\InvarLogin_%lu\\old\\App.exe\" --bg", (unsigned long)pid);
  RUN_CHECK(check_run_repair(run, resolved, REG_EXPAND_SZ, val, L" --bg"));
  swprintf(val, _countof(val), L"\"%%TEMP%%\\InvarLogin_%lu\\old\\App.exe\" --dir %%USERPROFILE%%\\logs",
           (unsigned long)pid);
  RUN_CHECK(check_run_repair_as(run, resolved, REG_EXPAND_SZ, val, L" --dir %USERPROFILE%\\logs", REG_EXPAND_SZ));
  // An unquoted variable that expands to a command ending in the same name is not a moved program.
  RUN_CHECK(SetEnvironmentVariableW(L"INVAR_TEST_UNQUOTED_CMD", L"C:\\Tools\\Viewer.exe samples\\App.exe"));
  RUN_CHECK(check_run_repair(run, resolved, REG_EXPAND_SZ, L"%INVAR_TEST_UNQUOTED_CMD%", NULL));
  swprintf(val, _countof(val), L"\"%%TEMP%%\\InvarLogin_%lu\\App.exe\" --bg", (unsigned long)pid);
  RUN_CHECK(check_run_repair(run, resolved, REG_EXPAND_SZ, val, NULL));
  swprintf(val, _countof(val), L"\"%ls\\Other.exe\"", dir);
  RUN_CHECK(check_run_repair(run, resolved, REG_SZ, val, NULL));
  RUN_CHECK(check_run_repair(run, resolved, REG_SZ, L".\\App.exe", NULL));
  RUN_CHECK(check_run_repair(run, resolved, REG_SZ, L"\\\\server\\share\\App.exe", NULL));
  RUN_CHECK(check_run_repair(run, resolved, REG_SZ, L"C:\\Old App\\launcher --flag", NULL));
  RUN_CHECK(RegQueryValueExW(approval, L"App", NULL, &type, actual, &size) == ERROR_SUCCESS);
  RUN_CHECK(type == REG_BINARY && size == sizeof disabled && !memcmp(disabled, actual, size));
#undef RUN_CHECK
cleanup:
  SetEnvironmentVariableW(L"INVAR_TEST_UNQUOTED_CMD", NULL);
  if (approval) RegCloseKey(approval);
  if (run) RegCloseKey(run);
  if (parent) RegCloseKey(parent);
  if (disposition == REG_CREATED_NEW_KEY && RegDeleteTreeW(HKEY_CURRENT_USER, path) != ERROR_SUCCESS) failed = __LINE__;
  while (made_files) if (!DeleteFileW(files[--made_files])) failed = __LINE__;
  while (made_dirs) if (!RemoveDirectoryW(dirs[--made_dirs])) failed = __LINE__;
  if (failed) fprintf(stderr, "auto_launch registry test failed at line %d\n", failed);
  assert(!failed);
}

// A file made ready to apply, as update_thread leaves one, and what the applies before it left cleared.
static void make_ready(const WCHAR *file, const WCHAR *dir, const char *sha) {
  update_let_go();
  AcquireSRWLockExclusive(&update_lock);
  lstrcpynA(update_phase, "ready", sizeof update_phase);
  update_error[0] = 0;
  lstrcpynW(update_ready, file, MAX_PATH * 2);
  lstrcpynW(update_ready_dir, dir, MAX_PATH);
  lstrcpynA(update_ready_sha256, sha, 65);
  ReleaseSRWLockExclusive(&update_lock);
  InterlockedExchange(&update_working, 0);
  InterlockedExchange(&update_applying_now, 0);
  InterlockedExchange(&test_quit_posts, 0);
  InterlockedExchange(&test_threads, 0);
  InterlockedExchange(&hold_hash.calls, 0);
  InterlockedExchange(&hold_start.calls, 0);
}

// Whether the installer (this program's copy) was run, and with `word` among its arguments, within `ms`.
static int installer_ran(const WCHAR *log, const char *word, DWORD ms) {
  for (ULONGLONG end = GetTickCount64() + ms;; Sleep(20)) {
    char buf[2048] = "";
    FILE *f = _wfopen(log, L"rb");
    if (f) {
      buf[fread(buf, 1, sizeof buf - 1, f)] = 0;
      fclose(f);
      if (strchr(buf, '\n') && strstr(buf, word)) return 1;
    }
    if (GetTickCount64() >= end) return 0;
  }
}

// No program runs from `exe` any more (one that does, held or not, keeps its file from being opened to write).
static int none_runs(const WCHAR *exe, DWORD ms) {
  for (ULONGLONG end = GetTickCount64() + ms;; Sleep(20)) {
    HANDLE f = CreateFileW(exe, GENERIC_WRITE, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (f != INVALID_HANDLE_VALUE) {
      CloseHandle(f);
      return 1;
    }
    if (GetTickCount64() >= end) return 0;
  }
}

static void hold_gate(test_hold *h) {
  h->at = CreateEventW(NULL, TRUE, FALSE, NULL);
  h->gate = CreateEventW(NULL, TRUE, FALSE, NULL);
  assert(h->at && h->gate);
}
static void hold_free(test_hold *h) {
  CloseHandle(h->at);
  CloseHandle(h->gate);
  h->at = h->gate = NULL;
}

// The update applied by an app of its own (wmain's `how`): the code it ended with.
static DWORD applied_by_another(const WCHAR *how, const WCHAR *exe, const char *sha, const WCHAR *dir) {
  WCHAR cmd[MAX_PATH * 6];
  assert(update_fmt_path(cmd, MAX_PATH * 6, L"\"%ls\" %ls \"%ls\" %hs \"%ls\"", test_updater_bin, how, exe, sha, dir));
  STARTUPINFOW si;
  memset(&si, 0, sizeof si);
  si.cb = sizeof si;
  PROCESS_INFORMATION pi;
  assert(CreateProcessW(test_updater_bin, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
  assert(WaitForSingleObject(pi.hProcess, 20000) == WAIT_OBJECT_0);
  DWORD code = 0;
  assert(GetExitCodeProcess(pi.hProcess, &code));
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  return code;
}

// The apply off the app's thread: `exe` this program's copy, `zip` an archive with a newer build's name, in `dir`.
static void test_apply_off_the_app_thread(const WCHAR *exe, const char *exe_sha, const WCHAR *zip, const char *zip_sha,
                                          const WCHAR *dir, const WCHAR *log) {
  WCHAR why[300] = L"", pending[MAX_PATH * 2];
  assert(update_pending_apply_path(pending, MAX_PATH * 2));

  // 1. the file's check and the installer's start 3 s each: the call back at once, `installing` from then on, and the
  //    app's messages taken all the while, WM_MB_QUIT the last of them.
  DeleteFileW(log);
  make_ready(exe, dir, exe_sha);
  hold_hash.ms = hold_start.ms = 3000;
  hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, NULL, NULL);
  assert(hwnd != NULL && SetTimer(hwnd, 1, 10, NULL));
  ULONGLONG began = GetTickCount64();
  mb_host_update_apply(NULL);
  ULONGLONG took = GetTickCount64() - began, last = GetTickCount64(), gap = 0;
  printf("win_updater_test: apply returned after %llu ms\n", took);
  fflush(stdout);
  assert(took < 1000);
  assert(phase_is("installing") && !applying());
  int handled = 0;
  for (MSG m; GetMessageW(&m, NULL, 0, 0) > 0; handled++) {
    ULONGLONG now = GetTickCount64();
    if (now - last > gap) gap = now - last;
    last = now;
    assert(phase_is("installing"));
    if (m.message == WM_MB_QUIT) break;
    assert(now - began < 30000);
    DispatchMessageW(&m);
  }
  ULONGLONG whole = GetTickCount64() - began;
  printf("win_updater_test: %d messages in %llu ms, at most %llu ms apart\n", handled, whole, gap);
  assert(whole >= 5900 && gap < 1000 && handled > 50);
  assert(applying() && test_quit_posts == 1);
  test_apply_join();
  KillTimer(hwnd, 1);
  DestroyWindow(hwnd);
  hwnd = NULL;
  hold_hash.ms = hold_start.ms = 0;
  assert(installer_ran(log, "--force-run", 5000));
  assert(none_runs(exe, 5000));

  // 2. pressed twice, and a fetch of another build meanwhile: one thread, one start, the fetch not begun.
  make_ready(exe, dir, exe_sha);
  hold_gate(&hold_hash);
  mb_host_update_apply(NULL);
  assert(WaitForSingleObject(hold_hash.at, 10000) == WAIT_OBJECT_0);
  mb_host_update_apply(NULL);
  static uint16_t url[] = L"http://127.0.0.1:1/a.exe", name[] = L"invar-app-0.1.70099-x64-win.exe", none[] = L"";
  static uint16_t sha16[65];
  for (int i = 0; i < 64; i++) sha16[i] = '0';
  mb_host_update_fetch(url, sha16, 16, name, 1, none);
  assert(phase_is("installing") && wcscmp(update_file, (const WCHAR *)name) != 0);
  SetEvent(hold_hash.gate);
  test_apply_join();
  assert(test_threads == 1 && hold_hash.calls == 1 && hold_start.calls == 1);
  assert(applying() && test_quit_posts == 1);
  hold_free(&hold_hash);
  assert(none_runs(exe, 5000));

  // 3. closed while the file is checked: staged as at any quit, never told to open the app again.
  DeleteFileW(log);
  make_ready(exe, dir, exe_sha);
  hold_gate(&hold_hash);
  mb_host_update_apply(NULL);
  assert(WaitForSingleObject(hold_hash.at, 10000) == WAIT_OBJECT_0);
  InterlockedExchange(&test_leaving, 1);
  update_on_quit();
  SetEvent(hold_hash.gate);
  test_apply_join();
  assert(hold_start.calls == 0 && !applying() && test_quit_posts == 0 && !phase_is("installing"));
  assert(installer_ran(log, "--updated|/S", 5000) && !installer_ran(log, "--force-run", 0));
  hold_free(&hold_hash);
  InterlockedExchange(&test_leaving, 0);
  assert(none_runs(exe, 5000));
  // (the next start's fetch finds the file whole: nothing asked of the server, which is not there)
  assert(update_get(L"http://127.0.0.1:1/a.exe", file_size(exe), exe_sha, exe, why) == 1);

  // 4. closed while CreateProcessW is at it: the installer made is ended before it runs.
  DeleteFileW(log);
  make_ready(exe, dir, exe_sha);
  hold_gate(&hold_start);
  mb_host_update_apply(NULL);
  assert(WaitForSingleObject(hold_start.at, 10000) == WAIT_OBJECT_0);
  InterlockedExchange(&test_leaving, 1);
  SetEvent(hold_start.gate);
  test_apply_join();
  assert(hold_start.calls == 1 && !applying() && test_quit_posts == 0);
  assert(phase_is("ready") && update_ready[0]);  // (update_on_quit's, or the person's where the quit is called off)
  assert(none_runs(exe, 5000) && !installer_ran(log, "", 0));
  hold_free(&hold_start);
  InterlockedExchange(&test_leaving, 0);

  // 5. the app gone the moment the installer is made: it goes too, and never runs.
  assert(applied_by_another(L"die-started", exe, exe_sha, dir) == 77);
  assert(none_runs(exe, 5000) && !installer_ran(log, "", 0));

  // 6. the machine shut down while the file is checked: nothing started, ready again; called off, applied when asked.
  make_ready(exe, dir, exe_sha);
  hold_gate(&hold_hash);
  mb_host_update_apply(NULL);
  assert(WaitForSingleObject(hold_hash.at, 10000) == WAIT_OBJECT_0);
  update_mark_powering_off();
  SetEvent(hold_hash.gate);
  test_apply_join();
  assert(hold_start.calls == 0 && !applying() && test_quit_posts == 0);
  assert(phase_is("ready") && update_ready[0]);
  InterlockedExchange(&system_powering_off, 0);
  hold_free(&hold_hash);
  test_apply();
  assert(applying() && test_quit_posts == 1);
  assert(installer_ran(log, "--force-run", 5000) && none_runs(exe, 5000));

  // 7. the helper of a `.zip` still at its preflight as the app is closed: ended, the archive left for the next start.
  assert(SetEnvironmentVariableW(L"TEST_HELPER_SLOW", L"1"));
  DeleteFileW(pending);
  make_ready(zip, dir, zip_sha);
  hold_start.at = CreateEventW(NULL, TRUE, FALSE, NULL);
  mb_host_update_apply(NULL);
  assert(WaitForSingleObject(hold_start.at, 10000) == WAIT_OBJECT_0);
  Sleep(300);
  assert(phase_is("installing"));
  InterlockedExchange(&test_leaving, 1);
  update_on_quit();
  test_apply_join();
  assert(!applying() && test_quit_posts == 0);
  assert(GetFileAttributesW(pending) != INVALID_FILE_ATTRIBUTES && GetFileAttributesW(zip) != INVALID_FILE_ATTRIBUTES);
  WCHAR helper[MAX_PATH * 2];
  assert(update_fmt_path(helper, MAX_PATH * 2, L"%ls\\bin\\updater-70000.exe", dir));
  assert(none_runs(helper, 2000));
  InterlockedExchange(&test_leaving, 0);
  CloseHandle(hold_start.at);
  hold_start.at = NULL;
  DeleteFileW(pending);
  assert(SetEnvironmentVariableW(L"TEST_HELPER_SLOW", NULL));

  // 8. what fails says so: no thread; a file changed since it was downloaded; one that is no program.
  make_ready(exe, dir, exe_sha);
  test_no_thread = 1;
  mb_host_update_apply(NULL);
  test_no_thread = 0;
  assert(phase_is("failed") && error_is(L"no thread") && !update_ready[0] && !applying());
  WCHAR bad[MAX_PATH * 2];
  char bad_sha[65];
  assert(update_fmt_path(bad, MAX_PATH * 2, L"%ls\\invar-app-0.1.70013-x64-win.exe", dir));
  write_utf8_file(bad, "not a program");
  file_sha256(bad, bad_sha);
  make_ready(bad, dir, bad_sha);
  test_apply();
  assert(phase_is("failed") && error_is(L"the installer did not start (") && !applying() && test_quit_posts == 0);
  make_ready(bad, dir, exe_sha);
  test_apply();
  assert(phase_is("failed") && error_is(L"installer changed before apply (SHA-256)") && hold_start.calls == 0);
  assert(!applying() && test_quit_posts == 0 && GetFileAttributesW(bad) == INVALID_FILE_ATTRIBUTES);
  assert(InterlockedCompareExchange(&update_working, 0, 0) == 0);

  // 9. handed over and the app gone: the installer goes on, and the app it opens again outlives them both.
  DeleteFileW(log);
  assert(SetEnvironmentVariableW(L"TEST_REOPEN", L"1"));
  assert(applied_by_another(L"hand-over", exe, exe_sha, dir) == 76);
  assert(installer_ran(log, "--force-run", 5000) && installer_ran(log, "reopened, alive", 10000));
  assert(SetEnvironmentVariableW(L"TEST_REOPEN", NULL));
  assert(none_runs(exe, 5000));
  printf("win_updater_test: the app opened again outlived the one before it and the installer\n");

  // 10. no job to be had (none made; or a start in one refused): applied without one, and closed while CreateProcessW is
  //     at it, the installer made is still ended before it runs.
  for (int refused = 0; refused < 2; refused++) {
    test_no_job = !refused;
    test_job_refused = refused;
    DeleteFileW(log);
    make_ready(exe, dir, exe_sha);
    test_apply();
    assert(hold_start.calls == 1 + refused && applying() && test_quit_posts == 1);
    assert(installer_ran(log, "--force-run", 5000) && none_runs(exe, 5000));
    DeleteFileW(log);
    make_ready(exe, dir, exe_sha);
    hold_gate(&hold_start);
    mb_host_update_apply(NULL);
    assert(WaitForSingleObject(hold_start.at, 10000) == WAIT_OBJECT_0);
    InterlockedExchange(&test_leaving, 1);
    SetEvent(hold_start.gate);
    test_apply_join();
    assert(!applying() && test_quit_posts == 0 && phase_is("ready") && update_ready[0]);
    assert(none_runs(exe, 5000) && !installer_ran(log, "", 0));
    hold_free(&hold_start);
    InterlockedExchange(&test_leaving, 0);
    printf("win_updater_test: no job (%s): applied, and ended where the app was closed\n", refused ? "refused" : "none made");
  }
  test_no_job = test_job_refused = 0;
}

// The build of `name` fetched where it is downloaded already (nothing asked of the server, which is not there).
static void fetch_kept(const WCHAR *exe, const char *exe_sha, const WCHAR *dir, const WCHAR *name, WCHAR *file) {
  static uint16_t url[] = L"http://127.0.0.1:1/a.exe", none[] = L"";
  uint16_t name16[MAX_PATH] = {0}, sha16[65] = {0};
  assert(update_fmt_path(file, MAX_PATH * 2, L"%ls\\%ls", dir, name));
  assert(CopyFileW(exe, file, FALSE));
  for (int i = 0; name[i]; i++) name16[i] = (uint16_t)name[i];
  for (int i = 0; i < 64; i++) sha16[i] = (uint16_t)exe_sha[i];
  InterlockedExchange(&update_working, 0);
  InterlockedExchange(&update_applying_now, 0);
  InterlockedExchange(&test_quit_posts, 0);
  InterlockedExchange(&hold_hash.calls, 0);
  update_say("idle", -1, NULL);
  mb_host_update_fetch(url, sha16, (double)file_size(file), name16, 1, none);
  for (int i = 0; i < 1000 && !phase_is("ready"); i++) Sleep(10);
  assert(phase_is("ready") && !wcscmp(update_ready, file));
}

static int can_open(const WCHAR *file, DWORD access) {
  HANDLE f = CreateFileW(file, access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, 0, NULL);
  if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
  return f != INVALID_HANDLE_VALUE;
}

static int gone_within(const WCHAR *file, DWORD ms) {
  for (ULONGLONG end = GetTickCount64() + ms;; Sleep(20)) {
    if (DeleteFileW(file) || GetLastError() == ERROR_FILE_NOT_FOUND) return 1;
    if (GetTickCount64() >= end) return 0;
  }
}

// The package held from its check on the download's thread to its installer's start: `exe` this program's copy.
static void test_held_package(const WCHAR *exe, const char *exe_sha, const WCHAR *zip, const char *zip_sha,
                              const WCHAR *sdir, const WCHAR *log) {
  WCHAR dir[MAX_PATH], file[MAX_PATH * 2], other[MAX_PATH * 2], moved[MAX_PATH * 2], pending[MAX_PATH * 2];
  assert(update_fmt_path(dir, MAX_PATH, L"%ls\\updates", data_root()));
  assert(update_pending_apply_path(pending, MAX_PATH * 2));
  SHCreateDirectoryExW(NULL, dir, NULL);

  // 1. ready: nobody writes it, takes it away or moves it, and it can be read.
  fetch_kept(exe, exe_sha, dir, L"invar-app-0.1.70021-x64-win.exe", file);
  assert(update_held != NULL && hold_hash.calls == 0);
  assert(update_fmt_path(moved, MAX_PATH * 2, L"%ls.moved", file));
  assert(!can_open(file, GENERIC_WRITE) && !can_open(file, DELETE) && can_open(file, GENERIC_READ));
  assert(!DeleteFileW(file) && !MoveFileExW(file, moved, MOVEFILE_REPLACE_EXISTING));
  assert(!CopyFileW(zip, file, FALSE) && !MoveFileExW(zip, file, MOVEFILE_REPLACE_EXISTING));

  // 2. quit, any check held up 3 s: none is made, and the installer is started at once.
  DeleteFileW(log);
  hold_hash.ms = 3000;
  ULONGLONG began = GetTickCount64();
  update_on_quit();
  ULONGLONG took = GetTickCount64() - began;
  printf("win_updater_test: quit with a held package took %llu ms\n", took);
  fflush(stdout);
  assert(took < 1500 && hold_hash.calls == 0);
  hold_hash.ms = 0;
  assert(installer_ran(log, "--updated|/S", 5000) && !installer_ran(log, "--force-run", 0));
  assert(update_held == NULL && gone_within(file, 5000));

  // 3. "restart to update": checked again, and started by the system's own CreateProcessW while it is held, which it
  //    still is after; the installer reads itself all the same.
  fetch_kept(exe, exe_sha, dir, L"invar-app-0.1.70021-x64-win.exe", file);
  DeleteFileW(log);
  test_apply();
  assert(applying() && test_quit_posts == 1 && hold_hash.calls == 1);
  assert(installer_ran(log, "|read itself", 5000) && installer_ran(log, "--force-run", 0));
  assert(update_held != NULL && !can_open(file, GENERIC_WRITE) && !DeleteFileW(file));
  Sleep(1000);  // (its installer, which says that last, gone: a program that runs keeps its file too)

  // 4. another build asked for: let go, and cleared away by its download.
  fetch_kept(exe, exe_sha, dir, L"invar-app-0.1.70022-x64-win.exe", other);
  assert(update_held != NULL && GetFileAttributesW(file) == INVALID_FILE_ATTRIBUTES);

  // 5. refused by the check before the start: let go first, so that it is taken away.
  AcquireSRWLockExclusive(&update_lock);
  update_ready_sha256[0] = update_ready_sha256[0] == '0' ? '1' : '0';
  ReleaseSRWLockExclusive(&update_lock);
  test_apply();
  assert(phase_is("failed") && !applying() && update_held == NULL);
  assert(GetFileAttributesW(other) == INVALID_FILE_ATTRIBUTES);

  // 6. another file in its place by the time it is held: not ready, taken away.
  HANDLE held = NULL;
  write_utf8_file(file, "another file");
  assert(!update_hold(file, exe_sha, &held) && !held && GetFileAttributesW(file) == INVALID_FILE_ATTRIBUTES);

  // 7. it cannot be held: ready, and checked as the app quits.
  test_no_hold = 1;
  fetch_kept(exe, exe_sha, dir, L"invar-app-0.1.70021-x64-win.exe", file);
  test_no_hold = 0;
  assert(update_held == NULL && can_open(file, GENERIC_WRITE));
  DeleteFileW(log);
  update_on_quit();
  assert(hold_hash.calls == 1 && installer_ran(log, "--updated|/S", 5000) && gone_within(file, 5000));

  // 8. a held `.zip`: the next start told of it, nothing read.
  make_ready(zip, sdir, zip_sha);
  assert(update_hold(zip, zip_sha, &held) && held);
  update_held = held;
  DeleteFileW(pending);
  update_on_quit();
  assert(hold_hash.calls == 0 && GetFileAttributesW(pending) != INVALID_FILE_ATTRIBUTES);
  assert(can_open(zip, GENERIC_WRITE) && DeleteFileW(pending));

  // 9. an app that holds it, gone once it is handed over: the installer runs, and the package can be taken away.
  assert(CopyFileW(exe, file, FALSE));
  DeleteFileW(log);
  assert(applied_by_another(L"hold-over", file, exe_sha, dir) == 76);
  assert(installer_ran(log, "|read itself", 5000) && gone_within(file, 5000));
  printf("win_updater_test: held package ok\n");
}

// An updater at work: its lock held by a thread of its own (a mutex is no obstacle to the thread that has it), and after
// `ms` (or once the start is done waiting, before that) the journal written and the lock let go, in that order.
enum { TILL_WAITED = 9000 };  // (longer than any start here waits)
typedef struct {
  WCHAR sdir[MAX_PATH * 2], journal[MAX_PATH * 2];
  const char *then;  // NULL: the journal left as it is
  DWORD ms;
  HANDLE held, over;
} test_updater;
static DWORD WINAPI test_updater_run(void *arg) {
  test_updater *u = (test_updater *)arg;
  WCHAR name[128];
  assert(update_lock_name(u->sdir, name));
  HANDLE m = CreateMutexW(NULL, FALSE, name);
  assert(m && WaitForSingleObject(m, 5000) == WAIT_OBJECT_0);
  SetEvent(u->held);
  WaitForSingleObject(u->over, u->ms);
  if (u->then) write_utf8_file(u->journal, u->then);
  ReleaseMutex(m);
  CloseHandle(m);
  return 0;
}
// update_wait_out with the journal at `now`, the lock held for `ms` (0: free) and then the journal `then`; how long. (On a
// busy machine any of it may take a second more: how long is held to the most a start waits, not to `ms`.)
static int test_wait_out(const WCHAR *sdir, const char *now, DWORD ms, const char *then, ULONGLONG *took) {
  static test_updater u;
  memset(&u, 0, sizeof u);
  assert(update_fmt_path(u.sdir, MAX_PATH * 2, L"%ls", sdir));
  assert(update_fmt_path(u.journal, MAX_PATH * 2, L"%ls\\state.json", sdir));
  u.then = then;
  u.ms = ms;
  write_utf8_file(u.journal, now);
  HANDLE t = NULL;
  if (ms) {
    u.held = CreateEventW(NULL, TRUE, FALSE, NULL);
    u.over = CreateEventW(NULL, TRUE, FALSE, NULL);
    t = CreateThread(NULL, 0, test_updater_run, &u, 0, NULL);
    assert(t && WaitForSingleObject(u.held, 5000) == WAIT_OBJECT_0);
  }
  ULONGLONG began = GetTickCount64();
  int over = update_wait_out(sdir);
  *took = GetTickCount64() - began;
  if (t) {
    SetEvent(u.over);
    assert(WaitForSingleObject(t, 10000) == WAIT_OBJECT_0);
    CloseHandle(t);
    CloseHandle(u.held);
    CloseHandle(u.over);
  }
  return over;
}

// The app opened while its update is put in place: how long it waits, and what it does then. (The updater, the app's one
// run and the start in its stead for real: scripts/ci-win-update-app.ps1.)
static void test_start_wait(const WCHAR *sdir) {
  static const char idle[] = "{\"phase\":\"idle\",\"currentBuild\":69999}";
  static const char done[] = "{\"phase\":\"committed\",\"currentBuild\":70000}";
  static const char swapping[] = "{\"phase\":\"swapping\"}", back[] = "{\"phase\":\"rolling_back\"}";
  static const char tried[] = "{\"phase\":\"trial\",\"trialPid\":0,\"trialNonce\":\"abc\"}";
  char alive[128], gone[128];
  ULONGLONG took = 0;
  WCHAR self[MAX_PATH * 2], cmd[MAX_PATH * 3];
  GetModuleFileNameW(NULL, self, MAX_PATH * 2);
  assert(update_fmt_path(cmd, MAX_PATH * 3, L"\"%ls\" idle-child", self));
  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof si);
  si.cb = sizeof si;
  assert(CreateProcessW(self, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi));
  snprintf(alive, sizeof alive, "{\"phase\":\"trial\",\"trialPid\":%lu,\"trialNonce\":\"abc\"}", (unsigned long)pi.dwProcessId);

  // 1. none under way, or one cut off (nobody has the lock: the start-up check's): no wait.
  assert(test_wait_out(sdir, idle, 0, NULL, &took) == 0 && took < 1000);
  assert(test_wait_out(sdir, swapping, 0, NULL, &took) == 0 && took < 1000);
  assert(test_wait_out(sdir, back, 0, NULL, &took) == 0 && took < 1000);
  assert(test_wait_out(sdir, tried, 0, NULL, &took) == 0 && took < 1000);

  // 2. under way: till it is over, and the app is to be started again.
  assert(test_wait_out(sdir, swapping, 400, done, &took) == 1 && took >= 300 && took < 4500);
  assert(test_wait_out(sdir, back, 400, idle, &took) == 1 && took >= 300 && took < 4500);
  // the updater ended half way: as soon as its lock is free.
  assert(test_wait_out(sdir, swapping, 400, NULL, &took) == 0 && took >= 300 && took < 4500);

  // 3. never longer than the most it may.
  test_start_wait_ms = 1500;
  assert(test_wait_out(sdir, swapping, TILL_WAITED, done, &took) == 0 && took >= 1400 && took < 4500);

  // 4. the new build tried: waited for till its window is there, to hand to; at once where runs stand beside each other.
  assert(test_wait_out(sdir, alive, 0, NULL, &took) == 0 && took >= 1400);
  assert(test_wait_out(sdir, swapping, 400, alive, &took) == 0 && took >= 1400);
  test_start_wait_ms = 5000;
  test_window_there = 1;
  assert(test_wait_out(sdir, alive, 0, NULL, &took) == 0 && took < 1000);
  assert(test_wait_out(sdir, swapping, 400, done, &took) == 0 && took >= 300 && took < 4500);
  test_window_there = 0;
  test_many_instances = 1;
  assert(test_wait_out(sdir, alive, 0, NULL, &took) == 0 && took < 1000);
  test_many_instances = 0;

  // 4b. an empty or half-written journal while the updater still holds its lock is not the end of the update.
  assert(test_wait_out(sdir, "", 400, done, &took) == 1 && took >= 300 && took < 4500);
  assert(test_wait_out(sdir, "{half", 400, done, &took) == 1 && took >= 300 && took < 4500);
  test_start_wait_ms = 1500;
  assert(test_wait_out(sdir, "", 400, alive, &took) == 0 && took >= 1400);
  assert(test_wait_out(sdir, "{half", 400, alive, &took) == 0 && took >= 1400);
  test_start_wait_ms = 5000;

  // 5. the one the updater started is it: it waits for nothing, whoever has the lock.
  assert(SetEnvironmentVariableW(L"INVAR_UPDATER_NONCE", L"abc"));
  assert(test_wait_out(sdir, tried, TILL_WAITED, NULL, &took) == 0 && took < 1000);
  assert(SetEnvironmentVariableW(L"INVAR_UPDATER_NONCE", L"another"));
  assert(test_wait_out(sdir, tried, 400, done, &took) == 1 && took >= 300 && took < 4500);
  assert(SetEnvironmentVariableW(L"INVAR_UPDATER_NONCE", NULL));

  // 6. the new build ended: its updater has a moment to see to it, no more.
  TerminateProcess(pi.hProcess, 1);
  assert(WaitForSingleObject(pi.hProcess, 5000) == WAIT_OBJECT_0);
  snprintf(gone, sizeof gone, "%s", alive);
  assert(test_wait_out(sdir, gone, 0, NULL, &took) == 0 && took >= 250 && took < 4500);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);

  // 7. one already started in another's stead: no wait and no other start, and nothing it starts inherits that.
  assert(test_wait_out(sdir, swapping, 0, NULL, &took) == 0);
  test_updater u;
  memset(&u, 0, sizeof u);
  assert(update_fmt_path(u.sdir, MAX_PATH * 2, L"%ls", sdir));
  u.ms = TILL_WAITED;
  u.held = CreateEventW(NULL, TRUE, FALSE, NULL);
  u.over = CreateEventW(NULL, TRUE, FALSE, NULL);
  HANDLE t = CreateThread(NULL, 0, test_updater_run, &u, 0, NULL);
  assert(t && WaitForSingleObject(u.held, 5000) == WAIT_OBJECT_0);
  assert(SetEnvironmentVariableW(L"INVAR_UPDATE_WAITED", L"1"));
  ULONGLONG began = GetTickCount64();
  assert(update_start_wait() == 0 && GetTickCount64() - began < 1000);
  SetEvent(u.over);
  assert(GetEnvironmentVariableW(L"INVAR_UPDATE_WAITED", NULL, 0) == 0);
  assert(WaitForSingleObject(t, 5000) == WAIT_OBJECT_0);
  CloseHandle(t);
  CloseHandle(u.held);
  CloseHandle(u.over);
  printf("win_updater_test: opened during an update ok\n");
  fflush(stdout);
}

int wmain(int argc, wchar_t **argv) {
  if (argc == 2 && wcscmp(argv[1], L"idle-child") == 0) {
    Sleep(20000);
    return 0;
  }
  if (argc >= 2 && (wcscmp(argv[1], L"commit-health") == 0 || wcscmp(argv[1], L"apply-win") == 0 ||
                    wcscmp(argv[1], L"recover") == 0)) {
    return run_mock_helper(argc, argv);
  }
  if (argc == 4 && wcscmp(argv[1], L"installed-in") == 0)
    return run_installed_in_expect(argv[2], wcscmp(argv[3], L"1") == 0);
  if (argc == 3 && wcscmp(argv[1], L"installed-in") == 0) return run_installed_in(argv[2]);
  if (argc >= 2 && wcscmp(argv[1], L"--updated") == 0) {
    return run_mock_exe_installer(argc, argv);
  }
  if (argc == 2 && wcscmp(argv[1], L"reopened") == 0) return run_mock_reopened();
  // (an app of its own that applies the update: gone as the installer is made, or once it is handed over)
  int hold_over = argc == 5 && wcscmp(argv[1], L"hold-over") == 0;
  if (argc == 5 && (hold_over || wcscmp(argv[1], L"die-started") == 0 || wcscmp(argv[1], L"hand-over") == 0)) {
    char sha[65];
    _snprintf(sha, sizeof sha, "%ls", argv[3]);
    sha[64] = 0;
    test_die_started = wcscmp(argv[1], L"die-started") == 0;
    make_ready(argv[2], argv[4], sha);
    if (hold_over && (!update_hold(argv[2], sha, &update_held) || !update_held || DeleteFileW(argv[2]))) return 2;
    test_apply();
    return applying() && test_quit_posts == 1 ? 76 : 1;
  }
  test_auto_launch_repair();
  test_auto_launch_heal_registry();
  HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);

  _snwprintf(test_app_id, 128, L"dev.invar.win_updater_test_%lu", (unsigned long)GetCurrentProcessId());
  test_app_id[127] = 0;

  // 1. `mb_host_app_version()` prefers embedded `INVAR_BUILD` (70000 > 16-bit PE FILEVERSION limit 65535)
  //    and MUST ignore an inherited process `INVAR_BUILD` env var (visible to both Win32 and UCRT `_wgetenv`).
  assert(_wputenv_s(L"INVAR_BUILD", L"99999") == 0);
  assert(mb_host_app_version() == 70000);
  assert(_wputenv_s(L"INVAR_BUILD", L"") == 0);

  // 2. `update_build_from_filename()` handles BOTH x64 and arm64 Windows `.exe` and `.zip` release names.
  assert(update_build_from_filename(L"invar-app-0.1.70001-x64-win.exe") == 70001);
  assert(update_build_from_filename(L"invar-app-0.1.70002-arm64-win.exe") == 70002);
  assert(update_build_from_filename(L"invar-app-99-arm64-win.exe") == 99);
  assert(update_build_from_filename(L"invar-app-0.1.70003-x64-win.zip") == 70003);
  assert(update_build_from_filename(L"invar-app-70004-arm64-win.zip") == 70004);
  assert(update_build_from_filename(L"invar-app-v1.2.3-build70005.zip") == 70005);
  assert(update_build_from_filename(L"invar-app-7-x64-win.exe") == 0);
  assert(update_build_from_filename(L"invar-app-70001-x64-linux.tar.gz") == 0);
  assert(update_build_from_filename(L"") == 0);
  assert(update_build_from_filename(NULL) == 0);

  // 3. Durable `%LOCALAPPDATA%\<id>\updater\state.json` quarantine + active trial health commit.
  WCHAR sdir[MAX_PATH * 2], state_path[MAX_PATH * 2], helper_log[MAX_PATH * 2];
  assert(update_state_dir(sdir, MAX_PATH * 2));
  SHCreateDirectoryExW(NULL, sdir, NULL);
  assert(update_fmt_path(state_path, MAX_PATH * 2, L"%ls\\state.json", sdir));
  assert(update_fmt_path(helper_log, MAX_PATH * 2, L"%ls\\helper.log", sdir));
  DeleteFileW(helper_log);
  test_start_wait(sdir);

  write_utf8_file(state_path,
                  "{\"phase\":\"trial\",\"trialBuild\":70000,\"currentBuild\":69999,\"badBuilds\":[69998,70005]}");
  assert(update_is_bad_build(69998) == 1);
  assert(update_is_bad_build(70005) == 1);
  assert(update_is_bad_build(70000) == 0);
  assert(update_is_bad_build(0) == 0);

  // Point `INVAR_UPDATER_BIN` to ourselves so `update_commit_health_once()` spawns this exe with `commit-health`.
  DWORD n = GetModuleFileNameW(NULL, test_updater_bin, MAX_PATH * 2);
  assert(n > 0 && n < MAX_PATH * 2);
  assert(SetEnvironmentVariableW(L"TEST_UPDATER_NONCE", L"win-nonce-42"));

  // Before `mb_host_update_mark_ready()`: MUST NOT spawn helper or latch `update_health_sent`.
  update_commit_health_once();
  assert(InterlockedCompareExchange(&update_health_sent, 0, 0) == 0);
  assert(GetFileAttributesW(helper_log) == INVALID_FILE_ATTRIBUTES);

  // Child window and scripted runs (`INVAR_SCRIPT`) MUST NOT commit health even after `mb_host_update_mark_ready()`.
  hwnd = (HWND)(intptr_t)1;
  int wakes_before = test_wake_calls;
  mb_host_update_mark_ready();
  assert(test_wake_calls == wakes_before + 1);
  hwnd = NULL;
  test_is_child_window = 1;
  update_commit_health_once();
  assert(InterlockedCompareExchange(&update_health_sent, 0, 0) == 0);
  test_is_child_window = 0;
  assert(_wputenv_s(L"INVAR_SCRIPT", L"shot") == 0);
  update_commit_health_once();
  assert(InterlockedCompareExchange(&update_health_sent, 0, 0) == 0);
  assert(_wputenv_s(L"INVAR_SCRIPT", L"") == 0);

  // Main window commits health once with exact CLI args + inherited nonce env.
  update_commit_health_once();
  assert(InterlockedCompareExchange(&update_health_sent, 0, 0) == 1);
  char buf[1024] = "";
  for (int i = 0; i < 60; i++) {
    FILE *f = _wfopen(helper_log, L"rb");
    if (f) {
      size_t got = fread(buf, 1, sizeof buf - 1, f);
      buf[got] = 0;
      fclose(f);
      if (strchr(buf, '\n')) break;
    }
    Sleep(50);
  }
  assert(strstr(buf, "commit-health|--state-dir|") != NULL);
  assert(strstr(buf, "|--build|70000|--pid|") != NULL);
  assert(strstr(buf, "|win-nonce-42\n") != NULL);

  // Idempotent on subsequent frames.
  update_commit_health_once();
  Sleep(100);
  {
    FILE *f = _wfopen(helper_log, L"rb");
    assert(f != NULL);
    size_t got = fread(buf, 1, sizeof buf - 1, f);
    buf[got] = 0;
    fclose(f);
    int lines = 0;
    for (size_t i = 0; i < got; i++)
      if (buf[i] == '\n') lines++;
    assert(lines == 1);
  }

  // 4. Bytes that are not the feed's file: never a cut connection (FB-138).
  {
    WSADATA wsa;
    assert(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    test_not_the_feeds_file(sdir);
    WSACleanup();
  }

  // 5. `update_mark_powering_off()` blocks quit-time staging and `mb_host_update_apply()`.
  WCHAR fake_setup[MAX_PATH * 2];
  assert(update_fmt_path(fake_setup, MAX_PATH * 2, L"%ls\\fake-setup.exe", sdir));
  write_utf8_file(fake_setup, "not-a-real-pe");
  AcquireSRWLockExclusive(&update_lock);
  lstrcpynA(update_phase, "ready", sizeof update_phase);
  lstrcpynW(update_ready, fake_setup, MAX_PATH * 2);
  lstrcpynW(update_ready_dir, sdir, MAX_PATH);
  lstrcpynA(update_ready_sha256, "0000000000000000000000000000000000000000000000000000000000000000", 65);
  ReleaseSRWLockExclusive(&update_lock);

  update_mark_powering_off();
  assert(update_powering_off_now() == 1);
  update_on_quit();
  assert(update_ready[0] != 0);  // untouched during shutdown
  mb_host_update_apply(NULL);
  assert(update_ready[0] != 0);  // refused during shutdown

  // Clear powering-off flag and verify SHA-256 mismatch refuses exec & deletes tampered file.
  InterlockedExchange(&system_powering_off, 0);
  update_on_quit();
  assert(update_ready[0] == 0);
  assert(GetFileAttributesW(fake_setup) == INVALID_FILE_ATTRIBUTES);

  // 6. Portable `.zip` via `mb_host_update_apply()`:
  //    (a) tampered SHA-256 is refused, deleted, sets `failed`, and does NOT post WM_MB_QUIT.
  write_utf8_file(state_path, "{\"phase\":\"committed\",\"currentBuild\":70000,\"badBuilds\":[]}");
  WCHAR zip_path[MAX_PATH * 2];
  assert(update_fmt_path(zip_path, MAX_PATH * 2, L"%ls\\invar-app-0.1.70010-x64-win.zip", sdir));
  write_utf8_file(zip_path, "tampered-zip-bytes");
  AcquireSRWLockExclusive(&update_lock);
  lstrcpynA(update_phase, "ready", sizeof update_phase);
  lstrcpynW(update_ready, zip_path, MAX_PATH * 2);
  lstrcpynW(update_ready_dir, sdir, MAX_PATH);
  lstrcpynA(update_ready_sha256, "1111111111111111111111111111111111111111111111111111111111111111", 65);
  ReleaseSRWLockExclusive(&update_lock);
  test_quit_posts = 0;
  InterlockedExchange(&update_applying_now, 0);
  test_apply();
  assert(GetFileAttributesW(zip_path) == INVALID_FILE_ATTRIBUTES);
  assert(strcmp(update_phase, "failed") == 0);
  assert(test_quit_posts == 0);
  assert(InterlockedCompareExchange(&update_applying_now, 0, 0) == 0);

  //    (b) valid `.zip` -> helper copied outside install dir, `apply-win` preflight accepted, sets applying + posts WM_MB_QUIT.
  write_utf8_file(zip_path, "valid-portable-zip-payload");
  char zip_sha[65];
  file_sha256(zip_path, zip_sha);
  assert(strlen(zip_sha) == 64);
  DeleteFileW(helper_log);
  AcquireSRWLockExclusive(&update_lock);
  lstrcpynA(update_phase, "ready", sizeof update_phase);
  lstrcpynW(update_ready, zip_path, MAX_PATH * 2);
  lstrcpynW(update_ready_dir, sdir, MAX_PATH);
  lstrcpynA(update_ready_sha256, zip_sha, 65);
  ReleaseSRWLockExclusive(&update_lock);
  test_quit_posts = 0;
  InterlockedExchange(&update_applying_now, 0);
  test_apply();
  assert(InterlockedCompareExchange(&update_applying_now, 0, 0) == 1);
  assert(test_quit_posts == 1);
  {
    FILE *f = _wfopen(helper_log, L"rb");
    assert(f != NULL);
    size_t got = fread(buf, 1, sizeof buf - 1, f);
    buf[got] = 0;
    fclose(f);
    assert(strstr(buf, "apply-win|--state-dir|") != NULL);
    assert(strstr(buf, "|--build|70010|--prev-build|70000|") != NULL);
    assert(strstr(buf, "|--accept-file|") != NULL);
  }
  WCHAR helper_copy[MAX_PATH * 2];
  assert(update_fmt_path(helper_copy, MAX_PATH * 2, L"%ls\\bin\\updater-70000.exe", sdir));
  assert(GetFileAttributesW(helper_copy) != INVALID_FILE_ATTRIBUTES);

  //    (c) helper preflight rejection keeps app open (`failed` phase, no WM_MB_QUIT).
  assert(SetEnvironmentVariableW(L"TEST_HELPER_REJECT", L"1"));
  AcquireSRWLockExclusive(&update_lock);
  lstrcpynA(update_phase, "ready", sizeof update_phase);
  lstrcpynW(update_ready, zip_path, MAX_PATH * 2);
  lstrcpynW(update_ready_dir, sdir, MAX_PATH);
  lstrcpynA(update_ready_sha256, zip_sha, 65);
  ReleaseSRWLockExclusive(&update_lock);
  test_quit_posts = 0;
  InterlockedExchange(&update_applying_now, 0);
  test_apply();
  assert(SetEnvironmentVariableW(L"TEST_HELPER_REJECT", NULL));
  assert(strcmp(update_phase, "failed") == 0);
  assert(test_quit_posts == 0);
  assert(InterlockedCompareExchange(&update_applying_now, 0, 0) == 0);

  // 7. Portable `.zip` on `update_on_quit()` writes `pending-apply.json` and NEVER calls `CreateProcessW`.
  DeleteFileW(helper_log);
  WCHAR pending_path[MAX_PATH * 2];
  assert(update_pending_apply_path(pending_path, MAX_PATH * 2));
  DeleteFileW(pending_path);
  AcquireSRWLockExclusive(&update_lock);
  lstrcpynA(update_phase, "ready", sizeof update_phase);
  lstrcpynW(update_ready, zip_path, MAX_PATH * 2);
  lstrcpynW(update_ready_dir, sdir, MAX_PATH);
  lstrcpynA(update_ready_sha256, zip_sha, 65);
  ReleaseSRWLockExclusive(&update_lock);
  InterlockedExchange(&update_applying_now, 0);
  update_on_quit();
  assert(GetFileAttributesW(helper_log) == INVALID_FILE_ATTRIBUTES);  // zero process spawns on quit!
  assert(GetFileAttributesW(pending_path) != INVALID_FILE_ATTRIBUTES);
  {
    char *ptxt = update_read_utf8_file(pending_path);
    assert(ptxt != NULL);
    assert(strstr(ptxt, "\"build\":70010") != NULL);
    assert(strstr(ptxt, "\"prevBuild\":70000") != NULL);
    assert(strstr(ptxt, zip_sha) != NULL);
    free(ptxt);
  }

  // 8. `update_startup_check()`:
  //    (a) consumes valid `pending-apply.json` -> spawns `apply-win`, deletes `pending-apply.json`, returns 1.
  InterlockedExchange(&update_applying_now, 0);
  assert(update_startup_check() == 1);
  assert(GetFileAttributesW(pending_path) == INVALID_FILE_ATTRIBUTES);
  assert(GetFileAttributesW(helper_log) != INVALID_FILE_ATTRIBUTES);

  //    (b) normal committed state with no `pending-apply.json` -> returns 0 with ZERO helper spawns.
  DeleteFileW(helper_log);
  InterlockedExchange(&update_applying_now, 0);
  assert(update_startup_check() == 0);
  assert(GetFileAttributesW(helper_log) == INVALID_FILE_ATTRIBUTES);

  //    (c) interrupted `state.json` (`phase: "swapping"`) -> spawns `recover` and returns 1.
  write_utf8_file(state_path, "{\"phase\":\"swapping\",\"trialBuild\":70010,\"currentBuild\":70000}");
  InterlockedExchange(&update_applying_now, 0);
  assert(update_startup_check() == 1);
  {
    FILE *f = _wfopen(helper_log, L"rb");
    assert(f != NULL);
    size_t got = fread(buf, 1, sizeof buf - 1, f);
    buf[got] = 0;
    fclose(f);
    assert(strstr(buf, "recover|--state-dir|") != NULL);
    assert(strstr(buf, "|--reopen|1|") != NULL);
  }

  //    (d) orphaned `trial` with `trialPid == 0` and unlocked mutex -> spawns `recover --force-rollback-trial`.
  DeleteFileW(helper_log);
  write_utf8_file(state_path, "{\"phase\":\"trial\",\"trialBuild\":70000,\"trialPid\":0,\"currentBuild\":69999}");
  InterlockedExchange(&update_applying_now, 0);
  assert(update_startup_check() == 1);
  {
    FILE *f = _wfopen(helper_log, L"rb");
    assert(f != NULL);
    size_t got = fread(buf, 1, sizeof buf - 1, f);
    buf[got] = 0;
    fclose(f);
    assert(strstr(buf, "--force-rollback-trial") != NULL);
  }

  //    (d2) the updater writes the PID down and lets its lock go just as the build it tries looks: that build is the
  //    trial, not one cut off, and nothing is rolled back.
  DeleteFileW(helper_log);
  char tried_by_us[160];
  snprintf(tried_by_us, sizeof tried_by_us, "{\"phase\":\"trial\",\"trialBuild\":70000,\"trialPid\":%lu,\"currentBuild\":69999}",
           (unsigned long)GetCurrentProcessId());
  test_tried_path = state_path;
  test_tried_journal = tried_by_us;
  InterlockedExchange(&update_applying_now, 0);
  assert(update_startup_check() == 0);
  assert(test_tried_journal == NULL);
  assert(GetFileAttributesW(helper_log) == INVALID_FILE_ATTRIBUTES);

  //    (e) `.zip` missing a valid newer build number is strictly rejected (never fabricates `cur + 1`).
  write_utf8_file(state_path, "{\"phase\":\"committed\",\"currentBuild\":70000,\"badBuilds\":[]}");
  WCHAR bad_name_zip[MAX_PATH * 2];
  assert(update_fmt_path(bad_name_zip, MAX_PATH * 2, L"%ls\\invar-app-unknown.zip", sdir));
  write_utf8_file(bad_name_zip, "valid-bytes-bad-name");
  char bad_name_sha[65];
  file_sha256(bad_name_zip, bad_name_sha);
  AcquireSRWLockExclusive(&update_lock);
  lstrcpynA(update_phase, "ready", sizeof update_phase);
  lstrcpynW(update_ready, bad_name_zip, MAX_PATH * 2);
  lstrcpynW(update_ready_dir, sdir, MAX_PATH);
  lstrcpynA(update_ready_sha256, bad_name_sha, 65);
  ReleaseSRWLockExclusive(&update_lock);
  test_quit_posts = 0;
  InterlockedExchange(&update_applying_now, 0);
  test_apply();
  assert(strcmp(update_phase, "failed") == 0);
  assert(test_quit_posts == 0);
  assert(InterlockedCompareExchange(&update_applying_now, 0, 0) == 0);

  //    (f) `pending-apply.json` with `attempts >= 3` is discarded without spawning helper.
  DeleteFileW(helper_log);
  assert(update_write_pending_apply(zip_path, zip_sha, sdir, L"win_updater_test.exe", 70010, 70000, 3));
  assert(update_startup_check() == 0);
  assert(GetFileAttributesW(pending_path) == INVALID_FILE_ATTRIBUTES);
  assert(GetFileAttributesW(helper_log) == INVALID_FILE_ATTRIBUTES);

  //    (g) the fixed layout is updated as one (`--root`), any other folder file by file (`--install-dir`): one called
  //        `current` too, where no installer left its mark. A person's own `staged` and `lkg` beside it are not touched.
  {
    WCHAR layout[MAX_PATH * 2], inside[MAX_PATH * 2], beside[MAX_PATH * 2], mark[MAX_PATH * 2], own[MAX_PATH * 2];
    WCHAR kept[2][MAX_PATH * 2], kept_file[2][MAX_PATH * 2];
    assert(update_fmt_path(layout, MAX_PATH * 2, L"%ls\\layout", sdir));
    assert(update_fmt_path(inside, MAX_PATH * 2, L"%ls\\current", layout));
    assert(update_fmt_path(beside, MAX_PATH * 2, L"%ls\\Uninstall.txt", layout));
    assert(update_fmt_path(own, MAX_PATH * 2, L"%ls\\Uninstall.txt", inside));
    assert(update_fmt_path(mark, MAX_PATH * 2, L"%ls\\.updater-fixed-layout", layout));
    SHCreateDirectoryExW(NULL, inside, NULL);
    for (int i = 0; i < 2; i++) {
      assert(update_fmt_path(kept[i], MAX_PATH * 2, L"%ls\\%ls", layout, i ? L"lkg" : L"staged"));
      assert(update_fmt_path(kept_file[i], MAX_PATH * 2, L"%ls\\mine.txt", kept[i]));
      assert(CreateDirectoryW(kept[i], NULL));
      write_utf8_file(kept_file[i], "mine");
    }
    write_utf8_file(own, "root");
    int code = installed_in(inside, inside);
    if (code) fprintf(stderr, "run from a folder called current, no mark: %d\n", code);
    assert(code == 0);
    assert(CreateDirectoryW(mark, NULL));  // (a folder of that name is no mark)
    code = installed_in(inside, inside);
    if (code) fprintf(stderr, "run from a folder called current, a folder for the mark: %d\n", code);
    assert(code == 0);
    assert(RemoveDirectoryW(mark));
    for (int i = 0; i < 2; i++) {
      assert(GetFileAttributesW(kept_file[i]) != INVALID_FILE_ATTRIBUTES);
      DeleteFileW(kept_file[i]);
      RemoveDirectoryW(kept[i]);
    }
    DeleteFileW(own);
    write_utf8_file(beside, "root");
    write_utf8_file(mark, "");
    code = installed_in(inside, layout);
    if (code) fprintf(stderr, "run from current: %d\n", code);
    assert(code == 0);
    code = installed_in(layout, layout);
    if (code) fprintf(stderr, "run from a folder of no layout: %d\n", code);
    assert(code == 0);
    DeleteFileW(beside);
    DeleteFileW(mark);
    RemoveDirectoryW(inside);
    // Legacy `<root>\releases\current`: without `.updater-fixed-layout` it falls back to `<root>` (`--install-dir`,
    // `fixed == 0`), while the mark in `<root>\releases\` still selects fixed layout (`--root`, `fixed == 1`).
    WCHAR rel_dir[MAX_PATH * 2], rel_cur[MAX_PATH * 2], rel_mark[MAX_PATH * 2], rel_beside[MAX_PATH * 2];
    assert(update_fmt_path(rel_dir, MAX_PATH * 2, L"%ls\\releases", layout));
    assert(update_fmt_path(rel_cur, MAX_PATH * 2, L"%ls\\current", rel_dir));
    assert(update_fmt_path(rel_mark, MAX_PATH * 2, L"%ls\\.updater-fixed-layout", rel_dir));
    assert(update_fmt_path(rel_beside, MAX_PATH * 2, L"%ls\\Uninstall.txt", rel_dir));
    SHCreateDirectoryExW(NULL, rel_cur, NULL);
    write_utf8_file(beside, "root");
    code = installed_in_expect(rel_cur, layout, 0);
    if (code) fprintf(stderr, "run from releases\\current, no mark: %d\n", code);
    assert(code == 0);
    DeleteFileW(beside);
    write_utf8_file(rel_beside, "root");
    write_utf8_file(rel_mark, "");
    code = installed_in_expect(rel_cur, rel_dir, 1);
    if (code) fprintf(stderr, "run from releases\\current, with mark: %d\n", code);
    assert(code == 0);
    DeleteFileW(rel_beside);
    DeleteFileW(rel_mark);
    RemoveDirectoryW(rel_cur);
    RemoveDirectoryW(rel_dir);
    RemoveDirectoryW(layout);
    // Pure-path checks for drive/UNC roots (cannot create `C:\releases\current` or `\\server\releases\current`):
    // never strip down to `C:`, `C:\`, or `\\server`.
    {
      WCHAR got[MAX_PATH * 2];
      int fixed = -1;
      const WCHAR *no_strip[] = {
          L"C:\\releases\\current",
          L"C:/releases/current",
          L"C:\\\\releases\\current",
          L"C:\\RELEASES\\Current",
          L"\\\\server\\releases\\current",
          L"\\\\server\\RELEASES\\Current",
          L"C:\\Apps\\Example\\releases\\\\current",
          L"\\\\.\\C:\\releases\\current",
          L"\\\\.\\UNC\\server\\releases\\current",
          L"//./C:/releases/current",
          L"\\\\.\\Volume{00000000-0000-0000-0000-000000000000}\\releases\\current",
          L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\releases\\current",
          L"\\\\.\\GLOBALROOT\\Device\\HarddiskVolume1\\releases\\current",
          L"\\\\?\\GLOBALROOT\\Device\\HarddiskVolume1\\releases\\current",
      };
      for (size_t i = 0; i < _countof(no_strip); i++) {
        fixed = -1;
        assert(update_install_root_for(no_strip[i], got, _countof(got), &fixed, NULL) == 1);
        assert(wcscmp(got, no_strip[i]) == 0 && fixed == 0);
      }
      fixed = -1;
      assert(update_install_root_for(L"\\\\server\\share\\releases\\current", got, _countof(got), &fixed, NULL) == 1);
      assert(wcscmp(got, L"\\\\server\\share") == 0 && fixed == 0);
      fixed = -1;
      assert(update_install_root_for(L"C:\\Apps\\Example\\RELEASES\\Current", got, _countof(got), &fixed, NULL) == 1);
      assert(wcscmp(got, L"C:\\Apps\\Example") == 0 && fixed == 0);
      fixed = -1;
      assert(update_install_root_for(L"C:\\Apps\\Example/releases/current", got, _countof(got), &fixed, NULL) == 1);
      assert(wcscmp(got, L"C:\\Apps\\Example") == 0 && fixed == 0);
      fixed = -1;
      assert(update_install_root_for(L"C:\\Apps\\\\releases\\current", got, _countof(got), &fixed, NULL) == 1);
      assert(wcscmp(got, L"C:\\Apps") == 0 && fixed == 0);
      assert(update_install_root_for(L"C:\\Apps\\Example\\releases\\current", got, 0, &fixed, NULL) == 0);
      assert(fixed == 0);
      // Extended-length/device `\\?\` and `\\.\` prefixes obey the same drive/share/volume root rules.
      {
        WCHAR actual[MAX_PATH * 2];
        int is_fixed = -1;
        const WCHAR *keep[] = {
            L"\\\\?\\C:\\releases\\current",
            L"\\\\?\\UNC\\server\\releases\\current",
            L"\\\\?\\unc\\server\\releases\\current",
            L"//?/C:/releases/current",
            L"//?/unc/server/releases/current",
            L"\\\\?\\C:\\",
            L"\\\\?\\Volume{}\\Apps\\releases\\current",
            L"\\\\?\\Volume{a\\b}\\Apps\\releases\\current",
        };
        for (size_t k = 0; k < _countof(keep); ++k) {
          is_fixed = -1;
          assert(update_install_root_for(keep[k], actual, _countof(actual), &is_fixed, NULL) == 1);
          assert(is_fixed == 0);
          assert(wcscmp(actual, keep[k]) == 0);
        }
        is_fixed = -1;
        assert(update_install_root_for(L"\\\\?\\C:\\Apps\\releases\\current", actual, _countof(actual), &is_fixed, NULL));
        assert(is_fixed == 0 && wcscmp(actual, L"\\\\?\\C:\\Apps") == 0);
        is_fixed = -1;
        assert(update_install_root_for(L"\\\\.\\C:\\Apps\\releases\\current", actual, _countof(actual), &is_fixed, NULL));
        assert(is_fixed == 0 && wcscmp(actual, L"\\\\.\\C:\\Apps") == 0);
        is_fixed = -1;
        assert(update_install_root_for(L"\\\\?\\UNC\\server\\share\\releases\\current", actual, _countof(actual), &is_fixed, NULL));
        assert(is_fixed == 0 && wcscmp(actual, L"\\\\?\\UNC\\server\\share") == 0);
        is_fixed = -1;
        assert(update_install_root_for(L"\\\\?\\unc\\server\\share\\RELEASES\\Current", actual, _countof(actual), &is_fixed, NULL));
        assert(is_fixed == 0 && wcscmp(actual, L"\\\\?\\unc\\server\\share") == 0);
        is_fixed = -1;
        assert(update_install_root_for(L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\Apps\\releases\\current",
                                       actual, _countof(actual), &is_fixed, NULL));
        assert(is_fixed == 0 &&
               wcscmp(actual, L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\Apps") == 0);
        is_fixed = -1;
        assert(update_install_root_for(L"\\\\.\\Volume{00000000-0000-0000-0000-000000000000}\\Apps\\releases\\current",
                                       actual, _countof(actual), &is_fixed, NULL));
        assert(is_fixed == 0 &&
               wcscmp(actual, L"\\\\.\\Volume{00000000-0000-0000-0000-000000000000}\\Apps") == 0);
        is_fixed = -1;
        assert(update_install_root_for(
            L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\Apps\\Example\\releases\\current", actual,
            _countof(actual), &is_fixed, NULL));
        assert(is_fixed == 0 &&
               wcscmp(actual, L"\\\\?\\Volume{00000000-0000-0000-0000-000000000000}\\Apps\\Example") == 0);
        is_fixed = -1;
        assert(update_install_root_for(
            L"\\\\.\\Volume{00000000-0000-0000-0000-000000000000}\\Apps\\Example\\releases\\current", actual,
            _countof(actual), &is_fixed, NULL));
        assert(is_fixed == 0 &&
               wcscmp(actual, L"\\\\.\\Volume{00000000-0000-0000-0000-000000000000}\\Apps\\Example") == 0);
      }
      // Marked `<root>\releases` of length 499 (so `<root>\releases\.updater-fixed-layout` is 521 chars, exceeding
      // `MAX_PATH * 2` = 520) must still detect the fixed-layout mark and never fall back to stripping `\releases`.
      {
        WCHAR made[32][MAX_PATH * 2];
        size_t made_n = 0;
        WCHAR cur_root[MAX_PATH * 2], long_rel[MAX_PATH * 2], long_cur[MAX_PATH * 2], long_mark[MAX_PATH * 2 + 64];
        assert(update_fmt_path(cur_root, _countof(cur_root), L"\\\\?\\%ls\\lp", sdir));
        assert(CreateDirectoryW(cur_root, NULL));
        lstrcpynW(made[made_n++], cur_root, _countof(made[0]));
        const size_t target_rel_len = 499;
        const size_t rel_suffix_len = wcslen(L"\\releases");
        while (wcslen(cur_root) + rel_suffix_len < target_rel_len) {
          size_t rem = target_rel_len - (wcslen(cur_root) + rel_suffix_len);
          size_t seg_len = rem > 43 ? 40 : (rem > 41 ? 38 : (rem > 1 ? rem - 1 : 0));
          assert(seg_len > 0 && made_n < _countof(made));
          WCHAR seg[64];
          for (size_t i = 0; i < seg_len; i++) seg[i] = L'd';
          seg[seg_len] = 0;
          WCHAR next_dir[MAX_PATH * 2];
          assert(update_fmt_path(next_dir, _countof(next_dir), L"%ls\\%ls", cur_root, seg));
          assert(CreateDirectoryW(next_dir, NULL));
          lstrcpynW(made[made_n++], next_dir, _countof(made[0]));
          lstrcpynW(cur_root, next_dir, _countof(cur_root));
        }
        assert(update_fmt_path(long_rel, _countof(long_rel), L"%ls\\releases", cur_root));
        assert(wcslen(long_rel) == target_rel_len);
        assert(CreateDirectoryW(long_rel, NULL));
        assert(update_fmt_path(long_cur, _countof(long_cur), L"%ls\\current", long_rel));
        assert(wcslen(long_cur) < _countof(long_cur));
        assert(CreateDirectoryW(long_cur, NULL));
        assert(update_fmt_path(long_mark, _countof(long_mark), L"%ls\\" UPDATE_FIXED_MARK, long_rel));
        HANDLE mf = CreateFileW(long_mark, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
        assert(mf != INVALID_HANDLE_VALUE);
        CloseHandle(mf);
        fixed = -1;
        assert(update_install_root_for(long_cur, got, _countof(got), &fixed, update_is_fixed_root) == 1);
        assert(fixed == 1 && wcscmp(got, long_rel) == 0);
        assert(DeleteFileW(long_mark));
        fixed = -1;
        assert(update_install_root_for(long_cur, got, _countof(got), &fixed, update_is_fixed_root) == 1);
        assert(fixed == 0 && wcscmp(got, cur_root) == 0);
        assert(RemoveDirectoryW(long_cur));
        assert(RemoveDirectoryW(long_rel));
        while (made_n > 0) assert(RemoveDirectoryW(made[--made_n]));
      }
    }
  }

  // 9. Existing `.exe` installer path zero regression: `mb_host_update_apply` invokes `.exe` with `--updated /S --force-run --wait-pid`.
  WCHAR self_copy_exe[MAX_PATH * 2], exe_log[MAX_PATH * 2];
  assert(update_fmt_path(self_copy_exe, MAX_PATH * 2, L"%ls\\invar-app-0.1.70012-x64-win.exe", sdir));
  assert(update_fmt_path(exe_log, MAX_PATH * 2, L"%ls\\exe_installer.log", sdir));
  DeleteFileW(exe_log);
  assert(CopyFileW(test_updater_bin, self_copy_exe, FALSE));
  char exe_sha[65];
  file_sha256(self_copy_exe, exe_sha);
  assert(strlen(exe_sha) == 64);
  assert(SetEnvironmentVariableW(L"TEST_EXE_INSTALLER_LOG", exe_log));
  AcquireSRWLockExclusive(&update_lock);
  lstrcpynA(update_phase, "ready", sizeof update_phase);
  lstrcpynW(update_ready, self_copy_exe, MAX_PATH * 2);
  lstrcpynW(update_ready_dir, sdir, MAX_PATH);
  lstrcpynA(update_ready_sha256, exe_sha, 65);
  ReleaseSRWLockExclusive(&update_lock);
  test_quit_posts = 0;
  InterlockedExchange(&update_applying_now, 0);
  test_apply();
  assert(InterlockedCompareExchange(&update_applying_now, 0, 0) == 1);
  assert(test_quit_posts == 1);
  buf[0] = 0;
  for (int i = 0; i < 60; i++) {
    FILE *f = _wfopen(exe_log, L"rb");
    if (f) {
      size_t got = fread(buf, 1, sizeof buf - 1, f);
      buf[got] = 0;
      fclose(f);
      if (strchr(buf, '\n')) break;
    }
    Sleep(50);
  }
  assert(strstr(buf, "--updated|/S|--force-run|--wait-pid|") != NULL);

  // 10. All of it off the app's thread, and what may happen while it runs.
  assert(none_runs(self_copy_exe, 5000));
  test_apply_off_the_app_thread(self_copy_exe, exe_sha, zip_path, zip_sha, sdir, exe_log);

  // 11. The package held from its check to its installer's start.
  test_held_package(self_copy_exe, exe_sha, zip_path, zip_sha, sdir, exe_log);
  assert(SetEnvironmentVariableW(L"TEST_EXE_INSTALLER_LOG", NULL));

  // Clean up `%LOCALAPPDATA%\<test_app_id>`.
  WCHAR *tail = wcsrchr(sdir, L'\\');
  if (tail) {
    *tail = 0;
    remove_dir_files(sdir);
  }

  if (SUCCEEDED(co_hr)) CoUninitialize();
  printf("win_updater_test: ok\n");
  return 0;
}
