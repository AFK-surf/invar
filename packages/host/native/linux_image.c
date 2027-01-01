// Images on Linux: Cairo reads plain PNGs at full size. Otherwise gdk-pixbuf decodes on the same small pool (its loader told
// the size as it learns the picture's: the JPEG loader then decodes at a reduced size), turned by the EXIF
// orientation, premultiplied; the texture made from that in the GL context as the next frame begins, and only then
// the image ready (its decode told). A file's path (file:// too), or http(s) through libsoup; or bytes. What it was
// made from kept, to decode it again for a new context. Also a PDF's pages drawn into images (poppler's, below).
#include <dlfcn.h>
#include <cairo.h>
#include <epoxy/gl.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <glib.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "linux.h"
#include "invar_env.h"
#include "linux_soup.h"
#include "mini_json.h"
#include "raw_premul.h"
#include "cr_mips.h"

typedef struct {
  int state;  // 0 decoding, 1 ready, -1 failed or freed
  int w, h, ow, oh, mips;
  GLuint tex;
  uint8_t *px;  // decoded, its texture not made yet (premultiplied RGBA, w × h)
  int untold;   // decoded (or failed), not yet told to the app (mb_images_tell)
  int told;     // its first decode told: not again when decoded anew for a new context
  int max_px;
  char *src;    // what it was made from: a path or a URL, or
  GBytes *data;
  struct page *page;  // a PDF's page (pdf_page_load)
} image;

// by id (ids are not reused); the main thread grows it, the pool's threads fill entries in (under lock)
static image *imgs;
static int nimgs, img_cap;
static GMutex lock;
static GCond img_cond;
static GThreadPool *pool;
static int log_times;
static gint gl_max_tex = 0;

static void work(gpointer item, gpointer user);
static uint8_t *draw_page(struct page *pg, int max_px, int *w, int *h, int *ow, int *oh);
static struct page *page_hold(struct page *pg);
static void page_free(struct page *pg);

static void setup(void) {
  if (pool) return;
  // a few at a time, so a grid scrolled fast doesn't keep every core busy with pictures already off screen
  pool = g_thread_pool_new(work, NULL, 3, FALSE, NULL);
  const char *b = invar_getenv("INVAR_BENCH");
  log_times = b && atoi(b) != 0;
}

typedef struct {
  int max_px, sw, sh;
} sizing;

// Largest side we keep at full resolution. Clamp before doubling, even for INT_MAX.
static int full_size_limit(int max_px) { return max_px > 0 ? MIN(max_px, 2048) * 2 : 0; }

// the size to decode at (gdk-pixbuf's loader, as it learns the picture's): at most max_px a side
static void size_prepared(GdkPixbufLoader *l, int w, int h, gpointer data) {
  sizing *s = data;
  s->sw = w;
  s->sh = h;
  int big = w > h ? w : h;
  double k = big <= full_size_limit(s->max_px) ? 1.0 : fmin(1.0, s->max_px / (double)big);
  if (k < 1) {
    int tw = (int)lround(w * k), th = (int)lround(h * k);
    gdk_pixbuf_loader_set_size(l, tw > 0 ? tw : 1, th > 0 ? th : 1);
  }
}

static GBytes *fetch(const char *url) {
  const MbSoupApi *soup = mb_soup_load();
  if (!soup) return NULL;
  static SoupSession *session;
  static GMutex once;
  g_mutex_lock(&once);
  if (!session) session = soup->soup_session_new();
  g_mutex_unlock(&once);
  if (!session) return NULL;
  SoupMessage *m = soup->soup_message_new("GET", url);
  if (!m) return NULL;
  GBytes *b = soup->soup_session_send_and_read(session, m, NULL, NULL);
  if (b && soup->soup_message_get_status(m) != MB_SOUP_STATUS_OK) {
    g_bytes_unref(b);
    b = NULL;
  }
  g_object_unref(m);
  return b;
}

static uint32_t png_u32(const uint8_t *p) {
  uint32_t v;
  memcpy(&v, p, sizeof v);
  return GUINT32_FROM_BE(v);
}

// Avoid starting a decoder process for a snapshot. Leave orientation, color profiles,
// animation, 16-bit samples and anything needing a resize to the usual loader.
static int plain_png(const uint8_t *p, size_t n, uint32_t limit) {
  if (n < 33 || memcmp(p, "\x89PNG\r\n\x1a\n", 8) || png_u32(p + 8) != 13 || memcmp(p + 12, "IHDR", 4)) return 0;
  uint32_t w = png_u32(p + 16), h = png_u32(p + 20);
  if (!w || !h || w > limit || h > limit || p[24] > 8) return 0;
  p += 33;
  n -= 33;
  int pixels = 0;
  while (n >= 12) {
    size_t len = png_u32(p);
    if (len > n - 12) return 0;
    const uint8_t *type = p + 4;
    if (!memcmp(type, "IEND", 4)) return pixels && !len && n == 12;
    if (!memcmp(type, "IDAT", 4)) {
      if (len) pixels = 1;
    } else if (memcmp(type, "PLTE", 4) && memcmp(type, "tRNS", 4) && memcmp(type, "bKGD", 4)) {
      return 0;
    }
    p += len + 12;
    n -= len + 12;
  }
  return 0;
}

typedef struct {
  const uint8_t *p;
  size_t left;
} png_input;

static cairo_status_t read_png(void *closure, unsigned char *dst, unsigned int len) {
  png_input *in = closure;
  if (len > in->left) return CAIRO_STATUS_READ_ERROR;
  memcpy(dst, in->p, len);
  in->p += len;
  in->left -= len;
  return CAIRO_STATUS_SUCCESS;
}

static cairo_surface_t *png_surface(const uint8_t *p, size_t n, uint32_t limit) {
  if (!plain_png(p, n, limit)) return NULL;
  png_input in = {p, n};
  cairo_surface_t *sf = cairo_image_surface_create_from_png_stream(read_png, &in);
  cairo_format_t fmt = cairo_image_surface_get_format(sf);
  if (cairo_surface_status(sf) == CAIRO_STATUS_SUCCESS && (fmt == CAIRO_FORMAT_ARGB32 || fmt == CAIRO_FORMAT_RGB24))
    return sf;
  cairo_surface_destroy(sf);
  return NULL;
}

