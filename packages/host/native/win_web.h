// The web views' core on Windows (WebView2): its environments, a view made, wired, navigated, asked and let go of. Not
// where it shows: that is the shell's, which defines `View` (a WebView with fields of its own) and the functions this
// core calls (listed where the shell includes it, win_views.cpp).
//
// A view comes in two steps: make_web has the engine make its controller, made() then gives it the view's settings and
// events. A controller the engine makes by itself enters at the second.
#pragma once

static std::map<int, View *> views;  // by id
// Non-destructed process-lifetime COM holders: DLL static destructors must never invoke WebView2
// Release()/Close() under LdrShutdownProcess / DllMain(DLL_PROCESS_DETACH) loader lock or after
// CoUninitialize(). Standalone quit ends via TerminateProcess; tests release explicitly via mb_views_shutdown().
static ComPtr<ICoreWebView2Environment> &env = *new ComPtr<ICoreWebView2Environment>();
static int env_state;  // 0 not asked, 1 being made, 2 here, -1 failed
// The unbridged sites' environment (NativeView::site bridged=false: untrusted offline previews), one for the run, in
// a folder of its own (WebView2 takes one set of browser arguments a folder): its browser offline (OfflineEnvOptions)
static ComPtr<ICoreWebView2Environment> &unbridged_env = *new ComPtr<ICoreWebView2Environment>();
static int unbridged_env_state;  // 0 not asked, 1 being made, 2 here, -1 failed

