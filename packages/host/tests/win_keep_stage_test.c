// A keep's part file on Windows (packages/host/native/keep_stage.h, win_app.c mb_host_keep_begin): always a new file
// of its own (CREATE_NEW). A regular file left at the first name tried, or a symbolic link planted there (where this
// account may make one), is never opened, truncated, followed, written or deleted: the part file goes under another
// name, made and written there. A name taken every time gives no part file and an empty path (so a failed keep deletes
// nothing), as does a directory that is not there.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>

#include "keep_stage.h"

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static void put_file(const wchar_t *path, const char *s) {
  HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "cannot write %ls\n", path);
    ExitProcess(2);
  }
  DWORD put = 0;
  WriteFile(f, s, (DWORD)strlen(s), &put, NULL);
  CloseHandle(f);
}

// the file's bytes (at most `cap - 1`), "" where it cannot be read
static const char *read_file(const wchar_t *path, char *buf, DWORD cap) {
  buf[0] = 0;
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) return buf;
  DWORD got = 0;
  if (!ReadFile(f, buf, cap - 1, &got, NULL)) got = 0;
  buf[got] = 0;
  CloseHandle(f);
  return buf;
}

static int put_handle(HANDLE f, const char *s) {
  DWORD put = 0;
  return WriteFile(f, s, (DWORD)strlen(s), &put, NULL) && put == (DWORD)strlen(s);
}

static int is_link(const wchar_t *path) {
  DWORD a = GetFileAttributesW(path);
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_REPARSE_POINT);
}

static int exists(const wchar_t *path) { return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES; }

static void first_name(wchar_t *out, const wchar_t *dir, unsigned long pid, int id) {
  _snwprintf(out, MAX_PATH, L"%lsinvar-keep-%lu-%d.part", dir, pid, id);
  out[MAX_PATH - 1] = 0;
}

