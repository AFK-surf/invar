// A partition's cookies, read and set with or without a view open (win_web.h).
#pragma once

static MbWinCookieStore win_cookie_store;

// A web view's cookie manager; NULL where its browser process ended (every call on it is refused then).
static ComPtr<ICoreWebView2CookieManager> win_cookie_cm_of(ICoreWebView2 *web) {
  ComPtr<ICoreWebView2_2> w2;
  ComPtr<ICoreWebView2CookieManager> cm;
  if (!web || FAILED(web->QueryInterface(IID_PPV_ARGS(&w2))) || !w2 || FAILED(w2->get_CookieManager(&cm))) return NULL;
  return cm;
}
static ComPtr<ICoreWebView2CookieManager> win_cookie_live_cm(const std::string &partition, bool persistent,
                                                              unsigned cur_gen, ComPtr<ICoreWebView2> *web = NULL);

extern "C" void mb_host_browser_drop_partition(moonbit_string_t s) {
  std::wstring w = wstr(s);
  // (one no browser may have, a control character in it: none of its data is anywhere)
  for (wchar_t c : w)
    if (c < 0x20 || c == 0x7f) return;
  std::string partition = utf8(w.c_str(), (int)w.size());
  // (what its browsers still open hold cleared: their cookies, storage and cache; the views themselves the app's)
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->kind != 5 || v->closed || !v->web || v->partition != partition) continue;
    ComPtr<ICoreWebView2_13> w13;
    ComPtr<ICoreWebView2Profile> prof;
    ComPtr<ICoreWebView2Profile2> prof2;
    if (SUCCEEDED(v->web.As(&w13)) && SUCCEEDED(w13->get_Profile(&prof)) && prof && SUCCEEDED(prof.As(&prof2)))
      prof2->ClearBrowsingDataAll(
          Callback<ICoreWebView2ClearBrowsingDataCompletedHandler>([](HRESULT) -> HRESULT { return S_OK; }).Get());
  }
  // (a browser of it opened after, or opened before and not made yet: a profile name of its own, never used before;
  // those not made yet are let go of as they are made)
  unsigned cur_gen = ++browser_next_gen;
  browser_gens[partition] = cur_gen;
  // (its store on the device, a run's before this one's too: deleted at once where no browser of it is open, else as
  // the last of them closes, its data cleared above)
  if (!partition.empty()) {
    kept_drop(partition);
  }
  // Persistent views still waiting for env completion will never see their stale kept_env callback after drop
  // bumps the generation and erases kept_envs; fail them now by ID.
  std::vector<int> stale_kept;
  for (auto &kv : views) {
    View *v = kv.second;
    if (v && v->kind == 5 && !v->closed && !v->failed && !v->comp && !v->creating && !v->make_after_frame &&
        v->opts.persistent && v->partition == partition && v->gen != cur_gen)
      stale_kept.push_back(kv.first);
  }
  for (int vid : stale_kept) {
    View *v = find(vid);
    if (v && v->kind == 5 && !v->closed && !v->failed && !v->comp && !v->creating && !v->make_after_frame &&
        v->opts.persistent && v->partition == partition && v->gen != cur_gen)
      fail(v, "its partition was dropped before it opened", E_ABORT);
  }
  win_cookie_store.drop_partition(partition);
  win_cookie_drop_ephemeral_anchor(partition);
  win_cookie_on_kept_env(partition, "partition dropped");
  vlog("views: browser partition dropped (%u bytes)", (unsigned)partition.size());
}

extern "C" void mb_post(const char *channel, const char *json, size_t len, const uint8_t *bytes, size_t blen);

static const double kBrowserCookieMaxExpires = 253402300799.0;

static bool win_cookie_has_ctl(const char *s) {
  for (; s && *s; s++) {
    unsigned char c = (unsigned char)*s;
    if (c < 0x20 || c == 0x7f) return true;
  }
  return false;
}

struct WinCookieManagerOps {
  ICoreWebView2CookieManager *cm;
  ComPtr<ICoreWebView2Cookie> ck;
  bool create(const std::wstring &name, const std::wstring &value, const std::wstring &domain,
              const std::wstring &path) {
    ck.Reset();
    return SUCCEEDED(cm->CreateCookie(name.c_str(), value.c_str(), domain.c_str(), path.c_str(), &ck)) && ck;
  }
  bool set_secure(bool secure) { return ck && SUCCEEDED(ck->put_IsSecure(secure ? TRUE : FALSE)); }
  bool set_http_only(bool http_only) { return ck && SUCCEEDED(ck->put_IsHttpOnly(http_only ? TRUE : FALSE)); }
  bool set_expires(double expires) { return ck && SUCCEEDED(ck->put_Expires(expires)); }
  bool set_same_site(int same_site) {
    COREWEBVIEW2_COOKIE_SAME_SITE_KIND ss = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_LAX;
    if (same_site == 1) ss = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE;
    else if (same_site == 3) ss = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_STRICT;
    return ck && SUCCEEDED(ck->put_SameSite(ss));
  }
  bool commit() { return ck && SUCCEEDED(cm->AddOrUpdateCookie(ck.Get())); }
};

static bool apply_one_cookie_to_cm(ICoreWebView2CookieManager *cm, const MbWinCookie &c, std::string &err_out) {
  if (!cm) {
    err_out = "CookieManager unavailable";
    return false;
  }
  WinCookieManagerOps ops{cm, nullptr};
  return mb_win_apply_one_cookie_fail_closed(c, ops, err_out);
}

static bool win_cookie_commit_pending_to_cm(bool persistent, const std::string &partition,
                                            bool is_new_ephemeral_profile, ICoreWebView2CookieManager *cm,
                                            std::string &err_out,
                                            const std::set<std::wstring> *skip_keys = NULL, bool *session = NULL) {
  return win_cookie_store.commit_into(
      persistent, partition, is_new_ephemeral_profile,
      [cm, session](const MbWinCookie &c, std::string &cerr) {
        bool ok = apply_one_cookie_to_cm(cm, c, cerr);
        if (ok && session && !(c.expires > 0)) *session = true;
        return ok;
      }, err_out,
      skip_keys);
}

// Flushes buffered cookies before initial Navigate using the same unified commit_into() pipeline as
// legacy sync and async entry points: failed items remain in uncommitted/pending for retry, uncommitted
// items are always committed even if a sibling/anchor is alive, and ephemeral reopen seeds are applied
// only when no sibling or InPrivate anchor of (partition, gen) is alive.
static void flush_pending_cookies(View *v) {
  if (!v || v->kind != 5 || v->closed || !v->web) return;
  bool persistent = v->opts.persistent != 0;
  unsigned cur_gen = persistent ? 0 : browser_gen_of(v->partition);
  if (!persistent && v->gen != cur_gen) return;
  if (!win_cookie_store.has_uncommitted(persistent, v->partition) &&
      (persistent || !win_cookie_store.has_pending(false, v->partition))) {
    return;
  }
  MbWinCookieView self_v{persistent, v->partition, v->gen, true};
  std::vector<MbWinCookieView> siblings;
  for (auto &kv : views) {
    View *o = kv.second;
    if (o == v || o->kind != 5 || o->closed || !o->web || o->browser_ended) continue;
    siblings.push_back(MbWinCookieView{o->opts.persistent != 0, o->partition, o->gen, true});
  }
  if (!persistent && win_cookie_has_ephemeral_anchor(v->partition, v->gen)) {
    siblings.push_back(MbWinCookieView{false, v->partition, v->gen, true});
  }
  ComPtr<ICoreWebView2_2> w2;
  ComPtr<ICoreWebView2CookieManager> cm;
  if (FAILED(v->web.As(&w2)) || !w2 || FAILED(w2->get_CookieManager(&cm)) || !cm) {
    vlog("view %d: browser cookie flush failed: CookieManager unavailable", v->vid);
    return;
  }
  std::string ferr;
  if (!win_cookie_store.commit_for_view(
          self_v, cur_gen, siblings,
          [&cm](const MbWinCookie &c, std::string &cerr) { return apply_one_cookie_to_cm(cm.Get(), c, cerr); },
          ferr)) {
    vlog("view %d: %s", v->vid, ferr.c_str());
  }
}

static bool win_cookie_apply_legacy_sync_live(bool eff_persistent, const std::string &partition,
                                              ICoreWebView2CookieManager *cm, const std::vector<MbWinCookie> &parsed) {
  if (!cm) return false;
  std::set<std::wstring> incoming_keys;
  for (const auto &c : parsed) incoming_keys.insert(mb_win_cookie_slot_key(c.domain, c.path, c.name));
  std::string ferr;
  bool ok = win_cookie_commit_pending_to_cm(eff_persistent, partition, false, cm, ferr,
                                            incoming_keys.empty() ? NULL : &incoming_keys);
  std::vector<MbWinCookie> succeeded;
  succeeded.reserve(parsed.size());
  for (const auto &c : parsed) {
    std::string err;
    if (apply_one_cookie_to_cm(cm, c, err)) {
      succeeded.push_back(c);
    } else {
      ok = false;
    }
  }
  win_cookie_store.record_set(eff_persistent, partition, true, succeeded);
  return ok;
}

extern "C" int32_t mb_host_browser_set_cookies(moonbit_string_t part_s, int32_t persistent, moonbit_string_t json_s) {
  std::wstring pw = wstr(part_s);
  for (wchar_t c : pw)
    if (c < 0x20 || c == 0x7f) return 0;
  std::string partition = utf8(pw.c_str(), (int)pw.size());
  bool eff_persistent = (persistent != 0) && !partition.empty() && !kept_being_deleted(partition);
  std::wstring jw = wstr(json_s);
  std::string js = utf8(jw.c_str(), (int)jw.size());
  const char *p = js.c_str();
  jv root;
  if (!jparse(&p, &root, 0)) {
    jv_free(&root);
    return 0;
  }
  jws(&p);
  if (*p != 0 || root.kind != 'a') {
    jv_free(&root);
    return 0;
  }
  std::vector<MbWinCookie> parsed;
  parsed.reserve((size_t)root.n);
  for (int i = 0; i < root.n; i++) {
    const jv *item = &root.at[i];
    if (item->kind != 'o') {
      jv_free(&root);
      return 0;
    }
    const jv *nv = jget(item, "name"), *vv = jget(item, "value"), *dv = jget(item, "domain");
    if (!nv || nv->kind != 's' || !vv || vv->kind != 's' || !dv || dv->kind != 's') {
      jv_free(&root);
      return 0;
    }
    const char *name = nv->s ? nv->s : "";
    const char *val = vv->s ? vv->s : "";
    const char *dom = dv->s ? dv->s : "";
    const char *path = jtext(item, "path");
    if (!*path) path = "/";
    if (!*name || !*dom || path[0] != '/' || win_cookie_has_ctl(name) || win_cookie_has_ctl(val) ||
        win_cookie_has_ctl(dom) || win_cookie_has_ctl(path)) {
      jv_free(&root);
      return 0;
    }
    const jv *sv = jget(item, "secure"), *hv = jget(item, "httpOnly"), *ev = jget(item, "expires"),
             *ssv = jget(item, "sameSite");
    bool secure = sv && sv->kind == 't';
    bool http_only = hv && hv->kind == 't';
    double expires = 0.0;
    if (ev && ev->kind == 'n') {
      expires = strtod(ev->s, NULL);
      if (!isfinite(expires) || expires > kBrowserCookieMaxExpires) {
        jv_free(&root);
        return 0;
      }
    }
    int ss = 2;  // default Lax when omitted
    if (ssv) {
      if (ssv->kind != 's' || !ssv->s || !*ssv->s) {
        jv_free(&root);
        return 0;
      }
      if (!_stricmp(ssv->s, "lax")) ss = 2;
      else if (!_stricmp(ssv->s, "strict")) ss = 3;
      else if (!_stricmp(ssv->s, "none")) {
        if (!secure) {
          jv_free(&root);
          return 0;
        }
        ss = 1;
      } else {
        jv_free(&root);
        return 0;
      }
    }
    MbWinCookie ck;
    ck.name = uri_wide(name);
    ck.value = uri_wide(val);
    ck.domain = uri_wide(dom);
    ck.path = uri_wide(path);
    ck.secure = secure;
    ck.http_only = http_only;
    ck.expires = expires;
    ck.same_site = ss;
    parsed.push_back(std::move(ck));
  }
  jv_free(&root);

  unsigned cur_gen = eff_persistent ? 0 : browser_gen_of(partition);
  ComPtr<ICoreWebView2CookieManager> cm = win_cookie_live_cm(partition, eff_persistent, cur_gen);
  if (cm) {
    // All views (and any hidden ephemeral anchor) of the same (partition, persistent, gen) share one
    // WebView2 profile/CookieManager. Retry unrelated uncommitted items first (so a broken queued key
    // cannot block a valid replacement of the same key), then apply every item in `parsed` fail-closed
    // without short-circuiting siblings, and record ONLY items that succeeded.
    return win_cookie_apply_legacy_sync_live(eff_persistent, partition, cm.Get(), parsed) ? 1 : 0;
  }
  win_cookie_store.record_set(eff_persistent, partition, false, parsed);
  return 1;
}

