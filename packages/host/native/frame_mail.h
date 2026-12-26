// The frame waiting between the thread that makes frames and the one that draws them (Android's: MBView's app thread
// and GL thread, android_host.c). The app's thread makes a frame (fm_present: a buffer of the pool for its floats; the
// size it was laid out at; what of it was said to differ, fm_said) as `fm_made`, handed over as the frame ends
// (fm_publish) as the one `fm_pending`; the drawing thread takes the newest pending as it draws (fm_take: its floats
// the renderer's kept frame, fm_keep), the buffer it held given back to the pool. A frame handed over while the one
// before still waits takes its place, what both said to differ joined (all of it where either was drawn whole, or the
// two were laid out at different sizes): the newest drawn, never a queue of old ones behind it. A frame pending let go
// undrawn (fm_drop_pending: made for a context gone) leaves the next drawn whole. The caller holds one lock round
// fm_publish, fm_take and fm_drop_pending (MBView's `mail`); the pool has its own.
//
// Taken to be shown (fm_keep, `shown`), what the frame said differs is what the renderer draws it by. Taken for a read
// back only (MBView.glSync: the app waits on a pixel of it), it is never shown on the surface: what it said differs is
// not what the next frame drawn is to go by, and the renderer's canvas no longer holds the frame before the next (so
// the next is drawn whole into it, whatever it says).
//
// A frame said to differ nowhere (told, no part), laid out as the one handed over before, with nothing waiting and the
// surface showing the frame kept whole, is let go as it ends (fm_quiet, fm_drop_made): nothing drawn, nothing swapped,
// the screen left showing what it shows (a spinner's frames between its steps, a caret's between its blinks: the
// whole scene's glass drawn again for none of its pixels to change), as Apple's (same_as_shown), Windows' and the
// web's (presentQuiet) hosts let theirs go.
//
// Plain C (pthreads), no GL but fm_keep and fm_reject (gles_render.h, included before this for them):
// packages/host/tests/gles_render_test.c tests it.
#include "glass_damage.h"
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef MB_PARTS
#define MB_PARTS 8
#endif

typedef struct {
  int told, whole, n, joined;
  double r[MB_PARTS][4];
  int has_shift;
  double shift_cx, shift_cy, shift_cw, shift_ch;
  int32_t shift_dx_px, shift_dy_px;
} said_parts;

typedef struct {
  float *f;
  size_t cap;
  int32_t count;
  uint32_t scan_flags;
  double r, g, b, w, h, scale;
  said_parts said;
  int has;
  int was_shown;
} handed_frame;

static handed_frame fm_made, fm_pending;
// what the app said differs of the frame being made (the app's thread)
static said_parts fm_said_now;
// a frame pending was let go undrawn: the next handed over is drawn whole
static int fm_dropped;
// how the last frame handed over was laid out and its ground (the app's thread)
static double fm_last_w = -1.0, fm_last_h, fm_last_scale, fm_last_r, fm_last_g, fm_last_b;
// the surface shows the frame the renderer keeps, all of it (the drawing thread's, read by the app's: fm_shown):
// none yet, a surface made or sized anew, a frame taken only for a read back, or one drawn with a picture missing, not
static int fm_shown_ok;

#define MB_POOL 3
static pthread_mutex_t fm_pool_mu = PTHREAD_MUTEX_INITIALIZER;
static float *fm_pool_f[MB_POOL];
static size_t fm_pool_cap[MB_POOL];
// how many buffers the pool had to make (none once its three go round: the one made, the one pending, the one drawn)
static int fm_pool_made;

// A buffer of at least `need` floats (its room in *cap), from the pool where it has one.
static float *fm_pool_take(size_t need, size_t *cap) {
  float *got = NULL;
  size_t got_cap = 0;
  pthread_mutex_lock(&fm_pool_mu);
  for (int i = 0; i < MB_POOL; i++)
    if (fm_pool_f[i] && fm_pool_cap[i] >= need) {
      got = fm_pool_f[i];
      got_cap = fm_pool_cap[i];
      fm_pool_f[i] = NULL;
      break;
    }
  pthread_mutex_unlock(&fm_pool_mu);
  if (!got) {
    got_cap = need + need / 4;
    got = malloc(got_cap * sizeof(float));
    fm_pool_made++;
  }
  *cap = got_cap;
  return got;
}

