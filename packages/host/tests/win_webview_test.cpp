// Standalone test of iv_webview.h on Windows (links only win_webview.cpp, no canvas or Invar runtime).
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <ole2.h>
#include <tlhelp32.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <atomic>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "iv_webview.h"

#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

static int g_failed = 0;
static const char *g_step = "init";
static std::string g_logs;
static int g_inside = 0;
static DWORD g_ui_thread = 0;

#define CHECK(cond)                                                              \
  do {                                                                           \
    if (!(cond)) {                                                               \
      fprintf(stderr, "FAIL %s: %s:%d: %s\n", g_step, __FILE__, __LINE__, #cond); \
      fflush(stderr);                                                            \
      g_failed++;                                                                \
    }                                                                            \
  } while (0)

#define IN_CALL(call) ([&]() { g_inside++; auto r_ = (call); g_inside--; return r_; }())
#define OK(call) CHECK(IN_CALL(call) == IV_WEB_OK)

static iv_web_text T(const char *s) { return s ? iv_web_text{s, strlen(s)} : iv_web_text{NULL, 0}; }
static iv_web_text TS(const std::string &s) { return s.empty() ? iv_web_text{NULL, 0} : iv_web_text{s.data(), s.size()}; }
static std::string S(iv_web_text t) { return (t.utf8 && t.length) ? std::string(t.utf8, t.length) : std::string(); }

static double now_ms(void) {
  LARGE_INTEGER f, c;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&c);
  return (double)c.QuadPart * 1000.0 / (double)f.QuadPart;
}

static bool pump_until(double max_sec, const std::function<bool()> &cond) {
  double end = now_ms() + max_sec * 1000.0;
  for (;;) {
    MSG m;
    while (PeekMessageW(&m, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&m);
      DispatchMessageW(&m);
      if (cond && cond()) return true;
    }
    if (cond && cond()) return true;
    double left = end - now_ms();
    if (left <= 0) return false;
    MsgWaitForMultipleObjects(0, NULL, FALSE, (DWORD)(left > 15 ? 15 : left + 1), QS_ALLINPUT);
  }
}

static void rest_sec(double sec) { pump_until(sec, nullptr); }

// ---- Local HTTP server ----

static SOCKET g_srv = INVALID_SOCKET;
static int g_port = 0;
static std::atomic<bool> g_srv_stop{false};
static std::thread g_srv_thread;

static std::string at(const char *path) {
  return "http://127.0.0.1:" + std::to_string(g_port) + path;
}

static void handle_client(SOCKET c) {
  DWORD rcv_to = 5000;
  setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcv_to, sizeof rcv_to);
  char req[4096] = {};
  int n = recv(c, req, sizeof(req) - 1, 0);
  if (n <= 0) {
    closesocket(c);
    return;
  }
  std::string r(req, (size_t)n);
  std::string path = "/";
  size_t sp1 = r.find(' ');
  if (sp1 != std::string::npos) {
    size_t sp2 = r.find(' ', sp1 + 1);
    if (sp2 != std::string::npos) path = r.substr(sp1 + 1, sp2 - sp1 - 1);
  }
  std::string cookie_hdr = "none";
  size_t ck = r.find("\r\nCookie: ");
  if (ck != std::string::npos) {
    size_t eol = r.find("\r\n", ck + 10);
    cookie_hdr = r.substr(ck + 10, eol == std::string::npos ? std::string::npos : eol - (ck + 10));
  }

  std::string resp;
  if (path == "/dl") {
    std::string body = "hello-download-bytes";
    resp = "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\n"
           "Content-Disposition: attachment; filename=\"sample.bin\"\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  } else if (path == "/redir") {
    resp = "HTTP/1.1 302 Found\r\nLocation: /landed\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
  } else if (path == "/dialog") {
    std::string body =
        "<!doctype html><title>dlg</title><script>"
        "var a = confirm('ok?'); var p = prompt('ask', 'init'); document.title = 'res:' + a + ':' + p;"
        "</script>";
    resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  } else if (path == "/popup_host") {
    std::string body =
        "<!doctype html><title>host</title><script>"
        "window.open('/popup_child', 'pop1', 'left=40,top=50,width=240,height=180');"
        "</script>";
    resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  } else if (path == "/popup_child") {
    std::string body =
        "<!doctype html><title>child</title><script>"
        "setTimeout(function(){ window.close(); }, 150);"
        "</script>";
    resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  } else {
    std::string body = "<!doctype html><title>" + path + "|" + cookie_hdr + "</title><body style='margin:0;background:#0000ff'>ok</body>";
    resp = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  }
  send(c, resp.data(), (int)resp.size(), 0);
  closesocket(c);
}

static void server_loop(void) {
  while (!g_srv_stop.load()) {
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(g_srv, &rfds);
    timeval tv = {0, 50000};
    if (select(0, &rfds, NULL, NULL, &tv) <= 0) continue;
    SOCKET c = accept(g_srv, NULL, NULL);
    if (c == INVALID_SOCKET) continue;
    std::thread(handle_client, c).detach();
  }
}

static void check_server_idle_socket(void) {
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons((u_short)g_port);

  SOCKET idle = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  CHECK(idle != INVALID_SOCKET);
  CHECK(connect(idle, (sockaddr *)&addr, sizeof addr) == 0);
  Sleep(30);

  SOCKET req = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  CHECK(req != INVALID_SOCKET);
  DWORD rcv_to = 2000;
  setsockopt(req, SOL_SOCKET, SO_RCVTIMEO, (const char *)&rcv_to, sizeof rcv_to);
  double t0 = now_ms();
  CHECK(connect(req, (sockaddr *)&addr, sizeof addr) == 0);
  const char *http = "GET /idle_probe HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  CHECK(send(req, http, (int)strlen(http), 0) > 0);
  std::string got;
  char buf[1024];
  for (;;) {
    int n = recv(req, buf, sizeof buf, 0);
    if (n <= 0) break;
    got.append(buf, (size_t)n);
  }
  double elapsed = now_ms() - t0;
  CHECK(got.find("200 OK") != std::string::npos);
  CHECK(got.find("/idle_probe") != std::string::npos);
  CHECK(elapsed < 2000.0);
  closesocket(req);
  closesocket(idle);
}

static void server_start(void) {
  WSADATA wsa;
  WSAStartup(MAKEWORD(2, 2), &wsa);
  g_srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  sockaddr_in addr = {};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  bind(g_srv, (sockaddr *)&addr, sizeof addr);
  int len = sizeof addr;
  getsockname(g_srv, (sockaddr *)&addr, &len);
  g_port = ntohs(addr.sin_port);
  listen(g_srv, 32);
  g_srv_thread = std::thread(server_loop);
}

