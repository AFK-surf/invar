// MoonBit C runtime shim + zero-copy Pion FFI bridges for Invar native multi-platform hosts
// (macOS, iOS, Linux, Windows). Lets the hosts' native sources (packages/host/native: apple_*.m, mac_app.m, ios_app.m,
// linux_*.c, win_*.{c,cpp}, *.h) link directly into Pion with zero MoonBit runtime dependency.
#if defined(__linux__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif
#include "moonbit.h"
#include "invar_env.h"
#include "app_calls_api.h"
#include "offscreen_gamut_api.h"
#include "utf8_sanitize.h"
#include "web_auth.h"
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#include <TargetConditionals.h>
#elif defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)
#include <time.h>
extern void mb_images_upload(void);
extern void mb_images_wait_decoded(double ms);
#elif defined(_WIN32)
#include <windows.h>
#endif
#ifdef _MSC_VER
#include <intrin.h>
#endif
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ---- 8-byte header allocator matching Moonbit_array_length / moonbit_decref ----

static void *mb_alloc(int32_t len, size_t elem_size) {
  if (len < 0) len = 0;
  size_t total = 8 + ((size_t)len + 1) * elem_size;
  uint32_t *hdr = (uint32_t *)calloc(1, total);
  if (!hdr) return NULL;
  hdr[0] = (uint32_t)len;
  hdr[1] = 1;
  return (void *)(hdr + 2);
}

// Same 8-byte header layout as mb_alloc, without zero-filling payload bytes the caller overwrites immediately.
static void *mb_alloc_uninit(int32_t len, size_t elem_size) {
  if (len < 0) len = 0;
  size_t total = 8 + ((size_t)len + 1) * elem_size;
  uint32_t *hdr = (uint32_t *)malloc(total);
  if (!hdr) return NULL;
  hdr[0] = (uint32_t)len;
  hdr[1] = 1;
  return (void *)(hdr + 2);
}

static const uint32_t mb_empty_str_storage[3] = { 0, UINT32_MAX, 0 };

static inline moonbit_string_t mb_empty_str(void) {
  return (moonbit_string_t)(uintptr_t)(mb_empty_str_storage + 2);
}

moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len <= 0) return mb_empty_str();
  return (moonbit_string_t)mb_alloc(len, sizeof(uint16_t));
}

moonbit_string_t moonbit_make_string(int32_t len, uint16_t fill) {
  moonbit_string_t s = moonbit_make_string_raw(len);
  if (s && fill != 0) {
    for (int32_t i = 0; i < len; i++) s[i] = fill;
  }
  return s;
}

moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  moonbit_bytes_t b = (moonbit_bytes_t)mb_alloc(len, sizeof(uint8_t));
  if (b && fill != 0 && len > 0) {
    memset(b, fill, (size_t)len);
  }
  return b;
}

double *pion_mb_make_double_array(int32_t len) {
  return (double *)mb_alloc(len, sizeof(double));
}

void moonbit_incref(void *p) {
  if (!p) return;
  uint32_t *hdr = ((uint32_t *)p) - 2;
  if (hdr[1] == UINT32_MAX) return;
  hdr[1] += 1;
}

void moonbit_decref(void *p) {
  if (!p) return;
  uint32_t *hdr = ((uint32_t *)p) - 2;
  if (hdr[1] == UINT32_MAX) return;
  if (hdr[1] <= 1) {
    free(hdr);
  } else {
    hdr[1] -= 1;
  }
}

// ---- UTF-8 <-> UTF-16 (moonbit_string_t) & raw bytes <-> moonbit_bytes_t ----

// Decodes UTF-8 bytes into UTF-16 code units in a single pass, writing a trailing NUL.
// Caller guarantees `cap >= byte_len` (UTF-16 unit count never exceeds UTF-8 byte count).
static int32_t pion_utf8_to_u16_buf(const char *utf8, int64_t byte_len, uint16_t *out, int32_t cap) {
  if (!utf8 || byte_len <= 0 || cap <= 0) {
    if (out) out[0] = 0;
    return 0;
  }
  const uint8_t *src = (const uint8_t *)utf8;
  size_t n = (size_t)byte_len;
  int32_t k = 0;
  size_t i = 0;
  while (i < n && k < cap) {
    uint8_t c = src[i];
    if (c < 0x80) {
      out[k++] = (uint16_t)c;
      i += 1;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
      uint32_t cp = ((uint32_t)(c & 0x1F) << 6) | (uint32_t)(src[i + 1] & 0x3F);
      out[k++] = (uint16_t)cp;
      i += 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
      uint32_t cp = ((uint32_t)(c & 0x0F) << 12) |
                    ((uint32_t)(src[i + 1] & 0x3F) << 6) |
                    (uint32_t)(src[i + 2] & 0x3F);
      out[k++] = (uint16_t)cp;
      i += 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
      uint32_t cp = ((uint32_t)(c & 0x07) << 18) |
                    ((uint32_t)(src[i + 1] & 0x3F) << 12) |
                    ((uint32_t)(src[i + 2] & 0x3F) << 6) |
                    (uint32_t)(src[i + 3] & 0x3F);
      cp -= 0x10000;
      out[k++] = (uint16_t)(0xD800 + (cp >> 10));
      if (k < cap) out[k++] = (uint16_t)(0xDC00 + (cp & 0x3FF));
      i += 4;
    } else {
      out[k++] = 0xFFFD;
      i += 1;
    }
  }
  out[k] = 0;
  return k;
}

moonbit_string_t pion_mb_str_from_utf8(const char *utf8, int64_t byte_len) {
  if (!utf8 || byte_len <= 0) return mb_empty_str();
  const uint8_t *src = (const uint8_t *)utf8;
  size_t n = (size_t)byte_len;
  int32_t u16_len = 0;
  size_t i = 0;
  while (i < n) {
    uint8_t c = src[i];
    if (c < 0x80) {
      u16_len += 1;
      i += 1;
    } else if ((c & 0xE0) == 0xC0 && i + 1 < n) {
      u16_len += 1;
      i += 2;
    } else if ((c & 0xF0) == 0xE0 && i + 2 < n) {
      u16_len += 1;
      i += 3;
    } else if ((c & 0xF8) == 0xF0 && i + 3 < n) {
      u16_len += 2;
      i += 4;
    } else {
      u16_len += 1;
      i += 1;
    }
  }
  moonbit_string_t out = (moonbit_string_t)mb_alloc_uninit(u16_len, sizeof(uint16_t));
  if (!out) return NULL;
  pion_utf8_to_u16_buf(utf8, byte_len, out, u16_len);
  return out;
}

static char *mb_str_to_utf8_buf(moonbit_string_t s, int64_t *out_len) {
  if (!s) {
    char *empty = (char *)malloc(1);
    if (empty) empty[0] = '\0';
    *out_len = 0;
    return empty;
  }
  int32_t u16_len = Moonbit_array_length(s);
  size_t max_bytes = (size_t)u16_len * 3 + 1;
  char *buf = (char *)malloc(max_bytes);
  if (!buf) {
    *out_len = 0;
    return NULL;
  }
  size_t k = 0;
  for (int32_t i = 0; i < u16_len; i++) {
    uint32_t cp = s[i];
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < u16_len) {
      uint32_t lo = s[i + 1];
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
        i += 1;
      }
    }
    if (cp < 0x80) {
      buf[k++] = (char)cp;
    } else if (cp < 0x800) {
      buf[k++] = (char)(0xC0 | (cp >> 6));
      buf[k++] = (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      buf[k++] = (char)(0xE0 | (cp >> 12));
      buf[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      buf[k++] = (char)(0x80 | (cp & 0x3F));
    } else {
      buf[k++] = (char)(0xF0 | (cp >> 18));
      buf[k++] = (char)(0x80 | ((cp >> 12) & 0x3F));
      buf[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
      buf[k++] = (char)(0x80 | (cp & 0x3F));
    }
  }
  buf[k] = '\0';
  *out_len = (int64_t)k;
  return buf;
}

static void *mb_str_to_pion(moonbit_string_t s) {
  if (!s) return NULL;
  if (Moonbit_array_length(s) == 0) {
    moonbit_decref(s);
    return NULL;
  }
  int64_t utf8_len = 0;
  char *buf = mb_str_to_utf8_buf(s, &utf8_len);
  moonbit_decref(s);
  return (void *)buf;
}

moonbit_bytes_t pion_mb_bytes_from_raw(const uint8_t *data, int64_t len) {
  if (!data || len <= 0) return moonbit_make_bytes(0, 0);
  moonbit_bytes_t b = (moonbit_bytes_t)mb_alloc_uninit((int32_t)len, sizeof(uint8_t));
  if (b) {
    memcpy(b, data, (size_t)len);
    b[len] = 0;
  }
  return b;
}

#ifndef INVAR_HOST_TEXT_ONLY  // (bytes go back only through the windowed bridges)
static void *mb_bytes_to_pion(moonbit_bytes_t b) {
  return (void *)b;
}
#endif

int32_t pion_mb_bytes_len(void *p) {
  if (!p) return 0;
  return Moonbit_array_length(p);
}

int32_t pion_mb_bytes_len_opt(void *p) {
  if (!p) return -1;
  return Moonbit_array_length(p);
}

// INVAR_HOST_TEXT_ONLY (host_remote on Windows): the runtime shim and the text bridges alone, so a producer with
// no window links without the windowed host's symbols (a COFF linker refuses an undefined one even in dead code).

// ---- Upstream native declarations (unmodified native/*.m) ----

typedef void (*mb_frame_fn)(int32_t, double, double, double, double);
typedef void (*mb_pointer_fn)(int32_t, int32_t, double, double, int32_t);
typedef void (*mb_wheel_fn)(int32_t, double, double, double, double, int32_t);
typedef void (*mb_key_fn)(int32_t, int32_t, int32_t);
typedef void (*mb_text_fn)(int32_t, int32_t, moonbit_string_t, int32_t, int32_t);

extern int mb_render_init_offscreen(double w, double h, double scale);
extern void mb_render_present(const float *inst, int32_t count, double r, double g, double b);
extern int mb_render_snapshot(const char *path);
extern int32_t mb_render_drawn_pixels(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t out);
extern int32_t mb_render_pixels_of(const float *inst, int32_t count, double r, double g, double b,
                                   double scale, int32_t w, int32_t h, moonbit_bytes_t out);

extern void mb_host_run(moonbit_string_t title, mb_frame_fn frame, mb_pointer_fn pointer,
                        mb_wheel_fn wheel, mb_key_fn key, mb_text_fn text);
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
extern void mb_embed_start(mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel,
                           mb_key_fn key, mb_text_fn text);
extern int32_t mb_embed_attach(void *parent_view, int32_t clear_bg);
extern int32_t mb_embed_attach_ex(void *parent_view, int32_t clear_bg, int32_t flags);
extern void mb_embed_set_flags(int32_t wid, int32_t flags);
extern void mb_embed_detach(int32_t wid);
extern void *mb_embed_view(int32_t wid);
extern void *mb_embed_container(int32_t wid);
#endif
#if defined(_WIN32)
extern void mb_embed_tick(void);
extern void mb_embed_set_host_pump(int active);
extern int32_t mb_embed_attach_texture(int32_t pw, int32_t ph, double scale, int32_t clear_bg);
extern int32_t mb_embed_set_capture_owner(int32_t wid, void *top_level_hwnd);
#endif
extern void mb_host_present(float *buf, int32_t count, double r, double g, double b);
extern void mb_host_wake_now(void);

#ifndef INVAR_HOST_TEXT_ONLY
void *mb_host_wake_now_ptr(void) {
  return (void *)(uintptr_t)mb_host_wake_now;
}

// (the system's idle seconds, each host's own: hostapi::system_idle_seconds, read from any thread)
extern double mb_host_system_idle_seconds(void);

void *mb_host_system_idle_ptr(void) {
  return (void *)(uintptr_t)mb_host_system_idle_seconds;
}

extern void mb_host_display_capture_stream_prewarm(void);

void *mb_host_display_capture_stream_prewarm_ptr(void) {
  return (void *)(uintptr_t)mb_host_display_capture_stream_prewarm;
}

#endif

extern int32_t mb_host_shape(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out);
extern int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t style);
// (text shaped off the app's thread, each host's own: hostapi::shape_detached; a host shaping on its UI thread alone
// says it is not able and is installed no shaper)
extern int32_t mb_host_shape_detached_able(void);
extern int32_t mb_host_shape_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                                      int32_t out_cap, int32_t expected_gen);
extern int32_t mb_host_glyph_ink_bbox_detached_able(void);
extern int32_t mb_host_glyph_ink_bbox_detached(moonbit_string_t text, double size, int32_t weight, int32_t style, double *out,
                                      int32_t out_cap, int32_t expected_gen);
extern int32_t mb_host_glyph_ink_bbox(moonbit_string_t text, double size, int32_t weight, int32_t style,
                                      double *out, int32_t out_cap);