// An offline browser's options: every connection it would make (a page's, a frame's, a preconnect, a DNS prefetch, a
// WebSocket, loopback included) sent to a proxy whose name never resolves (all names resolved to none, in the
// process), so none leaves it, not even a DNS query. A request the host answers (WebResourceRequested, taken before
// any proxy or name) is untouched: a site's own pages, as about: and blob: are.
class OfflineEnvOptions
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                          ICoreWebView2EnvironmentOptions> {
 public:
  // (`target_ver`: the runtime version it asks at least, never none: the loader refuses an environment without one)
  explicit OfflineEnvOptions(const std::wstring &target_ver) : target_ver_(target_ver) {}
  HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR *value) override {
    return dup(L"--proxy-server=http://invar.invalid:1 --proxy-bypass-list=<-loopback> "
               L"--host-resolver-rules=\"MAP * ~NOTFOUND\"",
               value);
  }
  HRESULT STDMETHODCALLTYPE put_AdditionalBrowserArguments(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_Language(LPWSTR *value) override { return dup(L"", value); }
  HRESULT STDMETHODCALLTYPE put_Language(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_TargetCompatibleBrowserVersion(LPWSTR *value) override {
    return dup(target_ver_.c_str(), value);
  }
  HRESULT STDMETHODCALLTYPE put_TargetCompatibleBrowserVersion(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_AllowSingleSignOnUsingOSPrimaryAccount(BOOL *allow) override {
    if (!allow) return E_POINTER;
    *allow = FALSE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_AllowSingleSignOnUsingOSPrimaryAccount(BOOL) override { return E_NOTIMPL; }

 private:
  std::wstring target_ver_;
  // `s` as a string the caller frees (CoTaskMemFree)
  static HRESULT dup(const wchar_t *s, LPWSTR *value) {
    if (!value) return E_POINTER;
    size_t n = (wcslen(s) + 1) * sizeof(wchar_t);
    *value = (LPWSTR)CoTaskMemAlloc(n);
    if (!*value) return E_OUTOFMEMORY;
    memcpy(*value, s, n);
    return S_OK;
  }
};
static ComPtr<ICoreWebView2EnvironmentOptions> (*win_test_env_options)(void) = NULL;  // test-only; NULL in prod
static void (*win_test_on_ctrl_req)(int vid) = NULL;                                  // test-only; NULL in prod
static void (*win_test_on_made)(int vid) = NULL;                                      // test-only; NULL in prod
static HRESULT (*win_test_create_env)(
    const wchar_t *dir, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *cb) = NULL;  // test-only; NULL in prod

static const wchar_t *runtime_dir(void);
static void win_web_ensure_com(void) {
  static thread_local bool checked = false;
  if (checked) return;
  checked = true;
  HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  if (hr == S_FALSE) CoUninitialize();
}
static HRESULT win_create_env(const wchar_t *dir, ICoreWebView2EnvironmentOptions *env_opts,
                              ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *cb) {
  if (win_test_create_env) return win_test_create_env(dir, cb);
  win_web_ensure_com();
  return CreateCoreWebView2EnvironmentWithOptions(runtime_dir(), dir, env_opts, cb);
}
static int runtime;    // what a test says of the runtime (1 installed, -1 not); 0, as the program has it: looked for

// A page's or a site's word for the app (`said`, taken as a frame begins: mb_host_view_site_next), counted as it comes.
static void said_push(View *v, std::wstring e) {
  v->said.push_back(std::move(e));
  v->said_arrived++;
}

static View *find(int vid) {
  auto it = views.find(vid);
  return it == views.end() ? NULL : it->second;
}

#include "win_browser_download.h"

static void run_scripts(View *v);
static void run_isolated(View *v);
static void forget_isolated(View *v);
static void iso_begin_nav(View *v, UINT64 nav);
static void iso_restore_staying_doc(View *v);
static bool isolated_supported(void);
static bool wants_isolated(const View *v) {
  return v && v->kind == 5 && (v->opts.isolated_bridge || v->opts.isolated_preload);
}
static void resume_view(View *v);
static void maybe_suspend(View *v);
static HRESULT popup_settle(View *v, bool give);
static void destroy_hidden_parent(View *v);
static void popup_given(View *v);
static bool popup_asked(View *v, ICoreWebView2NewWindowRequestedEventArgs *a, const wchar_t *uri, bool user);

// Another document in it: what was drawn of the one before is no frame of its (mb_views_prepared).
static void page_undrawn(View *v) {
  v->drawn_state = 0;
  v->drawn_gen++;
}

static std::wstring new_audio_token(void) {
  GUID g = {};
  CoCreateGuid(&g);
  wchar_t buf[40];
  _snwprintf_s(buf, _countof(buf), _TRUNCATE, L"%08lx%04x%04x%02x%02x%02x%02x%02x%02x%02x%02x",
               (unsigned long)g.Data1, g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3],
               g.Data4[4], g.Data4[5], g.Data4[6], g.Data4[7]);
  return buf;
}

static void eval_page_audio(View *v, const wchar_t *mode) {
  if (!v || !v->web || v->audio_tok.empty()) return;
  std::wstring js = L"window.__invarAudio&&window.__invarAudio('";
  js += mode;
  js += L"','";
  js += v->audio_tok;
  js += L"')";
  v->web->ExecuteScript(js.c_str(), NULL);
}

// `mute`: nothing of it heard. `hold`: its page's own audio stopped too, as it is put away; the app's mute alone
// leaves that running (what a page times by its sound goes on, and it is still told as playing).
static void sync_audio(View *v, bool mute, bool hold) {
  if (!v || !v->web) return;
  if (v->muted != mute) {
    v->muted = mute;
    ComPtr<ICoreWebView2_8> w8;
    if (SUCCEEDED(v->web.As(&w8))) w8->put_IsMuted(mute ? TRUE : FALSE);
  }
  if (v->audio_held != hold) {
    v->audio_held = hold;
    if (v->there && !v->suspended) eval_page_audio(v, hold ? L"suspend" : L"resume");
  }
}

// Whether the app has the view put away: not placed yet, placed not shown, or its window closed. That alone quiets a
// page; one only out of sight with its window (minimized, hidden, covered, the display off) plays on, as a browser's
// does, WebView2 told it is not visible (put_IsVisible) and it stopping its drawing and slowing its timers itself.
static bool put_away(const View *v) { return v->wid < 0 || !v->shown || !v->placed; }
// Whether the host holds the page still: put away, unless it asked to play on so (`background_playback`).
static bool page_held(const View *v) { return put_away(v) && !(v->kind == 5 && v->opts.background_playback); }
static void sync_view_audio(View *v) {
  bool held = page_held(v);
  sync_audio(v, v->user_muted || held, held);
}

static void dismiss_dialogs(View *v, bool notify) {
  if (v->dialogs.empty()) return;
  std::map<int, View::Dialog> pending;
  pending.swap(v->dialogs);
  if (notify && !v->closed) {
    said_push(v, L"{\"dialog_gone\":0}");
    mb_host_request_frame();
  }
  for (auto &entry : pending) entry.second.deferral->Complete();
}

static HRESULT script_dialog(View *v, ICoreWebView2ScriptDialogOpeningEventArgs *a) {
  if (!v || v->closed || !a || v->dialogs.size() >= 64 || v->dialog_seq == INT_MAX) return S_OK;
  COREWEBVIEW2_SCRIPT_DIALOG_KIND kind;
  if (FAILED(a->get_Kind(&kind))) return S_OK;
  bool prompt = kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_PROMPT;
  if (!prompt && kind != COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT && kind != COREWEBVIEW2_SCRIPT_DIALOG_KIND_CONFIRM)
    return S_OK;  // including beforeunload, never accepted
  LPWSTR url = nullptr, message = nullptr, initial = nullptr;
  std::wstring e;
  if (SUCCEEDED(a->get_Uri(&url)) && url && wcslen(url) <= 16384 &&
      SUCCEEDED(a->get_Message(&message)) && message && wcslen(message) <= 16384 &&
      (!prompt || (SUCCEEDED(a->get_DefaultText(&initial)) && (!initial || wcslen(initial) <= 16384)))) {
    e = L"{\"dialog_ask\":" + std::to_wstring(v->dialog_seq + 1) + L",\"kind\":";
    jstr(e, prompt ? L"prompt" : kind == COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT ? L"alert" : L"confirm");
    e += L",\"main_frame\":false,\"url\":";
    jstr(e, url);
    e += L",\"message\":";
    jstr(e, message);
    e += L",\"default\":";
    jstr(e, initial);
    e += L"}";
  }
  CoTaskMemFree(url);
  CoTaskMemFree(message);
  CoTaskMemFree(initial);
  View::Dialog dialog;
  if (e.empty() || FAILED(a->GetDeferral(&dialog.deferral)) || !dialog.deferral) return S_OK;
  dialog.args = a;
  dialog.prompt = prompt;
  v->dialogs[++v->dialog_seq] = dialog;
  said_push(v, e);
  mb_host_request_frame();
  return S_OK;
}

static void deny_pending_media(View *v, bool notify) {
  if (!v || v->media_asks.empty()) return;
  std::map<int, View::MediaAsk> pending;
  pending.swap(v->media_asks);
  for (auto &kv : pending) {
    if (kv.second.args) kv.second.args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
    if (kv.second.deferral) kv.second.deferral->Complete();
  }
  if (notify && !v->closed) {
    said_push(v, L"{\"media_gone\":0}");
    mb_host_request_frame();
  }
}

// Whether it is a web view: a page's, a site's or a browser's (kinds 2, 3, 5).
static bool is_web(const View *v) { return v && (v->kind == 2 || v->kind == 3 || v->kind == 5); }

// What a browser's (kind 5) page does going to `u`: 'g' go (an http(s) address with a host, about:blank), 'f' the
// device's files, 's' stopped (javascript:, data:, blob:, other about:), 'l' another scheme, told to the app as a link
// left by, not followed.
static char browser_rule(const std::wstring &u) {
  size_t colon = u.find(L':');
  if (colon == std::wstring::npos || colon == 0) return 's';
  for (size_t i = 0; i < colon; i++) {
    wchar_t c = u[i];
    if (!iswalnum(c) && c != L'+' && c != L'-' && c != L'.') return 's';
  }
  std::wstring sc = u.substr(0, colon);
  for (auto &c : sc) c = (wchar_t)towlower(c);
  if (sc == L"http" || sc == L"https") {
    if (u.compare(colon, 3, L"://") != 0) return 's';
    size_t h = colon + 3;
    if (u.find_first_of(L" \\\t\r\n") != std::wstring::npos) return 's';
    // its authority: a host not empty (an IPv6 one in brackets), a port all digits; a user before an @ let be here
    size_t end = u.find_first_of(L"/?#", h);
    std::wstring a = u.substr(h, end == std::wstring::npos ? std::wstring::npos : end - h);
    size_t at = a.rfind(L'@');
    if (at != std::wstring::npos) a = a.substr(at + 1);
    if (a.empty()) return 's';
    size_t host_end = a.size();
    if (a[0] == L'[') {
      size_t close = a.find(L']');
      if (close == std::wstring::npos || close < 2) return 's';
      host_end = close + 1;
      if (host_end < a.size() && a[host_end] != L':') return 's';
    } else {
      // (its port after its host's first colon: a name or an IPv4 address has none in it)
      size_t c = a.find(L':');
      if (c != std::wstring::npos) host_end = c;
      if (host_end == 0 || a.find_first_of(L"[]") < host_end) return 's';
    }
    for (size_t i = host_end + 1; i < a.size(); i++)
      if (!iswdigit(a[i])) return 's';
    return 'g';
  }
  if (sc == L"about") return _wcsicmp(u.c_str(), L"about:blank") == 0 ? 'g' : 's';
  if (sc == L"file") return 'f';
  if (sc == L"javascript" || sc == L"data" || sc == L"blob") return 's';
  return 'l';
}

// whether the app may send a browser to `u` (view_open, view_site_load): http(s) only, no user in it
static bool browser_addr_ok(const std::wstring &u) {
  if (browser_rule(u) != 'g' || _wcsnicmp(u.c_str(), L"about:", 6) == 0) return false;
  size_t h = u.find(L"://") + 3, end = u.find_first_of(L"/?#", h);
  std::wstring auth = u.substr(h, end == std::wstring::npos ? std::wstring::npos : end - h);
  return auth.find(L'@') == std::wstring::npos;
}

// A tag of this program's own (FNV-1a of its path, hex: win_life.h's, data_root.h mb_program_tag): its WebView2 data
// folder (where INVAR_DATA_DIR says none), its browsers' profile and a program that is no app's data folder kept apart
// from another app's of the same user.
// Empty where the program's path cannot be had: a browser then opens none (make_web), never one in a profile shared
// with another app's.
static std::wstring app_tag(void) {
  const wchar_t *tag = mb_win_program_tag();
  return tag ? std::wstring(tag) : std::wstring();
}

// The browsers' profiles: those of a partition (NativeView::browser's `partition`, "" the default) one InPrivate
// profile of this app's, none of another partition's (WebView2 keeps an InPrivate profile's data in memory, shared by
// the views of the same profile name while any is open, kept from no run to the next). A partition dropped
// (browser_drop_partition) goes on under a profile name never used before (its generation), the data of its views
// still open cleared.
static std::map<std::string, unsigned> browser_gens;
static unsigned browser_next_gen;

// The generation of `partition` now (0: the default's, never dropped).
static unsigned browser_gen_of(const std::string &partition) {
  auto it = browser_gens.find(partition);
  if (it != browser_gens.end()) return it->second;
  if (partition.empty()) return 0;
  return browser_gens.emplace(partition, ++browser_next_gen).first->second;
}

// The profile of `partition`'s browsers of generation `gen`.
static std::wstring browser_profile(unsigned gen) {
  std::wstring name = L"invar-browser-" + app_tag();
  if (gen == 0) return name;  // (the default's, as it always was)
  wchar_t g[16];
  swprintf(g, 16, L"-%u", gen);
  return name + g;
}

// Whether the http(s) address `u` is in one of browser `v`'s zones (leave_zones).
static bool in_zones(const View *v, const std::wstring &u) {
  if (v->zones.empty()) return false;
  std::string a = utf8(u.c_str(), (int)u.size());
  std::vector<const char *> zs;
  for (auto &z : v->zones) zs.push_back(z.c_str());
  return mb_url_in_zones(a.c_str(), zs.data(), (int)zs.size()) != 0;
}

// A browser's link left by (not followed), said to the app with whether a person's gesture set it off; its address
// not logged (the open web's: a query may carry a token).
static void leave_by(View *v, const wchar_t *u, bool gesture) {
  std::wstring e = L"{\"leave\":";
  jstr(e, u);
  e += gesture ? L",\"gesture\":true}" : L",\"gesture\":false}";
  said_push(v, e);
  vlog("view %d: browser left by a link%s", v->vid, gesture ? " (gesture)" : "");
  mb_host_request_frame();
}

// A page's or a site's main frame not let go to `u` (a link, a script, a new window): said to the app (leave) with
// whether a person's gesture set it off, as WebView2 says it (IsUserInitiated), where mb_url_leave_ok lets it be told:
// never about:, data:, blob:, javascript:, file:, an address with a control character in it, nor one of its own host
// (kPage, kSite); its address not logged.
static void page_left_by(View *v, const wchar_t *u, bool gesture) {
  if (!u) return;
  std::string a = utf8(u), own = utf8(v->kind == 3 ? kSite : kPage);
  if (!mb_url_leave_ok(a.c_str(), own.c_str())) return;
  std::wstring e = L"{\"leave\":";
  jstr(e, u);
  e += gesture ? L",\"gesture\":true}" : L",\"gesture\":false}";
  said_push(v, e);
  vlog("view %d: %s left by a link%s", v->vid, v->kind == 3 ? "site" : "page", gesture ? " (gesture)" : "");
  mb_host_request_frame();
}

static const wchar_t *browser_error_kind_name(int kind) {
  switch (kind) {
    case 1: return L"load_failed";
    case 2: return L"renderer_unresponsive";
    case 3: return L"renderer_exited";
    case 4: return L"browser_exited";
    default: return L"none";
  }
}

// Why a browser's page is not there (empty: it is), its kind and the address that is about: `url`, or where none is given
// the page it had, else the first it was to have.
static void set_browser_error(View *v, const std::wstring &msg, int kind, const std::wstring &url = std::wstring()) {
  v->error = msg;
  v->error_kind = msg.empty() ? 0 : kind;
  if (msg.empty()) v->error_url.clear();
  else v->error_url = !url.empty() ? url : !v->committed_url.empty() ? v->committed_url : v->start;
}

// The address of the document on screen (page_at), the one place it is taken: `Source` at the moments it is that
// document's: its content begins to load (it has committed), it changes its own address, its load is over. An error page
// of the browser's own keeps the address before it, as the blank page a web view starts on has none.
static void browser_settle_url(View *v) {
  if (!v || v->kind != 5 || v->closed || !v->web || v->content_error) return;
  LPWSTR uri = NULL;
  if (SUCCEEDED(v->web->get_Source(&uri)) && uri && *uri && _wcsnicmp(uri, L"chrome-error://", 15) != 0 &&
      (!v->committed_url.empty() || _wcsicmp(uri, L"about:blank") != 0)) {
    v->committed_url = uri;
  }
  CoTaskMemFree(uri);
  mb_host_request_frame();
}

// What a browser had going as its page's process ended, told over: its fullscreen, its sound, and with the browser's own
// process (no controller left to say it) its focus.
static void browser_page_gone(View *v, bool browser_process) {
  if (v->browser_fullscreen) {
    v->browser_fullscreen = false;
    said_push(v, L"{\"fullscreen\":false}");
  }
  if (v->audio_playing) {
    v->audio_playing = false;
    said_push(v, L"{\"audio_playing\":false}");
  }
  v->web_focused = false;
  if (browser_process && v->browser_focused) {
    v->browser_focused = false;
    said_push(v, L"{\"focus\":false}");
  }
}

// The keys go to `to` (NULL: the app's canvas): a focus still queued for any other browser, or kept for it till its
// window is back in use, is let go of.
static void browser_focus_elsewhere(const View *to) {
  for (auto &kv : views)
    if (kv.second != to) kv.second->pending_focus = kv.second->focus_back = false;
}

// Browser `v` given the keyboard, where its own window may have it (whichever is in place: asked between frames too).
static void browser_take_focus(View *v) {
  v->pending_focus = v->focus_back = false;
  if (mb_app_may_focus(v->wid)) v->ctl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
}

// Whether window `wid` is not the one in use now, itself or the one it is a surface in.
static bool window_out_of_use(int wid) {
  HWND h = (HWND)mb_app_hwnd_of(wid);
  return h && GetForegroundWindow() != GetAncestor(h, GA_ROOT);
}

static bool browser_is_visible_now(const View *v) {
  return v && !v->closed && v->wid >= 0 && v->shown && v->placed && win_is_visible(v->wid);
}

static void browser_clear_unresponsive(View *v) {
  if (v && v->kind == 5 && !v->closed && v->error_kind == 2) {
    set_browser_error(v, L"", 0);
    mb_host_request_frame();
  }
}

static bool web_needs_parent_handoff(const View *v) {
  return v && (v->hidden_parent_hwnd != NULL || v->parent_sync_due);
}

static bool web_needs_visual_bind(const View *v) {
  return v && v->comp && (v->visual_bind_due || !v->box || !v->content || !v->visual_stacked);
}

static bool web_not_ready_for_screen(const View *v) {
  return web_needs_parent_handoff(v) || web_needs_visual_bind(v);
}

static bool web_holds_hidden_until_visible(const View *v) {
  return v && v->kind == 5 && v->opts.background_playback;
}

static void browser_try_apply_pending_focus(View *v) {
  // (still in its hidden parent, awaiting reparent, or missing visual target: kept till ready on screen)
  if (!v || v->kind != 5 || v->closed || !v->pending_focus || web_not_ready_for_screen(v)) return;
  if (v->placed && !browser_is_visible_now(v)) {
    v->pending_focus = false;
    return;
  }
  if (v->ctl && browser_is_visible_now(v)) browser_take_focus(v);
}

static void fail(View *v, const char *why, HRESULT hr) {
  // (a popup not given to its page yet, and now none to come: its page told there is no window, the app why)
  if (v->popup_args && !v->closed) {
    popup_settle(v, false);
    // (its web view, made already, let go of: no page ever comes in it, and it would keep its partition's data open)
    if (v->ctl) v->ctl->Close();
    destroy_hidden_parent(v);
    v->ctl.Reset();
    v->comp.Reset();
    v->web.Reset();
    std::wstring e = L"{\"popup_failed\":";
    jstr(e, std::wstring(why, why + strlen(why)).c_str());
    said_push(v, e + L"}");
  }
  // (a browser's: why, said in its state, its load over: not a page left loading)
  if (v->kind == 5 && !v->closed) {
    if (v->error.empty()) {
      std::wstring w(why, why + strlen(why));
      set_browser_error(v, w, 1);
    } else if (v->error_kind == 0) {
      v->error_kind = 1;
    }
    v->loading = false;
    mb_host_request_frame();
  }
  // (a web view with no web view made, and none to come: its backing and temporary hidden parent let go of.
  // One whose page alone failed keeps it, its web view there for the next page)
  if (!v->ctl && is_web(v) && !v->closed) {
    destroy_hidden_parent(v);
    v->parent_sync_due = false;
    if (v->box) {
      release_view_visuals(v);
      mb_render_commit();
    }
  }
  if ((v->kind != 1 && v->loaded) || v->closed || v->failed) return;
  v->failed = true;
  vlog("view %d: failed: %s (0x%08lx)", v->vid, why, (unsigned long)hr);
  tell(v, -1);
  apply_visibility(v);
}

static HWND win_cookie_create_hidden_hwnd(void);

static void destroy_hidden_parent(View *v) {
  if (v && v->hidden_parent_hwnd) {
    DestroyWindow(v->hidden_parent_hwnd);
    v->hidden_parent_hwnd = NULL;
    v->handoff_due = false;
    v->handoff_tries = 0;
  }
}

static void handoff_later(View *v);

// Whether `h` is a live desktop-rooted window that WebView2 accepts as a composition controller parent
// (never NULL and never a message-only HWND or child of one, such as embed_mode's `embed_msg_hwnd`).
static bool web_parent_hwnd_ok(HWND h) {
  if (!h || !IsWindow(h)) return false;
  HWND root = GetAncestor(h, GA_ROOT);
  if (!root) return false;
  HWND desktop = GetDesktopWindow();
  return desktop && GetAncestor(root, GA_PARENT) == desktop;
}

static bool web_try_park_hidden(View *v) {
  if (!v || !v->ctl || v->hidden_parent_hwnd) return v && v->hidden_parent_hwnd != NULL;
  HWND hp = win_cookie_create_hidden_hwnd();
  if (!hp) return false;
  if (SUCCEEDED(v->ctl->put_ParentWindow(hp))) {
    v->hidden_parent_hwnd = hp;
    return true;
  }
  DestroyWindow(hp);
  return false;
}

static void web_reparent_or_defer(View *v, HWND target) {
  if (!v || !v->ctl || v->hidden_parent_hwnd) return;
  if (web_parent_hwnd_ok(target) && SUCCEEDED(v->ctl->put_ParentWindow(target))) {
    v->parent_sync_due = false;
    return;
  }
  v->parent_sync_due = true;
  web_try_park_hidden(v);
  if (captured == v->vid) {
    captured = 0;
    captured_buttons = 0;
    ReleaseCapture();
  }
  if (v->is_visible) {
    v->ctl->put_IsVisible(FALSE);
    v->is_visible = false;
  }
  handoff_later(v);
}

static void web_park_detached(View *v) {
  if (!v || !v->ctl || v->hidden_parent_hwnd) return;
  HWND fallback = (HWND)mb_app_hwnd();
  if (web_parent_hwnd_ok(fallback) && SUCCEEDED(v->ctl->put_ParentWindow(fallback))) {
    v->parent_sync_due = false;
    return;
  }
  v->parent_sync_due = true;
  web_try_park_hidden(v);
}

static HWND browser_create_parent_hwnd(View *v) {
  HWND first = (HWND)mb_app_hwnd();
  HWND own = v && v->wid >= 0 ? (HWND)mb_app_hwnd_of(v->wid) : first;
  if (v && v->kind == 5 && v->opts.background_playback &&
      (!own || !IsWindowVisible(own) || !web_parent_hwnd_ok(own))) {
    if (!v->hidden_parent_hwnd) v->hidden_parent_hwnd = win_cookie_create_hidden_hwnd();
    if (v->hidden_parent_hwnd) return v->hidden_parent_hwnd;
  }
  // Standalone mode: `first` is a live desktop-rooted top-level window that outlives secondary windows;
  // `made` moves the controller to its target window once created.
  if (web_parent_hwnd_ok(first)) return first;
  // Embed mode: `first` is `embed_msg_hwnd` (HWND_MESSAGE), which WebView2 rejects with E_FAIL (0x80004005),
  // and every embedded child surface can be detached while creation is in flight (which would abort with E_ABORT).
  // Host creation on a view-owned hidden top-level WS_POPUP until `made` / `apply_visibility` hands it off to a valid
  // desktop-rooted target (or until the target is visible for `background_playback` views).
  if (v) {
    if (!v->hidden_parent_hwnd) v->hidden_parent_hwnd = win_cookie_create_hidden_hwnd();
    return v->hidden_parent_hwnd;
  }
  return NULL;
}

// Whether the WebView2 controller of a view put away is idle enough to suspend its renderer process
// (ICoreWebView2_3::TrySuspend).
static bool can_suspend(const View *v) {
  if (v->closed || !v->web || !v->ctl || should_be_visible(v)) return false;
  // (one only out of sight with its window is not: between two songs it plays nothing, and the next must start)
  if (!page_held(v)) return false;
  if (!v->loaded || !v->told || v->loading || v->failed || v->snapping || v->still_state == 1) return false;
  if (!v->scripts.empty() || !v->iso_scripts.empty() || !v->reqs.empty()) return false;
  // (a popup and the page that opened it talk to each other: one suspended would hear nothing till it is shown again)
  if (v->popup_of) return false;
  for (auto &kv : views)
    if (kv.second->popup_of == v->vid) return false;
  // Do not suspend a view that has not been placed yet while its window is still visible (it is about to appear).
  if (!v->placed && win_is_visible(v->wid)) return false;
  return true;
}

static void resume_view(View *v) {
  if (!v || v->closed || !v->web) return;
  if (v->suspended) {
    ComPtr<ICoreWebView2_3> w3;
    if (SUCCEEDED(v->web.As(&w3))) w3->Resume();
    v->suspended = false;
  }
  run_scripts(v);
}

static void maybe_suspend(View *v) {
  if (!v || v->suspended || v->suspending || !can_suspend(v)) return;
  ComPtr<ICoreWebView2_3> w3;
  if (FAILED(v->web.As(&w3))) return;
  v->suspending = true;
  int vid = v->vid;
  auto cb_ran = std::make_shared<bool>(false);
  HRESULT hr = w3->TrySuspend(
      Callback<ICoreWebView2TrySuspendCompletedHandler>([vid, cb_ran](HRESULT r, BOOL ok) -> HRESULT {
        *cb_ran = true;
        View *view = find(vid);
        if (!view || view->closed) return S_OK;
        view->suspending = false;
        if (SUCCEEDED(r) && ok) {
          view->suspended = true;
          if (should_be_visible(view) || !can_suspend(view)) resume_view(view);
        } else {
          run_scripts(view);
        }
        return S_OK;
      }).Get());
  if (FAILED(hr) && !*cb_ran) {
    View *cur = find(vid);
    if (cur) cur->suspending = false;
  }
}

// The page's or player's picture taken anew (asynchronous for WebView2, synchronous for Media Foundation).
static void refresh_snap(View *v) {
  if (v->kind == 1) {
    win_player_snap(v);
    return;
  }
  if (!v->loaded || !v->web || !v->shown || !v->placed || v->w <= 0 || v->h <= 0 || v->snapping) return;
  ComPtr<IStream> st;
  if (FAILED(CreateStreamOnHGlobal(NULL, TRUE, &st))) return;
  int vid = v->vid;
  v->snapping = true;
  apply_visibility(v);
  auto cb_ran = std::make_shared<bool>(false);
  HRESULT hr = v->web->CapturePreview(
      COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, st.Get(),
      Callback<ICoreWebView2CapturePreviewCompletedHandler>([vid, st, cb_ran](HRESULT r) -> HRESULT {
        *cb_ran = true;
        View *v = find(vid);
        if (!v) return S_OK;
        v->snapping = false;
        if (SUCCEEDED(r)) decode_snap(v, st.Get());
        else vlog("view %d: its picture not taken (0x%08lx)", vid, (unsigned long)r);
        apply_visibility(v);
        mb_host_request_frame();
        return S_OK;
      }).Get());
  if (FAILED(hr) && !*cb_ran) {
    View *cur = find(vid);
    if (cur) {
      cur->snapping = false;
      apply_visibility(cur);
    }
  }
}

// ---- requests of its own host ----

static IStream *mem_stream(const void *data, size_t n) {
  return SHCreateMemStream((const BYTE *)data, (UINT)n);
}

static const wchar_t *reason(int status) {
  return status >= 200 && status < 300 ? L"OK" : status == 404 ? L"Not Found" : status >= 500 ? L"Error" : L"Status";
}

// A request's answer made by the environment `e` its web view is of (none where there is none).
static void respond_on(ICoreWebView2Environment *e, ICoreWebView2WebResourceRequestedEventArgs *args, int status,
                       const std::wstring &headers, const void *data, size_t n) {
  if (!e) return;
  ComPtr<IStream> st;
  st.Attach(mem_stream(data, n));
  ComPtr<ICoreWebView2WebResourceResponse> r;
  if (SUCCEEDED(e->CreateWebResourceResponse(st.Get(), status, reason(status), headers.c_str(), &r)))
    args->put_Response(r.Get());
}

static void respond(ICoreWebView2WebResourceRequestedEventArgs *args, int status, const std::wstring &headers,
                    const void *data, size_t n) {
  respond_on(env.Get(), args, status, headers, data, n);
}

// The environment view `v`'s web view is of: its own (an unbridged site's), else the run's.
static ICoreWebView2Environment *env_of(const View *v) { return v && v->env ? v->env.Get() : env.Get(); }

// the path (with its query) of a URI of `host`; empty when it is not one of its
static std::wstring path_of(const wchar_t *uri, const wchar_t *host) {
  size_t n = wcslen(host);
  if (!uri || _wcsnicmp(uri, host, n) != 0) return std::wstring();
  const wchar_t *p = uri + n;
  if (*p == 0) return L"/";
  if (*p != L'/' && *p != L'?') return std::wstring();
  std::wstring out = p;
  size_t hash = out.find(L'#');
  if (hash != std::wstring::npos) out.resize(hash);
  if (out.empty() || out[0] == L'?') out = L"/" + out;
  return out;
}

// whether `uri` holds a control character (below U+0020, or U+007F)
static bool has_control(const wchar_t *uri) {
  for (const wchar_t *p = uri; p && *p; p++)
    if (*p < 0x20 || *p == 0x7f) return true;
  return false;
}

// Whether an unbridged site's request for `uri` is one of its own for the app to answer: its own host's address, no
// control character in it
static bool site_unbridged_own_request(const wchar_t *uri) {
  return uri && !has_control(uri) && !path_of(uri, kSite).empty();
}

static void on_request(View *v, ICoreWebView2WebResourceRequestedEventArgs *args) {
  ComPtr<ICoreWebView2WebResourceRequest> rq;
  if (FAILED(args->get_Request(&rq))) return;
  LPWSTR uri = NULL, method = NULL;
  rq->get_Uri(&uri);
  rq->get_Method(&method);
  if (v->kind == 3 && v->unbridged && !site_unbridged_own_request(uri)) {
    // an unbridged site (an untrusted offline preview; its filter is every address): about:blank, about:srcdoc and
    // blob: its page's own, let be; anything else refused here, never sent (a frame's navigation WebView2 may start
    // before FrameNavigationStarting is cancelled, a subresource of another origin); its address not logged
    if (!uri || !mb_site_unbridged_local_url(utf8(uri).c_str())) {
      char said[320];
      vlog("view %d: unbridged site request to %s refused", v->vid,
           mb_url_said(uri ? utf8(uri).c_str() : NULL, said, sizeof said));
      respond_on(env_of(v), args, 403, L"Content-Type: text/plain", "", 0);
    }
    CoTaskMemFree(uri);
    CoTaskMemFree(method);
    return;
  }
  if (v->kind == 2) {
    // the page given, and nothing else of its host
    std::wstring p = path_of(uri, kPage);
    if (p == L"/") respond(args, 200, L"Content-Type: text/html; charset=utf-8", v->html.data(), v->html.size());
    else respond(args, 404, L"Content-Type: text/plain", "", 0);
    CoTaskMemFree(uri);
    CoTaskMemFree(method);
    return;
  }
  // (memory out: refused, no exception thrown through WebView2's call into a C host)
  Req *q = new (std::nothrow) Req;
  if (!q) {
    respond_on(env_of(v), args, 503, L"Content-Type: text/plain", "", 0);
    CoTaskMemFree(uri);
    CoTaskMemFree(method);
    return;
  }
  q->rid = ++v->next_req;
  q->args = args;
  args->GetDeferral(&q->deferral);
  ComPtr<IStream> body;
  if (SUCCEEDED(rq->get_Content(&body)) && body) {
    uint8_t buf[16384];
    ULONG n = 0;
    while (SUCCEEDED(body->Read(buf, sizeof buf, &n)) && n > 0) q->body.insert(q->body.end(), buf, buf + n);
  }
  COREWEBVIEW2_WEB_RESOURCE_CONTEXT rc = COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL;
  args->get_ResourceContext(&rc);
  bool page = rc == COREWEBVIEW2_WEB_RESOURCE_CONTEXT_DOCUMENT;
  std::wstring e = L"{\"req\":" + std::to_wstring(q->rid) + L",\"method\":";
  jstr(e, method ? method : L"GET");
  e += L",\"path\":";
  std::wstring path = path_of(uri, kSite);
  jstr(e, path.empty() ? L"/" : path.c_str());
  e += L",\"headers\":[";
  ComPtr<ICoreWebView2HttpRequestHeaders> hs;
  ComPtr<ICoreWebView2HttpHeadersCollectionIterator> it;
  bool first = true;
  if (SUCCEEDED(rq->get_Headers(&hs)) && SUCCEEDED(hs->GetIterator(&it))) {
    BOOL has = FALSE;
    while (SUCCEEDED(it->get_HasCurrentHeader(&has)) && has) {
      LPWSTR k = NULL, val = NULL;
      if (SUCCEEDED(it->GetCurrentHeader(&k, &val))) {
        if (!first) e += L',';
        first = false;
        e += L'[';
        jstr(e, k);
        e += L',';
        jstr(e, val);
        e += L']';
        if (k && _wcsicmp(k, L"Accept") == 0 && val && _wcsnicmp(val, L"text/html", 9) == 0) page = true;
        CoTaskMemFree(k);
        CoTaskMemFree(val);
      }
      BOOL more = FALSE;
      if (FAILED(it->MoveNext(&more)) || !more) break;
    }
  }
  e += L"],\"page\":";
  e += page ? L"true}" : L"false}";
  v->reqs[q->rid] = q;
  said_push(v, e);
  CoTaskMemFree(uri);
  CoTaskMemFree(method);
  // the site waits on the app's answer now
  outside(v, 0);
}

// The request answered as it stands (whole, or a page saying why there was none), or let go to fail (`broke`: its
// deferral ends with no answer: the host is not on the network, so the page sees a network error).
static void finish(View *v, Req *q, const std::wstring &error) {
  if (!q->headed) {
    std::string msg = error.empty() ? std::string("no answer") : utf8(error.c_str());
    respond_on(env_of(v), q->args.Get(), 502, L"Content-Type: text/plain; charset=utf-8", msg.data(), msg.size());
  } else if (error.empty()) {
    respond_on(env_of(v), q->args.Get(), q->status, q->headers, q->data.data(), q->data.size());
  } else {
    vlog("view %d: request %d broke off: %s", v->vid, q->rid, utf8(error.c_str()).c_str());
  }
  if (q->deferral) q->deferral->Complete();
  delete q;
}

// ---- making it ----

// What waits for the page runs, once it is there.
static void run_scripts(View *v) {
  if (!v->web || v->closed || v->unbridged) return;
  bool page = v->there && !v->scripts.empty();
  bool isolated = v->iso_there && !v->iso_wait_for_commit && v->iso_context && !v->iso_scripts.empty();
  if (!page && !isolated) return;
  if (v->suspended) resume_view(v);
  if (v->suspended || v->suspending) return;
  if (isolated) run_isolated(v);
  if (!page) return;
  std::vector<std::wstring> pending;
  pending.swap(v->scripts);
  for (auto &js : pending) v->web->ExecuteScript(js.c_str(), NULL);
}

static void sync_win_icon(View *v) {
  if (!v || v->closed || v->kind != 5 || !v->web) return;
  ComPtr<ICoreWebView2_15> s15;
  LPWSTR uri = NULL;
  std::wstring next;
  if (SUCCEEDED(v->web.As(&s15)) && s15 && SUCCEEDED(s15->get_FaviconUri(&uri)) && uri && *uri) {
    std::string u = utf8(uri);
    if (u.size() <= 2048 && mb_download_url_ok(u.c_str())) next = uri;
  }
  CoTaskMemFree(uri);
  if (v->icon != next) {
    v->icon = std::move(next);
    mb_host_request_frame();
  }
}

// Whether an unbridged site's page or frame may go to `uri`: its own host's addresses (no control character in
// them), about:blank, about:srcdoc and blob: (mb_site_unbridged_local_url), nothing else (no other about: address,
// nothing of the network's)
static bool site_unbridged_url_ok(const wchar_t *uri) {
  return uri && (site_unbridged_own_request(uri) || mb_site_unbridged_local_url(utf8(uri).c_str()) != 0);
}

// A frame's navigation in an unbridged site (an untrusted offline preview; FrameNavigationStarting): only to
// site_unbridged_url_ok's, any other stopped quietly (a script's, a refresh's, a nested frame's would reach the
// network); never said to the app (no frame of the page's leaves it), its address not logged.
static void on_frame_nav_start(View *v, ICoreWebView2NavigationStartingEventArgs *a) {
  if (!v || v->kind != 3 || !v->unbridged || !a) return;
  LPWSTR uri = NULL;
  HRESULT hr = a->get_Uri(&uri);
  if (FAILED(hr) || !uri || !site_unbridged_url_ok(uri)) {
    char said[320];
    vlog("view %d: unbridged site frame navigation to %s stopped", v->vid,
         mb_url_said(uri ? utf8(uri).c_str() : NULL, said, sizeof said));
    a->put_Cancel(TRUE);
  }
  CoTaskMemFree(uri);
}

static void on_nav_start(View *v, ICoreWebView2NavigationStartingEventArgs *a) {
  LPWSTR uri = NULL;
  a->get_Uri(&uri);
  std::wstring u = uri ? uri : L"";
  CoTaskMemFree(uri);
  bool about = _wcsnicmp(u.c_str(), L"about:", 6) == 0;
  bool ok;
  if (v->kind == 5) {
    // a browser's page (NavigationStarting is its main frame's): http(s) followed; the device's files, javascript:,
    // data:, blob: stopped; another scheme said to the app as a link left by, not followed, as is an http(s) one into
    // its zones (leave_zones: a link, a script, a redirect alike). A person's gesture as WebView2 says it; a redirect
    // carries on the gesture of the navigation it redirects.
    char rule = browser_rule(u);
    if (rule == 'g' && in_zones(v, u)) rule = 'l';
    BOOL user = FALSE, redirected = FALSE;
    UINT64 nav = 0;
    a->get_IsUserInitiated(&user);
    a->get_IsRedirected(&redirected);
    bool have_nav = SUCCEEDED(a->get_NavigationId(&nav));
    // (a redirect's: that of the navigation it is part of, as it started; WebView2's word for a new one; false where
    // neither is known)
    bool gesture = false;
    if (redirected) {
      auto it = have_nav ? v->nav_gestures.find(nav) : v->nav_gestures.end();
      gesture = it != v->nav_gestures.end() && it->second;
    } else {
      gesture = user != FALSE;
      if (have_nav) v->nav_gestures[nav] = gesture;
    }
    ok = rule == 'g' || (!v->popup_blob.empty() && u == v->popup_blob);
    if (rule == 'l') leave_by(v, u.c_str(), gesture);
    if (have_nav) v->nav_urls[nav] = u;
    if (!ok && have_nav) v->nav_gestures.erase(nav), v->nav_urls.erase(nav);
    if (ok && wants_isolated(v)) {
      v->iso_load_asked = false;
      iso_begin_nav(v, nav);
    } else if (!ok && wants_isolated(v)) {
      v->iso_load_asked = false;
      iso_restore_staying_doc(v);
    }
    if (!ok) vlog("view %d: browser navigation to a %s address stopped", v->vid, rule == 'f' ? "file" : "refused");
    else set_browser_error(v, L"", 0);
  } else if (v->kind == 3) {
    // (an unbridged site's: about: only about:blank and about:srcdoc, and blob:)
    ok = v->unbridged ? site_unbridged_url_ok(u.c_str()) : about || !path_of(u.c_str(), kSite).empty();
    // a link elsewhere: said to the app, not followed (page_left_by: data:, blob:, javascript:, file: quietly), with
    // whether a person's gesture set it off as a browser's is (a redirect's that of the navigation it redirects)
    BOOL user = FALSE, redirected = FALSE;
    UINT64 nav = 0;
    a->get_IsUserInitiated(&user);
    a->get_IsRedirected(&redirected);
    bool have_nav = SUCCEEDED(a->get_NavigationId(&nav));
    bool gesture = false;
    if (redirected) {
      auto it = have_nav ? v->nav_gestures.find(nav) : v->nav_gestures.end();
      gesture = it != v->nav_gestures.end() && it->second;
    } else {
      gesture = user != FALSE;
      if (have_nav) v->nav_gestures[nav] = gesture;
    }
    if (!ok) {
      if (have_nav) v->nav_gestures.erase(nav);
      page_left_by(v, u.c_str(), gesture);
    }
  } else {
    // only the page given: no link followed, nothing else loaded; a link elsewhere said to the app (leave)
    ok = about || !path_of(u.c_str(), kPage).empty();
    if (!ok) {
      // (its scheme and host alone: a link in the page may carry a code or a token)
      char said[320];
      vlog("view %d: navigation to %s cancelled", v->vid, mb_url_said(utf8(u.c_str()).c_str(), said, sizeof said));
      BOOL user = FALSE;
      a->get_IsUserInitiated(&user);
      page_left_by(v, u.c_str(), user != FALSE);
    }
  }
  if (!ok) a->put_Cancel(TRUE);
  else {
    resume_view(v);
    v->loading = true;
    v->there = false;
    v->progress = 0.15;  // (WebView2 says its load's steps alone: begun, content coming, document read, done)
  }
  mb_host_request_frame();
}

// What a page's frame says once Chromium has drawn it (tell_drawn), a message of the host's own, not handed on.
static const wchar_t *kDrawn = L"\x01invar-drawn";

// A page's readiness, once what it loaded is on the screen (as Android waits on WebView's visual state, Apple's hosts on
// WebKit's presentation update): told at its load, the app took away what covers it before WebView2 had put a frame in
// its visual, and the empty visual (black) showed for a frame or more. Chromium has drawn a frame by the page's second
// animation frame: its callback says so (kDrawn). At once where it does not show (put_IsVisible FALSE: it draws no
// frames, and nothing of it is on the screen to wait for).
static void tell_drawn(View *v) {
  if (!should_be_visible(v) || !v->placed || v->w <= 0 || v->h <= 0) {
    tell(v, 1);
    return;
  }
  v->web->ExecuteScript(L"requestAnimationFrame(function(){requestAnimationFrame(function(){"
                        L"window.chrome.webview.postMessage('\\u0001invar-drawn')})})",
                        NULL);
}

// A WebView2 navigation's failure in words (a browser's page_error).
static std::wstring web_error_words(COREWEBVIEW2_WEB_ERROR_STATUS st) {
  switch (st) {
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_COMMON_NAME_IS_INCORRECT:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_EXPIRED:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CLIENT_CERTIFICATE_CONTAINS_ERRORS:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_REVOKED:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CERTIFICATE_IS_INVALID:
      return L"the site's certificate was refused";
    case COREWEBVIEW2_WEB_ERROR_STATUS_SERVER_UNREACHABLE:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CANNOT_CONNECT:
    case COREWEBVIEW2_WEB_ERROR_STATUS_HOST_NAME_NOT_RESOLVED:
      return L"the site could not be reached";
    case COREWEBVIEW2_WEB_ERROR_STATUS_DISCONNECTED:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_ABORTED:
    case COREWEBVIEW2_WEB_ERROR_STATUS_CONNECTION_RESET:
      return L"the connection was lost (offline?)";
    case COREWEBVIEW2_WEB_ERROR_STATUS_TIMEOUT:
      return L"the site took too long to answer";
    case COREWEBVIEW2_WEB_ERROR_STATUS_ERROR_HTTP_INVALID_SERVER_RESPONSE:
      return L"the site's answer was not understood";
    case COREWEBVIEW2_WEB_ERROR_STATUS_REDIRECT_FAILED:
      return L"the site's redirect failed";
    default:
      return L"the page could not be loaded (" + std::to_wstring((int)st) + L")";
  }
}

static void on_nav_done(View *v, ICoreWebView2NavigationCompletedEventArgs *a) {
  UINT64 nav = 0;
  std::wstring going;
  if (SUCCEEDED(a->get_NavigationId(&nav))) {
    v->nav_gestures.erase(nav);
    auto it = v->nav_urls.find(nav);
    if (it != v->nav_urls.end()) {
      going = std::move(it->second);
      v->nav_urls.erase(it);
    }
  }
  BOOL ok = FALSE;
  a->get_IsSuccess(&ok);
  COREWEBVIEW2_WEB_ERROR_STATUS st = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
  a->get_WebErrorStatus(&st);
  // a page that came with an HTTP error status (the app's 404, a 502 saying why) is a page shown
  ComPtr<ICoreWebView2NavigationCompletedEventArgs2> a2;
  int code = 0;
  if (!ok && SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&a2)))) a2->get_HttpStatusCode(&code);
  // (a redirect to an address that then failed has the redirect's own status: no page, the browser's error page shown)
  if (code / 100 == 3 && v->content_error && nav == v->content_nav) code = 0;
  v->loading = false;
  v->progress = 1;
  page_undrawn(v);
  mb_host_request_frame();
  if (v->closed) return;
  if (ok || code > 0) {
    v->there = true;
    if (wants_isolated(v) && (nav == v->iso_nav || v->iso_nav == 0) && !v->iso_load_asked) {
      v->iso_wait_for_commit = false;
      v->iso_leaving_unique.clear();
      v->iso_has_doc = true;
      v->iso_there = true;
    }
    if (v->audio_held && v->web && !v->suspended) {
      eval_page_audio(v, L"suspend");
    }
    run_scripts(v);
    if (v->kind == 3 || v->kind == 5) {
      tell(v, 1);
    }
    if (v->kind == 5) {
      set_browser_error(v, L"", 0);
      // (as a rule settled since its content began; a document shown again whole from the history begins none, and an
      // empty answer with an error status is drawn as the browser's own page at the address asked for)
      UINT64 nav = 0;
      if (ok || (SUCCEEDED(a->get_NavigationId(&nav)) && nav == v->content_nav)) {
        v->content_error = false;
        browser_settle_url(v);
      }
      sync_win_icon(v);
    }
    if (v->loaded) {
      apply_visibility(v);
      return;
    }
    v->loaded = true;
    vlog("view %d: %s loaded", v->vid, v->kind == 3 ? "site page" : "page");
    stood(v);
    if (v->kind == 2) tell_drawn(v);
    else tell(v, 1);
    apply_visibility(v);
    return;
  }
  // one it went from (a link cancelled, a new one begun) is not a failure
  if (st == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED) {
    if (wants_isolated(v) && nav == v->iso_nav && !v->iso_load_asked && !v->content_error) iso_restore_staying_doc(v);
    return;
  }
  // a browser's: said (offline, a certificate refused, a host not found), the view kept for the next
  if (v->kind == 5) {
    if (wants_isolated(v)) {
      if (!v->content_error && nav == v->iso_nav && !v->iso_load_asked) {
        iso_restore_staying_doc(v);
      } else if (v->content_error) {
        v->iso_has_doc = false;
        v->iso_wait_for_commit = false;
        v->iso_load_asked = false;
        v->iso_leaving_unique.clear();
        v->iso_leaving_context = 0;
        v->iso_leaving_origin.clear();
        forget_isolated(v);
      }
    }
    v->icon.clear();
    set_browser_error(v, web_error_words(st), 1, going);
    vlog("view %d: browser page failed: %s (web error status %d, navigation %llu)", v->vid, utf8(v->error.c_str()).c_str(),
         (int)st, (unsigned long long)nav);
    tell(v, 1);
    apply_visibility(v);
    return;
  }
  fail(v, "the page could not be loaded", (HRESULT)st);
}

