// Native unit test for Windows desktop zero-copy file pick (`by_path=true`) and OLE drop `"paths"` +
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
#include <shlobj.h>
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
  int top_inset_px;
  int closing;
} WinSlot;
static WinSlot win_slots[MB_WINS];
static HWND hwnd = NULL;

static volatile LONG g_picked_events = 0;
static void mb_app_picked(void) { InterlockedIncrement(&g_picked_events); }

static char *g_last_drop_json = NULL;
static void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen) {
  (void)bytes;
  (void)blen;
  if (channel && strcmp(channel, "invar.drop") == 0 && json) {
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

// Minimal COM IDataObject returning CF_HDROP (DROPFILES HGLOBAL) to exercise dt_enter + dt_drop end-to-end.
typedef struct {
  IDataObject iface;
  WCHAR *const *paths;
  int npaths;
} FakeDropDataObject;

static HRESULT STDMETHODCALLTYPE fdo_qi(IDataObject *t, REFIID riid, void **out) {
  if (IsEqualIID(riid, &IID_IUnknown) || IsEqualIID(riid, &IID_IDataObject)) {
    *out = t;
    return S_OK;
  }
  *out = NULL;
  return E_NOINTERFACE;
}
static ULONG STDMETHODCALLTYPE fdo_ref(IDataObject *t) {
  (void)t;
  return 1;
}
static HRESULT STDMETHODCALLTYPE fdo_query_get_data(IDataObject *t, FORMATETC *fmt) {
  (void)t;
  return (fmt && fmt->cfFormat == CF_HDROP && (fmt->tymed & TYMED_HGLOBAL)) ? S_OK : DV_E_FORMATETC;
}
static HRESULT STDMETHODCALLTYPE fdo_get_data(IDataObject *t, FORMATETC *fmt, STGMEDIUM *m) {
  if (!fmt || !m || fmt->cfFormat != CF_HDROP || !(fmt->tymed & TYMED_HGLOBAL)) return DV_E_FORMATETC;
  FakeDropDataObject *f = (FakeDropDataObject *)t;
  size_t wchars = 1;  // trailing double NUL
  for (int i = 0; i < f->npaths; i++) wchars += wcslen(f->paths[i]) + 1;
  size_t total = sizeof(DROPFILES) + wchars * sizeof(WCHAR);
  HGLOBAL hg = GlobalAlloc(GHND, total);
  if (!hg) return E_OUTOFMEMORY;
  DROPFILES *df = (DROPFILES *)GlobalLock(hg);
  df->pFiles = sizeof(DROPFILES);
  df->fWide = TRUE;
  WCHAR *dst = (WCHAR *)((unsigned char *)df + sizeof(DROPFILES));
  for (int i = 0; i < f->npaths; i++) {
    size_t n = wcslen(f->paths[i]) + 1;
    memcpy(dst, f->paths[i], n * sizeof(WCHAR));
    dst += n;
  }
  *dst = 0;
  GlobalUnlock(hg);
  memset(m, 0, sizeof *m);
  m->tymed = TYMED_HGLOBAL;
  m->hGlobal = hg;
  return S_OK;
}
static HRESULT STDMETHODCALLTYPE fdo_get_data_here(IDataObject *t, FORMATETC *f, STGMEDIUM *m) {
  (void)t; (void)f; (void)m; return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE fdo_canon(IDataObject *t, FORMATETC *in, FORMATETC *out) {
  (void)t; (void)in; (void)out; return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE fdo_set_data(IDataObject *t, FORMATETC *f, STGMEDIUM *m, BOOL rel) {
  (void)t; (void)f; (void)m; (void)rel; return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE fdo_enum_fmt(IDataObject *t, DWORD dir, IEnumFORMATETC **out) {
  (void)t; (void)dir; (void)out; return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE fdo_dadvise(IDataObject *t, FORMATETC *f, DWORD fl, IAdviseSink *s, DWORD *c) {
  (void)t; (void)f; (void)fl; (void)s; (void)c; return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE fdo_dunadvise(IDataObject *t, DWORD c) {
  (void)t; (void)c; return E_NOTIMPL;
}
static HRESULT STDMETHODCALLTYPE fdo_enum_dadvise(IDataObject *t, IEnumSTATDATA **out) {
  (void)t; (void)out; return E_NOTIMPL;
}
static IDataObjectVtbl fake_do_vtbl = {
    .QueryInterface = fdo_qi,
    .AddRef = fdo_ref,
    .Release = fdo_ref,
    .GetData = fdo_get_data,
    .GetDataHere = fdo_get_data_here,
    .QueryGetData = fdo_query_get_data,
    .GetCanonicalFormatEtc = fdo_canon,
    .SetData = fdo_set_data,
    .EnumFormatEtc = fdo_enum_fmt,
    .DAdvise = fdo_dadvise,
    .DUnadvise = fdo_dunadvise,
    .EnumDAdvise = fdo_enum_dadvise,
};

// Way 4 (@hostapi.pick_save_path): a scripted run's path (nothing made there), and an ask's node apart from keeps: its
// answer read after the state, a wake per answer while the keep holds it, none once let go of, freed by whichever of
// the keep and the dialog's thread lets go last; a path too long for MAX_PATH failed, closed.
static volatile LONG g_save_wakes = 0;
static void save_wake(void) { InterlockedIncrement(&g_save_wakes); }

static void test_save_path(const WCHAR *root) {
  WCHAR out[MAX_PATH];
  CHECK(save_ask_scripted(root, L"report.txt", out, MAX_PATH));
  WCHAR want[MAX_PATH];
  _snwprintf(want, MAX_PATH, L"%ls\\report.txt", root);
  want[MAX_PATH - 1] = 0;
  CHECK(wcscmp(out, want) == 0);
  CHECK(GetFileAttributesW(out) == INVALID_FILE_ATTRIBUTES);  // nothing made at it
  CHECK(save_ask_scripted(L"C:\\dl\\", L"a.txt", out, MAX_PATH) && wcscmp(out, L"C:\\dl\\a.txt") == 0);
  CHECK(!save_ask_scripted(L"C:\\dl", L"a.txt", out, 6) && out[0] == 0);
  CHECK(!save_ask_scripted(L"", L"a.txt", out, MAX_PATH));

  // answered while the keep holds it: the path, one wake
  win_save_ask *a = save_ask_new(L"a.txt", save_wake);
  CHECK(a && a->refs == 1 && save_ask_take(a, out, MAX_PATH) == 0);
  InterlockedIncrement(&a->refs);  // (the dialog's thread's)
  LONG wakes = g_save_wakes;
  save_ask_answer(a, 1, L"D:\\Documents\\renamed.txt");
  save_ask_release(a);  // (the thread done)
  CHECK(g_save_wakes == wakes + 1);
  out[0] = 0;
  CHECK(save_ask_take(a, out, MAX_PATH) == 1 && wcscmp(out, L"D:\\Documents\\renamed.txt") == 0);
  CHECK(a->refs == 1);
  save_ask_drop(a);  // freed here

  // called off; failed; a path too long failed, closed
  win_save_ask *b = save_ask_new(L"b.txt", save_wake);
  save_ask_answer(b, 2, NULL);
  CHECK(save_ask_take(b, out, MAX_PATH) == 2);
  save_ask_drop(b);
  WCHAR longp[MAX_PATH + 8];
  for (int i = 0; i < MAX_PATH + 7; i++) longp[i] = L'x';
  longp[MAX_PATH + 7] = 0;
  win_save_ask *c = save_ask_new(L"c.txt", save_wake);
  save_ask_answer(c, 1, longp);
  CHECK(save_ask_take(c, out, MAX_PATH) == -1);
  save_ask_drop(c);

  // let go of while the dialog asks: the thread's reference keeps it, its answer wakes no one, its release frees it
  win_save_ask *d = save_ask_new(L"d.txt", save_wake);
  InterlockedIncrement(&d->refs);
  save_ask_drop(d);
  CHECK(d->refs == 1 && d->ended == 1);
  wakes = g_save_wakes;
  save_ask_answer(d, 1, L"D:\\late.txt");
  CHECK(g_save_wakes == wakes);
  save_ask_release(d);  // freed here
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
  if (getenv("CI")) CHECK(has_sparse == 1);  // NTFS runner MUST cover >1 GiB sparse test

  // 1. Zero-copy desktop pick: by_path=true (2+16+32=50 and 2+32=34) MUST NOT call files_read()
  //    and MUST emit "0\t<size>\t<abs_path>" via mb_host_pick_info (even for >1 GiB sparse file!).
  WCHAR canned[MAX_PATH * 5];
  if (has_sparse) {
    _snwprintf(canned, MAX_PATH * 5, L"%ls|%ls|%ls|%ls", small_p, sparse_p, sub_dir, missing_p);
  } else {
    _snwprintf(canned, MAX_PATH * 5, L"%ls|%ls|%ls", small_p, sub_dir, missing_p);
  }
  canned[MAX_PATH * 5 - 1] = 0;
  CHECK(SetEnvironmentVariableW(L"INVAR_PICK_FILES", canned));

  LONG reads_before = InterlockedCompareExchange(&win_files_read_calls, 0, 0);
  int32_t zc_kinds[2] = {2 + 16 + 32, 2 + 32};
  for (int k = 0; k < 2; k++) {
    int32_t pid = mb_host_pick_start(zc_kinds[k]);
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
  }
  CHECK(InterlockedCompareExchange(&win_files_read_calls, 0, 0) == reads_before);

  // 2. by_path=false — BOTH hold=true (2+16=18) AND hold=false (2): backward-compatible whole-file
  //    read into bytes, empty pk_info, >1 GiB skipped (protects existing hold=true desktop callers).
  int32_t whole_kinds[2] = {2 + 16, 2};
  for (int k = 0; k < 2; k++) {
    int32_t pid2 = mb_host_pick_start(whole_kinds[k]);
    CHECK(pid2 > 0);
    wait_pick_done(pid2);
    CHECK(mb_host_pick_state(pid2) == 1);
    CHECK(mb_host_pick_count(pid2) == 1);
    moonbit_string_t i2_0 = mb_host_pick_info(pid2, 0);
    moonbit_bytes_t b2_0 = mb_host_pick_bytes(pid2, 0);
    CHECK(mb_str_len(i2_0) == 0);
    CHECK(mb_bytes_len(b2_0) == 19 && memcmp(b2_0, "hello-win-zero-copy", 19) == 0);
    mb_host_pick_end(pid2);
  }

  // 3. End-to-end WinDropTarget (dt_enter + dt_drop) with real CF_HDROP IDataObject:
  //    emits metadata-only `"paths"` JSON with ZERO files_read() calls; forget_dropped reclaims slot.
  WCHAR *drop_list[2] = {small_p, sub_dir};
  LONG reads_before_drop = InterlockedCompareExchange(&win_files_read_calls, 0, 0);
  LONG before_events = InterlockedCompareExchange(&g_picked_events, 0, 0);
  win_slots[0].h = NULL;
  win_slots[0].scale = 2.0;
  win_slots[0].top_inset_px = 2;
  POINTL inset_point = {50, 42};
  double drop_x, drop_y;
  drop_at(0, inset_point, &drop_x, &drop_y);
  CHECK(drop_x == 25.0 && drop_y == 20.0);
  win_slots[0].top_inset_px = 0;
  WinDropTarget *dt = &drop_targets[0];
  dt->iface.lpVtbl = &drop_vtbl;
  dt->wid = 0;
  dt->has_files = 0;
  FakeDropDataObject fdo = { .iface = { .lpVtbl = &fake_do_vtbl }, .paths = drop_list, .npaths = 2 };
  POINTL pt = {50, 100};
  DWORD eff = 0;
  CHECK(dt_enter(&dt->iface, &fdo.iface, 0, pt, &eff) == S_OK && eff == DROPEFFECT_COPY && dt->has_files == 1);
  free(g_last_drop_json);
  g_last_drop_json = NULL;
  CHECK(dt_drop(&dt->iface, &fdo.iface, 0, pt, &eff) == S_OK && eff == DROPEFFECT_COPY && dt->has_files == 0);
  CHECK(g_last_drop_json != NULL);
  int32_t dt_pid = 0;
  if (g_last_drop_json) {
    const char *p = g_last_drop_json;
    jv root_j;
    CHECK(jparse(&p, &root_j, 0) && root_j.kind == 'o');
    const jv *pick_j = jget(&root_j, "pick");
    const jv *x_j = jget(&root_j, "x"), *y_j = jget(&root_j, "y");
    CHECK(pick_j && pick_j->kind == 'n' && (dt_pid = atoi(pick_j->s)) > 0);
    CHECK(x_j && x_j->kind == 'n' && strcmp(x_j->s, "25.0") == 0);
    CHECK(y_j && y_j->kind == 'n' && strcmp(y_j->s, "50.0") == 0);
    const jv *paths_j = jget(&root_j, "paths");
    CHECK(paths_j && paths_j->kind == 'a' && paths_j->n == 2);
    if (paths_j && paths_j->kind == 'a' && paths_j->n == 2) {
      const jv *e0 = &paths_j->at[0], *e1 = &paths_j->at[1];
      const jv *d0 = jget(e0, "dir"), *s0 = jget(e0, "size"), *p0 = jget(e0, "path");
      const jv *d1 = jget(e1, "dir"), *s1 = jget(e1, "size");
      CHECK(d0 && d0->kind == 'f' && s0 && s0->kind == 'n' && strcmp(s0->s, "19") == 0);
      CHECK(p0 && p0->kind == 's' && strstr(p0->s, "hello.txt") != NULL);
      CHECK(d1 && d1->kind == 't' && s1 && s1->kind == 'n' && strcmp(s1->s, "0") == 0);
    }
    jv_free(&root_j);
  }
  CHECK(dt_pid > 0);
  mb_host_pick_end(dt_pid);
  CHECK(mb_host_pick_state(dt_pid) == -1);
  // Zero files_read() calls and zero worker completions across entire dt_drop + forget_dropped cycle!
  CHECK(InterlockedCompareExchange(&win_files_read_calls, 0, 0) == reads_before_drop);
  CHECK(InterlockedCompareExchange(&g_picked_events, 0, 0) == before_events);

  // 4. Unconsumed lazy_drop slot eviction (> PICK_MOST = 32): never wedges IFileOpenDialog / pick_start.
  int32_t leaked[36];
  for (int iter = 0; iter < 36; iter++) {
    leaked[iter] = drop_pick(drop_list, 2);
    CHECK(leaked[iter] > 0);
  }
  CHECK(mb_host_pick_state(leaked[0]) == -1);  // oldest unconsumed lazy_drop was evicted
  int32_t after_evict = mb_host_pick_start(2 + 32);
  CHECK(after_evict > 0);
  wait_pick_done(after_evict);
  CHECK(mb_host_pick_state(after_evict) == 1);
  mb_host_pick_end(after_evict);
  for (int iter = 0; iter < 36; iter++) mb_host_pick_end(leaked[iter]);
  CHECK(InterlockedCompareExchange(&win_files_read_calls, 0, 0) == reads_before_drop);
  SetEnvironmentVariableW(L"INVAR_PICK_FILES", NULL);

  // 5. Cancellation while reading == 1 (mb_host_pick_end marks cancelled; worker frees slot cleanly).
  win_pick *cp = pick_new();
  CHECK(cp != NULL);
  if (cp) {
    int32_t cpid = cp->id;
    AcquireSRWLockExclusive(&picks_lock);
    cp->by_path = 1;
    cp->reading = 1;
    pick_paths_add(cp, small_p);
    ReleaseSRWLockExclusive(&picks_lock);
    LONG ev_before = InterlockedCompareExchange(&g_picked_events, 0, 0);
    mb_host_pick_end(cpid);
    CHECK(cp->cancelled == 1 && cp->id == cpid);  // deferred until worker exits pick_read
    CHECK(mb_host_pick_state(cpid) == -1);
    pick_read(cp);  // deterministic in-thread completion exercises the cancelled cleanup branch
    CHECK(cp->id == 0 && cp->cancelled == 0 && cp->reading == 0 && cp->files.n == 0);
    CHECK(InterlockedCompareExchange(&g_picked_events, 0, 0) == ev_before);
  }

  // 6. Lazy drop consumed via dropped_pick (mb_host_pick_state triggers background read):
  int32_t lpid = drop_pick(drop_list, 2);
  CHECK(lpid > 0);
  CHECK(mb_host_pick_state(lpid) == 0);  // starts background read on first state query
  wait_pick_done(lpid);
  CHECK(mb_host_pick_state(lpid) == 1);
  CHECK(mb_host_pick_count(lpid) == 3);  // hello.txt, sub/, sub/child.txt
  CHECK(InterlockedCompareExchange(&win_files_read_calls, 0, 0) > reads_before_drop);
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

  // 7. PickKind::Folder (4): ALWAYS returns O(1) directory metadata/path with 0 disk reads across all flag
  //    combinations (4, 4+16, 4+32, 4+16+32), trimming trailing backslash and skipping regular files/missing paths.
  {
    WCHAR sub_trailing[MAX_PATH], missing_dir[MAX_PATH], fcanned[MAX_PATH * 4];
    _snwprintf(sub_trailing, MAX_PATH, L"%ls\\", sub_dir);
    _snwprintf(missing_dir, MAX_PATH, L"%ls\\nope_dir", root);
    _snwprintf(fcanned, MAX_PATH * 4, L"%ls|%ls|%ls", small_p, sub_trailing, missing_dir);
    SetEnvironmentVariableW(L"INVAR_PICK_FILES", fcanned);

    LONG reads_before_fzc = InterlockedCompareExchange(&win_files_read_calls, 0, 0);
    int32_t f_kinds[4] = {4, 4 + 16, 4 + 32, 4 + 16 + 32};
    for (int k = 0; k < 4; k++) {
      int32_t fpid = mb_host_pick_start(f_kinds[k]);
      CHECK(fpid > 0);
      wait_pick_done(fpid);
      CHECK(mb_host_pick_state(fpid) == 1);
      CHECK(mb_host_pick_count(fpid) == 1);
      const WCHAR *fn = (const WCHAR *)mb_host_pick_name(fpid, 0);
      const WCHAR *fi = (const WCHAR *)mb_host_pick_info(fpid, 0);
      moonbit_bytes_t fb = mb_host_pick_bytes(fpid, 0);
      WCHAR want_fi[MAX_PATH + 16];
      _snwprintf(want_fi, MAX_PATH + 16, L"0\t0\t%ls", sub_dir);
      CHECK(wcscmp(fn, L"sub") == 0);
      CHECK(mb_bytes_len(fb) == 0);
      CHECK(wcscmp(fi, want_fi) == 0);
      mb_host_pick_end(fpid);
    }
    CHECK(InterlockedCompareExchange(&win_files_read_calls, 0, 0) == reads_before_fzc);
    SetEnvironmentVariableW(L"INVAR_PICK_FILES", NULL);
  }

  test_save_path(root);

  // Cleanup temp files
  DeleteFileW(small_p);
  DeleteFileW(sparse_p);
  DeleteFileW(child_p);
  RemoveDirectoryW(sub_dir);
  RemoveDirectoryW(root);
  free(g_last_drop_json);

  if (g_failed) return 1;
  printf("win_files_test: ok (has_sparse=%d)\n", has_sparse);
  return 0;
}
