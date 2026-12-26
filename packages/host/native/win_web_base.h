// What a web view is on Windows, wherever it shows (win_web.h): its words' helpers and its state, WebView. The shell
// that shows it gives it a rectangle and visuals: win_views.cpp's View (over the canvas) is one.
#pragma once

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
struct WinDownload;

// A web view's state (a page, kind 2; a site, 3; a browser, 5).
struct WebView {
  int vid, kind;
  // the window of the run it is in (win_app.c: the windows of one run; 0 the first): the one in place as it was opened,
  // then the one in place as it is placed (a view a window's frames place goes there); -1, its window closed (hidden,
  // under none, till the app closes it)
  int wid = 0;
  double raster = 0;  // web or video scale when last placed in its own window
  double x = 0, y = 0, w = 0, h = 0, cx0 = 0, cy0 = 0, cx1 = 0, cy1 = 0;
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
  unsigned long browser_pid = 0;  // one's kept on the device: its browser process (win_web_kept.h), once made
  bool browser_ended = false;  // its browser process ended: its web view answers nothing any more (win_web_cookies.h)
  int error_kind = 0;          // 0 none, 1 load_failed, 2 renderer_unresponsive, 3 renderer_exited, 4 browser_exited
  std::wstring error_url;      // the address `error` is about (empty: none)
  std::wstring committed_url;  // a browser's (kind 5): the address of the document on screen (browser_settle_url)
  UINT64 content_nav = 0;      // the navigation whose document is on screen, and whether that is an error page of the
  bool content_error = false;  // browser's own (its address one that did not load: ContentLoading)
  bool browser_focused = false;
  bool web_focused = false;
  bool browser_fullscreen = false;
  bool pending_focus = false;
  bool focus_back = false;  // the keyboard was in it as its window went out of use: its again as the window has it back
  EventRegistrationToken got_focus_tok = {}, lost_focus_tok = {}, fs_tok = {}, src_tok = {};
  bool got_focus_watched = false, lost_focus_watched = false, fs_watched = false, src_watched = false;
  bool user_muted = false;
  bool audio_held = false;  // its page's own audio stopped by the host (sync_audio)
  bool audio_playing = false;
  bool audio_watched = false;
  EventRegistrationToken audio_playing_tok = {};
  // Temporary hidden top-level parent used during creation/detachment: background_playback browsers stay on it until
  // their target window is visible, while ordinary embed-mode/offscreen views move to a valid desktop-rooted target
  // window as soon as one is available (`made` / `apply_visibility`). `parent_sync_due` stays true if a reparent
  // failed even when no hidden parent could be attached; `visual_bind_due` / `visual_stacked` track RootVisualTarget
  // binding and DComp tree attachment.
  HWND hidden_parent_hwnd = NULL;
  bool parent_sync_due = false;
  bool visual_bind_due = false;
  bool visual_stacked = false;
  void *visual_retry_under = NULL;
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
  // (the preload script of the popup its page is being asked of, where the app gave it one of its own: view_tell 14,
  // within the asking)
  bool popup_preload_own = false;
  std::string popup_preload;
  // The app's own world. A popup gets only what this particular request was given (view_tell 16).
  std::string iso_preload, popup_isolated;
  // What waits in iso_scripts runs once the document on screen takes it (iso_there: it said something, or its load is
  // over) and nothing may take that document away any more: what the app asked for, the world on screen still owing
  // answers (iso_asked of them; iso_ask, the last question's number), or a navigation that has started (iso_load; the
  // last one started is iso_nav). iso_sent: how many let go have no answer yet, no other goes before; those whose world
  // went before they ran are put back in front (iso_back of them).
  std::vector<std::wstring> iso_scripts;
  size_t iso_back = 0;
  std::shared_ptr<size_t> iso_sent;
  bool iso_there = false, iso_attaching = false;
  int iso_asked = 0;
  unsigned iso_ask = 0;
  enum { IsoOver, IsoStarted, IsoLoading } iso_load = IsoLoading;
  UINT64 iso_nav = 0;
  std::string iso_frame, iso_unique;
  int iso_context = 0, iso_leaving_context = 0;
  std::wstring iso_origin, iso_leaving_origin;
  std::vector<ComPtr<ICoreWebView2DevToolsProtocolEventReceiver>> iso_receivers;
  mb_bridge_gate gate = {};
  // a browser's popup: the view whose page opened it (0: none, no popup; its id kept once that has closed), the `blob:`
  // address it opens at (empty: none, no other is let in), and what is owed that page till this web view is given it
  // (popup_settle): WebView2 makes the window wait on the deferral
  int popup_of = 0;
  bool is_popup = false;  // (made for a window a page asked for, from then on)
  std::wstring popup_blob;
  ComPtr<ICoreWebView2NewWindowRequestedEventArgs> popup_args;
  ComPtr<ICoreWebView2Deferral> popup_deferral;
  std::map<int, std::shared_ptr<WinDownload>> downloads;
  int download_seq = 0;
  std::map<int, MediaAsk> media_asks;
  // a page's and a site's: when a person's own input last reached it (now_ms: a mouse button pressed down
  // on it, handed to it by mb_views_input; a key WebView2 offers as an accelerator while it has the focus), never a
  // page script's; told with each `said` as its age (`input_age_ms`, -1 where none came yet). Which one
  // it was (one more each time, 0 none: note_input), told as a window is asked for: two asked for after the same one are
  // told the same number
  double last_input_ms = 0;
  bool has_input = false;
  int64_t input_seq = 0;
  std::map<UINT64, bool> nav_gestures;
  std::map<UINT64, std::wstring> nav_urls;  // a browser's navigations under way: where each is going (a redirect's own)
  int html_len = 0;
  ComPtr<ICoreWebView2CompositionController> comp;
  ComPtr<ICoreWebView2Controller> ctl;
  ComPtr<ICoreWebView2> web;
  ComPtr<IDCompositionVisual> box;      // clips: at the clip rect
  ComPtr<IDCompositionVisual> content;  // in it: at the view's rect, the web view's root
  // a site's
  std::deque<std::wstring> said;
  // its words counted as they come (said_push), and as the last frame's beginning saw them (mb_views_waiting)
  unsigned long long said_arrived = 0;
  MbWinSaid said_seen = {0, 0};
  std::map<int, Req *> reqs;
  int next_req = 0;
  double zoom = 1;
  bool snapping = false;
  // its window being made ready to be shown (mb_views_prepare): a frame of its page asked for (1) and drawn (2) since,
  // or since the document changed; which ask that is
  int drawn_state = 0;
  unsigned drawn_gen = 0;
  HCURSOR cursor = NULL;
  // a page's and a site's: the scripts the app sent (view_tell 1), waiting for the page there (loaded, or said
  // something since it started); who takes the mouse on it (view_tell 2); a page grabbed (PNG; still_state 1 grabbing,
  // 2 here, -1 failed)
  std::vector<std::wstring> scripts;
  std::wstring audio_tok;
  bool there = false;
  std::vector<uint8_t> still;
  int still_state = 0;
  unsigned int grab_gen = 0;
};
