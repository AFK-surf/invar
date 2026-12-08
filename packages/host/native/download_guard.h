// A download a web view's page sets off (a link with `download`, a response the view cannot show or one sent as an
// attachment, a `blob:` or `data:` address, a redirect to any of them): never written anywhere by any host, each
// cancelled as the system's web view says it begins; told to the app (a browser's `download`, ui's
// NativeView::browser) only where it asked, and only for an http(s) address, with the name its server or its address
// suggests made safe to show (mb_download_name_clean). C, as Apple's, Linux's and Windows' hosts read it; Android's
// DownloadNames.java and ui's native.pion (browser_download_name, checked again there) have the same rules. Needs
// url_parts.h included before it.
#ifndef MB_DOWNLOAD_GUARD_H
#define MB_DOWNLOAD_GUARD_H
#include <stddef.h>
#include <string.h>

// The longest name told, in bytes of UTF-8 (a file system's usual limit).
#define MB_DOWNLOAD_NAME_MAX 255

// Whether the address `u` may be told to the app as a download's: `http://` or `https://` (any case) with a host,
// no user or password before an `@` in it, and no control character, space or backslash anywhere in it (ui's
// browser_url_allowed, the same rule). `blob:`, `data:`, `file:`, `javascript:` and the rest never are.
static inline int mb_download_url_ok(const char *u) {
  if (!u) return 0;
  for (const unsigned char *p = (const unsigned char *)u; *p; p++)
    if (*p <= 0x20 || *p == 0x7F || *p == '\\') return 0;
  const char *a = NULL;
  size_t n = mb_url_authority(u, &a);
  if (!n) return 0;
  // (mb_url_authority skips a user before its last @: none may be there at all)
  const char *sep = strstr(u, "://");
  if (!sep || a != sep + 3) return 0;
  char host[256];
  return mb_url_host(u, host, sizeof host) > 0;
}

// Whether a response's Content-Disposition `cd` (NULL: none) sends it as an attachment (its type, before any `;`, its
// spaces let go, "attachment" in any case), as WebKit's ResourceResponse::isAttachment reads it: a web view's own
// default downloads one, whatever its type.
static inline int mb_download_is_attachment(const char *cd) {
  if (!cd) return 0;
  while (*cd == ' ' || *cd == '\t') cd++;
  size_t n = strcspn(cd, ";");
  while (n > 0 && (cd[n - 1] == ' ' || cd[n - 1] == '\t')) n--;
  static const char want[] = "attachment";
  if (n != sizeof want - 1) return 0;
  for (size_t i = 0; i < n; i++)
    if (mb_url_lower(cd[i]) != want[i]) return 0;
  return 1;
}

// The next code point of the UTF-8 `s` (`n` bytes) and its length in `*len`; -1 (one byte long) where it is no well
// formed UTF-8 (an overlong form, a surrogate, past U+10FFFF, cut short).
static inline long mb_dl_utf8(const unsigned char *s, size_t n, size_t *len) {
  *len = 1;
  if (!n) return -1;
  unsigned c = s[0];
  if (c < 0x80) return (long)c;
  size_t k = c >= 0xF0 && c <= 0xF4 ? 4 : c >= 0xE0 ? (c <= 0xEF ? 3 : 0) : c >= 0xC2 ? 2 : 0;
  if (!k || k > n) return -1;
  unsigned long cp = c & (k == 2 ? 0x1F : k == 3 ? 0x0F : 0x07);
  for (size_t i = 1; i < k; i++) {
    if ((s[i] & 0xC0) != 0x80) return -1;
    cp = cp << 6 | (s[i] & 0x3F);
  }
  if ((k == 3 && cp < 0x800) || (k == 4 && (cp < 0x10000 || cp > 0x10FFFF)) || (cp >= 0xD800 && cp <= 0xDFFF))
    return -1;
  *len = k;
  return (long)cp;
}

