// Shared by the macOS and iOS hosts: the callbacks into the app, the Metal
// renderer and the Core Text glyph atlas.
#pragma once
#include <stdint.h>
#include <TargetConditionals.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <CoreVideo/CoreVideo.h>
#import <CoreText/CoreText.h>
#if TARGET_OS_OSX
#import <objc/runtime.h>
#endif
#include "moonbit.h"

// What an app must say why it wants, in its Info.plist, as soon as its code so much as names it (the App Store's
// ITMS-90683): the microphone, the camera, the photo library. On iOS each is built in only for an app that asks for it
// in its own pion.toml, [link.dep.host.ios] cc_flags = ["-DINVAR_IOS_MIC=1"] (docs/upgrade/ios-privacy.md); without it
// what needs it answers as a device that has none does, and the log says why. macOS has them always.
#ifndef INVAR_IOS_MIC
#define INVAR_IOS_MIC TARGET_OS_OSX
#endif
#ifndef INVAR_IOS_CAMERA
#define INVAR_IOS_CAMERA TARGET_OS_OSX
#endif
#ifndef INVAR_IOS_PHOTOS
#define INVAR_IOS_PHOTOS TARGET_OS_OSX
#endif
#if TARGET_OS_IPHONE && INVAR_IOS_PHOTOS
#import <Photos/Photos.h>
// (linked from here, not by pion.toml, which would link it into every app)
__asm__(".linker_option \"-framework\", \"Photos\"");
#endif
#if TARGET_OS_IPHONE
// Something asked for one of the three that is not built in: said in the log the first time, whatever asks for it
// again (ios_app.m; any thread).
void mb_not_built_in(NSString *flag);
#endif
// AVMediaTypeVideo's value, which the players and the film writer say in its place: an app without the camera then names
// nothing of the camera's (scripts/check-ios-host.sh looks)
#define MB_MEDIA_VIDEO @"vide"

#if TARGET_OS_OSX
static id mb_mac_glass_hit_test(id self, SEL _cmd, CGPoint point) {
  (void)self;
  (void)_cmd;
  (void)point;
  return nil;
}

// Runtime NSGlassEffectView subclass (macOS 26+) whose hitTest: returns nil, shared by the
// window backdrop rect (mac_app.m) and system glass native views (apple_views.m).
static inline Class mb_mac_glass_effect_class(void) {
  static Class cls = Nil;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    Class existing = NSClassFromString(@"MBBackdropGlassEffectView");
    if (existing) {
      cls = existing;
      return;
    }
    Class base = NSClassFromString(@"NSGlassEffectView");
    if (!base) return;
    Class sub = objc_allocateClassPair(base, "MBBackdropGlassEffectView", 0);
    if (!sub) {
      cls = NSClassFromString(@"MBBackdropGlassEffectView") ?: base;
      return;
    }
    Class nsViewCls = NSClassFromString(@"NSView");
    Method m = nsViewCls ? class_getInstanceMethod(nsViewCls, @selector(hitTest:)) : NULL;
    const char *types = m ? method_getTypeEncoding(m) : "@@:{CGPoint=dd}";
    class_addMethod(sub, @selector(hitTest:), (IMP)mb_mac_glass_hit_test, types);
    objc_registerClassPair(sub);
    cls = sub;
  });
  return cls;
}
#endif

typedef void (*mb_frame_fn)(int32_t, double, double, double, double);
typedef void (*mb_pointer_fn)(int32_t, int32_t, double, double, int32_t);
typedef void (*mb_wheel_fn)(int32_t, double, double, double, double, int32_t);
typedef void (*mb_key_fn)(int32_t, int32_t, int32_t);
typedef void (*mb_text_fn)(int32_t, int32_t, moonbit_string_t, int32_t, int32_t);
typedef void (*mb_outside_fn)(int32_t, int32_t, int32_t);
typedef void (*mb_back_fn)(int32_t, int32_t, double, double, int32_t);
typedef int32_t (*mb_window_key_fn)(int32_t, int32_t, int32_t);
// Internal modifier bits passed to mb_window_key_fn / mb_key_fn (stripped before app callbacks).
#ifndef MB_KEY_OFFERED
#define MB_KEY_OFFERED (1 << 16)
#endif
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

