// Native views over the canvas (host_native.pion's view_*) on Windows: web pages (kind 2) and sites (kind 3) in
// WebView2, the system's own Edge runtime (nothing of Chromium shipped; the SDK's loader is linked in statically).
// Each is hosted as visuals of the DirectComposition tree under the canvas's swap chain (win_render.cpp): the app
// paints a hole (kind 9: transparent, unblended) where one shows and what it paints after the hole draws over it, as
// apple_views.m and NativeViews.java have it. Where WebView2's runtime is not installed (or DirectComposition could
// not be had), view_open answers 0 for kind 2/3 and the app says it cannot show it. INVAR_WEBVIEW2_DIR: a fixed-version
// runtime's folder instead of the installed runtime (one that is not there: as on a machine without it).
//
// Kind 1, a video (or audio) player: native Microsoft Media Foundation (win_player.h: IMFMediaEngine in frame-server
// mode onto a DirectComposition swap chain, IMFSourceReader for off-player frame grabs, native MP4/MOV sample-table
// parser for frame timestamps), with zero WebView2 dependency. The bytes it plays are read through the app
// (view_read_next / view_read_answer), as Android's, Apple's, and Linux's players read theirs.
//
// Kind 4, a stream's picture (its argument the stream's id: @hostapi.stream_layers): no web view, a visual of its own
// that the stream's system video layer is put in (win_stream.cpp mb_stream_attach: a swap chain stretched to the view's
// rect, its pointer over it), shown as the others are through the hole the app paints; it takes no input. Ready at
// once, with or without WebView2.
//
// Every kind of web view (kind 2/3) loads from a host of its own that never reaches the network (https://*.<the app's
// site name>.invalid, its requests taken by WebResourceRequested), as Android's WebView does: a page's HTML from here,
// a site's from the app.
//
// Threads: UI thread owns View state, WebView2 events, and DComp presentation; Media Foundation callbacks and
// background workers in win_player.h marshal back to the UI thread via mb_app_call.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <windowsx.h>
#include <objbase.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <d3d11.h>
#include <dcomp.h>
#include <wincodec.h>
#include <wrl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <wctype.h>
#include <algorithm>
#include <climits>
#include <deque>
#include <map>
#include <memory>
#include <set>
#include <thread>
#include <string>
#include <vector>
#include "WebView2.h"
#include "invar_env.h"
#include "mini_json.h"  // a browser's settings (view_open kind 5)
#include "url_parts.h"  // a browser's zones (leave_zones)
#include "browser_dialog.h"
#include "browser_settings.h"  // a browser's settings (view_open kind 5)
#include "win_cookie_buf.h"    // pre-open/ephemeral cookie buffer & flush policy
#include "download_guard.h"  // a download its page sets off: cancelled, told only where asked
#include "web_audio_hook.h"
#include "win.h"
#include "data_root.h"  // its pages' WebView2 data folder (make_env)
#include "win_suspend.h"  // mb_win_said_new
#include <new>  // std::nothrow: no std::bad_alloc thrown across the C boundary

#pragma comment(lib, "WebView2LoaderStatic.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "version.lib")
#pragma comment(lib, "windowscodecs.lib")

using Microsoft::WRL::Callback;
using Microsoft::WRL::ComPtr;

extern "C" void mb_host_request_frame(void);

// A site's own host (Android's Site.HOST) and a page's: of the app's site name (@hostapi.set_site_name, "mbui" till it
// says), `https://preview.<name>.invalid` and `https://page.<name>.invalid`.
static std::wstring site_host = L"https://preview.mbui.invalid", page_host = L"https://page.mbui.invalid";
struct View;
static void flush_pending_cookies(View *v);
#define kSite site_host.c_str()
#define kPage page_host.c_str()

// "view N: …" lines on stdout and the app's log file (win_logs.h: log-*.log)
static void vlog(const char *fmt, ...) {
  char buf[2048];
  va_list a;
  va_start(a, fmt);
  int n = vsnprintf(buf, sizeof buf, fmt, a);
  va_end(a);
  if (n < 0) return;
  size_t len = (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1;
  fwrite(buf, 1, len, stdout);
  fputc('\n', stdout);
  fflush(stdout);
  mb_win_log_utf8(buf, len);
}

// host-contract trace lines (VIEWAT, VIEWSTACK): stdout only, not the app's log file
static void vlog_stdout(const char *fmt, ...) {
  va_list a;
  va_start(a, fmt);
  vfprintf(stdout, fmt, a);
  va_end(a);
  fputc('\n', stdout);
  fflush(stdout);
}

static std::string utf8(const wchar_t *s, int n = -1) {
  if (!s) return std::string();
  int k = WideCharToMultiByte(CP_UTF8, 0, s, n, NULL, 0, NULL, NULL);
  std::string out(k > 0 ? (size_t)k : 0, '\0');
  if (k > 0) WideCharToMultiByte(CP_UTF8, 0, s, n, &out[0], k, NULL, NULL);
  if (n < 0 && !out.empty()) out.pop_back();  // its terminator
  return out;
}

// UTF-8 `s` as UTF-16 (what fails to convert: empty)
static std::wstring uri_wide(const std::string &s) {
  if (s.empty()) return std::wstring();
  int k = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), NULL, 0);
  std::wstring out(k > 0 ? (size_t)k : 0, L'\0');
  if (k > 0) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s.data(), (int)s.size(), &out[0], k);
  return out;
}

static std::wstring wstr(moonbit_string_t s) {
  return std::wstring((const wchar_t *)s, (size_t)Moonbit_array_length(s));
}

extern "C" void mb_host_set_site_name(moonbit_string_t name) {
  std::wstring n = wstr(name);
  if (n.empty()) return;
  site_host = L"https://preview." + n + L".invalid";
  page_host = L"https://page." + n + L".invalid";
}

static moonbit_string_t mstr(const std::wstring &s) {
  moonbit_string_t out = moonbit_make_string_raw((int32_t)s.size());
  if (!s.empty()) memcpy(out, s.data(), s.size() * sizeof(wchar_t));
  return out;
}

// a JSON string's text, quoted
static void jstr(std::wstring &o, const wchar_t *s) {
  o += L'"';
  for (; s && *s; s++) {
    wchar_t c = *s;
    if (c == L'"' || c == L'\\') {
      o += L'\\';
      o += c;
    } else if (c < 0x20) {
      wchar_t b[8];
      swprintf(b, 8, L"\\u%04x", (unsigned)c);
      o += b;
    } else {
      o += c;
    }
  }
  o += L'"';
}

// [[k,v]…] as JSON text (the app's head): its pairs. Only that shape is read.
static bool jread_str(const wchar_t *&p, std::wstring &out) {
  while (*p == L' ') p++;
  if (*p != L'"') return false;
  p++;
  out.clear();
  while (*p && *p != L'"') {
    if (*p != L'\\') {
      out += *p++;
      continue;
    }
    p++;
    switch (*p) {
      case L'n': out += L'\n'; break;
      case L't': out += L'\t'; break;
      case L'r': out += L'\r'; break;
      case L'b': out += L'\b'; break;
      case L'f': out += L'\f'; break;
      case L'u': {
        unsigned v = 0;
        for (int i = 1; i <= 4 && p[i]; i++) {
          wchar_t h = p[i];
          v = v * 16 + (h >= L'0' && h <= L'9' ? h - L'0' : (h | 0x20) - L'a' + 10);
        }
        out += (wchar_t)v;
        p += 4;
        break;
      }
      default: out += *p;
    }
    if (*p) p++;
  }
  if (*p != L'"') return false;
  p++;
  return true;
}

static std::vector<std::pair<std::wstring, std::wstring>> jpairs(const std::wstring &text) {
  std::vector<std::pair<std::wstring, std::wstring>> out;
  const wchar_t *p = text.c_str();
  while (*p && *p != L'[') p++;
  if (*p) p++;
  for (;;) {
    while (*p == L' ' || *p == L',') p++;
    if (*p != L'[') break;
    p++;
    std::wstring k, v;
    if (!jread_str(p, k)) break;
    while (*p == L' ' || *p == L',') p++;
    if (!jread_str(p, v)) break;
    while (*p && *p != L']') p++;
    if (*p) p++;
    out.push_back({k, v});
  }
  return out;
}

// ---------------------------------------------------------------------------

// One request of a site's page: what it asked, its deferral until the app answers it whole.
struct Req {
  int rid;
  ComPtr<ICoreWebView2WebResourceRequestedEventArgs> args;
  ComPtr<ICoreWebView2Deferral> deferral;
  std::vector<uint8_t> body;  // the request's
  bool headed = false;
  int status = 200;
  std::wstring headers;       // "K: V\r\n"…
  std::vector<uint8_t> data;  // the answer's body so far
};

struct WinPlayer;
struct WinDownload;

struct View {
  int vid, kind;
  // the window of the run it is in (win_app.c: the windows of one run; 0 the first): the one in place as it was opened,
  // then the one in place as it is placed (a view a window's frames place goes there); -1, its window closed (hidden,
  // under none, till the app closes it)
  int wid = 0;
  double raster = 0;  // web or video scale when last placed in its own window
  int sid = 0;  // a stream's picture's (kind 4): the stream's id
  WinPlayer *player = NULL;  // native Media Foundation player (kind 1)
  long long z = 0;  // where it is stacked: over those of a lower z (opened later, or raised later: view_tell 5)
  double x = 0, y = 0, w = 0, h = 0, cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
  double r[4] = {0, 0, 0, 0};                // its corners (top left, then round it)
  ComPtr<IDCompositionRectangleClip> round;  // its content cut to its rect, rounded (a corner over 0)
  bool shown = false, placed = false;
  // opened before the run's first frame was drawn (the app's first tree): its web view made only once that frame is
  // done (mb_views_after_first_frame), so the window is shown and drawn first; what the app says to it meanwhile is
  // kept as for one whose web view is still being made
  bool make_after_frame = false;
  bool is_visible = true, suspended = false, suspending = false, muted = false;
  bool loaded = false, failed = false, closed = false, told = false, loading = true;
  std::string html;    // a page's
  std::wstring start;  // a site's first path; a browser's first address
  std::wstring error;          // a browser's (kind 5): why its last page did not load (empty: none)
  int error_kind = 0;          // 0 none, 1 load_failed, 2 renderer_unresponsive, 3 renderer_exited, 4 browser_exited
  std::wstring committed_url;  // a browser's (kind 5): the address of the document on screen (browser_settle_url)
  UINT64 content_nav = 0;      // the navigation whose document is on screen, and whether that is an error page of the
  bool content_error = false;  // browser's own (its address one that did not load: ContentLoading)
  bool browser_focused = false;
  bool browser_fullscreen = false;
  bool pending_focus = false;
  EventRegistrationToken got_focus_tok = {}, lost_focus_tok = {}, fs_tok = {}, src_tok = {};
  bool got_focus_watched = false, lost_focus_watched = false, fs_watched = false, src_watched = false;
  bool user_muted = false;
  bool audio_held = false;  // its page's own audio stopped by the host (sync_audio)
  bool audio_playing = false;
  bool audio_watched = false;
  EventRegistrationToken audio_playing_tok = {};
  // The window of its own a background_playback browser is made in while its app window is hidden; its web view moves to
  // the app's once that shows (apply_visibility): that move wanted and not done yet, and its tries so far.
  HWND hidden_parent_hwnd = NULL;
  bool handoff_due = false;
  int handoff_tries = 0;
  std::wstring icon;   // a browser's (kind 5): validated http(s) favicon URL from ICoreWebView2_15 (empty: none)
  // a browser's partition and the zones it leaves by (leave_zones); the profile it was given as it was opened and the
  // generation of its partition then (browser_gen_of: a partition dropped before its web view is made, it is made
  // in none); whether a person's gesture set off each main-frame navigation under way, by WebView2's NavigationId
  // (a server's redirect of it is the same navigation)
  std::string partition;
  std::vector<std::string> zones;
  std::wstring profile;
  unsigned gen = 0;
  // what else it asked (browser_settings.h's mb_browser_opts: its partition kept on the device, its new windows and the
  // links hovered told to the app, its background); how far its load has come (WebView2's steps: progress_of); the
  // words it was last asked to find (empty: none) and the link last told as hovered
  mb_browser_opts opts = {};
  double progress = 0;
  std::wstring find_term, hovered;
  bool creating = false;  // its web view asked for and not made yet (one ask at most)
  // its downloads watched (WebView2's DownloadStarting, cancelled by default), let go of as it closes
  EventRegistrationToken dl_tok = {};
  bool dl_watched = false;
  // its site media capture permission requests (WebView2's PermissionRequested, deferred until view_tell 10 or closed)
  struct Dialog {
    ComPtr<ICoreWebView2ScriptDialogOpeningEventArgs> args;
    ComPtr<ICoreWebView2Deferral> deferral;
    bool prompt = false;
  };
  std::map<int, Dialog> dialogs;
  int dialog_seq = 0;
  EventRegistrationToken dialog_tok = {};
  bool dialog_watched = false;
  struct MediaAsk {
    ComPtr<ICoreWebView2PermissionRequestedEventArgs> args;
    ComPtr<ICoreWebView2Deferral> deferral;
  };
  EventRegistrationToken perm_tok = {};
  bool perm_watched = false;
  // its iframes watched as they are made (ICoreWebView2_4's FrameCreated), each given its own media permission
  // handler; one that could not be is why its main frame's requests are told as an iframe's from then on
  EventRegistrationToken frame_created_tok = {};
  bool frame_created_watched = false;
  bool subframe_perm_unguarded = false;
  EventRegistrationToken fav_tok = {};
  bool fav_watched = false;
  int media_ask_seq = 0;
  bool unbridged = false;
  // the WebView2 environment its web view is of where not the run's own (`env`): an unbridged site's, offline
  // (unbridged_env); its requests' answers made by it
  ComPtr<ICoreWebView2Environment> env;
  // a browser's preload script (UTF-8, mb_browser_settings_ex's; empty: none), run at each document's start; its first
  // navigation held back till its document-start scripts are in its web view (browser_bridge.h)
  std::string preload;
  mb_bridge_gate gate = {};
  std::map<int, std::shared_ptr<WinDownload>> downloads;
  int download_seq = 0;
  std::map<int, MediaAsk> media_asks;
  // a page's and a site's: when a person's own input last reached it (GetTickCount64, ms: a mouse button pressed down
  // on it, handed to it by mb_views_input; a key WebView2 offers as an accelerator while it has the focus), never a
  // page script's; told with each `said` as its age (`input_age_ms`, -1 where none came yet)
  double last_input_ms = 0;
  bool has_input = false;
  std::map<UINT64, bool> nav_gestures;
  int html_len = 0;
  ComPtr<ICoreWebView2CompositionController> comp;
  ComPtr<ICoreWebView2Controller> ctl;
  ComPtr<ICoreWebView2> web;
  ComPtr<IDCompositionVisual> box;      // clips: at the clip rect
  ComPtr<IDCompositionVisual> content;  // in it: at the view's rect, the web view's root
  // A single pixel stretched under the content and clipped to the same rounded rect. It fills the canvas
  // hole before the first page or video frame, during resize and while the swap chain is being replaced.
  ComPtr<IDCompositionVisual> bg_holder;
  ComPtr<IDCompositionVisual> bg_vis;
  ComPtr<IDCompositionSurface> bg_surf;
  ComPtr<IDCompositionScaleTransform> bg_scale;
  unsigned long bg_drawn = 0;  // the colour (0xRRGGBBFF) in bg_surf
  bool bg_has_surf = false;    // bg_surf drawn and bg_vis's content
  // a site's
  std::deque<std::wstring> said;
  // its words counted as they come (said_push), and as the last frame's beginning saw them (mb_views_waiting)
  unsigned long long said_arrived = 0;
  MbWinSaid said_seen = {0, 0};
  std::map<int, Req *> reqs;
  int next_req = 0;
  double zoom = 1;
  // its picture for snapshots (premultiplied BGRA), being taken
  std::vector<uint8_t> snap;
  int snap_w = 0, snap_h = 0;
  bool snapping = false;
  HCURSOR cursor = NULL;
  // a page's and a site's: the scripts the app sent (view_tell 1), waiting for the page there (loaded, or said
  // something since it started); who takes the mouse on it (view_tell 2); a page grabbed (PNG; still_state 1 grabbing,
  // 2 here, -1 failed)
  std::vector<std::wstring> scripts;
  std::wstring audio_tok;
  bool there = false;
  std::string touch = "all";
  // where the app draws what takes a press over it (view_tell 4: x0 y0 x1 y1 …, points): the canvas's there
  std::vector<double> covers;
  std::vector<uint8_t> still;
  int still_state = 0;
  unsigned int grab_gen = 0;
  // a player's frames' times (view_text 1: ms, comma between; empty, none read), once read
  std::wstring frames;
  bool frames_said = false;
  // a player's (kind 1): its file's type, byte counts, and playback standing
  std::wstring mime;
  double total = -1, given = 0;
  double dur = -1, pos = 0, rate = 1, ahead = 0;
  int playing = 0, vw = 0, vh = 0, drawn = 0, buffering = 0, ended = 0, ready = 0;
  int player_failure = -1;  // -1 other, -4 unsupported or damaged
  ULONGLONG buf_since = 0;  // GetTickCount64 when buffering last turned on (0: not buffering)
  // how it stands (mb_host_view_info) as the app was last told (stood)
  double stood_said[10] = {0};
  int stood_state = 0;
  bool stood_told = false;
};