static void set_web_background(View *v, unsigned long rgba);

// A camera or microphone request of a site's (kind 3) or a browser's (kind 5) web view, from its main frame (`frame`
// 1, told `main_frame:true`), one of its iframes (0, told `main_frame:false`) or either, which cannot be told (-1, told
// without `main_frame`): always marked handled (an iframe's then never reaches the web view's own handler) and kept
// out of its profile; deferred to the app as `media_ask` where it asked for them (a site's from its own host alone,
// told as `site://svc`; a browser's from an http(s) address), else denied. Any other permission is left as it is.
static HRESULT handle_media_permission(View *v, ICoreWebView2PermissionRequestedEventArgs *a, int frame) {
  if (!a) return S_OK;
  COREWEBVIEW2_PERMISSION_KIND pkind = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
  if (FAILED(a->get_PermissionKind(&pkind))) return S_OK;
  const wchar_t *kname = NULL;
  if (pkind == COREWEBVIEW2_PERMISSION_KIND_MICROPHONE) kname = L"audio";
  else if (pkind == COREWEBVIEW2_PERMISSION_KIND_CAMERA) kname = L"video";
  else return S_OK;
  ComPtr<ICoreWebView2PermissionRequestedEventArgs2> a2;
  bool handled_ok = SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&a2))) && a2 && SUCCEEDED(a2->put_Handled(TRUE));
  ComPtr<ICoreWebView2PermissionRequestedEventArgs3> a3;
  bool no_save_ok = SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&a3))) && a3 && SUCCEEDED(a3->put_SavesInProfile(FALSE));
  if (!handled_ok || !no_save_ok || !v || v->closed || (v->kind != 5 && v->kind != 3) || !v->opts.media_ask ||
      v->media_asks.size() >= 64 || v->media_ask_seq >= INT_MAX) {
    a->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
    return S_OK;
  }
  LPWSTR uri = NULL;
  std::string u;
  if (SUCCEEDED(a->get_Uri(&uri)) && uri) u = utf8(uri);
  CoTaskMemFree(uri);
  // (a site's: its own host alone, a frame of another origin in it denied; a browser's: an http(s) one)
  bool own = v->kind == 3 && !u.empty() && !path_of(uri_wide(u).c_str(), kSite).empty();
  if (v->kind == 3 ? !own : (u.empty() || !mb_download_url_ok(u.c_str()))) {
    a->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
    return S_OK;
  }
  ComPtr<ICoreWebView2Deferral> def;
  if (FAILED(a->GetDeferral(&def)) || !def) {
    a->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
    return S_OK;
  }
  int ask = ++v->media_ask_seq;
  View::MediaAsk ma;
  ma.args = a;
  ma.deferral = def;
  v->media_asks[ask] = ma;
  // Pass WebView2's validated requesting URI straight to Pion's browser_media_origin without mb_url_said
  // (mb_host_canon strips trailing DNS dots, which would conflate distinct Web origins like example.com.).
  std::wstring wu = v->kind == 3 ? std::wstring(L"site://svc") : uri_wide(u);
  std::wstring e = L"{\"media_ask\":" + std::to_wstring(ask) + L",\"url\":";
  jstr(e, wu.c_str());
  if (frame > 0) e += L",\"main_frame\":true";
  else if (frame == 0) e += L",\"main_frame\":false";
  e += L",\"kinds\":[\"";
  e += kname;
  e += L"\"]}";
  said_push(v, e);
  mb_host_request_frame();
  return S_OK;
}

