// Browsers' partitions kept on the device: an environment and a folder each, their deletion (win_web.h).
#pragma once

// ---- a partition kept on the device (NativeView::browser's `persistent`, a named partition's alone) ----
// Its browsers' WebView2 environment of its own, in a user data folder of its own under the app's local data
// (<the app's data folder>\browser-partitions\<its hash>: win_life.h data_root, %LOCALAPPDATA%\<the app's id, or
// invar-<this program's tag>> unless INVAR_DATA_DIR says another; browser_settings.h's
// mb_browser_partition_hash: never the partition itself), checked to be the folder WebView2 uses (a policy or
// WEBVIEW2_USER_DATA_FOLDER may make it another: then none, fail-closed), its profile not InPrivate and named by the
// hash too. Dropped (browser_drop_partition): being deleted (kept_deleting, by its hash) from then till its folder is
// gone, and so across runs by a tombstone (browser-partitions\<hash>.drop, removed once it is gone), so that a run that
// ended before never takes it up again; its data cleared at once (ClearBrowsingDataAll) where a browser of it is open;
// its folder deleted off the main thread, at once where none is, else as the last of them closes, and again as its
// browser process ends where that still held it (BrowserProcessExited, asked only then); one deletion of a store under
// way at most, a drop while it is under way counted (kept_drops) and the deletion done again once it ends. A browser
// of it opened while it is being deleted has the run's InPrivate profile of it instead, never the old folder; the
// deletions a run before did not finish are taken up again as the first browser of a run opens or a partition drops
// (kept_sweep).
struct KeptEnv {
  ComPtr<ICoreWebView2Environment> env;
  int state = 0;     // 0 not asked, 1 being made, 2 here, -1 failed
  unsigned req = 0;  // which ask of it the one being made answers (an older answer let go of)
};
static std::map<std::string, KeptEnv> &kept_envs = *new std::map<std::string, KeptEnv>();  // by partition
static unsigned kept_next_req;
// by hash: being deleted, a deletion under way, drops counted; the environments of those whose browser process held
// their folder as it was deleted, kept till that process ends
static std::set<std::string> kept_deleting, kept_deleting_now;
static std::map<std::string, unsigned> kept_drops;
struct KeptDying {
  ComPtr<ICoreWebView2Environment> env;
  EventRegistrationToken tok = {};
  bool exited = false, retried = false;
};
static std::map<std::string, KeptDying> &kept_dying = *new std::map<std::string, KeptDying>();

static std::string kept_hex(const std::string &partition) {
  char hex[65];
  mb_browser_partition_hash(partition.c_str(), NULL, hex);
  return std::string(hex, 64);
}

// The folder this app keeps its partitions in (empty: none can be had).
static std::wstring kept_root(void) {
  const wchar_t *said = mb_win_data_said();
  if (!said || !*said) {
    // (as before INVAR_DATA_DIR: only where the folder named by the id is a single folder's)
    const wchar_t *aid = mb_win_app_id();
    std::wstring id = aid && *aid ? std::wstring(aid) : app_tag().empty() ? std::wstring() : L"invar-" + app_tag();
    if (id.empty() || id.find_first_of(L"\\/:") != std::wstring::npos || id[0] == L'.') return std::wstring();
  }
  const wchar_t *root = mb_win_data_root();
  if (!root || !*root) return std::wstring();
  return std::wstring(root) + L"\\browser-partitions";
}

static std::wstring kept_wide(const std::string &ascii) { return std::wstring(ascii.begin(), ascii.end()); }

// The folder of the store of hash `hex`, and its tombstone (empty: none can be had).
static std::wstring kept_dir_hex(const std::string &hex) {
  std::wstring root = kept_root();
  return root.empty() ? root : root + L"\\" + kept_wide(hex);
}
static std::wstring kept_tomb(const std::string &hex) {
  std::wstring root = kept_root();
  return root.empty() ? root : root + L"\\" + kept_wide(hex) + L".drop";
}
static std::wstring kept_dir(const std::string &partition) { return kept_dir_hex(kept_hex(partition)); }

// `partition`'s profile name in its folder: the hash's first 16 hex digits, a partition's own even in a folder shared.
static std::wstring kept_profile_hex(const std::string &hex) { return L"invar-browser-" + kept_wide(hex.substr(0, 16)); }
static std::wstring kept_profile(const std::string &partition) { return kept_profile_hex(kept_hex(partition)); }

// A folder's path as it is compared: lower case, no separator at its end.
static std::wstring kept_norm(std::wstring p) {
  for (auto &c : p) c = c == L'/' ? L'\\' : (wchar_t)towlower(c);
  while (!p.empty() && p.back() == L'\\') p.pop_back();
  return p;
}

// Whether nothing is at `path`, for certain (one that cannot be asked about may be there).
static bool path_none(const std::wstring &path) {
  if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
  DWORD e = GetLastError();
  return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
}

