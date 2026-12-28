// Updates on Windows (@hostapi.app_version, update_fetch, update_apply, update_state), as mac_app.m's "Updates": the app keeping
// itself current, as a desktop host app does (electron-updater's NsisUpdater). A newer build the core found
// (`app.update`, its signature checked there: the release's installer, its sha256 and size the signed ones) downloaded
// into the app's own folder (<the app's data folder>\updates: win_life.h data_root, %LOCALAPPDATA%\<its id> unless
// INVAR_DATA_DIR says another), picking up where a cut connection left off (the bytes so
// far kept in `<name>.part`, the rest asked for as a range, a few times over with a growing pause while each try gets
// further), checked against its size and SHA-256, then run as the desktop app's updater ran its installer (`--updated
// /S --force-run`: the Windows installer helper, which ends this app, puts the new one in its place and opens it) as
// this one quits. How it goes the app reads (`update_state`: the phase, how far, what went wrong), told each time it
// changes (MB_OUTSIDE_UPDATE, id 1: 0 while the host works at it, -1 failed). Only a program with a version of its own
// (its resources' FILEVERSION 0.1.<n>: an app's, the Windows build script) updates; a bare one (0) never asks.
// Where the core says a delta from this build (update_fetch's `delta`), that is tried first: downloaded as the installer
// would be (`<name>.delta`), applied to the installed folder's files (update_delta.h) into the release's raw installer
// (`<name less .exe>.raw.exe`: the same program, what it carries stored, not LZMS's), checked against the size and
// SHA-256 the signed words say for it, and run in the installer's place. Anything wrong with it is said on the log and
// the installer downloaded whole as ever. The made installer, kept until another build is asked for, is taken again by
// a later start; the delta goes once it is applied.
// Included by win_app.c after win_life.h (its app_id, and mini_json.h's jparse).
#include <stdarg.h>
#include <shlobj.h>
#include <knownfolders.h>
#include <winhttp.h>
#include <bcrypt.h>
#include "update_delta.h"
#include "invar_env.h"

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "version.lib")

#include "data_root.h"  // mb_install_root_of

enum { MB_OUTSIDE_UPDATE = 7 };

int32_t mb_host_app_version(void) {
  static int version = -1;
  if (version >= 0) return version;
  version = 0;
  if (!*app_id()) return 0;
  // Prefer full decimal `INVAR_BUILD` from embedded `INVAR_ENV` only (avoids 16-bit PE FILEVERSION wrap at 65536
  // without letting an inherited shell `INVAR_BUILD` override the installed binary's real build number).
  const WCHAR *env_build = own_env_get(L"INVAR_BUILD");
  if (env_build && *env_build) {
    wchar_t *end = NULL;
    long long parsed = _wcstoi64(env_build, &end, 10);
    if (end && *end == 0 && parsed > 0 && parsed <= INT32_MAX) {
      version = (int)parsed;
      return version;
    }
  }
  WCHAR self[MAX_PATH * 2];
  GetModuleFileNameW(NULL, self, MAX_PATH * 2);
  DWORD ignored = 0, n = GetFileVersionInfoSizeW(self, &ignored);
  void *info = n ? malloc(n) : NULL;
  VS_FIXEDFILEINFO *fixed = NULL;
  UINT fn = 0;
  if (info && GetFileVersionInfoW(self, 0, n, info) && VerQueryValueW(info, L"\\", (void **)&fixed, &fn) && fixed)
    version = (int)HIWORD(fixed->dwFileVersionLS);  // (0,1,<n>,0)
  free(info);
  return version;
}

static SRWLOCK update_lock = SRWLOCK_INIT;
static char update_phase[16] = "idle";  // idle | downloading | retrying | ready | installing | failed
static int update_percent = -1;
static WCHAR update_error[300];
// the build asked for (its file's name), and once ready, where its installer is, its expected SHA-256, and its folder
static WCHAR update_file[MAX_PATH], update_ready[MAX_PATH * 2], update_ready_dir[MAX_PATH];
static char update_ready_sha256[65];
// the one ready, open since before it was checked (update_hold): nobody can write it, take it away or put another in its
// place till this is closed. NULL: it could not be held so, and is checked again right before it is started
static HANDLE update_held;
static volatile LONG update_working, update_untold;
static volatile LONG update_app_ready, update_health_sent, update_applying_now;
// (an installer started to run the app again as this one quits: @hostapi.relaunch's, win_life.h)
static int update_runs_again(void) { return InterlockedCompareExchange(&update_applying_now, 0, 0) != 0; }
static volatile LONG system_powering_off;
static ULONGLONG system_powering_off_at;

// Contract: every Windows app bundling an updater helper MUST call `mb_host_update_mark_ready()` once its
// core/app initialization completes so the first healthy frame commits update health. A new build that ends before it
// did is rolled back at once (quarantined the second time); one that runs and never says it is well is, after the
// helper's own 300 s. No start is too slow before that: nothing here sets a limit.
void mb_host_update_mark_ready(void) {
  InterlockedExchange(&update_app_ready, 1);
  mb_app_wake();  // (held for the window where it is not made yet: post_app)
}

static void update_mark_powering_off(void) {
  system_powering_off_at = GetTickCount64();
  InterlockedExchange(&system_powering_off, 1);
}

static int update_powering_off_now(void) {
  if (!InterlockedCompareExchange(&system_powering_off, 0, 0)) return 0;
  ULONGLONG at = system_powering_off_at;
  if (at > 0 && (GetTickCount64() - at) >= 30000ULL) {
    InterlockedExchange(&system_powering_off, 0);
    return 0;
  }
  return 1;
}

// (tests see each phase said: win_updater_test.c)
#ifndef UPDATE_SAID
#define UPDATE_SAID(phase)
#endif
// (and stand in for the parts of an apply that take long, or fail)
#ifndef UPDATE_APPLY_SHA256
#define UPDATE_APPLY_SHA256 file_sha256
#endif
#ifndef UPDATE_CREATE_PROCESS
#define UPDATE_CREATE_PROCESS CreateProcessW
#endif
#ifndef UPDATE_CREATE_JOB
#define UPDATE_CREATE_JOB() CreateJobObjectW(NULL, NULL)
#endif
#ifndef UPDATE_HOLD_OPEN
#define UPDATE_HOLD_OPEN(path) \
  CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL)
#endif
#ifndef UPDATE_APPLY_THREAD
#define UPDATE_APPLY_THREAD(work, arg) CreateThread(NULL, 0, work, arg, 0, NULL)
#endif
static void update_say(const char *phase, int percent, const WCHAR *error) {
  UPDATE_SAID(phase);
  AcquireSRWLockExclusive(&update_lock);
  int changed = strcmp(phase, update_phase) != 0 || percent != update_percent;
  lstrcpynA(update_phase, phase, sizeof update_phase);
  update_percent = percent;
  lstrcpynW(update_error, error ? error : L"", 300);
  // (with the phase: an apply that finds it ready takes update_working for itself, never to be let go of here after)
  if (!strcmp(phase, "failed") || !strcmp(phase, "ready")) InterlockedExchange(&update_working, 0);
  ReleaseSRWLockExclusive(&update_lock);
  if (changed) {
    InterlockedExchange(&update_untold, 1);
    mb_app_wake();
  }
}

// what changed told as the next frame begins (draw_frame)
static void update_tell(mb_outside_fn tell) {
  if (!InterlockedExchange(&update_untold, 0)) return;
  AcquireSRWLockShared(&update_lock);
  int failed = !strcmp(update_phase, "failed"), ready = !strcmp(update_phase, "ready");
  ReleaseSRWLockShared(&update_lock);
  if (tell) tell(MB_OUTSIDE_UPDATE, 1, failed ? -1 : ready ? 1 : 0);
}

moonbit_string_t mb_host_update_state(void) {
  if (mb_host_app_version() <= 0) return moonbit_make_string_raw(0);
  char b[900];
  AcquireSRWLockShared(&update_lock);
  size_t o = (size_t)snprintf(b, sizeof b, "{\"phase\":\"%s\",\"percent\":%d,\"error\":\"", update_phase, update_percent);
  o = json_put(b, o, sizeof b - 4, update_error, (int)wcslen(update_error));
  o += (size_t)snprintf(b + o, sizeof b - o, "\",\"file\":\"");
  o = json_put(b, o, sizeof b - 4, update_file, (int)wcslen(update_file));
  ReleaseSRWLockShared(&update_lock);
  o += (size_t)snprintf(b + o, sizeof b - o, "\"}");
  moonbit_string_t s = moonbit_make_string_raw((int32_t)o);
  for (size_t i = 0; i < o; i++) s[i] = (uint16_t)(unsigned char)b[i];
  return s;
}

static int update_fmt_path(WCHAR *dst, size_t cap, const WCHAR *fmt, ...);

// Durable updater state directory: `<the app's data folder>\updater` (win_life.h data_root: `%LOCALAPPDATA%\<app_id>`
// unless INVAR_DATA_DIR says another).
static int update_state_dir(WCHAR *out, size_t cap) {
  const WCHAR *id = app_id();
  if (!id || !*id) return 0;
  const WCHAR *root = data_root();
  if (!root || !*root) return 0;
  return update_fmt_path(out, cap, L"%ls\\updater", root);
}

static void update_log(const WCHAR *fmt, ...) {
  WCHAR line[600];
  va_list a;
  va_start(a, fmt);
  _vsnwprintf(line, 600, fmt, a);
  va_end(a);
  line[599] = 0;
  fprintf(stdout, "update: %ls\n", line);
  fflush(stdout);
  WCHAR sdir[MAX_PATH * 2], lpath[MAX_PATH * 2];
  if (update_state_dir(sdir, MAX_PATH * 2) && update_fmt_path(lpath, MAX_PATH * 2, L"%ls\\host-update.log", sdir)) {
    SHCreateDirectoryExW(NULL, sdir, NULL);
    FILE *f = _wfopen(lpath, L"a");
    if (f) {
      SYSTEMTIME st;
      GetSystemTime(&st);
      fprintf(f, "%04u-%02u-%02uT%02u:%02u:%02uZ %ls\n", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, line);
      fclose(f);
    }
  }
}

// Parse build number from standard Windows release filenames:
// - `*-0.1.<N>-<x64|arm64>-win.<exe|zip>` or `*-<N>-<x64|arm64>-win.<exe|zip>`
// - `*-v<ver>-build<N>.zip` or `*-build<N>.zip`
static long long update_build_from_filename(const WCHAR *name) {
  if (!name || !*name) return 0;
  static const WCHAR *const suffixes[] = {
      L"-x64-win.exe", L"-arm64-win.exe", L"-x64-win.zip", L"-arm64-win.zip",
  };
  const WCHAR *end = NULL;
  for (size_t i = 0; i < sizeof(suffixes) / sizeof(suffixes[0]); i++) {
    const WCHAR *hit = wcsstr(name, suffixes[i]);
    if (hit && hit > name && hit[wcslen(suffixes[i])] == 0) {
      end = hit;
      break;
    }
  }
  if (end) {
    const WCHAR *p = end;
    while (p > name && p[-1] >= L'0' && p[-1] <= L'9') p--;
    if (p == end || (end - p) < 2) return 0;
    if (p > name && p[-1] != L'.' && p[-1] != L'-') return 0;
    long long v = 0;
    for (const WCHAR *c = p; c < end; c++) v = v * 10 + (*c - L'0');
    return v;
  }
  size_t len = wcslen(name);
  if (len > 4 && !_wcsicmp(name + len - 4, L".zip")) {
    const WCHAR *z = name + len - 4;
    const WCHAR *p = z;
    while (p > name && p[-1] >= L'0' && p[-1] <= L'9') p--;
    if (p < z && (z - p) >= 2 && (size_t)(p - name) >= 6 && !_wcsnicmp(p - 6, L"-build", 6)) {
      long long v = 0;
      for (const WCHAR *c = p; c < z; c++) v = v * 10 + (*c - L'0');
      return v;
    }
  }
  return 0;
}