extern int32_t mb_host_glyph_picture(int32_t key, moonbit_bytes_t out);
extern int32_t mb_host_atlas_put(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t px);
extern void mb_host_glyphs_ahead(int32_t *keys, int32_t n);
extern int32_t mb_host_face_add(int32_t face, moonbit_string_t path, int32_t weight);
extern int32_t mb_host_face_add_bytes(int32_t face, moonbit_bytes_t data, int32_t weight);
extern int32_t mb_host_face_add_family(int32_t face, moonbit_string_t family);
extern moonbit_string_t mb_host_local_font_families(void);
// (every native host's text sets a face's ligatures: Apple, Windows, Linux, Android; the local fonts' metadata is the
// desktops' own, scanned off the main thread: Apple, Windows, Linux)
extern void mb_host_face_set_ligatures(int32_t face, int32_t on);
extern void mb_host_face_set_features(int32_t face, int32_t declared, moonbit_string_t spec);
extern void mb_host_face_set_fallback(int32_t face, int32_t fallback);
#if defined(_WIN32) || defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__))
#define INVAR_HOST_LOCAL_FONT_INFO 1
extern moonbit_string_t mb_host_local_font_info(void);
#endif

// What pointing devices the machine has (@hostapi.pointer_kinds, @hostapi.hover_kinds): Windows' and Linux's hosts
// read them (pointer_kinds.h); the Apple and Android hosts do not say (-1), the ui taking its system's (a Mac's fine
// pointer that hovers; a phone's or a tablet's finger that does not).
#if defined(__APPLE__) || defined(__ANDROID__) || defined(__OHOS__)
int32_t mb_host_pointer_kinds(void) { return -1; }
int32_t mb_host_hover_kinds(void) { return -1; }
#endif

// Windows text tuning (win_text.cpp, ui::set_win_text_tuning): the other hosts draw text as they always do.
#if !defined(_WIN32)
void mb_host_set_win_text_tuning(int32_t on) { (void)on; }
#endif

// Display P3 color gamut opt-in (apple_render.m, hostapi::set_color_gamut / surface_gamut):
// non-Apple native hosts currently remain sRGB.
#if !defined(__APPLE__)
int32_t mb_host_set_color_gamut(int32_t code) { return code == 0 ? 1 : 0; }
int32_t mb_host_surface_gamut(void) { return 0; }
void mb_render_set_offscreen_gamut(int32_t mode) { (void)mode; }
int32_t mb_render_get_offscreen_gamut(void) { return -1; }
#endif

extern void mb_host_text_menu_own(moonbit_string_t words);
extern void mb_host_selected_text(moonbit_string_t text);
extern void mb_host_set_ime(int32_t active, double x, double y, double w, double h,
                            moonbit_string_t text, int32_t a, int32_t b);
extern void mb_host_clipboard_set(moonbit_string_t s);
extern int32_t mb_host_clipboard_set_result(moonbit_string_t s);
extern void mb_host_clipboard_set_html(moonbit_string_t text, moonbit_string_t html);
extern int32_t mb_host_clipboard_set_html_result(moonbit_string_t text, moonbit_string_t html);
extern void mb_host_clipboard_image(moonbit_bytes_t data);
extern int32_t mb_host_clipboard_image_result(moonbit_bytes_t data);
extern void mb_host_clipboard_secret(moonbit_string_t s, double clear_ms);
extern int32_t mb_host_clipboard_secret_result(moonbit_string_t s, double clear_ms);
#if defined(__OHOS__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
extern int32_t mb_host_clipboard_set_result_async(moonbit_string_t s, int32_t req_id);
extern int32_t mb_host_clipboard_set_html_result_async(moonbit_string_t text, moonbit_string_t html, int32_t req_id);
extern int32_t mb_host_clipboard_image_result_async(moonbit_bytes_t data, int32_t req_id);
extern int32_t mb_host_clipboard_secret_result_async(moonbit_string_t s, double clear_ms, int32_t req_id);
#endif
extern void mb_host_log(moonbit_string_t s);
extern void mb_host_frame_awaiting(int32_t awaiting, moonbit_string_t what);
extern void mb_host_perf_line(moonbit_string_t line);
extern moonbit_string_t mb_host_perf_where(void);
extern int32_t mb_host_reveal_file(moonbit_string_t path, int32_t go);
extern moonbit_bytes_t mb_host_perf_read(void);
extern moonbit_string_t mb_host_env(moonbit_string_t name);
extern int32_t mb_host_drive(int32_t kind, moonbit_string_t text);
extern void mb_host_a11y_tree(moonbit_string_t s);
extern int32_t mb_host_share(moonbit_string_t text, moonbit_string_t name, moonbit_string_t mime, moonbit_bytes_t data);
extern moonbit_string_t mb_host_shared_in(void);
extern moonbit_bytes_t mb_host_shared_in_file(int32_t i);
extern double mb_host_word_at(moonbit_string_t text, int32_t off);
extern int32_t mb_host_open_url(moonbit_string_t url);
extern int32_t mb_host_open_tab(moonbit_string_t url);
extern void mb_host_close_tab(void);
extern void mb_host_hold_words(moonbit_string_t channel, moonbit_string_t title, moonbit_string_t body);
extern void mb_host_update_fetch(moonbit_string_t url, moonbit_string_t sha256, double size,
                                 moonbit_string_t name, int32_t now, moonbit_string_t delta);
extern void mb_host_update_apply(moonbit_string_t said);
extern moonbit_string_t mb_host_update_state(void);
extern int32_t mb_host_install_package_begin(moonbit_string_t name);
extern int32_t mb_host_install_package_append(int32_t id, moonbit_bytes_t data);
extern void mb_host_install_package_finish(int32_t id);
extern void mb_host_install_package_end(int32_t id);
extern int32_t mb_host_share_begin(moonbit_string_t name, moonbit_string_t mime);
extern int32_t mb_host_share_append(int32_t id, moonbit_bytes_t data);
extern int32_t mb_host_share_finish(int32_t id);
extern void mb_host_share_end(int32_t id);
extern void mb_host_install_package(moonbit_string_t name, moonbit_bytes_t data);
extern int32_t mb_host_window_open(moonbit_string_t what);
extern int32_t mb_host_window_front(moonbit_string_t what);
extern int32_t mb_host_windows(int32_t op, int32_t wid, moonbit_string_t what);
extern void mb_host_menu_setup(moonbit_string_t json);
#if defined(__APPLE__) && TARGET_OS_OSX
extern void mb_host_tray_set_lines(const char *top, int64_t top_len, const char *bottom, int64_t bottom_len);
#endif
extern int32_t mb_host_tray_update(const char *json, int64_t len);
extern moonbit_string_t mb_host_tray_place(void);
extern int invar_host_app_said_utf8(
    const char *name,
    size_t name_len,
    invar_utf8_sink_fn reply,
    void *reply_ctx);
extern int invar_host_app_tell_utf8(
    const char *name,
    size_t name_len,
    const char *arg,
    size_t arg_len);
extern moonbit_string_t mb_host_app_said(moonbit_string_t name);
extern void mb_host_app_tell(moonbit_string_t name, moonbit_string_t arg);
extern void mb_host_set_site_name(moonbit_string_t name);

extern int32_t mb_host_image_load(moonbit_string_t src, int32_t max_px);
extern int32_t mb_host_image_load_raw_bytes(const uint8_t *data, size_t len, int32_t max_px);
extern int32_t mb_host_image_load_bytes(moonbit_bytes_t data, int32_t max_px);
extern int32_t mb_host_image_pixels(int32_t id, moonbit_bytes_t out);

extern int32_t mb_host_browser_login_start(moonbit_string_t path, moonbit_string_t done);
extern int32_t mb_host_browser_login_open(int32_t id, moonbit_string_t url);
extern moonbit_string_t mb_host_browser_login_back(int32_t id);

extern int32_t mb_host_passwords_run(moonbit_string_t args);
extern moonbit_string_t mb_host_passwords_out(int32_t id);

extern int32_t mb_host_autofill_ask(moonbit_string_t host);
extern moonbit_string_t mb_host_autofill_take(void);

extern int32_t mb_host_passkeys_get(moonbit_string_t ask);
extern moonbit_string_t mb_host_passkeys_out(int32_t id);

extern moonbit_string_t mb_host_pick_name(int32_t id, int32_t i);
extern moonbit_bytes_t mb_host_pick_bytes(int32_t id, int32_t i);
extern moonbit_string_t mb_host_pick_info(int32_t id, int32_t i);
extern int32_t mb_host_pick_photo(moonbit_string_t src);
extern int mb_host_picked_read(int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len);
extern void mb_host_picked_release(int32_t file);

extern int32_t mb_host_keep_begin(moonbit_string_t name, moonbit_string_t mime, int32_t way);
extern int32_t mb_host_keep_append(int32_t id, moonbit_bytes_t data);
extern void mb_host_keep_finish(int32_t id);
extern int32_t mb_host_keep_state(int32_t id);
extern moonbit_string_t mb_host_keep_where(int32_t id);
extern void mb_host_keep_end(int32_t id);

extern moonbit_string_t mb_host_gallery_read_rows(int32_t id);

extern int32_t mb_host_charset_known(moonbit_string_t charset);
extern moonbit_string_t mb_host_charset_decode(moonbit_bytes_t data, moonbit_string_t charset);

extern int32_t mb_host_marks_start(moonbit_bytes_t image, moonbit_string_t marks);
extern moonbit_bytes_t mb_host_marks_png(int32_t id);

extern void mb_host_notice_show(moonbit_string_t channel, moonbit_string_t tag, moonbit_string_t title,
                                moonbit_string_t body, moonbit_string_t opens, int32_t silent);
extern void mb_host_notice_cancel(moonbit_string_t tag);
extern moonbit_string_t mb_host_notice_text(int32_t what);

extern int32_t mb_host_nav_bar(moonbit_string_t spec);

extern int32_t mb_host_view_open(int32_t kind, moonbit_string_t arg);
extern void mb_host_view_read_answer(int32_t id, int32_t req, moonbit_bytes_t data, double total, int32_t more);
extern moonbit_string_t mb_host_view_site_next(int32_t id);
extern moonbit_bytes_t mb_host_view_site_body(int32_t id, int32_t req);
extern void mb_host_view_site_head(int32_t id, int32_t req, int32_t status, moonbit_string_t headers);
extern void mb_host_view_site_chunk(int32_t id, int32_t req, moonbit_bytes_t data);
extern void mb_host_view_site_end(int32_t id, int32_t req, moonbit_string_t error);
extern moonbit_string_t mb_host_view_site_state(int32_t id);
extern void mb_host_view_site_load(int32_t id, moonbit_string_t path);
extern void mb_host_view_tell(int32_t id, int32_t what, moonbit_string_t text);
extern void mb_host_browser_drop_partition(moonbit_string_t partition);
extern void mb_host_browser_prewarm(moonbit_string_t partition, int32_t persistent);
extern int32_t mb_host_browser_set_cookies(moonbit_string_t partition, int32_t persistent, moonbit_string_t cookies_json);
extern int32_t mb_host_browser_get_cookies(moonbit_string_t partition, int32_t persistent);
extern int32_t mb_host_browser_cookies_for_url_supported(void);
extern int32_t mb_host_browser_delete_cookies(moonbit_string_t partition, int32_t persistent, moonbit_string_t cookies_json);
extern int32_t mb_host_browser_get_cookies_for_url(moonbit_string_t partition, int32_t persistent, moonbit_string_t url);
extern int32_t mb_host_browser_set_cookies_async(moonbit_string_t partition, int32_t persistent, int32_t skip_existing, moonbit_string_t cookies_json);
extern int32_t mb_host_permission_status(int32_t kind, moonbit_string_t target);
extern int32_t mb_host_permission_request(int32_t kind, moonbit_string_t target);
extern int32_t mb_host_pdf_open(moonbit_bytes_t data);
extern moonbit_string_t mb_host_view_text(int32_t id, int32_t what);
extern moonbit_bytes_t mb_host_view_still(int32_t id);
extern moonbit_bytes_t mb_host_view_luma(int32_t id, int32_t *out_dims);
extern int32_t mb_host_save_file(moonbit_string_t name, moonbit_bytes_t data);

extern char *invar_host_post_next_utf8(void);
extern char *invar_host_post_json_utf8(void);
extern moonbit_bytes_t mb_host_post_bytes(void);

extern int32_t mb_host_hotkey_set(moonbit_string_t id, moonbit_string_t accel);
extern void mb_host_hotkey_clear(moonbit_string_t id);

// device_native
extern moonbit_string_t mb_host_clip_text(int32_t id);
extern moonbit_string_t mb_host_clip_html(int32_t id);
extern moonbit_bytes_t mb_host_clip_png(int32_t id);
extern moonbit_string_t mb_host_clip_file_name(int32_t id, int32_t i);
extern moonbit_bytes_t mb_host_clip_file(int32_t id, int32_t i);
extern moonbit_string_t mb_host_clip_folder(int32_t id, int32_t i);
extern void mb_host_clip_set(moonbit_string_t text, moonbit_bytes_t png, moonbit_string_t label);