// `path` and all in it deleted (a link in it, a junction, deleted itself, never followed): whether none of it is left.
static bool rm_tree(const std::wstring &path) {
  DWORD a = GetFileAttributesW(path.c_str());
  if (a == INVALID_FILE_ATTRIBUTES) return path_none(path);
  if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(path.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
  if (!(a & FILE_ATTRIBUTE_DIRECTORY)) return DeleteFileW(path.c_str()) != 0;
  bool ok = true;
  if (!(a & FILE_ATTRIBUTE_REPARSE_POINT)) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((path + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) ok = rm_tree(path + L"\\" + fd.cFileName) && ok;
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }
  return RemoveDirectoryW(path.c_str()) != 0 && ok;
}

// Whether a browser of the store of `hex` kept on the device is open and holds it: its web view made, or being made in
// its partition's generation now (one being made in a generation dropped is let go of as it is made: made_when,
// make_kept_web; it never holds the store, so never keeps it from being deleted).
static std::map<std::string, int> kept_cookie_ops_active;

static bool kept_open_views_hex(const std::string &hex) {
  for (auto &kv : views) {
    View *o = kv.second;
    if (o->kind == 5 && !o->closed && !o->failed && o->opts.persistent && kept_hex(o->partition) == hex &&
        (o->web || o->gen == browser_gen_of(o->partition)))
      return true;
  }
  return false;
}

static bool kept_open_hex(const std::string &hex) {
  auto cit = kept_cookie_ops_active.find(hex);
  if (cit != kept_cookie_ops_active.end() && cit->second > 0) return true;
  return kept_open_views_hex(hex);
}
static bool kept_open(const std::string &partition) { return kept_open_hex(kept_hex(partition)); }

// ---- a kept partition's cookies, and who has them open ----
// Chromium's network service opens a profile's cookies for itself alone. One that comes while another still has them open
// cannot read them, says nothing, and goes on with none for as long as it lives: its pages signed out, what is written in
// it lost though told as written. Another still has them for some 100 ms after a partition's last web view is closed (its
// browser process, the same one if asked for again by then, lets go of the profile), and after a browser process that was
// killed or crashed for as long as its children stay: 63 ms at the middle and 1.2 s at most of 463 on an idle machine,
// over 20 s where every core is busy. Of 591 web views opened again on a Windows runner, 112 of the 410 that came while
// the file was held had no cookies, none of the 181 others.
// So none is opened till whoever had them has let go: the views and the cookie jobs of the partition wait for that, off
// the main thread. (Not for WebView2's BrowserProcessExited: of 72 killed on an idle machine it came for 9 within 20 s,
// and it comes with the children still running.) Past kept_left_ms of it, what is asked of the cookies fails, said, and a
// view says its browser ended; the views are opened all the same once the file is let go of.
// (10 s: eight times the longest of those on an idle machine.)
static UINT kept_left_ms = 10000;  // (a test's own; from the beginning of the wait, not of each ask)
// After a partition's last web view is closed its browser process lets go of the file first and ends then. Asked for a web
// view in between it may refuse it (0x8007139f), or never answer (1 of some 1360): so its end is waited for too, for this
// long at most once the file is free.
static UINT kept_exit_ms = 2000;  // (a test's own)

// The file the cookies of the partition of `hex` are in (a profile's folder is its name's after "WV2Profile_").
static std::wstring kept_cookie_file(const std::string &hex) {
  std::wstring dir = kept_dir_hex(hex);
  return dir.empty() ? dir : dir + L"\\EBWebView\\WV2Profile_" + kept_profile_hex(hex) + L"\\Network\\Cookies";
}

// The processes that have a partition's cookies, `file`, open, this one aside. Asked by a handle for the file's
// attributes alone, which is checked against no one's sharing: a browser opening the file meanwhile is not kept out by
// it. None where the file is not there, or its file system cannot tell.
static void (*win_test_on_holders)(void);  // (a test's: told as they were asked)
static std::vector<DWORD> kept_holders(const std::wstring &file) {
  std::vector<DWORD> got;
  typedef LONG(NTAPI * Fn)(HANDLE, void *, void *, ULONG, int);
  static Fn query = (Fn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile");
  if (!query || file.empty()) return got;
  HANDLE f = CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, 0, NULL);
  if (f == INVALID_HANDLE_VALUE) return got;
  struct {  // FILE_PROCESS_IDS_USING_FILE_INFORMATION
    ULONG n;
    ULONG_PTR id[64];
  } l = {};
  void *io[2] = {};  // IO_STATUS_BLOCK
  const int kFileProcessIdsUsingFileInformation = 47;
  if (query(f, io, &l, sizeof l, kFileProcessIdsUsingFileInformation) >= 0)
    for (ULONG i = 0; i < l.n && i < 64; i++)
      if (l.id[i] != GetCurrentProcessId()) got.push_back((DWORD)l.id[i]);
  CloseHandle(f);
  if (win_test_on_holders) win_test_on_holders();
  return got;
}
static std::vector<DWORD> kept_holders(const std::string &hex) { return kept_holders(kept_cookie_file(hex)); }

struct KeptRunning {
  DWORD parent;
  bool webview;
};
static std::map<DWORD, KeptRunning> kept_running(void) {
  std::map<DWORD, KeptRunning> got;
  HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (s == INVALID_HANDLE_VALUE) return got;
  PROCESSENTRY32W e = {};
  e.dwSize = sizeof e;
  for (BOOL y = Process32FirstW(s, &e); y; y = Process32NextW(s, &e))
    got[e.th32ProcessID] = {e.th32ParentProcessID, !_wcsicmp(e.szExeFile, L"msedgewebview2.exe")};
  CloseHandle(s);
  return got;
}
// When process `pid` began (0: not to be told).
static ULONGLONG kept_began(DWORD pid) {
  FILETIME at = {}, x, y, z;
  HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!h) return 0;
  if (!GetProcessTimes(h, &at, &x, &y, &z)) at = {};
  CloseHandle(h);
  return (ULONGLONG)at.dwHighDateTime << 32 | at.dwLowDateTime;
}
// The process that began `pid`, 0 where it runs no more (its id another's by now, one that began later).
static DWORD kept_parent(const std::map<DWORD, KeptRunning> &all, DWORD pid) {
  auto it = all.find(pid);
  if (it == all.end() || !all.count(it->second.parent)) return 0;
  ULONGLONG own = kept_began(pid), up = kept_began(it->second.parent);
  return own && up && up > own ? 0 : it->second.parent;
}
// Whether the process of `h` is being ended: killed, its handle not signalled yet, which takes over 10 s on a machine whose
// every core is busy. A web view asked for in one is never made.
static bool kept_exiting(HANDLE h) {
  typedef LONG(NTAPI * Fn)(HANDLE, int, void *, ULONG, ULONG *);
  static Fn query = (Fn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationProcess");
  struct {  // PROCESS_EXTENDED_BASIC_INFORMATION
    SIZE_T size;
    void *basic[6];
    ULONG flags;
  } i = {};
  i.size = sizeof i;
  const int kProcessBasicInformation = 0;
  const ULONG kIsProcessDeleting = 4;
  return query && query(h, kProcessBasicInformation, &i, sizeof i, NULL) >= 0 && (i.flags & kIsProcessDeleting);
}
// Whether `pid` runs still: one that ended is listed for as long as anyone has a handle to it.
static bool kept_runs(DWORD pid) {
  HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
  if (!h) return GetLastError() == ERROR_ACCESS_DENIED;
  bool runs = WaitForSingleObject(h, 0) == WAIT_TIMEOUT && !kept_exiting(h);
  CloseHandle(h);
  return runs;
}
// The browser process whose network service `holder` is, 0 where it runs no more.
static DWORD kept_browser_of(const std::map<DWORD, KeptRunning> &all, DWORD holder) {
  DWORD b = kept_parent(all, holder);
  return b && all.at(b).webview && kept_runs(b) ? b : 0;
}

// Whether a partition's cookies, held `by` these processes, are held by what is on its way out. Not so by a browser process in use by another
// run of this app (it runs, and so does the app that began it; `ours` is this run's), nor by `shared`: a web view opened now
// is one more of it, its cookies with it.
static bool kept_held(const std::vector<DWORD> &by, DWORD ours, DWORD shared) {
  if (by.empty()) return false;
  auto all = kept_running();
  for (DWORD h : by) {
    DWORD b = kept_browser_of(all, h);
    if (b && b == shared) continue;
    DWORD app = b && b != ours ? kept_parent(all, b) : 0;
    if (!app || app == GetCurrentProcessId() || !kept_runs(app)) return true;
  }
  return false;
}

struct KeptLeft {  // the wait's, shared with its thread: all that one reads, as the wait began
  std::string hex;
  std::wstring file = kept_cookie_file(hex);
  UINT exit_ms = kept_exit_ms;
  DWORD ours = 0, shared = 0;
  HANDLE proc = NULL;  // a browser process to be gone as well, before anything
  HANDLE last = NULL;  // the partition's last one, to be gone as well once the file is let go of (kept_exit_ms)
  HANDLE stop = CreateEventW(NULL, TRUE, FALSE, NULL);
  explicit KeptLeft(const std::string &h) : hex(h) {}
  ~KeptLeft() {
    if (proc) CloseHandle(proc);
    if (last) CloseHandle(last);
    if (stop) CloseHandle(stop);
  }
};
struct KeptProc {
  DWORD pid = 0;  // 0: a run's before this one
  HANDLE h = NULL;
  std::shared_ptr<KeptLeft> left;  // waited for
  bool ended = false;              // WebView2 said so
  bool late = false;
  UINT_PTR timer = 0;
  std::string qkey;  // cookie jobs waiting (their queue)
};
static std::map<std::string, KeptProc> &kept_procs = *new std::map<std::string, KeptProc>();  // by hash
static std::map<std::string, DWORD> &kept_shared = *new std::map<std::string, DWORD>();  // kept_late_proc
struct KeptFreed {
  DWORD pid;     // the browser process that let go
  ULONGLONG at;  // as GetProcessTimes tells a time
};
static std::map<std::string, KeptFreed> &kept_freed = *new std::map<std::string, KeptFreed>();

// What a thread of a partition's has to tell the main thread (mb_app_call), till the web views are let go of (kept_end):
// whether it was told, `arg` its own still where it was not. No thread is waited for, so one may end during that or after
// it. It is told under a lock, so that none is once kept_end returned.
static SRWLOCK kept_tell_lock = SRWLOCK_INIT;
static bool kept_over;
// (a test's: before it, `told` -1, and after, `arg` maybe gone by then)
static std::atomic<void (*)(void (*fn)(void *), void *arg, int told)> win_test_on_tell{nullptr};
static bool kept_tell(void (*fn)(void *), void *arg) {
  auto on = win_test_on_tell.load();
  if (on) on(fn, arg, -1);
  AcquireSRWLockExclusive(&kept_tell_lock);
  bool told = !kept_over && mb_app_call(fn, arg);
  ReleaseSRWLockExclusive(&kept_tell_lock);
  if (on) on(fn, arg, told);
  return told;
}
// From now on nothing is told. What was being deleted is so till the process ends, its tombstone left: the next run's
// sweep ends it (kept_sweep).
static void kept_end(void) {
  AcquireSRWLockExclusive(&kept_tell_lock);
  kept_over = true;
  ReleaseSRWLockExclusive(&kept_tell_lock);
}

static void win_cookie_schedule_pump(const std::string &qkey);
static void kept_open_waiting(const std::string &hex);

static KeptProc kept_proc_take(const std::string &hex) {
  KeptProc p;
  auto it = kept_procs.find(hex);
  if (it == kept_procs.end()) return p;
  p = std::move(it->second);
  kept_procs.erase(it);
  if (p.left && p.left->stop) SetEvent(p.left->stop);
  if (p.timer) KillTimer(NULL, p.timer);
  if (p.h) CloseHandle(p.h);
  return p;
}

// The cookies of `hex` were found let go of by its browser process: forgotten, and since when (kept_made). The queue of the
// cookie jobs that waited.
static std::string kept_let_go(const std::string &hex) {
  FILETIME now;
  GetSystemTimeAsFileTime(&now);
  KeptProc p = kept_proc_take(hex);
  kept_freed[hex] = {p.pid, (ULONGLONG)now.dwHighDateTime << 32 | now.dwLowDateTime};
  return p.qkey;
}

// The browser process of the partition of `hex` is one no more: nothing is asked of its web views, told of it or not yet.
static void kept_views_ended(const std::string &hex) {
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->kind == 5 && v->web && v->opts.persistent && kept_hex(v->partition) == hex) v->browser_ended = true;
  }
}

