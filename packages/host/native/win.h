// Shared by the Windows host files: the callbacks into the app, the
// Direct3D 11 renderer and the DirectWrite glyph atlas.
#pragma once
#include <stdint.h>
#include <wchar.h>
#include "embed_flags.h"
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

typedef void (*mb_frame_fn)(int32_t, double, double, double, double);
typedef void (*mb_pointer_fn)(int32_t, int32_t, double, double, int32_t);
typedef void (*mb_wheel_fn)(int32_t, double, double, double, double, int32_t);
typedef void (*mb_key_fn)(int32_t, int32_t, int32_t);
typedef void (*mb_text_fn)(int32_t, int32_t, moonbit_string_t, int32_t, int32_t);
typedef void (*mb_outside_fn)(int32_t, int32_t, int32_t);
typedef void (*mb_back_fn)(int32_t, int32_t, double, double, int32_t);
typedef int32_t (*mb_window_key_fn)(int32_t, int32_t, int32_t);
// A browser's page (view `opener`) asks for a window: `child` the view its popup would be, `json` what is asked
// (@hostapi.browser_popup_ask, which says the answers), UTF-8, good for the call alone
typedef int32_t (*mb_browser_popup_fn)(int32_t opener, int32_t child, const char *json);
typedef int32_t (*mb_pinch_fn)(int32_t, int32_t, double, double, double, int32_t);
// the kinds of what the host does for the app, named as packages/ui/src/hostcall.pion's outside_* (this host has no gallery
// or update of its own yet)
enum {
  MB_OUTSIDE_IMAGE = 1,
  MB_OUTSIDE_VIEW = 2,
  MB_OUTSIDE_PICK = 3,
  MB_OUTSIDE_MARKS = 5,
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
  MB_OUTSIDE_GPU_RESET = 22,
  MB_OUTSIDE_NOTICE = 24,
  MB_OUTSIDE_MIDI = 25,
  MB_OUTSIDE_LAYER_IMPORT = 28,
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
// The app asked about a key of window `wid`'s (@hostapi.set_window_key), that window in place meanwhile: a web view tells
// its keys between frames and input, whichever window is in place. Nonzero where the app took it.
int32_t mb_host_window_key(int32_t wid, int32_t code, int32_t mods);
// Pairs a key taken by mb_host_window_key (for example from a web view accelerator) with its key-up so
// MB_OUTSIDE_KEY_UP fires once whether focus stayed on the page or moved back to the canvas.
void mb_host_window_key_record(int32_t wid, uint16_t vk, int32_t code);
int32_t mb_host_window_key_up(int32_t wid, uint16_t vk, int32_t mods);
// The app asked of a window a browser's page asks for (mb_browser_popup_fn).
int32_t mb_host_browser_popup(int32_t opener, int32_t child, const char *json);
// (with it in `mods`: a key nothing took, asked of last of all, @ui.set_window_key_left_handler)
#define MB_KEY_LEFT_OVER (1 << 17)
// (internal high bit for OS key auto-repeat, stripped before app callbacks)
#define MB_KEY_REPEAT (1 << 18)
int32_t mb_host_mods_held(void);
// Whether key `vk`, down now, types a character with AltGr (win_altgr.h): never a shortcut. `mods`: what is held.
int mb_win_key_types(uint32_t vk, int32_t *mods);
int32_t mb_host_non_mod_keys_held(void);
int32_t mb_host_non_mod_key_down_seq(void);

// Embedded host mode (win_app.c): host-owned Win32 message loop + child HWNDs (no mb_host_run)
void mb_embed_start(mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key, mb_text_fn text);
// mb_embed_attach_ex(parent, clear_bg, 0).
int32_t mb_embed_attach(void *parent_hwnd, int32_t clear_bg);
// An embedded child window with `flags` (embed_flags.h: MB_EMBED_NON_ACTIVATING, MB_EMBED_CLICK_THROUGH; others
// dropped): non-activating, a press neither activates the root window (WM_MOUSEACTIVATE: MA_NOACTIVATE) nor gives the
// child the focus (no SetFocus); click-through, the child's WM_NCHITTEST HTTRANSPARENT, the press the window's under it
// in the same thread (a window of another thread, and a web view's own child window, are not reached through it).
// A surface whose root window is minimized is off the screen as one hidden is: none of its frames is presented (its first
// is built all the same, and what comes from outside for it: DESKTOP.md); what it was asked is drawn once it is back, at the clock's moment then (mb_embed_present_now draws it at once all the same).
int32_t mb_embed_attach_ex(void *parent_hwnd, int32_t clear_bg, int32_t flags);
// Surface `wid`'s flags now (mb_embed_attach_ex's), on the UI thread; nothing for a wid not an embedded surface (a
// texture surface keeps them, its input the host's to inject). Non-activating turned on while the child has the
// focus: given to its root window, the host's to give to what it wants.
void mb_embed_set_flags(int32_t wid, int32_t flags);
void mb_embed_detach(int32_t wid);
void *mb_embed_view(int32_t wid);
void *mb_embed_container(int32_t wid);
// Optional consuming handler for Ctrl shortcuts (excluding AltGr, and excluding field-editing
// shortcuts while an IME text field is active) in embed_mode. Return nonzero to consume the
// key-down event, or 0 to let Win32 DefWindowProc / the embedding host handle it.
// Pass NULL to clear and restore default behavior.
typedef int32_t (*mb_unhandled_key_handler_fn)(int32_t wid, int32_t vk, int32_t mods, void *context);
void mb_embed_set_unhandled_key_handler(mb_unhandled_key_handler_fn fn, void *context);
// Runs what the embedded surfaces owe and draws them. Only on the UI thread that called mb_embed_start.
void mb_embed_tick(void);
// On the UI thread after a tick, across all surfaces. On zero the host can hand the
// clock back with mb_embed_set_host_pump(0); future deadlines keep their own timer.
int mb_embed_needs_frame(void);
void mb_embed_set_host_pump(int active);
// A receipt of an embedded surface's next frame presented (mb_embed_attach's child window; a texture surface's ask
// returns 0), for a host that keeps something of its own over the surface until the surface's content is presented (a
// placeholder, a native control): asked once that content is there, never each frame. mb_embed_request_presented(wid)
// returns a ticket (nonzero, unique in the process; 0: no such surface) and asks a frame; the first frame begun after
// the ask presented as the receipt counts it (its own Present succeeded and was not occluded, the child shown with its
// ancestors and its root window not minimized) tells it once, mb_embed_presented_fn(wid, ticket), on the UI thread,
// from a message or a timer of the embed message window: wherever the thread's loop runs (the host's own, or one the
// host or the system spins inside a call), never inside the app's frame (put off till the outermost one ends), the
// ticket cleared before it is told. It says the present of what the app built was submitted, not that the pixels were
// seen nor that what the frame waits on from outside (a picture still decoding) is in it. A frame carrying a ticket not
// told yet is presented even if it is the one shown. A frame not counted tells nothing; its frame asked again on a
// back-off of its own (250 ms), one unseen drawn again only once it would be seen, and a later frame counted tells it.
// Asked again before it is told, the newer ticket takes its place; mb_embed_cancel_presented(wid, ticket) withdraws it
// (0 is no ticket). The surface detached, or another opened in its slot, its ticket is told never. Nothing asked,
// nothing changes.
typedef void (*mb_embed_presented_fn)(int32_t wid, uint64_t ticket);
void mb_embed_set_presented_callback(mb_embed_presented_fn fn);
uint64_t mb_embed_request_presented(int32_t wid);
void mb_embed_cancel_presented(int32_t wid, uint64_t ticket);
// Makes embedded child surface `wid`, out of sight, ready to be shown: so that what is seen first is its content, not
// the window's own white, a web page's backing or WebView2's default colour for a frame or two. For a surface with a web
// page in it, asked before EVERY show, not only the first: a page out of sight draws nothing, so its frame is gone
// whenever it was hidden. **Where the host shows its whole window (the surface shown with it, told nothing), this is the
// only way**: a surface shown by itself (ShowWindow or SetWindowPos on mb_embed_view's window) at least has its own frame
// drawn as it is shown (below).
//   uint64_t t = mb_embed_prepare_show(wid);   // at once: a ticket (0: no such surface, or no memory)
//   ... the callback's word for t, or the host's own patience (100 to 200 ms) ...
//   ShowWindow(...);
// Nothing is waited for in the call. From then on the surface's pages are told they show and draw, and so does the
// surface, still out of sight. **A page then believes it is seen**: its animations and timers run, visibilitychange
// says "visible", and it may start playing; what it plays is heard. So ask it just before showing, not as a way to keep
// a hidden surface fresh.
// mb_embed_prepared_fn(wid, ticket, how), on the UI thread, from a message or timer of the embed message window, never
// inside a call of the host's nor the app's frame. Each ticket is told exactly one of the first four, whatever happens
// (but where the embedding itself is over: nothing):
//   READY      every page the surface shows has drawn, and the surface's frame of it is in the compositor. Kept so,
//              what changes meanwhile drawn too (another size, another page), until it is shown or withdrawn
//   TIMED_OUT  not so within 2 s (a first page still on its way): put back as it was out of sight
//   CANCELLED  withdrawn by mb_embed_cancel_prepare before READY was told
//   DETACHED   the surface was detached, or its window destroyed, before READY was told; `wid` may be another's by now
// and after READY alone, at most once:
//   LAPSED     neither shown nor withdrawn within 5 s: put back as it was out of sight, to be asked anew
// Asked again before its word is told, the same ticket, told once; after it, a new one (whose word is told again, and
// the old one never lapses). Showing the surface without waiting is always right: it is shown as if this had not been
// asked, and the ticket is still told. Asked of a surface already seen: READY. A page whose process has ended is not
// waited for. mb_embed_cancel_prepare(wid, ticket): as it was out of sight; a ticket not open does nothing.
// (`how`: 1 READY, 2 TIMED_OUT, 3 CANCELLED, 4 DETACHED, 5 LAPSED; embed_prepare.h)
typedef void (*mb_embed_prepared_fn)(int32_t wid, uint64_t ticket, int32_t how);
void mb_embed_set_prepared_callback(mb_embed_prepared_fn fn);
uint64_t mb_embed_prepare_show(int32_t wid);
void mb_embed_cancel_prepare(int32_t wid, uint64_t ticket);
// An embedded child surface shown by itself (its window's WM_SHOWWINDOW, its parents already shown) draws its frame then,
// before Windows shows it, and is held to a point of itself (its window's region, a host's own put back after) for the
// first composition it is in: the show takes that long (its drawing, at most 100 ms for the device to have done it, then
// one composition), and is made whatever comes of it. Some 1 show in 2000 has the window's ground for a composition still.
// Synchronously renders and commits one fresh frame for embedded child surface `wid`
// (including hidden or DWM-cloaked surfaces), flushes GPU work and DWM composition, and
// refreshes host visibility state. Returns 1 when a new frame was synchronously presented,
// 0 otherwise (not in embed mode, renderer not ready, invalid/non-embedded wid, re-entrant
// inside a frame or tick, iconic/zero-sized window, render suspended, or present failed).
int32_t mb_embed_present_now(int32_t wid);
// mb_embed_present_now with flags (0: exactly mb_embed_present_now; embed_flags.h MB_EMBED_PRESENT_*, others ignored).
// Same results. MB_EMBED_PRESENT_NO_DWM_FLUSH: the frame is still drawn, its GPU work finished and its composition
// committed before the call returns, but the call does not then wait for the compositor's next composition (DwmFlush:
// up to a whole refresh period, 4.2 ms at 240 Hz, 16.7 ms at 60 Hz). For a surface about to be shown by the host in
// the same composition its own commit is in. MB_EMBED_PRESENT_SYNC_PARENT: before drawing, the child window set to its
// parent's whole client rect (SetWindowPos at 0,0, its size; no show, hide, activation nor z-order change), hidden or
// not, the parent hidden too; a parent of no size leaves it as it is; a parent whose client rect cannot be read, the
// resize refused, or the surface not at that size after it (or closed by what its WM_SIZE told): 0, nothing drawn. Asked inside another present, a frame or a tick
// (an app's frame calling it), 0, nothing touched.
int32_t mb_embed_present_now_ex(int32_t wid, uint32_t flags);
// Places embedded child surface `wid` at (x, y), `w` x `h`, in its parent window's client coordinates as SetWindowPos
// takes them on the calling thread: in the DPI awareness of the host's thread and process (physical pixels where it is
// per-monitor (v2) DPI aware, as an embedding host should be; scaled by the system otherwise), shown or hidden as it was: never shown, hidden,
// activated nor re-ordered. Hidden, its client rect is the new one at once, so that mb_embed_present_now_ex right
// after draws its first frame at that size before the host shows it. Inside a frame or a present (an app's frame or a
// receipt calling it), the size is set and the WM_SIZE it sends back draws nothing there (the next frame does). 1
// when set; 0 otherwise (not in embed mode, invalid/non-embedded wid (a texture surface's is
// mb_embed_resize_texture), w or h negative, or SetWindowPos failed).
int32_t mb_embed_set_bounds(int32_t wid, int32_t x, int32_t y, int32_t w, int32_t h);
// Cloaks (`cloaked` nonzero) or uncloaks embedded child surface `wid`'s root window (GetAncestor(child, GA_ROOT),
// DWMWA_CLOAK): the window composed by nothing while cloaked, laid out, sized and drawn as when it is seen. For a
// host that shows a window of surfaces only once their first frames are presented, without DWM calls of its own.
// Kept by surface: a root window cloaked for several of its surfaces is uncloaked once none asks it any more, and
// a surface detached (mb_embed_detach) or closed with its window lets go of what it asked, so that Invar never
// leaves a root window cloaked. Uncloaking uncloaks the root it cloaked, wherever the surface is now. An uncloak DWM
// refuses is kept owed and called again: by the same call asked again (which then returns 1 once it succeeds), and at
// every later call of this, detach, tick (mb_embed_tick and the library's own) and a retry timer of its own backing
// off (250 ms to 8 s), until it succeeds or the window is destroyed. Every root window cloaked keeps one of a fixed
// number of entries (32) till it is seen uncloaked, so that none owed is ever lost: a new root asked while all are
// taken is refused. Returns:
//   cloaked = 1: 1 once the surface's root window is cloaked and asked by it (a surface moved from another root
//     window: that one's uncloak, refused, is owed and retried, not this call's failure); 0 otherwise (not in embed
//     mode, invalid/non-embedded wid, no root window apart from the child, every entry taken, or DWM refused the
//     cloak), nothing changed.
//   cloaked = 0: 1 once the root it cloaked is uncloaked, or none needed to be (it asked nothing, or another surface
//     still asks it); 0 otherwise (not in embed mode, invalid/non-embedded wid, or DWM refused the uncloak: owed).
int32_t mb_embed_set_root_cloaked(int32_t wid, int32_t cloaked);
// Registers the top-level window that owns embedded surface `wid` for Windows Graphics Capture
// (`ui::display_capture_stream_start`). Must be called on the UI thread that runs `mb_embed_tick`.
// Only live, in-process, non-child, non-message-only root HWNDs are accepted; pass NULL to clear.
// Changing or clearing the owner ends any running capture stream on `wid` and reports `ok=false`.
// Returns 1 on success, 0 otherwise.
int32_t mb_embed_set_capture_owner(int32_t wid, void *top_level_hwnd);
// Thread-safe one-shot prewarm for the Windows Graphics Capture support check.
// Safe to call from any thread at startup so later UI-thread queries read the cache.
// Embedder obligations: keep this DLL loaded until the call returns, do not call under the
// OS loader lock, and join/finish any in-flight call before explicitly unloading the DLL.
void mb_host_display_capture_stream_prewarm(void);
// Takes embedded child surface `wid`'s last frame off its composition visual (committed at once), so that when the
// surface is shown again nothing of what it showed before is seen: it shows nothing until its next frame is presented,
// which puts the visual's content back in the same commit as that frame (mb_embed_present_now_ex draws one at once).
// For an embedded popup surface hidden now and shown again later with other content. Returns 1 when cleared, 0
// otherwise (not in embed mode, renderer not ready, invalid/non-embedded wid, re-entrant inside a frame or tick,
// render suspended, or a surface not composed through DirectComposition).
int32_t mb_embed_clear_visual(int32_t wid);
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
// Embedder shared-texture import (win_app.c; UI thread that called mb_embed_start; DLL exports).
// Lends a frame from the embedder to Invar for GPU copy via ui::texture_import_to_target.
// `frame`: 1..2^31-1, process-unique (embedder must not reuse frame IDs).
// `nt_handle`: shared NT handle to a single-sample, single-mip, non-array 2D texture in
// DXGI_FORMAT_B8G8R8A8_UNORM with D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX, premultiplied alpha,
// sRGB, top-left origin, on the same adapter as Invar's D3D11 device, openable in Invar's process
// (cross-process embedders must duplicate the handle into Invar's process first).
// The embedder writes the frame while holding the keyed mutex, releases with key 0 and calls
// Flush() before offering, keeps the texture immutable while registered, and does not hold the
// mutex for long periods. Opened and validated on Invar's device before returning; the handle
// remains owned by the embedder and may be closed once this call returns.
// Returns 1 if accepted; 0 if not in embed mode, not on the UI thread, renderer suspended,
// outside listener unset, device unpublished, frame out of range or already registered, table
// full (8 frames), handle cannot be opened, or descriptor does not match.
// Registrations remain valid until revoked, Invar's D3D11 device generation changes (device
// reset clears all registrations; re-offer with new frame IDs after reset), or a keyed-mutex
// error invalidates the entry. If a texture's keyed mutex is observed abandoned (WAIT_ABANDONED)
// or fails ReleaseSync(0) on a healthy device, Invar invalidates the registration and the
// embedder must replace the underlying physical texture before re-offering with a new frame ID.
// Because ui::texture_import_to_target reports rejection as a single boolean, an embedder that
// cannot distinguish the failure cause should revoke the frame, replace the physical texture if
// mutex errors are possible, and re-offer under a fresh frame ID.
int32_t mb_embed_import_offer(uint32_t frame, void *nt_handle);
// Idempotent; removes `frame` from the registration table without affecting already-accepted
// import requests. Allowed on the embed UI thread even when suspended or device unpublished.
void mb_embed_import_revoke(uint32_t frame);
// Host input injection for headless texture-backed embedded surfaces (logical points / DIPs).
// Every mb_embed_inject_* runs the surface's handlers before it returns: call them only on the UI thread that runs
// mb_embed_tick (the one that called mb_embed_start). They take no lock and do not check it.
// `sel_start` and `sel_len` follow editor UTF-16 offset + length semantics.
void mb_embed_inject_pointer(int32_t wid, int32_t kind, double x, double y, int32_t button);
void mb_embed_inject_wheel(int32_t wid, double x, double y, double dx, double dy, int32_t mods);
void mb_embed_inject_key(int32_t wid, int32_t code, int32_t mods, int32_t is_up);
// Forward a focused host's Win32 virtual key and original key-message lParam on its UI thread.
// F10 or Alt without Ctrl selects system-key handling. Forward committed text separately.
// Returns 1 if consumed, or 0 for default window processing or an invalid slot.
int32_t mb_embed_inject_vk(int32_t wid, uint32_t vk, uint32_t lparam, int32_t is_up);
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
// The slot's hostapi IME action (0 default, 3 number, 4 secret, 7 decimal). Invalid or closed slots return 0.
int32_t mb_embed_get_ime_action(int32_t wid);
int32_t mb_embed_get_cursor(int32_t wid);
// Renderer-level headless DXGI shared-texture API (win_render.cpp)
int mb_render_open_texture(int wid, int pw, int ph, int clear_bg);
int mb_render_set_texture_ready_callback(mb_embed_tex_ready_fn fn);
int mb_render_release_texture_slot(int wid, int slot_idx, uint64_t gen, uint64_t frame_serial);
// 1 when window `wid` presents via DirectComposition (swap chain above GDI redirection surface), 0 on HWND swap-chain fallback
int mb_render_composed(int wid);
// Prefer a specific DXGI adapter by LUID for D3D11 device/pipeline initialization, TDR rebuilds, and WARP hardware
// recovery probes (call before mb_embed_start() / mb_render_init(); pass (0, 0) to clear and use the system default
// adapter). Selection order is preferred hardware -> default hardware (pAdapter=NULL) -> WARP. In embed host mode
// (hwnd == NULL), DirectComposition is optional: missing DComp or a later per-HWND mb_render_open_ex() surface
// failure does not tear down or migrate an already-established shared D3D11 device (hosts read the active adapter
// LUID via mb_render_device_acquire() to decide surface-side policy).
void mb_render_set_preferred_adapter_luid(uint32_t low_part, int32_t high_part);
// Start background D3D11 device + pipeline warm-up once the process commits to a GUI run (called from
// mb_host_run after single-instance handover, never from a pre-main .CRT$XCU constructor).
void mb_render_warm_start(void);
// Synchronous embedder-driven D3D11 device + pipeline warm-up for embedded DLL hosts: runs on the
// caller's worker thread and joins the specialized-shader thread before returning so no Invar worker
// thread outlives the call and nothing waits under DllMain's loader lock.
// Embedder obligations:
// - Configure startup knobs (mb_render_set_atlas_size / mb_render_set_video_support) before calling.
// - Call from a background thread (never under the OS loader lock) and keep the DLL loaded until it returns.
// - If the DLL will be explicitly unloaded (FreeLibrary) without calling mb_render_init() or
//   mb_render_init_offscreen(), call mb_render_warm_embed_discard() outside the loader lock before
//   unloading so unconsumed COM references and pipeline resources are released cleanly.
// Safe to race with mb_render_init() / mb_render_init_offscreen() on the UI thread (mb_render_init
// waits for completion and claims the warmed device/pipeline; mb_render_init_offscreen waits for
// completion, discards the warmed device, and creates a WARP device). Returns 1 if a warmed
// device + pipeline was prepared, 0 if skipped (INVAR_NO_WARM=1, already warming/initialized,
// discarded/exiting, or failed).
int mb_render_warm_embed_sync(void);
// Non-blocking thread-safe status of the warm-up state machine:
//   0 = idle, 1 = running, 2 = ready (unconsumed), 3 = consumed by init, 4 = discarded/shutdown, 5 = failed.
// Note: status 4 is also reported while discard is still tearing down; never unload the DLL on
// status == 4 alone—wait for mb_render_warm_embed_discard() and any in-flight sync/wait calls to return.
int mb_render_warm_embed_status(void);
// Blocks the calling thread while warm-up is running (status == 1) or while a concurrent discard is
// still tearing down, and returns the settled status without consuming the warmed device. Safe for
// host worker threads scheduling deferred UI init.
int mb_render_warm_embed_wait(void);
// Cancels/waits for any in-flight embed warm-up and releases any unconsumed warmed device/pipeline
// outside the OS loader lock so an embedded DLL can be unloaded safely when init will not run.
// Safe no-op once mb_render_init() or mb_render_init_offscreen() has claimed the renderer (status == 3).
void mb_render_warm_embed_discard(void);
// Scoped frame request for a single window slot (win_app.c).
void mb_host_request_frame_win(int wid);
// Window `wid` alone asked to draw `ms` from now (its own pace, as frames_paced's): a strict surface's next try for its
// composed chain (win_render.cpp win_chain_try), the other windows not woken.
void mb_host_wake_window_after(int wid, double ms);
// Renderer core bridge shared with win_views/win_image/win_stream/win_text (renderer-only API lives in win_render.h).
// renders the last presented frame again into a texture and writes a PNG
int mb_render_snapshot(const wchar_t *path);
// x, y, w × h (RGBA) put in the atlas (queued for the next draw, or put in at once where the queue has no memory): 1;
// 0, nothing put, where there is no atlas or device (made anew, or not yet), no pixels, or it lies outside the pages
int mb_atlas_upload(int x, int y, int w, int h, const void *rgba);
// text tuning on (1) or off (0): polarity-aware text gamma at every scale, kind 7 too (win_text.cpp
// mb_host_set_win_text_tuning); the next frame drawn whole
void mb_render_set_win_text_tuning(int on);
// multi-page glyph atlas bounds check and device-lost notification
// whether x, y, w × h lies in one page of the atlas (y: page * mb_atlas_size + where on it)
int mb_atlas_fits(int x, int y, int w, int h);
// what the atlas held is gone: its generation moves on (win_text.cpp)
void mb_atlas_lost(void);
// The renderer's own count of atlas losses the text host has not seen (0 where the renderer moves the generation on
// itself through mb_atlas_lost, as win_render.cpp does; a remote producer's iv_host.c counts each surface's epoch
// lost), and what drops what it placed in the atlas as the generation moves on (win_text.cpp
// mb_host_atlas_generation, as apple_text.m's)
int32_t mb_render_atlas_lost_bumps(void);
int32_t mb_render_atlas_rearm_bumps(void);
void mb_render_atlas_reset(void);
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
// Window `wid` is waiting to retry its composed swap chain, possibly drawing opaque meanwhile.
int mb_render_views_retrying(int wid);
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
#define MB_LAYER_DEPTH_TEX 16777216
int32_t mb_host_layer_supported(void);
int32_t mb_host_layer_render(int32_t id, int32_t pw, int32_t ph, double scale, const float *inst, int32_t count);
void mb_host_layer_destroy(int32_t id);
int32_t mb_host_layer_read_rgba(int32_t id, uint8_t *out, int32_t max_len);
int32_t mb_host_layer_upload_rgba(int32_t id, int32_t pw, int32_t ph, const uint8_t *rgba, int32_t len);
int32_t mb_host_layer_import_supported(void);
int32_t mb_host_layer_import(int32_t frame, int32_t layer_id, int32_t pw, int32_t ph, int32_t mipmaps);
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
int32_t mb_host_start_file_drag(const uint8_t *paths_nul, int32_t paths_len, int32_t count,
                                const uint8_t *icon_png, int32_t icon_len);
// What the app is and where it keeps its data (win_app.c; the web view's runtime: win_views.cpp): strings malloc'd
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
void mb_marks_tell(mb_outside_fn f);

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
// the folder the app's data is kept in (win_life.h data_root, data_root.h: "" none), INVAR_DATA_DIR's alone ("" where
// the program says none that can be used: asks nothing of the shell), and this program's tag (its path's: "" none)
const wchar_t *mb_win_data_root(void);
const wchar_t *mb_win_data_said(void);
int mb_win_data_dir_only(void);
const wchar_t *mb_win_program_tag(void);
#define WM_MB_TAPPED (0x8000 + 4)  /* WM_APP + 4 */
// win_app.c: take responsibility for fronting a window during WM_MB_TAPPED.
int mb_win_notice_claim(void);
// notifications (win_notify.cpp): worker startup/refresh, and a scripted run's tap (1) or look (0) at the one whose
// words hold `text`: 1 found
void mb_win_notify_start(void);
void mb_win_notify_refresh(void);
// MSIX packaged-app login auto-launch (Windows.ApplicationModel.StartupTask, win_notify.cpp).
int32_t mb_win_has_package_identity(void);
int32_t mb_win_startup_task_get(const wchar_t *task_id);
int32_t mb_win_startup_task_set(const wchar_t *task_id, int32_t enabled);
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
int mb_app_top_inset_px(int wid);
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
// window `wid`, out of sight, made ready to be shown (mb_embed_prepare_show): its web views told they show and drawing
// as if it were seen, until told not to (`on` 0)
void mb_views_prepare(int wid, int on);
// 1 once each web view that window shows has drawn a frame of its page since mb_views_prepare (or since it went to
// another); asked again and again, what is still to be asked of a page asked by it. One whose web view or page is gone
// is waited for no more.
int mb_views_prepared(int wid);
// (win_app.c) a page mb_views_prepared waits for has drawn: to be asked again
void mb_app_prepared_look(void);
int mb_views_pass_through(double x, double y);
// whether `hwnd` belongs to a live Invar-owned web view (kind 2/3/5) currently holding focus in window `wid`
int mb_web_owns_focus(int wid, void *hwnd);
// a mouse message (WM_*) handed to the web view under it: 1 when it took it
int mb_views_input(unsigned msg, uintptr_t wp, intptr_t lp);
// the canvas of the window in place pressed at (x, y) and given the keys: a browser's focus still queued let go of
void mb_views_canvas_pressed(double x, double y);
// window capture lost externally (WM_CAPTURECHANGED): clear any native view drag capture
void mb_views_capture_lost(void);
// window `wid`'s web views given up the pointer (an embedded surface turned click-through): the hovered one and the one
// a button went down on told it left, the capture let go
// (the return: the buttons, embed_flags.h MB_EMBED_BTN_*, its press on a web view of `wid` held, now dropped)
int mb_views_clear_pointer(int wid);
// the button (embed_flags.h MB_EMBED_BTN_*) a mouse message's press or release is of, 0 none
int mb_views_button_of(unsigned msg, uintptr_t wp);
// Window `wid` going out of use, and it having the keyboard again: the system gives it to the window itself, so a page of
// its that had it is given it back.
void mb_views_window_left(int wid);
void mb_views_focus_back(int wid);
// whether window `wid` may take keyboard focus (not a non-activating embedded surface, embed_flags.h):
// explicit focus requests (NativeView::focus, focus_back, foreground IME recovery) check this
int mb_app_may_focus(int wid);
// whether a pointer press on window `wid` moves keyboard focus to it (false for non-activating embedded surfaces
// and standalone Windows panels with "activateOnPress": false, embed_flags.h)
int mb_app_may_focus_on_press(int wid);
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
// a page of window `wid` alone, its words the app has not taken: an embedded surface's, each building its own frames
int mb_views_said_in(int wid);
int mb_views_busy(void);       // one still opening, or its picture being taken
void mb_views_snap_all(void);  // pictures taken anew before a snapshot
// their pictures into w × h premultiplied BGRA (zeroed), for a snapshot
void mb_views_draw_under(uint8_t *out, int w, int h, double scale);
// Test-only UI-thread teardown of views and WebView2 COM objects before CoUninitialize().
// Standalone quit ends via TerminateProcess (never running static destructors or risking hangs past the 2s failsafe).
// Not called in production and not part of the embedded DLL public C ABI.
void mb_views_shutdown(void);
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
// rasterize at this many pixels per point; a change starts a new atlas; a frame of the window named begins
void mb_text_set_scale(double scale);
// A window's frames as glyphs the atlas refused ask a frame for them (put_refused): each window keeps its own, so one
// refused on frame after frame asks once, while another's frames go by with none refused, and one's first refusal is
// asked for though another's is waiting. Named by the host as a window's frame begins, before mb_text_set_scale (and
// NULL after it, where the window may go); what names none (offscreen, a film) has the text's own (as linux.h's).
typedef struct {
  int in_frame;  // glyphs refused in the frame being drawn
  int asked;     // a frame asked for them, and none drawn since with nothing refused
} mb_text_refusals;
void mb_text_window(mb_text_refusals *r);
// flush deferred foreground subpixel prewarm and exit active-paint mode at frame end
void mb_text_flush_ahead(void);
// side-effect-free read of the current atlas generation (does not sweep glyph keys)
int32_t mb_atlas_gen_now(void);
// side-effect-free read of the text generation alone, without the renderer's atlas losses (as apple_text.m's)
int32_t mb_text_generation_now(void);

#ifdef __cplusplus
}
#endif
