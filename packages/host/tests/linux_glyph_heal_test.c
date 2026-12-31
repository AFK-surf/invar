// Words that stand still, a glyph of them refused by the atlas queue (linux_render.c's mb_atlas_put: no memory for its
// copy): drawn whole again with nothing else happening, by the host's own frame (linux_text.c's put_refused):
//   - the frame that refused asks one frame, however many it refused; that frame draws every glyph again (the
//     generation moved on) and puts them, and no frame comes after it;
//   - refused on and on: the frame drawn to put them back, refused too, asks nothing more (no frame after frame
//     drawn for glyphs that cannot be put); the next frame something else asks for puts them, the queue taking them
//     again;
//   - refused on and on with a frame begun outside the window after each of its (a film's, in the same run): the
//     window's count kept its own (linux_app.c names no window once its frame is over), one frame asked still.
// Also refuse texture storage at upload time, first a larger square and then an extra page. Check the actual texture
// handed to GTK across the failures and a recovery with only a small part said to differ.
// The app is a stand-in for ui's text (text.pion): each frame it reads the atlas generation, and where it moved on,
// draws and puts its glyphs again (mb_host_glyph, mb_host_glyph_put). The window shown and drawn by its frame clock,
// as a run's is (linux_app.c); the queue's refusals made by the test (-Wl,--wrap=mb_atlas_put), the frames the text
// asks for counted (-Wl,--wrap=mb_host_request_frame). Linked against the Linux host objects
// (scripts/check-linux-host.sh), run under X (Xvfb) with Mesa's llvmpipe.
#define _POSIX_C_SOURCE 200809L
#include <epoxy/gl.h>
#include <gtk/gtk.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "moonbit.h"
#include "linux.h"

moonbit_string_t moonbit_make_string_raw(int32_t len) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + ((size_t)len + 1) * sizeof(uint16_t));
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  return (moonbit_string_t)(raw + 2);
}

moonbit_string_t moonbit_make_string(int32_t len, uint16_t fill) {
  moonbit_string_t s = moonbit_make_string_raw(len);
  for (int32_t i = 0; i < len; i++) s[i] = fill;
  return s;
}

moonbit_bytes_t moonbit_make_bytes(int32_t len, int fill) {
  if (len < 0) len = 0;
  uint32_t *raw = (uint32_t *)calloc(1, 8 + (size_t)len + 1);
  raw[0] = (uint32_t)len;
  raw[1] = 1;
  uint8_t *p = (uint8_t *)(raw + 2);
  if (len > 0) memset(p, fill, (size_t)len);
  return p;
}

void moonbit_decref(void *p) { (void)p; }

extern mb_callbacks mb_cb;
extern void mb_host_present(float *buf, int32_t count, double r, double g, double b);
extern void mb_linux_test_bind_window_slot(int32_t wid, GtkWidget *win);
extern GtkWidget *mb_linux_test_canvas(int32_t wid, double w, double h);
extern int32_t mb_host_text_key(moonbit_string_t text, double size, int32_t weight, int32_t face);
extern void mb_host_glyph(int32_t key, double *out);
extern void mb_host_glyph_put(int32_t key, int32_t x, int32_t y);
extern int32_t mb_host_atlas_generation(void);
extern int32_t mb_host_atlas_pages(int32_t colour, int32_t n);
extern int32_t mb_host_atlas_pages_most(int32_t colour);
extern int32_t mb_host_layer_render(int32_t id, int32_t pw, int32_t ph, double scale, const float *inst, int32_t count);
extern void mb_host_render_dirty(double x, double y, double w, double h);
extern void mb_host_render_scroll_shift(double x, double y, double w, double h, int32_t dx, int32_t dy);
extern int mb_linux_test_canvas_state(int *damage, int *shift);

static int g_failed = 0;
#define CHECK(cond, ...)                                          \
  do {                                                            \
    if (!(cond)) {                                                \
      fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
      fprintf(stderr, __VA_ARGS__);                               \
      fputc('\n', stderr);                                        \
      g_failed = 1;                                               \
    }                                                             \
  } while (0)

// ---- the atlas queue, as the test has it refuse ----

