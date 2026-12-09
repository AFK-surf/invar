// Windows WebView2 browser cookie async query, verified persistence, and fail-closed tests.
// Directly includes ../native/win_views.cpp and exercises BOTH:
//   Part 1: Deterministic COM-double tests (legacy sync buffer preservation, post-write GetCookies
//           readback verification downgrade, fail-closed get_cookies enumeration, FIFO queue).
//   Part 2: Live Edge WebView2 Runtime E2E tests (0-tab persistent write/get/hostOnly vs .domain,
//           overlapping skip_existing serialization, 0-side-effect get on nonexistent partition,
//           0-tab ephemeral InPrivate anchor write/get/drop).
#include "../native/win_views.cpp"

#include <atomic>
#include <cassert>

// ---- Minimal host stubs matching win.h / moonbit.h ----
struct PendingAppCall {
  void (*fn)(void *);
  void *arg;
};
static std::deque<PendingAppCall> g_calls;
static std::vector<std::string> g_posted_system;

extern "C" {
mb_callbacks mb_cb = {NULL, NULL, NULL, NULL, NULL};
void mb_host_request_frame(void) {}
int32_t mb_host_window_key(int32_t, int32_t) { return 0; }
int32_t mb_host_mods_held(void) { return 0; }
int32_t mb_host_non_mod_keys_held(void) { return 0; }
void mb_win_log_utf8(const char *, size_t) {}
const wchar_t *mb_win_app_id(void) { return L"invar.win.cookie.test"; }
int mb_app_call(void (*fn)(void *), void *arg) {
  g_calls.push_back(PendingAppCall{fn, arg});
  return 1;
}
void *mb_app_hwnd(void) { return NULL; }
void *mb_app_hwnd_now(void) { return NULL; }
void *mb_app_hwnd_of(int) { return NULL; }
double mb_app_scale(void) { return 1.0; }
int mb_app_wid(void) { return 0; }
void *mb_render_device(void) { return NULL; }
void *mb_render_context(void) { return NULL; }
void *mb_render_dcomp(void) { return NULL; }
void *mb_render_views_visual_of(int) { return NULL; }
void mb_render_commit(void) {}
void mb_render_commit_with_frame(void) {}
void mb_render_commit_soon(void) {}
int mb_stream_layers_here(void) { return 0; }
void mb_stream_attach(int, void *) {}
void mb_stream_placed(int, double, double, double) {}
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

static void drain_calls_and_messages(void) {
  for (int i = 0; i < 64; i++) {
    bool did = false;
    while (!g_calls.empty()) {
      PendingAppCall c = g_calls.front();
      g_calls.pop_front();
      if (c.fn) c.fn(c.arg);
      did = true;
    }
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
      did = true;
    }
    if (!did) break;
  }
}