static void server_stop(void) {
  g_srv_stop.store(true);
  if (g_srv != INVALID_SOCKET) {
    closesocket(g_srv);
    g_srv = INVALID_SOCKET;
  }
  if (g_srv_thread.joinable()) g_srv_thread.join();
  WSACleanup();
}

// ---- Count msedgewebview2.exe children of this process ----

static int count_child_engines(void) {
  DWORD self = GetCurrentProcessId();
  HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (snap == INVALID_HANDLE_VALUE) return 0;
  std::map<DWORD, DWORD> parent;
  std::set<DWORD> wv;
  PROCESSENTRY32W e = {};
  e.dwSize = sizeof e;
  for (BOOL ok = Process32FirstW(snap, &e); ok; ok = Process32NextW(snap, &e)) {
    parent[e.th32ProcessID] = e.th32ParentProcessID;
    if (!_wcsicmp(e.szExeFile, L"msedgewebview2.exe")) wv.insert(e.th32ProcessID);
  }
  CloseHandle(snap);
  int count = 0;
  for (DWORD pid : wv) {
    DWORD cur = pid;
    for (int d = 0; d < 8; d++) {
      auto it = parent.find(cur);
      if (it == parent.end() || it->second == 0 || it->second == cur) break;
      if (it->second == self) {
        count++;
        break;
      }
      cur = it->second;
    }
  }
  return count;
}

static bool dir_contains_bytes(const std::wstring &dir, const std::string &needle) {
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
  if (h == INVALID_HANDLE_VALUE) return false;
  bool found = false;
  do {
    if (!wcscmp(fd.cFileName, L".") || !wcscmp(fd.cFileName, L"..")) continue;
    std::wstring p = dir + L"\\" + fd.cFileName;
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      if (dir_contains_bytes(p, needle)) {
        found = true;
        break;
      }
    } else if (fd.nFileSizeHigh == 0 && fd.nFileSizeLow > 0 && fd.nFileSizeLow < 4 * 1024 * 1024) {
      HANDLE f = CreateFileW(p.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                             OPEN_EXISTING, 0, NULL);
      if (f != INVALID_HANDLE_VALUE) {
        std::string buf(fd.nFileSizeLow, '\0');
        DWORD rd = 0;
        if (ReadFile(f, &buf[0], fd.nFileSizeLow, &rd, NULL) && buf.find(needle) != std::string::npos) {
          found = true;
        }
        CloseHandle(f);
        if (found) break;
      }
    }
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return found;
}

// ---- Test harness helpers ----

static std::string g_data_dir_u8;
static std::wstring g_data_dir_w;
static HWND g_win = NULL;
static HWND g_win2 = NULL;

static void on_log(void *, iv_web_text line) {
  g_logs.append(S(line));
  g_logs.push_back('\n');
}

static void init_mod(void) {
  iv_web_config cfg = {};
  cfg.struct_size = sizeof cfg;
  cfg.abi_version = IV_WEB_ABI_V1;
  cfg.data_folder = TS(g_data_dir_u8);
  cfg.log = on_log;
  OK(iv_web_init(&cfg));
}

static iv_web_store open_store(const char *name, int persistent) {
  iv_web_store_options o = {sizeof o, persistent, T(name)};
  iv_web_store s = 0;
  OK(iv_web_store_open(&o, &s));
  CHECK(s != 0);
  return s;
}

static iv_web_cookie make_cookie(const char *name, const char *val) {
  iv_web_cookie c = {};
  c.struct_size = sizeof c;
  c.host_only = 1;
  c.same_site = IV_WEB_SAME_SITE_LAX;
  c.name = T(name);
  c.value = T(val);
  c.domain = T("127.0.0.1");
  c.path = T("/");
  return c;
}

struct Got {
  int done = 0;
  iv_web_result res = IV_WEB_FAILED;
  size_t count = 0;
  std::string all;
  iv_web_cookie first = {};
};

static void on_done(void *ctx, iv_web_request, iv_web_result r) {
  CHECK(GetCurrentThreadId() == g_ui_thread && !g_inside);
  Got *g = (Got *)ctx;
  g->done++;
  g->res = r;
}

static void on_cookies(void *ctx, iv_web_request, iv_web_result r, const iv_web_cookie *cs, size_t n) {
  CHECK(GetCurrentThreadId() == g_ui_thread && !g_inside);
  Got *g = (Got *)ctx;
  g->done++;
  g->res = r;
  g->count = n;
  g->all.clear();
  if (n > 0 && cs) g->first = cs[0];
  for (size_t i = 0; i < n; i++) {
    g->all += S(cs[i].name) + "=" + S(cs[i].value);
    if (cs[i].partition_site.length) {
      g->all += "@" + S(cs[i].partition_site) + (cs[i].partition_cross_site_ancestor ? ":1" : ":0");
    }
    g->all += ";";
  }
}

static Got cookies_at(iv_web_store s, const std::string &url) {
  Got g;
  OK(iv_web_cookies_for_url(s, TS(url), on_cookies, &g, NULL));
  CHECK(pump_until(15.0, [&] { return g.done > 0; }) && g.res == IV_WEB_OK);
  return g;
}

struct Rec {
  iv_web_view view = 0;
  int opened = 0, states = 0, news = 0, asks = 0, ask_gones = 0, closes = 0, navigates = 0, popups = 0;
  int32_t opened_err = 0;
  iv_web_state st = {};
  std::string url, title, error_text, new_url, ask_url, ask_name;
  uint64_t last_ask_id = 0;
  uint32_t last_ask_kind = 0;
  int32_t cancel_nav = 0;
  int destroy_in = 0;
  bool after_destroy = false;
  bool nest = false;
  Rec *popup_rec = nullptr;
  bool destroy_opener_in_popup = false;
  bool popup_bad_abi = false;
  bool popup_null_place = false;
  bool popup_custom_place = false;
  HWND popup_parent = NULL;
  std::string dl_path;
  bool hold_dl = false;
};
enum { D_STATE = 1, D_OPENED = 2, D_NAV = 4 };

static void on_state(void *ctx, iv_web_view v, const iv_web_state *s) {
  CHECK(GetCurrentThreadId() == g_ui_thread && !g_inside);
  Rec *r = (Rec *)ctx;
  CHECK(!r->after_destroy && (r->view == v || !r->view));
  r->st = *s;
  r->states++;
  r->url = S(s->url);
  r->title = S(s->title);
  r->error_text = S(s->error_text);
  if (r->nest) {
    r->nest = false;
    int b = r->opened;
    pump_until(10.0, [&] { return r->opened > b; });
    CHECK(r->opened == b + 1);
  }
  if (r->destroy_in & D_STATE) {
    r->destroy_in = 0;
    CHECK(iv_web_destroy(r->view) == IV_WEB_OK);
    r->after_destroy = true;
  }
}

