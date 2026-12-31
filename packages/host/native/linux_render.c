// The Linux host's renderer: GLES 3's (gles_render.h, Android's too) in the window's GtkGLArea, whose context GTK
// makes (OpenGL ES 3, asked for: linux_app.c) and makes current while it renders; its functions through epoxy, as
// GTK's own. Without a window (an offscreen render) a context of its own on EGL's surfaceless platform (Mesa's),
// drawn into a framebuffer of its own.
// The HarmonyOS host's too (__OHOS__): in the context of ohos_app.c, through the system's own headers, with no
// offscreen render.
#ifdef __OHOS__
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#else
#include <epoxy/gl.h>
#include <epoxy/egl.h>
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <zlib.h>
#include "linux.h"
#include "corner_sl.h"

#ifdef __OHOS__
// (its log takes a format of its own, where what is not said public is not shown: the line made first)
#include <hilog/log.h>
#define LOG(...) do { \
    char line_[512]; \
    snprintf(line_, sizeof line_, __VA_ARGS__); \
    OH_LOG_Print(LOG_APP, LOG_INFO, 0x1A7A, "invar", "%{public}s", line_); \
  } while (0)
#else
#define LOG(...) (fprintf(stderr, "invar: " __VA_ARGS__), fputc('\n', stderr))
#endif

// The native views' pages are under the canvas (linux_views.c): where one shows, the canvas is taken away
// (gles_render.h); a player's picture is drawn in it (linux_player.h), as Android's views' are.
#define MB_VIEWS_UNDER 1
static GLuint white_tex;  // a page's picture here: one white texel (its coverage is what is drawn), in the context now

static int view_under(int tid) { return !mb_view_is_player(tid - MB_VIEW_TEX); }

static GLuint mb_layer_gl_tex(int id);

// what an instance's image (slot 20) is drawn from: an offscreen layer's, a stream's picture, a decoded image's,
// a player's frame, a page's white texel
static GLuint image_tex(int id) {
  if (id > MB_LAYER_TEX) return mb_layer_gl_tex(id - MB_LAYER_TEX);
  if (id > MB_VIEW_TEX && !view_under(id)) return (GLuint)mb_player_tex(id - MB_VIEW_TEX);
  if (id > MB_VIEW_TEX) {
    if (!white_tex) {
      static const uint8_t white[4] = {255, 255, 255, 255};
      glGenTextures(1, &white_tex);
      glBindTexture(GL_TEXTURE_2D, white_tex);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    }
    return white_tex;
  }
  if (id > MB_STREAM_TEX) return (GLuint)mb_stream_tex(id - MB_STREAM_TEX);
  return (GLuint)mb_image_tex(id);
}

static void view_parts_in(int tid, int32_t start, int32_t end) { (void)tid, (void)start, (void)end; }

#define MB_IMAGE_MIPS_DEFINED 1
static int image_mips(int id) {
  return (id > 0 && id <= MB_STREAM_TEX) ? mb_image_mips(id) : 1;
}

// (what pictures drawn apart from the frames draw from: the glyphs kept put in the atlases first, gles_pixels_of)
static int atlas_upload(void);
#define GL_ATLAS_FLUSH() do { if (!atlas_upload()) return 0; } while (0)
static int ready;  // gl_setup done in the context now current
int mb_app_gl_current(void);
void mb_images_upload(void);
static EGLContext canvas_ctx;
#ifndef __OHOS__
static EGLContext off_ctx;
#endif

static int render_current(void) {
  if (!ready) return 0;
  if (canvas_ctx && eglGetCurrentContext() == canvas_ctx) return 1;
  return mb_app_gl_current() && eglGetCurrentContext() == canvas_ctx;
}

static void render_flip_other_windows(int tid);
#define MB_FLIP_OTHER_WINDOWS render_flip_other_windows
static void render_layer_changed_other_windows(void);
#define MB_LAYER_CHANGED_OTHER_WINDOWS render_layer_changed_other_windows
#define MB_GL3D_IMAGES 1
#include "gles_render.h"

// ---- the glyphs put in the atlases (linux_text.c), uploaded as the next frame is drawn ----

typedef struct {
  int colour, x, y, w, h;
  uint8_t *px;
  // (a PAGES op, px NULL: the atlas `pages` pages from here on)
  int pages;
} atlas_put;
static atlas_put *puts_;
static int n_puts, cap_puts;

static uint8_t *atlas_space(size_t bytes) {
  if (n_puts == cap_puts) {
    int cap = cap_puts ? cap_puts * 2 : 256;
    atlas_put *grown = realloc(puts_, sizeof *puts_ * (size_t)cap);
    if (!grown) return NULL;
    puts_ = grown;
    cap_puts = cap;
  }
  return malloc(bytes);
}

// Try the same allocations without writing stale pixels or queuing a draw. Keep the pointer
// observable: otherwise Clang can fold the malloc/free pair into an unconditional success.
int mb_atlas_can_put(size_t bytes) {
  uint8_t *volatile copy = atlas_space(bytes);
  if (!copy) return 0;
  free(copy);
  return 1;
}

// 1 when queued; 0, nothing queued and the queue as it was, where there is no memory for the copy or the queue's room.
int mb_atlas_put(int colour, int x, int y, int w, int h, const uint8_t *px) {
  if (w <= 0 || h <= 0) return 0;
  size_t n = (size_t)w * h * (colour ? 4 : 1);
  uint8_t *copy = atlas_space(n);
  if (!copy) return 0;
  memcpy(copy, px, n);
  puts_[n_puts++] = (atlas_put){colour, x, y, w, h, copy, 0};
  return 1;
}

