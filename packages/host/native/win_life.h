// The app's life on Windows, and what the system says of it (mac_app.m's "The app's life on the Mac", the Windows
// way, as a desktop host app does). Included by win_app.c after its keys (its
// hwnd, want_frame, mb_now_ms above).
//
// A program that is an app has an identity: INVAR_APP_ID (and INVAR_APP_NAME, INVAR_SCHEMES), from its environment or,
// as an app's are, its own (its resource RCDATA "INVAR_ENV": the Windows packaging script writes it, as a Mac app's
// Info.plist has LSEnvironment). Such an app:
// - runs once for its person: started again, the one that runs is brought to the front and handed the link this one
//   was started with (WM_COPYDATA), and this one ends, as the program starts, before any of it runs (its core on the
//   same files: life_begin, among the C runtime's initializers). Its windows' taskbar button, its notifications and
//   its pinned shortcut go by the identity (the process's AppUserModelID);
// - goes on with its window closed, put away to its icon in the notification area (its core, its notifications on):
//   the icon clicked, or the app started again, brings it back; the icon's menu (the app's words: menu_setup's
//   `"role": "tray"` menu) brings it back or quits;
// - is opened with a link of its schemes (INVAR_SCHEMES, "myapp,myapp-beta"): as it starts, or the one running is;
//   built as the primary desktop app (INVAR_OWN), its schemes are claimed for it (links_claimed).
// A program without one (a demo, a test app's scripted run) ends as its window closes, as before. So does a window of
// the app's own (@hostapi.window_open: the program run again with INVAR_WINDOW): it runs beside the app's one run, not
// handed to it, with no icon in the notification area and no schemes claimed, its window's class its own.
// Said to the app on the system's channel (packages/hostapi/src/system.pion): `shown` with how long it was away as its window
// comes back after it was put away and as the PC wakes from sleep, `link`, `network` as its default route goes
// another way (another interface, another address). Told by @hostapi.set_app_state: shown (visible, not minimized),
// in front (the foreground window), and that it goes on while not shown (its frames for what comes from outside). The system's light or dark (its apps' setting, Settings > Personalization >
// Colors) read as it changes, the title bar drawn dark or light as the app is (set_dark).
#include <shellapi.h>
#include <shobjidl.h>
#include <dwmapi.h>
#include <winsock2.h>
#include <ws2ipdef.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <wtsapi32.h>
#include "win_tray_menu.h"
#include "invar_env.h"
#include "hotkey_parse.h"
#include "single_instance_env.h"
#include "data_root.h"
#include "win_stack.h"

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "iphlpapi.lib")

// what the host posts that the window takes on its own thread
enum { WM_MB_TRAY = WM_APP + 1, WM_MB_NETWORK = WM_APP + 2, WM_MB_STATE = WM_APP + 3, WM_MB_QUIT = WM_APP + 5,
       WM_MB_DT_FIRE = WM_APP + 15 };
// WM_COPYDATA's mark of one of this app's own, started again (MB_HANDED), and which window takes it
#include "win_handover.h"

// ---- the program's own environment ----

// RCDATA "INVAR_ENV"'s NAME=VALUE lines as UTF-16, each line's '=' and end made a NUL: names and values in turn
static WCHAR *own_env;
static int own_env_n;  // how many WCHARs
// (read once, whichever thread asks first: the renderer's start's may as the window's does, win_render.cpp warm_make)
static INIT_ONCE own_env_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK own_env_load(PINIT_ONCE, PVOID, PVOID *);
static void own_env_read(void) { InitOnceExecuteOnce(&own_env_once, own_env_load, NULL, NULL); }
static BOOL CALLBACK own_env_load(PINIT_ONCE once, PVOID arg, PVOID *ctx_out) {
  (void)once;
  (void)arg;
  (void)ctx_out;
  HRSRC r = FindResourceW(NULL, L"INVAR_ENV", MAKEINTRESOURCEW(10));  // RT_RCDATA
  HGLOBAL g = r ? LoadResource(NULL, r) : NULL;
  const char *p = g ? (const char *)LockResource(g) : NULL;
  int n = r ? (int)SizeofResource(NULL, r) : 0;
  if (!p || n <= 0) return TRUE;
  int w = MultiByteToWideChar(CP_UTF8, 0, p, n, NULL, 0);
  own_env = (WCHAR *)calloc((size_t)w + 1, sizeof(WCHAR));
  if (!own_env) return TRUE;
  MultiByteToWideChar(CP_UTF8, 0, p, n, own_env, w);
  for (int i = 0; i < w; i++)
    if (own_env[i] == L'\n' || own_env[i] == L'\r') own_env[i] = 0;
  // each line's first '=': the end of its name
  for (int i = 0; i < w;) {
    int j = i;
    while (j < w && own_env[j] && own_env[j] != L'=') j++;
    if (j < w && own_env[j] == L'=') own_env[j] = 0;
    while (j < w && own_env[j]) j++;
    i = j + 1;
  }
  own_env_n = w;
  return TRUE;
}

// NAME as the program's own embedded `INVAR_ENV` resource has it; NULL where absent
static const WCHAR *own_env_get(const WCHAR *name) {
  own_env_read();
  for (int i = 0; i < own_env_n;) {
    const WCHAR *k = own_env + i;
    int kn = (int)wcslen(k);
    if (kn == 0) {
      i++;
      continue;
    }
    const WCHAR *val = k + kn + 1;
    if (i + kn + 1 > own_env_n) break;
    if (!wcscmp(k, name)) return val;
    i += kn + 1 + (int)wcslen(val) + 1;
  }
  return NULL;
}

typedef struct WinEnvSlot {
  WCHAR inline_buf[MAX_PATH * 2];
  WCHAR *dyn_buf;
  DWORD dyn_cap;
} WinEnvSlot;

// Reads NAME from the Win32 PEB into `s` (growing s->dyn_buf when the value is >= MAX_PATH*2 WCHARs so long
// variables such as PATH are never truncated or dropped), falling back to the embedded INVAR_ENV resource.
static const WCHAR *app_env_into(const WCHAR *name, WinEnvSlot *s) {
  WCHAR *dst = s->dyn_buf ? s->dyn_buf : s->inline_buf;
  DWORD cap = s->dyn_buf ? s->dyn_cap : (DWORD)(MAX_PATH * 2);
  for (int tries = 0; tries < 4; tries++) {
    SetLastError(ERROR_SUCCESS);
    DWORD n = GetEnvironmentVariableW(name, dst, cap);
    if (n > 0 && n < cap) return dst;
    if (n == 0) {
      if (GetLastError() != ERROR_ENVVAR_NOT_FOUND) {
        dst[0] = 0;
        return dst;
      }
      return own_env_get(name);
    }
    DWORD want = n + 1;
    WCHAR *grown = (WCHAR *)realloc(s->dyn_buf, (size_t)want * sizeof(WCHAR));
    if (!grown) return NULL;
    s->dyn_buf = grown;
    s->dyn_cap = want;
    dst = grown;
    cap = want;
  }
  return NULL;
}

// NAME as the process's environment has it (via Win32 PEB so SetEnvironmentVariableW across EXE/DLL CRTs is seen
// immediately, matching the test stubs), else as the program's own does; NULL where neither says it.
// Returned pointer stays valid across up to 8 subsequent app_env() calls on the same thread; callers needing a longer
// lifetime copy it (app_id / app_name hold dedicated slots so app_env() never overwrites them).
static const WCHAR *app_env(const WCHAR *name) {
  static __declspec(thread) WinEnvSlot ring[8];
  static __declspec(thread) int slot = 0;
  return app_env_into(name, &ring[(slot++) & 7]);
}

moonbit_string_t mb_host_env(moonbit_string_t name) {
  int n = Moonbit_array_length(name);
  WCHAR *k = (WCHAR *)calloc((size_t)n + 1, sizeof(WCHAR));
  memcpy(k, name, (size_t)n * sizeof(WCHAR));
  const WCHAR *v = app_env(k);
  free(k);
  int len = v ? (int)wcslen(v) : 0;
  moonbit_string_t out = moonbit_make_string_raw(len);
  if (len) memcpy(out, v, (size_t)len * sizeof(WCHAR));
  return out;
}

// the app's identity ("": the program is none), its name (else the window's title)
static const WCHAR *app_id(void) {
  static __declspec(thread) WinEnvSlot id_slot;
  const WCHAR *v = app_env_into(L"INVAR_APP_ID", &id_slot);
  return v ? v : L"";
}
static const WCHAR *app_name(const WCHAR *title) {
  static __declspec(thread) WinEnvSlot name_slot;
  const WCHAR *v = app_env_into(L"INVAR_APP_NAME", &name_slot);
  return v && *v ? v : title;
}
const wchar_t *mb_win_app_id(void) { return app_id(); }
const wchar_t *mb_win_app_name(void) { return app_name(L""); }
const wchar_t *mb_win_env(const wchar_t *name) { return app_env(name); }

// ---- the folder the app's data is kept in (data_root.h) ----
// One folder for all the host keeps (its logs, shaders, updates and updater state, notification icon, browsers'
// partitions, and with INVAR_DATA_DIR its pages' WebView2 data), found once, by whichever thread asks first (the
// renderer's warm start may, before the window's): so before any of them is written, as nothing is written before
// life_logs but by what asks it first. INVAR_DATA_DIR where the program says a folder that can be used (data_said),
// else as before. What was kept where it was before is never read, moved or deleted from there.

// This program's path and its tag (data_root.h's mb_program_tag): "" where its path cannot be had.
static WCHAR *program_path;
static DWORD program_path_n;
static WCHAR program_tag[9];
static INIT_ONCE program_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK program_find(PINIT_ONCE once, PVOID arg, PVOID *ctx_out) {
  (void)once;
  (void)arg;
  (void)ctx_out;
  // (its whole path, however long: the buffer doubled while the path fills it)
  DWORD cap = MAX_PATH;
  for (;;) {
    WCHAR *p = (WCHAR *)malloc((size_t)cap * sizeof(WCHAR));
    if (!p) return TRUE;
    DWORD n = GetModuleFileNameW(NULL, p, cap);
    if (n == 0) {
      free(p);
      return TRUE;
    }
    if (n < cap) {
      program_path = p;
      program_path_n = n;
      mb_program_tag(p, n, program_tag);
      return TRUE;
    }
    free(p);
    if (cap >= 32768) return TRUE;
    cap *= 2;
  }
}
const wchar_t *mb_win_program_tag(void) {
  InitOnceExecuteOnce(&program_once, program_find, NULL, NULL);
  return program_tag;
}

// INVAR_DATA_DIR's folder where the program says one that can be used ("" none), what became of it (data_root.h's
// MB_DATA_ROOT_*), and whether it lies in the program's own folder. Asks nothing of the shell (no shell32 loaded for
// it: win_render.cpp's shaders ask it as the renderer warms up).
static WCHAR data_said_dir[MB_DATA_ROOT_MOST + 1];
static int data_said_why = MB_DATA_ROOT_NOT_SAID;
static int data_said_inside;
static int data_dir_only;
static INIT_ONCE data_said_once = INIT_ONCE_STATIC_INIT;

