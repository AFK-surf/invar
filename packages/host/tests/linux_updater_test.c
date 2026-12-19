// Native unit test for Linux slot-trial updater host hooks (`linux_update.h` + `linux_life.h` path helper).
#define _POSIX_C_SOURCE 200809L
#include <arpa/inet.h>
#include <assert.h>
#include <errno.h>
#include <glib.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <unistd.h>

#include "mini_json.h"

// Minimal host stubs required by `linux_update.h` without GTK4/display startup.
typedef uint16_t *moonbit_string_t;
typedef void (*mb_outside_fn)(int32_t kind, int32_t id, int32_t value);
enum { MB_OUTSIDE_UPDATE = 7 };

static moonbit_string_t moonbit_make_string_raw(int32_t len) {
  uint16_t *p = (uint16_t *)calloc((size_t)(len + 1), sizeof(uint16_t));
  return p;
}

static char test_app_id[128] = "dev.invar.updater_test";
static int wake_calls = 0;
static int schedule_calls = 0;
static int quit_calls = 0;

static const char *app_id(void) { return test_app_id; }
static void mb_app_wake(void) { wake_calls++; }
static void schedule(void) { schedule_calls++; }
static void away_frame_soon(void) {}  // (linux_app.c: the frame built while no window is on the screen)
static void quit_now(void) { quit_calls++; }
static int app_link(const char *s) { return s && !strncmp(s, "myapp:", 6); }
static int window_run(void) { return 0; }
static int life_quitting = 0;  // (linux_life.h: quitting)

static char *utf8(moonbit_string_t s) { return g_strdup(s ? (const char *)s : ""); }
static moonbit_string_t mstr(const char *s) {
  size_t n = s ? strlen(s) : 0;
  uint16_t *p = moonbit_make_string_raw((int32_t)n);
  for (size_t i = 0; i < n; i++) p[i] = (unsigned char)s[i];
  return p;
}
static void json_put(GString *b, const char *s) {
  if (s) g_string_append(b, s);
}

static int said_retrying = 0;
#define UPDATE_SAID(phase) (strcmp((phase), "retrying") ? (void)0 : (void)said_retrying++)

#include "linux_slot_path.h"
#include "linux_update.h"

static void write_text_file(const char *path, const char *content) {
  char *dir = g_path_get_dirname(path);
  assert(g_mkdir_with_parents(dir, 0700) == 0);
  g_free(dir);
  GError *err = NULL;
  assert(g_file_set_contents(path, content, -1, &err));
  assert(err == NULL);
}

static void test_build_from_filename(void) {
  assert(update_build_from_filename("invar-app-0.1.2042-x64-linux.tar.gz") == 2042);
  assert(update_build_from_filename("invar-app-0.1.2043-arm64-linux.tar.gz") == 2043);
  assert(update_build_from_filename("invar-app-99-x64-linux.tar.gz") == 99);
  assert(update_build_from_filename("invar-app-7-x64-linux.tar.gz") == 0);      // < 2 digits rejected
  assert(update_build_from_filename("invar-app-2042-x64-win.exe") == 0);       // wrong OS
  assert(update_build_from_filename("invar-app-abc2042-x64-linux.tar.gz") == 0); // bad delimiter
  assert(update_build_from_filename("") == 0);
  assert(update_build_from_filename(NULL) == 0);
}

static void test_slot_launcher_resolution(const char *tmp) {
  char *wrapper = g_build_filename(tmp, "root", "app", "demo-app", NULL);
  char *slot_bin = g_build_filename(tmp, "root", "releases", "2042", "demo-app", NULL);
  write_text_file(wrapper, "#!/bin/sh\nexit 0\n");
  assert(chmod(wrapper, 0755) == 0);
  write_text_file(slot_bin, "#!/bin/sh\nexit 0\n");
  assert(chmod(slot_bin, 0755) == 0);

  char out[1280];
  assert(mb_linux_launcher_exec_path_from(slot_bin, out, sizeof out) == 1);
  assert(strcmp(out, wrapper) == 0);

  // Fallback to exe path when wrapper is missing.
  assert(unlink(wrapper) == 0);
  assert(mb_linux_launcher_exec_path_from(slot_bin, out, sizeof out) == 1);
  assert(strcmp(out, slot_bin) == 0);

  g_free(wrapper);
  g_free(slot_bin);
}

