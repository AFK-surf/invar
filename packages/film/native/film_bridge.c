// Thin C bridge between Pion UTF-8 strings/Arrays and native film backends (mbf_*).
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#include <process.h>
#include <wchar.h>
#else
#include <dirent.h>
#include <pthread.h>
#include <unistd.h>
#endif

#include "film_bridge.h"

typedef uint16_t *moonbit_string_t;

extern moonbit_string_t pion_mb_str_from_utf8(const char *utf8, int64_t byte_len);
extern void moonbit_decref(void *p);

extern int32_t mbf_supported(void);
extern void mbf_set_view(double w, double h, double scale);
extern void mbf_text_scale(double scale);
extern void mbf_dirty(double x, double y, double w, double h);
extern double mbf_now_ms(void);
extern void mbf_spin(double ms);
extern int32_t mbf_open(moonbit_string_t path, int32_t w, int32_t h, int32_t fps);
extern int32_t mbf_draw(const float *inst, int32_t count, double r, double g, double b);
extern int32_t mbf_put(int32_t k);
extern int32_t mbf_close(int32_t frames);
extern int32_t mbf_cancel(void);
extern int32_t mbf_finish(int32_t publish);
extern int32_t mbf_snapshot(moonbit_string_t path);
extern int32_t mbf_snapshot_transparent(moonbit_string_t path);
extern int32_t mbf_snapshot_drawn(moonbit_string_t path);
extern int32_t mbf_snapshot_inst(const float *inst, int32_t count, double r, double g, double b, int32_t transparent,
                                 int32_t async_write, moonbit_string_t path);
extern int32_t mbf_read_rgba_inst(const float *inst, int32_t count, double r, double g, double b, int32_t transparent,
                                  uint8_t *out, int32_t out_len);
extern int32_t mbf_flush_snapshots(void);
extern void mbf_say(moonbit_string_t s);

int32_t pion_film_supported(void) {
  return mbf_supported();
}

void pion_film_set_view(double w, double h, double scale) {
  mbf_text_scale(scale);
  mbf_set_view(w, h, scale);
}

void pion_film_dirty(double x, double y, double w, double h) {
  mbf_dirty(x, y, w, h);
}

double pion_film_now_ms(void) {
  return mbf_now_ms();
}

void pion_film_spin(double ms) {
  mbf_spin(ms);
}

int32_t pion_film_open(const char *path, int64_t path_len, int32_t w, int32_t h, int32_t fps) {
  moonbit_string_t s = pion_mb_str_from_utf8(path, path_len);
  int32_t ok = mbf_open(s, w, h, fps);
  moonbit_decref(s);
  return ok;
}

int32_t pion_film_draw(const float *inst, int32_t count, double r, double g, double b) {
  return mbf_draw(inst, count, r, g, b);
}

int32_t pion_film_put(int32_t k) {
  return mbf_put(k);
}

int32_t pion_film_close(int32_t frames) {
  return mbf_close(frames);
}

int32_t pion_film_cancel(void) {
  return mbf_cancel();
}

int32_t pion_film_finish(int32_t publish) {
  return mbf_finish(publish);
}

int32_t pion_film_snapshot(const char *path, int64_t path_len, int32_t transparent) {
  moonbit_string_t s = pion_mb_str_from_utf8(path, path_len);
  int32_t ok = transparent ? mbf_snapshot_transparent(s) : mbf_snapshot(s);
  moonbit_decref(s);
  return ok;
}

int32_t pion_film_snapshot_drawn(const char *path, int64_t path_len) {
  moonbit_string_t s = pion_mb_str_from_utf8(path, path_len);
  int32_t ok = mbf_snapshot_drawn(s);
  moonbit_decref(s);
  return ok;
}

int32_t pion_film_snapshot_inst(const float *inst, int32_t count, double r, double g, double b, int32_t transparent,
                                int32_t async_write, const char *path, int64_t path_len) {
  moonbit_string_t s = pion_mb_str_from_utf8(path, path_len);
  int32_t ok = mbf_snapshot_inst(inst, count, r, g, b, transparent, async_write, s);
  moonbit_decref(s);
  return ok;
}

