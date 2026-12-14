// Test the same placement and state code as win_app.c against HWNDs, without a renderer or user data.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <assert.h>
#include <math.h>
#include <stdio.h>
#include "role_size.h"

#define MB_WINS 4
typedef struct {
  HWND h;
  WINDOWPLACEMENT saved_place;
  MbRoleSize size_role;
  int closing, opened, inset, clear, full_screen;
  double min_w, min_h;
} WinSlot;
static WinSlot win_slots[MB_WINS];
static HWND hwnd;
static WCHAR test_root[MAX_PATH];
static const WCHAR *identity = L"dev.invar.WindowTest";
static int embed_mode, embedded, scripted, standalone, reads;
static int win_is_embedded_dll(void) { return embedded; }
static int looked_at_run(void) { return scripted; }
static int window_run(void) { return standalone; }
static const WCHAR *app_id(void) { return identity; }
static const WCHAR *data_root(void) { reads++; return test_root; }
static UINT normal_dpi;
static double monitor_scale(HMONITOR mon) {
  assert(mon);
  return (normal_dpi ? normal_dpi : GetDpiForWindow(hwnd)) / 96.0;
}
#include "win_role_size.h"

static void open_window_at(int i, const char *role, int x, int y, int w, int h) {
  WinSlot *s = &win_slots[i];
  s->opened = i;
  mb_role_init(&s->size_role, role, 0, 0, 0);
  s->h = CreateWindowExW(0, L"STATIC", L"Test", WS_OVERLAPPEDWINDOW, x, y, w, h, NULL, NULL, NULL, NULL);
  assert(s->h);
  UINT dpi = GetDpiForWindow(s->h);
  RECT r = {0, 0, MulDiv(w, (int)dpi, 96), MulDiv(h, (int)dpi, 96)};
  window_for_client(&r, dpi, 0);
  assert(SetWindowPos(s->h, NULL, x, y, r.right - r.left, r.bottom - r.top, SWP_NOACTIVATE | SWP_NOZORDER));
}

static void open_window(int i, const char *role, int w, int h) {
  open_window_at(i, role, 50, 50, w, h);
}

static void check_normal(WinSlot *s, int w, int h) {
  MbRoleSize size;
  POINT origin;
  assert(role_normal(s, &size, &origin));
  assert(size.w == w && size.h == h);
}

static void save_windows(void) {
  open_window(1, "one", 390, 280);
  open_window(2, "one", 440, 320);
  open_window_at(3, "two", 120, 90, 470, 360);
  WinSlot *a = &win_slots[1], *b = &win_slots[2];
  hwnd = a->h;
  normal_dpi = GetDpiForWindow(b->h) == 192 ? 144 : 192;
  check_normal(b, 440, 320); // A normal HWND still uses its own DPI.
  normal_dpi = 0;
  ShowWindow(b->h, SW_MAXIMIZE);
  assert(IsZoomed(b->h));
  check_normal(b, 440, 320);
  ShowWindow(b->h, SW_MINIMIZE);
  assert(IsIconic(b->h));
  check_normal(b, 440, 320);
  ShowWindow(b->h, SW_RESTORE);
  b->saved_place.length = sizeof b->saved_place;
  assert(GetWindowPlacement(b->h, &b->saved_place));
  b->full_screen = 1;
  assert(SetWindowPos(b->h, NULL, 0, 0, 800, 600, SWP_NOACTIVATE | SWP_NOZORDER));
  check_normal(b, 440, 320);
  // Simulate a full-screen HWND on a different scale from its saved placement.
  RECT saved = b->saved_place.rcNormalPosition;
  normal_dpi = GetDpiForWindow(b->h) == 192 ? 144 : 192;
  RECT other = {0, 0, MulDiv(510, (int)normal_dpi, 96), MulDiv(370, (int)normal_dpi, 96)};
  window_for_client(&other, normal_dpi, b->inset);
  b->saved_place.rcNormalPosition = other;
  check_normal(b, 510, 370);
  b->saved_place.rcNormalPosition = saved;
  normal_dpi = 0;
  WinSlot next = {0};
  mb_role_init(&next.size_role, "one", 0, 0, 0);
  assert(role_same(&next) == b);
  int x = 0, y = 0, cx = 0, cy = 0;
  role_kept(&next, &x, &y, &cx, &cy);
  RECT normal = b->saved_place.rcNormalPosition;
  assert(cx == normal.right - normal.left && cy == normal.bottom - normal.top);
  mb_role_init(&next.size_role, "one", 0, 0, 1);
  assert(!role_same(&next));
  x = 12, y = 34, cx = 345, cy = 234;
  role_kept(&next, &x, &y, &cx, &cy);
  assert(x == 12 && y == 34 && cx == 345 && cy == 234);
  mb_role_init(&next.size_role, "one", 0, 0, 0);
  role_keep(a, 0);
  a->closing = 1;
  assert(mb_role_index(&roles_kept, &a->size_role) < 0);
  role_keep(b, 0);
  b->closing = 1;
  assert(!role_same(&next));
  for (int i = 0; i < 3; i++) {
    roles_changed = 1;
    role_save(0);
  }
  roles_on_quit(); // "two" is still open
}

