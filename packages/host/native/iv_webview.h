#ifndef IV_WEBVIEW_H
#define IV_WEBVIEW_H
// A web browser view in a parent the embedder gives: WKWebView on macOS, WebView2 on Windows, one set of signatures.
// Needs no Invar canvas, surface, tree or event loop. macOS: build apple_webview.m, of this folder, with it (`cc
// -fobjc-arc -I../compat -I.`; frameworks Cocoa, WebKit, QuartzCore, ImageIO). Windows: build win_webview.cpp, of this
// folder, with it (`/EHsc -I../compat -I. -Iwebview2/.../include`; link WebView2LoaderStatic.lib and Win32 libs —
// d3d11/dxgi/dcomp/uiautomationcore are loaded lazily on first view). Visible picture of hardware-protected video on a
// real machine is unverified in composition mode; fallback is a whole-partition windowed mode in its own data folder.
//
// Threads. Every call on the one UI thread that called iv_web_init (macOS: the main thread; Windows: a single-threaded
// apartment that pumps messages, on which the embedder has called OleInitialize and will call OleUninitialize after
// iv_web_shutdown). Another thread gets IV_WEB_WRONG_THREAD. Nothing here blocks on the web engine.
//
// Callbacks. On that thread, from a later turn of its loop: never inside a call made into this header. They also come
// while a nested loop (a menu, a drag, a modal dialog) runs. Any call, iv_web_destroy of the same view included, may be
// made in one, except iv_web_shutdown. `key` and `navigate` are asked and answered at once, as the engine needs the
// answer in place; they too never come inside a call made into this header.
//
// Growing. Every struct starts with its size. New fields go at the end and are read only where the size covers them,
// zero being what was meant before they were there. Functions, enum values and capability bits are added, never changed
// or reused. A callback skips values it does not know.
//
// Strings. UTF-8 with a length, not NUL-terminated, {NULL, 0} for none. Copied before a call returns; lent to a
// callback until it returns.
//
// Private engine calls (macOS), each looked up before use. With a capability bit, off where the call is missing:
// _setPageMuted: (IV_WEB_CAN_MUTE), _isPlayingAudio (IV_WEB_CAN_HEAR). Without one, what is lost where it is missing:
// _committedURL (`url` read by public rules, a little later), _isUserInitiated (`user_gesture` 0, and no window but one a
// person set off is asked for), _isRedirect (`redirect` 0), _setDeveloperExtrasEnabled: (no "Inspect Element" in the
// menu), _flushCookiesToDiskWithCompletionHandler: (cookies set are on disk a few seconds after `done`, not by it). Three
// are the engine's to call: _webView:takeFocus: (`leave_focus`), the one that asks which menu to show (without it one is
// shown), and the one that asks for the screen, to refuse it.
#include <stddef.h>
#include <stdint.h>

#ifndef IV_WEB_API
#if defined(_WIN32) && defined(IV_WEB_BUILD_DLL)
#define IV_WEB_API __declspec(dllexport)
#else
#define IV_WEB_API
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif
#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)
#pragma GCC visibility push(default)
#endif

#define IV_WEB_ABI_V1 1u

typedef uint64_t iv_web_view;     // 0 is none; never reused, so a call on one destroyed is IV_WEB_GONE and no harm
typedef uint64_t iv_web_store;    // 0 is none
typedef uint64_t iv_web_request;  // 0 is none

typedef enum {
  IV_WEB_OK = 0,
  IV_WEB_INVALID = 1,       // an argument, a size or a version refused; nothing was done
  IV_WEB_WRONG_THREAD = 2,
  IV_WEB_GONE = 3,          // the view, store or request is no more, or iv_web_shutdown was called
  IV_WEB_UNAVAILABLE = 4,   // no web engine here (Windows: no WebView2 runtime)
  IV_WEB_UNSUPPORTED = 5,   // the engine cannot (see iv_web_capabilities)
  IV_WEB_FAILED = 6,        // the engine or the system refused; iv_web_config.log says why
} iv_web_result;

typedef struct { const char *utf8; size_t length; } iv_web_text;