int32_t pion_film_read_rgba_inst(const float *inst, int32_t count, double r, double g, double b, int32_t transparent,
                                 uint8_t *out, int32_t out_len) {
  return mbf_read_rgba_inst(inst, count, r, g, b, transparent, out, out_len);
}

int32_t pion_film_flush_snapshots(void) {
  return mbf_flush_snapshots();
}

#ifdef _WIN32
static wchar_t *film_wpath(const char *path, int64_t path_len) {
  if (!path || path_len <= 0 || path_len > INT_MAX) return NULL;
  if (memchr(path, '\0', (size_t)path_len) != NULL) return NULL;
  int wn = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, (int)path_len, NULL, 0);
  if (wn <= 0) return NULL;
  wchar_t *w = (wchar_t *)malloc(((size_t)wn + 1) * sizeof(wchar_t));
  if (!w) return NULL;
  if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, (int)path_len, w, wn) != wn) {
    free(w);
    return NULL;
  }
  w[wn] = L'\0';
  return w;
}
#else
static char *film_cpath(const char *path, int64_t path_len) {
  if (!path || path_len <= 0 || (uint64_t)path_len >= SIZE_MAX) return NULL;
  if (memchr(path, '\0', (size_t)path_len) != NULL) return NULL;
  char *c = (char *)malloc((size_t)path_len + 1);
  if (!c) return NULL;
  memcpy(c, path, (size_t)path_len);
  c[path_len] = '\0';
  return c;
}
#endif

// What a test holds film's PNG writer to (Apple: ImageIO's PNG of the same pixels, apple_render.m); -1 elsewhere.
#ifdef __APPLE__
#include <zlib.h>
extern int mb_png_write_bgra_fast(const uint8_t *px, int w, int h, const char *path);
extern int mb_png_write_bgra_imageio(const uint8_t *px, int w, int h, const char *path);
extern int mb_render_snapshot_reference(const char *path, int transparent);
#endif

// Pixels `bgra` (premultiplied, w × h, rows from the top) written by the fast writer to `fast_path` and by ImageIO to
// `ref_path`: 1 when both were written, 0 when not, -1 off Apple.
int32_t pion_film_png_pair(const uint8_t *bgra, int32_t w, int32_t h, const char *fast_path, int64_t fast_len,
                           const char *ref_path, int64_t ref_len) {
#ifdef __APPLE__
  char *f = film_cpath(fast_path, fast_len), *r = film_cpath(ref_path, ref_len);
  int ok = f && r && mb_png_write_bgra_fast(bgra, w, h, f) && mb_png_write_bgra_imageio(bgra, w, h, r);
  free(f);
  free(r);
  return ok;
#else
  (void)bgra; (void)w; (void)h; (void)fast_path; (void)fast_len; (void)ref_path; (void)ref_len;
  return -1;
#endif
}

#ifdef __APPLE__
static uint32_t film_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