static int update_is_zip_path(const WCHAR *path) {
  if (!path) return 0;
  size_t n = wcslen(path);
  return n > 4 && !_wcsicmp(path + n - 4, L".zip");
}

// Read `<the app's data folder>\updater\state.json` (update_state_dir) into UTF-8 buffer (caller frees).
static char *update_read_journal_text(void) {
  WCHAR sdir[MAX_PATH * 2], jpath[MAX_PATH * 2];
  if (!update_state_dir(sdir, MAX_PATH * 2) || !update_fmt_path(jpath, MAX_PATH * 2, L"%ls\\state.json", sdir)) return NULL;
  // (shared for deleting too: the updater puts a new journal in its place while this one is read)
  HANDLE f = CreateFileW(jpath, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, 0, NULL);
  if (f == INVALID_HANDLE_VALUE) return NULL;
  LARGE_INTEGER sz;
  char *buf = NULL;
  if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < (1 << 20)) {
    buf = (char *)malloc((size_t)sz.QuadPart + 1);
    DWORD got = 0;
    if (buf && ReadFile(f, buf, (DWORD)sz.QuadPart, &got, NULL) && got == (DWORD)sz.QuadPart) buf[got] = 0;
    else free(buf), buf = NULL;
  }
  CloseHandle(f);
  return buf;
}

static int update_is_bad_build(long long build) {
  if (build <= 0) return 0;
  char *txt = update_read_journal_text();
  if (!txt) return 0;
  const char *p = txt;
  jv root;
  memset(&root, 0, sizeof root);
  int bad = 0;
  if (jparse(&p, &root, 0) && root.kind == 'o') {
    const jv *arr = jget(&root, "badBuilds");
    if (arr && arr->kind == 'a') {
      for (int i = 0; i < arr->n; i++) {
        if (arr->at[i].kind == 'n' && arr->at[i].s && _strtoi64(arr->at[i].s, NULL, 10) == build) {
          bad = 1;
          break;
        }
      }
    }
  }
  jv_free(&root);
  free(txt);
  return bad;
}

static int update_install_root(WCHAR *out, size_t cap, int *fixed);

// Discover bundled `*-updater.exe` beside our executable (or in the install root).
static int update_find_helper_in_dir(const WCHAR *dir, WCHAR *out, size_t cap) {
  WCHAR pat[MAX_PATH * 2];
  if (!update_fmt_path(pat, MAX_PATH * 2, L"%ls\\*-updater.exe", dir)) return 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat, &fd);
  if (h == INVALID_HANDLE_VALUE) return 0;
  int found = 0;
  do {
    if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) {
      found = update_fmt_path(out, cap, L"%ls\\%ls", dir, fd.cFileName);
      break;
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return found;
}

static int update_find_helper(WCHAR *out, size_t cap) {
  const WCHAR *override_bin = app_env(L"INVAR_UPDATER_BIN");
  if (override_bin && *override_bin && GetFileAttributesW(override_bin) != INVALID_FILE_ATTRIBUTES) {
    lstrcpynW(out, override_bin, (int)cap);
    return 1;
  }
  WCHAR dir[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH * 2);
  if (n == 0 || n >= MAX_PATH * 2) return 0;
  WCHAR *sep = wcsrchr(dir, L'\\');
  if (!sep) return 0;
  *sep = 0;
  if (update_find_helper_in_dir(dir, out, cap)) return 1;
  return update_install_root(dir, MAX_PATH * 2, NULL) && update_find_helper_in_dir(dir, out, cap);
}

static DWORD WINAPI update_commit_health_thread(void *arg) {
  (void)arg;
  int32_t cur = mb_host_app_version();
  WCHAR helper[MAX_PATH * 2], sdir[MAX_PATH * 2], cmd[MAX_PATH * 6];
  if (cur <= 0 || !update_state_dir(sdir, MAX_PATH * 2) || !update_find_helper(helper, MAX_PATH * 2)) return 0;
  if (!update_fmt_path(cmd, MAX_PATH * 6, L"\"%ls\" commit-health --state-dir \"%ls\" --build %d --pid %lu",
                       helper, sdir, (int)cur, (unsigned long)GetCurrentProcessId()))
    return 0;
  STARTUPINFOW si;
  memset(&si, 0, sizeof si);
  si.cb = sizeof si;
  PROCESS_INFORMATION pi;
  memset(&pi, 0, sizeof pi);
  if (CreateProcessW(helper, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, sdir, &si, &pi)) {
    DWORD wr = WaitForSingleObject(pi.hProcess, 10000);
    DWORD ec = 1;
    int got_ec = (wr == WAIT_OBJECT_0) && GetExitCodeProcess(pi.hProcess, &ec);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    if (got_ec && ec == 0) {
      update_log(L"committed health for build %d (pid %lu)", (int)cur, (unsigned long)GetCurrentProcessId());
    } else if (wr == WAIT_TIMEOUT) {
      update_log(L"commit-health timed out after 10s for build %d", (int)cur);
    } else {
      update_log(L"commit-health failed for build %d (wait=%lu exit=%lu)", (int)cur, (unsigned long)wr, (unsigned long)ec);
    }
  } else {
    update_log(L"commit-health spawn failed (%lu)", GetLastError());
  }
  return 0;
}

// First-frame Boot Commit: confirms health ONLY after the app explicitly confirmed core readiness via
// `mb_host_update_mark_ready()` and the first real visible frame rendered cleanly (or main-loop wake for `window_hidden`).
// Zero helper spawns during scripted runs (`INVAR_SCRIPT`) or when `state.json` has no active matching trial.
static void update_commit_health_once(void) {
  const WCHAR *sc = invar_wgetenv(L"INVAR_SCRIPT");
  if (InterlockedCompareExchange(&update_health_sent, 0, 0) != 0) return;
  if (InterlockedCompareExchange(&update_app_ready, 0, 0) == 0 || window_run() || (sc && *sc)) return;
  int32_t cur = mb_host_app_version();
  if (cur <= 0) return;
  if (InterlockedExchange(&update_health_sent, 1) != 0) return;
  char *txt = update_read_journal_text();
  if (!txt) return;
  const char *p = txt;
  jv root;
  memset(&root, 0, sizeof root);
  int match = 0;
  if (jparse(&p, &root, 0) && root.kind == 'o') {
    const char *phase = jtext(&root, "phase");
    const jv *tb = jget(&root, "trialBuild");
    long long trial_build = (tb && tb->kind == 'n' && tb->s) ? _strtoi64(tb->s, NULL, 10) : 0;
    if (!strcmp(phase, "trial") && trial_build == (long long)cur) match = 1;
  }
  jv_free(&root);
  free(txt);
  if (!match) return;
  HANDLE t = CreateThread(NULL, 0, update_commit_health_thread, NULL, 0, NULL);
  if (t) CloseHandle(t);
}

static int update_fmt_path(WCHAR *dst, size_t cap, const WCHAR *fmt, ...) {
  if (!dst || cap == 0) return 0;
  va_list a;
  va_start(a, fmt);
  int n = _vsnwprintf(dst, cap, fmt, a);
  va_end(a);
  if (n < 0 || (size_t)n >= cap) {
    dst[0] = 0;
    return 0;
  }
  return 1;
}

typedef struct {
  WCHAR *url, *name;
  char sha256[65];
  ULONGLONG size;
  WCHAR dir[MAX_PATH];
  char *delta;  // the JSON the core gave for a delta, "" none
} update_job;

// an open file's SHA-256 as hex, "" where it cannot be read
static void handle_sha256(HANDLE f, char out[65]) {
  out[0] = 0;
  BCRYPT_ALG_HANDLE alg = NULL;
  BCRYPT_HASH_HANDLE h = NULL;
  UCHAR digest[32];
  int ok = BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, NULL, 0)) &&
           BCRYPT_SUCCESS(BCryptCreateHash(alg, &h, NULL, 0, NULL, 0, 0));
  unsigned char buf[1 << 16];
  DWORD n = 0;
  BOOL read = TRUE;
  while (ok && (read = ReadFile(f, buf, sizeof buf, &n, NULL)) && n > 0) ok = BCRYPT_SUCCESS(BCryptHashData(h, buf, n, 0));
  ok = ok && read;
  ok = ok && BCRYPT_SUCCESS(BCryptFinishHash(h, digest, 32, 0));
  if (h) BCryptDestroyHash(h);
  if (alg) BCryptCloseAlgorithmProvider(alg, 0);
  if (!ok) return;
  for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", digest[i]);
}

// the file's (an apply's thread and the app's as it quits may both be at it: nothing shared between two calls)
static void file_sha256(const WCHAR *path, char out[65]) {
  out[0] = 0;
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
  if (f == INVALID_HANDLE_VALUE) return;
  handle_sha256(f, out);
  CloseHandle(f);
}

// The package held (update_held's handle, into `held`) and then checked against `sha256` through that very handle, on
// the download's thread: what was checked is what is started later, whenever that is, with nothing to read then. 1 also
// where it cannot be held, `held` NULL; 0 where it is not the package any more: taken away.
static int update_hold(const WCHAR *file, const char *sha256, HANDLE *held) {
  HANDLE f = UPDATE_HOLD_OPEN(file);
  // (a virus scanner may have a file just written open for a moment)
  for (int i = 0; f == INVALID_HANDLE_VALUE && GetLastError() == ERROR_SHARING_VIOLATION && i < 10; i++) {
    Sleep(100);
    f = UPDATE_HOLD_OPEN(file);
  }
  *held = NULL;
  if (f == INVALID_HANDLE_VALUE) {
    update_log(L"%ls can't be held (%lu): checked again as it is started", file, GetLastError());
    return 1;
  }
  char sum[65];
  handle_sha256(f, sum);
  if (sum[0] && !_stricmp(sum, sha256)) {
    *held = f;
    return 1;
  }
  CloseHandle(f);
  if (!sum[0]) return 1;
  DeleteFileW(file);
  return 0;
}

// The package let go of, before it is taken away or another takes its place.
static void update_let_go(void) {
  AcquireSRWLockExclusive(&update_lock);
  HANDLE held = update_held;
  update_held = NULL;
  ReleaseSRWLockExclusive(&update_lock);
  if (held) CloseHandle(held);
}

static ULONGLONG file_size(const WCHAR *path) {
  WIN32_FILE_ATTRIBUTE_DATA fa;
  return GetFileAttributesExW(path, GetFileExInfoStandard, &fa) ? ((ULONGLONG)fa.nFileSizeHigh << 32 | fa.nFileSizeLow) : 0;
}

// the files in `dir` other than those named (a NULL-ended list) taken away
static void update_leave_only(const WCHAR *dir, const WCHAR *const *keep) {
  WCHAR pattern[MAX_PATH * 2], path[MAX_PATH * 2];
  _snwprintf(pattern, MAX_PATH * 2, L"%ls\\*", dir);
  WIN32_FIND_DATAW f;
  HANDLE h = FindFirstFileW(pattern, &f);
  if (h == INVALID_HANDLE_VALUE) return;
  do {
    int kept = 0;
    if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    for (const WCHAR *const *k = keep; *k && !kept; k++) kept = !_wcsicmp(f.cFileName, *k);
    if (kept) continue;
    _snwprintf(path, MAX_PATH * 2, L"%ls\\%ls", dir, f.cFileName);
    DeleteFileW(path);
  } while (FindNextFileW(h, &f));
  FindClose(h);
}