static uint8_t *decode_pixbuf(GBytes *bytes, int max_px, int *w, int *h, int *ow, int *oh) {
  sizing s = {max_px, 0, 0};
  GdkPixbufLoader *l = gdk_pixbuf_loader_new();
  g_signal_connect(l, "size-prepared", G_CALLBACK(size_prepared), &s);
  gsize n = 0;
  const guchar *d = g_bytes_get_data(bytes, &n);
  int ok = gdk_pixbuf_loader_write(l, d, n, NULL);
  ok = gdk_pixbuf_loader_close(l, NULL) && ok;
  GdkPixbuf *pb = ok ? gdk_pixbuf_loader_get_pixbuf(l) : NULL;
  uint8_t *out = NULL;
  if (pb) {
    const char *o = gdk_pixbuf_get_option(pb, "orientation");
    int turned = o && atoi(o) >= 5 && atoi(o) <= 8;
    *ow = turned ? s.sh : s.sw;
    *oh = turned ? s.sw : s.sh;
    GdkPixbuf *up = gdk_pixbuf_apply_embedded_orientation(pb);
    int pw = gdk_pixbuf_get_width(up), ph = gdk_pixbuf_get_height(up), stride = gdk_pixbuf_get_rowstride(up);
    int ch = gdk_pixbuf_get_n_channels(up), alpha = gdk_pixbuf_get_has_alpha(up);
    const guchar *src = gdk_pixbuf_read_pixels(up);
    out = malloc((size_t)pw * ph * 4);
    for (int y = 0; y < ph; y++) {
      const guchar *r = src + (size_t)y * stride;
      uint8_t *o4 = out + (size_t)y * pw * 4;
      for (int x = 0; x < pw; x++) {
        int a = alpha ? r[x * ch + 3] : 255;
        o4[x * 4] = (uint8_t)((r[x * ch] * a + 127) / 255);
        o4[x * 4 + 1] = (uint8_t)((r[x * ch + 1] * a + 127) / 255);
        o4[x * 4 + 2] = (uint8_t)((r[x * ch + 2] * a + 127) / 255);
        o4[x * 4 + 3] = (uint8_t)a;
      }
    }
    *w = pw;
    *h = ph;
    g_object_unref(up);
  }
  g_object_unref(l);
  return out;
}

// Native-endian Cairo words are already premultiplied. RGB24's top byte is unused.
static uint8_t *decode(GBytes *bytes, int max_px, int *w, int *h, int *ow, int *oh) {
  gsize n;
  const uint8_t *d = g_bytes_get_data(bytes, &n);
  cairo_surface_t *sf = png_surface(d, n, full_size_limit(max_px));
  if (!sf) return decode_pixbuf(bytes, max_px, w, h, ow, oh);
  cairo_surface_flush(sf);
  *w = *ow = cairo_image_surface_get_width(sf);
  *h = *oh = cairo_image_surface_get_height(sf);
  int rgb = cairo_image_surface_get_format(sf) == CAIRO_FORMAT_RGB24;
  const uint8_t *src = cairo_image_surface_get_data(sf);
  int stride = cairo_image_surface_get_stride(sf);
  uint8_t *out = malloc((size_t)*w * *h * 4);
  if (out) {
    uint8_t *dst = out;
    for (int y = 0; y < *h; y++) {
      const uint32_t *row = (const uint32_t *)(src + (size_t)y * stride);
      for (int x = 0; x < *w; x++) {
        uint32_t p = row[x];
        *dst++ = (uint8_t)(p >> 16);
        *dst++ = (uint8_t)(p >> 8);
        *dst++ = (uint8_t)p;
        *dst++ = rgb ? 255 : (uint8_t)(p >> 24);
      }
    }
  }
  cairo_surface_destroy(sf);
  return out;
}

static void work(gpointer item, gpointer user) {
  (void)user;
  int id = GPOINTER_TO_INT(item);
  gint64 t0 = g_get_monotonic_time();
  g_mutex_lock(&lock);
  char *src = g_strdup(imgs[id].src);
  GBytes *data = imgs[id].data ? g_bytes_ref(imgs[id].data) : NULL;
  // (a page of its own, its document held: the image may be freed while it is drawn)
  struct page *page = imgs[id].page ? page_hold(imgs[id].page) : NULL;
  int max_px = imgs[id].max_px;
  g_mutex_unlock(&lock);
  if (page) {
    int w = 0, h = 0, ow = 0, oh = 0;
    uint8_t *px = draw_page(page, max_px, &w, &h, &ow, &oh);
    page_free(page);
    g_mutex_lock(&lock);
    image *im = &imgs[id];
    if (im->state == 0 && !im->px) {
      im->w = w, im->h = h, im->ow = ow, im->oh = oh;
      im->px = px;
      if (!px) im->state = -1, im->untold = !im->told;
      px = NULL;
    }
    g_cond_broadcast(&img_cond);
    g_mutex_unlock(&lock);
    free(px);  // freed meanwhile
    mb_app_wake();
    return;
  }
  if (!data && src) {
    if (!strncmp(src, "http://", 7) || !strncmp(src, "https://", 8)) {
      data = fetch(src);
    } else {
      const char *path = !strncmp(src, "file://", 7) ? src + 7 : src;
      gchar *d = NULL;
      gsize n = 0;
      if (g_file_get_contents(path, &d, &n, NULL)) data = g_bytes_new_take(d, n);
    }
  }
  int w = 0, h = 0, ow = 0, oh = 0;
  uint8_t *px = NULL;
  if (data) {
    gsize raw_n = 0;
    const uint8_t *raw_d = g_bytes_get_data(data, &raw_n);
    if (mb_raw_premul_is(raw_d, raw_n)) {
      int rw = 0, rh = 0;
      if (mb_raw_premul_parse(raw_d, raw_n, &rw, &rh)) {
        int mt = g_atomic_int_get(&gl_max_tex);
        int tw = 0, th = 0;
        mb_raw_premul_target_size(rw, rh, max_px, mt > 0 ? mt : 16384, &tw, &th);
        px = malloc((size_t)tw * (size_t)th * 4u);
        if (px) {
          if (tw == rw && th == rh) {
            memcpy(px, raw_d + MB_RAW_PREMUL_HEADER_BYTES, (size_t)tw * (size_t)th * 4u);
          } else {
            mb_raw_premul_downscale(raw_d + MB_RAW_PREMUL_HEADER_BYTES, rw, rh, px, tw, th);
          }
          w = tw;
          h = th;
          ow = rw;
          oh = rh;
        }
      }
    } else {
      px = decode(data, max_px, &w, &h, &ow, &oh);
    }
  }
  if (data) g_bytes_unref(data);
  if (log_times)
    fprintf(stdout, "image %dx%d -> %dx%d in %.1f ms: %s\n", ow, oh, w, h, (g_get_monotonic_time() - t0) / 1000.0,
            src ? src : "(bytes)");
  g_free(src);
  g_mutex_lock(&lock);
  image *im = &imgs[id];
  if (im->state == 0 && !im->px) {
    im->w = w, im->h = h, im->ow = ow, im->oh = oh;
    im->px = px;
    if (!px) {
      im->state = -1;
      im->untold = !im->told;
    }
    px = NULL;
  }
  g_cond_broadcast(&img_cond);
  g_mutex_unlock(&lock);
  free(px);  // freed meanwhile
  mb_app_wake();
}

// an image made from a path or a URL, bytes, or a PDF's page, as one of the pool's threads gets to it
static int start_page(char *src, GBytes *data, struct page *page, int max_px) {
  setup();
  g_mutex_lock(&lock);
  if (nimgs == 0) nimgs = 1;  // 0 is no image
  if (nimgs >= img_cap) {
    img_cap = img_cap ? img_cap * 2 : 256;
    imgs = realloc(imgs, (size_t)img_cap * sizeof *imgs);
  }
  int id = nimgs++;
  imgs[id] = (image){0};
  imgs[id].src = src;
  imgs[id].data = data;
  imgs[id].page = page;
  imgs[id].max_px = max_px;
  g_mutex_unlock(&lock);
  g_thread_pool_push(pool, GINT_TO_POINTER(id), NULL);
  return id;
}