typedef struct {
  mb_frame_fn frame;
  mb_pointer_fn pointer;
  mb_wheel_fn wheel;
  mb_key_fn key;
  mb_text_fn text;
} mb_callbacks;

extern mb_callbacks mb_cb;

// the windows of one run (mac_app.m): at most this many, the first 0 (fits 2 bits/window in uint64_t)
#define MB_WINS 32

// renderer (apple_render.m)
void mb_render_init(CAMetalLayer *layer);
// what is a window's own of drawing (its layer, its size, its last frame, its canvas) put in place for window `wid`,
// and let go of as it closes
void mb_render_use(int wid);
void mb_render_forget(int wid);
void mb_render_set_clear(int wid, int on);
// whether window `wid` is drawn on transparent ground (mb_render_set_clear)
int mb_render_clear_of(int wid);
int mb_render_set_window_screen_p3(int wid, int screen_p3);
void mb_render_set_offscreen_gamut(int32_t mode);
int32_t mb_render_color_gamut_requested(void);
int32_t mb_host_set_color_gamut(int32_t code);
int32_t mb_host_surface_gamut(void);
id<MTLDevice> mb_render_device(void);
void mb_render_set_size(double w, double h, double scale);
void mb_render_present(const float *inst, int32_t count, double r, double g, double b);
#if TARGET_OS_IOS
// The frames a slide drawn alone (@hostapi.self_drive, groups.h's mb_drive): a header's path kept, the frame handed
// over and till when (whether it draws them), ended, whether on, how many drawn, and the one at `at` drawn (whether)
void mb_render_drive_way(int32_t id, const double *way, int32_t n);
int mb_render_drive_start(double until, const float *inst, int32_t n);
void mb_render_drive_stop(void);
int mb_render_drive_on(void);
int64_t mb_render_drive_frames(void);
int mb_render_drive_present(double at, double r, double g, double b);
// (a test's: told each frame drawn alone, its moment and its instances before they are drawn out; none, NULL)
extern void (*mb_render_drive_seen)(double at, const float *inst, int32_t n);
#endif
// The same, the frame told presented (mb_render_set_presented_hook: `receipt`, on the main thread, once it has a
// drawable, not degraded, its command buffers completed, its window not let go of meanwhile) and never let go of as the
// one shown; receipt 0: none, as mb_render_present
typedef void (*mb_render_presented_fn)(int wid, uint64_t receipt);
void mb_render_set_presented_hook(mb_render_presented_fn fn);
// A window's frame asked again after a failed one (gpu_schedule_retry's, as it comes due): told `wid`, on the main
// thread, in place of mb_host_gpu_failed (every window's)
void mb_render_set_retry_hook(void (*fn)(int wid));
int mb_render_present_receipt(const float *inst, int32_t count, double r, double g, double b, uint64_t receipt);
// A host-owned layer (a spinner, or the window's backdrop material) changed inside the current frame transaction,
// even if the Metal pixels stayed the same.
int mb_render_present_frame(const float *inst, int32_t count, double r, double g, double b, uint64_t receipt,
                            int spin_changed);