// An iframe of its page (ICoreWebView2_4's FrameCreated) given its own media permission handler
// (ICoreWebView2Frame3, which WebView2 also raises for the iframe's own nested ones), so its requests are told as an
// iframe's. One it cannot be given marks the view's for good: what reaches the web view's handler is told without
// `main_frame` from then on (an iframe's request could reach it as well as its main frame's). The handler holds the
// view's id alone, never the frame.
static void attach_frame_permission(View *v, ICoreWebView2Frame *frame) {
  if (!v) return;
  ComPtr<ICoreWebView2Frame3> f3;
  EventRegistrationToken tok = {};
  int vid = v->vid;
  if (!frame || FAILED(frame->QueryInterface(IID_PPV_ARGS(&f3))) || !f3 ||
      FAILED(f3->add_PermissionRequested(
          Callback<ICoreWebView2FramePermissionRequestedEventHandler>(
              [vid](ICoreWebView2Frame *, ICoreWebView2PermissionRequestedEventArgs2 *a) -> HRESULT {
                return handle_media_permission(find(vid), a, 0);
              })
              .Get(),
          &tok))) {
    v->subframe_perm_unguarded = true;
    vlog("view %d: an iframe's media requests could not be told apart; its main frame's told as either's", vid);
  }
}

// Now, ms, to well under one (GetTickCount64 goes on some 16 at a time).
static double now_ms(void) {
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

// A person's own input reached `v` now.
static void note_input(View *v) {
  v->last_input_ms = now_ms();
  v->has_input = true;
  v->input_seq++;
}

// How long ago a person's own input last reached `v`, ms (last_input_ms): none of a script's counted; -1 none yet.
static double input_age(const View *v) {
  if (!v->has_input) return -1.0;
  double age = now_ms() - v->last_input_ms;
  return age < 0 ? 0.0 : age;
}

// `invarHost`, as a web view runs it, a popup's its own (web_host_bridge.h).
static std::wstring host_bridge_js(bool is_popup) {
  return uri_wide(is_popup ? MB_HOST_BRIDGE_WEBVIEW2_POPUP_JS : MB_HOST_BRIDGE_WEBVIEW2_JS);
}

// What a bridged browser's page (its main frame, `main`, or an iframe) said to the app (`invarHost.post(text)`): told as
// `{"said":…}` with whether it is the main frame and origin "null" always: WebView2 gives the document's address
// (`Source`) alone, never its security origin (a sandboxed frame, or a document a Content-Security-Policy `sandbox`
// gave an opaque origin, has one whatever its address), and nothing that comes before its first word can say which:
// fail-closed. The page there for the scripts that wait. Nothing where the app asked for no bridge.
static HRESULT browser_said(View *v, ICoreWebView2WebMessageReceivedEventArgs *a, bool main) {
  if (!v || v->closed || v->kind != 5 || !v->opts.bridge || !a) return S_OK;
  LPWSTR text = NULL;
  if (FAILED(a->TryGetWebMessageAsString(&text)) || !text) {
    CoTaskMemFree(text);
    return S_OK;
  }
  std::wstring e = L"{\"said\":";
  jstr(e, text);
  CoTaskMemFree(text);
  e += main ? L",\"origin\":\"null\",\"main_frame\":true" : L",\"origin\":\"null\",\"main_frame\":false";
  // (with how long ago a person's own input last reached it: none of a script's counted; -1 none yet)
  double age = input_age(v);
  e += L",\"input_age_ms\":" + std::to_wstring((long long)age);
  e += L'}';
  said_push(v, e);
  v->there = true;
  run_scripts(v);
  mb_host_request_frame();
  return S_OK;
}

// An iframe of a bridged browser's page given its own web message handler (ICoreWebView2Frame2), so what it posts is
// told as an iframe's (`main_frame` false; origin "null", as every word on Windows: browser_said); one that cannot be given one says nothing (its words
// never told as its main frame's). The handler holds the view's id alone, never the frame.
static void attach_frame_said(View *v, ICoreWebView2Frame *frame) {
  if (!v || v->kind != 5 || !v->opts.bridge) return;
  ComPtr<ICoreWebView2Frame2> f2;
  EventRegistrationToken tok = {};
  int vid = v->vid;
  if (!frame || FAILED(frame->QueryInterface(IID_PPV_ARGS(&f2))) || !f2 ||
      FAILED(f2->add_WebMessageReceived(Callback<ICoreWebView2FrameWebMessageReceivedEventHandler>(
                                            [vid](ICoreWebView2Frame *, ICoreWebView2WebMessageReceivedEventArgs *a)
                                                -> HRESULT { return browser_said(find(vid), a, false); })
                                            .Get(),
                                        &tok)))
    vlog("view %d: an iframe's words could not be heard; none told", vid);
}

static void on_frame_created(View *v, ICoreWebView2FrameCreatedEventArgs *a) {
  if (!v) return;
  ComPtr<ICoreWebView2Frame> frame;
  if (!a || FAILED(a->get_Frame(&frame)) || !frame) {
    v->subframe_perm_unguarded = true;
    vlog("view %d: an iframe made could not be had; its main frame's media requests told as either's", v->vid);
    return;
  }
  attach_frame_permission(v, frame.Get());
  attach_frame_said(v, frame.Get());
}

// Its iframes watched as they are made (before anything loads in it, so none is missed); not watched, every media
// request it makes is told without `main_frame` (which frame asked cannot be told).
static void watch_frames(View *v) {
  if (!v || !v->web || v->frame_created_watched) return;
  ComPtr<ICoreWebView2_4> w4;
  int vid = v->vid;
  if (FAILED(v->web.As(&w4)) || !w4 ||
      FAILED(w4->add_FrameCreated(Callback<ICoreWebView2FrameCreatedEventHandler>(
                                      [vid](ICoreWebView2 *, ICoreWebView2FrameCreatedEventArgs *a) -> HRESULT {
                                        on_frame_created(find(vid), a);
                                        return S_OK;
                                      })
                                      .Get(),
                                  &v->frame_created_tok))) {
    vlog("view %d: its iframes could not be watched; its media requests told without which frame asked", vid);
    return;
  }
  v->frame_created_watched = true;
}

// Whether a request reaching its web view's own handler is its main frame's: every iframe of it watched so far (else
// it may be an iframe's as well).
static bool media_main_frame(const View *v) { return v && v->frame_created_watched && !v->subframe_perm_unguarded; }

// What a request reaching its web view's own handler is told as (handle_media_permission's `frame`): its main frame's
// (1) while media_main_frame, else either's (-1, told without `main_frame`).
static int media_view_frame(const View *v) { return media_main_frame(v) ? 1 : -1; }

static void unwatch_frames(View *v) {
  if (!v || !v->frame_created_watched) return;
  if (v->web) {
    ComPtr<ICoreWebView2_4> w4;
    if (SUCCEEDED(v->web.As(&w4)) && w4) w4->remove_FrameCreated(v->frame_created_tok);
  }
  v->frame_created_watched = false;
}

static bool view_wants_bridge(const View *v) {
  return v && v->kind != 5 && !(v->kind == 3 && v->unbridged);
}

static void first_navigate(View *v);

// What view `v`'s first navigation does now its gate says `act` (browser_bridge.h): go, or load no page (an error said).
static void gate_act(View *v, int act) {
  if (!v || v->closed) return;
  if (act == MB_GATE_GO) first_navigate(v);
  else if (act == MB_GATE_FAIL) fail(v, "its page's scripts could not be given to its web view", E_FAIL);
}

// `js` run at the start of each document of view `v`'s page (WebView2's AddScriptToExecuteOnDocumentCreated), counted
// in its gate already (mb_bridge_gate_add); its first navigation held till it is in (or refused: none then). With
// `then_preload`, its preload asked for once this one is in, never before (the two in their order, one at a time; its
// preload, counted already, refused with it where this one is).
static void gate_script(View *v, const std::wstring &js, bool then_preload) {
  int vid = v->vid;
  auto cb_ran = std::make_shared<bool>(false);
  HRESULT hr = v->web->AddScriptToExecuteOnDocumentCreated(
      js.c_str(), Callback<ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler>(
                      [vid, then_preload, cb_ran](HRESULT r, LPCWSTR) -> HRESULT {
                        *cb_ran = true;
                        View *v = find(vid);
                        if (!v) return S_OK;
                        bool ok = SUCCEEDED(r);
                        if (ok && then_preload && !v->closed && v->web) gate_script(v, uri_wide(v->preload), false);
                        v = find(vid);
                        if (v) gate_act(v, mb_bridge_gate_done(&v->gate, ok));
                        return S_OK;
                      })
                      .Get());
  if (FAILED(hr) && !*cb_ran) {
    View *cur = find(vid);
    if (cur) gate_act(cur, mb_bridge_gate_done(&cur->gate, 0));
  }
}

// Whether a browser asked for a bridge (NativeView::browser's `said`: its page's `invarHost` and web messages heard).
static bool browser_wants_bridge(const View *v) { return v && v->kind == 5 && v->opts.bridge; }

// View `v`'s web view let go of before anything loads in it (no controller, no web view left for any path to
// navigate), the view failed (`why`).
static void drop_web(View *v, const char *why, HRESULT hr) {
  if (v->ctl) v->ctl->Close();
  destroy_hidden_parent(v);
  v->ctl.Reset();
  v->comp.Reset();
  v->web.Reset();
  release_view_visuals(v);
  mb_render_commit();
  fail(v, why, hr);
}

#include "win_web_isolated.h"

static void configure_webview_core(View *v) {
  bool want_bridge = view_wants_bridge(v);
  ComPtr<ICoreWebView2Settings> s;
  if (SUCCEEDED(v->web->get_Settings(&s))) {
    s->put_IsScriptEnabled(TRUE);
    s->put_AreDevToolsEnabled(FALSE);
    s->put_IsStatusBarEnabled(FALSE);
    s->put_IsZoomControlEnabled(FALSE);
    s->put_AreHostObjectsAllowed(FALSE);
    // the page's way to the app (invarHost.post), its own messages, nothing else of the app's;
    // a browser's or an unbridged site's page none
    s->put_IsWebMessageEnabled(want_bridge || browser_wants_bridge(v) ? TRUE : FALSE);
    if (v->kind == 5 && v->opts.user_agent_app[0]) {
      ComPtr<ICoreWebView2Settings2> s2;
      if (SUCCEEDED(s.As(&s2)) && s2) {
        LPWSTR base_ua = NULL;
        if (SUCCEEDED(s2->get_UserAgent(&base_ua)) && base_ua) {
          std::wstring ua(base_ua);
          CoTaskMemFree(base_ua);
          if (!ua.empty()) ua += L' ';
          ua += uri_wide(v->opts.user_agent_app);
          s2->put_UserAgent(ua.c_str());
        }
      }
    }
  }
  int vid = v->vid;
  EventRegistrationToken tok;
  if (v->kind == 5 && v->opts.dialog_ask) {
    HRESULT hr = s ? s->put_AreDefaultScriptDialogsEnabled(FALSE) : E_FAIL;
    if (SUCCEEDED(hr))
      hr = v->web->add_ScriptDialogOpening(
          Callback<ICoreWebView2ScriptDialogOpeningEventHandler>(
              [vid](ICoreWebView2 *, ICoreWebView2ScriptDialogOpeningEventArgs *a) -> HRESULT {
                return script_dialog(find(vid), a);
              }).Get(), &v->dialog_tok);
    if (FAILED(hr)) {
      if (v->ctl) v->ctl->Close();
      destroy_hidden_parent(v);
      v->ctl.Reset();
      v->comp.Reset();
      v->web.Reset();
      release_view_visuals(v);
      mb_render_commit();
      fail(v, "its web view could not intercept script dialogs", hr);
      return;
    }
    v->dialog_watched = true;
  }
  // an unbridged site's frames: only its own and local addresses (on_frame_nav_start); where they cannot be watched
  // its web view is none, never left to load anything unwatched (fail-closed, as script dialogs above)
  if (v->kind == 3 && v->unbridged) {
    HRESULT hr = v->web->add_FrameNavigationStarting(
        Callback<ICoreWebView2NavigationStartingEventHandler>(
            [vid](ICoreWebView2 *, ICoreWebView2NavigationStartingEventArgs *a) -> HRESULT {
              on_frame_nav_start(find(vid), a);
              return S_OK;
            }).Get(),
        &tok);
    if (FAILED(hr)) {
      drop_web(v, "its web view could not watch its frames' navigations", hr);
      return;
    }
  }
  // (a browser's page, or an unbridged site's: nothing of the app's in it: no host script, no bridge, no audio hook,
  // no WebMessageReceived handler)
  if (want_bridge) {
    v->audio_tok = new_audio_token();
    static const char kAudioHook[] = MB_WEB_AUDIO_HOOK_JS;
    std::wstring init_js =
        host_bridge_js(v->is_popup);
    init_js.append(kAudioHook, kAudioHook + sizeof(kAudioHook) - 1);
    init_js += L"('";
    init_js += v->audio_tok;
    init_js += L"');";
    v->web->AddScriptToExecuteOnDocumentCreated(init_js.c_str(), NULL);
    v->web->add_WebMessageReceived(
        Callback<ICoreWebView2WebMessageReceivedEventHandler>(
            [vid](ICoreWebView2 *, ICoreWebView2WebMessageReceivedEventArgs *a) -> HRESULT {
              View *v = find(vid);
              LPWSTR text = NULL;
              bool got = v && !v->closed && view_wants_bridge(v) &&
                         SUCCEEDED(a->TryGetWebMessageAsString(&text)) && text;
              if (got && v->kind == 2 && wcscmp(text, kDrawn) == 0) {
                vlog("view %d: page drawn", v->vid);
                tell(v, 1);
                apply_visibility(v);
              } else if (got) {
                std::wstring e = L"{\"said\":";
                jstr(e, text);
                // (with how long ago a person's own input last reached it: none of a script's counted; -1 none yet)
                double age = input_age(v);
                e += L",\"input_age_ms\":" + std::to_wstring((long long)age);
                e += L'}';
                said_push(v, e);
                bool first = !v->there;
                v->there = true;
                if (first && v->audio_held && v->web && !v->suspended) {
                  eval_page_audio(v, L"suspend");
                }
                run_scripts(v);
                mb_host_request_frame();
              }
              CoTaskMemFree(text);
              return S_OK;
            }).Get(),
        &tok);
  }
  // (a browser's bridge, only where the app asked for one: `invarHost` (main frame and iframes, each heard by its own
  // handler: attach_frame_said), then its preload, each a script of its own (asked for one after the other, the
  // preload once invarHost's is in: it runs after invarHost is made, before any of its page's own, its own first
  // statement its own, a "use strict" kept), in every document; no audio hook. Its first navigation waits till both
  // are in its web view and its handler is added (gate_script, mb_bridge_gate), none where any is refused.)
  if (wants_isolated(v)) install_isolated(v);
  if (v->kind == 5 && (v->opts.bridge || v->opts.preload)) {
    if (v->opts.bridge) mb_bridge_gate_add(&v->gate);
    if (v->opts.preload) mb_bridge_gate_add(&v->gate);
    if (v->opts.bridge)
      gate_script(v, host_bridge_js(v->is_popup),
                  v->opts.preload != 0);
    else
      gate_script(v, uri_wide(v->preload), false);
    if (v->opts.bridge) {
      HRESULT hr = v->web->add_WebMessageReceived(
          Callback<ICoreWebView2WebMessageReceivedEventHandler>(
              [vid](ICoreWebView2 *, ICoreWebView2WebMessageReceivedEventArgs *a) -> HRESULT {
                return browser_said(find(vid), a, true);
              })
              .Get(),
          &tok);
      if (FAILED(hr)) {
        vlog("view %d: its page's words could not be heard; no page loaded", vid);
        gate_act(v, mb_bridge_gate_fail(&v->gate));
      }
    }
  }
  // (a browser's requests are the web's: none of them the app's to answer; for sites/pages use ICoreWebView2_22's
  // request-source-kinds filter so sandboxed/opaque-origin iframes and workers are intercepted too)
  // An unbridged site's: every address (on_request refuses all but its own and about:/blob:, none sent), and where
  // that filter cannot be added its web view is none (fail-closed, as its frames' watch above).
  if (v->kind != 5) {
    bool every = v->kind == 3 && v->unbridged;
    std::wstring filter = every ? std::wstring(L"*") : std::wstring(v->kind == 3 ? kSite : kPage) + L"/*";
    ComPtr<ICoreWebView2_22> w22;
    HRESULT hr;
    if (SUCCEEDED(v->web.As(&w22)) && w22) {
      hr = w22->AddWebResourceRequestedFilterWithRequestSourceKinds(
          filter.c_str(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL,
          COREWEBVIEW2_WEB_RESOURCE_REQUEST_SOURCE_KINDS_ALL);
    } else {
      hr = v->web->AddWebResourceRequestedFilter(filter.c_str(), COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL);
    }
    if (every && FAILED(hr)) {
      drop_web(v, "its web view could not watch its requests", hr);
      return;
    }
  }
}

static std::string kept_hex(const std::string &partition);
static bool kept_made(const std::string &hex, ICoreWebView2 *web, DWORD *pid);
static void win_kept_anchor_close(const std::string &hex, const std::string &next);
static bool kept_late(View *v);
static void kept_say_late(View *v);
static void kept_proc_ended(const std::string &hex, DWORD pid);

// Whether a missing DComp views visual during `made()` is transient and should defer binding until
// `moved_here` / `apply_place`, rather than failing creation before navigation:
// - `wid < 0`: detached via `mb_views_forget` while creation was in flight;
// - `wid == 0` with non-desktop `mb_app_hwnd_of(0)`: embed_mode's message-only slot 0 before first place
//   onto a real embedded child surface (`wid >= 1`);
// - `wid >= 0` with a desktop-rooted HWND whose composed swap chain is currently retrying (`mb_render_views_retrying`).
// Texture surfaces (`wid > 0`, `mb_app_hwnd_of(wid) == NULL`) and permanently non-composed opaque windows
// have no web view host and fail immediately without navigating.
static bool web_visuals_can_defer(const View *v) {
  if (!v) return false;
  if (v->wid < 0) return true;
  HWND own = (HWND)mb_app_hwnd_of(v->wid);
  if (v->wid == 0 && !web_parent_hwnd_ok(own)) return true;
  return web_parent_hwnd_ok(own) && mb_render_views_retrying(v->wid) != 0;
}

static void made(View *v, ICoreWebView2CompositionController *cc) {
  v->comp = cc;
  // (its visuals made as it opened, its backing placed since: made here only where they could not be then;
  // if visuals cannot be made yet on a transient target (detached, embed slot 0, or retrying composed chain),
  // defer visual creation and binding until moved_here / apply_place; permanent non-visual targets such as
  // texture surfaces or non-composed opaque windows fail here before navigating)
  bool have_visuals = false;
  if (FAILED(cc->QueryInterface(IID_PPV_ARGS(&v->ctl))) || FAILED(v->ctl->get_CoreWebView2(&v->web)) ||
      (!(have_visuals = (v->wid >= 0 && ensure_web_visuals(v))) && !web_visuals_can_defer(v))) {
    if (v->ctl) v->ctl->Close();
    destroy_hidden_parent(v);
    v->ctl.Reset();
    v->comp.Reset();
    v->web.Reset();
    release_view_visuals(v);
    mb_render_commit();
    fail(v, "its web view could not be made", E_FAIL);
    return;
  }
  if (v->kind == 5 && v->opts.persistent) {
    DWORD pid;
    bool astray = kept_made(kept_hex(v->partition), v->web.Get(), &pid);
    v->browser_pid = astray ? 0 : pid;
    if (astray) {
      v->ctl->Close();
      destroy_hidden_parent(v);
      v->ctl.Reset();
      v->comp.Reset();
      v->web.Reset();
      // (a popup is of its opener's browser process or of none: never opened again as a page of its own)
      if (v->popup_of) {
        fail(v, "the browser process of the browser that opened it ended", E_ABORT);
        return;
      }
      if (kept_late(v)) kept_say_late(v);
      return;
    }
    win_kept_anchor_close(kept_hex(v->partition), "");  // (its cookies are this one's now)
  }
  if (!have_visuals || !v->content) {
    v->visual_bind_due = true;
  } else if (FAILED(cc->put_RootVisualTarget(v->content.Get()))) {
    v->visual_bind_due = true;
  } else {
    v->visual_bind_due = false;
  }
  // (made with the first window or a temporary hidden host as its own: move non-background-playback views to their
  // desktop-rooted target window immediately — even if hidden, so offscreen/Gate-23 pages size to their target — while
  // keeping background_playback views on hidden_parent_hwnd until apply_visibility sees a visible target)
  if (v->wid >= 0 && v->hidden_parent_hwnd && !web_holds_hidden_until_visible(v)) {
    HWND target = (HWND)mb_app_hwnd_of(v->wid);
    if (web_parent_hwnd_ok(target) && SUCCEEDED(v->ctl->put_ParentWindow(target))) {
      v->parent_sync_due = false;
      destroy_hidden_parent(v);
    } else {
      v->parent_sync_due = true;
      if (web_parent_hwnd_ok(target)) handoff_later(v);
    }
  } else if (v->wid > 0 && !v->hidden_parent_hwnd) {
    web_reparent_or_defer(v, (HWND)mb_app_hwnd_of(v->wid));
  }
  // Sync cached visibility with the controller's actual initial state (FALSE if the initial parent HWND was hidden).
  BOOL init_vis = TRUE;
  if (SUCCEEDED(v->ctl->get_IsVisible(&init_vis))) v->is_visible = init_vis != FALSE;
  // (its background before its page is drawn: a browser's the app's where it gave one, else white)
  set_web_background(v, v->kind == 5 && v->opts.has_bg ? v->opts.bg : 0xFFFFFFFFul);
  ComPtr<ICoreWebView2Controller3> c3;
  if (SUCCEEDED(v->ctl.As(&c3))) {
    c3->put_ShouldDetectMonitorScaleChanges(FALSE);
    // (its window's scale, even when the async callback runs while another window is current)
    double s = v->wid >= 0 ? (v->wid == mb_app_wid() ? scale_now() : mb_app_scale_for(v->wid)) : 0;
    if (s > 0) c3->put_RasterizationScale(v->raster = s);
  }
  if (v->zoom != 1) v->ctl->put_ZoomFactor(v->zoom);
  int vid = v->vid;
  EventRegistrationToken tok;
  // A page can hold keyboard focus. Offer its accelerator keys to the app's window-wide handler first, as the window's
  // the page is in; other keys stay with the page. The app decides using the same configurable bindings as it uses over
  // its own canvas.
  v->ctl->add_AcceleratorKeyPressed(
      Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
          [vid](ICoreWebView2Controller *, ICoreWebView2AcceleratorKeyPressedEventArgs *a) -> HRESULT {
            View *view = find(vid);
            COREWEBVIEW2_KEY_EVENT_KIND kind;
            UINT key = 0;
            if (!view || view->closed || !is_web(view) ||
                FAILED(a->get_KeyEventKind(&kind)) || FAILED(a->get_VirtualKey(&key)))
              return S_OK;
            if (kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP ||
                kind == COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_UP) {
              int32_t mods = 0;
              if (mb_win_key_types(key, &mods)) mods &= ~(2 | 4);
              // WebView2 stops firing AcceleratorKeyPressed for a letter once Ctrl/Alt is released first:
              // drain all page-taken held keys on modifier release without swallowing the modifier key-up.
              if (key == VK_CONTROL || key == VK_LCONTROL || key == VK_RCONTROL ||
                  key == VK_MENU || key == VK_LMENU || key == VK_RMENU) {
                mb_host_window_key_up(view->wid, 0, mods);
                return S_OK;
              }
              if (mb_host_window_key_up(view->wid, (uint16_t)key, mods)) a->put_Handled(TRUE);
              return S_OK;
            }
            if (kind != COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN &&
                kind != COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN)
              return S_OK;
            // (a person's own key on its page: WebView2's from the system's keyboard, none a script makes; plain
            // character keys are the page's alone and never offered here)
            note_input(view);
            // (a character the page is typed with AltGr: its own, no shortcut of the app's)
            int32_t mods = 0;
            if (mb_win_key_types(key, &mods)) return S_OK;
            int32_t code = mb_win_page_key(key, mods, MapVirtualKeyW(key, MAPVK_VK_TO_CHAR));
            // (WebView2 never says a page left a key: what is asked of a key left over is asked here too, before the page)
            int wid = view->wid;
            COREWEBVIEW2_PHYSICAL_KEY_STATUS pks = {};
            BOOL was_down = SUCCEEDED(a->get_PhysicalKeyStatus(&pks)) && pks.WasKeyDown;
            // On a fresh physical press (not auto-repeat), drain any stale held entry first so an untaken
            // new press cannot leave a phantom entry behind, while auto-repeat never releases an active hold.
            if (!was_down) mb_host_window_key_up(wid, (uint16_t)key, mods);
            int32_t ask_mods = mods | (was_down ? MB_KEY_REPEAT : 0);
            if (code && (mb_host_window_key(wid, code, ask_mods) ||
                         mb_host_window_key(wid, code, ask_mods | MB_KEY_LEFT_OVER))) {
              mb_host_window_key_record(wid, (uint16_t)key, code);
              a->put_Handled(TRUE);
            }
            return S_OK;
          }).Get(),
      &tok);
  configure_webview_core(v);
  if (!v->web) return;  // script dialog interception failed before navigation
  HRESULT rhr = v->web->add_WebResourceRequested(
      Callback<ICoreWebView2WebResourceRequestedEventHandler>(
          [vid](ICoreWebView2 *, ICoreWebView2WebResourceRequestedEventArgs *a) -> HRESULT {
            View *v = find(vid);
            if (v && v->kind != 5) on_request(v, a);
            return S_OK;
          }).Get(),
      &tok);
  HRESULT nhr = v->web->add_NavigationStarting(
      Callback<ICoreWebView2NavigationStartingEventHandler>(
          [vid](ICoreWebView2 *, ICoreWebView2NavigationStartingEventArgs *a) -> HRESULT {
            View *v = find(vid);
            if (v) on_nav_start(v, a);
            return S_OK;
          }).Get(),
      &tok);
  // (an unbridged site whose requests or navigations could not be watched: none, never left to load unwatched)
  if (v->kind == 3 && v->unbridged && (FAILED(rhr) || FAILED(nhr))) {
    drop_web(v, "its web view could not watch its requests and navigations", FAILED(rhr) ? rhr : nhr);
    return;
  }
  v->web->add_NavigationCompleted(
      Callback<ICoreWebView2NavigationCompletedEventHandler>(
          [vid](ICoreWebView2 *, ICoreWebView2NavigationCompletedEventArgs *a) -> HRESULT {
            View *v = find(vid);
            if (v) on_nav_done(v, a);
            return S_OK;
          }).Get(),
      &tok);
  if (!watch_downloads(v)) {
    // (let go of before anything loads in it: no controller, no web view left for any path to navigate)
    if (v->ctl) v->ctl->Close();
    destroy_hidden_parent(v);
    v->ctl.Reset();
    v->comp.Reset();
    v->web.Reset();
    release_view_visuals(v);
    mb_render_commit();
    fail(v, "its web view could not keep downloads from being written", E_NOINTERFACE);
    return;
  }
  // camera/microphone permission requests on kind-5 browsers and kind-3 sites: always intercept to suppress WebView2's
  // default prompt and profile persistence (`SavesInProfile = FALSE`); defer to the app when `media_ask` is enabled
  // (a site's: from its own host alone, told as `site://svc`), else deny immediately (fail-closed). Each iframe's
  // requests are taken first by its own frame's handler (watch_frames: told `main_frame:false`, marked handled so they
  // never reach the web view's), so what reaches the web view's handler is the main frame's, told `main_frame:true`
  // while every frame made so far is watched, else told without `main_frame` (it may be an iframe's). If registration
  // fails, tear down the view rather than navigating unguarded.
  if (v->kind == 5 || v->kind == 3) {
    HRESULT phr = v->web->add_PermissionRequested(
        Callback<ICoreWebView2PermissionRequestedEventHandler>(
            [vid](ICoreWebView2 *, ICoreWebView2PermissionRequestedEventArgs *a) -> HRESULT {
              View *v = find(vid);
              return handle_media_permission(v, a, media_view_frame(v));
            })
            .Get(),
        &v->perm_tok);
    if (FAILED(phr)) {
      if (v->dl_watched && v->web) {
        ComPtr<ICoreWebView2_4> w4;
        if (SUCCEEDED(v->web.As(&w4))) w4->remove_DownloadStarting(v->dl_tok);
        v->dl_watched = false;
      }
      if (v->ctl) v->ctl->Close();
      destroy_hidden_parent(v);
      v->ctl.Reset();
      v->comp.Reset();
      v->web.Reset();
      release_view_visuals(v);
      mb_render_commit();
      fail(v, "its web view could not guard site media permissions", phr);
      return;
    }
    v->perm_watched = true;
    watch_frames(v);
    // Best-effort native favicon URI tracking (ICoreWebView2_15, validated strictly as http(s) <= 2048 bytes).
    ComPtr<ICoreWebView2_15> w15;
    if (SUCCEEDED(v->web.As(&w15)) && w15) {
      if (SUCCEEDED(w15->add_FaviconChanged(
              Callback<ICoreWebView2FaviconChangedEventHandler>(
                  [vid](ICoreWebView2 *, IUnknown *) -> HRESULT {
                    sync_win_icon(find(vid));
                    return S_OK;
                  })
                  .Get(),
              &v->fav_tok))) {
        v->fav_watched = true;
      }
    }
  }
  // has get_Uri, put_/get_NewWindow, put_/get_Handled, get_IsUserInitiated, GetDeferral and get_WindowFeatures, its
  // ...Args2 get_Name, its ...Args3 get_OriginalSourceFrameInfo: no method, no body. A form sent to a new window is
  // therefore loaded here by its address (a GET); refusing every new window instead would break each plain
  // target=_blank link.
  v->web->add_NewWindowRequested(
      Callback<ICoreWebView2NewWindowRequestedEventHandler>(
          [vid](ICoreWebView2 *, ICoreWebView2NewWindowRequestedEventArgs *a) -> HRESULT {
            a->put_Handled(TRUE);
            View *v = find(vid);
            LPWSTR uri = NULL;
            a->get_Uri(&uri);
            BOOL asked_user = FALSE;
            a->get_IsUserInitiated(&asked_user);
            if (v && v->kind == 5 && v->web && v->opts.window_open &&
                popup_asked(v, a, uri && *uri ? uri : L"about:blank", asked_user != FALSE)) {
              // (answered: its web view given it, or on its way, or none)
            } else if (v && v->kind == 5 && uri && v->web) {
              char rule = browser_rule(uri);
              if (rule == 'g' && in_zones(v, uri)) rule = 'l';
              BOOL user = asked_user;
              if (rule == 'g' && v->opts.open_tab) {
                // (the app asked to be told of new windows: an http(s) address told as a tab to open, nothing
                // loaded here; about:blank and the rest never)
                if (_wcsnicmp(uri, L"about:", 6) != 0) {
                  std::wstring e = L"{\"open_tab\":";
                  jstr(e, uri);
                  e += user ? L",\"gesture\":true}" : L",\"gesture\":false}";
                  said_push(v, e);
                  vlog("view %d: browser new window told as a tab%s", v->vid, user ? " (gesture)" : "");
                  mb_host_request_frame();
                }
              } else if (rule == 'g') {
                resume_view(v);
                if (wants_isolated(v)) {
                  v->iso_load_asked = true;
                  iso_begin_nav(v, 0);
                }
                if (FAILED(v->web->Navigate(uri)) && wants_isolated(v)) iso_restore_staying_doc(v);
              } else if (rule == 'l') {
                leave_by(v, uri, user != FALSE);
              }
            } else if (v && (v->kind == 2 || v->kind == 3) && uri && v->web) {
              // (a page's or a site's: none made. A site's own host's address goes there in this view, as a link of
              // its followed (as Android's WebView, with no window of another, Apple's and Linux's do; WebView2 says
              // no method, as a browser's above); a page's own and about: nothing; any other said to the app (leave),
              // page_left_by's)
              BOOL user = asked_user;
              bool own = !path_of(uri, v->kind == 3 ? kSite : kPage).empty();
              if (own && v->kind == 3) {
                resume_view(v);
                v->web->Navigate(uri);
              } else if (!own && _wcsnicmp(uri, L"about:", 6) != 0) {
                page_left_by(v, uri, user != FALSE);
              }
            }
            CoTaskMemFree(uri);
            return S_OK;
          }).Get(),
      &tok);
  if (v->kind == 2 || v->kind == 3) {
    // (a new document: what was drawn is the one's before. A site's cancels its pending media prompts, as a browser's)
    v->web->add_ContentLoading(Callback<ICoreWebView2ContentLoadingEventHandler>(
                                   [vid](ICoreWebView2 *, ICoreWebView2ContentLoadingEventArgs *) -> HRESULT {
                                     View *v = find(vid);
                                     if (!v || v->closed) return S_OK;
                                     page_undrawn(v);
                                     if (v->kind == 3) deny_pending_media(v, true);
                                     return S_OK;
                                   }).Get(),
                               &tok);
  }
  if (SUCCEEDED(v->ctl->add_LostFocus(
          Callback<ICoreWebView2FocusChangedEventHandler>(
              [vid](ICoreWebView2Controller *, IUnknown *) -> HRESULT {
                View *v = find(vid);
                if (!v || v->closed) return S_OK;
                int wid = v->wid;
                bool release_keys = is_web(v);
                v->web_focused = false;
                if (v->kind == 5 && v->browser_focused) {
                  v->browser_focused = false;
                  if (window_out_of_use(wid)) v->focus_back = true;
                  said_push(v, L"{\"focus\":false}");
                  mb_host_request_frame();
                }
                if (release_keys) {
                  HWND own = wid >= 0 ? (HWND)mb_app_hwnd_of(wid) : (HWND)mb_app_hwnd();
                  if (!own || GetFocus() != own) mb_host_window_key_up(wid, 0, 0);
                }
                return S_OK;
              })
              .Get(),
          &v->lost_focus_tok))) {
    v->lost_focus_watched = true;
  }
  if (is_web(v) && SUCCEEDED(v->ctl->add_GotFocus(
          Callback<ICoreWebView2FocusChangedEventHandler>(
              [vid](ICoreWebView2Controller *, IUnknown *) -> HRESULT {
                View *v = find(vid);
                if (!v || v->closed) return S_OK;
                v->web_focused = true;
                if (v->kind == 5) {
                  browser_focus_elsewhere(v);
                  v->focus_back = false;
                  if (!v->browser_focused) {
                    v->browser_focused = true;
                    said_push(v, L"{\"focus\":true}");
                    mb_host_request_frame();
                  }
                }
                return S_OK;
              })
              .Get(),
          &v->got_focus_tok))) {
    v->got_focus_watched = true;
  }
  if (v->kind == 5) {
    // (a document's own change of its address: pushState, a hash. A new document's comes here before it is known to be
    // an error page: ContentLoading's to say)
    if (SUCCEEDED(v->web->add_SourceChanged(
            Callback<ICoreWebView2SourceChangedEventHandler>(
                [vid](ICoreWebView2 *, ICoreWebView2SourceChangedEventArgs *args) -> HRESULT {
                  View *v = find(vid);
                  if (!v || v->closed) return S_OK;
                  BOOL is_new = TRUE;
                  if (args) args->get_IsNewDocument(&is_new);
                  if (!is_new) {
                    browser_settle_url(v);
                    // A fragment or history.pushState navigation can finish without a new document or NavigationStarting.
                    if (wants_isolated(v) && (v->iso_wait_for_commit || v->iso_load_asked) && !v->loading) {
                      iso_restore_staying_doc(v);
                    }
                  }
                  browser_clear_unresponsive(v);
                  mb_host_request_frame();
                  return S_OK;
                })
                .Get(),
            &v->src_tok))) {
      v->src_watched = true;
    }
    // HTML element fullscreen transitions stay in-place; the app resizes the view.
    if (SUCCEEDED(v->web->add_ContainsFullScreenElementChanged(
            Callback<ICoreWebView2ContainsFullScreenElementChangedEventHandler>(
                [vid](ICoreWebView2 *sender, IUnknown *) -> HRESULT {
                  View *v = find(vid);
                  if (!v || v->closed || !sender) return S_OK;
                  BOOL fs = FALSE;
                  if (SUCCEEDED(sender->get_ContainsFullScreenElement(&fs))) {
                    bool on = fs != FALSE;
                    if (on != v->browser_fullscreen) {
                      v->browser_fullscreen = on;
                      said_push(v, on ? L"{\"fullscreen\":true}" : L"{\"fullscreen\":false}");
                      mb_host_request_frame();
                    }
                  }
                  return S_OK;
                })
                .Get(),
            &v->fs_tok))) {
      v->fs_watched = true;
    }
    ComPtr<ICoreWebView2_8> w8_audio;
    if (SUCCEEDED(v->web.As(&w8_audio)) && w8_audio) {
      if (SUCCEEDED(w8_audio->add_IsDocumentPlayingAudioChanged(
              Callback<ICoreWebView2IsDocumentPlayingAudioChangedEventHandler>(
                  [vid](ICoreWebView2 *sender, IUnknown *) -> HRESULT {
                    View *v = find(vid);
                    if (!v || v->closed || !sender) return S_OK;
                    ComPtr<ICoreWebView2_8> s8;
                    BOOL playing = FALSE;
                    if (SUCCEEDED(sender->QueryInterface(IID_PPV_ARGS(&s8))) && s8 &&
                        SUCCEEDED(s8->get_IsDocumentPlayingAudio(&playing))) {
                      bool on = playing != FALSE;
                      if (on != v->audio_playing) {
                        v->audio_playing = on;
                        said_push(v, on ? L"{\"audio_playing\":true}" : L"{\"audio_playing\":false}");
                        mb_host_request_frame();
                      }
                    }
                    return S_OK;
                  })
                  .Get(),
              &v->audio_playing_tok))) {
        v->audio_watched = true;
        BOOL playing = FALSE;
        if (SUCCEEDED(w8_audio->get_IsDocumentPlayingAudio(&playing))) {
          v->audio_playing = playing != FALSE;
        }
      }
    }
    // (a browser's load's steps: its content coming, its document read; a new document cancels pending media prompts)
    v->web->add_ContentLoading(Callback<ICoreWebView2ContentLoadingEventHandler>(
                                   [vid](ICoreWebView2 *, ICoreWebView2ContentLoadingEventArgs *a) -> HRESULT {
                                     View *v = find(vid);
                                     if (v && !v->closed) {
                                       BOOL error_page = FALSE;
                                       if (a) a->get_IsErrorPage(&error_page), a->get_NavigationId(&v->content_nav);
                                       v->content_error = error_page != FALSE;
                                       page_undrawn(v);
                                       browser_settle_url(v);
                                       browser_clear_unresponsive(v);
                                       dismiss_dialogs(v, true);
                                       deny_pending_media(v, true);
                                       if (!v->icon.empty()) {
                                         v->icon.clear();
                                         mb_host_request_frame();
                                       }
                                     }
                                     if (v && v->loading && v->progress < 0.5) v->progress = 0.5, mb_host_request_frame();
                                     return S_OK;
                                   }).Get(),
                               &tok);
    ComPtr<ICoreWebView2_2> w2;
    if (SUCCEEDED(v->web.As(&w2)))
      w2->add_DOMContentLoaded(Callback<ICoreWebView2DOMContentLoadedEventHandler>(
                                   [vid](ICoreWebView2 *, ICoreWebView2DOMContentLoadedEventArgs *) -> HRESULT {
                                     View *v = find(vid);
                                     browser_clear_unresponsive(v);
                                     if (v && v->loading && v->progress < 0.8) v->progress = 0.8, mb_host_request_frame();
                                     return S_OK;
                                   }).Get(),
                               &tok);
    // (the link the pointer is over, where the app asked: WebView2's status text, its own status bar off; told as it
    // changes, "" over none; words that are no address a browser follows or leaves by told as none)
    ComPtr<ICoreWebView2_12> w12;
    if (v->opts.hover && SUCCEEDED(v->web.As(&w12)))
      w12->add_StatusBarTextChanged(
          Callback<ICoreWebView2StatusBarTextChangedEventHandler>([vid](ICoreWebView2 *sender, IUnknown *) -> HRESULT {
            View *v = find(vid);
            ComPtr<ICoreWebView2_12> s12;
            LPWSTR text = NULL;
            if (!v || v->closed || !sender || FAILED(sender->QueryInterface(IID_PPV_ARGS(&s12))) ||
                FAILED(s12->get_StatusBarText(&text)))
              return S_OK;
            std::wstring u = text ? text : L"";
            CoTaskMemFree(text);
            char rule = u.empty() ? 's' : browser_rule(u);
            if ((rule != 'g' && rule != 'l') || _wcsnicmp(u.c_str(), L"about:", 6) == 0) u.clear();
            if (u == v->hovered) return S_OK;
            v->hovered = u;
            std::wstring e = L"{\"hover\":";
            jstr(e, u.c_str());
            e += L'}';
            said_push(v, e);
            mb_host_request_frame();
            return S_OK;
          }).Get(),
          &tok);
  }
  v->web->add_HistoryChanged(Callback<ICoreWebView2HistoryChangedEventHandler>([](ICoreWebView2 *, IUnknown *) -> HRESULT {
                               mb_host_request_frame();
                               return S_OK;
                             }).Get(),
                             &tok);
  v->web->add_DocumentTitleChanged(
      Callback<ICoreWebView2DocumentTitleChangedEventHandler>([vid](ICoreWebView2 *, IUnknown *) -> HRESULT {
        browser_clear_unresponsive(find(vid));
        mb_host_request_frame();
        return S_OK;
      }).Get(),
      &tok);
  v->web->add_ProcessFailed(
      Callback<ICoreWebView2ProcessFailedEventHandler>(
          [vid](ICoreWebView2 *, ICoreWebView2ProcessFailedEventArgs *a) -> HRESULT {
            COREWEBVIEW2_PROCESS_FAILED_KIND kind = COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED;
            a->get_ProcessFailedKind(&kind);
            int reason = -1, exit_code = 0;
            std::string desc;
            ComPtr<ICoreWebView2ProcessFailedEventArgs2> a2;
            if (SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&a2)))) {
              COREWEBVIEW2_PROCESS_FAILED_REASON r = COREWEBVIEW2_PROCESS_FAILED_REASON_UNEXPECTED;
              if (SUCCEEDED(a2->get_Reason(&r))) reason = (int)r;
              a2->get_ExitCode(&exit_code);
              LPWSTR d = NULL;
              if (SUCCEEDED(a2->get_ProcessDescription(&d)) && d) desc = utf8(d);
              CoTaskMemFree(d);
            }
            // (a browser's page's process gone: said, not a blank page)
            // (a browser's: its page's process gone or hung, said, a reload brings it back; the browser's own process
            // gone, the web view done for: said as a failure, the app closes it and opens another)
            View *bv = find(vid);
            // (a site's: its pending media prompts withdrawn, as a browser's)
            if (bv && bv->kind == 3 && !bv->closed) deny_pending_media(bv, true);
            if (bv && bv->kind == 5 && !bv->closed) {
              // Cancel pending media prompts on any process failure (including subframe render process exit).
              dismiss_dialogs(bv, true);
              deny_pending_media(bv, true);
              if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED ||
                  kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE) {
                bv->icon.clear();
                if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED) {
                  if (wants_isolated(bv)) {
                    bv->iso_has_doc = false;
                    bv->iso_wait_for_commit = false;
                    bv->iso_load_asked = false;
                    bv->iso_leaving_unique.clear();
                    bv->iso_leaving_context = 0;
                    bv->iso_leaving_origin.clear();
                    forget_isolated(bv);
                  }
                  browser_page_gone(bv, false);
                  set_browser_error(bv, L"the page's process ended", 3);
                } else {
                  set_browser_error(bv, L"the page stopped answering", 2);
                }
                bv->loading = false;
                mb_host_request_frame();
              } else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) {
                bv->browser_ended = true;
                if (wants_isolated(bv)) {
                  bv->iso_has_doc = false;
                  bv->iso_wait_for_commit = false;
                  bv->iso_load_asked = false;
                  bv->iso_leaving_unique.clear();
                  bv->iso_leaving_context = 0;
                  bv->iso_leaving_origin.clear();
                  forget_isolated(bv);
                }
                if (bv->opts.persistent) kept_proc_ended(kept_hex(bv->partition), bv->browser_pid);
                bv->icon.clear();
                browser_page_gone(bv, true);
                set_browser_error(bv, L"the browser's process ended: close the view and open it again", 4);
                bv->loaded = false;
                fail(bv, "the browser's process ended", E_FAIL);
              }
            }
            if (!desc.empty())
              vlog("view %d: WebView2 process failed (kind=%d, reason=%d, exit=%d, desc=%s)", vid, (int)kind, reason,
                   exit_code, desc.c_str());
            else
              vlog("view %d: WebView2 process failed (kind=%d, reason=%d, exit=%d)", vid, (int)kind, reason, exit_code);
            return S_OK;
          }).Get(),
      &tok);
  cc->add_CursorChanged(Callback<ICoreWebView2CursorChangedEventHandler>(
                            [vid](ICoreWebView2CompositionController *c, IUnknown *) -> HRESULT {
                              View *v = find(vid);
                              if (v) c->get_Cursor(&v->cursor);
                              return S_OK;
                            }).Get(),
                        &tok);
  if (v->placed && v->wid >= 0) {
    apply_place(v);
    if (v->wid != mb_app_wid()) {
      sync_hover_for_window(v->wid);
      mb_render_commit();
    }
  } else {
    apply_visibility(v);
    mb_render_commit();
  }
  vlog("view %d: web view made", vid);
  if (win_test_on_made) win_test_on_made(vid);
  browser_try_apply_pending_focus(v);
  // (its first page asked for once its document-start scripts are in: at once where it asked for none)
  gate_act(v, mb_bridge_gate_arm(&v->gate));
}