// stream_native
extern void mb_host_stream_h264(int32_t id, moonbit_bytes_t avcc, int32_t w, int32_t h);
extern void mb_host_stream_frame(int32_t id, moonbit_bytes_t data, int32_t key, double ts);
extern void mb_host_stream_jpeg(int32_t id, moonbit_bytes_t data, double ts);
extern moonbit_string_t mb_host_stream_next(int32_t id);
extern void mb_host_stream_codec(int32_t id, moonbit_string_t cmd, moonbit_bytes_t data);
extern void mb_host_stream_hevc(int32_t id, moonbit_bytes_t hvcc, int32_t w, int32_t h);
extern void mb_host_stream_av1(int32_t id, moonbit_bytes_t av1c, int32_t w, int32_t h);
extern void mb_host_stream_audio(int32_t id, moonbit_bytes_t data);
extern void mb_host_stream_pointer(int32_t id, moonbit_bytes_t png, double w, double h, double hx, double hy);
extern int32_t mb_host_stream_frame_shown(int32_t id, moonbit_bytes_t data, int32_t key, double ts, int32_t show);

// textref_native
extern void mb_host_ref_text(moonbit_string_t text, double size, int32_t weight, int32_t style,
                             double x, double base, int32_t color, double *out);
extern int32_t mb_host_ref_end(moonbit_string_t name);
extern int32_t mb_host_ref_frame(moonbit_string_t name);

// terminal_native
extern void mb_host_term_write(int32_t id, moonbit_bytes_t data);
extern moonbit_bytes_t mb_host_term_frame(int32_t id, int32_t flags);
extern moonbit_string_t mb_host_term_text(int32_t id, int32_t sel);
extern moonbit_bytes_t mb_host_term_mouse(int32_t id, int32_t action, int32_t button, int32_t mods,
                                          int32_t x, int32_t y, int32_t w, int32_t h, int32_t cw, int32_t ch);

// native_native
extern int32_t mb_host_native_call(moonbit_string_t name, moonbit_string_t params);
extern moonbit_string_t mb_host_native_result(int32_t id);
#ifdef __APPLE__
extern char *mb_host_native_take_result_utf8(int32_t id);
#endif

// custom GPU fragment shaders (apple_render.m, linux_render.c, android_host.c, win_render.cpp)
extern int32_t mb_host_shader_create(int32_t id, const char *msl, const char *glsl, const char *hlsl);
extern void mb_host_shader_destroy(int32_t id);
extern int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                                  const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                                  int32_t flags);

// live microphone amplitude & multi-band capture (apple_mic.h, linux_mic.h, win_mic.h, android_host.c)
extern int32_t mb_host_mic_start(int32_t bands);
extern void mb_host_mic_stop(void);
extern int32_t mb_host_mic_poll(double *out, int32_t max_len);

// device orientation / tilt stream (apple_tilt.h, linux_stream.c, win_stream.cpp, android_host.c)
extern int32_t mb_host_tilt_start(void);
extern void mb_host_tilt_stop(void);
extern int32_t mb_host_tilt_poll(double *out, int32_t max_len);

// MIDI 1.0 input, `sysex: false` (apple_midi.h, linux_midi.h, win_midi.h, android_host.c)
extern int32_t mb_host_midi_start(void);
extern void mb_host_midi_stop(void);
extern char *mb_host_midi_inputs(void);
extern int32_t mb_host_midi_open(const char *id);
extern void mb_host_midi_close(int32_t handle);
extern int32_t mb_host_midi_poll(double *out, int32_t max_len);

#ifndef INVAR_HOST_TEXT_ONLY
static char *pion_dup_cstr(const char *s, int64_t len) {
  if (!s || len <= 0) {
    char *empty = (char *)malloc(1);
    if (empty) empty[0] = '\0';
    return empty;
  }
  char *out = (char *)malloc((size_t)len + 1);
  if (!out) return NULL;
  memcpy(out, s, (size_t)len);
  out[len] = '\0';
  return out;
}

int32_t pion_host_shader_create(int32_t id, const char *msl, int64_t msl_len, const char *glsl, int64_t glsl_len,
                                const char *hlsl, int64_t hlsl_len) {
  char *c_msl = pion_dup_cstr(msl, msl_len);
  char *c_glsl = pion_dup_cstr(glsl, glsl_len);
  char *c_hlsl = pion_dup_cstr(hlsl, hlsl_len);
  int32_t ok = (c_msl && c_glsl && c_hlsl) ? mb_host_shader_create(id, c_msl, c_glsl, c_hlsl) : 0;
  free(c_msl);
  free(c_glsl);
  free(c_hlsl);
  return ok;
}

// `tex_ids` is a Pion `FixedArray[Int]`'s data: 4-byte compact slots (SPEC.md, `fixed_array_data_ptr`).
int32_t pion_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                             const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                             int32_t flags) {
  int32_t nt = n_tex > 4 ? 4 : (n_tex < 0 ? 0 : n_tex);
  int32_t tids[4] = {0, 0, 0, 0};
  if (nt > 0) {
    if (!tex_ids) return 0;
    for (int32_t i = 0; i < nt; i++) tids[i] = tex_ids[i];
  }
  return mb_host_shader_run(shader_id, target_layer_id, pw, ph, uniforms, n_uniforms, tids, nt, flags);
}

// The inputs as a malloc'd UTF-8 JSON array, handed to Pion (which frees it): never NULL.
void *pion_host_midi_inputs(void) {
  char *s = mb_host_midi_inputs();
  if (!s) s = pion_dup_cstr("[]", 2);
  return (void *)s;
}

int32_t pion_host_midi_open(const char *id, int64_t id_len) {
  char *c_id = pion_dup_cstr(id, id_len);
  if (!c_id) return 0;
  int32_t h = (c_id[0] != '\0' && strlen(c_id) == (size_t)id_len) ? mb_host_midi_open(c_id) : 0;
  free(c_id);
  return h;
}

// ---- Offscreen & event loop helpers ----

static int pion_offscreen_active = 0;

int32_t pion_host_init_offscreen(double w, double h, double scale) {
  int ok = mb_render_init_offscreen(w, h, scale);
  pion_offscreen_active = ok ? 1 : 0;
  return ok ? 1 : 0;
}

void pion_host_present(const float *buf, int32_t count, double r, double g, double b) {
  if (pion_offscreen_active) {
    mb_render_present(buf, count, r, g, b);
  } else {
    mb_host_present((float *)buf, count, r, g, b);
  }
}

int32_t pion_host_snapshot(const char *path, int64_t path_len) {
  if (!path || path_len <= 0) return 0;
  char *cpath = (char *)malloc((size_t)path_len + 1);
  if (!cpath) return 0;
  memcpy(cpath, path, (size_t)path_len);
  cpath[path_len] = '\0';
  int ok = mb_render_snapshot(cpath);
  free(cpath);
  return ok ? 1 : 0;
}

void pion_host_pump_main_loop(double ms) {
#ifdef __APPLE__
  double sec = ms > 0.0 ? ms / 1000.0 : 0.001;
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, sec, true);
#elif defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__)
  if (pion_offscreen_active) {
    mb_images_wait_decoded(ms > 0.0 ? ms : 1.0);
    mb_images_upload();
  } else if (ms > 0.0) {
    struct timespec ts;
    ts.tv_sec = (time_t)(ms / 1000.0);
    ts.tv_nsec = (long)((ms - (double)ts.tv_sec * 1000.0) * 1000000.0);
    if (ts.tv_nsec < 0) ts.tv_nsec = 0;
    nanosleep(&ts, NULL);
  }
#elif defined(_WIN32)
  // Deliver what is waiting on this thread's queue (decodes and other posted callbacks), then wait up to `ms` for more.
  DWORD until = GetTickCount() + (DWORD)(ms > 0.0 ? ms : 1.0);
  for (;;) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
      TranslateMessage(&msg);
      DispatchMessageW(&msg);
    }
    DWORD now = GetTickCount();
    if ((int32_t)(until - now) <= 0) break;
    MsgWaitForMultipleObjects(0, NULL, FALSE, until - now, QS_ALLINPUT);
  }
#else
  (void)ms;
#endif
}

// ---- Run callback bridge ----

typedef void (*pion_text_cb_fn)(int32_t, int32_t, const char *, int32_t, int32_t);
static pion_text_cb_fn pion_text_cb = NULL;

static void pion_text_trampoline(int32_t wid, int32_t kind, moonbit_string_t s, int32_t a, int32_t b) {
  if (!pion_text_cb) {
    if (s) moonbit_decref(s);
    return;
  }
  int64_t utf8_len = 0;
  char *buf = mb_str_to_utf8_buf(s, &utf8_len);
  if (s) moonbit_decref(s);
  pion_text_cb(wid, kind, buf ? buf : "", a, b);
  free(buf);
}

void pion_host_run(const char *title, int64_t title_len, mb_frame_fn frame, mb_pointer_fn pointer,
                   mb_wheel_fn wheel, mb_key_fn key, pion_text_cb_fn text_cb) {
  pion_offscreen_active = 0;
  pion_text_cb = text_cb;
  moonbit_string_t mt = pion_mb_str_from_utf8(title, title_len);
  mb_host_run(mt, frame, pointer, wheel, key, pion_text_trampoline);
  moonbit_decref(mt);
}

void pion_host_embed_start(mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel,
                           mb_key_fn key, pion_text_cb_fn text_cb) {
  pion_offscreen_active = 0;
  pion_text_cb = text_cb;
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
  mb_embed_start(frame, pointer, wheel, key, pion_text_trampoline);
#else
  (void)frame; (void)pointer; (void)wheel; (void)key;
#endif
}

int32_t pion_host_embed_attach(void *parent_view, int32_t clear_bg) {
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
  return mb_embed_attach(parent_view, clear_bg);
#else
  (void)parent_view; (void)clear_bg;
  return -1;
#endif
}

// (embed_flags.h's flags; no embedded surface on any other host: -1, and nothing to change)
int32_t pion_host_embed_attach_ex(void *parent_view, int32_t clear_bg, int32_t flags) {
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
  return mb_embed_attach_ex(parent_view, clear_bg, flags);
#else
  (void)parent_view; (void)clear_bg; (void)flags;
  return -1;
#endif
}

void pion_host_embed_set_flags(int32_t wid, int32_t flags) {
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
  mb_embed_set_flags(wid, flags);
#else
  (void)wid; (void)flags;
#endif
}

int32_t pion_host_embed_attach_texture(int32_t pw, int32_t ph, double scale, int32_t clear_bg) {
#if defined(_WIN32)
  return mb_embed_attach_texture(pw, ph, scale, clear_bg);
#else
  (void)pw; (void)ph; (void)scale; (void)clear_bg;
  return -1;
#endif
}

void pion_host_embed_detach(int32_t wid) {
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
  mb_embed_detach(wid);
#else
  (void)wid;
#endif
}

void *pion_host_embed_view(int32_t wid) {
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
  return mb_embed_view(wid);
#else
  (void)wid;
  return NULL;
#endif
}

void *pion_host_embed_container(int32_t wid) {
#if (defined(__APPLE__) && !TARGET_OS_IPHONE) || defined(_WIN32)
  return mb_embed_container(wid);
#else
  (void)wid;
  return NULL;
#endif
}

void pion_host_embed_tick(void) {
#if defined(_WIN32)
  mb_embed_tick();
#endif
}

void pion_host_embed_set_host_pump(int32_t active) {
#if defined(_WIN32)
  mb_embed_set_host_pump(active != 0 ? 1 : 0);
#else
  (void)active;
#endif
}

int32_t pion_host_embed_set_capture_owner(int32_t wid, void *top_level_hwnd) {
#if defined(_WIN32)
  return mb_embed_set_capture_owner(wid, top_level_hwnd);
#else
  (void)wid; (void)top_level_hwnd;
  return 0;
#endif
}

// ---- Marks turned by the system's compositor (@hostapi.spin_layers_*, apple_spin.h) ----

// Apple's windows turn them (mac_app.m, ios_app.m); no other host does, nor an offscreen run (its pictures are read back
// from the renderer alone).
#ifdef __APPLE__
extern int32_t mb_host_spin_layers_able(void);
extern void mb_host_spin_layers_begin(void);
extern int32_t mb_host_spin_layers_put(int32_t key, int64_t hash, const double *geo, int32_t clockwise,
                                       const float *inst, int32_t count);
extern void mb_host_spin_layers_end(void);
#endif

int32_t pion_host_spin_layers_able(void) {
#ifdef __APPLE__
  return pion_offscreen_active ? 0 : mb_host_spin_layers_able();
#else
  return 0;
#endif
}

void pion_host_spin_layers_begin(void) {
#ifdef __APPLE__
  if (!pion_offscreen_active) mb_host_spin_layers_begin();
#endif
}

int32_t pion_host_spin_layers_put(int32_t key, int64_t hash, const double *geo, int32_t clockwise, const float *inst,
                                  int32_t count) {
#ifdef __APPLE__
  if (pion_offscreen_active || !geo || !inst || count <= 0) return 0;
  return mb_host_spin_layers_put(key, hash, geo, clockwise, inst, count);
#else
  (void)key, (void)hash, (void)geo, (void)clockwise, (void)inst, (void)count;
  return 0;
#endif
}

void pion_host_spin_layers_end(void) {
#ifdef __APPLE__
  if (!pion_offscreen_active) mb_host_spin_layers_end();
#endif
}

#endif

// ---- Text & Glyph Atlas bridges ----

