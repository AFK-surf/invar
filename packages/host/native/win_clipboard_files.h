#ifndef MB_WIN_CLIPBOARD_FILES_H
#define MB_WIN_CLIPBOARD_FILES_H
#include <windows.h>
#include <shlobj.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Validate handles on the metadata worker. DROPFILES needs fully qualified names.
static WCHAR *win_clip_file(const char *p) {
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, -1, NULL, 0);
  if (n <= 1 || n > 32768) return NULL;
  WCHAR *w = (WCHAR *)malloc((size_t)n * sizeof(WCHAR));
  if (!w) return NULL;
  DWORD len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, -1, w, n)
                  ? GetFullPathNameW(w, 0, NULL, NULL) : 0;
  WCHAR *path = len && len <= 32768 ? (WCHAR *)malloc((size_t)len * sizeof(WCHAR)) : NULL;
  DWORD got = path ? GetFullPathNameW(w, len, path, NULL) : 0;
  free(w);
  if (got && got < len && wcsncmp(path, L"\\\\.\\", 4) != 0) {
    HANDLE file = CreateFileW(path, FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                              NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (file != INVALID_HANDLE_VALUE) {
      BY_HANDLE_FILE_INFORMATION info;
      int regular = GetFileType(file) == FILE_TYPE_DISK && GetFileInformationByHandle(file, &info) &&
                    !(info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE));
      CloseHandle(file);
      if (regular) return path;
    }
  }
  free(path);
  return NULL;
}

static HGLOBAL win_clip_drop(const char *paths) {
  if (!paths || !*paths) return NULL;
  size_t count = 0;
  for (const char *p = paths; *p; p += strlen(p) + 1) ++count;
  WCHAR **files = (WCHAR **)calloc(count, sizeof(*files));
  if (!files) return NULL;
  size_t size = sizeof(DROPFILES) + sizeof(WCHAR);  // one more NUL after the last name
  size_t i = 0;
  for (const char *p = paths; *p; p += strlen(p) + 1, ++i) {
    files[i] = win_clip_file(p);
    if (!files[i]) break;
    size_t bytes = (wcslen(files[i]) + 1) * sizeof(WCHAR);
    if (bytes > SIZE_MAX - size) break;
    size += bytes;
  }
  HGLOBAL block = i == count ? GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, size) : NULL;
  DROPFILES *drop = block ? (DROPFILES *)GlobalLock(block) : NULL;
  if (drop) {
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    WCHAR *out = (WCHAR *)(drop + 1);
    for (i = 0; i < count; ++i) {
      size_t units = wcslen(files[i]) + 1;
      memcpy(out, files[i], units * sizeof(WCHAR));
      out += units;
    }
    GlobalUnlock(block);
  } else if (block) {
    GlobalFree(block);
    block = NULL;
  }
  for (i = 0; i < count; ++i) free(files[i]);
  free(files);
  return block;
}

// Ownership moves to Windows only when SetClipboardData succeeds.
static int win_publish_drop(HWND owner, HGLOBAL *block, int64_t expected) {
  if (!owner || !block || !*block || !OpenClipboard(owner)) return 0;
  int ok = (expected < 0 || (int64_t)GetClipboardSequenceNumber() == expected) &&
           EmptyClipboard() && SetClipboardData(CF_HDROP, *block) != NULL;
  if (ok) *block = NULL;
  CloseClipboard();
  return ok;
}
#endif
