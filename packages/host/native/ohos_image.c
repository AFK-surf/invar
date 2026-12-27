// Images on HarmonyOS: the system's decoder (OH_ImageSourceNative) on three threads, straight to the size asked for,
// turned by the EXIF orientation, premultiplied; the texture made from that in the GL context as the next frame begins,
// and only then the image ready (its decode told), as linux_image.c has it. A file's path (file:// too) or bytes; a
// URL's picture is the app's to fetch (a load of one fails), and this host draws no PDF's page nor marks yet.
#include <GLES3/gl3.h>
#include <math.h>
#include <stdbool.h>
// (the decoder's header takes in the raw files', which only C++ can read: its one type named there said here)
#define GLOBAL_RAW_FILE_H
typedef struct RawFileDescriptor RawFileDescriptor;
#include <multimedia/image_framework/image/image_source_native.h>
#include <multimedia/image_framework/image/pixelmap_native.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "linux.h"
#include "ohos.h"
#include "raw_premul.h"
#include "cr_mips.h"

// an image's encoded bytes, held by it and by the thread decoding it
typedef struct {
  int refs;  // under lock
  size_t n;
  uint8_t d[];
} blob;

typedef struct {
  int state;  // 0 decoding, 1 ready, -1 failed or freed
  int w, h, ow, oh, mips;
  GLuint tex;
  uint8_t *px;  // decoded, its texture not made yet (premultiplied RGBA, w × h)
  int untold;   // decoded (or failed), not yet told to the app (mb_images_tell)
  int told;     // its first decode told: not again when decoded anew for a new context
  int max_px;
  char *src;  // what it was made from: a path, or
  blob *data;
} image;

// by id (ids are not reused); the app's thread grows it, the decoding threads fill entries in (under lock)
static image *imgs;
static int nimgs, img_cap;
static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t img_cond = PTHREAD_COND_INITIALIZER;   // a decode done
static pthread_cond_t work_cond = PTHREAD_COND_INITIALIZER;  // an id to decode
static int *queue, q_head, q_n, q_cap;                       // ids to decode, oldest first (a ring)
static int started;
static int gl_max_tex;  // under lock; 0 until a context said it

#define DECODERS 3

static blob *blob_new(const uint8_t *d, size_t n) {
  blob *b = malloc(sizeof *b + n);
  if (!b) return NULL;
  b->refs = 1;
  b->n = n;
  if (n) memcpy(b->d, d, n);
  return b;
}

// (lock held)
static void blob_drop(blob *b) {
  if (b && --b->refs == 0) free(b);
}

static int push_id(int id) {
  if (q_n == q_cap) {
    int cap = q_cap ? q_cap * 2 : 64;
    int *q = malloc((size_t)cap * sizeof *q);
    if (!q) return 0;
    for (int i = 0; i < q_n; i++) q[i] = queue[(q_head + i) % q_cap];
    free(queue);
    queue = q, q_head = 0, q_cap = cap;
  }
  queue[(q_head + q_n++) % q_cap] = id;
  pthread_cond_signal(&work_cond);
  return 1;
}

// the EXIF orientation the picture says (1-8; 1 where it says none)
static int orientation_of(OH_ImageSourceNative *s) {
  static const char *const names[] = {"Top-left", "Top-right", "Bottom-right", "Bottom-left",
                                      "Left-top", "Right-top", "Right-bottom", "Left-bottom"};
  char key_name[] = "Orientation";
  Image_String key = {key_name, sizeof key_name - 1}, value = {NULL, 0};
  if (OH_ImageSourceNative_GetImageProperty(s, &key, &value) != IMAGE_SUCCESS || !value.data) return 1;
  int o = 1;
  for (int i = 0; i < 8; i++) {
    size_t n = strlen(names[i]);
    if (value.size >= n && !strncasecmp(value.data, names[i], n)) o = i + 1;
  }
  if (value.size >= 1 && value.data[0] >= '1' && value.data[0] <= '8') o = value.data[0] - '0';
  free(value.data);
  return o;
}

