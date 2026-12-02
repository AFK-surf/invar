// Shared zero-moonbit.h UTF-8 sanitization and reply-sink copy helpers for native host bridges.
// Fast path: valid UTF-8 is copied verbatim with a trailing NUL.
// Fallback path: invalid UTF-8 sequences (lone continuations, overlongs, UTF-16 surrogates, > U+10FFFF,
// truncated tails) are replaced with U+FFFD (0xEF 0xBF 0xBD), matching legacy `post_string` 1:1.
#ifndef INVAR_UTF8_SANITIZE_H
#define INVAR_UTF8_SANITIZE_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static inline char *invar_utf8_sanitize_dup(const char *p, size_t len) {
  const uint8_t *b = (const uint8_t *)p;
  if (!b) len = 0;
  int valid = 1;
  for (size_t i = 0; i < len;) {
    uint8_t c = b[i];
    if (c < 0x80) {
      i += 1;
    } else if (c >= 0xc2 && c < 0xe0 && i + 1 < len && (b[i + 1] & 0xc0) == 0x80) {
      i += 2;
    } else if (c >= 0xe0 && c < 0xf0 && i + 2 < len && (b[i + 1] & 0xc0) == 0x80 && (b[i + 2] & 0xc0) == 0x80) {
      uint32_t cp = ((uint32_t)(c & 15) << 12) | ((uint32_t)(b[i + 1] & 63) << 6) | (uint32_t)(b[i + 2] & 63);
      if (cp < 0x800 || (cp >= 0xd800 && cp < 0xe000)) {
        valid = 0;
        break;
      }
      i += 3;
    } else if (c >= 0xf0 && c < 0xf5 && i + 3 < len && (b[i + 1] & 0xc0) == 0x80 && (b[i + 2] & 0xc0) == 0x80 &&
               (b[i + 3] & 0xc0) == 0x80) {
      uint32_t cp = ((uint32_t)(c & 7) << 18) | ((uint32_t)(b[i + 1] & 63) << 12) |
                    ((uint32_t)(b[i + 2] & 63) << 6) | (uint32_t)(b[i + 3] & 63);
      if (cp < 0x10000 || cp > 0x10ffff) {
        valid = 0;
        break;
      }
      i += 4;
    } else {
      valid = 0;
      break;
    }
  }
  if (valid) {
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    if (len) memcpy(out, b, len);
    out[len] = '\0';
    return out;
  }
  if (len > (SIZE_MAX - 1) / 3) return NULL;
  char *out = (char *)malloc(len * 3 + 1);
  if (!out) return NULL;
  size_t o = 0;
  for (size_t i = 0; i < len;) {
    uint8_t c = b[i];
    if (c < 0x80) {
      out[o++] = (char)c;
      i += 1;
    } else if (c >= 0xc2 && c < 0xe0 && i + 1 < len && (b[i + 1] & 0xc0) == 0x80) {
      out[o++] = (char)c;
      out[o++] = (char)b[i + 1];
      i += 2;
    } else if (c >= 0xe0 && c < 0xf0 && i + 2 < len && (b[i + 1] & 0xc0) == 0x80 && (b[i + 2] & 0xc0) == 0x80) {
      uint32_t cp = ((uint32_t)(c & 15) << 12) | ((uint32_t)(b[i + 1] & 63) << 6) | (uint32_t)(b[i + 2] & 63);
      if (cp < 0x800 || (cp >= 0xd800 && cp < 0xe000)) {
        out[o++] = (char)0xef;
        out[o++] = (char)0xbf;
        out[o++] = (char)0xbd;
      } else {
        out[o++] = (char)c;
        out[o++] = (char)b[i + 1];
        out[o++] = (char)b[i + 2];
      }
      i += 3;
    } else if (c >= 0xf0 && c < 0xf5 && i + 3 < len && (b[i + 1] & 0xc0) == 0x80 && (b[i + 2] & 0xc0) == 0x80 &&
               (b[i + 3] & 0xc0) == 0x80) {
      uint32_t cp = ((uint32_t)(c & 7) << 18) | ((uint32_t)(b[i + 1] & 63) << 12) |
                    ((uint32_t)(b[i + 2] & 63) << 6) | (uint32_t)(b[i + 3] & 63);
      if (cp < 0x10000 || cp > 0x10ffff) {
        out[o++] = (char)0xef;
        out[o++] = (char)0xbf;
        out[o++] = (char)0xbd;
      } else {
        out[o++] = (char)c;
        out[o++] = (char)b[i + 1];
        out[o++] = (char)b[i + 2];
        out[o++] = (char)b[i + 3];
      }
      i += 4;
    } else {
      out[o++] = (char)0xef;
      out[o++] = (char)0xbf;
      out[o++] = (char)0xbd;
      i += 1;
    }
  }
  out[o] = '\0';
  return out;
}

static inline void invar_utf8_sink_copy(void *ctx, const char *utf8, size_t len) {
  char **slot = (char **)ctx;
  if (!slot) return;
  free(*slot);
  *slot = NULL;
  if (!utf8 || len == 0) {
    char *empty = (char *)malloc(1);
    if (empty) empty[0] = '\0';
    *slot = empty;
    return;
  }
  *slot = invar_utf8_sanitize_dup(utf8, len);
}

#endif
