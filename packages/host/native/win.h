// Shared by the Windows host files: the callbacks into MoonBit, the
// Direct3D 11 renderer and the DirectWrite glyph atlas.
#pragma once
#include <stdint.h>
#include <wchar.h>
#ifndef MB_NO_MOONBIT_H
#include "moonbit.h"
#else
// standalone compilation without MoonBit runtime header
typedef const uint16_t *moonbit_string_t;
typedef uint8_t *moonbit_bytes_t;
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*mb_frame_fn)(double, double, double, double);
typedef void (*mb_pointer_fn)(int32_t, double, double, int32_t);
typedef void (*mb_wheel_fn)(double, double, double, double, int32_t);
typedef void (*mb_key_fn)(int32_t, int32_t);
typedef void (*mb_text_fn)(int32_t, moonbit_string_t, int32_t, int32_t);
typedef void (*mb_outside_fn)(int32_t, int32_t, int32_t);
// the kinds of what the host does for the app, named as packages/ui/src/hostcall.pion's outside_* (this host has no gallery,
// marks or update of its own yet)
enum {
  MB_OUTSIDE_IMAGE = 1,
  MB_OUTSIDE_VIEW = 2,
  MB_OUTSIDE_PICK = 3,
  MB_OUTSIDE_GRAB = 6,
  MB_OUTSIDE_CLIP = 9,
  MB_OUTSIDE_POSTED = 11,
  MB_OUTSIDE_STREAMED = 12,
  MB_OUTSIDE_STOOD = 13,
  MB_OUTSIDE_PERF = 14,
  MB_OUTSIDE_OP = 15,
  MB_OUTSIDE_WINDOW = 17,
  MB_OUTSIDE_SPACE = 18,
  MB_OUTSIDE_KEY_UP = 19,
  MB_OUTSIDE_MIC = 20,
  MB_OUTSIDE_TILT = 21,
  MB_OUTSIDE_NOTICE = 24,
  MB_OUTSIDE_MIDI = 25,
};

// The windows of one run (win_app.c: mb_host_windows), the first 0: at most this many open at once
#define MB_WINS 32

typedef struct {
  mb_frame_fn frame;
  mb_pointer_fn pointer;
  mb_wheel_fn wheel;
  mb_key_fn key;
  mb_text_fn text;
} mb_callbacks;

extern mb_callbacks mb_cb;
int32_t mb_host_window_key(int32_t code, int32_t mods);
int32_t mb_host_mods_held(void);
int32_t mb_host_non_mod_keys_held(void);
int32_t mb_host_non_mod_key_down_seq(void);

// renderer (win_render.cpp)
int mb_render_init(void *hwnd);
// Embedded host mode (win_app.c): host-owned Win32 message loop + child HWNDs (no mb_host_run)
void mb_embed_start(mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key, mb_text_fn text);
int32_t mb_embed_attach(void *parent_hwnd, int32_t clear_bg);
void mb_embed_detach(int32_t wid);
void *mb_embed_view(int32_t wid);
void *mb_embed_container(int32_t wid);
void mb_embed_tick(void);
void mb_embed_set_host_pump(int active);
// Headless DXGI shared-texture embed mode (zero child HWND, zero-copy into host compositor):
// Called on the UI thread after Invar finishes copying a frame into a KeyedMutex-synchronized
// DXGI_FORMAT_B8G8R8A8_UNORM shared NT handle (`AcquireSync(0)` / `ReleaseSync(0)`).
// Handle ownership: `nt_handle` is BORROWED from Invar for the lifetime of `(wid, slot_idx, gen)`
// (closed by Invar on slot reallocation, `mb_embed_detach`, or D3D11 device loss). Hosts that
// import asynchronously or across processes (e.g. Chromium GPU process) must duplicate the handle
// synchronously inside this callback and close their own duplicate independently.
// Thread safety: `mb_embed_release_texture_slot` may be called from any thread (UI-thread calls
// execute synchronously; off-thread calls enqueue into a fixed-capacity SRWLOCK ring buffer
// drained on the UI thread, avoiding heap allocations or PostMessage drops). Returns 1 if
// processed/enqueued, 0 if the off-thread queue is temporarily full and the caller should retry.
// Every delivery receives a process-monotonic `(gen, frame_serial)` pair validated together with
// `(wid, slot_idx)` across same-size reuse, resizes, device loss, and surface detach/reattach;
// stale or duplicate releases are ignored.
typedef void (*mb_embed_tex_ready_fn)(int32_t wid,
                                      int32_t slot_idx,
                                      void *nt_handle,
                                      uint64_t gen,
                                      int32_t pw,
                                      int32_t ph,
                                      uint64_t frame_serial);