// Stack-backed temporary MoonBit UTF-16 string for synchronous non-retaining FFI calls (shape, text_key).
// UTF-16 unit count is always <= UTF-8 byte count, so byte_len <= PION_U16_STACK_MAX always fits in 1 pass.
#define PION_U16_STACK_MAX 512
typedef struct {
  uint32_t hdr[2];
  uint16_t data[PION_U16_STACK_MAX + 1];
} pion_u16_stack_t;
typedef char pion_u16_stack_offset_check[(offsetof(pion_u16_stack_t, data) == 8) ? 1 : -1];

// Reuse the usual 256 KiB shape scratch to avoid Android Bionic Scudo's secondary mmap/munmap
// path. Larger shapes, like concurrent or reentrant calls, own their buffer for one call only.
#define PION_SHAPE_KEPT (4 * 8192)
#ifdef _MSC_VER
static volatile long pion_shape_out_busy = 0;
static int pion_shape_out_try_acquire(void) { return _InterlockedExchange(&pion_shape_out_busy, 1) == 0; }
static void pion_shape_out_release(void) { _InterlockedExchange(&pion_shape_out_busy, 0); }
#else
static int pion_shape_out_busy = 0;
static int pion_shape_out_try_acquire(void) { return __atomic_exchange_n(&pion_shape_out_busy, 1, __ATOMIC_ACQUIRE) == 0; }
static void pion_shape_out_release(void) { __atomic_store_n(&pion_shape_out_busy, 0, __ATOMIC_RELEASE); }
#endif
static uint32_t *pion_shape_out_hdr = NULL;
static int32_t pion_shape_out_cap = 0;

int32_t pion_host_shape(const char *utf8, int64_t utf8_len, double size, int32_t weight, int32_t style,
                        double *out, int32_t out_doubles) {
  if (!out || out_doubles < 4) return 0;
  pion_u16_stack_t stk;
  moonbit_string_t s;
  int s_heap = 0;
  if (!utf8 || utf8_len <= 0) {
    stk.hdr[0] = 0;
    stk.hdr[1] = 2;
    stk.data[0] = 0;
    s = stk.data;
  } else if (utf8_len <= PION_U16_STACK_MAX) {
    int32_t u16_len = pion_utf8_to_u16_buf(utf8, utf8_len, stk.data, PION_U16_STACK_MAX);
    stk.hdr[0] = (uint32_t)u16_len;
    stk.hdr[1] = 2;
    s = stk.data;
  } else {
    s = pion_mb_str_from_utf8(utf8, utf8_len);
    if (!s) return 0;
    s_heap = 1;
  }
  double *mb_out = NULL;
  int used_scratch = 0;
  // A segment can be much shorter than its paragraph's output buffer. Every row consumes
  // at least one UTF-16 unit. Bound the product by out_doubles before multiplying.
  if (out_doubles > PION_SHAPE_KEPT) {
    int32_t units = Moonbit_array_length(s);
    if (units <= PION_SHAPE_KEPT / 4) out_doubles = PION_SHAPE_KEPT;
    else if (units < out_doubles / 4) out_doubles = 4 * units;
  }
  if (out_doubles <= PION_SHAPE_KEPT && pion_shape_out_try_acquire()) {
    if (out_doubles > pion_shape_out_cap) {
      size_t total = 8 + ((size_t)out_doubles + 1) * sizeof(double);
      uint32_t *next = (uint32_t *)malloc(total);
      if (!next) {
        pion_shape_out_release();
        if (s_heap) moonbit_decref(s);
        return 0;
      }
      free(pion_shape_out_hdr);
      pion_shape_out_hdr = next;
      pion_shape_out_cap = out_doubles;
    }
    pion_shape_out_hdr[0] = (uint32_t)out_doubles;
    pion_shape_out_hdr[1] = 2;
    mb_out = (double *)(pion_shape_out_hdr + 2);
    used_scratch = 1;
  } else {
    if ((size_t)out_doubles <= (SIZE_MAX - 8) / sizeof(double) - 1)
      mb_out = (double *)mb_alloc_uninit(out_doubles, sizeof(double));
    if (!mb_out) {
      if (s_heap) moonbit_decref(s);
      return 0;
    }
  }
  int32_t k = mb_host_shape(s, size, weight, style, mb_out);
  if (k > 0) {
    int32_t copy_n = k * 4;
    if (copy_n > out_doubles) copy_n = out_doubles;
    memcpy(out, mb_out, (size_t)copy_n * sizeof(double));
  }
  if (used_scratch) {
    pion_shape_out_release();
  } else {
    moonbit_decref(mb_out);
  }
  if (s_heap) moonbit_decref(s);
  return k;
}

// hostapi::shape_detached's shaper (invar_hostapi_call_native_shape, on any thread): the words as a MoonBit string on
// this thread's stack (or heap, long ones), the host's mb_host_shape_detached writing straight into `out`.
static int32_t pion_host_shape_detached(const char *utf8, int64_t utf8_len, double size, int32_t weight, int32_t style,
                                        double *out, int32_t out_cap, int32_t expected_gen) {
  if (!out || out_cap < 4) return -1;
  if (!utf8 || utf8_len <= 0) return 0;
  pion_u16_stack_t stk;
  moonbit_string_t s;
  int s_heap = 0;
  if (utf8_len <= PION_U16_STACK_MAX) {
    int32_t u16_len = pion_utf8_to_u16_buf(utf8, utf8_len, stk.data, PION_U16_STACK_MAX);
    stk.hdr[0] = (uint32_t)u16_len;
    stk.hdr[1] = 2;
    s = stk.data;
  } else {
    s = pion_mb_str_from_utf8(utf8, utf8_len);
    if (!s) return -1;
    s_heap = 1;
  }
  int32_t k = mb_host_shape_detached(s, size, weight, style, out, out_cap, expected_gen);
  if (s_heap) moonbit_decref(s);
  return k;
}

void *mb_host_shape_detached_ptr(void) {
  return mb_host_shape_detached_able() ? (void *)(uintptr_t)pion_host_shape_detached : NULL;
}

static int32_t pion_bbox(const char *utf8, int64_t utf8_len, double size, int32_t weight, int32_t style,
                                        double *out, int32_t out_cap, int32_t expected_gen, int detached) {
  if (!out || out_cap < 7) return -1;
  if (!utf8 && utf8_len > 0) return -1;
  pion_u16_stack_t stk;
  moonbit_string_t s;
  int s_heap = 0;
  if (utf8_len <= PION_U16_STACK_MAX) {
    int32_t u16_len = pion_utf8_to_u16_buf(utf8, utf8_len, stk.data, PION_U16_STACK_MAX);
    stk.hdr[0] = (uint32_t)u16_len;
    stk.hdr[1] = 2;
    s = stk.data;
  } else {
    s = pion_mb_str_from_utf8(utf8, utf8_len);
    if (!s) return -1;
    s_heap = 1;
  }
  int32_t k = detached ? mb_host_glyph_ink_bbox_detached(s, size, weight, style, out, out_cap, expected_gen)
                       : mb_host_glyph_ink_bbox(s, size, weight, style, out, out_cap);
  if (s_heap) moonbit_decref(s);
  return k;
}

int32_t pion_host_glyph_ink_bbox(const char *text, int64_t len, double size, int32_t weight, int32_t style,
                                 double *out, int32_t cap) {
  return pion_bbox(text, len, size, weight, style, out, cap, 0, 0);
}

static int32_t pion_host_glyph_ink_bbox_detached(const char *text, int64_t len, double size, int32_t weight,
                                                 int32_t style, double *out, int32_t cap, int32_t gen) {
  return pion_bbox(text, len, size, weight, style, out, cap, gen, 1);
}

void *mb_host_glyph_ink_bbox_detached_ptr(void) {
  return mb_host_glyph_ink_bbox_detached_able() ? (void *)(uintptr_t)pion_host_glyph_ink_bbox_detached : NULL;
}

int32_t pion_host_text_key(const char *utf8, int64_t utf8_len, double size, int32_t weight, int32_t style) {
  pion_u16_stack_t stk;
  moonbit_string_t s;
  int s_heap = 0;
  if (!utf8 || utf8_len <= 0) {
    stk.hdr[0] = 0;
    stk.hdr[1] = 2;
    stk.data[0] = 0;
    s = stk.data;
  } else if (utf8_len <= PION_U16_STACK_MAX) {
    int32_t u16_len = pion_utf8_to_u16_buf(utf8, utf8_len, stk.data, PION_U16_STACK_MAX);
    stk.hdr[0] = (uint32_t)u16_len;
    stk.hdr[1] = 2;
    s = stk.data;
  } else {
    s = pion_mb_str_from_utf8(utf8, utf8_len);
    if (!s) return -1;
    s_heap = 1;
  }
  int32_t r = mb_host_text_key(s, size, weight, style);
  if (s_heap) moonbit_decref(s);
  return r;
}

// `Array[Byte]` is a packed `uint8_t` buffer (element stride 1), not 8-byte slots.
int32_t pion_host_glyph_picture(int32_t key, uint8_t *out, int32_t out_len) {
  if (!out || out_len <= 0) return 0;
  moonbit_bytes_t mb_out = moonbit_make_bytes(out_len, 0);
  if (!mb_out) return 0;
  int32_t ok = mb_host_glyph_picture(key, mb_out);
  if (ok == 1) memcpy(out, mb_out, (size_t)out_len);
  moonbit_decref(mb_out);
  return ok;
}

int32_t pion_host_atlas_put(int32_t x, int32_t y, int32_t w, int32_t h, const uint8_t *px, int32_t px_len) {
  if (!px || px_len <= 0) return 0;
  moonbit_bytes_t mb_px = (moonbit_bytes_t)mb_alloc_uninit(px_len, sizeof(uint8_t));
  if (!mb_px) return 0;
  memcpy(mb_px, px, (size_t)px_len);
  mb_px[px_len] = 0;
  int32_t ok = mb_host_atlas_put(x, y, w, h, mb_px);
  moonbit_decref(mb_px);
  return ok;
}

// `keys` is a Pion `FixedArray[Int]`'s data: 4-byte compact slots (SPEC.md, `fixed_array_data_ptr`).
void pion_host_glyphs_ahead(int32_t *keys, int32_t n) {
  if (!keys || n <= 0) return;
  mb_host_glyphs_ahead(keys, n);
}

int32_t pion_host_face_add(int32_t face, const char *path, int64_t path_len, int32_t weight) {
  moonbit_string_t mp = pion_mb_str_from_utf8(path, path_len);
  int32_t r = mb_host_face_add(face, mp, weight);
  moonbit_decref(mp);
  return r;
}

int32_t pion_host_face_add_bytes(int32_t face, const uint8_t *data, int64_t len, int32_t weight) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  int32_t r = mb_host_face_add_bytes(face, mb, weight);
  moonbit_decref(mb);
  return r;
}

int32_t pion_host_face_add_family(int32_t face, const char *family, int64_t family_len) {
  moonbit_string_t mf = pion_mb_str_from_utf8(family, family_len);
  int32_t r = mb_host_face_add_family(face, mf);
  moonbit_decref(mf);
  return r;
}

void *pion_host_local_font_families(void) {
  return mb_str_to_pion(mb_host_local_font_families());
}

void pion_host_face_set_ligatures(int32_t face, int32_t on) {
  mb_host_face_set_ligatures(face, on);
}

void pion_host_face_set_features(int32_t face, int32_t declared, const char *spec, int64_t spec_len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(spec, spec_len);
  mb_host_face_set_features(face, declared, ms);
  moonbit_decref(ms);
}

void pion_host_face_set_fallback(int32_t face, int32_t fallback) {
  mb_host_face_set_fallback(face, fallback);
}

void *pion_host_local_font_info(void) {
#ifdef INVAR_HOST_LOCAL_FONT_INFO
  return mb_str_to_pion(mb_host_local_font_info());
#else
  char *empty = (char *)malloc(1);
  if (empty) empty[0] = '\0';
  return (void *)empty;
#endif
}

#ifndef INVAR_HOST_TEXT_ONLY
// ---- IME, Clipboard, Log, Perf, Env, Drive, A11y, Share, Update, Window, App ----

void pion_host_text_menu_own(const char *words, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(words, len);
  mb_host_text_menu_own(ms);
  moonbit_decref(ms);
}

void pion_host_selected_text(const char *text, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(text, len);
  mb_host_selected_text(ms);
  moonbit_decref(ms);
}

void pion_host_set_ime(int32_t active, double x, double y, double w, double h,
                       const char *text, int64_t text_len, int32_t a, int32_t b) {
  moonbit_string_t ms = pion_mb_str_from_utf8(text, text_len);
  mb_host_set_ime(active, x, y, w, h, ms, a, b);
  moonbit_decref(ms);
}

#if defined(_WIN32) || (defined(__APPLE__) && !TARGET_OS_IPHONE) || (defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__))
#include "clipboard_files.h"
int32_t pion_host_clipboard_files_start(const char *paths, int64_t len, int32_t count, int64_t expected) {
  return file_copy_start(paths, len, count, expected);
}
int32_t pion_host_clipboard_files_take(void) { return file_copy_take(); }
#else
int32_t pion_host_clipboard_files_start(const char *paths, int64_t len, int32_t count, int64_t expected) {
  (void)paths; (void)len; (void)count; (void)expected;
  return 0;
}
int32_t pion_host_clipboard_files_take(void) { return 0; }
#endif

