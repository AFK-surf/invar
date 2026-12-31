// Files from outside the app on Windows, as mac_app.m has them: picked through the system's own dialog (pick.pion:
// IFileOpenDialog over the window, on a thread of its own, so the window goes on drawing behind it — zero-copy
// metadata + path when by_path=true (`kind & 32`), or read whole when by_path=false including hold=true), and let go
// on the window from outside (packages/ui/src/drop.pion: the window an OLE drop target, Explorer's files as it holds
// them over it), posting `invar.drop` with `"paths":[{"path","dir","size"}]` queried via metadata only and reading file
// bytes lazily only if the app actually consumes `dropped_pick` / `mb_host_pick_state` (`forget_dropped` /
// `mb_host_pick_end` releases the slot with zero disk reads). Whole-file reads cap at 1 GB; folders let go come with
// their files named by their way down from where they were dropped ("照片/2026/a.jpg"), each folder itself named with
// a "/" at its end and no bytes; the system's hidden files of a folder (Thumbs.db, desktop.ini) left out, as the Mac
// leaves out .DS_Store.
// INVAR_PICK_FILES="<path>|<path>…" answers every ask with those files at once, no dialog (scripted runs).
// Included by win_app.c before win_device.h, whose clipboard reads read files with it (its hwnd, scale above).
#include <ole2.h>
#include "invar_env.h"
#include <shobjidl.h>
#include <stdint.h>

#pragma comment(lib, "uuid.lib")

#define FILE_MOST (1ull << 30)

// ---- files read ----

typedef struct {
  int n, cap;
  WCHAR **names;
  unsigned char **datas;
  size_t *lens;
  WCHAR **infos;
} file_list;

static void files_free(file_list *f) {
  for (int i = 0; i < f->n; i++) {
    free(f->names[i]);
    free(f->datas[i]);
    if (f->infos) free(f->infos[i]);
  }
  free(f->names);
  free(f->datas);
  free(f->lens);
  free(f->infos);
  memset(f, 0, sizeof *f);
}

static int files_push_info(file_list *f, const WCHAR *name, unsigned char *data, size_t len, const WCHAR *info) {
  if (f->n == f->cap) {
    int cap = f->cap ? f->cap * 2 : 8;
    WCHAR **names = (WCHAR **)realloc(f->names, sizeof(WCHAR *) * (size_t)cap);
    if (names) f->names = names;
    unsigned char **datas = (unsigned char **)realloc(f->datas, sizeof(unsigned char *) * (size_t)cap);
    if (datas) f->datas = datas;
    size_t *lens = (size_t *)realloc(f->lens, sizeof(size_t) * (size_t)cap);
    if (lens) f->lens = lens;
    WCHAR **infos = (WCHAR **)realloc(f->infos, sizeof(WCHAR *) * (size_t)cap);
    if (infos) f->infos = infos;
    if (!names || !datas || !lens || !infos) return 0;
    f->cap = cap;
  }
  WCHAR *ndup = _wcsdup(name ? name : L"");
  WCHAR *idup = info ? _wcsdup(info) : NULL;
  if (!ndup || (info && !idup)) {
    free(ndup);
    free(idup);
    return 0;
  }
  f->names[f->n] = ndup;
  f->datas[f->n] = data;
  f->lens[f->n] = len;
  f->infos[f->n] = idup;
  f->n++;
  return 1;
}

static int files_push(file_list *f, const WCHAR *name, unsigned char *data, size_t len) {
  return files_push_info(f, name, data, len, NULL);
}

