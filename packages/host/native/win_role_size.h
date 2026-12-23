// The secondary windows of a standalone Windows app. Included by win_app.c and the HWND regression.
#ifndef MB_WIN_ROLE_SIZE_H
#define MB_WIN_ROLE_SIZE_H
#include <limits.h>
#include <stdlib.h>
#include "keep_stage.h"
#include "role_size.h"
#include "window_place.h"

// The window's size for a client area of `r` (pixels, at `dpi`): the system's frame around it; an inset window's
// without its title bar and its top border, which its client area takes (WM_NCCALCSIZE)
static void window_for_client_top(RECT *r, UINT dpi, int inset, int top_px) {
  LONG top = r->top;
  AdjustWindowRectExForDpi(r, WS_OVERLAPPEDWINDOW, FALSE, 0, dpi ? dpi : 96);
  if (inset) r->top = top - (top_px > 0 ? top_px : 0);
}

static void window_for_client(RECT *r, UINT dpi, int inset) {
  window_for_client_top(r, dpi, inset, 0);
}

static int win_normal_top_inset(const WinSlot *w) {
  if (!w->inset || w->clear) return 0;
  return w->top_inset_px > 0 ? w->top_inset_px : w->normal_top_inset_px;
}

static WCHAR role_path[MAX_PATH], role_places_path[MAX_PATH], role_dir[MAX_PATH];
static LONG role_stage_seq = 0;

// window-places-<hash>: each kept role's frame, its top-left and (places-v2) its size in pixels as it was, so which
// monitor it was on is told by its own frame after a restart too (window_place.h saved_was). A places-v1 file (the
// top-left alone) is still read.
typedef struct {
  unsigned char key[32];
  int32_t x, y;
  int32_t valid;
} MbWinRolePlaceEntryV1;

typedef struct {
  MbWinRolePlaceEntryV1 entries[16];
  unsigned char digest[32];
} MbWinRolePlacesV1;

typedef struct {
  unsigned char key[32];
  int32_t x, y;
  int32_t valid;
  int32_t fw, fh;  // the frame's size (pixels); 0: not known (read from places-v1)
} MbWinRolePlaceEntry;

typedef struct {
  MbWinRolePlaceEntry entries[16];
  unsigned char digest[32];
} MbWinRolePlaces;

static SRWLOCK role_places_lock = SRWLOCK_INIT;
static MbWinRolePlaces role_places_pending;