int __real_mb_atlas_put(int colour, int x, int y, int w, int h, const uint8_t *px);
static int refusing;        // the queue has no memory for a copy
// frames the queue refuses in, as each begins (frame): -1 every one
static int refuse_frames;
static int refused, taken;  // glyphs refused, glyphs taken
// (each glyph taken: where it was put and a sum of its pixels; the pixels of each refused, the same sum)
static uint32_t taken_sum[2], refused_sum[2];
static int put_slot = -1;
static uint32_t px_sum(int colour, int w, int h, const uint8_t *px) {
  uint32_t s = 2166136261u;
  for (size_t i = 0, n = (size_t)w * h * (colour ? 4 : 1); i < n; i++) s = (s ^ px[i]) * 16777619u;
  return s;
}
int __real_mb_atlas_can_put(size_t bytes);
int __wrap_mb_atlas_can_put(size_t bytes) { return !refusing && __real_mb_atlas_can_put(bytes); }
int __wrap_mb_atlas_put(int colour, int x, int y, int w, int h, const uint8_t *px) {
  uint32_t s = px_sum(colour, w, h, px);
  if (refusing) {
    refused++;
    if (put_slot >= 0) refused_sum[put_slot] = s;
    return 0;
  }
  int ok = __real_mb_atlas_put(colour, x, y, w, h, px);
  if (ok) {
    taken++;
    if (put_slot >= 0) taken_sum[put_slot] = s;
  }
  return ok;
}

// ---- the frames the text asks for ----

void __real_mb_host_request_frame(void);
static int text_asked, defer_wake;
void __wrap_mb_host_request_frame(void) {
  text_asked++;
  if (!defer_wake) __real_mb_host_request_frame();
}

// ---- the app: words of two glyphs, standing still ----

static enum { NORMAL, COLD, PRIME, OUTSIDE, RECOVER, NO_MEMORY } upload;
static void (*storage)(GLenum, GLsizei, GLenum, GLsizei, GLsizei, GLsizei);
static int storage_failures;
static GLenum (*get_error)(void);
static GLenum out_of_memory(void) {
  epoxy_glGetError = get_error;
  return GL_OUT_OF_MEMORY;
}
static void refuse_storage(GLenum target, GLsizei levels, GLenum format, GLsizei w, GLsizei h, GLsizei depth) {
  if (target == GL_TEXTURE_2D_ARRAY &&
      ((upload == NO_MEMORY && format == GL_RGBA8) || (format == GL_R8 && depth > 1))) {
    if (format == GL_R8) storage_failures++;
    get_error = epoxy_glGetError;
    epoxy_glGetError = out_of_memory;
    return;
  }
  if (target == GL_TEXTURE_2D_ARRAY && format == GL_R8 && w > 2048) {
    storage_failures++;
    w = 0;  // GL_INVALID_VALUE, leaving the previous array intact
  }
  storage(target, levels, format, w, h, depth);
}

// One ink mark per 512 square. Sixteen fit a 2048 page, the other four need either a larger
// square or another page. Read the actual marks back from GTK, not just the number queued.
static void cold_frame(double w, double h) {
  int side = mb_render_atlas_side(0), count = 20;
  if (side == 2048) {
    if (mb_host_atlas_pages_most(0) == 1) count = 16;
    else CHECK(mb_host_atlas_pages(0, 2), "queue second page");
  }
  uint8_t ink[16 * 16];
  memset(ink, 255, sizeof ink);
  float cells[20 * 64] = {0};
  for (int i = 0; i < count; ++i) {
    int x = (i % 4) * 512 + 128, y = (i / 4) * 512 + 128;
    CHECK(__real_mb_atlas_put(0, x, y, 16, 16, ink), "queue cell %d", i);
    float *d = cells + i * 64;
    d[0] = 12 + (i % 5) * 60, d[1] = 12 + (i / 5) * 50;
    d[2] = d[3] = 16, d[5] = d[11] = 1;
    d[12] = x, d[13] = y, d[14] = d[15] = 16, d[18] = w, d[19] = h;
  }
  if (side == 2048 && count == 20)
    CHECK(!mb_host_layer_render(1, 4, 4, 1, cells, 1), "a failed layer flush rendered");
  mb_host_present(cells, count, 1, 1, 1);
}

