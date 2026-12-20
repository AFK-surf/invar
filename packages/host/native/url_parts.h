// The parts of an address a host looks at without keeping the rest (C, as each host's own code reads it: Apple's,
// Linux's, Windows'; Android's NativeViews.Browser and Host have the same in Java; ui's native.pion the same in Pion):
// - a host name as zones and hosts are compared (mb_host_canon: lower case, no final dot, an IPv6 address in one
//   form whichever way it was written), the host of an http(s) address (mb_url_host) and whether it is in a browser's
//   leave_zones (mb_url_in_zones: ui's browser_url_host and browser_in_zones);
// - what a log says of an address handed to the system (mb_url_said): its scheme and its host and port as checked
//   here alone, never its path, query or fragment (an OAuth code, a token, a share link's key may be in any of them),
//   a user or password before an @, nor a character no host has;
// - whether text the app sends a host holds a control character, raw or escaped in JSON (mb_text_has_control): a
//   browser's partition never does (a C string would end at its NUL and two partitions be one);
// - whether a page's or a site's link may be told to the app's `leave` (mb_url_leave_ok);
// - where an unbridged site's frames may go beside its own pages (mb_site_unbridged_local_url).
#ifndef MB_URL_PARTS_H
#define MB_URL_PARTS_H
#include <stddef.h>
#include <stdio.h>
#include <string.h>

static inline char mb_url_lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }

static inline int mb_url_hex(char c) {
  c = mb_url_lower(c);
  return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

// The IPv6 address `s` (`n` bytes, no brackets) in one form in `out` (`cap` bytes with its NUL): its eight groups in
// lower case hex, none of them with a leading zero, a colon between ("::1" and "0:0::1" alike "0:0:0:0:0:0:0:1"; a
// last IPv4 part as its two groups); its length, 0 where it is no IPv6 address (a zone index, "%…", is none here).
static inline size_t mb_ip6_canon(const char *s, size_t n, char *out, size_t cap) {
  unsigned g[8];
  int ng = 0, gap = -1;
  size_t i = 0;
  if (n >= 2 && s[0] == ':' && s[1] == ':') gap = 0, i = 2;
  else if (n >= 1 && s[0] == ':') return 0;
  while (i < n) {
    // a last IPv4 part (four decimal numbers, each 0-255, no leading zero)
    size_t j = i;
    while (j < n && s[j] != ':') j++;
    if (j == n && memchr(s + i, '.', n - i)) {
      unsigned b[4];
      int nb = 0;
      size_t k = i;
      for (;;) {
        size_t d = k;
        unsigned val = 0;
        while (d < n && s[d] >= '0' && s[d] <= '9' && d - k < 3) val = val * 10 + (unsigned)(s[d] - '0'), d++;
        if (d == k || val > 255 || (d - k > 1 && s[k] == '0') || nb == 4) return 0;
        b[nb++] = val;
        if (d == n) break;
        if (s[d] != '.') return 0;
        k = d + 1;
      }
      if (nb != 4 || ng > 6) return 0;
      g[ng++] = b[0] << 8 | b[1];
      g[ng++] = b[2] << 8 | b[3];
      i = n;
      break;
    }
    if (j == i || j - i > 4 || ng >= 8) return 0;
    unsigned val = 0;
    for (size_t k = i; k < j; k++) {
      int h = mb_url_hex(s[k]);
      if (h < 0) return 0;
      val = val << 4 | (unsigned)h;
    }
    g[ng++] = val;
    if (j == n) {
      i = n;
      break;
    }
    // (past its colon: another group, or a second colon for the gap, once)
    i = j + 1;
    if (i < n && s[i] == ':') {
      if (gap >= 0) return 0;
      gap = ng;
      i++;
    } else if (i == n) {
      return 0;
    }
  }
  if (gap < 0 ? ng != 8 : ng > 7) return 0;
  unsigned full[8] = {0};
  if (gap < 0) {
    memcpy(full, g, sizeof full);
  } else {
    for (int k = 0; k < gap; k++) full[k] = g[k];
    for (int k = gap; k < ng; k++) full[8 - (ng - k)] = g[k];
  }
  size_t o = 0;
  for (int k = 0; k < 8; k++) {
    char part[8];
    int w = snprintf(part, sizeof part, k ? ":%x" : "%x", full[k]);
    if (w <= 0 || o + (size_t)w + 1 > cap) return 0;
    memcpy(out + o, part, (size_t)w);
    o += (size_t)w;
  }
  out[o] = 0;
  return o;
}

// Whether the host name `h` (mb_host_canon's) is an IP address: an IPv6 one (a colon in it), or one of digits and
// dots alone (IPv4, in any of its forms); a zone that is one, or a host that is one, matches only itself.
static inline int mb_host_is_ip(const char *h) {
  if (strchr(h, ':')) return 1;
  for (const char *p = h; *p; p++)
    if (!((*p >= '0' && *p <= '9') || *p == '.')) return 0;
  return *h != 0;
}

// The host name `h` (`n` bytes: a URL's host or a zone as the app gave it) in `out` (`cap` bytes with its NUL) as
// they are compared: lower case, the brackets of an IPv6 address and any final dot let go, an IPv6 address in
// mb_ip6_canon's form; its length, 0 where it is no host name: only ASCII letters, digits, - . and _ in one (an
// international name as its punycode, as a browser says it), and one that ends in a number (WHATWG URL: its last
// label all decimal digits, or 0x and hex digits) only a standard IPv4 address (four decimal numbers 0-255, no
// leading zero: "010.0.0.1", "1.2.3", "0x7f000001", "0x7f.0.0.1" and "foo.0x1" are none).
static inline size_t mb_host_canon(const char *h, size_t n, char *out, size_t cap) {
  if (!h || cap == 0) return 0;
  out[0] = 0;
  if (n >= 2 && h[0] == '[' && h[n - 1] == ']') h++, n -= 2;
  while (n > 0 && h[n - 1] == '.') n--;
  if (n == 0) return 0;
  if (memchr(h, ':', n)) return mb_ip6_canon(h, n, out, cap);
  if (n + 1 > cap) return 0;
  for (size_t i = 0; i < n; i++) {
    char c = mb_url_lower(h[i]);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_')) return 0;
    out[i] = c;
  }
  out[n] = 0;
  // (ends in a number: its last label all digits, or 0x and hex digits (0x alone too))
  size_t last = n;
  while (last > 0 && out[last - 1] != '.') last--;
  int number = last < n;
  if (n - last >= 2 && out[last] == '0' && out[last + 1] == 'x') {
    for (size_t k = last + 2; k < n; k++)
      if (mb_url_hex(out[k]) < 0) number = 0;
  } else {
    for (size_t k = last; k < n; k++)
      if (out[k] < '0' || out[k] > '9') number = 0;
  }
  if (number) {
    // (a standard IPv4 address or none: four decimal numbers 0-255, no leading zero)
    if (!mb_host_is_ip(out)) return 0;
    int parts = 0;
    for (size_t k = 0; k <= n;) {
      size_t d = k;
      unsigned val = 0;
      while (d < n && out[d] != '.' && d - k < 4) val = val * 10 + (unsigned)(out[d] - '0'), d++;
      if (d == k || d - k > 3 || val > 255 || (d - k > 1 && out[k] == '0') || ++parts > 4) return 0;
      if (d == n) break;
      if (out[d] != '.') return 0;
      k = d + 1;
    }
    if (parts != 4) return 0;
  }
  return n;
}

// The authority of `u` (between its "://" and its path, query or fragment) after any user and password (its last @):
// its start and its length; 0 where `u` has no "://" after a scheme (`mailto:`, `tel:`) or none after it.
static inline size_t mb_url_authority(const char *u, const char **from) {
  const char *sep = u ? strstr(u, "://") : NULL;
  if (!sep || sep == u) return 0;
  // (a scheme before it: letters, digits, + - . alone)
  for (const char *p = u; p < sep; p++) {
    char c = mb_url_lower(*p);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) return 0;
  }
  const char *a = sep + 3;
  size_t n = strcspn(a, "/?#\\");
  for (size_t i = n; i > 0; i--)
    if (a[i - 1] == '@') {
      a += i, n -= i;
      break;
    }
  *from = a;
  return n;
}