// The cookies of `hex` are let go of: what waited for that goes on.
static void kept_left_done(void *p) {
  std::shared_ptr<KeptLeft> *l = (std::shared_ptr<KeptLeft> *)p;
  std::string hex = (*l)->hex;
  auto it = kept_procs.find(hex);
  if (it != kept_procs.end() && it->second.left == *l) {
    std::string qkey = kept_let_go(hex);
    kept_views_ended(hex);
    if (!qkey.empty()) win_cookie_schedule_pump(qkey);
    kept_open_waiting(hex);
  }
  delete l;
}

static void kept_left_wait(std::shared_ptr<KeptLeft> l) {
  if (l->proc) {
    HANDLE on[2] = {l->stop, l->proc};
    if (WaitForMultipleObjects(2, on, FALSE, INFINITE) == WAIT_OBJECT_0) return;
  }
  // (a file let go of tells no one: looked at. Whose it is asked each second alone, that being the dear part.)
  ULONGLONG t0 = GetTickCount64(), asked = t0;
  while (!kept_holders(l->file).empty()) {
    ULONGLONG now = GetTickCount64();
    if (now - asked >= 1000) {
      asked = now;
      if (!kept_held(kept_holders(l->file), l->ours, l->shared)) break;
    }
    if (WaitForSingleObject(l->stop, now - t0 < 2000 ? 5 : 50) == WAIT_OBJECT_0) return;
  }
  if (l->last && kept_holders(l->file).empty()) {
    HANDLE on[2] = {l->stop, l->last};
    if (WaitForMultipleObjects(2, on, FALSE, l->exit_ms) == WAIT_OBJECT_0) return;
  }
  auto *p = new std::shared_ptr<KeptLeft>(l);
  if (!kept_tell(kept_left_done, p)) delete p;
}