static int start(char *src, GBytes *data, int max_px) { return start_page(src, data, NULL, max_px); }

static char *utf8_of(moonbit_string_t s) {
  glong n = 0;
  return g_utf16_to_utf8((const gunichar2 *)s, Moonbit_array_length(s), NULL, &n, NULL);
}

int32_t mb_host_image_load(moonbit_string_t s, int32_t max_px) {
  char *src = utf8_of(s);
  return start(src ? src : g_strdup(""), NULL, max_px);
}

// A small MBRAWPRE image needing no downscale (raw_premul.h's mb_raw_premul_sync_ok) ready as the load returns: its
// pixels copied here, on the main thread, its texture made by the next mb_images_upload (the frame's, before it is
// drawn: mb_render_present), so it shows in the frame that asked for it, not one frame late. Its bytes kept (as
// start's) to make it again for a new context. Bytes with the magic that do not parse fail here too (state -1 at once),
// never handed to gdk-pixbuf. Neither is told (mb_images_tell: told already) nor wakes the app: it reads the state as
// it asks (mb_host_image_info), at once. 0: not one made here (too big, to downscale), left to the pool as before.
static int load_raw_premul_now(const uint8_t *d, size_t n, int max_px) {
  if (!mb_raw_premul_is(d, n)) return 0;
  int w = 0, h = 0;
  uint8_t *px = NULL;
  if (mb_raw_premul_parse(d, n, &w, &h)) {
    // (no context yet: the least any GLES3 one makes, 2048, so a size read now is never shrunk as its texture is made)
    int mt = g_atomic_int_get(&gl_max_tex);
    int tw = 0, th = 0;
    mb_raw_premul_target_size(w, h, max_px, mt > 0 ? mt : 2048, &tw, &th);
    if (!mb_raw_premul_sync_ok(w, h, tw, th)) return 0;
    px = malloc((size_t)w * (size_t)h * 4u);
    if (!px) return 0;
    memcpy(px, d + MB_RAW_PREMUL_HEADER_BYTES, (size_t)w * (size_t)h * 4u);
  }
  setup();
  g_mutex_lock(&lock);
  if (nimgs == 0) nimgs = 1;  // 0 is no image
  if (nimgs >= img_cap) {
    img_cap = img_cap ? img_cap * 2 : 256;
    imgs = realloc(imgs, (size_t)img_cap * sizeof *imgs);
  }
  int id = nimgs++;
  imgs[id] = (image){0};
  imgs[id].max_px = max_px;
  imgs[id].told = 1;
  if (px) {
    imgs[id].state = 1;
    imgs[id].w = imgs[id].ow = w;
    imgs[id].h = imgs[id].oh = h;
    imgs[id].px = px;
    imgs[id].data = g_bytes_new(d, (gsize)n);
  } else {
    imgs[id].state = -1;
  }
  g_mutex_unlock(&lock);
  return id;
}

int32_t mb_host_image_load_raw_bytes(const uint8_t *data, size_t len, int32_t max_px) {
  int now = (data && len > 0) ? load_raw_premul_now(data, len, max_px) : 0;
  if (now) return now;
  return start(NULL, g_bytes_new(data, (gsize)len), max_px);
}

int32_t mb_host_image_load_bytes(moonbit_bytes_t data, int32_t max_px) {
  return mb_host_image_load_raw_bytes(data, (size_t)Moonbit_array_length(data), max_px);
}

int32_t mb_host_image_info(int32_t id, double *out) {
  if (id <= 0 || id >= nimgs) return -1;
  g_mutex_lock(&lock);
  image im = imgs[id];
  g_mutex_unlock(&lock);
  if (im.state == 1) {
    out[0] = im.w, out[1] = im.h, out[2] = im.ow, out[3] = im.oh;
  }
  return im.state;
}

static void tex_gone(GLuint t);

void mb_host_image_free(int32_t id) {
  if (id <= 0 || id >= nimgs) return;
  g_mutex_lock(&lock);
  image im = imgs[id];
  imgs[id] = (image){-1};
  g_mutex_unlock(&lock);
  tex_gone(im.tex);
  free(im.px);
  g_free(im.src);
  if (im.data) g_bytes_unref(im.data);
  if (im.page) page_free(im.page);
}

// the textures of images freed, deleted as the next frame's are made (the context current then)
static GLuint *gone_texs;
static int n_gone, gone_cap;

static void tex_gone(GLuint t) {
  if (!t) return;
  if (n_gone == gone_cap) {
    gone_cap = gone_cap ? gone_cap * 2 : 64;
    gone_texs = realloc(gone_texs, sizeof *gone_texs * (size_t)gone_cap);
  }
  gone_texs[n_gone++] = t;
}

static GLuint make_tex(const uint8_t *px, int w, int h, int *out_mips) {
  for (int i = 0; i < 8 && glGetError() != GL_NO_ERROR; i++) {}
  GLuint t = 0;
  glGenTextures(1, &t);
  glBindTexture(GL_TEXTURE_2D, t);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
  if (glGetError() != GL_NO_ERROR) {
    glDeleteTextures(1, &t);
    if (out_mips) *out_mips = 1;
    return 0;
  }
  int mips = mb_cr_mip_count(w, h);
  int built = 1;
  if (mips > 1) {
    int mw = w, mh = h;
    uint8_t *tmp = malloc(mb_cr_mip_ring_bytes(w));
    uint8_t *cur = NULL;
    const uint8_t *prev = px;
    if (tmp) {
      for (int lv = 1; lv < mips; lv++) {
        int nw = mw > 1 ? (mw >> 1) : 1;
        int nh = mh > 1 ? (mh >> 1) : 1;
        uint8_t *dst = malloc((size_t)nw * (size_t)nh * 4u);
        if (!dst) break;
        mb_cr_mip_step(prev, mw, mh, dst, tmp, 0);
        glTexImage2D(GL_TEXTURE_2D, lv, GL_RGBA8, nw, nh, 0, GL_RGBA, GL_UNSIGNED_BYTE, dst);
        if (glGetError() != GL_NO_ERROR) {
          free(dst);
          break;
        }
        free(cur);
        cur = dst;
        prev = dst;
        mw = nw;
        mh = nh;
        built = lv + 1;
      }
    }
    free(cur);
    free(tmp);
  }
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, built - 1);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, built > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
  if (out_mips) *out_mips = built;
  return t;
}

void mb_images_wait_decoded(double ms) {
  if (!pool) return;
  gint64 deadline = g_get_monotonic_time() + (gint64)((ms > 0.0 ? ms : 1.0) * 1000.0);
  g_mutex_lock(&lock);
  for (;;) {
    int pending = 0, ready_px = 0;
    for (int id = 1; id < nimgs; id++) {
      if (imgs[id].state == 0) {
        pending = 1;
        if (imgs[id].px) {
          ready_px = 1;
          break;
        }
      }
    }
    if (!pending || ready_px) break;
    if (!g_cond_wait_until(&img_cond, &lock, deadline)) break;
  }
  g_mutex_unlock(&lock);
}

