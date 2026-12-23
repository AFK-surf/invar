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
  int top_inset_px, normal_top_inset_px;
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
  role_kept(&next, MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), NULL, 32.0, &x, &y, &cx, &cy);
  RECT normal = b->saved_place.rcNormalPosition;
  assert(cx == normal.right - normal.left && cy == normal.bottom - normal.top);
  mb_role_init(&next.size_role, "one", 0, 0, 1);
  assert(!role_same(&next));
  x = 12, y = 34, cx = 345, cy = 234;
  role_kept(&next, MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), NULL, 32.0, &x, &y, &cx, &cy);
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
  role_kept(&w, MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), NULL, 32.0, &x, &y, &cx, &cy);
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
  // A first-opened or role-less window's minimum, wider than the target, is held to it as a kept role's is (role_fit),
  // so WM_GETMINMAXINFO enforces no more than placement allows.
  WinSlot fresh = {0};
  fresh.min_w = 1600, fresh.min_h = 300, fresh.inset = 1;
  RECT lesser = {-1024, 0, 0, 728};
  win_hold_least(&fresh, 96, lesser, 1);
  RECT framed = {0, 0, (LONG)lround(fresh.min_w), (LONG)lround(fresh.min_h)};
  window_for_client(&framed, 96, fresh.inset);
  assert(framed.right - framed.left <= 1024 && fresh.min_w < 1600 && fresh.min_h == 300);
  mb_role_init(&w.size_role, "two", 0, 0, 0);
  at = mb_role_index(&roles_kept, &w.size_role);
  assert(at >= 0 && roles_kept.sizes[at].w == 470 && roles_kept.sizes[at].h == 360);
  if (expect_places) {
    assert(role_places[at].valid && role_places[at].origin.x == 120 && role_places[at].origin.y == 90);
  } else {
    assert(!role_places[at].valid);
  }
}

// window-places: a role's frame size kept with its top-left (places-v2), so after a restart its centre is where it was
// (a frame 816 px wide from x 1516: centre 1924, on the screen right of x 1920), and a places-v1 file still read.
static void check_places_file(void) {
  MbRoleSize r;
  mb_role_init(&r, "split", 0, 0, 0);
  r.w = 800, r.h = 600;
  int at = mb_role_keep(&roles_kept, &r);
  assert(at >= 0);
  memmove(role_places + 1, role_places, (size_t)at * sizeof role_places[0]);
  role_places[0].origin.x = 1516, role_places[0].origin.y = 100;
  RECT f = {1516, 100, 1516 + 816, 100 + 639};
  role_places[0].frame = f;
  role_places[0].valid = 1;
  role_places_snapshot();
  MbWinRolePlaces file = role_places_pending, loaded;
  role_places_seal(&file);
  memset(role_places, 0, sizeof role_places);
  assert(role_places_parse(&file, sizeof file, &loaded));
  role_places_take(&loaded);
  int k = mb_role_index(&roles_kept, &r);
  assert(k >= 0 && role_places[k].valid && role_places[k].origin.x == 1516);
  RECT got = role_places[k].frame;
  assert(got.left == 1516 && got.right == 2332 && (got.left + got.right) / 2 == 1924);
  MbPlaceRect right = {1920, 0, 1920, 1080}, left = {0, 0, 1920, 1080};
  MbPlaceRect was = role_place_rect(got);
  assert(mb_place_on_target(right, was) && !mb_place_on_target(left, was));
  // A tampered file is refused.
  file.entries[0].x++;
  assert(!role_places_parse(&file, sizeof file, &loaded));
  // places-v1 (its top-left alone): read, its frame's size not known.
  MbWinRolePlacesV1 old;
  memset(&old, 0, sizeof old);
  memcpy(old.entries[3].key, r.key, sizeof old.entries[3].key);
  old.entries[3].x = 1516, old.entries[3].y = 100, old.entries[3].valid = 1;
  mb_sha256_2((const unsigned char *)"places-v1", 9, (const unsigned char *)old.entries, sizeof old.entries, old.digest);
  memset(role_places, 0, sizeof role_places);
  assert(role_places_parse(&old, sizeof old, &loaded));
  role_places_take(&loaded);
  assert(role_places[k].valid && role_places[k].origin.x == 1516 && role_places[k].origin.y == 100);
  assert(role_places[k].frame.right == 0 && role_places[k].frame.bottom == 0);
  // Neither size: refused.
  assert(!role_places_parse(&old, sizeof old - 1, &loaded));
}