static void fm_pool_give(float *f, size_t cap) {
  if (!f) return;
  pthread_mutex_lock(&fm_pool_mu);
  for (int i = 0; i < MB_POOL; i++)
    if (!fm_pool_f[i]) {
      fm_pool_f[i] = f;
      fm_pool_cap[i] = cap;
      f = NULL;
      break;
    }
  pthread_mutex_unlock(&fm_pool_mu);
  free(f);
}

static void said_add(said_parts *d, double x, double y, double w, double h) {
  d->told = 1;
  if (w < 0 || h < 0) {
    d->whole = 1;
  } else {
    mb_dirty_part_add(d->r, &d->n, MB_PARTS, x, y, w, h);
  }
}

static void said_shift(said_parts *d, double cx, double cy, double cw, double ch, int32_t dx_px, int32_t dy_px) {
  if (dx_px == 0 && dy_px == 0) return;
  d->told = 1;
  if (d->has_shift) {
    d->whole = 1;
    d->has_shift = 0;
    return;
  }
  d->has_shift = 1;
  d->shift_cx = cx;
  d->shift_cy = cy;
  d->shift_cw = cw;
  d->shift_ch = ch;
  d->shift_dx_px = dx_px;
  d->shift_dy_px = dy_px;
}

// Only the interior moves. Split a straddling rectangle into up to four stationary
// margins and its translated, clipped interior. Keep the same whole-pixel bounds
// as canvas_shift_blit, including the stationary fractional pixels along the rim.
static void said_moved(said_parts *d, const double r[4], double scale) {
  double x = r[0], y = r[1], right = x + r[2], bottom = y + r[3];
  double l = ceil(d->shift_cx * scale - 1e-6) / scale;
  double t = ceil(d->shift_cy * scale - 1e-6) / scale;
  double b = floor((d->shift_cy + d->shift_ch) * scale + 1e-6) / scale;
  double end = floor((d->shift_cx + d->shift_cw) * scale + 1e-6) / scale;
  double x0 = fmax(x, l), y0 = fmax(y, t), x1 = fmin(right, end), y1 = fmin(bottom, b);
  if (x1 <= x0 || y1 <= y0) {
    said_add(d, x, y, r[2], r[3]);
    return;
  }
  said_add(d, x, y, r[2], y0 - y);
  said_add(d, x, y1, r[2], bottom - y1);
  said_add(d, x, y0, x0 - x, y1 - y0);
  said_add(d, x1, y0, right - x1, y1 - y0);
  double dx = d->shift_dx_px / scale, dy = d->shift_dy_px / scale;
  x0 = fmax(l, x0 + dx);
  y0 = fmax(t, y0 + dy);
  x1 = fmin(end, x1 + dx);
  y1 = fmin(b, y1 + dy);
  if (x1 > x0 && y1 > y0) said_add(d, x0, y0, x1 - x0, y1 - y0);
}

// Frame d replaces was before it is drawn. Its damage is relative to was,
// so carry the older damage by the newer shift alone, even on reversal.
static void said_join(said_parts *d, const said_parts *was, double scale) {
  d->joined = 1;
  int64_t dx = d->has_shift ? d->shift_dx_px : 0;
  int64_t dy = d->has_shift ? d->shift_dy_px : 0;
  if (!d->told || !was->told || d->whole || was->whole || !(scale > 0.0)) goto whole;
  if (d->has_shift && was->has_shift) {
    if (d->shift_cx != was->shift_cx || d->shift_cy != was->shift_cy ||
        d->shift_cw != was->shift_cw || d->shift_ch != was->shift_ch) goto whole;
    dx += was->shift_dx_px;
    dy += was->shift_dy_px;
    if (dx < INT32_MIN || dx > INT32_MAX || dy < INT32_MIN || dy > INT32_MAX ||
        fabs((double)dx) >= d->shift_cw * scale - 1.0 || fabs((double)dy) >= d->shift_ch * scale - 1.0)
      goto whole;
  }
  for (int i = 0; i < was->n; i++) {
    const double *r = was->r[i];
    if (d->has_shift) said_moved(d, r, scale);
    else said_add(d, r[0], r[1], r[2], r[3]);
  }
  if (d->has_shift) {
    d->shift_dx_px = (int32_t)dx;
    d->shift_dy_px = (int32_t)dy;
    d->has_shift = dx != 0 || dy != 0;
  } else if (was->has_shift) {
    said_shift(d, was->shift_cx, was->shift_cy, was->shift_cw, was->shift_ch, was->shift_dx_px, was->shift_dy_px);
  }
  return;
whole:
  d->whole = d->told = 1;
  d->has_shift = 0;
}

