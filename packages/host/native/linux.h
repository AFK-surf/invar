// Shared by the Linux host files (scripts/linux.sh): the callbacks into the app, the GLES renderer in the window's
// GtkGLArea (linux_render.c), the glyphs' atlases (linux_text.c) and the images (linux_image.c).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "moonbit.h"

typedef void (*mb_frame_fn)(int32_t, double, double, double, double);
typedef void (*mb_pointer_fn)(int32_t, int32_t, double, double, int32_t);
typedef void (*mb_wheel_fn)(int32_t, double, double, double, double, int32_t);
typedef void (*mb_key_fn)(int32_t, int32_t, int32_t);
typedef void (*mb_text_fn)(int32_t, int32_t, moonbit_string_t, int32_t, int32_t);
typedef void (*mb_back_fn)(int32_t, int32_t, double, double, int32_t);
typedef int32_t (*mb_window_key_fn)(int32_t, int32_t, int32_t);
// Internal modifier bits passed to mb_window_key_fn / mb_key_fn (stripped before app callbacks).
#ifndef MB_KEY_LEFT_OVER
#define MB_KEY_LEFT_OVER (1 << 17)
#endif
#ifndef MB_KEY_REPEAT
#define MB_KEY_REPEAT (1 << 18)
#endif
// A browser's page (view `opener`) asks for a window: `child` the view its popup would be, `json` what is asked
// (@hostapi.browser_popup_ask, which says the answers), UTF-8, good for the call alone
typedef int32_t (*mb_browser_popup_fn)(int32_t opener, int32_t child, const char *json);
typedef int32_t (*mb_pinch_fn)(int32_t, int32_t, double, double, double, int32_t);
typedef void (*mb_outside_fn)(int32_t, int32_t, int32_t);
// the kinds of what the host does for the app, named as packages/ui/src/hostcall.pion's outside_* (this host has no gallery
// or update of its own yet)
enum { MB_OUTSIDE_IMAGE = 1, MB_OUTSIDE_VIEW = 2, MB_OUTSIDE_PICK = 3, MB_OUTSIDE_MARKS = 5, MB_OUTSIDE_GRAB = 6,
       MB_OUTSIDE_UPDATE = 7, MB_OUTSIDE_STREAM = 8, MB_OUTSIDE_CLIP = 9, MB_OUTSIDE_POSTED = 11,
       MB_OUTSIDE_STOOD = 13, MB_OUTSIDE_WINDOW = 17, MB_OUTSIDE_SPACE = 18, MB_OUTSIDE_KEY_UP = 19,
       MB_OUTSIDE_MIC = 20, MB_OUTSIDE_TILT = 21, MB_OUTSIDE_GPU_RESET = 22, MB_OUTSIDE_NOTICE = 24,
       MB_OUTSIDE_MIDI = 25 };

// The windows of one run (linux_app.c: mb_host_windows), the first 0: at most this many open at once
#define MB_WINS 16

typedef struct {
  mb_frame_fn frame;
  mb_pointer_fn pointer;
  mb_wheel_fn wheel;
  mb_key_fn key;
  mb_text_fn text;
} mb_callbacks;

extern mb_callbacks mb_cb;