static void on_opened(void *ctx, iv_web_view v, int32_t err, iv_web_text) {
  CHECK(GetCurrentThreadId() == g_ui_thread && !g_inside);
  Rec *r = (Rec *)ctx;
  CHECK(!r->after_destroy && (r->view == v || !r->view));
  r->opened++;
  r->opened_err = err;
  if (r->destroy_in & D_OPENED) {
    r->destroy_in = 0;
    CHECK(iv_web_destroy(r->view) == IV_WEB_OK);
    r->after_destroy = true;
  }
}

static int32_t on_navigate(void *ctx, iv_web_view v, const iv_web_navigation *) {
  CHECK(GetCurrentThreadId() == g_ui_thread && !g_inside);
  Rec *r = (Rec *)ctx;
  CHECK(!r->after_destroy && (r->view == v || !r->view));
  r->navigates++;
  if (r->destroy_in & D_NAV) {
    r->destroy_in = 0;
    CHECK(iv_web_destroy(r->view) == IV_WEB_OK);
    r->after_destroy = true;
    return 1;
  }
  return r->cancel_nav;
}

static void on_new_window(void *ctx, iv_web_view v, const iv_web_navigation *n) {
  CHECK(GetCurrentThreadId() == g_ui_thread && !g_inside);
  Rec *r = (Rec *)ctx;
  CHECK(!r->after_destroy && r->view == v);
  r->news++;
  r->new_url = S(n->url);
}

static void on_ask(void *ctx, iv_web_view v, const iv_web_ask *a) {
  CHECK(GetCurrentThreadId() == g_ui_thread && !g_inside);
  Rec *r = (Rec *)ctx;
  CHECK(!r->after_destroy && r->view == v);
  r->asks++;
  r->last_ask_id = a->id;
  r->last_ask_kind = a->kind;
  r->ask_url = S(a->url);
  r->ask_name = S(a->suggested_name);
  if (a->kind == IV_WEB_ASK_CONFIRM) {
    iv_web_answer_values ans = {sizeof ans};
    ans.yes = 1;
    CHECK(iv_web_answer(v, a->id, &ans) == IV_WEB_OK);
  } else if (a->kind == IV_WEB_ASK_PROMPT) {
    iv_web_answer_values ans = {sizeof ans};
    ans.yes = 1;
    ans.text = T("typed");
    CHECK(iv_web_answer(v, a->id, &ans) == IV_WEB_OK);
  } else if (a->kind == IV_WEB_ASK_DOWNLOAD && !r->dl_path.empty() && !r->hold_dl) {
    std::string bad_path = r->dl_path + std::string("\0bad", 4);
    iv_web_text bp = TS(bad_path);
    iv_web_answer_values bad_ans = {sizeof bad_ans};
    bad_ans.yes = 1;
    bad_ans.paths = &bp;
    bad_ans.path_count = 1;
    CHECK(iv_web_answer(v, a->id, &bad_ans) == IV_WEB_INVALID);

    iv_web_answer_values ans = {sizeof ans};
    iv_web_text p = TS(r->dl_path);
    ans.yes = 1;
    ans.paths = &p;
    ans.path_count = 1;
    CHECK(iv_web_answer(v, a->id, &ans) == IV_WEB_OK);
  }
}

static void on_ask_gone(void *ctx, iv_web_view v, uint64_t) {
  CHECK(GetCurrentThreadId() == g_ui_thread && !g_inside);
  Rec *r = (Rec *)ctx;
  CHECK(!r->after_destroy && r->view == v);
  r->ask_gones++;
}

static void on_close_asked(void *ctx, iv_web_view v) {
  CHECK(GetCurrentThreadId() == g_ui_thread && !g_inside);
  Rec *r = (Rec *)ctx;
  CHECK(!r->after_destroy && r->view == v);
  r->closes++;
}

static iv_web_callbacks make_cbs(Rec *r, bool with_popup);

static int32_t on_popup(void *ctx, iv_web_view opener, const iv_web_popup_request *req, iv_web_popup *pop) {
  CHECK(GetCurrentThreadId() == g_ui_thread && !g_inside);
  Rec *r = (Rec *)ctx;
  CHECK(!r->after_destroy && r->view == opener && req->view != 0 && pop->place != NULL);
  r->popups++;
  if (r->destroy_opener_in_popup) {
    if (r->popup_rec) {
      Rec *c = r->popup_rec;
      c->view = req->view;
      static iv_web_callbacks dead_cb;
      dead_cb = make_cbs(c, false);
      pop->visible = 1;
      pop->parent = r->popup_parent ? r->popup_parent : g_win;
      pop->place->width = 200;
      pop->place->height = 150;
      pop->callbacks = &dead_cb;
    }
    CHECK(iv_web_destroy(r->view) == IV_WEB_OK);
    r->after_destroy = true;
    return 1;
  }
  if (!r->popup_rec) return 0;
  Rec *c = r->popup_rec;
  c->view = req->view;
  static iv_web_callbacks child_cb;
  child_cb = make_cbs(c, false);
  if (r->popup_bad_abi) child_cb.abi_version = 99;
  pop->visible = 1;
  pop->parent = r->popup_parent ? r->popup_parent : g_win;
  static iv_web_place custom_place;
  if (r->popup_null_place) {
    pop->place = NULL;
  } else if (r->popup_custom_place) {
    custom_place = {sizeof custom_place};
    custom_place.x = 12;
    custom_place.y = 14;
    custom_place.width = 222;
    custom_place.height = 144;
    pop->place = &custom_place;
  } else {
    pop->place->x = 10;
    pop->place->y = 10;
    pop->place->width = 200;
    pop->place->height = 150;
  }
  pop->callbacks = &child_cb;
  pop->background_rgba = 0xFFFFFFFFu;
  return 1;
}

static iv_web_callbacks make_cbs(Rec *r, bool with_popup) {
  iv_web_callbacks cb = {};
  cb.struct_size = sizeof cb;
  cb.abi_version = IV_WEB_ABI_V1;
  cb.context = r;
  cb.state = on_state;
  cb.opened = on_opened;
  cb.navigate = on_navigate;
  cb.new_window = on_new_window;
  cb.ask = on_ask;
  cb.ask_gone = on_ask_gone;
  cb.popup = with_popup ? on_popup : NULL;
  cb.close_asked = on_close_asked;
  return cb;
}