// The PNG in `b` (`n` bytes) checked strictly: its signature; every chunk's CRC-32; IHDR first (8-bit RGB or RGBA,
// not interlaced), the IDATs one run, IEND last with nothing after; the IDATs joined inflated whole as one zlib stream
// (its RFC 1950 header and Adler-32 checked by zlib) to exactly the rows IHDR says, each with a filter of 0 to 4.
static int film_png_strict(const uint8_t *b, size_t n) {
  static const uint8_t sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
  if (n < 8 || memcmp(b, sig, 8) != 0) return 0;
  size_t p = 8, idat_n = 0;
  uint32_t w = 0, h = 0;
  int ch = 0, seen_ihdr = 0, seen_iend = 0, idat_state = 0;  // 0 none yet, 1 in the run, 2 after it
  uint8_t *idat = NULL;
  while (p < n) {
    if (seen_iend || n - p < 12) {
      free(idat);
      return 0;
    }
    uint32_t len = film_be32(b + p);
    if (len > n - p - 12) {
      free(idat);
      return 0;
    }
    const uint8_t *type = b + p + 4, *data = b + p + 8;
    uLong crc = crc32(crc32(0L, type, 4), data, len);
    if (crc != film_be32(data + len)) {
      free(idat);
      return 0;
    }
    int is_idat = memcmp(type, "IDAT", 4) == 0;
    if (!seen_ihdr) {
      if (memcmp(type, "IHDR", 4) != 0 || len != 13) {
        free(idat);
        return 0;
      }
      w = film_be32(data);
      h = film_be32(data + 4);
      ch = data[9] == 6 ? 4 : data[9] == 2 ? 3 : 0;
      if (w == 0 || h == 0 || data[8] != 8 || !ch || data[10] != 0 || data[11] != 0 || data[12] != 0) {
        free(idat);
        return 0;
      }
      seen_ihdr = 1;
    } else if (memcmp(type, "IHDR", 4) == 0) {
      free(idat);
      return 0;
    } else if (is_idat) {
      if (idat_state == 2) {
        free(idat);
        return 0;
      }
      idat_state = 1;
      uint8_t *more = realloc(idat, idat_n + len + 1);
      if (!more) {
        free(idat);
        return 0;
      }
      idat = more;
      memcpy(idat + idat_n, data, len);
      idat_n += len;
    } else {
      if (idat_state == 1) idat_state = 2;
      if (memcmp(type, "IEND", 4) == 0) {
        if (len != 0) {
          free(idat);
          return 0;
        }
        seen_iend = 1;
      }
    }
    p += 12 + (size_t)len;
  }
  if (!seen_iend || !idat_state || !idat) {
    free(idat);
    return 0;
  }
  size_t row = (size_t)w * (size_t)ch + 1, want = row * h;
  uint8_t *raw = malloc(want + 1);
  int ok = 0;
  z_stream zs;
  memset(&zs, 0, sizeof zs);
  if (raw && inflateInit(&zs) == Z_OK) {
    zs.next_in = idat;
    zs.avail_in = (uInt)idat_n;
    zs.next_out = raw;
    zs.avail_out = (uInt)(want + 1);
    int rc = inflate(&zs, Z_FINISH);
    ok = rc == Z_STREAM_END && zs.total_out == want && zs.avail_in == 0;
    inflateEnd(&zs);
    for (uint32_t y = 0; ok && y < h; y++) ok = raw[(size_t)y * row] <= 4;
  }
  free(raw);
  free(idat);
  return ok;
}
#endif

// The PNG at `path` checked strictly (film_png_strict): 1 when it holds, 0 when not, -1 off Apple.
int32_t pion_film_png_verify_strict(const char *path, int64_t path_len) {
#ifdef __APPLE__
  char *c = film_cpath(path, path_len);
  if (!c) return 0;
  FILE *f = fopen(c, "rb");
  free(c);
  if (!f) return 0;
  uint8_t *b = NULL;
  size_t n = 0, cap = 0, got;
  uint8_t chunk[65536];
  while ((got = fread(chunk, 1, sizeof chunk, f)) > 0) {
    if (n + got > cap) {
      cap = (n + got) * 2;
      uint8_t *more = realloc(b, cap);
      if (!more) {
        free(b);
        fclose(f);
        return 0;
      }
      b = more;
    }
    memcpy(b + n, chunk, got);
    n += got;
  }
  fclose(f);
  int ok = b && film_png_strict(b, n);
  free(b);
  return ok;
#else
  (void)path; (void)path_len;
  return -1;
#endif
}

// The last frame drawn again as a snapshot draws it and written by ImageIO to `path`: 1, or 0 (-1 off Apple).
int32_t pion_film_snapshot_reference(const char *path, int64_t path_len, int32_t transparent) {
#ifdef __APPLE__
  char *p = film_cpath(path, path_len);
  int ok = p && mb_render_snapshot_reference(p, transparent);
  free(p);
  return ok;
#else
  (void)path; (void)path_len; (void)transparent;
  return -1;
#endif
}

void pion_film_say(const char *msg, int64_t msg_len) {
  moonbit_string_t s = pion_mb_str_from_utf8(msg, msg_len);
  mbf_say(s);
  moonbit_decref(s);
}