// A view's first page asked for (its gate open: browser_bridge.h), the address it has now (an app's `load` meanwhile
// kept as its start).
static void first_navigate(View *v) {
  if (!v || v->closed || v->failed || !v->web) return;
  if (v->popup_args) {
    popup_given(v);
    return;
  }
  std::wstring url = v->kind == 5   ? v->start
                    : v->kind == 3 ? std::wstring(kSite) + (v->start.empty() ? L"/" : v->start)
                                   : std::wstring(kPage) + L"/";
  if (v->kind == 5) {
    flush_pending_cookies(v);
    if (wants_isolated(v)) {
      v->iso_load_asked = true;
      iso_begin_nav(v, 0);
    }
  }
  vlog("view %d: first page asked for", v->vid);
  HRESULT hr = v->web->Navigate(url.c_str());
  if (FAILED(hr)) fail(v, "its page could not be asked for", hr);
}

// What is done as view `vid`'s web view is made (or is not): made, or let go of where the view closed or its partition
// was dropped meanwhile.
static ComPtr<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler> made_when(int vid) {
  return Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
      [vid](HRESULT r, ICoreWebView2CompositionController *cc) -> HRESULT {
        View *v = find(vid);
        if (v) v->creating = false;
        if (!v || v->closed || v->failed || v->comp) {
          // closed, failed, or already created meanwhile
          ComPtr<ICoreWebView2Controller> c;
          if (cc && SUCCEEDED(cc->QueryInterface(IID_PPV_ARGS(&c)))) c->Close();
          return S_OK;
        }
        if (FAILED(r) || !cc) {
          fail(v, "its web view could not be made", r);
        } else if (v->kind == 5 && browser_gen_of(v->partition) != v->gen) {
          // (its partition dropped while its web view was being made: made in a profile of what was dropped, so let
          // go of, never shown; the app opens another)
          ComPtr<ICoreWebView2Controller> c;
          if (SUCCEEDED(cc->QueryInterface(IID_PPV_ARGS(&c)))) c->Close();
          fail(v, "its partition was dropped before it opened", E_ABORT);
        } else {
          made(v, cc);
        }
        return S_OK;
      });
}