void mb_images_upload(void) {
  if (n_gone) {
    glDeleteTextures(n_gone, gone_texs);
    n_gone = 0;
  }
  int mt = g_atomic_int_get(&gl_max_tex);
  if (mt == 0) {
    GLint v = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v);
    mt = v >= 2048 ? (int)v : 2048;
    g_atomic_int_set(&gl_max_tex, mt);
  }
  if (!pool) return;
  for (int id = 1; id < nimgs; id++) {
    g_mutex_lock(&lock);
    image *im = &imgs[id];
    // (decoded on the pool's threads, or ready already with its texture still to make: load_raw_premul_now's)
    int was = im->state;
    uint8_t *px = (was == 0 || (was == 1 && !im->tex)) ? im->px : NULL;
    int w = im->w, h = im->h;
    if (px) im->px = NULL;
    g_mutex_unlock(&lock);
    if (!px) continue;
    int resized = 0;
    if (w > mt || h > mt) {
      int nw = 0, nh = 0;
      mb_raw_premul_target_size(w, h, mt, mt, &nw, &nh);
      uint8_t *scaled = malloc((size_t)nw * (size_t)nh * 4u);
      if (scaled) {
        mb_raw_premul_downscale(px, w, h, scaled, nw, nh);
        free(px);
        px = scaled;
        w = nw;
        h = nh;
        resized = 1;
      } else {
        free(px);
        px = NULL;
      }
    }
    int mips = 1;
    GLuint t = px ? make_tex(px, w, h, &mips) : 0;
    free(px);
    g_mutex_lock(&lock);
    if (imgs[id].state == was && (was == 0 || !imgs[id].tex)) {
      if (t != 0) {
        if (resized) {
          imgs[id].w = w;
          imgs[id].h = h;
        }
        imgs[id].tex = t;
        imgs[id].mips = mips;
        imgs[id].state = 1;
        imgs[id].untold = !imgs[id].told;
        t = 0;
      } else {
        imgs[id].state = -1;
        // (one the app read ready at once: told it failed, as one ready failing on a new context would be)
        imgs[id].untold = was == 1 || !imgs[id].told;
      }
    }
    g_mutex_unlock(&lock);
    tex_gone(t);
  }
}

void mb_images_tell(mb_outside_fn f) {
  if (!pool) return;  // no image asked for yet
  for (int id = 1; id < nimgs; id++) {
    g_mutex_lock(&lock);
    int tell = imgs[id].untold && imgs[id].state != 0;
    int state = imgs[id].state;
    if (tell) imgs[id].untold = 0, imgs[id].told = 1;
    g_mutex_unlock(&lock);
    if (tell && f) f(MB_OUTSIDE_IMAGE, id, state);
  }
}

unsigned mb_image_tex(int id) {
  if (id <= 0 || id >= nimgs) return 0;
  return imgs[id].state == 1 ? imgs[id].tex : 0;
}

int32_t mb_host_image_mipmap_status(int32_t id) {
  if (id <= 0 || id >= nimgs) return 0;
  g_mutex_lock(&lock);
  image im = imgs[id];
  g_mutex_unlock(&lock);
  if (im.state != 1) return 0;
  if (!im.tex) return -1; // Synchronous raw pixels are readable before their first GPU upload.
  return im.mips > 1 && im.mips == mb_cr_mip_count(im.w, im.h);
}

int mb_image_mips(int id) {
  if (id <= 0 || id >= nimgs) return 1;
  return imgs[id].state == 1 && imgs[id].mips > 0 ? imgs[id].mips : 1;
}

// A new context: every ready one decoded again (its texture made as it comes; one whose pixels are still here, its texture
// not made yet, made from those), told the app again as it is (what draws
// it drawn again then, not left as the frames drawn without it had it).
void mb_images_lost(void) {
  g_atomic_int_set(&gl_max_tex, 0);
  n_gone = 0;  // (the old context's, gone with it)
  if (!pool) return;
  for (int id = 1; id < nimgs; id++) {
    g_mutex_lock(&lock);
    int again = imgs[id].state == 1;
    // (one ready at once whose texture was not made yet: its pixels still here, made by the next mb_images_upload;
    // decoded again on the pool too, the pool's pixels could land while that upload has taken these, and stay)
    int decode = again && !imgs[id].px;
    if (again) {
      imgs[id].state = 0;
      imgs[id].tex = 0;
      imgs[id].told = 0;
    }
    g_mutex_unlock(&lock);
    if (decode) g_thread_pool_push(pool, GINT_TO_POINTER(id), NULL);
  }
}

// A ready image's pixels read back from its texture through a framebuffer of its own (premultiplied RGBA, as made),
// rows from the top (as they were made).
int32_t mb_host_image_pixels(int32_t id, moonbit_bytes_t out) {
  if (id <= 0 || id >= nimgs) return 0;
  image *im = &imgs[id];
  if (im->state != 1) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)im->w * im->h * 4) return 0;
  if (!im->tex) {
    // (ready at once, its texture not made yet: load_raw_premul_now's pixels, as they will be made)
    g_mutex_lock(&lock);
    int ok = im->state == 1 && !im->tex && im->px;
    if (ok) memcpy(out, im->px, (size_t)im->w * im->h * 4);
    g_mutex_unlock(&lock);
    return ok;
  }
  GLint was = 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &was);
  GLuint fb = 0;
  glGenFramebuffers(1, &fb);
  glBindFramebuffer(GL_FRAMEBUFFER, fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, im->tex, 0);
  int ok = glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
  if (ok) {
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, im->w, im->h, GL_RGBA, GL_UNSIGNED_BYTE, out);
  }
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)was);
  glDeleteFramebuffers(1, &fb);
  return ok;
}

// ---- PDFs (host_native.pion pdf_*): poppler's (its GLib face, libpoppler-glib.so.8, loaded as the first is opened:
// nothing of it linked, so the app starts where it is not installed; there pdf_open answers 0 and the app says it
// cannot show the PDF). A page drawn on white with cairo into an image, at most max_px on its longer side and turned
// as the page says (its /Rotate), on the pool's threads; one page of a document at a time (poppler draws none of a
// document from two threads at once). ----

static struct {
  void *(*doc_new)(GBytes *, const char *, GError **);
  int (*n_pages)(void *);
  void *(*get_page)(void *, int);
  void (*page_size)(void *, double *, double *);
  void (*render)(void *, cairo_t *);
} pp;
static int pp_state;  // 0 not looked for, 1 here, -1 not

static int pp_here(void) {
  if (pp_state) return pp_state > 0;
  pp_state = -1;
  void *h = dlopen("libpoppler-glib.so.8", RTLD_NOW | RTLD_LOCAL);
  if (!h) {
    fprintf(stdout, "pdf: no poppler (%s): PDFs cannot be shown\n", dlerror());
    return 0;
  }
  *(void **)&pp.doc_new = dlsym(h, "poppler_document_new_from_bytes");
  *(void **)&pp.n_pages = dlsym(h, "poppler_document_get_n_pages");
  *(void **)&pp.get_page = dlsym(h, "poppler_document_get_page");
  *(void **)&pp.page_size = dlsym(h, "poppler_page_get_size");
  *(void **)&pp.render = dlsym(h, "poppler_page_render");
  if (!pp.doc_new || !pp.n_pages || !pp.get_page || !pp.page_size || !pp.render) {
    fprintf(stdout, "pdf: a poppler without what it draws with: PDFs cannot be shown\n");
    return 0;
  }
  pp_state = 1;
  return 1;
}