// the pages each atlas has for what is put and drawn from now on (the ops kept say it to the context)
static int atlas_told[2] = {1, 1};
// Drain the queue even on failure. A smaller side changes the page stride of the remaining glyphs of that atlas.
static int atlas_upload(void) {
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  int prior_oom = gl_oom_seen, lowered = 0;
  int side[2] = {gl_atlas_side_for(0), gl_atlas_side_for(1)};
  int lost[2] = {0};
  for (int i = 0; i < n_puts; i++) {
    atlas_put *p = &puts_[i];
    int c = !!p->colour;
    if (p->pages > 0) {
      // (pages there was no memory for: the most the atlas has from now on, and every glyph drawn again in them)
      int most = gl_atlas_most(c);
      if (!gl_atlas_pages(c, p->pages)) {
        lost[c] = 1;
        lowered |= gl_atlas_most(c) < most;
      }
      continue;
    }
    if (!lost[c] && !gl_atlas_sub(c, p->x, p->y, p->w, p->h, p->px)) lost[c] = 1;
    free(p->px);
  }
  n_puts = 0;
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  if (lost[0] || lost[1]) {
    // Keep the deferred trim and any earlier OOM. Text already asks once for a new frame, so don't also
    // arm the window's repeating GPU retry timer for an atlas that may never fit.
    gl_oom_seen = prior_oom;
    lowered |= gl_atlas_side_for(0) < side[0] || gl_atlas_side_for(1) < side[1];
    atlas_told[0] = gl_atlas_have[0];
    atlas_told[1] = gl_atlas_have[1];
  }
  return mb_text_atlas_uploaded(lost[0] || lost[1], lowered);
}

// ---- the windows of one run (linux_app.c): what gles_render.h keeps of the frame, each window's ----

// What a window keeps of its frames (gles_render.h's, of the window in place: the window's while it is): the size it
// is drawn at, the frame kept (its instances, ground), the canvas it is drawn into and what of it is said to differ.
// GL's objects of the one context all the windows are drawn in (programs, atlases, textures) are theirs together.
typedef struct {
  int fb_w, fb_h;
  double cur_w, cur_h, cur_scale;
  GLuint target_fb, canvas_fb, canvas_tex, canvas_fb2, canvas_tex2;
  int canvas_w, canvas_h, canvas2_w, canvas2_h, canvas_ok;
  double dirty[MB_PARTS][4];
  int dirty_n, dirty_whole, dirty_told, pictures_missing;
  int shift_has;
  double shift_cx, shift_cy, shift_cw, shift_ch;
  int32_t shift_dx_px, shift_dy_px;
  float *fbuf;
  size_t fcap;
  int32_t kept_count;
  uint32_t kept_scan_flags;
  int kept_presented;
  double kept_r, kept_g, kept_b;
  GLuint ad_tex[2], ad_fb[2];
  int ad_cur, ad_settling;
  mb_ad_slot ad_slots[MB_ADAPTIVE_MAX];
  double ad_last_time;
  uint64_t ad_frame_serial;
  // (its glass's state over time: which adaptive slots settled, its bare words' textures and slots)
  gl_win_glass glass;
  // (its instance: made anew as a window of its number is let go, mb_render_forget; what its read backs are said of)
  uint64_t gen;
} RenderWin;
static RenderWin render_wins[MB_WINS];
static int render_at;  // the window whose frame gles_render.h holds now
static uint64_t render_gen_next = 1;
static int kept_presented;
static uint64_t kept_present_gen;

static void render_flip_other_windows(int tid) {
  for (int i = 0; i < MB_WINS; i++) {
    RenderWin *w = &render_wins[i];
    if (i != render_at && w->fbuf && (w->kept_scan_flags & MB_SCAN_POS_TEX) &&
        flip_layer_instances(w->fbuf, w->kept_count, tid)) w->canvas_ok = 0;
  }
}

// An offscreen layer was written (layer_changed): its texture is every window's, and so may be a kept canvas showing
// it as it was. Each window's next frame is drawn whole, as win_render.cpp has it.
static void render_layer_changed_other_windows(void) {
  for (int i = 0; i < MB_WINS; i++)
    if (i != render_at) render_wins[i].canvas_ok = 0;
}

// Only on the drawing thread. A context's programs and captures are shared, its windows' canvases are not.
int64_t mb_render_solid_step(int64_t until, int64_t now, int flags) {
  int64_t next = gl_solid_step(until, now, flags);
  if (until && !next) {
    for (int i = 0; i < MB_WINS; i++) {
      render_wins[i].canvas_ok = 0;
      render_wins[i].pictures_missing = 1;
    }
  }
  return next;
}