// `px` (w × h RGBA) turned as `o` says to be shown, in its place: w and h swapped where it lies on its side
static uint8_t *turned(uint8_t *px, int *w, int *h, int o) {
  if (o <= 1 || o > 8) return px;
  int sw = *w, sh = *h, side = o >= 5;
  int dw = side ? sh : sw, dh = side ? sw : sh;
  uint8_t *out = malloc((size_t)dw * (size_t)dh * 4u);
  if (!out) return px;
  for (int y = 0; y < dh; y++) {
    uint32_t *row = (uint32_t *)(void *)(out + (size_t)y * (size_t)dw * 4u);
    for (int x = 0; x < dw; x++) {
      int sx = side ? y : x, sy = side ? x : y;
      if (o == 2 || o == 3 || o == 7 || o == 8) sx = sw - 1 - sx;
      if (o == 3 || o == 4 || o == 6 || o == 7) sy = sh - 1 - sy;
      memcpy(row + x, px + ((size_t)sy * (size_t)sw + (size_t)sx) * 4u, 4);
    }
  }
  free(px);
  *w = dw, *h = dh;
  return out;
}

static uint8_t *pixels_of(OH_PixelmapNative *pm, int *w, int *h) {
  OH_Pixelmap_ImageInfo *info = NULL;
  uint32_t pw = 0, ph = 0;
  int32_t alpha = PIXELMAP_ALPHA_TYPE_UNKNOWN;
  if (OH_PixelmapImageInfo_Create(&info) != IMAGE_SUCCESS) return NULL;
  int ok = OH_PixelmapNative_GetImageInfo(pm, info) == IMAGE_SUCCESS;
  if (ok) {
    OH_PixelmapImageInfo_GetWidth(info, &pw);
    OH_PixelmapImageInfo_GetHeight(info, &ph);
    OH_PixelmapImageInfo_GetAlphaType(info, &alpha);
  }
  OH_PixelmapImageInfo_Release(info);
  if (!ok || !pw || !ph) return NULL;
  size_t n = (size_t)pw * ph * 4u;  // (ReadPixels gives rows without the pixel map's own padding)
  uint8_t *px = malloc(n);
  if (!px) return NULL;
  if (OH_PixelmapNative_ReadPixels(pm, px, &n) != IMAGE_SUCCESS) {
    free(px);
    return NULL;
  }
  if (alpha == PIXELMAP_ALPHA_TYPE_UNPREMULTIPLIED) {
    for (size_t i = 0; i < (size_t)pw * ph; i++) {
      uint8_t *p = px + i * 4;
      int a = p[3];
      if (a == 255) continue;
      p[0] = (uint8_t)((p[0] * a + 127) / 255);
      p[1] = (uint8_t)((p[1] * a + 127) / 255);
      p[2] = (uint8_t)((p[2] * a + 127) / 255);
    }
  }
  *w = (int)pw, *h = (int)ph;
  return px;
}

static uint8_t *decode(blob *b, int max_px, int *w, int *h, int *ow, int *oh) {
  OH_ImageSourceNative *s = NULL;
  if (OH_ImageSourceNative_CreateFromData(b->d, b->n, &s) != IMAGE_SUCCESS || !s) return NULL;
  uint8_t *px = NULL;
  OH_ImageSource_Info *info = NULL;
  uint32_t sw = 0, sh = 0;
  if (OH_ImageSourceInfo_Create(&info) == IMAGE_SUCCESS) {
    if (OH_ImageSourceNative_GetImageInfo(s, 0, info) == IMAGE_SUCCESS) {
      OH_ImageSourceInfo_GetWidth(info, &sw);
      OH_ImageSourceInfo_GetHeight(info, &sh);
    }
    OH_ImageSourceInfo_Release(info);
  }
  OH_DecodingOptions *opts = NULL;
  if (sw && sh && OH_DecodingOptions_Create(&opts) == IMAGE_SUCCESS) {
    int tw = 0, th = 0;
    mb_raw_premul_target_size((int)sw, (int)sh, max_px, 16384, &tw, &th);
    OH_DecodingOptions_SetPixelFormat(opts, PIXEL_FORMAT_RGBA_8888);
    if (tw != (int)sw || th != (int)sh) {
      Image_Size size = {(uint32_t)tw, (uint32_t)th};
      OH_DecodingOptions_SetDesiredSize(opts, &size);
    }
    OH_PixelmapNative *pm = NULL;
    if (OH_ImageSourceNative_CreatePixelmap(s, opts, &pm) == IMAGE_SUCCESS && pm) {
      px = pixels_of(pm, w, h);
      OH_PixelmapNative_Release(pm);
    }
    OH_DecodingOptions_Release(opts);
  }
  if (px) {
    int o = orientation_of(s);
    px = turned(px, w, h, o);
    *ow = (int)(o >= 5 ? sh : sw);
    *oh = (int)(o >= 5 ? sw : sh);
  }
  OH_ImageSourceNative_Release(s);
  return px;
}

