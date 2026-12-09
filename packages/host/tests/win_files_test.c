// Native unit test for Windows desktop zero-copy file pick (`hold=true`) and OLE drop `"paths"` +
// lazy reading (`packages/host/native/win_files.h`).
// Compiled & run on Windows CI (`win-shaders.yml`).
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
#include <windows.h>
#include <winioctl.h>
#include <shellapi.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mini_json.h"

typedef uint16_t *moonbit_string_t;
typedef uint8_t *moonbit_bytes_t;
typedef void (*mb_outside_fn)(int32_t kind, int32_t id, int32_t value);
enum { MB_OUTSIDE_PICK = 3 };
#define MB_WINS 16

typedef struct {
  HWND h;
  double scale;
} WinSlot;
static WinSlot win_slots[MB_WINS];
static HWND hwnd = NULL;

static volatile LONG g_picked_events = 0;
static void mb_app_picked(void) { InterlockedIncrement(&g_picked_events); }

static char *g_last_drop_json = NULL;
static void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen) {
  (void)bytes;
  (void)blen;
  if (channel && strcmp(channel, "mbui.drop") == 0 && json) {
    free(g_last_drop_json);
    g_last_drop_json = (char *)malloc(len + 1);
    if (g_last_drop_json) {
      memcpy(g_last_drop_json, json, len);
      g_last_drop_json[len] = '\0';
    }
  }
}

static moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + ((size_t)len + 1) * sizeof(uint16_t));
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  return (moonbit_string_t)(raw + 2);
}

static moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + (size_t)len + 1);
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  uint8_t *p = (uint8_t *)(raw + 2);
  if (len > 0) memset(p, fill, (size_t)len);
  return p;
}

static int32_t mb_str_len(moonbit_string_t s) { return s ? (int32_t)((uint32_t *)s)[-2] : 0; }
static int32_t mb_bytes_len(moonbit_bytes_t b) { return b ? (int32_t)((uint32_t *)b)[-2] : 0; }

#include "win_files.h"