static void make_kept_web(View *v);

// ---- a browser's popups (`window_open`) ----
// The app is asked as the page asks; a popup let open is a view of its own, its web view made for it (WebView2 makes
// one by a callback), configured whole, and only then given to the page, which waits meanwhile, as its new window. The
// page's window must still be there as it is given: given to one closed, WebView2 crashes. So whatever closes a view
// first settles what its page still waits for (popups_drop), and nothing of an ask is touched after.

// What a popup's page waits for settled: this web view its window (`give`), or none.
static HRESULT popup_settle(View *v, bool give) {
  ComPtr<ICoreWebView2NewWindowRequestedEventArgs> args = std::move(v->popup_args);
  ComPtr<ICoreWebView2Deferral> deferral = std::move(v->popup_deferral);
  v->popup_args.Reset();
  v->popup_deferral.Reset();
  if (!args) return S_FALSE;
  HRESULT hr = give ? args->put_NewWindow(v->web.Get()) : S_OK;
  if (deferral) deferral->Complete();
  return hr;
}

// The popups view `vid`'s page still waits for: none of them to come (it closes).
static void popups_drop(int vid) {
  std::vector<int> waiting;
  for (auto &kv : views)
    if (kv.second->popup_of == vid && kv.second->popup_args) waiting.push_back(kv.first);
  for (int id : waiting)
    if (View *v = find(id)) fail(v, "the browser that opened it closed", E_ABORT);
}