int32_t mb_embed_attach_texture(int32_t pw, int32_t ph, double scale, int32_t clear_bg);
void mb_embed_resize_texture(int32_t wid, int32_t pw, int32_t ph, double scale);
void mb_embed_set_texture_visible(int32_t wid, int32_t visible);
void mb_embed_set_texture_ready_callback(mb_embed_tex_ready_fn fn);
int32_t mb_embed_release_texture_slot(int32_t wid, int32_t slot_idx, uint64_t gen, uint64_t frame_serial);
// Host input injection for headless texture-backed embedded surfaces (logical points / DIPs).
// `sel_start` and `sel_len` follow editor UTF-16 offset + length semantics.
void mb_embed_inject_pointer(int32_t wid, int32_t kind, double x, double y, int32_t button);
void mb_embed_inject_wheel(int32_t wid, double x, double y, double dx, double dy, int32_t mods);
void mb_embed_inject_key(int32_t wid, int32_t code, int32_t mods, int32_t is_up);
void mb_embed_inject_text(int32_t wid,
                          int32_t kind,
                          const uint16_t *utf16,
                          int32_t len,
                          int32_t sel_start,
                          int32_t sel_len);
void mb_embed_inject_focus(int32_t wid, int32_t focused);
int32_t mb_embed_get_ime_state(int32_t wid,
                               int32_t *out_active,
                               double *out_x,
                               double *out_y,
                               double *out_w,
                               double *out_h);
int32_t mb_embed_get_cursor(int32_t wid);
// Renderer-level headless DXGI shared-texture API (win_render.cpp)
int mb_render_open_texture(int wid, int pw, int ph, int clear_bg);
int mb_render_set_texture_ready_callback(mb_embed_tex_ready_fn fn);
int mb_render_release_texture_slot(int wid, int slot_idx, uint64_t gen, uint64_t frame_serial);
// Each window of the run its own swap chain, composition target and canvas (the device, its pipelines, the atlas and the
// composition's device are all the windows'): window `wid`'s made for its HWND (1 made), put in place for the frames
// drawn in it (mb_render_use: what mb_render_* do is of the window in place), let go of as it closes
int mb_render_open(int wid, void *hwnd);
int mb_render_open_ex(int wid, void *hwnd, int clear_bg);
void mb_render_use(int wid);
void mb_render_forget(int wid);
// what drawing holds beyond its frames given back (a window minimized, hidden, or display/session suspended), made again as it draws
void mb_render_trim(void);
void mb_render_trim_window(void *hiding_hwnd);
void mb_render_trim_all(void);
// 1 while rendering on emergency WARP software fallback or in active TDR backoff (forces solid-glass keep-alive)
int mb_render_is_software_fallback(void);
// invalidates cached display refresh period and prompts hardware GPU recovery probe if currently on WARP fallback
void mb_render_display_changed(void);
// transparent ground for a borderless/composed child window (no redirection bitmap); 0 opaque (default)
void mb_render_set_clear(int wid, int on);
// 1 when window `wid` presents via DirectComposition (swap chain above GDI redirection surface), 0 on HWND swap-chain fallback
int mb_render_composed(int wid);
// whether the last encoded frame missed an image texture still decoding, and a GPU event-query wait before reveal
int mb_render_pictures_missing(void);
void mb_render_finish(void);
// snapshot of a specific window `wid` as PNG (1 on success)
int mb_render_snap_win(int wid, const wchar_t *path);
// Internal BGRA8 texture upload & single-consumer layer-destroy hook for host display backdrop capture (win_render.cpp).
int32_t mb_render_layer_upload_bgra(int32_t id, int32_t pw, int32_t ph, const uint8_t *bgra, int32_t row_bytes);
void mb_render_set_layer_destroy_hook(void (*fn)(int32_t));
// optional startup knobs (call before mb_render_init, or set MBUI_ATLAS_SIZE / MBUI_NO_VIDEO)
void mb_render_set_atlas_size(int size);
void mb_render_set_video_support(int on);
// Prefer a specific DXGI adapter by LUID for D3D11 device/pipeline initialization, TDR rebuilds, and WARP hardware
// recovery probes (call before mb_embed_start() / mb_render_init(); pass (0, 0) to clear and use the system default
// adapter). Selection order is preferred hardware -> default hardware (pAdapter=NULL) -> WARP. In embed host mode
// (hwnd == NULL), DirectComposition is optional: missing DComp or a later per-HWND mb_render_open_ex() surface
// failure does not tear down or migrate an already-established shared D3D11 device (hosts read the active adapter
// LUID via mb_render_device_acquire() to decide surface-side policy).
void mb_render_set_preferred_adapter_luid(uint32_t low_part, int32_t high_part);
// the wait for the compositor (as many of its beats as mb_frame_beats says) once a round of the windows' frames is
// presented, not after each window's: two windows drawing on did not halve their rate
void mb_render_pace(void);
// Whether window `wid` has as many frames in flight as it may (win_flight.h): its next frame not built yet, the loop
// coming back a beat on (win_app.c draw_frame).
int mb_render_flight_full(int wid);
// Frames presented, Presents refused, fences let go of at their limit since last asked; frames in flight now.
void mb_render_flight_counts(int *presented, int *refused, int *released, int *in_flight);
void mb_render_flight_counts_win(int wid, int *presented, int *refused, int *in_flight, int *reads, double *read_min,
                                 double *read_max, int *held_ad);