// the folder `dir` made, with any of its parents not there (CreateDirectoryW's alone): 1 where it is a folder now
static int data_make_dirs(const WCHAR *dir) {
  WCHAR p[MB_DATA_ROOT_MOST + 1];
  size_t n = wcslen(dir);
  if (n > MB_DATA_ROOT_MOST) return 0;
  memcpy(p, dir, (n + 1) * sizeof(WCHAR));
  // each folder down to it in turn (a drive's root and a share's own refused: they are there or are not)
  for (size_t i = 1; i <= n; i++) {
    if (i < n && !mb_data_root_sep(p[i])) continue;
    WCHAR c = p[i];
    p[i] = 0;
    CreateDirectoryW(p, NULL);
    p[i] = c;
  }
  DWORD a = GetFileAttributesW(dir);
  return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static BOOL CALLBACK data_said_find(PINIT_ONCE once, PVOID arg, PVOID *ctx_out) {
  (void)once;
  (void)arg;
  (void)ctx_out;
  const WCHAR *only = app_env(L"INVAR_DATA_DIR_ONLY");
  char flag[5];  // "true" is the longest accepted value, plus its terminator.
  data_dir_only = only && WideCharToMultiByte(CP_UTF8, 0, only, -1, flag, sizeof flag, NULL, NULL) &&
                  mb_data_dir_only_flag(flag);
  const WCHAR *said = app_env(L"INVAR_DATA_DIR");
  if (!said || !*said) return TRUE;
  WCHAR x[MAX_PATH * 2];
  DWORD n = ExpandEnvironmentStringsW(said, x, MAX_PATH * 2);
  if (n > MAX_PATH * 2) {
    data_said_why = MB_DATA_ROOT_TOO_LONG;
    return TRUE;
  }
  data_said_why = mb_data_root_said(n ? x : said, n != 0, data_said_dir, MB_DATA_ROOT_MOST + 1);
  if (data_said_why != MB_DATA_ROOT_USED) return TRUE;
  if (!data_make_dirs(data_said_dir)) {
    data_said_why = MB_DATA_ROOT_NOT_MADE;
    data_said_dir[0] = 0;
    return TRUE;
  }
  // (in the program's own folder, or the one it was installed in where it runs from an updater's slot in it: kept,
  // and said on the log, as it goes as the program is uninstalled)
  InitOnceExecuteOnce(&program_once, program_find, NULL, NULL);
  if (program_path) {
    WCHAR *dir = (WCHAR *)malloc(((size_t)program_path_n + 1) * sizeof(WCHAR) * 2);
    if (dir) {
      WCHAR *installed = dir + program_path_n + 1;
      memcpy(dir, program_path, ((size_t)program_path_n + 1) * sizeof(WCHAR));
      WCHAR *end = dir + program_path_n;
      while (end > dir && !mb_data_root_sep(end[-1])) end--;
      if (end > dir) end--;
      *end = 0;
      data_said_inside = mb_data_root_inside(data_said_dir, dir) ||
                         (mb_install_root_of(dir, installed, (size_t)program_path_n + 1, NULL) &&
                          mb_data_root_inside(data_said_dir, installed));
      free(dir);
    }
  }
  return TRUE;
}
static const WCHAR *data_said(void) {
  InitOnceExecuteOnce(&data_said_once, data_said_find, NULL, NULL);
  return data_said_dir;
}
const wchar_t *mb_win_data_said(void) { return data_said(); }
int mb_win_data_dir_only(void) {
  data_said();
  return data_dir_only;
}

// The folder the app's data is kept in ("" none): INVAR_DATA_DIR's, else %LOCALAPPDATA% asked of the shell
// (SHGetKnownFolderPath) and <the app's id>, or invar-<this program's tag> for a program that is no app, as the host's
// folders were made before it could be said. Two of them are not found here without INVAR_DATA_DIR, and stay as they
// were: win_render.cpp's shaders (%LOCALAPPDATA% read of the environment, which keeps shell32 off the renderer's warm
// start: measured, see there) and win_views.cpp's pages' WebView2 data (the temporary folder). Leave them so: without
// INVAR_DATA_DIR_ONLY the defaults stay unchanged. In strict mode an empty explicit path leaves the root empty.
static WCHAR data_root_dir[MAX_PATH * 2];
static INIT_ONCE data_root_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK data_root_find(PINIT_ONCE once, PVOID arg, PVOID *ctx_out) {
  (void)once;
  (void)arg;
  (void)ctx_out;
  const WCHAR *said = data_said();
  if (!mb_data_root_use_default(said, data_dir_only)) {
    wcscpy(data_root_dir, said);
    return TRUE;
  }
  const WCHAR *id = app_id();
  const WCHAR *tag = *id ? L"" : mb_win_program_tag();
  if (!*id && !*tag) return TRUE;
  PWSTR local = NULL;
  if (SUCCEEDED(SHGetKnownFolderPath(&FOLDERID_LocalAppData, 0, NULL, &local)) && local)
    mb_data_root_default(local, id, tag, data_root_dir, MAX_PATH * 2);
  CoTaskMemFree(local);
  return TRUE;
}
static const WCHAR *data_root(void) {
  InitOnceExecuteOnce(&data_root_once, data_root_find, NULL, NULL);
  return data_root_dir;
}
const wchar_t *mb_win_data_root(void) { return data_root(); }

// What the log says of INVAR_DATA_DIR where it is not used as it was said, or lies in the program's own folder (NULL:
// nothing to say), a sentence for each: never its path, which has the person's name in it.
static const char *data_said_note(void) {
  data_said();
#define DATA_REJECTED(reason) \
  (data_dir_only ? "data: INVAR_DATA_DIR not used (" reason "): default folder disabled by INVAR_DATA_DIR_ONLY" \
                 : "data: INVAR_DATA_DIR not used (" reason "): the default folder instead")
  switch (data_said_why) {
    case MB_DATA_ROOT_NOT_SAID:
      return data_dir_only ? DATA_REJECTED("not set") : NULL;
    case MB_DATA_ROOT_NOT_EXPANDED:
      return DATA_REJECTED("a %NAME% in it the environment has none of");
    case MB_DATA_ROOT_NOT_ABSOLUTE:
      return DATA_REJECTED("not an absolute path");
    case MB_DATA_ROOT_NOT_PLAIN:
      return DATA_REJECTED("a . or .. or a name ending in a dot or a space in it, a separator twice, "
             "a colon past the drive's, or a \\\\.\\ or \\\\?\\ path");
    case MB_DATA_ROOT_TOO_LONG:
      return DATA_REJECTED("longer than 160 characters");
    case MB_DATA_ROOT_NOT_MADE:
      return DATA_REJECTED("its folder could not be made");
#undef DATA_REJECTED
    default:
      return data_said_inside
                 ? "data: INVAR_DATA_DIR is in the program's own folder or the one it is installed in: uninstalling "
                   "it deletes the app's data"
                 : NULL;
  }
}

// a window of the app's own (@hostapi.window_open): INVAR_WINDOW said by whoever started it, never the program's own
static int window_run(void) {
  const WCHAR *w = invar_wgetenv(L"INVAR_WINDOW");
  return w && *w;
}

// opt out of single-instance handover (e.g. concurrent CLI/smoke-test runs that keep INVAR_APP_ID)
static int single_instance_disabled(void) {
  return mb_single_instance_disabled_w(app_env(L"INVAR_NO_SINGLE_INSTANCE"));
}

// defer single-instance, AppUserModelID, and log startup from .CRT$XCU to mb_host_run() so CLI
// subcommands run cleanly without env overrides while GUI launches keep full desktop integration
static int single_instance_deferred(void) {
  return mb_single_instance_deferred_w(app_env(L"INVAR_SINGLE_INSTANCE"));
}

// the window's class, by which the app started again finds the one running (a window of its own's another)
static void window_class(WCHAR *out, size_t cap) {
  if (*app_id() && window_run()) _snwprintf(out, cap, L"mbui %ls window", app_id());
  else if (*app_id()) _snwprintf(out, cap, L"mbui %ls", app_id());
  else lstrcpynW(out, L"mbui", (int)cap);
  out[cap - 1] = 0;
}

// a console's to write to, where the program was started from one and nothing was given it (a GUI program's output
// goes nowhere else): a person's run in a terminal sees its lines; a script's, CI's (its own pipes) as it gave them
static void life_console(void) {
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  if (out && out != INVALID_HANDLE_VALUE) return;
  if (!AttachConsole(ATTACH_PARENT_PROCESS)) return;
  FILE *f;
  freopen_s(&f, "CONOUT$", "w", stdout);
  freopen_s(&f, "CONOUT$", "w", stderr);
}

// ---- said on the system's channel ----

// UTF-16 to UTF-8, escaped for a JSON string: appended to `out` (cap bytes in all), its new length
static size_t json_put(char *out, size_t o, size_t cap, const WCHAR *s, int n) {
  int u = WideCharToMultiByte(CP_UTF8, 0, s, n, NULL, 0, NULL, NULL);
  char *b = (char *)malloc((size_t)u + 1);
  if (!b) return o;
  WideCharToMultiByte(CP_UTF8, 0, s, n, b, u, NULL, NULL);
  for (int i = 0; i < u && o + 8 < cap; i++) {
    unsigned char c = (unsigned char)b[i];
    if (c == '"' || c == '\\') out[o++] = '\\', out[o++] = (char)c;
    else if (c < 0x20) o += (size_t)snprintf(out + o, cap - o, "\\u%04x", c);
    else out[o++] = (char)c;
  }
  free(b);
  return o;
}

static void say_system(const char *json, size_t n) { mb_post("system", json, n, NULL, 0); }

// away since `at` (GetTickCount64's: it counts a sleep's time, as CLOCK_MONOTONIC does on Apple's systems)
static void say_shown(ULONGLONG at) {
  char b[64];
  int n = snprintf(b, sizeof b, "{\"shown\":{\"away\":%llu}}", (unsigned long long)(GetTickCount64() - at));
  say_system(b, (size_t)n);
}

// a link of the app's schemes (INVAR_SCHEMES: "myapp,myapp-beta"), else 0
static int app_link(const WCHAR *s) {
  const WCHAR *schemes = app_env(L"INVAR_SCHEMES");
  if (!schemes || !s) return 0;
  const WCHAR *colon = wcschr(s, L':');
  if (!colon || colon == s) return 0;
  size_t n = (size_t)(colon - s);
  for (const WCHAR *p = schemes; *p;) {
    const WCHAR *e = wcschr(p, L',');
    size_t k = e ? (size_t)(e - p) : wcslen(p);
    if (k == n && !_wcsnicmp(p, s, n)) return 1;
    p += k + (e ? 1 : 0);
  }
  return 0;
}

static void say_link(const WCHAR *url, int n) {
  size_t cap = (size_t)n * 12 + 32, o = 0;
  char *b = (char *)malloc(cap);
  if (!b) return;
  o += (size_t)snprintf(b, cap, "{\"link\":\"");
  o = json_put(b, o, cap, url, n);
  o += (size_t)snprintf(b + o, cap - o, "\"}");
  fprintf(stdout, "win: opened with a link (%.*ls)\n", (int)(wcschr(url, L':') ? wcschr(url, L':') - url + 3 : 0), url);
  fflush(stdout);
  say_system(b, o);
  free(b);
}

// the link the program was started with: the first of its arguments that is one of the app's
static const WCHAR *started_with(void) {
  static WCHAR *link;
  static int read;
  if (read) return link;
  read = 1;
  int argc = 0;
  WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  for (int i = 1; argv && i < argc && !link; i++)
    if (app_link(argv[i])) link = _wcsdup(argv[i]);
  if (argv) LocalFree(argv);
  return link;
}

// The program's own path, `<root>\current\<exe>.exe` in the updater's fixed layout: the same from one build to the
// next. Of an install from before that layout, the root thin stub launcher (`<install_dir>\<exe>.exe`) when running from
// an immutable release slot
// (`<install_dir>\releases\<build>\<exe>.exe`) so protocol links and login auto-launch always enter via the stub
// and `*-updater launch-slot` instead of bypassing updates or breaking after old-slot GC.
static int launcher_exe_path(WCHAR *out, size_t cap) {
  WCHAR self[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(NULL, self, MAX_PATH * 2);
  if (!n || n >= MAX_PATH * 2) return 0;
  WCHAR *leaf = wcsrchr(self, L'\\');
  if (leaf) {
    WCHAR dir[MAX_PATH * 2];
    size_t dlen = (size_t)(leaf - self);
    if (dlen > 0 && dlen < MAX_PATH * 2) {
      memcpy(dir, self, dlen * sizeof(WCHAR));
      dir[dlen] = 0;
      WCHAR *s1 = wcsrchr(dir, L'\\');
      if (s1) {
        *s1 = 0;
        WCHAR *s2 = wcsrchr(dir, L'\\');
        if (s2 && !_wcsicmp(s2 + 1, L"releases")) {
          *s2 = 0;
          WCHAR cand[MAX_PATH * 2];
          int r = _snwprintf(cand, MAX_PATH * 2, L"%ls\\%ls", dir, leaf + 1);
          if (r > 0 && (size_t)r < MAX_PATH * 2 && GetFileAttributesW(cand) != INVALID_FILE_ATTRIBUTES) {
            lstrcpynW(out, cand, (int)cap);
            return 1;
          }
        }
      }
    }
  }
  lstrcpynW(out, self, (int)cap);
  return 1;
}

// The app's links its own (INVAR_OWN: built as the primary desktop app, its schemes that app's): each of its
// schemes opens the root stub launcher (HKCU\Software\Classes\<scheme>\shell\open\command "<launcher>" "%1"),
// said again as it starts (it may have moved, or another taken them)
static void links_claimed(void) {
  if (window_run()) return;
  const WCHAR *own = app_env(L"INVAR_OWN"), *schemes = app_env(L"INVAR_SCHEMES");
  if (!own || wcscmp(own, L"1") != 0 || !schemes || !*schemes) return;
  WCHAR exe[MAX_PATH * 2], command[MAX_PATH * 2 + 16], key[256], label[300];
  if (!launcher_exe_path(exe, MAX_PATH * 2)) return;
  _snwprintf(command, MAX_PATH * 2 + 16, L"\"%ls\" \"%%1\"", exe);
  command[MAX_PATH * 2 + 15] = 0;
  for (const WCHAR *p = schemes; *p;) {
    const WCHAR *e = wcschr(p, L',');
    size_t k = e ? (size_t)(e - p) : wcslen(p);
    if (k > 0 && k < 64) {
      WCHAR scheme[64];
      wcsncpy_s(scheme, 64, p, k);
      HKEY h = NULL;
      _snwprintf(key, 256, L"Software\\Classes\\%ls", scheme);
      if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_SET_VALUE, NULL, &h, NULL) == ERROR_SUCCESS) {
        _snwprintf(label, 300, L"URL:%ls", app_name(L""));
        RegSetValueExW(h, NULL, 0, REG_SZ, (const BYTE *)label, (DWORD)((wcslen(label) + 1) * sizeof(WCHAR)));
        RegSetValueExW(h, L"URL Protocol", 0, REG_SZ, (const BYTE *)L"", sizeof(WCHAR));
        RegCloseKey(h);
      }
      _snwprintf(key, 256, L"Software\\Classes\\%ls\\shell\\open\\command", scheme);
      if (RegCreateKeyExW(HKEY_CURRENT_USER, key, 0, NULL, 0, KEY_SET_VALUE, NULL, &h, NULL) == ERROR_SUCCESS) {
        RegSetValueExW(h, NULL, 0, REG_SZ, (const BYTE *)command, (DWORD)((wcslen(command) + 1) * sizeof(WCHAR)));
        RegCloseKey(h);
      }
    }
    p += k + (e ? 1 : 0);
  }
}

// ---- in front or not ----

static void (*state_cb)(int32_t);
static int state_told = -1;
static unsigned long long windows_told = ~0ull;
void mb_host_set_app_state(void (*f)(int32_t)) { state_cb = f; }
// What the app is told of window `h` of the run (mb_host_windows' 8, tell_state): 1 while it is shown (not hidden,
// minimized, itself or its root (win_hwnd_minimized), nor display/session suspended), | 2 while it is also the
// foreground window (the one the keys go to).
static int win_state_bits(HWND h) {
  return mb_win_state_bits_for(h != NULL, h ? (IsWindowVisible(h) != 0) : 0, h ? win_hwnd_minimized(h) : 0,
                               h ? (GetForegroundWindow() == h) : 0, win_render_suspended());
}
static int win_state_bits_slot(const WinSlot *s) {
  // (one being closed neither shown nor in front, as op 8 says it)
  if (!win_slot_live(s) || s->closing) return 0;
  if (s->is_embedded_texture) {
    return mb_win_state_bits_for(1, s->ext_visible != 0, 0, s->ext_focused != 0, win_render_suspended());
  }
  if (!looked_at_run() && !s->is_embedded_child && s->occluded) return 0;
  return win_state_bits(s->h);
}
static void tray_tip_sync(void);
// (the first closed by its person and put away, the app going on: win_put_away.h, op 8's | 4)
static int first_put_away;
static int first_put_away_told = -1;
static void tell_state(void) {
  int susp = win_render_suspended();
  for (int k = 0; k < MB_WINS; k++) {
    if (win_slots[k].h) {
      mb_views_window_visible(
          k, !susp && (IsWindowVisible(win_slots[k].h) || win_slots[k].showing) && !win_hwnd_minimized(win_slots[k].h) &&
                 (looked_at_run() || win_slots[k].is_embedded_child || !win_slots[k].occluded));
    } else if (win_slots[k].is_embedded_texture) {
      mb_views_window_visible(k, !susp && win_slots[k].ext_visible != 0);
    }
  }
  // (a window shown or hidden, opened or closed: the icon's hover tip held off while one is its menu)
  tray_tip_sync();
  if (!state_cb || !hwnd) return;
  // (shown: any window of the run's, the first put away and another open among them; in front: any of them, a window
  // beside the first among them; each as win_state_bits has it, as op 8 tells it, and which of them is shown or in
  // front kept to tell its change)
  int shown = 0, front = 0;
  unsigned long long each = 0;
  for (int k = 0; k < MB_WINS; k++) {
    if (!win_slot_live(&win_slots[k]) || win_slots[k].is_overlay) continue;
    int b = win_state_bits_slot(&win_slots[k]);
    if (b & 1) shown = 1;
    if (b & 2) front = 1;
    each |= (unsigned long long)b << (2 * k);
  }
  // (| 4: the app goes on with its window not shown, as what comes from outside asks: win_app.c draw_frame)
  int s = (shown ? 1 : 0) | (front ? 2 : 0) | 4;
  // (and as the first is put away or brought back, op 8's | 4: seen shown again by any way, it is out)
  if (first_put_away && win_slot_live(&win_slots[0]) && (win_state_bits_slot(&win_slots[0]) & 1)) first_put_away = 0;
  if (s == state_told && each == windows_told && first_put_away == first_put_away_told) return;
  windows_told = each;
  first_put_away_told = first_put_away;
  int prev = state_told;
  state_told = s;
  if (prev >= 0 && ((!(prev & 1) && (s & 1)) || (!(prev & 2) && (s & 2)))) mb_win_notify_refresh();
  state_cb(s);
}

// ---- display-off / session-lock / system-suspend notifications ----

// Prefer GUID_SESSION_DISPLAY_STATUS (Win8+, tracks the session's own display for both console and RDP) and fall back
// to GUID_CONSOLE_DISPLAY_STATE only if registration fails on older systems.
static const GUID mb_guid_session_display_status = {
    0x2b84c20e, 0xad23, 0x4ddf, {0x93, 0xdb, 0x05, 0xff, 0xbd, 0x7e, 0xfc, 0xa5}};
static const GUID mb_guid_console_display_state = {
    0x6fe69556, 0x704a, 0x47a0, {0x8f, 0x24, 0xc2, 0x8d, 0x93, 0x6f, 0xda, 0x47}};
static HPOWERNOTIFY power_display_notify;
static HMODULE wts_mod;
static int wts_registered;
static HANDLE route_watch;
typedef BOOL(WINAPI *mb_wts_reg_fn)(HWND, DWORD);
typedef BOOL(WINAPI *mb_wts_unreg_fn)(HWND);
typedef BOOL(WINAPI *mb_wts_query_fn)(HANDLE, DWORD, WTS_INFO_CLASS, LPWSTR *, DWORD *);
typedef void(WINAPI *mb_wts_free_fn)(PVOID);