enum {
  IV_WEB_CAN_SHOW = 1u << 0,
  IV_WEB_CAN_KEEP = 1u << 1,          // persistent stores (macOS 14 and later)
  IV_WEB_CAN_MUTE = 1u << 2,
  IV_WEB_CAN_HEAR = 1u << 3,          // iv_web_state.audible is told
  IV_WEB_CAN_ROUND = 1u << 4,         // corners cut by the view itself, the parent's own pixels outside them
  IV_WEB_CAN_ROUND_SOFT = 1u << 5,    // and with a soft edge (Windows: only as iv_web_options.soft_corners asks)
  IV_WEB_CAN_FULLSCREEN = 1u << 6,
  IV_WEB_KEYS_BEFORE_PAGE = 1u << 7,  // `key` comes with IV_WEB_KEY_BEFORE_PAGE
  IV_WEB_KEYS_AFTER_PAGE = 1u << 8,   // `key` comes with IV_WEB_KEY_AFTER_PAGE
  IV_WEB_CAN_POPUP = 1u << 9,         // `popup` is asked
};

typedef struct {
  uint32_t struct_size, abi_version;  // sizeof(iv_web_config), IV_WEB_ABI_V1
  void *context;
  // Windows: the folder of this module's browser data, this module's alone in the process and among running programs
  // (one folder takes one set of engine options: a second opener with others fails). Required there. macOS: not read,
  // WebKit keeps stores by the program's bundle identifier.
  iv_web_text data_folder;
  iv_web_text engine_folder;          // Windows: a fixed WebView2 runtime; none: the installed one
  // Any time on the UI thread, also inside a call. Never an address with its query, a cookie's value or a page's text.
  void (*log)(void *context, iv_web_text line);
} iv_web_config;

// Once per process and module; again before iv_web_shutdown is IV_WEB_INVALID. Starts no engine.
IV_WEB_API iv_web_result iv_web_init(const iv_web_config *config);
// Destroys what is left and lets go of every engine object before it returns. No callback comes after it, those of
// requests under way included. Not from a callback. A process may also end without it: nothing is torn down as the
// module's statics go.
IV_WEB_API iv_web_result iv_web_shutdown(void);
// No process is started. Windows: IV_WEB_CAN_SHOW is off where no WebView2 runtime is installed, looked for once, in
// the registry and on the disk.
IV_WEB_API uint32_t iv_web_capabilities(void);

// ---- stores: cookies, caches and site data ----

// Two opens of one (name, persistent) are the same data. A persistent store and one that is not never share, whatever
// their names; nor do two names. The name is any text with no control character; a persistent one is not empty.
//
// A store that is not persistent keeps no site data on the device and is gone once its handle is closed and its last
// view destroyed. Windows: an InPrivate profile inside data_folder, no folder of its own, so none is left behind by a
// process that was killed. macOS: a nonPersistentDataStore.
//
// Engine processes. None runs for a store until its first view, cookie request or clear. Those started for it, by a
// request with no view included, are let go of once its handle is closed, its last view destroyed and its last request
// done: persistent or not (a persistent one's data stays). They end by themselves shortly after, not before the call
// returns. A handle left open may keep them. macOS: WebKit's process that draws (com.apple.WebKit.GPU) is one for the
// whole program and keeps nothing of a store's; it stays till the program ends.
typedef struct {
  uint32_t struct_size;
  int32_t persistent;
  iv_web_text name;
} iv_web_store_options;
IV_WEB_API iv_web_result iv_web_store_open(const iv_web_store_options *options, iv_web_store *out);
IV_WEB_API iv_web_result iv_web_store_close(iv_web_store store);  // its views stay

enum {
  IV_WEB_SAME_SITE_UNSPECIFIED = 0, IV_WEB_SAME_SITE_NONE = 1, IV_WEB_SAME_SITE_LAX = 2, IV_WEB_SAME_SITE_STRICT = 3,
};
typedef struct {
  uint32_t struct_size;  // also the step from one of an array to the next
  int32_t host_only, secure, http_only, same_site;
  double expires_unix;   // seconds; 0 for a session's
  iv_web_text name, value, domain, path;
  // CHIPS partition key: canonical schemeful site (e.g. "https://example.test"); empty = unpartitioned.
  // macOS: WebKit reads/writes StoragePartition; cross-site ancestor is not exposed by WebKit (0 on read).
  // Windows: WebView2 reads/writes topLevelSite and hasCrossSiteAncestor via DevTools.
  iv_web_text partition_site;
  int32_t partition_cross_site_ancestor;
} iv_web_cookie;

// Each `done` comes once, unless iv_web_cancel or iv_web_shutdown came first; no view needs to be open.
typedef void (*iv_web_done_fn)(void *context, iv_web_request request, iv_web_result result);
// Walk `cookies` by `cookies->struct_size` if compiled against an older header.
typedef void (*iv_web_cookies_fn)(void *context, iv_web_request request, iv_web_result result,
                                  const iv_web_cookie *cookies, size_t count);