typedef struct {
  GMutex lock;    // one page of it drawn at a time
  void *doc;      // PopplerDocument; NULL: it could not be opened
  int refs;       // the app's (until pdf_close) and each page's image's
} pdf;

struct page {
  pdf *doc;
  int at;
};

static GPtrArray *pdfs;  // by id (ids are not reused; 0 is none)
static GMutex pdfs_lock;

static void pdf_unref(pdf *d) {
  g_mutex_lock(&pdfs_lock);
  int last = --d->refs == 0;
  g_mutex_unlock(&pdfs_lock);
  if (!last) return;
  if (d->doc) g_object_unref(d->doc);
  g_mutex_clear(&d->lock);
  g_free(d);
}

static pdf *pdf_of(int id) {
  return pdfs && id > 0 && (guint)id < pdfs->len ? g_ptr_array_index(pdfs, id) : NULL;
}

static struct page *page_hold(struct page *pg) {
  struct page *held = g_new(struct page, 1);
  g_mutex_lock(&pdfs_lock);
  pg->doc->refs++;
  g_mutex_unlock(&pdfs_lock);
  held->doc = pg->doc;
  held->at = pg->at;
  return held;
}

static void page_free(struct page *pg) {
  pdf_unref(pg->doc);
  g_free(pg);
}

int32_t mb_host_pdf_open(moonbit_bytes_t data) {
  if (!pp_here()) return 0;
  if (!pdfs) pdfs = g_ptr_array_new(), g_ptr_array_add(pdfs, NULL);
  pdf *d = g_new0(pdf, 1);
  g_mutex_init(&d->lock);
  d->refs = 1;
  GBytes *b = g_bytes_new(data, (gsize)Moonbit_array_length(data));
  // (encrypted with no password, as one forbidding only printing or copying is: opened)
  d->doc = pp.doc_new(b, NULL, NULL);
  g_bytes_unref(b);
  g_ptr_array_add(pdfs, d);
  return (int32_t)pdfs->len - 1;
}

int32_t mb_host_pdf_pages(int32_t doc) {
  pdf *d = pdf_of(doc);
  if (!d || !d->doc) return -1;
  g_mutex_lock(&d->lock);
  int n = pp.n_pages(d->doc);
  g_mutex_unlock(&d->lock);
  return n;
}

// a page's size in points, turned as it is shown (poppler's: its /Rotate taken in)
void mb_host_pdf_page_size(int32_t doc, int32_t page, double *out) {
  out[0] = out[1] = 0;
  pdf *d = pdf_of(doc);
  if (!d || !d->doc) return;
  g_mutex_lock(&d->lock);
  void *pg = page >= 0 && page < pp.n_pages(d->doc) ? pp.get_page(d->doc, page) : NULL;
  if (pg) pp.page_size(pg, &out[0], &out[1]), g_object_unref(pg);
  g_mutex_unlock(&d->lock);
}

int32_t mb_host_pdf_page_load(int32_t doc, int32_t page, int32_t max_px) {
  pdf *d = pdf_of(doc);
  if (!d || !d->doc) return 0;
  struct page *pg = g_new(struct page, 1);
  g_mutex_lock(&pdfs_lock);
  d->refs++;
  g_mutex_unlock(&pdfs_lock);
  pg->doc = d;
  pg->at = page;
  return start_page(NULL, NULL, pg, max_px > 0 ? (max_px < 8192 ? max_px : 8192) : 1024);
}

// (its pages' images hold it until they are freed)
void mb_host_pdf_close(int32_t doc) {
  pdf *d = pdf_of(doc);
  if (!d) return;
  g_ptr_array_index(pdfs, doc) = NULL;
  pdf_unref(d);
}

// A page drawn: premultiplied RGBA, upright, its size in points (rounded) as the original's; NULL past its pages.
static uint8_t *draw_page(struct page *p, int max_px, int *w, int *h, int *ow, int *oh) {
  pdf *d = p->doc;
  uint8_t *out = NULL;
  g_mutex_lock(&d->lock);
  void *pg = p->at >= 0 && p->at < pp.n_pages(d->doc) ? pp.get_page(d->doc, p->at) : NULL;
  double pw = 0, ph = 0;
  if (pg) pp.page_size(pg, &pw, &ph);
  if (pg && pw > 0 && ph > 0) {
    double k = max_px / fmax(pw, ph);
    int iw = (int)fmax(1, round(pw * k)), ih = (int)fmax(1, round(ph * k));
    cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, iw, ih);
    cairo_t *cr = cairo_create(sf);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    cairo_scale(cr, iw / pw, ih / ph);
    pp.render(pg, cr);
    cairo_destroy(cr);
    cairo_surface_flush(sf);
    if (cairo_surface_status(sf) == CAIRO_STATUS_SUCCESS) {
      // cairo's ARGB32 is premultiplied BGRA in memory (a little-endian word): RGBA's red and blue swapped
      const uint8_t *src = cairo_image_surface_get_data(sf);
      int stride = cairo_image_surface_get_stride(sf);
      out = malloc((size_t)iw * ih * 4);
      for (int y = 0; y < ih; y++) {
        const uint8_t *r = src + (size_t)y * stride;
        uint8_t *o = out + (size_t)y * iw * 4;
        for (int x = 0; x < iw; x++, r += 4, o += 4) o[0] = r[2], o[1] = r[1], o[2] = r[0], o[3] = r[3];
      }
      *w = iw, *h = ih, *ow = (int)round(pw), *oh = (int)round(ph);
    }
    cairo_surface_destroy(sf);
  }
  if (pg) g_object_unref(pg);
  g_mutex_unlock(&d->lock);
  return out;
}

// ---- marks drawn onto an image (packages/hostapi/src/marks.pion) ----
// Matches apple_views.m's mk_draw: decode full-resolution image (applying EXIF orientation),
// composite box/arrow/pen/words + pass-2 numbered pins onto a Cairo ARGB32 surface using
// PangoCairo for text and glyph-outline halos, then encode to PNG on a dedicated GThreadPool.

static const double MK_PI = 3.14159265358979323846;

static void mk_set_rgba(cairo_t *cr, uint32_t c) {
  cairo_set_source_rgba(cr,
                        ((c >> 24) & 0xffu) / 255.0,
                        ((c >> 16) & 0xffu) / 255.0,
                        ((c >> 8) & 0xffu) / 255.0,
                        (c & 0xffu) / 255.0);
}

static uint32_t mk_u32(const jv *obj, const char *key, uint32_t def) {
  double d = jnum(obj, key, -1.0);
  if (d >= 0.0 && d <= 4294967295.0) return (uint32_t)d;
  return def;
}

static double mk_arr_num(const jv *arr, int idx, double def) {
  if (!arr || arr->kind != 'a' || idx < 0 || idx >= arr->n) return def;
  const jv *v = &arr->at[idx];
  return (v->kind == 'n' && v->s) ? strtod(v->s, NULL) : def;
}