// Returns 1 if WTS reports the current session locked, 0 if unlocked, -1 if unavailable/unknown.
// Note: Host targets Win10+ (GetDpiForWindow requires Win10 1607+), where WTS_SESSIONSTATE_LOCK/UNLOCK are not
// affected by the Win7/Server 2008 R2 inversion documented in WTSINFOEX_LEVEL1_W.
static int win_wts_query_locked(void) {
  if (!wts_mod) return -1;
  mb_wts_query_fn query = (mb_wts_query_fn)GetProcAddress(wts_mod, "WTSQuerySessionInformationW");
  mb_wts_free_fn free_mem = (mb_wts_free_fn)GetProcAddress(wts_mod, "WTSFreeMemory");
  if (!query || !free_mem) return -1;
  LPWSTR buf = NULL;
  DWORD bytes = 0;
  int res = -1;
  if (query(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSSessionInfoEx, &buf, &bytes) && buf) {
    if (bytes >= sizeof(WTSINFOEXW)) {
      const WTSINFOEXW *info = (const WTSINFOEXW *)buf;
      if (info->Level == 1) {
        if (info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_LOCK) res = 1;
        else if (info->Data.WTSInfoExLevel1.SessionFlags == WTS_SESSIONSTATE_UNLOCK) res = 0;
      }
    }
    free_mem(buf);
  }
  return res;
}

// Returns 1 if WTS reports the current session actively connected (WTSActive), 0 if disconnected/down, -1 if unknown.
static int win_wts_query_connected(void) {
  if (!wts_mod) return -1;
  mb_wts_query_fn query = (mb_wts_query_fn)GetProcAddress(wts_mod, "WTSQuerySessionInformationW");
  mb_wts_free_fn free_mem = (mb_wts_free_fn)GetProcAddress(wts_mod, "WTSFreeMemory");
  if (!query || !free_mem) return -1;
  LPWSTR buf = NULL;
  DWORD bytes = 0;
  int res = -1;
  if (query(WTS_CURRENT_SERVER_HANDLE, WTS_CURRENT_SESSION, WTSConnectState, &buf, &bytes) && buf) {
    if (bytes >= sizeof(WTS_CONNECTSTATE_CLASS)) {
      WTS_CONNECTSTATE_CLASS st = *(const WTS_CONNECTSTATE_CLASS *)buf;
      if (st == WTSActive) res = 1;
      else if (st == WTSDisconnected || st == WTSDown) res = 0;
    }
    free_mem(buf);
  }
  return res;
}

static void win_on_suspend_edge(int edge) {
  if (edge == MB_WIN_SUSPEND_ENTERED) {
    // Tell the app first so app_state_taken() runs trim_images_pressure() (releasing decoded GPU textures) before
    // IDXGIDevice3::Trim(), and so its h_request_frame() is cleanly absorbed into deferred_frame below.
    tell_state();
    for (int k = 0; k < MB_WINS; k++) {
      if (!win_slot_live(&win_slots[k])) continue;
      mb_win_defer_frame_on_away(&win_slots[k].want_frame, &win_slots[k].paced_at, &win_slots[k].paced_margin,
                                 &win_slots[k].deferred_frame, mb_render_adaptive_settling(k));
    }
    if (!looked_at_run()) {
      win_note_trimmed(mb_render_trim_all());
    }
    win_occlusion_follow();
  } else if (edge == MB_WIN_SUSPEND_EXITED) {
    int panel_wake = 0;
    for (int k = 0; k < MB_WINS; k++) {
      if (!win_slot_live(&win_slots[k])) continue;
      if (win_slots[k].backdrop_want || win_slots[k].backdrop || win_slots[k].backdrop_rect_on ||
          win_slots[k].corner_radius > 0.0) {
        panel_wake = 1;
      }
      if (win_slots[k].is_embedded_texture) {
        if (win_slots[k].ext_visible && win_slots[k].ext_pw > 0 && win_slots[k].ext_ph > 0)
          mb_win_restore_frame_on_show(&win_slots[k].want_frame, &win_slots[k].deferred_frame, 1);
      } else if (win_slots[k].h && IsWindowVisible(win_slots[k].h) && !IsIconic(win_slots[k].h) &&
                 !win_slots[k].occluded) {
        mb_win_restore_frame_on_show(&win_slots[k].want_frame, &win_slots[k].deferred_frame, 1);
      }
    }
    if (panel_wake) {
      mb_win_panel_backdrop_invalidate_support();
      for (int k = 0; k < MB_WINS; k++) {
        if (win_slot_live(&win_slots[k]) &&
            (win_slots[k].backdrop_want || win_slots[k].backdrop || win_slots[k].backdrop_rect_on ||
             win_slots[k].corner_radius > 0.0)) {
          win_panel_changed(k);
        }
      }
    }
    if (embed_mode) embed_schedule_wake();
    win_occlusion_schedule_check();
    tell_state();
  }
}

static void win_clear_stale_suspend_on_input(void) {
  win_on_suspend_edge(mb_win_suspend_on_input(&win_suspend, win_wts_query_locked(), win_wts_query_connected()));
}

static void win_clear_stale_suspend_on_activate(void) {
  win_on_suspend_edge(mb_win_suspend_on_activate(&win_suspend, win_wts_query_locked(), win_wts_query_connected()));
}

static void life_suspend_start(void) {
  if (!hwnd) return;
  if (!power_display_notify) {
    power_display_notify = RegisterPowerSettingNotification(hwnd, &mb_guid_session_display_status,
                                                            DEVICE_NOTIFY_WINDOW_HANDLE);
    if (!power_display_notify) {
      power_display_notify = RegisterPowerSettingNotification(hwnd, &mb_guid_console_display_state,
                                                              DEVICE_NOTIFY_WINDOW_HANDLE);
    }
  }
  if (!wts_mod) wts_mod = LoadLibraryExW(L"wtsapi32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (wts_mod) {
    mb_wts_reg_fn reg = (mb_wts_reg_fn)GetProcAddress(wts_mod, "WTSRegisterSessionNotification");
    if (reg && !wts_registered && reg(hwnd, NOTIFY_FOR_THIS_SESSION)) wts_registered = 1;
    // Only seed initial session_locked when WTS notifications are registered, so an unlock event is guaranteed.
    if (wts_registered && win_wts_query_locked() == 1) {
      win_suspend.session_locked = 1;
    }
  }
}

static void life_suspend_stop(void) {
  mb_win_occ_stop();
  if (power_display_notify) {
    UnregisterPowerSettingNotification(power_display_notify);
    power_display_notify = NULL;
  }
  if (wts_registered && wts_mod && hwnd) {
    mb_wts_unreg_fn unreg = (mb_wts_unreg_fn)GetProcAddress(wts_mod, "WTSUnRegisterSessionNotification");
    if (unreg) unreg(hwnd);
    wts_registered = 0;
  }
  if (route_watch) {
    CancelMibChangeNotify2(route_watch);
    route_watch = NULL;
  }
}

// ---- light or dark ----

static int sys_dark = -1, drawn_dark = -1;
static void read_dark(void) {
  DWORD v = 1, n = sizeof v;
  sys_dark = RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                          L"AppsUseLightTheme", RRF_RT_REG_DWORD, NULL, &v, &n) == ERROR_SUCCESS && v == 0;
}

// Whether the system is set to dark (@hostapi.system_dark): its apps' mode, read again as it changes
// (WM_SETTINGCHANGE's ImmersiveColorSet)
int32_t mb_host_system_dark(void) {
  if (sys_dark < 0) read_dark();
  return sys_dark;
}

// the title bar as the app is drawn (DWMWA_USE_IMMERSIVE_DARK_MODE: 20, 19 before Windows 10 20H1), each window's of the
// run; follows system dark mode until the app explicitly overrides via `mb_host_set_dark`.
static void title_dark_of(HWND h) {
  if (!h) return;
  BOOL d = (drawn_dark >= 0 ? drawn_dark : mb_host_system_dark()) ? TRUE : FALSE;
  if (FAILED(DwmSetWindowAttribute(h, 20, &d, sizeof d))) DwmSetWindowAttribute(h, 19, &d, sizeof d);
}
static void title_dark(void) {
  for (int k = 0; k < MB_WINS; k++) title_dark_of(win_slots[k].h);
}

// The app drawn dark or light (@hostapi.set_dark): the window's title bar the same.
void mb_host_set_dark(int32_t dark) {
  if ((dark != 0) == drawn_dark) return;
  drawn_dark = dark != 0;
  title_dark();
}

// ---- where its window was left ----

// An app's window opens where it was last left, its size and place and whether it was maximized (the Mac's frame
// autosave, the Windows way): its placement kept in HKCU\Software\<the app's id> as the person leaves it (a move or
// a resize let go, the window put away, the app quitting) and put back before it is first shown, unless no screen
// shows it now. A run that stands for no one looking at it (scripted, driven, recorded, a bench's, one taking pictures
// or told its size) and a window of its own (INVAR_WINDOW) keep the size they are given.
static int place_kept(void) {
  return *app_id() && !window_run() && !script && !shot_dir && !invar_getenv("INVAR_WIN") && !invar_getenv("INVAR_DRIVE") &&
         !invar_getenv("INVAR_DRIVE_B64") && !invar_getenv("INVAR_BENCH") && !invar_getenv("INVAR_RECORD");
}

static void place_key(WCHAR *out, size_t cap) {
  _snwprintf(out, cap, L"Software\\%ls", app_id());
  out[cap - 1] = 0;
}

#include "win_place.h"

static WINDOWPLACEMENT place_last;
static int place_last_set;
static SRWLOCK place_io_lock = SRWLOCK_INIT;
static WINDOWPLACEMENT place_io_pending;
static WCHAR place_io_key[256];
static int place_io_dirty;
static int place_io_running;
static HANDLE place_io_thread;

static DWORD WINAPI place_write_thread(LPVOID unused) {
  (void)unused;
  for (;;) {
    WINDOWPLACEMENT snap;
    WCHAR key[256];
    AcquireSRWLockExclusive(&place_io_lock);
    if (!place_io_dirty) {
      place_io_running = 0;
      ReleaseSRWLockExclusive(&place_io_lock);
      return 0;
    }
    snap = place_io_pending;
    wcscpy_s(key, 256, place_io_key);
    place_io_dirty = 0;
    ReleaseSRWLockExclusive(&place_io_lock);
    RegSetKeyValueW(HKEY_CURRENT_USER, key, L"WindowPlacement", REG_BINARY, &snap, sizeof snap);
  }
}

static void place_keep_mode(int sync) {
  if (!hwnd || !place_kept()) return;
  WINDOWPLACEMENT p;
  int captured = mb_win_place_capture(hwnd, win_slots[0].full_screen, &win_slots[0].saved_place, &p);
  if (captured && (!place_last_set || memcmp(&p, &place_last, sizeof p) != 0)) {
    place_last = p;
    place_last_set = 1;
    WCHAR key[256];
    place_key(key, 256);
    AcquireSRWLockExclusive(&place_io_lock);
    place_io_pending = p;
    wcscpy_s(place_io_key, 256, key);
    place_io_dirty = 1;
    if (!sync && !place_io_running) {
      if (place_io_thread) {
        CloseHandle(place_io_thread);
        place_io_thread = NULL;
      }
      place_io_running = 1;
      HANDLE th = CreateThread(NULL, 0, place_write_thread, NULL, 0, NULL);
      if (th) {
        place_io_thread = th;
      } else {
        place_io_running = 0;
      }
    }
    ReleaseSRWLockExclusive(&place_io_lock);
  }
  if (sync) {
    HANDLE wait_th = NULL;
    WINDOWPLACEMENT snap;
    WCHAR key[256];
    int write_now = 0;
    AcquireSRWLockExclusive(&place_io_lock);
    if (place_io_running && place_io_thread) {
      wait_th = place_io_thread;
    } else if (place_io_dirty) {
      snap = place_io_pending;
      wcscpy_s(key, 256, place_io_key);
      place_io_dirty = 0;
      write_now = 1;
    }
    ReleaseSRWLockExclusive(&place_io_lock);
    if (wait_th) {
      WaitForSingleObject(wait_th, 250);
      AcquireSRWLockExclusive(&place_io_lock);
      if (!place_io_running && place_io_dirty) {
        snap = place_io_pending;
        wcscpy_s(key, 256, place_io_key);
        place_io_dirty = 0;
        write_now = 1;
      }
      ReleaseSRWLockExclusive(&place_io_lock);
    }
    if (write_now)
      RegSetKeyValueW(HKEY_CURRENT_USER, key, L"WindowPlacement", REG_BINARY, &snap, sizeof snap);
  }
}

static void place_keep(void) { place_keep_mode(0); }
static void place_flush_on_quit(void) { place_keep_mode(1); }

// The kept placement put on the window, still hidden: how to show it (SW_SHOW where none was kept).
static int place_put_back_done;  // the first window put back where it was left (else it opens centred)
static int place_put_back(void) {
  if (!hwnd || !place_kept()) return SW_SHOW;
  WINDOWPLACEMENT p;
  DWORD n = sizeof p;
  WCHAR key[256];
  place_key(key, 256);
  if (RegGetValueW(HKEY_CURRENT_USER, key, L"WindowPlacement", RRF_RT_REG_BINARY, NULL, &p, &n) != ERROR_SUCCESS ||
      n != sizeof p || p.length != sizeof p)
    return SW_SHOW;
  if (!mb_win_place_valid_on_screen(&p)) return SW_SHOW;
  place_last = p;
  place_last_set = 1;
  place_put_back_done = 1;
  return mb_win_place_restore(hwnd, &p);
}

// ---- put away, brought back ----

static ULONGLONG put_away_at;  // GetTickCount64's as the window was closed (0: it is out)
static ULONGLONG asleep_at;    // as the PC went to sleep (0: awake)

static int first_hidden_bare;  // a bare run's first hidden as it closed while another was open (put_away)
static void bring_back(void) {
  if (!hwnd) return;
  if (put_away_at || IsIconic(hwnd) || !IsWindowVisible(hwnd)) {
    fprintf(stdout, "win: brought back\n");
    fflush(stdout);
  }
  // (its first showing, hidden as the run made it: minimized or zoomed as the app said before it was made, win_app.c
  // first_said_done; once)
  int first = first_show_cmd;
  first_show_cmd = 0;
  // (hidden with its swap chain trimmed: held till its frame back is presented, as a window beside it is; not its
  // first showing, nor while the app's hold of it before that is still to end: mb_host_window_show)
  if (!first && !(window_held && !window_shown)) win_reshow_hold(&win_slots[0]);
  ShowWindow(hwnd, first ? first : IsIconic(hwnd) ? SW_RESTORE : SW_SHOW);
  if (!mb_win_front_defer_if_held(win_slots[0].held, &win_slots[0].front_on_uncloak)) {
    win_front_top_level(hwnd);
  }
  // (hidden by the app before, mb_host_window_hide, or to the tray: shown again now, as mb_host_window_show has it)
  window_hidden = 0;
  tray_hidden = 0;
  first_put_away = 0;
  if (put_away_at) {
    say_shown(put_away_at);
    put_away_at = 0;
  }
  first_hidden_bare = 0;
  // (the first's frame, whichever window is in place as it is brought back: a window beside it may ask it)
  win_slots[0].occluded = 0;
  win_slots[0].want_frame = 1;
  // (shown: its clicks taken again where it takes them, or through while still held cloaked, held_shown_now)
  win_hit_rects_refresh_slot(&win_slots[0]);
  (void)win_sync_raw_mouse();
  win_occlusion_schedule_check();
  tell_state();
}

static int tray_on;
static int tray_suppressed;
static int tray_close_without_tray_quit;