static void check_restore_screen(void) {
  memset(win_slots, 0, sizeof win_slots);
  memset(&roles_kept, 0, sizeof roles_kept);
  memset(role_places, 0, sizeof role_places);
  normal_dpi = 96;

  // Synthetic 3-monitor layout (top-left coordinates): main [0], left [1], right [2].
  MbPlaceRect bounds[3] = {
      {0, 0, 1920, 1080},
      {-1280, 100, 1280, 1024},
      {1920, 0, 2560, 1440},
  };
  MbPlaceRect works[3] = {
      {0, 0, 1920, 1040},
      {-1280, 125, 1280, 999},
      {1920, 0, 2560, 1400},
  };

  WinSlot w = {0};
  mb_role_init(&w.size_role, "viewer", 0, 0, 0);
  w.size_role.w = 800;
  w.size_role.h = 600;
  int at = mb_role_keep(&roles_kept, &w.size_role);
  assert(at == 15);
  assert(mb_role_index(&roles_kept, &w.size_role) == 0);
  // places-v2 exact frame on right monitor [2].
  role_places[0].origin.x = 2200;
  role_places[0].origin.y = 120;
  {
    RECT f = {2200, 120, 2200 + 816, 120 + 639};
    role_places[0].frame = f;
  }
  role_places[0].valid = 1;

  int matched = -1;
  assert(role_pick_saved_screen_from(&w, 0, 0, bounds, works, 3, 0, &matched) == 0 && matched == 0);
  assert(role_pick_saved_screen_from(&w, 0, 1, bounds, works, 3, 0, &matched) == 2 && matched == 1);
  assert(role_pick_saved_screen_from(&w, 1, 1, bounds, works, 3, 1, &matched) == 1 && matched == 0);

  // Frameless clear (WS_POPUP) window does not opt in to cross-screen restore.
  w.clear = 1;
  assert(role_pick_saved_screen_from(&w, 0, 1, bounds, works, 3, 0, &matched) == 0 && matched == 0);
  w.clear = 0;

  // Live sibling of the same role suppresses restore_screen.
  open_window(1, "viewer", 800, 600);
  assert(role_pick_saved_screen_from(&w, 0, 1, bounds, works, 3, 0, &matched) == 0 && matched == 0);
  DestroyWindow(win_slots[1].h);
  memset(&win_slots[1], 0, sizeof win_slots[1]);

  // Pass-2 shrunk/reachable overlap on left monitor [1]: centre outside all bounds, overlap 180x400 with works[1].
  role_places[0].origin.x = -1700;
  role_places[0].origin.y = 200;
  {
    RECT f = {-1700, 200, -1700 + 600, 200 + 400};
    role_places[0].frame = f;
  }
  role_places[0].valid = 1;
  assert(role_pick_saved_screen_from(&w, 0, 1, bounds, works, 3, 0, &matched) == 1 && matched == 1);

  // Disconnected saved monitor falls back to default_idx.
  role_places[0].origin.x = 6000;
  role_places[0].origin.y = 200;
  {
    RECT f = {6000, 200, 6800, 800};
    role_places[0].frame = f;
  }
  role_places[0].valid = 1;
  assert(role_pick_saved_screen_from(&w, 0, 1, bounds, works, 3, 0, &matched) == 0 && matched == 0);

  // places-v1 record (origin only, frame size 0): estimated frame still picks the right monitor.
  normal_dpi = 96;
  role_places[0].origin.x = 2200;
  role_places[0].origin.y = 120;
  {
    RECT f = {0, 0, 0, 0};
    role_places[0].frame = f;
  }
  role_places[0].valid = 1;
  assert(role_pick_saved_screen_from(&w, 0, 1, bounds, works, 3, 0, &matched) == 2 && matched == 1);
  normal_dpi = 0;

  // Smoke-check role_restore_monitor and role_kept_ex against live monitor(s).
  open_window(0, "", 400, 300);
  hwnd = win_slots[0].h;
  HMONITOR live = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {0};
  mi.cbSize = sizeof mi;
  assert(GetMonitorInfoW(live, &mi));
  role_places[0].origin.x = mi.rcWork.left + 40;
  role_places[0].origin.y = mi.rcWork.top + 40;
  {
    RECT f = {mi.rcWork.left + 40, mi.rcWork.top + 40, mi.rcWork.left + 440, mi.rcWork.top + 340};
    role_places[0].frame = f;
  }
  role_places[0].valid = 1;
  assert(role_restore_monitor(&w, 0, 0) == NULL);
  assert(role_restore_monitor(&w, 1, 1) == NULL);
  w.clear = 1;
  assert(role_restore_monitor(&w, 0, 1) == NULL);
  w.clear = 0;
  assert(role_restore_monitor(&w, 0, 1) == live);
  int x = 0, y = 0, cx = 0, cy = 0;
  assert(role_kept_ex(&w, live, NULL, 32.0, 1, &x, &y, &cx, &cy));
  int exp_x = mi.rcWork.left + 40;
  if (exp_x > mi.rcWork.right - cx) exp_x = mi.rcWork.right - cx;
  if (exp_x < mi.rcWork.left) exp_x = mi.rcWork.left;
  int exp_y = mi.rcWork.top + 40;
  if (exp_y > mi.rcWork.bottom - cy) exp_y = mi.rcWork.bottom - cy;
  if (exp_y < mi.rcWork.top) exp_y = mi.rcWork.top;
  assert(x == exp_x && y == exp_y && cx > 0 && cy > 0);
  assert(x >= mi.rcWork.left && y >= mi.rcWork.top && x + cx <= mi.rcWork.right && y + cy <= mi.rcWork.bottom);

  // Guard saved_matched propagation in role_kept_ex: saved frame centre strictly left of mi.rcMonitor clamps to
  // mi.rcWork.left when saved_matched == 1, rather than centring as saved_matched == 0 does.
  roles_kept.sizes[0].w = 240;
  roles_kept.sizes[0].h = 160;
  {
    LONG f_right = mi.rcWork.left + 160;
    LONG f_left = mi.rcMonitor.left - (f_right - mi.rcMonitor.left) - 40;
    RECT f = {f_left, mi.rcWork.top + 20, f_right, mi.rcWork.top + 220};
    role_places[0].origin.x = f_left;
    role_places[0].origin.y = mi.rcWork.top + 20;
    role_places[0].frame = f;
  }
  role_places[0].valid = 1;
  int ox = 0, oy = 0, ocx = 0, ocy = 0;
  assert(role_kept_ex(&w, live, NULL, 32.0, 1, &ox, &oy, &ocx, &ocy));
  assert(ox == mi.rcWork.left && ocx > 0 && ocy > 0);
  assert(ox >= mi.rcWork.left && oy >= mi.rcWork.top && ox + ocx <= mi.rcWork.right && oy + ocy <= mi.rcWork.bottom);
  int cx0 = 0, cy0 = 0, cw0 = 0, ch0 = 0;
  assert(role_kept_ex(&w, live, NULL, 32.0, 0, &cx0, &cy0, &cw0, &ch0));
  if (cw0 < mi.rcWork.right - mi.rcWork.left - 1) assert(cx0 > ox);
  DestroyWindow(hwnd);
  win_slots[0].h = NULL;
  hwnd = NULL;
  normal_dpi = 0;
}