static void mk_pin_path(cairo_t *cr, double x, double y, double size, double inset, double r, double pt) {
  double px = x + inset, py = y + inset;
  double pw = size - inset * 2.0, ph = size - inset * 2.0;
  if (pw <= 0.0 || ph <= 0.0) return;
  if (r < 0.0) r = 0.0;
  if (pt < 0.0) pt = 0.0;
  double max_r = fmin(pw, ph) * 0.5;
  if (r > max_r) r = max_r;
  if (pt > max_r) pt = max_r;
  cairo_new_path(cr);
  if (r > 0.0) {
    cairo_arc(cr, px + pw - r, py + r, r, -MK_PI * 0.5, 0.0);
    cairo_arc(cr, px + pw - r, py + ph - r, r, 0.0, MK_PI * 0.5);
  } else {
    cairo_move_to(cr, px + pw, py);
    cairo_line_to(cr, px + pw, py + ph);
  }
  if (pt > 0.0) {
    cairo_arc(cr, px + pt, py + ph - pt, pt, MK_PI * 0.5, MK_PI);
  } else {
    cairo_line_to(cr, px, py + ph);
  }
  if (r > 0.0) {
    cairo_arc(cr, px + r, py + r, r, MK_PI, MK_PI * 1.5);
  } else {
    cairo_line_to(cr, px, py);
  }
  cairo_close_path(cr);
}

static cairo_status_t mk_png_write(void *closure, const unsigned char *data, unsigned int length) {
  GByteArray *buf = (GByteArray *)closure;
  if (length > 0) g_byte_array_append(buf, data, length);
  return CAIRO_STATUS_SUCCESS;
}

static PangoLayout *mk_make_layout(PangoContext *pctx, cairo_t *cr, const char *text, double size, int weight) {
  pango_cairo_update_context(cr, pctx);
  PangoLayout *layout = pango_layout_new(pctx);
  PangoFontDescription *fd = pango_font_description_new();
  pango_font_description_set_family(fd, "sans-serif");
  pango_font_description_set_weight(fd, (PangoWeight)weight);
  pango_font_description_set_absolute_size(fd, size * (double)PANGO_SCALE);
  pango_layout_set_font_description(layout, fd);
  pango_font_description_free(fd);
  pango_layout_set_text(layout, text, -1);
  return layout;
}

static cairo_surface_t *mk_pixbuf_surface(const uint8_t *img_data, size_t img_len) {
  GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
  int ok = gdk_pixbuf_loader_write(loader, img_data, img_len, NULL);
  ok = gdk_pixbuf_loader_close(loader, NULL) && ok;
  GdkPixbuf *pb = ok ? gdk_pixbuf_loader_get_pixbuf(loader) : NULL;
  GdkPixbuf *up = pb ? gdk_pixbuf_apply_embedded_orientation(pb) : NULL;
  g_object_unref(loader);
  if (!up) return NULL;

  int W = gdk_pixbuf_get_width(up);
  int H = gdk_pixbuf_get_height(up);
  if (W <= 0 || H <= 0 || W > 16384 || H > 16384) {
    g_object_unref(up);
    return NULL;
  }

  cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, W, H);
  if (cairo_surface_status(sf) != CAIRO_STATUS_SUCCESS) {
    cairo_surface_destroy(sf);
    g_object_unref(up);
    return NULL;
  }

  cairo_surface_flush(sf);
  uint8_t *dst = cairo_image_surface_get_data(sf);
  int dst_stride = cairo_image_surface_get_stride(sf);
  const guchar *src = gdk_pixbuf_read_pixels(up);
  int src_stride = gdk_pixbuf_get_rowstride(up);
  int ch = gdk_pixbuf_get_n_channels(up);
  int has_alpha = gdk_pixbuf_get_has_alpha(up);
  for (int y = 0; y < H; y++) {
    const guchar *sr = src + (size_t)y * (size_t)src_stride;
    uint32_t *dr = (uint32_t *)(dst + (size_t)y * (size_t)dst_stride);
    for (int x = 0; x < W; x++) {
      uint32_t r = sr[x * ch + 0];
      uint32_t g = sr[x * ch + 1];
      uint32_t b = sr[x * ch + 2];
      uint32_t a = has_alpha ? sr[x * ch + 3] : 255u;
      if (a < 255u) {
        r = (r * a + 127u) / 255u;
        g = (g * a + 127u) / 255u;
        b = (b * a + 127u) / 255u;
      }
      dr[x] = (a << 24) | (r << 16) | (g << 8) | b;
    }
  }
  cairo_surface_mark_dirty(sf);
  g_object_unref(up);
  return sf;
}