// Marks the active window's retained canvas/damage dirty without submitting to `present_q` (used when a hidden,
// miniaturized, or occluded window skips presenting so the next visible frame redraws whole without blocking `present_q`).
void mb_render_skip_hidden(void);
// adaptive liquid glass temporal smoothing: fixed dt (> 0 for deterministic film/tests, 0 for wall clock),
// reset slots (instant snap on next frame), query settling state, and lightweight idle step without layout
void mb_render_set_fixed_dt(double dt);
void mb_render_adaptive_reset(void);
int mb_render_adaptive_settling(void);
int mb_render_adaptive_settling_of(int wid);
int mb_render_adaptive_step(int wid);
// Whether window `wid`'s presenting is busy: a frame the app built handed over and not yet drawn (a settle step's
// frame never counts), or the presenting queue waiting on a drawable for it. A frame built now would only take the
// place of the one waiting (mac_app.m's tick builds none then: closed-loop presenting). 0 for a window out of range.
int mb_render_present_busy_of(int wid);
// How the next frame is made, for what the screen does with it (present_settle.h): the display link's frame (s), the
// display's top rate (Hz), whether it follows a frame that asked for it, paced on purpose, a timer standing in for the
// link; and the run's windows and screens.
void mb_render_frame_motion(int wid, double period_s, double top_hz, int follows, int paced, int fallback);
// The display link's target (s) window `wid`'s next frame is made for: told only under INVAR_MAC_FRAME_TRACE=1.
void mb_render_frame_target(int wid, double target_s);
void mb_render_said_windows(int windows, int screens);
// what drawing holds (the spare drawables, the glass's levels) given back, the frame shown kept (the window not in front)
void mb_render_trim(void);
// the same for the window drawn now alone (mb_render_use), what windows share kept: one window hidden, others shown
void mb_render_trim_window(void);
// iOS background/foreground lifecycle: release offscreen glass/canvas caches and block background drawable commits while
// preserving CAMetalLayer's last valid full-size drawable for the App Switcher, then force a fresh whole frame on resume
void mb_render_background(void);
void mb_render_foreground(void);
// Whether the app is quitting (main thread; the app's: mac_app.m, ios_app.m): no layer is told as lost any more.
int mb_host_quitting(void);
void mb_render_memory_warning(void);
// 1 while Metal is recovering from recent command-buffer errors or repeated OOM/drawable starvation (forces frame-1
// solid-glass keep-alive via mb_host_thermal_throttled() and clears automatically on clean Metal completion).
int mb_render_gpu_unhealthy(void);
uint64_t mb_host_gpu_total_us(void);
// Held picked files (Picked.held, > 16 MiB): chunked read, streaming SHA-256, and release/cleanup.
int mb_host_picked_read(int32_t file, int64_t start, int64_t end, uint8_t **out, size_t *out_len);
int mb_host_picked_hash(int32_t file, char out_hex[65]);
void mb_host_picked_release(int32_t file);
// renders the last presented frame again into memory and writes a PNG
int mb_render_snapshot(const char *path);
// window `wid`'s last frame as a PNG, whichever window is being drawn now
int mb_render_snap_win(int wid, const char *path);
// bands above and under the app's view (points) filled with `ground` (0xRRGGBB) in what snapshots write: a phone's
// system bars round a scripted run's window (mac_app.m INVAR_SAFE)
void mb_render_set_bands(double top, double bottom, uint32_t ground);
// The glyphs' atlases, square, what goes where in them the app's (hostapi's atlas.pion): the words' (a byte a texel, how
// much of it the glyph covers: drawn in the text's colour; as many bytes as one RGBA atlas half as wide) and colour
// glyphs' (RGBA: an emoji's own). A colour glyph's place across is MB_ATLAS_COLOR_U past its place in its atlas (what
// the app says of it, @hostapi.colour_atlas_u): the shader takes the atlas by it.
#define MB_ATLAS_SIDE 4096
#define MB_ATLAS_COLOR_SIDE 1024
#define MB_ATLAS_COLOR_U 16384
int mb_atlas_upload(int color, int x, int y, int w, int h, const void *px);
void mb_render_atlas_reset(void);