// All cookies matching `url` (both unpartitioned and partitioned), values included.
IV_WEB_API iv_web_result iv_web_cookies_for_url(iv_web_store store, iv_web_text url, iv_web_cookies_fn done,
                                                void *context, iv_web_request *out);
IV_WEB_API iv_web_result iv_web_cookies_set(iv_web_store store, const iv_web_cookie *cookies, size_t count,
                                            iv_web_done_fn done, void *context, iv_web_request *out);
typedef struct {
  uint32_t struct_size;  // also the step from one of an array to the next
  iv_web_text name, domain, path;
  // CHIPS partition key: canonical schemeful site (empty = unpartitioned only; never matches partitioned cookies).
  iv_web_text partition_site;
  int32_t partition_cross_site_ancestor;
} iv_web_cookie_key;
IV_WEB_API iv_web_result iv_web_cookies_delete(iv_web_store store, const iv_web_cookie_key *keys, size_t count,
                                               iv_web_done_fn done, void *context, iv_web_request *out);
// All of a store's data. Its open views are closed first (told as IV_WEB_ERROR_STORE_CLEARED).
IV_WEB_API iv_web_result iv_web_store_clear(iv_web_store store, iv_web_done_fn done, void *context,
                                            iv_web_request *out);
IV_WEB_API iv_web_result iv_web_cancel(iv_web_request request);

// ---- a view ----

enum {
  IV_WEB_ERROR_NONE = 0,
  IV_WEB_ERROR_LOAD = 1,             // the page did not load
  IV_WEB_ERROR_RENDERER_GONE = 2,    // the page's process ended; never loaded again by itself
  IV_WEB_ERROR_BROWSER_GONE = 3,     // the engine's own process ended: destroy the view and make another
  IV_WEB_ERROR_UNRESPONSIVE = 4,     // may go back to NONE by itself
  IV_WEB_ERROR_CREATE = 5,           // the view could not be made
  IV_WEB_ERROR_STORE_CLEARED = 6,
};
enum {
  IV_WEB_CHANGED_URL = 1u << 0, IV_WEB_CHANGED_TITLE = 1u << 1, IV_WEB_CHANGED_ICON = 1u << 2,
  IV_WEB_CHANGED_HISTORY = 1u << 3,
  IV_WEB_CHANGED_LOADING = 1u << 4,  // `loading` or `progress`
  IV_WEB_CHANGED_ERROR = 1u << 5,
  IV_WEB_CHANGED_FOCUS = 1u << 6, IV_WEB_CHANGED_FULLSCREEN = 1u << 7, IV_WEB_CHANGED_AUDIBLE = 1u << 8,
};
typedef struct {
  uint32_t struct_size;
  uint32_t changed;     // what differs from the last one told
  iv_web_text url;      // the committed main-frame address, a same-document navigation's too
  iv_web_text title, icon_url;
  double progress;      // 0..1
  int32_t can_go_back, can_go_forward, loading;
  int32_t error;        // IV_WEB_ERROR_*, one with error_text
  iv_web_text error_text;
  int32_t focused, fullscreen, audible;
} iv_web_state;

enum { IV_WEB_KEY_BEFORE_PAGE = 0, IV_WEB_KEY_AFTER_PAGE = 1 };
enum { IV_WEB_MOD_SHIFT = 1, IV_WEB_MOD_CONTROL = 2, IV_WEB_MOD_ALT = 4, IV_WEB_MOD_COMMAND = 8 };
typedef struct {
  uint32_t struct_size;
  int32_t phase;
  uint32_t key_code;    // the system's: a Windows virtual key, a macOS hardware key code
  uint32_t mods;
  int32_t down, repeat;  // a key let go (`down` 0) comes BEFORE_PAGE alone
  iv_web_text key;       // layout-dependent character(s) without modifiers (macOS: charactersIgnoringModifiers; empty when none)
} iv_web_key;

typedef struct {
  uint32_t struct_size;
  int32_t user_gesture, redirect;
  iv_web_text url;
} iv_web_navigation;