static uint8_t *raw_pixels(const blob *b, int max_px, int device_max, int *w, int *h, int *ow, int *oh) {
  int rw = 0, rh = 0;
  if (!mb_raw_premul_parse(b->d, b->n, &rw, &rh)) return NULL;
  int tw = 0, th = 0;
  mb_raw_premul_target_size(rw, rh, max_px, device_max > 0 ? device_max : 16384, &tw, &th);
  uint8_t *px = malloc((size_t)tw * (size_t)th * 4u);
  if (!px) return NULL;
  if (tw == rw && th == rh)
    memcpy(px, b->d + MB_RAW_PREMUL_HEADER_BYTES, (size_t)tw * (size_t)th * 4u);
  else
    mb_raw_premul_downscale(b->d + MB_RAW_PREMUL_HEADER_BYTES, rw, rh, px, tw, th);
  *w = tw, *h = th, *ow = rw, *oh = rh;
  return px;
}

static blob *file_blob(const char *src) {
  if (!strncmp(src, "http://", 7) || !strncmp(src, "https://", 8)) return NULL;
  size_t n = 0;
  uint8_t *d = mb_ohos_read_file(!strncmp(src, "file://", 7) ? src + 7 : src, &n);
  blob *b = d ? blob_new(d, n) : NULL;
  free(d);
  return b;
}

static void *decoder(void *arg) {
  (void)arg;
  pthread_mutex_lock(&lock);
  for (;;) {
    while (!q_n) pthread_cond_wait(&work_cond, &lock);
    int id = queue[q_head];
    q_head = (q_head + 1) % q_cap;
    q_n--;
    if (imgs[id].state != 0) continue;  // freed as it waited
    char *src = imgs[id].src ? strdup(imgs[id].src) : NULL;
    blob *data = imgs[id].data;
    if (data) data->refs++;
    int max_px = imgs[id].max_px, device_max = gl_max_tex;
    pthread_mutex_unlock(&lock);
    if (!data && src) data = file_blob(src);
    free(src);
    int w = 0, h = 0, ow = 0, oh = 0;
    uint8_t *px = NULL;
    if (data)
      px = mb_raw_premul_is(data->d, data->n) ? raw_pixels(data, max_px, device_max, &w, &h, &ow, &oh)
                                              : decode(data, max_px, &w, &h, &ow, &oh);
    pthread_mutex_lock(&lock);
    blob_drop(data);
    image *im = &imgs[id];
    if (im->state == 0 && !im->px) {
      im->w = w, im->h = h, im->ow = ow, im->oh = oh;
      im->px = px;
      if (!px) im->state = -1, im->untold = !im->told;
      px = NULL;
    }
    pthread_cond_broadcast(&img_cond);
    pthread_mutex_unlock(&lock);
    free(px);  // freed meanwhile
    mb_app_wake();
    pthread_mutex_lock(&lock);
  }
  return NULL;
}

// a new image's entry, its id (0: no memory for it); lock held
static int entry(void) {
  if (!started) {
    started = 1;
    for (int i = 0; i < DECODERS; i++) {
      pthread_t t;
      if (pthread_create(&t, NULL, decoder, NULL) == 0) pthread_detach(t);
    }
  }
  if (nimgs == 0) nimgs = 1;  // 0 is no image
  if (nimgs >= img_cap) {
    int cap = img_cap ? img_cap * 2 : 256;
    image *grown = realloc(imgs, (size_t)cap * sizeof *imgs);
    if (!grown) return 0;
    imgs = grown, img_cap = cap;
  }
  imgs[nimgs] = (image){0};
  return nimgs++;
}

static int start(char *src, blob *data, int max_px) {
  pthread_mutex_lock(&lock);
  int id = entry();
  if (id) {
    imgs[id].src = src;
    imgs[id].data = data;
    imgs[id].max_px = max_px;
    if (!push_id(id)) imgs[id].state = -1, imgs[id].untold = 1;
  } else {
    free(src);
    blob_drop(data);
  }
  pthread_mutex_unlock(&lock);
  return id;
}

int32_t mb_host_image_load(moonbit_string_t s, int32_t max_px) { return start(mb_ohos_utf8_of(s), NULL, max_px); }