// What the server says the whole file is: Content-Range's total on a 206, Content-Length on a 200; 0 not said.
static ULONGLONG update_total_said(HINTERNET r, DWORD status) {
  WCHAR v[128];
  DWORD n = sizeof v;
  if (!WinHttpQueryHeaders(r, status == 206 ? WINHTTP_QUERY_CONTENT_RANGE : WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, v,
                           &n, WINHTTP_NO_HEADER_INDEX))
    return 0;
  const WCHAR *at = v;
  if (status == 206) {
    at = wcschr(v, L'/');
    if (!at || at[1] == L'*') return 0;
    at++;
  }
  return _wcstoui64(at, NULL, 10);
}

// One try: the rest of the file (from what `part` holds) appended to it; `fresh`, the whole of it from its first byte
// past any cache between (no range, WINHTTP_FLAG_REFRESH, no-cache). 1 whole, 0 to try again (a cut connection, the
// server's trouble), -1 given up (why in `why`), -2 not the file the feed says: the server's is of another size (its
// total said, or more bytes than the feed's size came), which no try again of the same request mends.
static int update_try(const WCHAR *url, ULONGLONG size, const WCHAR *part, WCHAR *why, int fresh) {
  URL_COMPONENTS u;
  memset(&u, 0, sizeof u);
  u.dwStructSize = sizeof u;
  WCHAR host[256], path[2048];
  u.lpszHostName = host;
  u.dwHostNameLength = 256;
  u.lpszUrlPath = path;
  u.dwUrlPathLength = 2048;
  if (!WinHttpCrackUrl(url, 0, 0, &u)) {
    lstrcpynW(why, L"not a URL", 300);
    return -1;
  }
  if (fresh) DeleteFileW(part);
  ULONGLONG have = file_size(part);
  if (have > size) DeleteFileW(part), have = 0;
  if (have == size) return 1;
  HINTERNET s = WinHttpOpen(app_name(L"invar"), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
  HINTERNET c = s ? WinHttpConnect(s, host, u.nPort, 0) : NULL;
  HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, NULL, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       (u.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0) | (fresh ? WINHTTP_FLAG_REFRESH : 0))
                  : NULL;
  int result = 0;
  WCHAR headers[128] = L"";
  if (fresh) lstrcpynW(headers, L"Cache-Control: no-cache\r\nPragma: no-cache", 128);
  else if (have) _snwprintf(headers, 128, L"Range: bytes=%llu-", have);
  DWORD status = 0, sn = sizeof status;
  if (r && WinHttpSendRequest(r, headers[0] ? headers : WINHTTP_NO_ADDITIONAL_HEADERS, headers[0] ? (DWORD)-1 : 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
      WinHttpReceiveResponse(r, NULL) &&
      WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX, &status, &sn,
                          WINHTTP_NO_HEADER_INDEX)) {
    if (status == 200 && have) DeleteFileW(part), have = 0;  // (the whole of it again: no range there)
    ULONGLONG total = (status == 200 || status == 206) ? update_total_said(r, status) : 0;
    if (total && total != size) {
      _snwprintf(why, 300, L"the server's file is %llu bytes, the feed's %llu", total, size);
      result = -2;
    } else if (status == 200 || status == 206) {
      HANDLE f = CreateFileW(part, FILE_APPEND_DATA, 0, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
      if (f != INVALID_HANDLE_VALUE) {
        static unsigned char buf[1 << 16];
        DWORD n = 0;
        int last = -1;
        while (WinHttpReadData(r, buf, sizeof buf, &n) && n > 0) {
          if (have + n > size) {
            _snwprintf(why, 300, L"more than the feed's %llu bytes came", size);
            result = -2;
            break;
          }
          DWORD put = 0;
          if (!WriteFile(f, buf, n, &put, NULL) || put != n) break;
          have += n;
          int percent = size ? (int)(have * 100 / size) : -1;
          if (percent != last) update_say("downloading", percent, NULL), last = percent;
        }
        CloseHandle(f);
        if (result != -2) result = have == size ? 1 : 0;
      }
    } else if (status >= 400 && status < 500 && status != 408 && status != 429) {
      _snwprintf(why, 300, L"HTTP %lu", status);
      result = -1;
    }
  }
  if (r) WinHttpCloseHandle(r);
  if (c) WinHttpCloseHandle(c);
  if (s) WinHttpCloseHandle(s);
  return result;
}

// `file` downloaded (its bytes so far in `<file>.part`; the file there already taken where its SHA-256 is the one asked
// for) and checked against `sha256`: 1, or 0 and why not. Bytes that are not the feed's (another size, another SHA-256)
// are never a cut connection: never "retrying". They are asked once more whole, past any cache between (a copy a cache
// kept of a file put again under its name, FB-138), then given up as "mismatch", what the app tells as such.
static int update_get(const WCHAR *url, ULONGLONG size, const char *sha256, const WCHAR *file, WCHAR *why) {
  WCHAR part[MAX_PATH * 2];
  _snwprintf(part, MAX_PATH * 2, L"%ls.part", file);
  char sum[65];
  file_sha256(file, sum);
  if (sum[0] && !_stricmp(sum, sha256)) return 1;
  // how far from the first: what an earlier try kept (0 none), not "not known" till the first bytes come
  if (size) update_say("downloading", (int)(file_size(part) * 100 / size), NULL);
  int got = 0, fresh = 0, now_fresh = 0;
  for (int failures = 0;;) {
    ULONGLONG before = file_size(part);
    why[0] = 0;
    got = update_try(url, size, part, why, now_fresh);
    now_fresh = 0;
    if (got == 1) {
      file_sha256(part, sum);
      if (!_stricmp(sum, sha256)) break;
      lstrcpynW(why, L"its SHA-256 is not the signed one", 300);
      got = -2;
    }
    if (got == -2) {
      update_log(L"%ls: not the feed's file: %ls%ls", url, why, fresh ? L"" : L"; asked again whole, past caches");
      DeleteFileW(part);
      if (fresh) {
        lstrcpynW(why, L"mismatch", 300);
        got = -1;
        break;
      }
      fresh = now_fresh = 1;
      update_say("downloading", 0, NULL);
      continue;
    }
    if (got != 0) break;
    if (file_size(part) > before) failures = 0;
    if (++failures >= 5) break;
    update_say("retrying", update_percent, NULL);
    // (a cut download tried again a while after, a longer one each time it gets no further, as Android's Updates.java:
    // on this thread of its own)
    Sleep(1000u << (failures - 1));
  }
  if (got == 1 && !MoveFileExW(part, file, MOVEFILE_REPLACE_EXISTING)) {
    _snwprintf(why, 300, L"not kept (%lu)", GetLastError());
    got = -1;
  }
  if (got != 1 && !why[0]) lstrcpynW(why, L"not downloaded", 300);
  return got == 1;
}

// One of the installed folder's files for the delta (update_delta.h's ud_read_fn; `root` the folder, wide): its bytes
// (malloc's), or NULL.
static unsigned char *update_old_file(void *root, const char *rel, size_t *size) {
  WCHAR wrel[MAX_PATH], path[MAX_PATH * 2];
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, rel, -1, wrel, MAX_PATH);
  if (n <= 0) return NULL;
  for (WCHAR *c = wrel; *c; c++)
    if (*c == L'/') *c = L'\\';
  if (!update_fmt_path(path, MAX_PATH * 2, L"%ls\\%ls", (const WCHAR *)root, wrel)) return NULL;
  // (the program running among them: read beside its loader, whatever else holds it; one that is not beside the program
  // is looked for in the install root, where files like Uninstall are)
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                         FILE_FLAG_SEQUENTIAL_SCAN, NULL);
  if (f == INVALID_HANDLE_VALUE) {
    WCHAR install[MAX_PATH * 2];
    if (update_install_root(install, MAX_PATH * 2, NULL) && update_fmt_path(path, MAX_PATH * 2, L"%ls\\%ls", install, wrel))
      f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                      FILE_FLAG_SEQUENTIAL_SCAN, NULL);
  }
  if (f == INVALID_HANDLE_VALUE) return NULL;
  LARGE_INTEGER total;
  unsigned char *b = NULL;
  size_t have = 0;
  if (GetFileSizeEx(f, &total) && total.QuadPart >= 0 && (ULONGLONG)total.QuadPart < ((ULONGLONG)1 << 40))
    b = (unsigned char *)malloc(total.QuadPart ? (size_t)total.QuadPart : 1);
  while (b && have < (size_t)total.QuadPart) {
    DWORD k = 0, ask = (DWORD)((size_t)total.QuadPart - have > (1u << 30) ? (1u << 30) : (size_t)total.QuadPart - have);
    if (!ReadFile(f, b + have, ask, &k, NULL) || k == 0) break;
    have += k;
  }
  CloseHandle(f);
  if (b && have != (size_t)total.QuadPart) {
    free(b);
    return NULL;
  }
  if (b) *size = have;
  return b;
}

static int update_made_bytes(void *out, const unsigned char *b, size_t n) {
  while (n > 0) {
    DWORD k = 0, ask = (DWORD)(n > (1u << 30) ? (1u << 30) : n);
    if (!WriteFile((HANDLE)out, b, ask, &k, NULL) || k == 0) return 0;
    b += k, n -= k;
  }
  return 1;
}

