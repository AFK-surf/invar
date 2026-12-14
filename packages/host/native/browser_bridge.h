// A browser's opt-in bridge (@hostapi.view_open kind 5, ui's NativeView::browser `preload` / `said`), read as every host
// reads it (C: Linux's and Windows' through browser_settings.h, Apple's directly; Android's BrowserSettings.java and
// the Tester's fake host the same rules):
// - `preload_b64`: the preload script's UTF-8 in standard, padded base64 (RFC 4648 §4: `A-Z a-z 0-9 + /`, `=` only as
//   the last one or two of a length that is a multiple of 4, the bits a final `=` leaves over all zero), at most
//   MB_BROWSER_PRELOAD_MAX bytes decoded, valid UTF-8 (no overlong form, surrogate or code point past U+10FFFF) and no
//   NUL byte in it. Anything else refuses the view (mb_browser_preload_decode). Base64 is printable ASCII alone, so
//   the settings it rides in stay free of control characters (url_parts.h's mb_text_has_control) whatever the script
//   holds (line breaks, tabs, quotes, any character).
// - the origin a page's message is told with (mb_browser_origin, Apple's: its frame's security origin read again as an
//   address), never what the page says of itself.
// No dependency: Apple's host includes it alone.
#ifndef MB_BROWSER_BRIDGE_H
#define MB_BROWSER_BRIDGE_H
#include <stdlib.h>
#include <string.h>

#define MB_BROWSER_PRELOAD_MAX (256 * 1024)

static inline int mb_b64_digit(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return c - 'A';
  if (c >= 'a' && c <= 'z') return c - 'a' + 26;
  if (c >= '0' && c <= '9') return c - '0' + 52;
  if (c == '+') return 62;
  if (c == '/') return 63;
  return -1;
}

// Whether the `n` bytes at `s` are valid UTF-8 with no NUL byte: 1, else 0.
static inline int mb_utf8_ok_no_nul(const unsigned char *s, size_t n) {
  size_t i = 0;
  while (i < n) {
    unsigned c = s[i];
    if (c == 0) return 0;
    if (c < 0x80) {
      i++;
      continue;
    }
    size_t more;
    unsigned cp, min;
    if (c >= 0xC2 && c <= 0xDF) more = 1, cp = c & 0x1F, min = 0x80;
    else if (c >= 0xE0 && c <= 0xEF) more = 2, cp = c & 0x0F, min = 0x800;
    else if (c >= 0xF0 && c <= 0xF4) more = 3, cp = c & 0x07, min = 0x10000;
    else return 0;
    if (n - i <= more) return 0;
    for (size_t k = 1; k <= more; k++) {
      unsigned d = s[i + k];
      if ((d & 0xC0) != 0x80) return 0;
      cp = (cp << 6) | (d & 0x3F);
    }
    if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
    i += more + 1;
  }
  return 1;
}

// `b64` (NUL-terminated) decoded as `preload_b64` is read (above): 1 with its bytes in `*out` (its own, malloc'd, a NUL
// after them, `*len` of them; the caller frees it), or 0 where it is refused (`*out` NULL, `*len` 0). An empty one
// decodes to an empty script (`*out` "": nothing to run).
static inline int mb_browser_preload_decode(const char *b64, char **out, size_t *len) {
  *out = NULL;
  *len = 0;
  if (!b64) return 0;
  size_t n = strlen(b64);
  if (n % 4 != 0 || n / 4 * 3 > (size_t)MB_BROWSER_PRELOAD_MAX + 2) return 0;
  size_t pad = 0;
  if (n >= 1 && b64[n - 1] == '=') pad++;
  if (n >= 2 && b64[n - 2] == '=') pad++;
  size_t total = n / 4 * 3 - pad;
  if (total > MB_BROWSER_PRELOAD_MAX) return 0;
  unsigned char *b = (unsigned char *)malloc(total + 1);
  if (!b) return 0;
  size_t w = 0;
  for (size_t i = 0; i < n; i += 4) {
    int last = i + 4 == n;
    int d[4];
    for (int k = 0; k < 4; k++) {
      unsigned char c = (unsigned char)b64[i + k];
      // ('=' only where it is padding: the last one or two of the last group)
      if (c == '=' && last && (size_t)k >= 4 - pad) {
        d[k] = 0;
        continue;
      }
      d[k] = mb_b64_digit(c);
      if (d[k] < 0) {
        free(b);
        return 0;
      }
    }
    unsigned v = (unsigned)d[0] << 18 | (unsigned)d[1] << 12 | (unsigned)d[2] << 6 | (unsigned)d[3];
    // (the bits padding leaves over all zero: one way alone to write each script)
    if (last && pad == 1 && (d[2] & 3)) {
      free(b);
      return 0;
    }
    if (last && pad == 2 && (d[1] & 15)) {
      free(b);
      return 0;
    }
    size_t take = last ? 3 - pad : 3;
    if (take >= 1) b[w++] = (unsigned char)(v >> 16);
    if (take >= 2) b[w++] = (unsigned char)(v >> 8);
    if (take >= 3) b[w++] = (unsigned char)v;
  }
  b[w] = 0;
  if (!mb_utf8_ok_no_nul(b, w)) {
    free(b);
    return 0;
  }
  *out = (char *)b;
  *len = w;
  return 1;
}