// ---- the renderer (linux_render.c), in the GtkGLArea's context: only while it renders (a frame) ----
// the context's GL made ready (its programs, atlases); again for a new context, whose textures the images make again
void mb_render_setup(void);
// what the frame is drawn into: the framebuffer bound, pw × ph pixels, w × h points at `scale`
void mb_render_target(int pw, int ph, double w, double h, double scale);
void mb_render_present(const float *inst, int32_t count, double r, double g, double b);
void mb_render_set_fixed_dt(double dt);
void mb_render_adaptive_reset(void);
int mb_render_adaptive_settling(void);
int mb_render_adaptive_step(void);
// The frame each window of the run keeps (its size and scale, its last frame's instances, the canvas it is drawn into
// and what of it differs: linux_app.c's windows, all drawn in the first canvas's context): window `wid`'s put in place
// for what mb_render_* do next; let go of as it closes (the context current)
void mb_render_use(int wid);
void mb_render_forget(int wid);
// What drawing holds beyond its frames given back (no window of the run's on the screen; the context current): glass's
// textures, the read back's framebuffer (gles_render.h). Made again as a frame needs them.
void mb_render_trim(void);
int mb_render_take_gpu_error(void);
int64_t mb_render_solid_step(int64_t until, int64_t now, int flags);
// the frame presented last drawn again and written as a PNG: 1 when written
int mb_render_snapshot(const char *path);
// a glyph's picture put in its atlas (colour: the colour glyphs' RGBA one, else the words' one byte a pixel), uploaded
// before the next frame is drawn
int mb_atlas_put(int colour, int x, int y, int w, int h, const uint8_t *px);
int mb_atlas_can_put(size_t bytes);
int mb_render_atlas_side(int colour);
#define MB_ATLAS 4096
#define MB_ATLAS_COLOR 1024
#define MB_ATLAS_COLOR_U 16384

// ---- images (linux_image.c): decoded off the main thread, their textures made in the GL context ----
// a ready one's texture (0: none, decoding, failed)
unsigned mb_image_tex(int id);
int mb_image_mips(int id);
// the decoded ones' textures made (GL context current), and each decode done told once to f(1, id, state)
void mb_images_upload(void);
void mb_images_wait_decoded(double ms);
void mb_images_tell(mb_outside_fn f);
void mb_marks_tell(mb_outside_fn f);
// a new context: the textures of the old one gone, made again from the pictures kept
void mb_images_lost(void);
// streams (packages/hostapi/src/stream.pion): an instance's image MB_STREAM_TEX + its id is its picture now
#define MB_STREAM_TEX 4194304
#define MB_VIEW_TEX 8388608
#define MB_LAYER_TEX 12582912
int32_t mb_host_layer_supported(void);
int32_t mb_host_layer_render(int32_t id, int32_t pw, int32_t ph, double scale, const float *inst, int32_t count);
void mb_host_layer_destroy(int32_t id);
int32_t mb_host_layer_read_rgba(int32_t id, uint8_t *out, int32_t max_len);
int32_t mb_host_layer_upload_rgba(int32_t id, int32_t pw, int32_t ph, const uint8_t *rgba, int32_t len);
int32_t mb_host_shader_create(int32_t id, const char *msl, const char *glsl, const char *hlsl);
void mb_host_shader_destroy(int32_t id);
int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t pw, int32_t ph,
                           const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                           int32_t flags);
int32_t mb_host_mesh_draw_batch(int32_t target_layer_id, int32_t pw, int32_t ph, int32_t clear,
                                const float *verts, int32_t n_verts,
                                const int32_t *indices, int32_t n_indices,
                                const float *cmds, int32_t n_cmds);
int32_t mb_host_mic_start(int32_t bands);
void mb_host_mic_stop(void);
int32_t mb_host_mic_poll(double *out, int32_t max_len);
int32_t mb_host_mic_read_pcm(uint8_t *out, int32_t max_len);
void mb_mic_tell(mb_outside_fn f);
int32_t mb_host_tilt_start(void);
void mb_host_tilt_stop(void);
int32_t mb_host_tilt_poll(double *out, int32_t max_len);
// MIDI 1.0 input, `sysex: false` (linux_midi.h): inputs is a malloc'd UTF-8 JSON array the caller frees
int32_t mb_host_midi_start(void);
void mb_host_midi_stop(void);
char *mb_host_midi_inputs(void);
int32_t mb_host_start_file_drag(const uint8_t *paths_nul, int32_t paths_len, int32_t count,
                                const uint8_t *icon_png, int32_t icon_len);
// What the app is and where it keeps its data (linux_app.c; the web view's runtime: linux_views.c): strings malloc'd
// UTF-8 the caller frees
char *mb_host_data_root(void);
char *mb_host_preferred_languages(void);
int32_t mb_host_locale_compare(const char *a, int64_t al, const char *b, int64_t bl,
                               const char *locale, int64_t len);