// the window closed: put away where the program is an app (to its icon in the notification area; minimized where it
// has none there, as Explorer is not running), else the program ends. The windows beside it stay as they are: the
// first only hidden, its window kept (what is posted to it, the run's thread's messages, still comes), all of them
// going only as the program ends. A bare run's (not an app) hidden while a window beside it is open, the run ending as
// the last of them closes (win_app.c win_closed), as the Mac's.
static int put_away(void) {
  if (window_run()) return 0;
  if (!*app_id()) {
    int beside = 0;
    // (a window beside it on the screen: not a tray panel hidden till its icon is clicked)
    for (int k = 1; k < MB_WINS; k++)
      if (win_slots[k].h && !win_slots[k].is_overlay && IsWindowVisible(win_slots[k].h)) beside = 1;
    if (!beside) return 0;
    fprintf(stdout, "win: closed, hidden while a window beside it is open\n");
    fflush(stdout);
    first_hidden_bare = 1;
    ShowWindow(hwnd, SW_HIDE);
    win_rehide_release(&win_slots[0]);
    tell_state();
    return 1;
  }
  place_keep();
  int close_action = mb_tray_close_action(win_can_hide_to_tray(), tray_close_without_tray_quit);
  if (close_action == MB_TRAY_CLOSE_QUIT) {
    fprintf(stdout, "win: closed, quitting (no tray icon, close_without_tray=quit)\n");
    fflush(stdout);
    return 0;
  }
  // (put away either way: set before the window goes, so what its going tells already says it)
  first_put_away = 1;
  if (close_action == MB_TRAY_CLOSE_MINIMIZE) {
    fprintf(stdout, "win: put away, minimized (no notification area)\n");
    fflush(stdout);
    ShowWindow(hwnd, SW_MINIMIZE);
    win_rehide_release(&win_slots[0]);
    tell_state();
    return 1;
  }
  fprintf(stdout, "win: put away, to its icon in the notification area\n");
  fflush(stdout);
  ShowWindow(hwnd, SW_HIDE);
  win_rehide_release(&win_slots[0]);
  if (!put_away_at) put_away_at = GetTickCount64();
  tray_hidden = 1;
  win_apply_ignores_mouse(&win_slots[0]);
  (void)win_sync_raw_mouse();
  tell_state();
  return 1;
}

// ---- once for its person ----

static HANDLE single, window_up;
static int life_single_checked;

// the app's own name for the event set while its one run has its window there
static void window_up_name(WCHAR out[300]) {
  _snwprintf(out, 300, L"Local\\mbui %ls window", app_id());
  out[299] = 0;
}

// Whether a run of the app's has its window there, to hand to: asked without becoming that run.
static int life_window_there(void) {
  WCHAR up[300];
  window_up_name(up);
  return mb_win_window_up(up);
}

// What this one was started with handed to the window of the one that runs (mb_win_single); 0 there is none, or it went
// as it was told (a run that quits).
static int life_hand(void) {
  WCHAR cls[300];
  window_class(cls, 300);
  HWND other = FindWindowW(cls, NULL);
  if (!other) return 0;
  DWORD pid = 0;
  GetWindowThreadProcessId(other, &pid);
  AllowSetForegroundWindow(pid);
  const WCHAR *link = started_with();
  COPYDATASTRUCT cd = {MB_HANDED, link ? (DWORD)(wcslen(link) * sizeof(WCHAR)) : 0, (void *)link};
  DWORD_PTR r = 0;
  if (!SendMessageTimeoutW(other, WM_COPYDATA, 0, (LPARAM)&cd, SMTO_ABORTIFHUNG, 10000, &r) && !IsWindow(other)) return 0;
  fprintf(stdout, "win: the app runs already: handed to it%s\n", link ? " with a link" : "");
  fflush(stdout);
  return 1;
}

// 1: this is the app's one run; else it handed what it was started with to the one that runs (which comes to the
// front), and ends
static int life_single(void) {
  if (life_single_checked) return 1;
  life_single_checked = 1;
  const WCHAR *id = app_id();
  if (!*id || window_run() || single_instance_disabled()) return 1;
  WCHAR name[300], up[300];
  _snwprintf(name, 300, L"Local\\mbui %ls", id);
  name[299] = 0;
  window_up_name(up);
  int is = mb_win_single(name, up, 30000, life_hand, &single, &window_up);
  // (one that runs but has no window after all that: still not a second one on its files)
  if (is < 0) {
    fprintf(stdout, "win: the app runs already, with no window to hand to\n");
    fflush(stdout);
  }
  return is > 0;
}

// the app's identity the process's (its taskbar button, its notifications, the shortcut pinned for it)
static void life_identity(void) {
  if (*app_id()) SetCurrentProcessExplicitAppUserModelID(app_id());
}

// ---- its log files (win_logs.h) ----

double mb_host_cpu_ms(void);

// (on the window's thread, between its frames: what shows how much the record holds follows it)
static volatile LONG life_perf_telling;
static void life_perf_told(void *unused) {
  (void)unused;
  InterlockedExchange(&life_perf_telling, 0);
  told_between(MB_OUTSIDE_PERF, 0);
}

// The record grown, told once for all the writes before it is delivered.
static void life_perf_written(void) {
  if (hwnd && !InterlockedExchange(&life_perf_telling, 1)) mb_app_call(life_perf_told, NULL);
}

// Each few seconds, whatever the window's thread is doing (the writer's thread): a line for the record of what the
// process takes; and, record or none, the window no longer answering and answering again (the system's own test: its
// messages unread for 5 s), with the UI thread's call stacks sampled when it hangs so a freeze leaves its frames in
// the log without anyone having caught it live.
static void life_logs_tick(void) {
  static double cpu_was = -1;
  static ULONGLONG at_was, hung_at;
  static int hung_ticks;
  double cpu = mb_host_cpu_ms();
  ULONGLONG at = GetTickCount64();
  double share = cpu_was >= 0 && at > at_was ? (cpu - cpu_was) * 100.0 / (double)(at - at_was) : 0;
  cpu_was = cpu;
  at_was = at;
  HWND h = hwnd;
  int hung = h && IsHungAppWindow(h);
  char line[160];
  int n = 0;
  if (hung && !hung_at) {
    hung_at = at;
    hung_ticks = 1;
    n = snprintf(line, sizeof line, "win: the window is not answering: cpu=%.0f%% mem=%.0fMB", share, mb_host_mem_bytes() / 1048576.0);
  } else if (hung && hung_at) {
    hung_ticks++;
  } else if (!hung && hung_at) {
    n = snprintf(line, sizeof line, "win: the window answers again, %.0f s on", (double)(at - hung_at) / 1000.0);
    hung_at = 0;
    hung_ticks = 0;
  }
  if (n > 0) logs_line(LOGS_LOG, line, (size_t)n);
  if (hung && (hung_ticks == 1 || hung_ticks == 2)) {
    DWORD tid = GetWindowThreadProcessId(h, NULL);
    if (tid) {
      char stack_line[2048];
      if (hung_ticks == 1) {
        int hn = win_stack_header(tid, stack_line, sizeof stack_line);
        if (hn > 0) logs_line(LOGS_LOG, stack_line, (size_t)hn);
        win_stack_refresh();
        for (int s = 1; s <= 3; s++) {
          if (s > 1) Sleep(50);
          int sn = win_stack_sample(tid, s, stack_line, sizeof stack_line);
          if (sn > 0) logs_line(LOGS_LOG, stack_line, (size_t)sn);
        }
      } else {
        int sn = win_stack_sample(tid, 4, stack_line, sizeof stack_line);
        if (sn > 0) logs_line(LOGS_LOG, stack_line, (size_t)sn);
      }
    }
  }
  if (logs_perf_on) {
    n = snprintf(line, sizeof line, "win: cpu=%.0f%% mem=%.0fMB hung=%d", share, mb_host_mem_bytes() / 1048576.0, hung);
    logs_line(LOGS_PERF, line, (size_t)n);
  }
}

// <the app's data folder>\logs (data_root: %LOCALAPPDATA%\<the app's id> unless INVAR_DATA_DIR says another), for a
// program that is an app (a demo has none, and keeps nothing); what became of INVAR_DATA_DIR said first, in it too.
static void life_logs(void) {
  const char *note = data_said_note();
  if (note) {
    fprintf(stdout, "%s\n", note);
    fflush(stdout);
  }
  if (!*app_id()) {
    logs_disable();
    return;
  }
  const WCHAR *root = data_root();
  if (!*root) {
    logs_disable();
    return;
  }
  WCHAR dir[MAX_PATH * 2];
  _snwprintf(dir, MAX_PATH * 2, L"%ls\\logs", root);
  dir[MAX_PATH * 2 - 1] = 0;
  logs_begin(dir, life_logs_tick, life_perf_written);
  if (note) logs_line(LOGS_LOG, note, strlen(note));
}

static int life_started;

// Started by a run of the app's that is quitting to be run again (@hostapi.relaunch, relaunch below): INVAR_RELAUNCH_WAIT
// its process, as a handle it handed this one alone (life_begin, first). Waited for before anything of the app's is taken (its
// single-instance mutex, its tray icon, its hot keys, its files), so this run never finds it still holding them:
// the handle is signalled once that process is gone and all it held let go. Up to 5 s: the one quitting ends itself
// 2 s after it begins to (win_quit.h's failsafe), and its window's thread may take a moment to come to its quit; past
// that this run goes on as any start does: a single-instance app's hands what it was started with to the one still
// there and ends (life_single: never two running the app's code; the one there may be quitting), one that is not
// single-instance runs beside it. While it waits this process is in the process table beside the one it waits for,
// running none of the app's code (DESKTOP.md). The variable is anyone's to set: what it names is waited for only
// where it is a process's handle, not this one's.
static void relaunch_wait(void) {
  WCHAR v[40];
  DWORD n = GetEnvironmentVariableW(L"INVAR_RELAUNCH_WAIT", v, 40);
  SetEnvironmentVariableW(L"INVAR_RELAUNCH_WAIT", NULL);
  if (!n || n >= 40) return;
  HANDLE h = (HANDLE)(uintptr_t)wcstoull(v, NULL, 16);
  DWORD pid = h ? GetProcessId(h) : 0;
  if (!pid || pid == GetCurrentProcessId()) {
    fprintf(stdout, "win: relaunch: no process to wait for (%ls)\n", v);
    fflush(stdout);
    return;
  }
  DWORD w = WaitForSingleObject(h, 5000);
  CloseHandle(h);
  fprintf(stdout, "win: relaunch: the run before (%lu) %s\n", (unsigned long)pid,
          w == WAIT_OBJECT_0 ? "gone" : "still there after 5 s: going on");
  fflush(stdout);
}

static int update_start_wait(void);  // win_update.h

static void life_ensure_started(void) {
  if (life_started) return;
  life_started = 1;
  // (before the one run is taken: an update being put in place starts its own, which must have it)
  if (update_start_wait()) {
    fflush(stdout);
    ExitProcess(0);
  }
  if (!life_single()) {
    fflush(stdout);
    ExitProcess(0);
  }
  life_identity();
  life_logs();
}

// Whether this code is loaded inside an embedded DLL rather than the host EXE.
static int win_is_embedded_dll(void) {
  HMODULE self_mod = NULL;
  return GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                                GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)&win_is_embedded_dll, &self_mod) &&
         self_mod && self_mod != GetModuleHandleW(NULL);
}

// As the program starts, before main (the C runtime's initializers, .CRT$XCU): its console, and unless
// INVAR_SINGLE_INSTANCE=gui defers GUI lifecycle to mb_host_run(), its single-instance handover, identity, and logs.
static void __cdecl life_begin(void) {
  // Never run process-wide console/single-instance/AUMID/log-thread bootstrap
  // when loaded as an embedded DLL inside a host process (e.g. Chromium) —
  // doing so under DllMain's loader lock can deadlock or fastfail, and must
  // never ExitProcess or overwrite the host's AppUserModelID.
  if (win_is_embedded_dll()) {
    logs_disable();
    return;
  }
  // (before anything of the app's runs, deferred single-instance or not: its main's workers too would meet the run
  // before still there. A C runtime initializer of the program's own, run by mainCRTStartup after the loader is done,
  // not under its lock as a DLL's DllMain is (a DLL returned above): waiting here, up to 5 s, holds nothing else.)
  relaunch_wait();
  life_console();
  if (!single_instance_deferred()) life_ensure_started();
}
// (named outside the file and asked for by the link: nothing refers to it, and an optimizer would drop it)
#pragma section(".CRT$XCU", read)
__declspec(allocate(".CRT$XCU")) void(__cdecl *mb_win_life_begins)(void) = life_begin;
#pragma comment(linker, "/include:mb_win_life_begins")

// ---- windows of its own ----

static VOID CALLBACK window_opener_ended(PVOID data, BOOLEAN timed) {
  (void)data;
  (void)timed;
  if (win_is_embedded_dll()) return;
  TerminateProcess(GetCurrentProcess(), 0);
}

// A window of the app's own ends with the run that opened it, however that ends (a window run by hand, with no
// INVAR_WINDOW_OF, is its own). Its opener gone before this looked: at once.
static void window_ends_with_opener(void) {
  const WCHAR *of = invar_wgetenv(L"INVAR_WINDOW_OF");
  DWORD pid = of ? wcstoul(of, NULL, 10) : 0;
  if (!pid) return;
  HANDLE opener = OpenProcess(SYNCHRONIZE, FALSE, pid);
  if (!opener) {
    if (GetLastError() == ERROR_INVALID_PARAMETER) ExitProcess(0);
    return;
  }
  HANDLE wait;
  if (!RegisterWaitForSingleObject(&wait, opener, window_opener_ended, NULL, INFINITE, WT_EXECUTEONLYONCE)) CloseHandle(opener);
}

// Another window of the app's (@hostapi.window_open): the program run again, its environment this one's with
// INVAR_WINDOW=<what>; a run of its own beside this one (window_run), ending as its window closes or as this run ends
// (INVAR_WINDOW_OF, this run's pid: window_ends_with_opener).
typedef struct WindowOpened {
  WCHAR *what;
  HANDLE process;
  DWORD pid;
  struct WindowOpened *next;
} WindowOpened;
static WindowOpened *windows_opened;  // what each was started for, the last for each

static WindowOpened **window_opened_at(const WCHAR *what, int n) {
  WindowOpened **at = &windows_opened;
  for (; *at; at = &(*at)->next) {
    if ((int)wcslen((*at)->what) == n && !wmemcmp((*at)->what, what, n)) return at;
  }
  return at;
}

static void window_opened_drop(WindowOpened **at) {
  WindowOpened *w = *at;
  *at = w->next;
  CloseHandle(w->process);
  free(w->what);
  free(w);
}

// (the windows of this run, beside its first: win_app.c mb_host_windows; a window of the app's own is another run of it
// where the app says so, or where it is one itself: INVAR_WINDOW)
int32_t mb_host_window_opens(void) { return 1; }
int32_t mb_host_window_open(moonbit_string_t what) {
  int wn = Moonbit_array_length(what);
  if (wn <= 0) return 0;
  WCHAR exe[MAX_PATH * 2];
  DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH * 2);
  if (!n || n >= MAX_PATH * 2) return 0;
  // this one's environment, its own INVAR_WINDOW left out, then the new one's (each NAME=VALUE ended by a NUL, all by
  // another)
  WCHAR *env = GetEnvironmentStringsW();
  if (!env) return 0;
  size_t have = 0;
  for (const WCHAR *e = env; *e; e += wcslen(e) + 1) have += wcslen(e) + 1;
  WCHAR *block = (WCHAR *)calloc(have + (size_t)wn + 64, sizeof(WCHAR));
  if (!block) {
    FreeEnvironmentStringsW(env);
    return 0;
  }
  WCHAR *at = block;
  for (const WCHAR *e = env; *e; e += wcslen(e) + 1) {
    if (!_wcsnicmp(e, L"INVAR_WINDOW=", 13)) continue;
    size_t len = wcslen(e);
    memcpy(at, e, (len + 1) * sizeof(WCHAR));
    at += len + 1;
  }
  FreeEnvironmentStringsW(env);
  memcpy(at, L"INVAR_WINDOW=", 13 * sizeof(WCHAR));
  at += 13;
  memcpy(at, what, (size_t)wn * sizeof(WCHAR));
  at += wn;
  *at++ = 0;
  at += _snwprintf(at, 40, L"INVAR_WINDOW_OF=%lu", GetCurrentProcessId()) + 1;
  *at = 0;
  WCHAR command[MAX_PATH * 2 + 4];
  _snwprintf(command, MAX_PATH * 2 + 4, L"\"%ls\"", exe);
  command[MAX_PATH * 2 + 3] = 0;
  STARTUPINFOW si = {sizeof si};
  PROCESS_INFORMATION pi = {0};
  BOOL ok = CreateProcessW(exe, command, NULL, NULL, FALSE, CREATE_UNICODE_ENVIRONMENT, block, NULL, &si, &pi);
  free(block);
  if (!ok) {
    fprintf(stdout, "win: no window of its own (CreateProcess: %lu)\n", GetLastError());
    fflush(stdout);
    return 0;
  }
  // (its window to the front once it is there: it may take the foreground from this one)
  AllowSetForegroundWindow(pi.dwProcessId);
  CloseHandle(pi.hThread);
  WindowOpened **before = window_opened_at((const WCHAR *)what, wn);
  if (*before) window_opened_drop(before);
  WindowOpened *w = (WindowOpened *)calloc(1, sizeof *w);
  WCHAR *words = (WCHAR *)calloc((size_t)wn + 1, sizeof(WCHAR));
  if (!w || !words) {
    free(w);
    free(words);
    CloseHandle(pi.hProcess);
    return 1;
  }
  memcpy(words, what, (size_t)wn * sizeof(WCHAR));
  *w = (WindowOpened){words, pi.hProcess, pi.dwProcessId, windows_opened};
  windows_opened = w;
  return 1;
}