static int32_t win_cookie_next_req = 1;

static int32_t win_cookie_alloc_req(void) {
  int32_t id = win_cookie_next_req;
  win_cookie_next_req = (win_cookie_next_req >= INT32_MAX || win_cookie_next_req <= 0) ? 1 : (win_cookie_next_req + 1);
  return id;
}

static double win_cookie_now_unix_sec(void) {
  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);
  ULARGE_INTEGER uli;
  uli.LowPart = ft.dwLowDateTime;
  uli.HighPart = ft.dwHighDateTime;
  if (uli.QuadPart <= 116444736000000000ULL) return 0.0;
  return (double)(uli.QuadPart - 116444736000000000ULL) / 10000000.0;
}

static HWND win_cookie_create_hidden_hwnd(void) {
  static ATOM cls_atom = 0;
  HINSTANCE hi = GetModuleHandleW(NULL);
  if (!cls_atom) {
    WNDCLASSEXW wc = {sizeof wc};
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = hi;
    wc.lpszClassName = L"InvarCookieHiddenHost";
    cls_atom = RegisterClassExW(&wc);
  }
  const wchar_t *cls = cls_atom ? L"InvarCookieHiddenHost" : L"STATIC";
  return CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, cls, L"", WS_POPUP, 0, 0, 1, 1, NULL, NULL, hi, NULL);
}

static std::string win_cookie_same_site_name(int ss) {
  if (ss == 3) return "strict";
  if (ss == 1) return "none";
  if (ss == 0) return "unspecified";
  return "lax";
}

static int win_cookie_same_site_from_wv2(COREWEBVIEW2_COOKIE_SAME_SITE_KIND ss) {
  if (ss == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_STRICT) return 3;
  if (ss == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE) return 1;
  return 2;
}

static std::string win_cookie_build_get_err(int32_t req_id, const std::string &err) {
  std::string o = "{\"browser_cookies_get\":{\"id\":" + std::to_string(req_id) + ",\"ok\":false,\"error\":";
  mb_win_json_append_quoted(o, err.empty() ? "cookie query failed" : err);
  o += ",\"cookies\":[]}}";
  return o;
}

static std::string win_cookie_build_get_empty(int32_t req_id) {
  return "{\"browser_cookies_get\":{\"id\":" + std::to_string(req_id) + ",\"ok\":true,\"error\":\"\",\"cookies\":[]}}";
}

static std::string win_cookie_build_for_url_err(int32_t req_id, const std::string &err) {
  std::string o = "{\"browser_cookies_for_url\":{\"id\":" + std::to_string(req_id) + ",\"ok\":false,\"error\":";
  mb_win_json_append_quoted(o, err.empty() ? "cookie query failed" : err);
  o += ",\"cookies\":[]}}";
  return o;
}

static std::string win_cookie_build_for_url_empty(int32_t req_id) {
  return "{\"browser_cookies_for_url\":{\"id\":" + std::to_string(req_id) +
         ",\"ok\":true,\"error\":\"\",\"cookies\":[]}}";
}

typedef MbWinCookieObserved WinCookieObserved;

// Fail-closed enumeration of an ICoreWebView2CookieList: every cookie of it, or none where any's metadata cannot be
// read. Its value asked only `with_values`. `only`: those of these names, domains and paths, nothing read of any other.
static bool win_cookie_read_list(ICoreWebView2CookieList *list, std::vector<WinCookieObserved> &out,
                                 std::string &err_out, bool with_values, const std::set<std::wstring> *only = NULL) {
  out.clear();
  if (!list) {
    err_out = "GetCookies returned null list";
    return false;
  }
  UINT32 count = 0;
  if (FAILED(list->get_Count(&count))) {
    err_out = "GetCookies count failed";
    return false;
  }
  out.reserve((size_t)count);
  for (UINT32 i = 0; i < count; i++) {
    ComPtr<ICoreWebView2Cookie> ck;
    if (FAILED(list->GetValueAtIndex(i, &ck)) || !ck) {
      err_out = "GetCookies item read failed";
      out.clear();
      return false;
    }
    LPWSTR wn = NULL, wd = NULL, wp = NULL;
    HRESULT h1 = ck->get_Name(&wn);
    HRESULT h2 = ck->get_Domain(&wd);
    HRESULT h3 = ck->get_Path(&wp);
    if (FAILED(h1) || FAILED(h2) || FAILED(h3)) {
      CoTaskMemFree(wn);
      CoTaskMemFree(wd);
      CoTaskMemFree(wp);
      err_out = "GetCookies identity read failed";
      out.clear();
      return false;
    }
    std::wstring slot_key = mb_win_cookie_slot_key(wd ? wd : L"", (wp && *wp) ? wp : L"/", wn ? wn : L"");
    if (only && !only->count(slot_key)) {
      CoTaskMemFree(wn);
      CoTaskMemFree(wd);
      CoTaskMemFree(wp);
      continue;
    }
    LPWSTR wv = NULL;
    BOOL sec = FALSE, ho = FALSE, sess = TRUE;
    double exp = 0.0;
    COREWEBVIEW2_COOKIE_SAME_SITE_KIND ss = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_LAX;
    HRESULT h4 = ck->get_IsSecure(&sec);
    HRESULT h5 = ck->get_IsHttpOnly(&ho);
    HRESULT h6 = ck->get_IsSession(&sess);
    HRESULT h7 = ck->get_Expires(&exp);
    HRESULT h8 = ck->get_SameSite(&ss);
    HRESULT h9 = with_values ? ck->get_Value(&wv) : S_OK;
    bool ok = SUCCEEDED(h4) && SUCCEEDED(h5) && SUCCEEDED(h6) && SUCCEEDED(h7) && SUCCEEDED(h8) && SUCCEEDED(h9);
    if (!ok) {
      CoTaskMemFree(wn);
      CoTaskMemFree(wd);
      CoTaskMemFree(wp);
      CoTaskMemFree(wv);
      err_out = "GetCookies attribute read failed";
      out.clear();
      return false;
    }
    WinCookieObserved rec;
    rec.name_utf8 = wn ? utf8(wn, -1) : "";
    rec.domain_utf8 = wd ? utf8(wd, -1) : "";
    rec.path_utf8 = (wp && *wp) ? utf8(wp, -1) : "/";
    rec.slot_key = std::move(slot_key);
    if (with_values) rec.value = wv ? std::wstring(wv) : std::wstring();
    CoTaskMemFree(wn);
    CoTaskMemFree(wd);
    CoTaskMemFree(wp);
    CoTaskMemFree(wv);
    rec.secure = sec != FALSE;
    rec.http_only = ho != FALSE;
    rec.is_session = sess != FALSE;
    rec.expires = (sess || !isfinite(exp) || exp < 0.0) ? 0.0 : exp;
    rec.same_site = win_cookie_same_site_from_wv2(ss);
    out.push_back(std::move(rec));
  }
  err_out.clear();
  return true;
}

struct WinEphemeralAnchor {
  unsigned gen = 0;
  HWND hwnd = NULL;
  ComPtr<ICoreWebView2Controller> ctrl;
  ComPtr<ICoreWebView2> web;

  void close() {
    web.Reset();
    if (ctrl) {
      ctrl->Close();
      ctrl.Reset();
    }
    if (hwnd) {
      DestroyWindow(hwnd);
      hwnd = NULL;
    }
  }
};

static std::map<std::string, WinEphemeralAnchor> &win_ephemeral_anchors =
    *new std::map<std::string, WinEphemeralAnchor>();

static bool win_cookie_has_ephemeral_anchor(const std::string &partition, unsigned gen) {
  auto it = win_ephemeral_anchors.find(partition);
  // (one whose browser process ended holds nothing)
  return it != win_ephemeral_anchors.end() && it->second.gen == gen && win_cookie_cm_of(it->second.web.Get());
}

static void win_cookie_drop_ephemeral_anchor(const std::string &partition) {
  auto it = win_ephemeral_anchors.find(partition);
  if (it != win_ephemeral_anchors.end()) {
    it->second.close();
    win_ephemeral_anchors.erase(it);
  }
}

struct WinCookieSetItem {
  int32_t index = 0;
  std::string name_utf8, domain_utf8, path_utf8;
  std::wstring slot_key;
  MbWinCookie cookie;
  int status = 0;  // 0: pending/written, 1: skipped, 2: failed; of a deletion: 0 not found, 1 deleted, 2 there still
  std::string error;
};

// A DevTools call: its method, its parameters (JSON), told its end once (its result as JSON).
typedef std::function<void(HRESULT, const std::string &)> WinDevToolsDone;
typedef std::function<void(const wchar_t *, const std::string &, WinDevToolsDone)> WinDevTools;

struct WinCookieJob;
static void win_cookie_cancel_delete_retry(WinCookieJob *job);

struct WinCookieJob {
  int32_t req_id = 0;
  bool is_set = false;
  bool is_for_url = false;
  bool is_delete = false;
  std::string url;
  std::string partition;
  std::string qkey;
  bool want_persistent = false;
  bool skip_existing = false;
  unsigned req_gen = 0;
  std::string hex;
  bool held_kept_op = false;
  bool opened_new_ephemeral_profile = false;
  bool finished = false;
  // Its browser process: `web` watched while it is asked of (win_cookie_watch), `run` counted up as it is asked over
  // (what an earlier one still says let go of), `lost` once a browser process of its partition is known to have ended.
  ComPtr<ICoreWebView2> web;
  EventRegistrationToken watch_tok{};
  unsigned run = 0;
  bool lost = false;
  WinDevTools devtools;
  UINT_PTR delete_retry_timer = 0;
  HWND temp_hwnd = NULL;
  DWORD browser_pid = 0;  // the browser process asked
  ComPtr<ICoreWebView2Controller> temp_ctrl;
  bool session = false;  // `temp_ctrl`'s browser process has cookies kept nowhere else (WinKeptAnchor)
  std::vector<WinCookieSetItem> items;