static void render_take(RenderWin *w) {
  w->fb_w = fb_w, w->fb_h = fb_h, w->cur_w = cur_w, w->cur_h = cur_h, w->cur_scale = cur_scale;
  w->target_fb = target_fb, w->canvas_fb = canvas_fb, w->canvas_tex = canvas_tex;
  w->canvas_fb2 = canvas_fb2, w->canvas_tex2 = canvas_tex2;
  w->canvas_w = canvas_w, w->canvas_h = canvas_h, w->canvas2_w = canvas2_w, w->canvas2_h = canvas2_h, w->canvas_ok = canvas_ok;
  memcpy(w->dirty, dirty, sizeof dirty);
  w->dirty_n = dirty_n, w->dirty_whole = dirty_whole, w->dirty_told = dirty_told;
  w->shift_has = shift_has, w->shift_cx = shift_cx, w->shift_cy = shift_cy, w->shift_cw = shift_cw, w->shift_ch = shift_ch;
  w->shift_dx_px = shift_dx_px, w->shift_dy_px = shift_dy_px;
  w->pictures_missing = pictures_missing;
  w->fbuf = fbuf, w->fcap = fcap;
  w->kept_scan_flags = kept_scan_flags;
  w->kept_count = kept_count, w->kept_presented = kept_presented, w->kept_r = kept_r, w->kept_g = kept_g, w->kept_b = kept_b;
  memcpy(w->ad_tex, ad_tex, sizeof ad_tex);
  memcpy(w->ad_fb, ad_fb, sizeof ad_fb);
  w->ad_cur = ad_cur, w->ad_settling = ad_settling;
  memcpy(w->ad_slots, ad_slots, sizeof ad_slots);
  w->ad_last_time = ad_last_time, w->ad_frame_serial = ad_frame_serial;
  gl_win_glass_take(&w->glass);
}

static void render_put(const RenderWin *w) {
  fb_w = w->fb_w, fb_h = w->fb_h, cur_w = w->cur_w, cur_h = w->cur_h, cur_scale = w->cur_scale;
  target_fb = w->target_fb, canvas_fb = w->canvas_fb, canvas_tex = w->canvas_tex;
  canvas_fb2 = w->canvas_fb2, canvas_tex2 = w->canvas_tex2;
  canvas_w = w->canvas_w, canvas_h = w->canvas_h, canvas2_w = w->canvas2_w, canvas2_h = w->canvas2_h, canvas_ok = w->canvas_ok;
  memcpy(dirty, w->dirty, sizeof dirty);
  dirty_n = w->dirty_n, dirty_whole = w->dirty_whole, dirty_told = w->dirty_told;
  shift_has = w->shift_has, shift_cx = w->shift_cx, shift_cy = w->shift_cy, shift_cw = w->shift_cw, shift_ch = w->shift_ch;
  shift_dx_px = w->shift_dx_px, shift_dy_px = w->shift_dy_px;
  pictures_missing = w->pictures_missing;
  fbuf = w->fbuf, fcap = w->fcap;
  kept_scan_flags = w->fbuf ? w->kept_scan_flags : ~0u;
  kept_count = w->kept_count, kept_presented = w->kept_presented, kept_r = w->kept_r, kept_g = w->kept_g, kept_b = w->kept_b;
  memcpy(ad_tex, w->ad_tex, sizeof ad_tex);
  memcpy(ad_fb, w->ad_fb, sizeof ad_fb);
  ad_cur = w->ad_cur, ad_settling = w->ad_settling;
  memcpy(ad_slots, w->ad_slots, sizeof ad_slots);
  ad_last_time = w->ad_last_time, ad_frame_serial = w->ad_frame_serial;
  gl_win_glass_put(&w->glass);
}

// A read back of window `wid`'s frame found its adaptive slot `slot` settled while another window's is held: kept as
// that window's, where it is that instance still (one let go since: dropped).
static void render_ad_conv_beside(int wid, uint64_t gen, int slot, uint64_t serial) {
  if (wid < 0 || wid >= MB_WINS || slot < 0 || slot >= MB_ADAPTIVE_MAX) return;
  RenderWin *w = &render_wins[wid];
  if (w->gen != gen) return;
  if (serial > w->glass.ad_conv_serial[slot]) w->glass.ad_conv_serial[slot] = serial;
}

void mb_render_use(int wid) {
  gl_ad_conv_beside = render_ad_conv_beside;
  if (wid < 0 || wid >= MB_WINS || wid == render_at) return;
  render_take(&render_wins[render_at]);
  render_put(&render_wins[wid]);
  render_at = wid;
  gl_win_id = wid;
  gl_win_gen = render_wins[wid].gen;
}

// What window `wid` kept let go of, as it closes (the context current): the next window given its number starts as
// none was drawn.
void mb_render_forget(int wid) {
  if (wid <= 0 || wid >= MB_WINS) return;
  int back = render_at == wid ? 0 : render_at;
  mb_render_use(wid);
  if (ready && canvas_fb) {
    glDeleteFramebuffers(1, &canvas_fb);
    glDeleteTextures(1, &canvas_tex);
  }
  if (ready && canvas_fb2) {
    glDeleteFramebuffers(1, &canvas_fb2);
    glDeleteTextures(1, &canvas_tex2);
  }
  if (ready) {
    for (int i = 0; i < 2; i++) {
      if (ad_fb[i]) glDeleteFramebuffers(1, &ad_fb[i]);
      if (ad_tex[i]) glDeleteTextures(1, &ad_tex[i]);
    }
    gl_win_glass_free_here();
  }
  free(fbuf);
  RenderWin none = {0};
  render_put(&none);
  render_wins[wid] = none;
  mb_render_use(back);
  render_wins[wid] = none;
  // (the next window given its number another instance: what is read back of this one's frames now, dropped)
  render_wins[wid].gen = render_gen_next++;
}