// A popup's web view, its scripts in and its events watched, given to its page; WebView2 loads its address itself.
static void popup_given(View *v) {
  View *opener = find(v->popup_of);
  if (!opener || opener->closed || !opener->web || opener->browser_ended) {
    fail(v, "the browser that opened it is gone", E_ABORT);
    return;
  }
  int vid = v->vid;
  EventRegistrationToken tok;
  v->web->add_WindowCloseRequested(Callback<ICoreWebView2WindowCloseRequestedEventHandler>(
                                       [vid](ICoreWebView2 *, IUnknown *) -> HRESULT {
                                         View *v = find(vid);
                                         if (v && !v->closed) {
                                           said_push(v, L"{\"popup_close\":true}");
                                           mb_host_request_frame();
                                         }
                                         return S_OK;
                                       }).Get(),
                                   &tok);
  HRESULT hr = popup_settle(v, true);
  if (FAILED(hr)) {
    said_push(v, L"{\"popup_failed\":\"WebView2 refused its web view\"}");
    drop_web(v, "WebView2 refused its web view", hr);
    return;
  }
  vlog("view %d: popup given to view %d's page", vid, v->popup_of);
  if (wants_isolated(v)) {
    // NewWindow replaces the controller's contents. Ask the adopted target for its main
    // frame and bind its world before navigating to an address supplied by the app.
    v->iso_attaching = true;
    isolated_step(v, IsoPage);
    return;
  }
  // (an address the app gave it meanwhile)
  if (!v->start.empty()) v->web->Navigate(v->start.c_str());
}

// Popup `v`'s web view asked for: in its opener's environment and profile (WebView2 takes no other).
static void popup_make(View *v, View *opener) {
  ComPtr<ICoreWebView2_2> w2;
  ComPtr<ICoreWebView2_13> w13;
  ComPtr<ICoreWebView2Environment> its_env;
  ComPtr<ICoreWebView2Environment10> e10;
  ComPtr<ICoreWebView2Profile> profile;
  ComPtr<ICoreWebView2ControllerOptions> opts;
  LPWSTR name = NULL;
  BOOL in_private = FALSE;
  HRESULT hr = opener->browser_ended ? E_ABORT : opener->web.As(&w2);
  if (SUCCEEDED(hr)) hr = opener->web.As(&w13);
  if (SUCCEEDED(hr)) hr = w2->get_Environment(&its_env);
  if (SUCCEEDED(hr)) hr = its_env.As(&e10);
  if (SUCCEEDED(hr)) hr = w13->get_Profile(&profile);
  if (SUCCEEDED(hr)) hr = profile->get_ProfileName(&name);
  if (SUCCEEDED(hr)) hr = profile->get_IsInPrivateModeEnabled(&in_private);
  if (SUCCEEDED(hr)) hr = e10->CreateCoreWebView2ControllerOptions(&opts);
  if (SUCCEEDED(hr)) hr = opts->put_ProfileName(name);
  if (SUCCEEDED(hr)) hr = opts->put_IsInPrivateModeEnabled(in_private);
  CoTaskMemFree(name);
  if (FAILED(hr)) {
    fail(v, "its opener's profile could not be had", hr);
    return;
  }
  int vid = v->vid;
  HWND parent = browser_create_parent_hwnd(v);
  if (!parent) {
    fail(v, "its web view has no parent window", E_FAIL);
    return;
  }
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

// The app asked of a window view `v`'s page asks for at `uri`: whether that is answered (true), or left to what a
// browser with no `window_open` does (the app's answer, or an address its rules keep out).
static bool popup_asked(View *v, ICoreWebView2NewWindowRequestedEventArgs *a, const wchar_t *uri, bool user) {
  std::wstring u = uri;
  bool blob = _wcsnicmp(uri, L"blob:http://", 12) == 0 || _wcsnicmp(uri, L"blob:https://", 13) == 0;
  if (!blob && (browser_rule(u) != 'g' || in_zones(v, u))) return false;
  std::wstring q = L"{\"url\":";
  jstr(q, uri);
  q += user ? L",\"gesture\":true" : L",\"gesture\":false";
  q += L",\"input_age_ms\":" + std::to_wstring((long long)input_age(v));
  q += L",\"input_seq\":" + std::to_wstring(v->input_seq);
  ComPtr<ICoreWebView2NewWindowRequestedEventArgs2> a2;
  LPWSTR name = NULL;
  if (SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&a2))) && SUCCEEDED(a2->get_Name(&name))) {
    q += L",\"name\":";
    jstr(q, name ? name : L"");
  }
  CoTaskMemFree(name);
  ComPtr<ICoreWebView2WindowFeatures> f;
  BOOL has = FALSE;
  UINT32 n = 0;
  if (SUCCEEDED(a->get_WindowFeatures(&f)) && f) {
    if (SUCCEEDED(f->get_HasSize(&has)) && has) {
      if (SUCCEEDED(f->get_Width(&n)) && n) q += L",\"w\":" + std::to_wstring(n);
      if (SUCCEEDED(f->get_Height(&n)) && n) q += L",\"h\":" + std::to_wstring(n);
    }
    if (SUCCEEDED(f->get_HasPosition(&has)) && has) {
      // (left of or above the first screen: a negative number, given as an unsigned one)
      if (SUCCEEDED(f->get_Left(&n))) q += L",\"x\":" + std::to_wstring((INT32)n);
      if (SUCCEEDED(f->get_Top(&n))) q += L",\"y\":" + std::to_wstring((INT32)n);
    }
  }
  q += L"}";
  int opener = v->vid, child = ++next_vid;
  int32_t answer = mb_host_browser_popup(opener, child, utf8(q.c_str()).c_str());
  v = find(opener);
  if (!v || v->closed) return true;  // (closed by the app as it was asked)
  std::string preload = v->popup_preload_own ? v->popup_preload : v->preload;
  std::string isolated;
  isolated.swap(v->popup_isolated);
  v->popup_preload_own = false;
  v->popup_preload.clear();
  if (answer == 2) return false;
  if (answer != 1) {
    vlog("view %d: browser new window not opened%s", opener, answer < 0 ? ": the app could not be asked" : "");
    return true;
  }
  View *c = new (std::nothrow) View;
  if (!c) return true;
  c->vid = child;
  c->kind = 5;
  c->wid = v->wid;
  c->z = ++next_z;
  c->popup_of = opener;
  c->is_popup = true;
  if (blob) c->popup_blob = u;
  // (what the app gave its opener its own too, but for the opener's own state: hover, mute)
  c->partition = v->partition;
  c->zones = v->zones;
  c->opts = v->opts;
  c->opts.hover = 0;
  c->opts.muted = 0;
  c->preload = preload;
  c->opts.preload = !preload.empty();
  c->opts.isolated_bridge = c->opts.isolated_preload = 0;
  if (!isolated.empty()) {
    mb_browser_opts own = {};
    char *part = NULL, **zs = NULL, *iso = NULL;
    size_t nz = 0;
    if (isolated.find('\0') != std::string::npos ||
        !mb_browser_settings_ex(isolated.c_str(), &part, &zs, &nz, &own, NULL, NULL, &iso)) {
      views[child] = c;
      c->popup_args = a;
      fail(c, "invalid isolated popup scripts", E_INVALIDARG);
      return true;
    }
    mb_browser_settings_free(part, zs, nz);
    c->opts.isolated_bridge = own.isolated_bridge;
    c->opts.isolated_preload = own.isolated_preload;
    if (iso) c->iso_preload = iso;
    free(iso);
  }
  c->gen = v->gen;
  c->profile = v->profile;
  views[child] = c;
  // (heard as a frame begins, before whatever else is said of it)
  said_push(c, L"{\"popup_made\":true}");
  mb_host_request_frame();
  c->popup_args = a;
  HRESULT hr = a->GetDeferral(&c->popup_deferral);
  vlog("view %d: browser popup of view %d", child, opener);
  if (FAILED(hr)) {
    fail(c, "its page could not be made to wait for it", hr);
    return true;
  }
  ensure_web_visuals(c);
  popup_make(c, v);
  return true;
}

// A web view's background (0xRRGGBBAA): WebView2's default background, which takes no alpha but none or all (one with
// any drawn opaque, one with none clear).
static void set_web_background(View *v, unsigned long rgba) {
  ComPtr<ICoreWebView2Controller2> c2;
  if (!v->ctl || FAILED(v->ctl.As(&c2))) return;
  COREWEBVIEW2_COLOR c = {(BYTE)((rgba & 255) ? 255 : 0), (BYTE)(rgba >> 24 & 255), (BYTE)(rgba >> 16 & 255),
                          (BYTE)(rgba >> 8 & 255)};
  c2->put_DefaultBackgroundColor(c);
}

static void make_unbridged_web(View *v);

// Whether `v` uses the run's default WebView2 environment (`env`). Persistent browsers use per-partition
// environments (`kept_envs`) and unbridged sites use the offline environment (`unbridged_env`).
static bool view_uses_default_env(const View *v) {
  return is_web(v) && !(v->kind == 5 && v->opts.persistent) && !(v->kind == 3 && v->unbridged);
}

