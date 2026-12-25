// iv_webview.h on Windows: a WebView2 composition controller in a child HWND this module owns.
// No Invar canvas, renderer, tree or runtime is needed.
//
// D3D11, DirectComposition and UIAutomation are loaded lazily on first view creation so a host
// that links this file has no static import of d3d11.dll / dxgi.dll / dcomp.dll / uiautomationcore.dll,
// and iv_web_init() starts no GPU or WebView2 process.
//
// Hardware-protected video visibility on a real GPU machine is unverified in composition mode;
// if a future partition requires windowed mode, it will use a separate environment and data folder.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shlwapi.h>
#include <d3d11.h>
#include <dxgi.h>
#include <dcomp.h>
#include <uiautomation.h>
#include <wrl.h>
#include <tlhelp32.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <wctype.h>
#include <algorithm>
#include <atomic>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "WebView2.h"
#include "iv_webview.h"
#include "url_parts.h"
#include "mini_json.h"
#include "browser_settings.h"
#include "win_cookie_buf.h"

#pragma comment(lib, "WebView2LoaderStatic.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "version.lib")

namespace {

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

static constexpr UINT kMsgTurn = WM_APP + 1;
static constexpr UINT kMsgWorker = WM_APP + 2;
static constexpr wchar_t kDispatchClass[] = L"InvarWebViewDispatch";
static constexpr wchar_t kChildClass[] = L"InvarWebViewChild";
static constexpr wchar_t kAnchorClass[] = L"InvarWebViewAnchor";

// ---- UTF-8 / UTF-16 & validation helpers ----

static std::string to_utf8(const wchar_t *s, int n = -1) {
  if (!s) return std::string();
  if (n == 0) return std::string();
  int k = WideCharToMultiByte(CP_UTF8, 0, s, n, NULL, 0, NULL, NULL);
  if (k <= 0) return std::string();
  std::string out((size_t)k, '\0');
  WideCharToMultiByte(CP_UTF8, 0, s, n, &out[0], k, NULL, NULL);
  if (n < 0 && !out.empty()) out.pop_back();
  return out;
}

static bool valid_utf8(const char *s, size_t len) {
  if (len == 0) return true;
  if (!s) return false;
  int k = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)len, NULL, 0);
  return k > 0;
}

static bool from_text(iv_web_text t, std::string &out) {
  if (t.length == 0) {
    out.clear();
    return true;
  }
  if (!t.utf8 || t.length > (size_t)INT_MAX || !valid_utf8(t.utf8, t.length)) return false;
  out.assign(t.utf8, t.length);
  return true;
}

static bool from_text_wide(iv_web_text t, std::wstring &out) {
  if (t.length == 0) {
    out.clear();
    return true;
  }
  if (!t.utf8 || t.length > (size_t)INT_MAX) return false;
  if (memchr(t.utf8, 0, t.length) != NULL) return false;
  int k = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, t.utf8, (int)t.length, NULL, 0);
  if (k <= 0) return false;
  out.assign((size_t)k, L'\0');
  MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, t.utf8, (int)t.length, &out[0], k);
  return true;
}

static bool has_control(const std::string &s) {
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7F) return true;
  }
  return false;
}

static iv_web_text make_text(const std::string &s) {
  return s.empty() ? iv_web_text{NULL, 0} : iv_web_text{s.data(), s.size()};
}

static std::string ascii_lower(std::string s) {
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
  }
  return s;
}

static std::string origin_of_url(const std::string &url) {
  size_t pos = url.find("://");
  if (pos == std::string::npos || pos == 0) return "null";
  std::string scheme = ascii_lower(url.substr(0, pos));
  if (scheme != "http" && scheme != "https" && scheme != "ws" && scheme != "wss") return "null";
  size_t start = pos + 3;
  size_t end = url.find_first_of("/?#", start);
  std::string auth = end == std::string::npos ? url.substr(start) : url.substr(start, end - start);
  size_t at = auth.rfind('@');
  if (at != std::string::npos) auth = auth.substr(at + 1);
  if (auth.empty()) return "null";
  return scheme + "://" + auth;
}

static std::string sha256_hex(const std::string &s) {
  char hex[65] = {};
  mb_browser_partition_hash(s.c_str(), NULL, hex);
  return std::string(hex, 64);
}

static std::wstring ascii_wide(const std::string &s) {
  return std::wstring(s.begin(), s.end());
}

// ---- Struct versioning ----

#define IVW_FIRST(type, last) (offsetof(type, last) + sizeof(((type *)0)->last))

template <typename T>
static bool read_struct(T &dst, const T *src, size_t first_size) {
  memset(&dst, 0, sizeof(T));
  if (!src) return false;
  uint32_t n = src->struct_size;
  if (n < first_size) return false;
  memcpy(&dst, src, n < sizeof(T) ? (size_t)n : sizeof(T));
  dst.struct_size = sizeof(T);
  return true;
}

// ---- File & process helpers ----

static bool path_gone(const std::wstring &path) {
  if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
  DWORD e = GetLastError();
  return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
}

static bool rm_tree(const std::wstring &path, const std::atomic<bool> *cancel = NULL) {
  if (cancel && cancel->load()) return false;
  DWORD a = GetFileAttributesW(path.c_str());
  if (a == INVALID_FILE_ATTRIBUTES) return path_gone(path);
  if (a & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(path.c_str(), a & ~FILE_ATTRIBUTE_READONLY);
  if (!(a & FILE_ATTRIBUTE_DIRECTORY)) return DeleteFileW(path.c_str()) != 0;
  bool ok = true;
  if (!(a & FILE_ATTRIBUTE_REPARSE_POINT)) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((path + L"\\*").c_str(), &fd);
    if (h != INVALID_HANDLE_VALUE) {
      do {
        if (cancel && cancel->load()) {
          ok = false;
          break;
        }
        if (wcscmp(fd.cFileName, L".") && wcscmp(fd.cFileName, L"..")) {
          ok = rm_tree(path + L"\\" + fd.cFileName, cancel) && ok;
        }
      } while (FindNextFileW(h, &fd));
      FindClose(h);
    }
  }
  if (cancel && cancel->load()) return false;
  return RemoveDirectoryW(path.c_str()) != 0 && ok;
}

static void ensure_dir_chain(const std::wstring &path) {
  if (path.empty()) return;
  DWORD a = GetFileAttributesW(path.c_str());
  if (a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY)) return;
  size_t slash = path.find_last_of(L"\\/");
  if (slash != std::wstring::npos && slash > 2) ensure_dir_chain(path.substr(0, slash));
  CreateDirectoryW(path.c_str(), NULL);
}

static std::vector<DWORD> file_holders(const std::wstring &file) {
  std::vector<DWORD> got;
  typedef LONG(NTAPI * NtQueryFn)(HANDLE, void *, void *, ULONG, int);
  static NtQueryFn query = (NtQueryFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationFile");
  if (!query || file.empty()) return got;
  HANDLE f = CreateFileW(file.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, 0, NULL);
  if (f == INVALID_HANDLE_VALUE) return got;
  struct {
    ULONG n;
    ULONG_PTR id[64];
  } info = {};
  void *io[2] = {};
  if (query(f, io, &info, sizeof info, 47 /* FileProcessIdsUsingFileInformation */) >= 0) {
    DWORD self = GetCurrentProcessId();
    for (ULONG i = 0; i < info.n && i < 64; i++) {
      if ((DWORD)info.id[i] != self) got.push_back((DWORD)info.id[i]);
    }
  }
  CloseHandle(f);
  return got;
}

// ---- Lazy D3D11 / DirectComposition / UIA ----

struct GfxState {
  HMODULE d3d_mod = NULL;
  HMODULE dcomp_mod = NULL;
  HMODULE uia_mod = NULL;
  ComPtr<ID3D11Device> d3d;
  ComPtr<ID3D11DeviceContext> ctx;
  ComPtr<IDCompositionDevice> dc;
  typedef LRESULT(WINAPI * UiaReturnFn)(HWND, WPARAM, LPARAM, IRawElementProviderSimple *);
  UiaReturnFn uia_return = NULL;
  bool tried_gfx = false;
  bool tried_uia = false;
};

static GfxState &g_gfx = *new GfxState();

static bool ensure_gfx(void) {
  if (g_gfx.dc) return true;
  if (g_gfx.tried_gfx) return false;
  g_gfx.tried_gfx = true;
  g_gfx.d3d_mod = LoadLibraryW(L"d3d11.dll");
  g_gfx.dcomp_mod = LoadLibraryW(L"dcomp.dll");
  if (!g_gfx.d3d_mod || !g_gfx.dcomp_mod) return false;
  typedef HRESULT(WINAPI * D3DCreateFn)(IDXGIAdapter *, D3D_DRIVER_TYPE, HMODULE, UINT, const D3D_FEATURE_LEVEL *, UINT,
                                        UINT, ID3D11Device **, D3D_FEATURE_LEVEL *, ID3D11DeviceContext **);
  typedef HRESULT(WINAPI * DCompCreateFn)(IDXGIDevice *, REFIID, void **);
  auto d3d_create = (D3DCreateFn)(void *)GetProcAddress(g_gfx.d3d_mod, "D3D11CreateDevice");
  auto dc_create = (DCompCreateFn)(void *)GetProcAddress(g_gfx.dcomp_mod, "DCompositionCreateDevice");
  if (!d3d_create || !dc_create) return false;

  HRESULT hr = d3d_create(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0,
                          D3D11_SDK_VERSION, &g_gfx.d3d, NULL, &g_gfx.ctx);
  if (FAILED(hr)) {
    hr = d3d_create(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, NULL, 0, D3D11_SDK_VERSION,
                    &g_gfx.d3d, NULL, &g_gfx.ctx);
  }
  if (FAILED(hr) || !g_gfx.d3d) return false;
  ComPtr<IDXGIDevice> dxgi;
  if (FAILED(g_gfx.d3d.As(&dxgi)) || !dxgi) return false;
  if (FAILED(dc_create(dxgi.Get(), IID_PPV_ARGS(&g_gfx.dc))) || !g_gfx.dc) {
    g_gfx.d3d.Reset();
    g_gfx.ctx.Reset();
    return false;
  }
  return true;
}

static LRESULT uia_return_provider(HWND hwnd, WPARAM wp, LPARAM lp, IRawElementProviderSimple *p) {
  if (!g_gfx.tried_uia) {
    g_gfx.tried_uia = true;
    g_gfx.uia_mod = LoadLibraryW(L"uiautomationcore.dll");
    if (g_gfx.uia_mod) {
      g_gfx.uia_return = (GfxState::UiaReturnFn)(void *)GetProcAddress(g_gfx.uia_mod, "UiaReturnRawElementProvider");
    }
  }
  return g_gfx.uia_return ? g_gfx.uia_return(hwnd, wp, lp, p) : 0;
}

static void release_gfx(void) {
  g_gfx.dc.Reset();
  g_gfx.ctx.Reset();
  g_gfx.d3d.Reset();
  g_gfx.tried_gfx = false;
}

static ComPtr<IDCompositionSurface> make_solid_surface(uint32_t rgba) {
  if (!g_gfx.dc || !g_gfx.ctx) return nullptr;
  ComPtr<IDCompositionSurface> surf;
  if (FAILED(g_gfx.dc->CreateSurface(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &surf)) || !surf)
    return nullptr;
  POINT off = {0, 0};
  ComPtr<ID3D11Texture2D> tex;
  if (FAILED(surf->BeginDraw(NULL, IID_PPV_ARGS(&tex), &off)) || !tex) return nullptr;
  uint32_t r = (rgba >> 24) & 0xFFu;
  uint32_t g = (rgba >> 16) & 0xFFu;
  uint32_t b = (rgba >> 8) & 0xFFu;
  uint32_t a = rgba & 0xFFu;
  r = (r * a + 127u) / 255u;
  g = (g * a + 127u) / 255u;
  b = (b * a + 127u) / 255u;
  uint32_t bgra = (a << 24) | (r << 16) | (g << 8) | b;
  D3D11_BOX box = {(UINT)off.x, (UINT)off.y, 0, (UINT)off.x + 1, (UINT)off.y + 1, 1};
  g_gfx.ctx->UpdateSubresource(tex.Get(), 0, &box, &bgra, 4, 4);
  tex.Reset();
  if (FAILED(surf->EndDraw())) return nullptr;
  return surf;
}

// ---- Module state (heap-allocated so static destructors never touch COM at exit) ----

struct Store;
struct WebViewImpl;
struct RequestImpl;

struct DeferredClose {
  ComPtr<ICoreWebView2Controller> ctl;
  ComPtr<ICoreWebView2CompositionController> comp;
  ComPtr<ICoreWebView2> web;
  ComPtr<IDCompositionTarget> tgt;
  ComPtr<IDCompositionVisual> root;
  ComPtr<IDCompositionVisual> content;
  HWND hwnd = NULL;
};

struct ClearWorker {
  std::shared_ptr<std::atomic<bool>> cancel;
  std::shared_ptr<std::atomic<bool>> done;
  std::thread thread;
};

struct ModuleState {
  bool on = false;
  DWORD thread_id = 0;
  iv_web_config cfg = {};
  std::wstring data_folder;
  std::wstring engine_folder;
  int calling = 0;
  uint64_t last_id = 0;
  uint64_t shutdown_gen = 0;
  HWND msg_hwnd = NULL;
  HWND parking_hwnd = NULL;
  bool classes_registered = false;

  std::deque<std::function<void()>> turns;
  SRWLOCK worker_lock = SRWLOCK_INIT;
  std::deque<std::function<void()>> worker_queue;
  std::vector<DeferredClose> deferred_closes;
  std::vector<std::unique_ptr<ClearWorker>> clear_workers;
  std::vector<std::weak_ptr<WebViewImpl>> creating_views;

  // Shared environment for non-persistent (InPrivate) stores
  ComPtr<ICoreWebView2Environment> eph_env;
  int eph_env_state = 0;  // 0 none, 1 creating, 2 ready, -1 failed
  uint64_t eph_env_req = 0;
  std::vector<std::function<void(ICoreWebView2Environment *, HRESULT)>> eph_waiters;

  std::map<uint64_t, std::shared_ptr<Store>> store_handles;
  std::map<std::string, std::weak_ptr<Store>> stores_by_key;
  std::map<uint64_t, std::shared_ptr<WebViewImpl>> views;
  std::map<uint64_t, std::shared_ptr<RequestImpl>> requests;

  // Cached runtime availability check
  bool runtime_checked = false;
  std::wstring runtime_checked_folder;
  bool runtime_available = false;
};

static ModuleState &g = *new ModuleState();

static void vlog(const char *fmt, ...) {
  if (!g.on || !g.cfg.log) return;
  char buf[1024];
  va_list ap;
  va_start(ap, fmt);
  int n = vsnprintf(buf, sizeof buf, fmt, ap);
  va_end(ap);
  if (n <= 0) return;
  size_t len = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1;
  g.cfg.log(g.cfg.context, iv_web_text{buf, len});
}

static void later(std::function<void()> fn) {
  if (!g.on || !g.msg_hwnd) return;
  g.turns.push_back(std::move(fn));
  PostMessageW(g.msg_hwnd, kMsgTurn, 0, 0);
}

static void post_from_worker(uint64_t gen, std::function<void()> fn) {
  AcquireSRWLockExclusive(&g.worker_lock);
  bool ok = g.on && g.shutdown_gen == gen && g.msg_hwnd != NULL;
  HWND hw = g.msg_hwnd;
  if (ok) g.worker_queue.push_back(std::move(fn));
  ReleaseSRWLockExclusive(&g.worker_lock);
  if (ok) PostMessageW(hw, kMsgWorker, 0, 0);
}

#define IVW_ENTER()                                                      \
  do {                                                                   \
    if (g.thread_id && GetCurrentThreadId() != g.thread_id) return IV_WEB_WRONG_THREAD; \
    if (!g.on) return IV_WEB_GONE;                                       \
  } while (0)

#define IVW_CALL(stmt) \
  do {                 \
    g.calling++;       \
    stmt;              \
    g.calling--;       \
  } while (0)

// ---- Store & Request ----

struct CookieData {
  bool host_only = false;
  bool secure = false;
  bool http_only = false;
  int32_t same_site = 0;
  double expires_unix = 0;
  std::string name, value, domain, path;
  std::string partition_site;
  bool partition_cross = false;
};

struct CookieKeyData {
  std::string name, domain, path;
  std::string partition_site;
  bool partition_cross = false;
};

struct RequestImpl {
  uint64_t rid = 0;
  bool active = true;
  std::shared_ptr<Store> store;
  std::shared_ptr<std::atomic<bool>> clear_cancel;
};

struct Store : std::enable_shared_from_this<Store> {
  std::string key;
  std::string name;
  std::string hex;
  bool persistent = false;
  uint64_t clear_gen = 0;
  bool clearing = false;
  std::shared_ptr<std::atomic<bool>> clear_cancel;
  std::vector<std::function<void()>> after_clear_waiters;

  int open_handles = 0;
  std::set<uint64_t> live_views;
  int active_requests = 0;
  int creating_views = 0;

  // Persistent store's own environment
  ComPtr<ICoreWebView2Environment> pers_env;
  int pers_env_state = 0;  // 0 none, 1 waiting_files/creating, 2 ready, -1 failed
  uint64_t pers_env_req = 0;
  std::vector<std::function<void(ICoreWebView2Environment *, HRESULT)>> pers_waiters;

  // Hidden anchor view for cookie ops when no view is open
  HWND anchor_hwnd = NULL;
  ComPtr<ICoreWebView2CompositionController> anchor_comp;
  ComPtr<ICoreWebView2Controller> anchor_ctl;
  ComPtr<ICoreWebView2> anchor_web;
  bool anchor_creating = false;
  uint64_t anchor_req = 0;
  std::vector<std::function<void(ICoreWebView2 *, HRESULT)>> anchor_waiters;

  std::wstring folder(void) const {
    if (!persistent) return g.data_folder + L"\\ephemeral";
    return g.data_folder + L"\\stores\\" + ascii_wide(hex);
  }

  std::wstring profile_name(void) const {
    if (persistent) return L"iv-web-" + ascii_wide(hex.substr(0, 16));
    return L"iv-web-e-" + ascii_wide(hex.substr(0, 16)) + L"-" + std::to_wstring(clear_gen);
  }

  std::wstring cookie_file(void) const {
    if (!persistent) return std::wstring();
    return folder() + L"\\EBWebView\\WV2Profile_" + profile_name() + L"\\Network\\Cookies";
  }

  bool in_use(void) const { return open_handles > 0 || !live_views.empty() || active_requests > 0 || creating_views > 0; }
};

static void store_release_anchor(Store &s) {
  s.anchor_req++;
  s.anchor_creating = false;
  auto waiters = std::move(s.anchor_waiters);
  s.anchor_waiters.clear();
  for (auto &w : waiters) w(NULL, E_ABORT);
  if (s.anchor_ctl) {
    s.anchor_ctl->Close();
    s.anchor_ctl.Reset();
  }
  s.anchor_comp.Reset();
  s.anchor_web.Reset();
  if (s.anchor_hwnd) {
    DestroyWindow(s.anchor_hwnd);
    s.anchor_hwnd = NULL;
  }
}

static void maybe_release_eph_env(void) {
  for (auto &kv : g.stores_by_key) {
    auto sp = kv.second.lock();
    if (sp && !sp->persistent && sp->in_use()) return;
  }
  g.eph_env_req++;
  g.eph_env_state = 0;
  g.eph_env.Reset();
  auto waiters = std::move(g.eph_waiters);
  g.eph_waiters.clear();
  for (auto &w : waiters) w(NULL, E_ABORT);
}

static void store_maybe_release(const std::shared_ptr<Store> &s) {
  if (!s || s->in_use()) return;
  store_release_anchor(*s);
  if (s->persistent) {
    s->pers_env_req++;
    s->pers_env_state = 0;
    s->pers_env.Reset();
    auto waiters = std::move(s->pers_waiters);
    s->pers_waiters.clear();
    for (auto &w : waiters) w(NULL, E_ABORT);
  } else {
    maybe_release_eph_env();
  }
}

static bool request_take(std::shared_ptr<RequestImpl> r) {
  if (!r || !r->active || !g.on) return false;
  r->active = false;
  g.requests.erase(r->rid);
  if (r->store) {
    if (r->store->active_requests > 0) r->store->active_requests--;
    auto s = std::move(r->store);
    store_maybe_release(s);
  }
  return true;
}

static std::shared_ptr<RequestImpl> request_make(const std::shared_ptr<Store> &s, iv_web_request *out) {
  auto r = std::make_shared<RequestImpl>();
  r->rid = ++g.last_id;
  r->store = s;
  s->active_requests++;
  g.requests[r->rid] = r;
  if (out) *out = r->rid;
  return r;
}

static void request_finish_done(const std::shared_ptr<RequestImpl> &r, iv_web_result res, iv_web_done_fn done,
                                void *ctx) {
  later([r, res, done, ctx]() {
    if (!request_take(r) || !done) return;
    IVW_CALL(done(ctx, r->rid, res));
  });
}

static void store_get_env(const std::shared_ptr<Store> &s,
                          std::function<void(ICoreWebView2Environment *, HRESULT)> cb) {
  if (!g.on || !s) {
    cb(NULL, E_ABORT);
    return;
  }
  const wchar_t *eng = g.engine_folder.empty() ? NULL : g.engine_folder.c_str();
  if (!s->persistent) {
    if (g.eph_env_state == 2 && g.eph_env) {
      cb(g.eph_env.Get(), S_OK);
      return;
    }
    g.eph_waiters.push_back(std::move(cb));
    if (g.eph_env_state == 1) return;
    g.eph_env_state = 1;
    uint64_t req = ++g.eph_env_req;
    std::wstring dir = s->folder();
    ensure_dir_chain(dir);
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        eng, dir.c_str(), NULL,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [req](HRESULT r, ICoreWebView2Environment *e) -> HRESULT {
              // Defer if invoked synchronously? No, store_get_env callers are always async or queue callbacks.
              if (!g.on || g.eph_env_req != req) return S_OK;
              if (SUCCEEDED(r) && e) {
                g.eph_env = e;
                g.eph_env_state = 2;
              } else {
                g.eph_env.Reset();
                g.eph_env_state = 0;
              }
              auto waiters = std::move(g.eph_waiters);
              g.eph_waiters.clear();
              for (auto &w : waiters) w(g.eph_env.Get(), SUCCEEDED(r) && e ? S_OK : (FAILED(r) ? r : E_FAIL));
              return S_OK;
            })
            .Get());
    if (FAILED(hr) && g.eph_env_req == req) {
      g.eph_env_state = 0;
      auto waiters = std::move(g.eph_waiters);
      g.eph_waiters.clear();
      for (auto &w : waiters) w(NULL, hr);
    }
    return;
  }

  // Persistent store: own environment
  if (s->pers_env_state == 2 && s->pers_env) {
    cb(s->pers_env.Get(), S_OK);
    return;
  }
  s->pers_waiters.push_back(std::move(cb));
  if (s->pers_env_state == 1) return;
  s->pers_env_state = 1;
  uint64_t req = ++s->pers_env_req;
  uint64_t sgen = g.shutdown_gen;
  std::wstring dir = s->folder();
  std::wstring cfile = s->cookie_file();

  auto start_create = [s, req, dir, eng]() {
    if (!g.on || s->pers_env_req != req) return;
    ensure_dir_chain(dir);
    HRESULT hr = CreateCoreWebView2EnvironmentWithOptions(
        eng, dir.c_str(), NULL,
        Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [s, req](HRESULT r, ICoreWebView2Environment *e) -> HRESULT {
              if (!g.on || s->pers_env_req != req) return S_OK;
              if (SUCCEEDED(r) && e) {
                s->pers_env = e;
                s->pers_env_state = 2;
              } else {
                s->pers_env.Reset();
                s->pers_env_state = 0;
              }
              auto waiters = std::move(s->pers_waiters);
              s->pers_waiters.clear();
              for (auto &w : waiters) w(s->pers_env.Get(), SUCCEEDED(r) && e ? S_OK : (FAILED(r) ? r : E_FAIL));
              return S_OK;
            })
            .Get());
    if (FAILED(hr) && s->pers_env_req == req) {
      s->pers_env_state = 0;
      auto waiters = std::move(s->pers_waiters);
      s->pers_waiters.clear();
      for (auto &w : waiters) w(NULL, hr);
    }
  };

  if (s->clearing) {
    s->after_clear_waiters.push_back(std::move(start_create));
    return;
  }
  if (file_holders(cfile).empty()) {
    start_create();
    return;
  }
  // Wait off the UI thread until exiting Chromium network service releases the Cookies file (max 10s).
  std::thread([cfile, sgen, start_create = std::move(start_create)]() mutable {
    ULONGLONG t0 = GetTickCount64();
    while (!file_holders(cfile).empty() && GetTickCount64() - t0 < 10000) {
      Sleep(GetTickCount64() - t0 < 2000 ? 10 : 50);
    }
    post_from_worker(sgen, std::move(start_create));
  }).detach();
}