// Whether the code point `c` is left out of a name: a control character (C0, DEL, C1), a path's separator (`/`,
// `\`), a character Windows refuses in a name (`:` `*` `?` `"` `<` `>` `|`), or one that turns text's direction
// round or hides in it (U+061C, U+200B-U+200F, U+202A-U+202E, U+2060-U+2069, U+FEFF), which would make "gpj.exe"
// look like "exe.jpg".
static inline int mb_dl_dropped(long c) {
  if (c < 0x20 || (c >= 0x7F && c <= 0x9F)) return 1;
  switch (c) {
  case '/': case '\\': case ':': case '*': case '?': case '"': case '<': case '>': case '|': case 0x061C: case 0xFEFF:
    return 1;
  default:
    break;
  }
  return (c >= 0x200B && c <= 0x200F) || (c >= 0x202A && c <= 0x202E) || (c >= 0x2060 && c <= 0x2069);
}

// The name `in` (UTF-8, a server's suggested name, a path's last part or a whole path) made safe to show, in `out`
// (`cap` bytes with its NUL, at least 1): its last part after any `/` or `\`, every character mb_dl_dropped leaves
// out (and any byte that is no well formed UTF-8) left out, the dots and spaces at either end let go (no hidden name,
// no `..`, none Windows would cut), at most MB_DOWNLOAD_NAME_MAX bytes (cut at a character, then its end's dots and
// spaces let go again); "" where nothing is left. Its length.
static inline size_t mb_download_name_clean(const char *in, char *out, size_t cap) {
  if (!out || !cap) return 0;
  out[0] = 0;
  if (!in) return 0;
  const char *base = in;
  for (const char *p = in; *p; p++)
    if (*p == '/' || *p == '\\') base = p + 1;
  size_t lim = cap - 1 < MB_DOWNLOAD_NAME_MAX ? cap - 1 : MB_DOWNLOAD_NAME_MAX;
  const unsigned char *s = (const unsigned char *)base;
  size_t n = strlen(base), at = 0, o = 0;
  while (at < n) {
    size_t len = 1;
    long c = mb_dl_utf8(s + at, n - at, &len);
    if (c >= 0 && !mb_dl_dropped(c) && !(o == 0 && (c == '.' || c == ' '))) {
      if (o + len > lim) break;
      memcpy(out + o, s + at, len);
      o += len;
    }
    at += len;
  }
  while (o > 0 && (out[o - 1] == '.' || out[o - 1] == ' ')) o--;
  out[o] = 0;
  return o;
}

// The name the address `u` suggests for a download (its path's last part, its %XX decoded, before any `?` or `#`),
// made safe as mb_download_name_clean makes it, in `out` (`cap` bytes with its NUL); "" where it has none. Its length.
static inline size_t mb_download_name_from_url(const char *u, char *out, size_t cap) {
  if (!out || !cap) return 0;
  out[0] = 0;
  const char *a = NULL;
  size_t an = u ? mb_url_authority(u, &a) : 0;
  if (!an) return 0;
  const char *path = a + an;
  size_t pn = strcspn(path, "?#");
  // (its last part: after the path's last `/`, its %2F and %5C taken as theirs once decoded)
  char raw[4 * MB_DOWNLOAD_NAME_MAX + 1];
  size_t r = 0;
  for (size_t i = 0; i < pn; i++) {
    char c = path[i];
    if (c == '%' && i + 2 < pn && mb_url_hex(path[i + 1]) >= 0 && mb_url_hex(path[i + 2]) >= 0) {
      c = (char)(mb_url_hex(path[i + 1]) << 4 | mb_url_hex(path[i + 2]));
      i += 2;
    }
    if (c == '/' || c == '\\') {
      r = 0;
      continue;
    }
    // (a NUL left out; a part longer than is ever kept, its rest too)
    if (c != 0 && r + 1 < sizeof raw) raw[r++] = c;
  }
  raw[r] = 0;
  return mb_download_name_clean(raw, out, cap);
}

#endif