void pion_host_clipboard_set(const char *s, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(s, len);
  if (!ms) return;
  mb_host_clipboard_set(ms);
  moonbit_decref(ms);
}

// Words on the clipboard, and whether the host put them there (@hostapi.clipboard_set_then): 1 put, 0 not.
int32_t pion_host_clipboard_set_result(const char *s, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(s, len);
  if (!ms) return 0;
  int32_t put = mb_host_clipboard_set_result(ms);
  moonbit_decref(ms);
  return put ? 1 : 0;
}

void pion_host_clipboard_set_html(const char *text, int64_t text_len, const char *html, int64_t html_len) {
  moonbit_string_t mt = pion_mb_str_from_utf8(text, text_len);
  if (!mt) return;
  moonbit_string_t mh = pion_mb_str_from_utf8(html, html_len);
  if (!mh) {
    mb_host_clipboard_set(mt);
    moonbit_decref(mt);
    return;
  }
  mb_host_clipboard_set_html(mt, mh);
  moonbit_decref(mt);
  moonbit_decref(mh);
}

int32_t pion_host_clipboard_set_html_result(const char *text, int64_t text_len, const char *html, int64_t html_len) {
  moonbit_string_t mt = pion_mb_str_from_utf8(text, text_len);
  if (!mt) return 0;
  moonbit_string_t mh = pion_mb_str_from_utf8(html, html_len);
  if (!mh) {
    moonbit_decref(mt);
    return 0;
  }
  int32_t put = mb_host_clipboard_set_html_result(mt, mh);
  moonbit_decref(mt);
  moonbit_decref(mh);
  return put ? 1 : 0;
}

void pion_host_clipboard_image(const uint8_t *data, int64_t len) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  mb_host_clipboard_image(mb);
  moonbit_decref(mb);
}

// A picture on the clipboard, and whether the host put it there (@hostapi.clipboard_set_image_then): 1 put, 0 not
// (no bytes, too many to copy, or the host refused or could not read them).
int32_t pion_host_clipboard_image_result(const uint8_t *data, int64_t len) {
  if (!data || len <= 0 || len > INT32_MAX) return 0;
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  if (!mb) return 0;
  int32_t put = mb_host_clipboard_image_result(mb);
  moonbit_decref(mb);
  return put ? 1 : 0;
}

void pion_host_clipboard_secret(const char *s, int64_t len, double clear_ms) {
  moonbit_string_t ms = pion_mb_str_from_utf8(s, len);
  if (!ms) return;
  mb_host_clipboard_secret(ms, clear_ms);
  moonbit_decref(ms);
}

// A secret on the clipboard, and whether the host put it there (@hostapi.clipboard_set_secret_then): 1 put, 0 not.
int32_t pion_host_clipboard_secret_result(const char *s, int64_t len, double clear_ms) {
  moonbit_string_t ms = pion_mb_str_from_utf8(s, len);
  if (!ms) return 0;
  int32_t put = mb_host_clipboard_secret_result(ms, clear_ms);
  moonbit_decref(ms);
  return put ? 1 : 0;
}

// Async-capable clipboard write confirmation entry points for `clipboard_set*_then`:
// returns 0 (sync failure), 1 (sync success), or 2 (pending; delivered later via MB_OUTSIDE_CLIP_WRITE on iOS and HarmonyOS).
int32_t pion_host_clipboard_set_result_async(const char *s, int64_t len, int32_t req_id) {
#if defined(__OHOS__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
  moonbit_string_t ms = pion_mb_str_from_utf8(s, len);
  if (!ms) return 0;
  int32_t state = mb_host_clipboard_set_result_async(ms, req_id);
  moonbit_decref(ms);
  return state;
#else
  (void)req_id;
  return pion_host_clipboard_set_result(s, len);
#endif
}

int32_t pion_host_clipboard_set_html_result_async(const char *text, int64_t text_len, const char *html,
                                                  int64_t html_len, int32_t req_id) {
#if defined(__OHOS__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
  moonbit_string_t mt = pion_mb_str_from_utf8(text, text_len);
  if (!mt) return 0;
  moonbit_string_t mh = pion_mb_str_from_utf8(html, html_len);
  if (!mh) {
    moonbit_decref(mt);
    return 0;
  }
  int32_t state = mb_host_clipboard_set_html_result_async(mt, mh, req_id);
  moonbit_decref(mt);
  moonbit_decref(mh);
  return state;
#else
  (void)req_id;
  return pion_host_clipboard_set_html_result(text, text_len, html, html_len);
#endif
}

int32_t pion_host_clipboard_image_result_async(const uint8_t *data, int64_t len, int32_t req_id) {
#if defined(__OHOS__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
  if (!data || len <= 0 || len > INT32_MAX) return 0;
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  if (!mb) return 0;
  int32_t state = mb_host_clipboard_image_result_async(mb, req_id);
  moonbit_decref(mb);
  return state;
#else
  (void)req_id;
  return pion_host_clipboard_image_result(data, len);
#endif
}

int32_t pion_host_clipboard_secret_result_async(const char *s, int64_t len, double clear_ms, int32_t req_id) {
#if defined(__APPLE__) && TARGET_OS_IPHONE
  moonbit_string_t ms = pion_mb_str_from_utf8(s, len);
  if (!ms) return 0;
  int32_t state = mb_host_clipboard_secret_result_async(ms, clear_ms, req_id);
  moonbit_decref(ms);
  return state;
#else
  (void)req_id;
  return pion_host_clipboard_secret_result(s, len, clear_ms);
#endif
}

void pion_host_log(const char *s, int64_t len) {
#if (defined(__APPLE__) && (!defined(TARGET_OS_IPHONE) || !TARGET_OS_IPHONE)) || (defined(__linux__) && !defined(__ANDROID__) && !defined(__OHOS__))
  // macOS & Linux desktop `mb_host_log` write UTF-8 + '\n' to stdout and flush; writing directly
  // under `flockfile(stdout)` avoids UTF-16 roundtrips and ObjC autorelease pools on worker threads.
  flockfile(stdout);
  if (s && len > 0) fwrite(s, 1, (size_t)len, stdout);
  fputc('\n', stdout);
  fflush(stdout);
  funlockfile(stdout);
#else
  moonbit_string_t ms = pion_mb_str_from_utf8(s, len);
  if (!ms) return;
  mb_host_log(ms);
  moonbit_decref(ms);
#endif
}

void *mb_host_log_ptr(void) {
  return (void *)(uintptr_t)pion_host_log;
}

void pion_host_frame_awaiting(int32_t awaiting, const char *what, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(what, len);
  mb_host_frame_awaiting(awaiting, ms);
  moonbit_decref(ms);
}

void pion_host_perf_line(const char *line, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(line, len);
  mb_host_perf_line(ms);
  moonbit_decref(ms);
}

void *pion_host_perf_where(void) {
  return mb_str_to_pion(mb_host_perf_where());
}

int32_t pion_host_reveal_file(const char *path, int64_t len, int32_t go) {
  moonbit_string_t ms = pion_mb_str_from_utf8(path, len);
  int32_t r = mb_host_reveal_file(ms, go);
  moonbit_decref(ms);
  return r;
}

void *pion_host_perf_read(void) {
  return mb_bytes_to_pion(mb_host_perf_read());
}

void *pion_host_env(const char *name, int64_t len) {
#if defined(__APPLE__) || (defined(__linux__) && !defined(__ANDROID__))
  if (!name || len <= 0) return NULL;
  if (len < 256 && memchr(name, '\0', (size_t)len) == NULL) {
    char key[256];
    memcpy(key, name, (size_t)len);
    key[len] = '\0';
    const char *v = invar_getenv(key);  // (invar_env.h)
    if (!v || !v[0]) return NULL;
    size_t vn = strlen(v);
    char *out = (char *)malloc(vn + 1);
    if (!out) return NULL;
    memcpy(out, v, vn + 1);
    return (void *)out;
  }
#endif
  moonbit_string_t ms = pion_mb_str_from_utf8(name, len);
  moonbit_string_t r = mb_host_env(ms);
  moonbit_decref(ms);
  return mb_str_to_pion(r);
}

int32_t pion_host_drive(int32_t kind, const char *text, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(text, len);
  int32_t r = mb_host_drive(kind, ms);
  moonbit_decref(ms);
  return r;
}

void pion_host_a11y_tree(const char *s, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(s, len);
  mb_host_a11y_tree(ms);
  moonbit_decref(ms);
}

int32_t pion_host_share(const char *text, int64_t text_len, const char *name, int64_t name_len,
                        const char *mime, int64_t mime_len, const uint8_t *data, int64_t data_len) {
  moonbit_string_t mt = pion_mb_str_from_utf8(text, text_len);
  moonbit_string_t mn = pion_mb_str_from_utf8(name, name_len);
  moonbit_string_t mm = pion_mb_str_from_utf8(mime, mime_len);
  moonbit_bytes_t md = pion_mb_bytes_from_raw(data, data_len);
  int32_t r = mb_host_share(mt, mn, mm, md);
  moonbit_decref(mt);
  moonbit_decref(mn);
  moonbit_decref(mm);
  moonbit_decref(md);
  return r;
}

void *pion_host_shared_in(void) {
  return mb_str_to_pion(mb_host_shared_in());
}

void *pion_host_shared_in_file(int32_t i) {
  return mb_bytes_to_pion(mb_host_shared_in_file(i));
}

double pion_host_word_at(const char *text, int64_t len, int32_t off) {
  moonbit_string_t ms = pion_mb_str_from_utf8(text, len);
  double r = mb_host_word_at(ms, off);
  moonbit_decref(ms);
  return r;
}

int32_t pion_host_open_url(const char *url, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(url, len);
  int32_t r = mb_host_open_url(ms);
  moonbit_decref(ms);
  return r;
}

int32_t pion_host_open_tab(const char *url, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(url, len);
  int32_t r = mb_host_open_tab(ms);
  moonbit_decref(ms);
  return r;
}

void pion_host_close_tab(void) {
  mb_host_close_tab();
}

void pion_host_hold_words(const char *ch, int64_t ch_len, const char *ti, int64_t ti_len,
                          const char *bo, int64_t bo_len) {
  moonbit_string_t mc = pion_mb_str_from_utf8(ch, ch_len);
  moonbit_string_t mt = pion_mb_str_from_utf8(ti, ti_len);
  moonbit_string_t mb = pion_mb_str_from_utf8(bo, bo_len);
  mb_host_hold_words(mc, mt, mb);
  moonbit_decref(mc);
  moonbit_decref(mt);
  moonbit_decref(mb);
}

void pion_host_update_fetch(const char *url, int64_t url_len, const char *sha, int64_t sha_len,
                            double size, const char *name, int64_t name_len, int32_t now_flag,
                            const char *delta, int64_t delta_len) {
  moonbit_string_t mu = pion_mb_str_from_utf8(url, url_len);
  moonbit_string_t ms = pion_mb_str_from_utf8(sha, sha_len);
  moonbit_string_t mn = pion_mb_str_from_utf8(name, name_len);
  moonbit_string_t md = pion_mb_str_from_utf8(delta, delta_len);
  mb_host_update_fetch(mu, ms, size, mn, now_flag, md);
  moonbit_decref(mu);
  moonbit_decref(ms);
  moonbit_decref(mn);
  moonbit_decref(md);
}

void pion_host_update_apply(const char *said, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(said, len);
  mb_host_update_apply(ms);
  moonbit_decref(ms);
}

void *pion_host_update_state(void) {
  return mb_str_to_pion(mb_host_update_state());
}

int32_t pion_host_install_package_begin(const char *name, int64_t name_len) {
  moonbit_string_t mn = pion_mb_str_from_utf8(name, name_len);
  int32_t r = mb_host_install_package_begin(mn);
  moonbit_decref(mn);
  return r;
}

int32_t pion_host_install_package_append(int32_t id, const uint8_t *data, int64_t len) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  int32_t r = mb_host_install_package_append(id, mb);
  moonbit_decref(mb);
  return r;
}

int32_t pion_host_share_begin(const char *name, int64_t name_len, const char *mime, int64_t mime_len) {
  moonbit_string_t mn = pion_mb_str_from_utf8(name, name_len);
  moonbit_string_t mm = pion_mb_str_from_utf8(mime, mime_len);
  int32_t r = mb_host_share_begin(mn, mm);
  moonbit_decref(mn);
  moonbit_decref(mm);
  return r;
}

int32_t pion_host_share_append(int32_t id, const uint8_t *data, int64_t len) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  int32_t r = mb_host_share_append(id, mb);
  moonbit_decref(mb);
  return r;
}

void pion_host_install_package(const char *name, int64_t name_len, const uint8_t *data, int64_t data_len) {
  moonbit_string_t mn = pion_mb_str_from_utf8(name, name_len);
  moonbit_bytes_t md = pion_mb_bytes_from_raw(data, data_len);
  mb_host_install_package(mn, md);
  moonbit_decref(mn);
  moonbit_decref(md);
}

int32_t pion_host_window_open(const char *what, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(what, len);
  int32_t r = mb_host_window_open(ms);
  moonbit_decref(ms);
  return r;
}