// The origin of the address `u` a frame's document is at (as its web view says it, never as its page says it) in
// `out` (`cap` bytes with its NUL): "scheme://host" or "scheme://host:port" for an http(s) one (scheme and host in
// lower case, a user and password let go, port 80 for http and 443 for https left out, an IPv6 host in its
// brackets), "null" for any other (about:, data:, blob:, a malformed one) or where it does not fit. ui's
// browser_said_origin reads it again.
static inline const char *mb_browser_origin(const char *u, char *out, size_t cap) {
  if (cap < 5) {
    if (cap) out[0] = 0;
    return out;
  }
  memcpy(out, "null", 5);
  if (!u) return out;
  const char *scheme;
  size_t sl;
  if ((u[0] | 0x20) == 'h' && (u[1] | 0x20) == 't' && (u[2] | 0x20) == 't' && (u[3] | 0x20) == 'p' && u[4] == ':')
    scheme = "http", sl = 4;
  else if ((u[0] | 0x20) == 'h' && (u[1] | 0x20) == 't' && (u[2] | 0x20) == 't' && (u[3] | 0x20) == 'p' &&
           (u[4] | 0x20) == 's' && u[5] == ':')
    scheme = "https", sl = 5;
  else
    return out;
  if (u[sl + 1] != '/' || u[sl + 2] != '/') return out;
  const char *a = u + sl + 3;
  size_t an = strcspn(a, "/?#\\");
  // (a user and password let go: after the last @)
  for (size_t i = an; i > 0; i--)
    if (a[i - 1] == '@') {
      a += i;
      an -= i;
      break;
    }
  size_t hn = an;
  const char *port = NULL;
  if (an && a[0] == '[') {
    const char *rb = (const char *)memchr(a, ']', an);
    if (!rb) return out;
    hn = (size_t)(rb - a) + 1;
    if (hn < an) {
      if (a[hn] != ':') return out;
      port = a + hn + 1;
    }
  } else {
    const char *colon = (const char *)memchr(a, ':', an);
    if (colon) hn = (size_t)(colon - a), port = colon + 1;
  }
  if (hn == 0) return out;
  size_t pn = port ? (size_t)(a + an - port) : 0;
  long pv = -1;
  if (port && pn) {
    if (pn > 5) return out;
    pv = 0;
    for (size_t i = 0; i < pn; i++) {
      if (port[i] < '0' || port[i] > '9') return out;
      pv = pv * 10 + (port[i] - '0');
    }
    if (pv < 1 || pv > 65535) return out;
    if ((sl == 4 && pv == 80) || (sl == 5 && pv == 443)) pv = -1;
  }
  char tmp[16];
  size_t tn = 0;
  if (pv > 0) {
    char d[8];
    int k = 0;
    for (long x = pv; x; x /= 10) d[k++] = (char)('0' + x % 10);
    tmp[tn++] = ':';
    while (k) tmp[tn++] = d[--k];
  }
  if (sl + 3 + hn + tn + 1 > cap) return out;
  size_t w = 0;
  memcpy(out, scheme, sl), w = sl;
  memcpy(out + w, "://", 3), w += 3;
  for (size_t i = 0; i < hn; i++) {
    char c = a[i];
    int bracket = a[0] == '[' && (c == '[' || c == ']' || c == ':');
    // (a host's own characters alone, ASCII as a web view says it (an international name its punycode): anything
    // else, none)
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '.' ||
          c == '_' || bracket)) {
      memcpy(out, "null", 5);
      return out;
    }
    out[w++] = c >= 'A' && c <= 'Z' ? (char)(c - 'A' + 'a') : c;
  }
  memcpy(out + w, tmp, tn), w += tn;
  out[w] = 0;
  return out;
}

// A browser's first navigation held back till the scripts it asked to run at each document's start are in its web
// view (Windows: AddScriptToExecuteOnDocumentCreated completes later): `pending` scripts asked for and not answered,
// one of them refused (`failed`), its web view made and ready to go (`armed`), its first navigation decided (`fired`).
// mb_bridge_gate_add as each is asked for, mb_bridge_gate_done as each is answered, mb_bridge_gate_arm once the web
// view is ready: each says what is to be done now, once (MB_GATE_GO: navigate; MB_GATE_FAIL: no page, an error said;
// MB_GATE_WAIT: nothing yet), never both nor either twice.
typedef struct {
  int pending, failed, armed, fired;
} mb_bridge_gate;

enum { MB_GATE_WAIT = 0, MB_GATE_GO = 1, MB_GATE_FAIL = 2 };

static inline int mb_bridge_gate_step(mb_bridge_gate *g) {
  if (g->fired || !g->armed) return MB_GATE_WAIT;
  if (g->failed) {
    g->fired = 1;
    return MB_GATE_FAIL;
  }
  if (g->pending > 0) return MB_GATE_WAIT;
  g->fired = 1;
  return MB_GATE_GO;
}

static inline void mb_bridge_gate_add(mb_bridge_gate *g) {
  if (!g->fired) g->pending++;
}

static inline int mb_bridge_gate_done(mb_bridge_gate *g, int ok) {
  if (g->pending > 0) g->pending--;
  if (!ok) g->failed = 1;
  return mb_bridge_gate_step(g);
}

static inline int mb_bridge_gate_arm(mb_bridge_gate *g) {
  g->armed = 1;
  return mb_bridge_gate_step(g);
}

// Something else its bridge needs refused (a handler that could not be added): no first navigation, as a script
// refused.
static inline int mb_bridge_gate_fail(mb_bridge_gate *g) {
  g->failed = 1;
  return mb_bridge_gate_step(g);
}

#endif
