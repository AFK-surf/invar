// Included by win_views.cpp. The STA owns WebView2 objects. Only paths,
// directory handles and numeric view/request ids go to worker threads.
#include "download_target.h"

struct WinDownloadTarget {
  std::vector<HANDLE> dirs;
  std::wstring stage, path, dest;

  // Hold each directory without FILE_SHARE_DELETE until publication.
  bool pin(const std::wstring &dir) {
    HANDLE h = CreateFileW(dir.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    if (h == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION info = {};
    if (!GetFileInformationByHandle(h, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
      CloseHandle(h);
      return false;
    }
    dirs.push_back(h);
    return true;
  }

  bool prepare(const std::string &save) {
    const char *name = mb_dl_leaf(save.c_str());
    if (!name) return false;
    std::wstring leaf = uri_wide(name), dir = uri_wide(save.substr(0, save.find('\n')));
    std::replace(dir.begin(), dir.end(), L'/', L'\\');
    if (leaf.empty() || dir.size() < 3 || dir[1] != L':' || dir[2] != L'\\' ||
        !((dir[0] >= L'A' && dir[0] <= L'Z') || (dir[0] >= L'a' && dir[0] <= L'z')) ||
        dir.find(L':', 2) != std::wstring::npos) return false;
    std::wstring stem = leaf.substr(0, leaf.find_first_of(L" ."));
    for (auto &ch : stem) ch = (wchar_t)towupper(ch);
    if (stem == L"CON" || stem == L"PRN" || stem == L"AUX" || stem == L"NUL" ||
        stem == L"CONIN$" || stem == L"CONOUT$" ||
        (stem.size() == 4 && (stem.substr(0, 3) == L"COM" || stem.substr(0, 3) == L"LPT") &&
         wcschr(L"0123456789\u00b9\u00b2\u00b3", stem[3]))) return false;
    if (dir.back() != L'\\') dir += L'\\';
    for (size_t pos = 2; pos < dir.size(); ++pos) {
      if (dir[pos] != L'\\') continue;
      if (pos > 2 && (dir[pos - 1] == L'\\' || dir[pos - 1] == L'.' || dir[pos - 1] == L' ')) return false;
      if (!pin(dir.substr(0, pos == 2 ? 3 : pos))) return false;
    }
    dest = dir + leaf;
    if (GetFileAttributesW(dest.c_str()) != INVALID_FILE_ATTRIBUTES || GetLastError() != ERROR_FILE_NOT_FOUND)
      return false;
    GUID guid;
    wchar_t str[40];
    if (FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid, str, 40)) return false;
    std::wstring child = dir + L".invar-" + str;
    if (child.size() + leaf.size() + 2 >= MAX_PATH || !CreateDirectoryW(child.c_str(), NULL)) return false;
    if (!pin(child)) { RemoveDirectoryW(child.c_str()); return false; }
    stage = child;
    path = stage + L"\\" + leaf;
    return true;
  }

  bool publish() {
    DWORD attr = GetFileAttributesW(path.c_str());
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) &&
           MoveFileExW(path.c_str(), dest.c_str(), 0);
  }

  ~WinDownloadTarget() {
    if (!stage.empty()) {
      // Chromium may still hold a partial file briefly after Cancel.
      for (int attempt = 0; attempt < 50; ++attempt) {
        WIN32_FIND_DATAW data;
        HANDLE h = FindFirstFileW((stage + L"\\*").c_str(), &data);
        bool busy = false;
        if (h != INVALID_HANDLE_VALUE) {
          do {
            if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
                !DeleteFileW((stage + L"\\" + data.cFileName).c_str())) busy = true;
          } while (FindNextFileW(h, &data));
          FindClose(h);
        }
        if (!busy) break;
        Sleep(20);
      }
      CloseHandle(dirs.back());
      dirs.pop_back();
      RemoveDirectoryW(stage.c_str());
    }
    for (HANDLE h : dirs) CloseHandle(h);
  }
};

struct WinDownload {
  ComPtr<ICoreWebView2DownloadStartingEventArgs> args;
  ComPtr<ICoreWebView2Deferral> deferred;
  ComPtr<ICoreWebView2DownloadOperation> op;
  EventRegistrationToken bytes = {}, state = {};
  bool has_bytes = false, has_state = false, saving = false;
  int progress = -2;
  WinDownloadTarget *target = nullptr;
};

static void download_event(View *v, int id, const wchar_t *state, int progress, const wchar_t *reason) {
  if (!v || v->closed) return;
  said_push(v, L"{\"download_event\":" + std::to_wstring(id) + L",\"state\":\"" + state +
               L"\",\"progress\":" + std::to_wstring(progress) + L",\"reason\":\"" + reason + L"\"}");
  mb_host_request_frame();
}

struct WinDownloadWork {
  int vid, id;
  WinDownloadTarget *target;
  bool publish, ok;
};

static void download_done(void *arg) {
  std::unique_ptr<WinDownloadWork> w((WinDownloadWork *)arg);
  download_event(find(w->vid), w->id, w->ok ? L"completed" : L"failed", 0,
                 w->publish ? L"destination" : L"transfer");
}