// How long till the earliest fence in flight is past its limit (ms; -1 none), and every window's fences asked.
double mb_render_flight_limit_in_ms(void);
void mb_render_flight_ask_all(void);
// what closed windows drew with, kept till each one's own fence maps, let go of then (never waiting, no limit)
void mb_render_reap(void);
// whether any closed window's are kept still (the loop comes back a beat on to let them go)
int mb_render_graves_kept(void);
// how soon they are asked again (ms; -1 none kept): each beat for the first second, then longer, a second at most
double mb_render_graves_ask_in_ms(double beat_ms);
// A present or the compositor's beat that held the window's thread this long (ms) or longer is said on the log, with
// its parts (win_render.cpp mb_render_present_opts, win_app.c frames_paced_with): one that took seconds shows where.
#define MB_WIN_SLOW_SAY_MS 500.0
void mb_render_pace_resize(void);
void mb_render_pace_skipped(void);
void mb_render_set_sizing(int on);
// Embedded host mode (win_app.c -> win_render.cpp): non-blocking Present (sync_interval=0, single attempt)
// so host UI message loops are never stalled inside DXGI Present retries.
void mb_render_set_embed_mode(int on);
// Scoped frame request for a single window slot (win_app.c).
void mb_host_request_frame_win(int wid);
// Window `wid` alone asked to draw `ms` from now (its own pace, as frames_paced's): a strict surface's next try for its
// composed chain (win_render.cpp win_chain_try), the other windows not woken.
void mb_host_wake_window_after(int wid, double ms);
// Every strict surface waiting for its composed chain tries at once (a display changed, a session connected or
// unlocked).
void mb_render_chains_retry_now(void);
// Active live-resize window index (0..MB_WINS-1) set on first WM_SIZE inside WM_ENTERSIZEMOVE..WM_EXITSIZEMOVE,
// or -1 when not resizing (pure window moves keep -1 so glass slot caches remain active).
void mb_render_set_resizing(int wid);
void mb_render_set_window_resizing(int wid, int on);
// Cumulative DXGI ResizeBuffers calls and last present duration (ms, recorded while resizing) for diagnostics.
uint32_t mb_render_resize_buffers_count(void);
double mb_render_last_present_ms(void);
// pw, ph: the client area in pixels; w, h: the same in points
void mb_render_set_size(int pw, int ph, double w, double h, double scale);
// Syncs an opted-in opaque-fallback child HWND (own_hwnd) to target_hwnd's client size on WM_SIZE.
void mb_render_sync_own_hwnd(int wid, int pw, int ph);
// 1 when presented (0: nothing drawn, no swap chain, or identical flip+DComp frame skipped)
int mb_render_present(const float *inst, int32_t count, double r, double g, double b);
int mb_render_present_opts(const float *inst, int32_t count, double r, double g, double b, int must_present);
void mb_render_adaptive_reset(void);
int mb_render_adaptive_settling(int wid);
int mb_render_adaptive_step(int wid);
int mb_render_last_presented(int wid);
int mb_frame_beats(void);
// renders the last presented frame again into a texture and writes a PNG
int mb_render_snapshot(const wchar_t *path);
// renders the last presented frame again and reads the rectangle x, y, w × h of its pixels (from its top left) into
// `out`: RGBA, premultiplied, rows from the top (host_native.pion drawn_pixels); 1 when read
int32_t mb_render_drawn_pixels(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t out);
// draws instances never presented (a shot's) as a frame is, but `scale` pixels a point into a picture of their own
// w × h, and reads its pixels as mb_render_drawn_pixels does the frame's; 1 when read
int32_t mb_render_pixels_of(const float *inst, int32_t count, double r, double g, double b, double scale, int32_t w,
                            int32_t h, moonbit_bytes_t out);