static std::map<int, View *> views;  // by id
static std::map<int, bool> win_hidden;  // windows currently hidden or minimized, by wid
static int next_vid;
static long long next_z;  // the z the next view opened or raised takes: over all the others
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
static HRESULT win_create_env(const wchar_t *dir, ICoreWebView2EnvironmentOptions *env_opts,
                              ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler *cb) {
  if (win_test_create_env) return win_test_create_env(dir, cb);
  return CreateCoreWebView2EnvironmentWithOptions(runtime_dir(), dir, env_opts, cb);
}
static int runtime;    // what a test says of the runtime (1 installed, -1 not); 0, as the program has it: looked for
static std::deque<std::pair<int, int>> told;  // (id, state) for the app (mb_views_tell)
static std::deque<std::pair<int, int>> grabs;  // (id, state) of pages grabbed, for the app (mb_views_tell)
static std::deque<int> stoods;  // the views whose standing changed, for the app (mb_views_tell)
static int captured;   // the view a button went down on, until it is up
static int hovered;    // the view the pointer was last in
static int captured_buttons;  // the buttons (embed_flags.h MB_EMBED_BTN_*) down on the captured view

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
static void apply_visibility(View *v);
static void resume_view(View *v);
static void maybe_suspend(View *v);
static double scale_now(void);
static View *view_at_in(int wid, double x, double y);

static void clear_hover_view(View *v) {
  if (!v || hovered != v->vid) return;
  hovered = 0;
  if (v->comp)
    v->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{0, 0});
}

static void sync_hover_view(View *v) {
  if (!v || hovered != v->vid) return;
  HWND hw = (HWND)mb_app_hwnd_of(v->wid);
  POINT pt;
  double s = v->raster > 0 ? v->raster : mb_app_scale_for(v->wid);
  if (s <= 0) s = 1.0;
  if (!hw || !GetCursorPos(&pt)) {
    clear_hover_view(v);
    return;
  }
  HWND top = WindowFromPoint(pt);
  if (!top || GetAncestor(top, GA_ROOT) != hw || !ScreenToClient(hw, &pt) || view_at_in(v->wid, pt.x / s, (pt.y - mb_app_top_inset_px(v->wid)) / s) != v)
    clear_hover_view(v);
}