int32_t pion_host_window_front(const char *what, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(what, len);
  int32_t r = mb_host_window_front(ms);
  moonbit_decref(ms);
  return r;
}

int32_t pion_host_windows(int32_t op, int32_t wid, const char *what, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(what, len);
  int32_t r = mb_host_windows(op, wid, ms);
  moonbit_decref(ms);
  return r;
}

void pion_host_menu_setup(const char *json, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(json, len);
  mb_host_menu_setup(ms);
  moonbit_decref(ms);
}

void pion_host_tray_set_lines(const char *top, int64_t top_len, const char *bottom, int64_t bottom_len) {
#if defined(__APPLE__) && TARGET_OS_OSX
  mb_host_tray_set_lines(top, top_len, bottom, bottom_len);
#else
  (void)top;
  (void)top_len;
  (void)bottom;
  (void)bottom_len;
#endif
}

int32_t pion_host_tray_update(const char *json, int64_t len) {
  return mb_host_tray_update(json, len);
}

void *pion_host_tray_place(void) {
  return mb_str_to_pion(mb_host_tray_place());
}

void *pion_host_app_said(const char *name, int64_t len) {
  char *utf8_out = NULL;
  size_t n = (name && len > 0) ? (size_t)len : 0;
  if (invar_host_app_said_utf8(name ? name : "", n, invar_utf8_sink_copy, &utf8_out)) {
    if (!utf8_out) {
      utf8_out = (char *)malloc(1);
      if (utf8_out) utf8_out[0] = '\0';
    }
    return (void *)utf8_out;
  }
  moonbit_string_t ms = pion_mb_str_from_utf8(name, len);
  moonbit_string_t r = mb_host_app_said(ms);
  moonbit_decref(ms);
  return mb_str_to_pion(r);
}

void pion_host_app_tell(const char *name, int64_t name_len, const char *arg, int64_t arg_len) {
  size_t nn = (name && name_len > 0) ? (size_t)name_len : 0;
  size_t an = (arg && arg_len > 0) ? (size_t)arg_len : 0;
  if (invar_host_app_tell_utf8(name ? name : "", nn, arg ? arg : "", an)) {
    return;
  }
  moonbit_string_t mn = pion_mb_str_from_utf8(name, name_len);
  moonbit_string_t ma = pion_mb_str_from_utf8(arg, arg_len);
  mb_host_app_tell(mn, ma);
  moonbit_decref(mn);
  moonbit_decref(ma);
}

void pion_host_set_site_name(const char *name, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(name, len);
  mb_host_set_site_name(ms);
  moonbit_decref(ms);
}

// ---- Images & Drawn Pixels ----

int32_t pion_host_image_load(const char *src, int64_t len, int32_t max_px) {
  moonbit_string_t ms = pion_mb_str_from_utf8(src, len);
  int32_t r = mb_host_image_load(ms, max_px);
  moonbit_decref(ms);
  return r;
}

int32_t pion_host_image_load_bytes(const uint8_t *data, int64_t len, int32_t max_px) {
  return mb_host_image_load_raw_bytes(data, len > 0 ? (size_t)len : 0u, max_px);
}

int32_t pion_host_image_pixels(int32_t id, uint8_t *out, int32_t out_len) {
  if (!out || out_len <= 0) return 0;
  moonbit_bytes_t mb_out = moonbit_make_bytes(out_len, 0);
  if (!mb_out) return 0;
  int32_t ok = mb_host_image_pixels(id, mb_out);
  if (ok == 1) memcpy(out, mb_out, (size_t)out_len);
  moonbit_decref(mb_out);
  return ok;
}

int32_t pion_host_drawn_pixels(int32_t x, int32_t y, int32_t w, int32_t h, uint8_t *out, int32_t out_len) {
  if (!out || out_len <= 0 || w <= 0 || h <= 0) return 0;
  int64_t need = (int64_t)w * (int64_t)h * 4;
  if ((int64_t)out_len < need) return 0;
  moonbit_bytes_t mb_out = moonbit_make_bytes((int32_t)need, 0);
  if (!mb_out) return 0;
  int32_t ok = mb_render_drawn_pixels(x, y, w, h, mb_out);
  if (ok == 1) memcpy(out, mb_out, (size_t)need);
  moonbit_decref(mb_out);
  return ok;
}

int32_t pion_host_drawn_pixels_of(const float *inst, int32_t count, double r, double g, double b,
                                  double scale, int32_t w, int32_t h, uint8_t *out, int32_t out_len) {
  if (!out || out_len <= 0 || w <= 0 || h <= 0) return 0;
  int64_t need = (int64_t)w * (int64_t)h * 4;
  if ((int64_t)out_len < need) return 0;
  moonbit_bytes_t mb_out = moonbit_make_bytes((int32_t)need, 0);
  if (!mb_out) return 0;
  int32_t ok = mb_render_pixels_of(inst, count, r, g, b, scale, w, h, mb_out);
  if (ok == 1) memcpy(out, mb_out, (size_t)need);
  moonbit_decref(mb_out);
  return ok;
}

// ---- Browser login, Passwords, Autofill, Passkeys, Pick, Keep, Gallery, Charset, Marks, Notices, Nav ----

#if defined(__ANDROID__) || (defined(__APPLE__) && TARGET_OS_IPHONE)
#include <pthread.h>
#include "url_parts.h"

// The browser replies on the main thread. Transfer ownership to the polling
// frame under the lock, without entering the runtime from a browser callback.
static pthread_mutex_t auth_lock = PTHREAD_MUTEX_INITIALIZER;
static uintptr_t auth_generation;
static char *auth_reply;
static int auth_failed;

static void auth_completed(const char *url, const char *error, void *ctx) {
  pthread_mutex_lock(&auth_lock);
  if ((uintptr_t)ctx == auth_generation) {
    int ok = url && *url;
    auth_failed = !ok;
    free(auth_reply);
    auth_reply = strdup(ok ? url : ((error && *error) ? error : "failed"));
  }
  pthread_mutex_unlock(&auth_lock);
}

int32_t pion_host_web_auth_start(const char *url, int64_t len, const char *scheme, int64_t n) {
  if (len <= 0 || n <= 0) return 0;
  char *u = pion_dup_cstr(url, len);
  char *s = pion_dup_cstr(scheme, n);
  char host[256];
  if (!u || !s || strlen(u) != (size_t)len || strlen(s) != (size_t)n || !mb_url_host(u, host, sizeof host)
#ifdef __ANDROID__
      || strcmp(s, mb_host_app_scheme()) != 0
#endif
  ) {
    free(u);
    free(s);
    return 0;
  }
  pthread_mutex_lock(&auth_lock);
  uintptr_t generation = ++auth_generation;
  free(auth_reply);
  auth_reply = NULL;
  pthread_mutex_unlock(&auth_lock);
  mb_host_web_auth(u, s, auth_completed, (void *)generation);
  free(u);
  free(s);
  return 1;
}

char *pion_host_web_auth_take(int32_t error) {
  pthread_mutex_lock(&auth_lock);
  char *reply = NULL;
  if (auth_failed == (error != 0)) {
    reply = auth_reply;
    auth_reply = NULL;
  }
  pthread_mutex_unlock(&auth_lock);
  return reply;
}
#else
const char *mb_host_app_scheme(void) { return ""; }
char *mb_host_web_auth_take_pending(void) { return NULL; }
void mb_host_web_auth(const char *url, const char *scheme, mb_web_auth_done done, void *ctx) {
  (void)url;
  (void)scheme;
  if (done) done(NULL, "unsupported", ctx);
}
int32_t pion_host_web_auth_start(const char *url, int64_t len, const char *scheme, int64_t n) {
  (void)url;
  (void)len;
  (void)scheme;
  (void)n;
  return 0;
}
char *pion_host_web_auth_take(int32_t error) {
  (void)error;
  return NULL;
}
#endif

char *pion_host_app_scheme(void) {
  const char *scheme = mb_host_app_scheme();
  return pion_dup_cstr(scheme, (int64_t)strlen(scheme));
}

int32_t pion_host_bl_start(const char *path, int64_t path_len, const char *done, int64_t done_len) {
  moonbit_string_t mp = pion_mb_str_from_utf8(path, path_len);
  moonbit_string_t md = pion_mb_str_from_utf8(done, done_len);
  int32_t r = mb_host_browser_login_start(mp, md);
  moonbit_decref(mp);
  moonbit_decref(md);
  return r;
}

int32_t pion_host_bl_open(int32_t id, const char *url, int64_t len) {
  moonbit_string_t mu = pion_mb_str_from_utf8(url, len);
  int32_t r = mb_host_browser_login_open(id, mu);
  moonbit_decref(mu);
  return r;
}

void *pion_host_bl_back(int32_t id) {
  return mb_str_to_pion(mb_host_browser_login_back(id));
}

int32_t pion_host_pw_run(const char *args, int64_t len) {
  moonbit_string_t ma = pion_mb_str_from_utf8(args, len);
  int32_t r = mb_host_passwords_run(ma);
  moonbit_decref(ma);
  return r;
}

void *pion_host_pw_out(int32_t id) {
  return mb_str_to_pion(mb_host_passwords_out(id));
}

int32_t pion_host_af_ask(const char *host, int64_t len) {
  moonbit_string_t mh = pion_mb_str_from_utf8(host, len);
  int32_t r = mb_host_autofill_ask(mh);
  moonbit_decref(mh);
  return r;
}

void *pion_host_af_take(void) {
  return mb_str_to_pion(mb_host_autofill_take());
}

int32_t pion_host_wa_get(const char *ask, int64_t len) {
  moonbit_string_t ma = pion_mb_str_from_utf8(ask, len);
  int32_t r = mb_host_passkeys_get(ma);
  moonbit_decref(ma);
  return r;
}

void *pion_host_wa_out(int32_t id) {
  return mb_str_to_pion(mb_host_passkeys_out(id));
}

void *pion_host_pk_name(int32_t id, int32_t i) {
  return mb_str_to_pion(mb_host_pick_name(id, i));
}

void *pion_host_pk_bytes(int32_t id, int32_t i) {
  return mb_bytes_to_pion(mb_host_pick_bytes(id, i));
}

void *pion_host_pk_info(int32_t id, int32_t i) {
  return mb_str_to_pion(mb_host_pick_info(id, i));
}

int32_t pion_host_pk_photo(const char *src, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(src, len);
  int32_t r = mb_host_pick_photo(ms);
  moonbit_decref(ms);
  return r;
}

#define PION_PICKED_READ_CHUNK_MAX (16LL << 20)

void *pion_host_pk_read(int32_t file, int64_t start, int64_t end) {
  if (file <= 0 || start < 0 || end < start) return NULL;
  if (end - start > PION_PICKED_READ_CHUNK_MAX) {
    end = start + PION_PICKED_READ_CHUNK_MAX;
  }
  uint8_t *buf = NULL;
  size_t len = 0;
  if (mb_host_picked_read(file, start, end, &buf, &len) != 0) {
    free(buf);
    return NULL;
  }
  if (len > (size_t)INT32_MAX) {
    free(buf);
    return NULL;
  }
  moonbit_bytes_t b = moonbit_make_bytes((int32_t)len, 0);
  if (len > 0 && buf) memcpy(b, buf, len);
  free(buf);
  return mb_bytes_to_pion(b);
}

void pion_host_pk_release(int32_t file) {
  mb_host_picked_release(file);
}

void *mb_host_picked_read_ptr(void) {
  return (void *)(uintptr_t)mb_host_picked_read;
}

void *mb_host_picked_release_ptr(void) {
  return (void *)(uintptr_t)mb_host_picked_release;
}

int32_t pion_host_kp_begin(const char *name, int64_t name_len, const char *mime, int64_t mime_len, int32_t way) {
  moonbit_string_t mn = pion_mb_str_from_utf8(name, name_len);
  moonbit_string_t mm = pion_mb_str_from_utf8(mime, mime_len);
  int32_t r = mb_host_keep_begin(mn, mm, way);
  moonbit_decref(mn);
  moonbit_decref(mm);
  return r;
}

int32_t pion_host_kp_append(int32_t id, const uint8_t *data, int64_t len) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  int32_t r = mb_host_keep_append(id, mb);
  moonbit_decref(mb);
  return r;
}

void *pion_host_kp_where(int32_t id) {
  return mb_str_to_pion(mb_host_keep_where(id));
}

static char *pion_host_kp_where_raw(int32_t id, size_t *out_len) {
  moonbit_string_t s = mb_host_keep_where(id);
  if (!s) {
    if (out_len) *out_len = 0;
    return NULL;
  }
  if (Moonbit_array_length(s) == 0) {
    moonbit_decref(s);
    if (out_len) *out_len = 0;
    return NULL;
  }
  int64_t utf8_len = 0;
  char *buf = mb_str_to_utf8_buf(s, &utf8_len);
  moonbit_decref(s);
  if (out_len) *out_len = (buf && utf8_len > 0) ? (size_t)utf8_len : 0;
  return buf;
}