// what the screen shows of the window's client area, as a PNG
int mb_screen_snapshot(void *hwnd, const wchar_t *path);
void mb_atlas_upload(int x, int y, int w, int h, const void *rgba);
// text tuning on (1) or off (0): polarity-aware text gamma at every scale, kind 7 too (win_text.cpp
// mb_host_set_win_text_tuning); the next frame drawn whole
void mb_render_set_win_text_tuning(int on);
// multi-page glyph atlas bounds check and device-lost notification
// whether x, y, w × h lies in one page of the atlas (y: page * mb_atlas_size + where on it)
int mb_atlas_fits(int x, int y, int w, int h);
// what the atlas held is gone: its generation moves on (win_text.cpp)
void mb_atlas_lost(void);
extern int mb_atlas_size;
void *mb_render_device(void);  // ID3D11Device *
void *mb_render_device_acquire(uint64_t *gen_out);  // AddRef'd ID3D11Device * safe for worker threads
void *mb_render_device_and_context_acquire(void **ctx_out, uint64_t *gen_out);  // AddRef'd device + context pair
uint64_t mb_render_device_gen(void);  // monotonic generation bumped on every D3D11 device rebuild
void *mb_render_context(void);  // ID3D11DeviceContext *, the UI thread's
// the composition (IDCompositionDevice *) and the visual the native views go in, under the canvas
// (IDCompositionVisual *); NULL where the canvas is the window's own swap chain (no native views)
void *mb_render_dcomp(void);
void *mb_render_views_visual(void);
// window `wid`'s (NULL: none, or no composition)
void *mb_render_views_visual_of(int wid);
void mb_render_commit(void);  // the composition's changes shown
// the composition's changes shown with the next frame presented (just after its Present): a view moved as the hole
// the canvas paints for it moves, not a frame before it
void mb_render_commit_with_frame(void);
// the composition's changes shown now, unless a frame presented next is to show the views' (then with it): a stream's
// layer changed between frames (win_stream.cpp)
void mb_render_commit_soon(void);
void mb_render_stream_presented(int sid);

// images (win_image.cpp): the ID3D11ShaderResourceView * of a ready one
void *mb_image_srv(int id);
uint64_t mb_image_generation(void);
uint64_t mb_image_free_generation(void);
void mb_image_device_lost(void);
void mb_image_device_restored(void);
void mb_stream_device_lost(void);
void mb_stream_device_restored(void);
void mb_views_device_lost(void);
void mb_views_device_restored(void);
// a bitmap the clipboard holds (CF_DIB) as a PNG's bytes (malloc'd): 1 when made (win_image.cpp)
int mb_png_of_dib(const void *dib, size_t n, unsigned char **png, size_t *len);
// a PNG's bytes as a bitmap the clipboard takes (CF_DIB), in memory SetClipboardData takes: NULL where it cannot be
// read (win_image.cpp)
HGLOBAL mb_dib_of_png(const void *png, size_t n);
// any WIC-decodable image's bytes (JPEG, WebP, GIF, BMP, PNG, ...) turned upright by EXIF orientation as clipboard
// blobs: an exact-size "PNG" buffer (*out_png) and a bottom-up CF_DIB (*out_dib), each in GMEM_MOVEABLE memory; 1
// when at least one is made (win_image.cpp)
int mb_clipboard_image_prepare(const void *data, size_t n, HGLOBAL *out_png, HGLOBAL *out_dib);
// streams (win_stream.cpp): what stream id is drawn with now (ID3D11ShaderResourceView *), NULL before a frame shows;
// an instance's image MB_STREAM_TEX + id is it (packages/hostapi/src/stream.pion)
#define MB_STREAM_TEX 4194304
#define MB_VIEW_TEX 8388608
// offscreen retained layer textures
#define MB_LAYER_TEX 12582912
int32_t mb_host_layer_supported(void);
int32_t mb_host_layer_render(int32_t id, int32_t pw, int32_t ph, double scale, const float *inst, int32_t count);
void mb_host_layer_destroy(int32_t id);
int32_t mb_host_layer_read_rgba(int32_t id, uint8_t *out, int32_t max_len);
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
// MIDI 1.0 input, `sysex: false` (win_midi.h): inputs is a malloc'd UTF-8 JSON array the caller frees
int32_t mb_host_midi_start(void);
void mb_host_midi_stop(void);
char *mb_host_midi_inputs(void);
int32_t mb_host_midi_open(const char *id);
void mb_host_midi_close(int32_t handle);
int32_t mb_host_midi_poll(double *out, int32_t max_len);
void mb_midi_tell(mb_outside_fn f);
void *mb_stream_srv(int id);
uint64_t mb_stream_frame_seq(int id);
void *mb_stream_external_bgra(int32_t id, int32_t w, int32_t h);
void mb_stream_external_wake(int32_t id, double ts, int32_t w, int32_t h);
void mb_stream_set_backdrop_only(int32_t id, int32_t on);
int32_t mb_stream_is_backdrop_only(int32_t id);
// the frame stream id shows, whole, read back for an app's own native code (win_stream.cpp): `done` is handed its
// BGRA rows on a thread of its own (NULL: not read), let go as it returns; 1 asked, 0 none shown
typedef void (*mb_stream_grabbed_fn)(void *arg, const unsigned char *rows, int w, int h, int pitch, double ts);
int mb_stream_grab(int id, mb_stream_grabbed_fn done, void *arg);
// the images decoded (or failed) since the last call, each told once to f(1, id, state) on the calling thread (the
// UI thread, between frames: host_native.pion's set_outside); freed ones are not told
void mb_images_tell(mb_outside_fn f);