static void sync_hover_for_window(int wid) {
  if (hovered) sync_hover_view(find(hovered));
  // Coalesced in win_app.c (O(1) no-op when !canvas_hovered or already queued): avoids per-view
  // GetCursorPos/WindowFromPoint syscalls during scroll/animation while still reconciling stationary cursors.
  mb_app_sync_canvas_hover(wid);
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

// Its state for the app (host_native.pion's set_outside, kind 2): 1 ready (a page loaded), -1 failed, 0 waiting on the
// app now (a site's request): told between frames (mb_views_tell).
static void outside(View *v, int state) {
  told.push_back({v->vid, state});
  vlog("view %d: told %d", v->vid, state);
  mb_host_request_frame();
}

extern "C" int32_t mb_host_view_info(int32_t vid, double *out);

// How it stands (mb_host_view_info) may have changed: the app told where it did, between frames (mb_views_tell: kind 13,
// packages/ui/src/hostcall.pion's outside_stood), which reads it then, not each frame. Asked as anything changes (what its
// player's page says, its bytes, a page loaded): told only where something did.
static void stood(View *v) {
  if (v->closed) return;
  double now[10];
  int st = mb_host_view_info(v->vid, now);
  if (v->stood_told && st == v->stood_state && !memcmp(now, v->stood_said, sizeof now)) return;
  bool waiting = v->stood_told && std::find(stoods.begin(), stoods.end(), v->vid) != stoods.end();
  v->stood_told = true;
  v->stood_state = st;
  memcpy(v->stood_said, now, sizeof now);
  if (!waiting) stoods.push_back(v->vid);
  mb_host_request_frame();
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

static void tell(View *v, int state) {
  if (v->told && state > 0) return;
  v->told = state > 0;
  outside(v, state);
  stood(v);
}

static void release_view_visuals(View *v);
static bool create_view_visuals(View *v);

static const wchar_t *browser_error_kind_name(int kind) {
  switch (kind) {
    case 1: return L"load_failed";
    case 2: return L"renderer_unresponsive";
    case 3: return L"renderer_exited";
    case 4: return L"browser_exited";
    default: return L"none";
  }
}

static void set_browser_error(View *v, const std::wstring &msg, int kind) {
  v->error = msg;
  v->error_kind = msg.empty() ? 0 : kind;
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
  if (browser_process && v->browser_focused) {
    v->browser_focused = false;
    said_push(v, L"{\"focus\":false}");
  }
}

// The keys go to `to` (NULL: the app's canvas): a focus still queued for any other browser is let go of.
static void browser_focus_elsewhere(const View *to) {
  for (auto &kv : views)
    if (kv.second != to) kv.second->pending_focus = false;
}

static bool win_is_visible(int wid);

static bool browser_is_visible_now(const View *v) {
  return v && !v->closed && v->wid >= 0 && v->shown && v->placed && win_is_visible(v->wid);
}

static void browser_clear_unresponsive(View *v) {
  if (v && v->kind == 5 && !v->closed && v->error_kind == 2) {
    set_browser_error(v, L"", 0);
    mb_host_request_frame();
  }
}

static void browser_try_apply_pending_focus(View *v) {
  // (still in its hidden parent: kept till it is moved into its window, destroy_hidden_parent)
  if (!v || v->kind != 5 || v->closed || !v->pending_focus || v->hidden_parent_hwnd) return;
  if (v->placed && !browser_is_visible_now(v)) {
    v->pending_focus = false;
    return;
  }
  if (v->ctl && browser_is_visible_now(v)) {
    v->pending_focus = false;
    if (mb_app_may_focus()) v->ctl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
  }
}

static void fail(View *v, const char *why, HRESULT hr) {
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
  // (a web view with no web view made, and none to come: its backing let go of. One whose page alone failed keeps it,
  // its web view there for the next page)
  if (!v->ctl && is_web(v) && !v->closed && v->box) {
    release_view_visuals(v);
    mb_render_commit();
  }
  if ((v->kind != 1 && v->loaded) || v->closed || v->failed) return;
  v->failed = true;
  vlog("view %d: failed: %s (0x%08lx)", v->vid, why, (unsigned long)hr);
  tell(v, -1);
  apply_visibility(v);
}

#include "win_player.h"

static double scale_now(void) { return mb_app_scale(); }

// Its box put among the others' of its window as its z says: under the lowest of those over it, else over them all.
// (AddVisual with no reference visual and insertAbove TRUE puts it under all of them: FALSE, over them.)
static void stack(View *v) {
  IDCompositionVisual *under = (IDCompositionVisual *)mb_render_views_visual_of(v->wid);
  bool reattaching = v->player && v->player->layer_waiting;
  if (v->player) {
    WinPlayer *p = v->player;
    // An opaque fallback may be permanent or waiting for a composed chain.
    p->layer_waiting = !under && mb_render_views_retrying(v->wid);
    if (!under) {
      p->presented = false;
      p->layer_failed = !p->layer_waiting && mb_render_device();
    } else if (!v->box && (reattaching || !p->layer_failed)) {
      p->layer_failed = false;
      win_player_create_layer(v);
    }
  }
  if (under && v->box) {
    View *over = NULL;
    for (auto &kv : views) {
      View *o = kv.second;
      if (o != v && o->wid == v->wid && o->box && o->z > v->z && (!over || o->z < over->z)) over = o;
    }
    under->RemoveVisual(v->box.Get());
    HRESULT hr = under->AddVisual(v->box.Get(), FALSE, over ? over->box.Get() : NULL);
    if (v->player) v->player->layer_failed = FAILED(hr);
  }
  if (reattaching && !v->player->layer_waiting) win_player_device_restored(v);
}

// Media is black before the first picture. Match WebView2's default background for pages (0xRRGGBBFF),
// including the browser's explicit opt-out of an opaque background.
static unsigned long view_bg_rgba(const View *v) {
  if (v->kind == 1 || v->kind == 4) return 0x000000FFul;
  unsigned long raw = (v->kind == 5 && v->opts.has_bg) ? v->opts.bg : 0xFFFFFFFFul;
  if ((raw & 255ul) == 0) return 0ul;
  return (raw & 0xFFFFFF00ul) | 0xFFul;
}

// Whether the backing changed and needs a commit. A missing context is retried at placement.
static bool sync_view_bg_visual(View *v) {
  if (!v || !v->bg_vis) return false;
  unsigned long eff = view_bg_rgba(v);
  if (eff == 0ul) {
    if (!v->bg_has_surf && !v->bg_surf) return false;
    v->bg_vis->SetContent(NULL);
    v->bg_surf.Reset();
    v->bg_has_surf = false;
    v->bg_drawn = 0;
    return true;
  }
  if (v->bg_has_surf && v->bg_drawn == eff) return false;
  IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
  ID3D11DeviceContext *ctx = (ID3D11DeviceContext *)mb_render_context();
  if (!dc || !ctx) return false;
  if (!v->bg_surf &&
      FAILED(dc->CreateSurface(1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &v->bg_surf))) {
    v->bg_surf.Reset();
    return false;
  }
  // (its pixel where BeginDraw says: a surface may be a part of a larger one, at an offset in it)
  POINT off = {0, 0};
  ComPtr<ID3D11Texture2D> tex;
  HRESULT hr = v->bg_surf->BeginDraw(NULL, IID_PPV_ARGS(&tex), &off);
  if (SUCCEEDED(hr)) {
    D3D11_BOX box = {(UINT)off.x, (UINT)off.y, 0, (UINT)off.x + 1, (UINT)off.y + 1, 1};
    uint32_t r = (uint32_t)(eff >> 24 & 255ul), g = (uint32_t)(eff >> 16 & 255ul), b = (uint32_t)(eff >> 8 & 255ul);
    uint32_t bgra = (0xFFu << 24) | (r << 16) | (g << 8) | b;
    ctx->UpdateSubresource(tex.Get(), 0, &box, &bgra, 4, 4);
    tex.Reset();  // (the texture let go of before EndDraw)
    hr = v->bg_surf->EndDraw();
  }
  if (FAILED(hr)) {
    // (none shown rather than a pixel half drawn: tried again as it is next placed)
    bool had = v->bg_has_surf;
    v->bg_vis->SetContent(NULL);
    v->bg_surf.Reset();
    v->bg_has_surf = false;
    v->bg_drawn = 0;
    return had;
  }
  v->bg_vis->SetContent(v->bg_surf.Get());
  v->bg_has_surf = true;
  v->bg_drawn = eff;
  return true;
}

// A view's visuals let go of: its box off its window's, its backing and content with it.
static void release_view_visuals(View *v) {
  if (v->wid >= 0 && v->box) {
    IDCompositionVisual *under = (IDCompositionVisual *)mb_render_views_visual_of(v->wid);
    if (under) under->RemoveVisual(v->box.Get());
  }
  v->round.Reset();
  v->bg_scale.Reset();
  v->bg_surf.Reset();
  v->bg_vis.Reset();
  v->bg_holder.Reset();
  v->content.Reset();
  v->box.Reset();
  v->bg_has_surf = false;
  v->bg_drawn = 0;
}

// Build the subtree hidden until placement. The caller stacks it: stack itself can recreate a player's layer.
static bool create_view_visuals(View *v) {
  IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
  if (!dc || FAILED(dc->CreateVisual(&v->box)) || FAILED(dc->CreateVisual(&v->bg_holder)) ||
      FAILED(dc->CreateVisual(&v->bg_vis)) || FAILED(dc->CreateVisual(&v->content)) ||
      FAILED(v->bg_vis->SetBitmapInterpolationMode(DCOMPOSITION_BITMAP_INTERPOLATION_MODE_NEAREST_NEIGHBOR)) ||
      FAILED(v->bg_holder->AddVisual(v->bg_vis.Get(), FALSE, NULL)) ||
      FAILED(v->box->AddVisual(v->bg_holder.Get(), FALSE, NULL)) ||
      FAILED(v->box->AddVisual(v->content.Get(), TRUE, v->bg_holder.Get())) ||
      FAILED(v->box->SetClip(D2D_RECT_F{0, 0, 0, 0}))) {
    release_view_visuals(v);
    return false;
  }
  sync_view_bg_visual(v);
  return true;
}

// Keep an existing web view's placement when its controller arrives.
static bool ensure_web_visuals(View *v) {
  if (v->wid < 0 || !mb_render_views_visual_of(v->wid) || !mb_render_dcomp()) return false;
  if (v->box && v->content) {
    sync_view_bg_visual(v);
    return true;
  }
  if (v->box || v->content) release_view_visuals(v);
  if (!create_view_visuals(v)) return false;
  stack(v);  // over the views opened (or raised) before it, under those raised since
  return true;
}

// How the views are stacked, the lowest first (VIEWSTACK: scripts/host_contract.sh HOST views compares it with the
// order the app told, VIEWSTACKTOLD).
static void say_stack(void) {
  std::vector<View *> order;
  for (auto &kv : views) order.push_back(kv.second);
  std::sort(order.begin(), order.end(), [](View *a, View *b) { return a->z < b->z; });
  std::string line = "VIEWSTACK";
  for (View *v : order) line += " " + std::to_string(v->vid);
  vlog_stdout("%s", line.c_str());
}

// Taken to the window in place where it is in another (a window's frames placing it: the app's tree draws it there now):
// its box off that window's views and among this one's, its web view's window this one (its input, its scale).
static void moved_here(View *v) {
  int wid = mb_app_wid();
  if (v->wid == wid) return;
  IDCompositionVisual *was = (IDCompositionVisual *)mb_render_views_visual_of(v->wid);
  if (was && v->box) was->RemoveVisual(v->box.Get());
  if (captured == v->vid) {
    captured = 0;
    ReleaseCapture();
  }
  clear_hover_view(v);
  vlog("view %d: to window %d from %d", v->vid, wid, v->wid);
  v->wid = wid;
  stack(v);
  if (v->ctl && !v->hidden_parent_hwnd) v->ctl->put_ParentWindow((HWND)mb_app_hwnd_now());
}

static bool win_is_visible(int wid) {
  if (wid < 0) return false;
  auto it = win_hidden.find(wid);
  return it == win_hidden.end() || !it->second;
}

// Whether WebView2 should keep its controller visible: a view on screen in a visible window, or one whose frame or
// snapshot is being captured.
static bool should_be_visible(const View *v) {
  if (v->wid < 0) return false;
  bool on_screen = v->shown && v->placed && win_is_visible(v->wid);
  if (v->snapping || v->still_state == 1) return true;
  return on_screen;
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

static HWND browser_create_parent_hwnd(View *v) {
  HWND own = v && v->wid >= 0 ? (HWND)mb_app_hwnd_of(v->wid) : (HWND)mb_app_hwnd();
  if (v && v->kind == 5 && v->opts.background_playback && (!own || !IsWindowVisible(own))) {
    if (!v->hidden_parent_hwnd) v->hidden_parent_hwnd = win_cookie_create_hidden_hwnd();
    if (v->hidden_parent_hwnd) return v->hidden_parent_hwnd;
  }
  // (the first window, whichever it is in: `made` moves it to its own, the one it is in by then)
  return (HWND)mb_app_hwnd();
}

// Whether the WebView2 controller of a view put away is idle enough to suspend its renderer process
// (ICoreWebView2_3::TrySuspend).
static bool can_suspend(const View *v) {
  if (v->closed || !v->web || !v->ctl || should_be_visible(v)) return false;
  // (one only out of sight with its window is not: between two songs it plays nothing, and the next must start)
  if (!page_held(v)) return false;
  if (!v->loaded || !v->told || v->loading || v->failed || v->snapping || v->still_state == 1) return false;
  if (!v->scripts.empty() || !v->reqs.empty()) return false;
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

static void apply_visibility(View *v);

// A web view's move out of its hidden parent that could not be done (its window told shown before Windows has it so, or
// the move refused): tried again a second long, then as its window or its place is next told.
#define HANDOFF_RETRY_MS 50
#define HANDOFF_TRIES 20
static UINT_PTR handoff_timer;
static VOID CALLBACK handoff_timer_proc(HWND, UINT, UINT_PTR, DWORD) {
  std::vector<int> due;
  for (auto &kv : views)
    if (kv.second->handoff_due) due.push_back(kv.first);
  bool left = false;
  for (int vid : due) {
    View *v = find(vid);
    if (!v) continue;
    v->handoff_due = false;
    if (++v->handoff_tries >= HANDOFF_TRIES) continue;
    apply_visibility(v);
    v = find(vid);
    if (v && v->handoff_due) left = true;
  }
  if (!left && handoff_timer) {
    KillTimer(NULL, handoff_timer);
    handoff_timer = 0;
  }
}
static void handoff_later(View *v) {
  if (v->handoff_tries >= HANDOFF_TRIES) return;
  v->handoff_due = true;
  if (!handoff_timer) handoff_timer = SetTimer(NULL, 0, HANDOFF_RETRY_MS, handoff_timer_proc);
}

// Synchronize WebView2 controller visibility and renderer suspension (or native player visibility) with current state.
static void apply_visibility(View *v) {
  if (!v || v->closed) return;
  if (v->kind == 1) {
    win_player_set_visible(v, v->wid >= 0 && v->shown && v->placed && win_is_visible(v->wid));
    return;
  }
  if (!v->ctl) return;
  bool on_screen = !put_away(v) && win_is_visible(v->wid);
  bool vis = should_be_visible(v);
  if (vis) {
    if (v->hidden_parent_hwnd && on_screen) {
      HWND target = (HWND)mb_app_hwnd_of(v->wid);
      if (!target || !IsWindow(target) || !IsWindowVisible(target) || FAILED(v->ctl->put_ParentWindow(target))) {
        // (kept in its hidden parent, unseen and without the focus, till a later try)
        handoff_later(v);
        if (v->is_visible) {
          v->ctl->put_IsVisible(FALSE);
          v->is_visible = false;
        }
        sync_view_audio(v);
        return;
      }
      destroy_hidden_parent(v);
    }
    resume_view(v);
    if (!on_screen) clear_hover_view(v);
    sync_view_audio(v);
    if (!v->is_visible) {
      v->ctl->put_IsVisible(TRUE);
      v->is_visible = true;
    }
    if (on_screen) browser_try_apply_pending_focus(v);
    return;
  }
  if (v->placed && v->pending_focus) v->pending_focus = false;
  v->handoff_due = false;
  v->handoff_tries = 0;
  clear_hover_view(v);
  if (captured == v->vid) {
    captured = 0;
    ReleaseCapture();
  }
  // (suspended while put away, and no longer, its window still out of sight: it plays on)
  if (v->suspended && !page_held(v)) resume_view(v);
  sync_view_audio(v);
  // A page waiting on kDrawn will draw no rAF frames while hidden: tell ready now so it does not stall.
  if (v->kind == 2 && v->loaded && !v->told) tell(v, 1);
  if (v->is_visible) {
    v->ctl->put_IsVisible(FALSE);
    v->is_visible = false;
  }
  if (!v->snap.empty()) {
    v->snap.clear();
    v->snap.shrink_to_fit();
    v->snap_w = v->snap_h = 0;
  }
  maybe_suspend(v);
}

// Placed as it was last told: its box at the clip, the web view (and its backing) at its rect within it, hidden by an
// empty clip. A web view's backing placed before its web view is made, committed with the frame that cuts its hole.
static void apply_place(View *v) {
  if (v->wid < 0) return;
  // A device rebuild or async WebView2 creation can place a view belonging to
  // another window while another window is current: resolve that window's own
  // scale instead of skipping non-media views.
  bool here = v->wid == mb_app_wid();
  double s = here ? scale_now() : mb_app_scale_for(v->wid);
  if (!(s > 0)) s = v->raster;
  if (!(s > 0)) return;
  bool media = v->kind == 1 || v->kind == 4;
  if (media) {
    v->raster = s;
    if (!v->box) return apply_visibility(v);
  }
  if (!v->box || (!v->ctl && !v->bg_holder && v->kind != 4 && v->kind != 1)) return;
  ComPtr<ICoreWebView2Controller3> c3;
  if (v->ctl && v->raster != s && SUCCEEDED(v->ctl.As(&c3))) c3->put_RasterizationScale(s), v->raster = s;
  double bx = round(v->cx0 * s), by = round(v->cy0 * s);
  v->box->SetOffsetX((float)bx);
  v->box->SetOffsetY((float)by);
  D2D_RECT_F clip = {0, 0, 0, 0};
  if (v->shown) clip = {0, 0, (float)fmax(0, round(v->cx1 * s) - bx), (float)fmax(0, round(v->cy1 * s) - by)};
  v->box->SetClip(clip);
  // its content's edges each on the device pixel nearest it (right minus left, not its width rounded: that can land a
  // pixel off the hole's edge)
  double px0 = round(v->x * s), py0 = round(v->y * s);
  double pw = fmax(0, round((v->x + fmax(0, v->w)) * s) - px0), ph = fmax(0, round((v->y + fmax(0, v->h)) * s) - py0);
  v->content->SetOffsetX((float)(px0 - bx));
  v->content->SetOffsetY((float)(py0 - by));
  RECT r = {0, 0, (LONG)pw, (LONG)ph};
  if (v->ctl) v->ctl->put_Bounds(r);
  // its backing at the same rect: its pixel (drawn again where the device had no context as it opened) stretched to it
  // (the clip on the holder, the scale on the pixel's visual under it: a clip is cut in its own visual's space)
  if (v->bg_holder && v->bg_vis) {
    sync_view_bg_visual(v);
    v->bg_holder->SetOffsetX((float)(px0 - bx));
    v->bg_holder->SetOffsetY((float)(py0 - by));
    IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
    if (!v->bg_scale && dc && SUCCEEDED(dc->CreateScaleTransform(&v->bg_scale)) && v->bg_scale)
      v->bg_vis->SetTransform(v->bg_scale.Get());
    if (v->bg_scale) {
      v->bg_scale->SetCenterX(0.0f);
      v->bg_scale->SetCenterY(0.0f);
      v->bg_scale->SetScaleX((float)pw);
      v->bg_scale->SetScaleY((float)ph);
    }
  }
  // its corners round (as the hole the app paints for it): its content's visual cut to its rect, rounded
  if (v->r[0] != 0 || v->r[1] != 0 || v->r[2] != 0 || v->r[3] != 0) {
    IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
    if (!v->round && dc) dc->CreateRectangleClip(&v->round);
    if (v->round) {
      float r0 = (float)(fabs(v->r[0]) * s), r1 = (float)(fabs(v->r[1]) * s);
      float r2 = (float)(fabs(v->r[2]) * s), r3 = (float)(fabs(v->r[3]) * s);
      v->round->SetLeft(0.0f);
      v->round->SetTop(0.0f);
      v->round->SetRight((float)pw);
      v->round->SetBottom((float)ph);
      v->round->SetTopLeftRadiusX(r0);
      v->round->SetTopLeftRadiusY(r0);
      v->round->SetTopRightRadiusX(r1);
      v->round->SetTopRightRadiusY(r1);
      v->round->SetBottomRightRadiusX(r2);
      v->round->SetBottomRightRadiusY(r2);
      v->round->SetBottomLeftRadiusX(r3);
      v->round->SetBottomLeftRadiusY(r3);
      v->content->SetClip(v->round.Get());
      if (v->bg_holder) v->bg_holder->SetClip(v->round.Get());
    }
  } else if (v->round) {
    v->content->SetClip((IDCompositionClip *)NULL);
    if (v->bg_holder) v->bg_holder->SetClip((IDCompositionClip *)NULL);
    v->round.Reset();
  }
  apply_visibility(v);
  // Device restoration commits all windows together. Only the current window needs hover and frame work.
  if (here) {
    sync_hover_for_window(v->wid);
    mb_render_commit_with_frame();
  }
  // (a stream's or native player's picture stretched to its rect: committed with the frame too)
  if (v->kind == 4) mb_stream_placed(v->sid, pw, ph, s);
  else if (v->kind == 1) win_player_placed(v, pw, ph);
  // where it is now, in device pixels (scripts/host_contract.sh HOST views compares it with VIEWTOLD)
  if (v->shown) {
    double k0 = v->round ? fabs(v->r[0]) * s : 0.0, k1 = v->round ? fabs(v->r[1]) * s : 0.0;
    double k2 = v->round ? fabs(v->r[2]) * s : 0.0, k3 = v->round ? fabs(v->r[3]) * s : 0.0;
    vlog_stdout("VIEWAT %d %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f %.4f", v->vid, px0, py0, pw, ph, bx, by,
                bx + clip.right, by + clip.bottom, fmax(fmax(k0, k1), fmax(k2, k3)), k0, k1, k2, k3);
  }
}

// ---- its picture for snapshots ----

static void decode_snap(View *v, IStream *st) {
  LARGE_INTEGER zero = {};
  st->Seek(zero, STREAM_SEEK_SET, NULL);
  ComPtr<IWICImagingFactory> wic;
  ComPtr<IWICBitmapDecoder> dec;
  ComPtr<IWICBitmapFrameDecode> frame;
  ComPtr<IWICBitmapSource> conv;
  UINT w = 0, h = 0;
  if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) ||
      FAILED(wic->CreateDecoderFromStream(st, NULL, WICDecodeMetadataCacheOnDemand, &dec)) ||
      FAILED(dec->GetFrame(0, &frame)) ||
      FAILED(WICConvertBitmapSource(GUID_WICPixelFormat32bppPBGRA, frame.Get(), &conv)) ||
      FAILED(conv->GetSize(&w, &h)) || !w || !h) {
    vlog("view %d: its picture could not be read", v->vid);
    return;
  }
  std::vector<uint8_t> px((size_t)w * h * 4);
  if (FAILED(conv->CopyPixels(NULL, w * 4, (UINT)px.size(), px.data()))) return;
  v->snap.swap(px);
  v->snap_w = (int)w;
  v->snap_h = (int)h;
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
  if (!v->there || !v->web || v->closed || v->unbridged || v->scripts.empty()) return;
  if (v->suspended) resume_view(v);
  if (v->suspended || v->suspending) return;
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
    ok = rule == 'g';
    if (rule == 'l') leave_by(v, u.c_str(), gesture);
    if (!ok && have_nav) v->nav_gestures.erase(nav);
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
  if (SUCCEEDED(a->get_NavigationId(&nav))) v->nav_gestures.erase(nav);
  BOOL ok = FALSE;
  a->get_IsSuccess(&ok);
  COREWEBVIEW2_WEB_ERROR_STATUS st = COREWEBVIEW2_WEB_ERROR_STATUS_UNKNOWN;
  a->get_WebErrorStatus(&st);
  // a page that came with an HTTP error status (the app's 404, a 502 saying why) is a page shown
  ComPtr<ICoreWebView2NavigationCompletedEventArgs2> a2;
  int code = 0;
  if (!ok && SUCCEEDED(a->QueryInterface(IID_PPV_ARGS(&a2)))) a2->get_HttpStatusCode(&code);
  v->loading = false;
  v->progress = 1;
  mb_host_request_frame();
  if (v->closed) return;
  if (ok || code > 0) {
    v->there = true;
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
  if (st == COREWEBVIEW2_WEB_ERROR_STATUS_OPERATION_CANCELED) return;
  // a browser's: said (offline, a certificate refused, a host not found), the view kept for the next
  if (v->kind == 5) {
    v->icon.clear();
    set_browser_error(v, web_error_words(st), 1);
    vlog("view %d: browser page failed: %s", v->vid, utf8(v->error.c_str()).c_str());
    tell(v, 1);
    apply_visibility(v);
    return;
  }
  fail(v, "the page could not be loaded", (HRESULT)st);
}

static void set_web_background(View *v, unsigned long rgba);
static void win_cookie_finish_drain_partition(const std::string &partition);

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
  double age = v->has_input ? (double)GetTickCount64() - v->last_input_ms : -1.0;
  if (v->has_input && age < 0) age = 0;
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
        L"window.invarHost={post:function(t){window.chrome.webview.postMessage(String(t))}};";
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
                double age = v->has_input ? (double)GetTickCount64() - v->last_input_ms : -1.0;
                if (v->has_input && age < 0) age = 0;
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
  if (v->kind == 5 && (v->opts.bridge || v->opts.preload)) {
    if (v->opts.bridge) mb_bridge_gate_add(&v->gate);
    if (v->opts.preload) mb_bridge_gate_add(&v->gate);
    if (v->opts.bridge)
      gate_script(v, L"window.invarHost={post:function(t){window.chrome.webview.postMessage(String(t))}};",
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

static void made(View *v, ICoreWebView2CompositionController *cc) {
  v->comp = cc;
  // (its visuals made as it opened, its backing placed since: made here only where they could not be then)
  if (FAILED(cc->QueryInterface(IID_PPV_ARGS(&v->ctl))) || FAILED(v->ctl->get_CoreWebView2(&v->web)) ||
      !ensure_web_visuals(v)) {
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
  cc->put_RootVisualTarget(v->content.Get());
  // (made with the first window as its own: its window the one it is in, if another; keep hidden_parent_hwnd until
  // apply_visibility verifies target visibility and put_ParentWindow success)
  if (v->wid > 0 && !v->hidden_parent_hwnd) v->ctl->put_ParentWindow((HWND)mb_app_hwnd_of(v->wid));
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
  // A page can hold keyboard focus. Offer its accelerator keys to the app's window-wide handler first; other keys
  // stay with the page. The app decides using the same configurable bindings as it uses over its own canvas.
  v->ctl->add_AcceleratorKeyPressed(
      Callback<ICoreWebView2AcceleratorKeyPressedEventHandler>(
          [vid](ICoreWebView2Controller *, ICoreWebView2AcceleratorKeyPressedEventArgs *a) -> HRESULT {
            View *view = find(vid);
            COREWEBVIEW2_KEY_EVENT_KIND kind;
            UINT key = 0;
            if (!view || view->closed || !is_web(view) ||
                FAILED(a->get_KeyEventKind(&kind)) || FAILED(a->get_VirtualKey(&key)) ||
                (kind != COREWEBVIEW2_KEY_EVENT_KIND_KEY_DOWN && kind != COREWEBVIEW2_KEY_EVENT_KIND_SYSTEM_KEY_DOWN))
              return S_OK;
            // (a person's own key on its page: WebView2's from the system's keyboard, none a script makes; plain
            // character keys are the page's alone and never offered here)
            view->last_input_ms = (double)GetTickCount64();
            view->has_input = true;
            // (a character the page is typed with AltGr: its own, no shortcut of the app's)
            int32_t mods = 0;
            if (mb_win_key_types(key, &mods)) return S_OK;
            int code = key == VK_LEFT ? 3 : key == VK_RIGHT ? 4 : key == VK_UP ? 5 : key == VK_DOWN ? 6 :
                       key == VK_RETURN ? 7 : key == VK_ESCAPE ? 17 : 0;
            if (!code) {
              UINT ch = MapVirtualKeyW(key, MAPVK_VK_TO_CHAR) & 0x7FFF;
              if (ch >= 'A' && ch <= 'Z') ch += 'a' - 'A';
              if (ch >= 32) code = 1000 + (int)ch;
            }
            if (code && mb_host_window_key(code, mods)) a->put_Handled(TRUE);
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
            if (v && v->kind == 5 && uri && v->web) {
              char rule = browser_rule(uri);
              if (rule == 'g' && in_zones(v, uri)) rule = 'l';
              BOOL user = FALSE;
              a->get_IsUserInitiated(&user);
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
                v->web->Navigate(uri);
              } else if (rule == 'l') {
                leave_by(v, uri, user != FALSE);
              }
            } else if (v && (v->kind == 2 || v->kind == 3) && uri && v->web) {
              // (a page's or a site's: none made. A site's own host's address goes there in this view, as a link of
              // its followed (as Android's WebView, with no window of another, Apple's and Linux's do; WebView2 says
              // no method, as a browser's above); a page's own and about: nothing; any other said to the app (leave),
              // page_left_by's)
              BOOL user = FALSE;
              a->get_IsUserInitiated(&user);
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
  if (v->kind == 3) {
    // (a site's new document cancels its pending media prompts, as a browser's)
    v->web->add_ContentLoading(Callback<ICoreWebView2ContentLoadingEventHandler>(
                                   [vid](ICoreWebView2 *, ICoreWebView2ContentLoadingEventArgs *) -> HRESULT {
                                     View *v = find(vid);
                                     if (v && !v->closed) deny_pending_media(v, true);
                                     return S_OK;
                                   }).Get(),
                               &tok);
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
                  if (!is_new) browser_settle_url(v);
                  browser_clear_unresponsive(v);
                  mb_host_request_frame();
                  return S_OK;
                })
                .Get(),
            &v->src_tok))) {
      v->src_watched = true;
    }
    if (SUCCEEDED(v->ctl->add_GotFocus(
            Callback<ICoreWebView2FocusChangedEventHandler>(
                [vid](ICoreWebView2Controller *, IUnknown *) -> HRESULT {
                  View *v = find(vid);
                  if (!v || v->closed) return S_OK;
                  browser_focus_elsewhere(v);
                  if (!v->browser_focused) {
                    v->browser_focused = true;
                    said_push(v, L"{\"focus\":true}");
                    mb_host_request_frame();
                  }
                  return S_OK;
                })
                .Get(),
            &v->got_focus_tok))) {
      v->got_focus_watched = true;
    }
    if (SUCCEEDED(v->ctl->add_LostFocus(
            Callback<ICoreWebView2FocusChangedEventHandler>(
                [vid](ICoreWebView2Controller *, IUnknown *) -> HRESULT {
                  View *v = find(vid);
                  if (!v || v->closed) return S_OK;
                  if (v->browser_focused) {
                    v->browser_focused = false;
                    said_push(v, L"{\"focus\":false}");
                    mb_host_request_frame();
                  }
                  return S_OK;
                })
                .Get(),
            &v->lost_focus_tok))) {
      v->lost_focus_watched = true;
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
                  browser_page_gone(bv, false);
                  set_browser_error(bv, L"the page's process ended", 3);
                } else {
                  set_browser_error(bv, L"the page stopped answering", 2);
                }
                bv->loading = false;
                mb_host_request_frame();
              } else if (kind == COREWEBVIEW2_PROCESS_FAILED_KIND_BROWSER_PROCESS_EXITED) {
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
  std::wstring url = v->kind == 5   ? v->start
                    : v->kind == 3 ? std::wstring(kSite) + (v->start.empty() ? L"/" : v->start)
                                   : std::wstring(kPage) + L"/";
  if (v->kind == 5) flush_pending_cookies(v);
  HRESULT hr = v->web->Navigate(url.c_str());
  if (FAILED(hr)) fail(v, "its page could not be asked for", hr);
  if (v->kind == 5 && v->opts.persistent && !v->failed) {
    win_cookie_finish_drain_partition(v->partition);
  }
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
    v->creating = true;
    if (win_test_on_ctrl_req) win_test_on_ctrl_req(vid);
    hr = e10->CreateCoreWebView2CompositionControllerWithOptions(browser_create_parent_hwnd(v), opts.Get(), done.Get());
    if (FAILED(hr)) {
      View *cur = find(vid);
      if (cur && cur->creating && !cur->comp && !cur->closed && !cur->failed)
        cur->creating = false, fail(cur, "its web view could not be asked for", hr);
    }
    return;
  }
  v->creating = true;
  if (win_test_on_ctrl_req) win_test_on_ctrl_req(vid);
  if (v->kind != 2 && SUCCEEDED(env.As(&e10)) && SUCCEEDED(e10->CreateCoreWebView2ControllerOptions(&opts))) {
    opts->put_IsInPrivateModeEnabled(TRUE);
    hr = e10->CreateCoreWebView2CompositionControllerWithOptions((HWND)mb_app_hwnd(), opts.Get(), done.Get());
  } else {
    hr = e3->CreateCoreWebView2CompositionController((HWND)mb_app_hwnd(), done.Get());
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
  v->env = unbridged_env;
  v->creating = true;
  ComPtr<ICoreWebView2Environment10> e10;
  ComPtr<ICoreWebView2ControllerOptions> opts;
  HRESULT hr;
  if (SUCCEEDED(unbridged_env.As(&e10)) && SUCCEEDED(e10->CreateCoreWebView2ControllerOptions(&opts))) {
    opts->put_IsInPrivateModeEnabled(TRUE);
    if (win_test_on_ctrl_req) win_test_on_ctrl_req(vid);
    hr = e10->CreateCoreWebView2CompositionControllerWithOptions((HWND)mb_app_hwnd(), opts.Get(),
                                                                 made_when(vid).Get());
  } else {
    if (win_test_on_ctrl_req) win_test_on_ctrl_req(vid);
    hr = e3->CreateCoreWebView2CompositionController((HWND)mb_app_hwnd(), made_when(vid).Get());
  }
  if (FAILED(hr)) {
    View *cur = find(vid);
    if (cur && cur->creating && !cur->comp && !cur->closed && !cur->failed)
      cur->creating = false, fail(cur, "its web view could not be asked for", hr);
  }
}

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

// `path` and all in it deleted (a link in it, a junction, deleted itself, never followed): whether none of it is left.
static bool rm_tree(const std::wstring &path) {
  DWORD a = GetFileAttributesW(path.c_str());
  if (a == INVALID_FILE_ATTRIBUTES) {
    DWORD e = GetLastError();
    return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND;
  }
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

// `partition` dropped: being deleted from the device from now (its tombstone written), at once where no browser
// keeping it is open.
static void kept_drop(const std::string &partition) {
  kept_sweep();
  std::string hex = kept_hex(partition);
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
static ICoreWebView2 *win_cookie_find_live_web(const std::string &partition, bool persistent, unsigned cur_gen);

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
static BOOL CALLBACK runtime_find(PINIT_ONCE once, PVOID arg, PVOID *ctx_out) {
  (void)once;
  (void)arg;
  (void)ctx_out;
  LPWSTR ver = NULL;
  HRESULT hr = GetAvailableCoreWebView2BrowserVersionString(runtime_dir(), &ver);
  runtime_found = SUCCEEDED(hr) && ver && *ver ? 1 : -1;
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

// ---------------------------------------------------------------------------
// The host API the app calls

// A stream's picture (kind 4): its box and the visual its layer goes in, ready at once (told as the app has its ticket:
// at the next frame).
static View *open_stream_view(int sid) {
  IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
  if (!dc || sid <= 0 || !mb_stream_layers_here()) return NULL;
  View *v = new (std::nothrow) View;
  if (!v) return NULL;
  v->kind = 4;
  v->wid = mb_app_wid();
  if (!create_view_visuals(v)) {
    delete v;
    return NULL;
  }
  v->sid = sid;
  v->touch = "through";  // a picture takes no input: the app's over it
  v->loaded = true;
  v->loading = false;
  return v;
}

extern "C" int32_t mb_host_view_open(int32_t kind, moonbit_string_t arg) {
  if (kind == 4) {
    std::wstring a = wstr(arg);
    View *v = open_stream_view(_wtoi(a.c_str()));
    if (!v) return 0;
    v->vid = ++next_vid;
    v->z = ++next_z;
    views[v->vid] = v;
    stack(v);
    mb_stream_attach(v->sid, v->content.Get());
    vlog("view %d: open stream %d's layer", v->vid, v->sid);
    tell(v, 1);
    return v->vid;
  }
  if (kind == 1) {
    // (memory out: no view, 0, never std::bad_alloc thrown across the C boundary: std::terminate)
    View *v = new (std::nothrow) View;
    if (!v) return 0;
    v->vid = ++next_vid;
    v->kind = 1;
    v->wid = mb_app_wid();
    v->z = ++next_z;
    if (!win_player_init(v, wstr(arg))) {
      delete v;
      return 0;
    }
    views[v->vid] = v;
    stack(v);
    vlog("view %d: open native player (%s)", v->vid, utf8(v->mime.c_str()).c_str());
    v->player->cache->start_probe();
    return v->vid;
  }
  if (kind != 2 && kind != 3 && kind != 5) return 0;
  // (a site's start, and its settings past a line break: ui's NativeView::site, `media_ask` / `bridged`, read whole or
  // refused: browser_settings.h's mb_site_settings_opts)
  std::wstring site_start = kind == 3 ? wstr(arg) : std::wstring();
  int site_media_ask = 0;
  int site_bridged = 1;
  size_t snl = site_start.find(L'\n');
  if (snl != std::wstring::npos) {
    std::string json = utf8(site_start.c_str() + snl + 1, (int)(site_start.size() - snl - 1));
    site_start.resize(snl);
    if (json.find('\0') != std::string::npos || site_start.find(L'\r') != std::wstring::npos ||
        site_start.find(L'\0') != std::wstring::npos ||
        !mb_site_settings_opts(json.c_str(), &site_media_ask, &site_bridged)) {
      vlog("view: site refused its settings");
      return 0;
    }
  }
  // (a browser's address, and its settings past a line break: ui's browser_settings, `partition` and `leave_zones`)
  std::wstring first = kind == 5 ? wstr(arg) : std::wstring();
  std::string partition, preload;
  std::vector<std::string> zones;
  mb_browser_opts bopts = {};
  size_t nl = first.find(L'\n');
  if (nl != std::wstring::npos) {
    std::string json = utf8(first.c_str() + nl + 1, (int)(first.size() - nl - 1));
    first.resize(nl);
    char *part = NULL, **zs = NULL, *pre = NULL;
    size_t nz = 0, pre_len = 0;
    // (read whole or refused: browser_settings.h; a NUL in it, which would end the C string short, refused too)
    if (json.find('\0') != std::string::npos ||
        !mb_browser_settings_ex(json.c_str(), &part, &zs, &nz, &bopts, &pre, &pre_len)) {
      vlog("view: browser refused its settings");
      return 0;
    }
    partition = part;
    for (size_t i = 0; i < nz; i++) zones.push_back(zs[i]);
    mb_browser_settings_free(part, zs, nz);
    if (pre) preload.assign(pre, pre_len);
    free(pre);
  }
  if (kind == 5 && !browser_addr_ok(first)) {
    vlog("view: browser refused its first address");
    return 0;
  }
  // (before the run's first frame is begun (the app's first tree, its window not made yet), taken now and made once that
  // frame is done: mb_views_after_first_frame; what it says of itself said then too, not here, where each line said to
  // the console is waited for (4 ms each, measured where it is a file) while the first frame waits; the runtime looked
  // for then too: finding it takes a tenth of a second the first time, measured, which the first frame does not wait
  // for; none then, the view fails, as one that could not be made)
  bool later = !mb_app_first_frame_begun();
  if (!later && !mb_render_dcomp()) return 0;
  if (!later && !runtime_here()) return 0;
  View *v = new (std::nothrow) View;
  if (!v) return 0;
  v->vid = ++next_vid;
  v->kind = kind;
  v->wid = mb_app_wid();
  v->z = ++next_z;
  if (kind == 2) {
    std::wstring h = wstr(arg);
    v->html = utf8(h.c_str(), (int)h.size());
    v->html_len = (int)v->html.size();
    if (!later) vlog("view %d: open web page (%d bytes)", v->vid, v->html_len);
  } else if (kind == 5) {
    v->start = first;
    v->partition = partition;
    v->zones = zones;
    v->opts = bopts;
    v->user_muted = (bopts.muted != 0);
    v->preload = preload;
    // (a partition being deleted from the device: the run's InPrivate profile of it, never the folder being deleted)
    if (v->opts.persistent && kept_being_deleted(partition)) {
      v->opts.persistent = 0;
      vlog("view %d: browser kept for the run alone (its partition being deleted)", v->vid);
    }
    // (its profile and its partition's generation taken now: one dropped before its web view is made is not its)
    v->gen = browser_gen_of(partition);
    v->profile = browser_profile(v->gen);
    if (!later) vlog("view %d: open browser", v->vid);
  } else {
    v->start = site_start;
    v->opts.media_ask = site_media_ask;
    v->unbridged = !site_bridged;
    if (v->start.empty()) v->start = L"/";
    if (!later) vlog("view %d: open site at a path of %lu", v->vid, (unsigned long)v->start.size());
  }
  views[v->vid] = v;
  if (later) {
    v->make_after_frame = true;
    return v->vid;
  }
  // (its box and backing there at once: the hole the app paints for it shows the page's background colour from its
  // first frame, not the window's backdrop, while its web view is made and before its page draws)
  int vid = v->vid;
  if (!view_uses_default_env(v)) {
    ensure_web_visuals(v);
    make_web(v);
  } else {
    if (env_state >= 0) ensure_web_visuals(v);
    if (env_state == 2) make_web(v);
    else if (env_state == 0) make_env();
    else if (env_state < 0) fail(v, "no WebView2 environment", E_FAIL);
  }
  return vid;
}

extern "C" void mb_host_view_place(int32_t vid, double x, double y, double w, double h, double cx0, double cy0,
                                   double cx1, double cy1, double r0, double r1, double r2, double r3,
                                   int32_t shown) {
  View *v = find(vid);
  if (!v) return;
  bool s = shown != 0;
  if (v->placed && v->shown == s && v->wid == mb_app_wid() && v->x == x && v->y == y && v->w == w && v->h == h &&
      v->cx0 == cx0 && v->cy0 == cy0 && v->cx1 == cx1 && v->cy1 == cy1 && v->r[0] == r0 && v->r[1] == r1 &&
      v->r[2] == r2 && v->r[3] == r3)
    return;
  v->placed = true;
  v->shown = s;
  v->x = x; v->y = y; v->w = w; v->h = h;
  v->cx0 = cx0; v->cy0 = cy0; v->cx1 = cx1; v->cy1 = cy1;
  v->r[0] = r0; v->r[1] = r1; v->r[2] = r2; v->r[3] = r3;
  moved_here(v);
  apply_place(v);
}

extern "C" void mb_host_view_close(int32_t vid) {
  View *v = find(vid);
  if (!v) return;
  views.erase(vid);
  v->closed = true;
  while (!v->downloads.empty()) download_end(v, v->downloads.begin()->first, false, true);
  v->grab_gen++;
  for (auto &kv : v->reqs) {
    if (kv.second->deferral) kv.second->deferral->Complete();
    delete kv.second;
  }
  v->reqs.clear();
  if (v->kind == 1) win_player_close(v);
  clear_hover_view(v);
  if (v->web) {
    ComPtr<ICoreWebView2_8> w8;
    if (SUCCEEDED(v->web.As(&w8))) w8->put_IsMuted(TRUE);
    if (!v->suspended) eval_page_audio(v, L"close");
  }
  // (its downloads no longer watched: its web view's handler let go of before it is)
  if (v->dl_watched && v->web) {
    ComPtr<ICoreWebView2_4> w4;
    if (SUCCEEDED(v->web.As(&w4))) w4->remove_DownloadStarting(v->dl_tok);
    v->dl_watched = false;
  }
  if (v->dialog_watched && v->web) {
    v->web->remove_ScriptDialogOpening(v->dialog_tok);
    v->dialog_watched = false;
  }
  dismiss_dialogs(v, false);
  if (v->perm_watched && v->web) {
    v->web->remove_PermissionRequested(v->perm_tok);
    v->perm_watched = false;
  }
  unwatch_frames(v);
  if (v->fav_watched && v->web) {
    ComPtr<ICoreWebView2_15> w15;
    if (SUCCEEDED(v->web.As(&w15)) && w15) w15->remove_FaviconChanged(v->fav_tok);
    v->fav_watched = false;
  }
  v->pending_focus = false;
  if (v->src_watched && v->web) {
    v->web->remove_SourceChanged(v->src_tok);
    v->src_watched = false;
  }
  if (v->fs_watched && v->web) {
    v->web->remove_ContainsFullScreenElementChanged(v->fs_tok);
    v->fs_watched = false;
  }
  if (v->got_focus_watched && v->ctl) {
    v->ctl->remove_GotFocus(v->got_focus_tok);
    v->got_focus_watched = false;
  }
  if (v->lost_focus_watched && v->ctl) {
    v->ctl->remove_LostFocus(v->lost_focus_tok);
    v->lost_focus_watched = false;
  }
  if (v->audio_watched && v->web) {
    ComPtr<ICoreWebView2_8> w8_audio;
    if (SUCCEEDED(v->web.As(&w8_audio)) && w8_audio) w8_audio->remove_IsDocumentPlayingAudioChanged(v->audio_playing_tok);
    v->audio_watched = false;
  }
  v->audio_playing = false;
  if (v->web) v->muted = true;
  deny_pending_media(v, false);
  if (v->kind == 5 && v->opts.persistent && v->ctl) {
    std::string vhex = kept_hex(v->partition);
    if (!kept_deleting.count(vhex) && !kept_open_hex(vhex)) {
      win_cookie_begin_drain(vhex);
    }
  }
  if (v->ctl) v->ctl->Close();
  destroy_hidden_parent(v);
  // (a stream's layer taken off it first)
  if (v->kind == 4) mb_stream_attach(v->sid, NULL);
  release_view_visuals(v);
  mb_render_commit();
  if (captured == vid) {
    captured = 0;
    ReleaseCapture();
  }
  if (hovered == vid) hovered = 0;
  if (v->kind == 1 && v->buffering && v->buf_since) {
    ULONGLONG dt = GetTickCount64() - v->buf_since;
    vlog("view %d: closed while buffering for %llu ms (pos=%.0f ms, ahead=%.0f ms, given=%.0f/%.0f, drawn=%d)", vid,
         (unsigned long long)dt, v->pos, v->ahead, v->given, v->total, v->drawn);
  }
  vlog("view %d: closed", vid);
  // (the last browser of a partition kept on the device dropped while it was open: its store deleted, as its browser
  // process lets go of its folder)
  if (v->kind == 5 && v->opts.persistent && kept_deleting.count(kept_hex(v->partition)) && !kept_open(v->partition))
    kept_delete(v->partition);
  delete v;
}

static MbWinCookieStore win_cookie_store;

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
                                            const std::set<std::wstring> *skip_keys = NULL) {
  return win_cookie_store.commit_into(
      persistent, partition, is_new_ephemeral_profile,
      [cm](const MbWinCookie &c, std::string &cerr) { return apply_one_cookie_to_cm(cm, c, cerr); }, err_out,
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
    if (o == v || o->kind != 5 || o->closed || !o->web) continue;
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
  ICoreWebView2 *live_web = win_cookie_find_live_web(partition, eff_persistent, cur_gen);
  if (live_web) {
    // All views (and any hidden ephemeral anchor) of the same (partition, persistent, gen) share one
    // WebView2 profile/CookieManager. Retry unrelated uncommitted items first (so a broken queued key
    // cannot block a valid replacement of the same key), then apply every item in `parsed` fail-closed
    // without short-circuiting siblings, and record ONLY items that succeeded.
    ComPtr<ICoreWebView2_2> w2;
    ComPtr<ICoreWebView2CookieManager> cm;
    if (FAILED(live_web->QueryInterface(IID_PPV_ARGS(&w2))) || !w2 || FAILED(w2->get_CookieManager(&cm)) || !cm)
      return 0;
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

struct WinCookieObserved {
  std::string name_utf8, domain_utf8, path_utf8;
  std::wstring slot_key;
  std::wstring value;  // populated ONLY when value_keys != NULL for internal post-write readback
  bool secure = false;
  bool http_only = false;
  bool is_session = true;
  double expires = 0.0;
  int same_site = 2;  // 1: none, 2: lax, 3: strict
};

// Fail-closed enumeration of an ICoreWebView2CookieList:
// - When `value_keys == NULL` (browser_get_cookies & skip_existing pre-check):
//   enumerates ALL cookies, NEVER calls get_Value(), and fails closed if any metadata getter fails.
// - When `value_keys != NULL` (internal post-write readback verification):
//   reads (name, domain, path) for each entry to compute slot_key, and ONLY reads attributes +
//   get_Value() for keys in `*value_keys` (limiting secret read surface and preventing unrelated
//   cookies' getter failures from aborting this batch).
static bool win_cookie_read_list(ICoreWebView2CookieList *list, std::vector<WinCookieObserved> &out,
                                 const std::set<std::wstring> *value_keys, std::string &err_out,
                                 bool include_all_values = false) {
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
  out.reserve(value_keys ? value_keys->size() : (size_t)count);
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
    if (value_keys && !value_keys->count(slot_key)) {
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
    HRESULT h9 = (value_keys || include_all_values) ? ck->get_Value(&wv) : S_OK;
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
    if (value_keys || include_all_values) rec.value = wv ? std::wstring(wv) : std::wstring();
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
  return it != win_ephemeral_anchors.end() && it->second.gen == gen && it->second.web != NULL;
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
  int status = 0;  // 0: pending/written, 1: skipped, 2: failed
  std::string error;
};

struct WinCookieJob {
  int32_t req_id = 0;
  bool is_set = false;
  bool is_for_url = false;
  std::string url;
  std::string partition;
  std::string qkey;
  bool want_persistent = false;
  bool skip_existing = false;
  unsigned req_gen = 0;
  std::string hex;
  bool held_kept_op = false;
  bool handoff_retried = false;
  bool opened_new_ephemeral_profile = false;
  bool finished = false;
  HWND temp_hwnd = NULL;
  ComPtr<ICoreWebView2Controller> temp_ctrl;
  std::vector<WinCookieSetItem> items;

  bool is_dropped() const {
    return browser_gen_of(partition) != req_gen || (want_persistent && kept_being_deleted(partition));
  }

  void release_temp_ctrl() {
    if (temp_ctrl && held_kept_op && !kept_deleting.count(hex) && !kept_open_views_hex(hex)) {
      auto cit = kept_cookie_ops_active.find(hex);
      if (cit != kept_cookie_ops_active.end() && cit->second <= 1) {
        win_cookie_begin_drain(hex);
      }
    }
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
            win_cookie_finish_drain(hex);
            if (!kept_open_hex(hex)) kept_delete_hex(hex);
          }
        }
      }
    }
  }

  ~WinCookieJob() { release_temp_ctrl(); }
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

// Persistent-partition browser-process exit barrier: when the last WebView2 controller on a
// persistent ICoreWebView2Environment closes, Edge WebView2 tears down the browser process and
// flushes its SQLite cookie store asynchronously. Immediately calling
// CreateCoreWebView2ControllerWithOptions on that environment before BrowserProcessExited fires
// can open a transient empty cookie jar. Park subsequent 0-tab persistent cookie ops until
// BrowserProcessExited (or a live persistent tab opens, or a 5s fallback timer fires).
struct WinCookieDrain {
  ComPtr<ICoreWebView2Environment> env;
  EventRegistrationToken tok{};
  UINT_PTR timer_id = 0;
  ULONGLONG started_ms = 0;
  std::vector<std::string> waiter_qkeys;
};

static std::map<std::string, WinCookieDrain> &kept_cookie_draining =
    *new std::map<std::string, WinCookieDrain>();
static std::map<UINT_PTR, std::string> kept_cookie_drain_timers;

static void win_cookie_finish_drain_why(const std::string &hex, const char *why, int exit_kind) {
  auto it = kept_cookie_draining.find(hex);
  if (it == kept_cookie_draining.end()) return;
  WinCookieDrain st = std::move(it->second);
  kept_cookie_draining.erase(it);
  if (st.timer_id) {
    KillTimer(NULL, st.timer_id);
    kept_cookie_drain_timers.erase(st.timer_id);
  }
  if (st.started_ms) {
    ULONGLONG elapsed_ms = GetTickCount64() - st.started_ms;
    if (exit_kind != 0 || elapsed_ms >= 1000 || win_test_env_options != NULL) {
      vlog("views: cookie drain done (%s) in %llu ms (kind=%d waiters=%zu)", why ? why : "other",
           (unsigned long long)elapsed_ms, exit_kind, st.waiter_qkeys.size());
    }
  }
  ComPtr<ICoreWebView2Environment5> e5;
  if (st.env && SUCCEEDED(st.env.As(&e5)) && e5) {
    e5->remove_BrowserProcessExited(st.tok);
  }
  for (const auto &qk : st.waiter_qkeys) {
    win_cookie_schedule_pump(qk);
  }
}

static void win_cookie_finish_drain(const std::string &hex) {
  win_cookie_finish_drain_why(hex, "manual", -1);
}

static void win_cookie_finish_drain_partition(const std::string &partition) {
  if (!partition.empty()) win_cookie_finish_drain_why(kept_hex(partition), "live_view", -1);
}

static VOID CALLBACK win_cookie_drain_timer_proc(HWND, UINT, UINT_PTR id, DWORD) {
  auto it = kept_cookie_drain_timers.find(id);
  if (it == kept_cookie_drain_timers.end()) {
    KillTimer(NULL, id);
    return;
  }
  std::string hex = it->second;
  win_cookie_finish_drain_why(hex, "5s_timer", -1);
}

static void win_cookie_begin_drain(const std::string &hex) {
  if (hex.empty() || kept_deleting.count(hex) || kept_cookie_draining.count(hex)) return;
  ComPtr<ICoreWebView2Environment> kenv;
  for (auto &kv : kept_envs) {
    if (kept_hex(kv.first) == hex && kv.second.state == 2 && kv.second.env) {
      kenv = kv.second.env;
      break;
    }
  }
  if (!kenv) return;
  ComPtr<ICoreWebView2Environment5> e5;
  if (FAILED(kenv.As(&e5)) || !e5) return;
  WinCookieDrain &st = kept_cookie_draining[hex];
  st.env = kenv;
  st.started_ms = GetTickCount64();
  HRESULT hr = e5->add_BrowserProcessExited(
      Callback<ICoreWebView2BrowserProcessExitedEventHandler>(
          [hex](ICoreWebView2Environment *, ICoreWebView2BrowserProcessExitedEventArgs *args) -> HRESULT {
            int kind = -1;
            if (args) {
              COREWEBVIEW2_BROWSER_PROCESS_EXIT_KIND ek = COREWEBVIEW2_BROWSER_PROCESS_EXIT_KIND_NORMAL;
              if (SUCCEEDED(args->get_BrowserProcessExitKind(&ek))) kind = (int)ek;
            }
            win_cookie_finish_drain_why(hex, "BrowserProcessExited", kind);
            return S_OK;
          }).Get(),
      &st.tok);
  if (FAILED(hr)) {
    kept_cookie_draining.erase(hex);
    return;
  }
  auto it = kept_cookie_draining.find(hex);
  if (it == kept_cookie_draining.end()) return;
  UINT_PTR tid = SetTimer(NULL, 0, 5000, win_cookie_drain_timer_proc);
  if (!tid) {
    e5->remove_BrowserProcessExited(it->second.tok);
    kept_cookie_draining.erase(it);
    return;
  }
  it->second.timer_id = tid;
  kept_cookie_drain_timers[tid] = hex;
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
  bool closing_last = false;
  if (d->ctrl && d->held_kept_op && !kept_deleting.count(d->hex) && !kept_open_views_hex(d->hex)) {
    auto cit = kept_cookie_ops_active.find(d->hex);
    if (cit != kept_cookie_ops_active.end() && cit->second <= 1) {
      closing_last = true;
    }
  }
  if (closing_last) win_cookie_begin_drain(d->hex);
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
          win_cookie_finish_drain(d->hex);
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

static void win_cookie_finish_msg(const std::shared_ptr<WinCookieJob> &job, const std::string &msg,
                                  bool reuse_temp = false) {
  if (job->finished) return;
  job->finished = true;
  mb_post("system", msg.data(), msg.size(), NULL, 0);
  std::string next_q;
  std::shared_ptr<WinCookieJob> next_job;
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
        next_job = qit->second.front();
      }
    }
  }
  // When another queued op on the same persistent partition is immediately ready behind a healthy
  // headless persistent controller, transfer ownership of that controller directly to the next job
  // instead of closing the last controller and immediately respawning a new one (which races Edge
  // WebView2 browser-process shutdown and SQLite cookie store teardown/reload).
  if (reuse_temp && job->want_persistent && job->temp_ctrl && next_job && !next_job->temp_ctrl &&
      !next_job->is_dropped() && !kept_being_deleted(next_job->partition)) {
    next_job->temp_ctrl = std::move(job->temp_ctrl);
    next_job->temp_hwnd = job->temp_hwnd;
    job->temp_hwnd = NULL;
    next_job->hex = job->hex;
    next_job->held_kept_op = job->held_kept_op;
    job->held_kept_op = false;
    win_cookie_schedule_pump(next_q);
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
  return job.is_for_url ? win_cookie_build_for_url_empty(job.req_id) : win_cookie_build_get_empty(job.req_id);
}

static void win_cookie_finish_err(const std::shared_ptr<WinCookieJob> &job, const std::string &err) {
  std::string msg = job->is_set       ? win_cookie_build_set_json(*job, false, err)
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

static void win_cookie_apply_batch_on_cm(const std::shared_ptr<WinCookieJob> &job, ComPtr<ICoreWebView2CookieManager> cm,
                                         const std::set<std::wstring> *existing) {
  if (job->is_dropped()) {
    win_cookie_finish_err(job, "partition dropped");
    return;
  }
  int written = 0;
  std::map<std::wstring, size_t> last_written_pos;
  std::set<std::wstring> target_keys;
  for (size_t i = 0; i < job->items.size(); i++) {
    auto &it = job->items[i];
    if (it.status != 0) continue;
    if (existing && existing->count(it.slot_key)) {
      it.status = 1;
      continue;
    }
    std::string err;
    if (apply_one_cookie_to_cm(cm.Get(), it.cookie, err)) {
      it.status = 0;
      written++;
      last_written_pos[it.slot_key] = i;
      target_keys.insert(it.slot_key);
    } else {
      it.status = 2;
      it.error = err;
    }
  }
  if (written == 0) {
    win_cookie_finish_msg(job, win_cookie_build_set_json(*job, true, ""), true);
    return;
  }
  // Sequenced post-write GetCookies readback: reads ONLY this batch's target keys (never calling
  // get_Value() on unrelated cookies) and verifies each key's final written state (matching Apple &
  // Linux where same-batch duplicate keys apply in order and last write wins).
  HRESULT hr = cm->GetCookies(
      L"", Callback<ICoreWebView2GetCookiesCompletedHandler>(
               [job, cm, last_written_pos = std::move(last_written_pos),
                target_keys = std::move(target_keys)](HRESULT r, ICoreWebView2CookieList *list) -> HRESULT {
                 if (job->is_dropped()) {
                   win_cookie_finish_err(job, "partition dropped");
                   return S_OK;
                 }
                 std::vector<WinCookieObserved> recs;
                 std::string rerr;
                 if (FAILED(r) || !win_cookie_read_list(list, recs, &target_keys, rerr)) {
                   win_cookie_finish_err(job, rerr.empty() ? "cookie readback GetCookies failed" : rerr);
                   return S_OK;
                 }
                 std::map<std::wstring, MbWinCookieReadback> obs;
                 for (const auto &rec : recs) {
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
                 win_cookie_finish_msg(job, win_cookie_build_set_json(*job, true, ""), true);
                 return S_OK;
               }).Get());
  if (FAILED(hr)) {
    win_cookie_finish_err(job, "cookie readback GetCookies failed");
  }
}

static void win_cookie_run_on_cm(const std::shared_ptr<WinCookieJob> &job, ComPtr<ICoreWebView2CookieManager> cm) {
  if (job->is_dropped()) {
    win_cookie_finish_err(job, "partition dropped");
    return;
  }
  // Commit uncommitted legacy sync cookies (and restore reopen seed when this op just opened a
  // fresh empty InPrivate profile) via the single shared commit_into() helper; fail closed on error.
  std::string ferr;
  if (!win_cookie_commit_pending_to_cm(job->want_persistent, job->partition, job->opened_new_ephemeral_profile,
                                       cm.Get(), ferr)) {
    win_cookie_finish_err(job, ferr);
    return;
  }

  if (!job->is_set && job->is_for_url) {
    std::wstring uri = uri_wide(job->url);
    HRESULT hr = cm->GetCookies(
        uri.c_str(), Callback<ICoreWebView2GetCookiesCompletedHandler>(
                         [job, cm](HRESULT r, ICoreWebView2CookieList *list) -> HRESULT {
                           if (job->is_dropped()) {
                             win_cookie_finish_err(job, "partition dropped");
                             return S_OK;
                           }
                           std::vector<WinCookieObserved> recs;
                           std::string rerr;
                           if (FAILED(r) || !win_cookie_read_list(list, recs, NULL, rerr, true)) {
                             win_cookie_finish_err(job, rerr.empty() ? "GetCookies failed" : rerr);
                             return S_OK;
                           }
                           std::string o = "{\"browser_cookies_for_url\":{\"id\":" + std::to_string(job->req_id) +
                                           ",\"ok\":true,\"error\":\"\",\"cookies\":[";
                           for (size_t i = 0; i < recs.size(); i++) {
                             if (i > 0) o.push_back(',');
                             const auto &rec = recs[i];
                             std::string val_utf8 = utf8(rec.value.c_str(), (int)rec.value.size());
                             win_cookie_append_value_json(o, rec.name_utf8, val_utf8, rec.domain_utf8, rec.path_utf8,
                                                          rec.secure, rec.http_only, rec.expires,
                                                          win_cookie_same_site_name(rec.same_site));
                           }
                           o += "]}}";
                           win_cookie_finish_msg(job, o, true);
                           return S_OK;
                         }).Get());
    if (FAILED(hr)) win_cookie_finish_err(job, "GetCookies failed");
    return;
  }

  if (!job->is_set) {
    HRESULT hr = cm->GetCookies(
        L"", Callback<ICoreWebView2GetCookiesCompletedHandler>(
                 [job, cm](HRESULT r, ICoreWebView2CookieList *list) -> HRESULT {
                   if (job->is_dropped()) {
                     win_cookie_finish_err(job, "partition dropped");
                     return S_OK;
                   }
                   std::vector<WinCookieObserved> recs;
                   std::string rerr;
                   if (FAILED(r) || !win_cookie_read_list(list, recs, NULL, rerr)) {
                     win_cookie_finish_err(job, rerr.empty() ? "GetCookies failed" : rerr);
                     return S_OK;
                   }
                   std::string o = "{\"browser_cookies_get\":{\"id\":" + std::to_string(job->req_id) +
                                   ",\"ok\":true,\"error\":\"\",\"cookies\":[";
                   for (size_t i = 0; i < recs.size(); i++) {
                     if (i > 0) o.push_back(',');
                     const auto &rec = recs[i];
                     win_cookie_append_meta_json(o, rec.name_utf8, rec.domain_utf8, rec.path_utf8, rec.secure,
                                                 rec.http_only, rec.expires, win_cookie_same_site_name(rec.same_site));
                   }
                   o += "]}}";
                   win_cookie_finish_msg(job, o, true);
                   return S_OK;
                 }).Get());
    if (FAILED(hr)) win_cookie_finish_err(job, "GetCookies failed");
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
    HRESULT hr = cm->GetCookies(
        L"", Callback<ICoreWebView2GetCookiesCompletedHandler>(
                 [job, cm](HRESULT r, ICoreWebView2CookieList *list) -> HRESULT {
                   if (job->is_dropped()) {
                     win_cookie_finish_err(job, "partition dropped");
                     return S_OK;
                   }
                   std::vector<WinCookieObserved> recs;
                   std::string rerr;
                   if (FAILED(r) || !win_cookie_read_list(list, recs, NULL, rerr)) {
                     win_cookie_finish_err(job, rerr.empty() ? "GetCookies failed before skip_existing write" : rerr);
                     return S_OK;
                   }
                   std::set<std::wstring> existing;
                   for (const auto &rec : recs) existing.insert(rec.slot_key);
                   win_cookie_apply_batch_on_cm(job, cm, &existing);
                   return S_OK;
                 }).Get());
    if (FAILED(hr)) win_cookie_finish_err(job, "GetCookies failed before skip_existing write");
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
  job->hex = kept_hex(job->partition);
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
            ComPtr<ICoreWebView2_2> w2;
            ComPtr<ICoreWebView2CookieManager> cm;
            if (FAILED(ctrl->get_CoreWebView2(&web)) || !web || FAILED(web.As(&w2)) || !w2 ||
                FAILED(w2->get_CookieManager(&cm)) || !cm) {
              win_cookie_finish_err(job, "WebView2 CookieManager unavailable");
              return S_OK;
            }
            if (open_ms >= 1000) {
              vlog("views: cookie open req=%d (%s) slow open_ms=%llu", job->req_id, job->is_set ? "set" : "get",
                   (unsigned long long)open_ms);
            }
            win_cookie_run_on_cm(job, cm);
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
            ComPtr<ICoreWebView2_2> w2;
            ComPtr<ICoreWebView2CookieManager> cm;
            if (FAILED(ctrl->get_CoreWebView2(&web)) || !web || FAILED(web.As(&w2)) || !w2 ||
                FAILED(w2->get_CookieManager(&cm)) || !cm) {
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
            win_cookie_run_on_cm(job, cm);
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
    if (v->kind == 5 && !v->closed && v->web && v->partition == partition &&
        (v->opts.persistent != 0) == persistent && (persistent || v->gen == cur_gen)) {
      return v;
    }
  }
  return NULL;
}

static ICoreWebView2 *win_cookie_find_live_web(const std::string &partition, bool persistent, unsigned cur_gen) {
  View *v = win_cookie_find_live_view(partition, persistent, cur_gen);
  if (v && v->web) return v->web.Get();
  if (!persistent) {
    auto ait = win_ephemeral_anchors.find(partition);
    if (ait != win_ephemeral_anchors.end() && ait->second.gen == cur_gen && ait->second.web) {
      return ait->second.web.Get();
    }
  }
  return NULL;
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
    if (job->temp_ctrl) {
      ComPtr<ICoreWebView2> web;
      ComPtr<ICoreWebView2_2> w2;
      ComPtr<ICoreWebView2CookieManager> cm;
      if (FAILED(job->temp_ctrl->get_CoreWebView2(&web)) || !web || FAILED(web.As(&w2)) || !w2 ||
          FAILED(w2->get_CookieManager(&cm)) || !cm) {
        if (!job->handoff_retried) {
          job->handoff_retried = true;
          WinCookieDeferredClose *d = new WinCookieDeferredClose();
          d->ctrl = std::move(job->temp_ctrl);
          d->hwnd = job->temp_hwnd;
          job->temp_hwnd = NULL;
          d->hex = job->hex;
          d->held_kept_op = job->held_kept_op;
          job->held_kept_op = false;
          d->next_qkey = job->qkey;
          win_cookie_post_deferred_close(d);
          return;
        }
        win_cookie_finish_err(job, "WebView2 CookieManager unavailable");
        return;
      }
      win_cookie_run_on_cm(job, cm);
      return;
    }
    std::string phex = kept_hex(job->partition);
    View *live = win_cookie_find_live_view(job->partition, true, job->req_gen);
    if (live) {
      win_cookie_finish_drain(phex);
      ComPtr<ICoreWebView2_2> w2;
      ComPtr<ICoreWebView2CookieManager> cm;
      if (FAILED(live->web.As(&w2)) || !w2 || FAILED(w2->get_CookieManager(&cm)) || !cm) {
        win_cookie_finish_err(job, "WebView2 CookieManager unavailable");
        return;
      }
      win_cookie_run_on_cm(job, cm);
      return;
    }
    auto dit = kept_cookie_draining.find(phex);
    if (dit != kept_cookie_draining.end()) {
      auto &qks = dit->second.waiter_qkeys;
      if (std::find(qks.begin(), qks.end(), job->qkey) == qks.end()) {
        qks.push_back(job->qkey);
      }
      return;
    }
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
      ComPtr<ICoreWebView2_2> w2;
      ComPtr<ICoreWebView2CookieManager> cm;
      if (SUCCEEDED(ait->second.web.As(&w2)) && w2 && SUCCEEDED(w2->get_CookieManager(&cm)) && cm) {
        win_cookie_run_on_cm(job, cm);
        return;
      }
    }
    ait->second.close();
    win_ephemeral_anchors.erase(ait);
  }

  if (!job->is_set) {
    View *live = win_cookie_find_live_view(job->partition, false, job->req_gen);
    if (live) {
      ComPtr<ICoreWebView2_2> w2;
      ComPtr<ICoreWebView2CookieManager> cm;
      if (FAILED(live->web.As(&w2)) || !w2 || FAILED(w2->get_CookieManager(&cm)) || !cm) {
        win_cookie_finish_err(job, "WebView2 CookieManager unavailable");
        return;
      }
      win_cookie_run_on_cm(job, cm);
      return;
    }
    if (!win_cookie_store.has_uncommitted(false, job->partition) &&
        !win_cookie_store.has_pending(false, job->partition)) {
      win_cookie_finish_msg(job, win_cookie_build_empty_msg(*job));
      return;
    }
  }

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
    it.slot_key = mb_win_cookie_slot_key(it.cookie.domain, it.cookie.path, it.cookie.name);
    it.status = 0;
    job->items.push_back(std::move(it));
  }
  jv_free(&root);

  win_cookie_enqueue(job);
  return job->req_id;
}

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

extern "C" int32_t mb_host_browser_caps(void) {
  return 31;  // bits: 1 focus, 2 fullscreen, 4 background_playback, 8 mute, 16 audio_playing
}

extern "C" void mb_host_view_control(int32_t vid, int32_t op, double value) {
  View *v = find(vid);
  if (v && v->kind == 1) {
    win_player_control(v, op, value);
    return;
  }
  if (is_web(v) && op == 21) {
    grab_page(v);
    return;
  }
  if (is_web(v) && op == 23) {
    if (v->still_state == 1) {
      v->grab_gen++;
      v->still_state = 0;
      apply_visibility(v);
    }
    return;
  }
  if (!is_web(v)) return;
  if (op == 8) {
    // laid out at its rect over the scale, drawn at the scale
    if (value > 0) {
      v->zoom = value;
      if (v->ctl) v->ctl->put_ZoomFactor(value);
    }
    return;
  }
  if (op == 41) {
    if (v->closed) return;
    v->user_muted = (value != 0.0);
    apply_visibility(v);
    return;
  }
  if (v->kind == 5 && op == 40) {
    if (v->closed) return;
    // (the app's own focus moved to something it draws: a request still queued is let go of)
    if (value != 0.0) {
      v->pending_focus = false;
      return;
    }
    browser_focus_elsewhere(v);
    if (v->placed && !browser_is_visible_now(v)) {
      v->pending_focus = false;
      return;
    }
    if (!v->ctl || !v->placed || v->hidden_parent_hwnd) {
      v->pending_focus = true;  // (done as it is made, first placed, or moved into its window)
    } else if (browser_is_visible_now(v)) {
      v->pending_focus = false;
      if (mb_app_may_focus()) v->ctl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    }
    return;
  }
  if ((v->kind != 3 && v->kind != 5) || !v->web) return;
  BOOL can = FALSE;
  switch (op) {
    case 5: resume_view(v); if (SUCCEEDED(v->web->get_CanGoBack(&can)) && can) v->web->GoBack(); break;
    case 6: resume_view(v); if (SUCCEEDED(v->web->get_CanGoForward(&can)) && can) v->web->GoForward(); break;
    case 7: resume_view(v); v->web->Reload(); break;
    case 12: v->web->Stop(); break;  // (its load stopped: what came of it stays)
  }
}

extern "C" int32_t mb_host_view_info(int32_t vid, double *out) {
  for (int i = 0; i < 10; i++) out[i] = 0;
  out[0] = -1;
  View *v = find(vid);
  if (!v) return -1;
  if (v->kind == 1) {
    // Playback state maintained by win_player.h (IMFMediaEngine events + playback timer).
    out[0] = v->dur;
    out[1] = v->pos;
    out[2] = v->playing;
    out[3] = v->vw;
    out[4] = v->vh;
    out[5] = v->given;
    out[6] = v->drawn;
    out[7] = v->buffering;
    out[8] = v->ahead;
    out[9] = v->ended;
    return win_player_state(v);
  }
  if (v->kind == 2) out[5] = v->html_len;
  out[6] = v->loaded ? 1 : 0;
  // (a browser's page that failed is said by its state's error, the view still there for the next)
  if (v->kind == 5 && !v->failed) return v->loaded || !v->error.empty() ? 1 : 0;
  return v->failed ? -1 : v->loaded ? 1 : 0;
}

// A player's next range to be read of its file, handed to the app once (its id, its offset and how many bytes).
extern "C" int32_t mb_host_view_read_next(int32_t vid, double *out) {
  View *v = find(vid);
  return (v && v->kind == 1) ? win_player_read_next(v, out) : 0;
}

// The app's bytes for a range, as they come; stored in the native player's shared cache.
extern "C" void mb_host_view_read_answer(int32_t vid, int32_t req, moonbit_bytes_t data, double total, int32_t more) {
  View *v = find(vid);
  if (!v || v->kind != 1) return;
  win_player_read_answer(v, req, (const uint8_t *)data, Moonbit_array_length(data), total, more);
}
// a player's frames' times (what 1), a page's grab: how it stands (what 2), the PNG
extern "C" moonbit_string_t mb_host_view_text(int32_t vid, int32_t what) {
  View *v = find(vid);
  if (v && what == 1 && v->kind == 1) return mstr(v->frames);
  if (!v || what != 2) return moonbit_make_string_raw(0);
  return mstr(std::to_wstring(v->still_state));
}
extern "C" int32_t mb_host_view_text_known(int32_t vid, int32_t what) {
  View *v = find(vid);
  if (!v) return 0;
  return what == 2 || (what == 1 && v->kind == 1 && v->frames_said) ? 1 : 0;
}
extern "C" moonbit_bytes_t mb_host_view_still(int32_t vid) {
  View *v = find(vid);
  size_t n = v ? v->still.size() : 0;
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)n, 0);
  if (n) memcpy(out, v->still.data(), n);
  if (v) {
    v->still.clear();
    if (v->still_state == 2) v->still_state = 0;
  }
  return out;
}

// A camera's frame of brightness (@hostapi.view_luma): this host opens no camera view, so there is never one.
extern "C" moonbit_bytes_t mb_host_view_luma(int32_t vid, int32_t *out_dims) {
  (void)vid;
  if (out_dims) out_dims[0] = out_dims[1] = 0;
  return moonbit_make_bytes(0, 0);
}

// What the app tells a view beyond its controls (host_native.pion view_tell): a script for its page, who takes the
// mouse on it ("through": the canvas, "vertical": the canvas its wheel's upright scroll), a site's settings (WebView2
// waits on a request's deferral as long as the app takes: no head wait here).
extern "C" void mb_host_view_tell(int32_t vid, int32_t what, moonbit_string_t text) {
  View *v = find(vid);
  if (v && what == 5) {
    // raised over all the others (the app paints it after them)
    v->z = ++next_z;
    stack(v);
    if (v->player) win_player_layer_ok(v);
    sync_hover_for_window(v->wid);
    mb_render_commit();
    say_stack();
    return;
  }
  if (!v || v->kind < 2) return;
  // (a browser's page runs nothing of the app's unless it asked for a bridge)
  if (what == 1 && ((v->kind == 5 && !v->opts.bridge && !v->opts.preload) || v->unbridged)) {
    vlog("view %d: browser refused a script", vid);
    return;
  }
  std::wstring t = wstr(text);
  // a browser's background (0xRRGGBBAA in digits)
  if (what == 8) {
    // (digits alone, at most ten, within 0xFFFFFFFF: no sign, space, point or exponent, as every host reads it)
    bool digits = !t.empty() && t.size() <= 10 && t.find_first_not_of(L"0123456789") == std::wstring::npos;
    unsigned long long c = digits ? wcstoull(t.c_str(), NULL, 10) : 0;
    if (v->kind == 5 && digits && c <= 0xFFFFFFFFull) {
      v->opts.has_bg = 1, v->opts.bg = (unsigned long)c;
      set_web_background(v, (unsigned long)c);
      // (its backing too, its web view made or not)
      if (sync_view_bg_visual(v)) mb_render_commit();
    }
    return;
  }
  if (what == 12) {
    int ask, accept;
    char *value;
    if (v->kind == 5 && !v->closed && mb_browser_dialog_answer_parse(utf8(t.c_str()).c_str(), &ask, &accept, &value)) {
      auto it = v->dialogs.find(ask);
      if (it != v->dialogs.end()) {
        View::Dialog dialog = it->second;
        v->dialogs.erase(it);
        if (accept && (!dialog.prompt || SUCCEEDED(dialog.args->put_ResultText(uri_wide(value).c_str()))))
          dialog.args->Accept();
        dialog.deferral->Complete();
      }
      free(value);
    }
    return;
  }
  if (what == 11) {
    download_answer(v, utf8(t.c_str()));
    return;
  }
  // a browser's or a site's media capture permission answer ("<ask>:1" grant, "<ask>:0" deny)
  if (what == 10) {
    std::string s = utf8(t.c_str());
    int ask = 0, grant = 0;
    if ((v->kind == 5 || v->kind == 3) && !v->closed && mb_browser_media_answer_parse(s.c_str(), &ask, &grant)) {
      auto it = v->media_asks.find(ask);
      if (it != v->media_asks.end()) {
        View::MediaAsk ma = it->second;
        v->media_asks.erase(it);
        if (ma.args) ma.args->put_State(grant ? COREWEBVIEW2_PERMISSION_STATE_ALLOW : COREWEBVIEW2_PERMISSION_STATE_DENY);
        if (ma.deferral) ma.deferral->Complete();
      }
    }
    return;
  }
  // a browser's find in its page ("f" or "b" then what to find; "" its end): WebView2's own find (ICoreWebView2Find,
  // its dialog kept away, all matches shown), nothing run in the page; the same words again its next (or the one
  // before); none where this runtime has no find
  if (what == 9) {
    if (v->kind != 5 || !v->web) return;
    ComPtr<ICoreWebView2_28> w28;
    ComPtr<ICoreWebView2Find> f;
    if (FAILED(v->web.As(&w28)) || FAILED(w28->get_Find(&f)) || !f) {
      vlog("view %d: no find in this WebView2 runtime", vid);
      return;
    }
    if (t.size() < 2) {
      f->Stop();
      v->find_term.clear();
      return;
    }
    std::wstring term = t.substr(1);
    if (term == v->find_term) {
      if (t[0] == L'b') f->FindPrevious();
      else f->FindNext();
      return;
    }
    ComPtr<ICoreWebView2_2> w2;
    ComPtr<ICoreWebView2Environment> we;
    ComPtr<ICoreWebView2Environment15> e15;
    ComPtr<ICoreWebView2FindOptions> o;
    if (FAILED(v->web.As(&w2)) || FAILED(w2->get_Environment(&we)) || FAILED(we.As(&e15)) ||
        FAILED(e15->CreateFindOptions(&o)) || !o) {
      vlog("view %d: no find in this WebView2 runtime", vid);
      return;
    }
    o->put_FindTerm(term.c_str());
    o->put_IsCaseSensitive(FALSE);
    o->put_SuppressDefaultFindDialog(TRUE);
    o->put_ShouldHighlightAllMatches(TRUE);
    v->find_term = term;
    // (a find begun backwards: its match the one before where Start put it, as Apple's and Linux's begin)
    bool back = t[0] == L'b';
    f->Start(o.Get(), Callback<ICoreWebView2FindStartCompletedHandler>([vid, term, back](HRESULT r) -> HRESULT {
                       View *bv = find(vid);
                       ComPtr<ICoreWebView2_28> b28;
                       ComPtr<ICoreWebView2Find> bf;
                       if (back && SUCCEEDED(r) && bv && !bv->closed && bv->web && bv->find_term == term &&
                           SUCCEEDED(bv->web.As(&b28)) && SUCCEEDED(b28->get_Find(&bf)) && bf)
                         bf->FindPrevious();
                       return S_OK;
                     }).Get());
    return;
  }
  if (what == 1) {
    v->scripts.push_back(t);
    run_scripts(v);
  } else if (what == 2) {
    std::string m = utf8(t.c_str());
    v->touch = m.substr(0, m.find(' '));
    sync_hover_for_window(v->wid);
  } else if (what == 4) {
    v->covers.clear();
    std::string m = utf8(t.c_str());
    const char *s = m.c_str();
    char *end = NULL;
    for (double d = strtod(s, &end); end != s; d = strtod(s, &end)) {
      v->covers.push_back(d);
      s = end;
    }
    sync_hover_for_window(v->wid);
  }
}

// ---- a site's API ----

extern "C" moonbit_string_t mb_host_view_site_next(int32_t vid) {
  View *v = find(vid);
  if (!v || v->kind < 2 || v->said.empty()) return moonbit_make_string_raw(0);
  std::wstring e = v->said.front();
  v->said.pop_front();
  return mstr(e);
}

extern "C" moonbit_bytes_t mb_host_view_site_body(int32_t vid, int32_t req) {
  View *v = find(vid);
  Req *q = NULL;
  if (v) {
    auto it = v->reqs.find(req);
    if (it != v->reqs.end()) q = it->second;
  }
  size_t n = q ? q->body.size() : 0;
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)n, 0);
  if (n) memcpy(out, q->body.data(), n);
  return out;
}

static Req *req_of(int32_t vid, int32_t req) {
  View *v = find(vid);
  if (!v) return NULL;
  auto it = v->reqs.find(req);
  return it == v->reqs.end() ? NULL : it->second;
}

extern "C" void mb_host_view_site_head(int32_t vid, int32_t req, int32_t status, moonbit_string_t headers) {
  Req *q = req_of(vid, req);
  if (!q || q->headed) return;
  q->headed = true;
  // a redirect or a status WebView2 does not take: as Android's, 200
  q->status = status >= 200 && status <= 599 && (status < 300 || status > 399) ? status : 200;
  q->headers.clear();
  for (auto &h : jpairs(wstr(headers))) {
    if (!q->headers.empty()) q->headers += L"\r\n";
    q->headers += h.first + L": " + h.second;
  }
}

extern "C" void mb_host_view_site_chunk(int32_t vid, int32_t req, moonbit_bytes_t data) {
  Req *q = req_of(vid, req);
  if (!q || !q->headed) return;
  int32_t n = Moonbit_array_length(data);
  q->data.insert(q->data.end(), data, data + n);
}

extern "C" void mb_host_view_site_end(int32_t vid, int32_t req, moonbit_string_t error) {
  View *v = find(vid);
  Req *q = req_of(vid, req);
  if (!v || !q) return;
  v->reqs.erase(req);
  finish(v, q, wstr(error));
  if (v->reqs.empty()) maybe_suspend(v);
}

extern "C" moonbit_string_t mb_host_view_site_state(int32_t vid) {
  View *v = find(vid);
  if (!v || (v->kind != 3 && v->kind != 5)) return moonbit_make_string_raw(0);
  std::wstring path = v->kind == 5 ? v->committed_url : v->start, title;
  BOOL back = FALSE, fwd = FALSE;
  if (v->web) {
    LPWSTR uri = NULL, t = NULL;
    if (v->kind == 3 && SUCCEEDED(v->web->get_Source(&uri)) && uri && *uri) {
      std::wstring p = path_of(uri, kSite);
      path = p.empty() ? std::wstring(uri) : p;
    }
    if (SUCCEEDED(v->web->get_DocumentTitle(&t)) && t) title = t;
    CoTaskMemFree(uri);
    CoTaskMemFree(t);
    v->web->get_CanGoBack(&back);
    v->web->get_CanGoForward(&fwd);
  }
  std::wstring e = L"{\"path\":";
  jstr(e, path.c_str());
  e += L",\"back\":";
  e += back ? L"true" : L"false";
  e += L",\"forward\":";
  e += fwd ? L"true" : L"false";
  e += L",\"loading\":";
  e += v->loading ? L"true" : L"false";
  e += L",\"title\":";
  jstr(e, title.c_str());
  if (v->kind == 5) {
    e += L",\"icon\":";
    jstr(e, v->icon.c_str());
    e += L",\"error\":";
    jstr(e, v->error.c_str());
    e += L",\"error_kind\":";
    jstr(e, browser_error_kind_name(v->error_kind));
    // (in 0..1, none that is no number, in ten-thousandths: written as JSON has it whatever the locale's decimal
    // point)
    double pr = v->loading ? v->progress : 1.0;
    pr = !(pr >= 0.0) ? 0.0 : pr > 1.0 ? 1.0 : pr;
    int q = (int)(pr * 10000 + 0.5);
    wchar_t p[40];
    swprintf(p, 40, L",\"progress\":%d.%04d", q / 10000, q % 10000);
    e += p;
  }
  e += L'}';
  return mstr(e);
}

extern "C" void mb_host_view_site_load(int32_t vid, moonbit_string_t path) {
  View *v = find(vid);
  if (v && v->kind == 5) {
    // (a browser that failed (no web view made, its browser's process gone) stays so, its error kept, till it is
    // closed: nothing would load in it)
    if (v->failed) return;
    // (an http(s) address only, as the app checked: refused here too)
    std::wstring u = wstr(path);
    if (!browser_addr_ok(u)) {
      vlog("view %d: browser refused a load", vid);
      return;
    }
    set_browser_error(v, L"", 0);
    // (none made yet, or its first page held for its document-start scripts: asked for as its first)
    if (!v->web || !v->gate.fired) {
      v->start = u;
      return;
    }
    resume_view(v);
    v->web->Navigate(u.c_str());
    return;
  }
  // (a site that failed (its web view let go of, or none made) loads nothing)
  if (!v || v->kind != 3 || v->failed) return;
  std::wstring p = wstr(path);
  if (p.empty()) p = L"/";
  if (!v->web) {
    v->start = p;
    return;
  }
  resume_view(v);
  std::wstring url = std::wstring(kSite) + p;
  v->web->Navigate(url.c_str());
}

// ---------------------------------------------------------------------------
// For the window (win_app.c) and the renderer (win_render.cpp)

extern "C" int mb_views_count(void) { return (int)views.size(); }

// The run's first frame done (win_app.c draw_frame): the views its first tree opened made now, as any opened since is
// at once (their box and backing, then their web view, its environment first where none is yet).
extern "C" void mb_views_after_first_frame(void) {
  std::vector<int> due;
  for (auto &kv : views)
    if (kv.second && kv.second->make_after_frame && !kv.second->closed) due.push_back(kv.first);
  for (int vid : due) {
    View *v = find(vid);
    if (!v || !v->make_after_frame || v->closed) continue;
    v->make_after_frame = false;
    vlog("view %d: opened in the first tree (kind %d), made after its first frame", vid, v->kind);
    if (!mb_render_dcomp()) {
      fail(v, "no composition to show it in", E_FAIL);
      continue;
    }
    if (!runtime_here()) {
      fail(v, "no WebView2 runtime", E_FAIL);
      continue;
    }
    if (!view_uses_default_env(v)) {
      ensure_web_visuals(v);
      make_web(v);
    } else {
      if (env_state >= 0) ensure_web_visuals(v);
      if (env_state == 2) make_web(v);
      else if (env_state == 0) make_env();
      else if (env_state < 0) fail(v, "no WebView2 environment", E_FAIL);
    }
    // (its place as last told: placed before it had a box)
    v = find(vid);
    if (v && !v->closed && v->placed) apply_place(v);
  }
  if (!due.empty()) mb_render_commit();
}

// whether the app draws something that takes a press over `v` at (x, y) (view_tell 4)
static bool covered_at(View *v, double x, double y) {
  const std::vector<double> &r = v->covers;
  for (size_t j = 0; j + 3 < r.size(); j += 4)
    if (x >= r[j] && x < r[j + 2] && y >= r[j + 1] && y < r[j + 3]) return true;
  return false;
}

// the view shown at (x, y), points from the client area's top left, the last stacked first (not where the app draws
// what takes a press over it; never a player's: a video takes no input, the app's clicks, wheel and keys over it, as
// the Mac's MBPlayerView. Its page took the mouse and with it the keys: Esc, Space, the wheel's zoom went to it)
static View *view_at_in(int wid, double x, double y) {
  View *top = NULL;
  for (auto &kv : views) {
    View *v = kv.second;
    if (top && top->z > v->z) continue;
    if (v->wid != wid || !v->shown || !v->placed || !v->comp || v->kind == 1 || v->touch == "through" ||
        covered_at(v, x, y))
      continue;
    double x0 = fmax(v->cx0, v->x), y0 = fmax(v->cy0, v->y);
    double x1 = fmin(v->cx1, v->x + v->w), y1 = fmin(v->cy1, v->y + v->h);
    if (x >= x0 && x < x1 && y >= y0 && y < y1) top = v;
  }
  return top;
}

static View *view_at(double x, double y) { return view_at_in(mb_app_wid(), x, y); }

// The button (embed_flags.h MB_EMBED_BTN_*) a mouse message's press or release is of, 0 none.
extern "C" int mb_views_button_of(unsigned msg, uintptr_t wp) {
  switch (msg) {
    case WM_LBUTTONDOWN: case WM_LBUTTONUP: case WM_LBUTTONDBLCLK: return MB_EMBED_BTN_L;
    case WM_RBUTTONDOWN: case WM_RBUTTONUP: case WM_RBUTTONDBLCLK: return MB_EMBED_BTN_R;
    case WM_MBUTTONDOWN: case WM_MBUTTONUP: case WM_MBUTTONDBLCLK: return MB_EMBED_BTN_M;
    case WM_XBUTTONDOWN: case WM_XBUTTONUP: case WM_XBUTTONDBLCLK:
      return GET_XBUTTON_WPARAM(wp) == XBUTTON2 ? MB_EMBED_BTN_X2 : MB_EMBED_BTN_X1;
    default: return 0;
  }
}

extern "C" int mb_views_pass_through(double x, double y) { return view_at(x, y) != NULL; }

// A mouse message of the window's, handed to the web view under it (or the one its button went down on): 1 when it
// took it (the app does not see it).
extern "C" int mb_views_input(unsigned msg, uintptr_t wp, intptr_t lp) {
  if (views.empty()) return 0;
  COREWEBVIEW2_MOUSE_EVENT_KIND kind;
  switch (msg) {
    case WM_MOUSEMOVE: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MOVE; break;
    case WM_LBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOWN; break;
    case WM_LBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_UP; break;
    case WM_LBUTTONDBLCLK: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_LEFT_BUTTON_DOUBLE_CLICK; break;
    case WM_RBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_DOWN; break;
    case WM_RBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_RIGHT_BUTTON_UP; break;
    case WM_MBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_DOWN; break;
    case WM_MBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_MIDDLE_BUTTON_UP; break;
    case WM_XBUTTONDOWN: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_DOWN; break;
    case WM_XBUTTONUP: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_X_BUTTON_UP; break;
    case WM_MOUSEWHEEL: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_WHEEL; break;
    case WM_MOUSEHWHEEL: kind = COREWEBVIEW2_MOUSE_EVENT_KIND_HORIZONTAL_WHEEL; break;
    case WM_MOUSELEAVE: {
      View *h = find(hovered);
      hovered = 0;
      if (h && h->comp) h->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{0, 0});
      return 0;
    }
    default: return 0;
  }
  POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
  if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) ScreenToClient((HWND)mb_app_hwnd_now(), &p);
  double s = scale_now();
  p.y -= mb_app_top_inset_px(mb_app_wid());
  View *v = captured ? find(captured) : view_at(p.x / s, p.y / s);
  if (v && v->wid != mb_app_wid()) v = NULL;
  if (hovered && (!v || v->vid != hovered)) {
    View *h = find(hovered);
    if (h && h->comp) h->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{0, 0});
    hovered = 0;
  }
  if (!v || !v->comp) return 0;
  // (a person's own press on its page: the system's mouse, none a script makes)
  if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN ||
      msg == WM_LBUTTONDBLCLK) {
    v->last_input_ms = (double)GetTickCount64();
    v->has_input = true;
  }
  // the wheel's upright scroll over a page that gives it to the canvas (a page in a list of messages)
  if (msg == WM_MOUSEWHEEL && v->touch == "vertical") return 0;
  hovered = v->vid;
  UINT32 data = 0;
  if (msg == WM_MOUSEWHEEL || msg == WM_MOUSEHWHEEL) data = (UINT32)(int32_t)GET_WHEEL_DELTA_WPARAM(wp);
  else if (msg == WM_XBUTTONDOWN || msg == WM_XBUTTONUP) data = GET_XBUTTON_WPARAM(wp);
  POINT q = {p.x - (LONG)lround(v->x * s), p.y - (LONG)lround(v->y * s)};
  v->comp->SendMouseInput(kind, (COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS)GET_KEYSTATE_WPARAM(wp), data, q);
  if (msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN || msg == WM_MBUTTONDOWN || msg == WM_XBUTTONDOWN) {
    // its keys: the page's until the canvas is clicked again
    if (!captured) {
      SetCapture((HWND)mb_app_hwnd_now());
      captured_buttons = 0;
    }
    captured = v->vid;
    captured_buttons |= mb_views_button_of(msg, wp);
    // (not on a non-activating embedded surface: the press the page's, the keys left where the host has them)
    if (mb_app_may_focus()) {
      browser_focus_elsewhere(v);
      v->ctl->MoveFocus(COREWEBVIEW2_MOVE_FOCUS_REASON_PROGRAMMATIC);
    }
  } else if (captured && (msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP || msg == WM_XBUTTONUP)) {
    captured_buttons &= ~mb_views_button_of(msg, wp);
    if (!(GET_KEYSTATE_WPARAM(wp) & (MK_LBUTTON | MK_RBUTTON | MK_MBUTTON | MK_XBUTTON1 | MK_XBUTTON2))) {
      captured = 0;
      captured_buttons = 0;
      ReleaseCapture();
    }
  }
  return 1;
}