static bool kept_waits(View *v, const std::string &hex);
static bool kept_late(View *v) {
  if (v->kind != 5 || !v->opts.persistent) return false;
  std::string hex = kept_hex(v->partition);
  auto it = kept_procs.find(hex);
  return it != kept_procs.end() && it->second.late && kept_waits(v, hex);
}

static void kept_say_late(View *v) {
  set_browser_error(v, L"the browser before it still has its cookies: opened as it lets go of them", 4);
  v->loading = false;
  mb_host_request_frame();
}

// Whether `v` waits for its partition's cookies.
static bool kept_waits(View *v, const std::string &hex) {
  return v->kind == 5 && !v->closed && !v->failed && !v->comp && !v->creating && !v->make_after_frame &&
         v->opts.persistent && kept_hex(v->partition) == hex;
}

static VOID CALLBACK kept_late_proc(HWND, UINT, UINT_PTR id, DWORD) {
  KillTimer(NULL, id);
  for (auto &kv : kept_procs) {
    if (kv.second.timer != id) continue;
    std::string hex = kv.first;
    kv.second.timer = 0;
    // (held all the while by a browser process that runs: another run of the app has web views in it, and so may this)
    std::vector<DWORD> by = kept_holders(hex);
    DWORD b = by.empty() || kv.second.ended ? 0 : kept_browser_of(kept_running(), by[0]);
    std::string qkey = std::move(kv.second.qkey);
    kv.second.qkey.clear();
    if (b) {
      vlog("views: a browser partition's cookies still held after %u ms by a browser process that runs: shared", kept_left_ms);
      kept_proc_take(hex);
      kept_shared[hex] = b;
      kept_open_waiting(hex);
    } else {
      kv.second.late = true;
      vlog("views: a browser partition's cookies still held after %u ms by what is ending", kept_left_ms);
      for (auto &o : views)
        if (kept_waits(o.second, hex)) kept_say_late(o.second);
    }
    if (!qkey.empty()) win_cookie_schedule_pump(qkey);  // (each job told, as it is started)
    return;
  }
}

