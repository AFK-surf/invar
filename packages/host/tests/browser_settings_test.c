// packages/host/native/browser_settings.h, url_parts.h and download_guard.h: a browser's settings (view_open kind 5)
// and a site's (kind 3) read whole or refused, as Linux's and Windows' hosts read them; zones matched as hosts are (IPv6 in any form, IP
// zones exact); what a log says of an address; which downloads are told and the names they are told with.
//   cc -Wall -Wextra -Werror -Wno-unused-function -Ipackages/host/native
//     packages/host/tests/browser_settings_test.c -o target/browser_settings_test && target/browser_settings_test
#include <stdio.h>
#include "mini_json.h"
#include "url_parts.h"
#include "browser_dialog.h"
#include "browser_settings.h"
#include "download_guard.h"
#include "download_target.h"
#ifdef __cplusplus
#include "win_cookie_buf.h"
#endif

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed = 1;                                                     \
    }                                                                 \
  } while (0)

static int reads(const char *json) {
  char *p = NULL, **z = NULL;
  size_t n = 0;
  int ok = mb_browser_settings(json, &p, &z, &n);
  if (ok) mb_browser_settings_free(p, z, n);
  else CHECK(!p && !z && n == 0);
  return ok;
}

static void download_targets(void) {
  const char *save = NULL;
  CHECK(mb_dl_answer("1", &save) == 1 && !save);
  CHECK(mb_dl_answer("34\n/folder\nitem", &save) == 34 && !strcmp(save, "/folder\nitem"));
  CHECK(!mb_dl_answer("2147483648", &save) && !mb_dl_answer("1x", &save));
  CHECK(!mb_dl_leaf("/x\n") && !mb_dl_leaf("/x\n..") && !mb_dl_leaf("/x\n../x"));
  CHECK(!mb_dl_leaf("/x\nsub/file") && !mb_dl_leaf("/x\nsub\\file") && !mb_dl_leaf("/x\nx:y"));
  CHECK(!mb_dl_leaf("/x\nfile\nother") && !mb_dl_leaf("/x\nx..y"));
  CHECK(mb_dl_scheme("blob:https://example.org/a") && mb_dl_scheme("data:,hi"));
  CHECK(!mb_dl_scheme("file:///file") && !mb_dl_scheme("https://user@example.org/"));
#ifndef _WIN32
  char root[] = "/tmp/invar-dl-XXXXXX";
  if (!mkdtemp(root)) { CHECK(0); return; }
  char dir[PATH_MAX], request[PATH_MAX + 64];
  if (!realpath(root, dir)) { CHECK(0); rmdir(root); return; }
  int parent = mb_dl_open_dir(dir);
  CHECK(parent >= 0);
  CHECK(!mb_dl_prepare("relative\nx"));
  snprintf(request, sizeof request, "%s/missing\nx", dir);
  CHECK(!mb_dl_prepare(request));
  CHECK(!symlinkat("/", parent, "escape"));
  snprintf(request, sizeof request, "%s/escape\nitem", dir);
  CHECK(!mb_dl_prepare(request));
  snprintf(request, sizeof request, "%s\nescape", dir);
  CHECK(!mb_dl_prepare(request));
  unlinkat(parent, "escape", 0);
  snprintf(request, sizeof request, "%s\nitem", dir);
  for (int i = 0; i < 4; ++i) {
    MBDownloadTarget *t = mb_dl_prepare(request);
    CHECK(t);
    if (!t) break;
    if (i == 0) {
      CHECK(!symlinkat("/", t->stage, t->leaf));
      CHECK(!mb_dl_finish(t, 1));
      continue;
    }
    int fd = open(t->path, O_CREAT | O_EXCL | O_WRONLY, 0600);
    CHECK(fd >= 0 && write(fd, "ok", 2) == 2);
    if (fd >= 0) close(fd);
    if (i == 1) {
      CHECK(!mb_dl_finish(t, 0));
      CHECK(faccessat(parent, "item", F_OK, 0) < 0);
    } else if (i == 2) {
      CHECK(!symlinkat("elsewhere", parent, "item"));
      CHECK(!mb_dl_finish(t, 1));
      unlinkat(parent, "item", 0);
    } else {
      CHECK(mb_dl_finish(t, 1));
      CHECK(!mb_dl_prepare(request));
      snprintf(request, sizeof request, "%s/item\nchild", dir);
      CHECK(!mb_dl_prepare(request));
      CHECK(!unlinkat(parent, "item", 0));
    }
  }
  close(parent);
  CHECK(!rmdir(root)); // includes partial files and private directories
#endif
}

// What a page's or a site's host tells the app's `leave` (mb_url_leave_ok; Android's UrlParts.leaveOk the same).
static void leave_rule(void) {
  const char *page = "https://page.demo.invalid";
  const char *fine[] = {"https://example.com/x?y#z", "HTTP://EXAMPLE.COM/", "mailto:a@example.com", "tel:+15550100",
                        "myapp://return?code=1", "https://page.demo.invalid.evil.example/"};
  for (size_t i = 0; i < sizeof fine / sizeof *fine; i++) CHECK(mb_url_leave_ok(fine[i], page));
  const char *refused[] = {"", "file:///etc/passwd", "FILE:///etc/passwd", "File:/x", "javascript:alert(1)",
                           "JavaScript:alert(1)", "data:text/html,x", "DATA:,x", "blob:https://example.com/1",
                           "about:blank", "ABOUT:srcdoc", "no scheme", "//example.com/", ":x", "1http://x/",
                           "ht tp://x/", "https://exa\nmple.com/", "https://example.com/\x7f",
                           "https://example.com/\t", "https://example.com/\x01", "https://page.demo.invalid",
                           "https://page.demo.invalid/", "HTTPS://PAGE.DEMO.INVALID/x?y", "https://page.demo.invalid?q",
                           "https://page.demo.invalid#f", "https://page.demo.invalid:443/",
                           // (its host however written: http, a user, a final dot, a backslash, any case, a port)
                           "http://page.demo.invalid/", "https://user@page.demo.invalid/",
                           "https://u:p@page.demo.invalid:8443/x", "https://page.demo.invalid./",
                           "https://page.demo.invalid\\path", "HTTPS://Page.Demo.Invalid", "http://PAGE.demo.invalid.:80",
                           // (an http(s) address whose host cannot be read: fail-closed)
                           "https:page.demo.invalid", "https://ex%41mple.com/", "https://[::1/",
                           // (no ASCII letter in its scheme: a Kelvin sign is none)
                           "\xe2\x84\xaa" "a:x", "h\xe2\x84\xaa" "://x/"};
  for (size_t i = 0; i < sizeof refused / sizeof *refused; i++) CHECK(!mb_url_leave_ok(refused[i], page));
  CHECK(!mb_url_leave_ok(NULL, NULL));
  // a site's own scheme: none of its addresses, any host, any case
  CHECK(!mb_url_leave_ok("demo-preview://svc/x", "demo-preview:"));
  CHECK(!mb_url_leave_ok("DEMO-Preview://other/", "demo-preview:"));
  CHECK(mb_url_leave_ok("demo-previewx://svc/", "demo-preview:"));
  CHECK(mb_url_leave_ok("https://page.demo.invalid/", "demo-preview:"));
  CHECK(mb_url_leave_ok("https://[::1]/", "https://page.demo.invalid") && mb_url_leave_ok("https://10.0.0.1:8/", "https://page.demo.invalid"));
  CHECK(mb_url_leave_ok("myapp://page.demo.invalid/", "https://page.demo.invalid"));
  CHECK(mb_url_leave_ok("https://page.demo.invalid/", NULL) && mb_url_leave_ok("https://page.demo.invalid/", ""));
}