// The canvas pressed at (x, y) of the window in place, and given the keys: a focus still queued for a browser is let go
// of, unless the press is where that browser is about to show (none there yet to take it).
extern "C" void mb_views_canvas_pressed(double x, double y) {
  const View *on = NULL;
  for (auto &kv : views) {
    const View *v = kv.second;
    if (!v->pending_focus || v->comp || v->wid != mb_app_wid() || !v->shown || !v->placed || covered_at(kv.second, x, y))
      continue;
    if (x >= fmax(v->cx0, v->x) && x < fmin(v->cx1, v->x + v->w) && y >= fmax(v->cy0, v->y) &&
        y < fmin(v->cy1, v->y + v->h))
      on = v;
  }
  browser_focus_elsewhere(on);
}

extern "C" void mb_views_capture_lost(void) {
  captured = 0;
  captured_buttons = 0;
}

// Window `wid`'s web views given up the pointer (an embedded surface turned click-through, embed_flags.h): the one
// hovered and the one a button went down on told it left, the capture that press took let go.
extern "C" int mb_views_clear_pointer(int wid) {
  View *h = find(hovered), *c = find(captured);
  int lh = 0, lc = 0;
  int release = mb_embed_views_drop(wid, &hovered, h ? h->wid : -1, &captured, c ? c->wid : -1, &lh, &lc);
  int held = release ? captured_buttons : 0;
  if (release) captured_buttons = 0;
  if (lh && h->comp) h->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{0, 0});
  if (lc && c->comp) c->comp->SendMouseInput(COREWEBVIEW2_MOUSE_EVENT_KIND_LEAVE, COREWEBVIEW2_MOUSE_EVENT_VIRTUAL_KEYS_NONE, 0, POINT{0, 0});
  HWND w = (HWND)mb_app_hwnd_of(wid);
  if (release && w && GetCapture() == w) ReleaseCapture();
  return held;
}