void mb_render_setup(void) {
  // (each window's canvas gone with the old context, as the one in place's: canvas_lost)
  for (int k = 0; k < MB_WINS; k++) {
    render_wins[k].canvas_fb = render_wins[k].canvas_tex = 0;
    render_wins[k].canvas_fb2 = render_wins[k].canvas_tex2 = 0;
    render_wins[k].canvas_ok = 0;
    render_wins[k].canvas_w = render_wins[k].canvas_h = 0;
    render_wins[k].canvas2_w = render_wins[k].canvas2_h = 0;
    render_wins[k].shift_has = 0;
    render_wins[k].ad_tex[0] = render_wins[k].ad_tex[1] = 0;
    render_wins[k].ad_fb[0] = render_wins[k].ad_fb[1] = 0;
    render_wins[k].ad_cur = 0;
    render_wins[k].ad_settling = 0;
    memset(render_wins[k].ad_slots, 0, sizeof render_wins[k].ad_slots);
    // (its glass's state over time gone with the textures, as the one in place's: glass_lost)
    memset(&render_wins[k].glass, 0, sizeof render_wins[k].glass);
  }
  int prev_side0 = gl_atlas_side_for(0), prev_side1 = gl_atlas_side_for(1);
  canvas_ctx = eglGetCurrentContext();
  gl_setup();
  // what the atlases held is gone with the old context (the app draws its glyphs again: linux_text.c's generation),
  // their pages one again
  for (int i = 0; i < n_puts; i++) free(puts_[i].px);
  n_puts = 0;
  if (ready || atlas_told[0] > 1 || atlas_told[1] > 1 ||
      gl_atlas_side_for(0) != prev_side0 || gl_atlas_side_for(1) != prev_side1) {
    atlas_told[0] = atlas_told[1] = 1;
    mb_text_atlas_lost();
  }
  ready = 1;
  mb_images_lost();
  mb_streams_lost();
  mb_players_lost();
  mb_yuv_lost();
  white_tex = 0;
}

void mb_render_target(int pw, int ph, double w, double h, double scale) {
  GLint fb = 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fb);
  target_fb = (GLuint)fb;
  // (whatever GTK draws into, told each frame: framebuffer 0 checked as it is drawn into, as an area's is)
  gl_surface_told();
  fb_w = pw;
  fb_h = ph;
  cur_w = w;
  cur_h = h;
  cur_scale = scale;
}

void mb_render_present(const float *inst, int32_t count, double r, double g, double b) {
  if (!ready) return;
  if (!atlas_upload()) {
    // The next damage is relative to a frame we never presented. Rebuild the canvas in full.
    dirty_told = dirty_whole = dirty_n = shift_has = 0;
    canvas_invalidate();
    return;
  }
  mb_images_upload();
  mb_streams_upload();
  gl_present(inst, count, r, g, b);
  if (!draw_hard_failed) {
    kept_presented = 1;
    kept_present_gen++;
  }
}

uint64_t mb_render_kept_present_gen(void) { return kept_present_gen; }

void mb_render_drop_stale_errors(void) {
  if (ready) {
    for (int i = 0; i < 16 && glGetError() != GL_NO_ERROR; i++) {}
  }
}

void mb_render_set_fixed_dt(double dt) { gl_set_fixed_dt(dt); }
void mb_render_adaptive_reset(void) { gl_adaptive_reset(); }
int mb_render_adaptive_settling(void) { return gl_adaptive_settling(); }
int mb_render_adaptive_step(void) { return ready ? gl_adaptive_step() : 0; }

int32_t mb_host_layer_supported(void) { return ready ? 1 : 0; }

int32_t mb_host_layer_render(int32_t id, int32_t pw, int32_t ph, double scale, const float *inst, int32_t count) {
  if (!render_current()) return 0;
  if (!atlas_upload()) return 0;
  mb_images_upload();
  mb_streams_upload();
  return gl_layer_render(id, pw, ph, scale, inst, count);
}

void mb_host_layer_destroy(int32_t id) {
  if (!render_current()) return;
  gl_layer_destroy(id);
}

int32_t mb_host_layer_read_rgba(int32_t id, uint8_t *out, int32_t max_len) {
  if (!render_current()) return 0;
  return gl_layer_read_rgba(id, out, max_len);
}

int32_t mb_host_layer_upload_rgba(int32_t id, int32_t pw, int32_t ph, const uint8_t *rgba, int32_t len) {
  if (!render_current()) return 0;
  return gl_layer_upload_rgba(id, pw, ph, rgba, len);
}

int32_t mb_host_shader_create(int32_t id, const char *msl, const char *glsl, const char *hlsl) {
  (void)msl;
  (void)hlsl;
  if (!render_current()) return 0;
  return gl_shader_create(id, glsl);
}

void mb_host_shader_destroy(int32_t id) {
  if (!render_current()) return;
  gl_shader_destroy(id);
}

int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                           const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                           int32_t flags) {
  if (!render_current()) return 0;
  mb_images_upload();
  mb_streams_upload();
  return gl_shader_run(shader_id, target_layer_id, pw, ph, uniforms, n_uniforms, tex_ids, n_tex, flags);
}

int32_t mb_host_mesh_draw_batch(int32_t target_layer_id, int32_t pw, int32_t ph, int32_t clear,
                                const float *verts, int32_t n_verts,
                                const int32_t *indices, int32_t n_indices,
                                const float *cmds, int32_t n_cmds) {
  if (!render_current()) return 0;
  mb_images_upload();
  mb_streams_upload();
  return gl_mesh_draw_batch(target_layer_id, pw, ph, clear, verts, n_verts, indices, n_indices, cmds, n_cmds);
}