// The engine's own interface, off unless asked for. Cut, copy, paste, undo and select all by their keys always work.
enum {
  IV_WEB_UI_CONTEXT_MENU = 1u << 0,
  IV_WEB_UI_KEYS = 1u << 1,             // its own shortcuts: reload, find, print, zoom, back and forward. Off: such a
                                        // key that `key` does not take is the page's
  IV_WEB_UI_DEVELOPER_TOOLS = 1u << 2,
  IV_WEB_UI_AUTOFILL = 1u << 3,         // saving and filling in passwords and forms
  IV_WEB_UI_STATUS = 1u << 4,           // a link's address in the corner
  IV_WEB_UI_ERROR_PAGE = 1u << 5,       // its page for one that did not load; off: blank, on background_rgba
  IV_WEB_UI_SWIPE = 1u << 6,            // two fingers swept sideways go back and forward
};
// macOS has none of KEYS, AUTOFILL, STATUS and ERROR_PAGE: asked for, they change nothing.

// ---- what a page asks for ----
//
// A kind not in iv_web_options.asks gets what "else" says, at once, with a line to iv_web_config.log wherever the engine
// tells of it. A kind this platform cannot hand over (iv_web_ask_kinds) in `asks`: iv_web_create is
// IV_WEB_UNSUPPORTED.
enum {
  IV_WEB_ASK_ALERT = 1u << 0,           // text. else: closed
  IV_WEB_ASK_CONFIRM = 1u << 1,         // text. else: no
  IV_WEB_ASK_PROMPT = 1u << 2,          // text, initial; answer.text. else: no
  IV_WEB_ASK_LEAVE_PAGE = 1u << 3,      // beforeunload: go on and leave? else: yes
  // permissions; answer.permissions, those granted. else: all refused. macOS: the camera and the microphone, which no
  // page has in a program whose Info.plist does not say what it wants them for
  IV_WEB_ASK_PERMISSION = 1u << 4,
  IV_WEB_ASK_FILES = 1u << 5,           // multiple, folders; answer.paths. else: the system's own file dialog
  IV_WEB_ASK_LOGIN = 1u << 6,           // HTTP authentication: text its realm; answer.user, .password. else: refused,
                                        // the server's 401 page shown
  IV_WEB_ASK_CERTIFICATE = 1u << 7,     // a certificate the system does not trust: go on? else: no, IV_WEB_ERROR_LOAD
  IV_WEB_ASK_DOWNLOAD = 1u << 8,        // url, suggested_name, mime, size; answer.paths[0], where to: a file there
                                        // already is not replaced, the download fails. else: cancelled
  IV_WEB_ASK_CONTEXT_MENU = 1u << 9,    // x, y, url (a link's), text (selected): the embedder shows its own, the answer
                                        // only ends it. else: as IV_WEB_UI_CONTEXT_MENU
  IV_WEB_ASK_EXTERNAL = 1u << 10,       // url, of a scheme the engine leaves to other programs: hand it over? else: no
};
enum {
  IV_WEB_PERMIT_CAMERA = 1u << 0, IV_WEB_PERMIT_MICROPHONE = 1u << 1, IV_WEB_PERMIT_LOCATION = 1u << 2,
  IV_WEB_PERMIT_NOTIFICATIONS = 1u << 3, IV_WEB_PERMIT_CLIPBOARD_READ = 1u << 4, IV_WEB_PERMIT_SCREEN = 1u << 5,
  IV_WEB_PERMIT_OTHER = 1u << 30,       // one with no bit here yet; text names it
};
typedef struct {
  uint32_t struct_size;
  uint32_t kind;                        // one IV_WEB_ASK_*
  uint64_t id;                          // never 0, not used twice in a view
  iv_web_text origin;                   // scheme://host[:port] of the frame that asks, "null" for an opaque one
  int32_t main_frame, user_gesture;
  uint32_t permissions;
  int32_t multiple, folders;
  iv_web_text text, initial, url, suggested_name, mime;
  int64_t size;                         // -1 where it is not known
  double x, y;                          // points in the view
} iv_web_ask;
typedef struct {
  uint32_t struct_size;
  int32_t yes;                          // 0: no, cancel, refuse; the rest is then not read
  uint32_t permissions;
  iv_web_text text, user, password;
  const iv_web_text *paths;             // full native paths
  size_t path_count;
} iv_web_answer_values;

struct iv_web_popup_request;
struct iv_web_popup;

