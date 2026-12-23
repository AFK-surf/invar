// A remote producer on Windows: packages/host/native/win_text.cpp's DirectWrite text with
// packages/host/remote/iv_host.c and packages/host/wire/iv_wire.c alone, no window, no Direct3D 11 device and no
// win_render.cpp (MSVC Developer Command Prompt):
//   cl /nologo /c /std:c11 /W4 /WX /utf-8 /D_CRT_SECURE_NO_WARNINGS /Ipackages\host\native ^
//     packages\host\remote\iv_host.c packages\host\wire\iv_wire.c
//   cl /nologo /EHsc /W3 /WX /utf-8 /D_CRT_SECURE_NO_WARNINGS /Ipackages\host\native /Ipackages\host\compat ^
//     /Ipackages\host\remote packages\host\tests\iv_win_text_remote_test.cpp packages\host\native\win_text.cpp ^
//     iv_host.obj iv_wire.obj /Fe:iv_win_text_remote_test.exe /link dwrite.lib d2d1.lib windowscodecs.lib user32.lib ole32.lib
//   iv_win_text_remote_test.exe
// Verifies:
// 1. DirectWrite glyphs (Latin, Han, a colour emoji where the system has one) drawn and put inside a frame are encoded
//    as IV_ATLAS_MASK tiles in IV_BGRA8_PREMUL and decode to the glyph's own RGBA picture with R and B swapped, every
//    channel kept (ClearType's three coverages are never folded to one R8 byte).
// 2. mb_host_atlas_pages_now: four pages of the RGBA atlas, none of a colour atlas (no division by zero).
// 3. mb_host_atlas_put's one-byte cover is put as four equal bytes in the same IV_ATLAS_MASK tiles.
// 4. A new epoch (iv_host_bind) counts an atlas loss: the next mb_host_atlas_generation answers a new generation and
//    drops the tiles (mb_render_atlas_reset); a change of scale (mb_text_set_scale) keeps both intact.
// 5. mb_atlas_fits refuses places past a page or the pages; an upload outside a frame is refused, said by
//    iv_host_atlas_refused, and mb_host_glyph_put then moves the text generation on and asks for a frame.
// 6. An RGBA upload across four tiles (127, 127) keeps every pixel's four channels in its own tile.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "moonbit.h"
#include "iv_host.h"

extern "C" {
// win_text.cpp's entry points used here.
int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t style);
void mb_host_glyph(int32_t key, double *out);
void mb_host_glyph_put(int32_t key, int32_t x, int32_t y);
int32_t mb_host_glyph_picture(int32_t key, moonbit_bytes_t out);
int32_t mb_host_atlas_put(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t px);
int32_t mb_host_atlas_generation(void);
int32_t mb_host_atlas_size(int32_t colour);
int32_t mb_text_generation_now(void);
// iv_host.c's.
int32_t mb_host_atlas_pages_now(int32_t color);
int mb_atlas_fits(int x, int y, int w, int h);
int mb_atlas_upload(int x, int y, int w, int h, const void *rgba);
uint64_t iv_host_atlas_reset_count_for_test(void);

// What the embedding program gives the text host: a string, a frame asked for, a call made on its own thread.
moonbit_string_t moonbit_make_string_raw(int32_t len) {
  uint32_t *p = (uint32_t *)calloc(1, 8 + sizeof(uint16_t) * ((size_t)len + 1));
  if (!p) abort();
  p[0] = (uint32_t)len;
  p[1] = 1;
  return (moonbit_string_t)(p + 2);
}
static int request_frame_n;
void mb_host_request_frame(void) { request_frame_n++; }
int mb_app_call(void (*fn)(void *), void *arg) {
  if (fn) fn(arg);
  return 1;
}
}