// The pointer's shape over a web view (its page's), or NULL over the canvas.
extern "C" void *mb_views_cursor(double x, double y) {
  View *v = view_at(x, y);
  return v ? (void *)v->cursor : NULL;
}

// The window in place's scale changed: each web view in it drawn at it, placed again.
extern "C" void mb_views_rescale(void) {
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->wid != mb_app_wid()) continue;
    ComPtr<ICoreWebView2Controller3> c3;
    if (v->ctl && SUCCEEDED(v->ctl.As(&c3))) c3->put_RasterizationScale(v->raster = scale_now());
    if (v->placed) apply_place(v);
  }
}

// What the app awaits of the views, told as it came (f: host_native.pion's set_outside; NULL: dropped).
extern "C" void mb_views_tell(mb_outside_fn f) {
  while (!told.empty()) {
    std::pair<int, int> t = told.front();
    told.pop_front();
    if (f) f(MB_OUTSIDE_VIEW, t.first, t.second);
  }
  while (!grabs.empty()) {
    std::pair<int, int> t = grabs.front();
    grabs.pop_front();
    if (f) f(MB_OUTSIDE_GRAB, t.first, t.second);
  }
  while (!stoods.empty()) {
    int id = stoods.front();
    stoods.pop_front();
    View *v = find(id);
    if (f) f(MB_OUTSIDE_STOOD, id, v && v->stood_state == 2 ? 2 : 0);
  }
}