typedef struct {
  uint32_t struct_size, abi_version;
  void *context;
  // Any of these may be NULL.
  // The latest of each value; several changes in one turn come as one. The first one tells every value not zero or
  // empty.
  void (*state)(void *context, iv_web_view view, const iv_web_state *state);
  // Once a view: its first page committed (`error` 0), or could not be (IV_WEB_ERROR_*, with words for a log). What
  // goes wrong after that is told by `state` alone.
  void (*opened)(void *context, iv_web_view view, int32_t error, iv_web_text why);
  // Nonzero: taken, the page does not see it. Without this callback the page has every key.
  // BEFORE_PAGE: shortcuts and keys that are no character (Windows: WebView2's accelerator keys; macOS: with Command
  // or Control held, the function, arrow and page keys, Escape), but those an input method is using. AFTER_PAGE: what
  // it left, before the program's menu bar has it.
  int32_t (*key)(void *context, iv_web_view view, const iv_web_key *key);
  // The main frame alone, before its request goes out: a link, a script, a form, each redirect of a server's, and just
  // the same what the embedder began itself (iv_web_options.url, iv_web_load, iv_web_go, iv_web_reload). Not asked: a
  // frame inside the page, and a same-document change (a fragment, history.pushState), which `state` tells of.
  // Nonzero: cancelled, the page stays as it is and no error is told; for a view's first page `opened` comes with
  // IV_WEB_ERROR_LOAD. Without this callback all go on.
  int32_t (*navigate)(void *context, iv_web_view view, const iv_web_navigation *navigation);
  // A page asked for a new window; none is opened. Not called where there is a `popup`.
  void (*new_window)(void *context, iv_web_view view, const iv_web_navigation *navigation);
  // Tab went past the page's last field (1) or before its first (-1): the embedder's to take the focus.
  void (*leave_focus)(void *context, iv_web_view view, int32_t direction);
  // What the page asks a person or the embedder, of the kinds in iv_web_options.asks. Answered with iv_web_answer, in
  // the callback or any time later; the page or the request waits till then. A view destroyed, or a page gone, needs no
  // answer: `ask_gone` says so of the latter.
  void (*ask)(void *context, iv_web_view view, const iv_web_ask *ask);
  void (*ask_gone)(void *context, iv_web_view view, uint64_t id);
  // A page asked for a new window, asked and answered at once (IV_WEB_CAN_POPUP). Nonzero: `popup`, filled in, says
  // where it shows; the page that asked has it as its window, and it that page as its `opener`. 0: none is opened.
  // `opener` may be destroyed in it: none is then opened either.
  //
  // The new view has its opener's store and user agent. Its first address goes through its own `navigate`. What went
  // wrong is told by its own `opened` (IV_WEB_ERROR_CREATE), so a nonzero answer always has a view to destroy. It lives
  // on without its opener, and holds the store as any view does.
  int32_t (*popup)(void *context, iv_web_view opener, const struct iv_web_popup_request *request,
                   struct iv_web_popup *popup);
  // The page closed its own window (window.close): the embedder's to destroy it, or not.
  void (*close_asked)(void *context, iv_web_view view);
} iv_web_callbacks;

typedef struct {
  uint32_t struct_size;
  uint32_t scale_known;    // nonzero: `scale` is meant; 0: that of the parent's window
  double x, y, width, height;  // points (DIP) from the parent's content's top-left corner, y down, whether or not an
                               // NSView parent is flipped
  double scale;            // device pixels a point
  double radii[4];         // top-left, top-right, bottom-right, bottom-left; of circles, at most half the shorter side
  // What of it shows, in the parent's points; all zero: all of it. The page is laid out in the whole rectangle.
  double clip_x, clip_y, clip_width, clip_height;
} iv_web_place;

typedef struct {
  uint32_t struct_size;
  int32_t visible;              // hidden: made, loaded and told of all the same
  void *parent;                 // NSView * or HWND, lent: outlives the view
  iv_web_store store;           // stays open or not: the view keeps its data
  const iv_web_place *place;
  // Any address the engine can load: http, https, file, data, about, an app's own scheme. None: about:blank. One it
  // refuses is told as one that did not load (IV_WEB_ERROR_LOAD), the same as iv_web_load's. macOS: a file's page may
  // read its own folder.
  iv_web_text url;
  const iv_web_cookie *cookies; // in the store before the first request for `url` goes out
  size_t cookie_count;
  int32_t muted;                // before the first page can sound
  int32_t background_playback;  // hidden: goes on playing and running. 0: hidden is silent and may be suspended
  uint32_t background_rgba;     // under the page and where it has not drawn yet
  int32_t accept_drops;         // 0: nothing dragged can be dropped on it (a drop goes to the parent's own target)
  int32_t soft_corners;         // Windows, with IV_WEB_CAN_ROUND_SOFT. 0: the view's window is cut to its corners, a
                                // hard edge, right over any parent. 1: a soft edge where the system draws one; what is
                                // under the view must then not clip it out (no WS_CLIPCHILDREN on a parent that draws
                                // there, no WS_CLIPSIBLINGS on a sibling that does), or the corners show through the
                                // window.
  iv_web_text user_agent;       // none: the engine's own
  const iv_web_callbacks *callbacks;
  uint32_t asks;                // IV_WEB_ASK_* the `ask` callback takes; needs that callback
  uint32_t engine_ui;           // IV_WEB_UI_* wanted; 0: none of the engine's own
} iv_web_options;