// The release's raw installer made from the delta the core says (`json`: url, sha256, size, makes_sha256, makes_size)
// and the installed folder, in the updates' folder beside what the installer's download keeps, into `made`: 1, or 0
// and why not (0 and no why: the installer is here already, the delta not wanted).
static int update_by_delta(update_job *j, WCHAR *made, char made_sha[65], WCHAR *why) {
  made_sha[0] = 0;
  const char *p = j->delta;
  jv d;
  int ok = 0;
  if (!jparse(&p, &d, 0) || d.kind != 'o') {
    jv_free(&d);
    lstrcpynW(why, L"not a delta this host takes (JSON)", 300);
    return 0;
  }
  const char *url8 = jtext(&d, "url"), *sha256 = jtext(&d, "sha256"), *makes = jtext(&d, "makes_sha256");
  double size = jnum(&d, "size", 0), made_size = jnum(&d, "makes_size", 0);
  WCHAR url[2048], delta[MAX_PATH], delta_part[MAX_PATH], raw[MAX_PATH], part[MAX_PATH], file[MAX_PATH * 2];
  WCHAR dfile[MAX_PATH * 2], mpart[MAX_PATH * 2], root[MAX_PATH * 2];
  if (!MultiByteToWideChar(CP_UTF8, 0, url8, -1, url, 2048) || !url[0] || strlen(sha256) != 64 || strlen(makes) != 64 ||
      size <= 0 || made_size <= 0) {
    lstrcpynW(why, L"not a delta this host takes", 300);
    jv_free(&d);
    return 0;
  }
  // names: <name>.delta, and the installer it makes <name less .exe>.raw.exe (it is run: an .exe)
  size_t nn = wcslen(j->name);
  int exe = nn > 4 && !_wcsicmp(j->name + nn - 4, L".exe");
  if (!update_fmt_path(delta, MAX_PATH, L"%ls.delta", j->name) ||
      !update_fmt_path(delta_part, MAX_PATH, L"%ls.delta.part", j->name) ||
      !update_fmt_path(raw, MAX_PATH, L"%.*ls.raw.exe", (int)(exe ? nn - 4 : nn), j->name) ||
      !update_fmt_path(part, MAX_PATH, L"%ls.part", j->name) ||
      !update_fmt_path(file, MAX_PATH * 2, L"%ls\\%ls", j->dir, j->name) ||
      !update_fmt_path(made, MAX_PATH * 2, L"%ls\\%ls", j->dir, raw) ||
      !update_fmt_path(dfile, MAX_PATH * 2, L"%ls\\%ls", j->dir, delta) ||
      !update_fmt_path(mpart, MAX_PATH * 2, L"%ls.part", made)) {
    lstrcpynW(why, L"update path too long", 300);
    jv_free(&d);
    return 0;
  }
  const WCHAR *keep[] = {j->name, part, delta, delta_part, raw, NULL};
  update_leave_only(j->dir, keep);
  if (GetFileAttributesW(file) != INVALID_FILE_ATTRIBUTES) {
    jv_free(&d);
    return 0;
  }
  char sum[65];
  file_sha256(made, sum);
  if (sum[0] && !_stricmp(sum, makes)) {
    lstrcpynA(made_sha, makes, 65);
    update_log(L"%ls made before, sha256 %hs as the signed words say", raw, makes);
    jv_free(&d);
    return 1;
  }
  DeleteFileW(made);
  if (!update_get(url, (ULONGLONG)size, sha256, dfile, why)) {
    WCHAR w[300];
    lstrcpynW(w, why, 300);
    _snwprintf(why, 300, L"not downloaded (%ls)", w);
    why[299] = 0;
    if (update_fmt_path(mpart, MAX_PATH * 2, L"%ls.part", dfile)) DeleteFileW(mpart);
    jv_free(&d);
    return 0;
  }
  // the old files: the folder this program runs from
  DWORD rlen = GetModuleFileNameW(NULL, root, MAX_PATH * 2);
  WCHAR *rsep = (rlen > 0 && rlen < MAX_PATH * 2) ? wcsrchr(root, L'\\') : NULL;
  if (!rsep) {
    lstrcpynW(why, L"update path too long", 300);
    DeleteFileW(dfile);
    jv_free(&d);
    return 0;
  }
  *rsep = 0;
  const char *e = NULL;
  size_t dn = 0;
  unsigned char *bytes = NULL;
  {
    HANDLE f = CreateFileW(dfile, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    LARGE_INTEGER n;
    if (f != INVALID_HANDLE_VALUE && GetFileSizeEx(f, &n) && n.QuadPart > 0 && n.QuadPart < (1 << 30) &&
        (bytes = (unsigned char *)malloc((size_t)n.QuadPart)) != NULL) {
      DWORD k = 0;
      if (ReadFile(f, bytes, (DWORD)n.QuadPart, &k, NULL) && k == (DWORD)n.QuadPart) dn = k;
      else free(bytes), bytes = NULL;
    }
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
  }
  HANDLE out = bytes ? CreateFileW(mpart, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
  if (!bytes) e = "not read";
  else if (out == INVALID_HANDLE_VALUE) e = "can't write the made installer";
  else e = ud_apply(bytes, dn, update_old_file, root, update_made_bytes, out, (uint64_t)made_size);
  if (out != INVALID_HANDLE_VALUE) CloseHandle(out);
  free(bytes);
  DeleteFileW(dfile);
  if (!e) {
    file_sha256(mpart, sum);
    if (file_size(mpart) != (ULONGLONG)made_size) e = "the made installer is not the size the signed words say";
    else if (_stricmp(sum, makes) != 0) e = "the made installer is not the signed one (SHA-256)";
    else if (!MoveFileExW(mpart, made, MOVEFILE_REPLACE_EXISTING)) e = "the made installer not kept";
  }
  if (e) {
    DeleteFileW(mpart);
    _snwprintf(why, 300, L"%hs", e);
    why[299] = 0;
  } else {
    lstrcpynA(made_sha, makes, 65);
    update_log(L"%ls made from a delta of %.0f bytes, sha256 %hs as the signed words say", raw, size, sum);
    ok = 1;
  }
  jv_free(&d);
  return ok;
}

static DWORD WINAPI update_thread(void *arg) {
  update_job *j = (update_job *)arg;
  WCHAR part[MAX_PATH], file[MAX_PATH * 2], why[300] = L"";
  int dir_ok = 0, path_too_long = 0;
  HRESULT co_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  if (SUCCEEDED(co_hr) || co_hr == RPC_E_CHANGED_MODE) {
    // (<the app's data folder>\updates: win_life.h data_root)
    const WCHAR *root = data_root();
    if (root && *root) {
      if (!update_fmt_path(j->dir, MAX_PATH, L"%ls\\updates", root)) {
        path_too_long = 1;
      } else {
        int mk = SHCreateDirectoryExW(NULL, j->dir, NULL);
        if (mk == ERROR_SUCCESS || mk == ERROR_ALREADY_EXISTS || mk == ERROR_FILE_EXISTS) dir_ok = 1;
      }
    }
    if (SUCCEEDED(co_hr)) CoUninitialize();
  }
  if (!dir_ok) {
    const WCHAR *msg = path_too_long ? L"update path too long" : L"no updates folder";
    update_log(L"failed: %ls", msg);
    update_say("failed", -1, msg);
    free(j->url);
    free(j->name);
    free(j->delta);
    free(j);
    return 0;
  }
  if (!update_fmt_path(file, MAX_PATH * 2, L"%ls\\%ls", j->dir, j->name) ||
      !update_fmt_path(part, MAX_PATH, L"%ls.part", j->name)) {
    update_log(L"failed: update path too long");
    update_say("failed", -1, L"update path too long");
    free(j->url);
    free(j->name);
    free(j->delta);
    free(j);
    return 0;
  }
  update_log(L"%ls: %llu bytes to %ls", j->url, j->size, file);
  int got = 0;
  char expected_sha[65] = "";
  // the delta first, where there is one: on any trouble, said and left for the installer downloaded whole
  if (j->delta && j->delta[0]) {
    got = update_by_delta(j, file, expected_sha, why);
    if (!got && why[0]) update_log(L"delta not used: %ls", why);
    why[0] = 0;
    if (!got && !update_fmt_path(file, MAX_PATH * 2, L"%ls\\%ls", j->dir, j->name)) {
      update_log(L"failed: update path too long");
      update_say("failed", -1, L"update path too long");
      free(j->url);
      free(j->name);
      free(j->delta);
      free(j);
      return 0;
    }
  }
  if (!got) {
    // what an earlier update left (another build's installer, its part, a delta's) gone; this one's, downloaded
    // before, taken
    const WCHAR *keep[] = {j->name, part, NULL};
    update_leave_only(j->dir, keep);
    got = update_get(j->url, j->size, j->sha256, file, why);
    if (got) lstrcpynA(expected_sha, j->sha256, 65);
  }
  // (still "downloading" while it is read once more, held now)
  HANDLE held = NULL;
  if (got && !update_hold(file, expected_sha, &held)) {
    got = 0;
    lstrcpynW(why, L"mismatch", 300);
  }
  if (!got) {
    update_log(L"failed: %ls", why);
    update_say("failed", -1, why);
  } else {
    AcquireSRWLockExclusive(&update_lock);
    update_held = held;  // (none since the fetch began: mb_host_update_fetch)
    lstrcpynW(update_ready, file, MAX_PATH * 2);
    lstrcpynW(update_ready_dir, j->dir, MAX_PATH);
    lstrcpynA(update_ready_sha256, expected_sha, 65);
    ReleaseSRWLockExclusive(&update_lock);
    update_log(L"%ls ready", file);
    update_say("ready", -1, NULL);
  }
  free(j->url);
  free(j->name);
  free(j->delta);
  free(j);
  return 0;
}

// The installation root of the running binary (data_root.h mb_install_root_of), `fixed` (NULL: not asked) whether it has
// the updater's fixed layout: the program is `<root>\current\<exe>`, the build before it `<root>\lkg`, the next one
// `<root>\staged` until two renames of directories put it in place. The updater deletes what those two hold, so the name
// `current` alone is not enough: the installer that laid the folders out says so by the file UPDATE_FIXED_MARK in <root>.
// Without it a folder called `current` is a portable one like any other, its own root, and what lies beside it is not ours,
// except `<root>\releases\current`, which still falls back to the legacy `<root>\releases\<leaf>` rule when `<root>` is
// absolute with a folder in it (`fixed` 0).
#define UPDATE_FIXED_MARK L".updater-fixed-layout"
static int update_is_fixed_root(const WCHAR *root) {
  WCHAR mark[MAX_PATH * 2 + 64];
  if (!update_fmt_path(mark, sizeof mark / sizeof mark[0], L"%ls\\" UPDATE_FIXED_MARK, root)) return 0;
  DWORD a = GetFileAttributesW(mark);
  return a != INVALID_FILE_ATTRIBUTES && !(a & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT));
}
static int update_install_root_for(const WCHAR *dir, WCHAR *out, size_t cap, int *fixed,
                                   int (*is_fixed)(const WCHAR *root)) {
  int current = 0;
  if (fixed) *fixed = 0;
  if (!out || !cap) return 0;
  out[0] = 0;
  if (!dir || !*dir) return 0;
  if (mb_install_root_of(dir, out, cap, &current)) {
    if (!current || (is_fixed && is_fixed(out))) {
      if (fixed) *fixed = current;
      return 1;
    }
    int releases = 0;
    size_t r = mb_data_root_leaf(out, wcslen(out), L"releases", &releases);
    if (releases && r > 0) {
      size_t end = r - 1;
      out[end] = 0;
      while (end > 0 && mb_data_root_sep(out[end - 1])) out[--end] = 0;
      if (mb_data_root_absolute(out)) return 1;
    }
  }
  lstrcpynW(out, dir, (int)cap);
  return out[0] != 0;
}
static int update_install_root(WCHAR *out, size_t cap, int *fixed) {
  WCHAR dir[MAX_PATH * 2];
  if (fixed) *fixed = 0;
  if (!out || !cap) return 0;
  out[0] = 0;
  DWORD n = GetModuleFileNameW(NULL, dir, MAX_PATH * 2);
  if (!n || n >= MAX_PATH * 2) return 0;
  WCHAR *leaf = wcsrchr(dir, L'\\');
  if (!leaf) return 0;
  *leaf = 0;
  return update_install_root_for(dir, out, cap, fixed, update_is_fixed_root);
}

// The helper's command that puts the build in `archive` in this one's place: the fixed layout's directories switched, or
// in a portable folder the files that are the app's, one by one.
static int update_apply_command(WCHAR *cmd, size_t cap, const WCHAR *helper, const WCHAR *sdir, const WCHAR *root, int fixed,
                                const WCHAR *exe_name, const WCHAR *archive, const char *sha256, long long build,
                                const WCHAR *accept_path) {
  return update_fmt_path(cmd, cap,
                         L"\"%ls\" apply-win --state-dir \"%ls\" %ls \"%ls\" --exe-name \"%ls\" --archive \"%ls\" "
                         L"--sha256 %hs --build %lld --prev-build %d --wait-pid %lu --reopen 1 --accept-file \"%ls\"",
                         helper, sdir, fixed ? L"--root" : L"--install-dir", root, exe_name, archive, sha256, build,
                         (int)mb_host_app_version(), (unsigned long)GetCurrentProcessId(), accept_path);
}

// Clean quit-time staging (called explicitly on clean WM_QUIT, NEVER from `atexit()` or during OS shutdown/logoff).
// - For `.exe` installers: runs `setup.exe --updated /S "/D=<install_dir>"` (without `--force-run`), which puts the new
//   build in the install root.
// - For `.zip` archives: NEVER calls `CreateProcessW`; instead verifies SHA-256 and atomically writes
//   `<state_dir>\pending-apply.json` so the next launch of the known-good app hands off to the external helper
//   (`apply-win`) before window creation, with its trial and its way back.
static int update_self_exe_name(WCHAR *out, size_t cap) {
  WCHAR self[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(NULL, self, MAX_PATH * 2);
  if (!n || n >= MAX_PATH * 2) return 0;
  WCHAR *leaf = wcsrchr(self, L'\\');
  const WCHAR *name = leaf ? (leaf + 1) : self;
  if (!*name) return 0;
  lstrcpynW(out, name, (int)cap);
  return out[0] != 0;
}

static int update_json_escape_wide(char *dst, size_t *pos, size_t cap, const WCHAR *ws) {
  if (!ws) return 1;
  int ulen = WideCharToMultiByte(CP_UTF8, 0, ws, -1, NULL, 0, NULL, NULL);
  if (ulen <= 1) return 1;
  char *u8 = (char *)malloc((size_t)ulen);
  if (!u8) return 0;
  WideCharToMultiByte(CP_UTF8, 0, ws, -1, u8, ulen, NULL, NULL);
  size_t p = *pos;
  for (int i = 0; i < ulen - 1; i++) {
    unsigned char ch = (unsigned char)u8[i];
    if (ch == '"' || ch == '\\') {
      if (p + 2 >= cap) {
        free(u8);
        return 0;
      }
      dst[p++] = '\\';
      dst[p++] = (char)ch;
    } else if (ch >= 0x20) {
      if (p + 1 >= cap) {
        free(u8);
        return 0;
      }
      dst[p++] = (char)ch;
    }
  }
  dst[p] = 0;
  *pos = p;
  free(u8);
  return 1;
}

static int update_write_utf8_atomic(const WCHAR *path, const char *data, size_t len) {
  WCHAR tmp[MAX_PATH * 2];
  if (!update_fmt_path(tmp, MAX_PATH * 2, L"%ls.tmp-%lu-%llu", path, (unsigned long)GetCurrentProcessId(),
                       (unsigned long long)GetTickCount64()))
    return 0;
  HANDLE f = CreateFileW(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
  if (f == INVALID_HANDLE_VALUE) return 0;
  DWORD written = 0;
  BOOL ok = WriteFile(f, data, (DWORD)len, &written, NULL) && written == (DWORD)len && FlushFileBuffers(f);
  CloseHandle(f);
  if (!ok) {
    DeleteFileW(tmp);
    return 0;
  }
  if (!MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(tmp);
    return 0;
  }
  return 1;
}

static int update_pending_apply_path(WCHAR *out, size_t cap) {
  WCHAR sdir[MAX_PATH * 2];
  if (!update_state_dir(sdir, MAX_PATH * 2)) return 0;
  return update_fmt_path(out, cap, L"%ls\\pending-apply.json", sdir);
}

static char *update_read_utf8_file(const WCHAR *path) {
  HANDLE f = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, 0, NULL);
  if (f == INVALID_HANDLE_VALUE) return NULL;
  LARGE_INTEGER sz;
  char *buf = NULL;
  if (GetFileSizeEx(f, &sz) && sz.QuadPart > 0 && sz.QuadPart < (1 << 20)) {
    buf = (char *)malloc((size_t)sz.QuadPart + 1);
    DWORD got = 0;
    if (buf && ReadFile(f, buf, (DWORD)sz.QuadPart, &got, NULL) && got == (DWORD)sz.QuadPart) buf[got] = 0;
    else free(buf), buf = NULL;
  }
  CloseHandle(f);
  return buf;
}

// Atomically copy the discovered updater helper outside `<install_dir>` into `<state_dir>\bin\updater-<build>.exe`
// so `apply-win` never holds an open executable handle inside the directory being replaced.
static int update_prepare_helper_copy(WCHAR *out, size_t cap, WCHAR *why) {
  WCHAR src[MAX_PATH * 2], sdir[MAX_PATH * 2], bin_dir[MAX_PATH * 2], dst[MAX_PATH * 2], tmp[MAX_PATH * 2];
  if (!update_find_helper(src, MAX_PATH * 2)) {
    if (why) lstrcpynW(why, L"updater helper missing", 300);
    return 0;
  }
  if (!update_state_dir(sdir, MAX_PATH * 2) || !update_fmt_path(bin_dir, MAX_PATH * 2, L"%ls\\bin", sdir)) {
    if (why) lstrcpynW(why, L"updater state path too long", 300);
    return 0;
  }
  SHCreateDirectoryExW(NULL, bin_dir, NULL);
  int32_t cur = mb_host_app_version();
  if (!update_fmt_path(dst, MAX_PATH * 2, L"%ls\\updater-%d.exe", bin_dir, (int)cur) ||
      !update_fmt_path(tmp, MAX_PATH * 2, L"%ls\\.updater-%d-%lu-%llu.tmp", bin_dir, (int)cur,
                       (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64())) {
    if (why) lstrcpynW(why, L"updater helper copy path too long", 300);
    return 0;
  }
  if (!CopyFileW(src, tmp, FALSE)) {
    if (why) _snwprintf(why, 300, L"cannot copy updater helper (%lu)", GetLastError());
    return 0;
  }
  if (!MoveFileExW(tmp, dst, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    DeleteFileW(tmp);
    // If dst already exists and is held open by a sibling helper, fall back to a unique copy name.
    if (!update_fmt_path(dst, MAX_PATH * 2, L"%ls\\updater-%d-%lu.exe", bin_dir, (int)cur,
                         (unsigned long)GetCurrentProcessId()) ||
        !CopyFileW(src, dst, FALSE)) {
      if (why) _snwprintf(why, 300, L"cannot install updater helper (%lu)", GetLastError());
      return 0;
    }
  }
  // Prune stale cached helper copies (`updater-*.exe`) from previous versions (best-effort),
  // preserving the actual `dst` leaf (whether `updater-<cur>.exe` or fallback `updater-<cur>-<pid>.exe`).
  WCHAR pat[MAX_PATH * 2];
  const WCHAR *keep_leaf = wcsrchr(dst, L'\\');
  keep_leaf = keep_leaf ? (keep_leaf + 1) : dst;
  if (update_fmt_path(pat, MAX_PATH * 2, L"%ls\\updater-*.exe", bin_dir)) {
    WIN32_FIND_DATAW fd;
    HANDLE fh = FindFirstFileW(pat, &fd);
    if (fh != INVALID_HANDLE_VALUE) {
      do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && _wcsicmp(fd.cFileName, keep_leaf) != 0) {
          WCHAR stale[MAX_PATH * 2];
          if (update_fmt_path(stale, MAX_PATH * 2, L"%ls\\%ls", bin_dir, fd.cFileName)) DeleteFileW(stale);
        }
      } while (FindNextFileW(fh, &fd));
      FindClose(fh);
    }
  }
  lstrcpynW(out, dst, (int)cap);
  return 1;
}

#ifndef MB_WIN_UPDATER_ACCEPT_TIMEOUT_MS
#define MB_WIN_UPDATER_ACCEPT_TIMEOUT_MS 8000ULL
#endif
#ifndef MB_WIN_UPDATER_ACCEPT_MAX_MS
#define MB_WIN_UPDATER_ACCEPT_MAX_MS 60000ULL
#endif

// The name of the mutex that is `<sdir>\updater.lock` (the updater's own name for it: pion_updater_sys_win.c's FNV-1a).
static int update_lock_name(const WCHAR *sdir, WCHAR mname[128]) {
  WCHAR lpath_w[MAX_PATH * 2];
  if (!update_fmt_path(lpath_w, MAX_PATH * 2, L"%ls\\updater.lock", sdir)) return 0;
  char lpath_u8[MAX_PATH * 4];
  int n = WideCharToMultiByte(CP_UTF8, 0, lpath_w, -1, lpath_u8, (int)sizeof lpath_u8, NULL, NULL);
  if (n <= 1) return 0;
  uint64_t h1 = 14695981039346656037ULL;
  uint64_t h2 = 1099511628211ULL;
  for (const unsigned char *p = (const unsigned char *)lpath_u8; *p; p++) {
    unsigned char c = (*p >= 'A' && *p <= 'Z') ? (unsigned char)(*p + 32) : *p;
    if (c == '/') c = '\\';
    h1 = (h1 ^ c) * 1099511628211ULL;
    h2 = (h2 ^ (uint64_t)(c + 17)) * 14695981039346656037ULL;
  }
  _snwprintf(mname, 128, L"Local\\invar-updater-%016llx%016llx", (unsigned long long)h1, (unsigned long long)h2);
  return 1;
}

// Check whether another updater helper currently holds `<sdir>\updater.lock`.
static int update_helper_lock_held(const WCHAR *sdir) {
  WCHAR mname[128];
  if (!update_lock_name(sdir, mname)) return 0;
  HANDLE h = OpenMutexW(SYNCHRONIZE, FALSE, mname);
  if (!h) return 0;
  DWORD w = WaitForSingleObject(h, 0);
  int held = (w == WAIT_TIMEOUT) ? 1 : 0;
  if (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED) ReleaseMutex(h);
  CloseHandle(h);
  return held;
}

// A program an update is handed to, this process's own until it is handed over: in a job that ends it as the job's last
// handle closes, so however this process ends before then (a quit, its failsafe, a crash, the middle of CreateProcessW)
// the program ends with it, and never opens again an app the person closed.
typedef struct {
  PROCESS_INFORMATION pi;
  HANDLE job;  // (NULL: none could be had, as inside a job that takes no other within it)
} update_child;

static int update_job_limit(HANDLE job, DWORD flags) {
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION lim;
  memset(&lim, 0, sizeof lim);
  lim.BasicLimitInformation.LimitFlags = flags;
  return SetInformationJobObject(job, JobObjectExtendedLimitInformation, &lim, sizeof lim) != 0;
}

static int update_child_start(const WCHAR *exe, WCHAR *cmdline, const WCHAR *cwd, DWORD flags, update_child *c,
                              DWORD *err) {
  memset(c, 0, sizeof *c);
  STARTUPINFOEXW si;
  memset(&si, 0, sizeof si);
  si.StartupInfo.cb = sizeof si;
  BOOL ok = FALSE;
  *err = ERROR_NOT_SUPPORTED;
  c->job = UPDATE_CREATE_JOB();
  SIZE_T an = 0;
  InitializeProcThreadAttributeList(NULL, 1, 0, &an);
  LPPROC_THREAD_ATTRIBUTE_LIST al = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(an);
  if (c->job && update_job_limit(c->job, JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE) && al &&
      InitializeProcThreadAttributeList(al, 1, 0, &an)) {
    // (in the job from its start: put in after, one made as this process ends would be left)
    if (UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_JOB_LIST, &c->job, sizeof c->job, NULL, NULL)) {
      si.lpAttributeList = al;
      ok = UPDATE_CREATE_PROCESS(exe, cmdline, NULL, NULL, FALSE, flags | EXTENDED_STARTUPINFO_PRESENT, NULL, cwd,
                                 &si.StartupInfo, &c->pi);
      *err = ok ? 0 : GetLastError();
    }
    DeleteProcThreadAttributeList(al);
  }
  free(al);
  if (ok) return 1;
  if (c->job) CloseHandle(c->job);
  c->job = NULL;
  if (*err != ERROR_NOT_SUPPORTED && *err != ERROR_ACCESS_DENIED && *err != ERROR_INVALID_PARAMETER) return 0;
  // the job refused, not the program: started without one
  si.StartupInfo.cb = sizeof si.StartupInfo;
  si.lpAttributeList = NULL;
  ok = UPDATE_CREATE_PROCESS(exe, cmdline, NULL, NULL, FALSE, flags, NULL, cwd, &si.StartupInfo, &c->pi);
  *err = ok ? 0 : GetLastError();
  return ok != 0;
}

// (the app on its way out, or the machine: no update handed over now)
static int update_must_stop(void) { return win_leaving() || update_powering_off_now(); }

// The update handed over: from here the program lives on without this process, and update_applying_now says so. Under
// update_lock, as update_on_quit takes the update for itself: one of the two has it. 1 done; 0 not, the app or the
// machine on its way out; -1 not, the program could not be let go of.
static int update_hand_over(update_child *c) {
  AcquireSRWLockExclusive(&update_lock);
  int done = !update_must_stop();
  // (what it starts, the app opened again among them, is in no job of ours)
  if (done && c->job && !update_job_limit(c->job, JOB_OBJECT_LIMIT_SILENT_BREAKAWAY_OK | JOB_OBJECT_LIMIT_BREAKAWAY_OK))
    done = -1;
  // (the installer, started held; the helper, running already, is none the different for it)
  if (done == 1 && ResumeThread(c->pi.hThread) == (DWORD)-1) done = -1;
  if (done == 1) InterlockedExchange(&update_applying_now, 1);
  ReleaseSRWLockExclusive(&update_lock);
  return done;
}

static void update_child_close(update_child *c, int end) {
  if (end) {
    TerminateProcess(c->pi.hProcess, 1);
    WaitForSingleObject(c->pi.hProcess, 1000);
  }
  CloseHandle(c->pi.hThread);
  CloseHandle(c->pi.hProcess);
  if (c->job) CloseHandle(c->job);
}

// Spawn detached updater helper, wait for its preflight `--accept-file` handshake and hand the update over to it.
// Extends wait while the helper updates `<accept_path>.alive` within the heartbeat window (8s), capped at 60s.
// 1 handed over (update_applying_now set); 0 not, and why; -1 the app or the machine on its way out, the helper ended
// (up to the handover it has changed nothing: it waits for this process to be gone first).
static int update_spawn_accept(const WCHAR *exe, WCHAR *cmdline, const WCHAR *cwd, const WCHAR *accept_path,
                               WCHAR *why) {
  WCHAR alive_path[MAX_PATH * 2];
  int has_alive = update_fmt_path(alive_path, MAX_PATH * 2, L"%ls.alive", accept_path);
  DeleteFileW(accept_path);
  if (has_alive) DeleteFileW(alive_path);
  update_child c;
  DWORD err = 0;
  if (!update_child_start(exe, cmdline, cwd, CREATE_NO_WINDOW | DETACHED_PROCESS | CREATE_NEW_PROCESS_GROUP, &c, &err)) {
    _snwprintf(why, 300, L"failed to launch updater helper (%lu)", err);
    return 0;
  }
  ULONGLONG start_ms = GetTickCount64();
  ULONGLONG last_beat_ms = start_ms;
  ULONGLONG max_deadline = start_ms + (ULONGLONG)(MB_WIN_UPDATER_ACCEPT_MAX_MS);
  FILETIME last_ft = {0, 0};
  int saw_alive = 0, accepted = 0, exited = 0, result = 0;
  while (!update_must_stop()) {
    exited = WaitForSingleObject(c.pi.hProcess, 20) == WAIT_OBJECT_0;
    accepted = GetFileAttributesW(accept_path) != INVALID_FILE_ATTRIBUTES;
    if (accepted || exited) break;
    ULONGLONG now_ms = GetTickCount64();
    if (has_alive) {
      WIN32_FILE_ATTRIBUTE_DATA fa;
      if (GetFileAttributesExW(alive_path, GetFileExInfoStandard, &fa)) {
        if (!saw_alive || fa.ftLastWriteTime.dwLowDateTime != last_ft.dwLowDateTime ||
            fa.ftLastWriteTime.dwHighDateTime != last_ft.dwHighDateTime) {
          saw_alive = 1;
          last_ft = fa.ftLastWriteTime;
          last_beat_ms = now_ms;
        }
      }
    }
    if (now_ms >= max_deadline || (now_ms - last_beat_ms) >= (ULONGLONG)(MB_WIN_UPDATER_ACCEPT_TIMEOUT_MS)) break;
  }
  if (accepted) {
    int handed = update_hand_over(&c);
    result = handed == 1 ? 1 : handed == 0 ? -1 : 0;
    if (!result) lstrcpynW(why, L"updater helper could not be let go of", 300);
  } else if (exited) {
    DWORD ec = 1;
    GetExitCodeProcess(c.pi.hProcess, &ec);
    _snwprintf(why, 300, L"updater helper rejected handoff (status %lu)", (unsigned long)ec);
  } else if (update_must_stop()) {
    result = -1;
  } else {
    lstrcpynW(why, L"updater helper did not confirm preflight in time", 300);
  }
  update_child_close(&c, result != 1 && !exited);
  DeleteFileW(accept_path);
  if (has_alive) DeleteFileW(alive_path);
  return result;
}

static int update_write_pending_apply(const WCHAR *archive_path, const char *sha256, const WCHAR *target_dir,
                                      const WCHAR *exe_name, long long new_build, int32_t prev_build, int attempts) {
  WCHAR sdir[MAX_PATH * 2], ppath[MAX_PATH * 2];
  if (!update_state_dir(sdir, MAX_PATH * 2) || !update_pending_apply_path(ppath, MAX_PATH * 2)) return 0;
  SHCreateDirectoryExW(NULL, sdir, NULL);
  const size_t cap = 8192;
  char *buf = (char *)malloc(cap);
  if (!buf) return 0;
  size_t o = 0;
  int n = snprintf(buf + o, cap - o, "{\"archivePath\":\"");
  if (n < 0 || (size_t)n >= cap - o) { free(buf); return 0; }
  o += (size_t)n;
  if (!update_json_escape_wide(buf, &o, cap, archive_path)) { free(buf); return 0; }
  n = snprintf(buf + o, cap - o, "\",\"sha256\":\"%s\",\"targetDir\":\"", sha256);
  if (n < 0 || (size_t)n >= cap - o) { free(buf); return 0; }
  o += (size_t)n;
  if (!update_json_escape_wide(buf, &o, cap, target_dir)) { free(buf); return 0; }
  n = snprintf(buf + o, cap - o, "\",\"exeName\":\"");
  if (n < 0 || (size_t)n >= cap - o) { free(buf); return 0; }
  o += (size_t)n;
  if (!update_json_escape_wide(buf, &o, cap, exe_name)) { free(buf); return 0; }
  n = snprintf(buf + o, cap - o, "\",\"build\":%lld,\"prevBuild\":%d,\"attempts\":%d}\n",
               new_build, (int)prev_build, attempts);
  if (n < 0 || (size_t)n >= cap - o) { free(buf); return 0; }
  o += (size_t)n;
  int ok = update_write_utf8_atomic(ppath, buf, o);
  free(buf);
  return ok;
}

// ---- opened while an update is being put in place ----

// Longest a start waits for one: the files or directories renamed (about a second, up to 5 s more for each held by
// another program: updater_cli's rename_retry), then the new build's window. A new build still without one by then runs
// on and is not ended for it; it is the app's one run already, and this start hands over to it as any other does.
#ifndef UPDATE_START_WAIT_MS
#define UPDATE_START_WAIT_MS 30000
#endif
// A trial that ended: how long its updater, which looks every 25 ms, has to take its lock and see to it.
#ifndef UPDATE_START_GRACE_MS
#define UPDATE_START_GRACE_MS 2000
#endif

static int update_pid_alive(long long pid) {
  if (pid <= 0 || pid > 0xffffffffLL) return 0;
  HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, (DWORD)pid);
  if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
  int alive = WaitForSingleObject(h, 0) == WAIT_TIMEOUT;
  CloseHandle(h);
  return alive;
}