  bool is_dropped() const {
    return browser_gen_of(partition) != req_gen || (want_persistent && kept_being_deleted(partition));
  }

  void release_temp_ctrl() {
    if (temp_ctrl) {
      temp_ctrl->Close();
      temp_ctrl.Reset();
    }
    if (temp_hwnd) {
      DestroyWindow(temp_hwnd);
      temp_hwnd = NULL;
    }
    if (held_kept_op) {
      held_kept_op = false;
      auto it = kept_cookie_ops_active.find(hex);
      if (it != kept_cookie_ops_active.end()) {
        if (--it->second <= 0) {
          kept_cookie_ops_active.erase(it);
          if (kept_deleting.count(hex)) {
            win_cookie_wake(hex);
            if (!kept_open_hex(hex)) kept_delete_hex(hex);
          }
        }
      }
    }
  }

  ~WinCookieJob() {
    win_cookie_cancel_delete_retry(this);
    release_temp_ctrl();
  }
};

static std::map<std::string, std::deque<std::shared_ptr<WinCookieJob>>> &win_cookie_queues =
    *new std::map<std::string, std::deque<std::shared_ptr<WinCookieJob>>>();
static std::map<std::string, std::vector<std::shared_ptr<WinCookieJob>>> &kept_cookie_waiters =
    *new std::map<std::string, std::vector<std::shared_ptr<WinCookieJob>>>();
static std::vector<std::shared_ptr<WinCookieJob>> &ephemeral_cookie_waiters =
    *new std::vector<std::shared_ptr<WinCookieJob>>();

static void win_cookie_pump_queue(const std::string &qkey);

struct WinCookiePumpMsg {
  std::string qkey;
};

static void win_cookie_pump_cb(void *p) {
  WinCookiePumpMsg *m = (WinCookiePumpMsg *)p;
  if (m) {
    std::string k = std::move(m->qkey);
    delete m;
    win_cookie_pump_queue(k);
  }
}

static void win_cookie_schedule_pump(const std::string &qkey) {
  WinCookiePumpMsg *m = new WinCookiePumpMsg{qkey};
  if (!mb_app_call(win_cookie_pump_cb, m)) {
    delete m;
    win_cookie_pump_queue(qkey);
  }
}

// The cookie jobs waiting for what an ended browser process of `hex` left, asked again: its partition dropped, or a browser
// of it open.
static void win_cookie_wake(const std::string &hex) {
  auto it = kept_procs.find(hex);
  if (it == kept_procs.end() || it->second.qkey.empty()) return;
  std::string qkey = std::move(it->second.qkey);
  it->second.qkey.clear();
  win_cookie_schedule_pump(qkey);
}

static std::string win_cookie_build_set_json(const WinCookieJob &job, bool ok, const std::string &err) {
  int written = 0, skipped = 0, failed = 0;
  if (ok) {
    for (const auto &it : job.items) {
      if (it.status == 0) written++;
      else if (it.status == 1) skipped++;
      else failed++;
    }
  }
  std::string o = "{\"browser_cookies_set\":{\"id\":" + std::to_string(job.req_id) + ",\"ok\":" +
                  (ok ? "true" : "false") + ",\"error\":";
  mb_win_json_append_quoted(o, err);
  o += ",\"written\":" + std::to_string(written) + ",\"skipped\":" + std::to_string(skipped) +
       ",\"failed\":" + std::to_string(failed) + ",\"items\":[";
  if (ok) {
    for (size_t i = 0; i < job.items.size(); i++) {
      const auto &it = job.items[i];
      if (i > 0) o.push_back(',');
      o += "{\"i\":" + std::to_string(it.index) + ",\"name\":";
      mb_win_json_append_quoted(o, it.name_utf8);
      o += ",\"domain\":";
      mb_win_json_append_quoted(o, it.domain_utf8);
      o += ",\"path\":";
      mb_win_json_append_quoted(o, it.path_utf8.empty() ? "/" : it.path_utf8);
      o += ",\"status\":\"";
      o += (it.status == 0 ? "written" : (it.status == 1 ? "skipped" : "failed"));
      o += "\",\"error\":";
      mb_win_json_append_quoted(o, it.error);
      o.push_back('}');
    }
  }
  o += "]}}";
  return o;
}

static void win_cookie_append_partition(std::string &o, const std::string &site, bool cross) {
  o += ",\"partitionKey\":{\"site\":";
  mb_win_json_append_quoted(o, site);
  o += std::string(",\"cross\":") + (cross ? "true}" : "false}");
}

static std::string win_cookie_build_delete_json(const WinCookieJob &job, bool ok, const std::string &err) {
  std::string o = "{\"browser_cookies_delete\":{\"id\":" + std::to_string(job.req_id) + ",\"ok\":" +
                  (ok ? "true" : "false") + ",\"error\":";
  mb_win_json_append_quoted(o, err);
  o += ",\"items\":[";
  for (size_t i = 0; ok && i < job.items.size(); i++) {
    const auto &it = job.items[i];
    o += std::string(i ? "," : "") + "{\"i\":" + std::to_string(i) + ",\"name\":";
    mb_win_json_append_quoted(o, it.name_utf8);
    o += ",\"domain\":";
    mb_win_json_append_quoted(o, it.domain_utf8);
    o += ",\"path\":";
    mb_win_json_append_quoted(o, it.path_utf8);
    if (it.cookie.parted) win_cookie_append_partition(o, it.cookie.part_site, it.cookie.part_cross);
    o += std::string(",\"status\":\"") + (it.status == 0 ? "not_found" : it.status == 1 ? "deleted" : "still_there") +
         "\",\"error\":";
    mb_win_json_append_quoted(o, it.error);
    o.push_back('}');
  }
  return o + "]}}";
}

struct WinCookieDeferredClose {
  ComPtr<ICoreWebView2Controller> ctrl;
  HWND hwnd = NULL;
  std::string hex;
  bool held_kept_op = false;
  std::string next_qkey;
};

static std::set<WinCookieDeferredClose *> &win_cookie_pending_closes =
    *new std::set<WinCookieDeferredClose *>();

static void win_cookie_deferred_close_cb(void *p) {
  WinCookieDeferredClose *d = (WinCookieDeferredClose *)p;
  if (!d) return;
  win_cookie_pending_closes.erase(d);
  if (!d->ctrl && !d->hwnd && !d->held_kept_op && d->next_qkey.empty()) {
    delete d;
    return;
  }
  if (d->ctrl) {
    d->ctrl->Close();
    d->ctrl.Reset();
  }
  if (d->hwnd) {
    DestroyWindow(d->hwnd);
    d->hwnd = NULL;
  }
  if (d->held_kept_op) {
    auto it = kept_cookie_ops_active.find(d->hex);
    if (it != kept_cookie_ops_active.end()) {
      if (--it->second <= 0) {
        kept_cookie_ops_active.erase(it);
        if (kept_deleting.count(d->hex)) {
          win_cookie_wake(d->hex);
          if (!kept_open_hex(d->hex)) kept_delete_hex(d->hex);
        }
      }
    }
  }
  std::string next_q = std::move(d->next_qkey);
  delete d;
  if (!next_q.empty()) win_cookie_pump_queue(next_q);
}

static void win_cookie_post_deferred_close(WinCookieDeferredClose *d) {
  if (!d) return;
  win_cookie_pending_closes.insert(d);
  if (!mb_app_call(win_cookie_deferred_close_cb, d)) {
    win_cookie_deferred_close_cb(d);
  }
}

// Bounded timer-based retry for post-delete readback: DeleteCookiesWithDomainAndPath is fire-and-forget async
// (it reads before deleting), so a read issued right after it can overtake the deletion under high load.
static UINT win_cookie_delete_wait_ms = 1500;
static UINT win_cookie_delete_step_ms = 15;
struct WinCookieDeleteRetry {
  std::weak_ptr<WinCookieJob> job;
  ComPtr<ICoreWebView2CookieManager> cm;
  unsigned run = 0;
  ULONGLONG deadline = 0;
  UINT delay_ms = 0;
};
static std::map<UINT_PTR, WinCookieDeleteRetry> &win_cookie_delete_retries =
    *new std::map<UINT_PTR, WinCookieDeleteRetry>();

static void win_cookie_cancel_delete_retry(WinCookieJob *job) {
  if (!job || !job->delete_retry_timer) return;
  UINT_PTR id = job->delete_retry_timer;
  job->delete_retry_timer = 0;
  KillTimer(NULL, id);
  win_cookie_delete_retries.erase(id);
}

// Its web view watched no more.
static void win_cookie_unwatch(WinCookieJob *job) {
  win_cookie_cancel_delete_retry(job);
  bool ended = job->web && !win_cookie_cm_of(job->web.Get());
  if (job->web && !ended) job->web->remove_ProcessFailed(job->watch_tok);
  job->web.Reset();
  job->devtools = nullptr;
}

// The web view a cookie job opened of a kept partition with no view open, held on to once it is done. An app asks its next
// thing as it is told of the last, when nothing is queued yet: closed after each, the browser process ended between them,
// and the cookies of a session, which are in no file, were gone with it though told as written. So it is the next job's, for
// win_kept_idle_ms; with such cookies in it for win_kept_session_ms, each job beginning it anew, or till a view of the
// partition is there to have them (made): then they last as long as the partition's last view, as in any browser. (Not
// without end: an app that wrote them may never open the view, and has no word to say so.)
struct WinKeptAnchor {
  ComPtr<ICoreWebView2Controller> ctrl;
  ComPtr<ICoreWebView2> web;
  EventRegistrationToken failed{};
  HWND hwnd = NULL;
  DWORD pid = 0;
  bool session = false;
  UINT_PTR timer = 0;  // its end
};
static UINT win_kept_idle_ms = 10000, win_kept_session_ms = 60000;  // (a test's own)
static std::map<std::string, WinKeptAnchor> &win_kept_anchors = *new std::map<std::string, WinKeptAnchor>();  // by hash

static WinKeptAnchor win_kept_anchor_out(const std::string &hex) {
  auto it = win_kept_anchors.find(hex);
  WinKeptAnchor a = std::move(it->second);
  win_kept_anchors.erase(it);
  if (a.timer) KillTimer(NULL, a.timer);
  if (win_cookie_cm_of(a.web.Get())) a.web->remove_ProcessFailed(a.failed);
  a.web.Reset();
  return a;
}

// Closed, where there is one: a view of the partition is there, it is dropped, or its browser process ended. `next`: the
// queue of cookie jobs that goes on then.
static void win_kept_anchor_close(const std::string &hex, const std::string &next) {
  if (!win_kept_anchors.count(hex)) return;
  WinKeptAnchor a = win_kept_anchor_out(hex);
  WinCookieDeferredClose *d = new WinCookieDeferredClose();
  d->ctrl = std::move(a.ctrl);
  d->hwnd = a.hwnd;
  d->hex = hex;
  d->held_kept_op = true;
  d->next_qkey = next;
  win_cookie_post_deferred_close(d);
}

static VOID CALLBACK win_kept_idle_proc(HWND, UINT, UINT_PTR id, DWORD) {
  KillTimer(NULL, id);
  for (auto &kv : win_kept_anchors) {
    if (kv.second.timer != id) continue;
    kv.second.timer = 0;
    win_kept_anchor_close(std::string(kv.first), "");
    return;
  }
}