static void check_inset_size(void) {
  WinSlot w = {0};
  w.inset = 1;
  w.top_inset_px = 2;
  RECT bounds = {0, 0, 1024, 768}, none = {0};
  RECT plain = {0, 0, 240, 120}, inset = plain;
  window_for_client(&plain, 96, 1);
  window_for_client_top(&inset, 96, 1, 2);
  assert(inset.bottom - inset.top == plain.bottom - plain.top + 2);
  RECT fit = win_fit_rect(&w, 96, bounds, bounds, 240, 120, none);
  assert(fit.right - fit.left == inset.right - inset.left);
  assert(fit.bottom - fit.top == inset.bottom - inset.top);

  w.h = CreateWindowExW(0, L"STATIC", L"Test", WS_OVERLAPPEDWINDOW, 50, 50, 400, 300, NULL, NULL, NULL, NULL);
  assert(w.h);
  normal_dpi = GetDpiForWindow(w.h);
  RECT frame = {0, 0, MulDiv(240, (int)normal_dpi, 96), MulDiv(120, (int)normal_dpi, 96)};
  window_for_client_top(&frame, normal_dpi, 1, 2);
  assert(SetWindowPos(w.h, NULL, 50, 50, frame.right - frame.left, frame.bottom - frame.top, SWP_NOZORDER));
  w.normal_top_inset_px = w.top_inset_px;
  ShowWindow(w.h, SW_MAXIMIZE);
  assert(IsZoomed(w.h));
  w.top_inset_px = 0;
  check_normal(&w, 240, 120);
  normal_dpi = 0;
  DestroyWindow(w.h);
}