static ComPtr<ICoreWebView2> store_live_web(const Store &s);

static void store_get_web(const std::shared_ptr<Store> &s, std::function<void(ICoreWebView2 *, HRESULT)> cb) {
  if (!g.on || !s) {
    cb(NULL, E_ABORT);
    return;
  }
  if (auto live = store_live_web(*s)) {
    cb(live.Get(), S_OK);
    return;
  }
  if (s->anchor_web) {
    cb(s->anchor_web.Get(), S_OK);
    return;
  }
  s->anchor_waiters.push_back(std::move(cb));
  if (s->anchor_creating) return;
  s->anchor_creating = true;
  uint64_t areq = ++s->anchor_req;

  store_get_env(s, [s, areq](ICoreWebView2Environment *env, HRESULT hr) {
    if (!g.on || s->anchor_req != areq) return;
    if (FAILED(hr) || !env) {
      s->anchor_creating = false;
      auto waiters = std::move(s->anchor_waiters);
      s->anchor_waiters.clear();
      for (auto &w : waiters) w(NULL, FAILED(hr) ? hr : E_FAIL);
      return;
    }
    ComPtr<ICoreWebView2Environment10> e10;
    ComPtr<ICoreWebView2ControllerOptions> copts;
    if (FAILED(env->QueryInterface(IID_PPV_ARGS(&e10))) || !e10 ||
        FAILED(e10->CreateCoreWebView2ControllerOptions(&copts)) || !copts) {
      s->anchor_creating = false;
      auto waiters = std::move(s->anchor_waiters);
      s->anchor_waiters.clear();
      for (auto &w : waiters) w(NULL, E_NOINTERFACE);
      return;
    }
    copts->put_IsInPrivateModeEnabled(s->persistent ? FALSE : TRUE);
    copts->put_ProfileName(s->profile_name().c_str());

    if (!s->anchor_hwnd) {
      s->anchor_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kAnchorClass, L"", WS_POPUP, -32000, -32000,
                                       1, 1, NULL, NULL, GetModuleHandleW(NULL), NULL);
    }
    if (!s->anchor_hwnd) {
      s->anchor_creating = false;
      auto waiters = std::move(s->anchor_waiters);
      s->anchor_waiters.clear();
      for (auto &w : waiters) w(NULL, E_FAIL);
      return;
    }

    HRESULT chr = e10->CreateCoreWebView2CompositionControllerWithOptions(
        s->anchor_hwnd, copts.Get(),
        Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
            [s, areq](HRESULT r, ICoreWebView2CompositionController *cc) -> HRESULT {
              if (!g.on || s->anchor_req != areq) {
                if (cc) {
                  ComPtr<ICoreWebView2Controller> c;
                  if (SUCCEEDED(cc->QueryInterface(IID_PPV_ARGS(&c))) && c) c->Close();
                }
                return S_OK;
              }
              s->anchor_creating = false;
              if (SUCCEEDED(r) && cc) {
                s->anchor_comp = cc;
                s->anchor_comp.As(&s->anchor_ctl);
                if (s->anchor_ctl) {
                  s->anchor_ctl->put_IsVisible(FALSE);
                  s->anchor_ctl->get_CoreWebView2(&s->anchor_web);
                }
              }
              auto waiters = std::move(s->anchor_waiters);
              s->anchor_waiters.clear();
              for (auto &w : waiters) w(s->anchor_web.Get(), s->anchor_web ? S_OK : (FAILED(r) ? r : E_FAIL));
              store_maybe_release(s);
              return S_OK;
            })
            .Get());
    if (FAILED(chr) && s->anchor_req == areq) {
      s->anchor_creating = false;
      if (s->anchor_hwnd) {
        DestroyWindow(s->anchor_hwnd);
        s->anchor_hwnd = NULL;
      }
      auto waiters = std::move(s->anchor_waiters);
      s->anchor_waiters.clear();
      for (auto &w : waiters) w(NULL, chr);
      store_maybe_release(s);
    }
  });
}

// ---- Cookie conversion & operations ----

static bool parse_cookies(const iv_web_cookie *cookies, size_t count, std::vector<CookieData> &out) {
  out.clear();
  if (count == 0) return true;
  if (!cookies) return false;
  uint32_t step = cookies->struct_size;
  if (step < IVW_FIRST(iv_web_cookie, path)) return false;
  for (size_t i = 0; i < count; i++) {
    const auto *src = (const iv_web_cookie *)((const char *)cookies + i * step);
    if (src->struct_size != step) return false;
    iv_web_cookie c;
    if (!read_struct(c, src, IVW_FIRST(iv_web_cookie, path))) return false;
    if (c.same_site < 0 || c.same_site > 3) return false;
    if (!isfinite(c.expires_unix)) return false;
    if (c.same_site == IV_WEB_SAME_SITE_NONE && !c.secure) return false;
    CookieData d;
    if (!from_text(c.name, d.name) || !from_text(c.value, d.value) || !from_text(c.domain, d.domain) ||
        !from_text(c.path, d.path) || !from_text(c.partition_site, d.partition_site))
      return false;
    if (d.name.empty() || d.domain.empty() || has_control(d.name) || has_control(d.value) || has_control(d.domain) ||
        has_control(d.path) || has_control(d.partition_site))
      return false;
    if (d.partition_site.empty() && c.partition_cross_site_ancestor != 0) return false;
    if (d.path.empty()) d.path = "/";
    if (d.path[0] != '/') return false;
    d.host_only = c.host_only != 0;
    d.secure = c.secure != 0;
    d.http_only = c.http_only != 0;
    d.same_site = c.same_site;
    d.expires_unix = c.expires_unix;
    d.partition_cross = c.partition_cross_site_ancestor != 0;
    out.push_back(std::move(d));
  }
  return true;
}

static bool parse_cookie_keys(const iv_web_cookie_key *keys, size_t count, std::vector<CookieKeyData> &out) {
  out.clear();
  if (count == 0) return true;
  if (!keys) return false;
  uint32_t step = keys->struct_size;
  if (step < IVW_FIRST(iv_web_cookie_key, path)) return false;
  for (size_t i = 0; i < count; i++) {
    const auto *src = (const iv_web_cookie_key *)((const char *)keys + i * step);
    if (src->struct_size != step) return false;
    iv_web_cookie_key k;
    if (!read_struct(k, src, IVW_FIRST(iv_web_cookie_key, path))) return false;
    CookieKeyData d;
    if (!from_text(k.name, d.name) || !from_text(k.domain, d.domain) || !from_text(k.path, d.path) ||
        !from_text(k.partition_site, d.partition_site))
      return false;
    if (d.name.empty() || d.domain.empty() || has_control(d.name) || has_control(d.domain) || has_control(d.path) ||
        has_control(d.partition_site))
      return false;
    if (d.partition_site.empty() && k.partition_cross_site_ancestor != 0) return false;
    if (d.path.empty()) d.path = "/";
    d.domain = ascii_lower(d.domain);
    d.partition_cross = k.partition_cross_site_ancestor != 0;
    out.push_back(std::move(d));
  }
  return true;
}

static void cdp_call(ICoreWebView2 *web, const wchar_t *method, const std::string &params_u8,
                     std::function<void(HRESULT, const std::string &)> cb) {
  std::wstring wparams;
  if (!web || !from_text_wide(make_text(params_u8), wparams)) {
    cb(E_INVALIDARG, std::string());
    return;
  }
  HRESULT hr = web->CallDevToolsProtocolMethod(
      method, wparams.c_str(),
      Callback<ICoreWebView2CallDevToolsProtocolMethodCompletedHandler>(
          [cb](HRESULT r, LPCWSTR res_w) -> HRESULT {
            cb(r, res_w ? to_utf8(res_w) : std::string());
            return S_OK;
          })
          .Get());
  if (FAILED(hr)) cb(hr, std::string());
}

static bool parse_cdp_cookies(const std::string &said, std::vector<MbWinCookieObserved> &out) {
  out.clear();
  jv root;
  const char *p = said.c_str();
  if (!jparse(&p, &root, 0)) return false;
  const jv *list = jget(&root, "cookies");
  bool ok = list && list->kind == 'a';
  if (ok) {
    out.reserve((size_t)list->n);
    for (int i = 0; i < list->n; i++) {
      const jv *c = &list->at[i];
      const jv *key = jget(c, "partitionKey");
      const jv *cross = key ? jget(key, "hasCrossSiteAncestor") : NULL;
      auto yes = [c](const char *k) {
        const jv *v = jget(c, k);
        return v && v->kind == 't';
      };
      const jv *ends = jget(c, "expires");
      std::string ss = jtext(c, "sameSite");
      MbWinCookieObserved o;
      o.name_utf8 = jtext(c, "name");
      o.domain_utf8 = jtext(c, "domain");
      o.path_utf8 = *jtext(c, "path") ? jtext(c, "path") : "/";
      std::wstring wn, wd, wp, wv;
      from_text_wide(make_text(o.name_utf8), wn);
      from_text_wide(make_text(o.domain_utf8), wd);
      from_text_wide(make_text(o.path_utf8), wp);
      from_text_wide(make_text(jtext(c, "value")), wv);
      o.value = std::move(wv);
      o.secure = yes("secure");
      o.http_only = yes("httpOnly");
      o.is_session = yes("session");
      o.expires = !o.is_session && ends && ends->kind == 'n' ? strtod(ends->s, NULL) : 0.0;
      o.same_site = ss.empty() ? 0 : ss == "None" ? (o.secure ? 1 : 2) : ss == "Strict" ? 3 : 2;
      o.parted = (key && key->kind == 'o') || (jget(c, "partitionKeyOpaque") != NULL);
      if (o.parted && key && key->kind == 'o') o.part_site = jtext(key, "topLevelSite");
      o.part_cross = cross && cross->kind == 't';
      o.slot_key = mb_win_cookie_part_slot_key(mb_win_cookie_slot_key(wd, wp, wn), o.parted, o.part_site, o.part_cross);
      out.push_back(std::move(o));
    }
  }
  jv_free(&root);
  return ok;
}

static std::wstring slot_key_of_cookie(const std::string &dom, const std::string &path, const std::string &name,
                                       const std::string &part_site, bool part_cross) {
  std::wstring wd, wp, wn;
  from_text_wide(make_text(dom), wd);
  from_text_wide(make_text(path.empty() ? "/" : path), wp);
  from_text_wide(make_text(name), wn);
  return mb_win_cookie_part_slot_key(mb_win_cookie_slot_key(wd, wp, wn), !part_site.empty(), part_site, part_cross);
}

static void apply_cookies_async(ICoreWebView2 *web, const std::vector<CookieData> &cookies,
                                std::function<void(bool)> done) {
  ComPtr<ICoreWebView2_2> w2;
  ComPtr<ICoreWebView2CookieManager> cm;
  if (!web || FAILED(web->QueryInterface(IID_PPV_ARGS(&w2))) || !w2 || FAILED(w2->get_CookieManager(&cm)) || !cm) {
    done(false);
    return;
  }
  auto left = std::make_shared<int>(1);
  auto all_ok = std::make_shared<bool>(true);
  auto finish_one = [left, all_ok, done]() {
    if (--*left == 0) done(*all_ok);
  };
  for (const auto &c : cookies) {
    std::string dom = c.domain;
    if (c.host_only && !dom.empty() && dom[0] == '.') dom.erase(0, 1);
    else if (!c.host_only && !dom.empty() && dom[0] != '.') dom.insert(dom.begin(), '.');
    if (!c.partition_site.empty() || c.same_site == IV_WEB_SAME_SITE_UNSPECIFIED) {
      std::string params = mb_win_cookie_devtools_params(c.name, c.value, dom, c.path, c.secure, c.http_only,
                                                         c.expires_unix, c.same_site, !c.partition_site.empty(),
                                                         c.partition_site, c.partition_cross);
      ++*left;
      cdp_call(web, L"Network.setCookie", params, [all_ok, finish_one](HRESULT r, const std::string &said) {
        if (FAILED(r) || said.find("\"success\":true") == std::string::npos) *all_ok = false;
        finish_one();
      });
      continue;
    }
    std::wstring wn, wv, wd, wp;
    if (!from_text_wide(make_text(c.name), wn) || !from_text_wide(make_text(c.value), wv) ||
        !from_text_wide(make_text(dom), wd) || !from_text_wide(make_text(c.path), wp)) {
      *all_ok = false;
      continue;
    }
    ComPtr<ICoreWebView2Cookie> ck;
    if (FAILED(cm->CreateCookie(wn.c_str(), wv.c_str(), wd.c_str(), wp.c_str(), &ck)) || !ck ||
        FAILED(ck->put_IsSecure(c.secure ? TRUE : FALSE)) || FAILED(ck->put_IsHttpOnly(c.http_only ? TRUE : FALSE)) ||
        (c.expires_unix != 0 && FAILED(ck->put_Expires(c.expires_unix)))) {
      *all_ok = false;
      continue;
    }
    COREWEBVIEW2_COOKIE_SAME_SITE_KIND ss = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_LAX;
    if (c.same_site == IV_WEB_SAME_SITE_NONE) ss = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE;
    else if (c.same_site == IV_WEB_SAME_SITE_STRICT) ss = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_STRICT;
    if (FAILED(ck->put_SameSite(ss)) || FAILED(cm->AddOrUpdateCookie(ck.Get()))) {
      *all_ok = false;
    }
  }
  finish_one();
}