// Read a local file into a malloc'd buffer; returns byte length (>= 0) or -1 on error.
int64_t pion_film_file_size(const char *path, int64_t path_len) {
#ifdef _WIN32
  wchar_t *wpath = film_wpath(path, path_len);
  if (!wpath) return -1;
  FILE *f = _wfopen(wpath, L"rb");
  free(wpath);
  if (!f) return -1;
  if (_fseeki64(f, 0, SEEK_END) != 0) {
    fclose(f);
    return -1;
  }
  int64_t sz = _ftelli64(f);
  fclose(f);
  return sz;
#else
  char *cpath = film_cpath(path, path_len);
  if (!cpath) return -1;
  FILE *f = fopen(cpath, "rb");
  free(cpath);
  if (!f) return -1;
  if (fseeko(f, 0, SEEK_END) != 0) {
    fclose(f);
    return -1;
  }
  off_t sz = ftello(f);
  fclose(f);
  return (int64_t)sz;
#endif
}

int64_t pion_film_read_file(const char *path, int64_t path_len, uint8_t *out, int64_t cap) {
  if (cap < 0 || (uint64_t)cap > (uint64_t)SIZE_MAX || (cap > 0 && !out)) return -1;
#ifdef _WIN32
  wchar_t *wpath = film_wpath(path, path_len);
  if (!wpath) return -1;
  FILE *f = _wfopen(wpath, L"rb");
  free(wpath);
#else
  char *cpath = film_cpath(path, path_len);
  if (!cpath) return -1;
  FILE *f = fopen(cpath, "rb");
  free(cpath);
#endif
  if (!f) return -1;
  size_t n = cap > 0 ? fread(out, 1, (size_t)cap, f) : 0;
  int err = ferror(f);
  fclose(f);
  return err ? -1 : (int64_t)n;
}

int32_t pion_film_write_file(const char *path, int64_t path_len, const uint8_t *data, int64_t data_len) {
  if (data_len < 0 || (uint64_t)data_len > (uint64_t)SIZE_MAX || (data_len > 0 && !data)) return 0;
#ifdef _WIN32
  wchar_t *wpath = film_wpath(path, path_len);
  if (!wpath) return 0;
  FILE *f = _wfopen(wpath, L"wb");
  free(wpath);
#else
  char *cpath = film_cpath(path, path_len);
  if (!cpath) return 0;
  FILE *f = fopen(cpath, "wb");
  free(cpath);
#endif
  if (!f) return 0;
  size_t want = (size_t)data_len;
  size_t wrote = want > 0 ? fwrite(data, 1, want, f) : 0;
  int err = ferror(f);
  int close_rc = fclose(f);
  return (!err && close_rc == 0 && wrote == want) ? 1 : 0;
}

int32_t pion_film_pid(void) {
#ifdef _WIN32
  return (int32_t)_getpid();
#else
  return (int32_t)getpid();
#endif
}

int32_t pion_film_remove_file(const char *path, int64_t path_len) {
#ifdef _WIN32
  wchar_t *wpath = film_wpath(path, path_len);
  if (!wpath) return 0;
  int rc = _wremove(wpath);
  free(wpath);
  return rc == 0 ? 1 : 0;
#else
  char *cpath = film_cpath(path, path_len);
  if (!cpath) return 0;
  int rc = remove(cpath);
  free(cpath);
  return rc == 0 ? 1 : 0;
#endif
}

#ifdef _WIN32
static int film_is_sep_w(wchar_t c, int verbatim) {
  return verbatim ? (c == L'\\') : (c == L'/' || c == L'\\');
}

static int film_mkdir_one_w(const wchar_t *dir) {
  if (_wmkdir(dir) == 0) return 1;
  if (errno == EEXIST) {
    struct _stat64 st;
    return _wstat64(dir, &st) == 0 && (st.st_mode & _S_IFDIR) != 0;
  }
  return 0;
}