// (the app's thread) a part of the frame being made said to differ (w or h below 0: all of it)
static void fm_said(double x, double y, double w, double h) { said_add(&fm_said_now, x, y, w, h); }

// (the app's thread) a scroll shift of the kept canvas for the frame being made
static void fm_said_shift(double cx, double cy, double cw, double ch, int32_t dx_px, int32_t dy_px) {
  said_shift(&fm_said_now, cx, cy, cw, ch, dx_px, dy_px);
}

// (the app's thread) a frame of `count` instances made, laid out at w × h points, `scale` pixels a point: the buffer
// of at least `need` floats its instances are drawn out into (presented twice in one frame: the second in the first's
// place, both said).
static float *fm_present(size_t need, int32_t count, double r, double g, double b, double w, double h, double scale) {
  if (fm_made.has) {
    said_parts was = fm_made.said;
    fm_made.said = fm_said_now;
    if (fm_made.w != w || fm_made.h != h || fm_made.scale != scale) was.whole = 1;
    said_join(&fm_made.said, &was, scale);
  } else {
    fm_made.said = fm_said_now;
  }
  fm_said_now = (said_parts){0};
  if (fm_made.cap < need) {
    fm_pool_give(fm_made.f, fm_made.cap);
    fm_made.f = fm_pool_take(need, &fm_made.cap);
  }
  fm_made.count = count;
  fm_made.scan_flags = ~0u;
  fm_made.r = r;
  fm_made.g = g;
  fm_made.b = b;
  fm_made.w = w;
  fm_made.h = h;
  fm_made.scale = scale;
  fm_made.has = 1;
  return fm_made.f;
}

// (the drawing thread) whether the surface now shows the frame kept, all of it (fm_shown_ok)
static void fm_shown(int ok) { __atomic_store_n(&fm_shown_ok, ok ? 1 : 0, __ATOMIC_RELEASE); }

// (the app's thread, under the lock, as a frame ends) whether the frame made shows nothing new, to be let go
// (fm_drop_made) rather than handed over: said to differ nowhere, laid out at the size and on the ground of the one
// handed over before, no frame waiting nor one let go undrawn since, the surface showing the frame kept whole, and
// nothing easing (`settling()`: adaptive glass still easing, every frame of it drawn). The drawing thread says what
// eases as it draws, then that the surface shows it (fm_shown): read the other way round, shown first, so what eases
// is never older than what is shown.
static int fm_quiet(int (*settling)(void)) {
  if (!fm_made.has || fm_pending.has || fm_dropped) return 0;
  if (!fm_made.said.told || fm_made.said.whole || fm_made.said.n != 0 || fm_made.said.has_shift) return 0;
  if (fm_made.w != fm_last_w || fm_made.h != fm_last_h || fm_made.scale != fm_last_scale || fm_made.r != fm_last_r ||
      fm_made.g != fm_last_g || fm_made.b != fm_last_b)
    return 0;
  if (!__atomic_load_n(&fm_shown_ok, __ATOMIC_ACQUIRE)) return 0;
  return !settling();
}

// (the app's thread, under the lock) the frame made let go, not handed over (fm_quiet): its buffer kept for the next
static void fm_drop_made(void) {
  fm_made.has = 0;
  fm_made.count = 0;
  fm_made.said = (said_parts){0};
}