// its top-level window, of the run asked for (a tool window of its own has an owner)
typedef struct {
  DWORD pid;
  HWND found;
} WindowOfRun;
static BOOL CALLBACK window_of_run(HWND h, LPARAM find) {
  WindowOfRun *of = (WindowOfRun *)find;
  DWORD pid = 0;
  GetWindowThreadProcessId(h, &pid);
  if (pid != of->pid || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
  of->found = h;
  return FALSE;
}

// The window opened for `what` to the front, while it runs (@hostapi.window_front). (Not there yet, as it starts: it
// takes the foreground itself, AllowSetForegroundWindow above.)
int32_t mb_host_window_front(moonbit_string_t what) {
  int wn = Moonbit_array_length(what);
  WindowOpened **at = window_opened_at((const WCHAR *)what, wn);
  if (!*at) return 0;
  if (WaitForSingleObject((*at)->process, 0) != WAIT_TIMEOUT) {
    window_opened_drop(at);
    return 0;
  }
  WindowOfRun of = {(*at)->pid, NULL};
  EnumWindows(window_of_run, (LPARAM)&of);
  if (of.found) {
    if (IsIconic(of.found)) ShowWindow(of.found, SW_RESTORE);
    AllowSetForegroundWindow(of.pid);
    SetForegroundWindow(of.found);
    notice_front_seq++;
  }
  return 1;
}

// what the app started again handed over: the window to the front, its link to the app
static LRESULT life_handed(const COPYDATASTRUCT *cd) {
  if (!mb_win_handover_of(cd)) return FALSE;
  bring_back();
  int n = (int)(cd->cbData / sizeof(WCHAR));
  if (n > 0) {
    WCHAR *s = (WCHAR *)calloc((size_t)n + 1, sizeof(WCHAR));
    if (s) {
      memcpy(s, cd->lpData, (size_t)n * sizeof(WCHAR));
      if (app_link(s)) say_link(s, n);
      free(s);
    }
  }
  return TRUE;
}

// ---- the notification area's icon, and its menu ----

static NOTIFYICONDATAW tray;
// The icon's hover tip: the app's words (`"tooltip"` of its "role": "tray" menu, "" none: the app's name), whether its
// native menu is up now, and whether the tip is held off as the icon was last told (-1 not told yet).
static WCHAR tray_tip_said[128];
static int tray_menu_tracking;
static int tray_tip_held_told = -1;
static UINT taskbar_created;  // Explorer started again: the icon is put there again
static const WCHAR *window_title = L"";

// the menu's items, as the app gave them (its "tray" menu): their words ({app} the app's name), their role ("show",
// "quit"), or the action said back to the app (`menu`)
#define TRAY_MOST 16
static struct {
  WCHAR *title;
  char role[16];
  char *action;
  UINT menu_flags;
} tray_items[TRAY_MOST];
static int tray_n;
static int tray_left_event;
// (`"right": "event"` beside it: the icon's context menu is the app's too, said as a click; else `items` pop)
static int tray_right_event;
static HMONITOR tray_last_mon;
static double tray_last_scale;

typedef HRESULT(WINAPI *mb_get_dpi_for_monitor_fn)(HMONITOR, int, UINT *, UINT *);
static double monitor_scale(HMONITOR mon) {
  static mb_get_dpi_for_monitor_fn fn;
  static int loaded;
  if (!loaded) {
    loaded = 1;
    HMODULE m = LoadLibraryW(L"shcore.dll");
    if (m) fn = (mb_get_dpi_for_monitor_fn)GetProcAddress(m, "GetDpiForMonitor");
  }
  UINT dx = 0, dy = 0;
  if (mon && fn && SUCCEEDED(fn(mon, 0, &dx, &dy)) && dx > 0) return dx / 96.0;
  UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96;
  return dpi > 0 ? dpi / 96.0 : 1.0;
}

// the program's own icon (its resource 1) at the size asked for, the system's default where it has none
static HICON own_icon(int size) {
  HICON i = (HICON)LoadImageW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(1), IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
  return i ? i : LoadIcon(NULL, IDI_APPLICATION);
}

// Whether a window of the app's is shown now as the icon's menu (its role "tray_menu"; seen as tell_state judges it:
// tray_hide.h mb_tray_menu_window_shown).
static int tray_menu_shown(void) {
  for (int k = 1; k < MB_WINS; k++) {
    const WinSlot *s = &win_slots[k];
    if (!s->h || !s->tray_menu) continue;
    if (mb_tray_menu_window_shown(1, s->closing, s->hidden_by_app, IsWindowVisible(s->h) != 0, IsIconic(s->h) != 0))
      return 1;
  }
  return 0;
}

// The tip's words and whether the system shows it, as `held` has it: held, NIF_SHOWTIP off (NOTIFYICON_VERSION_4 then
// shows no standard tip) and the words emptied (one up already has none to show and goes); else the app's words (or
// its name) shown as the pointer rests on the icon.
static void tray_tip_put(int held) {
  WCHAR name[128];
  lstrcpynW(name, app_name(window_title), 128);
  const WCHAR *words = tray_tip_said[0] ? tray_tip_said : name;
  lstrcpynW(tray.szTip, held ? L"" : words, (int)(sizeof tray.szTip / sizeof tray.szTip[0]));
  tray.uFlags = (tray.uFlags & ~(UINT)NIF_SHOWTIP) | NIF_TIP | (held ? 0 : NIF_SHOWTIP);
}

static void tray_put_ex(int force) {
  if (tray_suppressed || (!force && !*app_id()) || window_run() || !hwnd) return;
  memset(&tray, 0, sizeof tray);
  tray.cbSize = sizeof tray;
  tray.hWnd = hwnd;
  tray.uID = 1;
  tray.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
  tray.uCallbackMessage = WM_MB_TRAY;
  UINT dpi = GetDpiForWindow(hwnd);
  tray.hIcon = own_icon(GetSystemMetricsForDpi(SM_CXSMICON, dpi ? dpi : 96));
  int held = mb_tray_tip_held(tray_menu_tracking, tray_menu_shown());
  tray_tip_put(held);
  tray_tip_held_told = held;
  tray_on = Shell_NotifyIconW(NIM_ADD, &tray);
  if (tray_on) {
    tray.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &tray);
  }
}

// The app's tip words (`said`, UTF-8) kept as the icon is to show them: each {app} the app's name, cut at a
// character's end where longer than szTip holds (tray_hide.h mb_tray_tip_put_words; a pair of UTF-16 halves never cut).
// 1 where they changed.
static int tray_tip_take(const char *said) {
  char name[256], words[512];
  if (!WideCharToMultiByte(CP_UTF8, 0, app_name(window_title), -1, name, (int)sizeof name, NULL, NULL)) name[0] = 0;
  mb_tray_tip_put_words(words, sizeof words, said, name);
  WCHAR w[128] = {0};
  int n = MultiByteToWideChar(CP_UTF8, 0, words, -1, NULL, 0);
  WCHAR *all = n > 0 ? (WCHAR *)calloc((size_t)n, sizeof(WCHAR)) : NULL;
  if (all && MultiByteToWideChar(CP_UTF8, 0, words, -1, all, n)) {
    size_t len = wcslen(all);
    if (len > 127) {
      len = 127;
      if (IS_HIGH_SURROGATE(all[len - 1])) len--;
    }
    memcpy(w, all, len * sizeof(WCHAR));
    w[len] = 0;
  }
  free(all);
  if (!wcscmp(w, tray_tip_said)) return 0;
  memcpy(tray_tip_said, w, sizeof w);
  return 1;
}

// The icon's hover tip as it is to be now (tray_tip_put), told the icon where that changed (`force`: told again, its
// words changed).
static void tray_tip_sync_ex(int force) {
  if (!tray_on) return;
  int held = mb_tray_tip_held(tray_menu_tracking, tray_menu_shown());
  if (!force && held == tray_tip_held_told) return;
  tray_tip_put(held);
  // (as told only where the icon took it: one that failed is tried again as the state is next looked at)
  tray_tip_held_told = Shell_NotifyIconW(NIM_MODIFY, &tray) ? held : -1;
}
static void tray_tip_sync(void) { tray_tip_sync_ex(0); }

// Whether the first window can go to the icon in the notification area: the icon is there (put again once where it
// went, Explorer's restart missed), in the run of the app's own (not a window run of its own).
static int win_can_hide_to_tray(void) {
  if (window_run() || !hwnd || tray_suppressed) return 0;
  if (!tray_on && mb_tray_should_readd(*app_id() != 0, tray_left_event, tray_suppressed)) {
    tray_put_ex(tray_left_event);
  }
  return tray_on != 0;
}

// The first window minimized while the app hides to the tray (@hostapi.set_hide_to_tray): hidden to its icon instead,
// off the taskbar, its placement kept (1); else 0, minimized as before.
static int win_minimize_to_tray(void) {
  if (!hwnd || !mb_tray_minimize_to_tray(hide_to_tray_enabled, hide_to_tray_enabled && win_can_hide_to_tray(), 1))
    return 0;
  fprintf(stdout, "win: minimized, to its icon in the notification area\n");
  fflush(stdout);
  place_keep();
  mb_host_window_hide();
  return 1;
}

// Whether the first window minimized goes to the icon in the notification area (@hostapi.set_hide_to_tray): turned on,
// one already minimized goes to it now (off the taskbar); turned off, one in the tray stays there till its icon (or the
// app) brings it back, only minimizing from then on being as before.
void mb_host_set_hide_to_tray(int32_t enabled) {
  hide_to_tray_enabled = enabled ? 1 : 0;
  if (!enabled || !hwnd) return;
  if (IsIconic(hwnd) && IsWindowVisible(hwnd) && win_can_hide_to_tray()) mb_host_window_hide();
}

static void tray_gone(void) {
  if (tray_on) Shell_NotifyIconW(NIM_DELETE, &tray);
  tray_on = 0;
}

static void update_on_quit(void);
static void hotkeys_clear_all(void);

static volatile LONG win_quitting_flag = 0;
enum { MB_BEFORE_QUIT_TIMER_ID = 902 };
static MbWinBeforeQuitState win_before_quit_state = {0, 0};
static uint32_t win_before_quit_timeout_ms = 30000u;

static void win_before_quit_arm_timer(uint32_t timeout_ms) {
  if (hwnd) SetTimer(hwnd, MB_BEFORE_QUIT_TIMER_ID, (UINT)timeout_ms, NULL);
}

static void win_before_quit_cancel_timer(void) {
  if (hwnd) KillTimer(hwnd, MB_BEFORE_QUIT_TIMER_ID);
}

static int win_request_quit(void) {
  MbWinBeforeQuitHooks bq_hooks = {
      .before_quit_cb = before_quit_cb,
      .arm_fallback_timer = win_before_quit_arm_timer,
      .cancel_fallback_timer = win_before_quit_cancel_timer,
  };
  return mb_win_before_quit_request(
      &win_before_quit_state, &win_quitting_flag, win_before_quit_timeout_ms, &bq_hooks);
}

static DWORD WINAPI win_quit_failsafe_thread(LPVOID param) {
  uint32_t code = (uint32_t)(uintptr_t)param;
  Sleep(2000);
  TerminateProcess(GetCurrentProcess(), (UINT)code);
  return 0;
}

static void win_quit_arm_failsafe(uint32_t code) {
  HANDLE t = CreateThread(NULL, 0, win_quit_failsafe_thread, (LPVOID)(uintptr_t)code, 0, NULL);
  if (t) CloseHandle(t);
}

static void win_quit_hide_windows(void) {
  win_unhook_fg_event_hook();
  for (int k = 0; k < MB_WINS; k++) {
    HWND h = win_slots[k].h;
    if (h && IsWindowVisible(h)) ShowWindow(h, SW_HIDE);
  }
  if (hwnd && IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_HIDE);
}

static void win_quit_secret_off(void) { secret_off(1); }

static void win_quit_flush_stdio(void) { fflush(NULL); }

static void win_quit_terminate(uint32_t code) { TerminateProcess(GetCurrentProcess(), (UINT)code); }

static void win_quit_keep(void) {
  place_flush_on_quit();
  roles_on_quit();
}

static void win_quit_clean(int32_t code) {
  MbWinBeforeQuitHooks bq_hooks = {
      .before_quit_cb = before_quit_cb,
      .arm_fallback_timer = win_before_quit_arm_timer,
      .cancel_fallback_timer = win_before_quit_cancel_timer,
  };
  mb_win_before_quit_cancel(&win_before_quit_state, &bq_hooks);
  MbWinQuitHooks hooks = {
      .embed_mode = embed_mode,
      .is_embedded_dll = win_is_embedded_dll(),
      .arm_failsafe = win_quit_arm_failsafe,
      .place_keep = win_quit_keep,
      .hide_windows = win_quit_hide_windows,
      .tray_gone = tray_gone,
      .hotkeys_clear_all = hotkeys_clear_all,
      .life_suspend_stop = life_suspend_stop,
      .secret_off = win_quit_secret_off,
      .update_on_quit = update_on_quit,
      .logs_end = logs_end,
      .flush_stdio = win_quit_flush_stdio,
      .terminate_process = win_quit_terminate,
  };
  mb_win_quit_run(&win_quitting_flag, code, &hooks);
}

// the app quits: its icon taken from the notification area first (else it lingers there until pointed at)
static void quit(void) {
  if (!win_request_quit()) return;
  win_quit_clean(0);
}