static bool valid_http_url(const std::string &url) {
  size_t pos = url.find("://");
  if (pos == std::string::npos || pos == 0) return false;
  std::string scheme = ascii_lower(url.substr(0, pos));
  if (scheme != "http" && scheme != "https") return false;
  size_t host_start = pos + 3;
  size_t host_end = url.find_first_of("/?#", host_start);
  return host_end != host_start && host_start < url.size();
}

// ---- WebViewImpl ----

struct AskImpl {
  uint64_t aid = 0;
  uint32_t kind = 0;
  bool delivered = false;
  ComPtr<ICoreWebView2Deferral> deferral;
  ComPtr<ICoreWebView2ScriptDialogOpeningEventArgs> dialog_args;
  ComPtr<ICoreWebView2PermissionRequestedEventArgs> perm_args;
  ComPtr<ICoreWebView2DownloadOperation> dl_op;
  ComPtr<ICoreWebView2DownloadStartingEventArgs> dl_args;
};

struct WebViewImpl : std::enable_shared_from_this<WebViewImpl> {
  uint64_t handle = 0;
  bool destroyed = false;
  bool closed = false;
  bool visible = false;
  bool muted = false;
  bool background_playback = false;
  bool accept_drops = false;
  bool soft_corners = false;
  uint32_t background_rgba = 0xFFFFFFFFu;
  uint32_t asks = 0;
  uint32_t engine_ui = 0;
  std::string user_agent;
  std::string initial_url;
  std::vector<CookieData> initial_cookies;

  iv_web_callbacks cb = {};
  iv_web_place place = {};
  HWND parent_hwnd = NULL;
  HWND hwnd = NULL;

  std::shared_ptr<Store> store;
  uint64_t opener_handle = 0;
  ComPtr<ICoreWebView2NewWindowRequestedEventArgs> popup_args;
  ComPtr<ICoreWebView2Deferral> popup_deferral;

  // DComp
  ComPtr<IDCompositionTarget> tgt;
  ComPtr<IDCompositionVisual> root;
  ComPtr<IDCompositionVisual> bg;
  ComPtr<IDCompositionVisual> content;
  ComPtr<IDCompositionRectangleClip> clip;
  ComPtr<IDCompositionScaleTransform> bg_scale;
  ComPtr<IDCompositionSurface> bg_surf;
  int hwnd_off_x = 0;
  int hwnd_off_y = 0;
  HCURSOR cursor = NULL;
  bool tracking_mouse = false;

  // WebView2
  ComPtr<ICoreWebView2CompositionController> comp;
  ComPtr<ICoreWebView2Controller> ctl;
  ComPtr<ICoreWebView2> web;
  bool creating_ctl = false;
  bool first_nav_started = false;
  HWND pending_destroy_hwnd = NULL;
  bool suspended = false;
  double zoom = 1.0;
  bool pending_focus = false;
  std::deque<std::function<void()>> pre_web_cmds;

  // State tracking
  bool opened_sent = false;
  bool first_state_sent = false;
  bool state_scheduled = false;
  bool nav_started_once = false;
  UINT64 content_nav = 0;
  bool content_error = false;
  std::map<UINT64, std::string> nav_urls;
  std::map<UINT64, bool> nav_gestures;

  std::string url, title, icon_url, error_text;
  double progress = 0.0;
  int32_t can_go_back = 0, can_go_forward = 0, loading = 0;
  int32_t error = IV_WEB_ERROR_NONE;
  int32_t focused = 0, fullscreen = 0, audible = 0;

  // Last reported state
  std::string last_url, last_title, last_icon_url, last_error_text;
  double last_progress = 0.0;
  int32_t last_back = 0, last_fwd = 0, last_loading = 0;
  int32_t last_error = 0, last_focused = 0, last_fullscreen = 0, last_audible = 0;

  std::map<uint64_t, AskImpl> pending_asks;
  std::set<uint64_t> live_popups;
};

static ComPtr<ICoreWebView2> store_live_web(const Store &s) {
  for (uint64_t vh : s.live_views) {
    auto it = g.views.find(vh);
    if (it != g.views.end() && it->second && !it->second->destroyed && it->second->web) {
      return it->second->web;
    }
  }
  return nullptr;
}

static double scale_for_view(const WebViewImpl &v) {
  if (v.place.scale_known && v.place.scale > 0.0) return v.place.scale;
  if (v.parent_hwnd) {
    typedef UINT(WINAPI * GetDpiFn)(HWND);
    static GetDpiFn fn = (GetDpiFn)(void *)GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow");
    if (fn) {
      UINT dpi = fn(v.parent_hwnd);
      if (dpi > 0) return (double)dpi / 96.0;
    }
  }
  return 1.0;
}

static HRGN build_round_rgn(int w, int h, int rx0, int rx1, int rx2, int rx3) {
  if (w <= 0 || h <= 0) return CreateRectRgn(0, 0, 0, 0);
  if (rx0 <= 0 && rx1 <= 0 && rx2 <= 0 && rx3 <= 0) return NULL;
  if (rx0 == rx1 && rx1 == rx2 && rx2 == rx3) {
    return CreateRoundRectRgn(0, 0, w + 1, h + 1, rx0 * 2, rx0 * 2);
  }
  HDC hdc = CreateCompatibleDC(NULL);
  if (!hdc) return NULL;
  BeginPath(hdc);
  // Build per-corner rounded rectangle path with Bezier arcs
  auto corner_arc = [&](int cx, int cy, int r, int q) {
    if (r <= 0) {
      LineTo(hdc, cx, cy);
      return;
    }
    const double k = 0.5522847498;
    int kr = (int)llround(r * k);
    POINT pts[3];
    if (q == 0) {  // top-left: (0, r) -> (r, 0)
      MoveToEx(hdc, 0, r, NULL);
      pts[0] = {0, r - kr};
      pts[1] = {r - kr, 0};
      pts[2] = {r, 0};
    } else if (q == 1) {  // top-right: (w-r, 0) -> (w, r)
      LineTo(hdc, w - r, 0);
      pts[0] = {w - r + kr, 0};
      pts[1] = {w, r - kr};
      pts[2] = {w, r};
    } else if (q == 2) {  // bottom-right: (w, h-r) -> (w-r, h)
      LineTo(hdc, w, h - r);
      pts[0] = {w, h - r + kr};
      pts[1] = {w - r + kr, h};
      pts[2] = {w - r, h};
    } else {  // bottom-left: (r, h) -> (0, h-r)
      LineTo(hdc, r, h);
      pts[0] = {r - kr, h};
      pts[1] = {0, h - r + kr};
      pts[2] = {0, h - r};
    }
    PolyBezierTo(hdc, pts, 3);
  };
  if (rx0 <= 0) MoveToEx(hdc, 0, 0, NULL);
  else corner_arc(0, 0, rx0, 0);
  if (rx1 <= 0) LineTo(hdc, w, 0);
  else corner_arc(w, 0, rx1, 1);
  if (rx2 <= 0) LineTo(hdc, w, h);
  else corner_arc(w, h, rx2, 2);
  if (rx3 <= 0) LineTo(hdc, 0, h);
  else corner_arc(0, h, rx3, 3);
  CloseFigure(hdc);
  EndPath(hdc);
  HRGN rgn = PathToRegion(hdc);
  DeleteDC(hdc);
  return rgn;
}

static bool valid_place(const iv_web_place &pl) {
  if (!isfinite(pl.x) || !isfinite(pl.y) || !isfinite(pl.width) || !isfinite(pl.height)) return false;
  if (pl.width < 0 || pl.height < 0) return false;
  for (int i = 0; i < 4; i++) {
    if (!isfinite(pl.radii[i]) || pl.radii[i] < 0) return false;
  }
  if (pl.scale_known && (!isfinite(pl.scale) || pl.scale <= 0)) return false;
  if (!isfinite(pl.clip_x) || !isfinite(pl.clip_y) || !isfinite(pl.clip_width) || !isfinite(pl.clip_height))
    return false;
  if (pl.clip_width < 0 || pl.clip_height < 0) return false;
  return true;
}

static void flush_deferred_closes(void) {
  if (g.deferred_closes.empty()) return;
  auto batch = std::move(g.deferred_closes);
  g.deferred_closes.clear();
  for (auto &dc : batch) {
    if (dc.ctl) {
      dc.ctl->Close();
      dc.ctl.Reset();
    }
    dc.comp.Reset();
    dc.web.Reset();
    dc.content.Reset();
    dc.root.Reset();
    dc.tgt.Reset();
    if (dc.hwnd) {
      DestroyWindow(dc.hwnd);
      dc.hwnd = NULL;
    }
  }
  if (g_gfx.dc) g_gfx.dc->Commit();
}

static void reap_clear_workers(void) {
  auto it = g.clear_workers.begin();
  while (it != g.clear_workers.end()) {
    if ((*it)->done->load()) {
      if ((*it)->thread.joinable()) (*it)->thread.join();
      it = g.clear_workers.erase(it);
    } else {
      ++it;
    }
  }
}

static void apply_place(WebViewImpl &v) {
  if (!v.hwnd) return;
  double s = scale_for_view(v);
  int vx = (int)llround(v.place.x * s);
  int vy = (int)llround(v.place.y * s);
  int vw = (int)llround(v.place.width * s);
  int vh = (int)llround(v.place.height * s);
  if (vw < 0) vw = 0;
  if (vh < 0) vh = 0;

  bool has_clip = v.place.clip_x != 0 || v.place.clip_y != 0 || v.place.clip_width != 0 || v.place.clip_height != 0;
  int hx = vx, hy = vy, hw = vw, hh = vh;
  if (has_clip) {
    int cx0 = (int)llround(v.place.clip_x * s);
    int cy0 = (int)llround(v.place.clip_y * s);
    int cx1 = (int)llround((v.place.clip_x + v.place.clip_width) * s);
    int cy1 = (int)llround((v.place.clip_y + v.place.clip_height) * s);
    int x0 = (std::max)(vx, cx0);
    int y0 = (std::max)(vy, cy0);
    int x1 = (std::min)(vx + vw, cx1);
    int y1 = (std::min)(vy + vh, cy1);
    hx = x0;
    hy = y0;
    hw = x1 > x0 ? x1 - x0 : 0;
    hh = y1 > y0 ? y1 - y0 : 0;
  }
  v.hwnd_off_x = vx - hx;
  v.hwnd_off_y = vy - hy;

  SetWindowPos(v.hwnd, NULL, hx, hy, hw, hh, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOREDRAW | SWP_NOCOPYBITS);

  double max_r = 0.5 * (double)(vw < vh ? vw : vh);
  float r0 = (float)(std::min)(max_r, (std::max)(0.0, v.place.radii[0] * s));
  float r1 = (float)(std::min)(max_r, (std::max)(0.0, v.place.radii[1] * s));
  float r2 = (float)(std::min)(max_r, (std::max)(0.0, v.place.radii[2] * s));
  float r3 = (float)(std::min)(max_r, (std::max)(0.0, v.place.radii[3] * s));

  if (v.bg) {
    v.bg->SetOffsetX((float)v.hwnd_off_x);
    v.bg->SetOffsetY((float)v.hwnd_off_y);
  }
  if (v.bg_scale) {
    v.bg_scale->SetScaleX((float)vw);
    v.bg_scale->SetScaleY((float)vh);
  }
  if (v.content) {
    v.content->SetOffsetX((float)v.hwnd_off_x);
    v.content->SetOffsetY((float)v.hwnd_off_y);
  }
  if (v.clip) {
    v.clip->SetLeft((float)v.hwnd_off_x);
    v.clip->SetTop((float)v.hwnd_off_y);
    v.clip->SetRight((float)(v.hwnd_off_x + vw));
    v.clip->SetBottom((float)(v.hwnd_off_y + vh));
    v.clip->SetTopLeftRadiusX(r0);
    v.clip->SetTopLeftRadiusY(r0);
    v.clip->SetTopRightRadiusX(r1);
    v.clip->SetTopRightRadiusY(r1);
    v.clip->SetBottomRightRadiusX(r2);
    v.clip->SetBottomRightRadiusY(r2);
    v.clip->SetBottomLeftRadiusX(r3);
    v.clip->SetBottomLeftRadiusY(r3);
  }
  if (v.root) {
    v.root->SetBorderMode(v.soft_corners ? DCOMPOSITION_BORDER_MODE_SOFT : DCOMPOSITION_BORDER_MODE_HARD);
  }
  if (!v.soft_corners && (r0 > 0.5f || r1 > 0.5f || r2 > 0.5f || r3 > 0.5f)) {
    HRGN rgn = build_round_rgn(vw, vh, (int)llround(r0), (int)llround(r1), (int)llround(r2), (int)llround(r3));
    if (has_clip) {
      OffsetRgn(rgn, v.hwnd_off_x, v.hwnd_off_y);
      HRGN clip_rgn = CreateRectRgn(0, 0, hw, hh);
      CombineRgn(rgn, rgn, clip_rgn, RGN_AND);
      DeleteObject(clip_rgn);
    }
    SetWindowRgn(v.hwnd, rgn, FALSE);
  } else {
    SetWindowRgn(v.hwnd, NULL, FALSE);
  }

  if (v.ctl) {
    v.ctl->put_Bounds(RECT{0, 0, vw, vh});
    v.ctl->NotifyParentWindowPositionChanged();
  }
  if (g_gfx.dc) g_gfx.dc->Commit();
}

static void sync_audio(WebViewImpl &v) {
  if (!v.web) return;
  ComPtr<ICoreWebView2_8> w8;
  if (SUCCEEDED(v.web.As(&w8)) && w8) {
    BOOL should_mute = (v.muted || (!v.visible && !v.background_playback)) ? TRUE : FALSE;
    w8->put_IsMuted(should_mute);
  }
}

static void sync_visibility(WebViewImpl &v) {
  if (v.hwnd) ShowWindow(v.hwnd, v.visible ? SW_SHOWNA : SW_HIDE);
  if (v.ctl) {
    v.ctl->put_IsVisible(v.visible ? TRUE : FALSE);
  }
  sync_audio(v);
  if (v.web) {
    ComPtr<ICoreWebView2_3> w3;
    if (SUCCEEDED(v.web.As(&w3)) && w3) {
      if (v.visible || v.background_playback || !v.live_popups.empty()) {
        if (v.suspended) {
          w3->Resume();
          v.suspended = false;
        }
      } else if (!v.suspended) {
        auto self = v.shared_from_this();
        w3->TrySuspend(Callback<ICoreWebView2TrySuspendCompletedHandler>(
                           [self](HRESULT hr, BOOL ok) -> HRESULT {
                             if (SUCCEEDED(hr) && ok && !self->destroyed && !self->visible &&
                                 !self->background_playback && self->live_popups.empty()) {
                               self->suspended = true;
                             }
                             return S_OK;
                           })
                           .Get());
      }
    }
  }
}

static void schedule_state(const std::shared_ptr<WebViewImpl> &v) {
  if (!v || v->destroyed || v->state_scheduled || !v->cb.state) return;
  v->state_scheduled = true;
  later([v]() {
    v->state_scheduled = false;
    if (v->destroyed || !g.on || !v->cb.state) return;
    uint32_t ch = 0;
    if (!v->first_state_sent) {
      if (!v->url.empty()) ch |= IV_WEB_CHANGED_URL;
      if (!v->title.empty()) ch |= IV_WEB_CHANGED_TITLE;
      if (!v->icon_url.empty()) ch |= IV_WEB_CHANGED_ICON;
      if (v->can_go_back || v->can_go_forward) ch |= IV_WEB_CHANGED_HISTORY;
      if (v->loading || v->progress != 0.0) ch |= IV_WEB_CHANGED_LOADING;
      if (v->error != IV_WEB_ERROR_NONE || !v->error_text.empty()) ch |= IV_WEB_CHANGED_ERROR;
      if (v->focused) ch |= IV_WEB_CHANGED_FOCUS;
      if (v->fullscreen) ch |= IV_WEB_CHANGED_FULLSCREEN;
      if (v->audible) ch |= IV_WEB_CHANGED_AUDIBLE;
      v->first_state_sent = true;
    } else {
      if (v->url != v->last_url) ch |= IV_WEB_CHANGED_URL;
      if (v->title != v->last_title) ch |= IV_WEB_CHANGED_TITLE;
      if (v->icon_url != v->last_icon_url) ch |= IV_WEB_CHANGED_ICON;
      if (v->can_go_back != v->last_back || v->can_go_forward != v->last_fwd) ch |= IV_WEB_CHANGED_HISTORY;
      if (v->loading != v->last_loading || v->progress != v->last_progress) ch |= IV_WEB_CHANGED_LOADING;
      if (v->error != v->last_error || v->error_text != v->last_error_text) ch |= IV_WEB_CHANGED_ERROR;
      if (v->focused != v->last_focused) ch |= IV_WEB_CHANGED_FOCUS;
      if (v->fullscreen != v->last_fullscreen) ch |= IV_WEB_CHANGED_FULLSCREEN;
      if (v->audible != v->last_audible) ch |= IV_WEB_CHANGED_AUDIBLE;
    }
    if (!ch) return;
    v->last_url = v->url;
    v->last_title = v->title;
    v->last_icon_url = v->icon_url;
    v->last_back = v->can_go_back;
    v->last_fwd = v->can_go_forward;
    v->last_loading = v->loading;
    v->last_progress = v->progress;
    v->last_error = v->error;
    v->last_error_text = v->error_text;
    v->last_focused = v->focused;
    v->last_fullscreen = v->fullscreen;
    v->last_audible = v->audible;

    iv_web_state st = {};
    st.struct_size = sizeof st;
    st.changed = ch;
    st.url = make_text(v->last_url);
    st.title = make_text(v->last_title);
    st.icon_url = make_text(v->last_icon_url);
    st.progress = v->last_progress;
    st.can_go_back = v->last_back;
    st.can_go_forward = v->last_fwd;
    st.loading = v->last_loading;
    st.error = v->last_error;
    st.error_text = make_text(v->last_error_text);
    st.focused = v->last_focused;
    st.fullscreen = v->last_fullscreen;
    st.audible = v->last_audible;
    IVW_CALL(v->cb.state(v->cb.context, v->handle, &st));
  });
}