// (the app's thread, under the lock, as a frame ends) the frame made handed over: whether there was one
static int fm_publish(void) {
  if (!fm_made.has) return 0;
  fm_last_w = fm_made.w;
  fm_last_h = fm_made.h;
  fm_last_scale = fm_made.scale;
  fm_last_r = fm_made.r;
  fm_last_g = fm_made.g;
  fm_last_b = fm_made.b;
  if (fm_pending.has) {
    if (fm_pending.w != fm_made.w || fm_pending.h != fm_made.h || fm_pending.scale != fm_made.scale) {
      fm_made.said.whole = fm_made.said.told = 1;
      fm_made.said.has_shift = 0;
    } else {
      said_join(&fm_made.said, &fm_pending.said, fm_made.scale);
    }
  }
  if (fm_dropped) {
    fm_made.said.whole = fm_made.said.told = 1;
    fm_made.said.has_shift = 0;
    fm_dropped = 0;
  }
  // (the pending one's buffer, never drawn, the next made's)
  float *f = fm_pending.f;
  size_t cap = fm_pending.cap;
  fm_pending = fm_made;
  fm_made = (handed_frame){0};
  fm_made.f = f;
  fm_made.cap = cap;
  return 1;
}

// (the drawing thread, under the lock) the frame pending taken into *got (its buffer the taker's, to give back to the
// pool once it is done with it): whether there was one
static int fm_take(handed_frame *got) {
  if (!fm_pending.has) return 0;
  *got = fm_pending;
  fm_pending = (handed_frame){0};
  // Between take and the glyph upload the app may already publish another frame. It cannot be quiet yet.
  got->was_shown = __atomic_load_n(&fm_shown_ok, __ATOMIC_ACQUIRE);
  fm_shown(0);
  return 1;
}

// (under the lock) the frame pending let go undrawn: the next handed over drawn whole
static void fm_drop_pending(void) {
  if (!fm_pending.has) return;
  fm_pool_give(fm_pending.f, fm_pending.cap);
  fm_pending = (handed_frame){0};
  fm_dropped = 1;
}

#ifdef MB_GLES_RENDER
// The frame taken stays separate until its glyphs are uploaded. On loss the renderer still owns the previous
// frame, and the next frame must be drawn whole even if the app reports no damage.
static void fm_reject(handed_frame *got, int swap, int valid) {
  if (got->has) fm_pool_give(got->f, got->cap);
  got->has = 0;
  fm_shown(0);
  dirty_told = dirty_whole = dirty_n = shift_has = 0;
  canvas_invalidate();
  if (!swap) return;
  if (valid && fbuf) {
    draw_kept();
  } else {
    glBindFramebuffer(GL_FRAMEBUFFER, target_fb);
    glDisable(GL_SCISSOR_TEST);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
  }
}

// (the drawing thread, its context current) the frame taken made the renderer's kept one (fbuf: drawn by
// gl_present_kept, again by draw_kept), the buffer it held given back. `shown` 0: taken for a read back, never shown
// (above).
static void fm_keep(handed_frame *got, int shown) {
  if (!shown || got->said.joined || !got->was_shown) surface_forget();
  float *was = fbuf;
  size_t was_cap = fcap;
  fbuf = got->f;
  fcap = got->cap;
  kept_count = got->count;
  kept_scan_flags = got->scan_flags;
  // (its layers' pictures sampled the right way up, as gl_present turns them on one thread: each frame taken once)
  if (kept_scan_flags & MB_SCAN_POS_TEX) flip_layer_uvs(fbuf, kept_count);
  kept_r = got->r;
  kept_g = got->g;
  kept_b = got->b;
  cur_w = got->w;
  cur_h = got->h;
  cur_scale = got->scale;
  if (shown) {
    dirty_told = got->said.told;
    dirty_whole = got->said.whole;
    dirty_n = got->said.n;
    memcpy(dirty, got->said.r, sizeof dirty);
    shift_has = got->said.has_shift;
    shift_cx = got->said.shift_cx;
    shift_cy = got->said.shift_cy;
    shift_cw = got->said.shift_cw;
    shift_ch = got->said.shift_ch;
    shift_dx_px = got->said.shift_dx_px;
    shift_dy_px = got->said.shift_dy_px;
  } else {
    dirty_told = dirty_whole = dirty_n = 0;
    shift_has = 0;
    if (!offscreen) canvas_invalidate();
  }
  fm_pool_give(was, was_cap);
  got->has = 0;
}
#endif
