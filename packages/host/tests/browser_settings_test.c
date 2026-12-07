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
  // the settings beyond partition and zones: each read as asked, refused where it is not one
  {
    mb_browser_opts o;
    char *pp = NULL, **zz = NULL;
    size_t nn = 0;
    CHECK(mb_browser_settings_opts("{\"partition\":\"alice\",\"persistent\":true,\"open_tab\":true,\"hover\":false,\"bg\":4294967295}", &pp, &zz, &nn, &o));
    CHECK(o.persistent == 1 && o.open_tab == 1 && o.hover == 0 && o.has_bg == 1 && o.bg == 0xFFFFFFFFul);
    mb_browser_settings_free(pp, zz, nn);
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
                              "{\"bg\":99999999999}", "{\"bg\":\"#fff\"}", "{\"bg\":true}", "{\"bg\":+1}", NULL};
    for (int i = 0; bad_opts[i]; i++) {
      int ok = mb_browser_settings_opts(bad_opts[i], &pp, &zz, &nn, &o);
      if (ok) fprintf(stderr, "read, should be refused: %s\n", bad_opts[i]), mb_browser_settings_free(pp, zz, nn);
      CHECK(!ok && !pp && !zz && nn == 0 && !o.persistent && !o.open_tab && !o.hover && !o.has_bg);
      // (and refused by the reader that wants none of them too)
      CHECK(!reads(bad_opts[i]));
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
  }
  if (failed) return 1;
  printf("browser_settings_test: ok\n");
  return 0;
}