static void fire_opened(const std::shared_ptr<WebViewImpl> &v, int32_t err, const std::string &why) {
  if (!v || v->opened_sent || v->destroyed) return;
  v->opened_sent = true;
  if (!v->cb.opened) return;
  later([v, err, why]() {
    if (v->destroyed || !g.on || !v->cb.opened) return;
    IVW_CALL(v->cb.opened(v->cb.context, v->handle, err, make_text(why)));
  });
}

static void clear_asks(const std::shared_ptr<WebViewImpl> &v, bool notify_gone, bool keep_downloads = false) {
  std::vector<AskImpl> removed;
  for (auto it = v->pending_asks.begin(); it != v->pending_asks.end();) {
    if (keep_downloads && it->second.kind == IV_WEB_ASK_DOWNLOAD) {
      ++it;
    } else {
      removed.push_back(std::move(it->second));
      it = v->pending_asks.erase(it);
    }
  }
  for (auto &a : removed) {
    if (a.dl_args) a.dl_args->put_Cancel(TRUE);
    if (a.perm_args) a.perm_args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
    if (a.deferral) a.deferral->Complete();
    if (notify_gone && a.delivered && !v->destroyed && v->cb.ask_gone) {
      uint64_t aid = a.aid;
      later([v, aid]() {
        if (v->destroyed || !g.on || !v->cb.ask_gone) return;
        IVW_CALL(v->cb.ask_gone(v->cb.context, v->handle, aid));
      });
    }
  }
}

static void settle_popup_deferral(WebViewImpl &v, ICoreWebView2 *child_web) {
  auto args = std::move(v.popup_args);
  auto def = std::move(v.popup_deferral);
  if (args) {
    if (child_web) args->put_NewWindow(child_web);
    args->put_Handled(TRUE);
  }
  if (def) def->Complete();
}

static void close_view_engine(const std::shared_ptr<WebViewImpl> &v, DeferredClose *defer = NULL) {
  v->pre_web_cmds.clear();
  v->pending_focus = false;
  clear_asks(v, false);
  settle_popup_deferral(*v, NULL);
  if (v->web) {
    ComPtr<ICoreWebView2_8> w8;
    if (SUCCEEDED(v->web.As(&w8)) && w8) w8->put_IsMuted(TRUE);
    v->web->Stop();
  }
  if (v->ctl) {
    v->ctl->put_IsVisible(FALSE);
    if (defer) {
      // Defer ctl->Close() out of synchronous WebView2 event handler (calling Close() inside NewWindowRequested
      // corrupts WebView2's COM dispatch heap).
      defer->ctl = std::move(v->ctl);
      defer->comp = std::move(v->comp);
      defer->web = std::move(v->web);
    } else {
      v->ctl->Close();
      v->ctl.Reset();
    }
  }
  v->comp.Reset();
  v->web.Reset();
}

static HWND get_parking_hwnd(void) {
  if (!g.parking_hwnd && g.on) {
    g.parking_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, kAnchorClass, L"", WS_POPUP, -32000, -32000,
                                     1, 1, NULL, NULL, GetModuleHandleW(NULL), NULL);
  }
  return g.parking_hwnd;
}

static void destroy_view(std::shared_ptr<WebViewImpl> v) {
  if (!v || v->destroyed) return;
  v->destroyed = true;
  v->closed = true;
  v->pre_web_cmds.clear();
  v->pending_focus = false;

  // If this view is an opener with pending popups still waiting on NewWindowRequested, complete their deferrals
  // before closing this view's controller (closing opener before put_NewWindow/Complete crashes WebView2).
  for (auto &kv : g.views) {
    if (kv.second && kv.second->opener_handle == v->handle && kv.second->popup_deferral) {
      settle_popup_deferral(*kv.second, NULL);
    }
  }
  if (v->opener_handle) {
    auto oit = g.views.find(v->opener_handle);
    if (oit != g.views.end() && oit->second) {
      oit->second->live_popups.erase(v->handle);
    }
  }

  bool defer_in_cb = g.calling > 0 && g.on && g.msg_hwnd;
  bool deferred_close = defer_in_cb && v->ctl != nullptr;
  DeferredClose dc;
  if (deferred_close) {
    dc.tgt = std::move(v->tgt);
    dc.root = std::move(v->root);
    dc.content = std::move(v->content);
  }

  close_view_engine(v, deferred_close ? &dc : NULL);
  v->content.Reset();
  v->bg.Reset();
  v->bg_scale.Reset();
  v->bg_surf.Reset();
  v->clip.Reset();
  v->root.Reset();
  v->tgt.Reset();
  if (g_gfx.dc) g_gfx.dc->Commit();

  if (v->hwnd) {
    SetWindowLongPtrW(v->hwnd, GWLP_USERDATA, 0);
    ShowWindow(v->hwnd, SW_HIDE);
    HWND hw = v->hwnd;
    v->hwnd = NULL;
    if (v->creating_ctl) {
      // Keep the HWND alive on a hidden WS_POPUP parking window (never HWND_MESSAGE) until
      // CreateCoreWebView2CompositionControllerWithOptions finishes.
      if (HWND pk = get_parking_hwnd()) SetParent(hw, pk);
      v->pending_destroy_hwnd = hw;
    } else if (defer_in_cb) {
      if (HWND pk = get_parking_hwnd()) SetParent(hw, pk);
      dc.hwnd = hw;
    } else {
      DestroyWindow(hw);
    }
  }
  if (deferred_close || dc.hwnd) {
    bool was_empty = g.deferred_closes.empty();
    g.deferred_closes.push_back(std::move(dc));
    if (was_empty) later([]() { flush_deferred_closes(); });
  }
  g.views.erase(v->handle);
  if (v->store) {
    v->store->live_views.erase(v->handle);
    auto s = std::move(v->store);
    store_maybe_release(s);
  }
}

// ---- Child HWND window procedure ----

static COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS mouse_vkeys(WPARAM wp) {
  UINT k = GET_KEYSTATE_WPARAM(wp);
  UINT out = 0;
  if (k & MK_LBUTTON) out |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_LEFT_BUTTON;
  if (k & MK_RBUTTON) out |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_RIGHT_BUTTON;
  if (k & MK_SHIFT) out |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_SHIFT;
  if (k & MK_CONTROL) out |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_CONTROL;
  if (k & MK_MBUTTON) out |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_MIDDLE_BUTTON;
  if (k & MK_XBUTTON1) out |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_X_BUTTON1;
  if (k & MK_XBUTTON2) out |= COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_X_BUTTON2;
  return (COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS)out;
}

static LRESULT CALLBACK child_wnd_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
  auto *v = (WebViewImpl *)GetWindowLongPtrW(w, GWLP_USERDATA);
  if (v && !v->destroyed && v->comp) {
    if (m == WM_SETCURSOR && LOWORD(lp) == HTCLIENT) {
      if (v->cursor) {
        SetCursor(v->cursor);
        return TRUE;
      }
    }
    if (m == WM_SETFOCUS) {
      if (v->ctl) v->ctl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
      return 0;
    }
    if (m == WM_GETOBJECT && (LONG)lp == UiaRootObjectId) {
      ComPtr<ICoreWebView2CompositionController2> c2;
      ComPtr<IUnknown> unk;
      ComPtr<IRawElementProviderSimple> prov;
      if (SUCCEEDED(v->comp.As(&c2)) && c2 && SUCCEEDED(c2->get_AutomationProvider(&unk)) && unk &&
          SUCCEEDED(unk.As(&prov)) && prov) {
        return uia_return_provider(w, wp, lp, prov.Get());
      }
    }
    if (m == WM_MOUSELEAVE) {
      v->tracking_mouse = false;
      v->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0,
                              POINT{0, 0});
      return 0;
    }
    if (m == WM_MOUSEWHEEL || m == WM_MOUSEHWHEEL) {
      POINT pt = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
      ScreenToClient(w, &pt);
      pt.x -= v->hwnd_off_x;
      pt.y -= v->hwnd_off_y;
      UINT32 delta = (UINT32)(SHORT)HIWORD(wp);
      v->comp->SendMouseInput(m == WM_MOUSEWHEEL ? COREWEBVIEW2_MOUSE_EVENT_KIND_WHEEL
                                                 : COREWEBVIEW2_MOUSE_EVENT_KIND_HORIZONTAL_WHEEL,
                              mouse_vkeys(wp), delta, pt);
      return 0;
    }
    if (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) {
      if (m == WM_MOUSEMOVE && !v->tracking_mouse) {
        TRACKMOUSEEVENT tme = {sizeof tme, TME_LEAVE, w, 0};
        if (TrackMouseEvent(&tme)) v->tracking_mouse = true;
      }
      POINT pt = {GET_X_LPARAM(lp) - v->hwnd_off_x, GET_Y_LPARAM(lp) - v->hwnd_off_y};
      UINT32 mdata = 0;
      if (m == WM_XBUTTONDOWN || m == WM_XBUTTONUP || m == WM_XBUTTONDBLCLK) mdata = HIWORD(wp);
      v->comp->SendMouseInput((COREWEBVIEW2_MOUSE_EVENT_KIND)m, mouse_vkeys(wp), mdata, pt);
      if (m == WM_LBUTTONDOWN || m == WM_RBUTTONDOWN || m == WM_MBUTTONDOWN || m == WM_XBUTTONDOWN) {
        SetFocus(w);
        SetCapture(w);
      } else if (m == WM_LBUTTONUP || m == WM_RBUTTONUP || m == WM_MBUTTONUP || m == WM_XBUTTONUP) {
        UINT held = GET_KEYSTATE_WPARAM(wp) & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2);
        if (held == 0 && GetCapture() == w) ReleaseCapture();
      }
      return 0;
    }
  }
  return DefWindowProcW(w, m, wp, lp);
}

static LRESULT CALLBACK dispatch_wnd_proc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
  if (m == kMsgTurn) {
    if (!g.on || g.turns.empty()) return 0;
    auto fn = std::move(g.turns.front());
    g.turns.pop_front();
    fn();
    return 0;
  }
  if (m == kMsgWorker) {
    std::function<void()> fn;
    AcquireSRWLockExclusive(&g.worker_lock);
    if (!g.worker_queue.empty()) {
      fn = std::move(g.worker_queue.front());
      g.worker_queue.pop_front();
    }
    ReleaseSRWLockExclusive(&g.worker_lock);
    if (fn && g.on) fn();
    return 0;
  }
  return DefWindowProcW(w, m, wp, lp);
}

static void register_window_classes(void) {
  if (g.classes_registered) return;
  g.classes_registered = true;
  HINSTANCE hi = GetModuleHandleW(NULL);
  WNDCLASSW dc = {};
  dc.hInstance = hi;
  dc.lpfnWndProc = dispatch_wnd_proc;
  dc.lpszClassName = kDispatchClass;
  RegisterClassW(&dc);

  WNDCLASSW cc = {};
  cc.hInstance = hi;
  cc.lpfnWndProc = child_wnd_proc;
  cc.lpszClassName = kChildClass;
  RegisterClassW(&cc);

  WNDCLASSW ac = {};
  ac.hInstance = hi;
  ac.lpfnWndProc = DefWindowProcW;
  ac.lpszClassName = kAnchorClass;
  RegisterClassW(&ac);
}

static bool init_view_hwnd(WebViewImpl &v) {
  if (!ensure_gfx()) return false;
  v.hwnd = CreateWindowExW(WS_EX_NOREDIRECTIONBITMAP, kChildClass, L"",
                           WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN | (v.visible ? WS_VISIBLE : 0), 0, 0, 1, 1,
                           v.parent_hwnd, NULL, GetModuleHandleW(NULL), NULL);
  if (!v.hwnd) return false;
  SetWindowLongPtrW(v.hwnd, GWLP_USERDATA, (LONG_PTR)&v);

  if (FAILED(g_gfx.dc->CreateTargetForHwnd(v.hwnd, TRUE, &v.tgt)) || !v.tgt ||
      FAILED(g_gfx.dc->CreateVisual(&v.root)) || !v.root || FAILED(g_gfx.dc->CreateVisual(&v.bg)) || !v.bg ||
      FAILED(g_gfx.dc->CreateVisual(&v.content)) || !v.content ||
      FAILED(g_gfx.dc->CreateRectangleClip(&v.clip)) || !v.clip ||
      FAILED(g_gfx.dc->CreateScaleTransform(&v.bg_scale)) || !v.bg_scale) {
    DestroyWindow(v.hwnd);
    v.hwnd = NULL;
    return false;
  }
  v.bg_scale->SetCenterX(0.0f);
  v.bg_scale->SetCenterY(0.0f);
  v.bg->SetTransform(v.bg_scale.Get());
  v.bg->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR);
  v.bg_surf = make_solid_surface(v.background_rgba);
  if (v.bg_surf) v.bg->SetContent(v.bg_surf.Get());
  v.root->SetClip(v.clip.Get());
  v.root->AddVisual(v.bg.Get(), FALSE, NULL);
  v.root->AddVisual(v.content.Get(), TRUE, v.bg.Get());
  v.tgt->SetRoot(v.root.Get());
  apply_place(v);
  return true;
}

// ---- WebView2 event wiring ----

static uint32_t map_perm_kind(COREWEBVIEW2_PERMISSION_KIND k) {
  switch (k) {
    case COREWEBVIEW2_PERMISSION_KIND_CAMERA: return IV_WEB_PERMIT_CAMERA;
    case COREWEBVIEW2_PERMISSION_KIND_MICROPHONE: return IV_WEB_PERMIT_MICROPHONE;
    case COREWEBVIEW2_PERMISSION_KIND_GEOLOCATION: return IV_WEB_PERMIT_LOCATION;
    case COREWEBVIEW2_PERMISSION_KIND_NOTIFICATIONS: return IV_WEB_PERMIT_NOTIFICATIONS;
    case COREWEBVIEW2_PERMISSION_KIND_CLIPBOARD_READ: return IV_WEB_PERMIT_CLIPBOARD_READ;
    default: return IV_WEB_PERMIT_OTHER;
  }
}

static void handle_permission(const std::shared_ptr<WebViewImpl> &v, ICoreWebView2PermissionRequestedEventArgs *args,
                              bool main_frame) {
  if (!v || v->destroyed || !args) return;
  COREWEBVIEW2_PERMISSION_KIND pk = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
  args->get_PermissionKind(&pk);
  uint32_t perm_bit = map_perm_kind(pk);
  LPWSTR uri_w = NULL;
  args->get_Uri(&uri_w);
  std::string uri = to_utf8(uri_w);
  CoTaskMemFree(uri_w);
  BOOL user = FALSE;
  args->get_IsUserInitiated(&user);

  if (!(v->asks & IV_WEB_ASK_PERMISSION) || !v->cb.ask) {
    args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
    vlog("view %llu: permission %u refused (not taken)", (unsigned long long)v->handle, (unsigned)perm_bit);
    return;
  }
  ComPtr<ICoreWebView2Deferral> def;
  if (FAILED(args->GetDeferral(&def)) || !def) {
    args->put_State(COREWEBVIEW2_PERMISSION_STATE_DENY);
    return;
  }
  AskImpl a;
  a.aid = ++g.last_id;
  a.kind = IV_WEB_ASK_PERMISSION;
  a.deferral = def;
  a.perm_args = args;
  uint64_t aid = a.aid;
  v->pending_asks[aid] = std::move(a);

  std::string orig = origin_of_url(uri);
  later([v, aid, orig, main_frame, user, perm_bit]() {
    if (v->destroyed || !g.on || !v->cb.ask) return;
    auto ait = v->pending_asks.find(aid);
    if (ait == v->pending_asks.end()) return;
    ait->second.delivered = true;
    iv_web_ask q = {};
    q.struct_size = sizeof q;
    q.kind = IV_WEB_ASK_PERMISSION;
    q.id = aid;
    q.origin = make_text(orig);
    q.main_frame = main_frame ? 1 : 0;
    q.user_gesture = user ? 1 : 0;
    q.permissions = perm_bit;
    q.size = -1;
    IVW_CALL(v->cb.ask(v->cb.context, v->handle, &q));
  });
}

static uint32_t ask_kinds_win(void);
static void create_view_controller(const std::shared_ptr<WebViewImpl> &v);