int32_t pion_film_ensure_parent_dir(const char *path, int64_t path_len) {
  wchar_t *wbuf = film_wpath(path, path_len);
  if (!wbuf) return 0;
  size_t wlen = wcslen(wbuf);
  size_t root_end = 0;
  int verbatim = 0;

  // Identify non-creatable Windows root prefixes: \\?\UNC\server\share, \\?\X:\, \\server\share, X:\, or \.
  // Under \\?\ / \\.\ verbatim prefixes Win32 disables '/' normalization, so only '\\' is treated as a separator.
  if (wlen >= 8 && wbuf[0] == L'\\' && wbuf[1] == L'\\' && (wbuf[2] == L'?' || wbuf[2] == L'.') &&
      wbuf[3] == L'\\' && (wbuf[4] == L'U' || wbuf[4] == L'u') && (wbuf[5] == L'N' || wbuf[5] == L'n') &&
      (wbuf[6] == L'C' || wbuf[6] == L'c') && wbuf[7] == L'\\') {
    verbatim = 1;
    size_t i = 8;
    while (i < wlen && wbuf[i] != L'\\') i++;
    if (i == 8 || i >= wlen) {
      free(wbuf);
      return 0;
    }
    i++; // single '\\' between server and share in verbatim UNC
    size_t share_start = i;
    while (i < wlen && wbuf[i] != L'\\') i++;
    if (i == share_start || i >= wlen) {
      free(wbuf);
      return 0;
    }
    root_end = i;
  } else if (wlen >= 6 && wbuf[0] == L'\\' && wbuf[1] == L'\\' && (wbuf[2] == L'?' || wbuf[2] == L'.') &&
             wbuf[3] == L'\\' && wbuf[5] == L':') {
    verbatim = 1;
    root_end = (wlen > 6 && wbuf[6] == L'\\') ? 7 : 6;
  } else if (wlen >= 4 && wbuf[0] == L'\\' && wbuf[1] == L'\\' && (wbuf[2] == L'?' || wbuf[2] == L'.') &&
             wbuf[3] == L'\\') {
    // Other verbatim/device paths (e.g. \\?\Volume{GUID}\..., \\.\pipe\x): treat first segment as non-creatable root
    // and never fall through to slash-normalizing UNC parsing (\\?\GLOBALROOT\... multi-segment roots not supported).
    verbatim = 1;
    size_t i = 4;
    while (i < wlen && wbuf[i] != L'\\') i++;
    if (i == 4 || i >= wlen) {
      free(wbuf);
      return 0;
    }
    root_end = i;
  } else if (wlen >= 2 && film_is_sep_w(wbuf[0], 0) && film_is_sep_w(wbuf[1], 0)) {
    size_t i = 2;
    while (i < wlen && !film_is_sep_w(wbuf[i], 0)) i++;
    if (i == 2 || i >= wlen) {
      free(wbuf);
      return 0;
    }
    while (i < wlen && film_is_sep_w(wbuf[i], 0)) i++;
    size_t share_start = i;
    while (i < wlen && !film_is_sep_w(wbuf[i], 0)) i++;
    if (i == share_start || i >= wlen) {
      free(wbuf);
      return 0;
    }
    root_end = i;
  } else if (wlen >= 2 && wbuf[1] == L':') {
    root_end = (wlen > 2 && film_is_sep_w(wbuf[2], 0)) ? 3 : 2;
  } else if (wlen >= 1 && film_is_sep_w(wbuf[0], 0)) {
    root_end = 1;
  }

  // Locate parent boundary (last separator) and strip any trailing separators down to root_end.
  size_t last_sep = wlen;
  for (size_t i = wlen; i > 0; i--) {
    if (film_is_sep_w(wbuf[i - 1], verbatim)) {
      last_sep = i - 1;
      break;
    }
  }
  if (last_sep == wlen || (root_end > 0 && last_sep <= root_end) || (root_end == 0 && last_sep == 0)) {
    free(wbuf);
    return 1;
  }
  size_t end = last_sep;
  while (end > root_end && film_is_sep_w(wbuf[end - 1], verbatim)) end--;
  if (end <= root_end) {
    free(wbuf);
    return 1;
  }
  wbuf[end] = L'\0';

  size_t i = root_end;
  while (i < end && film_is_sep_w(wbuf[i], verbatim)) i++;
  for (; i < end; i++) {
    if (film_is_sep_w(wbuf[i], verbatim)) {
      if (i > 0 && !film_is_sep_w(wbuf[i - 1], verbatim)) {
        wchar_t saved = wbuf[i];
        wbuf[i] = L'\0';
        if (!film_mkdir_one_w(wbuf)) {
          free(wbuf);
          return 0;
        }
        wbuf[i] = saved;
      }
    }
  }
  int ok = film_mkdir_one_w(wbuf);
  free(wbuf);
  return ok;
}
#else
static int film_mkdir_one(const char *dir) {
  if (mkdir(dir, 0755) == 0) return 1;
  if (errno == EEXIST) {
    struct stat st;
    return stat(dir, &st) == 0 && S_ISDIR(st.st_mode);
  }
  return 0;
}