// Zero-copy metadata-only inspection for by_path=true (`kind & 32`): verifies `path` is a readable
// regular file and records `"0\t<size>\t<path>"` in `infos` with NULL data and 0 bytes read.
static int files_stat_path(file_list *f, const WCHAR *path, const WCHAR *name) {
  if (!path || !*path) return 0;
  DWORD at = GetFileAttributesW(path);
  if (at == INVALID_FILE_ATTRIBUTES || (at & FILE_ATTRIBUTE_DIRECTORY)) return 0;
  HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (h == INVALID_HANDLE_VALUE) return 0;
  BY_HANDLE_FILE_INFORMATION bhfi;
  LARGE_INTEGER size;
  int ok = GetFileInformationByHandle(h, &bhfi) && !(bhfi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
           GetFileSizeEx(h, &size) && size.QuadPart >= 0;
  CloseHandle(h);
  if (!ok) return 0;
  size_t pn = wcslen(path);
  size_t cap = pn + 48;
  WCHAR *info = (WCHAR *)malloc(cap * sizeof(WCHAR));
  if (!info) return 0;
  _snwprintf(info, cap, L"0\t%llu\t%ls", (unsigned long long)size.QuadPart, path);
  info[cap - 1] = 0;
  int pushed = files_push_info(f, name, NULL, 0, info);
  free(info);
  return pushed;
}

static const WCHAR *path_last(const WCHAR *path) {
  const WCHAR *a = wcsrchr(path, L'\\'), *b = wcsrchr(path, L'/');
  const WCHAR *at = a > b ? a : b;
  return at ? at + 1 : path;
}

// Trims redundant trailing slashes from a directory path (preserving bare root `\` or drive root `C:\`).
static WCHAR *win_trim_dir_path(const WCHAR *path) {
  if (!path || !*path) return NULL;
  WCHAR *clean = _wcsdup(path);
  if (!clean) return NULL;
  size_t len = wcslen(clean);
  while (len > 1 && (clean[len - 1] == L'\\' || clean[len - 1] == L'/')) {
    if (len == 3 && clean[1] == L':') break;
    clean[--len] = 0;
  }
  return clean;
}

static int win_is_readable_dir(const WCHAR *path) {
  if (!path || !*path) return 0;
  DWORD at = GetFileAttributesW(path);
  if (at == INVALID_FILE_ATTRIBUTES || !(at & FILE_ATTRIBUTE_DIRECTORY)) return 0;
  HANDLE h = CreateFileW(path, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (h == INVALID_HANDLE_VALUE) return 0;
  CloseHandle(h);
  return 1;
}

// Zero-copy metadata-only directory inspection for PickKind::Folder (`kind & 15 == 4`):
// verifies `path` is a readable directory and records `"0\t0\t<path>"` in `infos` with NULL data and 0 disk reads.
static int files_stat_dir(file_list *f, const WCHAR *raw_path) {
  WCHAR *clean = win_trim_dir_path(raw_path);
  if (!clean) return 0;
  if (!win_is_readable_dir(clean)) {
    free(clean);
    return 0;
  }
  const WCHAR *base = path_last(clean);
  const WCHAR *name = (base && *base) ? base : clean;
  size_t pn = wcslen(clean);
  size_t cap = pn + 16;
  WCHAR *info = (WCHAR *)malloc(cap * sizeof(WCHAR));
  if (!info) {
    free(clean);
    return 0;
  }
  _snwprintf(info, cap, L"0\t0\t%ls", clean);
  info[cap - 1] = 0;
  int pushed = files_push_info(f, name, NULL, 0, info);
  free(info);
  free(clean);
  return pushed;
}

// Monotonic counter of whole-file disk reads (inspected by win_files_test.c to verify zero-copy paths).
static volatile LONG win_files_read_calls = 0;

// the file at `path` read whole, as `name`: 0 where it cannot be (gone, unreadable, over FILE_MOST)
static int files_read(file_list *f, const WCHAR *path, const WCHAR *name) {
  InterlockedIncrement(&win_files_read_calls);
  HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                         FILE_FLAG_SEQUENTIAL_SCAN, NULL);
  if (h == INVALID_HANDLE_VALUE) return 0;
  LARGE_INTEGER size;
  if (!GetFileSizeEx(h, &size) || (unsigned long long)size.QuadPart > FILE_MOST) {
    CloseHandle(h);
    return 0;
  }
  size_t n = (size_t)size.QuadPart, got = 0;
  unsigned char *b = (unsigned char *)malloc(n ? n : 1);
  while (b && got < n) {
    DWORD k = 0, ask = (DWORD)(n - got > (1u << 30) ? (1u << 30) : n - got);
    if (!ReadFile(h, b + got, ask, &k, NULL) || k == 0) break;
    got += k;
  }
  CloseHandle(h);
  if (!b || got != n) {
    free(b);
    return 0;
  }
  if (!files_push(f, name, b, n)) {
    free(b);
    return 0;
  }
  return 1;
}

// the last part of a path (its file's or folder's own name)
// `path` let go: a file read whole; a folder as "name/" and everything in it by its way down ("name/sub/a.jpg")
static void files_dropped(file_list *f, const WCHAR *path, const WCHAR *name, int depth) {
  DWORD at = GetFileAttributesW(path);
  if (at == INVALID_FILE_ATTRIBUTES) return;
  if (!(at & FILE_ATTRIBUTE_DIRECTORY)) {
    files_read(f, path, name);
    return;
  }
  size_t nn = wcslen(name);
  WCHAR *dir = (WCHAR *)calloc(nn + 2, sizeof(WCHAR));
  if (!dir) return;
  wcscpy_s(dir, nn + 2, name);
  dir[nn] = L'/';
  files_push(f, dir, NULL, 0);
  free(dir);
  if (depth > 64) return;
  size_t pn = wcslen(path);
  WCHAR *glob = (WCHAR *)calloc(pn + 3, sizeof(WCHAR));
  if (!glob) return;
  _snwprintf(glob, pn + 3, L"%ls\\*", path);
  WIN32_FIND_DATAW e;
  HANDLE h = FindFirstFileExW(glob, FindExInfoBasic, &e, FindExSearchNameMatch, NULL, FIND_FIRST_EX_LARGE_FETCH);
  free(glob);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    if (!wcscmp(e.cFileName, L".") || !wcscmp(e.cFileName, L"..")) continue;
    // (the system's own, hidden: Thumbs.db, desktop.ini)
    if ((e.dwFileAttributes & FILE_ATTRIBUTE_HIDDEN) && (e.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM)) continue;
    if (e.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;  // (a link elsewhere: not walked into)
    size_t cn = wcslen(e.cFileName);
    WCHAR *child = (WCHAR *)calloc(pn + cn + 2, sizeof(WCHAR));
    WCHAR *child_name = (WCHAR *)calloc(nn + cn + 2, sizeof(WCHAR));
    if (child && child_name) {
      _snwprintf(child, pn + cn + 2, L"%ls\\%ls", path, e.cFileName);
      _snwprintf(child_name, nn + cn + 2, L"%ls/%ls", name, e.cFileName);
      files_dropped(f, child, child_name, depth + 1);
    }
    free(child);
    free(child_name);
  } while (FindNextFileW(h, &e));
  FindClose(h);
}

// ---- picks: the dialog's, the canned ones, and what was let go ----

#define PICK_MOST 32
typedef struct {
  int32_t id;
  uint64_t seq;        // allocation order for oldest-slot eviction
  volatile LONG done;  // 1 once read (by its thread)
  int told;            // told to the app (pick_tell)
  int state;           // 0 asking, 1 files, -1 none (called off, nothing readable)
  int by_path;         // 1: zero-copy metadata + path via pk_info (kind & 32); 0: read whole
  int pick_folder;     // 1: PickKind::Folder (kind == 4)
  int single_pick;     // 1: single-item selection (kind & 64)
  int images_only;     // 1: image filter on Photos/Files (kind & 128)
  int lazy_drop;       // 1: dropped paths stored lazily; reading starts only on mb_host_pick_state()
  int reading;         // 1: worker thread active (must not be freed/reused by main thread)
  int cancelled;       // 1: mb_host_pick_end() called while reading; worker frees slot on finish
  file_list files;
  // what its thread is to do: the dialog of `kind` (1 photos, 2 any files), or these paths (`folders`: walked into)
  int kind, folders;
  WCHAR **paths;
  int npaths;
} win_pick;
static win_pick picks[PICK_MOST];
static SRWLOCK picks_lock = SRWLOCK_INIT;
static int32_t pick_next = 1;
static uint64_t pick_seq = 1;

static void pick_free_paths(win_pick *p) {
  for (int i = 0; i < p->npaths; i++) free(p->paths[i]);
  free(p->paths);
  p->paths = NULL;
  p->npaths = 0;
}

static win_pick *pick_of(int32_t id) {
  for (int i = 0; i < PICK_MOST; i++)
    if (picks[i].id == id && id) return &picks[i];
  return NULL;
}

// A slot for a new ask: prefer an empty slot; else evict the oldest finished non-lazy slot; else evict
// the oldest unconsumed lazy_drop slot (so non-ui hosts ignoring invar.drop cannot wedge the 32-slot pool).
static win_pick *pick_new(void) {
  AcquireSRWLockExclusive(&picks_lock);
  win_pick *p = NULL;
  for (int i = 0; i < PICK_MOST && !p; i++)
    if (!picks[i].id) p = &picks[i];
  if (!p) {
    win_pick *oldest = NULL;
    for (int i = 0; i < PICK_MOST; i++) {
      if (picks[i].told && !picks[i].reading && !picks[i].lazy_drop && (!oldest || picks[i].seq < oldest->seq))
        oldest = &picks[i];
    }
    if (oldest) {
      pick_free_paths(oldest);
      files_free(&oldest->files);
      p = oldest;
    }
  }
  if (!p) {
    win_pick *oldest = NULL;
    for (int i = 0; i < PICK_MOST; i++) {
      if (picks[i].lazy_drop && !picks[i].reading && (!oldest || picks[i].seq < oldest->seq))
        oldest = &picks[i];
    }
    if (oldest) {
      pick_free_paths(oldest);
      files_free(&oldest->files);
      p = oldest;
    }
  }
  if (p) {
    memset(p, 0, sizeof *p);
    p->id = pick_next;
    p->seq = pick_seq++;
    pick_next = (pick_next >= INT32_MAX || pick_next <= 0) ? 1 : (pick_next + 1);
  }
  ReleaseSRWLockExclusive(&picks_lock);
  return p;
}

// its paths read (O(1) stat for folder picks or by_path=1, walked for drops, or whole-file read), then said done
static void pick_read(win_pick *p) {
  file_list f = {0};
  for (int i = 0; i < p->npaths; i++) {
    if (p->pick_folder) {
      files_stat_dir(&f, p->paths[i]);
    } else if (p->folders) {
      files_dropped(&f, p->paths[i], path_last(p->paths[i]), 0);
    } else if (p->by_path) {
      files_stat_path(&f, p->paths[i], path_last(p->paths[i]));
    } else {
      files_read(&f, p->paths[i], path_last(p->paths[i]));
    }
    free(p->paths[i]);
  }
  free(p->paths);
  p->paths = NULL;
  p->npaths = 0;
  AcquireSRWLockExclusive(&picks_lock);
  if (p->cancelled) {
    files_free(&f);
    memset(p, 0, sizeof *p);
    ReleaseSRWLockExclusive(&picks_lock);
    return;
  }
  p->files = f;
  p->state = f.n > 0 ? 1 : -1;
  p->reading = 0;
  InterlockedExchange(&p->done, 1);
  ReleaseSRWLockExclusive(&picks_lock);
  mb_app_picked();
}

static void pick_paths_add(win_pick *p, const WCHAR *path) {
  WCHAR **g = (WCHAR **)realloc(p->paths, sizeof(WCHAR *) * (size_t)(p->npaths + 1));
  if (!g) return;
  p->paths = g;
  p->paths[p->npaths++] = _wcsdup(path);
}

// the system's dialog over the window (its owner, which it keeps from taking input meanwhile), then what was chosen
static DWORD WINAPI pick_thread(void *arg) {
  win_pick *p = (win_pick *)arg;
  if (p->kind) {
    CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    IFileOpenDialog *d = NULL;
    if (SUCCEEDED(CoCreateInstance(&CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileOpenDialog, (void **)&d))) {
      FILEOPENDIALOGOPTIONS o = 0;
      d->lpVtbl->GetOptions(d, &o);
      if (p->kind == 4) {
        d->lpVtbl->SetOptions(d, (o & ~(FOS_ALLOWMULTISELECT | FOS_FILEMUSTEXIST)) | FOS_PICKFOLDERS |
                                     FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST);
      } else {
        FILEOPENDIALOGOPTIONS flags = FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM | FOS_PATHMUSTEXIST;
        if (p->single_pick) o &= ~FOS_ALLOWMULTISELECT;
        else flags |= FOS_ALLOWMULTISELECT;
        d->lpVtbl->SetOptions(d, o | flags);
        if (p->kind == 1 || (p->kind == 2 && p->images_only)) {
          // (the pictures' own kinds, said as their patterns: no words of the app's here)
          static const WCHAR kinds[] = L"*.png;*.jpg;*.jpeg;*.gif;*.webp;*.bmp;*.heic;*.heif;*.tif;*.tiff;*.avif";
          COMDLG_FILTERSPEC spec = {kinds, kinds};
          d->lpVtbl->SetFileTypes(d, 1, &spec);
        }
      }
      if (SUCCEEDED(d->lpVtbl->Show(d, hwnd))) {
        if (p->kind == 4 || p->single_pick) {
          IShellItem *it = NULL;
          PWSTR path = NULL;
          if (SUCCEEDED(d->lpVtbl->GetResult(d, &it)) &&
              SUCCEEDED(it->lpVtbl->GetDisplayName(it, SIGDN_FILESYSPATH, &path))) {
            pick_paths_add(p, path);
            CoTaskMemFree(path);
          }
          if (it) it->lpVtbl->Release(it);
        } else {
          IShellItemArray *items = NULL;
          DWORD n = 0;
          if (SUCCEEDED(d->lpVtbl->GetResults(d, &items)) && SUCCEEDED(items->lpVtbl->GetCount(items, &n))) {
            for (DWORD i = 0; i < n; i++) {
              IShellItem *it = NULL;
              PWSTR path = NULL;
              if (SUCCEEDED(items->lpVtbl->GetItemAt(items, i, &it)) &&
                  SUCCEEDED(it->lpVtbl->GetDisplayName(it, SIGDN_FILESYSPATH, &path))) {
                pick_paths_add(p, path);
                CoTaskMemFree(path);
              }
              if (it) it->lpVtbl->Release(it);
            }
          }
          if (items) items->lpVtbl->Release(items);
        }
      }
      d->lpVtbl->Release(d);
    }
    CoUninitialize();
  }
  pick_read(p);
  return 0;
}

static int32_t pick_begin(win_pick *p) {
  int32_t id = p->id;
  HANDLE t = CreateThread(NULL, 0, pick_thread, p, 0, NULL);
  if (!t) {
    pick_read(p);
    return id;
  }
  CloseHandle(t);
  return id;
}

int32_t mb_host_pick_start(int32_t kind) {
  int by_path = (kind & 32) != 0;  // 32: zero-copy metadata + path via pk_info (16 ignored: whole-file read)
  int single_pick = (kind & 64) != 0;
  int images_only = (kind & 128) != 0;
  kind &= 15;
  if (kind != 1 && kind != 2 && kind != 4) return 0;  // (no camera here)
  win_pick *p = pick_new();
  if (!p) return 0;
  p->by_path = by_path;
  p->pick_folder = (kind == 4);
  p->single_pick = single_pick;
  p->images_only = images_only;
  p->reading = 1;
  const WCHAR *canned = invar_wgetenv(L"INVAR_PICK_FILES");
  if (canned && *canned) {
    WCHAR *all = _wcsdup(canned), *next = NULL;
    for (WCHAR *t = wcstok_s(all, L"|", &next); t; t = wcstok_s(NULL, L"|", &next)) pick_paths_add(p, t);
    free(all);
  } else {
    p->kind = kind;
  }
  return pick_begin(p);
}

// Files let go on the window: paths stored lazily; reading begins ONLY when the app calls
// mb_host_pick_state() (`dropped_pick`). `mb_host_pick_end()` (`forget_dropped`) frees with zero disk reads.
static int32_t drop_pick(WCHAR *const *paths, int n) {
  win_pick *p = pick_new();
  if (!p) return 0;
  AcquireSRWLockExclusive(&picks_lock);
  p->folders = 1;
  p->lazy_drop = 1;
  for (int i = 0; i < n; i++) pick_paths_add(p, paths[i]);
  int32_t id = p->id;
  ReleaseSRWLockExclusive(&picks_lock);
  return id;
}

// the picks read since the app was last told, told it now, between frames (win_app.c's WM_MB_PICKED)
static void pick_tell(mb_outside_fn tell) {
  int32_t ids[PICK_MOST], states[PICK_MOST];
  int n = 0;
  AcquireSRWLockExclusive(&picks_lock);
  for (int i = 0; i < PICK_MOST; i++) {
    win_pick *p = &picks[i];
    if (!p->id || p->told || p->cancelled || p->reading || !InterlockedCompareExchange(&p->done, 1, 1)) continue;
    p->told = 1;
    ids[n] = p->id;
    states[n] = p->state;
    n++;
  }
  ReleaseSRWLockExclusive(&picks_lock);
  for (int i = 0; i < n; i++) {
    if (tell) tell(MB_OUTSIDE_PICK, ids[i], states[i]);
  }
}

int32_t mb_host_pick_state(int32_t pid) {
  win_pick *to_start = NULL;
  int st = -1;
  AcquireSRWLockExclusive(&picks_lock);
  win_pick *p = pick_of(pid);
  if (p && !p->cancelled) {
    if (p->lazy_drop) {
      p->lazy_drop = 0;
      p->reading = 1;
      to_start = p;
      st = 0;
    } else {
      st = !p->told ? 0 : p->state;
    }
  }
  ReleaseSRWLockExclusive(&picks_lock);
  if (to_start) {
    pick_begin(to_start);
    AcquireSRWLockExclusive(&picks_lock);
    p = pick_of(pid);
    st = (!p || p->cancelled) ? -1 : (!p->told ? 0 : p->state);
    ReleaseSRWLockExclusive(&picks_lock);
  }
  return st;
}

int32_t mb_host_pick_count(int32_t pid) {
  AcquireSRWLockExclusive(&picks_lock);
  win_pick *p = pick_of(pid);
  int32_t n = (p && p->told && !p->cancelled) ? p->files.n : 0;
  ReleaseSRWLockExclusive(&picks_lock);
  return n;
}

moonbit_string_t mb_host_pick_name(int32_t pid, int32_t i) {
  AcquireSRWLockExclusive(&picks_lock);
  win_pick *p = pick_of(pid);
  const WCHAR *s = (p && p->told && !p->cancelled && i >= 0 && i < p->files.n && p->files.names[i]) ? p->files.names[i] : L"";
  int n = (int)wcslen(s);
  moonbit_string_t out = moonbit_make_string_raw(n);
  if (n) memcpy(out, s, (size_t)n * sizeof(WCHAR));
  ReleaseSRWLockExclusive(&picks_lock);
  return out;
}

// zero-copy metadata + path ("0\t<size>\t<path>") when started with by_path=true (kind & 32), else ""
moonbit_string_t mb_host_pick_info(int32_t pid, int32_t i) {
  AcquireSRWLockExclusive(&picks_lock);
  win_pick *p = pick_of(pid);
  const WCHAR *s = (p && p->told && !p->cancelled && i >= 0 && i < p->files.n && p->files.infos && p->files.infos[i])
                       ? p->files.infos[i]
                       : L"";
  int n = (int)wcslen(s);
  moonbit_string_t out = moonbit_make_string_raw(n);
  if (n) memcpy(out, s, (size_t)n * sizeof(WCHAR));
  ReleaseSRWLockExclusive(&picks_lock);
  return out;
}

moonbit_bytes_t mb_host_pick_bytes(int32_t pid, int32_t i) {
  AcquireSRWLockExclusive(&picks_lock);
  win_pick *p = pick_of(pid);
  size_t n = (p && p->told && !p->cancelled && i >= 0 && i < p->files.n) ? p->files.lens[i] : 0;
  moonbit_bytes_t b = moonbit_make_bytes((int32_t)n, 0);
  if (n && p->files.datas[i]) memcpy(b, p->files.datas[i], n);
  ReleaseSRWLockExclusive(&picks_lock);
  return b;
}

void mb_host_pick_end(int32_t pid) {
  AcquireSRWLockExclusive(&picks_lock);
  win_pick *p = pick_of(pid);
  if (p) {
    if (p->lazy_drop) {
      pick_free_paths(p);
      files_free(&p->files);
      memset(p, 0, sizeof *p);
    } else if (p->reading) {
      p->cancelled = 1;
    } else {
      pick_free_paths(p);
      files_free(&p->files);
      memset(p, 0, sizeof *p);
    }
  }
  ReleaseSRWLockExclusive(&picks_lock);
}

int mb_host_picked_read(int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len) {
  (void)file;
  (void)start;
  (void)end;
  if (out) *out = NULL;
  if (out_len) *out_len = 0;
  return -1;
}

void mb_host_picked_release(int32_t file) { (void)file; }

// ---- let go on the window ----

// where it is held, posted on `invar.drop` as it moves ({"type":"over","x","y","wid"}, {"type":"left","wid"}), then let
// go, with its metadata-only paths and lazy pick id ({"type":"drop","x","y","pick","paths":[{"path","dir","size"}],"wid"}).
// Each window of the run takes what is let go on it (its own target: drop_targets, its number and whether what is held
// over it has files), where it is said in that window's points and with its number.
static void drop_post(const char *json) { mb_post("invar.drop", json, strlen(json), NULL, 0); }

typedef struct {
  char *buf;
  size_t len, cap;
  int oom;
} win_drop_sb;

static void win_drop_sb_reserve(win_drop_sb *sb, size_t extra) {
  if (sb->oom) return;
  size_t need = sb->len + extra + 1;
  if (need <= sb->cap) return;
  size_t cap = sb->cap ? sb->cap * 2 : 256;
  while (cap < need) cap *= 2;
  char *nb = (char *)realloc(sb->buf, cap);
  if (!nb) {
    sb->oom = 1;
    return;
  }
  sb->buf = nb;
  sb->cap = cap;
}

static void win_drop_sb_puts(win_drop_sb *sb, const char *s) {
  if (!s || sb->oom) return;
  size_t n = strlen(s);
  win_drop_sb_reserve(sb, n);
  if (sb->oom) return;
  memcpy(sb->buf + sb->len, s, n);
  sb->len += n;
  sb->buf[sb->len] = '\0';
}

static void win_drop_sb_put_json_str(win_drop_sb *sb, const char *s) {
  win_drop_sb_puts(sb, "\"");
  for (const unsigned char *p = (const unsigned char *)s; p && *p && !sb->oom; p++) {
    unsigned char c = *p;
    if (c == '"' || c == '\\') {
      char esc[3] = {'\\', (char)c, 0};
      win_drop_sb_puts(sb, esc);
    } else if (c == '\b') win_drop_sb_puts(sb, "\\b");
    else if (c == '\f') win_drop_sb_puts(sb, "\\f");
    else if (c == '\n') win_drop_sb_puts(sb, "\\n");
    else if (c == '\r') win_drop_sb_puts(sb, "\\r");
    else if (c == '\t') win_drop_sb_puts(sb, "\\t");
    else if (c < 0x20) {
      char u[8];
      snprintf(u, sizeof u, "\\u%04x", (unsigned)c);
      win_drop_sb_puts(sb, u);
    } else {
      win_drop_sb_reserve(sb, 1);
      if (!sb->oom) {
        sb->buf[sb->len++] = (char)c;
        sb->buf[sb->len] = '\0';
      }
    }
  }
  win_drop_sb_puts(sb, "\"");
}

// Builds `invar.drop` payload with metadata-only `"paths":[{"path","dir","size"}]` (zero ReadFile).
// Caller owns returned malloc'd UTF-8 JSON string (NULL on OOM).
static char *win_drop_build_json(double x, double y, int pid, int wid, WCHAR *const *paths, int npaths) {
  win_drop_sb sb = {0};
  char head[160];
  snprintf(head, sizeof head, "{\"type\":\"drop\",\"x\":%.1f,\"y\":%.1f,\"pick\":%d,\"paths\":[", x, y, pid);
  win_drop_sb_puts(&sb, head);
  int wrote = 0;
  for (int i = 0; i < npaths && !sb.oom; i++) {
    const WCHAR *wp = paths[i];
    if (!wp || !*wp) continue;
    int u8len = WideCharToMultiByte(CP_UTF8, 0, wp, -1, NULL, 0, NULL, NULL);
    if (u8len <= 1) continue;
    char *u8 = (char *)malloc((size_t)u8len);
    if (!u8) {
      sb.oom = 1;
      break;
    }
    WideCharToMultiByte(CP_UTF8, 0, wp, -1, u8, u8len, NULL, NULL);
    WIN32_FILE_ATTRIBUTE_DATA fad;
    int ok = GetFileAttributesExW(wp, GetFileExInfoStandard, &fad) != 0;
    int is_dir = ok && (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    unsigned long long sz =
        (ok && !is_dir) ? (((unsigned long long)fad.nFileSizeHigh << 32) | (unsigned long long)fad.nFileSizeLow) : 0ULL;
    if (ok && !is_dir && (fad.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) && sz == 0) {
      HANDLE h = CreateFileW(wp, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                             FILE_ATTRIBUTE_NORMAL, NULL);
      if (h != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER lsz;
        if (GetFileSizeEx(h, &lsz) && lsz.QuadPart > 0) sz = (unsigned long long)lsz.QuadPart;
        CloseHandle(h);
      }
    }
    win_drop_sb_puts(&sb, wrote ? ",{\"path\":" : "{\"path\":");
    win_drop_sb_put_json_str(&sb, u8);
    free(u8);
    char tail[96];
    snprintf(tail, sizeof tail, ",\"dir\":%s,\"size\":%llu}", is_dir ? "true" : "false", sz);
    win_drop_sb_puts(&sb, tail);
    wrote++;
  }
  char end[48];
  snprintf(end, sizeof end, "],\"wid\":%d}", wid);
  win_drop_sb_puts(&sb, end);
  if (sb.oom) {
    free(sb.buf);
    return NULL;
  }
  return sb.buf;
}

typedef struct WinDropTarget {
  IDropTarget iface;  // (first: the target COM is given is the window's own)
  int wid;
  int has_files;
} WinDropTarget;
static WinDropTarget drop_targets[MB_WINS];
static WinDropTarget *drop_of(IDropTarget *t) { return CONTAINING_RECORD(t, WinDropTarget, iface); }

static void drop_at(int wid, POINTL pt, double *x, double *y) {
  POINT p = {pt.x, pt.y};
  WinSlot *w = &win_slots[wid];
  if (w->h) ScreenToClient(w->h, &p);
  double k = w->scale > 0 ? w->scale : 1;
  *x = p.x / k;
  *y = (p.y - w->top_inset_px) / k;
}

static FORMATETC drop_files_format = {CF_HDROP, NULL, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};

static HRESULT STDMETHODCALLTYPE dt_query(IDropTarget *t, REFIID riid, void **out) {
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDropTarget)) {
    *out = t;
    return S_OK;
  }
  *out = NULL;
  return E_NOINTERFACE;
}
// (one for the window's life: nothing counted)
static ULONG STDMETHODCALLTYPE dt_ref(IDropTarget *t) {
  (void)t;
  return 1;
}