static int32_t keys[2];
static int frames;
static int32_t seen_generation = -1;
static double frame_scale = 1.0;  // the window's, as its frames are drawn
static void frame(int32_t wid, double w, double h, double scale, double t) {
  (void)wid;
  (void)t;
  frames++;
  frame_scale = scale;
  refusing = refuse_frames != 0;
  if (refuse_frames > 0) refuse_frames--;
  int32_t g = mb_host_atlas_generation();
  if (g != seen_generation) {
    // (what the atlas held is gone: every glyph drawn and put again, as text.pion's words_forgotten has it)
    seen_generation = g;
    for (int i = 0; i < 2; i++) {
      double out[8] = {0};
      mb_host_glyph(keys[i], out);
      put_slot = i;
      mb_host_glyph_put(keys[i], 4 + i * 40, 4);
      put_slot = -1;
    }
  }
  storage = epoxy_glTexStorage3D;
  epoxy_glTexStorage3D = refuse_storage;
  if (upload == COLD) {
    cold_frame(w, h);
    epoxy_glTexStorage3D = storage;
    return;
  }
  int damage, shift;
  if (upload == OUTSIDE) {
    uint8_t px = 255;
    CHECK(__real_mb_atlas_put(0, mb_render_atlas_side(0), 0, 1, 1, &px), "queue the test glyph");
    mb_host_render_dirty(0, 0, 2, 2);
    mb_host_render_scroll_shift(0, 0, w, h, 0, 4);
    CHECK(mb_linux_test_canvas_state(&damage, &shift) && damage && shift, "missing partial update before loss");
  } else if (upload == NO_MEMORY) {
    uint8_t rgba[4] = {255, 255, 255, 255};
    CHECK(__real_mb_atlas_put(1, 0, 0, 1, 1, rgba), "queue a colour glyph");
  }
  if (upload == PRIME || upload == RECOVER) mb_host_render_dirty(0, 0, 2, 2);
  float inst[64] = {0};
  int white = upload == NORMAL || upload == PRIME || upload == NO_MEMORY;
  mb_host_present(inst, 1, 1, white, white);
  if (upload == OUTSIDE)
    CHECK(!mb_linux_test_canvas_state(&damage, &shift) && !damage && !shift, "rejected frame retained canvas or damage");
  epoxy_glTexStorage3D = storage;
}

// The canvas appends a texture, flipped vertically, to the window's snapshot. Keep a reference so it cannot be
// recycled for the following frame, and check a pixel outside the recovery frame's damage.
static GdkTexture *snapshot(GtkWidget *area, int white) {
  GtkSnapshot *s = gtk_snapshot_new();
  GTK_WIDGET_GET_CLASS(area)->snapshot(area, s);
  GskRenderNode *root = gtk_snapshot_free_to_node(s), *node = root;
  while (node && gsk_render_node_get_node_type(node) == GSK_TRANSFORM_NODE) node = gsk_transform_node_get_child(node);
  GdkTexture *tex = NULL;
  if (node && gsk_render_node_get_node_type(node) == GSK_TEXTURE_NODE) {
    tex = g_object_ref(gsk_texture_node_get_texture(node));
    int w = gdk_texture_get_width(tex), h = gdk_texture_get_height(tex);
    uint8_t *pixels = g_malloc((size_t)w * h * 4);
    gdk_texture_download(tex, pixels, w * 4);
    uint8_t *p = pixels + ((h / 2) * w + w / 2) * 4;
    CHECK(p[1] == (white ? 255 : 0) && p[3] == 255, "unexpected green/alpha %d/%d", p[1], p[3]);
    if (upload == COLD) {
      int visible = 0;
      for (int i = 0; i < 20; ++i) {
        int x = (20 + i % 5 * 60) * w / 320, y = h - 1 - (20 + i / 5 * 50) * h / 240;
        uint8_t *cell = pixels + (y * w + x) * 4;
        visible += cell[1] < 64 && cell[3] == 255;
      }
      CHECK(visible == 16, "cold recovery showed %d of 20 cells", visible);
    }
    g_free(pixels);
  }
  CHECK(tex, "no texture in the canvas snapshot");
  if (root) gsk_render_node_unref(root);
  return tex;
}

static void pump(int ms) {
  gint64 until = g_get_monotonic_time() + (gint64)ms * 1000;
  while (g_get_monotonic_time() < until) {
    while (g_main_context_iteration(NULL, FALSE)) {
    }
    g_usleep(2000);
  }
}