static void test_bad_build_and_health_commit(const char *tmp) {
  // Redirect XDG_DATA_HOME into temp directory before calling GLib user data helpers.
  char *xdg_data = g_build_filename(tmp, "xdg_data", NULL);
  assert(g_mkdir_with_parents(xdg_data, 0700) == 0);
  assert(setenv("XDG_DATA_HOME", xdg_data, 1) == 0);
  unsetenv("INVAR_WINDOW");
  unsetenv("INVAR_WINDOW_OF");

  // Fake installed slot executable + VERSION file so `mb_host_app_version()` resolves to 2042.
  char *slot_dir = g_build_filename(xdg_data, test_app_id, "releases", "2042", NULL);
  char *slot_exe = g_build_filename(slot_dir, "demo-app", NULL);
  char *ver_file = g_build_filename(slot_dir, "VERSION", NULL);
  write_text_file(slot_exe, "#!/bin/sh\nexit 0\n");
  assert(chmod(slot_exe, 0755) == 0);
  write_text_file(ver_file, "0.1.2042\n");
  g_free(own_exe);
  own_exe = g_strdup(slot_exe);
  assert(mb_host_app_version() == 2042);

  // Write durable state.json with quarantined badBuilds and active trial for 2042.
  char *state_path = g_build_filename(xdg_data, test_app_id, "updater", "state.json", NULL);
  write_text_file(state_path,
                  "{\"phase\":\"trial\",\"trialBuild\":2042,\"currentBuild\":2041,\"badBuilds\":[2040,2099]}");
  assert(update_is_bad_build(2040) == 1);
  assert(update_is_bad_build(2099) == 1);
  assert(update_is_bad_build(2042) == 0);
  assert(update_is_bad_build(0) == 0);

  // Create a mock updater helper that logs argv + inherited nonce to a file.
  char *helper_log = g_build_filename(tmp, "helper.log", NULL);
  char *helper_bin = g_build_filename(xdg_data, test_app_id, "demo-updater", NULL);
  char *helper_script = g_strdup_printf(
      "#!/bin/sh\n"
      "printf '%%s|%%s|%%s|%%s|%%s|%%s|%%s|%%s\\n' \"$1\" \"$2\" \"$3\" \"$4\" \"$5\" \"$6\" \"$7\" \"$TEST_UPDATER_NONCE\" >> '%s'\n",
      helper_log);
  write_text_file(helper_bin, helper_script);
  assert(chmod(helper_bin, 0755) == 0);
  g_free(helper_script);
  unsetenv("INVAR_UPDATER_BIN");
  assert(setenv("TEST_UPDATER_NONCE", "nonce-xyz-99", 1) == 0);

  char *found = update_find_helper();
  assert(found != NULL && strcmp(found, helper_bin) == 0);
  g_free(found);

  // 1. Before `mb_host_update_mark_ready()`, first-frame hook MUST NOT spawn helper or latch `update_health_sent`.
  update_commit_health_once();
  assert(update_health_sent == 0);
  assert(!g_file_test(helper_log, G_FILE_TEST_EXISTS));

  // 2. Child windows and scripted runs (`INVAR_SCRIPT`) MUST NOT commit health even if app is ready.
  int wakes_before = wake_calls;
  mb_host_update_mark_ready();
  assert(wake_calls == wakes_before + 1);
  assert(setenv("INVAR_WINDOW", "1", 1) == 0);
  update_commit_health_once();
  assert(update_health_sent == 0);
  unsetenv("INVAR_WINDOW");
  assert(setenv("INVAR_SCRIPT", "shot", 1) == 0);
  update_commit_health_once();
  assert(update_health_sent == 0);
  unsetenv("INVAR_SCRIPT");

  // 3. Main window after `mb_host_update_mark_ready()` MUST spawn `commit-health` once with exact args + inherited env.
  update_commit_health_once();
  assert(update_health_sent == 1);
  // Wait up to 3s for detached worker thread to invoke mock helper.
  gchar *log_text = NULL;
  for (int i = 0; i < 60; i++) {
    if (g_file_get_contents(helper_log, &log_text, NULL, NULL) && log_text && strchr(log_text, '\n')) break;
    g_clear_pointer(&log_text, g_free);
    g_usleep(50000);
  }
  assert(log_text != NULL);
  char *expected_sdir = g_build_filename(xdg_data, test_app_id, "updater", NULL);
  char *expected_line = g_strdup_printf("commit-health|--state-dir|%s|--build|2042|--pid|%d|nonce-xyz-99\n",
                                        expected_sdir, (int)getpid());
  assert(strcmp(log_text, expected_line) == 0);
  g_free(expected_line);
  g_free(expected_sdir);
  g_free(log_text);

  // 4. Subsequent frame calls are strictly idempotent (no second spawn).
  update_commit_health_once();
  g_usleep(100000);
  assert(g_file_get_contents(helper_log, &log_text, NULL, NULL));
  int lines = 0;
  for (const char *p = log_text; *p; p++)
    if (*p == '\n') lines++;
  assert(lines == 1);
  assert(quit_calls == 0);
  (void)schedule_calls;
  g_free(log_text);

  // 5. `update_put()` MUST reject missing or mismatched SHA-256 and delete tampered archive.
  char *tampered = g_build_filename(tmp, "tampered.tar.gz", NULL);
  write_text_file(tampered, "corrupted payload");
  char *why = update_put(tampered, "");
  assert(why != NULL && strstr(why, "missing expected SHA-256") != NULL);
  g_free(why);
  why = update_put(tampered, "0000000000000000000000000000000000000000000000000000000000000000");
  assert(why != NULL && strstr(why, "SHA-256") != NULL);
  assert(!g_file_test(tampered, G_FILE_TEST_EXISTS));
  g_free(why);
  g_free(tampered);

  // 6. `update_on_quit()` skips when `update_applying_now` is set or in a child window.
  char *staged = g_build_filename(tmp, "quit_staged.tar.gz", NULL);
  write_text_file(staged, "keep-me");
  update_phase = "ready";
  update_ready = g_strdup(staged);
  update_ready_sha256 = g_strdup("0000000000000000000000000000000000000000000000000000000000000000");
  update_applying_now = 1;
  update_on_quit();
  assert(update_ready != NULL && g_file_test(staged, G_FILE_TEST_EXISTS));
  update_applying_now = 0;
  assert(setenv("INVAR_WINDOW_OF", "parent", 1) == 0);
  update_on_quit();
  assert(update_ready != NULL && g_file_test(staged, G_FILE_TEST_EXISTS));
  unsetenv("INVAR_WINDOW_OF");
  // Now clean quit runs SHA-256 check, catches mismatch, and clears `update_ready` + deletes tampered file.
  update_on_quit();
  assert(update_ready == NULL && update_ready_sha256 == NULL);
  assert(!g_file_test(staged, G_FILE_TEST_EXISTS));
  g_free(staged);

  g_free(helper_bin);
  g_free(helper_log);
  g_free(state_path);
  g_free(ver_file);
  g_free(slot_exe);
  g_free(slot_dir);
  g_free(xdg_data);
}