int32_t pion_film_ensure_parent_dir(const char *path, int64_t path_len) {
  char *buf = film_cpath(path, path_len);
  if (!buf) return 0;
  char *last_sep = strrchr(buf, '/');
  if (!last_sep || last_sep == buf) {
    free(buf);
    return 1;
  }
  size_t end = (size_t)(last_sep - buf);
  size_t root_end = (buf[0] == '/') ? 1 : 0;
  while (end > root_end && buf[end - 1] == '/') end--;
  if (end <= root_end) {
    free(buf);
    return 1;
  }
  buf[end] = '\0';
  for (size_t i = root_end; i < end; i++) {
    if (buf[i] == '/' && i > root_end && buf[i - 1] != '/') {
      buf[i] = '\0';
      if (!film_mkdir_one(buf)) {
        free(buf);
        return 0;
      }
      buf[i] = '/';
    }
  }
  int ok = film_mkdir_one(buf);
  free(buf);
  return ok;
}
#endif

// This run's own directory, made once (mode 0700 on POSIX) under TMPDIR (or /tmp; %TEMP% on Windows) with a name no
// other run takes (mkdtemp's, or a name CreateDirectoryW made first), so a run never meets what another run or user
// left at a path of the same pid. Removed with everything in it when the process exits; nothing outside it is touched.
#ifdef _WIN32
static wchar_t film_run_dir_w[MAX_PATH + 64];
static char film_run_dir_u8[(MAX_PATH + 64) * 3];
static INIT_ONCE film_run_dir_once = INIT_ONCE_STATIC_INIT;

static void film_rm_tree_w(const wchar_t *dir) {
  size_t n = wcslen(dir);
  wchar_t *pat = (wchar_t *)malloc((n + 3) * sizeof(wchar_t));
  if (!pat) return;
  swprintf(pat, n + 3, L"%ls\\*", dir);
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileW(pat, &fd);
  free(pat);
  if (h != INVALID_HANDLE_VALUE) {
    do {
      if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
      size_t m = n + wcslen(fd.cFileName) + 2;
      wchar_t *p = (wchar_t *)malloc(m * sizeof(wchar_t));
      if (!p) continue;
      swprintf(p, m, L"%ls\\%ls", dir, fd.cFileName);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_READONLY) SetFileAttributesW(p, fd.dwFileAttributes & ~FILE_ATTRIBUTE_READONLY);
      if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        // (a junction or a link to a directory: only the link goes, never what it points at)
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) film_rm_tree_w(p);
        else RemoveDirectoryW(p);
      } else {
        DeleteFileW(p);
      }
      free(p);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
  }
  RemoveDirectoryW(dir);
}

static void film_run_dir_remove(void) {
  if (film_run_dir_w[0]) film_rm_tree_w(film_run_dir_w);
}

static BOOL CALLBACK film_run_dir_make(PINIT_ONCE once, PVOID param, PVOID *ctx) {
  (void)once, (void)param, (void)ctx;
  wchar_t base[MAX_PATH + 1];
  DWORD bn = GetTempPathW(MAX_PATH + 1, base);
  if (bn == 0 || bn > MAX_PATH) return TRUE;
  unsigned long pid = (unsigned long)GetCurrentProcessId();
  for (unsigned i = 0; i < 100; i++) {
    wchar_t dir[MAX_PATH + 64];
    swprintf(dir, MAX_PATH + 64, L"%lsinvar_film_%lu_%08lx%02u", base, pid, (unsigned long)GetTickCount(), i);
    if (CreateDirectoryW(dir, NULL)) {
      if (WideCharToMultiByte(CP_UTF8, 0, dir, -1, film_run_dir_u8, (int)sizeof film_run_dir_u8, NULL, NULL) <= 0) {
        RemoveDirectoryW(dir);
        film_run_dir_u8[0] = '\0';
        return TRUE;
      }
      wcscpy(film_run_dir_w, dir);
      atexit(film_run_dir_remove);
      return TRUE;
    }
    if (GetLastError() != ERROR_ALREADY_EXISTS) return TRUE;
  }
  return TRUE;
}