// (the window's frame is GTK's once drawn: drawn again into a framebuffer of its own)
int mb_render_snapshot(const char *path) {
  if (!ready || !kept_presented || fb_w <= 0 || fb_h <= 0 || kept_count < 0) return 0;
  GLint was = 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &was);
  if (!draw_kept_read()) {
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)was);
    return 0;
  }
  // Native views are absent from read_fb. Composite its premultiplied pixels over black by setting only alpha.
  GLboolean had_scissor = glIsEnabled(GL_SCISSOR_TEST);
  glDisable(GL_SCISSOR_TEST);
  glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
  glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
  if (had_scissor) glEnable(GL_SCISSOR_TEST);
  int ok = gl_png(path, read_fb);
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)was);
  return ok;
}

int mb_render_snapshot_transparent(const char *path) {
  if (!ready || !kept_presented || fb_w <= 0 || fb_h <= 0 || kept_count < 0) return 0;
  GLint was = 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &was);
  int prev_over = over_other;
  over_other = 1;
  int drawn_ok = draw_kept_read();
  over_other = prev_over;
  int ok = drawn_ok ? gl_png(path, read_fb) : 0;
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)was);
  return ok;
}

// Read back the kept offscreen frame as straight RGBA8 (rows from the top) into `out`.
// When `transparent` is non-zero, clears to (0, 0, 0, 0) via `over_other` and unpremultiplies alpha
// identically to Apple's `mbf_read_rgba_inst`; otherwise flattens alpha to 255.
int32_t mb_render_read_snapshot_rgba(int32_t transparent, uint8_t *out, int32_t out_len) {
  if (!ready || !kept_presented || fb_w <= 0 || fb_h <= 0 || kept_count < 0 || !out || out_len < 0) return 0;
  size_t n_px = (size_t)fb_w * (size_t)fb_h;
  if ((size_t)fb_w > SIZE_MAX / 4u / (size_t)fb_h || n_px > (size_t)out_len / 4u) return 0;
  size_t row = (size_t)fb_w * 4u;
  uint8_t *px = malloc(row * (size_t)fb_h);
  if (!px) return 0;
  if (glGetError() != GL_NO_ERROR) {
    gl_drain_errors();
    free(px);
    return 0;
  }
  GLint was_draw = 0, was_read = 0, was_pack = 4;
  glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &was_draw);
  glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &was_read);
  glGetIntegerv(GL_PACK_ALIGNMENT, &was_pack);
  int drawn_ok = 0;
  if (transparent) {
    int prev_over = over_other;
    over_other = 1;
    drawn_ok = draw_kept_read();
    over_other = prev_over;
  } else {
    drawn_ok = draw_kept_read();
  }
  GLenum draw_err = glGetError();
  if (!drawn_ok || draw_err != GL_NO_ERROR) {
    gl_bind_fb(GL_DRAW_FRAMEBUFFER, (GLuint)was_draw);
    gl_bind_fb(GL_READ_FRAMEBUFFER, (GLuint)was_read);
    free(px);
    return 0;
  }
  gl_bind_fb(GL_READ_FRAMEBUFFER, read_fb);
  if (glCheckFramebufferStatus(GL_READ_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
    gl_bind_fb(GL_DRAW_FRAMEBUFFER, (GLuint)was_draw);
    gl_bind_fb(GL_READ_FRAMEBUFFER, (GLuint)was_read);
    free(px);
    return 0;
  }
  glPixelStorei(GL_PACK_ALIGNMENT, 1);
  glReadPixels(0, 0, fb_w, fb_h, GL_RGBA, GL_UNSIGNED_BYTE, px);
  GLenum err = glGetError();
  glPixelStorei(GL_PACK_ALIGNMENT, was_pack);
  gl_bind_fb(GL_DRAW_FRAMEBUFFER, (GLuint)was_draw);
  gl_bind_fb(GL_READ_FRAMEBUFFER, (GLuint)was_read);
  if (err != GL_NO_ERROR) {
    free(px);
    return 0;
  }
  for (int y = 0; y < fb_h; y++) {
    const uint8_t *s = px + row * (size_t)(fb_h - 1 - y);
    uint8_t *d = out + row * (size_t)y;
    for (int x = 0; x < fb_w; x++, s += 4, d += 4) {
      unsigned rr = s[0], gg = s[1], bb = s[2], a = transparent ? s[3] : 255u;
      if (a == 255u) {
        d[0] = (uint8_t)rr;
        d[1] = (uint8_t)gg;
        d[2] = (uint8_t)bb;
        d[3] = 255u;
      } else if (a == 0u) {
        d[0] = d[1] = d[2] = d[3] = 0u;
      } else {
        unsigned half = a >> 1;
        unsigned ur = (rr * 255u + half) / a;
        unsigned ug = (gg * 255u + half) / a;
        unsigned ub = (bb * 255u + half) / a;
        d[0] = (uint8_t)(ur > 255u ? 255u : ur);
        d[1] = (uint8_t)(ug > 255u ? 255u : ug);
        d[2] = (uint8_t)(ub > 255u ? 255u : ub);
        d[3] = (uint8_t)a;
      }
    }
  }
  free(px);
  return 1;
}