int main(void) {
  wchar_t tmp[MAX_PATH], dir[MAX_PATH], outside[MAX_PATH], first[MAX_PATH], path[MAX_PATH];
  char buf[256];
  DWORD tn = GetTempPathW(MAX_PATH, tmp);
  if (tn == 0 || tn >= MAX_PATH) return 2;
  _snwprintf(dir, MAX_PATH, L"%lsmb-keep-stage-%lu\\", tmp, (unsigned long)GetCurrentProcessId());
  dir[MAX_PATH - 1] = 0;
  CHECK(CreateDirectoryW(dir, NULL) || GetLastError() == ERROR_ALREADY_EXISTS);
  _snwprintf(outside, MAX_PATH, L"%lsoutside.txt", dir);
  outside[MAX_PATH - 1] = 0;
  const unsigned long pid = 4242;

  // 1. Nothing at the first name: the part file is made there and written.
  {
    HANDLE f = mb_keep_stage_open_w(dir, pid, 1, path, MAX_PATH);
    first_name(first, dir, pid, 1);
    CHECK(f != INVALID_HANDLE_VALUE);
    CHECK(wcscmp(path, first) == 0);
    if (f != INVALID_HANDLE_VALUE) {
      CHECK(put_handle(f, "one"));
      CloseHandle(f);
    }
    CHECK(strcmp(read_file(path, buf, (DWORD)sizeof buf), "one") == 0);
  }

  // 2. A regular file already at the first name (an earlier run's part file): kept byte for byte, never deleted; the
  //    new part file goes under another name in the same directory.
  {
    first_name(first, dir, pid, 2);
    put_file(first, "left by another");
    HANDLE f = mb_keep_stage_open_w(dir, pid, 2, path, MAX_PATH);
    CHECK(f != INVALID_HANDLE_VALUE);
    CHECK(path[0] != 0 && wcscmp(path, first) != 0);
    CHECK(wcsncmp(path, dir, wcslen(dir)) == 0);
    if (f != INVALID_HANDLE_VALUE) {
      CHECK(put_handle(f, "two"));
      CloseHandle(f);
    }
    CHECK(strcmp(read_file(first, buf, (DWORD)sizeof buf), "left by another") == 0);
    CHECK(strcmp(read_file(path, buf, (DWORD)sizeof buf), "two") == 0);
  }

  // 3. A symbolic link planted at the first name, to a file outside: never followed (the file outside keeps its
  //    bytes), the link left as it was; the part file made elsewhere. (Skipped where this account may not make links.)
  {
    put_file(outside, "precious");
    first_name(first, dir, pid, 3);
    if (CreateSymbolicLinkW(first, outside, 0x2 /* SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE */)) {
      HANDLE f = mb_keep_stage_open_w(dir, pid, 3, path, MAX_PATH);
      CHECK(f != INVALID_HANDLE_VALUE);
      CHECK(path[0] != 0 && wcscmp(path, first) != 0);
      if (f != INVALID_HANDLE_VALUE) {
        CHECK(put_handle(f, "three"));
        CloseHandle(f);
      }
      CHECK(strcmp(read_file(outside, buf, (DWORD)sizeof buf), "precious") == 0);
      CHECK(is_link(first));
      CHECK(strcmp(read_file(path, buf, (DWORD)sizeof buf), "three") == 0);
      DeleteFileW(first);
    } else {
      printf("win_keep_stage_test: symbolic link case skipped (error %lu)\n", (unsigned long)GetLastError());
    }
  }

  // 4. Names taken as fast as they are tried (a path too short for any nonce name: only the first fits, and it is
  //    taken): no part file, an empty path, nothing touched.
  {
    first_name(first, dir, pid, 4);
    put_file(first, "taken");
    HANDLE f = mb_keep_stage_open_w(dir, pid, 4, path, wcslen(first) + 1);
    CHECK(f == INVALID_HANDLE_VALUE);
    CHECK(path[0] == 0);
    CHECK(strcmp(read_file(first, buf, (DWORD)sizeof buf), "taken") == 0);
  }

  // 5. No such directory: no part file, an empty path.
  {
    wchar_t gone[MAX_PATH];
    _snwprintf(gone, MAX_PATH, L"%lsnot-there\\", dir);
    gone[MAX_PATH - 1] = 0;
    CHECK(mb_keep_stage_open_w(gone, pid, 5, path, MAX_PATH) == INVALID_HANDLE_VALUE);
    CHECK(path[0] == 0);
    CHECK(mb_keep_stage_open_w(NULL, pid, 5, path, MAX_PATH) == INVALID_HANDLE_VALUE && path[0] == 0);
  }

  // 6. Two keeps with the same id meeting the same left-over file: each its own new name.
  {
    first_name(first, dir, pid, 6);
    put_file(first, "left");
    wchar_t a[MAX_PATH], b[MAX_PATH];
    HANDLE fa = mb_keep_stage_open_w(dir, pid, 6, a, MAX_PATH);
    HANDLE fb = mb_keep_stage_open_w(dir, pid, 6, b, MAX_PATH);
    CHECK(fa != INVALID_HANDLE_VALUE && fb != INVALID_HANDLE_VALUE);
    CHECK(wcscmp(a, b) != 0 && wcscmp(a, first) != 0 && wcscmp(b, first) != 0);
    if (fa != INVALID_HANDLE_VALUE) CloseHandle(fa);
    if (fb != INVALID_HANDLE_VALUE) CloseHandle(fb);
    CHECK(strcmp(read_file(first, buf, (DWORD)sizeof buf), "left") == 0);
  }
  CHECK(exists(outside));

  // (the scratch directory taken off)
  {
    wchar_t pat[MAX_PATH], one[MAX_PATH];
    _snwprintf(pat, MAX_PATH, L"%ls*", dir);
    pat[MAX_PATH - 1] = 0;
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        _snwprintf(one, MAX_PATH, L"%ls%ls", dir, fd.cFileName);
        one[MAX_PATH - 1] = 0;
        DeleteFileW(one);
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
    RemoveDirectoryW(dir);
  }

  if (failed) return 1;
  printf("win_keep_stage_test: ok\n");
  return 0;
}