// images (apple_image.m): the texture of a decoded image, nil if not ready
id<MTLTexture> mb_image_texture(int iid);
// streams (apple_stream.m): what stream sid is drawn with now, nil before a frame shows; an instance's image
// MB_STREAM_TEX + sid is it (packages/hostapi/src/stream.pion)
#define MB_STREAM_TEX 4194304
id<MTLTexture> mb_stream_texture(int sid);
// frames an app's own native code makes, shown on stream sid (main thread; win_stream.cpp's): the stream's own BGRA
// texture of w x h (an id<MTLTexture>, not retained for the caller; NULL: none) to draw or copy a frame into, and the
// word that one is in it; or a frame handed over whole as a BGRA, Metal-compatible pixel buffer (retained here; 1 shown)
void *mb_stream_external_bgra(int32_t sid, int32_t w, int32_t h);
void mb_stream_external_wake(int32_t sid, double ts, int32_t w, int32_t h);
int32_t mb_stream_external_pixels(int32_t sid, CVPixelBufferRef px, double ts);
// the frame stream sid shows, whole, read back as top-down BGRA sRGB on a background queue for an app's own native code
// (NULL: not read); 1 asked, 0 none shown
typedef void (*mb_stream_grabbed_fn)(void *arg, const unsigned char *rows, int w, int h, int pitch, double ts);
int mb_stream_grab(int sid, mb_stream_grabbed_fn done, void *arg);
// offscreen physical-pixel tile layers (apple_render.m): an instance's image MB_LAYER_TEX + id is layer `id`
#define MB_LAYER_TEX 12582912
#define MB_LAYER_DEPTH_TEX 16777216
#define MB_GPU3D_TEX_BASE 20971520
int32_t mb_host_layer_supported(void);
int32_t mb_host_layer_render(int32_t layer_id, int32_t phys_w, int32_t phys_h, double scale, const float *inst, int32_t count);
void mb_host_layer_destroy(int32_t layer_id);
int32_t mb_host_layer_read_rgba(int32_t layer_id, uint8_t *out, int32_t max_len);
int32_t mb_host_layer_upload_rgba(int32_t layer_id, int32_t phys_w, int32_t phys_h, const uint8_t *rgba, int32_t len);
// Internal BGRA8 texture upload & single-consumer layer-destroy hook for host display backdrop capture (apple_render.m).
int32_t mb_render_layer_upload_bgra(int32_t layer_id, int32_t phys_w, int32_t phys_h, const uint8_t *bgra, int32_t row_bytes);
#if TARGET_OS_OSX
BOOL mb_render_capture_surface(int32_t layer, IOSurfaceRef surface, int w, int h, BOOL mips, void (^done)(BOOL));
#endif
void mb_render_set_layer_destroy_hook(void (*fn)(int32_t));
int32_t mb_host_shader_create(int32_t shader_id, const char *msl, const char *glsl, const char *hlsl);
void mb_host_shader_destroy(int32_t shader_id);
int32_t mb_host_shader_run(int32_t shader_id, int32_t target_layer_id, int32_t phys_w, int32_t phys_h,
                           const double *uniforms, int32_t n_uniforms, const int32_t *tex_ids, int32_t n_tex,
                           int32_t flags);
int32_t mb_host_mesh_draw_batch(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t clear,
                                const float *verts, int32_t n_verts,
                                const int32_t *indices, int32_t n_indices,
                                const float *cmds, int32_t n_cmds);
int32_t mb_host_gpu3d_set_api(const void *api_ptr);
int32_t mb_host_gpu3d_caps(void);
int32_t mb_host_gpu3d_backend_name(char *buf, int32_t cap);
int32_t mb_host_gpu3d_buffer_create(int32_t id, int32_t usage, const uint8_t *data, int64_t len);
int32_t mb_host_gpu3d_buffer_update(int32_t id, int64_t offset, const uint8_t *data, int64_t len);
void mb_host_gpu3d_buffer_destroy(int32_t id);
int32_t mb_host_gpu3d_texture_create(int32_t id, int32_t w, int32_t h, int32_t fmt, int32_t mipmaps,
                                     const uint8_t *data, int64_t len);
void mb_host_gpu3d_texture_destroy(int32_t id);
int32_t mb_host_gpu3d_sampler_create(int32_t id, int32_t wrap_s, int32_t wrap_t, int32_t mag_f, int32_t min_f,
                                     int32_t cmp_f);
void mb_host_gpu3d_sampler_destroy(int32_t id);
int32_t mb_host_gpu3d_pipeline_create(int32_t id, const uint8_t *desc, int64_t len);
int32_t mb_host_gpu3d_pipelines_create(const int32_t *ids, int32_t count, const uint8_t *descs_frame,
                                       int64_t frame_len);
// The same, compiled off the calling thread where the host can: `mb_host_gpu3d_pipeline_status` then says when it can be
// drawn with (1), is still being compiled (0), or failed (-1), and a frame of every window comes as that changes.
int32_t mb_host_gpu3d_pipeline_start(int32_t id, const uint8_t *desc, int64_t len);
int32_t mb_host_gpu3d_pipelines_start(const int32_t *ids, int32_t count, const uint8_t *descs_frame,
                                      int64_t frame_len);