// The wait for what `p` left, `proc` to be gone as well. One under way is taken over by it, its limit as it was.
static void kept_left_begin(const std::string &hex, KeptProc &p, HANDLE proc = NULL) {
  bool more = p.left != nullptr;
  if (more && p.left->stop) SetEvent(p.left->stop);
  p.left = std::make_shared<KeptLeft>(hex);
  p.left->ours = p.pid;
  auto shared = kept_shared.find(hex);
  if (shared != kept_shared.end()) p.left->shared = shared->second;
  if (proc) DuplicateHandle(GetCurrentProcess(), proc, GetCurrentProcess(), &p.left->proc, SYNCHRONIZE, FALSE, 0);
  if (p.h) DuplicateHandle(GetCurrentProcess(), p.h, GetCurrentProcess(), &p.left->last, SYNCHRONIZE, FALSE, 0);
  if (!more) {
    p.timer = SetTimer(NULL, 0, kept_left_ms, kept_late_proc);
    p.late = !p.timer;
  }
  std::thread(kept_left_wait, p.left).detach();
}

// Whether a web view of the partition of `hex` is open or being made: what is opened now is one more of its browser's.
static bool kept_live(const std::string &hex) {
  auto ops = kept_cookie_ops_active.find(hex);
  if (ops != kept_cookie_ops_active.end() && ops->second > 0) return true;
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->kind == 5 && !v->closed && !v->browser_ended && !v->failed && (v->web || v->creating) && v->opts.persistent &&
        kept_hex(v->partition) == hex)
      return true;
  }
  return false;
}

// Whether a web view of the partition of `hex` can be opened now (KEPT_FREE); else its cookies are held by what is on
// its way out: waited for (KEPT_LEFT), or waited for too long (KEPT_LATE; still waited for).
enum { KEPT_FREE, KEPT_LEFT, KEPT_LATE };
static int kept_left(const std::string &hex) {
  auto it = kept_procs.find(hex);
  if (it == kept_procs.end() || !it->second.left) {
    bool known = it != kept_procs.end();
    bool ended = known && (it->second.ended || (it->second.h && WaitForSingleObject(it->second.h, 0) == WAIT_OBJECT_0));
    if (!ended && kept_live(hex) && !(known && it->second.h && kept_exiting(it->second.h))) return KEPT_FREE;
    // (asked once for both: a file let go of between two asks is neither held nor its browser process seen to be ending)
    std::vector<DWORD> by = kept_holders(hex);
    // (its last web view closed, the file free: the browser process is ending)
    bool ending = known && !ended && it->second.h && by.empty();
    auto shared = kept_shared.find(hex);
    if (!ending && !kept_held(by, known ? it->second.pid : 0, shared == kept_shared.end() ? 0 : shared->second)) {
      if (known) {
        std::string qkey = kept_let_go(hex);
        kept_views_ended(hex);
        if (!qkey.empty()) win_cookie_schedule_pump(qkey);
      }
      return KEPT_FREE;
    }
    kept_left_begin(hex, kept_procs[hex]);
    it = kept_procs.find(hex);
  }
  return it->second.late ? KEPT_LATE : KEPT_LEFT;
}

// WebView2 says that the browser process `pid` ended (as its pipe breaks, some ms before the process is gone by its
// handle): waited for from now.
static void kept_proc_ended(const std::string &hex, DWORD pid) {
  auto it = kept_procs.find(hex);
  if (it == kept_procs.end() || it->second.pid != pid) return;
  it->second.ended = true;
  kept_left(hex);
}

// A web view of the partition of `hex` is asked for now: a browser process shared with another run of the app (kept_shared)
// is one no more once it has ended.
static void kept_asked(const std::string &hex) {
  auto shared = kept_shared.find(hex);
  if (shared != kept_shared.end() && !kept_runs(shared->second)) kept_shared.erase(shared);
}

// A web view of the partition of `hex` was made: whether its cookies may not be had in the browser process it came up in
// (`*pid`, 0 where it cannot be told), which began while the one before it still had them. Then the caller closes it, and it
// is opened again once that process is gone too. It is told by the process alone, not by what was known as the web view was
// asked for: several are asked for at a time, and a browser process may come and go before the last of them is made.
static bool kept_made(const std::string &hex, ICoreWebView2 *web, DWORD *pid) {
  UINT32 id = 0;
  *pid = 0;
  if (!web || FAILED(web->get_BrowserProcessId(&id)) || !id) return false;
  *pid = id;
  auto it = kept_procs.find(hex);
  bool known = it != kept_procs.end(), ending = known && (it->second.left || it->second.ended), astray;
  if (known && it->second.pid == id && !ending) return false;
  auto shared = kept_shared.find(hex);
  auto freed = kept_freed.find(hex);
  if (known) {
    astray = true;  // (the one before it is waited for, or has ended with no one told)
  } else if (shared != kept_shared.end()) {
    astray = shared->second != id;
  } else if (freed != kept_freed.end() && freed->second.pid != id) {
    ULONGLONG began = kept_began(id);
    astray = began && began < freed->second.at && kept_parent(kept_running(), id) == GetCurrentProcessId();
  } else {
    astray = false;
  }
  HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
  if (!astray && !h) return false;
  KeptProc &p = kept_procs[hex];
  if (known) {
    p.ended = true;
  } else {
    p.pid = id;
    p.h = h;
  }
  if (astray) {
    kept_shared.erase(hex);
    kept_left_begin(hex, p, h);
  }
  if (known && h) CloseHandle(h);
  return astray;
}