static iv_web_result create_view(Rec *r, HWND parent, iv_web_store s, const std::string &url,
                                 const std::function<void(iv_web_options &)> &edit = nullptr,
                                 bool with_popup = false) {
  iv_web_place pl = {sizeof pl};
  pl.width = 300;
  pl.height = 200;
  iv_web_callbacks cb = make_cbs(r, with_popup);
  iv_web_options o = {sizeof o};
  o.visible = 1;
  o.parent = parent;
  o.store = s;
  o.place = &pl;
  o.url = TS(url);
  o.background_rgba = 0xFFFFFFFFu;
  o.callbacks = &cb;
  if (edit) edit(o);
  return IN_CALL(iv_web_create(&o, &r->view));
}

static void destroy_rec(Rec &r) {
  if (!r.view || r.after_destroy) return;
  OK(iv_web_destroy(r.view));
  r.after_destroy = true;
}

// ---- Test checks ----

static void check_args(void) {
  CHECK((iv_web_capabilities() & IV_WEB_CAN_SHOW) != 0);
  CHECK((iv_web_capabilities() & IV_WEB_CAN_KEEP) != 0);
  CHECK((iv_web_capabilities() & IV_WEB_KEYS_BEFORE_PAGE) != 0);
  CHECK((iv_web_capabilities() & IV_WEB_CAN_POPUP) != 0);
  CHECK((iv_web_ask_kinds() & (IV_WEB_ASK_ALERT | IV_WEB_ASK_CONFIRM | IV_WEB_ASK_PROMPT | IV_WEB_ASK_DOWNLOAD)) != 0);

  // Double init refused
  iv_web_config bad = {sizeof bad, IV_WEB_ABI_V1, NULL, TS(g_data_dir_u8), {}, on_log};
  CHECK(IN_CALL(iv_web_init(&bad)) == IV_WEB_INVALID);

  // Wrong thread refused
  iv_web_result wt = IV_WEB_OK;
  std::thread([&]() { wt = iv_web_store_close(9999); }).join();
  CHECK(wt == IV_WEB_WRONG_THREAD);

  // Bad store options
  iv_web_store s = 0;
  iv_web_store_options empty_p = {sizeof empty_p, 1, T("")};
  CHECK(IN_CALL(iv_web_store_open(&empty_p, &s)) == IV_WEB_INVALID);
  CHECK(IN_CALL(iv_web_store_close(123456)) == IV_WEB_GONE);

  // Unsupported ask kind, zero store, NaN/negative place, invalid cookies
  s = open_store("args", 0);
  Rec r;
  CHECK(create_view(&r, g_win, 0, "about:blank") == IV_WEB_INVALID);
  CHECK(create_view(&r, g_win, s, "about:blank", [](iv_web_options &o) { o.asks = IV_WEB_ASK_FILES; }) ==
        IV_WEB_UNSUPPORTED);
  iv_web_place bad_pl = {sizeof bad_pl};
  bad_pl.width = nan("");
  bad_pl.height = 100;
  CHECK(create_view(&r, g_win, s, "about:blank", [&](iv_web_options &o) { o.place = &bad_pl; }) == IV_WEB_INVALID);
  bad_pl.width = 100;
  bad_pl.radii[0] = -1;
  CHECK(create_view(&r, g_win, s, "about:blank", [&](iv_web_options &o) { o.place = &bad_pl; }) == IV_WEB_INVALID);
  bad_pl.radii[0] = 0;
  bad_pl.clip_width = -5;
  CHECK(create_view(&r, g_win, s, "about:blank", [&](iv_web_options &o) { o.place = &bad_pl; }) == IV_WEB_INVALID);

  std::string nul_url("https://example.test/\0x", 23);
  CHECK(create_view(&r, g_win, s, nul_url) == IV_WEB_INVALID);

  iv_web_cookie bad_ck = make_cookie("bad", "1");
  bad_ck.expires_unix = nan("");
  CHECK(IN_CALL(iv_web_cookies_set(s, &bad_ck, 1, on_done, NULL, NULL)) == IV_WEB_INVALID);
  bad_ck = make_cookie("bad", "1");
  bad_ck.path = T("noslash");
  CHECK(IN_CALL(iv_web_cookies_set(s, &bad_ck, 1, on_done, NULL, NULL)) == IV_WEB_INVALID);
  bad_ck = make_cookie("bad", "1");
  bad_ck.same_site = IV_WEB_SAME_SITE_NONE;
  bad_ck.secure = 0;
  CHECK(IN_CALL(iv_web_cookies_set(s, &bad_ck, 1, on_done, NULL, NULL)) == IV_WEB_INVALID);
  OK(iv_web_store_close(s));
}

static void check_load_and_destroy(void) {
  iv_web_store s = open_store("load", 0);
  Rec r;
  r.nest = true;
  OK(create_view(&r, g_win, s, at("/p1")));
  CHECK(pump_until(20.0, [&] { return r.opened == 1 && !r.st.loading && r.url.find("/p1") != std::string::npos; }));
  CHECK(r.opened_err == IV_WEB_ERROR_NONE && r.title.find("/p1|") != std::string::npos);

  // Navigate to p2, redirect, back/forward, data: URL, cancel
  OK(iv_web_load(r.view, TS(at("/redir"))));
  CHECK(pump_until(15.0, [&] { return !r.st.loading && r.url.find("/landed") != std::string::npos; }));
  CHECK(r.st.can_go_back == 1);
  OK(iv_web_go(r.view, -1));
  CHECK(pump_until(15.0, [&] { return !r.st.loading && r.url.find("/p1") != std::string::npos; }));
  OK(iv_web_go(r.view, 1));
  CHECK(pump_until(15.0, [&] { return !r.st.loading && r.url.find("/landed") != std::string::npos; }));

  // data: URL
  OK(iv_web_load(r.view, T("data:text/html,<title>data-ok</title>hi")));
  CHECK(pump_until(15.0, [&] { return r.title == "data-ok"; }));

  // cancel navigation
  r.cancel_nav = 1;
  int nav_before = r.navigates;
  OK(iv_web_load(r.view, TS(at("/blocked"))));
  CHECK(pump_until(10.0, [&] { return r.navigates > nav_before; }));
  rest_sec(0.2);
  CHECK(r.title == "data-ok" && r.st.error == IV_WEB_ERROR_NONE);
  r.cancel_nav = 0;

  // zoom & reload
  OK(iv_web_set_zoom(r.view, 1.5));
  OK(iv_web_reload(r.view, 1));

  // Refused URL on iv_web_load reports IV_WEB_ERROR_LOAD; embedded NUL returns IV_WEB_INVALID
  std::string nul_u("https://127.0.0.1/\0a", 20);
  CHECK(IN_CALL(iv_web_load(r.view, TS(nul_u))) == IV_WEB_INVALID);
  OK(iv_web_load(r.view, T("not a url")));
  CHECK(pump_until(10.0, [&] { return r.st.error == IV_WEB_ERROR_LOAD; }));
  destroy_rec(r);
  CHECK(IN_CALL(iv_web_load(r.view, T("about:blank"))) == IV_WEB_GONE);

  // Refused URL on initial iv_web_create reports opened(IV_WEB_ERROR_LOAD)
  Rec badu;
  OK(create_view(&badu, g_win, s, "not a url"));
  CHECK(pump_until(20.0, [&] { return badu.opened == 1; }));
  CHECK(badu.opened_err == IV_WEB_ERROR_LOAD);
  destroy_rec(badu);

  // Destroy inside callbacks (state, opened, navigate)
  for (int mode : {D_OPENED, D_STATE, D_NAV}) {
    Rec d;
    d.destroy_in = mode;
    OK(create_view(&d, g_win, s, at("/d")));
    CHECK(pump_until(20.0, [&] { return d.after_destroy; }));
    rest_sec(0.2);
  }
  OK(iv_web_store_close(s));
}