int32_t mb_host_gpu3d_pipeline_status(int32_t id);
void mb_host_gpu3d_pipeline_destroy(int32_t id);
int32_t mb_host_gpu3d_pass_run(int32_t target_layer_id, int32_t phys_w, int32_t phys_h, int32_t target_flags,
                               const uint8_t *pass_bytes, int64_t pass_len);
void mb_host_gpu3d_reset(void);
int32_t mb_host_gpu3d_last_error(void);
int32_t mb_host_gpu3d_take_failures(int32_t *out_pairs, int32_t max_pairs);
uint64_t mb_host_gpu3d_rt_mem_bytes(void);
void mb_host_gpu3d_live_counts(int32_t *out5);
void mb_host_gpu3d_set_timing(int32_t on);
void mb_host_gpu3d_last_timing(double *out2);
int32_t mb_host_mic_start(int32_t bands);
void mb_host_mic_stop(void);
int32_t mb_host_mic_poll(double *out, int32_t max_len);
int32_t mb_host_mic_read_pcm(uint8_t *out, int32_t max_len);
int32_t mb_host_tilt_start(void);
void mb_host_tilt_stop(void);
int32_t mb_host_tilt_poll(double *out, int32_t max_len);
// MIDI 1.0 input, `sysex: false` (apple_midi.h): inputs is a malloc'd UTF-8 JSON array the caller frees
int32_t mb_host_midi_start(void);
void mb_host_midi_stop(void);
char *mb_host_midi_inputs(void);
int32_t mb_host_midi_open(const char *id);
void mb_host_midi_close(int32_t handle);
int32_t mb_host_midi_poll(double *out, int32_t max_len);
int32_t mb_host_start_file_drag(const uint8_t *paths_nul, int32_t paths_len, int32_t count,
                                const uint8_t *icon_png, int32_t icon_len);
// What the app is and where it keeps its data (apple_app_info.h): strings malloc'd UTF-8 the caller frees
char *mb_host_data_root(void);
char *mb_host_preferred_languages(void);
int32_t mb_host_locale_compare(const char *a, int64_t al, const char *b, int64_t bl,
                               const char *locale, int64_t len);
int32_t mb_host_web_view_available(void);
char *mb_host_app_version_string(void);
int32_t mb_host_window_set_exclude_from_capture(int32_t wid, int32_t exclude);
// the layer stream sid's frames are put on as they are shown as well (their IOSurfaces, the contents of a native view's
// of kind 4, apple_views.m), nil none: what it shows now on it at once
void mb_stream_attach_layer(int sid, CALayer *layer);
// that layer placed anew (its view's rect: apple_views.m): what is over it on it (its pointer, the video layer of an
// app's own pictures) put where it goes
void mb_stream_layout(int sid, double w, double h);
// the frame stream sid shows, as it is seen, in sRGB's colours (an HDR one's brought down), the caller's to release;
// NULL none
CGImageRef mb_stream_copy_image(int sid);
// a stream's records from another thread, an app's engine's (its shell reads a remote screen itself): record `kind` of
// route `route` (2 a video frame, `key`, `ts`, its access unit; 6 a sound packet; 1 and 5 their configs, which stop the
// route's frames or sound being taken until the app has taken them), the `seq`th of all said; 1 when it was taken (fed
// to the stream the app routed it to, @hostapi.stream_direct: decoded, shown or played and acknowledged here), 0 when
// it is the app's to take. Any thread, a route's in order.
int mb_stream_route_take(uint64_t route, int kind, int key, uint64_t seq, uint64_t ts, const uint8_t *bytes, size_t len);
// how a frame taken so is acknowledged to its sender (`ack(route, ts)`, on the main thread), handed over by the engine
void mb_stream_route_acks(int (*ack)(double route, double ts));
// same as mb_stream_route_acks, also reporting `wait_us` microseconds spent in the client jitter buffer
void mb_stream_route_acks_wait(int (*ack)(double route, double ts, uint32_t wait_us));