// `job`'s web view held on to; not one that has no use (a view of the partition open, it dropped, or its browser gone).
static bool win_kept_anchor_put(const std::shared_ptr<WinCookieJob> &job) {
  if (!job->want_persistent || !job->temp_ctrl || !job->held_kept_op || job->is_dropped() ||
      win_kept_anchors.count(job->hex) || win_cookie_find_live_view(job->partition, true, job->req_gen))
    return false;
  ComPtr<ICoreWebView2> web;
  if (FAILED(job->temp_ctrl->get_CoreWebView2(&web)) || !win_cookie_cm_of(web.Get())) return false;
  UINT_PTR timer = SetTimer(NULL, 0, job->session ? win_kept_session_ms : win_kept_idle_ms, win_kept_idle_proc);
  if (!timer) return false;
  std::string hex = job->hex;
  DWORD pid = job->browser_pid;
  WinKeptAnchor &a = win_kept_anchors[hex];
  web->add_ProcessFailed(
      Callback<ICoreWebView2ProcessFailedEventHandler>(
          [hex, pid](ICoreWebView2 *, ICoreWebView2ProcessFailedEventArgs *e) -> HRESULT {
            COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
            e->get_ProcessFailedKind(&kind);
            auto it = win_kept_anchors.find(hex);
            if (kind != COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED || it == win_kept_anchors.end() ||
                it->second.pid != pid)
              return S_OK;
            win_kept_anchor_close(std::string(hex), "");
            kept_proc_ended(std::string(hex), pid);
            return S_OK;
          }).Get(),
      &a.failed);
  a.web = std::move(web);
  a.ctrl = std::move(job->temp_ctrl);
  a.hwnd = job->temp_hwnd;
  a.pid = pid;
  a.session = job->session;
  a.timer = timer;
  job->temp_hwnd = NULL;
  job->held_kept_op = false;
  return true;
}

static void win_cookie_finish_msg(const std::shared_ptr<WinCookieJob> &job, const std::string &msg,
                                  bool reuse_temp = false) {
  if (job->finished) return;
  job->finished = true;
  win_cookie_unwatch(job.get());
  mb_post("system", msg.data(), msg.size(), NULL, 0);
  std::string next_q;
  if (!job->qkey.empty()) {
    auto qit = win_cookie_queues.find(job->qkey);
    if (qit != win_cookie_queues.end()) {
      if (!qit->second.empty() && qit->second.front().get() == job.get()) {
        qit->second.pop_front();
      }
      if (qit->second.empty()) {
        win_cookie_queues.erase(qit);
      } else {
        next_q = job->qkey;
      }
    }
  }
  if ((reuse_temp || job->session) && win_kept_anchor_put(job)) {
    if (!next_q.empty()) win_cookie_schedule_pump(next_q);
    return;
  }
  if (job->temp_ctrl || job->temp_hwnd || job->held_kept_op) {
    // Never call ICoreWebView2Controller::Close() synchronously inside a WebView2 COM callback.
    WinCookieDeferredClose *d = new WinCookieDeferredClose();
    d->ctrl = std::move(job->temp_ctrl);
    d->hwnd = job->temp_hwnd;
    job->temp_hwnd = NULL;
    d->hex = job->hex;
    d->held_kept_op = job->held_kept_op;
    job->held_kept_op = false;
    d->next_qkey = std::move(next_q);
    win_cookie_post_deferred_close(d);
  } else if (!next_q.empty()) {
    win_cookie_schedule_pump(next_q);
  }
}

static std::string win_cookie_build_empty_msg(const WinCookieJob &job) {
  if (job.is_delete) return win_cookie_build_delete_json(job, true, "");
  return job.is_for_url ? win_cookie_build_for_url_empty(job.req_id) : win_cookie_build_get_empty(job.req_id);
}

static void win_cookie_finish_err(const std::shared_ptr<WinCookieJob> &job, const std::string &why) {
  std::string err = why;
  if (job->lost && !job->is_dropped())
    err = "the partition's browser process ended, and another could not be asked: " + (why.empty() ? "no answer" : why);
  std::string msg = job->is_set       ? win_cookie_build_set_json(*job, false, err)
                    : job->is_delete  ? win_cookie_build_delete_json(*job, false, err)
                    : job->is_for_url ? win_cookie_build_for_url_err(job->req_id, err)
                                      : win_cookie_build_get_err(job->req_id, err);
  win_cookie_finish_msg(job, msg);
}

static void win_cookie_append_value_json(std::string &o, const std::string &name, const std::string &value,
                                         const std::string &dom, const std::string &path, bool secure, bool http_only,
                                         double expires, const std::string &same_site) {
  bool host_only = dom.empty() || dom[0] != '.';
  if (!isfinite(expires) || expires < 0.0) expires = 0.0;
  o += "{\"name\":";
  mb_win_json_append_quoted(o, name);
  o += ",\"value\":";
  mb_win_json_append_quoted(o, value);
  o += ",\"domain\":";
  mb_win_json_append_quoted(o, dom);
  o += ",\"path\":";
  mb_win_json_append_quoted(o, path.empty() ? "/" : path);
  o += ",\"hostOnly\":";
  o += (host_only ? "true" : "false");
  o += ",\"secure\":";
  o += (secure ? "true" : "false");
  o += ",\"httpOnly\":";
  o += (http_only ? "true" : "false");
  char exp_buf[64];
  std::snprintf(exp_buf, sizeof exp_buf, "%.0f", expires);
  o += ",\"expires\":";
  o += exp_buf;
  o += ",\"sameSite\":\"";
  o += same_site;
  o += "\"}";
}

static void win_cookie_append_meta_json(std::string &o, const std::string &name, const std::string &dom,
                                        const std::string &path, bool secure, bool http_only, double expires,
                                        const std::string &same_site) {
  bool host_only = dom.empty() || dom[0] != '.';
  if (!isfinite(expires) || expires < 0.0) expires = 0.0;
  o += "{\"name\":";
  mb_win_json_append_quoted(o, name);
  o += ",\"domain\":";
  mb_win_json_append_quoted(o, dom);
  o += ",\"path\":";
  mb_win_json_append_quoted(o, path.empty() ? "/" : path);
  o += ",\"hostOnly\":";
  o += (host_only ? "true" : "false");
  o += ",\"secure\":";
  o += (secure ? "true" : "false");
  o += ",\"httpOnly\":";
  o += (http_only ? "true" : "false");
  char exp_buf[64];
  std::snprintf(exp_buf, sizeof exp_buf, "%.0f", expires);
  o += ",\"expires\":";
  o += exp_buf;
  o += ",\"sameSite\":\"";
  o += same_site;
  o += "\"}";
}

// Whether what is said is of a job ended, or asked over since.
static bool win_cookie_past(const std::shared_ptr<WinCookieJob> &job, unsigned run) {
  return job->finished || job->run != run;
}

// The cookies the store has (`url` empty), or has for an address: told by the cookie manager, then by DevTools for what
// that has no word for (mb_win_cookie_as_told). `then` is told them, or why they could not be read; `told`: whether
// DevTools answered, without which no partition key is known, nor an unsaid SameSite. DevTools' answer has the cookies'
// values in it, all the store's: let go of here but for those told `with_values`, never logged.
typedef std::function<void(std::vector<WinCookieObserved> &, bool told, const std::string &err)> WinCookiesRead;
static void win_cookie_read(const std::shared_ptr<WinCookieJob> &job, ComPtr<ICoreWebView2CookieManager> cm,
                            const std::string &url, bool with_values, WinCookiesRead then,
                            std::shared_ptr<std::set<std::wstring>> only = NULL) {
  unsigned run = job->run;
  auto past = [job, run]() {
    if (win_cookie_past(job, run)) return true;
    if (!job->is_dropped()) return false;
    win_cookie_finish_err(job, "partition dropped");
    return true;
  };
  bool whole = url.empty();
  HRESULT hr = cm->GetCookies(
      uri_wide(url).c_str(),
      Callback<ICoreWebView2GetCookiesCompletedHandler>(
          [job, past, whole, with_values, then, only](HRESULT r, ICoreWebView2CookieList *list) -> HRESULT {
            if (past()) return S_OK;
            auto recs = std::make_shared<std::vector<WinCookieObserved>>();
            std::string err;
            if (FAILED(r) || !win_cookie_read_list(list, *recs, err, with_values, only.get())) {
              recs->clear();
              then(*recs, false, err.empty() ? "GetCookies failed" : err);
              return S_OK;
            }
            if (!job->devtools) {
              then(*recs, false, "");
              return S_OK;
            }
            WinDevTools ask = job->devtools;  // (answered at once where refused: the job, and its own, ended in it)
            ask(L"Network.getAllCookies", "{}", [past, recs, whole, with_values, then, only](HRESULT r, const std::string &said) {
              if (past()) return;
              jv root;
              const char *p = said.c_str();
              bool read = jparse(&p, &root, 0) && SUCCEEDED(r);
              const jv *list = read ? jget(&root, "cookies") : NULL;
              read = list && list->kind == 'a';
              if (read) {
                std::vector<WinCookieObserved> told;
                told.reserve((size_t)list->n);
                for (int i = 0; i < list->n; i++) {
                  const jv *c = &list->at[i], *key = jget(c, "partitionKey"), *cross = key ? jget(key, "hasCrossSiteAncestor") : NULL;
                  auto yes = [c](const char *k) {
                    const jv *v = jget(c, k);
                    return v && v->kind == 't';
                  };
                  const jv *ends = jget(c, "expires");
                  std::string ss = jtext(c, "sameSite");
                  WinCookieObserved o;
                  o.name_utf8 = jtext(c, "name");
                  o.domain_utf8 = jtext(c, "domain");
                  o.path_utf8 = *jtext(c, "path") ? jtext(c, "path") : "/";
                  o.slot_key = mb_win_cookie_slot_key(uri_wide(o.domain_utf8), uri_wide(o.path_utf8), uri_wide(o.name_utf8));
                  if (only && !only->count(o.slot_key)) continue;
                  if (with_values) o.value = uri_wide(jtext(c, "value"));
                  o.secure = yes("secure");
                  o.http_only = yes("httpOnly");
                  o.is_session = yes("session");
                  o.expires = !o.is_session && ends && ends->kind == 'n' ? strtod(ends->s, NULL) : 0.0;
                  o.same_site = ss.empty() ? 0 : ss == "None" ? 1 : ss == "Strict" ? 3 : 2;
                  // (an opaque one, of a page of no site, has no name to be told by: no cookie's key is asked by "")
                  o.parted = (key && key->kind == 'o') || yes("partitionKeyOpaque");
                  if (o.parted && key) o.part_site = jtext(key, "topLevelSite");
                  o.part_cross = cross && cross->kind == 't';
                  o.slot_key = mb_win_cookie_part_slot_key(o.slot_key, o.parted, o.part_site, o.part_cross);
                  told.push_back(std::move(o));
                }
                *recs = mb_win_cookie_as_told(*recs, told, whole);
              } else {
                vlog("views: cookies not told by DevTools (0x%08lx)", (unsigned long)r);
              }
              jv_free(&root);
              then(*recs, read, "");
            });
            return S_OK;
          }).Get());
  if (FAILED(hr)) {
    std::vector<WinCookieObserved> none;
    then(none, false, "GetCookies failed");
  }
}