static int32_t key_of(uint16_t c) {
  moonbit_string_t s = moonbit_make_string_raw(1);
  s[0] = c;
  return mb_host_text_key(s, 24.0, 400, 0);
}

int main(void) {
  if (!getenv("DISPLAY") && !getenv("WAYLAND_DISPLAY")) {
    fprintf(stderr, "linux_glyph_heal_test: SKIP (no display)\n");
    return 0;
  }
  gtk_init();
  GtkWidget *win = gtk_window_new();
  gtk_window_set_default_size(GTK_WINDOW(win), 320, 240);
  mb_linux_test_bind_window_slot(0, win);
  GtkWidget *area = mb_linux_test_canvas(0, 320, 240);
  gtk_window_set_child(GTK_WINDOW(win), area);
  gtk_widget_realize(win);
  gtk_widget_realize(area);
  gtk_gl_area_make_current(GTK_GL_AREA(area));
  if (gtk_gl_area_get_error(GTK_GL_AREA(area))) return 1;
  mb_render_setup();
  keys[0] = key_of('W'), keys[1] = key_of('g');
  mb_cb.frame = frame;
  // First paint at a fixed size and scale. There is no previous GTK texture and no resize to wake the app.
  upload = COLD;
  gtk_window_present(GTK_WINDOW(win));
  for (int i = 0; i < 300 && !gtk_widget_get_mapped(win); i++) pump(10);
  CHECK(gtk_widget_get_mapped(win), "the window never shown");
  for (int i = 0; i < 300 && frames < 3; i++) pump(10);
  CHECK(storage_failures == 2 && mb_render_atlas_side(0) == 2048 && mb_host_atlas_pages_most(0) == 1,
        "growth: %d failures, side %d",
        storage_failures, mb_render_atlas_side(0));
  CHECK(frames >= 3 && text_asked == 2 && taken == 6 && refused == 0,
        "first paint: %d frames, %d asks, %d taken, %d refused", frames, text_asked, taken, refused);
  GdkTexture *first = snapshot(area, 1);
  g_clear_object(&first);
  upload = NORMAL;
  pump(200);

  // 1. the atlas started over, the queue refusing both glyphs in the frame that puts them again: that frame asks one
  // frame, which puts both, the same pixels; then nothing more is drawn
  int f0 = frames, asked0 = text_asked;
  taken = refused = 0;
  memset(refused_sum, 0, sizeof refused_sum);
  memset(taken_sum, 0, sizeof taken_sum);
  mb_text_atlas_lost();
  refuse_frames = 1;  // (refusing in that frame alone: taken again once it is drawn)
  __real_mb_host_request_frame();  // (asked by something else: a motion, an input)
  pump(400);
  CHECK(refused == 2, "the refusing frame: %d refused", refused);
  CHECK(text_asked == asked0 + 1, "two refused in a frame asked %d frames", text_asked - asked0);
  CHECK(frames == f0 + 2, "standing words healed in %d frames (2 wanted: the one refused and the one it asked)",
        frames - f0);
  CHECK(taken == 2, "%d glyphs put by the frame the text asked for", taken);
  CHECK(taken_sum[0] == refused_sum[0] && taken_sum[1] == refused_sum[1] && taken_sum[0] != taken_sum[1],
        "the glyphs put again are not the ones refused");
  CHECK(text_asked == asked0 + 1, "the frame that healed asked %d more", text_asked - asked0 - 1);

  // 2. refused on and on: the frame that refused asks one; that one, refused too, asks nothing; no frame after it
  f0 = frames, asked0 = text_asked;
  taken = refused = 0;
  mb_text_atlas_lost();
  refuse_frames = -1;
  __real_mb_host_request_frame();  // (asked by something else: a motion, an input)
  pump(600);
  CHECK(frames == f0 + 2, "refused on and on: %d frames drawn (2 wanted)", frames - f0);
  CHECK(refused == 4 && taken == 0, "%d refused, %d taken", refused, taken);
  CHECK(text_asked == asked0 + 1, "refused on and on asked %d frames", text_asked - asked0);
  // (the queue taking again, the next frame something else asks for puts both)
  refuse_frames = 0;
  __real_mb_host_request_frame();  // (asked by something else: a motion, an input)
  pump(400);
  CHECK(frames == f0 + 3 && taken == 2, "once taken again: %d frames, %d taken", frames - f0, taken);
  CHECK(text_asked == asked0 + 1, "a frame that took them asked %d", text_asked - asked0 - 1);

  // 3. refused on and on, a frame begun outside the window after each of its (a film's, an offscreen one's: in the same
  // run, mb_text_set_scale with no window named): the window's count its own still, one frame asked
  f0 = frames, asked0 = text_asked;
  taken = refused = 0;
  mb_text_atlas_lost();
  refuse_frames = -1;
  __real_mb_host_request_frame();  // (asked by something else: a motion, an input)
  int last = frames, outside = 0;
  gint64 until = g_get_monotonic_time() + 600 * 1000;
  while (g_get_monotonic_time() < until) {
    while (g_main_context_iteration(NULL, FALSE)) {
      if (frames != last) {
        last = frames;
        mb_text_set_scale(frame_scale);
        outside++;
      }
    }
    g_usleep(2000);
  }
  CHECK(outside >= 2, "%d frames begun outside the window", outside);
  CHECK(frames == f0 + 2, "refused on and on, frames begun outside it between: %d frames drawn (2 wanted)",
        frames - f0);
  CHECK(text_asked == asked0 + 1, "refused on and on, frames begun outside it between, asked %d frames",
        text_asked - asked0);
  refuse_frames = 0;
  __real_mb_host_request_frame();
  pump(400);
  CHECK(taken == 2, "once taken again: %d taken", taken);

  // Input frames while the queue still refuses must not rasterize the same words again.
  f0 = frames, asked0 = text_asked;
  taken = refused = 0;
  mb_text_atlas_lost();
  refuse_frames = -1;
  __real_mb_host_request_frame();
  pump(600);
  int gen = seen_generation;
  for (int i = 3; i <= 5; i++) {
    __real_mb_host_request_frame();
    pump(250);
    CHECK(frames == f0 + i && seen_generation == gen && refused == 4 && taken == 0 && text_asked == asked0 + 1,
          "input frame %d: %d frames, generation %+d, %d refused, %d taken, %d asked", i, frames - f0,
          seen_generation - gen, refused, taken, text_asked - asked0);
  }
  refuse_frames = 0;
  __real_mb_host_request_frame();
  pump(400);
  CHECK(frames == f0 + 6 && seen_generation == gen + 1 && taken == 2 && text_asked == asked0 + 1,
        "recovery after input: %d frames, generation %+d, %d taken, %d asked", frames - f0, seen_generation - gen,
        taken, text_asked - asked0);

  // 4. Start with a valid partial canvas. Hold the requested retry until we see which texture GTK kept.
  upload = PRIME;
  __real_mb_host_request_frame();
  pump(300);
  GdkTexture *before = snapshot(area, 1);
  f0 = frames, asked0 = text_asked;
  upload = OUTSIDE;
  defer_wake = 1;
  mb_text_atlas_lost();
  __real_mb_host_request_frame();
  pump(400);
  CHECK(frames == f0 + 1 && text_asked == asked0 + 1, "deferred retry: %d frames, %d asks", frames - f0,
        text_asked - asked0);
  GdkTexture *held = snapshot(area, 1);
  CHECK(held == before, "the window published a failed frame");
  g_clear_object(&held);

  // A complete upload makes the new frame visible, including the area outside its damage.
  defer_wake = 0;
  upload = RECOVER;
  __real_mb_host_request_frame();
  pump(300);
  GdkTexture *after = snapshot(area, 0);
  CHECK(after != before && frames == f0 + 2, "recovery did not publish exactly one frame");
  g_clear_object(&before);
  g_clear_object(&after);

  // 5. Even the smallest colour texture runs out of memory. The GPU's general 250 ms OOM timer must not
  // keep asking for frames after the single text retry has failed. The new white background must appear.
  upload = NO_MEMORY;
  f0 = frames, asked0 = text_asked;
  __real_mb_host_request_frame();
  pump(600);
  CHECK(frames == f0 + 2 && text_asked == asked0 + 1, "persistent OOM: %d frames, %d asks",
        frames - f0, text_asked - asked0);
  held = snapshot(area, 1);
  g_clear_object(&held);

  if (g_failed) return 1;
  printf("linux_glyph_heal_test: ok\n");
  return 0;
}