static void wire_webview(const std::shared_ptr<WebViewImpl> &v, ICoreWebView2CompositionController *cc) {
  if (!v || v->destroyed || !cc) return;
  v->comp = cc;
  v->comp.As(&v->ctl);
  if (!v->ctl || FAILED(v->ctl->get_CoreWebView2(&v->web)) || !v->web) {
    fire_opened(v, IV_WEB_ERROR_CREATE, "WebView2 core unavailable");
    return;
  }

  v->comp->put_RootVisualTarget(v->content.Get());

  // Default background color
  ComPtr<ICoreWebView2Controller2> c2;
  if (SUCCEEDED(v->ctl.As(&c2)) && c2) {
    COREWEBVIEW2_COLOR col = {
        (BYTE)(v->background_rgba & 0xFFu),
        (BYTE)((v->background_rgba >> 24) & 0xFFu),
        (BYTE)((v->background_rgba >> 16) & 0xFFu),
        (BYTE)((v->background_rgba >> 8) & 0xFFu),
    };
    c2->put_DefaultBackgroundColor(col);
  }

  // External drops
  ComPtr<ICoreWebView2Controller4> c4;
  if (SUCCEEDED(v->ctl.As(&c4)) && c4) {
    c4->put_AllowExternalDrop(v->accept_drops ? TRUE : FALSE);
  }

  // Settings
  ComPtr<ICoreWebView2Settings> st;
  if (SUCCEEDED(v->web->get_Settings(&st)) && st) {
    st->put_AreDefaultScriptDialogsEnabled(FALSE);
    st->put_AreDefaultContextMenusEnabled((v->engine_ui & IV_WEB_UI_CONTEXT_MENU) ? TRUE : FALSE);
    st->put_AreDevToolsEnabled((v->engine_ui & IV_WEB_UI_DEVELOPER_TOOLS) ? TRUE : FALSE);
    st->put_IsStatusBarEnabled((v->engine_ui & IV_WEB_UI_STATUS) ? TRUE : FALSE);
    st->put_IsBuiltInErrorPageEnabled((v->engine_ui & IV_WEB_UI_ERROR_PAGE) ? TRUE : FALSE);
    ComPtr<ICoreWebView2Settings2> s2;
    if (SUCCEEDED(st.As(&s2)) && s2 && !v->user_agent.empty()) {
      std::wstring wua;
      if (from_text_wide(make_text(v->user_agent), wua)) s2->put_UserAgent(wua.c_str());
    }
    ComPtr<ICoreWebView2Settings3> s3;
    if (SUCCEEDED(st.As(&s3)) && s3) {
      s3->put_AreBrowserAcceleratorKeysEnabled((v->engine_ui & IV_WEB_UI_KEYS) ? TRUE : FALSE);
    }
    ComPtr<ICoreWebView2Settings4> s4;
    if (SUCCEEDED(st.As(&s4)) && s4) {
      BOOL af = (v->engine_ui & IV_WEB_UI_AUTOFILL) ? TRUE : FALSE;
      s4->put_IsGeneralAutofillEnabled(af);
      s4->put_IsPasswordAutosaveEnabled(af);
    }
    ComPtr<ICoreWebView2Settings6> s6;
    if (SUCCEEDED(st.As(&s6)) && s6) {
      s6->put_IsSwipeNavigationEnabled((v->engine_ui & IV_WEB_UI_SWIPE) ? TRUE : FALSE);
    }
  }

  EventRegistrationToken tok = {};

  // Cursor
  v->comp->add_CursorChanged(
      Callback<ICoreWebView2CursorChangedEventHandler>([v](ICoreWebView2CompositionController *c, IUnknown *) -> HRESULT {
        if (v->destroyed) return S_OK;
        HCURSOR cur = NULL;
        if (SUCCEEDED(c->get_Cursor(&cur))) v->cursor = cur;
        return S_OK;
      }).Get(),
      &tok);

  // Focus
  v->ctl->add_GotFocus(
      Callback<ICoreWebView2FocusChangedEventHandler>([v](ICoreWebView2Controller *, IUnknown *) -> HRESULT {
        if (v->destroyed) return S_OK;
        for (auto &kv : g.views) {
          if (kv.second) kv.second->pending_focus = false;
        }
        v->focused = 1;
        schedule_state(v);
        return S_OK;
      }).Get(),
      &tok);
  v->ctl->add_LostFocus(
      Callback<ICoreWebView2FocusChangedEventHandler>([v](ICoreWebView2Controller *, IUnknown *) -> HRESULT {
        if (v->destroyed) return S_OK;
        v->focused = 0;
        schedule_state(v);
        return S_OK;
      }).Get(),
      &tok);
  v->ctl->add_MoveFocusRequested(
      Callback<ICoreWebView2MoveFocusRequestedEventHandler>(
          [v](ICoreWebView2Controller *, ICoreWebView2MoveFocusRequestedEventArgs *args) -> HRESULT {
            if (v->destroyed || !args) return S_OK;
            COREWEBVIEW2_MOVE_FOCUS_REASON reason = COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC;
            args->get_Reason(&reason);
            int32_t dir = 0;
            if (reason == COREWEBVIEW2_MOVE_FOCUS_REASON_NEXT) dir = 1;
            else if (reason == COREWEBVIEW2_MOVE_FOCUS_REASON_PREVIOUS) dir = -1;
            if (dir && v->cb.leave_focus) {
              args->put_Handled(TRUE);
              later([v, dir]() {
                if (v->destroyed || !g.on || !v->cb.leave_focus) return;
                IVW_CALL(v->cb.leave_focus(v->cb.context, v->handle, dir));
              });
            }
            return S_OK;
          })
          .Get(),
      &tok);

  // AcceleratorKeyPressed (BEFORE_PAGE)
  v->ctl->add_AcceleratorKeyPressed(
      Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
          [v](ICoreWebView2Controller *, ICoreWebView2AcceleratorKeyPressedEventArgs *args) -> HRESULT {
            if (v->destroyed || !args || !v->cb.key) return S_OK;
            COREWEBVIEW2_KEY_EVENT_KIND kind = COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN;
            UINT vk = 0;
            COREWEBVIEW2_PHYSICAL_KEY_STATUS pks = {};
            args->get_KeyEventKind(&kind);
            args->get_VirtualKey(&vk);
            args->get_PhysicalKeyStatus(&pks);
            iv_web_key k = {};
            k.struct_size = sizeof k;
            k.phase = IV_WEB_KEY_BEFORE_PAGE;
            k.key_code = vk;
            k.mods = ((GetKeyState(VK_SHIFT) & 0x8000) ? IV_WEB_MOD_SHIFT : 0) |
                     ((GetKeyState(VK_CONTROL) & 0x8000) ? IV_WEB_MOD_CONTROL : 0) |
                     ((GetKeyState(VK_MENU) & 0x8000) ? IV_WEB_MOD_ALT : 0) |
                     (((GetKeyState(VK_LWIN) & 0x8000) || (GetKeyState(VK_RWIN) & 0x8000)) ? IV_WEB_MOD_COMMAND : 0);
            k.down = (kind == COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN || kind == COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN)
                         ? 1
                         : 0;
            k.repeat = (k.down && pks.WasKeyDown) ? 1 : 0;
            std::string key_utf8;
            UINT ch = MapVirtualKeyW(vk, MAPVK_VK_TO_CHAR) & 0xFFFFu;
            if (ch >= 0x20 && ch != 0x7F) {
              wchar_t wc = (wchar_t)towlower((wint_t)ch);
              key_utf8 = to_utf8(&wc, 1);
            }
            k.key = make_text(key_utf8);
            int32_t taken = 0;
            IVW_CALL(taken = v->cb.key(v->cb.context, v->handle, &k));
            if (v->destroyed || taken) args->put_Handled(TRUE);
            return S_OK;
          })
          .Get(),
      &tok);

  // NavigationStarting
  v->web->add_NavigationStarting(
      Callback<ICoreWebView2NavigationStartingEventHandler>(
          [v](ICoreWebView2 *, ICoreWebView2NavigationStartingEventArgs *args) -> HRESULT {
            if (v->destroyed || !args) return S_OK;
            LPWSTR uw = NULL;
            args->get_Uri(&uw);
            std::string u = to_utf8(uw);
            CoTaskMemFree(uw);
            UINT64 nav_id = 0;
            args->get_NavigationId(&nav_id);
            BOOL user = FALSE, redir = FALSE;
            args->get_IsUserInitiated(&user);
            args->get_IsRedirected(&redir);
            v->nav_urls[nav_id] = u;
            if (!redir) v->nav_gestures[nav_id] = (user != FALSE);
            bool eff_user = user != FALSE || (v->nav_gestures.count(nav_id) && v->nav_gestures[nav_id]);

            if (v->cb.navigate) {
              iv_web_navigation nav = {};
              nav.struct_size = sizeof nav;
              nav.user_gesture = eff_user ? 1 : 0;
              nav.redirect = redir ? 1 : 0;
              nav.url = make_text(u);
              int32_t cancel = 0;
              IVW_CALL(cancel = v->cb.navigate(v->cb.context, v->handle, &nav));
              if (v->destroyed) {
                args->put_Cancel(TRUE);
                return S_OK;
              }
              if (cancel) {
                args->put_Cancel(TRUE);
                v->nav_urls.erase(nav_id);
                v->nav_gestures.erase(nav_id);
                if (!v->opened_sent) fire_opened(v, IV_WEB_ERROR_LOAD, "navigation cancelled");
                return S_OK;
              }
            }
            v->nav_started_once = true;
            v->loading = 1;
            v->progress = 0.1;
            schedule_state(v);
            return S_OK;
          })
          .Get(),
      &tok);

  // ContentLoading
  v->web->add_ContentLoading(
      Callback<ICoreWebView2ContentLoadingEventHandler>(
          [v](ICoreWebView2 *w, ICoreWebView2ContentLoadingEventArgs *args) -> HRESULT {
            if (v->destroyed || !args) return S_OK;
            UINT64 nav_id = 0;
            BOOL is_err = FALSE;
            args->get_NavigationId(&nav_id);
            args->get_IsErrorPage(&is_err);
            v->content_nav = nav_id;
            v->content_error = is_err != FALSE;
            clear_asks(v, true, /*keep_downloads=*/true);
            if (!v->content_error) {
              LPWSTR sw = NULL;
              if (SUCCEEDED(w->get_Source(&sw)) && sw) {
                v->url = to_utf8(sw);
                CoTaskMemFree(sw);
              }
              v->error = IV_WEB_ERROR_NONE;
              v->error_text.clear();
              v->progress = 0.5;
              fire_opened(v, IV_WEB_ERROR_NONE, "");
              schedule_state(v);
            }
            return S_OK;
          })
          .Get(),
      &tok);

  // SourceChanged (same-document navigations)
  v->web->add_SourceChanged(
      Callback<ICoreWebView2SourceChangedEventHandler>(
          [v](ICoreWebView2 *w, ICoreWebView2SourceChangedEventArgs *args) -> HRESULT {
            if (v->destroyed || !args) return S_OK;
            BOOL same_doc = FALSE;
            args->get_IsNewDocument(&same_doc);
            if (!same_doc && !v->content_error) {
              LPWSTR sw = NULL;
              if (SUCCEEDED(w->get_Source(&sw)) && sw) {
                v->url = to_utf8(sw);
                CoTaskMemFree(sw);
                schedule_state(v);
              }
            }
            return S_OK;
          })
          .Get(),
      &tok);

  // NavigationCompleted
  v->web->add_NavigationCompleted(
      Callback<ICoreWebView2NavigationCompletedEventHandler>(
          [v](ICoreWebView2 *w, ICoreWebView2NavigationCompletedEventArgs *args) -> HRESULT {
            if (v->destroyed || !args) return S_OK;
            UINT64 nav_id = 0;
            BOOL ok = FALSE;
            COREWEBVIEW2_WEB_ERROR_STATUS status = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
            args->get_NavigationId(&nav_id);
            args->get_IsSuccess(&ok);
            args->get_WebErrorStatus(&status);
            v->nav_urls.erase(nav_id);
            v->nav_gestures.erase(nav_id);
            v->loading = 0;
            v->progress = 1.0;
            if (ok) {
              LPWSTR sw = NULL;
              if (SUCCEEDED(w->get_Source(&sw)) && sw) {
                v->url = to_utf8(sw);
                CoTaskMemFree(sw);
              }
              v->error = IV_WEB_ERROR_NONE;
              v->error_text.clear();
              fire_opened(v, IV_WEB_ERROR_NONE, "");
            } else if (status != COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED) {
              v->error = IV_WEB_ERROR_LOAD;
              v->error_text = "load failed (" + std::to_string((int)status) + ")";
              fire_opened(v, IV_WEB_ERROR_LOAD, v->error_text);
            }
            schedule_state(v);
            return S_OK;
          })
          .Get(),
      &tok);

  // HistoryChanged
  v->web->add_HistoryChanged(
      Callback<ICoreWebView2HistoryChangedEventHandler>([v](ICoreWebView2 *w, IUnknown *) -> HRESULT {
        if (v->destroyed) return S_OK;
        BOOL b = FALSE, f = FALSE;
        w->get_CanGoBack(&b);
        w->get_CanGoForward(&f);
        v->can_go_back = b ? 1 : 0;
        v->can_go_forward = f ? 1 : 0;
        schedule_state(v);
        return S_OK;
      }).Get(),
      &tok);

  // DocumentTitleChanged
  v->web->add_DocumentTitleChanged(
      Callback<ICoreWebView2DocumentTitleChangedEventHandler>([v](ICoreWebView2 *w, IUnknown *) -> HRESULT {
        if (v->destroyed) return S_OK;
        LPWSTR tw = NULL;
        if (SUCCEEDED(w->get_DocumentTitle(&tw)) && tw) {
          v->title = to_utf8(tw);
          CoTaskMemFree(tw);
          schedule_state(v);
        }
        return S_OK;
      }).Get(),
      &tok);

  // ContainsFullScreenElementChanged
  v->web->add_ContainsFullScreenElementChanged(
      Callback<ICoreWebView2ContainsFullScreenElementChangedEventHandler>([v](ICoreWebView2 *w, IUnknown *) -> HRESULT {
        if (v->destroyed) return S_OK;
        BOOL fs = FALSE;
        w->get_ContainsFullScreenElement(&fs);
        v->fullscreen = fs ? 1 : 0;
        schedule_state(v);
        return S_OK;
      }).Get(),
      &tok);

  // FaviconChanged
  ComPtr<ICoreWebView2_15> w15;
  if (SUCCEEDED(v->web.As(&w15)) && w15) {
    w15->add_FaviconChanged(
        Callback<ICoreWebView2FaviconChangedEventHandler>([v](ICoreWebView2 *w, IUnknown *) -> HRESULT {
          if (v->destroyed) return S_OK;
          ComPtr<ICoreWebView2_15> f15;
          LPWSTR fw = NULL;
          if (SUCCEEDED(w->QueryInterface(IID_PPV_ARGS(&f15))) && f15 && SUCCEEDED(f15->get_FaviconUri(&fw)) && fw) {
            v->icon_url = to_utf8(fw);
            CoTaskMemFree(fw);
            schedule_state(v);
          }
          return S_OK;
        }).Get(),
        &tok);
  }

  // IsDocumentPlayingAudioChanged
  ComPtr<ICoreWebView2_8> w8;
  if (SUCCEEDED(v->web.As(&w8)) && w8) {
    w8->add_IsDocumentPlayingAudioChanged(
        Callback<ICoreWebView2IsDocumentPlayingAudioChangedEventHandler>([v](ICoreWebView2 *w, IUnknown *) -> HRESULT {
          if (v->destroyed) return S_OK;
          ComPtr<ICoreWebView2_8> a8;
          BOOL playing = FALSE;
          if (SUCCEEDED(w->QueryInterface(IID_PPV_ARGS(&a8))) && a8 &&
              SUCCEEDED(a8->get_IsDocumentPlayingAudio(&playing))) {
            v->audible = playing ? 1 : 0;
            schedule_state(v);
          }
          return S_OK;
        }).Get(),
        &tok);
  }

  // ProcessFailed
  v->web->add_ProcessFailed(
      Callback<ICoreWebView2ProcessFailedEventHandler>(
          [v](ICoreWebView2 *, ICoreWebView2ProcessFailedEventArgs *args) -> HRESULT {
            if (v->destroyed || !args) return S_OK;
            COREWEBVIEW2_PROCESS_FAILED_KIND pk = COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED;
            args->get_ProcessFailedKind(&pk);
            if (pk == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) {
              v->error = IV_WEB_ERROR_BROWSER_GONE;
              v->error_text = "browser process exited";
              v->loading = 0;
              fire_opened(v, IV_WEB_ERROR_BROWSER_GONE, v->error_text);
              schedule_state(v);
            } else if (pk == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_EXITED) {
              v->error = IV_WEB_ERROR_RENDERER_GONE;
              v->error_text = "renderer process exited";
              v->loading = 0;
              fire_opened(v, IV_WEB_ERROR_RENDERER_GONE, v->error_text);
              schedule_state(v);
            } else if (pk == COREWEBVIEW2_PROCESS_FAILED_KIND_RENDER_PROCESS_UNRESPONSIVE) {
              v->error = IV_WEB_ERROR_UNRESPONSIVE;
              v->error_text = "renderer unresponsive";
              schedule_state(v);
            }
            return S_OK;
          })
          .Get(),
      &tok);

  // ScriptDialogOpening
  v->web->add_ScriptDialogOpening(
      Callback<ICoreWebView2ScriptDialogOpeningEventHandler>(
          [v](ICoreWebView2 *, ICoreWebView2ScriptDialogOpeningEventArgs *args) -> HRESULT {
            if (v->destroyed || !args) return S_OK;
            COREWEBVIEW2_SCRIPT_DIALOG_KIND dk = COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT;
            args->get_Kind(&dk);
            uint32_t kind = 0;
            switch (dk) {
              case COREWEBVIEW2_SCRIPT_DIALOG_KIND_ALERT: kind = IV_WEB_ASK_ALERT; break;
              case COREWEBVIEW2_SCRIPT_DIALOG_KIND_CONFIRM: kind = IV_WEB_ASK_CONFIRM; break;
              case COREWEBVIEW2_SCRIPT_DIALOG_KIND_PROMPT: kind = IV_WEB_ASK_PROMPT; break;
              case COREWEBVIEW2_SCRIPT_DIALOG_KIND_BEFOREUNLOAD: kind = IV_WEB_ASK_LEAVE_PAGE; break;
            }
            if (!(v->asks & kind) || !v->cb.ask) {
              if (kind == IV_WEB_ASK_LEAVE_PAGE) args->Accept();
              vlog("view %llu: dialog %u closed (not taken)", (unsigned long long)v->handle, (unsigned)kind);
              return S_OK;
            }
            ComPtr<ICoreWebView2Deferral> def;
            if (FAILED(args->GetDeferral(&def)) || !def) return S_OK;
            LPWSTR uw = NULL, mw = NULL, dw = NULL;
            args->get_Uri(&uw);
            args->get_Message(&mw);
            args->get_DefaultText(&dw);
            std::string orig = origin_of_url(to_utf8(uw));
            std::string msg = to_utf8(mw);
            std::string init = to_utf8(dw);
            CoTaskMemFree(uw);
            CoTaskMemFree(mw);
            CoTaskMemFree(dw);

            AskImpl a;
            a.aid = ++g.last_id;
            a.kind = kind;
            a.deferral = def;
            a.dialog_args = args;
            uint64_t aid = a.aid;
            v->pending_asks[aid] = std::move(a);

            later([v, aid, kind, orig, msg, init]() {
              if (v->destroyed || !g.on || !v->cb.ask) return;
              auto ait = v->pending_asks.find(aid);
              if (ait == v->pending_asks.end()) return;
              ait->second.delivered = true;
              iv_web_ask q = {};
              q.struct_size = sizeof q;
              q.kind = kind;
              q.id = aid;
              q.origin = make_text(orig);
              q.main_frame = 1;
              q.text = make_text(msg);
              q.initial = make_text(init);
              q.size = -1;
              IVW_CALL(v->cb.ask(v->cb.context, v->handle, &q));
            });
            return S_OK;
          })
          .Get(),
      &tok);

  // PermissionRequested (main frame + subframes)
  v->web->add_PermissionRequested(
      Callback<ICoreWebView2PermissionRequestedEventHandler>(
          [v](ICoreWebView2 *, ICoreWebView2PermissionRequestedEventArgs *args) -> HRESULT {
            handle_permission(v, args, true);
            return S_OK;
          })
          .Get(),
      &tok);
  ComPtr<ICoreWebView2_4> w4;
  if (SUCCEEDED(v->web.As(&w4)) && w4) {
    w4->add_FrameCreated(
        Callback<ICoreWebView2FrameCreatedEventHandler>(
            [v](ICoreWebView2 *, ICoreWebView2FrameCreatedEventArgs *args) -> HRESULT {
              if (v->destroyed || !args) return S_OK;
              ComPtr<ICoreWebView2Frame> fr;
              ComPtr<ICoreWebView2Frame4> fr4;
              if (SUCCEEDED(args->get_Frame(&fr)) && fr && SUCCEEDED(fr.As(&fr4)) && fr4) {
                EventRegistrationToken ft = {};
                fr4->add_PermissionRequested(
                    Callback<ICoreWebView2FramePermissionRequestedEventHandler>(
                        [v](ICoreWebView2Frame *, ICoreWebView2PermissionRequestedEventArgs2 *a2) -> HRESULT {
                          handle_permission(v, a2, false);
                          return S_OK;
                        })
                        .Get(),
                    &ft);
              }
              return S_OK;
            })
            .Get(),
        &tok);

    // DownloadStarting
    w4->add_DownloadStarting(
        Callback<ICoreWebView2DownloadStartingEventHandler>(
            [v](ICoreWebView2 *, ICoreWebView2DownloadStartingEventArgs *args) -> HRESULT {
              if (v->destroyed || !args) return S_OK;
              args->put_Handled(TRUE);
              if (!(v->asks & IV_WEB_ASK_DOWNLOAD) || !v->cb.ask) {
                args->put_Cancel(TRUE);
                vlog("view %llu: download cancelled (not taken)", (unsigned long long)v->handle);
                return S_OK;
              }
              ComPtr<ICoreWebView2Deferral> def;
              ComPtr<ICoreWebView2DownloadOperation> op;
              if (FAILED(args->GetDeferral(&def)) || !def || FAILED(args->get_DownloadOperation(&op)) || !op) {
                args->put_Cancel(TRUE);
                return S_OK;
              }
              LPWSTR uw = NULL, mw = NULL, rw = NULL;
              op->get_Uri(&uw);
              op->get_MimeType(&mw);
              args->get_ResultFilePath(&rw);
              INT64 total = -1;
              op->get_TotalBytesToReceive(&total);
              std::string url = to_utf8(uw);
              std::string mime = to_utf8(mw);
              std::string suggested = to_utf8(rw);
              size_t sl = suggested.find_last_of("\\/");
              if (sl != std::string::npos) suggested = suggested.substr(sl + 1);
              CoTaskMemFree(uw);
              CoTaskMemFree(mw);
              CoTaskMemFree(rw);

              AskImpl a;
              a.aid = ++g.last_id;
              a.kind = IV_WEB_ASK_DOWNLOAD;
              a.deferral = def;
              a.dl_op = op;
              a.dl_args = args;
              uint64_t aid = a.aid;
              v->pending_asks[aid] = std::move(a);

              std::string orig = origin_of_url(url);
              later([v, aid, orig, url, suggested, mime, total]() {
                if (v->destroyed || !g.on || !v->cb.ask) return;
                auto ait = v->pending_asks.find(aid);
                if (ait == v->pending_asks.end()) return;
                ait->second.delivered = true;
                iv_web_ask q = {};
                q.struct_size = sizeof q;
                q.kind = IV_WEB_ASK_DOWNLOAD;
                q.id = aid;
                q.origin = make_text(orig);
                q.main_frame = 1;
                q.url = make_text(url);
                q.suggested_name = make_text(suggested);
                q.mime = make_text(mime);
                q.size = total;
                IVW_CALL(v->cb.ask(v->cb.context, v->handle, &q));
              });
              return S_OK;
            })
            .Get(),
        &tok);
  }

  // NewWindowRequested (popup or new_window)
  v->web->add_NewWindowRequested(
      Callback<ICoreWebView2NewWindowRequestedEventHandler>(
          [v](ICoreWebView2 *, ICoreWebView2NewWindowRequestedEventArgs *args) -> HRESULT {
            if (v->destroyed || !args) return S_OK;
            LPWSTR uw = NULL;
            args->get_Uri(&uw);
            std::string url = to_utf8(uw);
            CoTaskMemFree(uw);
            BOOL user = FALSE;
            args->get_IsUserInitiated(&user);

            if (!v->cb.popup) {
              args->put_Handled(TRUE);
              if (v->cb.new_window) {
                later([v, url, user]() {
                  if (v->destroyed || !g.on || !v->cb.new_window) return;
                  iv_web_navigation nav = {};
                  nav.struct_size = sizeof nav;
                  nav.user_gesture = user ? 1 : 0;
                  nav.url = make_text(url);
                  IVW_CALL(v->cb.new_window(v->cb.context, v->handle, &nav));
                });
              }
              return S_OK;
            }

            // Popup requested: allocate handle, call popup synchronously
            uint64_t child_handle = ++g.last_id;
            iv_web_popup_request req = {};
            req.struct_size = sizeof req;
            req.user_gesture = user ? 1 : 0;
            req.view = child_handle;
            req.url = make_text(url);
            std::string pname;
            ComPtr<ICoreWebView2NewWindowRequestedEventArgs2> a2;
            if (SUCCEEDED(args->QueryInterface(IID_PPV_ARGS(&a2))) && a2) {
              LPWSTR nw = NULL;
              if (SUCCEEDED(a2->get_Name(&nw)) && nw) {
                pname = to_utf8(nw);
                CoTaskMemFree(nw);
                if (!pname.empty()) {
                  req.known |= IV_WEB_POPUP_NAME;
                  req.name = make_text(pname);
                }
              }
            }
            ComPtr<ICoreWebView2WindowFeatures> wf;
            if (SUCCEEDED(args->get_WindowFeatures(&wf)) && wf) {
              BOOL has_pos = FALSE, has_sz = FALSE;
              UINT32 lx = 0, ly = 0, lw = 0, lh = 0;
              if (SUCCEEDED(wf->get_HasPosition(&has_pos)) && has_pos) {
                wf->get_Left(&lx);
                wf->get_Top(&ly);
                req.known |= IV_WEB_POPUP_POSITION;
                req.x = (double)lx;
                req.y = (double)ly;
              }
              if (SUCCEEDED(wf->get_HasSize(&has_sz)) && has_sz) {
                wf->get_Width(&lw);
                wf->get_Height(&lh);
                req.known |= IV_WEB_POPUP_SIZE;
                req.width = (double)lw;
                req.height = (double)lh;
              }
            }

            iv_web_place pplace = {};
            pplace.struct_size = sizeof pplace;
            iv_web_popup pop = {};
            pop.struct_size = sizeof pop;
            pop.place = &pplace;
            int32_t accept = 0;
            IVW_CALL(accept = v->cb.popup(v->cb.context, v->handle, &req, &pop));
            if (!accept) {
              args->put_Handled(TRUE);
              return S_OK;
            }

            auto child = std::make_shared<WebViewImpl>();
            child->handle = child_handle;
            child->visible = pop.visible != 0;
            child->parent_hwnd = (HWND)pop.parent;
            child->asks = pop.asks;
            child->engine_ui = pop.engine_ui;
            child->muted = pop.muted != 0;
            child->background_playback = pop.background_playback != 0;
            child->accept_drops = pop.accept_drops != 0;
            child->soft_corners = pop.soft_corners != 0;
            child->background_rgba = pop.background_rgba;

            bool cb_ok = true;
            if (pop.callbacks) {
              if (!read_struct(child->cb, pop.callbacks, IVW_FIRST(iv_web_callbacks, close_asked)) ||
                  child->cb.abi_version != IV_WEB_ABI_V1) {
                child->cb = {};
                cb_ok = false;
              }
            }
            bool place_ok = pop.place && read_struct(child->place, pop.place, IVW_FIRST(iv_web_place, clip_height)) &&
                            valid_place(child->place);
            bool asks_ok = !(child->asks & ~ask_kinds_win()) && (!child->asks || child->cb.ask != NULL);

            if (v->destroyed || v->closed || !v->store) {
              args->put_Handled(TRUE);
              child->closed = true;
              g.views[child->handle] = child;
              fire_opened(child, IV_WEB_ERROR_CREATE, "opener destroyed");
              return S_OK;
            }

            ComPtr<ICoreWebView2Deferral> def;
            if (FAILED(args->GetDeferral(&def)) || !def) {
              args->put_Handled(TRUE);
              child->closed = true;
              g.views[child->handle] = child;
              fire_opened(child, IV_WEB_ERROR_CREATE, "popup deferral unavailable");
              return S_OK;
            }
            child->store = v->store;
            child->user_agent = v->user_agent;
            child->opener_handle = v->handle;
            child->popup_args = args;
            child->popup_deferral = def;

            g.views[child->handle] = child;
            child->store->live_views.insert(child->handle);
            v->live_popups.insert(child->handle);

            if (!cb_ok || !place_ok || !asks_ok || !child->parent_hwnd || !IsWindow(child->parent_hwnd) ||
                !init_view_hwnd(*child)) {
              child->closed = true;
              settle_popup_deferral(*child, NULL);
              fire_opened(child, IV_WEB_ERROR_CREATE, "popup options invalid");
              return S_OK;
            }
            create_view_controller(child);
            return S_OK;
          })
          .Get(),
      &tok);

  // WindowCloseRequested
  v->web->add_WindowCloseRequested(
      Callback<ICoreWebView2WindowCloseRequestedEventHandler>([v](ICoreWebView2 *, IUnknown *) -> HRESULT {
        if (v->destroyed) return S_OK;
        if (v->cb.close_asked) {
          later([v]() {
            if (v->destroyed || !g.on || !v->cb.close_asked) return;
            IVW_CALL(v->cb.close_asked(v->cb.context, v->handle));
          });
        } else {
          vlog("view %llu: window.close ignored (no close_asked)", (unsigned long long)v->handle);
        }
        return S_OK;
      }).Get(),
      &tok);

  // Apply initial zoom, place, visibility, audio
  if (v->zoom != 1.0) v->ctl->put_ZoomFactor(v->zoom);
  apply_place(*v);
  sync_visibility(*v);
  if (v->pending_focus && v->visible) {
    v->pending_focus = false;
    SetFocus(v->hwnd);
    v->ctl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
  }

  // If this view is a popup, hand it to the opener's NewWindowRequested deferral now!
  if (v->popup_deferral) {
    v->first_nav_started = true;
    settle_popup_deferral(*v, v->web.Get());
  } else {
    auto start_nav = [v]() {
      if (v->destroyed || v->closed || !v->web) return;
      v->first_nav_started = true;
      std::string target = v->initial_url.empty() ? "about:blank" : v->initial_url;
      std::wstring wurl;
      if (from_text_wide(make_text(target), wurl)) {
        HRESULT nhr = v->web->Navigate(wurl.c_str());
        if (FAILED(nhr)) {
          v->error = IV_WEB_ERROR_LOAD;
          v->error_text = "invalid url";
          v->loading = 0;
          fire_opened(v, IV_WEB_ERROR_LOAD, v->error_text);
          schedule_state(v);
        }
      } else {
        v->error = IV_WEB_ERROR_LOAD;
        v->error_text = "invalid url";
        v->loading = 0;
        fire_opened(v, IV_WEB_ERROR_LOAD, v->error_text);
        schedule_state(v);
      }
      auto cmds = std::move(v->pre_web_cmds);
      v->pre_web_cmds.clear();
      for (auto &fn : cmds) {
        if (v->destroyed || v->closed) break;
        later(std::move(fn));
      }
    };
    if (!v->initial_cookies.empty()) {
      auto init_ck = std::move(v->initial_cookies);
      v->initial_cookies.clear();
      apply_cookies_async(v->web.Get(), init_ck, [start_nav](bool) { start_nav(); });
      return;
    }
    start_nav();
    return;
  }

  // Run any commands queued before the controller was ready
  auto cmds = std::move(v->pre_web_cmds);
  v->pre_web_cmds.clear();
  for (auto &fn : cmds) {
    if (v->destroyed || v->closed) break;
    later(std::move(fn));
  }
}