static void win_cookie_wake(const std::string &hex);
static void win_kept_anchor_close(const std::string &hex, const std::string &next);

static void kept_delete_hex(const std::string &hex);

// A deletion's end, told on the main thread (kept_tell): which, its drops as it began, whether all of it is gone.
struct KeptRm {
  std::string hex;
  unsigned drops;
  bool ok;
};

// A deletion ended: no longer being deleted (its tombstone removed) where all of it is gone and no drop came while it
// was under way; done again where one did; where its browser process still held it, done again as that ends (asked
// now, not before: one deletion at a time); else kept as being deleted, said.
// An environment let go of whose browser process may still hold its store's folder: watched (BrowserProcessExited,
// asked before its deletion begins, so that an end between a deletion failing and the asking is never missed) till
// the store is gone; whether that process ended while a deletion was under way, and whether a deletion was done again
// for it.
static void kept_unwatch(const std::string &hex) {
  auto d = kept_dying.find(hex);
  if (d == kept_dying.end()) return;
  ComPtr<ICoreWebView2Environment5> e5;
  if (d->second.env && SUCCEEDED(d->second.env.As(&e5))) e5->remove_BrowserProcessExited(d->second.tok);
  kept_dying.erase(d);
}

static void kept_watch(const std::string &hex, ComPtr<ICoreWebView2Environment> env) {
  ComPtr<ICoreWebView2Environment5> e5;
  if (!env || FAILED(env.As(&e5))) return;
  KeptDying &d = kept_dying[hex];
  d.env = env;
  HRESULT hr = e5->add_BrowserProcessExited(
      Callback<ICoreWebView2BrowserProcessExitedEventHandler>(
          [hex](ICoreWebView2Environment *, ICoreWebView2BrowserProcessExitedEventArgs *) -> HRESULT {
            auto it = kept_dying.find(hex);
            if (it == kept_dying.end()) return S_OK;
            // (a deletion under way: done again after it, should it fail, kept_rm_done; else done now)
            if (kept_deleting_now.count(hex)) it->second.exited = true;
            else if (kept_deleting.count(hex) && !kept_open_hex(hex)) kept_delete_hex(hex);
            return S_OK;
          }).Get(),
      &d.tok);
  if (FAILED(hr)) kept_dying.erase(hex);
}

// A deletion ended: no longer being deleted (its tombstone removed, its browser process no longer watched) where all of
// it is gone and no drop came while it was under way; done again where one did, or where its browser process ended
// while it was under way (once); else kept as being deleted (done again as that process ends, where it is watched;
// else by the next run's sweep), said.
static void kept_rm_done(void *p) {
  KeptRm *r = (KeptRm *)p;
  if (kept_over) {  // (told before kept_end, come after it)
    delete r;
    return;
  }
  std::string hex = r->hex;
  kept_deleting_now.erase(hex);
  auto d = kept_dying.find(hex);
  if (r->ok && r->drops == kept_drops[hex]) {
    std::wstring tomb = kept_tomb(hex);
    if (tomb.empty() || DeleteFileW(tomb.c_str()) || GetLastError() == ERROR_FILE_NOT_FOUND) {
      kept_deleting.erase(hex);
      kept_unwatch(hex);
      vlog("views: a browser partition's store deleted from the device");
    } else {
      vlog("views: a browser partition's store deleted, its tombstone not: kept as being deleted");
    }
  } else if (r->ok) {
    if (!kept_open_hex(hex)) kept_delete_hex(hex);
  } else if (d != kept_dying.end() && d->second.exited && !d->second.retried) {
    d->second.retried = true;
    if (!kept_open_hex(hex)) kept_delete_hex(hex);
  } else {
    vlog("views: a browser partition's store not all deleted from the device%s: kept as being deleted",
         d != kept_dying.end() ? " (its browser still holds it: deleted as that ends)" : "");
  }
  delete r;
}

// The store of `hex` deleted from the device (its folder, off the main thread), unless a deletion of it is under way;
// this run's environment of it let go of, its browser process watched first (kept_watch).
static void kept_delete_hex(const std::string &hex) {
  if (kept_deleting_now.count(hex)) return;
  for (auto it = kept_envs.begin(); it != kept_envs.end(); ++it)
    if (kept_hex(it->first) == hex) {
      if (it->second.state == 2 && it->second.env && !kept_dying.count(hex)) kept_watch(hex, it->second.env);
      kept_envs.erase(it);
      break;
    }
  std::wstring dir = kept_dir_hex(hex);
  KeptRm *r = new KeptRm{hex, kept_drops[hex], true};
  kept_deleting_now.insert(hex);
  if (dir.empty()) {
    kept_rm_done(r);
    return;
  }
  std::thread([r, dir]() {
    r->ok = rm_tree(dir);
    if (!kept_tell(kept_rm_done, r)) delete r;
  }).detach();
}