static uint8_t *mk_draw_linux(const uint8_t *img_data, size_t img_len, const char *marks_utf8, size_t *out_len) {
  *out_len = 0;
  if (!img_data || img_len == 0 || !marks_utf8 || !marks_utf8[0]) return NULL;

  jv root;
  memset(&root, 0, sizeof root);
  const char *jp = marks_utf8;
  if (!jparse(&jp, &root, 0) || root.kind != 'o') {
    jv_free(&root);
    return NULL;
  }

  cairo_surface_t *sf = png_surface(img_data, img_len, 16384);
  if (!sf) sf = mk_pixbuf_surface(img_data, img_len);
  if (!sf) {
    jv_free(&root);
    return NULL;
  }
  int W = cairo_image_surface_get_width(sf);
  int H = cairo_image_surface_get_height(sf);

  double nw = jnum(&root, "w", (double)W);
  double nh = jnum(&root, "h", (double)H);
  if (nw <= 0.0) nw = (double)W;
  if (nh <= 0.0) nh = (double)H;

  cairo_t *cr = cairo_create(sf);
  cairo_scale(cr, (double)W / nw, (double)H / nh);

  PangoFontMap *fm = pango_cairo_font_map_new();
  PangoContext *pctx = fm ? pango_font_map_create_context(fm) : NULL;
  if (pctx) {
    pango_context_set_round_glyph_positions(pctx, FALSE);
  }

  const jv *marks = jget(&root, "marks");
  if (marks && marks->kind == 'a') {
    // Pass 1: marks (box, arrow, pen, words)
    for (int i = 0; i < marks->n; i++) {
      const jv *m = &marks->at[i];
      if (m->kind != 'o') continue;
      const char *kind = jtext(m, "kind");
      uint32_t col = mk_u32(m, "color", 0xffffffffu);
      uint32_t halo = mk_u32(m, "halo", 0xffffffffu);
      double w = jnum(m, "w", 3.0);
      if (w <= 0.0) w = 1.0;
      const jv *pts = jget(m, "pts");
      int npts = (pts && pts->kind == 'a') ? pts->n : 0;

      if (strcmp(kind, "words") == 0) {
        const char *text = jtext(m, "text");
        if (!text[0] || npts < 2 || !pctx) continue;
        double x = mk_arr_num(pts, 0, 0.0);
        double base_y = mk_arr_num(pts, 1, 0.0) + w * 0.98;
        PangoLayout *layout = mk_make_layout(pctx, cr, text, w, 600);
        double baseline = (double)pango_layout_get_baseline(layout) / (double)PANGO_SCALE;
        double top_y = base_y - baseline;

        cairo_save(cr);
        cairo_new_path(cr);
        cairo_move_to(cr, x, top_y);
        pango_cairo_layout_path(cr, layout);
        mk_set_rgba(cr, halo);
        cairo_set_line_width(cr, w * 0.22);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_stroke(cr);
        cairo_restore(cr);

        cairo_save(cr);
        mk_set_rgba(cr, col);
        cairo_move_to(cr, x, top_y);
        pango_cairo_show_layout(cr, layout);
        cairo_restore(cr);

        g_object_unref(layout);
        continue;
      }

      cairo_save(cr);
      mk_set_rgba(cr, col);
      cairo_set_line_width(cr, w);
      cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
      cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

      if (strcmp(kind, "box") == 0 && npts >= 4) {
        double ax = mk_arr_num(pts, 0, 0.0), ay = mk_arr_num(pts, 1, 0.0);
        double bx = mk_arr_num(pts, 2, 0.0), by = mk_arr_num(pts, 3, 0.0);
        double rx = fmin(ax, bx), ry = fmin(ay, by);
        double rw = fabs(bx - ax), rh = fabs(by - ay);
        double r = fmin(w * 1.5, fmin(rw * 0.5, rh * 0.5));
        cairo_new_path(cr);
        if (r > 0.0) {
          cairo_arc(cr, rx + rw - r, ry + r, r, -MK_PI * 0.5, 0.0);
          cairo_arc(cr, rx + rw - r, ry + rh - r, r, 0.0, MK_PI * 0.5);
          cairo_arc(cr, rx + r, ry + rh - r, r, MK_PI * 0.5, MK_PI);
          cairo_arc(cr, rx + r, ry + r, r, MK_PI, MK_PI * 1.5);
        } else {
          cairo_rectangle(cr, rx, ry, rw, rh);
        }
        cairo_close_path(cr);
        cairo_stroke(cr);
      } else if (strcmp(kind, "arrow") == 0 && npts >= 4) {
        double ax = mk_arr_num(pts, 0, 0.0), ay = mk_arr_num(pts, 1, 0.0);
        double bx = mk_arr_num(pts, 2, 0.0), by = mk_arr_num(pts, 3, 0.0);
        double dx = bx - ax, dy = by - ay;
        double len = hypot(dx, dy);
        if (len <= 0.0) len = 1.0;
        double ux = dx / len, uy = dy / len;
        double sz = fmin(w * 5.0, len * 0.6);
        double spread = 0.5;
        double hx = bx - ux * sz, hy = by - uy * sz;
        double px = -uy * sz * spread, py = ux * sz * spread;
        cairo_new_path(cr);
        cairo_move_to(cr, ax, ay);
        cairo_line_to(cr, bx, by);
        cairo_move_to(cr, hx + px, hy + py);
        cairo_line_to(cr, bx, by);
        cairo_line_to(cr, hx - px, hy - py);
        cairo_stroke(cr);
      } else if (npts >= 2) {
        int n = npts / 2;
        double cx = mk_arr_num(pts, 0, 0.0), cy = mk_arr_num(pts, 1, 0.0);
        cairo_new_path(cr);
        cairo_move_to(cr, cx, cy);
        if (n < 3) {
          for (int k = 1; k < n; k++) {
            cairo_line_to(cr, mk_arr_num(pts, k * 2, 0.0), mk_arr_num(pts, k * 2 + 1, 0.0));
          }
        } else {
          for (int k = 1; k < n - 1; k++) {
            double qx = mk_arr_num(pts, k * 2, 0.0), qy = mk_arr_num(pts, k * 2 + 1, 0.0);
            double ex = (qx + mk_arr_num(pts, (k + 1) * 2, 0.0)) * 0.5;
            double ey = (qy + mk_arr_num(pts, (k + 1) * 2 + 1, 0.0)) * 0.5;
            double c1x = cx + (2.0 / 3.0) * (qx - cx);
            double c1y = cy + (2.0 / 3.0) * (qy - cy);
            double c2x = ex + (2.0 / 3.0) * (qx - ex);
            double c2y = ey + (2.0 / 3.0) * (qy - ey);
            cairo_curve_to(cr, c1x, c1y, c2x, c2y, ex, ey);
            cx = ex;
            cy = ey;
          }
          cairo_line_to(cr, mk_arr_num(pts, (n - 1) * 2, 0.0), mk_arr_num(pts, (n - 1) * 2 + 1, 0.0));
        }
        cairo_stroke(cr);
      }
      cairo_restore(cr);
    }

    // Pass 2: numbered pins on top
    for (int i = 0; i < marks->n; i++) {
      const jv *m = &marks->at[i];
      if (m->kind != 'o') continue;
      int num = (int)jnum(m, "n", 0.0);
      const jv *pts = jget(m, "pts");
      int npts = (pts && pts->kind == 'a') ? pts->n : 0;
      if (num <= 0 || npts < 2) continue;

      const char *kind = jtext(m, "kind");
      uint32_t col = mk_u32(m, "color", 0xffffffffu);
      uint32_t halo = mk_u32(m, "halo", 0xffffffffu);
      double w = jnum(m, "w", 3.0);
      if (w <= 0.0) w = 1.0;
      double k = w / 3.0;
      double ax = mk_arr_num(pts, 0, 0.0), ay = mk_arr_num(pts, 1, 0.0);
      if (strcmp(kind, "box") == 0 && npts >= 4) {
        ax = fmin(ax, mk_arr_num(pts, 2, 0.0));
        ay = fmin(ay, mk_arr_num(pts, 3, 0.0));
      }
      double px = fmax(2.0 * k, fmin(ax, fmax(2.0 * k, nw - 22.0 * k)));
      double py = fmax(22.0 * k, fmin(ay, fmax(22.0 * k, nh - 2.0 * k)));
      double size = 24.0 * k;
      double x = px - 2.0 * k, y = py - 22.0 * k;

      // Soft drop shadow (offset 0, +2k, blur ~3k, alpha 0x38)
      for (int s = 2; s >= 0; s--) {
        double expand = (double)s * 1.1 * k;
        cairo_save(cr);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, (0x38 / 255.0) / 3.0);
        mk_pin_path(cr, x - expand, y + 2.0 * k - expand, size + expand * 2.0, 0.0,
                    12.0 * k + expand, 3.0 * k + expand * 0.5);
        cairo_fill(cr);
        cairo_restore(cr);
      }

      // Outer pin (halo)
      cairo_save(cr);
      mk_set_rgba(cr, halo);
      mk_pin_path(cr, x, y, size, 0.0, 12.0 * k, 3.0 * k);
      cairo_fill(cr);
      cairo_restore(cr);

      // Inner pin (color)
      cairo_save(cr);
      mk_set_rgba(cr, col);
      mk_pin_path(cr, x, y, size, 2.0 * k, 10.0 * k, 1.5 * k);
      cairo_fill(cr);
      cairo_restore(cr);

      // Centered number
      if (pctx) {
        char buf[32];
        snprintf(buf, sizeof buf, "%d", num);
        PangoLayout *layout = mk_make_layout(pctx, cr, buf, 11.0 * k, 650);
        PangoRectangle logical;
        pango_layout_get_extents(layout, NULL, &logical);
        double tw = (double)logical.width / (double)PANGO_SCALE;
        double baseline = (double)pango_layout_get_baseline(layout) / (double)PANGO_SCALE;
        cairo_save(cr);
        mk_set_rgba(cr, halo);
        cairo_move_to(cr, x + (size - tw) * 0.5, y + size * 0.5 + 11.0 * k * 0.36 - baseline);
        pango_cairo_show_layout(cr, layout);
        cairo_restore(cr);
        g_object_unref(layout);
      }
    }
  }

  if (pctx) g_object_unref(pctx);
  if (fm) g_object_unref(fm);
  cairo_destroy(cr);
  cairo_surface_flush(sf);
  jv_free(&root);

  GByteArray *png_buf = g_byte_array_new();
  cairo_status_t st = cairo_surface_write_to_png_stream(sf, mk_png_write, png_buf);
  cairo_surface_destroy(sf);

  uint8_t *result = NULL;
  if (st == CAIRO_STATUS_SUCCESS && png_buf->len > 0) {
    result = malloc(png_buf->len);
    if (result) {
      memcpy(result, png_buf->data, png_buf->len);
      *out_len = png_buf->len;
    }
  }
  g_byte_array_free(png_buf, TRUE);
  return result;
}