int32_t mb_host_web_view_available(void);
char *mb_host_app_version_string(void);
int32_t mb_host_window_set_exclude_from_capture(int32_t wid, int32_t exclude);
int32_t mb_host_midi_open(const char *id);
void mb_host_midi_close(int32_t handle);
int32_t mb_host_midi_poll(double *out, int32_t max_len);
void mb_midi_tell(mb_outside_fn f);
unsigned mb_stream_tex(int id);
void mb_streams_upload(void);
void mb_streams_lost(void);

// ---- a video's frame as its decoder gave it (the streams', the players'): YUV planes, made a picture on the GPU ----
// NV12 (Y, then U and V interleaved) or I420 (Y, U, V), w × h, each plane at `off` with rows `stride` bytes apart in
// `data` (`size` bytes, the frame's own); its colours by the matrix (601, 709 or 2020) and range (full, else 16-235)
// its caps said
typedef struct {
  int w, h, nv12, matrix, full;
  size_t off[3];
  int stride[3];
  size_t size;
  uint8_t *data;
} mb_yuv;
// (linux_render.c, the GL context current) frame `f` drawn into *tex as its RGBA picture, made or sized anew to the
// frame (*tw × *th): the planes uploaded as they are and their colours worked out by a shader, nothing of it by the CPU
void mb_yuv_draw(const mb_yuv *f, unsigned *tex, int *tw, int *th);
// (linux_render.c) its picture as RGBA on the CPU, w × h (a frame grabbed as a picture: rare, never what is drawn)
uint8_t *mb_yuv_rgba(const mb_yuv *f);
// a new context: the converter's program and planes gone with the old one
void mb_yuv_lost(void);

// ---- the app (linux_app.c) ----
// a frame asked for, from any thread
void mb_app_wake(void);
// a frame asked for by what came from outside the app (a native view's page said something or asks its site, a view
// told ready), on the main thread: built while no window of the run is on the screen too, nothing presented
void mb_app_outside_frame(void);
double mb_app_scale(void);
double mb_now_ms(void);
// the native views' GtkFixed, under the canvas, of the window in place (NULL before the window is made), and of window
// `wid`; the window in place (0 the first)
void *mb_app_under(void);
void *mb_app_under_of(int wid);
int mb_app_wid(void);
// a GdkEvent of a view's, a scroll the app takes (a page that gives it the wheel's upright scroll), as the canvas's own
void mb_app_scroll(void *event);

// ---- the native views (linux_views.c): widgets under the canvas ----
// whether WebKitGTK is loaded (its GL in the process)
int mb_views_webkit(void);
// whether the run's first frame is done (linux_app.c), and the views opened before or during it made once it is done
int mb_app_first_frame_done(void);
void mb_views_after_first_frame(void);
// whether a press at (x, y), points in the canvas, is a view's (the canvas holds none there)
int mb_views_pass_through(double x, double y);
// whether widget `widget` is or lies inside a live Invar-owned WebKitGTK view (kind 2/3/5) in window `wid`
int mb_views_owns_focus(int wid, void *widget);
// window-wide key hook for shortcuts arriving on a focused WebKitGTK view (returns nonzero if consumed)
int32_t mb_host_page_key(int32_t wid, uint32_t keyval, uint32_t keycode, uint32_t state);
int32_t mb_host_page_key_up(int32_t wid, uint32_t keycode, uint32_t state);
// each view placed again on the window's new scale
void mb_views_rescale(void);
// window `wid` closing: its views taken off it (hidden, under none till the app closes them or places them elsewhere)
void mb_views_forget(int wid);
// what was done for the app told: f(MB_OUTSIDE_VIEW or MB_OUTSIDE_GRAB, id, state)
void mb_views_tell(mb_outside_fn f);
// a player's (linux_player.h): whether a view is one, its picture's texture (GL context current; 0 none yet), the
// textures of those closed deleted as a frame begins, a new context's
int mb_view_is_player(int vid);
unsigned mb_player_tex(int vid);
void mb_players_upload(void);
void mb_players_lost(void);

