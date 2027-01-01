// linux_image.c's MBRAWPRE loads, their textures made on a headless EGL/GLES3 (llvmpipe) context:
//   cc -O1 -g -Wall -Wno-unused-function -Ipackages/host/compat -Ipackages/host/native
//     packages/host/tests/linux_image_test.c $(pkg-config --cflags --libs gdk-pixbuf-2.0 cairo pangocairo epoxy gio-2.0)
//     -ldl -lm -pthread -o target/linux_image_test
//   LIBGL_ALWAYS_SOFTWARE=1 GALLIUM_DRIVER=llvmpipe target/linux_image_test
// Verifies:
// 1. A small MBRAWPRE image needing no downscale (32 x 32, 64 x 64, 17 x 5, 256 x 256) is ready as its load returns:
//    mb_host_image_info says 1 and [w, h, w, h], mb_host_image_pixels reads back its exact pixels before its texture is
//    made, the next mb_images_upload makes its texture (the same pixels read back from it), and it is never told
//    (mb_images_tell) nor wakes the app (mb_app_wake).
// 2. One bigger than MB_RAW_PREMUL_SYNC_MAX_PIXELS (300 x 300, 257 x 256), or one to downscale (max_px below its size),
//    is decoded on the pool as before: 0 at once, ready once uploaded, told once.
// 3. Bytes with the magic that do not parse fail at once (-1), never handed to gdk-pixbuf, told nothing.
// 4. A new context (mb_images_lost): one ready at once, its texture not made yet, made from the pixels it has (not
//    decoded again); one whose texture was made, decoded again from its kept bytes; each ready again and told once.
#include <epoxy/egl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <glib.h>

// Work off this thread is waited for by the wake it ends with, never by a count of naps: a slow machine is only slow.
// The most any wait takes is there for a hang alone.
#define HANG_US (30 * G_USEC_PER_SEC)
static int wakes;
static GMutex wake_lock;
static GCond wake_cond;
void mb_app_wake(void) {
  g_mutex_lock(&wake_lock);
  wakes++;
  g_cond_broadcast(&wake_cond);
  g_mutex_unlock(&wake_lock);
}
static int wakes_now(void) {
  g_mutex_lock(&wake_lock);
  int n = wakes;
  g_mutex_unlock(&wake_lock);
  return n;
}

#include "linux_image.c"

moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  size_t n = len > 0 ? (size_t)len : 0u;
  uint32_t *hdr = calloc(1, 8 + n);
  hdr[0] = (uint32_t)n;
  hdr[1] = 1;
  uint8_t *p = (uint8_t *)(hdr + 2);
  if (n > 0 && fill != 0) memset(p, fill, n);
  return p;
}

// every decode on the pool finished, its wake made (work wakes the app after it lets go of the lock: a decode settled is
// not yet one whose wake was counted), a new pool for what follows
static void pool_drain(void) {
  if (!pool) return;
  g_thread_pool_free(pool, FALSE, TRUE);
  pool = NULL;
  setup();
}

