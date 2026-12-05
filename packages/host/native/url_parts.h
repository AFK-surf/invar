// The parts of an address a host looks at without keeping the rest (C, as each host's own code reads it: Apple's,
// Linux's, Windows'; Android's NativeViews.Browser and Host have the same in Java; ui's native.pion the same in Pion):
// - the host of an http(s) address as a browser's leave_zones match it (mb_url_host, mb_url_in_zone: ui's
//   browser_url_host and browser_in_zones);
// - what a log says of an address handed to the system (mb_url_said): its scheme and host alone, never its path, query
//   or fragment (an OAuth code, a token, a share link's key may be in any of them) nor a user or password before an @.
#ifndef MB_URL_PARTS_H
#define MB_URL_PARTS_H
#include <stddef.h>
#include <string.h>

static inline char mb_url_lower(char c) { return c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c; }

// The authority of `u` (between its "://" and its path, query or fragment) after any user and password (its last @):
// its start and its length; 0 where `u` has no "://" (`mailto:`, `tel:`) or none after it.
static inline size_t mb_url_authority(const char *u, const char **from) {
  const char *sep = u ? strstr(u, "://") : NULL;
  if (!sep) return 0;
  // (a scheme before it: letters, digits, + - . alone)
  for (const char *p = u; p < sep; p++) {
    char c = mb_url_lower(*p);
    if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) return 0;
  }
  if (sep == u) return 0;
  const char *a = sep + 3;
  size_t n = strcspn(a, "/?#\\");
  for (size_t i = 0; i < n; i++)
    if (a[i] == '@') n -= i + 1, a += i + 1, i = (size_t)-1;
  *from = a;
  return n;
}

// The host of the http(s) address `u` in `out` (at most `cap` bytes with its NUL): lower case, an IPv6 address
// without its brackets, no port, no final dot; its length, 0 where `u` is no http(s) address with a host (or it does
// not fit).
static inline size_t mb_url_host(const char *u, char *out, size_t cap) {
  if (!u || cap == 0) return 0;
  out[0] = 0;
  size_t sl = 0;
  while (u[sl] && u[sl] != ':') sl++;
  char s[6] = {0};
  if (sl != 4 && sl != 5) return 0;
  for (size_t i = 0; i < sl; i++) s[i] = mb_url_lower(u[i]);
  if (strcmp(s, "http") && strcmp(s, "https")) return 0;
  const char *a = NULL;
  size_t n = mb_url_authority(u, &a);
  if (!n) return 0;
  size_t hs = 0, hn = n;
  if (a[0] == '[') {
    const char *close = (const char *)memchr(a, ']', n);
    if (!close || close == a + 1) return 0;
    hs = 1;
    hn = (size_t)(close - a) - 1;
  } else {
    const char *colon = (const char *)memchr(a, ':', n);
    if (colon) hn = (size_t)(colon - a);
  }
  while (hn > 0 && a[hs + hn - 1] == '.') hn--;
  if (hn == 0 || hn + 1 > cap) return 0;
  for (size_t i = 0; i < hn; i++) out[i] = mb_url_lower(a[hs + i]);
  out[hn] = 0;
  return hn;
}

// Whether `host` (mb_url_host's) is in `zone` (ui's browser_zone: lower case, no brackets, no final dot; matched as
// such here too): the zone itself, or a name under it (a.app.example under app.example); an IP address only itself.
static inline int mb_url_in_zone(const char *host, const char *zone) {
  if (!host || !zone || !*host) return 0;
  char z[256];
  size_t zn = 0;
  const char *zp = zone;
  size_t zl = strlen(zone);
  if (zl >= 2 && zone[0] == '[' && zone[zl - 1] == ']') zp = zone + 1, zl -= 2;
  while (zl > 0 && zp[zl - 1] == '.') zl--;
  if (zl == 0 || zl >= sizeof z) return 0;
  for (; zn < zl; zn++) z[zn] = mb_url_lower(zp[zn]);
  z[zn] = 0;
  size_t hn = strlen(host);
  if (hn == zn && !memcmp(host, z, zn)) return 1;
  // (an IP address: digits and dots, or a colon in it)
  int ip = 1;
  for (size_t i = 0; i < hn; i++) {
    if (host[i] == ':') break;
    if (!((host[i] >= '0' && host[i] <= '9') || host[i] == '.')) ip = 0;
  }
  if (ip) return 0;
  return hn > zn + 1 && host[hn - zn - 1] == '.' && !memcmp(host + hn - zn, z, zn);
}

// Whether the http(s) address `u` is in one of the `n` zones.
static inline int mb_url_in_zones(const char *u, const char *const *zones, int n) {
  if (n <= 0) return 0;
  char host[256];
  if (!mb_url_host(u, host, sizeof host)) return 0;
  for (int i = 0; i < n; i++)
    if (mb_url_in_zone(host, zones[i])) return 1;
  return 0;
}

// What a log says of the address `u` (handed to the system, a browser's login page) in `out` (`cap` bytes with its
// NUL): "scheme://host[:port]" for one with an authority, "scheme:" for any other ("mailto:", "tel:", an app's), "-"
// where it has no scheme; lower case scheme, nothing past its authority, no user or password.
static inline const char *mb_url_said(const char *u, char *out, size_t cap) {
  if (!out || cap < 2) return "";
  size_t sl = 0;
  if (u)
    while (u[sl] && u[sl] != ':' && sl < 32) {
      char c = mb_url_lower(u[sl]);
      if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')) break;
      sl++;
    }
  if (!u || sl == 0 || u[sl] != ':' || sl + 2 > cap) {
    out[0] = '-', out[1] = 0;
    return out;
  }
  size_t o = 0;
  for (size_t i = 0; i < sl; i++) out[o++] = mb_url_lower(u[i]);
  out[o++] = ':';
  const char *a = NULL;
  size_t n = mb_url_authority(u, &a);
  if (n && o + 2 + n < cap) {
    out[o++] = '/', out[o++] = '/';
    for (size_t i = 0; i < n; i++) out[o++] = mb_url_lower(a[i]);
  }
  out[o] = 0;
  return out;
}

#endif
