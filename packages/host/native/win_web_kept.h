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
static std::wstring kept_profile(const std::string &partition) {
  return L"invar-browser-" + kept_wide(kept_hex(partition).substr(0, 16));
}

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

static void win_cookie_begin_drain(const std::string &hex);
static void win_cookie_finish_drain(const std::string &hex);

static void kept_delete_hex(const std::string &hex);

// A deletion's end, told on the main thread (mb_app_call): which, its drops as it began, whether all of it is gone.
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
    if (!mb_app_call(kept_rm_done, r)) delete r;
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
    win_cookie_finish_drain(hex);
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
  win_cookie_finish_drain(hex);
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
  v->creating = true;
  if (win_test_on_ctrl_req) win_test_on_ctrl_req(vid);
  hr = e10->CreateCoreWebView2CompositionControllerWithOptions(browser_create_parent_hwnd(v), opts.Get(),
                                                               made_when(vid).Get());
  if (FAILED(hr)) {
    View *cur = find(vid);
    if (cur && cur->creating && !cur->comp && !cur->closed && !cur->failed) {
      cur->creating = false;
      fail(cur, "its web view could not be asked for", hr);
    }
  }
}