// A full message queue is transient. Retry only on the worker and stop
// when the receiving window has gone away.
static bool download_post(void (*callback)(void *), WinDownloadWork *work) {
  while (!mb_app_call(callback, work)) {
    if (GetLastError() != ERROR_NOT_ENOUGH_QUOTA) return false;
    Sleep(16);
  }
  return true;
}

static void download_cleanup(int vid, int id, WinDownloadTarget *target, bool publish) {
  std::thread([vid, id, target, publish]() {
    bool ok = publish && target->publish();
    delete target;
    if (!vid) return;
    auto *w = new WinDownloadWork{vid, id, nullptr, publish, ok};
    if (!download_post(download_done, w)) delete w;
  }).detach();
}

static void download_end(View *v, int id, bool publish, bool cancel) {
  if (!v) return;
  auto it = v->downloads.find(id);
  if (it == v->downloads.end()) return;
  auto x = it->second;
  v->downloads.erase(it);
  if (x->has_bytes) x->op->remove_BytesReceivedChanged(x->bytes);
  if (x->has_state) x->op->remove_StateChanged(x->state);
  if (x->deferred) {
    x->args->put_Cancel(TRUE);
    x->deferred->Complete();
  } else if (cancel) x->op->Cancel();
  if (x->target) download_cleanup(cancel ? 0 : v->vid, id, x->target, publish);
}

static void download_ready(void *arg) {
  std::unique_ptr<WinDownloadWork> w((WinDownloadWork *)arg);
  int vid = w->vid, id = w->id;
  View *v = find(vid);
  if (!v || !v->downloads.count(id)) {
    if (w->target) download_cleanup(0, id, w->target, false);
    return;
  }
  auto x = v->downloads.at(id);
  x->target = w->target;
  if (x->target && SUCCEEDED(x->args->put_ResultFilePath(x->target->path.c_str()))) {
    x->has_bytes = SUCCEEDED(x->op->add_BytesReceivedChanged(
        Callback<ICoreWebView2BytesReceivedChangedEventHandler>(
            [vid, id](ICoreWebView2DownloadOperation *op, IUnknown *) -> HRESULT {
              View *owner = find(vid);
              if (!owner || !owner->downloads.count(id)) return S_OK;
              auto item = owner->downloads.at(id);
              INT64 received = 0, total = 0;
              op->get_BytesReceived(&received);
              op->get_TotalBytesToReceive(&total);
              int p = total > 0 ? (int)(1000.0 * received / total) : -1;
              if (p != item->progress) {
                item->progress = p;
                download_event(owner, id, L"progress", p, L"");
              }
              return S_OK;
            }).Get(), &x->bytes));
    x->has_state = SUCCEEDED(x->op->add_StateChanged(
        Callback<ICoreWebView2StateChangedEventHandler>(
            [vid, id](ICoreWebView2DownloadOperation *op, IUnknown *) -> HRESULT {
              COREWEBVIEW2_DOWNLOAD_STATE state;
              if (FAILED(op->get_State(&state))) download_end(find(vid), id, false, false);
              else if (state != COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS)
                download_end(find(vid), id, state == COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED, false);
              return S_OK;
            }).Get(), &x->state));
    if (x->has_bytes && x->has_state && SUCCEEDED(x->args->put_Cancel(FALSE))) {
      auto deferred = x->deferred;
      x->deferred.Reset();
      x->args.Reset();
      if (SUCCEEDED(deferred->Complete())) return;
    }
  }
  download_event(v, id, L"failed", 0, L"destination");
  download_end(v, id, false, true);
}

static void download_answer(View *v, const std::string &text) {
  const char *save;
  int id = mb_dl_answer(text.c_str(), &save);
  if (!v->downloads.count(id)) return;
  if (!save) {
    download_event(v, id, L"cancelled", 0, L"");
    download_end(v, id, false, true);
    return;
  }
  auto x = v->downloads.at(id);
  if (x->saving) return;
  x->saving = true;
  int vid = v->vid;
  std::string choice(save);
  std::thread([vid, id, choice]() {
    std::unique_ptr<WinDownloadTarget> target(new WinDownloadTarget);
    if (!target->prepare(choice)) target.reset();
    auto *w = new WinDownloadWork{vid, id, target.get(), false, false};
    if (download_post(download_ready, w)) target.release();
    else delete w;
  }).detach();
}

static void download_begin(View *v, ICoreWebView2DownloadStartingEventArgs *a,
                           ICoreWebView2DownloadOperation *op, const char *scheme, const char *name) {
  if (!op || !scheme || v->downloads.size() >= 16 || v->download_seq == INT_MAX) return;
  auto x = std::make_shared<WinDownload>();
  if (FAILED(a->GetDeferral(&x->deferred)) || !x->deferred) return;
  x->args = a;
  x->op = op;
  int id = ++v->download_seq;
  v->downloads[id] = x;
  char clean[MB_DOWNLOAD_NAME_MAX + 1];
  mb_download_name_clean(name, clean, sizeof clean);
  std::wstring e = L"{\"download_ask\":" + std::to_wstring(id) + L",\"scheme\":\"" + uri_wide(scheme) + L"\",\"name\":";
  jstr(e, clean[0] ? uri_wide(clean).c_str() : L"download");
  said_push(v, e + L"}");
  mb_host_request_frame();
}