// Whether window `wid` is being closed (win_app.c op 3): nothing let go on it is the app's, the pointer over it none
// said.
static int drop_closing(int wid) { return wid >= 0 && wid < MB_WINS && win_slots[wid].closing; }

static void dt_over(WinDropTarget *d, POINTL pt, DWORD *effect) {
  *effect = d->has_files && !drop_closing(d->wid) ? DROPEFFECT_COPY : DROPEFFECT_NONE;
  if (*effect == DROPEFFECT_NONE) return;
  double x, y;
  drop_at(d->wid, pt, &x, &y);
  char b[128];
  snprintf(b, sizeof b, "{\"type\":\"over\",\"x\":%.1f,\"y\":%.1f,\"wid\":%d}", x, y, d->wid);
  drop_post(b);
}

static void dt_left(WinDropTarget *d) {
  char b[48];
  snprintf(b, sizeof b, "{\"type\":\"left\",\"wid\":%d}", d->wid);
  drop_post(b);
}

static HRESULT STDMETHODCALLTYPE dt_enter(IDropTarget *t, IDataObject *data, DWORD keys, POINTL pt, DWORD *effect) {
  (void)keys;
  WinDropTarget *d = drop_of(t);
  d->has_files = data && data->lpVtbl->QueryGetData(data, &drop_files_format) == S_OK;
  dt_over(d, pt, effect);
  return S_OK;
}

