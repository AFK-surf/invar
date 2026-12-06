// packages/host/native/browser_settings.h and url_parts.h: a browser's settings (view_open kind 5) read whole or
// refused, as Linux's and Windows' hosts read them; zones matched as hosts are (IPv6 in any form, IP zones exact);
// what a log says of an address.
//   cc -Wall -Wextra -Werror -Wno-unused-function -Ipackages/host/native
//     packages/host/tests/browser_settings_test.c -o target/browser_settings_test && target/browser_settings_test
#include <stdio.h>
#include "mini_json.h"
#include "url_parts.h"
#include "browser_settings.h"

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

int main(void) {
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
  if (failed) return 1;
  printf("browser_settings_test: ok\n");
  return 0;
}