// The app run again (@hostapi.relaunch: window op 14), on the window's thread. What it does as relaunch_argv.h's
// mb_relaunch_plan says for this run (embedded or a DLL in another program, a window beside the first, quitting
// (win_quitting_flag), asked already, an update's installer started to run the app again (update_runs_again), its
// program's path had, its window there). The new process started now with this one's program, environment and command
// line but for the link it was started with (started_with: that one alone, the first argument of the app's schemes,
// left out; any other kept as it is), handed this process (its handle and its standard handles the only ones it
// inherits, nothing else of this one's held past it) to wait for before it takes anything of the app's (relaunch_wait,
// the handle's number in its environment block alone: this process's own environment never written, so nothing it
// starts meanwhile takes it); then this one quits as an update's installer has it quit (WM_MB_QUIT: whatever its
// windows' close does, put away to the tray or not). 1: under way (or the installer does it); 0: nothing done.
static volatile LONG relaunch_asked;
// Whether this run is on its way out (from any thread): quitting, its quit put off while the app saves, or run again by
// `relaunch`. An update not handed over yet is not then (win_update.h).
static int win_leaving(void) {
  return InterlockedCompareExchange(&win_quitting_flag, 0, 0) != 0 ||
         InterlockedCompareExchange(&relaunch_asked, 0, 0) != 0 ||
         *(volatile int *)&win_before_quit_state.deferred || *(volatile int *)&win_before_quit_state.in_callback;
}
static int update_runs_again(void);  // win_update.h: an installer started to run the app again as this one quits
static int relaunch(void) {
  WCHAR exe[MAX_PATH * 2];
  DWORD en = GetModuleFileNameW(NULL, exe, MAX_PATH * 2);
  int plan = mb_relaunch_plan(embed_mode || win_is_embedded_dll(), window_run(),
                              InterlockedCompareExchange(&win_quitting_flag, 0, 0) != 0,
                              InterlockedCompareExchange(&relaunch_asked, 0, 0) != 0, update_runs_again(),
                              en && en < MAX_PATH * 2 && hwnd);
  if (plan == MB_RELAUNCH_BY_UPDATE) InterlockedExchange(&relaunch_asked, 1);
  if (plan != MB_RELAUNCH_SPAWN) return plan == MB_RELAUNCH_BY_UPDATE;
  // (said before the new process is started, not after: no update is handed over meanwhile to open the app too)
  InterlockedExchange(&relaunch_asked, 1);
  // (the link's place among the arguments, as started_with found it: the first of the app's schemes)
  int drop = 0, argc = 0;
  WCHAR **argv = CommandLineToArgvW(GetCommandLineW(), &argc);
  for (int i = 1; argv && i < argc && !drop; i++)
    if (app_link(argv[i])) drop = i;
  if (argv) LocalFree(argv);
  const WCHAR *line = GetCommandLineW();
  size_t cap = wcslen(line) + 1;
  WCHAR *cmd = (WCHAR *)malloc(cap * sizeof(WCHAR));
  if (!cmd || mb_win_cmdline_drop(line, drop, cmd, cap) == (size_t)-1) {
    free(cmd);
    InterlockedExchange(&relaunch_asked, 0);
    return 0;
  }
  HANDLE self = NULL;
  if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &self,
                       SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, TRUE, 0)) {
    free(cmd);
    InterlockedExchange(&relaunch_asked, 0);
    return 0;
  }
  // (this one's environment, with the handle's number said in it for that process alone)
  WCHAR *envs = GetEnvironmentStringsW();
  size_t have = 0;
  for (const WCHAR *e = envs; e && *e; e += wcslen(e) + 1) have += wcslen(e) + 1;
  WCHAR *block = envs ? (WCHAR *)calloc(have + 64, sizeof(WCHAR)) : NULL;
  if (block) {
    WCHAR *at = block;
    for (const WCHAR *e = envs; *e; e += wcslen(e) + 1) {
      if (!_wcsnicmp(e, L"INVAR_RELAUNCH_WAIT=", 20)) continue;
      size_t len = wcslen(e);
      memcpy(at, e, (len + 1) * sizeof(WCHAR));
      at += len + 1;
    }
    at += _snwprintf(at, 60, L"INVAR_RELAUNCH_WAIT=%llx", (unsigned long long)(uintptr_t)self) + 1;
    *at = 0;
  }
  if (envs) FreeEnvironmentStringsW(envs);
  // (and its standard handles where it has them, as the Mac's and Linux's new process has them: what it writes goes
  // where this one's went; made inheritable for it alone, as they were again after)
  HANDLE inherit[4] = {self, NULL, NULL, NULL}, std3[3];
  DWORD was_flags[3] = {0, 0, 0};
  int marked[3] = {0, 0, 0}, hn = 1;
  std3[0] = GetStdHandle(STD_INPUT_HANDLE), std3[1] = GetStdHandle(STD_OUTPUT_HANDLE),
  std3[2] = GetStdHandle(STD_ERROR_HANDLE);
  for (int i = 0; i < 3; i++) {
    HANDLE h = std3[i];
    int seen = 0;
    for (int j = 0; j < hn; j++) seen |= inherit[j] == h;
    if (!h || h == INVALID_HANDLE_VALUE) {
      std3[i] = NULL;
      continue;
    }
    if (seen) continue;
    if (GetHandleInformation(h, &was_flags[i]) && SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT)) {
      marked[i] = 1;
      inherit[hn++] = h;
    } else {
      std3[i] = NULL;
    }
  }
  SIZE_T an = 0;
  InitializeProcThreadAttributeList(NULL, 1, 0, &an);
  LPPROC_THREAD_ATTRIBUTE_LIST al = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(an);
  int listed = block && al && InitializeProcThreadAttributeList(al, 1, 0, &an);
  if (listed &&
      !UpdateProcThreadAttribute(al, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit, hn * sizeof(HANDLE), NULL, NULL)) {
    DeleteProcThreadAttributeList(al);
    listed = 0;
  }
  BOOL ok = FALSE;
  DWORD err = 0;
  PROCESS_INFORMATION pi;
  memset(&pi, 0, sizeof pi);
  if (listed) {
    STARTUPINFOEXW si;
    memset(&si, 0, sizeof si);
    si.StartupInfo.cb = sizeof si;
    si.lpAttributeList = al;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = std3[0];
    si.StartupInfo.hStdOutput = std3[1];
    si.StartupInfo.hStdError = std3[2];
    ok = CreateProcessW(exe, cmd, NULL, NULL, TRUE, EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT, block,
                        NULL, &si.StartupInfo, &pi);
    err = ok ? 0 : GetLastError();
    DeleteProcThreadAttributeList(al);
  } else {
    err = GetLastError();
  }
  for (int i = 0; i < 3; i++)
    if (marked[i]) SetHandleInformation(std3[i], HANDLE_FLAG_INHERIT, was_flags[i] & HANDLE_FLAG_INHERIT);
  free(al);
  free(block);
  CloseHandle(self);
  free(cmd);
  if (!ok) {
    fprintf(stdout, "win: relaunch: not started (%lu)\n", (unsigned long)err);
    fflush(stdout);
    InterlockedExchange(&relaunch_asked, 0);
    return 0;
  }
  CloseHandle(pi.hThread);
  CloseHandle(pi.hProcess);
  fprintf(stdout, "win: relaunch: %lu started, this one quits\n", (unsigned long)pi.dwProcessId);
  fflush(stdout);
  post_app(WM_MB_QUIT, 0, 0);
  return 1;
}

// `in`'s words with {app} the app's name, as UTF-16
static WCHAR *tray_words(const char *in) {
  int n = MultiByteToWideChar(CP_UTF8, 0, in, -1, NULL, 0);
  WCHAR *w = (WCHAR *)calloc((size_t)n + 1, sizeof(WCHAR));
  if (!w) return NULL;
  MultiByteToWideChar(CP_UTF8, 0, in, -1, w, n);
  WCHAR *at = wcsstr(w, L"{app}");
  if (!at) return w;
  const WCHAR *name = app_name(window_title);
  size_t len = wcslen(w) - 5 + wcslen(name) + 1;
  WCHAR *out = (WCHAR *)calloc(len, sizeof(WCHAR));
  if (!out) return w;
  wcsncpy_s(out, len, w, (size_t)(at - w));
  wcscat_s(out, len, name);
  wcscat_s(out, len, at + 5);
  free(w);
  return out;
}

// Lightweight tray updates and placement (@hostapi.tray_update, @hostapi.tray_place): macOS only.
int32_t mb_host_tray_update(const char *json, int64_t len) { (void)json; (void)len; return 0; }
moonbit_string_t mb_host_tray_place(void) { return moonbit_make_string_raw(0); }

// The app's menus (@hostapi.menu_setup): Windows has no menu bar of the app's; its "tray" menu is the icon's.
void mb_host_menu_setup(moonbit_string_t json_s) {
  int n = Moonbit_array_length(json_s);
  int u = WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)json_s, n, NULL, 0, NULL, NULL);
  char *text = (char *)malloc((size_t)u + 1);
  if (!text) return;
  WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)json_s, n, text, u, NULL, NULL);
  text[u] = 0;
  const char *p = text;
  jv menus;
  int ok = jparse(&p, &menus, 0) && menus.kind == 'a';
  for (int i = 0; ok && i < menus.n; i++) {
    const jv *m = &menus.at[i];
    if (strcmp(jtext(m, "role"), "tray") != 0) continue;
    const jv *vis = jget(m, "visible");
    int was_suppressed = tray_suppressed;
    tray_suppressed = (vis && vis->kind == 'f') ? 1 : 0;
    tray_close_without_tray_quit = strcmp(jtext(m, "close_without_tray"), "quit") == 0;
    if (tray_suppressed) {
      tray_left_event = 0;
      tray_right_event = 0;
      tray_gone();
      if (hwnd && mb_tray_lost_restores(tray_on, tray_hidden, IsWindowVisible(hwnd) != 0)) {
        ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
        window_hidden = 0;
        tray_hidden = 0;
        win_hit_rects_refresh_slot(&win_slots[0]);
        (void)win_sync_raw_mouse();
        tell_state();
      }
      break;
    }
    tray_left_event = strcmp(jtext(m, "left"), "event") == 0;
    tray_right_event = tray_left_event && strcmp(jtext(m, "right"), "event") == 0;
    // (the icon's hover tip: the app's words where it gives them, {app} its name, else its name, as macOS's; taken
    // before the icon is put, and told it only where they changed)
    int tip_changed = tray_tip_take(jtext(m, "tooltip"));
    if ((tray_left_event || (was_suppressed && *app_id())) && !tray_on) tray_put_ex(1);
    else tray_tip_sync_ex(tip_changed);
    const jv *items = jget(m, "items");
    if (!items || items->kind != 'a') break;
    for (int k = 0; k < tray_n; k++) free(tray_items[k].title), free(tray_items[k].action);
    tray_n = 0;
    for (int k = 0; k < items->n && tray_n < TRAY_MOST; k++) {
      const jv *it = &items->at[k];
      if (it->kind != 'o') continue;
      memset(&tray_items[tray_n], 0, sizeof tray_items[0]);
      tray_items[tray_n].menu_flags = mb_win_tray_menu_flags(it);
      tray_items[tray_n].title = tray_words(jtext(it, "title"));
      lstrcpynA(tray_items[tray_n].role, jtext(it, "role"), sizeof tray_items[0].role);
      tray_items[tray_n].action = _strdup(jtext(it, "action"));
      tray_n++;
    }
    break;
  }
  jv_free(&menus);
  free(text);
}

// one of the menu's items chosen
static void tray_chose(int i) {
  if (i < 0 || i >= tray_n) return;
  if (!strcmp(tray_items[i].role, "quit")) {
    quit();
    return;
  }
  if (!strcmp(tray_items[i].role, "show")) {
    bring_back();
    return;
  }
  const char *a = tray_items[i].action;
  if (!a || !*a) return;
  WCHAR w[128];
  int n = MultiByteToWideChar(CP_UTF8, 0, a, -1, w, 128);
  if (n <= 1) return;
  char b[400];
  size_t o = (size_t)snprintf(b, sizeof b, "{\"menu\":\"");
  // (room kept for what follows the action: `","wid":-1}` and its end)
  o = json_put(b, o, sizeof b - 16, w, n - 1);
  // (the window it is for: the first, brought back for it; none where the icon's click is the app's own, a panel's)
  o += (size_t)snprintf(b + o, sizeof b - o, "\",\"wid\":%d}", tray_left_event ? -1 : 0);
  if (!tray_left_event) bring_back();
  say_system(b, o);
}

// the icon chosen as the app's own (`"left": "event"`): where it is, its screen's work area and scale, said as
// `tray_activate` of `kind` (`primary`, `keyboard`, or `secondary` for its context menu with `"right": "event"`)
static void tray_activate_say(WPARAM wp, const char *kind) {
  NOTIFYICONIDENTIFIER nid;
  memset(&nid, 0, sizeof nid);
  nid.cbSize = sizeof nid;
  nid.hWnd = hwnd;
  nid.uID = 1;
  RECT rc = {0, 0, 0, 0};
  if (FAILED(Shell_NotifyIconGetRect(&nid, &rc)) || (rc.right <= rc.left && rc.bottom <= rc.top)) {
    int px = GET_X_LPARAM(wp), py = GET_Y_LPARAM(wp);
    UINT dpi0 = hwnd ? GetDpiForWindow(hwnd) : 96;
    int smx = GetSystemMetricsForDpi(SM_CXSMICON, dpi0 ? dpi0 : 96);
    int smy = GetSystemMetricsForDpi(SM_CYSMICON, dpi0 ? dpi0 : 96);
    rc.left = px - smx / 2;
    rc.top = py - smy / 2;
    rc.right = rc.left + smx;
    rc.bottom = rc.top + smy;
  }
  HMONITOR mon = MonitorFromRect(&rc, MONITOR_DEFAULTTONEAREST);
  MONITORINFO mi;
  memset(&mi, 0, sizeof mi);
  mi.cbSize = sizeof mi;
  if (!mon || !GetMonitorInfoW(mon, &mi)) memset(&mi.rcWork, 0, sizeof mi.rcWork);
  double scale = monitor_scale(mon);
  if (scale <= 0.0) scale = 1.0;
  tray_last_mon = mon;
  tray_last_scale = scale;
  char b[512];
  int n = snprintf(
      b, sizeof b,
      "{\"tray_activate\":{\"kind\":\"%s\",\"x\":%.4f,\"y\":%.4f,\"w\":%.4f,\"h\":%.4f,"
      "\"work_x\":%.4f,\"work_y\":%.4f,\"work_w\":%.4f,\"work_h\":%.4f,\"scale\":%.4f}}",
      kind,
      rc.left / scale, rc.top / scale, (rc.right - rc.left) / scale, (rc.bottom - rc.top) / scale,
      mi.rcWork.left / scale, mi.rcWork.top / scale,
      (mi.rcWork.right - mi.rcWork.left) / scale, (mi.rcWork.bottom - mi.rcWork.top) / scale,
      scale);
  if (n > 0 && (size_t)n < sizeof b) say_system(b, (size_t)n);
}

// what the icon says: clicked (or chosen by the keyboard), the window back; its menu asked for, the app's
static void tray_said(WPARAM wp, LPARAM lp) {
  // (the icon chosen by the user: what it brings up may take the foreground for a moment, as a hotkey's, win_fg_take.h;
  // whether the shell handed the right or not, the plain try first)
  if (mb_win_tray_event_is_intent(LOWORD(lp), tray_right_event)) win_intent_at = mb_now_ms();
  switch (LOWORD(lp)) {
    case NIN_SELECT:
    case NIN_KEYSELECT:
      if (!tray_left_event) bring_back();
      else tray_activate_say(wp, LOWORD(lp) == NIN_KEYSELECT ? "keyboard" : "primary");
      break;
    case WM_CONTEXTMENU: {
      // (the context menu the app's own, as a click: its panel, never `items`)
      if (tray_right_event) {
        tray_activate_say(wp, "secondary");
        break;
      }
      // (one up already: the menu's own loop took another right click on the icon, nothing more)
      if (tray_n == 0 || tray_menu_tracking) return;
      HMENU m = CreatePopupMenu();
      for (int i = 0; i < tray_n; i++) {
        if (tray_items[i].menu_flags == MF_SEPARATOR) AppendMenuW(m, MF_SEPARATOR, 0, NULL);
        else AppendMenuW(m, tray_items[i].menu_flags, (UINT_PTR)(i + 1), tray_items[i].title ? tray_items[i].title : L"");
      }
      // (the window in front first, or the menu stays when clicked away from: TrackPopupMenu's own remarks; the icon's
      // hover tip held off while it is up, or it covers the menu's items)
      SetForegroundWindow(hwnd);
      tray_menu_tracking = 1;
      tray_tip_sync();
      int chose = (int)TrackPopupMenuEx(m, TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON | TPM_BOTTOMALIGN,
                                        GET_X_LPARAM(wp), GET_Y_LPARAM(wp), hwnd, NULL);
      tray_menu_tracking = 0;
      tray_tip_sync();
      PostMessageW(hwnd, WM_NULL, 0, 0);
      DestroyMenu(m);
      if (chose > 0) tray_chose(chose - 1);
      break;
    }
  }
}

// ---- the network ----

// the way out now: the interface and the address the default route goes from ("": none)
static void network_way(WCHAR *out, size_t cap) {
  SOCKADDR_INET to, from;
  MIB_IPFORWARD_ROW2 route;
  memset(&to, 0, sizeof to);
  to.Ipv4.sin_family = AF_INET;
  to.Ipv4.sin_addr.S_un.S_addr = 0x01010101;  // 1.1.1.1: any address out there (nothing is sent)
  out[0] = 0;
  if (GetBestRoute2(NULL, 0, NULL, &to, 0, &route, &from) != NO_ERROR) return;
  const unsigned char *a = (const unsigned char *)&from.Ipv4.sin_addr;
  _snwprintf(out, cap, L"%lu/%u.%u.%u.%u", (unsigned long)route.InterfaceIndex, a[0], a[1], a[2], a[3]);
  out[cap - 1] = 0;
}