static void check_windows(int expect_places) {
  WinSlot w = {0};
  mb_role_init(&w.size_role, "one", 0, 0, 0);
  int at = mb_role_index(&roles_kept, &w.size_role);
  assert(at >= 0);
  if (expect_places) {
    assert(role_places[at].valid && role_places[at].origin.x == 50 && role_places[at].origin.y == 50);
  } else {
    assert(!role_places[at].valid);
  }
  MbRoleSize one = roles_kept.sizes[at];
  assert(one.w == 440 && one.h == 320);
  open_window(0, "", 300, 200);
  hwnd = win_slots[0].h;
  int x = 0, y = 0, cx = 0, cy = 0;
  role_kept(&w, &x, &y, &cx, &cy);
  assert(cx > 0 && cy > 0);
  if (expect_places) assert(x == 50 && y == 50);
  RECT work = {-1100, 0, 0, 720};
  POINT origin = {4100, -25};
  RECT frame = {0, 0, 900, 640};
  window_for_client(&frame, 192, 1);
  w.min_w = 450, w.inset = 1;
  role_fit(&w, one, 192, work, origin, 0, &x, &y, &cx, &cy);
  assert(cx == frame.right - frame.left && cy == frame.bottom - frame.top);
  assert(x + cx == 0 && y == 0);
  w.min_w = w.min_h = 2000;
  role_fit(&w, one, 288, work, origin, 0, &x, &y, &cx, &cy);
  assert(x == -1100 && y == 0 && cx == 1100 && cy == 720);
  RECT minimum = {0, 0, (LONG)lround(w.min_w * 3), (LONG)lround(w.min_h * 3)};
  window_for_client(&minimum, 288, w.inset);
  assert(minimum.right - minimum.left == cx && minimum.bottom - minimum.top == cy);
  mb_role_init(&w.size_role, "two", 0, 0, 0);
  at = mb_role_index(&roles_kept, &w.size_role);
  assert(at >= 0 && roles_kept.sizes[at].w == 470 && roles_kept.sizes[at].h == 360);
  if (expect_places) {
    assert(role_places[at].valid && role_places[at].origin.x == 120 && role_places[at].origin.y == 90);
  } else {
    assert(!role_places[at].valid);
  }
}

int wmain(int argc, WCHAR **argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  if (argc == 3) {
    assert(wcslen(argv[2]) < MAX_PATH);
    wcscpy(test_root, argv[2]);
    if (!wcscmp(argv[1], L"other")) identity = L"dev.invar.Other";
    roles_begin();
    assert(reads == 1 && *role_path);
    if (!wcscmp(argv[1], L"save")) save_windows();
    else if (!wcscmp(argv[1], L"read")) check_windows(1);
    else if (!wcscmp(argv[1], L"read_no_places")) check_windows(0);
    else assert(!mb_role_set(&roles_kept.sizes[0]));
    return 0;
  }
  scripted = 1; roles_begin(); scripted = 0;
  standalone = 1; roles_begin(); standalone = 0;
  embed_mode = 1; roles_begin(); embed_mode = 0;
  embedded = 1; roles_begin(); embedded = 0;
  identity = L""; roles_begin(); identity = L"dev.invar.WindowTest";
  assert(reads == 0 && !*role_path);
  WCHAR temp[MAX_PATH], exe[MAX_PATH];
  assert(GetTempPathW(MAX_PATH, temp) && GetTempFileNameW(temp, L"rws", 0, test_root));
  assert(DeleteFileW(test_root) && CreateDirectoryW(test_root, NULL));
  assert(GetModuleFileNameW(NULL, exe, MAX_PATH));
  roles_begin();
  const WCHAR *phases[] = {L"save", L"other", L"read", L"read_no_places", L"broken"};
  for (int i = 0; i < 5; i++) {
    if (i == 3) {
      HANDLE f = CreateFileW(role_places_path, GENERIC_WRITE, 0, NULL, TRUNCATE_EXISTING, 0, NULL);
      assert(f != INVALID_HANDLE_VALUE);
      CloseHandle(f);
    } else if (i == 4) {
      HANDLE f = CreateFileW(role_path, GENERIC_WRITE, 0, NULL, TRUNCATE_EXISTING, 0, NULL);
      assert(f != INVALID_HANDLE_VALUE);
      CloseHandle(f);
    }
    WCHAR line[MAX_PATH * 3];
    swprintf(line, MAX_PATH * 3, L"\"%ls\" %ls \"%ls\"", exe, phases[i], test_root);
    STARTUPINFOW startup = {0};
    PROCESS_INFORMATION proc;
    startup.cb = sizeof startup;
    assert(CreateProcessW(exe, line, NULL, NULL, FALSE, 0, NULL, NULL, &startup, &proc));
    assert(WaitForSingleObject(proc.hProcess, 10000) == WAIT_OBJECT_0);
    DWORD code = 1;
    assert(GetExitCodeProcess(proc.hProcess, &code) && !code);
    CloseHandle(proc.hThread);
    CloseHandle(proc.hProcess);
  }
  assert(DeleteFileW(role_path) && DeleteFileW(role_places_path) && RemoveDirectoryW(test_root));
  puts("win_role_size_test: ok");
  return 0;
}