// The host and port of an authority `a` (`n` bytes): the host's start and length (an IPv6 one with its brackets) and
// the port's (0 none); 0 where it is malformed (a bracket not closed, a port not all digits).
static inline int mb_url_host_port(const char *a, size_t n, size_t *hn, const char **port, size_t *pn) {
  size_t h = n;
  if (n && a[0] == '[') {
    const char *close = (const char *)memchr(a, ']', n);
    if (!close) return 0;
    h = (size_t)(close - a) + 1;
    if (h < n && a[h] != ':') return 0;
  } else {
    const char *colon = (const char *)memchr(a, ':', n);
    if (colon) h = (size_t)(colon - a);
  }
  *hn = h;
  *port = h < n ? a + h + 1 : a + n;
  *pn = h < n ? n - h - 1 : 0;
  for (size_t i = 0; i < *pn; i++)
    if ((*port)[i] < '0' || (*port)[i] > '9') return 0;
  return 1;
}

// The host of the http(s) address `u` in `out` (at most `cap` bytes with its NUL), as mb_host_canon has it; its
// length, 0 where `u` is no http(s) address with a host (or it does not fit).
static inline size_t mb_url_host(const char *u, char *out, size_t cap) {
  if (!u || cap == 0) return 0;
  out[0] = 0;
  size_t sl = 0;
  while (u[sl] && u[sl] != ':') sl++;
  char s[6] = {0};
  if (sl != 4 && sl != 5) return 0;
  for (size_t i = 0; i < sl; i++) s[i] = mb_url_lower(u[i]);
  if (strcmp(s, "http") && strcmp(s, "https")) return 0;
  const char *a = NULL, *port = NULL;
  size_t n = mb_url_authority(u, &a), hn = 0, pn = 0;
  if (!n || !mb_url_host_port(a, n, &hn, &port, &pn)) return 0;
  return mb_host_canon(a, hn, out, cap);
}

// Whether `host` (mb_host_canon's) is in `zone` (as the app gave it, made mb_host_canon's here): the zone itself, or a
// name under it (a.app.example under app.example); where either is an IP address, only the zone itself.
static inline int mb_url_in_zone(const char *host, const char *zone) {
  if (!host || !zone || !*host) return 0;
  char z[256];
  size_t zn = mb_host_canon(zone, strlen(zone), z, sizeof z);
  if (!zn) return 0;
  size_t hn = strlen(host);
  if (hn == zn && !memcmp(host, z, zn)) return 1;
  if (mb_host_is_ip(host) || mb_host_is_ip(z)) return 0;
  return hn > zn + 1 && host[hn - zn - 1] == '.' && !memcmp(host + hn - zn, z, zn);
}

// Whether the http(s) address `u` is in one of the `n` zones.
static inline int mb_url_in_zones(const char *u, const char *const *zones, size_t n) {
  if (n == 0) return 0;
  char host[256];
  if (!mb_url_host(u, host, sizeof host)) return 0;
  for (size_t i = 0; i < n; i++)
    if (mb_url_in_zone(host, zones[i])) return 1;
  return 0;
}