// What came from the views that the app has not had (win.h), asked as each frame begins: what is to be told of one (told,
// grabs, stoods: told at every frame), and each view's words as win_suspend.h's mb_win_said_new has them (one come
// since, or some taken and more waiting): a view whose words nobody takes makes no frame but as one comes.
extern "C" int mb_views_waiting(void) {
  int said_new = 0;
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->player && v->player->layer_waiting && !v->closed && !v->failed && v->wid >= 0 &&
        mb_render_device() && (mb_render_views_visual_of(v->wid) || !mb_render_views_retrying(v->wid))) {
      stack(v);
      if (v->placed) apply_place(v);
      mb_render_commit_soon();
    }
    if (!v->closed && mb_win_said_new(&v->said_seen, v->said_arrived, v->said.size())) said_new = 1;
  }
  return said_new || !told.empty() || !grabs.empty() || !stoods.empty();
}

// Whether a view is still opening (neither loaded nor failed) or its picture is being taken: a scripted snapshot
// waits for it.
extern "C" int mb_views_busy(void) {
  for (auto &kv : views) {
    View *v = kv.second;
    if ((!v->loaded && !v->failed) || v->snapping) return 1;
  }
  return 0;
}

// A snapshot is about to be taken: every page loaded has its picture taken anew.
extern "C" void mb_views_snap_all(void) {
  for (auto &kv : views) refresh_snap(kv.second);
}