// Where an update is, as the journal says it: 0 none being put in place, 1 its files or their way back, 2 the new build
// tried (`pid` its process, 0 not said yet), 3 tried and it is this very process, started by the updater (its nonce).
static int update_under_way(long long *pid) {
  *pid = 0;
  char *txt = update_read_journal_text();
  if (!txt) return 0;
  const char *p = txt;
  jv root;
  memset(&root, 0, sizeof root);
  int at = 0;
  if (jparse(&p, &root, 0) && root.kind == 'o') {
    const char *phase = jtext(&root, "phase");
    if (!strcmp(phase, "swapping") || !strcmp(phase, "rolling_back")) at = 1;
    if (!strcmp(phase, "trial")) {
      at = 2;
      const jv *tp = jget(&root, "trialPid");
      if (tp && tp->kind == 'n' && tp->s) *pid = _strtoi64(tp->s, NULL, 10);
      WCHAR nonce[80];
      char mine[80] = "";
      DWORD n = GetEnvironmentVariableW(L"INVAR_UPDATER_NONCE", nonce, 80);
      if (n > 0 && n < 80) WideCharToMultiByte(CP_UTF8, 0, nonce, -1, mine, sizeof mine, NULL, NULL);
      mine[sizeof mine - 1] = 0;
      if ((mine[0] && !strcmp(mine, jtext(&root, "trialNonce"))) || *pid == (long long)GetCurrentProcessId()) at = 3;
    }
  }
  jv_free(&root);
  free(txt);
  return at;
}

