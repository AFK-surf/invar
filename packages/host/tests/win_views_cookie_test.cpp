// Windows WebView2 browser cookie async query, verified persistence, and fail-closed tests.
// Directly includes ../native/win_views.cpp and exercises BOTH:
//   Part 1: Deterministic COM-double tests (legacy sync buffer preservation, post-write GetCookies
//           readback verification downgrade, fail-closed get_cookies enumeration, FIFO queue).
//   Part 2: Live Edge WebView2 Runtime E2E tests (0-tab persistent write/get/hostOnly vs .domain,
//           overlapping skip_existing serialization, 0-side-effect get on nonexistent partition,
//           0-tab ephemeral InPrivate anchor write/get/drop).
//   Part 3: Deterministic DirectComposition doubles (a native view's solid backing under its content from its open:
//           made, drawn on a real WARP device at a surface's atlas offset, placed, recoloured, rebuilt, let go of).
//   Part 4: A site's media capture requests on the same doubles (its settings read whole or refused, its pending
//           asks answered once by view_tell 10, withdrawn and denied as it closes; a site's and a browser's told as
//           the main frame's or an iframe's, fail-closed where an iframe could not be watched).
#include "../native/win_views.cpp"
#include "../native/win_altgr.h"
#include "media_tap_page.h"

// (after win_views.cpp: its <windows.h> is WIN32_LEAN_AND_MEAN, no winsock.h in it to clash with)
#include <winsock2.h>
#include <ws2tcpip.h>
#pragma comment(lib, "ws2_32.lib")

#include <algorithm>
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <cassert>

// ---- Minimal host stubs matching win.h / moonbit.h ----
struct PendingAppCall {
  void (*fn)(void *);
  void *arg;
  DWORD from;  // the thread that posted it
};
static std::mutex calls_mutex;
static std::deque<PendingAppCall> g_calls;
static std::vector<std::string> g_posted_system;
// (Part 3's composition doubles: NULL, as the host without a device, outside it)
static void *g_stub_dcomp, *g_stub_ctx, *g_stub_under;
static ID3D11Device *g_stub_device;
static IDCompositionVisual *g_side_under;
static int g_stub_wid, g_side_retrying;
static int g_commits, g_frame_commits;

extern "C" {
mb_callbacks mb_cb = {NULL, NULL, NULL, NULL, NULL};
void mb_host_request_frame(void) {}
void mb_app_sync_canvas_hover(int) {}
// (what the app was asked of a page's keys, `wid:code/mods` each, and whether it takes them)
static std::string g_keys_asked;
static std::string g_keys_up;
static std::vector<std::pair<std::pair<int32_t, uint16_t>, int32_t>> g_keys_held;
static int g_keys_take;  // (1: the app takes a key asked about, 2: only as one left over, "+" in what was asked)
static void (*g_key_up_hook)(int32_t wid, uint16_t vk, void *ctx);
static void *g_key_up_hook_ctx;
int32_t mb_host_window_key(int32_t wid, int32_t code, int32_t mods) {
  bool left = (mods & MB_KEY_LEFT_OVER) != 0;
  g_keys_asked += std::to_string(wid) + ":" + std::to_string(code) + "/" + std::to_string(mods & ~MB_KEY_LEFT_OVER) +
                  (left ? "+ " : " ");
  return g_keys_take == (left ? 2 : 1);
}
void mb_host_window_key_record(int32_t wid, uint16_t vk, int32_t code) {
  if (!vk || !code) return;
  for (auto &e : g_keys_held) {
    if (e.first.first == wid && e.first.second == vk) {
      e.second = code;
      return;
    }
  }
  g_keys_held.push_back({{wid, vk}, code});
}
int32_t mb_host_window_key_up(int32_t wid, uint16_t vk, int32_t mods) {
  if (!vk) {
    for (size_t i = 0; i < g_keys_held.size();) {
      if (g_keys_held[i].first.first == wid) {
        int32_t code = g_keys_held[i].second;
        g_keys_held.erase(g_keys_held.begin() + (ptrdiff_t)i);
        g_keys_up += std::to_string(wid) + ":" + std::to_string(code) + "/" + std::to_string(mods) + " ";
      } else {
        i++;
      }
    }
    if (g_key_up_hook) g_key_up_hook(wid, vk, g_key_up_hook_ctx);
    return 0;
  }
  for (size_t i = 0; i < g_keys_held.size(); i++) {
    if (g_keys_held[i].first.first == wid && g_keys_held[i].first.second == vk) {
      int32_t code = g_keys_held[i].second;
      g_keys_held.erase(g_keys_held.begin() + (ptrdiff_t)i);
      g_keys_up += std::to_string(wid) + ":" + std::to_string(code) + "/" + std::to_string(mods) + " ";
      return 1;
    }
  }
  return 0;
}
int32_t mb_host_mods_held(void) { return 0; }
// (the app's answer to a window a browser's page asks for: none, but as a test has it)
static mb_browser_popup_fn g_popup_app;
int32_t mb_host_browser_popup(int32_t opener, int32_t child, const char *json) {
  return g_popup_app ? g_popup_app(opener, child, json) : 0;
}
// (win_app.c's)
int mb_win_key_types(uint32_t vk, int32_t *mods) {
  *mods = (GetKeyState(VK_SHIFT) < 0 ? 1 : 0) | (GetKeyState(VK_CONTROL) < 0 ? 2 : 0) | (GetKeyState(VK_MENU) < 0 ? 4 : 0);
  return mb_win_altgr_char(vk, *mods) != 0;
}
void mb_win_log_utf8(const char *, size_t) {}
// (the part of the tests this run is of, main: each keeps its data in folders of its own, as two apps would)
static wchar_t g_stub_part = 0;
const wchar_t *mb_win_app_id(void) {
  static wchar_t id[] = L"invar.win.cookie.test.0";
  if (g_stub_part) id[ARRAYSIZE(id) - 2] = g_stub_part;
  return id;
}
// (the app's data folder as the host finds it without INVAR_DATA_DIR: win_life.h data_root; in INVAR_TEST_LOCAL_DIR, where
// it is said, for %LOCALAPPDATA%: scripts/ci-win-run.ps1)
static const wchar_t *g_stub_data_said = L"";
static int g_stub_data_dir_only = 0;
const wchar_t *mb_win_data_said(void) { return g_stub_data_said; }
int mb_win_data_dir_only(void) { return g_stub_data_dir_only; }
const wchar_t *mb_win_data_root(void) {
  static wchar_t root[MAX_PATH * 2];
  if (!root[0]) {
    PWSTR local = NULL;
    wchar_t said[MAX_PATH];
    DWORD n = GetEnvironmentVariableW(L"INVAR_TEST_LOCAL_DIR", said, MAX_PATH);
    if (n > 0 && n < MAX_PATH)
      mb_data_root_default(said, mb_win_app_id(), L"", root, MAX_PATH * 2);
    else if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, NULL, &local)) && local)
      mb_data_root_default(local, mb_win_app_id(), L"", root, MAX_PATH * 2);
    CoTaskMemFree(local);
  }
  return root;
}
const wchar_t *mb_win_program_tag(void) {
  static wchar_t tag[9];
  if (!tag[0]) {
    wchar_t path[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(NULL, path, MAX_PATH * 2);
    if (n > 0 && n < MAX_PATH * 2 - 1) {
      if (g_stub_part) path[n++] = g_stub_part;
      mb_program_tag(path, n, tag);
    }
  }
  return tag;
}
int mb_app_call(void (*fn)(void *), void *arg) {
  std::lock_guard<std::mutex> lock(calls_mutex);
  g_calls.push_back(PendingAppCall{fn, arg, GetCurrentThreadId()});
  return 1;
}
static HWND g_stub_hwnds[2] = {NULL, NULL};
void *mb_app_hwnd(void) { return g_stub_hwnds[0]; }
void *mb_app_hwnd_now(void) { return (g_stub_wid >= 0 && g_stub_wid < 2) ? g_stub_hwnds[g_stub_wid] : NULL; }
void *mb_app_hwnd_of(int wid) { return (wid >= 0 && wid < 2) ? g_stub_hwnds[wid] : NULL; }
double mb_app_scale(void) { return g_stub_wid == 1 ? 1.5 : 1.0; }
double mb_app_scale_for(int wid) { return wid == 1 ? 1.5 : 1.0; }
int mb_app_top_inset_px(int) { return 0; }
int mb_app_wid(void) { return g_stub_wid; }
// (whether window `wid` may take keyboard focus: win_app.c's, a non-activating embedded surface's 0)
static int g_stub_may_focus[2] = {1, 1};
int mb_app_may_focus(int wid) { return wid >= 0 && wid < 2 && g_stub_may_focus[wid]; }
int mb_app_may_focus_on_press(int wid) { return mb_app_may_focus(wid); }
// (the run's first frame begun: a view opened here is made at once, as one opened after it)
static int g_stub_first_frame_begun = 1;
int mb_app_first_frame_begun(void) { return g_stub_first_frame_begun; }
void *mb_render_device(void) { return g_stub_device; }
void *mb_render_context(void) { return g_stub_ctx; }
void *mb_render_dcomp(void) { return g_stub_dcomp; }
void *mb_render_views_visual_of(int wid) { return wid == 1 ? g_side_under : wid == 0 ? g_stub_under : NULL; }
int mb_render_views_retrying(int wid) { return wid == 1 && g_side_retrying; }
void mb_render_commit(void) { g_commits++; }
void mb_render_commit_with_frame(void) { g_frame_commits++; }
void mb_render_commit_soon(void) {}
static int g_prepared_looks;
void mb_app_prepared_look(void) { g_prepared_looks++; }
static void *g_stream_content;
static double g_stream_w, g_stream_h, g_stream_scale;
int mb_stream_layers_here(void) { return g_stub_dcomp != NULL; }
void mb_stream_attach(int, void *content) { g_stream_content = content; }
void mb_stream_placed(int, double w, double h, double scale) {
  g_stream_w = w, g_stream_h = h, g_stream_scale = scale;
}
void mb_post(const char *channel, const char *json, size_t len, const uint8_t *, size_t) {
  if (channel && !strcmp(channel, "system") && json) {
    g_posted_system.emplace_back(json, len);
  }
}
moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + ((size_t)len + 1) * sizeof(uint16_t));
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  return (moonbit_string_t)(raw + 2);
}
moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + (size_t)len + 1);
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  uint8_t *p = (uint8_t *)(raw + 2);
  if (len > 0) memset(p, fill, (size_t)len);
  return p;
}
}

struct U16Arg {
  std::vector<uint32_t> buf;
  explicit U16Arg(const std::string &ascii) {
    size_t n = ascii.size();
    buf.assign(2 + (n + 2) / 2, 0);
    buf[0] = (uint32_t)n;
    buf[1] = 1;
    uint16_t *u = (uint16_t *)(buf.data() + 2);
    for (size_t i = 0; i < n; i++) u[i] = (uint16_t)(unsigned char)ascii[i];
  }
  moonbit_string_t ptr() { return (moonbit_string_t)(buf.data() + 2); }
};

static int g_failed = 0;
#define CHECK(cond)                                                                      \
  do {                                                                                   \
    if (!(cond)) {                                                                       \
      fprintf(stderr, "win_views_cookie_test:%d: FAILED: %s\n", __LINE__, #cond);        \
      g_failed = 1;                                                                      \
    }                                                                                    \
  } while (0)

static bool run_app_call() {
  PendingAppCall c;
  {
    std::lock_guard<std::mutex> lock(calls_mutex);
    if (g_calls.empty()) return false;
    c = g_calls.front();
    g_calls.pop_front();
  }
  if (c.fn) c.fn(c.arg);
  return true;
}

static void drain_calls_and_messages(void) {
  for (int i = 0; i < 64; i++) {
    bool did = false;
    while (run_app_call()) did = true;
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
      did = true;
    }
    if (!did) break;
  }
}

static void wait_for_ui_event(DWORD max_ms) {
  MsgWaitForMultipleObjects(0, NULL, FALSE, max_ms, QS_ALLINPUT);
}

// (`failed`: false as soon as it says so, what is waited for never coming)
static bool wait_for_msg(const std::string &needle, DWORD timeout_ms, std::string &out, const HRESULT *failed = NULL) {
  out.clear();
  ULONGLONG deadline = GetTickCount64() + timeout_ms;
  while (GetTickCount64() < deadline && !(failed && FAILED(*failed))) {
    drain_calls_and_messages();
    for (const auto &s : g_posted_system) {
      if (s.find(needle) != std::string::npos) {
        out = s;
        return true;
      }
    }
    wait_for_ui_event(10);
  }
  drain_calls_and_messages();
  for (const auto &s : g_posted_system) {
    if (s.find(needle) != std::string::npos) {
      out = s;
      return true;
    }
  }
  return false;
}

// ---- Part 1: Deterministic COM doubles for ICoreWebView2Cookie* ----
static LPWSTR dup_cotask_wstr(const std::wstring &s) {
  size_t bytes = (s.size() + 1) * sizeof(wchar_t);
  LPWSTR p = (LPWSTR)CoTaskMemAlloc(bytes);
  if (p) memcpy(p, s.c_str(), bytes);
  return p;
}

class FakeCookie : public ICoreWebView2Cookie {
 public:
  std::atomic<ULONG> refs{1};
  std::wstring name, value, domain, path;
  double expires = 0.0;
  BOOL http_only = FALSE;
  BOOL secure = FALSE;
  BOOL is_session = TRUE;
  COREWEBVIEW2_COOKIE_SAME_SITE_KIND same_site = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_LAX;
  bool fail_get_secure = false;
  bool fail_get_value = false;
  int get_value_calls = 0;

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == __uuidof(ICoreWebView2Cookie)) {
      *ppv = static_cast<ICoreWebView2Cookie *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG r = --refs;
    if (r == 0) delete this;
    return r;
  }
  HRESULT STDMETHODCALLTYPE get_Name(LPWSTR *v) override {
    *v = dup_cotask_wstr(name);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Value(LPWSTR *v) override {
    get_value_calls++;
    if (fail_get_value) return E_FAIL;
    *v = dup_cotask_wstr(value);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_Value(LPCWSTR v) override {
    value = v ? v : L"";
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Domain(LPWSTR *v) override {
    *v = dup_cotask_wstr(domain);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Path(LPWSTR *v) override {
    *v = dup_cotask_wstr(path);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Expires(double *v) override {
    *v = expires;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_Expires(double v) override {
    expires = v;
    is_session = (v <= 0.0) ? TRUE : FALSE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_IsHttpOnly(BOOL *v) override {
    *v = http_only;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_IsHttpOnly(BOOL v) override {
    http_only = v;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_SameSite(COREWEBVIEW2_COOKIE_SAME_SITE_KIND *v) override {
    *v = same_site;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_SameSite(COREWEBVIEW2_COOKIE_SAME_SITE_KIND v) override {
    same_site = v;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_IsSecure(BOOL *v) override {
    if (fail_get_secure) return E_FAIL;
    *v = secure;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_IsSecure(BOOL v) override {
    secure = v;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_IsSession(BOOL *v) override {
    *v = is_session;
    return S_OK;
  }
};

class FakeCookieList : public ICoreWebView2CookieList {
 public:
  std::atomic<ULONG> refs{1};
  std::vector<ComPtr<ICoreWebView2Cookie>> items;

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == __uuidof(ICoreWebView2CookieList)) {
      *ppv = static_cast<ICoreWebView2CookieList *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG r = --refs;
    if (r == 0) delete this;
    return r;
  }
  HRESULT STDMETHODCALLTYPE get_Count(UINT32 *value) override {
    *value = (UINT32)items.size();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetValueAtIndex(UINT32 index, ICoreWebView2Cookie **value) override {
    if (index >= items.size()) return E_INVALIDARG;
    *value = items[index].Get();
    (*value)->AddRef();
    return S_OK;
  }
};

class FakeCookieManager : public ICoreWebView2CookieManager {
 public:
  std::atomic<ULONG> refs{1};
  std::vector<ComPtr<FakeCookie>> jar;
  bool drop_on_add = false;
  std::wstring drop_value_on_add;
  bool fail_on_add = false;
  std::wstring fail_value_on_add;
  bool corrupt_secure_on_add = false;
  bool force_persistent_on_add = false;
  bool fail_get_secure_on_read = false;
  bool keep_on_delete = false;

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == __uuidof(ICoreWebView2CookieManager)) {
      *ppv = static_cast<ICoreWebView2CookieManager *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG r = --refs;
    if (r == 0) delete this;
    return r;
  }
  HRESULT STDMETHODCALLTYPE CreateCookie(LPCWSTR name, LPCWSTR value, LPCWSTR domain, LPCWSTR path,
                                         ICoreWebView2Cookie **cookie) override {
    FakeCookie *c = new FakeCookie();
    c->name = name ? name : L"";
    c->value = value ? value : L"";
    c->domain = domain ? domain : L"";
    c->path = (path && *path) ? path : L"/";
    *cookie = c;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CopyCookie(ICoreWebView2Cookie *, ICoreWebView2Cookie **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetCookies(LPCWSTR, ICoreWebView2GetCookiesCompletedHandler *handler) override {
    ComPtr<FakeCookieList> list;
    list.Attach(new FakeCookieList());
    for (auto &c : jar) {
      if (fail_get_secure_on_read) c->fail_get_secure = true;
      list->items.push_back(c);
    }
    if (handler) handler->Invoke(S_OK, list.Get());
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE AddOrUpdateCookie(ICoreWebView2Cookie *cookie) override {
    if (fail_on_add) return E_FAIL;
    if (drop_on_add) return S_OK;  // Simulates silent drop!
    FakeCookie *fc = static_cast<FakeCookie *>(cookie);
    if (!fail_value_on_add.empty() && fc->value == fail_value_on_add) return E_FAIL;
    if (!drop_value_on_add.empty() && fc->value == drop_value_on_add) return S_OK;
    if (corrupt_secure_on_add) fc->secure = FALSE;
    if (force_persistent_on_add) {
      fc->is_session = FALSE;
      fc->expires = win_cookie_now_unix_sec() + 86400.0;
    }
    std::wstring key = mb_win_cookie_slot_key(fc->domain, fc->path, fc->name);
    for (auto it = jar.begin(); it != jar.end(); ++it) {
      if (mb_win_cookie_slot_key((*it)->domain, (*it)->path, (*it)->name) == key) {
        jar.erase(it);
        break;
      }
    }
    ComPtr<FakeCookie> ref = fc;
    jar.push_back(ref);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE DeleteCookie(ICoreWebView2Cookie *) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE DeleteCookies(LPCWSTR, LPCWSTR) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE DeleteCookiesWithDomainAndPath(LPCWSTR name, LPCWSTR domain, LPCWSTR path) override {
    std::wstring key = mb_win_cookie_slot_key(domain, path, name);
    for (auto it = jar.begin(); !keep_on_delete && it != jar.end(); ++it) {
      if (mb_win_cookie_slot_key((*it)->domain, (*it)->path, (*it)->name) == key) {
        jar.erase(it);
        break;
      }
    }
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE DeleteAllCookies(void) override {
    jar.clear();
    return S_OK;
  }
};

static void test_com_double_invariants(void) {
  // 1. Legacy sync buffer is flushed into cm on empty async batch instead of silently dropped.
  {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    MbWinCookie legacy{L"legacy_sid", L"lv1", L"example.invalid", L"/", true, true, 0.0, 2};
    win_cookie_store.record_set(true, "legacy-part", false, {legacy});
    CHECK(win_cookie_store.pending.count(MbWinCookieStore::key_of(true, "legacy-part")) == 1);

    auto job = std::make_shared<WinCookieJob>();
    job->req_id = win_cookie_alloc_req();
    job->is_set = true;
    job->partition = "legacy-part";
    job->want_persistent = true;
    job->req_gen = browser_gen_of("legacy-part");
    g_posted_system.clear();
    win_cookie_run_on_cm(job, cm);
    CHECK(cm->jar.size() == 1 && cm->jar[0]->name == L"legacy_sid");
    CHECK(!win_cookie_store.has_uncommitted(true, "legacy-part"));
    CHECK(win_cookie_store.pending.count(MbWinCookieStore::key_of(true, "legacy-part")) == 0);
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"ok\":true") != std::string::npos);
  }

  // 1b. Ephemeral already-committed reopen seed ("light") MUST NOT be replayed over live cookie ("dark") on get_cookies!
  {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    FakeCookie *live_pref = new FakeCookie();
    live_pref->name = L"pref";
    live_pref->value = L"dark";
    live_pref->domain = L"example.invalid";
    live_pref->path = L"/";
    ComPtr<FakeCookie> ref;
    ref.Attach(live_pref);
    cm->jar.push_back(ref);

    MbWinCookie old_seed{L"pref", L"light", L"example.invalid", L"/", false, false, 0.0, 2};
    win_cookie_store.record_set(false, "eph-live-part", true /* has_live_view */, {old_seed});
    CHECK(!win_cookie_store.has_uncommitted(false, "eph-live-part"));

    auto job = std::make_shared<WinCookieJob>();
    job->req_id = win_cookie_alloc_req();
    job->is_set = false;
    job->partition = "eph-live-part";
    job->want_persistent = false;
    job->req_gen = browser_gen_of("eph-live-part");
    g_posted_system.clear();
    win_cookie_run_on_cm(job, cm);
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"ok\":true") != std::string::npos);
    CHECK(cm->jar.size() == 1 && cm->jar[0]->value == L"dark");  // NEVER overwritten with "light"!
  }

  // 1c. Failed flush of uncommitted legacy persistent cookie MUST fail closed AND preserve uncommitted entry.
  {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    cm->fail_on_add = true;
    MbWinCookie legacy{L"keep_me", L"v1", L"example.invalid", L"/", true, true, 0.0, 2};
    win_cookie_store.record_set(true, "legacy-fail-part", false, {legacy});
    CHECK(win_cookie_store.has_uncommitted(true, "legacy-fail-part"));

    auto job = std::make_shared<WinCookieJob>();
    job->req_id = win_cookie_alloc_req();
    job->is_set = false;
    job->partition = "legacy-fail-part";
    job->want_persistent = true;
    job->req_gen = browser_gen_of("legacy-fail-part");
    g_posted_system.clear();
    win_cookie_run_on_cm(job, cm);
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"ok\":false") != std::string::npos);
    CHECK(win_cookie_store.has_uncommitted(true, "legacy-fail-part"));  // NOT dropped!

    // Retrying via visible-view commit_for_view when setter still fails MUST ALSO preserve uncommitted/pending,
    // and once setter recovers, a subsequent view/op commits it cleanly.
    MbWinCookieView v1{true, "legacy-fail-part", 0, true};
    std::string ferr;
    CHECK(!win_cookie_store.commit_for_view(
        v1, 0, {},
        [&cm](const MbWinCookie &c, std::string &e) { return apply_one_cookie_to_cm(cm.Get(), c, e); }, ferr));
    CHECK(win_cookie_store.has_uncommitted(true, "legacy-fail-part"));
    CHECK(win_cookie_store.has_pending(true, "legacy-fail-part"));
    // Empty live sync batch must NOT clear failed uncommitted entry.
    win_cookie_store.record_set(true, "legacy-fail-part", true, {});
    CHECK(win_cookie_store.has_uncommitted(true, "legacy-fail-part"));
    cm->fail_on_add = false;
    CHECK(win_cookie_store.commit_for_view(
        v1, 0, {},
        [&cm](const MbWinCookie &c, std::string &e) { return apply_one_cookie_to_cm(cm.Get(), c, e); }, ferr));
    CHECK(!win_cookie_store.has_uncommitted(true, "legacy-fail-part"));
    CHECK(cm->jar.size() == 1 && cm->jar[0]->name == L"keep_me");
    win_cookie_store.drop_partition("legacy-fail-part");
  }

  // 1d. Ephemeral reopen seed restoration when a fresh InPrivate profile opens (opened_new_ephemeral_profile=true).
  {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    MbWinCookie seed{L"reopen_seed", L"sv1", L"example.invalid", L"/", true, true, 0.0, 2};
    // Simulate: previously committed to a now-closed view, so only `pending` holds the reopen seed.
    win_cookie_store.record_set(false, "eph-reopen-part", true, {seed});
    CHECK(!win_cookie_store.has_uncommitted(false, "eph-reopen-part"));
    CHECK(win_cookie_store.has_pending(false, "eph-reopen-part"));

    auto job = std::make_shared<WinCookieJob>();
    job->req_id = win_cookie_alloc_req();
    job->is_set = false;
    job->partition = "eph-reopen-part";
    job->want_persistent = false;
    job->req_gen = browser_gen_of("eph-reopen-part");
    job->opened_new_ephemeral_profile = true;
    g_posted_system.clear();
    win_cookie_run_on_cm(job, cm);
    CHECK(cm->jar.size() == 1 && cm->jar[0]->name == L"reopen_seed");
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"ok\":true") != std::string::npos &&
          g_posted_system[0].find("\"reopen_seed\"") != std::string::npos);
    win_cookie_store.drop_partition("eph-reopen-part");
  }

  // 1e. Same-batch duplicate keys apply in order (last write wins: written=2, failed=0), AND post-write
  //     readback scopes get_Value() strictly to this batch's target keys (never reading unrelated secrets
  //     or failing on unrelated cookies' attribute getters).
  {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    FakeCookie *unrelated = new FakeCookie();
    unrelated->name = L"other_secret";
    unrelated->value = L"DO_NOT_READ";
    unrelated->domain = L"other.invalid";
    unrelated->path = L"/";
    unrelated->fail_get_secure = true;
    unrelated->fail_get_value = true;
    ComPtr<FakeCookie> uref;
    uref.Attach(unrelated);
    cm->jar.push_back(uref);

    auto make_dup_job = [&]() {
      auto j = std::make_shared<WinCookieJob>();
      j->req_id = win_cookie_alloc_req();
      j->is_set = true;
      j->partition = "dup-part";
      j->want_persistent = true;
      j->req_gen = browser_gen_of("dup-part");
      WinCookieSetItem i0;
      i0.index = 0;
      i0.name_utf8 = "theme";
      i0.domain_utf8 = "example.invalid";
      i0.path_utf8 = "/";
      i0.cookie = MbWinCookie{L"theme", L"light", L"example.invalid", L"/", false, false, 0.0, 2};
      i0.slot_key = mb_win_cookie_slot_key(L"example.invalid", L"/", L"theme");
      WinCookieSetItem i1 = i0;
      i1.index = 1;
      i1.cookie.value = L"dark";
      j->items.push_back(i0);
      j->items.push_back(i1);
      return j;
    };

    // Normal: both succeed -> written=2, failed=0, jar has "dark", unrelated->get_Value NEVER called!
    g_posted_system.clear();
    win_cookie_run_on_cm(make_dup_job(), cm);
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"ok\":true") != std::string::npos &&
          g_posted_system[0].find("\"written\":2") != std::string::npos &&
          g_posted_system[0].find("\"failed\":0") != std::string::npos);
    CHECK(unrelated->get_value_calls == 0);
    bool saw_dark = false;
    for (auto &c : cm->jar) {
      if (c->name == L"theme" && c->value == L"dark") saw_dark = true;
    }
    CHECK(saw_dark);

    // Silent drop of ONLY 2nd item ("dark"): jar still holds "light" -> written=1, failed=1.
    cm->jar.clear();
    cm->jar.push_back(uref);
    cm->drop_value_on_add = L"dark";
    g_posted_system.clear();
    win_cookie_run_on_cm(make_dup_job(), cm);
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"written\":1") != std::string::npos &&
          g_posted_system[0].find("\"failed\":1") != std::string::npos);
    CHECK(unrelated->get_value_calls == 0);
  }

  // 1f. Legacy sync batch with a failing middle item MUST try 3/3 (committing 1st and 3rd while keeping
  //     2nd fail-closed), AND a queued broken item MUST NOT block a valid same-key replacement.
  {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    cm->fail_value_on_add = L"BAD";
    MbWinCookie k1{L"k1", L"OK1", L"example.invalid", L"/", true, true, 0.0, 2};
    MbWinCookie k2{L"k2", L"BAD", L"example.invalid", L"/", true, true, 0.0, 2};
    MbWinCookie k3{L"k3", L"OK3", L"example.invalid", L"/", true, true, 0.0, 2};
    MbWinCookie k2_good{L"k2", L"GOOD", L"example.invalid", L"/", true, true, 0.0, 2};

    // Exercise real production win_cookie_apply_legacy_sync_live(): tries 3/3, commits k1 & k3,
    // keeps k2 fail-closed, records only succeeded items, and returns false.
    CHECK(!win_cookie_apply_legacy_sync_live(false, "sync-mix", cm.Get(), {k1, k2, k3}));
    CHECK(cm->jar.size() == 2 && cm->jar[0]->name == L"k1" && cm->jar[1]->name == L"k3");
    CHECK(win_cookie_store.pending["e:sync-mix"].size() == 2);

    // Queued broken item k2="BAD" replaced by valid k2="GOOD": MUST succeed & consume queued k2="BAD".
    win_cookie_store.record_set(true, "sync-repl", false, {k2});
    CHECK(win_cookie_store.has_uncommitted(true, "sync-repl"));
    CHECK(win_cookie_apply_legacy_sync_live(true, "sync-repl", cm.Get(), {k2_good}));
    CHECK(!win_cookie_store.has_uncommitted(true, "sync-repl") && !win_cookie_store.has_pending(true, "sync-repl"));
    win_cookie_store.drop_partition("sync-mix");
    win_cookie_store.drop_partition("sync-repl");
  }

  // 2b. Silent update drop (old value stays with identical attributes) + session/deletion mismatch all fail closed.
  {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    FakeCookie *old_ck = new FakeCookie();
    old_ck->name = L"tok";
    old_ck->value = L"old_val";
    old_ck->domain = L"example.invalid";
    old_ck->path = L"/";
    old_ck->secure = TRUE;
    old_ck->http_only = TRUE;
    old_ck->is_session = TRUE;
    old_ck->same_site = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_STRICT;
    ComPtr<FakeCookie> ref;
    ref.Attach(old_ck);
    cm->jar.push_back(ref);
    cm->drop_on_add = true;

    auto job = std::make_shared<WinCookieJob>();
    job->req_id = win_cookie_alloc_req();
    job->is_set = true;
    job->partition = "update-drop-part";
    job->want_persistent = true;
    job->req_gen = browser_gen_of("update-drop-part");
    WinCookieSetItem it;
    it.index = 0;
    it.name_utf8 = "tok";
    it.domain_utf8 = "example.invalid";
    it.path_utf8 = "/";
    it.cookie = MbWinCookie{L"tok", L"new_val", L"example.invalid", L"/", true, true, 0.0, 3};
    it.slot_key = mb_win_cookie_slot_key(L"example.invalid", L"/", L"tok");
    job->items.push_back(it);
    g_posted_system.clear();
    win_cookie_run_on_cm(job, cm);
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"written\":0") != std::string::npos &&
          g_posted_system[0].find("\"failed\":1") != std::string::npos &&
          g_posted_system[0].find("value mismatched") != std::string::npos);

    // Past-expiry deletion that was NOT removed from jar MUST fail closed.
    auto del_job = std::make_shared<WinCookieJob>();
    del_job->req_id = win_cookie_alloc_req();
    del_job->is_set = true;
    del_job->partition = "update-drop-part";
    del_job->want_persistent = true;
    del_job->req_gen = browser_gen_of("update-drop-part");
    WinCookieSetItem dit = it;
    dit.cookie.expires = 1600000000.0;
    del_job->items.push_back(dit);
    g_posted_system.clear();
    win_cookie_run_on_cm(del_job, cm);
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"written\":0") != std::string::npos &&
          g_posted_system[0].find("\"failed\":1") != std::string::npos &&
          g_posted_system[0].find("still present") != std::string::npos);

    // Session cookie requested, readback returns persistent cookie -> MUST fail closed.
    cm->drop_on_add = false;
    cm->force_persistent_on_add = true;
    auto sess_job = std::make_shared<WinCookieJob>();
    sess_job->req_id = win_cookie_alloc_req();
    sess_job->is_set = true;
    sess_job->partition = "update-drop-part";
    sess_job->want_persistent = true;
    sess_job->req_gen = browser_gen_of("update-drop-part");
    sess_job->items.push_back(it);
    g_posted_system.clear();
    win_cookie_run_on_cm(sess_job, cm);
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"written\":0") != std::string::npos &&
          g_posted_system[0].find("\"failed\":1") != std::string::npos &&
          g_posted_system[0].find("with expiration") != std::string::npos);
  }

  // 2. Post-write GetCookies readback catches silent drop -> downgrades Written to Failed.
  {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    cm->drop_on_add = true;
    auto job = std::make_shared<WinCookieJob>();
    job->req_id = win_cookie_alloc_req();
    job->is_set = true;
    job->partition = "drop-part";
    job->want_persistent = true;
    job->req_gen = browser_gen_of("drop-part");
    WinCookieSetItem it;
    it.index = 0;
    it.name_utf8 = "sid";
    it.domain_utf8 = "example.invalid";
    it.path_utf8 = "/";
    it.cookie = MbWinCookie{L"sid", L"tok", L"example.invalid", L"/", true, true, 0.0, 3};
    it.slot_key = mb_win_cookie_slot_key(L"example.invalid", L"/", L"sid");
    job->items.push_back(it);
    g_posted_system.clear();
    win_cookie_run_on_cm(job, cm);
    CHECK(g_posted_system.size() == 1);
    CHECK(g_posted_system[0].find("\"written\":0") != std::string::npos &&
          g_posted_system[0].find("\"failed\":1") != std::string::npos &&
          g_posted_system[0].find("missing from post-write readback") != std::string::npos);
  }

  // 3. Post-write GetCookies readback catches security attribute degradation -> downgrades to Failed.
  {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    cm->corrupt_secure_on_add = true;
    auto job = std::make_shared<WinCookieJob>();
    job->req_id = win_cookie_alloc_req();
    job->is_set = true;
    job->partition = "corrupt-part";
    job->want_persistent = true;
    job->req_gen = browser_gen_of("corrupt-part");
    WinCookieSetItem it;
    it.index = 0;
    it.name_utf8 = "sid";
    it.domain_utf8 = "example.invalid";
    it.path_utf8 = "/";
    it.cookie = MbWinCookie{L"sid", L"tok", L"example.invalid", L"/", true, true, 0.0, 3};
    it.slot_key = mb_win_cookie_slot_key(L"example.invalid", L"/", L"sid");
    job->items.push_back(it);
    g_posted_system.clear();
    win_cookie_run_on_cm(job, cm);
    CHECK(g_posted_system.size() == 1);
    CHECK(g_posted_system[0].find("\"written\":0") != std::string::npos &&
          g_posted_system[0].find("\"failed\":1") != std::string::npos &&
          g_posted_system[0].find("attributes mismatched") != std::string::npos);
  }

  // 4. browser_get_cookies fails closed when any cookie attribute getter returns FAILED(hr).
  {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    FakeCookie *fc = new FakeCookie();
    fc->name = L"sid";
    fc->domain = L"example.invalid";
    fc->path = L"/";
    fc->secure = TRUE;
    ComPtr<FakeCookie> ref;
    ref.Attach(fc);
    cm->jar.push_back(ref);
    cm->fail_get_secure_on_read = true;
    auto job = std::make_shared<WinCookieJob>();
    job->req_id = win_cookie_alloc_req();
    job->is_set = false;
    job->partition = "getter-fail-part";
    job->want_persistent = true;
    job->req_gen = browser_gen_of("getter-fail-part");
    g_posted_system.clear();
    win_cookie_run_on_cm(job, cm);
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"ok\":false") != std::string::npos);
  }

  // 5. Read-only browser_get_cookies on nonexistent persistent partition returns ok:true, cookies:[]
  //    without creating any folder on disk.
  {
    std::string p = "win-noexist-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg pu(p);
    g_posted_system.clear();
    int32_t req = mb_host_browser_get_cookies(pu.ptr(), 1);
    CHECK(req > 0);
    std::string m;
    CHECK(wait_for_msg("\"id\":" + std::to_string(req), 2000, m) &&
          m.find("\"ok\":true") != std::string::npos &&
          m.find("\"cookies\":[]") != std::string::npos);
    std::wstring dir = kept_dir(p);
    CHECK(!dir.empty() && GetFileAttributesW(dir.c_str()) == INVALID_FILE_ATTRIBUTES);
  }
}

template<class Test>
static bool download_wait(Test ready, DWORD ms = 6000) {
  ULONGLONG end = GetTickCount64() + ms;
  do {
    drain_calls_and_messages();
    if (ready()) return true;
    Sleep(5);
  } while (GetTickCount64() < end);
  return false;
}

static std::wstring download_temp() {
  wchar_t temp[MAX_PATH], dir[MAX_PATH];
  if (!GetTempPathW(MAX_PATH, temp) || !GetTempFileNameW(temp, L"ivd", 0, dir) ||
      !DeleteFileW(dir) || !CreateDirectoryW(dir, NULL)) {
    CHECK(false);
    return {};
  }
  return dir;
}

static bool download_bytes(const std::wstring &path, const char *want) {
  HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
  if (f == INVALID_HANDLE_VALUE) return false;
  char buf[64];
  DWORD n = 0;
  bool ok = ReadFile(f, buf, sizeof buf, &n, NULL) && n == strlen(want) && !memcmp(buf, want, n);
  CloseHandle(f);
  return ok;
}

static void answer_download(View *v, int id, const std::wstring &dir = L"",
                            const std::wstring &leaf = L"item.bin") {
  std::wstring text = std::to_wstring(id);
  if (!dir.empty()) text += L"\n" + dir + L"\n" + leaf;
  moonbit_string_t m = mstr(text);
  mb_host_view_tell(v->vid, 11, m);
  free((uint32_t *)m - 2);
}

static int download_lines(View *v, const std::wstring &needle) {
  int count = 0;
  for (const auto &line : v->said) if (line.find(needle) != std::wstring::npos) ++count;
  return count;
}

static int download_event_lines(View *v, int id, const std::wstring &needle = L"") {
  std::wstring prefix = L"\"download_event\":" + std::to_wstring(id) + L",";
  int count = 0;
  for (const auto &line : v->said) {
    if (line.find(prefix) != std::wstring::npos &&
        (needle.empty() || line.find(needle) != std::wstring::npos))
      ++count;
  }
  return count;
}

static int download_id_terminals(View *v, int id) {
  return download_event_lines(v, id) - download_event_lines(v, id, L"\"state\":\"progress\"");
}

static int download_terminals(View *v) {
  return download_lines(v, L"\"download_event\":") - download_lines(v, L"\"state\":\"progress\"");
}

static bool download_check_all_terminals(View *v, bool all_completed, int expected_terminals) {
  if (!all_completed) return true;
  return download_terminals(v) == expected_terminals;
}

static void test_download_late_duplicate_terminal(void) {
  View *v = new View();
  v->vid = 99899;
  v->closed = false;

  // Positive control: two rounds with progress events and one terminal each.
  v->said.clear();
  download_event(v, 1, L"progress", 500, L"");
  download_event(v, 1, L"completed", 0, L"");
  CHECK(download_id_terminals(v, 1) == 1);
  download_event(v, 2, L"progress", 500, L"");
  download_event(v, 2, L"completed", 0, L"");
  CHECK(download_id_terminals(v, 2) == 1);
  CHECK(download_check_all_terminals(v, true, 2));

  // Negative control: A finishes, then a late duplicate terminal for A arrives while waiting for B.
  // B must still wait for its own terminal, and retaining events across rounds must fail the total check.
  v->said.clear();
  download_event(v, 1, L"completed", 0, L"");
  CHECK(download_id_terminals(v, 1) == 1);
  download_event(v, 1, L"completed", 0, L"");
  CHECK(download_id_terminals(v, 2) == 0);
  download_event(v, 2, L"completed", 0, L"");
  CHECK(download_id_terminals(v, 2) == 1);
  CHECK(download_id_terminals(v, 1) == 2);
  int dup_total = download_terminals(v);
  CHECK(dup_total == 3);
  CHECK(!download_check_all_terminals(v, true, 2));
  CHECK(download_check_all_terminals(v, false, 2));
  printf("  WebView2 download late duplicate guard (failed=%d, dup_total=%d)\n", g_failed, dup_total);
  delete v;
}

// A real browser controller, with only the network responses supplied by
// the test. Use separate origins so one page never asks for multiple files.
static void test_live_downloads(View *v) {
  std::wstring dir = download_temp();
  if (dir.empty()) return;
  v->opts.download_ask = 1;
  configure_webview_core(v);
  CHECK(watch_downloads(v));
  EventRegistrationToken request = {}, nav = {};
  CHECK(SUCCEEDED(v->web->add_NavigationStarting(
      Callback<ICoreWebView2NavigationStartingEventHandler>(
          [v](ICoreWebView2 *, ICoreWebView2NavigationStartingEventArgs *a) -> HRESULT {
            on_nav_start(v, a);
            return S_OK;
          }).Get(), &nav)));
  CHECK(SUCCEEDED(v->web->AddWebResourceRequestedFilter(L"https://*.example.invalid/*",
                                                      COREWEBVIEW2_WEB_RESOURCE_CONTEXT_ALL)));
  CHECK(SUCCEEDED(v->web->add_WebResourceRequested(
      Callback<ICoreWebView2WebResourceRequestedEventHandler>(
          [](ICoreWebView2 *, ICoreWebView2WebResourceRequestedEventArgs *a) -> HRESULT {
            ComPtr<ICoreWebView2WebResourceRequest> req;
            LPWSTR uri = nullptr;
            if (FAILED(a->get_Request(&req)) || FAILED(req->get_Uri(&uri))) return E_FAIL;
            std::wstring url(uri);
            CoTaskMemFree(uri);
            if (url.find(L"/attachment") != std::wstring::npos) {
              respond(a, 200, L"Content-Type: application/octet-stream\r\nContent-Length: 6\r\n"
                              L"Content-Disposition: attachment; filename=\"item.bin\"", "attach", 6);
            } else if (url.find(L"/page") != std::wstring::npos) {
              std::string page = "<!doctype html><body><script>const a=document.createElement('a');a.href=";
              page += url.find(L"/page-blob") != std::wstring::npos
                  ? "URL.createObjectURL(new Blob(['blob'],{type:'application/octet-stream'}))"
                  : "'data:application/octet-stream,data'";
              page += ";a.download='item.bin';document.body.appendChild(a);a.click()</script>";
              respond(a, 200, L"Content-Type: text/html; charset=utf-8", page.data(), page.size());
            } else respond(a, 404, L"Content-Type: text/plain", "", 0);
            return S_OK;
          }).Get(), &request)));
  const char *want[] = {"attach", "blob", "data", "cancel"};
  const wchar_t *scheme[] = {L"https", L"blob", L"data", L"https"};
  bool timed_out[4] = {};
  bool aborted = false;
  ULONGLONG t_dl_start = GetTickCount64();
  auto stage_ms = [](ULONGLONG start, ULONGLONG end) -> std::string {
    return (start && end && end >= start) ? (std::to_string(end - start) + "ms") : "pending";
  };
  // Clear once so late duplicate terminals from earlier rounds stay visible through cleanup.
  v->said.clear();
  for (int i = 0; i < 4; ++i) {
    int id = v->download_seq + 1;
    std::wstring leaf = L"item-" + std::to_wstring(i) + L".bin";
    std::wstring file = dir + L"\\" + leaf;
    std::wstring url = L"https://dl" + std::to_wstring(i) + L".example.invalid/" +
                       (i == 1 ? L"page-blob" : i == 2 ? L"page-data" : L"attachment");
    ULONGLONG t0 = GetTickCount64();
    CHECK(SUCCEEDED(v->web->Navigate(url.c_str())));
    ULONGLONG t_nav = GetTickCount64();
    // The first of these pages is slow on a fresh machine: once over 12 s, 3-6 s in the runs looked at.
    // In one traced run (3.67 s) the page's answer was held 2.24 s by the browser's SmartScreen check of the address
    // (SmartScreenNavThrottle, smartscreen.CheckUrlRep), which asks a network service; 1.3 s are not explained. The
    // proxy search is ruled out. Whether switching SmartScreen off for the tests would help is not known.
    bool asked = download_wait([&] { return v->downloads.count(id) != 0; }, 12000);
    ULONGLONG t_ask = GetTickCount64();
    CHECK(asked);
    if (!asked) {
      aborted = true;
      fprintf(stderr, "no DownloadStarting for %s (id=%d, nav=%llums, ask=TIMEOUT(%llums), total=%llums)\n",
              want[i], id, t_nav - t0, t_ask - t_nav, t_ask - t0);
      break;
    }
    CHECK(download_lines(v, L"\"download_ask\":" + std::to_wstring(id) + L",\"scheme\":\"" + scheme[i] + L"\"") == 1);
    auto item = v->downloads.at(id);
    answer_download(v, id, dir, leaf);
    ULONGLONG t_ans = GetTickCount64();
    ULONGLONG t_ready = 0, t_cancel = 0, t_detach = 0;
    if (i == 3) {
      // Dispatch the worker's reply, then cancel before the next STA
      // message can deliver completion, even for a small in-memory file.
      ULONGLONG end = GetTickCount64() + 6000;
      while (item->deferred && !item->detached && GetTickCount64() < end) {
        if (!run_app_call()) Sleep(1);
      }
      t_ready = GetTickCount64();
      CHECK(!item->deferred && !item->detached && item->target &&
            GetFileAttributesW(item->target->stage.c_str()) != INVALID_FILE_ATTRIBUTES);
      answer_download(v, id);
      t_cancel = GetTickCount64();
    }
    bool done = download_wait([&] {
      ULONGLONG now = GetTickCount64();
      if (!t_ready && (!item->deferred || item->detached)) t_ready = now;
      if (!t_detach && v->downloads.count(id) == 0) t_detach = now;
      return download_id_terminals(v, id) > 0;
    }, 12000);
    ULONGLONG t_term = GetTickCount64();
    if (!done) {
      timed_out[i] = true;
      CHECK(done);
      // Cancel this timed-out download so it cannot linger into later rounds or teardown.
      answer_download(v, id);
      if (i == 3) {
        printf("  WebView2 download %s id=%d (failed=%d, nav=%llums ask=%llums ready=%s cancel=%s detach=%s done=%s total=%llums, TIMEOUT)\n",
               want[i], id, g_failed, t_nav - t0, t_ask - t_nav,
               stage_ms(t_ans, t_ready).c_str(), stage_ms(t_ready, t_cancel).c_str(),
               stage_ms(t_cancel, t_detach).c_str(), stage_ms(t_detach, t_term).c_str(), t_term - t0);
      } else {
        printf("  WebView2 download %s id=%d (failed=%d, nav=%llums ask=%llums ready=%s detach=%s done=%s total=%llums, TIMEOUT)\n",
               want[i], id, g_failed, t_nav - t0, t_ask - t_nav,
               stage_ms(t_ans, t_ready).c_str(), stage_ms(t_ready, t_detach).c_str(),
               stage_ms(t_detach, t_term).c_str(), t_term - t0);
      }
      continue;
    }
    CHECK(download_id_terminals(v, id) == 1 && v->downloads.count(id) == 0);
    if (i == 3) {
      CHECK(download_event_lines(v, id, L"\"state\":\"cancelled\"") == 1);
      CHECK(GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES);
      printf("  WebView2 download %s id=%d (failed=%d, nav=%llums ask=%llums ready=%s cancel=%s detach=%s done=%s total=%llums)\n",
             want[i], id, g_failed, t_nav - t0, t_ask - t_nav,
             stage_ms(t_ans, t_ready).c_str(), stage_ms(t_ready, t_cancel).c_str(),
             stage_ms(t_cancel, t_detach).c_str(), stage_ms(t_detach, t_term).c_str(), t_term - t0);
    } else {
      CHECK(download_event_lines(v, id, L"\"state\":\"completed\"") == 1);
      CHECK(download_bytes(file, want[i]));
      CHECK(DeleteFileW(file.c_str()));
      printf("  WebView2 download %s id=%d (failed=%d, nav=%llums ask=%llums ready=%s detach=%s done=%s total=%llums)\n",
             want[i], id, g_failed, t_nav - t0, t_ask - t_nav,
             stage_ms(t_ans, t_ready).c_str(), stage_ms(t_ready, t_detach).c_str(),
             stage_ms(t_detach, t_term).c_str(), t_term - t0);
    }
  }
  v->web->remove_WebResourceRequested(request);
  v->web->remove_NavigationStarting(nav);
  // Wait for the detached worker and reject any hidden staging directory.
  CHECK(download_wait([&] {
    if (!v->downloads.empty() || !stopping_downloads.empty()) return false;
    for (int i = 0; i < 4; ++i) {
      if (timed_out[i]) DeleteFileW((dir + L"\\item-" + std::to_wstring(i) + L".bin").c_str());
    }
    return RemoveDirectoryW(dir.c_str()) != FALSE;
  }));
  bool all_completed = !aborted;
  for (int i = 0; i < 4; ++i) {
    if (timed_out[i]) all_completed = false;
  }
  CHECK(download_check_all_terminals(v, all_completed, 4));
  printf("  WebView2 download cleanup (failed=%d, terminals=%d, total %llu ms)\n",
         g_failed, download_terminals(v), GetTickCount64() - t_dl_start);
}

static int g_cookie_test_env_args_reads = 0;

class CookieTestEnvOptions
    : public Microsoft::WRL::RuntimeClass<Microsoft::WRL::RuntimeClassFlags<Microsoft::WRL::ClassicCom>,
                                          ICoreWebView2EnvironmentOptions> {
 public:
  explicit CookieTestEnvOptions(const std::wstring &target_ver) : target_ver_(target_ver) {}
  HRESULT STDMETHODCALLTYPE get_AdditionalBrowserArguments(LPWSTR *value) override {
    g_cookie_test_env_args_reads++;
    // (a page's sound starts with no press on it: test_page_sound_out_of_sight)
    return dup(L"--disable-component-update --autoplay-policy=no-user-gesture-required", value);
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
  static HRESULT dup(const wchar_t *s, LPWSTR *value) {
    if (!value) return E_POINTER;
    size_t n = (wcslen(s) + 1) * sizeof(wchar_t);
    *value = (LPWSTR)CoTaskMemAlloc(n);
    if (!*value) return E_OUTOFMEMORY;
    memcpy(*value, s, n);
    return S_OK;
  }
};

static ComPtr<ICoreWebView2EnvironmentOptions> make_cookie_test_env_options(void) {
  std::wstring target_ver = L"109.0.1518.46";
  LPWSTR ver = NULL;
  if (SUCCEEDED(GetAvailableCoreWebView2BrowserVersionString(runtime_dir(), &ver)) && ver && *ver) {
    target_ver = ver;
    size_t sp = target_ver.find(L' ');
    if (sp != std::wstring::npos) target_ver.resize(sp);
  }
  CoTaskMemFree(ver);
  return Microsoft::WRL::Make<CookieTestEnvOptions>(target_ver);
}

// Whether WebView2's runtime is here: failed where it has to be (INVAR_REQUIRE_WEBVIEW2=1).
static bool live_runtime_here(void) {
  LPWSTR ver = NULL;
  HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(runtime_dir(), &ver);
  bool here = SUCCEEDED(hr) && ver && *ver;
  if (here) {
    wprintf(L"win_views_cookie_test: live WebView2 runtime %ls\n", ver);
  } else {
    const char *req_env = getenv("INVAR_REQUIRE_WEBVIEW2");
    if (req_env && strcmp(req_env, "1") == 0) {
      fprintf(stderr, "win_views_cookie_test: INVAR_REQUIRE_WEBVIEW2=1 but WebView2 runtime is missing!\n");
      g_failed = 1;
    } else {
      printf("win_views_cookie_test: WebView2 runtime not installed on this machine (skipped live E2E)\n");
    }
  }
  CoTaskMemFree(ver);
  return here;
}

// How the last environment to fail did, of those made under WatchedEnvs (S_OK: none has).
static HRESULT g_env_failed = S_OK;

// (win_create_env's own, its answer looked at on its way)
static HRESULT watched_create_env(const wchar_t *dir, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *cb) {
  ComPtr<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> then(cb);
  ComPtr<ICoreWebView2EnvironmentOptions> opts = win_test_env_options ? win_test_env_options() : nullptr;
  HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
      runtime_dir(), dir, opts.Get(),
      Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [then](HRESULT r, ICoreWebView2Environment *e) -> HRESULT {
            if (FAILED(r) || !e) g_env_failed = FAILED(r) ? r : E_POINTER;
            return then->Invoke(r, e);
          }).Get());
  if (FAILED(hr)) g_env_failed = hr;
  return hr;
}

struct WatchedEnvs {
  WatchedEnvs() {
    g_env_failed = S_OK;
    win_test_create_env = watched_create_env;
  }
  ~WatchedEnvs() { win_test_create_env = NULL; }
};

// Whether an environment failed: said with its error, as what it is, before whatever waits on it fails for it.
static bool env_failed_said(void) {
  if (SUCCEEDED(g_env_failed)) return false;
  fprintf(stderr, "win_views_cookie_test: no WebView2 environment: 0x%08lx\n", (unsigned long)g_env_failed);
  CHECK(!"a WebView2 environment failed");
  return true;
}

// The default environment made for the live tests after it, which do nothing without one.
static void test_live_env(void) {
  if (!live_runtime_here()) return;
  WatchedEnvs watched;
  if (env_state == 0) make_env();
  for (ULONGLONG dl = GetTickCount64() + 30000; env_state == 1 && GetTickCount64() < dl;) {
    drain_calls_and_messages();
    wait_for_ui_event(10);
  }
  if (env_failed_said()) return;
  CHECK(env_state == 2 && env != NULL);
}

static void test_live_webview2_e2e(void) {
  if (!live_runtime_here()) return;

  // Disable WebView2's background component updater on the test-only default/persistent environments
  // so the 16 fresh browser launches below avoid intermittent ~5s startup stalls in
  // ProfileNetworkContextService::ConfigureNetworkContextParamsInternal (production win_views.cpp
  // keeps NULL options). Cleared before ensure_unbridged_env() so OfflineEnvOptions stays untouched.
  struct TestEnvOptsGuard {
    TestEnvOptsGuard() { win_test_env_options = make_cookie_test_env_options; }
    ~TestEnvOptsGuard() { win_test_env_options = NULL; }
  } test_env_opts_guard;
  WatchedEnvs watched;

  // Overlap default WebView2 environment creation (used by ephemeral, unbridged, and secondary-window
  // checks below) with the first persistent partition write, instead of spinning up and tearing down a
  // separate throwaway warm-up partition first.
  if (env_state == 0) make_env();

  std::string ppart = "win-e2e-persist-" + std::to_string((unsigned)GetCurrentProcessId());
  U16Arg ppu(ppart);
  long long exp_30d = (long long)win_cookie_now_unix_sec() + 30LL * 86400LL;

  // A. 0-tab persistent write: BOTH host-only ("example.com", >400d expiry clamped by Chromium)
  //    and domain (".example.com", 30d expiry) cookies. Use a generous timeout on this first op
  //    because it absorbs the WebView2 runtime's cold start.
  std::string seed =
      "[{\"i\":0,\"name\":\"sess\",\"value\":\"SECRET_HOST\",\"domain\":\"example.com\",\"path\":\"/\","
      "\"secure\":true,\"httpOnly\":true,\"expires\":1900000000,\"sameSite\":\"strict\"},"
      "{\"i\":1,\"name\":\"sess\",\"value\":\"SECRET_DOM\",\"domain\":\".example.com\",\"path\":\"/\","
      "\"secure\":true,\"httpOnly\":true,\"expires\":" + std::to_string(exp_30d) + ",\"sameSite\":\"lax\"}]";
  U16Arg seed_u(seed);
  g_posted_system.clear();
  int32_t set1 = mb_host_browser_set_cookies_async(ppu.ptr(), 1, 0, seed_u.ptr());
  CHECK(set1 > 0);
  std::string m_set1;
  ULONGLONG t_set1 = GetTickCount64();
  bool got_set1 = wait_for_msg("\"id\":" + std::to_string(set1), 120000, m_set1, &g_env_failed);
  printf("  live set1 (%llu ms, env_args_reads=%d): %s\n", GetTickCount64() - t_set1,
         g_cookie_test_env_args_reads, m_set1.c_str());
  if (env_failed_said()) return;
  CHECK(got_set1 && m_set1.find("\"ok\":true") != std::string::npos &&
        m_set1.find("\"written\":2") != std::string::npos && m_set1.find("\"failed\":0") != std::string::npos &&
        m_set1.find("SECRET_HOST") == std::string::npos);
  // (what the other parts' start waits for, word for word: scripts/ci-win-run.ps1)
  if (got_set1 && m_set1.find("\"written\":2") != std::string::npos) {
    printf("win_views_cookie_test: first cookie written\n");
    fflush(stdout);
  }

  // B. 0-tab persistent query: verify metadata returned without secret values and observe exact hostOnly semantics.
  g_posted_system.clear();
  int32_t get1 = mb_host_browser_get_cookies(ppu.ptr(), 1);
  CHECK(get1 > 0);
  std::string m_get1;
  ULONGLONG t_get1 = GetTickCount64();
  bool got_get1 = wait_for_msg("\"id\":" + std::to_string(get1), 15000, m_get1);
  printf("  live get1 (%llu ms): %s\n", GetTickCount64() - t_get1, m_get1.c_str());
  CHECK(got_get1 && m_get1.find("\"ok\":true") != std::string::npos &&
        m_get1.find("SECRET_HOST") == std::string::npos && m_get1.find("\"value\"") == std::string::npos &&
        m_get1.find("\"hostOnly\":true") != std::string::npos &&
        m_get1.find("\"hostOnly\":false") != std::string::npos);

  // C. Two overlapping skip_existing=1 calls on the same 0-tab persistent partition MUST serialize FIFO:
  //    1st writes persistent ("pref"), 2nd skips ("pref"), and existing ("sess") is skipped in both.
  std::string race =
      "[{\"i\":0,\"name\":\"sess\",\"value\":\"OVERWRITE\",\"domain\":\"EXAMPLE.COM\",\"path\":\"/\","
      "\"secure\":true,\"httpOnly\":true,\"expires\":" + std::to_string(exp_30d) + ",\"sameSite\":\"strict\"},"
      "{\"i\":1,\"name\":\"pref\",\"value\":\"p1\",\"domain\":\"example.com\",\"path\":\"/\","
      "\"secure\":false,\"httpOnly\":false,\"expires\":" + std::to_string(exp_30d) + ",\"sameSite\":\"lax\"}]";
  U16Arg race_u(race);
  g_posted_system.clear();
  int32_t r1 = mb_host_browser_set_cookies_async(ppu.ptr(), 1, 1, race_u.ptr());
  int32_t r2 = mb_host_browser_set_cookies_async(ppu.ptr(), 1, 1, race_u.ptr());
  CHECK(r1 > 0 && r2 > 0 && r1 != r2);
  std::string mr1, mr2;
  ULONGLONG t_race = GetTickCount64();
  bool got_r1 = wait_for_msg("\"id\":" + std::to_string(r1), 20000, mr1);
  ULONGLONG t_r1 = GetTickCount64() - t_race;
  bool got_r2 = wait_for_msg("\"id\":" + std::to_string(r2), 20000, mr2);
  ULONGLONG t_r2 = GetTickCount64() - t_race;
  printf("  live race1 (%llu ms): %s\n", t_r1, mr1.c_str());
  printf("  live race2 (%llu ms): %s\n", t_r2, mr2.c_str());
  CHECK(got_r1 && mr1.find("\"ok\":true") != std::string::npos &&
        mr1.find("\"written\":1") != std::string::npos && mr1.find("\"skipped\":1") != std::string::npos);
  CHECK(got_r2 && mr2.find("\"ok\":true") != std::string::npos &&
        mr2.find("\"written\":0") != std::string::npos && mr2.find("\"skipped\":2") != std::string::npos);

  // C1.5. Serial back-to-back 0-tab persistent ops across 6 rounds (12 close -> BrowserProcessExited
  //       -> reopen cycles): every round's skip_existing=1 MUST skip both existing cookies and every
  //       immediate get MUST observe both "sess" and "pref" (zero transient empty-jar races).
  ULONGLONG t_serial = GetTickCount64();
  for (int round = 0; round < 6; round++) {
    g_posted_system.clear();
    ULONGLONG t_rs = GetTickCount64();
    int32_t sreq = mb_host_browser_set_cookies_async(ppu.ptr(), 1, 1, race_u.ptr());
    CHECK(sreq > 0);
    std::string ms;
    bool got_s = wait_for_msg("\"id\":" + std::to_string(sreq), 20000, ms);
    ULONGLONG d_rs = GetTickCount64() - t_rs;
    if (!got_s || ms.find("\"ok\":true") == std::string::npos ||
        ms.find("\"written\":0") == std::string::npos || ms.find("\"skipped\":2") == std::string::npos) {
      printf("  live serial round %d set FAILED: %s\n", round, ms.c_str());
    }
    CHECK(got_s && ms.find("\"ok\":true") != std::string::npos &&
          ms.find("\"written\":0") != std::string::npos && ms.find("\"skipped\":2") != std::string::npos);

    g_posted_system.clear();
    ULONGLONG t_rg = GetTickCount64();
    int32_t greq = mb_host_browser_get_cookies(ppu.ptr(), 1);
    CHECK(greq > 0);
    std::string mg;
    bool got_g = wait_for_msg("\"id\":" + std::to_string(greq), 20000, mg);
    ULONGLONG d_rg = GetTickCount64() - t_rg;
    printf("  live serial round %d: set=%llu ms get=%llu ms\n", round, d_rs, d_rg);
    if (!got_g || mg.find("\"ok\":true") == std::string::npos ||
        mg.find("\"sess\"") == std::string::npos || mg.find("\"pref\"") == std::string::npos) {
      printf("  live serial round %d get FAILED: %s\n", round, mg.c_str());
    }
    CHECK(got_g && mg.find("\"ok\":true") != std::string::npos &&
          mg.find("\"sess\"") != std::string::npos && mg.find("\"pref\"") != std::string::npos);
  }
  printf("  live serial 6x2 close-reopen cycles (%llu ms): ok\n", GetTickCount64() - t_serial);

  // C2. Live WebView2 same-batch duplicate keys: [{theme=light}, {theme=dark}] -> written=2, failed=0.
  {
    std::string dup =
        "[{\"i\":0,\"name\":\"theme\",\"value\":\"light\",\"domain\":\"example.com\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":false,\"expires\":" + std::to_string(exp_30d) + ",\"sameSite\":\"lax\"},"
        "{\"i\":1,\"name\":\"theme\",\"value\":\"dark\",\"domain\":\"example.com\",\"path\":\"/\","
        "\"secure\":false,\"httpOnly\":false,\"expires\":" + std::to_string(exp_30d) + ",\"sameSite\":\"lax\"}]";
    U16Arg dup_u(dup);
    g_posted_system.clear();
    int32_t dreq = mb_host_browser_set_cookies_async(ppu.ptr(), 1, 0, dup_u.ptr());
    CHECK(dreq > 0);
    std::string m_dup;
    ULONGLONG t_dup = GetTickCount64();
    bool got_dup = wait_for_msg("\"id\":" + std::to_string(dreq), 20000, m_dup);
    printf("  live dup (%llu ms): %s\n", GetTickCount64() - t_dup, m_dup.c_str());
    CHECK(got_dup && m_dup.find("\"ok\":true") != std::string::npos &&
          m_dup.find("\"written\":2") != std::string::npos && m_dup.find("\"failed\":0") != std::string::npos);
  }

  // D. 0-tab ephemeral InPrivate anchor: write executes real WebView2 setters + readback -> legacy sync
  //    write while only anchor is alive commits immediately (not lost when visible tab opens) ->
  //    get sees BOTH -> drop clears both.
  if (env_failed_said()) return;  // (the default environment, made meanwhile)
  std::string epart = "win-e2e-eph-" + std::to_string((unsigned)GetCurrentProcessId());
  U16Arg epu(epart);
  std::string eseed =
      "[{\"i\":0,\"name\":\"ephtok\",\"value\":\"EPHSEC\",\"domain\":\"example.com\",\"path\":\"/\","
      "\"secure\":true,\"httpOnly\":true,\"sameSite\":\"lax\"}]";
  U16Arg eseed_u(eseed);
  g_posted_system.clear();
  int32_t eset = mb_host_browser_set_cookies_async(epu.ptr(), 0, 0, eseed_u.ptr());
  CHECK(eset > 0);
  std::string m_eset;
  ULONGLONG t_eset = GetTickCount64();
  bool got_eset = wait_for_msg("\"id\":" + std::to_string(eset), 20000, m_eset);
  printf("  live eph set (%llu ms): %s\n", GetTickCount64() - t_eset, m_eset.c_str());
  CHECK(got_eset && m_eset.find("\"ok\":true") != std::string::npos &&
        m_eset.find("\"written\":1") != std::string::npos);

  // Legacy sync write while ONLY the hidden InPrivate anchor is alive (0 visible views):
  // MUST apply directly to the anchor's CookieManager so both get_cookies and future views see it!
  std::string sync_anchor_json =
      "[{\"name\":\"sync_on_anchor\",\"value\":\"SYNCV1\",\"domain\":\"example.com\",\"path\":\"/\","
      "\"secure\":true,\"httpOnly\":true,\"sameSite\":\"lax\"}]";
  U16Arg sa_u(sync_anchor_json);
  CHECK(mb_host_browser_set_cookies(epu.ptr(), 0, sa_u.ptr()) == 1);
  CHECK(!win_cookie_store.has_uncommitted(false, epart));

  g_posted_system.clear();
  int32_t eget = mb_host_browser_get_cookies(epu.ptr(), 0);
  std::string m_eget;
  ULONGLONG t_eget = GetTickCount64();
  bool got_eget = wait_for_msg("\"id\":" + std::to_string(eget), 15000, m_eget);
  printf("  live eph get (%llu ms): %s\n", GetTickCount64() - t_eget, m_eget.c_str());
  CHECK(got_eget && m_eget.find("\"ok\":true") != std::string::npos &&
        m_eget.find("\"ephtok\"") != std::string::npos && m_eget.find("\"sync_on_anchor\"") != std::string::npos &&
        m_eget.find("EPHSEC") == std::string::npos && m_eget.find("SYNCV1") == std::string::npos);

  mb_host_browser_drop_partition(epu.ptr());
  g_posted_system.clear();
  int32_t eget2 = mb_host_browser_get_cookies(epu.ptr(), 0);
  std::string m_eget2;
  CHECK(wait_for_msg("\"id\":" + std::to_string(eget2), 5000, m_eget2) &&
        m_eget2.find("\"ok\":true") != std::string::npos &&
        m_eget2.find("\"cookies\":[]") != std::string::npos);

  // D1b. Ephemeral reopen seed only (no live view, no anchor, uncommitted empty):
  //      0-tab browser_get_cookies MUST restore the reopen seed into a fresh InPrivate anchor and return it!
  {
    std::string epart_seed = "win-e2e-eph-seed-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg eps_u(epart_seed);
    MbWinCookie seed_ck{L"reopen_only", L"RS1", L"example.com", L"/", true, true, 0.0, 2};
    win_cookie_store.record_set(false, epart_seed, true, {seed_ck});
    CHECK(!win_cookie_store.has_uncommitted(false, epart_seed) && win_cookie_store.has_pending(false, epart_seed));

    g_posted_system.clear();
    int32_t sget = mb_host_browser_get_cookies(eps_u.ptr(), 0);
    std::string m_sget;
    ULONGLONG t_sget = GetTickCount64();
    bool got_sget = wait_for_msg("\"id\":" + std::to_string(sget), 15000, m_sget);
    printf("  live eph reopen-seed get (%llu ms): %s\n", GetTickCount64() - t_sget, m_sget.c_str());
    CHECK(got_sget && m_sget.find("\"ok\":true") != std::string::npos &&
          m_sget.find("\"reopen_only\"") != std::string::npos && m_sget.find("RS1") == std::string::npos);
    mb_host_browser_drop_partition(eps_u.ptr());
  }

  // D2. Open live ephemeral view (CompositionController, matching make_web()) -> import via
  //     browser_set_cookies_async -> exercise test_live_downloads -> close -> query still sees cookie -> drop clears.
  {
    std::string epart2 = "win-e2e-eph-live-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg epu2(epart2);
    unsigned gen2 = browser_gen_of(epart2);
    HWND live_hwnd = win_cookie_create_hidden_hwnd();
    CHECK(live_hwnd != NULL);
    ComPtr<ICoreWebView2Environment10> e10;
    ComPtr<ICoreWebView2ControllerOptions> opts;
    CHECK(env != NULL && SUCCEEDED(env.As(&e10)) && SUCCEEDED(e10->CreateCoreWebView2ControllerOptions(&opts)) &&
          SUCCEEDED(opts->put_IsInPrivateModeEnabled(TRUE)) &&
          SUCCEEDED(opts->put_ProfileName(browser_profile(gen2).c_str())));
    struct D2CreateRes {
      bool done = false;
      bool abandoned = false;
      HRESULT hr = E_FAIL;
      ComPtr<ICoreWebView2CompositionController> comp;
      ComPtr<ICoreWebView2Controller> ctrl;
      ComPtr<ICoreWebView2> web;
    };
    auto res = std::make_shared<D2CreateRes>();
    CHECK(SUCCEEDED(e10->CreateCoreWebView2CompositionControllerWithOptions(
        live_hwnd, opts.Get(),
        Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
            [res](HRESULT r, ICoreWebView2CompositionController *c) -> HRESULT {
              if (res->abandoned) {
                if (c) {
                  ComPtr<ICoreWebView2Controller> late_ctrl;
                  if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&late_ctrl))) && late_ctrl) late_ctrl->Close();
                }
                return S_OK;
              }
              res->hr = r;
              if (SUCCEEDED(r) && c) {
                res->comp = c;
                if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&res->ctrl))) && res->ctrl)
                  res->ctrl->get_CoreWebView2(&res->web);
              }
              res->done = true;
              return S_OK;
            }).Get())));
    ULONGLONG dl = GetTickCount64() + 15000;
    while (!res->done && GetTickCount64() < dl) {
      drain_calls_and_messages();
      if (!res->done) wait_for_ui_event(10);
    }
    if (!res->done) res->abandoned = true;
    ComPtr<ICoreWebView2CompositionController> live_comp = res->comp;
    ComPtr<ICoreWebView2Controller> live_ctrl = res->ctrl;
    ComPtr<ICoreWebView2> live_web = res->web;
    printf("  D2 CompCtrl create: done=%d hr=0x%08lx ctrl=%p web=%p\n",
           res->done ? 1 : 0, (unsigned long)res->hr, (void *)live_ctrl.Get(), (void *)live_web.Get());
    CHECK(res->done && live_ctrl != NULL && live_web != NULL);

    // Register a live ephemeral View in `views` so win_cookie_find_live_view() sees it.
    if (live_ctrl && live_web) {
      View *lv = new View();
      lv->vid = 99901;
      lv->kind = 5;
      lv->partition = epart2;
      lv->opts.persistent = 0;
      lv->gen = gen2;
      lv->comp = live_comp;
      lv->web = live_web;
      views[lv->vid] = lv;

      std::string live_seed =
          "[{\"i\":0,\"name\":\"live_eph\",\"value\":\"LIVEV1\",\"domain\":\"example.com\",\"path\":\"/\","
          "\"secure\":true,\"httpOnly\":true,\"sameSite\":\"lax\"}]";
      U16Arg ls_u(live_seed);
      g_posted_system.clear();
      int32_t lset = mb_host_browser_set_cookies_async(epu2.ptr(), 0, 0, ls_u.ptr());
      std::string m_lset;
      CHECK(wait_for_msg("\"id\":" + std::to_string(lset), 20000, m_lset) &&
            m_lset.find("\"ok\":true") != std::string::npos && m_lset.find("\"written\":1") != std::string::npos);

      if (live_web) test_live_downloads(lv);
      // Close the last visible ephemeral view completely.
      mb_host_view_close(lv->vid);
      live_web.Reset();
      live_comp.Reset();
      live_ctrl->Close();
      live_ctrl.Reset();
      DestroyWindow(live_hwnd);
      drain_calls_and_messages();

      // Query after closing the last tab MUST still see "live_eph"!
      g_posted_system.clear();
      int32_t lget = mb_host_browser_get_cookies(epu2.ptr(), 0);
      std::string m_lget;
      ULONGLONG t_lget = GetTickCount64();
      bool got_lget = wait_for_msg("\"id\":" + std::to_string(lget), 15000, m_lget);
      printf("  live eph-after-close get (%llu ms): %s\n", GetTickCount64() - t_lget, m_lget.c_str());
      CHECK(got_lget && m_lget.find("\"ok\":true") != std::string::npos &&
            m_lget.find("\"live_eph\"") != std::string::npos && m_lget.find("LIVEV1") == std::string::npos);

      mb_host_browser_drop_partition(epu2.ptr());
      g_posted_system.clear();
      int32_t lget2 = mb_host_browser_get_cookies(epu2.ptr(), 0);
      std::string m_lget2;
      CHECK(wait_for_msg("\"id\":" + std::to_string(lget2), 5000, m_lget2) &&
            m_lget2.find("\"ok\":true") != std::string::npos &&
            m_lget2.find("\"cookies\":[]") != std::string::npos);
    } else {
      DestroyWindow(live_hwnd);
    }
  }

  // D3. Live unbridged site (`bridged:false`) with sandboxed opaque-origin `<iframe sandbox="allow-scripts" src="/document">`:
  //     ICoreWebView2_22::AddWebResourceRequestedFilterWithRequestSourceKinds must intercept BOTH `/` and `/document`,
  //     window.invarHost must be absent in top and subframe, WebMessageReceived must drop messages on unbridged sites,
  //     and inline JS + button click + canvas draw inside the sandboxed subframe must work end-to-end.
  {
    HWND site_hwnd = win_cookie_create_hidden_hwnd();
    CHECK(site_hwnd != NULL);
    // (an unbridged site's web view is of the production offline environment: OfflineEnvOptions, a folder of its own)
    win_test_env_options = NULL;
    win_test_create_env = NULL;
    ULONGLONG t_uenv = GetTickCount64();
    ensure_unbridged_env();
    ULONGLONG env_dl = GetTickCount64() + 30000;
    while (unbridged_env_state == 1 && GetTickCount64() < env_dl) {
      drain_calls_and_messages();
      wait_for_ui_event(10);
    }
    printf("  live unbridged environment: state %d (%llu ms)\n", unbridged_env_state, GetTickCount64() - t_uenv);
    CHECK(unbridged_env_state == 2 && unbridged_env != NULL);
    struct SiteCreateState {
      bool done = false;
      bool abandoned = false;
      ComPtr<ICoreWebView2Controller> ctrl;
      ComPtr<ICoreWebView2> web;
    };
    auto site_st = std::make_shared<SiteCreateState>();
    CHECK(unbridged_env != NULL && SUCCEEDED(unbridged_env->CreateCoreWebView2Controller(
        site_hwnd,
        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [site_st](HRESULT r, ICoreWebView2Controller *c) -> HRESULT {
              if (site_st->abandoned) {
                if (c) c->Close();
                return S_OK;
              }
              if (SUCCEEDED(r) && c) {
                site_st->ctrl = c;
                c->get_CoreWebView2(&site_st->web);
              }
              site_st->done = true;
              return S_OK;
            }).Get())));
    ULONGLONG dl = GetTickCount64() + 15000;
    while (!site_st->done && GetTickCount64() < dl) {
      drain_calls_and_messages();
      if (!site_st->done) wait_for_ui_event(10);
    }
    if (!site_st->done) site_st->abandoned = true;
    ComPtr<ICoreWebView2Controller> site_ctrl = site_st->ctrl;
    ComPtr<ICoreWebView2> site_web = site_st->web;
    bool site_created = site_st->done;
    CHECK(site_created && site_ctrl != NULL && site_web != NULL);
    if (site_ctrl && site_web) {
      RECT rc = {0, 0, 400, 300};
      site_ctrl->put_Bounds(rc);
      site_ctrl->put_IsVisible(TRUE);
      View *sv = new View();
      sv->vid = 99902;
      sv->kind = 3;
      sv->unbridged = true;
      sv->env = unbridged_env;
      sv->start = L"/";
      sv->ctl = site_ctrl;
      sv->web = site_web;
      views[sv->vid] = sv;

      // Run the exact production WebView2 core initializer (`configure_webview_core`) on this unbridged site:
      // must disable IsWebMessageEnabled, skip init script + WebMessageReceived registration, and install
      // the ICoreWebView2_22 all-source-kinds resource filter.
      configure_webview_core(sv);
      CHECK(sv->web != NULL);  // (its frames watched: on_frame_nav_start)
      CHECK(sv->audio_tok.empty());
      // Each frame navigation and whether the production handler (registered first, by configure_webview_core) let
      // it go: a handler added after it sees its Cancel.
      struct FrameNav {
        std::string to;
        bool cancelled;
        UINT64 id;
      };
      std::vector<FrameNav> frame_navs;
      std::vector<UINT64> frame_navs_over;  // (the ended ones' ids)
      EventRegistrationToken frame_nav_tok = {}, frame_over_tok = {};
      CHECK(SUCCEEDED(site_web->add_FrameNavigationCompleted(
          Callback<ICoreWebView2NavigationCompletedEventHandler>(
              [&frame_navs_over](ICoreWebView2 *, ICoreWebView2NavigationCompletedEventArgs *a) -> HRESULT {
                UINT64 id = 0;
                a->get_NavigationId(&id);
                frame_navs_over.push_back(id);
                return S_OK;
              }).Get(),
          &frame_over_tok)));
      CHECK(SUCCEEDED(site_web->add_FrameNavigationStarting(
          Callback<ICoreWebView2NavigationStartingEventHandler>(
              [&frame_navs](ICoreWebView2 *, ICoreWebView2NavigationStartingEventArgs *a) -> HRESULT {
                LPWSTR uri = NULL;
                BOOL cancel = FALSE;
                a->get_Uri(&uri);
                a->get_Cancel(&cancel);
                UINT64 id = 0;
                a->get_NavigationId(&id);
                frame_navs.push_back({uri ? utf8(uri) : std::string(), cancel != FALSE, id});
                CoTaskMemFree(uri);
                return S_OK;
              }).Get(),
          &frame_nav_tok)));
      ComPtr<ICoreWebView2Settings> site_settings;
      BOOL web_msg_enabled = TRUE;
      CHECK(SUCCEEDED(site_web->get_Settings(&site_settings)) && site_settings != NULL &&
            SUCCEEDED(site_settings->get_IsWebMessageEnabled(&web_msg_enabled)) && web_msg_enabled == FALSE);

      EventRegistrationToken req_tok = {}, frame_tok = {}, nav_tok = {};
      bool saw_shell = false, saw_doc = false;
      // When each step of the page's load happened (0: not yet), and how the top-level navigation ended.
      ULONGLONG t_shell = 0, t_doc = 0, t_sub = 0, t_nav = 0;
      bool nav_done = false, nav_ok = false;
      COREWEBVIEW2_WEB_ERROR_STATUS nav_status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
      ComPtr<ICoreWebView2Frame2> sub_frame;
      bool sub_loaded = false;
      std::shared_ptr<bool> sub_ended;  // whether the frame made last has loaded (an earlier load's has its own)
      std::vector<std::pair<std::string, int>> asked;  // (address, the status the production handler answered, 0: none)
      site_web->add_WebResourceRequested(
          Callback<ICoreWebView2WebResourceRequestedEventHandler>(
              [sv, &saw_shell, &saw_doc, &t_shell, &t_doc, &asked](ICoreWebView2 *, ICoreWebView2WebResourceRequestedEventArgs *a) -> HRESULT {
                on_request(sv, a);
                ComPtr<ICoreWebView2WebResourceRequest> rq;
                ComPtr<ICoreWebView2WebResourceResponse> rs;
                LPWSTR uri = NULL;
                int status = 0;
                if (SUCCEEDED(a->get_Request(&rq)) && rq) rq->get_Uri(&uri);
                if (SUCCEEDED(a->get_Response(&rs)) && rs) rs->get_StatusCode(&status);
                asked.push_back({uri ? utf8(uri) : std::string(), status});
                CoTaskMemFree(uri);
                // Answer the queued request synchronously with the exact two-layer shell & sandboxed HTML game probe.
                for (auto it = sv->reqs.begin(); it != sv->reqs.end(); ) {
                  Req *q = it->second;
                  it = sv->reqs.erase(it);
                  // Parse path from the last sv->said request message
                  auto path_is = [sv](const wchar_t *path) {
                    return !sv->said.empty() && sv->said.back().find(std::wstring(L"\"path\":\"") + path + L"\"") != std::wstring::npos;
                  };
                  if (path_is(L"/open") || path_is(L"/open-document")) {
                    // (the same two with no policy of their own but the sandbox: nothing but the host stops them)
                    static const char kOpen[] = "<!doctype html><iframe sandbox=\"allow-scripts\" src=\"/open-document\"></iframe>";
                    static const char kOpenDoc[] = "<!doctype html><p>open</p>";
                    const char *html = path_is(L"/open") ? kOpen : kOpenDoc;
                    q->headed = true;
                    q->status = 200;
                    q->headers = L"Content-Type: text/html; charset=utf-8";
                    q->data.assign(html, html + strlen(html));
                  } else if (path_is(L"/document")) {
                    if (!saw_doc) t_doc = GetTickCount64();
                    saw_doc = true;
                    static const char kDoc[] =
                        "<!doctype html><html><body>"
                        "<button id=\"start\">Start</button>"
                        "<canvas id=\"c\" width=\"32\" height=\"32\"></canvas>"
                        "<script>"
                        "window.__r = { origin: window.origin, parentBlocked: (function(){ try { void window.parent.document; return false; } catch (e) { return true; } })(), bridge: typeof window.invarHost !== 'undefined', started: false, green: 0 };"
                        "try { if (window.chrome && window.chrome.webview) window.chrome.webview.postMessage('leak'); } catch (e) {}"
                        "document.getElementById('start').addEventListener('click', function() {"
                        "  var ctx = document.getElementById('c').getContext('2d');"
                        "  ctx.fillStyle = '#00ff00'; ctx.fillRect(0, 0, 32, 32);"
                        "  window.__r.started = true;"
                        "  window.__r.green = ctx.getImageData(16, 16, 1, 1).data[1];"
                        "});"
                        "</script></body></html>";
                    q->headed = true;
                    q->status = 200;
                    q->headers =
                        L"Content-Type: text/html; charset=utf-8\r\n"
                        L"Content-Security-Policy: sandbox allow-scripts; default-src 'none'; script-src 'unsafe-inline' 'wasm-unsafe-eval' blob:; style-src 'unsafe-inline' blob:; img-src blob: data:; connect-src 'none'; object-src 'none'; base-uri 'none'; form-action 'none'";
                    q->data.assign(kDoc, kDoc + sizeof(kDoc) - 1);
                  } else {
                    if (!saw_shell) t_shell = GetTickCount64();
                    saw_shell = true;
                    static const char kShell[] =
                        "<!doctype html><html><body style=\"margin:0\"><iframe sandbox=\"allow-scripts\" "
                        "referrerpolicy=\"no-referrer\" src=\"/document\" style=\"width:100%;height:100%;border:0\"></iframe></body></html>";
                    q->headed = true;
                    q->status = 200;
                    q->headers =
                        L"Content-Type: text/html; charset=utf-8\r\n"
                        L"Content-Security-Policy: default-src 'none'; style-src 'unsafe-inline'; frame-src 'self'; object-src 'none'; base-uri 'none'; form-action 'none'";
                    q->data.assign(kShell, kShell + sizeof(kShell) - 1);
                  }
                  finish(sv, q, L"");
                }
                return S_OK;
              }).Get(),
          &req_tok);
      ComPtr<ICoreWebView2_4> w4;
      if (SUCCEEDED(site_web.As(&w4)) && w4) {
        w4->add_FrameCreated(
            Callback<ICoreWebView2FrameCreatedEventHandler>(
                [&sub_frame, &sub_loaded, &t_sub, &sub_ended](ICoreWebView2 *, ICoreWebView2FrameCreatedEventArgs *a) -> HRESULT {
                  ComPtr<ICoreWebView2Frame> f;
                  ComPtr<ICoreWebView2Frame2> f2;
                  if (SUCCEEDED(a->get_Frame(&f)) && f && SUCCEEDED(f.As(&f2)) && f2) {
                    sub_frame = f2;
                    auto ended = std::make_shared<bool>(false);
                    sub_ended = ended;
                    EventRegistrationToken nav_tok = {};
                    f2->add_NavigationCompleted(
                        Callback<ICoreWebView2FrameNavigationCompletedEventHandler>(
                            [&sub_loaded, &t_sub, ended](ICoreWebView2Frame *, ICoreWebView2NavigationCompletedEventArgs *) -> HRESULT {
                              if (!sub_loaded) t_sub = GetTickCount64();
                              sub_loaded = true;
                              *ended = true;
                              return S_OK;
                            }).Get(),
                        &nav_tok);
                  }
                  return S_OK;
                }).Get(),
            &frame_tok);
      }

      site_web->add_NavigationCompleted(
          Callback<ICoreWebView2NavigationCompletedEventHandler>(
              [&nav_done, &nav_ok, &nav_status, &t_nav](ICoreWebView2 *, ICoreWebView2NavigationCompletedEventArgs *a) -> HRESULT {
                BOOL ok = FALSE;
                if (a) {
                  a->get_IsSuccess(&ok);
                  a->get_WebErrorStatus(&nav_status);
                }
                nav_ok = ok != FALSE;
                nav_done = true;
                t_nav = GetTickCount64();
                return S_OK;
              }).Get(),
          &nav_tok);

      std::wstring root_url = std::wstring(kSite) + L"/";
      ULONGLONG t_go = GetTickCount64();
      CHECK(SUCCEEDED(site_web->Navigate(root_url.c_str())));
      // Wait for the page, its sandboxed document and the subframe's load, as long as the load moves: 15 s with no
      // step done gives up, and so does 45 s in all. A top-level navigation that ended in failure ends the wait at once
      // (the page will not come, and its error says why). Each step's time is printed, so a slow runner shows as slow.
      ULONGLONG last_step = t_go, all_dl = t_go + 45000;
      int steps_seen = 0;
      for (;;) {
        int steps = (saw_shell ? 1 : 0) + (saw_doc ? 1 : 0) + (sub_loaded ? 1 : 0);
        ULONGLONG now = GetTickCount64();
        if (steps != steps_seen) {
          steps_seen = steps;
          last_step = now;
        }
        if (steps == 3 || (nav_done && !nav_ok) || now >= all_dl || now - last_step >= 15000) break;
        drain_calls_and_messages();
        wait_for_ui_event(10);
      }
      auto since_go = [t_go](ULONGLONG t) -> long long { return t ? (long long)(t - t_go) : -1; };
      printf("  live unbridged site: saw_shell=%d saw_doc=%d sub_loaded=%d (ms after Navigate: shell %lld, document %lld, "
             "subframe loaded %lld; top navigation %s at %lld ms, web error status %d)\n",
             saw_shell, saw_doc, sub_loaded, since_go(t_shell), since_go(t_doc), since_go(t_sub),
             nav_done ? (nav_ok ? "succeeded" : "failed") : "not finished", since_go(t_nav), (int)nav_status);
      CHECK(saw_shell && saw_doc && sub_loaded);

      // Verify host-side view_tell(1) script is refused on unbridged site.
      U16Arg bad_js("window.__injected=1");
      mb_host_view_tell(sv->vid, 1, bad_js.ptr());
      CHECK(sv->scripts.empty());

      // A probe's result, shared with its completion rather than kept on this stack: the completion may come after
      // the 5 s wait below gave up and this scope ended.
      struct ProbeRun {
        bool done = false;
        std::string out;
      };
      auto probe_done = [](std::shared_ptr<ProbeRun> st) {
        return Callback<ICoreWebView2ExecuteScriptCompletedHandler>([st](HRESULT, LPCWSTR res) -> HRESULT {
          if (res) st->out = utf8(res);
          st->done = true;
          return S_OK;
        });
      };

      // Verify top frame has no invarHost.
      auto top = std::make_shared<ProbeRun>();
      site_web->ExecuteScript(
          L"JSON.stringify({bridge: typeof window.invarHost !== 'undefined', injected: !!window.__injected})",
          probe_done(top).Get());
      dl = GetTickCount64() + 5000;
      while (!top->done && GetTickCount64() < dl) {
        drain_calls_and_messages();
        if (!top->done) wait_for_ui_event(10);
      }
      printf("  live unbridged top probe: %s\n", top->out.c_str());
      CHECK(top->done && top->out.find("\\\"bridge\\\":false") != std::string::npos &&
            top->out.find("\\\"injected\\\":false") != std::string::npos);

      // Click Start and inspect the sandboxed opaque-origin subframe directly.
      if (sub_frame) {
        auto sub = std::make_shared<ProbeRun>();
        sub_frame->ExecuteScript(
            L"(function(){ document.getElementById('start').click(); return JSON.stringify(window.__r); })()",
            probe_done(sub).Get());
        dl = GetTickCount64() + 5000;
        while (!sub->done && GetTickCount64() < dl) {
          drain_calls_and_messages();
          if (!sub->done) wait_for_ui_event(10);
        }
        printf("  live unbridged subframe probe: %s\n", sub->out.c_str());
        CHECK(sub->done && sub->out.find("\\\"origin\\\":\\\"null\\\"") != std::string::npos &&
              sub->out.find("\\\"parentBlocked\\\":true") != std::string::npos &&
              sub->out.find("\\\"bridge\\\":false") != std::string::npos &&
              sub->out.find("\\\"started\\\":true") != std::string::npos &&
              sub->out.find("\\\"green\\\":255") != std::string::npos);
      }

      // The sandboxed document going elsewhere by itself (no CSP stops a frame navigating itself: navigate-to is in no
      // browser): a script's location, a nested frame, a refresh and a fetch toward a loopback listener reach it with
      // no connection, none told to the app (leave); its own blob: and about:blank let go. Each is tried in a document
      // loaded for it, in a page without a policy: the shell's frame-src above puts an error page in the frame for a
      // navigation it forbids (stopped by the host or not), and a script run next may be lost with the document.
      if (sub_frame) {
        // Run `js` in the sandboxed frame and wait until it ran: whether it was run, within 5 s, without an error.
        // (what the completion writes is shared with it, not on this stack: it may come after the wait gave up)
        struct FrameRun {
          bool done = false;
          HRESULT hr = E_FAIL;
        };
        auto frame_run = [&](const std::wstring &js) -> bool {
          auto st = std::make_shared<FrameRun>();
          HRESULT call_hr = sub_frame->ExecuteScript(js.c_str(), Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
                                                                     [st](HRESULT hr, LPCWSTR) -> HRESULT {
                                                                       st->hr = hr;
                                                                       st->done = true;
                                                                       return S_OK;
                                                                     }).Get());
          if (FAILED(call_hr)) return false;
          ULONGLONG until = GetTickCount64() + 5000;
          while (!st->done && GetTickCount64() < until) {
            drain_calls_and_messages();
            wait_for_ui_event(10);
          }
          return st->done && SUCCEEDED(st->hr);
        };
        // Run `js` and wait for its frame navigation to an address starting with `prefix`: whether it was cancelled
        // (-1: none seen in 5 s), its id in `*id`.
        auto frame_go = [&](const std::wstring &js, const std::string &prefix, UINT64 *id = NULL) -> int {
          size_t from = frame_navs.size();
          if (!frame_run(js)) return -1;
          ULONGLONG until = GetTickCount64() + 5000;
          for (;;) {
            for (size_t i = from; i < frame_navs.size(); i++)
              if (frame_navs[i].to.compare(0, prefix.size(), prefix) == 0) {
                if (id) *id = frame_navs[i].id;
                return frame_navs[i].cancelled ? 1 : 0;
              }
            if (GetTickCount64() >= until) return -1;
            drain_calls_and_messages();
            wait_for_ui_event(10);
          }
        };
        auto wait_until = [&](const std::function<bool()> &is) -> bool {
          ULONGLONG until = GetTickCount64() + 5000;
          while (!is()) {
            if (GetTickCount64() >= until) return false;
            drain_calls_and_messages();
            wait_for_ui_event(10);
          }
          return true;
        };
        // Whether `js` in the sandboxed frame is now `want` (JSON).
        auto frame_says = [&](const wchar_t *js, const std::string &want) -> bool {
          auto st = std::make_shared<ProbeRun>();
          if (!sub_frame || FAILED(sub_frame->ExecuteScript(js, probe_done(st).Get()))) return false;
          return wait_until([&] { return st->done; }) && st->out == want;
        };
        // The page loaded again without its policies, a new sandboxed document in its frame.
        auto frame_fresh = [&]() -> bool {
          sub_frame.Reset();
          sub_ended.reset();
          return SUCCEEDED(site_web->Navigate((std::wstring(kSite) + L"/open").c_str())) &&
                 wait_until([&] { return sub_frame && sub_ended && *sub_ended; }) &&
                 frame_says(L"document.body.textContent", "\"open\"");
        };
        size_t said_before = sv->said.size();
        WSADATA wsa;
        CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
        SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        CHECK(ls != INVALID_SOCKET);
        sockaddr_in la = {};
        la.sin_family = AF_INET;
        la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        la.sin_port = 0;
        int la_len = (int)sizeof la;
        u_long nonblocking = 1;
        bool listening = ls != INVALID_SOCKET && bind(ls, (sockaddr *)&la, sizeof la) == 0 &&
                         getsockname(ls, (sockaddr *)&la, &la_len) == 0 && listen(ls, 8) == 0 &&
                         ioctlsocket(ls, FIONBIO, &nonblocking) == 0;
        CHECK(listening);
        int connections = 0;
        auto take_connections = [&]() {
          for (;;) {
            SOCKET c = accept(ls, NULL, NULL);
            if (c == INVALID_SOCKET) break;
            connections++;
            // (what came, to say where it came from: a short wait for its first bytes)
            char got[512];
            int n = -1;
            for (int tries = 0; tries < 50 && n < 0; tries++) {
              n = recv(c, got, (int)sizeof got - 1, 0);
              if (n < 0 && WSAGetLastError() == WSAEWOULDBLOCK) Sleep(10);
              else break;
            }
            if (n > 0) {
              got[n] = 0;
              for (int k = 0; k < n; k++)
                if (got[k] == '\r' || got[k] == '\n') got[k] = ' ';
            }
            printf("  live unbridged loopback connection %d: %s\n", connections, n > 0 ? got : "(nothing sent)");
            closesocket(c);
          }
        };
        if (listening) {
          std::wstring base = L"http://127.0.0.1:" + std::to_wstring(ntohs(la.sin_port));
          std::string base8 = utf8(base.c_str());
          // A navigation tried by `js`: started, stopped by the host, and at its end.
          auto stopped_nav = [&](const char *what, const std::wstring &js, const std::string &to) {
            CHECK(frame_fresh());
            UINT64 id = 0;
            int cancelled = frame_go(js, to, &id);
            bool over = cancelled >= 0 && wait_until([&] {
              return std::find(frame_navs_over.begin(), frame_navs_over.end(), id) != frame_navs_over.end();
            });
            take_connections();
            printf("  live unbridged %s: %s, %s, %d connections\n", what,
                   cancelled < 0 ? "NEVER STARTED" : cancelled ? "stopped" : "LET GO", over ? "over" : "NOT OVER", connections);
            CHECK(cancelled == 1);
            CHECK(over);
            CHECK(connections == 0);
          };
          stopped_nav("script's navigation", L"location.href='" + base + L"/script'", base8 + "/script");
          stopped_nav("nested frame",
                      L"var f=document.createElement('iframe');f.src='" + base + L"/nested';document.body.appendChild(f);",
                      base8 + "/nested");
          stopped_nav("refresh",
                      L"var m=document.createElement('meta');m.httpEquiv='refresh';m.content='0;url=" + base +
                          L"/meta';document.head.appendChild(m);",
                      base8 + "/meta");
          // A fetch: asked of the host, refused by it, and the page told so.
          CHECK(frame_fresh());
          CHECK(frame_run(L"fetch('" + base + L"/fetch',{mode:'no-cors'}).then(function(){window.__fetch='open'},"
                          L"function(){window.__fetch='failed'});"));
          bool fetch_over = wait_until([&] {
            return frame_says(L"window.__fetch", "\"open\"") || frame_says(L"window.__fetch", "\"failed\"");
          });
          int fetch_status = -1;
          for (const auto &q : asked)
            if (q.first == base8 + "/fetch") fetch_status = q.second;
          take_connections();
          printf("  live unbridged fetch: %s (%d), %s, %d connections\n", fetch_status < 0 ? "NEVER ASKED" : fetch_status ? "answered by the host" : "LET GO",
                 fetch_status, fetch_over ? "over" : "NOT OVER", connections);
          CHECK(fetch_status == 403);
          CHECK(fetch_over);
          // (and none late: a loopback connection takes well under a second)
          ULONGLONG until = GetTickCount64() + 1500;
          while (GetTickCount64() < until) {
            take_connections();
            drain_calls_and_messages();
            wait_for_ui_event(10);
          }
          take_connections();
          printf("  live unbridged loopback connections: %d\n", connections);
          CHECK(connections == 0);
        }
        if (ls != INVALID_SOCKET) closesocket(ls);
        WSACleanup();
        // its own blob:, then about:blank, both let go
        CHECK(frame_fresh());
        int blob = frame_go(L"location.href=URL.createObjectURL(new Blob(['<p>b</p>'],{type:'text/html'}))", "blob:");
        printf("  live unbridged frame navigations: %zu seen, blob %s\n", frame_navs.size(),
               blob < 0 ? "not seen" : blob ? "cancelled" : "let go");
        CHECK(blob == 0);
        CHECK(frame_go(L"location.href='about:blank'", "about:blank") == 0);
        bool told = false;
        for (size_t i = said_before; i < sv->said.size(); i++)
          if (sv->said[i].find(L"\"leave\"") != std::wstring::npos) told = true;
        CHECK(!told);
      }
      site_web->remove_FrameNavigationStarting(frame_nav_tok);
      site_web->remove_FrameNavigationCompleted(frame_over_tok);

      // Verify zero leaked "said" messages arrived at the host.
      bool saw_said = false;
      for (const auto &m : sv->said)
        if (m.find(L"\"said\"") != std::wstring::npos) saw_said = true;
      CHECK(!saw_said);

      views.erase(sv->vid);
      sv->web.Reset();
      sv->ctl.Reset();
      delete sv;
      site_web->remove_NavigationCompleted(nav_tok);
      site_web.Reset();
      site_ctrl->Close();
      site_ctrl.Reset();
    }
    if (site_hwnd) DestroyWindow(site_hwnd);
    drain_calls_and_messages();
  }

  // E. Cleanup persistent test partition.
  mb_host_browser_drop_partition(ppu.ptr());
  ULONGLONG clean_dl = GetTickCount64() + 1000;
  while (GetTickCount64() < clean_dl) {
    drain_calls_and_messages();
    if (kept_envs.find(ppart) == kept_envs.end() && kept_deleting.empty()) break;
    wait_for_ui_event(25);
  }
  drain_calls_and_messages();
}

// ---- Part 3: a native view's solid backing, on DirectComposition doubles ----
// Its visuals, clips, transforms and surfaces are doubles that keep what they were told; the one pixel of its backing
// is drawn by win_views.cpp's own code with a real D3D11 context (WARP: no GPU) into a real texture at the offset the
// surface's BeginDraw gives, as a surface in an atlas does, and read back.

struct FakeUnk {
  ULONG rc = 1;
};
#define FAKE_IUNKNOWN(T)                                                                     \
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **p) override {                 \
    if (!p) return E_POINTER;                                                                \
    if (riid == __uuidof(IUnknown)) {                                                         \
      *p = static_cast<IUnknown *>(this);                                                    \
      AddRef();                                                                              \
      return S_OK;                                                                           \
    }                                                                                        \
    *p = NULL;                                                                               \
    return E_NOINTERFACE;                                                                    \
  }                                                                                          \
  ULONG STDMETHODCALLTYPE AddRef(void) override { return ++u.rc; }                           \
  ULONG STDMETHODCALLTYPE Release(void) override { return u.rc ? --u.rc : 0; } /* kept: g_fakes frees */

static IDCompositionDevice *fake_visual_real_dcomp(void) {
  static bool tried = false;
  static IDCompositionDevice *dc = NULL;
  if (!tried) {
    tried = true;
    HMODULE mod = LoadLibraryW(L"dcomp.dll");
    if (mod) {
      typedef HRESULT(WINAPI * DCompCreateFn)(IDXGIDevice *, REFIID, void **);
      auto create = (DCompCreateFn)(void *)GetProcAddress(mod, "DCompositionCreateDevice");
      if (create && (FAILED(create(NULL, __uuidof(IDCompositionDevice), (void **)&dc)) || !dc)) {
        HMODULE d3d_mod = LoadLibraryW(L"d3d11.dll");
        if (d3d_mod) {
          typedef HRESULT(WINAPI * D3DCreateFn)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT,
                                                const D3D_FEATURE_LEVEL *, UINT, UINT, ID3D11Device **,
                                                D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
          auto d3d_create = (D3DCreateFn)(void *)GetProcAddress(d3d_mod, "D3D11CreateDevice");
          ComPtr<ID3D11Device> dev;
          ComPtr<IDXGIDevice> dxgi;
          if (d3d_create &&
              SUCCEEDED(d3d_create(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                                   D3D11_SDK_VERSION, &dev, NULL, NULL)) &&
              dev && SUCCEEDED(dev.As(&dxgi)) && dxgi) {
            create(dxgi.Get(), __uuidof(IDCompositionDevice), (void **)&dc);
          }
        }
      }
    }
  }
  return dc;
}

class FakeVisual : public IDCompositionVisual {
 public:
  FakeUnk u;
  ComPtr<IDCompositionVisual> real_vis;
  bool reject_add = false;
  float ox = 0, oy = 0;
  bool has_rect = false;
  D2D_RECT_F rect = {0, 0, 0, 0};
  IDCompositionClip *clip = NULL;
  IUnknown *content = NULL;
  IDCompositionTransform *xf = NULL;
  int interp = -1;
  std::vector<IDCompositionVisual *> kids;  // the lowest first
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **p) override {
    if (!p) return E_POINTER;
    if (riid == IID_IUnknown) {
      *p = static_cast<IUnknown *>(this);
      AddRef();
      return S_OK;
    }
    if (!real_vis) {
      if (IDCompositionDevice *dc = fake_visual_real_dcomp()) dc->CreateVisual(&real_vis);
    }
    if (real_vis) return real_vis->QueryInterface(riid, p);
    *p = NULL;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef(void) override { return ++u.rc; }
  ULONG STDMETHODCALLTYPE Release(void) override { return u.rc ? --u.rc : 0; } /* kept: g_fakes frees */
  HRESULT STDMETHODCALLTYPE SetOffsetX(float x) override { ox = x; return S_OK; }
  HRESULT STDMETHODCALLTYPE SetOffsetX(IDCompositionAnimation *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetOffsetY(float y) override { oy = y; return S_OK; }
  HRESULT STDMETHODCALLTYPE SetOffsetY(IDCompositionAnimation *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetTransform(const D2D_MATRIX_3X2_F &) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetTransform(IDCompositionTransform *t) override { xf = t; return S_OK; }
  HRESULT STDMETHODCALLTYPE SetTransformParent(IDCompositionVisual *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetEffect(IDCompositionEffect *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE m) override {
    interp = (int)m;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetBorderMode(DCOMPOSITION_BORDER_MODE) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE SetClip(const D2D_RECT_F &r) override {
    has_rect = true, rect = r, clip = NULL;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetClip(IDCompositionClip *c) override {
    has_rect = false, clip = c;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetContent(IUnknown *c) override { content = c; return S_OK; }
  // (no reference visual: insertAbove TRUE puts it under all the others, FALSE over them; else over or under it)
  HRESULT STDMETHODCALLTYPE AddVisual(IDCompositionVisual *v, BOOL above, IDCompositionVisual *ref) override {
    if (reject_add) return E_FAIL;
    if (!v || std::find(kids.begin(), kids.end(), v) != kids.end()) return E_INVALIDARG;
    if (!ref) {
      if (above) kids.insert(kids.begin(), v);
      else kids.push_back(v);
      return S_OK;
    }
    auto it = std::find(kids.begin(), kids.end(), ref);
    if (it == kids.end()) return E_INVALIDARG;
    kids.insert(above ? it + 1 : it, v);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RemoveVisual(IDCompositionVisual *v) override {
    auto it = std::find(kids.begin(), kids.end(), v);
    if (it == kids.end()) return E_INVALIDARG;
    kids.erase(it);
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE RemoveAllVisuals(void) override {
    kids.clear();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SetCompositeMode(DCOMPOSITION_COMPOSITE_MODE) override { return S_OK; }
};

class FakeScale : public IDCompositionScaleTransform {
 public:
  FakeUnk u;
  float sx = -1, sy = -1, cx = -1, cy = -1;
  FAKE_IUNKNOWN(FakeScale)
  HRESULT STDMETHODCALLTYPE SetScaleX(float v) override { sx = v; return S_OK; }
  HRESULT STDMETHODCALLTYPE SetScaleX(IDCompositionAnimation *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetScaleY(float v) override { sy = v; return S_OK; }
  HRESULT STDMETHODCALLTYPE SetScaleY(IDCompositionAnimation *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetCenterX(float v) override { cx = v; return S_OK; }
  HRESULT STDMETHODCALLTYPE SetCenterX(IDCompositionAnimation *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SetCenterY(float v) override { cy = v; return S_OK; }
  HRESULT STDMETHODCALLTYPE SetCenterY(IDCompositionAnimation *) override { return E_NOTIMPL; }
};

#define FAKE_CLIP_SET(name, field)                                                     \
  HRESULT STDMETHODCALLTYPE name(float v) override { field = v; return S_OK; }         \
  HRESULT STDMETHODCALLTYPE name(IDCompositionAnimation *) override { return E_NOTIMPL; }
class FakeRectClip : public IDCompositionRectangleClip {
 public:
  FakeUnk u;
  float l = -1, t = -1, r = -1, b = -1, tlx = -1, tly = -1, trx = -1, try_ = -1, blx = -1, bly = -1, brx = -1, bry = -1;
  FAKE_IUNKNOWN(FakeRectClip)
  FAKE_CLIP_SET(SetLeft, l)
  FAKE_CLIP_SET(SetTop, t)
  FAKE_CLIP_SET(SetRight, r)
  FAKE_CLIP_SET(SetBottom, b)
  FAKE_CLIP_SET(SetTopLeftRadiusX, tlx)
  FAKE_CLIP_SET(SetTopLeftRadiusY, tly)
  FAKE_CLIP_SET(SetTopRightRadiusX, trx)
  FAKE_CLIP_SET(SetTopRightRadiusY, try_)
  FAKE_CLIP_SET(SetBottomLeftRadiusX, blx)
  FAKE_CLIP_SET(SetBottomLeftRadiusY, bly)
  FAKE_CLIP_SET(SetBottomRightRadiusX, brx)
  FAKE_CLIP_SET(SetBottomRightRadiusY, bry)
};

static ID3D11Device *g_bg_dev;
static ID3D11DeviceContext *g_bg_ctx;
static POINT g_bg_next_off = {37, 11};  // where the next surface's pixels are in its texture (its atlas)
static int g_bg_begins, g_bg_ends, g_bg_held_over_end;

class FakeSurface : public IDCompositionSurface {
 public:
  FakeUnk u;
  UINT w = 0, h = 0;
  DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
  DXGI_ALPHA_MODE alpha = DXGI_ALPHA_MODE_UNSPECIFIED;
  POINT off = {0, 0};
  ComPtr<ID3D11Texture2D> tex;  // its atlas: 64x32, all 0 but where it is drawn
  bool drawing = false;
  FAKE_IUNKNOWN(FakeSurface)
  HRESULT STDMETHODCALLTYPE BeginDraw(const RECT *, REFIID riid, void **obj, POINT *o) override {
    if (!obj || !o || drawing || !tex || riid != __uuidof(ID3D11Texture2D)) return E_INVALIDARG;
    g_bg_begins++;
    drawing = true;
    *o = off;
    tex.Get()->AddRef();
    *obj = tex.Get();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE EndDraw(void) override {
    if (!drawing) return E_FAIL;
    drawing = false;
    g_bg_ends++;
    // (the texture BeginDraw gave let go of before EndDraw: only this surface's reference to it left)
    tex.Get()->AddRef();
    if (tex.Get()->Release() != 1) g_bg_held_over_end++;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE SuspendDraw(void) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE ResumeDraw(void) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Scroll(const RECT *, const RECT *, int, int) override { return E_NOTIMPL; }
};

static std::vector<FakeVisual *> g_fake_visuals;
static std::vector<FakeScale *> g_fake_scales;
static std::vector<FakeRectClip *> g_fake_clips;
static std::vector<FakeSurface *> g_fake_surfaces;

class FakeDComp : public IDCompositionDevice {
 public:
  FakeUnk u;
  bool reject_create = false;
  FAKE_IUNKNOWN(FakeDComp)
  HRESULT STDMETHODCALLTYPE Commit(void) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE WaitForCommitCompletion(void) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE GetFrameStatistics(DCOMPOSITION_FRAME_STATISTICS *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateTargetForHwnd(HWND, BOOL, IDCompositionTarget **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateVisual(IDCompositionVisual **out) override {
    if (reject_create) return E_FAIL;
    FakeVisual *v = new FakeVisual;
    g_fake_visuals.push_back(v);
    *out = v;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateSurface(UINT w, UINT h, DXGI_FORMAT f, DXGI_ALPHA_MODE a,
                                          IDCompositionSurface **out) override {
    if (!g_bg_dev) return E_FAIL;
    FakeSurface *s = new FakeSurface;
    g_fake_surfaces.push_back(s);
    s->w = w, s->h = h, s->fmt = f, s->alpha = a, s->off = g_bg_next_off;
    D3D11_TEXTURE2D_DESC d = {};
    d.Width = 64, d.Height = 32, d.MipLevels = 1, d.ArraySize = 1, d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    d.SampleDesc.Count = 1, d.Usage = D3D11_USAGE_DEFAULT, d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<uint32_t> zero(64 * 32, 0);
    D3D11_SUBRESOURCE_DATA init = {zero.data(), 64 * 4, 0};
    if (FAILED(g_bg_dev->CreateTexture2D(&d, &init, &s->tex))) return E_FAIL;
    *out = s;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateVirtualSurface(UINT, UINT, DXGI_FORMAT, DXGI_ALPHA_MODE,
                                                 IDCompositionVirtualSurface **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateSurfaceFromHandle(HANDLE, IUnknown **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateSurfaceFromHwnd(HWND, IUnknown **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateTranslateTransform(IDCompositionTranslateTransform **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateScaleTransform(IDCompositionScaleTransform **out) override {
    FakeScale *s = new FakeScale;
    g_fake_scales.push_back(s);
    *out = s;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateRotateTransform(IDCompositionRotateTransform **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateSkewTransform(IDCompositionSkewTransform **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateMatrixTransform(IDCompositionMatrixTransform **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateTransformGroup(IDCompositionTransform **, UINT, IDCompositionTransform **) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE CreateTranslateTransform3D(IDCompositionTranslateTransform3D **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateScaleTransform3D(IDCompositionScaleTransform3D **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateRotateTransform3D(IDCompositionRotateTransform3D **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateMatrixTransform3D(IDCompositionMatrixTransform3D **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateTransform3DGroup(IDCompositionTransform3D **, UINT,
                                                   IDCompositionTransform3D **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateEffectGroup(IDCompositionEffectGroup **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateRectangleClip(IDCompositionRectangleClip **out) override {
    FakeRectClip *c = new FakeRectClip;
    g_fake_clips.push_back(c);
    *out = c;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateAnimation(IDCompositionAnimation **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CheckDeviceState(BOOL *ok) override {
    if (ok) *ok = TRUE;
    return S_OK;
  }
};

// The pixel at (x, y) of a surface's texture (0xAARRGGBB as BGRA in memory), read back from the device.
static uint32_t bg_pixel(FakeSurface *s, int x, int y) {
  if (!s || !s->tex) return 0xDEADBEEFu;
  D3D11_TEXTURE2D_DESC d;
  s->tex->GetDesc(&d);
  d.Usage = D3D11_USAGE_STAGING, d.BindFlags = 0, d.CPUAccessFlags = D3D11_CPU_ACCESS_READ, d.MiscFlags = 0;
  ComPtr<ID3D11Texture2D> st;
  if (FAILED(g_bg_dev->CreateTexture2D(&d, NULL, &st))) return 0xDEADBEEFu;
  g_bg_ctx->CopyResource(st.Get(), s->tex.Get());
  D3D11_MAPPED_SUBRESOURCE m;
  if (FAILED(g_bg_ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m))) return 0xDEADBEEFu;
  uint32_t px = *(const uint32_t *)((const uint8_t *)m.pData + (size_t)y * m.RowPitch + (size_t)x * 4);
  g_bg_ctx->Unmap(st.Get(), 0);
  return px;
}

static FakeVisual *fv(const ComPtr<IDCompositionVisual> &p) { return static_cast<FakeVisual *>(p.Get()); }
static FakeSurface *bg_surface_of(View *v) {
  return v && v->bg_vis ? static_cast<FakeSurface *>(fv(v->bg_vis)->content) : NULL;
}
static bool kid_of(FakeVisual *parent, const ComPtr<IDCompositionVisual> &k) {
  return parent && k && std::find(parent->kids.begin(), parent->kids.end(), k.Get()) != parent->kids.end();
}
static int kid_at(FakeVisual *parent, const ComPtr<IDCompositionVisual> &k) {
  auto it = std::find(parent->kids.begin(), parent->kids.end(), k.Get());
  return it == parent->kids.end() ? -1 : (int)(it - parent->kids.begin());
}

// Its visuals as it opens, before any web view is made: its box among the window's, in it its backing (a holder over
// one stretched pixel) and over that its content, its pixel `want` (0: none, nothing drawn).
static void check_backing(FakeVisual *root, View *v, uint32_t want, const char *label) {
  printf("win_views_cookie_test: backing %s\n", label);
  CHECK(v != NULL);
  if (!v) return;
  CHECK(!v->ctl && !v->comp && !v->web);
  CHECK(v->box && v->bg_holder && v->bg_vis && v->content);
  if (!v->box || !v->bg_holder || !v->bg_vis || !v->content) return;
  CHECK(kid_of(root, v->box));
  FakeVisual *box = fv(v->box), *holder = fv(v->bg_holder), *bg = fv(v->bg_vis);
  CHECK(box->kids.size() == 2);
  CHECK(kid_at(box, v->bg_holder) == 0 && kid_at(box, v->content) == 1);  // its content over its backing
  CHECK(holder->kids.size() == 1 && kid_of(holder, v->bg_vis));
  CHECK(box->has_rect && box->rect.right == 0 && box->rect.bottom == 0);  // hidden till placed
  CHECK(bg->interp == (int)DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
  FakeSurface *s = bg_surface_of(v);
  if (!want) {
    CHECK(s == NULL && !v->bg_surf && !v->bg_has_surf);
    return;
  }
  CHECK(s != NULL && v->bg_has_surf && v->bg_surf.Get() == s);
  if (!s) return;
  CHECK(s->w == 1 && s->h == 1 && s->fmt == DXGI_FORMAT_B8G8R8A8_UNORM && s->alpha == DXGI_ALPHA_MODE_PREMULTIPLIED);
  CHECK(!s->drawing);
  CHECK(bg_pixel(s, s->off.x, s->off.y) == want);
  CHECK(bg_pixel(s, 0, 0) == 0);  // nothing drawn but at its offset in its atlas
  CHECK(bg_pixel(s, s->off.x + 1, s->off.y) == 0);
}

// A player on its own thread, given no media.
static View *open_player(void) {
  View *v = new View;
  v->vid = ++next_vid;
  v->kind = v->wid = 1;
  CHECK(win_player_init(v, L"video/mp4"));
  views[v->vid] = v;
  stack(v);
  return v;
}

// What its player says to all it was told by now has come.
static void hear_player(View *v) {
  HANDLE done = CreateEventW(NULL, TRUE, FALSE, NULL);
  v->player->link->send([](View *) {});
  v->player->link->send([done](View *) { SetEvent(done); });
  CHECK(WaitForSingleObject(done, 10000) == WAIT_OBJECT_0);
  CloseHandle(done);
  drain_calls_and_messages();
}

// No decoder or swap chain: only the backing can fill the hole before the first picture.
static void test_media_backing(int kind) {
  FakeVisual side;
  g_stub_wid = 1;
  g_side_under = &side;
  g_stub_device = g_bg_dev;
  View *v;
  if (kind == 1) {
    v = open_player();
  } else {
    U16Arg sid("7");
    v = find(mb_host_view_open(4, sid.ptr()));
  }
  check_backing(&side, v, 0xFF000000u, kind == 1 ? "video before first frame" : "stream before first frame");
  if (v) {
    int vid = v->vid;
    auto check_placed = [&] {
      CHECK(v->box && v->bg_holder && v->bg_vis && v->content && v->bg_has_surf);
      if (!v->box || !v->bg_holder || !v->bg_vis || !v->content) return;
      FakeVisual *box = fv(v->box), *holder = fv(v->bg_holder), *content = fv(v->content);
      CHECK(kid_of(&side, v->box) && kid_at(box, v->bg_holder) == 0 && kid_at(box, v->content) == 1);
      CHECK(box->ox == 3 && box->oy == 6 && box->rect.right == 480 && box->rect.bottom == 270);
      CHECK(holder->ox == -3 && holder->oy == -6 && holder->ox == content->ox && holder->oy == content->oy);
      FakeScale *sc = static_cast<FakeScale *>(v->bg_scale.Get());
      CHECK(sc && sc->sx == 489 && sc->sy == 282 && fv(v->bg_vis)->xf == sc);
      FakeRectClip *rc = static_cast<FakeRectClip *>(v->round.Get());
      CHECK(rc && rc->tlx == 12 && rc->bry == 6 && holder->clip == rc && content->clip == rc);
      FakeSurface *s = bg_surface_of(v);
      CHECK(s && bg_pixel(s, s->off.x, s->off.y) == 0xFF000000u);
      if (kind == 1) {
        CHECK(kid_of(content, v->player->pic) && !fv(v->player->pic)->content);
      } else {
        CHECK(g_stream_content == v->content.Get() && g_stream_w == 489 && g_stream_h == 282 && g_stream_scale == 1.5);
      }
    };
    mb_host_view_place(vid, 0, 0, 326, 188, 2, 4, 322, 184, 8, 6, 4, 2, 1);
    check_placed();
    g_stub_wid = 0;
    mb_views_device_lost();
    CHECK(side.kids.empty() && !v->box && !v->content && !v->bg_vis && !v->bg_holder && !v->bg_scale &&
          !v->bg_surf && !v->round && !v->bg_has_surf && !g_stream_content);
    g_stream_w = g_stream_h = g_stream_scale = 0;
    int commits = g_commits;
    mb_views_device_restored();
    CHECK(g_commits > commits);
    check_placed();
    g_stub_wid = 1;
    FakeVisual *box = fv(v->box), *holder = fv(v->bg_holder), *bg = fv(v->bg_vis);
    FakeSurface *surf = bg_surface_of(v);
    mb_host_view_place(vid, 0, 0, 326, 188, 2, 4, 322, 184, 0, 0, 0, 0, 0);
    CHECK(box && box->has_rect && box->rect.right == 0 && box->rect.bottom == 0);
    mb_host_view_close(vid);
    CHECK(!find(vid) && side.kids.empty() && !g_stream_content);
    CHECK(box && !box->u.rc && holder && !holder->u.rc && bg && !bg->u.rc && surf && !surf->u.rc);
  }
  g_stub_wid = 0;
  g_side_under = NULL;
  g_stub_device = NULL;
}

// Rebuild the secondary window's player while the first window is current.
// Only its layer is needed here. The device used by the removal check is real WARP.
static void test_player_layers(FakeDComp &dcomp) {
  FakeVisual side;
  g_stub_device = g_bg_dev;
  for (int path = 0; path < 4; ++path) {
    g_stub_wid = 1;
    g_side_under = &side;
    View *v = open_player();
    WinPlayer *p = v->player;
    p->link->send([](View *own) { own->ready = 1; });
    hear_player(v);
    CHECK(v->ready);
    mb_host_view_place(v->vid, 0, 0, 326, 188, 2, 4, 322, 184, 0, 0, 0, 0, 1);
    CHECK(p->visible && v->raster == 1.5 && kid_of(&side, v->box));
    g_stub_wid = 0;
    int commits = g_frame_commits;
    auto placed = [&] {
      FakeVisual *box = fv(v->box);
      return box && kid_of(&side, v->box) && box->has_rect && box->ox == 3 && box->oy == 6 &&
             box->rect.right == 480 && box->rect.bottom == 270 && p->place_w == 489 && p->place_h == 282;
    };
    mb_views_device_lost();
    CHECK(!v->box && !p->pic && side.kids.empty());
    mb_views_device_restored();
    hear_player(v);
    CHECK(placed() && p->pic && !v->failed && g_frame_commits == commits);

    mb_views_device_lost();
    g_side_under = NULL;
    g_side_retrying = 1;
    mb_views_device_restored();
    size_t visuals = g_fake_visuals.size();
    mb_views_waiting();
    hear_player(v);
    CHECK(p->layer_waiting && !v->failed && !v->box && g_fake_visuals.size() == visuals);
    g_side_retrying = 0;
    g_stub_device = NULL;
    mb_views_waiting();
    hear_player(v);
    CHECK(p->layer_waiting && !v->failed);
    g_stub_device = g_bg_dev;
    if (path != 1) g_side_under = &side;
    dcomp.reject_create = path == 2;
    side.reject_add = path == 3;
    mb_views_waiting();
    mb_host_view_tell(v->vid, 5, NULL);  // raised before its player has said a thing
    hear_player(v);
    CHECK(!p->layer_waiting && g_frame_commits == commits);
    if (path == 0) {
      CHECK(placed() && p->pic && !v->failed && !p->want_play);
    } else {
      // Retry ended without a parent, CreateVisual failed, or AddVisual failed.
      CHECK(v->failed && win_player_state(v) == -1 && p->layer_failed && side.kids.empty());
    }
    dcomp.reject_create = side.reject_add = false;
    mb_host_view_close(v->vid);
    CHECK(side.kids.empty());
  }
  g_side_under = NULL;
  g_stub_device = NULL;
}

static void test_native_view_backing(void) {
  D3D_FEATURE_LEVEL fl;
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_bg_dev, &fl,
                                 &g_bg_ctx);
  CHECK(SUCCEEDED(hr) && g_bg_dev && g_bg_ctx);
  if (FAILED(hr) || !g_bg_dev || !g_bg_ctx) return;
  FakeDComp dcomp;
  FakeVisual *root = new FakeVisual;  // the window's views' visual
  g_fake_visuals.push_back(root);
  int saved_env_state = env_state, saved_runtime = runtime;
  // (a runtime there and its environment being made: views open, none of them made, nothing live asked)
  runtime = 1;
  env_state = 1;
  g_stub_dcomp = &dcomp;
  g_stub_ctx = g_bg_ctx;
  g_stub_under = static_cast<IDCompositionVisual *>(root);
  g_bg_begins = g_bg_ends = g_bg_held_over_end = 0;

  // 1. Made as each opens, drawn in the colour its page shows before it draws.
  U16Arg a_white("https://example.com/");
  int v_white = mb_host_view_open(5, a_white.ptr());
  check_backing(root, find(v_white), 0xFFFFFFFFu, "browser default (white)");
  U16Arg a_dark("https://example.com/\n{\"bg\":505290495}");  // 0x1E1E1EFF
  g_bg_next_off = POINT{5, 20};
  int v_dark = mb_host_view_open(5, a_dark.ptr());
  check_backing(root, find(v_dark), 0xFF1E1E1Eu, "browser dark");
  U16Arg a_half("https://example.com/\n{\"bg\":862361984}");  // 0x33669980: WebView2 takes any alpha as all
  int v_half = mb_host_view_open(5, a_half.ptr());
  check_backing(root, find(v_half), 0xFF336699u, "browser partly transparent (drawn opaque)");
  U16Arg a_clear("https://example.com/\n{\"bg\":0}");
  int v_clear = mb_host_view_open(5, a_clear.ptr());
  check_backing(root, find(v_clear), 0, "browser transparent");
  U16Arg a_page("<p>hi</p>");
  int v_page = mb_host_view_open(2, a_page.ptr());
  check_backing(root, find(v_page), 0xFFFFFFFFu, "page (white)");
  CHECK(g_bg_begins == 4 && g_bg_ends == 4 && g_bg_held_over_end == 0);
  // (stacked as opened: each over the ones before it)
  {
    View *w = find(v_white), *p = find(v_page);
    CHECK(w && p && kid_at(root, w->box) < kid_at(root, p->box));
    CHECK(root->kids.size() == 5);
  }

  // 2. Placed with no web view made: its box at the clip, its backing at its rect, its corners round on both.
  View *v = find(v_dark);
  if (v) {
    int frames = g_frame_commits, begins = g_bg_begins;
    mb_host_view_place(v_dark, 10.25, 20, 300, 200, 5, 6, 500, 400, 8, 8, 8, 8, 1);
    FakeVisual *box = fv(v->box), *holder = fv(v->bg_holder), *bg = fv(v->bg_vis), *content = fv(v->content);
    CHECK(g_frame_commits == frames + 1);
    CHECK(box->ox == 5 && box->oy == 6);
    CHECK(box->has_rect && box->rect.left == 0 && box->rect.top == 0 && box->rect.right == 495 &&
          box->rect.bottom == 394);
    CHECK(content->ox == 5 && content->oy == 14);
    CHECK(holder->ox == content->ox && holder->oy == content->oy);
    FakeScale *sc = static_cast<FakeScale *>(v->bg_scale.Get());
    CHECK(sc != NULL && bg->xf == static_cast<IDCompositionTransform *>(sc));
    if (sc) CHECK(sc->sx == 300 && sc->sy == 200 && sc->cx == 0 && sc->cy == 0);
    FakeRectClip *rc = static_cast<FakeRectClip *>(v->round.Get());
    CHECK(rc != NULL);
    CHECK(content->clip == static_cast<IDCompositionClip *>(rc) && holder->clip == static_cast<IDCompositionClip *>(rc));
    CHECK(bg->clip == NULL);  // (the clip on the holder, never on the scaled pixel)
    if (rc) CHECK(rc->l == 0 && rc->t == 0 && rc->r == 300 && rc->b == 200 && rc->tlx == 8 && rc->bry == 8);
    CHECK(g_bg_begins == begins);  // its colour as it was: not drawn again
    // resized: its pixel stretched to the new rect, not drawn again
    mb_host_view_place(v_dark, 10.25, 20, 400, 250, 5, 6, 500, 400, 8, 8, 8, 8, 1);
    if (sc) CHECK(sc->sx == 400 && sc->sy == 250);
    if (rc) CHECK(rc->r == 400 && rc->b == 250);
    CHECK(g_bg_begins == begins);
    // corners square again: no clip on either
    mb_host_view_place(v_dark, 10.25, 20, 400, 250, 5, 6, 500, 400, 0, 0, 0, 0, 1);
    CHECK(!v->round && content->clip == NULL && holder->clip == NULL && !holder->has_rect);
    // hidden: an empty clip on its box
    mb_host_view_place(v_dark, 10.25, 20, 400, 250, 5, 6, 500, 400, 0, 0, 0, 0, 0);
    CHECK(box->has_rect && box->rect.right == 0 && box->rect.bottom == 0);
    mb_host_view_place(v_dark, 10.25, 20, 400, 250, 5, 6, 500, 400, 8, 8, 8, 8, 1);
    CHECK(box->has_rect && box->rect.right == 495 && box->rect.bottom == 394);

    // 3. Its colour changed as the app asks (view_tell 8), its web view made or not.
    int commits = g_commits;
    U16Arg c_red("4278190335");  // 0xFF0000FF
    mb_host_view_tell(v_dark, 8, c_red.ptr());
    CHECK(g_bg_begins == begins + 1 && g_commits == commits + 1);
    CHECK(bg_pixel(bg_surface_of(v), bg_surface_of(v)->off.x, bg_surface_of(v)->off.y) == 0xFFFF0000u);
    mb_host_view_tell(v_dark, 8, c_red.ptr());  // the same: nothing drawn, nothing committed
    CHECK(g_bg_begins == begins + 1 && g_commits == commits + 1);
    U16Arg c_none("0");
    mb_host_view_tell(v_dark, 8, c_none.ptr());  // transparent: no pixel
    CHECK(bg->content == NULL && !v->bg_surf && !v->bg_has_surf && g_commits == commits + 2);
    mb_host_view_tell(v_dark, 8, c_none.ptr());
    CHECK(g_commits == commits + 2);
    U16Arg c_green("16711935");  // 0x00FF00FF
    mb_host_view_tell(v_dark, 8, c_green.ptr());
    CHECK(bg_surface_of(v) && bg_pixel(bg_surface_of(v), bg_surface_of(v)->off.x, bg_surface_of(v)->off.y) == 0xFF00FF00u);
    CHECK(g_commits == commits + 3);
    // (a page's is no browser's: its colour stays)
    FakeSurface *ps = bg_surface_of(find(v_page));
    int pb = g_bg_begins;
    mb_host_view_tell(v_page, 8, c_red.ptr());
    CHECK(g_bg_begins == pb && ps && bg_pixel(ps, ps->off.x, ps->off.y) == 0xFFFFFFFFu);

    // As its web view is made (made: ensure_web_visuals again): the visuals placed kept, their clip as placed.
    size_t nvis = g_fake_visuals.size();
    IDCompositionVisual *was_box = v->box.Get();
    CHECK(ensure_web_visuals(v));
    CHECK(v->box.Get() == was_box && g_fake_visuals.size() == nvis);
    CHECK(box->has_rect && box->rect.right == 495 && box->rect.bottom == 394);

    // 4. The device lost and back: let go of and made again, its colour and place as they were.
    int pos = kid_at(root, v->box);
    mb_views_device_lost();
    CHECK(!v->box && !v->bg_holder && !v->bg_vis && !v->bg_surf && !v->bg_scale && !v->content && !v->round);
    CHECK(!v->bg_has_surf && v->bg_drawn == 0);
    CHECK(root->kids.empty());
    mb_views_device_restored();
    CHECK(v->box && v->bg_holder && v->bg_vis && v->content && kid_of(root, v->box));
    CHECK((int)root->kids.size() == 5 && kid_at(root, v->box) == pos);  // stacked where it was
    if (v->box && v->bg_vis) {
      FakeVisual *nbox = fv(v->box);
      CHECK(nbox != box);
      CHECK(nbox->has_rect && nbox->rect.right == 495 && nbox->rect.bottom == 394);
      CHECK(kid_at(nbox, v->bg_holder) == 0 && kid_at(nbox, v->content) == 1);
      FakeSurface *ns = bg_surface_of(v);
      CHECK(ns && bg_pixel(ns, ns->off.x, ns->off.y) == 0xFF00FF00u);
      FakeScale *nsc = static_cast<FakeScale *>(v->bg_scale.Get());
      CHECK(nsc && nsc->sx == 400 && nsc->sy == 250 && fv(v->bg_vis)->xf == static_cast<IDCompositionTransform *>(nsc));
      CHECK(v->round && fv(v->bg_holder)->clip == static_cast<IDCompositionClip *>(v->round.Get()));
    }
    // (the transparent one made again with no pixel)
    View *vc = find(v_clear);
    CHECK(vc && vc->box && vc->bg_vis && !vc->bg_surf && fv(vc->bg_vis)->content == NULL);
  }

  // 5. No context as it opens (the device's being made again): no pixel, then drawn as it is placed.
  {
    g_stub_ctx = NULL;
    U16Arg a("https://example.com/");
    int vid = mb_host_view_open(5, a.ptr());
    View *w = find(vid);
    CHECK(w && w->bg_vis && !w->bg_surf && !w->bg_has_surf);
    g_stub_ctx = g_bg_ctx;
    mb_host_view_place(vid, 0, 0, 100, 50, 0, 0, 100, 50, 0, 0, 0, 0, 1);
    FakeSurface *s = bg_surface_of(w);
    CHECK(s && bg_pixel(s, s->off.x, s->off.y) == 0xFFFFFFFFu);
    mb_host_view_close(vid);
  }

  // 6. Failed with no web view (none to come): its visuals let go of; closed: its box off the window's.
  {
    View *w = find(v_white);
    IDCompositionVisual *wb = w ? w->box.Get() : NULL;
    if (w) fail(w, "test: no web view", E_FAIL);
    CHECK(w && w->failed && !w->box && !w->bg_holder && !w->bg_vis && !w->bg_surf && !w->content);
    CHECK(wb && std::find(root->kids.begin(), root->kids.end(), wb) == root->kids.end());
  }
  int opened[] = {v_white, v_dark, v_half, v_clear, v_page};
  for (int vid : opened) mb_host_view_close(vid);
  CHECK(root->kids.empty());
  CHECK(g_bg_held_over_end == 0 && g_bg_begins == g_bg_ends);
  test_media_backing(1);
  test_media_backing(4);
  test_player_layers(dcomp);
  CHECK(g_bg_held_over_end == 0 && g_bg_begins == g_bg_ends);

  // (as it was: no device, no views, nothing told)
  g_stub_dcomp = g_stub_ctx = g_stub_under = NULL;
  env_state = saved_env_state;
  runtime = saved_runtime;
  told.clear();
  stoods.clear();
  for (FakeSurface *s : g_fake_surfaces) delete s;
  for (FakeScale *s : g_fake_scales) delete s;
  for (FakeRectClip *c : g_fake_clips) delete c;
  for (FakeVisual *f : g_fake_visuals) delete f;
  g_fake_surfaces.clear();
  g_fake_scales.clear();
  g_fake_clips.clear();
  g_fake_visuals.clear();
  g_bg_ctx->Release();
  g_bg_dev->Release();
  g_bg_ctx = NULL;
  g_bg_dev = NULL;
}

// ---- Part 4: a site's media capture requests (its settings, its answers, its pending ones denied) ----
class FakeDeferral : public ICoreWebView2Deferral {
 public:
  FakeUnk u;
  int completes = 0;
  FAKE_IUNKNOWN(FakeDeferral)
  HRESULT STDMETHODCALLTYPE Complete(void) override {
    completes++;
    return S_OK;
  }
};

// A media request's arguments as WebView2 hands them (...Args, ...Args2, ...Args3: `has2` / `has3` false, a runtime
// without them), keeping what it was told.
class FakePermArgs : public ICoreWebView2PermissionRequestedEventArgs3 {
 public:
  FakeUnk u;
  std::wstring uri;
  COREWEBVIEW2_PERMISSION_KIND kind;
  bool has2 = true, has3 = true;
  int handled_puts = 0, saves_puts = 0, state_puts = 0, deferrals = 0;
  BOOL handled = FALSE, saves = TRUE;
  COREWEBVIEW2_PERMISSION_STATE state = COREWEBVIEW2_PERMISSION_STATE_DEFAULT;
  FakeDeferral def;
  FakePermArgs(const std::wstring &u_, COREWEBVIEW2_PERMISSION_KIND k) : uri(u_), kind(k) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **p) override {
    if (!p) return E_POINTER;
    *p = NULL;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2PermissionRequestedEventArgs))
      *p = static_cast<ICoreWebView2PermissionRequestedEventArgs *>(this);
    else if (riid == __uuidof(ICoreWebView2PermissionRequestedEventArgs2) && has2)
      *p = static_cast<ICoreWebView2PermissionRequestedEventArgs2 *>(this);
    else if (riid == __uuidof(ICoreWebView2PermissionRequestedEventArgs3) && has3)
      *p = static_cast<ICoreWebView2PermissionRequestedEventArgs3 *>(this);
    if (!*p) return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef(void) override { return ++u.rc; }
  ULONG STDMETHODCALLTYPE Release(void) override { return u.rc ? --u.rc : 0; }
  HRESULT STDMETHODCALLTYPE get_Uri(LPWSTR *out) override {
    if (!out) return E_POINTER;
    *out = dup_cotask_wstr(uri);
    return *out ? S_OK : E_OUTOFMEMORY;
  }
  HRESULT STDMETHODCALLTYPE get_PermissionKind(COREWEBVIEW2_PERMISSION_KIND *out) override {
    if (!out) return E_POINTER;
    *out = kind;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_IsUserInitiated(BOOL *out) override {
    if (!out) return E_POINTER;
    *out = TRUE;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_State(COREWEBVIEW2_PERMISSION_STATE *out) override {
    if (!out) return E_POINTER;
    *out = state;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_State(COREWEBVIEW2_PERMISSION_STATE s) override {
    state_puts++;
    state = s;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE GetDeferral(ICoreWebView2Deferral **out) override {
    if (!out) return E_POINTER;
    deferrals++;
    def.AddRef();
    *out = &def;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Handled(BOOL *out) override {
    if (!out) return E_POINTER;
    *out = handled;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_Handled(BOOL b) override {
    handled_puts++;
    handled = b;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_SavesInProfile(BOOL *out) override {
    if (!out) return E_POINTER;
    *out = saves;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE put_SavesInProfile(BOOL b) override {
    saves_puts++;
    saves = b;
    return S_OK;
  }
};

// An iframe (ICoreWebView2Frame, and ...Frame3 unless `has3` is false), keeping the media handler it was given
// (`add_fails`: refusing it).
class FakeFrame : public ICoreWebView2Frame3 {
 public:
  FakeUnk u;
  bool has3 = true, add_fails = false;
  int adds = 0;
  ComPtr<ICoreWebView2FramePermissionRequestedEventHandler> perm;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **p) override {
    if (!p) return E_POINTER;
    *p = NULL;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2Frame))
      *p = static_cast<ICoreWebView2Frame *>(this);
    else if ((riid == __uuidof(ICoreWebView2Frame2) || riid == __uuidof(ICoreWebView2Frame3)) && has3)
      *p = static_cast<ICoreWebView2Frame3 *>(this);
    if (!*p) return E_NOINTERFACE;
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef(void) override { return ++u.rc; }
  ULONG STDMETHODCALLTYPE Release(void) override { return u.rc ? --u.rc : 0; }
  HRESULT STDMETHODCALLTYPE get_Name(LPWSTR *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_NameChanged(ICoreWebView2FrameNameChangedEventHandler *, EventRegistrationToken *) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_NameChanged(EventRegistrationToken) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE AddHostObjectToScriptWithOrigins(LPCWSTR, VARIANT *, UINT32, LPCWSTR *) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE RemoveHostObjectFromScript(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_Destroyed(ICoreWebView2FrameDestroyedEventHandler *, EventRegistrationToken *) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_Destroyed(EventRegistrationToken) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE IsDestroyed(BOOL *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_NavigationStarting(ICoreWebView2FrameNavigationStartingEventHandler *,
                                                   EventRegistrationToken *) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_NavigationStarting(EventRegistrationToken) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_ContentLoading(ICoreWebView2FrameContentLoadingEventHandler *,
                                               EventRegistrationToken *) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_ContentLoading(EventRegistrationToken) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_NavigationCompleted(ICoreWebView2FrameNavigationCompletedEventHandler *,
                                                    EventRegistrationToken *) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_NavigationCompleted(EventRegistrationToken) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_DOMContentLoaded(ICoreWebView2FrameDOMContentLoadedEventHandler *,
                                                 EventRegistrationToken *) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_DOMContentLoaded(EventRegistrationToken) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE ExecuteScript(LPCWSTR, ICoreWebView2ExecuteScriptCompletedHandler *) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE PostWebMessageAsJson(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE PostWebMessageAsString(LPCWSTR) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_WebMessageReceived(ICoreWebView2FrameWebMessageReceivedEventHandler *,
                                                   EventRegistrationToken *) override {
    return E_NOTIMPL;
  }
  HRESULT STDMETHODCALLTYPE remove_WebMessageReceived(EventRegistrationToken) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_PermissionRequested(ICoreWebView2FramePermissionRequestedEventHandler *h,
                                                    EventRegistrationToken *tok) override {
    adds++;
    if (add_fails) return E_FAIL;
    if (!h || !tok) return E_POINTER;
    perm = h;
    tok->value = adds;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE remove_PermissionRequested(EventRegistrationToken) override {
    perm.Reset();
    return S_OK;
  }
  // a request of the iframe's, as WebView2 raises it on the frame's handler first
  HRESULT ask(FakePermArgs &a) {
    if (!perm) return E_UNEXPECTED;
    return perm->Invoke(this, &a);
  }
};

class FakeFrameCreatedArgs : public ICoreWebView2FrameCreatedEventArgs {
 public:
  FakeUnk u;
  ICoreWebView2Frame *frame = NULL;  // none: get_Frame fails
  FAKE_IUNKNOWN(FakeFrameCreatedArgs)
  HRESULT STDMETHODCALLTYPE get_Frame(ICoreWebView2Frame **out) override {
    if (!out) return E_POINTER;
    *out = frame;
    if (!frame) return E_FAIL;
    frame->AddRef();
    return S_OK;
  }
};

static bool said_has(View *v, const std::wstring &needle) {
  return !v->said.empty() && v->said.back().find(needle) != std::wstring::npos;
}

// (its last word a media ask told without which frame made it)
static bool said_frame_untold(View *v) {
  return said_has(v, L"\"media_ask\":") && v->said.back().find(L"main_frame") == std::wstring::npos;
}

// A media request told with whether its main frame made it: the web view's own handler's (media_main_frame) while
// every iframe of the view is watched with a media handler of its own, an iframe's on that handler, and neither said
// where an iframe's could reach the web view's handler; each denied as before where the app did not ask, and every
// other permission left alone.
static void test_media_main_frame(View *site) {
  // a browser's (kind 5), beside the site's (kind 3) opened by test_site_media
  View *br = new View;
  br->vid = 900001;
  br->kind = 5;
  br->opts.media_ask = 1;
  views[br->vid] = br;
  std::wstring site_uri = site_host + L"/call";
  // (1) main frame: every iframe watched, none refused
  site->frame_created_watched = true;
  site->subframe_perm_unguarded = false;
  br->frame_created_watched = true;
  CHECK(media_main_frame(site) && media_main_frame(br) && !media_main_frame(NULL));
  CHECK(media_view_frame(site) == 1 && media_view_frame(br) == 1 && media_view_frame(NULL) == -1);
  {
    FakePermArgs a(site_uri, COREWEBVIEW2_PERMISSION_KIND_MICROPHONE);
    site->said.clear();
    CHECK(handle_media_permission(site, &a, media_view_frame(site)) == S_OK);
    CHECK(a.handled == TRUE && a.saves == FALSE && a.state_puts == 0 && a.deferrals == 1);
    CHECK(said_has(site, L"\"url\":\"site://svc\",\"main_frame\":true,\"kinds\":[\"audio\"]"));
    FakePermArgs b(L"https://example.com/room", COREWEBVIEW2_PERMISSION_KIND_CAMERA);
    br->said.clear();
    CHECK(handle_media_permission(br, &b, media_view_frame(br)) == S_OK);
    CHECK(b.handled == TRUE && b.saves == FALSE && b.state_puts == 0 && b.deferrals == 1);
    CHECK(said_has(br, L"\"main_frame\":true,\"kinds\":[\"video\"]"));
    CHECK(said_has(br, L"example.com"));
    deny_pending_media(site, false);
    deny_pending_media(br, false);
    CHECK(a.def.completes == 1 && b.def.completes == 1);
  }
  // (2) an iframe's, on the handler its frame was given as it was made: told as an iframe's, never as the main
  // frame's, and marked handled (so the web view's own handler never sees it)
  {
    FakeFrame f;
    FakeFrameCreatedArgs fc;
    fc.frame = &f;
    on_frame_created(site, &fc);
    CHECK(f.adds == 1 && f.perm && !site->subframe_perm_unguarded && media_main_frame(site));
    FakePermArgs a(site_uri, COREWEBVIEW2_PERMISSION_KIND_CAMERA);
    site->said.clear();
    CHECK(f.ask(a) == S_OK);
    CHECK(a.handled == TRUE && a.handled_puts == 1 && a.saves == FALSE && a.saves_puts == 1 && a.deferrals == 1);
    CHECK(said_has(site, L"\"url\":\"site://svc\",\"main_frame\":false,\"kinds\":[\"video\"]"));
    // another origin's iframe in a site: denied, handled all the same
    FakePermArgs x(L"https://elsewhere.example/", COREWEBVIEW2_PERMISSION_KIND_MICROPHONE);
    size_t n = site->said.size();
    CHECK(f.ask(x) == S_OK);
    CHECK(x.handled == TRUE && x.state == COREWEBVIEW2_PERMISSION_STATE_DENY && x.deferrals == 0);
    CHECK(site->said.size() == n);
    FakeFrame g;
    attach_frame_permission(br, &g);
    FakePermArgs b(L"https://example.com/embed", COREWEBVIEW2_PERMISSION_KIND_MICROPHONE);
    br->said.clear();
    CHECK(g.ask(b) == S_OK);
    CHECK(b.handled == TRUE && b.saves == FALSE && said_has(br, L"\"main_frame\":false,\"kinds\":[\"audio\"]"));
    CHECK(!br->subframe_perm_unguarded && media_main_frame(br));
    deny_pending_media(site, false);
    deny_pending_media(br, false);
    CHECK(a.def.completes == 1 && b.def.completes == 1);
    // (the handlers hold the view's id alone: let go of with the frames)
    f.perm.Reset();
    g.perm.Reset();
  }
  // (3) iframes not watched, or one that could not be given a handler: every request reaching the web view's own
  // handler is told without `main_frame` (its main frame's and an iframe's cannot be told apart), never as either's
  {
    br->frame_created_watched = false;
    CHECK(!media_main_frame(br) && media_view_frame(br) == -1);
    FakePermArgs b(L"https://example.com/", COREWEBVIEW2_PERMISSION_KIND_CAMERA);
    br->said.clear();
    handle_media_permission(br, &b, media_view_frame(br));
    CHECK(b.handled == TRUE && b.deferrals == 1 && said_frame_untold(br) && said_has(br, L"\"kinds\":[\"video\"]"));
    br->frame_created_watched = true;
    deny_pending_media(br, false);

    // (an iframe given its own handler before another could not be: its asks still told as an iframe's after)
    FakeFrame before;
    attach_frame_permission(site, &before);
    CHECK(before.adds == 1 && before.perm && !site->subframe_perm_unguarded);
    FakeFrame no3;
    no3.has3 = false;
    attach_frame_permission(site, &no3);
    CHECK(no3.adds == 0 && site->subframe_perm_unguarded && !media_main_frame(site));
    site->subframe_perm_unguarded = false;
    FakeFrame refusing;
    refusing.add_fails = true;
    attach_frame_permission(site, &refusing);
    CHECK(refusing.adds == 1 && !refusing.perm && site->subframe_perm_unguarded);
    site->subframe_perm_unguarded = false;
    FakeFrameCreatedArgs none;
    on_frame_created(site, &none);
    CHECK(site->subframe_perm_unguarded);
    site->subframe_perm_unguarded = false;
    on_frame_created(site, NULL);
    CHECK(site->subframe_perm_unguarded);
    FakePermArgs a(site_uri, COREWEBVIEW2_PERMISSION_KIND_MICROPHONE);
    site->said.clear();
    CHECK(media_view_frame(site) == -1);
    handle_media_permission(site, &a, media_view_frame(site));
    CHECK(a.handled == TRUE && a.deferrals == 1 && said_frame_untold(site) &&
          said_has(site, L"\"url\":\"site://svc\",\"kinds\":[\"audio\"]"));
    FakePermArgs fb(site_uri, COREWEBVIEW2_PERMISSION_KIND_CAMERA);
    CHECK(before.ask(fb) == S_OK);
    CHECK(fb.handled == TRUE && fb.deferrals == 1 && said_has(site, L"\"url\":\"site://svc\",\"main_frame\":false,\"kinds\":[\"video\"]"));
    deny_pending_media(site, false);
    CHECK(a.def.completes == 1 && a.state == COREWEBVIEW2_PERMISSION_STATE_DENY && fb.def.completes == 1);
    before.perm.Reset();
    // its origin checked all the same while which frame asked cannot be told: another origin, an empty address or the
    // site's host under another scheme or port denied by the host, never told to the app
    std::wstring others[] = {L"https://elsewhere.example/call", L"", L"http" + site_uri.substr(5), site_host + L":8443/call"};
    for (const std::wstring &o : others) {
      FakePermArgs x(o, COREWEBVIEW2_PERMISSION_KIND_MICROPHONE);
      size_t n = site->said.size();
      CHECK(media_view_frame(site) == -1);
      CHECK(handle_media_permission(site, &x, media_view_frame(site)) == S_OK);
      CHECK(x.handled == TRUE && x.state == COREWEBVIEW2_PERMISSION_STATE_DENY && x.deferrals == 0);
      CHECK(site->said.size() == n && site->media_asks.empty());
    }
    site->subframe_perm_unguarded = false;
  }
  // (4) any other permission left alone (not handled, not denied, not told), from the main frame or an iframe
  {
    FakeFrame f;
    attach_frame_permission(site, &f);
    FakePermArgs geo(site_uri, COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION), geo2(site_uri, COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION);
    size_t n = site->said.size();
    CHECK(handle_media_permission(site, &geo, 1) == S_OK);
    CHECK(f.ask(geo2) == S_OK);
    for (FakePermArgs *g : {&geo, &geo2})
      CHECK(g->handled_puts == 0 && g->saves_puts == 0 && g->state_puts == 0 && g->deferrals == 0);
    CHECK(site->said.size() == n);
    f.perm.Reset();
  }
  // denied as before: the app did not ask, or a runtime that cannot keep it out of the profile
  {
    FakePermArgs a(site_uri, COREWEBVIEW2_PERMISSION_KIND_MICROPHONE);
    site->opts.media_ask = 0;
    handle_media_permission(site, &a, 1);
    CHECK(a.handled == TRUE && a.state == COREWEBVIEW2_PERMISSION_STATE_DENY && a.deferrals == 0);
    site->opts.media_ask = 1;
    FakePermArgs b(site_uri, COREWEBVIEW2_PERMISSION_KIND_MICROPHONE);
    b.has3 = false;
    handle_media_permission(site, &b, 1);
    CHECK(b.state == COREWEBVIEW2_PERMISSION_STATE_DENY && b.deferrals == 0);
    CHECK(site->media_asks.empty());
  }
  site->frame_created_watched = false;
  views.erase(br->vid);
  delete br;
}

static void test_site_media(void) {
  // a site's settings, as every host reads them: `media_ask` / `bridged` true or false
  {
    int ma = -1, br = -1;
    CHECK(mb_site_settings("{\"media_ask\":true}", &ma) && ma == 1);
    CHECK(mb_site_settings("{}", &ma) && ma == 0);
    CHECK(mb_site_settings_opts("{\"bridged\":false}", &ma, &br) && ma == 0 && br == 0);
    CHECK(mb_site_settings_opts("{\"media_ask\":true,\"bridged\":false}", &ma, &br) && ma == 1 && br == 0);
    const char *bad[] = {"{\"media_ask\":1}", "{\"bridged\":0}", "{\"media_ask\":true,\"x\":1}", "[true]", "{bad", "", NULL};
    for (int i = 0; bad[i]; i++) CHECK(!mb_site_settings_opts(bad[i], &ma, &br) && ma == 0 && br == 1);
  }
  D3D_FEATURE_LEVEL fl;
  HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_bg_dev, &fl,
                                 &g_bg_ctx);
  CHECK(SUCCEEDED(hr) && g_bg_dev && g_bg_ctx);
  if (FAILED(hr) || !g_bg_dev || !g_bg_ctx) return;
  FakeDComp dcomp;
  FakeVisual *root = new FakeVisual;
  g_fake_visuals.push_back(root);
  int saved_env_state = env_state, saved_runtime = runtime;
  runtime = 1;
  env_state = 1;
  g_stub_dcomp = &dcomp;
  g_stub_ctx = g_bg_ctx;
  g_stub_under = static_cast<IDCompositionVisual *>(root);

  size_t before = views.size();
  const char *refused[] = {"/\n{\"media_ask\":1}", "/\n{\"media_ask\":true,\"partition\":\"a\"}", "/\n[true]",
                           "/\n{bad", "/a\r\n{\"media_ask\":true}", NULL};
  for (int i = 0; refused[i]; i++) {
    U16Arg a(refused[i]);
    CHECK(mb_host_view_open(3, a.ptr()) == 0);
  }
  CHECK(views.size() == before);
  U16Arg a_plain("/"), a_on("/call\n{\"media_ask\":true}"), a_ub("/\n{\"bridged\":false}"), a_page("<p>hi</p>");
  int plain = mb_host_view_open(3, a_plain.ptr());
  int on = mb_host_view_open(3, a_on.ptr());
  int ub = mb_host_view_open(3, a_ub.ptr());
  int page = mb_host_view_open(2, a_page.ptr());
  View *vp = find(plain), *vo = find(on), *vu = find(ub), *vg = find(page);
  CHECK(vp && vo && vu && vg);
  if (vp && vo && vu && vg) {
    CHECK(vp->kind == 3 && !vp->opts.media_ask && !vp->unbridged && vp->start == L"/");
    CHECK(vo->kind == 3 && vo->opts.media_ask && !vo->unbridged && vo->start == L"/call");
    CHECK(vu->kind == 3 && !vu->opts.media_ask && vu->unbridged && vu->start == L"/");
    CHECK(view_wants_bridge(vp) && view_wants_bridge(vo) && !view_wants_bridge(vu) && view_wants_bridge(vg));
    U16Arg sc("window.__nope=1");
    mb_host_view_tell(ub, 1, sc.ptr());
    CHECK(vu->scripts.empty());
    mb_host_view_close(ub);
    CHECK(!vo->has_input && !vg->has_input);
    // its pending asks answered once (view_tell 10), a page's never taken as one
    FakeDeferral d1, d2, d3, dp;
    View::MediaAsk m1, m2, m3, mp;
    m1.deferral = &d1, m2.deferral = &d2, m3.deferral = &d3, mp.deferral = &dp;
    vo->media_asks[1] = m1;
    vo->media_asks[2] = m2;
    vg->media_asks[1] = mp;
    U16Arg grant1("1:1"), deny1("1:0"), bogus("x:1");
    mb_host_view_tell(on, 10, grant1.ptr());
    CHECK(d1.completes == 1 && vo->media_asks.count(1) == 0 && vo->media_asks.size() == 1);
    mb_host_view_tell(on, 10, deny1.ptr());
    mb_host_view_tell(on, 10, bogus.ptr());
    CHECK(d1.completes == 1 && d2.completes == 0);
    mb_host_view_tell(page, 10, grant1.ptr());
    CHECK(dp.completes == 0 && vg->media_asks.size() == 1);
    vg->media_asks.clear();
    // withdrawn (a new page, its process gone): denied, told
    vo->said.clear();
    deny_pending_media(vo, true);
    CHECK(d2.completes == 1 && vo->media_asks.empty());
    CHECK(!vo->said.empty() && vo->said.back() == L"{\"media_gone\":0}");
    // main frame or iframe, told apart (and fail-closed where they cannot be)
    test_media_main_frame(vo);
    // closed with one pending: denied
    vo->media_asks[3] = m3;
    mb_host_view_close(on);
    CHECK(d3.completes == 1);
  }
  mb_host_view_close(plain);
  mb_host_view_close(page);
  g_stub_dcomp = g_stub_ctx = g_stub_under = NULL;
  env_state = saved_env_state;
  runtime = saved_runtime;
  told.clear();
  stoods.clear();
  for (FakeSurface *fs : g_fake_surfaces) delete fs;
  for (FakeScale *fs : g_fake_scales) delete fs;
  for (FakeRectClip *c : g_fake_clips) delete c;
  for (FakeVisual *f : g_fake_visuals) delete f;
  g_fake_surfaces.clear();
  g_fake_scales.clear();
  g_fake_clips.clear();
  g_fake_visuals.clear();
  g_bg_ctx->Release();
  g_bg_dev->Release();
  g_bg_ctx = NULL;
  g_bg_dev = NULL;
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) {
  if (ep && ep->ExceptionRecord) {
    fprintf(stderr, "win_views_cookie_test: UNHANDLED EXCEPTION 0x%08lx at %p\n",
            (unsigned long)ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress);
    fflush(stderr);
  }
  return EXCEPTION_EXECUTE_HANDLER;
}

class FakeDownload : public ICoreWebView2DownloadOperation {
 public:
  FakeUnk u;
  FAKE_IUNKNOWN(FakeDownload)
  ComPtr<ICoreWebView2BytesReceivedChangedEventHandler> bytes;
  ComPtr<ICoreWebView2StateChangedEventHandler> changed;
  COREWEBVIEW2_DOWNLOAD_STATE state = COREWEBVIEW2_DOWNLOAD_STATE_IN_PROGRESS;
  INT64 total = -1, received = 0;
  int cancels = 0;
  HRESULT STDMETHODCALLTYPE add_BytesReceivedChanged(ICoreWebView2BytesReceivedChangedEventHandler *cb,
                                                       EventRegistrationToken *t) override {
    bytes = cb;
    t->value = 1;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE remove_BytesReceivedChanged(EventRegistrationToken t) override {
    CHECK(t.value == 1);
    bytes.Reset();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE add_StateChanged(ICoreWebView2StateChangedEventHandler *cb, EventRegistrationToken *t) override {
    changed = cb;
    t->value = 2;
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE remove_StateChanged(EventRegistrationToken t) override {
    CHECK(t.value == 2);
    changed.Reset();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Uri(LPWSTR *s) override { *s = dup_cotask_wstr(L"https://example.invalid/file"); return S_OK; }
  HRESULT STDMETHODCALLTYPE get_TotalBytesToReceive(INT64 *n) override { *n = total; return S_OK; }
  HRESULT STDMETHODCALLTYPE get_BytesReceived(INT64 *n) override { *n = received; return S_OK; }
  HRESULT STDMETHODCALLTYPE get_State(COREWEBVIEW2_DOWNLOAD_STATE *s) override { *s = state; return S_OK; }
  HRESULT STDMETHODCALLTYPE Cancel() override { ++cancels; return S_OK; }
  HRESULT STDMETHODCALLTYPE Pause() override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE Resume() override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_CanResume(BOOL *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_EstimatedEndTime(LPWSTR *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_ResultFilePath(LPWSTR *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_ContentDisposition(LPWSTR *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_MimeType(LPWSTR *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_InterruptReason(COREWEBVIEW2_DOWNLOAD_INTERRUPT_REASON *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_EstimatedEndTimeChanged(ICoreWebView2EstimatedEndTimeChangedEventHandler *,
                                                       EventRegistrationToken *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_EstimatedEndTimeChanged(EventRegistrationToken) override { return E_NOTIMPL; }
};

class FakeStarting : public ICoreWebView2DownloadStartingEventArgs {
 public:
  FakeUnk u;
  FAKE_IUNKNOWN(FakeStarting)
  FakeDownload op;
  FakeDeferral def;
  BOOL cancel = FALSE, handled = FALSE;
  std::wstring path = L"item.bin";
  HRESULT STDMETHODCALLTYPE get_DownloadOperation(ICoreWebView2DownloadOperation **p) override {
    *p = &op;
    op.AddRef();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_Cancel(BOOL *b) override { *b = cancel; return S_OK; }
  HRESULT STDMETHODCALLTYPE put_Cancel(BOOL b) override { cancel = b; return S_OK; }
  HRESULT STDMETHODCALLTYPE get_Handled(BOOL *b) override { *b = handled; return S_OK; }
  HRESULT STDMETHODCALLTYPE put_Handled(BOOL b) override { handled = b; return S_OK; }
  HRESULT STDMETHODCALLTYPE get_ResultFilePath(LPWSTR *s) override { *s = dup_cotask_wstr(path); return S_OK; }
  HRESULT STDMETHODCALLTYPE put_ResultFilePath(LPCWSTR s) override { path = s; return S_OK; }
  HRESULT STDMETHODCALLTYPE GetDeferral(ICoreWebView2Deferral **out) override {
    *out = &def;
    def.AddRef();
    return S_OK;
  }
};

static void download_write(const std::wstring &file) {
  HANDLE h = CreateFileW(file.c_str(), GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  CHECK(h != INVALID_HANDLE_VALUE);
  if (h == INVALID_HANDLE_VALUE) return;
  DWORD n = 0;
  CHECK(WriteFile(h, "keep", 4, &n, NULL) && n == 4);
  CloseHandle(h);
}

static void test_download_decisions() {
  enum Case { Save, Conflict, Refuse, PendingWindow, PendingView, Cancel, CloseView, CloseWindow, Timeout };
  for (Case c : {Save, Conflict, Refuse, PendingWindow, PendingView, Cancel, CloseView, CloseWindow, Timeout}) {
    FakeStarting a;
    FakeDownload &op = a.op;
    View *v = new View();
    v->kind = 5;
    v->wid = 79;
    v->opts.download_ask = 1;
    v->vid = 99800 + (int)c;
    views[v->vid] = v;
    CHECK(SUCCEEDED(download_starting(v->vid, &a)));
    CHECK(a.handled && a.cancel && a.def.completes == 0);
    CHECK(download_lines(v, L"\"download_ask\":1,\"scheme\":\"https\",\"name\":\"item.bin\"") == 1);
    if (c == Refuse || c == PendingWindow || c == PendingView) {
      if (c == Refuse) answer_download(v, 1);
      if (c == PendingWindow) mb_views_forget(v->wid);
      if (c != PendingView) {
        answer_download(v, 1);
        CHECK(download_terminals(v) == 1 && download_lines(v, L"\"state\":\"cancelled\"") == 1);
      }
      mb_host_view_close(v->vid);
      CHECK(a.cancel && a.def.completes == 1 && !op.cancels);
      continue;
    }
    std::wstring dir = download_temp();
    if (dir.empty()) return;
    std::wstring file = dir + L"\\item.bin";
    if (c == Conflict) download_write(file);
    answer_download(v, 1, dir);
    CHECK(download_wait([&] { return a.def.completes == 1; }));
    if (c == Conflict) {
      CHECK(a.cancel && download_terminals(v) == 1 && download_lines(v, L"\"reason\":\"destination\"") == 1);
      CHECK(download_bytes(file, "keep") && DeleteFileW(file.c_str()));
    } else {
      CHECK(!a.cancel && op.bytes && op.changed && a.path.find(dir + L"\\.invar-") == 0);
      if (!op.bytes || !op.changed || a.cancel) return;
      download_write(a.path);
      auto late = op.changed;
      if (c == Save) {
        for (int p : {-1, 0, 500, 1000}) {
          op.total = p < 0 ? -1 : 1000;
          op.received = p < 0 ? 1 : p;
          op.bytes->Invoke(&op, NULL);
          CHECK(download_lines(v, L"\"progress\":" + std::to_wstring(p) + L",") == 1);
        }
        op.state = COREWEBVIEW2_DOWNLOAD_STATE_COMPLETED;
        late->Invoke(&op, NULL);
        CHECK(download_wait([&] { return download_lines(v, L"\"state\":\"completed\"") == 1; }));
        CHECK(download_bytes(file, "keep") && DeleteFileW(file.c_str()));
      } else {
        if (c == CloseView) {
          mb_host_view_close(v->vid);
          v = nullptr;
        } else if (c == CloseWindow) mb_views_forget(v->wid);
        else answer_download(v, 1);
        CHECK(op.cancels == 1 && !op.bytes && op.changed && stopping_downloads.size() == 1);
        CHECK(download_bytes(a.path, "keep"));
        if (c == Timeout && !stopping_downloads.empty())
          download_timeout(NULL, WM_TIMER, stopping_downloads.begin()->first, 0);
        op.state = COREWEBVIEW2_DOWNLOAD_STATE_INTERRUPTED;
        late->Invoke(&op, NULL);
        CHECK(!op.changed && stopping_downloads.empty());
        if (v) CHECK(download_lines(v, L"\"state\":\"cancelled\"") == 1);
      }
      late->Invoke(&op, NULL);
      CHECK(a.def.completes == 1 && !op.bytes && !op.changed);
    }
    CHECK(download_wait([&] { return RemoveDirectoryW(dir.c_str()) != FALSE; }));
    if (v) {
      answer_download(v, 1);
      CHECK(v->downloads.empty() && download_terminals(v) == 1);
      mb_host_view_close(v->vid);
    }
  }
  printf("  WebView2 download COM decisions (failed=%d)\n", g_failed);
}

static void test_download_target() {
  wchar_t temp[MAX_PATH], dir[MAX_PATH];
  if (!GetTempPathW(MAX_PATH, temp) || !GetTempFileNameW(temp, L"ivd", 0, dir) ||
      !DeleteFileW(dir) || !CreateDirectoryW(dir, NULL)) {
    CHECK(false);
    return;
  }
  std::string prefix = utf8(dir) + "\n";
  for (const char *bad : {"", "..", "..\\file", "a/b", "file:stream", "CON.txt", "nul", "LPT1"}) {
    WinDownloadTarget t;
    CHECK(!t.prepare(prefix + bad));
  }
  for (int i = 0; i < 2; ++i) {
    WinDownloadTarget t;
    bool ready = t.prepare(prefix + "item.bin");
    CHECK(ready);
    if (!ready) break;
    HANDLE file = CreateFileW(t.path.c_str(), GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    CHECK(file != INVALID_HANDLE_VALUE);
    if (file == INVALID_HANDLE_VALUE) break;
    CloseHandle(file);
    if (i == 0) continue; // cancellation cleans the partial file
    CHECK(t.publish());
    WinDownloadTarget conflict;
    CHECK(!conflict.prepare(prefix + "item.bin"));
    CHECK(DeleteFileW(t.dest.c_str()));
  }
  CHECK(RemoveDirectoryW(dir));
}

// Secondary-window WebView2 placement regression:
// When a view is opened in window 0, moved & placed in window 1 before async WebView2 creation completes,
// and `made()` later fires on the message loop while window 0 is current (`mb_app_wid() == 0`),
// `made()` MUST still apply bounds, rasterization scale, visibility, and commit DComp for window 1
// (otherwise subsequent identical `mb_host_view_place` calls early-return and leave the WebView2 at 0x0
// until the user resizes the window). Device lost/restored while window 0 is current must also restore it.
static void test_live_secondary_window_webview_place(void) {
  if (!env) return;
  ComPtr<ICoreWebView2Environment3> e3;
  if (FAILED(env.As(&e3)) || !e3) return;
  printf("win_views_cookie_test: running secondary-window WebView2 made() + device-restore placement...\n");
  HWND hw0 = win_cookie_create_hidden_hwnd();
  HWND hw1 = win_cookie_create_hidden_hwnd();
  CHECK(hw0 != NULL && hw1 != NULL);
  if (!hw0 || !hw1) {
    if (hw0) DestroyWindow(hw0);
    if (hw1) DestroyWindow(hw1);
    return;
  }
  struct CompCreateState {
    bool done = false;
    bool abandoned = false;
    ComPtr<ICoreWebView2CompositionController> cc;
  };
  auto cc_st = std::make_shared<CompCreateState>();
  CHECK(SUCCEEDED(e3->CreateCoreWebView2CompositionController(
      hw0,
      Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
          [cc_st](HRESULT r, ICoreWebView2CompositionController *c) -> HRESULT {
            if (cc_st->abandoned) {
              ComPtr<ICoreWebView2Controller> late;
              if (c && SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&late))) && late) late->Close();
              return S_OK;
            }
            if (SUCCEEDED(r) && c) cc_st->cc = c;
            cc_st->done = true;
            return S_OK;
          }).Get())));
  ULONGLONG dl = GetTickCount64() + 15000;
  while (!cc_st->done && GetTickCount64() < dl) {
    drain_calls_and_messages();
    if (!cc_st->done) wait_for_ui_event(10);
  }
  if (!cc_st->done) cc_st->abandoned = true;
  ComPtr<ICoreWebView2CompositionController> cc = cc_st->cc;
  bool cc_done = cc_st->done;
  CHECK(cc_done && cc != NULL);
  if (cc) {
    D3D_FEATURE_LEVEL fl;
    HRESULT dhr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_bg_dev, &fl,
                                    &g_bg_ctx);
    CHECK(SUCCEEDED(dhr) && g_bg_dev && g_bg_ctx);
    if (SUCCEEDED(dhr) && g_bg_dev && g_bg_ctx) {
      FakeDComp dcomp;
      FakeVisual root, side;
      g_stub_dcomp = &dcomp;
      g_stub_ctx = g_bg_ctx;
      g_stub_under = static_cast<IDCompositionVisual *>(&root);
      g_side_under = static_cast<IDCompositionVisual *>(&side);
      g_stub_hwnds[0] = hw0;
      g_stub_hwnds[1] = hw1;
      g_stub_wid = 0;

      // 1. Open site view while window 0 is active (before WebView2 controller is ready).
      View *v = new View;
      v->vid = ++next_vid;
      v->kind = 3;
      v->wid = 0;
      v->start = L"/";
      views[v->vid] = v;
      CHECK(ensure_web_visuals(v));

      // 2. Window 1's frame places the view (moves it to window 1 while v->ctl is still NULL).
      g_stub_wid = 1;
      mb_host_view_place(v->vid, 0, 0, 326, 188, 2, 4, 322, 184, 8, 6, 4, 2, 1);
      CHECK(v->wid == 1 && v->placed && v->shown && !v->ctl);
      CHECK(kid_of(&side, v->box));

      // 3. Async WebView2 creation completes on the message loop while window 0 is current.
      g_stub_wid = 0;
      int commits_before = g_commits;
      made(v, cc.Get());

      CHECK(v->ctl != NULL && v->web != NULL);
      CHECK(v->raster == 1.5);
      CHECK(g_commits > commits_before);
      RECT rc = {0, 0, 0, 0};
      CHECK(v->ctl && SUCCEEDED(v->ctl->get_Bounds(&rc)));
      CHECK(rc.left == 0 && rc.top == 0 && rc.right == 489 && rc.bottom == 282);
      BOOL vis = FALSE;
      CHECK(v->ctl && SUCCEEDED(v->ctl->get_IsVisible(&vis)) && vis == TRUE);
      ComPtr<ICoreWebView2Controller3> c3;
      double rs = 0.0;
      CHECK(v->ctl && SUCCEEDED(v->ctl.As(&c3)) && SUCCEEDED(c3->get_RasterizationScale(&rs)) && rs == 1.5);
      FakeVisual *box = fv(v->box);
      CHECK(box && box->has_rect && box->ox == 3 && box->oy == 6 && box->rect.right == 480 && box->rect.bottom == 270);

      // 4. Subsequent frame in window 1 with identical geometry still keeps non-zero bounds.
      g_stub_wid = 1;
      mb_host_view_place(v->vid, 0, 0, 326, 188, 2, 4, 322, 184, 8, 6, 4, 2, 1);
      rc = {0, 0, 0, 0};
      CHECK(v->ctl && SUCCEEDED(v->ctl->get_Bounds(&rc)));
      CHECK(rc.right == 489 && rc.bottom == 282);

      // 5. Device lost + restored while window 0 is current restores window 1's web view clip & bounds.
      g_stub_wid = 0;
      mb_views_device_lost();
      CHECK(!v->box && side.kids.empty());
      int restore_commits = g_commits;
      mb_views_device_restored();
      CHECK(g_commits > restore_commits);
      CHECK(v->box && kid_of(&side, v->box));
      box = fv(v->box);
      CHECK(box && box->has_rect && box->ox == 3 && box->oy == 6 && box->rect.right == 480 && box->rect.bottom == 270);
      rc = {0, 0, 0, 0};
      CHECK(v->ctl && SUCCEEDED(v->ctl->get_Bounds(&rc)) && rc.right == 489 && rc.bottom == 282);

      int vid = v->vid;
      mb_host_view_close(vid);
      CHECK(!find(vid) && side.kids.empty());
      drain_calls_and_messages();

      g_stub_hwnds[0] = g_stub_hwnds[1] = NULL;
      g_stub_dcomp = g_stub_ctx = g_stub_under = NULL;
      g_side_under = NULL;
      g_stub_wid = 0;
      told.clear();
      stoods.clear();
      for (FakeSurface *s : g_fake_surfaces) delete s;
      for (FakeScale *s : g_fake_scales) delete s;
      for (FakeRectClip *c : g_fake_clips) delete c;
      for (FakeVisual *f : g_fake_visuals) delete f;
      g_fake_surfaces.clear();
      g_fake_scales.clear();
      g_fake_clips.clear();
      g_fake_visuals.clear();
      g_bg_ctx->Release();
      g_bg_dev->Release();
      g_bg_ctx = NULL;
      g_bg_dev = NULL;
    }
    cc.Reset();
  }
  DestroyWindow(hw0);
  DestroyWindow(hw1);
  drain_calls_and_messages();

  // 6. Live WebView2 in embed mode: slot 0 is HWND_MESSAGE (`embed_msg_hwnd`), slot 1 is a desktop-rooted WS_CHILD.
  //    `browser_create_parent_hwnd` must host creation on a desktop-rooted hidden top-level window (never HWND_MESSAGE
  //    and never an ephemeral embedded child) so production `CreateCoreWebView2CompositionControllerWithOptions`
  //    succeeds instead of failing with E_FAIL (0x80004005), even if slot 1 is destroyed while creation is in flight.
  {
    ComPtr<ICoreWebView2Environment10> e10;
    ComPtr<ICoreWebView2ControllerOptions> opts;
    if (SUCCEEDED(env.As(&e10)) && e10 && SUCCEEDED(e10->CreateCoreWebView2ControllerOptions(&opts)) && opts) {
      opts->put_IsInPrivateModeEnabled(TRUE);
      HWND msg_hwnd =
          CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
      HWND host_top = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP, 0, 0, 64, 64, NULL,
                                      NULL, GetModuleHandleW(NULL), NULL);
      HWND embed_child = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 64, 64, host_top, NULL,
                                         GetModuleHandleW(NULL), NULL);
      HWND embed_child2 = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 64, 64, host_top, NULL,
                                          GetModuleHandleW(NULL), NULL);
      CHECK(msg_hwnd != NULL && host_top != NULL && embed_child != NULL && embed_child2 != NULL);
      if (msg_hwnd && host_top && embed_child && embed_child2) {
        ShowWindow(host_top, SW_SHOWNA);
        g_stub_hwnds[0] = msg_hwnd;
        g_stub_hwnds[1] = embed_child;
        View ev;
        ev.kind = 5;
        ev.opts.background_playback = 0;
        ev.wid = 1;
        HWND chosen = browser_create_parent_hwnd(&ev);
        CHECK(chosen != NULL && chosen != msg_hwnd && chosen != embed_child && chosen == ev.hidden_parent_hwnd &&
              web_parent_hwnd_ok(chosen));
        struct LiveEmbedState {
          ComPtr<ICoreWebView2CompositionController> cc;
          HRESULT hr = E_FAIL;
          bool done = false;
          bool abandoned = false;
        };
        auto st = std::make_shared<LiveEmbedState>();
        HRESULT req_hr = e10->CreateCoreWebView2CompositionControllerWithOptions(
            chosen, opts.Get(),
            Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
                [st](HRESULT r, ICoreWebView2CompositionController *c) -> HRESULT {
                  st->hr = r;
                  if (st->abandoned) {
                    ComPtr<ICoreWebView2Controller> late;
                    if (c && SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&late))) && late) late->Close();
                  } else if (SUCCEEDED(r) && c) {
                    st->cc = c;
                  }
                  st->done = true;
                  return S_OK;
                }).Get());
        CHECK(SUCCEEDED(req_hr));
        // Destroy the original embedded child while async creation is in flight: hidden_parent_hwnd must survive
        // without triggering E_ABORT, then hand off cleanly to embed_child2.
        DestroyWindow(embed_child);
        embed_child = NULL;
        g_stub_hwnds[1] = embed_child2;
        if (SUCCEEDED(req_hr)) {
          ULONGLONG edl = GetTickCount64() + 15000;
          while (!st->done && GetTickCount64() < edl) {
            drain_calls_and_messages();
            if (!st->done) wait_for_ui_event(10);
          }
          CHECK(st->done && SUCCEEDED(st->hr) && st->cc != NULL);
          if (!st->done) st->abandoned = true;
        }
        if (st->cc) {
          ComPtr<ICoreWebView2Controller> ectl;
          if (SUCCEEDED(st->cc.As(&ectl)) && ectl) {
            CHECK(SUCCEEDED(ectl->put_ParentWindow(embed_child2)));
            ectl->Close();
          }
          st->cc.Reset();
        }
        destroy_hidden_parent(&ev);
        g_stub_hwnds[0] = g_stub_hwnds[1] = NULL;
      }
      if (embed_child) DestroyWindow(embed_child);
      if (embed_child2) DestroyWindow(embed_child2);
      if (host_top) DestroyWindow(host_top);
      if (msg_hwnd) DestroyWindow(msg_hwnd);
      drain_calls_and_messages();
    }
  }
}

// Where an unbridged site's page and frames may go (site_unbridged_url_ok): its own host's addresses, about:blank,
// about:srcdoc and blob:, nothing else.
static void test_site_unbridged_urls(void) {
  std::wstring own = std::wstring(kSite);
  const std::wstring fine[] = {own, own + L"/", own + L"/document", own + L"?q=1", L"HTTPS://" + own.substr(8) + L"/x",
                               L"about:blank", L"about:blank#x", L"ABOUT:BLANK", L"about:srcdoc", L"About:Srcdoc?a=1",
                               L"blob:null/1234", L"BLOB:" + own + L"/1"};
  for (const auto &u : fine) CHECK(site_unbridged_url_ok(u.c_str()));
  const std::wstring refused[] = {L"", L"https://attacker.example/?leak=1", L"http://attacker.example/",
                                  L"file:///etc/passwd", L"data:text/html,x", L"javascript:alert(1)", L"about:",
                                  L"about:settings", L"about:blank2", L"about:blank/x", L"about:srcdoc2", L"blob:",
                                  L"mailto:a@example.com", L"ftp://a", L"ws://a", L"wss://a", own + L".evil.example/",
                                  own + L"@evil.example/", own + L"#x", L"about:blank\n", L"blob:null/a\r",
                                  own + L"/a\nb", own + L"/a\x7f", own + L"/\tx"};
  for (const auto &u : refused) CHECK(!site_unbridged_url_ok(u.c_str()));
  CHECK(!site_unbridged_url_ok(NULL));
  // (its own requests answered by the app: its host's, no control character in them)
  CHECK(site_unbridged_own_request((own + L"/document").c_str()) && !site_unbridged_own_request((own + L"/a\nb").c_str()));
  CHECK(!site_unbridged_own_request(L"about:blank") && !site_unbridged_own_request(L"https://attacker.example/") &&
        !site_unbridged_own_request(NULL));
}

static int g_pr1_target_vid = 0;
static int g_pr1_ctrl_reqs = 0;
static int g_pr1_made_calls = 0;
static void pr1_count_ctrl_req(int vid) {
  if (vid == g_pr1_target_vid) g_pr1_ctrl_reqs++;
}
static void pr1_count_made(int vid) {
  if (vid == g_pr1_target_vid) g_pr1_made_calls++;
}

class FakeReentryEnv : public ICoreWebView2Environment10 {
 public:
  LONG refs_ = 1;
  std::wstring udf_;
  std::function<HRESULT(ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *)> on_comp_;

  explicit FakeReentryEnv(const std::wstring &udf) : udf_(udf) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2Environment)) {
      *ppv = static_cast<ICoreWebView2Environment *>(this);
    } else if (riid == __uuidof(ICoreWebView2Environment7)) {
      *ppv = static_cast<ICoreWebView2Environment7 *>(this);
    } else if (riid == __uuidof(ICoreWebView2Environment10)) {
      *ppv = static_cast<ICoreWebView2Environment10 *>(this);
    } else {
      *ppv = NULL;
      return E_NOINTERFACE;
    }
    AddRef();
    return S_OK;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs_); }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = (ULONG)InterlockedDecrement(&refs_);
    if (!n) delete this;
    return n;
  }

  // ICoreWebView2Environment
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2Controller(
      HWND, ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateWebResourceResponse(IStream *, int, LPCWSTR, LPCWSTR,
                                                      ICoreWebView2WebResourceResponse **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_BrowserVersionString(LPWSTR *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_NewBrowserVersionAvailable(
      ICoreWebView2NewBrowserVersionAvailableEventHandler *, EventRegistrationToken *) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE remove_NewBrowserVersionAvailable(EventRegistrationToken) override { return S_OK; }

  // ICoreWebView2Environment2..9 stubs required by ICoreWebView2Environment10 inheritance
  HRESULT STDMETHODCALLTYPE CreateWebResourceRequest(LPCWSTR, LPCWSTR, IStream *, LPCWSTR,
                                                     ICoreWebView2WebResourceRequest **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2CompositionController(
      HWND, ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2PointerInfo(ICoreWebView2PointerInfo **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE GetAutomationProviderForWindow(HWND, IUnknown **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_BrowserProcessExited(
      ICoreWebView2BrowserProcessExitedEventHandler *, EventRegistrationToken *) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE remove_BrowserProcessExited(EventRegistrationToken) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE CreatePrintSettings(ICoreWebView2PrintSettings **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_ProcessInfosChanged(
      ICoreWebView2ProcessInfosChangedEventHandler *, EventRegistrationToken *) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE remove_ProcessInfosChanged(EventRegistrationToken) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE GetProcessInfos(ICoreWebView2ProcessInfoCollection **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateContextMenuItem(LPCWSTR, IStream *, COREWEBVIEW2_CONTEXT_MENU_ITEM_KIND,
                                                  ICoreWebView2ContextMenuItem **) override { return E_NOTIMPL; }

  // ICoreWebView2Environment7
  HRESULT STDMETHODCALLTYPE get_UserDataFolder(LPWSTR *value) override {
    if (!value) return E_POINTER;
    size_t bytes = (udf_.size() + 1) * sizeof(wchar_t);
    *value = (LPWSTR)CoTaskMemAlloc(bytes);
    if (!*value) return E_OUTOFMEMORY;
    memcpy(*value, udf_.c_str(), bytes);
    return S_OK;
  }

  // ICoreWebView2Environment10
  class FakeOpts : public ICoreWebView2ControllerOptions {
   public:
    LONG r_ = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
      if (!ppv) return E_POINTER;
      if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2ControllerOptions)) {
        *ppv = static_cast<ICoreWebView2ControllerOptions *>(this);
        AddRef();
        return S_OK;
      }
      *ppv = NULL;
      return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&r_); }
    ULONG STDMETHODCALLTYPE Release() override {
      ULONG n = (ULONG)InterlockedDecrement(&r_);
      if (!n) delete this;
      return n;
    }
    HRESULT STDMETHODCALLTYPE get_ProfileName(LPWSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_ProfileName(LPCWSTR) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_IsInPrivateModeEnabled(BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_IsInPrivateModeEnabled(BOOL) override { return S_OK; }
  };

  HRESULT STDMETHODCALLTYPE CreateCoreWebView2ControllerOptions(ICoreWebView2ControllerOptions **options) override {
    if (!options) return E_POINTER;
    *options = new FakeOpts();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2ControllerWithOptions(
      HWND, ICoreWebView2ControllerOptions *,
      ICoreWebView2CreateCoreWebView2ControllerCompletedHandler *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE CreateCoreWebView2CompositionControllerWithOptions(
      HWND, ICoreWebView2ControllerOptions *,
      ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *handler) override {
    if (on_comp_) return on_comp_(handler);
    return E_FAIL;
  }
};

static std::function<HRESULT(const wchar_t *, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *)>
    g_pr1_env_hook;

static HRESULT pr1_dispatch_create_env(const wchar_t *dir,
                                       ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *cb) {
  if (g_pr1_env_hook) return g_pr1_env_hook(dir, cb);
  return E_FAIL;
}

static void test_cold_start_reentry_doubles(void) {
  D3D_FEATURE_LEVEL fl;
  ID3D11Device *old_dev = g_bg_dev;
  ID3D11DeviceContext *old_ctx = g_bg_ctx;
  void *old_dcomp = g_stub_dcomp, *old_sctx = g_stub_ctx, *old_under = g_stub_under;
  HWND old_hw0 = g_stub_hwnds[0];
  int old_env_state = env_state;
  ComPtr<ICoreWebView2Environment> old_env = env;
  int old_uenv_state = unbridged_env_state;
  ComPtr<ICoreWebView2Environment> old_uenv = unbridged_env;
  int old_ff = g_stub_first_frame_begun;

  if (!g_bg_dev) {
    HRESULT dhr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_bg_dev, &fl,
                                    &g_bg_ctx);
    CHECK(SUCCEEDED(dhr) && g_bg_dev && g_bg_ctx);
  }
  FakeDComp dcomp;
  FakeVisual root;
  HWND hw0 = win_cookie_create_hidden_hwnd();
  g_stub_dcomp = &dcomp;
  g_stub_ctx = g_bg_ctx;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  g_stub_hwnds[0] = hw0;
  g_stub_wid = 0;
  win_test_create_env = pr1_dispatch_create_env;
  win_test_on_ctrl_req = pr1_count_ctrl_req;
  int saved_rt = runtime;
  runtime = 1;

  auto count_fails = [&](int vid) {
    int n = 0;
    for (const auto &p : told)
      if (p.first == vid && p.second == -1) n++;
    return n;
  };

  // A. Drop partition while persistent view awaits async env completion:
  //    drop must fail the old-gen view once with E_ABORT; stale callback must be ignored (0 ctrl reqs).
  {
    std::string part = "reentry-drop-env-" + std::to_string((unsigned)GetCurrentProcessId());
    ComPtr<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> deferred_cb;
    std::wstring captured_dir;
    g_pr1_env_hook = [&](const wchar_t *dir, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *cb) {
      captured_dir = dir ? dir : L"";
      deferred_cb = cb;
      return S_OK;
    };
    told.clear();
    g_pr1_target_vid = next_vid + 1;
    g_pr1_ctrl_reqs = 0;
    U16Arg open_u("http://127.0.0.1/\n{\"partition\":\"" + part + "\",\"persistent\":true}");
    int pv = mb_host_view_open(5, open_u.ptr());
    CHECK(pv > 0 && deferred_cb != NULL);
    U16Arg part_u(part);
    mb_host_browser_drop_partition(part_u.ptr());
    View *v = find(pv);
    CHECK(v && v->failed == 1 && count_fails(pv) == 1);
    if (deferred_cb) {
      ComPtr<FakeReentryEnv> fe;
      fe.Attach(new FakeReentryEnv(captured_dir));
      deferred_cb->Invoke(S_OK, static_cast<ICoreWebView2Environment *>(fe.Get()));
    }
    CHECK(count_fails(pv) == 1 && g_pr1_ctrl_reqs == 0);
    mb_host_view_close(pv);
    drain_calls_and_messages();
  }

  // B. Drop re-entering during ensure_kept_env() and make_env() for cookie jobs:
  //    dropped front job must finish with "partition dropped" and next job must progress.
  {
    std::string ppart = "reentry-cookie-kept-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg ppu(ppart);
    U16Arg ck("[{\"i\":0,\"name\":\"c\",\"value\":\"v\",\"domain\":\"example.com\",\"path\":\"/\",\"secure\":true}]");
    int calls = 0;
    g_pr1_env_hook = [&](const wchar_t *, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *) -> HRESULT {
      if (++calls == 1) {
        mb_host_browser_drop_partition(ppu.ptr());
        return S_OK;
      }
      return E_FAIL;
    };
    g_posted_system.clear();
    int32_t j1 = mb_host_browser_set_cookies_async(ppu.ptr(), 1, 0, ck.ptr());
    int32_t j2 = mb_host_browser_set_cookies_async(ppu.ptr(), 1, 0, ck.ptr());
    std::string m1, m2;
    bool g1 = wait_for_msg("\"id\":" + std::to_string(j1), 5000, m1);
    bool g2 = wait_for_msg("\"id\":" + std::to_string(j2), 5000, m2);
    printf("  reentry cookie kept: j1=%s j2=%s\n", m1.c_str(), m2.c_str());
    CHECK(g1 && m1.find("partition dropped") != std::string::npos);
    CHECK(g2 && m2.find("\"ok\":false") != std::string::npos);
    mb_host_browser_drop_partition(ppu.ptr());
    drain_calls_and_messages();

    env_state = 0;
    env.Reset();
    std::string epart = "reentry-cookie-eph-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg epu(epart);
    ComPtr<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> eph_cb;
    int ecalls = 0;
    g_pr1_env_hook = [&](const wchar_t *, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *cb) -> HRESULT {
      if (++ecalls == 1) {
        eph_cb = cb;
        mb_host_browser_drop_partition(epu.ptr());
        return S_OK;
      }
      return E_FAIL;
    };
    g_posted_system.clear();
    int32_t e1 = mb_host_browser_set_cookies_async(epu.ptr(), 0, 0, ck.ptr());
    int32_t e2 = mb_host_browser_set_cookies_async(epu.ptr(), 0, 0, ck.ptr());
    std::string em1, em2;
    bool eg1 = wait_for_msg("\"id\":" + std::to_string(e1), 5000, em1);
    if (eph_cb) eph_cb->Invoke(E_FAIL, NULL);
    bool eg2 = wait_for_msg("\"id\":" + std::to_string(e2), 5000, em2);
    printf("  reentry cookie eph: e1=%s e2=%s\n", em1.c_str(), em2.c_str());
    CHECK(eg1 && em1.find("partition dropped") != std::string::npos);
    CHECK(eg2 && em2.find("\"ok\":false") != std::string::npos);
    mb_host_browser_drop_partition(epu.ptr());
    drain_calls_and_messages();
  }

  // C. Two deferred (make_after_frame) persistent views: cookie env completion must not start them early;
  //    inline completion in mb_views_after_first_frame() closing the sibling must not UAF.
  {
    g_stub_first_frame_begun = 0;
    std::string part = "reentry-deferred-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg part_u(part);
    U16Arg open_u("http://127.0.0.1/\n{\"partition\":\"" + part + "\",\"persistent\":true}");
    int d1 = mb_host_view_open(5, open_u.ptr());
    int d2 = mb_host_view_open(5, open_u.ptr());
    CHECK(d1 > 0 && d2 > 0);
    g_pr1_target_vid = d1;
    g_pr1_ctrl_reqs = 0;
    g_pr1_env_hook = [&](const wchar_t *dir, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *cb) {
      ComPtr<FakeReentryEnv> fe;
      fe.Attach(new FakeReentryEnv(dir ? dir : L""));
      fe->on_comp_ = [d2](ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *) {
        mb_host_view_close(d2);
        return E_FAIL;
      };
      return cb->Invoke(S_OK, static_cast<ICoreWebView2Environment *>(fe.Get()));
    };
    kept_envs.erase(part);
    ensure_kept_env(part);
    CHECK(g_pr1_ctrl_reqs == 0 && find(d1)->make_after_frame && find(d2)->make_after_frame);
    kept_envs.erase(part);
    g_stub_first_frame_begun = 1;
    mb_views_after_first_frame();
    CHECK(g_pr1_ctrl_reqs == 1 && find(d2) == NULL);
    mb_host_view_close(d1);
    mb_host_browser_drop_partition(part_u.ptr());
    drain_calls_and_messages();
  }

  // D. Actual default env failure fails the pending default view while independent persistent and
  //    unbridged views stay pending without failing.
  {
    env_state = 0;
    env.Reset();
    unbridged_env_state = 0;
    unbridged_env.Reset();
    ComPtr<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> def_cb, p_cb, u_cb;
    g_pr1_env_hook = [&](const wchar_t *dir, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *cb) {
      std::wstring d = dir ? dir : L"";
      if (d.find(L"browser-partitions") != std::wstring::npos) p_cb = cb;
      else if (d.find(L"-unbridged") != std::wstring::npos) u_cb = cb;
      else def_cb = cb;
      return S_OK;
    };
    std::string part = "reentry-def-fail-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg p_open("http://127.0.0.1/\n{\"partition\":\"" + part + "\",\"persistent\":true}");
    U16Arg u_open("/\n{\"bridged\":false}");
    U16Arg e_open("http://127.0.0.1/\n{\"partition\":\"reentry-eph-def\"}");
    int pv = mb_host_view_open(5, p_open.ptr());
    int uv = mb_host_view_open(3, u_open.ptr());
    int ev = mb_host_view_open(5, e_open.ptr());
    CHECK(pv > 0 && uv > 0 && ev > 0 && p_cb && u_cb && def_cb);
    def_cb->Invoke(E_FAIL, NULL);
    CHECK(env_state == -1);
    CHECK(find(ev) && find(ev)->failed == 1);
    CHECK(find(pv) && find(pv)->failed == 0);
    CHECK(find(uv) && find(uv)->failed == 0);
    mb_host_view_close(pv);
    mb_host_view_close(uv);
    mb_host_view_close(ev);
    U16Arg part_u(part);
    mb_host_browser_drop_partition(part_u.ptr());
    drain_calls_and_messages();
  }

  g_pr1_env_hook = nullptr;
  win_test_create_env = NULL;
  win_test_on_ctrl_req = NULL;
  runtime = saved_rt;
  env_state = old_env_state;
  env = old_env;
  unbridged_env_state = old_uenv_state;
  unbridged_env = old_uenv;
  g_stub_first_frame_begun = old_ff;
  g_stub_dcomp = old_dcomp;
  g_stub_ctx = old_sctx;
  g_stub_under = old_under;
  g_stub_hwnds[0] = old_hw0;
  DestroyWindow(hw0);
  told.clear();
  stoods.clear();
  for (FakeSurface *s : g_fake_surfaces) delete s;
  for (FakeScale *s : g_fake_scales) delete s;
  for (FakeRectClip *c : g_fake_clips) delete c;
  for (FakeVisual *f : g_fake_visuals) delete f;
  g_fake_surfaces.clear();
  g_fake_scales.clear();
  g_fake_clips.clear();
  g_fake_visuals.clear();
  if (!old_dev && g_bg_ctx) { g_bg_ctx->Release(); g_bg_ctx = NULL; }
  if (!old_dev && g_bg_dev) { g_bg_dev->Release(); g_bg_dev = NULL; }
}

// A partition with nothing kept on the device is dropped without a tombstone, a folder or a deletion; one that has
// something kept, or is about to, still has its tombstone written before anything of it is deleted.
static void test_drop_nothing_kept(void) {
  std::string tag = std::to_string((unsigned)GetCurrentProcessId());
  auto there = [](const std::wstring &p) { return GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES; };
  auto drop = [](const std::string &p) {
    U16Arg u(p);
    mb_host_browser_drop_partition(u.ptr());
  };
  auto gone = [&](const std::string &p) {  // (its deletion ended: tombstone and folder removed)
    std::string hex = kept_hex(p);
    for (int i = 0; i < 200 && kept_deleting.count(hex); i++) {
      drain_calls_and_messages();
      Sleep(10);
    }
    return !kept_deleting.count(hex) && !there(kept_dir_hex(hex)) && !there(kept_tomb(hex));
  };
  auto deleting = [&](const std::string &p) {  // (asked before anything is pumped: a deletion's end is told by a call)
    std::string hex = kept_hex(p);
    return kept_deleting.count(hex) && kept_deleting_now.count(hex) && there(kept_tomb(hex));
  };
  auto make_dir = [](const std::string &p) {
    std::wstring dir = kept_dir(p);
    int r = SHCreateDirectoryExW(NULL, dir.c_str(), NULL);
    return r == ERROR_SUCCESS || r == ERROR_ALREADY_EXISTS || r == ERROR_FILE_EXISTS;
  };
  auto make_tomb = [](const std::string &p) {
    HANDLE f = CreateFileW(kept_tomb(kept_hex(p)).c_str(), GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f != INVALID_HANDLE_VALUE) CloseHandle(f);
    return f != INVALID_HANDLE_VALUE;
  };
  auto ms = [] {
    LARGE_INTEGER n, f;
    QueryPerformanceCounter(&n);
    QueryPerformanceFrequency(&f);
    return (double)n.QuadPart * 1000 / (double)f.QuadPart;
  };
  auto old_make = win_test_create_env;
  auto old_hook = g_pr1_env_hook;
  bool old_swept = kept_swept;
  win_test_create_env = pr1_dispatch_create_env;
  ComPtr<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler> asked;
  g_pr1_env_hook = [&](const wchar_t *, ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *cb) {
    asked = cb;
    return S_OK;
  };

  // 1. Never kept: nothing written, nothing deleted; its data in this run's memory let go of all the same.
  std::string p = "drop-none-" + tag, hex = kept_hex(p);
  unsigned gen = browser_gen_of(p);
  drop(p);
  CHECK(!kept_deleting.count(hex) && !kept_deleting_now.count(hex) && !there(kept_tomb(hex)) && !there(kept_dir(p)));
  CHECK(browser_gen_of(p) != gen);
  CHECK(!kept_being_deleted(p));  // (kept from now on, where a browser of it asks)

  // 2. The same name kept after: its environment being made (its folder there, no answer yet), then dropped.
  ensure_kept_env(p);
  CHECK(asked && kept_envs.count(p) && kept_envs[p].state == 1 && there(kept_dir(p)));
  drop(p);
  CHECK(deleting(p) && !kept_envs.count(p));
  CHECK(gone(p));
  asked.Reset();
  // (being made, its folder taken away meanwhile: still about to be kept)
  ensure_kept_env(p);
  CHECK(asked && RemoveDirectoryW(kept_dir(p).c_str()));
  drop(p);
  CHECK(deleting(p));
  // (and dropped again while being deleted, its tombstone not to be had: counted, the deletion done again)
  unsigned drops = kept_drops[hex];
  CHECK(DeleteFileW(kept_tomb(hex).c_str()));
  drop(p);
  CHECK(kept_drops[hex] == drops + 1);
  CHECK(gone(p));
  asked.Reset();

  // 3. Kept by a run before, no browser of it opened in this one.
  p = "drop-before-" + tag;
  CHECK(make_dir(p));
  drop(p);
  CHECK(deleting(p));
  CHECK(gone(p));

  // 4. A deletion a run before did not finish, not swept yet: taken up by this drop.
  p = "drop-unswept-" + tag;
  CHECK(make_dir(p) && make_tomb(p));
  kept_swept = false;
  drop(p);
  CHECK(deleting(p));
  CHECK(gone(p));
  // (its tombstone alone left, and one the sweep did not see)
  CHECK(make_tomb(p));
  CHECK(kept_swept);
  drop(p);
  CHECK(deleting(p));
  CHECK(gone(p));

  // What a drop takes of the main thread, told.
  const int kTimes = 50;
  double none = 0, kept = 0;
  for (int i = 0; i < kTimes; i++) {
    std::string q = "drop-time-" + std::to_string(i) + "-" + tag;
    double t0 = ms();
    drop(q);
    none += ms() - t0;
    CHECK(gone(q));
    CHECK(make_dir(q));
    t0 = ms();
    drop(q);
    kept += ms() - t0;
    CHECK(gone(q));
  }
  printf("win_views_cookie_test: a partition dropped in %.3f ms with nothing kept, %.3f ms with a folder (mean of %d)\n",
         none / kTimes, kept / kTimes, kTimes);

  g_pr1_env_hook = old_hook;
  win_test_create_env = old_make;
  kept_swept = old_swept;
}

// Regression for persistent cold-start re-entry, unbridged re-entry, and default-env isolation.
static void test_cold_start_reentry(void) {
  test_cold_start_reentry_doubles();
  test_drop_nothing_kept();
  LPWSTR ver = NULL;
  HRESULT vhr = GetAvailableCoreWebView2BrowserVersionString(runtime_dir(), &ver);
  if (FAILED(vhr) || !ver || !*ver) {
    if (ver) CoTaskMemFree(ver);
    return;
  }
  CoTaskMemFree(ver);

  D3D_FEATURE_LEVEL fl;
  HRESULT dhr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_bg_dev, &fl,
                                  &g_bg_ctx);
  CHECK(SUCCEEDED(dhr) && g_bg_dev && g_bg_ctx);
  if (FAILED(dhr) || !g_bg_dev || !g_bg_ctx) return;
  FakeDComp dcomp;
  FakeVisual root, side;
  HWND hw0 = win_cookie_create_hidden_hwnd();
  HWND hw1 = win_cookie_create_hidden_hwnd();
  g_stub_dcomp = &dcomp;
  g_stub_ctx = g_bg_ctx;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  g_side_under = static_cast<IDCompositionVisual *>(&side);
  g_stub_hwnds[0] = hw0;
  g_stub_hwnds[1] = hw1;
  g_stub_wid = 0;
  win_test_on_ctrl_req = pr1_count_ctrl_req;
  win_test_on_made = pr1_count_made;

  // Local loopback HTTP server so cold-start navigation checks do not depend on external network.
  WSADATA wsa;
  bool wsa_ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  CHECK(wsa_ok);
  SOCKET ls = wsa_ok ? socket(AF_INET, SOCK_STREAM, IPPROTO_TCP) : INVALID_SOCKET;
  CHECK(ls != INVALID_SOCKET);
  sockaddr_in la = {};
  la.sin_family = AF_INET;
  la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  la.sin_port = 0;
  int la_len = (int)sizeof la;
  u_long nonblocking = 1;
  bool listening = ls != INVALID_SOCKET && bind(ls, (sockaddr *)&la, sizeof la) == 0 &&
                   getsockname(ls, (sockaddr *)&la, &la_len) == 0 && listen(ls, 8) == 0 &&
                   ioctlsocket(ls, FIONBIO, &nonblocking) == 0;
  CHECK(listening);
  std::string local_url = "http://127.0.0.1:" + std::to_string(listening ? ntohs(la.sin_port) : 0) + "/";
  auto serve_local = [&]() {
    if (!listening) return;
    static const char kBody[] = "<title>ok</title><body>ok</body>";
    std::string resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
                       std::to_string(sizeof(kBody) - 1) + "\r\nConnection: close\r\n\r\n" + kBody;
    for (;;) {
      SOCKET c = accept(ls, NULL, NULL);
      if (c == INVALID_SOCKET) break;
      char req_buf[1024];
      for (int tries = 0; tries < 50; tries++) {
        int n = recv(c, req_buf, (int)sizeof req_buf, 0);
        if (n >= 0) break;
        if (WSAGetLastError() == WSAEWOULDBLOCK) Sleep(1);
        else break;
      }
      send(c, resp.data(), (int)resp.size(), 0);
      shutdown(c, SD_SEND);
      closesocket(c);
    }
  };

  // 1. Cold-start persistent browser with invalid default data dir (INVAR_DATA_DIR_ONLY=1):
  //    MUST NOT call make_env() (env_state stays 0), MUST issue exactly 1 controller request,
  //    MUST invoke made() exactly once, and MUST navigate past about:blank.
  {
    int saved_only = g_stub_data_dir_only;
    const wchar_t *saved_said = g_stub_data_said;
    g_stub_data_dir_only = 1;
    g_stub_data_said = L"bad-relative";
    std::string ppart = "cold-persist-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg p_open(local_url + "\n{\"partition\":\"" + ppart + "\",\"persistent\":true}");
    g_pr1_target_vid = next_vid + 1;
    g_pr1_ctrl_reqs = g_pr1_made_calls = 0;
    int pv = mb_host_view_open(5, p_open.ptr());
    CHECK(pv > 0 && env_state == 0);
    g_stub_wid = 1;
    mb_host_view_place(pv, 0, 0, 640, 480, 0, 0, 640, 480, 0, 0, 0, 0, 1);
    g_stub_wid = 0;
    ULONGLONG dl = GetTickCount64() + 25000;
    while (GetTickCount64() < dl) {
      serve_local();
      drain_calls_and_messages();
      View *v = find(pv);
      if (v && (v->loaded || v->failed)) break;
      wait_for_ui_event(10);
    }
    View *v1 = find(pv);
    LPWSTR src1 = NULL;
    if (v1 && v1->web) v1->web->get_Source(&src1);
    std::string s1 = src1 ? utf8(src1) : "(null)";
    CoTaskMemFree(src1);
    printf("  cold persist: env_state=%d ctrl_reqs=%d made=%d loaded=%d failed=%d src=%s\n",
           env_state, g_pr1_ctrl_reqs, g_pr1_made_calls, v1 ? v1->loaded : -1, v1 ? v1->failed : -1, s1.c_str());
    CHECK(v1 && !v1->failed && v1->loaded && s1 != "about:blank");
    CHECK(g_pr1_ctrl_reqs == 1 && g_pr1_made_calls == 1);
    CHECK(env_state == 0);
    mb_host_view_close(pv);
    U16Arg pp_u(ppart);
    mb_host_browser_drop_partition(pp_u.ptr());
    drain_calls_and_messages();
    g_stub_data_dir_only = saved_only;
    g_stub_data_said = saved_said;
    // Restore env_state=0 if the broken pre-fix path failed it, so later tests still run.
    if (env_state == -1) env_state = 0;
  }

  // 2. Cold-start persistent browser while default env already exists (env_state == 2):
  //    ensure_kept_env() synchronously invokes its callback once the WebView2 loader is initialized.
  {
    if (env_state == 0) make_env();
    ULONGLONG dl = GetTickCount64() + 15000;
    while (env_state == 1 && GetTickCount64() < dl) {
      drain_calls_and_messages();
      wait_for_ui_event(10);
    }
    CHECK(env_state == 2);
    std::string ppart2 = "cold-persist2-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg p_open2(local_url + "\n{\"partition\":\"" + ppart2 + "\",\"persistent\":true}");
    g_pr1_target_vid = next_vid + 1;
    g_pr1_ctrl_reqs = g_pr1_made_calls = 0;
    int pv2 = mb_host_view_open(5, p_open2.ptr());
    CHECK(pv2 > 0);
    dl = GetTickCount64() + 20000;
    while (GetTickCount64() < dl) {
      serve_local();
      drain_calls_and_messages();
      View *v = find(pv2);
      if (v && (v->loaded || v->failed)) break;
      wait_for_ui_event(10);
    }
    View *v2 = find(pv2);
    LPWSTR src2 = NULL;
    if (v2 && v2->web) v2->web->get_Source(&src2);
    std::string s2 = src2 ? utf8(src2) : "(null)";
    CoTaskMemFree(src2);
    printf("  cold persist (env ready): ctrl_reqs=%d made=%d loaded=%d failed=%d src=%s\n",
           g_pr1_ctrl_reqs, g_pr1_made_calls, v2 ? v2->loaded : -1, v2 ? v2->failed : -1, s2.c_str());
    CHECK(v2 && !v2->failed && v2->loaded && s2 != "about:blank");
    CHECK(g_pr1_ctrl_reqs == 1 && g_pr1_made_calls == 1);
    mb_host_view_close(pv2);
    U16Arg pp_u2(ppart2);
    mb_host_browser_drop_partition(pp_u2.ptr());
    drain_calls_and_messages();
  }

  // 3. Cold-start unbridged site (ensure_unbridged_env synchronous re-entry):
  //    MUST issue exactly 1 controller request and invoke made() exactly once.
  {
    U16Arg u_open("/\n{\"bridged\":false}");
    g_pr1_target_vid = next_vid + 1;
    g_pr1_ctrl_reqs = g_pr1_made_calls = 0;
    int uv = mb_host_view_open(3, u_open.ptr());
    CHECK(uv > 0);
    ULONGLONG dl = GetTickCount64() + 20000;
    while (GetTickCount64() < dl) {
      drain_calls_and_messages();
      View *v = find(uv);
      if (v && (v->web || v->failed)) break;
      wait_for_ui_event(10);
    }
    printf("  cold unbridged: ctrl_reqs=%d made=%d unbridged_env_state=%d\n",
           g_pr1_ctrl_reqs, g_pr1_made_calls, unbridged_env_state);
    CHECK(g_pr1_ctrl_reqs == 1 && g_pr1_made_calls == 1);
    mb_host_view_close(uv);
    drain_calls_and_messages();
  }

  if (ls != INVALID_SOCKET) closesocket(ls);
  if (wsa_ok) WSACleanup();
  win_test_on_ctrl_req = NULL;
  win_test_on_made = NULL;
  DestroyWindow(hw0);
  DestroyWindow(hw1);
  g_stub_hwnds[0] = g_stub_hwnds[1] = NULL;
  g_stub_dcomp = g_stub_ctx = g_stub_under = NULL;
  g_side_under = NULL;
  g_stub_wid = 0;
  told.clear();
  stoods.clear();
  for (FakeSurface *s : g_fake_surfaces) delete s;
  for (FakeScale *s : g_fake_scales) delete s;
  for (FakeRectClip *c : g_fake_clips) delete c;
  for (FakeVisual *f : g_fake_visuals) delete f;
  g_fake_surfaces.clear();
  g_fake_scales.clear();
  g_fake_clips.clear();
  g_fake_visuals.clear();
  g_bg_ctx->Release();
  g_bg_dev->Release();
  g_bg_ctx = NULL;
  g_bg_dev = NULL;
}

static void test_ephemeral_comp_ctrl_and_reverse_order(void) {
  if (!env) return;
  D3D_FEATURE_LEVEL fl;
  HRESULT dhr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, NULL, 0, D3D11_SDK_VERSION, &g_bg_dev, &fl,
                                  &g_bg_ctx);
  CHECK(SUCCEEDED(dhr) && g_bg_dev && g_bg_ctx);
  if (FAILED(dhr) || !g_bg_dev || !g_bg_ctx) return;
  FakeDComp dcomp;
  FakeVisual root;
  HWND live_hwnd = win_cookie_create_hidden_hwnd();
  CHECK(live_hwnd != NULL);
  g_stub_dcomp = &dcomp;
  g_stub_ctx = g_bg_ctx;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  g_stub_hwnds[0] = live_hwnd;
  g_stub_wid = 0;

  // D2_comp. Open live ephemeral view via production mb_host_view_open(5, ...) (CompositionController + made() +
  //     RootVisualTarget + Navigate) -> import via browser_set_cookies_async -> close last live view ->
  //     query MUST STILL observe the imported cookie -> drop MUST close & release the anchor HWND and clear cookies.
  {
    std::string epart2 = "win-e2e-eph-comp-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg epu2(epart2);
    U16Arg e_open("http://127.0.0.1/\n{\"partition\":\"" + epart2 + "\"}");
    int evid = mb_host_view_open(5, e_open.ptr());
    CHECK(evid > 0);
    ULONGLONG dl = GetTickCount64() + 15000;
    while (GetTickCount64() < dl) {
      drain_calls_and_messages();
      View *v = find(evid);
      if (v && (v->web || v->failed)) break;
      wait_for_ui_event(10);
    }
    View *lv = find(evid);
    CHECK(lv && lv->comp != NULL && lv->ctl != NULL && lv->web != NULL && !lv->failed);

    std::string live_seed =
        "[{\"i\":0,\"name\":\"live_eph\",\"value\":\"LIVEV1\",\"domain\":\"example.com\",\"path\":\"/\","
        "\"secure\":true,\"httpOnly\":true,\"sameSite\":\"lax\"}]";
    U16Arg ls_u(live_seed);
    g_posted_system.clear();
    int32_t lset = mb_host_browser_set_cookies_async(epu2.ptr(), 0, 0, ls_u.ptr());
    std::string m_lset;
    bool got_lset = wait_for_msg("\"id\":" + std::to_string(lset), 20000, m_lset);
    printf("  live eph-comp set (via mb_host_view_open): %s\n", m_lset.c_str());
    CHECK(got_lset && m_lset.find("\"ok\":true") != std::string::npos &&
          m_lset.find("\"written\":1") != std::string::npos);

    auto anchor_it = win_ephemeral_anchors.find(epart2);
    HWND anchor_hwnd = (anchor_it != win_ephemeral_anchors.end()) ? anchor_it->second.hwnd : NULL;
    CHECK(anchor_hwnd != NULL && IsWindow(anchor_hwnd));

    mb_host_view_close(evid);
    drain_calls_and_messages();

    // Query after closing the last tab MUST still see "live_eph"!
    g_posted_system.clear();
    int32_t lget = mb_host_browser_get_cookies(epu2.ptr(), 0);
    std::string m_lget;
    ULONGLONG t_lget = GetTickCount64();
    bool got_lget = wait_for_msg("\"id\":" + std::to_string(lget), 15000, m_lget);
    printf("  live eph-after-close get (%llu ms): %s\n", GetTickCount64() - t_lget, m_lget.c_str());
    CHECK(got_lget && m_lget.find("\"ok\":true") != std::string::npos &&
          m_lget.find("\"live_eph\"") != std::string::npos && m_lget.find("LIVEV1") == std::string::npos);

    mb_host_browser_drop_partition(epu2.ptr());
    CHECK(win_ephemeral_anchors.find(epart2) == win_ephemeral_anchors.end());
    CHECK(anchor_hwnd == NULL || !IsWindow(anchor_hwnd));
    g_posted_system.clear();
    int32_t lget2 = mb_host_browser_get_cookies(epu2.ptr(), 0);
    std::string m_lget2;
    CHECK(wait_for_msg("\"id\":" + std::to_string(lget2), 5000, m_lget2) &&
          m_lget2.find("\"ok\":true") != std::string::npos &&
          m_lget2.find("\"cookies\":[]") != std::string::npos);
  }

  // D2b. Ephemeral reverse order: set cookie with 0 views open -> verify anchor HWND exists ->
  //      open a live browser via mb_host_view_open(5, ...) -> verify it sees the cookie ->
  //      close live & drop partition -> verify anchor HWND destroyed & removed.
  {
    std::string epart3 = "win-e2e-eph-rev-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg epu3(epart3);
    std::string rev_seed =
        "[{\"i\":0,\"name\":\"rev_eph\",\"value\":\"REVV1\",\"domain\":\"example.com\",\"path\":\"/\","
        "\"secure\":true,\"httpOnly\":true,\"sameSite\":\"lax\"}]";
    U16Arg rs_u(rev_seed);
    g_posted_system.clear();
    int32_t rset = mb_host_browser_set_cookies_async(epu3.ptr(), 0, 0, rs_u.ptr());
    std::string m_rset;
    bool got_rset = wait_for_msg("\"id\":" + std::to_string(rset), 20000, m_rset);
    printf("  live eph-rev set: %s\n", m_rset.c_str());
    CHECK(got_rset && m_rset.find("\"ok\":true") != std::string::npos && m_rset.find("\"written\":1") != std::string::npos);
    auto anchor_it = win_ephemeral_anchors.find(epart3);
    HWND anchor_hwnd = (anchor_it != win_ephemeral_anchors.end()) ? anchor_it->second.hwnd : NULL;
    CHECK(anchor_hwnd != NULL && IsWindow(anchor_hwnd));

    U16Arg r_open("http://127.0.0.1/\n{\"partition\":\"" + epart3 + "\"}");
    int rvid = mb_host_view_open(5, r_open.ptr());
    CHECK(rvid > 0);
    ULONGLONG dl = GetTickCount64() + 15000;
    while (GetTickCount64() < dl) {
      drain_calls_and_messages();
      View *v = find(rvid);
      if (v && (v->web || v->failed)) break;
      wait_for_ui_event(10);
    }
    View *rv = find(rvid);
    printf("  live eph-rev open via mb_host_view_open: web=%p failed=%d\n",
           rv ? (void *)rv->web.Get() : NULL, rv ? rv->failed : -1);
    CHECK(rv && rv->web != NULL && !rv->failed);
    if (rv && rv->web) {
      ComPtr<ICoreWebView2_2> w2;
      ComPtr<ICoreWebView2CookieManager> cm;
      struct D2bCkRes {
        bool done = false;
        bool saw_rev = false;
      };
      auto ck_res = std::make_shared<D2bCkRes>();
      if (SUCCEEDED(rv->web.As(&w2)) && SUCCEEDED(w2->get_CookieManager(&cm)) && cm) {
        HRESULT ghr = cm->GetCookies(L"", Callback<ICoreWebView2GetCookiesCompletedHandler>(
                                              [ck_res](HRESULT r, ICoreWebView2CookieList *list) -> HRESULT {
                                                if (SUCCEEDED(r) && list) {
                                                  std::vector<WinCookieObserved> recs;
                                                  std::string err;
                                                  if (win_cookie_read_list(list, recs, err, false)) {
                                                    for (const auto &rec : recs)
                                                      if (rec.name_utf8 == "rev_eph") ck_res->saw_rev = true;
                                                  }
                                                }
                                                ck_res->done = true;
                                                return S_OK;
                                              }).Get());
        CHECK(SUCCEEDED(ghr));
        if (SUCCEEDED(ghr)) {
          dl = GetTickCount64() + 10000;
          while (!ck_res->done && GetTickCount64() < dl) {
            drain_calls_and_messages();
            if (!ck_res->done) wait_for_ui_event(10);
          }
        }
      }
      CHECK(ck_res->done && ck_res->saw_rev);
    }
    mb_host_view_close(rvid);
    mb_host_browser_drop_partition(epu3.ptr());
    CHECK(win_ephemeral_anchors.find(epart3) == win_ephemeral_anchors.end());
    CHECK(anchor_hwnd == NULL || !IsWindow(anchor_hwnd));
    drain_calls_and_messages();
  }

  g_stub_dcomp = g_stub_ctx = g_stub_under = NULL;
  g_stub_hwnds[0] = NULL;
  DestroyWindow(live_hwnd);
  told.clear();
  stoods.clear();
  for (FakeSurface *s : g_fake_surfaces) delete s;
  for (FakeScale *s : g_fake_scales) delete s;
  for (FakeRectClip *c : g_fake_clips) delete c;
  for (FakeVisual *f : g_fake_visuals) delete f;
  g_fake_surfaces.clear();
  g_fake_scales.clear();
  g_fake_clips.clear();
  g_fake_visuals.clear();
  g_bg_ctx->Release();
  g_bg_dev->Release();
  g_bg_ctx = NULL;
  g_bg_dev = NULL;
}

class FakeShutdownCtrl : public ICoreWebView2Controller {
 public:
  LONG refs_ = 1;
  int close_calls = 0;
  std::function<void()> on_close;

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2Controller)) {
      *ppv = static_cast<ICoreWebView2Controller *>(this);
      AddRef();
      return S_OK;
    }
    *ppv = NULL;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs_); }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = (ULONG)InterlockedDecrement(&refs_);
    if (!n) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE get_IsVisible(BOOL *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE put_IsVisible(BOOL) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE get_Bounds(RECT *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE put_Bounds(RECT) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE get_ZoomFactor(double *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE put_ZoomFactor(double) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE add_ZoomFactorChanged(ICoreWebView2ZoomFactorChangedEventHandler *,
                                                    EventRegistrationToken *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_ZoomFactorChanged(EventRegistrationToken) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE SetBoundsAndZoomFactor(RECT, double) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE add_MoveFocusRequested(ICoreWebView2MoveFocusRequestedEventHandler *,
                                                     EventRegistrationToken *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_MoveFocusRequested(EventRegistrationToken) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE add_GotFocus(ICoreWebView2FocusChangedEventHandler *,
                                           EventRegistrationToken *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_GotFocus(EventRegistrationToken) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE add_LostFocus(ICoreWebView2FocusChangedEventHandler *,
                                            EventRegistrationToken *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_LostFocus(EventRegistrationToken) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE add_AcceleratorKeyPressed(ICoreWebView2AcceleratorKeyPressedEventHandler *,
                                                      EventRegistrationToken *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_AcceleratorKeyPressed(EventRegistrationToken) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE get_ParentWindow(HWND *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE put_ParentWindow(HWND) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE NotifyParentWindowPositionChanged(void) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE Close(void) override {
    close_calls++;
    if (on_close) on_close();
    return S_OK;
  }
  HRESULT STDMETHODCALLTYPE get_CoreWebView2(ICoreWebView2 **) override { return E_NOTIMPL; }
};

class FakeShutdownCompCtrl : public ICoreWebView2CompositionController {
 public:
  LONG refs_ = 1;
  ComPtr<FakeShutdownCtrl> ctrl_;

  explicit FakeShutdownCompCtrl(const ComPtr<FakeShutdownCtrl> &ctrl) : ctrl_(ctrl) {}

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **ppv) override {
    if (!ppv) return E_POINTER;
    if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2CompositionController)) {
      *ppv = static_cast<ICoreWebView2CompositionController *>(this);
      AddRef();
      return S_OK;
    }
    if (riid == __uuidof(ICoreWebView2Controller) && ctrl_) {
      return ctrl_->QueryInterface(riid, ppv);
    }
    *ppv = NULL;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs_); }
  ULONG STDMETHODCALLTYPE Release() override {
    ULONG n = (ULONG)InterlockedDecrement(&refs_);
    if (!n) delete this;
    return n;
  }
  HRESULT STDMETHODCALLTYPE get_RootVisualTarget(IUnknown **) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE put_RootVisualTarget(IUnknown *) override { return S_OK; }
  HRESULT STDMETHODCALLTYPE SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS,
                                           UINT32, POINT) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE SendPointerInput(COREWEBVIEW2_POINTER_EVENT_KIND,
                                             ICoreWebView2PointerInfo *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_Cursor(HCURSOR *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE get_SystemCursorId(UINT32 *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE add_CursorChanged(ICoreWebView2CursorChangedEventHandler *,
                                              EventRegistrationToken *) override { return E_NOTIMPL; }
  HRESULT STDMETHODCALLTYPE remove_CursorChanged(EventRegistrationToken) override { return S_OK; }
};

#ifdef MB_WIN_VIEWS_EXIT_DLL
struct ExitCtrlRes {
  bool done = false;
  bool abandoned = false;
  std::atomic<int> late_closed{0};
  HRESULT hr = E_FAIL;
  ComPtr<ICoreWebView2CompositionController> comp;
  ComPtr<ICoreWebView2Controller> ctrl;
};

struct ExitNavRes {
  bool done = false;
  BOOL ok = FALSE;
  COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
};

static int exit_dll_exercise_env(ICoreWebView2Environment *target_env, HWND hw, BOOL in_private,
                                 const wchar_t *profile, const char *label, ULONGLONG child_dl,
                                 std::shared_ptr<ExitCtrlRes> *res_out) {
  ComPtr<ICoreWebView2Environment10> e10;
  ComPtr<ICoreWebView2ControllerOptions> opts;
  if (!target_env || FAILED(target_env->QueryInterface(IID_PPV_ARGS(&e10))) || !e10) return 10;
  if (FAILED(e10->CreateCoreWebView2ControllerOptions(&opts)) || !opts) return 11;
  if (FAILED(opts->put_IsInPrivateModeEnabled(in_private))) return 12;
  if (FAILED(opts->put_ProfileName(profile))) return 13;
  auto res = std::make_shared<ExitCtrlRes>();
  if (res_out) *res_out = res;
  HRESULT req_hr = e10->CreateCoreWebView2CompositionControllerWithOptions(
      hw, opts.Get(),
      Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
          [res](HRESULT r, ICoreWebView2CompositionController *c) -> HRESULT {
            if (res->abandoned) {
              if (c) {
                ComPtr<ICoreWebView2Controller> late_ctrl;
                if (SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&late_ctrl))) && late_ctrl) {
                  late_ctrl->Close();
                  res->late_closed.store(1);
                }
              }
              return S_OK;
            }
            res->hr = r;
            res->comp = c;
            if (SUCCEEDED(r) && c) {
              c->QueryInterface(IID_PPV_ARGS(&res->ctrl));
            }
            res->done = true;
            return S_OK;
          }).Get());
  if (FAILED(req_hr)) {
    res->abandoned = true;
    printf("exit_dll(%s): CreateCoreWebView2CompositionControllerWithOptions failed hr=0x%08lx\n",
           label, (unsigned long)req_hr);
    return 14;
  }
  while (!res->done && GetTickCount64() < child_dl) {
    drain_calls_and_messages();
    if (!res->done) wait_for_ui_event(10);
  }
  if (!res->done) {
    res->abandoned = true;
    printf("exit_dll(%s): controller creation timed out\n", label);
    return 15;
  }
  if (FAILED(res->hr) || !res->comp || !res->ctrl) {
    printf("exit_dll(%s): controller creation failed hr=0x%08lx comp=%p ctrl=%p\n",
           label, (unsigned long)res->hr, (void *)res->comp.Get(), (void *)res->ctrl.Get());
    res->ctrl.Reset();
    res->comp.Reset();
    return 16;
  }
  int rc = 0;
  ComPtr<ICoreWebView2> w;
  auto nres = std::make_shared<ExitNavRes>();
  if (FAILED(res->ctrl->get_CoreWebView2(&w)) || !w) {
    printf("exit_dll(%s): get_CoreWebView2 failed\n", label);
    rc = 17;
  } else {
    EventRegistrationToken tok{};
    HRESULT add_hr = w->add_NavigationCompleted(
        Callback<ICoreWebView2NavigationCompletedEventHandler>(
            [nres](ICoreWebView2 *, ICoreWebView2NavigationCompletedEventArgs *args) -> HRESULT {
              if (args) {
                args->get_IsSuccess(&nres->ok);
                args->get_WebErrorStatus(&nres->status);
              }
              nres->done = true;
              return S_OK;
            }).Get(),
        &tok);
    if (FAILED(add_hr)) {
      printf("exit_dll(%s): add_NavigationCompleted failed hr=0x%08lx\n", label, (unsigned long)add_hr);
      rc = 18;
    } else {
      HRESULT nav_hr = w->NavigateToString(L"<html><body>exit-probe</body></html>");
      if (FAILED(nav_hr)) {
        printf("exit_dll(%s): NavigateToString failed hr=0x%08lx\n", label, (unsigned long)nav_hr);
        rc = 19;
      } else {
        while (!nres->done && GetTickCount64() < child_dl) {
          drain_calls_and_messages();
          if (!nres->done) wait_for_ui_event(10);
        }
        if (!nres->done) {
          printf("exit_dll(%s): navigation timed out\n", label);
          rc = 20;
        } else if (!nres->ok) {
          printf("exit_dll(%s): navigation failed status=%d\n", label, (int)nres->status);
          rc = 21;
        }
      }
      w->remove_NavigationCompleted(tok);
    }
  }
  HRESULT close_hr = res->ctrl->Close();
  res->ctrl.Reset();
  res->comp.Reset();
  if (FAILED(close_hr)) {
    printf("exit_dll(%s): controller Close failed hr=0x%08lx\n", label, (unsigned long)close_hr);
    if (rc == 0) rc = 22;
  }
  printf("exit_dll(%s): ctrl_done=%d hr=0x%08lx nav_done=%d nav_ok=%d nav_status=%d close_hr=0x%08lx rc=%d\n",
         label, res->done ? 1 : 0, (unsigned long)res->hr, nres->done ? 1 : 0,
         nres->ok ? 1 : 0, (int)nres->status, (unsigned long)close_hr, rc);
  return rc;
}

// Built as a DLL (win_views_exit_dll.dll) so ExitProcess() runs static destructors under
// LdrShutdownProcess / DllMain(DLL_PROCESS_DETACH) loader lock, matching embedded DLL hosts.
// mode: 0=ephemeral, 1=persistent, 2=fail-ctrl (forced immediate failure), 3=late-ctrl (forced late completion).
extern "C" __declspec(dllexport) int win_views_exit_dll_run(int mode) {
  ULONGLONG child_dl = GetTickCount64() + 24000;
  HWND hw = win_cookie_create_hidden_hwnd();
  if (!hw) return 9;
  struct HwndGuard {
    HWND h;
    ~HwndGuard() {
      if (h) {
        DestroyWindow(h);
        g_stub_hwnds[0] = NULL;
      }
    }
  } hw_guard{hw};
  g_stub_hwnds[0] = hw;

  if (mode == 2) {
    ComPtr<FakeReentryEnv> fe;
    fe.Attach(new FakeReentryEnv(L""));
    fe->on_comp_ = [](ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *h) -> HRESULT {
      if (h) h->Invoke(E_FAIL, NULL);
      return S_OK;
    };
    int rc = exit_dll_exercise_env(fe.Get(), hw, TRUE, L"fail-ctrl", "fail-ctrl", child_dl, NULL);
    fflush(stdout);
    return rc;
  }
  if (mode == 3) {
    ComPtr<FakeReentryEnv> fe;
    fe.Attach(new FakeReentryEnv(L""));
    ComPtr<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler> saved_cb;
    fe->on_comp_ = [&saved_cb](ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler *h) -> HRESULT {
      saved_cb = h;
      return S_OK;
    };
    std::shared_ptr<ExitCtrlRes> res_out;
    ULONGLONG short_dl = GetTickCount64() + 50;
    if (short_dl > child_dl) short_dl = child_dl;
    int rc = exit_dll_exercise_env(fe.Get(), hw, TRUE, L"late-ctrl", "late-ctrl", short_dl, &res_out);
    int late_closed = 0;
    int close_calls = 0;
    if (saved_cb) {
      ComPtr<FakeShutdownCtrl> late_ctl;
      late_ctl.Attach(new FakeShutdownCtrl());
      ComPtr<FakeShutdownCompCtrl> late_comp;
      late_comp.Attach(new FakeShutdownCompCtrl(late_ctl));
      saved_cb->Invoke(S_OK, late_comp.Get());
      saved_cb.Reset();
      close_calls = late_ctl->close_calls;
    }
    if (res_out) late_closed = res_out->late_closed.load();
    printf("exit_dll(late-ctrl): rc=%d abandoned=%d late_closed=%d close_calls=%d\n",
           rc, (res_out && res_out->abandoned) ? 1 : 0, late_closed, close_calls);
    fflush(stdout);
    if (rc == 0) return 41;
    if (!res_out || !res_out->abandoned || late_closed != 1 || close_calls != 1) return 42;
    return rc;
  }

  LPWSTR ver = NULL;
  HRESULT ver_hr = GetAvailableCoreWebView2BrowserVersionString(runtime_dir(), &ver);
  if (FAILED(ver_hr) || !ver || !*ver) {
    if (ver) CoTaskMemFree(ver);
    const char *req_env = getenv("INVAR_REQUIRE_WEBVIEW2");
    if (req_env && strcmp(req_env, "1") == 0) {
      fprintf(stderr, "exit_dll(mode=%d): INVAR_REQUIRE_WEBVIEW2=1 but WebView2 runtime lookup failed hr=0x%08lx\n",
              mode, (unsigned long)ver_hr);
      fflush(stderr);
      return 23;
    }
    printf("exit_dll(mode=%d): WebView2 runtime not installed (hr=0x%08lx); skipping probe\n",
           mode, (unsigned long)ver_hr);
    fflush(stdout);
    return 0;
  }
  CoTaskMemFree(ver);
  bool persistent = (mode == 1);
  std::string part = std::string("exit-dll-") + (persistent ? "p-" : "e-") +
                     std::to_string((unsigned)GetCurrentProcessId());
  int rc = 0;
  if (persistent) {
    ensure_kept_env(part);
    while (GetTickCount64() < child_dl) {
      drain_calls_and_messages();
      auto it = kept_envs.find(part);
      if (it != kept_envs.end() && it->second.state != 1) break;
      wait_for_ui_event(10);
    }
    auto it = kept_envs.find(part);
    if (it == kept_envs.end() || it->second.state != 2 || !it->second.env) return 3;
    rc = exit_dll_exercise_env(it->second.env.Get(), hw, FALSE, kept_profile(part).c_str(),
                               "persistent", child_dl, NULL);
  } else {
    // Isolate default UDF from any parent process that opened the same exe-path folder with custom env options.
    wchar_t base_tmp[MAX_PATH] = {};
    DWORD tn = GetTempPathW(MAX_PATH, base_tmp);
    if (tn > 0 && tn < MAX_PATH) {
      std::wstring iso = std::wstring(base_tmp) + L"invar-exit-dll-" + std::to_wstring((unsigned)GetCurrentProcessId());
      CreateDirectoryW(iso.c_str(), NULL);
      SetEnvironmentVariableW(L"TMP", iso.c_str());
      SetEnvironmentVariableW(L"TEMP", iso.c_str());
    }
    make_env();
    while (env_state == 1 && GetTickCount64() < child_dl) {
      drain_calls_and_messages();
      wait_for_ui_event(10);
    }
    if (env_state != 2 || !env) return 4;
    std::wstring prof = browser_profile(browser_gen_of(part));
    wprintf(L"exit_dll(ephemeral): profile=%ls\n", prof.c_str());
    rc = exit_dll_exercise_env(env.Get(), hw, TRUE, prof.c_str(), "ephemeral", child_dl, NULL);
  }
  HMODULE eb = GetModuleHandleW(L"EmbeddedBrowserWebView.dll");
  if (eb) {
    wchar_t path[MAX_PATH * 2] = {};
    GetModuleFileNameW(eb, path, MAX_PATH * 2);
    wprintf(L"exit_dll: EmbeddedBrowserWebView=%ls\n", path);
  }
  fflush(stdout);
  return rc;
}
#else
// Subprocess exit test WITHOUT manually clearing static WebView2 COM globals before CoUninitialize().
// Loads win_views_exit_dll.dll and calls ExitProcess(0) so LdrShutdownProcess runs DLL static destructors
// under the loader lock after CoUninitialize().
static int run_exit_shutdown_child(const char *mode) {
  int kind = -1;
  if (mode && strcmp(mode, "ephemeral") == 0) kind = 0;
  else if (mode && strcmp(mode, "persistent") == 0) kind = 1;
  else if (mode && strcmp(mode, "fail-ctrl") == 0) kind = 2;
  else if (mode && strcmp(mode, "late-ctrl") == 0) kind = 3;
  else return 8;
  HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  if (FAILED(hr)) return 2;
  wchar_t exe[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH * 2);
  if (!n || n >= MAX_PATH * 2) return 5;
  std::wstring dll(exe, n);
  size_t slash = dll.find_last_of(L"\\/");
  dll = (slash == std::wstring::npos ? L"" : dll.substr(0, slash + 1)) + L"win_views_exit_dll.dll";
  HMODULE mod = LoadLibraryW(dll.c_str());
  if (!mod) {
    fwprintf(stderr, L"exit_shutdown_child: failed to load %ls (%lu)\n", dll.c_str(), (unsigned long)GetLastError());
    return 6;
  }
  typedef int (*run_fn)(int);
  run_fn fn = (run_fn)GetProcAddress(mod, "win_views_exit_dll_run");
  if (!fn) return 7;
  int rc = fn(kind);
  if (rc != 0) return rc;
  // Intentionally do NOT FreeLibrary() and do NOT clear static COM globals before CoUninitialize() + ExitProcess().
  CoUninitialize();
  printf("exit_shutdown_child(%s): after CoUninitialize, calling ExitProcess(0)\n", mode);
  fflush(stdout);
  ExitProcess(0);
}

static void test_exit_shutdown_subprocesses(void) {
  wchar_t exe[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH * 2);
  CHECK(n > 0 && n < MAX_PATH * 2);
  if (!n || n >= MAX_PATH * 2) return;
  struct ExitCase {
    const wchar_t *mode;
    DWORD expected_ec;
  };
  const ExitCase cases[] = {
      {L"ephemeral", 0},
      {L"persistent", 0},
      {L"fail-ctrl", 16},
      {L"late-ctrl", 15},
  };
  for (const ExitCase &c : cases) {
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --exit-shutdown=" + c.mode;
    std::vector<wchar_t> cmd_buf(cmd.begin(), cmd.end());
    cmd_buf.push_back(L'\0');
    STARTUPINFOW si = {sizeof si};
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(exe, cmd_buf.data(), NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi);
    CHECK(ok != FALSE);
    if (!ok) continue;
    DWORD wr = WaitForSingleObject(pi.hProcess, 30000);
    DWORD ec = 0xFFFFFFFFu;
    if (wr == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &ec);
    else TerminateProcess(pi.hProcess, 99);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    wprintf(L"  exit_shutdown(%ls): wait=%lu exit=0x%08lx (expected=0x%08lx)\n",
            c.mode, (unsigned long)wr, (unsigned long)ec, (unsigned long)c.expected_ec);
    CHECK(wr == WAIT_OBJECT_0 && ec == c.expected_ec);
  }
}

// A thread of a kept partition's held as it is about to tell the main thread what it did.
struct HeldTell {
  std::string hex;
  HANDLE at = CreateEventW(NULL, TRUE, FALSE, NULL);  // about to tell
  HANDLE go = CreateEventW(NULL, TRUE, FALSE, NULL);  // let on
  HANDLE past = CreateEventW(NULL, TRUE, FALSE, NULL);  // told, or not (`told`)
  std::atomic<int> told{-1};
};
static std::vector<HeldTell *> &g_held_tells = *new std::vector<HeldTell *>();  // (not changed once a thread may look)
static void hold_tell(void (*fn)(void *), void *arg, int told) {
  thread_local HeldTell *mine;
  if (told < 0) {
    mine = NULL;
    std::string hex = fn == kept_rm_done     ? ((KeptRm *)arg)->hex
                      : fn == kept_left_done ? (*(std::shared_ptr<KeptLeft> *)arg)->hex
                                             : std::string();
    for (HeldTell *h : g_held_tells)
      if (h->hex == hex) mine = h;
    if (!mine) return;
    SetEvent(mine->at);
    WaitForSingleObject(mine->go, 30000);
  } else if (mine) {
    mine->told = told;
    SetEvent(mine->past);
  }
}

static void test_shutdown_temp_ctrl(void) {
  drain_calls_and_messages();
  // Threads that end late: a store's deletion and a wait for its cookies as the views are being let go of, a deletion
  // after that; and a deletion that told its end before, not heard yet.
  std::string tag = std::to_string((unsigned)GetCurrentProcessId());
  auto there = [](const std::wstring &p) { return !path_none(p); };
  HeldTell *rm_during = new HeldTell(), *left_during = new HeldTell(), *rm_after = new HeldTell(), *rm_told = new HeldTell();
  rm_during->hex = kept_hex("shutdown-rm-during-" + tag);
  left_during->hex = kept_hex("shutdown-left-during-" + tag);
  rm_after->hex = kept_hex("shutdown-rm-after-" + tag);
  rm_told->hex = kept_hex("shutdown-rm-told-" + tag);
  g_held_tells = {rm_during, left_during, rm_after, rm_told};
  win_test_on_tell = hold_tell;
  HeldTell *const rms[] = {rm_during, rm_after, rm_told};
  for (const char *p : {"shutdown-rm-during-", "shutdown-rm-after-", "shutdown-rm-told-"}) {
    std::string part_rm = p + tag;
    int made = SHCreateDirectoryExW(NULL, kept_dir(part_rm).c_str(), NULL);
    CHECK(made == ERROR_SUCCESS || made == ERROR_ALREADY_EXISTS);
    U16Arg u(part_rm);
    mb_host_browser_drop_partition(u.ptr());
  }
  kept_left_begin(left_during->hex, kept_procs[left_during->hex]);
  for (HeldTell *h : g_held_tells) CHECK(WaitForSingleObject(h->at, 30000) == WAIT_OBJECT_0);
  SetEvent(rm_told->go);
  CHECK(WaitForSingleObject(rm_told->past, 30000) == WAIT_OBJECT_0 && rm_told->told == 1);
  // Keep a fake persistent env registered so a job's web view closed late would find one.
  std::string part = "shutdown-temp-ctrl";
  std::string hex = kept_hex(part);
  ComPtr<FakeReentryEnv> fe;
  fe.Attach(new FakeReentryEnv(L""));
  KeptEnv &ke = kept_envs[part];
  ke.state = 2;
  ke.env = fe;

  ComPtr<FakeShutdownCtrl> job_ctrl;
  job_ctrl.Attach(new FakeShutdownCtrl());
  HWND job_hw = win_cookie_create_hidden_hwnd();
  CHECK(job_hw != NULL && IsWindow(job_hw));
  auto job = std::make_shared<WinCookieJob>();
  job->req_id = win_cookie_alloc_req();
  job->is_set = false;
  job->partition = part;
  job->want_persistent = true;
  job->req_gen = browser_gen_of(part);
  job->qkey = "p:" + part;
  job->hex = hex;
  job->held_kept_op = true;
  job->temp_hwnd = job_hw;
  job->temp_ctrl = job_ctrl;
  kept_cookie_ops_active[hex] = 1;
  win_cookie_queues[job->qkey].push_back(job);

  ComPtr<FakeShutdownCtrl> def_ctrl;
  def_ctrl.Attach(new FakeShutdownCtrl());
  HWND def_hw = win_cookie_create_hidden_hwnd();
  CHECK(def_hw != NULL && IsWindow(def_hw));
  std::string hex2 = kept_hex("shutdown-deferred-ctrl");
  kept_cookie_ops_active[hex2] = 1;
  WinCookieDeferredClose *d = new WinCookieDeferredClose();
  d->ctrl = def_ctrl;
  d->hwnd = def_hw;
  d->hex = hex2;
  d->held_kept_op = true;
  d->next_qkey = "p:never-pump";
  win_cookie_post_deferred_close(d);

  // (this thread's: what an earlier test left running may tell its end at any time before the views are let go of)
  auto calls_here = [] {
    std::lock_guard<std::mutex> lock(calls_mutex);
    size_t n = 0;
    for (const PendingAppCall &c : g_calls) n += c.from == GetCurrentThreadId();
    return n;
  };
  auto kept_calls = [] {
    std::lock_guard<std::mutex> lock(calls_mutex);
    size_t n = 0;
    for (const PendingAppCall &c : g_calls) n += c.fn == kept_rm_done || c.fn == kept_left_done;
    return n;
  };
  // Arm a delete-retry timer on a job not registered in win_cookie_queues to verify shutdown clears it too.
  ComPtr<FakeCookieManager> del_cm;
  del_cm.Attach(new FakeCookieManager());
  del_cm->keep_on_delete = true;
  ComPtr<FakeCookie> del_ck;
  del_ck.Attach(new FakeCookie());
  del_ck->name = L"u";
  del_ck->value = L"v";
  del_ck->domain = L"example.com";
  del_ck->path = L"/";
  del_cm->jar.push_back(del_ck);
  auto del_reads = std::make_shared<int>(0);
  auto del_job = std::make_shared<WinCookieJob>();
  del_job->req_id = win_cookie_alloc_req();
  del_job->is_delete = true;
  del_job->partition = "shutdown-delete-retry";
  del_job->req_gen = browser_gen_of(del_job->partition);
  {
    WinCookieSetItem it;
    it.name_utf8 = "u";
    it.domain_utf8 = "example.com";
    it.path_utf8 = "/";
    it.cookie = MbWinCookie{L"u", L"", L"example.com", L"/", false, false, 0.0, 2};
    it.slot_key = mb_win_cookie_key(it.cookie);
    del_job->items.push_back(it);
  }
  del_job->devtools = [del_reads](const wchar_t *, const std::string &, WinDevToolsDone done) {
    ++*del_reads;
    done(S_OK, "{\"cookies\":[{\"name\":\"u\",\"domain\":\"example.com\",\"path\":\"/\",\"value\":\"v\","
               "\"secure\":false,\"httpOnly\":false,\"session\":true,\"sameSite\":\"Lax\"}]}");
  };
  win_cookie_run_on_cm(del_job, del_cm);
  UINT_PTR del_timer = del_job->delete_retry_timer;
  int del_reads_before_shutdown = *del_reads;
  CHECK(del_timer != 0 && win_cookie_delete_retries.size() == 1);

  g_posted_system.clear();
  size_t calls_before = calls_here(), kept_during = 0;
  CHECK(calls_before == 1);
  job_ctrl->on_close = [&] {
    kept_during = kept_calls();
    for (HeldTell *h : {rm_during, left_during}) {
      SetEvent(h->go);
      CHECK(WaitForSingleObject(h->past, 30000) == WAIT_OBJECT_0);
    }
  };

  mb_views_shutdown();

  size_t calls_after = calls_here();
  SetEvent(rm_after->go);
  CHECK(WaitForSingleObject(rm_after->past, 30000) == WAIT_OBJECT_0);
  CHECK(rm_during->told == 0 && left_during->told == 0 && rm_after->told == 0);
  CHECK(kept_during >= 1 && kept_calls() == kept_during);
  CHECK(job_ctrl->close_calls == 1);
  CHECK(def_ctrl->close_calls == 1);
  CHECK(!IsWindow(job_hw));
  CHECK(!IsWindow(def_hw));
  CHECK(calls_after == calls_before);
  CHECK(win_cookie_pending_closes.empty());
  CHECK(win_cookie_delete_retries.empty());
  CHECK(win_cookie_queues.empty());
  CHECK(kept_cookie_waiters.empty());
  CHECK(ephemeral_cookie_waiters.empty());
  CHECK(kept_cookie_ops_active.empty());
  CHECK(win_ephemeral_anchors.empty());
  CHECK(kept_dying.empty());
  CHECK(kept_procs.empty());
  CHECK(kept_envs.empty());
  CHECK(!env && env_state == 0 && !unbridged_env && unbridged_env_state == 0);
  bool saw_shutdown = false;
  std::string want_id = "\"id\":" + std::to_string(job->req_id);
  for (const auto &msg : g_posted_system) {
    if (msg.find(want_id) != std::string::npos && msg.find("\"shutdown\"") != std::string::npos) {
      saw_shutdown = true;
    }
  }
  CHECK(saw_shutdown);
  CHECK(del_job->finished && del_job->delete_retry_timer == 0);
  std::string want_del_id = "\"id\":" + std::to_string(del_job->req_id);
  size_t del_msgs = 0;
  bool saw_del_shutdown = false;
  for (const auto &msg : g_posted_system) {
    if (msg.find(want_del_id) != std::string::npos) {
      del_msgs++;
      if (msg.find("\"shutdown\"") != std::string::npos) saw_del_shutdown = true;
    }
  }
  CHECK(saw_del_shutdown && del_msgs == 1);

  // Draining queued app calls and pumping messages after shutdown must not double-close or re-fire delete retries.
  drain_calls_and_messages();
  for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 120; Sleep(5)) drain_calls_and_messages();
  win_cookie_delete_retry_proc(NULL, WM_TIMER, del_timer, 0);
  size_t del_msgs_after = 0;
  for (const auto &msg : g_posted_system)
    if (msg.find(want_del_id) != std::string::npos) del_msgs_after++;
  CHECK(del_msgs_after == 1 && *del_reads == del_reads_before_shutdown);
  CHECK(win_cookie_delete_retries.empty());
  CHECK(job_ctrl->close_calls == 1);
  CHECK(def_ctrl->close_calls == 1);
  CHECK(win_cookie_queues.empty());
  CHECK(kept_cookie_ops_active.empty());
  CHECK(win_cookie_pending_closes.empty());
  // (each store gone, and being deleted still: the next run's sweep takes its tombstone)
  for (HeldTell *h : rms) {
    CHECK(kept_deleting.count(h->hex) && kept_deleting_now.count(h->hex));
    CHECK(!there(kept_dir_hex(h->hex)) && there(kept_tomb(h->hex)));
    DeleteFileW(kept_tomb(h->hex).c_str());
  }
  CHECK(kept_procs.empty());
  printf("  shutdown_temp_ctrl: job_close=%d def_close=%d calls=%zu->%zu saw_shutdown=%d\n",
         job_ctrl->close_calls, def_ctrl->close_calls, calls_before, calls_after, saw_shutdown ? 1 : 0);
}

static void test_live_cookies_for_url(void) {
  CHECK(mb_host_browser_cookies_for_url_supported() == 1);
  // Reject invalid URLs and control characters in partition/URL.
  U16Arg bad_u1(std::string("javascript:alert(1)"));
  U16Arg bad_u2(std::string("https://example.com/\n"));
  U16Arg ok_u(std::string("https://app.example.com/path/page"));
  U16Arg empty_p(std::string(""));
  U16Arg bad_p(std::string("bad\npart"));
  CHECK(mb_host_browser_get_cookies_for_url(empty_p.ptr(), 0, bad_u1.ptr()) == 0);
  CHECK(mb_host_browser_get_cookies_for_url(empty_p.ptr(), 0, bad_u2.ptr()) == 0);
  CHECK(mb_host_browser_get_cookies_for_url(bad_p.ptr(), 0, ok_u.ptr()) == 0);

  // Unit test same_site=0 ("unspecified") skips put_SameSite completely.
  {
    struct UnspecOps {
      int same_site_calls = 0;
      int commits = 0;
      bool create(const std::wstring &, const std::wstring &, const std::wstring &, const std::wstring &) { return true; }
      bool set_secure(bool) { return true; }
      bool set_http_only(bool) { return true; }
      bool set_expires(double) { return true; }
      bool set_same_site(int) { same_site_calls++; return false; }
      bool commit() { commits++; return true; }
    } ops;
    MbWinCookie unspec{L"u", L"v", L"example.com", L"/", false, false, 0.0, 0};
    std::string uerr;
    CHECK(mb_win_apply_one_cookie_fail_closed(unspec, ops, uerr) && ops.same_site_calls == 0 && ops.commits == 1);
  }

  // Fresh ephemeral partition and default partition "" BEFORE any write MUST return exactly one
  // browser_cookies_for_url completion (never browser_cookies_get) with empty cookies.
  {
    std::string fresh_p = "win-e2e-url-empty-" + std::to_string((unsigned)GetCurrentProcessId());
    U16Arg fpu(fresh_p);
    mb_host_browser_drop_partition(fpu.ptr());
    mb_host_browser_drop_partition(empty_p.ptr());
    for (int which = 0; which < 2; which++) {
      U16Arg &pu_cur = (which == 0) ? fpu : empty_p;
      g_posted_system.clear();
      int32_t er = mb_host_browser_get_cookies_for_url(pu_cur.ptr(), 0, ok_u.ptr());
      std::string em;
      CHECK(er > 0 && wait_for_msg("\"id\":" + std::to_string(er), 5000, em));
      int count = 0;
      for (const auto &s : g_posted_system)
        if (s.find("\"id\":" + std::to_string(er)) != std::string::npos) count++;
      CHECK(count == 1 && em.find("\"browser_cookies_for_url\"") != std::string::npos &&
            em.find("\"ok\":true") != std::string::npos && em.find("\"cookies\":[]") != std::string::npos &&
            em.find("browser_cookies_get") == std::string::npos);
    }
  }

  if (!env) return;
  printf("win_views_cookie_test: running live browser_cookies_for_url...\n");
  double exp_30d = win_cookie_now_unix_sec() + 86400.0 * 30.0;
  std::string part = "win-e2e-url-ck-" + std::to_string((unsigned)GetCurrentProcessId());
  U16Arg pu(part);
  // Seed host-only cookie, domain cookie, unspecified SameSite cookie, path-scoped cookie, and unrelated host cookie.
  std::string seed =
      "[{\"i\":0,\"name\":\"honly\",\"value\":\"VH\",\"domain\":\"app.example.com\",\"path\":\"/\","
      "\"hostOnly\":true,\"secure\":true,\"httpOnly\":true,\"expires\":0,\"sameSite\":\"strict\"},"
      "{\"i\":1,\"name\":\"dom\",\"value\":\"VD\",\"domain\":\"example.com\",\"path\":\"/path\","
      "\"hostOnly\":false,\"secure\":true,\"httpOnly\":false,\"expires\":" +
      std::to_string((long long)exp_30d) +
      ",\"sameSite\":\"lax\"},"
      "{\"i\":2,\"name\":\"unspec\",\"value\":\"VU\",\"domain\":\"app.example.com\",\"path\":\"/\","
      "\"hostOnly\":true,\"secure\":false,\"httpOnly\":false,\"expires\":0,\"sameSite\":\"unspecified\"},"
      "{\"i\":3,\"name\":\"otherpath\",\"value\":\"VP\",\"domain\":\"app.example.com\",\"path\":\"/path2\","
      "\"hostOnly\":true,\"secure\":true,\"httpOnly\":false,\"expires\":0,\"sameSite\":\"lax\"},"
      "{\"i\":4,\"name\":\"otherhost\",\"value\":\"VO\",\"domain\":\"other.example.com\",\"path\":\"/\","
      "\"hostOnly\":true,\"secure\":true,\"httpOnly\":false,\"expires\":0,\"sameSite\":\"lax\"},"
      "{\"i\":5,\"name\":\"badho\",\"value\":\"VB\",\"domain\":\".example.com\",\"path\":\"/\","
      "\"hostOnly\":true,\"secure\":true,\"httpOnly\":false,\"expires\":0,\"sameSite\":\"lax\"}]";
  U16Arg seed_u(seed);
  g_posted_system.clear();
  int32_t sreq = mb_host_browser_set_cookies_async(pu.ptr(), 0, 0, seed_u.ptr());
  std::string m_set;
  CHECK(sreq > 0 && wait_for_msg("\"id\":" + std::to_string(sreq), 30000, m_set));
  CHECK(m_set.find("\"written\":5") != std::string::npos && m_set.find("\"failed\":1") != std::string::npos);

  // Query matching URL at 0 views: honly, dom, and unspec match; otherpath and otherhost do not.
  g_posted_system.clear();
  int32_t qreq = mb_host_browser_get_cookies_for_url(pu.ptr(), 0, ok_u.ptr());
  std::string m_q;
  CHECK(qreq > 0 && wait_for_msg("\"id\":" + std::to_string(qreq), 15000, m_q));
  CHECK(m_q.find("\"browser_cookies_for_url\"") != std::string::npos && m_q.find("\"ok\":true") != std::string::npos);
  CHECK(m_q.find("\"honly\"") != std::string::npos && m_q.find("\"VH\"") != std::string::npos);
  CHECK(m_q.find("\"dom\"") != std::string::npos && m_q.find("\"VD\"") != std::string::npos);
  CHECK(m_q.find("\"unspec\"") != std::string::npos && m_q.find("\"VU\"") != std::string::npos);
  CHECK(m_q.find("\"hostOnly\":true") != std::string::npos && m_q.find("\"hostOnly\":false") != std::string::npos);
  CHECK(m_q.find("otherpath") == std::string::npos && m_q.find("otherhost") == std::string::npos);

  // Default partition ("") is allowed (always ephemeral) and returns cookies written to it.
  mb_host_browser_drop_partition(pu.ptr());
  mb_host_browser_drop_partition(empty_p.ptr());
  std::string dseed =
      "[{\"i\":0,\"name\":\"def\",\"value\":\"VDEF\",\"domain\":\"app.example.com\",\"path\":\"/\","
      "\"hostOnly\":true,\"secure\":true,\"httpOnly\":true,\"expires\":0,\"sameSite\":\"lax\"}]";
  U16Arg dseed_u(dseed);
  g_posted_system.clear();
  int32_t dsreq = mb_host_browser_set_cookies_async(empty_p.ptr(), 1, 0, dseed_u.ptr());
  std::string m_ds;
  CHECK(dsreq > 0 && wait_for_msg("\"id\":" + std::to_string(dsreq), 30000, m_ds) &&
        m_ds.find("\"written\":1") != std::string::npos);
  g_posted_system.clear();
  int32_t dqreq = mb_host_browser_get_cookies_for_url(empty_p.ptr(), 1, ok_u.ptr());
  std::string m_dq;
  CHECK(dqreq > 0 && wait_for_msg("\"id\":" + std::to_string(dqreq), 15000, m_dq) &&
        m_dq.find("\"ok\":true") != std::string::npos && m_dq.find("\"VDEF\"") != std::string::npos);
  mb_host_browser_drop_partition(empty_p.ptr());
}

static void test_browser_focus_fullscreen_error_committed_url(void) {
  CHECK((mb_host_browser_caps() & 3) == 3);
  FakeDComp dcomp;
  FakeVisual root;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  int saved_env_state = env_state;
  env_state = 1;  // hold make_web() during unit checks and until live view state is configured
  int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/start")).ptr());
  CHECK(vid > 0);
  View *v = find(vid);
  CHECK(v != NULL);
  if (v) {
    // Before first commit: committed path is empty and error_kind is "none".
    CHECK(v->committed_url.empty() && v->error_kind == 0);
    // focus() called before controller exists queues pending_focus; hidden view cancels it with no callback.
    mb_host_view_control(vid, 40, 0);
    CHECK(v->pending_focus);
    v->placed = true;
    v->shown = false;
    mb_host_view_control(vid, 40, 0);
    CHECK(!v->pending_focus && v->said.empty());
    // Queued while its page is made, it is let go of as the person presses the app's canvas, in any window, or as the
    // app's own focus comes to something it draws: never taken from them later. A press where it is about to show keeps
    // it.
    int was_wid = g_stub_wid;
    g_stub_wid = 0;
    mb_host_view_place(vid, 10, 10, 200, 150, 10, 10, 210, 160, 0, 0, 0, 0, 1);
    mb_host_view_control(vid, 40, 0);
    CHECK(v->pending_focus);
    mb_views_canvas_pressed(50, 50);
    CHECK(v->pending_focus);
    mb_views_canvas_pressed(300, 5);
    CHECK(!v->pending_focus);
    mb_host_view_control(vid, 40, 0);
    CHECK(v->pending_focus);
    g_stub_wid = 1;
    mb_views_canvas_pressed(50, 50);
    CHECK(!v->pending_focus);
    g_stub_wid = 0;
    mb_host_view_control(vid, 40, 0);
    CHECK(v->pending_focus);
    mb_host_view_control(vid, 40, 1);
    CHECK(!v->pending_focus && v->said.empty());
    g_stub_wid = was_wid;
    // The browser's process gone: its fullscreen and its focus told over, once. The page's alone: its controller is
    // there still to tell its focus.
    v->browser_fullscreen = v->browser_focused = true;
    browser_page_gone(v, false);
    CHECK(!v->browser_fullscreen && v->browser_focused && v->said.size() == 1 && said_has(v, L"\"fullscreen\":false"));
    browser_page_gone(v, true);
    browser_page_gone(v, true);
    CHECK(!v->browser_focused && v->said.size() == 2 && said_has(v, L"\"focus\":false"));
    v->said.clear();
    // Atomic error + error_kind transitions including RendererUnresponsive recovery.
    // (the address with them: the page's own, the first asked for where none committed yet; one given, that)
    set_browser_error(v, L"hung", 2);
    CHECK(v->error == L"hung" && v->error_kind == 2 && v->error_url == L"https://example.invalid/start");
    browser_clear_unresponsive(v);
    CHECK(v->error.empty() && v->error_kind == 0 && v->error_url.empty());
    v->committed_url = L"https://example.invalid/here";
    set_browser_error(v, L"hung", 2);
    CHECK(v->error_url == L"https://example.invalid/here");
    set_browser_error(v, L"offline", 1, L"https://example.invalid/there");
    CHECK(v->error_url == L"https://example.invalid/there");
    set_browser_error(v, L"browser gone", 4);
    fail(v, "fallback", E_FAIL);
    CHECK(v->error == L"browser gone" && v->error_kind == 4);
    mb_host_view_close(vid);
  }

  env_state = saved_env_state;
  if (env) {
    ComPtr<ICoreWebView2Environment3> e3;
    HWND hw = SUCCEEDED(env.As(&e3)) && e3 ? win_cookie_create_hidden_hwnd() : NULL;
    if (hw) {
      printf("win_views_cookie_test: running live browser focus/fullscreen/committed-URL...\n");
      // Loopback HTTP server: any page, /redir -> 302 /two, /slow drawn and at work while a picture of it (/held)
      // never comes.
      WSADATA wsa;
      WSAStartup(MAKEWORD(2, 2), &wsa);
      SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
      CHECK(ls != INVALID_SOCKET);
      sockaddr_in addr = {};
      addr.sin_family = AF_INET;
      addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      addr.sin_port = 0;
      CHECK(bind(ls, (sockaddr *)&addr, sizeof addr) == 0 && listen(ls, 4) == 0);
      int alen = sizeof addr;
      CHECK(getsockname(ls, (sockaddr *)&addr, &alen) == 0);
      unsigned port = ntohs(addr.sin_port);
      std::atomic<bool> stop_srv(false);
      std::thread srv([ls, &stop_srv, port]() {
        u_long nb = 1;
        ioctlsocket(ls, FIONBIO, &nb);
        std::vector<SOCKET> held;
        while (!stop_srv.load()) {
          SOCKET cs = accept(ls, NULL, NULL);
          if (cs == INVALID_SOCKET) {
            Sleep(10);
            continue;
          }
          u_long blk = 0;
          ioctlsocket(cs, FIONBIO, &blk);
          DWORD wait_ms = 1000;  // (a connection opened ahead and never asked on holds up none after it)
          setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char *)&wait_ms, sizeof wait_ms);
          char buf[1024];
          int rn = recv(cs, buf, sizeof buf - 1, 0);
          if (rn > 0) buf[rn] = 0;
          else buf[0] = 0;
          if (strstr(buf, "GET /held ")) {
            held.push_back(cs);
            continue;
          }
          std::string resp;
          if (strstr(buf, "GET /slow ")) {
            resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
                   "<!doctype html><title>slow</title><body><img src='/held'>slow</body>";
          } else if (strstr(buf, "GET /redir-down ")) {
            resp = "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:1/down\r\nConnection: close\r\n\r\n";
          } else if (strstr(buf, "GET /redir ")) {
            resp = "HTTP/1.1 302 Found\r\nLocation: http://127.0.0.1:" + std::to_string(port) +
                   "/two\r\nConnection: close\r\n\r\n";
          } else {
            resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
                   "<!doctype html><title>ok</title><body>ok</body>";
          }
          send(cs, resp.data(), (int)resp.size(), 0);
          closesocket(cs);
        }
        for (SOCKET h : held) closesocket(h);
        closesocket(ls);
      });

      int old_wid = g_stub_wid;
      g_stub_wid = 0;
      g_stub_hwnds[0] = hw;
      CHECK(mb_host_view_open(5, U16Arg(std::string("about:blank")).ptr()) == 0);
      std::string url_one = "http://127.0.0.1:" + std::to_string(port) + "/one";
      std::string url_redir = "http://127.0.0.1:" + std::to_string(port) + "/redir";
      std::string url_two = "http://127.0.0.1:" + std::to_string(port) + "/two";
      env_state = 1;
      int32_t lvid = mb_host_view_open(5, U16Arg(url_one).ptr());
      env_state = saved_env_state;
      CHECK(lvid > 0);
      View *lv = find(lvid);
      if (lv) {
        CHECK(lv->committed_url.empty());
        lv->wid = 0;
        lv->placed = true;
        lv->shown = true;
        lv->pending_focus = true;
        make_web(lv);
        ULONGLONG t0 = GetTickCount64();
        while (GetTickCount64() - t0 < 15000 && (!lv->loaded || lv->committed_url.empty()) && !lv->failed) {
          drain_calls_and_messages();
          Sleep(10);
        }
        if (lv->web) {
          CHECK(!lv->pending_focus);
          CHECK(lv->committed_url == uri_wide(url_one));
          // Redirect /redir -> /two updates committed_url to the final committed target.
          mb_host_view_site_load(lvid, U16Arg(url_redir).ptr());
          ULONGLONG t1 = GetTickCount64();
          while (GetTickCount64() - t1 < 10000 && lv->committed_url != uri_wide(url_two)) {
            drain_calls_and_messages();
            Sleep(10);
          }
          CHECK(lv->committed_url == uri_wide(url_two));
          // Failed provisional load leaves committed_url intact at /two.
          mb_host_view_site_load(lvid, U16Arg(std::string("http://127.0.0.1:1/fail")).ptr());
          ULONGLONG t2 = GetTickCount64();
          while (GetTickCount64() - t2 < 5000 && lv->error_kind == 0) {
            drain_calls_and_messages();
            Sleep(10);
          }
          if (!(lv->committed_url == uri_wide(url_two) && lv->error_kind == 1)) {
            printf("  committed_url=%s expected=%s error_kind=%d\n", utf8(lv->committed_url.c_str()).c_str(),
                   url_two.c_str(), lv->error_kind);
          }
          CHECK(lv->committed_url == uri_wide(url_two) && lv->error_kind == 1);
          // (the address that failed told with it, in the state the app reads)
          CHECK(lv->error_url == L"http://127.0.0.1:1/fail" && lv->nav_urls.empty());
          moonbit_string_t told = mb_host_view_site_state(lvid);
          CHECK(std::wstring((const wchar_t *)told, Moonbit_array_length(told))
                    .find(L"\"error_kind\":\"load_failed\",\"error_url\":\"http://127.0.0.1:1/fail\"") != std::wstring::npos);
          // The address told is the document's on screen, whatever its load is at. `until`: it is `path` within 10 s,
          // and the load still going on (`busy`) or not looked at.
          std::string base = "http://127.0.0.1:" + std::to_string(port);
          auto until = [&](const char *path, bool busy) {
            std::wstring want = uri_wide(base + path);
            ULONGLONG t = GetTickCount64();
            while (GetTickCount64() - t < 10000 && lv->committed_url != want) {
              drain_calls_and_messages();
              Sleep(10);
            }
            bool ok = lv->committed_url == want && (!busy || lv->loading);
            if (!ok)
              printf("  committed_url=%s expected=%s loading=%d\n", utf8(lv->committed_url.c_str()).c_str(),
                     (base + path).c_str(), lv->loading ? 1 : 0);
            return ok;
          };
          auto settle = [&](DWORD ms) {
            for (ULONGLONG t = GetTickCount64(); GetTickCount64() - t < ms; Sleep(10)) drain_calls_and_messages();
          };
          // Its error page left on screen settles nothing later either.
          settle(300);
          CHECK(lv->committed_url == uri_wide(url_two));
          // Drawn and still loading: its own address at once, as are the ones it gives itself; then its load stopped.
          mb_host_view_site_load(lvid, U16Arg(base + "/slow").ptr());
          CHECK(until("/slow", true));
          lv->web->ExecuteScript(L"history.replaceState({},'','/app')", NULL);
          CHECK(until("/app", true));
          mb_host_view_control(lvid, 12, 0);
          for (ULONGLONG t = GetTickCount64(); GetTickCount64() - t < 5000 && lv->loading; Sleep(10))
            drain_calls_and_messages();
          CHECK(!lv->loading && until("/app", false));
          // Stopped before it changed its address: its own still.
          mb_host_view_site_load(lvid, U16Arg(base + "/slow").ptr());
          CHECK(until("/slow", true));
          mb_host_view_control(lvid, 12, 0);
          settle(300);
          CHECK(until("/slow", false));
          // Away to one that never answers: not told before it commits, nor once given up.
          mb_host_view_site_load(lvid, U16Arg(base + "/held").ptr());
          settle(300);
          CHECK(until("/slow", false));
          mb_host_view_control(lvid, 12, 0);
          settle(300);
          CHECK(until("/slow", false));
          // The history walked: the address of the page come back to.
          mb_host_view_site_load(lvid, U16Arg(url_one).ptr());
          CHECK(until("/one", false));
          CHECK(lv->error_url.empty());
          mb_host_view_control(lvid, 5, 0);
          CHECK(until("/slow", false));
          // Redirected to one that fails: that one, not the one asked for.
          mb_host_view_site_load(lvid, U16Arg(base + "/redir-down").ptr());
          for (ULONGLONG t = GetTickCount64(); GetTickCount64() - t < 5000 && lv->error_kind == 0; Sleep(10))
            drain_calls_and_messages();
          CHECK(lv->error_kind == 1 && lv->error_url == L"http://127.0.0.1:1/down" && until("/slow", false));
        }
        mb_host_view_close(lvid);
      }
      stop_srv.store(true);
      srv.join();
      WSACleanup();
      g_stub_hwnds[0] = NULL;
      g_stub_wid = old_wid;
      DestroyWindow(hw);
    }
  }
  g_stub_dcomp = g_stub_under = NULL;
}

// A loopback server of a live test: every request on `ls` answered `said`, till `ls` is closed. Each connection on a
// thread of its own: Chromium opens some ahead and asks nothing on them, and one waited on alone would keep the page's
// own request, on the next, from ever being read.
static std::mutex g_asked_mutex;
static std::string g_asked;  // the last page asked for, its headers with it

static void answer_each(SOCKET ls, const char *said) {
  static const char kFavicon404[] =
      "HTTP/1.1 404 Not Found\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  std::vector<std::thread> threads;
  std::vector<SOCKET> open;
  for (;;) {
    SOCKET c = accept(ls, NULL, NULL);
    if (c == INVALID_SOCKET) break;
    open.push_back(c);
    threads.emplace_back([c, said] {
      char b[4096];
      int got = recv(c, b, (int)sizeof b, 0);
      bool is_favicon = got >= 12 && memcmp(b, "GET /favicon", 12) == 0;
      if (got > 12 && !is_favicon) {
        std::lock_guard<std::mutex> lock(g_asked_mutex);
        g_asked.assign(b, got);
      }
      if (is_favicon) {
        send(c, kFavicon404, (int)sizeof(kFavicon404) - 1, 0);
      } else if (got > 0) {
        send(c, said, (int)strlen(said), 0);
      }
      shutdown(c, SD_SEND);
    });
  }
  for (SOCKET c : open) shutdown(c, SD_BOTH);  // (one still waiting for its request let go)
  for (std::thread &t : threads) t.join();
  for (SOCKET c : open) closesocket(c);
}

static void test_browser_background_playback_mute(void) {
  CHECK((mb_host_browser_caps() & 31) == 31);
  FakeDComp dcomp;
  FakeVisual root;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  // 1. Initial muted=true + background_playback=true buffered before creation; invalid flags refused.
  CHECK(mb_host_view_open(5, U16Arg(std::string("https://example.invalid/bad\n{\"background_playback\":1}")).ptr()) == 0);
  CHECK(mb_host_view_open(5, U16Arg(std::string("https://example.invalid/bad\n{\"muted\":\"yes\"}")).ptr()) == 0);

  int saved_env_state = env_state;
  env_state = 1;
  int32_t vid = mb_host_view_open(
      5, U16Arg(std::string("https://example.invalid/a\n{\"background_playback\":true,\"muted\":true}")).ptr());
  CHECK(vid > 0);
  View *v = find(vid);
  CHECK(v != NULL && v->opts.background_playback == 1 && v->user_muted);
  if (v) {
    mb_host_view_control(vid, 41, 0);
    CHECK(!v->user_muted);
    mb_host_view_control(vid, 41, 1);
    CHECK(v->user_muted);
    mb_host_view_close(vid);
  }
  env_state = saved_env_state;

  if (!env) {
    g_stub_dcomp = g_stub_under = NULL;
    return;
  }
  printf("win_views_cookie_test: running live browser background_playback + hidden creation + sync close mute...\n");
  // Start a tiny loopback HTTP server serving an HTML page with a timer so hidden creation/navigation/state works.
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
  CHECK(ls != INVALID_SOCKET);
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  CHECK(bind(ls, (sockaddr *)&addr, sizeof addr) == 0 && listen(ls, 4) == 0);
  int alen = sizeof addr;
  CHECK(getsockname(ls, (sockaddr *)&addr, &alen) == 0);
  unsigned port = ntohs(addr.sin_port);
  static const char kHiddenOk[] = "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nConnection: close\r\n\r\n"
                                  "<!doctype html><title>hidden-ok</title><body>ok</body>";
  std::thread srv([ls] { answer_each(ls, kHiddenOk); });

  // Open a background_playback=true, muted=true browser while window is hidden (no visible HWND).
  std::string url = "http://127.0.0.1:" + std::to_string(port) + "/bg";
  std::string arg = url + "\n{\"background_playback\":true,\"muted\":true}";
  env_state = 1;
  int32_t hvid = mb_host_view_open(5, U16Arg(arg).ptr());
  env_state = saved_env_state;
  CHECK(hvid > 0);
  View *hv = find(hvid);
  if (hv) {
    hv->placed = true;
    hv->shown = false;
    make_web(hv);
    CHECK(hv->hidden_parent_hwnd != NULL);
    ULONGLONG t0 = GetTickCount64();
    while (GetTickCount64() - t0 < 20000 && (!hv->loaded || hv->committed_url.empty()) && !hv->failed) {
      drain_calls_and_messages();
      Sleep(10);
    }
    CHECK(!hv->failed && hv->web != NULL && hv->loaded);
    CHECK(!hv->is_visible);           // put_IsVisible(FALSE) while hidden
    CHECK(!hv->suspended);            // never TrySuspend with background_playback=true
    CHECK(hv->user_muted && hv->muted);
    // Verify real WebView2 IsMuted == TRUE before first navigation completed.
    ComPtr<ICoreWebView2_8> w8;
    BOOL is_muted = FALSE;
    CHECK(SUCCEEDED(hv->web.As(&w8)) && SUCCEEDED(w8->get_IsMuted(&is_muted)) && is_muted == TRUE);
    // Clear user_muted while hidden -> unmuted even while hidden!
    mb_host_view_control(hvid, 41, 0);
    is_muted = TRUE;
    CHECK(SUCCEEDED(w8->get_IsMuted(&is_muted)) && is_muted == FALSE);
    HRESULT mr = S_OK;
    // Verify close() synchronously mutes before calling Close().
    mb_host_view_close(hvid);
    mr = w8->get_IsMuted(&is_muted);
    printf("  close mute readback hr=0x%08lx is_muted=%d\n", (unsigned long)mr, (int)is_muted);
    if (SUCCEEDED(mr)) CHECK(is_muted == TRUE);
  }
  closesocket(ls);
  srv.join();
  WSACleanup();
  g_stub_dcomp = g_stub_under = NULL;
}

// A page's number read from it (`ok` false: it said none in 5 s, its renderer suspended among it).
static double page_number(View *v, const wchar_t *js, bool *ok) {
  auto got = std::make_shared<std::wstring>();
  auto done = std::make_shared<bool>(false);
  *ok = false;
  if (FAILED(v->web->ExecuteScript(js, Callback<ICoreWebView2ExecuteScriptCompletedHandler>(
                                           [got, done](HRESULT r, LPCWSTR json) -> HRESULT {
                                             if (SUCCEEDED(r) && json) *got = json;
                                             *done = true;
                                             return S_OK;
                                           })
                                           .Get())))
    return 0.0;
  for (ULONGLONG t0 = GetTickCount64(); !*done && GetTickCount64() - t0 < 5000; Sleep(5)) drain_calls_and_messages();
  if (got->empty() || *got == L"null") return 0.0;
  *ok = true;
  return _wtof(got->c_str());
}

static void pump_for(ULONGLONG ms) {
  for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < ms; Sleep(5)) drain_calls_and_messages();
}
// How far a page's audio clock goes from here: asked until it is 0.2 s on, 8 s at most (one just started, or started
// again, stands a while first, longer on a slow machine). Its first reading is behind whatever the host told the page
// before it.
static double page_clock_goes(View *v) {
  bool ok = false;
  double from = page_number(v, L"c.currentTime", &ok), on = 0;
  if (!ok) return 0;
  for (ULONGLONG t0 = GetTickCount64(); on < 0.2 && GetTickCount64() - t0 < 8000; pump_for(50)) {
    double now = page_number(v, L"c.currentTime", &ok);
    if (ok) on = now - from;
  }
  return on;
}
// Whether a page put away is suspended (asked of WebView2, done later: 8 s at most) and still is half a second on. (Its
// clock is not asked: a script would have to wake it.)
static bool page_rests(View *v) {
  for (ULONGLONG t0 = GetTickCount64(); !v->suspended && GetTickCount64() - t0 < 8000;) pump_for(20);
  if (!v->suspended) return false;
  pump_for(500);
  return v->suspended;
}

// A page's sound: out of sight with its window it plays on, WebView2 told it is not visible, nothing muted or
// suspended; put away by the app, it is quiet. (Its audio clock read, at no volume.)
static void test_page_sound_out_of_sight(void) {
  if (!env) return;
  printf("win_views_cookie_test: running live page sound out of sight...\n");
  FakeDComp dcomp;
  FakeVisual root;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  HWND old0 = g_stub_hwnds[0], hw = win_cookie_create_hidden_hwnd();
  int old_wid = g_stub_wid, saved_env_state = env_state;
  g_stub_hwnds[0] = hw;
  g_stub_wid = 0;
  ShowWindow(hw, SW_SHOWNA);
  mb_views_window_visible(0, 1);
  const char *kinds[] = {"page", "browser"};
  View *v[2] = {NULL, NULL};
  bool ok = false;
  for (int k = 0; k < 2; k++) {
    env_state = 1;
    int32_t vid = mb_host_view_open(k ? 5 : 2, U16Arg(std::string(k ? "http://127.0.0.1:9/" : "<title>s</title>")).ptr());
    env_state = saved_env_state;
    v[k] = find(vid);
    CHECK(v[k] != NULL);
    if (!v[k]) continue;
    mb_host_view_place(vid, 0, 0, 160, 120, 0, 0, 160, 120, 0, 0, 0, 0, 1);
    make_web(v[k]);
  }
  for (int k = 0; k < 2; k++) {
    if (!v[k]) continue;
    // (the browser's own page for an address that answers nothing is a page as any: an audio clock runs in it)
    for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 20000 && (!v[k]->web || v[k]->loading); Sleep(5))
      drain_calls_and_messages();
    CHECK(v[k]->web && !v[k]->loading);
    if (!v[k]->web) continue;
    page_number(v[k], L"window.c=new AudioContext();{const o=c.createOscillator(),g=c.createGain();g.gain.value=0;"
                      L"o.connect(g);g.connect(c.destination);o.start();c.resume();}0", &ok);
    double run = 0;
    for (int i = 0; i < 200 && run != 1; i++, Sleep(10)) run = page_number(v[k], L"c.state=='running'?1:0", &ok);
    CHECK(ok && run == 1);
  }
  enum { SHOWN, WINDOW_AWAY, PUT_AWAY, BACK, CASES };
  const char *said[] = {"shown", "window out of sight", "put away by the app", "shown again"};
  for (int c = 0; c < CASES; c++) {
    if (c == WINDOW_AWAY) mb_views_window_visible(0, 0);
    for (int k = 0; k < 2 && c >= PUT_AWAY; k++)
      if (v[k]) mb_host_view_place(v[k]->vid, 0, 0, 160, 120, 0, 0, 160, 120, 0, 0, 0, 0, c == BACK);
    bool quiet = c == PUT_AWAY, seen = c == SHOWN || c == BACK;
    for (int k = 0; k < 2; k++) {
      if (!v[k] || !v[k]->web) continue;
      BOOL vis = TRUE, muted = FALSE;
      ComPtr<ICoreWebView2_8> w8;
      v[k]->ctl->get_IsVisible(&vis);
      if (SUCCEEDED(v[k]->web.As(&w8))) w8->get_IsMuted(&muted);
      CHECK((vis != FALSE) == seen && (muted != FALSE) == quiet);
      ULONGLONG t0 = GetTickCount64();
      double on = 0;
      if (!quiet) {
        on = page_clock_goes(v[k]);
        CHECK(on >= 0.2 && !v[k]->suspended);
      } else if (k == 0) {
        // (a browser's page put away is muted alone: its clock goes on)
        CHECK(page_rests(v[k]));
      }
      printf("  page sound: %s, %s: clock %.2f s on in %.2f s, visible %d, muted %d, suspended %d\n", kinds[k], said[c], on,
             (GetTickCount64() - t0) / 1000.0, vis, muted, v[k]->suspended);
    }
    if (c == WINDOW_AWAY) mb_views_window_visible(0, 1);
  }
  for (int k = 0; k < 2; k++)
    if (v[k]) mb_host_view_close(v[k]->vid);
  drain_calls_and_messages();
  g_stub_hwnds[0] = old0;
  g_stub_wid = old_wid;
  DestroyWindow(hw);
  g_stub_dcomp = g_stub_under = NULL;
}

// A page loaded again: past the cache (`reload(bypass_cache=true)`) it and what it loads are asked for anew, with no copy
// to compare; plainly, its script comes from the cache.
static void test_reload_past_cache(void) {
  if (!env) return;
  printf("win_views_cookie_test: running live reload past the cache...\n");
  FakeDComp dcomp;
  FakeVisual root;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  HWND old0 = g_stub_hwnds[0], hw = win_cookie_create_hidden_hwnd();
  int old_wid = g_stub_wid, saved_env_state = env_state;
  g_stub_hwnds[0] = hw;
  g_stub_wid = 0;
  ShowWindow(hw, SW_SHOWNA);
  mb_views_window_visible(0, 1);
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int alen = sizeof addr;
  CHECK(ls != INVALID_SOCKET && bind(ls, (sockaddr *)&addr, sizeof addr) == 0 && listen(ls, 8) == 0 &&
        getsockname(ls, (sockaddr *)&addr, &alen) == 0);
  // (0 the page, 1 its script: how often asked for, and whether the last asked past caches or with a copy to compare)
  std::atomic<int> asked[2], no_cache[2], compared[2];
  for (int i = 0; i < 2; i++) asked[i] = no_cache[i] = compared[i] = 0;
  std::atomic<bool> stop_srv(false);
  std::thread srv([&]() {
    u_long nb = 1;
    ioctlsocket(ls, FIONBIO, &nb);
    while (!stop_srv.load()) {
      SOCKET cs = accept(ls, NULL, NULL);
      if (cs == INVALID_SOCKET) {
        Sleep(5);
        continue;
      }
      u_long blk = 0;
      ioctlsocket(cs, FIONBIO, &blk);
      DWORD wait_ms = 1000;  // (a connection opened ahead and never asked on holds up none after it)
      setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, (const char *)&wait_ms, sizeof wait_ms);
      std::string req;
      char buf[2048];
      for (int n; req.find("\r\n\r\n") == std::string::npos && (n = recv(cs, buf, sizeof buf, 0)) > 0;) req.append(buf, n);
      for (char &c : req) c = (char)tolower((unsigned char)c);
      int k = req.compare(0, 11, "get /cached") ? -1 : req.compare(11, 3, ".js") ? 0 : 1;
      if (k >= 0) {
        no_cache[k] = req.find("\r\ncache-control: no-cache") != std::string::npos;
        compared[k] = req.find("\r\nif-none-match:") != std::string::npos;
        asked[k]++;
      }
      std::string body = k == 0 ? "<!doctype html><title>c</title><script src='/cached.js'></script>" : "window.ran=1";
      std::string resp = std::string("HTTP/1.1 200 OK\r\nContent-Type: ") + (k == 0 ? "text/html" : "text/javascript") +
                         "\r\nCache-Control: max-age=600\r\nETag: \"1\"\r\nContent-Length: " +
                         std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
      send(cs, resp.data(), (int)resp.size(), 0);
      closesocket(cs);
    }
    closesocket(ls);
  });
  std::string url = "http://127.0.0.1:" + std::to_string(ntohs(addr.sin_port)) + "/cached";
  env_state = 1;
  int32_t vid = mb_host_view_open(5, U16Arg(url).ptr());
  env_state = saved_env_state;
  View *v = find(vid);
  CHECK(v != NULL);
  if (v) {
    mb_host_view_place(vid, 0, 0, 160, 120, 0, 0, 160, 120, 0, 0, 0, 0, 1);
    make_web(v);
    const char *said[] = {"first", "again", "past the cache"};
    int before[2] = {0, 0};
    for (int c = 0; c < 3; c++) {
      if (c) mb_host_view_control(vid, 7, c == 2 ? 1 : 0);
      // (loaded: the page asked for again and its script run in it, marked by what the last load was not)
      bool ok = false;
      double ran = 0;
      for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 20000 && ran != 1; Sleep(5)) {
        drain_calls_and_messages();
        if (v->web && !v->loading && asked[0] > before[0])
          ran = page_number(v, L"window.ran&&!window.old&&document.readyState=='complete'?1:0", &ok);
      }
      CHECK(ran == 1);
      if (v->web) page_number(v, L"window.old=1", &ok);
      for (int k = 0; k < 2; k++)
        printf("  reload past the cache: %s: %s asked %d times, the last no-cache %d, if-none-match %d\n", said[c],
               k ? "script" : "page", asked[k].load(), no_cache[k].load(), compared[k].load());
      if (c == 1) CHECK(asked[0] == before[0] + 1 && !(asked[1] > before[1] && no_cache[1]));
      if (c == 2)
        for (int k = 0; k < 2; k++) CHECK(asked[k] == before[k] + 1 && no_cache[k] && !compared[k]);
      for (int k = 0; k < 2; k++) before[k] = asked[k];
    }
    mb_host_view_close(vid);
  }
  drain_calls_and_messages();
  stop_srv.store(true);
  srv.join();
  WSACleanup();
  g_stub_hwnds[0] = old0;
  g_stub_wid = old_wid;
  DestroyWindow(hw);
  g_stub_dcomp = g_stub_under = NULL;
}

// A real page with the keyboard, keys sent as the system's come: which of them the app is asked about first, and as
// which window's, with another window in place as they come (win_app.c: the first is, between frames and input).
static void press_key(WORD vk, int mods) {
  static const struct { WORD vk; int bit; } held[] = {{VK_SHIFT, 1}, {VK_CONTROL, 2}, {VK_MENU, 4}};
  std::vector<INPUT> in;
  auto add = [&in](WORD k, bool up) {
    INPUT i = {};
    i.type = INPUT_KEYBOARD;
    i.ki.wVk = k;
    i.ki.wScan = (WORD)MapVirtualKeyW(k, MAPVK_VK_TO_VSC);
    bool ext = (k >= VK_PRIOR && k <= VK_DOWN) || k == VK_INSERT || k == VK_DELETE;
    i.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | (ext ? KEYEVENTF_EXTENDEDKEY : 0);
    in.push_back(i);
  };
  for (auto &h : held) if (mods & h.bit) add(h.vk, false);
  add(vk, false);
  add(vk, true);
  for (auto &h : held) if (mods & h.bit) add(h.vk, true);
  CHECK(SendInput((UINT)in.size(), in.data(), sizeof(INPUT)) == in.size());
}
// `h` in front, where the system sends the keys: the system refuses a program that had no input last, so one empty mouse
// input first (as win_fg_take.h's).
static bool bring_front(HWND h) {
  for (ULONGLONG t0 = GetTickCount64(); GetForegroundWindow() != h && GetTickCount64() - t0 < 10000; pump_for(20)) {
    INPUT i = {};
    i.type = INPUT_MOUSE;
    SendInput(1, &i, sizeof i);
    SetForegroundWindow(h);
  }
  return GetForegroundWindow() == h;
}
// Whether a browser sent to an address that cannot be opened shows its own page for it. Till then what a test puts in
// the page goes with the document it is put in, as this one takes its place.
static bool error_page_up(View *v) {
  return v->web && !v->loading && v->content_error && v->error_kind != 0;
}
static bool error_page_or_said(View *v, const char *test) {
  if (error_page_up(v)) return true;
  fprintf(stderr, "FAILED: %s: the page did not load in 20 s: web view %d, loading %d, error page %d, error kind %d\n", test,
          v->web != NULL, v->loading, v->content_error, v->error_kind);
  g_failed++;
  return false;
}
// What AltGr types in a page is the page's, the app never asked: right Alt+E on a German keyboard is the euro sign there.
// A key the layout types nothing with, and the left Ctrl and Alt, stay a shortcut asked about; left to the page, the
// latter types there too. (Taken, it types there all the same: WebView2 keeps the key from the page, not its character.)
static void test_page_altgr(void) {
  if (!env) return;
  printf("win_views_cookie_test: running live AltGr in a page...\n");
  FakeDComp dcomp;
  FakeVisual root;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  int was_wid = g_stub_wid, saved_env_state = env_state;
  HWND was = g_stub_hwnds[0];
  HWND hw = g_stub_hwnds[0] = CreateWindowExW(0, L"STATIC", L"altgr", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 400, 300,
                                              NULL, NULL, GetModuleHandleW(NULL), NULL);
  g_stub_wid = 0;
  mb_views_window_visible(0, 1);
  env_state = 1;
  int32_t vid = mb_host_view_open(5, U16Arg(std::string("http://127.0.0.1:9/")).ptr());
  env_state = saved_env_state;
  View *v = find(vid);
  mb_host_view_place(vid, 0, 0, 300, 200, 0, 0, 300, 200, 0, 0, 0, 0, 1);
  make_web(v);
  for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 20000 && !error_page_up(v); Sleep(5))
    drain_calls_and_messages();
  bool up = error_page_or_said(v, "AltGr in a page");
  HKL had = GetKeyboardLayout(0), german = LoadKeyboardLayoutW(L"00000407", KLF_ACTIVATE);
  CHECK(v->web != NULL && german && GetKeyboardLayout(0) == german);
  bool ok = false;
  auto page_is = [&](const wchar_t *js) {
    for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 5000; pump_for(10))
      if (page_number(v, js, &ok) == 1) return true;
    return false;
  };
  if (up) {
    page_number(v, L"document.body.innerHTML='<input id=i>';i.focus();1", &ok);
    CHECK(bring_front(hw));
    mb_host_view_control(vid, 40, 0);
    CHECK(page_is(L"document.hasFocus()?1:0"));
    // (the page's keys are its browser's thread's to type: its layout turned as the system's switcher does)
    GUITHREADINFO gi = {sizeof gi};
    CHECK(GetGUIThreadInfo(0, &gi) && gi.hwndFocus);
    PostMessageW(gi.hwndFocus, WM_INPUTLANGCHANGEREQUEST, 0, (LPARAM)german);
    DWORD keys_of = GetWindowThreadProcessId(gi.hwndFocus, NULL);
    for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 3000 && GetKeyboardLayout(keys_of) != german;) pump_for(10);
    CHECK(GetKeyboardLayout(keys_of) == german);
    struct { std::vector<WORD> held; WORD vk; const char *asked; const wchar_t *typed, *what; } keys[] = {
      {{VK_RMENU}, 'E', "", L"\\u20ac", L"right Alt+E"},
      {{VK_RMENU}, 'Q', "", L"@", L"right Alt+Q"},
      {{VK_RMENU}, 'L', "0:1108/6 0:1108/6+ ", L"", L"right Alt+L, which types nothing"},
      {{VK_LCONTROL, VK_LMENU}, 'E', "0:1101/6 0:1101/6+ ", L"\\u20ac", L"left Ctrl+Alt+E, asked and left"},
    };
    for (auto &k : keys) {
      g_keys_asked.clear();
      page_number(v, L"i.value='';1", &ok);
      std::vector<INPUT> in;
      auto add = [&in](WORD vk, bool up) {
        INPUT n = {};
        n.type = INPUT_KEYBOARD;
        n.ki.wVk = vk;
        n.ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        n.ki.dwFlags = (up ? KEYEVENTF_KEYUP : 0) | (vk == VK_RMENU ? KEYEVENTF_EXTENDEDKEY : 0);
        in.push_back(n);
      };
      for (WORD h : k.held) add(h, false);
      add(k.vk, false);
      add(k.vk, true);
      for (WORD h : k.held) add(h, true);
      // (then a plain one: by then the key is dealt with)
      add('X', false);
      add('X', true);
      CHECK(SendInput((UINT)in.size(), in.data(), sizeof(INPUT)) == in.size());
      std::wstring js = std::wstring(L"i.value==='") + k.typed + L"x'?1:0";
      bool typed = page_is(js.c_str());
      if (g_keys_asked != k.asked || !typed) {
        int n = (int)page_number(v, L"i.value.length", &ok), first = (int)page_number(v, L"i.value.charCodeAt(0)||0", &ok);
        fprintf(stderr, "FAILED: AltGr in a page: %ls: asked \"%s\" (want \"%s\"), the page typed %d, the first U+%04X\n",
                k.what, g_keys_asked.c_str(), k.asked, n, first);
        g_failed++;
      }
    }
    PostMessageW(gi.hwndFocus, WM_INPUTLANGCHANGEREQUEST, 0, (LPARAM)had);
  }
  ActivateKeyboardLayout(had, 0);
  mb_host_view_close(vid);
  drain_calls_and_messages();
  DestroyWindow(hw);
  g_stub_hwnds[0] = was;
  g_stub_wid = was_wid;
  g_stub_dcomp = g_stub_under = NULL;
}

static void test_page_keys(void) {
  if (!env) return;
  printf("win_views_cookie_test: running live page keys...\n");
  FakeDComp dcomp;
  FakeVisual root, side;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  g_side_under = static_cast<IDCompositionVisual *>(&side);
  int was_wid = g_stub_wid, saved_env_state = env_state;
  HWND was[2] = {g_stub_hwnds[0], g_stub_hwnds[1]};
  // (both there from the start: a web view is made in the first, then moved to its own)
  for (HWND &h : g_stub_hwnds) {
    h = CreateWindowExW(0, L"STATIC", L"keys", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 400, 300, NULL, NULL,
                        GetModuleHandleW(NULL), NULL);
    CHECK(h != NULL);
  }
  for (int wid = 0; wid < 2; wid++) {
    HWND hw = g_stub_hwnds[wid];
    g_stub_wid = wid;
    mb_views_window_visible(wid, 1);
    env_state = 1;
    int32_t vid = mb_host_view_open(5, U16Arg(std::string("http://127.0.0.1:9/")).ptr());
    env_state = saved_env_state;
    View *v = find(vid);
    mb_host_view_place(vid, 0, 0, 300, 200, 0, 0, 300, 200, 0, 0, 0, 0, 1);
    make_web(v);
    for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 20000 && !error_page_up(v); Sleep(5))
      drain_calls_and_messages();
    if (!error_page_or_said(v, "page keys")) {
      mb_host_view_close(vid);
      drain_calls_and_messages();
      break;
    }
    // (what the page hears, kept in it; what it would do with a key not done)
    bool ok = false;
    page_number(v, L"window.heard='';addEventListener('keydown',e=>{heard+=e.key+' ';e.preventDefault()},true);1", &ok);
    CHECK(ok);
    CHECK(bring_front(hw));
    mb_host_view_control(vid, 40, 0);
    for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 5000 && page_number(v, L"document.hasFocus()?1:0", &ok) != 1;)
      pump_for(20);
    CHECK(page_number(v, L"document.hasFocus()?1:0", &ok) == 1);
    // (the other window in place: the first as the second's page has its keys)
    g_stub_wid = 1 - wid;
    // Each key, then a plain one the page alone hears: by then the key is dealt with.
    auto sent = [&](WORD vk, int mods) {
      g_keys_asked.clear();
      page_number(v, L"heard='';1", &ok);
      press_key(vk, mods);
      press_key('Q', 0);
      for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 5000 && page_number(v, L"heard.endsWith('q ')?1:0", &ok) != 1;)
        pump_for(5);
    };
    auto heard = [&](const wchar_t *what) {
      std::wstring js = std::wstring(L"heard==='") + what + L"q '?1:0";
      return page_number(v, js.c_str(), &ok) == 1;
    };
    struct { WORD vk; int mods, code; const wchar_t *page; } keys[] = {
      {'L', 2, 1000 + 'l', L"Control l "},
      {VK_ESCAPE, 0, 17, L"Escape "},
      {VK_LEFT, 0, 3, L"ArrowLeft "},
      {VK_HOME, 0, 8, L"Home "},
      {VK_NEXT, 0, 16, L"PageDown "},
      {VK_F2, 0, 43, L"F2 "},
      {VK_F5, 0, 46, L"F5 "},
      {VK_F9, 0, 50, L"F9 "},
      {VK_END, 2, 9, L"Control End "},
      {VK_PRIOR, 2, 15, L"Control PageUp "},
      {VK_DELETE, 2, 2, L"Control Delete "},
      {VK_TAB, 2, 18, L"Control Tab "},
      {VK_F6, 4, 47, L"Alt F6 "},
      {VK_TAB, 0, 0, L"Tab "},
      {VK_RETURN, 0, 0, L"Enter "},
      {VK_DELETE, 0, 0, L"Delete "},
      {VK_BACK, 0, 0, L"Backspace "},
      {'A', 0, 0, L"a "},
    };
    for (auto &k : keys) {
      std::string asked = std::to_string(wid) + ":" + std::to_string(k.code) + "/" + std::to_string(k.mods);
      for (int take = 0; take < (k.code ? 3 : 1); take++) {
        std::string want = !k.code ? "" : take == 1 ? asked + " " : asked + " " + asked + "+ ";
        g_keys_take = take;
        sent(k.vk, k.mods);
        bool page_has = take ? page_number(v, L"heard.split(' ').length", &ok) == (k.mods ? 3 : 2) : heard(k.page);
        if (g_keys_asked != want || !page_has) {
          fprintf(stderr, "FAILED: page keys: window %d key 0x%x mods %d %s: asked \"%s\" (want \"%s\"), the page %s\n", wid,
                  k.vk, k.mods, take == 2 ? "taken as left over" : take ? "taken" : "left", g_keys_asked.c_str(), want.c_str(),
                  page_has ? "as wanted" : "heard others");
          g_failed++;
        }
      }
    }
    g_keys_take = 0;
    mb_host_view_close(vid);
    drain_calls_and_messages();
  }
  for (int wid = 0; wid < 2; wid++) {
    DestroyWindow(g_stub_hwnds[wid]);
    g_stub_hwnds[wid] = was[wid];
  }
  g_stub_wid = was_wid;
  g_stub_dcomp = g_stub_under = NULL;
  g_side_under = NULL;
}

// Runs the app's calls and the messages for `ms`, or until `done`.
static bool pump_until(ULONGLONG ms, const std::function<bool()> &done) {
  for (ULONGLONG t0 = GetTickCount64(); !done(); Sleep(5)) {
    if (GetTickCount64() - t0 > ms) return false;
    drain_calls_and_messages();
  }
  return true;
}
// A browser page and its window's place in use: a loss told once as another window comes to the front, the keyboard the
// page's again and told once as its own does; not where the app gave the keyboard elsewhere meanwhile, nor to a page that
// had none.
static LRESULT CALLBACK focus_window_proc(HWND h, UINT m, WPARAM w, LPARAM l) {
  // (as win_app.c's)
  if (m == WM_ACTIVATE && LOWORD(w) == WA_INACTIVE && h == g_stub_hwnds[0]) mb_views_window_left(0);
  if (m == WM_SETFOCUS && h == g_stub_hwnds[0]) {
    mb_views_focus_back(0);
    return 0;
  }
  return DefWindowProcW(h, m, w, l);
}
static View *focus_view(int wid) {
  int saved = g_stub_wid, saved_env_state = env_state;
  env_state = 1;
  g_stub_wid = wid;
  int32_t vid = mb_host_view_open(5, U16Arg(std::string("http://127.0.0.1:9/")).ptr());
  mb_host_view_place(vid, 0, 0, 160, 120, 0, 0, 160, 120, 0, 0, 0, 0, 1);
  g_stub_wid = saved;
  env_state = saved_env_state;
  return find(vid);
}
static void test_browser_focus_and_its_window(void) {
  if (!env) return;
  printf("win_views_cookie_test: running live focus and its window...\n");
  FakeDComp dcomp;
  FakeVisual root, side;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  g_side_under = static_cast<IDCompositionVisual *>(&side);
  WNDCLASSW wc = {};
  wc.lpfnWndProc = focus_window_proc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"InvarFocusTest";
  RegisterClassW(&wc);
  int was_wid = g_stub_wid;
  HWND was[2] = {g_stub_hwnds[0], g_stub_hwnds[1]};
  for (int i = 0; i < 2; i++)
    g_stub_hwnds[i] = CreateWindowExW(0, wc.lpszClassName, L"focus", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40 + 300 * i, 40, 280,
                                      220, NULL, NULL, wc.hInstance, NULL);
  HWND hw = g_stub_hwnds[0], side_h = g_stub_hwnds[1];
  g_stub_wid = 0;
  // (another program's window, as far as this thread knows: one of a thread of its own)
  std::atomic<HWND> far_h(NULL);
  std::thread other([&]() {
    far_h = CreateWindowExW(0, L"InvarFocusTest", L"far", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 300, 280, 200, NULL, NULL,
                            GetModuleHandleW(NULL), NULL);
    MSG m;
    while (GetMessageW(&m, NULL, 0, 0) > 0) DispatchMessageW(&m);
    DestroyWindow(far_h);
  });
  CHECK(pump_until(5000, [&] { return far_h.load() != NULL; }));
  mb_views_window_visible(0, 1);
  mb_views_window_visible(1, 1);
  auto focus_said = [](View *v) {
    std::string s;
    for (auto &e : v->said) {
      if (e == L"{\"focus\":true}") s += "true ";
      if (e == L"{\"focus\":false}") s += "false ";
    }
    v->said.clear();
    return s;
  };
  View *v = focus_view(0);
  make_web(v);
  CHECK(pump_until(20000, [&] { return v->web && !v->loading; }));
  bool ok = false;
  auto page_has = [&] { return page_number(v, L"document.hasFocus()?1:0", &ok) == 1; };
  CHECK(bring_front(hw));
  mb_host_view_control(v->vid, 40, 0);
  CHECK(pump_until(5000, [&] { return v->browser_focused && page_has(); }));
  pump_until(300, [] { return false; });
  CHECK(focus_said(v) == "true ");
  struct { HWND h; const char *what; } away[] = {{far_h.load(), "another thread's window"}, {side_h, "another window of ours"}};
  for (auto &a : away) {
    // (gone and back; then gone, the keyboard given to the canvas, and back)
    for (int given = 0; given < 2; given++) {
      CHECK(bring_front(a.h));
      pump_until(2000, [&] { return !v->browser_focused; });
      pump_until(300, [] { return false; });
      std::string lost = focus_said(v);
      if (given) mb_host_view_control(v->vid, 40, 1);
      CHECK(bring_front(hw));
      pump_until(given ? 700 : 3000, [&] { return !given && v->browser_focused; });
      pump_until(300, [] { return false; });
      std::string back = focus_said(v);
      bool has = page_has();
      if (lost != "false " || back != (given ? "" : "true ") || has != !given) {
        fprintf(stderr, "FAILED: focus and its window: %s%s: told \"%s\" as it left, \"%s\" as it came back, the page %s\n",
                a.what, given ? ", the canvas given the keyboard meanwhile" : "", lost.c_str(), back.c_str(),
                has ? "has the keyboard" : "has none");
        g_failed++;
      }
    }
    mb_host_view_control(v->vid, 40, 0);
    CHECK(pump_until(3000, [&] { return v->browser_focused; }));
    focus_said(v);
  }
  // (at once, before the page says it lost it)
  SetForegroundWindow(side_h);
  SetForegroundWindow(hw);
  pump_until(1500, [] { return false; });
  CHECK(v->browser_focused && page_has());
  focus_said(v);

  // Whether a page may take the keyboard is its own window's to say, not the one's in place as it is asked: a focus asked
  // before its web view is made, then one after. `may` its window's, the other's the contrary.
  for (int may = 0; may < 2; may++) {
    g_stub_may_focus[1] = may;
    g_stub_may_focus[0] = !may;
    CHECK(bring_front(side_h));
    SetFocus(side_h);
    View *q = focus_view(1);
    int32_t qid = q->vid;
    g_stub_wid = 1;
    mb_host_view_control(qid, 40, 0);
    CHECK(q->pending_focus);
    g_stub_wid = 0;
    make_web(q);
    CHECK(pump_until(20000, [&] { return q->web && !q->loading; }));
    pump_until(may ? 3000 : 700, [&] { return may && q->browser_focused; });
    if (q->browser_focused != (may != 0)) {
      fprintf(stderr, "FAILED: focus queued for a page whose window %s: the page %s it\n", may ? "takes it" : "does not take it",
              q->browser_focused ? "has" : "has not");
      g_failed++;
    }
    SetFocus(side_h);
    CHECK(pump_until(3000, [&] { return !q->browser_focused; }));
    mb_host_view_control(qid, 40, 0);
    pump_until(may ? 3000 : 700, [&] { return may && q->browser_focused; });
    if (q->browser_focused != (may != 0)) {
      fprintf(stderr, "FAILED: focus asked for a page whose window %s: the page %s it\n", may ? "takes it" : "does not take it",
              q->browser_focused ? "has" : "has not");
      g_failed++;
    }
    mb_host_view_close(qid);
    drain_calls_and_messages();
  }
  g_stub_may_focus[0] = g_stub_may_focus[1] = 1;

  mb_host_view_close(v->vid);
  drain_calls_and_messages();
  PostMessageW(far_h, WM_NULL, 0, 0);
  PostThreadMessageW(GetWindowThreadProcessId(far_h, NULL), WM_QUIT, 0, 0);
  other.join();
  for (int i = 0; i < 2; i++) {
    DestroyWindow(g_stub_hwnds[i]);
    g_stub_hwnds[i] = was[i];
  }
  g_stub_wid = was_wid;
  g_stub_dcomp = g_stub_under = NULL;
  g_side_under = NULL;
}

// A page's `media_needs_tap` (NativeView::page) in a real WebView2 in the environment an app has, which no option is
// given to: run in a process of its own (`--page-needs-tap`), as this one's is given a policy that lets pages sound
// (make_cookie_test_env_options). An <audio>, a <video> with sound and Web Audio are held back till the page is pressed,
// with the setting and without it (WebView2's own default), and sound as its press's handler starts them.
static int run_page_needs_tap_child(void) {
  if (FAILED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED))) return 2;
  static wchar_t data[MAX_PATH * 2];
  DWORD tn = GetTempPathW(MAX_PATH, data);
  if (!tn || tn >= MAX_PATH) return 3;
  wcscat_s(data, (L"invar-page-tap-" + std::to_wstring((unsigned)GetCurrentProcessId())).c_str());
  CreateDirectoryW(data, NULL);
  g_stub_data_said = data;
  FakeDComp dcomp;
  FakeVisual root;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  HWND hw = win_cookie_create_hidden_hwnd();
  g_stub_hwnds[0] = hw;
  g_stub_wid = 0;
  ShowWindow(hw, SW_SHOWNA);
  mb_views_window_visible(0, 1);
  const std::string page = MEDIA_TAP_PAGE;
  const char *said[] = {"no settings", "media_needs_tap true"};
  View *v[2];
  for (int k = 0; k < 2; k++) {
    int32_t vid = mb_host_view_open(k ? 7 : 2, U16Arg(k ? "{\"media_needs_tap\":true}\n" + page : page).ptr());
    v[k] = find(vid);
    CHECK(v[k] && v[k]->kind == 2 && v[k]->html == page);
    if (!v[k]) return 4;
    mb_host_view_place(vid, 0, 0, 160, 120, 0, 0, 160, 120, 0, 0, 0, 0, 1);
  }
  bool ok = false;
  auto until = [&](View *of, int all, ULONGLONG ms) {
    int n = 0;
    for (ULONGLONG t0 = GetTickCount64(); (n & all) != all && GetTickCount64() - t0 < ms; pump_for(10)) {
      double got = page_number(of, L"n", &ok);
      if (ok) n = (int)got;
    }
    return n;
  };
  for (int k = 0; k < 2; k++) {
    for (ULONGLONG t0 = GetTickCount64(); GetTickCount64() - t0 < 30000 && (!v[k]->web || v[k]->loading); Sleep(5))
      drain_calls_and_messages();
    CHECK(v[k]->web && !v[k]->loading);
    if (!v[k]->web) return 5;
    int n = until(v[k], TAP_REFUSED | TAP_MUTED_PLAYS, 10000);
    printf("  page needs a tap: %s: %d before a press\n", said[k], n);
    CHECK((n & TAP_REFUSED) == TAP_REFUSED && !(n & (TAP_SOUNDS | TAP_PRESSED)));
    CHECK(page_number(v[k], L"c.state=='suspended'&&c.currentTime==0&&a.paused&&document.getElementById('v').paused?1:0",
                      &ok) == 1);
    // (a press as the system's mouse makes one, sent through the browser's own input: the page's handler starts them)
    for (const wchar_t *type : {L"mousePressed", L"mouseReleased"})
      v[k]->web->CallDevToolsProtocolMethod(
          L"Input.dispatchMouseEvent",
          (std::wstring(L"{\"type\":\"") + type + L"\",\"x\":40,\"y\":40,\"button\":\"left\",\"clickCount\":1}").c_str(), NULL);
    n = until(v[k], TAP_PRESSED | TAP_SOUNDS, 15000);
    printf("  page needs a tap: %s: %d after it\n", said[k], n);
    CHECK((n & (TAP_PRESSED | TAP_SOUNDS)) == (TAP_PRESSED | TAP_SOUNDS) && !(n & TAP_EARLY));
  }
  // settings that are not one: no view
  for (const char *bad : {"<p>no settings", "{\"media_needs_tap\":1}\n<p>", "{\"x\":true}\n<p>", "[true]\n<p>", "\n<p>"})
    CHECK(mb_host_view_open(7, U16Arg(std::string(bad)).ptr()) == 0);
  for (int k = 0; k < 2; k++) mb_host_view_close(v[k]->vid);
  drain_calls_and_messages();
  fflush(stdout);
  fflush(stderr);
  TerminateProcess(GetCurrentProcess(), g_failed ? 1 : 0);
  return 1;
}

// (started before a part's live tests and waited for after them: it runs beside them)
static HANDLE page_needs_tap_child;
static void test_page_needs_tap_started(void) {
  LPWSTR ver = NULL;
  bool here = SUCCEEDED(GetAvailableCoreWebView2BrowserVersionString(runtime_dir(), &ver)) && ver && *ver;
  CoTaskMemFree(ver);
  wchar_t exe[MAX_PATH * 2];
  DWORD n = here ? GetModuleFileNameW(NULL, exe, MAX_PATH * 2) : 0;
  if (!n || n >= MAX_PATH * 2) return;
  std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --page-needs-tap";
  STARTUPINFOW si = {sizeof si};
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
  si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
  SetHandleInformation(si.hStdOutput, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  SetHandleInformation(si.hStdError, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
  PROCESS_INFORMATION pi = {};
  BOOL ok = CreateProcessW(exe, &cmd[0], NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
  CHECK(ok != FALSE);
  if (!ok) return;
  CloseHandle(pi.hThread);
  page_needs_tap_child = pi.hProcess;
}
static void test_page_needs_tap_ended(void) {
  HANDLE child = page_needs_tap_child;
  page_needs_tap_child = NULL;
  if (!child) return;
  DWORD ec = 99;
  if (WaitForSingleObject(child, 60000) == WAIT_OBJECT_0) GetExitCodeProcess(child, &ec);
  else TerminateProcess(child, 99);
  CloseHandle(child);
  printf("  page needs a tap: child exit %lu\n", (unsigned long)ec);
  CHECK(ec == 0);
}

static void test_browser_mute_order_and_parent_handoff(void) {
  struct MuteEventLog {
    std::vector<std::string> events;
    bool has_before(const char *a, const char *b) const {
      size_t ia = events.size(), ib = events.size();
      for (size_t i = 0; i < events.size(); i++) {
        if (ia == events.size() && events[i] == a) ia = i;
        if (ib == events.size() && events[i] == b) ib = i;
      }
      return ia < ib && ib < events.size();
    }
  };
  struct FakeWeb8 : public ICoreWebView2_8 {
    FakeUnk u;
    MuteEventLog *log = NULL;
    bool muted = false;
    INT64 next_tok = 1;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **p) override {
      if (!p) return E_POINTER;
      *p = NULL;
      if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2) || riid == __uuidof(ICoreWebView2_2) ||
          riid == __uuidof(ICoreWebView2_3) || riid == __uuidof(ICoreWebView2_4) ||
          riid == __uuidof(ICoreWebView2_5) || riid == __uuidof(ICoreWebView2_6) ||
          riid == __uuidof(ICoreWebView2_7) || riid == __uuidof(ICoreWebView2_8)) {
        *p = static_cast<ICoreWebView2_8 *>(this);
        AddRef();
        return S_OK;
      }
      return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef(void) override { return ++u.rc; }
    ULONG STDMETHODCALLTYPE Release(void) override { return u.rc ? --u.rc : 0; }
    HRESULT STDMETHODCALLTYPE get_Settings(ICoreWebView2Settings **) override { return E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE get_Source(LPWSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Navigate(LPCWSTR) override {
      if (log) log->events.push_back("nav");
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE NavigateToString(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE add_NavigationStarting(ICoreWebView2NavigationStartingEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_NavigationStarting(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_ContentLoading(ICoreWebView2ContentLoadingEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_ContentLoading(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_SourceChanged(ICoreWebView2SourceChangedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_SourceChanged(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_HistoryChanged(ICoreWebView2HistoryChangedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_HistoryChanged(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_NavigationCompleted(ICoreWebView2NavigationCompletedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_NavigationCompleted(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_FrameNavigationStarting(ICoreWebView2NavigationStartingEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_FrameNavigationStarting(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_FrameNavigationCompleted(ICoreWebView2NavigationCompletedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_FrameNavigationCompleted(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_ScriptDialogOpening(ICoreWebView2ScriptDialogOpeningEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_ScriptDialogOpening(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_PermissionRequested(ICoreWebView2PermissionRequestedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_PermissionRequested(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_ProcessFailed(ICoreWebView2ProcessFailedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_ProcessFailed(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE AddScriptToExecuteOnDocumentCreated(LPCWSTR, ICoreWebView2AddScriptToExecuteOnDocumentCreatedCompletedHandler *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RemoveScriptToExecuteOnDocumentCreated(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ExecuteScript(LPCWSTR js, ICoreWebView2ExecuteScriptCompletedHandler *) override {
      if (log && js && wcsstr(js, L"__invarAudio('suspend'")) log->events.push_back("hold");
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CapturePreview(COREWEBVIEW2_CAPTURE_PREVIEW_IMAGE_FORMAT, IStream *, ICoreWebView2CapturePreviewCompletedHandler *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Reload(void) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE PostWebMessageAsJson(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE PostWebMessageAsString(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE add_WebMessageReceived(ICoreWebView2WebMessageReceivedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_WebMessageReceived(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE CallDevToolsProtocolMethod(LPCWSTR, LPCWSTR, ICoreWebView2CallDevToolsProtocolMethodCompletedHandler *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_BrowserProcessId(UINT32 *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_CanGoBack(BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_CanGoForward(BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE GoBack(void) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GoForward(void) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDevToolsProtocolEventReceiver(LPCWSTR, ICoreWebView2DevToolsProtocolEventReceiver **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE Stop(void) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_NewWindowRequested(ICoreWebView2NewWindowRequestedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_NewWindowRequested(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_DocumentTitleChanged(ICoreWebView2DocumentTitleChangedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_DocumentTitleChanged(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_DocumentTitle(LPWSTR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE AddHostObjectToScript(LPCWSTR, VARIANT *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE RemoveHostObjectFromScript(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE OpenDevToolsWindow(void) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE add_ContainsFullScreenElementChanged(ICoreWebView2ContainsFullScreenElementChangedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_ContainsFullScreenElementChanged(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_ContainsFullScreenElement(BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE add_WebResourceRequested(ICoreWebView2WebResourceRequestedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_WebResourceRequested(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE AddWebResourceRequestedFilter(const LPCWSTR, const COREWEBVIEW2_WEB_RESOURCE_CONTEXT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE RemoveWebResourceRequestedFilter(const LPCWSTR, const COREWEBVIEW2_WEB_RESOURCE_CONTEXT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_WindowCloseRequested(ICoreWebView2WindowCloseRequestedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_WindowCloseRequested(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_WebResourceResponseReceived(ICoreWebView2WebResourceResponseReceivedEventHandler *, EventRegistrationToken *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE remove_WebResourceResponseReceived(EventRegistrationToken) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE NavigateWithWebResourceRequest(ICoreWebView2WebResourceRequest *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE add_DOMContentLoaded(ICoreWebView2DOMContentLoadedEventHandler *, EventRegistrationToken *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE remove_DOMContentLoaded(EventRegistrationToken) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_CookieManager(ICoreWebView2CookieManager **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Environment(ICoreWebView2Environment **) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE TrySuspend(ICoreWebView2TrySuspendCompletedHandler *) override {
      if (log) log->events.push_back("suspend");
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Resume(void) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_IsSuspended(BOOL *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetVirtualHostNameToFolderMapping(LPCWSTR, LPCWSTR, COREWEBVIEW2_HOST_RESOURCE_ACCESS_KIND) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE ClearVirtualHostNameToFolderMapping(LPCWSTR) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE add_FrameCreated(ICoreWebView2FrameCreatedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_FrameCreated(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_DownloadStarting(ICoreWebView2DownloadStartingEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_DownloadStarting(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_ClientCertificateRequested(ICoreWebView2ClientCertificateRequestedEventHandler *, EventRegistrationToken *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE remove_ClientCertificateRequested(EventRegistrationToken) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE OpenTaskManagerWindow(void) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE PrintToPdf(LPCWSTR, ICoreWebView2PrintSettings *, ICoreWebView2PrintToPdfCompletedHandler *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE add_IsMutedChanged(ICoreWebView2IsMutedChangedEventHandler *, EventRegistrationToken *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE remove_IsMutedChanged(EventRegistrationToken) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_IsMuted(BOOL *value) override {
      if (!value) return E_POINTER;
      *value = muted ? TRUE : FALSE;
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_IsMuted(BOOL value) override {
      muted = value != FALSE;
      if (log) log->events.push_back(muted ? "mute:1" : "mute:0");
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE add_IsDocumentPlayingAudioChanged(ICoreWebView2IsDocumentPlayingAudioChangedEventHandler *, EventRegistrationToken *t) override { if (t) t->value = next_tok++; return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_IsDocumentPlayingAudioChanged(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_IsDocumentPlayingAudio(BOOL *value) override {
      if (!value) return E_POINTER;
      *value = FALSE;
      return S_OK;
    }
  };
  struct FakeCtrl : public ICoreWebView2Controller {
    FakeUnk u;
    MuteEventLog *log = NULL;
    FakeWeb8 *web = NULL;
    ICoreWebView2CompositionController *comp = NULL;
    HWND hw0 = NULL, hw1 = NULL, last_parent = NULL;
    int parent_calls = 0;
    bool fail_parent = false, visible = false, closed = false;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **p) override {
      if (!p) return E_POINTER;
      *p = NULL;
      if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2Controller)) {
        *p = static_cast<ICoreWebView2Controller *>(this);
        AddRef();
        return S_OK;
      }
      if (riid == __uuidof(ICoreWebView2CompositionController) && comp) {
        *p = comp;
        comp->AddRef();
        return S_OK;
      }
      return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef(void) override { return ++u.rc; }
    ULONG STDMETHODCALLTYPE Release(void) override { return u.rc ? --u.rc : 0; }
    HRESULT STDMETHODCALLTYPE get_IsVisible(BOOL *isVisible) override {
      if (!isVisible) return E_POINTER;
      *isVisible = visible ? TRUE : FALSE;
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_IsVisible(BOOL isVisible) override {
      visible = isVisible != FALSE;
      if (log) log->events.push_back(visible ? "vis:1" : "vis:0");
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_Bounds(RECT *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_Bounds(RECT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_ZoomFactor(double *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE put_ZoomFactor(double) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE add_ZoomFactorChanged(ICoreWebView2ZoomFactorChangedEventHandler *, EventRegistrationToken *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE remove_ZoomFactorChanged(EventRegistrationToken) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE SetBoundsAndZoomFactor(RECT, double) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON) override {
      if (log) log->events.push_back("focus");
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE add_MoveFocusRequested(ICoreWebView2MoveFocusRequestedEventHandler *, EventRegistrationToken *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE remove_MoveFocusRequested(EventRegistrationToken) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE add_GotFocus(ICoreWebView2FocusChangedEventHandler *, EventRegistrationToken *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_GotFocus(EventRegistrationToken) override { return S_OK; }
    ComPtr<ICoreWebView2FocusChangedEventHandler> lost_focus_cb;
    HRESULT STDMETHODCALLTYPE add_LostFocus(ICoreWebView2FocusChangedEventHandler *cb, EventRegistrationToken *) override {
      lost_focus_cb = cb;
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE remove_LostFocus(EventRegistrationToken) override { return S_OK; }
    ComPtr<ICoreWebView2AcceleratorKeyPressedEventHandler> accel_cb;
    HRESULT STDMETHODCALLTYPE add_AcceleratorKeyPressed(ICoreWebView2AcceleratorKeyPressedEventHandler *cb, EventRegistrationToken *) override {
      accel_cb = cb;
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE remove_AcceleratorKeyPressed(EventRegistrationToken) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE get_ParentWindow(HWND *p) override {
      if (!p) return E_POINTER;
      *p = last_parent;
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE put_ParentWindow(HWND p) override {
      parent_calls++;
      if (fail_parent) {
        if (log) log->events.push_back("parent:fail");
        return E_FAIL;
      }
      last_parent = p;
      if (log) log->events.push_back(p == hw1 ? "parent:hw1" : (p == hw0 ? "parent:hw0" : "parent:other"));
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE NotifyParentWindowPositionChanged(void) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE Close(void) override {
      closed = true;
      if (log) log->events.push_back("close");
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE get_CoreWebView2(ICoreWebView2 **out) override {
      if (!out || !web) return E_POINTER;
      *out = static_cast<ICoreWebView2 *>(web);
      web->AddRef();
      return S_OK;
    }
  };
  struct FakeCompCtrl : public ICoreWebView2CompositionController {
    FakeUnk u;
    FakeCtrl *ctl = NULL;
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **p) override {
      if (!p) return E_POINTER;
      *p = NULL;
      if (riid == __uuidof(IUnknown) || riid == __uuidof(ICoreWebView2CompositionController)) {
        *p = static_cast<ICoreWebView2CompositionController *>(this);
        AddRef();
        return S_OK;
      }
      if (riid == __uuidof(ICoreWebView2Controller) && ctl) {
        *p = static_cast<ICoreWebView2Controller *>(ctl);
        ctl->AddRef();
        return S_OK;
      }
      return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef(void) override { return ++u.rc; }
    ULONG STDMETHODCALLTYPE Release(void) override { return u.rc ? --u.rc : 0; }
    HRESULT STDMETHODCALLTYPE get_RootVisualTarget(IUnknown **) override { return E_NOTIMPL; }
    IUnknown *last_target = NULL;
    bool fail_target = false;
    HRESULT STDMETHODCALLTYPE put_RootVisualTarget(IUnknown *t) override {
      if (fail_target) return E_FAIL;
      last_target = t;
      return S_OK;
    }
    int mouse_up_count = 0;
    HRESULT STDMETHODCALLTYPE SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND kind, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS, UINT32, POINT) override {
      if (kind == COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP) mouse_up_count++;
      return S_OK;
    }
    HRESULT STDMETHODCALLTYPE SendPointerInput(COREWEBVIEW2_POINTER_EVENT_KIND, ICoreWebView2PointerInfo *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_Cursor(HCURSOR *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE get_SystemCursorId(UINT32 *) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE add_CursorChanged(ICoreWebView2CursorChangedEventHandler *, EventRegistrationToken *) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE remove_CursorChanged(EventRegistrationToken) override { return S_OK; }
  };

  printf("win_views_cookie_test: running COM-double mute-order and hidden-parent handoff...\n");
  FakeDComp dcomp;
  FakeVisual root;
  FakeVisual root_side;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  g_side_under = static_cast<IDCompositionVisual *>(&root_side);
  HWND hw0 = win_cookie_create_hidden_hwnd();
  HWND hw1 = win_cookie_create_hidden_hwnd();
  CHECK(hw0 != NULL && hw1 != NULL);
  ShowWindow(hw1, SW_SHOWNA);
  CHECK(!IsWindowVisible(hw0) && IsWindowVisible(hw1));
  HWND old0 = g_stub_hwnds[0], old1 = g_stub_hwnds[1];
  int old_wid = g_stub_wid;
  int saved_env_state = env_state;
  g_stub_hwnds[0] = hw0;
  g_stub_hwnds[1] = hw1;
  g_stub_wid = 0;

  // A. Pre-creation set_muted(true) -> put_IsMuted(TRUE) strictly before Navigate; hide/show preserves user mute;
  //    close() calls put_IsMuted(TRUE) strictly before Close().
  {
    MuteEventLog log;
    FakeWeb8 web; web.log = &log;
    FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = hw0; ctl.hw1 = hw1;
    FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;

    env_state = 1;
    int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/order")).ptr());
    env_state = saved_env_state;
    CHECK(vid > 0);
    mb_host_view_control(vid, 41, 1);  // buffered pre-creation
    View *v = find(vid);
    CHECK(v != NULL && v->user_muted);
    if (v) {
      v->wid = 1;
      v->placed = true;
      v->shown = true;
      made(v, &comp);
      CHECK(log.has_before("mute:1", "nav"));
      // Accelerator key-down/key-up pairing (taken, left-over system key, untaken, cross-focus single release).
      {
        struct FakeAccelArgs : public ICoreWebView2AcceleratorKeyPressedEventArgs {
          LONG refs = 1;
          COREWEBVIEW2_KEY_EVENT_KIND kind = COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN;
          UINT vk = 0;
          BOOL was_down = FALSE;
          BOOL handled = FALSE;
          HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void **out) override {
            if (!out) return E_POINTER;
            if (riid == IID_IUnknown || riid == IID_ICoreWebView2AcceleratorKeyPressedEventArgs) {
              *out = static_cast<ICoreWebView2AcceleratorKeyPressedEventArgs *>(this);
              AddRef();
              return S_OK;
            }
            *out = nullptr;
            return E_NOINTERFACE;
          }
          ULONG STDMETHODCALLTYPE AddRef() override { return (ULONG)InterlockedIncrement(&refs); }
          ULONG STDMETHODCALLTYPE Release() override { return (ULONG)InterlockedDecrement(&refs); }
          HRESULT STDMETHODCALLTYPE get_KeyEventKind(COREWEBVIEW2_KEY_EVENT_KIND *p) override { *p = kind; return S_OK; }
          HRESULT STDMETHODCALLTYPE get_VirtualKey(UINT *p) override { *p = vk; return S_OK; }
          HRESULT STDMETHODCALLTYPE get_KeyEventLParam(INT *p) override { *p = 0; return S_OK; }
          HRESULT STDMETHODCALLTYPE get_PhysicalKeyStatus(COREWEBVIEW2_PHYSICAL_KEY_STATUS *p) override { ZeroMemory(p, sizeof(*p)); p->WasKeyDown = was_down; return S_OK; }
          HRESULT STDMETHODCALLTYPE get_Handled(BOOL *p) override { *p = handled; return S_OK; }
          HRESULT STDMETHODCALLTYPE put_Handled(BOOL h) override { handled = h; return S_OK; }
        };
        CHECK(ctl.accel_cb != nullptr);
        if (ctl.accel_cb) {
          int saved_take = g_keys_take;
          std::string saved_asked = g_keys_asked;
          std::string saved_up = g_keys_up;
          auto saved_held = g_keys_held;
          g_keys_asked.clear();
          g_keys_up.clear();
          g_keys_held.clear();

          auto fire = [&](COREWEBVIEW2_KEY_EVENT_KIND kind, UINT vk, BOOL was_down = FALSE) -> BOOL {
            FakeAccelArgs args;
            args.kind = kind;
            args.vk = vk;
            args.was_down = was_down;
            ctl.accel_cb->Invoke(&ctl, &args);
            return args.handled;
          };

          // Taken KEY_DOWN -> paired KEY_UP sets Handled=TRUE, emits once, does not mark has_input.
          g_keys_take = 1;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN, VK_ESCAPE) == TRUE);
          v->has_input = false;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP, VK_ESCAPE) == TRUE);
          CHECK(!v->has_input);
          CHECK(g_keys_up == "1:17/0 ");
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP, VK_ESCAPE) == FALSE);
          CHECK(g_keys_up == "1:17/0 ");

          // Left-over SYSTEM_KEY_DOWN -> paired SYSTEM_KEY_UP emits once.
          g_keys_up.clear();
          g_keys_take = 2;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN, VK_F6) == TRUE);
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_UP, VK_F6) == TRUE);
          CHECK(g_keys_up == "1:47/0 ");

          // Untaken KEY_DOWN -> KEY_UP stays Handled=FALSE and emits nothing.
          g_keys_up.clear();
          g_keys_take = 0;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN, VK_ESCAPE) == FALSE);
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP, VK_ESCAPE) == FALSE);
          CHECK(g_keys_up.empty());

          // Cross-focus drain: canvas win_dispatch_vk_up takes entry first -> accelerator KEY_UP returns FALSE.
          g_keys_up.clear();
          g_keys_take = 1;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN, VK_ESCAPE) == TRUE);
          CHECK(mb_host_window_key_up(1, VK_ESCAPE, 0) == 1);
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP, VK_ESCAPE) == FALSE);
          CHECK(g_keys_up == "1:17/0 ");

          // Modifier released before the key: Ctrl/Alt KEY_UP drains held keys with Handled=FALSE.
          g_keys_up.clear();
          g_keys_take = 1;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN, VK_ESCAPE) == TRUE);
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP, VK_CONTROL) == FALSE);
          CHECK(g_keys_up == "1:17/0 ");
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP, VK_ESCAPE) == FALSE);
          CHECK(g_keys_up == "1:17/0 ");

          g_keys_up.clear();
          g_keys_take = 2;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN, VK_F6) == TRUE);
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_UP, VK_MENU) == FALSE);
          CHECK(g_keys_up == "1:47/0 ");
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_UP, VK_F6) == FALSE);
          CHECK(g_keys_up == "1:47/0 ");

          // LostFocus to another window/app drains held keys immediately; returning to own canvas does not.
          CHECK(ctl.lost_focus_cb != nullptr);
          if (ctl.lost_focus_cb) {
            g_keys_up.clear();
            g_keys_take = 1;
            CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN, VK_ESCAPE) == TRUE);
            SetFocus(NULL);
            ctl.lost_focus_cb->Invoke(&ctl, nullptr);
            CHECK(g_keys_up == "1:17/0 ");
            CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP, VK_ESCAPE) == FALSE);

            g_keys_up.clear();
            CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN, VK_ESCAPE) == TRUE);
            SetFocus(hw1);
            if (GetFocus() == hw1) {
              ctl.lost_focus_cb->Invoke(&ctl, nullptr);
              CHECK(g_keys_up.empty());
              CHECK(mb_host_window_key_up(1, VK_ESCAPE, 0) == 1);
              CHECK(g_keys_up == "1:17/0 ");
            } else {
              // Non-interactive window station may refuse SetFocus; clean up without false failure.
              ctl.lost_focus_cb->Invoke(&ctl, nullptr);
              CHECK(g_keys_up == "1:17/0 ");
            }
          }

          // Stale held record is cleared when a fresh physical key-down (WasKeyDown=FALSE) is not taken.
          g_keys_up.clear();
          g_keys_take = 1;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN, VK_ESCAPE) == TRUE);
          g_keys_take = 0;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN, VK_ESCAPE, FALSE) == FALSE);
          CHECK(g_keys_up == "1:17/0 ");
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP, VK_ESCAPE) == FALSE);
          CHECK(g_keys_up == "1:17/0 ");

          // Auto-repeat key-down (WasKeyDown=TRUE) that is not taken must not release the active hold early.
          g_keys_up.clear();
          g_keys_take = 1;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN, VK_ESCAPE) == TRUE);
          g_keys_take = 0;
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN, VK_ESCAPE, TRUE) == FALSE);
          CHECK(g_keys_up.empty());
          CHECK(fire(COREWEBVIEW2_KEY_EVENT_KIND_KEY_UP, VK_ESCAPE) == TRUE);
          CHECK(g_keys_up == "1:17/0 ");

          // Kind 2 (non-browser) page view also registers LostFocus and drains held keys when leaving its window.
          {
            MuteEventLog log2;
            FakeWeb8 web2; web2.log = &log2;
            FakeCtrl ctl2; ctl2.log = &log2; ctl2.web = &web2; ctl2.hw0 = hw0; ctl2.hw1 = hw1;
            FakeCompCtrl comp2; comp2.ctl = &ctl2; ctl2.comp = &comp2;
            env_state = 1;
            int32_t vid2 = mb_host_view_open(2, U16Arg(std::string("https://example.invalid/page")).ptr());
            env_state = saved_env_state;
            CHECK(vid2 > 0);
            View *v2 = find(vid2);
            CHECK(v2 != NULL);
            if (v2) {
              v2->wid = 1;
              v2->placed = true;
              v2->shown = true;
              made(v2, &comp2);
              CHECK(ctl2.lost_focus_cb != nullptr && v2->lost_focus_watched);
              if (ctl2.lost_focus_cb) {
                g_keys_up.clear();
                g_keys_take = 1;
                FakeAccelArgs a2;
                a2.kind = COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN;
                a2.vk = VK_ESCAPE;
                ctl2.accel_cb->Invoke(&ctl2, &a2);
                CHECK(a2.handled == TRUE);
                SetFocus(NULL);
                ctl2.lost_focus_cb->Invoke(&ctl2, nullptr);
                CHECK(g_keys_up == "1:17/0 ");

                g_keys_up.clear();
                FakeAccelArgs a2b;
                a2b.kind = COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN;
                a2b.vk = VK_ESCAPE;
                ctl2.accel_cb->Invoke(&ctl2, &a2b);
                CHECK(a2b.handled == TRUE);
                SetFocus(hw1);
                if (GetFocus() == hw1) {
                  ctl2.lost_focus_cb->Invoke(&ctl2, nullptr);
                  CHECK(g_keys_up.empty());
                  CHECK(mb_host_window_key_up(1, VK_ESCAPE, 0) == 1);
                  CHECK(g_keys_up == "1:17/0 ");
                } else {
                  ctl2.lost_focus_cb->Invoke(&ctl2, nullptr);
                  CHECK(g_keys_up == "1:17/0 ");
                }
              }
              mb_host_view_close(vid2);
            }
          }

          // Re-entrant view close inside LostFocus -> mb_host_window_key_up must report focus:false first and avoid UAF.
          {
            MuteEventLog log3;
            FakeWeb8 web3; web3.log = &log3;
            FakeCtrl ctl3; ctl3.log = &log3; ctl3.web = &web3; ctl3.hw0 = hw0; ctl3.hw1 = hw1;
            FakeCompCtrl comp3; comp3.ctl = &ctl3; ctl3.comp = &comp3;
            env_state = 1;
            int32_t vid3 = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/reentrant")).ptr());
            env_state = saved_env_state;
            CHECK(vid3 > 0);
            View *v3 = find(vid3);
            CHECK(v3 != NULL);
            if (v3) {
              v3->wid = 1;
              v3->placed = true;
              v3->shown = true;
              made(v3, &comp3);
              v3->browser_focused = true;
              v3->said.clear();
              g_keys_up.clear();
              g_keys_take = 1;
              FakeAccelArgs a3;
              a3.kind = COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN;
              a3.vk = VK_ESCAPE;
              ctl3.accel_cb->Invoke(&ctl3, &a3);
              CHECK(a3.handled == TRUE);

              struct CloseCtx {
                int32_t vid;
                bool fired;
                bool saw_focus_false;
              } ctx = {vid3, false, false};
              auto prev_hook = g_key_up_hook;
              auto prev_ctx = g_key_up_hook_ctx;
              g_key_up_hook_ctx = &ctx;
              g_key_up_hook = [](int32_t, uint16_t, void *raw) {
                CloseCtx *c = static_cast<CloseCtx *>(raw);
                c->fired = true;
                View *cur = find(c->vid);
                if (cur) {
                  for (const auto &line : cur->said) {
                    if (line == L"{\"focus\":false}") c->saw_focus_false = true;
                  }
                }
                mb_host_view_close(c->vid);
              };
              SetFocus(NULL);
              ctl3.lost_focus_cb->Invoke(&ctl3, nullptr);
              g_key_up_hook = prev_hook;
              g_key_up_hook_ctx = prev_ctx;

              CHECK(ctx.fired);
              CHECK(ctx.saw_focus_false);
              CHECK(g_keys_up == "1:17/0 ");
              CHECK(find(vid3) == NULL);
            }
          }

          g_keys_take = saved_take;
          g_keys_asked = saved_asked;
          g_keys_up = saved_up;
          g_keys_held = saved_held;
        }
      }
      // The app's mute leaves the page's own audio running; hiding stops it.
      auto logged = [&log](const char *e) { return std::find(log.events.begin(), log.events.end(), e) != log.events.end(); };
      v->there = true;
      if (v->audio_tok.empty()) v->audio_tok = L"tok";
      mb_host_view_control(vid, 41, 0);
      mb_host_view_control(vid, 41, 1);
      CHECK(web.muted && !logged("hold"));
      v->shown = false;
      apply_visibility(v);
      CHECK(logged("hold"));
      v->shown = true;
      apply_visibility(v);
      // Hide then show: user_muted keeps it muted (no mute:0 emitted).
      log.events.clear();
      v->shown = false;
      apply_visibility(v);
      CHECK(web.muted);
      v->shown = true;
      apply_visibility(v);
      CHECK(web.muted && std::find(log.events.begin(), log.events.end(), "mute:0") == log.events.end());
      // Clear user mute -> unmuted; hide -> hide-muted; show -> unmuted again; close -> mute:1 strictly before close.
      log.events.clear();
      mb_host_view_control(vid, 41, 0);
      CHECK(!web.muted && std::find(log.events.begin(), log.events.end(), "mute:0") != log.events.end());
      v->shown = false;
      apply_visibility(v);
      CHECK(web.muted);
      v->shown = true;
      apply_visibility(v);
      CHECK(!web.muted);
      log.events.clear();
      mb_host_view_close(vid);
      CHECK(ctl.closed && log.has_before("mute:1", "close"));
    }
  }

  // B. Hidden-parent handoff: secondary owner (wid=1), snapshot-only leaves parent untouched,
  //    failed put_ParentWindow retains hidden_parent_hwnd and defers show/focus, retry succeeds.
  {
    MuteEventLog log;
    FakeWeb8 web; web.log = &log;
    FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = hw0; ctl.hw1 = hw1;
    FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;

    env_state = 1;
    int32_t vid = mb_host_view_open(
        5, U16Arg(std::string("https://example.invalid/handoff\n{\"background_playback\":true}")).ptr());
    env_state = saved_env_state;
    CHECK(vid > 0);
    View *v = find(vid);
    CHECK(v != NULL);
    if (v) {
      v->wid = 0;  // hw0 is hidden -> creates temporary hidden_parent_hwnd
      HWND init_p = browser_create_parent_hwnd(v);
      CHECK(init_p != NULL && v->hidden_parent_hwnd == init_p && IsWindow(init_p));
      // Moving to secondary window 1 before made() must NOT discard hidden_parent_hwnd prematurely.
      v->wid = 1;
      v->placed = true;
      v->shown = false;
      made(v, &comp);
      CHECK(v->hidden_parent_hwnd == init_p && ctl.parent_calls == 0);
      // Snapshot-only visibility (still_state=1, shown=false) must NOT transfer or destroy hidden_parent_hwnd.
      v->still_state = 1;
      v->pending_focus = true;
      apply_visibility(v);
      CHECK(v->hidden_parent_hwnd == init_p && IsWindow(init_p) && ctl.parent_calls == 0 && v->pending_focus);
      // Failed put_ParentWindow keeps hidden_parent_hwnd, defers show and focus.
      v->still_state = 0;
      v->shown = true;
      ctl.fail_parent = true;
      log.events.clear();
      apply_visibility(v);
      CHECK(v->hidden_parent_hwnd == init_p && IsWindow(init_p) && !v->is_visible && v->pending_focus);
      CHECK(std::find(log.events.begin(), log.events.end(), "vis:1") == log.events.end());
      CHECK(std::find(log.events.begin(), log.events.end(), "focus") == log.events.end());
      // Retry succeeds -> moves to secondary owner hw1 (NOT hw0), destroys temp parent, shows, and focuses.
      ctl.fail_parent = false;
      log.events.clear();
      apply_visibility(v);
      CHECK(v->hidden_parent_hwnd == NULL && !IsWindow(init_p) && ctl.last_parent == hw1);
      CHECK(v->is_visible && !v->pending_focus);
      CHECK(log.has_before("parent:hw1", "vis:1") && log.has_before("vis:1", "focus"));
      mb_host_view_close(vid);
      CHECK(ctl.closed && log.has_before("mute:1", "close"));
    }
  }

  // C. Close during failed transfer destroys hidden_parent_hwnd cleanly and mutes before Close().
  {
    MuteEventLog log;
    FakeWeb8 web; web.log = &log;
    FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = hw0; ctl.hw1 = hw1; ctl.fail_parent = true;
    FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;

    env_state = 1;
    int32_t vid = mb_host_view_open(
        5, U16Arg(std::string("https://example.invalid/closefail\n{\"background_playback\":true}")).ptr());
    env_state = saved_env_state;
    CHECK(vid > 0);
    View *v = find(vid);
    if (v) {
      v->wid = 0;
      HWND hp = browser_create_parent_hwnd(v);
      CHECK(hp != NULL && IsWindow(hp));
      v->wid = 1;
      v->placed = true;
      v->shown = true;
      made(v, &comp);
      CHECK(v->hidden_parent_hwnd == hp && IsWindow(hp));
      log.events.clear();
      mb_host_view_close(vid);
      CHECK(!IsWindow(hp) && ctl.closed && log.has_before("mute:1", "close"));
    }
  }

  // D. Made while its window is hidden, then shown as Windows has it: told shown before the window is visible, told again
  //    after, nothing else placed or told: moved into the window, shown, and given the focus asked for meanwhile.
  // E. The move refused for a while: tried again by itself. Refused for good: given up after its tries, and tried again
  //    as the window is next told.
  for (int refused = 0; refused < 2; refused++) {
    MuteEventLog log;
    FakeWeb8 web; web.log = &log;
    FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = hw0; ctl.hw1 = hw1;
    FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
    auto pump = [](DWORD ms) {
      for (ULONGLONG t = GetTickCount64(); GetTickCount64() - t < ms; Sleep(5)) drain_calls_and_messages();
    };
    ShowWindow(hw0, SW_HIDE);
    mb_views_window_visible(0, 0);
    env_state = 1;
    int32_t vid = mb_host_view_open(
        5, U16Arg(std::string("https://example.invalid/shown\n{\"background_playback\":true}")).ptr());
    env_state = saved_env_state;
    View *v = find(vid);
    CHECK(v != NULL);
    if (!v) break;
    v->placed = v->shown = true;
    HWND hp = browser_create_parent_hwnd(v);
    CHECK(hp != NULL && hp != hw0 && v->hidden_parent_hwnd == hp);
    made(v, &comp);
    CHECK(v->hidden_parent_hwnd == hp && ctl.parent_calls == 0 && !v->is_visible);
    mb_views_window_visible(0, 1);
    CHECK(!IsWindowVisible(hw0) && v->hidden_parent_hwnd == hp && ctl.parent_calls == 0 && !v->is_visible);
    mb_host_view_control(vid, 40, 0);
    CHECK(v->pending_focus);
    ShowWindow(hw0, SW_SHOWNA);
    CHECK(IsWindowVisible(hw0));
    ctl.fail_parent = refused == 1;
    log.events.clear();
    mb_views_window_visible(0, 1);
    if (refused) {
      CHECK(ctl.parent_calls == 1 && v->hidden_parent_hwnd == hp && !v->is_visible && v->pending_focus);
      ULONGLONG t = GetTickCount64();
      while (handoff_timer && GetTickCount64() - t < 10000) pump(20);
      int calls = ctl.parent_calls;
      CHECK(!handoff_timer && calls > 1 && calls <= HANDOFF_TRIES && v->hidden_parent_hwnd == hp);
      pump(HANDOFF_RETRY_MS * 3);
      CHECK(ctl.parent_calls == calls);
      mb_views_window_visible(0, 1);
      CHECK(ctl.parent_calls == calls + 1 && handoff_timer);
      ctl.fail_parent = false;
      t = GetTickCount64();
      while (v->hidden_parent_hwnd && GetTickCount64() - t < 10000) pump(20);
    }
    CHECK(v->hidden_parent_hwnd == NULL && !IsWindow(hp) && ctl.last_parent == hw0);
    CHECK(v->is_visible && ctl.visible && !v->pending_focus);
    CHECK(!handoff_timer && !v->handoff_due);
    CHECK(log.has_before("parent:hw0", "vis:1") && log.has_before("vis:1", "focus"));
    mb_host_view_close(vid);
    CHECK(!handoff_timer);
  }

  // E2. Closing or hiding views with handoff_due stops handoff_timer synchronously (no pump needed).
  {
    MuteEventLog log;
    FakeWeb8 web; web.log = &log;
    FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = hw0; ctl.hw1 = hw1; ctl.fail_parent = true;
    FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
    ShowWindow(hw0, SW_HIDE);
    mb_views_window_visible(0, 0);
    env_state = 1;
    int32_t vid = mb_host_view_open(
        5, U16Arg(std::string("https://example.invalid/handoff-close\n{\"background_playback\":true}")).ptr());
    env_state = saved_env_state;
    View *v = find(vid);
    CHECK(v != NULL);
    if (v) {
      v->placed = v->shown = true;
      HWND hp = browser_create_parent_hwnd(v);
      CHECK(hp != NULL && v->hidden_parent_hwnd == hp);
      made(v, &comp);
      ShowWindow(hw0, SW_SHOWNA);
      mb_views_window_visible(0, 1);
      CHECK(handoff_timer != 0 && v->handoff_due);
      mb_host_view_close(vid);
      CHECK(!handoff_timer);
    }
  }
  {
    MuteEventLog log1, log2;
    FakeWeb8 web1, web2; web1.log = &log1; web2.log = &log2;
    FakeCtrl ctl1, ctl2;
    ctl1.log = &log1; ctl1.web = &web1; ctl1.hw0 = hw0; ctl1.hw1 = hw1; ctl1.fail_parent = true;
    ctl2.log = &log2; ctl2.web = &web2; ctl2.hw0 = hw0; ctl2.hw1 = hw1; ctl2.fail_parent = true;
    FakeCompCtrl comp1, comp2;
    comp1.ctl = &ctl1; ctl1.comp = &comp1;
    comp2.ctl = &ctl2; ctl2.comp = &comp2;
    ShowWindow(hw0, SW_HIDE);
    mb_views_window_visible(0, 0);
    env_state = 1;
    int32_t vid1 = mb_host_view_open(
        5, U16Arg(std::string("https://example.invalid/handoff-two-1\n{\"background_playback\":true}")).ptr());
    int32_t vid2 = mb_host_view_open(
        5, U16Arg(std::string("https://example.invalid/handoff-two-2\n{\"background_playback\":true}")).ptr());
    env_state = saved_env_state;
    View *v1 = find(vid1);
    View *v2 = find(vid2);
    CHECK(v1 != NULL && v2 != NULL);
    if (v1 && v2) {
      v1->placed = v1->shown = true;
      v2->placed = v2->shown = true;
      HWND hp1 = browser_create_parent_hwnd(v1);
      HWND hp2 = browser_create_parent_hwnd(v2);
      CHECK(hp1 != NULL && hp2 != NULL && v1->hidden_parent_hwnd == hp1 && v2->hidden_parent_hwnd == hp2);
      made(v1, &comp1);
      made(v2, &comp2);
      ShowWindow(hw0, SW_SHOWNA);
      mb_views_window_visible(0, 1);
      CHECK(handoff_timer != 0 && v1->handoff_due && v2->handoff_due);
      mb_host_view_close(vid1);
      CHECK(handoff_timer != 0 && v2->handoff_due);
      mb_host_view_place(vid2, 10, 10, 200, 150, 10, 10, 210, 160, 0, 0, 0, 0, 0);
      CHECK(!handoff_timer && !v2->handoff_due);
      mb_host_view_close(vid2);
    }
  }

  // G. The focus asked for before its web view is made, the move then refused: kept, not spent on a web view out of
  //    sight, and given once the move is done.
  {
    MuteEventLog log;
    FakeWeb8 web; web.log = &log;
    FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = hw0; ctl.hw1 = hw1; ctl.fail_parent = true;
    FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
    ShowWindow(hw0, SW_HIDE);
    mb_views_window_visible(0, 0);
    env_state = 1;
    int32_t vid = mb_host_view_open(
        5, U16Arg(std::string("https://example.invalid/early\n{\"background_playback\":true}")).ptr());
    env_state = saved_env_state;
    View *v = find(vid);
    CHECK(v != NULL);
    if (v) {
      v->placed = v->shown = true;
      HWND hp = browser_create_parent_hwnd(v);
      ShowWindow(hw0, SW_SHOWNA);
      mb_views_window_visible(0, 1);
      mb_host_view_control(vid, 40, 0);
      CHECK(v->pending_focus && !v->ctl);
      made(v, &comp);
      auto focused = [&log]() { return std::find(log.events.begin(), log.events.end(), "focus") != log.events.end(); };
      CHECK(ctl.parent_calls > 0 && v->hidden_parent_hwnd == hp && v->pending_focus && !focused());
      ctl.fail_parent = false;
      for (ULONGLONG t = GetTickCount64(); v->hidden_parent_hwnd && GetTickCount64() - t < 10000; Sleep(5))
        drain_calls_and_messages();
      CHECK(!v->hidden_parent_hwnd && ctl.last_parent == hw0 && v->is_visible && !v->pending_focus);
      CHECK(log.has_before("parent:hw0", "vis:1") && log.has_before("vis:1", "focus"));
      mb_host_view_close(vid);
    }
  }

  // H. Loaded, then hidden: its page suspended, once; with background_playback, never.
  // I. Made and not placed yet: a focus asked for waits for its first place.
  for (int bg = 0; bg < 2; bg++) {
    MuteEventLog log;
    FakeWeb8 web; web.log = &log;
    FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = hw0; ctl.hw1 = hw1;
    FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
    env_state = 1;
    int32_t vid = mb_host_view_open(
        5, U16Arg(std::string("https://example.invalid/hide") + (bg ? "\n{\"background_playback\":true}" : "")).ptr());
    env_state = saved_env_state;
    View *v = find(vid);
    CHECK(v != NULL);
    if (!v) break;
    made(v, &comp);
    CHECK(v->ctl && !v->placed && !v->hidden_parent_hwnd);
    mb_host_view_control(vid, 40, 0);
    CHECK(v->pending_focus && std::find(log.events.begin(), log.events.end(), "focus") == log.events.end());
    mb_host_view_place(vid, 10, 10, 200, 150, 10, 10, 210, 160, 0, 0, 0, 0, 1);
    CHECK(!v->pending_focus && std::count(log.events.begin(), log.events.end(), "focus") == 1);
    v->loaded = v->told = true;
    v->loading = false;
    v->scripts.clear();
    mb_host_view_place(vid, 10, 10, 200, 150, 10, 10, 210, 160, 0, 0, 0, 0, 0);
    CHECK(!v->is_visible && std::count(log.events.begin(), log.events.end(), "suspend") == (bg ? 0 : 1));
    mb_host_view_close(vid);
  }

  // F. Made for window 1 while it is visible: under the first window, and moved to the window it is in as it is made.
  {
    View f;
    f.kind = 5;
    f.opts.background_playback = 1;
    f.wid = 1;
    CHECK(browser_create_parent_hwnd(&f) == hw0 && !f.hidden_parent_hwnd);
  }

  // F2. Embed-mode parent selection & lifecycle: slot 0 is a message-only window (`HWND_MESSAGE`, like win_app.c's
  //     `embed_msg_hwnd`), which WebView2 rejects with E_FAIL (0x80004005).
  //     - Creation always uses a view-owned desktop-rooted hidden WS_POPUP (survives closing an ephemeral child),
  //       and hands off cleanly to `embed_child` on `apply_visibility`.
  //     - Detaching (`mb_views_forget`) while creation is in flight (`wid == -1`) survives `made()` and binds visuals
  //       + hands off cleanly when re-placed on another window.
  //     - Reparent failure (`fail_parent = true`) in `moved_here` and `mb_views_forget` never leaves stale state,
  //       suppresses show / `mb_views_focus_back`, and completes cleanly on retry.
  {
    auto pump = [](DWORD ms) {
      for (ULONGLONG t = GetTickCount64(); GetTickCount64() - t < ms; Sleep(5)) drain_calls_and_messages();
    };
    HWND msg_hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
    HWND host_top = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC", L"", WS_POPUP, 0, 0, 64, 64, NULL,
                                    NULL, GetModuleHandleW(NULL), NULL);
    HWND embed_child =
        CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE, 0, 0, 64, 64, host_top, NULL, GetModuleHandleW(NULL), NULL);
    HWND msg_child =
        CreateWindowExW(0, L"STATIC", L"", WS_CHILD, 0, 0, 64, 64, msg_hwnd, NULL, GetModuleHandleW(NULL), NULL);
    CHECK(msg_hwnd && host_top && embed_child && msg_child);
    CHECK(!web_parent_hwnd_ok(msg_hwnd));
    CHECK(!web_parent_hwnd_ok(msg_child));
    CHECK(web_parent_hwnd_ok(host_top));
    CHECK(web_parent_hwnd_ok(embed_child));

    g_stub_hwnds[0] = msg_hwnd;
    g_stub_hwnds[1] = embed_child;
    ShowWindow(host_top, SW_SHOWNA);
    CHECK(IsWindowVisible(embed_child));

    // 1. Embed mode: both browser and non-browser views create on a desktop-rooted hidden_parent_hwnd (never msg_hwnd),
    //    and hand off cleanly to embed_child on apply_visibility.
    {
      g_stub_wid = 1;
      MuteEventLog log;
      FakeWeb8 web; web.log = &log;
      FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = embed_child;
      FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
      env_state = 1;
      int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-handoff")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        HWND hp = browser_create_parent_hwnd(v);
        CHECK(hp != NULL && hp != msg_hwnd && hp != embed_child && hp == v->hidden_parent_hwnd && web_parent_hwnd_ok(hp));
        v->placed = v->shown = true;
        made(v, &comp);
        CHECK(v->hidden_parent_hwnd == NULL && !IsWindow(hp) && ctl.last_parent == embed_child && v->is_visible);
        mb_host_view_close(vid);
      }

      // Non-background-playback page in a HIDDEN embedded host (Gate 23 path): hands off immediately in made()
      // so offscreen layout sizes to embed_child rather than staying on the 1x1 hidden popup.
      ShowWindow(host_top, SW_HIDE);
      mb_views_window_visible(1, 0);
      {
        MuteEventLog plog;
        FakeWeb8 pweb; pweb.log = &plog;
        FakeCtrl pctl; pctl.log = &plog; pctl.web = &pweb; pctl.hw0 = msg_hwnd; pctl.hw1 = embed_child;
        FakeCompCtrl pcomp; pcomp.ctl = &pctl; pctl.comp = &pcomp;
        env_state = 1;
        int32_t pvid = mb_host_view_open(2, U16Arg(std::string("<html></html>")).ptr());
        env_state = saved_env_state;
        View *pv = find(pvid);
        CHECK(pv != NULL);
        if (pv) {
          HWND php = browser_create_parent_hwnd(pv);
          CHECK(php != NULL && php != msg_hwnd && php == pv->hidden_parent_hwnd && web_parent_hwnd_ok(php));
          made(pv, &pcomp);
          CHECK(pv->hidden_parent_hwnd == NULL && !pv->parent_sync_due && !IsWindow(php) &&
                pctl.last_parent == embed_child);
          mb_host_view_close(pvid);
        }
      }
      ShowWindow(host_top, SW_SHOWNA);
      mb_views_window_visible(1, 1);
    }

    // 2. Detach + release visuals while async creation is in flight (wid == -1, no visuals when made() runs)
    //    -> first place with DComp target missing keeps visual_bind_due -> second place with identical geometry
    //    after DComp target returns binds visuals, hands off to embed_child, and shows.
    {
      g_stub_wid = 1;
      MuteEventLog log;
      FakeWeb8 web; web.log = &log;
      FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = embed_child;
      FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
      env_state = 1;
      int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-detach-inflight")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        HWND hp = browser_create_parent_hwnd(v);
        CHECK(hp != NULL && v->hidden_parent_hwnd == hp);
        mb_views_forget(1);
        release_view_visuals(v);
        CHECK(v->wid == -1 && !v->box && !v->content);
        made(v, &comp);
        CHECK(!v->failed && v->ctl != NULL && v->visual_bind_due && v->hidden_parent_hwnd == hp && !v->is_visible);
        // Simulate target DComp layer temporarily absent on first place.
        IDCompositionVisual *saved_side = g_side_under;
        g_side_under = NULL;
        g_stub_wid = 1;
        mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
        CHECK(v->wid == 1 && v->visual_bind_due && !v->box && !v->content);
        // Restore DComp layer and re-place with IDENTICAL geometry: must bind visuals and show.
        g_side_under = saved_side;
        mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
        CHECK(v->wid == 1 && !v->visual_bind_due && v->hidden_parent_hwnd == NULL && !IsWindow(hp) &&
              ctl.last_parent == embed_child && v->is_visible && v->box != NULL && v->content != NULL &&
              kid_of(&root_side, v->box));
        mb_host_view_close(vid);
      }
    }

    // 2b. Normal mb_views_forget (keeps v->box/v->content, only removes visual) while async creation is in flight
    //     -> made() at wid=-1 -> re-place on wid=1 must re-AddVisual v->box to target layer (never leave blank)
    //     even if target layer was temporarily absent or AddVisual failed on first place; device_lost while wid=-1
    //     rebinds controller to the newly created content visual on next place.
    {
      g_stub_wid = 1;
      MuteEventLog log;
      FakeWeb8 web; web.log = &log;
      FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = embed_child;
      FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
      env_state = 1;
      int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-detach-keep-vis")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        HWND hp = browser_create_parent_hwnd(v);
        IDCompositionVisual *orig_box = v->box.Get();
        CHECK(hp != NULL && orig_box != NULL && v->content != NULL);
        mb_views_forget(1);
        CHECK(v->wid == -1 && v->box.Get() == orig_box && !kid_of(&root_side, v->box));
        made(v, &comp);
        CHECK(!v->failed && v->ctl != NULL && v->visual_bind_due);
        IDCompositionVisual *saved_side = g_side_under;
        g_side_under = NULL;
        g_stub_wid = 1;
        mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
        CHECK(v->wid == 1 && v->visual_bind_due && !kid_of(&root_side, v->box) && !v->is_visible);
        g_side_under = saved_side;
        root_side.reject_add = true;
        int64_t seq_before = v->input_seq;
        log.events.clear();
        v->focus_back = true;
        mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
        mb_views_focus_back(1);
        mb_host_view_control(vid, 40, 0);
        CHECK(v->wid == 1 && v->visual_bind_due && !v->visual_stacked && !kid_of(&root_side, v->box) &&
              !v->is_visible && mb_views_pass_through(10, 10) == 0 &&
              mb_views_input(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(10, 10)) == 0 &&
              captured == 0 && v->input_seq == seq_before && v->pending_focus &&
              std::find(log.events.begin(), log.events.end(), "focus") == log.events.end());
        root_side.reject_add = false;
        mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
        CHECK(v->wid == 1 && !v->visual_bind_due && v->visual_stacked && v->box.Get() == orig_box &&
              std::count(root_side.kids.begin(), root_side.kids.end(), orig_box) == 1 &&
              comp.last_target == v->content.Get() && v->is_visible && mb_views_pass_through(10, 10) == 1 &&
              std::find(log.events.begin(), log.events.end(), "focus") != log.events.end());
        // Device lost while detached (wid=-1) clears target, sets visual_bind_due, and rebinds to new content on place.
        IUnknown *old_content = v->content.Get();
        mb_views_forget(1);
        mb_views_device_lost();
        CHECK(v->wid == -1 && v->visual_bind_due && !v->visual_stacked && !v->box && !v->content &&
              comp.last_target == NULL);
        mb_views_device_restored();
        CHECK(v->visual_bind_due && comp.last_target == NULL);
        g_stub_wid = 1;
        mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
        CHECK(v->wid == 1 && !v->visual_bind_due && v->visual_stacked && v->box != NULL && v->content != NULL &&
              v->content.Get() != old_content && comp.last_target == v->content.Get() &&
              std::count(root_side.kids.begin(), root_side.kids.end(), v->box.Get()) == 1 && v->is_visible);
        mb_host_view_close(vid);
      }
    }

    // 2c. Transient put_RootVisualTarget failure keeps visual_bind_due, blocks display/hit/capture/focus,
    //     arms bounded autonomous retry, and recovers without another mb_host_view_place once binding succeeds.
    {
      g_stub_wid = 1;
      MuteEventLog log;
      FakeWeb8 web; web.log = &log;
      FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = embed_child;
      FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
      comp.fail_target = true;
      env_state = 1;
      int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-target-fail")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        HWND hp = browser_create_parent_hwnd(v);
        CHECK(hp != NULL);
        mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
        made(v, &comp);
        int64_t seq_before = v->input_seq;
        log.events.clear();
        v->focus_back = true;
        mb_views_focus_back(1);
        mb_host_view_control(vid, 40, 0);
        CHECK(!v->failed && v->visual_bind_due && comp.last_target == NULL && !v->is_visible &&
              handoff_timer != 0 && v->handoff_due && mb_views_pass_through(10, 10) == 0 &&
              mb_views_input(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(10, 10)) == 0 &&
              captured == 0 && v->input_seq == seq_before && v->pending_focus &&
              std::find(log.events.begin(), log.events.end(), "focus") == log.events.end());
        // Clear fault without calling mb_host_view_place again: autonomous timer rebinds, shows, and focuses.
        comp.fail_target = false;
        ULONGLONG t = GetTickCount64();
        while (v->visual_bind_due && GetTickCount64() - t < 10000) pump(20);
        CHECK(!v->visual_bind_due && comp.last_target == v->content.Get() && v->is_visible &&
              !v->pending_focus && !handoff_timer && !v->handoff_due &&
              mb_views_pass_through(10, 10) == 1 &&
              std::find(log.events.begin(), log.events.end(), "focus") != log.events.end());
        mb_host_view_close(vid);
      }
    }

    // 2d. Embed-mode view opened while mb_app_wid() == 0 (slot 0 is embed_msg_hwnd with NULL DComp visual layer,
    //     e.g. an embed-mode view opened before the child surface paints its first frame):
    //     made() must NOT fail with E_FAIL; it defers visual creation/binding and parent handoff until the first
    //     mb_host_view_place on wid=1 moves the view onto the embedded child surface.
    {
      void *saved_main_under = g_stub_under;
      g_stub_under = NULL;
      g_stub_wid = 0;
      MuteEventLog log;
      FakeWeb8 web; web.log = &log;
      FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = embed_child;
      FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
      env_state = 1;
      int32_t vid = mb_host_view_open(
          5, U16Arg(std::string("https://example.invalid/embed-slot0-open\n{\"background_playback\":true}")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        CHECK(v->wid == 0 && !v->box && !v->content);
        HWND hp = browser_create_parent_hwnd(v);
        CHECK(hp != NULL && hp != msg_hwnd && hp == v->hidden_parent_hwnd && web_parent_hwnd_ok(hp));
        made(v, &comp);
        CHECK(!v->failed && v->ctl != NULL && v->visual_bind_due && !v->visual_stacked &&
              v->hidden_parent_hwnd == hp && !v->is_visible);
        // First place runs on the real embedded surface (wid=1): moves 0 -> 1, creates/stacks visuals,
        // binds RootVisualTarget, hands off ParentWindow to embed_child, and reveals.
        g_stub_wid = 1;
        mb_host_view_place(vid, 0, 0, 240, 160, 0, 0, 240, 160, 0, 0, 0, 0, 1);
        CHECK(v->wid == 1 && !v->failed && !v->visual_bind_due && v->visual_stacked &&
              v->hidden_parent_hwnd == NULL && !IsWindow(hp) && ctl.last_parent == embed_child &&
              v->box != NULL && v->content != NULL && comp.last_target == v->content.Get() &&
              std::count(root_side.kids.begin(), root_side.kids.end(), v->box.Get()) == 1 && v->is_visible);
        mb_host_view_close(vid);
      }
      g_stub_under = saved_main_under;
    }

    // 2e. Multi-view stacking recovery: if an upper sibling failed AddVisual (has box but !visual_stacked),
    //     stack() must skip it as a reference visual so recovering a lower sibling succeeds instead of E_INVALIDARG.
    {
      g_stub_wid = 1;
      MuteEventLog log_lo, log_hi;
      FakeWeb8 web_lo, web_hi; web_lo.log = &log_lo; web_hi.log = &log_hi;
      FakeCtrl ctl_lo, ctl_hi;
      ctl_lo.log = &log_lo; ctl_lo.web = &web_lo; ctl_lo.hw0 = msg_hwnd; ctl_lo.hw1 = embed_child;
      ctl_hi.log = &log_hi; ctl_hi.web = &web_hi; ctl_hi.hw0 = msg_hwnd; ctl_hi.hw1 = embed_child;
      FakeCompCtrl comp_lo, comp_hi;
      comp_lo.ctl = &ctl_lo; ctl_lo.comp = &comp_lo;
      comp_hi.ctl = &ctl_hi; ctl_hi.comp = &comp_hi;
      env_state = 1;
      int32_t vid_lo = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-stack-lo")).ptr());
      int32_t vid_hi = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-stack-hi")).ptr());
      env_state = saved_env_state;
      View *v_lo = find(vid_lo);
      View *v_hi = find(vid_hi);
      CHECK(v_lo != NULL && v_hi != NULL && v_hi->z > v_lo->z);
      if (v_lo && v_hi) {
        (void)browser_create_parent_hwnd(v_lo);
        (void)browser_create_parent_hwnd(v_hi);
        mb_views_forget(1);
        made(v_lo, &comp_lo);
        made(v_hi, &comp_hi);
        g_stub_wid = 1;
        root_side.reject_add = true;
        mb_host_view_place(vid_hi, 0, 0, 100, 80, 0, 0, 100, 80, 0, 0, 0, 0, 1);
        mb_host_view_place(vid_lo, 0, 0, 100, 80, 0, 0, 100, 80, 0, 0, 0, 0, 1);
        CHECK(!v_hi->visual_stacked && !v_lo->visual_stacked);
        root_side.reject_add = false;
        // Recover lower sibling first while upper sibling is still unstacked.
        mb_host_view_place(vid_lo, 0, 0, 100, 80, 0, 0, 100, 80, 0, 0, 0, 0, 1);
        CHECK(v_lo->visual_stacked && !v_lo->visual_bind_due && kid_of(&root_side, v_lo->box));
        mb_host_view_place(vid_hi, 0, 0, 100, 80, 0, 0, 100, 80, 0, 0, 0, 0, 1);
        CHECK(v_hi->visual_stacked && !v_hi->visual_bind_due && kid_of(&root_side, v_hi->box));
        mb_host_view_close(vid_hi);
        mb_host_view_close(vid_lo);
      }
    }

    // 2f. Texture surface (wid > 0, no HWND, no DComp views visual): made() must fail immediately before
    //     navigation and clean up hidden_parent_hwnd (texture surfaces never host web views).
    {
      IDCompositionVisual *saved_side = g_side_under;
      HWND saved_hw1 = g_stub_hwnds[1];
      int saved_retrying = g_side_retrying;
      g_side_under = NULL;
      g_stub_hwnds[1] = NULL;
      g_side_retrying = 0;
      g_stub_wid = 1;
      MuteEventLog log;
      FakeWeb8 web; web.log = &log;
      FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = NULL;
      FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
      env_state = 1;
      int32_t vid = mb_host_view_open(2, U16Arg(std::string("<html>tex</html>")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        HWND hp = browser_create_parent_hwnd(v);
        CHECK(hp != NULL && IsWindow(hp));
        made(v, &comp);
        CHECK(v->failed && v->ctl == NULL && v->hidden_parent_hwnd == NULL && !IsWindow(hp) &&
              std::find(log.events.begin(), log.events.end(), "nav") == log.events.end());
        mb_host_view_close(vid);
      }
      g_side_under = saved_side;
      g_stub_hwnds[1] = saved_hw1;
      g_side_retrying = saved_retrying;
    }

    // 2g. Non-composed HWND surface: permanently non-composed (!retrying) fails in made() with no Navigate;
    //     transiently retrying composed chain (retrying=1) defers visual binding and recovers on place.
    {
      IDCompositionVisual *saved_side = g_side_under;
      int saved_retrying = g_side_retrying;
      g_side_under = NULL;
      g_stub_wid = 1;
      // Permanent opaque fallback: fails before navigation.
      {
        g_side_retrying = 0;
        MuteEventLog log;
        FakeWeb8 web; web.log = &log;
        FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = embed_child;
        FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
        env_state = 1;
        int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-opaque-perm")).ptr());
        env_state = saved_env_state;
        View *v = find(vid);
        CHECK(v != NULL);
        if (v) {
          HWND hp = browser_create_parent_hwnd(v);
          CHECK(hp != NULL && IsWindow(hp));
          made(v, &comp);
          CHECK(v->failed && v->ctl == NULL && v->hidden_parent_hwnd == NULL && !IsWindow(hp) &&
                std::find(log.events.begin(), log.events.end(), "nav") == log.events.end());
          mb_host_view_close(vid);
        }
      }
      // Transiently retrying composed chain: placed BEFORE layer returns, made() defers binding,
      // and when the single-window chain recovers, mb_views_said_in(1) (without any new mb_host_view_place)
      // stacks, binds RootVisualTarget, hands off ParentWindow, and reveals; persistent failure does not spin.
      {
        g_side_retrying = 1;
        MuteEventLog log;
        FakeWeb8 web; web.log = &log;
        FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = embed_child;
        FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
        env_state = 1;
        int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-retrying")).ptr());
        env_state = saved_env_state;
        View *v = find(vid);
        CHECK(v != NULL);
        if (v) {
          HWND hp = browser_create_parent_hwnd(v);
          CHECK(hp != NULL && IsWindow(hp));
          // Place fixed geometry while composed layer is absent (matching UI steady-state geometry).
          mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
          made(v, &comp);
          CHECK(!v->failed && v->ctl != NULL && v->visual_bind_due && !v->visual_stacked && !v->is_visible);
          // Persistent failure on the recovered layer must only attempt once per `under` (no per-frame spin).
          root_side.reject_add = true;
          g_side_under = saved_side;
          g_side_retrying = 0;
          mb_views_said_in(1);
          CHECK(v->visual_bind_due && !v->visual_stacked && v->visual_retry_under == saved_side && !v->is_visible);
          size_t add_calls_after_first = root_side.kids.size();
          int commits_before_spin = g_commits;
          mb_views_said_in(1);
          CHECK(v->visual_retry_under == saved_side && root_side.kids.size() == add_calls_after_first &&
                g_commits == commits_before_spin);
          // Simulate a fresh composed layer (reset retry marker) with AddVisual healthy:
          // mb_views_said_in(1) alone (zero extra mb_host_view_place) recovers completely.
          root_side.reject_add = false;
          v->visual_retry_under = NULL;
          mb_views_said_in(1);
          CHECK(!v->visual_bind_due && v->visual_stacked && v->visual_retry_under == NULL &&
                comp.last_target == v->content.Get() && kid_of(&root_side, v->box) &&
                v->hidden_parent_hwnd == NULL && !IsWindow(hp) && ctl.last_parent == embed_child && v->is_visible);
          mb_host_view_close(vid);
        }
      }
      // Late composed layer recovery after handoff_tries was exhausted while `under` was absent,
      // followed by a transient put_RootVisualTarget failure: observing the new non-null `under`
      // in mb_views_said_in(1) resets the bounded retry budget once and recovers autonomously via timer.
      {
        g_side_under = NULL;
        g_side_retrying = 1;
        MuteEventLog log;
        FakeWeb8 web; web.log = &log;
        FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = embed_child;
        FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
        comp.fail_target = true;
        env_state = 1;
        int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-late-under")).ptr());
        env_state = saved_env_state;
        View *v = find(vid);
        CHECK(v != NULL);
        if (v) {
          HWND hp = browser_create_parent_hwnd(v);
          CHECK(hp != NULL && IsWindow(hp));
          mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
          made(v, &comp);
          // Simulate timer exhausting all HANDOFF_TRIES while composed layer was still absent.
          v->handoff_due = false;
          v->handoff_tries = HANDOFF_TRIES;
          handoff_stop_if_idle();
          CHECK(v->visual_bind_due && !v->is_visible && !handoff_timer);
          // New non-null `under` arrives while put_RootVisualTarget still transiently fails once:
          // mb_views_said_in(1) resets handoff_tries for the new layer and re-arms handoff_timer.
          g_side_under = saved_side;
          g_side_retrying = 0;
          mb_views_said_in(1);
          CHECK(v->visual_bind_due && v->visual_stacked && comp.last_target == NULL && !v->is_visible &&
                handoff_timer != 0 && v->handoff_due);
          // Clear transient target failure without calling mb_host_view_place: timer recovers autonomously.
          comp.fail_target = false;
          ULONGLONG t = GetTickCount64();
          while (v->visual_bind_due && GetTickCount64() - t < 10000) pump(20);
          CHECK(!v->visual_bind_due && v->visual_stacked && v->visual_retry_under == NULL &&
                comp.last_target == v->content.Get() && kid_of(&root_side, v->box) &&
                v->hidden_parent_hwnd == NULL && !IsWindow(hp) && ctl.last_parent == embed_child &&
                v->is_visible && !handoff_timer && !v->handoff_due);
          mb_host_view_close(vid);
        }
      }
      g_side_under = saved_side;
      g_side_retrying = saved_retrying;
    }

    // 3. Failure during creation cleans up hidden_parent_hwnd immediately (no leak until close).
    {
      g_stub_wid = 1;
      env_state = 1;
      int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-fail-cleanup")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        HWND hp = browser_create_parent_hwnd(v);
        CHECK(hp != NULL && IsWindow(hp));
        fail(v, "simulated create failure", E_FAIL);
        CHECK(v->failed && v->hidden_parent_hwnd == NULL && !IsWindow(hp));
        mb_host_view_close(vid);
      }
    }

    // 4. mb_views_forget(1) parks on desktop-rooted hidden_parent_hwnd, then re-place hands off to embed_child;
    //    and put_ParentWindow failure during moved_here sets parent_sync_due, blocks focus_back/show, and recovers.
    {
      g_stub_hwnds[1] = embed_child;
      g_stub_wid = 1;
      MuteEventLog log;
      FakeWeb8 web; web.log = &log;
      FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = embed_child;
      FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
      env_state = 1;
      int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-forget")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        CHECK(v->wid == 1);
        v->placed = v->shown = true;
        HWND hp0 = browser_create_parent_hwnd(v);
        CHECK(hp0 != NULL);
        made(v, &comp);
        CHECK(ctl.last_parent == embed_child && !v->hidden_parent_hwnd);
        mb_views_forget(1);
        CHECK(v->wid == -1 && v->hidden_parent_hwnd != NULL && ctl.last_parent == v->hidden_parent_hwnd);
        CHECK(ctl.last_parent != msg_hwnd && web_parent_hwnd_ok(ctl.last_parent));
        HWND parked = v->hidden_parent_hwnd;
        // Re-place while put_ParentWindow fails: stays parked, suppresses show, focus_back, hit-testing & clicks.
        ctl.fail_parent = true;
        v->focus_back = true;
        int64_t seq_before = v->input_seq;
        log.events.clear();
        g_stub_wid = 1;
        mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
        mb_views_focus_back(1);
        CHECK(v->hidden_parent_hwnd == parked && !v->is_visible && v->focus_back);
        CHECK(mb_views_pass_through(10, 10) == 0);
        CHECK(mb_views_input(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(10, 10)) == 0);
        CHECK(captured == 0 && v->input_seq == seq_before);
        CHECK(std::find(log.events.begin(), log.events.end(), "focus") == log.events.end());
        // Retry succeeds -> hands off to embed_child, destroys parked HWND, shows and restores hit-testing.
        ctl.fail_parent = false;
        apply_visibility(v);
        CHECK(v->hidden_parent_hwnd == NULL && !v->parent_sync_due && !IsWindow(parked) &&
              ctl.last_parent == embed_child && v->is_visible);
        CHECK(mb_views_pass_through(10, 10) == 1);
        mb_host_view_close(vid);
      }
    }

    // 5. put_ParentWindow failure when parking in mb_views_forget must NOT store failed hidden_parent_hwnd,
    //    sets parent_sync_due, and suppresses show/focus until reparent succeeds.
    {
      g_stub_hwnds[0] = hw0;
      g_stub_hwnds[1] = embed_child;
      g_stub_wid = 1;
      MuteEventLog log;
      FakeWeb8 web; web.log = &log;
      FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = hw0; ctl.hw1 = embed_child;
      FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
      env_state = 1;
      int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-fail-reparent")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        v->placed = v->shown = true;
        made(v, &comp);
        CHECK(ctl.last_parent == embed_child && !v->hidden_parent_hwnd);
        // Simulate embed_mode forget with put_ParentWindow failing on both fallback and hidden_parent_hwnd.
        g_stub_hwnds[0] = msg_hwnd;
        ctl.fail_parent = true;
        mb_views_forget(1);
        CHECK(v->wid == -1 && v->hidden_parent_hwnd == NULL && v->parent_sync_due);
        // Re-place on wid=1 while still failing: stays hidden and blocks focus_back, hit-testing & clicks.
        v->focus_back = true;
        int64_t seq_before = v->input_seq;
        log.events.clear();
        g_stub_wid = 1;
        mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
        mb_views_focus_back(1);
        CHECK(v->parent_sync_due && !v->is_visible && v->focus_back);
        CHECK(mb_views_pass_through(10, 10) == 0);
        CHECK(mb_views_input(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(10, 10)) == 0);
        CHECK(captured == 0 && v->input_seq == seq_before);
        CHECK(std::find(log.events.begin(), log.events.end(), "focus") == log.events.end());
        // Recovery succeeds.
        ctl.fail_parent = false;
        apply_visibility(v);
        CHECK(!v->parent_sync_due && ctl.last_parent == embed_child && v->is_visible);
        CHECK(mb_views_pass_through(10, 10) == 1);
        mb_host_view_close(vid);
      }
    }

    // 6. Hidden non-background_playback page whose reparent fails twice keeps handoff_timer armed and
    //    autonomously reparents to embed_child once put_ParentWindow recovers (and cancels timer on detach).
    {
      g_stub_hwnds[0] = msg_hwnd;
      g_stub_hwnds[1] = embed_child;
      g_stub_wid = 1;
      MuteEventLog log;
      FakeWeb8 web; web.log = &log;
      FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = msg_hwnd; ctl.hw1 = embed_child;
      ctl.fail_parent = true;
      FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
      env_state = 1;
      int32_t vid = mb_host_view_open(2, U16Arg(std::string("<html><body>hidden-handoff</body></html>")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        HWND hp = browser_create_parent_hwnd(v);
        CHECK(hp != NULL && hp == v->hidden_parent_hwnd);
        // Place hidden (shown = 0): made() fails reparent #1, apply_visibility() fails #2, timer must stay armed.
        mb_host_view_place(vid, 0, 0, 320, 240, 0, 0, 320, 240, 0, 0, 0, 0, 0);
        made(v, &comp);
        CHECK(v->parent_sync_due && v->hidden_parent_hwnd == hp && handoff_timer != 0 && v->handoff_due);
        ctl.fail_parent = false;
        ULONGLONG t = GetTickCount64();
        while (v->parent_sync_due && GetTickCount64() - t < 10000) pump(20);
        CHECK(!v->parent_sync_due && v->hidden_parent_hwnd == NULL && !IsWindow(hp) &&
              ctl.last_parent == embed_child && !handoff_timer && !v->handoff_due);
        mb_host_view_close(vid);
      }
    }

    // 7. Wheel messages forwarded to another window B must not clear active mouse capture on window A.
    {
      g_stub_hwnds[0] = hw0;
      g_stub_hwnds[1] = embed_child;
      g_stub_wid = 1;
      MuteEventLog log;
      FakeWeb8 web; web.log = &log;
      FakeCtrl ctl; ctl.log = &log; ctl.web = &web; ctl.hw0 = hw0; ctl.hw1 = embed_child;
      FakeCompCtrl comp; comp.ctl = &ctl; ctl.comp = &comp;
      env_state = 1;
      int32_t vid = mb_host_view_open(5, U16Arg(std::string("https://example.invalid/embed-wheel-cap")).ptr());
      env_state = saved_env_state;
      View *v = find(vid);
      CHECK(v != NULL);
      if (v) {
        mb_host_view_place(vid, 0, 0, 120, 80, 0, 0, 120, 80, 0, 0, 0, 0, 1);
        made(v, &comp);
        CHECK(v->is_visible && !web_not_ready_for_screen(v));
        CHECK(mb_views_input(WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(20, 20)) == 1);
        CHECK(captured == vid && (captured_buttons & MB_EMBED_BTN_L) != 0);
        // Forward vertical and horizontal wheel events on window 0 while window 1 holds capture.
        g_stub_wid = 0;
        CHECK(mb_views_input(WM_MOUSEWHEEL, MAKEWPARAM(MK_LBUTTON, WHEEL_DELTA), MAKELPARAM(20, 20)) == 0);
        CHECK(captured == vid && (captured_buttons & MB_EMBED_BTN_L) != 0);
        CHECK(mb_views_input(WM_MOUSEHWHEEL, MAKEWPARAM(MK_LBUTTON, WHEEL_DELTA), MAKELPARAM(20, 20)) == 0);
        CHECK(captured == vid && (captured_buttons & MB_EMBED_BTN_L) != 0);
        // Releasing the button outside the view on window 1 still delivers to the captured view and releases capture.
        g_stub_wid = 1;
        CHECK(mb_views_input(WM_LBUTTONUP, 0, MAKELPARAM(200, 200)) == 1);
        CHECK(comp.mouse_up_count == 1 && captured == 0 && captured_buttons == 0);
        mb_host_view_close(vid);
      }
    }

    g_stub_hwnds[0] = hw0;
    g_stub_hwnds[1] = hw1;
    g_stub_wid = old_wid;
    DestroyWindow(msg_child);
    DestroyWindow(embed_child);
    DestroyWindow(host_top);
    DestroyWindow(msg_hwnd);
  }

  g_stub_hwnds[0] = old0;
  g_stub_hwnds[1] = old1;
  g_stub_wid = old_wid;
  DestroyWindow(hw0);
  DestroyWindow(hw1);
  g_stub_dcomp = g_stub_under = NULL;
  g_side_under = NULL;
}

// ---- SameSite left unsaid, and a partition's browser process ended ----
static void test_cookie_unsaid_doubles(void) {
  CHECK(mb_win_cookie_devtools_params("n\"", "a=b\\", ".example.com", "/p", true, true, 1800000000.0) ==
        "{\"name\":\"n\\\"\",\"value\":\"a=b\\\\\",\"domain\":\".example.com\",\"path\":\"/p\",\"secure\":true,"
        "\"httpOnly\":true,\"expires\":1800000000.000000}");
  // (a session's: no "expires"; a host-only one's: its domain with no dot)
  CHECK(mb_win_cookie_devtools_params("n", "", "example.com", "", false, false, 0.0) ==
        "{\"name\":\"n\",\"value\":\"\",\"domain\":\"example.com\",\"path\":\"/\",\"secure\":false,\"httpOnly\":false}");
  // (a partitioned one's: its key, and the SameSite the cookie manager would have been told)
  CHECK(mb_win_cookie_devtools_params("n", "v", "example.com", "/", true, false, 0.0, 1, true, "https://top.example", true) ==
        "{\"name\":\"n\",\"value\":\"v\",\"domain\":\"example.com\",\"path\":\"/\",\"secure\":true,\"httpOnly\":false,"
        "\"sameSite\":\"None\",\"partitionKey\":{\"topLevelSite\":\"https://top.example\",\"hasCrossSiteAncestor\":true}}");
  {
    auto seen = [](const wchar_t *name, int same_site, const char *site = NULL, bool secure = false) {
      MbWinCookieObserved o;
      o.name_utf8 = utf8(name, -1);
      o.same_site = same_site;
      o.secure = secure;
      o.parted = site != NULL;
      if (site) o.part_site = site;
      o.slot_key = mb_win_cookie_part_slot_key(mb_win_cookie_slot_key(L"example.com", L"/", name), o.parted, o.part_site, false);
      return o;
    };
    // The cookie manager's word replaced by DevTools': an unsaid SameSite, two alike each in its own partition; one it
    // has nothing of kept; one it alone has told only of the whole store.
    std::vector<MbWinCookieObserved> recs = {seen(L"a", 2), seen(L"two", 2), seen(L"two", 2), seen(L"gone", 2)};
    std::vector<MbWinCookieObserved> told = {seen(L"a", 0), seen(L"two", 0), seen(L"two", 2, "https://t.example"),
                                             seen(L"new", 1)};
    auto all = mb_win_cookie_as_told(recs, told, true), some = mb_win_cookie_as_told(recs, told, false);
    CHECK(all.size() == 5 && some.size() == 4);
    CHECK(all[0].same_site == 0 && all[1].same_site == 0 && !all[1].parted && all[2].same_site == 2 && all[2].parted &&
          all[2].part_site == "https://t.example" && all[3].name_utf8 == "gone" && all[3].same_site == 2 &&
          all[4].name_utf8 == "new");
    // (an address not secure: the Secure one of two alike left out by the cookie manager, and so here)
    some = mb_win_cookie_as_told({seen(L"two", 2)}, {seen(L"two", 0), seen(L"two", 1, "https://t.example", true)}, false);
    CHECK(some.size() == 1 && !some[0].parted);
    // One deleted is written by no seed later, the others are; one in a partition is another cookie.
    MbWinCookieStore st;
    MbWinCookie plain{L"n", L"v", L"example.com", L"/", false, false, 0.0, 2}, other = plain, part = plain;
    other.name = L"o";
    part.parted = true;
    part.part_site = "https://t.example";
    CHECK(mb_win_cookie_key(plain) != mb_win_cookie_key(part));
    st.record_set(false, "p", false, {plain, other});
    st.forget(false, "p", {mb_win_cookie_key(part)});
    CHECK(st.pending["e:p"].size() == 2);
    st.forget(false, "p", {mb_win_cookie_key(plain)});
    CHECK(st.pending["e:p"].size() == 1 && st.uncommitted["e:p"].size() == 1 && st.pending["e:p"][0].name == L"o");
    st.forget(false, "p", {mb_win_cookie_key(other)});
    CHECK(!st.has_pending(false, "p") && !st.has_uncommitted(false, "p"));
  }

  auto make = [](bool set, int same_site) {
    auto job = std::make_shared<WinCookieJob>();
    job->req_id = win_cookie_alloc_req();
    job->is_set = set;
    job->partition = "unsaid-doubles";
    job->req_gen = browser_gen_of(job->partition);
    if (set) {
      WinCookieSetItem it;
      it.name_utf8 = "u";
      it.domain_utf8 = "example.com";
      it.path_utf8 = "/";
      it.cookie = MbWinCookie{L"u", L"v", L"example.com", L"/", false, false, 0.0, same_site};
      it.slot_key = mb_win_cookie_slot_key(L"example.com", L"/", L"u");
      job->items.push_back(it);
    }
    return job;
  };
  ComPtr<FakeCookieManager> cm;
  cm.Attach(new FakeCookieManager());
  // 1. Unsaid: by DevTools, never the cookie manager; its refusal, or no DevTools, the item's failure, never a Lax.
  int calls = 0;
  auto job = make(true, 0);
  job->devtools = [&](const wchar_t *m, const std::string &, WinDevToolsDone done) {
    CHECK(!wcscmp(m, L"Network.setCookie"));
    calls++;
    done(E_INVALIDARG, "{\"error\":{\"message\":\"Sanitizing cookie failed\"}}");
  };
  g_posted_system.clear();
  win_cookie_run_on_cm(job, cm);
  CHECK(calls == 1 && cm->jar.empty() && g_posted_system.size() == 1 &&
        g_posted_system[0].find("\"failed\":1") != std::string::npos);
  g_posted_system.clear();
  win_cookie_run_on_cm(make(true, 0), cm);
  CHECK(cm->jar.empty() && g_posted_system.size() == 1 && g_posted_system[0].find("\"failed\":1") != std::string::npos);
  // 2. Lax said is the cookie manager's as ever; read with DevTools not answering, told as the cookie manager has it.
  g_posted_system.clear();
  win_cookie_run_on_cm(make(true, 2), cm);
  CHECK(cm->jar.size() == 1 && g_posted_system[0].find("\"written\":1") != std::string::npos);
  auto get = make(false, 0);
  get->devtools = [](const wchar_t *, const std::string &, WinDevToolsDone done) { done(E_FAIL, ""); };
  g_posted_system.clear();
  win_cookie_run_on_cm(get, cm);
  CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"sameSite\":\"lax\"") != std::string::npos);
  // Deleted: told as the store is after it. DevTools not answering, nothing is deleted, and it says so.
  {
    auto del = [&](bool told) {
      auto job = std::make_shared<WinCookieJob>();
      job->req_id = win_cookie_alloc_req();
      job->is_delete = true;
      job->partition = "unsaid-doubles";
      job->req_gen = browser_gen_of(job->partition);
      for (const wchar_t *name : {L"u", L"missing"}) {
        WinCookieSetItem it;
        it.name_utf8 = utf8(name, -1);
        it.domain_utf8 = "example.com";
        it.path_utf8 = "/";
        it.cookie = MbWinCookie{name, L"", L"example.com", L"/", false, false, 0.0, 2};
        it.slot_key = mb_win_cookie_key(it.cookie);
        job->items.push_back(it);
      }
      job->devtools = [told](const wchar_t *, const std::string &, WinDevToolsDone done) {
        done(told ? S_OK : E_FAIL, told ? "{\"cookies\":[]}" : "");
      };
      g_posted_system.clear();
      win_cookie_run_on_cm(job, cm);
      if (cm->keep_on_delete) CHECK(download_wait([&] { return g_posted_system.size() == 1; }, 2000));
      CHECK(g_posted_system.size() == 1);
      return g_posted_system.empty() ? std::string() : g_posted_system[0];
    };
    std::string m = del(false);
    CHECK(m.find("\"ok\":false") != std::string::npos && m.find("\"items\":[]") != std::string::npos && cm->jar.size() == 1);
    {
      struct WaitGuard {
        UINT wait = win_cookie_delete_wait_ms;
        ~WaitGuard() { win_cookie_delete_wait_ms = wait; }
      } wg;
      win_cookie_delete_wait_ms = 80;
      cm->keep_on_delete = true;
      m = del(true);
    }
    CHECK(m.find("\"ok\":true") != std::string::npos && m.find("\"status\":\"still_there\"") != std::string::npos &&
          m.find("\"status\":\"not_found\"") != std::string::npos);
    cm->keep_on_delete = false;
    m = del(true);
    CHECK(m.find("\"status\":\"deleted\"") != std::string::npos && cm->jar.empty());
    m = del(true);
    CHECK(m.find("\"status\":\"deleted\"") == std::string::npos);
  }
  // 3. Its browser process ended while it was asked: a write told as failed, a query asked over once, then failed; what
  // the first still says let go of.
  auto w = make(true, 0);
  WinDevToolsDone late;
  w->devtools = [&](const wchar_t *, const std::string &, WinDevToolsDone done) { late = done; };
  g_posted_system.clear();
  win_cookie_run_on_cm(w, cm);
  CHECK(g_posted_system.empty());
  win_cookie_browser_ended(w);
  CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"ok\":false") != std::string::npos &&
        g_posted_system[0].find("browser process ended") != std::string::npos);
  if (late) late(S_OK, "{\"success\":true}");
  CHECK(g_posted_system.size() == 1);
  auto q = make(false, 0);
  g_posted_system.clear();
  win_cookie_browser_ended(q);
  CHECK(!q->finished && q->lost && g_posted_system.empty());
  win_cookie_browser_ended(q);
  CHECK(q->finished && g_posted_system.size() == 1 &&
        g_posted_system[0].find("browser process ended") != std::string::npos);
  drain_calls_and_messages();
}

// Deterministic COM/DevTools double tests for bounded timer backoff on post-delete readback.
static void test_cookie_delete_retry_doubles(void) {
  struct RetryTimes {
    UINT wait = win_cookie_delete_wait_ms, step = win_cookie_delete_step_ms;
    ~RetryTimes() { win_cookie_delete_wait_ms = wait, win_cookie_delete_step_ms = step; }
  } times;
  CHECK(win_cookie_delete_wait_ms == 1500 && win_cookie_delete_step_ms == 15);
  CHECK(win_cookie_delete_retries.empty());

  auto make_cm = [] {
    ComPtr<FakeCookieManager> cm;
    cm.Attach(new FakeCookieManager());
    ComPtr<FakeCookie> ck;
    ck.Attach(new FakeCookie());
    ck->name = L"u";
    ck->value = L"v";
    ck->domain = L"example.com";
    ck->path = L"/";
    cm->jar.push_back(ck);
    return cm;
  };
  auto make_del_job = [](const char *part) {
    auto job = std::make_shared<WinCookieJob>();
    job->req_id = win_cookie_alloc_req();
    job->is_delete = true;
    job->partition = part;
    job->req_gen = browser_gen_of(job->partition);
    WinCookieSetItem it;
    it.name_utf8 = "u";
    it.domain_utf8 = "example.com";
    it.path_utf8 = "/";
    it.cookie = MbWinCookie{L"u", L"", L"example.com", L"/", false, false, 0.0, 2};
    it.slot_key = mb_win_cookie_key(it.cookie);
    job->items.push_back(it);
    return job;
  };
  static const char kStillCookie[] =
      "{\"cookies\":[{\"name\":\"u\",\"domain\":\"example.com\",\"path\":\"/\",\"value\":\"v\","
      "\"secure\":false,\"httpOnly\":false,\"session\":true,\"sameSite\":\"Lax\"}]}";

  // 1. Delayed disappearance: first 6 post-delete Network.getAllCookies calls still report the cookie,
  //    7th reports it gone -> returns "status":"deleted" (old reads=4 tight loop failed at read 4).
  {
    auto cm = make_cm();
    auto job = make_del_job("del-retry-delayed");
    auto reads = std::make_shared<int>(0);
    job->devtools = [reads](const wchar_t *m, const std::string &, WinDevToolsDone done) {
      CHECK(!wcscmp(m, L"Network.getAllCookies"));
      int n = ++*reads;
      // n == 1: pre-delete read; n == 2..7: first 6 post-delete reads; n == 8: 7th post-delete read (gone).
      done(S_OK, n < 8 ? kStillCookie : "{\"cookies\":[]}");
    };
    g_posted_system.clear();
    ULONGLONG t0 = GetTickCount64();
    win_cookie_run_on_cm(job, cm);
    CHECK(g_posted_system.empty() && job->delete_retry_timer != 0 && win_cookie_delete_retries.size() == 1);
    CHECK(download_wait([&] { return g_posted_system.size() == 1; }, 3000));
    ULONGLONG elapsed = GetTickCount64() - t0;
    CHECK(*reads == 8 && elapsed >= 40);
    CHECK(job->finished && job->delete_retry_timer == 0 && win_cookie_delete_retries.empty());
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"ok\":true") != std::string::npos &&
          g_posted_system[0].find("\"status\":\"deleted\"") != std::string::npos);
    printf("  delete_retry delayed: reads=%d elapsed=%llu ms\n", *reads, (unsigned long long)elapsed);
  }

  // 2. Cookie that never disappears stops at the bounded deadline and reports "still_there".
  {
    RetryTimes scoped;
    win_cookie_delete_wait_ms = 80;
    win_cookie_delete_step_ms = 15;
    auto cm = make_cm();
    cm->keep_on_delete = true;
    auto job = make_del_job("del-retry-bound");
    auto reads = std::make_shared<int>(0);
    job->devtools = [reads](const wchar_t *m, const std::string &, WinDevToolsDone done) {
      CHECK(!wcscmp(m, L"Network.getAllCookies"));
      ++*reads;
      done(S_OK, kStillCookie);
    };
    g_posted_system.clear();
    ULONGLONG t0 = GetTickCount64();
    win_cookie_run_on_cm(job, cm);
    CHECK(g_posted_system.empty() && job->delete_retry_timer != 0 && win_cookie_delete_retries.size() == 1);
    CHECK(download_wait([&] { return g_posted_system.size() == 1; }, 3000));
    ULONGLONG elapsed = GetTickCount64() - t0;
    CHECK(*reads >= 3 && job->finished && job->delete_retry_timer == 0 && win_cookie_delete_retries.empty());
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"ok\":true") != std::string::npos &&
          g_posted_system[0].find("\"status\":\"still_there\"") != std::string::npos);
    printf("  delete_retry bounded: reads=%d elapsed=%llu ms\n", *reads, (unsigned long long)elapsed);
  }

  // 3. Browser process ended while retry timer is armed: timer cleared immediately, no second callback/UAF.
  {
    RetryTimes scoped;
    win_cookie_delete_wait_ms = 1000;
    win_cookie_delete_step_ms = 40;
    auto cm = make_cm();
    cm->keep_on_delete = true;
    auto job = make_del_job("del-retry-ended");
    auto reads = std::make_shared<int>(0);
    job->devtools = [reads](const wchar_t *m, const std::string &, WinDevToolsDone done) {
      CHECK(!wcscmp(m, L"Network.getAllCookies"));
      ++*reads;
      done(S_OK, kStillCookie);
    };
    g_posted_system.clear();
    win_cookie_run_on_cm(job, cm);
    UINT_PTR armed = job->delete_retry_timer;
    int reads_at_end = *reads;
    CHECK(armed != 0 && win_cookie_delete_retries.size() == 1 && g_posted_system.empty());
    win_cookie_browser_ended(job);
    CHECK(job->finished && job->delete_retry_timer == 0 && win_cookie_delete_retries.empty());
    CHECK(g_posted_system.size() == 1 && g_posted_system[0].find("\"ok\":false") != std::string::npos &&
          g_posted_system[0].find("browser process ended") != std::string::npos);
    pump_for(120);
    win_cookie_delete_retry_proc(NULL, WM_TIMER, armed, 0);
    CHECK(g_posted_system.size() == 1 && *reads == reads_at_end && win_cookie_delete_retries.empty());
  }
  drain_calls_and_messages();
  CHECK(win_cookie_delete_retries.empty());
}

static std::string cookie_answer(int32_t id, DWORD ms = 30000) {
  std::string m;
  CHECK(id > 0 && wait_for_msg("\"id\":" + std::to_string(id), ms, m));
  return m;
}
// a cookie's entry in an answer
static std::string cookie_entry(const std::string &m, const char *name) {
  size_t a = m.find(std::string("{\"name\":\"") + name + "\"");
  return a == std::string::npos ? std::string() : m.substr(a, m.find('}', a) - a);
}
static bool entry_has(const std::string &m, const char *name, const char *what) {
  return cookie_entry(m, name).find(what) != std::string::npos;
}
static std::string devtools_now(ICoreWebView2 *web, const wchar_t *method, const wchar_t *params) {
  auto got = std::make_shared<std::string>();
  auto done = std::make_shared<bool>(false);
  web->CallDevToolsProtocolMethod(method, params,
                                  Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
                                      [got, done](HRESULT, LPCWSTR j) -> HRESULT {
                                        if (j) *got = utf8(j, -1);
                                        *done = true;
                                        return S_OK;
                                      }).Get());
  CHECK(download_wait([&] { return *done; }, 10000));
  return *got;
}
static void end_browser_process(ICoreWebView2 *web) {
  UINT32 pid = 0;
  CHECK(SUCCEEDED(web->get_BrowserProcessId(&pid)) && pid);
  HANDLE h = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
  CHECK(h && TerminateProcess(h, 9));
  if (h) WaitForSingleObject(h, 5000), CloseHandle(h);
}

static size_t count_of(const std::string &m, const std::string &what) {
  size_t n = 0;
  for (size_t at = m.find(what); at != std::string::npos; at = m.find(what, at + 1)) n++;
  return n;
}
static const char kTopKey[] = "\"partitionKey\":{\"site\":\"https://top.example\",\"cross\":true}";

// Cookies deleted by what a query tells of them, in a partition with a view open: each alone, as DevTools has it after.
static void live_cookie_delete(View *v, U16Arg &pu, int kept) {
  auto item = [](const char *name, const char *domain, const char *path, const char *more) {
    return std::string("{\"name\":\"") + name + "\",\"domain\":\"" + domain + "\",\"path\":\"" + path + "\"" + more + "}";
  };
  auto del = [&](const std::string &items) {
    U16Arg u("[" + items + "]");
    std::string m = cookie_answer(mb_host_browser_delete_cookies(pu.ptr(), kept, u.ptr()));
    CHECK(m.find("\"browser_cookies_delete\"") != std::string::npos && m.find("\"ok\":true") != std::string::npos);
    return m;
  };
  // (how many the engine has of a name, by its own word)
  auto has = [&](const char *name) {
    return count_of(devtools_now(v->web.Get(), L"Network.getAllCookies", L"{}"), std::string("\"name\":\"") + name + "\"");
  };
  std::string in = std::string(",") + kTopKey, in_near = ",\"partitionKey\":{\"site\":\"https://top.example\",\"cross\":false}",
              in_far = ",\"partitionKey\":{\"site\":\"https://far.example\",\"cross\":true}";
  std::string say = ",\"secure\":true,\"httpOnly\":true,\"expires\":0,\"sameSite\":\"none\"",
              v1 = ",\"value\":\"1\"" + say;
  // Written through the framework, a partitioned one too: every one of them read back, by address as well.
  U16Arg batch("[" + item("dd", "example.com", "/", v1.c_str()) + "," + item("dd", ".example.com", "/", v1.c_str()) + "," +
               item("dd", "example.com", "/p", v1.c_str()) + "," + item("dd", "example.com", "/", (v1 + in).c_str()) + "," +
               item("dd", "example.com", "/", (v1 + in_near).c_str()) + "," + item("dd", "example.com", "/", (v1 + in_far).c_str()) + "]");
  std::string m = cookie_answer(mb_host_browser_set_cookies_async(pu.ptr(), kept, 0, batch.ptr()));
  printf("  partitioned cookies written (kept=%d): %s\n", kept, m.substr(0, 160).c_str());
  CHECK(m.find("\"written\":6") != std::string::npos && has("dd") == 6);
  U16Arg at_u(std::string("https://example.com/p"));
  std::string all = cookie_answer(mb_host_browser_get_cookies(pu.ptr(), kept)),
              at = cookie_answer(mb_host_browser_get_cookies_for_url(pu.ptr(), kept, at_u.ptr()));
  CHECK(count_of(all, "\"name\":\"dd\"") == 6 && count_of(all, in_near) == 1 && count_of(all, in_far) == 1);
  printf("  by address, of 6: %zu, partitioned: %zu\n", count_of(at, "\"name\":\"dd\""), count_of(at, "\"partitionKey\""));
  CHECK(count_of(at, "\"name\":\"dd\"") >= 3);
  // What names one is told alike by both: its domain, with its dot or without, and its path.
  for (const char *is : {"\"domain\":\"example.com\",\"path\":\"/\",", "\"domain\":\".example.com\",\"path\":\"/\",",
                         "\"domain\":\"example.com\",\"path\":\"/p\","})
    CHECK(count_of(at, is) >= 1 && count_of(at, is) <= count_of(all, is));
  // One in no partition: those of the same name, domain and path in one are kept.
  m = del(item("dd", "example.com", "/", ""));
  CHECK(count_of(m, "\"status\":\"deleted\"") == 1 && has("dd") == 5);
  // One in a partition: the other two there kept, and so is one in none.
  m = del(item("dd", "example.com", "/", in.c_str()));
  CHECK(count_of(m, "\"status\":\"deleted\"") == 1 && count_of(m, kTopKey) == 1 && has("dd") == 4);
  m = cookie_answer(mb_host_browser_get_cookies(pu.ptr(), kept));
  CHECK(count_of(m, kTopKey) == 1 /* twin's */ && count_of(m, in_near) == 1 && count_of(m, in_far) == 1);
  // Many at once, two gone already and one never there; the one of another path left.
  m = del(item("dd", ".example.com", "/", "") + "," + item("dd", "example.com", "/", in_near.c_str()) + "," +
          item("dd", "example.com", "/", in_far.c_str()) + "," + item("dd", "example.com", "/", "") + "," +
          item("dd", "example.com", "/", in.c_str()) + "," + item("never", "example.com", "/", ""));
  CHECK(count_of(m, "\"status\":\"deleted\"") == 3 && count_of(m, "\"status\":\"not_found\"") == 3 && has("dd") == 1);
  m = del(item("dd", "example.com", "/p", ""));
  CHECK(count_of(m, "\"status\":\"deleted\"") == 1 && has("dd") == 0);
  // A site's own, by what is told of it.
  CHECK(has("sitelax") == 1);
  m = del(item("sitelax", "127.0.0.1", "/", ""));
  size_t deleted_n = count_of(m, "\"status\":\"deleted\""), sitelax_n = has("sitelax"), site_n = has("site");
  if (deleted_n != 1 || sitelax_n != 0 || site_n != 1)
    printf("  sitelax delete mismatch: deleted=%zu sitelax=%zu site=%zu msg=%s\n",
           deleted_n, sitelax_n, site_n, m.c_str());
  CHECK(deleted_n == 1 && sitelax_n == 0 && site_n == 1);
}

// A process that has a kept partition's cookies open, as what a browser process leaves behind may for a while: counted from
// its beginning, and keeping others out as soon as the one that has them lets go (`--kept-hold=<part> <hash> <event>`).
static int run_kept_holder(char **a) {
  if (a[0][0] != '0') g_stub_part = (wchar_t)a[0][0];
  std::wstring file = kept_dir_hex(a[1]) + L"\\EBWebView\\WV2Profile_" + kept_profile_hex(a[1]) + L"\\Network\\Cookies";
  const DWORD all = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
  if (CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, all, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE) return 3;
  HANDLE e = OpenEventA(EVENT_MODIFY_STATE, FALSE, a[2]);
  if (!e || !SetEvent(e)) return 4;
  while (CreateFileW(file.c_str(), GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL) == INVALID_HANDLE_VALUE) Sleep(1);
  Sleep(120000);
  return 5;
}
// This program run again as `args` say, `event` last among them: till it sets that.
static HANDLE run_beside(const std::string &args, const std::string &event) {
  HANDLE ready = CreateEventA(NULL, TRUE, FALSE, event.c_str());
  char exe[MAX_PATH * 2];
  GetModuleFileNameA(NULL, exe, sizeof exe);
  std::string cmd = "\"" + std::string(exe) + "\" " + args + " " + event;
  STARTUPINFOA si = {sizeof si};
  PROCESS_INFORMATION run = {};
  CHECK(CreateProcessA(exe, &cmd[0], NULL, NULL, FALSE, 0, NULL, NULL, &si, &run));
  HANDLE on[2] = {ready, run.hProcess};
  CHECK(WaitForMultipleObjects(2, on, FALSE, 60000) == WAIT_OBJECT_0);
  if (run.hThread) CloseHandle(run.hThread);
  CloseHandle(ready);
  return run.hProcess;
}
static void end_beside(HANDLE &run) {
  if (!run) return;
  TerminateProcess(run, 9);
  WaitForSingleObject(run, 5000);
  CloseHandle(run);
  run = NULL;
}
static std::string part_said(void) { return std::string(1, g_stub_part ? (char)g_stub_part : '0'); }
static DWORD browser_pid(View *v) {
  UINT32 pid = 0;
  if (v && v->web) v->web->get_BrowserProcessId(&pid);
  return pid;
}

// Another run of this app with a page of a kept partition open, till it is ended (`--kept-run=<part> <partition> <url>
// <event>`, the event set once its page is loaded; or, cookies in place of an address, once they are written).
static int run_kept_child(char **a) {
  if (a[0][0] != '0') g_stub_part = (wchar_t)a[0][0];
  if (FAILED(CoInitializeEx(NULL, COINIT_APARTMENTTHREADED))) return 2;
  win_test_env_options = make_cookie_test_env_options;
  FakeDComp dcomp;
  FakeVisual root;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  g_stub_hwnds[0] = win_cookie_create_hidden_hwnd();
  g_stub_wid = 0;
  if (a[2][0] == '[') {  // (cookies to write, no page: ended as an app ends, as soon as it is told they are written)
    std::string part = a[1], cookies = a[2];
    U16Arg p(part), c(cookies);
    HANDLE e = OpenEventA(EVENT_MODIFY_STATE, FALSE, a[3]);
    if (!e || cookie_answer(mb_host_browser_set_cookies_async(p.ptr(), 1, 0, c.ptr()), 60000).find("\"written\":1") ==
                  std::string::npos)
      return 7;
    SetEvent(e);
    TerminateProcess(GetCurrentProcess(), 0);
  }
  U16Arg u(std::string(a[2]) + "\n{\"partition\":\"" + a[1] + "\",\"persistent\":true}");
  View *v = find(mb_host_view_open(5, u.ptr()));
  if (!v) return 3;
  mb_host_view_place(v->vid, 0, 0, 200, 200, 0, 0, 200, 200, 0, 0, 0, 0, 1);
  if (!download_wait([&] { return v->web && v->loaded; }, 60000)) return 4;
  HANDLE e = OpenEventA(EVENT_MODIFY_STATE, FALSE, a[3]);
  if (!e || !SetEvent(e)) return 5;
  pump_for(120000);
  return 6;
}

// `body` run with a site of the test's own at `url`, which sets a cookie `site` and one `sitelax`, a view of it opened in a
// partition by `open` and waited for; `tag` is this process's, for its partitions' names.
typedef std::function<View *(const std::string &part, bool kept)> LiveOpen;
typedef std::function<void(const std::string &tag, const std::string &url, const LiveOpen &open)> LiveBody;
static const char kLiveSiteSaid[] =
    "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nSet-Cookie: site=1; Path=/; Max-Age=86400\r\n"
    "Set-Cookie: sitelax=1; Path=/; Max-Age=86400; SameSite=Lax\r\nContent-Length: 20\r\nConnection: close\r\n\r\n"
    "<title>ready</title>";

static void live_with_site(const char *what, const LiveBody &body) {
  if (!env) return;
  printf("win_views_cookie_test: running live %s...\n", what);
  ULONGLONG t0 = GetTickCount64();
  struct Opts {
    Opts() { win_test_env_options = make_cookie_test_env_options; }
    ~Opts() { win_test_env_options = NULL; }
  } opts;
  WSADATA wsa;
  CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
  SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in la = {};
  la.sin_family = AF_INET;
  la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int la_len = (int)sizeof la;
  CHECK(bind(ls, (sockaddr *)&la, sizeof la) == 0 && listen(ls, 16) == 0 &&
        getsockname(ls, (sockaddr *)&la, &la_len) == 0);
  std::thread server([ls] { answer_each(ls, kLiveSiteSaid); });
  // A connection opened ahead of the page's and never asked on, as Chromium's own now and then are.
  SOCKET ahead = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  CHECK(connect(ahead, (sockaddr *)&la, sizeof la) == 0);
  std::string url = "http://127.0.0.1:" + std::to_string(ntohs(la.sin_port)) + "/";
  FakeDComp dcomp;
  FakeVisual root;
  HWND hw = win_cookie_create_hidden_hwnd();
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  g_stub_hwnds[0] = hw;
  g_stub_wid = 0;
  auto open = [&](const std::string &part, bool kept) -> View * {
    U16Arg u(url + "\n{\"partition\":\"" + part + "\"" + (kept ? ",\"persistent\":true" : "") + "}");
    View *v = find(mb_host_view_open(5, u.ptr()));
    CHECK(v != NULL);
    if (!v) return NULL;
    mb_host_view_place(v->vid, 0, 0, 200, 200, 0, 0, 200, 200, 0, 0, 0, 0, 1);
    bool ready = download_wait([&] {
      if (!v->web) return false;
      LPWSTR title = NULL;
      v->web->get_DocumentTitle(&title);
      bool y = title && !wcscmp(title, L"ready");
      CoTaskMemFree(title);
      return y;
    }, 30000);
    CHECK(ready);
    return ready ? v : NULL;
  };
  std::string tag = std::to_string((unsigned)GetCurrentProcessId());
  body(tag, url, open);
  pump_for(200);
  closesocket(ahead);
  closesocket(ls);
  server.join();
  WSACleanup();
  g_stub_dcomp = g_stub_under = NULL;
  g_stub_hwnds[0] = NULL;
  DestroyWindow(hw);
  printf("  %s: %llu ms (failed=%d)\n", what, GetTickCount64() - t0, g_failed);
}

// A kept partition opened while its cookies are held by what is on its way out: nothing is, till they are let go of (a web
// view that is comes up without them, and loses what is written in it). In two halves, each a test of its own, of a
// partition of its own: `races` the second (4 on).
static void live_kept_left(const std::string &tag, const std::string &url, const LiveOpen &open, bool races) {
  struct Limit {
    UINT was = kept_left_ms, exit = kept_exit_ms;
    ~Limit() { kept_left_ms = was, kept_exit_ms = exit; }
  } limit;
  std::string part = "win-left-" + tag, beside = "win-left-beside-" + tag;
  U16Arg pu(part), bu(beside);
  auto cookie = [](const std::string &name) {
    return "{\"i\":0,\"name\":\"" + name + "\",\"value\":\"1\",\"domain\":\"example.com\",\"path\":\"/\",\"hostOnly\":true,"
           "\"secure\":false,\"httpOnly\":false,\"expires\":" +
           std::to_string((long long)win_cookie_now_unix_sec() + 86400) + ",\"sameSite\":\"lax\"}";
  };
  auto ask = [&](U16Arg &p) { return mb_host_browser_get_cookies(p.ptr(), 1); };
  auto write = [&](const std::string &name) {
    U16Arg one("[" + cookie(name) + "]");
    return mb_host_browser_set_cookies_async(pu.ptr(), 1, 0, one.ptr());
  };
  auto remove = [&](const std::string &name) {
    U16Arg one("[{\"i\":0,\"name\":\"" + name + "\",\"domain\":\"example.com\",\"path\":\"/\"}]");
    return mb_host_browser_delete_cookies(pu.ptr(), 1, one.ptr());
  };
  auto is_ok = [](const std::string &m) { return m.find("\"ok\":true") != std::string::npos; };
  // (asked to open, not waited for)
  auto begin = [&](const std::string &path) {
    U16Arg u(url + path + "\n{\"partition\":\"" + part + "\",\"persistent\":true}");
    View *v = find(mb_host_view_open(5, u.ptr()));
    if (v) mb_host_view_place(v->vid, 0, 0, 200, 200, 0, 0, 200, 200, 0, 0, 0, 0, 1);
    return v;
  };
  // (its browser process gone and all it had, so that what it held is on the device)
  std::string hex = kept_hex(part);
  auto leave = [&](View *v) {
    // (the file asked about is the one WebView2 keeps them in)
    LPWSTR at = NULL;
    ComPtr<ICoreWebView2_13> w13;
    ComPtr<ICoreWebView2Profile> profile;
    CHECK(SUCCEEDED(v->web.As(&w13)) && SUCCEEDED(w13->get_Profile(&profile)) && SUCCEEDED(profile->get_ProfilePath(&at)) &&
          at && std::wstring(at).find(kept_profile_hex(hex)) != std::wstring::npos);
    CoTaskMemFree(at);
    CHECK(kept_holders(hex).size() == 1);
    HANDLE h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, browser_pid(v));
    CHECK(h && !kept_exiting(h));
    mb_host_view_close(v->vid);
    CHECK(kept_procs.count(hex) && !kept_procs[hex].left);  // (no wait begun till someone asks for the partition)
    CHECK(h && download_wait([&] { return WaitForSingleObject(h, 0) == WAIT_OBJECT_0; }, 30000));
    CHECK(kept_exiting(h));  // (from before its handle is signalled on)
    if (h) CloseHandle(h);
    CHECK(download_wait([&] { return kept_left(hex) == KEPT_FREE && kept_holders(hex).empty(); }, 30000));
  };
  // (`v` loaded what it was asked for, its request with the partition's cookie)
  auto signed_in = [&](View *v, const wchar_t *path) {
    if (!v || !download_wait([&] { return v->web && v->committed_url.find(path) != std::wstring::npos && !v->loading; }, 60000))
      return false;
    std::lock_guard<std::mutex> lock(g_asked_mutex);
    return g_asked.find("site=1") != std::string::npos;
  };
  auto asked_none = [] {
    std::lock_guard<std::mutex> lock(g_asked_mutex);
    g_asked.clear();
  };
  auto there_now = [&](const char *name) {
    std::string m = cookie_answer(ask(pu), 60000);
    return is_ok(m) && !cookie_entry(m, name).empty();
  };
  CHECK(cookie_answer(write(races ? "new" : "old")).find("\"written\":1") != std::string::npos);
  View *v = open(part, true), *a = NULL, *b = NULL, *c = NULL;
  if (!v) return;
  leave(v);

  HANDLE holder = NULL;
  auto hold = [&] {
    static int n = 0;
    std::string event = "invar-kept-hold-" + tag + "-" + std::to_string(++n);
    holder = run_beside("--kept-hold=" + part_said() + " " + hex, event);
  };

  if (!races) {
    // 1. Past the limit: what is asked of the cookies fails, said; another partition is not held up by it.
    U16Arg one("[" + cookie("next") + "]");
    CHECK(cookie_answer(mb_host_browser_set_cookies_async(bu.ptr(), 1, 0, one.ptr())).find("\"written\":1") !=
          std::string::npos);
    v = open(part, true);
    View *w = open(part, true);
    if (!v || !w) return;
    DWORD pid = browser_pid(v);
    CHECK(pid && pid == browser_pid(w));
    hold();
    kept_left_ms = 120000;  // (reached when the test says)
    end_browser_process(v->web.Get());
    int32_t asked = ask(pu), wrote = write("late"), gone = remove("old");
    std::string there = cookie_answer(ask(bu));
    CHECK(is_ok(there) && !cookie_entry(there, "next").empty());
    CHECK(download_wait([&] { return v->browser_ended && w->browser_ended; }, 10000));
    mb_host_view_close(v->vid);
    mb_host_view_close(w->vid);
    a = begin("first"), b = begin("b"), c = begin("c");
    CHECK(a && b && c);
    if (!a || !b || !c) return;
    pump_for(300);
    CHECK(!a->web && !a->creating && !a->failed && a->loading && a->error.empty());
    std::string early;
    CHECK(kept_procs.count(hex) && kept_procs[hex].timer && !kept_procs[hex].late &&
          !wait_for_msg("\"id\":" + std::to_string(asked), 0, early));
    SetTimer(NULL, kept_procs[hex].timer, 100, kept_late_proc);
    for (int32_t id : {asked, wrote, gone}) {
      std::string m = cookie_answer(id, 5000);
      CHECK(!is_ok(m) && m.find("\"ok\":false") != std::string::npos && m.find("browser process") != std::string::npos);
    }
    ULONGLONG t0 = GetTickCount64();
    CHECK(!is_ok(cookie_answer(ask(pu))) && GetTickCount64() - t0 < 1000);  // (and at once from then on)
    // The views say so, and wait on: not failed, the address asked for last kept, a closed one let go of.
    CHECK(!wcscmp(browser_error_kind_name(a->error_kind), L"browser_exited") && !a->error.empty() && !a->failed && !a->loading &&
          !a->web && !b->failed && b->error_kind == 4);
    U16Arg second(url + "second");
    mb_host_view_site_load(a->vid, second.ptr());
    CHECK(a->error_kind == 4 && !a->loading);
    int32_t closed = c->vid;
    mb_host_view_close(closed);
    // They gone: opened by itself, at the last address, its cookies with it.
    {
      std::lock_guard<std::mutex> lock(g_asked_mutex);
      g_asked.clear();
    }
    mb_host_view_close(b->vid);
    static int made_as = -1;  // (as its web view is made, before its page says anything: loading again, the error gone)
    win_test_on_made = [](int vid) {
      View *o = find(vid);
      made_as = o && o->error.empty() && o->error_kind == 0 && o->loading;
    };
    end_beside(holder);
    CHECK(download_wait([&] { return a->web && a->committed_url.find(L"/second") != std::wstring::npos; }, 30000));
    win_test_on_made = NULL;
    CHECK(made_as == 1);
    CHECK(a->error.empty() && a->error_kind == 0 && !a->failed && !find(closed));
    {
      std::lock_guard<std::mutex> lock(g_asked_mutex);
      CHECK(!g_asked.compare(0, 12, "GET /second ") && g_asked.find("site=1") != std::string::npos);
    }
    std::string now = cookie_answer(ask(pu));
    CHECK(is_ok(now) && !cookie_entry(now, "old").empty() && cookie_entry(now, "late").empty());
    kept_left_ms = 60000;

    if (!a->web) return;

    // 2. Within it: waited for, and what is told as done is there in the process after. Its browser process ended again.
    end_browser_process(a->web.Get());
    std::string m = cookie_answer(write("new"));
    CHECK(m.find("\"written\":1") != std::string::npos);
    CHECK(download_wait([&] { return a->browser_ended; }, 10000));
    mb_host_view_close(a->vid);
    if (!(v = open(part, true))) return;
    leave(v);
    if (!(v = open(part, true))) return;
    end_browser_process(v->web.Get());
    m = cookie_answer(remove("old"));
    CHECK(m.find("\"status\":\"deleted\"") != std::string::npos);
    CHECK(download_wait([&] { return v->browser_ended; }, 10000));
    mb_host_view_close(v->vid);
    if (!(v = open(part, true))) return;
    leave(v);
    // (let go of just as it is asked who has it, its browser process running still: that one's end waited for, not opened in
    // it. Its process is this one's for the test, which does not end: past what is waited for that)
    {
      KeptProc &p = kept_procs[hex];
      CHECK(!p.h && !p.left);
      p.pid = GetCurrentProcessId();
      p.h = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, p.pid);
      hold();
      CHECK(kept_holders(hex).size() == 1);
      static HANDLE *held_by;
      held_by = &holder;
      kept_exit_ms = 100;
      win_test_on_holders = [] {
        win_test_on_holders = NULL;
        end_beside(*held_by);
      };
      CHECK(kept_left(hex) == KEPT_LEFT && !holder);
      win_test_on_holders = NULL;
      CHECK(download_wait([&] { return !kept_procs.count(hex); }, 10000));
    }
    now = cookie_answer(ask(pu));
    CHECK(is_ok(now) && !cookie_entry(now, "new").empty() && cookie_entry(now, "old").empty());

    // 3. Closed and opened again at once, nothing ended: a page, a write and a query.
    if (!(v = open(part, true))) return;
    // (each asked for once the browser process before is gone, not only the file let go of)
    kept_exit_ms = 60000;
    static HANDLE before;
    static int gone_first;
    for (int i = 0; i < 3; i++) {
      asked_none();
      before = OpenProcess(SYNCHRONIZE, FALSE, browser_pid(v));
      gone_first = -1;
      win_test_on_ctrl_req = [](int) { gone_first = WaitForSingleObject(before, 0) == WAIT_OBJECT_0; };
      mb_host_view_close(v->vid);
      v = begin("again" + std::to_string(i));
      CHECK(signed_in(v, L"/again"));
      win_test_on_ctrl_req = NULL;
      CHECK(before && gone_first == 1);
      if (before) CloseHandle(before);
    }
    mb_host_view_close(v->vid);
    CHECK(cookie_answer(write("quick"), 60000).find("\"written\":1") != std::string::npos);
    if (!(v = open(part, true))) return;
    leave(v);
    // (and a page asked for as a query's own web view is being made: two of one browser process, neither refused)
    asked = ask(pu);
    asked_none();
    CHECK(download_wait([&] { return kept_cookie_ops_active[hex] == 1; }, 10000));
    v = begin("both");
    CHECK(v && v->creating);
    now = cookie_answer(asked, 60000);
    CHECK(is_ok(now) && !cookie_entry(now, "quick").empty());
    CHECK(signed_in(v, L"/both") && !v->failed);
    leave(v);
    if (!(v = open(part, true))) return;
    mb_host_view_close(v->vid);
    CHECK(there_now("new"));
    mb_host_browser_drop_partition(bu.ptr());
    return;
  }

  // 4. Opened again before WebView2 tells that the browser process ended: its last view closed; and with another open
  // still, so that the new one is asked for as one more of the ended process (as is one of its end not to be seen yet).
  if (!(v = open(part, true))) return;
  DWORD pid = browser_pid(v);
  hold();
  end_browser_process(v->web.Get());
  asked_none();
  mb_host_view_close(v->vid);
  a = begin("untold");
  pump_for(300);
  CHECK(a && !a->web && !a->creating);
  end_beside(holder);
  CHECK(signed_in(a, L"/untold"));
  pid = browser_pid(a);
  hold();
  end_browser_process(a->web.Get());
  asked_none();
  CHECK(kept_procs.count(hex) && kept_procs[hex].h);
  CloseHandle(kept_procs[hex].h);
  kept_procs[hex].h = OpenProcess(SYNCHRONIZE, FALSE, GetCurrentProcessId());
  b = begin("astray");
  CHECK(b && b->creating);
  CHECK(download_wait([&] { return !b->creating; }, 30000));
  CHECK(!b->web && !b->failed && kept_procs.count(hex) && kept_procs[hex].left);
  mb_host_view_close(a->vid);
  end_beside(holder);
  CHECK(signed_in(b, L"/astray"));
  leave(b);
  // (and a query's own web view, the browser process it was to be in another's by now: answered by the one opened after,
  // once the cookies were let go of)
  kept_freed.erase(hex);
  kept_shared[hex] = GetCurrentProcessId();
  CHECK(there_now("new") && !kept_shared.count(hex) && kept_freed.count(hex));

  // (two asked for with none known: the first made, its browser process ended and waited for, a third view waiting by the time
  // the second is made, in a browser process that began while the cookies were held; within the limit, then past it)
  static HANDLE first;
  static UINT_PTR limit_timer;
  static std::string ended_hex;
  static int first_vid;
  for (bool late : {false, true}) {
    if (!(v = open(part, true))) return;
    pid = browser_pid(v);
    hold();
    first = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, pid);
    CHECK(first != NULL);
    if (!first) return;
    CHECK(!kept_proc_take(hex).left);  // (none known, as the second is asked for)
    ended_hex = hex;
    first_vid = v->vid;
    limit_timer = 0;
    win_test_on_ctrl_req = [](int) {
      win_test_on_ctrl_req = NULL;
      DWORD now = 0;
      View *o = find(first_vid);
      CHECK(o && !kept_made(ended_hex, o->web.Get(), &now) && now && kept_procs.count(ended_hex));  // (the first is made)
      TerminateProcess(first, 9);
      WaitForSingleObject(first, 30000);
      kept_proc_ended(ended_hex, now);
      limit_timer = kept_procs[ended_hex].timer;
    };
    asked_none();
    b = begin("second");
    CHECK(b && b->creating && limit_timer && kept_procs[hex].left);
    c = begin("third");
    CHECK(c && !c->creating && !c->web);
    if (!b || !c) return;
    auto wait_was = kept_procs[hex].left;
    if (late) kept_late_proc(NULL, WM_TIMER, limit_timer, 0);
    CHECK(download_wait([&] { return !b->creating; }, 30000));
    // (closed, the wait gone on with, its limit where it was; both views wait)
    CHECK(!b->web && !b->failed && !c->web && !c->creating && !c->failed && kept_procs.count(hex) && kept_procs[hex].left &&
          kept_procs[hex].left != wait_was && kept_procs[hex].left->proc && kept_procs[hex].pid == pid && kept_procs[hex].late == late &&
          kept_procs[hex].timer == (late ? 0 : limit_timer) && b->loading == !late && (b->error_kind == 4) == late);
    mb_host_view_close(v->vid);
    end_beside(holder);
    CHECK(signed_in(b, L"/second") && signed_in(c, L"/third") && b->error.empty() && c->error.empty());
    CloseHandle(first);
    mb_host_view_close(c->vid);
    leave(b);
  }
  // (and one made with none known, in a browser process that began before the cookies were let go of)
  static int asks;
  asks = 0;
  win_test_on_ctrl_req = [](int) {
    if (++asks > 1) return;
    FILETIME t;
    GetSystemTimeAsFileTime(&t);
    kept_freed[ended_hex] = {1, ((ULONGLONG)t.dwHighDateTime << 32 | t.dwLowDateTime) + 600000000ull};
  };
  asked_none();
  b = begin("early");
  CHECK(signed_in(b, L"/early") && asks == 2);
  win_test_on_ctrl_req = NULL;
  leave(b);

  // 5. Open in another run of this app: not waited for, its browser process shared; that run ended and this one's web view
  // closed, waited for.
  if (!(v = open(part, true))) return;
  leave(v);
  {
    HANDLE run = run_beside("--kept-run=" + part_said() + " " + part + " " + url, "invar-kept-run-" + tag);
    CHECK(kept_holders(hex).size() == 1 && kept_left(hex) == KEPT_FREE);
    asked_none();
    a = begin("shared");
    CHECK(signed_in(a, L"/shared") && there_now("new") && kept_holders(hex).size() == 1);
    end_beside(run);
    asked_none();
    mb_host_view_close(a->vid);
    a = begin("alone");
    CHECK(signed_in(a, L"/alone") && there_now("new"));
    leave(a);
  }

  // 6. Dropped while it is waited for: what was asked is told at once, a view waiting fails as one dropped does.
  if (!(v = open(part, true))) return;
  pid = browser_pid(v);
  hold();
  end_browser_process(v->web.Get());
  int32_t asked = ask(pu);
  CHECK(download_wait([&] { return v->browser_ended; }, 10000));
  mb_host_view_close(v->vid);
  a = begin("");
  pump_for(100);
  ULONGLONG t0 = GetTickCount64();
  mb_host_browser_drop_partition(pu.ptr());
  std::string m = cookie_answer(asked);
  CHECK(!is_ok(m) && m.find("dropped") != std::string::npos && GetTickCount64() - t0 < 5000);
  end_beside(holder);
  CHECK(a && download_wait([&] { return a->failed; }, 30000));
  if (a) mb_host_view_close(a->vid);
}

static void live_unsaid_and_ended(const std::string &tag, const std::string &url, const LiveOpen &open) {
  std::string exp = std::to_string((long long)win_cookie_now_unix_sec() + 30 * 86400);
  std::string batch =
      "[{\"i\":0,\"name\":\"un\",\"value\":\"V=1 \\\"q\\\"\",\"domain\":\"example.com\",\"path\":\"/p\",\"hostOnly\":false,"
      "\"secure\":true,\"httpOnly\":true,\"expires\":" + exp + ",\"sameSite\":\"unspecified\"},"
      "{\"i\":1,\"name\":\"unsess\",\"value\":\"s\",\"domain\":\"example.com\",\"path\":\"/\",\"hostOnly\":true,"
      "\"secure\":false,\"httpOnly\":false,\"expires\":0,\"sameSite\":\"unspecified\"},"
      "{\"i\":2,\"name\":\"lax\",\"value\":\"l\",\"domain\":\"example.com\",\"path\":\"/\",\"hostOnly\":true,"
      "\"secure\":false,\"httpOnly\":false,\"expires\":" + exp + ",\"sameSite\":\"lax\"},"
      "{\"i\":3,\"name\":\"strict\",\"value\":\"t\",\"domain\":\"example.com\",\"path\":\"/\",\"hostOnly\":true,"
      "\"secure\":false,\"httpOnly\":false,\"expires\":" + exp + ",\"sameSite\":\"strict\"}]";
  for (int kept = 0; kept < 2; kept++) {
    std::string part = (kept ? "win-unsaid-kept-" : "win-unsaid-") + tag;
    U16Arg pu(part), bu(batch), url_u(std::string("https://example.com/p")), site_u(url);
    // (a partition of this run alone, nothing in it: not dropped first, a kept one is refused until it is deleted)
    // 0. With nothing there: nothing found, no store made. What was kept to be written later, deleted: not written then.
    {
      U16Arg one(std::string("[{\"name\":\"seed\",\"value\":\"1\",\"domain\":\"example.com\",\"path\":\"/\"}]"));
      std::string none = cookie_answer(mb_host_browser_delete_cookies(pu.ptr(), kept, one.ptr()));
      CHECK(none.find("\"status\":\"not_found\"") != std::string::npos);
      if (kept) CHECK(GetFileAttributesW(kept_dir(part).c_str()) == INVALID_FILE_ATTRIBUTES);
      CHECK(mb_host_browser_set_cookies(pu.ptr(), kept, one.ptr()));
      none = cookie_answer(mb_host_browser_delete_cookies(pu.ptr(), kept, one.ptr()));
      CHECK(none.find("\"status\":\"deleted\"") != std::string::npos);
      CHECK(!win_cookie_store.has_pending(kept != 0, part) && !win_cookie_store.has_uncommitted(kept != 0, part));
      CHECK(cookie_answer(mb_host_browser_get_cookies(pu.ptr(), kept)).find("\"cookies\":[]") != std::string::npos);
    }
    // 1. With no view open: every field kept, the SameSite not said told as such, whole store and by address.
    g_posted_system.clear();
    std::string m = cookie_answer(mb_host_browser_set_cookies_async(pu.ptr(), kept, 0, bu.ptr()));
    CHECK(m.find("\"written\":4") != std::string::npos);
    printf("  written with no view open (kept=%d): %s\n", kept, m.substr(0, 200).c_str());
    std::string all = cookie_answer(mb_host_browser_get_cookies(pu.ptr(), kept));
    std::string at = cookie_answer(mb_host_browser_get_cookies_for_url(pu.ptr(), kept, url_u.ptr()));
    for (const std::string *a : {&all, &at}) {
      CHECK(entry_has(*a, "un", "\"sameSite\":\"unspecified\"") && entry_has(*a, "un", "\"domain\":\".example.com\"") &&
            entry_has(*a, "un", "\"path\":\"/p\"") && entry_has(*a, "un", "\"hostOnly\":false") &&
            entry_has(*a, "un", "\"secure\":true") && entry_has(*a, "un", "\"httpOnly\":true") &&
            entry_has(*a, "un", ("\"expires\":" + exp).c_str()));
      CHECK(entry_has(*a, "lax", "\"sameSite\":\"lax\"") && entry_has(*a, "strict", "\"sameSite\":\"strict\""));
      CHECK(entry_has(*a, "unsess", "\"sameSite\":\"unspecified\"") && entry_has(*a, "unsess", "\"hostOnly\":true") &&
            entry_has(*a, "unsess", "\"expires\":0") && entry_has(*a, "unsess", "\"secure\":false"));
    }
    CHECK(entry_has(at, "un", "\"value\":\"V=1 \\\"q\\\"\""));

    View *v = open(part, kept != 0);
    if (!v) continue;
    // 2. A site's own, set with none said: told so, and as said where it was.
    std::string site = cookie_answer(mb_host_browser_get_cookies_for_url(pu.ptr(), kept, site_u.ptr()));
    CHECK(entry_has(site, "site", "\"sameSite\":\"unspecified\"") && entry_has(site, "sitelax", "\"sameSite\":\"lax\""));
    // 3. The engine's own word for them, and one of each beside the other in a site's partition: each told as it is.
    devtools_now(v->web.Get(), L"Network.setCookie",
                 L"{\"name\":\"twin\",\"value\":\"a\",\"domain\":\"example.com\",\"path\":\"/\",\"secure\":true,"
                 L"\"sameSite\":\"Lax\",\"partitionKey\":{\"topLevelSite\":\"https://top.example\","
                 L"\"hasCrossSiteAncestor\":true}}");
    devtools_now(v->web.Get(), L"Network.setCookie",
                 L"{\"name\":\"twin\",\"value\":\"b\",\"domain\":\"example.com\",\"path\":\"/\",\"secure\":true}");
    std::string raw = devtools_now(v->web.Get(), L"Network.getAllCookies", L"{}");
    size_t un_at = raw.find("\"name\":\"un\"");
    CHECK(un_at != std::string::npos &&
          raw.substr(un_at, raw.find('}', un_at) - un_at).find("sameSite") == std::string::npos);
    std::string twins = cookie_answer(mb_host_browser_get_cookies(pu.ptr(), kept));
    CHECK(count_of(twins, "\"name\":\"twin\"") == 2 && count_of(twins, kTopKey) == 1);
    for (size_t at = twins.find("{\"name\":\"twin\""); at != std::string::npos; at = twins.find("{\"name\":\"twin\"", at + 1)) {
      std::string e = twins.substr(at, twins.find('}', at) - at);
      bool in = e.find("\"partitionKey\"") != std::string::npos;
      CHECK(e.find(in ? "\"sameSite\":\"lax\"" : "\"sameSite\":\"unspecified\"") != std::string::npos);
    }
    live_cookie_delete(v, pu, kept);
    // 4. One cookie written by either way in turn, in one batch and in two: the last write is what stays.
    std::string turns = "[";
    for (int i = 0; i < 41; i++)
      turns += std::string(i ? "," : "") + "{\"i\":" + std::to_string(i) + ",\"name\":\"turn\",\"value\":\"" +
               std::to_string(i) + "\",\"domain\":\"example.com\",\"path\":\"/\",\"hostOnly\":true,\"secure\":false,"
               "\"httpOnly\":false,\"expires\":0,\"sameSite\":\"" + (i % 2 ? "lax" : "unspecified") + "\"}";
    U16Arg turns_u(turns + "]"), last_u(std::string(
        "[{\"i\":0,\"name\":\"turn\",\"value\":\"end\",\"domain\":\"example.com\",\"path\":\"/\",\"hostOnly\":true,"
        "\"secure\":false,\"httpOnly\":false,\"expires\":0,\"sameSite\":\"lax\"}]"));
    m = cookie_answer(mb_host_browser_set_cookies_async(pu.ptr(), kept, 0, turns_u.ptr()));
    CHECK(m.find("\"written\":41") != std::string::npos);
    std::string t = cookie_answer(mb_host_browser_get_cookies_for_url(pu.ptr(), kept, url_u.ptr()));
    CHECK(entry_has(t, "turn", "\"value\":\"40\"") && entry_has(t, "turn", "\"sameSite\":\"unspecified\""));
    cookie_answer(mb_host_browser_set_cookies_async(pu.ptr(), kept, 0, turns_u.ptr()));
    cookie_answer(mb_host_browser_set_cookies_async(pu.ptr(), kept, 0, last_u.ptr()));
    t = cookie_answer(mb_host_browser_get_cookies_for_url(pu.ptr(), kept, url_u.ptr()));
    CHECK(entry_has(t, "turn", "\"value\":\"end\"") && entry_has(t, "turn", "\"sameSite\":\"lax\""));

    // 5. The browser process ended, its view still open: the partition is asked again, of a new one. A kept one's
    // cookies are read back from the device; the others are gone with it.
    if (kept) {
      // (what it holds is put on the device as its browser process leaves: that waited for)
      UINT32 pid = 0;
      v->web->get_BrowserProcessId(&pid);
      HANDLE left = OpenProcess(SYNCHRONIZE, FALSE, pid);
      mb_host_view_close(v->vid);
      CHECK(left && download_wait([&] { return WaitForSingleObject(left, 0) == WAIT_OBJECT_0; }, 15000));
      if (left) CloseHandle(left);
      v = open(part, true);
      if (!v) continue;
    }
    end_browser_process(v->web.Get());
    ULONGLONG t1 = GetTickCount64();
    std::string over = cookie_answer(mb_host_browser_get_cookies(pu.ptr(), kept));
    printf("  asked over after the browser process ended (kept=%d): %llu ms %s\n", kept, GetTickCount64() - t1,
           over.substr(0, 90).c_str());
    CHECK(over.find("\"ok\":true") != std::string::npos);
    if (kept)
      CHECK(entry_has(over, "un", "\"sameSite\":\"unspecified\"") && entry_has(over, "lax", "\"sameSite\":\"lax\""));
    else
      CHECK(over.find("\"cookies\":[]") != std::string::npos);
    CHECK(download_wait([&] { return v->browser_ended; }, 10000));
    // (and with it told: the same)
    std::string told = cookie_answer(mb_host_browser_get_cookies(pu.ptr(), kept));
    CHECK(told.find("\"ok\":true") != std::string::npos && (!kept || !cookie_entry(told, "un").empty()));
    mb_host_view_close(v->vid);

    // 6. Ended while it is asked, never answered: a query is asked over, a write told as failed, neither holding up
    // what is asked after it.
    v = open(part, kept != 0);
    if (!v) continue;
    int32_t q = mb_host_browser_get_cookies(pu.ptr(), kept);
    win_cookie_pump_queue(MbWinCookieStore::key_of(kept != 0, part));  // (asked now)
    end_browser_process(v->web.Get());
    std::string again = cookie_answer(q);
    CHECK(again.find("\"ok\":true") != std::string::npos);
    mb_host_view_close(v->vid);
    v = open(part, kept != 0);
    if (!v) continue;
    int32_t w = mb_host_browser_set_cookies_async(pu.ptr(), kept, 0, bu.ptr());
    win_cookie_pump_queue(MbWinCookieStore::key_of(kept != 0, part));
    end_browser_process(kept ? v->web.Get() : win_ephemeral_anchors[part].web.Get());
    std::string failed = cookie_answer(w);
    CHECK(failed.find("\"ok\":false") != std::string::npos && failed.find("browser process ended") != std::string::npos);
    CHECK(cookie_answer(mb_host_browser_get_cookies(pu.ptr(), kept)).find("\"ok\":true") != std::string::npos);
    CHECK(cookie_answer(mb_host_browser_set_cookies_async(pu.ptr(), kept, 0, bu.ptr())).find("\"written\":4") !=
          std::string::npos);

    // 7. No browser process to be had any more: an error that says what happened, never an empty list.
    if (!kept) {
      win_cookie_drop_ephemeral_anchor(part);
      v->browser_ended = true;
      int was = env_state;
      env_state = -1;
      std::string none = cookie_answer(mb_host_browser_get_cookies(pu.ptr(), 0));
      env_state = was;
      CHECK(none.find("\"ok\":false") != std::string::npos && none.find("browser process ended") != std::string::npos);
    }
    mb_host_view_close(v->vid);
    mb_host_browser_drop_partition(pu.ptr());
  }
}
static void check_answer_each_favicon(void) {
  WSADATA wsa;
  bool wsa_ok = WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
  CHECK(wsa_ok);
  if (!wsa_ok) return;
  SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in la = {};
  la.sin_family = AF_INET;
  la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int la_len = (int)sizeof la;
  bool listening = ls != INVALID_SOCKET && bind(ls, (sockaddr *)&la, sizeof la) == 0 && listen(ls, 8) == 0 &&
                   getsockname(ls, (sockaddr *)&la, &la_len) == 0;
  CHECK(listening);
  if (listening) {
    std::thread server([ls] { answer_each(ls, kLiveSiteSaid); });
    auto ask = [&](const char *req) -> std::string {
      SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
      CHECK(s != INVALID_SOCKET);
      if (s == INVALID_SOCKET) return "";
      DWORD ms = 5000;
      setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
      bool connected = connect(s, (sockaddr *)&la, sizeof la) == 0;
      CHECK(connected);
      if (!connected) {
        closesocket(s);
        return "";
      }
      int rlen = (int)strlen(req);
      CHECK(send(s, req, rlen, 0) == rlen);
      std::string resp;
      char buf[1024];
      for (;;) {
        int n = recv(s, buf, (int)sizeof buf, 0);
        if (n <= 0) break;
        resp.append(buf, n);
      }
      closesocket(s);
      return resp;
    };
    {
      std::lock_guard<std::mutex> lock(g_asked_mutex);
      g_asked = "KEEP";
    }
    std::string fav = ask("GET /favicon.ico HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    if (fav.find("HTTP/1.1 404 Not Found") == std::string::npos || fav.find("Set-Cookie") != std::string::npos) {
      printf("  answer_each favicon unexpected: [%s]\n", fav.c_str());
    }
    CHECK(fav.find("HTTP/1.1 404 Not Found") != std::string::npos);
    CHECK(fav.find("Set-Cookie") == std::string::npos);
    {
      std::lock_guard<std::mutex> lock(g_asked_mutex);
      CHECK(g_asked == "KEEP");
    }
    std::string root = ask("GET / HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n");
    if (root.find("HTTP/1.1 200 OK") == std::string::npos ||
        root.find("Set-Cookie: sitelax=1") == std::string::npos) {
      printf("  answer_each root unexpected: [%s]\n", root.c_str());
    }
    CHECK(root.find("HTTP/1.1 200 OK") != std::string::npos);
    CHECK(root.find("Set-Cookie: sitelax=1") != std::string::npos);
    {
      std::lock_guard<std::mutex> lock(g_asked_mutex);
      CHECK(!g_asked.compare(0, 6, "GET / "));
      g_asked.clear();
    }
    closesocket(ls);
    server.join();
  } else if (ls != INVALID_SOCKET) {
    closesocket(ls);
  }
  WSACleanup();
}

static void test_live_cookie_unsaid_and_ended(void) {
  check_answer_each_favicon();
  live_with_site("SameSite left unsaid, browser process ended", live_unsaid_and_ended);
}
static void test_live_kept_left(void) {
  live_with_site("kept partition, its cookies held",
                 [](const std::string &tag, const std::string &url, const LiveOpen &open) {
                   live_kept_left(tag, url, open, false);
                 });
}
static void test_live_kept_left_races(void) {
  live_with_site("kept partition, its browser process another's",
                 [](const std::string &tag, const std::string &url, const LiveOpen &open) {
                   live_kept_left("races-" + tag, url, open, true);
                 });
}

// A window out of sight made ready to be shown (mb_views_prepare): its page told it shows and drawn, drawn anew once it
// has gone to another, not waited for once its browser process has ended, and out of sight again when told so.
static void test_live_prepared(void) {
  if (!env) return;
  printf("win_views_cookie_test: running live pages made ready to be shown...\n");
  ULONGLONG t0 = GetTickCount64();
  WSADATA wsa;
  CHECK(WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
  SOCKET ls = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in la = {};
  la.sin_family = AF_INET;
  la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int la_len = (int)sizeof la;
  CHECK(bind(ls, (sockaddr *)&la, sizeof la) == 0 && listen(ls, 16) == 0 &&
        getsockname(ls, (sockaddr *)&la, &la_len) == 0);
  static const char kRedPage[] =
      "HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: 29\r\nConnection: close\r\n\r\n"
      "<body style='background:red'>";
  std::thread server([ls] { answer_each(ls, kRedPage); });
  std::string url = "http://127.0.0.1:" + std::to_string(ntohs(la.sin_port)) + "/";
  FakeDComp dcomp;
  FakeVisual root;
  HWND hw = win_cookie_create_hidden_hwnd();
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  g_stub_hwnds[0] = hw;
  g_stub_wid = 0;
  mb_views_window_visible(0, 0);
  U16Arg u(url + "\n{\"partition\":\"win-prepared-" + std::to_string((unsigned)GetCurrentProcessId()) + "\"}");
  View *v = find(mb_host_view_open(5, u.ptr()));
  CHECK(v != NULL);
  if (v) {
    mb_host_view_place(v->vid, 0, 0, 200, 200, 0, 0, 200, 200, 0, 0, 0, 0, 1);
    CHECK(download_wait([&] { return v->web && v->loaded && !v->loading; }, 30000));
    CHECK(!v->is_visible);
    auto said_visible = [&] { return devtools_now(v->web.Get(), L"Runtime.evaluate",
                                                  L"{\"expression\":\"document.visibilityState\"}"); };
    CHECK(said_visible().find("hidden") != std::string::npos);
    // asked: drawn, and the app told so
    int looks = g_prepared_looks;
    mb_views_prepare(0, 1);
    CHECK(v->is_visible);
    CHECK(!mb_views_prepared(0));
    CHECK(download_wait([&] { return mb_views_prepared(0) == 1; }, 5000));
    CHECK(g_prepared_looks > looks);
    CHECK(said_visible().find("visible") != std::string::npos);
    // another size: still ready, nothing of it hidden meanwhile
    mb_host_view_place(v->vid, 0, 0, 300, 260, 0, 0, 300, 260, 0, 0, 0, 0, 1);
    mb_views_window_visible(0, 0);
    CHECK(v->is_visible && mb_views_prepared(0) == 1);
    // another page: not ready till that one has drawn
    v->web->Navigate(uri_wide(url + "two").c_str());
    CHECK(download_wait([&] { return mb_views_prepared(0) == 0; }, 5000));
    CHECK(download_wait([&] { return !v->loading && mb_views_prepared(0) == 1; }, 10000));
    // put back: out of sight again; asked again: drawn anew
    mb_views_prepare(0, 0);
    CHECK(!v->is_visible);
    mb_views_prepare(0, 1);
    CHECK(!mb_views_prepared(0));
    CHECK(download_wait([&] { return mb_views_prepared(0) == 1; }, 5000));
    // shown: it stays as it is once that is over
    mb_views_window_visible(0, 1);
    mb_views_prepare(0, 0);
    CHECK(v->is_visible);
    mb_views_window_visible(0, 0);
    CHECK(!v->is_visible);
    // its browser process ended while it is waited for: not waited for any more
    mb_views_prepare(0, 1);
    mb_views_prepared(0);
    end_browser_process(v->web.Get());
    CHECK(download_wait([&] { return v->browser_ended && mb_views_prepared(0) == 1; }, 10000));
    mb_views_prepare(0, 0);
    mb_host_view_close(v->vid);
  }
  mb_views_window_visible(0, 1);
  pump_for(200);
  closesocket(ls);
  server.join();
  WSACleanup();
  g_stub_dcomp = g_stub_under = NULL;
  g_stub_hwnds[0] = NULL;
  DestroyWindow(hw);
  printf("  pages made ready to be shown: %llu ms (failed=%d)\n", GetTickCount64() - t0, g_failed);
}

// A kept partition's cookies with no view of it open, each thing asked as the one before it is told, as an app does: one
// browser process for all of it, so that a session's cookies are there till a view has them, or for as long as is said.
static void test_live_kept_session(void) {
  live_with_site("kept partition's session cookies, no view open", [](const std::string &tag, const std::string &url,
                                                                       const LiveOpen &open) {
    struct Times {
      UINT idle = win_kept_idle_ms, session = win_kept_session_ms;
      ~Times() { win_kept_idle_ms = idle, win_kept_session_ms = session; }
    } times;
    CHECK(win_kept_idle_ms == 10000 && win_kept_session_ms == 60000);
    std::string part = "win-session-" + tag, hex = kept_hex(part);
    U16Arg pu(part), at_u(url);
    // (a session's where it has no end)
    auto cookie = [](const std::string &name, bool ends) {
      return "[{\"name\":\"" + name + "\",\"value\":\"1\",\"domain\":\"127.0.0.1\",\"path\":\"/\",\"hostOnly\":true,\"secure\":false,"
             "\"httpOnly\":false,\"expires\":" +
             (ends ? std::to_string((long long)win_cookie_now_unix_sec() + 86400) : std::string("0")) + ",\"sameSite\":\"lax\"}]";
    };
    auto write = [&](const char *name, bool ends) {
      U16Arg one(cookie(name, ends));
      return cookie_answer(mb_host_browser_set_cookies_async(pu.ptr(), 1, 0, one.ptr())).find("\"written\":1") !=
             std::string::npos;
    };
    auto remove = [&](const char *name) {
      U16Arg one(cookie(name, false));
      return cookie_answer(mb_host_browser_delete_cookies(pu.ptr(), 1, one.ptr())).find("\"status\":\"deleted\"") !=
             std::string::npos;
    };
    auto there = [&](const char *name) {
      std::string m = cookie_answer(mb_host_browser_get_cookies(pu.ptr(), 1));
      CHECK(m.find("\"ok\":true") != std::string::npos);
      return !cookie_entry(m, name).empty();
    };
    auto held = [&] { return win_kept_anchors.count(hex) != 0; };
    auto pid = [&]() -> DWORD { return held() ? win_kept_anchors[hex].pid : 0; };
    auto process = [&] { return OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid()); };
    auto ended = [](HANDLE &h, DWORD ms) {
      bool y = h && download_wait([&] { return WaitForSingleObject(h, 0) == WAIT_OBJECT_0; }, ms);
      if (h) CloseHandle(h);
      h = NULL;
      return y;
    };

    // 1. Written, read back, by address too, one deleted: by one browser process, what is a session's there all along.
    win_kept_idle_ms = 60000;
    CHECK(write("ends", true));
    DWORD first = pid();
    CHECK(first && !win_kept_anchors[hex].session);
    // (by its writing alone, the store not read since; and by an earlier one's)
    CHECK(write("s", false) && win_kept_anchors[hex].session);
    CHECK(write("ends", true) && win_kept_anchors[hex].session);
    CHECK(write("gone", false));
    CHECK(there("s") && there("ends"));
    std::string m = cookie_answer(mb_host_browser_get_cookies_for_url(pu.ptr(), 1, at_u.ptr()));
    CHECK(!cookie_entry(m, "s").empty());
    CHECK(remove("gone") && there("s") && !there("gone"));
    CHECK(pid() == first && win_kept_anchors[hex].session && kept_cookie_ops_active[hex] == 1 && kept_open_hex(hex));
    // (past what it is held for with none of a session's in it)
    win_kept_idle_ms = 100;
    CHECK(there("s"));
    pump_for(600);
    CHECK(pid() == first && there("s"));

    // 2. A view closed before its web view is there takes nothing over; one made does, in the same browser process.
    U16Arg u(url + "\n{\"partition\":\"" + part + "\",\"persistent\":true}");
    View *v = find(mb_host_view_open(5, u.ptr()));
    CHECK(v && !v->web);
    if (v) mb_host_view_close(v->vid);
    pump_for(1000);
    CHECK(pid() == first && there("s"));
    static int held_as = -1;  // (as its web view is made: not let go of before)
    static std::string *made_hex;
    made_hex = &hex;
    win_test_on_ctrl_req = [](int) { held_as = (int)win_kept_anchors.count(*made_hex); };
    v = open(part, true);
    win_test_on_ctrl_req = NULL;
    CHECK(held_as == 1);
    if (!v) return;
    CHECK(browser_pid(v) == first && !held());
    {
      std::lock_guard<std::mutex> lock(g_asked_mutex);
      CHECK(g_asked.find("s=1") != std::string::npos && g_asked.find("ends=1") != std::string::npos);
    }
    CHECK(download_wait([&] { return !kept_cookie_ops_active.count(hex); }, 5000));
    CHECK(there("s") && !held());  // (asked of the view)

    // 3. Its last view closed, a session is over; what is not of one is there. Held on to no longer than is said.
    HANDLE h = OpenProcess(SYNCHRONIZE, FALSE, first);
    mb_host_view_close(v->vid);
    CHECK(ended(h, 30000));
    win_kept_idle_ms = 1000;
    CHECK(there("ends") && !there("s"));
    CHECK(held() && pid() != first);
    h = process();
    CHECK(ended(h, 30000) && !held());
    win_kept_session_ms = 1000;
    CHECK(write("s", false) && held());
    h = process();
    CHECK(ended(h, 30000) && !held());
    win_kept_session_ms = 60000;
    // (and the last of a session's deleted, no longer than any)
    CHECK(write("s", false) && remove("s") && held() && !win_kept_anchors[hex].session);
    h = process();
    CHECK(ended(h, 30000) && !held() && there("ends"));

    // 4. Its browser process ended: let go of, and the next asked of another.
    win_kept_idle_ms = 60000;
    CHECK(write("s", false));
    first = pid();
    h = process();
    CHECK(h && TerminateProcess(h, 9));
    CHECK(write("s2", false));  // (asked before anyone is told of it)
    CHECK(there("ends") && there("s2") && !there("s"));
    CHECK(pid() && pid() != first);
    ended(h, 5000);
    CHECK(write("s", false));
    h = process();
    CHECK(h && TerminateProcess(h, 9));
    CHECK(download_wait([&] { return !held(); }, 10000));
    ended(h, 5000);
    CHECK(write("s", false) && there("s"));

    // 5. Dropped: let go of at once, and the partition deleted from the device.
    std::wstring dir = kept_dir(part);
    CHECK(held() && !path_none(dir));
    mb_host_browser_drop_partition(pu.ptr());
    CHECK(!held());
    CHECK(download_wait([&] { return !kept_deleting.count(hex) && path_none(dir); }, 30000));

    // 6. Another run of the app that ends as soon as it is told: what was written is there.
    std::string quit = "win-session-quit-" + tag, arg;
    for (char c : cookie("ends", true)) arg += c == '"' ? std::string("\\\"") : std::string(1, c);
    HANDLE run = run_beside("--kept-run=" + part_said() + " " + quit + " \"" + arg + "\"", "invar-kept-quit-" + tag);
    end_beside(run);
    U16Arg qu(quit);
    m = cookie_answer(mb_host_browser_get_cookies(qu.ptr(), 1));
    CHECK(m.find("\"ok\":true") != std::string::npos && !cookie_entry(m, "ends").empty());
    mb_host_browser_drop_partition(qu.ptr());
    CHECK(win_kept_anchors.empty() || !win_kept_anchors.count(kept_hex(quit)));
  });
}

// ---- a browser's popups, on WebView2 itself (browser_popup_test.h's steps) ----
typedef SOCKET pt_socket;
#define PT_CHECK CHECK
static void pt_turn(void) {
  drain_calls_and_messages();
  wait_for_ui_event(5);
}
static double pt_now(void) { return GetTickCount64() / 1000.0; }
static void pt_show(int32_t vid, int on) { mb_host_view_place(vid, 0, 0, 160, 120, 0, 0, 160, 120, 0, 0, 0, 0, on); }
static int32_t pt_open(const char *arg) {
  int saved_env_state = env_state;
  env_state = 1;
  int32_t vid = mb_host_view_open(5, U16Arg(std::string(arg)).ptr());
  env_state = saved_env_state;
  View *v = find(vid);
  if (!v) return 0;
  pt_show(vid, 1);
  if (!v->web && !v->creating) make_web(v);
  return vid;
}
static int32_t pt_open_other_window(const char *arg) {
  int old = g_stub_wid;
  g_stub_wid = 1;
  int32_t vid = pt_open(arg);
  g_stub_wid = old;
  View *v = find(vid);
  CHECK(v && v->wid == 1 && mb_app_hwnd_of(v->wid) != mb_app_hwnd_of(old));
  return vid;
}
static void pt_close(int32_t vid) { mb_host_view_close(vid); }
static void pt_tell(int32_t vid, const char *js) { mb_host_view_tell(vid, 1, U16Arg(std::string(js)).ptr()); }
static int pt_said(int32_t vid, const char *what) {
  View *v = find(vid);
  std::wstring w(what, what + strlen(what));
  int n = 0;
  if (v)
    for (const auto &s : v->said) n += s.find(w) != std::wstring::npos;
  return n;
}
static int pt_there(int32_t vid) { return find(vid) != NULL; }
static int pt_muted(int32_t vid) {
  View *v = find(vid);
  ComPtr<ICoreWebView2_8> w8;
  BOOL on = FALSE;
  // (its web view on its way still: what it will be given)
  if (!v || !v->web || !v->user_muted) return v && v->user_muted;
  return SUCCEEDED(v->web.As(&w8)) && SUCCEEDED(w8->get_IsMuted(&on)) && on;
}
static void pt_mute(int32_t vid) { mb_host_view_control(vid, 41, 1); }
static void pt_press(int32_t vid) {
  View *v = find(vid);
  if (!v) return;
  // (in the middle of it, as the window hands a press on)
  double s = scale_now();
  LPARAM at = MAKELPARAM((int)(80 * s), (int)(60 * s) + mb_app_top_inset_px(mb_app_wid()));
  mb_views_input(WM_LBUTTONDOWN, MK_LBUTTON, at);
  mb_views_input(WM_LBUTTONUP, 0, at);
}
static void pt_own_preload(int32_t vid, const char *js) { mb_host_view_tell(vid, 14, U16Arg(std::string(js)).ptr()); }
static void pt_load(int32_t vid, const char *url) { mb_host_view_site_load(vid, U16Arg(std::string(url)).ptr()); }
static void pt_control(int32_t vid, int32_t op, double val) { mb_host_view_control(vid, op, val); }
static void pt_iso(int32_t vid, int op, const char *text) {
  View *v = find(vid);
  if (op == 15 && v && v->is_popup)
    printf("win_views_cookie_test: test_browser_popups view %d before evaluation: context=%d ready=%d waiting=%d failed=%d\n",
           vid, v->iso_context, v->iso_there, v->iso_asked, v->failed);
  mb_host_view_tell(vid, op, U16Arg(std::string(text)).ptr());
}
static int pt_pending(int32_t vid) {
  View *v = find(vid);
  return v ? (int)v->iso_scripts.size() : 0;
}
static int pt_enabled(int32_t vid) {
  View *v = find(vid);
  return v && (v->opts.isolated_bridge || v->opts.isolated_preload);
}
static void pt_drop(const char *partition) { mb_host_browser_drop_partition(U16Arg(std::string(partition)).ptr()); }
#include "browser_popup_test.h"

// A new window replaces the controller's initial contents. Report the order in which
// WebView2 supplies the frame and world, without logging script or message contents.
static void pt_watch_popup(int vid) {
  View *v = find(vid);
  if (!v || !v->is_popup || !wants_isolated(v)) return;
  for (auto &receiver : v->iso_receivers) {
    EventRegistrationToken token = {};
    CHECK(SUCCEEDED(receiver->add_DevToolsProtocolEventReceived(
        Callback<ICoreWebView2DevToolsProtocolEventReceivedEventHandler>(
            [vid](ICoreWebView2 *, ICoreWebView2DevToolsProtocolEventReceivedEventArgs *a) -> HRESULT {
              View *v = find(vid);
              LPWSTR data = NULL;
              if (v && SUCCEEDED(a->get_ParameterObjectAsJson(&data)) && data) {
                std::string json = utf8(data);
                const char *p = json.c_str();
                jv o;
                if (jparse(&p, &o, 0)) {
                  const jv *ctx = jget(&o, "context"), *frame = jget(&o, "frame");
                  if (ctx && !strcmp(jtext(ctx, "name"), "invar-app"))
                    PT_REPORT("view %d world %d, known main frame=%d\n", vid, (int)jnum(ctx, "id", 0),
                              v->iso_frame == jtext(jget(ctx, "auxData"), "frameId"));
                  else if (frame && !jget(frame, "parentId"))
                    PT_REPORT("view %d main frame committed, context=%d\n", vid, v->iso_context);
                  else if (jget(&o, "payload"))
                    PT_REPORT("view %d message from %d, context=%d\n", vid, (int)jnum(&o, "executionContextId", 0), v->iso_context);
                  else if (!ctx && !frame)
                    PT_REPORT("view %d contexts cleared or destroyed, context=%d\n", vid, v->iso_context);
                }
                jv_free(&o);
              }
              CoTaskMemFree(data);
              return S_OK;
            }).Get(), &token)));
  }
}

// A popup of a kept partition made in a browser process that may not have its cookies (kept_made): told of as failed, its
// opener's page given no window, and not opened as a page of its own once they are let go of. Its opener's browser process
// found not to be the one known, then ended for good as the popup is asked for.
static void popup_astray(int port) {
  static std::string hex;
  static HANDLE proc;
  for (bool ends : {false, true}) {
    fprintf(stderr, "browser popup: astray%s\n", ends ? ", its opener's browser process ended" : "");
    int32_t v = pt_app_page(port, ",\"partition\":\"popup-astray\",\"persistent\":true");
    if (!v) return;
    hex = kept_hex(find(v)->partition);
    proc = NULL;
    if (ends) {
      proc = OpenProcess(SYNCHRONIZE | PROCESS_TERMINATE, FALSE, find(v)->browser_pid);
      CHECK(proc != NULL);
      if (!proc) return;
    }
    win_test_on_ctrl_req = [](int) {
      win_test_on_ctrl_req = NULL;
      if (proc) {
        TerminateProcess(proc, 9);
        WaitForSingleObject(proc, 30000);
      } else {
        CHECK(!kept_proc_take(hex).left);
        kept_shared[hex] = GetCurrentProcessId();
      }
    };
    int32_t p = pt_ask(v, "window.w=window.open('/a');say('got '+!!w)").child;
    win_test_on_ctrl_req = NULL;
    PT_WAIT(pt_said(p, "\"popup_failed\":"));
    if (!ends) {
      PT_WAIT(pt_said(v, "got false"));
      CHECK(kept_procs.count(hex) && kept_procs[hex].left);
    }
    pt_close(v);
    // (another of the partition opens once its cookies are let go of; the popup stays as it was)
    v = pt_app_page(port, ",\"partition\":\"popup-astray\",\"persistent\":true");
    View *c = find(p);
    CHECK(c && c->failed && !c->web && !c->creating);
    CHECK(pt_said(p, "\"popup_failed\":") == 1 && pt_said(p, "at 127.0.0.1") == 0);
    pt_close(p);
    if (v) pt_close(v);
    if (proc) CloseHandle(proc);
  }
  pt_drop("popup-astray");
}

static void test_win_web_ensure_com(void) {
  // 1. Fresh thread with no COM initialized: confirm CoGetApartmentType reports CO_E_NOTINITIALIZED,
  //    probe direct CreateCoreWebView2EnvironmentWithOptions, then confirm win_create_env initializes
  //    STA COM and does not return CO_E_NOTINITIALIZED.
  {
    std::thread t([] {
      APTTYPE apt = APTTYPE_CURRENT;
      APTTYPEQUALIFIER qual = APTTYPEQUALIFIER_NONE;
      HRESULT apt_hr = CoGetApartmentType(&apt, &qual);
      CHECK(apt_hr == CO_E_NOTINITIALIZED);

      wchar_t tmp[MAX_PATH + 1] = L"";
      DWORD n = GetTempPathW(MAX_PATH, tmp);
      std::wstring ctrl_dir = (n > 0 && n < MAX_PATH) ? std::wstring(tmp, n) : std::wstring(L".");
      ctrl_dir += L"invar-wv2-com-ctrl-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                  std::to_wstring(GetCurrentThreadId());

      auto pump_until = [](const std::atomic<bool> &done, DWORD timeout_ms) {
        ULONGLONG deadline = GetTickCount64() + timeout_ms;
        while (!done.load() && GetTickCount64() < deadline) {
          MSG msg;
          while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
          }
          if (!done.load()) MsgWaitForMultipleObjects(0, NULL, FALSE, 10, QS_ALLINPUT);
        }
      };

      struct EnvCreateState {
        std::atomic<bool> done{false};
        std::atomic<bool> abandoned{false};
        std::atomic<HRESULT> hr{E_FAIL};
      };
      auto ctrl_st = std::make_shared<EnvCreateState>();
      auto ctrl_cb = Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [ctrl_st](HRESULT r, ICoreWebView2Environment *) -> HRESULT {
            if (ctrl_st->abandoned.load()) return S_OK;
            ctrl_st->hr.store(r);
            ctrl_st->done.store(true);
            return S_OK;
          });
      HRESULT ctrl_hr = CreateCoreWebView2EnvironmentWithOptions(runtime_dir(), ctrl_dir.c_str(), nullptr, ctrl_cb.Get());
      if (SUCCEEDED(ctrl_hr)) pump_until(ctrl_st->done, 15000);
      if (!ctrl_st->done.load()) ctrl_st->abandoned.store(true);
      RemoveDirectoryW(ctrl_dir.c_str());

      // Now call win_create_env with an invalid user-data path so no browser subprocess is needed.
      auto env_st = std::make_shared<EnvCreateState>();
      auto env_cb = Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
          [env_st](HRESULT r, ICoreWebView2Environment *) -> HRESULT {
            if (env_st->abandoned.load()) return S_OK;
            env_st->hr.store(r);
            env_st->done.store(true);
            return S_OK;
          });
      HRESULT env_hr = win_create_env(L"NUL\\invar-no-such-dir", nullptr, env_cb.Get());
      if (SUCCEEDED(env_hr)) {
        pump_until(env_st->done, 15000);
        if (!env_st->done.load()) env_st->abandoned.store(true);
        CHECK(env_st->done.load());
        CHECK(env_st->hr.load() != CO_E_NOTINITIALIZED);
      } else {
        CHECK(env_hr != CO_E_NOTINITIALIZED);
      }

      apt = APTTYPE_CURRENT;
      qual = APTTYPEQUALIFIER_NONE;
      CHECK(CoGetApartmentType(&apt, &qual) == S_OK && apt == APTTYPE_STA);
      CHECK(CoInitializeEx(NULL, COINIT_MULTITHREADED) == RPC_E_CHANGED_MODE);
      printf("win_views_cookie_test: ensure_com uninit apt_hr=0x%08lx ctrl=0x%08lx ctrl_cb=0x%08lx(done=%d) "
             "env=0x%08lx env_cb=0x%08lx(done=%d) apt=%d qual=%d\n",
             (unsigned long)apt_hr, (unsigned long)ctrl_hr, (unsigned long)ctrl_st->hr.load(), ctrl_st->done.load() ? 1 : 0,
             (unsigned long)env_hr, (unsigned long)env_st->hr.load(), env_st->done.load() ? 1 : 0, (int)apt, (int)qual);

      ctrl_cb.Reset();
      env_cb.Reset();
      CoUninitialize();
    });
    t.join();
  }

  // 2. Thread already initialized as STA: win_web_ensure_com must return the extra ref immediately.
  {
    std::thread t([] {
      HRESULT init_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
      CHECK(init_hr == S_OK);
      win_web_ensure_com();
      CoUninitialize();
      HRESULT mta_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
      CHECK(mta_hr == S_OK);
      if (SUCCEEDED(mta_hr)) CoUninitialize();
      printf("win_views_cookie_test: ensure_com sta_refcount init=0x%08lx mta=0x%08lx\n",
             (unsigned long)init_hr, (unsigned long)mta_hr);
    });
    t.join();
  }

  // 3. Thread already initialized as MTA: win_web_ensure_com must not call CoUninitialize.
  {
    std::thread t([] {
      HRESULT init_hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
      CHECK(init_hr == S_OK);
      win_web_ensure_com();
      APTTYPE apt = APTTYPE_CURRENT;
      APTTYPEQUALIFIER qual = APTTYPEQUALIFIER_NONE;
      CHECK(CoGetApartmentType(&apt, &qual) == S_OK && apt == APTTYPE_MTA);
      if (SUCCEEDED(init_hr)) CoUninitialize();
      // Even when the process keeps an implicit MTA alive, dropping our single explicit ref
      // must let this thread switch to STA (S_OK).
      apt = APTTYPE_CURRENT;
      qual = APTTYPEQUALIFIER_NONE;
      HRESULT after_hr = CoGetApartmentType(&apt, &qual);
      HRESULT sta_hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
      CHECK(sta_hr == S_OK);
      if (SUCCEEDED(sta_hr)) CoUninitialize();
      printf("win_views_cookie_test: ensure_com mta_preserved init=0x%08lx after=0x%08lx apt=%d qual=%d sta=0x%08lx\n",
             (unsigned long)init_hr, (unsigned long)after_hr, (int)apt, (int)qual, (unsigned long)sta_hr);
    });
    t.join();
  }
}

static void test_browser_popups(void) {
  CHECK(mb_host_browser_caps() & 32);
  CHECK(mb_host_view_open(5, U16Arg(std::string("https://example.invalid/\n{\"window_open\":1}")).ptr()) == 0);
  if (!env) return;
  FakeDComp dcomp;
  FakeVisual root;
  g_stub_dcomp = &dcomp;
  g_stub_under = static_cast<IDCompositionVisual *>(&root);
  HWND old0 = g_stub_hwnds[0], hw = win_cookie_create_hidden_hwnd();
  int old_wid = g_stub_wid;
  g_stub_hwnds[0] = hw;
  g_stub_wid = 0;
  ShowWindow(hw, SW_SHOWNA);
  mb_views_window_visible(0, 1);
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  SOCKET ls = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  int alen = sizeof addr;
  bool up = ls != INVALID_SOCKET && bind(ls, (sockaddr *)&addr, sizeof addr) == 0 && listen(ls, 16) == 0 &&
            getsockname(ls, (sockaddr *)&addr, &alen) == 0;
  CHECK(up);
  if (up) {
    std::thread server([ls] {
      std::vector<std::thread> each;
      for (SOCKET c; (c = accept(ls, NULL, NULL)) != INVALID_SOCKET;)
        each.emplace_back([c] {
          // (a connection opened ahead and sent nothing on let go of)
          DWORD ms = 5000;
          setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&ms, sizeof ms);
          pt_reply(c);
          shutdown(c, SD_SEND);
          closesocket(c);
        });
      for (auto &t : each) t.join();
    });
    g_popup_app = pt_app;
    pt_run(ntohs(addr.sin_port));
    // Fail the installation of just one view, before its first navigation.
    CHECK(mb_host_browser_caps() & 64);
    int saved_major = runtime_major;
    runtime_major = 0;
    CHECK(!(mb_host_browser_caps() & 64));
    std::string arg = std::string(pt_url(ntohs(addr.sin_port), "127.0.0.1", "/no")) + "\n{\"isolated_bridge\":true}";
    int32_t refused = pt_open(arg.c_str());
    PT_WAIT(find(refused) && find(refused)->failed);
    View *bad = find(refused);
    CHECK(bad && bad->gate.failed && !bad->loading && !bad->there && !bad->error.empty());
    if (bad) pt_close(refused);
    runtime_major = saved_major;
    HWND old1 = g_stub_hwnds[1], other = win_cookie_create_hidden_hwnd();
    CHECK(other && other != hw);
    if (other) {
      FakeVisual side;
      IDCompositionVisual *old_side = g_side_under;
      g_side_under = &side;
      g_stub_hwnds[1] = other;
      ShowWindow(other, SW_SHOWNA);
      mb_views_window_visible(1, 1);
      win_test_on_made = pt_watch_popup;
      pt_isolated_run(ntohs(addr.sin_port));
      win_test_on_made = NULL;
      mb_views_window_visible(1, 0);
      g_stub_hwnds[1] = old1;
      g_side_under = old_side;
      DestroyWindow(other);
    }
    popup_astray(ntohs(addr.sin_port));
    g_popup_app = NULL;
    closesocket(ls);
    server.join();
  }
  WSACleanup();
  drain_calls_and_messages();
  g_stub_hwnds[0] = old0;
  g_stub_wid = old_wid;
  DestroyWindow(hw);
  g_stub_dcomp = g_stub_under = NULL;
}

// Every test, in order, and the parts it runs in: CI runs the parts beside each other (`--part=1` to `--part=5`), and with
// no part said all run in one process. The keys sent to a page go to the window in front, one on the whole desktop: a
// part of their own, which CI runs beside no other test that takes the front (Desktop in scripts/ci-win-run.ps1).
// A test written and not put here would never run: CI fails for it (Test-InvarWinSpecPostCheck there).
#define TEST(name, parts) {#name, name, parts}
static const struct {
  const char *name;
  void (*run)(void);
  const char *parts;  // (NULL: every part)
} kTests[] = {
    TEST(test_download_target, "1"),
    TEST(test_download_decisions, "1"),
    TEST(test_download_late_duplicate_terminal, "1"),
    TEST(test_site_unbridged_urls, "1"),
    TEST(test_com_double_invariants, "1"),
    TEST(test_win_web_ensure_com, "1"),
    TEST(test_cookie_unsaid_doubles, "1"),
    TEST(test_cookie_delete_retry_doubles, "1"),
    TEST(test_native_view_backing, "1"),
    TEST(test_site_media, "1"),
    TEST(test_page_needs_tap_started, "1"),
    TEST(test_cold_start_reentry, "2"),
    TEST(test_live_webview2_e2e, "1"),
    TEST(test_ephemeral_comp_ctrl_and_reverse_order, "1"),
    TEST(test_live_cookies_for_url, "1"),
    TEST(test_live_kept_session, "1"),
    TEST(test_page_needs_tap_ended, "1"),
    TEST(test_browser_focus_fullscreen_error_committed_url, "2"),
    TEST(test_browser_background_playback_mute, "2"),
    TEST(test_page_sound_out_of_sight, "2"),
    TEST(test_reload_past_cache, "2"),
    TEST(test_browser_mute_order_and_parent_handoff, "2"),
    TEST(test_live_secondary_window_webview_place, "2"),
    TEST(test_live_cookie_unsaid_and_ended, "2"),
    TEST(test_live_prepared, "2"),
    TEST(test_live_env, "345"),
    TEST(test_live_kept_left, "4"),
    TEST(test_live_kept_left_races, "4"),
    TEST(test_browser_popups, "5"),
    TEST(test_page_altgr, "3"),
    TEST(test_page_keys, "3"),
    TEST(test_browser_focus_and_its_window, "3"),
    TEST(test_exit_shutdown_subprocesses, "1"),
    // (what is left of a part's tests let go of)
    TEST(test_shutdown_temp_ctrl, NULL),
};
#undef TEST

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);
  SetUnhandledExceptionFilter(crash_filter);
  if (argc >= 2 && strncmp(argv[1], "--exit-shutdown=", 16) == 0) {
    return run_exit_shutdown_child(argv[1] + 16);
  }
  if (argc >= 2 && strcmp(argv[1], "--page-needs-tap") == 0) return run_page_needs_tap_child();
  if (argc == 5 && !strncmp(argv[1], "--kept-run=", 11)) {
    argv[1] += 11;
    return run_kept_child(argv + 1);
  }
  if (argc == 4 && !strncmp(argv[1], "--kept-hold=", 12)) {
    argv[1] += 12;
    return run_kept_holder(argv + 1);
  }
  char part = 0;
  if (argc >= 2) {
    if (strncmp(argv[1], "--part=", 7) || argv[1][7] < '1' || argv[1][7] > '5' || argv[1][8]) {
      fprintf(stderr, "win_views_cookie_test: no such part: %s\n", argv[1]);
      return 2;
    }
    part = argv[1][7];
    g_stub_part = (wchar_t)part;
  }
  HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  CHECK(SUCCEEDED(hr));
  for (const auto &t : kTests) {
    if (part && t.parts && !strchr(t.parts, part)) continue;
    ULONGLONG t0 = GetTickCount64();
    printf("win_views_cookie_test: %s...\n", t.name);
    t.run();
    printf("win_views_cookie_test: %s: %llu ms (failed=%d)\n", t.name, GetTickCount64() - t0, g_failed);
  }
  // Test-only teardown before CoUninitialize() (standalone quit ends via TerminateProcess).
  // Subprocess exit checks above intentionally skip mb_views_shutdown() to verify loader-lock safety.
  CoUninitialize();
  if (g_failed) return 1;
  printf("win_views_cookie_test: ok\n");
  return 0;
}
#endif