// A small MBRAWPRE image needing no downscale ready as the load returns, one that does not parse failed at once
// (linux_image.c's load_raw_premul_now). 0: not one made here, left to the threads.
static int load_raw_premul_now(const uint8_t *d, size_t n, int max_px) {
  if (!mb_raw_premul_is(d, n)) return 0;
  int w = 0, h = 0;
  uint8_t *px = NULL;
  blob *data = NULL;
  if (mb_raw_premul_parse(d, n, &w, &h)) {
    pthread_mutex_lock(&lock);
    int mt = gl_max_tex;
    pthread_mutex_unlock(&lock);
    int tw = 0, th = 0;
    // (no context yet: the least any GLES3 one makes, 2048, so a size read now is never shrunk as its texture is made)
    mb_raw_premul_target_size(w, h, max_px, mt > 0 ? mt : 2048, &tw, &th);
    if (!mb_raw_premul_sync_ok(w, h, tw, th)) return 0;
    px = malloc((size_t)w * (size_t)h * 4u);
    data = blob_new(d, n);
    if (!px || !data) {
      free(px);
      free(data);
      return 0;
    }
    memcpy(px, d + MB_RAW_PREMUL_HEADER_BYTES, (size_t)w * (size_t)h * 4u);
  }
  pthread_mutex_lock(&lock);
  int id = entry();
  if (id) {
    imgs[id].max_px = max_px;
    imgs[id].told = 1;
    imgs[id].state = px ? 1 : -1;
    imgs[id].w = imgs[id].ow = w;
    imgs[id].h = imgs[id].oh = h;
    imgs[id].px = px;
    imgs[id].data = data;
  } else {
    free(px);
    blob_drop(data);
  }
  pthread_mutex_unlock(&lock);
  return id;
}

int32_t mb_host_image_load_raw_bytes(const uint8_t *data, size_t len, int32_t max_px) {
  int now = data && len > 0 ? load_raw_premul_now(data, len, max_px) : 0;
  return now ? now : start(NULL, blob_new(data, data ? len : 0), max_px);
}

int32_t mb_host_image_load_bytes(moonbit_bytes_t data, int32_t max_px) {
  return mb_host_image_load_raw_bytes(data, (size_t)Moonbit_array_length(data), max_px);
}

int32_t mb_host_image_info(int32_t id, double *out) {
  if (id <= 0 || id >= nimgs) return -1;
  pthread_mutex_lock(&lock);
  image im = imgs[id];
  pthread_mutex_unlock(&lock);
  if (im.state == 1) out[0] = im.w, out[1] = im.h, out[2] = im.ow, out[3] = im.oh;
  return im.state;
}

// the textures of images freed, deleted as the next frame's are made (the context current then)
static GLuint *gone_texs;
static int n_gone, gone_cap;

static void tex_gone(GLuint t) {
  if (!t) return;
  if (n_gone == gone_cap) {
    int cap = gone_cap ? gone_cap * 2 : 64;
    GLuint *grown = realloc(gone_texs, sizeof *gone_texs * (size_t)cap);
    if (!grown) return;
    gone_texs = grown, gone_cap = cap;
  }
  gone_texs[n_gone++] = t;
}

void mb_host_image_free(int32_t id) {
  if (id <= 0 || id >= nimgs) return;
  pthread_mutex_lock(&lock);
  image im = imgs[id];
  imgs[id] = (image){.state = -1};
  blob_drop(im.data);
  pthread_mutex_unlock(&lock);
  tex_gone(im.tex);
  free(im.px);
  free(im.src);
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
  struct timespec until;
  clock_gettime(CLOCK_REALTIME, &until);
  int64_t ns = until.tv_nsec + (int64_t)((ms > 0.0 ? ms : 1.0) * 1e6);
  until.tv_sec += (time_t)(ns / 1000000000);
  until.tv_nsec = (long)(ns % 1000000000);
  pthread_mutex_lock(&lock);
  for (;;) {
    int pending = 0, ready_px = 0;
    for (int id = 1; id < nimgs && !ready_px; id++) {
      if (imgs[id].state == 0) pending = 1, ready_px = imgs[id].px != NULL;
    }
    if (!pending || ready_px || pthread_cond_timedwait(&img_cond, &lock, &until) != 0) break;
  }
  pthread_mutex_unlock(&lock);
}