static WCHAR network_was[64];
static int network_seen;

// a route changed (NotifyRouteChange2's, on a thread of its own): looked at on the window's
static void CALLBACK network_changed(PVOID ctx, PMIB_IPFORWARD_ROW2 row, MIB_NOTIFICATION_TYPE type) {
  (void)ctx, (void)row, (void)type;
  post_app(WM_MB_NETWORK, 0, 0);
}

// another way out than the one before (not the first seen, nor none): said
static void network_look(void) {
  WCHAR now[64];
  network_way(now, 64);
  int changed = network_seen && now[0] && wcscmp(now, network_was) != 0;
  if (now[0] || !network_seen) {
    lstrcpynW(network_was, now, 64);
    network_seen = 1;
  }
  if (changed) {
    fprintf(stdout, "win: network now %ls\n", now);
    fflush(stdout);
    say_system("{\"network\":true}", 16);
  }
}

// ---- login auto-launch (@hostapi.auto_launch / set_auto_launch) ----
static void auto_launch_value_name(WCHAR *out, size_t cap) {
  const WCHAR *id = app_id();
  if (id && *id) {
    lstrcpynW(out, id, (int)cap);
    return;
  }
  WCHAR exe[MAX_PATH];
  DWORD n = GetModuleFileNameW(NULL, exe, MAX_PATH);
  if (n == 0 || n >= MAX_PATH) {
    lstrcpynW(out, L"mbui", (int)cap);
    return;
  }
  const WCHAR *base = wcsrchr(exe, L'\\');
  base = base ? base + 1 : exe;
  lstrcpynW(out, base, (int)cap);
}

static const WCHAR k_startup_approved_run_key[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";

int32_t mb_host_auto_launch(void) {
  if (mb_win_has_package_identity()) {
    return mb_win_startup_task_get(app_env(L"INVAR_STARTUP_TASK_ID"));
  }
  WCHAR name[256];
  auto_launch_value_name(name, 256);
  HKEY key = NULL;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, KEY_READ, &key) !=
      ERROR_SUCCESS) {
    return 0;
  }
  WCHAR val[MAX_PATH + 32];
  DWORD type = 0, sz = sizeof val;
  LSTATUS st = RegQueryValueExW(key, name, NULL, &type, (LPBYTE)val, &sz);
  RegCloseKey(key);
  if (!(st == ERROR_SUCCESS && (type == REG_SZ || type == REG_EXPAND_SZ) && sz >= sizeof(WCHAR) && val[0] != 0)) {
    return 0;
  }
  HKEY akey = NULL;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, k_startup_approved_run_key, 0, KEY_READ, &akey) != ERROR_SUCCESS) {
    return 1;
  }
  uint8_t approved[64];
  DWORD atype = 0, asz = sizeof approved;
  LSTATUS ast = RegQueryValueExW(akey, name, NULL, &atype, approved, &asz);
  int enabled = 1;
  if (ast == ERROR_MORE_DATA && asz > 0) {
    uint8_t *big = (uint8_t *)malloc(asz);
    if (big) {
      DWORD bsz = asz;
      ast = RegQueryValueExW(akey, name, NULL, &atype, big, &bsz);
      enabled = mb_win_startup_approved_enabled(ast == ERROR_SUCCESS, (uint32_t)atype, big, (size_t)bsz);
      free(big);
    }
  } else {
    enabled = mb_win_startup_approved_enabled(ast == ERROR_SUCCESS, (uint32_t)atype, approved, (size_t)asz);
  }
  RegCloseKey(akey);
  return enabled;
}

int32_t mb_host_set_auto_launch(int32_t enabled) {
  if (mb_win_has_package_identity()) {
    return mb_win_startup_task_set(app_env(L"INVAR_STARTUP_TASK_ID"), enabled);
  }
  WCHAR name[256];
  auto_launch_value_name(name, 256);
  HKEY key = NULL;
  if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0, NULL, 0,
                      KEY_SET_VALUE, NULL, &key, NULL) != ERROR_SUCCESS) {
    return 0;
  }
  LSTATUS st;
  if (enabled) {
    WCHAR exe[MAX_PATH * 2];
    if (!launcher_exe_path(exe, MAX_PATH * 2)) {
      RegCloseKey(key);
      return 0;
    }
    WCHAR cmd[MAX_PATH * 2 + 8];
    _snwprintf(cmd, MAX_PATH * 2 + 8, L"\"%ls\"", exe);
    cmd[MAX_PATH * 2 + 7] = 0;
    st = RegSetValueExW(key, name, 0, REG_SZ, (const BYTE *)cmd, (DWORD)((wcslen(cmd) + 1) * sizeof(WCHAR)));
  } else {
    st = RegDeleteValueW(key, name);
    if (st == ERROR_FILE_NOT_FOUND) st = ERROR_SUCCESS;
  }
  RegCloseKey(key);
  if (enabled && st == ERROR_SUCCESS) {
    HKEY akey = NULL;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, k_startup_approved_run_key, 0, KEY_SET_VALUE, &akey) == ERROR_SUCCESS) {
      (void)RegDeleteValueW(akey, name);
      RegCloseKey(akey);
    }
  }
  return st == ERROR_SUCCESS ? 1 : 0;
}

#include "win_auto_launch.h"

// Repair old release slots and moved portable apps without changing Task Manager approval.
static void auto_launch_heal(void) {
  if (window_run() || mb_win_has_package_identity()) return;
  WCHAR resolved[MAX_PATH * 2];
  if (!launcher_exe_path(resolved, MAX_PATH * 2)) return;
  WCHAR name[256];
  auto_launch_value_name(name, 256);
  HKEY key = NULL;
  if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", 0,
                    KEY_QUERY_VALUE | KEY_SET_VALUE, &key) != ERROR_SUCCESS)
    return;
  mb_win_auto_launch_heal_key(key, name, resolved);
  RegCloseKey(key);
}

// ---- global hotkeys (@hostapi.hotkey_set / hotkey_clear) ----
#define MB_WIN_HOTKEY_MAX 64
typedef struct {
  int used;
  int num_id;
  int is_double_tap;
  int vk;
  UINT mods;
  uint32_t dt_mask;
  char *id;
} mb_win_hotkey;

static mb_win_hotkey win_hotkeys[MB_WIN_HOTKEY_MAX];
static int win_hotkey_next_id = 0x4D00;

// Dedicated Win32 low-level hook thread so WH_KEYBOARD_LL / WH_MOUSE_LL callbacks never wait on the
// UI/render thread's Present()/DwmFlush()/WaitForSingleObject() calls (preventing system-wide cursor
// stutter and LowLevelHooksTimeout silent unhooking).
static SRWLOCK win_dt_lock = SRWLOCK_INIT;
static mb_dt_slot win_dt_slots[MB_WIN_HOTKEY_MAX];
static mb_dt_win_tracker win_dt_tr;
static HWND hk_hwnd;      // the app's hotkeys' window (hk_window)
static DWORD win_loop_tid;  // the thread whose loop runs the app (mb_host_run, mb_embed_start): 0 till it starts
static HWND win_dt_hwnd;
static HANDLE win_dt_thread;
static DWORD win_dt_thread_id;
static HANDLE win_dt_ready_evt;
static int win_dt_init_ok;
static HHOOK win_dt_kb_hook;
static HHOOK win_dt_ms_hook;

static uint32_t win_dt_sync_phys_from_os(void) {
  uint32_t p = 0;
  if (GetAsyncKeyState(VK_LWIN) & 0x8000) p |= (1u << 0);
  if (GetAsyncKeyState(VK_RWIN) & 0x8000) p |= (1u << 1);
  if (GetAsyncKeyState(VK_LCONTROL) & 0x8000) p |= (1u << 2);
  if (GetAsyncKeyState(VK_RCONTROL) & 0x8000) p |= (1u << 3);
  if (GetAsyncKeyState(VK_LMENU) & 0x8000) p |= (1u << 4);
  if (GetAsyncKeyState(VK_RMENU) & 0x8000) p |= (1u << 5);
  if (GetAsyncKeyState(VK_LSHIFT) & 0x8000) p |= (1u << 6);
  if (GetAsyncKeyState(VK_RSHIFT) & 0x8000) p |= (1u << 7);
  return p;
}

static LRESULT CALLBACK win_dt_kb_proc(int code, WPARAM wp, LPARAM lp) {
  if (code == HC_ACTION && lp) {
    const KBDLLHOOKSTRUCT *kb = (const KBDLLHOOKSTRUCT *)lp;
    int is_down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
    int is_up = (wp == WM_KEYUP || wp == WM_SYSKEYUP);
    if (is_down || is_up) {
      int fired[MB_WIN_HOTKEY_MAX];
      HWND target = NULL;
      int n_fired = 0;
      AcquireSRWLockExclusive(&win_dt_lock);
      uint64_t now_ms = mb_dt_clock32_advance(&win_dt_tr.clk, (uint32_t)kb->time);
      int bit = mb_dt_win_vk_bit((uint32_t)kb->vkCode);
      int need_sync = (bit >= 0) ? mb_dt_win_needs_resync(&win_dt_tr, is_down, now_ms) : 0;
      uint32_t os_phys = need_sync ? win_dt_sync_phys_from_os() : 0u;
      n_fired = mb_dt_win_step(&win_dt_tr, (uint32_t)kb->vkCode, is_down, is_up, now_ms, need_sync, os_phys,
                               win_dt_slots, MB_WIN_HOTKEY_MAX, fired, MB_WIN_HOTKEY_MAX);
      target = win_dt_hwnd;
      ReleaseSRWLockExclusive(&win_dt_lock);
      if (target) {
        for (int i = 0; i < n_fired; i++) PostMessageW(target, WM_MB_DT_FIRE, (WPARAM)fired[i], 0);
      }
    }
  }
  return CallNextHookEx(win_dt_kb_hook, code, wp, lp);
}

static LRESULT CALLBACK win_dt_ms_proc(int code, WPARAM wp, LPARAM lp) {
  if (code == HC_ACTION) {
    if (wp == WM_LBUTTONDOWN || wp == WM_RBUTTONDOWN || wp == WM_MBUTTONDOWN || wp == WM_XBUTTONDOWN ||
        wp == WM_MOUSEWHEEL || wp == WM_MOUSEHWHEEL) {
      AcquireSRWLockExclusive(&win_dt_lock);
      mb_dt_win_cancel_slots(win_dt_slots, MB_WIN_HOTKEY_MAX);
      ReleaseSRWLockExclusive(&win_dt_lock);
    }
  }
  return CallNextHookEx(win_dt_ms_hook, code, wp, lp);
}

static DWORD WINAPI win_dt_thread_proc(LPVOID arg) {
  (void)arg;
  MSG msg;
  // Ensure this thread's message queue exists before signaling ready so PostThreadMessageW(WM_QUIT) cannot race.
  PeekMessageW(&msg, NULL, WM_USER, WM_USER, PM_NOREMOVE);
  HMODULE mod = GetModuleHandleW(NULL);
  HHOOK kb = SetWindowsHookExW(WH_KEYBOARD_LL, win_dt_kb_proc, mod, 0);
  HHOOK ms = kb ? SetWindowsHookExW(WH_MOUSE_LL, win_dt_ms_proc, mod, 0) : NULL;
  if (!kb || !ms) {
    if (ms) UnhookWindowsHookEx(ms);
    if (kb) UnhookWindowsHookEx(kb);
    win_dt_init_ok = 0;
    if (win_dt_ready_evt) SetEvent(win_dt_ready_evt);
    return 0;
  }
  win_dt_kb_hook = kb;
  win_dt_ms_hook = ms;
  AcquireSRWLockExclusive(&win_dt_lock);
  mb_dt_win_tracker_reset(&win_dt_tr, win_dt_sync_phys_from_os());
  ReleaseSRWLockExclusive(&win_dt_lock);
  win_dt_init_ok = 1;
  if (win_dt_ready_evt) SetEvent(win_dt_ready_evt);
  while (GetMessageW(&msg, NULL, 0, 0) > 0) {
  }
  UnhookWindowsHookEx(ms);
  UnhookWindowsHookEx(kb);
  win_dt_ms_hook = NULL;
  win_dt_kb_hook = NULL;
  return 0;
}

static void win_dt_hooks_stop(void) {
  AcquireSRWLockExclusive(&win_dt_lock);
  win_dt_hwnd = NULL;
  memset(win_dt_slots, 0, sizeof win_dt_slots);
  mb_dt_win_tracker_reset(&win_dt_tr, 0);
  ReleaseSRWLockExclusive(&win_dt_lock);
  if (win_dt_thread) {
    if (win_dt_thread_id) PostThreadMessageW(win_dt_thread_id, WM_QUIT, 0, 0);
    WaitForSingleObject(win_dt_thread, 500);
    CloseHandle(win_dt_thread);
    win_dt_thread = NULL;
    win_dt_thread_id = 0;
  }
  if (win_dt_ready_evt) {
    CloseHandle(win_dt_ready_evt);
    win_dt_ready_evt = NULL;
  }
  win_dt_init_ok = 0;
}

static void win_dt_hooks_maybe_stop(void) {
  if (!win_dt_thread) return;
  for (int i = 0; i < MB_WIN_HOTKEY_MAX; i++) {
    if (win_hotkeys[i].used && win_hotkeys[i].is_double_tap) return;
  }
  win_dt_hooks_stop();
}

static int win_dt_hooks_ensure(void) {
  if (invar_getenv("INVAR_SCRIPT") || invar_getenv("INVAR_DRIVE") || invar_getenv("INVAR_DRIVE_B64")) return 0;
  if (win_dt_thread) {
    AcquireSRWLockExclusive(&win_dt_lock);
    win_dt_hwnd = hk_hwnd;
    ReleaseSRWLockExclusive(&win_dt_lock);
    return 1;
  }
  win_dt_ready_evt = CreateEventW(NULL, TRUE, FALSE, NULL);
  if (!win_dt_ready_evt) return 0;
  win_dt_init_ok = 0;
  AcquireSRWLockExclusive(&win_dt_lock);
  win_dt_hwnd = hk_hwnd;
  ReleaseSRWLockExclusive(&win_dt_lock);
  win_dt_thread = CreateThread(NULL, 0, win_dt_thread_proc, NULL, 0, &win_dt_thread_id);
  if (!win_dt_thread) {
    win_dt_hooks_stop();
    return 0;
  }
  if (WaitForSingleObject(win_dt_ready_evt, 2000) != WAIT_OBJECT_0 || !win_dt_init_ok) {
    win_dt_hooks_stop();
    return 0;
  }
  return 1;
}

static void hotkeys_clear_all(void) {
  for (int i = 0; i < MB_WIN_HOTKEY_MAX; i++) {
    if (win_hotkeys[i].used) {
      if (hk_hwnd && !win_hotkeys[i].is_double_tap) UnregisterHotKey(hk_hwnd, win_hotkeys[i].num_id);
      free(win_hotkeys[i].id);
      memset(&win_hotkeys[i], 0, sizeof win_hotkeys[i]);
    }
  }
  win_dt_hooks_stop();
}

static void hotkey_fired(int num_id) {
  for (int i = 0; i < MB_WIN_HOTKEY_MAX; i++) {
    if (win_hotkeys[i].used && win_hotkeys[i].num_id == num_id && win_hotkeys[i].id) {
      // (the user's own hotkey, either kind: what it brings up may take the foreground for a moment, win_fg_take.h)
      win_intent_at = mb_now_ms();
      WCHAR w[256];
      int n = MultiByteToWideChar(CP_UTF8, 0, win_hotkeys[i].id, -1, w, 256);
      if (n <= 1) return;
      char b[600];
      size_t o = (size_t)snprintf(b, sizeof b, "{\"id\":\"");
      o = json_put(b, o, sizeof b - 3, w, n - 1);
      o += (size_t)snprintf(b + o, sizeof b - o, "\"}");
      mb_post("invar.hotkey", b, o, NULL, 0);
      return;
    }
  }
}