static int failed;
#define CHECK(c)                                                      \
  do {                                                                \
    if (!(c)) {                                                       \
      fprintf(stderr, "%s:%d: failed: %s\n", __FILE__, __LINE__, #c); \
      failed++;                                                       \
    }                                                                 \
  } while (0)

// the same for a state that was waited for (0: still not there as the wait gave up)
#define CHECK_STATE(got, want)                                                                        \
  do {                                                                                                \
    int got_ = (got);                                                                                 \
    if (got_ != (want)) {                                                                             \
      fprintf(stderr, "%s:%d: failed: %s is %d, not %d\n", __FILE__, __LINE__, #got, got_, (int)(want)); \
      failed++;                                                                                       \
    }                                                                                                 \
  } while (0)

static int told, told_id, told_state;
static void tell_cb(int32_t kind, int32_t id, int32_t state) {
  if (kind != MB_OUTSIDE_IMAGE) return;
  told++;
  told_id = id;
  told_state = state;
}

static int marks_told, marks_told_id, marks_told_state;
static void marks_tell_cb(int32_t kind, int32_t id, int32_t state) {
  if (kind != MB_OUTSIDE_MARKS) return;
  marks_told++;
  marks_told_id = id;
  marks_told_state = state;
}

// the state marks_work ends with, waited for by its wake; 0 where none came. (It sets the state, then wakes: looked at
// under the wake's lock, no wake falls between a look and its wait.)
static int wait_marks_done(int32_t id) {
  gint64 deadline = g_get_monotonic_time() + HANG_US;
  g_mutex_lock(&wake_lock);
  int st;
  while ((st = mb_host_marks_state(id)) == 0 && g_cond_wait_until(&wake_cond, &wake_lock, deadline)) {}
  g_mutex_unlock(&wake_lock);
  return st;
}

static void put_le32(uint8_t *p, uint32_t v) {
  p[0] = (uint8_t)v;
  p[1] = (uint8_t)(v >> 8);
  p[2] = (uint8_t)(v >> 16);
  p[3] = (uint8_t)(v >> 24);
}

// an MBRAWPRE image of w by h (header and `payload` bytes), its pixels a premultiplied pattern of each one's place
static uint8_t *make_raw(uint32_t w, uint32_t h, size_t payload, size_t *len) {
  *len = 16u + payload;
  uint8_t *b = calloc(1, *len);
  memcpy(b, "MBRAWPRE", 8);
  put_le32(b + 8, w);
  put_le32(b + 12, h);
  if (payload == (size_t)w * h * 4u) {
    for (size_t i = 0; i < (size_t)w * h; i++) {
      uint8_t a = (uint8_t)(64u + (i * 7u) % 192u);
      uint8_t r = (uint8_t)(i % 256u), g = (uint8_t)((i / 3u) % 256u), bl = (uint8_t)((i * 5u) % 256u);
      uint8_t *p = b + 16 + i * 4;
      p[0] = r > a ? a : r;
      p[1] = g > a ? a : g;
      p[2] = bl > a ? a : bl;
      p[3] = a;
    }
  }
  return b;
}

// a buffer as a moonbit_bytes_t is (its length in the word two before it: moonbit.h's Moonbit_array_length)
static uint8_t *mb_bytes(size_t n, uint32_t **block) {
  *block = calloc(1, 8 + n);
  (*block)[0] = (uint32_t)n;
  (*block)[1] = (uint32_t)n;
  return (uint8_t *)(*block + 2);
}

static int pixels_are(int id, const uint8_t *want, size_t n) {
  uint32_t *block;
  uint8_t *px = mb_bytes(n, &block);
  int ok = mb_host_image_pixels(id, px) == 1 && memcmp(px, want, n) == 0;
  free(block);
  return ok;
}

// the pool's decodes waited for and their textures made, as frames would, until `id` is no longer 0
static int settle(int id, double *out) {
  gint64 deadline = g_get_monotonic_time() + HANG_US;
  for (;;) {
    gint64 left = deadline - g_get_monotonic_time();
    if (left > 0) mb_images_wait_decoded((double)left / 1000.0);
    mb_images_upload();
    int st = mb_host_image_info(id, out);
    if (st != 0 || left <= 0) return st;
  }
}

static int check_ready_at_once(uint32_t w, uint32_t h, int max_px) {
  size_t len = 0;
  uint8_t *raw = make_raw(w, h, (size_t)w * h * 4u, &len);
  pool_drain();
  int was_wakes = wakes_now();
  told = 0;
  gint64 t0 = g_get_monotonic_time();
  int id = mb_host_image_load_raw_bytes(raw, len, max_px);
  double us = (double)(g_get_monotonic_time() - t0);
  double out[4] = {0, 0, 0, 0};
  CHECK(id > 0);
  CHECK(mb_host_image_info(id, out) == 1);
  CHECK(out[0] == w && out[1] == h && out[2] == w && out[3] == h);
  // (its pixels before its texture is made: as they will be made)
  CHECK(mb_image_tex(id) == 0);
  CHECK(pixels_are(id, raw + 16, (size_t)w * h * 4u));
  mb_images_upload();
  CHECK(mb_image_tex(id) != 0);
  CHECK(mb_image_mips(id) >= 1);
  CHECK(mb_host_image_info(id, out) == 1);
  CHECK(out[0] == w && out[1] == h);
  CHECK(pixels_are(id, raw + 16, (size_t)w * h * 4u));
  mb_images_tell(tell_cb);
  CHECK(told == 0);
  CHECK(wakes_now() == was_wakes);
  printf("linux_image_test: %ux%u MBRAWPRE ready at once in %.3f ms\n", w, h, us / 1000.0);
  free(raw);
  return id;
}

static void check_async(uint32_t ow, uint32_t oh, int max_px, int w, int h) {
  size_t len = 0;
  uint8_t *raw = make_raw(ow, oh, (size_t)ow * oh * 4u, &len);
  told = 0;
  int id = mb_host_image_load_raw_bytes(raw, len, max_px);
  double out[4] = {0, 0, 0, 0};
  CHECK(mb_host_image_info(id, out) == 0);
  CHECK_STATE(settle(id, out), 1);
  CHECK(out[0] == w && out[1] == h && out[2] == ow && out[3] == oh);
  CHECK(mb_image_tex(id) != 0);
  mb_images_tell(tell_cb);
  CHECK(told == 1 && told_id == id && told_state == 1);
  mb_host_image_free(id);
  free(raw);
}

// Losslessly encoded 3 x 2 samples. The RGBA, indexed and Adam7 variants share
// alpha values 255, 0, 127, 193, 42 and 1. The 16-bit sample has distinct low bytes.
static const char rgb_png[] =
    "iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAIAAAASFvFNAAAAGElEQVR4nGP4z8DAAMH/39sLKhk/avgPAEWQB/IqvOTiAAAAAElF"
    "TkSuQmCC";

static void check_png(const char *encoded, int max_px, int fast) {
  gsize n;
  uint8_t *p = g_base64_decode(encoded, &n);
  GBytes *bytes = g_bytes_new_take(p, n);
  cairo_surface_t *sf = png_surface(p, n, full_size_limit(max_px));
  CHECK((sf != NULL) == fast);
  if (sf) cairo_surface_destroy(sf);

  int w, h, ow, oh, rw, rh, ref_ow, ref_oh;
  uint8_t *ref = decode_pixbuf(bytes, max_px, &rw, &rh, &ref_ow, &ref_oh);
  uint8_t *px = decode(bytes, max_px, &w, &h, &ow, &oh);
  CHECK(ref && px);
  if (ref && px) {
    CHECK(w == rw && h == rh && ow == ref_ow && oh == ref_oh);
    CHECK(w == rw && h == rh && !memcmp(px, ref, (size_t)w * h * 4));
    if (max_px == 1) CHECK(w == 1 && h == 1 && ow == 3 && oh == 2);
  }
  free(px);
  free(ref);
  g_bytes_unref(bytes);
}

static void check_png_error(const uint8_t *data, size_t len) {
  int id = mb_host_image_load_raw_bytes(data, len, 512);
  double out[4];
  CHECK(id > 0);
  CHECK_STATE(settle(id, out), -1);
  mb_host_image_free(id);
}

static void check_png_loads(void) {
  CHECK(full_size_limit(INT_MAX) == 4096);
  CHECK(full_size_limit(512) == 1024);
  check_png(rgb_png, INT_MAX, 1);
  check_png(rgb_png, 1, 0);  // downscale
  check_png(rgb_png, 0, 0);  // retain the loader's size for a nonpositive request
  check_png(  // RGBA
      "iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAYAAACddGYaAAAAIElEQVR4nGP4z8DwHwiB4H89w//39gcFlYy1HjX8ZwQAgrMKXCZj"
      "hgwAAAAASUVORK5CYII=",
      2, 1);
  check_png(  // grayscale
      "iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAAAAAC4HznGAAAAEElEQVR4nGNgYExkaPj3HwAGbgLgVmVS9AAAAABJRU5ErkJggg==",
      2, 1);
  check_png(  // palette with tRNS
      "iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAMAAACqqpYoAAAAElBMVEX/AAAA/wAAAP//7z8RIjPigP/P/pdmAAAABnRSTlP/AH/B"
      "KgExPxxeAAAAEElEQVR4nGNgYGRiYGZhBQAALgAQEtlogwAAAABJRU5ErkJggg==",
      2, 1);
  check_png(  // Adam7
      "iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAYAAAHqc1aMAAAAHklEQVR4nGP4z8AARAz/66H0e/uDgkrGWo8a/jMCAIorClxd/Pod"
      "AAAAAElFTkSuQmCC",
      2, 1);
  check_png(  // 16-bit RGBA
      "iVBORw0KGgoAAAANSUhEUgAAAAMAAAACEAYAAADN5LpZAAAAL0lEQVR4nGP4z8Dwn+E/iISwILz6BiD9XsD+wEE7wXdKd43PaF19"
      "JNtQ/5+B8R8AVF8X6Z2gAYMAAAAASUVORK5CYII=",
      2, 0);
  check_png(  // eXIf orientation 6 after IDAT, applied by loaders supporting PNG orientation
      "iVBORw0KGgoAAAANSUhEUgAAAAMAAAACCAIAAAASFvFNAAAAGElEQVR4nGP4z8DAAMH/39sLKhk/avgPAEWQB/IqvOTiAAAAGmVY"
      "SWZJSSoACAAAAAEAEgEDAAEAAAAGAAAAAAAAALdIESkAAAAASUVORK5CYII=",
      2, 0);

  gsize n;
  uint8_t *p = g_base64_decode(rgb_png, &n);
  for (size_t i = 0; i < n; i++) CHECK(!plain_png(p, i, 4096));
  CHECK(!plain_png(p, n, 2));  // largest side is 3
  CHECK(plain_png(p, n, 3));
  check_png_error(p, 20);  // truncated IHDR
  p[41] ^= 1;  // invalid compressed data, intact chunk boundaries
  CHECK(plain_png(p, n, 4096));
  CHECK(png_surface(p, n, 4096) == NULL);
  check_png_error(p, n);
  memset(p + 33, 0xff, 4);  // oversized IDAT length
  CHECK(!plain_png(p, n, 4096));
  g_free(p);
}

int main(void) {
  EGLDisplay dpy = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
  if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, NULL, NULL)) {
    fprintf(stderr, "linux_image_test: no surfaceless EGL display\n");
    return 1;
  }
  eglBindAPI(EGL_OPENGL_ES_API);
  static const EGLint ctx_attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
  EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, ctx_attrs);
  if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
    fprintf(stderr, "linux_image_test: failed to create GLES3 context\n");
    return 1;
  }
  // 0. no context yet (its largest texture not known): a long thin one past the least any makes (2048) goes to the
  //    pool, never said 1 x 4096 at once and shrunk as its texture is made
  {
    CHECK(g_atomic_int_get(&gl_max_tex) == 0);
    size_t len = 0;
    uint8_t *raw = make_raw(1, 4096, 4096u * 4u, &len);
    told = 0;
    int id = mb_host_image_load_raw_bytes(raw, len, 0);
    double out[4] = {0, 0, 0, 0};
    CHECK(mb_host_image_info(id, out) == 0);
    CHECK_STATE(settle(id, out), 1);
    CHECK(out[0] == 1 && out[1] == 4096 && out[2] == 1 && out[3] == 4096);
    mb_images_tell(tell_cb);
    CHECK(told == 1 && told_id == id);
    mb_host_image_free(id);
    free(raw);
  }
  // (as the first frame does: the context's largest texture known)
  mb_images_upload();
  CHECK(g_atomic_int_get(&gl_max_tex) >= 4096);
  // the same once it is known: ready at once
  {
    int id = check_ready_at_once(1, 4096, 0);
    mb_host_image_free(id);
  }

  // 1. small, no downscale: ready at once
  int a = check_ready_at_once(32, 32, 32);
  int b = check_ready_at_once(64, 64, 64);
  mb_host_image_free(b);
  b = check_ready_at_once(64, 64, 0);
  mb_host_image_free(b);
  b = check_ready_at_once(17, 5, 64);
  mb_host_image_free(b);
  b = check_ready_at_once(256, 256, 256);  // (MB_RAW_PREMUL_SYNC_MAX_PIXELS exactly)
  mb_host_image_free(b);

  // 2. bigger, or to downscale: on the pool as before
  check_async(300, 300, 300, 300, 300);
  check_async(257, 256, 512, 257, 256);
  check_async(32, 32, 16, 16, 16);
  pool_drain();

  // 3. the magic, not an MBRAWPRE image: failed at once, told nothing
  {
    told = 0;
    int was_wakes = wakes_now();
    double out[4] = {0, 0, 0, 0};
    const uint8_t trunc_hdr[12] = {'M', 'B', 'R', 'A', 'W', 'P', 'R', 'E', 1, 0, 0, 0};
    int id0 = mb_host_image_load_raw_bytes(trunc_hdr, sizeof trunc_hdr, 64);
    CHECK(id0 > 0 && mb_host_image_info(id0, out) == -1);
    mb_host_image_free(id0);
    struct {
      uint32_t w, h;
      size_t pay;
    } bads[] = {
        {2, 2, 12}, {0, 2, 0}, {2, 0, 0}, {16385, 1, 0}, {65536, 65536, 0}, {1, 1, 5}, {32, 32, 32 * 32 * 4 - 1},
    };
    for (size_t i = 0; i < sizeof bads / sizeof bads[0]; i++) {
      size_t len = 0;
      uint8_t *bad = make_raw(bads[i].w, bads[i].h, bads[i].pay, &len);
      int id = mb_host_image_load_raw_bytes(bad, len, 64);
      CHECK(id > 0 && mb_host_image_info(id, out) == -1);
      mb_host_image_free(id);
      free(bad);
    }
    mb_images_upload();
    mb_images_tell(tell_cb);
    CHECK(told == 0);
    CHECK(wakes_now() == was_wakes);
  }

  // 4. a new context. `c`, ready at once, its texture not made yet: not decoded again (nothing on the pool to land
  //    while the next upload makes its texture from the pixels it has, and stay), its texture made from those; `d`, its
  //    texture made: decoded again from its kept bytes. Each told once, no pixels left waiting after.
  {
    mb_host_image_free(a);
    size_t len = 0;
    uint8_t *raw = make_raw(48, 40, 48u * 40u * 4u, &len);
    int c = mb_host_image_load_raw_bytes(raw, len, 48);
    double out[4] = {0, 0, 0, 0};
    CHECK(mb_host_image_info(c, out) == 1 && mb_image_tex(c) == 0);
    uint8_t *c_px = imgs[c].px;
    CHECK(c_px != NULL);
    told = 0;
    int was_wakes = wakes_now();
    mb_images_lost();
    CHECK(mb_host_image_info(c, out) == 0);
    pool_drain();
    CHECK(wakes_now() == was_wakes);  // (nothing decoded on the pool)
    CHECK(imgs[c].px == c_px);
    mb_images_upload();
    CHECK(mb_host_image_info(c, out) == 1 && out[0] == 48 && out[1] == 40);
    CHECK(mb_image_tex(c) != 0 && imgs[c].px == NULL);
    CHECK(pixels_are(c, raw + 16, 48u * 40u * 4u));
    mb_images_tell(tell_cb);
    CHECK(told == 1 && told_id == c && told_state == 1);

    int d = mb_host_image_load_raw_bytes(raw, len, 48);
    mb_images_upload();
    CHECK(mb_image_tex(d) != 0);
    told = 0;
    mb_images_lost();
    CHECK(mb_host_image_info(c, out) == 0 && mb_host_image_info(d, out) == 0);
    CHECK_STATE(settle(c, out), 1);
    CHECK(out[0] == 48 && out[1] == 40);
    CHECK_STATE(settle(d, out), 1);
    CHECK(out[0] == 48 && out[1] == 40);
    CHECK(mb_image_tex(c) != 0 && mb_image_tex(d) != 0);
    CHECK(pixels_are(d, raw + 16, 48u * 40u * 4u));
    CHECK(imgs[c].px == NULL && imgs[d].px == NULL);
    mb_images_tell(tell_cb);
    CHECK(told == 2);
    mb_host_image_free(c);
    mb_host_image_free(d);
    free(raw);
  }

  check_png_loads();

  // 5. draw_marks: all mark kinds (box, arrow, pen, words) + numbered pins, scaled coordinates,
  //    determinism, MB_OUTSIDE_MARKS notification, and invalid-input error paths.
  {
    const int MW = 120, MH = 80;
    cairo_surface_t *base = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, MW, MH);
    cairo_t *bcr = cairo_create(base);
    cairo_set_source_rgb(bcr, 0.25, 0.25, 0.25);
    cairo_paint(bcr);
    cairo_destroy(bcr);
    cairo_surface_flush(base);
    GByteArray *src_png = g_byte_array_new();
    CHECK(cairo_surface_write_to_png_stream(base, mk_png_write, src_png) == CAIRO_STATUS_SUCCESS);
    cairo_surface_destroy(base);
    CHECK(src_png->len > 8);
    CHECK(plain_png(src_png->data, src_png->len, 16384));

    const char *spec =
        "{\"w\":60,\"h\":40,\"marks\":["
        "{\"kind\":\"box\",\"color\":4278190335,\"halo\":4294967295,\"w\":2,\"pts\":[4,4,26,20],\"n\":1},"
        "{\"kind\":\"arrow\",\"color\":16711935,\"halo\":4294967295,\"w\":2,\"pts\":[30,8,54,28],\"n\":2},"
        "{\"kind\":\"pen\",\"color\":65535,\"halo\":4294967295,\"w\":2,\"pts\":[6,30,16,24,26,34,36,28],\"n\":0},"
        "{\"kind\":\"words\",\"color\":4294902015,\"halo\":255,\"w\":8,\"pts\":[8,18],\"text\":\"Hi 中文\",\"n\":0}"
        "]}";

    marks_told = 0;
    int32_t mid1 = mb_marks_start_raw(src_png->data, src_png->len, spec, strlen(spec));
    CHECK(mid1 > 0);
    CHECK_STATE(wait_marks_done(mid1), 1);
    mb_marks_tell(marks_tell_cb);
    CHECK(marks_told == 1 && marks_told_id == mid1 && marks_told_state == 1);

    uint8_t *out1 = NULL;
    size_t out1_len = 0;
    CHECK(mb_marks_take_png_raw(mid1, &out1, &out1_len) == 1);
    CHECK(out1 != NULL && out1_len > 8);
    CHECK(out1 && out1_len > 8 && memcmp(out1, "\x89PNG\r\n\x1a\n", 8) == 0);
    CHECK(mb_host_marks_state(mid1) == -1);
    uint8_t *again = NULL;
    size_t again_len = 0;
    CHECK(mb_marks_take_png_raw(mid1, &again, &again_len) == 0);

    // Decode output PNG and verify dimensions + modified pixels
    GdkPixbufLoader *dl = gdk_pixbuf_loader_new();
    CHECK(out1 && gdk_pixbuf_loader_write(dl, out1, out1_len, NULL));
    CHECK(gdk_pixbuf_loader_close(dl, NULL));
    GdkPixbuf *dpb = gdk_pixbuf_loader_get_pixbuf(dl);
    CHECK(dpb != NULL);
    if (dpb) {
      CHECK(gdk_pixbuf_get_width(dpb) == MW && gdk_pixbuf_get_height(dpb) == MH);
      const guchar *px = gdk_pixbuf_read_pixels(dpb);
      int st = gdk_pixbuf_get_rowstride(dpb);
      int ch = gdk_pixbuf_get_n_channels(dpb);
      int changed = 0;
      for (int y = 0; y < MH; y++) {
        const guchar *r = px + (size_t)y * (size_t)st;
        for (int x = 0; x < MW; x++) {
          if (abs((int)r[x * ch] - 64) > 10 || abs((int)r[x * ch + 1] - 64) > 10 ||
              abs((int)r[x * ch + 2] - 64) > 10) {
            changed++;
          }
        }
      }
      CHECK(changed > 100);
    }
    g_object_unref(dl);

    // Determinism across two runs
    int32_t mid2 = mb_marks_start_raw(src_png->data, src_png->len, spec, strlen(spec));
    CHECK(mid2 > 0);
    CHECK_STATE(wait_marks_done(mid2), 1);
    uint8_t *out2 = NULL;
    size_t out2_len = 0;
    CHECK(mb_marks_take_png_raw(mid2, &out2, &out2_len) == 1);
    CHECK(out1 && out2 && out2_len == out1_len && memcmp(out1, out2, out1_len) == 0);
    free(out1);
    free(out2);

    // Invalid JSON -> fails (-1) and tells MB_OUTSIDE_MARKS
    marks_told = 0;
    int32_t bad_json = mb_marks_start_raw(src_png->data, src_png->len, "{not json", 9);
    CHECK(bad_json > 0);
    CHECK_STATE(wait_marks_done(bad_json), -1);
    mb_marks_tell(marks_tell_cb);
    CHECK(marks_told == 1 && marks_told_id == bad_json && marks_told_state == -1);

    // Invalid image bytes -> fails (-1)
    const uint8_t junk[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    int32_t bad_img = mb_marks_start_raw(junk, sizeof junk, spec, strlen(spec));
    CHECK(bad_img > 0);
    CHECK_STATE(wait_marks_done(bad_img), -1);

    // Empty / invalid id guards
    CHECK(mb_marks_start_raw(NULL, 0, spec, strlen(spec)) == 0);
    CHECK(mb_host_marks_state(0) == -1);
    CHECK(mb_host_marks_state(-1) == -1);
    CHECK(mb_host_marks_state(99999) == -1);

    g_byte_array_free(src_png, TRUE);
    if (marks_pool) {
      g_thread_pool_free(marks_pool, FALSE, TRUE);
      marks_pool = NULL;
    }
    printf("linux_image_test: draw_marks ok\n");
  }

  eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
  eglDestroyContext(dpy, ctx);
  eglTerminate(dpy);
  if (failed) {
    fprintf(stderr, "linux_image_test: %d failed\n", failed);
    return 1;
  }
  printf("linux_image_test: OK\n");
  return 0;
}