// The views' pictures (white where a page has none yet) into `out` (w × h premultiplied BGRA, zeroed), at their rects
// within their clips, as they are stacked.
extern "C" void mb_views_draw_under(uint8_t *out, int w, int h, double scale) {
  // (as they are stacked: the one over the others drawn last)
  std::vector<View *> order;
  for (auto &kv : views)
    if (kv.second->wid == mb_app_wid()) order.push_back(kv.second);
  std::sort(order.begin(), order.end(), [](View *a, View *b) { return a->z < b->z; });
  for (View *v : order) {
    if (!v->shown || !v->placed || v->w <= 0 || v->h <= 0) continue;
    double rx = v->x * scale, ry = v->y * scale, rw = v->w * scale, rh = v->h * scale;
    int x0 = (int)lround(fmax(v->cx0, v->x) * scale), y0 = (int)lround(fmax(v->cy0, v->y) * scale);
    int x1 = (int)lround(fmin(v->cx1, v->x + v->w) * scale), y1 = (int)lround(fmin(v->cy1, v->y + v->h) * scale);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    for (int y = y0; y < y1; y++) {
      uint8_t *d = out + ((size_t)y * w + x0) * 4;
      int sy = v->snap_h ? (int)((y + 0.5 - ry) / rh * v->snap_h) : 0;
      if (sy < 0) sy = 0;
      if (sy >= v->snap_h) sy = v->snap_h - 1;
      for (int x = x0; x < x1; x++, d += 4) {
        if (v->kind == 4) {
          // (a stream's picture is the system's, not taken: black, as its layer before a frame)
          d[0] = d[1] = d[2] = 0;
        } else if (v->snap_w) {
          int sx = (int)((x + 0.5 - rx) / rw * v->snap_w);
          if (sx < 0) sx = 0;
          if (sx >= v->snap_w) sx = v->snap_w - 1;
          const uint8_t *s = &v->snap[((size_t)sy * v->snap_w + sx) * 4];
          // over white
          int k = 255 - s[3];
          d[0] = (uint8_t)(s[0] + k);
          d[1] = (uint8_t)(s[1] + k);
          d[2] = (uint8_t)(s[2] + k);
        } else if (v->kind == 1) {
          d[0] = d[1] = d[2] = 0;
        } else {
          d[0] = d[1] = d[2] = 255;
        }
        d[3] = 255;
      }
    }
  }
}