// A batch written: read back, each cookie held to the last of its writes, and told.
static void win_cookie_read_back(const std::shared_ptr<WinCookieJob> &job, ComPtr<ICoreWebView2CookieManager> cm) {
  std::map<std::wstring, size_t> last_written_pos;
  auto only = std::make_shared<std::set<std::wstring>>();
  for (size_t i = 0; i < job->items.size(); i++) {
    const auto &it = job->items[i];
    if (it.status != 0) continue;
    last_written_pos[it.slot_key] = i;
    only->insert(mb_win_cookie_slot_key(it.cookie.domain, it.cookie.path, it.cookie.name));
  }
  if (last_written_pos.empty()) {
    win_cookie_finish_msg(job, win_cookie_build_set_json(*job, true, ""), true);
    return;
  }
  // Sequenced post-write readback: verifies each key's final written state (matching Apple & Linux where same-batch
  // duplicate keys apply in order and last write wins). Nothing is read of a cookie not of the batch.
  win_cookie_read(job, cm, "", true, [job, last_written_pos](std::vector<WinCookieObserved> &recs, bool, const std::string &rerr) {
    if (!rerr.empty()) {
      win_cookie_finish_err(job, "cookie readback: " + rerr);
      return;
    }
    std::map<std::wstring, MbWinCookieReadback> obs;
    for (const auto &rec : recs) {
      if (!last_written_pos.count(rec.slot_key)) continue;
      MbWinCookieReadback rb;
      rb.slot_key = rec.slot_key;
      rb.value = rec.value;
      rb.secure = rec.secure;
      rb.http_only = rec.http_only;
      rb.is_session = rec.is_session;
      rb.expires = rec.expires;
      rb.same_site = rec.same_site;
      obs[rb.slot_key] = std::move(rb);
    }
    double now_sec = win_cookie_now_unix_sec();
    std::map<std::wstring, bool> final_ok;
    for (const auto &kv : last_written_pos) {
      auto &last_it = job->items[kv.second];
      std::string verr;
      bool ok = mb_win_cookie_matches_readback(last_it.cookie, obs, now_sec, verr);
      final_ok[kv.first] = ok;
      if (!ok) {
        last_it.status = 2;
        last_it.error = verr;
      }
    }
    // For earlier same-key items superseded by a later item in the same batch:
    // if the final item verified ok, the earlier write was legitimately superseded;
    // if the final item failed readback, verify the earlier item directly against obs.
    for (size_t i = 0; i < job->items.size(); i++) {
      auto &it = job->items[i];
      if (it.status != 0) continue;
      auto lit = last_written_pos.find(it.slot_key);
      if (lit == last_written_pos.end() || lit->second == i) continue;
      if (final_ok[it.slot_key]) continue;
      std::string verr;
      if (!mb_win_cookie_matches_readback(it.cookie, obs, now_sec, verr)) {
        it.status = 2;
        it.error = verr;
      }
    }
    for (const auto &it : job->items) job->session = job->session || (it.status == 0 && !(it.cookie.expires > 0));
    win_cookie_finish_msg(job, win_cookie_build_set_json(*job, true, ""), true);
  }, only);
}

static bool win_cookie_any_session(const std::vector<WinCookieObserved> &recs) {
  for (const auto &rec : recs)
    if (rec.is_session) return true;
  return false;
}

// Which of a deletion's cookies the store has, or false, the job ended: without DevTools' word their partition keys are
// not known, and so not which cookies they are.
static bool win_cookie_there(const std::shared_ptr<WinCookieJob> &job, const std::vector<WinCookieObserved> &recs, bool told,
                             const std::string &err, std::set<std::wstring> &keys) {
  if (!err.empty() || !told) {
    win_cookie_finish_err(job, err.empty() ? "the cookies' partition keys could not be read" : err);
    return false;
  }
  for (const auto &rec : recs) keys.insert(rec.slot_key);
  return true;
}

static void win_cookie_deleted_read_step(const std::shared_ptr<WinCookieJob> &job,
                                         ComPtr<ICoreWebView2CookieManager> cm,
                                         ULONGLONG deadline, UINT next_delay_ms, int sync_left);

static VOID CALLBACK win_cookie_delete_retry_proc(HWND, UINT, UINT_PTR id, DWORD) {
  KillTimer(NULL, id);
  auto it = win_cookie_delete_retries.find(id);
  if (it == win_cookie_delete_retries.end()) return;
  WinCookieDeleteRetry r = std::move(it->second);
  win_cookie_delete_retries.erase(it);
  auto job = r.job.lock();
  if (!job) return;
  if (job->delete_retry_timer == id) job->delete_retry_timer = 0;
  if (win_cookie_past(job, r.run)) return;
  if (job->is_dropped()) {
    win_cookie_finish_err(job, "partition dropped");
    return;
  }
  win_cookie_deleted_read_step(job, r.cm, r.deadline, r.delay_ms, 0);
}

// The store read once its cookies were asked to go, each told as it is then. The cookie manager finds what it deletes by a
// read of its own first, so a read asked right after it can be answered before they are gone: retry with a bounded timer
// backoff (immediate first read, then 15 -> 30 -> 60 ms up to win_cookie_delete_wait_ms), falling back to a few immediate
// reads only if SetTimer fails.
static void win_cookie_deleted_read_step(const std::shared_ptr<WinCookieJob> &job,
                                         ComPtr<ICoreWebView2CookieManager> cm,
                                         ULONGLONG deadline, UINT next_delay_ms, int sync_left) {
  unsigned run = job->run;
  win_cookie_read(job, cm, "", false,
                  [job, cm, run, deadline, next_delay_ms, sync_left](std::vector<WinCookieObserved> &recs, bool told,
                                                                     const std::string &err) {
                    if (win_cookie_past(job, run)) return;
                    std::set<std::wstring> keys;
                    if (!win_cookie_there(job, recs, told, err, keys)) return;
                    bool left = false;
                    for (const auto &it : job->items)
                      if (it.status == 1 && it.error.empty() && keys.count(it.slot_key)) {
                        left = true;
                        break;
                      }
                    if (left) {
                      ULONGLONG now = GetTickCount64();
                      if (now < deadline) {
                        ULONGLONG rem = deadline - now;
                        UINT step = next_delay_ms ? next_delay_ms : 15;
                        UINT delay = (UINT)(rem < (ULONGLONG)step ? rem : (ULONGLONG)step);
                        if (delay < 1) delay = 1;
                        UINT next_step = step < 60 ? (step * 2 < 60 ? step * 2 : 60) : 60;
                        win_cookie_cancel_delete_retry(job.get());
                        UINT_PTR timer = SetTimer(NULL, 0, delay, win_cookie_delete_retry_proc);
                        if (timer) {
                          job->delete_retry_timer = timer;
                          WinCookieDeleteRetry r;
                          r.job = job;
                          r.cm = cm;
                          r.run = run;
                          r.deadline = deadline;
                          r.delay_ms = next_step;
                          win_cookie_delete_retries[timer] = std::move(r);
                          return;
                        }
                        if (sync_left > 0) {
                          win_cookie_deleted_read_step(job, cm, deadline, next_step, sync_left - 1);
                          return;
                        }
                      }
                    }
                    for (auto &it : job->items)
                      if (keys.count(it.slot_key)) it.status = 2;
                    job->session = win_cookie_any_session(recs);
                    win_cookie_finish_msg(job, win_cookie_build_delete_json(*job, true, ""), true);
                  });
}

static void win_cookie_deleted_read(const std::shared_ptr<WinCookieJob> &job, ComPtr<ICoreWebView2CookieManager> cm) {
  ULONGLONG deadline = GetTickCount64() + (ULONGLONG)win_cookie_delete_wait_ms;
  win_cookie_deleted_read_step(job, cm, deadline, win_cookie_delete_step_ms, 3);
}

// Cookies deleted: those the store has asked to go, and the store read again. One in a partition key by DevTools, which
// alone can name it; one in none by the cookie manager, which reaches no other.
static void win_cookie_delete_on_cm(const std::shared_ptr<WinCookieJob> &job, ComPtr<ICoreWebView2CookieManager> cm) {
  win_cookie_read(job, cm, "", false, [job, cm](std::vector<WinCookieObserved> &recs, bool told, const std::string &err) {
    std::set<std::wstring> keys;
    if (!win_cookie_there(job, recs, told, err, keys)) return;
    std::set<std::wstring> asked;
    for (auto &it : job->items) {
      it.status = keys.count(it.slot_key) ? 1 : 0;
      asked.insert(it.slot_key);
    }
    win_cookie_store.forget(job->want_persistent, job->partition, asked);
    auto left = std::make_shared<int>(1);
    unsigned run = job->run;
    auto one_done = [job, cm, left, run] {
      if (--*left == 0 && !win_cookie_past(job, run)) win_cookie_deleted_read(job, cm);
    };
    for (size_t i = 0; i < job->items.size(); i++) {
      auto &it = job->items[i];
      if (it.status != 1) continue;
      if (!it.cookie.parted) {
        if (FAILED(cm->DeleteCookiesWithDomainAndPath(it.cookie.name.c_str(), it.cookie.domain.c_str(), it.cookie.path.c_str())))
          it.error = "DeleteCookiesWithDomainAndPath failed";
        continue;
      }
      std::string params = "{\"name\":";
      mb_win_json_append_quoted(params, it.name_utf8);
      params += ",\"domain\":";
      mb_win_json_append_quoted(params, it.domain_utf8);
      params += ",\"path\":";
      mb_win_json_append_quoted(params, it.path_utf8);
      params += "," + mb_win_cookie_devtools_partition(it.cookie.part_site, it.cookie.part_cross) + "}";
      ++*left;
      WinDevTools ask = job->devtools;
      ask(L"Network.deleteCookies", params, [job, run, i, one_done](HRESULT r, const std::string &) {
        if (win_cookie_past(job, run)) return;
        if (FAILED(r)) job->items[i].error = "Network.deleteCookies failed";
        one_done();
      });
    }
    one_done();
  });
}

static void win_cookie_apply_batch_on_cm(const std::shared_ptr<WinCookieJob> &job, ComPtr<ICoreWebView2CookieManager> cm,
                                         const std::set<std::wstring> *existing) {
  if (job->is_dropped()) {
    win_cookie_finish_err(job, "partition dropped");
    return;
  }
  // In their order, by either way: both reach the browser process in the order they are called, so the last of a
  // cookie's writes in a batch is the one it keeps. SameSite unsaid has no word in the cookie manager (what it is not
  // told, it writes as Lax), nor has a partition key: written by DevTools, its end waited for before the batch is read
  // back.
  auto left = std::make_shared<int>(1);
  unsigned run = job->run;
  auto one_done = [job, cm, left, run] {
    if (--*left == 0 && !win_cookie_past(job, run)) win_cookie_read_back(job, cm);
  };
  for (size_t i = 0; i < job->items.size(); i++) {
    auto &it = job->items[i];
    if (it.status != 0) continue;
    if (existing && existing->count(it.slot_key)) {
      it.status = 1;
      continue;
    }
    if (it.cookie.same_site == 0 || it.cookie.parted) {
      if (!job->devtools) {
        it.status = 2;
        it.error = "no DevTools to write a cookie of unspecified SameSite, or a partitioned one, with";
        continue;
      }
      ++*left;
      const MbWinCookie &c = it.cookie;
      auto u8 = [](const std::wstring &w) { return utf8(w.c_str(), (int)w.size()); };
      WinDevTools ask = job->devtools;
      ask(L"Network.setCookie",
          mb_win_cookie_devtools_params(u8(c.name), u8(c.value), u8(c.domain), u8(c.path), c.secure,
                                        c.http_only, c.expires, c.same_site, c.parted, c.part_site, c.part_cross),
          [job, run, i, one_done](HRESULT r, const std::string &said) {
            if (win_cookie_past(job, run)) return;
            // (said by its code alone: its words may have the cookie in them)
            if (FAILED(r) || said.find("\"success\":true") == std::string::npos) {
              job->items[i].status = 2;
              job->items[i].error = "Network.setCookie failed";
            }
            one_done();
          });
      continue;
    }
    std::string err;
    if (!apply_one_cookie_to_cm(cm.Get(), it.cookie, err)) {
      it.status = 2;
      it.error = err;
    }
  }
  one_done();
}