typedef struct {
  int listen_fd;
  int saw_range_8;
  int saw_range_16;
  int saw_no_cache;
} SoupLoopbackServer;

static void send_all(int fd, const char *data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = send(fd, data + off, len - off, MSG_NOSIGNAL);
    if (n <= 0) break;
    off += (size_t)n;
  }
}

static gpointer soup_loopback_thread(gpointer arg) {
  SoupLoopbackServer *srv = (SoupLoopbackServer *)arg;
  for (int i = 0; i < 4; i++) {
    int cfd = accept(srv->listen_fd, NULL, NULL);
    if (cfd < 0) break;
    char req[4096];
    size_t got = 0;
    while (got + 1 < sizeof req) {
      ssize_t n = recv(cfd, req + got, sizeof req - 1 - got, 0);
      if (n <= 0) break;
      got += (size_t)n;
      req[got] = '\0';
      if (strstr(req, "\r\n\r\n")) break;
    }
    if (i == 0) {
      if (strstr(req, "Cache-Control: no-cache") || strstr(req, "cache-control: no-cache")) srv->saw_no_cache = 1;
      const char *resp =
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 16\r\n"
          "Connection: close\r\n\r\n"
          "01234567";
      send_all(cfd, resp, strlen(resp));
    } else if (i == 1) {
      if (strstr(req, "Range: bytes=8-") || strstr(req, "range: bytes=8-")) srv->saw_range_8 = 1;
      const char *resp =
          "HTTP/1.1 206 Partial Content\r\n"
          "Content-Length: 8\r\n"
          "Content-Range: bytes 8-15/16\r\n"
          "Connection: close\r\n\r\n"
          "89abcdef";
      send_all(cfd, resp, strlen(resp));
    } else if (i == 2) {
      if (strstr(req, "Range: bytes=16-") || strstr(req, "range: bytes=16-")) srv->saw_range_16 = 1;
      const char *resp =
          "HTTP/1.1 416 Range Not Satisfiable\r\n"
          "Content-Length: 0\r\n"
          "Connection: close\r\n\r\n";
      send_all(cfd, resp, strlen(resp));
    } else {
      const char *resp =
          "HTTP/1.1 200 OK\r\n"
          "Content-Length: 4\r\n"
          "Connection: close\r\n\r\n"
          "PNG!";
      send_all(cfd, resp, strlen(resp));
    }
    close(cfd);
  }
  close(srv->listen_fd);
  return NULL;
}