static void role_places_seal(MbWinRolePlaces *p) {
  mb_sha256_2((const unsigned char *)"places-v2", 9, (const unsigned char *)p->entries, sizeof p->entries,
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

// A window-places file's `len` bytes as places-v2 (places-v1 read too, its frames' sizes 0): 0 where it is neither.
static int role_places_parse(const void *data, size_t len, MbWinRolePlaces *out) {
  memset(out, 0, sizeof *out);
  if (len == sizeof(MbWinRolePlaces)) {
    MbWinRolePlaces file;
    memcpy(&file, data, sizeof file);
    return role_places_load(out, &file);
  }
  if (len != sizeof(MbWinRolePlacesV1)) return 0;
  MbWinRolePlacesV1 old;
  memcpy(&old, data, sizeof old);
  unsigned char digest[32];
  mb_sha256_2((const unsigned char *)"places-v1", 9, (const unsigned char *)old.entries, sizeof old.entries, digest);
  if (memcmp(digest, old.digest, sizeof digest)) return 0;
  for (int i = 0; i < 16; i++) {
    memcpy(out->entries[i].key, old.entries[i].key, sizeof out->entries[i].key);
    out->entries[i].x = old.entries[i].x;
    out->entries[i].y = old.entries[i].y;
    out->entries[i].valid = old.entries[i].valid;
  }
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

// Screen positions (screen coordinates) of the last 16 ordinary secondary windows, persisted in window-places-<hash>;
// with this run's, the frame as it was too (on its own monitor, at its scale: which monitor it was on, window_place.h).
static struct {
  POINT origin;
  RECT frame;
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
    RECT f = role_places[i].frame;
    if (f.right > f.left && f.bottom > f.top) {
      snap.entries[i].fw = (int32_t)(f.right - f.left);
      snap.entries[i].fh = (int32_t)(f.bottom - f.top);
    }
  }
  AcquireSRWLockExclusive(&role_places_lock);
  role_places_pending = snap;
  ReleaseSRWLockExclusive(&role_places_lock);
}

// The places read (role_places_parse) put beside the sizes kept, by role: each one's top-left, and its frame where its
// size was kept with it.
static void role_places_take(const MbWinRolePlaces *loaded) {
  for (int i = 0; i < 16; i++) {
    if (!mb_role_set(&roles_kept.sizes[i])) continue;
    for (int j = 0; j < 16; j++) {
      const MbWinRolePlaceEntry *e = &loaded->entries[j];
      if (e->valid != 1 || memcmp(roles_kept.sizes[i].key, e->key, sizeof roles_kept.sizes[i].key)) continue;
      role_places[i].origin.x = e->x;
      role_places[i].origin.y = e->y;
      memset(&role_places[i].frame, 0, sizeof role_places[i].frame);
      if (e->fw > 0 && e->fh > 0) {
        RECT f = {e->x, e->y, e->x + e->fw, e->y + e->fh};
        role_places[i].frame = f;
      }
      role_places[i].valid = 1;
      break;
    }
  }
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
    DWORD n = 0;
    if (GetFileSizeEx(pf, &len) && len.QuadPart <= (LONGLONG)sizeof pfile &&
        ReadFile(pf, &pfile, (DWORD)len.QuadPart, &n, NULL) && (LONGLONG)n == len.QuadPart &&
        role_places_parse(&pfile, (size_t)n, &loaded))
      role_places_take(&loaded);
    CloseHandle(pf);
  }
  role_places_snapshot();
}

// The normal frame of `w` (pixels, screen coordinates) and its client size in points at its scale.
static int role_normal_frame(const WinSlot *w, MbRoleSize *size, POINT *origin, RECT *frame_out) {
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
  if (!w->clear) window_for_client_top(&frame, dpi, w->inset, win_normal_top_inset(w));
  *size = w->size_role;
  size->w = MulDiv(r.right - r.left - (frame.right - frame.left), 96, (int)dpi);
  size->h = MulDiv(r.bottom - r.top - (frame.bottom - frame.top), 96, (int)dpi);
  origin->x = r.left, origin->y = r.top;
  if (frame_out) *frame_out = r;
  return mb_role_valid(size->w, size->h);
}

static int role_normal(const WinSlot *w, MbRoleSize *size, POINT *origin) {
  return role_normal_frame(w, size, origin, NULL);
}

static void role_keep(const WinSlot *w, int quitting) {
  if (!w->h || w->closing || !mb_role_set(&w->size_role)) return;
  const WinSlot *same = role_same(w);
  if (same && (!quitting || same->opened > w->opened)) return;
  MbRoleSize size;
  POINT origin;
  RECT frame;
  if (!role_normal_frame(w, &size, &origin, &frame)) return;
  int at = mb_role_keep(&roles_kept, &size);
  if (at < 0) return;
  memmove(role_places + 1, role_places, (size_t)at * sizeof role_places[0]);
  role_places[0].origin = origin;
  role_places[0].frame = frame;
  role_places[0].valid = 1;
  role_places_snapshot();
  roles_changed = 1;
  if (!quitting) role_save(0);
}

static void roles_on_quit(void) {
  for (int k = 1; k < MB_WINS; k++) role_keep(&win_slots[k], 1);
  role_save(1);
}

// The slot's minimum (points) held to `work` at `dpi`, its frame included: CreateWindowEx applies it via
// WM_GETMINMAXINFO, so it and the size placement holds the window to stay inside the same monitor.
static void win_hold_least(WinSlot *w, UINT dpi, RECT work, int framed) {
  double scale = dpi / 96.0;
  RECT frame = {0};
  if (framed) window_for_client_top(&frame, dpi, w->inset, win_normal_top_inset(w));
  w->min_w = mb_place_hold_least(w->min_w, (double)(work.right - work.left), (double)(frame.right - frame.left), scale);
  w->min_h = mb_place_hold_least(w->min_h, (double)(work.bottom - work.top), (double)(frame.bottom - frame.top), scale);
}

static void role_fit(WinSlot *w, MbRoleSize size, UINT dpi, RECT work, POINT origin, int step,
                     int *x, int *y, int *cx, int *cy) {
  double scale = dpi / 96.0;
  RECT frame = {0};
  if (!w->clear) window_for_client_top(&frame, dpi, w->inset, win_normal_top_inset(w));
  int dw = frame.right - frame.left, dh = frame.bottom - frame.top;
  int width = work.right - work.left, height = work.bottom - work.top;
  win_hold_least(w, dpi, work, !w->clear);
  *cx = (int)fmin(lround(fmax(size.w, w->min_w) * scale) + dw, width);
  *cy = (int)fmin(lround(fmax(size.h, w->min_h) * scale) + dh, height);
  *x = (int)fmax(work.left, fmin(origin.x + step, work.right - *cx));
  *y = (int)fmax(work.top, fmin(origin.y + step, work.bottom - *cy));
}

static MbPlaceRect role_place_rect(RECT r) {
  MbPlaceRect p = {(double)r.left, (double)r.top, (double)(r.right - r.left), (double)(r.bottom - r.top)};
  return p;
}

// A window's frame (pixels) centred in `work` (of the monitor `bounds`) at `dpi`: `cw` x `ch` points of client area
// framed as the window's (0: `now`, its frame as it is), its size and minimum (WM_GETMINMAXINFO's, framed as that
// frames it) held to the work area (window_place.h): never past it, never onto a neighbour.
static RECT win_fit_rect(WinSlot *w, UINT dpi, RECT bounds, RECT work, double cw, double ch, RECT now) {
  if (!dpi) dpi = 96;
  double k = dpi / 96.0;
  RECT want = now;
  if (cw > 0 && ch > 0) {
    want.left = want.top = 0;
    want.right = (LONG)lround(cw * k), want.bottom = (LONG)lround(ch * k);
    window_for_client_top(&want, dpi, w->inset, win_normal_top_inset(w));
  }
  win_hold_least(w, dpi, work, 1);
  RECT least = {0, 0, (LONG)lround(w->min_w * k), (LONG)lround(w->min_h * k)};
  window_for_client_top(&least, dpi, w->inset, win_normal_top_inset(w));
  MbPlaceIn in = {0};
  in.bounds = role_place_rect(bounds);
  in.work = role_place_rect(work);
  in.want_w = (double)(want.right - want.left), in.want_h = (double)(want.bottom - want.top);
  in.least_w = w->min_w > 0 ? (double)(least.right - least.left) : 0.0;
  in.least_h = w->min_h > 0 ? (double)(least.bottom - least.top) : 0.0;
  MbPlaceRect at;
  mb_place_window(&in, &at);
  RECT r = {(LONG)lround(at.x), (LONG)lround(at.y), (LONG)lround(at.x + at.w), (LONG)lround(at.y + at.h)};
  return r;
}

// `w` centred on `mon` (NULL: the monitor it is on) at that monitor's scale, its size held to its work area
// (win_fit_rect): placed and sized at once, the monitor never picked again by a frame grown past it. 0 where the
// monitor is gone.
static int win_fit_center(WinSlot *w, HMONITOR mon, double cw, double ch) {
  if (!w->h) return 0;
  if (!mon) mon = MonitorFromWindow(w->h, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {0};
  mi.cbSize = sizeof mi;
  RECT now = {0, 0, 0, 0};
  if (!mon || !GetMonitorInfoW(mon, &mi) || !GetWindowRect(w->h, &now)) return 0;
  RECT r = win_fit_rect(w, (UINT)lround(monitor_scale(mon) * 96), mi.rcMonitor, mi.rcWork, cw, ch, now);
  return SetWindowPos(w->h, NULL, r.left, r.top, r.right - r.left, r.bottom - r.top,
                      SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED) != 0;
}

// The newest live window of `slot`'s role on `mon`: the one a new window of the role cascades from (one on another
// monitor lends only its size: role_same).
static const WinSlot *role_same_on(const WinSlot *slot, HMONITOR mon) {
  const WinSlot *same = NULL;
  for (int k = 1; k < MB_WINS; k++) {
    const WinSlot *other = &win_slots[k];
    if (!other->h || other == slot || other->closing || !mb_role_same(&slot->size_role, &other->size_role)) continue;
    if (same && other->opened <= same->opened) continue;
    if (MonitorFromWindow(other->h, MONITOR_DEFAULTTONEAREST) == mon) same = other;
  }
  return same;
}

// Loads a role's saved logical size (when present) and saved frame (places-v2 exact rect, or places-v1 estimated at
// the monitor scale of the saved origin). Returns 1 when a valid saved origin/frame is available, 0 otherwise.
static int role_saved_entry(const WinSlot *w, MbRoleSize *out_size, POINT *out_origin, RECT *out_was) {
  if (!w || !mb_role_set(&w->size_role) || role_same(w)) return 0;
  int at = mb_role_index(&roles_kept, &w->size_role);
  if (at < 0) return 0;
  MbRoleSize size = roles_kept.sizes[at];
  if (out_size) *out_size = size;
  if (!role_places[at].valid) return 0;
  POINT origin = role_places[at].origin;
  RECT was = role_places[at].frame;
  if (was.right <= was.left || was.bottom <= was.top) {
    // (kept by an earlier run, its origin alone: its frame as it was estimated at the scale of where it was)
    HMONITOR pt_mon = MonitorFromPoint(origin, MONITOR_DEFAULTTONEAREST);
    double est_scale = pt_mon ? monitor_scale(pt_mon) : 1.0;
    if (est_scale < 1.0) est_scale = 1.0;
    // (its client area at that scale, framed as the system frames it there)
    RECT client = {0, 0, (LONG)lround(size.w * est_scale), (LONG)lround(size.h * est_scale)};
    if (!w->clear) window_for_client_top(&client, (UINT)lround(est_scale * 96), w->inset, win_normal_top_inset(w));
    RECT est = {origin.x, origin.y, origin.x + (client.right - client.left), origin.y + (client.bottom - client.top)};
    was = est;
  }
  if (out_origin) *out_origin = origin;
  if (out_was) *out_was = was;
  return 1;
}

static inline int role_can_restore_screen(const WinSlot *w, int at_cursor, int restore_screen) {
  return w && !w->clear && !at_cursor && restore_screen && mb_role_set(&w->size_role) && !role_same(w);
}

static inline int role_pick_saved_screen_from(const WinSlot *w, int at_cursor, int restore_screen,
                                              const MbPlaceRect *bounds, const MbPlaceRect *works, int n,
                                              int default_idx, int *out_saved_matched) {
  if (out_saved_matched) *out_saved_matched = 0;
  if (!role_can_restore_screen(w, at_cursor, restore_screen) || !bounds || n <= 0) return default_idx;
  MbRoleSize size;
  POINT origin;
  RECT was;
  if (!role_saved_entry(w, &size, &origin, &was)) return default_idx;
  return mb_place_pick_secondary_screen(at_cursor, restore_screen, 0, 1, role_place_rect(was),
                                        bounds, works, n, default_idx, out_saved_matched);
}

typedef struct {
  HMONITOR *mons;
  MbPlaceRect *bounds;
  MbPlaceRect *works;
  int count, cap, oom, failed;
} MbWinMonList;

static BOOL CALLBACK role_collect_mon_cb(HMONITOR mon, HDC hdc, LPRECT clip, LPARAM data) {
  (void)hdc, (void)clip;
  MbWinMonList *list = (MbWinMonList *)data;
  MONITORINFO mi = {0};
  mi.cbSize = sizeof mi;
  if (!GetMonitorInfoW(mon, &mi)) {
    list->failed = 1;
    return FALSE;
  }
  if (list->count >= list->cap) {
    if (list->cap > INT_MAX / 2) { list->oom = 1; return FALSE; }
    int ncap = list->cap ? list->cap * 2 : 16;
    HMONITOR *nm = (HMONITOR *)realloc(list->mons, (size_t)ncap * sizeof *nm);
    if (!nm) { list->oom = 1; return FALSE; }
    list->mons = nm;
    MbPlaceRect *nb = (MbPlaceRect *)realloc(list->bounds, (size_t)ncap * sizeof *nb);
    if (!nb) { list->oom = 1; return FALSE; }
    list->bounds = nb;
    MbPlaceRect *nw = (MbPlaceRect *)realloc(list->works, (size_t)ncap * sizeof *nw);
    if (!nw) { list->oom = 1; return FALSE; }
    list->works = nw;
    list->cap = ncap;
  }
  list->mons[list->count] = mon;
  list->bounds[list->count] = role_place_rect(mi.rcMonitor);
  list->works[list->count] = role_place_rect(mi.rcWork);
  list->count++;
  return TRUE;
}

static HMONITOR role_restore_monitor(const WinSlot *w, int at_cursor, int restore_screen) {
  if (!role_can_restore_screen(w, at_cursor, restore_screen)) return NULL;
  if (!role_saved_entry(w, NULL, NULL, NULL)) return NULL;
  MbWinMonList list = {0};
  BOOL enum_ok = EnumDisplayMonitors(NULL, NULL, role_collect_mon_cb, (LPARAM)&list);
  HMONITOR picked = NULL;
  if (enum_ok && !list.oom && !list.failed && list.count > 0) {
    int matched = 0;
    int idx = role_pick_saved_screen_from(w, at_cursor, restore_screen, list.bounds, list.works, list.count, -1,
                                          &matched);
    if (matched && idx >= 0 && idx < list.count) picked = list.mons[idx];
  }
  free(list.mons);
  free(list.bounds);
  free(list.works);
  return picked;
}

// Where a window of a role opens on `mon` (the monitor of `anchor`, the window the app acts from, else the pointer's):
// the size of the newest of the role (wherever it is), else the role's kept size; the place cascaded from one of the
// role on `mon`, else the kept place where its centre is on `mon` (or `saved_matched` is non-zero), else cascaded
// from `anchor` there, else centred in `mon`'s work area (window_place.h). 0, nothing set, where the window has no
// role or none is kept.
static int role_kept_ex(WinSlot *w, HMONITOR mon, HWND anchor, double anchor_step, int saved_matched,
                        int *x, int *y, int *cx, int *cy) {
  if (!mb_role_set(&w->size_role)) return 0;
  const WinSlot *same = role_same(w);
  MbRoleSize size;
  POINT origin = {*x, *y};
  RECT was = {0, 0, 0, 0};
  int has_saved = 0;
  if (same) {
    if (!role_normal(same, &size, &origin)) return 0;
  } else {
    int at = mb_role_index(&roles_kept, &w->size_role);
    if (at < 0) return 0;
    size = roles_kept.sizes[at];
    has_saved = role_saved_entry(w, &size, &origin, &was);
  }
  if (!mon) mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi = {0};
  mi.cbSize = sizeof mi;
  if (!GetMonitorInfoW(mon, &mi)) return 0;
  double scale = monitor_scale(mon);
  role_fit(w, size, (UINT)lround(scale * 96), mi.rcWork, origin, 0, x, y, cx, cy);
  MbPlaceIn in = {0};
  in.bounds = role_place_rect(mi.rcMonitor);
  in.work = role_place_rect(mi.rcWork);
  in.want_w = (double)*cx, in.want_h = (double)*cy;
  // (the least client area, framed at the target's scale: what WM_GETMINMAXINFO would grow it to)
  RECT least = {0, 0, (LONG)lround(w->min_w * scale), (LONG)lround(w->min_h * scale)};
  if (!w->clear) window_for_client_top(&least, (UINT)lround(scale * 96), w->inset, win_normal_top_inset(w));
  in.least_w = w->min_w > 0 ? (double)(least.right - least.left) : 0.0;
  in.least_h = w->min_h > 0 ? (double)(least.bottom - least.top) : 0.0;
  in.same_step = (double)lround(28 * scale);
  in.anchor_step = anchor_step;
  const WinSlot *beside = role_same_on(w, mon);
  MbRoleSize beside_size;
  POINT beside_at;
  if (beside && role_normal(beside, &beside_size, &beside_at)) {
    in.has_same = 1;
    in.same = (MbPlaceRect){(double)beside_at.x, (double)beside_at.y, (double)*cx, (double)*cy};
  }
  in.has_saved = has_saved;
  in.saved = (MbPlaceRect){(double)origin.x, (double)origin.y, (double)*cx, (double)*cy};
  // (which monitor it was on by its own frame, at its own scale: the new size, at this monitor's, can reach another)
  in.saved_was = role_place_rect(was);
  in.saved_matched = (saved_matched && has_saved) ? 1 : 0;
  RECT ar;
  if (anchor && MonitorFromWindow(anchor, MONITOR_DEFAULTTONEAREST) == mon && GetWindowRect(anchor, &ar)) {
    in.has_anchor = 1;
    in.anchor = role_place_rect(ar);
  }
  MbPlaceRect at;
  mb_place_window(&in, &at);
  *x = (int)lround(at.x), *y = (int)lround(at.y);
  *cx = (int)lround(at.w), *cy = (int)lround(at.h);
  return 1;
}

static inline int role_kept(WinSlot *w, HMONITOR mon, HWND anchor, double anchor_step, int *x, int *y, int *cx,
                            int *cy) {
  return role_kept_ex(w, mon, anchor, anchor_step, 0, x, y, cx, cy);
}
#endif