// ---------------------------------------------------------------------------
// A video's frame made a picture (linux.h's mb_yuv: the streams' H.264, the players' frames): its planes uploaded as
// the decoder gave them (a byte a texel: Y and I420's U and V as R8, NV12's U and V together as RG8), then drawn into
// the frame's RGBA texture by a shader that works out its colours, as Apple's, Android's and Windows' hosts have the
// GPU do it. Its own program, planes (on units 5-7, past the renderer's) and framebuffer; what it changes of the
// context's state is put back as it was.

static GLuint yuv_prog, yuv_vao, yuv_fb, yuv_planes[3];
static int yuv_plane_w[3], yuv_plane_h[3], yuv_plane_rg[3];
static GLint yuv_u_nv12, yuv_u_m, yuv_u_off;

static const char *YUV_VS =
    "#version 300 es\n"
    "out vec2 uv;\n"
    "void main() {\n"
    "  vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));\n"
    "  uv = p;\n"
    "  gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";
// (the texture's row r is the frame's row r, as the RGBA frames were uploaded: the renderer samples it the same)
static const char *YUV_FS =
    "#version 300 es\n"
    "precision highp float;\n"
    "precision highp int;\n"
    "uniform sampler2D py, pu, pv;\n"
    "uniform int nv12;\n"
    "uniform mat3 m;\n"
    "uniform vec3 off;\n"
    "in vec2 uv;\n"
    "out vec4 o;\n"
    "void main() {\n"
    "  vec2 c = nv12 == 1 ? texture(pu, uv).rg : vec2(texture(pu, uv).r, texture(pv, uv).r);\n"
    "  vec3 rgb = m * (vec3(texture(py, uv).r, c) - off);\n"
    "  o = vec4(clamp(rgb, 0.0, 1.0), 1.0);\n"
    "}\n";

// The frame's colours: rgb = m * (yuv - off), m column by column (as GL takes a mat3), by its matrix and range.
static void yuv_matrix(const mb_yuv *f, float m[9], float off[3]) {
  double kr = 0.299, kb = 0.114;  // BT.601's
  if (f->matrix == 709) kr = 0.2126, kb = 0.0722;
  else if (f->matrix == 2020) kr = 0.2627, kb = 0.0593;
  double kg = 1 - kr - kb;
  double ys = f->full ? 1.0 : 255.0 / 219.0, cs = f->full ? 1.0 : 255.0 / 224.0;
  double rv = (2 - 2 * kr) * cs, bu = (2 - 2 * kb) * cs;
  double gu = -bu * kb / kg, gv = -rv * kr / kg;
  float mm[9] = {(float)ys, (float)ys, (float)ys, 0, (float)gu, (float)bu, (float)rv, (float)gv, 0};
  memcpy(m, mm, sizeof mm);
  off[0] = f->full ? 0.0f : 16.0f / 255.0f;
  off[1] = off[2] = 128.0f / 255.0f;
}

uint8_t *mb_yuv_rgba(const mb_yuv *f) {
  float m[9], off[3];
  yuv_matrix(f, m, off);
  uint8_t *out = malloc((size_t)f->w * f->h * 4);
  if (!out) return NULL;
  for (int y = 0; y < f->h; y++) {
    const uint8_t *py = f->data + f->off[0] + (size_t)y * f->stride[0];
    const uint8_t *pu = f->data + f->off[1] + (size_t)(y / 2) * f->stride[1];
    const uint8_t *pv = f->nv12 ? pu + 1 : f->data + f->off[2] + (size_t)(y / 2) * f->stride[2];
    uint8_t *o = out + (size_t)y * f->w * 4;
    for (int x = 0; x < f->w; x++, o += 4) {
      int ci = f->nv12 ? (x / 2) * 2 : x / 2;
      float v[3] = {py[x] / 255.0f - off[0], pu[ci] / 255.0f - off[1], pv[ci] / 255.0f - off[2]};
      for (int k = 0; k < 3; k++) {
        float c = m[k] * v[0] + m[3 + k] * v[1] + m[6 + k] * v[2];
        o[k] = (uint8_t)lroundf(255.0f * (c < 0 ? 0 : c > 1 ? 1 : c));
      }
      o[3] = 255;
    }
  }
  return out;
}

void mb_yuv_lost(void) {
  yuv_prog = yuv_vao = yuv_fb = 0;
  memset(yuv_planes, 0, sizeof yuv_planes);
  memset(yuv_plane_w, 0, sizeof yuv_plane_w);
}

static GLuint yuv_shader(GLenum kind, const char *src) {
  GLuint s = glCreateShader(kind);
  glShaderSource(s, 1, &src, NULL);
  glCompileShader(s);
  GLint ok = 0;
  glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
  if (!ok) {
    char log[512] = "";
    glGetShaderInfoLog(s, sizeof log, NULL, log);
    LOG("the video frames' shader did not compile: %s", log);
  }
  return s;
}