static HRESULT STDMETHODCALLTYPE dt_move(IDropTarget *t, DWORD keys, POINTL pt, DWORD *effect) {
  (void)keys;
  dt_over(drop_of(t), pt, effect);
  return S_OK;
}

static HRESULT STDMETHODCALLTYPE dt_leave(IDropTarget *t) {
  WinDropTarget *d = drop_of(t);
  if (d->has_files && !drop_closing(d->wid)) dt_left(d);
  d->has_files = 0;
  return S_OK;
}

static HRESULT STDMETHODCALLTYPE dt_drop(IDropTarget *t, IDataObject *data, DWORD keys, POINTL pt, DWORD *effect) {
  (void)keys;
  WinDropTarget *d = drop_of(t);
  *effect = DROPEFFECT_NONE;
  if (drop_closing(d->wid)) {
    d->has_files = 0;
    return S_OK;
  }
  STGMEDIUM m;
  int pid = 0;
  WCHAR **paths = NULL;
  UINT got = 0;
  if (d->has_files && data && data->lpVtbl->GetData(data, &drop_files_format, &m) == S_OK) {
    HDROP h = (HDROP)GlobalLock(m.hGlobal);
    UINT n = h ? DragQueryFileW(h, 0xFFFFFFFF, NULL, 0) : 0;
    paths = (WCHAR **)calloc(n ? n : 1, sizeof(WCHAR *));
    for (UINT i = 0; paths && i < n; i++) {
      UINT len = DragQueryFileW(h, i, NULL, 0);
      WCHAR *p = (WCHAR *)calloc((size_t)len + 1, sizeof(WCHAR));
      if (p && DragQueryFileW(h, i, p, len + 1)) paths[got++] = p;
      else free(p);
    }
    if (h) GlobalUnlock(m.hGlobal);
    ReleaseStgMedium(&m);
    if (got) pid = drop_pick(paths, (int)got);
  }
  d->has_files = 0;
  if (!pid) {
    for (UINT i = 0; i < got; i++) free(paths[i]);
    free(paths);
    dt_left(d);
    return S_OK;
  }
  double x, y;
  drop_at(d->wid, pt, &x, &y);
  char *json = win_drop_build_json(x, y, pid, d->wid, paths, (int)got);
  for (UINT i = 0; i < got; i++) free(paths[i]);
  free(paths);
  if (!json) {
    mb_host_pick_end(pid);
    dt_left(d);
    return S_OK;
  }
  drop_post(json);
  free(json);
  *effect = DROPEFFECT_COPY;
  return S_OK;
}

