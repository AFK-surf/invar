// The secondary windows of a standalone Windows app. Included by win_app.c and the HWND regression.
#ifndef MB_WIN_ROLE_SIZE_H
#define MB_WIN_ROLE_SIZE_H
#include "keep_stage.h"
#include "role_size.h"

// The window's size for a client area of `r` (pixels, at `dpi`): the system's frame around it; an inset window's
// without its title bar and its top border, which its client area takes (WM_NCCALCSIZE)
static void window_for_client(RECT *r, UINT dpi, int inset) {
  LONG top = r->top;
  AdjustWindowRectExForDpi(r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi ? dpi : 96);
  if (inset) r->top = top;
}

static WCHAR role_path[MAX_PATH], role_places_path[MAX_PATH], role_dir[MAX_PATH];
static LONG role_stage_seq = 0;

typedef struct {
  unsigned char key[32];
  int32_t x, y;
  int32_t valid;
} MbWinRolePlaceEntry;

typedef struct {
  MbWinRolePlaceEntry entries[16];
  unsigned char digest[32];
} MbWinRolePlaces;

static SRWLOCK role_places_lock = SRWLOCK_INIT;
static MbWinRolePlaces role_places_pending;

static void role_places_seal(MbWinRolePlaces *p) {
  mb_sha256_2((const unsigned char *)"places-v1", 9, (const unsigned char *)p->entries, sizeof p->entries,
              p->digest);
}

static int role_places_load(MbWinRolePlaces *out, MbWinRolePlaces *file) {
  unsigned char saved[32];
  memcpy(saved, file->digest, sizeof saved);
  role_places_seal(file);
  if (memcmp(saved, file->digest, sizeof saved)) return 0;
  *out = *file;
  return 1;
}

static void role_write_blob(const WCHAR *dest, const void *data, DWORD len) {
  WCHAR part[MAX_PATH];
  CreateDirectoryW(role_dir, NULL);
  HANDLE f = mb_keep_stage_open_w(role_dir, GetCurrentProcessId(),
                                  (int)(unsigned)InterlockedIncrement(&role_stage_seq), part, MAX_PATH);
  if (f == INVALID_HANDLE_VALUE) return;
  DWORD n = 0;
  int ok = WriteFile(f, data, len, &n, NULL) && n == len;
  int moved = 0;
  if (CloseHandle(f) && ok) {
    for (int attempt = 0; attempt < 6; attempt++) {
      if (MoveFileExW(part, dest, MOVEFILE_REPLACE_EXISTING)) {
        moved = 1;
        break;
      }
      DWORD err = GetLastError();
      if ((err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) || attempt == 5) break;
      Sleep(10);
    }
  }
  if (!moved) DeleteFileW(part);
}

static void role_write(const MbRoleSizes *sizes) {
  role_write_blob(role_path, sizes, (DWORD)sizeof *sizes);
  if (role_places_path[0]) {
    MbWinRolePlaces snap;
    AcquireSRWLockShared(&role_places_lock);
    snap = role_places_pending;
    ReleaseSRWLockShared(&role_places_lock);
    role_places_seal(&snap);
    role_write_blob(role_places_path, &snap, (DWORD)sizeof snap);
  }
}
#include "role_store.h"

// Screen positions (screen coordinates) of the last 16 ordinary secondary windows, persisted in window-places-<hash>.
static struct {
  POINT origin;
  int valid;
} role_places[16];

static void role_places_snapshot(void) {
  MbWinRolePlaces snap;
  memset(&snap, 0, sizeof snap);
  for (int i = 0; i < 16; i++) {
    if (!mb_role_set(&roles_kept.sizes[i]) || !role_places[i].valid) continue;
    memcpy(snap.entries[i].key, roles_kept.sizes[i].key, sizeof snap.entries[i].key);
    snap.entries[i].x = (int32_t)role_places[i].origin.x;
    snap.entries[i].y = (int32_t)role_places[i].origin.y;
    snap.entries[i].valid = 1;
  }
  AcquireSRWLockExclusive(&role_places_lock);
  role_places_pending = snap;
  ReleaseSRWLockExclusive(&role_places_lock);
}