typedef struct {
  int state;  // 0 drawing, 1 done, -1 failed or taken
  int untold;
  GBytes *src;
  char *marks_utf8;
  uint8_t *png;
  size_t png_len;
} MarksSlot;

static MarksSlot *marks_slots;
static int nmarks, marks_cap;
static GMutex marks_lock;
static GThreadPool *marks_pool;

static void marks_work(gpointer item, gpointer user) {
  (void)user;
  int id = GPOINTER_TO_INT(item);
  GBytes *src = NULL;
  char *marks_utf8 = NULL;
  g_mutex_lock(&marks_lock);
  if (id > 0 && id < nmarks) {
    src = marks_slots[id].src;
    marks_utf8 = marks_slots[id].marks_utf8;
    marks_slots[id].src = NULL;
    marks_slots[id].marks_utf8 = NULL;
  }
  g_mutex_unlock(&marks_lock);

  uint8_t *png = NULL;
  size_t png_len = 0;
  if (src && marks_utf8) {
    gsize src_len = 0;
    const uint8_t *src_data = (const uint8_t *)g_bytes_get_data(src, &src_len);
    png = mk_draw_linux(src_data, (size_t)src_len, marks_utf8, &png_len);
  }
  if (src) g_bytes_unref(src);
  g_free(marks_utf8);

  g_mutex_lock(&marks_lock);
  if (id > 0 && id < nmarks) {
    marks_slots[id].png = png;
    marks_slots[id].png_len = png_len;
    marks_slots[id].state = (png && png_len > 0) ? 1 : -1;
    marks_slots[id].untold = 1;
  } else {
    free(png);
  }
  g_mutex_unlock(&marks_lock);
  mb_app_wake();
}

static void marks_setup(void) {
  if (!marks_pool) {
    marks_pool = g_thread_pool_new(marks_work, NULL, 2, FALSE, NULL);
  }
}

static int32_t mb_marks_start_raw(const uint8_t *img, size_t img_len, const char *marks_utf8, size_t marks_len) {
  if (!img || img_len == 0 || !marks_utf8 || marks_len == 0) return 0;
  GBytes *src = g_bytes_new(img, (gsize)img_len);
  char *copy = g_strndup(marks_utf8, (gsize)marks_len);
  if (!src || !copy) {
    if (src) g_bytes_unref(src);
    g_free(copy);
    return 0;
  }
  g_mutex_lock(&marks_lock);
  marks_setup();
  if (nmarks == 0) nmarks = 1;  // id 0 is invalid
  if (nmarks >= marks_cap) {
    int ncap = marks_cap ? marks_cap * 2 : 16;
    MarksSlot *ns = realloc(marks_slots, (size_t)ncap * sizeof(MarksSlot));
    if (!ns) {
      g_mutex_unlock(&marks_lock);
      g_bytes_unref(src);
      g_free(copy);
      return 0;
    }
    memset(ns + marks_cap, 0, (size_t)(ncap - marks_cap) * sizeof(MarksSlot));
    marks_slots = ns;
    marks_cap = ncap;
  }
  int id = nmarks++;
  memset(&marks_slots[id], 0, sizeof(MarksSlot));
  marks_slots[id].state = 0;
  marks_slots[id].src = src;
  marks_slots[id].marks_utf8 = copy;
  if (!marks_pool || !g_thread_pool_push(marks_pool, GINT_TO_POINTER(id), NULL)) {
    marks_slots[id].state = -1;
    marks_slots[id].src = NULL;
    marks_slots[id].marks_utf8 = NULL;
    g_mutex_unlock(&marks_lock);
    g_bytes_unref(src);
    g_free(copy);
    return 0;
  }
  g_mutex_unlock(&marks_lock);
  return id;
}

static int mb_marks_take_png_raw(int32_t id, uint8_t **out_data, size_t *out_len) {
  *out_data = NULL;
  *out_len = 0;
  g_mutex_lock(&marks_lock);
  if (id <= 0 || id >= nmarks || marks_slots[id].state != 1) {
    g_mutex_unlock(&marks_lock);
    return 0;
  }
  *out_data = marks_slots[id].png;
  *out_len = marks_slots[id].png_len;
  marks_slots[id].png = NULL;
  marks_slots[id].png_len = 0;
  marks_slots[id].state = -1;
  marks_slots[id].untold = 0;
  g_mutex_unlock(&marks_lock);
  return 1;
}

void mb_marks_tell(mb_outside_fn f) {
  if (!f) return;
  int ids[64], states[64];
  for (;;) {
    int n = 0;
    g_mutex_lock(&marks_lock);
    for (int i = 1; i < nmarks && n < 64; i++) {
      if (marks_slots[i].untold && marks_slots[i].state != 0) {
        marks_slots[i].untold = 0;
        ids[n] = i;
        states[n] = marks_slots[i].state;
        n++;
      }
    }
    g_mutex_unlock(&marks_lock);
    for (int i = 0; i < n; i++) f(MB_OUTSIDE_MARKS, ids[i], states[i]);
    if (n < 64) break;
  }
}

int32_t mb_host_marks_start(moonbit_bytes_t image, moonbit_string_t marks) {
  int32_t ilen = image ? Moonbit_array_length(image) : 0;
  if (ilen <= 0 || !marks || Moonbit_array_length(marks) <= 0) return 0;
  char *u8 = utf8_of(marks);
  if (!u8) return 0;
  size_t u8_len = strlen(u8);
  int32_t id = mb_marks_start_raw(image, (size_t)ilen, u8, u8_len);
  g_free(u8);
  return id;
}

int32_t mb_host_marks_state(int32_t id) {
  g_mutex_lock(&marks_lock);
  int st = (id > 0 && id < nmarks) ? marks_slots[id].state : -1;
  g_mutex_unlock(&marks_lock);
  return st;
}

moonbit_bytes_t mb_host_marks_png(int32_t id) {
  uint8_t *png = NULL;
  size_t len = 0;
  if (!mb_marks_take_png_raw(id, &png, &len) || !png || len == 0 || len > 0x7fffffffu) {
    free(png);
    return moonbit_make_bytes(0, 0);
  }
  moonbit_bytes_t out = moonbit_make_bytes((int32_t)len, 0);
  if (out) memcpy(out, png, len);
  free(png);
  return out;
}