static void win_cookie_tell_for_url(const std::shared_ptr<WinCookieJob> &job,
                                    const std::vector<WinCookieObserved> &recs) {
  std::string o = "{\"browser_cookies_for_url\":{\"id\":" + std::to_string(job->req_id) +
                  ",\"ok\":true,\"error\":\"\",\"cookies\":[";
  for (size_t i = 0; i < recs.size(); i++) {
    if (i > 0) o.push_back(',');
    const auto &rec = recs[i];
    std::string val_utf8 = utf8(rec.value.c_str(), (int)rec.value.size());
    win_cookie_append_value_json(o, rec.name_utf8, val_utf8, rec.domain_utf8, rec.path_utf8, rec.secure, rec.http_only,
                                 rec.expires, win_cookie_same_site_name(rec.same_site));
    if (rec.parted) {
      o.pop_back();
      win_cookie_append_partition(o, rec.part_site, rec.part_cross);
      o.push_back('}');
    }
  }
  o += "]}}";
  win_cookie_finish_msg(job, o, true);
}

static void win_cookie_tell_all(const std::shared_ptr<WinCookieJob> &job, const std::vector<WinCookieObserved> &recs) {
  job->session = win_cookie_any_session(recs);
  std::string o = "{\"browser_cookies_get\":{\"id\":" + std::to_string(job->req_id) +
                  ",\"ok\":true,\"error\":\"\",\"cookies\":[";
  for (size_t i = 0; i < recs.size(); i++) {
    if (i > 0) o.push_back(',');
    const auto &rec = recs[i];
    win_cookie_append_meta_json(o, rec.name_utf8, rec.domain_utf8, rec.path_utf8, rec.secure, rec.http_only,
                                rec.expires, win_cookie_same_site_name(rec.same_site));
    if (rec.parted) {
      o.pop_back();
      win_cookie_append_partition(o, rec.part_site, rec.part_cross);
      o.push_back('}');
    }
  }
  o += "]}}";
  win_cookie_finish_msg(job, o, true);
}

// The web view opened for `job` closed, its browser process gone or to be let go of, and the job started again.
static void win_cookie_close_temp(const std::shared_ptr<WinCookieJob> &job) {
  WinCookieDeferredClose *d = new WinCookieDeferredClose();
  d->ctrl = std::move(job->temp_ctrl);
  d->hwnd = job->temp_hwnd;
  job->temp_hwnd = NULL;
  d->hex = job->hex;
  d->held_kept_op = job->held_kept_op;
  job->held_kept_op = false;
  d->next_qkey = job->qkey;
  win_cookie_post_deferred_close(d);
}

// Its browser process ended while it was asked: nothing asked of it is ever answered. A query is asked over, once, of
// the browser process its partition is given next; a write is told as not known to have been kept.
static void win_cookie_browser_ended(const std::shared_ptr<WinCookieJob> &job) {
  if (job->finished) return;
  if (job->want_persistent) kept_proc_ended(kept_hex(job->partition), job->browser_pid);
  job->run++;
  job->session = false;
  if (job->is_set || job->is_delete || job->lost) {
    bool again = job->lost;
    job->lost = false;
    win_cookie_finish_err(job, again ? "the partition's browser process ended, and the one after it"
                                     : "the partition's browser process ended before the cookies were read back");
    return;
  }
  job->lost = true;
  win_cookie_unwatch(job.get());
  if (!job->temp_ctrl && !job->temp_hwnd) {
    win_cookie_schedule_pump(job->qkey);
    return;
  }
  win_cookie_close_temp(job);
}

// A job about to ask `web`: its DevTools, and its browser process's end watched.
static void win_cookie_watch(const std::shared_ptr<WinCookieJob> &job, ICoreWebView2 *web) {
  if (!web) return;
  job->web = web;
  UINT32 pid = 0;
  web->get_BrowserProcessId(&pid);
  job->browser_pid = pid;
  std::weak_ptr<WinCookieJob> weak = job;
  unsigned run = job->run;
  web->add_ProcessFailed(
      Callback<ICoreWebView2ProcessFailedEventHandler>(
          [weak, run](ICoreWebView2 *, ICoreWebView2ProcessFailedEventArgs *a) -> HRESULT {
            COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
            a->get_ProcessFailedKind(&kind);
            auto job = weak.lock();
            if (job && !win_cookie_past(job, run) && kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED)
              win_cookie_browser_ended(job);
            return S_OK;
          }).Get(),
      &job->watch_tok);
  ComPtr<ICoreWebView2> held = web;
  job->devtools = [held](const wchar_t *method, const std::string &params, WinDevToolsDone done) {
    HRESULT hr = held->CallDevToolsProtocolMethod(
        method, uri_wide(params).c_str(),
        Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>([done](HRESULT r, LPCWSTR said) -> HRESULT {
          done(r, said ? utf8(said, -1) : std::string());
          return S_OK;
        }).Get());
    if (FAILED(hr)) done(hr, std::string());
  };
}

static void win_cookie_run_on_cm(const std::shared_ptr<WinCookieJob> &job, ComPtr<ICoreWebView2CookieManager> cm,
                                 ICoreWebView2 *web = NULL) {
  win_cookie_watch(job, web);
  if (job->is_dropped()) {
    win_cookie_finish_err(job, "partition dropped");
    return;
  }
  // Commit uncommitted legacy sync cookies (and restore reopen seed when this op just opened a
  // fresh empty InPrivate profile) via the single shared commit_into() helper; fail closed on error.
  std::string ferr;
  if (!win_cookie_commit_pending_to_cm(job->want_persistent, job->partition, job->opened_new_ephemeral_profile,
                                       cm.Get(), ferr, NULL, &job->session)) {
    win_cookie_finish_err(job, ferr);
    return;
  }

  if (job->is_delete) {
    win_cookie_delete_on_cm(job, cm);
    return;
  }
  if (!job->is_set) {
    win_cookie_read(job, cm, job->url, job->is_for_url,
                    [job](std::vector<WinCookieObserved> &recs, bool, const std::string &err) {
                      if (!err.empty()) win_cookie_finish_err(job, err);
                      else if (job->is_for_url) win_cookie_tell_for_url(job, recs);
                      else win_cookie_tell_all(job, recs);
                    });
    return;
  }

  bool has_valid = false;
  for (const auto &it : job->items) {
    if (it.status == 0) {
      has_valid = true;
      break;
    }
  }
  if (job->skip_existing && has_valid) {
    win_cookie_read(job, cm, "", false, [job, cm](std::vector<WinCookieObserved> &recs, bool, const std::string &err) {
      if (!err.empty()) {
        win_cookie_finish_err(job, err + " before skip_existing write");
        return;
      }
      std::set<std::wstring> existing;
      for (const auto &rec : recs) existing.insert(rec.slot_key);
      win_cookie_apply_batch_on_cm(job, cm, &existing);
    });
  } else {
    win_cookie_apply_batch_on_cm(job, cm, NULL);
  }
}

static void win_cookie_open_headless_persistent(const std::shared_ptr<WinCookieJob> &job,
                                                const ComPtr<ICoreWebView2Environment> &kenv) {
  if (job->is_dropped()) {
    win_cookie_finish_err(job, "partition dropped");
    return;
  }
  std::string phex = kept_hex(job->partition);
  int left = kept_left(phex);
  if (left == KEPT_LATE) {
    win_cookie_finish_err(job, "what the partition's last browser process left is still ending");
    return;
  }
  if (left == KEPT_LEFT) {
    kept_procs[phex].qkey = job->qkey;  // (started again as that is gone, or past its limit)
    return;
  }
  HWND msg_hwnd = win_cookie_create_hidden_hwnd();
  if (!msg_hwnd) {
    win_cookie_finish_err(job, "failed to create message-only window for headless WebView2");
    return;
  }
  ComPtr<ICoreWebView2Environment10> e10;
  ComPtr<ICoreWebView2ControllerOptions> opts;
  if (FAILED(kenv.As(&e10)) || !e10 || FAILED(e10->CreateCoreWebView2ControllerOptions(&opts)) || !opts ||
      FAILED(opts->put_IsInPrivateModeEnabled(FALSE)) ||
      FAILED(opts->put_ProfileName(kept_profile(job->partition).c_str()))) {
    DestroyWindow(msg_hwnd);
    win_cookie_finish_err(job, "WebView2 runtime cannot open persistent partition profile");
    return;
  }
  job->temp_hwnd = msg_hwnd;
  job->hex = phex;
  kept_asked(phex);
  kept_cookie_ops_active[job->hex]++;
  job->held_kept_op = true;
  ULONGLONG t_open = GetTickCount64();
  HRESULT hr = e10->CreateCoreWebView2ControllerWithOptions(
      msg_hwnd, opts.Get(),
      Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
          [job, t_open](HRESULT r, ICoreWebView2Controller *ctrl) -> HRESULT {
            ULONGLONG open_ms = GetTickCount64() - t_open;
            if (FAILED(r) || !ctrl) {
              vlog("views: cookie open req=%d failed hr=0x%08lx (%llu ms)", job->req_id, (unsigned long)r,
                   (unsigned long long)open_ms);
              win_cookie_finish_err(job, "headless WebView2 controller creation failed");
              return S_OK;
            }
            job->temp_ctrl = ctrl;
            ctrl->put_IsVisible(FALSE);
            RECT zero{0, 0, 0, 0};
            ctrl->put_Bounds(zero);
            if (job->is_dropped()) {
              win_cookie_finish_err(job, "partition dropped");
              return S_OK;
            }
            ComPtr<ICoreWebView2> web;
            ComPtr<ICoreWebView2CookieManager> cm;
            if (SUCCEEDED(ctrl->get_CoreWebView2(&web))) cm = win_cookie_cm_of(web.Get());
            DWORD pid;
            if (kept_made(job->hex, web.Get(), &pid)) {
              win_cookie_close_temp(job);  // (started again as the cookies are let go of)
              return S_OK;
            }
            if (!cm) {
              win_cookie_finish_err(job, "WebView2 CookieManager unavailable");
              return S_OK;
            }
            if (open_ms >= 1000) {
              vlog("views: cookie open req=%d (%s) slow open_ms=%llu", job->req_id, job->is_set ? "set" : "get",
                   (unsigned long long)open_ms);
            }
            win_cookie_run_on_cm(job, cm, web.Get());
            return S_OK;
          }).Get());
  if (FAILED(hr)) {
    win_cookie_finish_err(job, "headless WebView2 controller request failed");
  }
}