static void roles_begin(void) {
  if (embed_mode || win_is_embedded_dll() || looked_at_run() || window_run()) return;
  const WCHAR *id = app_id();
  if (!*id || *id == L'.' || wcspbrk(id, L"\\/:")) return;
  unsigned char hash[32];
  mb_sha256_2(NULL, 0, (const unsigned char *)id, wcslen(id) * sizeof *id, hash);
  const WCHAR *root = data_root();
  if (!*root || wcslen(root) + 80 >= MAX_PATH) return;
  // Keep app identities apart even with an explicit shared data directory.
  WCHAR hex[65];
  for (int i = 0; i < 32; i++) {
    hex[2 * i] = L"0123456789abcdef"[hash[i] >> 4];
    hex[2 * i + 1] = L"0123456789abcdef"[hash[i] & 15];
  }
  hex[64] = 0;
  swprintf(role_dir, MAX_PATH, L"%ls\\", root);
  swprintf(role_path, MAX_PATH, L"%lswindow-sizes-%ls", role_dir, hex);
  role_places_path[0] = 0;
  if (wcslen(root) + 82 < MAX_PATH)
    swprintf(role_places_path, MAX_PATH, L"%lswindow-places-%ls", role_dir, hex);
  HANDLE f = CreateFileW(role_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                         FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (f != INVALID_HANDLE_VALUE) {
    LARGE_INTEGER len;
    MbRoleSizes file;
    DWORD n;
    if (GetFileSizeEx(f, &len) && len.QuadPart == (LONGLONG)sizeof file &&
        ReadFile(f, &file, (DWORD)sizeof file, &n, NULL) && n == sizeof file)
      mb_role_load(&roles_kept, &file);
    CloseHandle(f);
  }
  memset(role_places, 0, sizeof role_places);
  HANDLE pf = role_places_path[0]
                  ? CreateFileW(role_places_path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, NULL,
                                OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, NULL)
                  : INVALID_HANDLE_VALUE;
  if (pf != INVALID_HANDLE_VALUE) {
    LARGE_INTEGER len;
    MbWinRolePlaces pfile, loaded;
    DWORD n;
    if (GetFileSizeEx(pf, &len) && len.QuadPart == (LONGLONG)sizeof pfile &&
        ReadFile(pf, &pfile, (DWORD)sizeof pfile, &n, NULL) && n == sizeof pfile &&
        role_places_load(&loaded, &pfile)) {
      for (int i = 0; i < 16; i++) {
        if (!mb_role_set(&roles_kept.sizes[i])) continue;
        for (int j = 0; j < 16; j++) {
          if (loaded.entries[j].valid == 1 &&
              !memcmp(roles_kept.sizes[i].key, loaded.entries[j].key, sizeof roles_kept.sizes[i].key)) {
            role_places[i].origin.x = loaded.entries[j].x;
            role_places[i].origin.y = loaded.entries[j].y;
            role_places[i].valid = 1;
            break;
          }
        }
      }
    }
    CloseHandle(pf);
  }
  role_places_snapshot();
}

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
  role_places_snapshot();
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
      HMONITOR pt_mon = MonitorFromPoint(origin, MONITOR_DEFAULTTONEAREST);
      double est_scale = pt_mon ? monitor_scale(pt_mon) : 1.0;
      if (est_scale < 1.0) est_scale = 1.0;
      RECT est = {origin.x, origin.y, origin.x + (LONG)lround(size.w * est_scale),
                  origin.y + (LONG)lround(size.h * est_scale)};
      mon = MonitorFromRect(&est, MONITOR_DEFAULTTONEAREST);
    }
  }
  MONITORINFO mi = {0};
  mi.cbSize = sizeof mi;
  if (!GetMonitorInfoW(mon, &mi)) return;
  double scale = monitor_scale(mon);
  role_fit(w, size, (UINT)lround(scale * 96), mi.rcWork, origin, same ? (int)lround(28 * scale) : 0, x, y, cx, cy);
}
#endif