// ---- text (linux_text.c) ----
// drawn at this many pixels per point; a change starts a new atlas; a frame of the window named begins
void mb_text_set_scale(double scale);
// A window's frames as glyphs its queue refused ask a frame for them (put_refused): each window keeps its own, so one
// refused on frame after frame asks once, while another's frames go by with none refused, and one's first refusal is
// asked for though another's is waiting. Named by the host as a window's frame begins, before mb_text_set_scale (and
// NULL after it, where the window may go); a host that names none (one window, film, offscreen) has the text's own.
typedef struct {
  int in_frame;          // glyphs refused in the frame being drawn
  int asked;             // a frame asked for them, and none drawn since with nothing refused
  int woke;              // this frame already requested a replacement
  int upload_lost;       // keep the old window texture until the requested replacement frame
  int unrecovered;       // a retry frame refused again; keep asked until replay or global rearm
  int replaying_backoff; // this frame is replaying after backoff or queue probe fired
  int backoff_ms;        // current retry backoff in ms (500..16000)
  uint64_t retry_at_ms;  // monotonic ms deadline for the next bounded retry
  uint64_t rearm_epoch;  // global_rearm_epoch observed when this cycle started
  size_t retry_bytes;    // largest glyph the CPU queue refused on the retry
} mb_text_refusals;

static inline void mb_text_refusal_clear(mb_text_refusals *r, uint64_t epoch) {
  r->asked = 0;
  r->unrecovered = 0;
  r->replaying_backoff = 0;
  r->backoff_ms = 0;
  r->retry_at_ms = 0;
  r->retry_bytes = 0;
  r->rearm_epoch = epoch;
}

static inline void mb_text_refusal_backoff_arm(mb_text_refusals *r, uint64_t now_ms) {
  if (r->unrecovered && !r->replaying_backoff) return;
  r->unrecovered = 1;
  r->replaying_backoff = 0;
  r->backoff_ms = r->backoff_ms ? (r->backoff_ms < 8000 ? r->backoff_ms * 2 : 16000) : 500;
  r->retry_at_ms = now_ms + (uint64_t)r->backoff_ms;
}

static inline int mb_text_backoff_due(mb_text_refusals *r, uint64_t now_ms) {
  if (!r->asked || !r->unrecovered || !r->retry_at_ms || now_ms < r->retry_at_ms) return 0;
  if (r->retry_bytes && r->retry_bytes != SIZE_MAX && !mb_atlas_can_put(r->retry_bytes)) return 0;
  r->retry_at_ms = 0;
  r->replaying_backoff = 1;
  return 1;
}

// The CPU queue has no context-restored event. After a failed retry, check its capacity on a later
// frame before laying out text. A single copy fitting does not promise the whole frame fits: even
// a successful check may invalidate only once until a clean frame (SIZE_MAX) or bounded backoff.
static inline int mb_text_queue_recovered(mb_text_refusals *r) {
  if (r->in_frame || !r->retry_bytes || r->retry_bytes == SIZE_MAX || !mb_atlas_can_put(r->retry_bytes)) return 0;
  r->retry_bytes = SIZE_MAX;
  r->retry_at_ms = 0;
  r->replaying_backoff = 1;
  return 1;
}

static inline void mb_text_queue_refused(mb_text_refusals *r, int colour, int w, int h) {
  size_t bytes = (size_t)w * h * (colour ? 4 : 1);
  if (r->asked && !r->woke && bytes > r->retry_bytes) r->retry_bytes = bytes;
}

void mb_text_window(mb_text_refusals *r);
void mb_text_atlas_lost(void);
int mb_text_atlas_uploaded(int lost, int lowered);
// the system's font for the app's words (GTK's gtk-font-name family), before the first is shaped
void mb_text_set_family(const char *family);