static void win_cookie_open_ephemeral_anchor(const std::shared_ptr<WinCookieJob> &job) {
  if (job->is_dropped()) {
    win_cookie_finish_err(job, "partition dropped");
    return;
  }
  if (!env || env_state != 2) {
    win_cookie_finish_err(job, "WebView2 environment unavailable");
    return;
  }
  if (app_tag().empty()) {
    win_cookie_finish_err(job, "app profile tag unavailable for ephemeral partition");
    return;
  }
  HWND msg_hwnd = win_cookie_create_hidden_hwnd();
  if (!msg_hwnd) {
    win_cookie_finish_err(job, "failed to create message-only window for ephemeral WebView2");
    return;
  }
  ComPtr<ICoreWebView2Environment10> e10;
  ComPtr<ICoreWebView2ControllerOptions> opts;
  std::wstring profile = browser_profile(job->req_gen);
  if (FAILED(env.As(&e10)) || !e10 || FAILED(e10->CreateCoreWebView2ControllerOptions(&opts)) || !opts ||
      FAILED(opts->put_IsInPrivateModeEnabled(TRUE)) || FAILED(opts->put_ProfileName(profile.c_str()))) {
    DestroyWindow(msg_hwnd);
    win_cookie_finish_err(job, "WebView2 runtime cannot open ephemeral InPrivate profile");
    return;
  }
  bool had_live_at_start = (win_cookie_find_live_view(job->partition, false, job->req_gen) != NULL) ||
                           win_cookie_has_ephemeral_anchor(job->partition, job->req_gen);
  auto cb_ran = std::make_shared<bool>(false);
  // Live ephemeral views use CompositionControllerWithOptions; mixing windowed ControllerWithOptions
  // on the same InPrivate profile fails with ERROR_INVALID_STATE (0x8007139f).
  HRESULT hr = e10->CreateCoreWebView2CompositionControllerWithOptions(
      msg_hwnd, opts.Get(),
      Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
          [job, msg_hwnd, had_live_at_start, cb_ran](HRESULT r, ICoreWebView2CompositionController *cc) -> HRESULT {
            *cb_ran = true;
            if (FAILED(r)) {
              vlog("views: ephemeral cookie anchor failed hr=0x%08lx", (unsigned long)r);
              DestroyWindow(msg_hwnd);
              win_cookie_finish_err(job, "ephemeral WebView2 controller creation failed");
              return S_OK;
            }
            if (!cc) {
              vlog("views: ephemeral cookie anchor returned null controller");
              DestroyWindow(msg_hwnd);
              win_cookie_finish_err(job, "ephemeral WebView2 controller creation failed");
              return S_OK;
            }
            ComPtr<ICoreWebView2Controller> ctrl;
            HRESULT qi_hr = cc->QueryInterface(IID_PPV_ARGS(&ctrl));
            if (FAILED(qi_hr) || !ctrl) {
              vlog("views: ephemeral cookie anchor QueryInterface failed hr=0x%08lx", (unsigned long)qi_hr);
              DestroyWindow(msg_hwnd);
              win_cookie_finish_err(job, "ephemeral WebView2 controller creation failed");
              return S_OK;
            }
            ctrl->put_IsVisible(FALSE);
            RECT zero{0, 0, 0, 0};
            ctrl->put_Bounds(zero);
            if (job->is_dropped()) {
              job->temp_ctrl = ctrl;
              job->temp_hwnd = msg_hwnd;
              win_cookie_finish_err(job, "partition dropped");
              return S_OK;
            }
            ComPtr<ICoreWebView2> web;
            ComPtr<ICoreWebView2CookieManager> cm;
            if (SUCCEEDED(ctrl->get_CoreWebView2(&web))) cm = win_cookie_cm_of(web.Get());
            if (!cm) {
              job->temp_ctrl = ctrl;
              job->temp_hwnd = msg_hwnd;
              win_cookie_finish_err(job, "WebView2 CookieManager unavailable");
              return S_OK;
            }
            bool has_live_now = (win_cookie_find_live_view(job->partition, false, job->req_gen) != NULL) ||
                                win_cookie_has_ephemeral_anchor(job->partition, job->req_gen);
            job->opened_new_ephemeral_profile = (!had_live_at_start && !has_live_now);
            auto old_it = win_ephemeral_anchors.find(job->partition);
            if (old_it != win_ephemeral_anchors.end()) {
              WinCookieDeferredClose *d = new WinCookieDeferredClose();
              d->ctrl = std::move(old_it->second.ctrl);
              d->hwnd = old_it->second.hwnd;
              old_it->second.hwnd = NULL;
              old_it->second.web.Reset();
              win_ephemeral_anchors.erase(old_it);
              win_cookie_post_deferred_close(d);
            }
            WinEphemeralAnchor anchor;
            anchor.gen = job->req_gen;
            anchor.hwnd = msg_hwnd;
            anchor.ctrl = ctrl;
            anchor.web = web;
            win_ephemeral_anchors[job->partition] = std::move(anchor);
            win_cookie_run_on_cm(job, cm, web.Get());
            return S_OK;
          }).Get());
  if (FAILED(hr) && !*cb_ran) {
    DestroyWindow(msg_hwnd);
    win_cookie_finish_err(job, "ephemeral WebView2 controller request failed");
  }
}

static void win_cookie_on_kept_env(const std::string &partition, const char *why) {
  auto it = kept_cookie_waiters.find(partition);
  if (it == kept_cookie_waiters.end()) return;
  auto waiters = std::move(it->second);
  kept_cookie_waiters.erase(it);
  auto eit = kept_envs.find(partition);
  for (auto &job : waiters) {
    if (why || job->is_dropped()) {
      win_cookie_finish_err(job, why ? why : "partition dropped");
    } else if (eit != kept_envs.end() && eit->second.state == 2 && eit->second.env) {
      win_cookie_open_headless_persistent(job, eit->second.env);
    } else {
      win_cookie_finish_err(job, "WebView2 persistent environment unavailable");
    }
  }
}

static void win_cookie_on_ephemeral_env(const char *why) {
  if (ephemeral_cookie_waiters.empty()) return;
  auto waiters = std::move(ephemeral_cookie_waiters);
  ephemeral_cookie_waiters.clear();
  for (auto &job : waiters) {
    if (why || job->is_dropped()) {
      win_cookie_finish_err(job, why ? why : "partition dropped");
    } else if (env_state == 2 && env) {
      win_cookie_open_ephemeral_anchor(job);
    } else {
      win_cookie_finish_err(job, "WebView2 environment unavailable");
    }
  }
}

static View *win_cookie_find_live_view(const std::string &partition, bool persistent, unsigned cur_gen) {
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->kind == 5 && !v->closed && v->web && !v->browser_ended && v->partition == partition &&
        (v->opts.persistent != 0) == persistent && (persistent || v->gen == cur_gen)) {
      return v;
    }
  }
  return NULL;
}

// The cookie manager of a view of the partition's, or of what holds its cookies with none open. A view found with its
// browser process ended, before it is told so, is one no more.
static ComPtr<ICoreWebView2CookieManager> win_cookie_live_cm(const std::string &partition, bool persistent,
                                                              unsigned cur_gen, ComPtr<ICoreWebView2> *web) {
  // (a kept one's by its process: a web view still gives its cookie manager for a while after it, and answers nothing)
  bool ended = persistent && kept_left(kept_hex(partition)) != KEPT_FREE;
  while (View *v = win_cookie_find_live_view(partition, persistent, cur_gen)) {
    if (web) *web = v->web;
    if (ended) {
      v->browser_ended = true;
      continue;
    }
    if (auto cm = win_cookie_cm_of(v->web.Get())) return cm;
    v->browser_ended = true;
  }
  auto ait = win_ephemeral_anchors.find(partition);
  if (persistent || ait == win_ephemeral_anchors.end() || ait->second.gen != cur_gen) return NULL;
  if (web) *web = ait->second.web;
  return win_cookie_cm_of(ait->second.web.Get());
}

// Whether a view of the partition's still open had its browser process end.
static bool win_cookie_view_ended(const std::string &partition, bool persistent, unsigned cur_gen) {
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->kind == 5 && !v->closed && v->browser_ended && v->partition == partition &&
        (v->opts.persistent != 0) == persistent && (persistent || v->gen == cur_gen))
      return true;
  }
  return false;
}

static void win_cookie_start_job(const std::shared_ptr<WinCookieJob> &job) {
  if (job->is_dropped()) {
    win_cookie_finish_err(job, "partition dropped");
    return;
  }
  if (job->want_persistent && (job->partition.empty() || kept_being_deleted(job->partition))) {
    win_cookie_finish_err(job, "persistent partition is being deleted");
    return;
  }
  if (job->want_persistent) {
    std::string phex = kept_hex(job->partition);
    ComPtr<ICoreWebView2> live;
    if (auto cm = win_cookie_live_cm(job->partition, true, job->req_gen, &live)) {
      win_cookie_wake(phex);
      win_cookie_run_on_cm(job, cm, live.Get());
      return;
    }
    auto held = win_kept_anchors.find(phex);
    if (held != win_kept_anchors.end()) {
      if (kept_left(phex) != KEPT_FREE || !kept_runs(held->second.pid)) {
        job->lost = true;
        win_kept_anchor_close(phex, job->qkey);  // (started again after it)
        return;
      }
      WinKeptAnchor a = win_kept_anchor_out(phex);
      job->temp_ctrl = std::move(a.ctrl);
      job->temp_hwnd = a.hwnd;
      job->hex = phex;
      job->held_kept_op = true;
      job->session = a.session;
      ComPtr<ICoreWebView2> web;
      ComPtr<ICoreWebView2CookieManager> cm;
      if (SUCCEEDED(job->temp_ctrl->get_CoreWebView2(&web))) cm = win_cookie_cm_of(web.Get());
      if (cm) win_cookie_run_on_cm(job, cm, web.Get());
      else win_cookie_close_temp(job);
      return;
    }
    if (job->web && !kept_runs(job->browser_pid)) {  // (asked already, of a browser process that has ended since)
      win_cookie_browser_ended(job);
      return;
    }
    if (win_cookie_view_ended(job->partition, true, job->req_gen)) job->lost = true;
    // Zero-side-effect read-only query when persistent folder genuinely does not exist and no legacy
    // cookies are uncommitted. Non-existence errors other than NOT_FOUND fail closed (e.g. ACCESS_DENIED).
    if (!job->is_set && kept_envs.find(job->partition) == kept_envs.end() &&
        !win_cookie_store.has_uncommitted(true, job->partition)) {
      std::wstring dir = kept_dir(job->partition);
      if (dir.empty()) {
        win_cookie_finish_err(job, "cannot resolve persistent partition directory");
        return;
      }
      DWORD attrs = GetFileAttributesW(dir.c_str());
      if (attrs == INVALID_FILE_ATTRIBUTES) {
        DWORD gle = GetLastError();
        if (gle == ERROR_FILE_NOT_FOUND || gle == ERROR_PATH_NOT_FOUND) {
          win_cookie_finish_msg(job, win_cookie_build_empty_msg(*job));
        } else {
          win_cookie_finish_err(job, "persistent partition directory inaccessible");
        }
        return;
      }
    }
    ensure_kept_env(job->partition);
    if (job->finished) return;
    if (job->is_dropped()) {
      win_cookie_finish_err(job, "partition dropped");
      return;
    }
    auto kit = kept_envs.find(job->partition);
    if (kit != kept_envs.end() && kit->second.state == 1) {
      kept_cookie_waiters[job->partition].push_back(job);
      return;
    }
    if (kit != kept_envs.end() && kit->second.state == 2 && kit->second.env) {
      win_cookie_open_headless_persistent(job, kit->second.env);
      return;
    }
    win_cookie_finish_err(job, "WebView2 persistent environment unavailable");
    return;
  }

  // Ephemeral partition:
  // - If an InPrivate anchor controller is already alive for (partition, req_gen), reuse it directly.
  // - For writes (browser_set_cookies_async), ALWAYS ensure an InPrivate anchor controller exists (even
  //   when a live visible tab is already open) so closing the last visible tab never destroys the InPrivate
  //   profile before browser_drop_partition() (matching macOS WKWebsiteDataStore and Linux WebKitNetworkSession).
  auto ait = win_ephemeral_anchors.find(job->partition);
  if (ait != win_ephemeral_anchors.end()) {
    if (ait->second.gen == job->req_gen && ait->second.web) {
      if (auto cm = win_cookie_cm_of(ait->second.web.Get())) {
        win_cookie_run_on_cm(job, cm, ait->second.web.Get());
        return;
      }
      job->lost = true;
    }
    ait->second.close();
    win_ephemeral_anchors.erase(ait);
  }

  if (!job->is_set) {
    ComPtr<ICoreWebView2> live;
    if (auto cm = win_cookie_live_cm(job->partition, false, job->req_gen, &live)) {
      win_cookie_run_on_cm(job, cm, live.Get());
      return;
    }
    // (none open, nothing held: empty, with no browser started for it. One whose browser process ended is started
    // again: an empty answer is then what it holds, not what could not be asked)
    if (!job->lost && !win_cookie_view_ended(job->partition, false, job->req_gen) &&
        !win_cookie_store.has_uncommitted(false, job->partition) &&
        !win_cookie_store.has_pending(false, job->partition)) {
      win_cookie_finish_msg(job, win_cookie_build_empty_msg(*job));
      return;
    }
  }

  if (win_cookie_view_ended(job->partition, false, job->req_gen)) job->lost = true;

  // Ensure real WebView2 InPrivate anchor controller so setters & readback verification execute for real
  // and the InPrivate cookie jar survives closing the last visible tab until browser_drop_partition().
  if (!runtime_here()) {
    win_cookie_finish_err(job, "WebView2 runtime unavailable");
    return;
  }
  if (env_state == 0) make_env();
  if (job->finished) return;
  if (job->is_dropped()) {
    win_cookie_finish_err(job, "partition dropped");
    return;
  }
  if (env_state == 1) {
    ephemeral_cookie_waiters.push_back(job);
    return;
  }
  if (env_state == 2 && env) {
    win_cookie_open_ephemeral_anchor(job);
    return;
  }
  win_cookie_finish_err(job, "WebView2 environment unavailable");
}