static int yuv_ready(void) {
  if (yuv_prog) return 1;
  GLuint vs = yuv_shader(GL_VERTEX_SHADER, YUV_VS), fs = yuv_shader(GL_FRAGMENT_SHADER, YUV_FS);
  GLuint p = glCreateProgram();
  glAttachShader(p, vs);
  glAttachShader(p, fs);
  glLinkProgram(p);
  glDeleteShader(vs);
  glDeleteShader(fs);
  GLint ok = 0;
  glGetProgramiv(p, GL_LINK_STATUS, &ok);
  if (!ok) {
    LOG("the video frames' program did not link");
    glDeleteProgram(p);
    return 0;
  }
  yuv_prog = p;
  GLint was = 0;
  glGetIntegerv(GL_CURRENT_PROGRAM, &was);
  glUseProgram(p);
  glUniform1i(glGetUniformLocation(p, "py"), 5);
  glUniform1i(glGetUniformLocation(p, "pu"), 6);
  glUniform1i(glGetUniformLocation(p, "pv"), 7);
  glUseProgram((GLuint)was);
  yuv_u_nv12 = glGetUniformLocation(p, "nv12");
  yuv_u_m = glGetUniformLocation(p, "m");
  yuv_u_off = glGetUniformLocation(p, "off");
  glGenVertexArrays(1, &yuv_vao);
  glGenFramebuffers(1, &yuv_fb);
  glGenTextures(3, yuv_planes);
  return 1;
}

// plane `i` (a byte a texel, two where `rg`: w × h of them, rows `stride` bytes apart) uploaded on unit 5 + i
static void yuv_plane(int i, const uint8_t *px, int w, int h, int stride, int rg) {
  glActiveTexture(GL_TEXTURE5 + i);
  glBindTexture(GL_TEXTURE_2D, yuv_planes[i]);
  glPixelStorei(GL_UNPACK_ROW_LENGTH, stride / (rg ? 2 : 1));
  GLenum fmt = rg ? GL_RG : GL_RED;
  if (yuv_plane_w[i] == w && yuv_plane_h[i] == h && yuv_plane_rg[i] == rg) {
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, fmt, GL_UNSIGNED_BYTE, px);
  } else {
    glTexImage2D(GL_TEXTURE_2D, 0, rg ? GL_RG8 : GL_R8, w, h, 0, fmt, GL_UNSIGNED_BYTE, px);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    yuv_plane_w[i] = w, yuv_plane_h[i] = h, yuv_plane_rg[i] = rg;
  }
}

void mb_yuv_draw(const mb_yuv *f, unsigned *tex, int *tw, int *th) {
  if (!f->data || f->w <= 0 || f->h <= 0 || !yuv_ready()) return;
  // (what the renderer has set, put back after)
  GLint was_fb = 0, was_prog = 0, was_vao = 0, was_unit = 0, was_vp[4];
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &was_fb);
  glGetIntegerv(GL_CURRENT_PROGRAM, &was_prog);
  glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &was_vao);
  glGetIntegerv(GL_ACTIVE_TEXTURE, &was_unit);
  glGetIntegerv(GL_VIEWPORT, was_vp);
  GLboolean was_blend = glIsEnabled(GL_BLEND), was_cut = glIsEnabled(GL_SCISSOR_TEST);
  int cw = (f->w + 1) / 2, ch = (f->h + 1) / 2;
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
  yuv_plane(0, f->data + f->off[0], f->w, f->h, f->stride[0], 0);
  if (f->nv12) {
    yuv_plane(1, f->data + f->off[1], cw, ch, f->stride[1], 1);
  } else {
    yuv_plane(1, f->data + f->off[1], cw, ch, f->stride[1], 0);
    yuv_plane(2, f->data + f->off[2], cw, ch, f->stride[2], 0);
  }
  glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  // its picture: made, or made anew at its size
  glActiveTexture(GL_TEXTURE1);
  GLint was_tex1 = 0;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &was_tex1);
  if (!*tex) {
    glGenTextures(1, tex);
    *tw = *th = 0;
  }
  glBindTexture(GL_TEXTURE_2D, *tex);
  if (*tw != f->w || *th != f->h) {
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, f->w, f->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    *tw = f->w, *th = f->h;
  }
  glBindTexture(GL_TEXTURE_2D, (GLuint)was_tex1);
  glBindFramebuffer(GL_FRAMEBUFFER, yuv_fb);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, *tex, 0);
  glViewport(0, 0, f->w, f->h);
  glDisable(GL_BLEND);
  glDisable(GL_SCISSOR_TEST);
  glUseProgram(yuv_prog);
  float m[9], off[3];
  yuv_matrix(f, m, off);
  glUniform1i(yuv_u_nv12, f->nv12 ? 1 : 0);
  glUniformMatrix3fv(yuv_u_m, 1, GL_FALSE, m);
  glUniform3fv(yuv_u_off, 1, off);
  glBindVertexArray(yuv_vao);
  glDrawArrays(GL_TRIANGLES, 0, 3);
  glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
  glBindVertexArray((GLuint)was_vao);
  glUseProgram((GLuint)was_prog);
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)was_fb);
  glViewport(was_vp[0], was_vp[1], was_vp[2], was_vp[3]);
  if (was_blend) glEnable(GL_BLEND);
  if (was_cut) glEnable(GL_SCISSOR_TEST);
  glActiveTexture((GLenum)was_unit);
}

// ---------------------------------------------------------------------------
// Without a window (an offscreen render): OpenGL ES 3 on EGL's surfaceless platform (Mesa's, its llvmpipe where
// there is no GPU), current on this thread for the whole run, a framebuffer of its own (gles_render.h) the size the
// window would be, the text at the list's scale.

double mb_host_now(void);
void mb_host_present(float *buf, int32_t count, double r, double g, double b);

#ifdef __OHOS__
void mb_render_programs_kept_in(const char *dir) { gl_set_prog_cache_dir(dir); }

