// The clipboard's HTML on Windows ("HTML Format", CF_HTML): where the fragment copied is in it. A header of lines
// ("StartFragment:0000000123") says byte offsets from the block's start, then comes the page, in UTF-8. Another program
// wrote it: what it says is held to the block before a byte is read there.
//
// The parser is free of the SDK (win_cf_html_test.c runs it anywhere); the blocks themselves are below it.
#ifndef MB_WIN_CF_HTML_H
#define MB_WIN_CF_HTML_H

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The offset a header's value says: digits alone (spaces round them let be); 0 where it says none, a negative one or
// one past `most`.
static inline int mb_cf_html_offset(const char *s, size_t n, size_t most, size_t *out) {
  size_t i = 0, v = 0, digits = 0;
  while (i < n && s[i] == ' ') i++;
  for (; i < n && s[i] >= '0' && s[i] <= '9'; i++, digits++) {
    size_t d = (size_t)(s[i] - '0');
    if (d > most || v > (most - d) / 10) return 0;
    v = v * 10 + d;
  }
  while (i < n && s[i] == ' ') i++;
  if (!digits || i != n) return 0;
  *out = v;
  return 1;
}

// The fragment of the block `s` of `n` bytes, [*from, *to): 1, or 0 with none to read: an offset missing, not a
// number, negative, past the block's words (they end at its first NUL, however large the block), before the header's
// end, the two the wrong way round or with nothing between, or one within a character.
static inline int mb_cf_html_fragment(const char *s, size_t n, size_t *from, size_t *to) {
  const char *nul = n ? (const char *)memchr(s, 0, n) : NULL;
  if (nul) n = (size_t)(nul - s);
  size_t a = 0, b = 0, at = 0;
  int has_a = 0, has_b = 0;
  // the header's lines: a name of letters and a colon; what is none is the page
  while (at < n) {
    size_t end = at, colon;
    while (end < n && s[end] != '\r' && s[end] != '\n') end++;
    for (colon = at; colon < end && ((s[colon] >= 'A' && s[colon] <= 'Z') || (s[colon] >= 'a' && s[colon] <= 'z')); colon++) {}
    if (colon == at || colon == end || s[colon] != ':') break;
    size_t name = colon - at;
    const char *value = s + colon + 1;
    if (name == 13 && !memcmp(s + at, "StartFragment", 13)) {
      if (has_a || !mb_cf_html_offset(value, end - colon - 1, n, &a)) return 0;
      has_a = 1;
    } else if (name == 11 && !memcmp(s + at, "EndFragment", 11)) {
      if (has_b || !mb_cf_html_offset(value, end - colon - 1, n, &b)) return 0;
      has_b = 1;
    }
    at = end;
    if (at < n && s[at] == '\r') at++;
    if (at < n && s[at] == '\n') at++;
  }
  // (neither is past n: mb_cf_html_offset)
  if (!has_a || !has_b || a < at || b <= a) return 0;
  // (a byte 10xxxxxx goes on a character begun before it)
  if (((unsigned char)s[a] & 0xC0) == 0x80 || (b < n && ((unsigned char)s[b] & 0xC0) == 0x80)) return 0;
  *from = a;
  *to = b;
  return 1;
}

#if defined(_WIN32) && defined(_WINUSER_)
// `html` (UTF-8, a fragment) as a block of "HTML Format", NULL without memory: a header of byte offsets, then the
// fragment between its marks in a page of its own, as browsers put what is copied of a page.
static inline HGLOBAL win_cf_html_block(const char *html) {
  static const char pre[] = "<html><head><meta charset=\"utf-8\"></head><body>\r\n<!--StartFragment-->";
  static const char post[] = "<!--EndFragment-->\r\n</body></html>";
  static const char head[] = "Version:0.9\r\nStartHTML:%010d\r\nEndHTML:%010d\r\nStartFragment:%010d\r\nEndFragment:%010d\r\n";
  // (the header as long whatever its numbers: ten digits each)
  int head_len = (int)strlen(head) - 4 * (int)strlen("%010d") + 4 * 10;
  int frag_from = head_len + (int)(sizeof pre - 1);
  int frag_to = frag_from + (int)strlen(html);
  int end = frag_to + (int)(sizeof post - 1);
  HGLOBAL h = GlobalAlloc(GMEM_MOVEABLE, (size_t)end + 1);
  char *p = h ? (char *)GlobalLock(h) : NULL;
  if (!p) {
    if (h) GlobalFree(h);
    return NULL;
  }
  snprintf(p, (size_t)head_len + 1, head, head_len, end, frag_from, frag_to);
  memcpy(p + head_len, pre, sizeof pre - 1);
  memcpy(p + frag_from, html, (size_t)(frag_to - frag_from));
  memcpy(p + frag_to, post, sizeof post - 1);
  p[end] = 0;
  GlobalUnlock(h);
  return h;
}

// The fragment of a block of "HTML Format" as it is there, `*len` UTF-16 units the caller frees; NULL none: a block
// over `most` bytes, offsets that do not hold, or no UTF-8.
static inline WCHAR *win_cf_html_read(HANDLE h, size_t most, int *len) {
  const char *b = h ? (const char *)GlobalLock(h) : NULL;
  WCHAR *out = NULL;
  *len = 0;
  if (!b) return NULL;
  size_t n = GlobalSize(h), from = 0, to = 0;
  if (n <= most && mb_cf_html_fragment(b, n, &from, &to)) {
    int bytes = (int)(to - from), w = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, b + from, bytes, NULL, 0);
    if (w > 0 && (out = (WCHAR *)malloc((size_t)w * sizeof(WCHAR))) != NULL)
      *len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, b + from, bytes, out, w);
  }
  GlobalUnlock(h);
  return out;
}
#endif

#endif