// What a log says of the address `u` (handed to the system) in `out` (`cap` bytes with its NUL): "scheme://host" or
// "scheme://host:port" for one with an authority, its host as mb_host_canon has it ("scheme://-" where it is none),
// "scheme:" for any other ("mailto:", "tel:", an app's), "-" where it has no scheme; nothing else of it.
static inline const char *mb_url_said(const char *u, char *out, size_t cap) {
  if (!out || cap < 2) return "";
  size_t sl = 0;
  if (u)
    while (u[sl] && u[sl] != ':' && sl < 32) {
      char c = mb_url_lower(u[sl]);
      if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) break;
      sl++;
    }
  if (!u || sl == 0 || u[sl] != ':' || sl + 6 > cap) {
    out[0] = '-', out[1] = 0;
    return out;
  }
  size_t o = 0;
  for (size_t i = 0; i < sl; i++) out[o++] = mb_url_lower(u[i]);
  out[o++] = ':';
  out[o] = 0;
  const char *a = NULL, *port = NULL;
  size_t n = mb_url_authority(u, &a), hn = 0, pn = 0;
  if (!n && strncmp(u + sl, "://", 3)) return out;
  out[o++] = '/', out[o++] = '/';
  char host[256];
  size_t h = n && mb_url_host_port(a, n, &hn, &port, &pn) ? mb_host_canon(a, hn, host, sizeof host) : 0;
  int v6 = h && strchr(host, ':');
  if (!h || o + h + (v6 ? 2 : 0) + (pn ? pn + 1 : 0) + 1 > cap || pn > 5) {
    out[o++] = '-';
    out[o] = 0;
    return out;
  }
  if (v6) out[o++] = '[';
  memcpy(out + o, host, h), o += h;
  if (v6) out[o++] = ']';
  if (pn) {
    out[o++] = ':';
    memcpy(out + o, port, pn), o += pn;
  }
  out[o] = 0;
  return out;
}

// Whether the text `s` (UTF-8, JSON or not) holds a control character (below U+0020, or U+007F): raw, or as a JSON
// string's escape of one (\b \f \n \r \t, \u0000-\u001f, \u007f).
static inline int mb_text_has_control(const char *s) {
  for (const char *p = s; p && *p; p++) {
    unsigned char c = (unsigned char)*p;
    if (c < 0x20 || c == 0x7f) return 1;
    if (c != '\\' || !p[1]) continue;
    char e = p[1];
    if (e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't') return 1;
    if (e == 'u' && p[2] == '0' && p[3] == '0' && p[4] && p[5]) {
      int hi = mb_url_hex(p[4]), lo = mb_url_hex(p[5]);
      if (hi == 0 || hi == 1 || (hi == 7 && lo == 15)) return 1;
    }
    p++;  // (an escaped character: past it, a backslash escaped not taken for another escape)
  }
  return 0;
}