// text (apple_text.m)
// drawn at this many pixels a point; a change draws every glyph again; a frame of the window named begins
void mb_text_set_scale(double scale);
// A window's frames as glyphs its queue refused ask a frame for them (put_refused): each window keeps its own, so one
// refused on frame after frame asks once, while another's frames go by with none refused, and one's first refusal is
// asked for though another's is waiting. Named by the host as a window's frame begins, before mb_text_set_scale (and
// NULL after it, where the window may go); a host that names none (one window, film, offscreen) has the text's own.
typedef struct {
  int in_frame;  // glyphs refused in the frame being drawn
  int asked;     // a frame asked for them, and none drawn since with nothing refused
} mb_text_refusals;
void mb_text_window(mb_text_refusals *r);
// flush remaining subpixel phases of glyphs rasterized on the frames' thread during this frame as one batch
void mb_text_flush_ahead(void);
// no window shown: the glyphs' keys and tables given back, the atlas generation moved on
void mb_text_trim(void);
CTFontRef mb_platform_font(double size, int weight, int mono); // per platform, retained
moonbit_string_t mb_string_from_ns(NSString *s);
NSString *mb_ns_from_string(moonbit_string_t s);

// shared helpers (per platform)
double mb_now_ms(void);

// Effective display max refresh rate (Hz): Apple ProMotion displays lock to 60 Hz in Low Power Mode
// while NSScreen/UIScreen.maximumFramesPerSecond continues reporting 120.
static inline NSInteger mb_apple_effective_max_hz(NSInteger screen_max_hz, int low_power) {
  if (screen_max_hz <= 0) return 0;
  if (low_power && screen_max_hz > 60) return 60;
  return screen_max_hz;
}

// What the host did for the app is done (host_native.pion's set_outside; its kinds named as packages/ui/src/hostcall.pion's
// outside_*): an image or a PDF's page decoded (id: the image), a native view ready (a page loaded and its picture
// taken, a video's first frame), what the pickers gave, marks drawn, a video's frame grabbed (id: its view); state 1
// done, -1 failed, 0 (a view) waiting on the app now (bytes a player reads, a site's answer): the host's work for it
// stops until the app answers. On the main thread, between frames (per platform).
enum {
  MB_OUTSIDE_IMAGE = 1,
  MB_OUTSIDE_VIEW = 2,
  MB_OUTSIDE_PICK = 3,
  MB_OUTSIDE_GALLERY = 4, // id 0: the library changed; other ids: completed reads
  MB_OUTSIDE_MARKS = 5,
  MB_OUTSIDE_GRAB = 6,
  MB_OUTSIDE_UPDATE = 7,
  MB_OUTSIDE_CLIP = 9,
  MB_OUTSIDE_POSTED = 11,
  MB_OUTSIDE_STREAMED = 12,
  MB_OUTSIDE_STOOD = 13,
  MB_OUTSIDE_PERF = 14,
  MB_OUTSIDE_OP = 15,
  // a window of the run beside the first closed by the person (id: its id; mac_app.m's win_closed)
  MB_OUTSIDE_WINDOW = 17,
  MB_OUTSIDE_SPACE = 18,
  MB_OUTSIDE_KEY_UP = 19,
  MB_OUTSIDE_MIC = 20,
  MB_OUTSIDE_TILT = 21,
  MB_OUTSIDE_NOTICE = 24,
  MB_OUTSIDE_MIDI = 25,
  MB_OUTSIDE_CLIP_WRITE = 26,
  // a write of layer id the renderer took failed on the GPU after (@hostapi.outside_layer_lost)
  MB_OUTSIDE_LAYER_LOST = 27,
  // window id's widgets asked for between frames, by what waits for the answer: told now (mb_host_a11y_tree), before
  // it returns, or not at all
  MB_OUTSIDE_A11Y = 29,
};
void mb_host_outside(int32_t kind, int32_t id, int32_t state);
// A frame asked for by what came from outside the app (a native view's page said something or asks its site, a
// microphone's or MIDI's input), on the main thread: the Mac builds it while no window is on the screen too, its frame
// not presented (mac_app.m's away_frame), as Windows does; iOS asks it as any frame (ios_app.m).
void mb_host_outside_frame(void);
// the same, by a native view in window `wid` (-1 in none): an embedded surface's page is that surface's to take, no
// other's
void mb_host_outside_frame_in(int32_t wid);