void *mb_host_keep_begin_ptr(void) { return (void *)(uintptr_t)pion_host_kp_begin; }
void *mb_host_keep_append_ptr(void) { return (void *)(uintptr_t)pion_host_kp_append; }
void *mb_host_keep_finish_ptr(void) { return (void *)(uintptr_t)mb_host_keep_finish; }
void *mb_host_keep_state_ptr(void) { return (void *)(uintptr_t)mb_host_keep_state; }
void *mb_host_keep_where_ptr(void) { return (void *)(uintptr_t)pion_host_kp_where_raw; }
void *mb_host_keep_end_ptr(void) { return (void *)(uintptr_t)mb_host_keep_end; }

void *pion_host_ga_read_rows(int32_t id) {
  return mb_str_to_pion(mb_host_gallery_read_rows(id));
}

int32_t pion_host_cs_known(const char *cs, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(cs, len);
  int32_t r = mb_host_charset_known(ms);
  moonbit_decref(ms);
  return r;
}

void *pion_host_cs_decode(const uint8_t *data, int64_t data_len, const char *cs, int64_t cs_len) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, data_len);
  moonbit_string_t ms = pion_mb_str_from_utf8(cs, cs_len);
  moonbit_string_t r = mb_host_charset_decode(mb, ms);
  moonbit_decref(mb);
  moonbit_decref(ms);
  return mb_str_to_pion(r);
}

int32_t pion_host_mk_start(const uint8_t *image, int64_t image_len, const char *marks, int64_t marks_len) {
  moonbit_bytes_t mi = pion_mb_bytes_from_raw(image, image_len);
  moonbit_string_t mm = pion_mb_str_from_utf8(marks, marks_len);
  int32_t r = mb_host_marks_start(mi, mm);
  moonbit_decref(mi);
  moonbit_decref(mm);
  return r;
}

void *pion_host_mk_png(int32_t id) {
  return mb_bytes_to_pion(mb_host_marks_png(id));
}

void pion_host_nt_show(const char *ch, int64_t ch_len, const char *tag, int64_t tag_len,
                       const char *ti, int64_t ti_len, const char *bo, int64_t bo_len,
                       const char *op, int64_t op_len, int32_t silent) {
  moonbit_string_t mc = pion_mb_str_from_utf8(ch, ch_len);
  moonbit_string_t mt = pion_mb_str_from_utf8(tag, tag_len);
  moonbit_string_t mti = pion_mb_str_from_utf8(ti, ti_len);
  moonbit_string_t mb = pion_mb_str_from_utf8(bo, bo_len);
  moonbit_string_t mo = pion_mb_str_from_utf8(op, op_len);
  mb_host_notice_show(mc, mt, mti, mb, mo, silent);
  moonbit_decref(mc);
  moonbit_decref(mt);
  moonbit_decref(mti);
  moonbit_decref(mb);
  moonbit_decref(mo);
}

void pion_host_nt_cancel(const char *tag, int64_t len) {
  moonbit_string_t mt = pion_mb_str_from_utf8(tag, len);
  mb_host_notice_cancel(mt);
  moonbit_decref(mt);
}

void *pion_host_nt_text(int32_t what) {
  return mb_str_to_pion(mb_host_notice_text(what));
}

int32_t pion_host_nv_bar(const char *spec, int64_t len) {
  moonbit_string_t ms = pion_mb_str_from_utf8(spec, len);
  int32_t r = mb_host_nav_bar(ms);
  moonbit_decref(ms);
  return r;
}

// ---- Native views & PDFs & Save file & Post & Hotkeys ----

int32_t pion_host_view_open(int32_t kind, const char *arg, int64_t len) {
  moonbit_string_t ma = pion_mb_str_from_utf8(arg, len);
  int32_t r = mb_host_view_open(kind, ma);
  moonbit_decref(ma);
  return r;
}

void pion_host_view_read_answer(int32_t id, int32_t req, const uint8_t *data, int64_t len, double total, int32_t more) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  mb_host_view_read_answer(id, req, mb, total, more);
  moonbit_decref(mb);
}

void *pion_host_view_site_next(int32_t id) {
  return mb_str_to_pion(mb_host_view_site_next(id));
}

void *pion_host_view_site_body(int32_t id, int32_t req) {
  return mb_bytes_to_pion(mb_host_view_site_body(id, req));
}

void pion_host_view_site_head(int32_t id, int32_t req, int32_t status, const char *headers, int64_t len) {
  moonbit_string_t mh = pion_mb_str_from_utf8(headers, len);
  mb_host_view_site_head(id, req, status, mh);
  moonbit_decref(mh);
}

void pion_host_view_site_chunk(int32_t id, int32_t req, const uint8_t *data, int64_t len) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  mb_host_view_site_chunk(id, req, mb);
  moonbit_decref(mb);
}

void pion_host_view_site_end(int32_t id, int32_t req, const char *err, int64_t len) {
  moonbit_string_t me = pion_mb_str_from_utf8(err, len);
  mb_host_view_site_end(id, req, me);
  moonbit_decref(me);
}

void *pion_host_view_site_state(int32_t id) {
  return mb_str_to_pion(mb_host_view_site_state(id));
}

void pion_host_view_site_load(int32_t id, const char *path, int64_t len) {
  moonbit_string_t mp = pion_mb_str_from_utf8(path, len);
  mb_host_view_site_load(id, mp);
  moonbit_decref(mp);
}

void pion_host_view_tell(int32_t id, int32_t what, const char *text, int64_t len) {
  moonbit_string_t mt = pion_mb_str_from_utf8(text, len);
  mb_host_view_tell(id, what, mt);
  moonbit_decref(mt);
}

void pion_host_browser_drop_partition(const char *partition, int64_t len) {
  moonbit_string_t mp = pion_mb_str_from_utf8(partition, len);
  mb_host_browser_drop_partition(mp);
  moonbit_decref(mp);
}

void pion_host_browser_prewarm(const char *partition, int64_t len, int32_t persistent) {
  moonbit_string_t mp = pion_mb_str_from_utf8(partition, len);
  mb_host_browser_prewarm(mp, persistent);
  moonbit_decref(mp);
}

int32_t pion_host_browser_set_cookies(const char *partition, int64_t plen, int32_t persistent, const char *json, int64_t jlen) {
  moonbit_string_t mp = pion_mb_str_from_utf8(partition, plen);
  moonbit_string_t mj = pion_mb_str_from_utf8(json, jlen);
  int32_t r = mb_host_browser_set_cookies(mp, persistent, mj);
  moonbit_decref(mp);
  moonbit_decref(mj);
  return r;
}

int32_t pion_host_browser_get_cookies(const char *partition, int64_t plen, int32_t persistent) {
  moonbit_string_t mp = pion_mb_str_from_utf8(partition, plen);
  int32_t r = mb_host_browser_get_cookies(mp, persistent);
  moonbit_decref(mp);
  return r;
}

int32_t pion_host_browser_get_cookies_for_url(const char *partition, int64_t plen, int32_t persistent, const char *url, int64_t ulen) {
  moonbit_string_t mp = pion_mb_str_from_utf8(partition, plen);
  moonbit_string_t mu = pion_mb_str_from_utf8(url, ulen);
  int32_t r = mb_host_browser_get_cookies_for_url(mp, persistent, mu);
  moonbit_decref(mp);
  moonbit_decref(mu);
  return r;
}

int32_t pion_host_browser_delete_cookies(const char *partition, int64_t plen, int32_t persistent, const char *json, int64_t jlen) {
  moonbit_string_t mp = pion_mb_str_from_utf8(partition, plen);
  moonbit_string_t mj = pion_mb_str_from_utf8(json, jlen);
  int32_t r = mb_host_browser_delete_cookies(mp, persistent, mj);
  moonbit_decref(mp);
  moonbit_decref(mj);
  return r;
}

int32_t pion_host_browser_set_cookies_async(const char *partition, int64_t plen, int32_t persistent, int32_t skip_existing, const char *json, int64_t jlen) {
  moonbit_string_t mp = pion_mb_str_from_utf8(partition, plen);
  moonbit_string_t mj = pion_mb_str_from_utf8(json, jlen);
  int32_t r = mb_host_browser_set_cookies_async(mp, persistent, skip_existing, mj);
  moonbit_decref(mp);
  moonbit_decref(mj);
  return r;
}

int32_t pion_host_permission_status(int32_t kind, const char *target, int64_t len) {
  moonbit_string_t mt = pion_mb_str_from_utf8(target, len);
  int32_t r = mb_host_permission_status(kind, mt);
  moonbit_decref(mt);
  return r;
}

int32_t pion_host_permission_request(int32_t kind, const char *target, int64_t len) {
  moonbit_string_t mt = pion_mb_str_from_utf8(target, len);
  int32_t r = mb_host_permission_request(kind, mt);
  moonbit_decref(mt);
  return r;
}

int32_t pion_host_pdf_open(const uint8_t *data, int64_t len) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  int32_t r = mb_host_pdf_open(mb);
  moonbit_decref(mb);
  return r;
}

void *pion_host_view_text(int32_t id, int32_t what) {
  return mb_str_to_pion(mb_host_view_text(id, what));
}

void *pion_host_view_still(int32_t id) {
  return mb_bytes_to_pion(mb_host_view_still(id));
}

void *pion_host_view_luma(int32_t id, int32_t *out_dims) {
  return mb_bytes_to_pion(mb_host_view_luma(id, out_dims));
}

int32_t pion_host_save_file(const char *name, int64_t name_len, const uint8_t *data, int64_t data_len) {
  moonbit_string_t mn = pion_mb_str_from_utf8(name, name_len);
  moonbit_bytes_t md = pion_mb_bytes_from_raw(data, data_len);
  int32_t r = mb_host_save_file(mn, md);
  moonbit_decref(mn);
  moonbit_decref(md);
  return r;
}

void *pion_host_post_next(void) {
  return (void *)invar_host_post_next_utf8();
}

void *pion_host_post_json(void) {
  return (void *)invar_host_post_json_utf8();
}

void *pion_host_post_bytes(void) {
  return mb_bytes_to_pion(mb_host_post_bytes());
}

int32_t pion_host_hotkey_set(const char *id, int64_t id_len, const char *accel, int64_t accel_len) {
  moonbit_string_t mi = pion_mb_str_from_utf8(id, id_len);
  moonbit_string_t ma = pion_mb_str_from_utf8(accel, accel_len);
  int32_t r = mb_host_hotkey_set(mi, ma);
  moonbit_decref(mi);
  moonbit_decref(ma);
  return r;
}

void pion_host_hotkey_clear(const char *id, int64_t id_len) {
  moonbit_string_t mi = pion_mb_str_from_utf8(id, id_len);
  mb_host_hotkey_clear(mi);
  moonbit_decref(mi);
}

// ---- Device / Clipboard bridges ----

void *pion_host_clip_text(int32_t id) {
  return mb_str_to_pion(mb_host_clip_text(id));
}

void *pion_host_clip_html(int32_t id) {
  return mb_str_to_pion(mb_host_clip_html(id));
}

void *pion_host_clip_png(int32_t id) {
  return mb_bytes_to_pion(mb_host_clip_png(id));
}

void *pion_host_clip_file_name(int32_t id, int32_t i) {
  return mb_str_to_pion(mb_host_clip_file_name(id, i));
}

void *pion_host_clip_file(int32_t id, int32_t i) {
  return mb_bytes_to_pion(mb_host_clip_file(id, i));
}

void *pion_host_clip_folder(int32_t id, int32_t i) {
  return mb_str_to_pion(mb_host_clip_folder(id, i));
}

void pion_host_clip_set(const char *text, int64_t text_len, const uint8_t *png, int64_t png_len,
                        const char *label, int64_t label_len) {
  moonbit_string_t mt = pion_mb_str_from_utf8(text, text_len);
  moonbit_bytes_t mp = pion_mb_bytes_from_raw(png, png_len);
  moonbit_string_t ml = pion_mb_str_from_utf8(label, label_len);
  mb_host_clip_set(mt, mp, ml);
  moonbit_decref(mt);
  moonbit_decref(mp);
  moonbit_decref(ml);
}

// ---- Stream bridges ----

void pion_host_stream_h264(int32_t id, const uint8_t *avcc, int64_t len, int32_t w, int32_t h) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(avcc, len);
  mb_host_stream_h264(id, mb, w, h);
  moonbit_decref(mb);
}

void pion_host_stream_frame(int32_t id, const uint8_t *data, int64_t len, int32_t key, double ts) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  mb_host_stream_frame(id, mb, key, ts);
  moonbit_decref(mb);
}

void pion_host_stream_jpeg(int32_t id, const uint8_t *data, int64_t len, double ts) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  mb_host_stream_jpeg(id, mb, ts);
  moonbit_decref(mb);
}

void *pion_host_stream_next(int32_t id) {
  return mb_str_to_pion(mb_host_stream_next(id));
}

void pion_host_stream_codec(int32_t id, const char *cmd, int64_t cmd_len, const uint8_t *data, int64_t data_len) {
  moonbit_string_t mc = pion_mb_str_from_utf8(cmd, cmd_len);
  moonbit_bytes_t md = pion_mb_bytes_from_raw(data, data_len);
  mb_host_stream_codec(id, mc, md);
  moonbit_decref(mc);
  moonbit_decref(md);
}

void pion_host_stream_hevc(int32_t id, const uint8_t *hvcc, int64_t len, int32_t w, int32_t h) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(hvcc, len);
  mb_host_stream_hevc(id, mb, w, h);
  moonbit_decref(mb);
}