static void kept_delete(const std::string &partition) { kept_delete_hex(kept_hex(partition)); }

// The deletions a run before this one did not finish (their tombstones) taken up again, once a run.
static bool kept_swept;
static void kept_sweep(void) {
  if (kept_swept) return;
  kept_swept = true;
  std::wstring root = kept_root();
  if (root.empty()) return;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((root + L"\\*.drop").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return;
  std::vector<std::string> found;
  do {
    std::wstring n = fd.cFileName;
    if (n.size() != 64 + 5 || n.substr(64) != L".drop" || n.find_first_not_of(L"0123456789abcdef") < 64) continue;
    found.push_back(std::string(n.begin(), n.begin() + 64));
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  for (auto &hex : found)
    if (!kept_deleting.count(hex)) {
      kept_deleting.insert(hex);
      kept_delete_hex(hex);
    }
}

// Whether `partition`'s store on the device is being deleted (this run, or a run before's left so: its tombstone).
static bool kept_being_deleted(const std::string &partition) {
  if (partition.empty()) return false;
  kept_sweep();
  std::string hex = kept_hex(partition);
  if (kept_deleting.count(hex)) return true;
  std::wstring tomb = kept_tomb(hex);
  return !tomb.empty() && GetFileAttributesW(tomb.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Whether nothing of `partition` is kept on the device nor about to be, so that there is nothing to delete: none being
// deleted (this run, or one before: swept already), no environment of it asked for this run (its folder is made as one
// is, before it is asked for: ensure_kept_env), and neither folder nor tombstone.
static bool kept_none(const std::string &partition, const std::string &hex) {
  if (kept_deleting.count(hex) || kept_envs.count(partition)) return false;
  std::wstring dir = kept_dir_hex(hex);
  return dir.empty() || (path_none(dir) && path_none(kept_tomb(hex)));
}

// `partition` dropped: being deleted from the device from now (its tombstone written), at once where no browser
// keeping it is open. One never kept there (an InPrivate one's every drop) writes nothing and deletes nothing.
static void kept_drop(const std::string &partition) {
  kept_sweep();
  std::string hex = kept_hex(partition);
  if (kept_none(partition, hex)) {
    win_cookie_wake(hex);
    return;
  }
  kept_deleting.insert(hex);
  kept_drops[hex]++;
  std::wstring root = kept_root(), tomb = kept_tomb(hex);
  int made = root.empty() ? ERROR_PATH_NOT_FOUND : SHCreateDirectoryExW(NULL, root.c_str(), NULL);
  HANDLE f = made == ERROR_SUCCESS || made == ERROR_ALREADY_EXISTS || made == ERROR_FILE_EXISTS
                 ? CreateFileW(tomb.c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL)
                 : INVALID_HANDLE_VALUE;
  if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
  else vlog("views: a browser partition's tombstone not written: its deletion kept for this run alone");
  win_cookie_wake(hex);
  win_kept_anchor_close(hex, "");
  if (!kept_open_hex(hex)) kept_delete_hex(hex);
}

static void win_cookie_on_kept_env(const std::string &partition, const char *why);
static void win_cookie_on_ephemeral_env(const char *why);
static void win_cookie_drop_ephemeral_anchor(const std::string &partition);
static bool win_cookie_has_ephemeral_anchor(const std::string &partition, unsigned gen);
static View *win_cookie_find_live_view(const std::string &partition, bool persistent, unsigned cur_gen);

// The browsers of `partition` kept on the device and waiting on its environment, failed (`why`) or made.
static void kept_env_came(const std::string &partition_arg, const char *why, HRESULT hr) {
  std::string partition = partition_arg;
  std::vector<int> waiting;
  for (auto &kv : views) {
    View *o = kv.second;
    if (o->kind == 5 && !o->closed && !o->failed && !o->comp && !o->creating && !o->make_after_frame &&
        o->opts.persistent && o->partition == partition)
      waiting.push_back(kv.first);
  }
  for (int vid : waiting) {
    View *o = find(vid);
    if (!o || o->kind != 5 || o->closed || o->failed || o->comp || o->creating || o->make_after_frame ||
        !o->opts.persistent || o->partition != partition)
      continue;
    if (why) fail(o, why, hr);
    else make_web(o);
  }
  win_cookie_on_kept_env(partition, why);
}

// The browsers of the partition of `hex` that waited, opened at the address each has now.
static void kept_open_waiting(const std::string &hex) {
  std::vector<int> waiting;
  for (auto &kv : views)
    if (kept_waits(kv.second, hex)) waiting.push_back(kv.first);
  for (int vid : waiting) {
    View *v = find(vid);
    if (!v || !kept_waits(v, hex)) continue;
    if (v->error_kind == 4) {
      set_browser_error(v, L"", 0);
      v->loading = true;
      mb_host_request_frame();
    }
    make_web(v);
  }
}

static void ensure_kept_env(const std::string &partition_arg) {
  std::string partition = partition_arg;
  KeptEnv &k = kept_envs[partition];
  if (k.state != 0) return;
  k.state = 1;
  k.req = ++kept_next_req;
  std::wstring dir = kept_dir(partition);
  int made_dir = dir.empty() ? ERROR_PATH_NOT_FOUND : SHCreateDirectoryExW(NULL, dir.c_str(), NULL);
  if (made_dir != ERROR_SUCCESS && made_dir != ERROR_ALREADY_EXISTS && made_dir != ERROR_FILE_EXISTS) {
    k.state = -1;
    kept_env_came(partition, "no folder for its partition kept on the device", E_FAIL);
    return;
  }
  unsigned req = k.req;
  ComPtr<ICoreWebView2EnvironmentOptions> env_opts = win_test_env_options ? win_test_env_options() : nullptr;
  HRESULT hr = win_create_env(
      dir.c_str(), env_opts.Get(),
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [partition, req, dir](HRESULT r, ICoreWebView2Environment *e) -> HRESULT {
            auto it = kept_envs.find(partition);
            // (an answer to an ask let go of: the partition dropped meanwhile, or asked again since)
            if (it == kept_envs.end() || it->second.req != req || it->second.state != 1) return S_OK;
            if (FAILED(r) || !e) {
              it->second.state = -1;
              vlog("views: no WebView2 environment for a browser partition kept on the device (0x%08lx)", (unsigned long)r);
              kept_env_came(partition, "no WebView2 environment for its partition kept on the device", r);
              return S_OK;
            }
            // (the folder WebView2 uses its own: one a policy or WEBVIEW2_USER_DATA_FOLDER put elsewhere, shared, is
            // none of this partition's, never kept in nor deleted)
            ComPtr<ICoreWebView2Environment7> e7;
            LPWSTR used = NULL;
            bool own = SUCCEEDED(e->QueryInterface(IID_PPV_ARGS(&e7))) && SUCCEEDED(e7->get_UserDataFolder(&used)) &&
                       used && kept_norm(used) == kept_norm(dir);
            CoTaskMemFree(used);
            if (!own) {
              it->second.state = -1;
              vlog("views: a browser partition's WebView2 folder is not its own: none kept on the device");
              kept_env_came(partition, "its partition's WebView2 folder is not its own (a policy or the environment "
                                       "set another): none kept on the device", E_ACCESSDENIED);
              return S_OK;
            }
            it->second.env = e;
            it->second.state = 2;
            kept_env_came(partition, NULL, S_OK);
            return S_OK;
          }).Get());
  if (FAILED(hr)) {
    auto it = kept_envs.find(partition);
    if (it != kept_envs.end() && it->second.req == req && it->second.state == 1) {
      it->second.state = -1;
      kept_env_came(partition, "no WebView2 environment for its partition kept on the device", hr);
    }
  }
}

static void make_kept_web(View *v) {
  if (browser_gen_of(v->partition) != v->gen) {
    fail(v, "its partition was dropped before it opened", E_ABORT);
    return;
  }
  int vid = v->vid;
  ensure_kept_env(v->partition);
  // CreateCoreWebView2EnvironmentWithOptions may invoke its completion handler synchronously.
  v = find(vid);
  if (!v || v->closed || v->failed || v->creating || v->comp) return;
  if (browser_gen_of(v->partition) != v->gen) {
    fail(v, "its partition was dropped before it opened", E_ABORT);
    return;
  }
  auto it = kept_envs.find(v->partition);
  if (it != kept_envs.end() && it->second.state == 1) return;
  if (it == kept_envs.end() || it->second.state < 0 || !it->second.env) {
    fail(v, "no WebView2 environment for its partition kept on the device", E_FAIL);
    return;
  }
  std::string hex = kept_hex(v->partition);
  int left = kept_left(hex);
  if (left == KEPT_LATE) kept_say_late(v);
  if (left != KEPT_FREE) return;  // (made as what its last browser process left is gone: kept_open_waiting)
  // (its environment here: its profile kept, not InPrivate, named by the partition's hash; one ask under way at most)
  ComPtr<ICoreWebView2Environment10> e10;
  ComPtr<ICoreWebView2ControllerOptions> opts;
  HRESULT hr;
  if (FAILED(hr = it->second.env.As(&e10)) || FAILED(hr = e10->CreateCoreWebView2ControllerOptions(&opts)) ||
      FAILED(hr = opts->put_IsInPrivateModeEnabled(FALSE)) ||
      FAILED(hr = opts->put_ProfileName(kept_profile(v->partition).c_str()))) {
    fail(v, "this WebView2 runtime cannot keep a browser's data apart: no browser", hr);
    return;
  }
  HWND parent = browser_create_parent_hwnd(v);
  if (!parent) {
    fail(v, "its web view has no parent window", E_FAIL);
    return;
  }
  kept_asked(hex);
  v->creating = true;
  if (win_test_on_ctrl_req) win_test_on_ctrl_req(vid);
  hr = e10->CreateCoreWebView2CompositionControllerWithOptions(parent, opts.Get(),
                                                               made_when(vid).Get());
  if (FAILED(hr)) {
    View *cur = find(vid);
    if (cur && cur->creating && !cur->comp && !cur->closed && !cur->failed) {
      cur->creating = false;
      fail(cur, "its web view could not be asked for", hr);
    }
  }
}