static void check_cookies(void) {
  iv_web_store a = open_store("c1", 0), again = open_store("c1", 0), b = open_store("c2", 0);
  iv_web_cookie cs[2] = {make_cookie("first", "1"), make_cookie("second", "2")};
  cs[1].http_only = 1;
  cs[1].same_site = IV_WEB_SAME_SITE_STRICT;
  cs[1].expires_unix = 2000000000.0;

  // Initial cookies (including same_site=UNSPECIFIED async path) + immediate iv_web_load("/then") must land on /then
  Rec r, q, n;
  cs[0].same_site = IV_WEB_SAME_SITE_UNSPECIFIED;
  OK(create_view(&r, g_win, a, at("/first"), [&](iv_web_options &o) {
    o.cookies = cs;
    o.cookie_count = 2;
  }));
  OK(iv_web_load(r.view, TS(at("/then"))));
  CHECK(pump_until(20.0, [&] { return r.opened == 1 && !r.st.loading && r.title.find("/then|") != std::string::npos; }));
  CHECK(r.title.find("first=1") != std::string::npos);
  OK(create_view(&q, g_win, again, at("/again")));
  OK(create_view(&n, g_win, b, at("/other")));
  CHECK(pump_until(20.0, [&] { return q.opened == 1 && n.opened == 1 && !q.st.loading && !n.st.loading; }));
  CHECK(q.title.find("second=2") != std::string::npos);
  CHECK(n.title.find("|none") != std::string::npos);

  Got g = cookies_at(a, at("/x"));
  CHECK(g.count == 2 && g.all.find("first=1;") != std::string::npos && g.all.find("second=2;") != std::string::npos);
  CHECK(cookies_at(b, at("/x")).count == 0);

  // iv_web_cookies_delete removes one cookie, leaves sibling untouched
  iv_web_cookie_key dk = {sizeof dk, T("first"), T("127.0.0.1"), T("/")};
  Got w;
  OK(iv_web_cookies_delete(a, &dk, 1, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  g = cookies_at(a, at("/x"));
  CHECK(g.count == 1 && g.all.find("first=1;") == std::string::npos && g.all.find("second=2;") != std::string::npos);

  // Host-only vs .domain cookies are distinct under iv_web_cookies_delete
  iv_web_cookie hd[2] = {make_cookie("hd", "host"), make_cookie("hd", "dom")};
  hd[0].domain = T("example.test");
  hd[0].host_only = 1;
  hd[1].domain = T("example.test");
  hd[1].host_only = 0;
  w = Got{};
  OK(iv_web_cookies_set(a, hd, 2, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  CHECK(cookies_at(a, "https://example.test/").count == 2);
  iv_web_cookie_key del_host = {sizeof del_host, T("hd"), T("example.test"), T("/")};
  w = Got{};
  OK(iv_web_cookies_delete(a, &del_host, 1, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  g = cookies_at(a, "https://example.test/");
  CHECK(g.count == 1 && g.all.find("hd=dom;") != std::string::npos);
  iv_web_cookie_key del_dom = {sizeof del_dom, T("hd"), T(".example.test"), T("/")};
  w = Got{};
  OK(iv_web_cookies_delete(a, &del_dom, 1, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  CHECK(cookies_at(a, "https://example.test/").count == 0);

  // CHIPS partitioned cookies: cross-partition read/write/delete isolation + old-size ABI + bad stride rejection
  iv_web_cookie_key bad_cross = {sizeof bad_cross, T("x"), T("example.test"), T("/"), {NULL, 0}, 1};
  CHECK(IN_CALL(iv_web_cookies_delete(a, &bad_cross, 1, on_done, &w, NULL)) == IV_WEB_INVALID);
  iv_web_cookie_key mixed_k[2] = {del_dom, del_dom};
  mixed_k[1].struct_size = (uint32_t)(offsetof(iv_web_cookie_key, path) + sizeof(iv_web_text));
  CHECK(IN_CALL(iv_web_cookies_delete(a, mixed_k, 2, on_done, &w, NULL)) == IV_WEB_INVALID);

  iv_web_cookie ch[3] = {make_cookie("chip", "plain"), make_cookie("chip", "partA"), make_cookie("chip", "partB")};
  for (int i = 0; i < 3; i++) {
    ch[i].domain = T("example.test");
    ch[i].secure = 1;
    ch[i].same_site = IV_WEB_SAME_SITE_NONE;
  }
  ch[1].partition_site = T("https://top-a.test");
  ch[1].partition_cross_site_ancestor = 0;
  ch[2].partition_site = T("https://top-b.test");
  ch[2].partition_cross_site_ancestor = 1;
  w = Got{};
  OK(iv_web_cookies_set(a, ch, 3, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  g = cookies_at(a, "https://example.test/");
  CHECK(g.count == 3 && g.all.find("chip=plain;") != std::string::npos &&
        g.all.find("chip=partA@https://top-a.test:0;") != std::string::npos &&
        g.all.find("chip=partB@https://top-b.test:1;") != std::string::npos);

  // Old-size struct_size deletes ONLY the unpartitioned cookie, leaving both partitioned cookies intact
  struct OldCookieKey {
    uint32_t struct_size;
    iv_web_text name, domain, path;
  };
  OldCookieKey old_del = {sizeof old_del, T("chip"), T("example.test"), T("/")};
  w = Got{};
  OK(iv_web_cookies_delete(a, (const iv_web_cookie_key *)&old_del, 1, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  g = cookies_at(a, "https://example.test/");
  CHECK(g.count == 2 && g.all.find("chip=plain;") == std::string::npos &&
        g.all.find("chip=partA@https://top-a.test:0;") != std::string::npos &&
        g.all.find("chip=partB@https://top-b.test:1;") != std::string::npos);

  // Deleting top-a with uppercase domain leaves top-b intact (case-insensitive domain delete)
  iv_web_cookie_key del_pa = {sizeof del_pa, T("chip"), T("EXAMPLE.TEST"), T("/"), T("https://top-a.test"), 0};
  w = Got{};
  OK(iv_web_cookies_delete(a, &del_pa, 1, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  g = cookies_at(a, "https://example.test/");
  CHECK(g.count == 1 && g.all.find("chip=partA@") == std::string::npos &&
        g.all.find("chip=partB@https://top-b.test:1;") != std::string::npos);

  // Deleting top-b clears the last one
  iv_web_cookie_key del_pb = {sizeof del_pb, T("chip"), T("example.test"), T("/"), T("https://top-b.test"), 1};
  w = Got{};
  OK(iv_web_cookies_delete(a, &del_pb, 1, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  CHECK(cookies_at(a, "https://example.test/").count == 0);

  // Old-size iv_web_cookie (omitting partition_site) accepted by iv_web_cookies_set and deleted by uppercase domain
  struct OldCookie {
    uint32_t struct_size;
    int32_t host_only, secure, http_only, same_site;
    double expires_unix;
    iv_web_text name, value, domain, path;
  };
  OldCookie old_ck = {sizeof old_ck, 1, 0, 0, IV_WEB_SAME_SITE_LAX, 0.0, T("legacy"), T("ok"), T("example.test"), T("/")};
  w = Got{};
  OK(iv_web_cookies_set(a, (const iv_web_cookie *)&old_ck, 1, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  CHECK(cookies_at(a, "https://example.test/").all.find("legacy=ok;") != std::string::npos);
  iv_web_cookie_key del_leg = {sizeof del_leg, T("legacy"), T("EXAMPLE.TEST"), T("/")};
  w = Got{};
  OK(iv_web_cookies_delete(a, &del_leg, 1, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  CHECK(cookies_at(a, "https://example.test/").count == 0);

  // Store clear during in-flight create closes the view and prevents resurrection
  iv_web_store infl = open_store("inflight-clear", 0);
  Rec infl_v;
  OK(create_view(&infl_v, g_win, infl, at("/inflight")));
  w = Got{};
  OK(iv_web_store_clear(infl, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1 && infl_v.opened == 1; }));
  CHECK(w.res == IV_WEB_OK && infl_v.opened_err == IV_WEB_ERROR_STORE_CLEARED);
  rest_sec(0.3);
  CHECK(infl_v.st.error == IV_WEB_ERROR_STORE_CLEARED && infl_v.title.empty());
  destroy_rec(infl_v);
  OK(iv_web_store_close(infl));

  // Deleting missing key is OK; invalid key is refused
  w = Got{};
  OK(iv_web_cookies_delete(a, &dk, 1, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
  iv_web_cookie_key badk = {sizeof badk, T(""), T("127.0.0.1"), T("/")};
  CHECK(IN_CALL(iv_web_cookies_delete(a, &badk, 1, on_done, &w, NULL)) == IV_WEB_INVALID);

  // Cancel request
  Got no;
  iv_web_request rq = 0;
  OK(iv_web_cookies_for_url(a, TS(at("/")), on_cookies, &no, &rq));
  OK(iv_web_cancel(rq));
  CHECK(IN_CALL(iv_web_cancel(rq)) == IV_WEB_GONE);

  // Clear store closes its views with IV_WEB_ERROR_STORE_CLEARED, leaves other stores untouched
  w = Got{};
  OK(iv_web_store_clear(again, on_done, &w, NULL));
  CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK && no.done == 0);
  CHECK(pump_until(5.0, [&] { return r.st.error == IV_WEB_ERROR_STORE_CLEARED && q.st.error == IV_WEB_ERROR_STORE_CLEARED; }));
  CHECK(n.st.error == IV_WEB_ERROR_NONE);
  CHECK(cookies_at(a, at("/x")).count == 0);

  destroy_rec(r);
  destroy_rec(q);
  destroy_rec(n);
  OK(iv_web_store_close(a));
  OK(iv_web_store_close(again));
  OK(iv_web_store_close(b));
}

static void check_processes(void) {
  OK(iv_web_shutdown());
  CHECK(pump_until(20.0, [&] { return count_child_engines() == 0; }));
  init_mod();

  for (int persistent = 0; persistent <= 1; persistent++) {
    std::string sname = "proc-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(persistent);
    iv_web_store s = open_store(sname.c_str(), persistent);
    rest_sec(0.2);
    CHECK(count_child_engines() == 0);

    // Cookies alone, no view
    iv_web_cookie c = make_cookie("alone", persistent ? "pers-val" : "SECRET_EPH_MARKER_9921");
    c.expires_unix = 2000000000.0;
    Got w;
    OK(iv_web_cookies_set(s, &c, 1, on_done, &w, NULL));
    CHECK(pump_until(20.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
    CHECK(count_child_engines() > 0);
    OK(iv_web_store_close(s));
    CHECK(pump_until(25.0, [&] { return count_child_engines() == 0; }));
    printf("  %s store, cookies alone: %d left\n", persistent ? "persistent" : "per-run", count_child_engines());

    if (!persistent) {
      // Confirm InPrivate store wrote no secret marker to disk
      CHECK(!dir_contains_bytes(g_data_dir_w, "SECRET_EPH_MARKER_9921"));
    }

    // Reopen store: persistent keeps cookie, non-persistent does not
    s = open_store(sname.c_str(), persistent);
    Got g = cookies_at(s, at("/"));
    CHECK(g.count == (size_t)(persistent ? 1 : 0));

    if (persistent) {
      // Persistent delete persists across close & reopen
      iv_web_cookie c2 = make_cookie("keep", "2");
      c2.expires_unix = 2000000000.0;
      w = Got{};
      OK(iv_web_cookies_set(s, &c2, 1, on_done, &w, NULL));
      CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
      iv_web_cookie_key dk = {sizeof dk, T("alone"), T("127.0.0.1"), T("/")};
      w = Got{};
      OK(iv_web_cookies_delete(s, &dk, 1, on_done, &w, NULL));
      CHECK(pump_until(15.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
      OK(iv_web_store_close(s));
      CHECK(pump_until(25.0, [&] { return count_child_engines() == 0; }));
      s = open_store(sname.c_str(), 1);
      g = cookies_at(s, at("/"));
      CHECK(g.count == 1 && g.all.find("alone=") == std::string::npos && g.all.find("keep=2;") != std::string::npos);
    }

    // View opened, store closed before view, then view destroyed -> 0 processes
    Rec r;
    OK(create_view(&r, g_win, s, at("/v")));
    OK(iv_web_store_close(s));
    CHECK(pump_until(20.0, [&] { return r.opened == 1 && count_child_engines() > 0; }));
    destroy_rec(r);
    CHECK(pump_until(25.0, [&] { return count_child_engines() == 0; }));
    printf("  %s store, a view: %d left\n", persistent ? "persistent" : "per-run", count_child_engines());

    if (persistent) {
      s = open_store(sname.c_str(), 1);
      w = Got{};
      OK(iv_web_store_clear(s, on_done, &w, NULL));
      CHECK(pump_until(20.0, [&] { return w.done == 1; }) && w.res == IV_WEB_OK);
      CHECK(cookies_at(s, at("/")).count == 0);
      OK(iv_web_store_close(s));
      CHECK(pump_until(25.0, [&] { return count_child_engines() == 0; }));
    }
  }
}

static void check_place_and_reparent(void) {
  iv_web_store s = open_store("place", 0);
  // Hidden view loads in background
  Rec h;
  OK(create_view(&h, g_win, s, at("/hidden"), [](iv_web_options &o) {
    o.visible = 0;
    o.background_playback = 1;
    o.muted = 1;
  }));
  CHECK(pump_until(20.0, [&] { return h.opened == 1 && h.title.find("/hidden") != std::string::npos; }));
  HWND nh = (HWND)iv_web_native_view(h.view);
  CHECK(nh != NULL && !IsWindowVisible(nh));
  OK(iv_web_set_visible(h.view, 1));
  CHECK(IsWindowVisible(nh));

  // Hard & soft corners, clip, order, reparent
  iv_web_place pl = {sizeof pl};
  pl.x = 20;
  pl.y = 30;
  pl.width = 240;
  pl.height = 160;
  pl.radii[0] = 16;
  pl.radii[1] = 16;
  pl.radii[2] = 16;
  pl.radii[3] = 16;
  pl.clip_x = 0;
  pl.clip_y = 0;
  pl.clip_width = 200;
  pl.clip_height = 140;
  OK(iv_web_set_place(h.view, &pl));
  RECT rbox = {};
  CHECK(GetWindowRgnBox(nh, &rbox) != ERROR);
  pl.clip_width = 0;
  pl.clip_height = 0;
  OK(iv_web_set_place(h.view, &pl));
  RECT rc = {};
  GetWindowRect(nh, &rc);
  CHECK(rc.right - rc.left == 240 && rc.bottom - rc.top == 160);

  // Reparent to g_win2
  OK(iv_web_set_parent(h.view, g_win2, &pl));
  CHECK(GetParent(nh) == g_win2);
  OK(iv_web_parent_moved(g_win2));

  // Second view for order check (destroyed immediately while controller creation is still in flight)
  Rec b;
  OK(create_view(&b, g_win2, s, "about:blank", [](iv_web_options &o) { o.soft_corners = 1; }));
  HWND nb = (HWND)iv_web_native_view(b.view);
  CHECK(nb != NULL);
  CHECK(IN_CALL(iv_web_set_order(h.view, nh, 1)) == IV_WEB_INVALID);
  OK(iv_web_set_order(h.view, nb, 1));
  OK(iv_web_set_order(h.view, nb, -1));
  OK(iv_web_set_order(h.view, NULL, 1));
  OK(iv_web_set_order(h.view, NULL, -1));

  destroy_rec(h);
  destroy_rec(b);
  OK(iv_web_store_close(s));
}

static void check_asks_and_popups(void) {
  iv_web_store s = open_store("asks", 0);

  // Dialog asks taken
  Rec d;
  OK(create_view(&d, g_win, s, at("/dialog"), [](iv_web_options &o) {
    o.asks = IV_WEB_ASK_CONFIRM | IV_WEB_ASK_PROMPT;
  }));
  CHECK(pump_until(20.0, [&] { return d.title == "res:true:typed"; }));
  destroy_rec(d);

  // Dialog asks NOT taken -> default (confirm=false, prompt=null)
  Rec d2;
  OK(create_view(&d2, g_win, s, at("/dialog")));
  CHECK(pump_until(20.0, [&] { return d2.title == "res:false:null"; }));
  destroy_rec(d2);

  // Download ask taken (also checks NUL path rejection in on_ask)
  Rec dl;
  dl.dl_path = g_data_dir_u8 + "\\downloaded.bin";
  OK(create_view(&dl, g_win, s, at("/dl"), [](iv_web_options &o) { o.asks = IV_WEB_ASK_DOWNLOAD; }));
  CHECK(pump_until(20.0, [&] { return dl.asks >= 1 && dl.last_ask_kind == IV_WEB_ASK_DOWNLOAD; }));
  std::wstring dlw = g_data_dir_w + L"\\downloaded.bin";
  CHECK(pump_until(15.0, [&] { return GetFileAttributesW(dlw.c_str()) != INVALID_FILE_ATTRIBUTES; }));
  destroy_rec(dl);

  // Popup with custom place pointer + close_asked
  Rec opener, child;
  opener.popup_rec = &child;
  opener.popup_parent = g_win;
  opener.popup_custom_place = true;
  OK(create_view(&opener, g_win, s, at("/popup_host"), nullptr, true));
  CHECK(pump_until(20.0, [&] { return opener.popups == 1 && child.closes >= 1; }));
  HWND ch = (HWND)iv_web_native_view(child.view);
  RECT crc = {};
  CHECK(ch != NULL && GetWindowRect(ch, &crc) && crc.right - crc.left == 222 && crc.bottom - crc.top == 144);
  destroy_rec(child);
  destroy_rec(opener);

  // Popup with bad abi_version must not invoke rejected child callbacks
  Rec opener_bad, child_bad;
  opener_bad.popup_rec = &child_bad;
  opener_bad.popup_parent = g_win;
  opener_bad.popup_bad_abi = true;
  OK(create_view(&opener_bad, g_win, s, at("/popup_host"), nullptr, true));
  CHECK(pump_until(20.0, [&] { return opener_bad.popups == 1; }));
  rest_sec(0.3);
  CHECK(child_bad.opened == 0 && child_bad.states == 0);
  destroy_rec(child_bad);
  destroy_rec(opener_bad);

  // Popup with NULL place must fail with IV_WEB_ERROR_CREATE
  Rec opener_np, child_np;
  opener_np.popup_rec = &child_np;
  opener_np.popup_parent = g_win;
  opener_np.popup_null_place = true;
  OK(create_view(&opener_np, g_win, s, at("/popup_host"), nullptr, true));
  CHECK(pump_until(20.0, [&] { return opener_np.popups == 1 && child_np.opened == 1; }));
  CHECK(child_np.opened_err == IV_WEB_ERROR_CREATE);
  destroy_rec(child_np);
  destroy_rec(opener_np);

  // Download ask survives navigation
  Rec dlnav;
  dlnav.dl_path = g_data_dir_u8 + "\\downloaded_nav.bin";
  dlnav.hold_dl = true;
  OK(create_view(&dlnav, g_win, s, at("/dl"), [](iv_web_options &o) { o.asks = IV_WEB_ASK_DOWNLOAD; }));
  CHECK(pump_until(20.0, [&] { return dlnav.asks >= 1 && dlnav.last_ask_kind == IV_WEB_ASK_DOWNLOAD; }));
  uint64_t dl_id = dlnav.last_ask_id;
  OK(iv_web_load(dlnav.view, TS(at("/after_dl"))));
  CHECK(pump_until(15.0, [&] { return dlnav.title.find("/after_dl") != std::string::npos; }));
  CHECK(dlnav.ask_gones == 0);
  iv_web_answer_values dl_ans = {sizeof dl_ans};
  iv_web_text dl_p = TS(dlnav.dl_path);
  dl_ans.yes = 1;
  dl_ans.paths = &dl_p;
  dl_ans.path_count = 1;
  OK(iv_web_answer(dlnav.view, dl_id, &dl_ans));
  std::wstring dlnw = g_data_dir_w + L"\\downloaded_nav.bin";
  CHECK(pump_until(15.0, [&] { return GetFileAttributesW(dlnw.c_str()) != INVALID_FILE_ATTRIBUTES; }));
  destroy_rec(dlnav);

  // Destroy opener inside popup callback and return nonzero: child handle is registered & opened(IV_WEB_ERROR_CREATE)
  Rec opener2, child2;
  opener2.popup_rec = &child2;
  opener2.popup_parent = g_win;
  opener2.destroy_opener_in_popup = true;
  OK(create_view(&opener2, g_win, s, at("/popup_host"), nullptr, true));
  CHECK(pump_until(20.0, [&] { return opener2.popups == 1 && opener2.after_destroy && child2.opened == 1; }));
  CHECK(child2.opened_err == IV_WEB_ERROR_CREATE);
  destroy_rec(child2);
  rest_sec(0.3);

  OK(iv_web_store_close(s));
}

static iv_web_result g_shut_inside = IV_WEB_OK;
static void on_shut_inside(void *ctx, iv_web_request q, iv_web_result r) {
  on_done(ctx, q, r);
  g_shut_inside = iv_web_shutdown();
}

static void check_shutdown(void) {
  iv_web_store s = open_store("shut", 0);
  Got in;
  iv_web_cookie c = make_cookie("a", "b");
  OK(iv_web_cookies_set(s, &c, 1, on_shut_inside, &in, NULL));
  CHECK(pump_until(15.0, [&] { return in.done == 1; }) && g_shut_inside == IV_WEB_INVALID);
  Rec r;
  OK(create_view(&r, g_win, s, at("/end")));
  OK(iv_web_shutdown());
  r.after_destroy = true;
  CHECK(IN_CALL(iv_web_load(r.view, T("about:blank"))) == IV_WEB_GONE);
  CHECK(iv_web_native_view(r.view) == NULL);
  init_mod();
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);
  g_ui_thread = GetCurrentThreadId();
  OleInitialize(NULL);

  int part = 0;
  for (int i = 1; i < argc; i++) {
    if (!strncmp(argv[i], "--part=", 7)) part = atoi(argv[i] + 7);
    else if (!strcmp(argv[i], "--part") && i + 1 < argc) part = atoi(argv[++i]);
  }

  wchar_t tmp[MAX_PATH];
  GetTempPathW(MAX_PATH, tmp);
  g_data_dir_w = std::wstring(tmp) + L"iv-webview-test-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                 std::to_wstring(part);
  int u8len = WideCharToMultiByte(CP_UTF8, 0, g_data_dir_w.c_str(), (int)g_data_dir_w.size(), NULL, 0, NULL, NULL);
  g_data_dir_u8.assign((size_t)(u8len > 0 ? u8len : 0), '\0');
  if (u8len > 0)
    WideCharToMultiByte(CP_UTF8, 0, g_data_dir_w.c_str(), (int)g_data_dir_w.size(), &g_data_dir_u8[0], u8len, NULL,
                        NULL);

  WNDCLASSW wc = {};
  wc.hInstance = GetModuleHandleW(NULL);
  wc.lpfnWndProc = DefWindowProcW;
  wc.lpszClassName = L"IvWebViewTestParent";
  RegisterClassW(&wc);
  g_win = CreateWindowExW(WS_EX_NOACTIVATE, L"IvWebViewTestParent", L"p1", WS_OVERLAPPEDWINDOW, 40, 40, 640, 480, NULL,
                          NULL, wc.hInstance, NULL);
  g_win2 = CreateWindowExW(WS_EX_NOACTIVATE, L"IvWebViewTestParent", L"p2", WS_OVERLAPPEDWINDOW, 100, 100, 640, 480,
                           NULL, NULL, wc.hInstance, NULL);
  ShowWindow(g_win, SW_SHOWNOACTIVATE);
  ShowWindow(g_win2, SW_SHOWNOACTIVATE);

  server_start();
  init_mod();

  struct Entry {
    const char *name;
    void (*fn)(void);
    int part;
  };
  static const Entry checks[] = {
      {"args", check_args, 1},
      {"load_and_destroy", check_load_and_destroy, 1},
      {"cookies", check_cookies, 2},
      {"shutdown", check_shutdown, 2},
      {"place_and_reparent", check_place_and_reparent, 3},
      {"server_idle_socket", check_server_idle_socket, 3},
      {"asks_and_popups", check_asks_and_popups, 3},
      {"processes", check_processes, 4},
  };

  for (const auto &e : checks) {
    if (part && e.part != part) continue;
    g_step = e.name;
    g_logs.clear();
    int before = g_failed;
    double t0 = now_ms();
    e.fn();
    printf("win_webview_test: %s %.1f s\n", e.name, (now_ms() - t0) / 1000.0);
    if (g_failed > before) printf("logs:\n%s\n", g_logs.c_str());
  }

  g_step = "end";
  OK(iv_web_shutdown());
  CHECK(pump_until(25.0, [&] { return count_child_engines() == 0; }));

  DestroyWindow(g_win);
  DestroyWindow(g_win2);
  server_stop();
  OleUninitialize();

  printf(g_failed ? "win_webview_test: %d FAILED\n" : "win_webview_test: ok\n", g_failed);
  return g_failed ? 1 : 0;
}