static void create_view_controller(const std::shared_ptr<WebViewImpl> &v) {
  store_get_env(v->store, [v](ICoreWebView2Environment *env, HRESULT hr) {
    if (v->destroyed || v->closed || !g.on) return;
    if (FAILED(hr) || !env) {
      settle_popup_deferral(*v, NULL);
      fire_opened(v, IV_WEB_ERROR_CREATE, "WebView2 environment creation failed");
      return;
    }
    ComPtr<ICoreWebView2Environment10> e10;
    ComPtr<ICoreWebView2ControllerOptions> copts;
    if (FAILED(env->QueryInterface(IID_PPV_ARGS(&e10))) || !e10 ||
        FAILED(e10->CreateCoreWebView2ControllerOptions(&copts)) || !copts) {
      settle_popup_deferral(*v, NULL);
      fire_opened(v, IV_WEB_ERROR_CREATE, "WebView2Environment10 unavailable");
      return;
    }
    copts->put_IsInPrivateModeEnabled(v->store->persistent ? FALSE : TRUE);
    copts->put_ProfileName(v->store->profile_name().c_str());
    auto store = v->store;
    uint64_t create_sgen = g.shutdown_gen;
    v->creating_ctl = true;
    store->creating_views++;
    g.creating_views.push_back(v);
    HRESULT chr = e10->CreateCoreWebView2CompositionControllerWithOptions(
        v->hwnd, copts.Get(),
        Callback<ICoreWebView2CreateCoreWebView2CompositionControllerCompletedHandler>(
            [v, store, create_sgen](HRESULT r, ICoreWebView2CompositionController *cc) -> HRESULT {
              v->creating_ctl = false;
              if (store->creating_views > 0) store->creating_views--;
              if (v->destroyed || v->closed || !g.on || g.shutdown_gen != create_sgen) {
                if (cc) {
                  ComPtr<ICoreWebView2Controller> c;
                  if (SUCCEEDED(cc->QueryInterface(IID_PPV_ARGS(&c))) && c) c->Close();
                }
                if (v->pending_destroy_hwnd && g.shutdown_gen == create_sgen) {
                  DestroyWindow(v->pending_destroy_hwnd);
                  v->pending_destroy_hwnd = NULL;
                }
                if (g.shutdown_gen == create_sgen) store_maybe_release(store);
                return S_OK;
              }
              if (FAILED(r) || !cc) {
                settle_popup_deferral(*v, NULL);
                fire_opened(v, IV_WEB_ERROR_CREATE, "WebView2 controller creation failed");
                store_maybe_release(store);
                return S_OK;
              }
              wire_webview(v, cc);
              return S_OK;
            })
            .Get());
    if (FAILED(chr)) {
      v->creating_ctl = false;
      if (store->creating_views > 0) store->creating_views--;
      settle_popup_deferral(*v, NULL);
      fire_opened(v, IV_WEB_ERROR_CREATE, "CreateCoreWebView2CompositionControllerWithOptions failed");
      store_maybe_release(store);
    }
  });
}

static uint32_t ask_kinds_win(void) {
  return IV_WEB_ASK_ALERT | IV_WEB_ASK_CONFIRM | IV_WEB_ASK_PROMPT | IV_WEB_ASK_LEAVE_PAGE | IV_WEB_ASK_PERMISSION |
         IV_WEB_ASK_DOWNLOAD;
}

static bool runtime_present(void) {
  std::wstring ef = g.on ? g.engine_folder : std::wstring();
  if (g.runtime_checked && g.runtime_checked_folder == ef) return g.runtime_available;
  LPWSTR ver = NULL;
  HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(ef.empty() ? NULL : ef.c_str(), &ver);
  bool ok = SUCCEEDED(hr) && ver && *ver;
  if (ver) CoTaskMemFree(ver);
  g.runtime_checked = true;
  g.runtime_checked_folder = ef;
  g.runtime_available = ok;
  return ok;
}

static std::string expected_cookie_domain(const CookieData &c) {
  std::string dom = ascii_lower(c.domain);
  if (c.host_only && !dom.empty() && dom[0] == '.') dom.erase(0, 1);
  else if (!c.host_only && !dom.empty() && dom[0] != '.') dom.insert(dom.begin(), '.');
  return dom;
}

static bool parse_http_url_parts(const std::string &url, bool &https, std::string &host, std::string &path) {
  size_t pos = url.find("://");
  if (pos == std::string::npos || pos == 0) return false;
  std::string scheme = ascii_lower(url.substr(0, pos));
  if (scheme != "http" && scheme != "https") return false;
  https = (scheme == "https");
  size_t host_start = pos + 3;
  size_t host_end = url.find_first_of("/?#", host_start);
  std::string auth = host_end == std::string::npos ? url.substr(host_start) : url.substr(host_start, host_end - host_start);
  size_t at = auth.rfind('@');
  if (at != std::string::npos) auth = auth.substr(at + 1);
  if (auth.empty()) return false;
  if (auth[0] == '[') {
    size_t rb = auth.find(']');
    if (rb == std::string::npos) return false;
    host = ascii_lower(auth.substr(0, rb + 1));
  } else {
    size_t colon = auth.find(':');
    host = ascii_lower(colon == std::string::npos ? auth : auth.substr(0, colon));
  }
  if (host.empty()) return false;
  if (host_end == std::string::npos || url[host_end] != '/') {
    path = "/";
  } else {
    size_t path_end = url.find_first_of("?#", host_end);
    path = path_end == std::string::npos ? url.substr(host_end) : url.substr(host_end, path_end - host_end);
    if (path.empty()) path = "/";
  }
  return true;
}

static bool is_loopback_host(const std::string &host) {
  if (host == "localhost" || host == "127.0.0.1" || host == "[::1]") return true;
  static const char suf[] = ".localhost";
  return host.size() > sizeof(suf) - 1 &&
         host.compare(host.size() - (sizeof(suf) - 1), sizeof(suf) - 1, suf) == 0;
}