// (a run by a script or a driver: no part of an update)
static int update_scripted(void) {
  const WCHAR *sc = invar_wgetenv(L"INVAR_SCRIPT");
  const WCHAR *dr = invar_wgetenv(L"INVAR_DRIVE");
  const WCHAR *drb = invar_wgetenv(L"INVAR_DRIVE_B64");
  return (sc && *sc) || (dr && *dr) || (drb && *drb);
}

// This start waits out an update being put in place. 0: go on as any start does (none under way; one cut off, for
// update_startup_check; the app's window there, for life_single to hand to; or the time is up). 1: it is over, and the
// program at this path may be another than the one that runs here: to be started again.
static int update_wait_out(const WCHAR *sdir) {
  ULONGLONG began = GetTickCount64(), ended = 0;
  for (int waited = 0;; waited = 1) {
    // (the lock before the journal: what the updater wrote before it let go is then what is read)
    int held = update_helper_lock_held(sdir);
    long long pid;
    int at = update_under_way(&pid);
    if (at == 3) return 0;
    // While the updater still holds its lock, a missing or half-written journal is not the end of the update.
    if (at == 0 && !held) return waited && !life_window_there();
    ULONGLONG now = GetTickCount64();
    int alive = at == 2 && update_pid_alive(pid);
    if (alive && (single_instance_disabled() || life_window_there())) return 0;
    if (held || alive) {
      ended = 0;
    } else {
      if (at == 1 || pid <= 0) return 0;
      if (!ended) ended = now;
      if (now - ended >= UPDATE_START_GRACE_MS) return 0;
    }
    if (now - began >= UPDATE_START_WAIT_MS) {
      update_log(L"start: the update is still being put in place after %d s; going on", UPDATE_START_WAIT_MS / 1000);
      return 0;
    }
    if (!waited) update_log(L"start: an update is being put in place; waiting for it");
    Sleep(50);
  }
}