// Where an unbridged site's frames may go beside its own pages (mb_site_unbridged_local_url; Android's
// UrlParts.siteUnbridgedLocalUrl the same).
static void site_unbridged_local(void) {
  const char *fine[] = {"about:blank", "about:blank?q=1", "about:blank#h", "ABOUT:BLANK", "about:srcdoc",
                        "about:srcdoc?a=1", "about:srcdoc#b", "About:Srcdoc", "blob:null/1234",
                        "BLOB:https://site.invar.invalid/1"};
  for (size_t i = 0; i < sizeof fine / sizeof *fine; i++) CHECK(mb_site_unbridged_local_url(fine[i]));
  const char *refused[] = {"", "about:", "about:blank2", "about:blank/x", "about:srcdoc2", "about:srcdoc/x",
                           "about:settings", "about:config", "blob:", "https://attacker.example/",
                           "http://example.com/", "file:///etc/passwd", "data:text/html,x", "javascript:alert(1)",
                           "ftp://a", "ws://a", "wss://a", "mailto:a@example.com", "tel:+15550100",
                           "about:blank\n", "blob:null/a\r", "about:blank\x01", "blob:null/a\x7f",
                           "\nabout:blank", " about:blank", "aboutblank", "blobnull/1",
                           // (no ASCII letter: a Kelvin sign is no k, a dotless i no i)
                           "about:blan\xe2\x84\xaa", "blob\xc4\xb1:x"};
  for (size_t i = 0; i < sizeof refused / sizeof *refused; i++) CHECK(!mb_site_unbridged_local_url(refused[i]));
  CHECK(!mb_site_unbridged_local_url(NULL));
}

