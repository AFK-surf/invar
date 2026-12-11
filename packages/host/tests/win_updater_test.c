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
static int test_wake_calls = 0;

static const WCHAR *app_id(void) { return test_app_id; }
static const WCHAR *app_name(const WCHAR *fallback) { return (fallback && *fallback) ? fallback : L"InvarTest"; }
static const WCHAR *own_env_get(const WCHAR *key) {
  if (wcscmp(key, L"MBUI_BUILD") == 0) return L"70000";
  return NULL;
}
static const WCHAR *app_env(const WCHAR *key) {
  if (wcscmp(key, L"MBUI_UPDATER_BIN") == 0) return test_updater_bin;
  const WCHAR *v = _wgetenv(key);
  return v ? v : own_env_get(key);
}
static int window_run(void) { return test_is_child_window; }
// the app's data folder as win_life.h's data_root finds it without MBUI_DATA_DIR (the test's id changes as it runs)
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
static void mb_app_wake(void) { test_wake_calls++; }
// (what win_update.h posts to the app: win_app.c post_app, posted to the window as it is here)
static int post_app(UINT msg, WPARAM wp, LPARAM lp) { return PostMessageW(hwnd, msg, wp, lp) != 0; }
static size_t json_put(char *b, size_t o, size_t cap, const WCHAR *s, int n) {
  for (int i = 0; i < n && o + 1 < cap; i++) b[o++] = (char)(s[i] < 128 ? s[i] : '?');
  b[o] = 0;
  return o;
}

static volatile LONG said_retrying = 0;
static void write_utf8_file(const WCHAR *path, const char *text);
#define UPDATE_SAID(phase) (strcmp((phase), "retrying") ? (void)0 : (void)InterlockedIncrement(&said_retrying))

#include "win_update.h"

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
  FILE *f = _wfopen(path, L"wb");
  assert(f != NULL);
  size_t n = strlen(text);
  assert(fwrite(text, 1, n, f) == n);
  fclose(f);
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
  for (int i = 2; i + 1 < argc; i++) {
    if (wcscmp(argv[i], L"--state-dir") == 0) state_dir = argv[i + 1];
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
  return 0;
}

int wmain(int argc, wchar_t **argv) {
  if (argc >= 2 && wcscmp(argv[1], L"commit-health") == 0) {
    return run_mock_helper(argc, argv);
  }
  HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);

  _snwprintf(test_app_id, 128, L"dev.invar.win_updater_test_%lu", (unsigned long)GetCurrentProcessId());
  test_app_id[127] = 0;

  // 1. `mb_host_app_version()` prefers embedded `MBUI_BUILD` (70000 > 16-bit PE FILEVERSION limit 65535)
  //    and MUST ignore an inherited process `MBUI_BUILD` env var (visible to both Win32 and UCRT `_wgetenv`).
  assert(_wputenv_s(L"MBUI_BUILD", L"99999") == 0);
  assert(mb_host_app_version() == 70000);
  assert(_wputenv_s(L"MBUI_BUILD", L"") == 0);

  // 2. `update_build_from_filename()` handles BOTH x64 and arm64 Windows release names.
  assert(update_build_from_filename(L"invar-app-0.1.70001-x64-win.exe") == 70001);
  assert(update_build_from_filename(L"invar-app-0.1.70002-arm64-win.exe") == 70002);
  assert(update_build_from_filename(L"invar-app-99-arm64-win.exe") == 99);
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

  write_utf8_file(state_path,
                  "{\"phase\":\"trial\",\"trialBuild\":70000,\"currentBuild\":69999,\"badBuilds\":[69998,70005]}");
  assert(update_is_bad_build(69998) == 1);
  assert(update_is_bad_build(70005) == 1);
  assert(update_is_bad_build(70000) == 0);
  assert(update_is_bad_build(0) == 0);

  // Point `MBUI_UPDATER_BIN` to ourselves so `update_commit_health_once()` spawns this exe with `commit-health`.
  DWORD n = GetModuleFileNameW(NULL, test_updater_bin, MAX_PATH * 2);
  assert(n > 0 && n < MAX_PATH * 2);
  assert(SetEnvironmentVariableW(L"TEST_UPDATER_NONCE", L"win-nonce-42"));

  // Before `mb_host_update_mark_ready()`: MUST NOT spawn helper or latch `update_health_sent`.
  update_commit_health_once();
  assert(InterlockedCompareExchange(&update_health_sent, 0, 0) == 0);
  assert(GetFileAttributesW(helper_log) == INVALID_FILE_ATTRIBUTES);

  // Child window and scripted runs (`MBUI_SCRIPT`) MUST NOT commit health even after `mb_host_update_mark_ready()`.
  hwnd = (HWND)(intptr_t)1;
  int wakes_before = test_wake_calls;
  mb_host_update_mark_ready();
  assert(test_wake_calls == wakes_before + 1);
  hwnd = NULL;
  test_is_child_window = 1;
  update_commit_health_once();
  assert(InterlockedCompareExchange(&update_health_sent, 0, 0) == 0);
  test_is_child_window = 0;
  assert(_wputenv_s(L"MBUI_SCRIPT", L"shot") == 0);
  update_commit_health_once();
  assert(InterlockedCompareExchange(&update_health_sent, 0, 0) == 0);
  assert(_wputenv_s(L"MBUI_SCRIPT", L"") == 0);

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