static IDropTargetVtbl drop_vtbl = {dt_query, dt_ref, dt_ref, dt_enter, dt_move, dt_leave, dt_drop};

// window `wid` takes what is let go on it (OLE's: OleInitialize, before the first), and no longer as it goes (its
// WM_DESTROY: win_closed)
static void drop_start(int wid) {
  if (wid < 0 || wid >= MB_WINS || !win_slots[wid].h) return;
  WinDropTarget *d = &drop_targets[wid];
  d->iface.lpVtbl = &drop_vtbl;
  d->wid = wid;
  d->has_files = 0;
  RegisterDragDrop(win_slots[wid].h, &d->iface);
}
static void drop_stop(int wid) {
  if (wid < 0 || wid >= MB_WINS || !win_slots[wid].h) return;
  RevokeDragDrop(win_slots[wid].h);
  drop_targets[wid].has_files = 0;
}

// A copy-only OLE source. A target can retain the data object past DoDragDrop.
// Each successful GetData gives it a separate block for ReleaseStgMedium.
#include "file_drag_parse.h"
#include <shlobj.h>

typedef struct {
  IDataObject data;
  IDropSource source;
  LONG refs;
  HGLOBAL block;
} WinFileDrag;

static HRESULT STDMETHODCALLTYPE drag_query(IDataObject *data, REFIID iid, void **out) {
  if (!out) return E_POINTER;
  WinFileDrag *drag = CONTAINING_RECORD(data, WinFileDrag, data);
  *out = NULL;
  if (IsEqualIID(iid, &IID_IUnknown) || IsEqualIID(iid, &IID_IDataObject)) *out = data;
  else if (IsEqualIID(iid, &IID_IDropSource)) *out = &drag->source;
  else return E_NOINTERFACE;
  data->lpVtbl->AddRef(data);
  return S_OK;
}
static ULONG STDMETHODCALLTYPE drag_add(IDataObject *data) {
  WinFileDrag *drag = CONTAINING_RECORD(data, WinFileDrag, data);
  return (ULONG)InterlockedIncrement(&drag->refs);
}
static ULONG STDMETHODCALLTYPE drag_release(IDataObject *data) {
  WinFileDrag *drag = CONTAINING_RECORD(data, WinFileDrag, data);
  LONG left = InterlockedDecrement(&drag->refs);
  if (!left) {
    GlobalFree(drag->block);
    free(drag);
  }
  return (ULONG)left;
}
static HRESULT STDMETHODCALLTYPE drag_supports(IDataObject *data, FORMATETC *fmt) {
  (void)data;
  if (!fmt) return E_POINTER;
  if (fmt->cfFormat != CF_HDROP) return DV_E_FORMATETC;
  if (fmt->dwAspect != DVASPECT_CONTENT) return DV_E_DVASPECT;
  if (fmt->lindex != -1) return DV_E_LINDEX;
  if (!(fmt->tymed & TYMED_HGLOBAL)) return DV_E_TYMED;
  return S_OK;
}
static HRESULT STDMETHODCALLTYPE drag_get(IDataObject *data, FORMATETC *fmt, STGMEDIUM *out) {
  if (!out) return E_POINTER;
  ZeroMemory(out, sizeof(*out));
  HRESULT hr = drag_supports(data, fmt);
  if (FAILED(hr)) return hr;
  WinFileDrag *drag = CONTAINING_RECORD(data, WinFileDrag, data);
  out->hGlobal = (HGLOBAL)OleDuplicateData(drag->block, CF_HDROP, GMEM_MOVEABLE);
  if (!out->hGlobal) return E_OUTOFMEMORY;
  out->tymed = TYMED_HGLOBAL;
  return S_OK;
}
static HRESULT STDMETHODCALLTYPE drag_here(IDataObject *data, FORMATETC *fmt, STGMEDIUM *out) {
  (void)data; (void)fmt; (void)out;
  return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE drag_canonical(IDataObject *data, FORMATETC *fmt, FORMATETC *out) {
  (void)data; (void)fmt;
  if (out) out->ptd = NULL;
  return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE drag_set(IDataObject *data, FORMATETC *fmt, STGMEDIUM *in, BOOL release) {
  (void)data; (void)fmt; (void)in; (void)release;
  return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE drag_formats(IDataObject *data, DWORD direction, IEnumFORMATETC **out) {
  (void)data;
  if (!out) return E_POINTER;
  *out = NULL;
  if (direction != DATADIR_GET) return E_NOTIMPL;
  return SHCreateStdEnumFmtEtc(1, &drop_files_format, out);
}
static HRESULT STDMETHODCALLTYPE drag_advise(IDataObject *d, FORMATETC *f, DWORD flags, IAdviseSink *sink, DWORD *id) {
  (void)d; (void)f; (void)flags; (void)sink; (void)id;
  return OLE_E_ADVISENOTSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE drag_unadvise(IDataObject *d, DWORD id) {
  (void)d; (void)id;
  return OLE_E_ADVISENOTSUPPORTED;
}
static HRESULT STDMETHODCALLTYPE drag_advises(IDataObject *d, IEnumSTATDATA **out) {
  (void)d; (void)out;
  return OLE_E_ADVISENOTSUPPORTED;
}
static IDataObjectVtbl drag_data_vtbl = {
    drag_query, drag_add, drag_release, drag_get, drag_here, drag_supports, drag_canonical,
    drag_set, drag_formats, drag_advise, drag_unadvise, drag_advises};

static HRESULT STDMETHODCALLTYPE source_query(IDropSource *s, REFIID iid, void **out) {
  return drag_query(&CONTAINING_RECORD(s, WinFileDrag, source)->data, iid, out);
}
static ULONG STDMETHODCALLTYPE source_add(IDropSource *s) {
  return drag_add(&CONTAINING_RECORD(s, WinFileDrag, source)->data);
}
static ULONG STDMETHODCALLTYPE source_release(IDropSource *s) {
  return drag_release(&CONTAINING_RECORD(s, WinFileDrag, source)->data);
}
static HRESULT STDMETHODCALLTYPE source_continue(IDropSource *s, BOOL escape, DWORD keys) {
  (void)s;
  if (escape) return DRAGDROP_S_CANCEL;
  return (keys & (MK_LBUTTON | MK_RBUTTON)) ? S_OK : DRAGDROP_S_DROP;
}
static HRESULT STDMETHODCALLTYPE source_feedback(IDropSource *s, DWORD effect) {
  (void)s; (void)effect;
  return DRAGDROP_S_USEDEFAULTCURSORS;
}
static IDropSourceVtbl drag_source_vtbl = {source_query, source_add, source_release, source_continue, source_feedback};

static WinFileDrag *win_file_drag(const uint8_t *paths, int32_t len, int32_t count) {
  if (!mb_drag_paths_valid(paths, len, count)) return NULL;
  // UTF-16 needs at most one code unit per UTF-8 byte, plus the extra NUL.
  size_t capacity = (size_t)len + 1;
  if (capacity > (SIZE_MAX - sizeof(DROPFILES)) / sizeof(WCHAR)) return NULL;
  HGLOBAL block = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, sizeof(DROPFILES) + capacity * sizeof(WCHAR));
  if (!block) return NULL;
  DROPFILES *drop = (DROPFILES *)GlobalLock(block);
  size_t used = 0;
  if (drop) {
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    const char *p = (const char *)paths;
    for (int32_t i = 0; i < count; ++i, p += strlen(p) + 1) {
      int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, -1, NULL, 0);
      if (n <= 1 || n > 32768) continue;
      WCHAR *w = (WCHAR *)malloc((size_t)n * sizeof(WCHAR));
      if (!w) { used = 0; break; }
      int ok = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, p, -1, w, n);
      if (ok && ((w[0] == L'\\' && w[1] == L'\\' && wcsncmp(w, L"\\\\.\\", 4) != 0) ||
                 (((w[0] >= L'A' && w[0] <= L'Z') || (w[0] >= L'a' && w[0] <= L'z')) &&
                  w[1] == L':' && (w[2] == L'\\' || w[2] == L'/'))) &&
          GetFileAttributesW(w) != INVALID_FILE_ATTRIBUTES &&
          !mb_drag_append_wide((uint16_t *)(drop + 1), capacity, &used, (const uint16_t *)w, (size_t)n - 1)) {
        free(w);
        used = 0;
        break;
      }
      free(w);
    }
    GlobalUnlock(block);
  }
  WinFileDrag *drag = used ? (WinFileDrag *)calloc(1, sizeof(*drag)) : NULL;
  if (!drag) {
    GlobalFree(block);
    return NULL;
  }
  drag->data.lpVtbl = &drag_data_vtbl;
  drag->source.lpVtbl = &drag_source_vtbl;
  drag->refs = 1;
  drag->block = block;
  return drag;
}

// ---- where to save (keep.pion's way 4, @hostapi.pick_save_path) ----
// Only a path: IFileSaveDialog over the window (FOS_OVERWRITEPROMPT | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR) on a
// thread of its own (an STA), nothing ever made, opened or written at the path picked. Each ask is a node of its own on
// the heap, never in win_app.c's keeps (which realloc moves): two references while the dialog's thread runs (the
// keep's, the thread's), the last let go freeing it; the thread writes the path, then the state (an interlocked store,
// after which the path is read), then wakes the window. A keep let go of first (save_ask_drop) only marks it ended:
// the dialog goes on till the person closes it (a COM dialog is the STA's own, not closed from another thread), and
// its answer is told no one.
#include <shlobj.h>
#include <knownfolders.h>

typedef struct {
  volatile LONG refs;
  volatile LONG state;  // 0 asking, 1 picked, 2 called off, -1 failed
  volatile LONG ended;
  void (*wake)(void);
  WCHAR name[MAX_PATH], path[MAX_PATH];
} win_save_ask;

// a new ask (one reference, the keep's), asking; NULL where there is no memory for it
static win_save_ask *save_ask_new(const WCHAR *name, void (*wake)(void)) {
  win_save_ask *a = (win_save_ask *)calloc(1, sizeof *a);
  if (!a) return NULL;
  a->refs = 1;
  a->wake = wake;
  lstrcpynW(a->name, name ? name : L"", MAX_PATH);
  return a;
}

static void save_ask_release(win_save_ask *a) {
  if (a && InterlockedDecrement(&a->refs) == 0) free(a);
}

// the answer (the path with 1; one too long for MAX_PATH failed, closed), told the window unless the keep was let go of
static void save_ask_answer(win_save_ask *a, LONG state, const WCHAR *path) {
  if (state == 1) {
    size_t n = path ? wcslen(path) : 0;
    if (n == 0 || n >= MAX_PATH) state = -1;
    else memcpy(a->path, path, (n + 1) * sizeof(WCHAR));
  }
  InterlockedExchange(&a->state, state);
  if (!InterlockedCompareExchange(&a->ended, 0, 0) && a->wake) a->wake();
}

// how it stands (0 asking); picked, its path into `out` (`cap` wide chars)
static LONG save_ask_take(win_save_ask *a, WCHAR *out, size_t cap) {
  LONG st = InterlockedCompareExchange(&a->state, 0, 0);
  if (st == 1 && out && cap) lstrcpynW(out, a->path, (int)cap);
  return st;
}

// the keep let go of it: its answer told no one, its reference let go
static void save_ask_drop(win_save_ask *a) {
  if (!a) return;
  InterlockedExchange(&a->ended, 1);
  save_ask_release(a);
}

static DWORD WINAPI save_ask_thread(void *arg) {
  win_save_ask *a = (win_save_ask *)arg;
  LONG st = -1;
  PWSTR got = NULL;
  HRESULT ci = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  IFileSaveDialog *d = NULL;
  if (SUCCEEDED(CoCreateInstance(&CLSID_FileSaveDialog, NULL, CLSCTX_INPROC_SERVER, &IID_IFileSaveDialog, (void **)&d))) {
    FILEOPENDIALOGOPTIONS o = 0;
    d->lpVtbl->GetOptions(d, &o);
    d->lpVtbl->SetOptions(d, o | FOS_OVERWRITEPROMPT | FOS_FORCEFILESYSTEM | FOS_NOCHANGEDIR);
    d->lpVtbl->SetFileName(d, a->name);
    PWSTR dl = NULL;
    if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_Downloads, KF_FLAG_DONT_VERIFY, NULL, &dl))) {
      IShellItem *folder = NULL;
      if (SUCCEEDED(SHCreateItemFromParsingName(dl, NULL, &IID_IShellItem, (void **)&folder))) {
        d->lpVtbl->SetFolder(d, folder);
        folder->lpVtbl->Release(folder);
      }
    }
    if (dl) CoTaskMemFree(dl);
    // (over the window as pick_thread's: the run's first, read as the dialog shows, so an ask made before it was
    // made is still owned by it once it is)
    HRESULT hr = d->lpVtbl->Show(d, hwnd);
    if (SUCCEEDED(hr)) {
      IShellItem *it = NULL;
      if (SUCCEEDED(d->lpVtbl->GetResult(d, &it)) && SUCCEEDED(it->lpVtbl->GetDisplayName(it, SIGDN_FILESYSPATH, &got)))
        st = 1;
      if (it) it->lpVtbl->Release(it);
    } else if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED)) {
      st = 2;
    }
    d->lpVtbl->Release(d);
  }
  save_ask_answer(a, st, got);
  if (got) CoTaskMemFree(got);
  if (SUCCEEDED(ci)) CoUninitialize();
  save_ask_release(a);
  return 0;
}

// the dialog asked on a thread of its own (a second reference, the thread's); 0 where no thread could be made (the
// ask then failed)
static int save_ask_start(win_save_ask *a) {
  InterlockedIncrement(&a->refs);
  HANDLE t = CreateThread(NULL, 0, save_ask_thread, a, 0, NULL);
  if (!t) {
    InterlockedDecrement(&a->refs);
    InterlockedExchange(&a->state, -1);
    return 0;
  }
  CloseHandle(t);
  return 1;
}

// a scripted run's answer (INVAR_DOWNLOADS_DIR): `dir`\`name` into `out` (`cap` wide chars), nothing made there; 0
// where it does not fit
static int save_ask_scripted(const WCHAR *dir, const WCHAR *name, WCHAR *out, size_t cap) {
  if (!dir || !*dir || !name || !*name || !out || cap == 0) return 0;
  size_t dn = wcslen(dir);
  int sep = dir[dn - 1] == L'\\' || dir[dn - 1] == L'/';
  int n = _snwprintf(out, cap, sep ? L"%ls%ls" : L"%ls\\%ls", dir, name);
  if (n < 0 || (size_t)n >= cap) {
    out[0] = 0;
    return 0;
  }
  return 1;
}