enum { IV_WEB_POPUP_NAME = 1u << 0, IV_WEB_POPUP_POSITION = 1u << 1, IV_WEB_POPUP_SIZE = 1u << 2 };
typedef struct iv_web_popup_request {
  uint32_t struct_size;
  int32_t user_gesture;
  iv_web_view view;    // the new view's; good once `popup` has answered nonzero
  uint32_t known;      // IV_WEB_POPUP_*: which of these the page gave and the engine tells (macOS: no name)
  iv_web_text url;     // empty: a blank one
  iv_web_text name;
  double x, y, width, height;
} iv_web_popup_request;
// Zero but for struct_size, `place` and its struct_size: the module's to give, read as `popup` returns.
typedef struct iv_web_popup {
  uint32_t struct_size;
  int32_t visible;
  void *parent;
  iv_web_place *place;  // the module's own: write in it
  const iv_web_callbacks *callbacks;
  uint32_t asks, engine_ui;
  int32_t muted, background_playback, accept_drops, soft_corners;
  uint32_t background_rgba;
} iv_web_popup;

// Kinds this platform can hand over (IV_WEB_ASK_*). The same for the life of the process.
IV_WEB_API uint32_t iv_web_ask_kinds(void);
IV_WEB_API iv_web_result iv_web_answer(iv_web_view view, uint64_t id, const iv_web_answer_values *answer);

// The view is there at once and takes every call below; its engine comes later. What it cannot do then is told by
// `opened`. IV_WEB_OK is no promise that a page will show.
IV_WEB_API iv_web_result iv_web_create(const iv_web_options *options, iv_web_view *out);
// Before it returns: told to be silent and to stop, out of its parent, and no callback of its own will come. The parent
// may be out of its window by then.
IV_WEB_API iv_web_result iv_web_destroy(iv_web_view view);

// In force as it returns; the page's own new layout comes some frames later. Cheap enough for every frame.
IV_WEB_API iv_web_result iv_web_set_place(iv_web_view view, const iv_web_place *place);
IV_WEB_API iv_web_result iv_web_set_visible(iv_web_view view, int32_t visible);
IV_WEB_API iv_web_result iv_web_set_parent(iv_web_view view, void *parent, const iv_web_place *place);
// Among the parent's children: right above (1) or below (-1) `sibling`, a native view; NULL: above or below all. A new
// view is above all. Never changed by itself.
IV_WEB_API iv_web_result iv_web_set_order(iv_web_view view, void *sibling, int32_t above);
// The view the parent holds, lent, for the embedder to order its own by. Not to be placed, shown or subclassed.
IV_WEB_API void *iv_web_native_view(iv_web_view view);
// Windows: tell it when the parent's window moved or its scale changed (a child is told of neither), so that menus and
// the input method's window open in place. macOS: does nothing.
IV_WEB_API iv_web_result iv_web_parent_moved(void *parent);

IV_WEB_API iv_web_result iv_web_load(iv_web_view view, iv_web_text url);  // any address, as iv_web_options.url
IV_WEB_API iv_web_result iv_web_go(iv_web_view view, int32_t step);  // -1 back, 1 forward
IV_WEB_API iv_web_result iv_web_reload(iv_web_view view, int32_t past_cache);
IV_WEB_API iv_web_result iv_web_stop(iv_web_view view);
IV_WEB_API iv_web_result iv_web_set_zoom(iv_web_view view, double zoom);  // 1 is 100%; the page's, not a pinch
IV_WEB_API iv_web_result iv_web_set_muted(iv_web_view view, int32_t muted);
IV_WEB_API iv_web_result iv_web_set_background_playback(iv_web_view view, int32_t on);
// Hidden: does nothing. Still being made: done once it is there, unless the focus went elsewhere meanwhile.
IV_WEB_API iv_web_result iv_web_focus(iv_web_view view);
IV_WEB_API iv_web_result iv_web_exit_fullscreen(iv_web_view view);

#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)
#pragma GCC visibility pop
#endif
#ifdef __cplusplus
}
#endif
#endif