void pion_host_stream_av1(int32_t id, const uint8_t *av1c, int64_t len, int32_t w, int32_t h) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(av1c, len);
  mb_host_stream_av1(id, mb, w, h);
  moonbit_decref(mb);
}

void pion_host_stream_audio(int32_t id, const uint8_t *data, int64_t len) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  mb_host_stream_audio(id, mb);
  moonbit_decref(mb);
}

void pion_host_stream_pointer(int32_t id, const uint8_t *png, int64_t len, double w, double h, double hx, double hy) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(png, len);
  mb_host_stream_pointer(id, mb, w, h, hx, hy);
  moonbit_decref(mb);
}

int32_t pion_host_stream_frame_shown(int32_t id, const uint8_t *data, int64_t len, int32_t key, double ts, int32_t show) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  int32_t r = mb_host_stream_frame_shown(id, mb, key, ts, show);
  moonbit_decref(mb);
  return r;
}

// ---- TextRef bridges ----

void pion_host_ref_text(const char *text, int64_t len, double size, int32_t weight, int32_t style,
                        double x, double base, int32_t color, double *out) {
  moonbit_string_t mt = pion_mb_str_from_utf8(text, len);
  mb_host_ref_text(mt, size, weight, style, x, base, color, out);
  moonbit_decref(mt);
}

int32_t pion_host_ref_end(const char *name, int64_t len) {
  moonbit_string_t mn = pion_mb_str_from_utf8(name, len);
  int32_t r = mb_host_ref_end(mn);
  moonbit_decref(mn);
  return r;
}

int32_t pion_host_ref_frame(const char *name, int64_t len) {
  moonbit_string_t mn = pion_mb_str_from_utf8(name, len);
  int32_t r = mb_host_ref_frame(mn);
  moonbit_decref(mn);
  return r;
}

// ---- Terminal bridges ----

void pion_host_term_write(int32_t id, const uint8_t *data, int64_t len) {
  moonbit_bytes_t mb = pion_mb_bytes_from_raw(data, len);
  mb_host_term_write(id, mb);
  moonbit_decref(mb);
}

void *pion_host_term_frame(int32_t id, int32_t flags) {
  return mb_bytes_to_pion(mb_host_term_frame(id, flags));
}

void *pion_host_term_text(int32_t id, int32_t sel) {
  return mb_str_to_pion(mb_host_term_text(id, sel));
}

void *pion_host_term_mouse(int32_t id, int32_t action, int32_t button, int32_t mods,
                           int32_t x, int32_t y, int32_t w, int32_t h, int32_t cw, int32_t ch) {
  return mb_bytes_to_pion(mb_host_term_mouse(id, action, button, mods, x, y, w, h, cw, ch));
}

// ---- Native call bridges ----

int32_t pion_host_native_call(const char *name, int64_t name_len, const char *params, int64_t params_len) {
  moonbit_string_t mn = pion_mb_str_from_utf8(name, name_len);
  if (name && name_len > 0 && !mn) return 0;
  moonbit_string_t mp = pion_mb_str_from_utf8(params, params_len);
  if (params && params_len > 0 && !mp) {
    moonbit_decref(mn);
    return 0;
  }
  int32_t r = mb_host_native_call(mn, mp);
  moonbit_decref(mn);
  moonbit_decref(mp);
  return r;
}

void *pion_host_native_result(int32_t id) {
#ifdef __APPLE__
  return (void *)mb_host_native_take_result_utf8(id);
#else
  return mb_str_to_pion(mb_host_native_result(id));
#endif
}

// Cross-platform adaptive-settling query for host_test.pion:
// Windows takes (int wid); Apple, Linux, and Android take (void).
#ifdef _WIN32
extern int mb_render_adaptive_settling(int wid);
int32_t pion_render_adaptive_settling(int32_t wid) {
  return (int32_t)mb_render_adaptive_settling((int)wid);
}
#else
extern int mb_render_adaptive_settling(void);
int32_t pion_render_adaptive_settling(int32_t wid) {
  (void)wid;
  return (int32_t)mb_render_adaptive_settling();
}
#endif

#endif

// Test-only helper used by host_test.pion to remove temporary snapshot PNGs.
int32_t pion_host_remove_file(const char *path, int64_t len) {
  if (!path || len <= 0 || len >= 4096) return 0;
  char buf[4096];
  memcpy(buf, path, (size_t)len);
  buf[len] = '\0';
  return remove(buf) == 0 ? 1 : 0;
}

// The frames' classes (@hostapi.present_classes): Apple's (apple_render.m), Android's (android_host.c) and Windows'
// (win_render.cpp) hosts tell them apart; every other host tells none apart (version 0), its `frames_dropped` alone
// read, as before.
#if !defined(__APPLE__) && !defined(__ANDROID__) && !defined(_WIN32)
int32_t mb_host_present_classes(double *out, int32_t n) {
  (void)out;
  (void)n;
  return 0;
}
#endif

// What the screen did with the frames (@hostapi.present_sample): Android's host says it (android_host.c, from
// EGL_ANDROID_get_frame_timestamps) and Apple's (apple_render.m, from its drawables' presented handlers); every other
// host says nothing settled (0), its frames' lateness read as before.
#if !defined(__ANDROID__) && !defined(__APPLE__)
int32_t mb_host_present_sample(double *out) {
  (void)out;
  return 0;
}
#endif


// The app's thread's slow waits on the GL thread (@host gl_sync_waits, for the journal's hangs): only Android's host has
// them (android_host.c gl_sync).
#if !defined(__ANDROID__)
int32_t mb_host_gl_sync_took(double *out) {
  (void)out;
  return 0;
}
#endif

// The parts of the frame just presented (@host present, for the journal's hangs): only Windows' renderer times them
// (win_render.cpp); every other host says none.
#if !defined(_WIN32)
int32_t mb_host_present_stages(double *out) {
  (void)out;
  return 0;
}

int32_t mb_host_layer_import_supported(void) { return 0; }

int32_t mb_host_layer_import(int32_t frame, int32_t layer_id, int32_t pw, int32_t ph, int32_t mipmaps) {
  (void)frame;
  (void)layer_id;
  (void)pw;
  (void)ph;
  (void)mipmaps;
  return 0;
}
#endif

#if !defined(_WIN32) && !(defined(__APPLE__) && TARGET_OS_OSX)
// Desktop streaming is optional. Web uses the default hostapi hooks.
void mb_host_display_capture_stream_prewarm(void) {}
int32_t mb_host_display_capture_stream_supported(void) { return 0; }
int32_t mb_host_display_capture_stream_start(int32_t wid, int32_t layer, int32_t fps, int32_t dim, int32_t mips) {
  (void)wid; (void)layer; (void)fps; (void)dim; (void)mips;
  return 0;
}
void mb_host_display_capture_stream_stop(int32_t handle) { (void)handle; }
#endif

#if !(defined(__APPLE__) && TARGET_OS_OSX)
// Desktop backdrop mesh warp is currently implemented on macOS only.
int32_t mb_backdrop_warp_supported(void) { return 0; }
int32_t mb_backdrop_warp_open_fullscreen(int32_t at_window, int32_t cols, int32_t rows, int32_t below_wid, double sample_scale) {
  (void)at_window; (void)cols; (void)rows; (void)below_wid; (void)sample_scale;
  return 0;
}
void mb_backdrop_warp_set_rect(int32_t handle, double x, double y, double w, double h) {
  (void)handle; (void)x; (void)y; (void)w; (void)h;
}
int32_t mb_backdrop_warp_set_frame(
    int32_t handle, int32_t cols, int32_t rows, const float *src_uvs, double blur, double dim, double opacity) {
  (void)handle; (void)cols; (void)rows; (void)src_uvs; (void)blur; (void)dim; (void)opacity;
  return 0;
}
int32_t mb_backdrop_warp_set_frame_rgb(
    int32_t handle, int32_t cols, int32_t rows, const float *src_uvs, double blur, double dim, double opacity,
    const double *rgb_offsets) {
  (void)handle; (void)cols; (void)rows; (void)src_uvs; (void)blur; (void)dim; (void)opacity; (void)rgb_offsets;
  return 0;
}
int32_t mb_backdrop_warp_play(
    int32_t handle, int32_t cols, int32_t rows, int32_t frame_count,
    const float *src_uvs, const double *bdo, double duration_ms) {
  (void)handle; (void)cols; (void)rows; (void)frame_count; (void)src_uvs; (void)bdo; (void)duration_ms;
  return 0;
}
int32_t mb_backdrop_warp_play_rgb(
    int32_t handle, int32_t cols, int32_t rows, int32_t frame_count,
    const float *src_uvs, const double *bdo, const double *rgb_offsets, double duration_ms) {
  (void)handle; (void)cols; (void)rows; (void)frame_count; (void)src_uvs; (void)bdo; (void)rgb_offsets; (void)duration_ms;
  return 0;
}
void mb_backdrop_warp_stop(int32_t handle) { (void)handle; }
void mb_backdrop_warp_close(int32_t handle) { (void)handle; }
#endif

// Native GPU renderers provide these entry points on Apple, Windows, Linux and Android.
#if !defined(__APPLE__) && !defined(_WIN32) && !defined(__linux__) && !defined(__ANDROID__)
int32_t mb_host_gpu3d_set_api(const void *api_ptr) { (void)api_ptr; return 0; }
int32_t mb_host_gpu3d_caps(void) { return 0; }
int32_t mb_host_gpu3d_backend_name(char *buf, int32_t cap) {
  (void)buf; (void)cap;
  return 0;
}
int32_t mb_host_gpu3d_texture_create(int32_t id, int32_t w, int32_t h, int32_t fmt, int32_t mipmaps,
                                     const uint8_t *data, int64_t len) {
  (void)id; (void)w; (void)h; (void)fmt; (void)mipmaps; (void)data; (void)len;
  return 0;
}
void mb_host_gpu3d_texture_destroy(int32_t id) { (void)id; }
int32_t mb_host_gpu3d_buffer_create(int32_t id, int32_t usage, const uint8_t *data, int64_t len) {
  (void)id; (void)usage; (void)data; (void)len;
  return 0;
}
int32_t mb_host_gpu3d_buffer_update(int32_t id, int64_t offset, const uint8_t *data, int64_t len) {
  (void)id; (void)offset; (void)data; (void)len;
  return 0;
}
void mb_host_gpu3d_buffer_destroy(int32_t id) { (void)id; }
int32_t mb_host_gpu3d_sampler_create(int32_t id, int32_t wrap_s, int32_t wrap_t, int32_t mag_f, int32_t min_f,
                                     int32_t cmp_f) {
  (void)id; (void)wrap_s; (void)wrap_t; (void)mag_f; (void)min_f; (void)cmp_f;
  return 0;
}
void mb_host_gpu3d_sampler_destroy(int32_t id) { (void)id; }
int32_t mb_host_gpu3d_pipeline_create(int32_t id, const uint8_t *desc, int64_t len) {
  (void)id; (void)desc; (void)len;
  return 0;
}
int32_t mb_host_gpu3d_pipelines_create(const int32_t *ids, int32_t count, const uint8_t *descs_frame,
                                       int64_t frame_len) {
  (void)ids; (void)count; (void)descs_frame; (void)frame_len;
  return 0;
}
int32_t mb_host_gpu3d_pipeline_start(int32_t id, const uint8_t *desc, int64_t len) {
  (void)id; (void)desc; (void)len;
  return 0;
}
int32_t mb_host_gpu3d_pipelines_start(const int32_t *ids, int32_t count, const uint8_t *descs_frame,
                                      int64_t frame_len) {
  (void)ids; (void)count; (void)descs_frame; (void)frame_len;
  return 0;
}
int32_t mb_host_gpu3d_pipeline_status(int32_t id) { (void)id; return -1; }
void mb_host_gpu3d_pipeline_destroy(int32_t id) { (void)id; }
int32_t mb_host_gpu3d_pass_run(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t target_flags,
                               const uint8_t *pass_bytes, int64_t pass_len) {
  (void)target_layer_id; (void)phys_w; (void)phys_h; (void)target_flags; (void)pass_bytes; (void)pass_len;
  return 0;
}
void mb_host_gpu3d_reset(void) {}
int32_t mb_host_gpu3d_last_error(void) { return 0; }
int32_t mb_host_gpu3d_take_failures(int32_t *out_pairs, int32_t max_pairs) {
  (void)out_pairs;
  (void)max_pairs;
  return 0;
}
uint64_t mb_host_gpu3d_rt_mem_bytes(void) { return 0; }
void mb_host_gpu3d_live_counts(int32_t *out5) {
  if (!out5) return;
  for (int i = 0; i < 5; i++) out5[i] = 0;
}
void mb_host_gpu3d_set_timing(int32_t on) { (void)on; }
void mb_host_gpu3d_last_timing(double *out2) {
  if (!out2) return;
  out2[0] = 0.0;
  out2[1] = 0.0;
}
#endif

#if defined(__ANDROID__)
// Android image uploads may fall back to level zero. Keep exact buckets on this host.
int32_t mb_host_image_mipmap_status(int32_t id) {
  (void)id;
  return 0;
}
#endif