static void test_dlopen_libsoup(const char *tmp) {
  // 1. Missing shared object MUST fail cleanly and zero all function pointers.
  MbSoupApi missing;
  memset(&missing, 0x5a, sizeof missing);
  assert(mb_soup_load_from("libinvar_nonexistent_soup_999.so.0", &missing) == 0);
  assert(missing.soup_session_new == NULL);
  assert(missing.soup_message_headers_iter_next == NULL);

  // 2. When libsoup is unavailable, `update_fetch_with_soup(NULL, ...)` fails cleanly without retry or creating `.part`.
  char *no_soup_part = g_build_filename(tmp, "no_soup.part", NULL);
  int retry = 1;
  char *why = NULL;
  assert(update_fetch_with_soup(NULL, "http://127.0.0.1:1/pkg.tar.gz", no_soup_part, 16, &retry, &why) == 0);
  assert(retry == 0);
  assert(why != NULL && strstr(why, "libsoup-3.0") != NULL);
  assert(!g_file_test(no_soup_part, G_FILE_TEST_EXISTS));
  g_free(why);
  g_free(no_soup_part);

  // 3. Live dlopen("libsoup-3.0.so.0") ABI + loopback HTTP download/resume + header iterator round-trip.
  const MbSoupApi *soup = mb_soup_load();
  const char *req_soup = getenv("INVAR_REQUIRE_LIBSOUP");
  if (!soup) {
    assert(!(req_soup && strcmp(req_soup, "1") == 0));
    printf("linux_updater_test: libsoup-3.0.so.0 not installed; skipped live HTTP dlopen subtest\n");
    return;
  }

  // Exercise SoupMessageHeaders + MbSoupMessageHeadersIter layout used by linux_views.c.
  SoupMessageHeaders *hdrs = soup->soup_message_headers_new(MB_SOUP_HEADERS_RESPONSE);
  assert(hdrs != NULL);
  soup->soup_message_headers_append(hdrs, "Content-Type", "text/html");
  soup->soup_message_headers_append(hdrs, "X-Invar-Test", "dlopen-ok");
  MbSoupMessageHeadersIter it;
  const char *k = NULL, *v = NULL;
  int saw_ct = 0, saw_custom = 0;
  soup->soup_message_headers_iter_init(&it, hdrs);
  while (soup->soup_message_headers_iter_next(&it, &k, &v)) {
    if (!g_ascii_strcasecmp(k, "Content-Type") && !strcmp(v, "text/html")) saw_ct = 1;
    if (!g_ascii_strcasecmp(k, "X-Invar-Test") && !strcmp(v, "dlopen-ok")) saw_custom = 1;
  }
  assert(saw_ct == 1 && saw_custom == 1);
  soup->soup_message_headers_unref(hdrs);

  // Start ephemeral loopback server on 127.0.0.1:0 (bypass any ambient HTTP proxy env vars).
  unsetenv("http_proxy");
  unsetenv("HTTP_PROXY");
  unsetenv("all_proxy");
  unsetenv("ALL_PROXY");
  assert(setenv("no_proxy", "127.0.0.1,localhost", 1) == 0);
  assert(setenv("NO_PROXY", "127.0.0.1,localhost", 1) == 0);
  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  assert(lfd >= 0);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  assert(bind(lfd, (struct sockaddr *)&addr, sizeof addr) == 0);
  assert(listen(lfd, 8) == 0);
  socklen_t alen = sizeof addr;
  assert(getsockname(lfd, (struct sockaddr *)&addr, &alen) == 0);
  uint16_t port = ntohs(addr.sin_port);

  SoupLoopbackServer srv = {.listen_fd = lfd, .saw_range_8 = 0, .saw_range_16 = 0, .saw_no_cache = 0};
  GThread *th = g_thread_new("soup-loopback", soup_loopback_thread, &srv);
  char *url = g_strdup_printf("http://127.0.0.1:%u/pkg.tar.gz", (unsigned)port);
  char *part = g_build_filename(tmp, "dlopen_resume.part", NULL);

  // Attempt 1: truncated 200 OK (8/16 bytes) -> retryable partial download.
  why = NULL;
  assert(update_fetch(url, part, 16, &retry, &why) == 0);
  assert(retry == 1);
  assert(why != NULL);
  g_free(why);
  gchar *body = NULL;
  gsize body_len = 0;
  assert(g_file_get_contents(part, &body, &body_len, NULL));
  assert(body_len == 8 && memcmp(body, "01234567", 8) == 0);
  g_free(body);

  // Attempt 2: Range: bytes=8- -> 206 Partial Content -> completes exact 16-byte payload.
  why = NULL;
  assert(update_fetch(url, part, 16, &retry, &why) == 1);
  assert(why == NULL);
  body = NULL;
  body_len = 0;
  assert(g_file_get_contents(part, &body, &body_len, NULL));
  assert(body_len == 16 && memcmp(body, "0123456789abcdef", 16) == 0);
  g_free(body);

  // Attempt 3: already-complete file -> Range: bytes=16- -> 416 -> treated as complete.
  why = NULL;
  assert(update_fetch(url, part, 16, &retry, &why) == 1);
  assert(why == NULL);

  // Attempt 4: soup_session_send_and_read path used by linux_image.c.
  SoupSession *s = soup->soup_session_new();
  assert(s != NULL);
  SoupMessage *m = soup->soup_message_new("GET", url);
  assert(m != NULL);
  GBytes *img_bytes = soup->soup_session_send_and_read(s, m, NULL, NULL);
  assert(img_bytes != NULL);
  assert(soup->soup_message_get_status(m) == MB_SOUP_STATUS_OK);
  gsize img_len = 0;
  const char *img_ptr = (const char *)g_bytes_get_data(img_bytes, &img_len);
  assert(img_len == 4 && memcmp(img_ptr, "PNG!", 4) == 0);
  g_bytes_unref(img_bytes);
  g_object_unref(m);
  g_object_unref(s);

  g_thread_join(th);
  assert(srv.saw_no_cache == 1);
  assert(srv.saw_range_8 == 1);
  assert(srv.saw_range_16 == 1);
  g_free(part);
  g_free(url);
}

