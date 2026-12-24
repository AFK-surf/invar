// Use actual file handles and DROPFILES memory but a private stand-in for the
// clipboard lock and ownership transfer. Never open the interactive desktop's clipboard.
#include <shlobj.h>
#include <shellapi.h>
#pragma comment(lib, "shell32.lib")
static int clip_locked, clip_clears, clip_fail;
static HANDLE clip_taken;
static int clip_open(HWND h) {
  CHECK(h && !clip_locked);
  clip_locked = 1;
  return 1;
}
static DWORD clip_sequence(void) { CHECK(clip_locked); return 42; }
static int clip_clear(void) { CHECK(clip_locked); ++clip_clears; return 1; }
static HANDLE clip_set(UINT format, HANDLE block) {
  CHECK(clip_locked && format == CF_HDROP);
  if (clip_fail) return NULL;
  clip_taken = block;
  return block;
}
static void clip_close(void) { CHECK(clip_locked); clip_locked = 0; }
#define OpenClipboard clip_open
#define GetClipboardSequenceNumber clip_sequence
#define EmptyClipboard clip_clear
#define SetClipboardData clip_set
#define CloseClipboard clip_close
#include "win_clipboard_files.h"
#undef OpenClipboard
#undef GetClipboardSequenceNumber
#undef EmptyClipboard
#undef SetClipboardData
#undef CloseClipboard

static void test_clipboard_files(void) {
  WCHAR dir[MAX_PATH], a[MAX_PATH], b[MAX_PATH];
  DWORD n = GetTempPathW(MAX_PATH, dir);
  if (!n || n > MAX_PATH - 14 || !GetTempFileNameW(dir, L"one", 0, a)) { CHECK(0); return; }
  if (!GetTempFileNameW(dir, L"二", 0, b)) { CHECK(0); DeleteFileW(a); return; }
  char names[8 * MAX_PATH + 2] = {0};
  int first = WideCharToMultiByte(CP_UTF8, 0, a, -1, names, 4 * MAX_PATH, NULL, NULL);
  int second = WideCharToMultiByte(CP_UTF8, 0, b, -1, names + first, 4 * MAX_PATH, NULL, NULL);
  CHECK(first > 0 && second > 0);
  HGLOBAL block = win_clip_drop(names);
  CHECK(block != NULL);
  HWND owner = (HWND)(uintptr_t)1;
  CHECK(!win_publish_drop(owner, &block, 41) && block && !clip_clears && !clip_locked);
  clip_fail = 1;
  CHECK(!win_publish_drop(owner, &block, -1) && block && clip_clears == 1 && !clip_locked);
  clip_fail = 0;
  CHECK(win_publish_drop(owner, &block, 42) && !block && clip_clears == 2 && !clip_locked);
  if (clip_taken) {
    WCHAR readback[MAX_PATH];
    HDROP drop = (HDROP)clip_taken;
    CHECK(DragQueryFileW(drop, 0xffffffffu, NULL, 0) == 2);
    CHECK(DragQueryFileW(drop, 0, readback, MAX_PATH) && !wcscmp(a, readback));
    CHECK(DragQueryFileW(drop, 1, readback, MAX_PATH) && !wcscmp(b, readback));
    GlobalFree(clip_taken);
  }
  CHECK(DeleteFileW(b));
  CHECK(!win_clip_drop(names));
  CHECK(DeleteFileW(a));
  memset(names, 0, sizeof names);
  CHECK(WideCharToMultiByte(CP_UTF8, 0, dir, -1, names, 4 * MAX_PATH, NULL, NULL));
  CHECK(!win_clip_drop(names));
}

#include "win_cf_html.h"
// HTML as the host writes it, read back as it reads another program's (real blocks, no clipboard).
static void test_clipboard_html(void) {
  static const char html[] = "<b onclick=\"x()\">caf\xC3\xA9 \xE4\xBD\xA0\xF0\x9F\x98\x80</b>\r\n<!--EndFragment-->";
  WCHAR want[128];
  int n = MultiByteToWideChar(CP_UTF8, 0, html, -1, want, 128) - 1, len = -1;
  HGLOBAL h = win_cf_html_block(html);
  CHECK(h != NULL && n > 0);
  if (!h) return;
  WCHAR *got = win_cf_html_read(h, 1u << 20, &len);
  CHECK(got && len == n && !memcmp(got, want, (size_t)n * sizeof(WCHAR)));
  free(got);
  // over what is read: none; no block: none
  got = win_cf_html_read(h, 64, &len);
  CHECK(!got && !len);
  got = win_cf_html_read(NULL, 1u << 20, &len);
  CHECK(!got && !len);
  GlobalFree(h);
  // no UTF-8, and nothing: none
  static const char *const none[] = {"<b>\xC3", ""};
  for (int i = 0; i < 2; i++) {
    h = win_cf_html_block(none[i]);
    got = win_cf_html_read(h, 1u << 20, &len);
    CHECK(h && !got && !len);
    if (h) GlobalFree(h);
  }
}