// (a window's app alone here: no picture without one)
int mb_render_init_offscreen(double w, double h, double scale) {
  (void)w, (void)h, (void)scale;
  return 0;
}
#else
int mb_render_init_offscreen(double w, double h, double scale) {
  if (!(w > 0.0 && h > 0.0 && scale > 0.0 && isfinite(w) && isfinite(h) && isfinite(scale))) return 0;
  static EGLDisplay off_dpy = EGL_NO_DISPLAY;
  if (off_ctx == EGL_NO_CONTEXT) {
    EGLDisplay d = eglGetPlatformDisplayEXT(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
    if (d == EGL_NO_DISPLAY || !eglInitialize(d, NULL, NULL)) {
      LOG("offscreen render: no EGL display (surfaceless)");
      return 0;
    }
    eglBindAPI(EGL_OPENGL_ES_API);
    static const EGLint want[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_NONE};
    EGLConfig cfg = NULL;
    EGLint n = 0;
    eglChooseConfig(d, want, &cfg, 1, &n);
    static const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 3, EGL_CONTEXT_MINOR_VERSION, 0, EGL_NONE};
    EGLContext ctx = eglCreateContext(d, n > 0 ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
    if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
      LOG("offscreen render: no OpenGL ES 3 context");
      return 0;
    }
    off_dpy = d;
    off_ctx = ctx;
    mb_render_setup();
  } else {
    if (!eglMakeCurrent(off_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, off_ctx)) {
      LOG("offscreen render: failed to make offscreen EGL context current");
      return 0;
    }
  }
  if (!gl_offscreen(w, h, scale)) return 0;
  mb_text_set_scale(scale);
  return 1;
}
#endif

void mb_render_draw_timed(const float *inst, int32_t count, double r, double g, double b, double *out) {
  double t0 = mb_host_now();
  mb_host_present((float *)inst, count, r, g, b);
  glFinish();
  out[0] = mb_host_now() - t0;
  // (the frame's GPU time where its stages are timed, mb_render_gpu_diag_enable: -1 where not)
  out[1] = gl_gpu_stages_take_last_ms();
}

// A benchmark's GPU diagnostics (bench_gpu --replay): the frames' GPU time by stage (gles_render.h gl_gpu_stages_*,
// one frame in `every` timed), surface_part's and lookahead's counts, all put back to none as it begins; taken whole
// with mb_render_gpu_diag_take (gl_bench_diag_take's 32). Off until asked: a window's frames are never timed for it.
static void *diag_gs_proc(const char *name) { return (void *)eglGetProcAddress(name); }

void mb_render_gpu_diag_enable(int32_t every) {
  gl_gpu_stages_enable(every > 0 ? every : 1, diag_gs_proc);
  double dropped[22];
  gl_gpu_stages_take(dropped);
  gl_surface_part_diag_reset();
  int discard[3];
  gl_lookahead_diag_take(discard);
}

int32_t mb_render_gpu_diag_take(double *out, int32_t cap) { return gl_bench_diag_take(out, cap); }

// what was decoded meanwhile made textures (mb_host_present does), then a while for more
void mb_render_spin(double ms) {
  struct timespec t = {(time_t)(ms / 1000), (long)(fmod(ms, 1000) * 1e6)};
  nanosleep(&t, NULL);
}

// ---- the glyph atlases' pages (atlas_pages.h) ----
int mb_atlas_pages_said;
void mb_render_set_atlas_max_pages(int n) { mb_atlas_pages_said = n > 0 ? n : 0; }
int mb_render_atlas_side(int colour) { return gl_atlas_side_for(colour); }

// (as many layers as the context said its arrays take as it was made: gl_setup; no GL asked here, current or not)
int32_t mb_host_atlas_pages_most(int32_t colour) { return gl_atlas_most(colour); }

int32_t mb_host_atlas_pages_now(int32_t colour) { return atlas_told[colour ? 1 : 0]; }

int32_t mb_host_atlas_initial_size(int32_t colour) { return gl_atlas_initial_side(colour); }

// The atlas `colour` made `n` pages for what is put and drawn after this: an op kept in order with the glyphs put
// (atlas_upload, in the context). Given back, done at once where the context can be made current, so the memory goes
// though no frame is drawn after.
int32_t mb_host_atlas_pages(int32_t colour, int32_t n) {
  int c = colour ? 1 : 0;
  if (n == atlas_told[c]) return 1;
  if (n < 1 || n > mb_host_atlas_pages_most(colour)) return 0;
  if (n_puts == cap_puts) {
    cap_puts = cap_puts ? cap_puts * 2 : 256;
    puts_ = realloc(puts_, sizeof *puts_ * (size_t)cap_puts);
  }
  puts_[n_puts++] = (atlas_put){c, 0, 0, 0, 0, NULL, n};
  int fewer = n < atlas_told[c];
  atlas_told[c] = n;
  if (fewer && ready && (eglGetCurrentContext() != EGL_NO_CONTEXT || mb_app_gl_current())) atlas_upload();
  return 1;
}

// How many pages each atlas's texture has (for tests: what the context's ops left).
int32_t mb_render_atlas_pages_held(int32_t colour) { return gl_atlas_have[colour ? 1 : 0]; }

// What a rejected frame would leave for the next partial update (linux_glyph_heal_test).
int mb_linux_test_canvas_state(int *damage, int *shift) {
  *damage = dirty_told || dirty_whole || dirty_n;
  *shift = shift_has;
  return canvas_ok;
}