static bool cookie_matches_url(const MbWinCookieObserved &o, bool https, const std::string &host,
                               const std::string &path, double now_unix) {
  if (o.secure && !https && !is_loopback_host(host)) return false;
  if (!o.is_session && o.expires > 0.0 && o.expires <= now_unix) return false;
  std::string dom = ascii_lower(o.domain_utf8);
  if (dom.empty()) return false;
  if (dom[0] != '.') {
    if (host != dom) return false;
  } else {
    std::string bare = dom.substr(1);
    if (host != bare && (host.size() <= dom.size() || host.compare(host.size() - dom.size(), dom.size(), dom) != 0))
      return false;
  }
  const std::string &cp = o.path_utf8.empty() ? std::string("/") : o.path_utf8;
  if (path == cp) return true;
  if (path.size() > cp.size() && path.compare(0, cp.size(), cp) == 0) {
    if (cp.back() == '/' || path[cp.size()] == '/') return true;
  }
  return false;
}

static void delete_verify_step(std::shared_ptr<RequestImpl> req, ComPtr<ICoreWebView2> web,
                               std::set<std::wstring> wanted_keys, iv_web_done_fn done, void *context, int tries) {
  if (!req->active || !g.on || !web) return;
  cdp_call(web.Get(), L"Network.getAllCookies", "{}",
           [req, web, wanted_keys, done, context, tries](HRESULT rr, const std::string &said) mutable {
             if (!req->active || !g.on) return;
             std::vector<MbWinCookieObserved> told;
             bool parsed_ok = SUCCEEDED(rr) && parse_cdp_cookies(said, told);
             bool still_there = false;
             if (parsed_ok) {
               for (const auto &c : told) {
                 if (wanted_keys.count(c.slot_key)) {
                   still_there = true;
                   break;
                 }
               }
             }
             if (parsed_ok && still_there && tries > 1) {
               later([req, web, wanted_keys, done, context, tries]() mutable {
                 delete_verify_step(std::move(req), std::move(web), std::move(wanted_keys), done, context, tries - 1);
               });
               return;
             }
             request_finish_done(req, (parsed_ok && !still_there) ? IV_WEB_OK : IV_WEB_FAILED, done, context);
           });
}

}  // namespace

// ---- Public C API ----