static bool wait_for_msg(const std::string &needle, DWORD timeout_ms, std::string &out) {
  out.clear();
  ULONGLONG deadline = GetTickCount64() + timeout_ms;
  while (GetTickCount64() < deadline) {
    drain_calls_and_messages();
    for (const auto &s : g_posted_system) {
      if (s.find(needle) != std::string::npos) {
        out = s;
        return true;
      }
    }
    Sleep(10);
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
  HRESULT STDMETHODCALLTYPE DeleteCookiesWithDomainAndPath(LPCWSTR, LPCWSTR, LPCWSTR) override { return S_OK; }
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

  // 6. Persistent drain barrier: a 0-tab persistent op parks while BrowserProcessExited is pending,
  //    resumes cleanly when win_cookie_finish_drain fires, and fails closed immediately if the
  //    partition is dropped while draining.
  {
    std::string p = "win-drain-unit-" + std::to_string((unsigned)GetCurrentProcessId());
    std::string phex = kept_hex(p);
    U16Arg pu(p);
    kept_cookie_draining[phex] = WinCookieDrain{};
    g_posted_system.clear();
    int32_t req1 = mb_host_browser_get_cookies(pu.ptr(), 1);
    CHECK(req1 > 0);
    drain_calls_and_messages();
    CHECK(g_posted_system.empty());
    CHECK(kept_cookie_draining.count(phex) == 1 && kept_cookie_draining[phex].waiter_qkeys.size() == 1);
    win_cookie_finish_drain(phex);
    std::string m1;
    CHECK(wait_for_msg("\"id\":" + std::to_string(req1), 2000, m1) &&
          m1.find("\"ok\":true") != std::string::npos &&
          m1.find("\"cookies\":[]") != std::string::npos);
    CHECK(kept_cookie_draining.count(phex) == 0);

    // Drop partition while draining -> must wake and fail closed immediately.
    kept_cookie_draining[phex] = WinCookieDrain{};
    g_posted_system.clear();
    int32_t req2 = mb_host_browser_get_cookies(pu.ptr(), 1);
    CHECK(req2 > 0);
    drain_calls_and_messages();
    CHECK(g_posted_system.empty());
    mb_host_browser_drop_partition(pu.ptr());
    std::string m2;
    CHECK(wait_for_msg("\"id\":" + std::to_string(req2), 2000, m2) &&
          m2.find("\"ok\":false") != std::string::npos);
    CHECK(kept_cookie_draining.count(phex) == 0);
  }
}

static void test_live_webview2_e2e(void) {
  LPWSTR ver = NULL;
  HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(runtime_dir(), &ver);
  if (FAILED(hr) || !ver || !*ver) {
    const char *req_env = getenv("INVAR_REQUIRE_WEBVIEW2");
    if (req_env && strcmp(req_env, "1") == 0) {
      fprintf(stderr, "win_views_cookie_test: INVAR_REQUIRE_WEBVIEW2=1 but WebView2 runtime is missing!\n");
      g_failed = 1;
    } else {
      printf("win_views_cookie_test: WebView2 runtime not installed on this machine (skipped live E2E)\n");
    }
    if (ver) CoTaskMemFree(ver);
    return;
  }
  wprintf(L"win_views_cookie_test: live WebView2 runtime %ls\n", ver);
  CoTaskMemFree(ver);

  std::string ppart = "win-e2e-persist-" + std::to_string((unsigned)GetCurrentProcessId());
  U16Arg ppu(ppart);
  long long exp_30d = (long long)win_cookie_now_unix_sec() + 30LL * 86400LL;

  // A. 0-tab persistent write: BOTH host-only ("example.com", >400d expiry clamped by Chromium)
  //    and domain (".example.com", 30d expiry) cookies.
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
  bool got_set1 = wait_for_msg("\"id\":" + std::to_string(set1), 20000, m_set1);
  printf("  live set1: %s\n", m_set1.c_str());
  CHECK(got_set1 && m_set1.find("\"ok\":true") != std::string::npos &&
        m_set1.find("\"written\":2") != std::string::npos && m_set1.find("\"failed\":0") != std::string::npos &&
        m_set1.find("SECRET_HOST") == std::string::npos);

  // B. 0-tab persistent query: verify metadata returned without secret values and observe exact hostOnly semantics.
  g_posted_system.clear();
  int32_t get1 = mb_host_browser_get_cookies(ppu.ptr(), 1);
  CHECK(get1 > 0);
  std::string m_get1;
  bool got_get1 = wait_for_msg("\"id\":" + std::to_string(get1), 15000, m_get1);
  printf("  live get1: %s\n", m_get1.c_str());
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
  bool got_r1 = wait_for_msg("\"id\":" + std::to_string(r1), 20000, mr1);
  bool got_r2 = wait_for_msg("\"id\":" + std::to_string(r2), 20000, mr2);
  printf("  live race1: %s\n", mr1.c_str());
  printf("  live race2: %s\n", mr2.c_str());
  CHECK(got_r1 && mr1.find("\"ok\":true") != std::string::npos &&
        mr1.find("\"written\":1") != std::string::npos && mr1.find("\"skipped\":1") != std::string::npos);
  CHECK(got_r2 && mr2.find("\"ok\":true") != std::string::npos &&
        mr2.find("\"written\":0") != std::string::npos && mr2.find("\"skipped\":2") != std::string::npos);

  // C1.5. Serial back-to-back 0-tab persistent ops across 6 rounds (12 close -> BrowserProcessExited
  //       -> reopen cycles): every round's skip_existing=1 MUST skip both existing cookies and every
  //       immediate get MUST observe both "sess" and "pref" (zero transient empty-jar races).
  for (int round = 0; round < 6; round++) {
    g_posted_system.clear();
    int32_t sreq = mb_host_browser_set_cookies_async(ppu.ptr(), 1, 1, race_u.ptr());
    CHECK(sreq > 0);
    std::string ms;
    bool got_s = wait_for_msg("\"id\":" + std::to_string(sreq), 20000, ms);
    if (!got_s || ms.find("\"ok\":true") == std::string::npos ||
        ms.find("\"written\":0") == std::string::npos || ms.find("\"skipped\":2") == std::string::npos) {
      printf("  live serial round %d set FAILED: %s\n", round, ms.c_str());
    }
    CHECK(got_s && ms.find("\"ok\":true") != std::string::npos &&
          ms.find("\"written\":0") != std::string::npos && ms.find("\"skipped\":2") != std::string::npos);

    g_posted_system.clear();
    int32_t greq = mb_host_browser_get_cookies(ppu.ptr(), 1);
    CHECK(greq > 0);
    std::string mg;
    bool got_g = wait_for_msg("\"id\":" + std::to_string(greq), 20000, mg);
    if (!got_g || mg.find("\"ok\":true") == std::string::npos ||
        mg.find("\"sess\"") == std::string::npos || mg.find("\"pref\"") == std::string::npos) {
      printf("  live serial round %d get FAILED: %s\n", round, mg.c_str());
    }
    CHECK(got_g && mg.find("\"ok\":true") != std::string::npos &&
          mg.find("\"sess\"") != std::string::npos && mg.find("\"pref\"") != std::string::npos);
  }
  printf("  live serial 6x2 close-reopen cycles: ok\n");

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
    bool got_dup = wait_for_msg("\"id\":" + std::to_string(dreq), 20000, m_dup);
    printf("  live dup: %s\n", m_dup.c_str());
    CHECK(got_dup && m_dup.find("\"ok\":true") != std::string::npos &&
          m_dup.find("\"written\":2") != std::string::npos && m_dup.find("\"failed\":0") != std::string::npos);
  }

  // D. 0-tab ephemeral InPrivate anchor: write executes real WebView2 setters + readback -> legacy sync
  //    write while only anchor is alive commits immediately (not lost when visible tab opens) ->
  //    get sees BOTH -> drop clears both.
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
  bool got_eset = wait_for_msg("\"id\":" + std::to_string(eset), 20000, m_eset);
  printf("  live eph set: %s\n", m_eset.c_str());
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
  bool got_eget = wait_for_msg("\"id\":" + std::to_string(eget), 15000, m_eget);
  printf("  live eph get: %s\n", m_eget.c_str());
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
    bool got_sget = wait_for_msg("\"id\":" + std::to_string(sget), 15000, m_sget);
    printf("  live eph reopen-seed get: %s\n", m_sget.c_str());
    CHECK(got_sget && m_sget.find("\"ok\":true") != std::string::npos &&
          m_sget.find("\"reopen_only\"") != std::string::npos && m_sget.find("RS1") == std::string::npos);
    mb_host_browser_drop_partition(eps_u.ptr());
  }

  // D2. Open live ephemeral view -> import via browser_set_cookies_async -> close last live view ->
  //     query MUST STILL observe the imported cookie (InPrivate anchor keeps profile alive until drop).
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
    ComPtr<ICoreWebView2Controller> live_ctrl;
    ComPtr<ICoreWebView2> live_web;
    bool created_done = false;
    CHECK(SUCCEEDED(e10->CreateCoreWebView2ControllerWithOptions(
        live_hwnd, opts.Get(),
        Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
            [&live_ctrl, &live_web, &created_done](HRESULT r, ICoreWebView2Controller *c) -> HRESULT {
              if (SUCCEEDED(r) && c) {
                live_ctrl = c;
                c->get_CoreWebView2(&live_web);
              }
              created_done = true;
              return S_OK;
            }).Get())));
    ULONGLONG dl = GetTickCount64() + 15000;
    while (!created_done && GetTickCount64() < dl) {
      drain_calls_and_messages();
      Sleep(10);
    }
    CHECK(created_done && live_ctrl != NULL && live_web != NULL);

    // Register a live ephemeral View in `views` so win_cookie_find_live_view() sees it.
    View *lv = new View();
    lv->vid = 99901;
    lv->kind = 5;
    lv->partition = epart2;
    lv->opts.persistent = 0;
    lv->gen = gen2;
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

    // Close the last visible ephemeral view completely.
    views.erase(lv->vid);
    lv->web.Reset();
    delete lv;
    live_web.Reset();
    live_ctrl->Close();
    live_ctrl.Reset();
    DestroyWindow(live_hwnd);
    drain_calls_and_messages();

    // Query after closing the last tab MUST still see "live_eph"!
    g_posted_system.clear();
    int32_t lget = mb_host_browser_get_cookies(epu2.ptr(), 0);
    std::string m_lget;
    bool got_lget = wait_for_msg("\"id\":" + std::to_string(lget), 15000, m_lget);
    printf("  live eph-after-close get: %s\n", m_lget.c_str());
    CHECK(got_lget && m_lget.find("\"ok\":true") != std::string::npos &&
          m_lget.find("\"live_eph\"") != std::string::npos && m_lget.find("LIVEV1") == std::string::npos);

    mb_host_browser_drop_partition(epu2.ptr());
    g_posted_system.clear();
    int32_t lget2 = mb_host_browser_get_cookies(epu2.ptr(), 0);
    std::string m_lget2;
    CHECK(wait_for_msg("\"id\":" + std::to_string(lget2), 5000, m_lget2) &&
          m_lget2.find("\"ok\":true") != std::string::npos &&
          m_lget2.find("\"cookies\":[]") != std::string::npos);
  }

  // E. Cleanup persistent test partition.
  mb_host_browser_drop_partition(ppu.ptr());
  for (int i = 0; i < 40; i++) {
    drain_calls_and_messages();
    Sleep(25);
  }
}

