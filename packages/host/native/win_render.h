// Renderer-only declarations for packages/host/native/win_render.cpp.
// Split from win.h so renderer API changes only rebuild renderer consumers
// (win_render.cpp, win_app.c, win_render_test.cpp, win_vbuf_test.cpp) instead of
// fanning out into unrelated Windows host/test translation units.
#pragma once
#include "win.h"

#ifdef __cplusplus
extern "C" {
#endif

// renderer lifecycle, surfaces, and swap chains (win_render.cpp)
int mb_render_init(void *hwnd);
// Each window of the run its own swap chain, composition target and canvas (the device, its pipelines, the atlas and the
// composition's device are all the windows'): window `wid`'s made for its HWND (1 made), put in place for the frames
// drawn in it (mb_render_use: what mb_render_* do is of the window in place), let go of as it closes
int mb_render_open(int wid, void *hwnd);
// clear_bg: 0 = opaque HWND fallback allowed; 1 = strict transparent (overridable by INVAR_ALLOW_OPAQUE_CLEAR=1);
// 2 = transparent with opaque fallback + retry; 3 = strict transparent, never accepts HWND fallback (even with INVAR_ALLOW_OPAQUE_CLEAR=1).
int mb_render_open_ex(int wid, void *hwnd, int clear_bg);
void mb_render_use(int wid);
void mb_render_forget(int wid);
// what drawing holds beyond its frames given back (a window minimized, hidden, or display/session suspended), made again as it draws
// (each: the windows whose frames it made void, their swap chains set to 16x16 (ResizeBuffers' result aside), one bit a
// window, `1u << wid`)
#define MB_RENDER_TRIMMED_ALL (0xFFFFFFFFu >> (32 - MB_WINS))
uint32_t mb_render_trim(void);
uint32_t mb_render_trim_window(void *hiding_hwnd);
uint32_t mb_render_trim_all(void);
// 1 while rendering on emergency WARP software fallback or in active TDR backoff (forces solid-glass keep-alive)
int mb_render_is_software_fallback(void);
// invalidates cached display refresh period and prompts hardware GPU recovery probe if currently on WARP fallback
void mb_render_display_changed(void);
// transparent ground for a borderless/composed child window (no redirection bitmap); 0 opaque (default)
void mb_render_set_clear(int wid, int on);
// window `wid` kept warm while hidden or minimized (1; 0 default, a window opened afresh): mb_render_trim and
// mb_render_trim_window pass it by (its canvas, vertex buffer and swap chain kept, never in their result), while
// mb_render_trim_all (display off, locked, suspended) still takes them
void mb_render_set_keep_warm(int wid, int on);
// The whole composed visual tree, in physical pixels. Zero removes its clip.
void mb_render_set_corner_radius(int wid, float radius_px);
// Notify the host after recovery or a switch between composed and opaque chains.
void mb_render_set_panel_changed(int wid, void (*fn)(int wid));
// whether the last encoded frame missed an image texture still decoding, and a GPU event-query wait before reveal
int mb_render_pictures_missing(void);
void mb_render_finish(void);
// The device's work submitted so far waited for, `ms` at most (below 0: a second or so, as mb_render_finish): 1 done.
int mb_render_finish_within(double ms);
// Whether what window `wid`'s last frame drew is done on the device, never waited for.
int mb_render_drawn_through(int wid);
// What the first draw of a device makes and compiles, made ahead of it, once a device: nothing presented nor waited for.
void mb_render_draw_ahead(void);
// snapshot of a specific window `wid` as PNG (1 on success)
int mb_render_snap_win(int wid, const wchar_t *path);
// Internal BGRA8 texture upload & single-consumer layer-destroy hook for host display backdrop capture (win_render.cpp).
int32_t mb_render_layer_upload_bgra(int32_t id, int32_t pw, int32_t ph, const uint8_t *bgra, int32_t row_bytes);
// A borrowed RGBA16F view on the renderer device. Consumed on the render thread.
int mb_render_capture_frame(int layer, int w, int h, int mipmaps, double gain, void *view);
void mb_render_set_capture_device_hook(void (*fn)(int restored));
void mb_render_set_layer_destroy_hook(void (*fn)(int32_t));
void mb_render_set_gpu_reset_cb(void (*fn)(void));
// optional startup knobs (call before mb_render_warm_start / mb_render_warm_embed_sync / mb_render_init,
// or set INVAR_ATLAS_SIZE / INVAR_NO_VIDEO; frozen once warm-up or renderer init begins)
void mb_render_set_atlas_size(int size);
void mb_render_set_video_support(int on);
// the wait for the compositor (as many of its beats as mb_frame_beats says) once a round of the windows' frames is
// presented, not after each window's: two windows drawing on did not halve their rate
void mb_render_pace(void);
// the frames stopped (the loop waits for what comes): the next is the first again, and waits for the beat after it
void mb_render_pace_stopped(void);
// a window held back till its next frame is due, where the run's windows are on displays of different rates
// (win_render.cpp pace_each_its_own): whether `wid` is; those due at `now_ms` let go of; the first still to come (ms, -1
// none), which the loop wakes for
int mb_render_pace_holds(int wid);
void mb_render_pace_tick(double now_ms);
double mb_render_pace_due_ms(void);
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
// Embedder shared-texture import (win_render.cpp; UI thread only; adds no win_app.c symbol dependency).
typedef mb_outside_fn (*mb_outside_get_fn)(void);
int32_t mb_render_import_offer(uint32_t frame, void *nt_handle);
void mb_render_import_revoke(uint32_t frame);
int32_t mb_render_layer_import(uint32_t frame, int32_t layer_id, int32_t pw, int32_t ph, int32_t mipmaps);
void mb_render_imports_tell(mb_outside_get_fn get_fn);
int mb_render_imports_untold(void);
double mb_render_imports_ask_in_ms(void);
// A present or the compositor's beat that held the window's thread this long (ms) or longer is said on the log, with
// its parts (win_render.cpp mb_render_present_opts, win_app.c frames_paced_with): one that took seconds shows where.
#define MB_WIN_SLOW_SAY_MS 500.0
void mb_render_pace_resize(void);
void mb_render_pace_skipped(void);
void mb_render_set_sizing(int on);
// Embedded host mode (win_app.c -> win_render.cpp): non-blocking Present (sync_interval=0, single attempt)
// so host UI message loops are never stalled inside DXGI Present retries.
void mb_render_set_embed_mode(int on);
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
void mb_render_set_top_offset(int px);
void mb_render_set_size(int pw, int ph, double w, double h, double scale);
// Syncs an opted-in opaque-fallback child HWND (own_hwnd) to target_hwnd's client size on WM_SIZE.
void mb_render_sync_own_hwnd(int wid, int pw, int ph);
// 1 when presented (0: nothing drawn, no swap chain, or identical flip+DComp frame skipped)
int mb_render_present(const float *inst, int32_t count, double r, double g, double b);
int mb_render_present_opts(const float *inst, int32_t count, double r, double g, double b, int must_present);
// The parts of the frame just presented, in ms (out[0] its drawing submitted, out[1] its Present call, out[2] its
// composition committed): 1 where a frame went through them since last asked, each frame's read once; 0 otherwise.
// What the app's journal names a slow present's time by (host_native.pion present).
int32_t mb_host_present_stages(double *out);
// What the frame before said of its parts let go of, for a present begun that never reaches the renderer (the window
// not shown, closing, or its buffer taken by a trim: win_app.c mb_host_present).
void mb_render_clear_present_stages(void);
// Whether window `wid`'s last present was refused for the device or compositor being busy (WAS_STILL_DRAWING, or held
// back by the backoff) with its next try already asked (mb_host_wake_after): 1 so, 0 presented or failed otherwise
// (a submit failing, the device lost). win_app.c: a held window's frame so refused waits for that wake, cloaked, never
// for the compositor's beat at once (win_reveal.h mb_win_on_present_result_ex).
int mb_render_present_backed_off(int wid);
// How long till window `wid`'s present so backed off may be tried again (ms, on the renderer's clock; 0 where it was
// not backed off or its backoff is past): win_app.c holds a held window's frames back meanwhile (win_reveal.h
// mb_win_present_held_back) and wakes no later than it ends.
double mb_render_present_backoff_rem_ms(int wid);
void mb_render_adaptive_reset(void);
int mb_render_adaptive_settling(int wid);
int mb_render_adaptive_step(int wid);
int mb_render_last_presented(int wid);
// Whether window `wid`'s last Present was refused, none of its frames presented since
int mb_render_present_owed(int wid);
// The next frame of the window in place presented even if it is the one shown (not let go as unchanged): for an
// embedded child's receipt (win_app.c mb_embed_request_presented), taken by that frame's present
void mb_render_present_unskipped_next(void);
// Surface `wid`'s last frame taken off its composition visual, committed at once; nothing shown till its next frame is
// presented, which puts the visual's content back in that frame's own commit (win.h mb_embed_clear_visual). 1 when
// cleared, 0 where the surface has no composition visual (not composed, or no swap chain).
int mb_render_clear_visual(int wid);
// Whether window `wid`'s swap chain would be shown, asked of it without presenting (DXGI_PRESENT_TEST): 1 shown, 0
// occluded, -1 no chain to ask or another answer
int mb_render_present_test(int wid);
// the beats a frame of the window in place takes; the period (ms) of the beat its frames go by, asked now, 0 where no one
// says, and where one stands (on mb_now_ms's clock)
int mb_frame_beats(void);
double mb_render_beat_ms(double *vblank_ms);
// renders the last presented frame again and reads the rectangle x, y, w × h of its pixels (from its top left) into
// `out`: RGBA, premultiplied, rows from the top (host_native.pion drawn_pixels); 1 when read
int32_t mb_render_drawn_pixels(int32_t x, int32_t y, int32_t w, int32_t h, moonbit_bytes_t out);
// draws instances never presented (a shot's) as a frame is, but `scale` pixels a point into a picture of their own
// w × h, and reads its pixels as mb_render_drawn_pixels does the frame's; 1 when read
int32_t mb_render_pixels_of(const float *inst, int32_t count, double r, double g, double b, double scale, int32_t w,
                            int32_t h, moonbit_bytes_t out);
// what the screen shows of the window's client area, as a PNG
int mb_screen_snapshot(void *hwnd, const wchar_t *path);

#ifdef __cplusplus
}
#endif