int main(void) {
  download_targets();
  leave_rule();
  site_unbridged_local();
  char *p = NULL, **z = NULL;
  size_t n = 0;
  CHECK(mb_browser_settings("{\"partition\":\"alice@example.com\",\"leave_zones\":[\"app.example\",\"\",\"b.example\"]}", &p, &z, &n));
  CHECK(p && !strcmp(p, "alice@example.com") && n == 2 && !strcmp(z[0], "app.example") && !strcmp(z[1], "b.example"));
  mb_browser_settings_free(p, z, n);
  CHECK(mb_browser_settings("{}", &p, &z, &n) && p && !strcmp(p, "") && n == 0);
  mb_browser_settings_free(p, z, n);
  CHECK(reads(" {\"leave_zones\":[]} ") && reads("{\"partition\":\"caf\\u00e9\"}") && reads("{\"other\":1}"));
  const char *bad[] = {
      "", "not json", "{\"partition\":\"alice\"} x", "{\"partition\":\"alice\"}{}", "[\"alice\"]", "\"alice\"",
      "{\"partition\":1}", "{\"partition\":null}", "{\"partition\":[\"a\"]}", "{\"leave_zones\":\"app.example\"}",
      "{\"leave_zones\":[\"a.example\",2]}", "{\"leave_zones\":[null]}", "{\"partition\":\"a\\u0000b\"}",
      "{\"partition\":\"a\\u001fb\"}", "{\"partition\":\"a\\u007Fb\"}", "{\"partition\":\"a\\nb\"}",
      "{\"partition\":\"a\tb\"}", "{\"partition\":\"alice\"", "{\"partition\":\"a\\qb\"}",
      "{\"partition\":\"a\\xb\"}", "{\"partition\":\"a\\'b\"}", "{\"partition\":\"a\\u12\"}", NULL};
  for (int i = 0; bad[i]; i++) {
    int ok = reads(bad[i]);
    if (ok) fprintf(stderr, "read, should be refused: %s\n", bad[i]);
    CHECK(!ok);
  }
  CHECK(!reads(NULL));
  // an embedded NUL ends the C string the host is given: what is past it never read as settings
  const char with_nul[] = "{\"partition\":\"a\0b\"}";
  CHECK(!reads(with_nul));
  CHECK(reads("{\"partition\":\"a\\/b\\\\c\\\"d\"}"));
  // zones: names and names under them; IPv6 in any form; an IP zone only itself
  const char *zs[] = {"App.Example.", "[::1]", "10.0.0.1", "", "bad zone", "b\303\274cher.example"};
  const char *hit[] = {"https://app.example/", "HTTPS://APP.EXAMPLE./cb?code=1", "https://login.app.example:8443/x",
                       "https://user:pw@app.example/", "http://[::1]:8080/", "http://[0:0::1]/", "http://10.0.0.1/",
                       NULL};
  const char *miss[] = {"https://notapp.example/", "https://app.example.evil.example/", "https://evil.example/app.example",
                        "https://app.example@evil.example/", "http://110.0.0.1/", "http://a.10.0.0.1/", "https://b\303\274cher.example/", "mailto:a@app.example",
                        "myapp://app.example/", "http://[::2]/", "", NULL};
  for (int i = 0; hit[i]; i++) CHECK(mb_url_in_zones(hit[i], zs, 6));
  for (int i = 0; miss[i]; i++) CHECK(!mb_url_in_zones(miss[i], zs, 6));
  // only ASCII names and standard IP addresses as zones (an international name as its punycode)
  char h[64];
  CHECK(mb_host_canon("xn--bcher-kva.example", 21, h, sizeof h) && !mb_host_canon("b\303\274cher.example", 15, h, sizeof h));
  CHECK(mb_host_canon("10.0.0.1", 8, h, sizeof h) && !mb_host_canon("010.0.0.1", 9, h, sizeof h));
  CHECK(!mb_host_canon("1.2.3", 5, h, sizeof h) && !mb_host_canon("1.2.3.256", 9, h, sizeof h) && !mb_host_canon("0.0.1", 5, h, sizeof h));
  // ends in a number (WHATWG URL): a standard IPv4 address or none
  const char *num[] = {"0x7f000001", "0x7f.0.0.1", "foo.0x1", "foo.0x", "foo.123", "1.2.3.4.5", "1.2.3.0x4", NULL};
  for (int i = 0; num[i]; i++) CHECK(!mb_host_canon(num[i], strlen(num[i]), h, sizeof h));
  CHECK(mb_host_canon("foo.0xg", 7, h, sizeof h) && mb_host_canon("a1.b2", 5, h, sizeof h));
  const char *hexz[] = {"0x7f000001", "0x7f.0.0.1"};
  CHECK(!mb_url_in_zones("http://127.0.0.1/", hexz, 2));
  char c6[64];
  CHECK(mb_ip6_canon("::ffff:1.2.3.4", 14, c6, sizeof c6) && !strcmp(c6, "0:0:0:0:0:ffff:102:304"));
  CHECK(mb_ip6_canon("0:0::1", 6, c6, sizeof c6) && !strcmp(c6, "0:0:0:0:0:0:0:1"));
  CHECK(!mb_ip6_canon("1::2::3", 7, c6, sizeof c6) && !mb_ip6_canon("fe80::1%eth0", 12, c6, sizeof c6));
  // what a log says
  char said[128];
  CHECK(!strcmp(mb_url_said("https://u:p@Example.com:8443/p?code=secret#f", said, sizeof said), "https://example.com:8443"));
  CHECK(!strcmp(mb_url_said("myapp://return/path?token=secret", said, sizeof said), "myapp://return"));
  CHECK(!strcmp(mb_url_said("mailto:someone@example.com?subject=x", said, sizeof said), "mailto:"));
  CHECK(!strcmp(mb_url_said("https://ex%41mple.com/x", said, sizeof said), "https://-"));
  CHECK(!strcmp(mb_url_said("https://[0:0::1]:8080/p?q", said, sizeof said), "https://[0:0:0:0:0:0:0:1]:8080"));
  // the settings beyond partition and zones: each read as asked, refused where it is not one
  {
    mb_browser_opts o;
    char *pp = NULL, **zz = NULL;
    size_t nn = 0;
    CHECK(mb_browser_settings_opts("{\"partition\":\"alice\",\"persistent\":true,\"open_tab\":true,\"hover\":false,\"bg\":4294967295}", &pp, &zz, &nn, &o));
    CHECK(o.persistent == 1 && o.open_tab == 1 && o.hover == 0 && o.download == 0 && o.scroll == 0 && o.has_bg == 1 && o.bg == 0xFFFFFFFFul);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_opts("{\"scroll\":true}", &pp, &zz, &nn, &o) && o.scroll == 1);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_opts("{\"scroll\":false}", &pp, &zz, &nn, &o) && o.scroll == 0);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_opts("{\"download_ask\":true}", &pp, &zz, &nn, &o) && o.download_ask && !o.download);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(!mb_browser_settings_opts("{\"download_ask\":1}", &pp, &zz, &nn, &o));
    CHECK(mb_browser_settings_opts("{\"download\":true}", &pp, &zz, &nn, &o) && o.download == 1 && !o.open_tab && !o.media_ask);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_opts("{\"dialog_ask\":true}", &pp, &zz, &nn, &o) && o.dialog_ask);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(!mb_browser_settings_opts("{\"dialog_ask\":1}", &pp, &zz, &nn, &o));
    CHECK(mb_browser_settings_opts("{\"background_playback\":true,\"muted\":true}", &pp, &zz, &nn, &o) &&
          o.background_playback && o.muted);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(!mb_browser_settings_opts("{\"background_playback\":1}", &pp, &zz, &nn, &o));
    CHECK(!mb_browser_settings_opts("{\"muted\":\"yes\"}", &pp, &zz, &nn, &o));
    CHECK(mb_browser_settings_opts("{\"media_ask\":true}", &pp, &zz, &nn, &o) && o.media_ask == 1 && !o.download);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_opts("{\"media_ask\":false}", &pp, &zz, &nn, &o) && o.media_ask == 0);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_opts("{\"user_agent_app\":\"Version/18.4 Safari/605.1.15\"}", &pp, &zz, &nn, &o) &&
          !strcmp(o.user_agent_app, "Version/18.4 Safari/605.1.15"));
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_opts("{\"user_agent_app\":\"\"}", &pp, &zz, &nn, &o) && o.user_agent_app[0] == 0);
    mb_browser_settings_free(pp, zz, nn);
    // Exact 256-byte printable ASCII user_agent_app accepted; 257-byte rejected
    {
      char ua256[300], ua257[300];
      strcpy(ua256, "{\"user_agent_app\":\"");
      memset(ua256 + 19, 'a', 256);
      strcpy(ua256 + 19 + 256, "\"}");
      CHECK(mb_browser_settings_opts(ua256, &pp, &zz, &nn, &o) && strlen(o.user_agent_app) == 256);
      mb_browser_settings_free(pp, zz, nn);
      strcpy(ua257, "{\"user_agent_app\":\"");
      memset(ua257 + 19, 'a', 257);
      strcpy(ua257 + 19 + 257, "\"}");
      CHECK(!mb_browser_settings_opts(ua257, &pp, &zz, &nn, &o) && o.user_agent_app[0] == 0);
    }
    CHECK(mb_browser_settings_opts("{\"bg\":0}", &pp, &zz, &nn, &o) && o.has_bg && o.bg == 0 && !o.persistent);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_opts("{\"leave_zones\":[\"a.example\"]}", &pp, &zz, &nn, &o) && !o.has_bg && !o.open_tab);
    mb_browser_settings_free(pp, zz, nn);
    // (the default partition is never kept on the device, whatever it asks)
    CHECK(mb_browser_settings_opts("{\"persistent\":true}", &pp, &zz, &nn, &o) && o.persistent == 0);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_opts("{\"partition\":\"\",\"persistent\":true}", &pp, &zz, &nn, &o) && o.persistent == 0);
    mb_browser_settings_free(pp, zz, nn);
    const char *bad_opts[] = {"{\"persistent\":1}", "{\"persistent\":\"true\"}", "{\"open_tab\":null}",
                              "{\"hover\":[]}", "{\"bg\":-1}", "{\"bg\":1.5}", "{\"bg\":1e3}", "{\"bg\":4294967296}",
                              "{\"bg\":99999999999}", "{\"bg\":\"#fff\"}", "{\"bg\":true}", "{\"bg\":+1}",
                              "{\"download\":1}", "{\"download\":\"yes\"}", "{\"scroll\":1}", "{\"scroll\":\"true\"}", "{\"scroll\":null}",
                              "{\"media_ask\":1}", "{\"media_ask\":\"true\"}",
                              "{\"media_ask\":null}", "{\"media_ask\":[]}", "{\"user_agent_app\":123}",
                              "{\"user_agent_app\":null}", "{\"user_agent_app\":[\"Safari\"]}",
                              "{\"user_agent_app\":\"Bad\\nHeader\"}", "{\"user_agent_app\":\"Bad\\rHeader\"}",
                              "{\"user_agent_app\":\"Caf\\u00e9/1.0\"}", "{\"user_agent_app\":\"a\\u007fb\"}", NULL};
    for (int i = 0; bad_opts[i]; i++) {
      int ok = mb_browser_settings_opts(bad_opts[i], &pp, &zz, &nn, &o);
      if (ok) fprintf(stderr, "read, should be refused: %s\n", bad_opts[i]), mb_browser_settings_free(pp, zz, nn);
      CHECK(!ok && !pp && !zz && nn == 0 && !o.persistent && !o.open_tab && !o.hover && !o.download && !o.scroll && !o.media_ask && !o.has_bg && !o.user_agent_app[0]);
      // (and refused by the reader that wants none of them too)
      CHECK(!reads(bad_opts[i]));
    }
    int id, accept;
    char *value;
    CHECK(mb_browser_dialog_answer_parse("{\"ask\":2147483647,\"accept\":true,\"text\":\"雪:\\\"\\n\\uD83D\\uDE80\"}",
                                         &id, &accept, &value));
    CHECK(id == 2147483647 && accept && value && !strcmp(value, "雪:\"\n🚀"));
    free(value);
    CHECK(mb_browser_dialog_answer_parse("{\"ask\":1,\"accept\":false,\"text\":\"\"}", &id, &accept, &value));
    CHECK(id == 1 && !accept && value && !*value);
    free(value);
    const char *invalid[] = {"{\"ask\":0,\"accept\":true,\"text\":\"\"}", "{\"ask\":01,\"accept\":true,\"text\":\"\"}",
                             "{\"ask\":2147483648,\"accept\":true,\"text\":\"\"}", "{\"ask\":1,\"accept\":1,\"text\":\"\"}",
                             "{\"ask\":1,\"accept\":true,\"text\":\"\\u0000\"}", "{\"ask\":1,\"accept\":true,\"text\":\"\\ud800\"}",
                             "{\"ask\":1,\"accept\":true,\"text\":\"\"}x", "{\"ask\":1,\"ask\":2,\"accept\":true,\"text\":\"\"}", NULL};
    for (int k = 0; invalid[k]; ++k)
      CHECK(!mb_browser_dialog_answer_parse(invalid[k], &id, &accept, &value) && !value);
    // media permission answers (view_tell 10): strict "<positive-int32>:0|1"
    int ask = 0, grant = 0;
    CHECK(mb_browser_media_answer_parse("1:0", &ask, &grant) && ask == 1 && grant == 0);
    CHECK(mb_browser_media_answer_parse("42:1", &ask, &grant) && ask == 42 && grant == 1);
    CHECK(mb_browser_media_answer_parse("2147483647:1", &ask, &grant) && ask == 2147483647 && grant == 1);
    const char *bad_ans[] = {NULL, "", "0:1", "0:0", "-1:1", "01:1", "2147483648:1", "99999999999:1",
                             "1:2", "1:", "1:true", "1:1 ", " 1:1", "1:0\n", ":1", "abc:1", NULL};
    for (int i = 0; i < 16; i++) {
      CHECK(!mb_browser_media_answer_parse(bad_ans[i], &ask, &grant) && ask == 0 && grant == 0);
    }
  }
  // downloads: only an http(s) address with a host told, none with a user in it, none of any other scheme
  {
    const char *told[] = {"https://example.com/a.pdf", "HTTP://Example.com:8080/x?y=1#z", "https://[::1]/f", NULL};
    const char *never[] = {"blob:https://example.com/0b1c", "data:text/plain,hi", "file:///etc/passwd",
                           "javascript:alert(1)", "about:blank", "ftp://example.com/a", "https://", "https:///a",
                           "https://user:pw@example.com/a", "https://@example.com/a", "https://exa mple.com/",
                           "https://example.com/a b", "https://example.com/a\tb", "https://example.com\\@evil.example/",
                           "https://example.com/\x7f", "https:example.com/a", "", NULL};
    for (int i = 0; told[i]; i++) CHECK(mb_download_url_ok(told[i]));
    for (int i = 0; never[i]; i++) {
      if (mb_download_url_ok(never[i])) fprintf(stderr, "download told, should not be: %s\n", never[i]);
      CHECK(!mb_download_url_ok(never[i]));
    }
    CHECK(!mb_download_url_ok(NULL));
    // names: the last part of a path, no separator, control, reserved or direction-turning character, no dots or
    // spaces at either end, at most MB_DOWNLOAD_NAME_MAX bytes cut at a character
    struct {
      const char *in, *want;
    } names[] = {
        {"report.pdf", "report.pdf"},
        {"../../etc/passwd", "passwd"},
        {"..\\..\\Windows\\System32\\evil.dll", "evil.dll"},
        {"C:\\Users\\me\\a.txt", "a.txt"},
        {"..", ""},
        {"...", ""},
        {". .", ""},
        {"", ""},
        {"/", ""},
        {"a/", ""},
        {".bashrc", "bashrc"},
        {"  name.txt. . ", "name.txt"},
        {"a\x01" "b\x1f" "c\x7f" "d.txt", "abcd.txt"},
        {"in\tvoice\n.pdf", "invoice.pdf"},
        {"a:b*c?d\"e<f>g|h.txt", "abcdefgh.txt"},
        {"invoice\xe2\x80\xaegpj.exe", "invoicegpj.exe"},        // U+202E
        {"x\xe2\x81\xa6y\xe2\x80\x8bz\xef\xbb\xbf.txt", "xyz.txt"},  // U+2066, U+200B, U+FEFF
        {"a\xc2\x85" "b.txt", "ab.txt"},                          // U+0085 (C1)
        {"caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac.txt", "caf\xc3\xa9 \xe6\x97\xa5\xe6\x9c\xac.txt"},
        {"bad\xff\xfe" "utf8\xc0\xaf.txt", "badutf8.txt"},          // not UTF-8, an overlong `/`
        {"sur\xed\xa0\x80rogate.txt", "surrogate.txt"},
        {NULL, NULL}};
    char out[MB_DOWNLOAD_NAME_MAX + 1];
    for (int i = 0; names[i].in; i++) {
      size_t n = mb_download_name_clean(names[i].in, out, sizeof out);
      if (strcmp(out, names[i].want)) fprintf(stderr, "name %d: got \"%s\", want \"%s\"\n", i, out, names[i].want);
      CHECK(!strcmp(out, names[i].want) && n == strlen(out));
      // (made safe twice, the same)
      char again[MB_DOWNLOAD_NAME_MAX + 1];
      mb_download_name_clean(out, again, sizeof again);
      CHECK(!strcmp(out, again));
    }
    CHECK(mb_download_name_clean(NULL, out, sizeof out) == 0 && out[0] == 0);
    // (an embedded NUL ends the name)
    const char nul[] = "safe.txt\0/../../evil";
    CHECK(mb_download_name_clean(nul, out, sizeof out) == 8 && !strcmp(out, "safe.txt"));
    // too long: cut at MB_DOWNLOAD_NAME_MAX bytes, never inside a character, its end's dots let go again
    char longn[1200];
    for (int i = 0; i < 400; i++) memcpy(longn + 3 * i, "\xe6\x97\xa5", 3);
    longn[1200 - 1] = 0;
    size_t ln = mb_download_name_clean(longn, out, sizeof out);
    CHECK(ln == 255 && strlen(out) == 255 && (unsigned char)out[252] == 0xe6);
    memset(longn, 'a', 254);
    longn[254] = '.', longn[255] = 'b', longn[256] = 0;
    CHECK(mb_download_name_clean(longn, out, sizeof out) == 254 && out[253] == 'a');
    // a smaller buffer: what fits
    char small[6];
    CHECK(mb_download_name_clean("abcdefgh", small, sizeof small) == 5 && !strcmp(small, "abcde"));
    // an attachment as WebKit takes one: its type alone, in any case, spaces around it let go
    CHECK(mb_download_is_attachment("attachment") && mb_download_is_attachment(" Attachment ; filename=\"a.txt\""));
    CHECK(mb_download_is_attachment("ATTACHMENT;filename*=UTF-8''a.txt") && mb_download_is_attachment("\tattachment\t"));
    CHECK(!mb_download_is_attachment(NULL) && !mb_download_is_attachment("") && !mb_download_is_attachment("inline"));
    CHECK(!mb_download_is_attachment("attachments") && !mb_download_is_attachment("inline; filename=attachment"));
    CHECK(!mb_download_is_attachment("attach") && !mb_download_is_attachment("x-attachment"));
    // from an address: its path's last part, %XX decoded (a %2F one a separator too), no query or fragment
    struct {
      const char *in, *want;
    } urls[] = {{"https://example.com/files/report%20Q4.pdf?sig=abc#x", "report Q4.pdf"},
                {"https://example.com/a/..%2F..%2Fetc%2Fpasswd", "passwd"},
                {"https://example.com/a%5C..%5Cb.exe", "b.exe"},
                {"https://example.com/", ""},
                {"https://example.com", ""},
                {"https://example.com/dir/", ""},
                {"https://example.com/%00evil%0a.txt", "evil.txt"},
                {"https://example.com/%e2%80%aetxt.exe", "txt.exe"},
                {"https://example.com/100%", "100%"},
                {"https://example.com/a%zz", "a%zz"},
                {"https://example.com/%2e%2e", ""},
                {"mailto:a@example.com", ""},
                {NULL, NULL}};
    for (int i = 0; urls[i].in; i++) {
      mb_download_name_from_url(urls[i].in, out, sizeof out);
      if (strcmp(out, urls[i].want)) fprintf(stderr, "url name %d: got \"%s\", want \"%s\"\n", i, out, urls[i].want);
      CHECK(!strcmp(out, urls[i].want));
    }
  }
  // SHA-256 (FIPS 180-4 vectors, the padding's edges) and the name a partition is kept under
  {
    unsigned char d[32];
    char hex[65];
    static const char x[] = "0123456789abcdef";
    const char *msgs[] = {"", "abc", "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq", NULL};
    const char *want[] = {"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
                          "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
                          "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"};
    for (int i = 0; msgs[i]; i++) {
      size_t n = strlen(msgs[i]);
      // (split anywhere, the same)
      for (size_t cut = 0; cut <= n; cut++) {
        mb_sha256_2((const unsigned char *)msgs[i], cut, (const unsigned char *)msgs[i] + cut, n - cut, d);
        for (int j = 0; j < 32; j++) hex[2 * j] = x[d[j] >> 4], hex[2 * j + 1] = x[d[j] & 15];
        hex[64] = 0;
        CHECK(!strcmp(hex, want[i]));
      }
    }
    // a million 'a's: many blocks
    static unsigned char ma[1000000];
    memset(ma, 'a', sizeof ma);
    mb_sha256_2(ma, 500001, ma, 499999, d);
    for (int j = 0; j < 32; j++) hex[2 * j] = x[d[j] >> 4], hex[2 * j + 1] = x[d[j] & 15];
    hex[64] = 0;
    CHECK(!strcmp(hex, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0"));
    // 55, 56 and 64 bytes: where the length goes in the same block or the next
    char a55[66];
    memset(a55, 'a', 65);
    a55[65] = 0;
    a55[55] = 0;
    mb_sha256_2((const unsigned char *)a55, 55, NULL, 0, d);
    CHECK(d[0] == 0x9f && d[1] == 0x43 && d[31] == 0x18);
    // a partition's name: the tag's and its, never its own text; two partitions two names
    char h1[65], h2[65], h3[65];
    unsigned char d1[32];
    mb_browser_partition_hash("alice@example.com", d1, h1);
    mb_browser_partition_hash("bob@example.com", NULL, h2);
    mb_browser_partition_hash("alice@example.com", NULL, h3);
    CHECK(strlen(h1) == 64 && strcmp(h1, h2) && !strcmp(h1, h3) && !strstr(h1, "alice"));
    unsigned char want1[32];
    const char tag[] = "invar-browser-partition\nalice@example.com";
    mb_sha256_2((const unsigned char *)tag, sizeof tag - 1, NULL, 0, want1);
    CHECK(!memcmp(d1, want1, 32));
    // WebView2 permission origin check accepts trailing DNS dot verbatim (not stripped via mb_url_said)
    CHECK(mb_download_url_ok("https://meet.example./call"));
    CHECK(mb_download_url_ok("https://meet.example/call"));
  }
#ifdef __cplusplus
  // Windows WebView2 cookie buffer & flush policy state machine (win_cookie_buf.h)
  {
    // Windows WebView2 cookie buffer & unified commit_into/commit_for_view state machine (win_cookie_buf.h)
    {
      MbWinCookieStore st;
      MbWinCookie c1{L"sid", L"v1", L"example.invalid", L"/", true, true, 0.0, 2};
      MbWinCookie c2{L"sid", L"v2", L"example.invalid", L"/", true, true, 0.0, 3};
      MbWinCookie c3{L"pref", L"p1", L"example.invalid", L"/", false, false, 0.0, 2};
      std::vector<std::wstring> applied;
      auto apply_ok = [&applied](const MbWinCookie &c, std::string &cerr) {
        applied.push_back(c.name + L"=" + c.value);
        cerr.clear();
        return true;
      };
      auto apply_fail = [](const MbWinCookie &, std::string &cerr) {
        cerr = "injected setter failure";
        return false;
      };
      std::string cerr;

      // 1. Persistent partition: pre-open -> first view commits & erases -> logout -> second view no-op (never resurrects).
      st.record_set(true, "acct", false, {c1});
      MbWinCookieView pv1{true, "acct", 0, true};
      MbWinCookieView pv2{true, "acct", 0, true};
      applied.clear();
      CHECK(st.commit_for_view(pv1, 0, {}, apply_ok, cerr) && applied.size() == 1 && applied[0] == L"sid=v1");
      CHECK(!st.has_uncommitted(true, "acct") && !st.has_pending(true, "acct"));
      applied.clear();
      CHECK(st.commit_for_view(pv2, 0, {pv1}, apply_ok, cerr) && applied.empty());
      CHECK(st.commit_for_view(pv2, 0, {}, apply_ok, cerr) && applied.empty());

      // 2. Persistent setter failure on first view open MUST preserve uncommitted/pending for retry on next view/op.
      st.record_set(true, "acct", false, {c1});
      CHECK(!st.commit_for_view(pv1, 0, {}, apply_fail, cerr) && !cerr.empty());
      CHECK(st.has_uncommitted(true, "acct") && st.has_pending(true, "acct"));
      // Empty live sync batch must NOT wipe uncommitted!
      st.record_set(true, "acct", true, {});
      CHECK(st.has_uncommitted(true, "acct") && st.has_pending(true, "acct"));
      // Second view retries and consumes it.
      applied.clear();
      CHECK(st.commit_for_view(pv2, 0, {pv1}, apply_ok, cerr) && applied.size() == 1 && applied[0] == L"sid=v1");
      CHECK(!st.has_uncommitted(true, "acct") && !st.has_pending(true, "acct"));

      // 2b. Queued bad item MUST NOT block a valid replacement of the same key via skip_keys;
      //     unrelated failed items remain queued while superseded bad key is consumed on success.
      MbWinCookie bad_pref{L"pref", L"bad_val", L"example.invalid", L"/", false, false, 0.0, 2};
      MbWinCookie good_pref{L"pref", L"good_val", L"example.invalid", L"/", false, false, 0.0, 2};
      MbWinCookie other_fail{L"other", L"fail_val", L"example.invalid", L"/", false, false, 0.0, 2};
      st.record_set(true, "acct", false, {other_fail, bad_pref});
      std::set<std::wstring> incoming{mb_win_cookie_slot_key(L"example.invalid", L"/", L"pref")};
      auto apply_selective = [&applied](const MbWinCookie &c, std::string &e) {
        if (c.value == L"bad_val" || c.value == L"fail_val") {
          e = "rejected";
          return false;
        }
        applied.push_back(c.name + L"=" + c.value);
        e.clear();
        return true;
      };
      applied.clear();
      // Step 1: unrelated `other_fail` fails (stays queued), `bad_pref` skipped (not blocking replacement).
      CHECK(!st.commit_into(true, "acct", false, apply_selective, cerr, &incoming));
      // Step 2: valid `good_pref` succeeds and consumes `bad_pref`, while `other_fail` remains queued.
      CHECK(apply_selective(good_pref, cerr));
      st.record_set(true, "acct", true, {good_pref});
      CHECK(st.has_uncommitted(true, "acct") && st.uncommitted["p:acct"].size() == 1 &&
            st.uncommitted["p:acct"][0].name == L"other");
      st.drop_partition("acct");

      // 3. Persistent live set drops superseded key from uncommitted/pending.
      st.record_set(true, "acct", false, {c1});
      st.record_set(true, "acct", true, {c2});
      CHECK(st.pending.find("p:acct") == st.pending.end() && !st.has_uncommitted(true, "acct"));

      // 4. Ephemeral partition: pre-open -> v1 seeds & keeps reopen seed -> v2 while v1 alive no-op (no overwrite) ->
      //    close all -> v3 re-seeds recreated InPrivate profile.
      st.record_set(false, "ep", false, {c1});
      MbWinCookieView ev1{false, "ep", 1, true};
      MbWinCookieView ev2{false, "ep", 1, true};
      MbWinCookieView ev3{false, "ep", 1, true};
      applied.clear();
      CHECK(st.commit_for_view(ev1, 1, {}, apply_ok, cerr) && applied.size() == 1 && applied[0] == L"sid=v1");
      CHECK(!st.has_uncommitted(false, "ep") && st.has_pending(false, "ep"));
      applied.clear();
      CHECK(st.commit_for_view(ev2, 1, {ev1}, apply_ok, cerr) && applied.empty());
      applied.clear();
      CHECK(st.commit_for_view(ev3, 1, {}, apply_ok, cerr) && applied.size() == 1 && applied[0] == L"sid=v1");

      // 4b. Ephemeral with sibling/anchor alive + uncommitted legacy write: MUST commit ONLY uncommitted
      //     (never replaying already-committed reopen seed `sid=v1` over live state).
      st.record_set(false, "ep", false, {c3});
      applied.clear();
      CHECK(st.commit_for_view(ev2, 1, {ev1}, apply_ok, cerr) && applied.size() == 1 && applied[0] == L"pref=p1");
      CHECK(!st.has_uncommitted(false, "ep") && st.pending["e:ep"].size() == 2);

      // 5. Ephemeral live set upserts into reopen seed so close-all + reopen gets latest injected value.
      st.record_set(false, "ep", true, {c2});
      CHECK(st.pending["e:ep"].size() == 2 && st.pending["e:ep"][0].value == L"v2");

      // 6. Drop clears both buckets; stale pre-drop view (gen 1) never consumes post-drop (gen 2) bucket;
      //    new view (gen 2) ignores surviving old-gen sibling (gen 1) and applies fresh cookies.
      st.drop_partition("ep");
      CHECK(st.pending.find("e:ep") == st.pending.end() && !st.has_uncommitted(false, "ep"));
      st.record_set(false, "ep", false, {c1});
      MbWinCookieView stale_v{false, "ep", 1, true};
      MbWinCookieView fresh_v{false, "ep", 2, true};
      applied.clear();
      CHECK(st.commit_for_view(stale_v, 2, {}, apply_ok, cerr) && applied.empty() && st.has_uncommitted(false, "ep"));
      CHECK(st.commit_for_view(fresh_v, 2, {stale_v}, apply_ok, cerr) && applied.size() == 1 &&
            applied[0] == L"sid=v1" && !st.has_uncommitted(false, "ep"));
    }

    // 7. Strict fail-closed security attribute setter guard: any setter failure MUST abort without calling commit().
    struct FakeWinCookieOps {
      int fail_at;  // 0=none, 1=create, 2=secure, 3=httpOnly, 4=expires, 5=sameSite, 6=commit
      int commits = 0;
      bool create(const std::wstring &, const std::wstring &, const std::wstring &, const std::wstring &) {
        return fail_at != 1;
      }
      bool set_secure(bool) { return fail_at != 2; }
      bool set_http_only(bool) { return fail_at != 3; }
      bool set_expires(double) { return fail_at != 4; }
      bool set_same_site(int) { return fail_at != 5; }
      bool commit() {
        if (fail_at == 6) return false;
        commits++;
        return true;
      }
    };
    MbWinCookie exp_ck{L"sid", L"tok", L"example.invalid", L"/", true, true, 1900000000.0, 3};
    std::string err;
    for (int f = 1; f <= 6; f++) {
      FakeWinCookieOps ops{f, 0};
      err.clear();
      CHECK(!mb_win_apply_one_cookie_fail_closed(exp_ck, ops, err));
      CHECK(!err.empty());
      CHECK(ops.commits == 0);  // NEVER commits a degraded cookie
    }
    {
      FakeWinCookieOps ok_ops{0, 0};
      CHECK(mb_win_apply_one_cookie_fail_closed(exp_ck, ok_ops, err));
      CHECK(err.empty() && ok_ops.commits == 1);
    }

    // 8. Slot key normalization: ASCII case-insensitive domain, host-only vs .domain distinct, name/path case-sensitive.
    CHECK(mb_win_cookie_slot_key(L"Example.COM", L"/app", L"Sid") ==
          mb_win_cookie_slot_key(L"example.com", L"/app", L"Sid"));
    CHECK(mb_win_cookie_slot_key(L"example.com", L"/", L"sid") !=
          mb_win_cookie_slot_key(L".example.com", L"/", L"sid"));
    CHECK(mb_win_cookie_slot_key(L"example.com", L"/", L"sid") !=
          mb_win_cookie_slot_key(L"example.com", L"/", L"SID"));

    // 9. Post-write readback verifier: checks deletion, session, persistent (incl. 400d clamp), value & flags.
    {
      std::map<std::wstring, MbWinCookieReadback> obs;
      std::string rerr;
      CHECK(!mb_win_cookie_matches_readback(exp_ck, obs, 1700000000.0, rerr) && !rerr.empty());
      MbWinCookieReadback rb;
      rb.slot_key = mb_win_cookie_slot_key(exp_ck.domain, exp_ck.path, exp_ck.name);
      rb.value = exp_ck.value;
      rb.secure = false;  // downgraded security flag must be caught!
      rb.http_only = exp_ck.http_only;
      rb.is_session = false;
      rb.expires = 1700000000.0 + 400.0 * 86400.0;
      rb.same_site = exp_ck.same_site;
      obs[rb.slot_key] = rb;
      CHECK(!mb_win_cookie_matches_readback(exp_ck, obs, 1700000000.0, rerr) && !rerr.empty());
      obs[rb.slot_key].secure = true;
      // Value mismatch (silent update drop) MUST fail closed.
      obs[rb.slot_key].value = L"old_tok";
      CHECK(!mb_win_cookie_matches_readback(exp_ck, obs, 1700000000.0, rerr) && !rerr.empty());
      obs[rb.slot_key].value = exp_ck.value;
      // 1900000000 is >400 days beyond 1700000000; Chromium clamps to now + 400 days (1734560000).
      CHECK(mb_win_cookie_matches_readback(exp_ck, obs, 1700000000.0, rerr) && rerr.empty());
      // Degraded to session cookie (is_session=true / expires=0) MUST fail closed.
      obs[rb.slot_key].is_session = true;
      obs[rb.slot_key].expires = 0.0;
      CHECK(!mb_win_cookie_matches_readback(exp_ck, obs, 1700000000.0, rerr) && !rerr.empty());
      // Session cookie requested, but read back with future expiration -> MUST fail closed.
      MbWinCookie sess_ck = exp_ck;
      sess_ck.expires = 0.0;
      obs[rb.slot_key].is_session = false;
      obs[rb.slot_key].expires = 1700000000.0 + 86400.0;
      CHECK(!mb_win_cookie_matches_readback(sess_ck, obs, 1700000000.0, rerr) && !rerr.empty());
      obs[rb.slot_key].is_session = true;
      obs[rb.slot_key].expires = 0.0;
      CHECK(mb_win_cookie_matches_readback(sess_ck, obs, 1700000000.0, rerr) && rerr.empty());
      // Within 400 days: exact persistent match succeeds.
      MbWinCookie short_ck = exp_ck;
      short_ck.expires = 1700000000.0 + 86400.0 * 30.0;
      obs[rb.slot_key].is_session = false;
      obs[rb.slot_key].expires = short_ck.expires;
      CHECK(mb_win_cookie_matches_readback(short_ck, obs, 1700000000.0, rerr) && rerr.empty());
      // Past-expiry deletion: STILL PRESENT -> MUST fail closed; ABSENT -> succeeds.
      MbWinCookie past_ck = exp_ck;
      past_ck.expires = 1600000000.0;
      CHECK(!mb_win_cookie_matches_readback(past_ck, obs, 1700000000.0, rerr) && !rerr.empty());
      obs.clear();
      CHECK(mb_win_cookie_matches_readback(past_ck, obs, 1700000000.0, rerr) && rerr.empty());
    }

    std::string jq;
    mb_win_json_append_quoted(jq, "a\"b\\c\n");
    CHECK(jq == "\"a\\\"b\\\\c\\n\"");
  }
#endif
  // a site's settings (view_open kind 3): `media_ask` / `bridged` true or false, read whole or refused
  {
    int ma = -1, br = -1;
    CHECK(mb_site_settings("{\"media_ask\":true}", &ma) && ma == 1);
    CHECK(mb_site_settings(" {\"media_ask\":false} ", &ma) && ma == 0);
    CHECK(mb_site_settings("{}", &ma) && ma == 0);
    CHECK(mb_site_settings_opts("{}", &ma, &br) && ma == 0 && br == 1);
    CHECK(mb_site_settings_opts("{\"bridged\":false}", &ma, &br) && ma == 0 && br == 0);
    CHECK(mb_site_settings_opts("{\"bridged\":true}", &ma, &br) && ma == 0 && br == 1);
    CHECK(mb_site_settings_opts("{\"media_ask\":true,\"bridged\":false}", &ma, &br) && ma == 1 && br == 0);
    const char *bad[] = {"{\"media_ask\":1}", "{\"media_ask\":\"true\"}", "{\"bridged\":0}", "{\"bridged\":\"false\"}",
                         "{\"media_ask\":true,\"x\":1}", "{\"partition\":\"a\"}", "[true]", "{\"media_ask\":true}x",
                         "{bad", "", "null", "{\"media_ask\":true}\n{}", NULL};
    for (int i = 0; bad[i]; i++) {
      ma = -1, br = -1;
      CHECK(!mb_site_settings_opts(bad[i], &ma, &br) && ma == 0 && br == 1);
    }
    CHECK(!mb_site_settings_opts(NULL, &ma, &br) && ma == 0 && br == 1);
  }
  // a page's settings (view_open kind 7): `media_needs_tap` true or false, read whole or refused
  {
    int tap = -1;
    CHECK(mb_page_settings_opts("{\"media_needs_tap\":true}", &tap) && tap == 1);
    CHECK(mb_page_settings_opts(" {\"media_needs_tap\":false} ", &tap) && tap == 0);
    CHECK(mb_page_settings_opts("{}", &tap) && tap == 0);
    const char *bad[] = {"{\"media_needs_tap\":1}", "{\"media_needs_tap\":\"true\"}", "{\"media_needs_tap\":true,\"x\":1}",
                         "{\"media_ask\":true}", "[true]", "{\"media_needs_tap\":true}x", "{bad", "", "null", NULL};
    for (int i = 0; bad[i]; i++) {
      tap = -1;
      CHECK(!mb_page_settings_opts(bad[i], &tap) && tap == 0);
    }
    CHECK(!mb_page_settings_opts(NULL, &tap) && tap == 0);
  }
  // a browser's opt-in bridge: `bridge` true or false, `preload_b64` standard padded base64 of at most 256 KiB of UTF-8
  // with no NUL in it (browser_bridge.h), decoded byte for byte; neither asked, nothing of the app's in its page
  {
    mb_browser_opts o;
    char *pp = NULL, **zz = NULL, *pre = NULL;
    size_t nn = 0, pl = 0;
    CHECK(mb_browser_settings_ex("{}", &pp, &zz, &nn, &o, &pre, &pl, NULL) && !o.bridge && !o.preload && !pre && pl == 0);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_ex("{\"partition\":\"a\"}", &pp, &zz, &nn, &o, &pre, &pl, NULL) && !o.bridge && !o.preload && !pre);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_ex("{\"bridge\":true}", &pp, &zz, &nn, &o, &pre, &pl, NULL) && o.bridge == 1 && !o.preload && !pre);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_ex("{\"bridge\":false}", &pp, &zz, &nn, &o, &pre, &pl, NULL) && o.bridge == 0);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(mb_browser_settings_ex("{\"preload_b64\":\"YWxlcnQoMSk=\"}", &pp, &zz, &nn, &o, &pre, &pl, NULL) && o.preload == 1 &&
          !o.bridge && pre && pl == 8 && !strcmp(pre, "alert(1)"));
    mb_browser_settings_free(pp, zz, nn);
    free(pre), pre = NULL;
    // (line breaks, tabs, quotes and backslashes of the script ride as base64: no control character in the settings)
    CHECK(mb_browser_settings_ex("{\"bridge\":true,\"preload_b64\":\"YQoJYiJjXGQNCg==\"}", &pp, &zz, &nn, &o, &pre, &pl, NULL) &&
          o.bridge && o.preload && pl == 10 && !memcmp(pre, "a\n\tb\"c\\d\r\n", 11));
    mb_browser_settings_free(pp, zz, nn);
    free(pre), pre = NULL;
    // (any character, written as UTF-8)
    CHECK(mb_browser_settings_ex("{\"preload_b64\":\"w6nigJTwnYSe\"}", &pp, &zz, &nn, &o, &pre, &pl, NULL) && pl == 9 &&
          !strcmp(pre, "\xc3\xa9\xe2\x80\x94\xf0\x9d\x84\x9e"));
    mb_browser_settings_free(pp, zz, nn);
    free(pre), pre = NULL;
    // (`\/` in JSON is a `/`)
    CHECK(mb_browser_settings_ex("{\"preload_b64\":\"Lz8\\/\"}", &pp, &zz, &nn, &o, &pre, &pl, NULL) && !strcmp(pre, "/??"));
    mb_browser_settings_free(pp, zz, nn);
    free(pre), pre = NULL;
    // (an empty preload is none)
    CHECK(mb_browser_settings_ex("{\"preload_b64\":\"\"}", &pp, &zz, &nn, &o, &pre, &pl, NULL) && !o.preload && !pre && pl == 0);
    mb_browser_settings_free(pp, zz, nn);
    char *iso = NULL;
    CHECK(mb_browser_settings_ex("{\"preload_b64\":\"YQ==\",\"isolated_bridge\":true,\"isolated_preload_b64\":\"Yg==\"}",
                                 &pp, &zz, &nn, &o, &pre, &pl, &iso) &&
          !o.bridge && o.preload && o.isolated_bridge && o.isolated_preload && pre && iso &&
          !strcmp(pre, "a") && !strcmp(iso, "b"));
    mb_browser_settings_free(pp, zz, nn);
    free(pre), free(iso);
    CHECK(mb_browser_settings_ex("{\"bridge\":true,\"isolated_preload_b64\":\"\"}", &pp, &zz, &nn, &o, &pre, &pl, &iso) &&
          o.bridge && !o.isolated_bridge && !o.isolated_preload && !iso && !pre);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(!mb_browser_settings_ex("{\"preload_b64\":\"YQ==\",\"isolated_preload_b64\":\"AA==\"}",
                                  &pp, &zz, &nn, &o, &pre, &pl, &iso) && !pre && !iso && !pp && !zz && !o.preload);
    CHECK(!reads("{\"isolated_bridge\":1}") && !reads("{\"isolated_preload_b64\":false}") &&
          !reads("{\"isolated_preload_b64\":\"/w==\"}"));
    // (checked all the same where it is not wanted: mb_browser_settings_opts and mb_browser_settings)
    CHECK(mb_browser_settings_opts("{\"preload_b64\":\"YWxlcnQoMSk=\"}", &pp, &zz, &nn, &o) && o.preload == 1);
    mb_browser_settings_free(pp, zz, nn);
    CHECK(!mb_browser_settings_opts("{\"preload_b64\":\"YQ\"}", &pp, &zz, &nn, &o) && !o.preload && !pp);
    CHECK(!reads("{\"preload_b64\":\"AA==\"}"));
    const char *bad_bridge[] = {
        "{\"bridge\":1}", "{\"bridge\":\"true\"}", "{\"bridge\":null}", "{\"bridge\":[]}",
        "{\"preload_b64\":1}", "{\"preload_b64\":null}", "{\"preload_b64\":true}", "{\"preload_b64\":[\"YQ==\"]}",
        // not base64 as written: no padding, URL-safe digits, padding inside, white space, a fourth `=`
        "{\"preload_b64\":\"YQ\"}", "{\"preload_b64\":\"YWx\"}", "{\"preload_b64\":\"YW-x\"}", "{\"preload_b64\":\"YW_x\"}",
        "{\"preload_b64\":\"YQ==YQ==\"}", "{\"preload_b64\":\"=YQ=\"}", "{\"preload_b64\":\"Y Q==\"}",
        "{\"preload_b64\":\"Y===\"}", "{\"preload_b64\":\"====\"}", "{\"preload_b64\":\"YQ=a\"}",
        "{\"preload_b64\":\"YQ\\u003d\\u003d\\u003d\\u003d\"}",
        // the bits padding leaves over not zero (another way to write the same bytes)
        "{\"preload_b64\":\"YR==\"}", "{\"preload_b64\":\"w6l=\"}",
        // a NUL byte in it, anywhere
        "{\"preload_b64\":\"AA==\"}", "{\"preload_b64\":\"YQBi\"}",
        // not UTF-8: a lone continuation, 0xFF, an overlong NUL, an overlong '/', a surrogate, past U+10FFFF, cut short
        "{\"preload_b64\":\"gA==\"}", "{\"preload_b64\":\"/w==\"}", "{\"preload_b64\":\"wIA=\"}",
        "{\"preload_b64\":\"4ICv\"}", "{\"preload_b64\":\"7aCA\"}", "{\"preload_b64\":\"9JCAgA==\"}",
        "{\"preload_b64\":\"w6\\/igA==\"}", "{\"preload_b64\":\"4oA=\"}", NULL};
    for (int i = 0; bad_bridge[i]; i++) {
      pre = (char *)"x";
      int ok = mb_browser_settings_ex(bad_bridge[i], &pp, &zz, &nn, &o, &pre, &pl, NULL);
      if (ok) fprintf(stderr, "read, should be refused: %s\n", bad_bridge[i]), mb_browser_settings_free(pp, zz, nn);
      CHECK(!ok && !pp && !zz && nn == 0 && !pre && pl == 0 && !o.bridge && !o.preload);
    }
    // at most 256 KiB decoded: 262144 bytes read, 262145 refused
    {
      size_t groups = 87381;
      char *big = (char *)malloc(groups * 4 + 64);
      strcpy(big, "{\"preload_b64\":\"");
      size_t w = strlen(big);
      for (size_t i = 0; i < groups; i++) memcpy(big + w, "YWFh", 4), w += 4;
      strcpy(big + w, "YQ==\"}");
      CHECK(mb_browser_settings_ex(big, &pp, &zz, &nn, &o, &pre, &pl, NULL) && o.preload && pl == MB_BROWSER_PRELOAD_MAX &&
            strlen(pre) == MB_BROWSER_PRELOAD_MAX);
      mb_browser_settings_free(pp, zz, nn);
      free(pre), pre = NULL;
      strcpy(big + w, "YWE=\"}");
      CHECK(!mb_browser_settings_ex(big, &pp, &zz, &nn, &o, &pre, &pl, NULL) && !pre && !o.preload);
      free(big);
    }
    // decoded directly
    CHECK(mb_browser_preload_decode("", &pre, &pl) && pre && pl == 0 && !*pre);
    free(pre), pre = NULL;
    CHECK(!mb_browser_preload_decode(NULL, &pre, &pl) && !pre);
    CHECK(mb_browser_preload_decode("YWI=", &pre, &pl) && pl == 2 && !strcmp(pre, "ab"));
    free(pre), pre = NULL;
  }
  // the origin a bridged browser's page message is told with on Apple: its frame's security origin, read as an address
  {
    char og[128];
    CHECK(!strcmp(mb_browser_origin("https://example.com/a?b#c", og, sizeof og), "https://example.com"));
    CHECK(!strcmp(mb_browser_origin("HTTPS://Login.Example.COM:443/x", og, sizeof og), "https://login.example.com"));
    CHECK(!strcmp(mb_browser_origin("http://example.com:80", og, sizeof og), "http://example.com"));
    CHECK(!strcmp(mb_browser_origin("https://example.com:8443/", og, sizeof og), "https://example.com:8443"));
    CHECK(!strcmp(mb_browser_origin("http://example.com:443/", og, sizeof og), "http://example.com:443"));
    CHECK(!strcmp(mb_browser_origin("https://u:p@example.com/", og, sizeof og), "https://example.com"));
    CHECK(!strcmp(mb_browser_origin("https://[::1]:8080/x", og, sizeof og), "https://[::1]:8080"));
    CHECK(!strcmp(mb_browser_origin("https://example.com:/", og, sizeof og), "https://example.com"));
    const char *none[] = {"about:blank", "about:srcdoc", "data:text/html,x", "blob:https://example.com/1",
                          "file:///etc/passwd", "javascript:alert(1)", "https://", "https:///x", "https:example.com",
                          "https://example.com:0/", "https://example.com:65536/", "https://example.com:8x/",
                          "https://ex ample.com/", "https://ex%41mple.com/", "https://[::1/", "https://[::1]x/",
                          "ftp://example.com/", "", NULL};
    for (int i = 0; none[i]; i++) {
      mb_browser_origin(none[i], og, sizeof og);
      if (strcmp(og, "null")) fprintf(stderr, "origin of %s: %s\n", none[i], og);
      CHECK(!strcmp(og, "null"));
    }
    CHECK(!strcmp(mb_browser_origin(NULL, og, sizeof og), "null"));
    char tiny[12];
    CHECK(!strcmp(mb_browser_origin("https://example.com/", tiny, sizeof tiny), "null"));
  }
  // a first navigation held back till the document-start scripts are in (browser_bridge.h's gate, as Windows uses it
  // with AddScriptToExecuteOnDocumentCreated's completions coming later): answers held in a queue and given back in turn
  {
    mb_bridge_gate g = {0, 0, 0, 0};
    // none asked for: the web view ready goes at once, once
    CHECK(mb_bridge_gate_arm(&g) == MB_GATE_GO && g.fired);
    CHECK(mb_bridge_gate_arm(&g) == MB_GATE_WAIT && mb_bridge_gate_done(&g, 1) == MB_GATE_WAIT);
    // two asked for (invarHost, the preload), answered after the web view is ready: nothing till both are in
    int queue[2] = {1, 1}, navigations = 0, failures = 0;
    mb_bridge_gate h = {0, 0, 0, 0};
    mb_bridge_gate_add(&h);
    mb_bridge_gate_add(&h);
    int act = mb_bridge_gate_arm(&h);
    CHECK(act == MB_GATE_WAIT);
    for (int i = 0; i < 2; i++) {
      CHECK(navigations == 0);
      act = mb_bridge_gate_done(&h, queue[i]);
      navigations += act == MB_GATE_GO, failures += act == MB_GATE_FAIL;
    }
    CHECK(navigations == 1 && failures == 0);
    // answered before the web view is ready: it goes as it is ready
    mb_bridge_gate k = {0, 0, 0, 0};
    mb_bridge_gate_add(&k);
    CHECK(mb_bridge_gate_done(&k, 1) == MB_GATE_WAIT);
    CHECK(mb_bridge_gate_arm(&k) == MB_GATE_GO);
    // one refused (the first or the last, before or after it is ready): no navigation ever, its failure said once
    for (int order = 0; order < 4; order++) {
      mb_bridge_gate f = {0, 0, 0, 0};
      int go = 0, fail = 0;
      mb_bridge_gate_add(&f);
      mb_bridge_gate_add(&f);
      if (order & 1) act = mb_bridge_gate_arm(&f), go += act == MB_GATE_GO, fail += act == MB_GATE_FAIL;
      int answers[2] = {order & 2 ? 1 : 0, order & 2 ? 0 : 1};
      for (int i = 0; i < 2; i++)
        act = mb_bridge_gate_done(&f, answers[i]), go += act == MB_GATE_GO, fail += act == MB_GATE_FAIL;
      if (!(order & 1)) act = mb_bridge_gate_arm(&f), go += act == MB_GATE_GO, fail += act == MB_GATE_FAIL;
      CHECK(go == 0 && fail == 1);
      CHECK(mb_bridge_gate_arm(&f) == MB_GATE_WAIT && mb_bridge_gate_done(&f, 1) == MB_GATE_WAIT);
    }
  }
  // something else the bridge needs refused (its message handler not added): never a navigation, its failure once,
  // whether it is refused before the web view is ready or after, with scripts pending or answered
  {
    for (int order = 0; order < 3; order++) {
      mb_bridge_gate g = {0, 0, 0, 0};
      int go = 0, fail = 0, act;
      mb_bridge_gate_add(&g);
      mb_bridge_gate_add(&g);
      if (order == 0) act = mb_bridge_gate_fail(&g), go += act == MB_GATE_GO, fail += act == MB_GATE_FAIL;
      act = mb_bridge_gate_done(&g, 1), go += act == MB_GATE_GO, fail += act == MB_GATE_FAIL;
      if (order == 1) act = mb_bridge_gate_fail(&g), go += act == MB_GATE_GO, fail += act == MB_GATE_FAIL;
      act = mb_bridge_gate_arm(&g), go += act == MB_GATE_GO, fail += act == MB_GATE_FAIL;
      if (order == 2) act = mb_bridge_gate_fail(&g), go += act == MB_GATE_GO, fail += act == MB_GATE_FAIL;
      act = mb_bridge_gate_done(&g, 1), go += act == MB_GATE_GO, fail += act == MB_GATE_FAIL;
      CHECK(go == 0 && fail == 1);
    }
    // (none pending, ready: a handler refused then still stops it)
    mb_bridge_gate h = {0, 0, 0, 0};
    CHECK(mb_bridge_gate_fail(&h) == MB_GATE_WAIT && mb_bridge_gate_arm(&h) == MB_GATE_FAIL);
    // (invarHost's script answered, the preload asked for only then: no navigation between the two)
    mb_bridge_gate k = {0, 0, 0, 0};
    mb_bridge_gate_add(&k);
    mb_bridge_gate_add(&k);
    CHECK(mb_bridge_gate_arm(&k) == MB_GATE_WAIT);
    CHECK(mb_bridge_gate_done(&k, 1) == MB_GATE_WAIT);
    CHECK(mb_bridge_gate_done(&k, 1) == MB_GATE_GO);
  }
  if (failed) return 1;
  printf("browser_settings_test: ok\n");
  return 0;
}