// Whether the address `u` (as its web view says it) may be told to the app as a page's or a site's link left by, not
// followed (NativeView::page's and ::site's `leave`): one with a scheme (a letter, then letters, digits, + - .) and no
// control character (below U+0020, or U+007F) anywhere in it; never about:, data:, blob:, javascript: nor file: (in
// any case: nothing of the page's own, nothing a script makes, none of the device's files), and never one of `own`
// (NULL or "": none), the view's own pages: `own` a scheme with its colon ("mbui-preview:": any address of it, in any
// case) or an http(s) origin ("https://page.mbui.invalid": any http or https address of its host, as mb_url_host has
// it: any case, user, port or final dot; one whose host mb_url_host cannot read none either, fail-closed).
static inline int mb_url_leave_ok(const char *u, const char *own) {
  if (!u || !((u[0] >= 'a' && u[0] <= 'z') || (u[0] >= 'A' && u[0] <= 'Z'))) return 0;
  size_t sl = 0;
  while (u[sl] && u[sl] != ':') {
    char c = mb_url_lower(u[sl]);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) return 0;
    sl++;
  }
  if (u[sl] != ':') return 0;
  for (const char *p = u; *p; p++)
    if ((unsigned char)*p < 0x20 || (unsigned char)*p == 0x7f) return 0;
  static const char *const refused[] = {"about", "data", "blob", "javascript", "file"};
  for (size_t i = 0; i < sizeof refused / sizeof *refused; i++) {
    size_t rn = strlen(refused[i]);
    size_t k = 0;
    while (k < rn && mb_url_lower(u[k]) == refused[i][k]) k++;
    if (k == rn && sl == rn) return 0;
  }
  if (own && *own) {
    size_t on = strlen(own);
    if (own[on - 1] == ':') {
      // (a scheme: any address of it, in any case)
      if (on == sl + 1) {
        size_t k = 0;
        while (k < sl && mb_url_lower(u[k]) == mb_url_lower(own[k])) k++;
        if (k == sl) return 0;
      }
    } else {
      // (an origin: an http(s) address of its host as mb_url_host has it, http or https, any user, port, case or
      // final dot; one whose host cannot be told apart from it, none)
      char oh[256], uh[256];
      char sc[6] = {0};
      for (size_t i = 0; i < sl && i < 5; i++) sc[i] = mb_url_lower(u[i]);
      int web = (sl == 4 && !strcmp(sc, "http")) || (sl == 5 && !strcmp(sc, "https"));
      if (web && mb_url_host(own, oh, sizeof oh) && (!mb_url_host(u, uh, sizeof uh) || !strcmp(uh, oh))) return 0;
    }
  }
  return 1;
}

// Whether a frame of an unbridged site (NativeView::site bridged=false: an untrusted offline preview) may go to `u`
// beside the site's own pages, which its host checks itself: about:blank and about:srcdoc (then nothing, or a query
// or fragment: never "about:blank2", "about:blank/x", "about:settings" nor "about:"), and blob: with something after
// it (a blob the page made: "blob:null/<uuid>", "blob:<origin>/<uuid>"), in any ASCII case; never any other scheme
// (http(s):, file:, data:, javascript:, ws(s):, mailto:, ...: nothing that leaves the device or reads its files), nor
// an address with a control character (below U+0020, or U+007F) anywhere in it.
static inline int mb_site_unbridged_local_url(const char *u) {
  if (!u || !*u) return 0;
  for (const char *p = u; *p; p++)
    if ((unsigned char)*p < 0x20 || (unsigned char)*p == 0x7f) return 0;
  static const char *const local[] = {"about:blank", "about:srcdoc"};
  for (size_t i = 0; i < sizeof local / sizeof *local; i++) {
    size_t n = strlen(local[i]), k = 0;
    while (k < n && mb_url_lower(u[k]) == local[i][k]) k++;
    if (k == n && (u[n] == 0 || u[n] == '?' || u[n] == '#')) return 1;
  }
  size_t k = 0;
  while (k < 5 && mb_url_lower(u[k]) == "blob:"[k]) k++;
  return k == 5 && u[5] != 0;
}

// Parse a browser media capture permission answer (view_tell 10: "<ask>:1" or "<ask>:0", positive 32-bit decimal
// ask id). Returns 1 with *ask > 0 and *grant in {0, 1}, else 0 (strict: no leading zero, sign, space or trailing).
static inline int mb_browser_media_answer_parse(const char *s, int *ask, int *grant) {
  if (ask) *ask = 0;
  if (grant) *grant = 0;
  if (!s || *s < '1' || *s > '9') return 0;
  unsigned long long n = 0;
  const char *p = s;
  while (*p >= '0' && *p <= '9') {
    n = n * 10 + (unsigned long long)(*p - '0');
    if (n > 0x7FFFFFFFull) return 0;
    p++;
  }
  if (*p != ':' || (p[1] != '0' && p[1] != '1') || p[2] != '\0') return 0;
  if (ask) *ask = (int)n;
  if (grant) *grant = p[1] == '1';
  return 1;
}

#endif