static void make_web(View *v) {
  // (one ask for its web view at most: one under way, or made, is not asked again; a view that failed never again)
  if (!v || v->closed || v->creating || v->comp || v->failed) return;
  // (an unbridged site: in the offline environment, never the run's)
  if (v->kind == 3 && v->unbridged) {
    make_unbridged_web(v);
    return;
  }
  // (a browser of a partition kept on the device: in that partition's own environment, its folder there)
  if (v->kind == 5 && v->opts.persistent) {
    make_kept_web(v);
    return;
  }
  ComPtr<ICoreWebView2Environment3> e3;
  if (FAILED(env.As(&e3))) {
    fail(v, "this WebView2 runtime hosts no visuals", E_NOINTERFACE);
    return;
  }
  int vid = v->vid;
  ComPtr<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler> done = made_when(vid);
  HRESULT hr;
  // InPrivate where the runtime has it: nothing of it kept (as Apple's non-persistent data store); but a page (kind 2:
  // a visualization), in the environment's own profile, its folder's cache kept across runs (as Apple's page_store):
  // what it loads from the CDNs loaded once
  ComPtr<ICoreWebView2Environment10> e10;
  ComPtr<ICoreWebView2ControllerOptions> opts;
  if (v->kind == 5) {
    // a browser's: InPrivate, in a profile of its own (this app's, none of the sites'), or none at all: never the
    // environment's own persistent profile
    std::wstring profile = v->profile;
    if (browser_gen_of(v->partition) != v->gen) {
      fail(v, "its partition was dropped before it opened", E_ABORT);
      return;
    }
    if (app_tag().empty()) {
      fail(v, "this program's path could not be had: no browser profile of its own, no browser", E_FAIL);
      return;
    }
    if (FAILED(hr = env.As(&e10)) || FAILED(hr = e10->CreateCoreWebView2ControllerOptions(&opts)) ||
        FAILED(hr = opts->put_IsInPrivateModeEnabled(TRUE)) || FAILED(hr = opts->put_ProfileName(profile.c_str()))) {
      fail(v, "this WebView2 runtime cannot keep a browser's data apart: no browser", hr);
      return;
    }
    HWND parent = browser_create_parent_hwnd(v);
    if (!parent) {
      fail(v, "its web view has no parent window", E_FAIL);
      return;
    }
    v->creating = true;
    if (win_test_on_ctrl_req) win_test_on_ctrl_req(vid);
    hr = e10->CreateCoreWebView2CompositionControllerWithOptions(parent, opts.Get(), done.Get());
    if (FAILED(hr)) {
      View *cur = find(vid);
      if (cur && cur->creating && !cur->comp && !cur->closed && !cur->failed)
        cur->creating = false, fail(cur, "its web view could not be asked for", hr);
    }
    return;
  }
  HWND parent = browser_create_parent_hwnd(v);
  if (!parent) {
    fail(v, "its web view has no parent window", E_FAIL);
    return;
  }
  v->creating = true;
  if (win_test_on_ctrl_req) win_test_on_ctrl_req(vid);
  if (v->kind != 2 && SUCCEEDED(env.As(&e10)) && SUCCEEDED(e10->CreateCoreWebView2ControllerOptions(&opts))) {
    opts->put_IsInPrivateModeEnabled(TRUE);
    hr = e10->CreateCoreWebView2CompositionControllerWithOptions(parent, opts.Get(), done.Get());
  } else {
    hr = e3->CreateCoreWebView2CompositionController(parent, done.Get());
  }
  if (FAILED(hr)) {
    View *cur = find(vid);
    if (cur && cur->creating && !cur->comp && !cur->closed && !cur->failed)
      cur->creating = false, fail(cur, "its web view could not be asked for", hr);
  }
}

// INVAR_WEBVIEW2_DIR: a fixed-version runtime's folder to use instead of the installed one (NULL: the installed one)
static const wchar_t *runtime_dir(void) {
  const wchar_t *d = invar_wgetenv(L"INVAR_WEBVIEW2_DIR");
  return d && *d ? d : NULL;
}

static bool default_env_dir(std::wstring &out);

// The unbridged sites waiting on their environment, failed (`why`) or made.
static void unbridged_env_came(const char *why, HRESULT hr) {
  std::vector<int> waiting;
  for (auto &kv : views) {
    View *o = kv.second;
    if (o->kind == 3 && o->unbridged && !o->closed && !o->failed && !o->comp && !o->creating && !o->make_after_frame)
      waiting.push_back(kv.first);
  }
  for (int vid : waiting) {
    View *o = find(vid);
    if (!o || o->kind != 3 || !o->unbridged || o->closed || o->failed || o->comp || o->creating || o->make_after_frame)
      continue;
    if (why) fail(o, why, hr);
    else make_web(o);
  }
}

// The unbridged sites' offline environment asked for, once, in a folder beside the run's (<its folder>-unbridged:
// WebView2 takes one set of browser arguments a folder, and none of it inside another's).
static void ensure_unbridged_env(void) {
  if (unbridged_env_state != 0) return;
  unbridged_env_state = 1;
  std::wstring dir;
  int made_dir = ERROR_PATH_NOT_FOUND;
  if (default_env_dir(dir)) {
    dir += L"-unbridged";
    made_dir = SHCreateDirectoryExW(NULL, dir.c_str(), NULL);
  }
  if (made_dir != ERROR_SUCCESS && made_dir != ERROR_ALREADY_EXISTS && made_dir != ERROR_FILE_EXISTS) {
    vlog("view: no folder for the offline WebView2 environment (%d)", made_dir);
    unbridged_env_state = -1;
    unbridged_env_came("no folder for an offline web view", HRESULT_FROM_WIN32(ERROR_BAD_PATHNAME));
    return;
  }
  // (the runtime's own version asked at least: the one there, else an early Evergreen one)
  std::wstring target_ver = L"109.0.1518.46";
  LPWSTR ver = NULL;
  if (SUCCEEDED(GetAvailableCoreWebView2BrowserVersionString(runtime_dir(), &ver)) && ver && *ver) {
    target_ver = ver;
    // (a channel's name after it, "120.0.2210.7 canary": the version alone)
    size_t sp = target_ver.find(L' ');
    if (sp != std::wstring::npos) target_ver.resize(sp);
  }
  CoTaskMemFree(ver);
  ComPtr<OfflineEnvOptions> opts = Microsoft::WRL::Make<OfflineEnvOptions>(target_ver);
  HRESULT hr = opts ? win_create_env(
                          dir.c_str(), opts.Get(),
                          Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
                              [](HRESULT r, ICoreWebView2Environment *e) -> HRESULT {
                                if (FAILED(r) || !e) {
                                  unbridged_env_state = -1;
                                  vlog("view: no offline WebView2 environment (0x%08lx)", (unsigned long)r);
                                  unbridged_env_came("no offline WebView2 environment", r);
                                  return S_OK;
                                }
                                unbridged_env = e;
                                unbridged_env_state = 2;
                                unbridged_env_came(NULL, S_OK);
                                return S_OK;
                              }).Get())
                    : E_OUTOFMEMORY;
  if (FAILED(hr) && unbridged_env_state == 1) {
    vlog("view: the offline WebView2 environment could not be asked for (0x%08lx)", (unsigned long)hr);
    unbridged_env_state = -1;
    unbridged_env_came("no offline WebView2 environment", hr);
  }
}

// An unbridged site's web view: in the offline environment (unbridged_env, its requests' answers made by it),
// InPrivate where the runtime has it; none where that environment cannot be had (fail-closed: never the run's).
static void make_unbridged_web(View *v) {
  int vid = v->vid;
  ensure_unbridged_env();
  // CreateCoreWebView2EnvironmentWithOptions may invoke its completion handler synchronously.
  v = find(vid);
  if (!v || v->closed || v->failed || v->creating || v->comp) return;
  if (unbridged_env_state == 1) return;  // (made as it comes: unbridged_env_came)
  if (unbridged_env_state < 0 || !unbridged_env) {
    fail(v, "no offline WebView2 environment", E_FAIL);
    return;
  }
  ComPtr<ICoreWebView2Environment3> e3;
  if (FAILED(unbridged_env.As(&e3))) {
    fail(v, "this WebView2 runtime hosts no visuals", E_NOINTERFACE);
    return;
  }
  HWND parent = browser_create_parent_hwnd(v);
  if (!parent) {
    fail(v, "its web view has no parent window", E_FAIL);
    return;
  }
  v->env = unbridged_env;
  v->creating = true;
  ComPtr<ICoreWebView2Environment10> e10;
  ComPtr<ICoreWebView2ControllerOptions> opts;
  HRESULT hr;
  if (SUCCEEDED(unbridged_env.As(&e10)) && SUCCEEDED(e10->CreateCoreWebView2ControllerOptions(&opts))) {
    opts->put_IsInPrivateModeEnabled(TRUE);
    if (win_test_on_ctrl_req) win_test_on_ctrl_req(vid);
    hr = e10->CreateCoreWebView2CompositionControllerWithOptions(parent, opts.Get(),
                                                                 made_when(vid).Get());
  } else {
    if (win_test_on_ctrl_req) win_test_on_ctrl_req(vid);
    hr = e3->CreateCoreWebView2CompositionController(parent, made_when(vid).Get());
  }
  if (FAILED(hr)) {
    View *cur = find(vid);
    if (cur && cur->creating && !cur->comp && !cur->closed && !cur->failed)
      cur->creating = false, fail(cur, "its web view could not be asked for", hr);
  }
}

#include "win_web_kept.h"

static void fail_env(HRESULT hr) {
  env_state = -1;
  vlog("view: no WebView2 environment (0x%08lx)", (unsigned long)hr);
  std::vector<int> waiting;
  for (auto &kv : views)
    if (view_uses_default_env(kv.second)) waiting.push_back(kv.first);
  for (int vid : waiting) {
    View *v = find(vid);
    if (v && view_uses_default_env(v)) fail(v, "no WebView2 environment", hr);
  }
  win_cookie_on_ephemeral_env("no WebView2 environment");
}

// The run's WebView2 folder: this app's own, data_root.h mb_webview2_dir: <INVAR_DATA_DIR>\webview2, else in the
// temporary folder, kept apart from another app's run by the same user by this program's tag, and emptied as the
// system empties that folder; false where none may be had (mb_webview2_dir_allowed).
static bool default_env_dir(std::wstring &out) {
  const wchar_t *said = mb_win_data_said();
  const int only = mb_win_data_dir_only();
  wchar_t temp[MAX_PATH + 1] = L"";
  if (!said || !*said) {
    DWORD n = GetTempPathW(MAX_PATH, temp);
    temp[n < MAX_PATH || (!only && n == MAX_PATH) ? n : 0] = 0;
  }
  wchar_t dir[MAX_PATH * 2];
  if (!mb_webview2_dir(said, temp, app_tag().c_str(), dir, MAX_PATH * 2)) dir[0] = 0;
  if (!mb_webview2_dir_allowed(only, said, temp, dir)) return false;
  out = dir;
  return true;
}

static void make_env(void) {
  env_state = 1;
  std::wstring dir;
  if (!default_env_dir(dir)) {
    fail_env(HRESULT_FROM_WIN32(ERROR_BAD_PATHNAME));
    return;
  }
  ComPtr<ICoreWebView2EnvironmentOptions> env_opts = win_test_env_options ? win_test_env_options() : nullptr;
  HRESULT hr = win_create_env(
      dir.c_str(), env_opts.Get(),
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [](HRESULT r, ICoreWebView2Environment *e) -> HRESULT {
            if (FAILED(r) || !e) {
              fail_env(r);
              return S_OK;
            }
            env = e;
            env_state = 2;
            std::vector<int> waiting;
            for (auto &kv : views)
              if (view_uses_default_env(kv.second) && !kv.second->comp && !kv.second->failed &&
                  !kv.second->make_after_frame)
                waiting.push_back(kv.first);
            for (int vid : waiting) {
              View *v = find(vid);
              if (v && view_uses_default_env(v) && !v->comp && !v->failed && !v->make_after_frame) make_web(v);
            }
            win_cookie_on_ephemeral_env(NULL);
            return S_OK;
          }).Get());
  if (FAILED(hr) && env_state == 1) fail_env(hr);
}

// Whether WebView2's runtime is installed (a version of it said), looked for once from whichever thread asks first
// (the views' on the UI thread, @hostapi.web_view_available's from any): the others wait for that answer.
static INIT_ONCE runtime_once = INIT_ONCE_STATIC_INIT;
static int runtime_found;  // 1 installed, -1 not: written once, in runtime_find
static int runtime_major;
static BOOL CALLBACK runtime_find(PINIT_ONCE once, PVOID arg, PVOID *ctx_out) {
  (void)once;
  (void)arg;
  (void)ctx_out;
  LPWSTR ver = NULL;
  HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(runtime_dir(), &ver);
  runtime_found = SUCCEEDED(hr) && ver && *ver ? 1 : -1;
  if (runtime_found > 0) runtime_major = _wtoi(ver);
  if (runtime_found > 0) vlog("view: WebView2 runtime %s", utf8(ver).c_str());
  else vlog("view: no WebView2 runtime (0x%08lx): web views cannot be shown", (unsigned long)hr);
  CoTaskMemFree(ver);
  return TRUE;
}
static bool runtime_here(void) {
  if (runtime) return runtime > 0;
  InitOnceExecuteOnce(&runtime_once, runtime_find, NULL, NULL);
  return runtime_found > 0;
}
// Whether a page can be shown (@hostapi.web_view_available): WebView2's runtime installed, looked for once (runtime_here).
extern "C" int32_t mb_host_web_view_available(void) { return runtime_here() ? 1 : 0; }

// What its page shows now, as a PNG (CapturePreview): `still` once it is here, told as a grab (op 23 cancels; stale results dropped).
static void grab_page(View *v) {
  unsigned int gen = ++v->grab_gen;
  v->still_state = 1;
  v->still.clear();
  int vid = v->vid;
  ComPtr<IStream> st;
  if (!v->web || v->w <= 0 || v->h <= 0 || FAILED(CreateStreamOnHGlobal(NULL, TRUE, &st))) {
    v->still_state = -1;
    grabs.push_back({vid, -1});
    apply_visibility(v);
    mb_host_request_frame();
    return;
  }
  apply_visibility(v);
  auto cb_ran = std::make_shared<bool>(false);
  HRESULT hr = v->web->CapturePreview(
      COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT_PNG, st.Get(),
      Callback<ICoreWebView2CapturePreviewCompletedHandler>([vid, gen, st, cb_ran](HRESULT r) -> HRESULT {
        *cb_ran = true;
        View *v = find(vid);
        if (!v || v->closed || v->grab_gen != gen) return S_OK;
        STATSTG info = {};
        if (SUCCEEDED(r) && SUCCEEDED(st->Stat(&info, STATFLAG_NONAME)) && info.cbSize.QuadPart > 0) {
          v->still.resize((size_t)info.cbSize.QuadPart);
          LARGE_INTEGER zero = {};
          st->Seek(zero, STREAM_SEEK_SET, NULL);
          ULONG got = 0;
          st->Read(v->still.data(), (ULONG)v->still.size(), &got);
          v->still.resize(got);
        }
        v->still_state = v->still.empty() ? -1 : 2;
        vlog("view %d: page %s", vid, v->still_state == 2 ? "grabbed" : "not grabbed");
        grabs.push_back({vid, v->still_state == 2 ? 1 : -1});
        apply_visibility(v);
        mb_host_request_frame();
        return S_OK;
      }).Get());
  if (FAILED(hr) && !*cb_ran) {
    View *cur = find(vid);
    if (cur && !cur->closed && cur->grab_gen == gen && cur->still_state == 1) {
      cur->still_state = -1;
      grabs.push_back({vid, -1});
      apply_visibility(cur);
      mb_host_request_frame();
    }
  }
}

// Require named bindings and execution contexts addressed by a process-independent unique id.
// An older runtime can ignore an unknown CDP option, so do not try a less specific call.
static bool isolated_supported(void) {
  return runtime_here() && runtime_major >= 120;
}

extern "C" int32_t mb_host_browser_caps(void) {
  return 63 | (isolated_supported() ? 64 : 0);  // 1 focus, 2 fullscreen, 4 playback, 8 mute, 16 audio, 32 popups
}

#include "win_web_cookies.h"
#include "win_web_site.h"