// A server on 127.0.0.1 answering each request in turn with one of `answers`, each request's head kept.
typedef struct {
  int listen_fd, count;
  const char *answers[4];
  char asked[4][2048];
} ScriptedServer;

static gpointer scripted_thread(gpointer arg) {
  ScriptedServer *srv = (ScriptedServer *)arg;
  for (int i = 0; i < srv->count; i++) {
    int cfd = accept(srv->listen_fd, NULL, NULL);
    if (cfd < 0) break;
    size_t got = 0;
    while (got + 1 < sizeof srv->asked[i]) {
      ssize_t n = recv(cfd, srv->asked[i] + got, sizeof srv->asked[i] - 1 - got, 0);
      if (n <= 0) break;
      got += (size_t)n;
      srv->asked[i][got] = '\0';
      if (strstr(srv->asked[i], "\r\n\r\n")) break;
    }
    send_all(cfd, srv->answers[i], strlen(srv->answers[i]));
    close(cfd);
  }
  close(srv->listen_fd);
  return NULL;
}

static char *scripted_start(ScriptedServer *srv, GThread **th) {
  int lfd = socket(AF_INET, SOCK_STREAM, 0);
  assert(lfd >= 0);
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof addr);
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  assert(bind(lfd, (struct sockaddr *)&addr, sizeof addr) == 0);
  assert(listen(lfd, 8) == 0);
  socklen_t alen = sizeof addr;
  assert(getsockname(lfd, (struct sockaddr *)&addr, &alen) == 0);
  srv->listen_fd = lfd;
  *th = g_thread_new("scripted", scripted_thread, srv);
  return g_strdup_printf("http://127.0.0.1:%u/releases/app-0.1.7-x64-linux.tar.gz", (unsigned)ntohs(addr.sin_port));
}