void mb_images_upload(void) {
  if (n_gone) {
    glDeleteTextures(n_gone, gone_texs);
    n_gone = 0;
  }
  pthread_mutex_lock(&lock);
  if (gl_max_tex == 0) {
    GLint v = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &v);
    gl_max_tex = v >= 2048 ? (int)v : 2048;
  }
  int mt = gl_max_tex;
  pthread_mutex_unlock(&lock);
  for (int id = 1; id < nimgs; id++) {
    pthread_mutex_lock(&lock);
    image *im = &imgs[id];
    // (decoded on a thread, or ready already with its texture still to make: load_raw_premul_now's)
    int was = im->state;
    uint8_t *px = (was == 0 || (was == 1 && !im->tex)) ? im->px : NULL;
    int w = im->w, h = im->h;
    if (px) im->px = NULL;
    pthread_mutex_unlock(&lock);
    if (!px) continue;
    if (w > mt || h > mt) {
      int nw = 0, nh = 0;
      mb_raw_premul_target_size(w, h, mt, mt, &nw, &nh);
      uint8_t *scaled = malloc((size_t)nw * (size_t)nh * 4u);
      if (scaled) mb_raw_premul_downscale(px, w, h, scaled, nw, nh);
      free(px);
      px = scaled, w = nw, h = nh;
    }
    int mips = 1;
    GLuint t = px ? make_tex(px, w, h, &mips) : 0;
    free(px);
    // (freed meanwhile: only on this thread, so never)
    pthread_mutex_lock(&lock);
    im = &imgs[id];
    if (t) {
      im->w = w, im->h = h;
      im->tex = t;
      im->mips = mips;
      im->state = 1;
      im->untold = !im->told;
    } else {
      im->state = -1;
      // (one the app read ready at once: told it failed, as one ready failing on a new context would be)
      im->untold = was == 1 || !im->told;
    }
    pthread_mutex_unlock(&lock);
  }
}

void mb_images_tell(mb_outside_fn f) {
  for (int id = 1; id < nimgs; id++) {
    pthread_mutex_lock(&lock);
    int tell = imgs[id].untold && imgs[id].state != 0;
    int state = imgs[id].state;
    if (tell) imgs[id].untold = 0, imgs[id].told = 1;
    pthread_mutex_unlock(&lock);
    if (tell && f) f(MB_OUTSIDE_IMAGE, id, state);
  }
}

unsigned mb_image_tex(int id) {
  if (id <= 0 || id >= nimgs) return 0;
  return imgs[id].state == 1 ? imgs[id].tex : 0;
}

int32_t mb_host_image_mipmap_status(int32_t id) {
  if (id <= 0 || id >= nimgs) return 0;
  pthread_mutex_lock(&lock);
  image im = imgs[id];
  pthread_mutex_unlock(&lock);
  if (im.state != 1) return 0;
  if (!im.tex) return -1;  // ready at once from raw pixels, its texture made with the next frame
  return im.mips > 1 && im.mips == mb_cr_mip_count(im.w, im.h);
}

int mb_image_mips(int id) {
  if (id <= 0 || id >= nimgs) return 1;
  return imgs[id].state == 1 && imgs[id].mips > 0 ? imgs[id].mips : 1;
}

// A new context: every ready one decoded again (one whose pixels are still here, its texture not made yet, made from
// those), told the app again as it is.
void mb_images_lost(void) {
  n_gone = 0;  // (the old context's, gone with it)
  pthread_mutex_lock(&lock);
  gl_max_tex = 0;
  for (int id = 1; id < nimgs; id++) {
    if (imgs[id].state != 1) continue;
    imgs[id].state = 0;
    imgs[id].tex = 0;
    imgs[id].told = 0;
    if (!imgs[id].px && !push_id(id)) imgs[id].state = -1, imgs[id].untold = 1;
  }
  pthread_mutex_unlock(&lock);
}

// A ready image's pixels read back from its texture through a framebuffer of its own (premultiplied RGBA, as made)
int32_t mb_host_image_pixels(int32_t id, moonbit_bytes_t out) {
  if (id <= 0 || id >= nimgs) return 0;
  image *im = &imgs[id];
  if (im->state != 1) return 0;
  if ((size_t)Moonbit_array_length(out) < (size_t)im->w * im->h * 4) return 0;
  if (!im->tex) {
    // (ready at once, its texture not made yet: load_raw_premul_now's pixels, as they will be made)
    pthread_mutex_lock(&lock);
    int ok = im->state == 1 && !im->tex && im->px;
    if (ok) memcpy(out, im->px, (size_t)im->w * im->h * 4);
    pthread_mutex_unlock(&lock);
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