static void win_cookie_pump_queue(const std::string &qkey) {
  auto qit = win_cookie_queues.find(qkey);
  if (qit == win_cookie_queues.end() || qit->second.empty()) return;
  auto job = qit->second.front();
  win_cookie_start_job(job);
}

static void win_cookie_enqueue(const std::shared_ptr<WinCookieJob> &job) {
  job->qkey = MbWinCookieStore::key_of(job->want_persistent, job->partition);
  auto &q = win_cookie_queues[job->qkey];
  q.push_back(job);
  if (q.size() == 1) {
    win_cookie_schedule_pump(job->qkey);
  }
}

extern "C" int32_t mb_host_browser_get_cookies(moonbit_string_t part_s, int32_t persistent) {
  std::wstring pw = wstr(part_s);
  for (wchar_t c : pw)
    if (c < 0x20 || c == 0x7f) return 0;
  std::string partition = utf8(pw.c_str(), (int)pw.size());
  auto job = std::make_shared<WinCookieJob>();
  job->req_id = win_cookie_alloc_req();
  job->is_set = false;
  job->partition = partition;
  job->want_persistent = (persistent != 0) && !partition.empty();
  job->req_gen = browser_gen_of(partition);
  win_cookie_enqueue(job);
  return job->req_id;
}

extern "C" int32_t mb_host_browser_cookies_for_url_supported(void) { return 1; }

extern "C" int32_t mb_host_browser_get_cookies_for_url(moonbit_string_t part_s, int32_t persistent,
                                                       moonbit_string_t url_s) {
  std::wstring pw = wstr(part_s);
  for (wchar_t c : pw)
    if (c < 0x20 || c == 0x7f) return 0;
  std::wstring uw = wstr(url_s);
  for (wchar_t c : uw)
    if (c < 0x20 || c == 0x7f) return 0;
  if (!browser_addr_ok(uw)) return 0;
  std::string partition = utf8(pw.c_str(), (int)pw.size());
  auto job = std::make_shared<WinCookieJob>();
  job->req_id = win_cookie_alloc_req();
  job->is_set = false;
  job->is_for_url = true;
  job->url = utf8(uw.c_str(), (int)uw.size());
  job->partition = partition;
  job->want_persistent = (persistent != 0) && !partition.empty();
  job->req_gen = browser_gen_of(partition);
  win_cookie_enqueue(job);
  return job->req_id;
}

// The partition key `item` is asked with, if any.
static void win_cookie_asked_partition(const jv *item, MbWinCookie &c) {
  const jv *key = jget(item, "partitionKey"), *cross = key && key->kind == 'o' ? jget(key, "cross") : NULL;
  c.parted = key && key->kind == 'o';
  if (c.parted) c.part_site = jtext(key, "site");
  c.part_cross = cross && cross->kind == 't';
}

extern "C" int32_t mb_host_browser_delete_cookies(moonbit_string_t part_s, int32_t persistent, moonbit_string_t json_s) {
  std::wstring pw = wstr(part_s);
  for (wchar_t c : pw)
    if (c < 0x20 || c == 0x7f) return 0;
  std::wstring jw = wstr(json_s);
  std::string js = utf8(jw.c_str(), (int)jw.size());
  const char *p = js.c_str();
  jv root;
  if (!jparse(&p, &root, 0) || root.kind != 'a') {
    jv_free(&root);
    return 0;
  }
  auto job = std::make_shared<WinCookieJob>();
  job->req_id = win_cookie_alloc_req();
  job->is_delete = true;
  job->partition = utf8(pw.c_str(), (int)pw.size());
  job->want_persistent = (persistent != 0) && !job->partition.empty();
  job->req_gen = browser_gen_of(job->partition);
  for (int i = 0; i < root.n; i++) {
    const jv *item = &root.at[i];
    WinCookieSetItem it;
    it.index = i;
    it.path_utf8 = "/";
    if (item->kind == 'o') {
      it.name_utf8 = jtext(item, "name");
      it.domain_utf8 = jtext(item, "domain");
      if (*jtext(item, "path")) it.path_utf8 = jtext(item, "path");
      win_cookie_asked_partition(item, it.cookie);
    }
    it.cookie.name = uri_wide(it.name_utf8);
    it.cookie.domain = uri_wide(it.domain_utf8);
    it.cookie.path = uri_wide(it.path_utf8);
    it.slot_key = mb_win_cookie_key(it.cookie);
    job->items.push_back(std::move(it));
  }
  jv_free(&root);
  win_cookie_enqueue(job);
  return job->req_id;
}

extern "C" int32_t mb_host_browser_set_cookies_async(moonbit_string_t part_s, int32_t persistent,
                                                     int32_t skip_existing, moonbit_string_t json_s) {
  std::wstring pw = wstr(part_s);
  for (wchar_t c : pw)
    if (c < 0x20 || c == 0x7f) return 0;
  std::wstring jw = wstr(json_s);
  std::string js = utf8(jw.c_str(), (int)jw.size());
  const char *p = js.c_str();
  jv root;
  if (!jparse(&p, &root, 0)) {
    jv_free(&root);
    return 0;
  }
  jws(&p);
  if (*p != 0 || root.kind != 'a') {
    jv_free(&root);
    return 0;
  }
  std::string partition = utf8(pw.c_str(), (int)pw.size());
  auto job = std::make_shared<WinCookieJob>();
  job->req_id = win_cookie_alloc_req();
  job->is_set = true;
  job->partition = partition;
  job->want_persistent = (persistent != 0) && !partition.empty();
  job->skip_existing = (skip_existing != 0);
  job->req_gen = browser_gen_of(partition);
  job->items.reserve((size_t)root.n);

  for (int i = 0; i < root.n; i++) {
    WinCookieSetItem it;
    it.index = i;
    const jv *item = &root.at[i];
    if (item->kind != 'o') {
      it.path_utf8 = "/";
      it.status = 2;
      it.error = "cookie entry is not an object";
      job->items.push_back(std::move(it));
      continue;
    }
    const jv *iv = jget(item, "i");
    if (iv && iv->kind == 'n' && iv->s) it.index = (int32_t)strtol(iv->s, NULL, 10);
    const char *name = jtext(item, "name");
    const char *dom = jtext(item, "domain");
    const char *path = jtext(item, "path");
    if (!*path) path = "/";
    it.name_utf8 = name;
    it.domain_utf8 = dom;
    it.path_utf8 = path;
    const jv *perr = jget(item, "err");
    if (perr && perr->kind == 's' && perr->s && *perr->s) {
      it.status = 2;
      it.error = perr->s;
      job->items.push_back(std::move(it));
      continue;
    }
    const jv *vv = jget(item, "value");
    if (!vv || vv->kind != 's') {
      it.status = 2;
      it.error = "invalid cookie value";
      job->items.push_back(std::move(it));
      continue;
    }
    const char *val = vv->s ? vv->s : "";
    if (!*name || !*dom || path[0] != '/' || win_cookie_has_ctl(name) || win_cookie_has_ctl(val) ||
        win_cookie_has_ctl(dom) || win_cookie_has_ctl(path)) {
      it.status = 2;
      it.error = "invalid cookie fields";
      job->items.push_back(std::move(it));
      continue;
    }
    const jv *sv = jget(item, "secure"), *hv = jget(item, "httpOnly"), *hov = jget(item, "hostOnly"),
             *ev = jget(item, "expires"), *ssv = jget(item, "sameSite");
    bool host_only_ok = true;
    std::string wire_dom = dom;
    if (hov) {
      if (hov->kind == 't') {
        if (dom[0] == '.') host_only_ok = false;
      } else if (hov->kind == 'f') {
        if (dom[0] != '.') wire_dom = std::string(".") + dom;
      } else {
        host_only_ok = false;
      }
    }
    if (!host_only_ok) {
      it.status = 2;
      it.error = "invalid cookie hostOnly";
      job->items.push_back(std::move(it));
      continue;
    }
    it.domain_utf8 = wire_dom;
    bool secure = sv && sv->kind == 't';
    bool http_only = hv && hv->kind == 't';
    double expires = 0.0;
    if (ev && ev->kind == 'n') {
      expires = strtod(ev->s, NULL);
      if (!isfinite(expires) || expires > kBrowserCookieMaxExpires) {
        it.status = 2;
        it.error = "invalid cookie expires";
        job->items.push_back(std::move(it));
        continue;
      }
    }
    int ss = 2;
    bool ss_ok = true;
    if (ssv) {
      if (ssv->kind != 's' || !ssv->s || !*ssv->s) ss_ok = false;
      else if (!_stricmp(ssv->s, "unspecified")) ss = 0;
      else if (!_stricmp(ssv->s, "lax")) ss = 2;
      else if (!_stricmp(ssv->s, "strict")) ss = 3;
      else if (!_stricmp(ssv->s, "none")) {
        if (!secure) ss_ok = false;
        else ss = 1;
      } else ss_ok = false;
    }
    if (!ss_ok) {
      it.status = 2;
      it.error = "invalid cookie sameSite";
      job->items.push_back(std::move(it));
      continue;
    }
    it.cookie.name = uri_wide(name);
    it.cookie.value = uri_wide(val);
    it.cookie.domain = uri_wide(wire_dom);
    it.cookie.path = uri_wide(path);
    it.cookie.secure = secure;
    it.cookie.http_only = http_only;
    it.cookie.expires = expires;
    it.cookie.same_site = ss;
    win_cookie_asked_partition(item, it.cookie);
    it.slot_key = mb_win_cookie_key(it.cookie);
    it.status = 0;
    job->items.push_back(std::move(it));
  }
  jv_free(&root);

  win_cookie_enqueue(job);
  return job->req_id;
}