// app (win_app.c): asks for a frame from any thread
void mb_app_wake(void);
// append one UTF-8 line to the app's log file (win_logs.h: log-*.log)
void mb_win_log_utf8(const char *text, size_t n);
// what the host did for the app (`kind`, as hostcall.pion's outside_*, for `id`) done on another thread: the app told
// on the window's thread, between frames (win_app.c's WM_MB_TOLD)
void mb_app_told(int kind, int id);
// stream id, shown by its system video layer, said something (win_stream.cpp), from any thread: the app told between
// frames (MB_OUTSIDE_STREAMED: ui's streams_said), a frame asked for only where what it said changes what is drawn
void mb_app_streamed(int id);
// fn(arg) run on the window's thread between frames, from any thread (a stream's routed frame shown: win_stream.cpp);
// returns 1 when posted, 0 on failure
int mb_app_call(void (*fn)(void *), void *arg);
// the app's identity and its name ("" none: win_life.h), and the window's message that a notification was tapped
// (win_notify.cpp: the window brought back)
const wchar_t *mb_win_app_id(void);
const wchar_t *mb_win_app_name(void);
// a name of the program's environment as the process's says it, else as the program's own (win_life.h): NULL none
const wchar_t *mb_win_env(const wchar_t *name);
// the folder the app's data is kept in (win_life.h data_root, data_root.h: "" none), MBUI_DATA_DIR's alone ("" where
// the program says none that can be used: asks nothing of the shell), and this program's tag (its path's: "" none)
const wchar_t *mb_win_data_root(void);
const wchar_t *mb_win_data_said(void);
const wchar_t *mb_win_program_tag(void);
#define WM_MB_TAPPED (0x8000 + 4)  /* WM_APP + 4 */
// notifications (win_notify.cpp): worker startup/refresh, and a scripted run's tap (1) or look (0) at the one whose
// words hold `text`: 1 found
void mb_win_notify_start(void);
void mb_win_notify_refresh(void);
int32_t mb_notice_drive(int32_t tap, const wchar_t *text);
// whether someone stands for this run (win_app.c looked_at_run: scripted, driven…): a notification's words on the log
int mb_win_looked_at_run(void);
// background shell launch queue (win_notify.cpp, unrelated to notifications: lives there to reuse the existing
// Windows C++17 translation unit without changing build scripts): opens URLs and reveals files on a dedicated STA thread
int32_t mb_win_launch_url(const wchar_t *url);
int32_t mb_win_reveal_file(const wchar_t *path);
// the number on a window's taskbar button (win_notify.cpp: its overlay; 0 none), ready on TaskbarButtonCreated,
// rescaled on WM_DPICHANGED, and forgotten on window close
void mb_win_badge(void *hwnd, int n);
void mb_win_badge_ready(void *hwnd, int n);
void mb_win_badge_dpi(void *hwnd, int n, unsigned dpi);
void mb_win_badge_closed(void *hwnd);
// the run's first window (HWND: its life, its notifications), and the scale (pixels per point) of the window in place
void *mb_app_hwnd(void);
int mb_app_first_frame_begun(void);  // the run's first frame begun (a native view opened before it made after it)
void mb_views_after_first_frame(void);
double mb_app_scale(void);
double mb_app_scale_for(int wid);
// the window of the run in place now (0 the first: drawn, or handing input), its HWND; window `wid`'s HWND (NULL:
// not open)
int mb_app_wid(void);
void *mb_app_hwnd_now(void);
void *mb_app_hwnd_of(int wid);
// borderless transparent child-window helpers (consumed by the next win_open) and app-managed cloak/reveal
void mb_app_next_clear(void);
void mb_app_next_clear_ex(int clear, int no_activate);
void mb_app_window_keep_cloaked(int wid, int on);
void mb_app_reveal_after_frame(int wid);
void mb_app_cancel_reveal(int wid);