// The first window with nothing kept, 1280 x 820 asked on a 1024 x 768 monitor at 100% with another right beside it:
// held to and centred in that monitor's work area (win_fit_rect), never left on or moved to the neighbour. On the
// runner's own monitor, a window far larger than it is placed and sized inside its work area at once (win_fit_center).
static void check_first_fit(void) {
  WinSlot first = {0};
  first.min_w = 400, first.min_h = 300;
  RECT lesser = {0, 0, 1024, 768}, lesser_work = {0, 0, 1024, 728}, none = {0, 0, 0, 0};
  RECT r = win_fit_rect(&first, 96, lesser, lesser_work, 1280, 820, none);
  assert(r.left == 0 && r.top == 0 && r.right == 1024 && r.bottom == 728);
  RECT asked = {0, 0, 800, 600};
  window_for_client(&asked, 96, 0);
  r = win_fit_rect(&first, 96, lesser, lesser_work, 800, 600, none);
  assert(r.right - r.left == asked.right - asked.left && r.bottom - r.top == asked.bottom - asked.top);
  assert(r.left == (1024 - (r.right - r.left)) / 2 && r.right <= 1024);
  // (0 x 0: the frame as it is, moved and held)
  RECT now = {1500, 100, 1500 + 1600, 100 + 900};
  r = win_fit_rect(&first, 96, lesser, lesser_work, 0, 0, now);
  assert(r.left == 0 && r.right == 1024 && r.top == 0 && r.bottom == 728);
  // A minimum wider than the monitor is held to it first.
  WinSlot wide = {0};
  wide.min_w = 1600, wide.min_h = 300;
  r = win_fit_rect(&wide, 96, lesser, lesser_work, 1280, 820, none);
  assert(r.left >= 0 && r.right <= 1024 && wide.min_w < 1600);
  // A real window on the runner's monitor.
  open_window(3, "", 300, 200);
  hwnd = win_slots[3].h;
  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {0};
  mi.cbSize = sizeof mi;
  assert(GetMonitorInfoW(mon, &mi));
  assert(win_fit_center(&win_slots[3], mon, 20000, 20000));
  RECT got;
  assert(GetWindowRect(hwnd, &got));
  assert(got.left >= mi.rcWork.left && got.top >= mi.rcWork.top && got.right <= mi.rcWork.right &&
         got.bottom <= mi.rcWork.bottom);
  assert(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) == mon);
  DestroyWindow(hwnd);
  win_slots[3].h = NULL;
  hwnd = NULL;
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
  check_places_file();
  check_restore_screen();
  check_inset_size();
  check_first_fit();
  puts("win_role_size_test: ok");
  return 0;
}