static int failed;
#define CHECK(c)                                                         \
  do {                                                                   \
    if (!(c)) {                                                          \
      printf("%s:%d: failed: %s\n", __FILE__, __LINE__, #c);             \
      fflush(stdout);                                                    \
      failed = 1;                                                        \
    }                                                                    \
  } while (0)

static moonbit_bytes_t make_bytes(size_t n) {
  uint32_t *p = (uint32_t *)calloc(1, 8 + n);
  if (!p) abort();
  p[0] = (uint32_t)n;
  p[1] = 1;
  return (moonbit_bytes_t)(p + 2);
}
static void free_bytes(void *b) { free((uint32_t *)b - 2); }

static int32_t text_key(const wchar_t *text, double size) {
  int32_t len = (int32_t)wcslen(text);
  moonbit_string_t s = moonbit_make_string_raw(len);
  memcpy(s, text, sizeof(wchar_t) * (size_t)len);
  int32_t k = mb_host_text_key(s, size, 400, 0);
  free((uint32_t *)s - 2);
  return k;
}

static uint8_t packet[IV_MAX_BYTES];
static iv_host *host;
static uint64_t epoch = 1;
static iv_base base;

static iv_frame begin(float scale) {
  iv_bounds b = {0, 0, 64, 64, 0, 0, 0, 0, scale};
  iv_frame f;
  CHECK(iv_host_begin(host, 0, &b, &f) == IV_OK);
  return f;
}

// Encodes the open frame (no instances) and decodes it as a consumer would.
static iv_frame encode(iv_frame f) {
  f.clear[3] = 1;
  iv_gpu_lease lease;
  size_t n = 0;
  iv_result rc = iv_host_encode(host, &f, NULL, 0, packet, sizeof(packet), &n, &lease);
  CHECK(rc == IV_OK);
  iv_frame wire = {};
  wire.struct_size = sizeof(wire);
  if (rc != IV_OK) return wire;
  CHECK(iv_wire_decode(packet, n, &base, &wire, NULL, 0) == IV_OK);
  base.serial = wire.serial;
  base.atlas_generation = wire.atlas_generation;
  iv_host_retire(host, &lease, IV_RELEASED);
  return wire;
}

static const iv_update *tile_of(const iv_frame &w, uint32_t x, uint32_t y) {
  for (uint32_t i = 0; i < w.update_count; i++) {
    const iv_update *u = &w.updates[i];
    if (u->id == IV_ATLAS_MASK && u->rect.x == x && u->rect.y == y) return u;
  }
  return NULL;
}

struct Drawn {
  int key, w, h, colour;
  moonbit_bytes_t picture;  // RGBA, as mb_host_glyph_put puts it
};

// (mb_host_glyph's size is in points; the picture is in pixels at the frame's scale)
static Drawn draw_put(const wchar_t *text, double size, double scale, int x, int y) {
  Drawn d = {};
  d.key = text_key(text, size);
  double m[7];
  mb_host_glyph(d.key, m);
  d.w = (int)(m[2] * scale + 0.5);
  d.h = (int)(m[3] * scale + 0.5);
  d.colour = (int)m[6];
  CHECK(d.w > 0 && d.h > 0 && d.w <= 128 && d.h <= 128);
  d.picture = make_bytes((size_t)d.w * d.h * 4);
  CHECK(mb_host_glyph_picture(d.key, d.picture) == 1);
  mb_host_glyph_put(d.key, x, y);
  return d;
}

// The tile at x, y holds d's picture with R and B swapped (BGRA), every channel as drawn; counts the pixels whose
// three colour bytes differ (ClearType's subpixel coverage, or a colour glyph's).
static int check_glyph(const iv_frame &w, const Drawn &d, int x, int y, const char *name) {
  const iv_update *u = tile_of(w, (uint32_t)x, (uint32_t)y);
  CHECK(u != NULL);
  if (!u) return 0;
  CHECK(u->format == IV_BGRA8_PREMUL);
  CHECK(u->rect.width == 128 && u->rect.height >= (uint32_t)d.h);
  CHECK(u->length == u->rect.width * u->rect.height * 4);
  int lit = 0, split = 0, same = 1;
  for (int r = 0; r < d.h; r++)
    for (int c = 0; c < d.w; c++) {
      const uint8_t *s = d.picture + 4 * ((size_t)r * d.w + c);
      const uint8_t *t = u->pixels + 4 * ((size_t)r * u->rect.width + c);
      if (t[0] != s[2] || t[1] != s[1] || t[2] != s[0] || t[3] != s[3]) same = 0;
      if (s[0] | s[1] | s[2] | s[3]) lit++;
      if (s[0] != s[1] || s[1] != s[2]) split++;
    }
  CHECK(same);
  CHECK(lit > 0);
  printf("%s: %dx%d colour=%d lit=%d split-channel=%d\n", name, d.w, d.h, d.colour, lit, split);
  return split;
}

int main(void) {
  CoInitializeEx(NULL, COINIT_MULTITHREADED);
  setvbuf(stdout, NULL, _IONBF, 0);

  // 2. pages of the one RGBA atlas; no colour atlas
  CHECK(mb_host_atlas_size(0) == 4096 && mb_host_atlas_size(1) == 0);
  CHECK(mb_host_atlas_pages_now(0) == 4);
  CHECK(mb_host_atlas_pages_now(1) == 0);

  CHECK(iv_host_create(epoch, 1, 1, &host) == IV_OK);
  base = {epoch, 1, 0, 1, 0, 0, IV_WIRE_V1};

  // 1. Latin, Han and an emoji drawn and put in one frame, decoded as BGRA tiles
  iv_frame f = begin(1);
  Drawn latin = draw_put(L"g", 15, 1, 0, 0);
  Drawn han = draw_put(L"永", 15, 1, 256, 128);
  Drawn emoji = draw_put(L"\U0001F600", 15, 1, 512, 4096);
  // 3. a halo's cover, a byte a pixel, put as four equal bytes
  moonbit_bytes_t cover = make_bytes(6);
  for (int i = 0; i < 6; i++) cover[i] = (uint8_t)(40 * (i + 1));
  CHECK(mb_host_atlas_put(1024 + 5, 7, 3, 2, cover) == 1);
  CHECK(!iv_host_atlas_refused());
  iv_frame w = encode(f);
  CHECK(w.flags == (IV_FULL_FRAME | IV_FULL_RESOURCES));
  int split = check_glyph(w, latin, 0, 0, "latin");
  split += check_glyph(w, han, 256, 128, "han");
  int emoji_split = check_glyph(w, emoji, 512, 4096, "emoji");
  if (emoji.colour) CHECK(emoji_split > 0);
  printf("text pixels with channels apart (ClearType): %d\n", split);
  const iv_update *halo = tile_of(w, 1024, 0);
  CHECK(halo && halo->format == IV_BGRA8_PREMUL && halo->rect.height == 9);
  if (halo)
    for (int r = 0; r < 2; r++)
      for (int c = 0; c < 3; c++) {
        const uint8_t *t = halo->pixels + 4 * ((size_t)(7 + r) * halo->rect.width + 5 + c);
        uint8_t a = cover[r * 3 + c];
        CHECK(t[0] == a && t[1] == a && t[2] == a && t[3] == a);
      }
  for (uint32_t i = 0; i < w.update_count; i++) CHECK(w.updates[i].format != IV_R8);
  free_bytes(latin.picture);
  free_bytes(han.picture);
  free_bytes(emoji.picture);

  // A frame with nothing new sends no tile.
  f = begin(1);
  uint32_t gen = f.atlas_generation;
  w = encode(f);
  CHECK(w.update_count == 0 && w.atlas_generation == gen);

  // 6. a 2x2 RGBA put at (127, 127) straddles four 128-pixel tiles: each pixel lands in its own tile, its four
  // channels apart, as BGRA byte for byte (no system font needed)
  f = begin(1);
  const uint8_t quad[16] = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88,
                            0x99, 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xF0, 0xFF};
  CHECK(mb_atlas_upload(127, 127, 2, 2, quad) == 1);
  w = encode(f);
  const uint32_t at[4][4] = {{0, 0, 127, 127}, {128, 0, 0, 127}, {0, 128, 127, 0}, {128, 128, 0, 0}};
  for (int i = 0; i < 4; i++) {
    const iv_update *u = tile_of(w, at[i][0], at[i][1]);
    CHECK(u && u->format == IV_BGRA8_PREMUL && u->rect.width == 128 && u->rect.height > at[i][3]);
    if (!u) continue;
    const uint8_t *t = u->pixels + 4 * ((size_t)at[i][3] * u->rect.width + at[i][2]), *q = quad + 4 * i;
    CHECK(t[0] == q[2] && t[1] == q[1] && t[2] == q[0] && t[3] == q[3]);
  }
  CHECK(w.atlas_generation == gen);

  // 4. a new epoch counts an atlas loss: a new generation, the tiles dropped
  uint64_t resets = iv_host_atlas_reset_count_for_test();
  epoch = 2;
  CHECK(iv_host_bind(host, epoch, 1) == IV_OK);
  base = {epoch, 1, 0, 1, 0, 0, IV_WIRE_V1};
  f = begin(1);
  CHECK(f.atlas_generation != gen);
  CHECK(iv_host_atlas_reset_count_for_test() == resets + 1);
  CHECK(mb_host_atlas_generation() == (int32_t)f.atlas_generation);
  CHECK(iv_host_atlas_reset_count_for_test() == resets + 1);  // read again: nothing more dropped
  w = encode(f);
  CHECK(w.flags == (IV_FULL_FRAME | IV_FULL_RESOURCES) && w.update_count == 0);
  gen = w.atlas_generation;
  // ... while a change of scale keeps the generation and tiles intact (multi-scale glyph coexistence)
  int32_t text_gen = mb_text_generation_now();
  f = begin(2);
  CHECK(mb_text_generation_now() == text_gen);
  CHECK(f.atlas_generation == gen && iv_host_atlas_reset_count_for_test() == resets + 1);
  Drawn big = draw_put(L"g", 15, 2, 0, 0);
  w = encode(f);
  check_glyph(w, big, 0, 0, "latin at 2x");
  free_bytes(big.picture);

  // 5. places past a page or the pages
  CHECK(mb_atlas_fits(4095, 0, 2, 1) == 0);
  CHECK(mb_atlas_fits(0, 4095, 1, 2) == 0);
  CHECK(mb_atlas_fits(0, 16383, 1, 1) == 1);
  CHECK(mb_atlas_fits(0, 16384, 1, 1) == 0);
  CHECK(mb_atlas_fits(-1, 0, 1, 1) == 0 && mb_atlas_fits(0, 0, 0, 1) == 0 && mb_atlas_fits(0, 0, 4097, 1) == 0);
  // an upload outside a frame is refused: the generation moves on and a frame is asked for
  CHECK(mb_host_atlas_put(0, 0, 3, 2, cover) == 0);
  CHECK(iv_host_atlas_refused());
  int asked = request_frame_n;
  text_gen = mb_text_generation_now();
  int32_t key = text_key(L"Q", 15);
  double m[7];
  mb_host_glyph(key, m);
  mb_host_glyph_put(key, 0, 0);
  CHECK(mb_text_generation_now() == text_gen + 1);
  CHECK(request_frame_n == asked + 1);
  f = begin(2);
  CHECK(!iv_host_atlas_refused());
  CHECK(f.atlas_generation != w.atlas_generation);
  encode(f);
  free_bytes(cover);

  iv_host_destroy(host);
  if (failed) {
    printf("iv_win_text_remote_test: FAILED\n");
    return 1;
  }
  printf("iv_win_text_remote_test: ok\n");
  return 0;
}