extern "C" {

IV_WEB_API iv_web_result iv_web_init(const iv_web_config *config) {
  if (g.on) return IV_WEB_INVALID;
  iv_web_config c;
  if (!read_struct(c, config, IVW_FIRST(iv_web_config, log))) return IV_WEB_INVALID;
  if (c.abi_version != IV_WEB_ABI_V1) return IV_WEB_INVALID;
  std::string df_u8, ef_u8;
  std::wstring df, ef;
  if (!from_text(c.data_folder, df_u8) || df_u8.empty() || has_control(df_u8) || !from_text_wide(c.data_folder, df))
    return IV_WEB_INVALID;
  if (!from_text(c.engine_folder, ef_u8) || has_control(ef_u8) || !from_text_wide(c.engine_folder, ef))
    return IV_WEB_INVALID;

  register_window_classes();
  HWND msg = CreateWindowExW(0, kDispatchClass, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, GetModuleHandleW(NULL), NULL);
  if (!msg) return IV_WEB_FAILED;

  g.on = true;
  g.thread_id = GetCurrentThreadId();
  g.cfg = c;
  g.data_folder = std::move(df);
  g.engine_folder = std::move(ef);
  g.calling = 0;
  g.msg_hwnd = msg;
  g.turns.clear();
  g.runtime_checked = false;
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_shutdown(void) {
  IVW_ENTER();
  if (g.calling > 0) return IV_WEB_INVALID;

  g.shutdown_gen++;
  // Cancel and join any in-flight persistent store clear workers before releasing anything else
  for (auto &w : g.clear_workers) {
    if (w && w->cancel) w->cancel->store(true);
  }
  for (auto &w : g.clear_workers) {
    if (w && w->thread.joinable()) w->thread.join();
  }
  g.clear_workers.clear();

  // Destroy all live views
  std::vector<std::shared_ptr<WebViewImpl>> all_views;
  all_views.reserve(g.views.size());
  for (auto &kv : g.views) all_views.push_back(kv.second);
  for (auto &v : all_views) destroy_view(v);
  g.views.clear();

  // Flush any deferred ctl->Close() and DComp releases before release_gfx()
  flush_deferred_closes();

  // Clear pending_destroy_hwnd on any in-flight creating views before destroying parking_hwnd
  for (auto &wv : g.creating_views) {
    if (auto sp = wv.lock()) sp->pending_destroy_hwnd = NULL;
  }
  g.creating_views.clear();

  // Drop all pending requests
  for (auto &kv : g.requests) {
    if (kv.second) {
      kv.second->active = false;
      kv.second->store.reset();
    }
  }
  g.requests.clear();

  // Release all stores and environments
  for (auto &kv : g.stores_by_key) {
    if (auto sp = kv.second.lock()) {
      sp->open_handles = 0;
      sp->active_requests = 0;
      sp->live_views.clear();
      sp->clearing = false;
      sp->after_clear_waiters.clear();
      store_release_anchor(*sp);
      sp->pers_env_req++;
      sp->pers_env_state = 0;
      sp->pers_env.Reset();
      sp->pers_waiters.clear();
    }
  }
  g.store_handles.clear();
  g.stores_by_key.clear();

  g.eph_env_req++;
  g.eph_env_state = 0;
  g.eph_env.Reset();
  g.eph_waiters.clear();

  release_gfx();

  g.turns.clear();
  AcquireSRWLockExclusive(&g.worker_lock);
  g.worker_queue.clear();
  ReleaseSRWLockExclusive(&g.worker_lock);

  if (g.msg_hwnd) {
    DestroyWindow(g.msg_hwnd);
    g.msg_hwnd = NULL;
  }
  if (g.parking_hwnd) {
    DestroyWindow(g.parking_hwnd);
    g.parking_hwnd = NULL;
  }
  g.on = false;
  g.thread_id = 0;
  g.cfg = {};
  g.data_folder.clear();
  g.engine_folder.clear();
  return IV_WEB_OK;
}

IV_WEB_API uint32_t iv_web_capabilities(void) {
  if (!runtime_present()) return 0;
  return IV_WEB_CAN_SHOW | IV_WEB_CAN_KEEP | IV_WEB_CAN_MUTE | IV_WEB_CAN_HEAR | IV_WEB_CAN_ROUND |
         IV_WEB_CAN_ROUND_SOFT | IV_WEB_CAN_FULLSCREEN | IV_WEB_KEYS_BEFORE_PAGE | IV_WEB_CAN_POPUP;
}

IV_WEB_API uint32_t iv_web_ask_kinds(void) { return ask_kinds_win(); }

IV_WEB_API iv_web_result iv_web_store_open(const iv_web_store_options *options, iv_web_store *out) {
  IVW_ENTER();
  iv_web_store_options o;
  if (!out || !read_struct(o, options, IVW_FIRST(iv_web_store_options, name))) return IV_WEB_INVALID;
  *out = 0;
  std::string name;
  if (!from_text(o.name, name) || has_control(name) || (o.persistent && name.empty())) return IV_WEB_INVALID;
  std::string key = (o.persistent ? "P:" : "E:") + name;
  std::shared_ptr<Store> s;
  auto it = g.stores_by_key.find(key);
  if (it != g.stores_by_key.end()) s = it->second.lock();
  if (!s) {
    s = std::make_shared<Store>();
    s->key = key;
    s->name = name;
    s->hex = sha256_hex(name);
    s->persistent = o.persistent != 0;
    g.stores_by_key[key] = s;
  }
  uint64_t h = ++g.last_id;
  s->open_handles++;
  g.store_handles[h] = s;
  *out = h;
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_store_close(iv_web_store store) {
  IVW_ENTER();
  auto it = g.store_handles.find(store);
  if (it == g.store_handles.end()) return IV_WEB_GONE;
  auto s = std::move(it->second);
  g.store_handles.erase(it);
  if (s->open_handles > 0) s->open_handles--;
  store_maybe_release(s);
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_cookies_for_url(iv_web_store store, iv_web_text url, iv_web_cookies_fn done,
                                                void *context, iv_web_request *out) {
  IVW_ENTER();
  auto it = g.store_handles.find(store);
  if (it == g.store_handles.end()) return IV_WEB_GONE;
  std::string u8;
  std::wstring wu;
  if (!done || !from_text(url, u8) || !valid_http_url(u8) || !from_text_wide(url, wu)) return IV_WEB_INVALID;
  auto s = it->second;
  auto req = request_make(s, out);

  store_get_web(s, [req, u8, wu, done, context](ICoreWebView2 *web, HRESULT hr) {
    if (!req->active || !g.on) return;
    ComPtr<ICoreWebView2_2> w2;
    ComPtr<ICoreWebView2CookieManager> cm;
    if (FAILED(hr) || !web || FAILED(web->QueryInterface(IID_PPV_ARGS(&w2))) || !w2 ||
        FAILED(w2->get_CookieManager(&cm)) || !cm) {
      later([req, done, context]() {
        if (!request_take(req)) return;
        IVW_CALL(done(context, req->rid, IV_WEB_FAILED, NULL, 0));
      });
      return;
    }
    ComPtr<ICoreWebView2> web_hold = web;
    HRESULT ghr = cm->GetCookies(
        wu.c_str(),
        Callback<ICoreWebView2GetCookiesCompletedHandler>(
            [req, web_hold, u8, done, context](HRESULT r, ICoreWebView2CookieList *list) -> HRESULT {
              if (!req->active || !g.on) return S_OK;
              if (FAILED(r) || !list) {
                later([req, done, context]() {
                  if (!request_take(req)) return;
                  IVW_CALL(done(context, req->rid, IV_WEB_FAILED, NULL, 0));
                });
                return S_OK;
              }
              std::vector<MbWinCookieObserved> recs;
              UINT count = 0;
              list->get_Count(&count);
              recs.reserve(count);
              for (UINT i = 0; i < count; i++) {
                ComPtr<ICoreWebView2Cookie> ck;
                if (FAILED(list->GetValueAtIndex(i, &ck)) || !ck) continue;
                LPWSTR nw = NULL, vw = NULL, dw = NULL, pw = NULL;
                ck->get_Name(&nw);
                ck->get_Value(&vw);
                ck->get_Domain(&dw);
                ck->get_Path(&pw);
                BOOL sec = FALSE, ho = FALSE, sess = FALSE;
                double exp = 0;
                COREWEBVIEW2_COOKIE_SAME_SITE_KIND ss = COREWEBVIEW2_COOKIE_SAME_SITE_KIND_LAX;
                ck->get_IsSecure(&sec);
                ck->get_IsHttpOnly(&ho);
                ck->get_IsSession(&sess);
                ck->get_Expires(&exp);
                ck->get_SameSite(&ss);
                MbWinCookieObserved o;
                o.name_utf8 = to_utf8(nw);
                o.domain_utf8 = to_utf8(dw);
                o.path_utf8 = pw && *pw ? to_utf8(pw) : "/";
                o.value = vw ? std::wstring(vw) : std::wstring();
                o.slot_key = mb_win_cookie_slot_key(dw ? std::wstring(dw) : std::wstring(),
                                                    pw && *pw ? std::wstring(pw) : std::wstring(L"/"),
                                                    nw ? std::wstring(nw) : std::wstring());
                o.secure = sec != FALSE;
                o.http_only = ho != FALSE;
                o.is_session = sess != FALSE;
                o.expires = sess ? 0.0 : exp;
                if (ss == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_NONE)
                  o.same_site = sec ? IV_WEB_SAME_SITE_NONE : IV_WEB_SAME_SITE_LAX;
                else if (ss == COREWEBVIEW2_COOKIE_SAME_SITE_KIND_STRICT) o.same_site = IV_WEB_SAME_SITE_STRICT;
                else o.same_site = IV_WEB_SAME_SITE_LAX;
                CoTaskMemFree(nw);
                CoTaskMemFree(vw);
                CoTaskMemFree(dw);
                CoTaskMemFree(pw);
                recs.push_back(std::move(o));
              }
              // Enrich with DevTools partitionKey (topLevelSite + hasCrossSiteAncestor) and unspecified SameSite,
              // and include URL-matching partitioned cookies even when no unpartitioned twin exists.
              // Fail closed if DevTools fails so partitioned cookies are never silently misreported as unpartitioned.
              cdp_call(web_hold.Get(), L"Network.getAllCookies", "{}",
                       [req, u8, recs = std::move(recs), done, context](HRESULT dr, const std::string &said) mutable {
                         if (!req->active || !g.on) return;
                         std::vector<MbWinCookieObserved> told;
                         if (FAILED(dr) || !parse_cdp_cookies(said, told)) {
                           later([req, done, context]() {
                             if (!request_take(req)) return;
                             IVW_CALL(done(context, req->rid, IV_WEB_FAILED, NULL, 0));
                           });
                           return;
                         }
                         recs = mb_win_cookie_as_told(recs, told, /*whole=*/false);
                         bool https = false;
                         std::string host, path;
                         if (parse_http_url_parts(u8, https, host, path)) {
                           double now_unix = (double)time(NULL);
                           std::set<std::wstring> seen;
                           for (const auto &o : recs) seen.insert(o.slot_key);
                           for (const auto &o : told) {
                             if (!o.parted || o.part_site.empty() || seen.count(o.slot_key)) continue;
                             if (cookie_matches_url(o, https, host, path, now_unix)) {
                               seen.insert(o.slot_key);
                               recs.push_back(o);
                             }
                           }
                         }
                         std::vector<CookieData> items;
                         items.reserve(recs.size());
                         for (const auto &o : recs) {
                           if (o.parted && o.part_site.empty()) continue;
                           CookieData d;
                           d.name = o.name_utf8;
                           d.value = to_utf8(o.value.c_str(), (int)o.value.size());
                           d.domain = o.domain_utf8;
                           d.path = o.path_utf8;
                           d.host_only = d.domain.empty() || d.domain[0] != '.';
                           d.secure = o.secure;
                           d.http_only = o.http_only;
                           d.same_site = o.same_site;
                           d.expires_unix = o.is_session ? 0.0 : o.expires;
                           if (o.parted) {
                             d.partition_site = o.part_site;
                             d.partition_cross = o.part_cross;
                           }
                           items.push_back(std::move(d));
                         }
                         later([req, items = std::move(items), done, context]() {
                           if (!request_take(req)) return;
                           std::vector<iv_web_cookie> out_c(items.size());
                           for (size_t i = 0; i < items.size(); i++) {
                             out_c[i].struct_size = sizeof(iv_web_cookie);
                             out_c[i].host_only = items[i].host_only ? 1 : 0;
                             out_c[i].secure = items[i].secure ? 1 : 0;
                             out_c[i].http_only = items[i].http_only ? 1 : 0;
                             out_c[i].same_site = items[i].same_site;
                             out_c[i].expires_unix = items[i].expires_unix;
                             out_c[i].name = make_text(items[i].name);
                             out_c[i].value = make_text(items[i].value);
                             out_c[i].domain = make_text(items[i].domain);
                             out_c[i].path = make_text(items[i].path);
                             out_c[i].partition_site = make_text(items[i].partition_site);
                             out_c[i].partition_cross_site_ancestor = items[i].partition_cross ? 1 : 0;
                           }
                           IVW_CALL(done(context, req->rid, IV_WEB_OK, out_c.empty() ? NULL : out_c.data(),
                                         out_c.size()));
                         });
                       });
              return S_OK;
            })
            .Get());
    if (FAILED(ghr)) {
      later([req, done, context]() {
        if (!request_take(req)) return;
        IVW_CALL(done(context, req->rid, IV_WEB_FAILED, NULL, 0));
      });
    }
  });
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_cookies_set(iv_web_store store, const iv_web_cookie *cookies, size_t count,
                                            iv_web_done_fn done, void *context, iv_web_request *out) {
  IVW_ENTER();
  auto it = g.store_handles.find(store);
  if (it == g.store_handles.end()) return IV_WEB_GONE;
  std::vector<CookieData> parsed;
  if (!parse_cookies(cookies, count, parsed)) return IV_WEB_INVALID;
  auto s = it->second;
  auto req = request_make(s, out);
  if (parsed.empty()) {
    request_finish_done(req, IV_WEB_OK, done, context);
    return IV_WEB_OK;
  }

  store_get_web(s, [req, parsed = std::move(parsed), done, context](ICoreWebView2 *web, HRESULT hr) {
    if (!req->active || !g.on) return;
    if (FAILED(hr) || !web) {
      request_finish_done(req, IV_WEB_FAILED, done, context);
      return;
    }
    ComPtr<ICoreWebView2> web_hold = web;
    apply_cookies_async(web, parsed, [req, web_hold, parsed, done, context](bool applied) {
      if (!req->active || !g.on) return;
      if (!applied) {
        request_finish_done(req, IV_WEB_FAILED, done, context);
        return;
      }
      // Round-trip Network.getAllCookies and verify every non-expired cookie (including partitionKey) was kept.
      cdp_call(web_hold.Get(), L"Network.getAllCookies", "{}",
               [req, parsed, done, context](HRESULT r, const std::string &said) {
                 if (!req->active || !g.on) return;
                 std::vector<MbWinCookieObserved> kept;
                 if (FAILED(r) || !parse_cdp_cookies(said, kept)) {
                   request_finish_done(req, IV_WEB_FAILED, done, context);
                   return;
                 }
                 double now_unix = (double)time(NULL);
                 std::map<std::wstring, const CookieData *> final_by_key;
                 for (const auto &c : parsed) {
                   std::wstring sk =
                       slot_key_of_cookie(expected_cookie_domain(c), c.path, c.name, c.partition_site, c.partition_cross);
                   final_by_key[sk] = &c;
                 }
                 bool all_kept = true;
                 for (const auto &kv : final_by_key) {
                   const CookieData &c = *kv.second;
                   if (c.expires_unix != 0.0 && c.expires_unix <= now_unix) continue;
                   std::wstring wval;
                   from_text_wide(make_text(c.value), wval);
                   bool found = false;
                   for (const auto &k : kept) {
                     if (k.slot_key == kv.first && k.value == wval) {
                       found = true;
                       break;
                     }
                   }
                   if (!found) {
                     all_kept = false;
                     break;
                   }
                 }
                 request_finish_done(req, all_kept ? IV_WEB_OK : IV_WEB_FAILED, done, context);
               });
    });
  });
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_cookies_delete(iv_web_store store, const iv_web_cookie_key *keys, size_t count,
                                               iv_web_done_fn done, void *context, iv_web_request *out) {
  IVW_ENTER();
  auto it = g.store_handles.find(store);
  if (it == g.store_handles.end()) return IV_WEB_GONE;
  std::vector<CookieKeyData> parsed;
  if (!parse_cookie_keys(keys, count, parsed)) return IV_WEB_INVALID;
  auto s = it->second;
  auto req = request_make(s, out);
  if (parsed.empty()) {
    request_finish_done(req, IV_WEB_OK, done, context);
    return IV_WEB_OK;
  }

  store_get_web(s, [req, parsed = std::move(parsed), done, context](ICoreWebView2 *web, HRESULT hr) {
    if (!req->active || !g.on) return;
    ComPtr<ICoreWebView2_2> w2;
    ComPtr<ICoreWebView2CookieManager> cm;
    if (FAILED(hr) || !web || FAILED(web->QueryInterface(IID_PPV_ARGS(&w2))) || !w2 ||
        FAILED(w2->get_CookieManager(&cm)) || !cm) {
      request_finish_done(req, IV_WEB_FAILED, done, context);
      return;
    }
    ComPtr<ICoreWebView2> web_hold = web;
    std::set<std::wstring> wanted_keys;
    for (const auto &k : parsed) {
      wanted_keys.insert(slot_key_of_cookie(ascii_lower(k.domain), k.path, k.name, k.partition_site, k.partition_cross));
    }

    // Partitioned keys go through DevTools Network.deleteCookies; unpartitioned keys go through CookieManager
    // DeleteCookiesWithDomainAndPath (which never touches partitioned cookies).
    cdp_call(web, L"Network.getAllCookies", "{}",
             [req, web_hold, cm, parsed, wanted_keys = std::move(wanted_keys), done, context](
                 HRESULT r, const std::string &said) mutable {
               if (!req->active || !g.on) return;
               std::vector<MbWinCookieObserved> all;
               if (FAILED(r) || !parse_cdp_cookies(said, all)) {
                 request_finish_done(req, IV_WEB_FAILED, done, context);
                 return;
               }
               std::set<std::wstring> present;
               for (const auto &c : all) present.insert(c.slot_key);

               auto left = std::make_shared<int>(1);
               auto del_ok = std::make_shared<bool>(true);
               auto one_done = [req, web_hold, wanted_keys, done, context, left, del_ok]() mutable {
                 if (--*left != 0 || !req->active || !g.on) return;
                 if (!*del_ok) {
                   request_finish_done(req, IV_WEB_FAILED, done, context);
                   return;
                 }
                 delete_verify_step(std::move(req), std::move(web_hold), std::move(wanted_keys), done, context, 4);
               };

               for (const auto &k : parsed) {
                 std::wstring sk =
                     slot_key_of_cookie(ascii_lower(k.domain), k.path, k.name, k.partition_site, k.partition_cross);
                 if (!present.count(sk)) continue;
                 if (k.partition_site.empty()) {
                   std::wstring wn, wd, wp;
                   if (!from_text_wide(make_text(k.name), wn) || !from_text_wide(make_text(k.domain), wd) ||
                       !from_text_wide(make_text(k.path), wp) ||
                       FAILED(cm->DeleteCookiesWithDomainAndPath(wn.c_str(), wd.c_str(), wp.c_str()))) {
                     *del_ok = false;
                   }
                 } else {
                   std::string params = "{\"name\":";
                   mb_win_json_append_quoted(params, k.name);
                   params += ",\"domain\":";
                   mb_win_json_append_quoted(params, k.domain);
                   params += ",\"path\":";
                   mb_win_json_append_quoted(params, k.path);
                   params += "," + mb_win_cookie_devtools_partition(k.partition_site, k.partition_cross) + "}";
                   ++*left;
                   cdp_call(web_hold.Get(), L"Network.deleteCookies", params,
                            [del_ok, one_done](HRESULT dr, const std::string &) mutable {
                              if (FAILED(dr)) *del_ok = false;
                              one_done();
                            });
                 }
               }
               one_done();
             });
  });
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_store_clear(iv_web_store store, iv_web_done_fn done, void *context,
                                            iv_web_request *out) {
  IVW_ENTER();
  auto it = g.store_handles.find(store);
  if (it == g.store_handles.end()) return IV_WEB_GONE;
  auto s = it->second;

  // Close all open views of this store first, telling them IV_WEB_ERROR_STORE_CLEARED.
  std::vector<std::shared_ptr<WebViewImpl>> to_close;
  for (uint64_t vh : s->live_views) {
    auto vit = g.views.find(vh);
    if (vit != g.views.end() && vit->second) to_close.push_back(vit->second);
  }
  for (auto &v : to_close) {
    v->closed = true;
    close_view_engine(v);
    v->error = IV_WEB_ERROR_STORE_CLEARED;
    v->error_text = "store cleared";
    v->loading = 0;
    fire_opened(v, IV_WEB_ERROR_STORE_CLEARED, "its store was cleared");
    schedule_state(v);
  }
  store_release_anchor(*s);

  auto req = request_make(s, out);
  if (!s->persistent) {
    s->clear_gen++;
    request_finish_done(req, IV_WEB_OK, done, context);
    return IV_WEB_OK;
  }

  // Persistent store: release env and remove folder off UI thread, coordinated with store_get_env and shutdown.
  s->pers_env_req++;
  s->pers_env_state = 0;
  s->pers_env.Reset();
  auto waiters = std::move(s->pers_waiters);
  s->pers_waiters.clear();
  for (auto &w : waiters) w(NULL, E_ABORT);

  reap_clear_workers();
  if (s->clear_cancel) s->clear_cancel->store(true);
  auto cancel = std::make_shared<std::atomic<bool>>(false);
  auto worker_done = std::make_shared<std::atomic<bool>>(false);
  s->clear_cancel = cancel;
  s->clearing = true;
  req->clear_cancel = cancel;

  std::wstring dir = s->folder();
  uint64_t sgen = g.shutdown_gen;
  auto cw = std::make_unique<ClearWorker>();
  cw->cancel = cancel;
  cw->done = worker_done;
  cw->thread = std::thread([s, dir, sgen, cancel, worker_done, req, done, context]() {
    ULONGLONG t0 = GetTickCount64();
    bool ok = false;
    while (!cancel->load() && GetTickCount64() - t0 < 10000) {
      if (rm_tree(dir, cancel.get())) {
        ok = true;
        break;
      }
      for (int i = 0; i < 5 && !cancel->load(); i++) Sleep(10);
    }
    worker_done->store(true);
    post_from_worker(sgen, [s, cancel, req, ok, done, context]() {
      reap_clear_workers();
      if (s->clear_cancel == cancel) {
        s->clearing = false;
        auto after = std::move(s->after_clear_waiters);
        s->after_clear_waiters.clear();
        for (auto &fn : after) fn();
      }
      request_finish_done(req, ok ? IV_WEB_OK : IV_WEB_FAILED, done, context);
    });
  });
  g.clear_workers.push_back(std::move(cw));
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_cancel(iv_web_request request) {
  IVW_ENTER();
  auto it = g.requests.find(request);
  if (it == g.requests.end()) return IV_WEB_GONE;
  auto r = it->second;
  if (r && r->clear_cancel) r->clear_cancel->store(true);
  request_take(std::move(r));
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_create(const iv_web_options *options, iv_web_view *out) {
  IVW_ENTER();
  if (!out) return IV_WEB_INVALID;
  *out = 0;
  iv_web_options o;
  if (!read_struct(o, options, IVW_FIRST(iv_web_options, engine_ui))) return IV_WEB_INVALID;
  if (!runtime_present()) return IV_WEB_UNAVAILABLE;
  if (!o.parent || !IsWindow((HWND)o.parent)) return IV_WEB_INVALID;
  if (o.store == 0) return IV_WEB_INVALID;
  auto sit = g.store_handles.find(o.store);
  if (sit == g.store_handles.end()) return IV_WEB_GONE;
  if (o.asks & ~ask_kinds_win()) return IV_WEB_UNSUPPORTED;

  iv_web_place pl = {};
  if (!read_struct(pl, o.place, IVW_FIRST(iv_web_place, clip_height))) return IV_WEB_INVALID;
  if (!valid_place(pl)) return IV_WEB_INVALID;

  iv_web_callbacks cb = {};
  if (o.callbacks) {
    if (!read_struct(cb, o.callbacks, IVW_FIRST(iv_web_callbacks, close_asked))) return IV_WEB_INVALID;
    if (cb.abi_version != IV_WEB_ABI_V1) return IV_WEB_INVALID;
  }
  if (o.asks && !cb.ask) return IV_WEB_INVALID;

  std::string url, ua;
  if (!from_text(o.url, url) || has_control(url) || !from_text(o.user_agent, ua) || has_control(ua))
    return IV_WEB_INVALID;
  std::vector<CookieData> init_cookies;
  if (!parse_cookies(o.cookies, o.cookie_count, init_cookies)) return IV_WEB_INVALID;

  auto v = std::make_shared<WebViewImpl>();
  v->handle = ++g.last_id;
  v->visible = o.visible != 0;
  v->parent_hwnd = (HWND)o.parent;
  v->store = sit->second;
  v->place = pl;
  v->initial_url = std::move(url);
  v->initial_cookies = std::move(init_cookies);
  v->muted = o.muted != 0;
  v->background_playback = o.background_playback != 0;
  v->background_rgba = o.background_rgba;
  v->accept_drops = o.accept_drops != 0;
  v->soft_corners = o.soft_corners != 0;
  v->user_agent = std::move(ua);
  v->cb = cb;
  v->asks = o.asks;
  v->engine_ui = o.engine_ui;

  if (!init_view_hwnd(*v)) return IV_WEB_FAILED;

  g.views[v->handle] = v;
  v->store->live_views.insert(v->handle);
  create_view_controller(v);
  *out = v->handle;
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_destroy(iv_web_view view) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  auto v = it->second;
  destroy_view(std::move(v));
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_answer(iv_web_view view, uint64_t id, const iv_web_answer_values *answer) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  auto v = it->second;
  auto ait = v->pending_asks.find(id);
  if (ait == v->pending_asks.end()) return IV_WEB_GONE;

  iv_web_answer_values ans = {};
  if (!read_struct(ans, answer, IVW_FIRST(iv_web_answer_values, path_count))) return IV_WEB_INVALID;

  AskImpl a = std::move(ait->second);
  v->pending_asks.erase(ait);

  if (a.kind == IV_WEB_ASK_ALERT || a.kind == IV_WEB_ASK_CONFIRM || a.kind == IV_WEB_ASK_PROMPT ||
      a.kind == IV_WEB_ASK_LEAVE_PAGE) {
    if (a.dialog_args) {
      if (ans.yes) {
        if (a.kind == IV_WEB_ASK_PROMPT) {
          std::wstring wt;
          if (!from_text_wide(ans.text, wt)) {
            v->pending_asks[id] = std::move(a);
            return IV_WEB_INVALID;
          }
          a.dialog_args->put_ResultText(wt.c_str());
        }
        a.dialog_args->Accept();
      }
    }
  } else if (a.kind == IV_WEB_ASK_PERMISSION) {
    if (a.perm_args) {
      COREWEBVIEW2_PERMISSION_KIND pk = COREWEBVIEW2_PERMISSION_KIND_UNKNOWN_PERMISSION;
      a.perm_args->get_PermissionKind(&pk);
      uint32_t bit = map_perm_kind(pk);
      bool allow = ans.yes && (ans.permissions & bit) != 0;
      a.perm_args->put_State(allow ? COREWEBVIEW2_PERMISSION_STATE_ALLOW : COREWEBVIEW2_PERMISSION_STATE_DENY);
    }
  } else if (a.kind == IV_WEB_ASK_DOWNLOAD) {
    if (a.dl_args) {
      bool ok = false;
      if (ans.yes) {
        if (ans.path_count != 1 || !ans.paths) {
          v->pending_asks[id] = std::move(a);
          return IV_WEB_INVALID;
        }
        std::string p8;
        std::wstring wp;
        if (!from_text(ans.paths[0], p8) || p8.empty() || has_control(p8) || !from_text_wide(ans.paths[0], wp)) {
          v->pending_asks[id] = std::move(a);
          return IV_WEB_INVALID;
        }
        if (path_gone(wp)) {
          a.dl_args->put_ResultFilePath(wp.c_str());
          a.dl_args->put_Cancel(FALSE);
          ok = true;
        }
      }
      if (!ok) a.dl_args->put_Cancel(TRUE);
    }
  }
  if (a.deferral) a.deferral->Complete();
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_set_place(iv_web_view view, const iv_web_place *place) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  iv_web_place pl = {};
  if (!read_struct(pl, place, IVW_FIRST(iv_web_place, clip_height))) return IV_WEB_INVALID;
  if (!valid_place(pl)) return IV_WEB_INVALID;
  it->second->place = pl;
  apply_place(*it->second);
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_set_visible(iv_web_view view, int32_t visible) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  it->second->visible = visible != 0;
  sync_visibility(*it->second);
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_set_parent(iv_web_view view, void *parent, const iv_web_place *place) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  if (!parent || !IsWindow((HWND)parent)) return IV_WEB_INVALID;
  iv_web_place pl = {};
  if (!read_struct(pl, place, IVW_FIRST(iv_web_place, clip_height))) return IV_WEB_INVALID;
  if (!valid_place(pl)) return IV_WEB_INVALID;
  auto v = it->second;
  v->parent_hwnd = (HWND)parent;
  v->place = pl;
  if (v->hwnd) SetParent(v->hwnd, v->parent_hwnd);
  apply_place(*v);
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_set_order(iv_web_view view, void *sibling, int32_t above) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  if (above != 1 && above != -1) return IV_WEB_INVALID;
  auto v = it->second;
  if (!v->hwnd) return IV_WEB_OK;
  HWND after = NULL;
  if (!sibling) {
    after = above > 0 ? HWND_TOP : HWND_BOTTOM;
  } else {
    HWND sib = (HWND)sibling;
    if (sib == v->hwnd || !IsWindow(sib) || GetParent(sib) != v->parent_hwnd) return IV_WEB_INVALID;
    if (above < 0) {
      after = sib;
    } else {
      HWND prev = GetWindow(sib, GW_HWNDPREV);
      after = prev ? prev : HWND_TOP;
    }
  }
  SetWindowPos(v->hwnd, after, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
  return IV_WEB_OK;
}

IV_WEB_API void *iv_web_native_view(iv_web_view view) {
  if (!g.on || (g.thread_id && GetCurrentThreadId() != g.thread_id)) return NULL;
  auto it = g.views.find(view);
  return (it == g.views.end() || it->second->destroyed) ? NULL : (void *)it->second->hwnd;
}

IV_WEB_API iv_web_result iv_web_parent_moved(void *parent) {
  IVW_ENTER();
  if (!parent) return IV_WEB_INVALID;
  for (auto &kv : g.views) {
    auto &v = kv.second;
    if (!v || v->destroyed || v->parent_hwnd != (HWND)parent) continue;
    if (!v->place.scale_known) apply_place(*v);
    else if (v->ctl) v->ctl->NotifyParentWindowPositionChanged();
  }
  return IV_WEB_OK;
}

static void queue_web_cmd(const std::shared_ptr<WebViewImpl> &v, std::function<void()> fn) {
  if (v->destroyed || v->closed) return;
  if (!v->web || !v->first_nav_started) {
    v->pre_web_cmds.push_back(std::move(fn));
  } else {
    later(std::move(fn));
  }
}

IV_WEB_API iv_web_result iv_web_load(iv_web_view view, iv_web_text url) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  std::string u8;
  std::wstring wu;
  if (!from_text(url, u8) || u8.empty() || has_control(u8) || !from_text_wide(url, wu) || wu.empty())
    return IV_WEB_INVALID;
  auto v = it->second;
  queue_web_cmd(v, [v, wu]() {
    if (v->destroyed || v->closed || !v->web) return;
    HRESULT nhr = v->web->Navigate(wu.c_str());
    if (FAILED(nhr)) {
      v->error = IV_WEB_ERROR_LOAD;
      v->error_text = "invalid url";
      v->loading = 0;
      fire_opened(v, IV_WEB_ERROR_LOAD, v->error_text);
      schedule_state(v);
    }
  });
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_go(iv_web_view view, int32_t step) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  if (step != -1 && step != 1) return IV_WEB_INVALID;
  auto v = it->second;
  queue_web_cmd(v, [v, step]() {
    if (v->destroyed || !v->web) return;
    if (step < 0) v->web->GoBack();
    else v->web->GoForward();
  });
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_reload(iv_web_view view, int32_t past_cache) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  auto v = it->second;
  queue_web_cmd(v, [v, past_cache]() {
    if (v->destroyed || !v->web) return;
    if (past_cache) {
      v->web->CallDevToolsProtocolMethod(L"Page.reload", L"{\"ignoreCache\":true}", NULL);
    } else {
      v->web->Reload();
    }
  });
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_stop(iv_web_view view) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  auto v = it->second;
  queue_web_cmd(v, [v]() {
    if (v->destroyed || !v->web) return;
    v->web->Stop();
  });
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_set_zoom(iv_web_view view, double zoom) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  if (!(zoom > 0.0) || !isfinite(zoom)) return IV_WEB_INVALID;
  auto v = it->second;
  v->zoom = zoom;
  if (v->ctl) v->ctl->put_ZoomFactor(zoom);
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_set_muted(iv_web_view view, int32_t muted) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  it->second->muted = muted != 0;
  sync_audio(*it->second);
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_set_background_playback(iv_web_view view, int32_t on) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  it->second->background_playback = on != 0;
  sync_visibility(*it->second);
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_focus(iv_web_view view) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  auto v = it->second;
  if (v->destroyed || v->closed || !v->visible) return IV_WEB_OK;
  for (auto &kv : g.views) {
    if (kv.second) kv.second->pending_focus = false;
  }
  if (!v->ctl) {
    v->pending_focus = true;
    return IV_WEB_OK;
  }
  later([v]() {
    if (v->destroyed || v->closed || !v->visible || !v->ctl || !v->hwnd) return;
    SetFocus(v->hwnd);
    v->ctl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
  });
  return IV_WEB_OK;
}

IV_WEB_API iv_web_result iv_web_exit_fullscreen(iv_web_view view) {
  IVW_ENTER();
  auto it = g.views.find(view);
  if (it == g.views.end()) return IV_WEB_GONE;
  auto v = it->second;
  queue_web_cmd(v, [v]() {
    if (v->destroyed || !v->web || !v->fullscreen) return;
    v->web->ExecuteScript(L"if(document.fullscreenElement&&document.exitFullscreen)document.exitFullscreen();", NULL);
  });
  return IV_WEB_OK;
}

}  // extern "C"