// whether a native view's picture for snapshots is being taken (apple_views.m): a snapshot waits for it
int mb_views_snapping(void);
// every loaded page's picture taken anew, before a snapshot (apple_views.m)
void mb_views_snap_all(void);

// native views (apple_views.m), kept under the canvas's view and seen through
// its holes (kind 9 instances)
// the first window's (wid 0) view they go in, made once, as big as the canvas's view and placed just under it (flipped
// on macOS: coordinates from the top left, as the app's); put in place only while no window's is
id mb_views_root(CGRect frame);
// window `wid`'s of the run (0 the first's: mb_views_root), made the first time; the window drawn or handing input now
// its views put in and found in (mac_app.m's win_use); window `wid`'s let go of as it closes
id mb_views_root_of(int wid, CGRect frame);
void mb_views_use(int wid);
void mb_views_forget(int wid);
// whether the pointer at (x, y) (the app's points) goes to a web view under
// the canvas (the canvas's view lets it through)
int mb_views_pass_through(double x, double y);
#if TARGET_OS_OSX
// whether (x, y) lies inside any attached, shown page view in the current window (covered or not)
int mb_views_point_in_page(double x, double y);
// whether tracking area `ta` belongs to a page WKWebView in the current window
int mb_views_page_tracking(id ta);
// whether NSView `view` is inside an attached, shown page view in the current window
int mb_views_owns_view(id view);
// a person's own mouse button or key pressed down in window `wid` (its NSEvent, as the window is sent it): noted on the
// page it reaches, told with what that page says next (`said`'s `input_age_ms`)
void mb_views_note_input(int wid, id event);
// update which page view holds hover at (x, y) in the current window, sending mouseExited to any other
void mb_views_sync_hover(double x, double y, id event);
// clear hover on all attached page views in the current window (e.g. pointer left window)
void mb_views_clear_hover(id event);
// notify the host app that native views changed layout/covers/visibility in window `wid`, so canvas hover
// can be reconciled asynchronously outside frame callbacks
void mb_app_sync_canvas_hover(int wid);
// whether window `wid` is visible (not miniaturized or ordered out): a page in one that is not is hovered no more and
// takes no focus (its sound goes on: sync_page_media)
void mb_views_set_window_visible(int wid, int visible);
// whether the application itself is hidden (⌘H): the same of every page
void mb_views_set_app_hidden(int hidden);
#endif
// who takes a finger (or the wheel) at (x, y) over a page under the canvas: "all", "through", "pinch" or "vertical"
// (ui's NativeView::touch), its slop in points; NULL where there is no page
const char *mb_views_touch_at(double x, double y, double *slop);
// how many views are open, in whatever window
int mb_views_count(void);
// what the views in window `wid` said that the app has not taken: more than one frame takes, a frame more (mac_app.m)
int mb_views_said_count(int32_t wid);
// the current content of the views that are seen in window `wid`, and of no other window's, drawn into ctx (a bitmap of
// the canvas's size in pixels, scale pixels per point), for a snapshot of that window
void mb_views_draw_under(CGContextRef ctx, double scale, int wid);
// whether a view was put elsewhere on the screen of the window in place (mb_views_use; moved, shown, hidden, closed,
// gone to or from it) since this was last asked for that window: the frame presented now shows its hole there, so it
// is presented in the same Core Animation transaction (apple_render.m)
int mb_views_take_moved(void);
// the image of a native view's hole (kind 9: this + the view's id; packages/hostapi/src/host.pion view_tex_base)
#define MB_VIEW_TEX 8388608
// The frosts of glass over native views (apple_render.m glass_through), as the frame of the window in place
// (mb_views_use) is presented: n of them, each MB_FROST_N numbers (what of it shows x0 y0 x1 y1, its rect x y w h, its
// corners (top left, then round it), its blur, saturation, opacity, and the view over which it goes: the last whose
// hole was painted before it), that window's others gone, other windows' left as they are. Whether it can (else glass
// over a view frosts it as before: none of the view).
#define MB_FROSTS 16
#define MB_FROST_N 16
int mb_views_frost(int n, const double *frosts);