// FB-138: a data center kept the first of two packages put under one name and answered it (longer) against a feed
// naming the second's size and SHA-256. Bytes that are not the feed's are asked once more whole, then given up as
// "mismatch": never "retrying", never six downloads of the whole file.
static void test_not_the_feeds_file(const char *tmp) {
  if (!mb_soup_load()) {
    printf("linux_updater_test: libsoup-3.0.so.0 not installed; skipped not-the-feed's-file subtest\n");
    return;
  }
  char *dir = g_build_filename(tmp, "fetch", NULL);
  assert(g_mkdir_with_parents(dir, 0700) == 0);
  char *want = g_compute_checksum_for_string(G_CHECKSUM_SHA256, "0123456789abcdef", 16);
  const char *name = "app-0.1.7-x64-linux.tar.gz";
  char *part = g_strdup_printf("%s/%s.part", dir, name);

  // 1. a cache's longer copy, then the origin's own bytes, asked whole again with no-cache: taken.
  {
    ScriptedServer srv = {.count = 2,
                          .answers = {"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n0123456789abcdefXXXX",
                                      "HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\n0123456789abcdef"}};
    GThread *th;
    char *url = scripted_start(&srv, &th);
    char *why = NULL;
    said_retrying = 0;
    char *got = update_get(dir, url, want, 16, name, &why);
    g_thread_join(th);
    assert(got != NULL);
    assert(said_retrying == 0);
    assert(g_strrstr(srv.asked[1], "Range:") == NULL && g_strrstr(srv.asked[1], "no-cache") != NULL);
    g_unlink(got);
    g_free(got), g_free(why), g_free(url);
  }

  // 2. longer every time: two asks, then "mismatch", nothing kept.
  {
    ScriptedServer srv = {.count = 2,
                          .answers = {"HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n0123456789abcdefXXXX",
                                      "HTTP/1.1 200 OK\r\nConnection: close\r\n\r\n0123456789abcdefXXXX"}};
    GThread *th;
    char *url = scripted_start(&srv, &th);
    char *why = NULL;
    said_retrying = 0;
    assert(update_get(dir, url, want, 16, name, &why) == NULL);
    g_thread_join(th);
    assert(said_retrying == 0);
    assert(why && !strcmp(why, "mismatch"));
    assert(!g_file_test(part, G_FILE_TEST_EXISTS));
    g_free(why), g_free(url);
  }

  // 3. the right size, other bytes, twice: "mismatch" after one more ask.
  {
    ScriptedServer srv = {.count = 2,
                          .answers = {"HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\nfedcba9876543210",
                                      "HTTP/1.1 200 OK\r\nContent-Length: 16\r\nConnection: close\r\n\r\nfedcba9876543210"}};
    GThread *th;
    char *url = scripted_start(&srv, &th);
    char *why = NULL;
    said_retrying = 0;
    assert(update_get(dir, url, want, 16, name, &why) == NULL);
    g_thread_join(th);
    assert(said_retrying == 0);
    assert(why && !strcmp(why, "mismatch"));
    g_free(why), g_free(url);
  }
  g_free(part), g_free(want), g_free(dir);
}