// native views (win_views.cpp): web pages in WebView2 under the canvas, seen through its holes (kind 9)
int mb_views_count(void);
int mb_views_stream_of(int vid);
// window `wid` closing: its views taken off it (each hidden, held by the first window till the app closes it)
void mb_views_forget(int wid);
// window `wid` shown/hidden or minimized/restored: its views hidden and suspended while away
void mb_views_window_visible(int wid, int visible);
int mb_views_pass_through(double x, double y);
// a mouse message (WM_*) handed to the web view under it: 1 when it took it
int mb_views_input(unsigned msg, uintptr_t wp, intptr_t lp);
// window capture lost externally (WM_CAPTURECHANGED): clear any native view drag capture
void mb_views_capture_lost(void);
// notify the host app that native views changed layout/covers/visibility in window `wid`, so canvas hover
// can be reconciled asynchronously outside frame callbacks
void mb_app_sync_canvas_hover(int wid);
// UI Automation (win_a11y.cpp): WM_GETOBJECT's ask for the window's widgets answered (1, its answer in *r)
#include "win_a11y_embed.h"
int mb_a11y_object(void *hwnd, uintptr_t wp, intptr_t lp, intptr_t *r);
void mb_a11y_forget(int wid);
void *mb_views_cursor(double x, double y);  // HCURSOR of the page under (x, y), or NULL
void mb_views_rescale(void);
// what the app awaits of them told as it came, each to f(2, id, state) (host_native.pion's set_outside; NULL: dropped),
// on the UI thread between frames
void mb_views_tell(mb_outside_fn f);
// whether a page has said something new the app has not taken (its words, a site's request: taken as a frame begins),
// or there is something to tell of a view (mb_views_tell): come from outside, a frame built for it while the window is
// away (win_app.c's draw_frame), as for what was posted; asked once a frame, as it begins
int mb_views_waiting(void);
int mb_views_busy(void);       // one still opening, or its picture being taken
void mb_views_snap_all(void);  // pictures taken anew before a snapshot
// their pictures into w × h premultiplied BGRA (zeroed), for a snapshot
void mb_views_draw_under(uint8_t *out, int w, int h, double scale);
// streams' system video layers (win_stream.cpp): whether there are any here (a composition, the GPU's video side);
// stream sid's put in a view's (kind 4: win_views.cpp) content visual (IDCompositionVisual *; NULL, taken off it as the
// view closes), and that visual placed w × h device pixels at `scale` pixels a point (the views' commit, with the
// frame's, shows it)
int mb_stream_layers_here(void);
void mb_stream_attach(int sid, void *content);
void mb_stream_placed(int sid, double w, double h, double scale);
void mb_stream_route_acks(int (*ack)(double route, double ts));
void mb_stream_route_acks_wait(int (*ack)(double route, double ts, uint32_t wait_us));

// text (win_text.cpp)
// rasterize at this many pixels per point; a change starts a new atlas
void mb_text_set_scale(double scale);
// flush deferred foreground subpixel prewarm and exit active-paint mode at frame end
void mb_text_flush_ahead(void);
// side-effect-free read of the current atlas generation (does not sweep glyph keys)
int32_t mb_atlas_gen_now(void);

#ifdef __cplusplus
}
#endif