static int g_failed = 0;
#define CHECK(c)                                                                       \
  do {                                                                                 \
    if (!(c)) {                                                                        \
      fprintf(stderr, "win_files_test:%d: FAILED: %s\n", __LINE__, #c);                \
      g_failed = 1;                                                                    \
    }                                                                                  \
  } while (0)

static int g_outside_id = 0;
static int g_outside_val = 0;
static void on_outside(int32_t kind, int32_t id, int32_t val) {
  if (kind == MB_OUTSIDE_PICK) {
    g_outside_id = id;
    g_outside_val = val;
  }
}

static void wait_pick_done(int32_t pid) {
  for (int i = 0; i < 400; i++) {
    pick_tell(on_outside);
    if (mb_host_pick_state(pid) != 0) return;
    Sleep(5);
  }
  pick_tell(on_outside);
}

static void write_file_bytes(const WCHAR *path, const char *data) {
  HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  CHECK(h != INVALID_HANDLE_VALUE);
  if (h != INVALID_HANDLE_VALUE) {
    DWORD written = 0;
    CHECK(WriteFile(h, data, (DWORD)strlen(data), &written, NULL));
    CloseHandle(h);
  }
}

static int make_sparse_file(const WCHAR *path, unsigned long long size_bytes) {
  HANDLE h = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return 0;
  DWORD tmp = 0;
  if (!DeviceIoControl(h, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &tmp, NULL)) {
    CloseHandle(h);
    return 0;
  }
  LARGE_INTEGER li;
  li.QuadPart = (LONGLONG)size_bytes;
  int ok = SetFilePointerEx(h, li, NULL, FILE_BEGIN) && SetEndOfFile(h);
  CloseHandle(h);
  return ok;
}

int main(void) {
  WCHAR tmp_base[MAX_PATH];
  DWORD tn = GetTempPathW(MAX_PATH, tmp_base);
  CHECK(tn > 0 && tn < MAX_PATH);
  WCHAR root[MAX_PATH];
  _snwprintf(root, MAX_PATH, L"%lsinvar_win_files_test_%lu", tmp_base, (unsigned long)GetCurrentProcessId());
  root[MAX_PATH - 1] = 0;
  CHECK(CreateDirectoryW(root, NULL) || GetLastError() == ERROR_ALREADY_EXISTS);

  WCHAR small_p[MAX_PATH], sparse_p[MAX_PATH], sub_dir[MAX_PATH], child_p[MAX_PATH], missing_p[MAX_PATH];
  _snwprintf(small_p, MAX_PATH, L"%ls\\hello.txt", root);
  _snwprintf(sparse_p, MAX_PATH, L"%ls\\sparse_1_5g.bin", root);
  _snwprintf(sub_dir, MAX_PATH, L"%ls\\sub", root);
  _snwprintf(child_p, MAX_PATH, L"%ls\\sub\\child.txt", root);
  _snwprintf(missing_p, MAX_PATH, L"%ls\\missing.bin", root);
  small_p[MAX_PATH - 1] = sparse_p[MAX_PATH - 1] = sub_dir[MAX_PATH - 1] = child_p[MAX_PATH - 1] = missing_p[MAX_PATH - 1] = 0;

  write_file_bytes(small_p, "hello-win-zero-copy");
  CHECK(CreateDirectoryW(sub_dir, NULL) || GetLastError() == ERROR_ALREADY_EXISTS);
  write_file_bytes(child_p, "nested-drop-data");

  const unsigned long long sparse_sz = 1536ULL * 1024ULL * 1024ULL;  // 1.5 GiB sparse
  int has_sparse = make_sparse_file(sparse_p, sparse_sz);

  // 1. Zero-copy desktop pick: hold=true (Files=2 | 16 = 18) MUST NOT read file bytes into memory
  //    and MUST emit "0\t<size>\t<abs_path>" via mb_host_pick_info (even for >1 GiB sparse file!).
  WCHAR canned[MAX_PATH * 5];
  if (has_sparse) {
    _snwprintf(canned, MAX_PATH * 5, L"%ls|%ls|%ls|%ls", small_p, sparse_p, sub_dir, missing_p);
  } else {
    _snwprintf(canned, MAX_PATH * 5, L"%ls|%ls|%ls", small_p, sub_dir, missing_p);
  }
  canned[MAX_PATH * 5 - 1] = 0;
  CHECK(SetEnvironmentVariableW(L"MBUI_PICK_FILES", canned));

  int32_t pid = mb_host_pick_start(2 + 16);
  CHECK(pid > 0);
  wait_pick_done(pid);
  CHECK(mb_host_pick_state(pid) == 1);
  CHECK(mb_host_pick_count(pid) == (has_sparse ? 2 : 1));

  moonbit_string_t n0 = mb_host_pick_name(pid, 0);
  moonbit_string_t i0 = mb_host_pick_info(pid, 0);
  moonbit_bytes_t b0 = mb_host_pick_bytes(pid, 0);
  CHECK(wcscmp((const WCHAR *)n0, L"hello.txt") == 0);
  CHECK(mb_bytes_len(b0) == 0);
  WCHAR want_i0[MAX_PATH + 64];
  _snwprintf(want_i0, MAX_PATH + 64, L"0\t19\t%ls", small_p);
  want_i0[MAX_PATH + 63] = 0;
  CHECK(wcscmp((const WCHAR *)i0, want_i0) == 0);

  if (has_sparse) {
    moonbit_string_t n1 = mb_host_pick_name(pid, 1);
    moonbit_string_t i1 = mb_host_pick_info(pid, 1);
    moonbit_bytes_t b1 = mb_host_pick_bytes(pid, 1);
    CHECK(wcscmp((const WCHAR *)n1, L"sparse_1_5g.bin") == 0);
    CHECK(mb_bytes_len(b1) == 0);
    WCHAR want_i1[MAX_PATH + 64];
    _snwprintf(want_i1, MAX_PATH + 64, L"0\t%llu\t%ls", sparse_sz, sparse_p);
    want_i1[MAX_PATH + 63] = 0;
    CHECK(wcscmp((const WCHAR *)i1, want_i1) == 0);
  }
  mb_host_pick_end(pid);
  CHECK(mb_host_pick_state(pid) == -1);

  // 2. hold=false (Files=2): backward-compatible whole-file read into bytes, empty pk_info, >1 GiB skipped.
  int32_t pid2 = mb_host_pick_start(2);
  CHECK(pid2 > 0);
  wait_pick_done(pid2);
  CHECK(mb_host_pick_state(pid2) == 1);
  CHECK(mb_host_pick_count(pid2) == 1);
  moonbit_string_t i2_0 = mb_host_pick_info(pid2, 0);
  moonbit_bytes_t b2_0 = mb_host_pick_bytes(pid2, 0);
  CHECK(mb_str_len(i2_0) == 0);
  CHECK(mb_bytes_len(b2_0) == 19 && memcmp(b2_0, "hello-win-zero-copy", 19) == 0);
  mb_host_pick_end(pid2);
  SetEnvironmentVariableW(L"MBUI_PICK_FILES", NULL);

  // 3. WinDropTarget JSON `"paths"` metadata builder + lazy drop_pick + forget_dropped (ZERO disk reads).
  WCHAR *drop_list[2] = {small_p, sub_dir};
  LONG before_events = InterlockedCompareExchange(&g_picked_events, 0, 0);
  for (int iter = 0; iter < 40; iter++) {  // > PICK_MOST (32) proves forget_dropped reclaims slots immediately!
    int32_t dpid = drop_pick(drop_list, 2);
    CHECK(dpid > 0);
    if (iter == 0) {
      char *json = win_drop_build_json(12.5, 34.0, dpid, 0, drop_list, 2);
      CHECK(json != NULL);
      if (json) {
        const char *p = json;
        jv root_j;
        CHECK(jparse(&p, &root_j, 0) && root_j.kind == 'o');
        const jv *paths_j = jget(&root_j, "paths");
        CHECK(paths_j && paths_j->kind == 'a' && paths_j->n == 2);
        if (paths_j && paths_j->kind == 'a' && paths_j->n == 2) {
          const jv *e0 = &paths_j->at[0];
          const jv *e1 = &paths_j->at[1];
          const jv *d0 = jget(e0, "dir"), *s0 = jget(e0, "size"), *p0 = jget(e0, "path");
          const jv *d1 = jget(e1, "dir"), *s1 = jget(e1, "size");
          CHECK(d0 && d0->kind == 'f' && s0 && s0->kind == 'n' && strcmp(s0->s, "19") == 0);
          CHECK(p0 && p0->kind == 's' && strstr(p0->s, "hello.txt") != NULL);
          CHECK(d1 && d1->kind == 't' && s1 && s1->kind == 'n' && strcmp(s1->s, "0") == 0);
        }
        jv_free(&root_j);
        free(json);
      }
    }
    mb_host_pick_end(dpid);
    CHECK(mb_host_pick_state(dpid) == -1);
  }
  // Never spawned a single worker thread or fired mb_app_picked!
  CHECK(InterlockedCompareExchange(&g_picked_events, 0, 0) == before_events);

  // 4. Lazy drop consumed via dropped_pick (mb_host_pick_state triggers background read):
  int32_t lpid = drop_pick(drop_list, 2);
  CHECK(lpid > 0);
  CHECK(mb_host_pick_state(lpid) == 0);  // starts background read on first state query
  wait_pick_done(lpid);
  CHECK(mb_host_pick_state(lpid) == 1);
  CHECK(mb_host_pick_count(lpid) == 3);  // hello.txt, sub/, sub/child.txt
  int saw_hello = 0, saw_sub = 0, saw_child = 0;
  for (int i = 0; i < mb_host_pick_count(lpid); i++) {
    const WCHAR *nm = (const WCHAR *)mb_host_pick_name(lpid, i);
    moonbit_bytes_t bb = mb_host_pick_bytes(lpid, i);
    if (wcscmp(nm, L"hello.txt") == 0 && mb_bytes_len(bb) == 19) saw_hello = 1;
    if (wcscmp(nm, L"sub/") == 0 && mb_bytes_len(bb) == 0) saw_sub = 1;
    if (wcscmp(nm, L"sub/child.txt") == 0 && mb_bytes_len(bb) == 16 && memcmp(bb, "nested-drop-data", 16) == 0) saw_child = 1;
  }
  CHECK(saw_hello && saw_sub && saw_child);
  mb_host_pick_end(lpid);

  // Cleanup temp files
  DeleteFileW(small_p);
  DeleteFileW(sparse_p);
  DeleteFileW(child_p);
  RemoveDirectoryW(sub_dir);
  RemoveDirectoryW(root);
  free(g_last_drop_json);

  if (g_failed) return 1;
  printf("win_files_test: ok\n");
  return 0;
}