// Window `wid` closing (win_app.c win_closed), before what it drew is let go of: each view in it taken off its views
// and hidden, its web view's window the first's, under no window's till the app closes it (as it lets go of what the
// window showed) or another window's frames place it.
extern "C" void mb_views_forget(int wid) {
  win_hidden.erase(wid);
  IDCompositionVisual *under = (IDCompositionVisual *)mb_render_views_visual_of(wid);
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->wid != wid) continue;
    if (under && v->box) under->RemoveVisual(v->box.Get());
    if (v->ctl && !v->hidden_parent_hwnd) v->ctl->put_ParentWindow((HWND)mb_app_hwnd());
    if (captured == v->vid) {
      captured = 0;
      ReleaseCapture();
    }
    while (!v->downloads.empty()) {
      int id = v->downloads.begin()->first;
      download_event(v, id, L"cancelled", 0, L"");
      download_end(v, id, false, true);
    }
    clear_hover_view(v);
    v->wid = -1;
    apply_visibility(v);
  }
  mb_render_commit();
}

extern "C" void mb_views_window_visible(int wid, int visible) {
  if (wid < 0) return;
  bool hidden = visible == 0;
  auto it = win_hidden.find(wid);
  bool was_hidden = it != win_hidden.end() && it->second;
  win_hidden[wid] = hidden;
  // (told again with nothing changed: only what a web view still in its hidden parent waits for, as a window is told
  // shown (WM_SHOWWINDOW) before Windows has it so, and again after)
  for (auto &kv : views) {
    View *v = kv.second;
    if (v->wid != wid || (was_hidden == hidden && !v->hidden_parent_hwnd)) continue;
    v->handoff_tries = 0;
    apply_visibility(v);
  }
}

extern "C" int mb_views_stream_of(int vid) {
  View *v = find(vid);
  return (v && v->kind == 4 && v->sid > 0) ? v->sid : 0;
}

// Detaches and releases all DComp visuals owned by live native views before D3D11/DComp device teardown (TDR).
extern "C" void mb_views_device_lost(void) {
  win_player_device_lost_global();
  for (auto &kv : views) {
    View *v = kv.second;
    if (!v) continue;
    if (v->comp) v->comp->put_RootVisualTarget(NULL);
    if (v->kind == 4 && v->sid > 0) mb_stream_attach(v->sid, NULL);
    if (v->kind == 1 && v->player) win_player_device_lost(v);
    release_view_visuals(v);
  }
}

// Recreates and reattaches DComp visuals for all live native views after D3D11/DComp device rebuild (TDR).
extern "C" void mb_views_device_restored(void) {
  win_player_device_restored_global();
  IDCompositionDevice *dc = (IDCompositionDevice *)mb_render_dcomp();
  if (!dc && !mb_render_device()) return;
  for (auto &kv : views) {
    View *v = kv.second;
    if (!v || v->closed || v->wid < 0) continue;
    if (v->player) {
      stack(v);
      win_player_device_restored(v);
      if (v->placed) apply_place(v);
      continue;
    }
    if (!dc) continue;
    IDCompositionVisual *under = (IDCompositionVisual *)mb_render_views_visual_of(v->wid);
    if (!under) continue;
    if (is_web(v)) {
      // (its box, backing (its colour drawn again) and content made again, as it opened; one that failed with no web
      // view, none to come, none)
      if (v->make_after_frame || (v->failed && !v->ctl) || !ensure_web_visuals(v)) continue;
    } else {
      if (!create_view_visuals(v)) continue;
      stack(v);
    }
    if (v->comp) v->comp->put_RootVisualTarget(v->content.Get());
    if (v->kind == 4 && v->sid > 0) mb_stream_attach(v->sid, v->content.Get());
    if (v->placed) apply_place(v);
  }
  mb_render_commit();
}

// Test-only UI-thread teardown of views and WebView2 COM objects before CoUninitialize().
// Standalone quit ends via TerminateProcess (preserving the 2s failsafe and avoiding static destructors).
// Not called in production and not part of the embedded DLL public C ABI.
extern "C" void mb_views_shutdown(void) {
  std::vector<int> vids;
  for (auto &kv : views) vids.push_back(kv.first);
  for (int vid : vids) mb_host_view_close(vid);
  if (handoff_timer) KillTimer(NULL, handoff_timer);
  handoff_timer = 0;
  for (auto &kv : stopping_downloads) {
    KillTimer(NULL, kv.first);
    if (kv.second) {
      kv.second->deadline = 0;
      if (kv.second->has_state && kv.second->op) kv.second->op->remove_StateChanged(kv.second->state);
      kv.second->has_state = false;
      kv.second->op.Reset();
      kv.second->args.Reset();
      kv.second->deferred.Reset();
      if (kv.second->target) {
        auto *target = kv.second->target;
        kv.second->target = nullptr;
        download_cleanup(0, 0, target, false);
      }
    }
  }
  stopping_downloads.clear();
  std::vector<std::shared_ptr<WinCookieJob>> pending_jobs;
  for (auto &kv : win_cookie_queues) {
    for (auto &j : kv.second)
      if (j && !j->finished) pending_jobs.push_back(j);
  }
  for (auto &kv : kept_cookie_waiters) {
    for (auto &j : kv.second)
      if (j && !j->finished) pending_jobs.push_back(j);
  }
  for (auto &j : ephemeral_cookie_waiters) {
    if (j && !j->finished) pending_jobs.push_back(j);
  }
  win_cookie_queues.clear();
  kept_cookie_waiters.clear();
  ephemeral_cookie_waiters.clear();
  for (auto &j : pending_jobs) {
    ComPtr<ICoreWebView2Controller> c = std::move(j->temp_ctrl);
    HWND h = j->temp_hwnd;
    j->temp_hwnd = NULL;
    j->held_kept_op = false;
    if (c) {
      c->Close();
      c.Reset();
    }
    if (h) DestroyWindow(h);
    if (!j->finished) win_cookie_finish_err(j, "shutdown");
  }
  while (!win_cookie_pending_closes.empty()) {
    std::vector<WinCookieDeferredClose *> pending_closes(
        win_cookie_pending_closes.begin(), win_cookie_pending_closes.end());
    win_cookie_pending_closes.clear();
    for (WinCookieDeferredClose *d : pending_closes) {
      ComPtr<ICoreWebView2Controller> c = std::move(d->ctrl);
      HWND h = d->hwnd;
      d->hwnd = NULL;
      d->held_kept_op = false;
      d->next_qkey.clear();
      if (c) {
        c->Close();
        c.Reset();
      }
      if (h) DestroyWindow(h);
    }
  }
  kept_cookie_ops_active.clear();
  for (auto &kv : kept_cookie_draining) {
    if (kv.second.timer_id) KillTimer(NULL, kv.second.timer_id);
    ComPtr<ICoreWebView2Environment5> e5;
    if (kv.second.env && SUCCEEDED(kv.second.env.As(&e5)) && e5) e5->remove_BrowserProcessExited(kv.second.tok);
  }
  kept_cookie_draining.clear();
  kept_cookie_drain_timers.clear();
  for (auto &kv : win_ephemeral_anchors) kv.second.close();
  win_ephemeral_anchors.clear();
  for (auto &kv : kept_dying) {
    ComPtr<ICoreWebView2Environment5> e5;
    if (kv.second.env && SUCCEEDED(kv.second.env.As(&e5)) && e5) e5->remove_BrowserProcessExited(kv.second.tok);
  }
  kept_dying.clear();
  kept_envs.clear();
  unbridged_env.Reset();
  unbridged_env_state = 0;
  env.Reset();
  env_state = 0;
}
