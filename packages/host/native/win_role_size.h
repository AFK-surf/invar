// The secondary windows of a standalone Windows app. Included by win_app.c and the HWND regression.
#ifndef MB_WIN_ROLE_SIZE_H
#define MB_WIN_ROLE_SIZE_H
#include "role_size.h"

// The window's size for a client area of `r` (pixels, at `dpi`): the system's frame around it; an inset window's
// without its title bar and its top border, which its client area takes (WM_NCCALCSIZE)
static void window_for_client(RECT *r, UINT dpi, int inset) {
  LONG top = r->top;
  AdjustWindowRectExForDpi(r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi ? dpi : 96);
  if (inset) r->top = top;
}

static WCHAR role_path[MAX_PATH], role_dir[MAX_PATH];
static void role_write(const MbRoleSizes *sizes) {
  WCHAR part[MAX_PATH];
  CreateDirectoryW(role_dir, NULL);
  // Create a new file beside the destination. Leave any existing part alone.
  HANDLE f = INVALID_HANDLE_VALUE;
  for (int attempt = 0; attempt < 64; ++attempt) {
    int n = swprintf(part, MAX_PATH, L"%lswindow-sizes-%lu-%d.part", role_dir, GetCurrentProcessId(), attempt);
    if (n < 0 || n >= MAX_PATH) return;
    f = CreateFileW(part, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (f != INVALID_HANDLE_VALUE) break;
    DWORD error = GetLastError();
    if (error != ERROR_FILE_EXISTS && error != ERROR_ALREADY_EXISTS) return;
  }
  if (f == INVALID_HANDLE_VALUE) return;
  DWORD n = 0;
  int ok = WriteFile(f, sizes, (DWORD)sizeof *sizes, &n, NULL) && n == sizeof *sizes;
  if (!CloseHandle(f) || !ok || !MoveFileExW(part, role_path, MOVEFILE_REPLACE_EXISTING)) DeleteFileW(part);
}
#include "role_store.h"

static void roles_begin(void) {
  if (!place_kept() || looked_at_run() || app_env(L"MBUI_LATENCY") || app_env(L"MBUI_PROFILE")) return;
  const WCHAR *id = app_id();
  size_t id_len = wcslen(id);
  if (!id_len || id_len >= MAX_PATH || *id == L'.' || id[id_len - 1] == L'.' || id[id_len - 1] == L' ' ||
      wcspbrk(id, L"\\/:*?\"<>|")) return;
  WCHAR root[MAX_PATH];
  if (!role_local_app_data(root, MAX_PATH) || wcslen(root) + id_len + 82 >= MAX_PATH) return;
  unsigned char hash[32];
  mb_sha256_2(NULL, 0, (const unsigned char *)id, wcslen(id) * sizeof *id, hash);
  // Keep distinct app IDs apart even on case-insensitive filesystems.
  WCHAR hex[65];
  for (int i = 0; i < 32; i++) {
    hex[2 * i] = L"0123456789abcdef"[hash[i] >> 4];
    hex[2 * i + 1] = L"0123456789abcdef"[hash[i] & 15];
  }
  hex[64] = 0;
  swprintf(role_dir, MAX_PATH, L"%ls\\%ls\\", root, id);
  swprintf(role_path, MAX_PATH, L"%lswindow-sizes-%ls", role_dir, hex);
  HANDLE f = CreateFileW(role_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (f == INVALID_HANDLE_VALUE) return;
  LARGE_INTEGER len;
  MbRoleSizes file;
  DWORD n;
  if (GetFileSizeEx(f, &len) && len.QuadPart == (LONGLONG)sizeof file &&
      ReadFile(f, &file, (DWORD)sizeof file, &n, NULL) && n == sizeof file)
    mb_role_load(&roles_kept, &file);
  CloseHandle(f);
}

// Only this run remembers a screen position. rcNormalPosition is in workspace coordinates.
static struct {
  POINT origin;
  int valid;
} role_places[16];

static int role_normal(const WinSlot *w, MbRoleSize *size, POINT *origin) {
  RECT r;
  UINT dpi;
  if (w->full_screen || IsIconic(w->h) || IsZoomed(w->h) || !GetWindowRect(w->h, &r)) {
    WINDOWPLACEMENT pl = w->saved_place;
    pl.length = sizeof pl;
    if (!w->full_screen && !GetWindowPlacement(w->h, &pl)) return 0;
    r = pl.rcNormalPosition;
    // The current HWND can be on a different display from its normal frame.
    HMONITOR mon = MonitorFromRect(&r, MONITOR_DEFAULTTONEAREST);
    dpi = (UINT)lround(monitor_scale(mon) * 96);
    MONITORINFO mi = {0};
    mi.cbSize = sizeof mi;
    if (GetMonitorInfoW(mon, &mi))
      OffsetRect(&r, mi.rcWork.left - mi.rcMonitor.left, mi.rcWork.top - mi.rcMonitor.top);
  } else {
    dpi = GetDpiForWindow(w->h);
  }
  if (!dpi) return 0;
  RECT frame = {0};
  if (!w->clear) window_for_client(&frame, dpi, w->inset);
  *size = w->size_role;
  size->w = MulDiv(r.right - r.left - (frame.right - frame.left), 96, (int)dpi);
  size->h = MulDiv(r.bottom - r.top - (frame.bottom - frame.top), 96, (int)dpi);
  origin->x = r.left, origin->y = r.top;
  return mb_role_valid(size->w, size->h);
}

static void role_keep(const WinSlot *w, int quitting) {
  if (!w->h || w->closing || !mb_role_set(&w->size_role)) return;
  const WinSlot *same = role_same(w);
  if (same && (!quitting || same->opened > w->opened)) return;
  MbRoleSize size;
  POINT origin;
  if (!role_normal(w, &size, &origin)) return;
  int at = mb_role_keep(&roles_kept, &size);
  if (at < 0) return;
  memmove(role_places + 1, role_places, (size_t)at * sizeof role_places[0]);
  role_places[0].origin = origin;
  role_places[0].valid = 1;
  roles_changed = 1;
  if (!quitting) role_save(0);
}

static void roles_on_quit(void) {
  for (int k = 1; k < MB_WINS; k++) role_keep(&win_slots[k], 1);
  role_save(1);
}

static void role_fit(WinSlot *w, MbRoleSize size, UINT dpi, RECT work, POINT origin, int step,
                     int *x, int *y, int *cx, int *cy) {
  double scale = dpi / 96.0;
  RECT frame = {0};
  if (!w->clear) window_for_client(&frame, dpi, w->inset);
  int dw = frame.right - frame.left, dh = frame.bottom - frame.top;
  int width = work.right - work.left, height = work.bottom - work.top;
  // CreateWindowEx also applies the slot minimum via WM_GETMINMAXINFO.
  // Keep both requests inside the same monitor, including its frame at the target DPI.
  w->min_w = fmin(w->min_w, fmax(0, width - dw) / scale);
  w->min_h = fmin(w->min_h, fmax(0, height - dh) / scale);
  *cx = (int)fmin(lround(fmax(size.w, w->min_w) * scale) + dw, width);
  *cy = (int)fmin(lround(fmax(size.h, w->min_h) * scale) + dh, height);
  *x = (int)fmax(work.left, fmin(origin.x + step, work.right - *cx));
  *y = (int)fmax(work.top, fmin(origin.y + step, work.bottom - *cy));
}

static void role_kept(WinSlot *w, int *x, int *y, int *cx, int *cy) {
  if (!mb_role_set(&w->size_role)) return;
  const WinSlot *same = role_same(w);
  MbRoleSize size;
  POINT origin = {*x, *y};
  HMONITOR mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  if (same) {
    if (!role_normal(same, &size, &origin)) return;
    mon = MonitorFromWindow(same->h, MONITOR_DEFAULTTONEAREST);
  } else {
    int at = mb_role_index(&roles_kept, &w->size_role);
    if (at < 0) return;
    size = roles_kept.sizes[at];
    if (role_places[at].valid) {
      origin = role_places[at].origin;
      mon = MonitorFromPoint(origin, MONITOR_DEFAULTTONEAREST);
    }
  }
  MONITORINFO mi = {0};
  mi.cbSize = sizeof mi;
  if (!GetMonitorInfoW(mon, &mi)) return;
  double scale = monitor_scale(mon);
  role_fit(w, size, (UINT)lround(scale * 96), mi.rcWork, origin, same ? (int)lround(28 * scale) : 0, x, y, cx, cy);
}
#endif