// The program at this one's path run in its stead, with what this one was started with (a link, above all).
static int update_start_again(void) {
  WCHAR exe[MAX_PATH * 2];
  WCHAR *cmd = _wcsdup(GetCommandLineW());
  STARTUPINFOW was, si;
  PROCESS_INFORMATION pi;
  memset(&si, 0, sizeof si);
  si.cb = sizeof si;
  GetStartupInfoW(&was);
  // (how its window is to be shown, as a shortcut says it)
  si.dwFlags = was.dwFlags & STARTF_USESHOWWINDOW;
  si.wShowWindow = was.wShowWindow;
  BOOL ok = FALSE;
  DWORD err = 0;
  if (cmd && launcher_exe_path(exe, MAX_PATH * 2)) {
    SetEnvironmentVariableW(L"INVAR_UPDATE_WAITED", L"1");
    ok = CreateProcessW(exe, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    err = ok ? 0 : GetLastError();
    SetEnvironmentVariableW(L"INVAR_UPDATE_WAITED", NULL);
  }
  free(cmd);
  if (!ok) {
    update_log(L"start: not started again (%lu); going on", err);
    return 0;
  }
  AllowSetForegroundWindow(pi.dwProcessId);
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  update_log(L"start: the update is over; started again as %lu", (unsigned long)pi.dwProcessId);
  return 1;
}

// The app opened by its person while its update is being put in place, before it becomes the app's one run (win_life.h
// life_ensure_started). Were it to become that run, the new build the updater starts would hand over to it and end,
// which the updater takes for a build that crashed: rolled back and quarantined, nothing being wrong with it. So this
// one waits, running none of the app's code. 1: another was started in its stead, and this process is to end.
static int update_start_wait(void) {
  // (one started so waits for nothing and starts nothing: at most one more process, whatever the journal says)
  int again = GetEnvironmentVariableW(L"INVAR_UPDATE_WAITED", NULL, 0) != 0;
  SetEnvironmentVariableW(L"INVAR_UPDATE_WAITED", NULL);
  WCHAR sdir[MAX_PATH * 2];
  if (again || win_is_embedded_dll() || mb_host_app_version() <= 0 || window_run() || update_scripted() ||
      !update_state_dir(sdir, MAX_PATH * 2))
    return 0;
  return update_wait_out(sdir) && update_start_again();
}

// Startup recovery & deferred next-launch portable `.zip` handoff (called before creating any window).
// Returns 1 when external helper accepted handoff and this process should terminate immediately.
// Zero process spawns on normal startup (`idle`/`committed`/absent journal and no `pending-apply.json`).
static int update_startup_check(void) {
  int32_t cur = mb_host_app_version();
  if (cur <= 0 || window_run() || update_scripted()) return 0;

  WCHAR sdir[MAX_PATH * 2], root[MAX_PATH * 2], exe_name[MAX_PATH];
  int fixed = 0;
  if (!update_state_dir(sdir, MAX_PATH * 2) || !update_install_root(root, MAX_PATH * 2, &fixed) ||
      !update_self_exe_name(exe_name, MAX_PATH))
    return 0;

  // (the lock before the journal: the updater writes this process's PID down and then lets go. Read the other way round,
  // a new build it starts could see no PID and then a free lock, and have its own sound update rolled back)
  int held = update_helper_lock_held(sdir);
  char phase[32] = "";
  long long trial_build = 0, trial_pid = 0;
  char *jtxt = update_read_journal_text();
  if (jtxt) {
    const char *p = jtxt;
    jv jroot;
    memset(&jroot, 0, sizeof jroot);
    if (jparse(&p, &jroot, 0) && jroot.kind == 'o') {
      const char *ph = jtext(&jroot, "phase");
      if (ph) lstrcpynA(phase, ph, sizeof phase);
      const jv *tb = jget(&jroot, "trialBuild");
      if (tb && tb->kind == 'n' && tb->s) trial_build = _strtoi64(tb->s, NULL, 10);
      const jv *tp = jget(&jroot, "trialPid");
      if (tp && tp->kind == 'n' && tp->s) trial_pid = _strtoi64(tp->s, NULL, 10);
    }
    jv_free(&jroot);
    free(jtxt);
  }

  // 1. Interrupted swap/rollback or orphaned trial recovery.
  int need_recover = 0;
  int force_rollback_trial = 0;
  if (!strcmp(phase, "swapping") || !strcmp(phase, "rolling_back")) {
    need_recover = 1;
  } else if (!strcmp(phase, "trial")) {
    if (trial_build != (long long)cur) need_recover = 1;
    else if (trial_pid > 0 && trial_pid != (long long)GetCurrentProcessId()) need_recover = 1;
    else if (trial_pid <= 0 && !held) {
      need_recover = 1;
      force_rollback_trial = 1;
    }
  }
  if (need_recover) {
    WCHAR helper[MAX_PATH * 2], accept_path[MAX_PATH * 2], cmd[MAX_PATH * 8], why[300] = L"";
    if (update_prepare_helper_copy(helper, MAX_PATH * 2, why) &&
        update_fmt_path(accept_path, MAX_PATH * 2, L"%ls\\.recover-accept-%lu-%llu", sdir,
                        (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64()) &&
        update_fmt_path(cmd, MAX_PATH * 8,
                        force_rollback_trial
                            ? L"\"%ls\" recover --state-dir \"%ls\" --caller-pid %lu --reopen 1 --force-rollback-trial --exe-name \"%ls\" --accept-file \"%ls\""
                            : L"\"%ls\" recover --state-dir \"%ls\" --caller-pid %lu --reopen 1 --exe-name \"%ls\" --accept-file \"%ls\"",
                        helper, sdir, (unsigned long)GetCurrentProcessId(), exe_name, accept_path)) {
      if (update_spawn_accept(helper, cmd, sdir, accept_path, why) == 1) {
        update_log(L"startup recovery accepted handoff for phase %hs; exiting for restore", phase);
        return 1;
      }
      update_log(L"startup recovery finished/rejected for phase %hs (%ls)", phase, why);
    }
    return 0;
  }

  // 2. Deferred next-launch `.zip` handoff from `pending-apply.json`.
  if (!phase[0] || !strcmp(phase, "idle") || !strcmp(phase, "committed")) {
    WCHAR ppath[MAX_PATH * 2];
    if (!update_pending_apply_path(ppath, MAX_PATH * 2)) return 0;
    char *ptxt = update_read_utf8_file(ppath);
    if (!ptxt) return 0;
    const char *p = ptxt;
    jv pa;
    memset(&pa, 0, sizeof pa);
    WCHAR archive_w[MAX_PATH * 2] = L"", target_w[MAX_PATH * 2] = L"", exe_w[MAX_PATH] = L"";
    char sha[65] = "";
    long long new_build = 0;
    int attempts = 0;
    int parsed = 0;
    if (jparse(&p, &pa, 0) && pa.kind == 'o') {
      const char *ap = jtext(&pa, "archivePath");
      const char *sh = jtext(&pa, "sha256");
      const char *td = jtext(&pa, "targetDir");
      const char *en = jtext(&pa, "exeName");
      const jv *nb = jget(&pa, "build");
      const jv *at = jget(&pa, "attempts");
      if (ap && *ap) MultiByteToWideChar(CP_UTF8, 0, ap, -1, archive_w, MAX_PATH * 2);
      if (td && *td) MultiByteToWideChar(CP_UTF8, 0, td, -1, target_w, MAX_PATH * 2);
      if (en && *en) MultiByteToWideChar(CP_UTF8, 0, en, -1, exe_w, MAX_PATH);
      if (sh && strlen(sh) == 64) lstrcpynA(sha, sh, 65);
      if (nb && nb->kind == 'n' && nb->s) new_build = _strtoi64(nb->s, NULL, 10);
      if (at && at->kind == 'n' && at->s) attempts = (int)_strtoi64(at->s, NULL, 10);
      parsed = 1;
    }
    jv_free(&pa);
    free(ptxt);
    if (!parsed) {
      DeleteFileW(ppath);
      return 0;
    }
    if (attempts >= 3) {
      DeleteFileW(ppath);
      update_log(L"deferred pending-apply exceeded 3 attempts; clearing pending-apply.json");
      return 0;
    }
    // Only consume if targetDir matches this installation.
    if (target_w[0] && _wcsicmp(target_w, root) != 0) return 0;
    if (!archive_w[0] || !sha[0] || new_build <= (long long)cur || update_is_bad_build(new_build) ||
        GetFileAttributesW(archive_w) == INVALID_FILE_ATTRIBUTES) {
      DeleteFileW(ppath);
      return 0;
    }
    char sum[65];
    file_sha256(archive_w, sum);
    if (!sum[0] || _stricmp(sum, sha) != 0) {
      DeleteFileW(ppath);
      DeleteFileW(archive_w);
      update_log(L"deferred pending-apply rejected: SHA-256 mismatch for %ls", archive_w);
      return 0;
    }
    const WCHAR *use_exe = exe_w[0] ? exe_w : exe_name;
    WCHAR helper[MAX_PATH * 2], accept_path[MAX_PATH * 2], cmd[MAX_PATH * 10], why[300] = L"";
    if (!update_prepare_helper_copy(helper, MAX_PATH * 2, why)) {
      DeleteFileW(ppath);
      update_log(L"deferred pending-apply skipped: %ls", why);
      return 0;
    }
    if (update_fmt_path(accept_path, MAX_PATH * 2, L"%ls\\.apply-accept-%lu-%llu", sdir,
                        (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64()) &&
        update_apply_command(cmd, MAX_PATH * 10, helper, sdir, root, fixed, use_exe, archive_w, sha, new_build,
                             accept_path)) {
      if (update_spawn_accept(helper, cmd, sdir, accept_path, why) == 1) {
        DeleteFileW(ppath);
        update_log(L"deferred next-launch apply-win accepted for build %lld; exiting", new_build);
        return 1;
      }
      if (wcsstr(why, L"in time") && (attempts + 1) < 3) {
        update_write_pending_apply(archive_w, sha, root, use_exe, new_build, cur, attempts + 1);
      } else {
        DeleteFileW(ppath);
      }
      update_log(L"deferred next-launch apply-win rejected (%ls); continuing in build %d", why, (int)cur);
    }
  }
  return 0;
}

// The update checked: its installer started, or the next start told of it.
static void update_quit_start(const WCHAR *file, const WCHAR *dir, const char *want_sha) {
  WCHAR root[MAX_PATH * 2], command[MAX_PATH * 5];
  // Portable `.zip` branch: NEVER call `CreateProcessW` on quit; record `pending-apply.json` for next launch.
  if (update_is_zip_path(file)) {
    WCHAR exe_name[MAX_PATH];
    int32_t cur = mb_host_app_version();
    long long new_build = update_build_from_filename(file);
    if (new_build <= (long long)cur) {
      update_log(L"skipping deferred portable update for %ls: archive missing valid newer build number", file);
      return;
    }
    if (update_install_root(root, MAX_PATH * 2, NULL) && update_self_exe_name(exe_name, MAX_PATH) &&
        update_write_pending_apply(file, want_sha, root, exe_name, new_build, cur, 0)) {
      update_log(L"recorded deferred next-launch portable update for build %lld (%ls)", new_build, file);
    } else {
      update_log(L"failed to record deferred next-launch portable update for %ls", file);
    }
    return;
  }
  int has_root = update_install_root(root, MAX_PATH * 2, NULL);
  int ok = has_root ? update_fmt_path(command, MAX_PATH * 5, L"\"%ls\" --updated /S \"/D=%ls\"", file, root)
                    : update_fmt_path(command, MAX_PATH * 5, L"\"%ls\" --updated /S", file);
  if (!ok) {
    update_log(L"not run as this one quits: update path too long");
    return;
  }
  STARTUPINFOW si;
  memset(&si, 0, sizeof si);
  si.cb = sizeof si;
  PROCESS_INFORMATION pi;
  memset(&pi, 0, sizeof pi);
  if (CreateProcessW(file, command, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, dir, &si, &pi)) {
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    update_log(L"%ls run as this one quits", file);
  }
}

// The app's thread, which has 2 s to be gone in (win_quit_failsafe_thread): a package held since it was checked is not
// read again, only one that could not be is.
static void update_on_quit(void) {
  if (update_powering_off_now() || InterlockedCompareExchange(&update_applying_now, 0, 0) != 0 || window_run()) return;
  WCHAR file[MAX_PATH * 2], dir[MAX_PATH];
  char want_sha[65] = "";
  // (one being applied and not handed over yet is taken back: the app was closed, so its update waits for the next
  // start, as any ready one does; the apply's thread finds the app leaving and hands nothing over)
  AcquireSRWLockExclusive(&update_lock);
  int ready = (!strcmp(update_phase, "ready") || !strcmp(update_phase, "installing")) && update_ready[0] &&
              InterlockedCompareExchange(&update_applying_now, 0, 0) == 0;
  lstrcpynW(file, update_ready, MAX_PATH * 2);
  lstrcpynW(dir, update_ready_dir, MAX_PATH);
  lstrcpynA(want_sha, update_ready_sha256, 65);
  HANDLE held = update_held;
  update_ready[0] = 0;
  update_ready_sha256[0] = 0;
  update_held = NULL;
  ReleaseSRWLockExclusive(&update_lock);
  if (ready && !held) {
    char sum[65];
    UPDATE_APPLY_SHA256(file, sum);
    if (!want_sha[0] || !sum[0] || _stricmp(sum, want_sha) != 0) {
      DeleteFileW(file);
      update_log(L"refusing quit-time stage of %ls: SHA-256 mismatch before exec", file);
      ready = 0;
    }
  }
  if (ready) update_quit_start(file, dir, want_sha);
  if (held) CloseHandle(held);
}

void mb_host_update_fetch(moonbit_string_t url, moonbit_string_t sha256, double size, moonbit_string_t name, int32_t now,
                          moonbit_string_t delta) {
  // (no network here is told apart as costing more: `now` only says the person asked)
  if (mb_host_app_version() <= 0 || InterlockedCompareExchange(&update_working, 1, 0) != 0) return;
  update_job *j = (update_job *)calloc(1, sizeof *j);
  if (!j) {
    InterlockedExchange(&update_working, 0);
    return;
  }
  int un = Moonbit_array_length(url), nn = Moonbit_array_length(name), sn = Moonbit_array_length(sha256);
  j->url = (WCHAR *)calloc((size_t)un + 1, sizeof(WCHAR));
  j->name = (WCHAR *)calloc((size_t)nn + 1, sizeof(WCHAR));
  if (!j->url || !j->name || sn != 64) {
    free(j->url), free(j->name), free(j);
    InterlockedExchange(&update_working, 0);
    return;
  }
  memcpy(j->url, url, (size_t)un * sizeof(WCHAR));
  // (its last part: a name, nothing of a path)
  for (int i = 0; i < nn; i++) j->name[i] = (WCHAR)name[i];
  WCHAR *slash = wcspbrk(j->name, L"/\\:");
  for (WCHAR *at = slash; at; at = wcspbrk(at + 1, L"/\\:")) slash = at;
  if (slash) memmove(j->name, slash + 1, (wcslen(slash + 1) + 1) * sizeof(WCHAR));
  if (!j->name[0] || !wcscmp(j->name, L"..")) {
    free(j->url), free(j->name), free(j);
    InterlockedExchange(&update_working, 0);
    return;
  }
  // Skip builds quarantined in `state.json["badBuilds"]` before downloading to prevent infinite crash loops.
  long long hinted = update_build_from_filename(j->name);
  if (hinted > 0 && update_is_bad_build(hinted)) {
    update_log(L"skipping fetch of %ls: build %lld was quarantined after a previous failed update", j->name, hinted);
    // (a check of its own stays quiet; the person's press is told why, never a key that does nothing)
    if (now) {
      AcquireSRWLockExclusive(&update_lock);
      lstrcpynW(update_file, j->name, MAX_PATH);
      ReleaseSRWLockExclusive(&update_lock);
      update_say("failed", -1, L"quarantined");
    }
    free(j->url), free(j->name), free(j);
    InterlockedExchange(&update_working, 0);
    return;
  }
  // (installing any build, or this build already ready)
  AcquireSRWLockShared(&update_lock);
  int skip = !strcmp(update_phase, "installing") ||
             (!wcscmp(j->name, update_file) && !strcmp(update_phase, "ready"));
  ReleaseSRWLockShared(&update_lock);
  if (skip) {
    free(j->url), free(j->name), free(j);
    InterlockedExchange(&update_working, 0);
    return;
  }
  AcquireSRWLockExclusive(&update_lock);
  lstrcpynW(update_file, j->name, MAX_PATH);
  update_ready[0] = 0;
  ReleaseSRWLockExclusive(&update_lock);
  update_let_go();  // (the download clears it away)
  for (int i = 0; i < 64; i++) j->sha256[i] = (char)sha256[i];
  j->size = (ULONGLONG)size;
  // the delta's JSON as UTF-8 ("" none)
  int dn = Moonbit_array_length(delta);
  int du = dn ? WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)delta, dn, NULL, 0, NULL, NULL) : 0;
  j->delta = (char *)malloc((size_t)du + 1);
  if (j->delta) {
    if (du) WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)delta, dn, j->delta, du, NULL, NULL);
    j->delta[du] = 0;
  }
  update_say("downloading", -1, NULL);
  HANDLE t = CreateThread(NULL, 0, update_thread, j, 0, NULL);
  if (t) CloseHandle(t);
  else {
    free(j->url);
    free(j->name);
    free(j->delta);
    free(j);
    update_say("failed", -1, L"no thread");
  }
}