// The window the hotkeys are the app's by (RegisterHotKey's, and the double-tap hook's WM_MB_DT_FIRE): a message-only
// window of the thread that sets them, the one whose loop runs the app (ui::run builds its first tree there, before
// the first window is made). The app's, not a window's: made as the first hotkey is set, before or after the first
// window, kept for the run. Its messages come through every loop of the thread, a window being moved or sized too
// (DispatchMessage of the system's own loops), never a thread message such a loop would drop. (hk_hwnd: above)
static LRESULT CALLBACK hk_wndproc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
  if (msg == WM_HOTKEY || msg == WM_MB_DT_FIRE) {
    hotkey_fired((int)wp);
    return 0;
  }
  return DefWindowProcW(h, msg, wp, lp);
}
static void hotkeys_clear_all(void);
// 0 where called on a thread whose messages nobody pumps, as far as can be told: once the app's loop has started, any
// thread but its; once the window is made, any thread but its maker's (the hotkey would be registered and never come).
// Before both, which thread will run the loop is not known yet: "on the app's thread" is the caller's to keep.
static int hk_window(void) {
  DWORD me = GetCurrentThreadId();
  if (win_loop_tid && me != win_loop_tid) return 0;
  if (hk_hwnd) return GetWindowThreadProcessId(hk_hwnd, NULL) == me;
  WNDCLASSEXW wc;
  memset(&wc, 0, sizeof wc);
  wc.cbSize = sizeof wc;
  wc.lpfnWndProc = hk_wndproc;
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpszClassName = L"InvarHotkeys";
  if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) return 0;
  hk_hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
  if (!hk_hwnd) return 0;
  // (an app's own run: cleared at exit as at its quit, win_quit_clean. Not in a DLL embedded in another program:
  // there the CRT runs atexit under the loader lock, and win_dt_hooks_stop would wait out its 500 ms for a hook
  // thread that needs that lock to end. There, as before this window, nothing of the host's clears them (an
  // embedded run has no quit of its own, mb_win_quit_run): the app's hotkey_clear does, or the end of the process,
  // which takes the hotkeys, this window and the hook thread with it)
  if (!win_is_embedded_dll()) atexit(hotkeys_clear_all);
  return 1;
}

static char *mb_win_utf8_from_mbt(moonbit_string_t s) {
  int n = Moonbit_array_length(s);
  int u = WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)s, n, NULL, 0, NULL, NULL);
  char *out = (char *)malloc((size_t)u + 1);
  if (!out) return NULL;
  if (u > 0) WideCharToMultiByte(CP_UTF8, 0, (LPCWCH)s, n, out, u, NULL, NULL);
  out[u] = 0;
  return out;
}

int32_t mb_host_hotkey_set(moonbit_string_t id_s, moonbit_string_t accel_s) {
  // (any time on the app's thread, its first window made or not: hk_window)
  if (!hk_window()) return 0;
  char *id_c = mb_win_utf8_from_mbt(id_s);
  char *accel_c = mb_win_utf8_from_mbt(accel_s);
  if (!id_c || !accel_c || !*id_c || !*accel_c) {
    free(id_c);
    free(accel_c);
    return 0;
  }
  mb_hotkey_spec spec;
  int ok = mb_hotkey_parse(accel_c, 0, &spec);
  free(accel_c);
  if (!ok) {
    free(id_c);
    return 0;
  }
  int existing = -1, free_slot = -1;
  for (int i = 0; i < MB_WIN_HOTKEY_MAX; i++) {
    if (win_hotkeys[i].used && win_hotkeys[i].id && strcmp(win_hotkeys[i].id, id_c) == 0) {
      existing = i;
      break;
    }
    if (!win_hotkeys[i].used && free_slot < 0) free_slot = i;
  }
  int slot = existing >= 0 ? existing : free_slot;
  if (slot < 0) {
    free(id_c);
    return 0;
  }
  if (spec.key == MB_HK_KEY_DOUBLE_TAP) {
    uint32_t dt_mask = mb_hotkey_double_tap_mask(spec.mods);
    if (dt_mask == 0 || !win_dt_hooks_ensure()) {
      free(id_c);
      return 0;
    }
    if (existing >= 0) {
      if (!win_hotkeys[slot].is_double_tap) UnregisterHotKey(hk_hwnd, win_hotkeys[slot].num_id);
      free(win_hotkeys[slot].id);
      memset(&win_hotkeys[slot], 0, sizeof win_hotkeys[slot]);
    }
    int num_id = win_hotkey_next_id++;
    if (win_hotkey_next_id >= 0xBFFF) win_hotkey_next_id = 0x4D00;
    win_hotkeys[slot].used = 1;
    win_hotkeys[slot].is_double_tap = 1;
    win_hotkeys[slot].num_id = num_id;
    win_hotkeys[slot].dt_mask = dt_mask;
    win_hotkeys[slot].id = id_c;
    AcquireSRWLockExclusive(&win_dt_lock);
    win_dt_slots[slot].used = 1;
    win_dt_slots[slot].num_id = num_id;
    win_dt_slots[slot].dt_mask = dt_mask;
    mb_dt_reset(&win_dt_slots[slot].dt);
    win_dt_slots[slot].dt.prev_mods = mb_dt_win_mods_from_phys(win_dt_tr.phys_bits);
    ReleaseSRWLockExclusive(&win_dt_lock);
    return 1;
  }
  int vk = mb_hotkey_win_vk(spec.key);
  UINT mods = (UINT)mb_hotkey_win_mods(spec.mods);
  if (vk < 0 || mods == 0) {
    free(id_c);
    return 0;
  }
  // Identical chord already registered for this id: no-op success.
  if (existing >= 0 && !win_hotkeys[slot].is_double_tap && win_hotkeys[slot].vk == vk &&
      win_hotkeys[slot].mods == mods) {
    free(id_c);
    return 1;
  }
  int num_id = win_hotkey_next_id++;
  if (win_hotkey_next_id >= 0xBFFF) win_hotkey_next_id = 0x4D00;
  if (!RegisterHotKey(hk_hwnd, num_id, mods, (UINT)vk)) {
    free(id_c);
    return 0;
  }
  int was_dt = (existing >= 0 && win_hotkeys[slot].is_double_tap);
  if (existing >= 0) {
    if (!was_dt) UnregisterHotKey(hk_hwnd, win_hotkeys[slot].num_id);
    free(win_hotkeys[slot].id);
    memset(&win_hotkeys[slot], 0, sizeof win_hotkeys[slot]);
  }
  if (was_dt) {
    AcquireSRWLockExclusive(&win_dt_lock);
    memset(&win_dt_slots[slot], 0, sizeof win_dt_slots[slot]);
    ReleaseSRWLockExclusive(&win_dt_lock);
  }
  win_hotkeys[slot].used = 1;
  win_hotkeys[slot].vk = vk;
  win_hotkeys[slot].mods = mods;
  win_hotkeys[slot].num_id = num_id;
  win_hotkeys[slot].id = id_c;
  if (was_dt) win_dt_hooks_maybe_stop();
  return 1;
}

void mb_host_hotkey_clear(moonbit_string_t id_s) {
  char *id_c = mb_win_utf8_from_mbt(id_s);
  if (!id_c || !*id_c) {
    free(id_c);
    return;
  }
  int was_dt = 0;
  for (int i = 0; i < MB_WIN_HOTKEY_MAX; i++) {
    if (win_hotkeys[i].used && win_hotkeys[i].id && strcmp(win_hotkeys[i].id, id_c) == 0) {
      was_dt = win_hotkeys[i].is_double_tap;
      if (hk_hwnd && !was_dt) UnregisterHotKey(hk_hwnd, win_hotkeys[i].num_id);
      free(win_hotkeys[i].id);
      memset(&win_hotkeys[i], 0, sizeof win_hotkeys[i]);
      if (was_dt) {
        AcquireSRWLockExclusive(&win_dt_lock);
        memset(&win_dt_slots[i], 0, sizeof win_dt_slots[i]);
        ReleaseSRWLockExclusive(&win_dt_lock);
      }
      break;
    }
  }
  free(id_c);
  if (was_dt) win_dt_hooks_maybe_stop();
}

// ---- as the window is made, and what it is told ----

// once the window is there: its icon in the notification area, the one started again told it may hand over, the
// network watched, the link it was started with to the app, what it is now
static void life_start(const WCHAR *title) {
  window_ends_with_opener();
  window_title = _wcsdup(title);
  taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
  // (an app id's, or a tray menu's that asked for its left click before the window was made: mb_host_menu_setup)
  if (!tray_on && mb_tray_should_readd(*app_id() != 0, tray_left_event, tray_suppressed)) {
    tray_put_ex(mb_tray_put_at_start(*app_id() != 0, tray_left_event));
  }
  atexit(tray_gone);
  atexit(life_suspend_stop);
  if (window_up) SetEvent(window_up);
  network_look();
  if (!route_watch) NotifyRouteChange2(AF_UNSPEC, network_changed, NULL, FALSE, &route_watch);
  links_claimed();
  const WCHAR *link = started_with();
  if (link) say_link(link, (int)wcslen(link));
  title_dark();
  mb_win_notify_start();
  life_suspend_start();
  tell_state();
}

// the window's messages of the app's life: 1 when taken (*r its answer)
static int life_message(UINT msg, WPARAM wp, LPARAM lp, LRESULT *r) {
  if (taskbar_created && msg == taskbar_created) {
    if (!tray_suppressed) tray_put_ex(tray_left_event);
    // (the icon not put again while the first is hidden to it: back on the taskbar, minimized, never out of reach)
    if (hwnd && mb_tray_lost_restores(tray_on, tray_hidden, IsWindowVisible(hwnd) != 0)) {
      fprintf(stdout, "win: no icon in the notification area again, minimized to the taskbar\n");
      fflush(stdout);
      ShowWindow(hwnd, SW_SHOWMINNOACTIVE);
      window_hidden = 0;
      tray_hidden = 0;
      win_hit_rects_refresh_slot(&win_slots[0]);
      (void)win_sync_raw_mouse();
      tell_state();
    }
    return 0;
  }
  switch (msg) {
    // minimized (its button, the taskbar's, the system menu's) while the app hides to the tray: to its icon instead
    case WM_SYSCOMMAND:
      if ((wp & 0xFFF0) == SC_MINIMIZE && win_minimize_to_tray()) {
        *r = 0;
        return 1;
      }
      return 0;
    case WM_CLOSE:
      if (window_close_cb && !window_close_cb(0)) {
        *r = 0;
        return 1;
      }
      if (!put_away()) {
        if (!win_request_quit()) {
          *r = 0;
          return 1;
        }
        return 0;
      }
      *r = 0;
      return 1;
    case WM_TIMER:
      if (wp == MB_BEFORE_QUIT_TIMER_ID) {
        win_before_quit_cancel_timer();
        win_before_quit_state.deferred = 0;
        win_quit_clean(0);
        *r = 0;
        return 1;
      }
      return 0;
    case WM_COPYDATA:
      *r = life_handed((const COPYDATASTRUCT *)lp);
      return 1;
    case WM_MB_TRAY:
      tray_said(wp, lp);
      *r = 0;
      return 1;
    case WM_MB_NETWORK:
      network_look();
      *r = 0;
      return 1;
    case WM_ACTIVATEAPP:
      win_sync_resign_levels(wp != 0);
      post_app(WM_MB_STATE, 0, 0);
      if (wp) win_pointer_kinds_reread();
      return 0;
    case WM_ACTIVATE:
      if (LOWORD(wp) == WA_INACTIVE && lp == 0 && hwnd && (GetWindowLongW(hwnd, GWL_STYLE) & WS_CHILD) == 0) {
        win_sync_resign_levels_inactive();
      }
      post_app(WM_MB_STATE, 0, 0);
      return 0;
    case WM_SHOWWINDOW:
    case WM_SIZE:
      // (told after the window has it: what IsWindowVisible, IsIconic and the foreground say then)
      post_app(WM_MB_STATE, 0, 0);
      return 0;
    case WM_MB_STATE:
      tell_state();
      *r = 0;
      return 1;
    // Relaunch or update handoff: the replacement is waiting. Skip before_quit.
    case WM_MB_QUIT:
      win_quit_clean(0);
      return 1;
    // a notification tapped (win_notify.cpp): record user foreground intent, deliver between frames first,
    // bring back window 0 unless the app fronted a window or claimed the tap
    case WM_MB_TAPPED: {
      win_intent_at = mb_win_fg_note_intent(mb_now_ms());
      mb_notice_scope tap = mb_notice_begin();
      told_between(MB_OUTSIDE_NOTICE, 0);
      if (mb_notice_end(tap)) bring_back();
      *r = 0;
      return 1;
    }
    case WM_SETTINGCHANGE:
      if (lp && !wcscmp((const WCHAR *)lp, L"ImmersiveColorSet")) {
        read_dark();
        if (drawn_dark < 0) title_dark();
        mb_host_request_frame();
      } else if (wp == SPI_SETSCREENREADER || wp == SPI_SETHIGHCONTRAST) {
        win_sr_invalidate();
        mb_host_request_frame();
      } else if (lp && !wcscmp((const WCHAR *)lp, L"ConvertibleSlateMode")) {
        win_pointer_kinds_reread();
      }
      if (mb_win_should_emit_display_changed(
              msg, (uintptr_t)wp, 1, WM_DISPLAYCHANGE, WM_SETTINGCHANGE, (uintptr_t)SPI_SETWORKAREA)) {
        mb_post("system", MB_DISPLAY_CHANGED_JSON, MB_DISPLAY_CHANGED_JSON_LEN, NULL, 0);
      }
      return 0;
    // (a pointing device or a touch digitizer came or went: what the machine has read again)
    case WM_POINTERDEVICECHANGE:
    case WM_DEVICECHANGE:
      win_pointer_kinds_reread();
      return 0;
    case WM_POWERBROADCAST:
      if (wp == PBT_POWERSETTINGCHANGE && lp) {
        const POWERBROADCAST_SETTING *ps = (const POWERBROADCAST_SETTING *)lp;
        if ((IsEqualGUID(&ps->PowerSetting, &mb_guid_session_display_status) ||
             IsEqualGUID(&ps->PowerSetting, &mb_guid_console_display_state)) &&
            ps->DataLength >= sizeof(DWORD)) {
          DWORD st = 1;
          memcpy(&st, ps->Data, sizeof(DWORD));
          win_on_suspend_edge(mb_win_suspend_on_display_state(&win_suspend, (unsigned long)st));
        }
      } else {
        if (wp == PBT_APMSUSPEND) asleep_at = GetTickCount64();
        // (a sleep whose start was not seen taken as a minute's, as the Mac's)
        if (wp == PBT_APMRESUMEAUTOMATIC) {
          say_shown(asleep_at ? asleep_at : GetTickCount64() - 60000);
          asleep_at = 0;
        }
        win_on_suspend_edge(mb_win_suspend_on_power_event(&win_suspend, (unsigned long)wp));
      }
      return 0;
    case WM_WTSSESSION_CHANGE:
      win_on_suspend_edge(mb_win_suspend_on_wts_change(&win_suspend, (unsigned long)wp));
      // (a session connected, its console's or a remote one's, or unlocked: a composition gone may be back)
      if (wp == WTS_CONSOLE_CONNECT || wp == WTS_REMOTE_CONNECT || wp == WTS_SESSION_UNLOCK)
        mb_render_chains_retry_now();
      return 0;
    case WM_QUERYENDSESSION:
      update_mark_powering_off();
      *r = TRUE;
      return 1;
    case WM_ENDSESSION:
      if (wp) {
        update_mark_powering_off();
        if (before_quit_cb && InterlockedCompareExchange(&win_quitting_flag, 0, 0) == 0 &&
            !win_before_quit_state.deferred && !win_before_quit_state.in_callback) {
          win_before_quit_state.in_callback = 1;
          (void)before_quit_cb();
          win_before_quit_state.in_callback = 0;
        }
        win_quit_clean(0);
      }
      *r = 0;
      return 1;
  }
  return 0;
}
