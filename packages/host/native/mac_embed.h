// Embedded host mode of the macOS host (mac_app.m): its C ABI, apart from apple.h so that the iOS host and the
// renderer, text and views sources (which use none of it) are not rebuilt as it or embed_flags.h changes.
#pragma once
#include "apple.h"
#include "embed_flags.h"

// Embedded host mode (mac_app.m): host owns NSApplication/NSWindow/NSRunLoop and embeds
// one or more Invar surfaces inside host-provided NSView containers (wid >= 1; slot 0 is a
// virtual sentinel so closing the first surface never disrupts remaining surfaces).
typedef void (*mb_unhandled_key_fn)(int32_t wid, int32_t keycode, int32_t mods);
typedef int32_t (*mb_unhandled_key_handler_fn)(int32_t wid, int32_t keycode, int32_t mods, void *context);
// (of the Mac it hears for itself when the displays or the Mac sleep and wake (NSWorkspace), no surface drawn
// meanwhile; the app's life, its session's end, its menu bar: the host's)
void mb_embed_start(mb_frame_fn frame, mb_pointer_fn pointer, mb_wheel_fn wheel, mb_key_fn key, mb_text_fn text);
// mb_embed_attach_ex(parent, clear_bg, 0).
int32_t mb_embed_attach(void *parent_nsview, int32_t clear_bg);
// An embedded surface with `flags` (embed_flags.h: MB_EMBED_NON_ACTIVATING, MB_EMBED_CLICK_THROUGH; others dropped):
// non-activating, its view never the first responder (a press neither takes the keys from what the host's window
// gave them to nor needs one to activate the window first); click-through, its box and everything in it (the app's
// canvas, its native views) hit by no press (hitTest: nil), the press the views' under it.
int32_t mb_embed_attach_ex(void *parent_nsview, int32_t clear_bg, int32_t flags);
// Surface `wid`'s flags now (mb_embed_attach_ex's), on the main thread; nothing for a wid not an embedded surface.
// Non-activating turned on while its view is its window's first responder: the window made it (makeFirstResponder:
// nil), the host's to give the keys to what it wants.
void mb_embed_set_flags(int32_t wid, int32_t flags);
void mb_embed_detach(int32_t wid);
void *mb_embed_view(int32_t wid);
void *mb_embed_container(int32_t wid);
void mb_embed_set_unhandled_key(mb_unhandled_key_fn fn);
void mb_embed_set_unhandled_key_handler(mb_unhandled_key_handler_fn fn, void *context);
// A receipt of an embedded surface's next frame presented (mb_embed_attach's view), for a host that keeps something of
// its own over the surface until the surface's content is presented (a placeholder, a native control): asked once that
// content is there, never each frame. mb_embed_request_presented(wid) returns a ticket (nonzero, unique in the process;
// 0: no such surface) and asks a frame; the first frame begun after the ask presented as the receipt counts it (a
// drawable was had, the frame not degraded, its command buffers completed, the view and its ancestors not hidden) tells
// it once, mb_embed_presented_fn(wid, ticket), on the UI thread, from a block of its own on the main queue: wherever
// the thread's loop runs (the host's own, or one the host or the system spins inside a call), never inside the app's
// frame (put off till the outermost one ends), the ticket cleared before it is told. It says the present of what the
// app built was submitted, not that the pixels were seen nor that what the frame waits on from outside (a picture still
// decoding) is in it. A frame carrying a ticket not told yet is presented even if it is the one shown. A frame not
// counted tells nothing; a GPU or memory failure's frame asked again on the renderer's back-off, a hidden view's as it
// is shown, one's whose window nobody sees (ordered out, minimized, covered whole, the displays asleep) as it is seen
// again, and a later frame counted tells it. Asked again before it is told, the newer ticket takes its place;
// mb_embed_cancel_presented(wid, ticket) withdraws it (0 is no ticket). The surface detached, or another opened in its
// slot, its ticket is told never. Nothing asked, nothing changes.
typedef void (*mb_embed_presented_fn)(int32_t wid, uint64_t ticket);
void mb_embed_set_presented_callback(mb_embed_presented_fn fn);
uint64_t mb_embed_request_presented(int32_t wid);
void mb_embed_cancel_presented(int32_t wid, uint64_t ticket);
// Synchronously renders and commits one fresh frame for embedded surface `wid`
// (including warm-hidden surfaces) before or right after the host reveals it.
// Returns 1 when a new frame was synchronously presented, 0 otherwise (not in embed mode,
// invalid/non-embedded wid, re-entrant inside a frame, miniaturized/zero-sized view,
// displays off, or present failed).
int32_t mb_embed_present_now(int32_t wid);
// mb_embed_present_now with flags (embed_flags.h MB_EMBED_PRESENT_*, others ignored; 0: exactly mb_embed_present_now),
// same results. MB_EMBED_PRESENT_NO_DWM_FLUSH: nothing on macOS (the frame is presented with its Core Animation
// transaction, flushed before the call returns, either way). MB_EMBED_PRESENT_SYNC_PARENT: before drawing, the
// surface's box set to its superview's bounds where they have some size, its window ordered out or not, nothing shown
// or activated. Asked inside another present or the app's frame (a frame or a receipt calling it), 0, nothing touched.
int32_t mb_embed_present_now_ex(int32_t wid, uint32_t flags);
// Hides embedded surface `wid`'s drawn canvas (its layer, at once, with no animation) so that when the surface is
// shown again nothing of what it showed before is seen: it shows nothing until its next frame is presented, which
// shows the canvas again in the same Core Animation transaction as that frame (a frame not presented leaves it
// hidden). Any clipped backdrop rect material on the surface is removed alongside the canvas and restored by the next
// frame that shows the canvas again. For an embedded popup surface hidden now and shown again later with other
// content: mb_embed_clear_visual, then mb_embed_present_now_ex as it is about to be shown. What drawing the surface
// alone holds (its canvas, its drawable, its own adaptive textures) is given back with it; the next frame draws it
// whole at its size again, before it is seen. 1 when cleared; 0 otherwise (not in embed mode, invalid/non-embedded
// wid, inside the app's frame or a present).
int32_t mb_embed_clear_visual(int32_t wid);
// Places embedded surface `wid`'s box at (x, y), `w` x `h`, in points of its parent NSView's coordinates (flipped or
// not, as that view is), its window ordered out or not, never shown, hidden nor activated: a present right after draws
// at that size. 1 when set; 0 otherwise (not in embed mode, invalid/non-embedded wid, w or h negative).
int32_t mb_embed_set_bounds(int32_t wid, int32_t x, int32_t y, int32_t w, int32_t h);
// Windows' root window cloak (win.h): nothing on macOS, 0 (a host orders its window out or in itself).
int32_t mb_embed_set_root_cloaked(int32_t wid, int32_t cloaked);