typedef struct {
  WCHAR file[MAX_PATH * 2], dir[MAX_PATH];
  char sha256[65];
} update_apply_job;

// The apply given up: said as failed, and why (nothing left ready).
static void update_apply_failed(const WCHAR *why) {
  AcquireSRWLockExclusive(&update_lock);
  update_ready[0] = 0;
  update_ready_sha256[0] = 0;
  ReleaseSRWLockExclusive(&update_lock);
  update_let_go();
  update_say("failed", -1, why);
}

// The apply stopped by the app or the machine on its way out: ready as before it, for update_on_quit, or for the person
// where the quit or the shutdown is called off.
static void update_apply_back(const WCHAR *file) {
  update_log(L"%ls not applied: the app or the system is on its way out", file);
  update_say("ready", -1, NULL);
}

// The file checked, right before a program is started with it: 1, or 0 with how it goes said. Where it is held
// (update_held) it stays so till this process ends, so nothing changes it between this and the program's start.
static int update_apply_checked(const update_apply_job *j) {
  char sum[65];
  UPDATE_APPLY_SHA256(j->file, sum);
  if (update_must_stop()) {
    update_apply_back(j->file);
    return 0;
  }
  if (!j->sha256[0] || !sum[0] || _stricmp(sum, j->sha256) != 0) {
    update_let_go();
    DeleteFileW(j->file);
    update_log(L"refusing apply of %ls: SHA-256 mismatch before exec", j->file);
    update_apply_failed(L"installer changed before apply (SHA-256)");
    return 0;
  }
  return 1;
}

// `.zip`: copy helper outside install dir, launch `apply-win` with preflight `--accept-file` handshake, and
// only quit the running app once the helper confirms preflight acceptance.
static void update_apply_zip(const update_apply_job *j) {
  WCHAR root[MAX_PATH * 2], why[300] = L"";
  WCHAR sdir[MAX_PATH * 2], exe_name[MAX_PATH], helper[MAX_PATH * 2], accept_path[MAX_PATH * 2], cmd[MAX_PATH * 10];
  int32_t cur = mb_host_app_version();
  long long new_build = update_build_from_filename(j->file);
  if (new_build <= (long long)cur) {
    update_log(L"refusing apply of %ls: archive missing valid newer build number", j->file);
    update_apply_failed(L"update archive missing valid newer build number");
    return;
  }
  if (update_is_bad_build(new_build)) {
    _snwprintf(why, 300, L"build %lld was quarantined after a previous failed update", new_build);
    update_log(L"refusing apply of %ls: %ls", j->file, why);
    update_apply_failed(why);
    return;
  }
  int fixed = 0;
  if (!update_state_dir(sdir, MAX_PATH * 2) || !update_install_root(root, MAX_PATH * 2, &fixed) ||
      !update_self_exe_name(exe_name, MAX_PATH)) {
    update_log(L"failed: update path too long");
    update_apply_failed(L"update path too long");
    return;
  }
  if (!update_prepare_helper_copy(helper, MAX_PATH * 2, why)) {
    update_log(L"failed: %ls", why);
    update_apply_failed(why);
    return;
  }
  if (!update_fmt_path(accept_path, MAX_PATH * 2, L"%ls\\.apply-accept-%lu-%llu", sdir,
                       (unsigned long)GetCurrentProcessId(), (unsigned long long)GetTickCount64()) ||
      !update_apply_command(cmd, MAX_PATH * 10, helper, sdir, root, fixed, exe_name, j->file, j->sha256, new_build,
                            accept_path)) {
    update_log(L"failed: update command too long");
    update_apply_failed(L"update command too long");
    return;
  }
  if (!update_apply_checked(j)) return;
  int handed = update_spawn_accept(helper, cmd, sdir, accept_path, why);
  if (handed == 1) {
    update_log(L"apply-win accepted handoff for %ls (build %lld): this one quits", j->file, new_build);
    post_app(WM_MB_QUIT, 0, 0);
  } else if (handed < 0) {
    update_apply_back(j->file);
  } else {
    update_log(L"apply-win rejected handoff: %ls", why);
    update_apply_failed(why);
  }
}

// `.exe` installer: run with `--wait-pid` and `/D=<install_dir>` so custom install directories stay intact, it waits for
// this process to exit, puts the new build in the install root and opens it.
static void update_apply_exe(const update_apply_job *j) {
  WCHAR root[MAX_PATH * 2], command[MAX_PATH * 5], why[300] = L"";
  int has_root = update_install_root(root, MAX_PATH * 2, NULL);
  int ok = has_root
               ? update_fmt_path(command, MAX_PATH * 5, L"\"%ls\" --updated /S --force-run --wait-pid %lu \"/D=%ls\"",
                                 j->file, (unsigned long)GetCurrentProcessId(), root)
               : update_fmt_path(command, MAX_PATH * 5, L"\"%ls\" --updated /S --force-run --wait-pid %lu", j->file,
                                 (unsigned long)GetCurrentProcessId());
  if (!ok) {
    update_log(L"failed: update path too long");
    update_apply_failed(L"update path too long");
    return;
  }
  if (!update_apply_checked(j)) return;
  // (held till it is handed over: CreateProcessW alone can take seconds, and the app may be closed meanwhile)
  update_child c;
  DWORD err = 0;
  if (!update_child_start(j->file, command, j->dir, CREATE_NO_WINDOW | CREATE_SUSPENDED, &c, &err)) {
    _snwprintf(why, 300, L"the installer did not start (%lu)", err);
    update_log(L"failed: %ls", why);
    update_apply_failed(why);
    return;
  }
  int handed = update_hand_over(&c);
  err = GetLastError();
  update_child_close(&c, handed != 1);
  if (handed == 1) {
    update_log(L"%ls run: this one quits", j->file);
    post_app(WM_MB_QUIT, 0, 0);
  } else if (handed == 0) {
    update_apply_back(j->file);
  } else {
    _snwprintf(why, 300, L"the installer did not start (%lu)", err);
    update_log(L"failed: %ls", why);
    update_apply_failed(why);
  }
}

static DWORD WINAPI update_apply_thread(void *arg) {
  update_apply_job *j = (update_apply_job *)arg;
  if (update_is_zip_path(j->file)) update_apply_zip(j);
  else update_apply_exe(j);
  free(j);
  return 0;
}

// On the app's thread only the phase: a package of a hundred megabytes and more is read whole to be checked, and a
// program's start can take seconds (update_apply_thread).
void mb_host_update_apply(moonbit_string_t said) {
  (void)said;  // (opened again here: nothing to say)
  if (update_powering_off_now()) {
    update_log(L"refusing update apply during system shutdown/logoff");
    return;
  }
  update_apply_job *j = (update_apply_job *)calloc(1, sizeof *j);
  AcquireSRWLockExclusive(&update_lock);
  int ready = !strcmp(update_phase, "ready") && update_ready[0];
  if (ready) {
    // (update_ready kept: what update_on_quit takes back where the app is closed before the update is handed over)
    if (j) {
      lstrcpynW(j->file, update_ready, MAX_PATH * 2);
      lstrcpynW(j->dir, update_ready_dir, MAX_PATH);
      lstrcpynA(j->sha256, update_ready_sha256, 65);
    }
    lstrcpynA(update_phase, "installing", sizeof update_phase);
    update_percent = -1;
    update_error[0] = 0;
    InterlockedExchange(&update_working, 1);
  }
  ReleaseSRWLockExclusive(&update_lock);
  if (!ready) {
    free(j);
    return;
  }
  UPDATE_SAID("installing");
  InterlockedExchange(&update_untold, 1);
  mb_app_wake();
  HANDLE t = j ? UPDATE_APPLY_THREAD(update_apply_thread, j) : NULL;
  if (t) CloseHandle(t);
  else {
    free(j);
    update_apply_failed(L"no thread");
  }
}