// The app run again (relaunch, relaunch_argv.h): its arguments without the link it was started with, and the shell's
// words that start it once the run before is gone, its end not yet taken by its parent (a zombie) counted gone.
static void test_relaunch_argv(void) {
  char *argv[] = {"/app", "--x", "myapp://a", "--y", "myapp://a"};
  const char *out[6];
  assert(mb_relaunch_argv(argv, 5, 2, out) == 4);
  assert(!strcmp(out[0], "/app") && !strcmp(out[1], "--x") && !strcmp(out[2], "--y") && !strcmp(out[3], "myapp://a"));
  assert(out[4] == NULL);
  assert(mb_relaunch_argv(argv, 5, 0, out) == 5 && !strcmp(out[2], "myapp://a"));
  assert(mb_relaunch_argv(argv, 5, 9, out) == 5);
  assert(mb_relaunch_argv(argv, 1, 0, out) == 1 && out[1] == NULL);
  char tiny[16];
  assert(!mb_relaunch_wait_script(tiny, sizeof tiny, 1, 100, 0));
  // (a process that ends after 300 ms and is not reaped: what starts after it, with its arguments as they were)
  char *sleeper[] = {"/bin/sleep", "0.3", NULL};
  GPid pid = 0;
  assert(g_spawn_async(NULL, sleeper, NULL, G_SPAWN_DO_NOT_REAP_CHILD, NULL, NULL, &pid, NULL));
  char script[512];
  assert(mb_relaunch_wait_script(script, sizeof script, (long)pid, 100, 0));
  char *sh[] = {"/bin/sh", "-c", script, "/bin/echo", "a b", "c", NULL};
  gint64 t0 = g_get_monotonic_time();
  char *said = NULL;
  int status = 0;
  assert(g_spawn_sync(NULL, sh, NULL, G_SPAWN_DEFAULT, NULL, NULL, &said, NULL, &status, NULL));
  double ms = (double)(g_get_monotonic_time() - t0) / 1000.0;
  assert(said && !strcmp(said, "a b c\n"));
  assert(ms >= 250.0 && ms < 3000.0);
  g_spawn_close_pid(pid);
  waitpid(pid, NULL, 0);
  g_free(said);
  // (none such: at once)
  assert(mb_relaunch_wait_script(script, sizeof script, 999999999L, 100, 0));
  t0 = g_get_monotonic_time();
  assert(g_spawn_sync(NULL, sh, NULL, G_SPAWN_DEFAULT, NULL, NULL, &said, NULL, &status, NULL));
  assert(said && !strcmp(said, "a b c\n"));
  assert((g_get_monotonic_time() - t0) / 1000 < 1000);
  g_free(said);
  // (relaunch's own choices, the plan's facts as this host has them: none of them spawns here)
  char *exe_was = own_exe;
  own_exe = NULL;
  assert(relaunch() == 0);  // (no program to run)
  own_exe = exe_was;
  life_quitting = 1;
  assert(relaunch() == 0);  // (quitting already)
  life_quitting = 0;
  update_applying_now = 1;
  assert(relaunch() == 1);  // (the slot updater runs it again)
  assert(relaunch() == 0);  // (asked already: once)
  update_applying_now = 0;
  relaunch_asked = 0;
  printf("relaunch: argv and wait ok (%.0f ms behind a 300 ms run)\n", ms);
}

int main(void) {
  char tmpl[] = "/tmp/invar_linux_updater_test_XXXXXX";
  char *tmp = mkdtemp(tmpl);
  assert(tmp != NULL);
  char *xdg_data = g_build_filename(tmp, "xdg_data", NULL);
  assert(g_mkdir_with_parents(xdg_data, 0700) == 0);
  assert(setenv("XDG_DATA_HOME", xdg_data, 1) == 0);
  g_free(xdg_data);

  test_build_from_filename();
  test_slot_launcher_resolution(tmp);
  test_bad_build_and_health_commit(tmp);
  test_dlopen_libsoup(tmp);
  test_not_the_feeds_file(tmp);
  test_relaunch_argv();

  char *rm_argv[] = {"rm", "-rf", tmp, NULL};
  g_spawn_sync(NULL, rm_argv, NULL, G_SPAWN_SEARCH_PATH, NULL, NULL, NULL, NULL, NULL, NULL);
  printf("linux_updater_test: ok\n");
  return 0;
}