int64_t pion_film_run_dir(char *out, int64_t cap) {
  InitOnceExecuteOnce(&film_run_dir_once, film_run_dir_make, NULL, NULL);
  int64_t n = (int64_t)strlen(film_run_dir_u8);
  if (n > 0 && n <= cap) memcpy(out, film_run_dir_u8, (size_t)n);
  return n;
}
#else
// (owned by the process that made it: a child of fork() makes its own and never removes its parent's at its exit)
static char film_run_dir_path[PATH_MAX];
static pid_t film_run_dir_owner;
static pthread_mutex_t film_run_dir_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_once_t film_run_dir_hooks_once = PTHREAD_ONCE_INIT;

static void film_rm_tree(const char *dir) {
  DIR *d = opendir(dir);
  if (d) {
    struct dirent *e;
    while ((e = readdir(d)) != NULL) {
      if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
      char p[PATH_MAX];
      if (snprintf(p, sizeof p, "%s/%s", dir, e->d_name) >= (int)sizeof p) continue;
      struct stat st;
      // (lstat: a link is removed itself, never followed out of the directory)
      if (lstat(p, &st) == 0 && S_ISDIR(st.st_mode)) film_rm_tree(p);
      else unlink(p);
    }
    closedir(d);
  }
  rmdir(dir);
}

static void film_run_dir_remove(void) {
  if (film_run_dir_path[0] && film_run_dir_owner == getpid()) film_rm_tree(film_run_dir_path);
}

static void film_run_dir_lock(void) { pthread_mutex_lock(&film_run_dir_mu); }
static void film_run_dir_unlock(void) { pthread_mutex_unlock(&film_run_dir_mu); }
static void film_run_dir_after_fork(void) {
  film_run_dir_path[0] = '\0';
  film_run_dir_owner = 0;
  pthread_mutex_unlock(&film_run_dir_mu);
}

static void film_run_dir_hooks(void) {
  atexit(film_run_dir_remove);
  pthread_atfork(film_run_dir_lock, film_run_dir_unlock, film_run_dir_after_fork);
}

static int film_run_dir_try(const char *base) {
  // (made absolute first: a relative TMPDIR would name another place once the process changed its directory)
  char resolved[PATH_MAX];
  if (!base || !base[0] || !realpath(base, resolved)) return 0;
  size_t bl = strlen(resolved);
  while (bl > 1 && resolved[bl - 1] == '/') bl--;
  char tmpl[PATH_MAX];
  if (snprintf(tmpl, sizeof tmpl, "%.*s/invar_film_%d_XXXXXX", (int)bl, resolved, (int)getpid()) >= (int)sizeof tmpl)
    return 0;
  if (!mkdtemp(tmpl)) return 0;
  memcpy(film_run_dir_path, tmpl, strlen(tmpl) + 1);
  return 1;
}

int64_t pion_film_run_dir(char *out, int64_t cap) {
  pthread_once(&film_run_dir_hooks_once, film_run_dir_hooks);
  pthread_mutex_lock(&film_run_dir_mu);
  pid_t me = getpid();
  if (film_run_dir_owner != me) {
    // (tried once a process: made, or "" for good)
    film_run_dir_path[0] = '\0';
    if (!film_run_dir_try(getenv("TMPDIR"))) film_run_dir_try("/tmp");
    film_run_dir_owner = me;
  }
  int64_t n = (int64_t)strlen(film_run_dir_path);
  if (n > 0 && n <= cap) memcpy(out, film_run_dir_path, (size_t)n);
  pthread_mutex_unlock(&film_run_dir_mu);
  return n;
}
#endif