static LONG WINAPI crash_filter(EXCEPTION_POINTERS *ep) {
  if (ep && ep->ExceptionRecord) {
    fprintf(stderr, "win_views_cookie_test: UNHANDLED EXCEPTION 0x%08lx at %p\n",
            (unsigned long)ep->ExceptionRecord->ExceptionCode, ep->ExceptionRecord->ExceptionAddress);
    fflush(stderr);
  }
  return EXCEPTION_EXECUTE_HANDLER;
}

int main(void) {
  setvbuf(stdout, NULL, _IONBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);
  SetUnhandledExceptionFilter(crash_filter);
  HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
  CHECK(SUCCEEDED(hr));
  printf("win_views_cookie_test: running Part 1 (COM doubles)...\n");
  test_com_double_invariants();
  printf("win_views_cookie_test: Part 1 done (failed=%d), running Part 2 (live WebView2)...\n", g_failed);
  test_live_webview2_e2e();
  printf("win_views_cookie_test: Part 2 done (failed=%d), tearing down COM...\n", g_failed);
  // Release all static WebView2 ComPtrs BEFORE CoUninitialize() so process exit destructors
  // never call Release() on COM proxies after COM teardown.
  for (auto &kv : win_ephemeral_anchors) kv.second.close();
  win_ephemeral_anchors.clear();
  win_cookie_queues.clear();
  kept_cookie_waiters.clear();
  ephemeral_cookie_waiters.clear();
  kept_envs.clear();
  env.Reset();
  CoUninitialize();
  if (g_failed) return 1;
  printf("win_views_cookie_test: ok\n");
  return 0;
}
